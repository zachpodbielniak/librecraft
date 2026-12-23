/* craft-spills.c - crude oil loose on the ground: soaking in, staining, spreading, cleaning up (0.46)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Crude oil is a simulated fluid (craft-fluids.c).  This file is what
 * happens when it ends up on the ground, by the rules in data/spills.yaml:
 *
 *   on porous ground  (grass, dirt, sand, gravel, farmland...) it soaks
 *                     in at the ground's rate.  A block holding `stain` mB
 *                     turns stained; every game day a block holding enough
 *                     passes a share down (and a little sideways) into the
 *                     porous ground around it, so a spill left alone goes
 *                     deeper and wider.  Stained ground soaked through for
 *                     `soaked-days` becomes oil-soaked, and after `tar-days`
 *                     tar.  Bacteria eat a share of the oil in merely
 *                     stained ground every day: a light stain recovers on
 *                     its own, a soaked one never does (dig it out).
 *   on sealed ground  (concrete, asphalt, steel, brick, stone...) it cannot
 *                     soak in: a thin still puddle settles as an oil film
 *                     that sawdust or a pressure washer cleans up.
 *   plants            on stained ground die and drop nothing.
 *   fire              lights oil and stained ground; burnt stained ground
 *                     is scorched earth.
 *
 * State: one table, kept by the server under its own mutex (regions touch
 * it from their threads), of the cells that matter: oil fluid cells being
 * watched (WATCH), stained ground and how much oil it holds (GROUND), oil
 * films (FILM), and oil waiting to be poured where a tank was broken
 * (POUR).  Each region works only the cells in its own loaded chunks, once
 * a second, so no region ever touches another's shard.  The table is saved
 * as spills.yaml in the world (world format 23).
 *
 * Open oil pools (overworld2) are fluid source cells: they never run dry
 * while uncapped, so their stain keeps spreading while players are near.
 * A wellhead cap turns a pool's cells into ordinary, finite oil.
 */

#define G_LOG_DOMAIN "Librecraft"

#include "craft-server-private.h"

#include <yaml-glib.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>

#define SPILLS_YAML    "spills.yaml"
#define TICK_EVERY     (20)        /* region ticks between spill passes */
#define DAY            (24000)     /* game ticks in a day */
#define MAX_DAYS_STEP  (60)        /* days one pass may catch up (a /time jump) */
#define MAX_CELLS      (200000)    /* cells the table may hold */
#define MAX_PER_PASS   (4096)      /* cells one region works per pass (in turn) */
#define MAX_WORK       (20000)     /* day steps one pass may take, all cells together */
#define MAX_COORD      (2097151)   /* craft_block_key packs 22 bits of x and z */
#define CAP_FILL       (512)       /* cells a wellhead cap closes */
#define USE_REACH      (5.0)
#define EYE            (1.62)
#define TICKS_PER_SEC  (20.0)

typedef enum
{
	CELL_WATCH,   /* an oil fluid cell resting on the ground */
	CELL_GROUND,  /* stained (or soaked, or tar) ground and its oil */
	CELL_FILM,    /* an oil film block on a sealed floor */
	CELL_POUR     /* oil to pour here (a broken tank) */
} CellKind;

typedef struct
{
	CellKind kind;
	guint32  oil;      /* mB in the ground, the film, or to pour */
	guint64  since;    /* world time the ground first stained */
	guint64  updated;  /* world time it was last worked */
	gboolean source;   /* fed by a pool: never runs out */
} Cell;

typedef struct
{
	guint   soak;     /* mB a second */
	guint16 stained;  /* what it becomes */
} Porous;

typedef struct
{
	guint16 soaked;   /* next stage (0: none) */
	guint16 tar;      /* the stage after soaked (0: none) */
	guint16 clean;    /* what it recovers to (0: never) */
	guint8  level;    /* 1 stained, 2 soaked, 3 tar */
} Stage;

struct _CraftSpills
{
	/* recursive: a pass pours oil, which registers it.  Lock order: nothing
	 * that holds this lock takes another lock of the server's, and nothing
	 * holding another server lock calls into this file */
	GRecMutex   lock;
	GHashTable *cells;   /* gint64 key → Cell */
	GHashTable *chunks;  /* gint64 chunk key → GHashTable set of cell keys (gint64) */
	gboolean    full_logged;
	guint       work;    /* day steps taken in the current pass */

	/* the rules (data/spills.yaml), fixed after load */
	GHashTable *porous;  /* block id → Porous */
	GHashTable *stages;  /* block id → Stage */
	GHashTable *sealed;  /* block id set */
	guint       stain;
	guint       film_max;
	guint       soaked_days;
	guint       soaked_oil;
	guint       tar_days;
	guint       spread_oil;
	gdouble     spread_down;
	gdouble     spread_side;
	gdouble     decay;
	guint       clean_below;
	gboolean    kill_plants;
	guint       absorb;
	gint        wash_radius;
	gdouble     watch_range;

	/* block ids */
	guint16     oil;
	guint16     film;
	guint16     scorched;
	guint16     dirt;
	guint16     dead_bush;
	gboolean    pools;    /* the world's generator opens pools */
};

/* ── keys ────────────────────────────────────────────────────────────── */

static void
unkey(
	gint64  key,
	gint   *x,
	gint   *y,
	gint   *z
){
	craft_block_key_to_pos(key, x, y, z);
}

static gint64 *
key_new(
	gint x,
	gint y,
	gint z
){
	gint64 *k = g_new(gint64, 1);

	*k = craft_block_key(x, y, z);
	return k;
}

/* the chunk a cell is in, as a key of the chunk index */
static gint64
chunk_key_of(
	gint x,
	gint y,
	gint z
){
	return craft_block_key(x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT);
}

/* a cell into the table and the chunk index (lock held) */
static void
cell_insert(
	CraftSpills *sp,
	gint         x,
	gint         y,
	gint         z,
	gpointer     cell
){
	gint64 ck = chunk_key_of(x, y, z);
	GHashTable *set = g_hash_table_lookup(sp->chunks, &ck);

	g_hash_table_insert(sp->cells, key_new(x, y, z), cell);
	if (set == NULL)
	{
		gint64 *k = g_new(gint64, 1);

		*k = ck;
		set = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
		g_hash_table_insert(sp->chunks, k, set);
	}
	g_hash_table_add(set, key_new(x, y, z));
}

/* a cell out of the table and the chunk index (lock held) */
static void
cell_remove(
	CraftSpills *sp,
	gint64       key
){
	gint x;
	gint y;
	gint z;
	gint64 ck;
	GHashTable *set;

	craft_block_key_to_pos(key, &x, &y, &z);
	ck = chunk_key_of(x, y, z);
	g_hash_table_remove(sp->cells, &key);
	set = g_hash_table_lookup(sp->chunks, &ck);
	if (set != NULL)
	{
		g_hash_table_remove(set, &key);
		if (g_hash_table_size(set) == 0)
			g_hash_table_remove(sp->chunks, &ck);
	}
}

/* ── the rules ───────────────────────────────────────────────────────── */

static guint16
block_named(
	CraftServer *self,
	const gchar *name
){
	return (name != NULL) ? lrg_voxel_block_registry_lookup(self->registry, name) : 0;
}

