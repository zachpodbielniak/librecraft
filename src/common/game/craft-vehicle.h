/* craft-vehicle.h - vehicles: their specs (data/vehicles.yaml) and the
 * physics client and server share
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_VEHICLE_H
#define CRAFT_VEHICLE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CraftVehicleMode:
 * @CRAFT_VEHICLE_LAND: drives on the ground (wheels)
 * @CRAFT_VEHICLE_WATER: floats and is rowed on water; crawls on land
 * @CRAFT_VEHICLE_RAIL: runs on rails; crawls off them
 * @CRAFT_VEHICLE_AIR: flies (0.63, the airship): climbs and sinks at its
 *   driver's will while it has fuel, sinks slowly without; lands anywhere
 * @CRAFT_VEHICLE_LANDER: falls, and is held up by its engine (0.79): thrust,
 *   tilt and fuel under the gravity of where it is
 *
 * Where a vehicle goes.
 */
typedef enum
{
	CRAFT_VEHICLE_LAND,
	CRAFT_VEHICLE_WATER,
	CRAFT_VEHICLE_RAIL,
	CRAFT_VEHICLE_AIR,
	CRAFT_VEHICLE_LANDER
} CraftVehicleMode;

/**
 * CraftCarRoom:
 * @CRAFT_CAR_ROOM_NONE: an ordinary vehicle
 * @CRAFT_CAR_ROOM_CLOSED: a railway car with walls and a roof: its model
 *   is the outside, its grid the inside
 * @CRAFT_CAR_ROOM_OPEN: a railway car with a deck, built on freely
 *
 * Whether a kind is the room of a livable railway car (0.74), which the
 * railway moves and nobody can set down by itself.
 */
typedef enum
{
	CRAFT_CAR_ROOM_NONE,
	CRAFT_CAR_ROOM_CLOSED,
	CRAFT_CAR_ROOM_OPEN
} CraftCarRoom;

/**
 * CraftVehicleSpec:
 * @name: the vehicle and its item (motorcycle, atv, truck, boat, minecart)
 * @label: what players read
 * @mode: where it goes
 * @fuel: the canister it burns (gasoline_canister, diesel_canister), or
 *   %NULL for none
 * @fluid: the fluid it burns (gasoline, diesel), or %NULL
 * @tank: mB its tank holds
 * @burn: mB burnt per block driven
 * @max_speed: blocks per second, flat out on good ground
 * @reverse: blocks per second backwards
 * @accel: blocks per second squared
 * @brake: blocks per second squared
 * @turn: degrees per second at speed
 * @mass: kilograms (how hard it hits, how it climbs)
 * @climb: blocks it drives up without a ramp (0 or 1)
 * @seats: 1 or 2 (0 for a trailer)
 * @cargo: inventory slots (0: none)
 * @health: hit points
 * @half_width: half its width, blocks (collision)
 * @height: its height, blocks
 * @seat_height: the rider's feet above its base
 * @trailer: it has no engine and is towed (0.33): no seats, no driving
 * @tow: blocks from its middle back to its tow hitch (0: it tows nothing)
 * @tongue: a trailer's blocks from its middle forward to its coupler
 * @idle_burn: mB of fuel a second while it runs standing (a light
 *   tower's generator with its lights on)
 * @floodlights: floodlights on its mast (0: none)
 * @mast: the mast's height raised, blocks above its base
 * @car_room: whether it is the room of a railway car (0.74)
 *
 * One kind of vehicle.
 */
typedef struct
{
	gchar            *name;
	gchar            *label;
	CraftVehicleMode  mode;
	gchar            *fuel;
	gchar            *fluid;
	guint             tank;
	gdouble           burn;
	gdouble           max_speed;
	gdouble           reverse;
	gdouble           accel;
	gdouble           brake;
	gdouble           turn;
	gdouble           mass;
	guint             climb;
	guint             seats;
	guint             cargo;
	gdouble           health;
	gdouble           half_width;
	gdouble           height;
	gdouble           seat_height;
	gboolean          trailer;
	gdouble           tow;
	gdouble           tongue;
	gdouble           idle_burn;
	guint             floodlights;
	gdouble           mast;
	gchar            *grid;       /* (nullable) its interior's layout (data/campers.yaml, 0.60) */
	gdouble           battery;    /* Wh its battery holds (0.60) */
	guint             water;      /* mB its fresh water tank holds */
	gdouble           generator;  /* mB of fuel a second while its generator runs; 0: none */
	gboolean          climate;    /* has a heater and air conditioner */
	gboolean          hover;      /* rides over water as over ground (0.91) */
	gboolean          heated;     /* a closed cab, warm while the engine has fuel (0.97) */
	gboolean          airtight;   /* its cabin holds air, its doors shut (0.80) */
	gdouble           solar;      /* W its panels give at noon under an open sky (0.80) */
	gdouble           half_length;  /* a long land vehicle's nose and tail stop at walls, 0: only its box does (0.97) */
	gdouble           seat_forward; /* a cab's seats this far ahead of the middle (0.60) */
	gdouble           seat_side;    /* and this far either side: the driver left, the passenger right */
	gdouble           lift;         /* an aircraft's climb, blocks a second (0.63) */
	gboolean          model_over;   /* its model is drawn over its grid (the airship's envelope, 0.63) */
	gdouble           model_y;      /* how high over its base the model sits */
	gdouble           grid_y;       /* its grid this far over its base (a hull riding low in the water, 0.63) */
	CraftCarRoom      car_room;     /* the room of a livable train car (0.74): the railway moves it */
} CraftVehicleSpec;

