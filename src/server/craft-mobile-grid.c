/* craft-mobile-grid.c - campers and the motorhome (0.60): the interiors
 * that move with their vehicles, and what is fitted in them
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A vehicle whose spec names a `grid:` (data/vehicles.yaml) is a camper:
 * it owns a CraftCamper, an LrgVoxelGrid made from its layout in
 * data/campers.yaml plus its systems (a battery, a fresh water tank, a
 * generator burning the vehicle's own fuel, a heater/AC). The grid's pose
 * follows the vehicle every tick: its floor's centre is the vehicle's base
 * and it turns with the heading (the grid's -Z is the vehicle's front).
 *
 * Players walk around inside on their own clients, which carry them along
 * as the camper moves (src/client/craft-client-rv.c); the server sees
 * them move like anyone on foot. What they do to the interior arrives as
 * RV_DIG, RV_PLACE and RV_USE, with the vehicle's entity id and a cell in
 * its grid, and is checked here: the vehicle is in the player's region,
 * the cell within reach, the camper's owner (or an operator) for anything
 * that changes it or reaches into its cargo.
 *
 * Fittings (craft_camper_fixture_of()):
 *  - a bed is a spawn point that travels with the camper, and sleeps at
 *    night;
 *  - a cabinet or the fridge opens the camper's cargo;
 *  - the stove cooks what the player holds (a furnace recipe whose result
 *    is food), on 25 Wh of the battery;
 *  - the sink fills an empty bottle, or gives a drink, from the tank;
 *  - the workbench is a crafting table;
 *  - the panel tells the battery, the water, the fuel and the systems;
 *    sneaking at it starts or stops the generator (the generator itself
 *    does that too);
 *  - the heater/AC switches the climate: anyone inside is sheltered and
 *    kept at 20 °C (craft-needs.c) while it runs on the battery;
 *  - a door opens and shuts with the cell above or below it;
 *  - a seat (the motorhome's cab) gets the player in to drive or ride;
 *  - anything else (the walls, the floor) uses the vehicle itself, as
 *    clicking its outside did before 0.60: hitch it, fuel it, its cargo.
 *
 * Systems, every tick (craft_mobile_grid_tick(), the vehicle's region):
 * the generator puts 1500 W into the battery and burns its fuel; being
 * towed or driven charges 300 W; the climate draws 800 W and stops when
 * the battery is flat; rain on a camper standing still fills the tank.
 *
 * Saves: the grid (its blocks and states, base64) and the systems go into
 * vehicles.yaml with the vehicle (world format 32).
 *
 * 0.74: the rooms of livable railway cars are campers too, kept where
 * their train is by craft-car-room.c.  What differs here: a car at speed
 * is taken to be anywhere it was in the last half second, a door is used
 * from the ground to climb in, open cars are built up freely, and planters
 * grow crops.
 */

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define REACH              (6.0)      /* blocks from the eye to a cell's centre */
#define GENERATOR_W        (1500.0)
#define CHARGE_W           (300.0)    /* an alternator while towed or driven */
#define CLIMATE_W          (800.0)
#define STOVE_WH           (25.0)
#define SINK_MB            (250.0)    /* a bottle or a drink */
#define RAIN_MB_PER_SECOND (15.0)
#define COMFORT_C          (20.0)
#define AIR_W              (1200.0)   /* an airtight cabin (0.80) */
#define DRIVE_W            (9000.0)   /* and its motors, at speed */

/* ── helpers ─────────────────────────────────────────────────────────── */

static void
say(
	CraftSession *s,
	const gchar  *text
){
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
}

static void
sayf(
	CraftSession *s,
	const gchar  *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
sayf(
	CraftSession *s,
	const gchar  *format,
	...
){
	va_list args;
	g_autofree gchar *text = NULL;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	say(s, text);
}

/* the camper @id in @region, or NULL */
static CraftVehicle *
camper_in(
	CraftTickRegion *region,
	guint            id
){
	guint i;

	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);

		if (CRAFT_IS_VEHICLE(e) && craft_entity_get_id(e) == id && !craft_entity_is_removed(e) &&
		    craft_vehicle_get_camper(CRAFT_VEHICLE(e)) != NULL)
			return CRAFT_VEHICLE(e);
	}
	return NULL;
}

/* pose: puts a camper's grid where its vehicle is now */
static void
pose(
	CraftVehicle *v
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	CraftVehicleState st;

	craft_vehicle_get_state(v, &st);
	/* the grid's -Z is the front, as the vehicle's heading (forward is -sin, -cos) */
	lrg_voxel_grid_set_pose(c->grid, st.pos[0], st.pos[1] + craft_vehicle_get_spec(v)->grid_y, st.pos[2],
	                        st.yaw * G_PI / 180.0);
}

/* pose_past: puts a train car's grid where it was @back ticks ago (0: now);
 * FALSE when that is not known, or a camper asked for any but now */
static gboolean
pose_past(
	CraftVehicle *v,
	guint         back
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	const gdouble *p;

	if (back == 0)
	{
		pose(v);
		return TRUE;
	}
	if (back >= c->past_n)
		return FALSE;
	p = c->past[(c->past_at + CRAFT_CAMPER_PAST - back) % CRAFT_CAMPER_PAST];
	lrg_voxel_grid_set_pose(c->grid, p[0], p[1] + craft_vehicle_get_spec(v)->grid_y, p[2], p[3] * G_PI / 180.0);
	return TRUE;
}

/* what the messages call it */
static const gchar *
noun(
	CraftCamper *c
){
	return (c->past_n > 0) ? "car" : "camper";
}

/* cell_world: the world centre of a grid cell (the camper posed now) */
static void
cell_world(
	CraftCamper *c,
	gint         x,
	gint         y,
	gint         z,
	gdouble     *out
){
	gdouble l[3] = { x + 0.5, y + 0.5, z + 0.5 };

	lrg_voxel_grid_to_world(c->grid, l, out);
}

/* within_reach: the cell is a block the player can touch from where they stand */
static gboolean
within_reach(
	CraftSession *s,
	CraftVehicle *v,
	gint          x,
	gint          y,
	gint          z
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	gdouble w[3];
	gdouble d[3];
	gboolean near = FALSE;
	guint back;

	if (!lrg_voxel_grid_contains(c->grid, x, y, z))
		return FALSE;
	/* a train car at speed is blocks ahead of where its rider saw it: near
	 * enough at any moment of the last half second is near enough */
	for (back = 0; !near && pose_past(v, back); back++)
	{
		cell_world(c, x, y, z, w);
		d[0] = w[0] - s->pos[0];
		d[1] = w[1] - (s->pos[1] + 1.62);
		d[2] = w[2] - s->pos[2];
		near = d[0] * d[0] + d[1] * d[1] + d[2] * d[2] <= REACH * REACH;
	}
	pose(v);
	return near;
}

#define MAX_TRUSTED (16)

/* trusted: the owner, an operator, or a player the owner trusts (0.62) */
static gboolean
trusted(
	CraftSession *s,
	CraftCamper  *c
){
	guint i;

	if (s->op || g_strcmp0(c->owner, s->name) == 0)
		return TRUE;
	/* where trains are bases, the owner's party lives there too (0.76) */
	if (c->party != 0 && c->party == s->party_id)
		return TRUE;
	/* a train car nobody owns is an operator's, as its train is; a camper
	 * nobody owns (older worlds) is everybody's */
	if (c->owner == NULL)
		return c->past_n == 0;
	for (i = 0; c->trusted != NULL && i < c->trusted->len; i++)
		if (g_strcmp0(g_ptr_array_index(c->trusted, i), s->name) == 0)
			return TRUE;
	return FALSE;
}

/* owner_may: only the camper's owner, the players they trust (0.62) or an
 * operator change it or reach into it */
static gboolean
owner_may(
	CraftSession *s,
	CraftCamper  *c
){
	if (trusted(s, c))
		return TRUE;
	sayf(s, "This %s is %s's.", noun(c), c->owner != NULL ? c->owner : "nobody");
	return FALSE;
}

