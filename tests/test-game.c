/* test-game.c - items, materials, inventories and recipes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>

#include <glib/gstdio.h>
#include <string.h>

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

/* the art: every data item has its own icon, every block but the torch
 * has a tile on each face inside the atlas, and untinting keeps alpha and
 * leaves the items' colours alone */
static void
test_art(
	Game          *g,
	gconstpointer  data
){
	g_autoptr(GHashTable) icons = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_autofree gchar *atlas_path = NULL;
	const gchar *atlas;
	guint tiles_x = 0;
	guint tiles_y = 0;
	guint n_blocks = lrg_voxel_block_registry_get_count(g->blocks);
	guint16 grass = lrg_voxel_block_registry_lookup(g->blocks, "grass");
	guint16 water = lrg_voxel_block_registry_lookup(g->blocks, "water");
	guint16 torch = lrg_voxel_block_registry_lookup(g->blocks, "torch");
	gint icon_slots = 0;
	guint8 before[4];
	guint8 after[4];
	guint8 item_rgba[4];
	guint id;

	(void)data;

	/* the atlas is named and shipped */
	atlas = lrg_voxel_block_registry_get_atlas(g->blocks, &tiles_x, &tiles_y);
	g_assert_nonnull(atlas);
	g_assert_cmpuint(tiles_x, ==, 8);
	atlas_path = g_build_filename(craft_get_data_dir(), "textures", "blocks.png", NULL);
	g_assert_true(g_file_test(atlas_path, G_FILE_TEST_IS_REGULAR));
	/* the grid blocks.yaml declares is the image's (0.46): a grid out of date
	 * cuts the texture array into the wrong tiles, which bleed at seams */
	{
		g_autofree gchar *png = NULL;
		gsize len = 0;
		guint32 w;
		guint32 h;

		g_assert_true(g_file_get_contents(atlas_path, &png, &len, NULL));
		g_assert_cmpuint(len, >, 24);
		w = ((guint32)(guchar)png[16] << 24) | ((guint32)(guchar)png[17] << 16) | ((guint32)(guchar)png[18] << 8) | (guchar)png[19];
		h = ((guint32)(guchar)png[20] << 24) | ((guint32)(guchar)png[21] << 16) | ((guint32)(guchar)png[22] << 8) | (guchar)png[23];
		g_assert_cmpuint(w, ==, tiles_x * 32);
		g_assert_cmpuint(h, ==, tiles_y * 32);
	}

	/* blocks: a tile on every face, inside the atlas */
	for (id = 1; id < n_blocks; id++)
	{
		guint face;

		for (face = 0; face < 6; face++)
		{
			guint16 tile = lrg_voxel_block_registry_get_tile(g->blocks, (guint16)id, (LrgVoxelFace)face);

			g_assert_cmpuint(tile, <, tiles_x * tiles_y);
		}
		/* box-shaped blocks (0.33): every box's own tile in the atlas too */
		{
			guint n = 0;
			const LrgVoxelBox *boxes = lrg_voxel_block_registry_get_boxes(g->blocks, (guint16)id, &n);
			guint k;

			for (k = 0; boxes != NULL && k < n; k++)
				if (boxes[k].tile != LRG_VOXEL_BOX_NO_TILE)
					g_assert_cmpint(boxes[k].tile, <, (gint)(tiles_x * tiles_y));
		}
	}
	/* not every block is a cube: lights and decorations are boxes */
	g_assert_cmpint(lrg_voxel_block_registry_get_shape(g->blocks, lrg_voxel_block_registry_lookup(g->blocks, "floodlight")),
	                ==, LRG_VOXEL_SHAPE_BOXES);
	g_assert_cmpint(lrg_voxel_block_registry_get_shape(g->blocks, lrg_voxel_block_registry_lookup(g->blocks, "table")),
	                ==, LRG_VOXEL_SHAPE_BOXES);
	(void)torch;

	/* the icon atlas: 32 px icons, 8 across (its size from the PNG header) */
	{
		g_autofree gchar *items_png = g_build_filename(craft_get_data_dir(), "textures", "items.png", NULL);
		g_autofree gchar *png = NULL;
		gsize png_len = 0;

		g_assert_true(g_file_get_contents(items_png, &png, &png_len, NULL));
		g_assert_cmpuint(png_len, >, 24);
		icon_slots = (gint)((((guint)(guchar)png[16] << 24) | ((guint)(guchar)png[17] << 16) |
		                     ((guint)(guchar)png[18] << 8) | (guint)(guchar)png[19]) / 32 *
		                    ((((guint)(guchar)png[20] << 24) | ((guint)(guchar)png[21] << 16) |
		                      ((guint)(guchar)png[22] << 8) | (guint)(guchar)png[23]) / 32));
		g_assert_cmpint(icon_slots, >=, 77);
	}

	/* items: blocks draw their tiles, every other item has its own icon */
	for (id = 1; id < craft_item_registry_get_count(g->items); id++)
	{
		const CraftItemDef *def = craft_item_registry_get(g->items, (guint16)id);

		/* a block's item draws its tiles, or (0.33, refined with
		 * block-item: the work light) an icon of its own */
		if (def->kind == CRAFT_ITEM_KIND_BLOCK)
		{
			g_assert_cmpint(def->icon, <, icon_slots);
			continue;
		}
		g_assert_cmpint(def->icon, >=, 0);
		g_assert_cmpint(def->icon, <, icon_slots);
		g_assert_false(g_hash_table_contains(icons, GINT_TO_POINTER(def->icon)));
		g_hash_table_add(icons, GINT_TO_POINTER(def->icon));
	}

	/* untinting: textured blocks go white, alpha stays, the item colours
	 * (copied at load) do not change */
	lrg_voxel_block_registry_get_color(g->blocks, grass, before);
	g_assert_false(before[0] == 255 && before[1] == 255 && before[2] == 255);
	lrg_voxel_block_registry_get_color(g->blocks, water, before);
	craft_blocks_untint_textured(g->blocks);
	lrg_voxel_block_registry_get_color(g->blocks, water, after);
	g_assert_cmpuint(after[0], ==, 255);
	g_assert_cmpuint(after[3], ==, before[3]);
	g_assert_cmpuint(after[3], <, 255);
	lrg_voxel_block_registry_get_color(g->blocks, grass, after);
	g_assert_cmpuint(after[0] & after[1] & after[2], ==, 255);
	/* the torch is textured too since 0.33 (a stick and a flame): it goes white */
	lrg_voxel_block_registry_get_color(g->blocks, torch, after);
	g_assert_cmpuint(after[0] & after[1] & after[2], ==, 255);
	memcpy(item_rgba, craft_item_registry_get(g->items, ID("grass"))->color, 4);
	g_assert_false(item_rgba[0] == 255 && item_rgba[1] == 255 && item_rgba[2] == 255);
}

