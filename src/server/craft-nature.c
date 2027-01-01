/* craft-nature.c - growing things, loot chests, farming and beds
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The world-side rules added with the overworld (0.15):
 *
 *   - random ticks: every region tick a few random blocks of each loaded
 *     chunk get a chance to change: wheat grows a stage, a sapling grows
 *     into the tree of its biome, sugar cane grows up to three high.
 *   - plants need ground: a plant (a cross-shaped block) whose support
 *     goes breaks and drops.
 *   - farming: a hoe tills dirt or grass into farmland; seeds plant wheat
 *     on farmland; ripe wheat drops wheat and seeds.
 *   - loot chests: a generated `loot_chest` becomes a real chest, filled
 *     from data/loot.yaml, the first time it is opened or broken.
 *   - beds: using one at night sets the player's spawn and lies them
 *     down; when every player in the world sleeps, morning comes.
 *
 * Everything here runs on the thread ticking the region it touches,
 * except craft_nature_sleep_check() (the global tick, between region
 * ticks, when sessions are not being ticked).
 */

#include "librecraft.h"
#include "craft-server-private.h"

#include <yaml-glib.h>
#include <string.h>

#define GARAGE_WIDTH  (12)   /* columns to either side that move with a garage door */
#define GARAGE_HEIGHT (8)

/* (0.123: 3, which a block of 16 x 16 x 16 has elsewhere.  A chunk here is eight
 * of those: wheat took an hour to ripen, and a sapling as long) */
#define RANDOM_TICKS_PER_CHUNK (8)
#define AIR_TICKS_PER_CHUNK    (3)     /* of those, how many clean the air: as ever */
#define GROWING_TICKS          (10)    /* ticks between two looks for chunks with something that grows */
#define GROWING_LOOKS          (64u)   /* chunks looked through in one */
#define NIGHT_START            (13000)
#define NIGHT_END              (23000)
#define MORNING                (24000 + 0)

/* Fix: CWE-674 — craft_nature_support() re-enters itself through block_changed
 * (a cane stack breaks one block per level); bound the nesting so a tall player-built
 * stack cannot exhaust a region thread's stack.  Cane left floating at the bound is
 * broken later by its own random tick. */
#define MAX_SUPPORT_DEPTH      (64)

/* Fix: CWE-400/CWE-190 — loot file limits: a table has at most this many entries,
 * weights/counts/rolls are clamped, so the weight total can never overflow */
#define MAX_LOOT_ENTRIES       (1024)
#define MAX_LOOT_WEIGHT        (65535)
#define MAX_LOOT_ROLLS         (64)

/* region ticks run on pool threads, so the nesting counter is per thread */
static __thread guint support_depth = 0;

typedef struct
{
	guint16 item;
	guint   weight;
	guint   min;
	guint   max;
} LootEntry;

typedef struct
{
	guint   rolls_min;
	guint   rolls_max;
	GArray *entries;     /* LootEntry */
	guint   total;
	GArray *always;      /* LootEntry: in every one, besides what is rolled (0.97) */
} LootTable;

/* the tables a loot chest's state names (OwLoot, craft-overworld-private.h) */
/* by the index a generated container's low state byte holds: the same order
 * as OwLoot (src/common/world/craft-overworld-private.h); only append */
static const gchar *const loot_names[] = {
	NULL, "dungeon", "mineshaft", "pyramid", "cabin", "derrick", "lab", "tower",
	/* cities (0.56) */
	"house", "kitchen", "bedroom", "grocery", "convenience", "pharmacy", "gun_shop", "hardware",
	"police", "hospital", "office", "warehouse", "gas_station", "garage", "wreck", "dumpster",
	"military", "restaurant", "farm", "rail_parts",
	/* Mars (0.80, craft-mars-site.h) */
	"mars_base", "mars_lander",
	/* the line (0.97) */
	"car_repair"
};


static void
loot_table_free(
	gpointer data
){
	LootTable *t = data;

	g_array_unref(t->entries);
	g_array_unref(t->always);
	g_free(t);
}

/* one table of a loot file; %NULL with @error when it names no such item */
static LootTable *
read_table(
	CraftServer  *self,
	YamlMapping  *m,
	const gchar  *path,
	const gchar  *name_of_table,
	GError      **error
){
	YamlSequence *rolls = (m != NULL && yaml_mapping_has_member(m, "rolls")) ? yaml_mapping_get_sequence_member(m, "rolls") : NULL;
	static const gchar *const lists[] = { "entries", "always" };
	LootTable *t = g_new0(LootTable, 1);
	guint which;
	guint k;

	t->entries = g_array_new(FALSE, FALSE, sizeof(LootEntry));
	t->always = g_array_new(FALSE, FALSE, sizeof(LootEntry));
	/* Fix: CWE-190 — negative rolls wrapped to ~4 billion iterations (a hang when a chest opens) */
	t->rolls_min = (rolls != NULL && yaml_sequence_get_length(rolls) == 2)
	               ? (guint)CLAMP(yaml_sequence_get_int_element(rolls, 0), 0, MAX_LOOT_ROLLS) : 2;
	t->rolls_max = (rolls != NULL && yaml_sequence_get_length(rolls) == 2)
	               ? (guint)CLAMP(yaml_sequence_get_int_element(rolls, 1), 0, MAX_LOOT_ROLLS) : 4;
	t->rolls_max = MAX(t->rolls_max, t->rolls_min);
	for (which = 0; which < G_N_ELEMENTS(lists); which++)
	{
		YamlSequence *entries = (m != NULL && yaml_mapping_has_member(m, lists[which])) ? yaml_mapping_get_sequence_member(m, lists[which]) : NULL;

		for (k = 0; entries != NULL && k < yaml_sequence_get_length(entries) && k < MAX_LOOT_ENTRIES; k++)
		{
			YamlMapping *e = yaml_sequence_get_mapping_element(entries, k);
			LootEntry le;
			const gchar *name = (e != NULL) ? yaml_mapping_get_string_member(e, "item") : NULL;

			le.item = (name != NULL) ? craft_item_registry_lookup(self->items, name) : CRAFT_ITEM_NONE;
			if (le.item == CRAFT_ITEM_NONE)
			{
				loot_table_free(t);
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s: unknown item \"%s\"", path,
				            name_of_table, name != NULL ? name : "");
				return NULL;
			}
			le.weight = yaml_mapping_has_member(e, "weight") ? (guint)CLAMP(yaml_mapping_get_int_member(e, "weight"), 1, MAX_LOOT_WEIGHT) : 1;
			le.min = yaml_mapping_has_member(e, "min") ? (guint)CLAMP(yaml_mapping_get_int_member(e, "min"), 1, G_MAXUINT16) : 1;
			le.max = yaml_mapping_has_member(e, "max") ? (guint)CLAMP(yaml_mapping_get_int_member(e, "max"), (gint64)le.min, G_MAXUINT16) : le.min;
			if (which == 1)
			{
				g_array_append_val(t->always, le);
				continue;
			}
			t->total += le.weight;
			g_array_append_val(t->entries, le);
		}
	}
	return t;
}

