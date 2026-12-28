/* test-crossing.c - the way to Mars (0.79): the bands of the world, the
 * ship, the launch window, the crossing and the landing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>

#include "craft-test-bot.h"
#include "server/craft-server-private.h"

#include <math.h>
#include <string.h>

/* each world keeps its place; Mars and the crossing lie along Z, and the
 * largest overworld reaches neither */
static void
test_bands(void)
{
	const gdouble edge = 1048576.0;

	g_assert_cmpint(craft_dimension_at(edge, edge), ==, CRAFT_DIMENSION_OVERWORLD);
	g_assert_cmpint(craft_dimension_at(-edge, -edge), ==, CRAFT_DIMENSION_OVERWORLD);
	g_assert_cmpint(craft_dimension_at(0.0, CRAFT_MARS_START_Z), ==, CRAFT_DIMENSION_MARS);
	g_assert_cmpint(craft_dimension_at(0.0, CRAFT_MARS_START_Z - 1.0), ==, CRAFT_DIMENSION_OVERWORLD);
	g_assert_cmpint(craft_dimension_at(0.0, CRAFT_TRANSIT_START_Z), ==, CRAFT_DIMENSION_TRANSIT);
	g_assert_cmpint(craft_dimension_at(0.0, CRAFT_TRANSIT_START_Z + 1.0), ==, CRAFT_DIMENSION_OVERWORLD);
	/* the Deep and the Moon are where they were, however far along Z */
	g_assert_cmpint(craft_dimension_at(CRAFT_DEEP_ORIGIN_X, CRAFT_MARS_ORIGIN_Z), ==, CRAFT_DIMENSION_DEEP);
	g_assert_cmpint(craft_dimension_at(CRAFT_MOON_ORIGIN_X, CRAFT_TRANSIT_ORIGIN_Z), ==, CRAFT_DIMENSION_MOON);
	g_assert_cmpstr(craft_dimension_to_string(CRAFT_DIMENSION_MARS), ==, "mars");
	g_assert_cmpstr(craft_dimension_to_string(CRAFT_DIMENSION_TRANSIT), ==, "transit");
	g_assert_cmpfloat(craft_dimension_local_z(3.0, CRAFT_MARS_ORIGIN_Z + 12.0), ==, 12.0);
	g_assert_cmpfloat(craft_dimension_local_z(3.0, 12.0), ==, 12.0);
	g_assert_cmpfloat_with_epsilon(craft_dimension_gravity(CRAFT_DIMENSION_MARS), 0.38, 1e-9);
}

/* their borders run round their own origins, in the smallest world and the
 * largest, and inside the 22 bits a block key holds */
static void
test_borders(void)
{
	const gint worlds[] = { 1024, 30000, 1048576 };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(worlds); i++)
	{
		gint b = craft_dimension_border(CRAFT_DIMENSION_MARS, worlds[i]);

		g_assert_true(craft_dimension_in_border(worlds[i], b, CRAFT_MARS_ORIGIN_Z + b));
		g_assert_false(craft_dimension_in_border(worlds[i], 0.0, CRAFT_MARS_ORIGIN_Z + b + 1.0));
		g_assert_false(craft_dimension_in_border(worlds[i], b + 1.0, CRAFT_MARS_ORIGIN_Z));
		g_assert_true(craft_dimension_in_border(worlds[i], 0.0, CRAFT_TRANSIT_ORIGIN_Z - b));
		g_assert_cmpint(CRAFT_MARS_ORIGIN_Z + b, <, 1 << 21);
		g_assert_cmpint(CRAFT_MARS_ORIGIN_Z - b, >, CRAFT_MARS_START_Z);
	}
	g_assert_false(craft_dimension_in_border(30000, 0.0, G_MAXDOUBLE * 2.0));
}

/* a window: none on a new world's first days, then one every ten, open one */
static void
test_window(void)
{
	guint64 left = 0;

	g_assert_false(craft_voyage_window(0, 10, 1, &left));
	g_assert_cmpuint(left, ==, 240000);
	g_assert_false(craft_voyage_window(239999, 10, 1, &left));
	g_assert_cmpuint(left, ==, 1);
	g_assert_true(craft_voyage_window(240000, 10, 1, &left));
	g_assert_cmpuint(left, ==, 24000);
	g_assert_true(craft_voyage_window(263999, 10, 1, NULL));
	g_assert_false(craft_voyage_window(264000, 10, 1, NULL));
	/* silly settings are no crash */
	g_assert_true(craft_voyage_window(24000, 0, 0, &left));
	g_assert_true(craft_voyage_window(24000, 1, 99, &left));
}

/* flies @v to its end, mending what goes wrong after @slow seconds (< 0:
 * never); the seconds it took */
static gdouble
fly(
	CraftVoyage      *v,
	guint             crew,
	gdouble           slow,
	CraftVoyageState *out
){
	gdouble on[CRAFT_VOYAGE_N_FAULTS] = { 0.0 };
	gdouble t = 0.0;
	guint k;

	while ((*out = craft_voyage_tick(v, 0.05, crew, NULL)) == CRAFT_VOYAGE_UNDER_WAY && t < 7200.0)
	{
		t += 0.05;
		for (k = 0; k < CRAFT_VOYAGE_N_FAULTS; k++)
		{
			on[k] = craft_voyage_has(v, (CraftVoyageFault)k) ? on[k] + 0.05 : 0.0;
			if (slow >= 0.0 && on[k] > slow)
				craft_voyage_mend(v, (CraftVoyageFault)k);
		}
	}
	return t;
}

/* nothing wrong: ten minutes, and a full crew arrives with plenty left */
static void
test_calm(void)
{
	CraftVoyage v;
	CraftVoyageState end;

	craft_voyage_start(&v, 1, 600.0, 0, 1.0);
	g_assert_cmpfloat_with_epsilon(fly(&v, 6, 0.0, &end), 600.0, 1.0);
	g_assert_cmpint(end, ==, CRAFT_VOYAGE_ARRIVED);
	g_assert_cmpfloat(v.air, >, 0.9);
	g_assert_cmpfloat(v.water, >, 0.1);
	g_assert_cmpfloat(v.hull, ==, 1.0);
	/* there: ticking on changes nothing */
	g_assert_cmpint(craft_voyage_tick(&v, 1.0, 6, NULL), ==, CRAFT_VOYAGE_ARRIVED);
}

/* in orbit nothing is used up, and what was broken on arrival can still be
 * mended: the ship warms up again, a storm passes */
static void
test_orbit(void)
{
	CraftVoyage v;
	guint i;

	craft_voyage_start(&v, 5, 60.0, 0, 1.0);
	craft_voyage_tick(&v, 0.05, 1, NULL);
	v.active = 1u << CRAFT_VOYAGE_FAULT_REACTOR | 1u << CRAFT_VOYAGE_FAULT_STORM | 1u << CRAFT_VOYAGE_FAULT_DRIFT;
	v.storm_left = 30.0;
	v.power = v.heat = v.air = 0.0;
	v.water = 0.0;
	v.done = v.length;
	/* (0.97) nobody is off course who has arrived: the helm gives landers again */
	g_assert_cmpint(craft_voyage_tick(&v, 0.05, 6, NULL), ==, CRAFT_VOYAGE_ARRIVED);
	g_assert_false(craft_voyage_has(&v, CRAFT_VOYAGE_FAULT_DRIFT));
	for (i = 0; i < 20 * 40; i++)
		g_assert_cmpint(craft_voyage_tick(&v, 0.05, 6, NULL), ==, CRAFT_VOYAGE_ARRIVED);
	g_assert_false(craft_voyage_has(&v, CRAFT_VOYAGE_FAULT_STORM));
	g_assert_cmpfloat(v.heat, ==, 0.0);
	g_assert_true(craft_voyage_mend(&v, CRAFT_VOYAGE_FAULT_REACTOR));
	for (i = 0; i < 20 * 600; i++)
		g_assert_cmpint(craft_voyage_tick(&v, 0.05, 6, NULL), ==, CRAFT_VOYAGE_ARRIVED);
	g_assert_cmpfloat(v.heat, >, 0.9);
	g_assert_cmpfloat(v.air, >, 0.9);
	g_assert_cmpfloat(v.power, >, 0.9);
}

