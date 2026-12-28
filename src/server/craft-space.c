/* craft-space.c - beyond orbit (0.52): the crew's flight to the Moon and
 * home again, breathing there (space suits, life support), helium-3
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A launch pad whose payload is a crew capsule (craft-endgame.c) carries
 * everyone standing within five blocks of it in a space suit to the Moon:
 * a few blocks from its origin, on the surface, held there until the
 * ground loads (craft_portals_send).  On the Moon a return capsule, used,
 * brings its user back to the world's spawn.
 *
 * The Moon has no air.  A space suit (worn as a chest piece) holds ten
 * minutes of oxygen in its stack's data word (seconds used).  A closed
 * room holds air (0.73, craft-air.c): a working life support unit in or
 * beside it fills it, and where it is at least half full breathing is
 * free and the suit refills.  Next to a working unit the suit refills
 * anywhere.  An empty suit takes an oxygen canister from its wearer's
 * pockets by itself (the empty canister goes back).  Out of all of them,
 * a player suffocates (two hit points a second).  Players are told once
 * a second (OXYGEN, protocol 31).  Airlock doors shut by themselves.
 *
 * With server.space.airtight off it is as it was before 0.73: air within
 * eight blocks of a working unit, room or none.
 */

#include "craft-server-private.h"
#include "craft-space.h"
#include "craft-air.h"

#include <math.h>
#include <string.h>

#define SUIT_SECONDS      (600)
#define REFILL_PER_SECOND (20)
#define MARS_SUIT_SECONDS (1200)   /* the Mars suit (0.80): twice the supply, and warm */
#define COLD_DRAIN        (2)      /* seconds of supply a second out in the Martian night costs */
#define LIFE_REACH        (8.0)
#define LIFE_TTL          (60)
#define CREW_REACH        (5.0)
/* a suit beside a unit fills from its hose */
#define HOSE_REACH        (3.0)
/* cells of air a unit makes, and a player breathes, a second */
#define UNIT_AIR          (20.0)
#define BREATH            (0.2)
/* how full a room must be to breathe in it */
#define THIN              (0.5)
/* seconds an airlock door stays open */
#define DOOR_SECONDS      (4)
/* and is remembered after that with its chunk away */
#define DOOR_FORGET       (60)
/* looks of a unit without a room between searches when nothing changed */
#define SEARCH_REST       (15)

typedef struct
{
	gdouble pos[3];
	guint64 seen;
} Air;

/* an airlock door somebody opened */
typedef struct
{
	gint    x;
	gint    y;
	gint    z;
	guint64 due;    /* the space ticks it shuts at */
} Door;

struct _CraftSpace
{
	GMutex      lock;
	gboolean    airtight;
	gboolean   *tight;    /* by block id: keeps air in; fixed */
	guint       n_blocks;
	guint16     door;
	guint16     door_open;
	CraftAirMap *map;     /* the rooms */
	GArray     *doors;    /* Door */
	GHashTable *air;      /* block key → Air: working life support units */
	guint64     ticks;
};

/* what keeps air in: whole cubes of anything but leaves, and airlock doors */
static void
find_tight(
	CraftServer *self,
	CraftSpace  *sp
){
	g_autoptr(GHashTable) tags = NULL;
	g_autoptr(GError) error = NULL;
	GPtrArray *filling;
	guint i;

	sp->n_blocks = lrg_voxel_block_registry_get_count(self->registry);
	sp->tight = g_new0(gboolean, MAX(sp->n_blocks, 1u));
	for (i = 1; i < sp->n_blocks; i++)
	{
		const gchar *name = lrg_voxel_block_registry_get_name(self->registry, (guint16)i);
		guint boxes = 0;

		(void)lrg_voxel_block_registry_get_boxes(self->registry, (guint16)i, &boxes);
		sp->tight[i] = name != NULL && !g_str_has_suffix(name, "leaves") && boxes == 0 &&
		               lrg_voxel_block_registry_is_collidable(self->registry, (guint16)i) &&
		               lrg_voxel_block_registry_get_shape(self->registry, (guint16)i) == LRG_VOXEL_SHAPE_CUBE;
	}
	/* a cable or a machine set into a wall fills it (data/tags.yaml:
	 * airtight), whatever shape it is drawn in */
	tags = craft_item_tags_load(self->items, NULL, &error);
	filling = (tags != NULL) ? g_hash_table_lookup(tags, "airtight") : NULL;
	if (tags == NULL)
		g_message("space: no airtight blocks: %s", error->message);
	for (i = 0; filling != NULL && i < filling->len; i++)
	{
		guint16 id = lrg_voxel_block_registry_lookup(self->registry, g_ptr_array_index(filling, i));

		if (id != LRG_VOXEL_AIR && id < sp->n_blocks)
			sp->tight[id] = TRUE;
	}
	if (sp->door != LRG_VOXEL_AIR)
		sp->tight[sp->door] = TRUE;
}

