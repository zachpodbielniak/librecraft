/* craft-vehicle-entity.c - a vehicle in the world: motorcycle, ATV,
 * truck, boat, minecart
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A CraftVehicle is an entity carrying a CraftVehicleState (the shared
 * physics' state: position, heading, speed, fuel), its health, who rides
 * in each seat (session ids), and its cargo: a chest block entity that is
 * in no block, so the container window serves it as it serves a chest.
 *
 * Nobody driving, the server steps it each tick with no input (it rolls
 * to a stop, falls, a boat floats, a minecart runs on along its rails).
 * A driver's client steps it and sends where it got to; the server checks
 * that (src/server/craft-vehicles.c) and moves the entity there.  Crashes
 * hurt it; at no health it is destroyed (craft-vehicles.c drops what it
 * leaves).
 *
 * CraftVehicleGround reads a registry once: which blocks are rails (and
 * powered while their RUNNING state bit is set), water, slippery or fast
 * (by name: asphalt, ice, snow, sand, gravel, grass, dirt).  The client
 * uses the same table for its own copy of the world.
 */

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>

/* ── the ground ──────────────────────────────────────────────────────── */

typedef struct
{
	guint8 flags;    /* SOLID, WATER, RAIL, POWERABLE */
	gfloat grip;
	gfloat speed;
} GroundCell;

#define G_SOLID     (1u << 0)
#define G_WATER     (1u << 1)
#define G_RAIL      (1u << 2)
#define G_POWERABLE (1u << 3)

struct _CraftVehicleGround
{
	GroundCell *cells;
	guint       count;
};

static gboolean
has(
	const gchar *name,
	const gchar *part
){
	return name != NULL && strstr(name, part) != NULL;
}

/**
 * craft_vehicle_ground_new:
 * @registry: the block registry
 *
 * Returns: (transfer full): what vehicles make of each of its blocks
 */
CraftVehicleGround *
craft_vehicle_ground_new(
	LrgVoxelBlockRegistry *registry
){
	CraftVehicleGround *self;
	guint i;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), NULL);
	self = g_new0(CraftVehicleGround, 1);
	self->count = lrg_voxel_block_registry_get_count(registry);
	self->cells = g_new0(GroundCell, MAX(self->count, 1u));
	for (i = 1; i < self->count; i++)
	{
		const gchar *name = lrg_voxel_block_registry_get_name(registry, (guint16)i);
		GroundCell *c = &self->cells[i];

		c->grip = 0.9f;
		c->speed = 1.0f;
		if (lrg_voxel_block_registry_is_fluid(registry, (guint16)i))
		{
			if (g_strcmp0(name, "water") == 0)
				c->flags |= G_WATER;
			continue;
		}
		if (!lrg_voxel_block_registry_is_collidable(registry, (guint16)i))
			continue;
		c->flags |= G_SOLID;
		if (g_strcmp0(name, "rail") == 0)
			c->flags |= G_RAIL;
		else if (g_strcmp0(name, "powered_rail") == 0)
			c->flags |= G_RAIL | G_POWERABLE;
		if (has(name, "asphalt"))
		{
			c->grip = 1.0f;
			c->speed = 1.25f;
		}
		else if (has(name, "ice"))
			c->grip = 0.15f;
		else if (has(name, "snow"))
			c->grip = 0.35f;
		else if (has(name, "sand") || has(name, "gravel"))
		{
			c->grip = 0.5f;
			c->speed = 0.8f;
		}
		else if (has(name, "grass") || has(name, "dirt") || has(name, "farmland") || has(name, "clay"))
		{
			c->grip = 0.8f;
			c->speed = 0.9f;
		}
	}
	return self;
}

/**
 * craft_vehicle_ground_free:
 * @self: (nullable): a ground table
 */
void
craft_vehicle_ground_free(
	CraftVehicleGround *self
){
	if (self == NULL)
		return;
	g_free(self->cells);
	g_free(self);
}

/**
 * craft_vehicle_ground_cell:
 * @self: a ground table
 * @id: a block
 * @state: its state (a fluid's amount, a powered rail's RUNNING bit)
 * @out: (out caller-allocates): what a vehicle meets there
 */
