/* craft-world-generator.c - terrain for librecraft worlds
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A subclass of libregnum's LrgVoxelGenerator.  The terrain itself comes
 * from a noise recipe (data/worldgen/<kind>.rvgen, the same file lrgeditor
 * reads) for the `classic` kind, or from the overworld generator
 * (craft-overworld.c, data/worldgen/overworld.yaml) for `overworld`, and
 * this class adds what makes it a bounded librecraft world:
 *
 *   - nothing below min_y or above max_y,
 *   - a bedrock floor: solid at min_y, thinning out over the next 4 rows,
 *   - deepslate replacing stone below y = 0, blended over 8 rows.
 *
 * Like every LrgVoxelGenerator it is pure: the result depends only on
 * the recipe, the seed and the chunk coordinate, and it may run on many
 * worker threads at once.  The "void" kind has no recipe and makes only
 * a small stone platform at the spawn.
 */

#include "librecraft.h"
#include "craft-overworld-city-private.h"

#include <math.h>
#include <sys/stat.h>
#include <glib/gstdio.h>
#include <string.h>

struct _CraftWorldGenerator
{
	LrgVoxelGenerator       parent_instance;

	gchar                  *kind;         /* overworld, classic, flat, void */
	gchar                  *recipe_path;  /* (nullable) */
	LrgVoxelNoiseGenerator *terrain;      /* (owned) (nullable): classic and flat */
	CraftOverworld         *overworld;    /* (owned) (nullable): overworld */
	CraftDeep              *deep;         /* (owned) (nullable): the Deep's band (craft-dimension.h), every kind */
	CraftMoon              *moon;         /* (owned) (nullable): the Moon's band (0.52), every kind */
	CraftMars              *mars;         /* (owned) (nullable): Mars's (0.79), every kind */
	gint                    min_y;
	gint                    max_y;

	/* block ids, looked up once (0 when the registry lacks one) */
	guint16                 bedrock;
	guint16                 stone;
	guint16                 deepslate;
	guint16                 crude_oil;
	guint16                 oil_seep;

	/* open oil pools (0.46, overworld2 only) and what they stain */
	gboolean                pools;
	guint16                 tar_sand;
	guint16                 soaked_dirt;
	guint16                 stained_grass;
	guint16                 stained_dirt;
	guint16                 stained_sand;
	guint16                 stained_gravel;
	guint16                 dead_bush;
	GHashTable             *grassy;   /* block ids that stain as grass */
	GHashTable             *earthy;   /* dirt-like ids that stain as dirt */
	guint16                 sand;
	guint16                 red_sand;
	guint16                 gravel;
};

G_DEFINE_FINAL_TYPE(CraftWorldGenerator, craft_world_generator, LRG_TYPE_VOXEL_GENERATOR)

#define BEDROCK_ROWS   (5)
#define DEEPSLATE_TOP  (0)
#define DEEPSLATE_BLEND (8)
#define VOID_PLATFORM_Y (64)

/*
 * post_process:
 *
 * Applies the world bounds, bedrock and deepslate to a chunk the recipe
 * filled.  Every random choice is lrg_voxel_hash3() of the cell and the
 * seed, so it is reproducible on any thread and any platform.
 */
static void
post_process(
	CraftWorldGenerator *self,
	gint              cx,
	gint              cy,
	gint              cz,
	LrgVoxelChunk    *chunk
){
	guint32 seed;
	gint base_y;
	gint ly;

	seed = lrg_voxel_generator_get_seed(LRG_VOXEL_GENERATOR(self));
	base_y = cy * CRAFT_CHUNK_SIZE;
	for (ly = 0; ly < CRAFT_CHUNK_SIZE; ly++)
	{
		gint y = base_y + ly;
		gint lx;
		gint lz;

		/* the rows nothing touches skip the per-cell work */
		if (y > MAX(self->min_y + BEDROCK_ROWS, DEEPSLATE_TOP) && y <= self->max_y)
			continue;
		for (lz = 0; lz < CRAFT_CHUNK_SIZE; lz++)
		{
			for (lx = 0; lx < CRAFT_CHUNK_SIZE; lx++)
			{
				gint x = cx * CRAFT_CHUNK_SIZE + lx;
				gint z = cz * CRAFT_CHUNK_SIZE + lz;
				guint16 id;

				if (y < self->min_y || y > self->max_y)
				{
					lrg_voxel_chunk_set(chunk, (guint)lx, (guint)ly, (guint)lz, LRG_VOXEL_AIR);
					continue;
				}
				/* bedrock: always at min_y, then rarer each row up */
				if (y < self->min_y + BEDROCK_ROWS && self->bedrock != 0)
				{
					guint32 roll = lrg_voxel_hash3(x, y, z, seed ^ 0xbed70cu) % BEDROCK_ROWS;

					if (y == self->min_y || (gint)roll >= y - self->min_y)
					{
						lrg_voxel_chunk_set(chunk, (guint)lx, (guint)ly, (guint)lz, self->bedrock);
						continue;
					}
				}
				/* deepslate replaces plain stone (ores stay ores) */
				if (y < DEEPSLATE_TOP && self->deepslate != 0)
				{
					id = lrg_voxel_chunk_get(chunk, (guint)lx, (guint)ly, (guint)lz);
					if (id == self->stone)
					{
						gint depth = DEEPSLATE_TOP - y;

						if (depth >= DEEPSLATE_BLEND ||
						    (gint)(lrg_voxel_hash3(x, y, z, seed ^ 0xdee95u) % DEEPSLATE_BLEND) < depth)
							lrg_voxel_chunk_set(chunk, (guint)lx, (guint)ly, (guint)lz, self->deepslate);
					}
				}
			}
		}
	}
}

/**
 * craft_world_generator_pool:
 * @self: a generator
 * @r: a reservoir
 * @radius: (out) (optional): the pool's basin radius
 *
 * Whether @r opens as an oil pool in this world (0.46): the generator
 * opens pools (overworld2), the reservoir's hash says so
 * (craft_oil_reservoir_pool()), its centre is above the sea, and the ground
 * over the basin is level (within a block), so no oil hangs off a slope.
 * Pure: a function of the seed and the terrain.
 *
 * Returns: %TRUE when there is a pool
 */
gboolean
craft_world_generator_pool(
	CraftWorldGenerator     *self,
	const CraftOilReservoir *r,
	gint                    *radius
){
	guint32 seed;
	gint rad = 0;
	gint level;
	gint dx;
	gint dz;

	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), FALSE);
	g_return_val_if_fail(r != NULL, FALSE);
	seed = lrg_voxel_generator_get_seed(LRG_VOXEL_GENERATOR(self));
	if (!self->pools || self->tar_sand == 0 || !craft_oil_reservoir_pool(seed, r, &rad))
		return FALSE;
	/* a railway without end, its stops and its towns come first (0.75) */
	if (craft_world_generator_has_mainline(self) &&
	    craft_overworld_city_claims(self->overworld, r->center[0], r->center[2], rad + 1 + CRAFT_OIL_POOL_RING))
		return FALSE;
	level = craft_world_generator_surface_height(self, r->center[0], r->center[2]);
	if (level <= craft_world_generator_get_sea_level(self))
		return FALSE;
	for (dz = -rad - 1; dz <= rad + 1; dz++)
		for (dx = -rad - 1; dx <= rad + 1; dx++)
			if (dx * dx + dz * dz <= (rad + 1) * (rad + 1) &&
			    ABS(craft_world_generator_surface_height(self, r->center[0] + dx, r->center[2] + dz) - level) > 1)
				return FALSE;
	if (radius != NULL)
		*radius = rad;
	return TRUE;
}

/*
 * place_pool:
 *
 * An open oil pool (0.46, overworld2) over a seeping reservoir, drawn by
 * every chunk it touches (each writes only its own cells): a basin of
 * crude source cells level with the ground at the centre, oil-soaked dirt
 * under it, a rim of tar and a ring of stained ground with its plants
 * dead.  Everything is a pure function of the seed and the reservoir.
 */
