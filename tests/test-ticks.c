/* test-ticks.c - the shortcuts of a tick leave the world as it is (0.93)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Random ticks only visit chunks where something grows, and the weather
 * remembers biomes.  Both must give what the long way gives.
 */
#include "librecraft.h"
#include "craft-test-bot.h"
#include "server/craft-server-private.h"

#include <math.h>
#include <string.h>

typedef struct
{
	gchar       *dir;
	CraftConfig *config;
	CraftServer *server;
	Bot         *bot;
} World;

static void
world_setup(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", data, NULL);
	craft_config_set_string(w->config, "server.world.seed", "7", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.weather.enabled", FALSE, NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->inv_updates > 0);
}

static void
world_teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	g_object_unref(w->config);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

static void
commandf(
	World       *w,
	const gchar *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
commandf(
	World       *w,
	const gchar *format,
	...
){
	g_autofree gchar *line = NULL;
	va_list args;

	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 150);
}

/* saplings set in a chunk that was found to hold nothing that grows become
 * trees all the same */
static void
test_growing(
	World         *w,
	gconstpointer  data
){
	g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, NULL);
	gint x = (gint)floor(w->bot->spawn[0]);
	gint z = (gint)floor(w->bot->spawn[2]);
	guint left = 0;
	guint tries;

	(void)data;
	commandf(w, "/gamemode creative");
	/* a slab of dirt in the air, in a chunk of its own; looked through while there is only dirt */
	commandf(w, "/fill %d 99 %d %d 99 %d dirt", x - 12, z - 12, x + 12, z + 12);
	BOT_WAIT(w->bot, bot_block(w->bot, x, 99, z) == (gint)lrg_voxel_block_registry_lookup(blocks, "dirt"));
	bot_pump(w->bot, 1500);
	commandf(w, "/fill %d 100 %d %d 100 %d sapling", x - 12, z - 12, x + 12, z + 12);
	BOT_WAIT(w->bot, bot_block(w->bot, x, 100, z) == (gint)lrg_voxel_block_registry_lookup(blocks, "sapling"));
	for (tries = 0; tries < 480; tries++)
	{
		gint dx;
		gint dz;

		bot_pump(w->bot, 250);
		left = 0;
		for (dx = -12; dx <= 12; dx++)
			for (dz = -12; dz <= 12; dz++)
				left += bot_block(w->bot, x + dx, 100, z + dz) == (gint)lrg_voxel_block_registry_lookup(blocks, "sapling") ? 1u : 0u;
		if (left < 625)
			break;
	}
	g_test_message("%u saplings of 625 left after %u looks", left, tries);
	g_assert_cmpuint(left, <, 625);
}

/* what the weather remembers of biomes is what the generator says */
static void
test_biomes(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GRand) rand = g_rand_new_with_seed(7);
	guint wrong = 0;
	guint kinds = 0;
	const gchar *last = NULL;
	guint i;

	(void)data;
	/* runs of columns side by side, so that borders are crossed */
	for (i = 0; i < 300; i++)
	{
		gint x = g_rand_int_range(rand, -20000, 20000);
		gint z = g_rand_int_range(rand, -20000, 20000);
		gint k;

		for (k = 0; k < 40; k++)
		{
			const gchar *is = craft_world_generator_biome_at(w->server->generator, x + k * 3, z);

			/* twice: worked out, and remembered */
			if (g_strcmp0(craft_server_biome_at(w->server, x + k * 3, z), is) != 0 ||
			    g_strcmp0(craft_server_biome_at(w->server, x + k * 3, z), is) != 0)
				wrong++;
			if (g_strcmp0(is, last) != 0)
				kinds++;
			last = is;
		}
	}
	g_test_message("%u of 12000 columns differ, %u borders crossed", wrong, kinds);
	g_assert_cmpuint(kinds, >, 20);
	/* a spot of a biome smaller than 8 blocks may be missed: hardly any are */
	g_assert_cmpuint(wrong, <=, 24);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/ticks/growing", World, "flat", world_setup, test_growing, world_teardown);
	g_test_add("/ticks/biomes", World, "overworld", world_setup, test_biomes, world_teardown);
	return g_test_run();
}
