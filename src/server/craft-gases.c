/* craft-gases.c - fumes, thin air and coal gas in closed rooms (0.94)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * data/gases.yaml has the numbers.  On the Moon and Mars craft-space.c looks
 * after the air; this is for everywhere that has some.
 *
 *   rooms     exist only while something is in their air.  One is the blocks
 *             reached from where it came in (craft_hearing_block_stops() says
 *             what a wall is), looked at again every two seconds: a door that
 *             opens, a wall that is dug through, count then.
 *   sources   whatever burns: craft_pollution_emit() hands on what it is given,
 *             less what a scrubber takes.  And coal seams, when dug.
 *   airing    all of it goes by itself; quickly where a room opens to the sky.
 *   effects   heads ache, then it harms; breath runs out in thin air; coal gas
 *             goes off at a flame or a shot.
 *
 * Nothing is saved: a room is aired by the time a world is opened again.
 *
 * Threads: rooms are the server's, under one lock, and looked at by the thread
 * of the region a player or a source of theirs is in, as it is that region's
 * blocks one needs.  The lock is not held while anything explodes.
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

#define ROOMS_MOST    (192)
#define LOOK_US       (2 * G_USEC_PER_SEC)
#define FORGET        (0.004)    /* cubic metres of anything: less is nothing */
#define OXYGEN        (0.21)
#define SWEEP_US      (5 * G_USEC_PER_SEC)
#define MASK_WEAR     (1)        /* of a gas mask, a second in bad air */
#define FLAMES_MOST   (32)

typedef struct
{
	gint     seed[3];     /* a block of it */
	GArray  *cells;       /* gint64 keys */
	gdouble  fumes;       /* cubic metres */
	gdouble  used;        /* of oxygen, used up */
	gdouble  gas;         /* of coal gas */
	gboolean big;         /* there is more of it than was looked at */
	gboolean sky;
	gint64   looked;      /* monotonic; 0: never */
	gint64   aired;
} Room;

struct _CraftGases
{
	GMutex      lock;
	GPtrArray  *rooms;    /* Room (owned) */
	GHashTable *cells;    /* gint64 key → Room */
	gint64      swept;    /* monotonic: rooms nobody is in were looked through */
	guint       most;
	gdouble     fumes;
	gdouble     oxygen;
	gdouble     airing[3];
	gdouble     bad[2];
	gdouble     thin[2];
	gdouble     burns[2];
	gint        seam_below;
	gdouble     seam_chance;
	gdouble     seam_gas[2];
	gdouble     bang;
	gdouble     most_bang;
	guint16     flames[FLAMES_MOST];
	guint       n_flames;
	guint16     seam;     /* coal_ore */
	gboolean    on;
};

static gint64
key_of(
	gint x,
	gint y,
	gint z
){
	return (((gint64)x & 0x3ffffff) << 38) | (((gint64)z & 0x3ffffff) << 12) | ((gint64)y & 0xfff);
}

static void
room_free(
	gpointer data
){
	Room *r = data;

	g_array_unref(r->cells);
	g_free(r);
}

/* takes a room's blocks off the map (the lock is held) */
static void
unmap(
	CraftGases *g,
	Room       *r
){
	guint i;

	for (i = 0; i < r->cells->len; i++)
	{
		gint64 *k = &g_array_index(r->cells, gint64, i);

		if (g_hash_table_lookup(g->cells, k) == r)
			g_hash_table_remove(g->cells, k);
	}
	g_array_set_size(r->cells, 0);
}

static gboolean
wall(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);

	return id != LRG_VOXEL_AIR && craft_hearing_block_stops(lrg_voxel_world_get_registry(region->world), id,
	                                                        lrg_voxel_world_get_state(region->world, x, y, z));
}