/**
 * craft_space_fills: (skip)
 * @self: the server
 * @id: a block
 *
 * Whether a block set into a wall fills it, whatever shape it is drawn in: a
 * cable, a pipe, a machine (data/tags.yaml: airtight).  Any thread: made once
 * when the server starts.
 *
 * Returns: whether it does
 */
gboolean
craft_space_fills(
	CraftServer *self,
	guint16      id
){
	return self->space != NULL && id < self->space->n_blocks && self->space->tight[id];
}

/**
 * craft_space_init: (skip)
 * @self: the server
 */
void
craft_space_init(
	CraftServer *self
){
	CraftSpace *sp = g_new0(CraftSpace, 1);

	g_mutex_init(&sp->lock);
	sp->airtight = craft_config_get_boolean(self->config, "server.space.airtight");
	sp->map = craft_air_map_new((guint)craft_config_get_int(self->config, "server.space.max_room"));
	sp->doors = g_array_new(FALSE, FALSE, sizeof(Door));
	sp->door = lrg_voxel_block_registry_lookup(self->registry, "airlock_door");
	sp->door_open = lrg_voxel_block_registry_lookup(self->registry, "airlock_door_open");
	find_tight(self, sp);
	sp->air = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	self->space = sp;
}

/**
 * craft_space_free: (skip)
 * @self: the server
 */
void
craft_space_free(
	CraftServer *self
){
	CraftSpace *sp = self->space;

	if (sp == NULL)
		return;
	g_hash_table_unref(sp->air);
	craft_air_map_free(sp->map);
	g_array_unref(sp->doors);
	g_free(sp->tight);
	g_mutex_clear(&sp->lock);
	g_free(sp);
	self->space = NULL;
}

/**
 * craft_space_global_tick: (skip)
 * @self: the server
 *
 * Life support units not heard from for three seconds (unloaded, broken,
 * unpowered) stop counting.
 */
void
craft_space_global_tick(
	CraftServer *self
){
	CraftSpace *sp = self->space;
	GHashTableIter iter;
	gpointer v;

	if (sp == NULL)
		return;
	g_mutex_lock(&sp->lock);
	sp->ticks++;
	g_hash_table_iter_init(&iter, sp->air);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (sp->ticks > ((Air *)v)->seen + LIFE_TTL)
			g_hash_table_iter_remove(&iter);
	g_mutex_unlock(&sp->lock);
}

/* ── rooms ───────────────────────────────────────────────────────────── */

/* what the probe needs, and the columns it has looked up */
typedef struct
{
	CraftServer     *self;
	CraftTickRegion *region;
	GHashTable      *columns; /* column key → Column */
} Probe;

typedef struct
{
	gint     from;    /* looked from this level up */
	gint     top;     /* the highest tight block found, G_MININT for none */
	gint     end;     /* the first chunk above it that is not loaded */
} Column;

/* whether the block there keeps air in */
static gboolean
is_tight(
	const CraftSpace *sp,
	guint16           id
){
	return id < sp->n_blocks && sp->tight[id];
}

/* what is above a cell, remembered for its column */
static Column *
column_at(
	Probe *p,
	gint   x,
	gint   y,
	gint   z
){
	const CraftSpace *sp = p->self->space;
	gint64 key = craft_block_key(x, 0, z);
	Column *c = g_hash_table_lookup(p->columns, &key);
	gint cx = x >> CRAFT_CHUNK_SHIFT;
	gint cz = z >> CRAFT_CHUNK_SHIFT;
	gint cy;

	/* what is known from below here holds here too */
	if (c != NULL && (c->from <= y || c->top > y))
		return c;
	if (c == NULL)
	{
		c = g_new0(Column, 1);
		g_hash_table_insert(p->columns, g_memdup2(&key, sizeof(key)), c);
	}
	c->from = y;
	c->top = G_MININT;
	for (cy = y >> CRAFT_CHUNK_SHIFT; lrg_voxel_world_has_chunk(p->region->world, cx, cy, cz); cy++)
	{
		gint yy;

		for (yy = (cy + 1) * CRAFT_CHUNK_SIZE - 1; yy >= MAX(y + 1, cy * CRAFT_CHUNK_SIZE); yy--)
			if (is_tight(sp, lrg_voxel_world_get_voxel(p->region->world, x, yy, z)))
			{
				c->top = yy;
				break;
			}
	}
	c->end = cy;
	return c;
}