/* each kind of trouble does what it says and stops when mended */
static void
test_faults(void)
{
	guint k;

	for (k = 0; k < CRAFT_VOYAGE_N_FAULTS; k++)
	{
		CraftVoyage v;
		guint began = 0;
		guint i;

		craft_voyage_start(&v, 1, 600.0, 1, 1.0);
		v.faults[0] = (guint8)k;
		v.at[0] = 0.0;
		craft_voyage_tick(&v, 0.05, 1, &began);
		g_assert_cmpuint(began, ==, 1u << k);
		for (i = 0; i < 30 * 20; i++)
			craft_voyage_tick(&v, 0.05, 1, &began);
		g_assert_cmpuint(began, ==, 0);
		g_assert_true(craft_voyage_has(&v, (CraftVoyageFault)k));
		if (k == CRAFT_VOYAGE_FAULT_LEAK)
			g_assert_cmpfloat(v.air, <, 0.9);
		if (k == CRAFT_VOYAGE_FAULT_REACTOR)
			g_assert_cmpfloat(v.power, <, 0.9);
		if (k == CRAFT_VOYAGE_FAULT_FIRE)
			g_assert_cmpfloat(v.hull, <, 0.9);
		if (k == CRAFT_VOYAGE_FAULT_DRIFT)
			g_assert_cmpfloat(v.done, <, 16.0);
		if (k == CRAFT_VOYAGE_FAULT_STORM)
		{
			/* it cannot be mended; it passes */
			g_assert_false(craft_voyage_mend(&v, CRAFT_VOYAGE_FAULT_STORM));
			for (i = 0; i < 20 * 20; i++)
				craft_voyage_tick(&v, 0.05, 1, NULL);
		}
		else
			g_assert_true(craft_voyage_mend(&v, (CraftVoyageFault)k));
		g_assert_false(craft_voyage_has(&v, (CraftVoyageFault)k));
		g_assert_false(craft_voyage_mend(&v, (CraftVoyageFault)k));
	}
}

/* whatever the seed draws: a crew that sees to things within a minute
 * arrives in the smallest ship, alone or six; one that sees to nothing
 * does not get there unharmed */
static void
test_seeds(void)
{
	guint kinds = 0;
	guint harmed = 0;
	guint64 seed;

	for (seed = 0; seed < 200; seed++)
	{
		CraftVoyage v;
		CraftVoyage again;
		CraftVoyageState end;
		guint i;

		craft_voyage_start(&v, seed, 600.0, 6, 1.0);
		craft_voyage_start(&again, seed, 600.0, 6, 1.0);
		g_assert_cmpmem(&v, sizeof(v), &again, sizeof(again));
		for (i = 0; i < v.n_faults; i++)
		{
			kinds |= 1u << v.faults[i];
			g_assert_cmpfloat(v.at[i], >=, 60.0);
			g_assert_cmpfloat(v.at[i], <=, 540.0);
			if (i > 0)
				g_assert_cmpfloat(v.at[i], >, v.at[i - 1]);
		}
		fly(&v, (seed % 2) ? 6 : 1, 60.0, &end);
		g_assert_cmpint(end, ==, CRAFT_VOYAGE_ARRIVED);
		g_assert_cmpfloat(v.air, >, 0.0);
		g_assert_cmpfloat(v.hull, >, 0.2);
		fly(&again, 2, -1.0, &end);
		harmed += end == CRAFT_VOYAGE_LOST || again.air <= 0.0 || again.power <= 0.0 || again.hull < 0.5;
	}
	g_assert_cmpuint(kinds, ==, (1u << CRAFT_VOYAGE_N_FAULTS) - 1);
	g_assert_cmpuint(harmed, ==, 200);
}

/* a save somebody damaged is refused or put within bounds */
static void
test_check(void)
{
	CraftVoyage good;
	CraftVoyage v;

	craft_voyage_start(&good, 7, 600.0, 4, 2.0);
	v = good;
	g_assert_true(craft_voyage_check(&v));
	g_assert_cmpmem(&v, sizeof(v), &good, sizeof(good));
	v.air = 9.0;
	v.hull = -3.0;
	v.active = G_MAXUINT;
	g_assert_true(craft_voyage_check(&v));
	g_assert_cmpfloat(v.air, ==, 1.0);
	g_assert_cmpfloat(v.hull, ==, 0.0);
	g_assert_cmpuint(v.active, <, 1u << CRAFT_VOYAGE_N_FAULTS);
	v = good; v.power = NAN; g_assert_false(craft_voyage_check(&v));
	v = good; v.n_faults = 99; g_assert_false(craft_voyage_check(&v));
	v = good; v.faults[2] = 200; g_assert_false(craft_voyage_check(&v));
	v = good; v.next = 5; g_assert_false(craft_voyage_check(&v));
	v = good; v.length = 1e300; g_assert_false(craft_voyage_check(&v));
}

typedef struct
{
	gint at[3];
} Cell;

/* whether air stays behind it: whole cubes and airlock doors */
static gboolean
keeps_air(
	LrgVoxelBlockRegistry *reg,
	guint16                id
){
	guint boxes = 0;

	if (id == LRG_VOXEL_AIR)
		return FALSE;
	if (g_str_has_prefix(lrg_voxel_block_registry_get_name(reg, id), "airlock_door"))
		return TRUE;
	(void)lrg_voxel_block_registry_get_boxes(reg, id, &boxes);
	return boxes == 0 && lrg_voxel_block_registry_is_collidable(reg, id) &&
	       lrg_voxel_block_registry_get_shape(reg, id) == LRG_VOXEL_SHAPE_CUBE;
}

/* the smallest ship and one with everything: from the helm the crew can walk
 * to the reactor, stand beside every fitting, and nothing leaks */
static void
test_sections(void)
{
	static const gchar *const small[] = { "ship_command", "ship_living", "ship_engineering", "ship_engine", NULL };
	static const gchar *const big[] = { "ship_command", "ship_living", "ship_living", "ship_cargo", "ship_cargo", "ship_cargo",
	                                    "ship_engineering", "ship_engine", NULL };
	static const gchar *const fittings[] = { "ship_helm", "ship_reactor", "ship_life_support", "ship_water_recycler", "ship_bunk",
	                                         "chest", "crafting_table", "electric_stove" };
	const gchar *const *ships[] = { small, big };
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, &error);
	CraftCamperTable *t;
	guint n;

	g_assert_no_error(error);
	t = craft_camper_table_load(NULL, reg, &error);
	g_assert_no_error(error);
	for (n = 0; n < G_N_ELEMENTS(ships); n++)
	{
		static guint16 cells[7][5][80];
		static gboolean been[7][5][80];
		static const gint dir[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
		g_autoptr(GArray) todo = g_array_new(FALSE, FALSE, sizeof(Cell));
		Cell from = { { 3, 1, 3 } };
		guint len = 0;
		guint i;
		gint x;
		gint y;
		gint z;

		memset(cells, 0, sizeof(cells));
		memset(been, 0, sizeof(been));
		for (i = 0; ships[n][i] != NULL; i++)
		{
			g_autoptr(LrgVoxelGrid) g = craft_camper_table_build(t, ships[n][i]);
			guint sx;
			guint sy;
			guint sz;
			guint lights = 0;

			g_assert_nonnull(g);
			lrg_voxel_grid_get_size(g, &sx, &sy, &sz);
			g_assert_cmpuint(sx, ==, 7);
			g_assert_cmpuint(sy, ==, 5);
			g_assert_cmpuint(len + sz, <=, 80);
			for (x = 0; x < 7; x++)
				for (y = 0; y < 5; y++)
					for (z = 0; z < (gint)sz; z++)
					{
						guint16 state = 0;
						guint16 id = lrg_voxel_grid_get_voxel(g, x, y, z, &state);
						guint16 mask = 0;
						guint16 value = 0;

						cells[x][y][len + (guint)z] = id;
						/* shines as it is set down, no wires needed */
						lrg_voxel_block_registry_get_emission_state(reg, id, &mask, &value);
						if (id != 0 && lrg_voxel_block_registry_get_emission(reg, id) >= 8 && (state & mask) == value)
							lights++;
					}
			/* no room without a light (the drive is not a room) */
			g_assert_true(lights > 0 || g_strcmp0(ships[n][i], "ship_engine") == 0);
			len += sz;
		}

		/* the air from the helm, doors standing open: it never gets out */
		g_array_append_val(todo, from);
		been[3][1][3] = TRUE;
		for (i = 0; i < todo->len; i++)
		{
			const Cell c = g_array_index(todo, Cell, i);
			guint d;

			for (d = 0; d < 6; d++)
			{
				Cell next = { { c.at[0] + dir[d][0], c.at[1] + dir[d][1], c.at[2] + dir[d][2] } };
				const gint *to = next.at;
				guint16 id;

				g_assert_true(to[0] >= 0 && to[0] < 7 && to[1] >= 0 && to[1] < 5 && to[2] >= 0 && to[2] < (gint)len);
				id = cells[to[0]][to[1]][to[2]];
				if (been[to[0]][to[1]][to[2]] ||
				    (keeps_air(reg, id) && !g_str_has_prefix(lrg_voxel_block_registry_get_name(reg, id), "airlock_door")))
					continue;
				been[to[0]][to[1]][to[2]] = TRUE;
				g_array_append_val(todo, next);
			}
		}

		/* and every fitting has a cell of it beside it; each kind is there */
		for (i = 0; i < G_N_ELEMENTS(fittings); i++)
		{
			guint16 want = lrg_voxel_block_registry_lookup(reg, fittings[i]);
			guint found = 0;

			g_assert_cmpuint(want, !=, LRG_VOXEL_AIR);
			for (x = 1; x < 6; x++)
				for (y = 1; y < 4; y++)
					for (z = 1; z < (gint)len - 1; z++)
						if (cells[x][y][z] == want)
						{
							found++;
							g_assert_true(been[x - 1][y][z] || been[x + 1][y][z] || been[x][y][z - 1] || been[x][y][z + 1]);
						}
			g_assert_cmpuint(found, >, 0);
		}
	}
	craft_camper_table_free(t);
}

