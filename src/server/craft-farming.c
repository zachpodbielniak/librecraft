/* craft-farming.c - crops by data/crops.yaml, farmland, greenhouses and sprinklers (0.42)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Crops are blocks whose state is their growth stage; data/crops.yaml says
 * which item plants each, what it gives and how fast it grows.  How fast a
 * crop really grows on a random tick is its chance scaled by:
 *
 *   - the weather and season (craft_weather_growth: rain helps, winter
 *     nearly stops growth, by the crop's `cold`),
 *   - a greenhouse: glass overhead keeps at least 60 % through winter, and
 *     a lit greenhouse heater near it a full summer's rate,
 *   - its farmland: wet (water within 4 blocks, rain, or a sprinkler)
 *     grows half again as fast; fertility 0..7 scales 0.4..1.45; salt
 *     slows it a tenth a point and stops it at CRAFT_FARMLAND_SALT_DEAD.
 *
 * Farmland keeps its water, fertility and salt in its block state
 * (craft-blocks.h), so a field keeps them with no extra save data and
 * farmland from before 0.42 (state 0) reads as dry, fertility 4, no salt.
 * A ripe harvest takes a point of fertility half the time; compost and
 * manure give it back, ammonium nitrate gives more but salts the ground,
 * lime takes salt out, and farmland left bare rests: salt goes and
 * fertility comes back to 4 by itself.
 *
 * Everything here runs on the thread ticking the region it touches.
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <yaml-glib.h>
#include <math.h>
#include <string.h>

#define WATER_REACH       (4)     /* blocks from water that farmland is wet */
#define WARM_RACK         (35.0)  /* degrees from which a rack of servers warms a greenhouse */
#define HEATER_REACH      (4)     /* blocks from a lit heater a greenhouse is warm */
#define GLASS_REACH       (8)     /* blocks above a crop its roof may be */
#define SPRINKLER_REACH   (4)
#define SPRINKLER_TANK    (1000)  /* mB */
#define SPRINKLER_EVERY   (40)    /* ticks between waterings */
#define SPRINKLER_USE     (50)    /* mB a watering */
#define MAX_CROPS         (256)

/* ── the crop table ──────────────────────────────────────────────────── */

struct _CraftCropTable
{
	GObject     parent_instance;

	GPtrArray  *crops;     /* (element-type CraftCrop) */
	GHashTable *by_block;  /* block id → CraftCrop */
	GHashTable *by_seed;   /* item id → CraftCrop */
};

G_DEFINE_FINAL_TYPE(CraftCropTable, craft_crop_table, G_TYPE_OBJECT)

static void
crop_free(
	gpointer data
){
	CraftCrop *c = data;

	g_free(c->name);
	g_free(c);
}

static void
craft_crop_table_finalize(
	GObject *object
){
	CraftCropTable *self = CRAFT_CROP_TABLE(object);

	g_clear_pointer(&self->by_block, g_hash_table_unref);
	g_clear_pointer(&self->by_seed, g_hash_table_unref);
	g_clear_pointer(&self->crops, g_ptr_array_unref);
	G_OBJECT_CLASS(craft_crop_table_parent_class)->finalize(object);
}

static void
craft_crop_table_class_init(
	CraftCropTableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_crop_table_finalize;
}

static void
craft_crop_table_init(
	CraftCropTable *self
){
	self->crops = g_ptr_array_new_with_free_func(crop_free);
	self->by_block = g_hash_table_new(g_direct_hash, g_direct_equal);
	self->by_seed = g_hash_table_new(g_direct_hash, g_direct_equal);
}

static const gchar *
scalar(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = yaml_mapping_get_member(m, key);

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_string(n) : NULL;
}

/* a number member, clamped; @fallback when absent or not a number */
static gdouble
num(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback,
	gdouble      lo,
	gdouble      hi
){
	const gchar *s = scalar(m, key);
	gchar *end = NULL;
	gdouble v;

	if (s == NULL)
		return fallback;
	v = g_ascii_strtod(s, &end);
	if (end == s || !isfinite(v))
		return fallback;
	return CLAMP(v, lo, hi);
}

/* an element of a [item, min, max] row */
static const gchar *
row_string(
	YamlSequence *row,
	guint         i
){
	YamlNode *n = (i < yaml_sequence_get_length(row)) ? yaml_sequence_get_element(row, i) : NULL;

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_string(n) : NULL;
}

