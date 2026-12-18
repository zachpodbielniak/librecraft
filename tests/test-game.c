/* test-game.c - items, materials, inventories and recipes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>

typedef struct
{
	LrgVoxelBlockRegistry *blocks;
	CraftItemRegistry     *items;
	CraftMaterialTable    *materials;
	CraftRecipeBook       *recipes;
} Game;

static void
game_setup(
	Game          *g,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

	(void)data;
	g->blocks = craft_blocks_load(NULL, &error);
	g_assert_no_error(error);
	g->items = craft_item_registry_load(g->blocks, NULL, &error);
	g_assert_no_error(error);
	g->materials = craft_material_table_load(g->blocks, g->items, NULL, &error);
	g_assert_no_error(error);
	g->recipes = craft_recipe_book_load(g->items, NULL, &error);
	g_assert_no_error(error);
}

static void
game_teardown(
	Game          *g,
	gconstpointer  data
){
	(void)data;
	g_object_unref(g->recipes);
	g_object_unref(g->materials);
	g_object_unref(g->items);
	g_object_unref(g->blocks);
}

#define ID(name) craft_item_registry_lookup(g->items, (name))

/* block items share ids with their blocks; data items follow */
static void
test_items(
	Game          *g,
	gconstpointer  data
){
	guint16 stone = lrg_voxel_block_registry_lookup(g->blocks, "stone");
	const CraftItemDef *pick = craft_item_registry_get(g->items, ID("stone_pickaxe"));

	(void)data;
	g_assert_cmpuint(ID("stone"), ==, stone);
	g_assert_cmpuint(craft_item_registry_for_block(g->items, stone), ==, stone);
	g_assert_cmpuint(ID("stick"), >=, lrg_voxel_block_registry_get_count(g->blocks));
	g_assert_nonnull(pick);
	g_assert_cmpint(pick->kind, ==, CRAFT_ITEM_KIND_TOOL);
	g_assert_cmpint(pick->tool, ==, CRAFT_TOOL_PICKAXE);
	g_assert_cmpuint(pick->max_stack, ==, 1);
	g_assert_cmpuint(craft_item_registry_get(g->items, ID("apple"))->food, ==, 4);
	g_assert_null(craft_item_registry_get(g->items, CRAFT_ITEM_NONE));
}

/* breaking times, harvesting and drops */
static void
test_materials(
	Game          *g,
	gconstpointer  data
){
	guint16 stone = ID("stone");
	guint16 dirt = ID("dirt");
	guint16 iron_ore = ID("iron_ore");
	const CraftItemDef *wood = craft_item_registry_get(g->items, ID("wooden_pickaxe"));
	const CraftItemDef *rock = craft_item_registry_get(g->items, ID("stone_pickaxe"));
	const CraftItemDef *shovel = craft_item_registry_get(g->items, ID("wooden_shovel"));
	g_autoptr(GArray) by_hand = NULL;
	g_autoptr(GArray) mined = NULL;

	(void)data;
	/* stone needs a pickaxe: slow and empty-handed without one */
	g_assert_false(craft_material_table_harvests(g->materials, stone, NULL));
	g_assert_cmpfloat(craft_material_table_break_time(g->materials, stone, NULL), ==, 7.5);
	g_assert_true(craft_material_table_harvests(g->materials, stone, wood));
	g_assert_cmpfloat(craft_material_table_break_time(g->materials, stone, rock), <,
	                  craft_material_table_break_time(g->materials, stone, wood));
	by_hand = craft_material_table_roll_drops(g->materials, stone, NULL, 1);
	g_assert_cmpuint(by_hand->len, ==, 0);
	mined = craft_material_table_roll_drops(g->materials, stone, wood, 1);
	g_assert_cmpuint(mined->len, ==, 1);
	g_assert_cmpuint(g_array_index(mined, CraftItemStack, 0).item, ==, ID("cobblestone"));
	/* iron needs stone tier */
	g_assert_false(craft_material_table_harvests(g->materials, iron_ore, wood));
	g_assert_true(craft_material_table_harvests(g->materials, iron_ore, rock));
	/* dirt by hand is fine; a shovel is faster */
	g_assert_true(craft_material_table_harvests(g->materials, dirt, NULL));
	g_assert_cmpfloat(craft_material_table_break_time(g->materials, dirt, shovel), <,
	                  craft_material_table_break_time(g->materials, dirt, NULL));
	/* bedrock never breaks in survival; torches at once */
	g_assert_cmpfloat(craft_material_table_break_time(g->materials, ID("bedrock"), rock), <, 0.0);
	g_assert_cmpfloat(craft_material_table_break_time(g->materials, ID("torch"), NULL), ==, 0.0);
	g_assert_true(craft_material_table_get(g->materials, ID("sand"))->falls);
	g_assert_cmpfloat(craft_material_table_get(g->materials, ID("obsidian"))->resistance, >, 1000.0);
}

