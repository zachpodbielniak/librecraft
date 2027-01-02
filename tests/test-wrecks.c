/* test-wrecks.c - cars left in the street (0.120)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A wreck lies four cells long and two wide whichever way it looks, and any
 * of its cells finds it.  The heaps of cubes generators place and older
 * worlds have become wrecks when they are loaded, with what was in them;
 * one somebody took a piece of does not.  A wreck is searched from its back,
 * siphoned until its tank is dry and taken apart as one thing.  What stands
 * at the line's stops is painted on every side.
 */

#include "librecraft.h"
#include "craft-test-bot.h"

#include <math.h>
#include <string.h>

typedef struct
{
	gchar                 *dir;
	CraftConfig           *config;
	CraftServer           *server;
	Bot                   *bot;
	LrgVoxelBlockRegistry *reg;
	CraftItemRegistry     *items;
	CraftWreckBlocks       wreck;
} World;

#define ITEM(name) craft_item_registry_lookup(w->items, (name))
#define BLOCK(name) lrg_voxel_block_registry_lookup(w->reg, (name))

static void G_GNUC_PRINTF(2, 3)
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
	const gchar *const *how = data;   /* generator, mode, seed */
	g_autoptr(GError) error = NULL;

	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", how[0], NULL);
	craft_config_set_string(w->config, "server.world.mode", how[1], NULL);
	craft_config_set_string(w->config, "server.world.seed", how[2], NULL);
	craft_config_set_string(w->config, "server.gameplay.difficulty", "peaceful", NULL);
	craft_config_set_boolean(w->config, "server.gameplay.weather", FALSE, NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 4, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	w->reg = craft_blocks_load(NULL, &error);
	g_assert_no_error(error);
	w->items = craft_item_registry_load(w->reg, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(craft_wreck_blocks_init(&w->wreck, w->reg));
	start(w);
}

static void
teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	stop(w);
	g_clear_object(&w->items);
	g_clear_object(&w->reg);
	g_clear_object(&w->config);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

/* 1. how it lies: 14 cells, none twice, and each finds the whole, also just
 * after it was emptied and with another wreck right beside it */
static void
test_lies(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, &error);
	CraftWreckBlocks wreck;
	guint facing;
	guint side;

	g_assert_no_error(error);
	g_assert_true(craft_wreck_blocks_init(&wreck, reg));
	for (facing = 0; facing < 4; facing++)
		for (side = 0; side < 2; side++)
		{
			g_autoptr(LrgVoxelWorld) world = lrg_voxel_world_new();
			CraftWreckCell c[CRAFT_WRECK_CELLS];
			guint i;
			guint j;
			gint at[3];
			gint k;
			/* the next one stands two beside it, as in a car park */
			gint ox = (facing % 2 == 0) ? 2 : 0;
			gint oz = (facing % 2 == 0) ? 0 : 2;

			craft_wreck_lay(&wreck, wreck.looks[3], facing, side, c);
			g_assert_cmpint(c[0].dx, ==, 0);
			g_assert_cmpint(c[0].dy, ==, 0);
			g_assert_cmpint(c[0].dz, ==, 0);
			g_assert_cmpuint(c[0].id, ==, wreck.looks[3]);
			g_assert_cmpuint(c[CRAFT_WRECK_CELLS - 1].id, ==, wreck.trunk);
			for (k = 0; k < 2; k++)
				for (i = 0; i < CRAFT_WRECK_CELLS; i++)
				{
					g_assert_cmpuint(lrg_voxel_world_get_voxel(world, 10 + k * ox + c[i].dx, 5 + c[i].dy, 10 + k * oz + c[i].dz), ==, 0);
					lrg_voxel_world_set_voxel_full(world, 10 + k * ox + c[i].dx, 5 + c[i].dy, 10 + k * oz + c[i].dz, c[i].id, c[i].state);
				}
			for (i = 1; i < CRAFT_WRECK_CELLS; i++)
				for (j = 0; j < 2; j++)
				{
					gint x = 10 + c[i].dx;
					gint y = 5 + c[i].dy;
					gint z = 10 + c[i].dz;

					/* the second time the cell is empty */
					if (j == 1)
						lrg_voxel_world_set_voxel(world, x, y, z, LRG_VOXEL_AIR);
					g_assert_true(craft_wreck_find(&wreck, world, x, y, z, c[i].id, at));
					g_assert_cmpint(at[0], ==, 10);
					g_assert_cmpint(at[1], ==, 5);
					g_assert_cmpint(at[2], ==, 10);
					lrg_voxel_world_set_voxel_full(world, x, y, z, c[i].id, c[i].state);
				}
			/* its own block gone: the rest still says how it lay */
			g_assert_cmpint(craft_wreck_facing_gone(&wreck, world, 40, 5, 40), ==, -1);
			lrg_voxel_world_set_voxel(world, 10, 5, 10, LRG_VOXEL_AIR);
			g_assert_cmpint(craft_wreck_facing_gone(&wreck, world, 10, 5, 10), ==, (gint)facing);
			g_assert_false(craft_wreck_find(&wreck, world, 10 + c[1].dx, 5, 10 + c[1].dz, c[1].id, at));
		}
}