/* open to the sky above (@x, @y, @z)?  Forty blocks are looked at. */
static gboolean
sky(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	gint k;

	if (craft_dimension_at(x, z) == CRAFT_DIMENSION_DEEP)
		return FALSE;
	for (k = 1; k <= 40 && y + k <= self->level->max_y; k++)
		if (wall(region, x, y + k, z))
			return FALSE;
	return TRUE;
}

/* what the room of @r is now; other rooms it runs into are part of it */
static void
look(
	CraftServer     *self,
	CraftTickRegion *region,
	Room            *r
){
	static const gint sides[6][3] = { { 0, 1, 0 }, { 1, 0, 0 }, { -1, 0, 0 }, { 0, 0, 1 }, { 0, 0, -1 }, { 0, -1, 0 } };
	CraftGases *g = self->gases;
	g_autoptr(GArray) queue = g_array_new(FALSE, FALSE, 3 * sizeof(gint));
	guint head;

	unmap(g, r);
	r->big = r->sky = FALSE;
	r->looked = g_get_monotonic_time();
	/* (the block it came from may be a wall now: then it was let in there) */
	g_array_append_vals(queue, r->seed, 1);
	{
		gint64 k = key_of(r->seed[0], r->seed[1], r->seed[2]);
		Room *other = g_hash_table_lookup(g->cells, &k);

		if (other != NULL && other != r)
		{
			r->fumes += other->fumes;
			r->used += other->used;
			r->gas += other->gas;
			unmap(g, other);
			g_ptr_array_remove(g->rooms, other);
		}
		g_array_append_val(r->cells, k);
		g_hash_table_insert(g->cells, g_memdup2(&k, sizeof(k)), r);
	}
	for (head = 0; head < queue->len; head++)
	{
		gint at[3];
		guint i;

		memcpy(at, &g_array_index(queue, gint, head * 3), sizeof(at));
		if (!r->sky && sky(self, region, at[0], at[1], at[2]))
			r->sky = TRUE;
		for (i = 0; i < 6; i++)
		{
			gint n[3];
			gint64 k;
			Room *other;

			n[0] = at[0] + sides[i][0];
			n[1] = at[1] + sides[i][1];
			n[2] = at[2] + sides[i][2];
			k = key_of(n[0], n[1], n[2]);
			other = g_hash_table_lookup(g->cells, &k);
			if (other == r || wall(region, n[0], n[1], n[2]))
				continue;
			if (r->cells->len >= g->most)
			{
				r->big = TRUE;
				return;
			}
			if (other != NULL)
			{
				/* a door between two rooms opened: one air */
				r->fumes += other->fumes;
				r->used += other->used;
				r->gas += other->gas;
				unmap(g, other);
				g_ptr_array_remove(g->rooms, other);
			}
			g_array_append_vals(queue, n, 1);
			g_array_append_val(r->cells, k);
			g_hash_table_insert(g->cells, g_memdup2(&k, sizeof(k)), r);
		}
	}
}

/* Fix: CWE-401 - rooms that everybody left are looked at by nobody: what their
 * air still has by now needs no blocks to tell, and those with nothing go (the
 * lock is held) */
static void
sweep(
	CraftGases *g
){
	gint64 now = g_get_monotonic_time();
	guint i;

	if (now - g->swept < SWEEP_US)
		return;
	g->swept = now;
	for (i = g->rooms->len; i > 0; i--)
	{
		Room *r = g_ptr_array_index(g->rooms, i - 1);
		gdouble keep = exp(-(gdouble)(now - r->aired) / G_USEC_PER_SEC / g->airing[r->sky ? 2 : r->big ? 1 : 0]);

		if (MAX(MAX(r->fumes, r->used), r->gas) * keep >= FORGET)
			continue;
		unmap(g, r);
		g_ptr_array_remove_index(g->rooms, i - 1);
	}
}

