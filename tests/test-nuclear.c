/* test-nuclear.c - nuclear power (0.49): the reactor heats with its rods
 * out and the automatic SCRAM stops it; a meltdown leaves corium; corium's
 * radiation reaches a player, lead shields it, a dose builds; a reactor's
 * steam turns a turbine that powers a machine
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-test-bot.h"
#include "server/craft-server-private.h"

#include <math.h>
#include <string.h>

typedef struct
{
	gchar             *dir;
	CraftConfig       *config;
	CraftServer       *server;
	CraftItemRegistry *items;
	LrgVoxelBlockRegistry *blocks;
	Bot               *bot;
	gint               x;
	gint               z;
} World;

/* a flat survival world at 100 ticks a second, its owner Hero joined */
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
	w->x = (gint)floor(w->bot->spawn[0]);
	w->z = (gint)floor(w->bot->spawn[2]);
	BOT_WAIT(w->bot, bot_block(w->bot, w->x + 1, 64, w->z) > 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->bot->spawn[0], 65.0, w->bot->spawn[2],
	                                         0.0, 0.0, TRUE));
	bot_pump(w->bot, 100);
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

/* asks the reactor at (x, 65, z) how it is; returns the reply's temperature (°C), -1 without one */
static gdouble
reactor_temp(
	World *w,
	gint   x,
	gint   z,
	gchar **line
){
	guint before = w->bot->chat->len;
	guint i;

	command(w, "/reactor %d 65 %d", x, z);
	for (i = 0; i < 40 && w->bot->chat->len == before; i++)
		bot_pump(w->bot, 25);
	for (i = w->bot->chat->len; i-- > before;)
	{
		const gchar *t = g_ptr_array_index(w->bot->chat, i);

		if (g_str_has_prefix(t, "reactor: ") && g_ascii_isdigit(t[9]))
		{
			if (line != NULL)
				*line = g_strdup(t);
			return g_ascii_strtod(t + 9, NULL);
		}
	}
	return -1.0;
}

/* whether the reactor's status line holds @needle */
static gboolean
status_has(
	World       *w,
	gint         x,
	gint         z,
	const gchar *needle
){
	g_autofree gchar *line = NULL;

	reactor_temp(w, x, z, &line);
	return line != NULL && strstr(line, needle) != NULL;
}

/* a reactor at (x, 65, z) with @rods fuel rods */
static void
reactor(
	World *w,
	gint   x,
	gint   z,
	guint  rods
){
	guint i;

	command(w, "/fill %d 65 %d %d 65 %d reactor_core", x, z, x, z);
	BOT_WAIT(w->bot, bot_block(w->bot, x, 65, z) == (gint)ITEM("reactor_core"));
	for (i = 0; i < rods; i++)
		command(w, "/put %d 65 %d fuel_rod 1 %u", x, z, i);
}

/* rods out, no water: it heats; at 900 °C the automatic SCRAM drops the rods and it cools */
static void
test_scram(
	World         *w,
	gconstpointer  data
){
	gint x = w->x + 3;
	gint z = w->z;
	gdouble hot;

	(void)data;
	reactor(w, x, z, 9);
	g_assert_cmpfloat(reactor_temp(w, x, z, NULL), <, 30.0);
	/* rods all in: nothing happens */
	bot_pump(w->bot, 500);
	g_assert_cmpfloat(reactor_temp(w, x, z, NULL), <, 30.0);
	command(w, "/reactor %d 65 %d rods 0", x, z);
	WAIT_FOR(w, 15, reactor_temp(w, x, z, NULL) > 200.0);
	WAIT_FOR(w, 40, status_has(w, x, z, "(SCRAM)"));
	hot = reactor_temp(w, x, z, NULL);
	g_assert_cmpfloat(hot, >=, 880.0);
	g_assert_cmpfloat(hot, <, 1800.0);
	/* the rods in, it cools */
	WAIT_FOR(w, 30, reactor_temp(w, x, z, NULL) < hot - 50.0);
	g_assert_true(bot_block(w->bot, x, 65, z) == (gint)ITEM("reactor_core"));
}

