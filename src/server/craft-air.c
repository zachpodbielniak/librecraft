/* craft-air.c - air in closed rooms on the Moon (0.73): which cells a room
 * has, how much air is in it, where it leaks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A room is the set of cells reached from one of them through the six
 * faces without passing a tight block.  It holds air when that ends
 * within `max` cells and never comes out under the sky.  Air is counted
 * in cells: a room of 50 cells is full with 50.
 *
 * Rooms are looked at again only when a block at them turned tight or
 * open (craft_air_map_changed() marks them, craft_air_map_settle() looks):
 * their air goes, cell by cell, to whatever rooms those cells are in now.
 * So a door between two rooms evens them out, a wall splits one, and an
 * airlock's chamber keeps what it had when its door shuts.  A room that
 * came open spreads its air over what it opened to under cover, loses it,
 * and is forgotten.  So is a room nobody had loaded for a while.
 *
 * Looking is bounded: so many cells for the rooms that changed at once,
 * and so many a second for machines without a room (craft_air_map_clock());
 * the rest waits its turn.
 *
 * The map knows no world: a CraftAirProbe tells it what a cell is.  The
 * caller holds the lock around everything here (craft-space.c).
 */

#include "craft-server-private.h"
#include "craft-air.h"

#include <string.h>

/* of its size, what an open room loses a second */
#define VENT_PART      (0.25)
/* of one room, how often what is left of it may run into a space too big */
#define MAX_TOO_BIG    (4)
/* times `max` cells: looked at in one settling, and in a second's searches */
#define SETTLE_BUDGET  (4)
#define SEARCH_BUDGET  (4)
/* one room taken apart looks at no more than this many times the most cells */
#define ROOM_BUDGET    (16)
/* seconds a room is kept with none of it loaded */
#define KEEP_SECONDS   (10)
/* cells of a room asked whether it is loaded */
#define SAMPLES        (8)
/* how far up a hole in a roof is looked for */
#define ROOF_REACH     (24)

typedef struct
{
	GArray  *cells;      /* gint64 keys; fixed once made */
	gdouble  air;        /* in cells */
	gdouble  fed;        /* to go in at the next breath */
	guint64  breathed;   /* the last second it was counted */
	gint     leak[3];
	guint    open : 1;
	guint    leak_known : 1;
	guint    partial : 1; /* some of it is not loaded: left as it is */
	guint    dirty : 1;
} Room;

struct _CraftAirMap
{
	GHashTable *rooms;   /* the set of Rooms (owned) */
	GHashTable *cells;   /* key (in its room's array) → Room */
	guint       max;
	guint       n_dirty;
	guint       changes; /* walls that came or went, ever */
	guint64     breath;  /* the last second rooms were counted */
	guint64     second;
	guint       searched; /* cells looked at for machines in it */
};

/* what a fill found */
typedef struct
{
	GArray     *cells;   /* gint64: every cell reached */
	GHashTable *seen;    /* the same as a set; keys owned */
	gboolean    sky;
	gboolean    too_big;
	gboolean    partial;
	gint        leak[3];
} Fill;

static const gint dirs[6][3] = {
	{ 0, -1, 0 }, { 0, 1, 0 }, { 1, 0, 0 }, { -1, 0, 0 }, { 0, 0, 1 }, { 0, 0, -1 }
};

static void
room_free(
	gpointer data
){
	Room *r = data;

	g_array_unref(r->cells);
	g_free(r);
}

/**
 * craft_air_map_new: (skip)
 * @max: the most cells of a room that holds air
 *
 * Returns: (transfer full): a map with no rooms
 */
CraftAirMap *
craft_air_map_new(
	guint max
){
	CraftAirMap *self = g_new0(CraftAirMap, 1);

	self->max = MAX(max, 1u);
	self->rooms = g_hash_table_new_full(NULL, NULL, room_free, NULL);
	self->cells = g_hash_table_new(g_int64_hash, g_int64_equal);
	return self;
}

/**
 * craft_air_map_free: (skip)
 * @self: (transfer full): a map
 */
void
craft_air_map_free(
	CraftAirMap *self
){
	g_hash_table_unref(self->cells);
	g_hash_table_unref(self->rooms);
	g_free(self);
}

/* the hole a cell under the sky came by: the level of its column that is
 * walled in (a hole in a roof), or the covered cell next to it */
