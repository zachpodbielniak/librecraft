/* test-extremes.c - the weather's extremes on a server (0.65)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A storm's wind tears leaves off the top of the world (and not stone);
 * a heavy storm spills a pond's water onto the ground beside it, and the
 * thin water dries in the sun after; a blizzard is reported to players
 * and kills tender crops; with server.weather.extremes off nothing is
 * torn off. Each weather step is the operator's /weather tick X Z.
 */

#include "librecraft.h"
#include "craft-test-bot.h"

#include <math.h>

typedef struct
{
	gchar       *dir;
	CraftConfig *config;
	CraftServer *server;
	Bot         *bot;
	LrgVoxelBlockRegistry *reg;
	gint         x;
	gint         z;
} World;

static void
commandf(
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
	bot_pump(w->bot, 60);
}

static void
open_world(
	World    *w,
	gboolean  extremes
){
	g_autoptr(GError) error = NULL;

	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", "flat", NULL);
	craft_config_set_string(w->config, "server.world.seed", "3", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 3, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.weather.extremes", extremes, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "creative", NULL);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0);
	w->x = (gint)floor(w->bot->spawn[0]) + 4;
	w->z = (gint)floor(w->bot->spawn[2]);
	BOT_WAIT(w->bot, bot_block(w->bot, w->x, 64, w->z) > 0);
	w->reg = craft_blocks_load(NULL, NULL);
}

static void
setup(
	World         *w,
	gconstpointer  data
){
	open_world(w, data == NULL);
}

static void
teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
	g_object_unref(w->config);
	g_object_unref(w->reg);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

static gint
block(
	World       *w,
	const gchar *name
){
	return (gint)lrg_voxel_block_registry_lookup(w->reg, name);
}

/* a storm's wind: the leaves on top go, the stone beside them stays */
static void
test_wind(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint n;

	(void)data;
	commandf(w, "/fill %d 65 %d %d 65 %d oak_leaves", w->x, w->z, w->x, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d stone", w->x + 2, w->z, w->x + 2, w->z);
	BOT_WAIT(b, bot_block(b, w->x, 65, w->z) == block(w, "oak_leaves"));
	commandf(w, "/weather storm 600");
	for (n = 0; n < 120 && bot_block(b, w->x, 65, w->z) == block(w, "oak_leaves"); n++)
	{
		commandf(w, "/weather tick %d %d", w->x, w->z);
		commandf(w, "/weather tick %d %d", w->x + 2, w->z);
	}
	BOT_WAIT(b, bot_block(b, w->x, 65, w->z) == 0);
	g_assert_cmpint(bot_block(b, w->x + 2, 65, w->z), ==, block(w, "stone"));
}

/* with the extremes off, the leaves stay */
static void
test_calm(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint n;

	(void)data;
	commandf(w, "/fill %d 65 %d %d 65 %d oak_leaves", w->x, w->z, w->x, w->z);
	BOT_WAIT(b, bot_block(b, w->x, 65, w->z) == block(w, "oak_leaves"));
	commandf(w, "/weather storm 600");
	for (n = 0; n < 120; n++)
		commandf(w, "/weather tick %d %d", w->x, w->z);
	bot_pump(b, 300);
	g_assert_cmpint(bot_block(b, w->x, 65, w->z), ==, block(w, "oak_leaves"));
}

/* a flood: a heavy storm spills the pond onto its bank; the sun dries it */
static void
test_flood(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint water = block(w, "water");
	guint n;
	gint wet_x = 0;
	gint wet_z = 0;
	gboolean spilt = FALSE;

	(void)data;
	/* a pond on the ground: a block of water walled in but on one side */
	commandf(w, "/fill %d 65 %d %d 65 %d stone", w->x - 1, w->z - 1, w->x + 1, w->z + 1);
	commandf(w, "/fill %d 65 %d %d 65 %d water", w->x, w->z, w->x, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d air", w->x + 1, w->z, w->x + 1, w->z);
	BOT_WAIT(b, bot_block(b, w->x, 65, w->z) == water);
	bot_pump(b, 2000);
	commandf(w, "/weather storm 600");
	for (n = 0; n < 200 && !spilt; n++)
	{
		gint dx;

		commandf(w, "/weather tick %d %d", w->x, w->z);
		for (dx = 1; dx <= 3 && !spilt; dx++)
			if (bot_block(b, w->x + dx, 65, w->z) == water)
			{
				spilt = TRUE;
				wet_x = w->x + dx;
				wet_z = w->z;
			}
	}
	g_assert_true(spilt);
	/* the storm passes: the pond goes, and the thin water dries away */
	commandf(w, "/fill %d 65 %d %d 65 %d stone", w->x, w->z, w->x, w->z);
	commandf(w, "/weather clear 600");
	for (n = 0; n < 400 && bot_block(b, wet_x, 65, wet_z) == water; n++)
	{
		gint dx;

		for (dx = 1; dx <= 4; dx++)
			commandf(w, "/weather tick %d %d", w->x + dx, wet_z);
	}
	BOT_WAIT(b, bot_block(b, wet_x, 65, wet_z) != water);
}

/* 0.68: inside a claim the wind takes nothing, until its owner lets the
 * storms in */
static void
test_claim(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint n;

	(void)data;
	commandf(w, "/fill %d 65 %d %d 65 %d oak_leaves", w->x, w->z, w->x, w->z);
	BOT_WAIT(b, bot_block(b, w->x, 65, w->z) == block(w, "oak_leaves"));
	commandf(w, "/claim admin %d %d %d %d", w->x - 3, w->z - 3, w->x + 3, w->z + 3);
	BOT_WAIT(b, bot_chat_contains(b, "Claimed"));
	commandf(w, "/weather storm 600");
	for (n = 0; n < 120; n++)
		commandf(w, "/weather tick %d %d", w->x, w->z);
	g_assert_cmpint(bot_block(b, w->x, 65, w->z), ==, block(w, "oak_leaves"));
	commandf(w, "/tp %d 70 %d", w->x, w->z);
	commandf(w, "/claim @1 flag storms on");
	for (n = 0; n < 120 && bot_block(b, w->x, 65, w->z) == block(w, "oak_leaves"); n++)
		commandf(w, "/weather tick %d %d", w->x, w->z);
	BOT_WAIT(b, bot_block(b, w->x, 65, w->z) == 0);
}

/* 0.68: a flood has an edge: a long storm over a deep pond wets its banks,
 * not the plain */
static void
test_flood_edge(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint water = block(w, "water");
	guint n;
	gint dx;
	gint dz;
	guint wet = 0;
	guint far = 0;

	(void)data;
	/* two deep, its top a block above the ground, open on every side */
	commandf(w, "/fill %d 64 %d %d 65 %d water", w->x - 1, w->z - 1, w->x + 1, w->z + 1);
	commandf(w, "/weather storm 6000");
	for (n = 0; n < 400; n++)
		commandf(w, "/weather tick %d %d 14", w->x, w->z);
	for (dz = -14; dz <= 14; dz++)
		for (dx = -14; dx <= 14; dx++)
			if (bot_block(b, w->x + dx, 65, w->z + dz) == water)
			{
				wet++;
				if (MAX(ABS(dx), ABS(dz)) > 9)
					far++;
			}
	g_test_message("wet %u, far %u", wet, far);
	g_assert_cmpuint(wet, >, 9);
	g_assert_cmpuint(far, <=, 4);
}

/* a blizzard: the player is told; snow settles */
static void
test_blizzard(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint n;

	(void)data;
	commandf(w, "/weather blizzard 600");
	BOT_WAIT(b, bot_chat_contains(b, "weather: blizzard for 600 seconds"));
	for (n = 0; n < 60 && bot_block(b, w->x, 64, w->z) != block(w, "snow"); n++)
		commandf(w, "/weather tick %d %d", w->x, w->z);
	BOT_WAIT(b, bot_block(b, w->x, 64, w->z) == block(w, "snow"));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/extremes/wind", World, NULL, setup, test_wind, teardown);
	g_test_add("/extremes/calm", World, GINT_TO_POINTER(1), setup, test_calm, teardown);
	g_test_add("/extremes/flood", World, NULL, setup, test_flood, teardown);
	g_test_add("/extremes/flood-edge", World, NULL, setup, test_flood_edge, teardown);
	g_test_add("/extremes/claim", World, NULL, setup, test_claim, teardown);
	g_test_add("/extremes/blizzard", World, NULL, setup, test_blizzard, teardown);
	return g_test_run();
}