/* no SCRAM, no water: meltdown; the core is corium, and it is radioactive */
static void
test_meltdown(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 8;
	gint z = w->z;
	gdouble open;
	gdouble shielded;
	gdouble dose;

	(void)data;
	reactor(w, x, z, 9);
	command(w, "/reactor %d 65 %d auto off", x, z);
	command(w, "/reactor %d 65 %d rods 0", x, z);
	{
		guint k;

		for (k = 0; k < 25 && bot_block(b, x, 65, z) != (gint)ITEM("corium"); k++)
		{
			g_autofree gchar *line = NULL;

			reactor_temp(w, x, z, &line);
			g_test_message("%s", line != NULL ? line : "(no reactor)");
			bot_pump(b, 4000);
		}
	}
	WAIT_FOR(w, 10, bot_block(b, x, 65, z) == (gint)ITEM("corium"));
	/* under it too */
	g_assert_cmpint(bot_block(b, x, 64, z), ==, ITEM("corium"));

	/* standing six blocks off: the dose rate, and the dose growing */
	command(w, "/tp %.1f 65 %.1f", x - 5.5, z + 0.5);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x - 5.5, 65.0, z + 0.5, 0.0, 0.0, TRUE));
	WAIT_FOR(w, 10, b->rad_rate > 1.0);
	open = b->rad_rate;
	dose = b->rad_dose;
	WAIT_FOR(w, 10, b->rad_dose > dose);

	/* a lead wall between: a twentieth gets through */
	command(w, "/fill %d 64 %d %d 67 %d lead_block", x - 3, z - 2, x - 3, z + 2);
	BOT_WAIT(b, bot_block(b, x - 3, 65, z) == (gint)ITEM("lead_block"));
	WAIT_FOR(w, 10, b->rad_rate < open * 0.2);
	shielded = b->rad_rate;
	g_assert_cmpfloat(shielded, >, 0.0);

	/* a Geiger counter in hand says so */
	command(w, "/give Hero geiger_counter 1");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", 0u));
	WAIT_FOR(w, 10, b->rad_geiger);
}

/* water in, rods half out: steam through a pipe turns a turbine that runs a centrifuge */
static void
test_steam(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z + 4;

	(void)data;
	reactor(w, x, z, 4);
	command(w, "/fill %d 65 %d %d 65 %d pipe", x + 1, z, x + 1, z);
	command(w, "/fill %d 65 %d %d 65 %d steam_turbine", x + 2, z, x + 2, z);
	command(w, "/fill %d 65 %d %d 65 %d industrial_cable", x + 3, z, x + 3, z);
	command(w, "/fill %d 65 %d %d 65 %d centrifuge", x + 4, z, x + 4, z);
	BOT_WAIT(b, bot_block(b, x + 4, 65, z) == (gint)ITEM("centrifuge"));
	command(w, "/put %d 65 %d yellowcake 16", x + 4, z);
	command(w, "/reactor %d 65 %d water 16000", x, z);
	command(w, "/reactor %d 65 %d rods 40", x, z);
	/* it boils... */
	WAIT_FOR(w, 30, !status_has(w, x, z, "boiling 0 mB/s"));
	/* ...and the turbine runs, the centrifuge with it */
	WAIT_FOR(w, 20, (bot_state(b, x + 2, 65, z) & CRAFT_MACHINE_STATE_RUNNING) != 0);
	WAIT_FOR(w, 20, (bot_state(b, x + 4, 65, z) & CRAFT_MACHINE_STATE_RUNNING) != 0);
	/* the core stays well short of the SCRAM while the water lasts */
	g_assert_cmpfloat(reactor_temp(w, x, z, NULL), <, 900.0);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/nuclear/scram", World, NULL, world_setup, test_scram, world_teardown);
	g_test_add("/nuclear/meltdown", World, NULL, world_setup, test_meltdown, world_teardown);
	g_test_add("/nuclear/steam", World, NULL, world_setup, test_steam, world_teardown);
	return g_test_run();
}
