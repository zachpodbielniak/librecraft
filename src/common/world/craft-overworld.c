/* craft-overworld.c - the overworld generator: terrain, biomes and caves
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * How a chunk is made (docs/world/generation.org has the long version):
 *
 *   1. columns: every column of the chunk column, plus OW_MARGIN around
 *      it, gets a terrain height and a biome (cached per chunk column:
 *      the 24 chunks stacked in one column share it).  Heights come from
 *      smooth noise fields (continent, erosion, ridges, hills, rivers),
 *      so they never have seams; biomes nudge them (height, hills,
 *      terraces), blended over 24 blocks so biome borders are smooth too.
 *   2. rock and soil: surface, filler and stone by biome; badlands bands;
 *      water and ice up to sea level; rock strata (granite, marble,
 *      basalt) in big 3D blobs.
 *   3. caves: cheese caverns, spaghetti tunnels and noodles from 3D noise
 *      sampled every 4 blocks and interpolated, rare huge caverns with
 *      lakes and pillars, and ravines; lava below the lava level.
 *   4. ore veins, then cave decoration (moss, glow crystals, dripstone).
 *   5. the surface: plants, trees and features (lakes, boulders, ice
 *      spikes, lava pools), then structures (craft-overworld-structures.c).
 *
 * Everything is a pure function of the recipe, the seed and the
 * coordinates: random choices are hashes of positions.  Decorations
 * crossing chunk borders are drawn by every chunk they touch, each
 * keeping its own part, so the result does not depend on the order
 * chunks are made in.
 */

#include "craft-overworld-private.h"

#include <math.h>
#include <string.h>

#define AREA_CACHE_MAX   (384)
#define COARSE_STEP      (4)
#define COARSE_REACH     (3)            /* coarse points blended each way */
#define COARSE_SPAN      (OW_AREA / COARSE_STEP + 2 * COARSE_REACH + 2)
#define LATTICE          (4)            /* cave noise sample spacing */
#define LATTICE_N        (CRAFT_CHUNK_SIZE / LATTICE + 1)
#define LATTICE_VALUES   (5 + OW_MAX_STRATA)
#define CELL             (4)            /* tree cells */
#define TREELINE         (165)

/* ========================================================================
 * helpers
 * ======================================================================== */

guint32
ow_hash(
	gint    x,
	gint    y,
	gint    z,
	guint32 seed
){
	return lrg_voxel_hash3(x, y, z, seed);
}

/* a hash as a float in [0, 1) */
gfloat
ow_unit(
	guint32 h
){
	return (gfloat)(h >> 8) / 16777216.0f;
}

/* floor(a / b) for b > 0 */
gint
ow_floor_div(
	gint a,
	gint b
){
	return (a >= 0) ? a / b : -((-a - 1) / b) - 1;
}

static gfloat
smooth(
	gfloat edge0,
	gfloat edge1,
	gfloat x
){
	gfloat t;

	if (edge0 == edge1)
		return (x < edge0) ? 0.0f : 1.0f;
	t = (x - edge0) / (edge1 - edge0);
	t = CLAMP(t, 0.0f, 1.0f);
	return t * t * (3.0f - 2.0f * t);
}

static gfloat
lerpf(
	gfloat a,
	gfloat b,
	gfloat t
){
	return a + (b - a) * t;
}

static gfloat
fbm2(
	gfloat  x,
	gfloat  z,
	gint    octaves,
	guint32 seed
){
	return craft_noise_fbm2(x, z, octaves, seed);
}

static gfloat
fbm3(
	gfloat  x,
	gfloat  y,
	gfloat  z,
	gint    octaves,
	guint32 seed
){
	return craft_noise_fbm3(x, y, z, octaves, seed);
}

/* ========================================================================
 * the recipe (data/worldgen/overworld.yaml)
 * ======================================================================== */

static gdouble
num(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback
){
	gdouble v;

	if (m == NULL || !yaml_mapping_has_member(m, key))
		return fallback;
	v = yaml_mapping_get_double_member(m, key);
	/* Fix: CWE-681/CWE-190 — a NaN, infinite or huge value from a recipe file made the
	 * callers' (gint)/(guint) casts undefined behaviour; fall back or clamp instead */
	if (!isfinite(v))
		return fallback;
	return CLAMP(v, -1.0e9, 1.0e9);
}

static gboolean
block_of(
	LrgVoxelBlockRegistry  *registry,
	YamlMapping            *m,
	const gchar            *key,
	guint16                 fallback,
	guint16                *out,
	const gchar            *where,
	GError                **error
){
	const gchar *name;

	if (m == NULL || !yaml_mapping_has_member(m, key))
	{
		*out = fallback;
		return TRUE;
	}
	name = yaml_mapping_get_string_member(m, key);
	*out = (name != NULL) ? lrg_voxel_block_registry_lookup(registry, name) : LRG_VOXEL_AIR;
	if (*out == LRG_VOXEL_AIR)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: %s: no block named \"%s\"", where, key,
		            (name != NULL) ? name : "(none)");
		return FALSE;
	}
	return TRUE;
}

/* a `[low, high]` range; a missing key keeps @out */
static void
range_of(
	YamlMapping *m,
	const gchar *key,
	gfloat      *out
){
	YamlSequence *seq;

	if (m == NULL || !yaml_mapping_has_member(m, key))
		return;
	seq = yaml_mapping_get_sequence_member(m, key);
	if (seq == NULL || yaml_sequence_get_length(seq) != 2)
		return;
	out[0] = (gfloat)yaml_node_get_double(yaml_sequence_get_element(seq, 0));
	out[1] = (gfloat)yaml_node_get_double(yaml_sequence_get_element(seq, 1));
}

gint
craft_overworld_biome_index(
	CraftOverworld *self,
	const gchar    *name
){
	guint i;

	for (i = 0; i < self->n_biomes; i++)
		if (g_strcmp0(self->biomes[i].name, name) == 0)
			return (gint)i;
	return -1;
}

/* resolves a list of biome names into indices (unknown names are errors) */
static gboolean
biome_list(
	CraftOverworld  *self,
	YamlMapping     *m,
	const gchar     *key,
	guint8          *out,
	guint           *n_out,
	guint            max,
	const gchar     *where,
	GError         **error
){
	YamlSequence *seq;
	guint i;

	*n_out = 0;
	if (m == NULL || !yaml_mapping_has_member(m, key))
		return TRUE;
	seq = yaml_mapping_get_sequence_member(m, key);
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && *n_out < max; i++)
	{
		const gchar *name = yaml_node_get_string(yaml_sequence_get_element(seq, i));
		gint idx = craft_overworld_biome_index(self, name);

		if (idx < 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: %s: no biome named \"%s\"", where, key,
			            (name != NULL) ? name : "(none)");
			return FALSE;
		}
		out[(*n_out)++] = (guint8)idx;
	}
	return TRUE;
}

static const gchar *const tree_kinds[] = {
	"oak", "birch", "spruce", "acacia", "jungle", "palm", "giant_mushroom", "cactus", NULL
};
static const gchar *const feature_kinds[] = {
	"boulder", "lake", "pond", "lava_pool", "ice_spike", "magma", NULL
};
static const gchar *const role_names[] = {
	"none", "ocean", "deep_ocean", "beach", "river", "peaks", NULL
};

static gint
name_index(
	const gchar *const *names,
	const gchar        *name
){
	gint i;

	for (i = 0; name != NULL && names[i] != NULL; i++)
		if (strcmp(names[i], name) == 0)
			return i;
	return -1;
}

/* first pass over a biome: everything except host lists (which name others) */
static gboolean
parse_biome(
	CraftOverworld         *self,
	LrgVoxelBlockRegistry  *registry,
	YamlMapping            *m,
	OwBiome                *b,
	GError                **error
){
	const gchar *size;
	YamlSequence *seq;
	guint i;

	b->name = g_strdup(yaml_mapping_get_string_member(m, "name"));
	if (b->name == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "biomes: an entry has no name");
		return FALSE;
	}
	b->temp[0] = 0.0f;
	b->temp[1] = 1.0f;
	b->humid[0] = 0.0f;
	b->humid[1] = 1.0f;
	range_of(m, "temperature", b->temp);
	range_of(m, "humidity", b->humid);
	if (yaml_mapping_has_member(m, "role"))
	{
		gint role = name_index(role_names, yaml_mapping_get_string_member(m, "role"));

		if (role <= 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "biome %s: unknown role", b->name);
			return FALSE;
		}
		b->size = OW_SIZE_ROLE;
		b->role = (guint8)role;
	}
	else
	{
		size = yaml_mapping_has_member(m, "size") ? yaml_mapping_get_string_member(m, "size") : "large";
		if (g_strcmp0(size, "large") == 0)
			b->size = OW_SIZE_LARGE;
		else if (g_strcmp0(size, "medium") == 0)
			b->size = OW_SIZE_MEDIUM;
		else if (g_strcmp0(size, "small") == 0)
			b->size = OW_SIZE_SMALL;
		else
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "biome %s: size is large, medium or small", b->name);
			return FALSE;
		}
	}
	b->rarity = (gfloat)num(m, "rarity", 0.05);
	if (!block_of(registry, m, "surface", self->b_grass, &b->surface, b->name, error) ||
	    !block_of(registry, m, "filler", self->b_dirt, &b->filler, b->name, error) ||
	    !block_of(registry, m, "underwater", self->b_gravel, &b->underwater, b->name, error) ||
	    !block_of(registry, m, "stone-cap", LRG_VOXEL_AIR, &b->stone_cap, b->name, error))
		return FALSE;
	b->filler_depth = (gint)num(m, "filler-depth", 3);
	b->height = (gfloat)num(m, "height", 0);
	b->hills = (gfloat)num(m, "hills", 1);
	b->terrace = (gfloat)num(m, "terrace", 0);
	b->snow_line = yaml_mapping_has_member(m, "snow-line") ? (gint)num(m, "snow-line", 0) : G_MAXINT;
	b->frozen = yaml_mapping_has_member(m, "frozen") && yaml_mapping_get_boolean_member(m, "frozen");

	seq = yaml_mapping_has_member(m, "bands") ? yaml_mapping_get_sequence_member(m, "bands") : NULL;
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && b->n_bands < OW_MAX_BANDS; i++)
	{
		const gchar *name = yaml_node_get_string(yaml_sequence_get_element(seq, i));
		guint16 id = (name != NULL) ? lrg_voxel_block_registry_lookup(registry, name) : LRG_VOXEL_AIR;

		if (id == LRG_VOXEL_AIR)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "biome %s: bands: no block \"%s\"", b->name, name);
			return FALSE;
		}
		b->bands[b->n_bands++] = id;
	}

	seq = yaml_mapping_has_member(m, "trees") ? yaml_mapping_get_sequence_member(m, "trees") : NULL;
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && b->n_trees < OW_MAX_TREES; i++)
	{
		YamlMapping *t = yaml_node_get_mapping(yaml_sequence_get_element(seq, i));
		gint kind = name_index(tree_kinds, t != NULL ? yaml_mapping_get_string_member(t, "kind") : NULL);

		if (kind < 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "biome %s: trees: unknown kind", b->name);
			return FALSE;
		}
		b->trees[b->n_trees].kind = (guint8)kind;
		b->trees[b->n_trees].density = (gfloat)num(t, "density", 0.1);
		b->n_trees++;
	}

	seq = yaml_mapping_has_member(m, "plants") ? yaml_mapping_get_sequence_member(m, "plants") : NULL;
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && b->n_plants < OW_MAX_PLANTS; i++)
	{
		YamlMapping *p = yaml_node_get_mapping(yaml_sequence_get_element(seq, i));

		if (!block_of(registry, p, "block", LRG_VOXEL_AIR, &b->plants[b->n_plants].block, b->name, error))
			return FALSE;
		if (b->plants[b->n_plants].block == LRG_VOXEL_AIR)
			continue;
		b->plants[b->n_plants].density = (gfloat)num(p, "density", 0.01);
		b->n_plants++;
	}

	seq = yaml_mapping_has_member(m, "features") ? yaml_mapping_get_sequence_member(m, "features") : NULL;
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && b->n_features < OW_MAX_FEATURES; i++)
	{
		YamlMapping *f = yaml_node_get_mapping(yaml_sequence_get_element(seq, i));
		gint kind = name_index(feature_kinds, f != NULL ? yaml_mapping_get_string_member(f, "kind") : NULL);

		if (kind < 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "biome %s: features: unknown kind", b->name);
			return FALSE;
		}
		b->features[b->n_features].kind = (guint8)kind;
		b->features[b->n_features].density = (gfloat)num(f, "density", 0.001);
		b->n_features++;
	}
	return TRUE;
}

