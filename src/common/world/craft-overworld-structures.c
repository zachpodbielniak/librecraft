/* craft-overworld-structures.c - built structures in the overworld
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Each structure type has a builder (code) and a placement rule (a grid
 * cell size, a chance per cell, the biomes it may stand in, and whether
 * it sits on the ground or underground); data/worldgen/overworld.yaml may
 * retune the rule under `structures:`.  A cell holds at most one; its
 * origin and look come from hashes of the cell, so every chunk the
 * structure touches draws the same structure and keeps its own part.
 *
 * Loot chests are `loot_chest` blocks whose state names a loot table
 * (low byte, OwLoot) and a facing (bits 8-9).  The server turns one into
 * a chest filled from data/loot.yaml the first time a player opens or
 * breaks it, so the generator stays pure.
 */

#include "craft-overworld-private.h"

#include <math.h>
#include <string.h>

/* ========================================================================
 * small drawing helpers
 * ======================================================================== */

static void
box(
	OwChunk *c,
	gint     x0,
	gint     y0,
	gint     z0,
	gint     x1,
	gint     y1,
	gint     z1,
	guint16  id
){
	gint x;
	gint y;
	gint z;

	for (x = MAX(x0, c->x0); x <= MIN(x1, c->x0 + CRAFT_CHUNK_SIZE - 1); x++)
		for (y = MAX(y0, c->y0); y <= MIN(y1, c->y0 + CRAFT_CHUNK_SIZE - 1); y++)
			for (z = MAX(z0, c->z0); z <= MIN(z1, c->z0 + CRAFT_CHUNK_SIZE - 1); z++)
				ow_set(c, x, y, z, id);
}

/* a hollow box: walls, floor and roof of @id, inside air */
static void
room(
	OwChunk *c,
	gint     x0,
	gint     y0,
	gint     z0,
	gint     x1,
	gint     y1,
	gint     z1,
	guint16  id
){
	box(c, x0, y0, z0, x1, y1, z1, id);
	box(c, x0 + 1, y0 + 1, z0 + 1, x1 - 1, y1 - 1, z1 - 1, LRG_VOXEL_AIR);
}

/* a weathered block: mossy or cracked bricks by chance */
static guint16
weathered(
	CraftOverworld *ow,
	guint16         id,
	gint            x,
	gint            y,
	gint            z,
	guint32         roll
){
	gfloat u = ow_unit(ow_hash(x, y, z, roll));

	if (id == ow->b_cobblestone && u < 0.4f)
		return ow->b_mossy_cobblestone;
	if (id == ow->b_stone_bricks && u < 0.2f && ow->b_mossy_stone_bricks != LRG_VOXEL_AIR)
		return ow->b_mossy_stone_bricks;
	if (id == ow->b_stone_bricks && u < 0.35f && ow->b_cracked_stone_bricks != LRG_VOXEL_AIR)
		return ow->b_cracked_stone_bricks;
	return id;
}

/* a room of weathered @id: walls, floor and roof */
static void
old_room(
	OwChunk *c,
	gint     x0,
	gint     y0,
	gint     z0,
	gint     x1,
	gint     y1,
	gint     z1,
	guint16  id,
	guint32  roll
){
	gint x;
	gint y;
	gint z;

	for (x = MAX(x0, c->x0); x <= MIN(x1, c->x0 + CRAFT_CHUNK_SIZE - 1); x++)
		for (y = MAX(y0, c->y0); y <= MIN(y1, c->y0 + CRAFT_CHUNK_SIZE - 1); y++)
			for (z = MAX(z0, c->z0); z <= MIN(z1, c->z0 + CRAFT_CHUNK_SIZE - 1); z++)
			{
				gboolean shell = x == x0 || x == x1 || y == y0 || y == y1 || z == z0 || z == z1;

				ow_set(c, x, y, z, shell ? weathered(c->ow, id, x, y, z, roll) : (guint16)LRG_VOXEL_AIR);
			}
}