/* the room at a block, made when @make (the lock is held) */
static Room *
room_at(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gboolean         make
){
	CraftGases *g = self->gases;
	gint64 k = key_of(x, y, z);
	Room *r;

	sweep(g);
	r = g_hash_table_lookup(g->cells, &k);
	if (r != NULL || !make || g->rooms->len >= ROOMS_MOST)
		return r;
	r = g_new0(Room, 1);
	r->cells = g_array_new(FALSE, FALSE, sizeof(gint64));
	r->seed[0] = x;
	r->seed[1] = y;
	r->seed[2] = z;
	r->aired = g_get_monotonic_time();
	g_ptr_array_add(g->rooms, r);
	look(self, region, r);
	return r;
}

/* lets time pass over a room: airing, and another look; FALSE when nothing is
 * left in it (and it is gone) */
static gboolean
pass(
	CraftServer     *self,
	CraftTickRegion *region,
	Room            *r
){
	CraftGases *g = self->gases;
	gint64 now = g_get_monotonic_time();
	gdouble dt = (gdouble)(now - r->aired) / G_USEC_PER_SEC;
	gdouble keep;

	if (now - r->looked >= LOOK_US)
		look(self, region, r);
	r->aired = now;
	keep = exp(-dt / g->airing[r->sky ? 2 : r->big ? 1 : 0]);
	r->fumes *= keep;
	r->used = MIN(r->used * keep, OXYGEN * r->cells->len);
	r->gas *= keep;
	if (r->fumes < FORGET && r->used < FORGET && r->gas < FORGET)
	{
		unmap(g, r);
		g_ptr_array_remove(g->rooms, r);
		return FALSE;
	}
	return TRUE;
}

/* an open block at or beside a machine, for what it lets out */
static gboolean
mouth(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gint            *out
){
	static const gint sides[7][3] = { { 0, 0, 0 }, { 0, 1, 0 }, { 1, 0, 0 }, { -1, 0, 0 }, { 0, 0, 1 }, { 0, 0, -1 }, { 0, -1, 0 } };
	guint i;

	for (i = 0; i < 7; i++)
	{
		out[0] = x + sides[i][0];
		out[1] = y + sides[i][1];
		out[2] = z + sides[i][2];
		if (!wall(region, out[0], out[1], out[2]))
			return TRUE;
	}
	return FALSE;
}

/**
 * craft_gases_smoke: (skip)
 * @self: the server
 * @region: the region of the source (its thread)
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @units: of smoke
 *
 * Something burnt at (@x, @y, @z).
 */
void
craft_gases_smoke(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gdouble          units
){
	CraftGases *g = self->gases;
	gint at[3];
	Room *r;

	/* (the Moon's and Mars' air is craft-space.c's) */
	if (g == NULL || !g->on || !isfinite(units) || units <= 0.0 || craft_dimension_airless(craft_dimension_at(x, z)) ||
	    !mouth(region, x, y, z, at))
		return;
	/* (most of what burns does so outside: no room is made for that) */
	if (sky(self, region, at[0], at[1], at[2]))
		return;
	g_mutex_lock(&g->lock);
	r = room_at(self, region, at[0], at[1], at[2], TRUE);
	if (r != NULL)
	{
		r->fumes += units * g->fumes;
		r->used += units * g->oxygen;
		(void)pass(self, region, r);
	}
	g_mutex_unlock(&g->lock);
}

/**
 * craft_gases_dug: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @old: the block that was there
 * @who: (nullable): the player who dug it
 *
 * A seam may let gas out.
 */
void
craft_gases_dug(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          old,
	CraftSession    *who
){
	CraftGases *g = self->gases;
	Room *r;

	if (g == NULL || !g->on || old != g->seam || y >= g->seam_below || craft_dimension_airless(craft_dimension_at(x, z)) ||
	    g_random_double() >= g->seam_chance)
		return;
	g_mutex_lock(&g->lock);
	r = room_at(self, region, x, y, z, TRUE);
	if (r != NULL)
		r->gas += g_random_double_range(g->seam_gas[0], g->seam_gas[1] + 0.001);
	g_mutex_unlock(&g->lock);
	if (r != NULL && who != NULL)
		craft_session_send(who, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "Gas hisses out of the seam. No flames, no shots: air it or leave."));
}

