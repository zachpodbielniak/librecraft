/* craft-moon.c - the Moon's terrain (0.52): grey regolith over lunar rock,
 * dark maria, craters with rims and ice in their deep floors, helium-3 in
 * the top of the regolith
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The Moon is a band of the one world west of the overworld
 * (craft-dimension.h); its chunks are generated here, from its own (0, 0).
 * Pure, like every terrain: every choice is a hash of a position and the
 * seed, and a crater reaching into a chunk is drawn by every chunk it
 * touches (they all find it from its cell).
 *
 *   height   64, rolling hills (two octaves of value noise), lower in the
 *            maria (great dark plains of lunar basalt)
 *   craters  in cells of 48 blocks, three in five holding one: a bowl up
 *            to 18 blocks across and a third as deep, with a raised rim;
 *            the floor of a deep one (3.5 blocks or more) is ice
 *   ground   4 blocks of regolith (basalt in the maria) over lunar rock,
 *            bedrock below y 3; a few regolith blocks in a hundred, near
 *            the top, are helium-3 regolith
 */

#include "librecraft.h"

#include <math.h>
#include <string.h>

#define BASE_Y        (64)
#define CRATER_CELL   (48)
#define BEDROCK_TOP   (3)

struct _CraftMoon
{
	guint32 seed;
	guint16 regolith;
	guint16 rock;
	guint16 basalt;
	guint16 ice;
	guint16 he3;
	guint16 bedrock;
};

/**
 * craft_moon_new: (skip)
 * @registry: the block registry
 * @seed: the world seed
 *
 * Returns: (transfer full): the Moon's generator
 */
CraftMoon *
craft_moon_new(
	LrgVoxelBlockRegistry *registry,
	guint32                seed
){
	CraftMoon *self = g_new0(CraftMoon, 1);

	self->seed = seed ^ 0x6d6f6f6eu;
	self->regolith = lrg_voxel_block_registry_lookup(registry, "regolith");
	self->rock = lrg_voxel_block_registry_lookup(registry, "lunar_rock");
	self->basalt = lrg_voxel_block_registry_lookup(registry, "lunar_basalt");
	self->ice = lrg_voxel_block_registry_lookup(registry, "lunar_ice");
	self->he3 = lrg_voxel_block_registry_lookup(registry, "helium3_regolith");
	self->bedrock = lrg_voxel_block_registry_lookup(registry, "bedrock");
	if (self->rock == LRG_VOXEL_AIR)
		self->rock = lrg_voxel_block_registry_lookup(registry, "stone");
	if (self->regolith == LRG_VOXEL_AIR)
		self->regolith = self->rock;
	if (self->basalt == LRG_VOXEL_AIR)
		self->basalt = self->rock;
	return self;
}

/**
 * craft_moon_free: (skip)
 * @self: (nullable): the Moon's generator
 */
void
craft_moon_free(
	CraftMoon *self
){
	g_free(self);
}

/**
 * craft_moon_set_seed: (skip)
 * @self: the Moon's generator
 * @seed: the world seed
 */
void
craft_moon_set_seed(
	CraftMoon *self,
	guint32    seed
){
	self->seed = seed ^ 0x6d6f6f6eu;
}

static gdouble
unit2(
	CraftMoon *self,
	gint       x,
	gint       z,
	guint32    salt
){
	return (gdouble)(lrg_voxel_hash3(x, 0, z, self->seed ^ salt) & 0xffffff) / (gdouble)0x1000000;
}

/* smooth value noise of the lattice @cell blocks wide, 0..1 */
static gdouble
noise(
	CraftMoon *self,
	gint       x,
	gint       z,
	gint       cell,
	guint32    salt
){
	gint gx = (gint)floor((gdouble)x / cell);
	gint gz = (gint)floor((gdouble)z / cell);
	gdouble fx = ((gdouble)x - gx * (gdouble)cell) / cell;
	gdouble fz = ((gdouble)z - gz * (gdouble)cell) / cell;
	gdouble a = unit2(self, gx, gz, salt);
	gdouble b = unit2(self, gx + 1, gz, salt);
	gdouble c = unit2(self, gx, gz + 1, salt);
	gdouble d = unit2(self, gx + 1, gz + 1, salt);
	gdouble sx = fx * fx * (3.0 - 2.0 * fx);
	gdouble sz = fz * fz * (3.0 - 2.0 * fz);

	return (a + (b - a) * sx) + ((c + (d - c) * sx) - (a + (b - a) * sx)) * sz;
}

/* whether (x, z) is in a mare */
static gboolean
mare(
	CraftMoon *self,
	gint       x,
	gint       z
){
	return noise(self, x, z, 320, 0x4d41u) > 0.62;
}