/**
 * craft_nature_loot_new: (skip)
 *
 * Returns: (transfer full): no loot at all, for craft_nature_loot_add()
 */
GHashTable *
craft_nature_loot_new(void)
{
	return g_hash_table_new_full(g_str_hash, g_str_equal, g_free, loot_table_free);
}

/**
 * craft_nature_loot_add: (skip)
 * @self: the server
 * @loot: tables
 * @path: a loot file, the game's or a mod's
 * @error: return location for a #GError
 *
 * Adds a file's tables.  One there already gets the new entries beside
 * its own; `replace: true` in it throws the old ones out.  Nothing is
 * added from a file with a mistake in it.
 *
 * Returns: whether the file was right
 */
gboolean
craft_nature_loot_add(
	CraftServer  *self,
	GHashTable   *loot,
	const gchar  *path,
	GError      **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GHashTable) fresh = craft_nature_loot_new();
	g_autoptr(GHashTable) replace = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *tables;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint i;

	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	tables = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
	         ? yaml_mapping_get_mapping_member(yaml_node_get_mapping(root), "tables") : NULL;
	/* 1. read them all */
	for (i = 0; tables != NULL && i < yaml_mapping_get_size(tables); i++)
	{
		YamlNode *tn = yaml_mapping_get_value(tables, i);
		/* Fix: CWE-476 — a table that is not a mapping must not reach the getters */
		YamlMapping *m = (tn != NULL && yaml_node_get_node_type(tn) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(tn) : NULL;
		const gchar *name = yaml_mapping_get_key(tables, i);
		LootTable *t = read_table(self, m, path, name, error);

		if (t == NULL)
			return FALSE;
		g_hash_table_replace(fresh, g_strdup(name), t);
		if (m != NULL && yaml_mapping_has_member(m, "replace") && yaml_mapping_get_boolean_member(m, "replace"))
			g_hash_table_add(replace, g_strdup(name));
	}
	/* 2. then put them in */
	g_hash_table_iter_init(&iter, fresh);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		LootTable *have = g_hash_table_lookup(loot, k);
		LootTable *t = v;

		if (have != NULL && !g_hash_table_contains(replace, k))
		{
			/* more to choose from; how many are drawn stays as it was */
			if (have->entries->len + t->entries->len <= MAX_LOOT_ENTRIES)
			{
				g_array_append_vals(have->entries, t->entries->data, t->entries->len);
				have->total += t->total;
			}
			if (have->always->len + t->always->len <= MAX_LOOT_ENTRIES)
				g_array_append_vals(have->always, t->always->data, t->always->len);
			continue;
		}
		g_hash_table_iter_steal(&iter);
		g_hash_table_replace(loot, k, t);
	}
	return TRUE;
}

/**
 * craft_nature_init: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Loads data/loot.yaml (a missing file is no loot).
 *
 * Returns: %FALSE when the loot file is broken
 */
gboolean
craft_nature_init(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "loot.yaml", NULL);

	self->loot = craft_nature_loot_new();
	return !g_file_test(path, G_FILE_TEST_EXISTS) || craft_nature_loot_add(self, self->loot, path, error);
}

/* puts one entry in a random empty slot: chests look rummaged, not packed */
static void
put_entry(
	CraftServer     *self,
	CraftInventory  *inv,
	const LootEntry *e,
	GRand           *rand
){
	const CraftItemDef *def = craft_item_registry_get(self->items, e->item);
	guint size = craft_inventory_get_size(inv);
	CraftItemStack st = { 0, 0, 0, 0 };
	guint tries;

	st.item = e->item;
	st.count = (guint16)g_rand_int_range(rand, (gint32)e->min, (gint32)e->max + 1);
	st.count = (guint16)MIN(st.count, (def != NULL) ? def->max_stack : 64);
	st.damage = 0;
	for (tries = 0; tries < size; tries++)
	{
		guint slot = (guint)g_rand_int_range(rand, 0, (gint32)size);

		if (craft_item_stack_is_empty(craft_inventory_get(inv, slot)))
		{
			craft_inventory_set(inv, slot, &st);
			break;
		}
	}
}

