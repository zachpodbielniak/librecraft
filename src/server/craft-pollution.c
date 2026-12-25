/* craft-pollution.c - what burning and industry put in the air, and what it does (0.47)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The air is a number per column of 32 x 32 blocks (a chunk column):
 * 0 clean, `haze` (100) a visible smog, `acid` (300) acid rain, `bad-air`
 * (600) air that is bad to breathe (data/pollution.yaml).
 *
 *   emissions  generators, furnaces and vehicles add by the fuel they burn
 *              (units per mB or per item), industrial machines by the
 *              batches they finish, fires as they burn.  A powered scrubber
 *              beside the burning block takes most of it out.  Each
 *              emission is counted against the block's owner (or the
 *              driver): the portal's leaderboard of the dirtiest.
 *   the air    once a second, on the global tick: each column shares a
 *              little with its four neighbours, the wind carries some east,
 *              and a little is gone (faster in rain).  Leaves and grass
 *              clean their column a little each time a random tick finds
 *              one (craft_pollution_absorb).
 *   effects    players are told their column's level every two seconds
 *              (POLLUTION) and their client draws the smog; acid rain
 *              halves crop growth and wears farmland's fertility; bad air
 *              halves health regeneration.
 *
 * The field is the server's, under its own mutex: regions add and read
 * from their threads, the global tick steps it.  It is saved as
 * pollution.yaml in the world (world format 24).
 */

#define G_LOG_DOMAIN "Librecraft"

#include "craft-server-private.h"

#include <yaml-glib.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>

#define POLLUTION_YAML  "pollution.yaml"
#define COLUMN_SHIFT    (5)          /* 32 blocks */
#define MAX_COLUMNS     (200000)
#define MAX_LEVEL       (100000.0)
#define TELL_EVERY      (40)         /* region ticks between POLLUTION packets */
#define MAX_OWNERS      (10000)

typedef struct
{
	gdouble level;
} Column;

struct _CraftPollution
{
	GMutex      lock;
	GHashTable *columns;   /* gint64 column key → Column */
	GHashTable *emitted;   /* owner name → gdouble* (units in all) */

	/* the rules (data/pollution.yaml), fixed after load */
	GHashTable *fuels;     /* interned fluid → gdouble* per mB */
	GHashTable *items;     /* item name → gdouble* per item */
	GHashTable *machines;  /* block name → gdouble* per batch */
	gdouble     fire;
	gdouble     spread;
	gdouble     wind;
	gdouble     decay;
	gdouble     clean;
	gdouble     plants;
	gdouble     haze;
	gdouble     acid;
	gdouble     bad_air;
	gdouble     scrubber;
	guint16     scrubber_block;
};

/* ── columns ─────────────────────────────────────────────────────────── */

static gint64
column_key(
	gint cx,
	gint cz
){
	return ((gint64)cx << 32) | (gint64)(guint32)cz;
}

static void
column_of_key(
	gint64  key,
	gint   *cx,
	gint   *cz
){
	*cx = (gint)(key >> 32);
	*cz = (gint)(gint32)(key & 0xffffffff);
}

/* the column at (cx, cz), made when @make (lock held) */
static Column *
column_at(
	CraftPollution *p,
	gint            cx,
	gint            cz,
	gboolean        make
){
	gint64 key = column_key(cx, cz);
	Column *c = g_hash_table_lookup(p->columns, &key);
	gint64 *k;

	if (c != NULL || !make || g_hash_table_size(p->columns) >= MAX_COLUMNS)
		return c;
	c = g_new0(Column, 1);
	k = g_new(gint64, 1);
	*k = key;
	g_hash_table_insert(p->columns, k, c);
	return c;
}

/* ── the rules ───────────────────────────────────────────────────────── */

static void
load_map(
	YamlMapping *top,
	const gchar *member,
	GHashTable  *into,
	gboolean     intern
){
	YamlMapping *m = (top != NULL) ? yaml_mapping_get_mapping_member(top, member) : NULL;
	guint i;

	for (i = 0; m != NULL && i < yaml_mapping_get_size(m); i++)
	{
		YamlNode *v = yaml_mapping_get_value(m, i);
		gdouble *d;

		if (v == NULL || yaml_node_get_node_type(v) != YAML_NODE_SCALAR)
			continue;
		d = g_new(gdouble, 1);
		*d = CLAMP(g_ascii_strtod(yaml_node_get_string(v), NULL), 0.0, 10000.0);
		g_hash_table_replace(into, intern ? (gpointer)g_intern_string(yaml_mapping_get_key(m, i))
		                                  : g_strdup(yaml_mapping_get_key(m, i)), d);
	}
}

