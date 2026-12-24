/* craft-test-board.h - two players and a job board on a flat world, for
 * test-jobs and test-rent (0.78)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_TEST_BOARD_H
#define CRAFT_TEST_BOARD_H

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
	Bot               *hero;    /* the owner: an operator */
	Bot               *bob;
	gint               x;
	gint               z;
} World;

#define ITEM(name) craft_item_registry_lookup(w->items, (name))
#define BAL(name)  craft_economy_balance(w->server, (name))
#define HELD       craft_economy_balance(w->server, "@held")
#define DAY        (1200u)

/* until @cond, both players being served */
#define UNTIL(w, cond) \
	G_STMT_START { \
		guint _n; \
		for (_n = 0; _n < 800 && !(cond); _n++) \
		{ \
			bot_pump((w)->hero, 15); \
			if ((w)->bob != NULL) \
				bot_pump((w)->bob, 10); \
		} \
		g_assert_true(cond); \
	} G_STMT_END

static G_GNUC_UNUSED void
settle(
	World *w
){
	bot_pump(w->hero, 100);
	if (w->bob != NULL)
		bot_pump(w->bob, 100);
}

static void
typed(
	World       *w,
	Bot         *who,
	const gchar *format,
	...
) G_GNUC_PRINTF(3, 4);

static void
typed(
	World       *w,
	Bot         *who,
	const gchar *format,
	...
){
	va_list args;
	g_autofree gchar *line = NULL;

	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	g_ptr_array_set_size(who->chat, 0);
	bot_send(who, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	settle(w);
	/* BOARD_TEST_TALK=1: what was typed and what was answered */
	if (g_getenv("BOARD_TEST_TALK") != NULL)
	{
		guint i;

		g_printerr("> %s\n", line);
		for (i = 0; i < who->chat->len; i++)
			g_printerr("  %s\n", (const gchar *)g_ptr_array_index(who->chat, i));
	}
}

static void
stand(
	World   *w,
	Bot     *who,
	gdouble  x,
	gdouble  z
){
	bot_send(who, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x, 65.0, z, 0.0, 0.0, TRUE));
	settle(w);
}

/* on foot, in steps the server believes */
static G_GNUC_UNUSED void
walk(
	World   *w,
	Bot     *who,
	gdouble  from,
	gdouble  to,
	gdouble  z
){
	gdouble x;

	for (x = from; fabs(to - x) > 3.0; x += (to > x) ? 3.0 : -3.0)
		stand(w, who, x, z);
	stand(w, who, to, z);
}

static G_GNUC_UNUSED gint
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

/* gives @n of an item and holds it */
static G_GNUC_UNUSED void
hold(
	World       *w,
	Bot         *who,
	const gchar *name,
	const gchar *item,
	guint        n
){
	typed(w, w->hero, "/give %s %s %u", name, item, n);
	UNTIL(w, slot_of(who, ITEM(item)) >= 0);
	bot_send(who, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(who, ITEM(item))));
	settle(w);
}

static Bot *
join(
	World       *w,
	const gchar *name
){
	Bot *b = bot_join(w->server, name);

	BOT_WAIT(b, b->id != 0 && b->inv_updates > 0);
	BOT_WAIT(b, bot_block(b, w->x + 1, 64, w->z) > 0);
	return b;
}

static void
world_open(
	World *w
){
	g_autoptr(GError) error = NULL;

	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
}

static void
world_close(
	World *w
){
	g_clear_pointer(&w->hero, bot_free);
	g_clear_pointer(&w->bob, bot_free);
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
}

/* the server stopped and started again, both players back beside the board */
static G_GNUC_UNUSED void
world_again(
	World *w
){
	world_close(w);
	world_open(w);
	w->hero = join(w, "Hero");
	w->bob = join(w, "Bob");
	stand(w, w->hero, w->x + 0.5, w->z + 0.5);
	stand(w, w->bob, w->x + 1.5, w->z + 1.5);
}

static void
world_setup(
	World         *w,
	gconstpointer  data
){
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
	craft_config_set_string(w->config, "server.gameplay.difficulty", "peaceful", NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	world_open(w);
	w->blocks = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->blocks, NULL, NULL);
	w->hero = bot_join(w->server, "Hero");
	BOT_WAIT(w->hero, w->hero->id != 0 && w->hero->inv_updates > 0);
	w->x = (gint)floor(w->hero->spawn[0]);
	w->z = (gint)floor(w->hero->spawn[2]);
	BOT_WAIT(w->hero, bot_block(w->hero, w->x + 1, 64, w->z) > 0);
	w->bob = join(w, "Bob");
	stand(w, w->hero, w->x + 0.5, w->z + 0.5);
	stand(w, w->bob, w->x + 1.5, w->z + 1.5);
	typed(w, w->hero, "/fill %d 65 %d %d 65 %d job_board", w->x + 2, w->z, w->x + 2, w->z);
	UNTIL(w, bot_block(w->hero, w->x + 2, 65, w->z) == (gint)ITEM("job_board"));
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Hero", 1000, "test", NULL));
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Bob", 1000, "test", NULL));
}

static void
world_teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	world_close(w);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->blocks);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

#endif /* CRAFT_TEST_BOARD_H */
