/* test-stream.c - chunk streaming ahead of a fast player (0.61)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A player who moves at a vehicle's speed (20 blocks a second, the way a
 * driver's moves arrive) always has the ground under them and the chunks
 * a few seconds ahead loaded; one standing still gets the view around
 * them as before. The world is the overworld generator, so chunks cost
 * real work to make.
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
} World;

static void
setup(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

	(void)data;
	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", "overworld2", NULL);
	craft_config_set_string(w->config, "server.world.seed", "11", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 6, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "creative", NULL);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0);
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
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

/* the chunk at (x, y, z) has arrived */
static gboolean
has(
	Bot *b,
	gdouble x,
	gdouble y,
	gdouble z
){
	return bot_block(b, (gint)floor(x), (gint)floor(y), (gint)floor(z)) >= 0;
}

/* 20 blocks a second north for 25 seconds: the ground stays loaded under the
 * player, and from five seconds in, a chunk two seconds ahead is there */
static void
test_fast(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gdouble pos[3];
	guint step;
	guint ahead_ok = 0;
	guint under_ok = 0;
	guint checks = 0;

	(void)data;
	pos[0] = b->spawn[0];
	pos[1] = b->spawn[1] + 20.0;   /* flying above the terrain, as an airship would */
	pos[2] = b->spawn[2];
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/gamemode creative"));
	BOT_WAIT(b, has(b, pos[0], pos[1], pos[2]));
	/* a move every 50 ms, one block each (20 blocks a second) */
	for (step = 0; step < 500; step++)
	{
		pos[2] -= 1.0;
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", pos[0], pos[1], pos[2], 0.0, 0.0, FALSE));
		bot_pump(b, 50);
		if (step >= 100 && step % 10 == 0)
		{
			checks++;
			if (has(b, pos[0], pos[1], pos[2]))
				under_ok++;
			if (has(b, pos[0], pos[1], pos[2] - 40.0))
				ahead_ok++;
		}
	}
	g_test_message("under %u ahead %u of %u", under_ok, ahead_ok, checks);
	/* the chunk the player is in: always; the one 40 blocks ahead: nearly always */
	g_assert_cmpuint(under_ok, ==, checks);
	g_assert_cmpuint(ahead_ok, >=, checks * 9 / 10);
}

/* standing still: the view around the player, both ways */
static void
test_still(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gdouble x = b->spawn[0];
	gdouble y = b->spawn[1];
	gdouble z = b->spawn[2];

	(void)data;
	BOT_WAIT(b, has(b, x + 64.0, y, z) && has(b, x - 64.0, y, z) && has(b, x, y, z + 64.0) && has(b, x, y, z - 64.0));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/stream/fast", World, NULL, setup, test_fast, teardown);
	g_test_add("/stream/still", World, NULL, setup, test_still, teardown);
	return g_test_run();
}