/* adding merges stacks up to their limit, hotbar first */
static void
test_inventory_add(
	Game          *g,
	gconstpointer  data
){
	g_autoptr(CraftInventory) inv = craft_inventory_new(CRAFT_INVENTORY_PLAYER_SIZE, g->items);
	CraftItemStack dirt = { ID("dirt"), 100, 0 };
	CraftItemStack pick = { ID("wooden_pickaxe"), 1, 0 };
	guint i;

	(void)data;
	g_assert_cmpuint(craft_inventory_add(inv, &dirt), ==, 0);
	g_assert_cmpuint(craft_inventory_get(inv, 0)->count, ==, 64);
	g_assert_cmpuint(craft_inventory_get(inv, 1)->count, ==, 36);
	g_assert_cmpuint(craft_inventory_add(inv, &pick), ==, 0);
	g_assert_cmpuint(craft_inventory_get(inv, 2)->item, ==, pick.item);
	g_assert_cmpuint(craft_inventory_count(inv, dirt.item), ==, 100);
	/* full: the rest comes back */
	for (i = 0; i < 40; i++)
		craft_inventory_add(inv, &pick);
	g_assert_cmpuint(craft_inventory_add(inv, &pick), ==, 1);
	/* round trip through the wire form */
	{
		g_autoptr(GVariant) v = g_variant_ref_sink(craft_inventory_to_variant(inv));
		g_autoptr(CraftInventory) copy = craft_inventory_new(CRAFT_INVENTORY_PLAYER_SIZE, g->items);

		craft_inventory_set_from_variant(copy, v);
		g_assert_cmpuint(craft_inventory_count(copy, dirt.item), ==, 100);
	}
}

