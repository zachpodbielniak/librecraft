/* craft-wreck.c - cars left in the street: how one lies in its cells
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A wreck is one thing four cells long and two wide.  One block stands for
 * it, at its front left wheel as one faces it: that one is drawn as the
 * model (data/models.yaml).  The cells the rest of it fills hold parts that
 * are never drawn, only walked into, aimed at and searched.  All of them
 * face as the car does, and a part is found to belong to a car by where it
 * is in it, so that this works for a cell that has just been emptied too.
 *
 *     front (facing)        ground          above it
 *        side 0  side 1
 *   row 0   look   body        -      -
 *   row 1   body   body      cabin  cabin
 *   row 2   body   body      cabin  cabin
 *   row 3   tail   tail      trunk  boot     (or boot, trunk)
 *
 * Generators know nothing of this.  They place what wrecks were until
 * 0.119, a heap of painted cubes on tyres lying flat, because their terrain
 * is pinned (tests/test-golden.c); the server puts a wreck in its place
 * when the chunks it is in are loaded (src/server/craft-wrecks.c).
 */

#include "librecraft.h"

static const gchar *const look_names[CRAFT_WRECK_LOOKS] = {
	"car_wreck_red", "car_wreck_blue", "car_wreck_rust", "car_wreck_taxi", "pickup_wreck_white", "pickup_wreck_green"
};

/* the cell a block of facing N, E, S, W looks at; its right hand, seen from
 * above, is what the next one looks at */
static const gint front_of[4][2] = { { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 } };

/**
 * craft_wreck_blocks_init: (skip)
 * @self: (out caller-allocates): the blocks
 * @registry: the block registry
 *
 * Returns: whether the registry has all of them
 */
gboolean
craft_wreck_blocks_init(
	CraftWreckBlocks      *self,
	LrgVoxelBlockRegistry *registry
){
	gboolean all = TRUE;
	guint i;

	g_return_val_if_fail(self != NULL, FALSE);

	for (i = 0; i < CRAFT_WRECK_LOOKS; i++)
	{
		self->looks[i] = lrg_voxel_block_registry_lookup(registry, look_names[i]);
		all = all && self->looks[i] != LRG_VOXEL_AIR;
	}
	self->body = lrg_voxel_block_registry_lookup(registry, "wreck_body");
	self->tail = lrg_voxel_block_registry_lookup(registry, "wreck_tail");
	self->cabin = lrg_voxel_block_registry_lookup(registry, "wreck_cabin");
	self->boot = lrg_voxel_block_registry_lookup(registry, "wreck_boot");
	self->trunk = lrg_voxel_block_registry_lookup(registry, "wreck_trunk");
	return all && self->body != LRG_VOXEL_AIR && self->tail != LRG_VOXEL_AIR && self->cabin != LRG_VOXEL_AIR &&
	       self->boot != LRG_VOXEL_AIR && self->trunk != LRG_VOXEL_AIR;
}

/**
 * craft_wreck_is_look: (skip)
 * @self: the blocks
 * @id: a block id
 *
 * Returns: whether @id is a block that stands for a whole wreck
 */
gboolean
craft_wreck_is_look(
	const CraftWreckBlocks *self,
	guint16                 id
){
	guint i;

	for (i = 0; id != LRG_VOXEL_AIR && i < CRAFT_WRECK_LOOKS; i++)
		if (self->looks[i] == id)
			return TRUE;
	return FALSE;
}

/**
 * craft_wreck_is_part: (skip)
 * @self: the blocks
 * @id: a block id
 *
 * Returns: whether @id is one of a wreck's other cells
 */
gboolean
craft_wreck_is_part(
	const CraftWreckBlocks *self,
	guint16                 id
){
	return id != LRG_VOXEL_AIR &&
	       (id == self->body || id == self->tail || id == self->cabin || id == self->boot || id == self->trunk);
}

/* a cell's offset from the wreck's own block */
static void
offset_of(
	guint  facing,
	guint  row,
	guint  side,
	gint  *dx,
	gint  *dz
){
	const gint *front = front_of[facing & 3u];
	const gint *right = front_of[(facing + 1) & 3u];

	*dx = -front[0] * (gint)row + right[0] * (gint)side;
	*dz = -front[1] * (gint)row + right[1] * (gint)side;
}

/**
 * craft_wreck_lay: (skip)
 * @self: the blocks
 * @look: which wreck
 * @facing: where its front looks: 0 north, then clockwise
 * @trunk_side: 0 or 1: the side of the boot that holds something
 * @cells: (out caller-allocates) (array fixed-size=14): its cells, its own
 *   block first and the trunk last
 *
 * What a wreck puts where.
 */
