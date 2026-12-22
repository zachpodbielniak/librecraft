/* craft-deep.c - the Deep's terrain: caverns between a bedrock floor and
 * a rock roof, lava seas, basalt columns, ash, ores and geothermal vents
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Pure, like the overworld: every choice is a hash or noise of the seed
 * and a position (data/worldgen/deep.yaml tunes it).  Coordinates are the
 * Deep's own (world X minus CRAFT_DEEP_ORIGIN_X).
 *
 *   shell      bedrock from the floor up floor-depth blocks; deep rock
 *              from the roof up to a two-block bedrock lid; air above.
 *   caverns    a 3D noise, stretched taller than wide, opens the rock;
 *              most open at `middle`, closing towards floor and roof.
 *              Open space under the lava level is a lava sea.
 *   columns    in one square of `column-cell` blocks in so many a basalt
 *              column stands from floor to roof.
 *   floors     open air over rock: ash where a 2D noise is high.
 *   ores       ember ore and sulfur ore scattered through the rock;
 *              uranium ore (0.49) below y 64.
 *   vents      one geothermal vent in so many squares of `vent-cell`, on
 *              the highest floor above the lava in its column: the only
 *              place a geothermal generator works.
 *   camps      (0.37) one trading camp in so many squares of `camp-cell`:
 *              a 7 x 7 pad of basalt bricks on the highest floor at its
 *              centre, cleared above, with a deep dealer's stall and
 *              torches.  Only in chunks generated since 0.37.
 */

#include "librecraft.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

struct _CraftDeep
{
	guint32 seed;
	/* tunables */
	gint    floor;
	gint    floor_depth;
	gint    lava_level;
	gint    roof;
	gint    lid;
	gfloat  scale;
	gfloat  stretch;
	gfloat  openness;
	gint    middle;
	gint    column_cell;
	gfloat  column_chance;
	gfloat  ash;
	gfloat  ember;
	gfloat  sulfur;
	gfloat  uranium;
	gint    vent_cell;
	gfloat  vent_chance;
	gint    camp_cell;
	gfloat  camp_chance;
	/* blocks */
	guint16 b_bedrock;
	guint16 b_rock;
	guint16 b_basalt;
	guint16 b_ash;
	guint16 b_lava;
	guint16 b_ember;
	guint16 b_sulfur;
	guint16 b_uranium;
	guint16 b_vent;
	guint16 b_bricks;
	guint16 b_stall;
	guint16 b_torch;
};

static gdouble
num(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback
){
	YamlNode *n = (m != NULL) ? yaml_mapping_get_member(m, key) : NULL;
	const gchar *t = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(n) : NULL;
	gchar *end = NULL;
	gdouble v;

	if (t == NULL)
		return fallback;
	v = g_ascii_strtod(t, &end);
	return (end != t && isfinite(v)) ? v : fallback;
}

/**
 * craft_deep_new:
 * @registry: the block registry
 * @path: (nullable): deep.yaml, or %NULL for the built-in numbers
 * @seed: the world seed
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the Deep's generator, or %NULL
 *   when @path does not parse
 */
