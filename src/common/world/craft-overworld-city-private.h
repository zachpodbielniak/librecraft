/* craft-overworld-city-private.h - types the two city generators share
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * craft-overworld-city.c has the recipe, the cells, the roads between
 * settlements and the insides of buildings, for both kinds.
 * craft-overworld-town.c (0.67) has what is only city2's: a settlement
 * planned street by street, lots of every size facing any street, and
 * buildings of more shapes than a box.
 */

#ifndef CRAFT_OVERWORLD_CITY_PRIVATE_H
#define CRAFT_OVERWORLD_CITY_PRIVATE_H

#include "craft-overworld-private.h"

G_BEGIN_DECLS

#define CITY_MAX_BLUEPRINTS  (192)   /* the game's own, and mods' */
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
	LAYOUT_STRIP_MALL, /* (0.67) a row of small shops under one roof */
	LAYOUT_CAR_PARK,   /* (0.67) open decks of parked cars joined by ramps */
	LAYOUT_N
} CityLayout;

/* loot tables by name: their index is the low state byte the server reads
 * (OwLoot, and loot_names in src/server/craft-nature.c: the same order) */
/* the footprints a city2 building may take (0.67), in local (u, v) */
typedef enum
{
	SHAPE_RECT = 0,
	SHAPE_L_FRONT_WEST,   /* the front west corner missing */
	SHAPE_L_FRONT_EAST,
	SHAPE_L_BACK,         /* the back west corner missing (the stairs keep the east) */
	SHAPE_T,              /* both front corners missing */
	SHAPE_U,              /* a court let into the back */
	SHAPE_CHAMFER,        /* corners cut at 45 degrees */
	SHAPE_STEPPED,        /* a tower on a podium, narrower as it rises */
	SHAPE_N
} CityShape;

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
	/* city2 (0.67) */
	guint      shapes;         /* 1 << CityShape: footprints it may take (0: a rectangle) */
	gboolean   hip;            /* a hip roof (the only pitched one that fits every footprint) */
	guint16    trim;           /* the course under the roof and round the base */
	CraftBuilding *drawn;      /* (0.81) (owned) (nullable): every block of it, instead of a layout */
} CityBlueprint;

/* the `mainline` kind's railway (0.75) */
typedef struct _OwLine OwLine;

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
	guint          n_own;        /* reading the game's own places: they mean one of its first n_own buildings; 0: any */
	gboolean       from_world;   /* reading a world's own files: a name may be there twice (0.81) */

	/* blocks (air when the registry lacks one) */
	guint16        asphalt, line_yellow, line_white, crosswalk, sidewalk, kerb, gravel, parking, cracked;
	guint16        line_yellow_ns, line_white_ns, crosswalk_ew;   /* paint turned for north-south roads */
	guint16        concrete, grass, dirt, farmland, wheat, hay, fence;
	guint16        door, garage_door, glass, awning, ceiling_light;
	guint16        food_shelf, snack_shelf, fridge, freezer, checkout, cabinet, locker, gun_rack, desk, dumpster;
	guint16        bed, table, chair, bench, bookshelf, pallet, barrel, toolbox, fuel_pump, pole, lamp_post, street_light;
	guint16        traffic_light, stop_sign, hydrant, mailbox;
	guint16        car_red, car_rust, tyre, trunk;
	guint16        stone_stairs, rail, steel_block;              /* (0.69) below the streets */
	guint16        ballast, trestle, stone_bricks, steel_railing, planks_stairs;
	guint16        oak_log, sandbags, chain_link, floodlight;   /* (0.57) walls */
	guint16        trade_stall;                                  /* (0.58) a village's market */

	/* city2 (0.67): settlements planned street by street (craft-overworld-town.c) */
	gboolean       organic;
	gboolean       climbs;    /* city3 and mainline2 (0.97): stairs one can walk up, nothing before their foot */
	guint          serial;     /* tells this recipe and seed's cells from any other's in a thread's cache */
	OwLine        *line;       /* (owned) (nullable): the endless railway (0.75, craft-overworld-line.c) */
	GPtrArray     *plans;      /* (owned): every TownPlan made; they live as long as the seed */

	GMutex         lock;
	GHashTable    *cells;      /* gint64 key → CityCell */
};

typedef struct _TownPlan TownPlan;

#define TOWN_MAX   (20)     /* street blocks across a settlement, at most */
#define TOWN_NONE  (0xffffu)
#define TOWN_STATIONS (6)
#define TOWN_ROOF     (10)      /* ground between a settlement and the caves under it */

