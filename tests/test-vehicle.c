/* test-vehicle.c - vehicles: the specs and the shared physics
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * craft_vehicle_step() runs here against a small made-up world (a probe
 * over a hash of cells): a motorcycle reaching its top speed, faster on
 * asphalt and hardly moving on ice; an empty tank cutting the throttle and
 * fuel burning by the distance; braking; steering right; driving up a
 * one-block step and crashing into a two-block wall; falling and landing
 * hard; a boat floating at its waterline, rowed along and crawling on
 * land; a minecart pushed along a rail line by powered rail, round a bend
 * and stopping at the line's end; bad input; and the table's loading.
 */

#include <librecraft.h>

#include <glib/gstdio.h>
#include <math.h>
#include <string.h>

typedef struct
{
	GHashTable *cells;   /* "x,y,z" → CraftVehicleCell (g_memdup2) */
	gboolean    floor;   /* everything below y 0 is solid ground of @grip */
	gdouble     grip;
	gdouble     speed;
} Map;

static void
map_init(
	Map     *m,
	gdouble  grip,
	gdouble  speed
){
	m->cells = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	m->floor = TRUE;
	m->grip = grip;
	m->speed = speed;
}

static void
map_set(
	Map                    *m,
	gint                    x,
	gint                    y,
	gint                    z,
	const CraftVehicleCell *c
){
	g_hash_table_replace(m->cells, g_strdup_printf("%d,%d,%d", x, y, z), g_memdup2(c, sizeof(*c)));
}

static void
solid(
	Map  *m,
	gint  x,
	gint  y,
	gint  z
){
	CraftVehicleCell c = { TRUE, FALSE, FALSE, FALSE, 0.8, 1.0, 1.0, FALSE };

	map_set(m, x, y, z, &c);
}

static void
probe(
	gint              x,
	gint              y,
	gint              z,
	CraftVehicleCell *out,
	gpointer          data
){
	Map *m = data;
	g_autofree gchar *key = g_strdup_printf("%d,%d,%d", x, y, z);
	CraftVehicleCell *c = g_hash_table_lookup(m->cells, key);

	if (c != NULL)
		*out = *c;
	else if (m->floor && y < 0)
	{
		out->solid = TRUE;
		out->grip = m->grip;
		out->speed = m->speed;
	}
}

static CraftVehicleTable *
table(void)
{
	g_autoptr(GError) error = NULL;
	CraftVehicleTable *t = craft_vehicle_table_load(NULL, &error);

	g_assert_no_error(error);
	g_assert_nonnull(t);
	return t;
}

static void
run(
	const CraftVehicleSpec  *spec,
	CraftVehicleState       *st,
	const CraftVehicleInput *in,
	Map                     *m,
	gdouble                  seconds
){
	gdouble t;

	for (t = 0.0; t < seconds - 1e-9; t += 0.05)
		craft_vehicle_step(spec, st, in, probe, m, 0.05);
}

/* test_table:
 * data/vehicles.yaml: seven kinds with their fuels and modes; trailers
 * (0.33) with no seats, tugs with a hitch. */