static void
loot_chest(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z,
	OwLoot   table,
	guint    facing
){
	if (c->ow->b_loot_chest == LRG_VOXEL_AIR)
		return;
	ow_set_state(c, x, y, z, c->ow->b_loot_chest,
	             (guint16)(((facing & 3u) << CRAFT_BLOCK_STATE_FACING_SHIFT) | ((guint)table & 0xffu)));
}

/* solid ground under a footprint, down to @depth below its floor */
static void
foundation(
	OwChunk *c,
	gint     x0,
	gint     z0,
	gint     x1,
	gint     z1,
	gint     floor_y,
	gint     depth,
	guint16  id
){
	gint x;
	gint z;
	gint y;

	for (x = x0; x <= x1; x++)
		for (z = z0; z <= z1; z++)
			for (y = floor_y - depth; y < floor_y; y++)
				if (ow_get(c, x, y, z) == LRG_VOXEL_AIR || ow_get(c, x, y, z) == c->ow->b_water)
					ow_set(c, x, y, z, id);
}

/* ========================================================================
 * builders
 * ======================================================================== */

/* a dungeon: a mossy cobblestone room with chests and cobwebs */
static void
build_dungeon(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z,
	guint32  roll
){
	CraftOverworld *ow = c->ow;
	gint rx = 3 + (gint)(roll % 2);
	gint rz = 3 + (gint)((roll >> 3) % 2);

	old_room(c, x - rx, y - 1, z - rz, x + rx, y + 4, z + rz, ow->b_cobblestone, roll);
	loot_chest(c, x - rx + 1, y, z, OW_LOOT_DUNGEON, 1);
	if ((roll >> 6) & 1)
		loot_chest(c, x + rx - 1, y, z, OW_LOOT_DUNGEON, 3);
	if (ow->b_cobweb != LRG_VOXEL_AIR)
	{
		ow_set(c, x - rx + 1, y + 3, z - rz + 1, ow->b_cobweb);
		ow_set(c, x + rx - 1, y + 3, z + rz - 1, ow->b_cobweb);
		ow_set(c, x + rx - 1, y + 2, z - rz + 1, ow->b_cobweb);
	}
	/* a doorway on two sides, so caves lead in */
	box(c, x, y, z - rz, x, y + 1, z - rz, LRG_VOXEL_AIR);
	box(c, x, y, z + rz, x, y + 1, z + rz, LRG_VOXEL_AIR);
	ow_set(c, x, y + 3, z, ow->b_torch);
}

/* a mineshaft: corridors with plank supports, branching from a hub */
static void
build_mineshaft(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z,
	guint32  roll
){
	CraftOverworld *ow = c->ow;
	guint branch;

	/* the hub */
	box(c, x - 3, y, z - 3, x + 3, y + 3, z + 3, LRG_VOXEL_AIR);
	box(c, x - 3, y - 1, z - 3, x + 3, y - 1, z + 3, ow->b_oak_planks);
	for (branch = 0; branch < 4; branch++)
	{
		guint32 bh = ow_hash(x, y, z, roll + branch * 977u);
		gint dx = (branch == 0) ? 1 : (branch == 1) ? -1 : 0;
		gint dz = (branch == 2) ? 1 : (branch == 3) ? -1 : 0;
		gint len = 16 + (gint)(bh % 26);
		gint t;
		gint cx = x + dx * 4;
		gint cz = z + dz * 4;
		gint cy = y;

		if ((bh >> 12) % 4 == 0)
			continue;
		for (t = 0; t < len; t++)
		{
			gint px = cx + dx * t;
			gint pz = cz + dz * t;
			gint sx = (dx == 0) ? 1 : 0;
			gint sz = (dz == 0) ? 1 : 0;
			guint32 th = ow_hash(px, cy, pz, roll);

			/* a 3 wide, 3 tall corridor */
			box(c, px - sx, cy, pz - sz, px + sx, cy + 2, pz + sz, LRG_VOXEL_AIR);
			/* floor planks where there is nothing to stand on */
			if (ow_get(c, px, cy - 1, pz) == LRG_VOXEL_AIR)
				ow_set(c, px, cy - 1, pz, ow->b_oak_planks);
			/* a support frame every 4 */
			if (t % 4 == 0)
			{
				box(c, px - sx, cy, pz - sz, px - sx, cy + 1, pz - sz, ow->b_oak_log);
				box(c, px + sx, cy, pz + sz, px + sx, cy + 1, pz + sz, ow->b_oak_log);
				box(c, px - sx, cy + 2, pz - sz, px + sx, cy + 2, pz + sz, ow->b_oak_planks);
				if ((th & 7) == 0)
					ow_set(c, px, cy + 1, pz + ((sx != 0) ? 0 : 0), ow->b_torch);
			}
			else if ((th % 23) == 0 && ow->b_cobweb != LRG_VOXEL_AIR)
				ow_set(c, px + sx, cy + 2, pz + sz, ow->b_cobweb);
			else if ((th % 97) == 1)
				loot_chest(c, px - sx, cy, pz - sz, OW_LOOT_MINESHAFT, branch);
			/* now and then the floor steps */
			if (t > 0 && t % 9 == 0 && ((th >> 5) & 1))
				cy += ((th >> 6) & 1) ? 1 : -1;
		}
	}
}