static gdouble
number(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback,
	gdouble      lo,
	gdouble      hi
){
	YamlNode *n = (m != NULL) ? yaml_mapping_get_member(m, key) : NULL;

	if (n == NULL || yaml_node_get_node_type(n) != YAML_NODE_SCALAR)
		return fallback;
	return CLAMP(g_ascii_strtod(yaml_node_get_string(n), NULL), lo, hi);
}

/**
 * craft_pollution_init: (skip)
 * @self: the server (its registry loaded)
 * @error: (nullable): a broken data/pollution.yaml
 *
 * Reads the rules.
 *
 * Returns: %FALSE on a file that does not parse
 */
gboolean
craft_pollution_init(
	CraftServer  *self,
	GError      **error
){
	CraftPollution *p = g_new0(CraftPollution, 1);
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "pollution.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *top = NULL;

	g_mutex_init(&p->lock);
	p->columns = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	p->emitted = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	p->fuels = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	p->items = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	p->machines = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	p->scrubber_block = lrg_voxel_block_registry_lookup(self->registry, "scrubber");
	self->pollution = p;
	if (g_file_test(path, G_FILE_TEST_EXISTS))
	{
		if (!yaml_parser_load_from_file(parser, path, &local))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
			return FALSE;
		}
		root = yaml_parser_get_root(parser);
		top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	}
	load_map(top, "fuels", p->fuels, TRUE);
	load_map(top, "items", p->items, FALSE);
	load_map(top, "machines", p->machines, FALSE);
	p->fire = number(top, "fire", 0.5, 0.0, 1000.0);
	p->spread = number(top, "spread", 0.08, 0.0, 0.2);
	p->wind = number(top, "wind", 0.04, 0.0, 0.2);
	p->decay = number(top, "decay", 0.004, 0.0, 1.0);
	p->clean = number(top, "clean", 0.02, 0.0, 100.0);
	p->plants = number(top, "plants", 0.6, 0.0, 100.0);
	p->haze = number(top, "haze", 100.0, 1.0, MAX_LEVEL);
	p->acid = number(top, "acid", 300.0, 1.0, MAX_LEVEL);
	p->bad_air = number(top, "bad-air", 600.0, 1.0, MAX_LEVEL);
	p->scrubber = number(top, "scrubber", 0.8, 0.0, 1.0);
	return TRUE;
}

/**
 * craft_pollution_free: (skip)
 * @self: the server
 */
void
craft_pollution_free(
	CraftServer *self
){
	CraftPollution *p = self->pollution;

	if (p == NULL)
		return;
	g_hash_table_unref(p->columns);
	g_hash_table_unref(p->emitted);
	g_hash_table_unref(p->fuels);
	g_hash_table_unref(p->items);
	g_hash_table_unref(p->machines);
	g_mutex_clear(&p->lock);
	g_free(p);
	self->pollution = NULL;
}

static gboolean
enabled(
	CraftServer *self
){
	/* (0.54) a world mode may switch the air's pollution off */
	return self->pollution != NULL && craft_config_get_boolean(self->config, "server.pollution.enabled") &&
	       (craft_server_mode_settings(self) == NULL || craft_server_mode_settings(self)->pollution);
}

/* ── emissions ───────────────────────────────────────────────────────── */