CraftDeep *
craft_deep_new(
	LrgVoxelBlockRegistry  *registry,
	const gchar            *path,
	guint32                 seed,
	GError                **error
){
	g_autoptr(YamlParser) parser = NULL;
	YamlMapping *m = NULL;
	CraftDeep *self;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), NULL);
	if (path != NULL && g_file_test(path, G_FILE_TEST_EXISTS))
	{
		g_autoptr(GError) local = NULL;
		YamlNode *root;

		parser = yaml_parser_new();
		if (!yaml_parser_load_from_file(parser, path, &local))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
			return NULL;
		}
		root = yaml_parser_get_root(parser);
		m = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	}
	self = g_new0(CraftDeep, 1);
	self->seed = seed;
	self->floor = (gint)CLAMP(num(m, "floor", 0), -200, 200);
	self->floor_depth = (gint)CLAMP(num(m, "floor-depth", 3), 1, 16);
	self->roof = (gint)CLAMP(num(m, "roof", 112), self->floor + 24, 400);
	self->lid = (gint)CLAMP(num(m, "lid", 124), self->roof + 1, 420);
	self->lava_level = (gint)CLAMP(num(m, "lava-level", 24), self->floor, self->roof);
	self->middle = (gint)CLAMP(num(m, "middle", 64), self->floor, self->roof);
	self->scale = (gfloat)CLAMP(num(m, "cave-scale", 0.018), 0.001, 0.5);
	self->stretch = (gfloat)CLAMP(num(m, "cave-stretch", 1.6), 0.2, 5.0);
	self->openness = (gfloat)CLAMP(num(m, "openness", 0.05), -1.0, 1.0);
	self->column_cell = (gint)CLAMP(num(m, "column-cell", 14), 4, 256);
	self->column_chance = (gfloat)CLAMP(num(m, "column-chance", 0.22), 0.0, 1.0);
	self->ash = (gfloat)CLAMP(num(m, "ash-patches", 0.25), -1.0, 1.0);
	self->ember = (gfloat)CLAMP(num(m, "ember-ore", 0.006), 0.0, 0.2);
	self->sulfur = (gfloat)CLAMP(num(m, "sulfur-ore", 0.009), 0.0, 0.2);
	self->uranium = (gfloat)CLAMP(num(m, "uranium-ore", 0.0), 0.0, 0.2);
	self->vent_cell = (gint)CLAMP(num(m, "vent-cell", 20), 4, 256);
	self->vent_chance = (gfloat)CLAMP(num(m, "vent-chance", 0.55), 0.0, 1.0);
	self->b_bedrock = lrg_voxel_block_registry_lookup(registry, "bedrock");
	self->b_rock = lrg_voxel_block_registry_lookup(registry, "deep_rock");
	self->b_basalt = lrg_voxel_block_registry_lookup(registry, "basalt");
	self->b_ash = lrg_voxel_block_registry_lookup(registry, "ash");
	self->b_lava = lrg_voxel_block_registry_lookup(registry, "lava");
	self->b_ember = lrg_voxel_block_registry_lookup(registry, "ember_ore");
	self->b_sulfur = lrg_voxel_block_registry_lookup(registry, "sulfur_ore");
	self->b_uranium = lrg_voxel_block_registry_lookup(registry, "uranium_ore");
	self->b_vent = lrg_voxel_block_registry_lookup(registry, "geothermal_vent");
	self->camp_cell = (gint)CLAMP(num(m, "camp-cell", 160), 32, 4096);
	self->camp_chance = (gfloat)CLAMP(num(m, "camp-chance", 0.4), 0.0, 1.0);
	self->b_bricks = lrg_voxel_block_registry_lookup(registry, "basalt_bricks");
	self->b_stall = lrg_voxel_block_registry_lookup(registry, "trade_stall");
	self->b_torch = lrg_voxel_block_registry_lookup(registry, "torch");
	if (self->b_rock == LRG_VOXEL_AIR)
		self->b_rock = lrg_voxel_block_registry_lookup(registry, "stone");
	return self;
}

/**
 * craft_deep_free:
 * @self: (nullable): a Deep generator
 */
void
craft_deep_free(
	CraftDeep *self
){
	g_free(self);
}

/**
 * craft_deep_set_seed:
 * @self: a Deep generator
 * @seed: the world seed
 */
void
craft_deep_set_seed(
	CraftDeep *self,
	guint32    seed
){
	g_return_if_fail(self != NULL);
	self->seed = seed;
}

/**
 * craft_deep_lava_level:
 * @self: a Deep generator
 *
 * Returns: below this world Y open space is lava
 */
gint
craft_deep_lava_level(
	CraftDeep *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->lava_level;
}

static gfloat
unit(
	CraftDeep *self,
	gint       x,
	gint       y,
	gint       z,
	guint32    salt
){
	return (gfloat)(lrg_voxel_hash3(x, y, z, self->seed ^ salt) & 0xffffff) / (gfloat)0x1000000;
}