static void
place_pool(
	CraftWorldGenerator     *self,
	const CraftOilReservoir *r,
	gint                     radius,
	gint                     x0,
	gint                     y0,
	gint                     z0,
	LrgVoxelChunk           *chunk
){
	guint32 seed = lrg_voxel_generator_get_seed(LRG_VOXEL_GENERATOR(self));
	gint outer = radius + 1 + CRAFT_OIL_POOL_RING;
	gint level = craft_world_generator_surface_height(self, r->center[0], r->center[2]);
	gint x;
	gint z;

	/* nothing of it in this chunk's columns or rows */
	if (r->center[0] + outer < x0 || r->center[0] - outer >= x0 + CRAFT_CHUNK_SIZE ||
	    r->center[2] + outer < z0 || r->center[2] - outer >= z0 + CRAFT_CHUNK_SIZE ||
	    level + 4 < y0 || level - 3 - 8 >= y0 + CRAFT_CHUNK_SIZE)
		return;
	for (z = MAX(z0, r->center[2] - outer); z < MIN(z0 + CRAFT_CHUNK_SIZE, r->center[2] + outer + 1); z++)
		for (x = MAX(x0, r->center[0] - outer); x < MIN(x0 + CRAFT_CHUNK_SIZE, r->center[0] + outer + 1); x++)
		{
			gdouble d = sqrt((gdouble)((x - r->center[0]) * (x - r->center[0]) + (z - r->center[2]) * (z - r->center[2])));
			/* a ragged edge: up to half a block either way */
			gdouble jag = ((lrg_voxel_hash3(x, 0x0902, z, seed) & 0xffu) / 255.0 - 0.5);
			gint top = craft_world_generator_surface_height(self, x, z);
			gint y;

			if (d + jag <= (gdouble)radius)
			{
				/* the basin: crude down to two blocks at the middle, soaked
				 * dirt under it, open air above the oil */
				gint depth = (d + jag <= radius - 1.5) ? 2 : 1;

				for (y = level - depth - 1; y <= MAX(top, level) + 2; y++)
				{
					guint16 id;
					guint16 state = 0;

					if (y < y0 || y >= y0 + CRAFT_CHUNK_SIZE || y < self->min_y + BEDROCK_ROWS || y > self->max_y)
						continue;
					if (y == level - depth - 1)
						id = self->soaked_dirt;
					else if (y <= level)
					{
						id = self->crude_oil;
						/* a source: the reservoir keeps it full until capped */
						state = lrg_voxel_fluid_state_new(LRG_VOXEL_FLUID_FULL, LRG_VOXEL_FLUID_FLOW_NONE, TRUE);
					}
					else
						id = LRG_VOXEL_AIR;
					if (id != LRG_VOXEL_AIR || y > level)
						lrg_voxel_chunk_set_full(chunk, (guint)(x - x0), (guint)(y - y0), (guint)(z - z0), id, state);
				}
				continue;
			}
			if (d + jag > (gdouble)outer)
				continue;
			if (top < y0 || top >= y0 + CRAFT_CHUNK_SIZE)
				continue;
			/* the rim: tar; then the ring of stained ground */
			{
				guint16 here = lrg_voxel_chunk_get(chunk, (guint)(x - x0), (guint)(top - y0), (guint)(z - z0));
				guint16 to = LRG_VOXEL_AIR;

				if (d + jag <= radius + 1.0)
					to = self->tar_sand;
				else if (g_hash_table_contains(self->grassy, GUINT_TO_POINTER((guint)here)))
					to = self->stained_grass;
				else if (g_hash_table_contains(self->earthy, GUINT_TO_POINTER((guint)here)))
					to = self->stained_dirt;
				else if (here == self->sand || here == self->red_sand)
					to = self->stained_sand;
				else if (here == self->gravel)
					to = self->stained_gravel;
				/* the far edge of the ring is patchy */
				if (to == LRG_VOXEL_AIR || (d + jag > outer - 1.0 && (lrg_voxel_hash3(x, top, z, seed ^ 0x51u) & 3u) == 0))
					continue;
				lrg_voxel_chunk_set(chunk, (guint)(x - x0), (guint)(top - y0), (guint)(z - z0), to);
				/* what grew there is dead: a dead bush here and there */
				if (top + 1 < y0 + CRAFT_CHUNK_SIZE)
				{
					guint16 above = lrg_voxel_chunk_get(chunk, (guint)(x - x0), (guint)(top + 1 - y0), (guint)(z - z0));

					if (above != LRG_VOXEL_AIR && above != self->crude_oil)
						lrg_voxel_chunk_set(chunk, (guint)(x - x0), (guint)(top + 1 - y0), (guint)(z - z0),
						                    ((lrg_voxel_hash3(x, top + 1, z, seed) & 3u) == 0) ? self->dead_bush : LRG_VOXEL_AIR);
				}
			}
		}
}

/*
 * place_oil:
 *
 * Fills the part of any reservoir inside this chunk with crude (only rock
 * turns to oil: caves cutting through a reservoir stay open), and marks
 * the surface above a seeping reservoir with an oil seep.
 */
static void
place_oil(
	CraftWorldGenerator *self,
	gint                 cx,
	gint                 cy,
	gint                 cz,
	LrgVoxelChunk       *chunk
){
	guint32 seed = lrg_voxel_generator_get_seed(LRG_VOXEL_GENERATOR(self));
	gint x0 = cx * CRAFT_CHUNK_SIZE;
	gint y0 = cy * CRAFT_CHUNK_SIZE;
	gint z0 = cz * CRAFT_CHUNK_SIZE;
	CraftOilReservoir r;
	gint cell_x;
	gint cell_z;

	if (self->crude_oil == 0)
		return;
	/* a chunk lies in one cell (128 is a multiple of 32) */
	cell_x = (x0 >= 0) ? x0 / CRAFT_OIL_CELL : -((-x0 - 1) / CRAFT_OIL_CELL) - 1;
	cell_z = (z0 >= 0) ? z0 / CRAFT_OIL_CELL : -((-z0 - 1) / CRAFT_OIL_CELL) - 1;
	/* overworld2's oil pools (0.46): a pool near its cell's edge reaches
	 * into chunks of the next cell, so the cells around are asked too */
	if (self->pools && self->tar_sand != 0)
	{
		gint dx;
		gint dz;

		for (dz = -1; dz <= 1; dz++)
			for (dx = -1; dx <= 1; dx++)
			{
				CraftOilReservoir n;
				gint radius = 0;

				if (craft_oil_reservoir_in_cell(seed, cell_x + dx, cell_z + dz, self->min_y, &n) &&
				    craft_world_generator_pool(self, &n, &radius))
					place_pool(self, &n, radius, x0, y0, z0, chunk);
			}
	}
	if (!craft_oil_reservoir_in_cell(seed, cell_x, cell_z, self->min_y, &r))
		return;

	/* the body */
	if (y0 + CRAFT_CHUNK_SIZE > r.center[1] - r.radius_v && y0 <= r.center[1] + r.radius_v &&
	    x0 + CRAFT_CHUNK_SIZE > r.center[0] - r.radius_h && x0 <= r.center[0] + r.radius_h &&
	    z0 + CRAFT_CHUNK_SIZE > r.center[2] - r.radius_h && z0 <= r.center[2] + r.radius_h)
	{
		gint lx;
		gint ly;
		gint lz;

		for (ly = 0; ly < CRAFT_CHUNK_SIZE; ly++)
			for (lz = 0; lz < CRAFT_CHUNK_SIZE; lz++)
				for (lx = 0; lx < CRAFT_CHUNK_SIZE; lx++)
				{
					guint16 id;

					if (!craft_oil_reservoir_contains(&r, x0 + lx, y0 + ly, z0 + lz))
						continue;
					id = lrg_voxel_chunk_get(chunk, (guint)lx, (guint)ly, (guint)lz);
					if (id == self->stone || id == self->deepslate)
						lrg_voxel_chunk_set(chunk, (guint)lx, (guint)ly, (guint)lz, self->crude_oil);
				}
	}

	/* overworld2 (0.46): a pool (drawn above) takes the seep's place */
	if (craft_world_generator_pool(self, &r, NULL))
		return;
	/* nor on the endless line (0.75) */
	if (craft_world_generator_has_mainline(self) && craft_overworld_city_claims(self->overworld, r.center[0], r.center[2], 0))
		return;
	/* the seep: the surface block over the centre turns to tar */
	if (r.seep && self->oil_seep != 0 && r.center[0] >= x0 && r.center[0] < x0 + CRAFT_CHUNK_SIZE &&
	    r.center[2] >= z0 && r.center[2] < z0 + CRAFT_CHUNK_SIZE)
	{
		gint top = craft_world_generator_surface_height(self, r.center[0], r.center[2]);

		if (top >= y0 && top < y0 + CRAFT_CHUNK_SIZE &&
		    lrg_voxel_chunk_get(chunk, (guint)(r.center[0] - x0), (guint)(top - y0), (guint)(r.center[2] - z0)) != LRG_VOXEL_AIR)
			lrg_voxel_chunk_set(chunk, (guint)(r.center[0] - x0), (guint)(top - y0), (guint)(r.center[2] - z0), self->oil_seep);
	}
}

