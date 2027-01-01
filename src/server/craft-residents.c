/* craft-residents.c - the people of a living town (0.77)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Who lives in a settlement and what they do when is worked out
 * (craft-town-life.c); this puts those near a player into the world as
 * people (CraftHuman), where their day has them, and walks them to the
 * next place.  Away from players a resident costs nothing.
 *
 * The way somewhere has two parts: the town's streets, which the
 * generator knows (craft_world_generator_town_route()), and each short leg
 * between two points of it, searched for block by block, through doors
 * and up stairs.
 *
 * Threads: a town's lots and people never change once made and are read
 * freely; who is out and who is dead is under the lock.  A CraftTownLife
 * belongs to its person, and so to the thread ticking their region.
 */

#include "craft-server-private.h"
#include <math.h>
#include <string.h>

#define MAX_PEOPLE     (400)
#define APPEAR_RANGE   (64)      /* they are put in the world this near a player */
#define LEAVE_RANGE    (96.0)    /* and leave it this far from everyone */
#define SEARCH_NODES   (2500)    /* cells a search for a way may look at */
#define PER_SECOND     (4)       /* how many appear at once */
#define LAMP_RANGE     (56)      /* blocks from a player its street lights are switched */
#define LAMP_BANDS     (6)       /* one of this many strips of them a second */
#define DUSK           (12300)
#define DAWN           (23400)

typedef struct
{
	gint64   key;
	gint     cx;
	gint     cz;
	gint     half;
	gint     ground;
	GArray  *lots;      /* CraftTownLot */
	GArray  *people;    /* CraftTownResident */
	guint8  *out;       /* (lock) each: in the world now */
	guint32 *dead;      /* (lock) each: 0: well; else the day they are back, plus one; GONE: never */
	GHashTable *memory; /* (lock) player name → Memory */
} Town;

#define FURNITURE_IDS (4096)

/* what a table is to a grown-up: gone round, never over */
static const gchar *const furniture[] = {
	"food_shelf", "snack_shelf", "fridge", "chest_freezer", "checkout_counter", "kitchen_cabinet", "locker", "gun_rack",
	"office_desk", "dumpster", "bed", "table", "chair", "bench", "bookshelf", "barrel", "toolbox", "fuel_pump", "mailbox",
	"fire_hydrant", "workbench", "furnace", "stove", "sink", "chest", "crate", "trade_stall", "wood_fence", "car_body_red",
	"car_body_rust", "car_tyre", "car_trunk", "hay_bale", "car_wreck_red", "car_wreck_blue", "car_wreck_rust", "car_wreck_taxi",
	"pickup_wreck_white", "pickup_wreck_green", "wreck_body", "wreck_tail", "wreck_cabin", "wreck_boot", "wreck_trunk"
};

struct _CraftResidents
{
	CraftServer *server;    /* (unowned) */
	GMutex      lock;
	GHashTable *towns;      /* gint64 centre key → Town; never removed while running */
	guint16     door;
	guint16     door_open;
	guint16     street_light;
	guint16     bed;
	guint16     counter;
	guint16     desk;
	guint8      furniture[FURNITURE_IDS];   /* 1: nobody walks over it */
};

#define ALARM_SECONDS (30)

struct _CraftTownLife
{
	CraftResidents *home;       /* (unowned) the server's */
	Town           *town;       /* (unowned) */
	guint           who;
	CraftTownDoing  doing;
	gint            place;      /* a lot, -1 for the middle of town */
	gboolean        settled;    /* it is where it should be */
	GArray         *way;        /* gint[3]: points along the streets, the spot last */
	guint           way_at;
	GArray         *leg;        /* gint[3]: the cells to the next point */
	guint           leg_at;
	guint64         think_at;
	gdouble         last[2];
	guint           still;      /* ticks without getting anywhere */
	guint           fails;
	gint            opened[3];  /* the door it opened */
	gboolean        has_opened;
	gint            alarm_place; /* the lot something is wrong at (0.97, guards) */
	gint            alarm_at[3]; /* the spot */
	guint64         alarm_until; /* region tick; 0: nothing is */
	guint           alarm_ticks; /* how long one lasts */
	guint64         alarm_plan;  /* no new way before this region tick */
	gdouble         alarm_from[2]; /* where it was when the way was planned */
	CraftBlockEntity *stall;    /* (owned) (nullable) what they trade, once asked */
};

static void memory_free(gpointer data);
static void remember(CraftServer *self, Town *t, guint who, const gchar *player, CraftTownDeed deed);

static guint64
today(
	CraftServer *self
){
	return craft_server_get_level_time(self) / 24000;
}

static void
town_free(
	gpointer data
){
	Town *t = data;

	g_array_unref(t->lots);
	g_array_unref(t->people);
	g_free(t->out);
	g_free(t->dead);
	g_hash_table_unref(t->memory);
	g_free(t);
}

/**
 * craft_residents_init: (skip)
 * @self: the server
 */
void
craft_residents_init(
	CraftServer *self
){
	CraftResidents *r = g_new0(CraftResidents, 1);
	guint i;

	r->server = self;
	g_mutex_init(&r->lock);
	r->towns = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, town_free);
	r->door = lrg_voxel_block_registry_lookup(self->registry, "door");
	r->door_open = lrg_voxel_block_registry_lookup(self->registry, "door_open");
	r->street_light = lrg_voxel_block_registry_lookup(self->registry, "street_light");
	r->bed = lrg_voxel_block_registry_lookup(self->registry, "bed");
	r->counter = lrg_voxel_block_registry_lookup(self->registry, "checkout_counter");
	r->desk = lrg_voxel_block_registry_lookup(self->registry, "office_desk");
	for (i = 0; i < G_N_ELEMENTS(furniture); i++)
	{
		guint16 id = lrg_voxel_block_registry_lookup(self->registry, furniture[i]);

		if (id != LRG_VOXEL_AIR && id < FURNITURE_IDS)
			r->furniture[id] = 1;
	}
	/* the other half of a fridge or a bed is furniture too (0.82) */
	{
		guint k;

		for (k = 1; k < MIN((guint)FURNITURE_IDS, lrg_voxel_block_registry_get_count(self->registry)); k++)
		{
			guint16 whole = craft_parts_whole(self->parts, (guint16)k);

			if (whole < FURNITURE_IDS && r->furniture[whole] != 0)
				r->furniture[k] = r->furniture[whole];
		}
	}
	self->residents = r;
}

/**
 * craft_residents_free: (skip)
 * @self: the server
 *
 * After the regions (and so every person) are gone.
 */
void
craft_residents_free(
	CraftServer *self
){
	CraftResidents *r = self->residents;

	if (r == NULL)
		return;
	self->residents = NULL;
	g_hash_table_unref(r->towns);
	g_mutex_clear(&r->lock);
	g_free(r);
}

/**
 * craft_residents_peopled: (skip)
 * @self: the server
 * @cls: a settlement's class
 *
 * Returns: whether the world's mode has residents in such settlements
 */
gboolean
craft_residents_peopled(
	CraftServer *self,
	const gchar *cls
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);

	return ms != NULL && cls != NULL && ms->town_resident != NULL && ms->town_classes != NULL &&
	       g_strv_contains((const gchar *const *)ms->town_classes, cls);
}

/**
 * craft_residents_anywhere: (skip)
 * @self: the server
 *
 * Returns: whether this world has towns with people in them at all
 */
gboolean
craft_residents_anywhere(
	CraftServer *self
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);

	return self->residents != NULL && self->generator != NULL && craft_world_generator_city_cell(self->generator) != 0 && ms != NULL &&
	       ms->town_resident != NULL && ms->town_classes != NULL && ms->town_classes[0] != NULL;
}

/* the town at a centre, its people worked out on the first visit */
static Town *
town_at(
	CraftServer *self,
	gint         cx,
	gint         cz,
	gint         half,
	gint         ground
){
	CraftResidents *r = self->residents;
	gint64 key = ((gint64)cx << 32) ^ (gint64)(guint32)cz;
	Town *t;
	Town *made;

	g_mutex_lock(&r->lock);
	t = g_hash_table_lookup(r->towns, &key);
	g_mutex_unlock(&r->lock);
	if (t != NULL)
		return t;
	/* made outside the lock: a metro's lots take a few milliseconds */
	made = g_new0(Town, 1);
	made->key = key;
	made->cx = cx;
	made->cz = cz;
	made->half = half;
	made->ground = ground;
	made->lots = craft_world_generator_town_lots(self->generator, cx, cz);
	made->people = craft_town_population(made->lots, MAX_PEOPLE);
	made->out = g_new0(guint8, made->people->len + 1);
	made->dead = g_new0(guint32, made->people->len + 1);
	made->memory = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, memory_free);
	g_mutex_lock(&r->lock);
	t = g_hash_table_lookup(r->towns, &key);
	if (t == NULL)
	{
		g_hash_table_insert(r->towns, g_memdup2(&key, sizeof key), made);
		t = g_steal_pointer(&made);
	}
	g_mutex_unlock(&r->lock);
	/* another region was quicker */
	g_clear_pointer(&made, town_free);
	return t;
}

