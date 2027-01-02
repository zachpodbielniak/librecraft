/* test-zombies.c - zombie-survival's zombies (0.58)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A real server with a mode (from a test mod) whose zombies break in,
 * infect every bite and come in hordes: every kind is a mob kind; a
 * walker hacks through planks to get at a player but not through steel,
 * which a brute does; with breaking off (plain survival) the planks hold;
 * a bite infects, antibiotics cure, and the infection outlives a restart;
 * /horde sends one; a spike trap kills what stands in it; an alarm rings
 * when a zombie comes; the shipped zombie-survival mode loads.
 */

#include "librecraft.h"
#include "craft-test-bot.h"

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

/* @zombies: the test mode's zombies break in, infect and come in hordes; else plain survival */
static void
setup(
	World    *w,
	gboolean  zombies
){
	const gchar *paths[2];
	const gchar *disabled[] = { NULL };

	w->dir = bot_tmp_dir();
	w->mods = g_build_filename(w->dir, "mods", NULL);
	write_file(w->mods, "zmode/mod.yaml", "id: zmode\nversion: \"1\"\nside: server\napi: 1\n");
	write_file(w->mods, "zmode/modes/zombie-test.yaml",
	           "extends: survival\nlabel: Zombie test\ndescription: zombies\nworld: { generator: flat }\n"
	           "zombies: { break_blocks: true, infection: 1.0, hordes: true, horde_size: 6 }\n"
	           "spawns:\n  - { mob: zombie, weight: 1, group: 1, time: night }\n");
	paths[0] = w->mods;
	paths[1] = NULL;
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.mode", zombies ? "zombie-test" : "survival", NULL);
	craft_config_set_string(w->config, "server.world.generator", "flat", NULL);
	craft_config_set_string(w->config, "server.world.seed", "7", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.gameplay.spawn_protection", 0, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.world.daylight_cycle", FALSE, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	craft_config_set_string_list(w->config, "server.mods.paths", paths, NULL);
	craft_config_set_string_list(w->config, "server.mods.disabled", disabled, NULL);
	start(w);
}

static void
zombie_setup(
	World         *w,
	gconstpointer  data
){
	(void)data;
	setup(w, TRUE);
}

static void
plain_setup(
	World         *w,
	gconstpointer  data
){
	(void)data;
	setup(w, FALSE);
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
	bot_pump(w->bot, 150);
}

#define WAIT_LONG(bot, cond, seconds) \
	G_STMT_START { \
		guint _n; \
		for (_n = 0; _n < (seconds) * 40 && !(cond); _n++) \
			bot_pump((bot), 25); \
		g_assert_true(cond); \
	} G_STMT_END

/* zombies of every kind the bot knows */
static guint
zombies(
	Bot *b
){
	GHashTableIter iter;
	gpointer v;
	guint n = 0;

	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (g_str_has_prefix(v, "zombie"))
			n++;
	return n;
}

/* the player boxed in a 3 x 3 cell (walls of @block, a roof), the cell's walls returned */
static void
box_in(
	World       *w,
	const gchar *block,
	gint        *x,
	gint        *y,
	gint        *z
){
	Bot *b = w->bot;

	*x = (gint)floor(b->spawn[0]);
	*y = (gint)floor(b->spawn[1]);
	*z = (gint)floor(b->spawn[2]);
	commandf(w, "/fill %d %d %d %d %d %d %s", *x - 2, *y, *z - 2, *x + 2, *y + 2, *z + 2, block);
	commandf(w, "/fill %d %d %d %d %d %d air", *x - 1, *y, *z - 1, *x + 1, *y + 1, *z + 1);
	commandf(w, "/tp %d.5 %d %d.5", *x, *y, *z);
	BOT_WAIT(b, bot_block(b, *x + 2, *y, *z) > 0);
}

/* the blocks of the cell's walls still standing */
static guint
walls_left(
	Bot  *b,
	gint  x,
	gint  y,
	gint  z
){
	guint n = 0;
	gint i;
	gint j;
	gint k;

	for (i = -2; i <= 2; i++)
		for (k = -2; k <= 2; k++)
			for (j = 0; j <= 1; j++)
				if ((ABS(i) == 2 || ABS(k) == 2) && bot_block(b, x + i, y + j, z + k) > 0)
					n++;
	return n;
}

static void
test_kinds(
	World         *w,
	gconstpointer  data
){
	static const gchar *const kinds[] = { "zombie", "zombie_runner", "zombie_brute", "zombie_screamer", "zombie_crawler" };
	g_auto(GStrv) all = craft_mob_kind_list();
	Bot *b = w->bot;
	guint i;

	(void)data;
	commandf(w, "/gamemode creative");
	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
	{
		g_assert_true(g_strv_contains((const gchar *const *)all, kinds[i]));
		commandf(w, "/summon %s %.1f %.1f %.1f", kinds[i], b->spawn[0] + 4.0 + i * 2.0, b->spawn[1], b->spawn[2]);
	}
	BOT_WAIT(b, zombies(b) == G_N_ELEMENTS(kinds));
	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
		g_assert_cmpuint(bot_count_kind(b, kinds[i]), ==, 1);
}

/* a walker hacks through planks, not steel; a brute through steel */
static void
test_breaking(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x;
	gint y;
	gint z;
	guint before;

	(void)data;
	box_in(w, "oak_planks", &x, &y, &z);
	before = walls_left(b, x, y, z);
	commandf(w, "/summon zombie %d.5 %d %d.5", x + 5, y, z);
	WAIT_LONG(b, walls_left(b, x, y, z) < before, 60);

	/* steel holds against a walker (a fresh one: the first is put down) */
	commandf(w, "/kill mobs 64");
	commandf(w, "/summon zombie %d.5 %d %d.5", x + 5, y, z);
	box_in(w, "steel_block", &x, &y, &z);
	before = walls_left(b, x, y, z);
	bot_pump(b, 15000);
	g_assert_cmpuint(walls_left(b, x, y, z), ==, before);
	/* but not against a brute */
	commandf(w, "/summon zombie_brute %d.5 %d %d.5", x - 5, y, z);
	WAIT_LONG(b, walls_left(b, x, y, z) < before, 60);
}

/* plain survival: zombies do not break in */
/*
 * In a shut cell nobody is bitten (0.98): not through a wall by a brute, whose
 * arms are longer than the wall is thick, and not round a corner that was left
 * open, where nothing but the edges of two blocks touch.  With a hole in the
 * wall they get at whoever is inside again.
 */
static void
test_walls_hold(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = (gint)floor(b->spawn[0]);
	gint y = 65;   /* on the flat world's grass */
	gint z = (gint)floor(b->spawn[2]);
	guint i;

	(void)data;
	/* 1. a cell one block wide, and its player hard against the east wall */
	commandf(w, "/fill %d %d %d %d %d %d stone", x - 1, y, z - 1, x + 1, y + 2, z + 1);
	commandf(w, "/fill %d %d %d %d %d %d air", x, y, z, x, y + 1, z);
	commandf(w, "/tp %d.68 %d %d.5", x, y, z);
	BOT_WAIT(b, bot_block(b, x + 1, y, z) > 0 && bot_block(b, x, y, z) == 0);
	commandf(w, "/summon zombie_brute %d.8 %d %d.5", x + 2, y, z);
	BOT_WAIT(b, zombies(b) == 1);
	for (i = 0; i < 200; i++)
	{
		bot_pump(b, 25);
		g_assert_cmpfloat(b->health, >=, 20.0);
	}
	/* 2. the corners taken away: walls on four sides still, and a zombie in each corner */
	for (i = 0; i < 4; i++)
	{
		gint cx = x + ((i & 1u) ? 1 : -1);
		gint cz = z + ((i & 2u) ? 1 : -1);

		commandf(w, "/fill %d %d %d %d %d %d air", cx, y, cz, cx, y + 2, cz);
		commandf(w, "/summon zombie %d.5 %d %d.5", cx, y, cz);
	}
	BOT_WAIT(b, zombies(b) == 5);
	for (i = 0; i < 200; i++)
	{
		bot_pump(b, 25);
		g_assert_cmpfloat(b->health, >=, 20.0);
	}
	/* 3. and the wall open */
	commandf(w, "/fill %d %d %d %d %d %d air", x + 1, y, z, x + 1, y + 1, z);
	WAIT_LONG(b, b->health < 20.0, 10);
}

/* a giant reaches down into a hole that hides its player from a zombie */
static void
test_giant_reaches(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = (gint)floor(b->spawn[0]);
	gint z = (gint)floor(b->spawn[2]);
	gdouble before;
	gdouble most = 0.0;
	guint i;

	(void)data;
	commandf(w, "/fill %d 63 %d %d 64 %d air", x, z, x, z);
	commandf(w, "/tp %d.5 63 %d.5", x, z);
	BOT_WAIT(b, bot_block(b, x, 63, z) == 0);
	bot_pump(b, 1000);
	commandf(w, "/summon cinder_colossus %d.5 65 %d.5", x + 5, z);
	/* (its embers burn for less: the blow is the one that takes ten and more) */
	before = b->health;
	for (i = 0; i < 1200 && most < 10.0; i++)
	{
		bot_pump(b, 25);
		most = MAX(most, before - b->health);
		before = b->health;
	}
	g_assert_cmpfloat(most, >=, 10.0);
}

static void
test_no_breaking(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x;
	gint y;
	gint z;
	guint before;

	(void)data;
	box_in(w, "oak_planks", &x, &y, &z);
	before = walls_left(b, x, y, z);
	commandf(w, "/summon zombie %d.5 %d %d.5", x + 5, y, z);
	BOT_WAIT(b, zombies(b) == 1);
	bot_pump(b, 20000);
	g_assert_cmpuint(walls_left(b, x, y, z), ==, before);
}

/* a bite infects; antibiotics cure; it is kept across a restart */
static void
test_infection(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(reg, NULL, NULL);
	guint16 pills = craft_item_registry_lookup(items, "antibiotics");
	guint slot;

	(void)data;
	commandf(w, "/summon zombie %.1f %.1f %.1f", b->spawn[0] + 1.2, b->spawn[1], b->spawn[2]);
	WAIT_LONG(b, bot_chat_contains(b, "You are infected"), 30);
	/* away from it */
	commandf(w, "/gamemode creative");
	commandf(w, "/save");
	path = g_build_filename(w->dir, "players", "Hero.yaml", NULL);
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
	{
		g_free(path);
		path = g_build_filename(w->dir, "world", "players", "Hero.yaml", NULL);
	}
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "infected: true"));
	stop(w);
	start(w);
	b = w->bot;
	/* still infected after the restart: antibiotics cure it */
	commandf(w, "/gamemode survival");
	commandf(w, "/give Hero antibiotics 1");
	BOT_WAIT(b, bot_count(b, pills) == 1);
	for (slot = 0; slot < 9; slot++)
		if (b->inv[slot].item == pills)
			break;
	g_assert_cmpuint(slot, <, 9);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", slot));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
	BOT_WAIT(b, bot_chat_contains(b, "The infection is gone."));
}

