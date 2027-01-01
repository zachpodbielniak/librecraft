/* craft-parts.c - blocks that fill more than one cell
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A door, a fridge or a vending machine stands two cells high.  Each cell
 * still holds one ordinary block, so meshing, light, collision and saves
 * need nothing new; this table says which blocks belong together.
 *
 * Two kinds of pair:
 *   - a block NAME with a block NAME_top in the registry: the lower half is
 *     NAME (it has the block entity, the item and the drops), the upper
 *     NAME_top (only a shape).  Adding a NAME_top to data/blocks.yaml is
 *     all a new tall block needs.  With a NAME_mid too it stands three
 *     cells high (0.83);
 *   - doors, whose halves have been the same block since 0.56: towns, saved
 *     worlds and train cars are full of them, so they stay that way.
 *
 * World generators never place a NAME_top: their terrain is pinned
 * (tests/test-golden.c).  craft_parts_complete_chunk() stands the upper
 * halves on what they and older worlds hold when the server loads a chunk.
 */

#include "librecraft.h"

/* blocks whose two halves are the same block */
static const gchar *const twins[] = {
	"door", "door_open", "reinforced_door", "reinforced_door_open", "airlock_door", "airlock_door_open"
};

typedef struct
{
	guint16 upper;  /* the block of the upper half (itself for a twin), 0: not a lower half */
	guint16 lower;  /* the block of the lower half (itself for a twin), 0: not an upper half */
} Part;

/* how far down a column of doors is followed (a bound, not a rule) */
#define MAX_COLUMN (512)

struct _CraftParts
{
	guint   n;
	Part   *parts;     /* by block id */
	guint16 bed;       /* the item's block; as a cell: a narrow cot */
	guint16 bed_foot;
	guint16 bed_head;
	guint16 door;
	CraftWreckBlocks wreck;
};

/* the cell a block of facing N, E, S, W looks at */
static const gint front_of[4][2] = { { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 } };

/**
 * craft_parts_new: (skip)
 * @registry: the block registry
 *
 * Returns: (transfer full): the table of blocks two cells high
 */
CraftParts *
craft_parts_new(
	LrgVoxelBlockRegistry *registry
){
	CraftParts *self;
	guint i;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), NULL);

	self = g_new0(CraftParts, 1);
	self->n = lrg_voxel_block_registry_get_count(registry);
	self->parts = g_new0(Part, self->n);
	for (i = 1; i < self->n; i++)
	{
		const gchar *name = lrg_voxel_block_registry_get_name(registry, (guint16)i);
		g_autofree gchar *top_name = g_strconcat((name != NULL) ? name : "", "_top", NULL);
		g_autofree gchar *mid_name = g_strconcat((name != NULL) ? name : "", "_mid", NULL);
		guint16 top = lrg_voxel_block_registry_lookup(registry, top_name);
		guint16 mid = lrg_voxel_block_registry_lookup(registry, mid_name);

		if (top == LRG_VOXEL_AIR || top >= self->n)
			continue;
		if (mid != LRG_VOXEL_AIR && mid < self->n)
		{
			self->parts[i].upper = mid;
			self->parts[mid].lower = (guint16)i;
			self->parts[mid].upper = top;
			self->parts[top].lower = mid;
			continue;
		}
		self->parts[i].upper = top;
		self->parts[top].lower = (guint16)i;
	}
	for (i = 0; i < G_N_ELEMENTS(twins); i++)
	{
		guint16 id = lrg_voxel_block_registry_lookup(registry, twins[i]);

		if (id == LRG_VOXEL_AIR || id >= self->n)
			continue;
		self->parts[id].upper = id;
		self->parts[id].lower = id;
	}
	self->bed = lrg_voxel_block_registry_lookup(registry, "bed");
	self->bed_foot = lrg_voxel_block_registry_lookup(registry, "bed_foot");
	self->bed_head = lrg_voxel_block_registry_lookup(registry, "bed_head");
	self->door = lrg_voxel_block_registry_lookup(registry, "door");
	(void)craft_wreck_blocks_init(&self->wreck, registry);
	return self;
}

/**
 * craft_parts_free: (skip)
 * @self: (nullable): the table
 */
void
craft_parts_free(
	CraftParts *self
){
	if (self == NULL)
		return;
	g_free(self->parts);
	g_free(self);
}

