/* craft-overworld-city.c - the city world generator: settlements, roads, railways and buildings
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The `city` kind (0.56) is overworld2's land with people's works on it;
 * `city2` (0.67) is overworld3's, with settlements planned by
 * craft-overworld-town.c where this file says "a square of streets".
 * This file is the third part of the overworld generator (it shares
 * craft-overworld-private.h) and is only active when a CraftOverworld
 * has a city recipe (data/worldgen/city.yaml).  docs/world/city.org has
 * the long version; in short:
 *
 *   cells       the world is cut into square cells `cell` blocks across,
 *               cell (0, 0) centred on the origin.  A cell is a metro, a
 *               town, a village, a rural crossroads or wilderness, by a
 *               hash of the cell and the seed (the origin's is a town).
 *   ground      a settlement's square of streets is level at the height
 *               of its centre (its `base`), blended back into the natural
 *               ground over 40 blocks; highways are graded from one
 *               settlement's base to the next and blended over 24.
 *   streets     inside a settlement, streets every `pitch` blocks both
 *               ways: asphalt seven wide with a sidewalk each side.
 *   lots        each square between streets holds two rows of lots (one
 *               facing each east-west street), cut by zone; each lot gets
 *               a blueprint by weight among those whose zones and size fit.
 *   buildings   a shell (floors, walls, windows, a door, a roof) and the
 *               layout's fixtures, the ones that hold things carrying a
 *               loot table in their low state byte.
 *   railways    on some rows, halfway between cell centres, a ballast bed
 *               at one height: a tunnel through hills, a trestle over
 *               valleys.  craft_world_generator_rail_row() gives them to
 *               the server, which lays real track along them.
 *
 * Everything is a pure function of the recipe, the seed and the position
 * (choices are hashes): a chunk draws its part of every road, building
 * and car that reaches into it, so the result does not depend on the
 * order chunks are made in.  The only state is a cache of cells (their
 * class and base height) under a mutex.
 */

#include "craft-overworld-city-private.h"

#include <math.h>
#include <string.h>

/* every recipe (and each seed it is given) has a number no other had: see CellLocal */
static gint next_serial = 1;

static const gchar *const class_names[CITY_N_CLASSES] = { "wilderness", "rural", "village", "town", "metro", "compound" };

static const gchar *const zone_names[ZONE_N] = {
	"none", "downtown", "commercial", "suburb", "industrial", "village", "crossroads", "farm", "compound"
};

static const gchar *const layout_names[LAYOUT_N] = {
	"house", "apartment", "store", "gun_shop", "office", "warehouse", "gas_station",
	"police", "hospital", "restaurant", "garage", "barn", "church", "strip_mall", "car_park"
};

/* CityShape, as a recipe's `shapes` names them */
static const gchar *const shape_names[SHAPE_N] = {
	"rectangle", "l_west", "l_east", "l_back", "t", "u", "chamfer", "stepped"
};

/* loot tables by name: their index is the low state byte the server reads
 * (OwLoot, and loot_names in src/server/craft-nature.c: the same order) */
static const gchar *const loot_table_names[] = {
	NULL, "dungeon", "mineshaft", "pyramid", "cabin", "derrick", "lab", "tower",
	"house", "kitchen", "bedroom", "grocery", "convenience", "pharmacy", "gun_shop", "hardware",
	"police", "hospital", "office", "warehouse", "gas_station", "garage", "wreck", "dumpster",
	"military", "restaurant", "farm", "rail_parts",
	/* Mars (0.80, craft-mars-site.h) */
	"mars_base", "mars_lander",
	/* the line (0.97) */
	"car_repair"
};

/* ========================================================================
 * small helpers
 * ======================================================================== */

gint
city_round_div(
	gint a,
	gint b
){
	return ow_floor_div(a + b / 2, b);
}

gfloat
city_smooth(
	gfloat t
){
	t = CLAMP(t, 0.0f, 1.0f);
	return t * t * (3.0f - 2.0f * t);
}

static guint16
look(
	LrgVoxelBlockRegistry *r,
	const gchar           *name
){
	return (name != NULL) ? lrg_voxel_block_registry_lookup(r, name) : LRG_VOXEL_AIR;
}

guint8
city_loot_index(
	const gchar *name
){
	guint i;

	for (i = 1; name != NULL && i < G_N_ELEMENTS(loot_table_names); i++)
		if (strcmp(name, loot_table_names[i]) == 0)
			return (guint8)i;
	return 0;
}

/* whether a block's state names a loot table: whatever the server fills
 * when it is first opened */
gboolean
city_block_has_loot(
	LrgVoxelBlockRegistry *registry,
	guint16                id
){
	const gchar *name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(registry, id) : NULL;

	return name != NULL && (strcmp(name, "loot_chest") == 0 || craft_block_entity_is_storage(name));
}

/* the state of a facing block whose front looks along (dx, dz), with a loot table */
guint16
city_faced(
	OwCity  *city,
	guint16  id,
	gint     dx,
	gint     dz,
	guint8   loot
){
	if (id == LRG_VOXEL_AIR)
		return 0;
	if (!lrg_voxel_block_registry_get_facing(city->registry, id, NULL))
		return loot;
	return lrg_voxel_block_registry_state_with_facing(city->registry, id, loot,
	                                                  lrg_voxel_facing_toward((gdouble)dx, (gdouble)dz));
}

/* ========================================================================
 * the recipe
 * ======================================================================== */

static void
blueprint_clear(
	CityBlueprint *bp
){
	g_clear_pointer(&bp->name, g_free);
	g_clear_pointer(&bp->drawn, craft_building_free);
}

static guint16
member_block(
	OwCity      *city,
	YamlMapping *m,
	const gchar *key,
	const gchar *fallback
){
	const gchar *name = yaml_mapping_has_member(m, key) ? yaml_mapping_get_string_member(m, key) : fallback;
	guint16 id = look(city->registry, name);

	return (id != LRG_VOXEL_AIR) ? id : look(city->registry, fallback);
}

/* [a, b] from a two-element sequence, each clamped */
static void
pair(
	YamlMapping *m,
	const gchar *key,
	gint         lo,
	gint         hi,
	gint        *a,
	gint        *b
){
	YamlSequence *s = yaml_mapping_get_sequence_member(m, key);

	if (s == NULL || yaml_sequence_get_length(s) < 2)
		return;
	*a = CLAMP((gint)yaml_sequence_get_int_element(s, 0), lo, hi);
	*b = CLAMP((gint)yaml_sequence_get_int_element(s, 1), *a, hi);
}

static gboolean
load_blueprint(
	OwCity        *city,
	YamlMapping   *m,
	CityBlueprint *bp,
	GError       **error
){
	const gchar *layout;
	YamlSequence *seq;
	YamlMapping *roof;
	guint i;

	memset(bp, 0, sizeof *bp);
	bp->name = g_strdup(yaml_mapping_has_member(m, "name") ? yaml_mapping_get_string_member(m, "name") : "building");
	layout = yaml_mapping_has_member(m, "layout") ? yaml_mapping_get_string_member(m, "layout") : "house";
	bp->layout = LAYOUT_N;
	for (i = 0; i < LAYOUT_N; i++)
		if (g_strcmp0(layout, layout_names[i]) == 0)
			bp->layout = (CityLayout)i;
	if (bp->layout == LAYOUT_N)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "city.yaml: building %s: no layout called %s", bp->name, layout);
		return FALSE;
	}
	seq = yaml_mapping_get_sequence_member(m, "zones");
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq); i++)
	{
		const gchar *z = yaml_sequence_get_string_element(seq, i);
		guint k;

		for (k = 1; k < ZONE_N; k++)
			if (g_strcmp0(z, zone_names[k]) == 0)
				bp->zones |= 1u << k;
	}
	bp->weight = yaml_mapping_has_member(m, "weight") ? (gfloat)yaml_mapping_get_double_member(m, "weight") : 1.0f;
	if (!isfinite(bp->weight) || bp->weight < 0.0f)
		bp->weight = 0.0f;
	bp->min_w = 7; bp->max_w = 9; bp->min_d = 7; bp->max_d = 9;
	seq = yaml_mapping_get_sequence_member(m, "size");
	if (seq != NULL && yaml_sequence_get_length(seq) >= 4)
	{
		bp->min_w = CLAMP((gint)yaml_sequence_get_int_element(seq, 0), 5, 64);
		bp->max_w = CLAMP((gint)yaml_sequence_get_int_element(seq, 1), bp->min_w, 64);
		bp->min_d = CLAMP((gint)yaml_sequence_get_int_element(seq, 2), 5, 64);
		bp->max_d = CLAMP((gint)yaml_sequence_get_int_element(seq, 3), bp->min_d, 64);
	}
	bp->min_floors = 1;
	bp->max_floors = 1;
	pair(m, "floors", 1, 20, &bp->min_floors, &bp->max_floors);
	bp->floor_h = yaml_mapping_has_member(m, "floor_height") ? CLAMP((gint)yaml_mapping_get_int_member(m, "floor_height"), 3, 12) : 4;
	seq = yaml_mapping_get_sequence_member(m, "walls");
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && bp->n_walls < G_N_ELEMENTS(bp->walls); i++)
	{
		guint16 id = look(city->registry, yaml_sequence_get_string_element(seq, i));

		if (id != LRG_VOXEL_AIR)
			bp->walls[bp->n_walls++] = id;
	}
	if (bp->n_walls == 0)
		bp->walls[bp->n_walls++] = look(city->registry, "bricks");
	bp->floor = member_block(city, m, "floor", "oak_planks");
	bp->inner = member_block(city, m, "inner", "oak_planks");
	bp->ceiling = member_block(city, m, "ceiling", "oak_planks");
	bp->window = member_block(city, m, "windows", "glass");
	bp->storefront = yaml_mapping_has_member(m, "windows") &&
	                 g_strcmp0(yaml_mapping_get_string_member(m, "windows"), "storefront_window") == 0;
	roof = yaml_mapping_get_mapping_member(m, "roof");
	bp->roof = (roof != NULL) ? member_block(city, roof, "block", "concrete") : look(city->registry, "concrete");
	bp->gable = roof != NULL && yaml_mapping_has_member(roof, "style") &&
	            g_strcmp0(yaml_mapping_get_string_member(roof, "style"), "gable") == 0;
	/* city2 (0.67): the footprints it may take, a hip roof, a trim course */
	bp->hip = roof != NULL && yaml_mapping_has_member(roof, "style") &&
	          g_strcmp0(yaml_mapping_get_string_member(roof, "style"), "hip") == 0;
	bp->trim = yaml_mapping_has_member(m, "trim") ? look(city->registry, yaml_mapping_get_string_member(m, "trim")) : LRG_VOXEL_AIR;
	seq = yaml_mapping_get_sequence_member(m, "shapes");
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq); i++)
	{
		const gchar *name = yaml_sequence_get_string_element(seq, i);
		guint k;

		for (k = 0; k < SHAPE_N; k++)
			if (g_strcmp0(name, shape_names[k]) == 0)
				break;
		if (k == SHAPE_N)
			g_warning("%s: building %s: no shape called %s", "city.yaml", bp->name, (name != NULL) ? name : "(none)");
		else
			bp->shapes |= 1u << k;
	}
	bp->garage = yaml_mapping_has_member(m, "garage") && yaml_mapping_get_boolean_member(m, "garage");
	bp->sign = yaml_mapping_has_member(m, "sign") ? look(city->registry, yaml_mapping_get_string_member(m, "sign")) : LRG_VOXEL_AIR;
	bp->shelves = yaml_mapping_has_member(m, "shelves") ? look(city->registry, yaml_mapping_get_string_member(m, "shelves")) : LRG_VOXEL_AIR;
	seq = yaml_mapping_get_sequence_member(m, "loot");
	for (i = 0; i < 3; i++)
	{
		const gchar *name = (seq != NULL && i < yaml_sequence_get_length(seq)) ? yaml_sequence_get_string_element(seq, i)
		                    : (seq != NULL && yaml_sequence_get_length(seq) > 0) ? yaml_sequence_get_string_element(seq, 0) : NULL;

		bp->loot[i] = city_loot_index(name);
		if (name != NULL && bp->loot[i] == 0)
			g_warning("city.yaml: building %s: no loot table called %s", bp->name, name);
	}
	if (bp->zones == 0)
		g_warning("city.yaml: building %s stands in no zone", bp->name);
	return TRUE;
}

static void
lookup(
	OwCity *city
){
	LrgVoxelBlockRegistry *r = city->registry;

#define L(field, name) city->field = look(r, name)
	L(asphalt, "road"); L(line_yellow, "road_line_yellow"); L(line_white, "road_line_white");
	L(line_yellow_ns, "road_line_yellow_ns"); L(line_white_ns, "road_line_white_ns"); L(crosswalk_ew, "crosswalk_ew");
	L(crosswalk, "crosswalk"); L(sidewalk, "sidewalk"); L(kerb, "kerb"); L(gravel, "gravel");
	L(parking, "parking_lot"); L(cracked, "cracked_asphalt"); L(concrete, "concrete"); L(grass, "grass");
	L(dirt, "dirt"); L(farmland, "farmland"); L(wheat, "wheat_ripe"); L(hay, "hay_bale"); L(fence, "wood_fence");
	L(door, "door"); L(garage_door, "garage_door"); L(glass, "glass"); L(awning, "awning");
	L(ceiling_light, "ceiling_light"); L(food_shelf, "food_shelf"); L(snack_shelf, "snack_shelf");
	L(fridge, "fridge"); L(freezer, "chest_freezer"); L(checkout, "checkout_counter"); L(cabinet, "kitchen_cabinet");
	L(locker, "locker"); L(gun_rack, "gun_rack"); L(desk, "office_desk"); L(dumpster, "dumpster");
	L(bed, "bed"); L(table, "table"); L(chair, "chair"); L(bench, "bench"); L(bookshelf, "bookshelf");
	L(pallet, "pallet"); L(barrel, "barrel"); L(toolbox, "toolbox"); L(fuel_pump, "fuel_pump");
	L(pole, "pole_post"); L(lamp_post, "lamp_post"); L(street_light, "street_light");
	L(traffic_light, "traffic_light"); L(stop_sign, "stop_sign"); L(hydrant, "fire_hydrant"); L(mailbox, "mailbox");
	L(car_red, "car_body_red"); L(car_rust, "car_body_rust"); L(tyre, "car_tyre"); L(trunk, "car_trunk");
	L(ballast, "ballast"); L(trestle, "trestle"); L(stone_bricks, "stone_bricks"); L(steel_railing, "steel_railing");
	L(planks_stairs, "planks_stairs");
	L(stone_stairs, "stone_stairs");
	L(rail, "rail");
	L(steel_block, "steel_block");
	L(trade_stall, "trade_stall");
	L(oak_log, "oak_log"); L(sandbags, "sandbags"); L(chain_link, "chain_link_fence"); L(floodlight, "floodlight");
#undef L
	if (city->asphalt == LRG_VOXEL_AIR)
		city->asphalt = look(r, "asphalt");
	if (city->line_yellow == LRG_VOXEL_AIR)
		city->line_yellow = city->asphalt;
	if (city->line_yellow_ns == LRG_VOXEL_AIR)
		city->line_yellow_ns = city->line_yellow;
	if (city->line_white_ns == LRG_VOXEL_AIR)
		city->line_white_ns = city->line_white;
	if (city->crosswalk_ew == LRG_VOXEL_AIR)
		city->crosswalk_ew = city->crosswalk;
	if (city->line_white == LRG_VOXEL_AIR)
		city->line_white = city->asphalt;
	if (city->crosswalk == LRG_VOXEL_AIR)
		city->crosswalk = city->asphalt;
	if (city->sidewalk == LRG_VOXEL_AIR)
		city->sidewalk = city->concrete;
	if (city->parking == LRG_VOXEL_AIR)
		city->parking = city->asphalt;
	if (city->ballast == LRG_VOXEL_AIR)
		city->ballast = city->gravel;
}

