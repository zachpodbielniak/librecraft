/* test-moon.c - beyond orbit (0.52): the Moon's band of the world, its
 * terrain (pure: the same seed, the same ground; regolith, maria,
 * craters, ice and helium-3), its gravity, and breathing there: no air
 * without a suit, a suit's oxygen running down, life support's air
 * refilling it, the return capsule home
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "../src/server/craft-air.h"
#include "craft-test-bot.h"
#include "server/craft-server-private.h"

#include <math.h>
#include <string.h>

/* ── the band and the terrain (no server) ──────────────────────────── */

static LrgVoxelBlockRegistry *
blocks(void)
{
	g_autoptr(GError) error = NULL;
	LrgVoxelBlockRegistry *reg = craft_blocks_load(NULL, &error);

	g_assert_no_error(error);
	return reg;
}

/* test_band:
 * West of the overworld's border is the Moon: its name, origin, border
 * and gravity (a sixth). */
static void
test_band(void)
{
	g_assert_cmpint(craft_dimension_at(0.0, 0.0), ==, CRAFT_DIMENSION_OVERWORLD);
	g_assert_cmpint(craft_dimension_at(-1048576.0, 0.0), ==, CRAFT_DIMENSION_OVERWORLD);
	g_assert_cmpint(craft_dimension_at(CRAFT_MOON_START_X, 0.0), ==, CRAFT_DIMENSION_MOON);
	g_assert_cmpint(craft_dimension_at(CRAFT_MOON_ORIGIN_X, 0.0), ==, CRAFT_DIMENSION_MOON);
	g_assert_cmpint(craft_dimension_at(CRAFT_DEEP_ORIGIN_X, 0.0), ==, CRAFT_DIMENSION_DEEP);
	g_assert_cmpstr(craft_dimension_to_string(CRAFT_DIMENSION_MOON), ==, "moon");
	g_assert_cmpfloat_with_epsilon(craft_dimension_local_x(CRAFT_MOON_ORIGIN_X + 12.0, 0.0), 12.0, 1e-9);
	g_assert_cmpfloat_with_epsilon(craft_dimension_gravity(CRAFT_DIMENSION_MOON), 1.0 / 6.0, 1e-9);
	g_assert_cmpfloat_with_epsilon(craft_dimension_gravity(CRAFT_DIMENSION_OVERWORLD), 1.0, 1e-9);
	g_assert_cmpint(craft_dimension_border(CRAFT_DIMENSION_MOON, 30000), ==, 7500);
	g_assert_true(craft_dimension_in_border(30000, CRAFT_MOON_ORIGIN_X + 7000.0, 0.0));
	g_assert_false(craft_dimension_in_border(30000, CRAFT_MOON_ORIGIN_X + 8000.0, 0.0));
}

/* test_terrain:
 * Every kind of world has the Moon; across a field of it the ground is
 * regolith or basalt over lunar rock and bedrock, it rises and falls
 * (craters), and somewhere there is ice and helium-3. */