/* the cells of a wreck's kind in what the bot has been sent */
static guint
count_of(
	World   *w,
	guint16  id
){
	GHashTableIter iter;
	gpointer v;
	guint n = 0;

	g_hash_table_iter_init(&iter, w->bot->chunks);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		n += lrg_voxel_chunk_count_id(v, id);
	return n;
}

static guint
count_looks(
	World *w
){
	guint n = 0;
	guint i;

	for (i = 0; i < CRAFT_WRECK_LOOKS; i++)
		n += count_of(w, w->wreck.looks[i]);
	return n;
}

/* the first free cell over the ground: one comes into the world a little above it */
static gint
ground(
	World *w
){
	gint x = (gint)floor(w->bot->spawn[0]);
	gint y = (gint)floor(w->bot->spawn[1]);
	gint z = (gint)floor(w->bot->spawn[2]);

	while (bot_block(w->bot, x, y - 1, z) == LRG_VOXEL_AIR)
		y--;
	return y;
}

/* places the heap of cubes that was a car until 0.119 */
static void
old_heap(
	World       *w,
	gint         x,
	gint         y,
	gint         z,
	gboolean     along_x,
	const gchar *body,
	guint        table
){
	gint ex = along_x ? 3 : 1;
	gint ez = along_x ? 1 : 3;

	commandf(w, "/fill %d %d %d %d %d %d %s", x, y, z, x + ex, y + 1, z + ez, body);
	commandf(w, "/fill %d %d %d %d %d %d car_tyre", x, y, z, along_x ? x : x + 1, y, along_x ? z + 1 : z);
	commandf(w, "/fill %d %d %d %d %d %d car_tyre", along_x ? x + 3 : x, y, along_x ? z : z + 3, x + ex, y, z + ez);
	commandf(w, "/fill %d %d %d %d %d %d glass", along_x ? x + 1 : x, y + 1, along_x ? z : z + 1, along_x ? x + 2 : x + 1, y + 1, along_x ? z + 1 : z + 2);
	commandf(w, "/fill %d %d %d %d %d %d car_trunk %u", along_x ? x + 3 : x, y + 1, along_x ? z : z + 3, along_x ? x + 3 : x, y + 1, along_x ? z : z + 3, table);
}

/* checks that a wreck looks from (x, y, z) to @facing, all of it, and that nothing of a heap is left */
static void
assert_wreck(
	World *w,
	gint   x,
	gint   y,
	gint   z,
	guint  facing,
	guint  trunk_side
){
	CraftWreckCell c[CRAFT_WRECK_CELLS];
	guint i;

	g_assert_true(craft_wreck_is_look(&w->wreck, (guint16)bot_block(w->bot, x, y, z)));
	craft_wreck_lay(&w->wreck, (guint16)bot_block(w->bot, x, y, z), facing, trunk_side, c);
	for (i = 0; i < CRAFT_WRECK_CELLS; i++)
	{
		g_assert_cmpint(bot_block(w->bot, x + c[i].dx, y + c[i].dy, z + c[i].dz), ==, c[i].id);
		g_assert_cmpint((bot_state(w->bot, x + c[i].dx, y + c[i].dy, z + c[i].dz) >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3, ==, facing);
	}
	for (i = 0; i < 2; i++)
		g_assert_cmpint(bot_block(w->bot, x + c[i].dx, y + 1, z + c[i].dz), ==, LRG_VOXEL_AIR);
}

static guint
trunk_holds(
	World   *w,
	guint16  item
){
	guint n = 0;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(w->bot->container); i++)
		if (w->bot->container[i].item == item)
			n += w->bot->container[i].count;
	return n;
}

/* 2. a world from before: its heaps are wrecks when it is opened again, with
 * what was in the trunk, across a chunk's border too; a picked one stays */