static void
lookup_blocks(
	CraftOverworld        *self,
	LrgVoxelBlockRegistry *r
){
#define LOOK(field, name) self->field = lrg_voxel_block_registry_lookup(r, name)
	LOOK(b_stone, "stone");
	LOOK(b_deepslate, "deepslate");
	LOOK(b_bedrock, "bedrock");
	LOOK(b_water, "water");
	LOOK(b_lava, "lava");
	LOOK(b_ice, "ice");
	LOOK(b_packed_ice, "packed_ice");
	LOOK(b_snow, "snow");
	LOOK(b_dirt, "dirt");
	LOOK(b_grass, "grass");
	/* the grass of other climates (0.46): absent in an old registry is fine */
	self->b_grass_types[0] = lrg_voxel_block_registry_lookup(r, "meadow_grass");
	self->b_grass_types[1] = lrg_voxel_block_registry_lookup(r, "dry_grass");
	self->b_grass_types[2] = lrg_voxel_block_registry_lookup(r, "tundra_grass");
	self->b_grass_types[3] = lrg_voxel_block_registry_lookup(r, "marsh_grass");
	LOOK(b_sand, "sand");
	LOOK(b_red_sand, "red_sand");
	LOOK(b_gravel, "gravel");
	LOOK(b_clay, "clay");
	LOOK(b_mud, "mud");
	LOOK(b_podzol, "podzol");
	LOOK(b_sandstone, "sandstone");
	LOOK(b_granite, "granite");
	LOOK(b_marble, "marble");
	LOOK(b_basalt, "basalt");
	LOOK(b_magma, "magma");
	LOOK(b_dripstone, "dripstone");
	LOOK(b_moss, "moss_block");
	LOOK(b_glow_crystal, "glow_crystal");
	LOOK(b_cobblestone, "cobblestone");
	LOOK(b_mossy_cobblestone, "mossy_cobblestone");
	LOOK(b_stone_bricks, "stone_bricks");
	LOOK(b_cracked_stone_bricks, "cracked_stone_bricks");
	LOOK(b_mossy_stone_bricks, "mossy_stone_bricks");
	LOOK(b_oak_log, "oak_log");
	LOOK(b_oak_leaves, "oak_leaves");
	LOOK(b_oak_planks, "oak_planks");
	LOOK(b_spruce_log, "spruce_log");
	LOOK(b_spruce_leaves, "spruce_leaves");
	LOOK(b_spruce_planks, "spruce_planks");
	LOOK(b_birch_log, "birch_log");
	LOOK(b_birch_leaves, "birch_leaves");
	LOOK(b_acacia_log, "acacia_log");
	LOOK(b_acacia_leaves, "acacia_leaves");
	LOOK(b_jungle_log, "jungle_log");
	LOOK(b_jungle_leaves, "jungle_leaves");
	LOOK(b_cactus, "cactus");
	LOOK(b_red_cap, "red_mushroom_cap");
	LOOK(b_brown_cap, "brown_mushroom_cap");
	LOOK(b_stem, "mushroom_stem");
	LOOK(b_sugar_cane, "sugar_cane");
	LOOK(b_tall_grass, "tall_grass");
	LOOK(b_cobweb, "cobweb");
	LOOK(b_torch, "torch");
	LOOK(b_loot_chest, "loot_chest");
	LOOK(b_crafting_table, "crafting_table");
	LOOK(b_bed, "bed");
	LOOK(b_bookshelf, "bookshelf");
	LOOK(b_glass, "glass");
	LOOK(b_concrete, "concrete");
	LOOK(b_lamp, "lamp");
	LOOK(b_computer, "computer");
	LOOK(b_steel_block, "steel_block");
	LOOK(b_pipe, "pipe");
	LOOK(b_tnt, "tnt");
	LOOK(b_hay, "hay_bale");
	LOOK(b_bricks, "bricks");
	LOOK(b_crude_oil, "crude_oil");
	LOOK(b_trade_stall, "trade_stall");
	LOOK(b_wood_fence, "wood_fence");
	LOOK(b_table, "table");
	LOOK(b_chair, "chair");
	LOOK(b_barrel, "barrel");
	LOOK(b_tank, "tank");
	LOOK(b_fuel_pump, "fuel_pump");
	LOOK(b_steel_railing, "steel_railing");
	LOOK(b_traffic_cone, "traffic_cone");
	LOOK(b_planks_slab, "planks_slab");
#undef LOOK
	/* a missing optional block falls back to a plain one */
	if (self->b_packed_ice == LRG_VOXEL_AIR)
		self->b_packed_ice = self->b_ice;
	if (self->b_mossy_cobblestone == LRG_VOXEL_AIR)
		self->b_mossy_cobblestone = self->b_cobblestone;
	if (self->b_spruce_planks == LRG_VOXEL_AIR)
		self->b_spruce_planks = self->b_oak_planks;
	if (self->b_birch_log == LRG_VOXEL_AIR)
		self->b_birch_log = self->b_oak_log;
	if (self->b_birch_leaves == LRG_VOXEL_AIR)
		self->b_birch_leaves = self->b_oak_leaves;
	if (self->b_acacia_log == LRG_VOXEL_AIR)
		self->b_acacia_log = self->b_oak_log;
	if (self->b_acacia_leaves == LRG_VOXEL_AIR)
		self->b_acacia_leaves = self->b_oak_leaves;
	if (self->b_jungle_log == LRG_VOXEL_AIR)
		self->b_jungle_log = self->b_oak_log;
	if (self->b_jungle_leaves == LRG_VOXEL_AIR)
		self->b_jungle_leaves = self->b_oak_leaves;
}

static gboolean
load_recipe(
	CraftOverworld         *self,
	LrgVoxelBlockRegistry  *registry,
	const gchar            *path,
	GError                **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	YamlNode *root_node;
	YamlMapping *root;
	YamlMapping *m;
	YamlSequence *seq;
	guint i;

	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: %s", path, local->message);
		return FALSE;
	}
	root_node = yaml_parser_get_root(parser);
	if (root_node == NULL || yaml_node_get_node_type(root_node) != YAML_NODE_MAPPING)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: expected a mapping", path);
		return FALSE;
	}
	root = yaml_node_get_mapping(root_node);

	self->sea = (gint)num(root, "sea-level", 64);
	self->lava_level = (gint)num(root, "lava-level", -200);
	self->snow_line = (gint)num(root, "snow-line", 175);
	self->blend = CLAMP((gfloat)num(root, "biome-blend", 0), 0.0f, 48.0f);
	self->wander = CLAMP((gfloat)num(root, "biome-wander", 0), 0.0f, 256.0f);

	m = yaml_mapping_has_member(root, "terrain") ? yaml_mapping_get_mapping_member(root, "terrain") : NULL;
	self->continent_scale = (gfloat)num(m, "continent-scale", 0.0007);
	self->erosion_scale = (gfloat)num(m, "erosion-scale", 0.0011);
	self->ridge_scale = (gfloat)num(m, "ridge-scale", 0.0028);
	self->hill_scale = (gfloat)num(m, "hill-scale", 0.009);
	self->hill_amplitude = (gfloat)num(m, "hill-amplitude", 14);
	self->mountain_height = (gfloat)num(m, "mountain-height", 190);
	self->river_scale = (gfloat)num(m, "river-scale", 0.0013);
	self->river_width = (gfloat)num(m, "river-width", 0.045);

	m = yaml_mapping_has_member(root, "caves") ? yaml_mapping_get_mapping_member(root, "caves") : NULL;
	{
		YamlMapping *c = (m != NULL && yaml_mapping_has_member(m, "cheese")) ? yaml_mapping_get_mapping_member(m, "cheese") : NULL;
		YamlMapping *s = (m != NULL && yaml_mapping_has_member(m, "spaghetti")) ? yaml_mapping_get_mapping_member(m, "spaghetti") : NULL;
		YamlMapping *n = (m != NULL && yaml_mapping_has_member(m, "noodle")) ? yaml_mapping_get_mapping_member(m, "noodle") : NULL;
		YamlMapping *cv = (m != NULL && yaml_mapping_has_member(m, "caverns")) ? yaml_mapping_get_mapping_member(m, "caverns") : NULL;
		YamlMapping *rv = (m != NULL && yaml_mapping_has_member(m, "ravines")) ? yaml_mapping_get_mapping_member(m, "ravines") : NULL;

		self->cheese_scale = (gfloat)num(c, "scale", 0.011);
		self->cheese_threshold = (gfloat)num(c, "threshold", 0.6);
		self->cheese_deep_threshold = (gfloat)num(c, "deep-threshold", 0.5);
		self->spaghetti_scale = (gfloat)num(s, "scale", 0.011);
		self->spaghetti_radius = (gfloat)num(s, "radius", 0.06);
		self->noodle_scale = (gfloat)num(n, "scale", 0.035);
		self->noodle_radius = (gfloat)num(n, "radius", 0.035);
		self->noodle_max_y = (gint)num(n, "max-y", 40);
		self->cavern_cell = MAX(64, (gint)num(cv, "cell", 320));
		self->cavern_chance = (gfloat)num(cv, "chance", 0.4);
		self->cavern_min_y = (gint)num(cv, "min-y", -170);
		self->cavern_max_y = (gint)num(cv, "max-y", -60);
		self->ravine_cell = MAX(64, (gint)num(rv, "cell", 224));
		self->ravine_chance = (gfloat)num(rv, "chance", 0.22);
		self->roof = (gint)num(m, "roof", 5);
	}

	/* biomes: everything but hosts, then hosts (they name each other) */
	seq = yaml_mapping_has_member(root, "biomes") ? yaml_mapping_get_sequence_member(root, "biomes") : NULL;
	if (seq == NULL || yaml_sequence_get_length(seq) == 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: no biomes", path);
		return FALSE;
	}
	for (i = 0; i < yaml_sequence_get_length(seq) && self->n_biomes < OW_MAX_BIOMES; i++)
	{
		YamlMapping *b = yaml_node_get_mapping(yaml_sequence_get_element(seq, i));

		if (b == NULL || !parse_biome(self, registry, b, &self->biomes[self->n_biomes], error))
		{
			/* the entry is not counted, so craft_overworld_free() would miss its name */
			g_clear_pointer(&self->biomes[self->n_biomes].name, g_free);
			if (error != NULL && *error == NULL)
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: biomes[%u] is not a mapping", path, i);
			return FALSE;
		}
		self->n_biomes++;
	}
	for (i = 0; i < self->n_biomes; i++)
	{
		YamlMapping *b = yaml_node_get_mapping(yaml_sequence_get_element(seq, i));
		OwBiome *biome = &self->biomes[i];

		if (!biome_list(self, b, "host", biome->hosts, &biome->n_hosts, OW_MAX_HOSTS, biome->name, error))
			return FALSE;
		if (biome->size == OW_SIZE_ROLE && self->n_roles[biome->role] < 4)
			self->roles[biome->role][self->n_roles[biome->role]++] = (guint8)i;
	}
	for (i = 0; i < self->n_biomes; i++)
		if (self->biomes[i].size == OW_SIZE_LARGE)
			break;
	if (i == self->n_biomes)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: no large biome", path);
		return FALSE;
	}

	/* strata */
	seq = yaml_mapping_has_member(root, "strata") ? yaml_mapping_get_sequence_member(root, "strata") : NULL;
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && self->n_strata < OW_MAX_STRATA; i++)
	{
		YamlMapping *s = yaml_node_get_mapping(yaml_sequence_get_element(seq, i));
		OwStratum *st = &self->strata[self->n_strata];

		if (!block_of(registry, s, "block", LRG_VOXEL_AIR, &st->block, "strata", error))
			return FALSE;
		st->scale = (gfloat)num(s, "scale", 0.02);
		st->threshold = (gfloat)num(s, "threshold", 0.6);
		st->min_y = (gint)num(s, "min-y", -256);
		st->max_y = (gint)num(s, "max-y", 256);
		if (st->block != LRG_VOXEL_AIR)
			self->n_strata++;
	}

	/* ores */
	seq = yaml_mapping_has_member(root, "ores") ? yaml_mapping_get_sequence_member(root, "ores") : NULL;
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && self->n_ores < OW_MAX_ORES; i++)
	{
		YamlMapping *o = yaml_node_get_mapping(yaml_sequence_get_element(seq, i));
		OwOre *ore = &self->ores[self->n_ores];

		if (!block_of(registry, o, "block", LRG_VOXEL_AIR, &ore->block, "ores", error) ||
		    !biome_list(self, o, "biomes", ore->biomes, &ore->n_biomes, OW_MAX_ORE_BIOMES, "ores", error))
			return FALSE;
		/* Fix: CWE-190/CWE-835 — a negative or enormous count wrapped to a huge unsigned loop bound
		 * (a generator thread spinning for hours); bound both */
		ore->veins = (guint)CLAMP(num(o, "veins", 4), 0.0, 256.0);
		ore->size = (guint)CLAMP(num(o, "size", 6), 1.0, 512.0);
		ore->min_y = (gint)num(o, "min-y", -256);
		ore->max_y = (gint)num(o, "max-y", 256);
		if (ore->block != LRG_VOXEL_AIR)
			self->n_ores++;
	}

	/* structures: the builders are code; the recipe tunes where they go */
	craft_overworld_structures_init(self);
	seq = yaml_mapping_has_member(root, "structures") ? yaml_mapping_get_sequence_member(root, "structures") : NULL;
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq); i++)
	{
		YamlMapping *s = yaml_node_get_mapping(yaml_sequence_get_element(seq, i));
		const gchar *name = (s != NULL) ? yaml_mapping_get_string_member(s, "name") : NULL;
		guint k;

		for (k = 0; k < self->n_structures; k++)
			if (g_strcmp0(self->structures[k].name, name) == 0)
				break;
		if (k == self->n_structures)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: structures: no structure named \"%s\"", path,
			            (name != NULL) ? name : "(none)");
			return FALSE;
		}
		self->structures[k].cell = MAX(32, (gint)num(s, "cell", self->structures[k].cell));
		self->structures[k].chance = (gfloat)num(s, "chance", self->structures[k].chance);
		if (yaml_mapping_has_member(s, "biomes") &&
		    !biome_list(self, s, "biomes", self->structures[k].biomes, &self->structures[k].n_biomes,
		                G_N_ELEMENTS(self->structures[k].biomes), name, error))
			return FALSE;
	}
	return TRUE;
}