/* a refinery from what one of 0.112 saved, with @tap (nullable) in it */
static CraftBlockEntity *
refinery_with(
	Game        *g,
	const gchar *tap
){
	CraftBlockEntity *be = craft_machine_new_for_block("refinery", g->items, NULL);
	GVariantDict d;
	GVariantBuilder b;
	g_autoptr(GVariant) state = NULL;

	g_assert_nonnull(be);
	g_variant_dict_init(&d, NULL);
	g_variant_builder_init(&b, G_VARIANT_TYPE("a{su}"));
	g_variant_builder_add(&b, "{su}", "heavy_oil", 3000u);
	g_variant_builder_add(&b, "{su}", "gasoline", 1500u);
	g_variant_builder_add(&b, "{su}", "diesel", 400u);
	g_variant_dict_insert_value(&d, "products", g_variant_builder_end(&b));
	if (tap != NULL)
		g_variant_dict_insert(&d, "tap", "s", tap);
	state = g_variant_ref_sink(g_variant_dict_end(&d));
	craft_block_entity_load(be, state);
	return be;
}

/* what a canister held to a refinery gets (0.113): what there is most of, or
 * what its window was told, which it keeps */
static void
test_refinery_tap(
	Game          *g,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) be = refinery_with(g, NULL);
	g_autoptr(CraftBlockEntity) again = NULL;
	g_autoptr(CraftBlockEntity) spoiled = NULL;
	g_autoptr(GVariant) props = NULL;
	g_autoptr(GVariant) saved = NULL;
	const gchar *label = NULL;

	(void)data;
	g_assert_null(craft_refinery_get_tap(be));
	g_assert_cmpstr(craft_refinery_most(be, 1000), ==, "heavy_oil");
	/* gasoline, though there is more of the other */
	craft_block_entity_action(be, "tap:gasoline", "");
	g_assert_cmpstr(craft_refinery_most(be, 1000), ==, "gasoline");
	props = g_variant_ref_sink(craft_block_entity_describe(be));
	g_assert_true(g_variant_lookup(props, "button:02:tap:gasoline", "&s", &label));
	g_assert_cmpstr(label, ==, "*Fill: gasoline");
	g_assert_true(g_variant_lookup(props, "button:03:tap:heavy_oil", "&s", &label));
	g_assert_cmpstr(label, ==, "Fill: heavy oil");
	/* a batch more: 3 000 and a thousand of heavy oil fit, one more does not */
	{
		g_autoptr(GHashTable) yields = g_hash_table_new(g_direct_hash, g_direct_equal);

		g_hash_table_insert(yields, (gpointer)g_intern_string("heavy_oil"), GUINT_TO_POINTER(1000));
		g_hash_table_insert(yields, (gpointer)g_intern_string("kerosene"), GUINT_TO_POINTER(4000));
		g_assert_null(craft_refinery_no_room(be, yields));
		g_hash_table_insert(yields, (gpointer)g_intern_string("heavy_oil"), GUINT_TO_POINTER(1001));
		g_assert_cmpstr(craft_refinery_no_room(be, yields), ==, "heavy_oil");
		g_assert_null(craft_refinery_get_full(be));
	}
	/* out of it: nothing else instead */
	g_assert_cmpuint(craft_refinery_drain(be, craft_refinery_get_tap(be), 1000), ==, 1000);
	g_assert_null(craft_refinery_most(be, 1000));
	/* it is kept */
	saved = g_variant_ref_sink(craft_block_entity_save(be));
	again = craft_machine_new_for_block("refinery", g->items, NULL);
	craft_block_entity_load(again, saved);
	g_assert_cmpstr(craft_refinery_get_tap(again), ==, "gasoline");
	/* any again; and so with a name it knows nothing of, from a window or a file */
	craft_block_entity_action(be, "tap:", "");
	g_assert_cmpstr(craft_refinery_most(be, 1000), ==, "heavy_oil");
	craft_block_entity_action(be, "tap:diesel", "");
	craft_block_entity_action(be, "tap:no such thing", "");
	g_assert_null(craft_refinery_get_tap(be));
	craft_block_entity_action(be, "nonsense", "");
	g_assert_null(craft_refinery_get_tap(be));
	spoiled = refinery_with(g, "%s%s%n");
	g_assert_null(craft_refinery_get_tap(spoiled));
	/* and nothing that is no refinery has one */
	g_assert_null(craft_refinery_get_tap(NULL));
}

