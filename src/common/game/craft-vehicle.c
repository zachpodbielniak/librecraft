/* craft-vehicle.c - vehicles: their specs (data/vehicles.yaml) and the
 * physics client and server share
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * craft_vehicle_step() is pure: it reads the world only through a probe
 * the caller gives (the client's copy of the world, or a region's) and
 * changes only the state it is given.  The driver's client steps its own
 * vehicle every frame and sends where it got to; the server steps the
 * vehicles nobody drives and checks what drivers send against the spec
 * (src/server/craft-vehicle-entity.c).  So both agree on what a vehicle
 * can do, and a client cannot make one do more.
 *
 * Land vehicles: the throttle accelerates by accel × the grip of the
 * ground under the wheels (asphalt 1, grass and dirt 0.8, sand 0.5, snow
 * 0.35, ice 0.15), up to max_speed × the ground's speed factor (asphalt
 * 1.25); braking and reversing likewise; rolling and air drag slow a
 * coasting vehicle; steering turns at `turn` degrees a second once moving
 * (less on slippery ground).  Each horizontal axis moves on its own: a
 * block in the way is driven up when it is one high and the spec climbs
 * (and there is room above), otherwise the vehicle stops against it and
 * the impact is reported in `crash`.  Gravity pulls at 24 blocks per
 * second squared; a hard landing is an impact too.  An empty tank cuts
 * the throttle; fuel burns by the distance driven.
 *
 * Boats float at their waterline on water and are rowed (no fuel); on land
 * they crawl.  Minecarts run along rails: they keep to the rail's axis,
 * turn where the line turns, climb a rail one block up and roll down one
 * block down; a powered rail with power pushes them on; off the rails
 * they crawl.
 */

#include "librecraft.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

#define GRAVITY        (24.0)
#define TERMINAL       (50.0)
#define ROLL_DRAG      (0.8)     /* blocks per second squared, coasting */
#define AIR_DRAG       (0.004)   /* × speed², per second */
#define CRASH_WALL     (6.0)     /* hitting a wall faster than this hurts */
#define CRASH_FALL     (12.0)    /* landing faster than this hurts */
#define RAIL_FRICTION  (0.15)
#define RAIL_POWER     (8.0)
#define RAIL_PUSH      (1.5)
#define EPS            (1e-4)
#define CAR_FLOOR      (-0.6)    /* a livable train car's room below its deck height */
#define LANDER_SOFT    (4.0)     /* a lander's legs take this much */
#define LANDER_LOOK    (48)      /* how far down its guidance sees the ground */
/* the most a step may take: longer steps are split */
#define MAX_STEP       (0.05)

struct _CraftVehicleTable
{
	GPtrArray *specs;   /* (element-type CraftVehicleSpec) owned */
};

static void
spec_free(
	gpointer data
){
	CraftVehicleSpec *s = data;

	g_free(s->name);
	g_free(s->label);
	g_free(s->fuel);
	g_free(s->fluid);
	g_free(s->grid);
	g_free(s);
}

static gdouble
num(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback,
	gdouble      lo,
	gdouble      hi
){
	YamlNode *n = yaml_mapping_get_member(m, key);
	const gchar *text;
	gchar *end = NULL;
	gdouble v;

	if (n == NULL || yaml_node_get_node_type(n) != YAML_NODE_SCALAR)
		return fallback;
	text = yaml_node_get_scalar(n);
	if (text == NULL)
		return fallback;
	v = g_ascii_strtod(text, &end);
	if (end == text || !isfinite(v))
		return fallback;
	return CLAMP(v, lo, hi);
}

/* flag: a yes/no member (true, yes, on or 1; anything else or nothing is no) */
static gboolean
flag(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = yaml_mapping_get_member(m, key);
	const gchar *text;

	if (n == NULL || yaml_node_get_node_type(n) != YAML_NODE_SCALAR)
		return FALSE;
	text = yaml_node_get_scalar(n);
	return text != NULL && (g_ascii_strcasecmp(text, "true") == 0 || g_ascii_strcasecmp(text, "yes") == 0 ||
	                        g_ascii_strcasecmp(text, "on") == 0 || g_strcmp0(text, "1") == 0);
}

/* valid_name: 1 to 32 of a-z, 0-9 and _ (what a vehicle's name, an item's name, may be) */
static gboolean
valid_name(
	const gchar *name
){
	gsize i;
	gsize len = strlen(name);

	if (len == 0 || len > 32)
		return FALSE;
	for (i = 0; i < len; i++)
		if (!g_ascii_islower(name[i]) && !g_ascii_isdigit(name[i]) && name[i] != '_')
			return FALSE;
	return TRUE;
}

static gchar *
str(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = yaml_mapping_get_member(m, key);

	if (n == NULL || yaml_node_get_node_type(n) != YAML_NODE_SCALAR || yaml_node_get_scalar(n) == NULL)
		return NULL;
	return g_strdup(yaml_node_get_scalar(n));
}

/* everything of a vehicle but its name, label and mode */
static void
fill_spec(
	CraftVehicleSpec *s,
	YamlMapping      *m
){
	s->fuel = str(m, "fuel");
	s->fluid = str(m, "fluid");
	s->tank = (guint)num(m, "tank", 0, 0, 1000000);
	s->burn = num(m, "burn", 0.0, 0.0, 10000.0);
	s->max_speed = num(m, "max-speed", 8.0, 0.5, 60.0);
	s->reverse = num(m, "reverse", 3.0, 0.0, 20.0);
	s->accel = num(m, "accel", 4.0, 0.1, 40.0);
	s->brake = num(m, "brake", 8.0, 0.1, 60.0);
	s->turn = num(m, "turn", 90.0, 0.0, 720.0);
	s->mass = num(m, "mass", 200.0, 1.0, 100000.0);
	s->climb = (guint)num(m, "climb", 1, 0, 1);
	/* trailers (0.33): no engine, no seats; towed by a vehicle with a hitch */
	s->trailer = flag(m, "trailer");
	s->seats = s->trailer ? 0 : (guint)num(m, "seats", 1, 1, 2);
	s->tow = num(m, "tow", 0.0, 0.0, 6.0);
	s->tongue = s->trailer ? num(m, "tongue", 1.5, 0.3, 6.0) : 0.0;
	s->idle_burn = num(m, "idle-burn", 0.0, 0.0, 1000.0);
	s->floodlights = (guint)num(m, "floodlights", 0, 0, 8);
	s->mast = num(m, "mast", 0.0, 0.0, 12.0);
	s->cargo = (guint)num(m, "cargo", 0, 0, 27);
	s->health = num(m, "health", 40.0, 1.0, 1000.0);
	/* 0.60: campers are wider and taller than anything before them */
	s->half_width = num(m, "half-width", 0.45, 0.2, 3.0);
	s->height = num(m, "height", 1.0, 0.3, 5.0);
	/* 0.60: a camper's interior and its systems */
	s->grid = str(m, "grid");
	if (s->grid != NULL && !valid_name(s->grid))
		g_clear_pointer(&s->grid, g_free);
	s->battery = num(m, "battery", 0.0, 0.0, 100000.0);
	s->water = (guint)num(m, "water", 0, 0, 1000000);
	s->generator = num(m, "generator", 0.0, 0.0, 100.0);
	s->climate = flag(m, "climate");
	s->airtight = s->grid != NULL && flag(m, "airtight");
	s->hover = flag(m, "hover");
	s->heated = flag(m, "heated");
	s->solar = num(m, "solar", 0.0, 0.0, 100000.0);
	s->half_length = num(m, "half-length", 0.0, 0.0, 10.0);
	s->seat_forward = num(m, "seat-forward", 0.0, -10.0, 10.0);
	s->seat_side = num(m, "seat-side", 0.0, 0.0, 3.0);
	s->lift = num(m, "lift", 4.0, 0.5, 20.0);
	s->model_over = flag(m, "model-over");
	s->model_y = num(m, "model-y", 0.0, -10.0, 30.0);
	s->grid_y = num(m, "grid-y", 0.0, -4.0, 4.0);
	{
		g_autofree gchar *room = str(m, "car-room");

		if (s->grid != NULL && room != NULL)
			s->car_room = (g_strcmp0(room, "open") == 0) ? CRAFT_CAR_ROOM_OPEN : CRAFT_CAR_ROOM_CLOSED;
	}
	s->seat_height = num(m, "seat-height", 0.6, 0.0, 4.0);
	if (s->fuel == NULL || s->fluid == NULL || s->tank == 0)
	{
		g_clear_pointer(&s->fuel, g_free);
		g_clear_pointer(&s->fluid, g_free);
		s->tank = 0;
		s->burn = 0.0;
	}
}