/* ========================================================================
 * climate and biomes
 * ======================================================================== */

/* warps a coordinate so biome borders are ragged, not round blobs */
static void
warp(
	CraftOverworld *self,
	gfloat          x,
	gfloat          z,
	gfloat         *wx,
	gfloat         *wz
){
	*wx = x + 28.0f * fbm2(x * 0.011f + 7.3f, z * 0.011f - 3.1f, 2, self->seed ^ 0x5a17u);
	*wz = z + 28.0f * fbm2(x * 0.011f - 9.7f, z * 0.011f + 5.9f, 2, self->seed ^ 0x9e11u);
	/* overworld3 (0.67): long bays and headlands on top of the ragged edge */
	if (self->wander > 0.0f)
	{
		*wx += self->wander * fbm2(x * 0.0031f - 41.0f, z * 0.0031f + 19.0f, 3, self->seed ^ 0x3a2du);
		*wz += self->wander * fbm2(x * 0.0031f + 67.0f, z * 0.0031f - 23.0f, 3, self->seed ^ 0x71c3u);
	}
}

/* temperature and humidity in [0, 1] at a scale */
static void
climate(
	CraftOverworld *self,
	gfloat          x,
	gfloat          z,
	gfloat          scale,
	guint32         salt,
	gfloat         *t,
	gfloat         *h
){
	*t = 0.5f + 0.9f * fbm2(x * scale + 300.0f, z * scale - 211.0f, 2, self->seed ^ (0x7e3au + salt));
	*h = 0.5f + 0.9f * fbm2(x * scale - 613.0f, z * scale + 77.0f, 2, self->seed ^ (0x4a1du + salt));
	*t = CLAMP(*t, 0.0f, 1.0f);
	*h = CLAMP(*h, 0.0f, 1.0f);
}

static gboolean
in_range(
	const gfloat *r,
	gfloat        v
){
	return v >= r[0] && v <= r[1];
}

static gboolean
hosted_by(
	const OwBiome *b,
	guint8         host
){
	guint i;

	for (i = 0; i < b->n_hosts; i++)
		if (b->hosts[i] == host)
			return TRUE;
	return FALSE;
}

/*
 * land_biome:
 *
 * The climate biome of a point (before oceans, beaches, rivers and
 * peaks): a large biome by the continental climate, a medium one by the
 * regional climate inside its host, then a small patch inside that.
 */
static guint8
land_biome(
	CraftOverworld *self,
	gfloat          x,
	gfloat          z,
	gfloat         *out_temp
){
	gfloat wx;
	gfloat wz;
	gfloat t;
	gfloat h;
	gfloat mt;
	gfloat mh;
	guint8 pick = 0;
	gboolean found = FALSE;
	guint i;

	warp(self, x, z, &wx, &wz);
	climate(self, wx, wz, 0.00042f, 0, &t, &h);
	if (out_temp != NULL)
		*out_temp = t;
	for (i = 0; i < self->n_biomes; i++)
	{
		const OwBiome *b = &self->biomes[i];

		if (b->size != OW_SIZE_LARGE)
			continue;
		if (!found)
		{
			pick = (guint8)i;
			found = TRUE;
		}
		if (in_range(b->temp, t) && in_range(b->humid, h))
		{
			pick = (guint8)i;
			break;
		}
	}

	/* medium: the regional climate, inside its host */
	climate(self, wx, wz, 0.0016f, 0x1000u, &mt, &mh);
	for (i = 0; i < self->n_biomes; i++)
	{
		const OwBiome *b = &self->biomes[i];

		if (b->size == OW_SIZE_MEDIUM && hosted_by(b, pick) && in_range(b->temp, mt) && in_range(b->humid, mh))
		{
			pick = (guint8)i;
			break;
		}
	}

	/* small: patches covering about `rarity` of their host */
	for (i = 0; i < self->n_biomes; i++)
	{
		const OwBiome *b = &self->biomes[i];
		gfloat blob;

		if (b->size != OW_SIZE_SMALL || !hosted_by(b, pick))
			continue;
		blob = fbm2(wx * 0.014f + (gfloat)i * 91.7f, wz * 0.014f - (gfloat)i * 37.3f, 2, self->seed ^ (0xb10bu + i));
		/* fbm2 is roughly normal around 0 with sd ~0.3 */
		if (blob > 0.62f - 0.9f * b->rarity)
		{
			pick = (guint8)i;
			break;
		}
	}
	return pick;
}

/*
 * mixed_biome:
 *
 * The biome a column's surface, plants and trees come from.  In
 * overworld3 (0.67) that is the land biome of a point a little way off:
 * the offset is noise a few blocks across plus a little per column, so
 * within `blend` blocks of a border the two sides mix in clumps, thinning
 * out with distance, instead of meeting in a line.  Heights are blended
 * apart from this (blend_params()), from the biomes as they are.
 *
 * overworld4 (0.97) leaves out the part per column and draws the clumps
 * larger: on a slope each column shows its whole side, and single columns of
 * three biomes looked like static on a screen.
 */
static guint8
mixed_biome(
	CraftOverworld *self,
	gint            x,
	gint            z,
	gfloat         *out_temp
){
	gfloat fx = (gfloat)x;
	gfloat fz = (gfloat)z;
	guint32 h;
	gfloat dx;
	gfloat dz;

	if (self->blend <= 0.0f)
		return land_biome(self, fx, fz, out_temp);
	if (self->patches)
	{
		dx = 1.9f * fbm2(fx * 0.045f + 11.0f, fz * 0.045f - 5.0f, 1, self->seed ^ 0x2e01u) + 0.1f * fbm2(fx * 0.12f, fz * 0.12f, 1, self->seed ^ 0x2e03u);
		dz = 1.9f * fbm2(fx * 0.045f - 29.0f, fz * 0.045f + 31.0f, 1, self->seed ^ 0x2e02u) + 0.1f * fbm2(fx * 0.12f + 7.0f, fz * 0.12f, 1, self->seed ^ 0x2e04u);
		return land_biome(self, fx + self->blend * CLAMP(dx, -1.0f, 1.0f), fz + self->blend * CLAMP(dz, -1.0f, 1.0f), out_temp);
	}
	h = ow_hash(x, 0xb1e4, z, self->seed ^ 0xb1e40u);
	dx = 1.7f * fbm2(fx * 0.13f + 11.0f, fz * 0.13f - 5.0f, 2, self->seed ^ 0x2e01u) + 0.35f * (ow_unit(h) - 0.5f);
	dz = 1.7f * fbm2(fx * 0.13f - 29.0f, fz * 0.13f + 31.0f, 2, self->seed ^ 0x2e02u) + 0.35f * (ow_unit(h * 2654435761u) - 0.5f);
	return land_biome(self, fx + self->blend * CLAMP(dx, -1.0f, 1.0f), fz + self->blend * CLAMP(dz, -1.0f, 1.0f), out_temp);
}

/* the height snow starts at in a biome; overworld3's line is not level */
static gint
snow_from(
	CraftOverworld *self,
	guint8          b,
	gint            x,
	gint            z
){
	gint line = (self->biomes[b].snow_line != G_MAXINT) ? self->biomes[b].snow_line : self->snow_line;

	if (self->blend > 0.0f)
		line += (gint)lroundf(14.0f * fbm2((gfloat)x * 0.06f, (gfloat)z * 0.06f, 3, self->seed ^ 0x5e0fu));
	return line;
}

/* the role biome for a temperature (the first variant whose range holds it) */
static guint8
role_biome(
	CraftOverworld *self,
	guint           role,
	gfloat          temp,
	guint8          fallback
){
	guint i;

	for (i = 0; i < self->n_roles[role]; i++)
	{
		const OwBiome *b = &self->biomes[self->roles[role][i]];

		if (in_range(b->temp, temp))
			return self->roles[role][i];
	}
	return (self->n_roles[role] > 0) ? self->roles[role][self->n_roles[role] - 1] : fallback;
}

/* ========================================================================
 * terrain height
 * ======================================================================== */

/* the continent field to a base height (piecewise, smooth enough) */
static gfloat
continent_height(
	gfloat c,
	gint   sea
){
	static const gfloat at[] = { -0.55f, -0.25f, -0.12f, -0.04f, 0.3f, 0.7f };
	static const gfloat dh[] = { -40.0f, -22.0f, -6.0f, 2.0f, 16.0f, 28.0f };
	guint i;

	if (c <= at[0])
		return (gfloat)sea + dh[0];
	for (i = 1; i < G_N_ELEMENTS(at); i++)
		if (c <= at[i])
			return (gfloat)sea + lerpf(dh[i - 1], dh[i], smooth(at[i - 1], at[i], c));
	return (gfloat)sea + dh[G_N_ELEMENTS(dh) - 1];
}

typedef struct
{
	gfloat height;
	gfloat continent;
	gfloat mountain;
	gfloat river;   /* 0 off the river, 1 in its bed */
} OwColumn;

/*
 * terrain:
 *
 * The height of a column from the noise fields and the blended biome
 * shaping (@bh height, @hills, @terrace).
 */
static void
terrain(
	CraftOverworld *self,
	gfloat          x,
	gfloat          z,
	gfloat          bh,
	gfloat          hills,
	gfloat          terrace,
	OwColumn       *out
){
	gfloat c;
	gfloat e;
	gfloat r;
	gfloat inland;
	gfloat mount;
	gfloat flat;
	gfloat h;
	gfloat rv;
	gfloat w;

	/* biased towards land: about a third of the world is sea */
	c = fbm2(x * self->continent_scale + 11.3f, z * self->continent_scale - 7.1f, 5, self->seed ^ 0xc0c0u) + 0.1f;
	e = fbm2(x * self->erosion_scale - 51.9f, z * self->erosion_scale + 23.7f, 4, self->seed ^ 0xe205u);
	r = 1.0f - fabsf(fbm2(x * self->ridge_scale + 3.7f, z * self->ridge_scale + 91.1f, 4, self->seed ^ 0x41d6u));
	inland = smooth(-0.1f, 0.12f, c);
	mount = smooth(-0.02f, -0.42f, e) * inland;
	flat = smooth(0.05f, 0.45f, e);

	h = continent_height(c, self->sea);
	h += mount * (0.18f + 0.82f * r * r * r) * self->mountain_height;
	h += fbm2(x * self->hill_scale, z * self->hill_scale, 4, self->seed ^ 0x4111u) * self->hill_amplitude * hills *
	     (1.0f - 0.65f * flat) * (0.25f + 0.75f * inland);
	h += fbm2(x * 0.05f, z * 0.05f, 2, self->seed ^ 0xde7au) * 1.3f;
	h += bh * inland;

	/* terraces (badlands): steps of 8 with steep risers */
	if (terrace > 0.0f && h > (gfloat)self->sea + 3.0f)
	{
		gfloat t = (h - (gfloat)self->sea) / 8.0f;
		gfloat stepped = (gfloat)self->sea + (floorf(t) + smooth(0.55f, 0.8f, t - floorf(t))) * 8.0f;

		h = lerpf(h, stepped, CLAMP(terrace, 0.0f, 1.0f));
	}

	/* rivers: a valley along the zero line of a noise field, cut down to
	 * below sea level so water fills its bed */
	rv = fabsf(fbm2(x * self->river_scale + 41.0f, z * self->river_scale - 17.0f, 3, self->seed ^ 0x51feu));
	w = self->river_width;
	out->river = 0.0f;
	if (rv < 2.0f * w && c > -0.14f)
	{
		gfloat k = 1.0f - rv / (2.0f * w);
		gfloat bed = (gfloat)self->sea - 2.0f - 3.0f * smooth(0.5f, 1.0f, k);
		gfloat s = smooth(0.0f, 0.55f, k) * smooth(-0.14f, -0.06f, c);

		if (h > bed)
			h = bed + (h - bed) * (1.0f - s);
		out->river = smooth(0.45f, 0.6f, k) * smooth(-0.14f, -0.06f, c);
	}

	out->height = h;
	out->continent = c;
	out->mountain = mount;
}

