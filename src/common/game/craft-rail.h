/* craft-rail.h - railways (0.48): track geometry and rolling stock, shared
 * by the server (which lays track and runs trains) and the client (which
 * draws them)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_RAIL_H
#define CRAFT_RAIL_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/* ── track geometry ──────────────────────────────────────────────────── */

/**
 * CraftRailGeom:
 * @pa: where it starts (the rail head's height in y)
 * @ha: its heading there, a unit vector in x and z
 * @pb: where it ends
 * @hb: its heading there
 * @arc: whether it is a circular arc (otherwise a straight)
 * @length: blocks along it
 * @centre: an arc's centre, x and z
 * @radius: an arc's radius
 * @turn: an arc's turn, radians, positive turning from +x towards +z
 *
 * One piece of track: a straight, or an arc that leaves @pa along @ha.
 * The height changes evenly along it.
 */
typedef struct
{
	gdouble  pa[3];
	gdouble  ha[2];
	gdouble  pb[3];
	gdouble  hb[2];
	gboolean arc;
	gdouble  length;
	gdouble  centre[2];
	gdouble  radius;
	gdouble  turn;
} CraftRailGeom;

gboolean
craft_rail_geom_make(
	const gdouble *pa,
	const gdouble *ha,
	const gdouble *pb,
	CraftRailGeom *out
);

void
craft_rail_geom_at(
	const CraftRailGeom *geom,
	gdouble              s,
	gdouble             *pos,
	gdouble             *heading
);

gdouble
craft_rail_geom_project(
	const CraftRailGeom *geom,
	const gdouble       *point,
	gdouble             *distance
);

gdouble
craft_rail_geom_grade(
	const CraftRailGeom *geom
);

/* ── rolling stock (data/rolling-stock.yaml) ─────────────────────────── */

/**
 * CraftTrainLights:
 * @CRAFT_TRAIN_LIGHTS_HEAD: the headlights, at the end it runs to
 * @CRAFT_TRAIN_LIGHTS_INSIDE: the lamps in its cars
 * @CRAFT_TRAIN_LIGHTS_OUTSIDE: the lamps along its cars' outsides
 * @CRAFT_TRAIN_LIGHTS_LEFT: floodlights to the left of who looks ahead along it
 * @CRAFT_TRAIN_LIGHTS_RIGHT: and to the right
 * @CRAFT_TRAIN_LIGHTS_ALL: all of them
 *
 * A train's lights (0.127), each switched for the whole train.
 */
typedef enum
{
	CRAFT_TRAIN_LIGHTS_HEAD = 1 << 0,
	CRAFT_TRAIN_LIGHTS_INSIDE = 1 << 1,
	CRAFT_TRAIN_LIGHTS_OUTSIDE = 1 << 2,
	CRAFT_TRAIN_LIGHTS_LEFT = 1 << 3,
	CRAFT_TRAIN_LIGHTS_RIGHT = 1 << 4,
	CRAFT_TRAIN_LIGHTS_ALL = (1 << 5) - 1
} CraftTrainLights;

/**
 * CraftTraction:
 * @CRAFT_TRACTION_NONE: a car: pulled
 * @CRAFT_TRACTION_STEAM: a coal (or charcoal, coke) fire and a water tank
 * @CRAFT_TRACTION_FUEL: a tank of liquid or gas fuel (gasoline, diesel,
 *   heavy oil, natural gas, kerosene), burnt in an engine or a turbine
 * @CRAFT_TRACTION_ELECTRIC: the overhead line (catenary) and whatever
 *   generators feed it
 * @CRAFT_TRACTION_BATTERY: a battery, charged under a live overhead line
 * @CRAFT_TRACTION_HAND: whoever pumps it, and what they ate (0.76)
 *
 * What moves a locomotive.
 */
typedef enum
{
	CRAFT_TRACTION_NONE,
	CRAFT_TRACTION_STEAM,
	CRAFT_TRACTION_FUEL,
	CRAFT_TRACTION_ELECTRIC,
	CRAFT_TRACTION_BATTERY,
	CRAFT_TRACTION_HAND
} CraftTraction;

/**
 * CRAFT_TRAIN_FITS:
 *
 * How many kinds of part an engine or a car can be fitted with (0.76), in
 * the order of the pairs of bits that say how far: power, pull, speed,
 * economy, tank, quiet, plough, armour, shutters, spikes.
 */
#define CRAFT_TRAIN_FITS         (10)
#define CRAFT_TRAIN_FIT_POWER    (0)
#define CRAFT_TRAIN_FIT_PULL     (1)
#define CRAFT_TRAIN_FIT_SPEED    (2)
#define CRAFT_TRAIN_FIT_ECONOMY  (3)
#define CRAFT_TRAIN_FIT_TANK     (4)
#define CRAFT_TRAIN_FIT_QUIET    (5)
#define CRAFT_TRAIN_FIT_PLOUGH   (6)
#define CRAFT_TRAIN_FIT_ARMOUR   (7)
#define CRAFT_TRAIN_FIT_SHUTTERS (8)
#define CRAFT_TRAIN_FIT_SPIKES   (9)