/**
 * craft_vehicle_table_load:
 * @data_dir: (nullable): the data directory, or %NULL for the default
 * @error: return location for a #GError
 *
 * Reads data/vehicles.yaml (`vehicles: [ { name, mode, max-speed, ... } ]`;
 * see the file).  Numbers out of range are clamped; a vehicle without a
 * name, or a second one of a name, is an error.
 *
 * Returns: (transfer full) (nullable): the table, or %NULL on error
 */
CraftVehicleTable *
craft_vehicle_table_load(
	const gchar  *data_dir,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(data_dir != NULL ? data_dir : craft_get_data_dir(), "vehicles.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	CraftVehicleTable *self;
	YamlNode *root;
	YamlSequence *list;
	guint i;

	self = g_new0(CraftVehicleTable, 1);
	self->specs = g_ptr_array_new_with_free_func(spec_free);
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return self;
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		craft_vehicle_table_free(self);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	list = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
	       ? yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "vehicles") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && i < 64; i++)
	{
		YamlNode *n = yaml_sequence_get_element(list, i);
		YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		CraftVehicleSpec *s;
		g_autofree gchar *mode = NULL;

		if (m == NULL)
			continue;
		s = g_new0(CraftVehicleSpec, 1);
		s->name = str(m, "name");
		/* Fix: CWE-74 (injection into vehicles.yaml) / CWE-20 — the name is written back
		 * into the world's vehicles.yaml and matched against item names: only
		 * [a-z0-9_] up to 32 characters, so a hostile data file cannot smuggle YAML
		 * syntax or control characters into a save */
		if (s->name == NULL || !valid_name(s->name) || craft_vehicle_table_lookup(self, s->name) != NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY,
			            "%s: vehicle %u has no name, a name that is not 1-32 of a-z, 0-9 and _, or a name already used",
			            path, i);
			spec_free(s);
			craft_vehicle_table_free(self);
			return NULL;
		}
		s->label = str(m, "label");
		if (s->label == NULL)
			s->label = g_strdup(s->name);
		mode = str(m, "mode");
		s->mode = (g_strcmp0(mode, "water") == 0) ? CRAFT_VEHICLE_WATER
		          : (g_strcmp0(mode, "rail") == 0) ? CRAFT_VEHICLE_RAIL
		          : (g_strcmp0(mode, "air") == 0) ? CRAFT_VEHICLE_AIR
		          : (g_strcmp0(mode, "lander") == 0) ? CRAFT_VEHICLE_LANDER : CRAFT_VEHICLE_LAND;
		fill_spec(s, m);
		g_ptr_array_add(self->specs, s);
	}
	return self;
}

/**
 * craft_vehicle_table_add_rooms:
 * @self: a table
 * @dir: (type filename): the directory of a mod
 * @error: return location for a #GError
 *
 * Adds what runs in the train cars of a mod's `car-rooms.yaml` (0.81):
 * beside its `size:` and `layers:`, each may say `label:`, `open: true` (a
 * deck, not a closed car), `battery:`, `water:`, `climate:`, `cargo:`,
 * `generator:` with `fuel:`, `fluid:` and `tank:`, and `solar:`, as
 * data/vehicles.yaml does for the game's own.  The railway moves them, so
 * the rest is as every car has it.
 *
 * Returns: whether the file was right, or not there; when not, nothing
 *   was added
 */
gboolean
craft_vehicle_table_add_rooms(
	CraftVehicleTable  *self,
	const gchar        *dir,
	GError            **error
){
	g_autofree gchar *path = NULL;
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *rooms;
	guint before;
	guint i;

	g_return_val_if_fail(self != NULL && dir != NULL, FALSE);
	path = g_build_filename(dir, "car-rooms.yaml", NULL);
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	rooms = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
	        ? yaml_mapping_get_mapping_member(yaml_node_get_mapping(root), "campers") : NULL;
	before = self->specs->len;
	for (i = 0; rooms != NULL && i < yaml_mapping_get_size(rooms) && i < 64; i++)
	{
		const gchar *name = yaml_mapping_get_key(rooms, i);
		YamlMapping *m = yaml_mapping_get_mapping_member(rooms, name);
		CraftVehicleSpec *s;

		if (m == NULL || name == NULL || !valid_name(name) || craft_vehicle_table_lookup(self, name) != NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY,
			            "%s: room %u needs a name of its own, 1-32 of a-z, 0-9 and _", path, i + 1);
			g_ptr_array_set_size(self->specs, (gint)before);
			return FALSE;
		}
		s = g_new0(CraftVehicleSpec, 1);
		s->name = g_strdup(name);
		s->label = str(m, "label");
		if (s->label == NULL)
			s->label = g_strdup(name);
		s->mode = CRAFT_VEHICLE_LAND;
		fill_spec(s, m);
		/* what makes it a railway car, whatever the file says */
		g_free(s->grid);
		s->grid = g_strdup(name);
		s->car_room = flag(m, "open") ? CRAFT_CAR_ROOM_OPEN : CRAFT_CAR_ROOM_CLOSED;
		s->trailer = TRUE;
		s->seats = 0;
		s->airtight = FALSE;
		s->grid_y = CAR_FLOOR;
		s->mass = 20000.0;
		s->health = 400.0;
		s->half_width = 2.5;
		s->height = 4.8;
		g_ptr_array_add(self->specs, s);
	}
	return TRUE;
}

