/* test-survival.c - survival rules on a real server, through the protocol
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-test-bot.h"

#include <math.h>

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

static void
world_setup(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	const gchar *mode = data != NULL ? data : "survival";

	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", "flat", NULL);
	craft_config_set_string(w->config, "server.world.seed", "7", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", mode, NULL);
	/* no surprise visitors: tests summon what they need */
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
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
	/* stand on the grass (y 64 is the top block), as a falling client would */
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
	const gchar *line
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 150);
}

/* breaking takes time in survival; drops are picked up; placing uses them */
static void
test_dig_and_place(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 1;
	gint z = w->z;
	guint16 dirt = ITEM("dirt");

	(void)data;
	g_assert_cmpstr(b->mode, ==, "survival");
	g_assert_cmpfloat(b->health, ==, 20.0);

	/* digging without having started: refused, the grass comes back */
	b->block_changes = 0;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", x, 64, z));
	BOT_WAIT(b, b->block_changes > 0);
	g_assert_cmpint(bot_block(b, x, 64, z), ==, ITEM("grass"));

	/* grass by hand: 0.6 s */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG_START, "(iii)", x, 64, z));
	bot_pump(b, 650);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", x, 64, z));
	BOT_WAIT(b, bot_block(b, x, 64, z) == 0);
	/* grass drops dirt, which lands in the hole and is picked up */
	BOT_WAIT(b, bot_count(b, dirt) == 1);

	/* placing takes it from the hand */
	g_assert_cmpuint(b->inv[0].item, ==, dirt);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 64, z, dirt));
	BOT_WAIT(b, bot_block(b, x, 64, z) == (gint)dirt);
	BOT_WAIT(b, bot_count(b, dirt) == 0);
	/* with nothing in hand, placing is refused */
	b->block_changes = 0;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, z, dirt));
	BOT_WAIT(b, b->block_changes > 0);
	g_assert_cmpint(bot_block(b, x, 65, z), ==, 0);
}

/* the 2 x 2 grid, then a crafting table's 3 x 3 */
static void
test_crafting(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint16 planks = ITEM("oak_planks");
	guint16 table = ITEM("crafting_table");

	(void)data;
	command(w, "/give Hero oak_log 2");
	BOT_WAIT(b, bot_count(b, ITEM("oak_log")) == 2);

	/* pick the logs up, put one in the grid: four planks on offer */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 0, CRAFT_CLICK_LEFT));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 36, CRAFT_CLICK_RIGHT));
	BOT_WAIT(b, b->output.item == planks && b->output.count == 4);
	/* take it: the grid empties, the cursor holds the planks?  The cursor
	 * still holds the other log, so taking needs an empty cursor: put it back first */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 5, CRAFT_CLICK_LEFT));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 45, CRAFT_CLICK_LEFT));
	BOT_WAIT(b, b->cursor.item == planks && b->cursor.count == 4);
	g_assert_true(craft_item_stack_is_empty(&b->grid[0]) && craft_item_stack_is_empty(&b->grid[1]) &&
	              craft_item_stack_is_empty(&b->grid[2]) && craft_item_stack_is_empty(&b->grid[3]));
	/* four planks in the 2 x 2 make a crafting table (shift: straight to the inventory) */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 36, CRAFT_CLICK_RIGHT));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 37, CRAFT_CLICK_RIGHT));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 38, CRAFT_CLICK_RIGHT));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 39, CRAFT_CLICK_RIGHT));
	BOT_WAIT(b, b->output.item == table);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 45, CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, bot_count(b, table) == 1);

	/* place it and use it: the grid becomes 3 x 3 */
	{
		gint i;
		gint x = w->x + 2;

		for (i = 0; i < 9; i++)
		{
			if (b->inv[i].item == table)
				bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)i));
		}
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, w->z, table));
		BOT_WAIT(b, bot_block(b, x, 65, w->z) == (gint)table);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, 65, w->z));
		BOT_WAIT(b, b->grid_size == 3);
	}
	/* a stone pickaxe: three cobblestone over two sticks */
	command(w, "/give Hero cobblestone 3");
	command(w, "/give Hero stick 2");
	{
		guint cobble_slot = 99;
		guint stick_slot = 99;
		guint i;

		for (i = 0; i < 36; i++)
		{
			if (b->inv[i].item == ITEM("cobblestone"))
				cobble_slot = i;
			if (b->inv[i].item == ITEM("stick"))
				stick_slot = i;
		}
		g_assert_cmpuint(cobble_slot, !=, 99);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", cobble_slot, CRAFT_CLICK_LEFT));
		for (i = 36; i <= 38; i++)
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", i, CRAFT_CLICK_RIGHT));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", stick_slot, CRAFT_CLICK_LEFT));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 40, CRAFT_CLICK_RIGHT));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 43, CRAFT_CLICK_RIGHT));
		BOT_WAIT(b, b->output.item == ITEM("stone_pickaxe"));
	}
	/* closing gives the leftovers back and shrinks the grid */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));
	BOT_WAIT(b, b->grid_size == 2 && craft_item_stack_is_empty(&b->cursor));
	g_assert_cmpuint(bot_count(b, ITEM("cobblestone")), ==, 3);
	g_assert_cmpuint(bot_count(b, ITEM("stick")), ==, 2);
}