static void
find_leak(
	CraftAirProbe  probe,
	gpointer       data,
	const gint    *sky,
	const gint    *from,
	gint          *leak
){
	gint dy;
	guint d;

	for (dy = 0; dy < ROOF_REACH; dy++)
	{
		guint walls = 0;

		for (d = 2; d < 6; d++)
			if (probe(sky[0] + dirs[d][0], sky[1] + dy, sky[2] + dirs[d][2], data) == CRAFT_AIR_TIGHT)
				walls++;
		if (walls >= 3)
		{
			leak[0] = sky[0];
			leak[1] = sky[1] + dy;
			leak[2] = sky[2];
			return;
		}
	}
	memcpy(leak, from, 3 * sizeof(gint));
}

/* every cell reached from (x, y, z), itself included, up to max + 1.  A
 * cell under the sky is reached but not gone on from: the inside is what
 * matters, and a hole must not make the search walk the Moon */
static void
fill_from(
	CraftAirMap   *self,
	CraftAirProbe  probe,
	gpointer       data,
	gint64         start,
	Fill          *f
){
	guint i;
	guint d;

	memset(f, 0, sizeof(*f));
	f->cells = g_array_new(FALSE, FALSE, sizeof(gint64));
	f->seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	g_array_append_val(f->cells, start);
	g_hash_table_add(f->seen, g_memdup2(&start, sizeof(start)));
	for (i = 0; i < f->cells->len; i++)
	{
		gint at[3];
		CraftAirCell here;

		if (f->cells->len > self->max)
		{
			f->too_big = TRUE;
			return;
		}
		craft_block_key_to_pos(g_array_index(f->cells, gint64, i), &at[0], &at[1], &at[2]);
		here = probe(at[0], at[1], at[2], data);
		if (here == CRAFT_AIR_SKY)
		{
			if (!f->sky)
				find_leak(probe, data, at, at, f->leak);
			f->sky = TRUE;
			continue;
		}
		for (d = 0; d < 6; d++)
		{
			gint n[3] = { at[0] + dirs[d][0], at[1] + dirs[d][1], at[2] + dirs[d][2] };
			gint64 key = craft_block_key(n[0], n[1], n[2]);
			CraftAirCell what;

			if (g_hash_table_contains(f->seen, &key))
				continue;
			what = probe(n[0], n[1], n[2], data);
			if (what == CRAFT_AIR_TIGHT)
				continue;
			if (what == CRAFT_AIR_UNLOADED)
			{
				f->partial = TRUE;
				continue;
			}
			if (what == CRAFT_AIR_SKY && !f->sky)
			{
				find_leak(probe, data, n, at, f->leak);
				f->sky = TRUE;
			}
			g_array_append_val(f->cells, key);
			g_hash_table_add(f->seen, g_memdup2(&key, sizeof(key)));
		}
	}
}

static void
fill_clear(
	Fill *f
){
	g_array_unref(f->cells);
	g_hash_table_unref(f->seen);
}

/* takes a room apart: its cells' air into @old, its cells onto @todo */
static void
take_apart(
	CraftAirMap *self,
	Room        *r,
	GHashTable  *old,
	GArray      *todo
){
	gdouble part = r->air / MAX(r->cells->len, 1u);
	guint i;

	for (i = 0; i < r->cells->len; i++)
	{
		gint64 key = g_array_index(r->cells, gint64, i);

		g_hash_table_remove(self->cells, &key);
		g_hash_table_replace(old, g_memdup2(&key, sizeof(key)), g_memdup2(&part, sizeof(part)));
		g_array_append_val(todo, key);
	}
	if (r->dirty)
		self->n_dirty--;
	g_hash_table_remove(self->rooms, r);
}

/* makes a room of @cells (transfer full) */
static Room *
room_new(
	CraftAirMap *self,
	GArray      *cells,
	gdouble      air
){
	Room *r = g_new0(Room, 1);
	guint i;

	r->cells = cells;
	r->air = CLAMP(air, 0.0, (gdouble)cells->len);
	/* made of one counted this second already: not twice */
	r->breathed = (self->breath == self->second) ? self->second : MAX(self->second, 1u) - 1;
	for (i = 0; i < cells->len; i++)
		g_hash_table_insert(self->cells, &g_array_index(cells, gint64, i), r);
	g_hash_table_add(self->rooms, r);
	return r;
}

/* one fill from @start made into a room; what stood in its way joins it.
 * An open one has every covered cell reached, so that mending its hole
 * anywhere is noticed.  Returns NULL when it is open without any air */