void
craft_vehicle_ground_cell(
	CraftVehicleGround *self,
	guint16             id,
	guint16             state,
	CraftVehicleCell   *out
){
	const GroundCell *c;

	g_return_if_fail(self != NULL && out != NULL);
	memset(out, 0, sizeof(*out));
	out->grip = 0.8;
	out->speed = 1.0;
	if (id == LRG_VOXEL_AIR || id >= self->count)
		return;
	c = &self->cells[id];
	out->solid = (c->flags & G_SOLID) != 0;
	out->water = (c->flags & G_WATER) != 0;
	out->rail = (c->flags & G_RAIL) != 0;
	out->powered = (c->flags & G_POWERABLE) != 0 && (state & CRAFT_MACHINE_STATE_RUNNING) != 0;
	out->grip = c->grip;
	out->speed = c->speed;
	if (out->water)
		out->surface = CLAMP((gdouble)lrg_voxel_fluid_state_get_amount(state) / LRG_VOXEL_FLUID_FULL, 0.0, 1.0);
}

/**
 * craft_vehicle_ground_probe:
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @out: (out caller-allocates): the cell
 * @data: a #CraftVehicleProbeData
 *
 * A #CraftVehicleProbe over a world: blocks of chunks not loaded are
 * solid (a vehicle never drives into the unknown).
 */
void
craft_vehicle_ground_probe(
	gint              x,
	gint              y,
	gint              z,
	CraftVehicleCell *out,
	gpointer          data
){
	CraftVehicleProbeData *p = data;

	/* Fix: CWE-476 (NULL dereference / uninitialised cell) — no table or no world
	 * (the client before its blocks arrived): nothing is known, so a vehicle
	 * meets a wall rather than a cell the caller never filled in */
	if (p == NULL || p->ground == NULL || p->world == NULL || !lrg_voxel_world_has_chunk(p->world, x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT))
	{
		memset(out, 0, sizeof(*out));
		out->solid = TRUE;
		out->unknown = TRUE;
		out->grip = 0.8;
		out->speed = 1.0;
		return;
	}
	craft_vehicle_ground_cell(p->ground, lrg_voxel_world_get_voxel(p->world, x, y, z),
	                          lrg_voxel_world_get_state(p->world, x, y, z), out);
}

/* ── the entity ──────────────────────────────────────────────────────── */

struct _CraftVehicle
{
	CraftEntity             parent_instance;

	const CraftVehicleSpec *spec;
	CraftVehicleState       st;
	guint                   riders[2];
	CraftVehicleFlight      flight;
	CraftBlockEntity       *cargo;      /* (owned) (nullable) a chest in no block */
	gboolean                hit_by_player;
	guint                   towing;     /* the trailer on its hitch, 0: none (0.33) */
	guint                   towed_by;   /* a trailer's tug, 0: standing alone */
	gboolean                lights;     /* a light tower's lights are on (and its generator runs) */
	guint64                 uid;        /* lasting id (0.34): kept in vehicles.yaml, never 0 */
	guint64                 tug_uid;    /* a trailer's tug's uid while hitched: survives parking and saving */
	CraftCamper            *camper;     /* (owned) (nullable) a camper's interior and systems (0.60) */
	gboolean                autopilot;  /* /autodrive (0.60, tests): drives itself without a driver */
	CraftVehicleInput       auto_in;
};

G_DEFINE_FINAL_TYPE(CraftVehicle, craft_vehicle, CRAFT_TYPE_ENTITY)

static void
sync_entity(
	CraftVehicle *self
){
	craft_entity_set_position(CRAFT_ENTITY(self), self->st.pos[0], self->st.pos[1], self->st.pos[2]);
	craft_entity_set_yaw(CRAFT_ENTITY(self), self->st.yaw);
}