static CraftAirCell
probe_cell(
	gint     x,
	gint     y,
	gint     z,
	gpointer data
){
	Probe *p = data;
	Column *c;

	if (!lrg_voxel_world_has_chunk(p->region->world, x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT))
		return CRAFT_AIR_UNLOADED;
	if (is_tight(p->self->space, lrg_voxel_world_get_voxel(p->region->world, x, y, z)))
		return CRAFT_AIR_TIGHT;
	c = column_at(p, x, y, z);
	if (c->top > y)
		return CRAFT_AIR_OPEN;
	/* a roof just over the edge of what is loaded is not a hole: it is the
	 * sky only when a chunk above the cell's own is there and empty */
	return (c->end > (y >> CRAFT_CHUNK_SHIFT) + 1 || c->end * CRAFT_CHUNK_SIZE > p->self->level->max_y)
	       ? CRAFT_AIR_SKY : CRAFT_AIR_UNLOADED;
}

static void
probe_init(
	Probe           *p,
	CraftServer     *self,
	CraftTickRegion *region
){
	p->self = self;
	p->region = region;
	p->columns = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
}

/* a room losing its air is heard at the hole */
static void
on_vent(
	const gint *leak,
	gdouble     pressure,
	gpointer    data
){
	Probe *p = data;

	(void)pressure;
	craft_region_sound(p->self, p->region, "alarm", leak[0] + 0.5, leak[1] + 0.5, leak[2] + 0.5);
}

/**
 * craft_space_block_changed: (skip)
 * @self: the server
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @old_id: what was there
 * @new_id: what is there now
 *
 * Where there is no air, a wall that went or came: the rooms at it are looked at
 * again.
 */
void
craft_space_block_changed(
	CraftServer *self,
	gint         x,
	gint         y,
	gint         z,
	guint16      old_id,
	guint16      new_id
){
	CraftSpace *sp = self->space;

	if (sp == NULL || !craft_dimension_airless(craft_dimension_at((gdouble)x, (gdouble)z)) ||
	    is_tight(sp, old_id) == is_tight(sp, new_id))
		return;
	g_mutex_lock(&sp->lock);
	craft_air_map_changed(sp->map, x, y, z);
	g_mutex_unlock(&sp->lock);
}

/**
 * craft_space_door_opened: (skip)
 * @self: the server
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * An airlock door was opened there: it shuts by itself.
 */
void
craft_space_door_opened(
	CraftServer *self,
	gint         x,
	gint         y,
	gint         z
){
	CraftSpace *sp = self->space;
	Door d;
	guint i;

	if (sp == NULL)
		return;
	g_mutex_lock(&sp->lock);
	/* opened again before it was shut: its time starts over */
	for (i = 0; i < sp->doors->len;)
	{
		const Door *o = &g_array_index(sp->doors, Door, i);

		if (o->x == x && o->z == z && ABS(o->y - y) <= 1)
			g_array_remove_index_fast(sp->doors, i);
		else
			i++;
	}
	d.x = x;
	d.y = y;
	d.z = z;
	d.due = sp->ticks + DOOR_SECONDS * MAX(self->tick_rate, 1u);
	g_array_append_val(sp->doors, d);
	g_mutex_unlock(&sp->lock);
}

/* whether a player stands in the doorway (either half) */
static gboolean
in_the_way(
	CraftTickRegion *region,
	const Door      *d
){
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		const CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (s->mode != CRAFT_GAME_MODE_SPECTATOR && fabs(s->pos[0] - (d->x + 0.5)) < 0.85 && fabs(s->pos[2] - (d->z + 0.5)) < 0.85 && fabs(s->pos[1] - d->y) < 2.5)
			return TRUE;
	}
	return FALSE;
}

/* the doors of this region whose time has come */
static void
shut_doors(
	CraftServer     *self,
	CraftTickRegion *region
){
	CraftSpace *sp = self->space;
	g_autoptr(GArray) shut = NULL;
	guint i;

	g_mutex_lock(&sp->lock);
	for (i = 0; i < sp->doors->len;)
	{
		Door *d = &g_array_index(sp->doors, Door, i);

		if (sp->ticks > d->due + DOOR_FORGET * MAX(self->tick_rate, 1u))
		{
			g_array_remove_index_fast(sp->doors, i);
			continue;
		}
		if (sp->ticks < d->due ||
		    !lrg_voxel_world_has_chunk(region->world, d->x >> CRAFT_CHUNK_SHIFT, d->y >> CRAFT_CHUNK_SHIFT, d->z >> CRAFT_CHUNK_SHIFT))
		{
			i++;
			continue;
		}
		if (in_the_way(region, d))
		{
			d->due = sp->ticks + MAX(self->tick_rate / 2, 1u);
			i++;
			continue;
		}
		if (shut == NULL)
			shut = g_array_new(FALSE, FALSE, sizeof(Door));
		g_array_append_val(shut, *d);
		g_array_remove_index_fast(sp->doors, i);
	}
	g_mutex_unlock(&sp->lock);
	/* not under the lock: a door shutting changes the rooms */
	for (i = 0; shut != NULL && i < shut->len; i++)
	{
		const Door *d = &g_array_index(shut, Door, i);

		if (lrg_voxel_world_get_voxel(region->world, d->x, d->y, d->z) != sp->door_open)
			continue;
		craft_nature_toggle_door(self, region, d->x, d->y, d->z);
		/* (0.97: somebody stands in it) again in a while */
		if (lrg_voxel_world_get_voxel(region->world, d->x, d->y, d->z) == sp->door_open)
		{
			craft_space_door_opened(self, d->x, d->y, d->z);
			continue;
		}
		craft_region_sound(self, region, "door_close", d->x + 0.5, d->y + 0.5, d->z + 0.5);
	}
}

