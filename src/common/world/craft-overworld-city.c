/* craft-overworld-city.c - the city world generator: settlements, roads, railways and buildings
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The `city` kind (0.56) is overworld2's land with people's works on it.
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

#include "craft-overworld-private.h"

#include <math.h>
#include <string.h>

#define CITY_MAX_BLUEPRINTS  (64)
#define CITY_CACHE_MAX       (4096)
#define STREET_HALF          (5)     /* asphalt |d| <= 3, sidewalk 4..5 */
#define HIGHWAY_HALF         (6)     /* asphalt |d| <= 4, shoulder 5..6 */
#define SETTLE_BLEND         (40)
#define ROAD_BLEND           (24)
#define RURAL_REACH          (40)    /* a rural crossroads' level pad */
#define FARM_LOT             (28)    /* a farmstead's lot, square */

typedef enum
{
	CITY_WILD = 0,
	CITY_RURAL,
	CITY_VILLAGE,
	CITY_TOWN,
	CITY_METRO,
	CITY_COMPOUND,     /* (0.57) a walled base: barracks, an armoury, a garrison */
	CITY_N_CLASSES
} CityClass;

static const gchar *const class_names[CITY_N_CLASSES] = { "wilderness", "rural", "village", "town", "metro", "compound" };

typedef enum
{
	ZONE_NONE = 0,
	ZONE_DOWNTOWN,
	ZONE_COMMERCIAL,
	ZONE_SUBURB,
	ZONE_INDUSTRIAL,
	ZONE_VILLAGE,
	ZONE_CROSSROADS,
	ZONE_FARM,
	ZONE_COMPOUND,
	ZONE_N
} CityZone;

static const gchar *const zone_names[ZONE_N] = {
	"none", "downtown", "commercial", "suburb", "industrial", "village", "crossroads", "farm", "compound"
};

typedef enum
{
	LAYOUT_HOUSE = 0,
	LAYOUT_APARTMENT,
	LAYOUT_STORE,
	LAYOUT_GUN_SHOP,
	LAYOUT_OFFICE,
	LAYOUT_WAREHOUSE,
	LAYOUT_GAS_STATION,
	LAYOUT_POLICE,
	LAYOUT_HOSPITAL,
	LAYOUT_RESTAURANT,
	LAYOUT_GARAGE,
	LAYOUT_BARN,
	LAYOUT_CHURCH,
	LAYOUT_N
} CityLayout;

static const gchar *const layout_names[LAYOUT_N] = {
	"house", "apartment", "store", "gun_shop", "office", "warehouse", "gas_station",
	"police", "hospital", "restaurant", "garage", "barn", "church"
};

/* loot tables by name: their index is the low state byte the server reads
 * (OwLoot, and loot_names in src/server/craft-nature.c: the same order) */
static const gchar *const loot_table_names[] = {
	NULL, "dungeon", "mineshaft", "pyramid", "cabin", "derrick", "lab", "tower",
	"house", "kitchen", "bedroom", "grocery", "convenience", "pharmacy", "gun_shop", "hardware",
	"police", "hospital", "office", "warehouse", "gas_station", "garage", "wreck", "dumpster",
	"military", "restaurant", "farm"
};

typedef struct
{
	gchar     *name;
	CityLayout layout;
	guint      zones;          /* 1 << CityZone */
	gfloat     weight;
	gint       min_w, max_w, min_d, max_d;
	gint       min_floors, max_floors;
	gint       floor_h;
	guint16    walls[4];
	guint      n_walls;
	guint16    floor;
	guint16    inner;
	guint16    ceiling;
	guint16    window;
	guint16    roof;
	gboolean   gable;
	gboolean   storefront;
	gboolean   garage;
	guint16    sign;
	guint16    shelves;        /* (nullable) a store's shelf block instead of food/snack shelves */
	guint8     loot[3];
} CityBlueprint;

/*
 * OwCity:
 *
 * The city recipe and its block ids, and the cell cache.
 */
struct _OwCity
{
	LrgVoxelBlockRegistry *registry;   /* (owned) */
	gint           cell;
	gfloat         chance[CITY_N_CLASSES];
	gint           radius[CITY_N_CLASSES];
	gint           pitch[CITY_N_CLASSES];
	gfloat         rail_chance;
	gint           farm_spacing;
	gfloat         farm_chance;
	gfloat         wreck_chance;
	CityBlueprint  bp[CITY_MAX_BLUEPRINTS];
	guint          n_bp;

