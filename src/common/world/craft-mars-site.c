/* craft-mars-site.c - what people left on Mars: lost bases and landers (0.80)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Pure, like the terrain it stands on: a site is a hash of its cell and the
 * seed, and every chunk it reaches into draws its own part of it.
 *
 *   base     one in each cell of 1400 blocks; the one of the cell the ships
 *            come down in is 260 to 460 blocks from there.  A hall and a
 *            laboratory of worn panels joined by a corridor, some panels
 *            broken or gone; lockers, dead terminals, six pages of a log;
 *            and in the laboratory the security core (craft-mars-base.c)
 *   lander   one in each cell of 700 blocks: a hull on its legs, broken
 *            open, a locker and a page inside
 *
 * A site stands on the flattest of eight places looked at.  The ground under
 * it is filled up and what stands in its way taken off.
 */

#include "librecraft.h"

#include <stdlib.h>

#define BASE_CELL     (1400)
#define LANDER_CELL   (700)
/* how far a site reaches from its middle, with the ground made level */
#define BASE_HALF_X   (13)
#define BASE_HALF_Z   (8)
#define LANDER_HALF   (3)
#define FILL_DEEP     (12)
#define CLEAR_HIGH    (12)
#define TRIES         (8)

struct _CraftMarsSites
{
	LrgVoxelBlockRegistry *registry;
	guint16 panel;
	guint16 broken;
	guint16 floor;
	guint16 terminal;
	guint16 log;
	guint16 locker;
	guint16 core;
	guint16 glass;
	guint16 leg;
	guint16 fill;
	guint16 dust;
	guint16 bed;
};

/**
 * craft_mars_sites_new: (skip)
 * @registry: the block registry
 *
 * Returns: (transfer full): what draws the sites
 */
CraftMarsSites *
craft_mars_sites_new(
	LrgVoxelBlockRegistry *registry
){
	CraftMarsSites *self = g_new0(CraftMarsSites, 1);

	self->registry = g_object_ref(registry);
	self->panel = lrg_voxel_block_registry_lookup(registry, "worn_panel");
	self->broken = lrg_voxel_block_registry_lookup(registry, "broken_panel");
	self->floor = lrg_voxel_block_registry_lookup(registry, "dusty_floor");
	self->terminal = lrg_voxel_block_registry_lookup(registry, "dead_terminal");
	self->log = lrg_voxel_block_registry_lookup(registry, "base_log");
	self->locker = lrg_voxel_block_registry_lookup(registry, "supply_locker");
	self->core = lrg_voxel_block_registry_lookup(registry, "security_core");
	self->glass = lrg_voxel_block_registry_lookup(registry, "glass");
	self->leg = lrg_voxel_block_registry_lookup(registry, "steel_block");
	self->fill = lrg_voxel_block_registry_lookup(registry, "mars_rock");
	self->dust = lrg_voxel_block_registry_lookup(registry, "mars_dust");
	self->bed = lrg_voxel_block_registry_lookup(registry, "camper_bed");
	return self;
}

/**
 * craft_mars_sites_free: (skip)
 * @self: (nullable): what draws the sites
 */
void
craft_mars_sites_free(
	CraftMarsSites *self
){
	if (self == NULL)
		return;
	g_object_unref(self->registry);
	g_free(self);
}

/**
 * craft_mars_site_at: (skip)
 * @mars: Mars's terrain
 * @seed: Mars's seed
 * @kind: a kind of site
 * @x: X from Mars's origin
 * @z: Z from Mars's origin
 * @out_site: (out caller-allocates): the site of that place's cell
 *
 * Returns: whether the cell has one (all have, but where a cell reaches out
 *   of the world)
 */