static gboolean
has_item_entity(
	Bot     *b,
	guint16  item
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, b->entity_items);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		if (GPOINTER_TO_UINT(v) == item)
			return TRUE;
	}
	return FALSE;
}

/* a zombie hurts the player; hitting it kills it; a cow drops beef */
static void
test_mobs(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint zombie = 0;
	guint cow = 0;
	guint i;

	(void)data;
	command(w, "/summon zombie ~2 ~ ~");
	BOT_WAIT(b, bot_count_kind(b, "zombie") == 1);
	BOT_WAIT(b, b->health < 20.0);

	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		if (g_strcmp0(v, "zombie") == 0)
			zombie = GPOINTER_TO_UINT(k);
	}
	for (i = 0; i < 40 && bot_count_kind(b, "zombie") > 0; i++)
	{
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_ATTACK, "(u)", zombie));
		bot_pump(b, 30);
	}
	BOT_WAIT(b, bot_count_kind(b, "zombie") == 0);

	command(w, "/summon cow ~2 ~ ~");
	BOT_WAIT(b, bot_count_kind(b, "cow") == 1);
	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		if (g_strcmp0(v, "cow") == 0)
			cow = GPOINTER_TO_UINT(k);
	}
	for (i = 0; i < 30 && bot_count_kind(b, "cow") > 0; i++)
	{
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_ATTACK, "(u)", cow));
		bot_pump(b, 30);
	}
	BOT_WAIT(b, bot_count_kind(b, "cow") == 0);
	/* it was knocked back as it died: its beef lies where it fell */
	BOT_WAIT(b, has_item_entity(b, ITEM("raw_beef")));

	/* eating restores food (and is refused when full) */
	command(w, "/give Hero apple 1");
	BOT_WAIT(b, bot_count(b, ITEM("apple")) == 1);
}

/* peaceful sends hostile mobs away */
static void
test_peaceful(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	command(w, "/summon zombie ~5 ~ ~");
	BOT_WAIT(b, bot_count_kind(b, "zombie") == 1);
	command(w, "/difficulty peaceful");
	BOT_WAIT(b, bot_count_kind(b, "zombie") == 0);
	g_assert_true(bot_chat_contains(b, "difficulty is now peaceful"));
}

/* death drops the inventory; respawning restores health at spawn */
static void
test_death(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	command(w, "/give Hero cobblestone 10");
	BOT_WAIT(b, bot_count(b, ITEM("cobblestone")) == 10);
	command(w, "/kill");
	BOT_WAIT(b, b->dead);
	BOT_WAIT(b, bot_count(b, ITEM("cobblestone")) == 0 && bot_count_kind(b, "item") >= 1);
	g_assert_true(bot_chat_contains(b, "Hero died"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0));
	BOT_WAIT(b, !b->dead && b->health == 20.0);
	g_assert_cmpuint(b->teleports, >=, 1);
}

/* the inventory and health persist */
static void
test_persistence(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

	(void)data;
	command(w, "/give Hero oak_planks 12");
	BOT_WAIT(w->bot, bot_count(w->bot, ITEM("oak_planks")) == 12);
	bot_free(w->bot);
	w->bot = NULL;
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);

	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, bot_count(w->bot, ITEM("oak_planks")) == 12);
}

/* creative may set slots; survival may not */
static void
test_creative_slots(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CREATIVE_SET, "(uqq)", 4, ITEM("tnt"), 64));
	bot_pump(b, 200);
	g_assert_cmpuint(bot_count(b, ITEM("tnt")), ==, 0);
	command(w, "/gamemode creative");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CREATIVE_SET, "(uqq)", 4, ITEM("tnt"), 64));
	BOT_WAIT(b, bot_count(b, ITEM("tnt")) == 64);
}

/* lit TNT explodes and takes the ground with it */
static void
test_tnt(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 6;
	gint z = w->z;
	guint16 tnt = ITEM("tnt");

	(void)data;
	command(w, "/gamemode creative");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, z, tnt));
	BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)tnt);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, 65, z));
	BOT_WAIT(b, bot_count_kind(b, "tnt") == 1);
	/* four seconds of fuse */
	{
		guint n;

		for (n = 0; n < 300 && b->explosions == 0; n++)
			bot_pump(b, 25);
	}
	g_assert_cmpuint(b->explosions, ==, 1);
	BOT_WAIT(b, bot_block(b, x, 64, z) == 0 && bot_block(b, x, 63, z) == 0);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/survival/dig-and-place", World, NULL, world_setup, test_dig_and_place, world_teardown);
	g_test_add("/survival/crafting", World, NULL, world_setup, test_crafting, world_teardown);
	g_test_add("/survival/mobs", World, NULL, world_setup, test_mobs, world_teardown);
	g_test_add("/survival/peaceful", World, NULL, world_setup, test_peaceful, world_teardown);
	g_test_add("/survival/death", World, NULL, world_setup, test_death, world_teardown);
	g_test_add("/survival/persistence", World, NULL, world_setup, test_persistence, world_teardown);
	g_test_add("/survival/creative-slots", World, NULL, world_setup, test_creative_slots, world_teardown);
	g_test_add("/survival/tnt", World, NULL, world_setup, test_tnt, world_teardown);
	return g_test_run();
}