static void
test_table(
	void
){
	g_autoptr(CraftVehicleTable) t = table();
	const CraftVehicleSpec *s;

	/* (0.63) a sailing boat, a barge and the airship; (0.74) the rooms of six livable train cars */
	/* (0.79) the lander */
	g_assert_cmpuint(craft_vehicle_table_get_count(t), ==, 24);
	g_assert_cmpint(craft_vehicle_table_lookup(t, "airship")->mode, ==, CRAFT_VEHICLE_AIR);
	g_assert_true(craft_vehicle_table_lookup(t, "airship")->model_over);
	s = craft_vehicle_table_lookup(t, "travel_trailer");
	g_assert_nonnull(s);
	g_assert_true(s->trailer);
	g_assert_cmpstr(s->grid, ==, "travel_trailer");
	g_assert_cmpfloat(s->generator, >, 0.0);
	s = craft_vehicle_table_lookup(t, "motorhome");
	g_assert_nonnull(s);
	g_assert_false(s->trailer);
	g_assert_cmpfloat(s->seat_forward, ==, 3.5);
	g_assert_cmpfloat(craft_vehicle_table_lookup(t, "motorcycle")->idle_burn, >, 0.0);
	s = craft_vehicle_table_lookup(t, "light_tower");
	g_assert_nonnull(s);
	g_assert_true(s->trailer);
	g_assert_cmpuint(s->seats, ==, 0);
	g_assert_cmpuint(s->floodlights, ==, 4);
	g_assert_cmpfloat(s->idle_burn, >, 0.0);
	g_assert_cmpfloat(s->tongue, >, 0.0);
	g_assert_cmpstr(s->fluid, ==, "diesel");
	g_assert_true(craft_vehicle_table_lookup(t, "utility_trailer")->trailer);
	g_assert_cmpuint(craft_vehicle_table_lookup(t, "utility_trailer")->cargo, ==, 27);
	g_assert_cmpfloat(craft_vehicle_table_lookup(t, "truck")->tow, >, 0.0);
	g_assert_cmpfloat(craft_vehicle_table_lookup(t, "atv")->tow, >, 0.0);
	g_assert_cmpfloat(craft_vehicle_table_lookup(t, "motorcycle")->tow, ==, 0.0);
	g_assert_false(craft_vehicle_table_lookup(t, "truck")->trailer);
	s = craft_vehicle_table_lookup(t, "motorcycle");
	g_assert_nonnull(s);
	g_assert_cmpstr(s->fuel, ==, "gasoline_canister");
	g_assert_cmpstr(s->fluid, ==, "gasoline");
	g_assert_cmpuint(s->tank, ==, 6000);
	g_assert_cmpint(s->mode, ==, CRAFT_VEHICLE_LAND);
	g_assert_cmpstr(craft_vehicle_table_lookup(t, "truck")->fluid, ==, "diesel");
	g_assert_cmpuint(craft_vehicle_table_lookup(t, "truck")->seats, ==, 2);
	g_assert_cmpuint(craft_vehicle_table_lookup(t, "truck")->cargo, ==, 27);
	g_assert_cmpint(craft_vehicle_table_lookup(t, "boat")->mode, ==, CRAFT_VEHICLE_WATER);
	g_assert_null(craft_vehicle_table_lookup(t, "boat")->fuel);
	g_assert_cmpuint(craft_vehicle_table_lookup(t, "boat")->tank, ==, 0);
	g_assert_cmpint(craft_vehicle_table_lookup(t, "minecart")->mode, ==, CRAFT_VEHICLE_RAIL);
	g_assert_null(craft_vehicle_table_lookup(t, "hovercraft"));
	g_assert_null(craft_vehicle_table_lookup(t, NULL));
	g_assert_nonnull(craft_vehicle_table_get(t, 14));
	g_assert_null(craft_vehicle_table_get(t, 24));
	g_assert_cmpfloat(craft_vehicle_top_speed(s), ==, s->max_speed * 1.25);
}

/* test_accelerate:
 * Flat out on grass a motorcycle reaches its top speed heading north;
 * on asphalt a quarter faster; on ice it hardly gets going. */
static void
test_accelerate(
	void
){
	g_autoptr(CraftVehicleTable) t = table();
	const CraftVehicleSpec *s = craft_vehicle_table_lookup(t, "motorcycle");
	CraftVehicleInput go = { 1.0, 0.0, FALSE, 0.0 };
	CraftVehicleState st;
	Map grass;
	Map asphalt;
	Map ice;

	map_init(&grass, 0.8, 1.0);
	map_init(&asphalt, 1.0, 1.25);
	map_init(&ice, 0.15, 1.0);
	memset(&st, 0, sizeof(st));
	st.fuel = s->tank;
	st.on_ground = TRUE;
	run(s, &st, &go, &grass, 10.0);
	g_assert_cmpfloat(fabs(st.speed - s->max_speed), <, 0.5);
	g_assert_cmpfloat(st.pos[2], <, -100.0);          /* north is -z */
	g_assert_cmpfloat(fabs(st.pos[0]), <, 1e-6);
	g_assert_cmpfloat(fabs(st.pos[1]), <, 1e-6);

	memset(&st, 0, sizeof(st));
	st.fuel = s->tank;
	st.on_ground = TRUE;
	run(s, &st, &go, &asphalt, 12.0);
	g_assert_cmpfloat(st.speed, >, s->max_speed * 1.2);

	memset(&st, 0, sizeof(st));
	st.fuel = s->tank;
	st.on_ground = TRUE;
	run(s, &st, &go, &ice, 1.0);
	g_assert_cmpfloat(st.speed, <, 2.0);
	g_assert_cmpfloat(st.speed, >, 0.5);
	g_hash_table_unref(grass.cells);
	g_hash_table_unref(asphalt.cells);
	g_hash_table_unref(ice.cells);
}

/* test_fuel:
 * No fuel, no go; fuel burns by the distance driven. */
static void
test_fuel(
	void
){
	g_autoptr(CraftVehicleTable) t = table();
	const CraftVehicleSpec *s = craft_vehicle_table_lookup(t, "atv");
	CraftVehicleInput go = { 1.0, 0.0, FALSE, 0.0 };
	CraftVehicleState st;
	Map m;

	map_init(&m, 0.8, 1.0);
	memset(&st, 0, sizeof(st));
	st.on_ground = TRUE;
	run(s, &st, &go, &m, 2.0);
	g_assert_cmpfloat(st.speed, ==, 0.0);
	g_assert_cmpfloat(st.pos[2], ==, 0.0);

	st.fuel = 1000.0;
	run(s, &st, &go, &m, 3.0);
	g_assert_cmpfloat(st.pos[2], <, -5.0);
	g_assert_cmpfloat(fabs((1000.0 - st.fuel) - s->burn * -st.pos[2]), <, 0.01);
	g_hash_table_unref(m.cells);
}