static void
test_terrain(void)
{
	g_autoptr(LrgVoxelBlockRegistry) reg = blocks();
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftWorldGenerator) gen = craft_world_generator_new(reg, "flat", 11, -64, 255, &error);
	guint16 regolith = lrg_voxel_block_registry_lookup(reg, "regolith");
	guint16 basalt = lrg_voxel_block_registry_lookup(reg, "lunar_basalt");
	guint16 rock = lrg_voxel_block_registry_lookup(reg, "lunar_rock");
	guint16 ice = lrg_voxel_block_registry_lookup(reg, "lunar_ice");
	guint16 he3 = lrg_voxel_block_registry_lookup(reg, "helium3_regolith");
	guint16 bedrock = lrg_voxel_block_registry_lookup(reg, "bedrock");
	gint lo = G_MAXINT;
	gint hi = G_MININT;
	guint n_ice = 0;
	guint n_he3 = 0;
	guint n_ground = 0;
	gint cx0 = CRAFT_MOON_ORIGIN_X / CRAFT_CHUNK_SIZE;
	gint a;
	gint b;

	g_assert_no_error(error);
	g_assert_cmpuint(regolith, !=, LRG_VOXEL_AIR);
	g_assert_cmpstr(craft_world_generator_biome_at(gen, CRAFT_MOON_ORIGIN_X + 5, 5), ==, "moon");
	g_assert_true(craft_world_generator_is_land(gen, CRAFT_MOON_ORIGIN_X, 0));
	/* a field of 12 x 12 chunks, the layer the surface is in (y 32..95) */
	for (a = 0; a < 12; a++)
		for (b = 0; b < 12; b++)
		{
			gint cy;

			for (cy = 1; cy <= 2; cy++)
			{
				g_autoptr(LrgVoxelChunk) c = lrg_voxel_chunk_new();
				guint i;

				LRG_VOXEL_GENERATOR_GET_CLASS(gen)->generate_chunk(LRG_VOXEL_GENERATOR(gen), cx0 + a, cy, b, c);
				for (i = 0; i < CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE; i++)
				{
					guint16 id = lrg_voxel_chunk_get(c, i % 32, (i / 32) % 32, i / 1024);

					n_ice += (id == ice);
					n_he3 += (id == he3);
				}
			}
		}
	for (a = 0; a < 384; a += 3)
		for (b = 0; b < 384; b += 3)
		{
			gint x = CRAFT_MOON_ORIGIN_X + a;
			gint h = craft_world_generator_surface_height(gen, x, b);

			lo = MIN(lo, h);
			hi = MAX(hi, h);
		}
	/* the top block of one column, and what is below it */
	{
		gint x = CRAFT_MOON_ORIGIN_X + 7;
		gint z = 9;
		gint h = craft_world_generator_surface_height(gen, x, z);
		g_autoptr(LrgVoxelChunk) top = lrg_voxel_chunk_new();
		g_autoptr(LrgVoxelChunk) low = lrg_voxel_chunk_new();
		guint16 t;

		LRG_VOXEL_GENERATOR_GET_CLASS(gen)->generate_chunk(LRG_VOXEL_GENERATOR(gen), x >> 5, h >> 5, z >> 5, top);
		LRG_VOXEL_GENERATOR_GET_CLASS(gen)->generate_chunk(LRG_VOXEL_GENERATOR(gen), x >> 5, 0, z >> 5, low);
		t = lrg_voxel_chunk_get(top, (guint)(x & 31), (guint)(h & 31), (guint)(z & 31));
		g_assert_true(t == regolith || t == basalt || t == ice || t == he3);
		g_assert_cmpuint(lrg_voxel_chunk_get(low, (guint)(x & 31), 20, (guint)(z & 31)), ==, rock);
		g_assert_cmpuint(lrg_voxel_chunk_get(low, (guint)(x & 31), 1, (guint)(z & 31)), ==, bedrock);
		/* nothing above the ground: no air to hold anything up */
		if ((h & 31) < 31)
			g_assert_cmpuint(lrg_voxel_chunk_get(top, (guint)(x & 31), (guint)((h & 31) + 1), (guint)(z & 31)), ==, LRG_VOXEL_AIR);
		n_ground++;
	}
	g_test_message("moon heights %d..%d, %u ice, %u helium-3", lo, hi, n_ice, n_he3);
	g_assert_cmpint(lo, >=, 40);
	g_assert_cmpint(hi, <=, 90);
	g_assert_cmpint(hi - lo, >=, 8);
	g_assert_cmpuint(n_ice, >, 0);
	g_assert_cmpuint(n_he3, >, 50);
	g_assert_cmpuint(n_ground, ==, 1);
}

/* test_same_seed:
 * The same seed gives the same Moon; another seed another. */
static void
test_same_seed(void)
{
	g_autoptr(LrgVoxelBlockRegistry) reg = blocks();
	g_autoptr(CraftMoon) a = craft_moon_new(reg, 5);
	g_autoptr(CraftMoon) b = craft_moon_new(reg, 5);
	g_autoptr(LrgVoxelChunk) ca = lrg_voxel_chunk_new();
	g_autoptr(LrgVoxelChunk) cb = lrg_voxel_chunk_new();
	gint cx = CRAFT_MOON_ORIGIN_X / CRAFT_CHUNK_SIZE + 3;
	guint diff = 0;
	guint i;

	craft_moon_generate(a, cx, 1, -1, ca);
	craft_moon_generate(b, cx, 1, -1, cb);
	for (i = 0; i < CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE; i++)
		g_assert_cmpuint(lrg_voxel_chunk_get(ca, i % 32, (i / 32) % 32, i / 1024), ==,
		                 lrg_voxel_chunk_get(cb, i % 32, (i / 32) % 32, i / 1024));
	craft_moon_set_seed(b, 6);
	lrg_voxel_chunk_fill(cb, LRG_VOXEL_AIR);
	craft_moon_generate(b, cx, 1, -1, cb);
	for (i = 0; i < CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE; i++)
		diff += lrg_voxel_chunk_get(ca, i % 32, (i / 32) % 32, i / 1024) != lrg_voxel_chunk_get(cb, i % 32, (i / 32) % 32, i / 1024);
	g_assert_cmpuint(diff, >, 100);
}

/* test_vehicle_gravity:
 * The lunar rover is a land vehicle in the table. */
static void
test_vehicle_gravity(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftVehicleTable) table = craft_vehicle_table_load(NULL, &error);
	const CraftVehicleSpec *rover;

	g_assert_no_error(error);
	rover = craft_vehicle_table_lookup(table, "lunar_rover");
	g_assert_nonnull(rover);
	g_assert_cmpstr(rover->label, ==, "Lunar rover");
}