/* fills random slots of @inv from a loot table, @rich times as many as it says */
static void
fill_loot(
	CraftServer    *self,
	CraftInventory *inv,
	const gchar    *table,
	guint32         seed,
	gdouble         rich
){
	LootTable *t = (table != NULL) ? g_hash_table_lookup(self->loot, table) : NULL;
	g_autoptr(GRand) rand = g_rand_new_with_seed(seed);
	guint size = craft_inventory_get_size(inv);
	guint rolls;
	guint r;

	if (t == NULL || size == 0)
		return;
	/* what is in every one goes in first, while there is room for sure */
	for (r = 0; r < t->always->len; r++)
		put_entry(self, inv, &g_array_index(t->always, LootEntry, r), rand);
	if (t->total == 0)
		return;
	rolls = (guint)g_rand_int_range(rand, (gint32)t->rolls_min, (gint32)t->rolls_max + 1);
	/* further along an endless line there is more to find (0.75) */
	if (rich > 0.0 && rich != 1.0)
	{
		gdouble more = MIN(rolls * rich, 256.0);

		rolls = (guint)floor(more);
		if (g_rand_double(rand) < more - floor(more))
			rolls++;
	}
	for (r = 0; r < rolls; r++)
	{
		guint pick = (guint)g_rand_int_range(rand, 0, (gint32)t->total);
		guint k;

		for (k = 0; k < t->entries->len; k++)
		{
			LootEntry *e = &g_array_index(t->entries, LootEntry, k);

			if (pick < e->weight)
			{
				put_entry(self, inv, e, rand);
				break;
			}
			pick -= e->weight;
		}
	}
}

/**
 * craft_nature_fill_loot: (skip)
 * @self: the server
 * @inv: the chest's inventory
 * @table: a table name
 * @seed: makes the result reproducible
 *
 * Fills random slots of @inv from a loot table.
 */
void
craft_nature_fill_loot(
	CraftServer    *self,
	CraftInventory *inv,
	const gchar    *table,
	guint32         seed
){
	fill_loot(self, inv, table, seed, 1.0);
}

/* the same for a container the generator put at (@x, @y, @z): by its table's
 * number, and richer where the place is (0.75).  All three coordinates count
 * (0.97): the lower half of a block's key has no x in it, and a wall of
 * lockers held seven times the same */
static void
fill_found(
	CraftServer    *self,
	CraftInventory *inv,
	guint           table,
	gint            x,
	gint            y,
	gint            z
){
	gdouble rich = 1.0;

	if (self->generator != NULL)
		craft_world_generator_zone_at(self->generator, x, z, &rich, NULL);
	fill_loot(self, inv, (table < G_N_ELEMENTS(loot_names)) ? loot_names[table] : NULL,
	          lrg_voxel_hash3(x, y, z, (guint32)self->level->seed ^ 0x10075eedu), rich);
}
/* ── helpers ─────────────────────────────────────────────────────────── */

static guint16
block(
	CraftServer *self,
	const gchar *name
){
	return lrg_voxel_block_registry_lookup(self->registry, name);
}

static gboolean
is_named(
	CraftServer *self,
	guint16      id,
	const gchar *name
){
	return id != LRG_VOXEL_AIR && g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, id), name) == 0;
}

/**
 * craft_nature_is_grass: (skip)
 * @self: the server
 * @id: a block
 *
 * Grass of any climate (0.46): plain grass and the meadow, dry, tundra
 * and marsh grass the overworld2 generator lays.  Plants grow on all of
 * them, hoes till them and animals spawn on them.
 *
 * Returns: whether @id is a grass block
 */
gboolean
craft_nature_is_grass(
	CraftServer *self,
	guint16      id
){
	const gchar *name;

	if (id == LRG_VOXEL_AIR)
		return FALSE;
	name = lrg_voxel_block_registry_get_name(self->registry, id);
	return g_strcmp0(name, "grass") == 0 || g_strcmp0(name, "meadow_grass") == 0 || g_strcmp0(name, "dry_grass") == 0 ||
	       g_strcmp0(name, "tundra_grass") == 0 || g_strcmp0(name, "marsh_grass") == 0;
}

static gboolean
is_plant(
	CraftServer *self,
	guint16      id
){
	return id != LRG_VOXEL_AIR && lrg_voxel_block_registry_get_shape(self->registry, id) == LRG_VOXEL_SHAPE_CROSS &&
	       !is_named(self, id, "cobweb");
}

static void
set_block(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          id,
	guint16          state
){
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	CraftBlockEdit e;

	e.x = x;
	e.y = y;
	e.z = z;
	e.old_id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	e.new_id = id;
	lrg_voxel_world_set_voxel(region->world, x, y, z, id);
	lrg_voxel_world_set_state(region->world, x, y, z, state);
	g_array_append_val(edits, e);
	craft_region_apply_edits(self, region, edits, 0.0);
}

static gboolean
loaded(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	return lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT);
}

static void
spawn_drop(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          item,
	guint16          count
){
	CraftItemStack st = { item, count, 0, 0 };
	gdouble pos[3] = { x + 0.5, y + 0.3, z + 0.5 };

	if (item != CRAFT_ITEM_NONE && count > 0)
		craft_region_spawn_item(self, region, pos, &st, NULL);
}

/* ── plants ──────────────────────────────────────────────────────────── */

/**
 * craft_nature_can_place: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @id: the block to place
 *
 * Plants need ground: a sapling or flower on soil, sugar cane on sand,
 * soil or more cane, mushrooms on anything solid.  Other blocks always
 * may go.
 *
 * Returns: whether @id may stand at (@x, @y, @z)
 */
gboolean
craft_nature_can_place(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          id
){
	guint16 below;

	if (!is_plant(self, id) && !is_named(self, id, "sugar_cane"))
		return TRUE;
	below = lrg_voxel_world_get_voxel(region->world, x, y - 1, z);
	if (is_named(self, id, "sugar_cane"))
		return is_named(self, below, "sugar_cane") || is_named(self, below, "sand") || is_named(self, below, "red_sand") ||
		       is_named(self, below, "dirt") || craft_nature_is_grass(self, below);
	if (is_named(self, id, "red_mushroom") || is_named(self, id, "brown_mushroom") || is_named(self, id, "dead_bush"))
		return lrg_voxel_block_registry_is_collidable(self->registry, below);
	return craft_nature_is_grass(self, below) || is_named(self, below, "dirt") || is_named(self, below, "podzol") ||
	       is_named(self, below, "farmland") || is_named(self, below, "moss_block") || is_named(self, below, "mud");
}