static const gchar *
scalar(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = (m != NULL) ? yaml_mapping_get_member(m, key) : NULL;

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_string(n) : NULL;
}

static gdouble
number(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback
){
	const gchar *s = scalar(m, key);

	return (s != NULL && s[0] != '\0') ? g_ascii_strtod(s, NULL) : fallback;
}

/* reads data/spills.yaml; unknown blocks are warned about and skipped */
static gboolean
load_rules(
	CraftServer  *self,
	CraftSpills  *sp,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "spills.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlMapping *map;
	YamlSequence *seq;
	guint i;

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (top == NULL)
		return TRUE;
	map = yaml_mapping_get_mapping_member(top, "porous");
	for (i = 0; map != NULL && i < yaml_mapping_get_size(map); i++)
	{
		YamlNode *v = yaml_mapping_get_value(map, i);
		YamlMapping *m = (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(v) : NULL;
		guint16 id = block_named(self, yaml_mapping_get_key(map, i));
		Porous *p;

		if (id == 0 || block_named(self, scalar(m, "stained")) == 0)
		{
			g_warning("%s: porous %s: unknown block", path, yaml_mapping_get_key(map, i));
			continue;
		}
		p = g_new0(Porous, 1);
		p->soak = (guint)CLAMP(number(m, "soak", 20.0), 1.0, 10000.0);
		p->stained = block_named(self, scalar(m, "stained"));
		g_hash_table_replace(sp->porous, GUINT_TO_POINTER((guint)id), p);
	}
	map = yaml_mapping_get_mapping_member(top, "stages");
	for (i = 0; map != NULL && i < yaml_mapping_get_size(map); i++)
	{
		YamlNode *v = yaml_mapping_get_value(map, i);
		YamlMapping *m = (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(v) : NULL;
		guint16 id = block_named(self, yaml_mapping_get_key(map, i));
		Stage *st;

		if (id == 0)
		{
			g_warning("%s: stage %s: unknown block", path, yaml_mapping_get_key(map, i));
			continue;
		}
		st = g_new0(Stage, 1);
		st->soaked = block_named(self, scalar(m, "soaked"));
		st->tar = block_named(self, scalar(m, "tar"));
		st->clean = block_named(self, scalar(m, "clean"));
		g_hash_table_replace(sp->stages, GUINT_TO_POINTER((guint)id), st);
	}
	/* the levels: stained blocks have a clean block, soaked ones a tar, tar none */
	{
		GHashTableIter it;
		gpointer k;
		gpointer v;

		g_hash_table_iter_init(&it, sp->stages);
		while (g_hash_table_iter_next(&it, &k, &v))
		{
			Stage *st = v;

			st->level = st->clean != 0 ? 1 : st->tar != 0 ? 2 : 3;
		}
	}
	seq = yaml_mapping_get_sequence_member(top, "sealed");
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq); i++)
	{
		YamlNode *n = yaml_sequence_get_element(seq, i);
		guint16 id = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? block_named(self, yaml_node_get_string(n)) : 0;

		if (id != 0)
			g_hash_table_add(sp->sealed, GUINT_TO_POINTER((guint)id));
	}
	sp->stain = (guint)CLAMP(number(top, "stain", sp->stain), 0.0, 1000000.0);
	sp->film_max = (guint)CLAMP(number(top, "film-max", sp->film_max), 0.0, 1000000.0);
	sp->soaked_days = (guint)CLAMP(number(top, "soaked-days", sp->soaked_days), 0.0, 1000000.0);
	sp->soaked_oil = (guint)CLAMP(number(top, "soaked-oil", sp->soaked_oil), 0.0, 1000000.0);
	sp->tar_days = (guint)CLAMP(number(top, "tar-days", sp->tar_days), 0.0, 1000000.0);
	sp->spread_oil = (guint)CLAMP(number(top, "spread-oil", sp->spread_oil), 0.0, 1000000.0);
	sp->spread_down = CLAMP(number(top, "spread-down", sp->spread_down), 0.0, 1.0);
	sp->spread_side = CLAMP(number(top, "spread-side", sp->spread_side), 0.0, 0.25);
	sp->decay = CLAMP(number(top, "decay", sp->decay), 0.0, 1.0);
	sp->clean_below = (guint)CLAMP(number(top, "clean-below", sp->clean_below), 0.0, 1000000.0);
	sp->absorb = (guint)CLAMP(number(top, "absorb", sp->absorb), 1.0, 100000.0);
	sp->wash_radius = (gint)CLAMP(number(top, "wash-radius", sp->wash_radius), 0.0, 4.0);
	if (scalar(top, "kill-plants") != NULL)
		sp->kill_plants = g_ascii_strcasecmp(scalar(top, "kill-plants"), "true") == 0;
	map = yaml_mapping_get_mapping_member(top, "pools");
	sp->watch_range = number(map, "watch-range", sp->watch_range);
	return TRUE;
}

/**
 * craft_spills_init: (skip)
 * @self: the server (its registry loaded, its weather set up)
 * @error: (nullable): a broken data/spills.yaml
 *
 * Reads the rules and makes oil, films and stained ground flammable.
 *
 * Returns: %FALSE on a broken file
 */
gboolean
craft_spills_init(
	CraftServer  *self,
	GError      **error
){
	CraftSpills *sp = g_new0(CraftSpills, 1);
	GHashTableIter it;
	gpointer k;

	g_rec_mutex_init(&sp->lock);
	sp->cells = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	sp->chunks = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, (GDestroyNotify)g_hash_table_unref);
	sp->porous = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	sp->stages = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	sp->sealed = g_hash_table_new(g_direct_hash, g_direct_equal);
	sp->stain = 100;
	sp->film_max = 200;
	sp->soaked_days = 3;
	sp->soaked_oil = 400;
	sp->tar_days = 10;
	sp->spread_oil = 500;
	sp->spread_down = 0.5;
	sp->spread_side = 0.06;
	sp->decay = 0.12;
	sp->clean_below = 40;
	sp->kill_plants = TRUE;
	sp->absorb = 250;
	sp->wash_radius = 2;
	sp->watch_range = 64.0;
	sp->oil = block_named(self, "crude_oil");
	sp->film = block_named(self, "oil_film");
	sp->scorched = block_named(self, "scorched_earth");
	sp->dirt = block_named(self, "dirt");
	sp->dead_bush = block_named(self, "dead_bush");
	self->spills = sp;
	if (!load_rules(self, sp, error))
		return FALSE;
	/* oil, films and stained ground burn (fires on top of them) */
	if (self->weather.flammable != NULL)
	{
		if (sp->oil != 0)
			g_hash_table_add(self->weather.flammable, GUINT_TO_POINTER((guint)sp->oil));
		if (sp->film != 0)
			g_hash_table_add(self->weather.flammable, GUINT_TO_POINTER((guint)sp->film));
		g_hash_table_iter_init(&it, sp->stages);
		while (g_hash_table_iter_next(&it, &k, NULL))
			g_hash_table_add(self->weather.flammable, k);
	}
	return TRUE;
}

