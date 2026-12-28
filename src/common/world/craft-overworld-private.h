/* craft-overworld-private.h - the overworld terrain generator (internal)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The overworld generator behind CraftWorldGenerator's `overworld` kind.
 * It is plain C, not a GObject: CraftWorldGenerator owns one and calls it
 * from any number of worker threads at once.  Everything it computes is
 * a pure function of the recipe (data/worldgen/overworld.yaml), the seed
 * and the coordinate; the only shared state is a cache of column data
 * (heights and biomes) under a mutex.
 *
 * The code is split in two files sharing this header:
 *   craft-overworld.c             recipe, terrain, biomes, caves, ores,
 *                                 trees, plants and surface features
 *   craft-overworld-structures.c  dungeons, mineshafts, ruins and the
 *                                 other built structures
 */

#ifndef CRAFT_OVERWORLD_PRIVATE_H
#define CRAFT_OVERWORLD_PRIVATE_H

#include "librecraft.h"

G_BEGIN_DECLS

#define OW_MAX_BIOMES     (64)
#define OW_MAX_TREES      (4)
#define OW_MAX_PLANTS     (8)
#define OW_MAX_FEATURES   (4)
#define OW_MAX_HOSTS      (8)
#define OW_MAX_BANDS      (16)
#define OW_MAX_STRATA     (8)
#define OW_MAX_ORES       (32)
#define OW_MAX_ORE_BIOMES (8)
#define OW_MAX_STRUCTURES (16)

/* columns of data around a chunk column: trees and features reach in */
#define OW_MARGIN  (8)
#define OW_AREA    (CRAFT_CHUNK_SIZE + 2 * OW_MARGIN)

typedef enum
{
	OW_SIZE_LARGE = 0,
	OW_SIZE_MEDIUM,
	OW_SIZE_SMALL,
	OW_SIZE_ROLE
} OwSize;

typedef enum
{
	OW_ROLE_NONE = 0,
	OW_ROLE_OCEAN,
	OW_ROLE_DEEP_OCEAN,
	OW_ROLE_BEACH,
	OW_ROLE_RIVER,
	OW_ROLE_PEAKS,
	OW_ROLE_COUNT
} OwRole;

typedef enum
{
	OW_TREE_OAK = 0,
	OW_TREE_BIRCH,
	OW_TREE_SPRUCE,
	OW_TREE_ACACIA,
	OW_TREE_JUNGLE,
	OW_TREE_PALM,
	OW_TREE_GIANT_MUSHROOM,
	OW_TREE_CACTUS
} OwTreeKind;

typedef enum
{
	OW_FEATURE_BOULDER = 0,
	OW_FEATURE_LAKE,
	OW_FEATURE_POND,
	OW_FEATURE_LAVA_POOL,
	OW_FEATURE_ICE_SPIKE,
	OW_FEATURE_MAGMA
} OwFeatureKind;

typedef struct
{
	guint8 kind;     /* OwTreeKind */
	gfloat density;  /* chance per 4 x 4 cell */
} OwTree;

typedef struct
{
	guint16 block;
	gfloat  density; /* chance per column */
} OwPlant;

typedef struct
{
	guint8 kind;     /* OwFeatureKind */
	gfloat density;  /* chance per column */
} OwFeature;

typedef struct
{
	gchar     *name;
	guint8     size;            /* OwSize */
	guint8     role;            /* OwRole (size ROLE only) */
	gfloat     temp[2];
	gfloat     humid[2];
	guint8     hosts[OW_MAX_HOSTS];
	guint      n_hosts;
	gfloat     rarity;
	guint16    surface;
	guint16    filler;
	guint16    underwater;
	guint16    stone_cap;       /* rock under the filler near the surface (sandstone) */
	gint       filler_depth;
	guint16    bands[OW_MAX_BANDS];
	guint      n_bands;
	gfloat     height;
	gfloat     hills;
	gfloat     terrace;
	gint       snow_line;       /* G_MAXINT: the recipe's */
	gboolean   frozen;
	OwTree     trees[OW_MAX_TREES];
	guint      n_trees;
	OwPlant    plants[OW_MAX_PLANTS];
	guint      n_plants;
	OwFeature  features[OW_MAX_FEATURES];
	guint      n_features;
} OwBiome;

typedef struct
{
	guint16 block;
	gfloat  scale;
	gfloat  threshold;
	gint    min_y;
	gint    max_y;
} OwStratum;

typedef struct
{
	guint16 block;
	guint   veins;
	guint   size;
	gint    min_y;
	gint    max_y;
	guint8  biomes[OW_MAX_ORE_BIOMES];
	guint   n_biomes;
} OwOre;

/*
 * OwArea:
 *
 * The columns of one chunk column plus OW_MARGIN around it: the terrain
 * height (before caves), the biome and the height snow starts at.
 * Shared (refcounted) through the generator's cache.
 */