/**
 * craft_space_region_tick: (skip)
 * @self: the server
 * @region: a region (its thread)
 *
 * Shuts airlock doors, looks again at the rooms that changed and, once a
 * second, moves the air.
 */
void
craft_space_region_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	CraftSpace *sp = self->space;
	guint rate = MAX(self->tick_rate, 1u);
	Probe p;

	/* a few times a second is soon enough */
	if (sp == NULL || region->ticks % MAX(rate / 5, 1u) != 0)
		return;
	shut_doors(self, region);
	if (!sp->airtight)
		return;
	probe_init(&p, self, region);
	g_mutex_lock(&sp->lock);
	craft_air_map_clock(sp->map, sp->ticks / rate + 1);
	/* nothing to do, on most ticks of most regions */
	if (craft_air_map_count(sp->map) > 0)
	{
		craft_air_map_settle(sp->map, probe_cell, &p);
		craft_air_map_breathe(sp->map, probe_cell, &p, sp->ticks / rate + 1, on_vent);
	}
	g_mutex_unlock(&sp->lock);
	g_hash_table_unref(p.columns);
}

/* whether a working life support unit is within @reach of @p */
static gboolean
air_at(
	CraftSpace    *sp,
	const gdouble *p,
	gdouble        reach
){
	GHashTableIter iter;
	gpointer v;
	gboolean found = FALSE;

	g_mutex_lock(&sp->lock);
	g_hash_table_iter_init(&iter, sp->air);
	while (!found && g_hash_table_iter_next(&iter, NULL, &v))
	{
		Air *a = v;
		gdouble dx = a->pos[0] - p[0];
		gdouble dy = a->pos[1] - p[1];
		gdouble dz = a->pos[2] - p[2];

		if (dx * dx + dz * dz <= reach * reach && fabs(dy) <= 4.5)
			found = TRUE;
	}
	g_mutex_unlock(&sp->lock);
	return found;
}

/* the space suit the player wears: its armour slot, -1 without one */
static gint
suit_slot(
	CraftServer  *self,
	CraftSession *s
){
	guint16 suit = craft_item_registry_lookup(self->items, "space_suit");
	guint16 mars = craft_item_registry_lookup(self->items, "mars_suit");
	guint i;

	for (i = 0; s->armour != NULL && i < craft_inventory_get_size(s->armour); i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->armour, i);

		if (!craft_item_stack_is_empty(st) && (st->item == suit || st->item == mars))
			return (gint)i;
	}
	return -1;
}

/* 0.80: a night out on Mars: the suit's heater runs off the same pack */
static gboolean
cold_night(
	CraftServer  *self,
	CraftSession *s
){
	guint64 t = craft_server_get_level_time(self) % 24000;

	return craft_dimension_at(s->pos[0], s->pos[2]) == CRAFT_DIMENSION_MARS && t >= 13000 && t < 23000;
}

/* takes an oxygen canister from the player's pockets, giving the empty back */
static gboolean
take_canister(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	guint16 full = craft_item_registry_lookup(self->items, "oxygen_canister");
	guint16 empty = craft_item_registry_lookup(self->items, "canister");
	guint i;

	if (full == CRAFT_ITEM_NONE)
		return FALSE;
	for (i = 0; i < craft_inventory_get_size(s->inventory); i++)
	{
		CraftItemStack st = *craft_inventory_get(s->inventory, i);

		if (craft_item_stack_is_empty(&st) || st.item != full)
			continue;
		st.count--;
		craft_inventory_set(s->inventory, i, st.count > 0 ? &st : NULL);
		if (empty != CRAFT_ITEM_NONE)
		{
			CraftItemStack back = { 0, 1, 0, 0 };

			back.item = empty;
			if (craft_inventory_add(s->inventory, &back) > 0)
				craft_region_spawn_item(self, region, s->pos, &back, NULL);
		}
		s->inv_dirty = TRUE;
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "Fresh oxygen canister in."));
		return TRUE;
	}
	return FALSE;
}

/**
 * craft_space_session_tick: (skip)
 * @self: the server
 * @region: the player's region (its thread)
 * @s: a player
 *
 * Once a second on the Moon: the air of the room (the suit refills), or
 * the suit's oxygen, or suffocation; the player is told.
 */