gboolean
craft_mars_site_at(
	CraftMars         *mars,
	guint32            seed,
	CraftMarsSiteKind  kind,
	gint               x,
	gint               z,
	CraftMarsSite     *out_site
){
	gint cell = (kind == CRAFT_MARS_SITE_BASE) ? BASE_CELL : LANDER_CELL;
	gint hx = (kind == CRAFT_MARS_SITE_BASE) ? BASE_HALF_X : LANDER_HALF;
	gint hz = (kind == CRAFT_MARS_SITE_BASE) ? BASE_HALF_Z : LANDER_HALF;
	gint cx = (x >= 0) ? x / cell : -((cell - 1 - x) / cell);
	gint cz = (z >= 0) ? z / cell : -((cell - 1 - z) / cell);
	guint32 salt = seed ^ ((kind == CRAFT_MARS_SITE_BASE) ? 0xba5eu : 0x1a4du);
	gint best = G_MAXINT;
	guint i;

	for (i = 0; i < TRIES && best > 1; i++)
	{
		guint32 h = lrg_voxel_hash3(cx, (gint)i, cz, salt);
		gint low = (cx == 0 && cz == 0) ? ((kind == CRAFT_MARS_SITE_BASE) ? 184 : 60) : 40;
		gint wide = (cx == 0 && cz == 0) ? ((kind == CRAFT_MARS_SITE_BASE) ? 140 : 50) : cell - 80;
		gint sx = cx * cell + low + (gint)(h % (guint)wide);
		gint sz = cz * cell + low + (gint)((h >> 12) % (guint)wide);
		gint heights[5];
		gint least = G_MAXINT;
		gint most = G_MININT;
		gint spread;
		guint k;

		for (k = 0; k < 5; k++)
		{
			CraftMarsLand land;

			heights[k] = craft_mars_surface_height(mars, sx + ((k == 0) ? 0 : (k & 1) ? hx : -hx),
			                                       sz + ((k == 0) ? 0 : (k <= 2) ? hz : -hz), &land);
			least = MIN(least, heights[k]);
			most = MAX(most, heights[k]);
			/* not on a wall of a canyon or a volcano, if it can be helped */
			if (land == CRAFT_MARS_CANYON || land == CRAFT_MARS_VOLCANO)
				most += 40;
		}
		spread = most - least;
		if (spread >= best)
			continue;
		best = spread;
		out_site->kind = kind;
		out_site->x = sx;
		out_site->z = sz;
		out_site->y = heights[0] + 1;
		out_site->seed = h;
	}
	return craft_dimension_at(out_site->x, out_site->z + CRAFT_MARS_ORIGIN_Z) == CRAFT_DIMENSION_MARS;
}

/**
 * craft_mars_site_core: (skip)
 * @site: a base
 * @out_pos: (out caller-allocates) (array fixed-size=3): its security core's
 *   block, from Mars's origin
 */
void
craft_mars_site_core(
	const CraftMarsSite *site,
	gint                *out_pos
){
	out_pos[0] = site->x + 7;
	out_pos[1] = site->y + 1;
	out_pos[2] = site->z;
}

/* a block whose front looks along (@dx, @dz), with its low state byte */
static guint16
faced(
	CraftMarsSites *self,
	guint16         id,
	gint            dx,
	gint            dz,
	guint8          low
){
	return lrg_voxel_block_registry_state_with_facing(self->registry, id, low,
	                                                  lrg_voxel_facing_toward((gdouble)dx, (gdouble)dz));
}

/* a wall's panel: most stand, some are torn, a few are gone */
static guint16
wall(
	CraftMarsSites      *self,
	const CraftMarsSite *site,
	gint                 x,
	gint                 y,
	gint                 z
){
	guint32 h = lrg_voxel_hash3(x, y, z, site->seed) % 100;

	return (h < 5) ? LRG_VOXEL_AIR : (h < 15) ? self->broken : self->panel;
}