/* killed by a player: not coming back.  Whoever a monster got is only hurt, and three days in bed */
#define GONE      (G_MAXUINT32)
#define DAYS_HURT (3)

/* ========================================================================
 * where one can stand, and the way there
 * ======================================================================== */

static gboolean
cell_loaded(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	return lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT);
}

/* a body fits through: nothing solid, no water, or a door it can open */
static gboolean
passable(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 id;

	if (!cell_loaded(region, x, y, z))
		return FALSE;
	id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	if (id == LRG_VOXEL_AIR || id == self->residents->door)
		return TRUE;
	return !lrg_voxel_block_registry_is_collidable(self->registry, id) && !lrg_voxel_block_registry_is_fluid(self->registry, id);
}

static gboolean
stands(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 under;

	if (!passable(self, region, x, y, z) || !passable(self, region, x, y + 1, z) || !cell_loaded(region, x, y - 1, z))
		return FALSE;
	under = lrg_voxel_world_get_voxel(region->world, x, y - 1, z);
	return lrg_voxel_block_registry_is_collidable(self->registry, under) &&
	       (under >= FURNITURE_IDS || self->residents->furniture[under] == 0);
}

typedef struct
{
	gint x;
	gint y;
	gint z;
	gint cost;
	gint from;
} Node;

typedef struct
{
	gint score;
	gint node;
} Open;

static void
heap_push(
	GArray *heap,
	gint    score,
	gint    node
){
	Open o = { 0, 0 };
	guint i;

	o.score = score;
	o.node = node;
	g_array_append_val(heap, o);
	for (i = heap->len - 1; i > 0 && g_array_index(heap, Open, (i - 1) / 2).score > score; i = (i - 1) / 2)
		g_array_index(heap, Open, i) = g_array_index(heap, Open, (i - 1) / 2);
	g_array_index(heap, Open, i) = o;
}

static gint
heap_pop(
	GArray *heap
){
	gint top = g_array_index(heap, Open, 0).node;
	Open last = g_array_index(heap, Open, heap->len - 1);
	guint i = 0;

	g_array_set_size(heap, heap->len - 1);
	while (heap->len > 0)
	{
		guint c = 2 * i + 1;

		if (c + 1 < heap->len && g_array_index(heap, Open, c + 1).score < g_array_index(heap, Open, c).score)
			c++;
		if (c >= heap->len || g_array_index(heap, Open, c).score >= last.score)
			break;
		g_array_index(heap, Open, i) = g_array_index(heap, Open, c);
		i = c;
	}
	if (heap->len > 0)
		g_array_index(heap, Open, i) = last;
	return top;
}

/*
 * find_way:
 *
 * The cells from one to another (A*), a step up or two down at a time;
 * within @near of the goal will do.
 *
 * Returns: (transfer full) (nullable): the cells after the first
 */