/* ── breathing (a server) ──────────────────────────────────────────── */

typedef struct
{
	gchar             *dir;
	CraftConfig       *config;
	CraftServer       *server;
	CraftItemRegistry *items;
	LrgVoxelBlockRegistry *blocks;
	Bot               *bot;
} World;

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

#define ITEM(name) craft_item_registry_lookup(w->items, (name))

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

#define WAIT_FOR(w, seconds, cond) \
	G_STMT_START { \
		guint _n; \
		for (_n = 0; _n < (guint)((seconds) * 40) && !(cond); _n++) \
			bot_pump((w)->bot, 25); \
		g_assert_true(cond); \
	} G_STMT_END

/* the bot's inventory slot holding @item, -1 */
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

/* sends the bot to the Moon at (x, z) from its origin, standing on the ground */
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

/* (0.97) the prospector on the Moon: a single block at odd places is found (ice
 * lies there in one layer, helium-3 in single blocks), and nearest means
 * nearest.  And /give says what is wrong with a name */
static void
test_prospector(
	World         *w,
	gconstpointer  data
){
	gint y;
	gint x = CRAFT_MOON_ORIGIN_X + 4;

	(void)data;
	y = to_moon(w, 4, 4);
	command(w, "/fill %d %d %d %d %d %d lunar_ice", x + 3, y - 1, 5, x + 3, y - 1, 5);
	command(w, "/fill %d %d %d %d %d %d helium3_regolith", x, y - 2, 4, x, y - 2, 4);
	command(w, "/give Hero prospector 1");
	BOT_WAIT(w->bot, slot_with(w->bot, ITEM("prospector")) >= 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_with(w->bot, ITEM("prospector"))));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Ice 3 blocks east, at your level."));
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Helium-3 right below you, 2 blocks down."));
	command(w, "/give Hero half_rack 1");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "No item is called half_rack. Like it: rack_half"));
	command(w, "/give Nobody stick 1");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Nobody called Nobody is here."));
}

/* ── the map of rooms, on a world of its own ─────────────────────────── */

/* 32 x 32 x 32: '#' keeps air in, '.' does not */
typedef struct
{
	gchar  cells[32][32][32];
	guint  vents;
	gint   leak[3];
	guint  probes;
	gboolean away;  /* nothing is loaded */
} Little;

static CraftAirCell
little_probe(
	gint     x,
	gint     y,
	gint     z,
	gpointer data
){
	Little *l = data;
	gint i;

	l->probes++;
	if (l->away || x < 0 || y < 0 || z < 0 || x > 31 || y > 31 || z > 31)
		return CRAFT_AIR_UNLOADED;
	if (l->cells[y][z][x] == '#')
		return CRAFT_AIR_TIGHT;
	for (i = y + 1; i < 32; i++)
		if (l->cells[i][z][x] == '#')
			return CRAFT_AIR_OPEN;
	return CRAFT_AIR_SKY;
}

static void
little_vent(
	const gint *leak,
	gdouble     pressure,
	gpointer    data
){
	Little *l = data;

	(void)pressure;
	l->vents++;
	memcpy(l->leak, leak, sizeof(l->leak));
}

/* a box of walls from a to b, hollow */
static void
little_box(
	Little *l,
	gint    x0,
	gint    y0,
	gint    z0,
	gint    x1,
	gint    y1,
	gint    z1
){
	gint x;
	gint y;
	gint z;

	for (y = y0; y <= y1; y++)
		for (z = z0; z <= z1; z++)
			for (x = x0; x <= x1; x++)
				l->cells[y][z][x] = (x == x0 || x == x1 || y == y0 || y == y1 || z == z0 || z == z1) ? '#' : '.';
}

static void
little_set(
	Little      *l,
	CraftAirMap *map,
	gint         x,
	gint         y,
	gint         z,
	gchar        what
){
	l->cells[y][z][x] = what;
	craft_air_map_changed(map, x, y, z);
	craft_air_map_settle(map, little_probe, l);
}

static Little *
little_new(void)
{
	Little *l = g_new0(Little, 1);
	gint x;
	gint z;

	memset(l->cells, '.', sizeof(l->cells));
	for (x = 0; x < 32; x++)
		for (z = 0; z < 32; z++)
			l->cells[0][z][x] = '#';
	return l;
}

/* a room fills, leaks where the hole is, holds when mended; a door
 * between two evens them out, and an airlock's outer door costs only the
 * chamber's air */