static void
test_older_world(
	World         *w,
	gconstpointer  data
){
	gint bx = ((gint)floor(w->bot->spawn[0]) & ~31) + 30;   /* two of its four cells in the next chunk */
	gint bz = ((gint)floor(w->bot->spawn[2]) & ~31) + 30;
	gint y = ground(w);
	guint i;

	(void)data;
	commandf(w, "/gamemode creative");
	commandf(w, "/tp %d %d %d", bx, y + 6, bz - 6);
	old_heap(w, bx, y, bz - 20, TRUE, "car_body_red", 0);
	old_heap(w, bx - 10, y, bz, FALSE, "car_body_rust", 23);
	old_heap(w, bx - 20, y, bz - 20, TRUE, "car_body_red", 0);
	commandf(w, "/fill %d %d %d %d %d %d air", bx - 19, y + 1, bz - 20, bx - 19, y + 1, bz - 20);
	g_assert_cmpuint(count_looks(w), ==, 0);
	/* something of one's own in the first trunk */
	commandf(w, "/gamemode survival");
	commandf(w, "/tp %d.5 %d %d.5", bx + 5, y, bz - 20);
	commandf(w, "/give Hero iron_ingot 7");
	BOT_WAIT(w->bot, bot_count(w->bot, ITEM("iron_ingot")) == 7);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", bx + 3, y + 1, bz - 20));
	BOT_WAIT(w->bot, w->bot->container_kind != NULL);
	for (i = 0; i < 36 && w->bot->inv[i].item != ITEM("iron_ingot"); i++)
		;
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", i, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(w->bot, bot_count(w->bot, ITEM("iron_ingot")) == 0);
	stop(w);

	start(w);
	BOT_WAIT(w->bot, bot_block(w->bot, bx + 3, y, bz - 20) > 0 && bot_block(w->bot, bx - 10, y, bz + 3) > 0 && bot_block(w->bot, bx - 20, y, bz - 20) > 0);
	bot_pump(w->bot, 400);
	/* one that lies along X looks west, and its own block is the southern of the front two */
	assert_wreck(w, bx, y, bz - 19, 3, 1);
	assert_wreck(w, bx - 10, y, bz, 0, 0);
	g_assert_cmpuint(count_looks(w), ==, 2);
	/* (what it is filled with the first time came along, and no other cell has any) */
	g_assert_cmpint(bot_state(w->bot, bx - 10, y + 1, bz + 3) & 0xff, ==, 23);
	g_assert_cmpint(bot_state(w->bot, bx - 9, y + 1, bz + 3) & 0xff, ==, 0);
	/* somebody took a window out of that one: it is theirs now */
	g_assert_cmpint(bot_block(w->bot, bx - 20, y, bz - 20), ==, BLOCK("car_tyre"));
	/* the boot, by the corner that holds nothing */
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", bx + 3, y, bz - 19));
	BOT_WAIT(w->bot, w->bot->container_kind != NULL && trunk_holds(w, ITEM("iron_ingot")) == 7);

	/* and it stays so: the third time nothing is made of it again */
	stop(w);
	start(w);
	BOT_WAIT(w->bot, bot_block(w->bot, bx + 3, y, bz - 20) > 0);
	bot_pump(w->bot, 300);
	assert_wreck(w, bx, y, bz - 19, 3, 1);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", bx + 3, y, bz - 20));
	BOT_WAIT(w->bot, w->bot->container_kind != NULL && trunk_holds(w, ITEM("iron_ingot")) == 7);
}

/* 3. a new world's streets: no heap is left whole, and there are wrecks */
static void
test_streets(
	World         *w,
	gconstpointer  data
){
	GHashTableIter iter;
	gpointer v;
	guint tyres = 0;

	(void)data;
	BOT_WAIT(w->bot, count_looks(w) >= 3);
	bot_pump(w->bot, 2500);
	g_hash_table_iter_init(&iter, w->bot->chunks);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		tyres += lrg_voxel_chunk_count_id(v, BLOCK("car_tyre"));
	/* (one may still reach into ground that is not loaded: its four) */
	g_assert_cmpuint(tyres, <=, 8);
	g_assert_cmpuint(count_of(w, w->wreck.trunk), >=, count_looks(w) - 2);
}

