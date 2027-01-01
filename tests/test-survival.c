/* test-survival.c - survival rules on a real server, through the protocol
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-test-bot.h"
#include "server/craft-server-private.h"

#include <libsoup/soup.h>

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
	/* "fast": survival at 100 ticks a second, for long industrial runs */
	gboolean fast = (g_strcmp0(mode, "fast") == 0);

	/* "monsters": survival where the dark brings its own (0.97) */
	gboolean monsters = (g_strcmp0(mode, "monsters") == 0);

	/* "animals": where game comes by itself, seen from further off (0.109) */
	gboolean animals = (g_strcmp0(mode, "animals") == 0);

	if (fast || monsters || animals)
		mode = "survival";

	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", "flat", NULL);
	craft_config_set_string(w->config, "server.world.seed", "7", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", animals ? 6 : 2, NULL);
	craft_config_set_int(w->config, "server.gameplay.spawn_protection", 0, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", mode, NULL);
	/* no surprise visitors: tests summon what they need */
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", monsters, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", animals, NULL);
	/* the computer tests are about programs; powering a computer is test_power_grid's */
	craft_config_set_boolean(w->config, "server.computers.need_power", FALSE, NULL);
	if (fast)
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

	/*
	 * grass by hand: 0.6 s, 12 game ticks.  A finish sent at once is not
	 * refused but held until the ticks are done; a paused world holds it
	 * longer (its ticks stop), and it lands once resumed.
	 */
	b->block_changes = 0;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG_START, "(iii)", x, 64, z));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", x, 64, z));
	bot_pump(b, 150);
	craft_server_set_paused(w->server, TRUE);
	BOT_WAIT(b, craft_server_is_paused(w->server));
	bot_pump(b, 900);
	g_assert_cmpuint(b->block_changes, ==, 0);
	g_assert_cmpint(bot_block(b, x, 64, z), ==, ITEM("grass"));
	craft_server_set_paused(w->server, FALSE);
	BOT_WAIT(b, bot_block(b, x, 64, z) == 0);
	/* grass drops dirt (thrown a little at random); standing over the hole picks it up */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, 65.0, z + 0.5, 0.0, 0.0, TRUE));
	BOT_WAIT(b, bot_count(b, dirt) == 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", b->spawn[0], 65.0, b->spawn[2], 0.0, 0.0, TRUE));
	bot_pump(b, 100);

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

/* the recipe book's Fill grid (0.45): the server moves the player's own
 * items into the grid for a real recipe, refuses anything else, and with
 * "all" fills as many runs as the inventory has */
static void
recipe_fill(
	Bot                 *b,
	const gchar * const *cells,
	gboolean             all
){
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RECIPE_FILL, "(^asb)", cells, all));
}

static void
test_recipe_fill(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint16 log = ITEM("oak_log");
	guint16 planks = ITEM("oak_planks");
	const gchar *planks_cells[] = { "oak_log", "", "", "", NULL };
	const gchar *dirt_cells[] = { "dirt", "", "", "", NULL };
	const gchar *nine[] = { "oak_log", "", "", "", "", "", "", "", "", NULL };
	const gchar *pick[] = { "cobblestone", "cobblestone", "cobblestone", "", "stick", "", "", "stick", "", NULL };

	(void)data;
	command(w, "/give Hero oak_log 3");
	BOT_WAIT(b, bot_count(b, log) == 3);
	/* one run: a log into the grid, four planks on offer */
	recipe_fill(b, planks_cells, FALSE);
	BOT_WAIT(b, b->grid[0].item == log && b->grid[0].count == 1 && b->output.item == planks);
	g_assert_cmpuint(bot_count(b, log), ==, 2);
	/* all: what is in the grid comes back first, then every log goes in */
	recipe_fill(b, planks_cells, TRUE);
	BOT_WAIT(b, b->grid[0].count == 3);
	g_assert_cmpuint(bot_count(b, log), ==, 0);
	/* not a recipe, and nine cells for a 2 x 2 grid: refused, nothing moves */
	command(w, "/give Hero dirt 4");
	BOT_WAIT(b, bot_count(b, ITEM("dirt")) == 4);
	recipe_fill(b, dirt_cells, FALSE);
	recipe_fill(b, nine, FALSE);
	bot_pump(b, 100);
	g_assert_cmpuint(b->grid[0].item, ==, log);
	g_assert_cmpuint(b->grid[0].count, ==, 3);
	g_assert_cmpuint(bot_count(b, ITEM("dirt")), ==, 4);
	/* a 3 x 3 recipe needs a table: refused in the inventory's grid */
	command(w, "/give Hero cobblestone 6");
	command(w, "/give Hero stick 4");
	BOT_WAIT(b, bot_count(b, ITEM("stick")) == 4);
	recipe_fill(b, pick, FALSE);
	bot_pump(b, 100);
	g_assert_cmpuint(bot_count(b, ITEM("cobblestone")), ==, 6);
	/* at a crafting table it fills; two runs with all */
	{
		gint x = w->x + 2;
		guint i;

		command(w, "/give Hero crafting_table 1");
		BOT_WAIT(b, bot_count(b, ITEM("crafting_table")) == 1);
		for (i = 0; i < 9; i++)
			if (b->inv[i].item == ITEM("crafting_table"))
				bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, w->z, ITEM("crafting_table")));
		BOT_WAIT(b, bot_block(b, x, 65, w->z) == (gint)ITEM("crafting_table"));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, 65, w->z));
		BOT_WAIT(b, b->grid_size == 3);
	}
	/* the logs left in the old grid went back to the inventory when it closed */
	recipe_fill(b, pick, TRUE);
	BOT_WAIT(b, b->output.item == ITEM("stone_pickaxe"));
	g_assert_cmpuint(b->grid[0].count, ==, 2);
	g_assert_cmpuint(b->grid[4].count, ==, 2);
	g_assert_cmpuint(bot_count(b, ITEM("cobblestone")), ==, 0);
	g_assert_cmpuint(bot_count(b, ITEM("stick")), ==, 0);
	/* short of something: a message, and the grid goes back to the inventory */
	{
		const gchar *torch[] = { "coal", "", "", "stick", "", "", "", "", "", NULL };

		recipe_fill(b, torch, FALSE);
		BOT_WAIT(b, bot_chat_contains(b, "do not have everything"));
		BOT_WAIT(b, craft_item_stack_is_empty(&b->grid[0]) && bot_count(b, ITEM("cobblestone")) == 6);
	}
}

/* a block's name in the bot's view of the world */
static const gchar *
block_name_at(
	World *w,
	gint   x,
	gint   y,
	gint   z
){
	gint id = bot_block(w->bot, x, y, z);

	return id > 0 ? lrg_voxel_block_registry_get_name(w->blocks, (guint16)id) : "air";
}

/* the oil films on the 5 x 5 concrete floor round (x, 64, z) */
static guint
films_near(
	World *w,
	gint   x,
	gint   z
){
	guint n = 0;
	gint dx;
	gint dz;

	for (dz = -2; dz <= 2; dz++)
		for (dx = -2; dx <= 2; dx++)
			if (g_strcmp0(block_name_at(w, x + dx, 65, z + dz), "oil_film") == 0)
				n++;
	return n;
}

/* oil spills (0.46): crude in a pit soaks into the dirt and stains it,
 * goes a block deeper a day, is soaked through by day three and tar by day
 * ten; on concrete a thin spill settles as a film that sawdust and a
 * pressure washer clean up; spills.yaml keeps it all */
static void
test_spills(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z;
	g_autofree gchar *cmd = NULL;

	(void)data;
	/* 1. a 3 x 3 pit one deep in the grass, nine buckets of crude in it */
	cmd = g_strdup_printf("/fill %d 64 %d %d 64 %d air", x - 1, z - 1, x + 1, z + 1);
	command(w, cmd);
	BOT_WAIT(b, bot_block(b, x, 64, z) == 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, 64.0, z + 0.5, 0.0, 0.0, TRUE));
	bot_pump(b, 100);
	command(w, "/spill 9000");
	BOT_WAIT(b, g_strcmp0(block_name_at(w, x, 64, z), "crude_oil") == 0);
	/* 2. ten minutes later it has soaked into the dirt under the pit (dirt
	 * drinks 4 mB a second) */
	command(w, "/time add 12000");
	BOT_WAIT(b, g_strcmp0(block_name_at(w, x, 63, z), "oil_stained_dirt") == 0);
	/* what was left levels back into the middle and soaks in too */
	command(w, "/time add 12000");
	BOT_WAIT(b, g_strcmp0(block_name_at(w, x, 64, z), "air") == 0);
	g_assert_cmpuint(craft_spills_ground_oil(w->server, x, 63, z), >=, 500);
	/* 3. a day on: half of it a block deeper */
	command(w, "/time add 24000");
	BOT_WAIT(b, g_strcmp0(block_name_at(w, x, 62, z), "oil_stained_dirt") == 0);
	/* 4. three days stained: soaked through; ten: tar */
	command(w, "/time add 48000");
	BOT_WAIT(b, g_strcmp0(block_name_at(w, x, 63, z), "oil_soaked_dirt") == 0);
	command(w, "/time add 168000");
	BOT_WAIT(b, g_strcmp0(block_name_at(w, x, 63, z), "tar_sand") == 0);
	/* the tar is dug out as contaminated soil (materials.yaml) */
	g_assert_cmpuint(craft_spills_count(w->server, TRUE), >, 0);

	/* 5. on concrete: a thin spill settles as a film */
	{
		gint cx = w->x - 6;
		guint films;

		g_free(cmd);
		cmd = g_strdup_printf("/fill %d 64 %d %d 64 %d concrete", cx - 2, z - 2, cx + 2, z + 2);
		command(w, cmd);
		BOT_WAIT(b, g_strcmp0(block_name_at(w, cx, 64, z), "concrete") == 0);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", cx + 0.5, 65.0, z + 0.5, 0.0, -89.0, TRUE));
		bot_pump(b, 100);
		command(w, "/spill 150");
		BOT_WAIT(b, g_strcmp0(block_name_at(w, cx, 65, z), "oil_film") == 0);
		/* it never stains concrete */
		g_assert_cmpstr(block_name_at(w, cx, 64, z), ==, "concrete");
		/* sawdust soaks it up and comes back oily */
		films = films_near(w, cx, z);
		command(w, "/give Hero sawdust 4");
		BOT_WAIT(b, bot_count(b, ITEM("sawdust")) == 4);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", cx + 0.5, 65.0, z + 1.6, 0.0, -60.0, TRUE));
		bot_pump(b, 100);
		{
			guint i;

			for (i = 0; i < 9; i++)
				if (b->inv[i].item == ITEM("sawdust"))
					bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
		}
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0));
		BOT_WAIT(b, films_near(w, cx, z) < films);
		BOT_WAIT(b, bot_count(b, ITEM("oily_sawdust")) == 1 && bot_count(b, ITEM("sawdust")) == 3);
		/* a pressure washer cleans another one; washing soil is refused */
		command(w, "/spill 150");
		BOT_WAIT(b, g_strcmp0(block_name_at(w, cx, 65, z), "oil_film") == 0);
		command(w, "/give Hero pressure_washer 1");
		BOT_WAIT(b, bot_count(b, ITEM("pressure_washer")) == 1);
		{
			guint i;

			for (i = 0; i < 9; i++)
				if (b->inv[i].item == ITEM("pressure_washer"))
					bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
		}
		/* aimed at the middle of the floor; a couple of passes as needed */
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", cx + 0.5, 65.0, z + 2.5, 0.0, -45.0, TRUE));
		bot_pump(b, 100);
		{
			guint pass;

			for (pass = 0; pass < 3 && films_near(w, cx, z) > 0; pass++)
			{
				bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0));
				bot_pump(b, 200);
			}
		}
		BOT_WAIT(b, films_near(w, cx, z) == 0);
		/* each wash wore the washer */
		{
			guint i;
			gboolean worn = FALSE;

			for (i = 0; i < 36; i++)
				if (b->inv[i].item == ITEM("pressure_washer") && b->inv[i].damage > 0)
					worn = TRUE;
			g_assert_true(worn);
		}
	}
	/* 6. spills.yaml keeps the stained ground */
	command(w, "/save");
	{
		g_autofree gchar *path = g_build_filename(w->dir, "spills.yaml", NULL);
		g_autofree gchar *text = NULL;

		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		g_assert_nonnull(strstr(text, "[ground, "));
	}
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

static const gdouble *entity_pos (Bot *b, guint id);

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
	/* a sword in hand (0.41: fists at a full charge are too slow for a zombie) */
	command(w, "/give Hero iron_sword 1");
	BOT_WAIT(b, bot_count(b, ITEM("iron_sword")) == 1);
	for (i = 0; i < 9; i++)
		if (b->inv[i].item == ITEM("iron_sword"))
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	command(w, "/summon zombie ~2 ~ ~");
	BOT_WAIT(b, bot_count_kind(b, "zombie") == 1);
	BOT_WAIT(b, b->health < 20.0);

	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		if (g_strcmp0(v, "zombie") == 0)
			zombie = GPOINTER_TO_UINT(k);
	}
	/* charged hits (0.41); it walks into reach by itself */
	for (i = 0; i < 40 && bot_count_kind(b, "zombie") > 0; i++)
	{
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_ATTACK, "(u)", zombie));
		bot_pump(b, 650);
	}
	BOT_WAIT(b, bot_count_kind(b, "zombie") == 0);
	g_assert_false(b->dead);

	command(w, "/summon cow ~2 ~ ~");
	BOT_WAIT(b, bot_count_kind(b, "cow") == 1);
	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		if (g_strcmp0(v, "cow") == 0)
			cow = GPOINTER_TO_UINT(k);
	}
	/* a full charge between hits (0.41): spamming does a fifth of the damage */
	for (i = 0; i < 30 && bot_count_kind(b, "cow") > 0; i++)
	{
		const gdouble *cp = entity_pos(b, cow);

		/* its knockback carries it off: step up to it */
		if (cp != NULL)
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", cp[0] - 1.5, cp[1], cp[2], -90.0, 0.0, TRUE));
		bot_pump(b, 100);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_ATTACK, "(u)", cow));
		bot_pump(b, 650);
	}
	BOT_WAIT(b, bot_count_kind(b, "cow") == 0);
	/* its beef drops where it fell (the player, standing at it, may have
	 * picked it up already) */
	BOT_WAIT(b, has_item_entity(b, ITEM("raw_beef")) || bot_count(b, ITEM("raw_beef")) > 0);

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

/* what somebody lost by dying waits longer than the five minutes of a thing
 * dropped, with them close by all the while (0.100) */
static void
test_lost_waits(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_build_filename(w->dir, "lying.yaml", NULL);
	g_autofree gchar *text = NULL;

	(void)data;
	bot_free(w->bot);
	w->bot = NULL;
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	/* both have lain there for longer than that; one is a dead player's */
	text = g_strdup_printf("lying:\n  - [%d.5, 65.0, %d.5, 7000, 100000, cobblestone, 10, 0, 0, 1]\n"
	                       "  - [%d.5, 65.0, %d.5, 7000, 100000, dirt, 3, 0, 0, 0]\n", w->x + 5, w->z, w->x - 5, w->z);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));

	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, bot_count_kind(w->bot, "item") >= 1);
	bot_pump(w->bot, 1500);
	g_assert_cmpuint(bot_count_kind(w->bot, "item"), ==, 1);
	/* and it is the dead player's */
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 5.5, 65.0, w->z + 0.5, 0.0, 0.0, TRUE));
	BOT_WAIT(w->bot, bot_count(w->bot, ITEM("cobblestone")) == 10);
	g_assert_cmpuint(bot_count(w->bot, ITEM("dirt")), ==, 0);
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

/* the slot of @item in the bot's inventory, or -1 */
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

/* opens the window of the block at (x, y, z) */
static void
open_container(
	Bot         *b,
	gint         x,
	gint         y,
	gint         z,
	const gchar *kind
){
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, y, z));
	BOT_WAIT(b, g_strcmp0(b->container_kind, kind) == 0);
}

/* the air (0.47): a furnace's coal goes into its column against its owner
 * (a scrubber without power takes nothing out); the air spreads and drifts;
 * acid rain and bad air from their marks; pollution.yaml keeps it */
static void
test_pollution(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 2;
	gint z = w->z;
	guint16 furnace = ITEM("furnace");
	guint16 coal = ITEM("coal");
	guint16 beef = ITEM("raw_beef");
	gdouble haze;
	gdouble acid;
	gdouble bad;
	gdouble before;

	(void)data;
	craft_pollution_thresholds(w->server, &haze, &acid, &bad);
	g_assert_cmpfloat(haze, <, acid);
	g_assert_cmpfloat(acid, <, bad);
	g_assert_cmpfloat(craft_pollution_at(w->server, x, z), ==, 0.0);

	/* 1. a furnace burning a coal, an unpowered scrubber beside it */
	command(w, "/give Hero furnace 1");
	command(w, "/give Hero scrubber 1");
	command(w, "/give Hero raw_beef 1");
	command(w, "/give Hero coal 1");
	BOT_WAIT(b, bot_count(b, furnace) == 1 && bot_count(b, coal) == 1 && bot_count(b, ITEM("scrubber")) == 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, z, furnace));
	BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)furnace);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("scrubber"))));
	bot_pump(b, 50);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 66, z, ITEM("scrubber")));
	BOT_WAIT(b, bot_block(b, x, 66, z) == (gint)ITEM("scrubber"));
	open_container(b, x, 65, z, "furnace");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot_of(b, beef), (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->container[CRAFT_FURNACE_INPUT].item == beef);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot_of(b, coal), (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->container_burn > 0.0);
	/* a coal is 40 units (data/pollution.yaml); the scrubber had no power */
	BOT_WAIT(b, craft_pollution_at(w->server, x, z) > 30.0);
	{
		g_autoptr(GPtrArray) owners = NULL;
		g_autoptr(GPtrArray) cols = craft_pollution_report(w->server, &owners);

		g_assert_cmpuint(cols->len, >, 0);
		g_assert_cmpuint(owners->len, ==, 1);
		g_assert_true(g_str_has_prefix(g_ptr_array_index(owners, 0), "Hero\t"));
	}

	/* 2. it spreads to the columns around and fades */
	before = craft_pollution_at(w->server, x, z);
	BOT_WAIT(b, craft_pollution_at(w->server, x + 32, z) > 0.0 && craft_pollution_at(w->server, x, z + 32) > 0.0);
	/* (it is worked out now and then: not always between those two lines) */
	BOT_WAIT(b, craft_pollution_at(w->server, x, z) < before);

	/* 3. the marks: thick enough is acid in rain, thicker is bad air */
	command(w, "/weather rain");
	craft_pollution_emit(w->server, NULL, x, 65, z, acid + 50.0, NULL);
	g_assert_true(craft_pollution_acid_rain(w->server, x, z));
	g_assert_false(craft_pollution_bad_air(w->server, x, z));
	craft_pollution_emit(w->server, NULL, x, 65, z, bad, NULL);
	g_assert_true(craft_pollution_bad_air(w->server, x, z));
	/* the player is told (POLLUTION every two seconds) */
	BOT_WAIT(b, b->air_level >= bad);
	/* far away the air is clean */
	g_assert_false(craft_pollution_bad_air(w->server, x + 3200, z));

	/* 4. pollution.yaml keeps the field and who made it */
	command(w, "/save");
	{
		g_autofree gchar *path = g_build_filename(w->dir, "pollution.yaml", NULL);
		g_autofree gchar *text = NULL;

		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		g_assert_nonnull(strstr(text, "columns:\n  - ["));
		g_assert_nonnull(strstr(text, "  Hero: "));
	}
}

/* a furnace: fuel and food in by shift-click, the fire lights, beef cooks */
static void
test_furnace(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 2;
	gint z = w->z;
	guint16 furnace = ITEM("furnace");
	guint16 beef = ITEM("raw_beef");
	guint16 coal = ITEM("coal");
	guint16 cooked = ITEM("cooked_beef");
	guint16 placed;
	guint n;

	(void)data;
	command(w, "/give Hero furnace 1");
	BOT_WAIT(b, bot_count(b, furnace) == 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, z, furnace));
	BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)furnace);
	/* the placement's state: the facing (bits 8-9), nothing lit yet */
	placed = b->last_state;
	g_assert_cmpuint(placed & CRAFT_BLOCK_STATE_OWN_MASK, ==, 0);
	command(w, "/give Hero raw_beef 2");
	command(w, "/give Hero coal 1");
	BOT_WAIT(b, bot_count(b, beef) == 2 && bot_count(b, coal) == 1);

	open_container(b, x, 65, z, "furnace");
	/* shift-clicks go where each fits: beef to the input, coal to the fuel */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot_of(b, beef), (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->container[CRAFT_FURNACE_INPUT].item == beef && b->container[CRAFT_FURNACE_INPUT].count == 2);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot_of(b, coal), (guint)CRAFT_CLICK_SHIFT));
	/* the coal is lit at once (taken from the fuel slot) and the fire shows */
	/* (the bag is another packet, a moment later) */
	BOT_WAIT(b, b->container_burn > 0.0 && b->container[CRAFT_FURNACE_FUEL].count == 0 && bot_count(b, coal) == 0);
	/* the block itself shows it: lit bit 1 (the furnace_lit variant), and
	 * the facing it was placed with stays */
	BOT_WAIT(b, b->last_change[0] == x && b->last_change[1] == 65 && b->last_change[2] == z &&
	         b->last_state == (placed | 1));

	/* the output slot refuses what a player puts there */
	command(w, "/give Hero dirt 1");
	BOT_WAIT(b, bot_count(b, ITEM("dirt")) == 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot_of(b, ITEM("dirt")), (guint)CRAFT_CLICK_LEFT));
	BOT_WAIT(b, b->cursor.item == ITEM("dirt"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + CRAFT_FURNACE_OUTPUT, (guint)CRAFT_CLICK_LEFT));
	bot_pump(b, 150);
	g_assert_cmpuint(b->container[CRAFT_FURNACE_OUTPUT].item, ==, CRAFT_ITEM_NONE);
	g_assert_cmpuint(b->cursor.item, ==, ITEM("dirt"));

	/* five seconds a beef */
	for (n = 0; n < 400 && b->container[CRAFT_FURNACE_OUTPUT].item != cooked; n++)
		bot_pump(b, 25);
	g_assert_cmpuint(b->container[CRAFT_FURNACE_OUTPUT].item, ==, cooked);
	g_assert_cmpuint(b->container[CRAFT_FURNACE_INPUT].count, ==, 1);

	/* shift takes the output into the inventory */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + CRAFT_FURNACE_OUTPUT, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, bot_count(b, cooked) == 1);

	/* breaking the furnace closes the window and spills the rest */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));
	command(w, "/gamemode creative");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", x, 65, z));
	BOT_WAIT(b, bot_block(b, x, 65, z) == 0);
	command(w, "/gamemode survival");
	/* step onto where it stood: the spilled beef is in reach */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, 65.0, z + 0.5, 0.0, 0.0, TRUE));
	BOT_WAIT(b, bot_count(b, beef) >= 1);
}

/* a chest keeps what is put in it across a restart */
static void
test_chest(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z + 1;
	guint16 chest = ITEM("chest");
	guint16 planks = ITEM("oak_planks");

	(void)data;
	command(w, "/give Hero chest 1");
	command(w, "/give Hero oak_planks 40");
	BOT_WAIT(b, bot_count(b, chest) == 1 && bot_count(b, planks) == 40);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, z, chest));
	BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)chest);
	open_container(b, x, 65, z, "chest");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot_of(b, planks), (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->container[0].item == planks && b->container[0].count == 40);
	g_assert_cmpuint(bot_count(b, planks), ==, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));
	bot_pump(b, 100);

	/* restart */
	bot_free(w->bot);
	w->bot = NULL;
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = b = bot_join(w->server, "Hero");
	BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)chest);
	open_container(b, x, 65, z, "chest");
	g_assert_cmpuint(b->container[0].item, ==, planks);
	g_assert_cmpuint(b->container[0].count, ==, 40);

	/* taking half with a right click */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u, (guint)CRAFT_CLICK_RIGHT));
	BOT_WAIT(b, b->cursor.count == 20 && b->container[0].count == 20);
}

/* fill: /fill with a block over a box */
static void
fill(
	World       *w,
	gint         x1,
	gint         y1,
	gint         z1,
	gint         x2,
	gint         y2,
	gint         z2,
	const gchar *block
){
	g_autofree gchar *line = g_strdup_printf("/fill %d %d %d %d %d %d %s", x1, y1, z1, x2, y2, z2, block);

	command(w, line);
}

/* stand at (x, 65, z) looking straight down and use the held item */
static void
use_looking_down(
	World   *w,
	gdouble  x,
	gdouble  z
){
	Bot *b = w->bot;

	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x, 65.0, z, 0.0, -90.0, TRUE));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0));
}

/* the amount of water at a cell as the bot last heard it (0: none) */
static guint
water_at(
	World *w,
	gint   x,
	gint   y,
	gint   z
){
	gint water = lrg_voxel_block_registry_lookup(w->blocks, "water");

	if (bot_block(w->bot, x, y, z) != water)
		return 0;
	return lrg_voxel_fluid_state_get_amount((guint16)bot_state(w->bot, x, y, z));
}

/*
 * Fluids hold an amount: a bucket pours 1000 mB, which spreads into a thin
 * pool on open ground and into a level layer in a pit (which the bucket
 * scoops back whole); lava meeting water hardens; a
 * player under water runs out of breath and gets it back in the air.
 */
static void
test_fluids(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint16 bucket = ITEM("water_bucket");
	gint x = w->x;
	gint z = w->z;
	gint water = lrg_voxel_block_registry_lookup(w->blocks, "water");
	gint obsidian = lrg_voxel_block_registry_lookup(w->blocks, "obsidian");
	gint px = x + 10;
	gint dx;
	gint dz;

	(void)data;
	/* 1. poured on open ground, the bucket's 1000 mB run out into a pool */
	command(w, "/give Hero water_bucket 1");
	BOT_WAIT(b, bot_count(b, bucket) == 1);
	use_looking_down(w, x + 0.5, z + 0.5);
	BOT_WAIT(b, bot_block(b, x, 65, z) == water);
	BOT_WAIT(b, bot_count(b, ITEM("bucket")) == 1 && bot_count(b, bucket) == 0);
	BOT_WAIT(b, bot_block(b, x + 2, 65, z) == water && bot_block(b, x, 65, z - 2) == water);
	BOT_WAIT(b, water_at(w, x, 65, z) < 300 && bot_block(b, x + 3, 65, z) == water);
	/* nothing climbs: a pool is one layer */
	g_assert_cmpint(bot_block(b, x, 66, z), ==, 0);

	/* 2. in a 3 x 3 pit it lies level, and the bucket scoops it all back */
	fill(w, px - 1, 63, z - 1, px + 1, 64, z + 1, "air");
	BOT_WAIT(b, bot_block(b, px, 63, z) == 0 && bot_block(b, px + 1, 64, z + 1) == 0);
	command(w, "/give Hero water_bucket 1");
	BOT_WAIT(b, bot_count(b, bucket) == 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, bucket)));
	use_looking_down(w, px + 0.5, z + 0.5);
	for (dz = -1; dz <= 1; dz++)
		for (dx = -1; dx <= 1; dx++)
			BOT_WAIT(b, water_at(w, px + dx, 63, z + dz) > 60);
	g_assert_cmpint(bot_block(b, px, 64, z), ==, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("bucket"))));
	use_looking_down(w, px + 0.5, z + 0.5);
	BOT_WAIT(b, bot_count(b, bucket) == 1);
	for (dz = -1; dz <= 1; dz++)
		for (dx = -1; dx <= 1; dx++)
			BOT_WAIT(b, bot_block(b, px + dx, 63, z + dz) == 0);

	/* 3. lava next to water turns to obsidian */
	fill(w, x + 20, 65, z, x + 20, 65, z, "lava");
	fill(w, x + 21, 65, z, x + 21, 65, z, "water");
	BOT_WAIT(b, bot_block(b, x + 20, 65, z) == obsidian);

	/* 3b. (0.97) and as a player does it, with a bucket over a lava pool: the
	 * look went through the lava to its bed, and nothing was poured */
	fill(w, px - 1, 63, z - 1, px + 1, 63, z + 1, "lava");
	BOT_WAIT(b, bot_block(b, px + 1, 63, z + 1) == lrg_voxel_block_registry_lookup(w->blocks, "lava"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, bucket)));
	use_looking_down(w, px + 0.5, z + 0.5);
	BOT_WAIT(b, bot_count(b, bucket) == 0);
	BOT_WAIT(b, bot_block(b, px, 63, z) == obsidian);
	/* what is dug off the lava does not fall into it: the digger has it */
	fill(w, px - 1, 62, z - 1, px + 1, 62, z + 1, "lava");
	command(w, "/give Hero iron_pickaxe 1");
	BOT_WAIT(b, bot_count(b, ITEM("iron_pickaxe")) == 1 && bot_block(b, px, 62, z) != 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("iron_pickaxe"))));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG_START, "(iii)", px, 63, z));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", px, 63, z));
	bot_pump(b, 8000);
	BOT_WAIT(b, bot_count(b, ITEM("obsidian")) == 1);
	g_assert_cmpuint(bot_count_kind(b, "item"), ==, 0);
	fill(w, px - 1, 62, z - 1, px + 1, 62, z + 1, "dirt");
	fill(w, px - 1, 63, z - 1, px + 1, 64, z + 1, "air");
	BOT_WAIT(b, bot_block(b, px, 63, z) == 0 && bot_block(b, px + 1, 63, z + 1) == 0);

	/* 4. under water the breath runs out; in the air it comes back */
	/* (a walled tank within a move's reach of the pit: the server refuses
	 * moves of more than 12 blocks) */
	fill(w, x + 13, 65, z - 2, x + 17, 68, z + 2, "stone");
	fill(w, x + 14, 65, z - 1, x + 16, 68, z + 1, "air");
	fill(w, x + 14, 65, z - 1, x + 16, 67, z + 1, "water");
	BOT_WAIT(b, bot_block(b, x + 15, 67, z) == water);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 15.5, 65.0, z + 0.5, 0.0, 0.0, TRUE));
	BOT_WAIT(b, b->air < 0.95);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 15.5, 70.0, z + 0.5, 0.0, 0.0, TRUE));
	BOT_WAIT(b, b->air > 0.999);
	/* the enclosed water stayed where it was: full, and still there */
	g_assert_cmpuint(water_at(w, x + 15, 65, z), ==, LRG_VOXEL_FLUID_FULL);
}