/* lock_lets: a locked camper (0.62) keeps its door, beds, seats and fittings
 * to the owner and the trusted */
static gboolean
lock_lets(
	CraftSession *s,
	CraftCamper  *c
){
	if (!c->locked || trusted(s, c))
		return TRUE;
	sayf(s, "%s's %s is locked.", c->owner != NULL ? c->owner : "Nobody", noun(c));
	return FALSE;
}

static gboolean
is_night(
	CraftServer *self
){
	guint64 t = craft_server_get_level_time(self) % 24000;

	return t >= 13000 && t < 23000;
}

/* ── lifetime ────────────────────────────────────────────────────────── */

/**
 * craft_camper_free: (skip)
 * @camper: (nullable): a camper's state
 */
void
craft_camper_free(
	CraftCamper *camper
){
	if (camper == NULL)
		return;
	g_clear_object(&camper->grid);
	g_free(camper->owner);
	g_clear_pointer(&camper->trusted, g_ptr_array_unref);
	g_free(camper);
}

/**
 * craft_camper_copy: (skip)
 * @camper: a camper's state
 *
 * Returns: (transfer full): a deep copy (its own grid), for parking and saving
 */
CraftCamper *
craft_camper_copy(
	CraftCamper *camper
){
	CraftCamper *c;
	g_autoptr(GBytes) bytes = NULL;
	LrgVoxelWorld *w;

	g_return_val_if_fail(camper != NULL, NULL);
	c = g_new0(CraftCamper, 1);
	*c = *camper;
	c->owner = g_strdup(camper->owner);
	c->trusted = g_ptr_array_new_with_free_func(g_free);
	{
		guint i;

		for (i = 0; camper->trusted != NULL && i < camper->trusted->len; i++)
			g_ptr_array_add(c->trusted, g_strdup(g_ptr_array_index(camper->trusted, i)));
	}
	bytes = lrg_voxel_grid_to_bytes(camper->grid);
	w = lrg_voxel_grid_get_world(camper->grid);
	c->grid = lrg_voxel_grid_new_from_bytes(lrg_voxel_world_get_registry(w), bytes,
	                                        lrg_voxel_grid_get_voxel_size(camper->grid), NULL);
	if (c->grid == NULL)
	{
		/* cannot happen (our own bytes): keep the original's shape at least */
		c->grid = g_object_ref(camper->grid);
	}
	{
		gdouble p[3];

		lrg_voxel_grid_get_pivot(camper->grid, p);
		lrg_voxel_grid_set_pivot(c->grid, p[0], p[1], p[2]);
	}
	return c;
}

/**
 * craft_mobile_grid_attach: (skip)
 * @self: the server
 * @v: a vehicle just made
 * @owner: (nullable): who set it down
 *
 * Gives a camper its interior from its layout, a battery half charged and
 * a quarter of a tank of water; does nothing for other vehicles.
 */
void
craft_mobile_grid_attach(
	CraftServer  *self,
	CraftVehicle *v,
	const gchar  *owner
){
	const CraftVehicleSpec *spec = craft_vehicle_get_spec(v);
	CraftCamper *c;
	LrgVoxelGrid *grid;

	if (spec->grid == NULL || self->camper_table == NULL)
		return;
	grid = craft_camper_table_build(self->camper_table, spec->grid);
	if (grid == NULL)
		return;
	c = g_new0(CraftCamper, 1);
	c->grid = grid;
	c->battery = spec->battery * 0.5;
	c->water = spec->water * 0.25;
	c->owner = g_strdup(owner);
	c->trusted = g_ptr_array_new_with_free_func(g_free);
	craft_vehicle_set_camper(v, c);
	pose(v);
}

/**
 * craft_mobile_grid_describe: (skip)
 * @v: a camper
 * @extra: what its ENTITY_ADD / ENTITY_DATA says of it
 *
 * The grid's bytes (the client builds its own copy), and the systems:
 * `camper` is (battery Wh, water mB, generator, climate).
 */
void
craft_mobile_grid_describe(
	CraftVehicle    *v,
	GVariantBuilder *extra
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	g_autoptr(GBytes) bytes = NULL;

	if (c == NULL)
		return;
	bytes = lrg_voxel_grid_to_bytes(c->grid);
	g_variant_builder_add(extra, "{sv}", "grid",
	                      g_variant_new_from_bytes(G_VARIANT_TYPE_BYTESTRING, bytes, TRUE));
	g_variant_builder_add(extra, "{sv}", "camper",
	                      g_variant_new("(ddbb)", c->battery, c->water, c->generator, c->climate));
	/* 0.74: the train and the car it is the room of */
	if (c->past_n > 0)
		g_variant_builder_add(extra, "{sv}", "car", g_variant_new("(uu)", c->train, c->car));
	c->told_serial = lrg_voxel_grid_get_serial(c->grid);
	c->told_battery = c->battery;
}

/* ── systems ─────────────────────────────────────────────────────────── */

/**
 * craft_mobile_grid_systems: (skip)
 * @self: (nullable): the server
 * @region: (nullable): the region that ticks it; %NULL: none has it (a
 *   train car far from every player, from the global tick)
 * @v: a camper or a car's room
 * @dt: seconds
 *
 * Its battery, generator, climate, rain water and planters.
 */
void
craft_mobile_grid_systems(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftVehicle    *v,
	gdouble          dt
){
	const CraftVehicleSpec *spec = craft_vehicle_get_spec(v);
	CraftCamper *c = craft_vehicle_get_camper(v);
	gdouble hours = dt / 3600.0;
	CraftVehicleState st;
	gboolean moving;

	craft_vehicle_get_state(v, &st);
	moving = fabs(st.speed) > 0.2;

	/* 1. the generator: power for the fuel it burns */
	if (c->generator)
	{
		if (spec->generator <= 0.0 || craft_vehicle_get_fuel(v) <= 0.0)
			c->generator = FALSE;
		else
		{
			craft_vehicle_add_fuel(v, -spec->generator * dt);
			c->battery += GENERATOR_W * hours;
		}
	}
	/* 2. an alternator: the tug's while towed, its own engine while driven,
	 * a train car's on its axles */
	if (spec->solar <= 0.0 && ((craft_vehicle_get_towed_by(v) != 0 && moving) || craft_vehicle_get_rider(v, 0) != 0 ||
	                           (c->past_n > 0 && moving)))
		c->battery += CHARGE_W * hours;
	/* 0.80: one that runs on the sun: panels in, motors and air out */
	if (spec->solar > 0.0 && self != NULL)
	{
		gdouble hour = (gdouble)(craft_server_get_level_time(self) % 24000);
		gdouble day = (hour < 12000.0) ? sin(hour / 12000.0 * G_PI) : 0.0;
		CraftWeather w;

		craft_server_weather_at(self, (gint)floor(st.pos[0]), (gint)floor(st.pos[2]), &w);
		c->battery += spec->solar * day * w.sunlight * hours;
		if (moving && craft_vehicle_get_rider(v, 0) != 0)
			c->battery -= DRIVE_W * hours;
	}
	if (spec->airtight && craft_dimension_airless(craft_dimension_at(st.pos[0], st.pos[2])))
		c->battery -= AIR_W * hours;
	/* 3. the climate draws until the battery is flat */
	if (c->climate)
	{
		c->battery -= CLIMATE_W * hours;
		if (c->battery <= 0.0)
			c->climate = FALSE;
	}
	c->battery = CLAMP(c->battery, 0.0, spec->battery);
	/* 4. rain on a camper standing still runs into its tank */
	if (!moving && c->water < spec->water && self != NULL && (region == NULL || region->ticks % 20 == 0))
	{
		CraftWeather w;

		craft_server_weather_at(self, (gint)floor(st.pos[0]), (gint)floor(st.pos[2]), &w);
		if (w.kind == CRAFT_WEATHER_RAIN || w.kind == CRAFT_WEATHER_STORM)
			c->water = MIN((gdouble)spec->water, c->water + RAIN_MB_PER_SECOND * dt * (region != NULL ? 20.0 : 1.0));
	}
	/* 5. a train car's planters */
	if (c->past_n > 0 && self != NULL)
		craft_car_room_grow(self, v, dt);
}