/* facing blocks: which face, the state a placement gets, the lit
 * variant through the facing bits, and the shift craft_blocks_load()
 * insists on */
static void
test_facing(
	Game          *g,
	gconstpointer  data
){
	static const gchar *facing[] = { "furnace", "chest", "combustion_generator", "refinery", "computer" };
	static const gchar *plain[] = { "stone", "pumpjack", "tank", "crafting_table", "furnace_lit" };
	guint16 furnace = lrg_voxel_block_registry_lookup(g->blocks, "furnace");
	guint16 stone = lrg_voxel_block_registry_lookup(g->blocks, "stone");
	guint i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(facing); i++)
	{
		guint16 id = lrg_voxel_block_registry_lookup(g->blocks, facing[i]);
		guint shift = 0;

		g_assert_true(lrg_voxel_block_registry_get_facing(g->blocks, id, &shift));
		g_assert_cmpuint(shift, ==, CRAFT_BLOCK_STATE_FACING_SHIFT);
		/* the front tile differs from the sides */
		g_assert_cmpuint(lrg_voxel_block_registry_get_tile(g->blocks, id, LRG_VOXEL_FACE_NEG_Z), !=,
		                 lrg_voxel_block_registry_get_tile(g->blocks, id, LRG_VOXEL_FACE_POS_X));
	}
	for (i = 0; i < G_N_ELEMENTS(plain); i++)
		g_assert_false(lrg_voxel_block_registry_get_facing(g->blocks,
		                                                   lrg_voxel_block_registry_lookup(g->blocks, plain[i]), NULL));

	/* the front looks back at the placer: yaw 0 looks towards -Z */
	g_assert_cmpuint(craft_blocks_placed_state(g->blocks, furnace, 0.0), ==, LRG_VOXEL_FACING_SOUTH << 8);
	g_assert_cmpuint(craft_blocks_placed_state(g->blocks, furnace, 90.0), ==, LRG_VOXEL_FACING_EAST << 8);
	g_assert_cmpuint(craft_blocks_placed_state(g->blocks, furnace, 180.0), ==, LRG_VOXEL_FACING_NORTH << 8);
	g_assert_cmpuint(craft_blocks_placed_state(g->blocks, furnace, 270.0), ==, LRG_VOXEL_FACING_WEST << 8);
	g_assert_cmpuint(craft_blocks_placed_state(g->blocks, furnace, -100.0), ==, LRG_VOXEL_FACING_WEST << 8);
	g_assert_cmpuint(craft_blocks_placed_state(g->blocks, stone, 90.0), ==, 0);

	/* lit (bit 0) and facing west: still the lit variant */
	g_assert_cmpuint(lrg_voxel_block_registry_get_variant(g->blocks, furnace, (LRG_VOXEL_FACING_WEST << 8) | 1), ==,
	                 lrg_voxel_block_registry_lookup(g->blocks, "furnace_lit"));

	/* a facing block with another shift is refused */
	{
		g_autofree gchar *dir = g_dir_make_tmp("craft-facing-XXXXXX", NULL);
		g_autofree gchar *path = g_build_filename(dir, "blocks.yaml", NULL);
		g_autoptr(GError) error = NULL;
		LrgVoxelBlockRegistry *bad;

		g_assert_true(g_file_set_contents(path,
		                                  "blocks:\n  - name: box\n    facing: horizontal\n    facing-shift: 0\n",
		                                  -1, NULL));
		bad = craft_blocks_load(dir, &error);
		g_assert_null(bad);
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY);
		g_assert_nonnull(strstr(error->message, "facing-shift"));
		g_remove(path);
		g_rmdir(dir);
	}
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
	/* (0.97) the least tool a block gives anything to: what a player is told */
	{
		LrgVoxelBlockRegistry *blocks = g->blocks;
		guint16 copper = lrg_voxel_block_registry_lookup(blocks, "copper_ore");
		const CraftItemDef *least = craft_material_table_needs(g->materials, copper, g->items);

		g_assert_nonnull(least);
		g_assert_cmpstr(least->name, ==, "stone_pickaxe");
		g_assert_true(craft_material_table_harvests(g->materials, copper, least));
		g_assert_null(craft_material_table_needs(g->materials, lrg_voxel_block_registry_lookup(blocks, "dirt"), g->items));
	}
}