/**
 * craft_spills_free: (skip)
 * @self: the server
 */
void
craft_spills_free(
	CraftServer *self
){
	CraftSpills *sp = self->spills;

	if (sp == NULL)
		return;
	g_hash_table_unref(sp->chunks);
	g_hash_table_unref(sp->cells);
	g_hash_table_unref(sp->porous);
	g_hash_table_unref(sp->stages);
	g_hash_table_unref(sp->sealed);
	g_rec_mutex_clear(&sp->lock);
	g_free(sp);
	self->spills = NULL;
}

/**
 * craft_spills_is_porous: (skip)
 * @self: the server
 * @id: a block
 *
 * Returns: whether oil soaks into @id
 */
gboolean
craft_spills_is_porous(
	CraftServer *self,
	guint16      id
){
	return self->spills != NULL && g_hash_table_contains(self->spills->porous, GUINT_TO_POINTER((guint)id));
}

/**
 * craft_spills_stage_of: (skip)
 * @self: the server
 * @id: a block
 *
 * Returns: 0 for clean ground, 1 stained, 2 soaked, 3 tar
 */
guint
craft_spills_stage_of(
	CraftServer *self,
	guint16      id
){
	Stage *st = (self->spills != NULL) ? g_hash_table_lookup(self->spills->stages, GUINT_TO_POINTER((guint)id)) : NULL;

	return st != NULL ? st->level : 0u;
}

/* ── the table ───────────────────────────────────────────────────────── */

/* the cell at a key, made when @make (lock held) */
static Cell *
cell_at(
	CraftSpills *sp,
	gint         x,
	gint         y,
	gint         z,
	CellKind     kind,
	gboolean     make,
	guint64      now
){
	gint64 key = craft_block_key(x, y, z);
	Cell *c = g_hash_table_lookup(sp->cells, &key);

	if (c != NULL || !make)
		return c;
	if (g_hash_table_size(sp->cells) >= MAX_CELLS)
	{
		if (!sp->full_logged)
			g_warning("oil spills: %u cells tracked, the most there may be: new spills are not tracked", MAX_CELLS);
		sp->full_logged = TRUE;
		return NULL;
	}
	c = g_new0(Cell, 1);
	c->kind = kind;
	c->since = now;
	c->updated = now;
	cell_insert(sp, x, y, z, c);
	return c;
}

/**
 * craft_spills_watch: (skip)
 * @self: the server
 * @x: block X of an oil fluid cell
 * @y: block Y
 * @z: block Z
 *
 * The fluid simulation moved oil into this cell: work it from the next
 * pass (any thread).
 */
void
craft_spills_watch(
	CraftServer *self,
	gint         x,
	gint         y,
	gint         z
){
	CraftSpills *sp = self->spills;

	if (sp == NULL)
		return;
	g_rec_mutex_lock(&sp->lock);
	cell_at(sp, x, y, z, CELL_WATCH, TRUE, craft_server_get_level_time(self));
	g_rec_mutex_unlock(&sp->lock);
}

/**
 * craft_spills_queue: (skip)
 * @self: the server
 * @x: block X where oil escaped (a broken tank)
 * @y: block Y
 * @z: block Z
 * @amount: mB of crude
 *
 * Oil to pour here on the next pass (it cannot be poured while the block
 * that held it is still being removed).
 */
void
craft_spills_queue(
	CraftServer *self,
	gint         x,
	gint         y,
	gint         z,
	guint        amount
){
	CraftSpills *sp = self->spills;
	Cell *c;

	if (sp == NULL || amount == 0 || !craft_config_get_boolean(self->config, "server.oil.spills"))
		return;
	g_rec_mutex_lock(&sp->lock);
	c = cell_at(sp, x, y, z, CELL_POUR, TRUE, craft_server_get_level_time(self));
	/* stained ground or a film keeps its history: the oil goes a block up */
	if (c != NULL && c->kind != CELL_WATCH && c->kind != CELL_POUR)
		c = cell_at(sp, x, y + 1, z, CELL_POUR, TRUE, craft_server_get_level_time(self));
	if (c != NULL && (c->kind == CELL_WATCH || c->kind == CELL_POUR))
	{
		c->kind = CELL_POUR;
		c->oil = (guint32)MIN((guint64)c->oil + amount, (guint64)G_MAXUINT32);
	}
	g_rec_mutex_unlock(&sp->lock);
}

/* ── working the cells ───────────────────────────────────────────────── */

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

/* a plant (or crop) on stained ground dies: it is gone, nothing drops */
static void
kill_plant_above(
	CraftServer     *self,
	CraftSpills     *sp,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 above;

	if (!sp->kill_plants || !loaded(region, x, y + 1, z))
		return;
	above = lrg_voxel_world_get_voxel(region->world, x, y + 1, z);
	if (above == LRG_VOXEL_AIR || above == sp->oil || above == sp->film || above == sp->dead_bush ||
	    above == self->weather.fire || craft_fluid_is_fluid(self, above) ||
	    lrg_voxel_block_registry_is_collidable(self->registry, above))
		return;
	set_block(self, region, x, y + 1, z, LRG_VOXEL_AIR, 0);
}

/* can a cell at (x, y, z) be tracked (it is, or the table has room)? */
static gboolean
trackable(
	CraftSpills *sp,
	gint         x,
	gint         y,
	gint         z
){
	gint64 key = craft_block_key(x, y, z);

	return g_hash_table_contains(sp->cells, &key) || g_hash_table_size(sp->cells) < MAX_CELLS;
}

/* oil into porous (or already stained) ground at (x, y, z); stains it when
 * it holds enough.  Returns what it took (all: ground takes any amount) */
static guint
into_ground(
	CraftServer     *self,
	CraftSpills     *sp,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint            amount,
	guint64          now
){
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	Porous *p = g_hash_table_lookup(sp->porous, GUINT_TO_POINTER((guint)id));
	Cell *c;

	if (amount == 0 || (p == NULL && !g_hash_table_contains(sp->stages, GUINT_TO_POINTER((guint)id))))
		return 0;
	c = cell_at(sp, x, y, z, CELL_GROUND, TRUE, now);
	if (c == NULL)
		return 0;
	if (c->kind != CELL_GROUND)
	{
		c->kind = CELL_GROUND;
		c->oil = 0;
		c->since = now;
		c->updated = now;
	}
	c->oil = (guint32)MIN((guint64)c->oil + amount, 100000u);
	/* enough of it: the ground stains, and what grew on it dies */
	if (p != NULL && c->oil >= sp->stain)
	{
		c->since = now;
		set_block(self, region, x, y, z, p->stained, 0);
		kill_plant_above(self, sp, region, x, y, z);
	}
	return amount;
}

/* a watched oil cell: soak into porous ground (and sideways into ground
 * beside a pool's edge), or settle as a film on a sealed floor.  Returns
 * FALSE when the cell is no longer worth watching */