/**
 * craft_vehicle_table_free:
 * @self: (nullable): a table
 */
void
craft_vehicle_table_free(
	CraftVehicleTable *self
){
	if (self == NULL)
		return;
	g_ptr_array_unref(self->specs);
	g_free(self);
}

/**
 * craft_vehicle_table_get_count:
 * @self: a table
 *
 * Returns: how many kinds of vehicle there are
 */
guint
craft_vehicle_table_get_count(
	CraftVehicleTable *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->specs->len;
}

/**
 * craft_vehicle_table_get:
 * @self: a table
 * @index: which
 *
 * Returns: (transfer none) (nullable): the spec, or %NULL out of range
 */
const CraftVehicleSpec *
craft_vehicle_table_get(
	CraftVehicleTable *self,
	guint              index
){
	g_return_val_if_fail(self != NULL, NULL);
	return (index < self->specs->len) ? g_ptr_array_index(self->specs, index) : NULL;
}

/**
 * craft_vehicle_table_lookup:
 * @self: a table
 * @name: (nullable): a vehicle's name (its item's)
 *
 * Returns: (transfer none) (nullable): the spec, or %NULL
 */
const CraftVehicleSpec *
craft_vehicle_table_lookup(
	CraftVehicleTable *self,
	const gchar       *name
){
	guint i;

	g_return_val_if_fail(self != NULL, NULL);
	for (i = 0; name != NULL && i < self->specs->len; i++)
	{
		CraftVehicleSpec *s = g_ptr_array_index(self->specs, i);

		if (g_strcmp0(s->name, name) == 0)
			return s;
	}
	return NULL;
}

/**
 * craft_vehicle_top_speed:
 * @spec: a vehicle
 *
 * Returns: the fastest it can ever go, blocks per second (its top speed
 *   on the best ground, powered rails for a minecart): what a server
 *   allows a driver
 */
gdouble
craft_vehicle_top_speed(
	const CraftVehicleSpec *spec
){
	g_return_val_if_fail(spec != NULL, 0.0);
	return spec->max_speed * 1.25;
}

/**
 * craft_vehicle_coast_distance:
 * @spec: a vehicle
 *
 * Fix: CWE-770 / CWE-840 (business logic: driving with no fuel) — what a
 * server may allow a driver with an empty tank.  An engine that cuts out
 * at top speed rolls on against the weakest rolling resistance (grip
 * floored at 0.3) and the air: v' = -(r + a v²), so it stops after
 * ln(1 + a v² / r) / (2 a) blocks.  Nothing else drives a vehicle with a
 * tank, so no coast is longer.
 *
 * Returns: the farthest an empty vehicle can roll, in blocks
 */
gdouble
craft_vehicle_coast_distance(
	const CraftVehicleSpec *spec
){
	gdouble v;
	gdouble r = ROLL_DRAG * 0.3;

	g_return_val_if_fail(spec != NULL, 0.0);
	v = craft_vehicle_top_speed(spec);
	return log(1.0 + AIR_DRAG * v * v / r) / (2.0 * AIR_DRAG);
}

/**
 * craft_vehicle_seat:
 * @spec: a vehicle
 * @state: where it is
 * @seat: 0 (the driver) or 1 (the passenger)
 * @out: (out caller-allocates) (array fixed-size=3): the rider's feet
 *
 * Where a rider sits: the driver over the middle, a passenger behind.
 */
void
craft_vehicle_seat(
	const CraftVehicleSpec  *spec,
	const CraftVehicleState *state,
	guint                    seat,
	gdouble                 *out
){
	gdouble yaw = state->yaw * G_PI / 180.0;
	gdouble back = (seat == 0) ? 0.0 : 0.7;

	/* 0.60: a cab's seats side by side, ahead of the middle (the motorhome):
	 * forward is (-sin, -cos), right is (cos, -sin) */
	if (spec->seat_forward != 0.0 || spec->seat_side != 0.0)
	{
		gdouble side = (seat == 0) ? -spec->seat_side : spec->seat_side;

		out[0] = state->pos[0] - sin(yaw) * spec->seat_forward + cos(yaw) * side;
		out[1] = state->pos[1] + spec->seat_height;
		out[2] = state->pos[2] - cos(yaw) * spec->seat_forward - sin(yaw) * side;
		return;
	}

	out[0] = state->pos[0] + sin(yaw) * back;
	out[1] = state->pos[1] + spec->seat_height;
	out[2] = state->pos[2] + cos(yaw) * back;
}

/* ── physics ─────────────────────────────────────────────────────────── */

static void
cell(
	CraftVehicleProbe  probe,
	gpointer           data,
	gint               x,
	gint               y,
	gint               z,
	CraftVehicleCell  *out
){
	memset(out, 0, sizeof(*out));
	out->grip = 0.8;
	out->speed = 1.0;
	probe(x, y, z, out, data);
	out->grip = isfinite(out->grip) ? CLAMP(out->grip, 0.0, 1.0) : 0.8;
	out->speed = isfinite(out->speed) ? CLAMP(out->speed, 0.0, 1.25) : 1.0;
	out->surface = isfinite(out->surface) ? CLAMP(out->surface, 0.0, 1.0) : 1.0;
}

/* hits: something solid inside the vehicle's box with its base at @p */
static gboolean
hits(
	const CraftVehicleSpec *spec,
	CraftVehicleProbe       probe,
	gpointer                data,
	const gdouble          *p
){
	gint x0 = (gint)floor(p[0] - spec->half_width + EPS);
	gint x1 = (gint)floor(p[0] + spec->half_width - EPS);
	gint y0 = (gint)floor(p[1] + EPS);
	gint y1 = (gint)floor(p[1] + spec->height - EPS);
	gint z0 = (gint)floor(p[2] - spec->half_width + EPS);
	gint z1 = (gint)floor(p[2] + spec->half_width - EPS);
	gint x;
	gint y;
	gint z;
	gboolean sunk = FALSE;

	if (spec->hover)
	{
		CraftVehicleCell over;

		cell(probe, data, (gint)floor(p[0]), y0 + 1, (gint)floor(p[2]), &over);
		sunk = over.water;
	}
	for (y = y0; y <= y1; y++)
		for (z = z0; z <= z1; z++)
			for (x = x0; x <= x1; x++)
			{
				CraftVehicleCell c;

				cell(probe, data, x, y, z, &c);
				/* (0.91) a hovering one stands on water too, unless it is in it already */
				if (c.solid || (spec->hover && c.water && y < y0 + 1 && !sunk))
					return TRUE;
			}
	return FALSE;
}

