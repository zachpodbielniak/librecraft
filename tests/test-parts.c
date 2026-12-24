/* test-parts.c - blocks two cells high (0.82): placed whole, dug whole for
 * one item from either half, doors that open together and not with the door
 * on top of them, and the lone halves of towns and older worlds completed
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-test-bot.h"
#include "server/craft-server-private.h"

#include <math.h>

typedef struct
{
	gchar                 *dir;
	CraftConfig           *config;
	CraftServer           *server;
	CraftItemRegistry     *items;
	LrgVoxelBlockRegistry *blocks;
	Bot                   *bot;
	gint                   x;
	gint                   z;
} World;

#define BLOCK(name) lrg_voxel_block_registry_lookup(w->blocks, (name))
#define ITEM(name)  craft_item_registry_lookup(w->items, (name))
#define AT(dx, y)   bot_block(w->bot, w->x + (dx), (y), w->z)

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
	BOT_WAIT(w->bot, AT(1, 64) > 0);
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
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->blocks);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

static void
command(
	World       *w,
	const gchar *line
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 150);
}

static guint
carried(
	World   *w,
	guint16  item
){
	guint n = 0;
	guint i;

	for (i = 0; i < 36; i++)
		if (w->bot->inv[i].item == item)
			n += w->bot->inv[i].count;
	return n;
}

static void
place(
	World       *w,
	gint         dx,
	gint         y,
	const gchar *name
){
	guint i;

	/* what is placed must be in the hand */
	for (i = 0; i < 9; i++)
		if (w->bot->inv[i].item == ITEM(name) && w->bot->inv[i].count > 0)
			break;
	g_assert_cmpuint(i, <, 9);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + dx, y, w->z, BLOCK(name)));
	bot_pump(w->bot, 150);
}

static void
dig(
	World *w,
	gint   dx,
	gint   y,
	guint  ms
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_DIG_START, "(iii)", w->x + dx, y, w->z));
	bot_pump(w->bot, ms);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", w->x + dx, y, w->z));
	bot_pump(w->bot, 200);
}

/* one item in, both halves up; dug by either half, both gone, one item out */
static void
test_whole(
	World         *w,
	gconstpointer  data
){
	static const gchar *const names[] = { "fridge", "locker", "door" };
	guint i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		g_autofree gchar *give = g_strdup_printf("/give Hero %s 1", names[i]);
		g_autofree gchar *top = g_strcmp0(names[i], "door") == 0 ? g_strdup("door") : g_strconcat(names[i], "_top", NULL);
		gint half;

		command(w, give);
		for (half = 1; half >= 0; half--)
		{
			g_assert_cmpuint(carried(w, ITEM(names[i])), ==, 1);
			place(w, 1, 65, names[i]);
			g_assert_cmpuint(AT(1, 65), ==, BLOCK(names[i]));
			g_assert_cmpuint(AT(1, 66), ==, BLOCK(top));
			g_assert_cmpuint(carried(w, ITEM(names[i])), ==, 0);
			dig(w, 1, 65 + half, 2600);
			g_assert_cmpuint(AT(1, 65), ==, LRG_VOXEL_AIR);
			g_assert_cmpuint(AT(1, 66), ==, LRG_VOXEL_AIR);
			BOT_WAIT(w->bot, carried(w, ITEM(names[i])) > 0);
			bot_pump(w->bot, 400);
			g_assert_cmpuint(carried(w, ITEM(names[i])), ==, 1);
			g_assert_cmpuint(carried(w, ITEM(top)), ==, carried(w, ITEM(names[i])) * (g_strcmp0(top, names[i]) == 0 ? 1u : 0u));
		}
	}
}

