/* craft-weather-tick.c - the weather on the server: what each player sees,
 * lightning, fire, snow, ice and rain on the blocks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The weather itself is pure (src/common/world/craft-weather.c): a hash of
 * the seed, a climate cell and the time, shifted by the biome and the
 * season.  This file applies it, on the thread of the region that owns the
 * blocks:
 *
 *   players    every second each player is sent the weather where they
 *              stand (when it changed); rain puts out a burning player;
 *              standing in fire burns.
 *   lightning  in a storm, now and then near each player (about every six
 *              seconds at full strength): it finds the top block, or the
 *              nearest lightning rod within 24 blocks (searched from 24
 *              below to 40 above the strike's top), and strikes it.  Off a
 *              rod it hurts what stands within three blocks, sets a
 *              flammable block alight and surges into power networks
 *              within three blocks (craft_power_surge()).  Every player of
 *              the region within 256 blocks is told (the flash, the
 *              thunder).
 *   fire       a block tick every one to two seconds: rain on it puts it
 *              out a third of the time; on something that does not burn
 *              it goes out; after
 *              four ticks it goes out and the block under it usually burns
 *              away; before that it may catch flammable blocks next to it
 *              (server.gameplay.fire_spreads), at most 128 fires a region.
 *   blocks     every tick random surface columns of the loaded chunks
 *              (one for every 32 chunks, at most 96; each column comes up
 *              every few minutes): snow settles on grass (state
 *              bit 0 marks it, so it melts back to grass and snow the
 *              terrain was made with stays), still water freezes in the
 *              cold (the same mark), both thaw in the warm; rain tops up
 *              open water that is not full and adds a bucket to a rain
 *              barrel.
 *
 * Settings come from server.weather.* and server.gameplay.fire_spreads,
 * read by the global tick (craft_weather_configure()); an operator's
 * /weather overrides the sky for a while.
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>

/* a storm warns of machines this near that a bolt would burn out (0.122) */
#define STORM_WARNS (40)
/* lightning: strikes per second per player at full storm */
#define STRIKES_PER_SECOND  (1.0 / 6.0)
#define STRIKE_RANGE        (40)     /* blocks from the player */
#define ROD_RANGE           (24)     /* a rod takes strikes this close */
#define ROD_BELOW           (24)
#define ROD_ABOVE           (40)
#define STRIKE_HURT         (6.0)
#define STRIKE_REACH        (3)      /* blocks: hurt and surge */
#define THUNDER_RANGE       (256.0)
/* fire */
#define FIRE_MAX            (128)    /* fires a region keeps at once */
#define FIRE_AGE_OUT        (4)
#define FIRE_CATCH          (0.2)
#define FIRE_BURN_AWAY      (0.6)
#define FIRE_RAIN_OUT       (0.35)   /* a fire tick in the rain goes out this often */
/* blocks */
#define COLUMNS_PER_TICK    (96)
#define RAIN_TOP_UP         (125)    /* mB a sample adds to open water */
#define BARREL_MAX          (4)      /* buckets a rain barrel holds */
#define MARK                (1)      /* state bit: snow that fell, ice that froze */
#define STORM_BREAK         (0.15)   /* a fragile top block a storm's wind finds goes this often (0.65) */
#define FLOOD_SPILL         (0.35)   /* a storm's flooding water spills sideways this often a visit */
#define FLOOD_POUR          (250)    /* mB spilled (0.68: was 2, as if of 8) */
#define FLOOD_REACH         (4)      /* blocks from deep water a flood stands; farther the ground drinks it (0.68) */
#define FLOOD_THIN          (500)    /* mB shallow water may have and still soak away in the rain */
/* temperatures */
#define FREEZE_BELOW        (0.15)
#define THAW_ABOVE          (0.3)
/* thin water leaving, mB a visit: drying in the sun, soaking into the ground */
#define DRY_BELOW           (250)    /* water no deeper than this dries */
#define DRY_STEP            (125)
#define SOAK_STEP           (250)
/* how far up a column is looked at to call the sky open */
#define SKY_SCAN            (96)

/* ── setup ───────────────────────────────────────────────────────────── */

/**
 * craft_weather_lookup: (skip)
 * @self: the server
 *
 * Finds the blocks weather uses and the flammable ones (data/tags.yaml:
 * flammable).
 */
void
craft_weather_lookup(
	CraftServer *self
){
	g_autoptr(GHashTable) tags = NULL;
	g_autoptr(GError) error = NULL;
	GPtrArray *names;
	guint i;

	self->weather.fire = lrg_voxel_block_registry_lookup(self->registry, "fire");
	self->weather.rain_barrel = lrg_voxel_block_registry_lookup(self->registry, "rain_barrel");
	self->weather.lightning_rod = lrg_voxel_block_registry_lookup(self->registry, "lightning_rod");
	self->weather.snow = lrg_voxel_block_registry_lookup(self->registry, "snow");
	self->weather.ice = lrg_voxel_block_registry_lookup(self->registry, "ice");
	self->weather.grass = lrg_voxel_block_registry_lookup(self->registry, "grass");
	self->weather.flammable = g_hash_table_new(g_direct_hash, g_direct_equal);
	/* 0.65: what a storm's wind tears off: leaves, panes of glass, wool, lights on posts */
	self->weather.fragile = g_hash_table_new(g_direct_hash, g_direct_equal);
	for (i = 1; i < lrg_voxel_block_registry_get_count(self->registry); i++)
	{
		const gchar *n = lrg_voxel_block_registry_get_name(self->registry, (guint16)i);

		if (n != NULL && (g_str_has_suffix(n, "leaves") || g_strcmp0(n, "glass_pane") == 0 || g_strcmp0(n, "wool") == 0 ||
		                  g_strcmp0(n, "lantern") == 0 || g_strcmp0(n, "torch") == 0))
			g_hash_table_add(self->weather.fragile, GUINT_TO_POINTER(i));
	}
	tags = craft_item_tags_load(self->items, NULL, &error);
	if (tags == NULL)
	{
		g_message("weather: no flammable blocks: %s", error->message);
		return;
	}
	names = g_hash_table_lookup(tags, "flammable");
	for (i = 0; names != NULL && i < names->len; i++)
	{
		guint16 id = lrg_voxel_block_registry_lookup(self->registry, g_ptr_array_index(names, i));

		if (id != LRG_VOXEL_AIR)
			g_hash_table_add(self->weather.flammable, GUINT_TO_POINTER((guint)id));
	}
}

