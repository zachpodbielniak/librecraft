/* test-people.c - people and factions (0.57)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A real server with a mode (from a test mod) that has scavs, villagers
 * and PMCs: the kinds of people are mob kinds; a scav goes for a player;
 * a village guard leaves a player be and fights a scav, whose body keeps
 * what it carried; hurting a guard costs standing until the guards turn
 * hostile, and the standing outlives a restart; a guard does not see
 * through stone but does through glass.  In a city world, a village gets
 * its guards when a player comes near, and a compound its garrison and
 * boss; its boss killed, the compound is cleared (settlements.yaml) and
 * stays empty when the player comes back.
 */

#include "librecraft.h"
#include "../src/server/craft-server-private.h"
#include "craft-test-bot.h"

#include <math.h>
#include <string.h>

typedef struct
{
	gchar       *dir;
	gchar       *mods;
	CraftConfig *config;
	CraftServer *server;
	Bot         *bot;
} World;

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
	BOT_WAIT(w->bot, bot_block(w->bot, (gint)floor(w->bot->spawn[0]), (gint)floor(w->bot->spawn[1]) - 1,
	                           (gint)floor(w->bot->spawn[2])) >= 0);
	bot_pump(w->bot, 200);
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

/* a world whose mode has people in it; @city: the city generator */
static void
setup(
	World    *w,
	gboolean  city
){
	const gchar *paths[2];
	const gchar *disabled[] = { NULL };

	w->dir = bot_tmp_dir();
	w->mods = g_build_filename(w->dir, "mods", NULL);
	write_file(w->mods, "peoplemode/mod.yaml", "id: peoplemode\nversion: \"1\"\nside: server\napi: 1\n");
	write_file(w->mods, "peoplemode/modes/people-test.yaml",
	           city ? "extends: survival\nlabel: People test\ndescription: people\nworld: { generator: city }\n"
	                  "factions: [scavs, villagers, pmc, raiders]\nsystems: { monsters: false }\n"
	                : "extends: survival\nlabel: People test\ndescription: people\nworld: { generator: flat }\n"
	                  "factions: [scavs, villagers, pmc, raiders]\nsystems: { monsters: false }\ndeath: { rule: body, body_days: 3 }\n");
	paths[0] = w->mods;
	paths[1] = NULL;
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.mode", "people-test", NULL);
	craft_config_set_string(w->config, "server.world.seed", "librecraft", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.gameplay.spawn_protection", 0, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	/* (this seed begins in a storm, and what hurts the player here is to be people) */
	craft_config_set_boolean(w->config, "server.weather.lightning", FALSE, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	craft_config_set_string_list(w->config, "server.mods.paths", paths, NULL);
	craft_config_set_string_list(w->config, "server.mods.disabled", disabled, NULL);
	start(w);
}

static void
flat_setup(
	World         *w,
	gconstpointer  data
){
	(void)data;
	setup(w, FALSE);
}

static void
city_setup(
	World         *w,
	gconstpointer  data
){
	(void)data;
	setup(w, TRUE);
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
	bot_rm_rf(w->dir);
	g_free(w->dir);
	g_free(w->mods);
}

static void
command(
	World       *w,
	const gchar *line
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 150);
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
	command(w, line);
}

/* waits up to @seconds for @cond, pumping */
#define WAIT_LONG(bot, cond, seconds) \
	G_STMT_START { \
		guint _n; \
		for (_n = 0; _n < (seconds) * 40 && !(cond); _n++) \
			bot_pump((bot), 25); \
		g_assert_true(cond); \
	} G_STMT_END

/* the id of an entity of @kind the bot knows, 0 for none */
static guint
entity_of(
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

/* every kind of person in factions.yaml is a mob kind */
static void
test_kinds(
	World         *w,
	gconstpointer  data
){
	static const gchar *const kinds[] = { "scav", "pmc", "raider", "raider_boss", "villager_guard", "survivor_guard",
	                                      "survivor", "bandit" };
	g_auto(GStrv) all = craft_mob_kind_list();
	guint i;

	(void)data;
	(void)w;
	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
		g_assert_true(g_strv_contains((const gchar *const *)all, kinds[i]));
}

/* a scav goes for a survival player */
static void
test_scav_attacks(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gdouble at[3] = { b->spawn[0] + 5.0, b->spawn[1], b->spawn[2] };

	(void)data;
	commandf(w, "/summon scav %.1f %.1f %.1f", at[0], at[1], at[2]);
	BOT_WAIT(b, bot_count_kind(b, "human") == 1);
	WAIT_LONG(b, b->health < 20.0, 30);
}

/* a guard leaves a player be, and fights a scav; the scav's body keeps its gear */
static void
test_guard(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	commandf(w, "/summon villager_guard %.1f %.1f %.1f", b->spawn[0] + 3.0, b->spawn[1], b->spawn[2]);
	BOT_WAIT(b, bot_count_kind(b, "human") == 1);
	bot_pump(b, 3000);
	g_assert_cmpfloat(b->health, ==, 20.0);
	/* a scav, the player out of the fight (creative: people leave them be) */
	command(w, "/gamemode creative");
	/* (walled in: once in a hundred one of them ran, wounded, and the other after
	 * it, out of sight) */
	{
		gint x = (gint)floor(b->spawn[0]);
		gint y = (gint)floor(b->spawn[1]);
		gint z = (gint)floor(b->spawn[2]);

		commandf(w, "/fill %d %d %d %d %d %d stone", x - 8, y, z - 8, x + 20, y + 3, z - 8);
		commandf(w, "/fill %d %d %d %d %d %d stone", x - 8, y, z + 8, x + 20, y + 3, z + 8);
		commandf(w, "/fill %d %d %d %d %d %d stone", x - 8, y, z - 8, x - 8, y + 3, z + 8);
		commandf(w, "/fill %d %d %d %d %d %d stone", x + 20, y, z - 8, x + 20, y + 3, z + 8);
	}
	commandf(w, "/summon scav %.1f %.1f %.1f", b->spawn[0] + 15.0, b->spawn[1], b->spawn[2]);
	BOT_WAIT(b, bot_count_kind(b, "human") == 2);
	WAIT_LONG(b, bot_count_kind(b, "body") >= 1, 60);
	/* one of them is down: the other still stands */
	g_assert_cmpuint(bot_count_kind(b, "human"), ==, 1);
}

/* how many stacks lie on the one body */
static guint
stacks_on_body(
	World *w
){
	Bot *b = w->bot;
	guint n = 0;
	guint i;
	guint go;

	/* (a machine with much to do opens it later than half a second: once more
	 * then, there is always something on it here) */
	for (go = 0; go < 10 && n == 0; go++)
	{
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
		bot_pump(b, 100);
		memset(b->container, 0, sizeof(b->container));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", entity_of(b, "body"), FALSE));
		bot_pump(b, 500);
		for (i = 0; i < G_N_ELEMENTS(b->container); i++)
			n += b->container[i].count > 0;
	}
	return n;
}

/*
 * a gang does not strip a player's body before they can run back (0.97):
 * nothing for two minutes, then a stack every twenty seconds in all
 */
static void
test_body_left_alone(
	World         *w,
	gconstpointer  data
){
	static const gchar *const things[] = { "bread", "coal", "stick", "iron_ingot", "torch", "leather" };
	Bot *b = w->bot;
	guint i;

	(void)data;
	command(w, "/gamemode creative");
	for (i = 0; i < G_N_ELEMENTS(things); i++)
		commandf(w, "/give Hero %s 3", things[i]);
	for (i = 0; i < 4; i++)
		commandf(w, "/summon scav %.1f %.1f %.1f", b->spawn[0] + ((i & 1) ? 3.0 : -3.0), b->spawn[1], b->spawn[2] + ((i & 2) ? 3.0 : -3.0));
	BOT_WAIT(b, bot_count_kind(b, "human") == 4);
	command(w, "/gamemode survival");
	command(w, "/kill");
	BOT_WAIT(b, b->dead);
	BOT_WAIT(b, bot_count_kind(b, "body") == 1);
	bot_pump(b, 8000);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	BOT_WAIT(b, !b->dead);
	command(w, "/gamemode creative");
	g_assert_cmpuint(stacks_on_body(w), ==, G_N_ELEMENTS(things));
	/* the two minutes are over, and the four of them are back */
	command(w, "/time add 2400");
	for (i = 0; i < 4; i++)
		commandf(w, "/summon scav %.1f %.1f %.1f", b->spawn[0] + ((i & 1) ? 3.0 : -3.0), b->spawn[1], b->spawn[2] + ((i & 2) ? 3.0 : -3.0));
	/* (a hundred ticks a second here: a stack every four seconds) */
	{
		guint left = G_N_ELEMENTS(things);

		for (i = 0; i < 20 && left == G_N_ELEMENTS(things); i++)
		{
			bot_pump(b, 500);
			left = stacks_on_body(w);
		}
		g_assert_cmpuint(left, <, G_N_ELEMENTS(things));
		g_assert_cmpuint(left, >=, G_N_ELEMENTS(things) - 2);
	}
}

/* hurting guards costs standing; enough and they turn; it outlives a restart */
static void
test_reputation(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint guard;
	guint i;

	(void)data;
	command(w, "/rep");
	BOT_WAIT(b, bot_chat_contains(b, "Villagers +0 (peaceful)"));
	commandf(w, "/summon villager_guard %.1f %.1f %.1f", b->spawn[0] + 1.5, b->spawn[1], b->spawn[2]);
	BOT_WAIT(b, (guard = entity_of(b, "human")) != 0);
	/* punch it until the villagers turn (4 standing a hit, hostile below -15);
	 * some punches miss when the machine is busy and it has stepped away */
	for (i = 0; i < 30 && !bot_chat_contains(b, "Villagers will shoot you"); i++)
	{
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_ATTACK, "(u)", guard));
		bot_pump(b, 600);
	}
	g_assert_true(bot_chat_contains(b, "The Villagers will shoot you on sight now."));
	/* and the guard turns on the player */
	WAIT_LONG(b, b->health < 20.0, 30);
	g_ptr_array_set_size(b->chat, 0);
	command(w, "/rep");
	BOT_WAIT(b, bot_chat_contains(b, "(hostile)"));
	/* the standing is kept (the guard goes first: killing it costs standing too) */
	command(w, "/kill people");
	bot_pump(b, 500);
	command(w, "/rep set Hero villagers -42");
	BOT_WAIT(b, bot_chat_contains(b, "stands at -42"));
	stop(w);
	start(w);
	command(w, "/rep");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Villagers -42 (hostile)"));
}

