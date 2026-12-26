/* test-librecoin.c - mining and the exchange (0.91)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "librecraft.h"
#include "../src/server/craft-server-private.h"
#include "../src/server/craft-economy.h"
#include "craft-test-bot.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct
{
	gchar                 *dir;
	CraftConfig           *config;
	CraftServer           *server;
	CraftItemRegistry     *items;
	LrgVoxelBlockRegistry *blocks;
	Bot                   *bot;
	gint                   x;
	gint                   z;
} World;

#define BLOCK(name) lrg_voxel_block_registry_lookup(w->blocks, (name))
#define ITEM(name)  craft_item_registry_lookup(w->items, (name))
#define AT(dx, y)   bot_block(w->bot, w->x + (dx), (y), w->z)

static void
world_setup(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", "flat", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.gameplay.spawn_protection", 0, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	craft_config_set_boolean(w->config, "server.computers.need_power", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.power.enabled", data != NULL, NULL);
	/* an hour of one second: a day of twenty-four */
	craft_config_set_int(w->config, "server.librecoin.hour_seconds", 1, NULL);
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
	BOT_WAIT(w->bot, AT(1, 64) > 0);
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
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->blocks);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}


/* the net is simulated apart from the blocks: a machine that says where it is */
#define KEY(dx, dz)  ((guint64)craft_block_key(w->x + (dx), 65, w->z + (dz)))

/* seconds go by, @tf TF working at @job */
static void
seconds(
	World        *w,
	guint         n,
	gdouble       tf,
	CraftRackJob  job
){
	CraftRackReport r;
	CraftRackLoads loads;
	guint i;

	for (i = 0; i < n; i++)
	{
		memset(&r, 0, sizeof(r));
		r.key = (gint64)KEY(4, 0);
		r.owner = "Hero";
		r.name = "rack";
		r.gpu[job] = r.gpu_done[job] = tf;
		r.servers = r.running = 1;
		craft_compute_report(w->server, &r, &loads);
		bot_pump(w->bot, 1000);
	}
}

#define LIBRE(name) craft_economy_balance_in(w->server, CRAFT_CURRENCY_LIBRECOIN, (name))

static void
says(
	World       *w,
	Bot         *b,
	const gchar *line,
	const gchar *answer
){
	g_ptr_array_set_size(b->chat, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 150);
	{
		guint i;

		for (i = 0; i < 200 && !bot_chat_contains(b, answer); i++)
			bot_pump(b, 25);
		/* what was said instead */
		if (!bot_chat_contains(b, answer))
			for (i = 0; i < b->chat->len; i++)
				g_printerr("%s: %s\n", line, (const gchar *)g_ptr_array_index(b->chat, i));
	}
	g_assert_true(bot_chat_contains(b, answer));
}

/* the arithmetic alone */
static void
test_rules(void)
{
	g_autoptr(GError) error = NULL;
	CraftLibrecoinRules r;
	gint64 one;
	gint64 many = 0;
	gdouble moved = 0.0;
	gint i;

	g_assert_true(craft_librecoin_rules_load(&r, craft_get_data_dir(), &error));
	g_assert_no_error(error);
	g_assert_cmpfloat_with_epsilon(craft_librecoin_rules_reward(&r, 0) * r.hours, 480.0, 1e-6);
	g_assert_cmpfloat_with_epsilon(craft_librecoin_rules_reward(&r, 60 * 24 - 1) * r.hours, 480.0, 1e-6);
	g_assert_cmpfloat_with_epsilon(craft_librecoin_rules_reward(&r, 60 * 24) * r.hours, 240.0, 1e-6);
	/* it never dies */
	g_assert_cmpfloat_with_epsilon(craft_librecoin_rules_reward(&r, G_MAXUINT64) * r.hours, 48.0, 1e-6);
	g_assert_cmpfloat_with_epsilon(craft_librecoin_rules_network(&r, 24), 2040.0, 1e-6);
	g_assert_cmpfloat(craft_librecoin_rules_network(&r, G_MAXUINT64), ==, 2000000.0);
	/* a big trade costs what many small ones do, but for their rounding */
	one = craft_librecoin_rules_cost(&r, 0.0, 1000);
	for (i = 0; i < 10; i++, moved += 100.0)
		many += craft_librecoin_rules_cost(&r, moved, 100);
	g_assert_cmpint(many, >=, one);
	g_assert_cmpint(many, <=, one + 10);
	/* and there and back is never a gain, whatever the price */
	for (i = -3000; i <= 9000; i += 97)
		for (many = 1; many < 5000; many = many * 3 + 1)
		{
			gint64 cost = craft_librecoin_rules_cost(&r, (gdouble)i, many);

			if (cost > 0)
				g_assert_cmpint(craft_librecoin_rules_worth(&r, (gdouble)i + (gdouble)many, many), <=, cost);
		}
	/* the price stays in its bounds: past them there is no trade */
	g_assert_cmpint(craft_librecoin_rules_cost(&r, 0.0, 50000), ==, 0);
	g_assert_cmpint(craft_librecoin_rules_worth(&r, 0.0, 50000), ==, 0);
	g_assert_cmpint(craft_librecoin_rules_cost(&r, 0.0, -5), ==, 0);
	g_assert_cmpint(craft_librecoin_rules_worth(&r, 0.0, 0), ==, 0);
	/* what was moved is forgotten: a quarter in a day */
	for (i = 0, moved = 1000.0; i < 24; i++)
		moved = craft_librecoin_rules_settle(&r, moved);
	g_assert_cmpfloat_with_epsilon(moved, 750.0, 1e-6);
}