/**
 * craft_gases_let: (skip)
 * @self: the server (its global tick: the regions rest)
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @amount: units of smoke, or cubic metres of coal gas
 * @gas: whether it is coal gas
 *
 * For operators (/gases).
 */
void
craft_gases_let(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gdouble          amount,
	gboolean         gas
){
	CraftGases *g = self->gases;
	Room *r;

	if (g == NULL || !g->on || craft_dimension_airless(craft_dimension_at(x, z)))
		return;
	if (!gas)
	{
		craft_gases_smoke(self, region, x, y, z, amount);
		return;
	}
	g_mutex_lock(&g->lock);
	r = room_at(self, region, x, y, z, TRUE);
	if (r != NULL)
		r->gas += amount;
	g_mutex_unlock(&g->lock);
}

/* whether there is a flame in the room (the lock is held) */
static gboolean
flame_in(
	CraftServer     *self,
	CraftTickRegion *region,
	const Room      *r,
	gint            *out
){
	CraftGases *g = self->gases;
	guint i;
	guint f;

	for (i = 0; i < r->cells->len; i++)
	{
		gint64 k = g_array_index(r->cells, gint64, i);
		gint x = (gint)(k >> 38);
		gint z = (gint)((gint64)((guint64)k << 26) >> 38);
		gint y = (gint)((gint64)((guint64)k << 52) >> 52);
		guint a;

		/* the block itself (a torch is no wall), and what stands at the walls */
		for (a = 0; a < 7; a++)
		{
			static const gint sides[7][3] = { { 0, 0, 0 }, { 0, -1, 0 }, { 1, 0, 0 }, { -1, 0, 0 }, { 0, 0, 1 }, { 0, 0, -1 }, { 0, 1, 0 } };
			gint bx = x + sides[a][0];
			gint by = y + sides[a][1];
			gint bz = z + sides[a][2];
			guint16 id = lrg_voxel_world_get_voxel(region->world, bx, by, bz);

			if (id == LRG_VOXEL_AIR)
				continue;
			for (f = 0; f < g->n_flames; f++)
				if (g->flames[f] == id)
				{
					/* a machine burns only while it runs */
					if (craft_region_block_entity_at(region, bx, by, bz) != NULL &&
					    (lrg_voxel_world_get_state(region->world, bx, by, bz) & CRAFT_MACHINE_STATE_RUNNING) == 0)
						continue;
					out[0] = x;
					out[1] = y;
					out[2] = z;
					return TRUE;
				}
		}
	}
	return FALSE;
}

/* sets off the gas of @r at @at when there is the right part of it; the lock is
 * held and let go meanwhile.  TRUE: it did, and @r may be gone */
static gboolean
set_off(
	CraftServer     *self,
	CraftTickRegion *region,
	Room            *r,
	const gint      *at
){
	CraftGases *g = self->gases;
	gdouble share = 100.0 * r->gas / MAX(r->cells->len, 1u);
	gdouble power;
	gdouble pos[3];

	if (share < g->burns[0] || share > g->burns[1])
		return FALSE;
	power = CLAMP(r->gas * g->bang, 1.0, g->most_bang);
	/* it burns with the oxygen there is */
	r->used += 2.0 * r->gas;
	r->fumes += 0.02 * r->gas;
	r->gas = 0.0;
	pos[0] = at[0] + 0.5;
	pos[1] = at[1] + 0.5;
	pos[2] = at[2] + 0.5;
	g_mutex_unlock(&g->lock);
	craft_region_explode(self, region, pos, power, 0, 0);
	g_mutex_lock(&g->lock);
	return TRUE;
}