/* a powered scrubber beside (x, y, z)?  (region thread, its own blocks) */
static gboolean
scrubbed(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	static const gint around[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
	CraftPollution *p = self->pollution;
	guint i;

	if (region == NULL || p->scrubber_block == 0)
		return FALSE;
	for (i = 0; i < 6; i++)
	{
		gint nx = x + around[i][0];
		gint ny = y + around[i][1];
		gint nz = z + around[i][2];
		gint64 key = craft_block_key(nx, ny, nz);
		CraftBlockEntity *be;
		CraftPowerFlow flow;

		if (!lrg_voxel_world_has_chunk(region->world, nx >> CRAFT_CHUNK_SHIFT, ny >> CRAFT_CHUNK_SHIFT, nz >> CRAFT_CHUNK_SHIFT) ||
		    lrg_voxel_world_get_voxel(region->world, nx, ny, nz) != p->scrubber_block)
			continue;
		be = g_hash_table_lookup(region->block_entities, &key);
		if (be == NULL || !CRAFT_IS_POWER_UNIT(be))
			continue;
		/* it scrubs only with (nearly) all the power it wants */
		craft_power_unit_get_flow(CRAFT_POWER_UNIT(be), 0, &flow);
		if (flow.given > 0.0 && flow.given >= 0.9 * craft_power_unit_get_spec(CRAFT_POWER_UNIT(be))->watts)
			return TRUE;
	}
	return FALSE;
}

/**
 * craft_pollution_emit: (skip)
 * @self: the server
 * @region: (nullable): the region the emission happens in (for its
 *   scrubbers; %NULL: none counted)
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @units: how much
 * @owner: (nullable): whose it is (a block's owner, a driver)
 *
 * Puts @units in the air of (x, z)'s column (any thread).
 */
void
craft_pollution_emit(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gdouble          units,
	const gchar     *owner
){
	CraftPollution *p = self->pollution;
	Column *c;

	/* (0.94) indoors it stays in the room first, whether the world has pollution or not */
	if (region != NULL && units > 0.0 && p != NULL)
		craft_gases_smoke(self, region, x, y, z, scrubbed(self, region, x, y, z) ? units * (1.0 - p->scrubber) : units);
	if (!enabled(self) || !(units > 0.0))
		return;
	/* no air to foul (0.79): what goes up from the Moon or Mars is gone */
	if (craft_dimension_airless(craft_dimension_at(x, z)))
		return;
	units *= craft_config_get_double(self->config, "server.pollution.rate_scale");
	if (scrubbed(self, region, x, y, z))
		units *= 1.0 - p->scrubber;
	if (!(units > 0.0))
		return;
	g_mutex_lock(&p->lock);
	c = column_at(p, x >> COLUMN_SHIFT, z >> COLUMN_SHIFT, TRUE);
	if (c != NULL)
		c->level = MIN(c->level + units, MAX_LEVEL);
	if (owner != NULL && owner[0] != '\0' && craft_claim_name_is_valid(owner))
	{
		gdouble *e = g_hash_table_lookup(p->emitted, owner);

		if (e == NULL && g_hash_table_size(p->emitted) < MAX_OWNERS)
		{
			e = g_new0(gdouble, 1);
			g_hash_table_insert(p->emitted, g_strdup(owner), e);
		}
		if (e != NULL)
			*e = MIN(*e + units, 1e15);
	}
	g_mutex_unlock(&p->lock);
}

/**
 * craft_pollution_emit_fuel: (skip)
 * @self: the server
 * @region: (nullable): the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @fuel: a fluid fuel's name
 * @mb: how much of it burnt
 * @owner: (nullable): whose
 *
 * Burning a fluid fuel (data/pollution.yaml `fuels`).
 */
void
craft_pollution_emit_fuel(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	const gchar     *fuel,
	gdouble          mb,
	const gchar     *owner
){
	gdouble *per;

	if (self->pollution == NULL || fuel == NULL)
		return;
	per = g_hash_table_lookup(self->pollution->fuels, g_intern_string(fuel));
	if (per != NULL)
		craft_pollution_emit(self, region, x, y, z, *per * mb, owner);
}

/**
 * craft_pollution_emit_item: (skip)
 * @self: the server
 * @region: (nullable): the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @item: a solid fuel's name
 * @count: how many burnt
 * @owner: (nullable): whose
 *
 * Burning a solid fuel (data/pollution.yaml `items`).
 */
void
craft_pollution_emit_item(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	const gchar     *item,
	guint            count,
	const gchar     *owner
){
	gdouble *per;

	if (self->pollution == NULL || item == NULL)
		return;
	per = g_hash_table_lookup(self->pollution->items, item);
	if (per != NULL)
		craft_pollution_emit(self, region, x, y, z, *per * count, owner);
}

/**
 * craft_pollution_emit_machine: (skip)
 * @self: the server
 * @region: (nullable): the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @block: the machine's block name
 * @runs: batches (or ticks, for a frack rig) finished
 * @owner: (nullable): whose
 *
 * An industrial machine's work (data/pollution.yaml `machines`).
 */
void
craft_pollution_emit_machine(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	const gchar     *block,
	guint            runs,
	const gchar     *owner
){
	gdouble *per;

	if (self->pollution == NULL || block == NULL)
		return;
	per = g_hash_table_lookup(self->pollution->machines, block);
	if (per != NULL)
		craft_pollution_emit(self, region, x, y, z, *per * runs, owner);
}

/**
 * craft_pollution_emit_fire: (skip)
 * @self: the server
 * @x: block X of a burning fire
 * @z: block Z
 *
 * A fire burning on.
 */
void
craft_pollution_emit_fire(
	CraftServer *self,
	gint         x,
	gint         z
){
	if (self->pollution != NULL)
		craft_pollution_emit(self, NULL, x, 0, z, self->pollution->fire, NULL);
}

/**
 * craft_pollution_absorb: (skip)
 * @self: the server
 * @x: block X of a leaf or grass block a random tick found
 * @z: block Z
 *
 * Plants clean their column a little.
 */
void
craft_pollution_absorb(
	CraftServer *self,
	gint         x,
	gint         z
){
	CraftPollution *p = self->pollution;
	Column *c;

	if (p == NULL)
		return;
	g_mutex_lock(&p->lock);
	c = column_at(p, x >> COLUMN_SHIFT, z >> COLUMN_SHIFT, FALSE);
	if (c != NULL)
		c->level = MAX(0.0, c->level - p->plants);
	g_mutex_unlock(&p->lock);
}

/* ── from block entities (machines that see only the public API) ────── */

/**
 * craft_pollution_from_fuel:
 * @entity: a block entity that burnt fuel
 * @ctx: its tick (its region)
 * @fuel: the fluid fuel's name
 * @mb: how much
 *
 * A generator's (or any block entity's) fuel burnt, at its block, against
 * its owner, scrubbed by a powered scrubber beside it.
 */
void
craft_pollution_from_fuel(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx,
	const gchar      *fuel,
	gdouble           mb
){
	gint x;
	gint y;
	gint z;

	g_return_if_fail(CRAFT_IS_BLOCK_ENTITY(entity));
	if (ctx == NULL || ctx->server == NULL || mb <= 0.0)
		return;
	craft_block_entity_get_position(entity, &x, &y, &z);
	craft_pollution_emit_fuel(ctx->server, ctx->region, x, y, z, fuel, mb, craft_block_entity_get_owner(entity));
}

/**
 * craft_pollution_from_item:
 * @entity: a block entity that burnt solid fuel
 * @ctx: its tick (its region)
 * @item: the item's name
 * @count: how many
 *
 * Solid fuel burnt in a block entity.
 */
void
craft_pollution_from_item(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx,
	const gchar      *item,
	guint             count
){
	gint x;
	gint y;
	gint z;

	g_return_if_fail(CRAFT_IS_BLOCK_ENTITY(entity));
	if (ctx == NULL || ctx->server == NULL || count == 0)
		return;
	craft_block_entity_get_position(entity, &x, &y, &z);
	craft_pollution_emit_item(ctx->server, ctx->region, x, y, z, item, count, craft_block_entity_get_owner(entity));
}

/**
 * craft_pollution_from_machine:
 * @entity: an industrial machine
 * @ctx: its tick (its region)
 * @block: its block's name (data/pollution.yaml `machines`)
 * @runs: batches finished
 *
 * An industrial machine's work.
 */
void
craft_pollution_from_machine(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx,
	const gchar      *block,
	guint             runs
){
	gint x;
	gint y;
	gint z;

	g_return_if_fail(CRAFT_IS_BLOCK_ENTITY(entity));
	if (ctx == NULL || ctx->server == NULL || runs == 0)
		return;
	craft_block_entity_get_position(entity, &x, &y, &z);
	craft_pollution_emit_machine(ctx->server, ctx->region, x, y, z, block, runs, craft_block_entity_get_owner(entity));
}

/* ── reading ─────────────────────────────────────────────────────────── */

/**
 * craft_pollution_at: (skip)
 * @self: the server
 * @x: block X
 * @z: block Z
 *
 * Returns: the level of (x, z)'s column (any thread)
 */
gdouble
craft_pollution_at(
	CraftServer *self,
	gint         x,
	gint         z
){
	CraftPollution *p = self->pollution;
	Column *c;
	gdouble v;

	if (p == NULL)
		return 0.0;
	g_mutex_lock(&p->lock);
	c = column_at(p, x >> COLUMN_SHIFT, z >> COLUMN_SHIFT, FALSE);
	v = (c != NULL) ? c->level : 0.0;
	g_mutex_unlock(&p->lock);
	return v;
}

/**
 * craft_pollution_acid_rain: (skip)
 * @self: the server
 * @x: block X
 * @z: block Z
 *
 * Returns: whether rain falling on (x, z) now is acid
 */
gboolean
craft_pollution_acid_rain(
	CraftServer *self,
	gint         x,
	gint         z
){
	CraftWeather w;

	if (!enabled(self) || craft_pollution_at(self, x, z) < self->pollution->acid)
		return FALSE;
	craft_server_weather_at(self, x, z, &w);
	return (w.kind == CRAFT_WEATHER_RAIN || w.kind == CRAFT_WEATHER_STORM) && w.intensity > 0.0;
}

/**
 * craft_pollution_bad_air: (skip)
 * @self: the server
 * @x: block X
 * @z: block Z
 *
 * Returns: whether the air at (x, z) is bad to breathe
 */
gboolean
craft_pollution_bad_air(
	CraftServer *self,
	gint         x,
	gint         z
){
	return enabled(self) && craft_pollution_at(self, x, z) >= self->pollution->bad_air;
}

/**
 * craft_pollution_thresholds: (skip)
 * @self: the server
 * @haze: (out) (optional): the haze level
 * @acid: (out) (optional): the acid rain level
 * @bad_air: (out) (optional): the bad air level
 */
void
craft_pollution_thresholds(
	CraftServer *self,
	gdouble     *haze,
	gdouble     *acid,
	gdouble     *bad_air
){
	CraftPollution *p = self->pollution;

	if (haze != NULL)
		*haze = p != NULL ? p->haze : 100.0;
	if (acid != NULL)
		*acid = p != NULL ? p->acid : 300.0;
	if (bad_air != NULL)
		*bad_air = p != NULL ? p->bad_air : 600.0;
}

/* ── the air ─────────────────────────────────────────────────────────── */

/**
 * craft_pollution_step: (skip)
 * @self: the server
 *
 * Once a second (global tick): spread to the neighbours, drift east with
 * the wind, wash out (faster in rain).  Columns that go clean leave the
 * table.
 */
void
craft_pollution_step(
	CraftServer *self
){
	static const gint around[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
	CraftPollution *p = self->pollution;
	g_autoptr(GHashTable) next = NULL;
	GHashTableIter it;
	gpointer k;
	gpointer v;

	if (p == NULL || !enabled(self))
		return;
	next = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	g_mutex_lock(&p->lock);
	g_hash_table_iter_init(&it, p->columns);
	while (g_hash_table_iter_next(&it, &k, &v))
	{
		const Column *c = v;
		gdouble level = c->level;
		gdouble share;
		gdouble drift;
		gdouble gone;
		CraftWeather w;
		gint cx;
		gint cz;
		guint i;

		if (level <= 0.0)
			continue;
		column_of_key(*(gint64 *)k, &cx, &cz);
		craft_server_weather_at(self, cx * 32 + 16, cz * 32 + 16, &w);
		share = level * p->spread;
		drift = level * p->wind * CLAMP(w.wind, 0.0, 3.0);
		gone = level * p->decay * ((w.kind == CRAFT_WEATHER_RAIN || w.kind == CRAFT_WEATHER_STORM) ? 3.0 : 1.0) + p->clean;
		level = MAX(0.0, level - 4.0 * share - drift - gone);
		/* what stays and what moves, into the next field */
		for (i = 0; i <= 5; i++)
		{
			gint nx = cx + (i < 4 ? around[i][0] : i == 4 ? 1 : 0);
			gint nz = cz + (i < 4 ? around[i][1] : 0);
			gdouble add = (i < 4) ? share : (i == 4) ? drift : level;
			gint64 key;
			gdouble *d;

			if (i == 5)
			{
				nx = cx;
				nz = cz;
			}
			if (add <= 0.0001)
				continue;
			key = column_key(nx, nz);
			d = g_hash_table_lookup(next, &key);
			if (d == NULL)
			{
				gint64 *nk;

				if (g_hash_table_size(next) >= MAX_COLUMNS)
					continue;
				nk = g_new(gint64, 1);
				*nk = key;
				d = g_new0(gdouble, 1);
				g_hash_table_insert(next, nk, d);
			}
			*d = MIN(*d + add, MAX_LEVEL);
		}
	}
	/* the new field replaces the old; a trace of a column is let go */
	g_hash_table_remove_all(p->columns);
	g_hash_table_iter_init(&it, next);
	while (g_hash_table_iter_next(&it, &k, &v))
	{
		gdouble level = *(gdouble *)v;
		Column *c;

		if (level < 0.05)
			continue;
		c = column_at(p, (gint)(*(gint64 *)k >> 32), (gint)(gint32)(*(gint64 *)k & 0xffffffff), TRUE);
		if (c != NULL)
			c->level = level;
	}
	g_mutex_unlock(&p->lock);
}

/**
 * craft_pollution_region_tick: (skip)
 * @self: the server
 * @region: a region (its thread)
 *
 * Every two seconds, tells each player of the region their column's level
 * (POLLUTION), with the acid rain and bad air marks.
 */
void
craft_pollution_region_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	guint i;

	if (self->pollution == NULL)
		return;
	region->pollution_ticks++;
	if (region->pollution_ticks % TELL_EVERY != 0)
		return;
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		gint x = (gint)floor(s->pos[0]);
		gint z = (gint)floor(s->pos[2]);
		gdouble level = enabled(self) ? craft_pollution_at(self, x, z) : 0.0;

		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_POLLUTION, "(dddd)", level, self->pollution->haze,
		                                              self->pollution->acid, self->pollution->bad_air));
	}
}