static gboolean
work_watch(
	CraftServer     *self,
	CraftSpills     *sp,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	Cell            *c,
	guint64          now
){
	static const gint side[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	guint16 state;
	guint16 below;
	gdouble seconds = (gdouble)(now - MIN(c->updated, now)) / TICKS_PER_SEC;
	guint amount;
	Porous *p;
	guint i;

	if (id != sp->oil)
		return FALSE;
	c->updated = now;
	if (seconds <= 0.0)
		return TRUE;
	seconds = MIN(seconds, 600.0);
	state = lrg_voxel_world_get_state(region->world, x, y, z);
	amount = lrg_voxel_fluid_state_get_amount(state);
	c->source = lrg_voxel_fluid_state_is_source(state);
	if (!loaded(region, x, y - 1, z))
		return TRUE;
	below = lrg_voxel_world_get_voxel(region->world, x, y - 1, z);
	p = g_hash_table_lookup(sp->porous, GUINT_TO_POINTER((guint)below));

	/* 1. into the ground below: porous, or stained already (it keeps drinking) */
	if (p != NULL || craft_spills_stage_of(self, below) == 1 || craft_spills_stage_of(self, below) == 2)
	{
		guint rate = (p != NULL) ? p->soak : 10u;
		guint want = (guint)MIN((gdouble)amount, rate * seconds);
		guint took;

		if (want == 0 || !trackable(sp, x, y - 1, z))
			return TRUE;
		took = craft_fluids_take(self, region, x, y, z, sp->oil, want);
		if (took == 0 && amount <= want)
		{
			/* the last of it: the cell goes into the ground whole */
			set_block(self, region, x, y, z, LRG_VOXEL_AIR, 0);
			took = amount;
		}
		into_ground(self, sp, region, x, y - 1, z, took, now);
	}
	/* 2. a sealed floor: a thin still puddle settles as a film */
	else if (g_hash_table_contains(sp->sealed, GUINT_TO_POINTER((guint)below)))
	{
		if (amount <= sp->film_max && !c->source && sp->film != 0 &&
		    lrg_voxel_fluid_state_get_flow(state) == LRG_VOXEL_FLUID_FLOW_NONE)
		{
			Cell *f;

			set_block(self, region, x, y, z, sp->film, 0);
			/* the film is the oil: a film is a box block that could hold
			 * fluid, and the crude must not linger in it */
			lrg_voxel_world_set_fluid(region->world, x, y, z, LRG_VOXEL_AIR, 0);
			f = cell_at(sp, x, y, z, CELL_FILM, TRUE, now);
			if (f != NULL)
			{
				f->kind = CELL_FILM;
				f->oil = amount;
			}
			return TRUE;
		}
	}
	/* 3. oil wicks sideways into the ground at its edge (a pool's rim) */
	for (i = 0; i < 4; i++)
	{
		gint nx = x + side[i][0];
		gint nz = z + side[i][1];
		guint16 n;

		if (!loaded(region, nx, y, nz))
			continue;
		n = lrg_voxel_world_get_voxel(region->world, nx, y, nz);
		if ((g_hash_table_contains(sp->porous, GUINT_TO_POINTER((guint)n)) || craft_spills_stage_of(self, n) == 1) &&
		    trackable(sp, nx, y, nz))
		{
			guint want = (guint)MIN(50.0, 2.0 * seconds);
			guint took = c->source ? want : craft_fluids_take(self, region, x, y, z, sp->oil, want);

			into_ground(self, sp, region, nx, y, nz, took, now);
		}
	}
	return TRUE;
}

/* is a player of this region within the pools' watch range? */
static gboolean
player_near(
	CraftSpills     *sp,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		gdouble dx = s->pos[0] - x;
		gdouble dy = s->pos[1] - y;
		gdouble dz = s->pos[2] - z;

		if (dx * dx + dy * dy + dz * dz <= sp->watch_range * sp->watch_range)
			return TRUE;
	}
	return FALSE;
}

/* stained ground: day by day it spreads, ages and (if only stained)
 * recovers.  Returns FALSE when the cell is done with */