	/* blocks (air when the registry lacks one) */
	guint16        asphalt, line_yellow, line_white, crosswalk, sidewalk, kerb, gravel, parking, cracked;
	guint16        line_yellow_ns, line_white_ns, crosswalk_ew;   /* paint turned for north-south roads */
	guint16        concrete, grass, dirt, farmland, wheat, hay, fence;
	guint16        door, garage_door, glass, awning, ceiling_light;
	guint16        food_shelf, snack_shelf, fridge, freezer, checkout, cabinet, locker, gun_rack, desk, dumpster;
	guint16        bed, table, chair, bench, bookshelf, pallet, barrel, toolbox, fuel_pump, pole, lamp_post, street_light;
	guint16        traffic_light, stop_sign, hydrant, mailbox;
	guint16        car_red, car_rust, tyre, trunk;
	guint16        ballast, trestle, stone_bricks, steel_railing, planks_stairs;
	guint16        oak_log, sandbags, chain_link, floodlight;   /* (0.57) walls */
	guint16        trade_stall;                                  /* (0.58) a village's market */

	GMutex         lock;
	GHashTable    *cells;      /* gint64 key → CityCell */
};

/*
 * CityCell:
 *
 * A cell's settlement: where, how big, how high.
 */
typedef struct
{
	CityClass  cls;
	gint       ci;
	gint       cj;
	gint       cx;            /* centre */
	gint       cz;
	gint       half;          /* the street grid reaches |dx|, |dz| <= half (0: none) */
	gint       pitch;
	gint       reach;         /* level ground reaches |dx|, |dz| <= reach */
	gint       base;          /* ground height (the top block) */
	guint32    hash;
} CityCell;

/*
 * CityLot:
 *
 * A lot: its rectangle (inclusive), which way its front looks, its zone
 * and its hash.  `dirz` is the way into the lot from its street: +1 when
 * the street is to the north (smaller Z), -1 when to the south.
 */
typedef struct
{
	gint      x0, z0, x1, z1;
	gint      dirz;
	CityZone  zone;
	guint32   hash;
	gint      ground;
} CityLot;

/* a building's frame: local (u, v) to world; u along +X, v into the lot */
typedef struct
{
	OwChunk             *c;
	OwCity              *city;
	const CityBlueprint *bp;
	gint                 x0;       /* world X of u = 0 */
	gint                 z0;       /* world Z of v = 0 */
	gint                 dirz;
	gint                 w;
	gint                 d;
	gint                 gy;       /* the ground floor's slab */
	gint                 floors;
	gint                 fh;
	guint16              wall;
	guint32              hash;
} Frame;

/* ========================================================================
 * small helpers
 * ======================================================================== */

static gint
round_div(
	gint a,
	gint b
){
	return ow_floor_div(a + b / 2, b);
}