/* the furniture of a base at a place inside; air: none */
static guint16
fitting(
	CraftMarsSites *self,
	gint            x,
	gint            y,
	gint            z,
	guint16        *state
){
	/* x, z, the way it looks (along z), and what it is: 'L' a locker, 'T' a
	 * terminal, 'B' a bunk, a digit a page of the log */
	static const struct { gint x; gint z; gint look; gchar what; } things[] = {
		{ -10, -4, 1, 'L' }, { -8, -4, 1, '1' }, { -6, -4, 1, 'L' }, { -4, -4, 1, 'T' },
		{ -10, 4, -1, 'B' }, { -9, 4, -1, 'B' }, { -5, 4, -1, '2' }, { -4, 4, -1, 'L' },
		{ 4, -4, 1, 'T' }, { 5, -4, 1, '3' }, { 6, -4, 1, 'T' }, { 8, -4, 1, 'L' }, { 10, -4, 1, '4' },
		{ 4, 4, -1, 'L' }, { 6, 4, -1, '5' }, { 8, 4, -1, 'T' }, { 9, 4, -1, '6' }, { 10, 4, -1, 'L' }
	};
	guint i;

	if (x == 7 && z == 0)
	{
		if (y == 0)
			return self->leg;
		if (y == 1)
		{
			*state = faced(self, self->core, -1, 0, 0);
			return self->core;
		}
	}
	if (y != 0)
		return LRG_VOXEL_AIR;
	for (i = 0; i < G_N_ELEMENTS(things); i++)
	{
		if (things[i].x != x || things[i].z != z)
			continue;
		switch (things[i].what)
		{
		case 'L':
			*state = faced(self, self->locker, 0, things[i].look, CRAFT_MARS_LOOT_BASE);
			return self->locker;
		case 'T':
			*state = faced(self, self->terminal, 0, things[i].look, 0);
			return self->terminal;
		case 'B':
			return self->bed;
		default:
			*state = faced(self, self->log, 0, things[i].look, (guint8)(things[i].what - '0'));
			return self->log;
		}
	}
	return LRG_VOXEL_AIR;
}

/* what a base has at a place from its middle, at or over its floor */
static guint16
base_block(
	CraftMarsSites      *self,
	const CraftMarsSite *site,
	gint                 x,
	gint                 y,
	gint                 z,
	guint16             *state
){
	gint ax = abs(x);
	gint az = abs(z);
	gboolean room = ax >= 3 && ax <= 11 && az <= 5;
	gboolean hall = ax <= 2 && az <= 2;

	if (!room && !hall)
		return LRG_VOXEL_AIR;
	if (y == -1)
		return self->floor;
	if (hall)
	{
		if (y == 3)
			return (az <= 2) ? wall(self, site, x, y, z) : LRG_VOXEL_AIR;
		return (az == 2 && y < 3) ? wall(self, site, x, y, z) : LRG_VOXEL_AIR;
	}
	if (y == 4)
		return wall(self, site, x, y, z);
	if (y > 4)
		return LRG_VOXEL_AIR;
	if (ax == 3 || ax == 11 || az == 5)
	{
		/* the way into the corridor, and out of the hall to the south */
		if (ax == 3 && az <= 1 && y < 3)
			return LRG_VOXEL_AIR;
		if (z == 5 && (x == -7 || x == -8) && y < 3)
			return LRG_VOXEL_AIR;
		if (y == 1 && az == 5 && (ax == 5 || ax == 9))
			return self->glass;
		return wall(self, site, x, y, z);
	}
	return fitting(self, x, y, z, state);
}

/* the same for a lander's wreck */
static guint16
lander_block(
	CraftMarsSites      *self,
	const CraftMarsSite *site,
	gint                 x,
	gint                 y,
	gint                 z,
	guint16             *state
){
	gint ax = abs(x);
	gint az = abs(z);

	if (y < 0 || y > 5 || ax > 2 || az > 2)
		return LRG_VOXEL_AIR;
	if (y == 0)
		return (ax == 2 && az == 2) ? self->leg : LRG_VOXEL_AIR;
	if (y == 1)
		return (ax == 2 && az == 2) ? self->leg : self->floor;
	if (y == 5)
		return (ax <= 1 && az <= 1) ? wall(self, site, x, y, z) : LRG_VOXEL_AIR;
	if (ax == 2 || az == 2)
	{
		if (ax == 2 && az == 2)
			return LRG_VOXEL_AIR;
		/* its hatch */
		if (z == 2 && x == 0 && y < 4)
			return LRG_VOXEL_AIR;
		return wall(self, site, x, y, z);
	}
	if (y == 2 && z == -1 && x == -1)
	{
		*state = faced(self, self->locker, 0, 1, CRAFT_MARS_LOOT_LANDER);
		return self->locker;
	}
	if (y == 2 && z == -1 && x == 1)
	{
		*state = faced(self, self->log, 0, 1, CRAFT_MARS_LANDER_LOG);
		return self->log;
	}
	return LRG_VOXEL_AIR;
}