static gboolean
work_ground(
	CraftServer     *self,
	CraftSpills     *sp,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	Cell            *c,
	guint64          now
){
	static const gint side[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	Stage *st = g_hash_table_lookup(sp->stages, GUINT_TO_POINTER((guint)id));
	guint days;
	guint d;

	/* dug out, burnt or replaced: nothing left to track */
	if (st == NULL && !g_hash_table_contains(sp->porous, GUINT_TO_POINTER((guint)id)))
		return FALSE;
	/* time set back (/time set): start counting again from now */
	if (c->updated > now)
		c->updated = now;
	if (now - c->updated < DAY || sp->work >= MAX_WORK)
		return TRUE;
	days = (guint)MIN((now - c->updated) / DAY, (guint64)MAX_DAYS_STEP);
	days = MIN(days, MAX_WORK - sp->work);
	sp->work += days;
	c->updated += (guint64)days * DAY;
	for (d = 0; d < days; d++)
	{
		guint16 cur = lrg_voxel_world_get_voxel(region->world, x, y, z);
		guint level;

		st = g_hash_table_lookup(sp->stages, GUINT_TO_POINTER((guint)cur));
		level = st != NULL ? st->level : 0u;
		/* 1. a pool keeps the ground under it full (while a player is near) */
		if (c->source && player_near(sp, region, x, y, z))
			c->oil = MAX(c->oil, 1000u);
		/* 2. spreading: a block holds `spread-oil` (it is saturated); what it
		 * holds over that seeps on, mostly down and a little sideways */
		if (c->oil > sp->spread_oil)
		{
			guint excess = c->oil - sp->spread_oil;
			gdouble total = sp->spread_down + 4.0 * sp->spread_side;
			/* the shares never add up to more than the excess */
			gdouble norm = total > 1.0 ? 1.0 / total : 1.0;
			guint down = (guint)(excess * sp->spread_down * norm);
			guint i;

			if (loaded(region, x, y - 1, z) && into_ground(self, sp, region, x, y - 1, z, down, now) > 0)
				c->oil -= down;
			for (i = 0; i < 4; i++)
			{
				guint share = (guint)(excess * sp->spread_side * norm);

				if (share > 0 && loaded(region, x + side[i][0], y, z + side[i][1]) &&
				    into_ground(self, sp, region, x + side[i][0], y, z + side[i][1], share, now) > 0)
					c->oil -= share;
			}
		}
		/* 3. ageing: soaked through, then tar */
		if (level == 1 && st->soaked != 0 && c->oil >= sp->soaked_oil && now - c->since >= (guint64)sp->soaked_days * DAY)
			set_block(self, region, x, y, z, st->soaked, 0);
		else if (level == 2 && st->tar != 0 && now - c->since >= (guint64)sp->tar_days * DAY)
		{
			/* tar is the end: nothing more happens to it, it leaves the table */
			set_block(self, region, x, y, z, st->tar, 0);
			return FALSE;
		}
		/* 4. bacteria eat a light stain (one under the soaked mark); a clean
		 * block is let go */
		else if (level == 1 && !c->source && c->oil < sp->soaked_oil)
		{
			c->oil -= (guint)(c->oil * sp->decay);
			if (c->oil < sp->clean_below)
			{
				if (st->clean != 0)
					set_block(self, region, x, y, z, st->clean, 0);
				return FALSE;
			}
		}
		if (level == 0 && c->oil < sp->stain)
			return c->oil > 0;   /* a trace in clean ground: keep it a while, it may stain yet */
		if (level >= 3)
			return FALSE;
		if (level >= 1)
			kill_plant_above(self, sp, region, x, y, z);
	}
	return TRUE;
}

/* oil waiting to be poured (a broken tank): into the cell and its neighbours */
static gboolean
work_pour(
	CraftServer     *self,
	CraftSpills     *sp,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	Cell            *c
){
	gint r;

	for (r = 0; r <= 2 && c->oil > 0; r++)
	{
		gint dx;
		gint dz;

		for (dz = -r; dz <= r && c->oil > 0; dz++)
			for (dx = -r; dx <= r && c->oil > 0; dx++)
			{
				guint part = MIN(c->oil, (guint)LRG_VOXEL_FLUID_FULL);

				if ((ABS(dx) != r && ABS(dz) != r) || !loaded(region, x + dx, y, z + dz))
					continue;
				if (craft_fluids_pour(self, region, x + dx, y, z + dz, sp->oil, part))
					c->oil -= part;
			}
	}
	/* what found no room is lost (it was a small tank or a crowded place);
	 * the cell itself is watched from now on, like any oil that arrived */
	c->kind = CELL_WATCH;
	c->oil = 0;
	c->updated = craft_server_get_level_time(self);
	return lrg_voxel_world_get_voxel(region->world, x, y, z) == sp->oil;
}

/**
 * craft_spills_tick: (skip)
 * @self: the server
 * @region: a region (its thread)
 *
 * Once a second: works the cells in this region's loaded chunks.
 */
void
craft_spills_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	CraftSpills *sp = self->spills;
	g_autoptr(GArray) keys = NULL;
	GHashTableIter it;
	gpointer k;
	gpointer v;
	guint64 now;
	guint i;

	if (sp == NULL || sp->oil == 0 || !craft_config_get_boolean(self->config, "server.oil.spills"))
		return;
	region->spill_ticks++;
	if (region->spill_ticks % TICK_EVERY != 0)
		return;
	now = craft_server_get_level_time(self);
	keys = g_array_new(FALSE, FALSE, sizeof(gint64));
	g_rec_mutex_lock(&sp->lock);
	sp->work = 0;
	/* 1. this region's cells, found by chunk (the others belong to other
	 * threads' shards); with more than a pass's worth, a different window
	 * of them each pass, so none starves */
	g_hash_table_iter_init(&it, sp->chunks);
	while (g_hash_table_iter_next(&it, &k, &v))
	{
		gint cx;
		gint cy;
		gint cz;
		GHashTableIter ci;
		gpointer ck;

		craft_block_key_to_pos(*(gint64 *)k, &cx, &cy, &cz);
		if (!lrg_voxel_world_has_chunk(region->world, cx, cy, cz))
			continue;
		g_hash_table_iter_init(&ci, v);
		while (g_hash_table_iter_next(&ci, &ck, NULL))
			g_array_append_val(keys, *(gint64 *)ck);
	}
	if (keys->len > MAX_PER_PASS)
	{
		guint start = (guint)((region->spill_ticks / TICK_EVERY) * MAX_PER_PASS % keys->len);
		guint n;

		for (n = 0; n < MAX_PER_PASS; n++)
			g_array_index(keys, gint64, n) = g_array_index(keys, gint64, (start + n) % keys->len);
		g_array_set_size(keys, MAX_PER_PASS);
	}
	/* 2. work them; a cell done with leaves the table */
	for (i = 0; i < keys->len; i++)
	{
		gint64 key = g_array_index(keys, gint64, i);
		Cell *c = g_hash_table_lookup(sp->cells, &key);
		gboolean keep = TRUE;
		gint x;
		gint y;
		gint z;

		if (c == NULL)
			continue;
		unkey(key, &x, &y, &z);
		switch (c->kind)
		{
		case CELL_WATCH:
			keep = work_watch(self, sp, region, x, y, z, c, now);
			break;
		case CELL_GROUND:
			keep = work_ground(self, sp, region, x, y, z, c, now);
			break;
		case CELL_FILM:
			keep = lrg_voxel_world_get_voxel(region->world, x, y, z) == sp->film;
			break;
		case CELL_POUR:
			keep = work_pour(self, sp, region, x, y, z, c);
			break;
		}
		/* a cell may have been replaced by another kind while it was worked */
		if (!keep && g_hash_table_lookup(sp->cells, &key) == c)
			cell_remove(sp, key);
	}
	g_rec_mutex_unlock(&sp->lock);
}

/* ── pools ───────────────────────────────────────────────────────────── */

/**
 * craft_spills_chunk_arrived: (skip)
 * @self: the server
 * @region: the region the chunk is now in
 * @cx: chunk X
 * @cy: chunk Y
 * @cz: chunk Z
 *
 * An open oil pool (overworld2) reaching into this chunk: its surface
 * oil cells are watched, so the pool keeps feeding the ground around it.
 */
void
craft_spills_chunk_arrived(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             cx,
	gint             cy,
	gint             cz
){
	CraftSpills *sp = self->spills;
	gint x0 = cx * CRAFT_CHUNK_SIZE;
	gint y0 = cy * CRAFT_CHUNK_SIZE;
	gint z0 = cz * CRAFT_CHUNK_SIZE;
	gint cell_x;
	gint cell_z;
	gint dx;
	gint dz;
	guint64 now;

	if (sp == NULL || sp->oil == 0 || self->level == NULL || (g_strcmp0(self->level->generator, "overworld2") != 0 && g_strcmp0(self->level->generator, "city") != 0))
		return;
	cell_x = (x0 >= 0) ? x0 / CRAFT_OIL_CELL : -((-x0 - 1) / CRAFT_OIL_CELL) - 1;
	cell_z = (z0 >= 0) ? z0 / CRAFT_OIL_CELL : -((-z0 - 1) / CRAFT_OIL_CELL) - 1;
	now = craft_server_get_level_time(self);
	for (dz = -1; dz <= 1; dz++)
		for (dx = -1; dx <= 1; dx++)
		{
			CraftOilReservoir r;
			gint radius = 0;
			gint x;
			gint y;
			gint z;

			if (!craft_oil_reservoir_in_cell(self->level->seed, cell_x + dx, cell_z + dz, self->level->min_y, &r) ||
			    !craft_oil_reservoir_pool(self->level->seed, &r, &radius))
				continue;
			for (z = MAX(z0, r.center[2] - radius - 1); z <= MIN(z0 + CRAFT_CHUNK_SIZE - 1, r.center[2] + radius + 1); z++)
				for (x = MAX(x0, r.center[0] - radius - 1); x <= MIN(x0 + CRAFT_CHUNK_SIZE - 1, r.center[0] + radius + 1); x++)
					for (y = y0; y < y0 + CRAFT_CHUNK_SIZE; y++)
					{
						guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
						guint16 under;

						/* a pool's surface cell: oil from below (a source, not capped)
						 * with open air over it */
						if (id != sp->oil ||
						    !lrg_voxel_fluid_state_is_source(lrg_voxel_world_get_state(region->world, x, y, z)) ||
						    (y + 1 < y0 + CRAFT_CHUNK_SIZE &&
						     lrg_voxel_world_get_voxel(region->world, x, y + 1, z) != LRG_VOXEL_AIR))
							continue;
						g_rec_mutex_lock(&sp->lock);
						cell_at(sp, x, y, z, CELL_WATCH, TRUE, now);
						/* the soaked bed under the basin is fed by the pool */
						under = loaded(region, x, y - 2, z) ? lrg_voxel_world_get_voxel(region->world, x, y - 2, z) : LRG_VOXEL_AIR;
						if (craft_spills_stage_of(self, under) == 2)
						{
							Cell *g = cell_at(sp, x, y - 2, z, CELL_GROUND, TRUE, now);

							if (g != NULL && g->kind == CELL_GROUND)
							{
								g->source = TRUE;
								g->oil = MAX(g->oil, 1000u);
							}
						}
						g_rec_mutex_unlock(&sp->lock);
					}
		}
}