typedef struct
{
	gchar             *dir;
	CraftConfig       *config;
	CraftServer       *server;
	CraftItemRegistry *items;
	LrgVoxelBlockRegistry *blocks;
	Bot               *bot;
} World;

#define ITEM(name) craft_item_registry_lookup(w->items, (name))
#define WAIT_FOR(w, seconds, cond) \
	G_STMT_START { \
		guint _n; \
		for (_n = 0; _n < (guint)((seconds) * 40) && !(cond); _n++) \
			bot_pump((w)->bot, 25); \
		g_assert_true(cond); \
	} G_STMT_END

static void
world_setup(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

	(void)data;
	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", "flat", NULL);
	craft_config_set_string(w->config, "server.world.seed", "7", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->blocks = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->blocks, NULL, NULL);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->inv_updates > 0);
}

static void
world_teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	if (w->bot != NULL)
		bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->blocks);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

static void
command(
	World       *w,
	const gchar *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
command(
	World       *w,
	const gchar *format,
	...
){
	va_list args;
	g_autofree gchar *line = NULL;

	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 150);
}

static gint
slot_with(
	Bot     *b,
	guint16  item
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(b->inv); i++)
		if (b->inv[i].item == item && b->inv[i].count > 0)
			return (gint)i;
	return -1;
}

static gint
to_moon(
	World *w,
	gint   dx,
	gint   z
){
	gint x = CRAFT_MOON_ORIGIN_X + dx;
	gint y = craft_world_generator_surface_height(w->server->generator, x, z) + 1;

	command(w, "/tp %.1f %d %.1f", x + 0.5, y, z + 0.5);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, (gdouble)y, z + 0.5, 0.0, 0.0, TRUE));
	BOT_WAIT(w->bot, bot_block(w->bot, x, y - 1, z) > 0);
	return y;
}

/* the ship's corner: the first ship of a world has number 1 */
#define SHIP_X ((1 - 256) * 256)
#define SHIP_Y (96)
#define SHIP_Z (CRAFT_TRANSIT_ORIGIN_Z)

/* where a block of the ship is, by its name; whether there is one */
static gboolean
find_block(
	World       *w,
	const gchar *name,
	gint        *out
){
	gint want = (gint)ITEM(name);
	gint x;
	gint y;
	gint z;

	for (z = SHIP_Z; z < SHIP_Z + 40; z++)
		for (y = SHIP_Y; y < SHIP_Y + 5; y++)
			for (x = SHIP_X; x < SHIP_X + 7; x++)
				if (bot_block(w->bot, x, y, z) == want)
				{
					out[0] = x;
					out[1] = y;
					out[2] = z;
					return TRUE;
				}
	return FALSE;
}

static void
stand(
	World   *w,
	gdouble  x,
	gdouble  y,
	gdouble  z
){
	command(w, "/tp %.1f %.1f %.1f", x, y, z);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x, y, z, 0.0, 0.0, TRUE));
	bot_pump(w->bot, 100);
}

/* stands beside a block of the ship, in the aisle, and uses it */
static void
use(
	World      *w,
	const gint *at
){
	stand(w, SHIP_X + 3.5, SHIP_Y + 1.0, at[2] + (bot_block(w->bot, SHIP_X + 3, SHIP_Y + 1, at[2]) == 0 ? 0.5 : -0.5));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", at[0], at[1], at[2]));
	bot_pump(w->bot, 700);
}

static void
board(
	World *w
){
	Bot *b = w->bot;

	command(w, "/ship launch");
	WAIT_FOR(w, 30, craft_dimension_at(b->teleported[0], b->teleported[2]) == CRAFT_DIMENSION_TRANSIT &&
	         bot_block(b, SHIP_X + 3, SHIP_Y, SHIP_Z + 9) == (gint)ITEM("ship_floor"));
	bot_pump(b, 500);
	stand(w, SHIP_X + 3.5, SHIP_Y + 1.0, SHIP_Z + 10.5);
}

/* aboard one can breathe without a suit, and the lockers hold the means to
 * mend a hole; each trouble is told and can be put right by hand */
static void
test_aboard(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint at[3];
	gdouble health;
	guint i;

	(void)data;
	board(w);
	WAIT_FOR(w, 20, b->o2_packets > 0 && b->o2_air && b->o2_room >= 95);
	g_assert_false(b->o2_suit);
	health = b->health;
	bot_pump(b, 3000);
	g_assert_cmpfloat(b->health, >=, health);

	/* 0. nobody can claim the ship and shut the others out */
	{
		g_autofree gchar *stake = g_strdup_printf("/claim create %d %d %d %d", SHIP_X, SHIP_Z, SHIP_X + 20, SHIP_Z + 20);

		command(w, "%s", stake);
		WAIT_FOR(w, 5, bot_chat_contains(b, "Nothing can be claimed in space."));
	}

	/* 1. the reactor: three times */
	command(w, "/ship fault reactor");
	WAIT_FOR(w, 10, bot_chat_contains(b, "REACTOR TRIPPED"));
	g_assert_true(find_block(w, "ship_reactor", at));
	at[2] -= 0;
	for (i = 0; i < 3; i++)
		use(w, at);
	WAIT_FOR(w, 5, bot_chat_contains(b, "The reactor is running again."));

	/* 2. the course: at the helm */
	command(w, "/ship fault drift");
	WAIT_FOR(w, 10, bot_chat_contains(b, "OFF COURSE"));
	g_assert_true(find_block(w, "ship_helm", at));
	at[2] += 1;
	stand(w, SHIP_X + 3.5, SHIP_Y + 1.0, at[2] + 0.5);
	at[2] -= 1;
	for (i = 0; i < 3; i++)
	{
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", at[0], at[1], at[2]));
		bot_pump(b, 700);
	}
	WAIT_FOR(w, 5, bot_chat_contains(b, "Back on course."));

	/* 3. a fire: every flame */
	command(w, "/ship fault fire");
	WAIT_FOR(w, 10, bot_chat_contains(b, "FIRE in engineering"));
	WAIT_FOR(w, 5, find_block(w, "ship_fire", at));
	for (i = 0; i < 8 && find_block(w, "ship_fire", at); i++)
		use(w, at);
	WAIT_FOR(w, 5, bot_chat_contains(b, "The fire is out."));

	/* 4. a hole: its section empties, the living quarters do not; a panel seals it */
	command(w, "/ship fault leak");
	WAIT_FOR(w, 10, bot_chat_contains(b, "HULL BREACH in "));
	WAIT_FOR(w, 5, find_block(w, "ship_breach", at));
	stand(w, SHIP_X + 3.5, SHIP_Y + 1.0, at[2] + 0.5);
	WAIT_FOR(w, 15, !b->o2_air);
	stand(w, SHIP_X + 3.5, SHIP_Y + 1.0, SHIP_Z + 10.5);
	WAIT_FOR(w, 5, b->o2_air);
	use(w, at);
	g_assert_true(find_block(w, "ship_breach", at));
	command(w, "/give Hero habitat_panel 1");
	BOT_WAIT(b, slot_with(b, ITEM("habitat_panel")) >= 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_with(b, ITEM("habitat_panel"))));
	use(w, at);
	WAIT_FOR(w, 5, bot_chat_contains(b, "The breach is sealed."));
	g_assert_false(find_block(w, "ship_breach", at));
	WAIT_FOR(w, 5, slot_with(b, ITEM("habitat_panel")) < 0);
	WAIT_FOR(w, 20, b->o2_air && b->o2_room >= 95);

	/* 5. the storm: it hurts by the helm, not behind the shields */
	stand(w, SHIP_X + 3.5, SHIP_Y + 1.0, SHIP_Z + 10.5);
	command(w, "/ship fault storm");
	WAIT_FOR(w, 10, bot_chat_contains(b, "SOLAR STORM"));
	health = b->health;
	bot_pump(b, 3000);
	g_assert_cmpfloat(b->health, >=, health);
	stand(w, SHIP_X + 3.5, SHIP_Y + 1.0, SHIP_Z + 5.5);
	WAIT_FOR(w, 5, b->health < health);

	/* 6. there */
	command(w, "/ship skip 100000");
	WAIT_FOR(w, 10, bot_chat_contains(b, "Mars!"));
}