static void
craft_vehicle_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CraftVehicle *self = CRAFT_VEHICLE(entity);
	CraftVehicleInput none = { 0.0, 0.0, FALSE, 0.0 };
	CraftVehicleProbeData pd;
	gdouble before[3];
	gdouble yaw;
	gdouble p[3];

	if (ctx == NULL)
		return;
	/* a light tower's generator (0.33): burns its fuel while the lights are
	 * on; an empty tank puts them out */
	if (self->lights && self->spec->idle_burn > 0.0)
	{
		self->st.fuel = MAX(0.0, self->st.fuel - self->spec->idle_burn * craft_entity_tick_get_dt(ctx));
		if (self->st.fuel <= 0.0 && self->spec->tank > 0)
		{
			self->lights = FALSE;
			craft_entity_mark_data_changed(entity);
		}
	}
	/* 0.60: an engine idles while its driver sits in it (the distance it
	 * drives burns the rest, see craft_vehicles_move) */
	if (!self->spec->trailer && self->spec->floodlights == 0 && self->riders[0] != 0 &&
	    self->spec->idle_burn > 0.0 && self->spec->tank > 0)
		self->st.fuel = MAX(0.0, self->st.fuel - self->spec->idle_burn * craft_entity_tick_get_dt(ctx));
	/* 0.63: an airship aloft with nobody at the wheel hovers on its fuel */
	if (self->spec->mode == CRAFT_VEHICLE_AIR && self->riders[0] == 0 && !self->st.on_ground &&
	    self->spec->idle_burn > 0.0 && self->spec->tank > 0)
		self->st.fuel = MAX(0.0, self->st.fuel - self->spec->idle_burn * craft_entity_tick_get_dt(ctx));
	/* 0.60: a camper's battery, water, generator and climate */
	if (self->camper != NULL)
		craft_mobile_grid_tick(self, ctx);
	/* 0.74: a train car's room goes where the railway puts it */
	if (self->spec->car_room != CRAFT_CAR_ROOM_NONE)
		return;
	/* a trailer whose tug is gone (wrecked, parked, in another region)
	 * comes off the hitch where it stands */
	if (self->towed_by != 0 && !craft_vehicles_tug_present(ctx, self->towed_by, craft_entity_get_id(entity)))
		craft_vehicle_set_towed_by(self, 0);
	/* a driver's client moves it, and its tug moves a hitched trailer; it
	 * only rests or rolls on alone */
	if (self->riders[0] != 0 || self->towed_by != 0)
		return;
	pd.ground = craft_entity_tick_vehicle_ground(ctx);
	pd.world = craft_entity_tick_get_world(ctx);
	if (pd.ground == NULL)
		return;
	/* the entity may have been moved (pushed by an explosion, teleported) */
	craft_entity_get_position(entity, p);
	memcpy(self->st.pos, p, sizeof(p));
	memcpy(before, self->st.pos, sizeof(before));
	yaw = self->st.yaw;
	/* /autodrive (0.60, tests and screenshots): its own throttle while its tank lasts */
	if (self->spec->mode == CRAFT_VEHICLE_LANDER)
	{
		/* a lander nobody flies sets itself down (0.79) */
		CraftVehicleInput guide;

		craft_vehicle_lander_guide(self->spec, &self->st, craft_vehicle_ground_probe, &pd, &guide);
		craft_vehicle_step(self->spec, &self->st, &guide, craft_vehicle_ground_probe, &pd, craft_entity_tick_get_dt(ctx));
		if (self->st.crash > 0.0)
			craft_vehicles_hard_landing(ctx, self, self->st.crash);
	}
	else if (self->autopilot && (self->spec->tank == 0 || self->st.fuel > 0.0))
	{
		gdouble from[3];

		memcpy(from, self->st.pos, sizeof(from));
		craft_vehicle_step(self->spec, &self->st, &self->auto_in, craft_vehicle_ground_probe, &pd,
		                   craft_entity_tick_get_dt(ctx));
		if (self->spec->tank > 0)
			self->st.fuel = MAX(0.0, self->st.fuel - self->spec->burn *
			                    sqrt((self->st.pos[0] - from[0]) * (self->st.pos[0] - from[0]) +
			                         (self->st.pos[2] - from[2]) * (self->st.pos[2] - from[2])));
	}
	else
		craft_vehicle_step(self->spec, &self->st, &none, craft_vehicle_ground_probe, &pd, craft_entity_tick_get_dt(ctx));
	if (self->st.crash > 0.0 && self->spec->mode != CRAFT_VEHICLE_LANDER)
		craft_entity_hurt(entity, ctx, (self->st.crash - 6.0) * 1.5 * self->spec->mass / 300.0, 0);
	if (memcmp(before, self->st.pos, sizeof(before)) != 0 || yaw != self->st.yaw)
		sync_entity(self);
}

