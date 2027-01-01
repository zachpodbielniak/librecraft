/* craft-blocks.h - the game's block registry
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_BLOCKS_H
#define CRAFT_BLOCKS_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>

G_BEGIN_DECLS

/**
 * CRAFT_BLOCK_STATE_FACING_SHIFT:
 *
 * Where a facing block (`facing: horizontal` in blocks.yaml) keeps its
 * facing: state bits 8-9 (libregnum's `facing-shift`). Every facing
 * block must use it; craft_blocks_load() refuses one that does not.
 */
#define CRAFT_BLOCK_STATE_FACING_SHIFT (8)

/**
 * CRAFT_BLOCK_STATE_OWN_MASK:
 *
 * The state bits a block entity owns (a furnace's "lit" flag): the low
 * byte. The block entity sync rewrites only these, so a burning furnace
 * keeps facing the way it was placed.
 */
#define CRAFT_BLOCK_STATE_OWN_MASK (0x00ff)

/**
 * CRAFT_MACHINE_STATE_RUNNING:
 *
 * State bit 0 of a combustion generator, pumpjack or refinery: it is
 * working (burning, pumping, refining).  The furnace uses the same bit for
 * "lit".  Clients play the machine's sound and animate its model.
 */
#define CRAFT_MACHINE_STATE_RUNNING (0x0001)

/**
 * CRAFT_FARMLAND_WET:
 *
 * Farmland's state (0.42): bits 0-2 its fertility, stored so that state 0
 * (all farmland before 0.42) reads as 4; bits 3-5 its salt (0-7); bit 6
 * set while it is watered.  Use craft_farmland_fertility() and friends.
 */
#define CRAFT_FARMLAND_WET          (0x0040)
/**
 * CRAFT_FARMLAND_SALT_DEAD:
 *
 * Salt at which nothing grows on farmland any more (lime or rest cures it).
 */
#define CRAFT_FARMLAND_SALT_DEAD    (5)
#define craft_farmland_fertility(state)  ((guint)((((state) & 7u) + 4u) & 7u))
#define craft_farmland_salt(state)       ((guint)(((state) >> 3) & 7u))
#define craft_farmland_state(fertility, salt, wet) \
	((guint16)((((guint)(fertility) + 4u) & 7u) | (((guint)(salt) & 7u) << 3) | ((wet) ? CRAFT_FARMLAND_WET : 0u)))

LrgVoxelBlockRegistry *
craft_blocks_load(
	const gchar  *data_dir,
	GError      **error
);

gchar **
craft_blocks_get_names(
	LrgVoxelBlockRegistry *registry
);

gboolean
craft_blocks_check_names(
	LrgVoxelBlockRegistry  *registry,
	const gchar * const    *names,
	GError                **error
);

void
craft_blocks_untint_textured(
	LrgVoxelBlockRegistry *registry
);

guint16
craft_blocks_placed_state(
	LrgVoxelBlockRegistry *registry,
	guint16                id,
	gdouble                yaw_degrees
);

/**
 * CRAFT_BLOCKS_AGAINST_NOTHING:
 *
 * For craft_blocks_laid_as(): it is not known what it is set against.
 */
#define CRAFT_BLOCKS_AGAINST_NOTHING (255u)

guint16
craft_blocks_laid_as(
	LrgVoxelBlockRegistry *registry,
	guint16                id,
	guint                  against,
	gdouble                yaw_degrees,
	gdouble                pitch_degrees,
	guint16               *state
);

gboolean
craft_blocks_hangs(
	LrgVoxelBlockRegistry *registry,
	guint16                id
);

guint16
craft_blocks_item_block(
	LrgVoxelBlockRegistry *registry,
	guint16                id
);

gboolean
craft_blocks_is_replaceable(
	LrgVoxelBlockRegistry *registry,
	guint16                id
);

G_END_DECLS

#endif /* CRAFT_BLOCKS_H */