/* the height before craters */
static gdouble
plain_height(
	CraftMoon *self,
	gint       x,
	gint       z
){
	gdouble h = BASE_Y + (noise(self, x, z, 96, 0x1111u) - 0.5) * 16.0 + (noise(self, x, z, 24, 0x2222u) - 0.5) * 5.0;

	if (mare(self, x, z))
		h -= 4.0 * MIN(1.0, (noise(self, x, z, 320, 0x4d41u) - 0.62) * 10.0);
	return h;
}

/* the crater of the cell (cx, cz), if it has one: its centre and radius */
static gboolean
crater_of(
	CraftMoon *self,
	gint       cx,
	gint       cz,
	gdouble   *centre,
	gdouble   *radius
){
	if (unit2(self, cx, cz, 0xc4a7u) > 0.6)
		return FALSE;
	*radius = 4.0 + unit2(self, cx, cz, 0xc4a8u) * 14.0;
	/* the bowl and its rim stay inside the cell: no crater crosses two */
	centre[0] = cx * (gdouble)CRATER_CELL + *radius * 1.3 + unit2(self, cx, cz, 0xc4a9u) * (CRATER_CELL - *radius * 2.6);
	centre[1] = cz * (gdouble)CRATER_CELL + *radius * 1.3 + unit2(self, cx, cz, 0xc4aau) * (CRATER_CELL - *radius * 2.6);
	return TRUE;
}

/* how much the craters lower (negative) or raise the ground at (x, z), and the bowl's depth there */
static gdouble
crater_offset(
	CraftMoon *self,
	gint       x,
	gint       z,
	gdouble   *bowl
){
	gint cx = (gint)floor((gdouble)x / CRATER_CELL);
	gint cz = (gint)floor((gdouble)z / CRATER_CELL);
	gdouble c[2];
	gdouble r;
	gdouble d;

	*bowl = 0.0;
	if (!crater_of(self, cx, cz, c, &r))
		return 0.0;
	d = sqrt((x + 0.5 - c[0]) * (x + 0.5 - c[0]) + (z + 0.5 - c[1]) * (z + 0.5 - c[1]));
	if (d < r)
	{
		*bowl = r * 0.35 * (1.0 - (d / r) * (d / r));
		return -*bowl + 1.5 * (d / r) * (d / r);
	}
	if (d < r * 1.3)
		return 1.5 * (1.0 - (d - r) / (r * 0.3));
	return 0.0;
}

/**
 * craft_moon_surface_height: (skip)
 * @self: the Moon's generator
 * @x: X from the Moon's origin
 * @z: Z
 *
 * Returns: the Y of the top solid block
 */
gint
craft_moon_surface_height(
	CraftMoon *self,
	gint       x,
	gint       z
){
	gdouble bowl;

	return (gint)floor(plain_height(self, x, z) + crater_offset(self, x, z, &bowl));
}

/**
 * craft_moon_generate: (skip)
 * @self: the Moon's generator
 * @cx: chunk X (world chunks: the Moon's origin is subtracted here)
 * @cy: chunk Y
 * @cz: chunk Z
 * @chunk: an empty chunk to fill
 */
void
craft_moon_generate(
	CraftMoon     *self,
	gint           cx,
	gint           cy,
	gint           cz,
	LrgVoxelChunk *chunk
){
	gint x0 = cx * CRAFT_CHUNK_SIZE - CRAFT_MOON_ORIGIN_X;
	gint y0 = cy * CRAFT_CHUNK_SIZE;
	gint z0 = cz * CRAFT_CHUNK_SIZE;
	gint lx;
	gint lz;

	for (lz = 0; lz < CRAFT_CHUNK_SIZE; lz++)
		for (lx = 0; lx < CRAFT_CHUNK_SIZE; lx++)
		{
			gint x = x0 + lx;
			gint z = z0 + lz;
			gdouble bowl;
			gint top = (gint)floor(plain_height(self, x, z) + crater_offset(self, x, z, &bowl));
			gboolean dark = mare(self, x, z);
			gint ly;

			for (ly = 0; ly < CRAFT_CHUNK_SIZE; ly++)
			{
				gint y = y0 + ly;
				guint16 id;

				if (y > top || y < 0)
					continue;
				if (y < BEDROCK_TOP)
					id = self->bedrock;
				else if (y == top && bowl >= 3.5 && self->ice != LRG_VOXEL_AIR &&
				         unit2(self, x * 7 + 1, z * 13 + 3, 0x1ceu) < 0.7)
					id = self->ice;          /* ice in a deep crater's shadow */
				else if (y > top - 4)
				{
					id = dark ? self->basalt : self->regolith;
					if (!dark && y > top - 3 && self->he3 != LRG_VOXEL_AIR &&
					    (lrg_voxel_hash3(x, y, z, self->seed ^ 0x4e33u) & 0xffff) < 0x0400)
						id = self->he3;      /* one in sixty-four */
				}
				else
					id = self->rock;
				if (id != LRG_VOXEL_AIR)
					lrg_voxel_chunk_set(chunk, (guint)lx, (guint)ly, (guint)lz, id);
			}
		}
}