/* /horde sends one */
static void
test_horde(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	/* the ground about first: until nothing more of it has come for a second.  (The
	 * command looks for a place once: sent as they joined, on a loaded machine,
	 * it found none, and no waiting afterwards brought the horde) */
	{
		guint had = 0;
		guint still = 0;
		guint n;

		for (n = 0; n < 600 && still < 10; n++)
		{
			bot_pump(b, 100);
			still = (had > 0 && g_hash_table_size(b->chunks) == had) ? still + 1 : 0;
			had = g_hash_table_size(b->chunks);
		}
		g_assert_cmpuint(had, >, 0);
	}
	/* (asked again now and then, 0.128: on a loaded machine the ground it picked
	 * was still not there, and the one command found none for good) */
	{
		guint n;

		for (n = 0; n < 1200 && !bot_chat_contains(b, "You hear a great many of them"); n++)
		{
			if (n % 200 == 0)
				commandf(w, "/horde 6");
			bot_pump(b, 25);
		}
	}
	g_assert_true(bot_chat_contains(b, "You hear a great many of them"));
}

/* a spike trap kills what stands in it; an alarm rings when a zombie comes */
static void
test_defences(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = (gint)floor(b->spawn[0]) + 8;
	gint y = (gint)floor(b->spawn[1]);
	gint z = (gint)floor(b->spawn[2]);

	(void)data;
	/* on the ground (the spawn may be a little above it) */
	while (y > 0 && bot_block(b, x, y - 1, z) == 0)
		y--;
	commandf(w, "/gamemode creative");
	/* a pit of spikes, walled so the crawler stays in it */
	commandf(w, "/fill %d %d %d %d %d %d stone", x - 1, y, z - 1, x + 1, y + 1, z + 1);
	commandf(w, "/fill %d %d %d %d %d %d spike_trap", x, y, z, x, y, z);
	commandf(w, "/fill %d %d %d %d %d %d air", x, y + 1, z, x, y + 1, z);
	commandf(w, "/summon zombie_crawler %d.5 %d %d.5", x, y, z);
	BOT_WAIT(b, zombies(b) == 1);
	WAIT_LONG(b, zombies(b) == 0, 30);
	/* an alarm, and a zombie near it */
	commandf(w, "/fill %d %d %d %d %d %d alarm", x - 6, y, z, x - 6, y, z);
	commandf(w, "/summon zombie %d.5 %d %d.5", x - 4, y, z + 3);
	WAIT_LONG(b, bot_chat_contains(b, "An alarm is ringing"), 30);
}