/* no room above: refused, nothing spent; a top half alone is refused too */
static void
test_no_room(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *lid = g_strdup_printf("/fill %d 66 %d %d 66 %d stone", w->x + 1, w->z, w->x + 1, w->z);

	(void)data;
	command(w, lid);
	command(w, "/give Hero fridge 1");
	place(w, 1, 65, "fridge");
	g_assert_cmpuint(AT(1, 65), ==, LRG_VOXEL_AIR);
	g_assert_cmpuint(AT(1, 66), ==, BLOCK("stone"));
	g_assert_cmpuint(carried(w, ITEM("fridge")), ==, 1);
	command(w, "/give Hero fridge_top 1");
	place(w, 1, 65, "fridge_top");
	g_assert_cmpuint(AT(1, 65), ==, LRG_VOXEL_AIR);
	command(w, "/give Hero door_upper 1");
	place(w, 1, 65, "door_upper");
	g_assert_cmpuint(AT(1, 65), ==, LRG_VOXEL_AIR);
}

/* two doors, one on the other: each opens, and breaks, by itself */
static void
test_door_column(
	World         *w,
	gconstpointer  data
){
	(void)data;
	command(w, "/give Hero door 2");
	place(w, 1, 65, "door");
	place(w, 1, 67, "door");
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", w->x + 1, 66, w->z));
	bot_pump(w->bot, 200);
	g_assert_cmpuint(AT(1, 65), ==, BLOCK("door_open"));
	g_assert_cmpuint(AT(1, 66), ==, BLOCK("door_open"));
	g_assert_cmpuint(AT(1, 67), ==, BLOCK("door"));
	g_assert_cmpuint(AT(1, 68), ==, BLOCK("door"));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", w->x + 1, 65, w->z));
	bot_pump(w->bot, 200);
	dig(w, 1, 66, 2600);
	g_assert_cmpuint(AT(1, 65), ==, LRG_VOXEL_AIR);
	g_assert_cmpuint(AT(1, 66), ==, LRG_VOXEL_AIR);
	g_assert_cmpuint(AT(1, 67), ==, BLOCK("door"));
	g_assert_cmpuint(AT(1, 68), ==, BLOCK("door"));
}

/* what generators and older worlds left: completed once, facing kept, the
 * loot byte left below, nothing pushed into a ceiling or onto stacked shelves */
static void
test_complete(void)
{
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftParts) parts = craft_parts_new(reg);
	g_autoptr(LrgVoxelChunk) c = lrg_voxel_chunk_new();
	guint16 fridge = lrg_voxel_block_registry_lookup(reg, "fridge");
	guint16 fridge_top = lrg_voxel_block_registry_lookup(reg, "fridge_top");
	guint16 shelf = lrg_voxel_block_registry_lookup(reg, "food_shelf");
	guint16 door = lrg_voxel_block_registry_lookup(reg, "door");
	guint16 stone = lrg_voxel_block_registry_lookup(reg, "stone");

	g_assert_cmpuint(fridge_top, !=, LRG_VOXEL_AIR);
	lrg_voxel_chunk_set_full(c, 1, 4, 1, fridge, 0x0209);
	lrg_voxel_chunk_set_full(c, 2, 4, 1, fridge, 0);
	lrg_voxel_chunk_set(c, 2, 5, 1, stone);
	lrg_voxel_chunk_set(c, 3, 4, 1, shelf);
	lrg_voxel_chunk_set(c, 3, 5, 1, shelf);
	lrg_voxel_chunk_set(c, 4, 3, 1, stone);
	lrg_voxel_chunk_set_full(c, 4, 4, 1, door, 0x0100);
	lrg_voxel_chunk_set(c, 5, 3, 1, stone);
	lrg_voxel_chunk_set_full(c, 5, 4, 1, door, 0x0300);
	lrg_voxel_chunk_set_full(c, 5, 5, 1, door, 0x0300);
	lrg_voxel_chunk_set(c, 6, LRG_VOXEL_CHUNK_SIZE - 1, 1, fridge);

	g_assert_cmpuint(craft_parts_complete_chunk(parts, c), ==, 2);
	g_assert_cmpuint(lrg_voxel_chunk_get(c, 1, 5, 1), ==, fridge_top);
	g_assert_cmphex(lrg_voxel_chunk_get_state(c, 1, 5, 1), ==, 0x0200);
	g_assert_cmphex(lrg_voxel_chunk_get_state(c, 1, 4, 1), ==, 0x0209);
	g_assert_cmpuint(lrg_voxel_chunk_get(c, 2, 5, 1), ==, stone);
	g_assert_cmpuint(lrg_voxel_chunk_get(c, 3, 6, 1), ==, LRG_VOXEL_AIR);
	g_assert_cmpuint(lrg_voxel_chunk_get(c, 4, 5, 1), ==, door);
	g_assert_cmphex(lrg_voxel_chunk_get_state(c, 4, 5, 1), ==, 0x0100 | CRAFT_DOOR_STATE_UPPER);
	/* a door whole since 0.56 only learns which half is which */
	g_assert_cmpuint(lrg_voxel_chunk_get(c, 5, 6, 1), ==, LRG_VOXEL_AIR);
	g_assert_cmphex(lrg_voxel_chunk_get_state(c, 5, 4, 1), ==, 0x0300);
	g_assert_cmphex(lrg_voxel_chunk_get_state(c, 5, 5, 1), ==, 0x0300 | CRAFT_DOOR_STATE_UPPER);
	/* again: nothing more to do */
	g_assert_cmpuint(craft_parts_complete_chunk(parts, c), ==, 0);
}