static Room *
make_room(
	CraftAirMap   *self,
	CraftAirProbe  probe,
	gpointer       data,
	gint64         start,
	GHashTable    *old,
	GArray        *todo,
	Fill          *f
){
	GArray *cells;
	Room *r;
	gdouble air = 0.0;
	gboolean open;
	guint i;

	fill_from(self, probe, data, start, f);
	open = f->sky || f->too_big;
	/* rooms that did not change themselves but are reached now */
	for (i = 0; i < f->cells->len; i++)
	{
		Room *other = g_hash_table_lookup(self->cells, &g_array_index(f->cells, gint64, i));

		if (other != NULL)
			take_apart(self, other, old, todo);
	}
	cells = g_array_new(FALSE, FALSE, sizeof(gint64));
	for (i = 0; i < f->cells->len; i++)
	{
		gint64 key = g_array_index(f->cells, gint64, i);
		gdouble *part = g_hash_table_lookup(old, &key);

		if (part != NULL)
		{
			/* once: two rooms may reach the same hole */
			air += *part;
			g_hash_table_remove(old, &key);
		}
		if (open)
		{
			gint x;
			gint y;
			gint z;

			/* Fix: CWE-835 -- not the outside itself, whatever air it had: a
			 * fill does not go on from a cell under the sky, so two rooms that
			 * meet in one would each claim it and take the other apart, for ever */
			craft_block_key_to_pos(key, &x, &y, &z);
			if (probe(x, y, z, data) == CRAFT_AIR_SKY)
				continue;
		}
		g_array_append_val(cells, key);
	}
	if (cells->len == 0 || (open && air <= 0.0))
	{
		g_array_unref(cells);
		return NULL;
	}
	r = room_new(self, cells, air);
	r->open = open;
	r->leak_known = f->sky;
	r->partial = !open && f->partial;
	memcpy(r->leak, f->leak, sizeof(r->leak));
	return r;
}

/**
 * craft_air_map_changed: (skip)
 * @self: a map
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * The block there turned tight or open: the rooms it is in or beside are
 * looked at again by the next craft_air_map_settle().
 */
void
craft_air_map_changed(
	CraftAirMap *self,
	gint         x,
	gint         y,
	gint         z
){
	gint d;

	self->changes++;
	for (d = -1; d < 6; d++)
	{
		gint64 key = (d < 0) ? craft_block_key(x, y, z) : craft_block_key(x + dirs[d][0], y + dirs[d][1], z + dirs[d][2]);
		Room *r = g_hash_table_lookup(self->cells, &key);

		if (r == NULL || r->dirty)
			continue;
		r->dirty = TRUE;
		self->n_dirty++;
	}
}

/* whether some of a room is loaded here (a few of its cells are asked) */
static gboolean
is_here(
	Room          *r,
	CraftAirProbe  probe,
	gpointer       data
){
	guint n = MIN(r->cells->len, SAMPLES);
	guint i;

	for (i = 0; i < n; i++)
	{
		gint x;
		gint y;
		gint z;

		craft_block_key_to_pos(g_array_index(r->cells, gint64, i * (r->cells->len / n)), &x, &y, &z);
		if (probe(x, y, z, data) != CRAFT_AIR_UNLOADED)
			return TRUE;
	}
	return FALSE;
}

/* a room goes, and its air */
static void
forget(
	CraftAirMap *self,
	Room        *r
){
	guint i;

	for (i = 0; i < r->cells->len; i++)
		g_hash_table_remove(self->cells, &g_array_index(r->cells, gint64, i));
	if (r->dirty)
		self->n_dirty--;
}

/**
 * craft_air_map_clock: (skip)
 * @self: a map
 * @second: the server's seconds, counting up
 *
 * Tells the map the time: every second machines may search anew.
 */
void
craft_air_map_clock(
	CraftAirMap *self,
	guint64      second
){
	if (self->second == second)
		return;
	self->second = second;
	self->searched = 0;
}

/**
 * craft_air_map_changes: (skip)
 * @self: a map
 *
 * Returns: a number that moves whenever a wall came or went: a search
 *   that failed need not be tried again before
 */
guint
craft_air_map_changes(
	CraftAirMap *self
){
	return self->changes;
}

/* takes one changed room apart and makes rooms of what it is now.
 * Returns how many cells were looked at */