/* files that make no sense are refused */
static void
test_bad_rules(void)
{
	static const gchar *const bad[] = {
		"", "mining: {}", "[1, 2]",
		"mining: { reward: 480, hours: 0, halving: 60, least: 48 }\nnetwork: { tf: 1, growth: 0, most: 1 }\nexchange: { start: 5, depth: 1, back: 0, spread: 0, least: 1, most: 9 }",
		"mining: { reward: .inf, hours: 24, halving: 60, least: 48 }\nnetwork: { tf: 1, growth: 0, most: 1 }\nexchange: { start: 5, depth: 1, back: 0, spread: 0, least: 1, most: 9 }",
		"mining: { reward: 480, hours: 24, halving: 60, least: 48 }\nnetwork: { tf: 1, growth: 0, most: 1 }\nexchange: { start: 5, depth: 1, back: 0, spread: 0, least: 6, most: 9 }"
	};
	g_autofree gchar *dir = bot_tmp_dir();
	g_autofree gchar *file = g_build_filename(dir, "librecoin.yaml", NULL);
	guint i;

	g_mkdir_with_parents(dir, 0700);
	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autoptr(GError) error = NULL;
		CraftLibrecoinRules r;

		g_assert_true(g_file_set_contents(file, bad[i], -1, NULL));
		g_assert_false(craft_librecoin_rules_load(&r, dir, &error));
		g_assert_nonnull(error);
	}
	bot_rm_rf(dir);
}

/* racks kept for mining earn; those for anything only when told; the day's pay */
static void
test_mining(
	World         *w,
	gconstpointer  data
){
	(void)data;
	/* 2000 TF beside the network's 2000: half of 20 an hour */
	says(w, w->bot, "/librecoin", "You have 0 librecoin");
	seconds(w, 4, 2000.0, CRAFT_RACK_JOB_ANY);
	says(w, w->bot, "/librecoin", "and 0.00 in the pool");
	says(w, w->bot, "/librecoin mine on", "mine when nothing else needs them");
	seconds(w, 26, 2000.0, CRAFT_RACK_JOB_ANY);
	/* the day is over: about 220 of it, no more than half of 480 */
	g_assert_cmpint(LIBRE("Hero"), >=, 120);
	g_assert_cmpint(LIBRE("Hero"), <=, 245);
	g_assert_cmpint(craft_economy_balance(w->server, "Hero"), ==, 0);
	g_assert_true(bot_chat_contains(w->bot, "librecoin today"));
}

