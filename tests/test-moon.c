/* test-moon.c - beyond orbit (0.52): the Moon's band of the world, its
 * terrain (pure: the same seed, the same ground; regolith, maria,
 * craters, ice and helium-3), its gravity, and breathing there: no air
 * without a suit, a suit's oxygen running down, life support's air
 * refilling it, the return capsule home
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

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
	g_assert_cmpint(craft_dimension_at(0.0), ==, CRAFT_DIMENSION_OVERWORLD);
	g_assert_cmpint(craft_dimension_at(-1048576.0), ==, CRAFT_DIMENSION_OVERWORLD);
	g_assert_cmpint(craft_dimension_at(CRAFT_MOON_START_X), ==, CRAFT_DIMENSION_MOON);
	g_assert_cmpint(craft_dimension_at(CRAFT_MOON_ORIGIN_X), ==, CRAFT_DIMENSION_MOON);
	g_assert_cmpint(craft_dimension_at(CRAFT_DEEP_ORIGIN_X), ==, CRAFT_DIMENSION_DEEP);
	g_assert_cmpstr(craft_dimension_to_string(CRAFT_DIMENSION_MOON), ==, "moon");
	g_assert_cmpfloat_with_epsilon(craft_dimension_local_x(CRAFT_MOON_ORIGIN_X + 12.0), 12.0, 1e-9);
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

/* no air and no suit: the gauge says so and the player suffocates; a
 * suit's oxygen runs down; working life support gives air and refills it;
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

	/* 3. life support on a small generator: air, and the suit fills */
	command(w, "/fill %d %d 4 %d %d 4 small_generator", CRAFT_MOON_ORIGIN_X + 7, y, CRAFT_MOON_ORIGIN_X + 7, y);
	command(w, "/fill %d %d 4 %d %d 4 cable", CRAFT_MOON_ORIGIN_X + 7, y - 1, CRAFT_MOON_ORIGIN_X + 9, y - 1);
	command(w, "/fill %d %d 4 %d %d 4 life_support", CRAFT_MOON_ORIGIN_X + 9, y, CRAFT_MOON_ORIGIN_X + 9, y);
	BOT_WAIT(b, bot_block(b, CRAFT_MOON_ORIGIN_X + 9, y, 4) == (gint)ITEM("life_support"));
	command(w, "/put %d %d 4 gasoline_canister 16", CRAFT_MOON_ORIGIN_X + 7, y);
	WAIT_FOR(w, 15, b->o2_air);
	before = b->o2_left;
	WAIT_FOR(w, 10, b->o2_left > before || b->o2_left == 600);

	/* 4. a return capsule: home to the world's spawn */
	command(w, "/fill %d %d 2 %d %d 2 return_capsule", CRAFT_MOON_ORIGIN_X + 4, y, CRAFT_MOON_ORIGIN_X + 4, y);
	BOT_WAIT(b, bot_block(b, CRAFT_MOON_ORIGIN_X + 4, y, 2) == (gint)ITEM("return_capsule"));
	before = b->teleports;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", CRAFT_MOON_ORIGIN_X + 4, y, 2));
	WAIT_FOR(w, 10, b->teleports > before);
	g_assert_cmpint(craft_dimension_at(b->teleported[0]), ==, CRAFT_DIMENSION_OVERWORLD);
	g_assert_true(bot_chat_contains(b, "Home again."));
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
	g_test_add("/moon/air", World, NULL, world_setup, test_air, world_teardown);
	return g_test_run();
}