/**
 * craft_crop_table_load:
 * @data_dir: (nullable): the data directory, or %NULL for craft_get_data_dir()
 * @blocks: the block registry
 * @items: the item registry
 * @error: return location for a #GError
 *
 * Reads data/crops.yaml.  A crop whose block or seed is not known is
 * skipped with a warning; no file is no crops.
 *
 * Returns: (transfer full) (nullable): the table
 */
CraftCropTable *
craft_crop_table_load(
	const gchar            *data_dir,
	LrgVoxelBlockRegistry  *blocks,
	CraftItemRegistry      *items,
	GError                **error
){
	g_autofree gchar *path = g_build_filename(data_dir != NULL ? data_dir : craft_get_data_dir(), "crops.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(CraftCropTable) self = g_object_new(CRAFT_TYPE_CROP_TABLE, NULL);
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlSequence *list;
	guint i;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(blocks), NULL);
	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(items), NULL);
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return g_steal_pointer(&self);
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	list = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
	       ? yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "crops") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && self->crops->len < MAX_CROPS; i++)
	{
		YamlNode *n = yaml_sequence_get_element(list, i);
		YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		YamlSequence *ripe = (m != NULL) ? yaml_mapping_get_sequence_member(m, "ripe") : NULL;
		CraftCrop *c;
		guint16 block;
		guint16 seed;
		guint k;

		if (m == NULL)
			continue;
		block = lrg_voxel_block_registry_lookup(blocks, scalar(m, "block"));
		seed = craft_item_registry_lookup(items, scalar(m, "seed"));
		if (block == LRG_VOXEL_AIR || seed == CRAFT_ITEM_NONE || g_hash_table_contains(self->by_block, GUINT_TO_POINTER(block)))
		{
			g_warning("%s: crop %s: unknown block or seed, or listed twice", path, scalar(m, "block"));
			continue;
		}
		c = g_new0(CraftCrop, 1);
		c->name = g_strdup(scalar(m, "block"));
		c->block = block;
		c->seed = seed;
		c->farmland = g_strcmp0(scalar(m, "soil"), "soil") != 0;
		c->stages = (guint)num(m, "stages", 4, 2, 4);
		c->chance = num(m, "chance", 0.25, 0.01, 1.0);
		c->regrow = (guint)num(m, "regrow", 0, 0, (gdouble)c->stages - 1);
		c->cold = num(m, "cold", 0.0, 0.0, 1.0);
		c->unripe = craft_item_registry_lookup(items, scalar(m, "unripe"));
		for (k = 0; ripe != NULL && k < yaml_sequence_get_length(ripe) && c->n_ripe < CRAFT_CROP_MAX_DROPS; k++)
		{
			YamlNode *rn = yaml_sequence_get_element(ripe, k);
			YamlSequence *row = (rn != NULL && yaml_node_get_node_type(rn) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(rn) : NULL;
			CraftCropDrop d;

			if (row == NULL)
				continue;
			d.item = craft_item_registry_lookup(items, row_string(row, 0));
			d.min = (guint16)CLAMP(g_ascii_strtoll(row_string(row, 1) != NULL ? row_string(row, 1) : "1", NULL, 10), 0, 64);
			d.max = (guint16)CLAMP(g_ascii_strtoll(row_string(row, 2) != NULL ? row_string(row, 2) : "1", NULL, 10), d.min, 64);
			if (d.item != CRAFT_ITEM_NONE)
				c->ripe[c->n_ripe++] = d;
		}
		g_ptr_array_add(self->crops, c);
		g_hash_table_insert(self->by_block, GUINT_TO_POINTER(block), c);
		if (!g_hash_table_contains(self->by_seed, GUINT_TO_POINTER(seed)))
			g_hash_table_insert(self->by_seed, GUINT_TO_POINTER(seed), c);
	}
	return g_steal_pointer(&self);
}

/**
 * craft_crop_table_for_block:
 * @self: a table
 * @block: a block id
 *
 * Returns: (transfer none) (nullable): the crop that block is
 */
const CraftCrop *
craft_crop_table_for_block(
	CraftCropTable *self,
	guint16         block
){
	g_return_val_if_fail(CRAFT_IS_CROP_TABLE(self), NULL);
	return (block == LRG_VOXEL_AIR) ? NULL : g_hash_table_lookup(self->by_block, GUINT_TO_POINTER(block));
}

/**
 * craft_crop_table_for_seed:
 * @self: a table
 * @item: an item id
 *
 * Returns: (transfer none) (nullable): the crop that item plants
 */
const CraftCrop *
craft_crop_table_for_seed(
	CraftCropTable *self,
	guint16         item
){
	g_return_val_if_fail(CRAFT_IS_CROP_TABLE(self), NULL);
	return (item == CRAFT_ITEM_NONE) ? NULL : g_hash_table_lookup(self->by_seed, GUINT_TO_POINTER(item));
}