/**
 * craft_mobile_grid_tick: (skip)
 * @v: a camper
 * @ctx: its region's tick
 *
 * Its systems and its pose; clients are told (ENTITY_DATA) when the
 * interior changed or the battery moved a quarter of a percent.
 */
void
craft_mobile_grid_tick(
	CraftVehicle    *v,
	CraftEntityTick *ctx
){
	const CraftVehicleSpec *spec = craft_vehicle_get_spec(v);
	CraftCamper *c = craft_vehicle_get_camper(v);

	if (c == NULL)
		return;
	craft_mobile_grid_systems(ctx->server, ctx->region, v, craft_entity_tick_get_dt(ctx));
	/* the grid follows; clients hear of what changed */
	pose(v);
	if (lrg_voxel_grid_get_serial(c->grid) != c->told_serial ||
	    fabs(c->battery - c->told_battery) >= MAX(spec->battery * 0.0025, 1.0))
		craft_entity_mark_data_changed(CRAFT_ENTITY(v));
}

/**
 * craft_mobile_grid_has_air: (skip)
 * @self: the server
 * @v: a vehicle
 *
 * Returns: whether its cabin holds air of its own (0.80): it is airtight, no
 *   door stands open and its battery is not flat
 */
gboolean
craft_mobile_grid_has_air(
	CraftServer  *self,
	CraftVehicle *v
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	guint sx;
	guint sy;
	guint sz;
	guint x;
	guint y;
	guint z;

	if (c == NULL || !craft_vehicle_get_spec(v)->airtight || c->battery <= 0.0)
		return FALSE;
	lrg_voxel_grid_get_size(c->grid, &sx, &sy, &sz);
	for (y = 0; y < sy; y++)
		for (z = 0; z < sz; z++)
			for (x = 0; x < sx; x++)
			{
				guint16 id = lrg_voxel_grid_get_voxel(c->grid, (gint)x, (gint)y, (gint)z, NULL);
				guint16 open = LRG_VOXEL_AIR;

				if (id != LRG_VOXEL_AIR && craft_camper_door_of(self->registry, id, NULL, &open) && id == open)
					return FALSE;
			}
	return TRUE;
}

/* inside: whether feet at @l (grid space) are in the interior.  A closed
 * one's is above the floor, under the roof and between the walls (a train
 * car's to its ends, where one steps over to the next); an open car's is
 * all of its deck */
static gboolean
inside(
	CraftVehicle  *v,
	const gdouble *l
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	CraftCarRoom kind = craft_vehicle_get_spec(v)->car_room;
	gdouble side = (kind == CRAFT_CAR_ROOM_OPEN) ? 0.0 : 0.5;
	gdouble end = (kind == CRAFT_CAR_ROOM_NONE) ? 0.5 : -0.4;
	guint sx;
	guint sy;
	guint sz;

	lrg_voxel_grid_get_size(c->grid, &sx, &sy, &sz);
	return l[0] > side && l[0] < sx - side && l[2] > end && l[2] < sz - end && l[1] >= 1.5 &&
	       l[1] < sy - (kind == CRAFT_CAR_ROOM_OPEN ? 0.0 : 1.0);
}

/**
 * craft_mobile_grid_stand: (skip)
 * @self: the server
 * @v: a vehicle
 * @seat: the seat one gets up from
 * @out: (out) (array fixed-size=3): where to stand, in the world
 *
 * The free place in a camper's room nearest to a seat (0.97): getting up
 * put the driver beside the middle of the vehicle, which in a motorhome is
 * under its floor.
 *
 * Returns: whether it has a room with such a place
 */
gboolean
craft_mobile_grid_stand(
	CraftServer  *self,
	CraftVehicle *v,
	guint         seat,
	gdouble      *out
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	gint from[3] = { -1, -1, -1 };
	gboolean right = FALSE;
	guint size[3];
	guint n;
	guint i;
	gint best = G_MAXINT;

	if (c == NULL)
		return FALSE;
	pose(v);
	lrg_voxel_grid_get_size(c->grid, &size[0], &size[1], &size[2]);
	n = size[0] * size[1] * size[2];
	/* 1. the seat: the left half's drives (as handle_use() has it) */
	for (i = 0; i < n; i++)
	{
		gint at[3] = { (gint)(i % size[0]), (gint)(i / size[0] % size[1]), (gint)(i / size[0] / size[1]) };

		if (craft_camper_fixture_of(self->registry, lrg_voxel_grid_get_voxel(c->grid, at[0], at[1], at[2], NULL)) == CRAFT_CAMPER_FIXTURE_SEAT &&
		    (from[0] < 0 || (!right && ((guint)at[0] < size[0] / 2) == (seat == 0))))
		{
			/* (the foremost on that side: an owner may have put in more) */
			memcpy(from, at, sizeof(from));
			right = ((guint)at[0] < size[0] / 2) == (seat == 0);
		}
	}
	if (from[0] < 0)
		return FALSE;
	/* 2. the nearest place with a floor, room for a head and walls about it */
	for (i = 0; i < n; i++)
	{
		gint at[3] = { (gint)(i % size[0]), (gint)(i / size[0] % size[1]), (gint)(i / size[0] / size[1]) };
		gint d = (at[0] - from[0]) * (at[0] - from[0]) + (at[2] - from[2]) * (at[2] - from[2]);
		gdouble l[3];

		if (d >= best || at[1] != from[1] || at[1] < 1 || (guint)at[1] + 1 >= size[1] ||
		    lrg_voxel_grid_get_voxel(c->grid, at[0], at[1], at[2], NULL) != LRG_VOXEL_AIR ||
		    lrg_voxel_grid_get_voxel(c->grid, at[0], at[1] + 1, at[2], NULL) != LRG_VOXEL_AIR ||
		    !lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_grid_get_voxel(c->grid, at[0], at[1] - 1, at[2], NULL)))
			continue;
		best = d;
		l[0] = at[0] + 0.5;
		l[1] = at[1] + 0.02;
		l[2] = at[2] + 0.5;
		lrg_voxel_grid_to_world(c->grid, l, out);
	}
	return best != G_MAXINT;
}

/**
 * craft_mobile_grid_aboard: (skip)
 * @region: a region
 * @feet: a player's feet
 *
 * Returns: (transfer none) (nullable): the camper whose interior they are in
 */
CraftVehicle *
craft_mobile_grid_aboard(
	CraftTickRegion *region,
	const gdouble   *feet
){
	return craft_mobile_grid_aboard_at(region, feet, NULL);
}

/**
 * craft_mobile_grid_aboard_at: (skip)
 * @region: a region
 * @feet: a player's feet, or where something was let go of
 * @at: (out caller-allocates) (optional) (array fixed-size=3): where in it
 *   that is, in its own cells
 *
 * craft_mobile_grid_aboard(), with the place (0.127).  In a running train
 * that is not what its pose now makes of @feet: a client's word is late, and
 * the car has gone on by blocks since.
 *
 * Returns: (transfer none) (nullable): the camper whose interior it is in
 */
CraftVehicle *
craft_mobile_grid_aboard_at(
	CraftTickRegion *region,
	const gdouble   *feet,
	gdouble         *at
){
	guint i;

	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		CraftCamper *c;
		gdouble l[3];
		gdouble p[3];
		gboolean in = FALSE;
		guint back;

		if (!CRAFT_IS_VEHICLE(e) || craft_entity_is_removed(e))
			continue;
		c = craft_vehicle_get_camper(CRAFT_VEHICLE(e));
		if (c == NULL)
			continue;
		craft_entity_get_position(e, p);
		if (fabs(p[0] - feet[0]) > 48.0 || fabs(p[2] - feet[2]) > 48.0)
			continue;
		if (c->past_n == 0)
		{
			lrg_voxel_grid_to_local(c->grid, feet, l);
			in = inside(CRAFT_VEHICLE(e), l);
		}
		else
		{
			/* a train car: anywhere it was in the last half second */
			for (back = 0; !in && pose_past(CRAFT_VEHICLE(e), back); back++)
			{
				lrg_voxel_grid_to_local(c->grid, feet, l);
				in = inside(CRAFT_VEHICLE(e), l);
			}
			pose(CRAFT_VEHICLE(e));
		}
		if (in)
		{
			if (at != NULL)
				memcpy(at, l, sizeof(l));
			return CRAFT_VEHICLE(e);
		}
	}
	return NULL;
}