static void
craft_world_generator_generate_chunk(
	LrgVoxelGenerator *generator,
	gint               cx,
	gint               cy,
	gint               cz,
	LrgVoxelChunk     *chunk
){
	CraftWorldGenerator *self = CRAFT_WORLD_GENERATOR(generator);
	gint low;
	gint high;

	low = cy * CRAFT_CHUNK_SIZE;
	high = low + CRAFT_CHUNK_SIZE - 1;
	/* wholly outside the world: stays air */
	if (high < self->min_y || low > self->max_y)
		return;
	/* the Moon's band */
	if (self->moon != NULL && craft_dimension_at((gdouble)cx * CRAFT_CHUNK_SIZE, (gdouble)cz * CRAFT_CHUNK_SIZE) == CRAFT_DIMENSION_MOON)
	{
		craft_moon_generate(self->moon, cx, cy, cz, chunk);
		lrg_voxel_chunk_compact(chunk);
		return;
	}
	/* Mars's */
	if (self->mars != NULL && craft_dimension_at((gdouble)cx * CRAFT_CHUNK_SIZE, (gdouble)cz * CRAFT_CHUNK_SIZE) == CRAFT_DIMENSION_MARS)
	{
		craft_mars_generate(self->mars, cx, cy, cz, chunk);
		lrg_voxel_chunk_compact(chunk);
		return;
	}
	/* the Deep's band */
	if (self->deep != NULL && craft_dimension_at((gdouble)cx * CRAFT_CHUNK_SIZE, (gdouble)cz * CRAFT_CHUNK_SIZE) == CRAFT_DIMENSION_DEEP)
	{
		craft_deep_generate(self->deep, cx, cy, cz, chunk);
		lrg_voxel_chunk_compact(chunk);
		return;
	}
	/* the crossing (0.79) is empty in every kind of world, and so is Mars
	 * until its ground is made */
	{
		CraftDimension d = craft_dimension_at((gdouble)cx * CRAFT_CHUNK_SIZE, (gdouble)cz * CRAFT_CHUNK_SIZE);

		if (d == CRAFT_DIMENSION_TRANSIT || d == CRAFT_DIMENSION_MARS)
			return;
	}

	if (self->overworld != NULL)
	{
		craft_overworld_generate(self->overworld, cx, cy, cz, chunk);
		post_process(self, cx, cy, cz, chunk);
		place_oil(self, cx, cy, cz, chunk);
		lrg_voxel_chunk_compact(chunk);
		return;
	}
	if (self->terrain == NULL)
	{
		/* void: a 5 x 5 stone platform under the spawn */
		if (cx == 0 && cz == 0 && VOID_PLATFORM_Y - 1 >= low && VOID_PLATFORM_Y - 1 <= high)
		{
			guint lx;
			guint lz;

			for (lz = 0; lz < 5; lz++)
				for (lx = 0; lx < 5; lx++)
					lrg_voxel_chunk_set(chunk, lx, (guint)(VOID_PLATFORM_Y - 1 - low), lz, self->stone);
		}
		return;
	}

	LRG_VOXEL_GENERATOR_GET_CLASS(self->terrain)->generate_chunk(LRG_VOXEL_GENERATOR(self->terrain),
	                                                            cx, cy, cz, chunk);
	post_process(self, cx, cy, cz, chunk);
	place_oil(self, cx, cy, cz, chunk);
	lrg_voxel_chunk_compact(chunk);
}

static void
on_seed_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	CraftWorldGenerator *self = CRAFT_WORLD_GENERATOR(object);

	(void)pspec;
	(void)user_data;
	if (self->terrain != NULL)
		lrg_voxel_generator_set_seed(LRG_VOXEL_GENERATOR(self->terrain),
		                             lrg_voxel_generator_get_seed(LRG_VOXEL_GENERATOR(self)));
	if (self->overworld != NULL)
		craft_overworld_set_seed(self->overworld, lrg_voxel_generator_get_seed(LRG_VOXEL_GENERATOR(self)));
	if (self->deep != NULL)
		craft_deep_set_seed(self->deep, lrg_voxel_generator_get_seed(LRG_VOXEL_GENERATOR(self)));
	if (self->mars != NULL)
		craft_mars_set_seed(self->mars, (guint32)lrg_voxel_generator_get_seed(LRG_VOXEL_GENERATOR(self)));
	if (self->moon != NULL)
		craft_moon_set_seed(self->moon, (guint32)lrg_voxel_generator_get_seed(LRG_VOXEL_GENERATOR(self)));
}

static void
craft_world_generator_finalize(
	GObject *object
){
	CraftWorldGenerator *self = CRAFT_WORLD_GENERATOR(object);

	g_clear_object(&self->terrain);
	g_clear_pointer(&self->overworld, craft_overworld_free);
	g_clear_pointer(&self->deep, craft_deep_free);
	g_clear_pointer(&self->moon, craft_moon_free);
	g_clear_pointer(&self->mars, craft_mars_free);
	g_clear_pointer(&self->kind, g_free);
	g_clear_pointer(&self->recipe_path, g_free);
	g_clear_pointer(&self->grassy, g_hash_table_unref);
	g_clear_pointer(&self->earthy, g_hash_table_unref);
	G_OBJECT_CLASS(craft_world_generator_parent_class)->finalize(object);
}

static void
craft_world_generator_class_init(
	CraftWorldGeneratorClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_world_generator_finalize;
	LRG_VOXEL_GENERATOR_CLASS(klass)->generate_chunk = craft_world_generator_generate_chunk;
}

static void
craft_world_generator_init(
	CraftWorldGenerator *self
){
	/* the recipe's seed follows ours */
	g_signal_connect(self, "notify::seed", G_CALLBACK(on_seed_changed), NULL);
}

/**
 * craft_world_generator_new:
 * @registry: the block registry (names in recipes resolve against it)
 * @kind: `overworld`, `classic` (also accepted as `default`, its name
 *   before 0.15), `flat` or `void`
 * @seed: the world seed
 * @min_y: the lowest block of the world
 * @max_y: the highest block of the world
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the generator, or %NULL when the
 *   kind is unknown or its recipe does not load
 */
CraftWorldGenerator *
craft_world_generator_new(
	LrgVoxelBlockRegistry  *registry,
	const gchar            *kind,
	guint32                 seed,
	gint                    min_y,
	gint                    max_y,
	GError                **error
){
	return craft_world_generator_new_for_world(registry, kind, seed, min_y, max_y, NULL, error);
}

/* a file of a mod or of somebody's world: a plain one, of a sane size */
#define EXTRA_MAX_BYTES (4 * 1024 * 1024)

static gboolean
plain_file(
	const gchar *path
){
	GStatBuf st;

	return g_stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= EXTRA_MAX_BYTES;
}

/* the YAML files of a directory, by name; none when it is not there */
static GPtrArray *
yaml_files(
	const gchar *dir
){
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GDir) d = g_dir_open(dir, 0, NULL);
	const gchar *name;

	while (d != NULL && (name = g_dir_read_name(d)) != NULL && out->len < 1024)
	{
		g_autofree gchar *path = g_build_filename(dir, name, NULL);

		if (*name != '.' && g_str_has_suffix(name, ".yaml") && plain_file(path))
			g_ptr_array_add(out, g_steal_pointer(&path));
	}
	g_ptr_array_sort_values(out, (GCompareFunc)g_strcmp0);
	return out;
}

/* a kind with a railway that never ends */
static gboolean
is_line(
	const gchar *kind
){
	return strcmp(kind, "mainline") == 0 || strcmp(kind, "mainline2") == 0 || strcmp(kind, "mainline3") == 0;
}