/**
 * craft_weather_configure: (skip)
 * @self: the server
 *
 * Reads the weather settings (global tick: regions read the copies).
 */
void
craft_weather_configure(
	CraftServer *self
){
	self->weather.enabled = craft_config_get_boolean(self->config, "server.weather.enabled");
	self->weather.season_days = (guint)MAX(1, craft_config_get_int(self->config, "server.weather.season_days"));
	self->weather.lightning = craft_config_get_boolean(self->config, "server.weather.lightning");
	self->weather.change_blocks = craft_config_get_boolean(self->config, "server.weather.change_blocks");
	self->weather.fire_spreads = craft_config_get_boolean(self->config, "server.gameplay.fire_spreads");
	self->weather.extremes = craft_config_get_boolean(self->config, "server.weather.extremes");
}

/**
 * craft_weather_force: (skip)
 * @self: the server
 * @kind: the weather everywhere
 * @seconds: for how long (0: back to the natural weather now)
 *
 * An operator's /weather (global tick).
 */
void
craft_weather_force(
	CraftServer      *self,
	CraftWeatherKind  kind,
	guint             seconds
){
	self->weather.forced = seconds > 0;
	self->weather.forced_kind = kind;
	self->weather.forced_until = self->level->time + (guint64)seconds * self->tick_rate;
}

#define BIOME_CELLS (1u << 18)   /* places kept, 2 MiB */

/*
 * biome_corner:
 *
 * The biome of a column whose x and z are multiples of 8, kept once worked
 * out: biomes never change.
 *
 * Any thread: a cell is one 64-bit word that says where it is of (24 bits
 * each way) and which biome (16 bits, 0: empty), so it is right or not there
 * at all.  Two threads that work out the same place write the same.
 *
 * Returns: the number of its name in biome_names, + 1
 */
static guint
biome_corner(
	CraftServer *self,
	guint64     *cells,
	gint         x,
	gint         z
){
	guint cx = (guint)(x >> 3) & 0xffffffu;
	guint cz = (guint)(z >> 3) & 0xffffffu;
	guint64 place = ((guint64)cx << 40) | ((guint64)cz << 16);
	guint at = (cx * 73856093u ^ cz * 19349663u) & (BIOME_CELLS - 1);
	guint64 have = __atomic_load_n(&cells[at], __ATOMIC_RELAXED);
	const gchar *name;
	guint id;

	if ((have & 0xffffu) != 0 && (have & ~(guint64)0xffffu) == place)
		return (guint)(have & 0xffffu);
	name = craft_world_generator_biome_at(self->generator, x, z);
	/* (the names are the generator's own, there as long as it is) */
	g_mutex_lock(&self->level_lock);
	if (self->biome_names == NULL)
		self->biome_names = g_ptr_array_new();
	for (id = 0; id < self->biome_names->len && g_ptr_array_index(self->biome_names, id) != (gpointer)name; id++)
		;
	if (id == self->biome_names->len)
		g_ptr_array_add(self->biome_names, (gpointer)name);
	g_mutex_unlock(&self->level_lock);
	if (id < 0xffffu)
		__atomic_store_n(&cells[at], place | (id + 1), __ATOMIC_RELAXED);
	return id + 1;
}

/**
 * craft_server_biome_at: (skip)
 * @self: the server
 * @x: block X
 * @z: block Z, in the overworld
 *
 * The biome of a column.  The weather asks for it at thousands of columns a
 * second, and working one out takes a dozen layers of noise: a third of a
 * busy server's tick went into this (0.93).  Where the four corners of the
 * 8x8 blocks around a column agree, it is taken for the same (a spot smaller
 * than that, away from the corners, has its neighbours' weather); near a border it is worked
 * out exactly, as the ground there was made by it (ice must not melt because
 * the desert is seven blocks away).  Any thread.
 *
 * Returns: (transfer none) (nullable): its name
 */
const gchar *
craft_server_biome_at(
	CraftServer *self,
	gint         x,
	gint         z
){
	guint64 *cells = g_atomic_pointer_get(&self->biome_cells);
	gint x0 = x & ~7;
	gint z0 = z & ~7;
	const gchar *name;
	guint id;

	if (cells == NULL)
	{
		cells = g_new0(guint64, BIOME_CELLS);
		if (!g_atomic_pointer_compare_and_exchange(&self->biome_cells, NULL, cells))
		{
			g_free(cells);
			cells = g_atomic_pointer_get(&self->biome_cells);
		}
	}
	id = biome_corner(self, cells, x0, z0);
	if (biome_corner(self, cells, x0 + 8, z0) != id || biome_corner(self, cells, x0, z0 + 8) != id ||
	    biome_corner(self, cells, x0 + 8, z0 + 8) != id)
		return craft_world_generator_biome_at(self->generator, x, z);
	g_mutex_lock(&self->level_lock);
	name = g_ptr_array_index(self->biome_names, id - 1);
	g_mutex_unlock(&self->level_lock);
	return name;
}

/**
 * craft_server_weather_at: (skip)
 * @self: the server
 * @x: block X
 * @z: block Z
 * @out: (out caller-allocates): the weather there now
 *
 * The weather at a place: the natural weather, an operator's /weather
 * while it lasts, or a clear sky when weather is off.  Safe on a region's
 * thread during its tick.
 */