/* nothing of the ship itself can be dug, and its hull not blown open */
static void
test_hull(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x;
	gint z;

	(void)data;
	board(w);
	command(w, "/gamemode creative Hero");
	bot_pump(b, 300);
	command(w, "/summon tnt %d %d %d", SHIP_X + 3, SHIP_Y + 1, SHIP_Z + 12);
	bot_pump(b, 6000);
	for (x = 0; x < 7; x++)
		for (z = 0; z < 23; z++) /* (behind it are the engine's bells) */
		{
			g_assert_cmpint(bot_block(b, SHIP_X + x, SHIP_Y, SHIP_Z + z), >, 0);
			g_assert_cmpint(bot_block(b, SHIP_X + x, SHIP_Y + 4, SHIP_Z + z), >, 0);
		}
}

/* a bunk: who dies wakes in it, wherever they died, while the ship is there;
 * when it is lost they wake at the world's spawn, not in empty space */
static void
test_bunk(
	World         *w,
	gconstpointer  data
){
	Bot *b;
	gint at[3];

	(void)data;
	board(w);
	b = w->bot;
	/* (0.97) without one: who dies aboard wakes aboard all the same */
	command(w, "/kill Hero");
	WAIT_FOR(w, 10, b->dead);
	b->teleported[0] = 0.0;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	WAIT_FOR(w, 10, !b->dead);
	WAIT_FOR(w, 10, craft_dimension_at(b->teleported[0], b->teleported[2]) == CRAFT_DIMENSION_TRANSIT);
	bot_pump(b, 1500);
	g_assert_false(b->dead);
	g_assert_true(find_block(w, "ship_bunk", at));
	use(w, at);
	WAIT_FOR(w, 5, bot_chat_contains(b, "pawn point set"));
	command(w, "/tp 0 70 0");
	command(w, "/kill Hero");
	WAIT_FOR(w, 10, b->dead);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	WAIT_FOR(w, 10, !b->dead);
	WAIT_FOR(w, 10, fabs(b->teleported[0] - (at[0] + 0.5)) < 0.1 && fabs(b->teleported[2] - (at[2] + 0.5)) < 0.1);

	command(w, "/gamemode creative Hero");
	command(w, "/ship hull 0");
	command(w, "/ship fault fire");
	WAIT_FOR(w, 60, bot_chat_contains(b, "The ship is lost."));
	WAIT_FOR(w, 20, craft_dimension_at(b->teleported[0], b->teleported[2]) == CRAFT_DIMENSION_OVERWORLD);
	command(w, "/gamemode survival Hero");
	command(w, "/kill Hero");
	WAIT_FOR(w, 10, b->dead);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	WAIT_FOR(w, 10, !b->dead);
	g_assert_cmpint(craft_dimension_at(b->teleported[0], b->teleported[2]), ==, CRAFT_DIMENSION_OVERWORLD);
}

/* a lost ship: the crew is back at its pad alive, what was in the chests is
 * kept, once, over a restart too */
static void
test_lost(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint i;

	(void)data;
	board(w);
	command(w, "/ship fault fire");
	WAIT_FOR(w, 10, bot_chat_contains(b, "FIRE in engineering"));
	command(w, "/gamemode creative Hero");
	command(w, "/ship hull 0.01");
	WAIT_FOR(w, 30, bot_chat_contains(b, "The ship is lost."));
	WAIT_FOR(w, 20, craft_dimension_at(b->teleported[0], b->teleported[2]) == CRAFT_DIMENSION_OVERWORLD);
	bot_pump(b, 1000);
	g_assert_false(b->dead);
	{
		g_autofree gchar *path = g_build_filename(w->dir, "ships.yaml", NULL);
		g_autofree gchar *text = NULL;
		const gchar *at;

		command(w, "/save");
		for (i = 0; i < 50 && !g_file_test(path, G_FILE_TEST_EXISTS); i++)
			bot_pump(b, 100);
		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		g_test_message("%s", text);
		g_assert_nonnull(strstr(text, "state: lost"));
		at = strstr(text, "[\"habitat_panel\", 8,");
		g_assert_nonnull(at);
		g_assert_null(strstr(at + strlen("[\"habitat_panel"), "habitat_panel"));
	}

	/* whoever was away when it was lost, and wakes up aboard the wreck: home too */
	{
		g_autofree gchar *tp = g_strdup_printf("/tp %d %d %d", SHIP_X + 3, SHIP_Y + 1, SHIP_Z + 10);

		command(w, "/gamemode survival Hero");
		command(w, "%s", tp);
		WAIT_FOR(w, 20, bot_chat_contains(b, "The lifeboat has brought you back"));
		WAIT_FOR(w, 20, craft_dimension_at(b->teleported[0], b->teleported[2]) == CRAFT_DIMENSION_OVERWORLD);
	}
}

static void
open_container(
	Bot         *b,
	gint         x,
	gint         y,
	gint         z,
	const gchar *kind
){
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, y, z));
	BOT_WAIT(b, g_strcmp0(b->container_kind, kind) == 0);
}

static gchar *
window_text(
	World       *w,
	gint         x,
	gint         y,
	gint         z
){
	Bot *b = w->bot;
	guint before = b->container_updates;
	g_autofree gchar *tp = g_strdup_printf("/tp %d %d %d", x, y + 1, z - 2);

	/* within reach of it first */
	command(w, "%s", tp);
	bot_pump(b, 200);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, (gdouble)y + 1.0, z - 1.5, 0.0, 0.0, TRUE));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, y, z));
	BOT_WAIT(b, b->container_updates > before && b->container_props != NULL);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	return g_variant_print(b->container_props, FALSE);
}

/* the server stopped and started again on the same world */
static void
again(
	World *w
){
	g_autoptr(GError) error = NULL;

	g_clear_pointer(&w->bot, bot_free);
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->inv_updates > 0);
}

/* the seconds behind the first ship, by its own report */
static gdouble
seconds_done(
	World *w
){
	guint i;

	command(w, "/ship");
	for (i = 0; i < 50; i++)
	{
		const gchar *line = NULL;
		const gchar *at;
		guint k;

		bot_pump(w->bot, 100);
		for (k = 0; k < w->bot->chat->len; k++)
			if (g_str_has_prefix(g_ptr_array_index(w->bot->chat, k), "Ship 1 ("))
				line = g_ptr_array_index(w->bot->chat, k);
		at = (line != NULL) ? strstr(line, "way, ") : NULL;
		if (at == NULL && line != NULL)
			at = strstr(line, ": ");
		if (at != NULL && (at = strchr(at, ',')) != NULL)
		{
			g_ptr_array_set_size(w->bot->chat, 0);
			return g_ascii_strtod(at + 1, NULL);
		}
	}
	g_assert_not_reached();
	return 0.0;
}

/* nobody aboard: the ship waits, over a restart; its trouble is still there,
 * and so is the ship */
static void
test_waits(
	World         *w,
	gconstpointer  data
){
	gdouble before;
	gdouble after;
	gint at[3];
	guint i;

	(void)data;
	board(w);
	command(w, "/ship skip 30");
	command(w, "/ship fault leak");
	WAIT_FOR(w, 10, bot_chat_contains(w->bot, "HULL BREACH"));
	/* (a breach may come by itself before the skip was done, and the first report be of then) */
	before = seconds_done(w);
	for (i = 0; i < 40 && before < 30.0; i++)
	{
		bot_pump(w->bot, 250);
		before = seconds_done(w);
	}
	g_assert_cmpfloat(before, >=, 30.0);
	again(w);
	WAIT_FOR(w, 20, bot_block(w->bot, SHIP_X + 3, SHIP_Y, SHIP_Z + 9) == (gint)ITEM("ship_floor"));
	after = seconds_done(w);
	g_assert_cmpfloat(after, >=, before - 0.5);
	g_assert_cmpfloat(after, <, before + 15.0);
	WAIT_FOR(w, 10, find_block(w, "ship_breach", at));
	WAIT_FOR(w, 20, w->bot->o2_air);

	/* away for five seconds: not a second further */
	command(w, "/tp 0 70 0");
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", 0.0, 70.0, 0.0, 0.0, 0.0, TRUE));
	bot_pump(w->bot, 6000);
	stand(w, SHIP_X + 3.5, SHIP_Y + 1.0, SHIP_Z + 10.5);
	WAIT_FOR(w, 20, bot_block(w->bot, SHIP_X + 3, SHIP_Y, SHIP_Z + 9) == (gint)ITEM("ship_floor"));
	before = after;
	after = seconds_done(w);
	g_assert_cmpfloat(after, <, before + 5.0);
}

/* the real way: a room with air on the Moon, every part, the window, a suit;
 * each missing thing is said, and the parts are used up once */