/* ── fire ────────────────────────────────────────────────────────────── */

/**
 * craft_spills_burnt: (skip)
 * @self: the server
 * @region: the region (its thread)
 * @x: block X of what burnt under a fire
 * @y: block Y
 * @z: block Z
 *
 * A fire burnt out on top of (x, y, z): stained ground becomes scorched
 * earth (its oil burnt off) and a film burns away.
 *
 * Returns: %TRUE when it was oil or stained ground (handled here)
 */
gboolean
craft_spills_burnt(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	CraftSpills *sp = self->spills;
	guint16 id;
	gint64 key = craft_block_key(x, y, z);

	if (sp == NULL)
		return FALSE;
	id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	if (craft_spills_stage_of(self, id) == 0 && id != sp->film && id != sp->oil)
		return FALSE;
	g_rec_mutex_lock(&sp->lock);
	cell_remove(sp, key);
	g_rec_mutex_unlock(&sp->lock);
	if (id == sp->film || id == sp->oil)
		set_block(self, region, x, y, z, LRG_VOXEL_AIR, 0);
	else if (sp->scorched != 0)
		set_block(self, region, x, y, z, sp->scorched, 0);
	return TRUE;
}

/* ── cleaning up ─────────────────────────────────────────────────────── */

static void
tell(
	CraftSession *s,
	const gchar  *text
){
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
}

/* the first cell along the player's view that is oil, a film or solid */
static gboolean
trace(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint            *out
){
	gdouble yaw = s->yaw * G_PI / 180.0;
	gdouble pitch = s->pitch * G_PI / 180.0;
	gdouble eye[3] = { s->pos[0], s->pos[1] + EYE, s->pos[2] };
	gdouble dir[3] = { -sin(yaw) * cos(pitch), sin(pitch), -cos(yaw) * cos(pitch) };
	gdouble t;

	for (t = 0.0; t <= USE_REACH; t += 0.05)
	{
		gint c[3] = { (gint)floor(eye[0] + dir[0] * t), (gint)floor(eye[1] + dir[1] * t), (gint)floor(eye[2] + dir[2] * t) };
		guint16 id;

		if (!loaded(region, c[0], c[1], c[2]) || c[1] < self->level->min_y || c[1] > self->level->max_y)
			return FALSE;
		id = lrg_voxel_world_get_voxel(region->world, c[0], c[1], c[2]);
		if (id == LRG_VOXEL_AIR)
			continue;
		if (id == self->spills->oil || id == self->spills->film || lrg_voxel_block_registry_is_collidable(self->registry, id))
		{
			memcpy(out, c, sizeof c);
			return TRUE;
		}
	}
	return FALSE;
}

static void
use_up_held(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	const gchar     *give
){
	CraftItemStack st = *craft_inventory_get(s->inventory, s->selected);

	if (s->mode != CRAFT_GAME_MODE_SURVIVAL)
		return;
	st.count = (guint16)(st.count > 0 ? st.count - 1 : 0);
	if (st.count == 0)
		craft_item_stack_clear(&st);
	craft_inventory_set(s->inventory, s->selected, &st);
	if (give != NULL)
	{
		CraftItemStack g = { craft_item_registry_lookup(self->items, give), 1, 0, 0 };

		if (g.item != CRAFT_ITEM_NONE && craft_inventory_add(s->inventory, &g) > 0)
			craft_region_spawn_item(self, region, s->pos, &g, NULL);
	}
	s->inv_dirty = TRUE;
}

/* wipes a film or a small amount of loose oil at c; FALSE when nothing there */
static gboolean
wipe(
	CraftServer     *self,
	CraftTickRegion *region,
	const gint      *c,
	guint            most
){
	CraftSpills *sp = self->spills;
	guint16 id = lrg_voxel_world_get_voxel(region->world, c[0], c[1], c[2]);
	gint64 key = craft_block_key(c[0], c[1], c[2]);

	if (id == sp->film)
	{
		lrg_voxel_world_set_fluid(region->world, c[0], c[1], c[2], LRG_VOXEL_AIR, 0);
		set_block(self, region, c[0], c[1], c[2], LRG_VOXEL_AIR, 0);
		g_rec_mutex_lock(&sp->lock);
		cell_remove(sp, key);
		g_rec_mutex_unlock(&sp->lock);
		return TRUE;
	}
	if (id == sp->oil)
	{
		guint16 state = lrg_voxel_world_get_state(region->world, c[0], c[1], c[2]);
		guint amount = lrg_voxel_fluid_state_get_amount(state);

		if (lrg_voxel_fluid_state_is_source(state))
			return FALSE;
		if (amount <= most)
			set_block(self, region, c[0], c[1], c[2], LRG_VOXEL_AIR, 0);
		else if (craft_fluids_take(self, region, c[0], c[1], c[2], sp->oil, most) == 0)
			return FALSE;
		return TRUE;
	}
	return FALSE;
}