/* overworld4, city4 and mainline3 (0.97): overworld3, city3 and mainline2 with
 * biomes that mix in patches instead of column by column */
static gboolean
has_patches(
	const gchar *kind
){
	return strcmp(kind, "overworld4") == 0 || strcmp(kind, "city4") == 0 || strcmp(kind, "mainline3") == 0;
}

/* a kind's own cities, and the line of `mainline` */
static OwCity *
make_city(
	LrgVoxelBlockRegistry  *registry,
	const gchar            *kind,
	const gchar            *world_dir,
	GError                **error
){
	g_autofree gchar *city_path = g_build_filename(craft_get_data_dir(), "worldgen", strcmp(kind, "city") == 0 ? "city.yaml" : "city2.yaml", NULL);
	OwCity *city = craft_overworld_city_new(registry, city_path, error);
	guint n_own;
	guint pass;
	guint i;

	if (city == NULL)
		return NULL;
	n_own = city->n_bp;
	/* city3 and mainline2 (0.97): city2 and mainline with stairs that can be climbed */
	city->climbs = strcmp(kind, "city3") == 0 || strcmp(kind, "mainline2") == 0 || has_patches(kind);
	/* and (0.97) fuel: one town of seven had a gas station, and two modes run
	 * on it; a smaller one goes on the lots a town has */
	for (i = 0; city->climbs && i < city->n_bp; i++)
		if (city->bp[i].layout == LAYOUT_GAS_STATION)
		{
			city->bp[i].weight *= 8.0f;
			city->bp[i].min_w = MIN(city->bp[i].min_w, 14);
			city->bp[i].min_d = MIN(city->bp[i].min_d, 12);
		}
	/* the world's own buildings (0.81), before the line, whose places name them */
	for (pass = 0; pass < 2; pass++)
	{
		g_autoptr(GPtrArray) files = NULL;

		if (pass == 1 && is_line(kind))
		{
			/* mainline (0.75): city2 with a railway that never ends */
			g_autofree gchar *line_path = g_build_filename(craft_get_data_dir(), "worldgen", "mainline.yaml", NULL);

			city->n_own = n_own;
			if (!craft_overworld_line_load(city, line_path, error))
				goto fail;
			city->n_own = 0;
		}
		if (world_dir == NULL || strcmp(kind, "city") == 0 || (pass == 1 && city->line == NULL))
			continue;
		{
			g_autofree gchar *dir = g_build_filename(world_dir, "worldgen", pass == 0 ? "buildings" : "sites", NULL);

			files = yaml_files(dir);
		}
		city->from_world = TRUE;
		for (i = 0; i < files->len; i++)
			if (pass == 0 ? !craft_overworld_city_add_file(city, g_ptr_array_index(files, i), error)
			              : !craft_overworld_line_add_file(city, g_ptr_array_index(files, i), error))
				goto fail;
		city->from_world = FALSE;
	}
	return city;

fail:
	craft_overworld_city_free(city);
	return NULL;
}

/**
 * craft_world_generator_collect_extras:
 * @registry: the block registry
 * @kind: a new world's kind
 * @mods: (element-type CraftMod): the mods it is made with, in order
 * @world_dir: (type filename): the world
 * @error: return location for a #GError
 *
 * Copies the mods' `buildings/` and, for `mainline`, `sites/` into a new
 * world's `worldgen/`, from where its generator reads them ever after: a
 * mod that changes or goes never moves the ground of a world that is
 * there.  A file that is wrong is left out with a warning.
 *
 * Returns: how many files the world was given, or -1 when it could not be
 *   written
 */
gint
craft_world_generator_collect_extras(
	LrgVoxelBlockRegistry  *registry,
	const gchar            *kind,
	GPtrArray              *mods,
	const gchar            *world_dir,
	GError                **error
){
	OwCity *city;
	gint n = 0;
	guint pass;
	guint i;
	guint k;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry) && kind != NULL && world_dir != NULL, -1);
	if (mods == NULL || (strcmp(kind, "city2") != 0 && strcmp(kind, "city3") != 0 && strcmp(kind, "city4") != 0 && !is_line(kind)))
		return 0;
	city = make_city(registry, kind, NULL, error);
	if (city == NULL)
		return -1;
	for (pass = 0; pass < (city->line != NULL ? 2u : 1u); pass++)
	{
		const gchar *sub = (pass == 0) ? "buildings" : "sites";
		g_autofree gchar *to = g_build_filename(world_dir, "worldgen", sub, NULL);

		for (i = 0; i < mods->len; i++)
		{
			CraftMod *mod = g_ptr_array_index(mods, i);
			g_autofree gchar *from = g_build_filename(craft_mod_get_directory(mod), sub, NULL);
			g_autoptr(GPtrArray) files = yaml_files(from);

			for (k = 0; k < files->len; k++)
			{
				const gchar *path = g_ptr_array_index(files, k);
				g_autoptr(GError) local = NULL;
				/* numbered: they are read back in this order */
				g_autofree gchar *name = g_strdup_printf("%03d-%s.yaml", n, craft_mod_get_id(mod));
				g_autofree gchar *out = g_build_filename(to, name, NULL);
				g_autofree gchar *text = NULL;
				gsize len = 0;

				if (pass == 0 ? !craft_overworld_city_add_file(city, path, &local) : !craft_overworld_line_add_file(city, path, &local))
				{
					g_message("librecraft: mod %s: left out of the new world: %s", craft_mod_get_id(mod), local->message);
					continue;
				}
				if (g_mkdir_with_parents(to, 0755) != 0 || !g_file_get_contents(path, &text, &len, &local) ||
				    !g_file_set_contents(out, text, (gssize)len, &local))
				{
					g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot write %s: %s", out, local != NULL ? local->message : g_strerror(errno));
					craft_overworld_city_free(city);
					return -1;
				}
				n++;
			}
		}
	}
	craft_overworld_city_free(city);
	return n;
}

/**
 * craft_world_generator_check_extra:
 * @registry: the block registry
 * @buildings: (element-type filename) (nullable): building files
 * @sites: (element-type filename) (nullable): files of places along the line
 * @error: return location for a #GError
 *
 * Whether a mod's buildings and places would go into a new world.
 *
 * Returns: %FALSE with @error at the first that would not
 */
gboolean
craft_world_generator_check_extra(
	LrgVoxelBlockRegistry  *registry,
	GPtrArray              *buildings,
	GPtrArray              *sites,
	GError                **error
){
	OwCity *city = make_city(registry, "mainline", NULL, error);
	gboolean ok = city != NULL;
	guint i;

	for (i = 0; ok && buildings != NULL && i < buildings->len; i++)
		ok = craft_overworld_city_add_file(city, g_ptr_array_index(buildings, i), error);
	for (i = 0; ok && sites != NULL && i < sites->len; i++)
		ok = craft_overworld_line_add_file(city, g_ptr_array_index(sites, i), error);
	if (city != NULL)
		craft_overworld_city_free(city);
	return ok;
}

/**
 * craft_world_generator_new_for_world:
 * @registry: the block registry
 * @kind: as craft_world_generator_new()
 * @seed: the world seed
 * @min_y: the lowest block of the world
 * @max_y: the highest block of the world
 * @world_dir: (type filename) (nullable): the world, whose `worldgen/` may
 *   hold buildings and places of its own (0.81)
 * @error: return location for a #GError
 *
 * Everything that makes a saved world's chunks uses this, so that all of
 * them make the same ones.
 *
 * Returns: (transfer full) (nullable): the generator
 */