/* adding merges stacks up to their limit, hotbar first */
static void
test_inventory_add(
	Game          *g,
	gconstpointer  data
){
	g_autoptr(CraftInventory) inv = craft_inventory_new(CRAFT_INVENTORY_PLAYER_SIZE, g->items);
	CraftItemStack dirt = { ID("dirt"), 100, 0, 0 };
	CraftItemStack pick = { ID("wooden_pickaxe"), 1, 0, 0 };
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
	CraftItemStack dirt = { ID("dirt"), 9, 0, 0 };
	CraftItemStack sand = { ID("sand"), 5, 0, 0 };
	CraftItemStack cursor = { 0, 0, 0, 0 };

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
	CraftItemStack out = { 0, 0, 0, 0 };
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
	/* tags (0.15): any kind of planks makes a table */
	{
		guint16 B = ID("birch_planks");
		guint16 J = ID("jungle_planks");
		guint16 same[4] = { B, B, B, B };
		guint16 mixed[4] = { B, J, B, J };

		fill(grid, 4, same);
		r = craft_recipe_book_find(g->recipes, grid, 2);
		g_assert_nonnull(r);
		craft_recipe_get_result(r, &out);
		g_assert_cmpuint(out.item, ==, ID("crafting_table"));
		/* (0.97) a mix too, as it makes the same whichever they were */
		fill(grid, 4, mixed);
		r = craft_recipe_book_find(g->recipes, grid, 2);
		g_assert_nonnull(r);
		craft_recipe_get_result(r, &out);
		g_assert_cmpuint(out.item, ==, ID("crafting_table"));
		/* not with something else among them */
		mixed[3] = ID("dirt");
		fill(grid, 4, mixed);
		g_assert_null(craft_recipe_book_find(g->recipes, grid, 2));
		/* nor where what comes out goes by the wood: two of one make one
		 * thing, two of the other another, one of each nothing */
		{
			guint16 bb[2] = { B, B };
			guint16 jj[2] = { J, J };
			guint16 row[4] = { B, B, 0, 0 };
			guint16 bj[4] = { B, J, 0, 0 };
			g_autoptr(CraftRecipe) one = craft_shaped_recipe_new(2, 1, bb);
			g_autoptr(CraftRecipe) two = craft_shaped_recipe_new(2, 1, jj);

			craft_recipe_set_result(one, ID("dirt"), 1);
			craft_recipe_set_result(two, ID("stone"), 1);
			craft_recipe_book_add(g->recipes, one);
			craft_recipe_book_add(g->recipes, two);
			fill(grid, 4, row);
			g_assert_nonnull(craft_recipe_book_find(g->recipes, grid, 2));
			fill(grid, 4, bj);
			g_assert_null(craft_recipe_book_find(g->recipes, grid, 2));
		}
	}
	/* bronze: three copper and a tin, in any order */
	{
		guint16 Cu = ID("copper_ingot");
		guint16 ids[4] = { Cu, ID("tin_ingot"), Cu, Cu };

		fill(grid, 4, ids);
		r = craft_recipe_book_find(g->recipes, grid, 2);
		g_assert_nonnull(r);
		craft_recipe_get_result(r, &out);
		g_assert_cmpuint(out.item, ==, ID("bronze_ingot"));
		g_assert_cmpuint(out.count, ==, 4);
	}
}