/* a wellhead cap: the pool's source cells (connected oil) become finite */
static guint
cap_pool(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	const gint      *start
){
	static const gint around[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 0, 1 }, { 0, 0, -1 }, { 0, 1, 0 }, { 0, -1, 0 } };
	CraftSpills *sp = self->spills;
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	g_autoptr(GArray) queue = g_array_new(FALSE, FALSE, sizeof(gint) * 3);
	guint capped = 0;
	guint head = 0;

	g_array_append_vals(queue, start, 1);
	g_hash_table_add(seen, key_new(start[0], start[1], start[2]));
	while (head < queue->len && g_hash_table_size(seen) < CAP_FILL)
	{
		gint *c = &g_array_index(queue, gint, head * 3);
		gint p[3];
		guint16 state;
		guint i;

		memcpy(p, c, sizeof p);
		head++;
		state = lrg_voxel_world_get_state(region->world, p[0], p[1], p[2]);
		/* a cell in someone else's claim is left as it is (and not crossed) */
		if (!craft_claims_check(self, s, p[0], p[1], p[2], CRAFT_CLAIM_ACTION_BUILD))
			continue;
		if (lrg_voxel_fluid_state_is_source(state))
		{
			lrg_voxel_world_set_state(region->world, p[0], p[1], p[2],
			                          lrg_voxel_fluid_state_new(lrg_voxel_fluid_state_get_amount(state),
			                                                    lrg_voxel_fluid_state_get_flow(state), FALSE));
			/* the simulation takes it up again as ordinary oil */
			craft_fluids_wake(self, region, p[0], p[1], p[2]);
			capped++;
		}
		for (i = 0; i < 6; i++)
		{
			gint n[3] = { p[0] + around[i][0], p[1] + around[i][1], p[2] + around[i][2] };
			gint64 key = craft_block_key(n[0], n[1], n[2]);

			if (g_hash_table_contains(seen, &key) || !loaded(region, n[0], n[1], n[2]) ||
			    lrg_voxel_world_get_voxel(region->world, n[0], n[1], n[2]) != sp->oil)
				continue;
			g_hash_table_add(seen, key_new(n[0], n[1], n[2]));
			g_array_append_vals(queue, n, 1);
		}
	}
	/* the ground under it is no longer fed */
	g_rec_mutex_lock(&sp->lock);
	{
		GHashTableIter it;
		gpointer k;

		g_hash_table_iter_init(&it, seen);
		while (g_hash_table_iter_next(&it, &k, NULL))
		{
			gint x;
			gint y;
			gint z;
			Cell *g;
			gint64 below;

			unkey(*(gint64 *)k, &x, &y, &z);
			below = craft_block_key(x, y - 2, z);
			g = g_hash_table_lookup(sp->cells, &below);
			if (g != NULL)
				g->source = FALSE;
		}
	}
	g_rec_mutex_unlock(&sp->lock);
	return capped;
}

/**
 * craft_spills_use_item: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player using the held item
 *
 * Sawdust soaks up a film or loose oil (giving oily sawdust); a pressure
 * washer cleans films and oil off sealed floors around the block it is
 * aimed at; a wellhead cap closes an oil pool.  Claims apply.
 *
 * Returns: whether the held item was one of these (the use is consumed)
 */