/**
 * craft_gases_spark: (skip)
 * @self: the server
 * @region: the region
 * @pos: (array fixed-size=3): where
 *
 * A gun went off there, or the like.
 */
void
craft_gases_spark(
	CraftServer     *self,
	CraftTickRegion *region,
	const gdouble   *pos
){
	CraftGases *g = self->gases;
	gint at[3];
	Room *r;
	guint k;

	if (g == NULL || !g->on || g->rooms->len == 0)
		return;
	for (k = 0; k < 3; k++)
		at[k] = (gint)floor(pos[k]);
	g_mutex_lock(&g->lock);
	r = room_at(self, region, at[0], at[1], at[2], FALSE);
	/* (what is there now, not what was when somebody last looked) */
	if (r != NULL && pass(self, region, r))
		(void)set_off(self, region, r, at);
	g_mutex_unlock(&g->lock);
}

/* ── who breathes it ─────────────────────────────────────────────────── */

static gboolean
carries(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *name
){
	guint16 item = craft_item_registry_lookup(self->items, name);
	guint i;

	for (i = 0; item != CRAFT_ITEM_NONE && s->inventory != NULL && i < craft_inventory_get_size(s->inventory); i++)
		if (craft_inventory_get(s->inventory, i)->item == item && craft_inventory_get(s->inventory, i)->count > 0)
			return TRUE;
	return FALSE;
}

static void
say(
	CraftSession *s,
	const gchar  *text
){
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
}

/**
 * craft_gases_session_tick: (skip)
 * @self: the server
 * @region: the player's region (its thread)
 * @s: a player
 *
 * Once a second: the air they are in, what it does to them, and GASES for
 * their client.
 */
void
craft_gases_session_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftGases *g = self->gases;
	gint at[3];
	gdouble fumes = 0.0;
	gdouble oxygen = 100.0 * OXYGEN;
	gdouble gas = 0.0;
	gboolean meter;
	gboolean own_air;
	gboolean living;
	Room *r;

	if (g == NULL || !g->on || (region->ticks + s->id) % MAX(self->tick_rate, 1u) != 0)
		return;
	at[0] = (gint)floor(s->pos[0]);
	at[1] = (gint)floor(s->pos[1] + CRAFT_PLAYER_EYE_HEIGHT);
	at[2] = (gint)floor(s->pos[2]);
	living = s->mode == CRAFT_GAME_MODE_SURVIVAL && !s->dead;
	g_mutex_lock(&g->lock);
	r = room_at(self, region, at[0], at[1], at[2], FALSE);
	if (r != NULL && pass(self, region, r))
	{
		gint flame[3];
		gdouble n = MAX(r->cells->len, 1u);
		gdouble share = 100.0 * r->gas / n;

		fumes = 100.0 * r->fumes / n;
		oxygen = 100.0 * MAX(OXYGEN - r->used / n, 0.0);
		gas = share;
		if (share >= g->burns[0] && share <= g->burns[1] && flame_in(self, region, r, flame) && set_off(self, region, r, flame))
			gas = 0.0;
	}
	g_mutex_unlock(&g->lock);

	/* what they breathe: a tank's air is their own, a mask takes the fumes */
	own_air = craft_diving_breathes(self, s) || craft_session_wears(self, s, "space_suit") || craft_session_wears(self, s, "mars_suit");
	s->thin_air = living && !own_air && oxygen < g->thin[0];
	if (living && !own_air && fumes >= g->bad[0])
	{
		CraftItemStack mask = *craft_inventory_get(s->armour, CRAFT_ARMOUR_FACE);
		const CraftItemDef *def = craft_item_stack_is_empty(&mask) ? NULL : craft_item_registry_get(self->items, mask.item);

		if (def != NULL && g_strcmp0(def->name, "gas_mask") == 0)
		{
			mask.damage += MASK_WEAR;
			if (mask.damage >= def->durability)
				say(s, "The filter of your gas mask is used up.");
			craft_inventory_set(s->armour, CRAFT_ARMOUR_FACE, mask.damage >= def->durability ? NULL : &mask);
			s->inv_dirty = TRUE;
			fumes = 0.0;
		}
	}
	else if (own_air)
		fumes = 0.0;
	if (living && fumes >= g->bad[1])
	{
		/* (0.104) the first breaths of it harm less, however thick it is: beside a
		 * furnace in a hole of three blocks each took five from the start, and who
		 * had read the warning was dead */
		if (++s->fume_seconds % 3u == 0)
			craft_player_hurt_by(self, region, s, MIN(1.0 + MIN(floor(fumes / g->bad[1]) - 1.0, 4.0), (gdouble)(s->fume_seconds / 3u)), "fumes");
		if (s->fume_seconds == 1)
			say(s, "The fumes are killing you. Get out, or let air in.");
	}
	else if (living && fumes >= g->bad[0])
	{
		if (!s->fume_warned)
			say(s, "Your head aches: something burns in here, and the fumes stay. Open a door.");
		s->fume_warned = TRUE;
		s->fume_seconds = 0;
	}
	else
	{
		s->fume_seconds = 0;
		s->fume_warned = FALSE;
	}

	/* the client: numbers for a meter, a haze for everybody */
	meter = carries(self, s, "gas_meter");
	if (fumes >= g->bad[0] * 0.5 || oxygen < 20.5 || gas > 0.1 || s->gases_told != meter || s->gases_shown)
	{
		gboolean shown = fumes >= 0.005 || oxygen < 20.9 || gas >= 0.05;

		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_GASES, "(dddbd)", fumes, oxygen, gas, meter,
		                                              CLAMP(fumes / MAX(g->bad[1], 1.0e-6), 0.0, 1.0)));
		s->gases_told = meter;
		s->gases_shown = shown;
	}
}

