/* test-quests.c - contracts (0.64)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A trader (a stall and its merchant) offers three contracts a day, the
 * same three to everyone at its stall; a fetch contract taken and handed
 * in pays coins and standing; a clear contract counts the kills of its
 * faction (and not others) and pays when done; five at most; abandoning
 * drops one; offers are taken at the trader only; the client is told
 * (QUESTS); contracts outlive a restart.
 */

#include "librecraft.h"
#include "craft-test-bot.h"

#include <math.h>
#include <string.h>

typedef struct
{
	gchar             *dir;
	gchar             *mods;
	CraftConfig       *config;
	CraftServer       *server;
	Bot               *bot;
	CraftItemRegistry *items;
	LrgVoxelBlockRegistry *reg;
	gint               x;   /* the stall */
	gint               z;
	guint              trader;
} World;

#define ITEM(n) craft_item_registry_lookup(w->items, (n))

static void
write_file(
	const gchar *dir,
	const gchar *name,
	const gchar *text
){
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);

	g_mkdir_with_parents(parent, 0755);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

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
	bot_pump(w->bot, 200);
}

static guint
kind_id(
	Bot         *b,
	const gchar *kind
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (g_strcmp0(v, kind) == 0)
			return GPOINTER_TO_UINT(k);
	return 0;
}

static void
start(
	World *w
){
	g_autoptr(GError) error = NULL;

	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0);
	BOT_WAIT(w->bot, bot_block(w->bot, (gint)floor(w->bot->spawn[0]), 64, (gint)floor(w->bot->spawn[2])) >= 0);
	bot_pump(w->bot, 300);
}

static void
stop(
	World *w
){
	bot_free(w->bot);
	w->bot = NULL;
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
}

static void
setup(
	World         *w,
	gconstpointer  data
){
	const gchar *paths[2];
	const gchar *disabled[] = { NULL };
	guint n;

	w->dir = bot_tmp_dir();
	w->mods = g_build_filename(w->dir, "mods", NULL);
	write_file(w->mods, "qmode/mod.yaml", "id: qmode\nversion: \"1\"\nside: server\napi: 1\n");
	write_file(w->mods, "qmode/modes/quest-test.yaml",
	           (data == NULL) ? "extends: survival\nlabel: Quest test\ndescription: contracts\nworld: { generator: flat }\n"
	                            "factions: [villagers, scavs]\nsystems: { monsters: false }\n"
	                          : "extends: survival\nlabel: Quest test\ndescription: contracts\nworld: { generator: flat }\n"
	                            "systems: { monsters: false }\n");
	paths[0] = w->mods;
	paths[1] = NULL;
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.mode", "quest-test", NULL);
	craft_config_set_string(w->config, "server.world.seed", "5", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 3, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_string_list(w->config, "server.mods.paths", paths, NULL);
	craft_config_set_string_list(w->config, "server.mods.disabled", disabled, NULL);
	w->reg = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->reg, NULL, NULL);
	start(w);
	/* a merchant's stall (1) facing south (2 << 8) beside the spawn */
	w->x = (gint)floor(w->bot->spawn[0]) + 3;
	w->z = (gint)floor(w->bot->spawn[2]);
	commandf(w, "/gamemode creative");
	commandf(w, "/fill %d 65 %d %d 65 %d trade_stall 513", w->x, w->z, w->x, w->z);
	for (n = 0; n < 200 && (w->trader = kind_id(w->bot, "trader_merchant")) == 0; n++)
		bot_pump(w->bot, 100);
	g_assert_cmpuint(w->trader, !=, 0);
	commandf(w, "/gamemode survival");
}

static void
teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	if (w->bot != NULL)
		stop(w);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->reg);
	bot_rm_rf(w->dir);
	g_free(w->dir);
	g_free(w->mods);
}