/* the biome a column ends up with, given its land biome and terrain */
static guint8
final_biome(
	CraftOverworld *self,
	guint8          land,
	gfloat          temp,
	const OwColumn *col,
	gint            height
){
	if (height < self->sea)
	{
		if (col->river > 0.5f && col->continent > -0.12f)
			return role_biome(self, OW_ROLE_RIVER, temp, land);
		if (col->continent < -0.12f)
			return role_biome(self, (col->continent < -0.45f) ? OW_ROLE_DEEP_OCEAN : OW_ROLE_OCEAN, temp, land);
		return land;
	}
	if (col->continent < -0.02f && height <= self->sea + 3 && col->mountain < 0.2f &&
	    self->biomes[land].size == OW_SIZE_LARGE)
		return role_biome(self, OW_ROLE_BEACH, temp, land);
	if (height > 165 && col->mountain > 0.4f)
		return role_biome(self, OW_ROLE_PEAKS, temp, land);
	return land;
}

/* ========================================================================
 * column areas (cached per chunk column)
 * ======================================================================== */

/* gaussian weights for the 7 x 7 coarse points around a column, by the
 * column's offset inside its coarse cell */
static gfloat blend_weights[COARSE_STEP][COARSE_STEP][2 * COARSE_REACH + 1][2 * COARSE_REACH + 1];
static gsize  blend_ready = 0;

static void
init_blend(void)
{
	gint ox;
	gint oz;
	gint i;
	gint j;

	for (ox = 0; ox < COARSE_STEP; ox++)
		for (oz = 0; oz < COARSE_STEP; oz++)
		{
			gfloat sum = 0.0f;

			for (i = 0; i <= 2 * COARSE_REACH; i++)
				for (j = 0; j <= 2 * COARSE_REACH; j++)
				{
					gfloat dx = (gfloat)((i - COARSE_REACH) * COARSE_STEP - ox);
					gfloat dz = (gfloat)((j - COARSE_REACH) * COARSE_STEP - oz);
					gfloat w = expf(-(dx * dx + dz * dz) / (2.0f * 8.0f * 8.0f));

					blend_weights[ox][oz][i][j] = w;
					sum += w;
				}
			for (i = 0; i <= 2 * COARSE_REACH; i++)
				for (j = 0; j <= 2 * COARSE_REACH; j++)
					blend_weights[ox][oz][i][j] /= sum;
		}
}

/* the blended biome shaping at a column from coarse land biomes */
static void
blend_params(
	CraftOverworld *self,
	const guint8   *coarse,     /* (nullable): COARSE_SPAN^2 land biomes */
	gint            gx0,        /* coarse index of coarse[0] */
	gint            gz0,
	gint            x,
	gint            z,
	gfloat         *bh,
	gfloat         *hills,
	gfloat         *terrace
){
	gint gx = ow_floor_div(x, COARSE_STEP);
	gint gz = ow_floor_div(z, COARSE_STEP);
	gint ox = x - gx * COARSE_STEP;
	gint oz = z - gz * COARSE_STEP;
	gint i;
	gint j;

	*bh = 0.0f;
	*hills = 0.0f;
	*terrace = 0.0f;
	for (i = 0; i <= 2 * COARSE_REACH; i++)
		for (j = 0; j <= 2 * COARSE_REACH; j++)
		{
			gint px = gx + i - COARSE_REACH;
			gint pz = gz + j - COARSE_REACH;
			gfloat w = blend_weights[ox][oz][i][j];
			guint8 b;
			const OwBiome *biome;

			if (coarse != NULL)
				b = coarse[(px - gx0) * COARSE_SPAN + (pz - gz0)];
			else
				b = land_biome(self, (gfloat)(px * COARSE_STEP), (gfloat)(pz * COARSE_STEP), NULL);
			biome = &self->biomes[b];
			*bh += w * biome->height;
			*hills += w * biome->hills;
			*terrace += w * biome->terrace;
		}
}

/* one column outside any area (spawn search, structure origins) */
static void
column_at(
	CraftOverworld *self,
	gint            x,
	gint            z,
	gint           *out_height,
	guint8         *out_biome,
	gint           *out_snow
){
	gfloat bh;
	gfloat hills;
	gfloat terrace;
	gfloat temp;
	OwColumn col;
	guint8 land;
	gint h;

	g_once_init_enter(&blend_ready) ? (init_blend(), g_once_init_leave(&blend_ready, 1)) : (void)0;
	blend_params(self, NULL, 0, 0, x, z, &bh, &hills, &terrace);
	terrain(self, (gfloat)x, (gfloat)z, bh, hills, terrace, &col);
	h = (gint)floorf(col.height);
	h = CLAMP(h, self->min_y + 6, self->max_y - 40);
	/* people's works (0.56): level under settlements, graded under roads */
	if (self->city != NULL)
		h = craft_overworld_city_height(self, x, z, h);
	land = mixed_biome(self, x, z, &temp);
	if (out_height != NULL)
		*out_height = h;
	if (out_biome != NULL)
		*out_biome = final_biome(self, land, temp, &col, h);
	if (out_snow != NULL)
	{
		guint8 b = final_biome(self, land, temp, &col, h);

		*out_snow = snow_from(self, b, x, z);
	}
}

/*
 * craft_overworld_natural_height:
 *
 * The ground height at (@x, @z) before people's works: what the city's
 * settlements level to.
 */
gint
craft_overworld_natural_height(
	CraftOverworld *self,
	gint            x,
	gint            z
){
	gfloat bh;
	gfloat hills;
	gfloat terrace;
	OwColumn col;
	gint h;

	g_once_init_enter(&blend_ready) ? (init_blend(), g_once_init_leave(&blend_ready, 1)) : (void)0;
	blend_params(self, NULL, 0, 0, x, z, &bh, &hills, &terrace);
	terrain(self, (gfloat)x, (gfloat)z, bh, hills, terrace, &col);
	h = (gint)floorf(col.height);
	return CLAMP(h, self->min_y + 6, self->max_y - 40);
}

/*
 * craft_overworld_set_patches:
 *
 * Whether its biomes mix in patches (overworld4 and its kin, 0.97).  Call
 * before generating anything.
 */
void
craft_overworld_set_patches(
	CraftOverworld *self,
	gboolean        patches
){
	self->patches = patches;
}

/*
 * craft_overworld_set_city:
 *
 * Gives the overworld people's works (the city kind, 0.56); it owns
 * @city from now on.  Call before generating anything.
 */
void
craft_overworld_set_city(
	CraftOverworld *self,
	OwCity         *city
){
	g_mutex_lock(&self->lock);
	g_hash_table_remove_all(self->areas);
	g_queue_clear_full(self->area_order, g_free);
	g_mutex_unlock(&self->lock);
	craft_overworld_city_free(self->city);
	self->city = city;
}

static OwArea *
build_area(
	CraftOverworld *self,
	gint            cx,
	gint            cz
){
	OwArea *a = g_new0(OwArea, 1);
	guint8 *coarse;
	gint gx0;
	gint gz0;
	gint i;
	gint j;

	g_once_init_enter(&blend_ready) ? (init_blend(), g_once_init_leave(&blend_ready, 1)) : (void)0;
	a->ref = 1;
	a->x0 = cx * CRAFT_CHUNK_SIZE - OW_MARGIN;
	a->z0 = cz * CRAFT_CHUNK_SIZE - OW_MARGIN;

	/* land biomes every 4 blocks, reaching past the area for blending */
	gx0 = ow_floor_div(a->x0, COARSE_STEP) - COARSE_REACH;
	gz0 = ow_floor_div(a->z0, COARSE_STEP) - COARSE_REACH;
	coarse = g_new(guint8, COARSE_SPAN * COARSE_SPAN);
	for (i = 0; i < COARSE_SPAN; i++)
		for (j = 0; j < COARSE_SPAN; j++)
			coarse[i * COARSE_SPAN + j] = land_biome(self, (gfloat)((gx0 + i) * COARSE_STEP),
			                                         (gfloat)((gz0 + j) * COARSE_STEP), NULL);

	for (i = 0; i < OW_AREA; i++)
		for (j = 0; j < OW_AREA; j++)
		{
			gint x = a->x0 + i;
			gint z = a->z0 + j;
			gfloat bh;
			gfloat hills;
			gfloat terrace;
			gfloat temp;
			OwColumn col;
			guint8 land;
			guint8 b;
			gint h;

			blend_params(self, coarse, gx0, gz0, x, z, &bh, &hills, &terrace);
			terrain(self, (gfloat)x, (gfloat)z, bh, hills, terrace, &col);
			h = (gint)floorf(col.height);
			h = CLAMP(h, self->min_y + 6, self->max_y - 40);
			if (self->city != NULL)
				h = craft_overworld_city_height(self, x, z, h);
			land = mixed_biome(self, x, z, &temp);
			b = final_biome(self, land, temp, &col, h);
			a->height[i * OW_AREA + j] = (gint16)h;
			a->biome[i * OW_AREA + j] = b;
			a->snow[i * OW_AREA + j] = (gint16)MIN(G_MAXINT16, snow_from(self, b, x, z));
		}
	g_free(coarse);
	return a;
}

void
craft_overworld_area_unref(
	OwArea *area
){
	if (area != NULL && g_atomic_int_dec_and_test(&area->ref))
		g_free(area);
}

static gint64
area_key(
	gint cx,
	gint cz
){
	return ((gint64)cx << 32) ^ (gint64)(guint32)cz;
}

/* the area of a chunk column: cached, or built (outside the lock) */
OwArea *
craft_overworld_area_ref(
	CraftOverworld *self,
	gint            cx,
	gint            cz
){
	gint64 key = area_key(cx, cz);
	OwArea *a;

	g_mutex_lock(&self->lock);
	a = g_hash_table_lookup(self->areas, &key);
	if (a != NULL)
		g_atomic_int_inc(&a->ref);
	g_mutex_unlock(&self->lock);
	if (a != NULL)
		return a;

	a = build_area(self, cx, cz);
	g_mutex_lock(&self->lock);
	if (g_hash_table_lookup(self->areas, &key) == NULL)
	{
		gint64 *k = g_new(gint64, 1);

		*k = key;
		g_atomic_int_inc(&a->ref);
		g_hash_table_insert(self->areas, k, a);
		g_queue_push_tail(self->area_order, g_memdup2(&key, sizeof key));
		while (g_queue_get_length(self->area_order) > AREA_CACHE_MAX)
		{
			gint64 *old = g_queue_pop_head(self->area_order);

			g_hash_table_remove(self->areas, old);
			g_free(old);
		}
	}
	g_mutex_unlock(&self->lock);
	return a;
}

/* ========================================================================
 * chunk access
 * ======================================================================== */

gboolean
ow_in_chunk(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z
){
	return x >= c->x0 && x < c->x0 + CRAFT_CHUNK_SIZE && y >= c->y0 && y < c->y0 + CRAFT_CHUNK_SIZE &&
	       z >= c->z0 && z < c->z0 + CRAFT_CHUNK_SIZE;
}

static guint
idx(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z
){
	return lrg_voxel_chunk_index((guint)(x - c->x0), (guint)(y - c->y0), (guint)(z - c->z0));
}

guint16
ow_get(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z
){
	return ow_in_chunk(c, x, y, z) ? c->ids[idx(c, x, y, z)] : LRG_VOXEL_AIR;
}

void
ow_set(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z,
	guint16  id
){
	if (ow_in_chunk(c, x, y, z) && y >= c->ow->min_y && y <= c->ow->max_y)
	{
		guint i = idx(c, x, y, z);

		c->ids[i] = id;
		if (c->states != NULL)
			c->states[i] = 0;
	}
}

void
ow_set_state(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z,
	guint16  id,
	guint16  state
){
	if (!ow_in_chunk(c, x, y, z) || y < c->ow->min_y || y > c->ow->max_y)
		return;
	if (c->states == NULL)
		c->states = g_new0(guint16, CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE);
	c->ids[idx(c, x, y, z)] = id;
	c->states[idx(c, x, y, z)] = state;
}