/* data/tags.yaml loads, and an unknown tag in a recipe is an error */
static void
test_tags(
	Game          *g,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GHashTable) tags = craft_item_tags_load(g->items, NULL, &error);
	g_autofree gchar *dir = g_dir_make_tmp("craft-tags-XXXXXX", NULL);
	g_autofree gchar *recipes = g_build_filename(dir, "recipes", NULL);
	g_autofree gchar *file = g_build_filename(recipes, "bad.yaml", NULL);
	g_autoptr(CraftRecipeBook) book = NULL;
	GPtrArray *planks;

	(void)data;
	g_assert_no_error(error);
	planks = g_hash_table_lookup(tags, "planks");
	g_assert_nonnull(planks);
	g_assert_cmpuint(planks->len, ==, 5);
	g_assert_cmpuint(g_hash_table_size(tags), >=, 4);

	g_assert_cmpint(g_mkdir_with_parents(recipes, 0755), ==, 0);
	g_assert_true(g_file_set_contents(file, "recipes:\n  - { type: shapeless, ingredients: [\"#nope\"], result: stick }\n",
	                                  -1, NULL));
	book = craft_recipe_book_load(g->items, dir, &error);
	g_assert_null(book);
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY);
	g_clear_error(&error);
	/* (0.97) a folder's own tags: a new one, and one more in ours; both work
	 * in its recipes, next to the game's own members */
	{
		g_autofree gchar *own = g_build_filename(dir, "tags.yaml", NULL);
		g_autoptr(CraftRecipeBook) both = NULL;
		CraftItemStack grid[4];

		g_assert_true(g_file_set_contents(own, "tags:\n  gems: [coal, flint]\n  planks: [oak_planks, dirt]\n", -1, NULL));
		g_assert_true(g_file_set_contents(file, "recipes:\n  - { type: shapeless, ingredients: [\"#gems\", \"#gems\", \"#planks\"], result: stick }\n",
		                                  -1, NULL));
		both = craft_recipe_book_load(g->items, dir, &error);
		g_assert_no_error(error);
		/* two gems by five planks and the dirt, oak only once */
		g_assert_cmpuint(craft_recipe_book_get_count(both), ==, 12);
		memset(grid, 0, sizeof(grid));
		grid[0].item = ID("coal");
		grid[1].item = ID("flint");
		grid[2].item = ID("dirt");
		grid[0].count = grid[1].count = grid[2].count = 1;
		g_assert_nonnull(craft_recipe_book_find(both, grid, 2));
		grid[2].item = ID("birch_planks");
		g_assert_nonnull(craft_recipe_book_find(both, grid, 2));
		g_remove(own);
	}
	g_remove(file);
	g_rmdir(recipes);
	g_rmdir(dir);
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

/* data/smelting.yaml: recipes and fuels by name, in ticks */
static void
test_smelting_table(
	Game          *g,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftSmeltingTable) t = craft_smelting_table_load(g->items, NULL, &error);
	const CraftSmeltingRecipe *r;

	(void)data;
	g_assert_no_error(error);
	r = craft_smelting_table_lookup(t, craft_item_registry_lookup(g->items, "raw_iron"));
	g_assert_nonnull(r);
	g_assert_cmpuint(r->result, ==, craft_item_registry_lookup(g->items, "iron_ingot"));
	g_assert_cmpuint(r->ticks, ==, 200);
	g_assert_cmpuint(craft_smelting_table_get_fuel(t, craft_item_registry_lookup(g->items, "coal")), ==, 1600);
	g_assert_cmpuint(craft_smelting_table_get_fuel(t, craft_item_registry_lookup(g->items, "dirt")), ==, 0);
	g_assert_null(craft_smelting_table_lookup(t, craft_item_registry_lookup(g->items, "dirt")));
}

static void
count_changed(
	CraftBlockEntity *e,
	guint            *n
){
	(void)e;
	(*n)++;
}