/* a guard does not see through stone, but does through glass */
static void
test_sight(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = (gint)floor(b->spawn[0]) + 6;
	gint y = (gint)floor(b->spawn[1]);
	gint z = (gint)floor(b->spawn[2]);

	(void)data;
	command(w, "/rep set Hero villagers -50");
	/* a stone cell round the guard, three by three inside */
	commandf(w, "/fill %d %d %d %d %d %d stone", x - 2, y, z - 2, x + 2, y + 3, z + 2);
	commandf(w, "/fill %d %d %d %d %d %d air", x - 1, y, z - 1, x + 1, y + 2, z + 1);
	commandf(w, "/summon villager_guard %d.5 %d %d.5", x, y, z);
	BOT_WAIT(b, bot_count_kind(b, "human") == 1);
	bot_pump(b, 4000);
	g_assert_cmpfloat(b->health, ==, 20.0);
	/* the wall toward the player becomes glass */
	commandf(w, "/fill %d %d %d %d %d %d glass", x - 2, y, z - 1, x - 2, y + 2, z + 1);
	WAIT_LONG(b, b->health < 20.0, 30);
}

/* a village fills with guards when a player comes near */
static void
test_village(
	World         *w,
	gconstpointer  data
){
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftWorldGenerator) gen = craft_world_generator_new(reg, "city", craft_world_seed_from_string("librecraft"), -256, 511, NULL);
	Bot *b = w->bot;
	gint cx = 0;
	gint cz = 0;
	gint ground = 0;
	gint half = 0;
	gint pitch = 0;
	gint i;
	gboolean found = FALSE;

	(void)data;
	/* the nearest village to the origin */
	for (i = 1; i < 12 && !found; i++)
	{
		static const gint dirs[8][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 }, { 1, 1 }, { -1, 1 }, { 1, -1 }, { -1, -1 } };
		gint d;

		for (d = 0; d < 8 && !found; d++)
		{
			const gchar *kind = craft_world_generator_settlement(gen, dirs[d][0] * i * 1024, dirs[d][1] * i * 1024, &cx, &cz, &half,
			                                                     &ground, &pitch);

			found = g_strcmp0(kind, "village") == 0;
		}
	}
	g_assert_true(found);
	command(w, "/gamemode creative");
	commandf(w, "/tp %d %d %d", cx + 2, ground + 2, cz + 2);
	WAIT_LONG(b, bot_count_kind(b, "human") >= 3, 60);
}