void
ow_put_if_air(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z,
	guint16  id
){
	if (ow_in_chunk(c, x, y, z) && c->ids[idx(c, x, y, z)] == LRG_VOXEL_AIR)
		ow_set(c, x, y, z, id);
}

gint
ow_height_at(
	OwChunk *c,
	gint     x,
	gint     z
){
	gint i = x - c->area->x0;
	gint j = z - c->area->z0;
	gint h;

	if (i >= 0 && i < OW_AREA && j >= 0 && j < OW_AREA)
		return c->area->height[i * OW_AREA + j];
	column_at(c->ow, x, z, &h, NULL, NULL);
	return h;
}

guint8
ow_biome_at(
	OwChunk *c,
	gint     x,
	gint     z
){
	gint i = x - c->area->x0;
	gint j = z - c->area->z0;
	guint8 b;

	if (i >= 0 && i < OW_AREA && j >= 0 && j < OW_AREA)
		return c->area->biome[i * OW_AREA + j];
	column_at(c->ow, x, z, NULL, &b, NULL);
	return b;
}

/* ========================================================================
 * rock, soil and water
 * ======================================================================== */

static gboolean
is_rock(
	CraftOverworld *self,
	guint16         id
){
	return id != LRG_VOXEL_AIR &&
	       (id == self->b_stone || id == self->b_deepslate || id == self->b_granite || id == self->b_marble ||
	        id == self->b_basalt || id == self->b_sandstone);
}

static gboolean
is_soft(
	CraftOverworld *self,
	guint16         id
){
	return id != LRG_VOXEL_AIR &&
	       (id == self->b_dirt || id == self->b_sand || id == self->b_gravel || id == self->b_clay || id == self->b_mud ||
	        id == self->b_red_sand);
}

static void
fill_columns(
	OwChunk *c
){
	CraftOverworld *self = c->ow;
	gint lx;
	gint lz;

	for (lz = 0; lz < CRAFT_CHUNK_SIZE; lz++)
		for (lx = 0; lx < CRAFT_CHUNK_SIZE; lx++)
		{
			gint ai = (lx + OW_MARGIN) * OW_AREA + (lz + OW_MARGIN);
			gint h = c->area->height[ai];
			gint snow = c->area->snow[ai];
			const OwBiome *b = &self->biomes[c->area->biome[ai]];
			gboolean wet = h < self->sea;
			gint ly;

			for (ly = 0; ly < CRAFT_CHUNK_SIZE; ly++)
			{
				gint y = c->y0 + ly;
				gint depth = h - y;
				guint16 id;

				if (y < self->min_y || y > self->max_y)
					continue;
				if (depth < 0)
				{
					if (y <= self->sea && wet)
						id = (y == self->sea && b->frozen && self->b_ice != LRG_VOXEL_AIR) ? self->b_ice : self->b_water;
					else
						id = LRG_VOXEL_AIR;
				}
				else if (depth == 0 && !wet)
					id = (h >= snow && self->b_snow != LRG_VOXEL_AIR) ? self->b_snow : b->surface;
				else if (wet && depth < 3)
					id = b->underwater;
				else if (depth < b->filler_depth)
					id = b->filler;
				else if (b->n_bands > 0 && y > self->sea - 8 && depth < 60)
					id = b->bands[(guint)ow_floor_div(y, 3) % b->n_bands];
				else if (b->stone_cap != LRG_VOXEL_AIR && depth < b->filler_depth + 6)
					id = b->stone_cap;
				else
					id = self->b_stone;
				c->ids[lrg_voxel_chunk_index((guint)lx, (guint)ly, (guint)lz)] = id;
			}
		}
}

/* ========================================================================
 * caves
 * ======================================================================== */

/* the noise values at one lattice point: cheese, spaghetti a/b, noodle a/b, strata */
static void
lattice_sample(
	CraftOverworld *self,
	gint            x,
	gint            y,
	gint            z,
	gfloat         *v
){
	gfloat fx = (gfloat)x;
	gfloat fy = (gfloat)y;
	gfloat fz = (gfloat)z;
	gfloat cs = self->cheese_scale;
	gfloat ss = self->spaghetti_scale;
	gfloat ns = self->noodle_scale;
	guint i;

	v[0] = fbm3(fx * cs, fy * cs * 1.7f, fz * cs, 3, self->seed ^ 0xc4ee5eu);
	v[1] = lrg_noise_simplex3(fx * ss, fy * ss * 1.4f, fz * ss, self->seed ^ 0x5a6e7u);
	v[2] = lrg_noise_simplex3(fx * ss + 71.3f, fy * ss * 1.4f - 13.1f, fz * ss + 5.7f, self->seed ^ 0x9a61bu);
	v[3] = lrg_noise_simplex3(fx * ns, fy * ns, fz * ns, self->seed ^ 0x2d00du);
	v[4] = lrg_noise_simplex3(fx * ns - 33.1f, fy * ns + 17.9f, fz * ns + 61.3f, self->seed ^ 0x7e0d1u);
	for (i = 0; i < self->n_strata; i++)
	{
		const OwStratum *s = &self->strata[i];

		v[5 + i] = fbm3(fx * s->scale, fy * s->scale * 1.5f, fz * s->scale, 2, self->seed ^ (0x57a7u + i * 101u));
	}
}

/* does the noise say "open" at a voxel (caverns and ravines aside)? */
static gboolean
cave_open(
	CraftOverworld *self,
	const gfloat   *v,
	gint            y,
	gint            surface
){
	gint depth = surface - y;
	gboolean wet = surface < self->sea;
	gint roof = wet ? self->roof + 6 : self->roof;
	gfloat thr;
	gfloat r;

	if (y <= self->min_y + 5 || depth < 0)
		return FALSE;
	thr = lerpf(self->cheese_threshold, self->cheese_deep_threshold, smooth(0.0f, -120.0f, (gfloat)y));
	if (depth > roof && v[0] > thr)
		return TRUE;
	/* spaghetti may break the surface on dry land: cave entrances */
	r = self->spaghetti_radius;
	if ((depth > roof || (!wet && y > self->sea - 4)) && v[1] * v[1] + v[2] * v[2] < r * r)
		return TRUE;
	r = self->noodle_radius;
	if (y < self->noodle_max_y && depth > roof && v[3] * v[3] + v[4] * v[4] < r * r)
		return TRUE;
	return FALSE;
}

gboolean
ow_column_is_cave(
	CraftOverworld *self,
	gint            x,
	gint            y,
	gint            z,
	gint            surface
){
	gint gx = ow_floor_div(x, LATTICE);
	gint gy = ow_floor_div(y, LATTICE);
	gint gz = ow_floor_div(z, LATTICE);
	gfloat fx = (gfloat)(x - gx * LATTICE) / LATTICE;
	gfloat fy = (gfloat)(y - gy * LATTICE) / LATTICE;
	gfloat fz = (gfloat)(z - gz * LATTICE) / LATTICE;
	gfloat corner[8][LATTICE_VALUES];
	gfloat v[LATTICE_VALUES];
	guint k;
	guint n;

	for (k = 0; k < 8; k++)
		lattice_sample(self, (gx + (gint)(k & 1)) * LATTICE, (gy + (gint)((k >> 1) & 1)) * LATTICE,
		               (gz + (gint)((k >> 2) & 1)) * LATTICE, corner[k]);
	for (n = 0; n < 5; n++)
	{
		gfloat x00 = lerpf(corner[0][n], corner[1][n], fx);
		gfloat x10 = lerpf(corner[2][n], corner[3][n], fx);
		gfloat x01 = lerpf(corner[4][n], corner[5][n], fx);
		gfloat x11 = lerpf(corner[6][n], corner[7][n], fx);

		v[n] = lerpf(lerpf(x00, x10, fy), lerpf(x01, x11, fy), fz);
	}
	return cave_open(self, v, y, surface);
}

/* may a cave remove this block? (not water, lava, ice or bedrock) */
static gboolean
carvable(
	CraftOverworld *self,
	guint16         id
){
	return id != LRG_VOXEL_AIR && id != self->b_water && id != self->b_lava && id != self->b_ice &&
	       id != self->b_bedrock && id != self->b_crude_oil;
}

static void
carve(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z,
	guint16  fill
){
	CraftOverworld *self = c->ow;
	guint i = idx(c, x, y, z);

	if (!carvable(self, c->ids[i]))
		return;
	/* nobody builds a town over an open cave (0.69) */
	if (c->roof != NULL && y > c->roof[(x - c->x0) * CRAFT_CHUNK_SIZE + (z - c->z0)])
		return;
	if (y < self->lava_level && self->b_lava != LRG_VOXEL_AIR)
		fill = self->b_lava;
	c->ids[i] = fill;
}

/* the noise caves and rock strata, from the lattice */
static void
carve_noise_caves(
	OwChunk *c
){
	CraftOverworld *self = c->ow;
	gfloat *lat = g_new(gfloat, LATTICE_N * LATTICE_N * LATTICE_N * LATTICE_VALUES);
	gint i;
	gint j;
	gint k;
	gint lx;
	gint ly;
	gint lz;

	for (i = 0; i < LATTICE_N; i++)
		for (j = 0; j < LATTICE_N; j++)
			for (k = 0; k < LATTICE_N; k++)
				lattice_sample(self, c->x0 + i * LATTICE, c->y0 + j * LATTICE, c->z0 + k * LATTICE,
				               &lat[((i * LATTICE_N + j) * LATTICE_N + k) * LATTICE_VALUES]);

	for (lz = 0; lz < CRAFT_CHUNK_SIZE; lz++)
		for (lx = 0; lx < CRAFT_CHUNK_SIZE; lx++)
		{
			gint surface = c->area->height[(lx + OW_MARGIN) * OW_AREA + (lz + OW_MARGIN)];

			for (ly = 0; ly < CRAFT_CHUNK_SIZE; ly++)
			{
				gint y = c->y0 + ly;
				guint vi = lrg_voxel_chunk_index((guint)lx, (guint)ly, (guint)lz);
				gint gi = lx / LATTICE;
				gint gj = ly / LATTICE;
				gint gk = lz / LATTICE;
				gfloat fx = (gfloat)(lx % LATTICE) / LATTICE;
				gfloat fy = (gfloat)(ly % LATTICE) / LATTICE;
				gfloat fz = (gfloat)(lz % LATTICE) / LATTICE;
				gfloat v[LATTICE_VALUES];
				guint n;
				guint nv = 5 + self->n_strata;

				if (y > surface || c->ids[vi] == LRG_VOXEL_AIR)
					continue;
				for (n = 0; n < nv; n++)
				{
#define L(a, b, d) lat[((((gi + (a)) * LATTICE_N) + (gj + (b))) * LATTICE_N + (gk + (d))) * LATTICE_VALUES + n]
					gfloat x00 = lerpf(L(0, 0, 0), L(1, 0, 0), fx);
					gfloat x10 = lerpf(L(0, 1, 0), L(1, 1, 0), fx);
					gfloat x01 = lerpf(L(0, 0, 1), L(1, 0, 1), fx);
					gfloat x11 = lerpf(L(0, 1, 1), L(1, 1, 1), fx);
#undef L
					v[n] = lerpf(lerpf(x00, x10, fy), lerpf(x01, x11, fy), fz);
				}
				/* strata replace plain stone */
				if (c->ids[vi] == self->b_stone)
					for (n = 0; n < self->n_strata; n++)
					{
						const OwStratum *s = &self->strata[n];

						if (y >= s->min_y && y <= s->max_y && v[5 + n] > s->threshold)
						{
							c->ids[vi] = s->block;
							break;
						}
					}
				if (cave_open(self, v, y, surface))
					carve(c, c->x0 + lx, y, c->z0 + lz, LRG_VOXEL_AIR);
			}
		}
	g_free(lat);
}