/* ── the portal ──────────────────────────────────────────────────────── */

typedef struct
{
	gchar  *name;
	gdouble value;
} Ranked;

static gint
ranked_cmp(
	gconstpointer a,
	gconstpointer b
){
	const Ranked *x = a;
	const Ranked *y = b;

	return (x->value < y->value) - (x->value > y->value);
}

/**
 * craft_pollution_report: (skip)
 * @self: the server
 * @owners: (out) (transfer full) (element-type utf8 gdouble): "name\tunits"
 *   lines of the dirtiest players, most first (at most 50)
 *
 * Returns: (transfer full) (element-type utf8): "x z level" lines of the
 *   dirtiest columns, most first (at most 50)
 */
GPtrArray *
craft_pollution_report(
	CraftServer  *self,
	GPtrArray   **owners
){
	CraftPollution *p = self->pollution;
	g_autoptr(GArray) cols = g_array_new(FALSE, FALSE, sizeof(Ranked));
	g_autoptr(GArray) who = g_array_new(FALSE, FALSE, sizeof(Ranked));
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	GHashTableIter it;
	gpointer k;
	gpointer v;
	guint i;

	*owners = g_ptr_array_new_with_free_func(g_free);
	if (p == NULL)
		return out;
	g_mutex_lock(&p->lock);
	g_hash_table_iter_init(&it, p->columns);
	while (g_hash_table_iter_next(&it, &k, &v))
	{
		Ranked r;
		gint cx;
		gint cz;

		column_of_key(*(gint64 *)k, &cx, &cz);
		r.name = g_strdup_printf("%d %d", cx * 32 + 16, cz * 32 + 16);
		r.value = ((Column *)v)->level;
		g_array_append_val(cols, r);
	}
	g_hash_table_iter_init(&it, p->emitted);
	while (g_hash_table_iter_next(&it, &k, &v))
	{
		Ranked r;

		r.name = g_strdup(k);
		r.value = *(gdouble *)v;
		g_array_append_val(who, r);
	}
	g_mutex_unlock(&p->lock);
	g_array_sort(cols, ranked_cmp);
	g_array_sort(who, ranked_cmp);
	for (i = 0; i < cols->len; i++)
	{
		Ranked *r = &g_array_index(cols, Ranked, i);

		if (i < 50)
			g_ptr_array_add(out, g_strdup_printf("%s %.1f", r->name, r->value));
		g_free(r->name);
	}
	for (i = 0; i < who->len; i++)
	{
		Ranked *r = &g_array_index(who, Ranked, i);

		if (i < 50)
			g_ptr_array_add(*owners, g_strdup_printf("%s\t%.0f", r->name, r->value));
		g_free(r->name);
	}
	return out;
}