/* the click model */
static void
test_inventory_click(
	Game          *g,
	gconstpointer  data
){
	g_autoptr(CraftInventory) inv = craft_inventory_new(CRAFT_INVENTORY_PLAYER_SIZE, g->items);
	CraftItemStack dirt = { ID("dirt"), 9, 0 };
	CraftItemStack sand = { ID("sand"), 5, 0 };
	CraftItemStack cursor = { 0, 0, 0 };

	(void)data;
	craft_inventory_set(inv, 0, &dirt);
	craft_inventory_set(inv, 1, &sand);
	/* right on a stack: half (rounded up) */
	craft_inventory_click(inv, 0, CRAFT_CLICK_RIGHT, &cursor);
	g_assert_cmpuint(cursor.count, ==, 5);
	g_assert_cmpuint(craft_inventory_get(inv, 0)->count, ==, 4);
	/* right on an empty slot: one */
	craft_inventory_click(inv, 5, CRAFT_CLICK_RIGHT, &cursor);
	g_assert_cmpuint(cursor.count, ==, 4);
	g_assert_cmpuint(craft_inventory_get(inv, 5)->count, ==, 1);
	/* left on the same item merges */
	craft_inventory_click(inv, 0, CRAFT_CLICK_LEFT, &cursor);
	g_assert_true(craft_item_stack_is_empty(&cursor));
	g_assert_cmpuint(craft_inventory_get(inv, 0)->count, ==, 8);
	/* left picks up, left on another item swaps */
	craft_inventory_click(inv, 0, CRAFT_CLICK_LEFT, &cursor);
	craft_inventory_click(inv, 1, CRAFT_CLICK_LEFT, &cursor);
	g_assert_cmpuint(cursor.item, ==, sand.item);
	g_assert_cmpuint(craft_inventory_get(inv, 1)->item, ==, dirt.item);
	craft_inventory_click(inv, 0, CRAFT_CLICK_LEFT, &cursor);
	g_assert_true(craft_item_stack_is_empty(&cursor));
	/* shift moves hotbar ↔ main */
	craft_inventory_click(inv, 0, CRAFT_CLICK_SHIFT, &cursor);
	g_assert_true(craft_item_stack_is_empty(craft_inventory_get(inv, 0)));
	g_assert_cmpuint(craft_inventory_get(inv, CRAFT_INVENTORY_HOTBAR)->item, ==, sand.item);
}

static void
fill(
	CraftItemStack *grid,
	guint           n,
	const guint16  *ids
){
	guint i;

	for (i = 0; i < n; i++)
	{
		grid[i].item = ids[i];
		grid[i].count = ids[i] != 0 ? 1 : 0;
		grid[i].damage = 0;
	}
}

/* recipes match where and how they should */
static void
test_recipes(
	Game          *g,
	gconstpointer  data
){
	CraftItemStack grid[9];
	CraftItemStack out;
	CraftRecipe *r;
	guint16 P = ID("oak_planks");
	guint16 S = ID("stick");
	guint16 L = ID("oak_log");
	guint16 C = ID("cobblestone");

	(void)data;
	g_assert_cmpuint(craft_recipe_book_get_count(g->recipes), >=, 15);

	/* shapeless: a log anywhere in the 2 x 2 grid */
	{
		guint16 ids[4] = { 0, 0, 0, L };

		fill(grid, 4, ids);
		r = craft_recipe_book_find(g->recipes, grid, 2);
		g_assert_nonnull(r);
		craft_recipe_get_result(r, &out);
		g_assert_cmpuint(out.item, ==, P);
		g_assert_cmpuint(out.count, ==, 4);
	}
	/* shaped: sticks in either column, any row */
	{
		guint16 ids[4] = { 0, P, 0, P };

		fill(grid, 4, ids);
		r = craft_recipe_book_find(g->recipes, grid, 2);
		g_assert_nonnull(r);
		craft_recipe_get_result(r, &out);
		g_assert_cmpuint(out.item, ==, S);
	}
	/* a pickaxe needs the table's 3 x 3 */
	{
		guint16 ids[9] = { C, C, C, 0, S, 0, 0, S, 0 };

		fill(grid, 9, ids);
		r = craft_recipe_book_find(g->recipes, grid, 3);
		g_assert_nonnull(r);
		craft_recipe_get_result(r, &out);
		g_assert_cmpuint(out.item, ==, ID("stone_pickaxe"));
	}
	/* an axe, mirrored */
	{
		guint16 ids[9] = { P, P, 0, S, P, 0, S, 0, 0 };

		fill(grid, 9, ids);
		r = craft_recipe_book_find(g->recipes, grid, 3);
		g_assert_nonnull(r);
		craft_recipe_get_result(r, &out);
		g_assert_cmpuint(out.item, ==, ID("wooden_axe"));
	}
	/* an extra item spoils the pattern */
	{
		guint16 ids[9] = { C, C, C, 0, S, 0, 0, S, L };

		fill(grid, 9, ids);
		g_assert_null(craft_recipe_book_find(g->recipes, grid, 3));
	}
}