/* huge caverns: one ellipsoid per lucky cell, with a lake and pillars */
static void
carve_caverns(
	OwChunk *c
){
	CraftOverworld *self = c->ow;
	gint cell = self->cavern_cell;
	gint cx0 = ow_floor_div(c->x0 - 100, cell);
	gint cx1 = ow_floor_div(c->x0 + CRAFT_CHUNK_SIZE + 100, cell);
	gint cz0 = ow_floor_div(c->z0 - 100, cell);
	gint cz1 = ow_floor_div(c->z0 + CRAFT_CHUNK_SIZE + 100, cell);
	gint gx;
	gint gz;

	if (c->y0 > self->cavern_max_y + 50 || c->y0 + CRAFT_CHUNK_SIZE < self->cavern_min_y - 50)
		return;
	for (gx = cx0; gx <= cx1; gx++)
		for (gz = cz0; gz <= cz1; gz++)
		{
			guint32 h = ow_hash(gx, 0x0ca7, gz, self->seed ^ 0xca7e5u);
			gfloat ccx;
			gfloat ccy;
			gfloat ccz;
			gfloat rh;
			gfloat rv;
			gint lx;
			gint ly;
			gint lz;

			if (ow_unit(h) >= self->cavern_chance)
				continue;
			ccx = (gfloat)(gx * cell) + 90.0f + ow_unit(ow_hash(gx, 1, gz, h)) * (gfloat)(cell - 180);
			ccz = (gfloat)(gz * cell) + 90.0f + ow_unit(ow_hash(gx, 2, gz, h)) * (gfloat)(cell - 180);
			ccy = (gfloat)self->cavern_min_y + ow_unit(ow_hash(gx, 3, gz, h)) * (gfloat)(self->cavern_max_y - self->cavern_min_y);
			rh = 40.0f + ow_unit(ow_hash(gx, 4, gz, h)) * 48.0f;
			rv = 16.0f + ow_unit(ow_hash(gx, 5, gz, h)) * 18.0f;
			if ((gfloat)c->x0 > ccx + rh * 1.3f || (gfloat)(c->x0 + CRAFT_CHUNK_SIZE) < ccx - rh * 1.3f ||
			    (gfloat)c->z0 > ccz + rh * 1.3f || (gfloat)(c->z0 + CRAFT_CHUNK_SIZE) < ccz - rh * 1.3f ||
			    (gfloat)c->y0 > ccy + rv * 1.3f || (gfloat)(c->y0 + CRAFT_CHUNK_SIZE) < ccy - rv * 1.3f)
				continue;

			for (lz = 0; lz < CRAFT_CHUNK_SIZE; lz++)
				for (lx = 0; lx < CRAFT_CHUNK_SIZE; lx++)
				{
					gint x = c->x0 + lx;
					gint z = c->z0 + lz;
					gfloat dx = ((gfloat)x - ccx) / rh;
					gfloat dz = ((gfloat)z - ccz) / rh;
					gint pcx = ow_floor_div(x, 20);
					gint pcz = ow_floor_div(z, 20);
					guint32 ph = ow_hash(pcx, 0x9111, pcz, h);
					gboolean pillar = FALSE;

					if (dx * dx + dz * dz > 1.7f)
						continue;
					/* a pillar in some 20 x 20 cells */
					if (ow_unit(ph) < 0.45f)
					{
						gfloat px = (gfloat)(pcx * 20) + 4.0f + ow_unit(ow_hash(pcx, 1, pcz, ph)) * 12.0f;
						gfloat pz = (gfloat)(pcz * 20) + 4.0f + ow_unit(ow_hash(pcx, 2, pcz, ph)) * 12.0f;
						gfloat pr = 1.5f + ow_unit(ow_hash(pcx, 3, pcz, ph)) * 2.5f;

						pillar = ((gfloat)x - px) * ((gfloat)x - px) + ((gfloat)z - pz) * ((gfloat)z - pz) < pr * pr;
					}
					for (ly = 0; ly < CRAFT_CHUNK_SIZE; ly++)
					{
						gint y = c->y0 + ly;
						gfloat dy = ((gfloat)y - ccy) / rv;
						gfloat edge = 1.0f + 0.3f * fbm3((gfloat)x * 0.045f, (gfloat)y * 0.06f, (gfloat)z * 0.045f, 2,
						                                 self->seed ^ 0xed9eu);

						if (dx * dx + dy * dy + dz * dz >= edge)
							continue;
						if (pillar)
						{
							if (carvable(self, c->ids[idx(c, x, y, z)]) && self->b_dripstone != LRG_VOXEL_AIR)
								c->ids[idx(c, x, y, z)] = self->b_dripstone;
							continue;
						}
						carve(c, x, y, z, (dy < -0.5f) ? self->b_water : LRG_VOXEL_AIR);
					}
				}
		}
}

/* ravines: winding cracks, carved where their path crosses the chunk */
static void
carve_ravines(
	OwChunk *c
){
	CraftOverworld *self = c->ow;
	gint cell = self->ravine_cell;
	gint cx0 = ow_floor_div(c->x0 - 160, cell);
	gint cx1 = ow_floor_div(c->x0 + CRAFT_CHUNK_SIZE + 160, cell);
	gint cz0 = ow_floor_div(c->z0 - 160, cell);
	gint cz1 = ow_floor_div(c->z0 + CRAFT_CHUNK_SIZE + 160, cell);
	gint gx;
	gint gz;

	if (c->y0 > 200 || c->y0 + CRAFT_CHUNK_SIZE < -40)
		return;
	for (gx = cx0; gx <= cx1; gx++)
		for (gz = cz0; gz <= cz1; gz++)
		{
			guint32 h = ow_hash(gx, 0x4a91, gz, self->seed ^ 0x4a914eu);
			gfloat px;
			gfloat pz;
			gfloat py;
			gfloat yaw;
			gfloat phase;
			gint len;
			gint t;

			if (ow_unit(h) >= self->ravine_chance)
				continue;
			px = (gfloat)(gx * cell) + ow_unit(ow_hash(gx, 1, gz, h)) * (gfloat)cell;
			pz = (gfloat)(gz * cell) + ow_unit(ow_hash(gx, 2, gz, h)) * (gfloat)cell;
			py = 18.0f + ow_unit(ow_hash(gx, 3, gz, h)) * 30.0f;
			yaw = ow_unit(ow_hash(gx, 4, gz, h)) * 2.0f * (gfloat)G_PI;
			phase = ow_unit(ow_hash(gx, 5, gz, h)) * 6.0f;
			len = 80 + (gint)(ow_unit(ow_hash(gx, 6, gz, h)) * 70.0f);
			for (t = 0; t < len; t++)
			{
				gfloat prof = sinf((gfloat)G_PI * (gfloat)t / (gfloat)len);
				gfloat w = 1.2f + 3.3f * prof;
				gfloat down = 6.0f + 22.0f * prof;
				gint x;
				gint z;
				gint y;

				px += cosf(yaw);
				pz += sinf(yaw);
				yaw += 0.05f * sinf((gfloat)t * 0.07f + phase);
				if (px + w < (gfloat)c->x0 || px - w > (gfloat)(c->x0 + CRAFT_CHUNK_SIZE) ||
				    pz + w < (gfloat)c->z0 || pz - w > (gfloat)(c->z0 + CRAFT_CHUNK_SIZE))
					continue;
				for (x = (gint)floorf(px - w); x <= (gint)ceilf(px + w); x++)
					for (z = (gint)floorf(pz - w); z <= (gint)ceilf(pz + w); z++)
					{
						gint surface;
						gfloat d2 = ((gfloat)x - px) * ((gfloat)x - px) + ((gfloat)z - pz) * ((gfloat)z - pz);

						if (x < c->x0 || x >= c->x0 + CRAFT_CHUNK_SIZE || z < c->z0 || z >= c->z0 + CRAFT_CHUNK_SIZE)
							continue;
						surface = c->area->height[(x - c->x0 + OW_MARGIN) * OW_AREA + (z - c->z0 + OW_MARGIN)];
						if (surface < self->sea + 1)
							continue;
						for (y = MAX(c->y0, (gint)(py - down)); y < MIN(c->y0 + CRAFT_CHUNK_SIZE, surface + 1); y++)
						{
							/* narrower near the top and bottom */
							gfloat k = ((gfloat)y - py) / (((gfloat)y < py) ? down : (gfloat)(surface - py + 1));
							gfloat ww = w * (1.0f - 0.35f * k * k);

							if (d2 <= ww * ww)
								carve(c, x, y, z, LRG_VOXEL_AIR);
						}
					}
			}
		}
}

/* ========================================================================
 * ores and cave decoration
 * ======================================================================== */

static void
place_ores(
	OwChunk *c
){
	CraftOverworld *self = c->ow;
	gint cx = ow_floor_div(c->x0, CRAFT_CHUNK_SIZE);
	gint cy = ow_floor_div(c->y0, CRAFT_CHUNK_SIZE);
	gint cz = ow_floor_div(c->z0, CRAFT_CHUNK_SIZE);
	guint o;

	for (o = 0; o < self->n_ores; o++)
	{
		const OwOre *ore = &self->ores[o];
		gint low = MAX(ore->min_y, c->y0);
		gint high = MIN(ore->max_y, c->y0 + CRAFT_CHUNK_SIZE - 1);
		gboolean soft = ore->block == self->b_gravel || ore->block == self->b_dirt || ore->block == self->b_clay;
		guint32 h;
		guint veins;
		guint v;

		if (high < low)
			continue;
		h = ow_hash(cx * 7 + (gint)o, cy, cz * 13 - (gint)o, self->seed ^ 0x0e5u);
		/* the share of the range in this chunk, rounded by chance */
		{
			gfloat share = (gfloat)ore->veins * (gfloat)(high - low + 1) / (gfloat)CRAFT_CHUNK_SIZE;

			veins = (guint)share + ((ow_unit(h) < share - floorf(share)) ? 1u : 0u);
		}
		for (v = 0; v < veins; v++)
		{
			guint32 vh = ow_hash(cx, cy * 31 + (gint)v, cz, h);
			gint x = c->x0 + (gint)(vh % CRAFT_CHUNK_SIZE);
			gint y = low + (gint)((vh >> 5) % (guint)(high - low + 1));
			gint z = c->z0 + (gint)((vh >> 10) % CRAFT_CHUNK_SIZE);
			guint s;

			if (ore->n_biomes > 0)
			{
				guint8 b = c->area->biome[(x - c->x0 + OW_MARGIN) * OW_AREA + (z - c->z0 + OW_MARGIN)];
				guint k;

				for (k = 0; k < ore->n_biomes; k++)
					if (ore->biomes[k] == b)
						break;
				if (k == ore->n_biomes)
					continue;
			}
			/* a short random walk, kept inside the chunk */
			for (s = 0; s < ore->size; s++)
			{
				guint32 sh = ow_hash(x, y, z, vh + s);
				guint16 id;

				if (ow_in_chunk(c, x, y, z))
				{
					id = c->ids[idx(c, x, y, z)];
					if (is_rock(self, id) || (soft && is_soft(self, id)))
						c->ids[idx(c, x, y, z)] = ore->block;
				}
				switch (sh % 6)
				{
				case 0: x++; break;
				case 1: x--; break;
				case 2: y++; break;
				case 3: y--; break;
				case 4: z++; break;
				default: z--; break;
				}
				x = CLAMP(x, c->x0, c->x0 + CRAFT_CHUNK_SIZE - 1);
				y = CLAMP(y, c->y0, c->y0 + CRAFT_CHUNK_SIZE - 1);
				z = CLAMP(z, c->z0, c->z0 + CRAFT_CHUNK_SIZE - 1);
			}
		}
	}
}

/* moss and grass on floors, glow crystals in ceilings, dripstone spikes */
static void
decorate_caves(
	OwChunk *c
){
	CraftOverworld *self = c->ow;
	gint lx;
	gint ly;
	gint lz;

	for (lz = 0; lz < CRAFT_CHUNK_SIZE; lz++)
		for (lx = 0; lx < CRAFT_CHUNK_SIZE; lx++)
		{
			gint x = c->x0 + lx;
			gint z = c->z0 + lz;
			gint surface = c->area->height[(lx + OW_MARGIN) * OW_AREA + (lz + OW_MARGIN)];
			gboolean lush = fbm2((gfloat)x * 0.008f, (gfloat)z * 0.008f, 2, self->seed ^ 0x105eu) > 0.32f;

			for (ly = 1; ly < CRAFT_CHUNK_SIZE - 1; ly++)
			{
				gint y = c->y0 + ly;
				guint i = lrg_voxel_chunk_index((guint)lx, (guint)ly, (guint)lz);
				guint below = lrg_voxel_chunk_index((guint)lx, (guint)(ly - 1), (guint)lz);
				guint above = lrg_voxel_chunk_index((guint)lx, (guint)(ly + 1), (guint)lz);
				guint32 h;

				if (c->ids[i] != LRG_VOXEL_AIR || y > surface - 6)
					continue;
				h = ow_hash(x, y, z, self->seed ^ 0xdec0u);
				/* floor */
				if (is_rock(self, c->ids[below]))
				{
					if (lush && y > -90 && y < 40 && self->b_moss != LRG_VOXEL_AIR)
					{
						c->ids[below] = self->b_moss;
						if (ow_unit(h) < 0.12f && self->b_tall_grass != LRG_VOXEL_AIR)
							c->ids[i] = self->b_tall_grass;
					}
					else if (y < -30 && ow_unit(h) < 0.02f && self->b_dripstone != LRG_VOXEL_AIR)
					{
						gint n = 1 + (gint)(h % 3);
						gint k;

						for (k = 0; k < n && ly + k < CRAFT_CHUNK_SIZE; k++)
						{
							guint up = lrg_voxel_chunk_index((guint)lx, (guint)(ly + k), (guint)lz);

							if (c->ids[up] != LRG_VOXEL_AIR)
								break;
							c->ids[up] = self->b_dripstone;
						}
					}
				}
				/* ceiling */
				if (is_rock(self, c->ids[above]) && y < 24 && self->b_glow_crystal != LRG_VOXEL_AIR &&
				    ow_unit(ow_hash(x, y + 1, z, self->seed ^ 0x611eu)) < (lush ? 0.012f : 0.004f))
					c->ids[above] = self->b_glow_crystal;
			}
		}
}