CraftWorldGenerator *
craft_world_generator_new_for_world(
	LrgVoxelBlockRegistry  *registry,
	const gchar            *kind,
	guint32                 seed,
	gint                    min_y,
	gint                    max_y,
	const gchar            *world_dir,
	GError                **error
){
	g_autoptr(CraftWorldGenerator) self = NULL;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), NULL);
	g_return_val_if_fail(kind != NULL, NULL);

	if (min_y > max_y)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "min_y %d is above max_y %d", min_y, max_y);
		return NULL;
	}
	/* `default` was the classic terrain's name before 0.15 */
	if (strcmp(kind, "default") == 0)
		kind = "classic";
	self = g_object_new(CRAFT_TYPE_WORLD_GENERATOR, NULL);
	self->kind = g_strdup(kind);
	self->min_y = min_y;
	self->max_y = max_y;
	self->bedrock = lrg_voxel_block_registry_lookup(registry, "bedrock");
	self->stone = lrg_voxel_block_registry_lookup(registry, "stone");
	self->deepslate = lrg_voxel_block_registry_lookup(registry, "deepslate");
	self->crude_oil = lrg_voxel_block_registry_lookup(registry, "crude_oil");
	self->oil_seep = lrg_voxel_block_registry_lookup(registry, "oil_seep");
	/* what an oil pool stains (0.46) */
	{
		static const gchar *const grassy[] = { "grass", "meadow_grass", "dry_grass", "tundra_grass", "marsh_grass" };
		static const gchar *const earthy[] = { "dirt", "podzol", "moss_block", "snow", "farmland" };
		guint i;

		self->tar_sand = lrg_voxel_block_registry_lookup(registry, "tar_sand");
		self->soaked_dirt = lrg_voxel_block_registry_lookup(registry, "oil_soaked_dirt");
		self->stained_grass = lrg_voxel_block_registry_lookup(registry, "oil_stained_grass");
		self->stained_dirt = lrg_voxel_block_registry_lookup(registry, "oil_stained_dirt");
		self->stained_sand = lrg_voxel_block_registry_lookup(registry, "oil_stained_sand");
		self->stained_gravel = lrg_voxel_block_registry_lookup(registry, "oil_stained_gravel");
		self->dead_bush = lrg_voxel_block_registry_lookup(registry, "dead_bush");
		self->sand = lrg_voxel_block_registry_lookup(registry, "sand");
		self->red_sand = lrg_voxel_block_registry_lookup(registry, "red_sand");
		self->gravel = lrg_voxel_block_registry_lookup(registry, "gravel");
		self->grassy = g_hash_table_new(g_direct_hash, g_direct_equal);
		self->earthy = g_hash_table_new(g_direct_hash, g_direct_equal);
		for (i = 0; i < G_N_ELEMENTS(grassy); i++)
			if (lrg_voxel_block_registry_lookup(registry, grassy[i]) != 0)
				g_hash_table_add(self->grassy, GUINT_TO_POINTER((guint)lrg_voxel_block_registry_lookup(registry, grassy[i])));
		for (i = 0; i < G_N_ELEMENTS(earthy); i++)
			if (lrg_voxel_block_registry_lookup(registry, earthy[i]) != 0)
				g_hash_table_add(self->earthy, GUINT_TO_POINTER((guint)lrg_voxel_block_registry_lookup(registry, earthy[i])));
	}

	/* the Deep (0.31) is the same for every kind of overworld */
	{
		g_autofree gchar *deep_path = g_build_filename(craft_get_data_dir(), "worldgen", "deep.yaml", NULL);

		self->deep = craft_deep_new(registry, deep_path, seed, error);
		if (self->deep == NULL)
			return NULL;
	}
	/* the Moon (0.52), likewise: its band was never generated before, so no
	 * world's terrain changes */
	self->moon = craft_moon_new(registry, (guint32)seed);
	self->mars = craft_mars_new(registry, (guint32)seed);
	if (strcmp(kind, "overworld") == 0 || craft_world_generator_kind_has_pools(kind))
	{
		/* city (0.56): overworld2's land with people's works on it; overworld3
		 * and city2 (0.67): biomes that mix at their borders, and settlements
		 * that are not squares.  Every kind keeps its own recipe, so a world's
		 * terrain never changes under it (tests/test-golden.c) */
		gboolean two = craft_world_generator_kind_has_pools(kind);
		gboolean three = has_patches(kind) || strcmp(kind, "overworld3") == 0 || strcmp(kind, "city2") == 0 || strcmp(kind, "city3") == 0 || is_line(kind);
		gboolean city_kind = strcmp(kind, "city4") == 0 || strcmp(kind, "city") == 0 || strcmp(kind, "city2") == 0 || strcmp(kind, "city3") == 0 || is_line(kind);

		/* overworld2 (0.46): its own recipe (grass by climate) and oil pools */
		self->pools = two;
		self->recipe_path = g_build_filename(craft_get_data_dir(), "worldgen", three ? "overworld3.yaml" : two ? "overworld2.yaml" : "overworld.yaml", NULL);
		self->overworld = craft_overworld_new(registry, self->recipe_path, seed, min_y, max_y, error);
		if (self->overworld == NULL)
			return NULL;
		craft_overworld_set_patches(self->overworld, has_patches(kind));
		if (city_kind)
		{
			OwCity *city = make_city(registry, kind, world_dir, error);

			if (city == NULL)
				return NULL;
			craft_overworld_set_city(self->overworld, city);
		}
	}
	else if (strcmp(kind, "classic") == 0 || strcmp(kind, "flat") == 0)
	{
		g_autoptr(GError) local = NULL;
		g_autofree gchar *file = g_strdup_printf("%s.rvgen", (strcmp(kind, "classic") == 0) ? "default" : kind);

		self->recipe_path = g_build_filename(craft_get_data_dir(), "worldgen", file, NULL);
		self->terrain = lrg_voxel_noise_generator_new_from_file(registry, self->recipe_path, &local);
		if (self->terrain == NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: %s", self->recipe_path, local->message);
			return NULL;
		}
	}
	else if (strcmp(kind, "void") != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "unknown world generator \"%s\" (overworld4, city4, mainline3, overworld3, city3, mainline2, city2, mainline, overworld2, city, overworld, classic, flat or void)", kind);
		return NULL;
	}
	lrg_voxel_generator_set_seed(LRG_VOXEL_GENERATOR(self), seed);
	return g_steal_pointer(&self);
}

/**
 * craft_world_generator_get_kind:
 * @self: a generator
 *
 * Returns: (transfer none): `overworld`, `classic`, `flat` or `void`
 */
const gchar *
craft_world_generator_get_kind(
	CraftWorldGenerator *self
){
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), NULL);
	return self->kind;
}

/**
 * craft_world_generator_get_recipe_path:
 * @self: a generator
 *
 * Returns: (transfer none) (nullable): the recipe: an `.rvgen` file (classic,
 *   flat), `overworld.yaml` (overworld), %NULL for void
 */
/**
 * craft_world_generator_get_deep:
 * @self: a generator
 *
 * Returns: (transfer none) (nullable): the Deep's generator
 */
CraftDeep *
craft_world_generator_get_deep(
	CraftWorldGenerator *self
){
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), NULL);
	return self->deep;
}

const gchar *
craft_world_generator_get_recipe_path(
	CraftWorldGenerator *self
){
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), NULL);
	return self->recipe_path;
}

/**
 * craft_world_generator_mars_site_at: (skip)
 * @self: a generator
 * @kind: a kind of site
 * @x: block X
 * @z: block Z
 * @out_site: (out caller-allocates): the site of that part of Mars, its place
 *   in the world's own coordinates
 *
 * Returns: whether there is one (not on Mars: never)
 */
gboolean
craft_world_generator_mars_site_at(
	CraftWorldGenerator *self,
	CraftMarsSiteKind    kind,
	gint                 x,
	gint                 z,
	CraftMarsSite       *out_site
){
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), FALSE);
	if (self->mars == NULL || craft_dimension_at(x, z) != CRAFT_DIMENSION_MARS ||
	    !craft_mars_site_at(self->mars, craft_mars_get_seed(self->mars), kind, x, z - CRAFT_MARS_ORIGIN_Z, out_site))
		return FALSE;
	out_site->z += CRAFT_MARS_ORIGIN_Z;
	return TRUE;
}

/**
 * craft_world_generator_surface_height:
 * @self: a generator
 * @x: block X
 * @z: block Z
 *
 * The terrain height of a column before caves, for choosing a spawn.
 * Water fills up to sea level above it.
 *
 * Returns: the Y of the top solid block
 */