/* a compound: a garrison and a boss; the boss down, it is cleared and stays empty */
static void
test_compound(
	World         *w,
	gconstpointer  data
){
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftWorldGenerator) gen = craft_world_generator_new(reg, "city", craft_world_seed_from_string("librecraft"), -256, 511, NULL);
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	Bot *b = w->bot;
	gint cx = 0;
	gint cz = 0;
	gint ground = 0;
	gint half = 0;
	gint pitch = 0;
	gint i;
	gint j;
	gboolean found = FALSE;

	(void)data;
	for (i = -6; i <= 6 && !found; i++)
		for (j = -6; j <= 6 && !found; j++)
			found = g_strcmp0(craft_world_generator_settlement(gen, i * 1024, j * 1024, &cx, &cz, &half, &ground, &pitch),
			                  "compound") == 0;
	g_assert_true(found);
	command(w, "/gamemode creative");
	commandf(w, "/tp %d %d %d", cx + 2, ground + 2, cz + 2);
	WAIT_LONG(b, bot_count_kind(b, "human") >= 5, 60);
	/* every one of them, the boss with them */
	g_ptr_array_set_size(b->chat, 0);
	command(w, "/kill people 120");
	BOT_WAIT(b, bot_chat_contains(b, "The compound's leader is down."));
	BOT_WAIT(b, bot_count_kind(b, "body") >= 5);
	command(w, "/save");
	path = g_build_filename(w->dir, "world", "settlements.yaml", NULL);
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
	{
		g_free(path);
		path = g_build_filename(w->dir, "settlements.yaml", NULL);
	}
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "- { x: "));
	/* away and back: nobody there (it resets after three days) */
	commandf(w, "/tp %d %d %d", cx + 600, ground + 40, cz);
	WAIT_LONG(b, bot_count_kind(b, "human") == 0, 30);
	commandf(w, "/tp %d %d %d", cx + 2, ground + 2, cz + 2);
	bot_pump(b, 8000);
	g_assert_cmpuint(bot_count_kind(b, "human"), ==, 0);
	/* after the three days it is back, its lockers full again; what a player
	 * made of planks and set down there is not (0.97) */
	commandf(w, "/fill %d %d %d %d %d %d locker", cx + 4, ground + 30, cz, cx + 4, ground + 30, cz);
	commandf(w, "/fill %d %d %d %d %d %d pallet", cx + 6, ground + 30, cz, cx + 6, ground + 30, cz);
	command(w, "/time add 80000");
	commandf(w, "/tp %d %d %d", cx + 600, ground + 40, cz);
	bot_pump(b, 3000);
	commandf(w, "/tp %d %d %d", cx + 5, ground + 32, cz + 1);
	WAIT_LONG(b, bot_count_kind(b, "human") >= 5, 60);
	for (i = 0; i < 2; i++)
	{
		guint before = b->container_updates;
		guint k;
		guint n = 0;

		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", cx + 4 + 2 * i, ground + 30, cz));
		BOT_WAIT(b, b->container_updates > before && g_strcmp0(b->container_kind, "chest") == 0);
		bot_pump(b, 200);
		for (k = 0; k < 27; k++)
			n += (b->container[k].count > 0) ? 1u : 0u;
		g_test_message("%s: %u", i == 0 ? "locker" : "pallet", n);
		g_assert_true((n > 0) == (i == 0));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
		bot_pump(b, 200);
	}
}