/**
 * craft_gases_smothers: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Returns: whether the air there is too thin for a fire
 */
gboolean
craft_gases_smothers(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	CraftGases *g = self->gases;
	gboolean out = FALSE;
	gint at[3];
	Room *r;

	if (g == NULL || !g->on || g->rooms->len == 0 || !mouth(region, x, y, z, at))
		return FALSE;
	g_mutex_lock(&g->lock);
	r = room_at(self, region, at[0], at[1], at[2], FALSE);
	if (r != NULL)
		out = 100.0 * (OXYGEN - r->used / MAX(r->cells->len, 1u)) < g->thin[1];
	g_mutex_unlock(&g->lock);
	return out;
}

/**
 * craft_gases_get_n_rooms: (skip)
 * @self: the server
 *
 * Returns: how many rooms have something in their air (for tests)
 */
guint
craft_gases_get_n_rooms(
	CraftServer *self
){
	guint n = 0;

	if (self->gases == NULL)
		return 0;
	g_mutex_lock(&self->gases->lock);
	n = self->gases->rooms->len;
	g_mutex_unlock(&self->gases->lock);
	return n;
}

/* ── beginning and end ───────────────────────────────────────────────── */

/* two or three numbers of a list */
static void
list(
	YamlMapping *top,
	const gchar *key,
	gdouble     *out,
	guint        n
){
	YamlSequence *s = (top != NULL && yaml_mapping_has_member(top, key)) ? yaml_mapping_get_sequence_member(top, key) : NULL;
	guint i;

	for (i = 0; s != NULL && i < n && i < yaml_sequence_get_length(s); i++)
	{
		gdouble v = yaml_sequence_get_double_element(s, i);

		if (isfinite(v))
			out[i] = MAX(v, 0.0);
	}
}

static gdouble
number(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback,
	gdouble      least,
	gdouble      most
){
	gdouble v = (m != NULL && yaml_mapping_has_member(m, key)) ? yaml_mapping_get_double_member(m, key) : fallback;

	return isfinite(v) ? CLAMP(v, least, most) : fallback;
}