/**
 * craft_nature_support: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Called when the block at (@x, @y, @z) stopped being solid: a plant
 * standing on it breaks and drops (so does a cane stack, one at a time,
 * as each break calls this again for the block above).
 */
void
craft_nature_support(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 above;
	g_autoptr(GArray) drops = NULL;
	guint i;

	if (support_depth >= MAX_SUPPORT_DEPTH || !loaded(region, x, y + 1, z))
		return;
	above = lrg_voxel_world_get_voxel(region->world, x, y + 1, z);
	if (!is_plant(self, above) && !is_named(self, above, "sugar_cane"))
		return;
	if (lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(region->world, x, y, z)))
		return;
	if (self->crops != NULL && craft_crop_table_for_block(self->crops, above) != NULL)
		craft_farming_support_drop(self, region, x, y + 1, z, craft_crop_table_for_block(self->crops, above));
	else
	{
		drops = craft_material_table_roll_drops(self->materials, above, NULL, g_random_int());
		for (i = 0; i < drops->len; i++)
			spawn_drop(self, region, x, y + 1, z, g_array_index(drops, CraftItemStack, i).item,
			           g_array_index(drops, CraftItemStack, i).count);
	}
	support_depth++;
	set_block(self, region, x, y + 1, z, LRG_VOXEL_AIR, 0);
	support_depth--;
}

/**
 * craft_nature_dig: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @old: the block broken
 * @state: its state
 *
 * Drops that depend on more than the block: wheat by its stage, a loot
 * chest with its loot.  Call before the block's normal drops.
 *
 * Returns: %TRUE when the drops were handled here (skip the normal ones)
 */
gboolean
craft_nature_dig(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          old,
	guint16          state
){
	/* crops (0.42, data/crops.yaml): their harvest by stage */
	if (self->crops != NULL && craft_crop_table_for_block(self->crops, old) != NULL)
	{
		craft_farming_dig(self, region, x, y, z, craft_crop_table_for_block(self->crops, old), state);
		return TRUE;
	}
	/* a generated container never opened (0.56): its loot falls with it */
	if (old != LRG_VOXEL_AIR && (state & 0xffu) != 0 &&
	    craft_block_entity_is_storage(lrg_voxel_block_registry_get_name(self->registry, old)))
	{
		g_autoptr(CraftInventory) inv = craft_inventory_new(CRAFT_STORAGE_SIZE, self->items);
		guint i;
		guint table = state & 0xffu;

		fill_found(self, inv, table, x, y, z);
		for (i = 0; i < craft_inventory_get_size(inv); i++)
		{
			const CraftItemStack *st = craft_inventory_get(inv, i);

			if (!craft_item_stack_is_empty(st))
				spawn_drop(self, region, x, y, z, st->item, st->count);
		}
		return FALSE;   /* the block itself drops as usual */
	}
	if (is_named(self, old, "loot_chest"))
	{
		g_autoptr(CraftInventory) inv = craft_inventory_new(27, self->items);
		guint i;
		guint table = state & 0xffu;

		fill_found(self, inv, table, x, y, z);
		for (i = 0; i < craft_inventory_get_size(inv); i++)
		{
			const CraftItemStack *st = craft_inventory_get(inv, i);

			if (!craft_item_stack_is_empty(st))
				spawn_drop(self, region, x, y, z, st->item, st->count);
		}
		spawn_drop(self, region, x, y, z, craft_item_registry_lookup(self->items, "chest"), 1);
		return TRUE;
	}
	return FALSE;
}

/* whether somebody's body is in a cell, feet or head */
static gboolean
stood_in(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint i;

#define IN(AT, W, H) ((AT)[0] + (W) > x && (AT)[0] - (W) < x + 1 && (AT)[2] + (W) > z && (AT)[2] - (W) < z + 1 && (AT)[1] < y + 1 && (AT)[1] + (H) > y)
	for (i = 0; i < region->sessions->len; i++)
	{
		const CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (!s->dead && s->mode != CRAFT_GAME_MODE_SPECTATOR && IN(s->pos, 0.25, 1.75))
			return TRUE;
	}
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gdouble at[3];
		gdouble w;
		gdouble h;

		if (!CRAFT_IS_MOB(e) || craft_entity_is_removed(e))
			continue;
		craft_entity_get_position(e, at);
		craft_entity_get_size(e, &w, &h);
		if (IN(at, w - 0.05, h - 0.05))
			return TRUE;
	}
#undef IN
	return FALSE;
}

/**
 * craft_nature_toggle_door: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Opens a door (0.56) or shuts it, with its other half above or below.
 * An airlock door (0.73) shuts by itself later.
 */
void
craft_nature_toggle_door(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	/* a wooden door or a reinforced one (0.58) */
	gboolean steel = id == block(self, "reinforced_door") || id == block(self, "reinforced_door_open");
	gboolean lock = id == block(self, "airlock_door") || id == block(self, "airlock_door_open");
	guint16 shut = block(self, lock ? "airlock_door" : steel ? "reinforced_door" : "door");
	guint16 open = block(self, lock ? "airlock_door_open" : steel ? "reinforced_door_open" : "door_open");
	guint16 to = (id == shut) ? open : shut;
	/* its own other half only, not a door standing on it */
	gint dy = craft_parts_other_half(self->parts, region->world, x, y, z, id);

	/* (0.97) not onto whoever stands in it: they were stuck in it for good
	 * when a townsman shut his door behind him */
	if (to == shut && (stood_in(region, x, y, z) || (dy != 0 && stood_in(region, x, y + dy, z))))
		return;
	set_block(self, region, x, y, z, to, lrg_voxel_world_get_state(region->world, x, y, z));
	if (dy != 0 && loaded(region, x, y + dy, z))
		set_block(self, region, x, y + dy, z, to, lrg_voxel_world_get_state(region->world, x, y + dy, z));
	if (lock && to == open)
		craft_space_door_opened(self, x, y, z);
}