/**
 * craft_crop_table_get_count:
 * @self: a table
 *
 * Returns: how many crops it knows
 */
guint
craft_crop_table_get_count(
	CraftCropTable *self
){
	g_return_val_if_fail(CRAFT_IS_CROP_TABLE(self), 0);
	return self->crops->len;
}

/**
 * craft_crop_table_get:
 * @self: a table
 * @index: 0..count-1
 *
 * Returns: (transfer none) (nullable): a crop
 */
const CraftCrop *
craft_crop_table_get(
	CraftCropTable *self,
	guint           index
){
	g_return_val_if_fail(CRAFT_IS_CROP_TABLE(self), NULL);
	return (index < self->crops->len) ? g_ptr_array_index(self->crops, index) : NULL;
}

/* ── helpers ─────────────────────────────────────────────────────────── */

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

static void
drop(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          item,
	guint            count
){
	CraftItemStack st = { 0, 0, 0, 0 };
	gdouble pos[3] = { x + 0.5, y + 0.3, z + 0.5 };

	st.item = item;
	st.count = (guint16)MIN(count, 64u);
	if (item != CRAFT_ITEM_NONE && st.count > 0)
		craft_region_spawn_item(self, region, pos, &st, NULL);
}

/* one off the held stack, in survival */
static void
take_held(
	CraftSession *s
){
	CraftItemStack st;

	if (s->mode != CRAFT_GAME_MODE_SURVIVAL)
		return;
	st = *craft_inventory_get(s->inventory, s->selected);
	if (st.count <= 1)
		craft_inventory_set(s->inventory, s->selected, NULL);
	else
	{
		st.count--;
		craft_inventory_set(s->inventory, s->selected, &st);
	}
	s->inv_dirty = TRUE;
}

static gboolean
is_glass(
	CraftServer *self,
	guint16      id
){
	const gchar *name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(self->registry, id) : NULL;

	return name != NULL && strstr(name, "glass") != NULL;
}

/* ── growth ──────────────────────────────────────────────────────────── */

/* glass overhead, within GLASS_REACH (the first block above that is not air) */
static gboolean
under_glass(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	gint k;

	for (k = 1; k <= GLASS_REACH && loaded(region, x, y + k, z); k++)
	{
		guint16 id = lrg_voxel_world_get_voxel(region->world, x, y + k, z);

		if (id != LRG_VOXEL_AIR)
			return is_glass(self, id);
	}
	return FALSE;
}

/* a lit (powered) greenhouse heater, or a warm rack of servers (0.83), within HEATER_REACH */
static gboolean
heated(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	gint i;
	gint j;
	gint k;
	GHashTableIter iter;
	gpointer v;

	/* few machines stand in a region that has any: look at the racks among them */
	g_hash_table_iter_init(&iter, region->ticking);
	while (g_hash_table_iter_next(&iter, &v, NULL))
	{
		CraftBlockEntity *e = g_hash_table_lookup(region->block_entities, v);
		gint at[3];

		if (e == NULL || !CRAFT_IS_RACK(e) || craft_rack_get_temperature(CRAFT_RACK(e)) < WARM_RACK)
			continue;
		craft_block_entity_get_position(e, &at[0], &at[1], &at[2]);
		if (abs(at[0] - x) <= HEATER_REACH && abs(at[2] - z) <= HEATER_REACH && at[1] >= y - 2 && at[1] <= y + 2)
			return TRUE;
	}
	if (self->farming.heater == LRG_VOXEL_AIR)
		return FALSE;
	for (j = -1; j <= 2; j++)
		for (i = -HEATER_REACH; i <= HEATER_REACH; i++)
			for (k = -HEATER_REACH; k <= HEATER_REACH; k++)
				if (loaded(region, x + i, y + j, z + k) &&
				    lrg_voxel_world_get_voxel(region->world, x + i, y + j, z + k) == self->farming.heater &&
				    (lrg_voxel_world_get_state(region->world, x + i, y + j, z + k) & CRAFT_MACHINE_STATE_RUNNING) != 0)
					return TRUE;
	return FALSE;
}

/**
 * craft_farming_growth: (skip)
 * @self: the server
 * @region: the region holding the crop
 * @x: block X of the crop
 * @y: block Y
 * @z: block Z
 * @crop: the crop
 *
 * Returns: how fast it grows now, a factor of its chance (0: not at all)
 */