static gfloat
smooth(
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

static guint8
loot_index(
	const gchar *name
){
	guint i;

	for (i = 1; name != NULL && i < G_N_ELEMENTS(loot_table_names); i++)
		if (strcmp(name, loot_table_names[i]) == 0)
			return (guint8)i;
	return 0;
}

/* the state of a facing block whose front looks along (dx, dz), with a loot table */
static guint16
faced(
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
	bp->garage = yaml_mapping_has_member(m, "garage") && yaml_mapping_get_boolean_member(m, "garage");
	bp->sign = yaml_mapping_has_member(m, "sign") ? look(city->registry, yaml_mapping_get_string_member(m, "sign")) : LRG_VOXEL_AIR;
	bp->shelves = yaml_mapping_has_member(m, "shelves") ? look(city->registry, yaml_mapping_get_string_member(m, "shelves")) : LRG_VOXEL_AIR;
	seq = yaml_mapping_get_sequence_member(m, "loot");
	for (i = 0; i < 3; i++)
	{
		const gchar *name = (seq != NULL && i < yaml_sequence_get_length(seq)) ? yaml_sequence_get_string_element(seq, i)
		                    : (seq != NULL && yaml_sequence_get_length(seq) > 0) ? yaml_sequence_get_string_element(seq, 0) : NULL;

		bp->loot[i] = loot_index(name);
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
	city->registry = g_object_ref(registry);
	g_mutex_init(&city->lock);
	city->cells = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	lookup(city);

	/* 1. cells and classes */
	city->cell = yaml_mapping_has_member(top, "cell") ? CLAMP((gint)yaml_mapping_get_int_member(top, "cell"), 256, 8192) : 1024;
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
	g_mutex_unlock(&city->lock);
}

/* ========================================================================
 * cells
 * ======================================================================== */

/*
 * A worker thread's own few cells: every column asks for its cell (and its
 * neighbours, for highways) several times, and taking the shared cache's
 * lock for each made every generating thread wait on the others.  A thread
 * keeps the last CELL_LOCAL cells it looked up, tagged with the recipe and
 * the seed they were for, and only goes to the shared cache on a miss.
 */
#define CELL_LOCAL (16)

typedef struct
{
	gconstpointer city;
	guint32       seed;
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

	if (l == NULL || l->city != ow->city || l->seed != ow->seed)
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
	if (l->city != ow->city || l->seed != ow->seed)
	{
		memset(l, 0, sizeof *l);
		l->city = ow->city;
		l->seed = ow->seed;
	}
	l->cells[l->next] = *cell;
	l->used[l->next] = TRUE;
	l->next = (l->next + 1) % CELL_LOCAL;
}

static void
cell_info(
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

	/* 2. the ground: the natural height at the centre; deep water is no place for one */
	natural = craft_overworld_natural_height(ow, out->cx, out->cz);
	if (natural < ow->sea - 4 && !(ci == 0 && cj == 0))
		out->cls = CITY_WILD;
	out->base = CLAMP(natural, ow->sea + 1, ow->sea + 56);
	out->pitch = (out->cls >= CITY_VILLAGE) ? city->pitch[out->cls] : 44;
	out->half = (out->cls >= CITY_VILLAGE) ? city->radius[out->cls] : 0;
	if (out->cls >= CITY_VILLAGE && out->half < out->pitch)
		out->half = out->pitch;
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
	CraftOverworld *ow,
	const CityCell *a,
	const CityCell *b,
	gint            along   /* blocks from A's centre */
){
	gint from = a->reach;
	gint to = ow->city->cell - b->reach;
	gfloat s;

	if (to <= from)
		return a->base;
	s = smooth((gfloat)(along - from) / (gfloat)(to - from));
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
static gboolean
highway_near(
	CraftOverworld *ow,
	gint            x,
	gint            z,
	gint           *dist,
	gint           *height,
	gboolean       *along_x
){
	OwCity *city = ow->city;
	gint C = city->cell;
	gint row = round_div(z, C);
	gint col = round_div(x, C);
	gint dz = ABS(z - row * C);
	gint dx = ABS(x - col * C);
	gboolean found = FALSE;
	CityCell a;
	CityCell b;

	*dist = G_MAXINT;
	/* east-west: between columns k and k + 1 on this row */
	{
		gint k = ow_floor_div(x, C);

		cell_info(ow, k, row, &a);
		cell_info(ow, k + 1, row, &b);
		if (a.cls != CITY_WILD && b.cls != CITY_WILD)
		{
			*dist = dz;
			*height = road_height(ow, &a, &b, x - k * C);
			*along_x = TRUE;
			found = TRUE;
		}
	}
	/* north-south: between rows k and k + 1 on this column */
	if (dx < *dist)
	{
		gint k = ow_floor_div(z, C);

		cell_info(ow, col, k, &a);
		cell_info(ow, col, k + 1, &b);
		if (a.cls != CITY_WILD && b.cls != CITY_WILD)
		{
			*dist = dx;
			*height = road_height(ow, &a, &b, z - k * C);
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
	gint r = round_div(z - C / 2, C);   /* the row whose line is r * C + C / 2 */
	guint32 h;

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
	gint ci = round_div(x, C);
	gint cj = round_div(z, C);
	gint S = city->farm_spacing;
	CityCell cell;
	gint k;
	gint dist;
	gint hh;
	gboolean along_x;

	cell_info(ow, ci, cj, &cell);
	if (cell.cls != CITY_RURAL || !highway_near(ow, x, z, &dist, &hh, &along_x) || dist > HIGHWAY_HALF + 3 + FARM_LOT)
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
gint
craft_overworld_city_height(
	CraftOverworld *ow,
	gint            x,
	gint            z,
	gint            natural
){
	OwCity *city = ow->city;
	gint C = city->cell;
	CityCell cell;
	CityLot farm;
	gint h = natural;
	gint dist;
	gint hh;
	gboolean along_x;
	gint e;

	cell_info(ow, round_div(x, C), round_div(z, C), &cell);
	/* 1. highways: graded, blended over ROAD_BLEND */
	if (highway_near(ow, x, z, &dist, &hh, &along_x) && dist <= HIGHWAY_HALF + 1 + ROAD_BLEND)
	{
		if (dist <= HIGHWAY_HALF + 1)
			h = hh;
		else
			h = hh + (gint)lroundf((gfloat)(natural - hh) * smooth((gfloat)(dist - HIGHWAY_HALF - 1) / ROAD_BLEND));
	}
	/* 2. a farmstead: level at the road's height, blended over 6 */
	if (farm_near(ow, x, z, &farm))
	{
		gint ex = MAX(MAX(farm.x0 - x, x - farm.x1), 0);
		gint ez = MAX(MAX(farm.z0 - z, z - farm.z1), 0);
		gint eo = MAX(ex, ez);

		h = (eo == 0) ? farm.ground : farm.ground + (gint)lroundf((gfloat)(h - farm.ground) * smooth((gfloat)eo / 5.0f));
	}
	/* 3. the settlement: level within its reach, blended over SETTLE_BLEND */
	if (cell.reach > 0)
	{
		e = MAX(ABS(x - cell.cx), ABS(z - cell.cz));
		if (e <= cell.reach)
			return cell.base;
		if (e < cell.reach + SETTLE_BLEND)
			h = cell.base + (gint)lroundf((gfloat)(h - cell.base) * smooth((gfloat)(e - cell.reach) / SETTLE_BLEND));
	}
	return h;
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
	CityLot farm;
	gint dist;
	gint hh;
	gint line;
	gint bed;
	gboolean along_x;

	cell_info(ow, round_div(x, city->cell), round_div(z, city->cell), &cell);
	if (cell.reach > 0 && MAX(ABS(x - cell.cx), ABS(z - cell.cz)) <= cell.reach + margin)
		return TRUE;
	if (highway_near(ow, x, z, &dist, &hh, &along_x) && dist <= HIGHWAY_HALF + 1 + margin)
		return TRUE;
	if (rail_near(ow, z, &line, &bed) && ABS(z - line) <= 4 + margin)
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

/* picks a blueprint for @lot by weight among those that fit; -1 for none */
static gint
pick_blueprint(
	OwCity        *city,
	const CityLot *lot
){
	gint lw = lot->x1 - lot->x0 + 1;
	gint ld = lot->z1 - lot->z0 + 1;
	gfloat total = 0.0f;
	gfloat roll;
	guint i;

	for (i = 0; i < city->n_bp; i++)
		if ((city->bp[i].zones & (1u << lot->zone)) && city->bp[i].min_w <= lw - 2 && city->bp[i].min_d <= ld - 2)
			total += city->bp[i].weight;
	if (total <= 0.0f)
		return -1;
	roll = ow_unit(lot->hash) * total;
	for (i = 0; i < city->n_bp; i++)
		if ((city->bp[i].zones & (1u << lot->zone)) && city->bp[i].min_w <= lw - 2 && city->bp[i].min_d <= ld - 2)
		{
			roll -= city->bp[i].weight;
			if (roll < 0.0f)
				return (gint)i;
		}
	return -1;
}

/* ========================================================================
 * drawing: frames
 * ======================================================================== */

/* the world position of local (u, v) */
static void
at(
	const Frame *f,
	gint         u,
	gint         v,
	gint        *x,
	gint        *z
){
	*x = f->x0 + u;
	*z = f->z0 + f->dirz * v;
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
	at(f, u, v, &x, &z);
	ow_set(f->c, x, y, z, id);
}

/* a facing fixture at local (u, y, v) whose front looks along local (du, dv) */
static void
fixture(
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

	if (id == LRG_VOXEL_AIR)
		return;
	at(f, u, v, &x, &z);
	ow_set_state(f->c, x, y, z, id, faced(f->city, id, du, dv * f->dirz, loot));
}

/* does the building reach into the chunk? */
static gboolean
frame_touches(
	const Frame *f,
	gint         top
){
	gint xa = f->x0;
	gint xb = f->x0 + f->w;
	gint za = MIN(f->z0, f->z0 + f->dirz * (f->d + 3));
	gint zb = MAX(f->z0, f->z0 + f->dirz * (f->d + 3));

	return xb + 3 >= f->c->x0 && xa - 3 < f->c->x0 + CRAFT_CHUNK_SIZE &&
	       zb >= f->c->z0 && za < f->c->z0 + CRAFT_CHUNK_SIZE &&
	       top + 2 >= f->c->y0 && f->gy - 2 < f->c->y0 + CRAFT_CHUNK_SIZE;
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
				fixture(f, f->w - 2, yb + 1 + k, sv, city->planks_stairs, 0, 1, 0);
				put(f, f->w - 2, yb + 2 + k, sv, LRG_VOXEL_AIR);
				put(f, f->w - 2, yb + f->fh, sv, LRG_VOXEL_AIR);
			}
		}
	}

	/* 3. the door, and a path to the street */
	fixture(f, door, f->gy + 1, 0, city->door, 0, -1, 0);
	fixture(f, door, f->gy + 2, 0, city->door, 0, -1, 0);
	if (bp->storefront && f->w >= 12)
	{
		fixture(f, door - 1, f->gy + 1, 0, city->door, 0, -1, 0);
		fixture(f, door - 1, f->gy + 2, 0, city->door, 0, -1, 0);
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
		fixture(f, door, f->gy + f->fh - 1, 0, bp->sign, 0, -1, 0);
		if (f->w >= 6)
			fixture(f, door + 1, f->gy + f->fh - 1, 0, bp->sign, 0, -1, 0);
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
			wall_u(f, yb, gw + split / 2 + split / 2, mid + 1, f->d - 2, mid + 2);
			fixture(f, gw + 1, y, f->d - 2, city->cabinet, 0, -1, bp->loot[1]);
			fixture(f, gw + 2, y, f->d - 2, city->cabinet, 0, -1, 0);
			fixture(f, gw + 3, y, f->d - 2, city->fridge, 0, -1, bp->loot[1]);
			put(f, gw + 2, y, mid + 2, city->table);
			fixture(f, gw + 1, y, 1, city->bookshelf, 0, 1, 0);
			put(f, gw + 2, y, 2, city->table);
			fixture(f, gw + 3, y, 2, city->chair, -1, 0, 0);
			fixture(f, f->w - 3, y, f->d - 2, city->bed, 0, -1, 0);
			fixture(f, f->w - 3, y, mid + 1, city->desk, 0, 1, bp->loot[2]);
			fixture(f, gw + 2, y, 1, city->cabinet, 0, 1, bp->loot[0]);
			/* the garage: its door on the street, a locker at the back, a car */
			if (gw > 0)
			{
				gint k;

				wall_u(f, yb, gw, 1, f->d - 2, 2);
				for (k = 1; k < gw; k++)
				{
					fixture(f, k, y, 0, city->garage_door, 0, -1, 0);
					fixture(f, k, y + 1, 0, city->garage_door, 0, -1, 0);
				}
				fixture(f, 1, y, f->d - 2, city->locker, 0, -1, bp->loot[2]);
				put(f, 3, y, f->d - 2, city->toolbox);
			}
		}
		else
		{
			/* upstairs: bedrooms */
			wall_u(f, yb, split, 1, f->d - 2, 2);
			fixture(f, 1, y, f->d - 2, city->bed, 0, -1, 0);
			fixture(f, split - 1, y, f->d - 2, city->desk, 0, -1, bp->loot[2]);
			fixture(f, split + 1, y, 1, city->bed, 0, 1, 0);
			fixture(f, split + 2, y, 1, city->cabinet, 0, 1, bp->loot[0]);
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

			if (k > 0)
				wall_u(f, yb, a - 1 < 1 ? 1 : a, 3, f->d - 2, -1);
			/* the unit's door off the corridor */
			put(f, a + 1, y, 2, LRG_VOXEL_AIR);
			put(f, a + 1, y + 1, 2, LRG_VOXEL_AIR);
			fixture(f, a + 1, y, 2, city->door, 0, -1, 0);
			fixture(f, a + 1, y + 1, 2, city->door, 0, -1, 0);
			if (b - a >= 2)
			{
				fixture(f, a + 1, y, f->d - 2, city->bed, 0, -1, 0);
				fixture(f, b, y, f->d - 2, city->cabinet, 0, -1, bp->loot[1]);
				fixture(f, b, y, 4, city->fridge, -1, 0, ((k + fl) & 1) ? bp->loot[1] : 0);
				fixture(f, a + 1, y, 4, city->desk, 1, 0, bp->loot[0]);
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

	/* 1. aisles of shelves across the store, every third row */
	for (v = 4; v <= f->d - 4; v += 3)
		for (u = 2; u <= f->w - 3; u++)
		{
			guint16 shelf = (bp->shelves != LRG_VOXEL_AIR) ? bp->shelves : ((v / 3) & 1) ? city->food_shelf : city->snack_shelf;

			if (u == f->w / 2)
				continue;   /* a gap down the middle */
			fixture(f, u, y, v, shelf, 0, -1, ((n++ % 3) == 0) ? bp->loot[0] : 0);
			if (f->fh >= 4 && bp->shelves == LRG_VOXEL_AIR)
				fixture(f, u, y + 1, v, shelf, 0, -1, 0);
		}
	/* 2. fridges along the back wall */
	for (u = 1; u <= f->w - 2; u++)
		fixture(f, u, y, f->d - 2, city->fridge, 0, -1, ((u % 3) == 1) ? bp->loot[1] : 0);
	/* 3. the checkout by the door, a freezer, a dumpster out the back */
	fixture(f, 2, y, 2, city->checkout, 1, 0, bp->loot[0]);
	if (f->w >= 12)
		fixture(f, f->w - 3, y, 2, city->checkout, -1, 0, 0);
	put(f, 1, y, 2, LRG_VOXEL_AIR);
	if (f->d >= 12)
		put(f, f->w - 2, y, f->d / 2, city->freezer);
	fixture(f, f->w / 2 + 2, y, f->d, city->dumpster, 0, 1, bp->loot[2]);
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
		fixture(f, 1, y, v, city->gun_rack, 1, 0, (v & 1) ? bp->loot[0] : 0);
		fixture(f, f->w - 2, y, v, city->gun_rack, -1, 0, (v & 1) ? 0 : bp->loot[0]);
	}
	for (u = 2; u <= f->w - 3; u++)
		if (u != f->w / 2)
			fixture(f, u, y, f->d - 4, city->checkout, 0, -1, 0);
	for (u = 1; u <= f->w - 2; u++)
		fixture(f, u, y, f->d - 2, city->locker, 0, -1, ((u & 1) != 0) ? bp->loot[1] : 0);
	fixture(f, f->w / 2 + 1, y, f->d, city->dumpster, 0, 1, bp->loot[2]);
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
				fixture(f, u, y, 4, city->checkout, 0, -1, (u == f->w / 2) ? bp->loot[0] : 0);
			fixture(f, 1, y, f->d - 2, city->locker, 0, -1, bp->loot[2]);
			continue;
		}
		/* desks in rows, lockers along the back */
		for (u = 2; u <= f->w - 4; u += 3)
			for (v = 2; v <= f->d - 4; v += 3)
			{
				fixture(f, u, y, v, city->desk, 0, -1, (((u + v + fl) % 4) == 0) ? bp->loot[0] : 0);
				fixture(f, u, y, v + 1, city->chair, 0, -1, 0);
			}
		for (u = 1; u <= f->w - 4; u += 2)
			fixture(f, u, y, f->d - 2, city->locker, 0, -1, ((u + fl) % 3 == 0) ? bp->loot[1] : 0);
	}
}

/* an abandoned car: four long, two wide, tyres at the corners, a trunk at the back */
static void
draw_car(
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
				ow_set_state(c, px, y + 1, pz, city->trunk, loot_index("wreck"));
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
				fixture(f, u, y + k, 0, city->garage_door, 0, -1, 0);
		}
	{
		gint x;
		gint z;

		at(f, 2, 3, &x, &z);
		draw_car(f->c, city, x, y, (f->dirz > 0) ? z : z - 1, FALSE, f->hash);
	}
	for (u = 1; u <= f->w - 2; u += 2)
		fixture(f, u, y, f->d - 2, city->locker, 0, -1, ((u % 4) == 1) ? bp->loot[0] : 0);
	put(f, f->w - 2, y, f->d / 2, city->toolbox);
	put(f, f->w - 3, y, f->d / 2, city->barrel);
	fixture(f, 1, y, f->d / 2, city->cabinet, 1, 0, bp->loot[1]);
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
				fixture(f, u, y + k, 0, city->garage_door, 0, -1, 0);
		}
	for (v = 4; v <= f->d - 4; v += 4)
		for (u = 3; u <= f->w - 4; u++)
		{
			if ((u % 7) == 0)
				continue;
			put(f, u, y, v, ((u + v) % 5 == 0) ? city->barrel : city->pallet);
			if ((u + v) % 3 == 0)
				fixture(f, u, y + 1, v, city->locker, 0, -1, ((u + v) % 6 == 0) ? bp->loot[0] : 0);
		}
	for (v = 2; v <= f->d - 3; v += 3)
		fixture(f, f->w - 2, y, v, city->locker, -1, 0, (v % 2) ? bp->loot[1] : 0);
	fixture(f, 1, y, f->d - 2, city->cabinet, 0, -1, bp->loot[2]);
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
		fixture(f, u, y, fore / 2, city->fuel_pump, 0, -1, 0);
	}
	/* 2. the shop behind: a small store */
	shop.z0 = f->z0 + f->dirz * fore;
	shop.d = shop_d;
	shell(&shop);
	layout_store(&shop);
	/* 3. the price sign on a pole by the road */
	for (u = 0; u < 5; u++)
		put(f, 0, y + u, 0, city->lamp_post);
	fixture(f, 0, y + 5, 0, bp->sign, 0, -1, 0);
	fixture(f, 0, y + 6, 0, bp->sign, 0, -1, 0);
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
		fixture(f, 1, y, v, city->gun_rack, 1, 0, (v % 4 == 2) ? bp->loot[0] : 0);
	for (u = f->w - 6; u <= f->w - 2; u++)
		put(f, u, y, f->d - 5, city->steel_railing);
	put(f, f->w - 4, y, f->d - 5, LRG_VOXEL_AIR);
	fixture(f, f->w - 3, y, f->d - 2, city->bed, 0, -1, 0);
	for (u = 2; u <= f->w - 8; u += 2)
		fixture(f, u, y, f->d - 2, city->locker, 0, -1, bp->loot[1]);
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
				fixture(f, u, y, 4, city->checkout, 0, -1, (u == f->w / 2) ? bp->loot[0] : 0);
		}
		/* wards: beds along the back, cabinets between */
		for (u = 1; u <= f->w - 4; u += 3)
		{
			fixture(f, u, y, f->d - 2, city->bed, 0, -1, 0);
			fixture(f, u + 1, y, f->d - 2, city->locker, 0, -1, ((u + fl) % 2) ? bp->loot[0] : 0);
		}
		for (u = 2; u <= f->w - 4; u += 4)
			fixture(f, u, y, 1 + (fl > 0), city->cabinet, 0, 1, ((u + fl) % 3 == 0) ? bp->loot[1] : 0);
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
			fixture(f, u - 1, y, v, city->chair, 1, 0, 0);
			fixture(f, u + 1, y, v, city->chair, -1, 0, 0);
		}
	for (u = 1; u <= f->w - 2; u++)
		if (u != 2)
			fixture(f, u, y, mid, city->checkout, 0, -1, (u == f->w / 2) ? bp->loot[0] : 0);
	for (u = 1; u <= f->w - 2; u++)
		fixture(f, u, y, f->d - 2, ((u % 3) == 0) ? city->fridge : city->cabinet, 0, -1, ((u % 2) == 0) ? bp->loot[1] : 0);
	put(f, f->w - 2, y, mid + 2, city->freezer);
	fixture(f, f->w / 2, y, f->d, city->dumpster, 0, 1, bp->loot[2]);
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
	fixture(f, f->w - 2, y, 2, city->locker, -1, 0, bp->loot[0]);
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
				fixture(f, u, y, v, city->bench, 0, -1, 0);
	put(f, f->w / 2, y, f->d - 3, city->table);
	fixture(f, f->w / 2 - 1, y, f->d - 2, city->cabinet, 0, -1, bp->loot[0]);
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
			gint v = (lot->dirz > 0) ? z - lot->z0 : lot->z1 - z;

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
 * draw_lot:
 *
 * A lot's ground and its building: the blueprint by weight, its size and
 * floors by hash, set back from the street (yards in front of homes).
 */
