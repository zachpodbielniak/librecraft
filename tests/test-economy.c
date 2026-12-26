/* test-economy.c - the player economy (0.50): accounts, payments and their
 * limits, frozen accounts, the bank, a vending machine's sale to another
 * player, the ledger saved and replayed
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

static gint
slot_of(
	Bot     *b,
	guint16  item
){
	guint i;

	for (i = 0; i < 36; i++)
		if (b->inv[i].item == item && b->inv[i].count > 0)
			return (gint)i;
	return -1;
}

#define BAL(name) craft_economy_balance(w->server, (name))

/* payments: grants, /pay, and every limit */
static void
test_pay(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *why = NULL;

	(void)data;
	g_assert_cmpint(BAL("Hero"), ==, 0);
	command(w, "/economy grant Hero 500");
	WAIT_FOR(w, 5, BAL("Hero") == 500);
	command(w, "/pay Bob 120");
	WAIT_FOR(w, 5, BAL("bob") == 120);
	g_assert_cmpint(BAL("Hero"), ==, 380);
	/* more than there is, nothing, oneself, a bad name: refused */
	command(w, "/pay Bob 1000");
	command(w, "/pay Bob 0");
	command(w, "/pay Hero 5");
	command(w, "/pay ../x 5");
	bot_pump(w->bot, 300);
	g_assert_cmpint(BAL("Hero"), ==, 380);
	g_assert_cmpint(BAL("Bob"), ==, 120);
	/* the cap on one payment */
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Hero", 200000, "test", NULL));
	g_assert_false(craft_economy_transfer(w->server, "Hero", "Bob", 150000, "test", &why));
	g_assert_nonnull(why);
	/* a frozen account neither pays nor is paid */
	command(w, "/economy freeze Bob");
	g_assert_false(craft_economy_transfer(w->server, "Hero", "Bob", 1, "test", NULL));
	g_assert_false(craft_economy_transfer(w->server, "Bob", "Hero", 1, "test", NULL));
	command(w, "/economy thaw Bob");
	g_assert_true(craft_economy_transfer(w->server, "Bob", "Hero", 20, "test", NULL));
	g_assert_cmpint(BAL("Bob"), ==, 100);
}

/* the bank: coins in and out, only beside a terminal */
static void
test_bank(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint16 coin = ITEM("coin");

	(void)data;
	command(w, "/give Hero coin 40");
	BOT_WAIT(b, bot_count(b, coin) == 40);
	command(w, "/bank deposit");
	bot_pump(b, 300);
	g_assert_cmpint(BAL("Hero"), ==, 0);
	command(w, "/fill %d 65 %d %d 65 %d bank_terminal", w->x + 2, w->z, w->x + 2, w->z);
	BOT_WAIT(b, bot_block(b, w->x + 2, 65, w->z) == (gint)ITEM("bank_terminal"));
	command(w, "/bank deposit");
	WAIT_FOR(w, 5, BAL("Hero") == 40);
	BOT_WAIT(b, bot_count(b, coin) == 0);
	command(w, "/bank withdraw 15");
	BOT_WAIT(b, bot_count(b, coin) == 15);
	g_assert_cmpint(BAL("Hero"), ==, 25);
	command(w, "/bank withdraw 100");
	bot_pump(b, 300);
	g_assert_cmpuint(bot_count(b, coin), ==, 15);
}