/**
 * craft_mobile_grid_comfort: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @out_sheltered: (out): whether they are inside a camper (out of the rain)
 *
 * Returns: whether its climate keeps them at a comfortable temperature
 */
gboolean
craft_mobile_grid_comfort(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gboolean        *out_sheltered
){
	CraftVehicle *v = craft_mobile_grid_aboard(region, s->pos);
	CraftCamper *c = (v != NULL) ? craft_vehicle_get_camper(v) : NULL;

	(void)self;
	*out_sheltered = (c != NULL);
	/* 0.74: an open car shelters only where something is built overhead */
	if (c != NULL && craft_vehicle_get_spec(v)->car_room == CRAFT_CAR_ROOM_OPEN)
	{
		gdouble l[3];
		guint sy;
		gint y;

		lrg_voxel_grid_to_local(c->grid, s->pos, l);
		lrg_voxel_grid_get_size(c->grid, NULL, &sy, NULL);
		*out_sheltered = FALSE;
		for (y = (gint)floor(l[1]) + 2; y < (gint)sy; y++)
			if (lrg_voxel_grid_get_voxel(c->grid, (gint)floor(l[0]), y, (gint)floor(l[2]), NULL) != LRG_VOXEL_AIR)
				*out_sheltered = TRUE;
	}
	return c != NULL && c->climate;
}

/* ── the bed: a spawn point that travels ────────────────────────────── */

/**
 * craft_mobile_grid_respawn: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player respawning whose spawn is a camper's bed
 * @out: (out caller-allocates): where to put them
 *
 * Returns: whether the camper is here and its bed still there
 */
gboolean
craft_mobile_grid_respawn(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gdouble         *out
){
	guint i;
	guint16 bed;

	if (s->spawn_vehicle == 0)
		return FALSE;
	bed = lrg_voxel_block_registry_lookup(self->registry, "camper_bed");
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		CraftCamper *c;
		gdouble l[3];

		if (!CRAFT_IS_VEHICLE(e) || craft_entity_is_removed(e) ||
		    craft_vehicle_get_uid(CRAFT_VEHICLE(e)) != s->spawn_vehicle)
			continue;
		c = craft_vehicle_get_camper(CRAFT_VEHICLE(e));
		if (c == NULL || lrg_voxel_grid_get_voxel(c->grid, s->spawn_cell[0], s->spawn_cell[1], s->spawn_cell[2], NULL) != bed)
			return FALSE;
		pose(CRAFT_VEHICLE(e));
		/* on the bed (it is 9/16 high) */
		l[0] = s->spawn_cell[0] + 0.5;
		l[1] = s->spawn_cell[1] + 0.6;
		l[2] = s->spawn_cell[2] + 0.5;
		lrg_voxel_grid_to_world(c->grid, l, out);
		return TRUE;
	}
	return FALSE;
}

/* ── using the fittings ──────────────────────────────────────────────── */

/* use_bed: the spawn travels with the camper; sleep at night */
static void
use_bed(
	CraftServer  *self,
	CraftSession *s,
	CraftVehicle *v,
	gint          x,
	gint          y,
	gint          z
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	gdouble l[3] = { x + 0.5, y + 0.6, z + 0.5 };

	s->has_spawn = TRUE;
	lrg_voxel_grid_to_world(c->grid, l, s->spawn);
	s->spawn_vehicle = craft_vehicle_get_uid(v);
	s->spawn_cell[0] = x;
	s->spawn_cell[1] = y;
	s->spawn_cell[2] = z;
	if (is_night(self))
	{
		s->sleeping = TRUE;
		sayf(s, "You lie down in the %s. Your spawn point goes where it goes.", noun(c));
	}
	else
		sayf(s, "Spawn point set: it travels with the %s. You can only sleep at night.", noun(c));
}

/* use_stove: cooks one of what is held, on the battery */
static void
use_stove(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftCamper     *c
){
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftSmeltingRecipe *r;
	const CraftItemDef *out;
	CraftItemStack left;
	CraftItemStack food;

	if (held == NULL || craft_item_stack_is_empty(held))
	{
		say(s, "Hold something to cook on the stove.");
		return;
	}
	r = craft_smelting_table_lookup(self->smelting, held->item);
	out = (r != NULL) ? craft_item_registry_get(self->items, r->result) : NULL;
	if (out == NULL || out->kind != CRAFT_ITEM_KIND_FOOD)
	{
		say(s, "That does not cook.");
		return;
	}
	if (c->battery < STOVE_WH)
	{
		say(s, "The battery is too low to light the stove.");
		return;
	}
	c->battery -= STOVE_WH;
	left = *held;
	left.count--;
	craft_inventory_set(s->inventory, s->selected, left.count > 0 ? &left : NULL);
	food.item = r->result;
	food.count = MAX(r->count, 1);
	food.damage = 0;
	food.data = 0;
	if (craft_inventory_add(s->inventory, &food) > 0)
		craft_region_spawn_item(self, region, s->pos, &food, NULL);
	s->inv_dirty = TRUE;
	craft_region_sound(self, region, "stove_sizzle", s->pos[0], s->pos[1] + 1.0, s->pos[2]);
	sayf(s, "Cooked: %s.", out->name);
}

/* use_sink: a bottle filled, or a drink, from the tank */
static void
use_sink(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftCamper     *c
){
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def = (held != NULL && !craft_item_stack_is_empty(held))
	                          ? craft_item_registry_get(self->items, held->item) : NULL;

	if (c->water < SINK_MB)
	{
		say(s, "The water tank is empty.");
		return;
	}
	if (def != NULL && g_strcmp0(def->name, "empty_bottle") == 0)
	{
		CraftItemStack left = *held;
		CraftItemStack full = { craft_item_registry_lookup(self->items, "water_bottle"), 1, 0, 0 };

		left.count--;
		craft_inventory_set(s->inventory, s->selected, left.count > 0 ? &left : NULL);
		if (full.item != CRAFT_ITEM_NONE && craft_inventory_add(s->inventory, &full) > 0)
			craft_region_spawn_item(self, region, s->pos, &full, NULL);
		s->inv_dirty = TRUE;
		c->water -= SINK_MB;
		craft_region_sound(self, region, "water_tap", s->pos[0], s->pos[1] + 1.0, s->pos[2]);
		say(s, "You fill a bottle at the sink.");
		return;
	}
	/* a drink from the tap: the tank's water is clean */
	c->water -= SINK_MB;
	s->thirst = MIN(20.0, s->thirst + 6.0);
	s->health_dirty = TRUE;
	craft_region_sound(self, region, "water_tap", s->pos[0], s->pos[1] + 1.0, s->pos[2]);
	say(s, "You drink from the tap.");
}