/* a furnace step by step: lights fuel, cooks, cools without fuel, saves */
static void
test_furnace_step(
	Game          *g,
	gconstpointer  data
){
	g_autoptr(CraftSmeltingTable) t = craft_smelting_table_new();
	g_autoptr(CraftBlockEntity) e = NULL;
	g_autoptr(CraftBlockEntity) copy = NULL;
	g_autoptr(GVariant) saved = NULL;
	CraftInventory *inv;
	CraftSmeltingRecipe r = { 0, 0, 1, 3 };
	CraftItemStack in = { 0, 2, 0, 0 };
	CraftItemStack fuel = { 0, 1, 0, 0 };
	guint16 stick = craft_item_registry_lookup(g->items, "stick");
	guint changed = 0;
	guint i;

	(void)data;
	r.input = craft_item_registry_lookup(g->items, "raw_iron");
	r.result = craft_item_registry_lookup(g->items, "iron_ingot");
	craft_smelting_table_add(t, &r);
	craft_smelting_table_set_fuel(t, stick, 5);
	in.item = r.input;
	fuel.item = stick;

	e = craft_block_entity_new_for_block("furnace", g->items, t);
	g_assert_true(CRAFT_IS_FURNACE(e));
	g_assert_null(craft_block_entity_new_for_block("stone", g->items, t));
	g_signal_connect(e, "changed", G_CALLBACK(count_changed), &changed);
	g_assert_true(craft_block_entity_accepts(e, CRAFT_FURNACE_INPUT, r.input));
	g_assert_false(craft_block_entity_accepts(e, CRAFT_FURNACE_INPUT, stick));
	g_assert_true(craft_block_entity_accepts(e, CRAFT_FURNACE_FUEL, stick));
	g_assert_false(craft_block_entity_accepts(e, CRAFT_FURNACE_OUTPUT, r.result));

	/* nothing to do without input */
	inv = craft_block_entity_get_inventory(e);
	craft_inventory_set(inv, CRAFT_FURNACE_FUEL, &fuel);
	g_assert_false(craft_furnace_step(CRAFT_FURNACE(e)));
	g_assert_cmpuint(craft_inventory_get(inv, CRAFT_FURNACE_FUEL)->count, ==, 1);

	/* three ticks an ingot; the stick burns five */
	craft_inventory_set(inv, CRAFT_FURNACE_INPUT, &in);
	for (i = 0; i < 3; i++)
		g_assert_true(craft_furnace_step(CRAFT_FURNACE(e)));
	g_assert_true(craft_item_stack_is_empty(craft_inventory_get(inv, CRAFT_FURNACE_FUEL)));
	g_assert_cmpuint(craft_inventory_get(inv, CRAFT_FURNACE_OUTPUT)->item, ==, r.result);
	g_assert_cmpuint(craft_inventory_get(inv, CRAFT_FURNACE_OUTPUT)->count, ==, 1);
	g_assert_cmpuint(craft_inventory_get(inv, CRAFT_FURNACE_INPUT)->count, ==, 1);
	g_assert_true(craft_furnace_is_burning(CRAFT_FURNACE(e)));
	g_assert_cmpuint(changed, >, 0);

	/* two more ticks of fire, then it is out with the second ingot unfinished */
	craft_furnace_step(CRAFT_FURNACE(e));
	craft_furnace_step(CRAFT_FURNACE(e));
	g_assert_false(craft_furnace_is_burning(CRAFT_FURNACE(e)));
	g_assert_cmpuint(craft_inventory_get(inv, CRAFT_FURNACE_OUTPUT)->count, ==, 1);

	/* state survives save and load */
	saved = g_variant_ref_sink(craft_block_entity_save(e));
	copy = craft_block_entity_new_for_block("furnace", g->items, t);
	craft_block_entity_load(copy, saved);
	inv = craft_block_entity_get_inventory(copy);
	g_assert_cmpuint(craft_inventory_get(inv, CRAFT_FURNACE_OUTPUT)->item, ==, r.result);
	g_assert_cmpuint(craft_inventory_get(inv, CRAFT_FURNACE_INPUT)->count, ==, 1);
	/* the half-done ingot cools off */
	g_assert_true(craft_furnace_step(CRAFT_FURNACE(copy)));
	g_assert_false(craft_furnace_step(CRAFT_FURNACE(copy)));
}

/* chunk block data goes to disk per section and comes back */
static void
test_block_data_store(
	Game          *g,
	gconstpointer  data
){
	g_autofree gchar *root = g_dir_make_tmp("craft-blockdata-XXXXXX", NULL);
	g_autofree gchar *dir = g_build_filename(root, "blockdata", NULL);
	g_autofree gchar *file = g_build_filename(dir, "s.-1.0.gvariant", NULL);
	g_autoptr(GError) error = NULL;
	GVariant *v;

	(void)g;
	(void)data;
	{
		g_autoptr(CraftBlockDataStore) store = craft_block_data_store_new(dir);

		/* chunk (-1, 2, 3) is in section (-1, 0) */
		craft_block_data_store_save_chunk(store, -1, 2, 3,
		                                  g_variant_new_parsed("([(-5, 70, 100, 'chest', {'x': <7>})], [(-5, 71, 100, uint32 4)])"));
		g_assert_true(craft_block_data_store_flush(store, &error));
		g_assert_no_error(error);
		g_assert_true(g_file_test(file, G_FILE_TEST_EXISTS));
	}
	{
		g_autoptr(CraftBlockDataStore) store = craft_block_data_store_new(dir);
		g_autoptr(GVariant) back = craft_block_data_store_load_chunk(store, -1, 2, 3, &error);
		g_autoptr(GVariant) none = craft_block_data_store_load_chunk(store, -1, 2, 2, &error);

		g_assert_no_error(error);
		g_assert_nonnull(back);
		g_assert_null(none);
		v = g_variant_get_child_value(back, 0);
		g_assert_cmpuint(g_variant_n_children(v), ==, 1);
		g_variant_unref(v);

		/* emptying the only chunk removes the file */
		craft_block_data_store_save_chunk(store, -1, 2, 3, NULL);
		g_assert_true(craft_block_data_store_flush(store, &error));
		g_assert_false(g_file_test(file, G_FILE_TEST_EXISTS));
	}
	g_rmdir(dir);
	g_rmdir(root);
}