/* sneak and use the trader: its offers (and hand in what is due) */
static void
ask(
	World *w
){
	g_ptr_array_set_size(w->bot->chat, 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", w->trader, TRUE));
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Work, if you want it") || (bot_chat_contains(w->bot, "Nothing for you") || bot_chat_contains(w->bot, "Come back tomorrow")));
	bot_pump(w->bot, 200);
}

/* the number of the offer whose line has @text, or 0 */
static guint
offer_with(
	Bot         *b,
	const gchar *text
){
	guint i;

	for (i = 0; i < b->chat->len; i++)
	{
		const gchar *line = g_ptr_array_index(b->chat, i);

		if (strstr(line, text) != NULL && line[0] == ' ' && g_ascii_isdigit(line[2]))
			return (guint)(line[2] - '0');
	}
	return 0;
}

static gchar *
offers_text(
	Bot *b
){
	GString *t = g_string_new(NULL);
	guint i;

	for (i = 0; i < b->chat->len; i++)
		if (((const gchar *)g_ptr_array_index(b->chat, i))[0] == ' ')
			g_string_append(t, g_ptr_array_index(b->chat, i));
	return g_string_free(t, FALSE);
}

/* three offers, the same twice; different the next day */
static void
test_offers(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *first = NULL;
	g_autofree gchar *again = NULL;
	guint lines = 0;
	guint i;

	(void)data;
	ask(w);
	first = offers_text(w->bot);
	for (i = 0; i < w->bot->chat->len; i++)
		if (((const gchar *)g_ptr_array_index(w->bot->chat, i))[0] == ' ')
			lines++;
	g_assert_cmpuint(lines, ==, 3);
	ask(w);
	again = offers_text(w->bot);
	g_assert_cmpstr(first, ==, again);
	/* far from the trader, an offer is not taken */
	commandf(w, "/tp ~40 ~ ~");
	commandf(w, "/contract accept 1");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "go back to the trader"));
}

/* a world without factions has work too (0.97): jobs that are nobody's */
static void
test_open(
	World         *w,
	gconstpointer  data
){
	(void)data;
	ask(w);
	g_assert_nonnull(strstr(offers_text(w->bot), "2. "));
	commandf(w, "/contract accept 1");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Taken:"));
}

/* 0.68: each offer once a day: dropped, over a restart, not offered again;
 * the next day there is work again */
static void
test_once(
	World         *w,
	gconstpointer  data
){
	guint i;

	(void)data;
	commandf(w, "/time set noon");
	ask(w);
	commandf(w, "/contract accept 1");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Taken:"));
	commandf(w, "/contract abandon 1");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Dropped:"));
	ask(w);
	g_assert_nonnull(strstr(offers_text(w->bot), "2. "));
	g_assert_null(strstr(offers_text(w->bot), "3. "));
	stop(w);
	start(w);
	for (i = 0; i < 300 && (w->trader = kind_id(w->bot, "trader_merchant")) == 0; i++)
		bot_pump(w->bot, 100);
	g_assert_cmpuint(w->trader, !=, 0);
	ask(w);
	g_assert_null(strstr(offers_text(w->bot), "3. "));
	commandf(w, "/contract accept 1");
	commandf(w, "/contract accept 1");
	ask(w);
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Come back tomorrow"));
	commandf(w, "/time add 24000");
	ask(w);
	g_assert_nonnull(strstr(offers_text(w->bot), "3. "));
}

/* a fetch: taken, the goods brought, paid in coins */
static void
test_fetch(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint day;
	guint n = 0;
	const gchar *items[] = { "canned_beans", "canned_soup", "bread", "bandage", "painkillers", "antibiotics",
	                         "gasoline_canister", "diesel_canister", "iron_ingot", "copper_wire" };
	const gchar *wanted = NULL;
	guint i;

	(void)data;
	/* a day whose offers have a fetch job */
	for (day = 0; day < 20 && n == 0; day++)
	{
		commandf(w, "/time add 24000");
		ask(w);
		n = offer_with(b, "Bring");
	}
	g_assert_cmpuint(n, >, 0);
	commandf(w, "/contract accept %u", n);
	BOT_WAIT(b, bot_chat_contains(b, "Taken: Bring"));
	/* QUESTS: the client has it */
	BOT_WAIT(b, b->quests_packets > 0 && b->quests_count == 1);
	/* what it wants, and how many */
	{
		guint want = 0;
		const gchar *taken = NULL;

		for (i = 0; i < b->chat->len; i++)
			if (g_str_has_prefix(g_ptr_array_index(b->chat, i), "Taken: Bring "))
				taken = g_ptr_array_index(b->chat, i);
		g_assert_nonnull(taken);
		want = (guint)g_ascii_strtoull(taken + strlen("Taken: Bring "), NULL, 10);
		for (i = 0; i < G_N_ELEMENTS(items); i++)
		{
			/* (as people say it: "copper wire", 0.97) */
			g_autofree gchar *said = g_strdelimit(g_strdup(items[i]), "_", ' ');

			if (strstr(taken, said) != NULL)
				wanted = items[i];
		}
		g_assert_nonnull(wanted);
		g_assert_null(strchr(taken, '_'));
		commandf(w, "/give Hero %s %u", wanted, want);
		BOT_WAIT(b, bot_count(b, ITEM(wanted)) == want);
	}
	ask(w);
	BOT_WAIT(b, bot_chat_contains(b, "Contract done: Bring"));
	BOT_WAIT(b, bot_count(b, ITEM("coin")) > 0);
	g_assert_cmpuint(bot_count(b, ITEM(wanted)), ==, 0);
	BOT_WAIT(b, b->quests_count == 0);
	/* the standing went up */
	commandf(w, "/rep");
	BOT_WAIT(b, bot_chat_contains(b, "Villagers +"));
	g_assert_false(bot_chat_contains(b, "Villagers +0 "));
}

