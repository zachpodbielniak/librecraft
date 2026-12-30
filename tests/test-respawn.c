/* test-respawn.c - dying and coming back: bodies in every mode, ailments, the first moments
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "librecraft.h"
#include "server/craft-server-private.h"
#include "craft-test-bot.h"

#include <math.h>
#include <string.h>

typedef struct
{
	gchar                 *dir;
	CraftConfig           *config;
	CraftServer           *server;
	LrgVoxelBlockRegistry *blocks;
	CraftItemRegistry     *items;
	Bot                   *bot;
	gint                   x;
	gint                   z;
} World;

#define ITEM(name) craft_item_registry_lookup(w->items, (name))

static void
world_start(
	World *w
){
	g_autoptr(GError) error = NULL;

	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->inv_updates > 0);
}

static void
world_setup(
	World         *w,
	gconstpointer  data
){
	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", "flat", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_int(w->config, "server.gameplay.spawn_protection", 3, NULL);
	/* the mode's rules on flat ground */
	if (data != NULL)
		craft_config_set_string(w->config, "server.world.mode", data, NULL);
	w->blocks = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->blocks, NULL, NULL);
	world_start(w);
	w->x = (gint)floor(w->bot->spawn[0]);
	w->z = (gint)floor(w->bot->spawn[2]);
	BOT_WAIT(w->bot, bot_block(w->bot, w->x, 64, w->z) > 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 0.0, 0.0, TRUE));
	bot_pump(w->bot, 150);
}

static void
world_stop(
	World *w
){
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
}

static void
world_teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	world_stop(w);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->blocks);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

static void
commandf(
	World       *w,
	const gchar *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
commandf(
	World       *w,
	const gchar *format,
	...
){
	g_autofree gchar *line = NULL;
	va_list args;

	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 120);
}

/* the id of the one entity of a kind, 0 for none */
static guint
the(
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
die_and_come_back(
	World *w
){
	commandf(w, "/kill");
	BOT_WAIT(w->bot, w->bot->dead);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	BOT_WAIT(w->bot, !w->bot->dead);
}

/* a few steps: the protection's clock runs from here on */
static void
step(
	World   *w,
	gdouble  dx
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->bot->teleported[0] + dx, w->bot->teleported[1],
	                                         w->bot->teleported[2], 0.0, 0.0, TRUE));
	bot_pump(w->bot, 100);
}

/* in every mode where a body keeps what was carried: it lies there, opens, says whose it is and gives everything back */
static void
test_loot(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	const gchar *title = NULL;
	guint total = 0;
	guint id;
	guint i;

	g_test_message("%s", (const gchar *)data);
	commandf(w, "/give Hero stone 7");
	BOT_WAIT(b, bot_count(b, ITEM("stone")) == 7);
	die_and_come_back(w);
	BOT_WAIT(b, bot_count_kind(b, "body") == 1);
	g_assert_cmpuint(bot_count(b, ITEM("stone")), ==, 0);
	id = the(b, "body");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, FALSE));
	BOT_WAIT(b, b->container_kind != NULL);
	g_assert_cmpstr(b->container_kind, ==, "chest");
	g_assert_nonnull(b->container_props);
	g_assert_true(g_variant_lookup(b->container_props, "title", "&s", &title));
	g_assert_cmpstr(title, ==, "Your body");
	for (i = 0; i < G_N_ELEMENTS(b->container); i++)
		if (b->container[i].item == ITEM("stone"))
		{
			total += b->container[i].count;
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + i, (guint)CRAFT_CLICK_SHIFT));
		}
	g_assert_cmpuint(total, ==, 7);
	BOT_WAIT(b, bot_count(b, ITEM("stone")) == 7);
}

/*
 * who dies far from home finds their things where they fell (0.97): they
 * were gone in the moment nobody was near them any more, which is when their
 * owner came back at the spawn point; over a restart too
 */