gdouble
craft_farming_growth(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	const CraftCrop *crop
){
	CraftWeather w;
	gdouble growth;

	/* 0.80: nothing grows where there is no air to grow in: a room that holds
	 * it, on the Moon and on Mars */
	if (craft_dimension_airless(craft_dimension_at(x, z)) && !craft_space_room_has_air(self, x, y, z))
		return 0.0;
	craft_server_weather_at(self, x, z, &w);
	growth = w.growth;
	/* a hardy crop bears the cold */
	if (w.season == CRAFT_SEASON_WINTER)
		growth = MAX(growth, crop->cold * 0.6);
	/* a greenhouse: glass keeps some warmth, a heater a summer's */
	if (under_glass(self, region, x, y, z))
	{
		growth = MAX(growth, 0.6);
		if (heated(self, region, x, y, z))
			growth = MAX(growth, 1.1);
	}
	if (crop->farmland)
	{
		guint16 below = lrg_voxel_world_get_voxel(region->world, x, y - 1, z);
		guint16 st = lrg_voxel_world_get_state(region->world, x, y - 1, z);
		guint salt = craft_farmland_salt(st);

		if (below != self->nature.farmland)
			return 0.0;
		if (salt >= CRAFT_FARMLAND_SALT_DEAD)
			return 0.0;
		growth *= (st & CRAFT_FARMLAND_WET) ? 1.5 : 1.0;
		growth *= 0.4 + 0.15 * craft_farmland_fertility(st);
		growth *= 1.0 - 0.1 * salt;
	}
	/* acid rain (0.47): crops grow at half speed while it falls */
	if (craft_pollution_acid_rain(self, x, z))
		growth *= 0.5;
	return growth;
}

/**
 * craft_farming_grow: (skip)
 * @self: the server
 * @region: the region
 * @x: block X of the crop
 * @y: block Y
 * @z: block Z
 * @crop: the crop
 * @force: grow a stage whatever the odds (`/grow`)
 *
 * One random tick of a crop: perhaps a stage more.
 */
void
craft_farming_grow(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	const CraftCrop *crop,
	gboolean         force
){
	guint16 st = lrg_voxel_world_get_state(region->world, x, y, z);
	gdouble odds;

	/* 0.65: the extremes. A blizzard's frost kills a seedling and sets a
	 * tender crop back to the start (a hardy one bears it, a greenhouse
	 * keeps it); a heat wave withers a crop on dry farmland a stage */
	if (!force && self->weather.extremes && !under_glass(self, region, x, y, z))
	{
		CraftWeather w;

		craft_server_weather_at(self, x, z, &w);
		if (w.kind == CRAFT_WEATHER_BLIZZARD && w.intensity > 0.3 && crop->cold < 0.5 && g_random_double() < 0.3)
		{
			set_block(self, region, x, y, z, (st == 0) ? LRG_VOXEL_AIR : crop->block, 0);
			return;
		}
		if (w.kind == CRAFT_WEATHER_HEAT_WAVE && w.intensity > 0.3 && st > 0 && crop->farmland &&
		    (lrg_voxel_world_get_state(region->world, x, y - 1, z) & CRAFT_FARMLAND_WET) == 0 && g_random_double() < 0.25)
		{
			set_block(self, region, x, y, z, crop->block, (guint16)(st - 1u));
			return;
		}
	}
	if (st + 1u >= crop->stages)
		return;
	if (!force)
	{
		odds = crop->chance * craft_farming_growth(self, region, x, y, z, crop);
		/* acid rain wears the farmland under a crop (0.47): a point of
		 * fertility now and then */
		if (crop->farmland && craft_pollution_acid_rain(self, x, z) && g_random_double() < 0.1 &&
		    lrg_voxel_world_get_voxel(region->world, x, y - 1, z) == self->nature.farmland)
		{
			guint16 fst = lrg_voxel_world_get_state(region->world, x, y - 1, z);
			guint f = craft_farmland_fertility(fst);

			if (f > 0)
				set_block(self, region, x, y - 1, z, self->nature.farmland,
				          craft_farmland_state(f - 1, craft_farmland_salt(fst), (fst & CRAFT_FARMLAND_WET) != 0));
		}
		if (g_random_double() >= odds)
			return;
	}
	else if (crop->farmland && lrg_voxel_world_get_voxel(region->world, x, y - 1, z) != self->nature.farmland)
		return;
	set_block(self, region, x, y, z, crop->block, (guint16)(st + 1u));
}