/*
 * toggle_garage_door:
 *
 * A garage door (0.97) moves as one: every column of it beside the one used
 * rolls up into its topmost cell, which remembers how many hung below, or
 * comes down again as far as nothing stands in the way.
 */
static void
toggle_garage_door(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 shut = block(self, "garage_door");
	guint16 rolled = block(self, "garage_door_open");
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	guint16 facing = lrg_voxel_world_get_state(region->world, x, y, z) & 0xFF00u;
	gint dir;
	gint along;

	/* the way it runs: where more of it is */
	along = (lrg_voxel_world_get_voxel(region->world, x + 1, y, z) == id || lrg_voxel_world_get_voxel(region->world, x - 1, y, z) == id) ? 0 : 1;
	for (dir = -1; dir <= 1; dir += 2)
	{
		gint i;

		for (i = (dir < 0) ? 0 : 1; i < GARAGE_WIDTH; i++)
		{
			gint cx = x + ((along == 0) ? i * dir : 0);
			gint cz = z + ((along == 1) ? i * dir : 0);
			gint top = y;
			gint n;

			if (!loaded(region, cx, y, cz) || lrg_voxel_world_get_voxel(region->world, cx, y, cz) != id)
				break;
			/* Fix: CWE-862: one's own column at a border does not roll up the
			 * neighbour's (0.124) */
			if (!craft_claims_link_allows(self, x, z, cx, cz))
				break;
			if (id == shut)
			{
				while (top - y < GARAGE_HEIGHT && loaded(region, cx, top + 1, cz) && lrg_voxel_world_get_voxel(region->world, cx, top + 1, cz) == shut)
					top++;
				for (n = 0; n < GARAGE_HEIGHT && loaded(region, cx, top - n - 1, cz) &&
				     lrg_voxel_world_get_voxel(region->world, cx, top - n - 1, cz) == shut; n++)
					set_block(self, region, cx, top - n - 1, cz, LRG_VOXEL_AIR, 0);
				set_block(self, region, cx, top, cz, rolled, (guint16)(facing | (guint)n));
			}
			else
			{
				guint below = lrg_voxel_world_get_state(region->world, cx, top, cz) & 0xFFu;

				/* (in a low doorway the roll is where a head is) */
				if (stood_in(region, cx, top, cz))
					continue;
				for (n = 1; n <= (gint)MIN(below, (guint)GARAGE_HEIGHT) && loaded(region, cx, top - n, cz) &&
				     lrg_voxel_world_get_voxel(region->world, cx, top - n, cz) == LRG_VOXEL_AIR && !stood_in(region, cx, top - n, cz); n++)
					set_block(self, region, cx, top - n, cz, shut, facing);
				set_block(self, region, cx, top, cz, shut, facing);
			}
		}
	}
}

/**
 * craft_nature_swing_door: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Opens or shuts a door of any kind, a garage door too (0.124: by hand or
 * by a signal).
 */
void
craft_nature_swing_door(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);

	if (id == block(self, "garage_door") || id == block(self, "garage_door_open"))
	{
		gboolean up = id == block(self, "garage_door");

		toggle_garage_door(self, region, x, y, z);
		craft_region_sound_near(region, up ? "door_open" : "door_close", x + 0.5, y + 0.5, z + 0.5);
	}
	else
		craft_nature_toggle_door(self, region, x, y, z);
}

/* ── trees from saplings ─────────────────────────────────────────────── */

typedef struct
{
	const gchar *biome;  /* substring of the biome's name */
	const gchar *log;
	const gchar *leaves;
} SaplingTree;

static const SaplingTree sapling_trees[] = {
	{ "taiga", "spruce_log", "spruce_leaves" },
	{ "tundra", "spruce_log", "spruce_leaves" },
	{ "birch", "birch_log", "birch_leaves" },
	{ "savanna", "acacia_log", "acacia_leaves" },
	{ "jungle", "jungle_log", "jungle_leaves" },
	{ "oasis", "jungle_log", "jungle_leaves" },
};

/* grows a tree of the local biome's kind where a sapling stands */
static void
grow_sapling(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	const gchar *biome = craft_world_generator_biome_at(self->generator, x, z);
	const gchar *log = "oak_log";
	const gchar *leaves = "oak_leaves";
	guint16 log_id;
	guint16 leaves_id;
	gint height = 4 + g_random_int_range(0, 3);
	gint i;
	gint j;
	gint k;

	for (i = 0; biome != NULL && i < (gint)G_N_ELEMENTS(sapling_trees); i++)
		if (strstr(biome, sapling_trees[i].biome) != NULL)
		{
			log = sapling_trees[i].log;
			leaves = sapling_trees[i].leaves;
			break;
		}
	log_id = block(self, log);
	leaves_id = block(self, leaves);
	if (log_id == LRG_VOXEL_AIR || leaves_id == LRG_VOXEL_AIR)
		return;
	/* room to grow: the trunk's cells must be air (or the sapling) */
	for (k = 1; k < height + 2; k++)
		if (!loaded(region, x, y + k, z) || lrg_voxel_world_get_voxel(region->world, x, y + k, z) != LRG_VOXEL_AIR)
			return;
	for (i = -2; i <= 2; i++)
		for (j = -2; j <= 2; j++)
			for (k = height - 2; k <= height + 1; k++)
			{
				gint r = (k >= height) ? 1 : 2;

				if (abs(i) > r || abs(j) > r || (abs(i) == r && abs(j) == r && g_random_boolean()))
					continue;
				if (loaded(region, x + i, y + k, z + j) &&
				    lrg_voxel_world_get_voxel(region->world, x + i, y + k, z + j) == LRG_VOXEL_AIR)
					set_block(self, region, x + i, y + k, z + j, leaves_id, 0);
			}
	for (k = 0; k < height; k++)
		set_block(self, region, x, y + k, z, log_id, 0);
}

/* ── random ticks ────────────────────────────────────────────────────── */