/* use_panel: the camper's numbers; sneaking starts or stops the generator */
static void
use_panel(
	CraftSession *s,
	CraftVehicle *v,
	gboolean      sneak
){
	const CraftVehicleSpec *spec = craft_vehicle_get_spec(v);
	CraftCamper *c = craft_vehicle_get_camper(v);

	if (sneak && spec->generator > 0.0)
	{
		if (!c->generator && craft_vehicle_get_fuel(v) <= 0.0)
		{
			sayf(s, "The generator has no fuel: fill the %s's tank.", noun(c));
			return;
		}
		c->generator = !c->generator;
		craft_entity_mark_data_changed(CRAFT_ENTITY(v));
		say(s, c->generator ? "The generator starts." : "The generator stops.");
		return;
	}
	sayf(s, "%s: battery %.0f%% (%.0f of %.0f Wh), water %.0f of %.0f L%s%s",
	     spec->label, spec->battery > 0.0 ? c->battery / spec->battery * 100.0 : 0.0, c->battery, spec->battery,
	     c->water / 1000.0, spec->water / 1000.0,
	     (spec->generator > 0.0) ? (c->generator ? ", generator running" : ", generator off") : ", no generator",
	     spec->climate ? (c->climate ? ", heater/AC on" : ", heater/AC off") : "");
	if (spec->tank > 0)
		sayf(s, "Fuel: %.1f of %.0f L%s", craft_vehicle_get_fuel(v) / 1000.0, spec->tank / 1000.0,
		     spec->generator > 0.0 ? " (sneak and use the panel to start or stop the generator)" : "");
}

/* use_door: opens or shuts a door and the door cell above or below it;
 * TRUE when it opened */
static gboolean
use_door(
	CraftServer *self,
	CraftCamper *c,
	gint         x,
	gint         y,
	gint         z
){
	guint16 shut = LRG_VOXEL_AIR;
	guint16 open = LRG_VOXEL_AIR;
	guint16 state;
	guint16 id = lrg_voxel_grid_get_voxel(c->grid, x, y, z, &state);
	guint16 to;
	gint dy;

	if (!craft_camper_door_of(self->registry, id, &shut, &open))
		return FALSE;
	to = (id == shut) ? open : shut;
	lrg_voxel_grid_set_voxel(c->grid, x, y, z, to, state);
	for (dy = -1; dy <= 1; dy += 2)
	{
		guint16 st2;
		guint16 other = lrg_voxel_grid_get_voxel(c->grid, x, y + dy, z, &st2);

		if (other == shut || other == open)
			lrg_voxel_grid_set_voxel(c->grid, x, y + dy, z, to, st2);
	}
	return to == open;
}

/* door_foot: the lowest cell of the door at a cell, @y itself when it is none */
static gint
door_foot(
	CraftServer *self,
	CraftCamper *c,
	gint         x,
	gint         y,
	gint         z
){
	while (y > 0 && craft_camper_door_of(self->registry, lrg_voxel_grid_get_voxel(c->grid, x, y - 1, z, NULL), NULL, NULL))
		y--;
	return y;
}

/* below_floor: whether the player stands lower than the room's floor at
 * @floor: a train car's and a camper's are over a block above the ground,
 * higher than anyone jumps (campers since 0.97) */
static gboolean
below_floor(
	CraftSession *s,
	CraftVehicle *v,
	gint          floor
){
	gdouble l[3];

	lrg_voxel_grid_to_local(((CraftCamper *)craft_vehicle_get_camper(v))->grid, s->pos, l);
	return floor > 1 && l[1] < floor - 0.4;
}

/* in_sight: nothing of the world stands between a player's eye and a cell.
 * Fix: CWE-863 — a client names any cell in reach: a camper's door through
 * the wall of the garage it stands in would let a stranger into the garage */
static gboolean
in_sight(
	CraftTickRegion *region,
	CraftSession    *s,
	CraftCamper     *c,
	gint             x,
	gint             y,
	gint             z
){
	gdouble eye[3] = { s->pos[0], s->pos[1] + 1.62, s->pos[2] };
	gdouble to[3];
	gdouble d[3];
	gdouble far_;
	LrgVoxelRayHit hit;

	cell_world(c, x, y, z, to);
	d[0] = to[0] - eye[0];
	d[1] = to[1] - eye[1];
	d[2] = to[2] - eye[2];
	far_ = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
	return far_ < 0.6 || !lrg_voxel_world_raycast(region->world, LRG_VOXEL_RAY_COLLIDABLE, eye[0], eye[1], eye[2],
	                                              d[0] / far_, d[1] / far_, d[2] / far_, far_ - 0.5, &hit);
}

/* board: up the steps of a train car or a camper: a player on the ground
 * gets to stand in it, just inside the door (or on the deck's edge) at
 * @x, @z, on the floor at @y */
static void
board(
	CraftSession *s,
	CraftVehicle *v,
	gint          x,
	gint          y,
	gint          z
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	gdouble l[3];
	guint sx;
	guint sz;

	lrg_voxel_grid_get_size(c->grid, &sx, NULL, &sz);
	l[0] = CLAMP(x, 1, (gint)sx - 2) + 0.5;
	l[1] = y + 0.02;
	l[2] = CLAMP(z, 1, (gint)sz - 2) + 0.5;
	/* something is built there: stay outside */
	if (lrg_voxel_grid_get_voxel(c->grid, (gint)l[0], y, (gint)l[2], NULL) != LRG_VOXEL_AIR ||
	    lrg_voxel_grid_get_voxel(c->grid, (gint)l[0], y + 1, (gint)l[2], NULL) != LRG_VOXEL_AIR)
	{
		say(s, "The way in is blocked.");
		return;
	}
	lrg_voxel_grid_to_world(c->grid, l, s->pos);
	s->fall_peak = s->pos[1];
	s->moved = TRUE;
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_TELEPORT, "(ddddd)", s->pos[0], s->pos[1], s->pos[2],
	                                              s->yaw, s->pitch));
}