/* no upper half is ever a full cube, and none is missing its lower one */
static void
test_table(void)
{
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftParts) parts = craft_parts_new(reg);
	static const gchar *const tall[] = { "door", "reinforced_door", "airlock_door", "vending_machine", "bank_terminal",
	                                     "fridge", "locker", "food_shelf", "snack_shelf", "gun_rack", "fuel_pump", "supply_locker" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(tall); i++)
	{
		guint16 id = lrg_voxel_block_registry_lookup(reg, tall[i]);
		guint16 up = craft_parts_upper(parts, id);

		g_test_message("%s", tall[i]);
		g_assert_cmpuint(up, !=, LRG_VOXEL_AIR);
		g_assert_cmpuint(craft_parts_lower(parts, up), ==, id);
		g_assert_cmpint(lrg_voxel_block_registry_get_shape(reg, id), ==, LRG_VOXEL_SHAPE_BOXES);
		g_assert_cmpint(lrg_voxel_block_registry_get_shape(reg, up), ==, LRG_VOXEL_SHAPE_BOXES);
	}
}

/* test_bed_lengthened:
 * An older world's bed of one block gets its foot beside it, away from the
 * wall and never before a door; where there is no room it stays a cot. */
static void
test_bed_lengthened(void)
{
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftParts) parts = craft_parts_new(reg);
	g_autoptr(LrgVoxelChunk) c = lrg_voxel_chunk_new();
	g_autoptr(LrgVoxelChunk) tight = lrg_voxel_chunk_new();
	guint16 bed;
	guint16 stone;
	guint x;
	guint z;

	bed = lrg_voxel_block_registry_lookup(reg, "bed");
	stone = lrg_voxel_block_registry_lookup(reg, "stone");
	for (x = 0; x < 32; x++)
		for (z = 0; z < 32; z++)
		{
			lrg_voxel_chunk_set(c, x, 3, z, stone);
			lrg_voxel_chunk_set(tight, x, 3, z, stone);
			lrg_voxel_chunk_set(tight, x, 4, z, stone);
		}
	/* a wall to its east: the foot goes west */
	lrg_voxel_chunk_set(c, 10, 4, 10, bed);
	lrg_voxel_chunk_set(c, 11, 4, 10, stone);
	g_assert_cmpuint(craft_parts_complete_chunk(parts, c), ==, 1);
	g_assert_cmpuint(lrg_voxel_chunk_get(c, 10, 4, 10), ==, lrg_voxel_block_registry_lookup(reg, "bed_head"));
	g_assert_cmpuint(lrg_voxel_chunk_get(c, 9, 4, 10), ==, lrg_voxel_block_registry_lookup(reg, "bed_foot"));
	/* again: nothing more to do */
	g_assert_cmpuint(craft_parts_complete_chunk(parts, c), ==, 0);
	/* a door west of where the foot would lie: another way is found */
	lrg_voxel_chunk_set(c, 20, 4, 20, bed);
	lrg_voxel_chunk_set(c, 21, 4, 20, stone);
	lrg_voxel_chunk_set(c, 18, 4, 20, lrg_voxel_block_registry_lookup(reg, "door"));
	lrg_voxel_chunk_set(c, 18, 5, 20, lrg_voxel_block_registry_lookup(reg, "door"));
	craft_parts_complete_chunk(parts, c);
	g_assert_cmpuint(lrg_voxel_chunk_get(c, 19, 4, 20), ==, LRG_VOXEL_AIR);
	g_assert_cmpuint(lrg_voxel_chunk_get(c, 20, 4, 20), ==, lrg_voxel_block_registry_lookup(reg, "bed_head"));
	/* walled in: a cot */
	lrg_voxel_chunk_set(tight, 10, 4, 10, bed);
	g_assert_cmpuint(craft_parts_complete_chunk(parts, tight), ==, 0);
	g_assert_cmpuint(lrg_voxel_chunk_get(tight, 10, 4, 10), ==, bed);
}