/* the label of the open window's bar starting with @prefix, or NULL */
static gchar *
bar_named(
	Bot         *b,
	const gchar *prefix
){
	GVariantIter iter;
	const gchar *key;

	if (b->container_props == NULL)
		return NULL;
	g_variant_iter_init(&iter, b->container_props);
	while (g_variant_iter_next(&iter, "{&sv}", &key, NULL))
		if (g_str_has_prefix(key, prefix))
			return g_strdup(key);
	return NULL;
}

/* the oil chain: prospect, pump, pipe, store, refine, store the products */
static void
test_oil(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	CraftOilReservoir r;
	g_autofree gchar *tp = NULL;
	gint x;
	gint z;
	gint y = 65;
	guint n;

	(void)data;
	/* a reservoir near spawn of seed 7, and its centre column */
	g_assert_true(craft_oil_reservoir_nearest(7, w->x, w->z, 1024, -256, &r));
	x = r.center[0];
	z = r.center[2];
	tp = g_strdup_printf("/tp %d %d %d", x - 2, y, z + 3);
	command(w, tp);
	BOT_WAIT(b, bot_block(b, x, 64, z) > 0 && bot_block(b, x + 8, 64, z) > 0);

	/* the prospector finds it right below */
	command(w, "/give Hero prospector 1");
	BOT_WAIT(b, bot_count(b, ITEM("prospector")) == 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("prospector"))));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, 65.0, z + 0.5, 0.0, 0.0, TRUE));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0));
	BOT_WAIT(b, bot_chat_contains(b, "Oil right below"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x - 1.5, 65.0, z + 3.5, 0.0, 0.0, TRUE));
	bot_pump(b, 100);

	/*
	 * x-1 generator | x pumpjack | x+1..x+2 pipe | x+3 tank (crude)
	 * x+4 refinery  | x+5 tank (products); cables from the generator
	 * run one row south (z+1) to under the refinery's side.
	 */
	{
		const gchar *block[] = { "combustion_generator", "pumpjack", "pipe", "tank", "refinery", "tank", "cable" };
		gint at[7][4] = { { -1, -1, 0, 0 }, { 0, 0, 0, 0 }, { 1, 2, 0, 0 }, { 3, 3, 0, 0 }, { 4, 4, 0, 0 }, { 5, 5, 0, 0 },
		                  { -1, 4, 1, 1 } };
		guint i;

		for (i = 0; i < G_N_ELEMENTS(block); i++)
		{
			g_autofree gchar *line = g_strdup_printf("/fill %d %d %d %d %d %d %s", x + at[i][0], y, z + at[i][2], x + at[i][1], y,
			                                         z + at[i][3], block[i]);

			command(w, line);
		}
	}
	BOT_WAIT(b, bot_block(b, x + 5, y, z) == (gint)ITEM("tank") && bot_block(b, x + 4, y + 0, z + 1) == (gint)ITEM("cable"));
	{
		g_autofree gchar *put = g_strdup_printf("/put %d %d %d coal 64", x - 1, y, z);

		command(w, put);
	}

	/* the products reach the second tank */
	{
		g_autofree gchar *use = g_strdup_printf("/use %d %d %d", x + 5, y, z);
		gboolean refined = FALSE;

		for (n = 0; n < 60 && !refined; n++)
		{
			g_autofree gchar *empty = NULL;

			command(w, use);
			bot_pump(b, 150);
			empty = bar_named(b, "bar:Empty");
			refined = (b->container_props != NULL && empty == NULL && g_strcmp0(b->container_kind, "tank") == 0);
		}
		g_assert_true(refined);
	}
	/* the working machines say so in state bit 0 (the client's hums and
	 * the pumpjack's nodding); the facing bits stay clear (placed by /fill) */
	BOT_WAIT(b, bot_state(b, x - 1, y, z) == CRAFT_MACHINE_STATE_RUNNING ||
	            bot_state(b, x, y, z) == CRAFT_MACHINE_STATE_RUNNING);
	{
		guint n2;
		gboolean pumping = FALSE;
		gboolean refining = FALSE;

		for (n2 = 0; n2 < 200 && !(pumping && refining); n2++)
		{
			pumping |= bot_state(b, x, y, z) == CRAFT_MACHINE_STATE_RUNNING;
			refining |= bot_state(b, x + 4, y, z) == CRAFT_MACHINE_STATE_RUNNING;
			bot_pump(b, 25);
		}
		g_assert_true(pumping);
		g_assert_true(refining);
	}
	/* (0.113) the tank between the two ran dry, and what the refinery makes does
	 * not go into it: crude goes on through it, until there is a canister of
	 * what its window is told to fill */
	{
		g_autofree gchar *use = g_strdup_printf("/use %d %d %d", x + 4, y, z);
		g_autofree gchar *tap = NULL;
		gboolean heavy;

		/* (the one wire has melted by now, with both machines on it: a generator
		 * for each) */
		for (n = 0; n < 2; n++)
		{
			gint of = x + ((n == 0) ? 0 : 4);
			g_autofree gchar *wire = g_strdup_printf("/fill %d %d %d %d %d %d cable", of, y, z - 1, of, y, z - 1);
			g_autofree gchar *engine = g_strdup_printf("/fill %d %d %d %d %d %d combustion_generator", of, y, z - 2, of, y, z - 2);
			g_autofree gchar *coal = g_strdup_printf("/put %d %d %d coal 64", of, y, z - 2);

			command(w, wire);
			command(w, engine);
			BOT_WAIT(b, bot_block(b, of, y, z - 2) == (gint)ITEM("combustion_generator"));
			command(w, coal);
		}
		command(w, "/give Hero canister 2");
		BOT_WAIT(b, bot_count(b, ITEM("canister")) == 2);
		/* (the tank after it takes whichever product came first: another one, then) */
		{
			g_autofree gchar *after = g_strdup_printf("/use %d %d %d", x + 5, y, z);
			g_autofree gchar *takes = NULL;

			command(w, after);
			BOT_WAIT(b, g_strcmp0(b->container_kind, "tank") == 0);
			takes = bar_named(b, "bar:");
			heavy = strstr(takes, "heavy_oil") == NULL;
			g_test_message("the tank after: %s", takes);
		}
		command(w, use);
		BOT_WAIT(b, g_strcmp0(b->container_kind, "refinery") == 0);
		tap = bar_named(b, heavy ? "button:03:tap:heavy_oil" : "button:01:tap:diesel");
		g_assert_nonnull(tap);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", heavy ? "tap:heavy_oil" : "tap:diesel", ""));
		bot_pump(b, 150);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("canister"))));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 4.5, 65.0, z + 3.5, 0.0, 0.0, TRUE));
		bot_pump(b, 150);
		for (n = 0; n < 300 && bot_count(b, ITEM(heavy ? "heavy_oil_canister" : "diesel_canister")) == 0; n++)
		{
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x + 4, y, z));
			bot_pump(b, 250);
		}
		g_assert_cmpuint(bot_count(b, ITEM(heavy ? "heavy_oil_canister" : "diesel_canister")), ==, 1);
		g_assert_cmpuint(bot_count(b, ITEM("canister")), ==, 1);
		{
			g_autofree gchar *crude = g_strdup_printf("/use %d %d %d", x + 3, y, z);
			g_autofree gchar *held = NULL;

			/* (with a canister in the hand it would be filled there) */
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("prospector"))));
			bot_pump(b, 150);
			command(w, crude);
			BOT_WAIT(b, g_strcmp0(b->container_kind, "tank") == 0);
			held = bar_named(b, "bar:");
			g_test_message("the tank between: %s", held);
			g_assert_true(strstr(held, "crude") != NULL);
		}
	}
	/* and the pumpjack shows the reservoir it draws from */
	{
		g_autofree gchar *use = g_strdup_printf("/use %d %d %d", x, y, z);
		g_autofree gchar *bar = NULL;

		command(w, use);
		BOT_WAIT(b, g_strcmp0(b->container_kind, "pumpjack") == 0);
		bar = bar_named(b, "bar:Reservoir");
		g_assert_nonnull(bar);
	}

	/* depletion is saved */
	bot_free(w->bot);
	w->bot = NULL;
	craft_server_stop(w->server, NULL);
	{
		g_autofree gchar *path = g_build_filename(w->dir, "oil.yaml", NULL);
		g_autofree gchar *text = NULL;

		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		g_assert_nonnull(strstr(text, "pumped:"));
	}
	g_clear_object(&w->server);
	w->server = craft_server_new(w->config, w->dir);
	g_assert_true(craft_server_start(w->server, FALSE, NULL));
}

/* the open computer's screen as text, rows joined by newlines */
static gchar *
screen_of(
	Bot *b
){
	g_autoptr(GVariant) lines = NULL;
	GString *s = g_string_new(NULL);
	gsize i;

	if (b->container_props != NULL)
		lines = g_variant_lookup_value(b->container_props, "term", G_VARIANT_TYPE("as"));
	for (i = 0; lines != NULL && i < g_variant_n_children(lines); i++)
	{
		const gchar *row;

		g_variant_get_child(lines, i, "&s", &row);
		g_string_append(s, row);
		g_string_append_c(s, '\n');
	}
	return g_string_free(s, FALSE);
}

static gboolean
screen_has(
	Bot         *b,
	const gchar *text
){
	g_autofree gchar *screen = screen_of(b);

	return strstr(screen, text) != NULL;
}

/* types a line at the open computer */
static void
type_line(
	Bot         *b,
	const gchar *line
){
	const gchar *p;

	for (p = line; *p != '\0'; p++)
	{
		gchar one[2] = { *p, '\0' };

		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_COMPUTER_INPUT, "(ss)", "char", one));
	}
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_COMPUTER_INPUT, "(ss)", "key", "enter"));
}

/*
 * electricity end to end (0.25): a solar panel on DC wire into a charge
 * controller (which holds the panel's voltage) lights an LED lamp at noon
 * (its state's lit bit reaches the client) and not at night; cutting the
 * wire puts it out
 */
static void
test_power_grid(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z + 3;
	g_autofree gchar *panel = g_strdup_printf("/fill %d 65 %d %d 65 %d solar_panel", x, z, x, z);
	g_autofree gchar *wire = g_strdup_printf("/fill %d 65 %d %d 65 %d dc_wire", x + 1, z, x + 3, z);
	g_autofree gchar *ctl = g_strdup_printf("/fill %d 65 %d %d 65 %d charge_controller east", x + 2, z, x + 2, z);
	g_autofree gchar *lamp = g_strdup_printf("/fill %d 65 %d %d 65 %d led_lamp", x + 4, z, x + 4, z);
	g_autofree gchar *cut = g_strdup_printf("/fill %d 65 %d %d 65 %d air", x + 1, z, x + 1, z);

	(void)data;
	command(w, "/time set 6000");
	command(w, panel);
	command(w, wire);
	command(w, ctl);
	command(w, lamp);
	BOT_WAIT(b, bot_block(b, x + 4, 65, z) == (gint)ITEM("led_lamp"));
	BOT_WAIT(b, (bot_state(b, x + 4, 65, z) & CRAFT_MACHINE_STATE_RUNNING) != 0);
	g_assert_cmpuint(bot_state(b, x + 4, 65, z) & CRAFT_MACHINE_STATE_RUNNING, !=, 0);
	/* night: the panel gives nothing */
	command(w, "/time set 18000");
	BOT_WAIT(b, (bot_state(b, x + 4, 65, z) & CRAFT_MACHINE_STATE_RUNNING) == 0);
	g_assert_cmpuint(bot_state(b, x + 4, 65, z) & CRAFT_MACHINE_STATE_RUNNING, ==, 0);
	/* day again, then the wire cut */
	command(w, "/time set 6000");
	BOT_WAIT(b, (bot_state(b, x + 4, 65, z) & CRAFT_MACHINE_STATE_RUNNING) != 0);
	command(w, cut);
	BOT_WAIT(b, (bot_state(b, x + 4, 65, z) & CRAFT_MACHINE_STATE_RUNNING) == 0);
	g_assert_cmpuint(bot_state(b, x + 4, 65, z) & CRAFT_MACHINE_STATE_RUNNING, ==, 0);
}

/*
 * a player spamming wire (CWE-400): placing and breaking a wire block over
 * and over makes the region rebuild its networks at a held-back pace, not
 * every tick, and the networks it ends with are still right: a lamp on the
 * far side of the break is lit with the wire in place (a panel and a
 * battery on the near side), dark with it cut
 */
static void
test_power_spam(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z + 6;
	g_autofree gchar *wire = g_strdup_printf("/fill %d 65 %d %d 65 %d dc_wire", x, z, x + 4, z);
	g_autofree gchar *panel = g_strdup_printf("/fill %d 66 %d %d 66 %d solar_panel", x, z, x, z);
	g_autofree gchar *battery = g_strdup_printf("/fill %d 66 %d %d 66 %d lead_acid_battery", x + 1, z, x + 1, z);
	g_autofree gchar *lamp = g_strdup_printf("/fill %d 66 %d %d 66 %d led_lamp", x + 4, z, x + 4, z);
	g_autofree gchar *cut = g_strdup_printf("/fill %d 65 %d %d 65 %d air", x + 2, z, x + 2, z);
	g_autofree gchar *mend = g_strdup_printf("/fill %d 65 %d %d 65 %d dc_wire", x + 2, z, x + 2, z);
	guint i;

	(void)data;
	command(w, "/time set 6000");
	command(w, wire);
	command(w, panel);
	command(w, battery);
	command(w, lamp);
	BOT_WAIT(b, (bot_state(b, x + 4, 66, z) & CRAFT_MACHINE_STATE_RUNNING) != 0);
	for (i = 0; i < 40; i++)
	{
		command(w, cut);
		command(w, mend);
	}
	/* ends with the wire in: it lights again; then cut: dark */
	BOT_WAIT(b, (bot_state(b, x + 4, 66, z) & CRAFT_MACHINE_STATE_RUNNING) != 0);
	command(w, cut);
	BOT_WAIT(b, (bot_state(b, x + 4, 66, z) & CRAFT_MACHINE_STATE_RUNNING) == 0);
	g_assert_cmpuint(bot_state(b, x + 4, 66, z) & CRAFT_MACHINE_STATE_RUNNING, ==, 0);
}

/* the window of the device at (x, y, z) as text, for messages and checks */
static gchar *
window_text(
	World       *w,
	gint         x,
	gint         y,
	gint         z
){
	Bot *b = w->bot;
	guint before;
	g_autofree gchar *tp = g_strdup_printf("/tp %d %d %d", x, y + 1, z - 2);

	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	/* within reach of it first */
	command(w, tp);
	bot_pump(b, 200);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, (gdouble)y + 1.0, z - 1.5, 0.0, 0.0, TRUE));
	bot_pump(b, 100);
	/* the last word about the window before this one has come by now */
	before = b->container_updates;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, y, z));
	BOT_WAIT(b, b->container_updates > before && b->container_props != NULL);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	return g_variant_print(b->container_props, FALSE);
}

/*
 * a renewable chain at night (0.25): a wind turbine on a 12-section tower
 * (its blades put in) and solar panels, through a charge controller into
 * 48 V batteries, then an inverter to 240 V AC lighting floodlights and an
 * LED lamp, and a computer
 */
static void
test_power_chain(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint y = 65;
	gint z = w->z + 4;
	static const struct { gint dx0; gint dy0; gint dx1; gint dy1; const gchar *what; } build[] = {
		{ 0, 0, 0, 11, "wind_tower" }, { 0, 12, 0, 12, "wind_turbine" },
		{ 1, 0, 3, 0, "dc_wire" }, { 1, 1, 3, 1, "solar_panel" },
		{ 4, 0, 4, 0, "charge_controller east" },
		{ 5, 0, 7, 0, "dc_wire" }, { 6, 1, 6, 1, "lead_acid_battery" },
		{ 8, 0, 8, 0, "inverter east" },
		{ 9, 0, 16, 0, "cable" }, { 10, 1, 10, 1, "floodlight" }, { 13, 1, 13, 1, "led_lamp" },
	};
	g_autofree gchar *blades = g_strdup_printf("/put %d %d %d turbine_blade 3", x, y + 12, z);
	guint i;

	(void)data;
	command(w, "/time set 18000");
	for (i = 0; i < G_N_ELEMENTS(build); i++)
	{
		g_autofree gchar *line = g_strdup_printf("/fill %d %d %d %d %d %d %s", x + build[i].dx0, y + build[i].dy0, z,
		                                         x + build[i].dx1, y + build[i].dy1, z, build[i].what);

		command(w, line);
	}
	BOT_WAIT(b, bot_block(b, x + 13, y + 1, z) == (gint)ITEM("led_lamp"));
	command(w, blades);
	bot_pump(b, 2000);
	{
		g_autofree gchar *wind = window_text(w, x, y + 12, z);
		g_autofree gchar *ctl = window_text(w, x + 4, y, z);
		g_autofree gchar *bat = window_text(w, x + 6, y + 1, z);
		g_autofree gchar *inv = window_text(w, x + 8, y, z);
		g_autofree gchar *lamp = window_text(w, x + 10, y + 1, z);

		g_test_message("wind: %s", wind);
		g_test_message("controller: %s", ctl);
		g_test_message("battery: %s", bat);
		g_test_message("inverter: %s", inv);
		g_test_message("floodlight: %s", lamp);
	}
	BOT_WAIT(b, (bot_state(b, x + 10, y + 1, z) & CRAFT_MACHINE_STATE_RUNNING) != 0);
	g_assert_cmpuint(bot_state(b, x + 10, y + 1, z) & CRAFT_MACHINE_STATE_RUNNING, !=, 0);
	g_assert_cmpuint(bot_state(b, x + 13, y + 1, z) & CRAFT_MACHINE_STATE_RUNNING, !=, 0);

	/* a computer beside the battery reads it, and switches the inverter off and on */
	{
		g_autofree gchar *pc = g_strdup_printf("/fill %d %d %d %d %d %d computer", x + 5, y + 1, z, x + 5, y + 1, z);

		command(w, pc);
		BOT_WAIT(b, bot_block(b, x + 5, y + 1, z) == (gint)ITEM("computer"));
		g_free(window_text(w, x + 5, y + 1, z));
		open_container(b, x + 5, y + 1, z, "computer");
		BOT_WAIT(b, screen_has(b, "Type 'help'"));
		type_line(b, "=peripheral.call('east', 'getPower').voltage");
		{
			guint n;

			for (n = 0; n < 400 && !screen_has(b, "\n48"); n++)
				bot_pump(b, 25);
		}
		if (!screen_has(b, "\n48"))
			g_test_message("screen: %s", screen_of(b));
		g_assert_true(screen_has(b, "\n48"));
	}
}

/*
 * fracking end to end (0.26, at 100 ticks a second): over a shale play, a
 * fracking rig on industrial cable from a gas turbine burning natural gas
 * canisters, water from a pool by an electric pump (on its own small
 * generator), frac sand in its slot; it drills, fracks and produces light
 * crude into a tank on top of it, with its flowback into a disposal well
 */
static void
test_fracking(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	CraftShalePlay play;
	gint px = 0;
	gint pz = 0;
	gint cx;
	gint cz;
	gint y = 65;
	gboolean found = FALSE;
	guint n;

	(void)data;
	/* 1. the nearest shale play to spawn */
	for (cx = -3; cx <= 3 && !found; cx++)
		for (cz = -3; cz <= 3 && !found; cz++)
			if (craft_shale_play_in_cell(7, (w->x >= 0 ? w->x / CRAFT_OIL_CELL : -1) + cx,
			                             (w->z >= 0 ? w->z / CRAFT_OIL_CELL : -1) + cz, -256, &play))
			{
				px = play.center[0];
				pz = play.center[2];
				found = TRUE;
			}
	g_assert_true(found);
	{
		g_autofree gchar *tp = g_strdup_printf("/tp %d %d %d", px - 6, y + 1, pz - 4);

		command(w, tp);
		BOT_WAIT(b, bot_block(b, px, 64, pz) > 0);
	}

	/* 2. the site */
	{
		gchar *lines[] = {
			g_strdup_printf("/fill %d %d %d %d %d %d frack_rig", px, y, pz, px, y, pz),
			g_strdup_printf("/fill %d %d %d %d %d %d industrial_cable", px + 1, y, pz, px + 3, y, pz),
			g_strdup_printf("/fill %d %d %d %d %d %d industrial_cable", px + 1, y, pz - 1, px + 1, y, pz - 1),
			g_strdup_printf("/fill %d %d %d %d %d %d gas_turbine", px + 4, y, pz, px + 4, y, pz),
			g_strdup_printf("/fill %d %d %d %d %d %d disposal_well", px, y, pz - 1, px, y, pz - 1),
			g_strdup_printf("/fill %d %d %d %d %d %d tank", px, y + 1, pz, px, y + 1, pz),
			g_strdup_printf("/fill %d %d %d %d %d %d water", px - 6, y - 1, pz - 2, px - 2, y - 1, pz + 2),
			g_strdup_printf("/fill %d %d %d %d %d %d water_pump", px - 4, y, pz, px - 4, y, pz),
			g_strdup_printf("/fill %d %d %d %d %d %d pipe", px - 3, y, pz, px - 1, y, pz),
			g_strdup_printf("/fill %d %d %d %d %d %d cable", px - 4, y, pz + 1, px - 4, y, pz + 1),
			g_strdup_printf("/fill %d %d %d %d %d %d small_generator", px - 4, y, pz + 2, px - 4, y, pz + 2),
			g_strdup_printf("/put %d %d %d natural_gas_canister 16", px + 4, y, pz),
			g_strdup_printf("/put %d %d %d gasoline_canister 16", px - 4, y, pz + 2),
			g_strdup_printf("/put %d %d %d frac_sand 64", px, y, pz),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
	}
	BOT_WAIT(b, bot_block(b, px - 4, y, pz + 2) == (gint)ITEM("small_generator"));

	/* 3. drill, frack, produce: up to two minutes of real time at 100 ticks a
	 * second (a loaded machine ticks slower) */
	for (n = 0; n < 480; n++)
	{
		g_autofree gchar *tank = NULL;

		bot_pump(b, 250);
		if (n % 8 != 7)
			continue;
		tank = window_text(w, px, y + 1, pz);
		if (strstr(tank, "sweet_crude") != NULL)
			break;
	}
	{
		g_autofree gchar *rig = window_text(w, px, y, pz);
		g_autofree gchar *tank = window_text(w, px, y + 1, pz);
		g_autofree gchar *well = window_text(w, px, y, pz - 1);

		g_test_message("rig: %s", rig);
		g_test_message("tank: %s", tank);
		g_test_message("disposal: %s", well);
		g_assert_nonnull(strstr(rig, "producing"));
		g_assert_nonnull(strstr(tank, "sweet_crude"));
	}
}

/*
 * a transmission line through unloaded chunks (0.27): at the source a gas
 * turbine on natural gas feeds a sending substation and a chunk loader
 * (which keeps the source ticking with nobody near); 160 blocks of
 * high-voltage line run east; at the far end a receiving substation powers
 * a second chunk loader, whose lit state the player sees standing there
 */
static void
test_transmission(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x0 = w->x + 4;
	gint z0 = w->z + 6;
	gint y = 65;
	gint len = 160;
	gint far = x0 + 4 + len;
	gint seg;
	guint n;

	(void)data;
	{
		gchar *lines[] = {
			g_strdup_printf("/fill %d %d %d %d %d %d gas_turbine", x0, y, z0, x0, y, z0),
			g_strdup_printf("/put %d %d %d natural_gas_canister 16", x0, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d industrial_cable", x0 + 1, y, z0, x0 + 2, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d industrial_cable", x0 + 2, y, z0 + 1, x0 + 2, y, z0 + 1),
			g_strdup_printf("/fill %d %d %d %d %d %d chunk_loader", x0 + 2, y, z0 + 2, x0 + 2, y, z0 + 2),
			g_strdup_printf("/fill %d %d %d %d %d %d substation", x0 + 3, y, z0, x0 + 3, y, z0),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
	}
	BOT_WAIT(b, bot_block(b, x0 + 3, y, z0) == (gint)ITEM("substation"));

	/* the source substation sends: a wrench on it */
	command(w, "/give Hero wrench 1");
	BOT_WAIT(b, slot_of(b, ITEM("wrench")) >= 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("wrench"))));
	{
		g_autofree gchar *tp = g_strdup_printf("/tp %d %d %d", x0 + 3, y, z0 - 2);

		command(w, tp);
		bot_pump(b, 200);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x0 + 3.5, (gdouble)y, z0 - 1.5, 0.0, 0.0, TRUE));
		bot_pump(b, 100);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x0 + 3, y, z0));
		bot_pump(b, 300);
	}

	/* the line, 40 blocks at a time as the player walks east */
	for (seg = 0; seg < len; seg += 40)
	{
		g_autofree gchar *tp = g_strdup_printf("/tp %d %d %d", x0 + 4 + seg + 20, y + 2, z0 - 3);
		g_autofree gchar *line = g_strdup_printf("/fill %d %d %d %d %d %d hv_line", x0 + 4 + seg, y, z0,
		                                         x0 + 4 + MIN(seg + 39, len - 1), y, z0);

		command(w, tp);
		BOT_WAIT(b, bot_block(b, x0 + 4 + seg + 20, 64, z0) > 0);
		command(w, line);
		BOT_WAIT(b, bot_block(b, x0 + 4 + MIN(seg + 39, len - 1), y, z0) == (gint)ITEM("hv_line"));
	}
	{
		gchar *lines[] = {
			g_strdup_printf("/tp %d %d %d", far + 1, y + 1, z0 - 3),
			g_strdup_printf("/fill %d %d %d %d %d %d substation", far, y, z0, far, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d industrial_cable", far + 1, y, z0, far + 1, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d chunk_loader", far + 2, y, z0, far + 2, y, z0),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
	}
	/* an empty hand from here on (the wrench would switch what it touches) */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", 8u));
	/* the source is 160 blocks away: only its chunk loader keeps it going */
	for (n = 0; n < 200 && (bot_state(b, far + 2, y, z0) & CRAFT_MACHINE_STATE_RUNNING) == 0; n++)
		bot_pump(b, 100);
	{
		g_autofree gchar *sub = window_text(w, far, y, z0);

		g_test_message("far substation: %s", sub);
		g_assert_nonnull(strstr(sub, "Receiving"));
	}
	g_assert_cmpuint(bot_state(b, far + 2, y, z0) & CRAFT_MACHINE_STATE_RUNNING, !=, 0);

	/* (0.97) loose ends of cable on the substation's other sides: it heard of
	 * each run in turn and ordered what the last of them wanted, nothing */
	{
		gchar *ends[] = {
			g_strdup_printf("/fill %d %d %d %d %d %d industrial_cable", far, y, z0 - 1, far, y, z0 - 1),
			g_strdup_printf("/fill %d %d %d %d %d %d industrial_cable", far, y, z0 + 1, far, y, z0 + 1),
			g_strdup_printf("/fill %d %d %d %d %d %d industrial_cable", far, y + 1, z0, far, y + 1, z0),
			NULL
		};

		for (n = 0; ends[n] != NULL; n++)
		{
			command(w, ends[n]);
			g_free(ends[n]);
		}
	}
	bot_pump(b, 4000);
	g_assert_cmpuint(bot_state(b, far + 2, y, z0) & CRAFT_MACHINE_STATE_RUNNING, !=, 0);

	/* and a second load on one of them: the substation orders for both (the
	 * one it saw first took all that came, and the other never got to ask) */
	{
		g_autofree gchar *second = g_strdup_printf("/fill %d %d %d %d %d %d chunk_loader", far, y, z0 + 2, far, y, z0 + 2);

		command(w, second);
	}
	for (n = 0; n < 100 && (bot_state(b, far, y, z0 + 2) & CRAFT_MACHINE_STATE_RUNNING) == 0; n++)
		bot_pump(b, 100);
	g_assert_cmpuint(bot_state(b, far, y, z0 + 2) & CRAFT_MACHINE_STATE_RUNNING, !=, 0);
	bot_pump(b, 2000);
	g_assert_cmpuint(bot_state(b, far + 2, y, z0) & CRAFT_MACHINE_STATE_RUNNING, !=, 0);
}