static void
craft_vehicle_hurt(
	CraftEntity     *entity,
	CraftEntityTick *ctx,
	gdouble          amount,
	guint            attacker
){
	CraftVehicle *self = CRAFT_VEHICLE(entity);
	gdouble health = craft_entity_get_health(entity);

	if (!isfinite(amount) || amount <= 0.0 || craft_entity_is_removed(entity) ||
	    self->spec->car_room != CRAFT_CAR_ROOM_NONE)   /* 0.74: a train car is not wrecked */
		return;
	self->hit_by_player = (attacker != 0);
	health -= amount;
	craft_entity_set_health(entity, MAX(health, 0.0));
	if (health <= 0.0)
		craft_vehicles_destroyed(ctx, self);
}

static void
craft_vehicle_describe(
	CraftEntity     *entity,
	GVariantBuilder *extra
){
	CraftVehicle *self = CRAFT_VEHICLE(entity);

	g_variant_builder_add(extra, "{sv}", "vehicle", g_variant_new_string(self->spec->name));
	g_variant_builder_add(extra, "{sv}", "riders",
	                      g_variant_new("(uu)", self->riders[0], self->riders[1]));
	/* 0.33: what it tows or is towed by, and its lights */
	g_variant_builder_add(extra, "{sv}", "towing", g_variant_new_uint32(self->towing));
	g_variant_builder_add(extra, "{sv}", "towed-by", g_variant_new_uint32(self->towed_by));
	g_variant_builder_add(extra, "{sv}", "lights", g_variant_new_boolean(self->lights));
	/* 0.60: a camper's interior and how its systems stand */
	if (self->camper != NULL)
		craft_mobile_grid_describe(self, extra);
}

static void
craft_vehicle_dispose(
	GObject *object
){
	CraftVehicle *self = CRAFT_VEHICLE(object);

	g_clear_object(&self->cargo);
	g_clear_pointer(&self->camper, craft_camper_free);
	G_OBJECT_CLASS(craft_vehicle_parent_class)->dispose(object);
}

static void
craft_vehicle_class_init(
	CraftVehicleClass *klass
){
	CraftEntityClass *e = CRAFT_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = craft_vehicle_dispose;
	e->kind = "vehicle";
	e->tick = craft_vehicle_tick;
	e->hurt = craft_vehicle_hurt;
	e->describe = craft_vehicle_describe;
}

static void
craft_vehicle_init(
	CraftVehicle *self
){
	(void)self;
}

/**
 * craft_vehicle_new:
 * @spec: (transfer none): what it is (the table outlives it)
 * @items: the item registry (for its cargo)
 *
 * Returns: (transfer full): an empty vehicle at full health, heading north
 */
CraftVehicle *
craft_vehicle_new(
	const CraftVehicleSpec *spec,
	CraftItemRegistry      *items
){
	CraftVehicle *self;

	g_return_val_if_fail(spec != NULL, NULL);
	self = g_object_new(CRAFT_TYPE_VEHICLE, NULL);
	self->spec = spec;
	/* a lasting id for links that outlive the entity id (saves, parking) */
	do
		self->uid = ((guint64)g_random_int() << 32) | (guint64)g_random_int();
	while (self->uid == 0);
	craft_entity_set_size(CRAFT_ENTITY(self), spec->half_width, spec->height);
	craft_entity_set_health(CRAFT_ENTITY(self), spec->health);
	if (spec->cargo > 0 && items != NULL)
	{
		self->cargo = g_object_new(CRAFT_TYPE_CHEST, NULL);
		craft_block_entity_set_inventory(self->cargo, craft_inventory_new(spec->cargo, items));
	}
	return self;
}