/* ── pollution.yaml ──────────────────────────────────────────────────── */

/**
 * craft_pollution_save: (skip)
 * @self: the server
 *
 * Writes pollution.yaml (global tick).
 */
void
craft_pollution_save(
	CraftServer *self
){
	CraftPollution *p = self->pollution;
	g_autofree gchar *path = NULL;
	g_autoptr(GString) text = NULL;
	g_autoptr(GError) error = NULL;
	GHashTableIter it;
	gpointer k;
	gpointer v;

	if (p == NULL || self->world_dir == NULL)
		return;
	path = g_build_filename(self->world_dir, POLLUTION_YAML, NULL);
	text = g_string_new("# Pollution (docs/gameplay/pollution.org): written by the server.\n"
	                    "# columns: [column x, column z, level]; emitted: player -> units in all\n"
	                    "columns:\n");
	g_mutex_lock(&p->lock);
	g_hash_table_iter_init(&it, p->columns);
	while (g_hash_table_iter_next(&it, &k, &v))
	{
		gint cx;
		gint cz;
		gchar num[G_ASCII_DTOSTR_BUF_SIZE];

		column_of_key(*(gint64 *)k, &cx, &cz);
		g_ascii_formatd(num, sizeof num, "%.3f", ((Column *)v)->level);
		g_string_append_printf(text, "  - [%d, %d, %s]\n", cx, cz, num);
	}
	g_string_append(text, "emitted:\n");
	g_hash_table_iter_init(&it, p->emitted);
	while (g_hash_table_iter_next(&it, &k, &v))
	{
		gchar num[G_ASCII_DTOSTR_BUF_SIZE];

		/* names were checked when counted: plain identifiers, safe unquoted */
		g_ascii_formatd(num, sizeof num, "%.1f", *(gdouble *)v);
		g_string_append_printf(text, "  %s: %s\n", (const gchar *)k, num);
	}
	g_mutex_unlock(&p->lock);
	if (!g_file_set_contents(path, text->str, (gssize)text->len, &error))
		g_warning("saving %s: %s", path, error->message);
}