/* test_long:
 * (0.97) a motorhome's nose stops at a house's wall, not its middle; its
 * tail does not swing into one; a hillside is still climbed. */
static void
test_long(
	void
){
	g_autoptr(CraftVehicleTable) t = table();
	const CraftVehicleSpec *s = craft_vehicle_table_lookup(t, "motorhome");
	CraftVehicleInput go = { 1.0, 0.0, FALSE, 0.0 };
	CraftVehicleInput back = { -1.0, 0.0, FALSE, 0.0 };
	CraftVehicleInput turn = { 1.0, 1.0, FALSE, 0.0 };
	CraftVehicleState st;
	Map m;
	gint x;
	gint y;
	gint z;

	g_assert_cmpfloat(s->half_length, ==, 6.0);
	/* 1. a wall five high at z -20: the nose, six ahead, touches it and no more */
	map_init(&m, 0.8, 1.0);
	for (x = -10; x <= 10; x++)
		for (y = 0; y < 5; y++)
			solid(&m, x, y, -20);
	memset(&st, 0, sizeof(st));
	st.fuel = s->tank;
	st.on_ground = TRUE;
	run(s, &st, &go, &m, 12.0);
	g_assert_cmpfloat(st.pos[2] - 6.0, >, -19.6);
	g_assert_cmpfloat(st.pos[2] - 6.0, <, -16.0);
	/* and it backs out again */
	run(s, &st, &back, &m, 3.0);
	g_assert_cmpfloat(st.pos[2], >, -11.0);
	g_hash_table_unref(m.cells);

	/* 2. a wall close along its side: it does not turn through it */
	map_init(&m, 0.8, 1.0);
	for (z = -60; z <= 20; z++)
		for (y = 0; y < 5; y++)
			solid(&m, 3, y, z);
	memset(&st, 0, sizeof(st));
	st.fuel = s->tank;
	st.on_ground = TRUE;
	st.speed = 5.0;
	run(s, &st, &turn, &m, 2.0);
	g_assert_cmpfloat(fabs(st.yaw), <, 12.0);
	g_hash_table_unref(m.cells);

	/* 2b. a single trunk, off to one side of its nose */
	map_init(&m, 0.8, 1.0);
	for (y = 0; y < 6; y++)
		solid(&m, 1, y, -20);
	memset(&st, 0, sizeof(st));
	st.fuel = s->tank;
	st.on_ground = TRUE;
	run(s, &st, &go, &m, 12.0);
	g_assert_cmpfloat(st.pos[2] - 6.0, >, -19.6);
	g_hash_table_unref(m.cells);

	/* 2c. walls in its nose and in its tail (parked there before it had
	 * either): it can still be worked out of them */
	map_init(&m, 0.8, 1.0);
	for (x = -10; x <= 0; x++)
		for (y = 0; y < 5; y++)
		{
			solid(&m, x, y, -5);
			solid(&m, -x, y, 5);
		}
	memset(&st, 0, sizeof(st));
	st.fuel = s->tank;
	st.on_ground = TRUE;
	{
		guint k;

		for (k = 0; k < 12; k++)
		{
			CraftVehicleInput fwd = { 1.0, 1.0, FALSE, 0.0 };
			CraftVehicleInput rev = { -1.0, -1.0, FALSE, 0.0 };

			run(s, &st, &fwd, &m, 1.0);
			run(s, &st, &rev, &m, 1.0);
		}
	}
	g_assert_cmpfloat(fabs(st.yaw), >, 20.0);
	g_hash_table_unref(m.cells);

	/* 2d. only its tail in something: its nose still stops at a wall beside it */
	map_init(&m, 0.8, 1.0);
	for (y = 0; y < 5; y++)
	{
		solid(&m, 0, y, 5);
		for (z = -30; z <= 0; z++)
			solid(&m, 4, y, z);
	}
	memset(&st, 0, sizeof(st));
	st.fuel = s->tank;
	st.on_ground = TRUE;
	st.speed = 4.0;
	run(s, &st, &turn, &m, 0.8);
	g_assert_cmpfloat(fabs(st.yaw), <, 25.0);
	g_hash_table_unref(m.cells);

	/* 3. a hill, a block up every three: climbed */
	map_init(&m, 0.8, 1.0);
	for (z = -60; z <= -8; z++)
		for (x = -6; x <= 6; x++)
			for (y = 0; y <= (-8 - z) / 3; y++)
				solid(&m, x, y, z);
	memset(&st, 0, sizeof(st));
	st.fuel = s->tank;
	st.on_ground = TRUE;
	run(s, &st, &go, &m, 5.0);
	g_assert_cmpfloat(st.pos[1], >, 3.0);
	g_hash_table_unref(m.cells);
}