/*
 * end_in:
 *
 * How many of the points of a long vehicle's nose (@end 1) or tail (-1) are
 * in something solid with its base at @p (0.97).  Its box is a square as
 * wide as it is, so its ends went into cliffs and houses.  Only what stands
 * over two blocks high counts, which is where a camper's floor is: what is
 * lower goes under it, and a gentle hillside is climbed.  The points are
 * less than a block apart: a tree's trunk is not missed.
 *
 * The driver's client keeps to this; the server holds nobody to more than
 * the box (its state is the client's, a little late, and would pull honest
 * drivers back).
 */
static guint
end_in(
	const CraftVehicleSpec *spec,
	CraftVehicleProbe       probe,
	gpointer                data,
	const gdouble          *p,
	gdouble                 yaw_deg,
	gint                    end
){
	gdouble yaw = yaw_deg * G_PI / 180.0;
	gint y0 = (gint)floor(p[1] + EPS) + 2;
	gint y1 = (gint)floor(p[1] + spec->height - EPS);
	gdouble half = spec->half_width - 0.1;
	guint across_n = (guint)ceil(2.0 * half / 0.9);
	guint n = 0;
	gdouble along;
	guint k;
	gint y;

	if (spec->half_length <= spec->half_width)
		return 0;
	for (along = spec->half_width; along < spec->half_length; along += 0.9)
		for (k = 0; k <= across_n; k++)
			for (y = y0; y <= y1; y++)
			{
				/* forward is (-sin, -cos), right is (cos, -sin) */
				gdouble ahead = end * MIN(along + 0.9, spec->half_length - 0.1);
				gdouble across = -half + 2.0 * half * k / MAX(across_n, 1u);
				CraftVehicleCell c;

				cell(probe, data, (gint)floor(p[0] - sin(yaw) * ahead + cos(yaw) * across), y,
				     (gint)floor(p[2] - cos(yaw) * ahead - sin(yaw) * across), &c);
				n += c.solid ? 1 : 0;
			}
	return n;
}

/* move_axis: moves along one axis; a one-block step is climbed when
 * @climb; blocked, it reports the impact */
static gdouble
move_axis(
	const CraftVehicleSpec *spec,
	CraftVehicleState      *st,
	CraftVehicleProbe       probe,
	gpointer                data,
	guint                   axis,
	gdouble                 d,
	gboolean                climb
){
	gdouble p[3];

	if (d == 0.0)
		return 0.0;
	memcpy(p, st->pos, sizeof(p));
	p[axis] += d;
	/* only the end that goes first: the other may leave what it is in */
	if (spec->half_length > spec->half_width)
	{
		gint first = (st->speed < 0.0) ? -1 : 1;

		if (end_in(spec, probe, data, p, st->yaw, first) > end_in(spec, probe, data, st->pos, st->yaw, first))
			return 0.0;
	}
	if (!hits(spec, probe, data, p))
	{
		st->pos[axis] = p[axis];
		return d;
	}
	if (climb && st->on_ground)
	{
		gdouble up[3];

		memcpy(up, p, sizeof(up));
		up[1] = floor(st->pos[1] + EPS) + 1.0;
		if (up[1] - st->pos[1] <= 1.0 + EPS && !hits(spec, probe, data, up))
		{
			gdouble above[3];

			memcpy(above, st->pos, sizeof(above));
			above[1] = up[1];
			if (!hits(spec, probe, data, above))
			{
				memcpy(st->pos, up, sizeof(up));
				return d;
			}
		}
	}
	return 0.0;
}

/* the ground under the middle of the base */
static void
ground(
	CraftVehicleProbe  probe,
	gpointer           data,
	const gdouble     *p,
	CraftVehicleCell  *out
){
	cell(probe, data, (gint)floor(p[0]), (gint)floor(p[1] - 0.05), (gint)floor(p[2]), out);
}

static void
vertical(
	const CraftVehicleSpec *spec,
	CraftVehicleState      *st,
	CraftVehicleProbe       probe,
	gpointer                data,
	gdouble                 dt
){
	gdouble p[3];

	/* (0.52) on the Moon a sixth as hard: a rover floats over a crater's rim */
	st->vy = MAX(st->vy - GRAVITY * craft_dimension_gravity(craft_dimension_at(st->pos[0], st->pos[2])) * dt, -TERMINAL);
	memcpy(p, st->pos, sizeof(p));
	p[1] += st->vy * dt;
	if (!hits(spec, probe, data, p))
	{
		st->pos[1] = p[1];
		st->on_ground = FALSE;
		return;
	}
	if (st->vy < 0.0)
	{
		/* landed: on top of the block the base reached */
		st->pos[1] = floor(p[1] + EPS) + 1.0;
		if (hits(spec, probe, data, st->pos))
			st->pos[1] = p[1] - st->vy * dt;   /* (wedged: stay) */
		if (-st->vy > CRASH_FALL)
			st->crash = MAX(st->crash, -st->vy);
		st->on_ground = TRUE;
	}
	st->vy = 0.0;
}

/* drive: throttle, brake and drag on @speed with @grip, capped at @top */
static void
drive(
	const CraftVehicleSpec  *spec,
	CraftVehicleState       *st,
	const CraftVehicleInput *in,
	gdouble                  grip,
	gdouble                  top,
	gdouble                  dt
){
	gdouble throttle = CLAMP(isfinite(in->throttle) ? in->throttle : 0.0, -1.0, 1.0);
	gdouble v = st->speed;

	if (spec->tank > 0 && st->fuel <= 0.0)
		throttle = 0.0;
	if (in->brake)
	{
		gdouble b = spec->brake * MAX(grip, 0.3) * dt;

		v = (fabs(v) <= b) ? 0.0 : v - copysign(b, v);
	}
	else if (throttle > 0.0)
		v += (v < 0.0) ? spec->brake * grip * throttle * dt : spec->accel * grip * throttle * dt;
	else if (throttle < 0.0)
		v += (v > 0.0) ? spec->brake * grip * throttle * dt : spec->accel * 0.5 * grip * throttle * dt;
	/* coasting: rolling resistance; always: the air */
	if (throttle == 0.0 && !in->brake)
	{
		gdouble r = ROLL_DRAG * MAX(grip, 0.3) * dt;

		v = (fabs(v) <= r) ? 0.0 : v - copysign(r, v);
	}
	v -= copysign(MIN(fabs(v), AIR_DRAG * v * v * dt), v);
	st->speed = CLAMP(v, -spec->reverse, top);
}