static void
test_rooms(void)
{
	g_autofree Little *l = little_new();
	CraftAirMap *map = craft_air_map_new(500);
	CraftAirReading r;
	guint64 t = 1;
	guint i;

	/* 1. a room of 4 x 3 x 4, a chamber of 1 x 3 x 1 beside it; the unit on the room's floor */
	little_box(l, 4, 1, 4, 9, 5, 9);
	little_box(l, 9, 1, 5, 11, 5, 7);
	l->cells[2][5][5] = '#';
	craft_air_map_feed(map, little_probe, l, 5, 2, 5, 20.0, TRUE, 0.0, &r);
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_SEALED);
	g_assert_cmpuint(r.volume, ==, 47);
	g_assert_cmpfloat(r.pressure, ==, 0.0);
	for (i = 0; i < 4; i++)
	{
		craft_air_map_breathe(map, little_probe, l, t++, little_vent);
		craft_air_map_feed(map, little_probe, l, 5, 2, 5, 20.0, FALSE, 0.0, &r);
	}
	g_assert_cmpfloat_with_epsilon(r.pressure, 1.0, 1e-9);
	g_assert_false(craft_air_map_at(map, 10, 2, 6, 0.0, &r));
	/* the same second twice counts once */
	g_assert_true(craft_air_map_at(map, 6, 2, 6, 4.7, &r));
	g_assert_cmpfloat_with_epsilon(r.pressure, 0.9, 1e-9);

	/* 2. the inner door opens: 47 cells' air over 51 (the doorway's and the chamber's) */
	little_set(l, map, 9, 2, 6, '.');
	g_assert_true(craft_air_map_at(map, 10, 2, 6, 0.0, &r));
	g_assert_cmpuint(r.volume, ==, 51);
	g_assert_cmpfloat_with_epsilon(r.pressure, 0.9 * 47.0 / 51.0, 1e-9);
	/* and shuts: both keep what they have */
	little_set(l, map, 9, 2, 6, '#');
	g_assert_cmpuint(craft_air_map_count(map), ==, 2);
	g_assert_true(craft_air_map_at(map, 6, 2, 6, 0.0, &r));
	g_assert_cmpuint(r.volume, ==, 47);
	g_assert_cmpfloat_with_epsilon(r.pressure, 0.9 * 47.0 / 51.0, 1e-9);

	/* 3. the outer door: the chamber empties, the room does not */
	little_set(l, map, 11, 2, 6, '.');
	g_assert_true(craft_air_map_at(map, 10, 2, 6, 0.0, &r));
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_LEAKING);
	for (i = 0; i < 6; i++)
		craft_air_map_breathe(map, little_probe, l, t++, little_vent);
	g_assert_false(craft_air_map_at(map, 10, 2, 6, 0.0, &r));
	g_assert_true(craft_air_map_at(map, 6, 2, 6, 0.0, &r));
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_SEALED);
	g_assert_cmpfloat(r.pressure, >, 0.8);
	g_assert_cmpuint(l->vents, >, 0);
	g_assert_cmpint(l->leak[0], ==, 11);
	g_assert_cmpint(l->leak[1], ==, 2);
	g_assert_cmpint(l->leak[2], ==, 6);
	little_set(l, map, 11, 2, 6, '#');

	/* 4. a hole in the roof is found from the floor; mended in time, what is left stays */
	little_set(l, map, 7, 5, 7, '.');
	g_assert_true(craft_air_map_at(map, 6, 2, 6, 0.0, &r));
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_LEAKING);
	g_assert_true(r.leak_known);
	g_assert_cmpint(r.leak[0], ==, 7);
	g_assert_cmpint(r.leak[1], ==, 5);
	g_assert_cmpint(r.leak[2], ==, 7);
	craft_air_map_breathe(map, little_probe, l, t++, little_vent);
	craft_air_map_feed(map, little_probe, l, 5, 2, 5, 20.0, TRUE, 0.0, &r);
	little_set(l, map, 7, 5, 7, '#');
	g_assert_true(craft_air_map_at(map, 6, 2, 6, 0.0, &r));
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_SEALED);
	g_assert_cmpfloat(r.pressure, >, 0.5);
	g_assert_cmpfloat(r.pressure, <, 0.7);

	/* 5. left open it is forgotten, and the unit says where the hole is */
	little_set(l, map, 7, 5, 7, '.');
	for (i = 0; i < 6; i++)
		craft_air_map_breathe(map, little_probe, l, t++, little_vent);
	g_assert_cmpuint(craft_air_map_count(map), ==, 0);
	craft_air_map_feed(map, little_probe, l, 5, 2, 5, 20.0, TRUE, 0.0, &r);
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_LEAKING);
	g_assert_cmpint(r.leak[1], ==, 5);
	g_assert_cmpuint(craft_air_map_count(map), ==, 0);
	craft_air_map_free(map);
}

/* a thick wall breached and mended on its outside; a room gone vacuum
 * opened to the sky without a search for each of its cells; the searches a
 * second allows; a room nobody has loaded */