/* reservoirs are a pure function of the seed: same answer twice, inside the world */
static void
test_oil_reservoirs(
	Game          *g,
	gconstpointer  data
){
	CraftOilReservoir a;
	CraftOilReservoir b;
	guint found = 0;
	gint cx;
	gint cz;

	(void)g;
	(void)data;
	for (cz = -8; cz < 8; cz++)
		for (cx = -8; cx < 8; cx++)
		{
			if (!craft_oil_reservoir_in_cell(1234, cx, cz, -256, &a))
				continue;
			found++;
			g_assert_true(craft_oil_reservoir_in_cell(1234, cx, cz, -256, &b));
			g_assert_cmpint(a.center[0], ==, b.center[0]);
			g_assert_cmpint(a.center[1], ==, b.center[1]);
			g_assert_cmpint(a.center[2], ==, b.center[2]);
			g_assert_cmpint(a.radius_h, ==, b.radius_h);
			g_assert_cmpuint(a.volume, ==, b.volume);
			g_assert_cmpint(a.grade, ==, b.grade);
			/* inside its cell, below sea level, above the bedrock band */
			g_assert_cmpint(a.center[0] - a.radius_h, >=, cx * CRAFT_OIL_CELL);
			g_assert_cmpint(a.center[0] + a.radius_h, <, (cx + 1) * CRAFT_OIL_CELL);
			g_assert_cmpint(a.center[1] + a.radius_v, <, 64);
			g_assert_cmpint(a.center[1] - a.radius_v, >, -256 + 5);
			g_assert_true(craft_oil_reservoir_contains(&a, a.center[0], a.center[1], a.center[2]));
			g_assert_false(craft_oil_reservoir_contains(&a, a.center[0], a.center[1] + a.radius_v + 1, a.center[2]));
			g_assert_true(craft_oil_reservoir_under(1234, a.center[0], a.center[2], -256, &b));
			g_assert_cmpuint(a.volume, >, 0);
		}
	/* about 40 % of 256 cells */
	g_assert_cmpuint(found, >, 60);
	g_assert_cmpuint(found, <, 150);
	/* a shallow world still keeps them off its floor */
	if (craft_oil_reservoir_in_cell(1234, 0, 0, -64, &a))
		g_assert_cmpint(a.center[1] - a.radius_v, >, -64 + 5);
}

/* data/refining.yaml: per-grade products */
static void
test_refining_table(
	Game          *g,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftRefiningTable) t = craft_refining_table_load(NULL, &error);
	GHashTable *sweet;

	(void)g;
	(void)data;
	g_assert_no_error(error);
	g_assert_cmpuint(craft_refining_table_get_batch(t), ==, 100);
	sweet = craft_refining_table_products(t, "sweet_crude");
	g_assert_nonnull(sweet);
	g_assert_cmpuint(GPOINTER_TO_UINT(g_hash_table_lookup(sweet, g_intern_static_string("diesel"))), ==, 25);
	g_assert_null(craft_refining_table_products(t, "water"));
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

/*
 * the tech tree (0.44): data/research.yaml loads; every node is reachable
 * from nothing, needs only earlier nodes and has samples and a time; an
 * item is unlocked by one node only; the rocket and the pad come last.
 * A tree naming a later node, an unknown era or a repeated id is refused.
 */