/* a desert pyramid: a stepped sandstone pyramid over a treasure chamber */
static void
build_pyramid(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z,
	guint32  roll
){
	CraftOverworld *ow = c->ow;
	guint16 sand = (ow->b_sandstone != LRG_VOXEL_AIR) ? ow->b_sandstone : ow->b_stone;
	gint half = 10;
	gint k;

	foundation(c, x - half, z - half, x + half, z + half, y, 6, sand);
	for (k = 0; k <= half; k++)
	{
		gint r = half - k;

		box(c, x - r, y + k, z - r, x + r, y + k, z + r, sand);
	}
	/* the hall inside */
	box(c, x - 4, y + 1, z - 4, x + 4, y + 4, z + 4, LRG_VOXEL_AIR);
	/* an entrance on the south side */
	box(c, x - 1, y + 1, z + 4, x + 1, y + 3, z + half, LRG_VOXEL_AIR);
	/* the treasure chamber below, its hole in the middle of the hall */
	room(c, x - 3, y - 7, z - 3, x + 3, y - 1, z + 3, sand);
	box(c, x, y - 6, z, x, y, z, LRG_VOXEL_AIR);
	loot_chest(c, x - 2, y - 6, z, OW_LOOT_PYRAMID, 1);
	loot_chest(c, x + 2, y - 6, z, OW_LOOT_PYRAMID, 3);
	loot_chest(c, x, y - 6, z - 2, OW_LOOT_PYRAMID, 0);
	/* and a trap under the chamber */
	if (ow->b_tnt != LRG_VOXEL_AIR && (roll & 1))
		box(c, x - 1, y - 9, z - 1, x + 1, y - 9, z + 1, ow->b_tnt);
}

