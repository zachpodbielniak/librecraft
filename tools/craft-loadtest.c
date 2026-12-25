/* craft-loadtest.c - how a server fares with many players
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A developer tool (`make loadtest`): starts a server on a world of its
 * own in a temporary directory, lets N scripted players walk, build, dig
 * and talk there, and prints how long the ticks took and where the time
 * went. It opens no port and touches no other world.
 */

#include "librecraft.h"
#include "../tests/craft-load.h"
#include "../tests/craft-test-bot.h"

#include "../src/server/craft-server-private.h"
#include "../src/server/craft-rack.h"

#include <glib/gstdio.h>
#include <stdio.h>

static gint     opt_players = 50;
static gint     opt_seconds = 30;
static gint     opt_warmup = 10;
static gint     opt_view = 8;
static gdouble  opt_spread = 48.0;
static gchar   *opt_generator = NULL;
static gchar   *opt_mode = NULL;
static gchar   *opt_seed = NULL;
static gint     opt_threads = 0;
static gint     opt_datacenters = 0;
static gboolean opt_idle = FALSE;
static gboolean opt_license = FALSE;

static const GOptionEntry entries[] = {
	{ "players", 'p', 0, G_OPTION_ARG_INT, &opt_players, "How many players (default 50)", "N" },
	{ "seconds", 't', 0, G_OPTION_ARG_INT, &opt_seconds, "How long to measure (default 30)", "S" },
	{ "warmup", 'w', 0, G_OPTION_ARG_INT, &opt_warmup, "Seconds before measuring, while the world is made (default 10)", "S" },
	{ "view", 'd', 0, G_OPTION_ARG_INT, &opt_view, "View distance in chunks (default 8)", "N" },
	{ "spread", 'r', 0, G_OPTION_ARG_DOUBLE, &opt_spread, "Blocks between the groups of four (default 48; 0: everyone at spawn)", "BLOCKS" },
	{ "generator", 'g', 0, G_OPTION_ARG_STRING, &opt_generator, "World generator (default overworld3)", "KIND" },
	{ "mode", 'm', 0, G_OPTION_ARG_STRING, &opt_mode, "World mode (default survival)", "MODE" },
	{ "seed", 's', 0, G_OPTION_ARG_STRING, &opt_seed, "World seed (default load)", "SEED" },
	{ "tick-threads", 'j', 0, G_OPTION_ARG_INT, &opt_threads, "Threads ticking regions (default 0: one per core)", "N" },
	{ "datacenters", 'c', 0, G_OPTION_ARG_INT, &opt_datacenters, "Datacenters of four racks that run beside the players (default 0)", "N" },
	{ "idle", 'i', 0, G_OPTION_ARG_NONE, &opt_idle, "The players stand still and touch nothing", NULL },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &opt_license, "Print the license and exit", NULL },
	{ NULL }
};

/* remove_tree: the world this program made, in the directory it made */
static void
remove_tree(
	const gchar *path
){
	g_autoptr(GDir) d = g_dir_open(path, 0, NULL);
	const gchar *n;

	while (d != NULL && (n = g_dir_read_name(d)) != NULL)
	{
		g_autofree gchar *c = g_build_filename(path, n, NULL);

		if (g_file_test(c, G_FILE_TEST_IS_DIR) && !g_file_test(c, G_FILE_TEST_IS_SYMLINK))
			remove_tree(c);
		else
			g_remove(c);
	}
	g_rmdir(path);
}