/**
 * craft_vehicle_get_spec:
 * @self: a vehicle
 *
 * Returns: (transfer none): what it is
 */
const CraftVehicleSpec *
craft_vehicle_get_spec(
	CraftVehicle *self
){
	g_return_val_if_fail(CRAFT_IS_VEHICLE(self), NULL);
	return self->spec;
}

/**
 * craft_vehicle_get_state:
 * @self: a vehicle
 * @out: (out caller-allocates): its physics state (the position is the
 *   entity's)
 */
void
craft_vehicle_get_state(
	CraftVehicle      *self,
	CraftVehicleState *out
){
	g_return_if_fail(CRAFT_IS_VEHICLE(self) && out != NULL);
	*out = self->st;
	craft_entity_get_position(CRAFT_ENTITY(self), out->pos);
}

/**
 * craft_vehicle_set_state:
 * @self: a vehicle
 * @state: its new physics state (the fuel is clamped to the tank)
 *
 * Moves the entity there too.
 */
void
craft_vehicle_set_state(
	CraftVehicle            *self,
	const CraftVehicleState *state
){
	g_return_if_fail(CRAFT_IS_VEHICLE(self) && state != NULL);
	self->st = *state;
	self->st.fuel = isfinite(self->st.fuel) ? CLAMP(self->st.fuel, 0.0, (gdouble)self->spec->tank) : 0.0;
	if (!isfinite(self->st.speed))
		self->st.speed = 0.0;
	if (!isfinite(self->st.vy))
		self->st.vy = 0.0;
	if (!isfinite(self->st.yaw))
		self->st.yaw = 0.0;
	/* Fix: CWE-1284 / CWE-20 — a position that is NaN, infinite or absurdly far
	 * (a /summon with "nan", a hostile file, a bug upstream) would reach the
	 * entity lists and every (gint) cast of the physics and the region
	 * assignment (undefined behaviour): keep the position the entity has */
	if (!isfinite(self->st.pos[0]) || !isfinite(self->st.pos[1]) || !isfinite(self->st.pos[2]) ||
	    fabs(self->st.pos[0]) > 3.0e7 || fabs(self->st.pos[1]) > 1.0e6 || fabs(self->st.pos[2]) > 3.0e7)
		craft_entity_get_position(CRAFT_ENTITY(self), self->st.pos);
	sync_entity(self);
}

/**
 * craft_vehicle_get_fuel:
 * @self: a vehicle
 *
 * Returns: mB in its tank
 */
gdouble
craft_vehicle_get_fuel(
	CraftVehicle *self
){
	g_return_val_if_fail(CRAFT_IS_VEHICLE(self), 0.0);
	return self->st.fuel;
}

/**
 * craft_vehicle_add_fuel:
 * @self: a vehicle
 * @mb: mB offered (negative: burnt)
 *
 * Returns: how much went in (or came out): the tank holds what it holds
 */
gdouble
craft_vehicle_add_fuel(
	CraftVehicle *self,
	gdouble       mb
){
	gdouble before;

	g_return_val_if_fail(CRAFT_IS_VEHICLE(self), 0.0);
	if (!isfinite(mb))
		return 0.0;
	before = self->st.fuel;
	self->st.fuel = CLAMP(self->st.fuel + mb, 0.0, (gdouble)self->spec->tank);
	return self->st.fuel - before;
}

/**
 * craft_vehicle_get_rider:
 * @self: a vehicle
 * @seat: 0 (the driver) or 1
 *
 * Returns: the session id in that seat, or 0
 */
guint
craft_vehicle_get_rider(
	CraftVehicle *self,
	guint         seat
){
	g_return_val_if_fail(CRAFT_IS_VEHICLE(self), 0);
	return (seat < 2) ? self->riders[seat] : 0;
}

/**
 * craft_vehicle_set_rider:
 * @self: a vehicle
 * @seat: 0 (the driver) or 1
 * @session: a session id, or 0 to empty the seat
 */
void
craft_vehicle_set_rider(
	CraftVehicle *self,
	guint         seat,
	guint         session
){
	g_return_if_fail(CRAFT_IS_VEHICLE(self));
	if (seat < 2)
		self->riders[seat] = session;
	/* left alone it rolls on from where the driver left it */
	if (seat == 0 && session == 0)
		self->st.vy = 0.0;
}