/* a ruined cabin: logs, planks, a bed and a chest, part of it fallen */
static void
build_cabin(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z,
	guint32  roll
){
	CraftOverworld *ow = c->ow;
	guint16 log = ((roll >> 2) & 1) ? ow->b_spruce_log : ow->b_oak_log;
	guint16 planks = ((roll >> 2) & 1) ? ow->b_spruce_planks : ow->b_oak_planks;
	gint i;
	gint j;
	gint k;

	foundation(c, x - 3, z - 3, x + 3, z + 3, y, 4, ow->b_cobblestone);
	box(c, x - 3, y - 1, z - 3, x + 3, y - 1, z + 3, ow->b_cobblestone);
	room(c, x - 3, y, z - 3, x + 3, y + 4, z + 3, planks);
	for (k = 0; k <= 4; k++)
	{
		ow_set(c, x - 3, y + k, z - 3, log);
		ow_set(c, x + 3, y + k, z - 3, log);
		ow_set(c, x - 3, y + k, z + 3, log);
		ow_set(c, x + 3, y + k, z + 3, log);
	}
	box(c, x - 3, y - 1, z - 3, x + 3, y - 1, z + 3, ow->b_cobblestone);
	/* door, window, furniture */
	box(c, x, y, z + 3, x, y + 1, z + 3, LRG_VOXEL_AIR);
	ow_set(c, x - 3, y + 2, z, ow->b_glass);
	ow_set(c, x + 3, y + 2, z, ow->b_glass);
	ow_set(c, x - 2, y, z - 2, ow->b_crafting_table);
	if (ow->b_bed != LRG_VOXEL_AIR)
		ow_set(c, x + 2, y, z - 2, ow->b_bed);
	if (ow->b_bookshelf != LRG_VOXEL_AIR && (roll & 1))
		ow_set(c, x, y, z - 2, ow->b_bookshelf);
	loot_chest(c, x - 2, y, z + 2, OW_LOOT_CABIN, 2);
	ow_set(c, x + 2, y + 2, z + 2, ow->b_torch);
	/* ruin: holes in the roof and walls */
	for (i = -3; i <= 3; i++)
		for (j = -3; j <= 3; j++)
			for (k = 2; k <= 4; k++)
				if (ow_unit(ow_hash(x + i, y + k, z + j, roll)) < 0.12f * (gfloat)(k - 1))
					ow_set(c, x + i, y + k, z + j, LRG_VOXEL_AIR);
}

/* an abandoned oil derrick beside a seep: a steel tower over a pipe */
static void
build_derrick(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z,
	guint32  roll
){
	CraftOverworld *ow = c->ow;
	guint16 frame = (ow->b_steel_block != LRG_VOXEL_AIR) ? ow->b_steel_block : ow->b_cobblestone;
	gint height = 10 + (gint)(roll % 5);
	gint k;

	foundation(c, x - 2, z - 2, x + 2, z + 2, y, 4, ow->b_cobblestone);
	box(c, x - 2, y - 1, z - 2, x + 2, y - 1, z + 2, ow->b_concrete != LRG_VOXEL_AIR ? ow->b_concrete : ow->b_cobblestone);
	for (k = 0; k < height; k++)
	{
		gint r = (k < height / 2) ? 2 : 1;

		ow_set(c, x - r, y + k, z - r, frame);
		ow_set(c, x + r, y + k, z - r, frame);
		ow_set(c, x - r, y + k, z + r, frame);
		ow_set(c, x + r, y + k, z + r, frame);
		if (k % 4 == 3)
			box(c, x - r, y + k, z - r, x + r, y + k, z + r, frame);
	}
	box(c, x - 1, y + height, z - 1, x + 1, y + height, z + 1, frame);
	/* the old well: a pipe down into the ground */
	if (ow->b_pipe != LRG_VOXEL_AIR)
		box(c, x, y - 12, z, x, y + 2, z, ow->b_pipe);
	loot_chest(c, x + 1, y, z + 3, OW_LOOT_DERRICK, 2);
	ow_set(c, x - 1, y, z + 3, ow->b_cobblestone);
}