typedef enum
{
	TOWN_BUILT = 0,
	TOWN_PARK,
	TOWN_PLAZA,
	TOWN_CAR_PARK,
	TOWN_FIELD          /* a sports field */
} TownUse;

/* one street block, or two grown together: between which streets, and what is there */
typedef struct
{
	gint8    i0, i1;      /* columns, inclusive */
	gint8    j0, j1;      /* rows */
	guint8   zone;        /* CityZone */
	guint8   use;         /* TownUse */
	guint32  hash;
} TownBlock;

/*
 * TownPlan:
 *
 * A city2 settlement's streets and blocks, in street space: (0, 0) is
 * the crossing of its two avenues and a street is a straight line.  The
 * world's roads curve; town_to_street() straightens them.
 */
struct _TownPlan
{
	gint       nx;                       /* columns of blocks (nx + 1 north-south streets) */
	gint       nz;
	gint       x[TOWN_MAX + 1];          /* street middles, ascending; one is 0 */
	gint       z[TOWN_MAX + 1];
	gint       hx[TOWN_MAX + 1];         /* asphalt reaches this far from the middle */
	gint       hz[TOWN_MAX + 1];
	guint16    owner[TOWN_MAX][TOWN_MAX];/* the block at [column][row], TOWN_NONE outside the settlement */
	TownBlock *blocks;
	guint      n_blocks;
	gint       extent;                   /* no street is further from the middle than this, either way */
	gint       pitch;                    /* the streets' average spacing */
	guint32    hash;
	/* below the streets (0.69, craft-overworld-under.c) */
	gboolean   sewers;
	gboolean   tube[2];                  /* a subway line under the avenue along Z, along X */
	gint       tube_from[2];
	gint       tube_to[2];
	guint      n_stations[2];
	gint       station[2][TOWN_STATIONS];/* where each one's stairs begin, along the avenue, ascending */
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
	gboolean   line;          /* (0.75) an endless line runs through it */
	gint       line_z;        /* … its middle here */
	gint       line_y;        /* … its bed */
	gint       site;          /* … what stands beside it, -1: nothing */
	const TownPlan *plan;     /* (nullable): city2's streets and blocks (the recipe owns it) */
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
	gint      dirx;           /* (0.67) like dirz, for a lot whose street runs north-south; then dirz is 0 */
	gint      forced;         /* (0.75) this blueprint, by number from 1 (0: any that fits) */
	gboolean  yard;           /* (0.67) no street touches it: open ground behind the others */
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
	/* city2 (0.67) */
	gint                 dirx;     /* u runs along Z and v along X when set */
	gboolean             shaped;   /* the footprint is a shape: put() keeps to it */
	guint                shape;    /* CityShape */
	gint                 cut_w;    /* the cut's size along the street */
	gint                 cut_d;    /* … and back from it */
	gint                 step_from;/* the first floor set back (0: none) */
	gint                 step_every;
	guint                panes;    /* the window pattern */
	gboolean             cellar;   /* (0.69) a basement under it */
} Frame;

/* craft-overworld-city.c */
gint     city_round_div    (gint a, gint b);
gfloat   city_smooth       (gfloat t);
void     city_cell_info    (CraftOverworld *ow, gint ci, gint cj, CityCell *out);
gboolean city_highway_near (CraftOverworld *ow, gint x, gint z, gint *dist, gint *height, gboolean *along_x);
guint16  city_faced        (OwCity *city, guint16 id, gint dx, gint dz, guint8 loot);
void     city_at           (const Frame *f, gint u, gint v, gint *x, gint *z);
void     city_fixture      (const Frame *f, gint u, gint y, gint v, guint16 id, gint du, gint dv, guint8 loot);
void     city_draw_car     (OwChunk *c, OwCity *city, gint x, gint y, gint z, gboolean along_x, guint32 h);
void     city_draw_lot     (OwChunk *c, const CityLot *lot);
void     city_lot_frame    (OwCity *city, const CityLot *lot, gint b, Frame *f, gint *out_side, gint *out_setback);
const gchar *city_layout_name(guint layout);

guint8   city_loot_index   (const gchar *name);
gboolean city_block_has_loot(LrgVoxelBlockRegistry *registry, guint16 id);
void     city_draw_building(const Frame *f, const CraftBuilding *b);