/*
 * craft_overworld_city_new:
 * @registry: the block registry
 * @path: data/worldgen/city.yaml
 * @error: return location for a #GError
 *
 * Loads a city recipe.
 *
 * Returns: (transfer full) (nullable): the recipe, or %NULL with @error
 */
OwCity *
craft_overworld_city_new(
	LrgVoxelBlockRegistry  *registry,
	const gchar            *path,
	GError                **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	OwCity *city;
	YamlNode *root;
	YamlMapping *top;
	YamlMapping *classes;
	YamlMapping *m;
	YamlSequence *seq;
	guint i;

	if (!yaml_parser_load_from_file(parser, path, error))
		return NULL;
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: not a mapping", path);
		return NULL;
	}
	top = yaml_node_get_mapping(root);
	city = g_new0(OwCity, 1);
	city->serial = (guint)g_atomic_int_add(&next_serial, 1);
	city->plans = g_ptr_array_new_with_free_func((GDestroyNotify)town_plan_free);
	city->registry = g_object_ref(registry);
	g_mutex_init(&city->lock);
	city->cells = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	lookup(city);

	/* 1. cells and classes */
	city->cell = yaml_mapping_has_member(top, "cell") ? CLAMP((gint)yaml_mapping_get_int_member(top, "cell"), 256, 8192) : 1024;
	city->organic = yaml_mapping_has_member(top, "plan") &&
	                g_strcmp0(yaml_mapping_get_string_member(top, "plan"), "irregular") == 0;
	classes = yaml_mapping_get_mapping_member(top, "classes");
	for (i = CITY_RURAL; i < CITY_N_CLASSES; i++)
	{
		m = (classes != NULL) ? yaml_mapping_get_mapping_member(classes, class_names[i]) : NULL;
		if (m == NULL)
			continue;
		city->chance[i] = yaml_mapping_has_member(m, "chance") ? (gfloat)yaml_mapping_get_double_member(m, "chance") : 0.0f;
		if (!isfinite(city->chance[i]))
			city->chance[i] = 0.0f;
		city->chance[i] = CLAMP(city->chance[i], 0.0f, 1.0f);
		city->pitch[i] = yaml_mapping_has_member(m, "pitch") ? CLAMP((gint)yaml_mapping_get_int_member(m, "pitch"), 24, 96) : 44;
		/* a whole number of streets, and well inside the cell */
		city->radius[i] = yaml_mapping_has_member(m, "radius") ? CLAMP((gint)yaml_mapping_get_int_member(m, "radius"), 0, city->cell / 2 - 80) : 0;
		city->radius[i] = (city->radius[i] / city->pitch[i]) * city->pitch[i];
	}
	m = yaml_mapping_get_mapping_member(top, "railways");
	city->rail_chance = (m != NULL && yaml_mapping_has_member(m, "chance")) ? (gfloat)yaml_mapping_get_double_member(m, "chance") : 0.5f;
	m = yaml_mapping_get_mapping_member(top, "farms");
	city->farm_spacing = (m != NULL && yaml_mapping_has_member(m, "spacing")) ? CLAMP((gint)yaml_mapping_get_int_member(m, "spacing"), 40, 512) : 112;
	city->farm_chance = (m != NULL && yaml_mapping_has_member(m, "chance")) ? (gfloat)yaml_mapping_get_double_member(m, "chance") : 0.45f;
	city->wreck_chance = yaml_mapping_has_member(top, "wrecks") ? (gfloat)yaml_mapping_get_double_member(top, "wrecks") : 0.35f;
	if (!isfinite(city->rail_chance))
		city->rail_chance = 0.0f;
	if (!isfinite(city->farm_chance))
		city->farm_chance = 0.0f;
	if (!isfinite(city->wreck_chance))
		city->wreck_chance = 0.0f;

	/* 2. blueprints */
	seq = yaml_mapping_get_sequence_member(top, "buildings");
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && city->n_bp < CITY_MAX_BLUEPRINTS; i++)
	{
		YamlMapping *b = yaml_sequence_get_mapping_element(seq, i);

		if (b == NULL)
			continue;
		if (!load_blueprint(city, b, &city->bp[city->n_bp], error))
		{
			blueprint_clear(&city->bp[city->n_bp]);
			craft_overworld_city_free(city);
			return NULL;
		}
		city->n_bp++;
	}
	if (city->n_bp == 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: no buildings", path);
		craft_overworld_city_free(city);
		return NULL;
	}
	return city;
}

void
craft_overworld_city_free(
	OwCity *city
){
	guint i;

	if (city == NULL)
		return;
	for (i = 0; i < city->n_bp; i++)
		blueprint_clear(&city->bp[i]);
	g_clear_pointer(&city->cells, g_hash_table_unref);
	g_clear_pointer(&city->plans, g_ptr_array_unref);
	g_clear_pointer(&city->line, craft_overworld_line_free);
	g_clear_object(&city->registry);
	g_mutex_clear(&city->lock);
	g_free(city);
}

/* the seed changed: what the cache holds is for the old one */
void
craft_overworld_city_reset(
	OwCity *city
){
	g_mutex_lock(&city->lock);
	g_hash_table_remove_all(city->cells);
	g_ptr_array_set_size(city->plans, 0);
	city->serial = (guint)g_atomic_int_add(&next_serial, 1);
	g_mutex_unlock(&city->lock);
}

/*
 * craft_overworld_city_add_file:
 * @city: a recipe
 * @path: one building: drawn (`layers`), or a recipe as the ones in
 *   data/worldgen/city2.yaml
 * @error: return location for a #GError
 *
 * Adds a mod's building.  Before the recipe makes anything: what stands
 * where depends on every building there is.
 *
 * Returns: whether it was added
 */
gboolean
craft_overworld_city_add_file(
	OwCity       *city,
	const gchar  *path,
	GError      **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	CityBlueprint *bp = &city->bp[city->n_bp];
	YamlNode *root;
	YamlMapping *top;
	guint i;

	if (city->n_bp >= CITY_MAX_BLUEPRINTS)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: there are %d buildings already", path, CITY_MAX_BLUEPRINTS);
		return FALSE;
	}
	if (!yaml_parser_load_from_file(parser, path, error))
	{
		g_prefix_error(error, "%s: ", path);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (top == NULL || !yaml_mapping_has_member(top, "name"))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: not a building with a name", path);
		return FALSE;
	}
	if (yaml_mapping_has_member(top, "layers"))
	{
		CraftBuilding *b = craft_building_load(path, city->registry, error);

		if (b == NULL)
			return FALSE;
		memset(bp, 0, sizeof *bp);
		bp->name = g_strdup(b->name);
		bp->drawn = b;
		for (i = 0; i < LAYOUT_N; i++)
			if (g_strcmp0(layout_names[i], b->like) == 0)
				bp->layout = (CityLayout)i;
		for (i = 1; i < ZONE_N; i++)
			if (g_strv_contains((const gchar *const *)b->zones, zone_names[i]))
				bp->zones |= 1u << i;
		bp->weight = (gfloat)b->weight;
		bp->min_w = bp->max_w = b->size[0];
		bp->min_d = bp->max_d = b->size[2];
		bp->min_floors = bp->max_floors = b->floors;
		bp->floor_h = b->floor_height;
		bp->walls[0] = city->concrete;
		bp->n_walls = 1;
	}
	else if (!yaml_mapping_has_member(top, "layout"))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: a building has `layers` (drawn) or a `layout` (built by the game)", path);
		return FALSE;
	}
	else if (!load_blueprint(city, top, bp, error))
	{
		blueprint_clear(bp);
		return FALSE;
	}
	/* a world made before the game had a building of this name still opens:
	 * both stand, and a place that names it means the last, the world's */
	for (i = 0; !city->from_world && i < city->n_bp; i++)
		if (g_strcmp0(city->bp[i].name, bp->name) == 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: there is a building called %s already", path, bp->name);
			blueprint_clear(bp);
			return FALSE;
		}
	city->n_bp++;
	return TRUE;
}

/**
 * craft_building_get_likes:
 *
 * Returns: (transfer none) (array zero-terminated=1): what a drawn building
 *   may be `like`
 */
const gchar *const *
craft_building_get_likes(void)
{
	static const gchar *names[LAYOUT_N + 1];
	static gsize once = 0;

	if (g_once_init_enter(&once))
	{
		memcpy(names, layout_names, sizeof layout_names);
		g_once_init_leave(&once, 1);
	}
	return names;
}

/**
 * craft_building_get_zones:
 *
 * Returns: (transfer none) (array zero-terminated=1): where one may stand
 */
const gchar *const *
craft_building_get_zones(void)
{
	static const gchar *names[ZONE_N];
	static gsize once = 0;

	if (g_once_init_enter(&once))
	{
		memcpy(names, zone_names + 1, (ZONE_N - 1) * sizeof names[0]);
		g_once_init_leave(&once, 1);
	}
	return names;
}

/**
 * craft_building_get_loot_tables:
 *
 * Returns: (transfer none) (array zero-terminated=1): the loot tables a
 *   building's containers may name, the first being number 1
 */
const gchar *const *
craft_building_get_loot_tables(void)
{
	static const gchar *names[G_N_ELEMENTS(loot_table_names)];
	static gsize once = 0;

	if (g_once_init_enter(&once))
	{
		memcpy(names, loot_table_names + 1, sizeof names - sizeof names[0]);
		g_once_init_leave(&once, 1);
	}
	return names;
}

/* a layout's name in a recipe */
const gchar *
city_layout_name(
	guint layout
){
	return (layout < LAYOUT_N) ? layout_names[layout] : "none";
}

const gchar *
city_zone_name(
	guint zone
){
	return zone_names[MIN(zone, (guint)ZONE_N - 1u)];
}

/* ========================================================================
 * cells
 * ======================================================================== */

/*
 * A worker thread's own few cells: every column asks for its cell (and its
 * neighbours, for highways) several times, and taking the shared cache's
 * lock for each made every generating thread wait on the others.  A thread
 * keeps the last CELL_LOCAL cells it looked up, tagged with the recipe's
 * serial number (an address could be a freed recipe's, and its cells point
 * at that one's plans), and only goes to the shared cache on a miss.
 */
#define CELL_LOCAL (16)

typedef struct
{
	guint         serial;
	guint         next;
	gboolean      used[CELL_LOCAL];
	CityCell      cells[CELL_LOCAL];
} CellLocal;

static GPrivate cell_local = G_PRIVATE_INIT(g_free);

static gboolean
cell_local_get(
	CraftOverworld *ow,
	gint            ci,
	gint            cj,
	CityCell       *out
){
	CellLocal *l = g_private_get(&cell_local);
	guint i;

	if (l == NULL || l->serial != ow->city->serial)
		return FALSE;
	for (i = 0; i < CELL_LOCAL; i++)
		if (l->used[i] && l->cells[i].ci == ci && l->cells[i].cj == cj)
		{
			*out = l->cells[i];
			return TRUE;
		}
	return FALSE;
}

static void
cell_local_put(
	CraftOverworld *ow,
	const CityCell *cell
){
	CellLocal *l = g_private_get(&cell_local);

	if (l == NULL)
	{
		l = g_new0(CellLocal, 1);
		g_private_set(&cell_local, l);
	}
	if (l->serial != ow->city->serial)
	{
		memset(l, 0, sizeof *l);
		l->serial = ow->city->serial;
	}
	l->cells[l->next] = *cell;
	l->used[l->next] = TRUE;
	l->next = (l->next + 1) % CELL_LOCAL;
}

void
city_cell_info(
	CraftOverworld *ow,
	gint            ci,
	gint            cj,
	CityCell       *out
){
	OwCity *city = ow->city;
	gint64 key = ((gint64)ci << 32) ^ (gint64)(guint32)cj;
	CityCell *hit;
	gfloat u;
	gfloat acc = 0.0f;
	gint natural;
	gint i;

	if (cell_local_get(ow, ci, cj, out))
		return;
	g_mutex_lock(&city->lock);
	hit = g_hash_table_lookup(city->cells, &key);
	if (hit != NULL)
		*out = *hit;
	g_mutex_unlock(&city->lock);
	if (hit != NULL)
	{
		cell_local_put(ow, out);
		return;
	}

	/* 1. the class: by the cell's hash; the origin's is always a town */
	memset(out, 0, sizeof *out);
	out->ci = ci;
	out->cj = cj;
	out->cx = ci * city->cell;
	out->cz = cj * city->cell;
	out->hash = ow_hash(ci, 0xc17, cj, ow->seed ^ 0xc1770u);
	u = ow_unit(out->hash);
	out->cls = CITY_WILD;
	for (i = CITY_COMPOUND; i >= CITY_RURAL; i--)
	{
		acc += city->chance[i];
		if (u < acc)
		{
			out->cls = (CityClass)i;
			break;
		}
	}
	if (ci == 0 && cj == 0)
		out->cls = CITY_TOWN;
	out->site = -1;
	if (craft_overworld_line_row(city, cj))
		craft_overworld_line_class(ow, out);

	/* 2. (city2) its streets, and where in the cell it stands.  Two threads may
	 * plan one settlement at once: the plans are equal, and both are kept */
	if (city->organic && out->cls >= CITY_VILLAGE)
	{
		TownPlan *plan = town_plan_new(city, out->cls, out->hash);

		g_mutex_lock(&city->lock);
		g_ptr_array_add(city->plans, plan);
		g_mutex_unlock(&city->lock);
		out->plan = plan;
	}
	if (city->organic && craft_overworld_line_row(city, cj))
		craft_overworld_line_place(ow, out);
	else if (city->organic)
		town_centre(city, out);

	/* 3. the ground: the natural height at the centre; deep water is no place for one */
	natural = craft_overworld_natural_height(ow, out->cx, out->cz);
	if (natural < ow->sea - 4 && !(ci == 0 && cj == 0) && !out->line)
	{
		out->cls = CITY_WILD;
		out->plan = NULL;
		out->site = -1;
	}
	out->base = out->line ? out->line_y : CLAMP(natural, ow->sea + 1, ow->sea + 56);
	out->pitch = (out->cls >= CITY_VILLAGE) ? city->pitch[out->cls] : 44;
	out->half = (out->cls >= CITY_VILLAGE) ? city->radius[out->cls] : 0;
	if (out->cls >= CITY_VILLAGE && out->half < out->pitch)
		out->half = out->pitch;
	if (out->plan != NULL)
		out->half = out->plan->extent;
	out->reach = (out->cls >= CITY_VILLAGE) ? out->half + STREET_HALF + 1 : (out->cls == CITY_RURAL) ? RURAL_REACH : 0;

	g_mutex_lock(&city->lock);
	if (g_hash_table_size(city->cells) >= CITY_CACHE_MAX)
		g_hash_table_remove_all(city->cells);
	g_hash_table_replace(city->cells, g_memdup2(&key, sizeof key), g_memdup2(out, sizeof *out));
	g_mutex_unlock(&city->lock);
	cell_local_put(ow, out);
}

/* the road height at @t (0..1) from cell A's centre to B's: level inside
 * each settlement's reach, graded smoothly between */