/* 4. taken apart as one thing, and its worth falls once; what was in it too */
static void
test_apart(
	World         *w,
	gconstpointer  data
){
	static const gint hit[][3] = { { 0, 0, 0 }, { 1, 1, 1 }, { 0, 1, 3 }, { 1, 0, 2 } };
	gint x = (gint)floor(w->bot->spawn[0]) + 3;
	gint y = ground(w);
	gint z = (gint)floor(w->bot->spawn[2]);
	guint k;

	(void)data;
	for (k = 0; k < G_N_ELEMENTS(hit); k++)
	{
		gint h[3] = { x + hit[k][0], y + hit[k][1], z + hit[k][2] };
		guint i;
		guint iron = 0;
		guint held = bot_count(w->bot, ITEM("iron_ingot"));
		guint steel = bot_count(w->bot, ITEM("steel_ingot"));

		commandf(w, "/gamemode creative");
		commandf(w, "/tp %d.5 %d %d.5", x, y, z - 2);
		/* it looks at who places it: this one stands south of nobody, north of it */
		commandf(w, "/fill %d %d %d %d %d %d air", x - 1, y, z - 1, x + 3, y + 2, z + 5);
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, (gdouble)y, z - 1.5, 180.0, -20.0, TRUE));
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, y, z, w->wreck.looks[k]));
		BOT_WAIT(w->bot, bot_block(w->bot, x, y + 1, z + 3) == w->wreck.trunk || bot_block(w->bot, x + 1, y + 1, z + 3) == w->wreck.trunk);
		bot_pump(w->bot, 150);
		assert_wreck(w, x, y, z, 0, 0);
		commandf(w, "/gamemode survival");
		commandf(w, "/tp %d.5 %d %d.5", x + 3, y, z + 1);
		g_ptr_array_set_size(w->bot->chat, 0);
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_DIG_START, "(iii)", h[0], h[1], h[2]));
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", h[0], h[1], h[2]));
		BOT_WAIT(w->bot, bot_block(w->bot, h[0], h[1], h[2]) == LRG_VOXEL_AIR);
		BOT_WAIT(w->bot, count_looks(w) == 0 && count_of(w, w->wreck.body) + count_of(w, w->wreck.tail) + count_of(w, w->wreck.cabin) +
		                 count_of(w, w->wreck.boot) + count_of(w, w->wreck.trunk) == 0);
		/* two ingots, never fourteen times that */
		commandf(w, "/tp %.1f %d %.1f", h[0] + 0.5, y, h[2] + 0.5);
		for (i = 0; i < 40 && iron < 2; i++)
		{
			bot_pump(w->bot, 100);
			iron = bot_count(w->bot, ITEM("iron_ingot")) - held;
		}
		bot_pump(w->bot, 700);
		iron = bot_count(w->bot, ITEM("iron_ingot")) - held;
		g_assert_cmpuint(iron, ==, 2);
		/* (0.134) and steel out of three in four of them */
		g_assert_cmpuint(bot_count(w->bot, ITEM("steel_ingot")) - steel, <=, 1);
	}
}

/* 5. no room, no car; and no part of one alone */
static void
test_room(
	World         *w,
	gconstpointer  data
){
	gint x = (gint)floor(w->bot->spawn[0]) + 3;
	gint y = ground(w);
	gint z = (gint)floor(w->bot->spawn[2]);

	(void)data;
	commandf(w, "/gamemode creative");
	commandf(w, "/fill %d %d %d %d %d %d stone", x + 1, y + 1, z + 2, x + 1, y + 1, z + 2);
	commandf(w, "/tp %d.5 %d %d.5", x, y, z - 2);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, (gdouble)y, z - 1.5, 180.0, -20.0, TRUE));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, y, z, w->wreck.looks[0]));
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "four blocks long and two wide"));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, y, z, w->wreck.body));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, y, z, w->wreck.trunk));
	bot_pump(w->bot, 400);
	g_assert_cmpint(bot_block(w->bot, x, y, z), ==, LRG_VOXEL_AIR);
}

static guint
fuel_of(
	World *w
){
	guint n = 0;
	guint i;

	for (i = 0; i < 36; i++)
		if (w->bot->inv[i].item == ITEM("jerry_can"))
			n += w->bot->inv[i].data & 0xffffffu;
	return n;
}