/* test_brake_steer:
 * Braking from speed stops a truck within a sensible distance; steering
 * right turns it clockwise (the yaw falls). */
static void
test_brake_steer(
	void
){
	g_autoptr(CraftVehicleTable) t = table();
	const CraftVehicleSpec *s = craft_vehicle_table_lookup(t, "truck");
	CraftVehicleInput brake = { 0.0, 0.0, TRUE, 0.0 };
	CraftVehicleInput right = { 0.5, 1.0, FALSE, 0.0 };
	CraftVehicleState st;
	Map m;
	gdouble from;

	map_init(&m, 0.8, 1.0);
	memset(&st, 0, sizeof(st));
	st.fuel = s->tank;
	st.on_ground = TRUE;
	st.speed = 15.0;
	from = st.pos[2];
	run(s, &st, &brake, &m, 3.0);
	g_assert_cmpfloat(st.speed, ==, 0.0);
	/* v^2 / 2a at 8 b/s^2: about 14 blocks */
	g_assert_cmpfloat(from - st.pos[2], <, 20.0);

	st.speed = 8.0;
	run(s, &st, &right, &m, 1.0);
	g_assert_cmpfloat(st.yaw, <, -30.0);
	g_hash_table_unref(m.cells);
}

/* test_climb_crash:
 * A one-block step is driven up; a two-block wall stops it with a crash. */
static void
test_climb_crash(
	void
){
	g_autoptr(CraftVehicleTable) t = table();
	const CraftVehicleSpec *s = craft_vehicle_table_lookup(t, "motorcycle");
	CraftVehicleInput go = { 1.0, 0.0, FALSE, 0.0 };
	CraftVehicleState st;
	Map m;
	gint x;
	gint z;
	gdouble worst = 0.0;
	gdouble sec;

	map_init(&m, 0.8, 1.0);
	/* a step at z -5 up to a plateau, then a wall two high at z -30 */
	for (z = -60; z <= -5; z++)
		for (x = -2; x <= 2; x++)
			solid(&m, x, 0, z);
	for (x = -2; x <= 2; x++)
	{
		solid(&m, x, 1, -30);
		solid(&m, x, 2, -30);
	}
	memset(&st, 0, sizeof(st));
	st.pos[0] = 0.5;
	st.pos[2] = 0.5;
	st.fuel = s->tank;
	st.on_ground = TRUE;
	for (sec = 0.0; sec < 6.0; sec += 0.05)
	{
		craft_vehicle_step(s, &st, &go, probe, &m, 0.05);
		worst = MAX(worst, st.crash);
	}
	/* up the step, stopped at the wall */
	g_assert_cmpfloat(fabs(st.pos[1] - 1.0), <, 1e-6);
	g_assert_cmpfloat(st.pos[2], >, -29.0 - s->half_width - 0.5);
	g_assert_cmpfloat(st.pos[2], <, -20.0);
	g_assert_cmpfloat(worst, >, 6.0);
	g_hash_table_unref(m.cells);
}

/* test_fall:
 * Dropped from 20 blocks it lands on the ground hard. */
static void
test_fall(
	void
){
	g_autoptr(CraftVehicleTable) t = table();
	const CraftVehicleSpec *s = craft_vehicle_table_lookup(t, "atv");
	CraftVehicleInput none = { 0.0, 0.0, FALSE, 0.0 };
	CraftVehicleState st;
	Map m;
	gdouble worst = 0.0;
	gint i;

	map_init(&m, 0.8, 1.0);
	memset(&st, 0, sizeof(st));
	st.pos[1] = 20.0;
	for (i = 0; i < 60; i++)
	{
		craft_vehicle_step(s, &st, &none, probe, &m, 0.05);
		worst = MAX(worst, st.crash);
	}
	g_assert_true(st.on_ground);
	g_assert_cmpfloat(fabs(st.pos[1]), <, 1e-6);
	g_assert_cmpfloat(worst, >, 12.0);
	g_hash_table_unref(m.cells);
}

/* test_boat:
 * A boat on a pool floats at its waterline and is rowed along; on land it
 * crawls. */