/* moves the player to a cell of the floor */
static void
walk_to(
	World *w,
	gint   dx,
	gint   dz
){
	g_autofree gchar *line = g_strdup_printf("/tp %.1f 65 %.1f", w->x + dx + 0.5, w->z + dz + 0.5);

	command(w, line);
	bot_pump(w->bot, 200);
}

/* bed_cells:
 * How many bed halves lie around the player. */
static guint
bed_cells(
	World *w
){
	guint n = 0;
	gint dx;
	gint dz;

	for (dx = -4; dx <= 4; dx++)
		for (dz = -4; dz <= 4; dz++)
		{
			gint id = bot_block(w->bot, w->x + dx, 65, w->z + dz);

			if (id == BLOCK("bed_foot") || id == BLOCK("bed_head"))
				n++;
		}
	return n;
}

/* test_bed_placed:
 * A bed someone places is two long, needs the room, and goes whole with one
 * item back whichever end is broken. */
static void
test_bed_placed(
	World        *w,
	gconstpointer data
){
	guint end;

	(void)data;
	command(w, "/give Hero bed 1");
	for (end = 0; end < 2; end++)
	{
		gint dx;
		gint dz;
		gint at[2] = { 99, 99 };

		g_assert_cmpuint(carried(w, ITEM("bed")), ==, 1);
		place(w, 2, 65, "bed");
		g_assert_cmpuint(carried(w, ITEM("bed")), ==, 0);
		g_assert_cmpuint(bed_cells(w), ==, 2);
		for (dx = -4; dx <= 4; dx++)
			for (dz = -4; dz <= 4; dz++)
				if (bot_block(w->bot, w->x + dx, 65, w->z + dz) == BLOCK(end == 0 ? "bed_foot" : "bed_head"))
				{
					at[0] = dx;
					at[1] = dz;
				}
		g_assert_cmpint(at[0], !=, 99);
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_DIG_START, "(iii)", w->x + at[0], 65, w->z + at[1]));
		bot_pump(w->bot, 1200);
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", w->x + at[0], 65, w->z + at[1]));
		bot_pump(w->bot, 200);
		g_assert_cmpuint(bed_cells(w), ==, 0);
		/* fetch it: it may have dropped out of reach */
		walk_to(w, at[0], at[1]);
		BOT_WAIT(w->bot, carried(w, ITEM("bed")) > 0);
		bot_pump(w->bot, 400);
		g_assert_cmpuint(carried(w, ITEM("bed")), ==, 1);
		walk_to(w, 0, 0);
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/parts/table", test_table);
	g_test_add_func("/parts/complete", test_complete);
	g_test_add_func("/parts/bed-lengthened", test_bed_lengthened);
	g_test_add("/parts/bed-placed", World, NULL, world_setup, test_bed_placed, world_teardown);
	g_test_add("/parts/whole", World, NULL, world_setup, test_whole, world_teardown);
	g_test_add("/parts/no-room", World, NULL, world_setup, test_no_room, world_teardown);
	g_test_add("/parts/door-column", World, NULL, world_setup, test_door_column, world_teardown);
	return g_test_run();
}