/* the shipped mode */
static void
test_mode_file(
	void
){
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftWorldModeTable) t = craft_world_mode_table_new();
	g_autofree gchar *dir = g_build_filename(craft_get_data_dir(), "modes", NULL);
	g_autoptr(CraftWorldModeSettings) s = NULL;

	g_assert_true(craft_world_mode_table_load_dir(t, dir, &error));
	g_assert_no_error(error);
	s = craft_world_mode_table_resolve(t, "zombie-survival", &error);
	g_assert_no_error(error);
	g_assert_nonnull(s);
	g_assert_cmpstr(s->generator, ==, "city4");
	g_assert_cmpint(s->inventory, ==, CRAFT_INVENTORY_SYSTEM_GRID);
	g_assert_cmpint(s->death, ==, CRAFT_DEATH_RULE_BODY);
	g_assert_true(s->need_water);
	g_assert_true(s->zombies_break);
	g_assert_true(s->zombies_hordes);
	g_assert_cmpfloat(s->zombies_infection, >, 0.0);
	g_assert_nonnull(s->factions);
	g_assert_true(g_strv_contains((const gchar *const *)s->factions, "survivors"));
	g_assert_cmpuint(s->spawns->len, >, 5);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/zombies/kinds", World, NULL, zombie_setup, test_kinds, teardown);
	g_test_add("/zombies/breaking", World, NULL, zombie_setup, test_breaking, teardown);
	g_test_add("/zombies/walls-hold", World, NULL, plain_setup, test_walls_hold, teardown);
	g_test_add("/zombies/giant-reaches", World, NULL, plain_setup, test_giant_reaches, teardown);
	g_test_add("/zombies/no-breaking", World, NULL, plain_setup, test_no_breaking, teardown);
	g_test_add("/zombies/infection", World, NULL, zombie_setup, test_infection, teardown);
	g_test_add("/zombies/horde", World, NULL, zombie_setup, test_horde, teardown);
	g_test_add("/zombies/defences", World, NULL, zombie_setup, test_defences, teardown);
	g_test_add_func("/zombies/mode-file", test_mode_file);
	return g_test_run();
}