void
craft_server_weather_at(
	CraftServer  *self,
	gint          x,
	gint          z,
	CraftWeather *out
){
	const gchar *biome = NULL;
	guint64 time;

	g_mutex_lock(&self->level_lock);
	time = self->level->time;
	g_mutex_unlock(&self->level_lock);
	/* Mars (0.80): dust storms, an operator's too */
	if (craft_dimension_at(x, z) == CRAFT_DIMENSION_MARS)
	{
		gboolean forced = self->weather.forced && time < self->weather.forced_until;

		craft_weather_mars_at(self->level->seed, (gint)craft_dimension_local_x(x, z), (gint)craft_dimension_local_z(x, z), time, out);
		out->season = craft_season_of(time, MAX(self->weather.season_days, 1u));
		if (forced && (self->weather.forced_kind == CRAFT_WEATHER_DUST_STORM || self->weather.forced_kind == CRAFT_WEATHER_CLEAR))
			craft_weather_mars_storm(out, self->weather.forced_kind == CRAFT_WEATHER_DUST_STORM ? 1.0 : 0.0);
		else if (!self->weather.enabled)
			craft_weather_mars_storm(out, 0.0);
		return;
	}
	/* the Deep (0.31) has no sky: no weather, no sun, a hot still air */
	if (craft_dimension_at(x, z) != CRAFT_DIMENSION_OVERWORLD)
	{
		memset(out, 0, sizeof(*out));
		out->kind = CRAFT_WEATHER_CLEAR;
		out->season = craft_season_of(time, MAX(self->weather.season_days, 1u));
		/* the Moon (0.52): no air, so no weather, but the sun, and the cold */
		out->temperature = craft_dimension_airless(craft_dimension_at(x, z)) ? 0.0 : 1.0;
		out->sunlight = craft_dimension_airless(craft_dimension_at(x, z)) ? 1.0 : 0.0;
		out->wind = craft_dimension_airless(craft_dimension_at(x, z)) ? 0.0 : 0.2;
		out->growth = 0.3;
		return;
	}
	if (self->generator != NULL)
		biome = craft_server_biome_at(self, x, z);
	craft_weather_at(self->level->seed, x, z, time, MAX(self->weather.season_days, 1u), biome, out);
	if (self->weather.forced && time < self->weather.forced_until)
	{
		out->intensity = 0.85;
		craft_weather_apply(out, self->weather.forced_kind);
		/* an operator's snow is snow, wherever */
		if (self->weather.forced_kind == CRAFT_WEATHER_SNOW)
			out->kind = CRAFT_WEATHER_SNOW;
		if (self->weather.forced_kind == CRAFT_WEATHER_CLEAR)
			out->intensity = 0.0;
	}
	/* 0.65: the extremes switched off: a blizzard is a storm (of snow), a heat
	 * wave a clear summer day, at the temperature they would have been */
	if (!self->weather.extremes && !(self->weather.forced && time < self->weather.forced_until))
	{
		if (out->kind == CRAFT_WEATHER_BLIZZARD)
		{
			out->temperature = MIN(1.0, out->temperature + 0.25);
			craft_weather_apply(out, CRAFT_WEATHER_STORM);
		}
		else if (out->kind == CRAFT_WEATHER_HEAT_WAVE)
		{
			out->temperature = MAX(0.0, out->temperature - 0.3);
			craft_weather_apply(out, CRAFT_WEATHER_CLEAR);
		}
	}
	if (!self->weather.enabled)
	{
		out->intensity = 0.0;
		craft_weather_apply(out, CRAFT_WEATHER_CLEAR);
	}
}

/* ── blocks ──────────────────────────────────────────────────────────── */

static gboolean
loaded(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	return lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT);
}

/* stops: the block takes rain (and lightning): collidable, a fluid or a rod */
static gboolean
stops(
	CraftServer *self,
	guint16      id
){
	return id != LRG_VOXEL_AIR &&
	       (lrg_voxel_block_registry_is_collidable(self->registry, id) || craft_fluid_is_fluid(self, id) ||
	        id == self->weather.lightning_rod);
}

/* sky_open: nothing that takes rain from (x, y, z) up, as far as is loaded */
static gboolean
sky_open(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	gint top = y + SKY_SCAN;

	for (; y < top && y <= self->level->max_y; y++)
	{
		if (!loaded(region, x, y, z))
			return TRUE;
		if (stops(self, lrg_voxel_world_get_voxel(region->world, x, y, z)))
			return FALSE;
	}
	return TRUE;
}

/* column_top: the highest block that takes rain from @from down to @to, or G_MININT */
static gint
column_top(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             z,
	gint             from,
	gint             to
){
	gint y;

	from = MIN(from, self->level->max_y);
	to = MAX(to, self->level->min_y);
	for (y = from; y >= to; y--)
		if (loaded(region, x, y, z) && stops(self, lrg_voxel_world_get_voxel(region->world, x, y, z)))
			return y;
	return G_MININT;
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

/**
 * craft_weather_put_out: (skip)
 * @self: the server
 * @region: a region (its thread)
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Returns: whether there was a fire, which is out now
 */
gboolean
craft_weather_put_out(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	gint64 key = craft_block_key(x, y, z);

	if (self->weather.fire == LRG_VOXEL_AIR || !lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT) ||
	    lrg_voxel_world_get_voxel(region->world, x, y, z) != self->weather.fire)
		return FALSE;
	set_block(self, region, x, y, z, LRG_VOXEL_AIR, 0);
	if (region->fires != NULL)
		g_hash_table_remove(region->fires, &key);
	return TRUE;
}

static gboolean
flammable(
	CraftServer *self,
	guint16      id
){
	return id != LRG_VOXEL_AIR && self->weather.flammable != NULL &&
	       g_hash_table_contains(self->weather.flammable, GUINT_TO_POINTER((guint)id));
}