static GArray *
find_way(
	CraftServer     *self,
	CraftTickRegion *region,
	const gint      *from,
	const gint      *to,
	gint             near
){
	static const gint dirs[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
	static const gint steps[4] = { 0, 1, -1, -2 };
	g_autoptr(GArray) nodes = g_array_new(FALSE, FALSE, sizeof(Node));
	g_autoptr(GArray) heap = g_array_new(FALSE, FALSE, sizeof(Open));
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	Node first = { 0, 0, 0, 0, -1 };
	gint64 key;
	gint end = -1;

	first.x = from[0];
	first.y = from[1];
	first.z = from[2];
	g_array_append_val(nodes, first);
	key = craft_block_key(first.x, first.y, first.z);
	g_hash_table_insert(seen, g_memdup2(&key, sizeof key), GINT_TO_POINTER(1));
	heap_push(heap, 0, 0);
	while (heap->len > 0 && nodes->len < SEARCH_NODES)
	{
		gint at = heap_pop(heap);
		Node n = g_array_index(nodes, Node, at);
		guint d;

		if (ABS(n.x - to[0]) <= near && ABS(n.z - to[2]) <= near && ABS(n.y - to[1]) <= 1)
		{
			end = at;
			break;
		}
		for (d = 0; d < G_N_ELEMENTS(dirs); d++)
		{
			guint k;

			for (k = 0; k < G_N_ELEMENTS(steps); k++)
			{
				Node m;
				gpointer had;

				m.x = n.x + dirs[d][0];
				m.y = n.y + steps[k];
				m.z = n.z + dirs[d][1];
				if (!stands(self, region, m.x, m.y, m.z))
					continue;
				/* room to climb, or to step off */
				if ((steps[k] > 0 && !passable(self, region, n.x, n.y + 2, n.z)) ||
				    (steps[k] < 0 && !passable(self, region, m.x, n.y + 1, m.z)) ||
				    (steps[k] == -2 && !passable(self, region, m.x, n.y, m.z)))
					break;
				m.cost = n.cost + 2 + ABS(steps[k]);
				m.from = at;
				key = craft_block_key(m.x, m.y, m.z);
				had = g_hash_table_lookup(seen, &key);
				if (had != NULL && GPOINTER_TO_INT(had) <= m.cost + 1)
					break;
				g_hash_table_replace(seen, g_memdup2(&key, sizeof key), GINT_TO_POINTER(m.cost + 1));
				g_array_append_val(nodes, m);
				heap_push(heap, m.cost + 2 * (ABS(m.x - to[0]) + ABS(m.y - to[1]) + ABS(m.z - to[2])), (gint)nodes->len - 1);
				break;
			}
		}
	}
	if (end < 0)
		return NULL;
	{
		GArray *way = g_array_new(FALSE, FALSE, 3 * sizeof(gint));
		gint i;

		for (i = end; i > 0; i = g_array_index(nodes, Node, i).from)
			g_array_prepend_vals(way, &g_array_index(nodes, Node, i), 1);
		return way;
	}
}

/* a cell to stand in beside a block */
static gboolean
beside(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint            from,
	gint            *out
){
	static const gint around[4][2] = { { 0, 1 }, { 1, 0 }, { -1, 0 }, { 0, -1 } };
	guint i;

	/* (@from: sides before it are passed over) */
	for (i = from; i < G_N_ELEMENTS(around); i++)
		if (stands(self, region, x + around[i][0], y, z + around[i][1]))
		{
			out[0] = x + around[i][0];
			out[1] = y;
			out[2] = z + around[i][1];
			return TRUE;
		}
	return FALSE;
}

/*
 * find_spot:
 *
 * Where in a lot someone does what they do: beside a bed of their own, at
 * a counter or a desk, else anywhere on the ground floor.  Beds are looked
 * for on the first three floors.
 */
static gboolean
find_spot(
	CraftServer             *self,
	CraftTickRegion         *region,
	const Town              *t,
	const CraftTownResident *who,
	gint                     place,
	CraftTownDoing           doing,
	guint32                  roll,
	gint                    *out
){
	CraftResidents *r = self->residents;
	const CraftTownLot *l;
	gint box[4];
	guint16 want[2] = { LRG_VOXEL_AIR, LRG_VOXEL_AIR };
	guint i;

	if (place < 0 || place >= (gint)t->lots->len)
	{
		/* the middle of town: a street there */
		box[0] = t->cx - 12;
		box[1] = t->cz - 12;
		box[2] = t->cx + 12;
		box[3] = t->cz + 12;
		l = NULL;
	}
	else
	{
		l = &g_array_index(t->lots, CraftTownLot, place);
		box[0] = l->x0;
		box[1] = l->z0;
		box[2] = l->x1;
		box[3] = l->z1;
	}
	/* 1. the fixture it goes with */
	if (doing == CRAFT_TOWN_DOING_SLEEP)
		want[0] = r->bed;
	else if (doing == CRAFT_TOWN_DOING_WORK)
	{
		want[0] = r->counter;
		want[1] = r->desk;
	}
	if (l != NULL && want[0] != LRG_VOXEL_AIR)
	{
		gint found[16][3];
		guint n = 0;
		gint top = l->ground + 1 + MIN(l->floors, 3) * MAX(l->floor_height, 3);
		gint x;
		gint y;
		gint z;

		for (y = l->ground + 1; y < top && n < G_N_ELEMENTS(found); y++)
			for (x = box[0]; x <= box[2] && n < G_N_ELEMENTS(found); x++)
				for (z = box[1]; z <= box[3] && n < G_N_ELEMENTS(found); z++)
				{
					guint16 id;

					if (!cell_loaded(region, x, y, z))
						continue;
					id = lrg_voxel_world_get_voxel(region->world, x, y, z);
					if (id == LRG_VOXEL_AIR || (id != want[0] && id != want[1] && !(want[0] == r->bed && craft_parts_is_bed(self->parts, id))) || !beside(self, region, x, y, z, 0, found[n]))
						continue;
					n++;
					/* two at one desk each have a side of it */
					if (id == r->desk && n < G_N_ELEMENTS(found) && beside(self, region, x, y, z, 1, found[n]) &&
					    memcmp(found[n], found[n - 1], sizeof found[n]) != 0)
						n++;
				}
		if (n > 0)
		{
			memcpy(out, found[who->id % n], 3 * sizeof(gint));
			return TRUE;
		}
	}
	/* 2. anywhere there */
	for (i = 0; i < 48; i++)
	{
		gint x = box[0] + (gint)((roll + i * 7919u) % (guint)(box[2] - box[0] + 1));
		gint z = box[1] + (gint)((roll / 97u + i * 104729u) % (guint)(box[3] - box[1] + 1));

		if (stands(self, region, x, t->ground + 1, z))
		{
			out[0] = x;
			out[1] = t->ground + 1;
			out[2] = z;
			return TRUE;
		}
	}
	return FALSE;
}

/* ========================================================================
 * a day
 * ======================================================================== */

static guint32
roll_of(
	const CraftTownResident *who,
	guint64                  part
){
	return (who->hash ^ (guint32)part * 2654435761u) * 2246822519u >> 1;
}

/* what one does now, and where: guards and builders go about the town */
static void
plan_now(
	CraftServer             *self,
	const Town              *t,
	const CraftTownResident *who,
	CraftTownDoing          *doing,
	gint                    *place
){
	guint64 now = craft_server_get_level_time(self);
	CraftWeather w;

	craft_server_weather_at(self, t->cx, t->cz, &w);
	*doing = craft_town_resident_plan(who, now, w.kind != CRAFT_WEATHER_CLEAR && w.intensity > 0.2);
	*place = craft_town_resident_place(who, t->lots, *doing, now);
	if (*doing == CRAFT_TOWN_DOING_WORK && (who->job == CRAFT_TOWN_JOB_GUARD || who->job == CRAFT_TOWN_JOB_BUILDER))
		*place = (gint)(roll_of(who, now / 1500) % t->lots->len);
}

/* the building a point is in; -1 for none */
static gint
lot_of(
	const Town *t,
	gint        x,
	gint        z
){
	guint i;

	for (i = 0; i < t->lots->len; i++)
	{
		const CraftTownLot *l = &g_array_index(t->lots, CraftTownLot, i);

		if (l->floors > 0 && x >= l->x0 && x <= l->x1 && z >= l->z0 && z <= l->z1)
			return (gint)i;
	}
	return -1;
}

static void
add_point(
	GArray *way,
	gint    x,
	gint    y,
	gint    z
){
	gint p[3];

	p[0] = x;
	p[1] = y;
	p[2] = z;
	g_array_append_vals(way, p, 1);
}

/* the way from where it stands to where it should be: out, along the streets, in */
static void
set_out(
	CraftServer   *self,
	CraftTownLife *life,
	const gint    *at
){
	const Town *t = life->town;
	gint here = lot_of(t, at[0], at[2]);
	gint from[2];
	gint to[2];

	g_array_set_size(life->way, 0);
	g_array_set_size(life->leg, 0);
	life->way_at = life->leg_at = 0;
	life->settled = FALSE;
	life->still = 0;
	if (here >= 0 && here == life->place)
		return;   /* already inside: only the spot */
	from[0] = at[0];
	from[1] = at[2];
	if (here >= 0)
	{
		const CraftTownLot *l = &g_array_index(t->lots, CraftTownLot, here);

		add_point(life->way, l->front[0], t->ground + 1, l->front[1]);
		from[0] = l->front[0];
		from[1] = l->front[1];
	}
	to[0] = t->cx;
	to[1] = t->cz;
	if (life->place >= 0)
	{
		const CraftTownLot *l = &g_array_index(t->lots, CraftTownLot, life->place);

		to[0] = l->front[0];
		to[1] = l->front[1];
	}
	{
		g_autoptr(GArray) street = craft_world_generator_town_route(self->generator, from[0], from[1], to[0], to[1]);
		guint i;

		for (i = 0; street != NULL && i < street->len; i++)
			add_point(life->way, g_array_index(street, CraftTownPoint, i).x, t->ground + 1, g_array_index(street, CraftTownPoint, i).z);
	}
}

/* shuts the door it opened once it is through */
static void
shut_behind(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftTownLife   *life,
	const gdouble   *pos,
	gboolean         now
){
	gint *d = life->opened;

	if (!life->has_opened || (!now && hypot(pos[0] - d[0] - 0.5, pos[2] - d[2] - 0.5) < 1.3))
		return;
	life->has_opened = FALSE;
	if (cell_loaded(region, d[0], d[1], d[2]) && lrg_voxel_world_get_voxel(region->world, d[0], d[1], d[2]) == self->residents->door_open)
		craft_nature_toggle_door(self, region, d[0], d[1], d[2]);
}

/**
 * craft_town_life_same_town: (skip)
 * @a: a resident's life
 * @b: another's
 *
 * Returns: whether both live in the same town
 */
gboolean
craft_town_life_same_town(
	CraftTownLife *a,
	CraftTownLife *b
){
	return a != NULL && b != NULL && a->town == b->town;
}

/**
 * craft_town_life_alarm: (skip)
 * @life: a guard's life
 * @self: the server
 * @region: the region they are in (its thread)
 * @at: (array fixed-size=3): where something is wrong
 *
 * They go there (0.97): by the streets to the front of the building nearest
 * to it, and from there to the spot.  Whom they see on the way they fight.
 * Unless somebody calls again it is over after half a minute.
 */
void
craft_town_life_alarm(
	CraftTownLife   *life,
	CraftServer     *self,
	CraftTickRegion *region,
	const gdouble   *at
){
	const Town *t = life->town;
	gdouble best = G_MAXDOUBLE;
	gint place = -1;
	guint i;

	for (i = 0; i < t->lots->len; i++)
	{
		const CraftTownLot *l = &g_array_index(t->lots, CraftTownLot, i);
		gdouble d = hypot(l->front[0] + 0.5 - at[0], l->front[1] + 0.5 - at[2]);

		if (l->floors > 0 && d < best)
		{
			best = d;
			place = (gint)i;
		}
	}
	/* (too far out: no matter of the town's) */
	if (place < 0 || best > 48.0)
		return;
	/* there already, and it has moved on: after it.  Not for a step, nor more
	 * than once a second: a foe in sight that cannot be got at would be
	 * looked for a way to on every tick */
	if (!craft_town_life_alarmed(life, region) ||
	    ((life->alarm_place != place ||
	      (life->settled && hypot(life->alarm_from[0] - at[0], life->alarm_from[1] - at[2]) > 2.0)) &&
	     /* (another region counts its own ticks) */
	     (region->ticks >= life->alarm_plan || life->alarm_plan > region->ticks + MAX(self->tick_rate, 1u))))
	{
		life->think_at = 0;
		life->place = -2;   /* (none: the way is planned anew) */
		life->alarm_plan = region->ticks + MAX(self->tick_rate, 1u);
		life->alarm_from[0] = at[0];
		life->alarm_from[1] = at[2];
	}
	life->alarm_place = place;
	life->alarm_at[0] = (gint)floor(at[0]);
	life->alarm_at[1] = (gint)floor(at[1] + 0.01);
	life->alarm_at[2] = (gint)floor(at[2]);
	life->alarm_ticks = ALARM_SECONDS * MAX(self->tick_rate, 1u);
	life->alarm_until = region->ticks + life->alarm_ticks;
}

/**
 * craft_town_life_other_house: (skip)
 * @life: a resident's life
 * @from: (array fixed-size=3): where they are
 * @at: (array fixed-size=3): a place
 *
 * Returns: whether it is in one of their town's buildings, and they are not
 */
gboolean
craft_town_life_other_house(
	CraftTownLife *life,
	const gdouble *from,
	const gdouble *at
){
	gint there = lot_of(life->town, (gint)floor(at[0]), (gint)floor(at[2]));

	return there >= 0 && lot_of(life->town, (gint)floor(from[0]), (gint)floor(from[2])) != there;
}

/**
 * craft_town_life_alarm_near: (skip)
 * @life: a guard's life, alarmed
 * @at: (array fixed-size=3): a place
 *
 * Returns: whether what they are called to is about there
 */
gboolean
craft_town_life_alarm_near(
	CraftTownLife *life,
	const gdouble *at
){
	return hypot(life->alarm_at[0] + 0.5 - at[0], life->alarm_at[2] + 0.5 - at[2]) < 12.0;
}

/**
 * craft_town_life_alarmed: (skip)
 * @life: a resident's life
 * @region: the region they are in
 *
 * Returns: whether they are on their way to an alarm
 */
gboolean
craft_town_life_alarmed(
	CraftTownLife   *life,
	CraftTickRegion *region
){
	/* (another region counts its own ticks) */
	return life->alarm_until > region->ticks && life->alarm_until <= region->ticks + life->alarm_ticks;
}

/**
 * craft_town_life_tick: (skip)
 * @life: a resident's life
 * @self: the server
 * @region: the region they are in (its thread)
 * @pos: where they stand; moved when they were stuck out of sight
 * @goal: (out caller-allocates) (array fixed-size=3): where to walk now
 *
 * One tick of an ordinary day.
 *
 * Returns: whether they walk (toward @goal); they stand otherwise
 */
gboolean
craft_town_life_tick(
	CraftTownLife   *life,
	CraftServer     *self,
	CraftTickRegion *region,
	gdouble         *pos,
	gdouble         *goal
){
	const Town *t = life->town;
	const CraftTownResident *who = &g_array_index(t->people, CraftTownResident, life->who);
	gint at[3];

	at[0] = (gint)floor(pos[0]);
	at[1] = (gint)floor(pos[1] + 0.01);
	at[2] = (gint)floor(pos[2]);
	shut_behind(self, region, life, pos, FALSE);

	/* 1. once a second: is it time for something else? */
	if (region->ticks >= life->think_at)
	{
		CraftTownDoing doing;
		gint place;

		life->think_at = region->ticks + 20;
		plan_now(self, t, who, &doing, &place);
		if (craft_town_life_alarmed(life, region))
		{
			doing = CRAFT_TOWN_DOING_WORK;
			place = life->alarm_place;
		}
		if (doing != life->doing || place != life->place || (life->fails > 0 && life->settled))
		{
			life->doing = doing;
			life->place = place;
			life->fails = 0;
			set_out(self, life, at);
		}
		/* about the place, now and then: not in bed, nor behind a counter */
		else if (life->settled && doing != CRAFT_TOWN_DOING_SLEEP && doing != CRAFT_TOWN_DOING_WORK && g_random_int_range(0, 15) == 0)
			set_out(self, life, at);
	}
	if (life->settled)
		return FALSE;

	/* 2. the next leg */
	if (life->leg_at >= life->leg->len)
	{
		gint to[3];
		gboolean last = life->way_at >= life->way->len;
		g_autoptr(GArray) leg = NULL;

		if (!last)
			memcpy(to, &g_array_index(life->way, gint, 0) + 3 * life->way_at, sizeof to);
		else if (craft_town_life_alarmed(life, region))
			memcpy(to, life->alarm_at, sizeof to);
		else if (!find_spot(self, region, t, who, life->place, life->doing, (guint32)g_random_int() >> 1, to))
		{
			life->settled = TRUE;
			life->fails++;
			return FALSE;
		}
		/* what is not loaded is waited for */
		if (!cell_loaded(region, to[0], to[1], to[2]))
			return FALSE;
		if (last && craft_town_life_alarmed(life, region))
		{
			/* an alarm between a table and a wall: beside it will do, but in
			 * the same house, not at the other side of its wall; or anywhere
			 * in it.  One search a tick: the next try is the next one's */
			guint near = MIN(life->fails, 3u);

			/* (in the air, or in something: beside it from the start) */
			if (near == 0 && !stands(self, region, to[0], to[1], to[2]))
				near = life->fails = 1;
			if (near == 3 && !find_spot(self, region, t, who, life->place, life->doing, (guint32)g_random_int() >> 1, to))
			{
				life->settled = TRUE;
				return FALSE;
			}
			leg = find_way(self, region, at, to, (near == 3) ? 0 : (gint)near);
			if (leg != NULL && near < 3)
			{
				/* (no cells: they are that near already) */
				gint x = (leg->len > 0) ? g_array_index(leg, gint, leg->len * 3 - 3) : at[0];
				gint z = (leg->len > 0) ? g_array_index(leg, gint, leg->len * 3 - 1) : at[2];

				if (lot_of(t, x, z) != lot_of(t, to[0], to[2]))
					g_clear_pointer(&leg, g_array_unref);
			}
		}
		else
			leg = find_way(self, region, at, to, last ? 0 : 1);
		life->leg_at = 0;
		g_array_set_size(life->leg, 0);
		if (leg != NULL)
			g_array_append_vals(life->leg, leg->data, leg->len);
		else
			life->fails++;
		if (leg == NULL && life->fails > 6)
		{
			/* no way there: nobody looking, it is there; else it stays where it is */
			gboolean seen = FALSE;
			guint i;

			for (i = 0; i < region->sessions->len; i++)
			{
				CraftSession *s = g_ptr_array_index(region->sessions, i);

				seen |= hypot(s->pos[0] - pos[0], s->pos[2] - pos[2]) < 32.0 || hypot(s->pos[0] - to[0], s->pos[2] - to[2]) < 32.0;
			}
			if (!seen && stands(self, region, to[0], to[1], to[2]))
			{
				pos[0] = to[0] + 0.5;
				pos[1] = to[1];
				pos[2] = to[2] + 0.5;
			}
			life->fails = 1;
			life->settled = last || !seen;
			return FALSE;
		}
		if (!last)
			life->way_at++;
		else if (life->leg->len == 0)
			life->settled = leg != NULL;
		if (life->leg->len == 0)
			return FALSE;
	}

	/* 3. along it */
	{
		const gint *c = &g_array_index(life->leg, gint, 0) + 3 * life->leg_at;

		if (hypot(c[0] + 0.5 - pos[0], c[2] + 0.5 - pos[2]) < 0.3)
		{
			life->leg_at++;
			life->still = 0;
			if (life->leg_at >= life->leg->len)
			{
				life->settled = life->way_at >= life->way->len && life->leg->len > 0 &&
				                (life->place < 0 || lot_of(t, at[0], at[2]) == life->place ||
				                 g_array_index(t->lots, CraftTownLot, life->place).floors == 0);
				return FALSE;
			}
			c += 3;
		}
		/* a door in the way */
		if (lrg_voxel_world_get_voxel(region->world, c[0], c[1], c[2]) == self->residents->door)
		{
			shut_behind(self, region, life, pos, TRUE);
			craft_nature_toggle_door(self, region, c[0], c[1], c[2]);
			memcpy(life->opened, c, sizeof life->opened);
			life->has_opened = TRUE;
		}
		goal[0] = c[0] + 0.5;
		goal[1] = c[1];
		goal[2] = c[2] + 0.5;
	}
	/* 4. held up (someone in the way, a block just placed): look again */
	if (hypot(pos[0] - life->last[0], pos[2] - life->last[1]) > 0.4)
	{
		life->last[0] = pos[0];
		life->last[1] = pos[2];
		life->still = 0;
	}
	/* somebody stands where it would: beside them will do */
	else if (++life->still > 15 && life->way_at >= life->way->len && life->leg_at + 1 >= life->leg->len &&
	         (life->place < 0 || lot_of(t, at[0], at[2]) == life->place) &&
	         hypot(goal[0] - pos[0], goal[2] - pos[2]) < 1.3 && pos[1] < goal[1] + 0.4)
	{
		life->still = 0;
		life->settled = TRUE;
		return FALSE;
	}
	else if (life->still > 50)
	{
		life->still = 0;
		life->fails++;
		g_array_set_size(life->leg, 0);
		life->leg_at = 0;
		if (life->way_at > 0)
			life->way_at--;
	}
	return TRUE;
}

/**
 * craft_town_life_free: (skip)
 * @life: a resident's life
 *
 * They leave the world, to be put back when a player comes.
 */
void
craft_town_life_free(
	CraftTownLife *life
){
	g_mutex_lock(&life->home->lock);
	life->town->out[life->who] = FALSE;
	g_mutex_unlock(&life->home->lock);
	g_array_unref(life->way);
	g_array_unref(life->leg);
	g_clear_object(&life->stall);
	g_free(life);
}

/**
 * craft_town_life_died: (skip)
 * @life: a resident's life
 * @self: the server
 * @killer: (nullable): the name of the player who did it
 *
 * They were killed, and the town knows by whom.
 */
void
craft_town_life_died(
	CraftTownLife *life,
	CraftServer   *self,
	const gchar   *killer
){
	g_mutex_lock(&life->home->lock);
	life->town->dead[life->who] = (killer != NULL) ? GONE : (guint32)today(self) + DAYS_HURT + 1;
	if (killer != NULL)
		remember(self, life->town, life->who, killer, CRAFT_TOWN_DEED_KILLING);
	g_mutex_unlock(&life->home->lock);
}

/**
 * craft_town_life_get_resident: (skip)
 * @life: a resident's life
 *
 * Returns: (transfer none): who they are
 */
const CraftTownResident *
craft_town_life_get_resident(
	CraftTownLife *life
){
	return &g_array_index(life->town->people, CraftTownResident, life->who);
}

/**
 * craft_town_life_get_doing: (skip)
 * @life: a resident's life
 * @settled: (out) (optional): whether they are where they do it
 *
 * Returns: what they are about
 */
CraftTownDoing
craft_town_life_get_doing(
	CraftTownLife *life,
	gboolean      *settled
){
	if (settled != NULL)
		*settled = life->settled;
	return life->doing;
}

/* ========================================================================
 * what they remember
 * ======================================================================== */

/* how far news of a deed goes: the one it was done to, their family, who
 * works with them, everyone else in town */
typedef struct
{
	gint self;
	gint family;
	gint work;
	gint town;
} Deed;

static const Deed deeds[] = {
	{ 3,    1,   0,   0 },     /* CRAFT_TOWN_DEED_TRADE */
	{ 8,    4,   2,   1 },     /* CRAFT_TOWN_DEED_HELP */
	{ -14,  -5,  -10, -2 },    /* CRAFT_TOWN_DEED_THEFT */
	{ -35,  -18, -8,  -4 },    /* CRAFT_TOWN_DEED_ASSAULT */
	{ -100, -90, -50, -25 }    /* CRAFT_TOWN_DEED_KILLING */
};

typedef struct
{
	guint64     day;    /* when it last faded */
	GHashTable *who;    /* resident id → score, -100 to 100; none for 0 */
} Memory;

static void
memory_free(
	gpointer data
){
	Memory *m = data;

	g_hash_table_unref(m->who);
	g_free(m);
}

/* (lock) what a town remembers of a player, a fifth of it gone each day */
static Memory *
memory_of(
	CraftServer *self,
	Town        *t,
	const gchar *player,
	gboolean     create
){
	Memory *m = g_hash_table_lookup(t->memory, player);
	guint64 day = today(self);

	if (m == NULL)
	{
		if (!create)
			return NULL;
		m = g_new0(Memory, 1);
		m->day = day;
		m->who = g_hash_table_new(NULL, NULL);
		g_hash_table_insert(t->memory, g_strdup(player), m);
	}
	if (day > m->day)
	{
		gdouble keep = pow(0.8, (gdouble)MIN(day - m->day, 60u));
		GHashTableIter iter;
		gpointer v;

		g_hash_table_iter_init(&iter, m->who);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			gint score = (gint)(GPOINTER_TO_INT(v) * keep);

			if (score == 0)
				g_hash_table_iter_remove(&iter);
			else
				g_hash_table_iter_replace(&iter, GINT_TO_POINTER(score));
		}
	}
	/* (a world whose time was set back starts counting again) */
	m->day = day;
	return m;
}