static void
draw_lot(
	OwChunk       *c,
	const CityLot *lot
){
	OwCity *city = c->ow->city;
	gint lw = lot->x1 - lot->x0 + 1;
	gint ld = lot->z1 - lot->z0 + 1;
	gint b = pick_blueprint(city, lot);
	const CityBlueprint *bp;
	Frame f;
	gint setback;
	gint top;
	guint32 h = lot->hash;

	if (lot->x1 + 4 < c->x0 || lot->x0 - 4 >= c->x0 + CRAFT_CHUNK_SIZE ||
	    lot->z1 + 4 < c->z0 || lot->z0 - 4 >= c->z0 + CRAFT_CHUNK_SIZE)
		return;

	/* 1. the ground: paved for shops and industry, lawns for homes */
	if (lot->zone == ZONE_DOWNTOWN || lot->zone == ZONE_COMMERCIAL || lot->zone == ZONE_INDUSTRIAL ||
	    lot->zone == ZONE_CROSSROADS || lot->zone == ZONE_COMPOUND)
	{
		gint x;
		gint z;

		for (x = lot->x0; x <= lot->x1; x++)
			for (z = lot->z0; z <= lot->z1; z++)
				ow_set(c, x, lot->ground, z, (lot->zone == ZONE_INDUSTRIAL || lot->zone == ZONE_COMPOUND) ? city->cracked : city->parking);
	}
	if (b < 0)
		return;
	bp = &city->bp[b];

	/* 2. the building's size, floors and place */
	memset(&f, 0, sizeof f);
	f.c = c;
	f.city = city;
	f.bp = bp;
	f.hash = h;
	f.w = bp->min_w + (gint)((h >> 4) % (guint)(MAX(1, MIN(bp->max_w, lw - 2) - bp->min_w + 1)));
	f.d = bp->min_d + (gint)((h >> 9) % (guint)(MAX(1, MIN(bp->max_d, ld - 2) - bp->min_d + 1)));
	f.floors = bp->min_floors + (gint)((h >> 14) % (guint)(bp->max_floors - bp->min_floors + 1));
	f.fh = bp->floor_h;
	f.wall = bp->walls[(h >> 19) % bp->n_walls];
	f.dirz = lot->dirz;
	f.gy = lot->ground;
	setback = (lot->zone == ZONE_SUBURB || lot->zone == ZONE_VILLAGE || lot->zone == ZONE_FARM)
	          ? CLAMP((ld - f.d) / 2, 1, 5) : 1;
	if (lot->zone == ZONE_FARM)
		setback = 2;
	f.x0 = lot->x0 + (lw - f.w) / 2;
	f.z0 = (lot->dirz > 0) ? lot->z0 + setback : lot->z1 - setback;
	top = f.gy + f.floors * f.fh + (bp->gable ? f.d / 2 + 2 : 2);
	if (lot->zone == ZONE_FARM)
		draw_field(c, city, lot, setback + f.d + 2);
	if (!frame_touches(&f, top))
		return;

	/* 3. the shell and the layout */
	if (bp->layout != LAYOUT_GAS_STATION)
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
	default:                 break;
	}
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
			ow_set_state(c, x, y, z, id, faced(city, id, fx, 0, 0));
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
		ow_set_state(c, x, y, z, city->mailbox, faced(city, city->mailbox, (ax == STREET_HALF) ? (ox < P / 2 ? -1 : 1) : 0,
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
				draw_car(c, city, cell->cx + bi * P + along, cell->base + 1, cell->cz + bj * P + lane, TRUE, h);
			else if (bj < n)
				draw_car(c, city, cell->cx + bi * P + lane, cell->base + 1, cell->cz + bj * P + along, FALSE, h);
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

		for (ci = round_div(c->x0, C); ci <= round_div(c->x0 + CRAFT_CHUNK_SIZE - 1, C); ci++)
			for (cj = round_div(c->z0, C); cj <= round_div(c->z0 + CRAFT_CHUNK_SIZE - 1, C); cj++)
				if (n_cells < G_N_ELEMENTS(cells))
					cell_info(ow, ci, cj, &cells[n_cells++]);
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
				if (cells[i].reach > 0 && MAX(ABS(x - cells[i].cx), ABS(z - cells[i].cz)) <= cells[i].reach + 2)
					cell = &cells[i];
			/* a settlement's streets */
			if (cell != NULL && cell->half > 0)
				surface = street_block(city, cell, x - cell->cx, z - cell->cz, &edge);
			/* a highway (also across a rural crossroads) */
			if (surface == LRG_VOXEL_AIR && highway_near(ow, x, z, &dist, &hh, &along_x) && dist <= HIGHWAY_HALF)
			{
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
				ow_set_state(c, x, cell->base + 1, z, city->trade_stall, faced(city, city->trade_stall, -1, 0, 0));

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
		CityLot lots[8];
		guint n;
		guint k;

		if (cell->cls == CITY_RURAL)
		{
			n = crossroads_lots(ow, cell, lots, G_N_ELEMENTS(lots));
			for (k = 0; k < n; k++)
				draw_lot(c, &lots[k]);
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
						draw_lot(c, &lots[k]);
				}
		}
		street_wrecks(c, city, cell);
	}

	/* 3. farmsteads along rural highways (a lot is at most 28 across: look around) */
	{
		gint S = city->farm_spacing;
		gint kx;

		for (kx = -1; kx <= 1; kx++)
		{
			CityLot farm;
			gint px = c->x0 + CRAFT_CHUNK_SIZE / 2 + kx * S / 2;
			gint side;

			for (side = -1; side <= 1; side += 2)
			{
				gint pz = round_div(c->z0, C) * C + side * (HIGHWAY_HALF + 3 + FARM_LOT / 2);

				if (farm_near(ow, px, pz, &farm))
					draw_lot(c, &farm);
			}
		}
	}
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
craft_overworld_city_describe(
	CraftOverworld *ow,
	gint            x,
	gint            z
){
	OwCity *city = ow->city;
	CityCell cell;
	CityLot lots[8];
	CityLot farm;
	gboolean edge;
	gint dist;
	gint hh;
	gint line;
	gint bed;
	gboolean along_x;
	guint n;
	guint k;

	cell_info(ow, round_div(x, city->cell), round_div(z, city->cell), &cell);
	if (cell.half > 0 && street_block(city, &cell, x - cell.cx, z - cell.cz, &edge) != LRG_VOXEL_AIR)
		return g_strdup_printf("%s street", class_names[cell.cls]);
	if (highway_near(ow, x, z, &dist, &hh, &along_x) && dist <= HIGHWAY_HALF)
		return g_strdup_printf("%s highway", class_names[cell.cls]);
	if (rail_near(ow, z, &line, &bed) && ABS(z - line) <= 2)
		return g_strdup_printf("%s railway", class_names[cell.cls]);
	n = 0;
	if (cell.cls == CITY_RURAL)
		n = crossroads_lots(ow, &cell, lots, G_N_ELEMENTS(lots));
	else if (cell.half > 0 && ABS(x - cell.cx) <= cell.half && ABS(z - cell.cz) <= cell.half)
		n = lots_of_block(ow, &cell, ow_floor_div(x - cell.cx, cell.pitch), ow_floor_div(z - cell.cz, cell.pitch),
		                  lots, G_N_ELEMENTS(lots));
	if (farm_near(ow, x, z, &farm) && n < G_N_ELEMENTS(lots))
		lots[n++] = farm;
	for (k = 0; k < n; k++)
		if (x >= lots[k].x0 && x <= lots[k].x1 && z >= lots[k].z0 && z <= lots[k].z1)
		{
			gint b = pick_blueprint(city, &lots[k]);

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

	cell_info(ow, round_div(x, ow->city->cell), round_div(z, ow->city->cell), &cell);
	*kind = class_names[cell.cls];
	*cx = cell.cx;
	*cz = cell.cz;
	*half = cell.half;
	*base = cell.base;
	*pitch = cell.pitch;
}