/* people put on one spot do not stay inside each other (0.77) */
static void
test_apart(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint i;
	gdouble nearest = 100.0;
	GHashTableIter one;
	gpointer k;
	gpointer v;

	(void)data;
	command(w, "/gamemode creative");
	for (i = 0; i < 4; i++)
		commandf(w, "/summon villager_guard %.1f %.1f %.1f", b->spawn[0] + 3.0, b->spawn[1], b->spawn[2]);
	BOT_WAIT(b, bot_count_kind(b, "human") == 4);
	bot_pump(b, 4000);
	g_hash_table_iter_init(&one, b->entities);
	while (g_hash_table_iter_next(&one, &k, &v))
	{
		const gdouble *at = g_hash_table_lookup(b->entity_pos, k);
		GHashTableIter two;
		gpointer k2;
		gpointer v2;

		if (at == NULL || g_strcmp0(v, "human") != 0)
			continue;
		g_hash_table_iter_init(&two, b->entities);
		while (g_hash_table_iter_next(&two, &k2, &v2))
		{
			const gdouble *to = g_hash_table_lookup(b->entity_pos, k2);

			if (k2 != k && to != NULL && g_strcmp0(v2, "human") == 0)
				nearest = MIN(nearest, hypot(at[0] - to[0], at[2] - to[2]));
		}
	}
	g_assert_cmpfloat(nearest, >, 0.35);
}