void
craft_space_session_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	gdouble at[3];
	gint slot;
	guint left = 0;
	gboolean breathable;
	gboolean hose;
	gboolean living;
	CraftAirReading room = { CRAFT_AIR_STATE_NONE, 0, 0.0, FALSE, { 0, 0, 0 } };

	if (self->space == NULL || (region->ticks + s->id) % MAX(self->tick_rate, 1u) != 0)
		return;
	if (!craft_dimension_airless(craft_dimension_at(s->pos[0], s->pos[2])))
	{
		/* back on Earth: the oxygen line goes */
		if (s->oxygen_told)
		{
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_OXYGEN, "(ubbyb)", 0u, TRUE, FALSE, (guchar)0, FALSE));
			s->oxygen_told = FALSE;
		}
		return;
	}
	at[0] = s->pos[0];
	at[1] = s->pos[1] + 1.0;
	at[2] = s->pos[2];
	living = s->mode == CRAFT_GAME_MODE_SURVIVAL && !s->dead;
	hose = air_at(self->space, at, HOSE_REACH);
	if (self->space->airtight)
	{
		g_mutex_lock(&self->space->lock);
		breathable = craft_air_map_at(self->space->map, (gint)floor(at[0]), (gint)floor(at[1]), (gint)floor(at[2]),
		                              living ? BREATH : 0.0, &room) && room.pressure >= THIN;
		g_mutex_unlock(&self->space->lock);
	}
	else
	{
		breathable = air_at(self->space, at, LIFE_REACH);
		room.pressure = breathable ? 1.0 : 0.0;
	}
	/* a lander has a cabin with air of its own (0.79) */
	if (craft_vehicles_in_cabin(self, region, s))
	{
		breathable = TRUE;
		room.pressure = 1.0;
		room.state = CRAFT_AIR_STATE_NONE;
	}
	slot = suit_slot(self, s);
	if (slot >= 0)
	{
		CraftItemStack st = *craft_inventory_get(s->armour, (guint)slot);
		gboolean mars = st.item == craft_item_registry_lookup(self->items, "mars_suit");
		guint most = mars ? MARS_SUIT_SECONDS : SUIT_SECONDS;

		/* a fresh suit is full: the data word counts the seconds used */
		left = (st.data >= most) ? 0 : most - st.data;
		if (breathable || hose)
			st.data = (guint16)((st.data > REFILL_PER_SECOND) ? st.data - REFILL_PER_SECOND : 0);
		else if (left > 0 && living)
			st.data = (guint16)MIN((guint)st.data + (!mars && cold_night(self, s) ? COLD_DRAIN : 1u), most);
		/* empty and out of the air: a canister from the pockets refills it */
		if (!breathable && st.data >= most && take_canister(self, region, s))
			st.data = (guint16)(most - SUIT_SECONDS);
		craft_inventory_set(s->armour, (guint)slot, &st);
		s->inv_dirty = TRUE;
		left = (st.data >= most) ? 0 : most - st.data;
	}
	/* a room of one's own there: the world's first is remembered (0.80) */
	if (breathable && living && room.state != CRAFT_AIR_STATE_NONE && craft_dimension_at(s->pos[0], s->pos[2]) == CRAFT_DIMENSION_MARS)
		craft_progression_mars(self, s->name);
	if (!breathable && left == 0 && living)
		craft_player_hurt_by(self, region, s, 2.0, "suffocation");
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_OXYGEN, "(ubbyb)", left, breathable, slot >= 0,
	                                              (guchar)floor(room.pressure * 100.0 + 0.5), room.state == CRAFT_AIR_STATE_LEAKING));
	s->oxygen_told = TRUE;
}

/**
 * craft_space_launch_crew: (skip)
 * @self: the server
 * @region: the launch pad's region (its thread)
 * @x: the pad's X
 * @y: its Y
 * @z: its Z
 *
 * Puts every player within five blocks of the pad wearing a space suit
 * into the capsule.  The Moon has them with the next tick, or (0.89) once
 * they have watched their rocket go (craft-cutscenes.c).
 *
 * Returns: how many went
 */
guint
craft_space_launch_crew(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint went = 0;
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		gdouble dx = s->pos[0] - (x + 0.5);
		gdouble dz = s->pos[2] - (z + 0.5);
		gint tx;
		gint tz;
		gint ty;

		if (s->dead || s->crew_wait > 0 || s->vehicle != 0 || s->train != 0 || dx * dx + dz * dz > CREW_REACH * CREW_REACH ||
		    fabs(s->pos[1] - y) > 4.0 || suit_slot(self, s) < 0)
			continue;
		/* each a few blocks from the Moon's origin, on its surface */
		tx = CRAFT_MOON_ORIGIN_X + (gint)(went % 4) * 3 - 4;
		tz = (gint)(went / 4) * 3 - 4;
		ty = craft_world_generator_surface_height(self->generator, tx, tz) + 1;
		g_message("%s flies to the Moon (%d %d %d)", s->name, tx, ty, tz);
		s->crew_to[0] = tx;
		s->crew_to[1] = ty;
		s->crew_to[2] = tz;
		s->crew_wait = 1;
		went++;
	}
	return went;
}