static void
test_rooms_more(void)
{
	g_autofree Little *l = little_new();
	CraftAirMap *map = craft_air_map_new(2000);
	CraftAirReading r;
	guint64 t = 1;
	guint before;
	guint i;
	gint y;

	/* 1. a roof two thick, holed through at once, mended on top */
	little_box(l, 2, 1, 2, 12, 5, 12);
	for (i = 2; i <= 12; i++)
		for (y = 2; y <= 12; y++)
			l->cells[6][i][y] = '#';
	l->cells[2][3][3] = '#';
	craft_air_map_clock(map, t);
	craft_air_map_feed(map, little_probe, l, 3, 2, 3, 0.0, TRUE, 1e9, &r);
	g_assert_cmpfloat(r.pressure, ==, 1.0);
	l->cells[5][8][8] = l->cells[6][8][8] = '.';
	craft_air_map_changed(map, 8, 5, 8);
	craft_air_map_changed(map, 8, 6, 8);
	craft_air_map_settle(map, little_probe, l);
	craft_air_map_breathe(map, little_probe, l, t++, little_vent);
	little_set(l, map, 8, 6, 8, '#');
	g_assert_true(craft_air_map_at(map, 6, 2, 6, 0.0, &r));
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_SEALED);
	g_assert_cmpfloat(r.pressure, >, 0.5);

	/* 2. empty it, open it: gone at the first look */
	(void)craft_air_map_at(map, 6, 2, 6, 1e9, &r);
	l->probes = 0;
	little_set(l, map, 8, 6, 8, '.');
	g_assert_cmpuint(craft_air_map_count(map), ==, 0);
	g_assert_cmpuint(l->probes, <, 10000);

	/* 3. machines out in the open under a roof: the searches of a second end */
	map = (craft_air_map_free(map), craft_air_map_new(100));
	little_set(l, map, 8, 6, 8, '#');
	craft_air_map_clock(map, ++t);
	for (i = 0; i < 100; i++)
		craft_air_map_feed(map, little_probe, l, 3, 2, 3, 20.0, TRUE, 0.0, &r);
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_NONE);
	before = l->probes;
	craft_air_map_feed(map, little_probe, l, 3, 2, 3, 20.0, TRUE, 0.0, &r);
	g_assert_cmpuint(l->probes, ==, before);
	craft_air_map_clock(map, ++t);
	craft_air_map_feed(map, little_probe, l, 3, 2, 3, 20.0, TRUE, 0.0, &r);
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_TOO_BIG);
	craft_air_map_free(map);

	/* 4. nobody has it loaded: kept a while, then forgotten */
	map = craft_air_map_new(2000);
	craft_air_map_clock(map, ++t);
	craft_air_map_feed(map, little_probe, l, 3, 2, 3, 20.0, TRUE, 0.0, &r);
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_SEALED);
	craft_air_map_breathe(map, little_probe, l, ++t, little_vent);
	l->away = TRUE;
	craft_air_map_changed(map, 8, 6, 8);
	craft_air_map_settle(map, little_probe, l);
	craft_air_map_breathe(map, little_probe, l, t + 5, little_vent);
	g_assert_cmpuint(craft_air_map_count(map), ==, 1);
	craft_air_map_breathe(map, little_probe, l, t + 11, little_vent);
	g_assert_cmpuint(craft_air_map_count(map), ==, 0);
	craft_air_map_free(map);
}

/* Regression (0.74, CWE-835): a hole over a passage one block wide parts
 * it, and both ends reach the cell under the hole: that must end, with no
 * more air than there was.  Then a whole row of roof at once */