/* a ruined lab: concrete and glass, a lamp, a computer and a chest */
static void
build_lab(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z,
	guint32  roll
){
	CraftOverworld *ow = c->ow;
	guint16 wall = (ow->b_concrete != LRG_VOXEL_AIR) ? ow->b_concrete : ow->b_stone_bricks;
	gint i;
	gint j;

	foundation(c, x - 4, z - 3, x + 4, z + 3, y, 5, wall);
	room(c, x - 4, y - 1, z - 3, x + 4, y + 4, z + 3, wall);
	for (i = -3; i <= 3; i += 2)
		ow_set(c, x + i, y + 2, z - 3, ow->b_glass);
	box(c, x, y, z + 3, x, y + 1, z + 3, LRG_VOXEL_AIR);
	ow_set(c, x, y + 3, z, ow->b_lamp);
	if (ow->b_computer != LRG_VOXEL_AIR)
		ow_set_state(c, x - 3, y, z - 2, ow->b_computer, (guint16)(1u << CRAFT_BLOCK_STATE_FACING_SHIFT));
	loot_chest(c, x + 3, y, z - 2, OW_LOOT_LAB, 3);
	if (ow->b_bookshelf != LRG_VOXEL_AIR)
		box(c, x - 1, y, z - 2, x + 1, y, z - 2, ow->b_bookshelf);
	/* collapse: part of the roof is gone */
	for (i = -4; i <= 4; i++)
		for (j = -3; j <= 3; j++)
			if (ow_unit(ow_hash(x + i, y + 4, z + j, roll)) < 0.3f)
				ow_set(c, x + i, y + 4, z + j, LRG_VOXEL_AIR);
}

/* a watchtower: a stone brick tower with a winding stair and a chest on top */
static void
build_tower(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z,
	guint32  roll
){
	CraftOverworld *ow = c->ow;
	gint height = 14 + (gint)(roll % 6);
	static const gint stair[8][2] = { { -1, -1 }, { 0, -1 }, { 1, -1 }, { 1, 0 }, { 1, 1 }, { 0, 1 }, { -1, 1 }, { -1, 0 } };
	gint k;

	foundation(c, x - 2, z - 2, x + 2, z + 2, y, 6, ow->b_cobblestone);
	old_room(c, x - 2, y - 1, z - 2, x + 2, y + height, z + 2, ow->b_stone_bricks, roll);
	box(c, x, y, z + 2, x, y + 1, z + 2, LRG_VOXEL_AIR);
	/* a stair of single blocks winding up the inside */
	for (k = 0; k < height - 1; k++)
		ow_set(c, x + stair[k % 8][0], y + k, z + stair[k % 8][1], ow->b_stone_bricks);
	/* the roof platform, open in the middle, with battlements */
	box(c, x, y + height, z, x, y + height, z, LRG_VOXEL_AIR);
	box(c, x - 1, y + height - 1, z - 1, x + 1, y + height - 1, z + 1, LRG_VOXEL_AIR);
	for (k = -2; k <= 2; k += 2)
	{
		ow_set(c, x + k, y + height + 1, z - 2, ow->b_stone_bricks);
		ow_set(c, x + k, y + height + 1, z + 2, ow->b_stone_bricks);
		ow_set(c, x - 2, y + height + 1, z + k, ow->b_stone_bricks);
		ow_set(c, x + 2, y + height + 1, z + k, ow->b_stone_bricks);
	}
	loot_chest(c, x + 1, y + height + 1, z + 1, OW_LOOT_TOWER, 0);
	ow_set(c, x - 1, y + height + 1, z - 1, ow->b_torch);
}

/* ========================================================================
 * placement
 * ======================================================================== */

typedef struct
{
	const gchar      *name;
	OwStructureBuild  build;
	gint              cell;
	gfloat            chance;
	gint              radius;
	gboolean          surface;
	gint              min_y;
	gint              max_y;
	const gchar      *biomes;   /* space separated; NULL: any land */
} StructureDefault;

static const StructureDefault defaults[] = {
	{ "dungeon", build_dungeon, 80, 0.45f, 6, FALSE, -150, 40, NULL },
	{ "mineshaft", build_mineshaft, 288, 0.4f, 52, FALSE, -60, 30, NULL },
	{ "desert_pyramid", build_pyramid, 448, 0.55f, 11, TRUE, 0, 0, "desert" },
	{ "ruined_cabin", build_cabin, 288, 0.3f, 4, TRUE, 0, 0,
	  "plains forest birch_forest taiga snowy_tundra snowy_taiga savanna" },
	{ "oil_derrick", build_derrick, 0, 0.5f, 4, TRUE, 0, 0, NULL },
	{ "ruined_lab", build_lab, 640, 0.35f, 5, TRUE, 0, 0, NULL },
	{ "watchtower", build_tower, 512, 0.3f, 3, TRUE, 0, 0, "plains taiga savanna peaks snowy_tundra badlands" },
};

