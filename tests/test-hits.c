/* test-hits.c - blows one sees, being run over, and clothes from the ground (0.127)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Everybody near is told of a hit on a creature: which way it went, how hard,
 * and whether it was the last, before the creature is gone.  A car at speed
 * hurts what stands in its way by its speed and a slow one does not.  With no
 * room for it, a coat on the ground is put on, unless one is worn already.
 */

#include "librecraft.h"
#include "craft-test-bot.h"
#include "../src/server/craft-server-private.h"

#include <math.h>
#include <string.h>

typedef struct
{
	gchar             *dir;
	CraftConfig       *config;
	CraftServer       *server;
	Bot               *bot;
	LrgVoxelBlockRegistry *reg;
	CraftItemRegistry *items;
	gdouble            base[3];   /* on the ground beside the spawn */
	guint              pause;     /* ms between a driver's moves, 0: 50 */
} World;

#define ITEM(name) craft_item_registry_lookup(w->items, (name))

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

static void
setup(
	World         *w,
	gconstpointer  data
){
	(void)data;
	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", "flat", NULL);
	craft_config_set_string(w->config, "server.world.seed", "7", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 3, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	w->reg = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->reg, NULL, NULL);
	start(w);
	/* the camper's floor centre on the ground beside the spawn, facing north */
	w->base[0] = floor(w->bot->spawn[0]) + 8.5;
	w->base[1] = floor(w->bot->spawn[1]);
	w->base[2] = floor(w->bot->spawn[2]) + 0.5;
	while (w->base[1] > 0 && bot_block(w->bot, (gint)floor(w->base[0]), (gint)w->base[1] - 1, (gint)floor(w->base[2])) == 0)
		w->base[1] -= 1.0;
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
}

/* the first creature of a kind in view, 0: none */
static guint
first_of(
	Bot         *b,
	const gchar *kind
){
	GHashTableIter it;
	gpointer k;
	gpointer v;

	g_hash_table_iter_init(&it, b->entities);
	while (g_hash_table_iter_next(&it, &k, &v))
		if (g_strcmp0(v, kind) == 0)
			return GPOINTER_TO_UINT(k);
	return 0;
}

/* a cow hit with a fist, and again until it is dead */
static void
test_told(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint cow;
	guint i;

	(void)data;
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0], w->base[1], w->base[2]);
	commandf(w, "/summon cow %.2f %.2f %.2f", w->base[0], w->base[1], w->base[2] - 1.5);
	BOT_WAIT(b, (cow = first_of(b, "cow")) != 0);
	g_assert_cmpuint(b->hits, ==, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_ATTACK, "(u)", cow));
	BOT_WAIT(b, b->hits > 0);
	g_assert_cmpuint(b->hit_id, ==, cow);
	g_assert_cmpfloat(b->hit_hard, >, 0.0);
	/* away from who struck it: north */
	g_assert_cmpfloat(b->hit_way[1], <, 0.0);
	g_assert_cmpuint(b->hit_dead, ==, 0);
	for (i = 0; i < 60 && b->hit_dead == 0; i++)
	{
		const gdouble *at = g_hash_table_lookup(b->entity_pos, GUINT_TO_POINTER(cow));

		if (at != NULL)
			commandf(w, "/tp %.2f %.2f %.2f", at[0], w->base[1], at[2] + 1.2);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_ATTACK, "(u)", cow));
		bot_pump(b, 300);
	}
	g_assert_cmpuint(b->hit_dead, ==, cow);
	BOT_WAIT(b, first_of(b, "cow") == 0);
}

/* drives a truck north through where a zombie stands, @step blocks a move; the health it has left */
static gdouble
drive_through(
	World   *w,
	gdouble  step,
	guint    moves
){
	Bot *b = w->bot;
	CraftSession *s = NULL;
	GHashTableIter it;
	gpointer v;
	gdouble z = w->base[2];
	gdouble left = -1.0;
	guint zombie;
	guint id;
	guint i;

	commandf(w, "/summon truck %.1f %.1f %.1f 0", w->base[0], w->base[1], w->base[2]);
	BOT_WAIT(b, bot_count_kind(b, "vehicle") >= 1);
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0] + 2.0, w->base[1], w->base[2]);
	commandf(w, "/ride truck 0");
	BOT_WAIT(b, b->mount_id != 0);
	id = b->mount_id;
	commandf(w, "/summon zombie %.2f %.2f %.2f", w->base[0], w->base[1], w->base[2] - 9.0);
	BOT_WAIT(b, (zombie = first_of(b, "zombie")) != 0);
	for (i = 0; i < moves; i++)
	{
		z -= step;
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", id, w->base[0], w->base[1], z, 0.0, 0.0));
		bot_pump(b, w->pause > 0 ? w->pause : 50);
	}
	g_hash_table_iter_init(&it, w->server->sessions);
	while (g_hash_table_iter_next(&it, NULL, &v))
		s = v;
	g_assert_nonnull(s);
	if (b->hit_dead != zombie)
	{
		CraftEntity *e = craft_region_find_entity(s->region, zombie);

		left = (e != NULL) ? craft_entity_get_health(e) : 0.0;
	}
	return left;
}