/* one random tick; @force skips the chance (the /grow command) */
static void
random_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          id,
	gboolean         force
){
	const CraftCrop *crop = (self->crops != NULL) ? craft_crop_table_for_block(self->crops, id) : NULL;

	/* a crop (0.42): its own odds, scaled by weather, water, fertility */
	if (crop != NULL)
		craft_farming_grow(self, region, x, y, z, crop, force);
	else if (id == self->nature.sapling)
	{
		if (force || g_random_int_range(0, 6) == 0)
			grow_sapling(self, region, x, y, z);
	}
	else if (id == self->nature.sugar_cane)
	{
		gint h = 1;

		/* Fix: CWE-674 follow-up — cane the nesting bound left floating breaks here, one level per tick */
		if (!lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(region->world, x, y - 1, z)) &&
		    lrg_voxel_world_get_voxel(region->world, x, y - 1, z) != id)
		{
			craft_nature_support(self, region, x, y - 1, z);
			return;
		}
		while (h < 3 && lrg_voxel_world_get_voxel(region->world, x, y - h, z) == id)
			h++;
		if (h < 3 && loaded(region, x, y + 1, z) && lrg_voxel_world_get_voxel(region->world, x, y + 1, z) == LRG_VOXEL_AIR &&
		    (force || g_random_int_range(0, 4) == 0))
			set_block(self, region, x, y + 1, z, id, 0);
	}
	else if (id == self->nature.farmland)
	{
		guint16 above = lrg_voxel_world_get_voxel(region->world, x, y + 1, z);

		/* farmland under a solid block packs back into dirt */
		if (lrg_voxel_block_registry_is_collidable(self->registry, above))
			set_block(self, region, x, y, z, self->nature.dirt, 0);
		/* else its water, rest and salt (0.42) */
		else
			craft_farming_farmland_tick(self, region, x, y, z);
	}
}

/* what a block is to random ticks, by its id: a table, as names are slow to
 * compare thousands of times a tick */
static guint8 *
growing_table(
	CraftServer *self
){
	guint8 *table = g_new0(guint8, G_MAXUINT16 + 1);
	guint n = lrg_voxel_block_registry_get_count(self->registry);
	guint id;

	/* Fix: CWE-843 — a block this registry lacks has id 0 (air): it must not match "air" cells */
	for (id = 1; id < n && id <= G_MAXUINT16; id++)
	{
		const gchar *name = lrg_voxel_block_registry_get_name(self->registry, (guint16)id);

		if (id == self->nature.sapling || id == self->nature.sugar_cane || id == self->nature.farmland ||
		    (self->crops != NULL && craft_crop_table_for_block(self->crops, (guint16)id) != NULL))
			table[id] |= 1u;
		if (craft_nature_is_grass(self, (guint16)id) || (name != NULL && g_str_has_suffix(name, "_leaves")))
			table[id] |= 2u;
	}
	return table;
}

/* whether anything in a chunk is in @table.  Never part of its caller: the 64
 * KiB are only to be on the stack while it looks */
static G_NO_INLINE gboolean
has_growing(
	LrgVoxelChunk *chunk,
	const guint8  *table
){
	guint16 ids[LRG_VOXEL_CHUNK_VOLUME];
	guint16 id = LRG_VOXEL_AIR;
	guint any = 0;
	guint i;

	if (lrg_voxel_chunk_is_uniform(chunk, &id))
		return table[id] != 0;
	lrg_voxel_chunk_copy_ids(chunk, ids);
	for (i = 0; i < LRG_VOXEL_CHUNK_VOLUME; i++)
		any |= table[ids[i]];
	return any != 0;
}

/*
 * find_growing:
 *
 * The region's chunks with something for random ticks.  Most of a world is
 * rock and air, and visiting all of it took half of a busy region's tick
 * (0.93).  What was found is noted on the chunk itself with its revision, so
 * a chunk is looked through again only when it changed.  Only so many are
 * looked through at a time; until its turn comes a chunk counts as one that
 * has something, which costs a little and misses nothing.
 */
static void
find_growing(
	CraftServer     *self,
	CraftTickRegion *region
){
	static gsize once = 0;
	GQuark quark;
	GArray *coords = craft_region_chunk_coords(region);
	guint looks = GROWING_LOOKS;
	guint i;

	if (g_once_init_enter(&once))
		g_once_init_leave(&once, (gsize)g_quark_from_static_string("craft-growing"));
	quark = (GQuark)once;
	if (region->grows == NULL)
		region->grows = growing_table(self);
	if (region->growing == NULL)
	{
		region->growing = g_ptr_array_new_with_free_func(g_object_unref);
		region->growing_at = g_array_new(FALSE, FALSE, sizeof(gint));
	}
	g_ptr_array_set_size(region->growing, 0);
	g_array_set_size(region->growing_at, 0);
	region->growing_when = region->ticks;
	for (i = 0; i + 2 < coords->len; i += 3)
	{
		const gint *at = &g_array_index(coords, gint, i);
		LrgVoxelChunk *chunk = lrg_voxel_world_get_chunk(region->world, at[0], at[1], at[2]);
		guintptr now;
		guintptr noted;

		if (chunk == NULL || lrg_voxel_chunk_is_empty(chunk))
			continue;
		/* the note: the revision, and whether there was something (never 0, that is no note) */
		now = ((guintptr)lrg_voxel_chunk_get_revision(chunk) + 1) << 1;
		noted = (guintptr)g_object_get_qdata(G_OBJECT(chunk), quark);
		if ((noted & ~(guintptr)1) != now && looks > 0)
		{
			looks--;
			noted = now | (has_growing(chunk, region->grows) ? 1u : 0u);
			g_object_set_qdata(G_OBJECT(chunk), quark, (gpointer)noted);
		}
		if ((noted & ~(guintptr)1) == now && (noted & 1u) == 0)
			continue;
		g_ptr_array_add(region->growing, g_object_ref(chunk));
		g_array_append_vals(region->growing_at, at, 3);
	}
}