/* (lock) someone does something to a resident, and word gets round */
static void
remember(
	CraftServer   *self,
	Town          *t,
	guint          who,
	const gchar   *player,
	CraftTownDeed  deed
){
	const CraftTownResident *r = &g_array_index(t->people, CraftTownResident, who);
	Memory *m = memory_of(self, t, player, TRUE);
	guint i;

	for (i = 0; i < t->people->len; i++)
	{
		const CraftTownResident *o = &g_array_index(t->people, CraftTownResident, i);
		gint delta = (i == who) ? deeds[deed].self
		             : (o->family == r->family) ? deeds[deed].family
		             : (o->work >= 0 && o->work == r->work) ? deeds[deed].work : deeds[deed].town;
		gint score;

		if (delta == 0)
			continue;
		score = CLAMP(GPOINTER_TO_INT(g_hash_table_lookup(m->who, GUINT_TO_POINTER(i))) + delta, -100, 100);
		if (score == 0)
			g_hash_table_remove(m->who, GUINT_TO_POINTER(i));
		else
			g_hash_table_insert(m->who, GUINT_TO_POINTER(i), GINT_TO_POINTER(score));
	}
}

/**
 * craft_town_life_standing: (skip)
 * @life: a resident's life
 * @self: the server
 * @player: a player's name
 *
 * Returns: what they think of the player, -100 to 100
 */