/**
 * craft_pollution_load: (skip)
 * @self: the server
 * @error: (nullable): a broken file
 *
 * Reads pollution.yaml.  Bad rows (not numbers, absurd levels, bad names)
 * are dropped; a file far bigger than the server would write is refused.
 *
 * Returns: %FALSE on a file that does not parse
 */
gboolean
craft_pollution_load(
	CraftServer  *self,
	GError      **error
){
	CraftPollution *p = self->pollution;
	g_autofree gchar *path = NULL;
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *rows;
	YamlMapping *emitted;
	GStatBuf st;
	guint dropped = 0;
	guint i;

	if (p == NULL || self->world_dir == NULL)
		return TRUE;
	path = g_build_filename(self->world_dir, POLLUTION_YAML, NULL);
	if (g_stat(path, &st) != 0)
		return TRUE;
	/* Fix: CWE-400 -- far bigger than any field the server writes */
	if (st.st_size > (goffset)(MAX_COLUMNS + MAX_OWNERS) * 64)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: too large to be pollution data", path);
		return FALSE;
	}
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	rows = (top != NULL) ? yaml_mapping_get_sequence_member(top, "columns") : NULL;
	emitted = (top != NULL) ? yaml_mapping_get_mapping_member(top, "emitted") : NULL;
	g_mutex_lock(&p->lock);
	for (i = 0; rows != NULL && i < yaml_sequence_get_length(rows); i++)
	{
		YamlNode *n = yaml_sequence_get_element(rows, i);
		YamlSequence *row = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(n) : NULL;
		const gchar *f[3] = { NULL, NULL, NULL };
		gint64 cx;
		gint64 cz;
		gdouble level;
		Column *c;
		guint j;

		for (j = 0; row != NULL && j < 3 && yaml_sequence_get_length(row) == 3; j++)
		{
			YamlNode *e = yaml_sequence_get_element(row, j);

			f[j] = (e != NULL && yaml_node_get_node_type(e) == YAML_NODE_SCALAR) ? yaml_node_get_string(e) : NULL;
		}
		if (f[0] == NULL || f[1] == NULL || f[2] == NULL)
		{
			dropped++;
			continue;
		}
		cx = g_ascii_strtoll(f[0], NULL, 10);
		cz = g_ascii_strtoll(f[1], NULL, 10);
		level = g_ascii_strtod(f[2], NULL);
		/* Fix: CWE-20 -- columns of the world only, levels a level can be */
		if (cx < -2000000 || cx > 2000000 || cz < -2000000 || cz > 2000000 || !(level >= 0.0 && level <= MAX_LEVEL))
		{
			dropped++;
			continue;
		}
		c = column_at(p, (gint)cx, (gint)cz, TRUE);
		if (c != NULL)
			c->level = level;
	}
	for (i = 0; emitted != NULL && i < yaml_mapping_get_size(emitted); i++)
	{
		const gchar *name = yaml_mapping_get_key(emitted, i);
		YamlNode *e = yaml_mapping_get_value(emitted, i);
		gdouble units = (e != NULL && yaml_node_get_node_type(e) == YAML_NODE_SCALAR) ? g_ascii_strtod(yaml_node_get_string(e), NULL) : -1.0;
		gdouble *d;

		if (!craft_claim_name_is_valid(name) || !(units >= 0.0 && units <= 1e15) || g_hash_table_size(p->emitted) >= MAX_OWNERS)
		{
			dropped++;
			continue;
		}
		d = g_new(gdouble, 1);
		*d = units;
		g_hash_table_replace(p->emitted, g_strdup(name), d);
	}
	g_mutex_unlock(&p->lock);
	if (dropped > 0)
		g_message("%s: %u bad rows dropped", path, dropped);
	return TRUE;
}