void
craft_wreck_lay(
	const CraftWreckBlocks *self,
	guint16                 look,
	guint                   facing,
	guint                   trunk_side,
	CraftWreckCell         *cells
){
	guint16 way = (guint16)((facing & 3u) << CRAFT_BLOCK_STATE_FACING_SHIFT);
	guint n = 0;
	guint up;
	guint row;
	guint side;

	g_return_if_fail(cells != NULL);

	for (up = 0; up < 2; up++)
		for (row = up; row < CRAFT_WRECK_LENGTH; row++)
			for (side = 0; side < 2; side++)
			{
				/* (the trunk goes last) */
				gboolean trunk = up == 1 && row == CRAFT_WRECK_LENGTH - 1 && side == (trunk_side & 1u);
				CraftWreckCell *c = trunk ? &cells[CRAFT_WRECK_CELLS - 1] : &cells[n++];

				offset_of(facing, row, side, &c->dx, &c->dz);
				c->dy = (gint)up;
				c->state = way;
				if (up == 0)
					c->id = (row == CRAFT_WRECK_LENGTH - 1) ? self->tail : self->body;
				else
					c->id = (row == CRAFT_WRECK_LENGTH - 1) ? self->boot : self->cabin;
				if (trunk)
					c->id = self->trunk;
				else if (up == 0 && row == 0 && side == 0)
					c->id = look;
			}
}

/* whether the block of a wreck that faces @facing is at a place */
static gboolean
look_at(
	const CraftWreckBlocks *self,
	LrgVoxelWorld          *world,
	gint                    x,
	gint                    y,
	gint                    z,
	guint                   facing
){
	return craft_wreck_is_look(self, lrg_voxel_world_get_voxel(world, x, y, z)) &&
	       ((lrg_voxel_world_get_state(world, x, y, z) >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3u) == facing;
}

/**
 * craft_wreck_find: (skip)
 * @self: the blocks
 * @world: the world
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @id: the part of a wreck that is, or just was, in the cell
 * @at: (out) (array fixed-size=3): the cell of the wreck's own block
 *
 * From any cell of a wreck to the block that stands for it.
 *
 * Returns: whether it is there
 */
gboolean
craft_wreck_find(
	const CraftWreckBlocks *self,
	LrgVoxelWorld          *world,
	gint                    x,
	gint                    y,
	gint                    z,
	guint16                 id,
	gint                   *at
){
	gboolean back = id == self->tail || id == self->boot || id == self->trunk;
	gboolean up = id == self->cabin || id == self->boot || id == self->trunk;
	guint facing;
	guint row;
	guint side;

	at[0] = x;
	at[1] = y;
	at[2] = z;
	if (craft_wreck_is_look(self, id))
		return look_at(self, world, x, y, z, 0) || look_at(self, world, x, y, z, 1) || look_at(self, world, x, y, z, 2) ||
		       look_at(self, world, x, y, z, 3);
	if (!craft_wreck_is_part(self, id))
		return FALSE;
	at[1] = up ? y - 1 : y;
	for (facing = 0; facing < 4; facing++)
		for (row = back ? CRAFT_WRECK_LENGTH - 1 : up ? 1 : 0; row < (back ? CRAFT_WRECK_LENGTH : CRAFT_WRECK_LENGTH - 1); row++)
			for (side = 0; side < 2; side++)
			{
				gint dx;
				gint dz;

				offset_of(facing, row, side, &dx, &dz);
				at[0] = x - dx;
				at[2] = z - dz;
				if (look_at(self, world, at[0], at[1], at[2], facing))
					return TRUE;
			}
	return FALSE;
}

/**
 * craft_wreck_facing_gone: (skip)
 * @self: the blocks
 * @world: the world
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Which way the wreck lay whose own block was just taken from a cell: where
 * a body lies behind it that belongs to no other wreck.
 *
 * Returns: 0 to 3, or -1 when nothing of it is left
 */
gint
craft_wreck_facing_gone(
	const CraftWreckBlocks *self,
	LrgVoxelWorld          *world,
	gint                    x,
	gint                    y,
	gint                    z
){
	guint facing;

	for (facing = 0; facing < 4; facing++)
	{
		gint at[3];
		gint dx;
		gint dz;

		offset_of(facing, 1, 0, &dx, &dz);
		if (self->body != LRG_VOXEL_AIR && lrg_voxel_world_get_voxel(world, x + dx, y, z + dz) == self->body &&
		    ((lrg_voxel_world_get_state(world, x + dx, y, z + dz) >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3u) == facing &&
		    !craft_wreck_find(self, world, x + dx, y, z + dz, self->body, at))
			return (gint)facing;
	}
	return -1;
}