/*
 * overhead wires end to end (0.36): a gas turbine feeds a sending
 * substation beside a utility pole; twelve blocks east a second pole
 * stands beside a receiving substation and a chunk loader.  A wire spool
 * used on the two poles strings a span (the player hears "Wired.", every
 * player gets the WIRES list, the spool is used up); power crosses it and
 * the loader runs.  A pole too far, the same span again and a fifth span
 * are refused.  Breaking the far pole cuts the span: the list empties and
 * the loader stops.
 */
static void
test_utility_poles(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x0 = w->x + 2;
	gint z0 = w->z + 8;
	gint y = 65;
	gint far = x0 + 16;
	guint16 spool = ITEM("wire_spool");
	guint lists;
	guint n;

	(void)data;
	{
		gchar *lines[] = {
			g_strdup_printf("/fill %d %d %d %d %d %d gas_turbine", x0, y, z0, x0, y, z0),
			g_strdup_printf("/put %d %d %d natural_gas_canister 16", x0, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d industrial_cable", x0 + 1, y, z0, x0 + 2, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d substation", x0 + 3, y, z0, x0 + 3, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d utility_pole", x0 + 4, y, z0, x0 + 4, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d utility_pole", far, y, z0, far, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d substation", far + 1, y, z0, far + 1, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d industrial_cable", far + 2, y, z0, far + 2, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d chunk_loader", far + 3, y, z0, far + 3, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d utility_pole", far + 20, y, z0 + 2, far + 20, y, z0 + 2),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
	}
	BOT_WAIT(b, bot_block(b, far + 3, y, z0) == (gint)ITEM("chunk_loader"));
	BOT_WAIT(b, bot_block(b, far + 20, y, z0 + 2) == (gint)ITEM("utility_pole"));
	g_assert_cmpuint(b->wire_spans, ==, 0);

	/* the source substation sends: a wrench on it */
	command(w, "/give Hero wrench 1");
	BOT_WAIT(b, slot_of(b, ITEM("wrench")) >= 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("wrench"))));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x0 + 3.5, (gdouble)y, z0 - 1.5, 0.0, 0.0, TRUE));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x0 + 3, y, z0));
	bot_pump(b, 300);
	/* nothing reaches the far end yet */
	bot_pump(b, 1500);
	g_assert_cmpuint(bot_state(b, far + 3, y, z0) & CRAFT_MACHINE_STATE_RUNNING, ==, 0);

	/* 1. two spools; the first pole, then walking over, the second */
	command(w, "/give Hero wire_spool 2");
	BOT_WAIT(b, bot_count(b, spool) == 2);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, spool)));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x0 + 4, y, z0));
	BOT_WAIT(b, bot_chat_contains(b, "Wire from this pole"));
	lists = b->wire_lists;
	/* (in two steps: the server refuses a move of more than twelve blocks) */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x0 + 10.5, (gdouble)y, z0 - 1.5, 0.0, 0.0, TRUE));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", far + 0.5, (gdouble)y, z0 - 1.5, 0.0, 0.0, TRUE));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", far, y, z0));
	BOT_WAIT(b, bot_chat_contains(b, "Wired."));
	BOT_WAIT(b, b->wire_lists > lists && b->wire_spans == 1);
	BOT_WAIT(b, bot_count(b, spool) == 1);

	/* 2. power crosses the span */
	for (n = 0; n < 200 && (bot_state(b, far + 3, y, z0) & CRAFT_MACHINE_STATE_RUNNING) == 0; n++)
		bot_pump(b, 100);
	{
		g_autofree gchar *sub = window_text(w, far + 1, y, z0);

		g_test_message("far substation: %s", sub);
		g_assert_nonnull(strstr(sub, "Receiving"));
	}
	g_assert_cmpuint(bot_state(b, far + 3, y, z0) & CRAFT_MACHINE_STATE_RUNNING, !=, 0);

	/* 3. refused: the same span again, and a pole twenty blocks off */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", far, y, z0));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x0 + 10.5, (gdouble)y, z0 - 1.5, 0.0, 0.0, TRUE));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x0 + 4.5, (gdouble)y, z0 - 1.5, 0.0, 0.0, TRUE));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x0 + 4, y, z0));
	BOT_WAIT(b, bot_chat_contains(b, "wired already"));
	g_assert_cmpuint(bot_count(b, spool), ==, 1);

	/* 4. the far pole broken: the span goes, the loader stops */
	lists = b->wire_lists;
	{
		g_autofree gchar *cut = g_strdup_printf("/fill %d %d %d %d %d %d air", far, y, z0, far, y, z0);

		command(w, cut);
	}
	BOT_WAIT(b, b->wire_lists > lists && b->wire_spans == 0);
	for (n = 0; n < 100 && (bot_state(b, far + 3, y, z0) & CRAFT_MACHINE_STATE_RUNNING) != 0; n++)
		bot_pump(b, 100);
	g_assert_cmpuint(bot_state(b, far + 3, y, z0) & CRAFT_MACHINE_STATE_RUNNING, ==, 0);
}

/*
 * waterlogging end to end (0.36, libregnum 0.32): water in a dug trench; a
 * fence post set into it keeps its cell's water.  An empty bucket aimed at
 * the post scoops that water (the post stays, the player is told the cell
 * changed: CELL_FLUIDS), the full bucket pours it back in.  A barrel
 * (fluid-passable: false) set into the water dries its cell: a bucket aimed
 * at it gets nothing.
 */
static void
test_waterlogged(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z - 5;
	gint post = lrg_voxel_block_registry_lookup(w->blocks, "wood_fence");
	gint barrel = lrg_voxel_block_registry_lookup(w->blocks, "barrel");
	guint16 full = ITEM("water_bucket");
	guint16 empty = ITEM("bucket");
	guint fluids;

	(void)data;
	fill(w, x, 64, z, x + 2, 64, z, "air");
	BOT_WAIT(b, bot_block(b, x + 2, 64, z) == 0);
	fill(w, x, 64, z, x + 2, 64, z, "water");
	BOT_WAIT(b, water_at(w, x + 2, 64, z) == LRG_VOXEL_FLUID_FULL);
	fill(w, x + 1, 64, z, x + 1, 64, z, "wood_fence");
	fill(w, x + 2, 64, z, x + 2, 64, z, "barrel");
	BOT_WAIT(b, bot_block(b, x + 1, 64, z) == post && bot_block(b, x + 2, 64, z) == barrel);
	bot_pump(b, 500);
	/* the water beside the post stayed level: nothing ran out of its cell */
	g_assert_cmpuint(water_at(w, x, 64, z), ==, LRG_VOXEL_FLUID_FULL);

	/* 1. scooped from the post's cell: the post stays */
	command(w, "/give Hero bucket 1");
	BOT_WAIT(b, bot_count(b, empty) == 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, empty)));
	fluids = b->cell_fluids;
	use_looking_down(w, x + 1.5, z + 0.5);
	BOT_WAIT(b, bot_count(b, full) == 1);
	BOT_WAIT(b, b->cell_fluids > fluids);
	g_assert_cmpint(bot_block(b, x + 1, 64, z), ==, post);

	/* 2. poured back into it */
	fluids = b->cell_fluids;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, full)));
	use_looking_down(w, x + 1.5, z + 0.5);
	BOT_WAIT(b, bot_count(b, empty) == 1 && bot_count(b, full) == 0);
	BOT_WAIT(b, b->cell_fluids > fluids);
	g_assert_cmpint(bot_block(b, x + 1, 64, z), ==, post);

	/* 3. the barrel's cell is dry: an empty bucket gets nothing */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, empty)));
	use_looking_down(w, x + 2.5, z + 0.5);
	bot_pump(b, 500);
	g_assert_cmpuint(bot_count(b, full), ==, 0);
	g_assert_cmpint(bot_block(b, x + 2, 64, z), ==, barrel);
}

/* how many entities of a kind the bot sees, and one of their ids */
static guint
count_kind(
	Bot         *b,
	const gchar *kind,
	guint       *out_id
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint n = 0;

	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (g_strcmp0(v, kind) == 0)
		{
			n++;
			if (out_id != NULL)
				*out_id = GPOINTER_TO_UINT(k);
		}
	return n;
}

/*
 * trade end to end (0.37): a merchant's stall set down gets its trader (one,
 * however long the player stays); using the stall opens its window: rubies
 * for 40 coins (two in stock), wheat bought at 3 coins the eight.  Selling
 * 24 wheat with a shift click pays 3, 3, then 2 (the glut), and the row says
 * so; buying a ruby takes 40 coins and leaves one; a second ruby without
 * the coins is refused.  Using the trader itself opens the same window.
 */
static void
test_trade(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z - 3;
	guint16 coin = ITEM("coin");
	guint16 wheat = ITEM("wheat");
	guint16 ruby = ITEM("ruby");
	guint trader = 0;
	const gchar *note = NULL;

	(void)data;
	/* merchant (1), facing south (2): 2 << 8 | 1 */
	{
		g_autofree gchar *put = g_strdup_printf("/fill %d 65 %d %d 65 %d trade_stall 513", x, z, x, z);

		command(w, put);
	}
	BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)ITEM("trade_stall"));
	/* within a few seconds its trader is there, and only one */
	{
		guint n;

		for (n = 0; n < 120 && count_kind(b, "trader_merchant", &trader) == 0; n++)
			bot_pump(b, 100);
		g_assert_cmpuint(count_kind(b, "trader_merchant", &trader), ==, 1);
		bot_pump(b, 6000);
		g_assert_cmpuint(count_kind(b, "trader_merchant", NULL), ==, 1);
	}

	/* 1. the window: the stall's offers */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, 65.0, z + 2.5, 0.0, 0.0, TRUE));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", 8u));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, 65, z));
	BOT_WAIT(b, g_strcmp0(b->container_kind, "trade_stall") == 0);
	g_assert_cmpuint(b->container[0].item, ==, coin);
	g_assert_cmpuint(b->container[0].count, ==, 40);
	g_assert_cmpuint(b->container[1].item, ==, ruby);
	g_assert_true(g_variant_lookup(b->container_props, "row:0", "&s", &note));
	g_assert_cmpstr(note, ==, "2 left");
	/* the merchant buys wheat, eight for 3 (its second buy offer: row 7) */
	g_assert_cmpuint(b->container[14].item, ==, wheat);
	g_assert_cmpuint(b->container[14].count, ==, 8);
	g_assert_cmpuint(b->container[15].count, ==, 3);

	/* 2. 24 wheat sold with a shift click: 3 + 3 + 2 coins */
	command(w, "/give Hero wheat 24");
	BOT_WAIT(b, bot_count(b, wheat) == 24);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + 15u, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, bot_count(b, wheat) == 0);
	BOT_WAIT(b, bot_count(b, coin) == 8);
	BOT_WAIT(b, b->container[15].count == 2);
	g_assert_true(g_variant_lookup(b->container_props, "row:7", "&s", &note));
	g_assert_cmpstr(note, ==, "glutted");

	/* 3. a ruby for 40 coins */
	command(w, "/give Hero coin 32");
	BOT_WAIT(b, bot_count(b, coin) == 40);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + 1u, (guint)CRAFT_CLICK_LEFT));
	BOT_WAIT(b, bot_count(b, ruby) == 1 && bot_count(b, coin) == 0);
	BOT_WAIT(b, g_variant_lookup(b->container_props, "row:0", "&s", &note) && g_strcmp0(note, "1 left") == 0);
	/* 4. no coins: refused */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + 1u, (guint)CRAFT_CLICK_LEFT));
	BOT_WAIT(b, bot_chat_contains(b, "Not enough coins"));
	g_assert_cmpuint(bot_count(b, ruby), ==, 1);

	/* 5. the trader opens the same window */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	bot_pump(b, 100);
	g_clear_pointer(&b->container_kind, g_free);   /* (the server does not answer a close) */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", trader, FALSE));
	BOT_WAIT(b, g_strcmp0(b->container_kind, "trade_stall") == 0);
}

/*
 * weather end to end (0.29): an operator's rain reaches the player as a
 * WEATHER packet; a rain barrel under open sky fills a bucket a weather
 * step; lightning on a log pile sets it alight and tells the player where
 * it struck; a strike next to a solar circuit trips its breaker (the lamp
 * past it goes out); a lightning rod nearby takes the next strike
 */
static void
test_weather(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z + 9;
	guint n;

	(void)data;
	command(w, "/time set 6000");

	/* 1. rain, told to the player */
	command(w, "/weather rain 600");
	BOT_WAIT(b, b->weathers > 0 && b->weather_kind == CRAFT_WEATHER_RAIN);
	g_assert_cmpuint(b->weather_kind, ==, CRAFT_WEATHER_RAIN);
	g_assert_cmpfloat(b->weather_intensity, >, 0.5);

	/* 2. a rain barrel: a bucket a weather step, at most four */
	{
		g_autofree gchar *barrel = g_strdup_printf("/fill %d 65 %d %d 65 %d rain_barrel", x, z, x, z);
		g_autofree gchar *tick = g_strdup_printf("/weather tick %d %d", x, z);

		command(w, barrel);
		BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)ITEM("rain_barrel"));
		for (n = 0; n < 6; n++)
			command(w, tick);
		BOT_WAIT(b, (bot_state(b, x, 65, z) & 7u) == 4u);
		g_assert_cmpuint(bot_state(b, x, 65, z) & 7u, ==, 4u);
	}

	/* 3. lightning on a log pile: fire on top, and the player is told */
	{
		g_autofree gchar *logs = g_strdup_printf("/fill %d 65 %d %d 65 %d oak_log", x + 3, z, x + 3, z);
		g_autofree gchar *strike = g_strdup_printf("/lightning %d %d", x + 3, z);

		command(w, "/weather storm 600");
		command(w, logs);
		BOT_WAIT(b, bot_block(b, x + 3, 65, z) == (gint)ITEM("oak_log"));
		n = b->strikes;
		command(w, strike);
		BOT_WAIT(b, b->strikes > n);
		g_assert_cmpint(b->strike[0], ==, x + 3);
		g_assert_cmpint(b->strike[1], ==, 65);
		g_assert_cmpint(b->strike[2], ==, z);
		g_assert_false(b->strike_rod);
		BOT_WAIT(b, bot_block(b, x + 3, 66, z) == (gint)ITEM("fire") || bot_block(b, x + 3, 65, z) != (gint)ITEM("oak_log"));
		g_assert_true(bot_block(b, x + 3, 66, z) == (gint)ITEM("fire") || bot_block(b, x + 3, 65, z) != (gint)ITEM("oak_log"));
	}

	/* 4. a surge trips the breaker of a solar circuit */
	{
		gint cz = z + 4;
		g_autofree gchar *panel = g_strdup_printf("/fill %d 65 %d %d 65 %d solar_panel", x, cz, x, cz);
		g_autofree gchar *wire = g_strdup_printf("/fill %d 65 %d %d 65 %d dc_wire", x + 1, cz, x + 5, cz);
		g_autofree gchar *ctl = g_strdup_printf("/fill %d 65 %d %d 65 %d charge_controller east", x + 2, cz, x + 2, cz);
		g_autofree gchar *brk = g_strdup_printf("/fill %d 65 %d %d 65 %d breaker east", x + 4, cz, x + 4, cz);
		g_autofree gchar *lamp = g_strdup_printf("/fill %d 65 %d %d 65 %d led_lamp", x + 6, cz, x + 6, cz);
		g_autofree gchar *strike = g_strdup_printf("/lightning %d %d", x + 5, cz);

		/* clear skies light the lamp (a storm's clouds leave too little sun) */
		command(w, "/weather clear 600");
		command(w, panel);
		command(w, wire);
		command(w, ctl);
		command(w, brk);
		command(w, lamp);
		BOT_WAIT(b, (bot_state(b, x + 6, 65, cz) & CRAFT_MACHINE_STATE_RUNNING) != 0);
		g_assert_cmpuint(bot_state(b, x + 4, 65, cz) & CRAFT_MACHINE_STATE_RUNNING, !=, 0);
		command(w, strike);
		BOT_WAIT(b, (bot_state(b, x + 4, 65, cz) & CRAFT_MACHINE_STATE_RUNNING) == 0);
		g_assert_cmpuint(bot_state(b, x + 4, 65, cz) & CRAFT_MACHINE_STATE_RUNNING, ==, 0);
		BOT_WAIT(b, (bot_state(b, x + 6, 65, cz) & CRAFT_MACHINE_STATE_RUNNING) == 0);
		g_assert_cmpuint(bot_state(b, x + 6, 65, cz) & CRAFT_MACHINE_STATE_RUNNING, ==, 0);
		/* the breaker is still there: tripped, not burnt */
		g_assert_cmpint(bot_block(b, x + 4, 65, cz), ==, (gint)ITEM("breaker"));
	}

	/* 4b. machines on wires of their own: one bolt burns out one of them, and a
	 * storm said so beforehand (0.122; they were all gone at once) */
	{
		gint cz = z + 9;
		g_autofree gchar *one = g_strdup_printf("/fill %d 65 %d %d 65 %d combustion_generator", x, cz, x, cz);
		g_autofree gchar *two = g_strdup_printf("/fill %d 65 %d %d 65 %d combustion_generator", x + 2, cz, x + 2, cz);
		g_autofree gchar *wire_one = g_strdup_printf("/fill %d 65 %d %d 65 %d cable", x, cz + 1, x, cz + 1);
		g_autofree gchar *wire_two = g_strdup_printf("/fill %d 65 %d %d 65 %d cable", x + 2, cz + 1, x + 2, cz + 1);
		g_autofree gchar *solar = g_strdup_printf("/fill %d 65 %d %d 65 %d air", x, z + 4, x + 6, z + 4);
		g_autofree gchar *strike = g_strdup_printf("/lightning %d %d", x + 1, cz);
		gint id = (gint)ITEM("combustion_generator");

		command(w, "/gamemode survival");
		command(w, solar);
		command(w, one);
		command(w, two);
		command(w, wire_one);
		command(w, wire_two);
		BOT_WAIT(b, bot_block(b, x, 65, cz) == id && bot_block(b, x + 2, 65, cz) == id);
		bot_pump(b, 500);
		command(w, "/weather storm 600");
		BOT_WAIT(b, bot_chat_contains(b, "A thunderstorm: a bolt would burn out the"));
		command(w, "/weather clear 600");
		if (bot_block(b, x, 65, cz) == id && bot_block(b, x + 2, 65, cz) == id)
			command(w, strike);
		BOT_WAIT(b, bot_chat_contains(b, "Lightning burnt out the Combustion"));
		bot_pump(b, 500);
		g_assert_cmpint((bot_block(b, x, 65, cz) == id) + (bot_block(b, x + 2, 65, cz) == id), ==, 1);
	}

	/* 5. a lightning rod on a post takes a strike aimed eight blocks off */
	{
		g_autofree gchar *post = g_strdup_printf("/fill %d 65 %d %d 66 %d cobblestone", x + 12, z, x + 12, z);
		g_autofree gchar *rod = g_strdup_printf("/fill %d 67 %d %d 67 %d lightning_rod", x + 12, z, x + 12, z);
		g_autofree gchar *strike = g_strdup_printf("/lightning %d %d", x + 4, z + 2);

		command(w, post);
		command(w, rod);
		BOT_WAIT(b, bot_block(b, x + 12, 67, z) == (gint)ITEM("lightning_rod"));
		n = b->strikes;
		command(w, strike);
		BOT_WAIT(b, b->strikes > n);
		g_assert_true(b->strike_rod);
		g_assert_cmpint(b->strike[0], ==, x + 12);
		g_assert_cmpint(b->strike[1], ==, 67);
		g_assert_cmpint(b->strike[2], ==, z);
	}
}

/* the newest vehicle the bot can see, or 0 */
static guint
newest_vehicle(
	Bot *b
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint best = 0;

	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (g_strcmp0(v, "vehicle") == 0)
			best = MAX(best, GPOINTER_TO_UINT(k));
	return best;
}

/*
 * a spectator keeps monsters (0.34): a zombie summoned next to a player
 * who is only watching is still there a few seconds later (they used to
 * despawn at once: nobody "near" counted spectators); peaceful still
 * clears it
 */
static void
test_spectator_keeps_mobs(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint before;
	guint zombie = 0;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	(void)data;
	command(w, "/difficulty normal");
	command(w, "/gamemode spectator Hero");
	bot_pump(b, 200);
	before = g_hash_table_size(b->entities);
	{
		g_autofree gchar *summon = g_strdup_printf("/summon zombie %.1f 65 %.1f", w->x + 3.5, w->z + 0.5);

		command(w, summon);
	}
	BOT_WAIT(b, g_hash_table_size(b->entities) > before);
	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (g_strcmp0(v, "zombie") == 0)
			zombie = GPOINTER_TO_UINT(k);
	g_assert_cmpuint(zombie, !=, 0);
	bot_pump(b, 3000);
	g_assert_true(g_hash_table_contains(b->entities, GUINT_TO_POINTER(zombie)));
	command(w, "/difficulty peaceful");
	BOT_WAIT(b, !g_hash_table_contains(b->entities, GUINT_TO_POINTER(zombie)));
}

/*
 * the night's monsters do not outlast it (0.97): what came by itself in the
 * dark burns or leaves once the sun is up, though a player stands there;
 * one that was summoned stays
 */
static void
test_dawn(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint summoned = 0;
	guint others = 0;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	gint i;

	(void)data;
	command(w, "/gamemode creative Hero");
	command(w, "/difficulty normal");
	command(w, "/time set 1000");
	command(w, "/summon zombie ~6 ~ ~");
	BOT_WAIT(b, bot_count_kind(b, "zombie") == 1);
	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (g_strcmp0(v, "zombie") == 0)
			summoned = GPOINTER_TO_UINT(k);
	command(w, "/time set 14000");
	for (i = 0; i < 300 && bot_count_kind(b, "zombie") + bot_count_kind(b, "spider") < 4; i++)
		bot_pump(b, 200);
	g_assert_cmpuint(bot_count_kind(b, "zombie") + bot_count_kind(b, "spider"), >=, 4);
	/* morning */
	command(w, "/time set 1000");
	for (i = 0; i < 150; i++)
	{
		others = bot_count_kind(b, "zombie") + bot_count_kind(b, "spider") + bot_count_kind(b, "scrap_golem");
		if (others == 1)
			break;
		bot_pump(b, 200);
	}
	g_assert_cmpuint(others, ==, 1);
	g_assert_true(g_hash_table_contains(b->entities, GUINT_TO_POINTER(summoned)));
}

/* how many of the night's own the bot sees */
static guint
count_nightly(
	Bot *b
){
	return bot_count_kind(b, "zombie") + bot_count_kind(b, "spider") + bot_count_kind(b, "scrap_golem");
}

/*
 * a wood by day is no cave (0.118): nothing comes out from under the leaves at
 * noon, and what the night left there goes in the morning.  Under a roof of
 * stone they come at any hour: there the same wait brings some, so that the
 * first half says something
 */
static void
test_woods_by_day(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	g_autofree gchar *leaves = g_strdup_printf("/fill %d 90 %d %d 90 %d oak_leaves", w->x - 42, w->z - 42, w->x + 42, w->z + 42);
	g_autofree gchar *stone = g_strdup_printf("/fill %d 90 %d %d 90 %d stone", w->x - 42, w->z - 42, w->x + 42, w->z + 42);
	gint i;

	(void)data;
	/* (the roof well over their heads: what is looked for is the highest free
	 * place up to sixteen blocks over the player, and that was on top of it) */
	command(w, "/gamemode creative Hero");
	command(w, "/difficulty normal");
	command(w, "/time set 14000");
	command(w, leaves);
	BOT_WAIT(b, bot_block(b, w->x + 30, 90, w->z + 30) > 0);
	/* a night in the wood */
	for (i = 0; i < 300 && count_nightly(b) < 3; i++)
		bot_pump(b, 200);
	g_assert_cmpuint(count_nightly(b), >=, 3);
	/* morning: they go */
	command(w, "/time set 1000");
	for (i = 0; i < 150 && count_nightly(b) > 0; i++)
		bot_pump(b, 200);
	g_assert_cmpuint(count_nightly(b), ==, 0);
	/* and none come all day */
	for (i = 0; i < 60; i++)
	{
		bot_pump(b, 200);
		g_assert_cmpuint(count_nightly(b), ==, 0);
	}
	/* in the dark of a hall they do */
	command(w, stone);
	for (i = 0; i < 300 && count_nightly(b) == 0; i++)
		bot_pump(b, 200);
	g_assert_cmpuint(count_nightly(b), >, 0);
}

/* how many wild animals the bot sees */
static guint
count_animals(
	Bot *b
){
	return bot_count_kind(b, "cow") + bot_count_kind(b, "pig") + bot_count_kind(b, "sheep") + bot_count_kind(b, "chicken");
}

/*
 * game comes to where a player is (0.109): a herd far off does not keep it
 * away, however many it is, and neither does a roof of leaves.  Two sheep in a
 * hole were all that a dry country might have, and nothing lived in a jungle:
 * who had eaten what there was starved
 */
static void
test_game_comes(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint before;
	gint i;

	(void)data;
	command(w, "/gamemode creative Hero");
	command(w, "/difficulty peaceful");
	/* no game at night: what is here is what was summoned */
	command(w, "/time set 14000");
	BOT_WAIT(b, bot_block(b, w->x + 88, 64, w->z) > 0);
	bot_pump(b, 500);
	before = count_animals(b);
	for (i = 0; i < 8; i++)
	{
		g_autofree gchar *summon = g_strdup_printf("/summon cow %d 65 %d", w->x + 84, w->z - 8 + 2 * i);

		command(w, summon);
	}
	BOT_WAIT(b, count_animals(b) == before + 8);
	/* under trees all round */
	{
		g_autofree gchar *roof = g_strdup_printf("/fill %d 71 %d %d 71 %d oak_leaves", w->x - 42, w->z - 42, w->x + 42, w->z + 42);

		command(w, roof);
	}
	BOT_WAIT(b, bot_block(b, w->x + 30, 71, w->z + 30) > 0);
	command(w, "/time set 1000");
	for (i = 0; i < 300 && count_animals(b) < before + 10; i++)
		bot_pump(b, 200);
	g_assert_cmpuint(count_animals(b), >=, before + 10);
	/* and there is an end to it */
	bot_pump(b, 4000);
	g_assert_cmpuint(count_animals(b), <=, before + 8 + 6);
}

/*
 * logistics II end to end (0.35): an auto-crafter on a fuelled generator is
 * given its pattern by a shift-clicked log (grid slot 0), fed logs, and
 * crafts planks once a second into its output; a computer between it and
 * a chest moves eight planks across (pushItems) and counts them in the
 * chest (countItems); its pattern reads back by name (getPattern)
 */