static void
test_far(
	World         *w,
	gconstpointer  data
){
	guint i;

	(void)data;
	commandf(w, "/give Hero stone 7");
	BOT_WAIT(w->bot, bot_count(w->bot, ITEM("stone")) == 7);
	commandf(w, "/gamemode creative");
	commandf(w, "/tp %d 66 %d", w->x + 600, w->z);
	BOT_WAIT(w->bot, bot_block(w->bot, w->x + 600, 64, w->z) > 0);
	/* on ground whose top is where two chunks meet (y 64): what lies there
	 * is in the upper one, and must not come back before the lower one */
	commandf(w, "/fill %d 64 %d %d 64 %d air", w->x + 594, w->z - 6, w->x + 606, w->z + 6);
	commandf(w, "/tp %d 64 %d", w->x + 600, w->z);
	commandf(w, "/gamemode survival");
	die_and_come_back(w);
	g_assert_cmpuint(bot_count(w->bot, ITEM("stone")), ==, 0);
	BOT_WAIT(w->bot, bot_block(w->bot, w->x, 64, w->z) > 0);
	/* long enough for the place to be given up */
	bot_pump(w->bot, 3000);
	world_stop(w);
	world_start(w);
	/* and they are told the way there, until they are there */
	BOT_WAIT(w->bot, w->bot->body_marks == 1 && w->bot->body_mark[0] > w->x + 590.0 && w->bot->body_mark[0] < w->x + 610.0);
	commandf(w, "/gamemode creative");
	commandf(w, "/tp %d 66 %d", w->x + 600, w->z);
	BOT_WAIT(w->bot, bot_block(w->bot, w->x + 600, 63, w->z) > 0);
	/* long enough for all of it to have fallen through */
	bot_pump(w->bot, 1500);
	for (i = 0; i < 40 && bot_count(w->bot, ITEM("stone")) < 7; i++)
	{
		const gdouble *at = g_hash_table_lookup(w->bot->entity_pos, GUINT_TO_POINTER(the(w->bot, "item")));

		if (at != NULL)
			g_assert_cmpfloat(at[1], >=, 63.9);
		/* (over to it: what a dead player drops scatters) */
		if (at != NULL)
			bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", at[0], 64.0, at[2], 0.0, 0.0, TRUE));
		bot_pump(w->bot, 250);
	}
	g_assert_cmpuint(bot_count(w->bot, ITEM("stone")), ==, 7);
	BOT_WAIT(w->bot, w->bot->body_marks == 0);
}

/* what killed somebody is still there while they look at it (0.97): it was
 * gone in the moment nobody alive was near */
static void
test_killer_stays(
	World         *w,
	gconstpointer  data
){
	(void)data;
	commandf(w, "/difficulty normal");
	commandf(w, "/summon zombie ~3 ~ ~");
	BOT_WAIT(w->bot, bot_count_kind(w->bot, "zombie") == 1);
	commandf(w, "/kill");
	BOT_WAIT(w->bot, w->bot->dead);
	bot_pump(w->bot, 1500);
	g_assert_cmpuint(bot_count_kind(w->bot, "zombie"), ==, 1);
}

/* somebody who dies in the air lies on the ground */
static void
test_falls(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	const gdouble *at;

	(void)data;
	commandf(w, "/give Hero stone 7");
	BOT_WAIT(b, bot_count(b, ITEM("stone")) == 7);
	commandf(w, "/gamemode creative");
	commandf(w, "/tp %d 90 %d", w->x, w->z);
	commandf(w, "/gamemode survival");
	commandf(w, "/kill");
	BOT_WAIT(b, b->dead);
	BOT_WAIT(b, bot_count_kind(b, "body") == 1);
	bot_pump(b, 200);
	at = g_hash_table_lookup(b->entity_pos, GUINT_TO_POINTER(the(b, "body")));
	g_assert_nonnull(at);
	g_assert_cmpfloat(at[1], <, 67.0);
}