gint
craft_world_generator_surface_height(
	CraftWorldGenerator *self,
	gint              x,
	gint              z
){
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), 0);
	if (self->deep != NULL && craft_dimension_at(x, z) == CRAFT_DIMENSION_DEEP)
		return craft_deep_floor_height(self->deep, x - CRAFT_DEEP_ORIGIN_X, z);
	if (self->moon != NULL && craft_dimension_at(x, z) == CRAFT_DIMENSION_MOON)
		return craft_moon_surface_height(self->moon, x - CRAFT_MOON_ORIGIN_X, z);
	if (self->mars != NULL && craft_dimension_at(x, z) == CRAFT_DIMENSION_MARS)
		return craft_mars_surface_height(self->mars, x, z - CRAFT_MARS_ORIGIN_Z, NULL);
	if (self->overworld != NULL)
		return craft_overworld_surface_height(self->overworld, x, z);
	if (self->terrain == NULL)
		return VOID_PLATFORM_Y - 1;
	return (gint)lrg_voxel_noise_generator_height_at(self->terrain, (gfloat)x, (gfloat)z);
}

/**
 * craft_world_generator_biome_at:
 * @self: a generator
 * @x: block X
 * @z: block Z
 *
 * Returns: (transfer none) (nullable): the biome's name, or %NULL when
 *   the generator has no biomes (flat, void)
 */
const gchar *
craft_world_generator_biome_at(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z
){
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), NULL);
	if (craft_dimension_at(x, z) == CRAFT_DIMENSION_DEEP)
		return "deep";
	if (craft_dimension_at(x, z) != CRAFT_DIMENSION_OVERWORLD)
		return craft_dimension_to_string(craft_dimension_at(x, z));
	if (self->overworld != NULL)
		return craft_overworld_biome_at(self->overworld, x, z);
	if (self->terrain != NULL && g_strcmp0(self->kind, "classic") == 0)
		return lrg_voxel_noise_generator_get_biome_name(self->terrain,
		                                                lrg_voxel_noise_generator_biome_at(self->terrain, (gfloat)x, (gfloat)z));
	return NULL;
}

/**
 * craft_world_generator_lava_pool_in:
 * @self: a generator
 * @x: the square's least block X
 * @z: its least block Z
 * @size: how long its sides are
 * @out_x: (out): the X of the pool's middle
 * @out_z: (out): the Z of it
 *
 * Asks for an open lava pool, such as volcanic country has where it is flat
 * enough (0.97): the guide leads there for obsidian and magma.
 *
 * Returns: whether the overworld has one in this square
 */
gboolean
craft_world_generator_lava_pool_in(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	gint                 size,
	gint                *out_x,
	gint                *out_z
){
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), FALSE);
	g_return_val_if_fail(out_x != NULL && out_z != NULL, FALSE);
	if (self->overworld == NULL || craft_dimension_at(x, z) != CRAFT_DIMENSION_OVERWORLD)
		return FALSE;
	return craft_overworld_pool_in(self->overworld, x, z, size, out_x, out_z);
}

/**
 * craft_world_generator_oil_seep_in:
 * @self: a generator
 * @x: the square's least block X
 * @z: its least block Z
 * @size: how long its sides are
 * @out_x: (out): the X of the seep
 * @out_z: (out): the Z of it
 *
 * Asks for an oil seep on dry land (0.99): a single black block, which the
 * guide sends everybody out for.  What place_oil() draws, without drawing it.
 *
 * Returns: whether the overworld has one in this square
 */
gboolean
craft_world_generator_oil_seep_in(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	gint                 size,
	gint                *out_x,
	gint                *out_z
){
	guint32 seed;
	gint cx;
	gint cz;

	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), FALSE);
	g_return_val_if_fail(out_x != NULL && out_z != NULL && size > 0, FALSE);
	/* (a flat world has reservoirs as well, but is asked only where there is land
	 * to tell from sea) */
	if (self->overworld == NULL || self->oil_seep == 0 || self->crude_oil == 0 || craft_dimension_at(x, z) != CRAFT_DIMENSION_OVERWORLD)
		return FALSE;
	seed = lrg_voxel_generator_get_seed(LRG_VOXEL_GENERATOR(self));
	for (cz = (gint)floor((gdouble)z / CRAFT_OIL_CELL); cz <= (gint)floor((gdouble)(z + size - 1) / CRAFT_OIL_CELL); cz++)
		for (cx = (gint)floor((gdouble)x / CRAFT_OIL_CELL); cx <= (gint)floor((gdouble)(x + size - 1) / CRAFT_OIL_CELL); cx++)
		{
			CraftOilReservoir r;

			if (!craft_oil_reservoir_in_cell(seed, cx, cz, self->min_y, &r) || !r.seep ||
			    r.center[0] < x || r.center[0] >= x + size || r.center[2] < z || r.center[2] >= z + size)
				continue;
			/* a pool takes its place, a town or a railway is built over it, and
			 * under the sea nobody finds it */
			if (craft_world_generator_pool(self, &r, NULL) ||
			    (self->overworld->city != NULL && craft_overworld_city_claims(self->overworld, r.center[0], r.center[2], 0)) ||
			    craft_world_generator_surface_height(self, r.center[0], r.center[2]) < craft_world_generator_get_sea_level(self))
				continue;
			*out_x = r.center[0];
			*out_z = r.center[2];
			return TRUE;
		}
	return FALSE;
}

/**
 * craft_world_generator_kind_has_pools:
 * @kind: (nullable): a generator kind
 *
 * Whether worlds of @kind have open oil pools and grass by climate: every
 * overworld since 0.46.
 *
 * Returns: %TRUE when they do
 */
gboolean
craft_world_generator_kind_has_pools(
	const gchar *kind
){
	static const gchar *const kinds[] = { "overworld2", "overworld3", "overworld4", "city", "city2", "city3", "city4", "mainline", "mainline2", "mainline3", NULL };

	return kind != NULL && g_strv_contains(kinds, kind);
}

/**
 * craft_world_generator_city_at:
 * @self: a generator
 * @x: block X
 * @z: block Z
 *
 * What people built at (@x, @z) in a city world (0.56): the cell's class
 * (metro, town, village, rural, wilderness) and "street", "highway",
 * "railway", "lot:ZONE:BUILDING" or "open", e.g. "town lot:suburb:house_small".
 *
 * Returns: (transfer full) (nullable): the description, %NULL in worlds
 *   of other kinds (and in the Deep and on the Moon)
 */
gchar *
craft_world_generator_city_at(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z
){
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), NULL);
	if (self->overworld == NULL || self->overworld->city == NULL || craft_dimension_at(x, z) != CRAFT_DIMENSION_OVERWORLD)
		return NULL;
	return craft_overworld_city_describe(self->overworld, x, z);
}

/**
 * craft_world_generator_city_under:
 * @self: a generator
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * What people dug at (@x, @y, @z) under a `city2` settlement (0.69):
 * "sewer", "subway", "station" or "basement:ZONE:BUILDING" after the
 * settlement's class, e.g. "metro station".  A basement is named for every
 * lot, dug or not: look for air.
 *
 * Returns: (transfer full) (nullable): the description, %NULL above ground,
 *   in solid ground and in worlds of other kinds
 */
gchar *
craft_world_generator_city_under(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 y,
	gint                 z
){
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), NULL);
	if (self->overworld == NULL || self->overworld->city == NULL || craft_dimension_at(x, z) != CRAFT_DIMENSION_OVERWORLD)
		return NULL;
	return craft_overworld_city_under(self->overworld, x, y, z);
}

/**
 * craft_world_generator_rail_row:
 * @self: a generator
 * @z: a block Z
 * @line_z: (out) (optional): the railway's middle line
 * @bed_y: (out) (optional): its ballast bed's height (track lies on it)
 *
 * In a city world (0.56) some rows of cells have an east-west railway
 * halfway between their centres; the server lays track along it.
 *
 * Returns: whether the row around @z has one
 */
gboolean
craft_world_generator_rail_row(
	CraftWorldGenerator *self,
	gint                 z,
	gint                *line_z,
	gint                *bed_y
){
	gint lz = 0;
	gint by = 0;

	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), FALSE);
	if (self->overworld == NULL || self->overworld->city == NULL ||
	    !craft_overworld_city_rail_row(self->overworld, z, &lz, &by))
		return FALSE;
	if (line_z != NULL)
		*line_z = lz;
	if (bed_y != NULL)
		*bed_y = by;
	return TRUE;
}

/**
 * craft_world_generator_city_cell:
 * @self: a generator
 *
 * Returns: a city world's cell size in blocks (0.56), 0 in other kinds
 */