static void
test_rooms_parted(void)
{
	g_autofree Little *l = little_new();
	CraftAirMap *map = craft_air_map_new(500);
	CraftAirReading r;
	CraftAirReading q;
	guint64 t = 1;
	gint x;

	/* 1. a passage 7 long, 1 wide and 1 high, full of air, the unit at its end */
	little_box(l, 2, 1, 4, 11, 3, 6);
	l->cells[2][5][3] = '#';
	craft_air_map_clock(map, t);
	craft_air_map_feed(map, little_probe, l, 3, 2, 5, 0.0, TRUE, 1e9, &r);
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_SEALED);
	g_assert_cmpuint(r.volume, ==, 7);
	little_set(l, map, 7, 3, 5, '.');
	g_assert_cmpuint(craft_air_map_count(map), ==, 2);
	g_assert_false(craft_air_map_at(map, 7, 2, 5, 0.0, &r));
	g_assert_true(craft_air_map_at(map, 4, 2, 5, 0.0, &r));
	g_assert_true(craft_air_map_at(map, 10, 2, 5, 0.0, &q));
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_LEAKING);
	g_assert_cmpint(q.state, ==, CRAFT_AIR_STATE_LEAKING);
	g_assert_cmpuint(r.volume + q.volume, ==, 6);
	g_assert_cmpfloat(r.pressure * r.volume + q.pressure * q.volume, <=, 7.0 + 1e-9);

	/* 2. mended: one room again, with what is left */
	craft_air_map_breathe(map, little_probe, l, t++, little_vent);
	little_set(l, map, 7, 3, 5, '#');
	craft_air_map_breathe(map, little_probe, l, ++t, little_vent);
	craft_air_map_settle(map, little_probe, l);
	g_assert_true(craft_air_map_at(map, 4, 2, 5, 0.0, &r));
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_SEALED);
	g_assert_cmpuint(craft_air_map_count(map), ==, 1);
	g_assert_cmpuint(r.volume, ==, 7);
	craft_air_map_free(map);

	/* 3. every other block of the roof goes in one blast: nothing but holes and what is between them */
	map = craft_air_map_new(500);
	craft_air_map_clock(map, ++t);
	craft_air_map_feed(map, little_probe, l, 3, 2, 5, 0.0, TRUE, 1e9, &r);
	l->probes = 0;
	for (x = 4; x <= 10; x += 2)
	{
		l->cells[3][5][x] = '.';
		craft_air_map_changed(map, x, 3, 5);
	}
	craft_air_map_settle(map, little_probe, l);
	g_assert_cmpuint(craft_air_map_count(map), ==, 3);
	g_assert_cmpuint(l->probes, <, 5000);

	/* 4. a unit walled in on every side says so, and does not go on about the room it had */
	little_set(l, map, 4, 2, 5, '#');
	craft_air_map_clock(map, ++t);
	craft_air_map_feed(map, little_probe, l, 3, 2, 5, 0.0, TRUE, 0.0, &r);
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_WALLED);
	craft_air_map_free(map);
}

/* a wall through a room; one too big; one that is not all loaded; one
 * found with the air it was saved with */
static void
test_rooms_edges(void)
{
	g_autofree Little *l = little_new();
	CraftAirMap *map = craft_air_map_new(500);
	CraftAirReading r;
	gint y;
	gint z;

	/* saved half full */
	little_box(l, 4, 1, 4, 10, 5, 8);
	l->cells[2][5][5] = '#';
	craft_air_map_feed(map, little_probe, l, 5, 2, 5, 0.0, TRUE, 22.0, &r);
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_SEALED);
	g_assert_cmpfloat_with_epsilon(r.pressure, 0.5, 1e-9);
	/* split by a wall, both halves hold */
	for (y = 2; y < 5; y++)
		for (z = 5; z < 8; z++)
		{
			l->cells[y][z][7] = '#';
			craft_air_map_changed(map, 7, y, z);
		}
	craft_air_map_settle(map, little_probe, l);
	g_assert_cmpuint(craft_air_map_count(map), ==, 2);
	g_assert_true(craft_air_map_at(map, 9, 3, 6, 0.0, &r));
	g_assert_cmpuint(r.volume, ==, 18);
	g_assert_cmpfloat_with_epsilon(r.pressure, 0.5, 1e-9);
	craft_air_map_free(map);

	/* 14 x 3 x 14 is over 500 */
	map = craft_air_map_new(500);
	little_box(l, 1, 1, 1, 16, 5, 16);
	l->cells[2][3][3] = '#';
	craft_air_map_feed(map, little_probe, l, 3, 2, 3, 20.0, TRUE, 1.0, &r);
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_TOO_BIG);
	g_assert_cmpuint(craft_air_map_count(map), ==, 0);

	/* a tunnel running out of what is loaded: no air before the rest is seen */
	little_box(l, 1, 1, 20, 31, 4, 23);
	for (y = 2; y < 4; y++)
		for (z = 21; z < 23; z++)
			l->cells[y][z][31] = '.';
	for (z = 20; z < 24; z++)
		l->cells[4][z][31] = '#';
	l->cells[2][21][4] = '#';
	craft_air_map_feed(map, little_probe, l, 4, 2, 21, 20.0, TRUE, 1.0, &r);
	g_assert_cmpint(r.state, ==, CRAFT_AIR_STATE_PARTIAL);
	g_assert_cmpuint(craft_air_map_count(map), ==, 0);
	craft_air_map_free(map);
	test_rooms_more();
}

/* what a life support unit keeps of its room: as saved, full for one from
 * before there were rooms, nothing for nonsense */
static void
test_saved_air(void)
{
	const gdouble in[] = { 0.4, 7.0, -1.0, NAN };
	const gdouble out[] = { 0.4, 1.0, 0.0, 0.0 };
	guint i;

	for (i = 0; i <= G_N_ELEMENTS(in); i++)
	{
		g_autoptr(CraftBlockEntity) unit = craft_life_support_new();
		g_autoptr(GVariant) state = NULL;
		g_autoptr(GVariant) again = NULL;
		GVariantDict d;
		gdouble air = -5.0;

		g_variant_dict_init(&d, NULL);
		if (i < G_N_ELEMENTS(in))
			g_variant_dict_insert(&d, "air", "d", in[i]);
		state = g_variant_ref_sink(g_variant_dict_end(&d));
		craft_block_entity_load(unit, state);
		again = craft_block_entity_save(unit);
		g_assert_true(g_variant_lookup(again, "air", "d", &air));
		g_assert_cmpfloat(air, ==, (i < G_N_ELEMENTS(in)) ? out[i] : 1.0);
	}
}