/* ── the air quality monitor ─────────────────────────────────────────── */

/*
 * An air quality monitor shows its column's level in its window and
 * answers computers: airq.read() (the level), airq.status() ("clean",
 * "haze", "acid", "bad"), airq.limits() (the three marks).
 */
struct _CraftAirMonitor
{
	CraftBlockEntity parent_instance;
	gdouble          level;
	guint            ticks;
};

G_DEFINE_FINAL_TYPE(CraftAirMonitor, craft_air_monitor, CRAFT_TYPE_BLOCK_ENTITY)

static const gchar *
status_of(
	CraftServer *server,
	gdouble      level
){
	gdouble haze;
	gdouble acid;
	gdouble bad;

	craft_pollution_thresholds(server, &haze, &acid, &bad);
	return level >= bad ? "bad" : level >= acid ? "acid" : level >= haze ? "haze" : "clean";
}

static void
craft_air_monitor_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftAirMonitor *self = CRAFT_AIR_MONITOR(entity);
	gint x;
	gint y;
	gint z;

	if (++self->ticks < 20)
		return;
	self->ticks = 0;
	craft_block_entity_get_position(entity, &x, &y, &z);
	self->level = craft_pollution_at(ctx->server, x, z);
	craft_block_entity_changed(entity);
}