/* the exchange, sending, what is refused */
static void
test_exchange(
	World         *w,
	gconstpointer  data
){
	Bot *ann = bot_join(w->server, "Ann");
	g_autofree gchar *fill = g_strdup_printf("/fill %d 65 %d %d 65 %d exchange_terminal", w->x + 2, w->z, w->x + 2, w->z);
	g_autofree gchar *line = NULL;
	gint64 coins;

	(void)data;
	BOT_WAIT(ann, ann->id != 0);
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Hero", 1000, "granted", NULL));
	says(w, w->bot, "/librecoin buy 10", "within five blocks of an exchange terminal");
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", fill));
	BOT_WAIT(w->bot, AT(2, 65) == BLOCK("exchange_terminal"));
	says(w, w->bot, "/librecoin buy 100", "Bought 100 librecoin");
	g_assert_cmpint(LIBRE("Hero"), ==, 100);
	coins = craft_economy_balance(w->server, "Hero");
	g_assert_cmpint(coins, <, 500);
	says(w, w->bot, "/librecoin buy 1000", "Not enough coins");
	g_assert_cmpint(craft_economy_balance(w->server, "Hero"), ==, coins);
	says(w, w->bot, "/librecoin sell 101", "Not enough librecoin");
	says(w, w->bot, "/librecoin sell 100", "Sold 100 librecoin");
	g_assert_cmpint(craft_economy_balance(w->server, "Hero"), <, 1000);
	g_assert_cmpint(craft_economy_balance(w->server, "Hero"), >, 900);
	/* its window */
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", w->x + 2, 65, w->z));
	BOT_WAIT(w->bot, w->bot->container_kind != NULL && w->bot->container_props != NULL);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "buy10", ""));
	BOT_WAIT(w->bot, LIBRE("Hero") == 10);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "buy-10", ""));
	bot_pump(w->bot, 400);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "sell1", ""));
	BOT_WAIT(w->bot, LIBRE("Hero") == 9);
	/* to somebody else */
	says(w, w->bot, "/librecoin send Ann 4", "Sent Ann 4 librecoin");
	g_assert_cmpint(LIBRE("Ann"), ==, 4);
	says(w, w->bot, "/librecoin send Ann -4", "/librecoin, mine on|off");
	says(w, w->bot, "/librecoin send @bank 4", "/librecoin, mine on|off");
	says(w, w->bot, "/librecoin send Hero 4", "You cannot pay yourself");
	says(w, ann, "/librecoin grant Ann 1000", "/librecoin, mine on|off");
	/* frozen is frozen in both */
	says(w, w->bot, "/economy freeze Ann", "frozen");
	says(w, ann, "/librecoin send Hero 1", "That account is frozen");
	g_assert_cmpint(LIBRE("Ann"), ==, 4);
	line = craft_librecoin_trade(w->server, "Hero", G_MININT64);
	g_assert_nonnull(line);
	g_assert_cmpint(LIBRE("Hero"), ==, 5);
	bot_free(ann);
}

/* a restart: balances from the ledger, the pool, the setting */
static void
test_restart(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

	(void)data;
	says(w, w->bot, "/librecoin grant Hero 77", "Granted Hero 77 librecoin");
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Hero", 5, "granted", NULL));
	says(w, w->bot, "/librecoin mine on", "mine when nothing else needs them");
	seconds(w, 3, 2000.0, CRAFT_RACK_JOB_MINE);
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	g_assert_cmpint(LIBRE("Hero"), ==, 77);
	g_assert_cmpint(craft_economy_balance(w->server, "Hero"), ==, 5);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0);
	says(w, w->bot, "/librecoin", "Servers for anything mine when nothing needs them");
	g_assert_false(bot_chat_contains(w->bot, "and 0.00 in the pool"));
}

/* the two numbers after @before in what @b was last told; FALSE when it was not */
static gboolean
told_place(
	Bot         *b,
	const gchar *before,
	gint        *x,
	gint        *z
){
	guint i;

	for (i = b->chat->len; i-- > 0;)
	{
		const gchar *at = strstr(g_ptr_array_index(b->chat, i), before);

		if (at != NULL && sscanf(at + strlen(before), "%d %d", x, z) == 2)
			return TRUE;
	}
	return FALSE;
}

static guint
somebody(
	Bot *b
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (g_strcmp0(v, "trader_deep") == 0)
			return GPOINTER_TO_UINT(k);
	return 0;
}

static void
go(
	World *w,
	Bot   *b,
	gint   x,
	gint   z
){
	g_autofree gchar *line = g_strdup_printf("/tp %d.5 66 %d.5", x, z);

	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 300);
	bot_pump(b, 300);
}