/* water within WATER_REACH blocks, level with the farmland or one down */
static gboolean
water_near(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	gint i;
	gint j;
	gint k;

	if (self->farming.water == LRG_VOXEL_AIR)
		return FALSE;
	for (j = -1; j <= 0; j++)
		for (i = -WATER_REACH; i <= WATER_REACH; i++)
			for (k = -WATER_REACH; k <= WATER_REACH; k++)
				if (loaded(region, x + i, y + j, z + k) &&
				    lrg_voxel_world_get_voxel(region->world, x + i, y + j, z + k) == self->farming.water)
					return TRUE;
	return FALSE;
}

/**
 * craft_farming_farmland_tick: (skip)
 * @self: the server
 * @region: the region
 * @x: block X of farmland
 * @y: block Y
 * @z: block Z
 *
 * A random tick of farmland: wet by water near it or rain, else drying;
 * resting (nothing growing on it) it loses salt and comes back to
 * fertility 4.
 */
void
craft_farming_farmland_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 st = lrg_voxel_world_get_state(region->world, x, y, z);
	guint16 above = loaded(region, x, y + 1, z) ? lrg_voxel_world_get_voxel(region->world, x, y + 1, z) : LRG_VOXEL_AIR;
	guint fertility = craft_farmland_fertility(st);
	guint salt = craft_farmland_salt(st);
	gboolean wet = (st & CRAFT_FARMLAND_WET) != 0;
	CraftWeather w;
	guint16 next;

	craft_server_weather_at(self, x, z, &w);
	if (((w.kind == CRAFT_WEATHER_RAIN || w.kind == CRAFT_WEATHER_STORM) && w.intensity > 0.0 &&
	     !under_glass(self, region, x, y, z)) || water_near(self, region, x, y, z))
		wet = TRUE;
	/* a sprinkler's water lasts a while: it dries out on one tick in three */
	else if (wet && g_random_int_range(0, 3) == 0)
		wet = FALSE;
	/* resting ground */
	if (above == LRG_VOXEL_AIR && g_random_int_range(0, 4) == 0)
	{
		if (salt > 0)
			salt--;
		else if (fertility < 4)
			fertility++;
	}
	next = craft_farmland_state(fertility, salt, wet);
	if (next != st)
		set_block(self, region, x, y, z, self->nature.farmland, next);
}

/**
 * craft_farming_water: (skip)
 * @self: the server
 * @region: the region
 * @x: block X of a sprinkler
 * @y: block Y
 * @z: block Z
 * @reach: blocks around it
 *
 * Wets the farmland around a sprinkler, level with it or up to two below.
 *
 * Returns: how many blocks of farmland it reached
 */
guint
craft_farming_water(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gint             reach
){
	guint n = 0;
	gint i;
	gint j;
	gint k;

	for (j = -2; j <= 0; j++)
		for (i = -reach; i <= reach; i++)
			for (k = -reach; k <= reach; k++)
			{
				guint16 st;

				if (!loaded(region, x + i, y + j, z + k) ||
				    lrg_voxel_world_get_voxel(region->world, x + i, y + j, z + k) != self->nature.farmland)
					continue;
				n++;
				st = lrg_voxel_world_get_state(region->world, x + i, y + j, z + k);
				if ((st & CRAFT_FARMLAND_WET) == 0)
					set_block(self, region, x + i, y + j, z + k, self->nature.farmland, (guint16)(st | CRAFT_FARMLAND_WET));
			}
	return n;
}

/* ── harvest ─────────────────────────────────────────────────────────── */

/* what a crop at @stage gives, dropped at (x, y, z) */
static void
crop_drops(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	const CraftCrop *crop,
	guint            stage
){
	guint i;

	if (stage + 1u < crop->stages)
	{
		drop(self, region, x, y, z, crop->unripe, 1);
		return;
	}
	for (i = 0; i < crop->n_ripe; i++)
		drop(self, region, x, y, z, crop->ripe[i].item,
		     (guint)g_random_int_range(crop->ripe[i].min, crop->ripe[i].max + 1));
}

/* a ripe harvest takes from its farmland half the time */
static void
deplete(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 st;
	guint f;

	if (lrg_voxel_world_get_voxel(region->world, x, y, z) != self->nature.farmland || g_random_int_range(0, 2) != 0)
		return;
	st = lrg_voxel_world_get_state(region->world, x, y, z);
	f = craft_farmland_fertility(st);
	if (f > 0)
		set_block(self, region, x, y, z, self->nature.farmland,
		          craft_farmland_state(f - 1, craft_farmland_salt(st), (st & CRAFT_FARMLAND_WET) != 0));
}