/**
 * craft_vehicle_get_cargo:
 * @self: a vehicle
 *
 * Returns: (transfer none) (nullable): its cargo box (a chest in no
 *   block), or %NULL when it has none
 */
CraftBlockEntity *
craft_vehicle_get_cargo(
	CraftVehicle *self
){
	g_return_val_if_fail(CRAFT_IS_VEHICLE(self), NULL);
	return self->cargo;
}

/**
 * craft_vehicle_set_hit_by_player:
 * @self: a vehicle
 * @by_player: whether the last hurt was a player's
 */
void
craft_vehicle_set_hit_by_player(
	CraftVehicle *self,
	gboolean      by_player
){
	g_return_if_fail(CRAFT_IS_VEHICLE(self));
	self->hit_by_player = by_player;
}

/**
 * craft_vehicle_was_hit_by_player:
 * @self: a vehicle
 *
 * Returns: whether the last hurt was a player's (a vehicle a player
 *   breaks drops itself; one wrecked any other way leaves scrap)
 */
gboolean
craft_vehicle_was_hit_by_player(
	CraftVehicle *self
){
	g_return_val_if_fail(CRAFT_IS_VEHICLE(self), FALSE);
	return self->hit_by_player;
}

/**
 * craft_vehicle_get_towing:
 * @self: a vehicle
 *
 * Returns: the id of the trailer on its hitch, 0 for none
 */
guint
craft_vehicle_get_towing(
	CraftVehicle *self
){
	g_return_val_if_fail(CRAFT_IS_VEHICLE(self), 0);
	return self->towing;
}

/**
 * craft_vehicle_set_towing:
 * @self: a vehicle with a hitch
 * @trailer: the trailer's id, 0 for none
 *
 * Records the trailer on its hitch; players see it at the next sync.
 */
void
craft_vehicle_set_towing(
	CraftVehicle *self,
	guint         trailer
){
	g_return_if_fail(CRAFT_IS_VEHICLE(self));
	if (self->towing == trailer)
		return;
	self->towing = trailer;
	craft_entity_mark_data_changed(CRAFT_ENTITY(self));
}

/**
 * craft_vehicle_get_towed_by:
 * @self: a vehicle
 *
 * Returns: the id of the vehicle towing it, 0 when it stands alone
 */
guint
craft_vehicle_get_towed_by(
	CraftVehicle *self
){
	g_return_val_if_fail(CRAFT_IS_VEHICLE(self), 0);
	return self->towed_by;
}

/**
 * craft_vehicle_set_towed_by:
 * @self: a trailer
 * @tug: the vehicle towing it, 0 to unhitch it
 *
 * Records its tug; a hitched trailer does not move by itself (its tug
 * pulls it); players see it at the next sync.
 */
void
craft_vehicle_set_towed_by(
	CraftVehicle *self,
	guint         tug
){
	g_return_if_fail(CRAFT_IS_VEHICLE(self));
	if (self->towed_by == tug)
		return;
	self->towed_by = tug;
	self->st.speed = 0.0;
	craft_entity_mark_data_changed(CRAFT_ENTITY(self));
}

/**
 * craft_vehicle_get_lights:
 * @self: a vehicle
 *
 * Returns: whether its floodlights are on
 */
gboolean
craft_vehicle_get_lights(
	CraftVehicle *self
){
	g_return_val_if_fail(CRAFT_IS_VEHICLE(self), FALSE);
	return self->lights;
}

/**
 * craft_vehicle_set_lights:
 * @self: a vehicle with floodlights
 * @on: lights on (its generator runs) or off
 *
 * Switches its floodlights; nothing happens to a vehicle without any, and
 * an empty tank cannot switch them on.  Players see it at the next sync.
 */
void
craft_vehicle_set_lights(
	CraftVehicle *self,
	gboolean      on
){
	g_return_if_fail(CRAFT_IS_VEHICLE(self));
	on = on && self->spec->floodlights > 0 && (self->spec->tank == 0 || self->st.fuel > 0.0);
	if (self->lights == on)
		return;
	self->lights = on;
	craft_entity_mark_data_changed(CRAFT_ENTITY(self));
}