static void
test_launch(
	World         *w,
	gconstpointer  data
){
	static const struct { const gchar *item; guint n; } with[] = {
		{ "command_module", 1 }, { "living_module", 1 }, { "cargo_module", 1 }, { "engineering_module", 1 },
		{ "fusion_drive", 1 }, { "mars_lander", 1 }, { "helium3_cell", 16 }, { "fuel_rod", 1 } };
	Bot *b = w->bot;
	const gint x = CRAFT_MOON_ORIGIN_X;
	gint y;
	gint slot;
	guint i;

	(void)data;
	y = to_moon(w, 4, 4);
	/* (the suit stays off until the end: creative needs no air) */
	command(w, "/gamemode creative Hero");
	command(w, "/give Hero space_suit 1");
	BOT_WAIT(b, slot_with(b, ITEM("space_suit")) >= 0);
	/* the room of test-moon, on a generator */
	command(w, "/fill %d %d 4 %d %d 4 small_generator", x + 7, y, x + 7, y);
	command(w, "/fill %d %d 4 %d %d 4 cable", x + 7, y - 1, x + 9, y - 1);
	command(w, "/fill %d %d 4 %d %d 4 life_support", x + 9, y, x + 9, y);
	command(w, "/put %d %d 4 gasoline_canister 16", x + 7, y);
	command(w, "/fill %d %d 2 %d %d 2 mission_control", x + 5, y, x + 5, y);
	BOT_WAIT(b, bot_block(b, x + 5, y, 2) == (gint)ITEM("mission_control"));

#define ASK(answer) \
	G_STMT_START { \
		g_autofree gchar *t_ = NULL; \
		open_container(b, x + 5, y, 2, "mission_control"); \
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "launch", "")); \
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u)); \
		for (i = 0; i < 60; i++) \
		{ \
			g_free(t_); \
			t_ = window_text(w, x + 5, y, 2); \
			if (strstr(t_, answer) != NULL) \
				break; \
			bot_pump(b, 100); \
		} \
		g_test_message("%s", t_); \
		g_assert_nonnull(strstr(t_, answer)); \
	} G_STMT_END

	ASK("the ship needs a command module");
	for (i = 0; i < G_N_ELEMENTS(with); i++)
		if (i != 6)
			command(w, "/put %d %d 2 %s %u %u", x + 5, y, with[i].item, with[i].n, i);
	/* a cargo section more: twelve cells, not eight */
	command(w, "/put %d %d 2 helium3_cell 11 6", x + 5, y);
	ASK("needs 12 helium-3 cells");
	command(w, "/put %d %d 2 helium3_cell 14 6", x + 5, y);
	ASK("closed room with air");
	command(w, "/fill %d %d -1 %d %d -1 habitat_panel", x + 2, y - 1, x + 11, y + 3);
	command(w, "/fill %d %d 7 %d %d 7 habitat_panel", x + 2, y - 1, x + 11, y + 3);
	command(w, "/fill %d %d -1 %d %d 7 habitat_panel", x + 2, y - 1, x + 2, y + 3);
	command(w, "/fill %d %d -1 %d %d 7 habitat_panel", x + 11, y - 1, x + 11, y + 3);
	command(w, "/fill %d %d -1 %d %d 7 habitat_panel", x + 2, y + 3, x + 11, y + 3);
	command(w, "/fill %d %d 0 %d %d 6 habitat_panel", x + 3, y - 2, x + 10, y - 2);
	WAIT_FOR(w, 30, b->o2_air && b->o2_room >= 95);
	ASK("the launch window is shut");
	command(w, "/time add 240000");
	ASK("no crew");
	slot = slot_with(b, ITEM("space_suit"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->armour[CRAFT_ARMOUR_CHEST].item == ITEM("space_suit"));
#undef ASK
	open_container(b, x + 5, y, 2, "mission_control");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "launch", ""));
	/* twice, at once: one ship */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "launch", ""));
	WAIT_FOR(w, 30, craft_dimension_at(b->teleported[0], b->teleported[2]) == CRAFT_DIMENSION_TRANSIT &&
	         bot_block(b, SHIP_X + 3, SHIP_Y, SHIP_Z + 9) == (gint)ITEM("ship_floor"));
	WAIT_FOR(w, 20, b->o2_air);
	command(w, "/save");
	bot_pump(b, 1000);
	{
		g_autofree gchar *path = g_build_filename(w->dir, "ships.yaml", NULL);
		g_autofree gchar *text = NULL;

		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		g_assert_nonnull(strstr(text, "sections: [1, 1, 1, 1, 1]"));
		g_assert_nonnull(strstr(text, "next: 2\n"));
	}
	/* back at the pad: the parts are gone, two cells are left */
	stand(w, x + 5.5, y, 4.5);
	WAIT_FOR(w, 20, bot_block(b, x + 5, y, 2) == (gint)ITEM("mission_control"));
	open_container(b, x + 5, y, 2, "mission_control");
	BOT_WAIT(b, b->container[6].count == 2);
	for (i = 0; i < G_N_ELEMENTS(with); i++)
		if (i != 6)
			g_assert_true(craft_item_stack_is_empty(&b->container[i]));
}

/* files somebody damaged: no crash, no ship without its sections */
static void
test_damaged(
	World         *w,
	gconstpointer  data
){
	static const gchar *const files[] = {
		"next: 5\nships:\n  - id: 1\n    owner: \"Hero\"\n    state: under-way\n    sections: [1, 0, 0, 0, 0]\n    length: 600\n    spares: 1\n",
		"next: -3\nships:\n  - 7\n  - [1, 2]\n  - id: 4000000000\n  - id: 2\n    sections: [1, 1, 3, 1, 1]\n    length: nan\n    faults: [900, 1e400, 1]\n",
		"ships: no\n",
		"next: 9\nships:\n  - id: 3\n    state: lost\n    sections: [1, 1, 0, 1, 1]\n    length: 600\n    spares: 1\n    kept:\n"
		"      - [\"no_such_thing\", 5, 0, 0]\n      - [\"space_suit\", 60000, 0, 0]\n      - [\"stone\"]\n",
	};
	g_autofree gchar *path = g_build_filename(w->dir, "ships.yaml", NULL);
	guint i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(files); i++)
	{
		g_autofree gchar *text = NULL;

		g_clear_pointer(&w->bot, bot_free);
		craft_server_stop(w->server, NULL);
		g_assert_true(g_file_set_contents(path, files[i], -1, NULL));
		w->bot = NULL;
		{
			g_autoptr(GError) error = NULL;

			g_clear_object(&w->server);
			w->server = craft_server_new(w->config, w->dir);
			craft_server_set_owner(w->server, "Hero");
			g_assert_true(craft_server_start(w->server, FALSE, &error));
			g_assert_no_error(error);
			w->bot = bot_join(w->server, "Hero");
			BOT_WAIT(w->bot, w->bot->id != 0);
		}
		command(w, "/ship launch");
		command(w, "/save");
		bot_pump(w->bot, 1000);
		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		g_assert_nonnull(strstr(text, "state: under-way"));
		g_assert_null(strstr(text, "sections: [1, 0"));
		g_test_message("%s", text);
		g_assert_null(strstr(text, "\", 60000"));
		if (i == 3)
			g_assert_nonnull(strstr(text, "[\"space_suit\", 1, 0, 0]"));
	}
}

/* ── the lander ──────────────────────────────────────────────────────── */

/* flat ground whose top is at 64; under 40 nothing is known */
static void
ground_probe(
	gint              x,
	gint              y,
	gint              z,
	CraftVehicleCell *out,
	gpointer          data
){
	gint unknown_below = GPOINTER_TO_INT(data);

	(void)x;
	(void)z;
	memset(out, 0, sizeof(*out));
	out->grip = 0.8;
	out->speed = 1.0;
	out->solid = y < 64;
	if (y < unknown_below)
	{
		out->solid = TRUE;
		out->unknown = TRUE;
	}
}

/* its guidance sets it down softly on Mars and on the Moon from any speed it
 * may have; a fall is a crash; the Earth holds it; an empty tank lifts
 * nothing; and what is not loaded yet is no wall */