static gint
road_height(
	const CityCell *a,
	const CityCell *b,
	gint            along,  /* blocks from A's centre */
	gint            span    /* … of B's */
){
	gint from = a->reach;
	gint to = span - b->reach;
	gfloat s;

	if (to <= from)
		return a->base;
	s = city_smooth((gfloat)(along - from) / (gfloat)(to - from));
	return a->base + (gint)lroundf((gfloat)(b->base - a->base) * s);
}

/*
 * highway_near:
 *
 * The highway nearest (@x, @z), if one: east-west on the nearest row of
 * centres, north-south on the nearest column, each between two cells
 * that are both settled.  @dist the distance to its middle, @height its
 * surface there, @along_x which way it runs.
 */
gboolean
city_highway_near(
	CraftOverworld *ow,
	gint            x,
	gint            z,
	gint           *dist,
	gint           *height,
	gboolean       *along_x
){
	OwCity *city = ow->city;
	gint C = city->cell;
	gint row = city_round_div(z, C);
	gint col = city_round_div(x, C);
	gint dz = ABS(z - row * C);
	gint dx = ABS(x - col * C);
	gboolean found = FALSE;
	CityCell a;
	CityCell b;

	*dist = G_MAXINT;
	/* city2's bend from one settlement to the next, wherever each stands in its cell */
	if (city->organic)
	{
		CityCell cell;
		CityCell o;

		city_cell_info(ow, col, row, &cell);
		if (cell.cls == CITY_WILD)
			return FALSE;
		city_cell_info(ow, col + ((x >= cell.cx) ? 1 : -1), row, &o);
		if (o.cls != CITY_WILD)
		{
			*dist = ABS(z - town_road_ew(ow, &cell, x));
			*height = (x >= cell.cx) ? road_height(&cell, &o, x - cell.cx, o.cx - cell.cx)
			                         : road_height(&o, &cell, x - o.cx, cell.cx - o.cx);
			*along_x = TRUE;
			found = TRUE;
		}
		city_cell_info(ow, col, row + ((z >= cell.cz) ? 1 : -1), &o);
		/* a line's site is south of its crossroads: no road that way (0.75) */
		if (o.cls != CITY_WILD && !(cell.line && cell.cls == CITY_RURAL && z >= cell.cz) &&
		    !(o.line && o.cls == CITY_RURAL && z < cell.cz) && ABS(x - town_road_ns(ow, &cell, z)) < *dist)
		{
			*dist = ABS(x - town_road_ns(ow, &cell, z));
			*height = (z >= cell.cz) ? road_height(&cell, &o, z - cell.cz, o.cz - cell.cz)
			                         : road_height(&o, &cell, z - o.cz, cell.cz - o.cz);
			*along_x = FALSE;
			found = TRUE;
		}
		return found;
	}
	/* east-west: between columns k and k + 1 on this row */
	{
		gint k = ow_floor_div(x, C);

		city_cell_info(ow, k, row, &a);
		city_cell_info(ow, k + 1, row, &b);
		if (a.cls != CITY_WILD && b.cls != CITY_WILD)
		{
			*dist = dz;
			*height = road_height(&a, &b, x - k * C, C);
			*along_x = TRUE;
			found = TRUE;
		}
	}
	/* north-south: between rows k and k + 1 on this column */
	if (dx < *dist)
	{
		gint k = ow_floor_div(z, C);

		city_cell_info(ow, col, k, &a);
		city_cell_info(ow, col, k + 1, &b);
		if (a.cls != CITY_WILD && b.cls != CITY_WILD)
		{
			*dist = dx;
			*height = road_height(&a, &b, z - k * C, C);
			*along_x = FALSE;
			found = TRUE;
		}
	}
	return found;
}

/* the railway row near @z, if one: its line and its bed's height */
static gboolean
rail_near(
	CraftOverworld *ow,
	gint            z,
	gint           *line_z,
	gint           *bed_y
){
	OwCity *city = ow->city;
	gint C = city->cell;
	gint r = city_round_div(z - C / 2, C);   /* the row whose line is r * C + C / 2 */
	guint32 h;

	/* a mainline world has its own railway */
	if (city->line != NULL)
		return FALSE;
	h = ow_hash(r, 0x7a11, 0, ow->seed ^ 0x7a110u);
	if (ow_unit(h) >= city->rail_chance)
		return FALSE;
	*line_z = r * C + C / 2;
	*bed_y = ow->sea + 8 + (gint)((h >> 8) % 12u);
	return TRUE;
}

/* a farmstead's lot near (@x, @z) in a rural cell, beside a highway */
static gboolean
farm_near(
	CraftOverworld *ow,
	gint            x,
	gint            z,
	CityLot        *lot
){
	OwCity *city = ow->city;
	gint C = city->cell;
	gint ci = city_round_div(x, C);
	gint cj = city_round_div(z, C);
	gint S = city->farm_spacing;
	CityCell cell;
	gint k;
	gint dist;
	gint hh;
	gboolean along_x;

	city_cell_info(ow, ci, cj, &cell);
	if (cell.cls != CITY_RURAL || !city_highway_near(ow, x, z, &dist, &hh, &along_x) || dist > HIGHWAY_HALF + 3 + FARM_LOT + (city->organic ? 16 : 0))
		return FALSE;
	/* farmsteads every S along the highway, either side by hash, none at the crossroads */
	k = ow_floor_div((along_x ? x - cell.cx : z - cell.cz) + S / 2, S);
	if (ABS(k * S) < RURAL_REACH + FARM_LOT || ABS(k * S) > C / 2 - FARM_LOT)
		return FALSE;
	{
		guint32 h = ow_hash(ci * 977 + k, along_x ? 0xfa1 : 0xfa2, cj, ow->seed ^ 0xfa4b0u);
		gint side = (h & 1u) ? 1 : -1;
		gint a0 = (along_x ? cell.cx : cell.cz) + k * S - FARM_LOT / 2;
		gint b0 = (along_x ? cell.cz : cell.cx) + side * (HIGHWAY_HALF + 3);
		gint b1 = b0 + side * (FARM_LOT - 1);

		if (ow_unit(h >> 1) >= city->farm_chance)
			return FALSE;
		/* nor a farm where an endless line and its site are (0.75) */
		if (cell.line && (side > 0 || !along_x))
			return FALSE;
		if (city->organic)
		{
			/* beside either highway, clear of its curve along the whole lot */
			gint mid = a0 + FARM_LOT / 2;
			gint road = along_x ? town_road_ew(ow, &cell, mid) : town_road_ns(ow, &cell, mid);
			gint far_a = along_x ? town_road_ew(ow, &cell, a0) : town_road_ns(ow, &cell, a0);
			gint far_b = along_x ? town_road_ew(ow, &cell, a0 + FARM_LOT) : town_road_ns(ow, &cell, a0 + FARM_LOT);
			gint skew = MAX(ABS(far_a - road), ABS(far_b - road));

			b0 = road + side * (HIGHWAY_HALF + 3 + skew);
			b1 = b0 + side * (FARM_LOT - 1);
			lot->x0 = along_x ? a0 : MIN(b0, b1);
			lot->x1 = along_x ? a0 + FARM_LOT - 1 : MAX(b0, b1);
			lot->z0 = along_x ? MIN(b0, b1) : a0;
			lot->z1 = along_x ? MAX(b0, b1) : a0 + FARM_LOT - 1;
			lot->dirz = along_x ? side : 0;
			lot->dirx = along_x ? 0 : side;
			lot->yard = FALSE;
			lot->zone = ZONE_FARM;
			lot->hash = h;
			/* one height for the whole lot, whichever column asks */
			if (!city_highway_near(ow, along_x ? mid : road, along_x ? road : mid, &dist, &lot->ground, &along_x))
				return FALSE;
			/* no farm in a river */
			if (craft_overworld_natural_height(ow, (lot->x0 + lot->x1) / 2, (lot->z0 + lot->z1) / 2) < ow->sea)
				return FALSE;
			return x >= lot->x0 - 4 && x <= lot->x1 + 4 && z >= lot->z0 - 4 && z <= lot->z1 + 4;
		}
		/* farms only beside east-west highways: their fronts look north or south */
		if (!along_x)
			return FALSE;
		lot->x0 = a0;
		lot->x1 = a0 + FARM_LOT - 1;
		lot->z0 = MIN(b0, b1);
		lot->z1 = MAX(b0, b1);
		lot->dirz = side;
		lot->zone = ZONE_FARM;
		lot->hash = h;
		lot->ground = hh;
		if (x < lot->x0 - 4 || x > lot->x1 + 4 || z < lot->z0 - 4 || z > lot->z1 + 4)
			return FALSE;
		return TRUE;
	}
}

/*
 * craft_overworld_city_height:
 * @ow: the overworld (with a city)
 * @x: block X
 * @z: block Z
 * @natural: the natural ground height there
 *
 * The ground height with people's works: level under settlements and
 * farmsteads, graded under highways, blended into the land around.
 *
 * Returns: the height
 */
static gint
city_height(
	CraftOverworld *ow,
	gint            x,
	gint            z,
	gint            natural
){
	OwCity *city = ow->city;
	gint C = city->cell;
	CityCell cell;
	CityLot farm = { 0 };
	gint h = natural;
	gint dist;
	gint hh;
	gboolean along_x;
	gint e;

	city_cell_info(ow, city_round_div(x, C), city_round_div(z, C), &cell);
	/* 1. highways: graded, blended over ROAD_BLEND */
	if (city_highway_near(ow, x, z, &dist, &hh, &along_x) && dist <= HIGHWAY_HALF + 1 + ROAD_BLEND &&
	    !(city->organic && natural < ow->sea))     /* city2 bridges water instead of damming it */
	{
		if (dist <= HIGHWAY_HALF + 1)
			h = hh;
		else
			h = hh + (gint)lroundf((gfloat)(natural - hh) * city_smooth((gfloat)(dist - HIGHWAY_HALF - 1) / ROAD_BLEND));
	}
	/* 2. a farmstead: level at the road's height, blended over 6 */
	if (farm_near(ow, x, z, &farm))
	{
		gint ex = MAX(MAX(farm.x0 - x, x - farm.x1), 0);
		gint ez = MAX(MAX(farm.z0 - z, z - farm.z1), 0);
		gint eo = MAX(ex, ez);

		h = (eo == 0) ? farm.ground : farm.ground + (gint)lroundf((gfloat)(h - farm.ground) * city_smooth((gfloat)eo / 5.0f));
	}
	/* 3. the settlement: level within its reach, blended over SETTLE_BLEND */
	if (cell.plan != NULL)
	{
		/* city2's outline is its own shape, and the land meets it over a longer way */
		e = town_outside(ow, &cell, x, z);
		if (e <= 2)
			return cell.base;
		return (e < 64) ? cell.base + (gint)lroundf((gfloat)(h - cell.base) * city_smooth((gfloat)(e - 2) / 62.0f)) : h;
	}
	if (cell.reach > 0)
	{
		e = MAX(ABS(x - cell.cx), ABS(z - cell.cz));
		if (e <= cell.reach)
			return cell.base;
		if (e < cell.reach + SETTLE_BLEND)
			h = cell.base + (gint)lroundf((gfloat)(h - cell.base) * city_smooth((gfloat)(e - cell.reach) / SETTLE_BLEND));
	}
	return h;
}

/* … and with an endless line's works over them (0.75) */
gint
craft_overworld_city_height(
	CraftOverworld *ow,
	gint            x,
	gint            z,
	gint            natural
){
	gint h = city_height(ow, x, z, natural);

	return (ow->city->line != NULL) ? craft_overworld_line_height(ow, x, z, natural, h) : h;
}

/*
 * craft_overworld_city_roofs:
 * @ow: the overworld (with a city)
 * @x0: a chunk's first X
 * @z0: its first Z
 * @roof: (out): by column (x * CRAFT_CHUNK_SIZE + z), the highest block a
 *   cave may open: well below a settlement's ground, G_MAXINT16 elsewhere
 */
void
craft_overworld_city_roofs(
	CraftOverworld *ow,
	gint            x0,
	gint            z0,
	gint16         *roof
){
	OwCity *city = ow->city;
	gint C = city->cell;
	gint ci;
	gint cj;
	gint lx;
	gint lz;

	for (lx = 0; lx < CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE; lx++)
		roof[lx] = G_MAXINT16;
	for (ci = city_round_div(x0, C); ci <= city_round_div(x0 + CRAFT_CHUNK_SIZE - 1, C); ci++)
		for (cj = city_round_div(z0, C); cj <= city_round_div(z0 + CRAFT_CHUNK_SIZE - 1, C); cj++)
		{
			CityCell cell;

			city_cell_info(ow, ci, cj, &cell);
			if (cell.plan == NULL)
				continue;
			for (lx = 0; lx < CRAFT_CHUNK_SIZE; lx++)
				for (lz = 0; lz < CRAFT_CHUNK_SIZE; lz++)
					if (town_outside(ow, &cell, x0 + lx, z0 + lz) <= 16)
						roof[lx * CRAFT_CHUNK_SIZE + lz] = (gint16)(cell.base - TOWN_ROOF);
		}
	if (city->line != NULL)
		craft_overworld_line_roofs(ow, x0, z0, roof);
}

/*
 * craft_overworld_city_claims:
 * @ow: the overworld (with a city)
 * @x: block X
 * @z: block Z
 * @margin: how far around
 *
 * Whether people built at or within @margin of (@x, @z): a settlement, a
 * highway, a railway, a farmstead.  Trees, plants, features and surface
 * structures keep out.
 *
 * Returns: %TRUE when built
 */
gboolean
craft_overworld_city_claims(
	CraftOverworld *ow,
	gint            x,
	gint            z,
	gint            margin
){
	OwCity *city = ow->city;
	CityCell cell;
	CityLot farm = { 0 };
	gint dist;
	gint hh;
	gint line;
	gint bed;
	gboolean along_x;

	city_cell_info(ow, city_round_div(x, city->cell), city_round_div(z, city->cell), &cell);
	if (cell.plan != NULL)
	{
		if (town_claims(ow, &cell, x, z, margin))
			return TRUE;
		/* a park: its trees are the land's own, even beside a highway's line */
		if (town_outside(ow, &cell, x, z) == 0)
			return FALSE;
	}
	else if (cell.reach > 0 && MAX(ABS(x - cell.cx), ABS(z - cell.cz)) <= cell.reach + margin)
		return TRUE;
	if (city_highway_near(ow, x, z, &dist, &hh, &along_x) && dist <= HIGHWAY_HALF + 1 + margin)
		return TRUE;
	if (rail_near(ow, z, &line, &bed) && ABS(z - line) <= 4 + margin)
		return TRUE;
	if (city->line != NULL && craft_overworld_line_claims(ow, x, z, margin))
		return TRUE;
	return farm_near(ow, x, z, &farm) && x >= farm.x0 - margin && x <= farm.x1 + margin &&
	       z >= farm.z0 - margin && z <= farm.z1 + margin;
}

/* ========================================================================
 * zones and lots
 * ======================================================================== */