gboolean
craft_spills_use_item(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftSpills *sp = self->spills;
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def = craft_item_stack_is_empty(held) ? NULL : craft_item_registry_get(self->items, held->item);
	gint c[3];

	if (sp == NULL || def == NULL || s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
		return FALSE;
	if (g_strcmp0(def->name, "sawdust") != 0 && g_strcmp0(def->name, "pressure_washer") != 0 &&
	    g_strcmp0(def->name, "wellhead_cap") != 0)
		return FALSE;
	if (!trace(self, region, s, c))
	{
		tell(s, "Nothing in reach to use it on.");
		return TRUE;
	}
	if (!craft_claims_check(self, s, c[0], c[1], c[2], CRAFT_CLAIM_ACTION_BUILD))
		return TRUE;

	/* sawdust: one handful soaks up a film or some loose oil */
	if (g_strcmp0(def->name, "sawdust") == 0)
	{
		gint above[3] = { c[0], c[1] + 1, c[2] };

		if (wipe(self, region, c, sp->absorb) ||
		    (loaded(region, above[0], above[1], above[2]) &&
		     craft_claims_check(self, s, above[0], above[1], above[2], CRAFT_CLAIM_ACTION_BUILD) &&
		     wipe(self, region, above, sp->absorb)))
			use_up_held(self, region, s, "oily_sawdust");
		else if (craft_spills_stage_of(self, lrg_voxel_world_get_voxel(region->world, c[0], c[1], c[2])) > 0)
			tell(s, "The oil has soaked into the ground: dig it out.");
		else
			tell(s, "There is no oil here to soak up.");
		return TRUE;
	}

	/* a pressure washer: films and oil off sealed floors around the target */
	if (g_strcmp0(def->name, "pressure_washer") == 0)
	{
		guint cleaned = 0;
		gint dx;
		gint dz;
		gint dy;

		if (craft_spills_stage_of(self, lrg_voxel_world_get_voxel(region->world, c[0], c[1], c[2])) > 0 ||
		    craft_spills_is_porous(self, lrg_voxel_world_get_voxel(region->world, c[0], c[1], c[2])))
		{
			tell(s, "Washing soil only drives the oil deeper: dig the stained ground out instead.");
			return TRUE;
		}
		for (dy = 0; dy <= 1; dy++)
			for (dz = -sp->wash_radius; dz <= sp->wash_radius; dz++)
				for (dx = -sp->wash_radius; dx <= sp->wash_radius; dx++)
				{
					gint p[3] = { c[0] + dx, c[1] + dy, c[2] + dz };
					guint16 under;

					if (!loaded(region, p[0], p[1] - 1, p[2]) || !loaded(region, p[0], p[1], p[2]))
						continue;
					under = lrg_voxel_world_get_voxel(region->world, p[0], p[1] - 1, p[2]);
					if ((g_hash_table_contains(sp->sealed, GUINT_TO_POINTER((guint)under)) || under == sp->film) &&
					    craft_claims_check(self, s, p[0], p[1], p[2], CRAFT_CLAIM_ACTION_BUILD) &&
					    wipe(self, region, p, LRG_VOXEL_FLUID_FULL))
						cleaned++;
				}
		if (cleaned == 0)
		{
			tell(s, "Nothing to wash off here.");
			return TRUE;
		}
		/* each wash wears it */
		if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
		{
			CraftItemStack w = *held;

			w.damage++;
			craft_inventory_set(s->inventory, s->selected, (def->durability > 0 && w.damage >= def->durability) ? NULL : &w);
			s->inv_dirty = TRUE;
		}
		return TRUE;
	}

	/* a wellhead cap: closes the pool it is used on */
	if (lrg_voxel_world_get_voxel(region->world, c[0], c[1], c[2]) != sp->oil)
	{
		tell(s, "Use the cap on an oil pool.");
		return TRUE;
	}
	if (cap_pool(self, region, s, c) == 0)
		tell(s, "That oil is not fed from below: there is nothing to cap.");
	else
	{
		tell(s, "Capped: the pool no longer fills from the reservoir (a pool reaching into unloaded ground may need a second cap there).");
		use_up_held(self, region, s, NULL);
	}
	return TRUE;
}

/* ── /spill ──────────────────────────────────────────────────────────── */

/**
 * craft_spills_command: (skip)
 * @self: the server
 * @region: the player's region
 * @s: an operator
 * @amount: mB of crude to spill at their feet
 *
 * `/spill AMOUNT`: an operator's crude oil spill, poured around the
 * player's feet (for trying the rules out, and for screenshots).
 */
void
craft_spills_command(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint            amount
){
	gint x = (gint)floor(s->pos[0]);
	gint y = (gint)floor(s->pos[1]);
	gint z = (gint)floor(s->pos[2]);
	g_autofree gchar *line = NULL;

	(void)region;
	amount = MIN(amount, 64000u);
	craft_spills_queue(self, x, y, z, amount);
	line = g_strdup_printf("Spilled %u mB of crude oil here.", amount);
	tell(s, line);
}

/* ── spills.yaml ─────────────────────────────────────────────────────── */

/**
 * craft_spills_save: (skip)
 * @self: the server
 *
 * Writes spills.yaml (global tick).
 */
void
craft_spills_save(
	CraftServer *self
){
	CraftSpills *sp = self->spills;
	g_autofree gchar *path = NULL;
	g_autoptr(GString) text = NULL;
	g_autoptr(GError) error = NULL;
	GHashTableIter it;
	gpointer k;
	gpointer v;
	static const gchar *const kinds[] = { "watch", "ground", "film", "pour" };

	if (sp == NULL || self->world_dir == NULL)
		return;
	path = g_build_filename(self->world_dir, SPILLS_YAML, NULL);
	text = g_string_new("# Oil spills (docs/gameplay/spills.org): written by the server.\n"
	                    "# kind, x, y, z, oil (mB), first stained (world time), last worked, fed by a pool\n"
	                    "cells:\n");
	g_rec_mutex_lock(&sp->lock);
	g_hash_table_iter_init(&it, sp->cells);
	while (g_hash_table_iter_next(&it, &k, &v))
	{
		const Cell *c = v;
		gint x;
		gint y;
		gint z;

		unkey(*(gint64 *)k, &x, &y, &z);
		g_string_append_printf(text, "  - [%s, %d, %d, %d, %u, %" G_GUINT64_FORMAT ", %" G_GUINT64_FORMAT ", %s]\n",
		                       kinds[c->kind], x, y, z, c->oil, c->since, c->updated, c->source ? "true" : "false");
	}
	g_rec_mutex_unlock(&sp->lock);
	if (!g_file_set_contents(path, text->str, (gssize)text->len, &error))
		g_warning("saving %s: %s", path, error->message);
}

/**
 * craft_spills_load: (skip)
 * @self: the server
 * @error: (nullable): a broken file
 *
 * Reads spills.yaml.  Rows that are not well-formed (an unknown kind,
 * coordinates out of the world, absurd amounts) are dropped with a
 * warning; a file that does not parse is an error.
 *
 * Returns: %FALSE on a file that does not parse
 */
gboolean
craft_spills_load(
	CraftServer  *self,
	GError      **error
){
	CraftSpills *sp = self->spills;
	g_autofree gchar *path = NULL;
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlSequence *rows;
	guint dropped = 0;
	guint64 now;
	GStatBuf st;
	guint i;

	if (sp == NULL || self->world_dir == NULL)
		return TRUE;
	path = g_build_filename(self->world_dir, SPILLS_YAML, NULL);
	if (g_stat(path, &st) != 0)
		return TRUE;
	/* Fix: CWE-400 -- a table holds at most MAX_CELLS rows of under 100
	 * bytes: a far bigger file is not a spills.yaml the server wrote */
	if (st.st_size > (goffset)MAX_CELLS * 160)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: too large to be spill data", path);
		return FALSE;
	}
	now = craft_server_get_level_time(self);
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	rows = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
	       ? yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "cells") : NULL;
	g_rec_mutex_lock(&sp->lock);
	for (i = 0; rows != NULL && i < yaml_sequence_get_length(rows); i++)
	{
		YamlNode *n = yaml_sequence_get_element(rows, i);
		YamlSequence *row = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(n) : NULL;
		const gchar *f[8];
		gint64 x;
		gint64 y;
		gint64 z;
		guint64 oil;
		CellKind kind;
		Cell *c;
		guint j;

		if (row == NULL || yaml_sequence_get_length(row) != 8 || g_hash_table_size(sp->cells) >= MAX_CELLS)
		{
			dropped++;
			continue;
		}
		for (j = 0; j < 8; j++)
		{
			YamlNode *e = yaml_sequence_get_element(row, j);

			f[j] = (e != NULL && yaml_node_get_node_type(e) == YAML_NODE_SCALAR) ? yaml_node_get_string(e) : NULL;
		}
		if (f[0] == NULL || f[1] == NULL || f[2] == NULL || f[3] == NULL || f[4] == NULL || f[5] == NULL || f[6] == NULL ||
		    f[7] == NULL)
		{
			dropped++;
			continue;
		}
		kind = g_strcmp0(f[0], "watch") == 0 ? CELL_WATCH : g_strcmp0(f[0], "ground") == 0 ? CELL_GROUND
		       : g_strcmp0(f[0], "film") == 0 ? CELL_FILM : g_strcmp0(f[0], "pour") == 0 ? CELL_POUR : (CellKind)99;
		x = g_ascii_strtoll(f[1], NULL, 10);
		y = g_ascii_strtoll(f[2], NULL, 10);
		z = g_ascii_strtoll(f[3], NULL, 10);
		oil = g_ascii_strtoull(f[4], NULL, 10);
		/* Fix: CWE-20 -- a row out of the world (or of what a cell key can
		 * hold: 22 bits of x and z) or with absurd oil is dropped */
		if ((guint)kind > CELL_POUR || y < self->level->min_y || y > self->level->max_y || x < -MAX_COORD - 1 || x > MAX_COORD ||
		    z < -MAX_COORD - 1 || z > MAX_COORD || oil > 100000)
		{
			dropped++;
			continue;
		}
		c = cell_at(sp, (gint)x, (gint)y, (gint)z, kind, TRUE, 0);
		if (c == NULL)
			continue;
		c->kind = kind;
		c->oil = (guint32)oil;
		/* Fix: CWE-190 -- times from the future (a hostile or hand-edited
		 * file) would wrap the ageing arithmetic: at most the world's now */
		c->since = MIN(g_ascii_strtoull(f[5], NULL, 10), now);
		c->updated = MIN(g_ascii_strtoull(f[6], NULL, 10), now);
		c->source = g_strcmp0(f[7], "true") == 0;
	}
	g_rec_mutex_unlock(&sp->lock);
	if (dropped > 0)
		g_message("%s: %u malformed rows dropped", path, dropped);
	return TRUE;
}

/**
 * craft_spills_count: (skip)
 * @self: the server
 * @ground: count only stained ground (else every cell)
 *
 * Returns: how many cells the table holds (tests and /spill)
 */
guint
craft_spills_count(
	CraftServer *self,
	gboolean     ground
){
	CraftSpills *sp = self->spills;
	GHashTableIter it;
	gpointer v;
	guint n = 0;

	if (sp == NULL)
		return 0;
	g_rec_mutex_lock(&sp->lock);
	g_hash_table_iter_init(&it, sp->cells);
	while (g_hash_table_iter_next(&it, NULL, &v))
		if (!ground || ((Cell *)v)->kind == CELL_GROUND)
			n++;
	g_rec_mutex_unlock(&sp->lock);
	return n;
}

/**
 * craft_spills_ground_oil: (skip)
 * @self: the server
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Returns: the oil (mB) the ground at (x, y, z) holds, 0 for none
 */
guint
craft_spills_ground_oil(
	CraftServer *self,
	gint         x,
	gint         y,
	gint         z
){
	CraftSpills *sp = self->spills;
	gint64 key = craft_block_key(x, y, z);
	Cell *c;
	guint oil;

	if (sp == NULL)
		return 0;
	g_rec_mutex_lock(&sp->lock);
	c = g_hash_table_lookup(sp->cells, &key);
	oil = (c != NULL && c->kind == CELL_GROUND) ? c->oil : 0u;
	g_rec_mutex_unlock(&sp->lock);
	return oil;
}