/**
 * craft_parts_is_tall: (skip)
 * @self: the table
 * @id: a block id
 *
 * Returns: whether @id is half (either one) of a block two cells high
 */
gboolean
craft_parts_is_tall(
	const CraftParts *self,
	guint16           id
){
	return craft_parts_upper(self, id) != LRG_VOXEL_AIR || craft_parts_lower(self, id) != LRG_VOXEL_AIR;
}

/**
 * craft_parts_upper: (skip)
 * @self: the table
 * @id: a block id
 *
 * Returns: the block that stands on @id as its upper half, 0 when @id is no
 *   lower half
 */
guint16
craft_parts_upper(
	const CraftParts *self,
	guint16           id
){
	return (id < self->n) ? self->parts[id].upper : LRG_VOXEL_AIR;
}

/**
 * craft_parts_lower: (skip)
 * @self: the table
 * @id: a block id
 *
 * Returns: the block @id is the upper half of, 0 when it is none
 */
guint16
craft_parts_lower(
	const CraftParts *self,
	guint16           id
){
	return (id < self->n) ? self->parts[id].lower : LRG_VOXEL_AIR;
}

/**
 * craft_parts_other_half: (skip)
 * @self: the table
 * @world: the world
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @id: the block that is, or just was, in the cell
 *
 * Which way the other half of a tall block lies.  A door's halves are the
 * same block, so in a column of doors they are paired off from the bottom:
 * breaking one door never takes the one standing on it.
 *
 * Returns: 1 (above), -1 (below), or 0 when it has no other half there
 */
gint
craft_parts_other_half(
	const CraftParts *self,
	LrgVoxelWorld    *world,
	gint              x,
	gint              y,
	gint              z,
	guint16           id
){
	guint16 upper = craft_parts_upper(self, id);
	guint16 lower = craft_parts_lower(self, id);
	guint under = 0;

	if (upper == LRG_VOXEL_AIR && lower == LRG_VOXEL_AIR)
		return 0;
	if (upper == id)
	{
		while (under < MAX_COLUMN && lrg_voxel_world_get_voxel(world, x, y - 1 - (gint)under, z) == id)
			under++;
		if ((under & 1u) != 0)
			return -1;
		return (lrg_voxel_world_get_voxel(world, x, y + 1, z) == id) ? 1 : 0;
	}
	if (lower != LRG_VOXEL_AIR)
		return (lrg_voxel_world_get_voxel(world, x, y - 1, z) == lower) ? -1 : 0;
	return (lrg_voxel_world_get_voxel(world, x, y + 1, z) == upper) ? 1 : 0;
}

/**
 * craft_parts_is_bed: (skip)
 * @self: the table
 * @id: a block id
 *
 * Returns: whether @id is a bed: either half of one, or a cot
 */
gboolean
craft_parts_is_bed(
	const CraftParts *self,
	guint16           id
){
	return id != LRG_VOXEL_AIR && (id == self->bed || id == self->bed_foot || id == self->bed_head);
}

/**
 * craft_parts_laid: (skip)
 * @self: the table
 * @id: the block of the item someone places
 *
 * Returns: the block that goes into the cell: the foot end for a bed, @id
 *   for everything else
 */
guint16
craft_parts_laid(
	const CraftParts *self,
	guint16           id
){
	return (id != LRG_VOXEL_AIR && id == self->bed && self->bed_foot != LRG_VOXEL_AIR) ? self->bed_foot : id;
}

/**
 * craft_parts_whole: (skip)
 * @self: the table
 * @id: a block id
 *
 * Returns: the block whose item @id belongs to: "fridge" for a fridge's top,
 *   "bed" for either half of a bed, the trunk for what opens a wrecked
 *   car's boot and a wreck for the rest of one, @id itself for anything else
 */
guint16
craft_parts_whole(
	const CraftParts *self,
	guint16           id
){
	guint16 lower;

	if (craft_parts_is_bed(self, id))
		return self->bed;
	if (craft_wreck_is_part(&self->wreck, id))
		return (id == self->wreck.body || id == self->wreck.cabin) ? self->wreck.looks[0] : self->wreck.trunk;
	while ((lower = craft_parts_lower(self, id)) != LRG_VOXEL_AIR && lower != id)
		id = lower;
	return id;
}