/* ========================================================================
 * trees
 * ======================================================================== */

static void
blob(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z,
	gint     rx,
	gint     ry,
	gint     rz,
	guint16  id,
	guint32  seed
){
	gint i;
	gint j;
	gint k;

	for (i = -rx; i <= rx; i++)
		for (j = -ry; j <= ry; j++)
			for (k = -rz; k <= rz; k++)
			{
				gfloat d = (gfloat)(i * i) / (gfloat)(rx * rx + 1) + (gfloat)(j * j) / (gfloat)(ry * ry + 1) +
				           (gfloat)(k * k) / (gfloat)(rz * rz + 1);

				/* ragged edges: some outer blocks stay out */
				if (d > 1.0f || (d > 0.6f && ow_unit(ow_hash(x + i, y + j, z + k, seed)) < 0.25f))
					continue;
				ow_put_if_air(c, x + i, y + j, z + k, id);
			}
}

static void
trunk(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z,
	gint     n,
	guint16  log
){
	gint k;

	for (k = 0; k < n; k++)
	{
		guint16 at = ow_get(c, x, y + k, z);

		if (at == LRG_VOXEL_AIR || at == c->ow->b_oak_leaves || at == c->ow->b_spruce_leaves ||
		    at == c->ow->b_birch_leaves || at == c->ow->b_jungle_leaves || at == c->ow->b_acacia_leaves ||
		    at == c->ow->b_tall_grass)
			ow_set(c, x, y + k, z, log);
	}
}

static void
grow_tree(
	OwChunk *c,
	guint8   kind,
	gint     x,
	gint     y,
	gint     z,
	guint32  h
){
	CraftOverworld *self = c->ow;
	gint n;
	gint k;

	switch (kind)
	{
	case OW_TREE_OAK:
		n = 4 + (gint)(h % 3);
		blob(c, x, y + n - 1, z, 2, 2, 2, self->b_oak_leaves, h);
		trunk(c, x, y, z, n, self->b_oak_log);
		break;
	case OW_TREE_BIRCH:
		n = 5 + (gint)(h % 3);
		blob(c, x, y + n - 1, z, 2, 3, 2, self->b_birch_leaves, h);
		trunk(c, x, y, z, n, self->b_birch_log);
		break;
	case OW_TREE_SPRUCE:
		n = 6 + (gint)(h % 5);
		for (k = 2; k <= n + 1; k++)
		{
			gint r = (n + 1 - k) / 2 + ((k % 2 == 0) ? 1 : 0);
			gint i;
			gint j;

			r = MIN(r, 3);
			for (i = -r; i <= r; i++)
				for (j = -r; j <= r; j++)
					if (abs(i) + abs(j) <= r + 1)
						ow_put_if_air(c, x + i, y + k, z + j, self->b_spruce_leaves);
		}
		ow_put_if_air(c, x, y + n + 2, z, self->b_spruce_leaves);
		trunk(c, x, y, z, n + 1, self->b_spruce_log);
		break;
	case OW_TREE_ACACIA:
	{
		gint dx = (gint)(h % 3) - 1;
		gint dz = (gint)((h >> 4) % 3) - 1;
		gint tx = x;
		gint tz = z;

		n = 5 + (gint)((h >> 8) % 2);
		for (k = 0; k < n; k++)
		{
			if (k >= 3)
			{
				tx = x + dx * (k - 2);
				tz = z + dz * (k - 2);
			}
			trunk(c, tx, y + k, tz, 1, self->b_acacia_log);
		}
		/* a flat crown */
		{
			gint i;
			gint j;

			for (i = -3; i <= 3; i++)
				for (j = -3; j <= 3; j++)
					if (abs(i) + abs(j) <= 4)
						ow_put_if_air(c, tx + i, y + n, tz + j, self->b_acacia_leaves);
			for (i = -1; i <= 1; i++)
				for (j = -1; j <= 1; j++)
					ow_put_if_air(c, tx + i, y + n + 1, tz + j, self->b_acacia_leaves);
		}
		break;
	}
	case OW_TREE_JUNGLE:
		n = 8 + (gint)(h % 7);
		blob(c, x, y + n, z, 3, 2, 3, self->b_jungle_leaves, h);
		blob(c, x, y + n - 4, z, 2, 1, 2, self->b_jungle_leaves, h ^ 0x55u);
		trunk(c, x, y, z, n, self->b_jungle_log);
		break;
	case OW_TREE_PALM:
	{
		gint dx = ((h & 1) != 0) ? 1 : -1;
		gint i;

		n = 5 + (gint)(h % 3);
		for (k = 0; k < n; k++)
			trunk(c, x + ((k > n / 2) ? dx : 0), y + k, z, 1, self->b_jungle_log);
		for (i = -3; i <= 3; i++)
		{
			ow_put_if_air(c, x + dx + i, y + n - ((abs(i) == 3) ? 1 : 0), z, self->b_jungle_leaves);
			ow_put_if_air(c, x + dx, y + n - ((abs(i) == 3) ? 1 : 0), z + i, self->b_jungle_leaves);
		}
		ow_put_if_air(c, x + dx, y + n + 1, z, self->b_jungle_leaves);
		break;
	}
	case OW_TREE_GIANT_MUSHROOM:
	{
		gboolean red = (h & 1) != 0;
		guint16 cap = red ? self->b_red_cap : self->b_brown_cap;
		gint i;
		gint j;

		if (cap == LRG_VOXEL_AIR || self->b_stem == LRG_VOXEL_AIR)
			break;
		n = 5 + (gint)(h % 3);
		if (red)
		{
			/* a dome */
			for (i = -2; i <= 2; i++)
				for (j = -2; j <= 2; j++)
					for (k = 0; k < 3; k++)
						if (abs(i) + abs(j) <= 3 - k && (k == 2 || abs(i) == 2 || abs(j) == 2 || abs(i) + abs(j) == 3 - k))
							ow_put_if_air(c, x + i, y + n - 1 + k, z + j, cap);
		}
		else
		{
			/* a flat cap */
			for (i = -3; i <= 3; i++)
				for (j = -3; j <= 3; j++)
					if (abs(i) + abs(j) <= 5)
						ow_put_if_air(c, x + i, y + n, z + j, cap);
		}
		trunk(c, x, y, z, n, self->b_stem);
		break;
	}
	case OW_TREE_CACTUS:
		n = 1 + (gint)(h % 3);
		trunk(c, x, y, z, n, self->b_cactus);
		break;
	default:
		break;
	}
}

/* grass of another climate (0.46): trees and plants grow on it as on grass */
static gboolean
ow_is_grass_type(
	CraftOverworld *self,
	guint16         id
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(self->b_grass_types); i++)
		if (id != LRG_VOXEL_AIR && id == self->b_grass_types[i])
			return TRUE;
	return FALSE;
}

/* the block a tree of this kind needs under it */
static gboolean
tree_ground_ok(
	CraftOverworld *self,
	guint8          kind,
	const OwBiome  *b
){
	if (kind == OW_TREE_CACTUS)
		return b->surface == self->b_sand || b->surface == self->b_red_sand;
	return b->surface == self->b_grass || b->surface == self->b_podzol || b->surface == self->b_snow ||
	       b->surface == self->b_moss || b->surface == self->b_dirt || ow_is_grass_type(self, b->surface);
}

static void
place_trees(
	OwChunk *c
){
	CraftOverworld *self = c->ow;
	gint gx0 = ow_floor_div(c->area->x0, CELL);
	gint gz0 = ow_floor_div(c->area->z0, CELL);
	gint gx;
	gint gz;

	for (gx = gx0; gx < gx0 + OW_AREA / CELL; gx++)
		for (gz = gz0; gz < gz0 + OW_AREA / CELL; gz++)
		{
			guint32 h = ow_hash(gx, 0x7ee, gz, self->seed ^ 0x7ee5u);
			gint x = gx * CELL + (gint)(h % CELL);
			gint z = gz * CELL + (gint)((h >> 4) % CELL);
			gint ai = (x - c->area->x0) * OW_AREA + (z - c->area->z0);
			gint ground;
			const OwBiome *b;
			gfloat roll;
			gfloat acc = 0.0f;
			guint t;

			if (x < c->area->x0 || x >= c->area->x0 + OW_AREA || z < c->area->z0 || z >= c->area->z0 + OW_AREA)
				continue;
			ground = c->area->height[ai];
			/* the tree spans ground+1 .. ground+20 at most */
			if (ground + 22 < c->y0 || ground + 1 >= c->y0 + CRAFT_CHUNK_SIZE)
				continue;
			b = &self->biomes[c->area->biome[ai]];
			if (b->n_trees == 0 || ground < self->sea || ground > TREELINE + 25)
				continue;
			roll = ow_unit(ow_hash(gx, 0x7ef, gz, h));
			for (t = 0; t < b->n_trees; t++)
			{
				acc += b->trees[t].density;
				if (roll < acc)
					break;
			}
			if (t == b->n_trees || !tree_ground_ok(self, b->trees[t].kind, b))
				continue;
			if (ground > TREELINE && b->trees[t].kind != OW_TREE_SPRUCE)
				continue;
			/* no trees floating over cave mouths */
			if (ow_column_is_cave(self, x, ground, z, ground))
				continue;
			/* none in streets, lots, highways or railways (0.56) */
			if (self->city != NULL && craft_overworld_city_claims(self, x, z, 4))
				continue;
			grow_tree(c, b->trees[t].kind, x, ground + 1, z, ow_hash(x, ground, z, self->seed ^ 0x7e3u));
		}
}

/* ========================================================================
 * plants and surface features
 * ======================================================================== */

static gboolean
near_water(
	OwChunk *c,
	gint     ai
){
	return c->area->height[ai - 1] < c->ow->sea || c->area->height[ai + 1] < c->ow->sea ||
	       c->area->height[ai - OW_AREA] < c->ow->sea || c->area->height[ai + OW_AREA] < c->ow->sea;
}

static void
place_plants(
	OwChunk *c
){
	CraftOverworld *self = c->ow;
	gint lx;
	gint lz;

	for (lz = 0; lz < CRAFT_CHUNK_SIZE; lz++)
		for (lx = 0; lx < CRAFT_CHUNK_SIZE; lx++)
		{
			gint x = c->x0 + lx;
			gint z = c->z0 + lz;
			gint ai = (lx + OW_MARGIN) * OW_AREA + (lz + OW_MARGIN);
			gint ground = c->area->height[ai];
			const OwBiome *b = &self->biomes[c->area->biome[ai]];
			gfloat roll;
			gfloat acc = 0.0f;
			guint p;
			guint16 under;

			if (!ow_in_chunk(c, x, ground + 1, z) || ground < self->sea || b->n_plants == 0 ||
			    ground >= c->area->snow[ai])
				continue;
			/* none in streets, lots or roads (0.56): yards keep their grass bare */
			if (self->city != NULL && craft_overworld_city_claims(self, x, z, 0))
				continue;
			under = ow_in_chunk(c, x, ground, z) ? ow_get(c, x, ground, z) : b->surface;
			if (under != b->surface || under == LRG_VOXEL_AIR || ow_get(c, x, ground + 1, z) != LRG_VOXEL_AIR)
				continue;
			roll = ow_unit(ow_hash(x, ground, z, self->seed ^ 0x91a7u));
			for (p = 0; p < b->n_plants; p++)
			{
				acc += b->plants[p].density;
				if (roll < acc)
					break;
			}
			if (p == b->n_plants)
				continue;
			if (!ow_in_chunk(c, x, ground, z) && ow_column_is_cave(self, x, ground, z, ground))
				continue;
			if (b->plants[p].block == self->b_sugar_cane)
			{
				gint n = 1 + (gint)(ow_hash(x, 1, z, self->seed) % 3);
				gint k;

				if (ground > self->sea + 1 || !near_water(c, ai))
					continue;
				for (k = 1; k <= n; k++)
					ow_put_if_air(c, x, ground + k, z, self->b_sugar_cane);
				continue;
			}
			ow_set(c, x, ground + 1, z, b->plants[p].block);
		}
}