static void
test_run_over(
	World         *w,
	gconstpointer  data
){
	(void)data;
	/* ten blocks a second: dead, and thrown the way the truck went */
	g_assert_cmpfloat(drive_through(w, 0.5, 24), ==, -1.0);
	g_assert_cmpuint(w->bot->hits, >, 0);
	g_assert_cmpfloat(w->bot->hit_way[1], <, -3.0);
}

/* the moves of a slow client come blocks apart: what is between is hit too */
static void
test_run_over_late(
	World         *w,
	gconstpointer  data
){
	(void)data;
	w->pause = 500;
	g_assert_cmpfloat(drive_through(w, 6.0, 3), ==, -1.0);
}

/* rocked against a wall, a truck does not reach who stands behind it */
static void
test_wall(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	guint i;
	gint x = (gint)floor(w->base[0]);
	gint y = (gint)w->base[1];
	gint z = (gint)floor(w->base[2]);

	(void)data;
	commandf(w, "/fill %d %d %d %d %d %d stone", x - 4, y, z - 2, x + 4, y + 3, z - 2);
	commandf(w, "/summon truck %.1f %.1f %.1f 0", w->base[0], w->base[1], w->base[2] + 0.1);
	BOT_WAIT(b, bot_count_kind(b, "vehicle") >= 1);
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0] + 2.0, w->base[1], w->base[2]);
	commandf(w, "/ride truck 0");
	BOT_WAIT(b, b->mount_id != 0);
	id = b->mount_id;
	commandf(w, "/summon cow %.2f %.2f %.2f", w->base[0], w->base[1], w->base[2] - 2.45);
	BOT_WAIT(b, first_of(b, "cow") != 0);
	for (i = 0; i < 60; i++)
	{
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", id, w->base[0], w->base[1],
		                                    w->base[2] + ((i & 1) ? 0.1 : 0.5), 0.0, 0.0));
		bot_pump(b, 30);
	}
	g_assert_cmpuint(b->hits, ==, 0);
}

static void
test_nudged(
	World         *w,
	gconstpointer  data
){
	(void)data;
	/* two blocks a second only push */
	g_assert_cmpfloat(drive_through(w, 0.1, 80), >, 10.0);
	g_assert_cmpuint(w->bot->hits, ==, 0);
}

/* bags full of stone: a coat is put on, a second one stays where it is */
static void
test_dressed(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint i;
	guint worn = 0;

	(void)data;
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0], w->base[1], w->base[2]);
	/* dropped first: a command gives nothing to who is full */
	commandf(w, "/give Hero winter_coat 1");
	BOT_WAIT(b, bot_count(b, ITEM("winter_coat")) == 1);
	for (i = 0; i < 9 && b->inv[i].item != ITEM("winter_coat"); i++)
		;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DROP, "(b)", TRUE));
	BOT_WAIT(b, bot_count(b, ITEM("winter_coat")) == 0);
	for (i = 0; i < 40; i++)
		commandf(w, "/give Hero cobblestone 64");
	BOT_WAIT(b, bot_count(b, ITEM("cobblestone")) == 36 * 64);
	/* away from it, and back to where it fell */
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0] + 10.0, w->base[1], w->base[2]);
	bot_pump(b, 500);
	for (i = 0; i < 8; i++)
	{
		commandf(w, "/tp %.2f %.2f %.2f", w->base[0], w->base[1], w->base[2] - 1.0 * i);
		bot_pump(b, 250);
	}
	for (i = 0; i < CRAFT_ARMOUR_N_SLOTS; i++)
		if (b->armour[i].item == ITEM("winter_coat"))
			worn++;
	g_assert_cmpuint(worn, ==, 1);
	g_assert_cmpuint(bot_count(b, ITEM("winter_coat")), ==, 0);
	g_assert_true(bot_chat_contains(b, "Put on: "));
	/* the off hand is a hand, not a place to wear a shield */
	{
		GHashTableIter it;
		gpointer v;
		CraftItemStack st = { 0, 1, 0, 0 };
		CraftItemStack coat = { 0, 1, 0, 0 };

		st.item = ITEM("wooden_shield") != CRAFT_ITEM_NONE ? ITEM("wooden_shield") : ITEM("shield");
		coat.item = ITEM("winter_coat");
		g_hash_table_iter_init(&it, w->server->sessions);
		g_assert_true(g_hash_table_iter_next(&it, NULL, &v));
		if (st.item != CRAFT_ITEM_NONE)
			g_assert_false(craft_grid_inv_dress(w->server, v, &st));
		g_assert_false(craft_grid_inv_dress(w->server, v, &coat));
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/hits/told", World, NULL, setup, test_told, teardown);
	g_test_add("/hits/run-over", World, NULL, setup, test_run_over, teardown);
	g_test_add("/hits/run-over-late", World, NULL, setup, test_run_over_late, teardown);
	g_test_add("/hits/wall", World, NULL, setup, test_wall, teardown);
	g_test_add("/hits/nudged", World, NULL, setup, test_nudged, teardown);
	g_test_add("/hits/dressed", World, NULL, setup, test_dressed, teardown);
	return g_test_run();
}