/**
 * craft_nature_random_ticks: (skip)
 * @self: the server
 * @region: the region to tick
 *
 * A few random blocks of every loaded, non-empty chunk get a chance to
 * grow (RANDOM_TICKS_PER_CHUNK per chunk per tick).
 */
void
craft_nature_random_ticks(
	CraftServer     *self,
	CraftTickRegion *region
){
	guint i;

	if (self->nature.sapling == LRG_VOXEL_AIR && self->nature.farmland == LRG_VOXEL_AIR &&
	    (self->crops == NULL || craft_crop_table_get_count(self->crops) == 0))
		return;
	if (region->growing == NULL || region->ticks - region->growing_when >= GROWING_TICKS)
		find_growing(self, region);
	for (i = 0; i < region->growing->len; i++)
	{
		LrgVoxelChunk *chunk = g_ptr_array_index(region->growing, i);
		gint cx = g_array_index(region->growing_at, gint, i * 3);
		gint cy = g_array_index(region->growing_at, gint, i * 3 + 1);
		gint cz = g_array_index(region->growing_at, gint, i * 3 + 2);
		guint n;

		/* gone, or another now: the list is a few ticks old.  A growing thing
		 * could unload nothing, but a player who left may have */
		if (lrg_voxel_world_get_chunk(region->world, cx, cy, cz) != chunk)
			continue;
		for (n = 0; n < RANDOM_TICKS_PER_CHUNK; n++)
		{
			guint32 r = g_random_int();
			guint lx = r & 31u;
			guint ly = (r >> 5) & 31u;
			guint lz = (r >> 10) & 31u;
			guint16 id = lrg_voxel_chunk_get(chunk, lx, ly, lz);
			guint8 what = region->grows[id];

			if (what == 0)
				continue;
			/* leaves and grass clean the air of their column a little (0.47) */
			if ((what & 2u) != 0 && n < AIR_TICKS_PER_CHUNK && self->pollution != NULL)
				craft_pollution_absorb(self, cx * CRAFT_CHUNK_SIZE + (gint)lx, cz * CRAFT_CHUNK_SIZE + (gint)lz);
			if ((what & 1u) != 0)
			{
				gint x = cx * CRAFT_CHUNK_SIZE + (gint)lx;
				gint y = cy * CRAFT_CHUNK_SIZE + (gint)ly;
				gint z = cz * CRAFT_CHUNK_SIZE + (gint)lz;
				/* the weather and season speed growing up or slow it (rain helps, winter nearly stops it);
				 * crops (0.42) weigh their own (craft_farming_growth) */
				gdouble growth = (id == self->nature.farmland ||
				                  (self->crops != NULL && craft_crop_table_for_block(self->crops, id) != NULL))
				                 ? 1.0 : craft_weather_growth(self, x, z);

				if (growth < 1.0 && g_random_double() >= growth)
					continue;
				random_tick(self, region, x, y, z, id, FALSE);
				if (growth > 1.0 && g_random_double() < growth - 1.0 &&
				    lrg_voxel_world_get_voxel(region->world, x, y, z) == id)
					random_tick(self, region, x, y, z, id, FALSE);
			}
		}
	}
}

/**
 * craft_nature_grow: (skip)
 * @self: the server
 * @region: the region holding the block
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Grows the block at once, as a lucky random tick would (the `/grow`
 * operator command, and tests).
 *
 * Returns: whether the block is one that grows
 */
gboolean
craft_nature_grow(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);

	/* farmland (0.42): one tick of its water, rest and salt */
	if (id != LRG_VOXEL_AIR && id == self->nature.farmland)
	{
		craft_farming_farmland_tick(self, region, x, y, z);
		return TRUE;
	}
	if (id == LRG_VOXEL_AIR ||
	    (id != self->nature.sapling && id != self->nature.sugar_cane &&
	     (self->crops == NULL || craft_crop_table_for_block(self->crops, id) == NULL)))
		return FALSE;
	random_tick(self, region, x, y, z, id, TRUE);
	return TRUE;
}

/* ── using blocks ────────────────────────────────────────────────────── */

static gboolean
is_night(
	CraftServer *self
){
	guint64 t = self->level->time % 24000;

	return t >= NIGHT_START && t < NIGHT_END;
}

/**
 * craft_nature_use_block: (skip)
 * @self: the server
 * @region: the region
 * @s: the player
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @held: (nullable): the held item
 *
 * Right-click rules for nature blocks: till, plant, sleep, and turn a
 * loot chest into a filled chest (which the caller then opens).
 *
 * Returns: %TRUE when the click was used up here
 */