static void
test_lander(void)
{
	static const gdouble where[][2] = { { 0.0, CRAFT_MARS_ORIGIN_Z }, { CRAFT_MOON_ORIGIN_X, 0.0 } };
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftVehicleTable) table = craft_vehicle_table_load(NULL, &error);
	const CraftVehicleSpec *spec;
	CraftVehicleState st;
	CraftVehicleInput in;
	gdouble worst;
	guint k;
	guint i;

	g_assert_no_error(error);
	spec = craft_vehicle_table_lookup(table, "mars_lander");
	g_assert_nonnull(spec);
	g_assert_cmpint(spec->mode, ==, CRAFT_VEHICLE_LANDER);
	for (k = 0; k < 4; k++)
	{
		memset(&st, 0, sizeof(st));
		st.pos[0] = where[k % 2][0];
		st.pos[1] = 174.0;
		st.pos[2] = where[k % 2][1];
		st.fuel = spec->tank;
		st.speed = (k >= 2) ? 12.0 : 0.0;
		st.vy = (k >= 2) ? -14.0 : 0.0;
		worst = 0.0;
		for (i = 0; i < 20 * 120 && !st.on_ground; i++)
		{
			craft_vehicle_lander_guide(spec, &st, ground_probe, NULL, &in);
			craft_vehicle_step(spec, &st, &in, ground_probe, NULL, 0.05);
			worst = MAX(worst, st.crash);
		}
		g_assert_true(st.on_ground);
		g_assert_cmpfloat(worst, ==, 0.0);
		g_assert_cmpfloat_with_epsilon(st.pos[1], 64.0, 0.01);
		g_test_message("landed after %.1f s with %.0f mB left", i / 20.0, st.fuel);
		/* some left, but a canister or more to buy before going up again */
		g_assert_cmpfloat(st.fuel, >, spec->tank * 0.1);
		g_assert_cmpfloat(st.fuel, <, spec->tank * 0.95);
	}

	/* one who only does what the line over the hotbar says, a third of a
	 * second late (0.97): it said so when there was hardly time to stop, and
	 * the guide's "short pushes from fifty blocks up" was a crash for sure */
	for (k = 0; k < 2; k++)
	{
		gboolean told[8] = { FALSE };
		gdouble first = 0.0;

		memset(&st, 0, sizeof(st));
		memset(&in, 0, sizeof(in));
		st.pos[0] = where[k][0];
		st.pos[1] = 64.0 + 110.0;
		st.pos[2] = where[k][1];
		st.fuel = spec->tank;
		worst = 0.0;
		for (i = 0; i < 20 * 120 && !st.on_ground; i++)
		{
			told[i % 7] = craft_vehicle_lander_too_fast(spec, &st, st.pos[1] - 64.0);
			if (told[i % 7] && first == 0.0)
				first = st.pos[1] - 64.0;
			in.lift = told[(i + 1) % 7] ? 1.0 : 0.0;
			craft_vehicle_step(spec, &st, &in, ground_probe, NULL, 0.05);
			worst = MAX(worst, st.crash);
		}
		g_test_message("told at %.0f blocks, down after %.1f s at %.1f, %.0f mB left", first, i / 20.0, worst, st.fuel);
		g_assert_true(st.on_ground);
		g_assert_cmpfloat(craft_vehicle_lander_impact(worst), <, 4.0);
		g_assert_cmpfloat(st.fuel, >, spec->tank * 0.1);
	}

	/* nobody at the engine */
	memset(&st, 0, sizeof(st));
	memset(&in, 0, sizeof(in));
	st.pos[1] = 120.0;
	st.pos[2] = CRAFT_MARS_ORIGIN_Z;
	st.fuel = spec->tank;
	worst = 0.0;
	for (i = 0; i < 400 && !st.on_ground; i++)
	{
		craft_vehicle_step(spec, &st, &in, ground_probe, NULL, 0.05);
		worst = MAX(worst, st.crash);
	}
	g_assert_cmpfloat(worst, >, 25.0);
	g_assert_cmpfloat(craft_vehicle_lander_impact(worst), >, 20.0);
	g_assert_cmpfloat(craft_vehicle_lander_impact(3.9), ==, 0.0);
	g_assert_cmpfloat(craft_vehicle_lander_impact(NAN), ==, 0.0);
	g_assert_cmpfloat(st.fuel, ==, spec->tank);

	/* full thrust: off Mars, not off the Earth */
	in.lift = 1.0;
	for (i = 0; i < 40; i++)
		craft_vehicle_step(spec, &st, &in, ground_probe, NULL, 0.05);
	g_assert_cmpfloat(st.pos[1], >, 70.0);
	st.pos[1] = 64.0;
	st.pos[2] = 0.0;
	st.vy = 0.0;
	for (i = 0; i < 40; i++)
		craft_vehicle_step(spec, &st, &in, ground_probe, NULL, 0.05);
	g_assert_cmpfloat(st.pos[1], ==, 64.0);
	/* nor off Mars with an empty tank */
	st.pos[2] = CRAFT_MARS_ORIGIN_Z;
	st.fuel = 0.0;
	for (i = 0; i < 40; i++)
		craft_vehicle_step(spec, &st, &in, ground_probe, NULL, 0.05);
	g_assert_cmpfloat(st.pos[1], ==, 64.0);

	/* the ground still loading: it hangs over it, unhurt */
	memset(&in, 0, sizeof(in));
	st.pos[1] = 140.0;
	st.vy = -20.0;
	st.on_ground = FALSE;
	for (i = 0; i < 100; i++)
	{
		craft_vehicle_step(spec, &st, &in, ground_probe, GINT_TO_POINTER(128), 0.05);
		g_assert_cmpfloat(st.crash, ==, 0.0);
	}
	g_assert_cmpfloat(st.pos[1], >=, 128.0);
	g_assert_false(st.on_ground);
}

/* Mars is the same whichever chunk is made first, and level enough
 * somewhere to land on */
static void
test_terrain(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, &error);
	g_autoptr(CraftMars) one = craft_mars_new(reg, 7);
	g_autoptr(CraftMars) two = craft_mars_new(reg, 7);
	g_autoptr(CraftMars) other = craft_mars_new(reg, 8);
	guint lands = 0;
	guint differ = 0;
	gint i;

	g_assert_no_error(error);
	for (i = 0; i < 60000; i++)
	{
		gint x = (gint)(((gint64)i * 7919) % 16000) - 8000;
		gint z = (gint)(((gint64)i * 104729) % 16000) - 8000;
		CraftMarsLand land;
		gint h = craft_mars_surface_height(one, x, z, &land);

		g_assert_cmpint(h, >, 8);
		g_assert_cmpint(h, <, 400);
		lands |= 1u << land;
		differ += h != craft_mars_surface_height(other, x, z, NULL);
	}
	for (i = 59999; i >= 0; i -= 7)
	{
		gint x = (gint)(((gint64)i * 7919) % 16000) - 8000;
		gint z = (gint)(((gint64)i * 104729) % 16000) - 8000;

		g_assert_cmpint(craft_mars_surface_height(two, x, z, NULL), ==, craft_mars_surface_height(one, x, z, NULL));
	}
	g_assert_cmpuint(differ, >, 30000);
	/* plains, dunes, canyons, rivers and volcanoes at least (the ice is far off) */
	g_assert_cmpuint(lands & 0x1fu, ==, 0x1fu);
}

/* the chest a lander's load comes from: the one in engineering */
static void
engineering_chest(
	World *w,
	gint  *out
){
	gint x;
	gint z;
	gint reactor[3];

	g_assert_true(find_block(w, "ship_reactor", reactor));
	for (z = reactor[2] - 8; z < reactor[2] + 8; z++)
		for (x = SHIP_X; x < SHIP_X + 7; x++)
			if (bot_block(w->bot, x, SHIP_Y + 1, z) == (gint)ITEM("chest"))
			{
				out[0] = x;
				out[1] = SHIP_Y + 1;
				out[2] = z;
			}
	g_assert_cmpint(bot_block(w->bot, out[0], out[1], out[2]), ==, (gint)ITEM("chest"));
}

/* what ships.yaml says after a save */
static gchar *
ships_text(
	World *w
){
	g_autofree gchar *path = g_build_filename(w->dir, "ships.yaml", NULL);
	gchar *text = NULL;

	command(w, "/save");
	bot_pump(w->bot, 1000);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	return text;
}

/* how many of @item lie in the open window */
static guint
in_window(
	Bot     *b,
	guint16  item
){
	guint n = 0;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(b->container); i++)
		n += (b->container[i].item == item) ? b->container[i].count : 0;
	return n;
}

/* flies the lander ridden with the client's own physics, @up seconds of
 * engine first, then as the guidance says, until @end holds */