/* light: a fire on top of (x, y, z), when it burns and there is room and room for another fire */
static gboolean
light(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	gint64 key;

	/* a claim may keep fire out (0.43): it neither spreads in nor strikes alight */
	if (!craft_claims_flag(self, x, z, CRAFT_CLAIM_FLAG_FIRE))
		return FALSE;
	if (self->weather.fire == LRG_VOXEL_AIR || !flammable(self, lrg_voxel_world_get_voxel(region->world, x, y, z)) ||
	    !loaded(region, x, y + 1, z) || lrg_voxel_world_get_voxel(region->world, x, y + 1, z) != LRG_VOXEL_AIR)
		return FALSE;
	if (region->fires == NULL)
		region->fires = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	if (g_hash_table_size(region->fires) >= FIRE_MAX)
		return FALSE;
	key = craft_block_key(x, y + 1, z);
	g_hash_table_add(region->fires, g_memdup2(&key, sizeof(key)));
	set_block(self, region, x, y + 1, z, self->weather.fire, 0);
	craft_region_schedule_tick(region, x, y + 1, z, 20 + g_random_int_range(0, 20));
	return TRUE;
}

/**
 * craft_weather_light: (skip)
 * @self: the server
 * @region: the region (its thread)
 * @x: block X of what would burn
 * @y: block Y
 * @z: block Z
 *
 * Sets fire to the top of a block, if it burns and nothing keeps fire out.
 *
 * Returns: whether it burns now
 */
gboolean
craft_weather_light(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	return loaded(region, x, y, z) && light(self, region, x, y, z);
}

/**
 * craft_weather_forecast: (skip)
 * @self: the server
 * @s: who asks
 *
 * /forecast: the weather where they are, half a day on, and half a day
 * further for each level of their weather model (craft-datacenter.c).
 */
void
craft_weather_forecast(
	CraftServer  *self,
	CraftSession *s
){
	guint steps = 1 + craft_compute_level(self, s->name, "weather");
	gint x = (gint)floor(s->pos[0]);
	gint z = (gint)floor(s->pos[2]);
	const gchar *biome = (self->generator != NULL) ? craft_world_generator_biome_at(self->generator, x, z) : NULL;
	guint64 time;
	guint i;

	if (craft_dimension_at(x, z) != CRAFT_DIMENSION_OVERWORLD)
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "There is no weather to foretell here."));
		return;
	}
	g_mutex_lock(&self->level_lock);
	time = self->level->time;
	g_mutex_unlock(&self->level_lock);
	for (i = 1; i <= steps; i++)
	{
		CraftWeather w;
		g_autofree gchar *line = NULL;

		craft_weather_at(self->level->seed, x, z, time + 12000 * (guint64)i, MAX(self->weather.season_days, 1u), biome, &w);
		line = g_strdup_printf("In %g day%s: %s.", i * 0.5, i > 2 ? "s" : "", craft_weather_kind_to_string(w.kind));
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	}
}

static void
put_out(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	gint64 key = craft_block_key(x, y, z);

	if (region->fires != NULL)
		g_hash_table_remove(region->fires, &key);
	if (lrg_voxel_world_get_voxel(region->world, x, y, z) == self->weather.fire)
		set_block(self, region, x, y, z, LRG_VOXEL_AIR, 0);
}

/**
 * craft_weather_fire_tick: (skip)
 * @self: the server
 * @region: the region (its thread)
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * A block tick of a fire (see the top of this file).
 *
 * Returns: whether the block was a fire (the tick was the fire's)
 */
gboolean
craft_weather_fire_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	static const gint around[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 0, 1 }, { 0, 0, -1 }, { 0, 1, 0 }, { 0, -1, 0 } };
	guint16 below;
	guint age;
	CraftWeather w;
	guint i;

	if (self->weather.fire == LRG_VOXEL_AIR || lrg_voxel_world_get_voxel(region->world, x, y, z) != self->weather.fire)
	{
		gint64 key = craft_block_key(x, y, z);

		if (region->fires != NULL)
			g_hash_table_remove(region->fires, &key);
		return FALSE;
	}
	age = lrg_voxel_world_get_state(region->world, x, y, z) & 7u;
	below = loaded(region, x, y - 1, z) ? lrg_voxel_world_get_voxel(region->world, x, y - 1, z) : LRG_VOXEL_AIR;
	craft_server_weather_at(self, x, z, &w);

	/* rain often puts it out (a storm's strike still burns a while); with
	 * nothing to burn it goes out */
	if (((w.kind == CRAFT_WEATHER_RAIN || w.kind == CRAFT_WEATHER_STORM) && w.intensity > 0.0 &&
	     g_random_double() < FIRE_RAIN_OUT && sky_open(self, region, x, y + 1, z)) ||
	    (!flammable(self, below) && age >= 1))
	{
		put_out(self, region, x, y, z);
		return TRUE;
	}
	/* burnt out: the block under it usually goes too */
	if (age >= FIRE_AGE_OUT)
	{
		put_out(self, region, x, y, z);
		/* burnt oil and stained ground (0.46) leave scorched earth, not a hole */
		if (flammable(self, below) && !craft_spills_burnt(self, region, x, y - 1, z) && g_random_double() < FIRE_BURN_AWAY)
			set_block(self, region, x, y - 1, z, LRG_VOXEL_AIR, 0);
		return TRUE;
	}
	/* it catches what burns next to it and next to what it burns */
	if (self->weather.fire_spreads)
	{
		for (i = 0; i < 6; i++)
		{
			gint nx = x + around[i][0];
			gint ny = y - 1 + around[i][1];
			gint nz = z + around[i][2];

			if (loaded(region, nx, ny, nz) && g_random_double() < FIRE_CATCH)
				light(self, region, nx, ny, nz);
			nx = x + around[i][0];
			ny = y + around[i][1];
			nz = z + around[i][2];
			if (loaded(region, nx, ny, nz) && g_random_double() < FIRE_CATCH)
				light(self, region, nx, ny, nz);
		}
	}
	lrg_voxel_world_set_state(region->world, x, y, z, (guint16)(age + 1));
	/* its smoke (0.47); in a room it stays, and thin air puts it out (0.94) */
	craft_pollution_emit_fire(self, x, z);
	craft_gases_smoke(self, region, x, y, z, 1.0);
	if (craft_gases_smothers(self, region, x, y, z))
	{
		put_out(self, region, x, y, z);
		return TRUE;
	}
	craft_region_schedule_tick(region, x, y, z, 20 + g_random_int_range(0, 20));
	return TRUE;
}