/* the basalt column of the square around (x, z), if any: its centre */
static gboolean
column_near(
	CraftDeep *self,
	gint       x,
	gint       z
){
	gint c = self->column_cell;
	gint qx = (x >= 0) ? x / c : -((-x - 1) / c) - 1;
	gint qz = (z >= 0) ? z / c : -((-z - 1) / c) - 1;
	gint dx;
	gint dz;

	/* a column may lean over a square's edge: look at the neighbours too */
	for (dz = -1; dz <= 1; dz++)
		for (dx = -1; dx <= 1; dx++)
		{
			gint sx = qx + dx;
			gint sz = qz + dz;
			gdouble cx;
			gdouble cz;
			gdouble r;

			if (unit(self, sx, 0, sz, 0xc01u) >= self->column_chance)
				continue;
			cx = sx * c + 2 + unit(self, sx, 1, sz, 0xc02u) * (c - 4);
			cz = sz * c + 2 + unit(self, sx, 2, sz, 0xc03u) * (c - 4);
			r = 1.2 + unit(self, sx, 3, sz, 0xc04u) * 1.6;
			if ((x + 0.5 - cx) * (x + 0.5 - cx) + (z + 0.5 - cz) * (z + 0.5 - cz) <= r * r)
				return TRUE;
		}
	return FALSE;
}

/* the cavern noise says open */
static gboolean
open_at(
	CraftDeep *self,
	gint       x,
	gint       y,
	gint       z
){
	gfloat half = (gfloat)(self->roof - self->floor) * 0.5f;
	gfloat dy = ((gfloat)y - (gfloat)self->middle) / MAX(half, 1.0f);
	gfloat n = lrg_noise_fbm3((gfloat)x * self->scale, (gfloat)y * self->scale * self->stretch, (gfloat)z * self->scale, 3,
	                          2.0f, 0.5f, 0.0f, self->seed ^ 0xdee9u);

	return n + self->openness - dy * dy > 0.0f;
}

/* what the shell, columns and caverns make of a cell: 0 air, 1 rock, 2
 * bedrock, 3 basalt; @column: whether (x, z) is in a basalt column */
static gint
shape_in(
	CraftDeep *self,
	gint       x,
	gint       y,
	gint       z,
	gboolean   column
){
	if (y < self->floor || y > self->lid + 1)
		return 0;
	if (y < self->floor + self->floor_depth || y >= self->lid)
		return 2;
	if (y >= self->roof)
		return 1;
	if (column)
		return 3;
	return open_at(self, x, y, z) ? 0 : 1;
}

static gint
shape(
	CraftDeep *self,
	gint       x,
	gint       y,
	gint       z
){
	return shape_in(self, x, y, z, column_near(self, x, z));
}

/**
 * craft_deep_floor_height:
 * @self: a Deep generator
 * @x: the Deep's X (from its origin)
 * @z: Z
 *
 * Returns: the Y of the highest floor block above the lava level in the
 *   column (open air over it), or the lava level when there is none
 */
gint
craft_deep_floor_height(
	CraftDeep *self,
	gint       x,
	gint       z
){
	gint y;

	g_return_val_if_fail(self != NULL, 0);
	for (y = self->roof - 2; y > self->lava_level; y--)
		if (shape(self, x, y, z) != 0 && shape(self, x, y + 1, z) == 0 && shape(self, x, y + 2, z) == 0)
			return y;
	return self->lava_level;
}

/**
 * craft_deep_vent_at:
 * @self: a Deep generator
 * @x: the Deep's X
 * @z: Z
 * @out_y: (out) (optional): its Y
 *
 * Returns: whether a geothermal vent is at (x, z)
 */
gboolean
craft_deep_vent_at(
	CraftDeep *self,
	gint       x,
	gint       z,
	gint      *out_y
){
	gint c;
	gint qx;
	gint qz;
	gint vx;
	gint vz;
	gint y;

	g_return_val_if_fail(self != NULL, FALSE);
	c = self->vent_cell;
	qx = (x >= 0) ? x / c : -((-x - 1) / c) - 1;
	qz = (z >= 0) ? z / c : -((-z - 1) / c) - 1;
	if (unit(self, qx, 7, qz, 0x7e01u) >= self->vent_chance)
		return FALSE;
	vx = qx * c + 1 + (gint)(unit(self, qx, 8, qz, 0x7e02u) * (gfloat)(c - 2));
	vz = qz * c + 1 + (gint)(unit(self, qx, 9, qz, 0x7e03u) * (gfloat)(c - 2));
	if (vx != x || vz != z)
		return FALSE;
	y = craft_deep_floor_height(self, x, z);
	if (y <= self->lava_level)
		return FALSE;
	if (out_y != NULL)
		*out_y = y;
	return TRUE;
}