static void
handle_use(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftVehicle    *v,
	gint             x,
	gint             y,
	gint             z,
	gboolean         sneak
){
	const CraftVehicleSpec *spec = craft_vehicle_get_spec(v);
	CraftCamper *c = craft_vehicle_get_camper(v);
	guint16 id = lrg_voxel_grid_get_voxel(c->grid, x, y, z, NULL);
	CraftCamperFixture f = craft_camper_fixture_of(self->registry, id);
	guint sx;

	/* 0.62: a locked camper (its fittings, its door, and its walls: no one
	 * tows it off) is the owner's and the trusted's */
	if (!lock_lets(s, c))
		return;
	switch (f)
	{
	case CRAFT_CAMPER_FIXTURE_BED:
		use_bed(self, s, v, x, y, z);
		break;
	case CRAFT_CAMPER_FIXTURE_STORAGE:
		if (owner_may(s, c))
			craft_vehicles_open_cargo(self, region, s, v);
		break;
	case CRAFT_CAMPER_FIXTURE_STOVE:
		use_stove(self, region, s, c);
		break;
	case CRAFT_CAMPER_FIXTURE_SINK:
		use_sink(self, region, s, c);
		break;
	case CRAFT_CAMPER_FIXTURE_WORKBENCH:
		/* a crafting table: the 3 x 3 grid */
		craft_player_return_grid(self, region, s);
		s->grid_size = 3;
		s->inv_dirty = TRUE;
		break;
	case CRAFT_CAMPER_FIXTURE_PANEL:
		if (!sneak || owner_may(s, c))
			use_panel(s, v, sneak);
		break;
	case CRAFT_CAMPER_FIXTURE_GENERATOR:
		if (owner_may(s, c))
			use_panel(s, v, TRUE);
		break;
	case CRAFT_CAMPER_FIXTURE_CLIMATE:
		if (!spec->climate || !owner_may(s, c))
			break;
		if (!c->climate && c->battery <= 0.0)
		{
			sayf(s, "The battery is flat: start %s or %s to charge it.", c->past_n > 0 ? "a generator car" : "the generator",
			     c->past_n > 0 ? "run the train" : "tow the camper");
			break;
		}
		c->climate = !c->climate;
		say(s, c->climate ? "The heater/AC hums: inside it stays at 20 °C." : "The heater/AC is off.");
		craft_entity_mark_data_changed(CRAFT_ENTITY(v));
		break;
	case CRAFT_CAMPER_FIXTURE_PLANTER:
		if (owner_may(s, c))
			craft_car_room_plant(self, s, c, x, y, z);
		break;
	case CRAFT_CAMPER_FIXTURE_DOOR:
		/* 0.74: from the ground beside a train car, a door is the way up into
		 * it, and into a camper (0.97); sneaking only opens or shuts it */
		if (!sneak && below_floor(s, v, door_foot(self, c, x, y, z)) && !in_sight(region, s, c, x, y, z))
		{
			say(s, "Something is in the way.");
			break;
		}
		if (!sneak && below_floor(s, v, door_foot(self, c, x, y, z)))
		{
			guint16 open = LRG_VOXEL_AIR;

			if (craft_train_room_broken(self, region, s, craft_vehicle_get_uid(v)))
				break;

			craft_camper_door_of(self->registry, id, NULL, &open);
			if (id != open)
			{
				use_door(self, c, x, y, z);
				craft_region_sound(self, region, "door_open", s->pos[0], s->pos[1] + 1.0, s->pos[2]);
			}
			board(s, v, x, door_foot(self, c, x, y, z), z);
			break;
		}
		/* 0.66: heard by everyone near (the player stands at the door) */
		craft_region_sound(self, region, use_door(self, c, x, y, z) ? "door_open" : "door_close",
		                   s->pos[0], s->pos[1] + 1.0, s->pos[2]);
		break;
	case CRAFT_CAMPER_FIXTURE_SEAT:
		if (spec->seats == 0 || !in_sight(region, s, c, x, y, z))
			break;
		lrg_voxel_grid_get_size(c->grid, &sx, NULL, NULL);
		/* the left seat drives, the right one rides */
		craft_vehicles_mount(self, region, s, v, ((guint)x < sx / 2 || spec->seats < 2) ? 0 : 1);
		break;
	case CRAFT_CAMPER_FIXTURE_NONE:
	default:
		/* its walls: the vehicle itself (hitch, fuel, repair, cargo) */
		/* Fix: CWE-639 / CWE-862 — sneaking at a wall opens the vehicle's cargo
		 * box and, with a jerry can, draws its fuel out: that went round the
		 * owner check the cabinets and the panel make, so a stranger could
		 * empty a camper from outside. Sneaking is the owner's (or an
		 * operator's); hitching, pouring fuel in and getting in stay open */
		if (sneak && !owner_may(s, c))
			break;
		if (spec->car_room != CRAFT_CAR_ROOM_NONE && !sneak && below_floor(s, v, 2) && in_sight(region, s, c, x, y, z) &&
		    craft_train_room_broken(self, region, s, craft_vehicle_get_uid(v)))
			break;
		if (spec->car_room == CRAFT_CAR_ROOM_OPEN && !sneak && below_floor(s, v, 2) && in_sight(region, s, c, x, y, z))
		{
			board(s, v, x, 2, z);
			break;
		}
		craft_vehicles_interact(self, region, s, craft_entity_get_id(CRAFT_ENTITY(v)), sneak);
		break;
	}
}

static void
handle_dig(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftVehicle    *v,
	gint             x,
	gint             y,
	gint             z
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	guint16 state;
	guint16 id = lrg_voxel_grid_get_voxel(c->grid, x, y, z, &state);
	guint16 shut = LRG_VOXEL_AIR;
	guint16 open = LRG_VOXEL_AIR;
	guint16 item;

	if (id == LRG_VOXEL_AIR)
		return;
	if (craft_camper_is_shell(self->registry, id))
	{
		sayf(s, "That is part of the %s.", noun(c));
		return;
	}
	if (!owner_may(s, c))
		return;
	/* 0.74: a crop is harvested; a planter's goes with it */
	if (c->past_n > 0)
	{
		if (craft_car_room_harvest(self, region, s, c, x, y, z))
			return;
		if (craft_camper_fixture_of(self->registry, id) == CRAFT_CAMPER_FIXTURE_PLANTER)
			while (craft_car_room_harvest(self, region, s, c, x, y + 1, z) &&
			       lrg_voxel_grid_get_voxel(c->grid, x, y + 1, z, NULL) != LRG_VOXEL_AIR)
				lrg_voxel_grid_set_voxel(c->grid, x, y + 1, z, LRG_VOXEL_AIR, 0);
	}
	lrg_voxel_grid_set_voxel(c->grid, x, y, z, LRG_VOXEL_AIR, 0);
	/* a door comes out whole (both of its cells, one door) */
	if (craft_camper_door_of(self->registry, id, &shut, &open))
	{
		gint dy;

		for (dy = -1; dy <= 1; dy += 2)
		{
			guint16 other = lrg_voxel_grid_get_voxel(c->grid, x, y + dy, z, NULL);

			if (other == shut || other == open)
				lrg_voxel_grid_set_voxel(c->grid, x, y + dy, z, LRG_VOXEL_AIR, 0);
		}
		id = shut;
	}
	/* 0.82: a fridge goes whole, whichever half is broken */
	else
	{
		guint16 whole = craft_parts_whole(self->parts, id);
		gint oy = (whole != id) ? y - 1 : y + 1;
		guint16 half = (whole != id) ? whole : craft_parts_upper(self->parts, id);

		if (half != LRG_VOXEL_AIR && lrg_voxel_grid_contains(c->grid, x, oy, z) &&
		    lrg_voxel_grid_get_voxel(c->grid, x, oy, z, NULL) == half)
			lrg_voxel_grid_set_voxel(c->grid, x, oy, z, LRG_VOXEL_AIR, 0);
		id = whole;
	}
	if (s->mode != CRAFT_GAME_MODE_SURVIVAL)
		return;
	item = craft_item_registry_for_block(self->items, id);
	if (item != CRAFT_ITEM_NONE)
	{
		CraftItemStack st = { item, 1, 0, 0 };

		if (craft_inventory_add(s->inventory, &st) > 0)
			craft_region_spawn_item(self, region, s->pos, &st, NULL);
		s->inv_dirty = TRUE;
	}
}

/* needs_world: a block that does nothing in a room, or would be lost there:
 * one with contents or a machine in it, and pipes, wires, rails, liquids
 * and plants, which work with the world's blocks around them.
 *
 * Fix: CWE-664 -- a chest or a machine built into a car would have no block
 * entity, so what is said to be in it could never be there */
static gboolean
needs_world(
	CraftServer *self,
	guint16      block
){
	static const gchar *const parts[] = { "pipe", "cable", "wire", "rail", "duct", "conveyor", "computer", "monitor",
	                                      "farmland", "sapling", "tnt", "pump", "switch", "lever", "mast", "signal",
	                                      "fire", "portal", "pad", NULL };
	const gchar *name = lrg_voxel_block_registry_get_name(self->registry, block);
	g_autoptr(CraftBlockEntity) be = NULL;
	guint i;

	if (name == NULL || lrg_voxel_block_registry_get_render_mode(self->registry, block) == LRG_VOXEL_RENDER_LIQUID ||
	    (self->crops != NULL && craft_crop_table_for_block(self->crops, block) != NULL))
		return TRUE;
	for (i = 0; parts[i] != NULL; i++)
		if (strstr(name, parts[i]) != NULL)
			return TRUE;
	be = craft_block_entity_new_for_block(name, self->items, self->smelting);
	return be != NULL;
}