static gboolean fragile (CraftServer *self, guint16 id);

/* near_deep: whether a column within FLOOD_REACH of (x, z) has water two
 * deep with its top at @y or a block below: a pond's or a river's own
 * water, not what it spilled.  A chunk that is not loaded might have
 * some, so it counts */
static gboolean
near_deep(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	gint dx;
	gint dz;

	for (dz = -FLOOD_REACH; dz <= FLOOD_REACH; dz++)
		for (dx = -FLOOD_REACH; dx <= FLOOD_REACH; dx++)
		{
			if (!loaded(region, x + dx, y - 2, z + dz) || !loaded(region, x + dx, y, z + dz))
				return TRUE;
			if (lrg_voxel_world_get_voxel(region->world, x + dx, y - 1, z + dz) == self->fluid.water &&
			    (lrg_voxel_world_get_voxel(region->world, x + dx, y, z + dz) == self->fluid.water ||
			     lrg_voxel_world_get_voxel(region->world, x + dx, y - 2, z + dz) == self->fluid.water))
				return TRUE;
		}
	return FALSE;
}

/* weather_on_block: what the weather does to one surface block */
static void
weather_on_block(
	CraftServer        *self,
	CraftTickRegion    *region,
	gint                x,
	gint                y,
	gint                z,
	const CraftWeather *w
){
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	guint16 state = lrg_voxel_world_get_state(region->world, x, y, z);
	gboolean wet = (w->kind == CRAFT_WEATHER_RAIN || w->kind == CRAFT_WEATHER_STORM) && w->intensity > 0.0;
	gboolean snowing = (w->kind == CRAFT_WEATHER_SNOW || w->kind == CRAFT_WEATHER_BLIZZARD) && w->intensity > 0.0;

	if (id == self->fluid.water)
	{
		guint amount = lrg_voxel_fluid_state_get_amount(state);

		/* still, full water freezes in the cold (snow or clear) */
		if (self->weather.ice != LRG_VOXEL_AIR && w->temperature < FREEZE_BELOW && !wet &&
		    amount >= LRG_VOXEL_FLUID_FULL && lrg_voxel_fluid_state_get_flow(state) == LRG_VOXEL_FLUID_FLOW_NONE)
			set_block(self, region, x, y, z, self->weather.ice, MARK);
		/* 0.68: rain does not feed a flood: shallow water far from a pond or a
		 * river soaks into the ground, so a long storm's flood stops
		 * spreading instead of following the rain across the land */
		else if (wet && self->weather.extremes && amount <= FLOOD_THIN &&
		         lrg_voxel_world_get_voxel(region->world, x, y - 1, z) != self->fluid.water &&
		         !near_deep(self, region, x, y, z))
		{
			set_block(self, region, x, y, z, (amount <= SOAK_STEP) ? LRG_VOXEL_AIR : self->fluid.water,
			          (amount <= SOAK_STEP) ? 0 : lrg_voxel_fluid_state_new(amount - SOAK_STEP, LRG_VOXEL_FLUID_FLOW_NONE, FALSE));
			craft_fluids_wake(self, region, x, y, z);
		}
		/* rain tops up open water that is not full: a body of water's own
		 * surface, or what is already more than half full (0.68: not the
		 * thin water a flood left on the ground) */
		else if (wet && (amount > FLOOD_THIN || lrg_voxel_world_get_voxel(region->world, x, y - 1, z) == self->fluid.water) &&
		         amount < LRG_VOXEL_FLUID_FULL)
			craft_fluids_pour(self, region, x, y, z, self->fluid.water, MIN(RAIN_TOP_UP, LRG_VOXEL_FLUID_FULL - amount));
		/* 0.65: thin water (a flood's, a spill's) dries away in the dry and the warm */
		else if (self->weather.extremes && !wet && w->temperature > 0.45 && amount <= DRY_BELOW &&
		         lrg_voxel_fluid_state_get_flow(state) == LRG_VOXEL_FLUID_FLOW_NONE)
		{
			if (amount <= DRY_STEP)
				set_block(self, region, x, y, z, LRG_VOXEL_AIR, 0);
			else
				set_block(self, region, x, y, z, self->fluid.water,
				          lrg_voxel_fluid_state_new(amount - DRY_STEP, LRG_VOXEL_FLUID_FLOW_NONE, FALSE));
		}
	}
	else if (id == self->weather.ice && (state & MARK) != 0 && w->temperature >= THAW_ABOVE)
	{
		set_block(self, region, x, y, z, self->fluid.water,
		          lrg_voxel_fluid_state_new(LRG_VOXEL_FLUID_FULL, LRG_VOXEL_FLUID_FLOW_NONE, FALSE));
		craft_fluids_wake(self, region, x, y, z);
	}
	else if (id == self->weather.grass && snowing && self->weather.snow != LRG_VOXEL_AIR)
		set_block(self, region, x, y, z, self->weather.snow, MARK);
	else if (id == self->weather.snow && (state & MARK) != 0 && !snowing && w->temperature >= THAW_ABOVE)
		set_block(self, region, x, y, z, self->weather.grass, 0);
	else if (id == self->weather.rain_barrel && wet && (state & 7u) < BARREL_MAX)
		set_block(self, region, x, y, z, id, (guint16)((state & ~7u) | ((state & 7u) + 1)));
	else if (id == self->weather.fire && wet && g_random_double() < FIRE_RAIN_OUT)
		put_out(self, region, x, y, z);
	/* 0.65: a storm's wind tears what is fragile off the top of the world:
	 * leaves, panes of glass, wool, lanterns and the like (a block of
	 * them, now and then) */
	else if (self->weather.extremes && (w->kind == CRAFT_WEATHER_STORM || w->kind == CRAFT_WEATHER_BLIZZARD) &&
	         w->intensity > 0.6 && fragile(self, id) && g_random_double() < STORM_BREAK &&
	         craft_claims_flag(self, x, z, CRAFT_CLAIM_FLAG_STORMS))
		set_block(self, region, x, y, z, LRG_VOXEL_AIR, 0);
	/* 0.65: floods: a heavy storm's water spills over its banks onto the
	 * low ground beside it, a little at a time (craft_weather_flood()) */
	if (self->weather.extremes && id == self->fluid.water && w->kind == CRAFT_WEATHER_STORM && w->intensity > 0.75 &&
	    lrg_voxel_fluid_state_get_amount(state) >= LRG_VOXEL_FLUID_FULL)
		craft_weather_flood(self, region, x, y, z);
}