/* a 64 x 64 x 64 test world: stone floor 0..3, chunks loaded around it */
static LrgVoxelWorld *
small_world(
	Game *g
){
	LrgVoxelWorld *world = lrg_voxel_world_new();
	guint16 stone = ID("stone");
	gint cx;
	gint cy;
	gint cz;
	gint x;
	gint z;

	lrg_voxel_world_set_registry(world, g->blocks);
	for (cz = -1; cz <= 2; cz++)
		for (cy = -1; cy <= 2; cy++)
			for (cx = -1; cx <= 2; cx++)
				lrg_voxel_world_ensure_chunk(world, cx, cy, cz);
	for (z = -16; z < 48; z++)
		for (x = -16; x < 48; x++)
		{
			gint y;

			for (y = 0; y <= 3; y++)
				lrg_voxel_world_set_voxel(world, x, y, z, stone);
		}
	return world;
}

/* a blast destroys soft blocks and not obsidian; the tower above falls and lands */
static void
test_explosion_and_collapse(
	Game          *g,
	gconstpointer  data
){
	g_autoptr(LrgVoxelWorld) world = small_world(g);
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	guint16 stone = ID("stone");
	guint16 obsidian = ID("obsidian");
	guint16 planks = ID("oak_planks");
	gdouble center[3] = { 10.5, 5.5, 10.5 };
	gint min[3] = { 0, 0, 0 };
	gint max[3] = { 21, 40, 21 };
	gint y;
	gint top_landed;

	(void)data;
	/* a planks tower from y 4 to 30 at (10, 10), an obsidian block beside the blast */
	for (y = 4; y <= 30; y++)
		lrg_voxel_world_set_voxel(world, 10, y, 10, planks);
	lrg_voxel_world_set_voxel(world, 12, 5, 10, obsidian);

	craft_world_explode(world, g->materials, center, 4.0, 1234, edits);
	g_assert_cmpuint(edits->len, >, 10);
	g_assert_cmpuint(lrg_voxel_world_get_voxel(world, 10, 5, 10), ==, LRG_VOXEL_AIR);
	g_assert_cmpuint(lrg_voxel_world_get_voxel(world, 12, 5, 10), ==, obsidian);
	/* the top of the tower floats now */
	g_assert_cmpuint(lrg_voxel_world_get_voxel(world, 10, 30, 10), ==, planks);

	g_array_set_size(edits, 0);
	craft_world_collapse(world, g->materials, min, max, edits);
	g_assert_cmpuint(edits->len, >, 0);
	g_assert_cmpuint(lrg_voxel_world_get_voxel(world, 10, 30, 10), ==, LRG_VOXEL_AIR);
	/* it fell as one piece onto whatever is left below */
	top_landed = -1;
	for (y = 30; y >= 0; y--)
	{
		if (lrg_voxel_world_get_voxel(world, 10, y, 10) == planks)
		{
			top_landed = y;
			break;
		}
	}
	g_assert_cmpint(top_landed, >=, 0);
	g_assert_cmpint(top_landed, <, 30);
	for (; y >= 0 && lrg_voxel_world_get_voxel(world, 10, y, 10) == planks; y--)
		;
	/* resting on solid ground */
	g_assert_cmpuint(lrg_voxel_world_get_voxel(world, 10, y, 10), !=, LRG_VOXEL_AIR);
	(void)stone;
}

/*
 * A tower with a wide roof whose base is blown out falls as one rigid
 * piece: the roof keeps its shape around the pillar.  (The collapse scan
 * once found the landed cells again as a new group and tore the roof off.)
 */