static void
step_land(
	const CraftVehicleSpec  *spec,
	CraftVehicleState       *st,
	const CraftVehicleInput *in,
	CraftVehicleProbe        probe,
	gpointer                 data,
	gdouble                  dt,
	gboolean                 boat_on_land
){
	CraftVehicleCell under;
	gdouble grip;
	gdouble top;
	gdouble yaw;
	gdouble dx;
	gdouble dz;
	gdouble moved;
	gdouble before = st->speed;
	gdouble steer = CLAMP(isfinite(in->steer) ? in->steer : 0.0, -1.0, 1.0);

	ground(probe, data, st->pos, &under);
	grip = st->on_ground ? (under.water ? 0.3 : under.grip) : 0.0;
	top = spec->max_speed * (under.water ? 0.25 : under.speed);
	if (spec->hover)
	{
		grip = st->on_ground ? 0.8 : 0.0;
		top = spec->max_speed;
	}
	if (boat_on_land)
	{
		grip = st->on_ground ? 0.3 : 0.0;
		top = 1.0;
	}
	drive(spec, st, in, grip, top, dt);
	/* steering bites once moving, less on slippery ground */
	if (fabs(st->speed) > 0.05)
	{
		gdouble to = st->yaw - steer * spec->turn * CLAMP(fabs(st->speed) / 3.0, 0.0, 1.0) * ((st->speed < 0.0) ? -1.0 : 1.0) *
		             (0.4 + 0.6 * grip) * dt;

		gint end;

		/* a long one's tail swings out: not into a wall.  An end that is in
		 * something already (it was parked there before 0.97, or fell there)
		 * turns freely, or it might never come out; the other still may not
		 * go into anything */
		for (end = -1; end <= 1 && steer != 0.0 && spec->half_length > spec->half_width; end += 2)
			if (end_in(spec, probe, data, st->pos, st->yaw, end) == 0 && end_in(spec, probe, data, st->pos, to, end) > 0)
				to = st->yaw;
		st->yaw = to;
	}
	yaw = st->yaw * G_PI / 180.0;
	dx = -sin(yaw) * st->speed * dt;
	dz = -cos(yaw) * st->speed * dt;
	moved = fabs(move_axis(spec, st, probe, data, 0, dx, spec->climb > 0)) + 0.0;
	moved += fabs(move_axis(spec, st, probe, data, 2, dz, spec->climb > 0));
	/* a wall stopped it */
	if (moved < (fabs(dx) + fabs(dz)) * 0.5 && fabs(before) > 0.5)
	{
		if (fabs(before) > CRASH_WALL)
			st->crash = MAX(st->crash, fabs(before));
		st->speed = -before * 0.15;
	}
	vertical(spec, st, probe, data, dt);
	if (spec->tank > 0)
		st->fuel = MAX(0.0, st->fuel - spec->burn * moved);
}

static void
step_water(
	const CraftVehicleSpec  *spec,
	CraftVehicleState       *st,
	const CraftVehicleInput *in,
	CraftVehicleProbe        probe,
	gpointer                 data,
	gdouble                  dt
){
	CraftVehicleCell here;
	CraftVehicleCell below;
	gint x = (gint)floor(st->pos[0]);
	gint z = (gint)floor(st->pos[2]);
	gint y = (gint)floor(st->pos[1] + 0.3);
	gdouble waterline;
	gdouble yaw;

	cell(probe, data, x, y, z, &here);
	cell(probe, data, x, y - 1, z, &below);
	if (!here.water && !below.water)
	{
		step_land(spec, st, in, probe, data, dt, TRUE);
		return;
	}
	/* afloat: it rides at its waterline, a quarter under the surface */
	waterline = here.water ? y + here.surface : (y - 1) + below.surface;
	st->vy += ((waterline - 0.25) - st->pos[1]) * 10.0 * dt;
	st->vy *= MAX(0.0, 1.0 - 4.0 * dt);
	drive(spec, st, in, 1.0, spec->max_speed, dt);
	if (fabs(st->speed) > 0.05)
		st->yaw -= CLAMP(isfinite(in->steer) ? in->steer : 0.0, -1.0, 1.0) * spec->turn *
		           CLAMP(fabs(st->speed) / 2.0, 0.3, 1.0) * dt;
	yaw = st->yaw * G_PI / 180.0;
	{
		gdouble before = st->speed;
		gdouble dx = -sin(yaw) * st->speed * dt;
		gdouble dz = -cos(yaw) * st->speed * dt;
		gdouble moved = fabs(move_axis(spec, st, probe, data, 0, dx, FALSE)) +
		                fabs(move_axis(spec, st, probe, data, 2, dz, FALSE));

		if (moved < (fabs(dx) + fabs(dz)) * 0.5 && fabs(before) > 0.5)
			st->speed = -before * 0.1;
	}
	{
		gdouble p[3];

		memcpy(p, st->pos, sizeof(p));
		p[1] += st->vy * dt;
		if (!hits(spec, probe, data, p))
			st->pos[1] = p[1];
		else
			st->vy = 0.0;
	}
	st->on_ground = FALSE;
}

/* rail_at: a rail block carrying a cart whose base is at height @y */
static gboolean
rail_at(
	CraftVehicleProbe  probe,
	gpointer           data,
	gint               x,
	gint               y,
	gint               z,
	gboolean          *powered
){
	CraftVehicleCell c;

	cell(probe, data, x, y - 1, z, &c);
	if (powered != NULL)
		*powered = c.rail && c.powered;
	return c.rail;
}