/* weathers: whether weather_on_block() does anything to @id, whatever the weather */
static gboolean
weathers(
	CraftServer *self,
	guint16      id
){
	return id == self->fluid.water || id == self->weather.ice || id == self->weather.grass || id == self->weather.snow ||
	       id == self->weather.rain_barrel || id == self->weather.fire || (self->weather.extremes && fragile(self, id));
}

/* surface: the top block that takes rain in the loaded column (x, z), or
 * G_MININT; whole empty chunks are skipped */
static gint
surface(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             z,
	gint             top_cy,
	gint             bottom_cy
){
	gint cy;

	for (cy = top_cy; cy >= bottom_cy; cy--)
	{
		LrgVoxelChunk *chunk = lrg_voxel_world_get_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, cy, z >> CRAFT_CHUNK_SHIFT);
		gint ly;
		gint y;

		if (chunk == NULL || lrg_voxel_chunk_is_empty(chunk))
			continue;
		/* within the one chunk: no looking it up for every block */
		for (ly = CRAFT_CHUNK_SIZE - 1; ly >= 0; ly--)
			if (stops(self, lrg_voxel_chunk_get(chunk, (guint)(x & (CRAFT_CHUNK_SIZE - 1)), (guint)ly, (guint)(z & (CRAFT_CHUNK_SIZE - 1)))))
				break;
		y = (ly >= 0) ? cy * CRAFT_CHUNK_SIZE + ly : G_MININT;
		/* 0.72: with nothing loaded over it this may be a cave's floor, not
		 * the land: while a world streams in it rained underground */
		if (y != G_MININT)
			return ((cy + 1) * CRAFT_CHUNK_SIZE > self->level->max_y ||
			        lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, cy + 1, z >> CRAFT_CHUNK_SHIFT)) ? y : G_MININT;
	}
	return G_MININT;
}

/**
 * craft_weather_apply_column: (skip)
 * @self: the server
 * @region: the region (its thread, or the global tick while regions rest)
 * @x: block X
 * @z: block Z
 *
 * One weather step on the top block of the loaded column (x, z), when the
 * sky over it is open (the `/weather tick` operator command, and the
 * random columns of each tick).
 *
 * Returns: the top block's Y, or G_MININT (nothing loaded, or covered)
 */
gint
craft_weather_apply_column(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             z
){
	CraftWeather w;
	gint y = surface(self, region, x, z, self->level->max_y >> CRAFT_CHUNK_SHIFT, self->level->min_y >> CRAFT_CHUNK_SHIFT);

	/* the top of everything loaded, so the sky over it is open */
	if (y == G_MININT)
		return G_MININT;
	/* what the weather there is takes far longer than seeing that the block does not care */
	if (!weathers(self, lrg_voxel_world_get_voxel(region->world, x, y, z)))
		return y;
	craft_server_weather_at(self, x, z, &w);
	weather_on_block(self, region, x, y, z, &w);
	return y;
}

/* blocks_tick: random surface columns of the loaded chunk columns, a
 * quarter of their number a tick (at most COLUMNS_PER_TICK): with a
 * player's usual view each column comes up every few minutes */
static void
blocks_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	GArray *coords;
	guint chunks;
	guint samples;
	guint n;

	coords = craft_region_chunk_coords(region);
	chunks = coords->len / 3;
	if (chunks == 0)
		return;
	/* chunk columns, about: a player's view is some eight chunks tall */
	samples = CLAMP(chunks / 32u, 1u, (guint)COLUMNS_PER_TICK);
	for (n = 0; n < samples; n++)
	{
		guint c = (guint)g_random_int_range(0, (gint32)chunks);
		gint cx = g_array_index(coords, gint, c * 3);
		gint cz = g_array_index(coords, gint, c * 3 + 2);

		craft_weather_apply_column(self, region, cx * CRAFT_CHUNK_SIZE + g_random_int_range(0, CRAFT_CHUNK_SIZE),
		                           cz * CRAFT_CHUNK_SIZE + g_random_int_range(0, CRAFT_CHUNK_SIZE));
	}
}

/* ── lightning ───────────────────────────────────────────────────────── */

/*
 * rod_near:
 *
 * The lightning rod that takes what would strike at (@x, @top, @z): the
 * nearest that is open to the sky.  @t is its block, and stays as it is
 * without one.
 *
 * Returns: whether there is one
 */