#define FLY(w, up, seconds, end) \
	G_STMT_START { \
		CraftVehicleState st_; \
		guint i_; \
		memset(&st_, 0, sizeof(st_)); \
		memcpy(st_.pos, (w)->bot->mount_pos, sizeof(st_.pos)); \
		st_.fuel = spec->tank; \
		for (i_ = 0; i_ < (seconds) * 20 && !(end); i_++) \
		{ \
			CraftVehicleInput in_; \
			memset(&in_, 0, sizeof(in_)); \
			if (i_ < (guint)(up) * 20u) \
				in_.lift = 1.0; \
			else \
				craft_vehicle_lander_guide(spec, &st_, site_probe, w, &in_); \
			craft_vehicle_step(spec, &st_, &in_, site_probe, w, 0.05); \
			bot_send((w)->bot, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", (w)->bot->mount_id, \
			                                           st_.pos[0], st_.pos[1], st_.pos[2], 0.0, st_.crash)); \
			bot_pump((w)->bot, 50); \
		} \
		g_assert_true(end); \
	} G_STMT_END

/* the ground the bot was sent */
static void
site_probe(
	gint              x,
	gint              y,
	gint              z,
	CraftVehicleCell *out,
	gpointer          data
){
	World *w = data;
	gint top = craft_world_generator_surface_height(w->server->generator, x, z);

	memset(out, 0, sizeof(*out));
	out->grip = 0.8;
	out->speed = 1.0;
	out->solid = y <= top;
}

/* down with a load, over a restart in the middle, and up again: nothing is
 * lost and nothing is there twice */
static void
test_landing(
	World         *w,
	gconstpointer  data
){
	g_autoptr(CraftVehicleTable) table = craft_vehicle_table_load(NULL, NULL);
	const CraftVehicleSpec *spec = craft_vehicle_table_lookup(table, "mars_lander");
	Bot *b;
	gint chest[3];
	guint id;
	guint n;

	(void)data;
	board(w);
	b = w->bot;
	command(w, "/gamemode creative Hero");
	/* under way the helm lets nobody off */
	command(w, "/ship land");
	WAIT_FOR(w, 10, bot_chat_contains(b, "No lander is ready."));
	command(w, "/ship skip 9999");
	WAIT_FOR(w, 20, bot_chat_contains(b, "In orbit of Mars!"));
	engineering_chest(w, chest);
	command(w, "/put %d %d %d steel_ingot 37 0", chest[0], chest[1], chest[2]);
	/* (0.97) one who has chosen to see one chunk up and down still gets the
	 * ground far below: without it their display cannot tell the height */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VIEW_DISTANCE, "(uu)", 2u, 1u));
	command(w, "/ship land");
	WAIT_FOR(w, 30, bot_chat_contains(b, "with 1 load aboard"));
	WAIT_FOR(w, 30, b->mount_id != 0 && b->mount_driver);
	WAIT_FOR(w, 10, bot_block(b, (gint)floor(b->mount_pos[0]), (gint)floor(b->mount_pos[1]) - 90, (gint)floor(b->mount_pos[2])) >= 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VIEW_DISTANCE, "(uu)", 8u, 4u));
	g_assert_cmpint(craft_dimension_at(b->mount_pos[0], b->mount_pos[2]), ==, CRAFT_DIMENSION_MARS);

	/* stepping out in the air: no */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0u));
	bot_pump(b, 500);
	g_assert_cmpuint(b->mount_id, !=, 0);
	{
		g_autofree gchar *text = ships_text(w);

		g_assert_nonnull(strstr(text, "landers: 5"));
		g_assert_null(strstr(text, "steel_ingot"));
	}

	/* the game ends in the air: the lander comes down by itself, the pilot is
	 * on the ground beside it, alive */
	command(w, "/gamemode survival Hero");
	again(w);
	b = w->bot;
	g_assert_false(b->dead);
	command(w, "/gamemode creative Hero");
	bot_pump(b, 1000);
	command(w, "/ride mars_lander");
	WAIT_FOR(w, 10, b->mount_id != 0);
	id = b->mount_id;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0u));
	WAIT_FOR(w, 10, b->mount_id == 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, TRUE));
	WAIT_FOR(w, 10, in_window(b, ITEM("steel_ingot")) == 37);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));

	/* up: past the height where the ship waits */
	command(w, "/ride mars_lander");
	WAIT_FOR(w, 10, b->mount_id != 0);
	command(w, "/fuel");
	n = b->mounts;
	FLY(w, 60, 60, craft_dimension_at(b->teleported[0], b->teleported[2]) == CRAFT_DIMENSION_TRANSIT);
	g_assert_cmpuint(b->mounts, >, n);
	WAIT_FOR(w, 30, bot_block(b, SHIP_X + 3, SHIP_Y, SHIP_Z + 9) == (gint)ITEM("ship_floor"));
	bot_pump(b, 3000);
	{
		g_autofree gchar *text = ships_text(w);

		g_assert_nonnull(strstr(text, "landers: 6"));
		/* stowed, not still in the hold */
		g_assert_null(strstr(text, "steel_ingot"));
	}
	/* one chest or another has all of it, once */
	{
		guint found = 0;
		guint boxes = 0;
		gint x;
		gint y;
		gint z;

		for (z = SHIP_Z; z < SHIP_Z + 40; z++)
			for (y = SHIP_Y + 1; y < SHIP_Y + 5; y++)
				for (x = SHIP_X; x < SHIP_X + 7; x++)
				{
					const gint at[3] = { x, y, z };
					guint before = b->container_updates;

					if (bot_block(b, x, y, z) != (gint)ITEM("chest"))
						continue;
					use(w, at);
					BOT_WAIT(b, b->container_updates > before && g_strcmp0(b->container_kind, "chest") == 0);
					boxes++;
					found += in_window(b, ITEM("steel_ingot"));
					bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
					bot_pump(b, 200);
				}
		g_test_message("%u chests", boxes);
		g_assert_cmpuint(found, ==, 37);
	}
}

/* (0.89) what there is to watch: whoever flies by hand sees the lander once it
 * stands, whoever has the autopilot fly sees it come down; not a hop, and not
 * a landing that hurt */
static void
test_watched(
	World         *w,
	gconstpointer  data
){
	g_autoptr(CraftVehicleTable) table = craft_vehicle_table_load(NULL, NULL);
	const CraftVehicleSpec *spec = craft_vehicle_table_lookup(table, "mars_lander");
	Bot *b;
	gint x;
	gint y;
	gint z;
	guint up = 0;

	(void)data;
	board(w);
	b = w->bot;
	command(w, "/gamemode creative Hero");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CUTSCENE_STATE, "(u)", (guint)CRAFT_CUTSCENE_STATE_ON));
	command(w, "/ship skip 9999");
	WAIT_FOR(w, 20, bot_chat_contains(b, "In orbit of Mars!"));
	command(w, "/ship land");
	WAIT_FOR(w, 30, b->mount_id != 0 && b->mount_driver);
	bot_pump(b, 500);
	x = (gint)floor(b->mount_pos[0]);
	z = (gint)floor(b->mount_pos[2]);
	y = craft_world_generator_surface_height(w->server->generator, x, z);
	/* nothing in the air: a pilot needs their eyes */
	g_test_message("down from %.1f to %d", b->mount_pos[1], y);
	FLY(w, up, 40, b->scenes > 0 || st_.on_ground);
	WAIT_FOR(w, 5, b->scenes == 1);
	g_assert_cmpstr(b->scene, ==, "mars_touchdown");
	g_assert_cmpuint(b->scene_entity, ==, b->mount_id);
	g_assert_cmpfloat(fabs(b->scene_at[1] - y), <, 6.0);
	/* a hop is no landing */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0u));
	WAIT_FOR(w, 10, b->mount_id == 0);
	command(w, "/tp %d %d %d", x + 20, y + 14, z);
	command(w, "/summon mars_lander %d %d %d", x + 20, y + 12, z);
	command(w, "/ride mars_lander 1");
	WAIT_FOR(w, 10, b->mount_id != 0);
	bot_pump(b, 6000);
	g_assert_cmpuint(b->scenes, ==, 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0u));
	WAIT_FOR(w, 10, b->mount_id == 0);
	/* from high up, with nobody at the stick */
	command(w, "/tp %d %d %d", x + 40, y + 62, z);
	command(w, "/summon mars_lander %d %d %d", x + 40, y + 60, z);
	command(w, "/ride mars_lander 1");
	WAIT_FOR(w, 10, b->mount_id != 0 && !b->mount_driver);
	WAIT_FOR(w, 20, b->scenes == 2);
	g_assert_cmpstr(b->scene, ==, "mars_landing");
	/* the place is the ground, told while it is still high over it */
	g_assert_cmpfloat(fabs(b->scene_at[1] - craft_world_generator_surface_height(w->server->generator, x + 40, z) - 1.0), <, 3.0);
	/* and not once more when it stands */
	bot_pump(b, 12000);
	g_assert_cmpuint(b->scenes, ==, 2);
}