static void
step_rail(
	const CraftVehicleSpec  *spec,
	CraftVehicleState       *st,
	const CraftVehicleInput *in,
	CraftVehicleProbe        probe,
	gpointer                 data,
	gdouble                  dt
){
	gint bx = (gint)floor(st->pos[0]);
	gint by = (gint)floor(st->pos[1] + 0.05);
	gint bz = (gint)floor(st->pos[2]);
	gboolean powered = FALSE;
	gint heading;
	gint fx;
	gint fz;
	gdouble along;
	gdouble v;
	gdouble d;

	if (!st->on_ground || !rail_at(probe, data, bx, by, bz, &powered))
	{
		step_land(spec, st, in, probe, data, dt, TRUE);
		return;
	}

	/* 1. on the rail's axis: the heading snapped to a quarter turn, centred across */
	heading = ((gint)lrint(st->yaw / 90.0) % 4 + 4) % 4;   /* 0 north (-z), 1 west (-x), 2 south, 3 east */
	st->yaw = heading * 90.0;
	fx = (heading == 1) ? -1 : (heading == 3) ? 1 : 0;
	fz = (heading == 0) ? -1 : (heading == 2) ? 1 : 0;
	if (fx != 0)
		st->pos[2] = bz + 0.5;
	else
		st->pos[0] = bx + 0.5;

	/* 2. speed: power pushes, a rider can shove, friction slows */
	v = st->speed;
	if (powered && v >= 0.0)
		v += RAIL_POWER * dt;
	if (isfinite(in->throttle) && in->throttle != 0.0)
		v += CLAMP(in->throttle, -1.0, 1.0) * RAIL_PUSH * dt;
	if (in->brake)
		v = (fabs(v) <= spec->brake * dt) ? 0.0 : v - copysign(spec->brake * dt, v);
	v = (fabs(v) <= RAIL_FRICTION * dt) ? 0.0 : v - copysign(RAIL_FRICTION * dt, v);
	st->speed = CLAMP(v, -spec->max_speed, spec->max_speed);

	/* 3. where the line goes past this cell's centre: on, up, down, turn or end */
	d = st->speed * dt;
	along = (fx != 0) ? (st->pos[0] - (bx + 0.5)) * fx : (st->pos[2] - (bz + 0.5)) * fz;
	if (d != 0.0)
	{
		gint dir = (d > 0.0) ? 1 : -1;
		gint nx = bx + fx * dir;
		gint nz = bz + fz * dir;
		gboolean ahead = rail_at(probe, data, nx, by, nz, NULL) || rail_at(probe, data, nx, by + 1, nz, NULL) ||
		                 rail_at(probe, data, nx, by - 1, nz, NULL);

		if (!ahead && along * dir < 0.0 && along * dir + fabs(d) >= 0.0)
		{
			/* reaching the centre with no rail ahead: turn, or stop there */
			gint lx = fz;
			gint lz = -fx;
			gboolean left = rail_at(probe, data, bx + lx, by, bz + lz, NULL);
			gboolean right = rail_at(probe, data, bx - lx, by, bz - lz, NULL);

			st->pos[0] = bx + 0.5;
			st->pos[2] = bz + 0.5;
			if (left != right)
			{
				/* the cart keeps its speed round the bend, facing the way it goes */
				gint turn = left ? 1 : 3;

				if (dir < 0)
					turn = (turn + 2) % 4;
				st->yaw = ((heading + turn) % 4) * 90.0;
				st->speed = fabs(st->speed);
			}
			else
				st->speed = 0.0;
			d = 0.0;
		}
	}
	if (d != 0.0)
	{
		gdouble yaw = st->yaw * G_PI / 180.0;
		gdouble before = st->speed;
		gdouble moved = fabs(move_axis(spec, st, probe, data, 0, -sin(yaw) * d, TRUE)) +
		                fabs(move_axis(spec, st, probe, data, 2, -cos(yaw) * d, TRUE));

		if (moved < fabs(d) * 0.5)
		{
			if (fabs(before) > CRASH_WALL)
				st->crash = MAX(st->crash, fabs(before));
			st->speed = 0.0;
		}
	}
	vertical(spec, st, probe, data, dt);
}

/* ── towing (0.33) ───────────────────────────────────────────────────── */

/* the most a trailer may swing off its tug's heading, degrees (past it,
 * it is dragged round: no jack-knifing through the tug) */
#define MAX_SWING (75.0)

/* step_air (0.63): an airship. The throttle drives it on and back with no
 * grip to lose; it turns even hovering; it climbs and sinks at the driver's
 * lift while it has fuel (buoyant: no fall), and sinks slowly without; it
 * lands on what is under it, and hitting something fast is a crash */
static void
step_air(
	const CraftVehicleSpec  *spec,
	CraftVehicleState       *st,
	const CraftVehicleInput *in,
	CraftVehicleProbe        probe,
	gpointer                 data,
	gdouble                  dt
){
	gboolean powered = (spec->tank == 0 || st->fuel > 0.0);
	gdouble lift = (powered && isfinite(in->lift)) ? CLAMP(in->lift, -1.0, 1.0) : 0.0;
	gdouble steer = isfinite(in->steer) ? CLAMP(in->steer, -1.0, 1.0) : 0.0;
	gdouble before = st->speed;
	gdouble yaw;
	gdouble dx;
	gdouble dz;
	gdouble moved;
	gdouble p[3];

	drive(spec, st, in, powered ? 1.0 : 0.0, spec->max_speed, dt);
	st->yaw -= steer * spec->turn * (0.5 + 0.5 * CLAMP(fabs(st->speed) / 3.0, 0.0, 1.0)) * dt;
	yaw = st->yaw * G_PI / 180.0;
	dx = -sin(yaw) * st->speed * dt;
	dz = -cos(yaw) * st->speed * dt;
	moved = fabs(move_axis(spec, st, probe, data, 0, dx, FALSE));
	moved += fabs(move_axis(spec, st, probe, data, 2, dz, FALSE));
	if (moved < (fabs(dx) + fabs(dz)) * 0.5 && fabs(before) > 0.5)
	{
		if (fabs(before) > CRASH_WALL)
			st->crash = MAX(st->crash, fabs(before));
		st->speed = -before * 0.15;
	}
	/* up and down: towards the driver's lift, or a slow sink unpowered */
	if (powered)
		st->vy += (lift * spec->lift - st->vy) * MIN(1.0, 2.5 * dt);
	else
		st->vy = MAX(st->vy - GRAVITY * 0.1 * dt, -3.0);
	memcpy(p, st->pos, sizeof(p));
	p[1] += st->vy * dt;
	if (!hits(spec, probe, data, p))
	{
		st->pos[1] = p[1];
		st->on_ground = FALSE;
	}
	else
	{
		if (st->vy < 0.0)
		{
			st->pos[1] = floor(p[1] + EPS) + 1.0;
			if (hits(spec, probe, data, st->pos))
				st->pos[1] = p[1] - st->vy * dt;
			if (-st->vy > CRASH_FALL)
				st->crash = MAX(st->crash, -st->vy);
			st->on_ground = TRUE;
		}
		st->vy = 0.0;
	}
	if (spec->tank > 0)
		st->fuel = MAX(0.0, st->fuel - spec->burn * moved);
}

/**
 * craft_vehicle_hitch_point:
 * @spec: a vehicle that tows (its @tow > 0)
 * @state: where it is
 * @out: (out caller-allocates) (array fixed-size=3): its tow hitch
 *
 * The hitch behind it: @tow blocks back from its middle, at its base.
 */
void
craft_vehicle_hitch_point(
	const CraftVehicleSpec  *spec,
	const CraftVehicleState *state,
	gdouble                 *out
){
	gdouble yaw = state->yaw * G_PI / 180.0;

	/* forward is (-sin, -cos): behind is the other way */
	out[0] = state->pos[0] + sin(yaw) * spec->tow;
	out[1] = state->pos[1];
	out[2] = state->pos[2] + cos(yaw) * spec->tow;
}

/**
 * craft_vehicle_coupler_point:
 * @spec: a trailer
 * @state: where it is
 * @out: (out caller-allocates) (array fixed-size=3): its coupler
 *
 * The coupler at the end of its tongue: @tongue blocks forward of its
 * middle, at its base.
 */
void
craft_vehicle_coupler_point(
	const CraftVehicleSpec  *spec,
	const CraftVehicleState *state,
	gdouble                 *out
){
	gdouble yaw = state->yaw * G_PI / 180.0;

	out[0] = state->pos[0] - sin(yaw) * spec->tongue;
	out[1] = state->pos[1];
	out[2] = state->pos[2] - cos(yaw) * spec->tongue;
}