/**
 * craft_deep_camp_at:
 * @self: a Deep generator
 * @qx: a camp cell's X (the Deep's X / camp-cell, rounded down)
 * @qz: its Z
 * @out_x: (out): the camp's centre X
 * @out_y: (out): its floor's Y
 * @out_z: (out): its centre Z
 *
 * Returns: whether the cell has a trading camp
 */
gboolean
craft_deep_camp_at(
	CraftDeep *self,
	gint       qx,
	gint       qz,
	gint      *out_x,
	gint      *out_y,
	gint      *out_z
){
	gint c;
	gint x;
	gint z;
	gint y;

	g_return_val_if_fail(self != NULL, FALSE);
	if (self->b_stall == LRG_VOXEL_AIR || self->b_bricks == LRG_VOXEL_AIR)
		return FALSE;
	c = self->camp_cell;
	if (unit(self, qx, 11, qz, 0x7c01u) >= self->camp_chance)
		return FALSE;
	/* the centre 4 blocks or more from the cell's edges: the pad stays in it */
	x = qx * c + 4 + (gint)(unit(self, qx, 12, qz, 0x7c02u) * (gfloat)(c - 8));
	z = qz * c + 4 + (gint)(unit(self, qx, 13, qz, 0x7c03u) * (gfloat)(c - 8));
	y = craft_deep_floor_height(self, x, z);
	if (y <= self->lava_level + 1 || y + 6 >= self->roof)
		return FALSE;
	*out_x = x;
	*out_y = y;
	*out_z = z;
	return TRUE;
}

/* draw_camp: the part of a camp inside chunk (@x0, @y0, @z0) */
static void
draw_camp(
	CraftDeep     *self,
	LrgVoxelChunk *chunk,
	gint           x0,
	gint           y0,
	gint           z0,
	gint           cx,
	gint           cy,
	gint           cz
){
	gint x;
	gint y;
	gint z;

	for (x = cx - 3; x <= cx + 3; x++)
		for (z = cz - 3; z <= cz + 3; z++)
			for (y = cy; y <= cy + 5; y++)
			{
				guint16 id = (y == cy) ? self->b_bricks : (guint16)LRG_VOXEL_AIR;
				guint16 state = 0;
				gboolean corner = (x == cx - 3 || x == cx + 3) && (z == cz - 3 || z == cz + 3);

				if (x < x0 || x >= x0 + CRAFT_CHUNK_SIZE || y < y0 || y >= y0 + CRAFT_CHUNK_SIZE ||
				    z < z0 || z >= z0 + CRAFT_CHUNK_SIZE)
					continue;
				/* basalt-brick posts at the corners, torches on them */
				if (corner && y <= cy + 2)
					id = self->b_bricks;
				else if (corner && y == cy + 3 && self->b_torch != LRG_VOXEL_AIR)
					id = self->b_torch;
				/* the deep dealer's stall (trader 2), facing south */
				else if (x == cx && z == cz - 1 && y == cy + 1)
				{
					id = self->b_stall;
					state = (guint16)((2u << CRAFT_BLOCK_STATE_FACING_SHIFT) | 2u);
				}
				lrg_voxel_chunk_set_full(chunk, (guint)(x - x0), (guint)(y - y0), (guint)(z - z0), id, state);
			}
}

/**
 * craft_deep_generate:
 * @self: a Deep generator
 * @cx: chunk X (world: the Deep's origin is CRAFT_DEEP_ORIGIN_X)
 * @cy: chunk Y
 * @cz: chunk Z
 * @chunk: an empty chunk to fill
 *
 * Fills one chunk of the Deep (see the top of the file).
 */