/* switched off for a while: nothing is mined or traded, nothing is forgotten */
static void
test_off(
	World         *w,
	gconstpointer  data
){
	guint n;

	(void)data;
	says(w, w->bot, "/librecoin grant Hero 77", "Granted Hero 77 librecoin");
	says(w, w->bot, "/librecoin mine on", "mine when nothing else needs them");
	seconds(w, 3, 2000.0, CRAFT_RACK_JOB_MINE);
	for (n = 0; n < 2; n++)
	{
		g_autoptr(GError) error = NULL;

		bot_free(w->bot);
		craft_server_stop(w->server, NULL);
		g_object_unref(w->server);
		craft_config_set_boolean(w->config, "server.librecoin.enabled", n == 1, NULL);
		w->server = craft_server_new(w->config, w->dir);
		craft_server_set_owner(w->server, "Hero");
		g_assert_true(craft_server_start(w->server, FALSE, &error));
		g_assert_no_error(error);
		w->bot = bot_join(w->server, "Hero");
		BOT_WAIT(w->bot, w->bot->id != 0);
		if (n == 0)
		{
			says(w, w->bot, "/librecoin", "There is no librecoin in this world");
			g_assert_cmpint(LIBRE("Hero"), ==, 77);
		}
	}
	says(w, w->bot, "/librecoin", "Servers for anything mine when nothing needs them");
	g_assert_false(bot_chat_contains(w->bot, "and 0.00 in the pool"));
}

/* up to a dealer, a trade, a restart, and the drop */
static void
test_dealers(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	Bot *ann;
	gint at[2];
	gint drop[2];
	guint id;
	guint16 item;
	guint count;
	guint price;
	guint had;
	guint left;
	guint left_now;
	guint16 same;

	(void)data;
	/* what they have is the same for whoever asks, and ends */
	g_assert_true(craft_dealers_offer(w->server, 0, 0, &item, &count, &price, &left));
	g_assert_cmpuint(price, >, 0);
	g_assert_false(craft_dealers_offer(w->server, 0, 9, &same, &count, &price, &left));
	g_assert_false(craft_dealers_offer(w->server, 99, 0, &same, &count, &price, &left));
	g_assert_true(craft_dealers_offer(w->server, 0, 0, &item, &count, &price, &left));
	says(w, w->bot, "/librecoin dealers", "on the Moon");
	g_assert_true(told_place(w->bot, "The broker: at ", &at[0], &at[1]));
	go(w, w->bot, at[0] + 2, at[1]);
	BOT_WAIT(w->bot, (id = somebody(w->bot)) != 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, FALSE));
	BOT_WAIT(w->bot, g_strcmp0(w->bot->container_kind, "trade_stall") == 0);
	g_assert_cmpuint(w->bot->container[0].item, ==, ITEM("librecoin"));
	g_assert_cmpuint(w->bot->container[0].count, ==, price);
	g_assert_cmpuint(w->bot->container[1].item, ==, item);
	/* nothing for nothing, and coins do not count */
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Hero", 100000, "granted", NULL));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 201u, (guint)CRAFT_CLICK_LEFT));
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Not enough librecoin"));
	g_assert_true(craft_economy_transfer_in(w->server, CRAFT_CURRENCY_LIBRECOIN, "@bank", "Hero", 5000, "granted", NULL));
	/* an empty row, and one past the end */
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + 17u, (guint)CRAFT_CLICK_LEFT));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + 9999u, (guint)CRAFT_CLICK_LEFT));
	bot_pump(w->bot, 200);
	g_assert_cmpint(LIBRE("Hero"), ==, 5000);
	/* a shift click is one trade too: these are dear */
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 201u, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(w->bot, told_place(w->bot, "It waits for you at ", &drop[0], &drop[1]));
	g_assert_cmpint(LIBRE("Hero"), ==, 5000 - (gint64)price);
	g_assert_true(craft_dealers_offer(w->server, 0, 0, &same, &count, &price, &left_now));
	g_assert_cmpuint(left_now, ==, left - 1);
	g_assert_cmpfloat(hypot(drop[0] - at[0], drop[1] - at[1]), >=, 58.0);
	/* it is in their list of places */
	BOT_WAIT(w->bot, w->bot->quests_count > 0);
	/* a restart: paid, sold and waiting */
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->inv_updates > 0);
	g_assert_cmpint(LIBRE("Hero"), ==, 5000 - (gint64)price);
	g_assert_true(craft_dealers_offer(w->server, 0, 0, &same, &count, &price, &left_now));
	g_assert_cmpuint(same, ==, item);
	g_assert_cmpuint(left_now, ==, left - 1);
	had = bot_count(w->bot, item);
	/* somebody else at the drop finds nothing */
	ann = bot_join(w->server, "Ann");
	BOT_WAIT(ann, ann->id != 0 && ann->inv_updates > 0);
	{
		g_autofree gchar *line = g_strdup_printf("/tp Ann %d.5 66 %d.5", drop[0], drop[1]);

		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	}
	bot_pump(w->bot, 1500);
	bot_pump(ann, 1500);
	g_assert_cmpuint(bot_count(ann, item), ==, 0);
	g_assert_false(bot_chat_contains(ann, "Your drop"));
	go(w, w->bot, drop[0], drop[1]);
	BOT_WAIT(w->bot, bot_count(w->bot, item) == had + count);
	bot_pump(w->bot, 1500);
	g_assert_cmpuint(bot_count(w->bot, item), ==, had + count);
	bot_free(ann);
}