/**
 * craft_vehicle_flight: (skip)
 * @self: a vehicle
 *
 * Returns: (transfer none): what the server knows of it in the air, to change
 */
CraftVehicleFlight *
craft_vehicle_flight(
	CraftVehicle *self
){
	return &self->flight;
}

/**
 * craft_vehicle_get_uid:
 * @self: a vehicle
 *
 * Returns: its lasting id (kept in vehicles.yaml), never 0
 */
guint64
craft_vehicle_get_uid(
	CraftVehicle *self
){
	g_return_val_if_fail(CRAFT_IS_VEHICLE(self), 0);
	return self->uid;
}

/**
 * craft_vehicle_set_uid:
 * @self: a vehicle
 * @uid: the lasting id it had (0 is ignored)
 *
 * Gives a vehicle coming back from vehicles.yaml or parking its old id.
 */
void
craft_vehicle_set_uid(
	CraftVehicle *self,
	guint64       uid
){
	g_return_if_fail(CRAFT_IS_VEHICLE(self));
	if (uid != 0)
		self->uid = uid;
}

/**
 * craft_vehicle_get_tug_uid:
 * @self: a trailer
 *
 * Returns: the lasting id of the vehicle it is hitched to (also while that
 *   one is parked or not yet loaded), 0 when unhitched
 */
guint64
craft_vehicle_get_tug_uid(
	CraftVehicle *self
){
	g_return_val_if_fail(CRAFT_IS_VEHICLE(self), 0);
	return self->tug_uid;
}

/**
 * craft_vehicle_set_tug_uid:
 * @self: a trailer
 * @tug_uid: its tug's lasting id, 0 when unhitched
 *
 * Records the hitch by lasting id, so it comes back after a restart or
 * parking (craft_vehicles_reconcile() links the pair again).
 */
void
craft_vehicle_set_tug_uid(
	CraftVehicle *self,
	guint64       tug_uid
){
	g_return_if_fail(CRAFT_IS_VEHICLE(self));
	self->tug_uid = tug_uid;
}

/**
 * craft_vehicle_get_camper: (skip)
 * @self: a vehicle
 *
 * Returns: (transfer none) (nullable): a camper's interior and systems (a
 *   CraftCamper, server-private), or %NULL (0.60)
 */
gpointer
craft_vehicle_get_camper(
	CraftVehicle *self
){
	g_return_val_if_fail(CRAFT_IS_VEHICLE(self), NULL);
	return self->camper;
}

/**
 * craft_vehicle_set_camper: (skip)
 * @self: a vehicle
 * @camper: (transfer full) (nullable): a CraftCamper
 *
 * Gives a camper its interior (freeing any it had).
 */
void
craft_vehicle_set_camper(
	CraftVehicle *self,
	gpointer      camper
){
	g_return_if_fail(CRAFT_IS_VEHICLE(self));
	if (self->camper != NULL && self->camper != camper)
		craft_camper_free(self->camper);
	self->camper = camper;
}

/**
 * craft_vehicle_set_autopilot: (skip)
 * @self: a vehicle
 * @on: whether it drives itself
 * @throttle: -1 .. 1
 * @steer: -1 .. 1
 * @lift: -1 .. 1, an aircraft's climb (0.63)
 *
 * Lets a vehicle nobody drives drive itself (the /autodrive command, for
 * tests and screenshots of campers on the move, 0.60).
 */
void
craft_vehicle_set_autopilot(
	CraftVehicle *self,
	gboolean      on,
	gdouble       throttle,
	gdouble       steer,
	gdouble       lift
){
	g_return_if_fail(CRAFT_IS_VEHICLE(self));
	self->autopilot = on;
	self->auto_in.lift = CLAMP(lift, -1.0, 1.0);
	self->auto_in.throttle = CLAMP(throttle, -1.0, 1.0);
	self->auto_in.steer = CLAMP(steer, -1.0, 1.0);
	self->auto_in.brake = !on;
}