/**
 * CraftRollingStock:
 * @name: the item and the kind (steam_locomotive, boxcar, ...)
 * @label: what players read
 * @model: its model file in data/models
 * @traction: what moves it (%CRAFT_TRACTION_NONE for a car)
 * @fuels: (array zero-terminated=1): the items it burns: canisters for a
 *   fuel locomotive, coal and the like for steam
 * @fuel_values: for each of @fuels: mB a canister holds, or seconds of
 *   full power one piece of solid fuel gives
 * @length: blocks, buffer to buffer
 * @width: blocks
 * @height: blocks above the rails
 * @mass: tonnes, empty
 * @power: kW at the wheels, flat out
 * @effort: kN, the most it pulls with (starting)
 * @max_speed: blocks per second
 * @burn: mB a second at full power (fuel), or water mB a second (steam)
 * @idle: mB a second while it stands with the engine running
 * @tank: mB of fuel (fuel), of water (steam); kJ of battery (battery)
 * @draw: watts it draws from the overhead line at full power (electric),
 *   or while charging (battery): the grid's scale, not the wheels'
 * @firebox: seconds of full power the firebox holds (steam)
 * @cargo: item slots
 * @fluid_tank: mB of fluid it carries (a tank car)
 * @seats: riders, the driver first (a locomotive)
 * @cab: where the driver sits, from the middle towards the front, as a
 *   share of the length (negative: towards the back, a steam engine's cab)
 * @flip: its model faces -x rather than +x
 * @sound: the engine loop the client plays (nullable)
 * @paint: what its model's colours are multiplied by, 0xRRGGBB (0.74)
 * @room: one lives in it (0.74): vehicles.yaml has its room by the same name
 *
 * One kind of locomotive or car.
 */
typedef struct
{
	gchar         *name;
	gchar         *label;
	gchar         *model;
	CraftTraction  traction;
	gchar        **fuels;
	gdouble       *fuel_values;
	gdouble        length;
	gdouble        width;
	gdouble        height;
	gdouble        mass;
	gdouble        power;
	gdouble        effort;
	gdouble        max_speed;
	gdouble        burn;
	gdouble        idle;
	gdouble        tank;
	gdouble        draw;
	gdouble        firebox;
	guint          cargo;
	guint          fluid_tank;
	guint          seats;
	gdouble        cab;
	gboolean       flip;
	gchar         *sound;
	gboolean       room;
	gboolean       heated;       /* one sits indoors, warm while an engine of the train works (0.97) */
	guint32        paint;
} CraftRollingStock;

/**
 * CraftRailLimits:
 * @gauge: blocks between the rails
 * @min_radius: the tightest curve, blocks
 * @max_grade: the steepest rise per block along the track
 * @max_length: the longest one piece of track, blocks
 * @clearance: blocks kept clear above the rails
 * @curve_accel: blocks/s² sideways a curve allows at its limit
 * @derail: times a curve's limit a train leaves the track at
 * @rolling: the share of a train's weight rolling resistance costs
 * @brake: blocks/s² the brakes give at full
 * @emergency: blocks/s² the emergency brake gives
 * @coupler: blocks between two cars' bodies
 * @mast_reach: blocks from an overhead line mast the wire reaches
 * @track_per_block: railway track items a block of track uses
 *
 * The railway's rules (the `railway:` part of data/rolling-stock.yaml).
 */
typedef struct
{
	gdouble gauge;
	gdouble min_radius;
	gdouble max_grade;
	gdouble max_length;
	gdouble clearance;
	gdouble curve_accel;
	gdouble derail;
	gdouble rolling;
	gdouble brake;
	gdouble emergency;
	gdouble coupler;
	gdouble mast_reach;
	gdouble track_per_block;
} CraftRailLimits;

typedef struct _CraftRollingStockTable CraftRollingStockTable;

CraftRollingStockTable *
craft_rolling_stock_table_load(
	const gchar  *data_dir,
	GError      **error
);

gboolean
craft_rolling_stock_table_add_dir(
	CraftRollingStockTable  *self,
	const gchar             *dir,
	gboolean                 rules,
	GError                 **error
);

void
craft_rolling_stock_table_free(
	CraftRollingStockTable *self
);

guint
craft_rolling_stock_table_get_count(
	CraftRollingStockTable *self
);

const CraftRollingStock *
craft_rolling_stock_table_get(
	CraftRollingStockTable *self,
	guint                   index
);

gint
craft_rolling_stock_table_find(
	CraftRollingStockTable *self,
	const gchar            *name
);

const CraftRailLimits *
craft_rolling_stock_table_get_limits(
	CraftRollingStockTable *self
);

gdouble
craft_rolling_stock_fuel_value(
	const CraftRollingStock *stock,
	const gchar             *item
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftRollingStockTable, craft_rolling_stock_table_free)

G_END_DECLS

#endif /* CRAFT_RAIL_H */