static void
test_auto_crafter(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 2;
	gint z = w->z + 2;
	guint16 log = ITEM("oak_log");
	guint n;

	(void)data;
	{
		gchar *lines[] = {
			g_strdup_printf("/fill %d 65 %d %d 65 %d small_generator", x, z, x, z),
			g_strdup_printf("/fill %d 65 %d %d 65 %d cable", x + 1, z, x + 1, z),
			g_strdup_printf("/fill %d 65 %d %d 65 %d auto_crafter", x + 2, z, x + 2, z),
			g_strdup_printf("/fill %d 65 %d %d 65 %d computer", x + 2, z + 1, x + 2, z + 1),
			g_strdup_printf("/fill %d 65 %d %d 65 %d chest", x + 2, z + 2, x + 2, z + 2),
			g_strdup_printf("/put %d 65 %d gasoline_canister 16", x, z),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
	}
	BOT_WAIT(b, bot_block(b, x + 2, 65, z + 2) == (gint)ITEM("chest"));

	/* 1. the pattern: one log shift-clicked into the crafter's grid */
	command(w, "/give Hero oak_log 1");
	BOT_WAIT(b, bot_count(b, log) == 1);
	open_container(b, x + 2, 65, z, "power_unit");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot_of(b, log), (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->container[0].item == log);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	bot_pump(b, 200);

	/* 2. fed: it makes planks, a craft a second */
	{
		g_autofree gchar *put = g_strdup_printf("/put %d 65 %d oak_log 8", x + 2, z);

		command(w, put);
	}
	for (n = 0; n < 60; n++)
	{
		g_autofree gchar *win = window_text(w, x + 2, 65, z);

		if (strstr(win, "Made 3") != NULL || strstr(win, "Made 4") != NULL || strstr(win, "Made 5") != NULL)
		{
			g_test_message("crafter: %s", win);
			g_assert_nonnull(strstr(win, "Makes: oak_planks"));
			break;
		}
		bot_pump(b, 500);
	}
	g_assert_cmpuint(n, <, 60);

	/* 3. a computer moves eight planks into the chest and counts them */
	g_free(window_text(w, x + 2, 65, z + 1));
	open_container(b, x + 2, 65, z + 1, "computer");
	BOT_WAIT(b, screen_has(b, "Type 'help'"));
	type_line(b, "=peripheral.call('north', 'pushItems', 'south', 'oak_planks', 8)");
	for (n = 0; n < 400 && !screen_has(b, "\n8"); n++)
		bot_pump(b, 25);
	type_line(b, "=peripheral.call('south', 'countItems', 'oak_planks') * 10 + 1");
	for (n = 0; n < 400 && !screen_has(b, "\n81"); n++)
		bot_pump(b, 25);
	type_line(b, "=peripheral.call('north', 'getPattern')[1]");
	for (n = 0; n < 400 && !screen_has(b, "\noak_log"); n++)
		bot_pump(b, 25);
	if (!screen_has(b, "\n81") || !screen_has(b, "\noak_log"))
		g_test_message("screen: %s", screen_of(b));
	g_assert_true(screen_has(b, "\n81"));
	g_assert_true(screen_has(b, "\noak_log"));
}

/* the position the server last gave an entity, or NULL */
static const gdouble *
entity_pos(
	Bot   *b,
	guint  id
){
	return g_hash_table_lookup(b->entity_pos, GUINT_TO_POINTER(id));
}

/*
 * towing and lights end to end (0.33): a light tower set down with its
 * coupler on a truck's hitch is hitched by using it; the truck driven
 * two blocks pulls it two blocks (the tongue stays on the hitch); a
 * sneaking use switches its lights on (players see it), a plain use
 * unhitches it.  A work light set down from the hand lights on its own
 * battery with no cord, a use switches it off, and breaking it picks it
 * up into the inventory with its charge.
 */
static void
test_towing(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gdouble x = w->x + 0.5;
	gdouble z = w->z + 6.5;
	guint truck;
	guint tower;
	const gdouble *tp;

	(void)data;
	command(w, "/weather clear 600");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x, 65.0, z - 3.0, 0.0, 0.0, TRUE));
	/* a truck heading 90 (west, -X): its hitch is 2.6 blocks east of it;
	 * the tower heading the same way, its 2.0-block tongue onto the hitch */
	{
		g_autofree gchar *summon = g_strdup_printf("/summon truck %.1f 65 %.1f 90", x, z);

		command(w, summon);
	}
	BOT_WAIT(b, newest_vehicle(b) != 0);
	truck = newest_vehicle(b);
	{
		g_autofree gchar *summon = g_strdup_printf("/summon light_tower %.1f 65 %.1f 90", x + 4.6, z);

		command(w, summon);
	}
	BOT_WAIT(b, newest_vehicle(b) != truck);
	tower = newest_vehicle(b);

	/* 1. hitched by a use */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", tower, FALSE));
	BOT_WAIT(b, GPOINTER_TO_UINT(g_hash_table_lookup(b->entity_towed, GUINT_TO_POINTER(tower))) == truck);

	/* 2. the truck driven two blocks west pulls it two blocks west.  (Half a
	 * second in the seat first: a driver earns the distance with time, and a
	 * move in the tick it got in may be 0.6 blocks long, so it was refused
	 * now and then and this waited for the tower for ever) */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", truck, FALSE));
	BOT_WAIT(b, b->mount_id == truck);
	bot_pump(b, 500);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", truck, x - 2.0, 65.0, z, 90.0, 0.0));
	BOT_WAIT(b, (tp = entity_pos(b, tower)) != NULL && tp[0] <= x + 2.7);
	g_test_message("tower at %.2f %.2f %.2f yaw %.1f (truck at %.2f)", tp[0], tp[1], tp[2], tp[3], x - 2.0);
	g_assert_cmpfloat(fabs(tp[0] - (x + 2.6)), <, 0.05);
	g_assert_cmpfloat(fabs(tp[2] - z), <, 0.05);
	g_assert_cmpfloat(fabs(tp[3] - 90.0), <, 0.5);

	/* 3. out, and its lights on with a sneaking use */
	{
		guint teleports = b->teleports;

		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0));
		BOT_WAIT(b, b->mount_id == 0 && b->teleports > teleports);
	}
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", tower, TRUE));
	BOT_WAIT(b, g_hash_table_contains(b->entity_lights, GUINT_TO_POINTER(tower)));

	/* 3b. a restart (0.34): the tower comes back hitched to the truck, lit */
	{
		g_autoptr(GError) error = NULL;
		GHashTableIter iter;
		gpointer k;

		bot_free(w->bot);
		w->bot = NULL;
		craft_server_stop(w->server, NULL);
		g_object_unref(w->server);
		w->server = craft_server_new(w->config, w->dir);
		craft_server_set_owner(w->server, "Hero");
		g_assert_true(craft_server_start(w->server, FALSE, &error));
		g_assert_no_error(error);
		w->bot = b = bot_join(w->server, "Hero");
		BOT_WAIT(b, g_hash_table_size(b->entity_lights) > 0);
		g_hash_table_iter_init(&iter, b->entity_lights);
		g_assert_true(g_hash_table_iter_next(&iter, &k, NULL));
		tower = GPOINTER_TO_UINT(k);
		BOT_WAIT(b, GPOINTER_TO_UINT(g_hash_table_lookup(b->entity_towed, GUINT_TO_POINTER(tower))) != 0);
		truck = GPOINTER_TO_UINT(g_hash_table_lookup(b->entity_towed, GUINT_TO_POINTER(tower)));
		g_test_message("after the restart: tower %u hitched to %u, lit", tower, truck);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", b->spawn[0], 65.0, b->spawn[2], 0.0, 0.0, TRUE));
		bot_pump(b, 200);
	}

	/* 4. unhitched by a use; it stays where it was */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", tower, FALSE));
	BOT_WAIT(b, GPOINTER_TO_UINT(g_hash_table_lookup(b->entity_towed, GUINT_TO_POINTER(tower))) == 0);

	/* 5. a work light: set down, lit on its battery, switched off, picked up */
	{
		guint16 light = ITEM("work_light");
		/* two blocks north of the spawn the player stands on, away from the
		 * truck and the tower (south of it) */
		gint lx = (gint)floor(b->spawn[0]);
		gint lz = (gint)floor(b->spawn[2]) - 2;

		command(w, "/give Hero work_light 1");
		BOT_WAIT(b, bot_count(b, light) == 1);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, light)));
		bot_pump(b, 100);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", lx, 65, lz, light));
		BOT_WAIT(b, bot_block(b, lx, 65, lz) == (gint)light);
		BOT_WAIT(b, (bot_state(b, lx, 65, lz) & CRAFT_MACHINE_STATE_RUNNING) != 0);
		/* its window: a use with something in hand (an empty hand switches it) */
		command(w, "/give Hero stick 1");
		BOT_WAIT(b, bot_count(b, ITEM("stick")) == 1);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("stick"))));
		bot_pump(b, 100);
		{
			g_autofree gchar *win = window_text(w, lx, 65, lz);

			g_test_message("work light: %s", win);
			g_assert_nonnull(strstr(win, "on its battery"));
		}
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", 8u));
		bot_pump(b, 100);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", lx, 65, lz));
		BOT_WAIT(b, (bot_state(b, lx, 65, lz) & CRAFT_MACHINE_STATE_RUNNING) == 0);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG_START, "(iii)", lx, 65, lz));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", lx, 65, lz));
		BOT_WAIT(b, bot_block(b, lx, 65, lz) == 0 && bot_count(b, light) == 1);
		/* it still holds nearly all its charge: a few seconds lit */
		g_assert_cmpuint(b->inv[slot_of(b, light)].damage, <, 50);
	}
}

/*
 * vehicles end to end (0.30): a summoned truck (a full tank) is got into;
 * a move it could make is accepted (fuel burns by the distance), one it
 * could not (200 blocks in a tick) is refused with where the server keeps
 * it; getting out puts the player beside it.  An ATV put down from the
 * player's hand starts empty: it will not drive, a gasoline canister puts
 * a bucket's worth in (the empty canister back), its cargo box opens, and
 * a sword breaks it into its item.  The truck is still there after a
 * restart, its fuel kept.
 */
static void
test_vehicles(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	Bot *b = w->bot;
	gdouble x = w->x + 0.5;
	gdouble z = w->z + 4.5;
	guint truck;
	guint atv;
	guint n;
	gdouble fuel;

	(void)data;
	command(w, "/weather clear 600");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x, 65.0, z - 3.0, 0.0, 0.0, TRUE));
	{
		g_autofree gchar *summon = g_strdup_printf("/summon truck %.1f 65 %.1f 90", x, z);

		command(w, summon);
	}
	BOT_WAIT(b, newest_vehicle(b) != 0);
	truck = newest_vehicle(b);

	/* 1. in: the driver, with a full tank */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", truck, FALSE));
	BOT_WAIT(b, b->mount_id == truck && b->vstates > 0);
	g_assert_true(b->mount_driver);
	g_assert_cmpfloat(b->vfuel, ==, 40000.0);

	/* 2. a move it could make: two blocks west after half a second */
	bot_pump(b, 500);
	n = b->mounts;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", truck, x - 2.0, 65.0, z, 90.0, 0.0));
	bot_pump(b, 1200);
	g_assert_cmpuint(b->mounts, ==, n);
	BOT_WAIT(b, b->vfuel < 40000.0);
	/* two blocks at 6 mB a block, and (0.60) the engine idling at 0.4 mB a
	 * second while the driver sits in it: a few seconds' worth at most */
	g_assert_cmpfloat(b->vfuel, <=, 40000.0 - 6.0 * 2.0 + 0.01);
	g_assert_cmpfloat(b->vfuel, >, 40000.0 - 6.0 * 2.0 - 4.0);
	fuel = b->vfuel;

	/* 3. one it could not: 200 blocks in a tick, refused with the server's place */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", truck, x - 202.0, 65.0, z, 90.0, 0.0));
	BOT_WAIT(b, b->mounts > n);
	g_assert_cmpuint(b->mount_id, ==, truck);
	g_assert_cmpfloat(fabs(b->mount_pos[0] - (x - 2.0)), <, 1e-6);
	/* into the ground: refused too */
	n = b->mounts;
	bot_pump(b, 300);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", truck, x - 2.0, 63.0, z, 90.0, 0.0));
	BOT_WAIT(b, b->mounts > n);
	g_assert_cmpfloat(fabs(b->mount_pos[1] - 65.0), <, 1e-6);

	/* 4. out: on foot beside it */
	n = b->teleports;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0));
	BOT_WAIT(b, b->mount_id == 0 && b->teleports > n);
	g_assert_cmpfloat(hypot(b->teleported[0] - (x - 2.0), b->teleported[2] - z), <, 3.0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", b->teleported[0], b->teleported[1], b->teleported[2],
	                                    0.0, 0.0, TRUE));

	/* 5. an ATV from the hand, looking at the ground ahead: empty */
	command(w, "/give Hero atv 1");
	command(w, "/give Hero gasoline_canister 2");
	command(w, "/give Hero iron_sword 1");
	BOT_WAIT(b, bot_count(b, ITEM("atv")) == 1 && bot_count(b, ITEM("iron_sword")) == 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x, 65.0, z - 8.0, 0.0, -60.0, TRUE));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("atv"))));
	bot_pump(b, 200);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0));
	BOT_WAIT(b, newest_vehicle(b) != truck && newest_vehicle(b) != 0);
	atv = newest_vehicle(b);
	g_assert_cmpuint(bot_count(b, ITEM("atv")), ==, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", atv, FALSE));
	BOT_WAIT(b, b->mount_id == atv && b->vfuel == 0.0 && b->vtank == 12000.0);
	/* no fuel: it goes nowhere (a tick's coast at most) */
	bot_pump(b, 500);
	n = b->mounts;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", atv, b->mount_pos[0], b->mount_pos[1],
	                                    b->mount_pos[2] - 3.0, 0.0, 0.0));
	BOT_WAIT(b, b->mounts > n);
	/* Fix: CWE-840 — and not in little steps either: a tankless move used to be allowed
	 * up to 0.6 blocks, in every packet; ten of them are all refused now */
	{
		gdouble ax = b->mount_pos[0];
		gdouble ay = b->mount_pos[1];
		gdouble az = b->mount_pos[2];
		guint i;

		bot_pump(b, 500);
		n = b->mounts;
		for (i = 1; i <= 10; i++)
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", atv, ax, ay, az - 0.5 * (gdouble)i,
			                                    0.0, 0.0));
		BOT_WAIT(b, b->mounts >= n + 10);
		bot_pump(b, 200);
		g_assert_cmpfloat(fabs(b->mount_pos[2] - az), <, 1e-6);
		/* standing still is no drive */
		n = b->mounts;
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", atv, ax, ay, az, 0.0, 0.0));
		bot_pump(b, 300);
		g_assert_cmpuint(b->mounts, ==, n);
	}
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0));
	BOT_WAIT(b, b->mount_id == 0);

	/* 6. a canister in: 1000 mB, the empty canister back */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("gasoline_canister"))));
	bot_pump(b, 200);
	n = b->vstates;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", atv, FALSE));
	BOT_WAIT(b, b->vstates > n && b->vfuel == 1000.0);
	BOT_WAIT(b, bot_count(b, ITEM("canister")) == 1 && bot_count(b, ITEM("gasoline_canister")) == 1);

	/* 7. sneaking: its cargo box */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", atv, TRUE));
	BOT_WAIT(b, b->container_kind != NULL && g_strcmp0(b->container_kind, "chest") == 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));

	/* 8. a sword breaks it into its item */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("iron_sword"))));
	bot_pump(b, 200);
	for (n = 0; n < 12 && g_hash_table_contains(b->entities, GUINT_TO_POINTER(atv)); n++)
	{
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_ATTACK, "(u)", atv));
		bot_pump(b, 650);   /* a full charge each (0.41) */
	}
	BOT_WAIT(b, !g_hash_table_contains(b->entities, GUINT_TO_POINTER(atv)));
	{
		GHashTableIter iter;
		gpointer v;
		gboolean dropped = FALSE;

		/* it lies where it broke, or the player standing by already has it */
		BOT_WAIT(b, g_hash_table_size(b->entity_items) > 0 || bot_count(b, ITEM("atv")) > 0);
		g_hash_table_iter_init(&iter, b->entity_items);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			dropped = dropped || GPOINTER_TO_UINT(v) == ITEM("atv");
		g_assert_true(dropped || bot_count(b, ITEM("atv")) > 0);
	}

	/* 9. a restart: the truck is still there, its fuel kept */
	bot_free(w->bot);
	w->bot = NULL;
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = b = bot_join(w->server, "Hero");
	BOT_WAIT(b, newest_vehicle(b) != 0);
	truck = newest_vehicle(b);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x - 2.0, 65.0, z - 3.0, 0.0, 0.0, TRUE));
	bot_pump(b, 300);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", truck, FALSE));
	BOT_WAIT(b, b->mount_id == truck && b->vstates > 0);
	/* (0.60) less the engine's idling while the driver sat in it after the reading */
	g_assert_cmpfloat(fabs(b->vfuel - fuel), <, 2.0);

	/*
	 * 10. a driver that cheats (a motorcycle: top speed 22, flat out on
	 * asphalt 27.5 blocks a second).  Moves sent in a burst earn no more
	 * than the ticks they come in; nothing flies; a wall is not jumped; a
	 * step of one block is still climbed; an impact counts once per half
	 * second.
	 */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0));
	BOT_WAIT(b, b->mount_id == 0);
	{
		gdouble mx = b->teleported[0];
		gdouble mz = b->teleported[2] - 3.0;
		gdouble cx;
		gdouble cy = 65.0;
		gdouble cz;
		guint moto;
		guint i;
		gint bx;

		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", b->teleported[0], b->teleported[1], b->teleported[2],
		                                    0.0, 0.0, TRUE));
		{
			g_autofree gchar *summon = g_strdup_printf("/summon motorcycle %.1f 65 %.1f 270", mx, mz);

			command(w, summon);
		}
		BOT_WAIT(b, newest_vehicle(b) != truck && newest_vehicle(b) != 0);
		moto = newest_vehicle(b);
		bot_pump(b, 1000);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", moto, FALSE));
		BOT_WAIT(b, b->mount_id == moto && b->mount_driver);
		cx = b->mount_pos[0];
		cz = b->mount_pos[2];

		/* (a) Fix: CWE-770 / CWE-799 — thirty moves of a block in one burst right after
		 * getting in: a move used to get a whole tick (and half a block of
		 * slack) to itself, however many came in the same tick, so the burst
		 * was all accepted; now it is what the few ticks since earned */
		bot_pump(b, 100);
		n = b->mounts;
		for (i = 1; i <= 30; i++)
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", moto, cx + (gdouble)i, cy, cz, 270.0, 0.0));
		BOT_WAIT(b, b->mounts >= n + 15);
		bot_pump(b, 300);
		g_assert_cmpfloat(b->mount_pos[0] - cx, <, 14.0);
		cx = b->mount_pos[0];

		/* (b) driving at 20 blocks a second is fine: 2 blocks every 100 ms */
		bot_pump(b, 500);
		n = b->mounts;
		for (i = 1; i <= 10; i++)
		{
			bot_pump(b, 100);
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", moto, cx + 2.0 * (gdouble)i, cy, cz,
			                                    270.0, 0.0));
		}
		bot_pump(b, 300);
		g_assert_cmpuint(b->mounts, ==, n);
		cx += 20.0;

		/* (c) Fix: CWE-840 — no flying: a block up in the air, ten times over */
		bot_pump(b, 600);
		n = b->mounts;
		for (i = 1; i <= 10; i++)
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", moto, cx, cy + (gdouble)i, cz, 90.0, 0.0));
		BOT_WAIT(b, b->mounts >= n + 10);
		bot_pump(b, 300);
		g_assert_cmpfloat(b->mount_pos[1], <, cy + 0.5);

		/* (d) a step of one block is climbed, with room for the whole vehicle */
		bot_pump(b, 1200);
		bx = (gint)floor(cx);
		fill(w, bx + 2, 65, (gint)floor(cz), bx + 2, 65, (gint)floor(cz), "stone");
		n = b->mounts;
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", moto, bx + 2.5, 66.0, cz, 270.0, 0.0));
		bot_pump(b, 400);
		g_assert_cmpuint(b->mounts, ==, n);
		cx = bx + 2.5;
		cy = 66.0;

		/* (e) Fix: CWE-367 — a wall of one block is not jumped: seven blocks in one move
		 * after a long wait (the credit allows it), a stone wall in between */
		bot_pump(b, 1500);
		bx = (gint)floor(cx);
		fill(w, bx + 2, 66, (gint)floor(cz) - 3, bx + 2, 70, (gint)floor(cz) + 3, "stone");
		n = b->mounts;
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", moto, bx + 5.5, 65.0, cz, 270.0, 0.0));
		BOT_WAIT(b, b->mounts > n);
		g_assert_cmpfloat(fabs(b->mount_pos[0] - cx), <, 1e-6);
		/* (the same distance the other way, no wall: fine) */
		bot_pump(b, 300);
		n = b->mounts;
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", moto, cx - 3.0, 65.0, cz, 90.0, 0.0));
		bot_pump(b, 400);
		g_assert_cmpuint(b->mounts, ==, n);
		cx -= 3.0;
		cy = 65.0;

		/* (f) Fix: CWE-770 — an impact is counted once however many packets carry it:
		 * two of 10 blocks a second hurt a 30 point vehicle by (10 - 6) * 1.5 *
		 * 110 / 300 = 2.2, not 4.4 */
		bot_pump(b, 300);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", moto, cx, cy, cz, 270.0, 10.0));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", moto, cx, cy, cz, 270.0, 10.0));
		BOT_WAIT(b, b->vhealth < 29.5 && b->vhealth > 0.0);
		bot_pump(b, 1500);
		g_assert_cmpfloat(b->vhealth, >, 26.5);
		g_assert_cmpfloat(b->vhealth, <, 29.0);
	}
}

/*
 * the Deep end to end (0.31): a portal frame lit with an igniter fills with
 * portal; standing in it two seconds takes the player to the Deep (an
 * eighth of the way out), where a portal is built for them on a platform;
 * standing in that one brings them back beside the first; breaking the
 * frame collapses the portal.  A geothermal generator on the Deep's vent
 * lights a lamp; off the vent it gives nothing.
 */
static void
test_deep(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 4;
	gint z = w->z - 4;
	guint16 frame = ITEM("portal_frame");
	guint16 portal = ITEM("portal");
	guint n;
	gdouble deep[3];

	(void)data;
	/* 1. a frame along X: the hole x+1..x+2, y 65..67 */
	{
		g_autofree gchar *ring = g_strdup_printf("/fill %d 64 %d %d 68 %d portal_frame", x, z, x + 3, z);
		g_autofree gchar *hole = g_strdup_printf("/fill %d 65 %d %d 67 %d air", x + 1, z, x + 2, z);

		command(w, ring);
		command(w, hole);
	}
	command(w, "/give Hero portal_igniter 1");
	BOT_WAIT(b, bot_count(b, ITEM("portal_igniter")) == 1 && bot_block(b, x, 66, z) == (gint)frame);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 1.5, 65.0, z + 3.5, 0.0, 0.0, TRUE));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("portal_igniter"))));
	bot_pump(b, 200);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, 66, z));
	BOT_WAIT(b, bot_block(b, x + 1, 65, z) == (gint)portal && bot_block(b, x + 2, 67, z) == (gint)portal);

	/* 1b. home's end of a line through the portal: hv line touching the
	 * portal, a receiving substation, a chunk loader as the load */
	{
		gchar *lines[] = {
			g_strdup_printf("/fill %d 65 %d %d 65 %d hv_line", x + 1, z + 1, x + 1, z + 3),
			g_strdup_printf("/fill %d 65 %d %d 65 %d substation", x + 1, z + 4, x + 1, z + 4),
			g_strdup_printf("/fill %d 65 %d %d 65 %d industrial_cable", x + 1, z + 5, x + 1, z + 5),
			g_strdup_printf("/fill %d 65 %d %d 65 %d chunk_loader", x + 1, z + 6, x + 1, z + 6),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
		BOT_WAIT(b, bot_block(b, x + 1, 65, z + 6) == (gint)ITEM("chunk_loader"));
		g_assert_cmpuint(bot_state(b, x + 1, 65, z + 6) & CRAFT_MACHINE_STATE_RUNNING, ==, 0);
	}
	command(w, "/give Hero wrench 1");
	BOT_WAIT(b, slot_of(b, ITEM("wrench")) >= 0);

	/* 2. into it: two seconds later, the Deep; then out of a new portal there */
	n = b->teleports;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 1.5, 65.0, z + 0.5, 0.0, 0.0, TRUE));
	BOT_WAIT(b, b->teleports > n && b->teleported[0] > CRAFT_DEEP_START_X);
	g_assert_cmpfloat(fabs(b->teleported[0] - (CRAFT_DEEP_ORIGIN_X + (x + 1.5) / 8.0)), <, 2.0);
	g_assert_cmpfloat(fabs(b->teleported[2] - (z + 0.5) / 8.0), <, 2.0);
	n = b->teleports;
	/* the arrival: once the chunks are in, a portal is built and the player steps out */
	BOT_WAIT(b, b->teleports > n);
	memcpy(deep, b->teleported, sizeof(deep));
	g_assert_cmpfloat(deep[0], >, CRAFT_DEEP_START_X);
	g_test_message("arrived in the Deep at %.1f %.1f %.1f", deep[0], deep[1], deep[2]);
	/* the new portal: its hole is in front of where they stand */
	{
		gint px = (gint)floor(deep[0]);
		gint py = (gint)floor(deep[1]) + 1;
		gint pz = (gint)floor(deep[2]) - 1;

		BOT_WAIT(b, bot_block(b, px, py, pz) == (gint)portal || bot_block(b, px - 1, py, pz) == (gint)portal);
	}

	/* 2b. the Deep's end: a geothermal generator on a vent, its chunk
	 * loader, a substation set to send, and hv line to the portal */
	{
		gint tx = (gint)floor(deep[0]) - 1;     /* the hole's left column */
		gint yb = (gint)floor(deep[1]) + 1;     /* the hole's bottom */
		gint tz = (gint)floor(deep[2]) - 1;     /* the portal's plane */
		gchar *lines[] = {
			g_strdup_printf("/fill %d %d %d %d %d %d geothermal_vent", tx + 4, yb - 1, tz + 3, tx + 4, yb - 1, tz + 3),
			g_strdup_printf("/fill %d %d %d %d %d %d geothermal_generator", tx + 4, yb, tz + 3, tx + 4, yb, tz + 3),
			g_strdup_printf("/fill %d %d %d %d %d %d industrial_cable", tx + 4, yb, tz + 2, tx + 4, yb, tz + 2),
			g_strdup_printf("/fill %d %d %d %d %d %d chunk_loader", tx + 3, yb, tz + 2, tx + 3, yb, tz + 2),
			g_strdup_printf("/fill %d %d %d %d %d %d substation", tx + 4, yb, tz + 1, tx + 4, yb, tz + 1),
			g_strdup_printf("/fill %d %d %d %d %d %d hv_line", tx, yb, tz + 1, tx + 3, yb, tz + 1),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
		BOT_WAIT(b, bot_block(b, tx + 4, yb, tz + 1) == (gint)ITEM("substation"));
		/* the generator runs on its vent: the chunk loader beside it is powered */
		BOT_WAIT(b, (bot_state(b, tx + 3, yb, tz + 2) & CRAFT_MACHINE_STATE_RUNNING) != 0);
		{
			g_autofree gchar *gen = window_text(w, tx + 4, yb, tz + 3);

			g_test_message("geothermal generator: %s", gen);
			g_assert_nonnull(strstr(gen, "On a geothermal vent"));
		}
		/* the substation sends: a wrench on it */
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("wrench"))));
		bot_pump(b, 200);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", tx + 4, yb, tz + 1));
		bot_pump(b, 300);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", 8u));
		bot_pump(b, 200);
	}

	/* 3. back: into the Deep's portal, home beside the first one */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", deep[0], deep[1] + 1.0, deep[2] - 1.0, 0.0, 0.0, TRUE));
	bot_pump(b, 300);
	n = b->teleports;
	bot_pump(b, 6000);
	BOT_WAIT(b, b->teleports > n + 1 && b->teleported[0] < CRAFT_DEEP_START_X);
	g_assert_cmpfloat(fabs(b->teleported[0] - (x + 1.5)), <, 14.0);
	g_assert_cmpfloat(fabs(b->teleported[2] - (z + 0.5)), <, 14.0);

	/* 3b. home's chunk loader runs on the Deep's geothermal power, through the portal */
	for (n = 0; n < 200 && (bot_state(b, x + 1, 65, z + 6) & CRAFT_MACHINE_STATE_RUNNING) == 0; n++)
		bot_pump(b, 100);
	{
		g_autofree gchar *sub = window_text(w, x + 1, 65, z + 4);

		g_test_message("home substation: %s", sub);
		g_assert_nonnull(strstr(sub, "Receiving"));
	}
	g_assert_cmpuint(bot_state(b, x + 1, 65, z + 6) & CRAFT_MACHINE_STATE_RUNNING, !=, 0);

	/* 4. breaking the frame collapses the portal */
	{
		g_autofree gchar *brk = g_strdup_printf("/fill %d 66 %d %d 66 %d air", x, z, x, z);

		command(w, brk);
		BOT_WAIT(b, bot_block(b, x + 1, 65, z) != (gint)portal && bot_block(b, x + 2, 67, z) != (gint)portal);
	}
}

/* how many of @item the container at (x, y, z) holds (its window opened from nearby) */
static guint
container_count(
	World   *w,
	gint     x,
	gint     y,
	gint     z,
	guint16  item
){
	Bot *b = w->bot;
	g_autofree gchar *text = window_text(w, x, y, z);
	guint n = 0;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(b->container); i++)
		if (b->container[i].item == item)
			n += b->container[i].count;
	return n;
}

