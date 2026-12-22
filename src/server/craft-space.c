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
 * minutes of oxygen in its stack's data word (seconds used); within
 * eight blocks of a working life support unit (a powered machine) there
 * is air: breathing is free and the suit refills.  An empty suit takes
 * an oxygen canister from its wearer's pockets by itself (the empty
 * canister goes back).  Out of all of them, a player suffocates (two hit
 * points a second).  Players are told once a second
 * (OXYGEN, protocol 23).
 */

#include "craft-server-private.h"
#include "craft-space.h"

#include <math.h>
#include <string.h>

#define SUIT_SECONDS      (600)
#define REFILL_PER_SECOND (20)
#define LIFE_REACH        (8.0)
#define LIFE_TTL          (60)
#define CREW_REACH        (5.0)

typedef struct
{
	gdouble pos[3];
	guint64 seen;
} Air;

struct _CraftSpace
{
	GMutex      lock;
	GHashTable *air;      /* block key → Air: working life support units */
	guint64     ticks;
};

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

/* whether there is air at @p (a working life support unit in reach) */
static gboolean
air_at(
	CraftSpace    *sp,
	const gdouble *p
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

		if (dx * dx + dz * dz <= LIFE_REACH * LIFE_REACH && fabs(dy) <= 4.5)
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
	guint i;

	for (i = 0; s->armour != NULL && i < craft_inventory_get_size(s->armour); i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->armour, i);

		if (!craft_item_stack_is_empty(st) && st->item == suit && suit != CRAFT_ITEM_NONE)
			return (gint)i;
	}
	return -1;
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
 * Once a second on the Moon: air from life support (the suit refills), or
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

	if (self->space == NULL || (region->ticks + s->id) % MAX(self->tick_rate, 1u) != 0)
		return;
	if (craft_dimension_at(s->pos[0]) != CRAFT_DIMENSION_MOON)
	{
		/* back from the Moon: the oxygen line goes */
		if (s->oxygen_told)
		{
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_OXYGEN, "(ubb)", 0u, TRUE, FALSE));
			s->oxygen_told = FALSE;
		}
		return;
	}
	at[0] = s->pos[0];
	at[1] = s->pos[1] + 1.0;
	at[2] = s->pos[2];
	breathable = air_at(self->space, at);
	slot = suit_slot(self, s);
	if (slot >= 0)
	{
		CraftItemStack st = *craft_inventory_get(s->armour, (guint)slot);

		/* a fresh suit is full: the data word counts the seconds used */
		left = (st.data >= SUIT_SECONDS) ? 0 : SUIT_SECONDS - st.data;
		if (breathable)
			st.data = (guint16)((st.data > REFILL_PER_SECOND) ? st.data - REFILL_PER_SECOND : 0);
		else if (left > 0 && s->mode == CRAFT_GAME_MODE_SURVIVAL && !s->dead)
			st.data = (guint16)(st.data + 1);
		/* empty and out of the air: a canister from the pockets refills it */
		if (!breathable && st.data >= SUIT_SECONDS && take_canister(self, region, s))
			st.data = 0;
		craft_inventory_set(s->armour, (guint)slot, &st);
		s->inv_dirty = TRUE;
		left = (st.data >= SUIT_SECONDS) ? 0 : SUIT_SECONDS - st.data;
	}
	if (!breathable && left == 0 && s->mode == CRAFT_GAME_MODE_SURVIVAL && !s->dead)
		craft_player_hurt_by(self, region, s, 2.0, "suffocation");
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_OXYGEN, "(ubb)", left, breathable, slot >= 0));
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
 * Sends every player within five blocks of the pad wearing a space suit
 * to the Moon.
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

		if (s->dead || s->vehicle != 0 || s->train != 0 || dx * dx + dz * dz > CREW_REACH * CREW_REACH ||
		    fabs(s->pos[1] - y) > 4.0 || suit_slot(self, s) < 0)
			continue;
		/* each a few blocks from the Moon's origin, on its surface */
		tx = CRAFT_MOON_ORIGIN_X + (gint)(went % 4) * 3 - 4;
		tz = (gint)(went / 4) * 3 - 4;
		ty = craft_world_generator_surface_height(self->generator, tx, tz) + 1;
		g_message("%s flies to the Moon (%d %d %d)", s->name, tx, ty, tz);
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
		                                              "Lift-off... and the Moon. Mind your oxygen: build life support."));
		craft_portals_send(self, s, tx, ty, tz);
		went++;
	}
	return went;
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
	if (craft_dimension_at(s->pos[0]) != CRAFT_DIMENSION_MOON)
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

/* ── life support ────────────────────────────────────────────────────── */

/*
 * A life support unit: a 1.5 kW machine (a small generator runs one).
 * Working (with all the power it wants), it keeps the air breathable
 * within eight blocks.
 */
struct _CraftLifeSupport
{
	CraftBlockEntity parent_instance;
	CraftPowerFlow   power;
	guint            ticks;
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

	if (++self->ticks % 20 != 1 || sp == NULL)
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
	g_mutex_unlock(&sp->lock);
	craft_block_entity_changed(entity);
}

static void
craft_life_support_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftLifeSupport *self = CRAFT_LIFE_SUPPORT(entity);

	g_variant_dict_insert(props, "title", "s", "Life support");
	g_variant_dict_insert(props, life_working(self) ? "text:working: air within eight blocks" : "text:no power: no air", "s", "");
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