/**
 * craft_farming_dig: (skip)
 * @self: the server
 * @region: the region
 * @x: block X of a broken crop
 * @y: block Y
 * @z: block Z
 * @crop: the crop
 * @state: its state (its stage)
 *
 * A crop broken: its drops (ripe: its harvest; else its seed back), and a
 * ripe harvest tires its farmland.
 */
void
craft_farming_dig(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	const CraftCrop *crop,
	guint16          state
){
	crop_drops(self, region, x, y, z, crop, state);
	if (state + 1u >= crop->stages)
	{
		deplete(self, region, x, y - 1, z);
		craft_region_sound(self, region, "harvest", x + 0.5, y + 0.5, z + 0.5);
	}
}

/**
 * craft_farming_support_drop: (skip)
 * @self: the server
 * @region: the region
 * @x: block X of a crop that lost its ground
 * @y: block Y
 * @z: block Z
 * @crop: the crop
 *
 * A crop whose farmland went gives its seed back.
 */
void
craft_farming_support_drop(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	const CraftCrop *crop
){
	drop(self, region, x, y, z, crop->unripe, 1);
}

/**
 * craft_farming_can_plant: (skip)
 * @self: the server
 * @region: the region
 * @x: block X where the crop would stand
 * @y: block Y
 * @z: block Z
 * @crop: the crop
 *
 * Returns: whether its ground is right and the cell is free
 */
gboolean
craft_farming_can_plant(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	const CraftCrop *crop
){
	guint16 below;

	if (!loaded(region, x, y, z) || !loaded(region, x, y - 1, z) ||
	    lrg_voxel_world_get_voxel(region->world, x, y, z) != LRG_VOXEL_AIR)
		return FALSE;
	below = lrg_voxel_world_get_voxel(region->world, x, y - 1, z);
	if (crop->farmland)
		return below == self->nature.farmland;
	return craft_nature_is_grass(self, below) || below == self->nature.dirt || below == self->nature.farmland;
}

/**
 * craft_farming_plant: (skip)
 * @self: the server
 * @region: the region
 * @x: block X where the crop will stand
 * @y: block Y
 * @z: block Z
 * @crop: the crop
 *
 * Returns: whether it was planted
 */
gboolean
craft_farming_plant(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	const CraftCrop *crop
){
	if (!craft_farming_can_plant(self, region, x, y, z, crop))
		return FALSE;
	set_block(self, region, x, y, z, crop->block, 0);
	return TRUE;
}

/**
 * craft_farming_pick: (skip)
 * @self: the server
 * @region: the region
 * @x: block X of a ripe bush
 * @y: block Y
 * @z: block Z
 *
 * Picks a ripe bush (a crop with `regrow`): its harvest drops and it goes
 * back to its regrow stage.
 *
 * Returns: whether there was a ripe bush to pick
 */
gboolean
craft_farming_pick(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	const CraftCrop *crop;
	guint16 st;

	if (self->crops == NULL || !loaded(region, x, y, z))
		return FALSE;
	crop = craft_crop_table_for_block(self->crops, lrg_voxel_world_get_voxel(region->world, x, y, z));
	st = lrg_voxel_world_get_state(region->world, x, y, z);
	if (crop == NULL || crop->regrow == 0 || st + 1u < crop->stages)
		return FALSE;
	crop_drops(self, region, x, y, z, crop, st);
	set_block(self, region, x, y, z, crop->block, (guint16)crop->regrow);
	craft_region_sound(self, region, "harvest", x + 0.5, y + 0.5, z + 0.5);
	return TRUE;
}

/**
 * craft_farming_harvest: (skip)
 * @self: the server
 * @region: the region
 * @x: block X of a crop
 * @y: block Y
 * @z: block Z
 * @into: (element-type CraftItemStack): gets what it gives
 *
 * A robot's harvest: a ripe crop's harvest goes into @into (not on the
 * ground); a bush goes back to its regrow stage, anything else is gone
 * and its farmland tires.
 *
 * Returns: whether there was a ripe crop there
 */
gboolean
craft_farming_harvest(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	GArray          *into
){
	const CraftCrop *crop;
	guint16 st;
	guint i;

	if (self->crops == NULL || !loaded(region, x, y, z))
		return FALSE;
	crop = craft_crop_table_for_block(self->crops, lrg_voxel_world_get_voxel(region->world, x, y, z));
	st = lrg_voxel_world_get_state(region->world, x, y, z);
	if (crop == NULL || st + 1u < crop->stages)
		return FALSE;
	for (i = 0; i < crop->n_ripe; i++)
	{
		CraftItemStack one = { 0, 0, 0, 0 };

		one.item = crop->ripe[i].item;
		one.count = (guint16)g_random_int_range(crop->ripe[i].min, crop->ripe[i].max + 1);
		if (one.count > 0)
			g_array_append_val(into, one);
	}
	if (crop->regrow > 0)
		set_block(self, region, x, y, z, crop->block, (guint16)crop->regrow);
	else
	{
		set_block(self, region, x, y, z, LRG_VOXEL_AIR, 0);
		deplete(self, region, x, y - 1, z);
	}
	return TRUE;
}