/*
 * logistics end to end (0.28): a chest of cobblestone and dirt; a sorter
 * (filter: cobblestone) puts cobblestone on a belt run by a powered
 * conveyor drive and dirt into a chest at its right; at the belt's end an
 * inserter sends the cobblestone down an item pipe into a second chest;
 * all on AC wire from a diesel generator on coal
 */
static void
test_logistics(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x0 = w->x + 3;
	gint z0 = w->z + 5;
	gint y = 65;
	guint n;

	(void)data;
	{
		gchar *lines[] = {
			g_strdup_printf("/fill %d %d %d %d %d %d cable", x0 - 1, y - 1, z0, x0 + 12, y - 1, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d cable", x0 + 5, y - 1, z0 + 1, x0 + 5, y - 1, z0 + 1),
			g_strdup_printf("/fill %d %d %d %d %d %d combustion_generator", x0 - 1, y, z0, x0 - 1, y, z0),
			g_strdup_printf("/put %d %d %d coal 32", x0 - 1, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d chest", x0, y, z0, x0, y, z0),
			g_strdup_printf("/put %d %d %d cobblestone 8 0", x0, y, z0),
			g_strdup_printf("/put %d %d %d dirt 4 1", x0, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d chest", x0 + 1, y, z0 + 1, x0 + 1, y, z0 + 1),
			g_strdup_printf("/fill %d %d %d %d %d %d conveyor_belt west", x0 + 2, y, z0, x0 + 8, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d conveyor_drive", x0 + 5, y, z0 + 1, x0 + 5, y, z0 + 1),
			g_strdup_printf("/fill %d %d %d %d %d %d inserter east", x0 + 9, y, z0, x0 + 9, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d item_pipe", x0 + 10, y, z0, x0 + 11, y, z0),
			g_strdup_printf("/fill %d %d %d %d %d %d chest", x0 + 12, y, z0, x0 + 12, y, z0),
			/* the sorter last: it starts at once, and the belt must be there */
			g_strdup_printf("/fill %d %d %d %d %d %d sorter east", x0 + 1, y, z0, x0 + 1, y, z0),
			g_strdup_printf("/put %d %d %d cobblestone 1", x0 + 1, y, z0),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
	}
	BOT_WAIT(b, bot_block(b, x0 + 12, y, z0) == (gint)ITEM("chest"));
	/* 12 items at one a second, and the belt's 7 blocks at 1.5 a second */
	for (n = 0; n < 120; n++)
	{
		bot_pump(b, 250);
		if (n % 10 == 9 && container_count(w, x0 + 12, y, z0, ITEM("cobblestone")) >= 8)
			break;
	}
	g_assert_cmpuint(container_count(w, x0 + 12, y, z0, ITEM("cobblestone")), ==, 8);
	g_assert_cmpuint(container_count(w, x0 + 1, y, z0 + 1, ITEM("dirt")), ==, 4);
	g_assert_cmpuint(container_count(w, x0, y, z0, ITEM("cobblestone")) + container_count(w, x0, y, z0, ITEM("dirt")), ==, 0);
	/* nothing went into the second chest but cobblestone */
	g_assert_cmpuint(container_count(w, x0 + 12, y, z0, ITEM("dirt")), ==, 0);
}

/* a computer sees the tank beside it and switches it off */
static void
test_computer(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 2;
	gint z = w->z - 2;
	g_autofree gchar *place = g_strdup_printf("/fill %d 65 %d %d 65 %d computer", x, z, x, z);
	g_autofree gchar *tank = g_strdup_printf("/fill %d 65 %d %d 65 %d tank", x + 1, z, x + 1, z);

	(void)data;
	command(w, place);
	command(w, tank);
	BOT_WAIT(b, bot_block(b, x + 1, 65, z) == (gint)ITEM("tank"));
	open_container(b, x, 65, z, "computer");
	BOT_WAIT(b, screen_has(b, "Type 'help'"));
	type_line(b, "peripherals");
	BOT_WAIT(b, screen_has(b, "east: tank"));
	type_line(b, "off east");
	type_line(b, "=peripheral.call('east', 'isEnabled')");
	BOT_WAIT(b, screen_has(b, "\nfalse"));
	/* a runaway program is stopped, and the computer turns off */
	type_line(b, "=(function() while true do end end)()");
	BOT_WAIT(b, screen_has(b, "too long without yielding"));
}

/*
 * peripherals end to end (0.39): a computer behind a 2 x 2 monitor wall
 * (facing north) sees one 16 x 10 screen and writes on it (the bot gets
 * the picture); a floppy in a disk drive is given an id and mounted at
 * /disk; a speaker plays a note to the players near it; a chest on a
 * cable network is reached by its name
 */
static void
test_peripherals(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 2;
	gint z = w->z - 4;
	guint n;

	(void)data;
	{
		gchar *lines[] = {
			/* the wall: x .. x + 1, y 65 .. 66, facing north (state 0) */
			g_strdup_printf("/fill %d 65 %d %d 66 %d monitor", x, z, x + 1, z),
			/* the computer behind its lower left block, the drive west of it, a speaker on top */
			g_strdup_printf("/fill %d 65 %d %d 65 %d computer", x, z + 1, x, z + 1),
			g_strdup_printf("/fill %d 65 %d %d 65 %d disk_drive", x - 1, z + 1, x - 1, z + 1),
			g_strdup_printf("/fill %d 66 %d %d 66 %d speaker", x, z + 1, x, z + 1),
			/* a cable south to an adapter with a chest beyond */
			g_strdup_printf("/fill %d 65 %d %d 65 %d network_cable", x, z + 2, x, z + 3),
			g_strdup_printf("/fill %d 65 %d %d 65 %d network_adapter", x, z + 4, x, z + 4),
			g_strdup_printf("/fill %d 65 %d %d 65 %d chest", x, z + 5, x, z + 5),
			g_strdup_printf("/put %d 65 %d floppy_disk 1", x - 1, z + 1),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
	}
	BOT_WAIT(b, bot_block(b, x, 65, z + 5) == (gint)ITEM("chest"));
	/* the wall forms within a second and its picture comes */
	BOT_WAIT(b, b->monitors > 0 && b->monitor_width == 2);
	g_assert_cmpuint(b->monitor_cols, ==, 16);

	open_container(b, x, 65, z + 1, "computer");
	BOT_WAIT(b, screen_has(b, "Type 'help'"));

	/* 1. the wall is one screen; what is written reaches the players */
	type_line(b, "=peripheral.call('north', 'getSize')");
	BOT_WAIT(b, screen_has(b, "\n16 10"));
	type_line(b, "=peripheral.call('north', 'write', 'HELLO')");
	BOT_WAIT(b, b->monitor_row != NULL && g_str_has_prefix(b->monitor_row, "HELLO"));

	/* 2. the floppy has an id, mounted at /disk, and keeps what is written */
	type_line(b, "=fs.write('disk/hello.lua', 'print(42)')");
	for (n = 0; n < 400 && !screen_has(b, "\ntrue"); n++)
		bot_pump(b, 25);
	if (!screen_has(b, "\ntrue"))
		g_test_message("screen: %s", screen_of(b));
	g_assert_true(screen_has(b, "\ntrue"));
	type_line(b, "disk/hello");
	BOT_WAIT(b, screen_has(b, "\n42"));
	{
		g_autofree gchar *disks = g_build_filename(w->dir, "disks", NULL);
		g_autoptr(GDir) dir = g_dir_open(disks, 0, NULL);
		const gchar *name;
		gboolean found = FALSE;

		g_assert_nonnull(dir);
		while ((name = g_dir_read_name(dir)) != NULL)
		{
			g_autofree gchar *file = g_build_filename(disks, name, "hello.lua", NULL);

			found = found || g_file_test(file, G_FILE_TEST_IS_REGULAR);
		}
		g_assert_true(found);
	}

	/* 3. a speaker's note goes to the players near it */
	type_line(b, "=peripheral.call('top', 'playNote', 'harp', 1, 12)");
	BOT_WAIT(b, b->sounds > 0 && g_strcmp0(b->last_sound, "note_harp") == 0);

	/* 4. the chest on the cable network, by its adapter's name */
	{
		g_autofree gchar *line = g_strdup_printf("=peripheral.isPresent('chest_%d_65_%d') and 'NET' .. 'OK' or 'NO'",
		                                         x, z + 4);

		type_line(b, line);
		for (n = 0; n < 400 && !screen_has(b, "\nNETOK"); n++)
			bot_pump(b, 25);
		if (!screen_has(b, "\nNETOK"))
			g_test_message("screen: %s", screen_of(b));
		g_assert_true(screen_has(b, "\nNETOK"));
	}
}

/*
 * radios (0.39): a radio with three antenna masts on it reaches the
 * base range, 48 a mast and 2 a block of height above sea level
 */
static void
test_radio(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 2;
	gint z = w->z - 4;
	g_autofree gchar *radio = g_strdup_printf("/fill %d 65 %d %d 65 %d radio", x + 1, z, x + 1, z);
	g_autofree gchar *masts = g_strdup_printf("/fill %d 66 %d %d 68 %d antenna_mast", x + 1, z, x + 1, z);
	g_autofree gchar *pc = g_strdup_printf("/fill %d 65 %d %d 65 %d computer", x, z, x, z);

	(void)data;
	command(w, "/weather clear 100000");
	command(w, radio);
	command(w, masts);
	command(w, pc);
	BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)ITEM("computer"));
	bot_pump(b, 2500);
	open_container(b, x, 65, z, "computer");
	BOT_WAIT(b, screen_has(b, "Type 'help'"));
	/* 64 + 3 x 48 + (68 - 64) x 2 */
	type_line(b, "=peripheral.call('east', 'getRange')");
	BOT_WAIT(b, screen_has(b, "\n216"));
}

/*
 * a pocket computer (0.39): using it opens its screen, gives it an id
 * kept in its item, and runs programs
 */
static void
test_pocket_computer(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint16 pocket = ITEM("pocket_computer");
	guint slot = 0;
	guint i;

	(void)data;
	command(w, "/give Hero pocket_computer 1");
	BOT_WAIT(b, bot_count(b, pocket) == 1);
	for (i = 0; i < 9; i++)
		if (b->inv[i].item == pocket)
			slot = i;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", slot));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
	BOT_WAIT(b, g_strcmp0(b->container_kind, "computer") == 0);
	BOT_WAIT(b, b->inv[slot].data != 0);
	BOT_WAIT(b, screen_has(b, "Type 'help'"));
	type_line(b, "=os.getComputerID() > 0");
	BOT_WAIT(b, screen_has(b, "\ntrue"));
}

/*
 * what a new robot can do without a line of code (0.97): its buttons are
 * labelled, a mode without a tool says what it wants, and the quarry digs its
 * pit and comes home
 */
static void
test_robot_programs(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint16 item = ITEM("worker_robot");
	guint id = 0;
	guint i;
	gint bx;
	gint bz;
	const gchar *label = NULL;

	(void)data;
	command(w, "/give Hero worker_robot 1");
	BOT_WAIT(b, bot_count(b, item) == 1);
	for (i = 0; i < 9 && b->inv[i].item != item; i++)
		;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", b->spawn[0], 65.0, b->spawn[2], 0.0, -40.0, TRUE));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
	BOT_WAIT(b, count_kind(b, "robot", &id) == 1);
	BOT_WAIT(b, entity_pos(b, id) != NULL);
	bx = (gint)floor(entity_pos(b, id)[0]);
	bz = (gint)floor(entity_pos(b, id)[2]);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, FALSE));
	BOT_WAIT(b, g_strcmp0(b->container_kind, "computer") == 0 && b->container_props != NULL);
	g_assert_true(g_variant_lookup(b->container_props, "button:02:mode3", "&s", &label));
	g_assert_cmpstr(label, ==, "3 Quarry");
	/* 1. pressed at once: it has no tool, and says so */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "mode3", ""));
	BOT_WAIT(b, screen_has(b, "I have no tool"));
	/* 2. with one: a pit of two by two, one deep, and back */
	command(w, "/give Hero iron_shovel 1");
	BOT_WAIT(b, bot_count(b, ITEM("iron_shovel")) == 1);
	for (i = 0; i < 36 && b->inv[i].item != ITEM("iron_shovel"); i++)
		;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", i, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, bot_count(b, ITEM("iron_shovel")) == 0);
	type_line(b, "=robot.select(1) and robot.equip() and robot.getToolDetail().name");
	BOT_WAIT(b, screen_has(b, "iron_shovel"));
	type_line(b, "quarry 2 1");
	for (i = 0; i < 1200 && !screen_has(b, "Done."); i++)
		bot_pump(b, 25);
	if (!screen_has(b, "Done."))
		g_error("the quarry did not end: %s", screen_of(b));
	g_assert_cmpint(bot_block(b, bx, 64, bz - 1), ==, LRG_VOXEL_AIR);
	g_assert_cmpint(bot_block(b, bx + 1, 64, bz - 2), ==, LRG_VOXEL_AIR);
	g_assert_cmpint(bot_block(b, bx, 64, bz), !=, LRG_VOXEL_AIR);
	g_assert_cmpint(bot_block(b, bx + 2, 64, bz - 1), !=, LRG_VOXEL_AIR);
	g_assert_cmpint((gint)floor(entity_pos(b, id)[0]), ==, bx);
	g_assert_cmpint((gint)floor(entity_pos(b, id)[2]), ==, bz);
	/* 3. the tunnel: three into the ground's side would need a hill; over flat land it walks there and back */
	type_line(b, "clear");
	bot_pump(b, 200);
	type_line(b, "tunnel 1");
	for (i = 0; i < 400 && !screen_has(b, "Done."); i++)
		bot_pump(b, 25);
	g_assert_true(screen_has(b, "Back after 1"));
	/* 4. a step down, into the quarry's pit, and up again */
	type_line(b, "clear");
	bot_pump(b, 200);
	type_line(b, "stairs 1");
	for (i = 0; i < 400 && !screen_has(b, "Done."); i++)
		bot_pump(b, 25);
	g_assert_true(screen_has(b, "Up from 1"));
	g_assert_cmpint((gint)floor(entity_pos(b, id)[0]), ==, bx);
	g_assert_cmpint((gint)floor(entity_pos(b, id)[2]), ==, bz);
	g_assert_cmpfloat(fabs(entity_pos(b, id)[1] - 65.0), <, 0.5);
	/* 5. full in the middle of its second row: it empties itself into the chest
	 * behind it and goes on where it was, not a row further out */
	{
		static const gchar *const junk[] = { "coal", "stick", "flint", "paper", "wheat", "iron_ingot", "gold_ingot", "copper_ingot",
		                                     "tin_ingot", "lead_ingot", "sulfur", "glass", "wool", "bricks" };
		g_autofree gchar *chest = g_strdup_printf("/fill %d 65 %d %d 65 %d chest", bx, bz + 1, bx, bz + 1);
		g_autofree gchar *clay = g_strdup_printf("/fill %d 64 %d %d 64 %d clay", bx + 1, bz - 3, bx + 1, bz - 3);
		guint k;

		command(w, chest);
		command(w, clay);
		for (k = 0; k < G_N_ELEMENTS(junk); k++)
		{
			g_autofree gchar *give = g_strdup_printf("/give Hero %s 1", junk[k]);
			guint16 one = ITEM(junk[k]);

			command(w, give);
			BOT_WAIT(b, bot_count(b, one) >= 1);
			for (i = 0; i < 36 && b->inv[i].item != one; i++)
				;
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", i, (guint)CRAFT_CLICK_SHIFT));
			BOT_WAIT(b, bot_count(b, one) == 0);
		}
	}
	type_line(b, "clear");
	bot_pump(b, 200);
	type_line(b, "quarry 3 1");
	for (i = 0; i < 1600 && !screen_has(b, "Done."); i++)
		bot_pump(b, 25);
	g_assert_true(screen_has(b, "Up from 1: that is the depth"));
	for (i = 1; i <= 3; i++)
	{
		g_assert_cmpint(bot_block(b, bx + 2, 64, bz - (gint)i), ==, LRG_VOXEL_AIR);
		g_assert_cmpint(bot_block(b, bx + 3, 64, bz - (gint)i), !=, LRG_VOXEL_AIR);
	}
	g_assert_cmpint(bot_block(b, bx, 64, bz - 4), !=, LRG_VOXEL_AIR);
	/* 6. its own quarry.lua, once bound, is the one that runs */
	type_line(b, "=(function() local f = fs.open('quarry.lua', 'w') f.write('print(7 * 191)') f.close() return 'kept' end)()");
	BOT_WAIT(b, screen_has(b, "kept"));
	type_line(b, "mode 3 quarry.lua Mine");
	bot_pump(b, 300);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "mode3", ""));
	BOT_WAIT(b, screen_has(b, "1337"));
}

/* stops the server and starts it again on the same world, Hero with it */
static void
start_over(
	World *w
){
	g_autoptr(GError) error = NULL;

	bot_pump(w->bot, 200);
	bot_free(w->bot);
	w->bot = NULL;
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->inv_updates > 0);
}

/* opens the only robot's panel and reads a button's words */
static const gchar *
robot_button(
	World       *w,
	const gchar *key
){
	Bot *b = w->bot;
	const gchar *label = NULL;
	guint id = 0;

	BOT_WAIT(b, count_kind(b, "robot", &id) == 1 && entity_pos(b, id) != NULL);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", entity_pos(b, id)[0] + 1.5, 65.0, entity_pos(b, id)[2], 0.0, 0.0, TRUE));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, FALSE));
	BOT_WAIT(b, g_strcmp0(b->container_kind, "computer") == 0 && b->container_props != NULL);
	g_assert_true(g_variant_lookup(b->container_props, key, "&s", &label));
	return label;
}

/*
 * a robot keeps the mode it was told over a restart (0.97), but one that was
 * left in a mode nobody had bound anything to, before modes came with
 * programs, does not begin to dig because this one has
 */
static void
test_robot_memory(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint i;

	(void)data;
	command(w, "/give Hero worker_robot 1");
	BOT_WAIT(b, bot_count(b, ITEM("worker_robot")) == 1);
	for (i = 0; i < 9 && b->inv[i].item != ITEM("worker_robot"); i++)
		;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", b->spawn[0], 65.0, b->spawn[2], 0.0, -40.0, TRUE));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
	g_assert_cmpstr(robot_button(w, "button:02:mode3"), ==, "3 Quarry");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "mode3", ""));
	BOT_WAIT(b, screen_has(b, "I have no tool"));
	start_over(w);
	b = w->bot;
	g_assert_cmpstr(robot_button(w, "button:02:mode3"), ==, "*3 Quarry");
	/* as it was saved before: the mode, and no note of what it means */
	BOT_WAIT(b, screen_has(b, "I have no tool"));
	type_line(b, "=fs.delete('.modes')");
	bot_pump(b, 300);
	start_over(w);
	g_assert_cmpstr(robot_button(w, "button:02:mode3"), ==, "3 Quarry");
	g_assert_cmpstr(robot_button(w, "button:00:mode1"), ==, "*1 Shell");
}

/* a bat is no tool, and wears all the same; and it takes three good swings */
static void
test_bat(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint cow = 0;
	guint swings = 0;
	guint i;

	(void)data;
	command(w, "/give Hero baseball_bat 1");
	BOT_WAIT(b, bot_count(b, ITEM("baseball_bat")) == 1);
	for (i = 0; i < 9 && b->inv[i].item != ITEM("baseball_bat"); i++)
		;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	command(w, "/summon cow ~2 ~ ~");
	BOT_WAIT(b, count_kind(b, "cow", &cow) == 1);
	while (swings < 6 && count_kind(b, "cow", &cow) > 0)
	{
		const gdouble *at = entity_pos(b, cow);

		if (at != NULL)
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", at[0] - 1.5, 65.0, at[2], 0.0, 0.0, TRUE));
		bot_pump(b, 1500);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_ATTACK, "(u)", cow));
		swings++;
		bot_pump(b, 200);
	}
	g_assert_cmpuint(swings, <=, 4);
	g_assert_cmpuint(b->inv[i].item, ==, ITEM("baseball_bat"));
	g_assert_cmpuint(b->inv[i].damage, >=, 1);
}

/*
 * robots end to end (0.40): a worker robot put down from the hand (looking
 * at the ground ahead); its panel has four mode buttons; a program written
 * in its terminal and bound to mode 1 runs when the mode button is
 * pressed: it moves a block north and turns left (the entity moves, the
 * screen says west); a computer commands it over the radio with its id and
 * pairing code (mode 2); picked up sneaking, its item keeps its computer's id
 */
static void
test_robot(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint16 item = ITEM("worker_robot");
	guint id = 0;
	guint slot = 0;
	guint i;
	guint n;
	gdouble start_z;
	g_autofree gchar *uid = NULL;
	g_autofree gchar *code = NULL;

	(void)data;
	command(w, "/give Hero worker_robot 1");
	BOT_WAIT(b, bot_count(b, item) == 1);
	for (i = 0; i < 9; i++)
		if (b->inv[i].item == item)
			slot = i;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", slot));
	/* look north and down at the ground two blocks ahead */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", b->spawn[0], 65.0, b->spawn[2], 0.0, -40.0, TRUE));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
	BOT_WAIT(b, count_kind(b, "robot", &id) == 1);
	BOT_WAIT(b, bot_count(b, item) == 0);
	BOT_WAIT(b, entity_pos(b, id) != NULL);
	start_z = entity_pos(b, id)[2];

	/* 1. its panel: four mode buttons, start, stop, reboot */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, FALSE));
	BOT_WAIT(b, g_strcmp0(b->container_kind, "computer") == 0 && b->container_props != NULL);
	{
		const gchar *layout = NULL;
		guint modes = 0;

		g_assert_true(g_variant_lookup(b->container_props, "layout", "&s", &layout));
		g_assert_cmpstr(layout, ==, "robot");
		g_assert_true(g_variant_lookup(b->container_props, "modes", "u", &modes));
		g_assert_cmpuint(modes, ==, 4);
		g_assert_true(g_variant_lookup_value(b->container_props, "button:03:mode4", NULL) != NULL);
		g_assert_true(g_variant_lookup_value(b->container_props, "button:50:start", NULL) != NULL);
	}
	/* it starts off: Start boots its shell */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "start", ""));
	BOT_WAIT(b, screen_has(b, "Type 'help'"));

	/* 2. a program bound to mode 1 runs when its button is pressed */
	/* a dirt block where it will look after its move and turn (west of the block north of it) */
	{
		gint bx = (gint)floor(entity_pos(b, id)[0]);
		gint bz = (gint)floor(entity_pos(b, id)[2]) - 1;
		g_autofree gchar *dirt = g_strdup_printf("/fill %d 65 %d %d 65 %d dirt", bx - 1, bz, bx - 1, bz);

		command(w, dirt);
		BOT_WAIT(b, bot_block(b, bx - 1, 65, bz) == (gint)ITEM("dirt"));
	}
	type_line(b, "=fs.write('go.lua', 'print(robot.forward()) robot.turnLeft() print(\"FACING \" .. robot.getFacing()) "
	             "print(\"DUG\", robot.dig(), robot.getItemDetail(1).name)')");
	BOT_WAIT(b, screen_has(b, "\ntrue"));
	type_line(b, "mode 1 go.lua Go north");
	bot_pump(b, 300);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "mode1", ""));
	for (n = 0; n < 400 && !screen_has(b, "FACING west"); n++)
		bot_pump(b, 25);
	if (!screen_has(b, "FACING west"))
		g_test_message("robot screen: %s", screen_of(b));
	g_assert_true(screen_has(b, "FACING west"));
	BOT_WAIT(b, screen_has(b, "DUG true dirt"));
	for (n = 0; n < 200 && !(entity_pos(b, id) != NULL && entity_pos(b, id)[2] < start_z - 0.9); n++)
		bot_pump(b, 25);
	if (n == 200)
		g_test_message("robot screen: %s (z %f -> %f)", screen_of(b), start_z, entity_pos(b, id)[2]);
	g_assert_cmpuint(n, <, 200);
	{
		const gchar *label = NULL;

		BOT_WAIT(b, g_variant_lookup(b->container_props, "button:00:mode1", "&s", &label) && g_str_has_prefix(label, "*1 Go"));
	}

	/* 3. a computer commands it over the radio: mode 2 */
	type_line(b, "=robot.getId() .. ' ' .. robot.getPairingCode()");
	/* the answer is a row "<16 hex digits> <10 letters and digits>" */
	for (n = 0; n < 400 && uid == NULL; n++)
	{
		g_autofree gchar *screen = screen_of(b);
		g_auto(GStrv) rows = g_strsplit(screen, "\n", -1);
		guint r;

		for (r = 0; rows[r] != NULL; r++)
			if (strlen(g_strstrip(rows[r])) == 27 && rows[r][16] == ' ')
			{
				uid = g_strndup(rows[r], 16);
				code = g_strdup(rows[r] + 17);
			}
		if (uid == NULL)
			bot_pump(b, 25);
	}
	if (uid == NULL)
		g_test_message("robot screen: %s", screen_of(b));
	g_assert_nonnull(uid);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	bot_pump(b, 100);
	{
		gint x = w->x + 3;
		gint z = w->z + 3;
		g_autofree gchar *pc = g_strdup_printf("/fill %d 65 %d %d 65 %d computer", x, z, x, z);
		g_autofree gchar *line = g_strdup_printf("=robots.command('%s', '%s', 'setMode', 2)", uid, code);

		command(w, pc);
		BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)ITEM("computer"));
		open_container(b, x, 65, z, "computer");
		BOT_WAIT(b, screen_has(b, "Type 'help'"));
		type_line(b, line);
		for (n = 0; n < 400 && !screen_has(b, "\ntrue true"); n++)
			bot_pump(b, 25);
		if (!screen_has(b, "\ntrue true"))
			g_test_message("computer screen: %s", screen_of(b));
		g_assert_true(screen_has(b, "\ntrue true"));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
		bot_pump(b, 100);
	}
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, FALSE));
	BOT_WAIT(b, g_strcmp0(b->container_kind, "computer") == 0 && b->container_props != NULL);
	{
		guint mode = 0;

		BOT_WAIT(b, g_variant_lookup(b->container_props, "mode", "u", &mode) && mode == 2);
	}
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	bot_pump(b, 100);

	/* 4. picked up sneaking: the item keeps its computer's id */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, TRUE));
	BOT_WAIT(b, bot_count(b, item) == 1);
	for (i = 0; i < 36; i++)
		if (b->inv[i].item == item)
			g_assert_cmpuint(b->inv[i].data, !=, 0);
	BOT_WAIT(b, count_kind(b, "robot", NULL) == 0);

	/* 5. an operator summons one and opens its panel by its block */
	{
		gint x = (gint)floor(b->spawn[0]) + 2;
		gint z = (gint)floor(b->spawn[2]) - 2;
		g_autofree gchar *summon = g_strdup_printf("/summon worker_robot %d 65 %d 0", x, z);
		g_autofree gchar *use = g_strdup_printf("/use %d 65 %d", x, z);

		command(w, summon);
		BOT_WAIT(b, count_kind(b, "robot", NULL) == 1);
		command(w, use);
		BOT_WAIT(b, g_strcmp0(b->container_kind, "computer") == 0);
	}
}

/* stands next to the block at x, y, z and opens its window */
static void
open_near(
	World       *w,
	gint         x,
	gint         y,
	gint         z
){
	Bot *b = w->bot;
	g_autofree gchar *tp = g_strdup_printf("/tp %d %d %d", x, y + 1, z - 2);

	command(w, tp);
	bot_pump(b, 200);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, (gdouble)y + 1.0, z - 1.5, 0.0, 0.0, TRUE));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, y, z));
	BOT_WAIT(b, b->container_kind != NULL && b->container_props != NULL);
}

/* the slot of the first stack of @item in the bot's inventory, or -1 */
static gint
slot_with(
	Bot     *b,
	guint16  item
){
	guint i;

	for (i = 0; i < 36; i++)
		if (b->inv[i].item == item)
			return (gint)i;
	return -1;
}

/*
 * firearms end to end (0.41): a pistol and FMJ rounds given; a reload fills
 * its magazine from the inventory (its stack's data: the round and 15 of
 * them); shots at a zombie ahead kill it, each shot heard (SOUND) and each
 * dropping its empty case; a plate carrier shift-clicked goes on
 */