gboolean
craft_nature_use_block(
	CraftServer        *self,
	CraftTickRegion    *region,
	CraftSession       *s,
	gint                x,
	gint                y,
	gint                z,
	const CraftItemDef *held
){
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	guint16 above = loaded(region, x, y + 1, z) ? lrg_voxel_world_get_voxel(region->world, x, y + 1, z) : self->nature.dirt;

	/* a loot chest: fill a real chest, then let the caller open it */
	/* Fix: CWE-843/CWE-285 — a block missing from the registry is id 0 = air: without the
	 * id check any click on empty air conjured a filled chest or set a spawn point */
	if (id == LRG_VOXEL_AIR)
		return FALSE;
	if (id == self->nature.loot_chest && self->nature.chest != LRG_VOXEL_AIR)
	{
		guint16 state = lrg_voxel_world_get_state(region->world, x, y, z);
		guint table = state & 0xffu;
		CraftBlockEntity *be;

		set_block(self, region, x, y, z, self->nature.chest, (guint16)(state & ~0xffu));
		be = craft_region_ensure_block_entity(self, region, x, y, z);
		if (be != NULL && craft_block_entity_get_inventory(be) != NULL)
			fill_found(self, craft_block_entity_get_inventory(be), table, x, y, z);
		return FALSE;
	}

	/* a door (0.56) */
	if (id == block(self, "door") || id == block(self, "door_open") ||
	    id == block(self, "reinforced_door") || id == block(self, "reinforced_door_open") ||
	    id == block(self, "airlock_door") || id == block(self, "airlock_door_open"))
	{
		craft_nature_toggle_door(self, region, x, y, z);
		return TRUE;
	}

	/* a garage door, all of it (0.97) */
	if (id == block(self, "garage_door") || id == block(self, "garage_door_open"))
	{
		craft_nature_swing_door(self, region, x, y, z);
		return TRUE;
	}

	/* furniture that holds things (0.56): a generated one is filled from its
	 * table the first time; the facing bits stay, the table byte goes */
	if (craft_block_entity_is_storage(lrg_voxel_block_registry_get_name(self->registry, id)))
	{
		guint16 state = lrg_voxel_world_get_state(region->world, x, y, z);
		guint table = state & 0xffu;
		CraftBlockEntity *be;

		if (table == 0)
			return FALSE;
		set_block(self, region, x, y, z, id, (guint16)(state & ~0xffu));
		be = craft_region_ensure_block_entity(self, region, x, y, z);
		if (be != NULL && craft_block_entity_get_inventory(be) != NULL)
			fill_found(self, craft_block_entity_get_inventory(be), table, x, y, z);
		return FALSE;
	}

	/* a bed: spawn here, and sleep at night (a ship's bunk too, 0.79: one
	 * wakes aboard for as long as the ship is there) */
	if (craft_parts_is_bed(self->parts, id) || id == block(self, "ship_bunk"))
	{
		s->has_spawn = TRUE;
		s->spawn_vehicle = 0;
		s->spawn[0] = x + 0.5;
		s->spawn[1] = y + 1.0;
		s->spawn[2] = z + 0.5;
		if (is_night(self))
		{
			s->sleeping = TRUE;
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "You lie down. Spawn point set."));
		}
		else
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
			                                              "Spawn point set. You can only sleep at night."));
		return TRUE;
	}

	/* empty-handed: only a ripe bush to pick (0.42) */
	if (held == NULL)
		return craft_farming_use_block(self, region, s, x, y, z, NULL);

	/* a hoe tills dirt and grass with air above */
	if (held->tool == CRAFT_TOOL_HOE && (id == self->nature.dirt || craft_nature_is_grass(self, id)) &&
	    (above == LRG_VOXEL_AIR || is_plant(self, above)) && self->nature.farmland != LRG_VOXEL_AIR)
	{
		if (above != LRG_VOXEL_AIR)
			set_block(self, region, x, y + 1, z, LRG_VOXEL_AIR, 0);
		set_block(self, region, x, y, z, self->nature.farmland, 0);
		if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
		{
			const CraftItemStack *st = craft_inventory_get(s->inventory, s->selected);
			CraftItemStack worn = *st;

			worn.damage++;
			if (held->durability > 0 && worn.damage >= held->durability)
				worn.item = CRAFT_ITEM_NONE, worn.count = 0, worn.damage = 0;
			craft_inventory_set(s->inventory, s->selected, &worn);
			s->inv_dirty = TRUE;
		}
		return TRUE;
	}

	/* seeds, fertiliser, lime and ripe bushes (0.42, craft-farming.c) */
	return craft_farming_use_block(self, region, s, x, y, z, held);
}

/**
 * craft_nature_lookup: (skip)
 * @self: the server
 *
 * Looks up the block ids this file uses (0 when a registry lacks one).
 */
void
craft_nature_lookup(
	CraftServer *self
){
	self->nature.wheat = block(self, "wheat_crop");
	self->nature.sapling = block(self, "sapling");
	self->nature.sugar_cane = block(self, "sugar_cane");
	self->nature.farmland = block(self, "farmland");
	self->nature.dirt = block(self, "dirt");
	self->nature.grass = block(self, "grass");
	self->nature.bed = block(self, "bed");
	self->nature.loot_chest = block(self, "loot_chest");
	self->nature.chest = block(self, "chest");
}

/**
 * craft_nature_sleep_check: (skip)
 * @self: the server
 *
 * Global tick: when it is night and every living player is in bed, the
 * night is skipped and everyone wakes; in the day, sleepers wake.
 */
void
craft_nature_sleep_check(
	CraftServer *self
){
	GHashTableIter iter;
	gpointer v;
	guint players = 0;
	guint sleepers = 0;

	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;

		if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
			continue;
		players++;
		if (s->sleeping)
			sleepers++;
	}
	/* (0.97) those still up are told who waits for them: the night passes when
	 * everybody is in bed, and nobody knew that anybody was */
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;
		GHashTableIter others;
		gpointer o;

		if (!s->sleeping)
			s->sleep_told = FALSE;
		if (!s->sleeping || s->sleep_told)
			continue;
		s->sleep_told = TRUE;
		if (sleepers == players || !is_night(self))
			continue;
		g_hash_table_iter_init(&others, self->sessions);
		while (g_hash_table_iter_next(&others, NULL, &o))
		{
			CraftSession *up = o;
			g_autofree gchar *line = up->sleeping ? NULL
			                         : g_strdup_printf("%s is in bed (%u of %u). The night passes when everybody is.", s->name, sleepers, players);

			if (line != NULL)
				craft_session_send(up, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
		}
	}
	if (sleepers == 0)
		return;
	if (is_night(self) && sleepers == players)
	{
		g_mutex_lock(&self->level_lock);
		self->level->time = (self->level->time / 24000) * 24000 + MORNING;
		g_mutex_unlock(&self->level_lock);
		craft_server_broadcast_time(self);
	}
	if (!is_night(self))
	{
		g_hash_table_iter_init(&iter, self->sessions);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			CraftSession *s = v;

			if (s->sleeping)
			{
				s->sleeping = FALSE;
				craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "Good morning."));
			}
		}
	}
}