gint
craft_town_life_standing(
	CraftTownLife *life,
	CraftServer   *self,
	const gchar   *player
){
	Memory *m;
	gint score = 0;

	g_mutex_lock(&life->home->lock);
	m = memory_of(self, life->town, player, FALSE);
	if (m != NULL)
		score = GPOINTER_TO_INT(g_hash_table_lookup(m->who, GUINT_TO_POINTER(life->who)));
	g_mutex_unlock(&life->home->lock);
	return score;
}

/**
 * craft_town_life_deed: (skip)
 * @life: a resident's life
 * @self: the server
 * @player: a player's name
 * @deed: what they did to this resident
 *
 * They will remember it, and tell the others.
 */
void
craft_town_life_deed(
	CraftTownLife *life,
	CraftServer   *self,
	const gchar   *player,
	CraftTownDeed  deed
){
	g_mutex_lock(&life->home->lock);
	remember(self, life->town, life->who, player, deed);
	g_mutex_unlock(&life->home->lock);
}

/**
 * craft_residents_helped: (skip)
 * @self: the server
 * @region: the region it happened in (its thread)
 * @s: a player who killed a monster
 * @pos: (array fixed-size=3): where
 *
 * The nearest resident within 24 blocks saw it, and is grateful.
 */
void
craft_residents_helped(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	const gdouble   *pos
){
	CraftTownLife *best = NULL;
	gdouble best_d = 24.0;
	guint i;

	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		CraftTownLife *life = CRAFT_IS_HUMAN(e) ? craft_human_get_life(CRAFT_HUMAN(e)) : NULL;
		gdouble at[3];
		gdouble d;

		if (life == NULL || craft_entity_is_removed(e))
			continue;
		craft_entity_get_position(e, at);
		d = hypot(at[0] - pos[0], at[2] - pos[2]);
		if (d < best_d)
		{
			best_d = d;
			best = life;
		}
	}
	if (best != NULL)
		craft_town_life_deed(best, self, s->name, CRAFT_TOWN_DEED_HELP);
}

/* a line of chat from a resident */
static void
say(
	CraftSession            *s,
	const CraftTownResident *r,
	const gchar             *text
){
	g_autofree gchar *line = NULL;

	if (r->job != CRAFT_TOWN_JOB_NONE)
		line = g_strdup_printf("%s %s (%s): %s", r->first, r->last, craft_town_job_to_string(r->job), text);
	else
		line = g_strdup_printf("%s %s: %s", r->first, r->last, text);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
}

/**
 * craft_residents_took: (skip)
 * @self: the server
 * @region: the region (its thread)
 * @s: a player who took something out of a container
 * @x: its block X
 * @y: its block Y
 * @z: its block Z
 *
 * Theft, when the container is in a town's building nobody has claimed
 * and a resident within ten blocks sees the player do it; counted once in
 * five seconds, however much goes.
 */
void
craft_residents_took(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z
){
	guint i;

	(void)y;
	/* what they rent is theirs for as long as they do (0.78) */
	if (craft_rent_rights(self, s->name, x, z) == CRAFT_RENT_YES)
		return;
	if (self->residents == NULL || s->mode != CRAFT_GAME_MODE_SURVIVAL || (s->theft_at != 0 && self->ticks < s->theft_at + 5u * self->tick_rate))
		return;
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		CraftTownLife *life = CRAFT_IS_HUMAN(e) ? craft_human_get_life(CRAFT_HUMAN(e)) : NULL;
		const CraftTownResident *r;
		gdouble at[3];
		const CraftClaim *claim = NULL;

		if (life == NULL || craft_entity_is_removed(e))
			continue;
		craft_entity_get_position(e, at);
		if (hypot(at[0] - s->pos[0], at[2] - s->pos[2]) > 10.0 || fabs(at[1] - s->pos[1]) > 3.0 || lot_of(life->town, x, z) < 0 ||
		    (life->doing == CRAFT_TOWN_DOING_SLEEP && life->settled) || !craft_human_sees(CRAFT_HUMAN(e), self, region, s->pos))
			continue;
		/* the player's own claim: their own things */
		craft_claims_allows(self, "", FALSE, x, z, CRAFT_CLAIM_ACTION_BUILD, &claim);
		if (claim != NULL)
			return;
		s->theft_at = self->ticks;
		craft_town_life_deed(life, self, s->name, CRAFT_TOWN_DEED_THEFT);
		r = craft_town_life_get_resident(life);
		say(s, r, "Hey! Put that back, thief!");
		return;
	}
}

/* ========================================================================
 * talk and trade
 * ======================================================================== */

/* the trade table (data/trade.yaml) someone trades by, at work */
static const gchar *
table_of(
	const Town              *t,
	const CraftTownResident *r
){
	switch (r->job)
	{
	case CRAFT_TOWN_JOB_SHOPKEEPER:
		return (r->work >= 0 && g_strcmp0(g_array_index(t->lots, CraftTownLot, r->work).layout, "gun_shop") == 0) ? "town_gunsmith" : "town_grocer";
	case CRAFT_TOWN_JOB_MECHANIC:  return "town_mechanic";
	case CRAFT_TOWN_JOB_DOCTOR:    return "town_doctor";
	case CRAFT_TOWN_JOB_BARTENDER: return "town_bartender";
	case CRAFT_TOWN_JOB_FARMER:    return "town_farmer";
	default:                       return NULL;
	}
}