/* no air and no suit: the gauge says so and the player suffocates; a
 * suit's oxygen runs down; working life support refills it, and gives air
 * once there is a room; a hole lets it out; an airlock door shuts itself;
 * the return capsule takes them home */
static void
test_air(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint y;
	guint before;
	gdouble health;
	gint slot;

	(void)data;
	y = to_moon(w, 4, 4);
	/* 1. nothing to breathe */
	WAIT_FOR(w, 5, b->o2_packets > 0 && !b->o2_suit && !b->o2_air);
	health = b->health;
	WAIT_FOR(w, 5, b->health < health - 1.0);

	/* 2. the suit on: ten minutes of oxygen, running down */
	command(w, "/give Hero space_suit 1");
	BOT_WAIT(b, slot_with(b, ITEM("space_suit")) >= 0);
	slot = slot_with(b, ITEM("space_suit"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->armour[CRAFT_ARMOUR_CHEST].item == ITEM("space_suit"));
	WAIT_FOR(w, 5, b->o2_suit && b->o2_left > 0 && b->o2_left <= 600);
	before = b->o2_left;
	WAIT_FOR(w, 5, b->o2_left < before);
	health = b->health;
	/* no more suffocating (the health stops falling; it may come back) */
	bot_pump(b, 1500);
	g_assert_cmpfloat(b->health, >=, health - 2.0 - 1e-9);

	/* 3. life support on a small generator: the suit fills beside it, but
	 * there is no air before there is a room */
	command(w, "/fill %d %d 4 %d %d 4 small_generator", CRAFT_MOON_ORIGIN_X + 7, y, CRAFT_MOON_ORIGIN_X + 7, y);
	command(w, "/fill %d %d 4 %d %d 4 cable", CRAFT_MOON_ORIGIN_X + 7, y - 1, CRAFT_MOON_ORIGIN_X + 9, y - 1);
	command(w, "/fill %d %d 4 %d %d 4 life_support", CRAFT_MOON_ORIGIN_X + 9, y, CRAFT_MOON_ORIGIN_X + 9, y);
	BOT_WAIT(b, bot_block(b, CRAFT_MOON_ORIGIN_X + 9, y, 4) == (gint)ITEM("life_support"));
	command(w, "/put %d %d 4 gasoline_canister 16", CRAFT_MOON_ORIGIN_X + 7, y);
	bot_pump(b, 1500);
	g_assert_false(b->o2_air);
	/* walls and a roof around it all, an airlock door in the west */
	command(w, "/fill %d %d -1 %d %d -1 habitat_panel", CRAFT_MOON_ORIGIN_X + 2, y - 1, CRAFT_MOON_ORIGIN_X + 11, y + 3);
	command(w, "/fill %d %d 7 %d %d 7 habitat_panel", CRAFT_MOON_ORIGIN_X + 2, y - 1, CRAFT_MOON_ORIGIN_X + 11, y + 3);
	command(w, "/fill %d %d -1 %d %d 7 habitat_panel", CRAFT_MOON_ORIGIN_X + 2, y - 1, CRAFT_MOON_ORIGIN_X + 2, y + 3);
	command(w, "/fill %d %d -1 %d %d 7 habitat_panel", CRAFT_MOON_ORIGIN_X + 11, y - 1, CRAFT_MOON_ORIGIN_X + 11, y + 3);
	command(w, "/fill %d %d -1 %d %d 7 habitat_panel", CRAFT_MOON_ORIGIN_X + 2, y + 3, CRAFT_MOON_ORIGIN_X + 11, y + 3);
	command(w, "/fill %d %d 0 %d %d 6 habitat_panel", CRAFT_MOON_ORIGIN_X + 3, y - 2, CRAFT_MOON_ORIGIN_X + 10, y - 2);
	command(w, "/fill %d %d 4 %d %d 4 airlock_door", CRAFT_MOON_ORIGIN_X + 2, y, CRAFT_MOON_ORIGIN_X + 2, y + 1);
	WAIT_FOR(w, 30, b->o2_air && b->o2_room >= 95);
	g_assert_false(b->o2_leak);
	WAIT_FOR(w, 10, b->o2_left == 600);

	/* a hole in the roof: it leaks, thins out, and is mended */
	command(w, "/fill %d %d 2 %d %d 2 air", CRAFT_MOON_ORIGIN_X + 8, y + 3, CRAFT_MOON_ORIGIN_X + 8, y + 3);
	WAIT_FOR(w, 5, b->o2_leak);
	WAIT_FOR(w, 10, !b->o2_air && b->o2_room == 0);
	command(w, "/fill %d %d 2 %d %d 2 glass", CRAFT_MOON_ORIGIN_X + 8, y + 3, CRAFT_MOON_ORIGIN_X + 8, y + 3);
	WAIT_FOR(w, 30, b->o2_air && b->o2_room >= 95);
	/* 0.82: a pipe or a machine let into the wall fills it, though it is
	 * drawn thinner than a block; a fence does not */
	command(w, "/fill %d %d 2 %d %d 2 pipe", CRAFT_MOON_ORIGIN_X + 8, y + 3, CRAFT_MOON_ORIGIN_X + 8, y + 3);
	command(w, "/fill %d %d 3 %d %d 3 lead_acid_battery", CRAFT_MOON_ORIGIN_X + 8, y + 3, CRAFT_MOON_ORIGIN_X + 8, y + 3);
	bot_pump(b, 4000);
	g_assert_false(b->o2_leak);
	g_assert_cmpuint(b->o2_room, >=, 90);
	command(w, "/fill %d %d 3 %d %d 3 wood_fence", CRAFT_MOON_ORIGIN_X + 8, y + 3, CRAFT_MOON_ORIGIN_X + 8, y + 3);
	WAIT_FOR(w, 10, b->o2_leak);
	command(w, "/fill %d %d 3 %d %d 3 habitat_panel", CRAFT_MOON_ORIGIN_X + 8, y + 3, CRAFT_MOON_ORIGIN_X + 8, y + 3);
	WAIT_FOR(w, 30, b->o2_air && b->o2_room >= 95);

	/* the door, used: open, leaking, and shut again without a hand on it */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", CRAFT_MOON_ORIGIN_X + 2, y, 4));
	BOT_WAIT(b, bot_block(b, CRAFT_MOON_ORIGIN_X + 2, y + 1, 4) == (gint)ITEM("airlock_door_open"));
	WAIT_FOR(w, 5, b->o2_leak);
	WAIT_FOR(w, 20, bot_block(b, CRAFT_MOON_ORIGIN_X + 2, y, 4) == (gint)ITEM("airlock_door") &&
	         bot_block(b, CRAFT_MOON_ORIGIN_X + 2, y + 1, 4) == (gint)ITEM("airlock_door"));
	WAIT_FOR(w, 30, b->o2_air && !b->o2_leak);

	/* 4. a return capsule: home to the world's spawn */
	command(w, "/fill %d %d 2 %d %d 2 return_capsule", CRAFT_MOON_ORIGIN_X + 4, y, CRAFT_MOON_ORIGIN_X + 4, y);
	BOT_WAIT(b, bot_block(b, CRAFT_MOON_ORIGIN_X + 4, y, 2) == (gint)ITEM("return_capsule"));
	before = b->teleports;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", CRAFT_MOON_ORIGIN_X + 4, y, 2));
	WAIT_FOR(w, 10, b->teleports > before);
	g_assert_cmpint(craft_dimension_at(b->teleported[0], b->teleported[2]), ==, CRAFT_DIMENSION_OVERWORLD);
	g_assert_true(bot_chat_contains(b, "Home again."));
	/* 0.79: on the ground, with no portal built for them (flights used to
	 * leave a lit frame and its platform wherever they came down) */
	bot_pump(b, 5000);
	{
		gint at[3] = { (gint)floor(b->teleported[0]), (gint)floor(b->teleported[1]), (gint)floor(b->teleported[2]) };
		gint dx;
		gint dy;
		gint dz;

		g_assert_cmpint(bot_block(b, at[0], at[1] - 1, at[2]), !=, LRG_VOXEL_AIR);
		for (dx = -6; dx <= 6; dx++)
			for (dz = -6; dz <= 6; dz++)
				for (dy = -4; dy <= 6; dy++)
				{
					gint id = bot_block(b, at[0] + dx, at[1] + dy, at[2] + dz);

					g_assert_cmpint(id, !=, (gint)ITEM("portal"));
					g_assert_cmpint(id, !=, (gint)ITEM("portal_frame"));
				}
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/moon/band", test_band);
	g_test_add_func("/moon/terrain", test_terrain);
	g_test_add_func("/moon/same-seed", test_same_seed);
	g_test_add_func("/moon/rover", test_vehicle_gravity);
	g_test_add_func("/moon/rooms", test_rooms);
	g_test_add_func("/moon/rooms-edges", test_rooms_edges);
	g_test_add_func("/moon/rooms-parted", test_rooms_parted);
	g_test_add_func("/moon/saved-air", test_saved_air);
	g_test_add("/moon/prospector", World, NULL, world_setup, test_prospector, world_teardown);
	g_test_add("/moon/air", World, NULL, world_setup, test_air, world_teardown);
	return g_test_run();
}