/**
 * craft_gases_init: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Returns: %FALSE when data/gases.yaml is broken
 */
gboolean
craft_gases_init(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "gases.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	CraftGases *g = g_new0(CraftGases, 1);
	YamlNode *root;
	YamlMapping *top = NULL;
	YamlMapping *m;
	YamlSequence *flames;
	guint i;

	g_mutex_init(&g->lock);
	g->rooms = g_ptr_array_new_with_free_func(room_free);
	g->cells = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	g->airing[0] = 75.0;
	g->airing[1] = 25.0;
	g->airing[2] = 4.0;
	g->bad[0] = 0.12;
	g->bad[1] = 0.35;
	g->thin[0] = 15.0;
	g->thin[1] = 13.5;
	g->burns[0] = 5.0;
	g->burns[1] = 15.0;
	g->seam_gas[0] = 3.0;
	g->seam_gas[1] = 7.0;
	self->gases = g;
	g->on = craft_config_get_boolean(self->config, "server.gameplay.gases");
	if (g_file_test(path, G_FILE_TEST_EXISTS))
	{
		if (!yaml_parser_load_from_file(parser, path, &local))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
			return FALSE;
		}
		root = yaml_parser_get_root(parser);
		if (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
			top = yaml_node_get_mapping(root);
	}
	g->most = (guint)number(top, "most", 260.0, 8.0, 4096.0);
	g->fumes = number(top, "fumes", 0.003, 0.0, 10.0);
	g->oxygen = number(top, "oxygen", 0.02, 0.0, 10.0);
	list(top, "bad", g->bad, 2);
	list(top, "thin", g->thin, 2);
	list(top, "burns", g->burns, 2);
	m = (top != NULL && yaml_mapping_has_member(top, "airing")) ? yaml_mapping_get_mapping_member(top, "airing") : NULL;
	g->airing[0] = number(m, "shut", g->airing[0], 0.1, 1.0e6);
	g->airing[1] = number(m, "big", g->airing[1], 0.1, 1.0e6);
	g->airing[2] = number(m, "sky", g->airing[2], 0.1, 1.0e6);
	m = (top != NULL && yaml_mapping_has_member(top, "seam")) ? yaml_mapping_get_mapping_member(top, "seam") : NULL;
	g->seam_below = (gint)number(m, "below", 46.0, -100000.0, 100000.0);
	g->seam_chance = number(m, "chance", 0.0, 0.0, 1.0);
	g->bang = number(m, "bang", 0.6, 0.0, 100.0);
	g->most_bang = number(m, "most_bang", 4.0, 1.0, CRAFT_MAX_EXPLOSION_POWER);
	list(m, "gas", g->seam_gas, 2);
	g->seam_gas[1] = MAX(g->seam_gas[1], g->seam_gas[0]);
	flames = (top != NULL && yaml_mapping_has_member(top, "flames")) ? yaml_mapping_get_sequence_member(top, "flames") : NULL;
	for (i = 0; flames != NULL && i < yaml_sequence_get_length(flames) && g->n_flames < FLAMES_MOST; i++)
	{
		const gchar *name = yaml_sequence_get_string_element(flames, i);
		guint16 id = (name != NULL) ? lrg_voxel_block_registry_lookup(self->registry, name) : LRG_VOXEL_AIR;

		if (id != LRG_VOXEL_AIR)
			g->flames[g->n_flames++] = id;
	}
	g->seam = lrg_voxel_block_registry_lookup(self->registry, "coal_ore");
	return TRUE;
}

/**
 * craft_gases_free: (skip)
 * @self: the server
 */
void
craft_gases_free(
	CraftServer *self
){
	CraftGases *g = self->gases;

	if (g == NULL)
		return;
	g_hash_table_unref(g->cells);
	g_ptr_array_unref(g->rooms);
	g_mutex_clear(&g->lock);
	g_clear_pointer(&self->gases, g_free);
}