/* what they say: by what they think of the player and what they are doing */
static const gchar *
words(
	const CraftTownResident *r,
	CraftTownDoing           doing,
	gint                     score,
	guint32                  roll
){
	static const gchar *const hate[] = { "Get away from me.", "I know what you did. Leave.", "Guards! Guards!" };
	static const gchar *const wary[] = { "What do you want?", "I have heard about you.", "Keep your hands where I can see them." };
	static const gchar *const friend_[] = { "Good to see you, friend!", "There you are! We are lucky to have you around.",
	                                        "Anything you need, just ask." };
	static const gchar *const work[] = { "Busy day.", "Can not stop long, there is work to do.", "It is honest work." };
	static const gchar *const eat[] = { "Best meal in town.", "Pull up a chair.", "I could eat a horse." };
	static const gchar *const shop[] = { "Just picking up a few things.", "Prices these days!", "Have you seen the bread?" };
	static const gchar *const square[] = { "Nice to stretch the legs.", "Always somebody to talk to out here.", "The shops open at eight and shut at six, you know.",
	                                       "The restaurant pours until midnight." };
	static const gchar *const home[] = { "Come in, mind the floor.", "Make yourself at home. Not too much.", "Nothing beats one's own roof." };

	if (score <= -40)
		return hate[roll % G_N_ELEMENTS(hate)];
	if (score <= -12)
		return wary[roll % G_N_ELEMENTS(wary)];
	if (score >= 25)
		return friend_[roll % G_N_ELEMENTS(friend_)];
	/* the quick to anger are short with strangers */
	if (r->temper > 85 && score < 5)
		return "Hm.";
	switch (doing)
	{
	case CRAFT_TOWN_DOING_SLEEP:  return "Mmh... do you know what time it is?";
	case CRAFT_TOWN_DOING_WORK:   return work[roll % G_N_ELEMENTS(work)];
	case CRAFT_TOWN_DOING_EAT:    return eat[roll % G_N_ELEMENTS(eat)];
	case CRAFT_TOWN_DOING_SHOP:   return shop[roll % G_N_ELEMENTS(shop)];
	case CRAFT_TOWN_DOING_SQUARE: return square[roll % G_N_ELEMENTS(square)];
	default:                      return home[roll % G_N_ELEMENTS(home)];
	}
}

static gboolean
in_reach(
	CraftEntity  *e,
	CraftSession *s
){
	gdouble at[3];

	craft_entity_get_position(e, at);
	return hypot(hypot(at[0] - s->pos[0], at[1] - s->pos[1]), at[2] - s->pos[2]) <= CRAFT_REACH + 1.5;
}

/**
 * craft_residents_interact: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @entity: whom they used
 * @sneak: only to talk
 *
 * A resident used: at work they serve (a shop's window; a doctor first
 * sees to wounds), else they talk.
 *
 * Returns: whether @entity was a resident (handled)
 */
gboolean
craft_residents_interact(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftEntity     *entity,
	gboolean         sneak
){
	CraftTownLife *life = CRAFT_IS_HUMAN(entity) ? craft_human_get_life(CRAFT_HUMAN(entity)) : NULL;
	const CraftTownResident *r;
	const gchar *table;
	gint score;

	if (life == NULL)
		return FALSE;
	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || craft_entity_is_removed(entity) || !in_reach(entity, s))
		return TRUE;
	r = craft_town_life_get_resident(life);
	/* the guide's "meet": anyone of a town, or one of a trade */
	craft_guide_event(self, s, CRAFT_GUIDE_GOAL_MEET, "resident", 1);
	if (r->job != CRAFT_TOWN_JOB_NONE)
		craft_guide_event(self, s, CRAFT_GUIDE_GOAL_MEET, craft_town_job_to_string(r->job), 1);
	score = craft_town_life_standing(life, self, s->name);
	table = table_of(life->town, r);
	if (sneak || table == NULL || life->doing != CRAFT_TOWN_DOING_WORK || !life->settled)
	{
		if (!sneak && table != NULL && score > -12)
			say(s, r, "Come and see me when I am at work.");
		else
			say(s, r, words(r, life->doing, score, (guint32)g_random_int() >> 1));
		return TRUE;
	}
	if (score <= -40)
	{
		say(s, r, "Your money is no good here.");
		return TRUE;
	}
	/* wounds first: free for a friend */
	if (r->job == CRAFT_TOWN_JOB_DOCTOR && s->mode == CRAFT_GAME_MODE_SURVIVAL && s->health < 19.0)
	{
		guint fee = (score >= 25) ? 0 : (guint)ceil((20.0 - s->health) / 2.0);

		if (fee > 0 && !craft_trade_take_coins(self, s, fee))
			say(s, r, "That needs looking at, but I have to eat too. Come back with coins.");
		else
		{
			s->health = 20.0;
			s->health_dirty = TRUE;
			say(s, r, fee > 0 ? "There. Good as new. Mind how you go." : "On the house, friend. Hold still.");
			return TRUE;
		}
	}
	if (life->stall == NULL)
		life->stall = craft_trade_stall_new_named(self, table);
	if (life->stall == NULL)
	{
		say(s, r, words(r, life->doing, score, (guint32)g_random_int() >> 1));
		return TRUE;
	}
	craft_player_return_grid(self, region, s);
	s->container_open = TRUE;
	s->container_vehicle = craft_entity_get_id(entity);
	craft_player_send_container(self, region, s);
	return TRUE;
}

/**
 * craft_residents_container: (skip)
 * @region: a region
 * @s: a player with an entity's window open
 *
 * The stall behind a shopkeeper's window, its prices for this player:
 * a fifth off for a friend, half as much again for who is not liked.
 *
 * Returns: (transfer none) (nullable): it, %NULL when the entity is no
 *   resident, has gone off work, will not serve them or is out of reach
 */
CraftBlockEntity *
craft_residents_container(
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftEntity *e = craft_region_find_entity(region, s->container_vehicle);
	CraftTownLife *life = (e != NULL && CRAFT_IS_HUMAN(e)) ? craft_human_get_life(CRAFT_HUMAN(e)) : NULL;
	gdouble at[3];
	gint score;

	if (life == NULL || life->stall == NULL || life->doing != CRAFT_TOWN_DOING_WORK || craft_entity_is_removed(e) || !in_reach(e, s))
		return NULL;
	score = craft_town_life_standing(life, life->home->server, s->name);
	if (score <= -40)
		return NULL;
	/* who holds the street wants a cut */
	craft_entity_get_position(e, at);
	craft_trade_stall_set_markup(CRAFT_TRADE_STALL(life->stall), (score >= 25 ? 0.8 : score <= -12 ? 1.5 : 1.0) *
	                             (craft_territory_is_occupied(life->home->server, (gint)floor(at[0]), (gint)floor(at[2])) ? 1.25 : 1.0));
	return life->stall;
}

/**
 * craft_residents_traded: (skip)
 * @self: the server
 * @region: the region
 * @s: a player who traded in an entity's window
 */
void
craft_residents_traded(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftEntity *e = (s->container_vehicle != 0) ? craft_region_find_entity(region, s->container_vehicle) : NULL;
	CraftTownLife *life = (e != NULL && CRAFT_IS_HUMAN(e)) ? craft_human_get_life(CRAFT_HUMAN(e)) : NULL;

	/* good custom makes friends, but not bosom ones */
	if (life != NULL && craft_town_life_standing(life, self, s->name) < 30)
		craft_town_life_deed(life, self, s->name, CRAFT_TOWN_DEED_TRADE);
}

/* ========================================================================
 * saving
 * ======================================================================== */

/**
 * craft_residents_save: (skip)
 * @self: the server
 *
 * residents.yaml (0.77): of each town, only what players changed.  The
 * people themselves come from the seed.
 */
void
craft_residents_save(
	CraftServer *self
){
	CraftResidents *r = self->residents;
	g_autofree gchar *path = NULL;
	g_autoptr(GString) out = g_string_new("# librecraft residents (0.77): of each town, who is missing (id, the day they\n"
	                                      "# are back; -1: killed) and what they remember of each player (id, -100 to 100)\ntowns:\n");
	g_autoptr(GError) error = NULL;
	GHashTableIter iter;
	gpointer v;
	guint n = 0;

	if (r == NULL || self->world_dir == NULL)
		return;
	path = g_build_filename(self->world_dir, "residents.yaml", NULL);
	g_mutex_lock(&r->lock);
	g_hash_table_iter_init(&iter, r->towns);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Town *t = v;
		g_autoptr(GString) dead = g_string_new(NULL);
		g_autoptr(GString) known = g_string_new(NULL);
		GHashTableIter players;
		gpointer name;
		guint i;

		for (i = 0; i < t->people->len; i++)
			if (t->dead[i] != 0)
				g_string_append_printf(dead, "%s[%u, %" G_GINT64_FORMAT "]", dead->len > 0 ? ", " : "", i,
				                       t->dead[i] == GONE ? (gint64)-1 : (gint64)t->dead[i] - 1);
		g_hash_table_iter_init(&players, t->memory);
		while (g_hash_table_iter_next(&players, &name, NULL))
		{
			/* (faded to today, so what is forgotten leaves the file) */
			Memory *m = memory_of(self, t, name, FALSE);
			GHashTableIter who;
			gpointer id;
			gpointer score;
			g_autofree gchar *quoted = NULL;
			gboolean first = TRUE;

			if (g_hash_table_size(m->who) == 0)
				continue;
			quoted = g_strescape(name, NULL);
			g_string_append_printf(known, "      - { player: \"%s\", day: %" G_GUINT64_FORMAT ", who: [", quoted, m->day);
			g_hash_table_iter_init(&who, m->who);
			while (g_hash_table_iter_next(&who, &id, &score))
			{
				g_string_append_printf(known, "%s[%u, %d]", first ? "" : ", ", GPOINTER_TO_UINT(id), GPOINTER_TO_INT(score));
				first = FALSE;
			}
			g_string_append(known, "] }\n");
		}
		if (dead->len == 0 && known->len == 0)
			continue;
		g_string_append_printf(out, "  - x: %d\n    z: %d\n    dead: [%s]\n    memory:%s\n%s", t->cx, t->cz, dead->str,
		                       known->len > 0 ? "" : " []", known->str);
		n++;
	}
	g_mutex_unlock(&r->lock);
	if (n == 0)
		g_string_append(out, "  []\n");
	if (!g_file_set_contents_full(path, out->str, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0644, &error))
		g_warning("could not save %s: %s", path, error->message);
}