static guint
settle_room(
	CraftAirMap   *self,
	CraftAirProbe  probe,
	gpointer       data,
	Room          *r
){
	g_autoptr(GHashTable) old = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	g_autoptr(GArray) todo = g_array_new(FALSE, FALSE, sizeof(gint64));
	guint looked = 0;
	guint too_big = 0;
	guint i;
	guint j;

	take_apart(self, r, old, todo);
	/* and an end to it whatever happens: what is left over is open space */
	for (i = 0; i < todo->len && too_big < MAX_TOO_BIG && looked <= ROOM_BUDGET * self->max; i++)
	{
		gint64 key = g_array_index(todo, gint64, i);
		gint x;
		gint y;
		gint z;
		CraftAirCell what;
		Fill f;

		if (g_hash_table_contains(self->cells, &key) || g_hash_table_contains(seen, &key))
			continue;
		craft_block_key_to_pos(key, &x, &y, &z);
		what = probe(x, y, z, data);
		if (what == CRAFT_AIR_TIGHT || what == CRAFT_AIR_UNLOADED)
			continue;
		if (make_room(self, probe, data, key, old, todo, &f) == NULL)
			/* open, and nothing in it: not again from the next cell */
			for (j = 0; j < f.cells->len; j++)
				g_hash_table_add(seen, g_memdup2(&g_array_index(f.cells, gint64, j), sizeof(gint64)));
		looked += f.cells->len;
		too_big += f.too_big;
		fill_clear(&f);
	}
	return looked;
}

/**
 * craft_air_map_settle: (skip)
 * @self: a map
 * @probe: (scope call): what a cell is
 * @data: for @probe
 *
 * Finds the rooms that changed again and shares their air out.  Rooms the
 * probe has not loaded wait, and so do some when there are many.
 */
void
craft_air_map_settle(
	CraftAirMap   *self,
	CraftAirProbe  probe,
	gpointer       data
){
	guint looked = 0;

	/* one at a time: a room joined with another may be gone after it */
	while (self->n_dirty > 0 && looked < SETTLE_BUDGET * self->max)
	{
		GHashTableIter iter;
		gpointer k;
		Room *next = NULL;

		g_hash_table_iter_init(&iter, self->rooms);
		while (next == NULL && g_hash_table_iter_next(&iter, &k, NULL))
			if (((Room *)k)->dirty && is_here(k, probe, data))
				next = k;
		if (next == NULL)
			return;
		looked += settle_room(self, probe, data, next) + 1;
	}
}

/* fills in what a player or a machine may know of a room */
static void
read_room(
	const Room      *r,
	CraftAirReading *out
){
	out->state = r->open ? CRAFT_AIR_STATE_LEAKING : r->partial ? CRAFT_AIR_STATE_PARTIAL : CRAFT_AIR_STATE_SEALED;
	out->volume = r->cells->len;
	out->pressure = r->air / MAX(r->cells->len, 1u);
	out->leak_known = r->leak_known;
	memcpy(out->leak, r->leak, sizeof(out->leak));
}

/**
 * craft_air_map_feed: (skip)
 * @self: a map
 * @probe: (scope call): what a cell is
 * @data: for @probe
 * @x: the machine's X
 * @y: its Y
 * @z: its Z
 * @amount: cells of air it gives (0: it only looks)
 * @search: whether to look for a room when none is known beside it
 * @first: how much air (in cells) a room found by this has to begin with
 * @out: (out caller-allocates): the room, or why there is none
 *
 * A machine beside a room puts air into it.  An open room takes none.
 */
void
craft_air_map_feed(
	CraftAirMap     *self,
	CraftAirProbe    probe,
	gpointer         data,
	gint             x,
	gint             y,
	gint             z,
	gdouble          amount,
	gboolean         search,
	gdouble          first,
	CraftAirReading *out
){
	Room *best = NULL;
	guint d;

	memset(out, 0, sizeof(*out));
	out->state = CRAFT_AIR_STATE_NONE;
	/* a sealed one with room for more before a full one before an open one */
	for (d = 0; d < 6; d++)
	{
		gint64 key = craft_block_key(x + dirs[d][0], y + dirs[d][1], z + dirs[d][2]);
		Room *r = g_hash_table_lookup(self->cells, &key);

		if (r == NULL)
			continue;
		if (best == NULL || (best->open && !r->open) ||
		    (!r->open && best->air >= best->cells->len && r->air < r->cells->len))
			best = r;
	}
	if (best == NULL && search)
	{
		g_autoptr(GHashTable) old = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
		g_autoptr(GHashTable) seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
		g_autoptr(GArray) todo = g_array_new(FALSE, FALSE, sizeof(gint64));
		guint i;

		/* too much was looked for this second: later */
		if (self->searched >= SEARCH_BUDGET * self->max)
			return;
		for (d = 0; d < 6 && best == NULL; d++)
		{
			gint64 key;
			gint n[3] = { x + dirs[d][0], y + dirs[d][1], z + dirs[d][2] };
			CraftAirCell what = probe(n[0], n[1], n[2], data);
			Fill f;

			if (what == CRAFT_AIR_TIGHT || what == CRAFT_AIR_UNLOADED)
				continue;
			/* the same open space on another side of the machine */
			key = craft_block_key(n[0], n[1], n[2]);
			if (g_hash_table_contains(seen, &key))
				continue;
			best = make_room(self, probe, data, key, old, todo, &f);
			self->searched += f.cells->len;
			/* its rest may hold a hole: no air into it before that is seen */
			if (best != NULL && best->partial)
			{
				take_apart(self, best, old, todo);
				best = NULL;
				out->state = CRAFT_AIR_STATE_PARTIAL;
				fill_clear(&f);
				return;
			}
			if (best != NULL && !best->open)
				best->air = CLAMP(first, 0.0, (gdouble)best->cells->len);
			else if (best == NULL)
			{
				out->state = f.sky ? CRAFT_AIR_STATE_LEAKING : CRAFT_AIR_STATE_TOO_BIG;
				out->leak_known = f.sky;
				memcpy(out->leak, f.leak, sizeof(out->leak));
				for (i = 0; i < f.cells->len; i++)
					g_hash_table_add(seen, g_memdup2(&g_array_index(f.cells, gint64, i), sizeof(gint64)));
			}
			fill_clear(&f);
		}
	}
	if (best == NULL)
	{
		/* looked everywhere, and every side is walled up: not "not looked" */
		if (search && out->state == CRAFT_AIR_STATE_NONE)
		{
			for (d = 0; d < 6; d++)
				if (probe(x + dirs[d][0], y + dirs[d][1], z + dirs[d][2], data) != CRAFT_AIR_TIGHT)
					return;
			out->state = CRAFT_AIR_STATE_WALLED;
		}
		return;
	}
	/* nor one whose rest may be open */
	if (!best->open && !best->partial)
		best->fed += amount;
	read_room(best, out);
}