static CityZone
zone_of(
	const CityCell *cell,
	gint            bi,
	gint            bj
){
	gfloat mx = ((gfloat)bi + 0.5f) * (gfloat)cell->pitch;
	gfloat mz = ((gfloat)bj + 0.5f) * (gfloat)cell->pitch;
	gfloat r = MAX(fabsf(mx), fabsf(mz)) / (gfloat)MAX(cell->half, 1);
	guint quadrant = (guint)(mx > 0.0f) | ((guint)(mz > 0.0f) << 1);

	if (cell->cls == CITY_VILLAGE)
		return ZONE_VILLAGE;
	if (cell->cls == CITY_COMPOUND)
		return ZONE_COMPOUND;
	/* most towns and cities have an industrial quarter: one quadrant's outer
	 * blocks, which one by the cell's hash */
	if (r > 0.6f && (cell->hash & 0x300u) != 0 && quadrant == ((cell->hash >> 4) & 3u))
		return ZONE_INDUSTRIAL;
	/* rings: the middle downtown, then shops, then homes */
	if (cell->cls == CITY_METRO)
		return (r < 0.4f) ? ZONE_DOWNTOWN : (r < 0.7f) ? ZONE_COMMERCIAL : ZONE_SUBURB;
	return (r < 0.25f) ? ZONE_DOWNTOWN : (r < 0.6f) ? ZONE_COMMERCIAL : ZONE_SUBURB;
}

/*
 * lots_of_block:
 *
 * The lots of the street block (@bi, @bj) of @cell: two rows of lots,
 * the northern facing the street to its north, the southern the street to
 * its south (an industrial block is one lot).  Returns how many.
 */
static guint
lots_of_block(
	CraftOverworld *ow,
	const CityCell *cell,
	gint            bi,
	gint            bj,
	CityLot        *out,
	guint           max
){
	gint P = cell->pitch;
	gint ix0 = cell->cx + bi * P + STREET_HALF + 1;
	gint ix1 = cell->cx + (bi + 1) * P - STREET_HALF - 1;
	gint iz0 = cell->cz + bj * P + STREET_HALF + 1;
	gint iz1 = cell->cz + (bj + 1) * P - STREET_HALF - 1;
	gint width = ix1 - ix0 + 1;
	gint depth = iz1 - iz0 + 1;
	CityZone zone = zone_of(cell, bi, bj);
	guint32 h = ow_hash(cell->cx + bi, 0x10f, cell->cz + bj, ow->seed ^ 0x10f7u);
	guint n = 0;
	gint row;

	if (zone == ZONE_INDUSTRIAL && max > 0)
	{
		out[0].x0 = ix0; out[0].x1 = ix1; out[0].z0 = iz0; out[0].z1 = iz1;
		out[0].dirz = 1;
		out[0].zone = zone;
		out[0].hash = h;
		out[0].ground = cell->base;
		return 1;
	}
	for (row = 0; row < 2; row++)
	{
		gint per = (zone == ZONE_DOWNTOWN) ? 1 + (gint)((h >> (row + 3)) & 1u)
		           : (zone == ZONE_COMMERCIAL || zone == ZONE_VILLAGE || zone == ZONE_COMPOUND) ? 2 : 3;
		gint k;

		for (k = 0; k < per && n < max; k++)
		{
			CityLot *l = &out[n++];
			gint a = ix0 + (width * k) / per;
			gint b = ix0 + (width * (k + 1)) / per - 1;

			l->x0 = a;
			l->x1 = b;
			l->z0 = (row == 0) ? iz0 : iz0 + depth / 2 + 1;
			l->z1 = (row == 0) ? iz0 + depth / 2 - 1 : iz1;
			l->dirz = (row == 0) ? 1 : -1;
			l->zone = zone;
			l->hash = ow_hash(a, 0x107 + row, l->z0, ow->seed ^ 0x1077u);
			l->ground = cell->base;
		}
	}
	return n;
}

/* a rural crossroads' corner lots: a gas station and, by hash, more */
static guint
crossroads_lots(
	CraftOverworld *ow,
	const CityCell *cell,
	CityLot        *out,
	guint           max
){
	guint n = 0;
	gint q;

	for (q = 0; q < 4 && n < max; q++)
	{
		gint sx = (q & 1) ? 1 : -1;
		gint sz = (q & 2) ? 1 : -1;
		guint32 h = ow_hash(cell->ci * 4 + q, 0xc055, cell->cj, ow->seed ^ 0xc0550u);
		CityLot *l;
		gint a = cell->cx + sx * (HIGHWAY_HALF + 2);
		gint b = cell->cx + sx * (HIGHWAY_HALF + 2 + 30);
		gint c = cell->cz + sz * (HIGHWAY_HALF + 2);
		gint d = cell->cz + sz * (HIGHWAY_HALF + 2 + 17);

		if (q != 0 && ow_unit(h) > 0.55f)
			continue;
		l = &out[n++];
		l->x0 = MIN(a, b); l->x1 = MAX(a, b);
		l->z0 = MIN(c, d); l->z1 = MAX(c, d);
		l->dirz = sz;   /* the front looks back at the east-west highway */
		l->zone = ZONE_CROSSROADS;
		l->hash = h;
		l->ground = cell->base;
	}
	return n;
}

/* how likely a building is on a lot of @lw by @ld; 0 when it may not stand there */
static gfloat
lot_weight(
	OwCity              *city,
	const CityBlueprint *bp,
	const CityLot       *lot,
	gint                 lw,
	gint                 ld
){
	gfloat fill;

	if ((bp->zones & (1u << lot->zone)) == 0 || bp->min_w > lw - 2 || bp->min_d > ld - 2)
		return 0.0f;
	if (!city->organic || lot->zone == ZONE_FARM || lot->zone == ZONE_COMPOUND)
		return bp->weight;
	/* city2: large lots go to what can fill them, not to a kiosk in a car park */
	fill = (gfloat)(MIN(bp->max_w, lw - 2) * MIN(bp->max_d, ld - 2)) / (gfloat)(lw * ld);
	return bp->weight * fill * fill;
}

/* picks a blueprint for @lot by weight among those that fit; -1 for none */
gint
city_pick_blueprint(
	OwCity        *city,
	const CityLot *lot
){
	gint lw = (lot->dirx != 0) ? lot->z1 - lot->z0 + 1 : lot->x1 - lot->x0 + 1;
	gint ld = (lot->dirx != 0) ? lot->x1 - lot->x0 + 1 : lot->z1 - lot->z0 + 1;
	gfloat total = 0.0f;
	gfloat roll;
	guint i;

	for (i = 0; i < city->n_bp; i++)
		total += lot_weight(city, &city->bp[i], lot, lw, ld);
	if (total <= 0.0f)
		return -1;
	roll = ow_unit(lot->hash) * total;
	for (i = 0; i < city->n_bp; i++)
	{
		gfloat w = lot_weight(city, &city->bp[i], lot, lw, ld);

		if (w <= 0.0f)
			continue;
		roll -= w;
		if (roll < 0.0f)
			return (gint)i;
	}
	return -1;
}

/* ========================================================================
 * drawing: frames
 * ======================================================================== */

/* the world position of local (u, v) */
void
city_at(
	const Frame *f,
	gint         u,
	gint         v,
	gint        *x,
	gint        *z
){
	*x = (f->dirx != 0) ? f->x0 + f->dirx * v : f->x0 + u;
	*z = (f->dirx != 0) ? f->z0 + u : f->z0 + f->dirz * v;
}

static void
put(
	const Frame *f,
	gint         u,
	gint         y,
	gint         v,
	guint16      id
){
	gint x;
	gint z;

	if (id == LRG_VOXEL_AIR && f->c == NULL)
		return;
	if (f->shaped && !town_may_furnish(f, u, y, v))
		return;
	city_at(f, u, v, &x, &z);
	ow_set(f->c, x, y, z, id);
}

/* a facing fixture at local (u, y, v) whose front looks along local (du, dv) */
void
city_fixture(
	const Frame *f,
	gint         u,
	gint         y,
	gint         v,
	guint16      id,
	gint         du,
	gint         dv,
	guint8       loot
){
	gint x;
	gint z;

	if (id == LRG_VOXEL_AIR || (f->shaped && !town_may_furnish(f, u, y, v)))
		return;
	city_at(f, u, v, &x, &z);
	ow_set_state(f->c, x, y, z, id, city_faced(f->city, id, (f->dirx != 0) ? dv * f->dirx : du,
	                                           (f->dirx != 0) ? du : dv * f->dirz, loot));
}

/*
 * stocked:
 *
 * The loot table of one of a row of shelves, or 0 for one that is picked
 * bare.  One in @every has something: which was the same count along every
 * wall (@counted: every second locker, every third shelf), and one learned
 * to pass over the others; from city3 on it is anybody's guess (0.97).
 */
static guint8
stocked(
	const Frame *f,
	gint         u,
	gint         y,
	gint         v,
	guint        every,
	gboolean     counted,
	guint8       loot
){
	gint x;
	gint z;

	if (!f->city->climbs)
		return counted ? loot : 0;
	city_at(f, u, v, &x, &z);
	/* (by its size, not its last bit: that one goes to and fro with x) */
	return (ow_unit(ow_hash(x, y, z, f->c->ow->seed ^ 0x5709cedu)) * (gfloat)every < 1.0f) ? loot : 0;
}

/* does the building reach into the chunk? */
static gboolean
frame_touches(
	const Frame *f,
	gint         top
){
	gint xa = (f->dirx != 0) ? MIN(f->x0, f->x0 + f->dirx * (f->d + 3)) : f->x0;
	gint xb = (f->dirx != 0) ? MAX(f->x0, f->x0 + f->dirx * (f->d + 3)) : f->x0 + f->w;
	gint za = MIN(f->z0, f->z0 + f->dirz * (f->d + 3));
	gint zb = (f->dirx != 0) ? f->z0 + f->w + 3 : MAX(f->z0, f->z0 + f->dirz * (f->d + 3));

	if (f->dirx != 0)
		za -= 3;
	return xb + 3 >= f->c->x0 && xa - 3 < f->c->x0 + CRAFT_CHUNK_SIZE &&
	       zb >= f->c->z0 && za < f->c->z0 + CRAFT_CHUNK_SIZE &&
	       top + 2 >= f->c->y0 && f->gy - (f->cellar ? 6 : 2) < f->c->y0 + CRAFT_CHUNK_SIZE;
}

/*
 * shell:
 *
 * The building's body: a slab under it, each floor's walls with windows
 * (a glass front on a shop's ground floor), rooms cleared, floors between,
 * a door in the middle of the front, stairs up the east side, a roof.
 */
static void
shell(
	const Frame *f
){
	const CityBlueprint *bp = f->bp;
	OwCity *city = f->city;
	gint top = f->gy + f->floors * f->fh;
	gint door = f->w / 2;
	gint fl;
	gint u;
	gint v;
	gint y;

	/* 1. the slab: on solid ground, footings down to it */
	for (u = 0; u < f->w; u++)
		for (v = 0; v < f->d; v++)
		{
			put(f, u, f->gy, v, bp->floor);
			put(f, u, f->gy - 1, v, city->dirt);
			put(f, u, f->gy - 2, v, city->dirt);
		}

	/* 2. each floor */
	for (fl = 0; fl < f->floors; fl++)
	{
		gint yb = f->gy + fl * f->fh;

		for (u = 0; u < f->w; u++)
			for (v = 0; v < f->d; v++)
			{
				gboolean edge = u == 0 || v == 0 || u == f->w - 1 || v == f->d - 1;
				gboolean corner = (u == 0 || u == f->w - 1) && (v == 0 || v == f->d - 1);
				gint p = (v == 0 || v == f->d - 1) ? u : v;

				if (fl > 0)
					put(f, u, yb, v, edge ? f->wall : bp->floor);
				for (y = yb + 1; y < yb + f->fh; y++)
				{
					guint16 id = LRG_VOXEL_AIR;

					if (edge)
					{
						id = f->wall;
						/* windows: every third block of a wall, a shop's front all glass */
						if (!corner && fl == 0 && v == 0 && bp->storefront && y <= yb + 2)
							id = bp->window;
						else if (!corner && (p % 3) == 1 && y == yb + 2)
							id = bp->window;
						else if (!corner && (p % 3) == 1 && y == yb + 3 && f->fh >= 6)
							id = bp->window;
					}
					put(f, u, y, v, id);
				}
				/* the ceiling: lights every fourth block in shops and offices */
				if (!edge && fl == f->floors - 1)
					put(f, u, yb + f->fh, v, (bp->ceiling == city->ceiling_light && (u % 4) == 2 && (v % 4) == 2)
					                         ? city->ceiling_light : bp->roof);
				else if (!edge && bp->ceiling == city->ceiling_light && (u % 4) == 2 && (v % 4) == 2)
					put(f, u, yb + f->fh, v, city->ceiling_light);
			}
		/* stairs up the east inside wall to the next floor (and the hole above them) */
		if (fl + 1 < f->floors && f->d > f->fh + 3)
		{
			gint k;

			for (k = 0; k < f->fh; k++)
			{
				gint sv = f->d - 2 - k;
				gint yy;

				/* a step, solid under it, clear over it, and a hole in the floor above */
				for (yy = yb + 1; yy < yb + 1 + k; yy++)
					put(f, f->w - 2, yy, sv, bp->floor);
				city_fixture(f, f->w - 2, yb + 1 + k, sv, city->planks_stairs, 0, 1, 0);
				put(f, f->w - 2, yb + 2 + k, sv, LRG_VOXEL_AIR);
				put(f, f->w - 2, yb + f->fh, sv, LRG_VOXEL_AIR);
			}
		}
	}

	/* 3. the door, and a path to the street */
	city_fixture(f, door, f->gy + 1, 0, city->door, 0, -1, 0);
	city_fixture(f, door, f->gy + 2, 0, city->door, 0, -1, 0);
	if (bp->storefront && f->w >= 12)
	{
		city_fixture(f, door - 1, f->gy + 1, 0, city->door, 0, -1, 0);
		city_fixture(f, door - 1, f->gy + 2, 0, city->door, 0, -1, 0);
	}
	for (v = -1; v >= -3; v--)
		put(f, door, f->gy, v, city->concrete);

	/* 4. the roof */
	if (!bp->gable)
	{
		for (u = 0; u < f->w; u++)
			for (v = 0; v < f->d; v++)
			{
				gboolean edge = u == 0 || v == 0 || u == f->w - 1 || v == f->d - 1;

				if (edge)
					put(f, u, top, v, bp->roof);
				if (edge)
					put(f, u, top + 1, v, f->wall);   /* a parapet */
			}
	}
	else
	{
		gint k;

		/* the ridge runs along the street: each layer one block in from both eaves */
		for (k = 0; k <= f->d / 2; k++)
			for (u = -1; u <= f->w; u++)
			{
				gint yy = top + k;

				put(f, u, yy, k - 1, bp->roof);
				put(f, u, yy, f->d - k, bp->roof);
				/* the gable ends: wall between the slopes */
				if (u == 0 || u == f->w - 1)
					for (v = k; v <= f->d - 1 - k; v++)
						put(f, u, yy, v, f->wall);
			}
		/* the top of the ridge when the depth is odd */
		if ((f->d & 1) != 0)
			for (u = -1; u <= f->w; u++)
				put(f, u, top + f->d / 2 + 1, f->d / 2, bp->roof);
	}

	/* 5. a sign over the door */
	if (bp->sign != LRG_VOXEL_AIR)
	{
		city_fixture(f, door, f->gy + f->fh - 1, 0, bp->sign, 0, -1, 0);
		if (f->w >= 6)
			city_fixture(f, door + 1, f->gy + f->fh - 1, 0, bp->sign, 0, -1, 0);
	}
}

/* ========================================================================
 * drawing: layouts
 * ======================================================================== */