/**
 * craft_space_crew_go: (skip)
 * @self: the server
 * @s: one of a rocket's crew
 *
 * Their rocket has gone, or they do not wait for it (0.89): the Moon.
 */
void
craft_space_crew_go(
	CraftServer  *self,
	CraftSession *s
){
	if (s->crew_wait == 0)
		return;
	s->crew_wait = 0;
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
	                                              "Lift-off... and the Moon. Mind your oxygen: build life support."));
	craft_portals_send(self, s, s->crew_to[0], s->crew_to[1], s->crew_to[2]);
}

/**
 * craft_space_use_block: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player using a block
 * @name: the block's name
 *
 * A return capsule on the Moon takes its user home (the world's spawn).
 *
 * Returns: whether the block was the return capsule
 */
gboolean
craft_space_use_block(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	const gchar     *name
){
	gint sx;
	gint sz;
	gint sy;

	(void)region;
	if (g_strcmp0(name, "return_capsule") != 0)
		return FALSE;
	if (craft_dimension_at(s->pos[0], s->pos[2]) != CRAFT_DIMENSION_MOON)
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "A return capsule works only on the Moon."));
		return TRUE;
	}
	g_mutex_lock(&self->level_lock);
	sx = (gint)floor(self->level->spawn[0]);
	sy = (gint)floor(self->level->spawn[1]);
	sz = (gint)floor(self->level->spawn[2]);
	g_mutex_unlock(&self->level_lock);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "Home again."));
	craft_portals_send(self, s, sx, sy, sz);
	return TRUE;
}

/**
 * craft_space_has_suit: (skip)
 * @self: the server
 * @s: a player
 *
 * Returns: whether they wear a space suit
 */
gboolean
craft_space_has_suit(
	CraftServer  *self,
	CraftSession *s
){
	return suit_slot(self, s) >= 0;
}

/**
 * craft_space_room_has_air: (skip)
 * @self: the server
 * @x: a block's X
 * @y: its Y
 * @z: its Z
 *
 * Returns: whether a room beside the block can be breathed in
 */
gboolean
craft_space_room_has_air(
	CraftServer *self,
	gint         x,
	gint         y,
	gint         z
){
	static const gint dir[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
	CraftSpace *sp = self->space;
	gdouble at[3] = { x + 0.5, y + 0.5, z + 0.5 };
	gboolean found = FALSE;
	guint d;

	if (!sp->airtight)
		return air_at(sp, at, LIFE_REACH);
	g_mutex_lock(&sp->lock);
	for (d = 0; d < 6 && !found; d++)
	{
		CraftAirReading room = { CRAFT_AIR_STATE_NONE, 0, 0.0, FALSE, { 0, 0, 0 } };

		found = craft_air_map_at(sp->map, x + dir[d][0], y + dir[d][1], z + dir[d][2], 0.0, &room) && room.pressure >= THIN;
	}
	g_mutex_unlock(&sp->lock);
	return found;
}

/**
 * craft_space_ship_air: (skip)
 * @self: the server
 * @region: the ship's region (its thread)
 * @x: an open cell of a room of the ship, X
 * @y: its Y
 * @z: its Z
 * @giving: whether the ship has air to give
 *
 * Once a second: what a life support unit does, by the ship itself.  A
 * room it finds for the first time (after a start of the server, too) is
 * full.
 */
void
craft_space_ship_air(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gboolean         giving
){
	CraftSpace *sp = self->space;
	gint64 key = craft_block_key(x, y, z);

	g_mutex_lock(&sp->lock);
	if (sp->airtight)
	{
		CraftAirReading room;
		Probe p;

		craft_air_map_clock(sp->map, sp->ticks / MAX(self->tick_rate, 1u) + 1);
		probe_init(&p, self, region);
		craft_air_map_feed(sp->map, probe_cell, &p, x, y, z, giving ? UNIT_AIR : 0.0, TRUE, giving ? G_MAXINT : 0.0, &room);
		g_hash_table_unref(p.columns);
	}
	else if (giving)
	{
		Air *a = g_hash_table_lookup(sp->air, &key);

		if (a == NULL)
		{
			a = g_new0(Air, 1);
			g_hash_table_insert(sp->air, g_memdup2(&key, sizeof(key)), a);
		}
		a->pos[0] = x + 0.5;
		a->pos[1] = y + 0.5;
		a->pos[2] = z + 0.5;
		a->seen = sp->ticks;
	}
	else
		g_hash_table_remove(sp->air, &key);
	g_mutex_unlock(&sp->lock);
}

/* ── life support ────────────────────────────────────────────────────── */

/*
 * A life support unit: a 1.5 kW machine (a small generator runs one).
 * Working (with all the power it wants), it fills the closed room it is
 * in or beside.
 */
struct _CraftLifeSupport
{
	CraftBlockEntity parent_instance;
	CraftPowerFlow   power;
	guint            ticks;
	guint            looks;
	guint            changes; /* the walls' count at its last search */
	gdouble          first;   /* how full its room was when it was saved, until it has looked for it */
	guint            volume;  /* and how big; 0: not known */
	CraftAirReading  room;    /* as of its last look */
};

static void craft_life_support_power_init (CraftPowerDeviceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftLifeSupport, craft_life_support, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_life_support_power_init))

