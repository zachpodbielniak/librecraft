/* craft-wreck.h - cars left in the street: how one lies in its cells
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_WRECK_H
#define CRAFT_WRECK_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>

G_BEGIN_DECLS

/**
 * CRAFT_WRECK_LOOKS:
 *
 * How many kinds of wreck there are.
 */
#define CRAFT_WRECK_LOOKS (6)

/**
 * CRAFT_WRECK_LENGTH:
 *
 * Cells from a wreck's nose to its tail.
 */
#define CRAFT_WRECK_LENGTH (4)

/**
 * CRAFT_WRECK_CELLS:
 *
 * Cells of a wreck that hold a block: eight on the ground, and over them
 * the cabin's four and the boot's two.
 */
#define CRAFT_WRECK_CELLS (14)

/**
 * CraftWreckBlocks: (skip)
 * @looks: the blocks that stand for a whole wreck, at its front left wheel;
 *   they have the model
 * @body: what else of it is on the ground
 * @tail: the two cells of that at the back
 * @cabin: the cabin's upper half
 * @boot: the half of the boot's lid that holds nothing
 * @trunk: the other half, which holds what was left in it
 *
 * The blocks of wrecks, by id (0: the registry has none).
 */
typedef struct
{
	guint16 looks[CRAFT_WRECK_LOOKS];
	guint16 body;
	guint16 tail;
	guint16 cabin;
	guint16 boot;
	guint16 trunk;
} CraftWreckBlocks;

/**
 * CraftWreckCell: (skip)
 * @dx: cells east of the wreck's own block
 * @dy: cells over it
 * @dz: cells south of it
 * @id: what belongs there
 * @state: and its state
 *
 * One cell of a wreck.
 */
typedef struct
{
	gint    dx;
	gint    dy;
	gint    dz;
	guint16 id;
	guint16 state;
} CraftWreckCell;

gboolean
craft_wreck_blocks_init(
	CraftWreckBlocks      *self,
	LrgVoxelBlockRegistry *registry
);

gboolean
craft_wreck_is_look(
	const CraftWreckBlocks *self,
	guint16                 id
);

gboolean
craft_wreck_is_part(
	const CraftWreckBlocks *self,
	guint16                 id
);

void
craft_wreck_lay(
	const CraftWreckBlocks *self,
	guint16                 look,
	guint                   facing,
	guint                   trunk_side,
	CraftWreckCell         *cells
);

gboolean
craft_wreck_find(
	const CraftWreckBlocks *self,
	LrgVoxelWorld          *world,
	gint                    x,
	gint                    y,
	gint                    z,
	guint16                 id,
	gint                   *at
);

gint
craft_wreck_facing_gone(
	const CraftWreckBlocks *self,
	LrgVoxelWorld          *world,
	gint                    x,
	gint                    y,
	gint                    z
);

G_END_DECLS

#endif /* CRAFT_WRECK_H */
