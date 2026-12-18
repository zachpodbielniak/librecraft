/* craft-world-physics.h - explosions, collapse and falling blocks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_WORLD_PHYSICS_H
#define CRAFT_WORLD_PHYSICS_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>
#include "../game/craft-material.h"

G_BEGIN_DECLS

/**
 * CraftBlockEdit:
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @old_id: what was there
 * @new_id: what is there now
 *
 * One block a world operation changed (for broadcasting and drops).
 */
typedef struct
{
	gint    x;
	gint    y;
	gint    z;
	guint16 old_id;
	guint16 new_id;
} CraftBlockEdit;

/**
 * CRAFT_MAX_EXPLOSION_POWER:
 *
 * The strongest blast; its reach stays well inside a tick region's margin.
 */
#define CRAFT_MAX_EXPLOSION_POWER (8.0)

void
craft_world_explode(
	LrgVoxelWorld      *world,
	CraftMaterialTable *materials,
	const gdouble      *center,
	gdouble             power,
	guint32             seed,
	GArray             *edits
);

void
craft_world_collapse(
	LrgVoxelWorld      *world,
	CraftMaterialTable *materials,
	const gint         *min,
	const gint         *max,
	GArray             *edits
);

void
craft_world_settle_falling(
	LrgVoxelWorld      *world,
	CraftMaterialTable *materials,
	gint                x,
	gint                y,
	gint                z,
	GArray             *edits
);

G_END_DECLS

#endif /* CRAFT_WORLD_PHYSICS_H */
