/* test-load.c - many players at once (0.72)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two dozen players (tests/craft-load.h) walk, build, dig, talk and form
 * parties: nobody is put out, everybody gets the world and hears of the
 * others, the ticks keep coming, and the profiler adds up. How fast it
 * is is not judged here (that depends on the machine): `make loadtest`.
 * One more thing it guards: land nobody touched is at rest, so a player
 * who stands still in a new world makes no fluid move.
 */

#include "librecraft.h"
#include "craft-test-bot.h"
#include "craft-load.h"

#define PLAYERS (24)

static CraftServer *
server_new(
	const gchar *dir,
	const gchar *generator,
	gint         view
){
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(GError) error = NULL;
	CraftServer *server;

	craft_config_set_string(config, "server.world.generator", generator, NULL);
	craft_config_set_string(config, "server.world.seed", "load", NULL);
	craft_config_set_string(config, "server.gameplay.default_gamemode", "creative", NULL);
	craft_config_set_int(config, "server.network.max_players", PLAYERS, NULL);
	craft_config_set_int(config, "server.performance.view_distance", view, NULL);
	craft_config_set_int(config, "server.performance.vertical_view_distance", 2, NULL);
	craft_config_set_int(config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_boolean(config, "server.weather.enabled", FALSE, NULL);
	server = craft_server_new(config, dir);
	g_assert_true(craft_server_start(server, FALSE, &error));
	g_assert_no_error(error);
	return server;
}

static void
test_crowd(void)
{
	g_autofree gchar *dir = bot_tmp_dir();
	CraftServer *server = server_new(dir, "flat", 3);
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	CraftServerStats before;
	CraftServerStats after;
	CraftTickProfile p;
	g_autofree gchar *text = NULL;
	Load *load;
	gdouble sum = 0.0;
	guint i;

	load = load_start(server, PLAYERS, 48.0, (guint16)lrg_voxel_block_registry_lookup(reg, "dirt"), FALSE);
	/* their parties form after four and a half seconds */
	g_usleep(4 * G_USEC_PER_SEC);
	craft_server_get_stats(server, &before);
	craft_server_reset_tick_profile(server);
	g_usleep(6 * G_USEC_PER_SEC);
	craft_server_get_stats(server, &after);
	craft_server_get_tick_profile(server, &p);
	text = craft_server_describe_tick_profile(server);
	load_stop(load);

	g_assert_cmpuint(after.players, ==, PLAYERS);
	g_assert_cmpuint(after.ticks, >, before.ticks + 20);
	for (i = 0; i < load->n; i++)
	{
		LoadBot *b = &load->bots[i];

		if (b->kicked != NULL)
			g_error("Load%u was put out: %s", i, b->kicked);
		g_assert_true(b->in);
		g_assert_cmpuint(b->chunks, >, 40);
		g_assert_cmpuint(b->players, >, 0);
		g_assert_cmpuint(b->changes, >, 0);
		g_assert_cmpuint(b->parties, >, 0);
	}

	/* the profile: in order, and the phases are parts of the tick */
	g_test_message("%s", text);
	g_assert_cmpuint(p.ticks, >, 20);
	g_assert_cmpfloat(p.mean_ms, >, 0.0);
	g_assert_cmpfloat(p.p50_ms, <=, p.p95_ms);
	g_assert_cmpfloat(p.p95_ms, <=, p.p99_ms);
	g_assert_cmpfloat(p.p99_ms, <=, p.max_ms);
	for (i = 0; i < CRAFT_TICK_N_PHASES; i++)
	{
		g_assert_nonnull(craft_tick_phase_get_name((CraftTickPhase)i));
		g_assert_cmpfloat(p.phase_ms[i], >=, 0.0);
		sum += p.phase_ms[i];
	}
	g_assert_cmpfloat(sum, >, 0.0);
	craft_server_reset_tick_profile(server);
	load_free(load);
	craft_server_stop(server, NULL);
	g_object_unref(server);
	bot_rm_rf(dir);
}

/* new land, water and lava caves and all, stays as it was generated */
static void
test_at_rest(void)
{
	g_autofree gchar *dir = bot_tmp_dir();
	CraftServer *server = server_new(dir, "overworld3", 5);
	Load *load = load_start(server, 1, 0.0, 1, TRUE);

	g_usleep(8 * G_USEC_PER_SEC);
	load_stop(load);
	g_test_message("%u chunks, %u fluid cells", load->bots[0].chunks, load->bots[0].fluids);
	g_assert_cmpuint(load->bots[0].chunks, >, 100);
	g_assert_cmpuint(load->bots[0].fluids, <, 200);
	load_free(load);
	craft_server_stop(server, NULL);
	g_object_unref(server);
	bot_rm_rf(dir);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/load/crowd", test_crowd);
	g_test_add_func("/load/at-rest", test_at_rest);
	return g_test_run();
}