/* a pair of numbers from a list of them */
static gboolean
pair_at(
	YamlSequence *q,
	guint         i,
	gint64       *a,
	gint64       *b
){
	YamlNode *n = yaml_sequence_get_element(q, i);
	YamlSequence *p = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(n) : NULL;

	if (p == NULL || yaml_sequence_get_length(p) < 2)
		return FALSE;
	*a = yaml_sequence_get_int_element(p, 0);
	*b = yaml_sequence_get_int_element(p, 1);
	return TRUE;
}

/**
 * craft_residents_load: (skip)
 * @self: the server
 *
 * Reads residents.yaml; what makes no sense in it is left out.
 */
void
craft_residents_load(
	CraftServer *self
){
	g_autofree gchar *path = NULL;
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlNode *root;
	YamlSequence *towns;
	guint i;

	if (self->residents == NULL || self->world_dir == NULL || self->generator == NULL ||
	    craft_world_generator_city_cell(self->generator) == 0)
		return;
	path = g_build_filename(self->world_dir, "residents.yaml", NULL);
	if (!g_file_test(path, G_FILE_TEST_EXISTS) || !yaml_parser_load_from_file(parser, path, NULL))
		return;
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
		return;
	towns = yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "towns");
	for (i = 0; towns != NULL && i < yaml_sequence_get_length(towns) && i < 1024; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(towns, i);
		YamlSequence *dead;
		YamlSequence *known;
		Town *t;
		gint x;
		gint z;
		gint cx;
		gint cz;
		gint half = 0;
		gint ground;
		gint64 a;
		gint64 b;
		guint k;

		if (m == NULL)
			continue;
		x = (gint)CLAMP(yaml_mapping_get_int_member(m, "x"), -30000000, 30000000);
		z = (gint)CLAMP(yaml_mapping_get_int_member(m, "z"), -30000000, 30000000);
		if (craft_world_generator_settlement(self->generator, x, z, &cx, &cz, &half, &ground, NULL) == NULL || half <= 0 || cx != x || cz != z)
			continue;
		t = town_at(self, cx, cz, half, ground);
		dead = yaml_mapping_get_sequence_member(m, "dead");
		for (k = 0; dead != NULL && k < yaml_sequence_get_length(dead); k++)
			if (pair_at(dead, k, &a, &b) && a >= 0 && a < (gint64)t->people->len)
				t->dead[a] = (b < 0) ? GONE : (guint32)MIN(b, G_MAXINT32 - 1) + 1;
		known = yaml_mapping_get_sequence_member(m, "memory");
		for (k = 0; known != NULL && k < yaml_sequence_get_length(known); k++)
		{
			YamlMapping *p = yaml_sequence_get_mapping_element(known, k);
			const gchar *player = (p != NULL) ? yaml_mapping_get_string_member(p, "player") : NULL;
			YamlSequence *who = (p != NULL) ? yaml_mapping_get_sequence_member(p, "who") : NULL;
			Memory *mem;
			guint q;

			if (player == NULL || *player == '\0' || who == NULL)
				continue;
			mem = memory_of(self, t, player, TRUE);
			for (q = 0; q < yaml_sequence_get_length(who); q++)
				if (pair_at(who, q, &a, &b) && a >= 0 && a < (gint64)t->people->len && b != 0)
					g_hash_table_insert(mem->who, GUINT_TO_POINTER((guint)a), GINT_TO_POINTER((gint)CLAMP(b, -100, 100)));
			mem->day = (guint64)CLAMP(yaml_mapping_get_int_member(p, "day"), 0, G_MAXINT32);
		}
	}
}

/* (lock) dead, or still in bed from what a monster did */
static gboolean
is_missing(
	CraftServer *self,
	Town        *t,
	guint        who
){
	return t->dead[who] == GONE || (t->dead[who] != 0 && today(self) + 1 < t->dead[who]);
}

/**
 * craft_residents_describe: (skip)
 * @self: the server
 * @s: a player
 *
 * `/town`: how many live here, which trades are at work now, and who
 * holds the ground.
 *
 * Returns: (transfer full): what to answer
 */
gchar *
craft_residents_describe(
	CraftServer  *self,
	CraftSession *s
){
	gint x = (gint)floor(s->pos[0]);
	gint z = (gint)floor(s->pos[2]);
	gint cx;
	gint cz;
	gint half = 0;
	gint ground;
	const gchar *cls = NULL;
	g_autofree gchar *held = NULL;
	GString *out;

	if (self->residents == NULL || self->generator == NULL || craft_world_generator_city_cell(self->generator) == 0)
		return g_strdup("town: there are no towns in this world");
	cls = craft_world_generator_settlement(self->generator, x, z, &cx, &cz, &half, &ground, NULL);
	if (cls == NULL || half <= 0)
		return g_strdup("town: there is none here");
	out = g_string_new(NULL);
	if (craft_residents_peopled(self, cls))
	{
		Town *t = town_at(self, cx, cz, half, ground);
		gint64 now = (gint64)craft_server_get_level_time(self);
		guint missing = 0;
		guint gone = 0;
		guint job;
		guint i;

		g_mutex_lock(&self->residents->lock);
		for (i = 0; i < t->people->len; i++)
		{
			gone += t->dead[i] == GONE;
			missing += t->dead[i] != GONE && is_missing(self, t, i);
		}
		g_mutex_unlock(&self->residents->lock);
		g_string_append_printf(out, "A %s where %u people live", cls, t->people->len - gone);
		if (missing > 0)
			g_string_append_printf(out, " (%u hurt, in bed)", missing);
		if (gone > 0)
			g_string_append_printf(out, "; %u were killed", gone);
		g_string_append(out, ". At work now: ");
		for (job = CRAFT_TOWN_JOB_SHOPKEEPER, i = 0; job <= CRAFT_TOWN_JOB_CLERK; job++)
			if (craft_town_job_open((CraftTownJob)job, (guint64)now))
				g_string_append_printf(out, "%s%s", i++ > 0 ? ", " : "", craft_town_job_to_string((CraftTownJob)job));
		g_string_append(out, i > 0 ? "." : "nobody.");
	}
	else
		g_string_append_printf(out, "A %s. Nobody lives here.", cls);
	held = craft_territory_describe(self, x, z);
	if (held != NULL)
		g_string_append_printf(out, " %s.", held);
	return g_string_free(out, FALSE);
}

/* puts one of a town into the world, where the hour has them */
static gboolean
appear(
	CraftServer                  *self,
	CraftTickRegion              *region,
	const CraftWorldModeSettings *ms,
	Town                         *t,
	guint                         who
){
	const CraftTownResident *r = &g_array_index(t->people, CraftTownResident, who);
	g_autoptr(CraftEntity) e = NULL;
	CraftTownLife *life;
	CraftTownDoing doing;
	gboolean taken;
	gint place;
	gint spot[3];
	guint i;

	plan_now(self, t, r, &doing, &place);
	/* a home someone has claimed is theirs now */
	if (place >= 0 && !craft_claims_allows(self, "", FALSE, g_array_index(t->lots, CraftTownLot, place).door[0],
	                                       g_array_index(t->lots, CraftTownLot, place).door[1], CRAFT_CLAIM_ACTION_BUILD, NULL))
		return FALSE;
	if (!find_spot(self, region, t, r, place, doing, roll_of(r, craft_server_get_level_time(self) / 1000), spot))
		return FALSE;
	/* the town's guards are not to be seen where someone else holds the ground */
	if (r->job == CRAFT_TOWN_JOB_GUARD && craft_territory_is_occupied(self, spot[0], spot[2]))
		return FALSE;
	/* not out of thin air before someone's eyes */
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		gboolean inside = place >= 0 && g_array_index(t->lots, CraftTownLot, place).floors > 0;

		if (hypot(s->pos[0] - spot[0], s->pos[2] - spot[2]) < (inside ? 8.0 : 24.0))
			return FALSE;
	}
	g_mutex_lock(&self->residents->lock);
	taken = t->out[who] || is_missing(self, t, who);
	t->out[who] = TRUE;
	g_mutex_unlock(&self->residents->lock);
	if (taken)
		return FALSE;
	life = g_new0(CraftTownLife, 1);
	life->home = self->residents;
	life->town = t;
	life->who = who;
	life->doing = doing;
	life->place = place;
	life->settled = TRUE;
	life->way = g_array_new(FALSE, FALSE, 3 * sizeof(gint));
	life->leg = g_array_new(FALSE, FALSE, 3 * sizeof(gint));
	life->think_at = region->ticks + r->hash % 40u;
	e = craft_human_new((r->job == CRAFT_TOWN_JOB_GUARD && ms->town_guard != NULL) ? ms->town_guard : ms->town_resident);
	craft_human_set_life(CRAFT_HUMAN(e), life);
	craft_entity_set_position(e, spot[0] + 0.5, spot[1], spot[2] + 0.5);
	craft_region_spawn(self, region, e);
	return TRUE;
}