/* ── what only dealers have ──────────────────────────────────────────── */

/* a sea to 64, land from X 100 on */
static void
sea(
	gint              x,
	gint              y,
	gint              z,
	CraftVehicleCell *out,
	gpointer          data
){
	(void)z;
	(void)data;
	memset(out, 0, sizeof(*out));
	out->grip = 0.8;
	out->speed = 1.0;
	out->solid = y < ((x >= 100) ? 64 : 40);
	out->water = !out->solid && y < 64;
	out->surface = out->water ? 1.0 : 0.0;
}

/* the bike rides over water at full speed, where an ATV sinks */
static void
test_hover(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftVehicleTable) table = craft_vehicle_table_load(NULL, &error);
	static const gchar *const names[] = { "hover_bike", "atv" };
	guint i;

	g_assert_no_error(error);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		const CraftVehicleSpec *spec = craft_vehicle_table_lookup(table, names[i]);
		CraftVehicleState st;
		CraftVehicleInput in;
		guint n;

		memset(&st, 0, sizeof(st));
		memset(&in, 0, sizeof(in));
		st.pos[0] = 104.0;
		st.pos[1] = 64.0;
		st.yaw = 90.0;       /* towards -X */
		st.fuel = spec->tank;
		in.throttle = 1.0;
		for (n = 0; n < 120; n++)
			craft_vehicle_step(spec, &st, &in, sea, NULL, 0.05);
		g_assert_cmpfloat(st.pos[0], <, 100.0);
		if (i == 0)
		{
			g_assert_cmpfloat(fabs(st.pos[1] - 64.0), <, 0.01);
			g_assert_cmpfloat(st.speed, >, 20.0);
		}
		else
			g_assert_cmpfloat(st.pos[1], <, 63.0);
	}
}

static gboolean
screen_has(
	Bot         *b,
	const gchar *text
){
	g_autoptr(GVariant) term = (b->container_props != NULL) ? g_variant_lookup_value(b->container_props, "term", G_VARIANT_TYPE("as")) : NULL;
	gsize i;

	for (i = 0; term != NULL && i < g_variant_n_children(term); i++)
	{
		const gchar *line;

		g_variant_get_child(term, i, "&s", &line);
		if (strstr(line, text) != NULL)
			return TRUE;
	}
	return FALSE;
}

/* @item into the first hotbar slot, that slot in hand */
static void
hold(
	World       *w,
	const gchar *item
){
	g_autofree gchar *give = g_strdup_printf("/give Hero %s 1", item);
	guint i;

	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", give));
	BOT_WAIT(w->bot, bot_count(w->bot, ITEM(item)) > 0);
	for (i = 0; i < 9 && w->bot->inv[i].item != ITEM(item); i++)
		;
	g_assert_cmpuint(i, <, 9);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	bot_pump(w->bot, 100);
}

static void
wear(
	World       *w,
	const gchar *item
){
	guint i;

	hold(w, item);
	for (i = 0; i < 9 && w->bot->inv[i].item != ITEM(item); i++)
		;
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", i, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(w->bot, w->bot->armour[CRAFT_ARMOUR_CHEST].item == ITEM(item));
}