gint
craft_world_generator_city_cell(
	CraftWorldGenerator *self
){
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), 0);
	if (self->overworld == NULL || self->overworld->city == NULL)
		return 0;
	return craft_overworld_city_cell_size(self->overworld);
}

/* the settlement of a planned city world at a block; FALSE when there is none */
static gboolean
planned_cell(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	CityCell            *cell
){
	gint C;

	if (self->overworld == NULL || self->overworld->city == NULL || craft_dimension_at(x, z) != CRAFT_DIMENSION_OVERWORLD)
		return FALSE;
	C = self->overworld->city->cell;
	city_cell_info(self->overworld, city_round_div(x, C), city_round_div(z, C), cell);
	return cell->plan != NULL;
}

/**
 * craft_world_generator_town_lots:
 * @self: a generator
 * @x: block X
 * @z: block Z
 *
 * The buildings and open blocks of the settlement in the city cell
 * around (@x, @z) (0.77).  Pure: the same every time, whatever has been
 * built or broken since.
 *
 * Returns: (transfer full) (element-type CraftTownLot): them, none where
 *   there is no planned settlement (only `city2` and `mainline` worlds)
 */
GArray *
craft_world_generator_town_lots(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z
){
	GArray *out = g_array_new(FALSE, FALSE, sizeof(CraftTownLot));
	CityCell cell;

	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), out);
	if (planned_cell(self, x, z, &cell))
		town_lots(self->overworld, &cell, out);
	return out;
}

/**
 * craft_world_generator_town_route:
 * @self: a generator
 * @x0: block X to start from
 * @z0: block Z to start from
 * @x1: block X to end at
 * @z1: block Z to end at
 *
 * The shortest way along a settlement's sidewalks from the street
 * nearest the one place to the street nearest the other (0.77), as
 * points a few blocks apart.
 *
 * Returns: (transfer full) (nullable) (element-type CraftTownPoint): the
 *   way, or %NULL when there is none
 */
GArray *
craft_world_generator_town_route(
	CraftWorldGenerator *self,
	gint                 x0,
	gint                 z0,
	gint                 x1,
	gint                 z1
){
	g_autoptr(GArray) out = g_array_new(FALSE, FALSE, sizeof(CraftTownPoint));
	CityCell cell;

	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), NULL);
	if (!planned_cell(self, x0, z0, &cell) || !town_route(self->overworld, &cell, x0, z0, x1, z1, out))
		return NULL;
	return (GArray *)g_steal_pointer(&out);
}

/**
 * craft_world_generator_settlement:
 * @self: a generator
 * @x: block X
 * @z: block Z
 * @centre_x: (out) (optional): the settlement's centre X
 * @centre_z: (out) (optional): its centre Z
 * @half: (out) (optional): how far its streets reach from the centre (0: none)
 * @ground: (out) (optional): its ground height (the top block)
 * @pitch: (out) (optional): how far apart its streets are
 *
 * The settlement of the city cell around (@x, @z) (0.57): where the
 * server puts a village's guards and a compound's garrison.
 *
 * Returns: (nullable): its class ("metro", "town", "village", "rural",
 *   "compound", "wilderness"), %NULL in worlds of other kinds
 */
const gchar *
craft_world_generator_settlement(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	gint                *centre_x,
	gint                *centre_z,
	gint                *half,
	gint                *ground,
	gint                *pitch
){
	const gchar *kind = NULL;
	gint cx = 0;
	gint cz = 0;
	gint h = 0;
	gint b = 0;
	gint p = 0;

	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), NULL);
	if (self->overworld == NULL || self->overworld->city == NULL || craft_dimension_at(x, z) != CRAFT_DIMENSION_OVERWORLD)
		return NULL;
	craft_overworld_city_settlement(self->overworld, x, z, &kind, &cx, &cz, &h, &b, &p);
	if (centre_x != NULL)
		*centre_x = cx;
	if (centre_z != NULL)
		*centre_z = cz;
	if (half != NULL)
		*half = h;
	if (ground != NULL)
		*ground = b;
	if (pitch != NULL)
		*pitch = p;
	return kind;
}

/**
 * craft_world_generator_is_land:
 * @self: a generator
 * @x: block X
 * @z: block Z
 *
 * Returns: whether a player spawning at the column stands on dry land
 */
gboolean
craft_world_generator_is_land(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z
){
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), FALSE);
	if (craft_dimension_at(x, z) != CRAFT_DIMENSION_OVERWORLD)
		return TRUE;
	if (self->overworld != NULL)
		return craft_overworld_is_land(self->overworld, x, z);
	if (self->terrain != NULL && g_strcmp0(self->kind, "classic") == 0)
		return craft_world_generator_surface_height(self, x, z) >= 64;
	return TRUE;
}

/**
 * craft_world_generator_get_sea_level:
 * @self: a generator
 *
 * The highest water block of the generator's seas, for anything that
 * needs to know where open water ends without generating chunks (the
 * web portal's map starts scanning columns above it).
 *
 * Returns: the sea level's Y; %G_MININT when the generator has no sea
 *   (flat, void)
 */
gint
craft_world_generator_get_sea_level(
	CraftWorldGenerator *self
){
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), G_MININT);
	if (self->overworld != NULL)
		return self->overworld->sea;
	if (self->terrain != NULL && g_strcmp0(self->kind, "classic") == 0)
		return 64;
	return G_MININT;
}

/**
 * craft_world_generator_locate:
 * @self: a generator
 * @what: `biome` or `structure`
 * @name: the biome or structure (`dungeon`, `mineshaft`, `desert_pyramid`,
 *   `ruined_cabin`, `oil_derrick`, `ruined_lab`, `watchtower`)
 * @x: block X to search from
 * @z: block Z to search from
 * @radius: how far to search, in blocks
 * @out_x: (out): the X found
 * @out_y: (out): the Y found (a structure's floor; a biome's surface)
 * @out_z: (out): the Z found
 *
 * Finds the nearest biome or structure, for `/locate` and tests.  Only
 * the overworld generator has them.
 *
 * Returns: whether one was found within @radius
 */
gboolean
craft_world_generator_locate(
	CraftWorldGenerator *self,
	const gchar         *what,
	const gchar         *name,
	gint                 x,
	gint                 z,
	gint                 radius,
	gint                *out_x,
	gint                *out_y,
	gint                *out_z
){
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), FALSE);
	g_return_val_if_fail(what != NULL && name != NULL, FALSE);
	g_return_val_if_fail(out_x != NULL && out_y != NULL && out_z != NULL, FALSE);

	if (self->overworld == NULL)
		return FALSE;
	if (strcmp(what, "structure") == 0)
		return craft_overworld_locate_structure(self->overworld, name, x, z, radius, out_x, out_y, out_z);
	if (strcmp(what, "biome") == 0 && craft_overworld_locate_biome(self->overworld, name, x, z, radius, out_x, out_z))
	{
		*out_y = craft_overworld_surface_height(self->overworld, *out_x, *out_z) + 1;
		return TRUE;
	}
	return FALSE;
}

/*
 * librecraft_factory:
 *
 * libregnum's generator factory for `generator: librecraft` in a
 * world.rvworld: the world's own CraftWorldGenerator, made from the kind,
 * seed and height limits in level.yaml beside it.
 */
static LrgVoxelGenerator *
librecraft_factory(
	LrgVoxelBlockRegistry  *registry,
	const gchar            *recipe,
	guint32                 seed,
	const gchar            *base_dir,
	gpointer                user_data,
	GError                **error
){
	g_autofree gchar *level_path = g_build_filename(base_dir, "level.yaml", NULL);
	g_autoptr(GError) local = NULL;
	g_autoptr(CraftLevelInfo) level = NULL;
	CraftWorldGenerator *gen;

	(void)recipe;
	(void)user_data;
	(void)seed;   /* level.yaml's seed is the world's; the .rvworld copy is a hint */
	level = craft_level_info_load(level_path, &local);
	if (level == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s", local->message);
		return NULL;
	}
	gen = craft_world_generator_new_for_world(registry, level->generator, level->seed, level->min_y, level->max_y, base_dir, error);
	return (gen != NULL) ? LRG_VOXEL_GENERATOR(gen) : NULL;
}

/**
 * craft_world_generator_register_factory:
 *
 * Registers the `librecraft` generator factory with libregnum (0.24), so
 * anything that loads a librecraft world.rvworld (lrgeditor with the
 * librecraft module) makes untouched chunks with the world's own
 * generator.  Safe to call more than once.
 */