/* an inside wall along v at u (rows v0..v1), a gap at gap_v; every floor */
static void
wall_u(
	const Frame *f,
	gint         yb,
	gint         u,
	gint         v0,
	gint         v1,
	gint         gap_v
){
	gint v;
	gint y;

	for (v = v0; v <= v1; v++)
		for (y = yb + 1; y < yb + f->fh; y++)
			put(f, u, y, v, (v == gap_v && y <= yb + 2) ? LRG_VOXEL_AIR : f->bp->inner);
}

/* an inside wall along u at v (columns u0..u1), a gap at gap_u */
static void
wall_v(
	const Frame *f,
	gint         yb,
	gint         v,
	gint         u0,
	gint         u1,
	gint         gap_u
){
	gint u;
	gint y;

	for (u = u0; u <= u1; u++)
		for (y = yb + 1; y < yb + f->fh; y++)
			put(f, u, y, v, (u == gap_u && y <= yb + 2) ? LRG_VOXEL_AIR : f->bp->inner);
}

static void
layout_house(
	const Frame *f
){
	OwCity *city = f->city;
	const CityBlueprint *bp = f->bp;
	gint mid = f->d / 2;
	gint split = f->w / 2;
	gint gw = (bp->garage && f->w >= 11) ? 5 : 0;   /* the garage's width, at the west end */
	gint fl;

	for (fl = 0; fl < f->floors; fl++)
	{
		gint yb = f->gy + fl * f->fh;
		gint y = yb + 1;

		if (fl == 0)
		{
			/* the living room at the front, the kitchen and a bedroom behind */
			wall_v(f, yb, mid, gw + 1, f->w - 3, gw + (f->w - gw) / 2);
			/* (0.97, city3) the way between the two is where one comes in: it was
			 * a block further, and the wall ended in the living room's doorway */
			wall_u(f, yb, gw + split / 2 + split / 2, mid + 1, f->d - 2, city->climbs ? mid + 1 : mid + 2);
			city_fixture(f, gw + 1, y, f->d - 2, city->cabinet, 0, -1, bp->loot[1]);
			city_fixture(f, gw + 2, y, f->d - 2, city->cabinet, 0, -1, 0);
			city_fixture(f, gw + 3, y, f->d - 2, city->fridge, 0, -1, bp->loot[1]);
			put(f, gw + 2, y, mid + 2, city->table);
			city_fixture(f, gw + 1, y, 1, city->bookshelf, 0, 1, 0);
			put(f, gw + 2, y, 2, city->table);
			city_fixture(f, gw + 3, y, 2, city->chair, -1, 0, 0);
			/* (0.97, city3) where the back room is a block wide beside the stairs
			 * it is the way to them, and no place for a bed and a desk */
			if (!city->climbs || f->w - 3 > gw + split / 2 + split / 2 + 1)
			{
				city_fixture(f, f->w - 3, y, f->d - 2, city->bed, 0, -1, 0);
				city_fixture(f, f->w - 3, y, mid + 1, city->desk, 0, 1, bp->loot[2]);
			}
			city_fixture(f, gw + 2, y, 1, city->cabinet, 0, 1, bp->loot[0]);
			/* the garage: its door on the street, a locker at the back, a car */
			if (gw > 0)
			{
				gint k;

				wall_u(f, yb, gw, 1, f->d - 2, 2);
				for (k = 1; k < gw; k++)
				{
					city_fixture(f, k, y, 0, city->garage_door, 0, -1, 0);
					city_fixture(f, k, y + 1, 0, city->garage_door, 0, -1, 0);
				}
				city_fixture(f, 1, y, f->d - 2, city->locker, 0, -1, bp->loot[2]);
				if (city->climbs)
					city_fixture(f, 3, y, f->d - 2, city->toolbox, 0, -1, bp->loot[2]);
				else
					put(f, 3, y, f->d - 2, city->toolbox);
			}
		}
		else
		{
			/* upstairs: bedrooms */
			wall_u(f, yb, split, 1, f->d - 2, 2);
			city_fixture(f, 1, y, f->d - 2, city->bed, 0, -1, 0);
			city_fixture(f, split - 1, y, f->d - 2, city->desk, 0, -1, bp->loot[2]);
			/* (a bed is two long: beside the gap it stood in it, city3 has it one further) */
			city_fixture(f, split + (city->climbs ? 2 : 1), y, 1, city->bed, 0, 1, 0);
			city_fixture(f, split + (city->climbs ? 1 : 2), y, 1, city->cabinet, 0, 1, bp->loot[0]);
		}
	}
}

static void
layout_apartment(
	const Frame *f
){
	OwCity *city = f->city;
	const CityBlueprint *bp = f->bp;
	gint units = MAX(2, f->w / 6);
	gint fl;
	gint k;

	for (fl = 0; fl < f->floors; fl++)
	{
		gint yb = f->gy + fl * f->fh;
		gint y = yb + 1;

		/* a corridor along the front, units behind it */
		wall_v(f, yb, 2, 1, f->w - 3, -1);
		for (k = 0; k < units; k++)
		{
			gint a = 1 + (f->w - 2) * k / units;
			gint b = 1 + (f->w - 2) * (k + 1) / units - 1;
			gint way = -1;

			/* (0.97, city3) a flat whose door was cut away with the corner of
			 * the house is entered from the one beside it */
			if (k > 0 && city->climbs && f->shaped && f->d >= 10 &&
			    (!town_in_shape(f, fl, 1 + (f->w - 2) * (k - 1) / units + 1, 1) || !town_in_shape(f, fl, a + 1, 1)))
				way = 6;
			if (k > 0)
				wall_u(f, yb, a - 1 < 1 ? 1 : a, 3, f->d - 2, way);
			/* the unit's door off the corridor */
			put(f, a + 1, y, 2, LRG_VOXEL_AIR);
			put(f, a + 1, y + 1, 2, LRG_VOXEL_AIR);
			city_fixture(f, a + 1, y, 2, city->door, 0, -1, 0);
			city_fixture(f, a + 1, y + 1, 2, city->door, 0, -1, 0);
			if (b - a >= 2)
			{
				city_fixture(f, a + 1, y, f->d - 2, city->bed, 0, -1, 0);
				city_fixture(f, b, y, f->d - 2, city->cabinet, 0, -1, bp->loot[1]);
				city_fixture(f, b, y, 4, city->fridge, -1, 0, stocked(f, b, y, 4, 2, ((k + fl) & 1) != 0, bp->loot[1]));
				city_fixture(f, a + 1, y, 4, city->desk, 1, 0, bp->loot[0]);
			}
		}
	}
}

static void
layout_store(
	const Frame *f
){
	OwCity *city = f->city;
	const CityBlueprint *bp = f->bp;
	gint y = f->gy + 1;
	gint u;
	gint v;
	gint n = 0;

	/* (0.97, city3) what is not food stands in lockers and cupboards: a
	 * department store had its coats in fridges */
	guint16 cold = (city->climbs && bp->loot[1] != city_loot_index("grocery") && bp->loot[1] != city_loot_index("convenience") &&
	                bp->loot[1] != city_loot_index("pharmacy") && bp->loot[1] != city_loot_index("kitchen")) ? city->locker : city->fridge;
	gboolean goods = city->climbs && bp->loot[0] == city_loot_index("house");

	/* 1. aisles of shelves across the store, every third row */
	for (v = 4; v <= f->d - 4; v += 3)
		for (u = 2; u <= f->w - 3; u++)
		{
			guint16 shelf = (bp->shelves != LRG_VOXEL_AIR) ? bp->shelves : goods ? city->cabinet : ((v / 3) & 1) ? city->food_shelf : city->snack_shelf;

			if (u == f->w / 2)
				continue;   /* a gap down the middle */
			city_fixture(f, u, y, v, shelf, 0, -1, stocked(f, u, y, v, 3, (n++ % 3) == 0, bp->loot[0]));
			if (f->fh >= 4 && bp->shelves == LRG_VOXEL_AIR)
				city_fixture(f, u, y + 1, v, shelf, 0, -1, 0);
		}
	/* 2. fridges along the back wall */
	for (u = 1; u <= f->w - 2; u++)
		city_fixture(f, u, y, f->d - 2, cold, 0, -1, stocked(f, u, y, f->d - 2, 3, (u % 3) == 1, bp->loot[1]));
	/* 3. the checkout by the door, a freezer, a dumpster out the back */
	city_fixture(f, 2, y, 2, city->checkout, 1, 0, bp->loot[0]);
	if (f->w >= 12)
		city_fixture(f, f->w - 3, y, 2, city->checkout, -1, 0, 0);
	put(f, 1, y, 2, LRG_VOXEL_AIR);
	if (f->d >= 12)
		put(f, f->w - 2, y, f->d / 2, city->freezer);
	city_fixture(f, f->w / 2 + 2, y, f->d, city->dumpster, 0, 1, bp->loot[2]);
	/* 4. an awning over the shop front */
	for (u = 0; u < f->w; u++)
		put(f, u, f->gy + 3, -1, city->awning);
}

static void
layout_gun_shop(
	const Frame *f
){
	OwCity *city = f->city;
	const CityBlueprint *bp = f->bp;
	gint y = f->gy + 1;
	gint v;
	gint u;

	/* racks down both side walls, a counter across, lockers behind it */
	for (v = 2; v <= f->d - 5; v++)
	{
		city_fixture(f, 1, y, v, city->gun_rack, 1, 0, stocked(f, 1, y, v, 2, (v & 1) != 0, bp->loot[0]));
		city_fixture(f, f->w - 2, y, v, city->gun_rack, -1, 0, stocked(f, f->w - 2, y, v, 2, (v & 1) == 0, bp->loot[0]));
	}
	for (u = 2; u <= f->w - 3; u++)
		if (u != f->w / 2)
			city_fixture(f, u, y, f->d - 4, city->checkout, 0, -1, 0);
	for (u = 1; u <= f->w - 2; u++)
		city_fixture(f, u, y, f->d - 2, city->locker, 0, -1, stocked(f, u, y, f->d - 2, 2, (u & 1) != 0, bp->loot[1]));
	city_fixture(f, f->w / 2 + 1, y, f->d, city->dumpster, 0, 1, bp->loot[2]);
}

static void
layout_office(
	const Frame *f
){
	OwCity *city = f->city;
	const CityBlueprint *bp = f->bp;
	gint fl;
	gint u;
	gint v;

	for (fl = 0; fl < f->floors; fl++)
	{
		gint yb = f->gy + fl * f->fh;
		gint y = yb + 1;

		if (fl == 0)
		{
			/* the lobby: a desk facing the door */
			for (u = f->w / 2 - 2; u <= f->w / 2 + 2; u++)
				city_fixture(f, u, y, 4, city->checkout, 0, -1, (u == f->w / 2) ? bp->loot[0] : 0);
			city_fixture(f, 1, y, f->d - 2, city->locker, 0, -1, bp->loot[2]);
			continue;
		}
		/* desks in rows, lockers along the back */
		for (u = 2; u <= f->w - 4; u += 3)
			for (v = 2; v <= f->d - 4; v += 3)
			{
				city_fixture(f, u, y, v, city->desk, 0, -1, stocked(f, u, y, v, 4, ((u + v + fl) % 4) == 0, bp->loot[0]));
				city_fixture(f, u, y, v + 1, city->chair, 0, -1, 0);
			}
		for (u = 1; u <= f->w - 4; u += 2)
			city_fixture(f, u, y, f->d - 2, city->locker, 0, -1, stocked(f, u, y, f->d - 2, 3, (u + fl) % 3 == 0, bp->loot[1]));
	}
}

/* an abandoned car: four long, two wide, tyres at the corners, a trunk at the back */
void
city_draw_car(
	OwChunk *c,
	OwCity  *city,
	gint     x,
	gint     y,
	gint     z,
	gboolean along_x,
	guint32  h
){
	guint16 body = (h & 1u) ? city->car_red : city->car_rust;
	gint i;
	gint j;

	if (body == LRG_VOXEL_AIR)
		return;
	for (i = 0; i < 4; i++)
		for (j = 0; j < 2; j++)
		{
			gint px = along_x ? x + i : x + j;
			gint pz = along_x ? z + j : z + i;
			gboolean end = i == 0 || i == 3;

			ow_set(c, px, y, pz, end ? city->tyre : body);
			if (end)
				ow_set(c, px, y + 1, pz, (i == 3 && j == 0) ? city->trunk : body);
			else
				ow_set(c, px, y + 1, pz, city->glass);
			if (i == 3 && j == 0 && city->trunk != LRG_VOXEL_AIR)
				ow_set_state(c, px, y + 1, pz, city->trunk, city_loot_index("wreck"));
		}
}

static void
layout_garage(
	const Frame *f
){
	OwCity *city = f->city;
	const CityBlueprint *bp = f->bp;
	gint y = f->gy + 1;
	gint u;
	gint bay;

	/* bays of garage doors across the front, a car in the first */
	for (bay = 0; 2 + bay * 5 + 3 <= f->w - 1; bay++)
		for (u = 2 + bay * 5; u < 2 + bay * 5 + 3; u++)
		{
			gint k;

			for (k = 0; k < MIN(3, f->fh - 1); k++)
				city_fixture(f, u, y + k, 0, city->garage_door, 0, -1, 0);
		}
	{
		gint x;
		gint z;

		city_at(f, 2, 3, &x, &z);
		if (f->dirx != 0)
			city_draw_car(f->c, city, (f->dirx > 0) ? x : x - 1, y, z, TRUE, f->hash);
		else
			city_draw_car(f->c, city, x, y, (f->dirz > 0) ? z : z - 1, FALSE, f->hash);
	}
	for (u = 1; u <= f->w - 2; u += 2)
		city_fixture(f, u, y, f->d - 2, city->locker, 0, -1, stocked(f, u, y, f->d - 2, 2, (u % 4) == 1, bp->loot[0]));
	if (city->climbs)
		city_fixture(f, f->w - 2, y, f->d / 2, city->toolbox, -1, 0, bp->loot[0]);
	else
		put(f, f->w - 2, y, f->d / 2, city->toolbox);
	put(f, f->w - 3, y, f->d / 2, city->barrel);
	city_fixture(f, 1, y, f->d / 2, city->cabinet, 1, 0, bp->loot[1]);
}

static void
layout_warehouse(
	const Frame *f
){
	OwCity *city = f->city;
	const CityBlueprint *bp = f->bp;
	gint y = f->gy + 1;
	gint u;
	gint v;

	/* loading doors on the front, racks of pallets and barrels, lockers */
	for (u = 2; u < f->w - 2; u++)
		if ((u % 8) < 4)
		{
			gint k;

			for (k = 0; k < 4; k++)
				city_fixture(f, u, y + k, 0, city->garage_door, 0, -1, 0);
		}
	for (v = 4; v <= f->d - 4; v += 4)
		for (u = 3; u <= f->w - 4; u++)
		{
			if ((u % 7) == 0)
				continue;
			put(f, u, y, v, ((u + v) % 5 == 0) ? city->barrel : city->pallet);
			if ((u + v) % 3 == 0)
				city_fixture(f, u, y + 1, v, city->locker, 0, -1, stocked(f, u, y + 1, v, 2, (u + v) % 6 == 0, bp->loot[0]));
		}
	for (v = 2; v <= f->d - 3; v += 3)
		city_fixture(f, f->w - 2, y, v, city->locker, -1, 0, stocked(f, f->w - 2, y, v, 2, (v % 2) != 0, bp->loot[1]));
	city_fixture(f, 1, y, f->d - 2, city->cabinet, 0, -1, bp->loot[2]);
}