static void
test_boat(
	void
){
	g_autoptr(CraftVehicleTable) t = table();
	const CraftVehicleSpec *s = craft_vehicle_table_lookup(t, "boat");
	CraftVehicleInput row = { 1.0, 0.0, FALSE, 0.0 };
	CraftVehicleInput none = { 0.0, 0.0, FALSE, 0.0 };
	CraftVehicleCell water = { FALSE, TRUE, FALSE, FALSE, 1.0, 1.0, 1.0, FALSE };
	CraftVehicleState st;
	Map m;
	gint x;
	gint y;
	gint z;

	map_init(&m, 0.8, 1.0);
	/* a pool three deep (its surface at y 0) from z 2 to -40 */
	for (z = -40; z <= 2; z++)
		for (x = -3; x <= 3; x++)
			for (y = -3; y <= -1; y++)
				map_set(&m, x, y, z, &water);
	memset(&st, 0, sizeof(st));
	st.pos[0] = 0.5;
	st.pos[1] = 0.5;
	st.pos[2] = 0.5;
	run(s, &st, &none, &m, 4.0);
	g_assert_cmpfloat(fabs(st.pos[1] - -0.25), <, 0.05);
	run(s, &st, &row, &m, 4.0);
	g_assert_cmpfloat(st.pos[2], <, -12.0);
	g_assert_cmpfloat(fabs(st.pos[1] - -0.25), <, 0.1);

	/* on land */
	memset(&st, 0, sizeof(st));
	st.pos[0] = 20.5;
	st.pos[2] = 0.5;
	st.on_ground = TRUE;
	run(s, &st, &row, &m, 4.0);
	g_assert_cmpfloat(st.speed, <=, 1.0 + 1e-9);
	g_assert_cmpfloat(st.pos[2], >, -4.5);
	g_hash_table_unref(m.cells);
}

/* test_minecart:
 * Rail north from z 0 to z -10, then west to x -10, the first and sixth blocks
 * powered: the cart sets off, follows the bend and stops at the end. */
static void
test_minecart(
	void
){
	g_autoptr(CraftVehicleTable) t = table();
	const CraftVehicleSpec *s = craft_vehicle_table_lookup(t, "minecart");
	CraftVehicleInput none = { 0.0, 0.0, FALSE, 0.0 };
	CraftVehicleCell rail = { TRUE, FALSE, TRUE, FALSE, 0.8, 1.0, 1.0, FALSE };
	CraftVehicleCell powered = { TRUE, FALSE, TRUE, TRUE, 0.8, 1.0, 1.0, FALSE };
	CraftVehicleState st;
	Map m;
	gint i;
	gboolean turned = FALSE;

	map_init(&m, 0.8, 1.0);
	for (i = 0; i >= -10; i--)
		map_set(&m, 0, -1, i, (i == 0 || i == -5) ? &powered : &rail);
	for (i = -1; i >= -10; i--)
		map_set(&m, i, -1, -10, &rail);
	memset(&st, 0, sizeof(st));
	st.pos[0] = 0.5;
	st.pos[2] = 0.5;
	st.on_ground = TRUE;
	for (i = 0; i < 400; i++)
	{
		craft_vehicle_step(s, &st, &none, probe, &m, 0.05);
		/* it rides the rails: never off the line */
		g_assert_true(fabs(st.pos[0] - 0.5) < 1e-6 || fabs(st.pos[2] - -9.5) < 1e-6);
		turned = turned || fabs(fmod(st.yaw + 360.0, 360.0) - 90.0) < 1e-6;
	}
	g_assert_true(turned);
	/* the end of the line: it stopped at the last rail's centre */
	g_assert_cmpfloat(st.speed, ==, 0.0);
	g_assert_cmpfloat(fabs(st.pos[0] - -9.5), <, 1e-6);
	g_assert_cmpfloat(fabs(st.pos[2] - -9.5), <, 1e-6);
	g_hash_table_unref(m.cells);
}

/* test_bad_input:
 * Not-a-number input, a zero or negative step change nothing; a huge
 * step is cut to a second. */
static void
test_bad_input(
	void
){
	g_autoptr(CraftVehicleTable) t = table();
	const CraftVehicleSpec *s = craft_vehicle_table_lookup(t, "motorcycle");
	CraftVehicleInput mad = { NAN, INFINITY, FALSE, NAN };
	CraftVehicleInput go = { 1.0, 0.0, FALSE, 0.0 };
	CraftVehicleState st;
	Map m;

	map_init(&m, 0.8, 1.0);
	memset(&st, 0, sizeof(st));
	st.fuel = s->tank;
	st.on_ground = TRUE;
	craft_vehicle_step(s, &st, &mad, probe, &m, 0.05);
	g_assert_cmpfloat(st.speed, ==, 0.0);
	craft_vehicle_step(s, &st, &go, probe, &m, 0.0);
	craft_vehicle_step(s, &st, &go, probe, &m, -1.0);
	craft_vehicle_step(s, &st, &go, probe, &m, NAN);
	g_assert_cmpfloat(st.speed, ==, 0.0);
	st.speed = NAN;
	st.yaw = INFINITY;
	craft_vehicle_step(s, &st, &go, probe, &m, 1e9);
	g_assert_true(isfinite(st.speed) && isfinite(st.yaw));
	/* a second at most: no more than a second's acceleration */
	g_assert_cmpfloat(st.speed, <=, s->accel * 0.8 + 1e-6);
	g_hash_table_unref(m.cells);
}