/* a suit that is hard to see */
static void
test_stealth(
	World         *w,
	gconstpointer  data
){
	(void)data;
	g_assert_false(craft_server_find_session(w->server, "Hero")->hidden);
	wear(w, "stealth_suit");
	BOT_WAIT(w->bot, craft_server_find_session(w->server, "Hero")->hidden);
}

/* eighteen blocks down; TRUE: it hurt */
static gboolean
falls(
	World *w
){
	g_autofree gchar *up = g_strdup_printf("/tp %d.5 83 %d.5", w->x, w->z);
	gdouble y;

	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", up));
	bot_pump(w->bot, 150);
	for (y = 82.5; y > 65.0; y -= 0.5)
	{
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, y, w->z + 0.5, 0.0, 0.0, FALSE));
		bot_pump(w->bot, 15);
	}
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 0.0, 0.0, TRUE));
	bot_pump(w->bot, 400);
	return w->bot->health < 15.0;
}

/* armour that lands on its own legs */
static void
test_powered(
	World         *w,
	gconstpointer  data
){
	gdouble hurt;

	(void)data;
	/* without it that hurts */
	g_assert_true(falls(w));
	hurt = w->bot->health;
	wear(w, "powered_armour");
	(void)falls(w);
	g_assert_cmpfloat(w->bot->health, >=, hurt);
}

/* off a cliff at the same height for ever: not believed */
static void
test_level(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *top = g_strdup_printf("/fill %d 90 %d %d 90 %d stone", w->x - 3, w->z - 3, w->x + 3, w->z + 3);
	g_autofree gchar *up = g_strdup_printf("/tp %d.5 91 %d.5", w->x, w->z);
	g_autofree gchar *bike = g_strdup_printf("/summon hover_bike %d.5 91 %d.5", w->x, w->z - 1);
	const gdouble *at;
	guint i;

	(void)data;
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", top));
	BOT_WAIT(w->bot, bot_block(w->bot, w->x, 90, w->z) > 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", up));
	bot_pump(w->bot, 200);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", bike));
	bot_pump(w->bot, 400);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/ride hover_bike"));
	BOT_WAIT(w->bot, w->bot->mount_id != 0);
	bot_pump(w->bot, 200);
	for (i = 1; i <= 200; i++)
	{
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", w->bot->mount_id, w->x + 0.5, 91.0, w->z - 0.5 - i * 0.5, 0.0, 0.0));
		bot_pump(w->bot, 25);
	}
	at = craft_server_find_session(w->server, "Hero")->pos;
	/* it went off the edge, but by far not the hundred blocks it was told */
	g_assert_cmpfloat(at[2], <, w->z - 4.0);
	g_assert_cmpfloat(at[2], >, w->z - 60.0);
	/* and it was put down on the ground, not a little lower in the air */
	for (i = 0; i < 40 && craft_server_find_session(w->server, "Hero")->pos[1] > 67.0; i++)
	{
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", w->bot->mount_id, at[0], at[1], at[2], 0.0, 0.0));
		bot_pump(w->bot, 100);
	}
	g_assert_cmpfloat(craft_server_find_session(w->server, "Hero")->pos[1], <, 67.0);
}

/* a portable reactor burns uranium and nothing else */
static void
test_reactor(
	World         *w,
	gconstpointer  data
){
	static const gchar *const blocks[] = { "portable_reactor", "cable", "workstation" };
	CraftComputeTotals have;
	guint i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(blocks); i++)
	{
		g_autofree gchar *fill = g_strdup_printf("/fill %d 65 %d %d 65 %d %s", w->x + 2 + (gint)i, w->z, w->x + 2 + (gint)i, w->z, blocks[i]);

		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", fill));
		BOT_WAIT(w->bot, AT(2 + (gint)i, 65) == BLOCK(blocks[i]));
	}
	{
		g_autofree gchar *own = g_strdup_printf("/own %d 65 %d", w->x + 4, w->z);
		g_autofree gchar *coal = g_strdup_printf("/put %d 65 %d coal 8 0", w->x + 2, w->z);
		g_autofree gchar *fuel = g_strdup_printf("/put %d 65 %d enriched_uranium 1 0", w->x + 2, w->z);

		says(w, w->bot, own, "");
		/* an operator can put coal there; it does not burn */
		says(w, w->bot, coal, "into slot 0");
		bot_pump(w->bot, 3000);
		craft_compute_totals(w->server, "hero", &have);
		g_assert_cmpfloat(have.gpu, ==, 0.0);
		says(w, w->bot, fuel, "into slot 0");
		for (i = 0; i < 40; i++)
		{
			bot_pump(w->bot, 250);
			craft_compute_totals(w->server, "hero", &have);
			if (have.gpu > 0.0)
				break;
		}
		g_assert_cmpfloat(have.gpu, >, 0.0);
	}
}