/* what ailed a player is over when they die, and stays so over a restart */
static void
test_ailments(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *path = g_build_filename(w->dir, "players", "Hero.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *after = NULL;
	g_autoptr(GString) ill = NULL;
	guint told;

	(void)data;
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
	if (!g_file_get_contents(path, &text, NULL, NULL))
	{
		g_free(path);
		path = g_build_filename(w->dir, "world", "players", "Hero.yaml", NULL);
		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	}
	ill = g_string_new(text);
	g_string_append(ill, "\ninfected: true\nringing: 900\n");
	g_assert_true(g_file_set_contents(path, ill->str, -1, NULL));
	world_start(w);
	BOT_WAIT(w->bot, w->bot->ringing > 800.0);
	told = w->bot->hearings;
	die_and_come_back(w);
	BOT_WAIT(w->bot, w->bot->hearings > told && w->bot->ringing <= 0.0);
	bot_pump(w->bot, 200);
	world_stop(w);
	g_assert_true(g_file_get_contents(path, &after, NULL, NULL));
	g_assert_null(strstr(after, "infected"));
	g_assert_null(strstr(after, "ringing"));
	world_start(w);
}

/* back in the world: whoever killed them there is gone, nobody hurts them, until it is over */
static void
test_protected(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	commandf(w, "/summon zombie_runner %d 65 %d", w->x + 9, w->z + 9);
	BOT_WAIT(b, bot_count_kind(b, "zombie_runner") == 1);
	die_and_come_back(w);
	BOT_WAIT(b, bot_count_kind(b, "zombie_runner") == 0);
	/* it does not run out while their world loads: they stand where they came in */
	bot_pump(b, 4500);
	/* a new one, right beside them, cannot touch them */
	commandf(w, "/summon zombie_brute %d 65 %d", (gint)floor(b->teleported[0]) + 1, (gint)floor(b->teleported[2]));
	bot_pump(b, 600);
	g_assert_cmpfloat(b->health, ==, 20.0);
	g_assert_false(bot_chat_contains(b, "You can be attacked again"));
}

/* from the first step it lasts as long as it says, then they are hurt like anyone */
static void
test_runs_out(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x;
	gint z;

	(void)data;
	die_and_come_back(w);
	step(w, 1.0);
	x = (gint)floor(b->teleported[0]) + 1;
	z = (gint)floor(b->teleported[2]);
	bot_pump(b, 1500);
	g_assert_false(bot_chat_contains(b, "You can be attacked again"));
	BOT_WAIT(b, bot_chat_contains(b, "You can be attacked again"));
	commandf(w, "/summon zombie %d 65 %d", x + 1, z);
	BOT_WAIT(b, b->health < 20.0);
}

/* who attacks can be attacked */
static void
test_ends_by_fighting(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	die_and_come_back(w);
	bot_pump(b, 200);
	g_assert_false(bot_chat_contains(b, "You can be attacked again"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_ATTACK, "(u)", 999999u));
	BOT_WAIT(b, bot_chat_contains(b, "You can be attacked again"));
}

/* on open ground everything hostile appears further off than anybody would be shot at from */
static void
test_appears_far(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	g_autoptr(GHashTable) known = g_hash_table_new(g_direct_hash, g_direct_equal);
	guint seen = 0;
	gint turn;

	(void)data;
	craft_config_set_int(w->config, "server.gameplay.spawn_protection", 0, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", TRUE, NULL);
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
	world_start(w);
	b = w->bot;
	commandf(w, "/gamemode creative");
	commandf(w, "/time set midnight");
	for (turn = 0; turn < 150 && seen < 4; turn++)
	{
		GHashTableIter iter;
		gpointer k;
		gpointer v;

		bot_pump(b, 100);
		g_hash_table_iter_init(&iter, b->entities);
		while (g_hash_table_iter_next(&iter, &k, &v))
		{
			const gdouble *at = g_hash_table_lookup(b->entity_pos, k);

			if (at == NULL || !g_str_has_prefix(v, "zombie") || !g_hash_table_add(known, k))
				continue;
			seen++;
			g_test_message("%s appeared %.0f blocks away", (const gchar *)v, hypot(at[0] - w->x, at[2] - w->z));
			/* (a few come as a group, a block or two about the place) */
			g_assert_cmpfloat(hypot(at[0] - w->x, at[2] - w->z), >, 42.0);
		}
	}
	g_assert_cmpuint(seen, >, 0);
}

/* a fall is a fall */
/* (0.97) the pack hangs on a ledge thirty blocks over the ground its owner
 * died above: the way back leads to the pack, does not end at the foot of the
 * cliff, and ends when the last of it is taken up */
static void
test_way_to_ledge(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	commandf(w, "/fill %d 95 %d %d 95 %d stone", w->x - 3, w->z - 3, w->x + 3, w->z + 3);
	commandf(w, "/tp %d 96 %d", w->x, w->z);
	commandf(w, "/give Hero coal 5");
	BOT_WAIT(b, bot_count(b, ITEM("coal")) == 5);
	commandf(w, "/kill");
	BOT_WAIT(b, b->dead);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	BOT_WAIT(b, !b->dead && b->body_marks == 1);
	BOT_WAIT(b, b->body_mark[1] > 94.0);
	/* at the foot of it, for longer than between two looks */
	commandf(w, "/tp %d 64 %d", w->x, w->z);
	{
		guint n = b->bodies_packets;

		BOT_WAIT(b, b->bodies_packets >= n + 2);
	}
	g_assert_cmpuint(b->body_marks, ==, 1);
	g_assert_cmpfloat(b->body_mark[1], >, 94.0);
	/* and up there */
	commandf(w, "/tp %.1f 96 %.1f", b->body_mark[0], b->body_mark[2]);
	BOT_WAIT(b, bot_count(b, ITEM("coal")) == 5);
	BOT_WAIT(b, b->body_marks == 0);
}

/* Fix: CWE-200 - the way back is to one's own things: another's, lying nearer,
 * neither lead there nor keep it going when one's own are taken up (0.97) */
static void
test_not_the_others(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	Bot *other = bot_join(w->server, "Rival");

	(void)data;
	/* (away from where they come back: they stood in it again at once) */
	commandf(w, "/tp Hero %d 64 %d", w->x + 40, w->z);
	commandf(w, "/tp Rival %d 64 %d", w->x + 54, w->z);
	commandf(w, "/give Hero coal 5");
	commandf(w, "/give Rival stone 7");
	BOT_WAIT(b, bot_count(b, ITEM("coal")) == 5);
	BOT_WAIT(other, bot_count(other, ITEM("stone")) == 7);
	bot_pump(b, 300);
	commandf(w, "/kill Hero");
	BOT_WAIT(b, b->dead);
	commandf(w, "/kill Rival");
	BOT_WAIT(other, other->dead);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	BOT_WAIT(b, !b->dead && b->body_marks == 1);
	/* beside the other's: the mark stays at one's own */
	commandf(w, "/tp Hero %d 64 %d", w->x + 60, w->z);
	{
		guint n = b->bodies_packets;

		BOT_WAIT(b, b->bodies_packets >= n + 2);
	}
	g_assert_cmpuint(b->body_marks, ==, 1);
	g_assert_cmpfloat(fabs(b->body_mark[0] - (w->x + 40)), <, 7.0);
	commandf(w, "/tp Hero %.1f 64 %.1f", b->body_mark[0], b->body_mark[2]);
	BOT_WAIT(b, bot_count(b, ITEM("coal")) == 5);
	BOT_WAIT(b, b->body_marks == 0);
	g_assert_cmpuint(bot_count(b, ITEM("stone")), ==, 0);
	bot_free(other);
}

static void
test_not_from_falls(
	World         *w,
	gconstpointer  data
){
	(void)data;
	die_and_come_back(w);
	commandf(w, "/kill");
	BOT_WAIT(w->bot, w->bot->dead);
}

/* the world's spawn is in a tree's crown: they are set down on open ground beside it; a bare floor of logs is left alone */
static void
test_out_of_a_tree(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint before;

	(void)data;
	/* a floor of logs first: nobody is moved off it */
	commandf(w, "/fill %d 64 %d %d 64 %d oak_log", w->x - 2, w->z - 2, w->x + 2, w->z + 2);
	die_and_come_back(w);
	before = b->teleports;
	bot_pump(b, 1500);
	g_assert_cmpuint(b->teleports, ==, before);
	/* a crown about the spot, three blocks each way, with room for one in it */
	commandf(w, "/fill %d 64 %d %d 70 %d oak_leaves", w->x - 3, w->z - 3, w->x + 3, w->z + 3);
	commandf(w, "/fill %d 65 %d %d 68 %d air", w->x, w->z, w->x, w->z);
	die_and_come_back(w);
	BOT_WAIT(b, MAX(fabs(b->teleported[0] - (w->x + 0.5)), fabs(b->teleported[2] - (w->z + 0.5))) > 3.5);
	g_test_message("set down at %.1f %.1f %.1f", b->teleported[0], b->teleported[1], b->teleported[2]);
	g_assert_cmpfloat(MAX(fabs(b->teleported[0] - (w->x + 0.5)), fabs(b->teleported[2] - (w->z + 0.5))), <, 6.0);
	g_assert_cmpfloat(b->teleported[1], ==, 65.0);
}

int
main(
	int   argc,
	char *argv[]
){
	static const gchar *const modes[] = { "scavenger", "zombie-survival", "haul-or-nothing", "zombie-train" };
	guint i;

	g_test_init(&argc, &argv, NULL);
	for (i = 0; i < G_N_ELEMENTS(modes); i++)
	{
		g_autofree gchar *path = g_strdup_printf("/respawn/loot/%s", modes[i]);

		g_test_add(path, World, modes[i], world_setup, test_loot, world_teardown);
	}
	g_test_add("/respawn/body-falls", World, "scavenger", world_setup, test_falls, world_teardown);
	g_test_add("/respawn/killer-stays", World, NULL, world_setup, test_killer_stays, world_teardown);
	g_test_add("/respawn/far", World, NULL, world_setup, test_far, world_teardown);
	g_test_add("/respawn/way-to-ledge", World, NULL, world_setup, test_way_to_ledge, world_teardown);
	g_test_add("/respawn/not-the-others", World, NULL, world_setup, test_not_the_others, world_teardown);
	g_test_add("/respawn/ailments", World, NULL, world_setup, test_ailments, world_teardown);
	g_test_add("/respawn/protected", World, NULL, world_setup, test_protected, world_teardown);
	g_test_add("/respawn/runs-out", World, NULL, world_setup, test_runs_out, world_teardown);
	g_test_add("/respawn/ends-by-fighting", World, NULL, world_setup, test_ends_by_fighting, world_teardown);
	g_test_add("/respawn/appears-far", World, "zombie-survival", world_setup, test_appears_far, world_teardown);
	g_test_add("/respawn/out-of-a-tree", World, NULL, world_setup, test_out_of_a_tree, world_teardown);
	g_test_add("/respawn/not-from-everything", World, NULL, world_setup, test_not_from_falls, world_teardown);
	return g_test_run();
}