typedef struct
{
	gint    ref;
	gint    x0;                          /* world X of index 0 */
	gint    z0;
	gint16  height[OW_AREA * OW_AREA];
	gint16  snow[OW_AREA * OW_AREA];
	guint8  biome[OW_AREA * OW_AREA];
} OwArea;

typedef struct _CraftOverworld CraftOverworld;

/* the city recipe and its cell cache (craft-overworld-city.c, 0.56) */
typedef struct _OwCity OwCity;

/*
 * OwChunk:
 *
 * One chunk being generated: its voxels and states (dense, indexed like
 * LrgVoxelChunk), where it is, and its column data.  Writers clip to
 * the chunk, so a tree or structure crossing a border draws only its part.
 */
typedef struct
{
	CraftOverworld *ow;
	guint16        *ids;
	guint16        *states;      /* (nullable) until something sets a state */
	gint            x0;
	gint            y0;
	gint            z0;
	OwArea         *area;
	const gint16 *roof;       /* (0.69) by column: caves stay at or below this (NULL: anywhere) */
} OwChunk;

/* the structure builders' table entry */
typedef void (*OwStructureBuild) (OwChunk *c, gint x, gint y, gint z, guint32 roll);

typedef struct
{
	gchar            *name;
	OwStructureBuild  build;
	gint              cell;      /* grid spacing in blocks */
	gfloat            chance;    /* of one per cell */
	gint              radius;    /* how far it reaches from its origin */
	gboolean          surface;   /* on the ground (else min_y..max_y) */
	gint              min_y;
	gint              max_y;
	guint8            biomes[OW_MAX_HOSTS * 2];
	guint             n_biomes;
	gint              flat;      /* (0.37) ground within radius may vary this much (0: any) */
} OwStructure;

/* the loot tables a generated loot chest's state names (low byte) */
typedef enum
{
	OW_LOOT_DUNGEON = 1,
	OW_LOOT_MINESHAFT,
	OW_LOOT_PYRAMID,
	OW_LOOT_CABIN,
	OW_LOOT_DERRICK,
	OW_LOOT_LAB,
	OW_LOOT_TOWER,
	/* cities (0.56): craft-overworld-city.c names them; the server's
	 * loot_names (craft-nature.c) is in the same order */
	OW_LOOT_HOUSE,
	OW_LOOT_KITCHEN,
	OW_LOOT_BEDROOM,
	OW_LOOT_GROCERY,
	OW_LOOT_CONVENIENCE,
	OW_LOOT_PHARMACY,
	OW_LOOT_GUN_SHOP,
	OW_LOOT_HARDWARE,
	OW_LOOT_POLICE,
	OW_LOOT_HOSPITAL,
	OW_LOOT_OFFICE,
	OW_LOOT_WAREHOUSE,
	OW_LOOT_GAS_STATION,
	OW_LOOT_GARAGE,
	OW_LOOT_WRECK,
	OW_LOOT_DUMPSTER,
	OW_LOOT_MILITARY,
	OW_LOOT_RESTAURANT,
	OW_LOOT_FARM
} OwLoot;

struct _CraftOverworld
{
	guint32      seed;
	gint         min_y;
	gint         max_y;
	gint         sea;
	gint         lava_level;
	gint         snow_line;
	gboolean     patches;     /* (overworld4, 0.97) they mix in patches a player sees as such, not column by column */
	gfloat       blend;       /* (overworld3, 0.67) how far neighbouring biomes mix, in blocks (0: a hard edge) */
	gfloat       wander;      /* … and how far their borders stray, over hundreds of blocks */

	/* terrain */
	gfloat       continent_scale;
	gfloat       erosion_scale;
	gfloat       ridge_scale;
	gfloat       hill_scale;
	gfloat       hill_amplitude;
	gfloat       mountain_height;
	gfloat       river_scale;
	gfloat       river_width;

	/* caves */
	gfloat       cheese_scale;
	gfloat       cheese_threshold;
	gfloat       cheese_deep_threshold;
	gfloat       spaghetti_scale;
	gfloat       spaghetti_radius;
	gfloat       noodle_scale;
	gfloat       noodle_radius;
	gint         noodle_max_y;
	gint         cavern_cell;
	gfloat       cavern_chance;
	gint         cavern_min_y;
	gint         cavern_max_y;
	gint         ravine_cell;
	gfloat       ravine_chance;
	gint         roof;

	OwBiome      biomes[OW_MAX_BIOMES];
	guint        n_biomes;
	guint8       roles[OW_ROLE_COUNT][4];  /* biome indices per role */
	guint        n_roles[OW_ROLE_COUNT];
	OwStratum    strata[OW_MAX_STRATA];
	guint        n_strata;
	OwOre        ores[OW_MAX_ORES];
	guint        n_ores;
	OwStructure  structures[OW_MAX_STRUCTURES];
	guint        n_structures;