/*
 * settle_y:
 * The height a trailer rests at, looking down from a little above its
 * tug's base: on the first solid cell with room above it, within two
 * blocks up or four down; otherwise its tug's height.
 */
static gdouble
settle_y(
	const CraftVehicleSpec *spec,
	CraftVehicleProbe       probe,
	gpointer                data,
	const gdouble          *p,
	gdouble                 tug_y
){
	gint top = (gint)floor(tug_y + EPS) + 2;
	gint y;

	for (y = top; y >= top - 6; y--)
	{
		CraftVehicleCell c;
		gdouble q[3];

		cell(probe, data, (gint)floor(p[0]), y - 1, (gint)floor(p[2]), &c);
		if (!c.solid && !c.rail)
			continue;
		q[0] = p[0];
		q[1] = (gdouble)y;
		q[2] = p[2];
		if (!hits(spec, probe, data, q))
			return (gdouble)y;
	}
	return tug_y;
}

/**
 * craft_vehicle_tow:
 * @tug_spec: the vehicle towing (its @tow > 0)
 * @tug: where it is now
 * @trailer_spec: the trailer
 * @trailer: (inout): where the trailer was; where it is pulled to
 * @probe: what the world holds
 * @data: for @probe
 *
 * One step of a trailer following its tug.  The trailer's axle is pulled
 * along the line from where it was to the tug's hitch, and stays @tongue
 * blocks from it (the coupler sits on the hitch), so it tracks inside on
 * bends and backs the way real trailers do.  It swings at most MAX_SWING
 * degrees off the tug's heading, and rests on the ground under it.
 * Pure: the driver's client and the server compute the same thing.
 */
void
craft_vehicle_tow(
	const CraftVehicleSpec  *tug_spec,
	const CraftVehicleState *tug,
	const CraftVehicleSpec  *trailer_spec,
	CraftVehicleState       *trailer,
	CraftVehicleProbe        probe,
	gpointer                 data
){
	gdouble hitch[3];
	gdouble dx;
	gdouble dz;
	gdouble len;
	gdouble yaw;
	gdouble swing;

	g_return_if_fail(tug_spec != NULL && tug != NULL && trailer_spec != NULL && trailer != NULL && probe != NULL);

	craft_vehicle_hitch_point(tug_spec, tug, hitch);

	/* 1. the heading: from the trailer's axle toward the hitch */
	dx = hitch[0] - trailer->pos[0];
	dz = hitch[2] - trailer->pos[2];
	len = sqrt(dx * dx + dz * dz);
	if (len < 1e-6 || !isfinite(len))
		yaw = tug->yaw;
	else
		yaw = atan2(-dx, -dz) * 180.0 / G_PI;   /* forward (-sin, -cos) points at the hitch */

	/* 2. no jack-knife: within MAX_SWING of the tug's heading */
	swing = fmod(yaw - tug->yaw + 540.0, 360.0) - 180.0;
	swing = CLAMP(swing, -MAX_SWING, MAX_SWING);
	yaw = tug->yaw + swing;

	/* 3. the axle: a tongue's length behind the hitch along that heading */
	trailer->yaw = fmod(yaw + 360.0, 360.0);
	trailer->pos[0] = hitch[0] + sin(yaw * G_PI / 180.0) * trailer_spec->tongue;
	trailer->pos[2] = hitch[2] + cos(yaw * G_PI / 180.0) * trailer_spec->tongue;

	/* 4. on the ground under it, rolling at its tug's speed */
	trailer->pos[1] = settle_y(trailer_spec, probe, data, trailer->pos, tug->pos[1]);
	trailer->speed = tug->speed;
	trailer->vy = 0.0;
	trailer->on_ground = TRUE;
	trailer->crash = 0.0;
}

/* whether a chunk that is not here is what stops it at @p */
static gboolean
unknown_at(
	const CraftVehicleSpec *spec,
	CraftVehicleProbe       probe,
	gpointer                data,
	const gdouble          *p
){
	guint i;

	for (i = 0; i < 8; i++)
	{
		CraftVehicleCell c;

		cell(probe, data, (gint)floor(p[0] + ((i & 1u) ? spec->half_width - EPS : EPS - spec->half_width)),
		     (gint)floor((i & 2u) ? p[1] + spec->height - EPS : p[1] + EPS),
		     (gint)floor(p[2] + ((i & 4u) ? spec->half_width - EPS : EPS - spec->half_width)), &c);
		if (c.unknown)
			return TRUE;
	}
	return FALSE;
}

/* one step of a lander (0.79): it falls as things fall where it is; the
 * engine pushes up by the lift, tilting it pushes it along; nothing slows it
 * down but its engine.  Fuel burns by the second of thrust */
static void
step_lander(
	const CraftVehicleSpec  *spec,
	CraftVehicleState       *st,
	const CraftVehicleInput *in,
	CraftVehicleProbe        probe,
	gpointer                 data,
	gdouble                  dt
){
	gboolean powered = (spec->tank == 0 || st->fuel > 0.0);
	gdouble g = GRAVITY * craft_dimension_gravity(craft_dimension_at(st->pos[0], st->pos[2]));
	gdouble lift = (powered && isfinite(in->lift)) ? CLAMP(in->lift, 0.0, 1.0) : 0.0;
	gdouble tilt = (powered && isfinite(in->throttle)) ? CLAMP(in->throttle, -1.0, 1.0) : 0.0;
	gdouble steer = isfinite(in->steer) ? CLAMP(in->steer, -1.0, 1.0) : 0.0;
	gdouble was = st->speed;
	gdouble yaw;
	guint k;
	gdouble p[3];

	if (st->on_ground && lift <= 0.0)
	{
		/* its feet hold */
		tilt = 0.0;
		steer = 0.0;
		st->speed = (st->speed > 0.0) ? MAX(0.0, st->speed - 12.0 * dt) : MIN(0.0, st->speed + 12.0 * dt);
	}
	st->yaw -= steer * spec->turn * dt;
	st->speed = CLAMP(st->speed + tilt * spec->accel * dt, -spec->max_speed, spec->max_speed);
	yaw = st->yaw * G_PI / 180.0;
	for (k = 0; k < 2; k++)
	{
		gdouble d = ((k == 0) ? -sin(yaw) : -cos(yaw)) * st->speed * dt;

		memcpy(p, st->pos, sizeof(p));
		p[k * 2] += d;
		if (!hits(spec, probe, data, p))
			st->pos[k * 2] = p[k * 2];
		else if (!unknown_at(spec, probe, data, p))
		{
			/* into a hillside: it hurts by the part of the speed that went in */
			gdouble into = fabs(d / dt);

			if (into > LANDER_SOFT)
				st->crash = MAX(st->crash, into);
			st->speed = was * 0.2;
		}
	}
	st->vy = CLAMP(st->vy + (lift * spec->lift - g) * dt, -TERMINAL, spec->lift);
	memcpy(p, st->pos, sizeof(p));
	p[1] += st->vy * dt;
	if (!hits(spec, probe, data, p))
	{
		st->pos[1] = p[1];
		st->on_ground = FALSE;
	}
	else if (unknown_at(spec, probe, data, p))
		st->on_ground = FALSE;     /* the ground is still on its way: hang there, keep the speed */
	else
	{
		if (st->vy < 0.0)
		{
			gdouble top = floor(p[1] + EPS) + 1.0;

			p[1] = top;
			if (!hits(spec, probe, data, p) && top <= st->pos[1] + EPS)
				st->pos[1] = top;
			if (-st->vy > LANDER_SOFT)
				st->crash = MAX(st->crash, -st->vy);
			st->on_ground = TRUE;
		}
		st->vy = 0.0;
	}
	if (spec->tank > 0)
		st->fuel = MAX(0.0, st->fuel - spec->burn * (lift + 0.2 * fabs(tilt)) * dt);
}