/* they take a moment before the first shot, aim better the longer they see
 * somebody, and worse at somebody who runs (0.133) */
static void
test_aim(void)
{
	const gdouble kinds[] = { 0.0, 0.45, 0.7, 0.85, 1.0 };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
	{
		const gdouble a = kinds[i];

		g_assert_cmpfloat(craft_people_reaction(a), >=, 0.3);
		g_assert_cmpfloat(craft_people_reaction(a), <=, 1.7);
		g_assert_cmpfloat(craft_people_spread(a, 0.0, 0.0), >, craft_people_spread(a, 1.5, 0.0));
		g_assert_cmpfloat(craft_people_spread(a, 1.5, 0.0), >, craft_people_spread(a, 3.0, 0.0));
		g_assert_cmpfloat(craft_people_spread(a, 3.0, 5.6), >, craft_people_spread(a, 3.0, 0.0) + 2.0);
		/* settled and at somebody who stands still it is what it always was */
		g_assert_cmpfloat_with_epsilon(craft_people_spread(a, 30.0, 0.0), (1.0 - a) * 8.0, 1e-9);
	}
	g_assert_cmpfloat(craft_people_reaction(0.45), >, craft_people_reaction(0.8) + 0.3);
	g_assert_cmpfloat(craft_people_spread(0.45, 1.0, 3.0), >, craft_people_spread(0.8, 1.0, 3.0));
	/* (a number out of a file by mistake) */
	g_assert_cmpfloat(craft_people_spread(7.0, 3.0, 0.0), ==, 0.0);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/people/aim", test_aim);
	g_test_add("/people/kinds", World, NULL, flat_setup, test_kinds, teardown);
	g_test_add("/people/scav-attacks", World, NULL, flat_setup, test_scav_attacks, teardown);
	g_test_add("/people/guard", World, NULL, flat_setup, test_guard, teardown);
	g_test_add("/people/body-left-alone", World, NULL, flat_setup, test_body_left_alone, teardown);
	g_test_add("/people/reputation", World, NULL, flat_setup, test_reputation, teardown);
	g_test_add("/people/sight", World, NULL, flat_setup, test_sight, teardown);
	g_test_add("/people/apart", World, NULL, flat_setup, test_apart, teardown);
	g_test_add("/people/village", World, NULL, city_setup, test_village, teardown);
	g_test_add("/people/compound", World, NULL, city_setup, test_compound, teardown);
	return g_test_run();
}