void
craft_overworld_structures_init(
	CraftOverworld *self
){
	guint i;

	self->n_structures = 0;
	for (i = 0; i < G_N_ELEMENTS(defaults) && i < OW_MAX_STRUCTURES; i++)
	{
		OwStructure *s = &self->structures[self->n_structures++];
		g_auto(GStrv) names = NULL;
		guint k;

		memset(s, 0, sizeof *s);
		s->name = g_strdup(defaults[i].name);
		s->build = defaults[i].build;
		s->cell = (defaults[i].cell > 0) ? defaults[i].cell : CRAFT_OIL_CELL;
		s->chance = defaults[i].chance;
		s->radius = defaults[i].radius;
		s->surface = defaults[i].surface;
		s->min_y = defaults[i].min_y;
		s->max_y = defaults[i].max_y;
		if (defaults[i].biomes == NULL)
			continue;
		names = g_strsplit(defaults[i].biomes, " ", -1);
		for (k = 0; names[k] != NULL && s->n_biomes < G_N_ELEMENTS(s->biomes); k++)
		{
			gint b = craft_overworld_biome_index(self, names[k]);

			if (b >= 0)
				s->biomes[s->n_biomes++] = (guint8)b;
		}
	}
}

gboolean
craft_overworld_structure_parse(
	CraftOverworld *self,
	const gchar    *name,
	OwStructure    *out
){
	guint i;

	for (i = 0; i < self->n_structures; i++)
		if (g_strcmp0(self->structures[i].name, name) == 0)
		{
			*out = self->structures[i];
			return TRUE;
		}
	return FALSE;
}

/*
 * craft_overworld_structure_at:
 *
 * The structure of type @index in grid cell (@cell_x, @cell_z), if the
 * cell has one: its origin (the floor of its entrance) and its roll.
 */
gboolean
craft_overworld_structure_at(
	CraftOverworld *self,
	guint           index,
	gint            cell_x,
	gint            cell_z,
	gint           *out_x,
	gint           *out_y,
	gint           *out_z,
	guint32        *out_roll
){
	const OwStructure *s = &self->structures[index];
	guint32 h = ow_hash(cell_x, (gint)index * 7919, cell_z, self->seed ^ 0x57c0u);
	gint margin = MIN(s->radius + 2, s->cell / 3);
	gint x;
	gint z;
	gint y;
	gint height;
	guint8 biome;

	if (ow_unit(h) >= s->chance)
		return FALSE;

	if (g_strcmp0(s->name, "oil_derrick") == 0)
	{
		CraftOilReservoir r;

		/* the derrick stands by a reservoir's seep, a hint for prospectors */
		if (!craft_oil_reservoir_in_cell(self->seed, cell_x, cell_z, self->min_y, &r) || !r.seep)
			return FALSE;
		x = r.center[0] + 4;
		z = r.center[2];
	}
	else
	{
		x = cell_x * s->cell + margin + (gint)(ow_hash(cell_x, 1, cell_z, h) % (guint)MAX(1, s->cell - 2 * margin));
		z = cell_z * s->cell + margin + (gint)(ow_hash(cell_x, 2, cell_z, h) % (guint)MAX(1, s->cell - 2 * margin));
	}

	if (s->surface)
	{
		height = craft_overworld_surface_height(self, x, z);
		if (!craft_overworld_is_land(self, x, z) && g_strcmp0(s->name, "oil_derrick") != 0)
			return FALSE;
		if (height < self->sea)
			return FALSE;
		y = height + 1;
	}
	else
		y = s->min_y + (gint)(ow_hash(cell_x, 3, cell_z, h) % (guint)MAX(1, s->max_y - s->min_y));

	if (s->n_biomes > 0)
	{
		guint k;

		biome = (guint8)craft_overworld_biome_index(self, craft_overworld_biome_at(self, x, z));
		for (k = 0; k < s->n_biomes; k++)
			if (s->biomes[k] == biome)
				break;
		if (k == s->n_biomes)
			return FALSE;
	}
	*out_x = x;
	*out_y = y;
	*out_z = z;
	if (out_roll != NULL)
		*out_roll = ow_hash(x, y, z, h);
	return TRUE;
}