/**
 * craft_farming_till: (skip)
 * @self: the server
 * @region: the region
 * @x: block X of dirt or grass
 * @y: block Y
 * @z: block Z
 *
 * Tills it into farmland (a robot's hoe), when nothing solid is on it.
 *
 * Returns: whether it did
 */
gboolean
craft_farming_till(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 id;
	guint16 above;

	if (!loaded(region, x, y, z) || !loaded(region, x, y + 1, z))
		return FALSE;
	id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	above = lrg_voxel_world_get_voxel(region->world, x, y + 1, z);
	/* only air or a plant (grass, a flower) may be on it: nothing else is cleared */
	if ((id != self->nature.dirt && !craft_nature_is_grass(self, id)) || self->nature.farmland == LRG_VOXEL_AIR ||
	    (above != LRG_VOXEL_AIR && lrg_voxel_block_registry_get_shape(self->registry, above) != LRG_VOXEL_SHAPE_CROSS))
		return FALSE;
	if (above != LRG_VOXEL_AIR)
		set_block(self, region, x, y + 1, z, LRG_VOXEL_AIR, 0);
	set_block(self, region, x, y, z, self->nature.farmland, 0);
	return TRUE;
}

/**
 * craft_farming_fertilise: (skip)
 * @self: the server
 * @region: the region
 * @x: block X of farmland
 * @y: block Y
 * @z: block Z
 * @item: the fertiliser's name: compost, manure, ammonium_nitrate or lime
 *
 * Returns: whether it was used (farmland there, and it does something)
 */
gboolean
craft_farming_fertilise(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	const gchar     *item
){
	guint16 st;
	gint f;
	gint salt;

	if (!loaded(region, x, y, z) || lrg_voxel_world_get_voxel(region->world, x, y, z) != self->nature.farmland)
		return FALSE;
	st = lrg_voxel_world_get_state(region->world, x, y, z);
	f = (gint)craft_farmland_fertility(st);
	salt = (gint)craft_farmland_salt(st);
	if (g_strcmp0(item, "compost") == 0)
		f += 2;
	else if (g_strcmp0(item, "manure") == 0)
		f += 1;
	else if (g_strcmp0(item, "ammonium_nitrate") == 0)
	{
		/* strong, and it salts the ground */
		f += 4;
		salt += 2;
	}
	else if (g_strcmp0(item, "lime") == 0)
		salt -= 3;
	else
		return FALSE;
	f = CLAMP(f, 0, 7);
	salt = CLAMP(salt, 0, 7);
	if (craft_farmland_state(f, salt, (st & CRAFT_FARMLAND_WET) != 0) == st)
		return FALSE;
	set_block(self, region, x, y, z, self->nature.farmland, craft_farmland_state(f, salt, (st & CRAFT_FARMLAND_WET) != 0));
	return TRUE;
}

/**
 * craft_farming_use_block: (skip)
 * @self: the server
 * @region: the region
 * @s: the player
 * @x: block X of the block used
 * @y: block Y
 * @z: block Z
 * @held: (nullable): the held item
 *
 * A player's use on farmland, soil or a crop: plant a seed, fertilise,
 * lime, or pick a ripe bush.
 *
 * Returns: %TRUE when the click was used up here
 */
gboolean
craft_farming_use_block(
	CraftServer        *self,
	CraftTickRegion    *region,
	CraftSession       *s,
	gint                x,
	gint                y,
	gint                z,
	const CraftItemDef *held
){
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	const CraftCrop *crop;

	if (self->crops == NULL || id == LRG_VOXEL_AIR)
		return FALSE;
	/* a ripe bush picks by hand, whatever is held */
	if (craft_farming_pick(self, region, x, y, z))
		return TRUE;
	if (held == NULL)
		return FALSE;
	/* fertiliser on farmland, or on a crop (its farmland) */
	if (craft_crop_table_for_block(self->crops, id) != NULL && lrg_voxel_world_get_voxel(region->world, x, y - 1, z) == self->nature.farmland)
		y--;
	if (craft_farming_fertilise(self, region, x, y, z, held->name))
	{
		take_held(s);
		return TRUE;
	}
	/* a seed on its ground */
	crop = craft_crop_table_for_seed(self->crops, held->id);
	if (crop != NULL && craft_farming_plant(self, region, x, y + 1, z, crop))
	{
		take_held(s);
		return TRUE;
	}
	return FALSE;
}