static void
handle_place(
	CraftServer     *self,
	CraftSession    *s,
	CraftVehicle    *v,
	gint             x,
	gint             y,
	gint             z,
	guint16          block
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def = (held != NULL && !craft_item_stack_is_empty(held))
	                          ? craft_item_registry_get(self->items, held->item) : NULL;
	CraftVehicleState st;
	guint16 state;
	guint16 upper;

	/* what is held, a block, into an empty cell of the interior */
	if (def == NULL || def->kind != CRAFT_ITEM_KIND_BLOCK || def->block != block || block == LRG_VOXEL_AIR)
		return;
	if (lrg_voxel_grid_get_voxel(c->grid, x, y, z, NULL) != LRG_VOXEL_AIR || !owner_may(s, c))
		return;
	/* (half a fridge is nothing one can place) */
	if (craft_parts_whole(self->parts, block) != block)
		return;
	/* Fix: CWE-20 — only the room: above the floor, under the roof, inside the
	 * walls (not under the chassis, nor in the air beside the hull) */
	{
		guint sx;
		guint sy;
		guint sz;

		lrg_voxel_grid_get_size(c->grid, &sx, &sy, &sz);
		if (craft_vehicle_get_spec(v)->car_room == CRAFT_CAR_ROOM_OPEN)
		{
			/* 0.74: an open car is built up from its deck, its whole width */
			if (y < 2)
				return;
		}
		else if (y < 2 || y > (gint)sy - 2 || x < 1 || x > (gint)sx - 2 || z < 1 || z > (gint)sz - 2)
			return;
	}
	/* a wall, a floor or a roof is made with the car, and never comes out again */
	if (c->past_n > 0 && craft_camper_is_shell(self->registry, block))
	{
		say(s, "That is what cars are made of: build with ordinary blocks.");
		return;
	}
	if (c->past_n > 0 && needs_world(self, block))
	{
		say(s, "That only works in the ground: a car has its own fittings (cabinets, stove, sink, planters, batteries).");
		return;
	}
	/* 0.82: what is two blocks high needs both, under the roof */
	upper = craft_parts_upper(self->parts, block);
	if (upper != LRG_VOXEL_AIR)
	{
		guint sx;
		guint sy;
		guint sz;

		lrg_voxel_grid_get_size(c->grid, &sx, &sy, &sz);
		/* (no room on wheels is three high: 0.83) */
		if (craft_parts_height(self->parts, block) > 2 || !lrg_voxel_grid_contains(c->grid, x, y + 1, z) ||
		    (craft_vehicle_get_spec(v)->car_room != CRAFT_CAR_ROOM_OPEN && y + 1 > (gint)sy - 2) ||
		    lrg_voxel_grid_get_voxel(c->grid, x, y + 1, z, NULL) != LRG_VOXEL_AIR)
		{
			say(s, "That is two blocks high: it needs more room above.");
			return;
		}
	}
	/* the player's heading in the camper decides what a facing block faces */
	craft_vehicle_get_state(v, &st);
	state = craft_blocks_placed_state(self->registry, block, s->yaw - st.yaw);
	lrg_voxel_grid_set_voxel(c->grid, x, y, z, block, state);
	if (upper != LRG_VOXEL_AIR)
		lrg_voxel_grid_set_voxel(c->grid, x, y + 1, z, upper,
		                         (guint16)(state | ((upper == block) ? CRAFT_DOOR_STATE_UPPER : 0u)));
	/* 0.74: a car's own door is two cells high */
	else if (c->past_n > 0 && craft_camper_door_of(self->registry, block, NULL, NULL) &&
	    lrg_voxel_grid_contains(c->grid, x, y + 1, z) &&
	    lrg_voxel_grid_get_voxel(c->grid, x, y + 1, z, NULL) == LRG_VOXEL_AIR)
		lrg_voxel_grid_set_voxel(c->grid, x, y + 1, z, block, state);
	if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
	{
		CraftItemStack left = *held;

		left.count--;
		craft_inventory_set(s->inventory, s->selected, left.count > 0 ? &left : NULL);
		s->inv_dirty = TRUE;
	}
}

/**
 * craft_mobile_grid_handle: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player
 * @type: the packet's type
 * @body: its body
 *
 * RV_DIG, RV_PLACE and RV_USE: what a player does inside a camper.
 *
 * Returns: whether @type was one of them (handled, or refused quietly)
 */
gboolean
craft_mobile_grid_handle(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftPacketType  type,
	GVariant        *body
){
	guint id;
	gint x;
	gint y;
	gint z;
	guint16 block = 0;
	gboolean sneak = FALSE;
	CraftVehicle *v;
	CraftCamper *c;

	if (type != CRAFT_PACKET_RV_DIG && type != CRAFT_PACKET_RV_PLACE && type != CRAFT_PACKET_RV_USE)
		return FALSE;
	if (type == CRAFT_PACKET_RV_DIG)
		g_variant_get(body, "(uiii)", &id, &x, &y, &z);
	else if (type == CRAFT_PACKET_RV_PLACE)
		g_variant_get(body, "(uiiiq)", &id, &x, &y, &z, &block);
	else
		g_variant_get(body, "(uiiib)", &id, &x, &y, &z, &sneak);
	/* Fix: CWE-20 / CWE-639 — a client names any entity and any cell: the
	 * camper must be in this region, the cell inside its grid and within
	 * reach of where the server has the player, and the player alive and
	 * not a spectator */
	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
		return TRUE;
	v = camper_in(region, id);
	if (v == NULL)
		return TRUE;
	c = craft_vehicle_get_camper(v);
	pose(v);
	if (!within_reach(s, v, x, y, z))
		return TRUE;
	if (type == CRAFT_PACKET_RV_DIG)
		handle_dig(self, region, s, v, x, y, z);
	else if (type == CRAFT_PACKET_RV_PLACE)
		handle_place(self, s, v, x, y, z, block);
	else
		handle_use(self, region, s, v, x, y, z, sneak);
	if (lrg_voxel_grid_get_serial(c->grid) != c->told_serial)
		craft_entity_mark_data_changed(CRAFT_ENTITY(v));
	return TRUE;
}

/* ── saving (vehicles.yaml, world format 32) ─────────────────────────── */

/**
 * craft_mobile_grid_save: (skip)
 * @camper: a camper's state
 * @text: a vehicles.yaml record being written
 *
 * Appends its interior and systems.
 */
void
craft_mobile_grid_save(
	CraftCamper *camper,
	GString     *text
){
	g_autoptr(GBytes) bytes = NULL;
	g_autofree gchar *b64 = NULL;
	gsize n;
	const guint8 *raw;

	if (camper == NULL)
		return;
	bytes = lrg_voxel_grid_to_bytes(camper->grid);
	raw = g_bytes_get_data(bytes, &n);
	b64 = g_base64_encode(raw, n);
	g_string_append_printf(text, "    grid: \"%s\"\n    battery: %.1f\n    water: %.0f\n", b64, camper->battery,
	                       camper->water);
	if (camper->generator)
		g_string_append(text, "    generator: true\n");
	if (camper->climate)
		g_string_append(text, "    climate: true\n");
	if (camper->owner != NULL && craft_claim_name_is_valid(camper->owner))
		g_string_append_printf(text, "    owner: \"%s\"\n", camper->owner);
	/* 0.62 (world format 33): the lock and the trusted */
	if (camper->locked)
		g_string_append(text, "    locked: true\n");
	if (camper->trusted != NULL && camper->trusted->len > 0)
	{
		guint i;

		g_string_append(text, "    trusted: [");
		for (i = 0; i < camper->trusted->len; i++)
			g_string_append_printf(text, "%s\"%s\"", i ? ", " : "", (const gchar *)g_ptr_array_index(camper->trusted, i));
		g_string_append(text, "]\n");
	}
}

/**
 * craft_mobile_grid_load: (skip)
 * @self: the server
 * @camper: a camper's state, fresh from its layout
 * @spec: its vehicle
 * @m: its vehicles.yaml record
 *
 * Takes the saved interior and systems when they are sound (a grid that is
 * not a grid, or of another size than the layout's, keeps the layout).
 */