/* a clear: scavs count, villagers do not; paid when done; kept over a restart */
static void
test_clear(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint day;
	guint n = 0;
	guint need = 0;
	guint i;
	guint k;

	(void)data;
	for (day = 0; day < 30 && n == 0; day++)
	{
		commandf(w, "/time add 24000");
		ask(w);
		n = offer_with(b, "Drive off");
	}
	g_assert_cmpuint(n, >, 0);
	commandf(w, "/contract accept %u", n);
	BOT_WAIT(b, bot_chat_contains(b, "Taken: Drive off"));
	for (i = 0; i < b->chat->len; i++)
		if (g_str_has_prefix(g_ptr_array_index(b->chat, i), "Taken: Drive off "))
			need = (guint)g_ascii_strtoull((const gchar *)g_ptr_array_index(b->chat, i) + strlen("Taken: Drive off "), NULL, 10);
	g_assert_cmpuint(need, >=, 3);
	/* kept over a restart */
	commandf(w, "/save");
	stop(w);
	start(w);
	b = w->bot;
	BOT_WAIT(b, b->quests_count == 1);
	commandf(w, "/contracts");
	BOT_WAIT(b, bot_chat_contains(b, "(0/"));
	/* a villager killed: does not count */
	commandf(w, "/summon villager_guard ~3 ~ ~");
	bot_pump(b, 500);
	commandf(w, "/kill people 16");
	bot_pump(b, 500);
	g_ptr_array_set_size(b->chat, 0);
	commandf(w, "/contracts");
	BOT_WAIT(b, bot_chat_contains(b, "(0/"));
	/* scavs, one at a time */
	for (k = 0; k < need; k++)
	{
		commandf(w, "/summon scav ~3 ~ ~");
		bot_pump(b, 400);
		commandf(w, "/kill people 16");
		bot_pump(b, 400);
	}
	BOT_WAIT(b, bot_chat_contains(b, "Contract done: Drive off"));
	BOT_WAIT(b, bot_count(b, ITEM("coin")) > 0);
}

/* five at most; abandoning one */
static void
test_limits(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint day;
	guint taken = 0;

	(void)data;
	for (day = 0; day < 40 && taken < 5; day++)
	{
		guint i;

		commandf(w, "/time add 24000");
		ask(w);
		for (i = 1; i <= 3 && taken < 5; i++)
		{
			guint before = b->chat->len;

			commandf(w, "/contract accept 1");
			bot_pump(b, 200);
			for (; before < b->chat->len; before++)
				if (g_str_has_prefix(g_ptr_array_index(b->chat, before), "Taken:"))
					taken++;
		}
	}
	g_assert_cmpuint(taken, ==, 5);
	ask(w);
	commandf(w, "/contract accept 1");
	BOT_WAIT(b, bot_chat_contains(b, "you have 5 already"));
	commandf(w, "/contract abandon 1");
	BOT_WAIT(b, bot_chat_contains(b, "Dropped:"));
	BOT_WAIT(b, b->quests_count == 4);
}


/* a delivery in a city world: a parcel to the nearest other town; handed
 * in at a trader there */