/* a vending machine: its owner stocks it and sets a price; another player buys */
static void
test_vending(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	Bot *bob;
	gint x = w->x + 2;
	gint z = w->z;
	guint16 iron = ITEM("iron_ingot");

	(void)data;
	command(w, "/give Hero vending_machine 1");
	BOT_WAIT(b, slot_of(b, ITEM("vending_machine")) >= 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("vending_machine"))));
	bot_pump(b, 50);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, z, ITEM("vending_machine")));
	BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)ITEM("vending_machine"));
	command(w, "/give Hero iron_ingot 20");
	BOT_WAIT(b, slot_of(b, iron) >= 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, iron)));
	bot_pump(b, 50);
	command(w, "/vend price 5");
	command(w, "/vend stock");
	BOT_WAIT(b, bot_count(b, iron) == 0);

	/* Bob, with 100 coins, buys ten */
	bob = bot_join(w->server, "Bob");
	BOT_WAIT(bob, bob->id != 0 && bob->inv_updates > 0);
	BOT_WAIT(bob, bot_block(bob, x, 65, z) > 0);
	bot_send(bob, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, 65.0, z + 2.5, 0.0, 0.0, TRUE));
	bot_pump(bob, 100);
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Bob", 100, "test", NULL));
	bot_send(bob, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, 65, z));
	BOT_WAIT(bob, bob->container_kind != NULL);
	bot_send(bob, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "buy10", ""));
	BOT_WAIT(bob, bot_count(bob, iron) == 10);
	g_assert_cmpint(BAL("Bob"), ==, 50);
	g_assert_cmpint(BAL("Hero"), ==, 50);
	bot_send(bob, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "buy10", ""));
	BOT_WAIT(bob, bot_count(bob, iron) == 20);
	g_assert_cmpint(BAL("Bob"), ==, 0);
	/* (0.97) coins in the pocket do as well */
	command(w, "/give Bob coin 7");
	BOT_WAIT(bob, bot_count(bob, ITEM("coin")) == 7);
	command(w, "/give Hero iron_ingot 1");
	BOT_WAIT(b, bot_count(b, iron) == 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, iron)));
	bot_pump(b, 50);
	command(w, "/vend stock");
	BOT_WAIT(b, bot_count(b, iron) == 0);
	bot_send(bob, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "buy", ""));
	BOT_WAIT(bob, bot_count(bob, iron) == 21);
	g_assert_cmpuint(bot_count(bob, ITEM("coin")), ==, 2);
	g_assert_cmpint(BAL("Bob"), ==, 0);
	g_assert_cmpint(BAL("Hero"), ==, 105);
	/* nothing left to sell, and no coins: nothing changes hands */
	bot_send(bob, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "buy", ""));
	bot_pump(bob, 300);
	g_assert_cmpuint(bot_count(bob, iron), ==, 21);
	g_assert_cmpint(BAL("Hero"), ==, 105);
	bot_free(bob);
}

/* economy.yaml: the ledger written, and a tampered balance loses to it on loading */
static void
test_ledger(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *path = g_build_filename(w->dir, "economy.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(CraftServer) again = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GString) tampered = NULL;

	(void)data;
	command(w, "/economy grant Hero 70");
	command(w, "/pay Ann 30");
	WAIT_FOR(w, 5, BAL("Ann") == 30);
	command(w, "/save");
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "\"@bank\", \"Hero\", 70, \"granted\"]"));
	g_assert_nonnull(strstr(text, "\"Hero\", \"Ann\", 30, \"pay\"]"));
	bot_free(w->bot);
	w->bot = NULL;
	craft_server_stop(w->server, NULL);
	/* someone gives themselves a fortune in the balances: the ledger stands; a
	 * line spending what was never there is dropped */
	tampered = g_string_new(text);
	g_string_replace(tampered, "\"ann\": 30", "\"ann\": 999999", 1);
	/* (0.78) the board comes after the ledger */
	g_string_replace(tampered, "\nclock:", "\n  - [1, \"Mallory\", \"Ann\", 5000, \"pay\"]\nclock:", 1);
	g_assert_true(g_file_set_contents(path, tampered->str, -1, NULL));
	again = craft_server_new(w->config, w->dir);
	g_assert_true(craft_server_start(again, FALSE, &error));
	g_assert_no_error(error);
	g_assert_cmpint(craft_economy_balance(again, "Ann"), ==, 30);
	g_assert_cmpint(craft_economy_balance(again, "Hero"), ==, 40);
	g_assert_cmpint(craft_economy_balance(again, "Mallory"), ==, 0);
	craft_server_stop(again, NULL);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/economy/pay", World, NULL, world_setup, test_pay, world_teardown);
	g_test_add("/economy/bank", World, NULL, world_setup, test_bank, world_teardown);
	g_test_add("/economy/vending", World, NULL, world_setup, test_vending, world_teardown);
	g_test_add("/economy/ledger", World, NULL, world_setup, test_ledger, world_teardown);
	return g_test_run();
}