void
craft_world_generator_register_factory(void)
{
	lrg_voxel_generator_register_factory("librecraft", librecraft_factory, NULL, NULL);
}

/**
 * craft_world_seed_from_string:
 * @text: (nullable): a seed as typed: a number, or any text
 *
 * A number is used as is (modulo 2^32); other text is hashed (FNV-1a), so
 * a word makes a memorable seed.  Empty text picks a random seed.
 *
 * Returns: the seed
 */
guint32
craft_world_seed_from_string(
	const gchar *text
){
	gchar *end;
	gint64 n;
	guint32 h;
	const guchar *p;

	if (text == NULL || *text == '\0')
		return g_random_int();
	end = NULL;
	n = g_ascii_strtoll(text, &end, 10);
	if (end != NULL && *end == '\0')
		return (guint32)n;
	h = 2166136261u;
	for (p = (const guchar *)text; *p != '\0'; p++)
	{
		h ^= *p;
		h *= 16777619u;
	}
	return h;
}

/* ── the endless line (0.75) ─────────────────────────────────────────── */

/**
 * craft_world_generator_has_mainline:
 * @self: a generator
 *
 * Returns: whether its world has an endless railway (the `mainline` kind)
 */
gboolean
craft_world_generator_has_mainline(
	CraftWorldGenerator *self
){
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), FALSE);
	return self->overworld != NULL && self->overworld->city != NULL && self->overworld->city->line != NULL;
}

/**
 * craft_world_generator_line_pieces:
 * @self: a generator
 * @x: block X
 * @z: block Z
 * @reach: how far around, in blocks
 *
 * The endless line's track near a place, sidings and spurs included: the
 * line's own pieces come before those that leave it.
 *
 * Returns: (transfer full) (element-type CraftLinePiece): the pieces with
 *   an end within @reach (none in worlds of other kinds)
 */
GArray *
craft_world_generator_line_pieces(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	gint                 reach
){
	g_autoptr(GArray) all = g_array_new(FALSE, FALSE, sizeof(CraftLinePiece));
	GArray *out = g_array_new(FALSE, FALSE, sizeof(CraftLinePiece));
	gint ci;
	gint cj;
	gint C;
	gint rows;
	guint i;
	guint pass;

	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), out);
	if (!craft_world_generator_has_mainline(self) || craft_dimension_at(x, z) != CRAFT_DIMENSION_OVERWORLD)
		return out;
	C = self->overworld->city->cell;
	rows = craft_overworld_line_rows(self->overworld->city);
	/* a cell's pieces reach into the next one east; a turn belongs to an end
	 * cell of the row north of it */
	for (cj = city_round_div(z - reach, C); cj <= city_round_div(z + reach, C); cj++)
		for (ci = city_round_div(x - reach, C) - 1; ci <= city_round_div(x + reach, C); ci++)
			craft_overworld_line_pieces(self->overworld, ci, cj, all);
	craft_overworld_line_turns(self->overworld, x, z, reach, rows, all);
	for (pass = 0; pass < 2; pass++)
		for (i = 0; i < all->len; i++)
		{
			const CraftLinePiece *p = &g_array_index(all, CraftLinePiece, i);

			if (p->side != (pass == 1))
				continue;
			if (MIN(fabs(p->geom.pa[0] - x), fabs(p->geom.pb[0] - x)) > reach || MIN(fabs(p->geom.pa[2] - z), fabs(p->geom.pb[2] - z)) > reach)
				continue;
			g_array_append_val(out, *p);
		}
	return out;
}

/**
 * craft_world_generator_line_stop:
 * @self: a generator
 * @x: block X
 * @z: block Z
 * @offset: which: 0 the one of this stretch, 1 the next one east, -1 the
 *   one before, …
 * @out: (out caller-allocates): the stop
 *
 * Returns: %FALSE when there is none there
 */
gboolean
craft_world_generator_line_stop(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	gint                 offset,
	CraftLineStop       *out
){
	gint C;
	gint rows;

	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self) && out != NULL, FALSE);
	memset(out, 0, sizeof *out);
	if (!craft_world_generator_has_mainline(self) || craft_dimension_at(x, z) != CRAFT_DIMENSION_OVERWORLD)
		return FALSE;
	C = self->overworld->city->cell;
	rows = craft_overworld_line_rows(self->overworld->city);
	return craft_overworld_line_stop(self->overworld, city_round_div(x, C) + offset, city_round_div(z, C * rows) * rows, out);
}

/**
 * craft_world_generator_line_lock:
 * @self: a generator
 * @x: block X
 * @z: block Z
 * @out: (out caller-allocates): what keeps the stock in at the stop nearest there
 *
 * Any thread.
 *
 * Returns: %FALSE when nothing does
 */
gboolean
craft_world_generator_line_lock(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	CraftLineLock       *out
){
	gint C;
	gint rows;

	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self) && out != NULL, FALSE);
	memset(out, 0, sizeof *out);
	if (!craft_world_generator_has_mainline(self) || craft_dimension_at(x, z) != CRAFT_DIMENSION_OVERWORLD)
		return FALSE;
	C = self->overworld->city->cell;
	rows = craft_overworld_line_rows(self->overworld->city);
	return craft_overworld_line_lock(self->overworld, city_round_div(x, C), city_round_div(z, C * rows) * rows, out);
}

/**
 * craft_world_generator_line_stock:
 * @self: a generator
 * @x: block X
 * @z: block Z
 * @offset: which stop, as for craft_world_generator_line_stop()
 * @n: which of its rolling stock, from 0
 * @out: (out caller-allocates): the engine or car hidden there
 *
 * Returns: %FALSE when the stop hides no more
 */
gboolean
craft_world_generator_line_stock(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	gint                 offset,
	guint                n,
	CraftLineStock      *out
){
	gint C;
	gint rows;

	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self) && out != NULL, FALSE);
	memset(out, 0, sizeof *out);
	if (!craft_world_generator_has_mainline(self) || craft_dimension_at(x, z) != CRAFT_DIMENSION_OVERWORLD)
		return FALSE;
	C = self->overworld->city->cell;
	rows = craft_overworld_line_rows(self->overworld->city);
	return craft_overworld_line_stock(self->overworld, city_round_div(x, C) + offset, city_round_div(z, C * rows) * rows, n, out);
}

/**
 * craft_world_generator_line_spacing:
 * @self: a generator
 *
 * Returns: blocks along Z between one row of the endless line and the next;
 *   0 when there is none
 */
gint
craft_world_generator_line_spacing(
	CraftWorldGenerator *self
){
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), 0);
	if (!craft_world_generator_has_mainline(self))
		return 0;
	return self->overworld->city->cell * craft_overworld_line_rows(self->overworld->city);
}

/**
 * craft_world_generator_line_distance:
 * @self: a generator
 * @x: block X
 * @z: block Z
 *
 * Returns: how far the endless line is, within its own row of cells;
 *   %G_MAXDOUBLE when there is none
 */
gdouble
craft_world_generator_line_distance(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z
){
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), G_MAXDOUBLE);
	if (!craft_world_generator_has_mainline(self) || craft_dimension_at(x, z) != CRAFT_DIMENSION_OVERWORLD)
		return G_MAXDOUBLE;
	return craft_overworld_line_distance(self->overworld, x, z);
}

/**
 * craft_world_generator_zone_at:
 * @self: a generator
 * @x: block X
 * @z: block Z
 * @loot: (out) (optional): how rich, 1 is ordinary
 * @danger: (out) (optional): how dangerous, 1 is ordinary
 *
 * Returns: the zone of the endless line there, from 0 near the start
 */
guint
craft_world_generator_zone_at(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	gdouble             *loot,
	gdouble             *danger
){
	guint zone = 0;
	gdouble l = 1.0;
	gdouble d = 1.0;

	(void)z;
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(self), 0);
	if (craft_world_generator_has_mainline(self) && craft_dimension_at(x, z) == CRAFT_DIMENSION_OVERWORLD)
		craft_overworld_line_zone_values(self->overworld, city_round_div(x, self->overworld->city->cell), &zone, &l, &d);
	if (loot != NULL)
		*loot = l;
	if (danger != NULL)
		*danger = d;
	return zone;
}