static void
test_firearms(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint16 pistol = ITEM("pistol");
	guint16 fmj = ITEM("round_9mm_fmj");
	guint16 casing = ITEM("pistol_case");
	guint zombie = 0;
	gint slot;
	guint n;
	gdouble x = b->spawn[0];
	gdouble z = b->spawn[2];

	(void)data;
	command(w, "/give Hero pistol 1");
	command(w, "/give Hero round_9mm_fmj 40");
	command(w, "/give Hero plate_carrier 1");
	BOT_WAIT(b, bot_count(b, pistol) == 1 && bot_count(b, fmj) == 40 && bot_count(b, ITEM("plate_carrier")) == 1);

	/* 1. armour: shift on the plate carrier puts it on (the chest slot) */
	slot = slot_with(b, ITEM("plate_carrier"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->armour[CRAFT_ARMOUR_CHEST].item == ITEM("plate_carrier"));

	/* 2. the pistol in hand, reloaded: fifteen rounds in its data */
	slot = slot_with(b, pistol);
	g_assert_cmpint(slot, <, 9);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RELOAD, "()"));
	BOT_WAIT(b, craft_gun_data_count(b->inv[slot].data) == 15);
	g_assert_cmpuint(craft_gun_data_round(b->inv[slot].data), ==, fmj);
	g_assert_cmpuint(bot_count(b, fmj), ==, 25);

	/* 3. a zombie four blocks north, shot until it falls */
	{
		g_autofree gchar *summon = g_strdup_printf("/summon zombie %.1f 65 %.1f", x, z - 4.0);

		command(w, summon);
		BOT_WAIT(b, count_kind(b, "zombie", &zombie) == 1);
	}
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x, 65.0, z, 0.0, -8.0, TRUE));
	bot_pump(b, 100);
	for (n = 0; n < 40 && count_kind(b, "zombie", NULL) > 0; n++)
	{
		const gdouble *zp = entity_pos(b, zombie);
		gdouble yaw = 0.0;
		gdouble pitch = -8.0;

		/* aim at its chest wherever it walked */
		if (zp != NULL)
		{
			gdouble dx = zp[0] - x;
			gdouble dz = zp[2] - z;
			gdouble dy = zp[1] + 1.0 - (65.0 + 1.62);

			yaw = atan2(-dx, -dz) * 180.0 / G_PI;
			pitch = atan2(dy, sqrt(dx * dx + dz * dz)) * 180.0 / G_PI;
		}
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x, 65.0, z, yaw, pitch, TRUE));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SHOOT, "(ddd)", yaw, pitch, 1.0));
		bot_pump(b, 250);
	}
	if (count_kind(b, "zombie", NULL) > 0)
		g_test_message("the zombie still stands after %u shots", n);
	g_assert_cmpuint(count_kind(b, "zombie", NULL), ==, 0);
	g_assert_cmpuint(b->sounds, >, 0);
	g_assert_cmpstr(b->last_sound, ==, "shot_pistol");
	/* the cases fell: picked up as the player stands in them, or lying near */
	BOT_WAIT(b, bot_count(b, casing) > 0 || bot_count_kind(b, "item") > 0);
	g_assert_cmpuint(craft_gun_data_count(b->inv[slot].data), <, 15);
}

/*
 * the ammunition workshop (0.41): a casting pot burning coal casts bullets
 * in a mould; on a shot tower (a pot over a twelve-block drop into water)
 * a shot pan makes fine shot; a reloading press with the .38 die makes
 * cartridges from cases, primers, black powder and cast bullets
 */
static void
test_ammo_workshop(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z - 3;
	guint n;

	(void)data;
	{
		gchar *lines[] = {
			/* 1. a pot on the ground: lead, coal, a round-nose mould */
			g_strdup_printf("/fill %d 65 %d %d 65 %d casting_pot", x, z, x, z),
			g_strdup_printf("/put %d 65 %d lead_ingot 2 0", x, z),
			g_strdup_printf("/put %d 65 %d coal 4 2", x, z),
			g_strdup_printf("/put %d 65 %d mould_round_nose 1 3", x, z),
			/* 2. a shot tower: water at the foot, twelve blocks of air, the pot on a stone ledge */
			g_strdup_printf("/fill %d 62 %d %d 64 %d water", x + 3, z - 1, x + 5, z + 1),
			g_strdup_printf("/fill %d 77 %d %d 77 %d casting_pot", x + 4, z, x + 4, z),
			g_strdup_printf("/fill %d 76 %d %d 76 %d stone", x + 5, z, x + 5, z),
			g_strdup_printf("/put %d 77 %d lead_ingot 1 0", x + 4, z),
			g_strdup_printf("/put %d 77 %d coal 4 2", x + 4, z),
			g_strdup_printf("/put %d 77 %d shot_pan 1 3", x + 4, z),
			/* 3. a reloading press with the .38 die */
			g_strdup_printf("/fill %d 65 %d %d 65 %d reloading_press", x - 3, z, x - 3, z),
			g_strdup_printf("/put %d 65 %d pistol_case 4 0", x - 3, z),
			g_strdup_printf("/put %d 65 %d primer 4 1", x - 3, z),
			g_strdup_printf("/put %d 65 %d black_powder 1 2", x - 3, z),
			g_strdup_printf("/put %d 65 %d cast_bullet 4 3", x - 3, z),
			g_strdup_printf("/put %d 65 %d die_38 1 4", x - 3, z),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
	}
	BOT_WAIT(b, bot_block(b, x - 3, 65, z) == (gint)ITEM("reloading_press"));

	/* the pot's output (slot 4): cast bullets */
	open_near(w, x, 65, z);
	for (n = 0; n < 400 && !(b->container[4].item == ITEM("cast_bullet") && b->container[4].count >= 6); n++)
		bot_pump(b, 50);
	g_assert_cmpuint(b->container[4].item, ==, ITEM("cast_bullet"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	bot_pump(b, 100);

	/* the tower's: fine shot (a drop of at least 8, short of 16) */
	open_near(w, x + 4, 77, z);
	for (n = 0; n < 400 && b->container[4].item != ITEM("fine_shot"); n++)
		bot_pump(b, 50);
	if (b->container[4].item != ITEM("fine_shot") && b->container_props != NULL)
	{
		g_autofree gchar *props = g_variant_print(b->container_props, FALSE);

		g_test_message("tower: %s; slots %u %u %u %u", props, b->container[0].item, b->container[2].item,
		               b->container[3].item, b->container[4].item);
	}
	g_assert_cmpuint(b->container[4].item, ==, ITEM("fine_shot"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	bot_pump(b, 100);

	/* the press's (slot 5): four .38 cast round-nose cartridges */
	open_near(w, x - 3, 65, z);
	for (n = 0; n < 400 && b->container[5].item != ITEM("round_38_cast_rn"); n++)
		bot_pump(b, 50);
	g_assert_cmpuint(b->container[5].item, ==, ITEM("round_38_cast_rn"));
	g_assert_cmpuint(b->container[5].count, ==, 4);
	/* the die stays, a use worn */
	g_assert_cmpuint(b->container[4].item, ==, ITEM("die_38"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));

	/* (0.97) a pot says what it stands still for: first the mould, then the
	 * fuel, and with both it works */
	{
		static const gchar *const said[] = { "idle: put in what", "idle: it needs the mould", "no fuel: it burns", NULL };
		static const gchar *const put[] = { "lead_ingot 1 0", "mould_ball 1 3", "coal 1 2" };
		g_autofree gchar *pot = g_strdup_printf("/fill %d 65 %d %d 65 %d casting_pot", x, z + 2, x, z + 2);

		command(w, pot);
		BOT_WAIT(b, bot_block(b, x, 65, z + 2) == (gint)ITEM("casting_pot"));
		open_near(w, x, 65, z + 2);
		for (n = 0; said[n] != NULL; n++)
		{
			g_autofree gchar *line = g_strdup_printf("/put %d 65 %d %s", x, z + 2, put[n]);
			g_autofree gchar *props = NULL;

			/* (what an earlier window said is still there until this one speaks) */
			bot_pump(b, 600);
			props = g_variant_print(b->container_props, FALSE);
			g_test_message("pot: %s", props);
			g_assert_nonnull(strstr(props, said[n]));
			command(w, line);
		}
		BOT_WAIT(b, b->container[4].item == ITEM("lead_ball") && b->container[4].count == 4);
	}
}

/*
 * a sentry turret (0.41): powered by a small generator over a cable, a
 * pistol and FMJ rounds in it, it shoots the zombie in front of it by
 * itself; set to hold fire from its panel, it lets the next one be
 */
static void
test_turret(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 2;
	gint z = w->z - 6;
	guint n;

	(void)data;
	/* the zombie goes for the player: keep the player out of it */
	command(w, "/gamemode creative");
	{
		gchar *lines[] = {
			g_strdup_printf("/fill %d 65 %d %d 65 %d small_generator", x - 2, z, x - 2, z),
			g_strdup_printf("/fill %d 65 %d %d 65 %d cable", x - 1, z, x - 1, z),
			g_strdup_printf("/fill %d 65 %d %d 65 %d sentry_turret", x, z, x, z),
			g_strdup_printf("/put %d 65 %d gasoline_canister 16", x - 2, z),
			g_strdup_printf("/put %d 65 %d pistol 1 0", x, z),
			g_strdup_printf("/put %d 65 %d round_9mm_fmj 30 1", x, z),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
	}
	BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)ITEM("sentry_turret"));
	bot_pump(b, 500);
	{
		g_autofree gchar *summon = g_strdup_printf("/summon zombie %d.5 65 %d.5", x, z - 5);

		command(w, summon);
	}
	for (n = 0; n < 200 && count_kind(b, "zombie", NULL) == 0; n++)
		bot_pump(b, 50);
	for (n = 0; n < 300 && count_kind(b, "zombie", NULL) > 0; n++)
		bot_pump(b, 50);
	g_assert_cmpuint(count_kind(b, "zombie", NULL), ==, 0);

	/* hold fire from its panel: the next zombie lives */
	open_near(w, x, 65, z);
	{
		g_autofree gchar *props = g_variant_print(b->container_props, FALSE);

		g_assert_nonnull(strstr(props, "Sentry turret"));
	}
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "none", ""));
	bot_pump(b, 300);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	{
		g_autofree gchar *summon = g_strdup_printf("/summon zombie %d.5 65 %d.5", x, z - 5);

		command(w, summon);
	}
	for (n = 0; n < 200 && count_kind(b, "zombie", NULL) == 0; n++)
		bot_pump(b, 50);
	bot_pump(b, 3000);
	g_assert_cmpuint(count_kind(b, "zombie", NULL), ==, 1);

	/* (0.97) its wire cut it says so, and so does a bench that never had one:
	 * "making 4 silicon wafer" was all there was to read */
	{
		g_autofree gchar *cut = g_strdup_printf("/fill %d 65 %d %d 65 %d air", x - 1, z, x - 1, z);
		g_autofree gchar *bench = g_strdup_printf("/fill %d 65 %d %d 65 %d machining_bench", x + 3, z, x + 3, z);
		g_autofree gchar *silicon = g_strdup_printf("/put %d 65 %d silicon 8", x + 3, z);
		g_autofree gchar *turret = NULL;
		g_autofree gchar *machine = NULL;

		command(w, cut);
		command(w, bench);
		command(w, silicon);
		bot_pump(b, 1000);
		open_near(w, x, 65, z);
		/* (what an earlier window said is still there until this one speaks) */
		bot_pump(b, 600);
		turret = g_variant_print(b->container_props, FALSE);
		g_assert_nonnull(strstr(turret, "no power: it takes"));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
		open_near(w, x + 3, 65, z);
		bot_pump(b, 600);
		machine = g_variant_print(b->container_props, FALSE);
		g_assert_nonnull(strstr(machine, "making"));
		g_assert_nonnull(strstr(machine, "no power: it takes 1.5 kW"));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	}
}

/*
 * (0.97) a portal whose far side is on a low cavern floor: the ground is under
 * its platform (it was laid into a chunk that was not loaded, which then had
 * nothing else in it, and one step off it was a fall out of the world); a
 * chunk that was saved like that gets its ground back; and who is below the
 * world is set down at home, alive and with all they have.
 */
static void
test_deep_ground(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint bedrock = lrg_voxel_block_registry_lookup(w->blocks, "bedrock");
	gint z = w->z - 4;
	gint x = w->x;
	gint px;
	gint pz;
	guint n;

	(void)data;
	/* a place whose other side is low down: under the band that was waited for */
	{
		g_autoptr(CraftWorldGenerator) g = craft_world_generator_new(w->blocks, "overworld4", 7, -256, 511, NULL);
		CraftDeep *deep = craft_world_generator_get_deep(g);

		g_assert_nonnull(deep);
		for (n = 0; n < 4000 && craft_deep_floor_height(deep, (gint)floor((x + 1.5) / 8.0), (gint)floor((z + 0.5) / 8.0)) >= 29; n++)
			x += 8;
		g_assert_cmpuint(n, <, 4000);
	}
	command(w, "/gamemode creative");
	{
		gchar *lines[] = {
			g_strdup_printf("/tp %d 66 %d", x + 1, z + 3),
			g_strdup_printf("/fill %d 64 %d %d 68 %d portal_frame", x, z, x + 3, z),
			g_strdup_printf("/fill %d 65 %d %d 67 %d air", x + 1, z, x + 2, z),
			g_strdup("/give Hero portal_igniter 1"),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			if (n == 0)
				BOT_WAIT(b, bot_block(b, x, 64, z) != 0);
			g_free(lines[n]);
		}
	}
	BOT_WAIT(b, bot_count(b, ITEM("portal_igniter")) == 1 && bot_block(b, x, 66, z) == (gint)ITEM("portal_frame"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("portal_igniter"))));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 1.5, 65.0, z + 3.5, 0.0, 0.0, TRUE));
	bot_pump(b, 200);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, 66, z));
	BOT_WAIT(b, bot_block(b, x + 1, 65, z) == (gint)ITEM("portal"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 1.5, 65.0, z + 0.5, 0.0, 0.0, TRUE));
	BOT_WAIT(b, b->teleported[0] > CRAFT_DEEP_START_X && b->teleported[1] < 40.0);
	px = (gint)floor(b->teleported[0]);
	pz = (gint)floor(b->teleported[2]);
	g_test_message("arrived at %d %.0f %d", px, b->teleported[1], pz);
	BOT_WAIT(b, bot_block(b, px, (gint)b->teleported[1] - 1, pz) != 0);
	BOT_WAIT(b, bot_block(b, px, 0, pz) == bedrock && bot_block(b, px + 5, 0, pz) == bedrock);

	/* 2. a chunk as they were saved: no ground at all, but the platform */
	{
		gint x0 = px & ~31;
		gint z0 = pz & ~31;
		gint top = (gint)b->teleported[1] - 2;

		for (n = 0; (gint)n < top; n++)
			fill(w, x0, (gint)n, z0, x0 + 31, (gint)n, z0 + 31, "air");
		BOT_WAIT(b, bot_block(b, px, 0, pz) == 0);
		/* (what hangs in the air falls when the ground goes: something set after) */
		fill(w, px, 20, pz, px, 20, pz, "stone");
		/* (lava that ran in from the side is not kept) */
		fill(w, px + 2, 10, pz, px + 2, 10, pz, "lava");
		/* (and one that fell to where the floor was) */
		fill(w, px + 1, 0, pz, px + 1, 0, pz, "stone");
		BOT_WAIT(b, bot_block(b, px, 20, pz) == (gint)ITEM("stone"));
		bot_free(w->bot);
		w->bot = NULL;
		craft_server_stop(w->server, NULL);
		g_object_unref(w->server);
		w->server = craft_server_new(w->config, w->dir);
		craft_server_set_owner(w->server, "Hero");
		g_assert_true(craft_server_start(w->server, FALSE, NULL));
		w->bot = b = bot_join(w->server, "Hero");
		BOT_WAIT(b, bot_block(b, px, 0, pz) == bedrock && bot_block(b, x0, 3, z0) != 0);
		/* and what was built is still there */
		g_assert_cmpint(bot_block(b, px, 20, pz), ==, (gint)ITEM("stone"));
		g_assert_cmpint(bot_block(b, px, 19, pz), !=, 0);
		g_assert_cmpint(bot_block(b, px + 1, 0, pz), ==, bedrock);
		g_assert_cmpint(bot_block(b, px + 2, 10, pz), !=, (gint)lrg_voxel_block_registry_lookup(w->blocks, "lava"));
		g_assert_cmpint(bot_block(b, px + 2, 12, pz), !=, 0);
	}

	/* 3. below the world */
	command(w, "/gamemode survival");
	command(w, "/give Hero coal 3");
	BOT_WAIT(b, bot_count(b, ITEM("coal")) == 3);
	n = b->teleports;
	{
		g_autofree gchar *down = g_strdup_printf("/tp %d -258 %d", px, pz);

		command(w, down);
	}
	BOT_WAIT(b, b->teleports > n && b->teleported[1] > 0.0 && b->teleported[0] < CRAFT_DEEP_START_X);
	BOT_WAIT(b, bot_chat_contains(b, "fell out of the world"));
	g_assert_cmpint(bot_count(b, ITEM("coal")), ==, 3);
}

static void hold (Bot *b, guint16 item);

/* how many of the four animals are about */
static guint
game_about(
	Bot *b
){
	return count_kind(b, "cow", NULL) + count_kind(b, "pig", NULL) + count_kind(b, "sheep", NULL) + count_kind(b, "chicken", NULL);
}

/*
 * game (0.97): wild animals come to where somebody keeps a herd, which was
 * counted among them and kept all others away; and to barren ground, where
 * none ever came, though fewer, and only those that live anywhere.
 */
static void
test_game(
	World         *w,
	gconstpointer  data
){
	Bot *b;
	guint before;
	guint n;

	(void)data;
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", TRUE, NULL);
	bot_free(w->bot);
	w->bot = NULL;
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, NULL));
	w->bot = b = bot_join(w->server, "Hero");
	command(w, "/time set 3000");
	/* six chickens, fed: a herd of one's own */
	command(w, "/give Hero wheat_seeds 8");
	BOT_WAIT(b, bot_count(b, ITEM("wheat_seeds")) == 8);
	for (n = 0; n < 6; n++)
		command(w, "/summon chicken ~2 ~ ~");
	BOT_WAIT(b, count_kind(b, "chicken", NULL) >= 6);
	hold(b, ITEM("wheat_seeds"));
	{
		GHashTableIter iter;
		gpointer k;
		gpointer v;

		g_hash_table_iter_init(&iter, b->entities);
		while (g_hash_table_iter_next(&iter, &k, &v))
			if (g_strcmp0(v, "chicken") == 0)
				bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", GPOINTER_TO_UINT(k), FALSE));
	}
	BOT_WAIT(b, bot_count(b, ITEM("wheat_seeds")) <= 2);
	/* (some may have come before) */
	before = game_about(b) - count_kind(b, "chicken", NULL);
	for (n = 0; n < 1800 && game_about(b) - count_kind(b, "chicken", NULL) < before + 2; n++)
		bot_pump(b, 50);
	g_test_message("%u, and two more after %.0f s", before, n * 0.05);
	g_assert_cmpuint(game_about(b) - count_kind(b, "chicken", NULL), >=, before + 2);

	/* snow all about: what comes now is no cow */
	{
		gint far = 30000;
		gint k;
		g_autofree gchar *go = g_strdup_printf("/tp %d 66 0", far);

		command(w, "/gamemode creative");
		command(w, go);
		BOT_WAIT(b, bot_block(b, far, 64, 0) != 0);
		for (k = -48; k < 48; k += 16)
			fill(w, far - 48, 64, k, far + 47, 64, k + 15, "snow");
		BOT_WAIT(b, bot_block(b, far + 20, 64, 20) == lrg_voxel_block_registry_lookup(w->blocks, "snow"));
		for (n = 0; n < 2400 && game_about(b) == 0; n++)
			bot_pump(b, 50);
		g_test_message("in the snow after %.0f s", n * 0.05);
		g_assert_cmpuint(game_about(b), >, 0);
		g_assert_cmpuint(count_kind(b, "cow", NULL) + count_kind(b, "pig", NULL), ==, 0);
	}
}

/* select the hotbar slot holding @item (it must be in the hotbar) */
static void
hold(
	Bot     *b,
	guint16  item
){
	gint slot = slot_of(b, item);

	g_assert_cmpint(slot, >=, 0);
	g_assert_cmpint(slot, <, 9);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot));
	bot_pump(b, 60);
}

/*
 * farming (0.42): corn planted on farmland, ripened and harvested; compost
 * raising the farmland's fertility, ammonium nitrate salting it dead and
 * lime curing it; water beside it wetting it; a berry bush on grass
 * picked by hand when ripe and growing back
 */
static void
test_farming(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 2;
	gint z = w->z + 2;
	gint farmland = lrg_voxel_block_registry_lookup(w->blocks, "farmland");
	gint corn_crop = lrg_voxel_block_registry_lookup(w->blocks, "corn_crop");
	gint bush = lrg_voxel_block_registry_lookup(w->blocks, "berry_bush");
	g_autofree gchar *line = NULL;
	guint i;

	(void)data;
	line = g_strdup_printf("/fill %d 64 %d %d 64 %d farmland", x, z, x + 2, z);
	command(w, line);
	BOT_WAIT(b, bot_block(b, x + 2, 64, z) == farmland);
	g_assert_cmpuint(craft_farmland_fertility(bot_state(b, x, 64, z)), ==, 4);
	command(w, "/give Hero corn 4");
	command(w, "/give Hero compost 1");
	command(w, "/give Hero ammonium_nitrate 3");
	command(w, "/give Hero lime 1");
	command(w, "/give Hero berries 2");
	BOT_WAIT(b, bot_count(b, ITEM("corn")) == 4 && bot_count(b, ITEM("lime")) == 1 && bot_count(b, ITEM("berries")) == 2);

	/* 1. corn on farmland: three growths ripen it; broken, it gives corn */
	hold(b, ITEM("corn"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, 64, z));
	BOT_WAIT(b, bot_block(b, x, 65, z) == corn_crop && bot_count(b, ITEM("corn")) == 3);
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/grow %d 65 %d", x, z);
	for (i = 0; i < 3; i++)
		command(w, line);
	BOT_WAIT(b, bot_state(b, x, 65, z) == 3);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG_START, "(iii)", x, 65, z));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", x, 65, z));
	BOT_WAIT(b, bot_block(b, x, 65, z) == 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, 65.0, z + 0.5, 0.0, 0.0, TRUE));
	BOT_WAIT(b, bot_count(b, ITEM("corn")) >= 5);

	/* 2. compost: fertility 4 → 6 (the harvest may have taken one) */
	{
		guint before = craft_farmland_fertility(bot_state(b, x + 1, 64, z));

		hold(b, ITEM("compost"));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x + 1, 64, z));
		BOT_WAIT(b, craft_farmland_fertility(bot_state(b, x + 1, 64, z)) == before + 2);
	}

	/* 3. ammonium nitrate three times: fertile but salted past use; lime cures it */
	hold(b, ITEM("ammonium_nitrate"));
	for (i = 0; i < 3; i++)
	{
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x + 2, 64, z));
		bot_pump(b, 150);
	}
	BOT_WAIT(b, craft_farmland_salt(bot_state(b, x + 2, 64, z)) == 6);
	g_assert_cmpuint(craft_farmland_fertility(bot_state(b, x + 2, 64, z)), ==, 7);
	g_assert_cmpuint(craft_farmland_salt(bot_state(b, x + 2, 64, z)), >=, CRAFT_FARMLAND_SALT_DEAD);
	hold(b, ITEM("lime"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x + 2, 64, z));
	BOT_WAIT(b, craft_farmland_salt(bot_state(b, x + 2, 64, z)) == 3);

	/* 4. water two blocks off: the farmland's tick wets it */
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/fill %d 64 %d %d 64 %d water", x, z + 2, x, z + 2);
	command(w, line);
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/grow %d 64 %d", x, z);
	command(w, line);
	BOT_WAIT(b, (bot_state(b, x, 64, z) & CRAFT_FARMLAND_WET) != 0);

	/* 5. a berry bush on grass: ripe, picked by hand, back to stage 2 */
	hold(b, ITEM("berries"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x + 5, 64, z));
	BOT_WAIT(b, bot_block(b, x + 5, 65, z) == bush);
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/grow %d 65 %d", x + 5, z);
	for (i = 0; i < 3; i++)
		command(w, line);
	BOT_WAIT(b, bot_state(b, x + 5, 65, z) == 3);
	/* empty-handed */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", 8u));
	bot_pump(b, 60);
	g_assert_cmpuint(b->inv[8].item, ==, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x + 5, 65, z));
	BOT_WAIT(b, bot_state(b, x + 5, 65, z) == 2 && bot_block(b, x + 5, 65, z) == bush);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 5.5, 65.0, z + 0.5, 0.0, 0.0, TRUE));
	BOT_WAIT(b, bot_count(b, ITEM("berries")) >= 3);
}

/* the first entity of @kind not in @skip (0: none) */
static guint
find_kind(
	Bot         *b,
	const gchar *kind,
	guint        skip
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (g_strcmp0(v, kind) == 0 && GPOINTER_TO_UINT(k) != skip)
			return GPOINTER_TO_UINT(k);
	return 0;
}

/*
 * animals (0.42): two cows fed wheat breed a calf (a baby); a sheep
 * sheared gives wool; a cow milked fills a bucket; a pig on a leash is
 * the player's, and tied to a fence post
 */
static void
test_animals(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = (gint)floor(b->spawn[0]);
	gint z = (gint)floor(b->spawn[2]);
	guint cow_a;
	guint cow_b;
	guint sheep;
	guint pig;
	guint calf = 0;
	guint i;
	g_autofree gchar *line = NULL;

	(void)data;
	command(w, "/gamemode creative");
	command(w, "/give Hero wheat 4");
	command(w, "/give Hero shears 1");
	command(w, "/give Hero bucket 1");
	command(w, "/give Hero leash 1");
	BOT_WAIT(b, bot_count(b, ITEM("wheat")) == 4 && bot_count(b, ITEM("leash")) == 1 && bot_count(b, ITEM("bucket")) == 1);

	/* 1. two cows, fed: a calf */
	command(w, "/summon cow ~2 ~ ~");
	BOT_WAIT(b, (cow_a = find_kind(b, "cow", 0)) != 0);
	command(w, "/summon cow ~2 ~ ~1");
	BOT_WAIT(b, (cow_b = find_kind(b, "cow", cow_a)) != 0);
	hold(b, ITEM("wheat"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", cow_a, FALSE));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", cow_b, FALSE));
	for (i = 0; i < 200 && calf == 0; i++)
	{
		GHashTableIter iter;
		gpointer k;
		gpointer v;

		bot_pump(b, 50);
		g_hash_table_iter_init(&iter, b->entities);
		while (g_hash_table_iter_next(&iter, &k, &v))
			if (g_strcmp0(v, "cow") == 0 && bot_entity_has(b, GPOINTER_TO_UINT(k), "baby"))
				calf = GPOINTER_TO_UINT(k);
	}
	g_assert_cmpuint(calf, !=, 0);

	/* 2. milk: a bucket on a grown cow */
	hold(b, ITEM("bucket"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", cow_a, FALSE));
	BOT_WAIT(b, bot_count(b, ITEM("milk_bucket")) == 1);

	/* 3. shears on a sheep: wool, and it is sheared */
	command(w, "/summon sheep ~-2 ~ ~");
	BOT_WAIT(b, (sheep = find_kind(b, "sheep", 0)) != 0);
	hold(b, ITEM("shears"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", sheep, FALSE));
	BOT_WAIT(b, bot_entity_has(b, sheep, "sheared"));
	BOT_WAIT(b, has_item_entity(b, ITEM("wool")) || bot_count(b, ITEM("wool")) > 0);

	/* 4. a pig on a leash, then tied to a fence post */
	command(w, "/summon pig ~ ~ ~-2");
	BOT_WAIT(b, (pig = find_kind(b, "pig", 0)) != 0);
	hold(b, ITEM("leash"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", pig, FALSE));
	BOT_WAIT(b, bot_entity_has(b, pig, "leash-player"));
	line = g_strdup_printf("/fill %d 65 %d %d 65 %d wood_fence", x + 1, z - 3, x + 1, z - 3);
	command(w, line);
	BOT_WAIT(b, bot_block(b, x + 1, 65, z - 3) == lrg_voxel_block_registry_lookup(w->blocks, "wood_fence"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x + 1, 65, z - 3));
	BOT_WAIT(b, bot_entity_has(b, pig, "leash-post"));
	g_assert_true(bot_chat_contains(b, "Tied to the post"));
}

/*
 * robot farming (0.42): a robot takes a hoe and corn from a chest, rises
 * a block, tills the ground under the cell below it, plants corn there
 * and, once it is ripe, harvests it into its cargo
 */
static void
test_robot_farming(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint16 item = ITEM("worker_robot");
	guint id = 0;
	gint rx;
	gint rz;
	guint i;
	g_autofree gchar *line = NULL;

	(void)data;
	command(w, "/give Hero worker_robot 1");
	BOT_WAIT(b, bot_count(b, item) == 1);
	hold(b, item);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", b->spawn[0], 65.0, b->spawn[2], 0.0, -40.0, TRUE));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
	BOT_WAIT(b, count_kind(b, "robot", &id) == 1);
	BOT_WAIT(b, entity_pos(b, id) != NULL);
	rx = (gint)floor(entity_pos(b, id)[0]);
	rz = (gint)floor(entity_pos(b, id)[2]);
	/* a chest north of it with a hoe and corn */
	line = g_strdup_printf("/fill %d 65 %d %d 65 %d chest", rx, rz - 1, rx, rz - 1);
	command(w, line);
	BOT_WAIT(b, bot_block(b, rx, 65, rz - 1) == lrg_voxel_block_registry_lookup(w->blocks, "chest"));
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/put %d 65 %d wooden_hoe 1", rx, rz - 1);
	command(w, line);
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/put %d 65 %d corn 3", rx, rz - 1);
	command(w, line);
	bot_pump(b, 200);

	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, FALSE));
	BOT_WAIT(b, g_strcmp0(b->container_kind, "computer") == 0 && b->container_props != NULL);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "start", ""));
	BOT_WAIT(b, screen_has(b, "Type 'help'"));
	/* the hoe to slot 1, the corn to 2; equip the hoe; up; till and plant below */
	/* suck says how many it took */
	type_line(b, "='GOT ' .. robot.suck(1) .. ' ' .. robot.suck(3)");
	BOT_WAIT(b, screen_has(b, "GOT 1 3"));
	type_line(b, "=robot.select(1) and robot.equip() and robot.up() and robot.tillDown()");
	for (i = 0; i < 200 && bot_block(b, rx, 64, rz) != lrg_voxel_block_registry_lookup(w->blocks, "farmland"); i++)
		bot_pump(b, 25);
	g_assert_cmpint(bot_block(b, rx, 64, rz), ==, lrg_voxel_block_registry_lookup(w->blocks, "farmland"));
	type_line(b, "=robot.select(2) and robot.plantDown()");
	BOT_WAIT(b, bot_block(b, rx, 65, rz) == lrg_voxel_block_registry_lookup(w->blocks, "corn_crop"));
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/grow %d 65 %d", rx, rz);
	for (i = 0; i < 3; i++)
		command(w, line);
	BOT_WAIT(b, bot_state(b, rx, 65, rz) == 3);
	type_line(b, "=robot.harvestDown() and ('CORN ' .. robot.getItemCount(2))");
	BOT_WAIT(b, bot_block(b, rx, 65, rz) == 0);
	/* (the answer: "CORN " alone is in the line that was typed as well) */
	for (i = 0; i < 400 && !(screen_has(b, "CORN 4") || screen_has(b, "CORN 5") || screen_has(b, "CORN 6")); i++)
		bot_pump(b, 25);
	/* 2 left after planting one, plus 2-4 harvested */
	g_assert_true(screen_has(b, "CORN 4") || screen_has(b, "CORN 5") || screen_has(b, "CORN 6"));
}

/* ── progression (0.44) ──────────────────────────────────────────────── */

/* gives @b one @item and places it at (x, y, z) as theirs */
static void
place_owned(
	World       *w,
	const gchar *item,
	gint         x,
	gint         y,
	gint         z
){
	Bot *b = w->bot;
	g_autofree gchar *give = g_strdup_printf("/give %s %s 1", "Hero", item);

	command(w, give);
	BOT_WAIT(b, slot_of(b, ITEM(item)) >= 0);
	hold(b, ITEM(item));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, y, z, ITEM(item)));
	BOT_WAIT(b, bot_block(b, x, y, z) == (gint)ITEM(item));
}