	/* blocks (LRG_VOXEL_AIR when the registry lacks one) */
	guint16      b_stone;
	guint16      b_deepslate;
	guint16      b_bedrock;
	guint16      b_water;
	guint16      b_lava;
	guint16      b_ice;
	guint16      b_packed_ice;
	guint16      b_snow;
	guint16      b_dirt;
	guint16      b_grass;
	guint16      b_grass_types[4];   /* meadow, dry, tundra, marsh (0.46; 0 when absent) */
	guint16      b_sand;
	guint16      b_red_sand;
	guint16      b_gravel;
	guint16      b_clay;
	guint16      b_mud;
	guint16      b_podzol;
	guint16      b_sandstone;
	guint16      b_granite;
	guint16      b_marble;
	guint16      b_basalt;
	guint16      b_magma;
	guint16      b_dripstone;
	guint16      b_moss;
	guint16      b_glow_crystal;
	guint16      b_cobblestone;
	guint16      b_mossy_cobblestone;
	guint16      b_stone_bricks;
	guint16      b_cracked_stone_bricks;
	guint16      b_mossy_stone_bricks;
	guint16      b_oak_log;
	guint16      b_oak_leaves;
	guint16      b_oak_planks;
	guint16      b_spruce_log;
	guint16      b_spruce_leaves;
	guint16      b_spruce_planks;
	guint16      b_birch_log;
	guint16      b_birch_leaves;
	guint16      b_acacia_log;
	guint16      b_acacia_leaves;
	guint16      b_jungle_log;
	guint16      b_jungle_leaves;
	guint16      b_cactus;
	guint16      b_red_cap;
	guint16      b_brown_cap;
	guint16      b_stem;
	guint16      b_sugar_cane;
	guint16      b_tall_grass;
	guint16      b_cobweb;
	guint16      b_torch;
	guint16      b_loot_chest;
	guint16      b_crafting_table;
	guint16      b_bed;
	guint16      b_bookshelf;
	guint16      b_glass;
	guint16      b_concrete;
	guint16      b_lamp;
	guint16      b_computer;
	guint16      b_steel_block;
	guint16      b_pipe;
	guint16      b_tnt;
	guint16      b_hay;
	guint16      b_bricks;
	guint16      b_crude_oil;
	/* settlements (0.37); air when the registry lacks them (no settlements) */
	guint16      b_trade_stall;
	guint16      b_wood_fence;
	guint16      b_table;
	guint16      b_chair;
	guint16      b_barrel;
	guint16      b_tank;
	guint16      b_fuel_pump;
	guint16      b_steel_railing;
	guint16      b_traffic_cone;
	guint16      b_planks_slab;

	OwCity      *city;        /* (owned) (nullable): people's works (the city kind, 0.56) */
	GMutex       lock;
	GHashTable  *areas;       /* gint64 key → OwArea (one ref) */
	GQueue      *area_order;  /* gint64 keys, oldest first */
};

/* craft-overworld.c */
CraftOverworld *craft_overworld_new            (LrgVoxelBlockRegistry  *registry,
                                                const gchar            *path,
                                                guint32                 seed,
                                                gint                    min_y,
                                                gint                    max_y,
                                                GError                **error);
void            craft_overworld_free           (CraftOverworld         *self);
void            craft_overworld_set_seed       (CraftOverworld         *self,
                                                guint32                 seed);
void            craft_overworld_generate       (CraftOverworld         *self,
                                                gint                    cx,
                                                gint                    cy,
                                                gint                    cz,
                                                LrgVoxelChunk          *chunk);
gint            craft_overworld_surface_height (CraftOverworld         *self,
                                                gint                    x,
                                                gint                    z);
const gchar    *craft_overworld_biome_at       (CraftOverworld         *self,
                                                gint                    x,
                                                gint                    z);
gboolean        craft_overworld_is_land        (CraftOverworld         *self,
                                                gint                    x,
                                                gint                    z);
gboolean        craft_overworld_pool_in        (CraftOverworld         *self,
                                                gint                    x,
                                                gint                    z,
                                                gint                    size,
                                                gint                   *out_x,
                                                gint                   *out_z);
gboolean        craft_overworld_locate_biome   (CraftOverworld         *self,
                                                const gchar            *name,
                                                gint                    x,
                                                gint                    z,
                                                gint                    radius,
                                                gint                   *out_x,
                                                gint                   *out_z);
gint            craft_overworld_biome_index    (CraftOverworld         *self,
                                                const gchar            *name);
OwArea         *craft_overworld_area_ref       (CraftOverworld         *self,
                                                gint                    cx,
                                                gint                    cz);
void            craft_overworld_area_unref     (OwArea                 *area);