/* a command from the builder, and time for it */
static void
order(
	Bot         *b,
	const gchar *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
order(
	Bot         *b,
	const gchar *format,
	...
){
	g_autofree gchar *line = NULL;
	va_list args;

	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(b, 60);
}

/*
 * build_datacenters:
 *
 * An operator called Builder puts up @n of them in a row high over the
 * ground: four racks with five GPU servers each, three reactors, a gateway,
 * and a controller that keeps it awake when the builder has left.  They
 * mine, so that every rack is busy.
 *
 * Returns: the TF of graphics compute that runs
 */
static gdouble
build_datacenters(
	CraftServer *server,
	guint        n
){
	Bot *b = bot_join(server, "Builder");
	CraftComputeTotals have;
	guint i;
	guint k;
	guint u;

	BOT_WAIT(b, b->id != 0);
	order(b, "/gamemode creative");
	order(b, "/librecoin mine on");
	for (i = 0; i < n; i++)
	{
		gint x = (gint)i * 96;
		gint z = 40;

		order(b, "/tp %d.5 201 %d.5", x, z);
		bot_pump(b, 2500);
		order(b, "/fill %d 199 %d %d 199 %d concrete", x - 2, z - 3, x + 14, z + 3);
		order(b, "/fill %d 200 %d %d 200 %d industrial_cable", x, z - 1, x + 12, z - 1);
		for (k = 0; k < 3; k++)
		{
			order(b, "/fill %d 200 %d %d 200 %d portable_reactor", x + 1 + (gint)k * 4, z - 2, x + 1 + (gint)k * 4, z - 2);
			order(b, "/put %d 200 %d enriched_uranium 8 0", x + 1 + (gint)k * 4, z - 2);
		}
		for (k = 0; k < 4; k++)
		{
			order(b, "/fill %d 200 %d %d 200 %d rack_full", x + (gint)k * 2, z, x + (gint)k * 2, z);
			order(b, "/fill %d 200 %d %d 200 %d network_cable", x + (gint)k * 2 + 1, z, x + (gint)k * 2 + 1, z);
			order(b, "/own %d 200 %d", x + (gint)k * 2, z);
			for (u = 0; u < 5; u++)
				order(b, "/put %d 200 %d server_gpu_3 1 %u", x + (gint)k * 2, z, u * 8);
		}
		order(b, "/fill %d 200 %d %d 200 %d network_gateway", x + 8, z, x + 8, z);
		order(b, "/own %d 200 %d", x + 8, z);
		order(b, "/fill %d 200 %d %d 200 %d site_controller", x + 9, z, x + 9, z);
		order(b, "/own %d 200 %d", x + 9, z);
	}
	bot_pump(b, 4000);
	craft_compute_totals(server, "builder", &have);
	if (have.gpu <= 0.0)
		for (i = (b->chat->len > 12) ? b->chat->len - 12 : 0; i < b->chat->len; i++)
			g_printerr("Builder was told: %s\n", (const gchar *)g_ptr_array_index(b->chat, i));
	bot_free(b);
	return have.gpu;
}

int
main(
	int    argc,
	char **argv
){
	g_autoptr(GOptionContext) context = g_option_context_new("- load test the server");
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(CraftServer) server = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *world = NULL;
	g_autofree gchar *profile = NULL;
	CraftServerStats before;
	CraftServerStats after;
	guint64 packets = 0;
	guint64 chunks = 0;
	guint out = 0;
	Load *load;
	guint i;

	g_option_context_add_main_entries(context, entries, NULL);
	g_option_context_set_description(context,
		"Examples:\n"
		"  craft-loadtest                          50 players for 30 seconds\n"
		"  craft-loadtest -p 20 -r 0               20 players in one place\n"
		"  craft-loadtest -p 50 -c 10              50 players and ten datacenters\n"
		"  craft-loadtest -m zombie-survival -g city2 -p 30\n");
	if (!g_option_context_parse(context, &argc, &argv, &error))
	{
		g_printerr("craft-loadtest: %s\n", error->message);
		return 1;
	}
	if (opt_license)
	{
		g_print("craft-loadtest: AGPL-3.0-or-later, Copyright (C) 2026 Zach Podbielniak\n");
		return 0;
	}
	opt_players = CLAMP(opt_players, 1, 1000);
	dir = g_dir_make_tmp("craft-load-XXXXXX", &error);
	if (dir == NULL)
	{
		g_printerr("craft-loadtest: %s\n", error->message);
		return 1;
	}
	world = g_build_filename(dir, "world", NULL);
	craft_config_set_string(config, "server.world.mode", opt_mode != NULL ? opt_mode : "survival", NULL);
	craft_config_set_string(config, "server.world.generator", opt_generator != NULL ? opt_generator : "overworld3", NULL);
	craft_config_set_string(config, "server.world.seed", opt_seed != NULL ? opt_seed : "load", NULL);
	craft_config_set_string(config, "server.gameplay.default_gamemode", "creative", NULL);
	craft_config_set_int(config, "server.network.max_players", opt_players + 1, NULL);
	if (opt_datacenters > 0)
	{
		static const gchar *const ops[] = { "Builder", NULL };

		craft_config_set_string_list(config, "server.access.operators", (const gchar *const *)ops, NULL);
	}
	craft_config_set_int(config, "server.performance.view_distance", CLAMP(opt_view, 2, 48), NULL);
	craft_config_set_int(config, "server.performance.tick_threads", MAX(opt_threads, 0), NULL);
	server = craft_server_new(config, world);
	if (!craft_server_start(server, FALSE, &error))
	{
		g_printerr("craft-loadtest: %s\n", error->message);
		remove_tree(dir);
		return 1;
	}
	if (opt_datacenters > 0)
		g_print("%d datacenters: %.0f TF run\n", opt_datacenters, build_datacenters(server, (guint)MIN(opt_datacenters, 50)));
	reg = craft_blocks_load(NULL, NULL);
	load = load_start(server, (guint)opt_players, opt_spread, (guint16)lrg_voxel_block_registry_lookup(reg, "dirt"), opt_idle);
	g_usleep((gulong)MAX(opt_warmup, 0) * G_USEC_PER_SEC);
	craft_server_get_stats(server, &before);
	craft_server_reset_tick_profile(server);
	g_usleep((gulong)MAX(opt_seconds, 1) * G_USEC_PER_SEC);
	craft_server_get_stats(server, &after);
	profile = craft_server_describe_tick_profile(server);
	load_stop(load);
	for (i = 0; i < load->n; i++)
	{
		packets += load->bots[i].packets;
		chunks += load->bots[i].chunks;
		if (!load->bots[i].in || load->bots[i].kicked != NULL)
		{
			out++;
			g_print("Load%u is out: %s\n", i, load->bots[i].kicked != NULL ? load->bots[i].kicked : "never let in");
		}
	}
	g_print("%u players (%u out), %u regions, %u chunks loaded\n", after.players, out, after.regions, after.chunks);
	g_print("%.1f ticks a second, %" G_GUINT64_FORMAT " region ticks skipped\n", (after.ticks - before.ticks) / (gdouble)MAX(opt_seconds, 1),
	        after.lagged_ticks - before.lagged_ticks);
	g_print("%" G_GUINT64_FORMAT " packets received, %" G_GUINT64_FORMAT " of them chunks\n", packets, chunks);
	g_print("%s\n", profile);
	load_free(load);
	craft_server_stop(server, "done");
	g_clear_object(&server);
	remove_tree(dir);
	return out == 0 ? 0 : 1;
}