/* ── the sprinkler ───────────────────────────────────────────────────── */

/*
 * A sprinkler takes water from pipes (a CraftFluidHandler, 1000 mB) and
 * every two seconds spends 50 mB wetting the farmland 4 blocks around it.
 * Its block state's RUNNING bit is set while it waters.
 */
struct _CraftSprinkler
{
	CraftBlockEntity parent_instance;

	guint    water;   /* mB */
	guint    ticks;
	gboolean running;
};

static void craft_sprinkler_fluid_init (CraftFluidHandlerInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftSprinkler, craft_sprinkler, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_FLUID_HANDLER, craft_sprinkler_fluid_init))

static guint
sprinkler_fill(
	CraftFluidHandler *h,
	const gchar       *fluid,
	guint              amount,
	gboolean           simulate
){
	CraftSprinkler *self = CRAFT_SPRINKLER(h);
	guint took;

	if (g_strcmp0(fluid, "water") != 0)
		return 0;
	took = MIN(amount, SPRINKLER_TANK - MIN(self->water, SPRINKLER_TANK));
	if (!simulate)
		self->water += took;
	return took;
}

static gboolean
sprinkler_is_storage(
	CraftFluidHandler *h
){
	(void)h;
	return FALSE;
}

static void
craft_sprinkler_fluid_init(
	CraftFluidHandlerInterface *iface
){
	iface->fill = sprinkler_fill;
	iface->is_storage = sprinkler_is_storage;
}

static void
craft_sprinkler_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftSprinkler *self = CRAFT_SPRINKLER(entity);
	gboolean was = self->running;
	gint x;
	gint y;
	gint z;

	if (++self->ticks < SPRINKLER_EVERY)
		return;
	self->ticks = 0;
	self->running = self->water >= SPRINKLER_USE && craft_block_entity_get_enabled(entity);
	if (self->running)
	{
		craft_block_entity_get_position(entity, &x, &y, &z);
		self->water -= SPRINKLER_USE;
		craft_farming_water(ctx->server, ctx->region, x, y, z, SPRINKLER_REACH);
	}
	if (was != self->running)
	{
		craft_block_entity_changed(entity);
		/* it hisses as it starts */
		if (self->running)
			craft_region_sound(ctx->server, ctx->region, "sprinkler", x + 0.5, y + 1.0, z + 0.5);
	}
}

static void
craft_sprinkler_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftSprinkler *self = CRAFT_SPRINKLER(entity);
	g_autofree gchar *line = g_strdup_printf("text:water: %u / %u mB  %s", self->water, SPRINKLER_TANK,
	                                         self->running ? "watering" : "idle");

	g_variant_dict_insert(props, "title", "s", "Sprinkler");
	g_variant_dict_insert(props, line, "s", "");
}

static guint16
craft_sprinkler_block_state(
	CraftBlockEntity *entity
){
	return CRAFT_SPRINKLER(entity)->running ? CRAFT_MACHINE_STATE_RUNNING : 0;
}

static void
craft_sprinkler_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CRAFT_BLOCK_ENTITY_CLASS(craft_sprinkler_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "water", "u", CRAFT_SPRINKLER(entity)->water);
}

static void
craft_sprinkler_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	guint water = 0;

	CRAFT_BLOCK_ENTITY_CLASS(craft_sprinkler_parent_class)->load(entity, state);
	if (g_variant_lookup(state, "water", "u", &water))
		CRAFT_SPRINKLER(entity)->water = MIN(water, (guint)SPRINKLER_TANK);
}

static void
craft_sprinkler_class_init(
	CraftSprinklerClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	be->kind = "sprinkler";
	be->tick = craft_sprinkler_tick;
	be->describe = craft_sprinkler_describe;
	be->block_state = craft_sprinkler_block_state;
	be->save = craft_sprinkler_save;
	be->load = craft_sprinkler_load;
}

static void
craft_sprinkler_init(
	CraftSprinkler *self
){
	(void)self;
}

/**
 * craft_sprinkler_new:
 *
 * Returns: (transfer full): a sprinkler's block entity
 */
CraftBlockEntity *
craft_sprinkler_new(void)
{
	return g_object_new(CRAFT_TYPE_SPRINKLER, NULL);
}