/* test_hostile_state:
 * Fix: CWE-1284 — a vehicle whose position is NaN, infinite or absurdly
 * far (hostile network input, a hand-edited file) does not move and
 * does not spread NaN into its fuel; a NaN fuel is an empty tank. */
static void
test_hostile_state(
	void
){
	g_autoptr(CraftVehicleTable) t = table();
	const CraftVehicleSpec *s = craft_vehicle_table_lookup(t, "motorcycle");
	CraftVehicleInput go = { 1.0, 0.0, FALSE, 0.0 };
	CraftVehicleState st;
	gdouble bad[4] = { NAN, INFINITY, 1.0e300, -1.0e12 };
	guint i;
	Map m;

	map_init(&m, 0.8, 1.0);
	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		memset(&st, 0, sizeof(st));
		st.fuel = s->tank;
		st.on_ground = TRUE;
		st.pos[i % 3] = bad[i];
		craft_vehicle_step(s, &st, &go, probe, &m, 0.05);
		g_assert_cmpfloat(st.speed, ==, 0.0);
		g_assert_cmpfloat(st.fuel, ==, (gdouble)s->tank);
	}
	memset(&st, 0, sizeof(st));
	st.fuel = NAN;
	st.on_ground = TRUE;
	craft_vehicle_step(s, &st, &go, probe, &m, 0.05);
	g_assert_true(isfinite(st.fuel));
	g_assert_cmpfloat(st.fuel, ==, 0.0);
	g_assert_cmpfloat(st.speed, ==, 0.0);   /* and no throttle without fuel */
	g_hash_table_unref(m.cells);
}

/* test_coast:
 * Fix: CWE-840 — what an empty tank may still roll is worked out from the
 * drag the physics has: a coast from top speed runs on for hundreds of
 * blocks on a motorcycle, more for a faster vehicle.  A flat out run, then
 * a cut engine, rolls no further than craft_vehicle_coast_distance(). */
static void
test_coast(
	void
){
	g_autoptr(CraftVehicleTable) t = table();
	const CraftVehicleSpec *s = craft_vehicle_table_lookup(t, "motorcycle");
	CraftVehicleInput none = { 0.0, 0.0, FALSE, 0.0 };
	CraftVehicleState st;
	gdouble d;
	gdouble from_z;
	gdouble t_s;
	Map m;

	g_assert_cmpfloat(craft_vehicle_coast_distance(s), >, 50.0);
	g_assert_cmpfloat(craft_vehicle_coast_distance(s), <, 1000.0);
	g_assert_cmpfloat(craft_vehicle_coast_distance(craft_vehicle_table_lookup(t, "truck")), >, 50.0);
	/* on asphalt at top speed, engine cut: the roll is no longer than allowed */
	map_init(&m, 1.0, 1.25);
	memset(&st, 0, sizeof(st));
	st.on_ground = TRUE;
	st.speed = craft_vehicle_top_speed(s);
	from_z = st.pos[2];
	for (t_s = 0.0; t_s < 300.0; t_s += 0.05)
		craft_vehicle_step(s, &st, &none, probe, &m, 0.05);
	d = fabs(st.pos[2] - from_z);
	g_assert_cmpfloat(d, <=, craft_vehicle_coast_distance(s));
	g_assert_cmpfloat(d, >, 10.0);
	g_hash_table_unref(m.cells);
}

/* test_hostile_table:
 * Fix: CWE-74 — a vehicle name that is not 1 to 32 of a-z, 0-9 and _ is
 * an error (it is written into saves and matched against item names);
 * so are twins and a name that is missing. */
static void
test_hostile_table(
	void
){
	const gchar *bad[] = {
		"vehicles:\n  - { name: \"evil\\nkind: x\" }\n",
		"vehicles:\n  - { name: \"a: b\" }\n",
		"vehicles:\n  - { name: Truck }\n",
		"vehicles:\n  - { name: \"\" }\n",
		"vehicles:\n  - { name: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa }\n",
		"vehicles:\n  - { label: nameless }\n",
		"vehicles:\n  - { name: dup }\n  - { name: dup }\n"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autofree gchar *dir = g_dir_make_tmp("craft-vehicle-XXXXXX", NULL);
		g_autofree gchar *path = g_build_filename(dir, "vehicles.yaml", NULL);
		g_autoptr(GError) error = NULL;
		CraftVehicleTable *t;

		g_assert_true(g_file_set_contents(path, bad[i], -1, NULL));
		t = craft_vehicle_table_load(dir, &error);
		g_assert_null(t);
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY);
		g_unlink(path);
		g_rmdir(dir);
	}
}