static const CraftPowerSpec *
life_spec(void)
{
	CraftPowerTable *table = craft_power_table_get_default();

	return (table != NULL) ? craft_power_table_get_spec(table, "life_support") : NULL;
}

static guint
life_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	const CraftPowerSpec *spec = life_spec();

	(void)dev;
	if (spec == NULL)
		return 0;
	memset(ports, 0, sizeof(CraftPowerPort) * 2);
	ports[0].role = CRAFT_POWER_ROLE_LOAD;
	ports[0].current = spec->current;
	ports[0].min_voltage = spec->min_voltage;
	ports[0].max_voltage = spec->max_voltage;
	ports[0].faces = CRAFT_POWER_FACES_ALL;
	return 1;
}

static gdouble
life_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	const CraftPowerSpec *spec = life_spec();

	(void)port;
	(void)dt;
	return (spec != NULL && craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(dev))) ? spec->watts : 0.0;
}

static void
life_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	(void)port;
	(void)dt;
	CRAFT_LIFE_SUPPORT(dev)->power = *flow;
}

static void
craft_life_support_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = life_ports;
	iface->want = life_want;
	iface->settle = life_settle;
}

static gboolean
life_working(
	CraftLifeSupport *self
){
	const CraftPowerSpec *spec = life_spec();

	return spec != NULL && self->power.given >= spec->watts * 0.9;
}

static void
craft_life_support_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftLifeSupport *self = CRAFT_LIFE_SUPPORT(entity);
	CraftSpace *sp = ctx->server->space;
	gint x;
	gint y;
	gint z;
	gint64 key;

	if (self->ticks++ % MAX(ctx->server->tick_rate, 1u) != 0 || sp == NULL)
		return;
	craft_block_entity_get_position(entity, &x, &y, &z);
	key = craft_block_key(x, y, z);
	g_mutex_lock(&sp->lock);
	if (life_working(self))
	{
		Air *a = g_hash_table_lookup(sp->air, &key);

		if (a == NULL)
		{
			a = g_new0(Air, 1);
			g_hash_table_insert(sp->air, g_memdup2(&key, sizeof(key)), a);
		}
		a->pos[0] = x + 0.5;
		a->pos[1] = y + 0.5;
		a->pos[2] = z + 0.5;
		a->seen = sp->ticks;
	}
	else
		g_hash_table_remove(sp->air, &key);
	if (sp->airtight && craft_dimension_airless(craft_dimension_at((gdouble)x, (gdouble)z)))
	{
		CraftAirReading room;
		/* a search costs: every third second when walls changed since the
		 * last or its room was not all loaded, now and then otherwise */
		guint changes = craft_air_map_changes(sp->map);
		/* only one that works, or that has air to give back after a restart:
		 * idle units must not use up what all may search in a second */
		gboolean search = self->looks % 3 == 0 && (life_working(self) || self->first > 0.0) &&
		                  (changes != self->changes || self->room.state == CRAFT_AIR_STATE_PARTIAL ||
		                   self->looks % SEARCH_REST == 0);
		gdouble first = self->first * ((self->volume > 0) ? (gdouble)self->volume : G_MAXINT);
		Probe p;

		self->looks++;
		craft_air_map_clock(sp->map, sp->ticks / MAX(ctx->server->tick_rate, 1u) + 1);
		probe_init(&p, ctx->server, ctx->region);
		craft_air_map_feed(sp->map, probe_cell, &p, x, y, z, life_working(self) ? UNIT_AIR : 0.0, search,
		                   first, &room);
		g_hash_table_unref(p.columns);
		/* no turn this second: another moment of it next time, so that those
		 * who come late in every second are not always the ones left out */
		if (search && room.state == CRAFT_AIR_STATE_NONE)
			self->ticks += 2 * MAX(ctx->server->tick_rate, 4u) - 3;
		/* not looked: what the last search said stands */
		if (room.state != CRAFT_AIR_STATE_NONE)
		{
			self->room = room;
			if (search)
				self->changes = changes;
			/* what it was saved with is for the room it stood in, then: one
			 * built round it later starts empty */
			if (room.state != CRAFT_AIR_STATE_PARTIAL)
				self->first = 0.0;
		}
	}
	g_mutex_unlock(&sp->lock);
	craft_block_entity_changed(entity);
}