static void
layout_gas_station(
	const Frame *f
){
	OwCity *city = f->city;
	const CityBlueprint *bp = f->bp;
	gint shop_d = MIN(9, f->d - 6);
	Frame shop = *f;
	gint fore = f->d - shop_d;   /* the forecourt's depth */
	gint y = f->gy + 1;
	gint u;
	gint v;

	/* 1. the forecourt: paved, a canopy on four posts over two pump islands */
	for (u = 0; u < f->w; u++)
		for (v = 0; v < fore; v++)
			put(f, u, f->gy, v, city->parking);
	for (u = 1; u < f->w - 1; u++)
		for (v = 1; v < fore - 1; v++)
			put(f, u, f->gy + 5, v, city->concrete);
	{
		static const gint posts[4][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 1, 1 } };
		gint k;

		for (k = 0; k < 4; k++)
		{
			gint pu = posts[k][0] ? f->w - 3 : 2;
			gint pv = posts[k][1] ? fore - 2 : 1;
			gint yy;

			for (yy = y; yy < f->gy + 5; yy++)
				put(f, pu, yy, pv, city->lamp_post);
		}
	}
	for (u = f->w / 3; u < f->w; u += f->w / 3)
	{
		if (u >= f->w - 1)
			break;
		put(f, u, f->gy, fore / 2, city->concrete);
		city_fixture(f, u, y, fore / 2, city->fuel_pump, 0, -1, 0);
	}
	/* 2. the shop behind: a small store */
	shop.z0 = f->z0 + f->dirz * fore;
	shop.x0 = f->x0 + f->dirx * fore;
	shop.d = shop_d;
	if (shop.shaped)
		town_shell(&shop);
	else
		shell(&shop);
	layout_store(&shop);
	/* 3. the price sign on a pole by the road */
	for (u = 0; u < 5; u++)
		put(f, 0, y + u, 0, city->lamp_post);
	city_fixture(f, 0, y + 5, 0, bp->sign, 0, -1, 0);
	city_fixture(f, 0, y + 6, 0, bp->sign, 0, -1, 0);
}

static void
layout_police(
	const Frame *f
){
	OwCity *city = f->city;
	const CityBlueprint *bp = f->bp;
	gint y = f->gy + 1;
	gint u;
	gint v;

	layout_office(f);
	/* the armoury and the cells on the ground floor */
	for (v = 2; v < f->d - 3; v += 2)
		city_fixture(f, 1, y, v, city->gun_rack, 1, 0, stocked(f, 1, y, v, 2, v % 4 == 2, bp->loot[0]));
	for (u = f->w - 6; u <= f->w - 2; u++)
		put(f, u, y, f->d - 5, city->steel_railing);
	put(f, f->w - 4, y, f->d - 5, LRG_VOXEL_AIR);
	city_fixture(f, f->w - 3, y, f->d - 2, city->bed, 0, -1, 0);
	for (u = 2; u <= f->w - 8; u += 2)
		city_fixture(f, u, y, f->d - 2, city->locker, 0, -1, bp->loot[1]);
}

static void
layout_hospital(
	const Frame *f
){
	OwCity *city = f->city;
	const CityBlueprint *bp = f->bp;
	gint fl;
	gint u;

	for (fl = 0; fl < f->floors; fl++)
	{
		gint yb = f->gy + fl * f->fh;
		gint y = yb + 1;

		if (fl == 0)
		{
			for (u = f->w / 2 - 3; u <= f->w / 2 + 3; u++)
				city_fixture(f, u, y, 4, city->checkout, 0, -1, (u == f->w / 2) ? bp->loot[0] : 0);
		}
		/* wards: beds along the back, cabinets between */
		for (u = 1; u <= f->w - 4; u += 3)
		{
			city_fixture(f, u, y, f->d - 2, city->bed, 0, -1, 0);
			city_fixture(f, u + 1, y, f->d - 2, city->locker, 0, -1, stocked(f, u + 1, y, f->d - 2, 2, ((u + fl) % 2) != 0, bp->loot[0]));
		}
		for (u = 2; u <= f->w - 4; u += 4)
			city_fixture(f, u, y, 1 + (fl > 0), city->cabinet, 0, 1, stocked(f, u, y, 1 + (fl > 0), 3, (u + fl) % 3 == 0, bp->loot[1]));
	}
}

static void
layout_restaurant(
	const Frame *f
){
	OwCity *city = f->city;
	const CityBlueprint *bp = f->bp;
	gint y = f->gy + 1;
	gint mid = f->d / 2 + 1;
	gint u;
	gint v;

	/* tables and chairs at the front, a counter, the kitchen behind */
	for (u = 2; u <= f->w - 3; u += 3)
		for (v = 2; v < mid - 1; v += 3)
		{
			put(f, u, y, v, city->table);
			city_fixture(f, u - 1, y, v, city->chair, 1, 0, 0);
			city_fixture(f, u + 1, y, v, city->chair, -1, 0, 0);
		}
	for (u = 1; u <= f->w - 2; u++)
		if (u != 2)
			city_fixture(f, u, y, mid, city->checkout, 0, -1, (u == f->w / 2) ? bp->loot[0] : 0);
	for (u = 1; u <= f->w - 2; u++)
		city_fixture(f, u, y, f->d - 2, ((u % 3) == 0) ? city->fridge : city->cabinet, 0, -1, stocked(f, u, y, f->d - 2, 2, (u % 2) == 0, bp->loot[1]));
	put(f, f->w - 2, y, mid + 2, city->freezer);
	city_fixture(f, f->w / 2, y, f->d, city->dumpster, 0, 1, bp->loot[2]);
	for (u = 0; u < f->w; u++)
		put(f, u, f->gy + 3, -1, city->awning);
}

static void
layout_barn(
	const Frame *f
){
	OwCity *city = f->city;
	const CityBlueprint *bp = f->bp;
	gint y = f->gy + 1;
	gint u;
	gint v;
	gint k;

	/* a wide door, hay stacked along the sides, a feed locker */
	for (u = f->w / 2 - 1; u <= f->w / 2 + 1; u++)
		for (k = 0; k < MIN(4, f->fh - 1); k++)
			put(f, u, y + k, 0, LRG_VOXEL_AIR);
	for (v = 2; v <= f->d - 2; v++)
		for (k = 0; k < 2 + (gint)((v + f->hash) % 2u); k++)
		{
			put(f, 1, y + k, v, city->hay);
			if (v > f->d / 2)
				put(f, f->w - 2, y + k, v, city->hay);
		}
	city_fixture(f, f->w - 2, y, 2, city->locker, -1, 0, bp->loot[0]);
	put(f, f->w - 2, y, 3, city->barrel);
}

static void
layout_church(
	const Frame *f
){
	OwCity *city = f->city;
	const CityBlueprint *bp = f->bp;
	gint y = f->gy + 1;
	gint u;
	gint v;

	/* pews in two rows down an aisle, an altar at the back */
	for (v = 2; v <= f->d - 5; v += 2)
		for (u = 1; u <= f->w - 2; u++)
			if (u != f->w / 2)
				city_fixture(f, u, y, v, city->bench, 0, -1, 0);
	put(f, f->w / 2, y, f->d - 3, city->table);
	city_fixture(f, f->w / 2 - 1, y, f->d - 2, city->cabinet, 0, -1, bp->loot[0]);
}

/* a row of small shops under one roof, each with its own door */
static void
layout_strip_mall(
	const Frame *f
){
	OwCity *city = f->city;
	const CityBlueprint *bp = f->bp;
	gint units = MAX(2, f->w / 9);
	gint y = f->gy + 1;
	gint k;
	gint u;
	gint v;

	/* (0.97, city3) the house's own front door, in the middle, is shop window
	 * here: the wall between two shops may end right behind it */
	if (city->climbs)
		for (u = f->w / 2 - 1; u <= f->w / 2; u++)
			for (v = 0; v < 2; v++)
				put(f, u, y + v, 0, bp->window);
	for (k = 0; k < units; k++)
	{
		gint a = (f->w - 1) * k / units;
		gint b = (f->w - 1) * (k + 1) / units;
		gint mid = (a + b) / 2;
		guint kind = (guint)((f->hash >> (k * 3)) % 4u);
		/* (0.97, city3) tools in the lockers and cupboards, food on the food
		 * shelves and in the fridges: it was all mixed up */
		guint shelved = city->climbs ? ((kind == 0) ? 1u : 0u) : kind % 3u;
		guint back = city->climbs ? ((kind & 1u) ? 0u : 1u) : 1u;

		if (k > 0)
			wall_u(f, f->gy, a, 1, f->d - 2, f->d - 3);
		city_fixture(f, mid, y, 0, city->door, 0, -1, 0);
		city_fixture(f, mid, y + 1, 0, city->door, 0, -1, 0);
		city_fixture(f, a + 2, y, 2, city->checkout, 1, 0, bp->loot[0]);
		for (v = 4; v <= f->d - 4; v += 3)
			for (u = a + 2; u <= b - 2; u++)
				if (u != mid)
					city_fixture(f, u, y, v, (kind == 0) ? city->locker : (kind == 1) ? city->food_shelf : (kind == 2) ? city->desk
					             : city->snack_shelf, 0, -1, stocked(f, u, y, v, 3, (u + v) % 3 == 0, bp->loot[shelved]));
		for (u = a + 2; u <= b - 2; u += 2)
			city_fixture(f, u, y, f->d - 2, (kind & 1u) ? city->fridge : city->cabinet, 0, -1, stocked(f, u, y, f->d - 2, 2, u % 4 == 0, bp->loot[back]));
		for (v = -1; v >= -3; v--)
			put(f, mid, f->gy, v, city->concrete);
	}
	for (u = 0; u < f->w; u++)
		put(f, u, f->gy + 3, -1, city->awning);
}

/*
 * layout_car_park:
 *
 * A multi-storey car park (0.67): open decks on columns with a parapet
 * round each, a ramp up the west side from deck to deck (a block's rise
 * for every two along, so a car climbs it), and what was left parked.
 */
static void
layout_car_park(
	const Frame *f
){
	OwCity *city = f->city;
	gint fl;
	gint u;
	gint v;
	gint y;

	for (fl = 0; fl <= f->floors; fl++)
	{
		gint yb = f->gy + fl * f->fh;

		for (u = 0; u < f->w; u++)
			for (v = 0; v < f->d; v++)
			{
				gboolean rim = u == 0 || v == 0 || u == f->w - 1 || v == f->d - 1;
				gboolean gate = fl == 0 && v == 0 && u >= f->w / 2 - 3 && u <= f->w / 2 + 3;
				gboolean column = (u % 7) == 0 && (v % 7) == 0;
				gint x;
				gint z;

				city_at(f, u, v, &x, &z);
				ow_set(f->c, x, yb, z, (!rim && (u % 4) == 0 && (v % 14) < 5) ? city->line_white_ns : fl == 0 ? city->parking : city->concrete);
				for (y = yb + 1; y < yb + f->fh; y++)
					ow_set(f->c, x, y, z, (fl < f->floors && column && !gate) ? city->concrete : LRG_VOXEL_AIR);
				if (rim && !gate)
					ow_set(f->c, x, yb + 1, z, city->concrete);
				if (!rim && !column && fl < f->floors && (u % 6) == 3 && (v % 6) == 3)
					ow_set(f->c, x, yb + f->fh - 1, z, city->ceiling_light);
			}
	}
	/* the ramps, three wide along the west side, turning back on every deck */
	for (fl = 0; fl < f->floors; fl++)
	{
		gint yb = f->gy + fl * f->fh;
		gint k;

		for (k = 0; k < 2 * f->fh && 3 + k < f->d - 2; k++)
			for (u = 1; u <= 3; u++)
			{
				gint rv = (fl & 1) ? f->d - 3 - k : 2 + k;
				gint rise = (k + 1) / 2;
				gint x;
				gint z;

				city_at(f, u, rv, &x, &z);
				for (y = yb + 1; y <= yb + rise; y++)
					ow_set(f->c, x, y, z, city->concrete);
				for (y = yb + rise + 1; y <= yb + MAX(f->fh, rise + 3); y++)
					ow_set(f->c, x, y, z, LRG_VOXEL_AIR);
			}
		/* cars in the bays */
		for (u = 9; u + 2 < f->w - 1; u += 4)
			for (v = 1; v + 4 < f->d; v += 14)
			{
				guint32 h = ow_hash(u + fl * 131, 0xca5, v, f->hash);
				gint x;
				gint z;
				gint x2;
				gint z2;

				if (h % 5u > 1u)
					continue;
				city_at(f, u, v, &x, &z);
				city_at(f, u + 1, v + 3, &x2, &z2);
				city_draw_car(f->c, city, MIN(x, x2), yb + 1, MIN(z, z2), f->dirx != 0, h);
			}
	}
}

/* a farm's field: rows of ripe wheat on farmland behind the house, fenced */
static void
draw_field(
	OwChunk       *c,
	OwCity        *city,
	const CityLot *lot,
	gint           v0
){
	gint x;
	gint z;

	for (x = lot->x0 + 1; x <= lot->x1 - 1; x++)
		for (z = lot->z0 + 1; z <= lot->z1 - 1; z++)
		{
			gint v = (lot->dirx > 0) ? x - lot->x0 : (lot->dirx < 0) ? lot->x1 - x : (lot->dirz > 0) ? z - lot->z0 : lot->z1 - z;

			if (v < v0)
				continue;
			if (x == lot->x0 + 1 || x == lot->x1 - 1 || v == v0 || z == lot->z0 + 1 || z == lot->z1 - 1)
			{
				ow_set(c, x, lot->ground + 1, z, city->fence);
				continue;
			}
			ow_set(c, x, lot->ground, z, ((x - lot->x0) % 4 == 0) ? LRG_VOXEL_AIR : city->farmland);
			if ((x - lot->x0) % 4 == 0)
				ow_set(c, x, lot->ground, z, city->dirt);
			else
				ow_set(c, x, lot->ground + 1, z, city->wheat);
		}
}

/*
 * city_lot_frame:
 * @city: the recipe
 * @lot: a lot
 * @b: the blueprint standing on it
 * @f: (out): the building's frame (no chunk set)
 * @out_side: (out): how far along the frontage it begins
 * @out_setback: (out): how far back from the street
 *
 * A building's size, floors and place on its lot.
 */