static void
craft_air_monitor_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftAirMonitor *self = CRAFT_AIR_MONITOR(entity);
	CraftServer *server = craft_server_get_default();
	g_autofree gchar *line = g_strdup_printf("text:air: %.0f (%s)", self->level,
	                                         server != NULL ? status_of(server, self->level) : "?");

	g_variant_dict_insert(props, "title", "s", "Air quality monitor");
	g_variant_dict_insert(props, line, "s", "");
	if (server != NULL)
	{
		gdouble haze;
		gdouble acid;
		gdouble bad;
		g_autofree gchar *marks = NULL;

		craft_pollution_thresholds(server, &haze, &acid, &bad);
		marks = g_strdup_printf("text:haze from %.0f, acid rain from %.0f, bad air from %.0f", haze, acid, bad);
		g_variant_dict_insert(props, marks, "s", "");
	}
}

static GVariant *
craft_air_monitor_call(
	CraftBlockEntity *entity,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftAirMonitor *self = CRAFT_AIR_MONITOR(entity);
	CraftServer *server = craft_server_get_default();

	(void)computer;
	(void)args;
	(void)error;
	*handled = TRUE;
	if (g_strcmp0(method, "read") == 0)
		return g_variant_ref_sink(g_variant_new_double(self->level));
	if (g_strcmp0(method, "status") == 0)
		return g_variant_ref_sink(g_variant_new_string(server != NULL ? status_of(server, self->level) : "clean"));
	if (g_strcmp0(method, "limits") == 0 && server != NULL)
	{
		gdouble haze;
		gdouble acid;
		gdouble bad;

		craft_pollution_thresholds(server, &haze, &acid, &bad);
		return g_variant_ref_sink(g_variant_new("(ddd)", haze, acid, bad));
	}
	*handled = FALSE;
	return NULL;
}

static guint16
craft_air_monitor_block_state(
	CraftBlockEntity *entity
){
	CraftServer *server = craft_server_get_default();
	gdouble haze = 100.0;

	if (server != NULL)
		craft_pollution_thresholds(server, &haze, NULL, NULL);
	return CRAFT_AIR_MONITOR(entity)->level >= haze ? CRAFT_MACHINE_STATE_RUNNING : 0;
}

static void
craft_air_monitor_class_init(
	CraftAirMonitorClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	be->kind = "air_quality_monitor";
	be->tick = craft_air_monitor_tick;
	be->describe = craft_air_monitor_describe;
	be->call = craft_air_monitor_call;
	be->block_state = craft_air_monitor_block_state;
}

static void
craft_air_monitor_init(
	CraftAirMonitor *self
){
	(void)self;
}

/**
 * craft_air_monitor_new: (skip)
 *
 * Returns: (transfer full): an air quality monitor
 */
CraftBlockEntity *
craft_air_monitor_new(void)
{
	return g_object_new(CRAFT_TYPE_AIR_MONITOR, NULL);
}