/* its room in words, NULL when there is nothing to say */
static gchar *
life_room_text(
	CraftLifeSupport *self
){
	const CraftAirReading *r = &self->room;

	switch (r->state)
	{
		case CRAFT_AIR_STATE_SEALED:
			return g_strdup_printf("room sealed: %u blocks, air %.0f %%", r->volume, r->pressure * 100.0);
		case CRAFT_AIR_STATE_LEAKING:
			if (r->leak_known)
				return g_strdup_printf("LEAK at %d, %d, %d", r->leak[0], r->leak[1], r->leak[2]);
			/* fall through */
		case CRAFT_AIR_STATE_TOO_BIG:
			return g_strdup("no closed room: it is open, or too big");
		case CRAFT_AIR_STATE_PARTIAL:
			return g_strdup("part of the room is not loaded");
		case CRAFT_AIR_STATE_WALLED:
			return g_strdup("walled in: it has no open side");
		default:
			return NULL;
	}
}

static void
craft_life_support_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftLifeSupport *self = CRAFT_LIFE_SUPPORT(entity);
	g_autofree gchar *room = NULL;

	g_variant_dict_insert(props, "title", "s", "Life support");
	g_variant_dict_insert(props, life_working(self) ? "text:working" : "text:no power: it makes no air", "s", "");
	room = life_room_text(self);
	if (room != NULL)
	{
		g_autofree gchar *line = g_strconcat("text:", room, NULL);

		g_variant_dict_insert(props, line, "s", "");
	}
}

/* what computers may ask: getAir (0-1), getVolume, isSealed, getLeak */
static GVariant *
craft_life_support_call(
	CraftBlockEntity *entity,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftLifeSupport *self = CRAFT_LIFE_SUPPORT(entity);

	*handled = TRUE;
	if (g_strcmp0(method, "getAir") == 0)
		return g_variant_ref_sink(g_variant_new_double(self->room.pressure));
	if (g_strcmp0(method, "getVolume") == 0)
		return g_variant_ref_sink(g_variant_new_double(self->room.volume));
	if (g_strcmp0(method, "isSealed") == 0)
		return g_variant_ref_sink(g_variant_new_boolean(self->room.state == CRAFT_AIR_STATE_SEALED));
	if (g_strcmp0(method, "getLeak") == 0)
	{
		g_autofree gchar *at = NULL;

		if (self->room.state != CRAFT_AIR_STATE_LEAKING || !self->room.leak_known)
			return NULL;
		at = g_strdup_printf("%d %d %d", self->room.leak[0], self->room.leak[1], self->room.leak[2]);
		return g_variant_ref_sink(g_variant_new_string(at));
	}
	*handled = FALSE;
	(void)computer;
	(void)args;
	(void)error;
	return NULL;
}

/* the air of its room is kept with it: rooms themselves are not saved */
static void
craft_life_support_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftLifeSupport *self = CRAFT_LIFE_SUPPORT(entity);
	CraftBlockEntityClass *parent = CRAFT_BLOCK_ENTITY_CLASS(craft_life_support_parent_class);

	if (parent->save != NULL)
		parent->save(entity, state);
	g_variant_dict_insert(state, "air", "d",
	                      (self->room.state == CRAFT_AIR_STATE_SEALED) ? self->room.pressure : self->first);
	g_variant_dict_insert(state, "volume", "u",
	                      (self->room.state == CRAFT_AIR_STATE_SEALED) ? self->room.volume : self->volume);
}

static void
craft_life_support_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftLifeSupport *self = CRAFT_LIFE_SUPPORT(entity);
	CraftBlockEntityClass *parent = CRAFT_BLOCK_ENTITY_CLASS(craft_life_support_parent_class);

	if (parent->load != NULL)
		parent->load(entity, state);
	/* one from before 0.73 gave air all round it: its room starts full */
	self->first = 1.0;
	g_variant_lookup(state, "air", "d", &self->first);
	g_variant_lookup(state, "volume", "u", &self->volume);
	self->first = isfinite(self->first) ? CLAMP(self->first, 0.0, 1.0) : 0.0;
}

static guint16
craft_life_support_block_state(
	CraftBlockEntity *entity
){
	return life_working(CRAFT_LIFE_SUPPORT(entity)) ? CRAFT_MACHINE_STATE_RUNNING : 0;
}

static void
craft_life_support_class_init(
	CraftLifeSupportClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	be->kind = "life_support";
	be->tick = craft_life_support_tick;
	be->describe = craft_life_support_describe;
	be->save = craft_life_support_save;
	be->load = craft_life_support_load;
	be->call = craft_life_support_call;
	be->block_state = craft_life_support_block_state;
}

static void
craft_life_support_init(
	CraftLifeSupport *self
){
	(void)self;
}

/**
 * craft_life_support_new: (skip)
 *
 * Returns: (transfer full): a life support unit
 */
CraftBlockEntity *
craft_life_support_new(void)
{
	return g_object_new(CRAFT_TYPE_LIFE_SUPPORT, NULL);
}