/**
 * craft_mars_sites_generate: (skip)
 * @self: what draws the sites
 * @mars: Mars's terrain
 * @seed: Mars's seed
 * @x0: the chunk's first X, from Mars's origin
 * @y0: its first Y
 * @z0: its first Z, from Mars's origin
 * @chunk: the chunk, its ground made
 */
void
craft_mars_sites_generate(
	CraftMarsSites *self,
	CraftMars      *mars,
	guint32         seed,
	gint            x0,
	gint            y0,
	gint            z0,
	LrgVoxelChunk  *chunk
){
	guint k;

	/* a registry without them (a test's) */
	if (self->panel == LRG_VOXEL_AIR || self->locker == LRG_VOXEL_AIR || self->core == LRG_VOXEL_AIR)
		return;
	for (k = CRAFT_MARS_SITE_BASE; k <= CRAFT_MARS_SITE_LANDER; k++)
	{
		gint hx = (k == CRAFT_MARS_SITE_BASE) ? BASE_HALF_X : LANDER_HALF;
		gint hz = (k == CRAFT_MARS_SITE_BASE) ? BASE_HALF_Z : LANDER_HALF;
		CraftMarsSite site;
		gint lx;
		gint ly;
		gint lz;

		/* a site keeps 40 blocks from its cell's edge: only this cell's can
		 * reach here */
		if (!craft_mars_site_at(mars, seed, (CraftMarsSiteKind)k, x0 + 8, z0 + 8, &site) ||
		    site.x + hx < x0 || site.x - hx >= x0 + CRAFT_CHUNK_SIZE ||
		    site.z + hz < z0 || site.z - hz >= z0 + CRAFT_CHUNK_SIZE ||
		    site.y + CLEAR_HIGH < y0 || site.y - FILL_DEEP >= y0 + CRAFT_CHUNK_SIZE)
			continue;
		for (lz = 0; lz < CRAFT_CHUNK_SIZE; lz++)
			for (ly = 0; ly < CRAFT_CHUNK_SIZE; ly++)
				for (lx = 0; lx < CRAFT_CHUNK_SIZE; lx++)
				{
					gint x = x0 + lx - site.x;
					gint y = y0 + ly - site.y;
					gint z = z0 + lz - site.z;
					guint16 state = 0;
					guint16 id;

					if (abs(x) > hx || abs(z) > hz || y > CLEAR_HIGH || y < -FILL_DEEP)
						continue;
					id = (k == CRAFT_MARS_SITE_BASE) ? base_block(self, &site, x, y, z, &state)
					                                 : lander_block(self, &site, x, y, z, &state);
					/* under it the ground is made whole, over it cleared */
					if (id == LRG_VOXEL_AIR && y < 0)
					{
						if (lrg_voxel_chunk_get(chunk, (guint)lx, (guint)ly, (guint)lz) == LRG_VOXEL_AIR)
							lrg_voxel_chunk_set(chunk, (guint)lx, (guint)ly, (guint)lz,
							                    (y == -1) ? self->dust : self->fill);
						continue;
					}
					lrg_voxel_chunk_set(chunk, (guint)lx, (guint)ly, (guint)lz, id);
					lrg_voxel_chunk_set_state(chunk, (guint)lx, (guint)ly, (guint)lz, state);
				}
	}
}