void
craft_mobile_grid_load(
	CraftServer            *self,
	CraftCamper            *camper,
	const CraftVehicleSpec *spec,
	YamlMapping            *m
){
	const gchar *b64;
	const gchar *owner;

	if (camper == NULL || m == NULL)
		return;
	b64 = yaml_mapping_has_member(m, "grid") ? yaml_mapping_get_string_member(m, "grid") : NULL;
	if (b64 != NULL && strlen(b64) < 4 * 1024 * 1024)
	{
		gsize n = 0;
		g_autofree guchar *raw = g_base64_decode(b64, &n);
		g_autoptr(GBytes) bytes = g_bytes_new(raw, n);
		g_autoptr(GError) error = NULL;
		g_autoptr(LrgVoxelGrid) grid = lrg_voxel_grid_new_from_bytes(self->registry, bytes, 1.0f, &error);
		guint a[3];
		guint b[3];

		/* Fix: CWE-20 — a hand-edited or corrupt grid is refused, and one of
		 * another size than the layout's (a camper is its layout's shape:
		 * collision, seats and the hitch rely on it) is too */
		if (grid != NULL)
		{
			lrg_voxel_grid_get_size(grid, &a[0], &a[1], &a[2]);
			lrg_voxel_grid_get_size(camper->grid, &b[0], &b[1], &b[2]);
		}
		if (grid != NULL && a[0] == b[0] && a[1] == b[1] && a[2] == b[2])
		{
			g_object_unref(camper->grid);
			camper->grid = g_steal_pointer(&grid);
		}
		else
			g_warning("vehicles.yaml: a %s's interior is unreadable (%s): it is as it came", spec->name,
			          error != NULL ? error->message : "another size");
	}
	if (yaml_mapping_has_member(m, "battery"))
		camper->battery = CLAMP(yaml_mapping_get_double_member(m, "battery"), 0.0, spec->battery);
	if (yaml_mapping_has_member(m, "water"))
		camper->water = CLAMP(yaml_mapping_get_double_member(m, "water"), 0.0, (gdouble)spec->water);
	camper->generator = spec->generator > 0.0 && yaml_mapping_has_member(m, "generator") &&
	                    yaml_mapping_get_boolean_member(m, "generator");
	camper->climate = spec->climate && yaml_mapping_has_member(m, "climate") &&
	                  yaml_mapping_get_boolean_member(m, "climate");
	owner = yaml_mapping_has_member(m, "owner") ? yaml_mapping_get_string_member(m, "owner") : NULL;
	if (owner != NULL && craft_claim_name_is_valid(owner))
	{
		g_free(camper->owner);
		camper->owner = g_strdup(owner);
	}
	camper->locked = yaml_mapping_has_member(m, "locked") && yaml_mapping_get_boolean_member(m, "locked");
	{
		YamlSequence *tr = yaml_mapping_has_member(m, "trusted") ? yaml_mapping_get_sequence_member(m, "trusted") : NULL;
		guint i;

		if (camper->trusted == NULL)
			camper->trusted = g_ptr_array_new_with_free_func(g_free);
		/* Fix: CWE-20 — only names a player could have, and no more than the cap */
		for (i = 0; tr != NULL && i < yaml_sequence_get_length(tr) && camper->trusted->len < MAX_TRUSTED; i++)
		{
			const gchar *n = yaml_sequence_get_string_element(tr, i);

			if (n != NULL && craft_claim_name_is_valid(n))
				g_ptr_array_add(camper->trusted, g_strdup(n));
		}
	}
	/* NaN never gets past CLAMP as a number: zero it */
	if (!isfinite(camper->battery))
		camper->battery = 0.0;
	if (!isfinite(camper->water))
		camper->water = 0.0;
}

/**
 * craft_mobile_grid_may_touch: (skip)
 * @v: a vehicle
 * @s: a player
 *
 * Returns: whether the player may use or break it as a vehicle (anything
 *   but a locked camper of someone who does not trust them)
 */
gboolean
craft_mobile_grid_may_touch(
	CraftVehicle *v,
	CraftSession *s
){
	CraftCamper *c = craft_vehicle_get_camper(v);

	return c == NULL || !c->locked || trusted(s, c);
}

/**
 * craft_mobile_grid_owner_may: (skip)
 * @v: a vehicle
 * @s: a player
 *
 * Returns: whether the player may reach into it (its owner, the players they
 *   trust and operators; anyone, for a vehicle without an interior); they
 *   are told when not
 */
gboolean
craft_mobile_grid_owner_may(
	CraftVehicle *v,
	CraftSession *s
){
	CraftCamper *c = craft_vehicle_get_camper(v);

	return c == NULL || owner_may(s, c);
}

/* the camper the player stands in, or the nearest within eight blocks */
static CraftVehicle *
camper_near(
	CraftSession *s
){
	CraftTickRegion *region = s->region;
	CraftVehicle *best;
	gdouble best_d = 8.0 * 8.0;
	guint i;

	if (region == NULL)
		return NULL;
	best = craft_mobile_grid_aboard(region, s->pos);
	if (best != NULL)
		return best;
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gdouble p[3];
		gdouble d;

		if (!CRAFT_IS_VEHICLE(e) || craft_entity_is_removed(e) || craft_vehicle_get_camper(CRAFT_VEHICLE(e)) == NULL)
			continue;
		craft_entity_get_position(e, p);
		d = (p[0] - s->pos[0]) * (p[0] - s->pos[0]) + (p[2] - s->pos[2]) * (p[2] - s->pos[2]);
		if (d < best_d)
		{
			best_d = d;
			best = CRAFT_VEHICLE(e);
		}
	}
	return best;
}

/**
 * craft_mobile_grid_command: (skip)
 * @self: the server
 * @from: the player
 * @argc: the arguments after /camper
 * @argv: (array length=argc): them
 *
 * /camper: who owns the camper you stand in (or the nearest), whether it is
 * locked, who is trusted; lock, unlock, trust NAME, untrust NAME (the owner).
 *
 * Returns: (transfer full): the reply
 */
gchar *
craft_mobile_grid_command(
	CraftServer   *self,
	CraftSession  *from,
	gint           argc,
	gchar        **argv
){
	CraftVehicle *v = camper_near(from);
	CraftCamper *c = (v != NULL) ? craft_vehicle_get_camper(v) : NULL;
	const CraftVehicleSpec *spec;
	guint i;

	(void)self;
	if (c == NULL)
		return g_strdup("camper: stand in one (or in a train's car), or within eight blocks of one");
	spec = craft_vehicle_get_spec(v);
	if (argc == 0)
	{
		GString *t = g_string_new(NULL);

		g_string_append_printf(t, "%s: %s's, %s", spec->label, c->owner != NULL ? c->owner : "nobody",
		                       c->locked ? "locked" : "open");
		if (c->trusted != NULL && c->trusted->len > 0)
		{
			g_string_append(t, "; trusted:");
			for (i = 0; i < c->trusted->len; i++)
				g_string_append_printf(t, " %s", (const gchar *)g_ptr_array_index(c->trusted, i));
		}
		return g_string_free(t, FALSE);
	}
	/* the rest is the owner's (or an operator's) */
	if (!(c->owner == NULL || from->op || g_strcmp0(c->owner, from->name) == 0))
		return g_strdup_printf("camper: it is %s's", c->owner);
	if (c->owner == NULL)
		c->owner = g_strdup(from->name);
	if (g_strcmp0(argv[0], "lock") == 0 || g_strcmp0(argv[0], "unlock") == 0)
	{
		c->locked = g_strcmp0(argv[0], "lock") == 0;
		return g_strdup_printf("The %s is %s.", spec->label, c->locked ? "locked: only you and those you trust get in"
		                                                               : "unlocked");
	}
	if ((g_strcmp0(argv[0], "trust") == 0 || g_strcmp0(argv[0], "untrust") == 0) && argc == 2)
	{
		gboolean add = g_strcmp0(argv[0], "trust") == 0;

		if (!craft_claim_name_is_valid(argv[1]))
			return g_strdup("camper: no such name");
		for (i = 0; i < c->trusted->len; i++)
			if (g_ascii_strcasecmp(g_ptr_array_index(c->trusted, i), argv[1]) == 0)
				break;
		if (add && i == c->trusted->len)
		{
			if (c->trusted->len >= MAX_TRUSTED)
				return g_strdup_printf("camper: %u are trusted already", MAX_TRUSTED);
			g_ptr_array_add(c->trusted, g_strdup(argv[1]));
		}
		else if (!add && i < c->trusted->len)
			g_ptr_array_remove_index(c->trusted, i);
		return g_strdup_printf(add ? "%s may use your camper as you do." : "%s no longer may.", argv[1]);
	}
	return g_strdup("camper: /camper [lock | unlock | trust NAME | untrust NAME]");
}