/* The town's street lights near a player, on at dusk and off at dawn: a strip
 * of the ground a second, so they come on one after another.  The town feeds
 * its own; one that is on somebody's wires (it has a block entity), or on
 * claimed ground, is not the town's to switch. */
static void
switch_lamps(
	CraftServer     *self,
	CraftTickRegion *region,
	const Town      *t,
	const gdouble   *pos
){
	gint now = (gint)(craft_server_get_level_time(self) % 24000u);
	guint16 lit = (now >= DUSK && now < DAWN) ? 1 : 0;
	gint x0 = (gint)floor(pos[0]) - LAMP_RANGE;
	gint z0 = (gint)floor(pos[2]) - LAMP_RANGE;
	gint x;
	gint y;
	gint z;

	if (self->residents->street_light == LRG_VOXEL_AIR)
		return;
	for (x = x0 + (gint)((region->ticks / 20u) % LAMP_BANDS); x <= x0 + 2 * LAMP_RANGE; x += LAMP_BANDS)
		for (z = z0; z <= z0 + 2 * LAMP_RANGE; z++)
			/* they stand two or three blocks up, on posts */
			for (y = t->ground + 3; y <= t->ground + 4; y++)
			{
				guint16 state;

				if (lrg_voxel_world_get_voxel(region->world, x, y, z) != self->residents->street_light)
					continue;
				state = lrg_voxel_world_get_state(region->world, x, y, z);
				if ((state & 1u) == lit || craft_region_block_entity_at(region, x, y, z) != NULL ||
				    !craft_claims_allows(self, "", FALSE, x, z, CRAFT_CLAIM_ACTION_BUILD, NULL))
					continue;
				state = (guint16)((state & ~1u) | lit);
				lrg_voxel_world_set_state(region->world, x, y, z, state);
				craft_region_broadcast_block_state(region, x, y, z, self->residents->street_light, state);
			}
}

/**
 * craft_residents_region_tick: (skip)
 * @self: the server
 * @region: a region (its thread)
 *
 * Once a second: whoever should be near a player in a town is.
 */
void
craft_residents_region_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	guint about = 0;
	guint i;

	if (self->residents == NULL || self->people == NULL || self->generator == NULL || ms == NULL || ms->town_resident == NULL ||
	    ms->town_classes == NULL || ms->town_classes[0] == NULL || craft_world_generator_city_cell(self->generator) == 0)
		return;
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);

		about += CRAFT_IS_HUMAN(e) && craft_human_get_life(CRAFT_HUMAN(e)) != NULL;
	}
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		const gchar *cls;
		Town *t;
		gint cx;
		gint cz;
		gint half;
		gint ground;
		guint n;
		guint k;
		guint start;

		if (s->dead)
			continue;
		cls = craft_world_generator_settlement(self->generator, (gint)floor(s->pos[0]), (gint)floor(s->pos[2]), &cx, &cz, &half, &ground, NULL);
		if (half <= 0 || !craft_residents_peopled(self, cls) || MAX(fabs(s->pos[0] - cx), fabs(s->pos[2] - cz)) > half + APPEAR_RANGE)
			continue;
		t = town_at(self, cx, cz, half, ground);
		if (t->people->len == 0)
			continue;
		switch_lamps(self, region, t, s->pos);
		/* from another one each second, so none is always last */
		start = (guint)g_random_int_range(0, (gint)t->people->len);
		/* (0.97) first who is at work, a third more than there is room for if
		 * need be: a street full of idlers left the shops without keepers */
		for (k = 0, n = 0; k < 2 * t->people->len && n < PER_SECOND; k++)
		{
			gboolean workers = k < t->people->len;
			guint who = (start + k) % t->people->len;
			const CraftTownResident *r = &g_array_index(t->people, CraftTownResident, who);
			CraftTownDoing doing;
			gboolean gone;
			gint place;
			gint x;
			gint z;

			g_mutex_lock(&self->residents->lock);
			gone = t->out[who] || is_missing(self, t, who);
			g_mutex_unlock(&self->residents->lock);
			if (gone || about >= (guint)ms->town_active + (workers ? (guint)ms->town_active / 3 : 0u))
				continue;
			plan_now(self, t, r, &doing, &place);
			if (workers && doing != CRAFT_TOWN_DOING_WORK)
				continue;
			x = (place >= 0) ? g_array_index(t->lots, CraftTownLot, place).door[0] : t->cx;
			z = (place >= 0) ? g_array_index(t->lots, CraftTownLot, place).door[1] : t->cz;
			if (hypot(s->pos[0] - x, s->pos[2] - z) > APPEAR_RANGE)
				continue;
			if (appear(self, region, ms, t, who))
			{
				n++;
				about++;
			}
		}
	}
}

/* the peopled town at a place, or NULL */
static Town *
peopled_at(
	CraftServer *self,
	gint         x,
	gint         z,
	gint         reach
){
	const gchar *cls;
	gint cx;
	gint cz;
	gint half;
	gint ground;

	if (self->residents == NULL || self->generator == NULL || craft_world_generator_city_cell(self->generator) == 0)
		return NULL;
	cls = craft_world_generator_settlement(self->generator, x, z, &cx, &cz, &half, &ground, NULL);
	if (half <= 0 || !craft_residents_peopled(self, cls) || MAX(ABS(x - cx), ABS(z - cz)) > MIN(half, reach))
		return NULL;
	return town_at(self, cx, cz, half, ground);
}

/**
 * craft_residents_poster: (skip)
 * @self: the server
 * @x: where a player is
 * @z: block Z
 * @reach: blocks from the middle of town
 * @middle: (out caller-allocates) (array fixed-size=2): the town's middle
 * @who: (out) (transfer full): one of its people's name
 *
 * (0.78) Someone of the town here who needs a job done.
 *
 * Returns: %FALSE when there is no peopled town here
 */
gboolean
craft_residents_poster(
	CraftServer  *self,
	gdouble       x,
	gdouble       z,
	gint          reach,
	gint         *middle,
	gchar       **who
){
	Town *t = peopled_at(self, (gint)floor(x), (gint)floor(z), reach);
	const CraftTownResident *r;

	if (t == NULL || t->people->len == 0)
		return FALSE;
	r = &g_array_index(t->people, CraftTownResident, g_random_int_range(0, (gint32)t->people->len));
	middle[0] = t->cx;
	middle[1] = t->cz;
	*who = g_strdup_printf("%s %s", r->first, r->last);
	return TRUE;
}

/**
 * craft_residents_vacant: (skip)
 * @self: the server
 * @x: block X
 * @z: block Z
 * @box: (out caller-allocates) (array fixed-size=4): x0, z0, x1, z1
 * @floors: (out): how many it has
 * @name: (out) (transfer full): what to call it
 *
 * (0.78) The building here, if the town lets it: nobody lives or works in
 * it, or it is one home in four (whoever lived there has moved out when
 * someone rents it).
 *
 * Returns: whether there is one
 */
gboolean
craft_residents_vacant(
	CraftServer  *self,
	gint          x,
	gint          z,
	gint         *box,
	gint         *floors,
	gchar       **name
){
	Town *t = peopled_at(self, x, z, G_MAXINT);
	gint at = (t != NULL) ? lot_of(t, x, z) : -1;
	const CraftTownLot *l;
	gboolean home = FALSE;
	guint i;

	if (at < 0)
		return FALSE;
	l = &g_array_index(t->lots, CraftTownLot, at);
	for (i = 0; i < t->people->len; i++)
	{
		const CraftTownResident *r = &g_array_index(t->people, CraftTownResident, i);

		if (r->work == at)
			return FALSE;
		home |= (r->home == at);
	}
	if (home && l->hash % 4 != 0)
		return FALSE;
	box[0] = l->x0;
	box[1] = l->z0;
	box[2] = l->x1;
	box[3] = l->z1;
	*floors = l->floors;
	*name = g_strdelimit(g_strdup(l->building), "_", ' ');
	return TRUE;
}