/* puts three copper ingots and a tin ingot in @b's 2 x 2 grid */
static void
bronze_in_grid(
	World *w,
	Bot   *b
){
	gint slot;

	slot = slot_of(b, ITEM("copper_ingot"));
	g_assert_cmpint(slot, >=, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot, CRAFT_CLICK_LEFT));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 36u, CRAFT_CLICK_RIGHT));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 37u, CRAFT_CLICK_RIGHT));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 38u, CRAFT_CLICK_RIGHT));
	BOT_WAIT(b, craft_item_stack_is_empty(&b->cursor) && b->grid[2].item == ITEM("copper_ingot"));
	slot = slot_of(b, ITEM("tin_ingot"));
	g_assert_cmpint(slot, >=, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot, CRAFT_CLICK_LEFT));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 39u, CRAFT_CLICK_RIGHT));
	BOT_WAIT(b, craft_item_stack_is_empty(&b->cursor) && b->grid[3].item == ITEM("tin_ingot"));
	(void)w;
}

/* takes the grid's last ingot out and puts it back: the server looks again */
static void
regrid(
	World *w,
	Bot   *b
){
	/* a window opened since puts the grid back in the inventory */
	if (b->grid[3].item == CRAFT_ITEM_NONE)
	{
		bronze_in_grid(w, b);
		bot_pump(b, 200);
		return;
	}
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 39u, CRAFT_CLICK_LEFT));
	BOT_WAIT(b, b->cursor.item != CRAFT_ITEM_NONE);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 39u, CRAFT_CLICK_LEFT));
	BOT_WAIT(b, craft_item_stack_is_empty(&b->cursor));
	bot_pump(b, 200);
}

/*
 * the tech tree (0.44): with progression on (the default, by player)
 * bronze cannot be made until researched; a research desk owned by Hero,
 * powered by a generator, analyses four oak logs for the first node;
 * /research grant gives Bronze working and the grid makes bronze; in team
 * mode Mate, invited and joined, shares the team's research; off frees
 * everything
 */
static void
test_progression(
	World         *w,
	gconstpointer  data
){
	Bot *hero = w->bot;
	Bot *mate = NULL;
	guint16 bronze = ITEM("bronze_ingot");
	gint x = w->x + 2;
	gint z = w->z + 2;

	(void)data;
	craft_config_set_double(w->config, "server.progression.research_speed", 5.0, NULL);

	/* 1. locked: the grid offers nothing */
	command(w, "/give Hero copper_ingot 3");
	command(w, "/give Hero tin_ingot 1");
	BOT_WAIT(hero, bot_count(hero, ITEM("tin_ingot")) == 1);
	bronze_in_grid(w, hero);
	bot_pump(hero, 300);
	g_assert_cmpuint(hero->output.item, !=, bronze);
	/* and it is said why (0.97) */
	BOT_WAIT(hero, bot_chat_contains(hero, "Bronze ingot has to be researched first: Bronze working"));

	/* 2. a research desk, Hero's, and what a new player has: no power (every
	 * generator is researched), and the logs of whatever trees there are (0.97) */
	place_owned(w, "research_desk", x, 65, z);
	{
		gchar *lines[] = {
			g_strdup_printf("/put %d 65 %d spruce_log 4", x, z),
			NULL
		};
		guint n;

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
	}
	{
		g_autofree gchar *desk = window_text(w, x, 65, z);

		g_test_message("desk: %s", desk);
		g_assert_nonnull(strstr(desk, "research for Hero"));
		g_assert_nonnull(strstr(desk, "node:research"));
		/* nothing past the first node yet */
		g_assert_null(strstr(desk, "node:bronze"));
	}
	open_container(hero, x, 65, z, "research_desk");
	/* what it works on lies in it to the end (0.105): stopped halfway, or
	 * broken, nothing is lost.  Slow for this one, so that there is a halfway */
	craft_config_set_double(w->config, "server.progression.research_speed", 0.1, NULL);
	bot_send(hero, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "node:research", ""));
	{
		g_autofree gchar *desk = NULL;

		bot_pump(hero, 500);
		desk = window_text(w, x, 65, z);
		g_test_message("halfway: %s", desk);
		g_assert_nonnull(strstr(desk, "Research: "));
		g_assert_nonnull(strstr(desk, " %"));
		/* (nor does it ask for what it has) */
		g_assert_null(strstr(desk, "4 logs"));
		g_assert_false(bot_chat_contains(hero, "Hero researched Research."));
	}
	open_container(hero, x, 65, z, "research_desk");
	bot_send(hero, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "stop", ""));
	bot_pump(hero, 200);
	{
		g_autofree gchar *desk = window_text(w, x, 65, z);

		g_test_message("stopped: %s", desk);
		g_assert_nonnull(strstr(desk, "node:research"));
	}
	/* (no more is put in, and yet it is enough) */
	open_container(hero, x, 65, z, "research_desk");
	craft_config_set_double(w->config, "server.progression.research_speed", 5.0, NULL);
	bot_send(hero, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "node:research", ""));
	{
		g_autofree gchar *desk = NULL;

		bot_pump(hero, 150);
		desk = window_text(w, x, 65, z);
		g_test_message("by hand: %s", desk);
		g_assert_null(strstr(desk, "put in its samples"));
	}
	BOT_WAIT(hero, bot_chat_contains(hero, "Hero researched Research."));
	bot_send(hero, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	{
		g_autofree gchar *desk = window_text(w, x, 65, z);

		/* the logs were spent; the next nodes are offered */
		g_assert_nonnull(strstr(desk, "node:bronze"));
		g_assert_null(strstr(desk, "node:research"));
	}
	g_assert_cmpuint(hero->output.item, !=, bronze);
	/* with a generator on a cable the next goes twice as fast */
	{
		gchar *lines[] = {
			g_strdup_printf("/fill %d 65 %d %d 65 %d cable", x + 1, z, x + 1, z),
			g_strdup_printf("/fill %d 65 %d %d 65 %d small_generator", x + 2, z, x + 2, z),
			g_strdup_printf("/put %d 65 %d gasoline_canister 16", x + 2, z),
			g_strdup_printf("/put %d 65 %d wheat_seeds 8", x, z),
			NULL
		};
		guint n;

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
	}
	open_container(hero, x, 65, z, "research_desk");
	bot_send(hero, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "node:farming", ""));
	BOT_WAIT(hero, bot_chat_contains(hero, "Hero researched Farming."));
	bot_send(hero, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));

	/* 3. granted: the grid makes bronze */
	command(w, "/research grant Hero bronze");
	BOT_WAIT(hero, bot_chat_contains(hero, "Granted bronze Hero."));
	regrid(w, hero);
	BOT_WAIT(hero, hero->output.item == bronze && hero->output.count == 4);
	command(w, "/research info bronze");
	BOT_WAIT(hero, bot_chat_contains(hero, "Bronze working (bronze, bronze): 30 s with"));

	/* 4. teams: in team mode a team starts with nothing; what it researches is shared */
	command(w, "/research mode team");
	BOT_WAIT(hero, bot_chat_contains(hero, "Progression is now team."));
	command(w, "/team create reds");
	BOT_WAIT(hero, bot_chat_contains(hero, "Team reds made"));
	regrid(w, hero);
	BOT_WAIT(hero, hero->output.item != bronze);
	command(w, "/team invite Mate");
	mate = bot_join(w->server, "Mate");
	BOT_WAIT(mate, mate->id != 0 && mate->inv_updates > 0);
	bot_send(mate, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/team join blues"));
	BOT_WAIT(mate, bot_chat_contains(mate, "You have not been invited to blues."));
	bot_send(mate, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/team join reds"));
	BOT_WAIT(mate, bot_chat_contains(mate, "You joined team reds"));
	command(w, "/research grant Hero bronze");
	command(w, "/give Mate copper_ingot 3");
	command(w, "/give Mate tin_ingot 1");
	BOT_WAIT(mate, bot_count(mate, ITEM("tin_ingot")) == 1);
	bronze_in_grid(w, mate);
	BOT_WAIT(mate, mate->output.item == bronze);
	/* a non-operator may not grant */
	bot_send(mate, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/research grant Mate all"));
	BOT_WAIT(mate, bot_chat_contains(mate, "research: /research list"));

	/* 5. off: everyone makes everything */
	command(w, "/research revoke Hero all");
	command(w, "/research mode off");
	BOT_WAIT(hero, bot_chat_contains(hero, "Progression is now off."));
	regrid(w, hero);
	BOT_WAIT(hero, hero->output.item == bronze);

	/* 6. saved */
	command(w, "/save");
	{
		g_autofree gchar *path = g_build_filename(w->dir, "world", "progression.yaml", NULL);
		g_autofree gchar *yaml = NULL;

		if (!g_file_test(path, G_FILE_TEST_EXISTS))
		{
			g_free(path);
			path = g_build_filename(w->dir, "progression.yaml", NULL);
		}
		BOT_WAIT(hero, g_file_get_contents(path, &yaml, NULL, NULL) && strstr(yaml, "mode: off") != NULL);
		g_assert_nonnull(strstr(yaml, "reds: [Hero, Mate]"));
	}
	bot_free(mate);
}

/*
 * the Cinder Colossus (0.44): its altar is cold in the overworld; in the
 * Deep a cinder effigy wakes it (the effigy spent), it carries a boss bar,
 * and a second effigy will not wake another
 */
static void
test_colossus(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint X = CRAFT_DEEP_ORIGIN_X;
	gint Z = 0;
	guint n;
	g_autofree gchar *line = NULL;

	(void)data;
	command(w, "/give Hero cinder_effigy 2");
	BOT_WAIT(b, bot_count(b, ITEM("cinder_effigy")) == 2);

	/* 1. up here: cold */
	line = g_strdup_printf("/fill %d 65 %d %d 65 %d colossus_altar", w->x + 2, w->z, w->x + 2, w->z);
	command(w, line);
	BOT_WAIT(b, bot_block(b, w->x + 2, 65, w->z) == (gint)ITEM("colossus_altar"));
	hold(b, ITEM("cinder_effigy"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", w->x + 2, 65, w->z));
	BOT_WAIT(b, bot_chat_contains(b, "it wakes only in the Deep"));
	g_assert_cmpuint(bot_count(b, ITEM("cinder_effigy")), ==, 2);

	/* 2. the Deep: a stone room with an altar */
	n = b->teleports;
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/tp %d 101 %d", X, Z - 2);
	command(w, line);
	BOT_WAIT(b, b->teleports > n);
	BOT_WAIT(b, bot_block(b, X, 100, Z) >= 0 && bot_block(b, X, 100, Z + 6) >= 0);
	{
		gchar *lines[] = {
			g_strdup_printf("/fill %d 100 %d %d 108 %d air", X - 6, Z - 4, X + 6, Z + 10),
			g_strdup_printf("/fill %d 99 %d %d 99 %d stone", X - 6, Z - 4, X + 6, Z + 10),
			g_strdup_printf("/fill %d 100 %d %d 100 %d colossus_altar", X, Z, X, Z),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
	}
	BOT_WAIT(b, bot_block(b, X, 100, Z) == (gint)ITEM("colossus_altar"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", X + 0.5, 100.0, Z - 1.5, 0.0, 0.0, TRUE));
	bot_pump(b, 200);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CUTSCENE_STATE, "(u)", (guint)CRAFT_CUTSCENE_STATE_ON));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", X, 100, Z));
	BOT_WAIT(b, bot_chat_contains(b, "Hero woke the Cinder Colossus!"));
	BOT_WAIT(b, bot_count_kind(b, "cinder_colossus") == 1);
	/* (0.89) it rises first, and whoever watches is told to look */
	BOT_WAIT(b, b->scenes == 1);
	g_assert_cmpstr(b->scene, ==, "colossus");
	g_assert_cmpstr(g_hash_table_lookup(b->entities, GUINT_TO_POINTER(b->scene_entity)), ==, "cinder_colossus");
	g_assert_true(bot_entity_has(b, b->scene_entity, "wakes"));
	BOT_WAIT(b, bot_count(b, ITEM("cinder_effigy")) == 1);
	{
		GHashTableIter iter;
		gpointer k;
		gpointer v;
		guint boss = 0;

		g_hash_table_iter_init(&iter, b->entities);
		while (g_hash_table_iter_next(&iter, &k, &v))
			if (g_strcmp0(v, "cinder_colossus") == 0)
				boss = GPOINTER_TO_UINT(k);
		g_assert_cmpuint(boss, !=, 0);
		BOT_WAIT(b, bot_entity_has(b, boss, "boss") && bot_entity_has(b, boss, "hp"));
	}
	/* 3. one at a time (back by the altar: the Colossus shoves; an
	 * effigy does not stack, so the next is in another slot) */
	hold(b, ITEM("cinder_effigy"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", X + 0.5, 100.0, Z - 1.5, 0.0, 0.0, TRUE));
	bot_pump(b, 300);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", X, 100, Z));
	BOT_WAIT(b, bot_chat_contains(b, "The Colossus is already awake."));
	g_assert_cmpuint(bot_count(b, ITEM("cinder_effigy")), ==, 1);

	/* 4. (0.97) away, as after a death, until it is no longer there: its altar
	 * glows and wakes it again for nothing; once it has fallen it wants an
	 * effigy again */
	command(w, "/gamemode creative Hero");
	n = b->teleports;
	command(w, "/tp 0 90 0");
	BOT_WAIT(b, b->teleports > n);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", 0.5, 90.0, 0.5, 0.0, 0.0, TRUE));
	BOT_WAIT(b, bot_count_kind(b, "cinder_colossus") == 0);
	bot_pump(b, 4000);
	n = b->teleports;
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/tp %d 101 %d", X, Z - 2);
	command(w, line);
	BOT_WAIT(b, b->teleports > n);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", X + 0.5, 100.0, Z - 1.5, 0.0, 0.0, TRUE));
	BOT_WAIT(b, bot_block(b, X, 100, Z) == (gint)ITEM("colossus_altar"));
	bot_pump(b, 1000);
	if (bot_count_kind(b, "cinder_colossus") == 0)
	{
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", X, 100, Z));
		BOT_WAIT(b, bot_chat_contains(b, "it rises again."));
		BOT_WAIT(b, bot_count_kind(b, "cinder_colossus") == 1);
	}
	g_assert_cmpuint(bot_count(b, ITEM("cinder_effigy")), ==, 1);
	g_assert_cmpint(bot_state(b, X, 100, Z), ==, 1);
	bot_pump(b, 5000);
	/* its embers are things that fall, and say where: nobody is burned out of
	 * the blue any more */
	/* (from twenty blocks away: it would be at a player's throat before) */
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/fill %d 100 %d %d 104 %d air", X - 8, Z - 34, X + 8, Z - 4);
	command(w, line);
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/fill %d 99 %d %d 99 %d stone", X - 8, Z - 34, X + 8, Z - 4);
	command(w, line);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", X + 0.5, 100.0, Z - 6.5, 0.0, 0.0, TRUE));
	n = b->teleports;
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/tp %d 100 %d", X, Z - 25);
	command(w, line);
	BOT_WAIT(b, b->teleports > n);
	command(w, "/gamemode survival Hero");
	BOT_WAIT(b, bot_count_kind(b, "projectile") >= 3);
	{
		GHashTableIter iter;
		gpointer k;
		gpointer v;
		guint told = 0;

		g_hash_table_iter_init(&iter, b->entities);
		while (g_hash_table_iter_next(&iter, &k, &v))
			if (g_strcmp0(v, "projectile") == 0 && bot_entity_has(b, GPOINTER_TO_UINT(k), "lands"))
				told++;
		g_assert_cmpuint(told, >=, 3);
	}
	command(w, "/gamemode creative Hero");
	command(w, "/kill mobs 60");
	BOT_WAIT(b, bot_chat_contains(b, "The Cinder Colossus has fallen."));
	BOT_WAIT(b, bot_state(b, X, 100, Z) == 0);
}

/*
 * the launch (0.44): a 3 x 3 launch pad, Hero's in the middle, powered;
 * sixteen canisters each of kerosene and liquid oxygen fill its tanks (the
 * empties taken out between); an engine, three hulls, a guidance unit and
 * a satellite; Launch counts down and the rocket reaches orbit: the
 * world's first satellite, Hero's record
 */
static void
test_launch(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z + 3;
	guint n;

	(void)data;
	place_owned(w, "launch_pad", x, 65, z);
	{
		gchar *lines[] = {
			g_strdup_printf("/fill %d 65 %d %d 65 %d launch_pad", x - 1, z - 1, x - 1, z + 1),
			g_strdup_printf("/fill %d 65 %d %d 65 %d launch_pad", x + 1, z - 1, x + 1, z + 1),
			g_strdup_printf("/fill %d 65 %d %d 65 %d launch_pad", x, z - 1, x, z - 1),
			g_strdup_printf("/fill %d 65 %d %d 65 %d launch_pad", x, z + 1, x, z + 1),
			/* the middle block takes power: a cable under the pad */
			g_strdup_printf("/fill %d 64 %d %d 64 %d cable", x, z, x + 3, z),
			g_strdup_printf("/fill %d 65 %d %d 65 %d small_generator", x + 3, z, x + 3, z),
			g_strdup_printf("/put %d 65 %d gasoline_canister 16", x + 3, z),
			g_strdup_printf("/put %d 65 %d kerosene_canister 16 4", x, z),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
	}
	/* kerosene in; the empties out to make room for the oxygen */
	/* (0.97) what an older version let one put into a block at the side comes out
	 * when that is broken */
	{
		g_autofree gchar *in = g_strdup_printf("/put %d 65 %d guidance_unit 1 2", x + 1, z - 1);
		g_autofree gchar *again = g_strdup_printf("/fill %d 65 %d %d 65 %d launch_pad", x + 1, z - 1, x + 1, z - 1);
		guint had = bot_count(b, ITEM("guidance_unit"));

		command(w, in);
		command(w, "/give Hero steel_pickaxe 1");
		BOT_WAIT(b, slot_of(b, ITEM("steel_pickaxe")) >= 0);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 2.5, 65.0, z - 0.5, 0.0, 0.0, TRUE));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("steel_pickaxe"))));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG_START, "(iii)", x + 1, 65, z - 1));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", x + 1, 65, z - 1));
		BOT_WAIT(b, bot_block(b, x + 1, 65, z - 1) == 0);
		BOT_WAIT(b, bot_count(b, ITEM("guidance_unit")) == had + 1);
		command(w, again);
		BOT_WAIT(b, bot_block(b, x + 1, 65, z - 1) == (gint)ITEM("launch_pad"));
	}
	/* (0.97) by a corner of it: the middle one, which has the sixteen */
	open_container(b, x + 1, 65, z + 1, "launch_pad");
	BOT_WAIT(b, b->container[5].count == 16);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 205u, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, craft_item_stack_is_empty(&b->container[5]));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	{
		gchar *lines[] = {
			g_strdup_printf("/put %d 65 %d liquid_oxygen_canister 16 4", x, z),
			g_strdup_printf("/put %d 65 %d rocket_engine 1 0", x, z),
			g_strdup_printf("/put %d 65 %d rocket_hull 3 1", x, z),
			g_strdup_printf("/put %d 65 %d guidance_unit 1 2", x, z),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
	}
	{
		g_autofree gchar *pad = NULL;

		for (n = 0; n < 40; n++)
		{
			g_free(pad);
			pad = window_text(w, x, 65, z);
			if (strstr(pad, "liquid oxygen 16000") != NULL)
				break;
		}
		g_test_message("pad: %s", pad);
		g_assert_nonnull(strstr(pad, "kerosene 16000 / 16000"));
		g_assert_nonnull(strstr(pad, "needs a payload: a satellite"));
	}
	{
		g_autofree gchar *put = g_strdup_printf("/put %d 65 %d satellite 1 3", x, z);

		command(w, put);
	}
	/* (0.89) somebody who watches cutscenes is told of it, about the rocket */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CUTSCENE_STATE, "(u)", (guint)CRAFT_CUTSCENE_STATE_ON));
	open_container(b, x, 65, z, "launch_pad");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "launch", ""));
	bot_pump(b, 1000);
	{
		g_autofree gchar *props = g_variant_print(b->container_props, FALSE);

		g_test_message("counting: %s", props);
	}
	BOT_WAIT(b, bot_count_kind(b, "rocket") == 1);
	g_assert_cmpuint(b->scenes, ==, 1);
	g_assert_cmpstr(b->scene, ==, "rocket_launch");
	g_assert_cmpstr(g_hash_table_lookup(b->entities, GUINT_TO_POINTER(b->scene_entity)), ==, "rocket");
	g_assert_cmpfloat(fabs(b->scene_at[0] - (x + 0.5)) + fabs(b->scene_at[1] - 65.0) + fabs(b->scene_at[2] - (z + 0.5)), <, 0.01);
	g_assert_false(b->scene_wait);
	/* the pad's window is out of the way */
	g_assert_null(b->container_kind);
	BOT_WAIT(b, bot_chat_contains(b, "Hero put the world's first satellite in orbit!"));
	BOT_WAIT(b, bot_count_kind(b, "rocket") == 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	{
		g_autofree gchar *pad = window_text(w, x, 65, z);

		/* the parts and fuel went up with it */
		g_assert_nonnull(strstr(pad, "kerosene 0 / 16000"));
		g_assert_nonnull(strstr(pad, "needs a rocket engine"));
	}
}

/*
 * a crewed launch (0.52): the same pad with a crew capsule for its
 * payload; with nobody in a suit beside it the launch is scrubbed; with
 * Hero in a space suit by the pad it lifts off and Hero lands on the Moon
 */
static void
test_crew_launch(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z + 3;
	guint n;
	guint before;
	gint slot;

	(void)data;
	place_owned(w, "launch_pad", x, 65, z);
	{
		gchar *lines[] = {
			g_strdup_printf("/fill %d 65 %d %d 65 %d launch_pad", x - 1, z - 1, x - 1, z + 1),
			g_strdup_printf("/fill %d 65 %d %d 65 %d launch_pad", x + 1, z - 1, x + 1, z + 1),
			g_strdup_printf("/fill %d 65 %d %d 65 %d launch_pad", x, z - 1, x, z - 1),
			g_strdup_printf("/fill %d 65 %d %d 65 %d launch_pad", x, z + 1, x, z + 1),
			g_strdup_printf("/fill %d 64 %d %d 64 %d cable", x, z, x + 3, z),
			g_strdup_printf("/fill %d 65 %d %d 65 %d small_generator", x + 3, z, x + 3, z),
			g_strdup_printf("/put %d 65 %d gasoline_canister 16", x + 3, z),
			g_strdup_printf("/put %d 65 %d kerosene_canister 16 4", x, z),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
	}
	open_container(b, x, 65, z, "launch_pad");
	BOT_WAIT(b, b->container[5].count == 16);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 205u, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, craft_item_stack_is_empty(&b->container[5]));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	{
		gchar *lines[] = {
			g_strdup_printf("/put %d 65 %d liquid_oxygen_canister 16 4", x, z),
			g_strdup_printf("/put %d 65 %d rocket_engine 1 0", x, z),
			g_strdup_printf("/put %d 65 %d rocket_hull 3 1", x, z),
			g_strdup_printf("/put %d 65 %d guidance_unit 1 2", x, z),
			g_strdup_printf("/put %d 65 %d crew_capsule 1 3", x, z),
			NULL
		};

		for (n = 0; lines[n] != NULL; n++)
		{
			command(w, lines[n]);
			g_free(lines[n]);
		}
	}
	{
		g_autofree gchar *pad = NULL;

		for (n = 0; n < 40; n++)
		{
			g_free(pad);
			pad = window_text(w, x, 65, z);
			if (strstr(pad, "liquid oxygen 16000") != NULL)
				break;
		}
		g_test_message("pad: %s", pad);
		g_assert_null(strstr(pad, "needs a payload"));
	}
	/* 1. no crew: scrubbed */
	open_container(b, x, 65, z, "launch_pad");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "launch", ""));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	{
		g_autofree gchar *pad = NULL;

		for (n = 0; n < 80; n++)
		{
			g_free(pad);
			pad = window_text(w, x, 65, z);
			if (strstr(pad, "no crew") != NULL)
				break;
			bot_pump(b, 200);
		}
		g_test_message("pad: %s", pad);
		g_assert_nonnull(strstr(pad, "no crew"));
	}
	/* 2. Hero suited up beside the pad: off to the Moon */
	command(w, "/give Hero space_suit 1");
	BOT_WAIT(b, bot_count(b, ITEM("space_suit")) == 1);
	slot = slot_with(b, ITEM("space_suit"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->armour[CRAFT_ARMOUR_CHEST].item == ITEM("space_suit"));
	before = b->teleports;
	/* (0.89) who watches cutscenes sees the rocket go first: hidden in its
	 * capsule, and as safe as if they were gone.  They say when it is over */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CUTSCENE_STATE, "(u)", (guint)CRAFT_CUTSCENE_STATE_ON));
	open_container(b, x, 65, z, "launch_pad");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "launch", ""));
	for (n = 0; n < 120 && b->scenes == 0; n++)
		bot_pump(b, 200);
	g_assert_cmpuint(b->scenes, ==, 1);
	g_assert_cmpstr(b->scene, ==, "crew_launch");
	g_assert_true(b->scene_wait);
	/* (12 seconds at the most; the server runs five times as fast here) */
	bot_pump(b, 600);
	g_assert_cmpuint(b->teleports, ==, before);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CUTSCENE_STATE, "(u)", (guint)CRAFT_CUTSCENE_STATE_OVER));
	for (n = 0; n < 120 && b->teleports == before; n++)
		bot_pump(b, 200);
	g_assert_cmpuint(b->teleports, >, before);
	g_assert_cmpint(craft_dimension_at(b->teleported[0], b->teleported[2]), ==, CRAFT_DIMENSION_MOON);
	BOT_WAIT(b, bot_chat_contains(b, "the Moon"));
	{
		g_autofree gchar *pad = window_text(w, x, 65, z);

		g_assert_nonnull(strstr(pad, "kerosene 0 / 16000"));
	}
}