/* test_seat:
 * In a boat the driver sits over the middle, a passenger behind; in the
 * truck side by side, the driver on the left (0.97). */
static void
test_seat(
	void
){
	g_autoptr(CraftVehicleTable) t = table();
	const CraftVehicleSpec *boat = craft_vehicle_table_lookup(t, "boat");
	const CraftVehicleSpec *truck = craft_vehicle_table_lookup(t, "truck");
	CraftVehicleState st;
	gdouble p[3];

	memset(&st, 0, sizeof(st));
	st.pos[0] = 10.0;
	st.pos[1] = 64.0;
	st.pos[2] = 10.0;
	craft_vehicle_seat(boat, &st, 0, p);
	g_assert_cmpfloat(p[0], ==, 10.0);
	g_assert_cmpfloat(p[1], ==, 64.0 + boat->seat_height);
	craft_vehicle_seat(boat, &st, 1, p);
	/* facing north (-z), behind is +z */
	g_assert_cmpfloat(p[2], >, 10.5);

	/* west is left of north */
	craft_vehicle_seat(truck, &st, 0, p);
	g_assert_cmpfloat(p[0], <, 9.8);
	g_assert_cmpfloat(p[2], ==, 10.0);
	craft_vehicle_seat(truck, &st, 1, p);
	g_assert_cmpfloat(p[0], >, 10.2);
	g_assert_cmpfloat(p[2], ==, 10.0);
}

/* test_tow:
 * craft_vehicle_tow (0.33): the coupler sits on the tug's hitch; driving
 * straight pulls the trailer straight behind; a turn swings it round, never
 * more than 75 degrees off the tug's heading; it rests on the ground; a
 * step up under it lifts it onto the step. */
static void
test_tow(
	void
){
	g_autoptr(CraftVehicleTable) t = table();
	const CraftVehicleSpec *truck = craft_vehicle_table_lookup(t, "truck");
	const CraftVehicleSpec *tower = craft_vehicle_table_lookup(t, "light_tower");
	CraftVehicleState tug;
	CraftVehicleState tr;
	gdouble hitch[3];
	gdouble coupler[3];
	gdouble swing;
	Map m;
	gint i;

	map_init(&m, 0.8, 1.0);
	memset(&tug, 0, sizeof(tug));
	memset(&tr, 0, sizeof(tr));
	/* the tug heading north (-z) at the origin; the trailer somewhere behind */
	tr.pos[2] = 5.0;
	craft_vehicle_tow(truck, &tug, tower, &tr, probe, &m);
	craft_vehicle_hitch_point(truck, &tug, hitch);
	craft_vehicle_coupler_point(tower, &tr, coupler);
	g_assert_cmpfloat(fabs(hitch[2] - truck->tow), <, 1e-9);
	g_assert_cmpfloat(fabs(coupler[0] - hitch[0]), <, 1e-9);
	g_assert_cmpfloat(fabs(coupler[2] - hitch[2]), <, 1e-9);
	g_assert_cmpfloat(fabs(tr.pos[2] - (truck->tow + tower->tongue)), <, 1e-9);
	g_assert_cmpfloat(fabs(tr.yaw), <, 1e-9);
	g_assert_cmpfloat(tr.pos[1], ==, 0.0);   /* on the floor (solid below y 0) */

	/* straight on: pulled straight, a block per block */
	tug.pos[2] = -10.0;
	craft_vehicle_tow(truck, &tug, tower, &tr, probe, &m);
	g_assert_cmpfloat(fabs(tr.pos[2] - (-10.0 + truck->tow + tower->tongue)), <, 1e-9);
	g_assert_cmpfloat(fabs(tr.pos[0]), <, 1e-9);

	/* a hard turn: the tug spins to head west (90) in place; the trailer
	 * swings, but stays within 75 degrees of the tug */
	tug.yaw = 90.0;
	craft_vehicle_tow(truck, &tug, tower, &tr, probe, &m);
	swing = fmod(tr.yaw - tug.yaw + 540.0, 360.0) - 180.0;
	g_assert_cmpfloat(fabs(swing), <=, 75.0 + 1e-6);
	craft_vehicle_hitch_point(truck, &tug, hitch);
	craft_vehicle_coupler_point(tower, &tr, coupler);
	g_assert_cmpfloat(fabs(coupler[0] - hitch[0]), <, 1e-9);
	g_assert_cmpfloat(fabs(coupler[2] - hitch[2]), <, 1e-9);
	/* driving on west, it lines up behind */
	for (i = 0; i < 40; i++)
	{
		tug.pos[0] -= 0.5;
		craft_vehicle_tow(truck, &tug, tower, &tr, probe, &m);
	}
	g_assert_cmpfloat(fabs(tr.yaw - 90.0), <, 1.0);
	g_assert_cmpfloat(fabs(tr.pos[2] - tug.pos[2]), <, 0.1);

	/* a one-block step under the trailer: it rides up onto it */
	for (i = -3; i <= 3; i++)
	{
		gint x;

		for (x = (gint)floor(tr.pos[0]) - 3; x <= (gint)floor(tr.pos[0]) + 3; x++)
			solid(&m, x, 0, (gint)floor(tr.pos[2]) + i);
	}
	craft_vehicle_tow(truck, &tug, tower, &tr, probe, &m);
	g_assert_cmpfloat(tr.pos[1], ==, 1.0);
	g_hash_table_unref(m.cells);
}