static void
test_deliver(
	World         *w,
	gconstpointer  data
){
	Bot *b;
	guint day;
	guint n = 0;
	gdouble dx = 0.0;
	gdouble dz = 0.0;
	guint i;
	guint k;
	guint dest_trader = 0;

	(void)data;
	stop(w);
	bot_rm_rf(w->dir);
	g_mkdir_with_parents(w->dir, 0755);
	write_file(w->mods, "qmode/mod.yaml", "id: qmode\nversion: \"1\"\nside: server\napi: 1\n");
	write_file(w->mods, "qmode/modes/quest-test.yaml",
	           "extends: survival\nlabel: Quest test\ndescription: contracts\nworld: { generator: city }\n"
	           "factions: [villagers]\nsystems: { monsters: false }\n");
	craft_config_set_string(w->config, "server.world.seed", "librecraft", NULL);
	start(w);
	b = w->bot;
	w->x = (gint)floor(b->spawn[0]) + 3;
	w->z = (gint)floor(b->spawn[2]);
	commandf(w, "/gamemode creative");
	commandf(w, "/fill %d %d %d %d %d %d trade_stall 513", w->x, (gint)floor(b->spawn[1]), w->z, w->x, (gint)floor(b->spawn[1]), w->z);
	for (k = 0; k < 300 && (w->trader = kind_id(b, "trader_merchant")) == 0; k++)
		bot_pump(b, 100);
	g_assert_cmpuint(w->trader, !=, 0);
	for (day = 0; day < 30 && n == 0; day++)
	{
		commandf(w, "/time add 24000");
		ask(w);
		n = offer_with(b, "Deliver a parcel to");
	}
	g_assert_cmpuint(n, >, 0);
	commandf(w, "/contract accept %u", n);
	BOT_WAIT(b, bot_chat_contains(b, "Taken: Deliver a parcel to"));
	BOT_WAIT(b, bot_count(b, ITEM("parcel")) == 1);
	for (i = 0; i < b->chat->len; i++)
	{
		const gchar *line = g_ptr_array_index(b->chat, i);

		if (g_str_has_prefix(line, "Taken: Deliver a parcel to "))
		{
			gchar *end = NULL;

			dx = g_ascii_strtod(line + strlen("Taken: Deliver a parcel to "), &end);
			dz = g_ascii_strtod(end, NULL);
		}
	}
	g_assert_cmpfloat(fabs(dx - b->spawn[0]) + fabs(dz - b->spawn[2]), >, 256.0);
	/* there: a stall of its own, and the parcel handed in */
	commandf(w, "/tp %.0f 200 %.0f", dx, dz);
	bot_pump(b, 2000);
	commandf(w, "/fill %.0f 199 %.0f %.0f 199 %.0f trade_stall 513", dx + 2, dz, dx + 2, dz);
	for (k = 0; k < 300 && dest_trader == 0; k++)
	{
		GHashTableIter iter;
		gpointer key;
		gpointer v;

		bot_pump(b, 100);
		g_hash_table_iter_init(&iter, b->entities);
		while (g_hash_table_iter_next(&iter, &key, &v))
			if (g_strcmp0(v, "trader_merchant") == 0 && GPOINTER_TO_UINT(key) != w->trader)
				dest_trader = GPOINTER_TO_UINT(key);
	}
	g_assert_cmpuint(dest_trader, !=, 0);
	w->trader = dest_trader;
	commandf(w, "/gamemode survival");
	ask(w);
	BOT_WAIT(b, bot_chat_contains(b, "Contract done: Deliver a parcel"));
	g_assert_cmpuint(bot_count(b, ITEM("parcel")), ==, 0);
	BOT_WAIT(b, bot_count(b, ITEM("coin")) > 0);
}

/* a trader is used from beside it: INTERACT names it by id from anywhere in
 * the region, and from 24 blocks off it gives no offers and takes no hand-in
 * (CWE-862); /contract with nothing taken answers, every time (CWE-401) */
static void
test_reach(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint i;

	(void)data;
	commandf(w, "/gamemode creative");
	commandf(w, "/tp %d 70 %d", w->x + 24, w->z);
	bot_pump(b, 1500);
	commandf(w, "/gamemode survival");
	g_ptr_array_set_size(b->chat, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", w->trader, TRUE));
	bot_pump(b, 1500);
	g_assert_false(bot_chat_contains(b, "Work, if you want it"));
	g_assert_false(bot_chat_contains(b, "Nothing for you"));
	/* the same from beside it works */
	commandf(w, "/tp %d 70 %d", w->x, w->z + 2);
	bot_pump(b, 1500);
	ask(w);
	g_assert_true(bot_chat_contains(b, "Work, if you want it") || bot_chat_contains(b, "Nothing for you"));
	/* no contracts: the list answers each time */
	for (i = 0; i < 3; i++)
	{
		g_ptr_array_set_size(b->chat, 0);
		commandf(w, "/contract");
		BOT_WAIT(b, bot_chat_contains(b, "No contracts"));
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/quests/offers", World, NULL, setup, test_offers, teardown);
	g_test_add("/quests/open", World, "no factions", setup, test_open, teardown);
	g_test_add("/quests/once", World, NULL, setup, test_once, teardown);
	g_test_add("/quests/fetch", World, NULL, setup, test_fetch, teardown);
	g_test_add("/quests/clear", World, NULL, setup, test_clear, teardown);
	g_test_add("/quests/limits", World, NULL, setup, test_limits, teardown);
	g_test_add("/quests/deliver", World, NULL, setup, test_deliver, teardown);
	g_test_add("/quests/reach", World, NULL, setup, test_reach, teardown);
	return g_test_run();
}