/* a lander dropped like a stone: its pilot is hurt whatever the client says */
static void
test_hard(
	World         *w,
	gconstpointer  data
){
	g_autoptr(CraftVehicleTable) table = craft_vehicle_table_load(NULL, NULL);
	const CraftVehicleSpec *spec = craft_vehicle_table_lookup(table, "mars_lander");
	Bot *b;
	CraftVehicleState st;
	CraftVehicleInput in;
	guint i;

	(void)data;
	memset(&st, 0, sizeof(st));
	memset(&in, 0, sizeof(in));
	board(w);
	b = w->bot;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CUTSCENE_STATE, "(u)", (guint)CRAFT_CUTSCENE_STATE_ON));
	command(w, "/ship skip 9999");
	WAIT_FOR(w, 20, bot_chat_contains(b, "In orbit of Mars!"));
	command(w, "/ship land");
	WAIT_FOR(w, 30, b->mount_id != 0 && b->mount_driver);
	bot_pump(b, 500);
	memcpy(st.pos, b->mount_pos, sizeof(st.pos));
	st.fuel = spec->tank;
	for (i = 0; i < 20 * 20 && !st.on_ground; i++)
	{
		/* (braking at the very end would be a landing; this one never does) */
		craft_vehicle_step(spec, &st, &in, site_probe, w, 0.05);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", b->mount_id, st.pos[0], st.pos[1], st.pos[2], 0.0, 0.0));
		bot_pump(b, 50);
	}
	WAIT_FOR(w, 5, bot_chat_contains(b, "That was no landing."));
	g_assert_true(b->dead || b->health < 10.0);
	/* (0.89) nor one to look at */
	g_assert_cmpuint(b->scenes, ==, 0);
	/* (0.97) and the way there is not lost with it: they wake aboard the ship, which
	 * has landers left */
	if (!b->dead)
		command(w, "/kill Hero");
	WAIT_FOR(w, 10, b->dead);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	WAIT_FOR(w, 10, !b->dead);
	WAIT_FOR(w, 10, craft_dimension_at(b->teleported[0], b->teleported[2]) == CRAFT_DIMENSION_TRANSIT);
	/* until the last lander is gone: then it is home, and not a ship nobody gets
	 * off.  (Six there were, one is down) */
	for (i = 0; i < 5; i++)
	{
		command(w, "/ship land");
		WAIT_FOR(w, 30, b->mount_id != 0 && b->mount_driver);
		command(w, "/kill Hero");
		WAIT_FOR(w, 10, b->dead);
		b->teleported[0] = 0.0;
		b->mount_id = 0;
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
		WAIT_FOR(w, 10, !b->dead);
		bot_pump(b, 1500);
		g_assert_cmpint(craft_dimension_at(b->teleported[0], b->teleported[2]), ==, i < 4 ? CRAFT_DIMENSION_TRANSIT : CRAFT_DIMENSION_OVERWORLD);
		/* (a bunk aboard does not hold them there either) */
		if (i == 0)
		{
			gint at[3];

			g_assert_true(find_block(w, "ship_bunk", at));
			use(w, at);
			WAIT_FOR(w, 5, bot_chat_contains(b, "pawn point set"));
		}
	}
}

/* a client that stops dead just over the ground for a moment has not braked:
 * it lands as hard as it fell */
static void
test_hover(
	World         *w,
	gconstpointer  data
){
	g_autoptr(CraftVehicleTable) table = craft_vehicle_table_load(NULL, NULL);
	const CraftVehicleSpec *spec = craft_vehicle_table_lookup(table, "mars_lander");
	Bot *b;
	CraftVehicleState st;
	CraftVehicleInput in;
	guint i;

	(void)data;
	memset(&st, 0, sizeof(st));
	memset(&in, 0, sizeof(in));
	board(w);
	b = w->bot;
	command(w, "/ship skip 9999");
	WAIT_FOR(w, 20, bot_chat_contains(b, "In orbit of Mars!"));
	command(w, "/ship land");
	WAIT_FOR(w, 30, b->mount_id != 0 && b->mount_driver);
	bot_pump(b, 500);
	memcpy(st.pos, b->mount_pos, sizeof(st.pos));
	st.fuel = spec->tank;
	for (i = 0; i < 20 * 20 && !st.on_ground; i++)
	{
		gdouble was = st.pos[1];

		craft_vehicle_step(spec, &st, &in, site_probe, w, 0.05);
		if (st.on_ground)
		{
			guint k;

			for (k = 0; k < 6; k++)
			{
				bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", b->mount_id, st.pos[0], was, st.pos[2], 0.0, 0.0));
				bot_pump(b, 50);
			}
		}
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", b->mount_id, st.pos[0], st.pos[1], st.pos[2], 0.0, 0.0));
		bot_pump(b, 50);
	}
	WAIT_FOR(w, 5, bot_chat_contains(b, "That was no landing."));
}

/* a client that never falls: once the tank is empty its lander does */
static void
test_empty(
	World         *w,
	gconstpointer  data
){
	Bot *b;
	gdouble at[3];
	guint id;
	guint i;

	(void)data;
	board(w);
	b = w->bot;
	command(w, "/ship skip 9999");
	WAIT_FOR(w, 20, bot_chat_contains(b, "In orbit of Mars!"));
	command(w, "/ship land");
	WAIT_FOR(w, 30, b->mount_id != 0 && b->mount_driver);
	bot_pump(b, 500);
	id = b->mount_id;
	memcpy(at, b->mount_pos, sizeof(at));
	for (i = 0; i < 90 * 20 && !bot_chat_contains(b, "That was no landing."); i++)
	{
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", id, at[0], at[1], at[2], 0.0, 0.0));
		bot_pump(b, 50);
	}
	g_assert_true(bot_chat_contains(b, "That was no landing."));
	/* not at once: it had a tank to burn first */
	g_assert_cmpuint(i, >, 100);
}

/* home: only through a window, on the helium-3 aboard; the next trip needs
 * more, and it is burnt once */
static void
test_home(
	World         *w,
	gconstpointer  data
){
	Bot *b;
	gint helm[3];
	gint chest[3];

	(void)data;
	board(w);
	b = w->bot;
	command(w, "/gamemode creative Hero");
	command(w, "/ship skip 9999");
	WAIT_FOR(w, 20, bot_chat_contains(b, "In orbit of Mars!"));
	g_assert_true(find_block(w, "ship_helm", helm));
	engineering_chest(w, chest);

#define PRESS(button) \
	G_STMT_START { \
		use(w, helm); \
		BOT_WAIT(b, g_strcmp0(b->container_kind, "ship_helm") == 0); \
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", button, "")); \
		bot_pump(b, 500); \
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u)); \
	} G_STMT_END

	/* no autopilot until one is fitted */
	PRESS("auto");
	WAIT_FOR(w, 5, bot_chat_contains(b, "No lander is ready."));
	PRESS("fit");
	WAIT_FOR(w, 5, bot_chat_contains(b, "Hold a lander autopilot."));
	PRESS("course");
	WAIT_FOR(w, 5, bot_chat_contains(b, "The launch window is shut"));
	command(w, "/time add 240000");
	PRESS("course");
	WAIT_FOR(w, 5, bot_chat_contains(b, "sets course for the Moon"));
	/* pressed again under way: nothing */
	PRESS("course");
	command(w, "/ship skip 9999");
	WAIT_FOR(w, 20, bot_chat_contains(b, "In orbit of the Moon!"));
	PRESS("course");
	WAIT_FOR(w, 5, bot_chat_contains(b, "put 8 more helium-3 cells"));
	command(w, "/put %d %d %d helium3_cell 9 1", chest[0], chest[1], chest[2]);
	PRESS("course");
	WAIT_FOR(w, 5, bot_chat_contains(b, "sets course for Mars"));
	use(w, chest);
	BOT_WAIT(b, g_strcmp0(b->container_kind, "chest") == 0);
	g_assert_cmpuint(in_window(b, ITEM("helium3_cell")), ==, 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
#undef PRESS
	/* and over the Moon a lander goes to the Moon: checked on the way back */
	{
		g_autofree gchar *text = ships_text(w);

		g_assert_nonnull(strstr(text, "place: mars"));
		g_assert_nonnull(strstr(text, "legs: 1"));
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/crossing/bands", test_bands);
	g_test_add_func("/crossing/borders", test_borders);
	g_test_add_func("/crossing/window", test_window);
	g_test_add_func("/crossing/calm", test_calm);
	g_test_add_func("/crossing/orbit", test_orbit);
	g_test_add_func("/crossing/faults", test_faults);
	g_test_add_func("/crossing/seeds", test_seeds);
	g_test_add_func("/crossing/check", test_check);
	g_test_add_func("/crossing/sections", test_sections);
	g_test_add_func("/crossing/lander", test_lander);
	g_test_add_func("/crossing/terrain", test_terrain);
	g_test_add("/crossing/aboard", World, NULL, world_setup, test_aboard, world_teardown);
	g_test_add("/crossing/hull", World, NULL, world_setup, test_hull, world_teardown);
	g_test_add("/crossing/bunk", World, NULL, world_setup, test_bunk, world_teardown);
	g_test_add("/crossing/lost", World, NULL, world_setup, test_lost, world_teardown);
	g_test_add("/crossing/waits", World, NULL, world_setup, test_waits, world_teardown);
	g_test_add("/crossing/launch", World, NULL, world_setup, test_launch, world_teardown);
	g_test_add("/crossing/landing", World, NULL, world_setup, test_landing, world_teardown);
	g_test_add("/crossing/watched", World, NULL, world_setup, test_watched, world_teardown);
	g_test_add("/crossing/hard", World, NULL, world_setup, test_hard, world_teardown);
	g_test_add("/crossing/hover", World, NULL, world_setup, test_hover, world_teardown);
	g_test_add("/crossing/empty", World, NULL, world_setup, test_empty, world_teardown);
	g_test_add("/crossing/home", World, NULL, world_setup, test_home, world_teardown);
	g_test_add("/crossing/damaged", World, NULL, world_setup, test_damaged, world_teardown);
	return g_test_run();
}