void
city_lot_frame(
	OwCity        *city,
	const CityLot *lot,
	gint           b,
	Frame         *f,
	gint          *out_side,
	gint          *out_setback
){
	const CityBlueprint *bp = &city->bp[b];
	gint lw = (lot->dirx != 0) ? lot->z1 - lot->z0 + 1 : lot->x1 - lot->x0 + 1;
	gint ld = (lot->dirx != 0) ? lot->x1 - lot->x0 + 1 : lot->z1 - lot->z0 + 1;
	guint32 h = lot->hash;
	gint setback;
	gint side = 0;

	memset(f, 0, sizeof *f);
	f->city = city;
	f->bp = bp;
	f->hash = h;
	f->w = bp->min_w + (gint)((h >> 4) % (guint)(MAX(1, MIN(bp->max_w, lw - 2) - bp->min_w + 1)));
	f->d = bp->min_d + (gint)((h >> 9) % (guint)(MAX(1, MIN(bp->max_d, ld - 2) - bp->min_d + 1)));
	f->floors = bp->min_floors + (gint)((h >> 14) % (guint)(bp->max_floors - bp->min_floors + 1));
	f->fh = bp->floor_h;
	f->wall = bp->walls[(h >> 19) % bp->n_walls];
	f->dirz = lot->dirz;
	f->gy = lot->ground;
	if (bp->drawn != NULL)
	{
		f->w = bp->drawn->size[0];
		f->d = bp->drawn->size[2];
	}
	setback = (lot->zone == ZONE_SUBURB || lot->zone == ZONE_VILLAGE || lot->zone == ZONE_FARM)
	          ? CLAMP((ld - f->d) / 2, 1, 5) : 1;
	if (lot->zone == ZONE_FARM)
		setback = 2;
	f->x0 = lot->x0 + (lw - f->w) / 2;
	f->z0 = (lot->dirz > 0) ? lot->z0 + setback : lot->z1 - setback;
	if (city->organic)
	{
		/* city2: anywhere along its frontage, further back or nearer the street
		 * than next door, and town houses wall to wall */
		side = (lot->zone == ZONE_DOWNTOWN) ? 0 : (gint)((h >> 23) % (guint)MAX(1, lw - f->w - 1)) + 1;

		if (lot->zone == ZONE_DOWNTOWN || lot->zone == ZONE_COMMERCIAL || lot->zone == ZONE_INDUSTRIAL)
		{
			/* shops and works use the lot they pay for: the upper third of what fits */
			gint mw = MIN(bp->max_w, lw - 2);
			gint md = MIN(bp->max_d, ld - 2);

			f->w = mw - (gint)((h >> 4) % (guint)MAX(1, (mw - bp->min_w) / 3 + 1));
			f->d = md - (gint)((h >> 9) % (guint)MAX(1, (md - bp->min_d) / 3 + 1));
			side = (gint)((h >> 23) % (guint)MAX(1, lw - f->w - 1)) + 1;
		}
		if (lot->zone == ZONE_DOWNTOWN)
		{
			f->w = MIN(lw, bp->max_w);
			side = (lw - f->w) / 2;
			setback = 0;
		}
		else if (setback > 1 || lot->zone == ZONE_SUBURB || lot->zone == ZONE_VILLAGE)
			setback = CLAMP(1 + (gint)((h >> 27) % 6u), 1, MAX(1, ld - f->d - 1));
		if (lot->zone == ZONE_FARM)
		{
			side = (lw - f->w) / 2;
			setback = 2;
		}
		f->dirx = lot->dirx;
		f->x0 = (lot->dirx == 0) ? lot->x0 + side : (lot->dirx > 0) ? lot->x0 + setback : lot->x1 - setback;
		f->z0 = (lot->dirx != 0) ? lot->z0 + side : (lot->dirz > 0) ? lot->z0 + setback : lot->z1 - setback;
		if (bp->drawn != NULL)
			f->shaped = FALSE;
		else if (bp->layout == LAYOUT_GAS_STATION || bp->layout == LAYOUT_BARN || bp->layout == LAYOUT_CHURCH)
			f->shaped = TRUE;
		else
		{
			town_frame_shape(f);
			town_cellar_plan(f);
		}
	}
	*out_side = side;
	*out_setback = setback;
}

/*
 * draw_lot:
 *
 * A lot's ground and its building: the blueprint by weight, its size and
 * floors by hash, set back from the street (yards in front of homes).
 */
void
city_draw_lot(
	OwChunk       *c,
	const CityLot *lot
){
	OwCity *city = c->ow->city;
	gint lw = (lot->dirx != 0) ? lot->z1 - lot->z0 + 1 : lot->x1 - lot->x0 + 1;
	gint ld = (lot->dirx != 0) ? lot->x1 - lot->x0 + 1 : lot->z1 - lot->z0 + 1;
	gint b = (lot->forced > 0) ? lot->forced - 1 : lot->yard ? -1 : city_pick_blueprint(city, lot);
	const CityBlueprint *bp;
	Frame f;
	gint setback;
	gint side;
	gint top;

	if (lot->x1 + 4 < c->x0 || lot->x0 - 4 >= c->x0 + CRAFT_CHUNK_SIZE ||
	    lot->z1 + 4 < c->z0 || lot->z0 - 4 >= c->z0 + CRAFT_CHUNK_SIZE)
		return;

	/* 1. the ground: paved for shops and industry, lawns for homes
	 * (city2 lays it block by block) */
	if ((!city->organic || lot->zone == ZONE_CROSSROADS) && (lot->zone == ZONE_DOWNTOWN || lot->zone == ZONE_COMMERCIAL || lot->zone == ZONE_INDUSTRIAL ||
	    lot->zone == ZONE_CROSSROADS || lot->zone == ZONE_COMPOUND))
	{
		gint x;
		gint z;

		for (x = lot->x0; x <= lot->x1; x++)
			for (z = lot->z0; z <= lot->z1; z++)
				ow_set(c, x, lot->ground, z, (lot->zone == ZONE_INDUSTRIAL || lot->zone == ZONE_COMPOUND) ? city->cracked : city->parking);
	}
	if (b < 0)
	{
		if (city->organic)
			town_empty_lot(c, lot);
		return;
	}
	bp = &city->bp[b];

	/* 2. the building's size, floors and place */
	city_lot_frame(city, lot, b, &f, &side, &setback);
	f.c = c;
	if (city->organic)
		town_lot_ground(&f, lot, lw, ld, side, setback);
	top = f.gy + f.floors * f.fh + ((bp->gable || bp->hip) ? MIN(f.w, f.d) / 2 + f.d / 2 + 2 : city->organic ? 12 : 2);
	if (lot->zone == ZONE_FARM)
		draw_field(c, city, lot, setback + f.d + 2);
	if (bp->drawn != NULL)
		top = f.gy + bp->drawn->size[1];
	if (!frame_touches(&f, top))
		return;
	/* (0.81) drawn block by block: a mod's, or one made in lrgeditor */
	if (bp->drawn != NULL)
	{
		city_draw_building(&f, bp->drawn);
		return;
	}

	/* 3. the shell and the layout */
	if (bp->layout == LAYOUT_CAR_PARK)
	{
		layout_car_park(&f);
		return;
	}
	if (bp->layout != LAYOUT_GAS_STATION && f.shaped)
		town_shell(&f);
	else if (bp->layout != LAYOUT_GAS_STATION)
		shell(&f);
	switch (bp->layout)
	{
	case LAYOUT_HOUSE:       layout_house(&f); break;
	case LAYOUT_APARTMENT:   layout_apartment(&f); break;
	case LAYOUT_STORE:       layout_store(&f); break;
	case LAYOUT_GUN_SHOP:    layout_gun_shop(&f); break;
	case LAYOUT_OFFICE:      layout_office(&f); break;
	case LAYOUT_WAREHOUSE:   layout_warehouse(&f); break;
	case LAYOUT_GAS_STATION: layout_gas_station(&f); break;
	case LAYOUT_POLICE:      layout_police(&f); break;
	case LAYOUT_HOSPITAL:    layout_hospital(&f); break;
	case LAYOUT_RESTAURANT:  layout_restaurant(&f); break;
	case LAYOUT_GARAGE:      layout_garage(&f); break;
	case LAYOUT_BARN:        layout_barn(&f); break;
	case LAYOUT_CHURCH:      layout_church(&f); break;
	case LAYOUT_STRIP_MALL:  layout_strip_mall(&f); break;
	default:                 break;
	}
	/* (0.97, city3) nothing stands right behind the front door, whatever the
	 * layout put there: one does not jump under a lintel, and a hospital with
	 * a cabinet in its door was shut */
	if (city->climbs && bp->layout != LAYOUT_GAS_STATION && bp->layout != LAYOUT_STRIP_MALL)
	{
		gint u;
		gint y;

		for (u = f.w / 2 - ((bp->storefront && f.w >= 12) ? 1 : 0); u <= f.w / 2; u++)
			for (y = f.gy + 1; y <= f.gy + 2; y++)
				put(&f, u, y, 1, LRG_VOXEL_AIR);
	}
	if (f.cellar)
		town_cellar(&f);
}

/* ========================================================================
 * drawing: streets, highways and railways
 * ======================================================================== */

/* the street surface at (dx, dz) from a settlement's centre; air when not a street */
static guint16
street_block(
	OwCity         *city,
	const CityCell *cell,
	gint            dx,
	gint            dz,
	gboolean       *sidewalk_edge
){
	gint P = cell->pitch;
	gint ox = ((dx % P) + P) % P;
	gint oz = ((dz % P) + P) % P;
	gint ax = MIN(ox, P - ox);   /* distance to the nearest north-south street's middle */
	gint az = MIN(oz, P - oz);   /* … the nearest east-west street's */
	gboolean busy = cell->cls == CITY_TOWN || cell->cls == CITY_METRO;

	*sidewalk_edge = FALSE;
	if (ABS(dx) > cell->half + STREET_HALF || ABS(dz) > cell->half + STREET_HALF)
		return LRG_VOXEL_AIR;
	if (ax <= 3 || az <= 3)
	{
		/* crosswalks where a street meets a crossing (in towns and cities): the
		 * stripes run with the traffic; the tiles' paint runs east-west unless
		 * the block's name ends in _ns (or the crosswalk, _ew) */
		if (busy && ax <= 3 && (az == 4 || az == 5))
			return city->crosswalk;
		if (busy && az <= 3 && (ax == 4 || ax == 5))
			return city->crosswalk_ew;
		/* the middle line: yellow on the avenues through the centre, white dashes else */
		if (ax == 0 && az > 5)
			return (dx == 0) ? city->line_yellow_ns : city->line_white_ns;
		if (az == 0 && ax > 5)
			return (dz == 0) ? city->line_yellow : city->line_white;
		return city->asphalt;
	}
	if (ax <= STREET_HALF || az <= STREET_HALF)
	{
		*sidewalk_edge = ax == STREET_HALF || az == STREET_HALF;
		return city->sidewalk;
	}
	return LRG_VOXEL_AIR;
}

/* the street furniture on a sidewalk's outer edge: lights, hydrants, mailboxes, signals */
static void
street_furniture(
	OwChunk        *c,
	OwCity         *city,
	const CityCell *cell,
	gint            x,
	gint            z,
	gint            y
){
	gint dx = x - cell->cx;
	gint dz = z - cell->cz;
	gint P = cell->pitch;
	gint ox = ((dx % P) + P) % P;
	gint oz = ((dz % P) + P) % P;
	gint ax = MIN(ox, P - ox);
	gint az = MIN(oz, P - oz);
	guint32 h = ow_hash(x, 0x57f, z, c->ow->seed ^ 0x57f0u);

	/* a compound has floodlit walls, not street furniture */
	if (cell->cls == CITY_COMPOUND)
		return;
	/* the corners of a crossing: traffic lights in town, stop signs in villages */
	if (ax == STREET_HALF && az == STREET_HALF)
	{
		guint16 id = (cell->cls == CITY_TOWN || cell->cls == CITY_METRO) ? city->traffic_light : city->stop_sign;
		gint fx = (ox < P / 2) ? -1 : 1;

		if (id != LRG_VOXEL_AIR)
			ow_set_state(c, x, y, z, id, city_faced(city, id, fx, 0, 0));
		return;
	}
	/* along a street: a light every 12, a hydrant or a mailbox now and then */
	if ((ax == STREET_HALF && (oz % 12) == 6) || (az == STREET_HALF && (ox % 12) == 6))
	{
		ow_set(c, x, y, z, city->lamp_post);
		ow_set(c, x, y + 1, z, city->lamp_post);
		ow_set(c, x, y + 2, z, city->street_light);
		return;
	}
	if ((ax == STREET_HALF || az == STREET_HALF) && (h % 41u) == 0)
		ow_set(c, x, y, z, city->hydrant);
	else if (cell->cls != CITY_METRO && (ax == STREET_HALF || az == STREET_HALF) && (h % 53u) == 1 && city->mailbox != LRG_VOXEL_AIR)
		ow_set_state(c, x, y, z, city->mailbox, city_faced(city, city->mailbox, (ax == STREET_HALF) ? (ox < P / 2 ? -1 : 1) : 0,
		                                               (az == STREET_HALF) ? (oz < P / 2 ? -1 : 1) : 0, 0));
}

/* wrecked cars on a settlement's streets: one now and then between two crossings */
static void
street_wrecks(
	OwChunk        *c,
	OwCity         *city,
	const CityCell *cell
){
	gint P = cell->pitch;
	gint n = cell->half / P;
	gint bi0 = ow_floor_div(c->x0 - cell->cx - 8, P);
	gint bi1 = ow_floor_div(c->x0 + CRAFT_CHUNK_SIZE - cell->cx + 8, P);
	gint bj0 = ow_floor_div(c->z0 - cell->cz - 8, P);
	gint bj1 = ow_floor_div(c->z0 + CRAFT_CHUNK_SIZE - cell->cz + 8, P);
	gint bi;
	gint bj;

	for (bi = MAX(bi0, -n); bi <= MIN(bi1, n); bi++)
		for (bj = MAX(bj0, -n); bj <= MIN(bj1, n); bj++)
		{
			guint32 h = ow_hash(cell->cx + bi, 0xca7, cell->cz + bj, c->ow->seed ^ 0xca70u);
			gint along;
			gint lane;

			if (ow_unit(h) >= city->wreck_chance)
				continue;
			along = STREET_HALF + 3 + (gint)((h >> 8) % (guint)MAX(1, P - 2 * STREET_HALF - 10));
			lane = (h & 0x10000u) ? 1 : -3;
			/* on the east-west street at the block's north edge, or the north-south one at its west */
			if ((h & 0x20000u) && bi < n)
				city_draw_car(c, city, cell->cx + bi * P + along, cell->base + 1, cell->cz + bj * P + lane, TRUE, h);
			else if (bj < n)
				city_draw_car(c, city, cell->cx + bi * P + lane, cell->base + 1, cell->cz + bj * P + along, FALSE, h);
		}
}

/*
 * settlement_wall:
 *
 * A village's palisade and a compound's wall, just outside the outer
 * sidewalks, open where the avenues (and the highways on them) go
 * through: a village's of logs and fence two high; a compound's concrete
 * four high with chain-link on top, a sandbag nest each side of every
 * gate and a tower at each corner with a floodlight.
 */
static void
settlement_wall(
	OwChunk        *c,
	OwCity         *city,
	const CityCell *cell,
	gint            x,
	gint            z
){
	gint dx = x - cell->cx;
	gint dz = z - cell->cz;
	gint e = MAX(ABS(dx), ABS(dz));
	gint y = cell->base;
	gint along = (ABS(dx) == e) ? dz : dx;   /* where along its side */
	gboolean corner = ABS(dx) >= cell->reach - 2 && ABS(dz) >= cell->reach - 2;
	gint k;

	if (cell->cls != CITY_VILLAGE && cell->cls != CITY_COMPOUND)
		return;
	/* a compound's corner towers: five across, eight high */
	if (cell->cls == CITY_COMPOUND && corner && e <= cell->reach + 2)
	{
		gboolean rim = ABS(dx) == cell->reach + 2 || ABS(dz) == cell->reach + 2 ||
		               ABS(dx) == cell->reach - 2 || ABS(dz) == cell->reach - 2;

		for (k = 1; k <= 8; k++)
			ow_set(c, x, y + k, z, (rim || k == 8) ? city->concrete : LRG_VOXEL_AIR);
		if (rim)
			ow_set(c, x, y + 9, z, city->sandbags);
		if (ABS(dx) == cell->reach && ABS(dz) == cell->reach)
			ow_set(c, x, y + 9, z, city->floodlight);
		/* a way in at the bottom, facing the yard */
		if ((ABS(dx) == cell->reach - 2 && ABS(dz) == cell->reach) || (ABS(dz) == cell->reach - 2 && ABS(dx) == cell->reach))
		{
			ow_set(c, x, y + 1, z, LRG_VOXEL_AIR);
			ow_set(c, x, y + 2, z, LRG_VOXEL_AIR);
		}
		return;
	}
	if (e != cell->reach)
		return;
	/* the gates, on the avenues */
	if (ABS(along) <= 4)
	{
		if (cell->cls == CITY_COMPOUND && ABS(along) == 4)
			for (k = 1; k <= 2; k++)
				ow_set(c, x, y + k, z, city->sandbags);
		return;
	}
	if (cell->cls == CITY_VILLAGE)
	{
		gboolean post = (along % 3) == 0;

		for (k = 1; k <= (post ? 3 : 2); k++)
			ow_set(c, x, y + k, z, post ? city->oak_log : city->fence);
		return;
	}
	for (k = 1; k <= 4; k++)
		ow_set(c, x, y + k, z, city->concrete);
	ow_set(c, x, y + 5, z, city->chain_link);
}