/**
 * craft_parts_height: (skip)
 * @self: the table
 * @id: a block id
 *
 * Returns: how many cells high the block is that has @id as its lowest
 *   part: 1, 2 or 3
 */
guint
craft_parts_height(
	const CraftParts *self,
	guint16           id
){
	guint n = 1;
	guint16 upper;

	while ((upper = craft_parts_upper(self, id)) != LRG_VOXEL_AIR)
	{
		n++;
		if (upper == id)
			break;
		id = upper;
	}
	return n;
}

/**
 * craft_parts_head_of: (skip)
 * @self: the table
 * @id: the block of a foot end
 * @state: its state
 * @dx: (out): the head's offset along X
 * @dz: (out): the head's offset along Z
 *
 * A bed's foot looks at whoever laid it, its head lies behind.
 *
 * Returns: the head's block, 0 when @id is no foot end
 */
guint16
craft_parts_head_of(
	const CraftParts *self,
	guint16           id,
	guint16           state,
	gint             *dx,
	gint             *dz
){
	guint facing = (state >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3u;

	*dx = -front_of[facing][0];
	*dz = -front_of[facing][1];
	return (id != LRG_VOXEL_AIR && id == self->bed_foot) ? self->bed_head : LRG_VOXEL_AIR;
}

/**
 * craft_parts_bed_other: (skip)
 * @self: the table
 * @world: the world
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @id: the bed half that is, or just was, in the cell
 * @dx: (out): the other half's offset along X
 * @dz: (out): the other half's offset along Z
 *
 * Finds the half that belongs to @id by the way that half lies, so it
 * works after @id is gone and between beds side by side.
 *
 * Returns: whether the other half is there
 */
gboolean
craft_parts_bed_other(
	const CraftParts *self,
	LrgVoxelWorld    *world,
	gint              x,
	gint              y,
	gint              z,
	guint16           id,
	gint             *dx,
	gint             *dz
){
	guint16 want = LRG_VOXEL_AIR;
	guint facing;

	if (id != LRG_VOXEL_AIR)
		want = (id == self->bed_foot) ? self->bed_head : (id == self->bed_head) ? self->bed_foot : LRG_VOXEL_AIR;
	if (want == LRG_VOXEL_AIR)
		return FALSE;
	for (facing = 0; facing < 4; facing++)
	{
		gint sign = (id == self->bed_foot) ? -1 : 1;
		gint ox = sign * front_of[facing][0];
		gint oz = sign * front_of[facing][1];

		if (lrg_voxel_world_get_voxel(world, x + ox, y, z + oz) == want &&
		    ((lrg_voxel_world_get_state(world, x + ox, y, z + oz) >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3u) == facing)
		{
			*dx = ox;
			*dz = oz;
			return TRUE;
		}
	}
	return FALSE;
}

/*
 * lengthen_bed:
 *
 * Makes the cot at (@x, @y, @z) a bed two cells long, its head where the
 * cot was: head to a wall when it can, its foot on solid ground with air
 * over it, and never in front of a door.  A cot with no such place, or
 * none inside this chunk, stays a cot.
 */
static gboolean
lengthen_bed(
	const CraftParts *self,
	LrgVoxelChunk    *chunk,
	guint             x,
	guint             y,
	guint             z
){
	const gint n = LRG_VOXEL_CHUNK_SIZE;
	gint best = -1;
	gint best_score = 0;
	gint facing;

	for (facing = 0; facing < 4; facing++)
	{
		gint fx = (gint)x + front_of[facing][0];
		gint fz = (gint)z + front_of[facing][1];
		gint bx = (gint)x - front_of[facing][0];
		gint bz = (gint)z - front_of[facing][1];
		gint score = 1;
		gint k;

		if (fx < 0 || fx >= n || fz < 0 || fz >= n || y == 0 || (gint)y + 1 >= n ||
		    lrg_voxel_chunk_get(chunk, (guint)fx, y, (guint)fz) != LRG_VOXEL_AIR ||
		    lrg_voxel_chunk_get(chunk, (guint)fx, y + 1, (guint)fz) != LRG_VOXEL_AIR ||
		    lrg_voxel_chunk_get(chunk, (guint)fx, y - 1, (guint)fz) == LRG_VOXEL_AIR)
			continue;
		if (bx >= 0 && bx < n && bz >= 0 && bz < n &&
		    lrg_voxel_chunk_get(chunk, (guint)bx, y, (guint)bz) != LRG_VOXEL_AIR)
			score += 2;
		for (k = 0; k < 4; k++)
		{
			gint nx = fx + front_of[k][0];
			gint nz = fz + front_of[k][1];

			if (nx >= 0 && nx < n && nz >= 0 && nz < n && self->door != LRG_VOXEL_AIR &&
			    lrg_voxel_chunk_get(chunk, (guint)nx, y, (guint)nz) == self->door)
				score = 0;
		}
		if (score > best_score)
		{
			best = facing;
			best_score = score;
		}
	}
	if (best < 0)
		return FALSE;
	lrg_voxel_chunk_set_full(chunk, x, y, z, self->bed_head, (guint16)((guint)best << CRAFT_BLOCK_STATE_FACING_SHIFT));
	lrg_voxel_chunk_set_full(chunk, (guint)((gint)x + front_of[best][0]), y, (guint)((gint)z + front_of[best][1]),
	                         self->bed_foot, (guint16)((guint)best << CRAFT_BLOCK_STATE_FACING_SHIFT));
	return TRUE;
}

/**
 * craft_parts_complete_chunk: (skip)
 * @self: the table
 * @chunk: a chunk no other thread has yet
 *
 * Stands the missing upper half on every lone tall block with air over it,
 * facing the same way.  A block in the chunk's top layer is left for
 * the caller, who can see the chunk above; one under a ceiling stays as it
 * is.  Beds one cell long get their second half beside them.  Doing it
 * twice changes nothing.
 *
 * Returns: how many halves were added
 */
guint
craft_parts_complete_chunk(
	const CraftParts *self,
	LrgVoxelChunk    *chunk
){
	const guint top = LRG_VOXEL_CHUNK_SIZE - 1;
	guint added = 0;
	guint x;
	guint y;
	guint z;

	/* most chunks are all air or all rock */
	if (lrg_voxel_chunk_is_uniform(chunk, NULL))
		return 0;
	for (y = 0; y <= top; y++)
		for (z = 0; z < LRG_VOXEL_CHUNK_SIZE; z++)
			for (x = 0; x < LRG_VOXEL_CHUNK_SIZE; x++)
			{
				guint16 id = lrg_voxel_chunk_get(chunk, x, y, z);
				guint16 upper = craft_parts_upper(self, id);

				if (id != LRG_VOXEL_AIR && id == self->bed && self->bed_foot != LRG_VOXEL_AIR &&
				    self->bed_head != LRG_VOXEL_AIR && lengthen_bed(self, chunk, x, y, z))
				{
					added++;
					continue;
				}
				if (upper == LRG_VOXEL_AIR)
					continue;
				/* doors pair off from the bottom of their column; a column that
				 * reaches the chunk below is the caller's to settle */
				if (upper == id)
				{
					guint under = 0;

					while (under < y && lrg_voxel_chunk_get(chunk, x, y - 1 - under, z) == id)
						under++;
					if (under == y)
						continue;
					if ((under & 1u) != 0)
					{
						guint16 state = lrg_voxel_chunk_get_state(chunk, x, y, z);

						/* the upper half of an older door looks like one from now on */
						if ((state & CRAFT_DOOR_STATE_UPPER) == 0)
							lrg_voxel_chunk_set_state(chunk, x, y, z, (guint16)(state | CRAFT_DOOR_STATE_UPPER));
						continue;
					}
				}
				if (y == top || lrg_voxel_chunk_get(chunk, x, y + 1, z) != LRG_VOXEL_AIR)
					continue;
				/* two shelves already stacked are as tall as they should be */
				if (upper != id && y > 0 && lrg_voxel_chunk_get(chunk, x, y - 1, z) == id)
					continue;
				/* the low byte is the lower half's own (a loot table, a light) */
				lrg_voxel_chunk_set_full(chunk, x, y + 1, z, upper,
				                         (guint16)((lrg_voxel_chunk_get_state(chunk, x, y, z) & ~(guint)CRAFT_BLOCK_STATE_OWN_MASK) |
				                                   ((upper == id) ? CRAFT_DOOR_STATE_UPPER : 0u)));
				added++;
			}
	return added;
}