static gboolean
rod_near(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             top,
	gint             z,
	gint            *t
){
	gint best = G_MAXINT;
	gint dx;
	gint dz;

	if (self->weather.lightning_rod == LRG_VOXEL_AIR)
		return FALSE;
	for (dz = -ROD_RANGE; dz <= ROD_RANGE; dz++)
		for (dx = -ROD_RANGE; dx <= ROD_RANGE; dx++)
		{
			gint ry;

			if (dx * dx + dz * dz > ROD_RANGE * ROD_RANGE || dx * dx + dz * dz >= best)
				continue;
			ry = column_top(self, region, x + dx, z + dz, top + ROD_ABOVE, top - ROD_BELOW);
			if (ry != G_MININT && lrg_voxel_world_get_voxel(region->world, x + dx, ry, z + dz) == self->weather.lightning_rod)
			{
				best = dx * dx + dz * dz;
				t[0] = x + dx;
				t[1] = ry;
				t[2] = z + dz;
			}
		}
	return best != G_MAXINT;
}

/*
 * warn_of_storm:
 *
 * A storm has come up, and machines stand about that the first bolt near them
 * would burn out: their owner is told what helps, while there is time (0.122).
 * Nothing said so before the pump and the refinery were scrap.
 */
static void
warn_of_storm(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	gint at[3] = { 0, 0, 0 };
	gint t[3] = { 0, 0, 0 };
	const gchar *name;
	g_autofree gchar *what = NULL;
	g_autofree gchar *line = NULL;

	if (!self->weather.lightning || s->mode != CRAFT_GAME_MODE_SURVIVAL || s->dead ||
	    !craft_power_unguarded(self, region, (gint)floor(s->pos[0]), (gint)floor(s->pos[1]), (gint)floor(s->pos[2]), STORM_WARNS, at) ||
	    rod_near(self, region, at[0], at[1], at[2], t))
		return;
	name = lrg_voxel_block_registry_get_name(self->registry, lrg_voxel_world_get_voxel(region->world, at[0], at[1], at[2]));
	what = craft_recipe_humanize(name);
	line = g_strdup_printf("A thunderstorm: a bolt would burn out the %s. A lightning rod (three copper ingots) near it, open to the sky, draws them.", what);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
}

/**
 * craft_weather_strike: (skip)
 * @self: the server
 * @region: the region (its thread, or the global tick while regions rest)
 * @x: block X aimed at
 * @z: block Z aimed at
 * @near_y: a height near the ground there (the player's): the column is
 *   searched 64 blocks up and down from it
 * @out: (out) (optional) (array fixed-size=3): the block struck
 * @out_rod: (out) (optional): whether a lightning rod took it
 *
 * Lightning: strikes the top block at (@x, @z), or the nearest lightning
 * rod within 24 blocks; off a rod it hurts, burns and surges (see the top
 * of this file).  Tells every player of the region within 256 blocks.
 *
 * Returns: whether it struck (the column was loaded there)
 */
gboolean
craft_weather_strike(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             z,
	gint             near_y,
	gint            *out,
	gboolean        *out_rod
){
	CraftEntityTick ctx;
	gint top = column_top(self, region, x, z, near_y + 64, near_y - 64);
	gint t[3] = { x, top, z };
	gboolean rod;
	guint i;

	if (top == G_MININT)
		return FALSE;

	/* 1. the nearest rod open to the sky takes it */
	rod = rod_near(self, region, x, top, z, t);

	/* 2. everyone near sees it and hears it */
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		gdouble ddx = s->pos[0] - (t[0] + 0.5);
		gdouble ddz = s->pos[2] - (t[2] + 0.5);

		if (ddx * ddx + ddz * ddz <= THUNDER_RANGE * THUNDER_RANGE)
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_LIGHTNING, "(iiib)", t[0], t[1], t[2], rod));
	}
	if (out != NULL)
		memcpy(out, t, sizeof(t));
	if (out_rod != NULL)
		*out_rod = rod;
	if (rod)
		return TRUE;

	/* 3. off a rod: it hurts what stands near, burns and surges */
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		gboolean indoors;

		/* a camper or a train's car keeps it off whoever is in it (0.78) */
		craft_mobile_grid_comfort(self, region, s, &indoors);
		if (indoors)
			continue;
		if (!s->dead && s->mode == CRAFT_GAME_MODE_SURVIVAL && fabs(s->pos[0] - (t[0] + 0.5)) <= STRIKE_REACH &&
		    fabs(s->pos[2] - (t[2] + 0.5)) <= STRIKE_REACH && fabs(s->pos[1] - (t[1] + 1)) <= STRIKE_REACH + 1)
		{
			craft_player_hurt_by(self, region, s, STRIKE_HURT, "lightning");
			s->burn_ticks = MAX(s->burn_ticks, 4u * self->tick_rate);
		}
	}
	ctx.server = self;
	ctx.region = region;
	ctx.dt = 1.0 / self->tick_rate;
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gdouble p[3];

		if (craft_entity_is_removed(e))
			continue;
		craft_entity_get_position(e, p);
		if (fabs(p[0] - (t[0] + 0.5)) <= STRIKE_REACH && fabs(p[2] - (t[2] + 0.5)) <= STRIKE_REACH &&
		    fabs(p[1] - (t[1] + 1)) <= STRIKE_REACH + 1)
			{
				region->dry_hit = TRUE;
				craft_entity_hurt(e, &ctx, STRIKE_HURT, 0);
				region->dry_hit = FALSE;
			}
	}
	if (self->weather.fire_spreads)
		light(self, region, t[0], t[1], t[2]);
	craft_power_surge(self, region, t[0], t[1], t[2], STRIKE_REACH);
	return TRUE;
}

/* ── the region tick ─────────────────────────────────────────────────── */

static gboolean
weather_differs(
	const CraftWeather *a,
	const CraftWeather *b
){
	return a->kind != b->kind || a->season != b->season || fabs(a->intensity - b->intensity) > 0.05 ||
	       fabs(a->temperature - b->temperature) > 0.02 || fabs(a->sunlight - b->sunlight) > 0.05 ||
	       fabs(a->wind - b->wind) > 0.05;
}

/**
 * craft_weather_send: (skip)
 * @s: a player
 * @w: the weather where they are
 *
 * Tells the player (and remembers what they were told).
 */