/**
 * craft_vehicle_lander_guide:
 * @spec: a lander
 * @state: where it is and how it moves
 * @probe: (scope call): what is at a block
 * @data: (closure): for @probe
 * @out: (out caller-allocates): what to do now
 *
 * The lander's own guidance (0.79): down at a speed that falls with the
 * height left, standing still over the ground.  A lander nobody flies uses
 * it, so a pilot who leaves the game does not fall out of the sky.
 */
void
craft_vehicle_lander_guide(
	const CraftVehicleSpec  *spec,
	const CraftVehicleState *state,
	CraftVehicleProbe        probe,
	gpointer                 data,
	CraftVehicleInput       *out
){
	gdouble g = GRAVITY * craft_dimension_gravity(craft_dimension_at(state->pos[0], state->pos[2]));
	gint height = LANDER_LOOK;
	gdouble want;
	guint k;

	memset(out, 0, sizeof(*out));
	if (state->on_ground)
		return;
	/* the highest ground under its middle and its corners */
	for (k = 0; k < 5; k++)
	{
		gint x = (gint)floor(state->pos[0] + ((k == 1 || k == 2) ? spec->half_width : (k > 2) ? -spec->half_width : 0.0));
		gint z = (gint)floor(state->pos[2] + ((k == 1 || k == 3) ? spec->half_width : (k > 0) ? -spec->half_width : 0.0));
		gint d;

		for (d = 1; d < height; d++)
		{
			CraftVehicleCell c;

			cell(probe, data, x, (gint)floor(state->pos[1] + EPS) - d, z, &c);
			if (c.unknown)
				break;
			if (c.solid)
			{
				height = d;
				break;
			}
		}
	}
	want = -CLAMP(((gdouble)height - 1.0 + state->pos[1] - floor(state->pos[1])) * 0.4, 1.2, 16.0);
	out->lift = CLAMP(((want - state->vy) * 3.0 + g) / spec->lift, 0.0, 1.0);
	out->throttle = CLAMP(-state->speed / spec->accel, -1.0, 1.0);
}

/**
 * craft_vehicle_lander_too_fast:
 * @spec: a lander
 * @state: where it is and how it moves
 * @height: blocks to the ground
 *
 * Whether its pilot has to fire now (0.97): what the engine needs to stop it
 * here, a third as much again, and the time one takes to press a key.  The
 * warning came a third of a second before it was too late.
 *
 * Returns: whether it sinks faster than is good for it at this height
 */
gboolean
craft_vehicle_lander_too_fast(
	const CraftVehicleSpec  *spec,
	const CraftVehicleState *state,
	gdouble                  height
){
	gdouble g = GRAVITY * craft_dimension_gravity(craft_dimension_at(state->pos[0], state->pos[2]));
	gdouble down = -state->vy;
	gdouble net = MAX(0.5, spec->lift - g);

	return down > LANDER_SOFT * 0.75 && height < down * down / (2.0 * net) * 1.35 + down * 0.6;
}

/**
 * craft_vehicle_lander_impact:
 * @speed: how fast it touched down, blocks a second
 *
 * Returns: how much of that its legs did not take (0: a soft landing)
 */
gdouble
craft_vehicle_lander_impact(
	gdouble speed
){
	return (isfinite(speed) && speed > LANDER_SOFT) ? speed - LANDER_SOFT : 0.0;
}

/**
 * craft_vehicle_step:
 * @spec: the vehicle
 * @state: (inout): where it is and how it moves
 * @input: what the driver does (all zero: nobody drives)
 * @probe: (scope call): what is at a block
 * @data: (closure): for @probe
 * @dt: seconds (longer steps are split into steps of at most 1/20 s;
 *   at most a second is simulated)
 *
 * One step of a vehicle's physics (see the top of this file).  The
 * state's crash is the largest impact of this call (0: none).
 */
void
craft_vehicle_step(
	const CraftVehicleSpec  *spec,
	CraftVehicleState       *state,
	const CraftVehicleInput *input,
	CraftVehicleProbe        probe,
	gpointer                 data,
	gdouble                  dt
){
	g_return_if_fail(spec != NULL && state != NULL && input != NULL && probe != NULL);

	state->crash = 0.0;
	if (!isfinite(dt) || dt <= 0.0)
		return;
	/* Fix: CWE-1284 / CWE-190 — a position that is not a number or absurdly far
	 * (hostile network input, a hand-edited file) would be cast to gint in the
	 * probes (undefined behaviour) and spread NaN into the fuel: such a vehicle
	 * does not move */
	if (!isfinite(state->pos[0]) || !isfinite(state->pos[1]) || !isfinite(state->pos[2]) ||
	    fabs(state->pos[0]) > 1.0e9 || fabs(state->pos[1]) > 1.0e9 || fabs(state->pos[2]) > 1.0e9)
		return;
	if (!isfinite(state->fuel))
		state->fuel = 0.0;
	dt = MIN(dt, 1.0);
	if (!isfinite(state->speed))
		state->speed = 0.0;
	if (!isfinite(state->vy))
		state->vy = 0.0;
	if (!isfinite(state->yaw))
		state->yaw = 0.0;
	state->yaw = fmod(state->yaw, 360.0);
	while (dt > 0.0)
	{
		gdouble h = MIN(dt, MAX_STEP);

		switch (spec->mode)
		{
		case CRAFT_VEHICLE_WATER:
			step_water(spec, state, input, probe, data, h);
			break;
		case CRAFT_VEHICLE_RAIL:
			step_rail(spec, state, input, probe, data, h);
			break;
		case CRAFT_VEHICLE_AIR:
			step_air(spec, state, input, probe, data, h);
			break;
		case CRAFT_VEHICLE_LANDER:
			step_lander(spec, state, input, probe, data, h);
			break;
		default:
			step_land(spec, state, input, probe, data, h, FALSE);
			break;
		}
		dt -= h;
	}
}