typedef struct _CraftVehicleTable CraftVehicleTable;

/**
 * CraftVehicleCell:
 * @solid: blocks a vehicle
 * @water: a fluid a boat floats on (its surface: @surface)
 * @rail: rail, which carries a minecart
 * @powered: a powered rail with power
 * @grip: how well wheels hold, 0..1 (asphalt 1, ice 0.15)
 * @speed: a factor on the top speed (asphalt 1.25)
 * @surface: the fluid's surface height in the cell, 0..1
 * @unknown: the chunk is not loaded (it is solid as well): a lander waits
 *   above it instead of crashing into it (0.79)
 *
 * What a vehicle meets in one block.
 */
typedef struct
{
	gboolean solid;
	gboolean water;
	gboolean rail;
	gboolean powered;
	gdouble  grip;
	gdouble  speed;
	gdouble  surface;
	gboolean unknown;
} CraftVehicleCell;

/**
 * CraftVehicleProbe:
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @out: (out caller-allocates): the cell
 * @data: the caller's data
 *
 * Tells the physics what is at a block (the client's copy of the world,
 * or a region's).
 */
typedef void (*CraftVehicleProbe) (gint              x,
                                   gint              y,
                                   gint              z,
                                   CraftVehicleCell *out,
                                   gpointer          data);

/**
 * CraftVehicleState:
 * @pos: the base's centre, world coordinates
 * @yaw: heading, degrees (the player's convention: forward is -sin, -cos)
 * @speed: along the heading, blocks per second (negative: backwards)
 * @vy: vertical speed
 * @fuel: mB in the tank
 * @on_ground: resting on something
 * @crash: the last step's impact, blocks per second (hitting a wall,
 *   landing hard); 0 when none
 *
 * Where a vehicle is and how it moves.
 */
typedef struct
{
	gdouble  pos[3];
	gdouble  yaw;
	gdouble  speed;
	gdouble  vy;
	gdouble  fuel;
	gboolean on_ground;
	gdouble  crash;
} CraftVehicleState;

/**
 * CraftVehicleInput:
 * @throttle: -1 (reverse) .. 1 (flat out)
 * @steer: -1 (left) .. 1 (right)
 * @brake: braking
 * @lift: -1 (down) .. 1 (up): an aircraft's climb (0.63)
 *
 * What the driver does.
 */
typedef struct
{
	gdouble  throttle;
	gdouble  steer;
	gboolean brake;
	gdouble  lift;
} CraftVehicleInput;

CraftVehicleTable *
craft_vehicle_table_load(
	const gchar  *data_dir,
	GError      **error
);

gboolean
craft_vehicle_table_add_rooms(
	CraftVehicleTable  *self,
	const gchar        *dir,
	GError            **error
);

void
craft_vehicle_table_free(
	CraftVehicleTable *self
);

guint
craft_vehicle_table_get_count(
	CraftVehicleTable *self
);

const CraftVehicleSpec *
craft_vehicle_table_get(
	CraftVehicleTable *self,
	guint              index
);

const CraftVehicleSpec *
craft_vehicle_table_lookup(
	CraftVehicleTable *self,
	const gchar       *name
);

void
craft_vehicle_step(
	const CraftVehicleSpec  *spec,
	CraftVehicleState       *state,
	const CraftVehicleInput *input,
	CraftVehicleProbe        probe,
	gpointer                 data,
	gdouble                  dt
);

void
craft_vehicle_lander_guide(
	const CraftVehicleSpec  *spec,
	const CraftVehicleState *state,
	CraftVehicleProbe        probe,
	gpointer                 data,
	CraftVehicleInput       *out
);

gboolean
craft_vehicle_lander_too_fast(
	const CraftVehicleSpec  *spec,
	const CraftVehicleState *state,
	gdouble                  height
);

gdouble
craft_vehicle_lander_impact(
	gdouble speed
);

gdouble
craft_vehicle_top_speed(
	const CraftVehicleSpec *spec
);

gdouble
craft_vehicle_coast_distance(
	const CraftVehicleSpec *spec
);

void
craft_vehicle_hitch_point(
	const CraftVehicleSpec  *spec,
	const CraftVehicleState *state,
	gdouble                 *out
);

void
craft_vehicle_coupler_point(
	const CraftVehicleSpec  *spec,
	const CraftVehicleState *state,
	gdouble                 *out
);

void
craft_vehicle_tow(
	const CraftVehicleSpec  *tug_spec,
	const CraftVehicleState *tug,
	const CraftVehicleSpec  *trailer_spec,
	CraftVehicleState       *trailer,
	CraftVehicleProbe        probe,
	gpointer                 data
);

void
craft_vehicle_seat(
	const CraftVehicleSpec  *spec,
	const CraftVehicleState *state,
	guint                    seat,
	gdouble                 *out
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftVehicleTable, craft_vehicle_table_free)

G_END_DECLS

#endif /* CRAFT_VEHICLE_H */