void
craft_weather_send(
	CraftSession       *s,
	const CraftWeather *w
){
	s->weather = *w;
	s->weather_sent = TRUE;
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_WEATHER, "(yydddd)", (guchar)w->kind, (guchar)w->season,
	                                              w->intensity, w->temperature, w->sunlight, w->wind));
}

/**
 * craft_weather_region_tick: (skip)
 * @self: the server
 * @region: the region (its thread)
 *
 * The weather's part of a region tick (see the top of this file).
 */
void
craft_weather_region_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	guint tps = MAX(self->tick_rate, 1u);
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		gint px = (gint)floor(s->pos[0]);
		gint py = (gint)floor(s->pos[1]);
		gint pz = (gint)floor(s->pos[2]);
		CraftWeather w;

		if (s->kick != NULL)
			continue;
		/* fire burns who stands in it */
		if (self->weather.fire != LRG_VOXEL_AIR && !s->dead && s->mode == CRAFT_GAME_MODE_SURVIVAL &&
		    loaded(region, px, py, pz) &&
		    (lrg_voxel_world_get_voxel(region->world, px, py, pz) == self->weather.fire ||
		     lrg_voxel_world_get_voxel(region->world, px, py + 1, pz) == self->weather.fire))
			s->burn_ticks = MAX(s->burn_ticks, 2u * tps);
		/* once a second (each player on their own tick) */
		if ((region->ticks + s->id) % tps != 0)
			continue;
		craft_server_weather_at(self, px, pz, &w);
		if (!s->weather_sent || weather_differs(&w, &s->weather))
		{
			gboolean comes = w.kind == CRAFT_WEATHER_STORM && (!s->weather_sent || s->weather.kind != CRAFT_WEATHER_STORM);

			craft_weather_send(s, &w);
			if (comes)
				warn_of_storm(self, region, s);
		}
		/* rain puts out a burning player */
		if ((w.kind == CRAFT_WEATHER_RAIN || w.kind == CRAFT_WEATHER_STORM) && w.intensity > 0.0 && s->burn_ticks > 0 &&
		    sky_open(self, region, px, py + 2, pz))
			s->burn_ticks = 0;
		/* lightning, about every six seconds near each player at full storm */
		if (w.kind == CRAFT_WEATHER_STORM && self->weather.lightning &&
		    g_random_double() < STRIKES_PER_SECOND * w.intensity)
			craft_weather_strike(self, region, px + g_random_int_range(-STRIKE_RANGE, STRIKE_RANGE + 1),
			                     pz + g_random_int_range(-STRIKE_RANGE, STRIKE_RANGE + 1), py, NULL, NULL);
	}
	if (self->weather.change_blocks)
		blocks_tick(self, region);
}

/**
 * craft_weather_growth: (skip)
 * @self: the server
 * @x: block X of a crop
 * @z: block Z
 *
 * Returns: how fast crops grow there now (1: as usual; rain helps, winter
 *   nearly stops them)
 */
gdouble
craft_weather_growth(
	CraftServer *self,
	gint         x,
	gint         z
){
	CraftWeather w;

	craft_server_weather_at(self, x, z, &w);
	return w.growth;
}

/**
 * craft_weather_use_barrel: (skip)
 * @self: the server
 * @region: the region (its thread)
 * @x: block X of a rain barrel
 * @y: block Y
 * @z: block Z
 * @fill: pour a bucket in (%TRUE) or take one out
 *
 * Returns: whether a bucket's worth went in or came out
 */
gboolean
craft_weather_use_barrel(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gboolean         fill
){
	guint16 state;
	guint level;

	if (self->weather.rain_barrel == LRG_VOXEL_AIR ||
	    lrg_voxel_world_get_voxel(region->world, x, y, z) != self->weather.rain_barrel)
		return FALSE;
	state = lrg_voxel_world_get_state(region->world, x, y, z);
	level = state & 7u;
	if (fill ? level >= BARREL_MAX : level == 0)
		return FALSE;
	level = fill ? level + 1 : level - 1;
	set_block(self, region, x, y, z, self->weather.rain_barrel, (guint16)((state & ~7u) | level));
	return TRUE;
}

/* fragile: a block a storm's wind tears off the top of the world */
static gboolean
fragile(
	CraftServer *self,
	guint16      id
){
	return self->weather.fragile != NULL && g_hash_table_contains(self->weather.fragile, GUINT_TO_POINTER((guint)id));
}

/**
 * craft_weather_flood: (skip)
 * @self: the server
 * @region: the region (its thread)
 * @x: block X of open water in a heavy storm
 * @y: its Y
 * @z: its Z
 *
 * Floods (0.65): the storm's water spills, a little, into the air beside
 * it at the same height that has ground under it, now and then: a
 * river or a pond overflows onto its banks during the storm. Only full
 * water spills, and what stands more than FLOOD_REACH blocks from deep
 * water soaks away, so a flood has an edge however long it rains. The
 * spilled water is thin, and dries away in the sun afterwards
 * (weather_on_block).
 */
void
craft_weather_flood(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	static const gint side[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
	guint i;

	if (self->fluid.water == LRG_VOXEL_AIR)
		return;
	for (i = 0; i < 4; i++)
	{
		gint nx = x + side[i][0];
		gint nz = z + side[i][1];

		if (g_random_double() >= FLOOD_SPILL || !loaded(region, nx, y, nz) || !loaded(region, nx, y - 1, nz))
			continue;
		if (lrg_voxel_world_get_voxel(region->world, nx, y, nz) != LRG_VOXEL_AIR ||
		    !lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(region->world, nx, y - 1, nz)))
			continue;
		/* 0.68: a claim keeps the storm out unless its owner lets it in */
		if (!craft_claims_flag(self, nx, nz, CRAFT_CLAIM_FLAG_STORMS))
			continue;
		craft_fluids_pour(self, region, nx, y, nz, self->fluid.water, FLOOD_POUR);
	}
}