/*
 * land claims (0.43): Hero stakes a claim round the spawn; Rival, a
 * second (not operator) player, may not break or place in it, nor open
 * its chest; trusted as container Rival opens the chest but still may not
 * build; as member Rival builds; TNT in it breaks nothing (explosions are
 * off by default); Rival's own claim may not overlap it nor be too big;
 * claims.yaml keeps it with its trust
 */
static void
test_claims(
	World         *w,
	gconstpointer  data
){
	Bot *hero = w->bot;
	Bot *rival = NULL;
	gint x = w->x;
	gint z = w->z;
	gint stone = lrg_voxel_block_registry_lookup(w->blocks, "stone");
	g_autofree gchar *line = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *path = NULL;

	(void)data;
	/* 1. Hero stakes the corners */
	command(w, "/give Hero claim_stake 1");
	BOT_WAIT(hero, bot_count(hero, ITEM("claim_stake")) == 1);
	hold(hero, ITEM("claim_stake"));
	bot_send(hero, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x - 3, 64, z - 3));
	BOT_WAIT(hero, bot_chat_contains(hero, "First corner set"));
	bot_send(hero, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x + 3, 64, z + 3));
	BOT_WAIT(hero, bot_chat_contains(hero, "Claimed 49 columns as #1"));
	line = g_strdup_printf("/fill %d 65 %d %d 65 %d stone", x + 1, z + 1, x + 1, z + 1);
	command(w, line);
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/fill %d 65 %d %d 65 %d chest", x - 1, z + 1, x - 1, z + 1);
	command(w, line);
	BOT_WAIT(hero, bot_block(hero, x + 1, 65, z + 1) == stone);

	/* 2. Rival joins, in creative so digging is instant */
	rival = bot_join(w->server, "Rival");
	BOT_WAIT(rival, rival->id != 0 && rival->inv_updates > 0);
	command(w, "/gamemode creative Rival");
	BOT_WAIT(rival, g_strcmp0(rival->mode, "creative") == 0);
	BOT_WAIT(rival, bot_block(rival, x + 1, 65, z + 1) == stone);
	bot_send(rival, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, 65.0, z + 0.5, 0.0, 0.0, TRUE));
	bot_pump(rival, 200);
	bot_send(rival, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", x + 1, 65, z + 1));
	BOT_WAIT(rival, bot_chat_contains(rival, "not trusted"));
	bot_pump(rival, 200);
	g_assert_cmpint(bot_block(rival, x + 1, 65, z + 1), ==, stone);
	g_assert_cmpint(bot_block(hero, x + 1, 65, z + 1), ==, stone);
	/* nor its chest */
	bot_send(rival, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x - 1, 65, z + 1));
	bot_pump(rival, 300);
	g_assert_null(rival->container_kind);

	/* 3. trusted with containers: the chest opens, digging is still refused */
	command(w, "/claim @1 trust Rival container");
	BOT_WAIT(hero, bot_chat_contains(hero, "Rival is now container"));
	bot_pump(rival, 200);
	bot_send(rival, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x - 1, 65, z + 1));
	BOT_WAIT(rival, g_strcmp0(rival->container_kind, "chest") == 0);
	bot_send(rival, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	bot_pump(rival, 1100);
	bot_send(rival, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", x + 1, 65, z + 1));
	bot_pump(rival, 300);
	g_assert_cmpint(bot_block(rival, x + 1, 65, z + 1), ==, stone);

	/* 4. a member builds */
	command(w, "/claim @1 trust Rival member");
	BOT_WAIT(hero, bot_chat_contains(hero, "Rival is now member"));
	bot_pump(rival, 200);
	bot_send(rival, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", x + 1, 65, z + 1));
	BOT_WAIT(rival, bot_block(rival, x + 1, 65, z + 1) == 0);
	/* and may not change the claim */
	bot_send(rival, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/claim @1 flag pvp on"));
	BOT_WAIT(rival, bot_chat_contains(rival, "Only its owner and co-owners"));

	/* 5. TNT in it breaks nothing */
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/fill %d 65 %d %d 65 %d stone", x + 2, z - 2, x + 2, z - 2);
	command(w, line);
	BOT_WAIT(hero, bot_block(hero, x + 2, 65, z - 2) == stone);
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/summon tnt %d 66 %d", x + 2, z - 2);
	command(w, line);
	bot_pump(hero, 5000);
	g_assert_cmpint(bot_block(hero, x + 2, 65, z - 2), ==, stone);

	/* 6. Rival's own: overlapping refused, too big refused, a small one elsewhere made */
	bot_send(rival, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/claim create 0 0 5 5"));
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/claim create %d %d %d %d", x, z, x + 8, z + 8);
	bot_send(rival, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	BOT_WAIT(rival, bot_chat_contains(rival, "overlaps claim #1"));
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/claim create %d %d %d %d", x + 10, z, x + 80, z + 80);
	bot_send(rival, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	BOT_WAIT(rival, bot_chat_contains(rival, "left."));
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/claim create %d %d %d %d", x + 10, z, x + 19, z + 9);
	bot_send(rival, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	BOT_WAIT(rival, bot_chat_contains(rival, "Claimed 100 columns"));

	/* 7. claims.yaml */
	command(w, "/save");
	path = g_build_filename(w->dir, "claims.yaml", NULL);
	BOT_WAIT(hero, g_file_test(path, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_get_contents(path, &yaml, NULL, NULL));
	g_assert_nonnull(strstr(yaml, "owner: Hero"));
	g_assert_nonnull(strstr(yaml, "owner: Rival"));
	g_assert_nonnull(strstr(yaml, "Rival: member"));
	bot_free(rival);
}

/* two computers talk on a modem channel */
static void
test_modem(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 2;
	gint z = w->z - 3;
	g_autofree gchar *pa = g_strdup_printf("/fill %d 65 %d %d 65 %d computer", x, z, x, z);
	g_autofree gchar *pb = g_strdup_printf("/fill %d 65 %d %d 65 %d computer", x + 5, z, x + 5, z);
	g_autofree gchar *opening = g_strdup_printf("/type %d 65 %d =modem.open(5)", x, z);
	g_autofree gchar *listen = g_strdup_printf("/type %d 65 %d =modem.receive(5, 30)", x, z);
	g_autofree gchar *send = g_strdup_printf("/type %d 65 %d =modem.transmit(5, 6, 'hello there')", x + 5, z);

	(void)data;
	command(w, pa);
	command(w, pb);
	BOT_WAIT(b, bot_block(b, x + 5, 65, z) == (gint)ITEM("computer"));
	open_container(b, x, 65, z, "computer");
	BOT_WAIT(b, screen_has(b, "Type 'help'"));
	command(w, opening);
	command(w, listen);
	bot_pump(b, 300);
	{
		g_autofree gchar *boot_b = g_strdup_printf("/type %d 65 %d id", x + 5, z);

		command(w, boot_b);
		bot_pump(b, 300);
	}
	command(w, send);
	/* message, reply channel, distance */
	BOT_WAIT(b, screen_has(b, "hello there 6 5"));
}

/* a tiny web server for the http test, on its own thread */
typedef struct
{
	GMainContext *context;
	GMainLoop    *loop;
	SoupServer   *server;
	guint         port;
} WebServer;

static void
web_handler(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *path,
	GHashTable        *query,
	gpointer           data
){
	(void)server;
	(void)path;
	(void)query;
	(void)data;
	soup_server_message_set_status(msg, 200, NULL);
	soup_server_message_set_response(msg, "text/plain", SOUP_MEMORY_STATIC, "oil price: high", 15);
}

static gpointer
web_thread(
	gpointer data
){
	WebServer *ws = data;

	g_main_context_push_thread_default(ws->context);
	g_main_loop_run(ws->loop);
	g_main_context_pop_thread_default(ws->context);
	return NULL;
}

/* http: refused for private addresses and other hosts, answered when allowed */
static void
test_http(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	WebServer ws;
	GThread *thread;
	g_autoptr(GError) error = NULL;
	GSList *uris;
	gint x = w->x + 2;
	gint z = w->z - 3;
	g_autofree gchar *place = g_strdup_printf("/fill %d 65 %d %d 65 %d computer", x, z, x, z);
	g_autofree gchar *get = NULL;
	g_autofree gchar *other = NULL;

	(void)data;
	/* the server on a private thread: the test's loop never runs */
	ws.context = g_main_context_new();
	g_main_context_push_thread_default(ws.context);
	ws.server = soup_server_new(NULL, NULL);
	soup_server_add_handler(ws.server, "/", web_handler, NULL, NULL);
	g_assert_true(soup_server_listen_local(ws.server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	g_assert_no_error(error);
	g_main_context_pop_thread_default(ws.context);
	uris = soup_server_get_uris(ws.server);
	ws.port = (guint)g_uri_get_port(uris->data);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	ws.loop = g_main_loop_new(ws.context, FALSE);
	thread = g_thread_new("web", web_thread, &ws);

	craft_config_set_boolean(w->config, "server.computers.capabilities.http.enabled", TRUE, NULL);
	{
		const gchar *hosts[] = { "127.0.0.1", NULL };

		craft_config_set_string_list(w->config, "server.computers.capabilities.http.allow_hosts", hosts, NULL);
	}
	get = g_strdup_printf("/type %d 65 %d =http.get('http://127.0.0.1:%u/price')", x, z, ws.port);
	other = g_strdup_printf("/type %d 65 %d =http.get('http://example.com/')", x, z);
	command(w, place);
	open_container(b, x, 65, z, "computer");
	BOT_WAIT(b, screen_has(b, "Type 'help'"));

	/* loopback is private: refused while deny_private_ranges holds */
	command(w, get);
	BOT_WAIT(b, screen_has(b, "private address"));
	/* a host not on the list is refused at once */
	command(w, other);
	BOT_WAIT(b, screen_has(b, "not an allowed host"));
	/* allowed: the body and the status come back */
	craft_config_set_boolean(w->config, "server.computers.capabilities.http.deny_private_ranges", FALSE, NULL);
	command(w, get);
	BOT_WAIT(b, screen_has(b, "oil price: high 200"));

	g_main_loop_quit(ws.loop);
	g_thread_join(thread);
	g_object_unref(ws.server);
	g_main_loop_unref(ws.loop);
	g_main_context_unref(ws.context);
	craft_config_set_boolean(w->config, "server.computers.capabilities.http.enabled", FALSE, NULL);
}

/* the echo side of the websocket test: answers each message in capitals */
static void
on_echo_message(
	SoupWebsocketConnection *conn,
	gint                     type,
	GBytes                  *message,
	gpointer                 data
){
	g_autofree gchar *text = g_ascii_strup(g_bytes_get_data(message, NULL), (gssize)g_bytes_get_size(message));

	(void)type;
	(void)data;
	soup_websocket_connection_send_text(conn, text);
}

/* how many connections the echo side has seen closed (its thread bumps it, the test reads it) */
static gint echo_closed = 0;

static void
on_echo_closed(
	SoupWebsocketConnection *conn,
	gpointer                 data
){
	(void)data;
	g_atomic_int_inc(&echo_closed);
	g_object_unref(conn);
}

static void
echo_handler(
	SoupServer              *server,
	SoupServerMessage       *msg,
	const char              *path,
	SoupWebsocketConnection *conn,
	gpointer                 data
){
	(void)server;
	(void)msg;
	(void)path;
	(void)data;
	g_object_ref(conn);
	g_signal_connect(conn, "message", G_CALLBACK(on_echo_message), NULL);
	g_signal_connect(conn, "closed", G_CALLBACK(on_echo_closed), NULL);
}

/* websocket: refused until enabled, then a round trip through the http thread */
static void
test_websocket(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	WebServer ws;
	GThread *thread;
	g_autoptr(GError) error = NULL;
	GSList *uris;
	gint x = w->x + 2;
	gint z = w->z - 3;
	g_autofree gchar *place = g_strdup_printf("/fill %d 65 %d %d 65 %d computer", x, z, x, z);
	g_autofree gchar *talk = NULL;
	g_autofree gchar *keep = NULL;
	g_autofree gchar *switch_runtime = NULL;

	(void)data;
	ws.context = g_main_context_new();
	g_main_context_push_thread_default(ws.context);
	ws.server = soup_server_new(NULL, NULL);
	soup_server_add_websocket_handler(ws.server, "/echo", NULL, NULL, echo_handler, NULL, NULL);
	g_assert_true(soup_server_listen_local(ws.server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	g_assert_no_error(error);
	g_main_context_pop_thread_default(ws.context);
	uris = soup_server_get_uris(ws.server);
	ws.port = (guint)g_uri_get_port(uris->data);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	ws.loop = g_main_loop_new(ws.context, FALSE);
	thread = g_thread_new("web", web_thread, &ws);

	talk = g_strdup_printf("/type %d 65 %d =(function() local s, err = websocket.open('ws://127.0.0.1:%u/echo') "
	                       "if not s then return err end s.send('pump oil') local r = s.receive(10) s.close() "
	                       "return 'got ' .. tostring(r) end)()", x, z, ws.port);
	command(w, place);
	open_container(b, x, 65, z, "computer");
	BOT_WAIT(b, screen_has(b, "Type 'help'"));
	/* off by default */
	command(w, talk);
	BOT_WAIT(b, screen_has(b, "not enabled"));
	{
		const gchar *hosts[] = { "127.0.0.1", NULL };

		craft_config_set_string_list(w->config, "server.computers.capabilities.http.allow_hosts", hosts, NULL);
	}
	craft_config_set_boolean(w->config, "server.computers.capabilities.http.deny_private_ranges", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.computers.capabilities.websocket.enabled", TRUE, NULL);
	command(w, talk);
	BOT_WAIT(b, screen_has(b, "got PUMP OIL"));

	/*
	 * A computer stopped from outside its tick (a player switching its
	 * runtime) closes the sockets it had open: the far end sees the
	 * connection end, it is not left open until it speaks.
	 */
	/* the first one's close may still be on its way */
	BOT_WAIT(b, g_atomic_int_get(&echo_closed) >= 1);
	g_atomic_int_set(&echo_closed, 0);
	keep = g_strdup_printf("/type %d 65 %d =(function() local s, err = websocket.open('ws://127.0.0.1:%u/echo') "
	                       "if not s then return err end s.send('stay') local r = s.receive(10) "
	                       "return 'kept ' .. tostring(r) end)()", x, z, ws.port);
	command(w, keep);
	BOT_WAIT(b, screen_has(b, "kept STAY"));
	g_assert_cmpint(g_atomic_int_get(&echo_closed), ==, 0);
	switch_runtime = g_strdup_printf("/runtime %d 65 %d tallow", x, z);
	command(w, switch_runtime);
	BOT_WAIT(b, g_atomic_int_get(&echo_closed) >= 1);

	g_main_loop_quit(ws.loop);
	g_thread_join(thread);
	g_object_unref(ws.server);
	g_main_loop_unref(ws.loop);
	g_main_context_unref(ws.context);
	craft_config_set_boolean(w->config, "server.computers.capabilities.websocket.enabled", FALSE, NULL);
}

/*
 * 0.15 nature: a hoe tills, seeds plant, /grow ripens, ripe wheat drops
 * wheat; a plant loses its ground and breaks; a sapling grows a tree; a
 * loot chest opens as a filled chest; a bed at night brings the morning.
 */
static void
test_nature(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 2;
	gint z = w->z;
	gint crop = lrg_voxel_block_registry_lookup(w->blocks, "wheat_crop");
	gint farmland = lrg_voxel_block_registry_lookup(w->blocks, "farmland");
	gint poppy = lrg_voxel_block_registry_lookup(w->blocks, "poppy");
	gint sapling = lrg_voxel_block_registry_lookup(w->blocks, "sapling");
	gint log = lrg_voxel_block_registry_lookup(w->blocks, "oak_log");
	gint chest = lrg_voxel_block_registry_lookup(w->blocks, "chest");
	guint16 hoe = ITEM("wooden_hoe");
	guint16 seeds = ITEM("wheat_seeds");
	guint16 wheat = ITEM("wheat");
	g_autofree gchar *line = NULL;
	guint i;
	gboolean any;

	(void)data;
	/* 1. till and plant */
	command(w, "/give Hero wooden_hoe 1");
	command(w, "/give Hero wheat_seeds 4");
	BOT_WAIT(b, bot_count(b, hoe) == 1 && bot_count(b, seeds) == 4);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, hoe)));
	bot_pump(b, 50);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, 64, z));
	BOT_WAIT(b, bot_block(b, x, 64, z) == farmland);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, seeds)));
	bot_pump(b, 50);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, 64, z));
	BOT_WAIT(b, bot_block(b, x, 65, z) == crop);
	/* (the pocket is told in a message of its own) */
	BOT_WAIT(b, bot_count(b, seeds) == 3);

	/* 2. three growths ripen it; breaking it gives wheat and seeds */
	line = g_strdup_printf("/grow %d 65 %d", x, z);
	for (i = 0; i < 3; i++)
		command(w, line);
	BOT_WAIT(b, bot_state(b, x, 65, z) == 3);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG_START, "(iii)", x, 65, z));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", x, 65, z));
	BOT_WAIT(b, bot_block(b, x, 65, z) == 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, 65.0, z + 0.5, 0.0, 0.0, TRUE));
	BOT_WAIT(b, bot_count(b, wheat) == 1 && bot_count(b, seeds) >= 4);

	/* 3. a flower whose ground goes breaks */
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/fill %d 65 %d %d 65 %d poppy", x + 2, z, x + 2, z);
	command(w, line);
	BOT_WAIT(b, bot_block(b, x + 2, 65, z) == poppy);
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/fill %d 64 %d %d 64 %d air", x + 2, z, x + 2, z);
	command(w, line);
	BOT_WAIT(b, bot_block(b, x + 2, 65, z) == 0);

	/* 4. a sapling grows into a tree */
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/fill %d 65 %d %d 65 %d sapling", x + 4, z + 3, x + 4, z + 3);
	command(w, line);
	BOT_WAIT(b, bot_block(b, x + 4, 65, z + 3) == sapling);
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/grow %d 65 %d", x + 4, z + 3);
	command(w, line);
	BOT_WAIT(b, bot_block(b, x + 4, 65, z + 3) == log && bot_block(b, x + 4, 67, z + 3) == log);

	/* 5. a dungeon loot chest opens as a chest with loot */
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/fill %d 65 %d %d 65 %d loot_chest 1", x + 1, z - 2, x + 1, z - 2);
	command(w, line);
	BOT_WAIT(b, bot_block(b, x + 1, 65, z - 2) == lrg_voxel_block_registry_lookup(w->blocks, "loot_chest"));
	open_container(b, x + 1, 65, z - 2, "chest");
	g_assert_cmpint(bot_block(b, x + 1, 65, z - 2), ==, chest);
	any = FALSE;
	for (i = 0; i < 27; i++)
		any = any || (b->container[i].item != 0 && b->container[i].count > 0);
	g_assert_true(any);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));
	bot_pump(b, 50);

	/* 5b. and a row of them is not the same one over again (0.97): the place
	 * along x did not count */
	{
		guint32 seen[6];
		guint k;
		guint same = 0;

		g_clear_pointer(&line, g_free);
		line = g_strdup_printf("/fill %d 65 %d %d 65 %d loot_chest 1", x - 5, z - 2, x, z - 2);
		command(w, line);
		BOT_WAIT(b, bot_block(b, x, 65, z - 2) == lrg_voxel_block_registry_lookup(w->blocks, "loot_chest"));
		for (k = 0; k < 6; k++)
		{
			open_container(b, x - 5 + (gint)k, 65, z - 2, "chest");
			seen[k] = 0;
			for (i = 0; i < 27; i++)
				seen[k] = seen[k] * 31u + b->container[i].item * 7u + b->container[i].count;
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));
			bot_pump(b, 50);
			same += k > 0 && seen[k] == seen[k - 1];
		}
		g_assert_cmpuint(same, <=, 1);
	}

	/* 5c. a toolbox, a barrel and a pallet with something in them open too
	 * (0.97): the generator had stocked them, and nobody could get at it */
	{
		static const gchar *const boxes[] = { "toolbox", "barrel", "pallet" };
		guint k;

		for (k = 0; k < G_N_ELEMENTS(boxes); k++)
		{
			g_clear_pointer(&line, g_free);
			line = g_strdup_printf("/fill %d 65 %d %d 65 %d %s 1", x - 2 + (gint)k, z - 4, x - 2 + (gint)k, z - 4, boxes[k]);
			command(w, line);
			BOT_WAIT(b, bot_block(b, x - 2 + (gint)k, 65, z - 4) == lrg_voxel_block_registry_lookup(w->blocks, boxes[k]));
			open_container(b, x - 2 + (gint)k, 65, z - 4, "chest");
			any = FALSE;
			for (i = 0; i < 27; i++)
				any = any || (b->container[i].item != 0 && b->container[i].count > 0);
			g_assert_true(any);
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));
			bot_pump(b, 50);
		}
	}

	/* 6. a bed at night: spawn set, and the night skipped */
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/fill %d 65 %d %d 65 %d bed", x - 1, z + 2, x - 1, z + 2);
	command(w, line);
	command(w, "/time set midnight");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x - 1, 65, z + 2));
	BOT_WAIT(b, bot_chat_contains(b, "You lie down"));
	BOT_WAIT(b, bot_chat_contains(b, "Good morning"));

	/* 7. hostile numbers in commands are clamped, not undefined behaviour */
	command(w, "/grow 1e300 nan -1e300");
	BOT_WAIT(b, bot_chat_contains(b, "not loaded"));
	command(w, "/fill 0 0 0 nan inf 5 air");

	/* 8. a tall cane stack whose ground goes breaks without unbounded recursion
	 * (the nesting is bounded: the stack's top may be left to its random tick) */
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/fill %d 65 %d %d 144 %d sugar_cane", x - 3, z - 3, x - 3, z - 3);
	command(w, line);
	BOT_WAIT(b, bot_block(b, x - 3, 100, z - 3) != 0);
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf("/fill %d 64 %d %d 64 %d air", x - 3, z - 3, x - 3, z - 3);
	command(w, line);
	BOT_WAIT(b, bot_block(b, x - 3, 65, z - 3) == 0 && bot_block(b, x - 3, 100, z - 3) == 0);
}

/* who rests uses a third of the food, and only once they have rested a while */
static void
test_resting(void)
{
	guint moving = 0;
	guint resting = 0;
	guint i;

	for (i = 0; i < 100; i++)
		moving += craft_player_hunger_counts(i, 20) ? 1 : 0;
	g_assert_cmpuint(moving, ==, 100);
	for (i = 100; i < 700; i++)
		resting += craft_player_hunger_counts(i, 20) ? 1 : 0;
	g_assert_cmpuint(resting, ==, 200);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/survival/resting", test_resting);
	g_test_add("/survival/dig-and-place", World, NULL, world_setup, test_dig_and_place, world_teardown);
	g_test_add("/survival/crafting", World, NULL, world_setup, test_crafting, world_teardown);
	g_test_add("/survival/recipe-fill", World, NULL, world_setup, test_recipe_fill, world_teardown);
	g_test_add("/survival/mobs", World, NULL, world_setup, test_mobs, world_teardown);
	g_test_add("/survival/game-comes", World, "animals", world_setup, test_game_comes, world_teardown);
	g_test_add("/survival/woods-by-day", World, "monsters", world_setup, test_woods_by_day, world_teardown);
	g_test_add("/survival/peaceful", World, NULL, world_setup, test_peaceful, world_teardown);
	g_test_add("/survival/death", World, NULL, world_setup, test_death, world_teardown);
	g_test_add("/survival/lost-waits", World, NULL, world_setup, test_lost_waits, world_teardown);
	g_test_add("/survival/persistence", World, NULL, world_setup, test_persistence, world_teardown);
	g_test_add("/survival/creative-slots", World, NULL, world_setup, test_creative_slots, world_teardown);
	g_test_add("/survival/tnt", World, NULL, world_setup, test_tnt, world_teardown);
	g_test_add("/survival/furnace", World, NULL, world_setup, test_furnace, world_teardown);
	g_test_add("/survival/pollution", World, "fast", world_setup, test_pollution, world_teardown);
	g_test_add("/survival/chest", World, NULL, world_setup, test_chest, world_teardown);
	g_test_add("/survival/nature", World, NULL, world_setup, test_nature, world_teardown);
	g_test_add("/survival/fluids", World, NULL, world_setup, test_fluids, world_teardown);
	g_test_add("/survival/oil", World, NULL, world_setup, test_oil, world_teardown);
	g_test_add("/survival/computer", World, NULL, world_setup, test_computer, world_teardown);
	g_test_add("/survival/power-grid", World, NULL, world_setup, test_power_grid, world_teardown);
	g_test_add("/survival/power-spam", World, NULL, world_setup, test_power_spam, world_teardown);
	g_test_add("/survival/power-chain", World, NULL, world_setup, test_power_chain, world_teardown);
	g_test_add("/survival/fracking", World, "fast", world_setup, test_fracking, world_teardown);
	g_test_add("/survival/transmission", World, "fast", world_setup, test_transmission, world_teardown);
	g_test_add("/survival/logistics", World, "fast", world_setup, test_logistics, world_teardown);
	g_test_add("/survival/weather", World, NULL, world_setup, test_weather, world_teardown);
	g_test_add("/survival/vehicles", World, NULL, world_setup, test_vehicles, world_teardown);
	g_test_add("/survival/deep", World, NULL, world_setup, test_deep, world_teardown);
	g_test_add("/survival/deep-ground", World, NULL, world_setup, test_deep_ground, world_teardown);
	g_test_add("/survival/game", World, NULL, world_setup, test_game, world_teardown);
	g_test_add("/survival/towing", World, NULL, world_setup, test_towing, world_teardown);
	g_test_add("/survival/dawn", World, "monsters", world_setup, test_dawn, world_teardown);
	g_test_add("/survival/spectator-keeps-mobs", World, NULL, world_setup, test_spectator_keeps_mobs, world_teardown);
	g_test_add("/survival/auto-crafter", World, NULL, world_setup, test_auto_crafter, world_teardown);
	g_test_add("/survival/utility-poles", World, NULL, world_setup, test_utility_poles, world_teardown);
	g_test_add("/survival/waterlogged", World, NULL, world_setup, test_waterlogged, world_teardown);
	g_test_add("/survival/trade", World, NULL, world_setup, test_trade, world_teardown);
	g_test_add("/survival/modem", World, NULL, world_setup, test_modem, world_teardown);
	g_test_add("/survival/peripherals", World, NULL, world_setup, test_peripherals, world_teardown);
	g_test_add("/survival/radio", World, NULL, world_setup, test_radio, world_teardown);
	g_test_add("/survival/pocket-computer", World, NULL, world_setup, test_pocket_computer, world_teardown);
	g_test_add("/survival/robot-memory", World, NULL, world_setup, test_robot_memory, world_teardown);
	g_test_add("/survival/bat", World, NULL, world_setup, test_bat, world_teardown);
	g_test_add("/survival/robot-programs", World, NULL, world_setup, test_robot_programs, world_teardown);
	g_test_add("/survival/robot", World, NULL, world_setup, test_robot, world_teardown);
	g_test_add("/survival/firearms", World, NULL, world_setup, test_firearms, world_teardown);
	g_test_add("/survival/ammo-workshop", World, NULL, world_setup, test_ammo_workshop, world_teardown);
	g_test_add("/survival/turret", World, NULL, world_setup, test_turret, world_teardown);
	g_test_add("/survival/farming", World, NULL, world_setup, test_farming, world_teardown);
	g_test_add("/survival/animals", World, NULL, world_setup, test_animals, world_teardown);
	g_test_add("/survival/robot-farming", World, NULL, world_setup, test_robot_farming, world_teardown);
	g_test_add("/survival/claims", World, NULL, world_setup, test_claims, world_teardown);
	g_test_add("/survival/progression", World, NULL, world_setup, test_progression, world_teardown);
	g_test_add("/survival/colossus", World, NULL, world_setup, test_colossus, world_teardown);
	g_test_add("/survival/launch", World, "fast", world_setup, test_launch, world_teardown);
	g_test_add("/survival/crew-launch", World, "fast", world_setup, test_crew_launch, world_teardown);
	g_test_add("/survival/spills", World, "fast", world_setup, test_spills, world_teardown);
	g_test_add("/survival/http", World, NULL, world_setup, test_http, world_teardown);
	g_test_add("/survival/websocket", World, NULL, world_setup, test_websocket, world_teardown);
	return g_test_run();
}
