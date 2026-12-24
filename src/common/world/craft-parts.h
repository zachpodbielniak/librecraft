/* craft-parts.h - blocks that fill more than one cell
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_PARTS_H
#define CRAFT_PARTS_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>

G_BEGIN_DECLS

/**
 * CRAFT_DOOR_STATE_UPPER:
 *
 * State bit 0 of a door: this cell is its upper half (`variants:` in
 * blocks.yaml draws it with the window).
 */
#define CRAFT_DOOR_STATE_UPPER (0x0001)

/**
 * CraftParts: (skip)
 *
 * Which blocks are two cells high, and what their other half is.  Built
 * once from the registry and never changed after, so any thread may read it.
 */
typedef struct _CraftParts CraftParts;

CraftParts *
craft_parts_new(
	LrgVoxelBlockRegistry *registry
);

void
craft_parts_free(
	CraftParts *self
);

gboolean
craft_parts_is_tall(
	const CraftParts *self,
	guint16           id
);

guint16
craft_parts_upper(
	const CraftParts *self,
	guint16           id
);

guint16
craft_parts_lower(
	const CraftParts *self,
	guint16           id
);

gint
craft_parts_other_half(
	const CraftParts *self,
	LrgVoxelWorld    *world,
	gint              x,
	gint              y,
	gint              z,
	guint16           id
);

guint
craft_parts_complete_chunk(
	const CraftParts *self,
	LrgVoxelChunk    *chunk
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftParts, craft_parts_free)

gboolean
craft_parts_is_bed(
	const CraftParts *self,
	guint16           id
);

guint16
craft_parts_laid(
	const CraftParts *self,
	guint16           id
);

guint16
craft_parts_whole(
	const CraftParts *self,
	guint16           id
);

guint
craft_parts_height(
	const CraftParts *self,
	guint16           id
);

guint16
craft_parts_head_of(
	const CraftParts *self,
	guint16           id,
	guint16           state,
	gint             *dx,
	gint             *dz
);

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
);

G_END_DECLS

#endif /* CRAFT_PARTS_H */