/* craft-overworld-town.c */
TownPlan *town_plan_new      (OwCity *city, CityClass cls, guint32 hash);
void      town_plan_free     (TownPlan *plan);
void      town_centre        (OwCity *city, CityCell *cell);
gint      town_road_ns       (CraftOverworld *ow, const CityCell *cell, gint z);
gint      town_road_ew       (CraftOverworld *ow, const CityCell *cell, gint x);
gint      town_outside       (CraftOverworld *ow, const CityCell *cell, gint x, gint z);
gboolean  town_claims        (CraftOverworld *ow, const CityCell *cell, gint x, gint z, gint margin);
void      town_draw          (OwChunk *c, const CityCell *cell);
gboolean  town_is_street     (CraftOverworld *ow, const CityCell *cell, gint x, gint z);
gchar    *town_describe      (CraftOverworld *ow, const CityCell *cell, gint x, gint z);
void      town_frame_shape   (Frame *f);
gboolean  town_in_shape      (const Frame *f, gint fl, gint u, gint v);
gboolean  town_may_furnish   (const Frame *f, gint u, gint y, gint v);
void      town_lot_ground    (const Frame *f, const CityLot *lot, gint lw, gint ld, gint side, gint setback);
void      town_empty_lot     (OwChunk *c, const CityLot *lot);
void      town_shell         (const Frame *f);
void      town_to_street     (CraftOverworld *ow, const CityCell *cell, gint x, gint z, gint *sx, gint *sz);
gint      town_line_near     (const gint *pos, const gint *half, gint n, gint s);
gboolean  town_segment       (const TownPlan *p, guint axis, gint line, gint j);
void      town_raw           (const Frame *f, gint u, gint y, gint v, guint16 id);
gint      city_pick_blueprint(OwCity *city, const CityLot *lot);
const gchar *city_zone_name  (guint zone);
void      town_lots         (CraftOverworld *ow, const CityCell *cell, GArray *out);
gboolean  town_route        (CraftOverworld *ow, const CityCell *cell, gint x0, gint z0, gint x1, gint z1, GArray *out);

/* craft-overworld-under.c (0.69) */
void         town_under_plan    (TownPlan *p, CityClass cls);
gboolean     town_under_open    (const TownPlan *p, gint sx, gint sz);
void         town_under_draw    (OwChunk *c, const CityCell *cell);
const gchar *town_under_describe(CraftOverworld *ow, const CityCell *cell, gint x, gint y, gint z);
void         town_cellar_plan   (Frame *f);
gboolean     town_cellar_keeps  (const Frame *f, gint u, gint v);
void         town_cellar        (const Frame *f);

/* craft-overworld-line.c (0.75) */
gboolean craft_overworld_line_load       (OwCity *city, const gchar *path, GError **error);
void     craft_overworld_line_free       (OwLine *line);
gint     craft_overworld_line_lead       (gint at);
gboolean craft_overworld_line_row        (const OwCity *city, gint cj);
guint    craft_overworld_line_zone       (const OwCity *city, gint ci);
void     craft_overworld_line_class      (CraftOverworld *ow, CityCell *cell);
void     craft_overworld_line_place      (CraftOverworld *ow, CityCell *cell);
gint     craft_overworld_line_height     (CraftOverworld *ow, gint x, gint z, gint natural, gint h);
gboolean craft_overworld_line_claims     (CraftOverworld *ow, gint x, gint z, gint margin);
gboolean craft_overworld_line_takes      (CraftOverworld *ow, const CityCell *cell, const CityLot *lot);
void     craft_overworld_line_roofs      (CraftOverworld *ow, gint x0, gint z0, gint16 *roof);
void     craft_overworld_line_build      (OwChunk *c);
gint     craft_overworld_line_rows       (const OwCity *city);
void     craft_overworld_line_turns      (CraftOverworld *ow, gint x, gint z, gint reach, gint rows, GArray *out);
gchar   *craft_overworld_line_describe   (CraftOverworld *ow, gint x, gint z);
void     craft_overworld_line_pieces     (CraftOverworld *ow, gint ci, gint cj, GArray *out);
gboolean craft_overworld_line_stop       (CraftOverworld *ow, gint ci, gint cj, CraftLineStop *out);
gboolean craft_overworld_line_stock      (CraftOverworld *ow, gint ci, gint cj, guint n, CraftLineStock *out);
gboolean craft_overworld_line_lock       (CraftOverworld *ow, gint ci, gint cj, CraftLineLock *out);
gdouble  craft_overworld_line_distance   (CraftOverworld *ow, gint x, gint z);
void     craft_overworld_line_zone_values(CraftOverworld *ow, gint ci, guint *zone, gdouble *loot, gdouble *danger);

G_END_DECLS

#endif /* CRAFT_OVERWORLD_CITY_PRIVATE_H */