/* test_airship (0.63): it climbs at its lift, holds its height with no
 * lift (hovering, never falling), sinks slowly with an empty tank, lands
 * on the ground and drives on in the air */
static void
test_airship(
	void
){
	g_autoptr(CraftVehicleTable) t = table();
	const CraftVehicleSpec *s = craft_vehicle_table_lookup(t, "airship");
	CraftVehicleInput up = { 0.0, 0.0, FALSE, 1.0 };
	CraftVehicleInput hold = { 0.0, 0.0, FALSE, 0.0 };
	CraftVehicleInput ahead = { 1.0, 0.0, FALSE, 0.0 };
	CraftVehicleState st;
	Map m;
	gint i;
	gdouble h;

	map_init(&m, 0.8, 1.0);
	memset(&st, 0, sizeof(st));
	st.pos[0] = 0.5;
	st.pos[2] = 0.5;
	st.fuel = s->tank;
	st.on_ground = TRUE;
	/* up for four seconds: about four times its lift high */
	for (i = 0; i < 80; i++)
		craft_vehicle_step(s, &st, &up, probe, &m, 0.05);
	g_assert_cmpfloat(st.pos[1], >, s->lift * 2.5);
	g_assert_cmpfloat(st.pos[1], <, s->lift * 4.5);
	g_assert_false(st.on_ground);
	/* hold: it stays (within a little of where the climb eased off) */
	for (i = 0; i < 40; i++)
		craft_vehicle_step(s, &st, &hold, probe, &m, 0.05);
	h = st.pos[1];
	for (i = 0; i < 200; i++)
		craft_vehicle_step(s, &st, &hold, probe, &m, 0.05);
	g_assert_cmpfloat(fabs(st.pos[1] - h), <, 0.1);
	/* ahead: it flies on, burning fuel by the distance */
	{
		gdouble fuel = st.fuel;

		for (i = 0; i < 100; i++)
			craft_vehicle_step(s, &st, &ahead, probe, &m, 0.05);
		g_assert_cmpfloat(st.pos[2], <, -5.0);
		g_assert_cmpfloat(st.fuel, <, fuel);
		g_assert_cmpfloat(fabs(st.pos[1] - h), <, 0.1);
	}
	/* empty: it sinks, slowly, and lands */
	st.fuel = 0.0;
	st.speed = 0.0;
	craft_vehicle_step(s, &st, &hold, probe, &m, 0.5);
	g_assert_cmpfloat(st.vy, >, -3.01);
	for (i = 0; i < 2000 && !st.on_ground; i++)
		craft_vehicle_step(s, &st, &up, probe, &m, 0.05);
	g_assert_true(st.on_ground);
	g_assert_cmpfloat(fabs(st.pos[1]), <, 1e-6);
	g_assert_cmpfloat(st.crash, ==, 0.0);   /* a soft landing */
	g_hash_table_unref(m.cells);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/vehicle/table", test_table);
	g_test_add_func("/vehicle/accelerate", test_accelerate);
	g_test_add_func("/vehicle/fuel", test_fuel);
	g_test_add_func("/vehicle/long", test_long);
	g_test_add_func("/vehicle/brake-steer", test_brake_steer);
	g_test_add_func("/vehicle/climb-crash", test_climb_crash);
	g_test_add_func("/vehicle/fall", test_fall);
	g_test_add_func("/vehicle/boat", test_boat);
	g_test_add_func("/vehicle/minecart", test_minecart);
	g_test_add_func("/vehicle/bad-input", test_bad_input);
	g_test_add_func("/vehicle/hostile-state", test_hostile_state);
	g_test_add_func("/vehicle/coast", test_coast);
	g_test_add_func("/vehicle/hostile-table", test_hostile_table);
	g_test_add_func("/vehicle/seat", test_seat);
	g_test_add_func("/vehicle/tow", test_tow);
	g_test_add_func("/vehicle/airship", test_airship);
	return g_test_run();
}