void
craft_overworld_place_structures(
	OwChunk *c
){
	CraftOverworld *self = c->ow;
	guint i;

	for (i = 0; i < self->n_structures; i++)
	{
		const OwStructure *s = &self->structures[i];
		gint reach = s->radius + 2;
		gint gx0 = ow_floor_div(c->x0 - reach, s->cell);
		gint gx1 = ow_floor_div(c->x0 + CRAFT_CHUNK_SIZE + reach, s->cell);
		gint gz0 = ow_floor_div(c->z0 - reach, s->cell);
		gint gz1 = ow_floor_div(c->z0 + CRAFT_CHUNK_SIZE + reach, s->cell);
		gint gx;
		gint gz;

		for (gx = gx0; gx <= gx1; gx++)
			for (gz = gz0; gz <= gz1; gz++)
			{
				gint x;
				gint y;
				gint z;
				guint32 roll;

				/* cheap rejections before the (costlier) origin */
				if (ow_unit(ow_hash(gx, (gint)i * 7919, gz, self->seed ^ 0x57c0u)) >= s->chance)
					continue;
				if (!s->surface && (c->y0 > s->max_y + reach || c->y0 + CRAFT_CHUNK_SIZE < s->min_y - reach))
					continue;
				if (!craft_overworld_structure_at(self, i, gx, gz, &x, &y, &z, &roll))
					continue;
				if (x + reach < c->x0 || x - reach >= c->x0 + CRAFT_CHUNK_SIZE || z + reach < c->z0 ||
				    z - reach >= c->z0 + CRAFT_CHUNK_SIZE || y + 24 + s->radius < c->y0 ||
				    y - 16 >= c->y0 + CRAFT_CHUNK_SIZE)
					continue;
				s->build(c, x, y, z, roll);
			}
	}
}

gboolean
craft_overworld_locate_structure(
	CraftOverworld *self,
	const gchar    *name,
	gint            x,
	gint            z,
	gint            radius,
	gint           *out_x,
	gint           *out_y,
	gint           *out_z
){
	guint i;
	/* Fix: CWE-190 — squared distances overflowed gint for a large recipe `cell` */
	gint64 best = G_MAXINT64;
	gint cells;
	gint gx;
	gint gz;

	for (i = 0; i < self->n_structures; i++)
		if (g_strcmp0(self->structures[i].name, name) == 0)
			break;
	if (i == self->n_structures)
		return FALSE;
	cells = radius / self->structures[i].cell + 1;
	for (gx = ow_floor_div(x, self->structures[i].cell) - cells; gx <= ow_floor_div(x, self->structures[i].cell) + cells; gx++)
		for (gz = ow_floor_div(z, self->structures[i].cell) - cells; gz <= ow_floor_div(z, self->structures[i].cell) + cells; gz++)
		{
			gint sx;
			gint sy;
			gint sz;
			gint64 d;

			if (!craft_overworld_structure_at(self, i, gx, gz, &sx, &sy, &sz, NULL))
				continue;
			d = (gint64)(sx - x) * (sx - x) + (gint64)(sz - z) * (sz - z);
			if (d < best && d <= (gint64)radius * radius)
			{
				best = d;
				*out_x = sx;
				*out_y = sy;
				*out_z = sz;
			}
		}
	return best != G_MAXINT64;
}