/* 6. one tank, whichever part the hose is put to: 4 to 30 litres and then it is dry */
static void
test_siphon(
	World         *w,
	gconstpointer  data
){
	gint x = (gint)floor(w->bot->spawn[0]) + 3;
	gint y = ground(w);
	gint z = (gint)floor(w->bot->spawn[2]);
	guint i;
	guint got;

	(void)data;
	commandf(w, "/gamemode creative");
	commandf(w, "/tp %d.5 %d %d.5", x, y, z - 2);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, (gdouble)y, z - 1.5, 180.0, -20.0, TRUE));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, y, z, w->wreck.looks[1]));
	BOT_WAIT(w->bot, count_of(w, w->wreck.trunk) == 1);
	commandf(w, "/gamemode survival");
	commandf(w, "/give Hero siphon_hose 1");
	commandf(w, "/give Hero jerry_can 1");
	commandf(w, "/give Hero jerry_can 1");
	BOT_WAIT(w->bot, bot_count(w->bot, ITEM("siphon_hose")) == 1 && bot_count(w->bot, ITEM("jerry_can")) == 2);
	for (i = 0; i < 9 && w->bot->inv[i].item != ITEM("siphon_hose"); i++)
		;
	g_assert_cmpuint(i, <, 9);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	/* at its side, then from the front */
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x - 1.5, (gdouble)y, z + 1.5, -90.0, -25.0, TRUE));
	for (i = 0; i < 6 && !bot_chat_contains(w->bot, "dry"); i++)
	{
		if (i == 1)
			bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, (gdouble)y, z - 1.5, 180.0, -25.0, TRUE));
		bot_pump(w->bot, 200);
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
		bot_pump(w->bot, 300);
	}
	g_assert_true(bot_chat_contains(w->bot, "You siphon"));
	g_assert_true(bot_chat_contains(w->bot, "dry"));
	got = fuel_of(w);
	g_assert_cmpuint(got, >=, 4000);
	g_assert_cmpuint(got, <=, 30000);
	g_assert_cmpuint(got % 1000, ==, 0);
}

/* 7. at the line's stops: wagons painted all round, a row of barriers along the row */
static void
test_stops(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftWorldGenerator) gen = craft_world_generator_new(w->reg, "mainline3", craft_world_seed_from_string("55"), -256, 511, &error);
	gint yard[3] = { 0, 0, 0 };
	gint wall[3] = { 0, 0, 0 };
	gint ci;
	guint n = 0;
	gint z;

	(void)data;
	g_assert_no_error(error);
	for (ci = 1; ci < 60; ci++)
	{
		CraftLineStop s;

		if (!craft_world_generator_line_stop(gen, ci * 1024, 0, 0, &s))
			continue;
		if (g_strcmp0(s.site, "freight_yard") == 0 && yard[0] == 0)
		{
			yard[0] = s.x;
			yard[1] = s.y;
			yard[2] = s.z;
		}
		if (g_strcmp0(s.site, "barricade") == 0 && wall[0] == 0)
		{
			wall[0] = s.x;
			wall[1] = s.y;
			wall[2] = s.z;
		}
	}
	g_assert_cmpint(yard[0], !=, 0);
	g_assert_cmpint(wall[0], !=, 0);
	commandf(w, "/gamemode spectator");
	commandf(w, "/tp %d %d %d", yard[0], yard[1] + 10, yard[2] + 45);
	BOT_WAIT(w->bot, count_of(w, BLOCK("container_red")) > 20 && count_of(w, BLOCK("container_green")) > 20);
	bot_pump(w->bot, 1500);
	g_assert_cmpuint(count_of(w, BLOCK("car_wall_red")), ==, 0);
	g_assert_cmpuint(count_of(w, BLOCK("car_wall_steel")), ==, 0);
	commandf(w, "/tp %d %d %d", wall[0], wall[1] + 10, wall[2]);
	BOT_WAIT(w->bot, bot_block(w->bot, wall[0] + 2, wall[1] + 1, wall[2]) > 0);
	bot_pump(w->bot, 500);
	for (z = -8; z <= 8; z++)
		if (bot_block(w->bot, wall[0] + 2, wall[1] + 1, wall[2] + z) == BLOCK("jersey_barrier"))
			n += ((bot_state(w->bot, wall[0] + 2, wall[1] + 1, wall[2] + z) >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 1) ? 1 : 0;
	/* (one cut off by a chunk's border may keep its way) */
	g_assert_cmpuint(n, >=, 14);
}

int
main(
	int    argc,
	char **argv
){
	static const gchar *const flat[] = { "flat", "survival", "librecraft" };
	static const gchar *const city[] = { "mode", "zombie-survival", "7" };
	static const gchar *const line[] = { "mode", "zombie-train", "55" };

	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/wrecks/lies", test_lies);
	g_test_add("/wrecks/older-world", World, flat, setup, test_older_world, teardown);
	g_test_add("/wrecks/streets", World, city, setup, test_streets, teardown);
	g_test_add("/wrecks/apart", World, flat, setup, test_apart, teardown);
	g_test_add("/wrecks/room", World, flat, setup, test_room, teardown);
	g_test_add("/wrecks/siphon", World, flat, setup, test_siphon, teardown);
	g_test_add("/wrecks/stops", World, line, setup, test_stops, teardown);
	return g_test_run();
}