/**
 * craft_air_map_at: (skip)
 * @self: a map
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @used: cells of air breathed there
 * @out: (out caller-allocates): the room
 *
 * Returns: whether the cell is in a room
 */
gboolean
craft_air_map_at(
	CraftAirMap     *self,
	gint             x,
	gint             y,
	gint             z,
	gdouble          used,
	CraftAirReading *out
){
	gint64 key = craft_block_key(x, y, z);
	Room *r = g_hash_table_lookup(self->cells, &key);

	memset(out, 0, sizeof(*out));
	if (r == NULL)
		return FALSE;
	r->air = MAX(r->air - used, 0.0);
	read_room(r, out);
	return TRUE;
}

/**
 * craft_air_map_breathe: (skip)
 * @self: a map
 * @probe: (scope call): what a cell is
 * @data: for @probe
 * @second: the server's seconds, counting up
 * @vent: (scope call) (nullable): told of every room losing its air
 *
 * A second goes by: rooms take in what they were fed, open ones lose a
 * quarter of what they can hold and are forgotten once empty.  One that
 * nobody had loaded for a while is forgotten too: the life support beside
 * it was saved with its air.
 */
void
craft_air_map_breathe(
	CraftAirMap   *self,
	CraftAirProbe  probe,
	gpointer       data,
	guint64        second,
	CraftAirVent   vent
){
	GHashTableIter iter;
	gpointer k;

	craft_air_map_clock(self, second);
	self->breath = second;
	g_hash_table_iter_init(&iter, self->rooms);
	while (g_hash_table_iter_next(&iter, &k, NULL))
	{
		Room *r = k;

		if (r->breathed == second)
			continue;
		if (!is_here(r, probe, data))
		{
			if (second < r->breathed + KEEP_SECONDS)
				continue;
			forget(self, r);
			g_hash_table_iter_remove(&iter);
			continue;
		}
		r->breathed = second;
		/* part of it was not loaded: look again now and then.  An open one
		 * every second it has left: its hole may be mended further out than
		 * its own cells reach */
		if (!r->dirty && (r->open || (r->partial && second % 5 == 0)))
		{
			r->dirty = TRUE;
			self->n_dirty++;
		}
		if (!r->open)
		{
			r->air = MIN(r->air + r->fed, (gdouble)r->cells->len);
			r->fed = 0.0;
			continue;
		}
		r->fed = 0.0;
		if (vent != NULL && r->leak_known && r->air > 0.0)
			vent(r->leak, r->air / r->cells->len, data);
		r->air -= VENT_PART * r->cells->len;
		if (r->air > 0.0)
			continue;
		forget(self, r);
		g_hash_table_iter_remove(&iter);
	}
}

/**
 * craft_air_map_count: (skip)
 * @self: a map
 *
 * Returns: how many rooms it knows
 */
guint
craft_air_map_count(
	CraftAirMap *self
){
	return g_hash_table_size(self->rooms);
}