/* a basin filled with @fluid, rimmed with @rim; only on flat enough ground */
static void
basin(
	OwChunk *c,
	gint     x,
	gint     z,
	gint     r,
	guint16  fluid,
	guint16  rim,
	guint16  bed,
	guint32  h
){
	gint ground = ow_height_at(c, x, z);
	gint i;
	gint j;

	/* refuse slopes: the rim must not fall below the water line */
	for (i = -r - 1; i <= r + 1; i++)
		for (j = -r - 1; j <= r + 1; j++)
			if (i * i + j * j <= (r + 1) * (r + 1) && ow_height_at(c, x + i, z + j) < ground)
				return;
	for (i = -r - 1; i <= r + 1; i++)
		for (j = -r - 1; j <= r + 1; j++)
		{
			gint d2 = i * i + j * j;
			gint top = ow_height_at(c, x + i, z + j);
			gint depth;
			gint y;

			if (d2 > (r + 1) * (r + 1))
				continue;
			if (d2 > r * r)
			{
				if (rim != LRG_VOXEL_AIR && ow_unit(ow_hash(x + i, ground, z + j, h)) < 0.7f)
					ow_set(c, x + i, ground, z + j, rim);
				continue;
			}
			depth = 1 + (r * r - d2) * 3 / (r * r + 1);
			for (y = ground - depth; y <= top; y++)
				ow_set(c, x + i, y, z + j, (y <= ground) ? fluid : (guint16)LRG_VOXEL_AIR);
			if (bed != LRG_VOXEL_AIR)
				ow_set(c, x + i, ground - depth - 1, z + j, bed);
		}
}

static void
place_features(
	OwChunk *c
){
	CraftOverworld *self = c->ow;
	gint i;
	gint j;

	for (i = 0; i < OW_AREA; i++)
		for (j = 0; j < OW_AREA; j++)
		{
			gint ai = i * OW_AREA + j;
			gint x = c->area->x0 + i;
			gint z = c->area->z0 + j;
			gint ground = c->area->height[ai];
			const OwBiome *b = &self->biomes[c->area->biome[ai]];
			guint32 h;
			gfloat roll;
			gfloat acc = 0.0f;
			guint f;

			if (b->n_features == 0 || ground < self->sea || ground + 26 < c->y0 || ground - 8 >= c->y0 + CRAFT_CHUNK_SIZE)
				continue;
			if (self->city != NULL && craft_overworld_city_claims(self, x, z, 8))
				continue;
			h = ow_hash(x, 0xfea, z, self->seed ^ 0xfea7u);
			roll = ow_unit(h);
			for (f = 0; f < b->n_features; f++)
			{
				acc += b->features[f].density;
				if (roll < acc)
					break;
			}
			if (f == b->n_features)
				continue;
			switch (b->features[f].kind)
			{
			case OW_FEATURE_BOULDER:
				blob(c, x, ground + 1, z, 1 + (gint)(h % 2), 1 + (gint)((h >> 3) % 2), 1 + (gint)((h >> 6) % 2),
				     ((h >> 9) & 1) ? self->b_mossy_cobblestone : self->b_cobblestone, h);
				break;
			case OW_FEATURE_LAKE:
				if (i > 2 && i < OW_AREA - 3 && j > 2 && j < OW_AREA - 3)
					basin(c, x, z, 3 + (gint)(h % 3), self->b_water, LRG_VOXEL_AIR, self->b_clay, h);
				break;
			case OW_FEATURE_POND:
				basin(c, x, z, 2 + (gint)(h % 2), self->b_water, self->b_sand, self->b_sand, h);
				break;
			case OW_FEATURE_LAVA_POOL:
				basin(c, x, z, 2 + (gint)(h % 2), self->b_lava, self->b_magma, self->b_basalt, h);
				break;
			case OW_FEATURE_ICE_SPIKE:
			{
				gint n = 6 + (gint)(h % 18);
				gint k;

				for (k = 0; k < n; k++)
				{
					gint r = (k < n / 3) ? 1 : 0;
					gint a;
					gint d;

					for (a = -r; a <= r; a++)
						for (d = -r; d <= r; d++)
							if (abs(a) + abs(d) <= r)
								ow_set(c, x + a, ground + 1 + k, z + d, self->b_packed_ice);
				}
				break;
			}
			case OW_FEATURE_MAGMA:
				if (self->b_magma != LRG_VOXEL_AIR && ow_get(c, x, ground, z) == b->surface)
					ow_set(c, x, ground, z, self->b_magma);
				break;
			default:
				break;
			}
		}
}

/* ========================================================================
 * public (to CraftWorldGenerator)
 * ======================================================================== */

CraftOverworld *
craft_overworld_new(
	LrgVoxelBlockRegistry  *registry,
	const gchar            *path,
	guint32                 seed,
	gint                    min_y,
	gint                    max_y,
	GError                **error
){
	CraftOverworld *self = g_new0(CraftOverworld, 1);

	self->seed = seed;
	self->min_y = min_y;
	self->max_y = max_y;
	g_mutex_init(&self->lock);
	self->areas = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
	                                    (GDestroyNotify)craft_overworld_area_unref);
	self->area_order = g_queue_new();
	lookup_blocks(self, registry);
	if (self->b_stone == LRG_VOXEL_AIR || self->b_water == LRG_VOXEL_AIR)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "the overworld needs `stone` and `water` blocks");
		craft_overworld_free(self);
		return NULL;
	}
	if (!load_recipe(self, registry, path, error))
	{
		craft_overworld_free(self);
		return NULL;
	}
	return self;
}

void
craft_overworld_free(
	CraftOverworld *self
){
	guint i;

	if (self == NULL)
		return;
	for (i = 0; i < self->n_biomes; i++)
		g_free(self->biomes[i].name);
	for (i = 0; i < self->n_structures; i++)
		g_free(self->structures[i].name);
	craft_overworld_city_free(self->city);
	g_clear_pointer(&self->areas, g_hash_table_unref);
	if (self->area_order != NULL)
		g_queue_free_full(self->area_order, g_free);
	g_mutex_clear(&self->lock);
	g_free(self);
}

/*
 * craft_overworld_set_seed:
 *
 * Call before generating anything: a chunk generated while the seed
 * changes may mix both seeds (CraftWorldGenerator sets the seed once,
 * when it is made).
 */
void
craft_overworld_set_seed(
	CraftOverworld *self,
	guint32         seed
){
	g_mutex_lock(&self->lock);
	self->seed = seed;
	g_hash_table_remove_all(self->areas);
	g_queue_clear_full(self->area_order, g_free);
	g_mutex_unlock(&self->lock);
	if (self->city != NULL)
		craft_overworld_city_reset(self->city);
}

void
craft_overworld_generate(
	CraftOverworld *self,
	gint            cx,
	gint            cy,
	gint            cz,
	LrgVoxelChunk  *chunk
){
	OwChunk c;
	gint top = G_MININT;
	gint i;

	memset(&c, 0, sizeof c);
	c.ow = self;
	c.x0 = cx * CRAFT_CHUNK_SIZE;
	c.y0 = cy * CRAFT_CHUNK_SIZE;
	c.z0 = cz * CRAFT_CHUNK_SIZE;
	c.area = craft_overworld_area_ref(self, cx, cz);
	for (i = 0; i < OW_AREA * OW_AREA; i++)
		top = MAX(top, c.area->height[i]);
	/* far above everything (trees, spikes, structures reach 40 up; a
	 * city's towers 64): air */
	if (c.y0 > MAX(top, self->sea) + ((self->city != NULL) ? 80 : 48))
	{
		craft_overworld_area_unref(c.area);
		return;
	}
	c.ids = g_new0(guint16, CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE);

	fill_columns(&c);
	if (c.y0 <= top)
	{
		gint16 roof[CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE];

		if (self->city != NULL)
		{
			craft_overworld_city_roofs(self, c.x0, c.z0, roof);
			c.roof = roof;
		}
		carve_noise_caves(&c);
		carve_caverns(&c);
		carve_ravines(&c);
		c.roof = NULL;
		place_ores(&c);
		decorate_caves(&c);
	}
	place_plants(&c);
	place_trees(&c);
	place_features(&c);
	craft_overworld_place_structures(&c);
	if (self->city != NULL)
		craft_overworld_city_build(&c);

	lrg_voxel_chunk_set_ids(chunk, c.ids);
	if (c.states != NULL)
		lrg_voxel_chunk_set_states(chunk, c.states);
	g_free(c.ids);
	g_free(c.states);
	craft_overworld_area_unref(c.area);
}

gint
craft_overworld_surface_height(
	CraftOverworld *self,
	gint            x,
	gint            z
){
	gint h;

	column_at(self, x, z, &h, NULL, NULL);
	return h;
}

const gchar *
craft_overworld_biome_at(
	CraftOverworld *self,
	gint            x,
	gint            z
){
	guint8 b;

	column_at(self, x, z, NULL, &b, NULL);
	return self->biomes[b].name;
}

gboolean
craft_overworld_is_land(
	CraftOverworld *self,
	gint            x,
	gint            z
){
	gint h;
	guint8 b;

	column_at(self, x, z, &h, &b, NULL);
	return h >= self->sea && self->biomes[b].size != OW_SIZE_ROLE;
}

/*
 * craft_overworld_pool_in:
 *
 * An open lava pool with its middle in the @size blocks square from (@x, @z):
 * what place_features() and basin() dig, asked without digging it.  The dice
 * are thrown first, as they cost next to nothing: one column in five hundred
 * is looked at closer.
 *
 * Returns: whether there is one; @out_x and @out_z are its middle
 */
gboolean
craft_overworld_pool_in(
	CraftOverworld *self,
	gint            x,
	gint            z,
	gint            size,
	gint           *out_x,
	gint           *out_z
){
	gfloat most = 0.0f;
	guint f;
	gint i;
	gint j;

	if (self->b_lava == LRG_VOXEL_AIR)
		return FALSE;
	/* (no landscape has one for a throw above this) */
	for (i = 0; i < (gint)self->n_biomes; i++)
	{
		gfloat acc = 0.0f;

		for (f = 0; f < self->biomes[i].n_features; f++)
		{
			acc += self->biomes[i].features[f].density;
			if (self->biomes[i].features[f].kind == OW_FEATURE_LAVA_POOL)
				most = MAX(most, acc);
		}
	}
	for (i = 0; i < size; i++)
		for (j = 0; j < size; j++)
		{
			gint px = x + i;
			gint pz = z + j;
			guint32 h = ow_hash(px, 0xfea, pz, self->seed ^ 0xfea7u);
			gfloat roll = ow_unit(h);
			gfloat acc = 0.0f;
			const OwBiome *b;
			gint r = 2 + (gint)(h % 2);
			gint ground;
			gint a;
			gint d;
			guint8 biome;
			gboolean flat = TRUE;

			if (roll >= most)
				continue;
			column_at(self, px, pz, &ground, &biome, NULL);
			b = &self->biomes[biome];
			for (f = 0; f < b->n_features; f++)
			{
				acc += b->features[f].density;
				if (roll < acc)
					break;
			}
			if (f == b->n_features || b->features[f].kind != OW_FEATURE_LAVA_POOL || ground < self->sea ||
			    (self->city != NULL && craft_overworld_city_claims(self, px, pz, 8)))
				continue;
			for (a = -r - 1; a <= r + 1 && flat; a++)
				for (d = -r - 1; d <= r + 1 && flat; d++)
				{
					gint g;

					if (a * a + d * d > (r + 1) * (r + 1))
						continue;
					column_at(self, px + a, pz + d, &g, NULL, NULL);
					flat = g >= ground;
				}
			if (!flat)
				continue;
			*out_x = px;
			*out_z = pz;
			return TRUE;
		}
	return FALSE;
}

/* searches outwards in rings of 32 blocks for a biome */
gboolean
craft_overworld_locate_biome(
	CraftOverworld *self,
	const gchar    *name,
	gint            x,
	gint            z,
	gint            radius,
	gint           *out_x,
	gint           *out_z
){
	gint want = craft_overworld_biome_index(self, name);
	gint r;

	if (want < 0)
		return FALSE;
	for (r = 0; r <= radius; r += 32)
	{
		gint steps = MAX(1, r / 16);
		gint k;

		for (k = 0; k < 4 * steps; k++)
		{
			gdouble a = (gdouble)k / (4 * steps) * 2.0 * G_PI;
			gint px = x + (gint)lrint(cos(a) * r);
			gint pz = z + (gint)lrint(sin(a) * r);
			guint8 b;

			column_at(self, px, pz, NULL, &b, NULL);
			if ((gint)b == want)
			{
				*out_x = px;
				*out_z = pz;
				return TRUE;
			}
		}
	}
	return FALSE;
}