static void
test_collapse_rigid(
	Game          *g,
	gconstpointer  data
){
	g_autoptr(LrgVoxelWorld) world = small_world(g);
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	guint16 bricks = ID("stone_bricks");
	guint16 roof = ID("bricks");
	gint min[3] = { -2, 0, -2 };
	gint max[3] = { 22, 60, 22 };
	gint x;
	gint y;
	gint z;
	gint roof_y = -1;
	gint pillar_top = -1;
	guint roof_cells = 0;

	(void)data;
	/* a 3 x 3 pillar from y 10 to 30 (floating: nothing at 4..9) and a 7 x 7 roof at 31..33 */
	for (z = 9; z <= 11; z++)
		for (x = 9; x <= 11; x++)
			for (y = 10; y <= 30; y++)
				lrg_voxel_world_set_voxel(world, x, y, z, bricks);
	for (z = 7; z <= 13; z++)
		for (x = 7; x <= 13; x++)
			for (y = 31; y <= 33; y++)
				lrg_voxel_world_set_voxel(world, x, y, z, roof);

	craft_world_collapse(world, g->materials, min, max, edits);

	/* the pillar now stands on the floor (top of floor is y 3) */
	g_assert_cmpuint(lrg_voxel_world_get_voxel(world, 10, 4, 10), ==, bricks);
	for (y = 4; lrg_voxel_world_get_voxel(world, 10, y, 10) == bricks; y++)
		pillar_top = y;
	g_assert_cmpint(pillar_top, ==, 24);
	/* the roof sits right on it, whole */
	roof_y = pillar_top + 1;
	for (z = 7; z <= 13; z++)
		for (x = 7; x <= 13; x++)
			for (y = roof_y; y <= roof_y + 2; y++)
				if (lrg_voxel_world_get_voxel(world, x, y, z) == roof)
					roof_cells++;
	g_assert_cmpuint(roof_cells, ==, 7 * 7 * 3);
	/* and nothing of it is left up high */
	g_assert_cmpuint(lrg_voxel_world_get_voxel(world, 7, 33, 7), ==, LRG_VOXEL_AIR);
	/* edits are net changes: cells the group both left and landed on are not listed */
	g_assert_cmpuint(edits->len, >, 0);
	g_assert_cmpuint(edits->len, <=, 2 * (3 * 3 * 21 + 7 * 7 * 3));
}

/* sand with nothing under it falls; the column on it follows */
static void
test_falling_sand(
	Game          *g,
	gconstpointer  data
){
	g_autoptr(LrgVoxelWorld) world = small_world(g);
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	guint16 sand = ID("sand");
	guint16 gravel = ID("gravel");

	(void)data;
	lrg_voxel_world_set_voxel(world, 5, 10, 5, sand);
	lrg_voxel_world_set_voxel(world, 5, 11, 5, gravel);
	craft_world_settle_falling(world, g->materials, 5, 10, 5, edits);
	g_assert_cmpuint(lrg_voxel_world_get_voxel(world, 5, 4, 5), ==, sand);
	g_assert_cmpuint(lrg_voxel_world_get_voxel(world, 5, 5, 5), ==, gravel);
	g_assert_cmpuint(lrg_voxel_world_get_voxel(world, 5, 10, 5), ==, LRG_VOXEL_AIR);
	g_assert_cmpuint(edits->len, ==, 4);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/game/items", Game, NULL, game_setup, test_items, game_teardown);
	g_test_add("/game/materials", Game, NULL, game_setup, test_materials, game_teardown);
	g_test_add("/game/inventory-add", Game, NULL, game_setup, test_inventory_add, game_teardown);
	g_test_add("/game/inventory-click", Game, NULL, game_setup, test_inventory_click, game_teardown);
	g_test_add("/game/recipes", Game, NULL, game_setup, test_recipes, game_teardown);
	g_test_add("/game/explosion-and-collapse", Game, NULL, game_setup, test_explosion_and_collapse, game_teardown);
	g_test_add("/game/collapse-rigid", Game, NULL, game_setup, test_collapse_rigid, game_teardown);
	g_test_add("/game/falling-sand", Game, NULL, game_setup, test_falling_sand, game_teardown);
	return g_test_run();
}