/* ticks a robot takes for thirty moves, never out of reach */
static guint64
climb(
	World       *w,
	const gchar *mark
){
	g_autofree gchar *line = g_strdup_printf("=(function() for i=1,15 do robot.up() robot.down() end return '%s' .. 'over' end)()", mark);
	g_autofree gchar *done = g_strconcat(mark, "over", NULL);
	guint64 from = w->server->ticks;
	guint i;

	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_COMPUTER_INPUT, "(ss)", "paste", line));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_COMPUTER_INPUT, "(ss)", "key", "enter"));
	for (i = 0; i < 1200 && !screen_has(w->bot, done); i++)
		bot_pump(w->bot, 10);
	if (!screen_has(w->bot, done) && w->bot->container_props != NULL)
	{
		g_autoptr(GVariant) term = g_variant_lookup_value(w->bot->container_props, "term", NULL);
		g_autofree gchar *all = (term != NULL) ? g_variant_print(term, FALSE) : NULL;

		g_printerr("%s\n", all != NULL ? all : "no screen");
	}
	g_assert_true(screen_has(w->bot, done));
	return w->server->ticks - from;
}

/* the module: twice as quick */
static void
test_overclock(
	World         *w,
	gconstpointer  data
){
	guint id = 0;
	guint slot;
	guint64 before;
	guint64 after;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	(void)data;
	hold(w, "worker_robot");
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->bot->spawn[0], 65.0, w->bot->spawn[2], 0.0, -40.0, TRUE));
	bot_pump(w->bot, 100);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
	BOT_WAIT(w->bot, bot_count(w->bot, ITEM("worker_robot")) == 0);
	bot_pump(w->bot, 300);
	g_hash_table_iter_init(&iter, w->bot->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (g_strcmp0(v, "robot") == 0)
			id = GPOINTER_TO_UINT(k);
	g_assert_cmpuint(id, !=, 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, FALSE));
	BOT_WAIT(w->bot, g_strcmp0(w->bot->container_kind, "computer") == 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "start", ""));
	BOT_WAIT(w->bot, screen_has(w->bot, "Type 'help'"));
	before = climb(w, "one");
	hold(w, "overclock_module");
	for (slot = 0; slot < 9 && w->bot->inv[slot].item != ITEM("overclock_module"); slot++)
		;
	/* its cargo is 16, its tool the 17th, its upgrades after that */
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", slot, (guint)CRAFT_CLICK_LEFT));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + 17u, (guint)CRAFT_CLICK_LEFT));
	BOT_WAIT(w->bot, w->bot->container[17].item == ITEM("overclock_module"));
	after = climb(w, "two");
	g_test_message("%" G_GUINT64_FORMAT " ticks, then %" G_GUINT64_FORMAT, before, after);
	g_assert_cmpuint(after, <, before * 3 / 4);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
#define ADD(name, func) g_test_add("/librecoin/" name, World, NULL, world_setup, func, world_teardown)
	g_test_add_func("/librecoin/rules", test_rules);
	g_test_add_func("/librecoin/bad-rules", test_bad_rules);
	ADD("mining", test_mining);
	ADD("exchange", test_exchange);
	ADD("restart", test_restart);
	ADD("dealers", test_dealers);
	ADD("off", test_off);
	g_test_add_func("/librecoin/hover", test_hover);
	ADD("level", test_level);
	ADD("stealth", test_stealth);
	ADD("powered", test_powered);
	ADD("overclock", test_overclock);
	/* (with electricity) */
	g_test_add("/librecoin/reactor", World, "power", world_setup, test_reactor, world_teardown);
	return g_test_run();
}