static void
test_research(
	Game          *g,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftResearchTable) t = craft_research_table_load(NULL, g->items, &error);
	g_autofree guint8 *done = NULL;
	guint n;
	guint i;
	guint k;
	guint reached = 0;
	gboolean more = TRUE;

	(void)data;
	g_assert_no_error(error);
	n = craft_research_table_get_count(t);
	g_assert_cmpuint(n, >=, 20);
	g_assert_cmpstr(craft_research_table_get_era(t, 0), ==, "primitive");
	for (i = 0; i < n; i++)
	{
		const CraftResearchNode *node = craft_research_table_get(t, i);

		g_assert_cmpuint(node->index, ==, i);
		g_assert_cmpuint(node->n_samples, >, 0);
		g_assert_cmpfloat(node->seconds, >, 0.0);
		for (k = 0; k < node->requires->len; k++)
			g_assert_cmpuint(g_array_index(node->requires, guint, k), <, i);
		for (k = 0; k < node->unlocks->len; k++)
		{
			guint16 item = g_array_index(node->unlocks, guint16, k);

			g_assert_cmpuint(item, !=, CRAFT_ITEM_NONE);
			g_assert_true(craft_research_table_unlocked_by(t, item) == node);
		}
		g_assert_true(craft_research_table_lookup(t, node->id) == node);
	}
	/* everything is reachable, one node at a time */
	done = g_new0(guint8, n);
	while (more)
	{
		more = FALSE;
		for (i = 0; i < n; i++)
			if (!done[i] && craft_research_node_available(craft_research_table_get(t, i), done))
			{
				done[i] = 1;
				reached++;
				more = TRUE;
			}
	}
	g_assert_cmpuint(reached, ==, n);
	/* the satellite is the orbit era's, the Moon (0.52) the last era; free things stay free */
	g_assert_nonnull(craft_research_table_unlocked_by(t, ID("satellite")));
	g_assert_cmpuint(craft_research_table_unlocked_by(t, ID("satellite"))->era, ==,
	                 craft_research_table_get_n_eras(t) - 3);
	g_assert_nonnull(craft_research_table_unlocked_by(t, ID("fusion_reactor")));
	g_assert_cmpuint(craft_research_table_unlocked_by(t, ID("fusion_reactor"))->era, ==,
	                 craft_research_table_get_n_eras(t) - 2);
	/* and Mars (0.79) after it */
	g_assert_cmpuint(craft_research_table_unlocked_by(t, ID("fusion_drive"))->era, ==,
	                 craft_research_table_get_n_eras(t) - 1);
	g_assert_nonnull(craft_research_table_unlocked_by(t, ID("launch_pad")));
	g_assert_null(craft_research_table_unlocked_by(t, ID("oak_planks")));
	g_assert_null(craft_research_table_unlocked_by(t, ID("crafting_table")));

	/* broken trees */
	{
		static const gchar *const bad[] = {
			"eras: [a]\nnodes:\n  - { id: x, name: X, era: a, requires: [beta], samples: { stick: 1 }, seconds: 1, unlocks: [] }\n"
			"  - { id: beta, name: Y, era: a, requires: [], samples: { stick: 1 }, seconds: 1, unlocks: [] }\n",
			"eras: [a]\nnodes:\n  - { id: x, name: X, era: b, requires: [], samples: { stick: 1 }, seconds: 1, unlocks: [] }\n",
			"eras: [a]\nnodes:\n  - { id: x, name: X, era: a, requires: [], samples: { stick: 1 }, seconds: 1, unlocks: [] }\n"
			"  - { id: x, name: X2, era: a, requires: [], samples: { stick: 1 }, seconds: 1, unlocks: [] }\n",
			NULL
		};
		g_autofree gchar *dir = g_dir_make_tmp("craft-research-XXXXXX", NULL);
		g_autofree gchar *path = g_build_filename(dir, "research.yaml", NULL);

		for (i = 0; bad[i] != NULL; i++)
		{
			g_autoptr(GError) e = NULL;
			g_autoptr(CraftResearchTable) b = NULL;

			g_assert_true(g_file_set_contents(path, bad[i], -1, NULL));
			b = craft_research_table_load(dir, g->items, &e);
			g_assert_null(b);
			g_assert_error(e, CRAFT_ERROR, CRAFT_ERROR_REGISTRY);
		}
		g_remove(path);
		g_rmdir(dir);
	}
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/game/items", Game, NULL, game_setup, test_items, game_teardown);
	g_test_add("/game/art", Game, NULL, game_setup, test_art, game_teardown);
	g_test_add("/game/refinery-tap", Game, NULL, game_setup, test_refinery_tap, game_teardown);
	g_test_add("/game/facing", Game, NULL, game_setup, test_facing, game_teardown);
	g_test_add("/game/materials", Game, NULL, game_setup, test_materials, game_teardown);
	g_test_add("/game/inventory-add", Game, NULL, game_setup, test_inventory_add, game_teardown);
	g_test_add("/game/inventory-click", Game, NULL, game_setup, test_inventory_click, game_teardown);
	g_test_add("/game/recipes", Game, NULL, game_setup, test_recipes, game_teardown);
	g_test_add("/game/tags", Game, NULL, game_setup, test_tags, game_teardown);
	g_test_add("/game/explosion-and-collapse", Game, NULL, game_setup, test_explosion_and_collapse, game_teardown);
	g_test_add("/game/collapse-rigid", Game, NULL, game_setup, test_collapse_rigid, game_teardown);
	g_test_add("/game/smelting-table", Game, NULL, game_setup, test_smelting_table, game_teardown);
	g_test_add("/game/furnace-step", Game, NULL, game_setup, test_furnace_step, game_teardown);
	g_test_add("/game/block-data-store", Game, NULL, game_setup, test_block_data_store, game_teardown);
	g_test_add("/game/oil-reservoirs", Game, NULL, game_setup, test_oil_reservoirs, game_teardown);
	g_test_add("/game/refining-table", Game, NULL, game_setup, test_refining_table, game_teardown);
	g_test_add("/game/falling-sand", Game, NULL, game_setup, test_falling_sand, game_teardown);
	g_test_add("/game/research", Game, NULL, game_setup, test_research, game_teardown);
	return g_test_run();
}