void
craft_deep_generate(
	CraftDeep     *self,
	gint           cx,
	gint           cy,
	gint           cz,
	LrgVoxelChunk *chunk
){
	gint x0 = cx * CRAFT_CHUNK_SIZE - CRAFT_DEEP_ORIGIN_X;
	gint y0 = cy * CRAFT_CHUNK_SIZE;
	gint z0 = cz * CRAFT_CHUNK_SIZE;
	gint lx;
	gint ly;
	gint lz;

	g_return_if_fail(self != NULL && chunk != NULL);
	if (y0 + CRAFT_CHUNK_SIZE <= self->floor || y0 > self->lid + 1)
		return;
	for (lz = 0; lz < CRAFT_CHUNK_SIZE; lz++)
		for (lx = 0; lx < CRAFT_CHUNK_SIZE; lx++)
		{
			gint x = x0 + lx;
			gint z = z0 + lz;
			gboolean ashy = lrg_noise_fbm2((gfloat)x * 0.05f, (gfloat)z * 0.05f, 2, 2.0f, 0.5f, 0.0f, self->seed ^ 0xa54u) > self->ash;
			gboolean column = column_near(self, x, z);
			gint below = shape_in(self, x, y0 - 1, z, column);

			for (ly = 0; ly < CRAFT_CHUNK_SIZE; ly++)
			{
				gint y = y0 + ly;
				gint s = shape_in(self, x, y, z, column);
				guint16 id = LRG_VOXEL_AIR;

				if (s == 2)
					id = self->b_bedrock;
				else if (s == 3)
					id = self->b_basalt;
				else if (s == 1)
				{
					gfloat r = unit(self, x, y, z, 0x0e5u);

					id = self->b_rock;
					if (y < 96 && r < self->ember && self->b_ember != LRG_VOXEL_AIR)
						id = self->b_ember;
					else if (r < self->ember + self->sulfur && self->b_sulfur != LRG_VOXEL_AIR)
						id = self->b_sulfur;
					/* (0.49) pitchblende, low down, by a hash of its own so the
					 * other ores stay where they were: only chunks not yet
					 * generated gain it, and nothing about the rock changes */
					if (id == self->b_rock && y < 64 && self->b_uranium != LRG_VOXEL_AIR &&
					    unit(self, x, y, z, 0x235u) < self->uranium)
						id = self->b_uranium;
				}
				else if (y < self->lava_level)
					id = self->b_lava;     /* state 0: full and still */
				/* a floor: open air over rock above the lava gets ash in patches */
				if (s == 0 && y >= self->lava_level && below == 1 && ashy && ly > 0 && self->b_ash != LRG_VOXEL_AIR)
					lrg_voxel_chunk_set(chunk, (guint)lx, (guint)(ly - 1), (guint)lz, self->b_ash);
				if (id != LRG_VOXEL_AIR)
					lrg_voxel_chunk_set(chunk, (guint)lx, (guint)ly, (guint)lz, id);
				below = s;
			}
			/* a vent in this column, in this chunk */
			{
				gint vy;

				if (self->b_vent != LRG_VOXEL_AIR && craft_deep_vent_at(self, x, z, &vy) && vy >= y0 &&
				    vy < y0 + CRAFT_CHUNK_SIZE)
					lrg_voxel_chunk_set(chunk, (guint)lx, (guint)(vy - y0), (guint)lz, self->b_vent);
			}
		}
	/* trading camps (0.37): every camp cell this chunk touches */
	{
		gint c = self->camp_cell;
		gint qx0 = (x0 >= 0) ? x0 / c : -((-x0 - 1) / c) - 1;
		gint qz0 = (z0 >= 0) ? z0 / c : -((-z0 - 1) / c) - 1;
		gint qx1 = (x0 + CRAFT_CHUNK_SIZE - 1 >= 0) ? (x0 + CRAFT_CHUNK_SIZE - 1) / c : -((-(x0 + CRAFT_CHUNK_SIZE - 1) - 1) / c) - 1;
		gint qz1 = (z0 + CRAFT_CHUNK_SIZE - 1 >= 0) ? (z0 + CRAFT_CHUNK_SIZE - 1) / c : -((-(z0 + CRAFT_CHUNK_SIZE - 1) - 1) / c) - 1;
		gint qx;
		gint qz;

		for (qx = qx0; qx <= qx1; qx++)
			for (qz = qz0; qz <= qz1; qz++)
			{
				gint cx;
				gint cy;
				gint cz;

				if (craft_deep_camp_at(self, qx, qz, &cx, &cy, &cz) &&
				    cx + 3 >= x0 && cx - 3 < x0 + CRAFT_CHUNK_SIZE && cz + 3 >= z0 && cz - 3 < z0 + CRAFT_CHUNK_SIZE &&
				    cy + 5 >= y0 && cy < y0 + CRAFT_CHUNK_SIZE)
					draw_camp(self, chunk, x0, y0, z0, cx, cy, cz);
			}
	}
}