/* helpers shared with the structures */
guint32         ow_hash                        (gint                    x,
                                                gint                    y,
                                                gint                    z,
                                                guint32                 seed);
gfloat          ow_unit                        (guint32                 h);
gint            ow_floor_div                   (gint                    a,
                                                gint                    b);
gint            ow_height_at                   (OwChunk                *c,
                                                gint                    x,
                                                gint                    z);
guint8          ow_biome_at                    (OwChunk                *c,
                                                gint                    x,
                                                gint                    z);
gboolean        ow_in_chunk                    (OwChunk                *c,
                                                gint                    x,
                                                gint                    y,
                                                gint                    z);
guint16         ow_get                         (OwChunk                *c,
                                                gint                    x,
                                                gint                    y,
                                                gint                    z);
void            ow_set                         (OwChunk                *c,
                                                gint                    x,
                                                gint                    y,
                                                gint                    z,
                                                guint16                 id);
void            ow_set_state                   (OwChunk                *c,
                                                gint                    x,
                                                gint                    y,
                                                gint                    z,
                                                guint16                 id,
                                                guint16                 state);
void            ow_put_if_air                  (OwChunk                *c,
                                                gint                    x,
                                                gint                    y,
                                                gint                    z,
                                                guint16                 id);
gboolean        ow_column_is_cave              (CraftOverworld         *self,
                                                gint                    x,
                                                gint                    y,
                                                gint                    z,
                                                gint                    surface);

/* craft-overworld-structures.c */
void            craft_overworld_structures_init   (CraftOverworld        *self);
gboolean        craft_overworld_structure_parse   (CraftOverworld        *self,
                                                   const gchar           *name,
                                                   OwStructure           *out);
void            craft_overworld_place_structures  (OwChunk               *c);
gboolean        craft_overworld_locate_structure  (CraftOverworld        *self,
                                                   const gchar           *name,
                                                   gint                   x,
                                                   gint                   z,
                                                   gint                   radius,
                                                   gint                  *out_x,
                                                   gint                  *out_y,
                                                   gint                  *out_z);
gboolean        craft_overworld_structure_at      (CraftOverworld        *self,
                                                   guint                  index,
                                                   gint                   cell_x,
                                                   gint                   cell_z,
                                                   gint                  *out_x,
                                                   gint                  *out_y,
                                                   gint                  *out_z,
                                                   guint32               *out_roll);

/* craft-overworld.c: the ground before people's works */
gint            craft_overworld_natural_height    (CraftOverworld        *self,
                                                   gint                   x,
                                                   gint                   z);
void            craft_overworld_set_patches       (CraftOverworld        *self,
                                                   gboolean               patches);
void            craft_overworld_set_city          (CraftOverworld        *self,
                                                   OwCity                *city);

/* craft-overworld-city.c (0.56) */
OwCity         *craft_overworld_city_new          (LrgVoxelBlockRegistry *registry,
                                                   const gchar           *path,
                                                   GError               **error);
gboolean        craft_overworld_city_add_file     (OwCity                *city,
                                                   const gchar           *path,
                                                   GError               **error);
gboolean        craft_overworld_line_add_file     (OwCity                *city,
                                                   const gchar           *path,
                                                   GError               **error);
void            craft_overworld_city_free         (OwCity                *city);
void            craft_overworld_city_reset        (OwCity                *city);
gint            craft_overworld_city_height       (CraftOverworld        *ow,
                                                   gint                   x,
                                                   gint                   z,
                                                   gint                   natural);
gboolean        craft_overworld_city_claims       (CraftOverworld        *ow,
                                                   gint                   x,
                                                   gint                   z,
                                                   gint                   margin);
void            craft_overworld_city_build        (OwChunk               *c);
void            craft_overworld_city_roofs        (CraftOverworld        *ow,
                                                   gint                   x0,
                                                   gint                   z0,
                                                   gint16                *roof);
gchar          *craft_overworld_city_under        (CraftOverworld        *ow,
                                                   gint                   x,
                                                   gint                   y,
                                                   gint                   z);
gchar          *craft_overworld_city_describe     (CraftOverworld        *ow,
                                                   gint                   x,
                                                   gint                   z);
gboolean        craft_overworld_city_rail_row     (CraftOverworld        *ow,
                                                   gint                   z,
                                                   gint                  *line_z,
                                                   gint                  *bed_y);
gint            craft_overworld_city_cell_size    (CraftOverworld        *ow);
void            craft_overworld_city_settlement   (CraftOverworld        *ow,
                                                   gint                   x,
                                                   gint                   z,
                                                   const gchar          **kind,
                                                   gint                  *cx,
                                                   gint                  *cz,
                                                   gint                  *half,
                                                   gint                  *base,
                                                   gint                  *pitch);

G_END_DECLS

#endif /* CRAFT_OVERWORLD_PRIVATE_H */