/*
 * craft_overworld_city_build:
 * @c: the chunk being made (its terrain filled and decorated)
 *
 * Draws this chunk's part of the roads, railways, lots and buildings.
 */
void
craft_overworld_city_build(
	OwChunk *c
){
	CraftOverworld *ow = c->ow;
	OwCity *city = ow->city;
	gint C = city->cell;
	CityCell cells[4];
	guint n_cells = 0;
	gint lx;
	gint lz;
	guint i;

	/* 0. the cells this chunk may touch (a chunk is far smaller than a cell) */
	{
		gint ci;
		gint cj;

		for (ci = city_round_div(c->x0, C); ci <= city_round_div(c->x0 + CRAFT_CHUNK_SIZE - 1, C); ci++)
			for (cj = city_round_div(c->z0, C); cj <= city_round_div(c->z0 + CRAFT_CHUNK_SIZE - 1, C); cj++)
				if (n_cells < G_N_ELEMENTS(cells))
					city_cell_info(ow, ci, cj, &cells[n_cells++]);
	}

	/* 1. surfaces column by column: streets, highways, railway beds */
	for (lx = 0; lx < CRAFT_CHUNK_SIZE; lx++)
		for (lz = 0; lz < CRAFT_CHUNK_SIZE; lz++)
		{
			gint x = c->x0 + lx;
			gint z = c->z0 + lz;
			gint ground = c->area->height[(lx + OW_MARGIN) * OW_AREA + (lz + OW_MARGIN)];
			const CityCell *cell = NULL;
			guint16 surface = LRG_VOXEL_AIR;
			gboolean edge = FALSE;
			gint dist;
			gint hh;
			gint line;
			gint bed;
			gboolean along_x;
			gint y;

			for (i = 0; i < n_cells; i++)
				if (cells[i].plan == NULL && cells[i].reach > 0 && MAX(ABS(x - cells[i].cx), ABS(z - cells[i].cz)) <= cells[i].reach + 2)
					cell = &cells[i];
			/* a settlement's streets */
			if (cell != NULL && cell->half > 0)
				surface = street_block(city, cell, x - cell->cx, z - cell->cz, &edge);
			/* a highway (also across a rural crossroads) */
			if (surface == LRG_VOXEL_AIR && city_highway_near(ow, x, z, &dist, &hh, &along_x) && dist <= HIGHWAY_HALF)
			{
				if (city->organic && ground < hh - 1)
				{
					/* over water (or a dip the ground keeps): a deck on piers with rails */
					gint on = along_x ? x : z;

					if (ground < ow->sea)
					{
						ow_set(c, x, hh, z, (dist == 0) ? (along_x ? city->line_yellow : city->line_yellow_ns)
						                    : (dist <= 4) ? city->asphalt : city->concrete);
						ow_set(c, x, hh - 1, z, city->concrete);
						for (y = hh + 1; y <= hh + 4; y++)
							ow_set(c, x, y, z, LRG_VOXEL_AIR);
						if (dist == HIGHWAY_HALF)
							ow_set(c, x, hh + 1, z, city->steel_railing);
						if ((((on % 12) + 12) % 12) < 2 && (dist == 3 || dist == 4))
							for (y = ground - 1; y < hh - 1; y++)
								ow_set(c, x, y, z, city->concrete);
						continue;
					}
				}
				surface = (dist == 0) ? (along_x ? city->line_yellow : city->line_yellow_ns)
				          : (dist <= 4) ? city->asphalt : city->gravel;
			}
			if (surface != LRG_VOXEL_AIR && ground >= c->y0 - 1 && ground < c->y0 + CRAFT_CHUNK_SIZE + 4)
			{
				ow_set(c, x, ground, z, surface);
				ow_set(c, x, ground - 1, z, city->gravel);
				for (y = ground + 1; y <= ground + 4; y++)
					ow_set(c, x, y, z, LRG_VOXEL_AIR);
				if (edge && cell != NULL)
					street_furniture(c, city, cell, x, z, ground + 1);
			}
			/* a village's palisade, a compound's wall */
			if (cell != NULL && cell->half > 0)
				settlement_wall(c, city, cell, x, z);
			/* (0.58) a village's market stall at the corner of its middle crossing:
			 * the server staffs it with a trader when a player comes */
			if (cell != NULL && cell->cls == CITY_VILLAGE && x == cell->cx + 6 && z == cell->cz + 6 && city->trade_stall != LRG_VOXEL_AIR)
				ow_set_state(c, x, cell->base + 1, z, city->trade_stall, city_faced(city, city->trade_stall, -1, 0, 0));


			/* a railway: a level bed; a tunnel through hills, a trestle over valleys */
			if (rail_near(ow, z, &line, &bed) && ABS(z - line) <= 3 &&
			    bed + 8 >= c->y0 && MIN(ground, bed) - 1 < c->y0 + CRAFT_CHUNK_SIZE)
			{
				gint dz = ABS(z - line);

				if (dz <= 2)
					ow_set(c, x, bed, z, city->ballast);
				for (y = bed + 1; y <= bed + 5; y++)
					ow_set(c, x, y, z, (dz == 3 && ground > bed + 5) ? city->stone_bricks : LRG_VOXEL_AIR);
				if (ground > bed + 5)
					ow_set(c, x, bed + 6, z, city->stone_bricks);
				/* over a valley: a trestle deck under the bed (the railway lays
				 * track on it), and trestle legs down to the ground every 8 */
				if (ground < bed - 1 && dz <= 1)
				{
					guint16 t = (city->trestle != LRG_VOXEL_AIR) ? city->trestle : city->stone_bricks;

					ow_set(c, x, bed - 1, z, t);
					if ((x % 8) == 0)
						for (y = ground + 1; y < bed - 1; y++)
							ow_set(c, x, y, z, t);
				}
			}
		}

	/* 2. lots and buildings */
	for (i = 0; i < n_cells; i++)
	{
		const CityCell *cell = &cells[i];
		CityLot lots[8] = { { 0 } };
		guint n;
		guint k;

		if (cell->plan != NULL)
		{
			town_draw(c, cell);
			continue;
		}
		if (cell->cls == CITY_RURAL)
		{
			n = crossroads_lots(ow, cell, lots, G_N_ELEMENTS(lots));
			for (k = 0; k < n; k++)
				city_draw_lot(c, &lots[k]);
			continue;
		}
		if (cell->half <= 0)
			continue;
		{
			gint P = cell->pitch;
			gint nb = cell->half / P;
			gint bi0 = MAX(ow_floor_div(c->x0 - cell->cx - 4, P), -nb);
			gint bi1 = MIN(ow_floor_div(c->x0 + CRAFT_CHUNK_SIZE - cell->cx + 4, P), nb - 1);
			gint bj0 = MAX(ow_floor_div(c->z0 - cell->cz - 4, P), -nb);
			gint bj1 = MIN(ow_floor_div(c->z0 + CRAFT_CHUNK_SIZE - cell->cz + 4, P), nb - 1);
			gint bi;
			gint bj;

			for (bi = bi0; bi <= bi1; bi++)
				for (bj = bj0; bj <= bj1; bj++)
				{
					n = lots_of_block(ow, cell, bi, bj, lots, G_N_ELEMENTS(lots));
					for (k = 0; k < n; k++)
						city_draw_lot(c, &lots[k]);
				}
		}
		street_wrecks(c, city, cell);
	}

	/* 3. farmsteads along rural highways (a lot is at most 28 across: look around) */
	if (city->organic)
	{
		/* they are beside both highways and those curve: ask at every eighth
		 * column in and round the chunk, and draw each farm found once */
		CityLot found[6];
		guint n_found = 0;
		gint px;
		gint pz;

		for (px = c->x0 - 8; px <= c->x0 + CRAFT_CHUNK_SIZE + 8; px += 8)
			for (pz = c->z0 - 8; pz <= c->z0 + CRAFT_CHUNK_SIZE + 8; pz += 8)
			{
				CityLot farm = { 0 };
				guint k;

				if (!farm_near(ow, px, pz, &farm))
					continue;
				for (k = 0; k < n_found; k++)
					if (found[k].x0 == farm.x0 && found[k].z0 == farm.z0)
						break;
				if (k == n_found && n_found < G_N_ELEMENTS(found))
				{
					found[n_found++] = farm;
					city_draw_lot(c, &farm);
				}
			}
	}
	else
	{
		gint S = city->farm_spacing;
		gint kx;

		for (kx = -1; kx <= 1; kx++)
		{
			CityLot farm = { 0 };
			gint px = c->x0 + CRAFT_CHUNK_SIZE / 2 + kx * S / 2;
			gint side;

			for (side = -1; side <= 1; side += 2)
			{
				gint pz = city_round_div(c->z0, C) * C + side * (HIGHWAY_HALF + 3 + FARM_LOT / 2);

				if (farm_near(ow, px, pz, &farm))
					city_draw_lot(c, &farm);
			}
		}
	}

	/* 4. an endless line, over all of it (0.75) */
	if (city->line != NULL)
		craft_overworld_line_build(c);
}

/* ========================================================================
 * queries
 * ======================================================================== */

/*
 * craft_overworld_city_describe:
 * @ow: the overworld (with a city)
 * @x: block X
 * @z: block Z
 *
 * What is at (@x, @z), for tests, the world map and /locate: the cell's
 * class, and "street", "highway", "railway", "lot:<zone>:<building>" or
 * "open".
 *
 * Returns: (transfer full): a description
 */
gchar *
craft_overworld_city_under(
	CraftOverworld *ow,
	gint            x,
	gint            y,
	gint            z
){
	CityCell cell;
	const gchar *what;

	city_cell_info(ow, city_round_div(x, ow->city->cell), city_round_div(z, ow->city->cell), &cell);
	what = town_under_describe(ow, &cell, x, y, z);
	if (what == NULL)
		return NULL;
	if (g_strcmp0(what, "basement") == 0)
	{
		g_autofree gchar *lot = town_describe(ow, &cell, x, z);

		/* "town basement:suburb:bungalow" */
		if (lot == NULL || !g_str_has_prefix(lot, "lot:") || g_str_has_suffix(lot, ":empty"))
			return NULL;
		return g_strdup_printf("%s basement:%s", class_names[cell.cls], lot + 4);
	}
	return g_strdup_printf("%s %s", class_names[cell.cls], what);
}

/*
 * craft_overworld_city_describe: (craft_world_generator_city_at())
 */
gchar *
craft_overworld_city_describe(
	CraftOverworld *ow,
	gint            x,
	gint            z
){
	OwCity *city = ow->city;
	CityCell cell;
	CityLot lots[8] = { { 0 } };
	CityLot farm = { 0 };
	gboolean edge;
	gint dist;
	gint hh;
	gint line;
	gint bed;
	gboolean along_x;
	guint n;
	guint k;

	if (city->line != NULL)
	{
		gchar *what = craft_overworld_line_describe(ow, x, z);

		if (what != NULL)
			return what;
	}
	city_cell_info(ow, city_round_div(x, city->cell), city_round_div(z, city->cell), &cell);
	if (cell.plan != NULL)
	{
		g_autofree gchar *what = town_describe(ow, &cell, x, z);

		if (what != NULL)
			return g_strdup_printf("%s %s", class_names[cell.cls], what);
	}
	else if (cell.half > 0 && street_block(city, &cell, x - cell.cx, z - cell.cz, &edge) != LRG_VOXEL_AIR)
		return g_strdup_printf("%s street", class_names[cell.cls]);
	if (city_highway_near(ow, x, z, &dist, &hh, &along_x) && dist <= HIGHWAY_HALF)
		return g_strdup_printf("%s highway", class_names[cell.cls]);
	if (rail_near(ow, z, &line, &bed) && ABS(z - line) <= 2)
		return g_strdup_printf("%s railway", class_names[cell.cls]);
	n = 0;
	if (cell.cls == CITY_RURAL)
		n = crossroads_lots(ow, &cell, lots, G_N_ELEMENTS(lots));
	else if (cell.plan == NULL && cell.half > 0 && ABS(x - cell.cx) <= cell.half && ABS(z - cell.cz) <= cell.half)
		n = lots_of_block(ow, &cell, ow_floor_div(x - cell.cx, cell.pitch), ow_floor_div(z - cell.cz, cell.pitch),
		                  lots, G_N_ELEMENTS(lots));
	if (farm_near(ow, x, z, &farm) && n < G_N_ELEMENTS(lots))
		lots[n++] = farm;
	for (k = 0; k < n; k++)
		if (x >= lots[k].x0 && x <= lots[k].x1 && z >= lots[k].z0 && z <= lots[k].z1)
		{
			gint b = city_pick_blueprint(city, &lots[k]);

			return g_strdup_printf("%s lot:%s:%s", class_names[cell.cls], zone_names[lots[k].zone],
			                       (b >= 0) ? city->bp[b].name : "empty");
		}
	return g_strdup_printf("%s open", class_names[cell.cls]);
}

/*
 * craft_overworld_city_rail_row:
 * @ow: the overworld (with a city)
 * @z: a block Z
 * @line_z: (out): the railway's middle
 * @bed_y: (out): its bed's height (track lies on top)
 *
 * Returns: whether the row of cells around @z has a railway
 */
gboolean
craft_overworld_city_rail_row(
	CraftOverworld *ow,
	gint            z,
	gint           *line_z,
	gint           *bed_y
){
	return rail_near(ow, z, line_z, bed_y);
}

/*
 * craft_overworld_city_cell_size:
 *
 * Returns: the cell size of the city recipe
 */
gint
craft_overworld_city_cell_size(
	CraftOverworld *ow
){
	return ow->city->cell;
}

/*
 * craft_overworld_city_settlement:
 * @ow: the overworld (with a city)
 * @x: block X
 * @z: block Z
 * @kind: (out): the cell's class name ("village", "compound", ...)
 * @cx: (out): its centre X
 * @cz: (out): its centre Z
 * @half: (out): how far its streets reach (0: none)
 * @base: (out): its ground height
 * @pitch: (out): its street spacing
 *
 * The settlement of the cell around (@x, @z), for the server's people.
 */
void
craft_overworld_city_settlement(
	CraftOverworld *ow,
	gint            x,
	gint            z,
	const gchar   **kind,
	gint           *cx,
	gint           *cz,
	gint           *half,
	gint           *base,
	gint           *pitch
){
	CityCell cell;

	city_cell_info(ow, city_round_div(x, ow->city->cell), city_round_div(z, ow->city->cell), &cell);
	*kind = class_names[cell.cls];
	*cx = cell.cx;
	*cz = cell.cz;
	*half = cell.half;
	*base = cell.base;
	*pitch = cell.pitch;
}
