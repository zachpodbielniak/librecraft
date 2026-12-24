/* craft-world-edit.h - bulk operations on a saved world
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_WORLD_EDIT_H
#define CRAFT_WORLD_EDIT_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>
#include "../core/craft-types.h"
#include "craft-level-info.h"

G_BEGIN_DECLS

/**
 * CRAFT_WORLD_EDIT_MAX_CHUNKS:
 *
 * The most chunks one operation may touch (a box of about 1.4 billion
 * blocks), so a typo cannot run for hours.
 */
#define CRAFT_WORLD_EDIT_MAX_CHUNKS (65536)

#define CRAFT_TYPE_WORLD_EDIT (craft_world_edit_get_type())
G_DECLARE_FINAL_TYPE(CraftWorldEdit, craft_world_edit, CRAFT, WORLD_EDIT, GObject)

CraftWorldEdit *
craft_world_edit_open(
	const gchar  *world_dir,
	GError      **error
);

LrgVoxelBlockRegistry *
craft_world_edit_get_registry(
	CraftWorldEdit *self
);

const CraftLevelInfo *
craft_world_edit_get_level(
	CraftWorldEdit *self
);

gboolean
craft_world_edit_get_block(
	CraftWorldEdit       *self,
	const CraftBlockPos  *pos,
	guint16              *out_id,
	guint16              *out_state,
	GError              **error
);

gint
craft_world_edit_set_block(
	CraftWorldEdit       *self,
	const CraftBlockPos  *pos,
	guint16               id,
	guint16               state,
	GError              **error
);

gint64
craft_world_edit_fill(
	CraftWorldEdit       *self,
	const CraftBlockPos  *min,
	const CraftBlockPos  *max,
	guint16            id,
	GError           **error
);

gint64
craft_world_edit_replace(
	CraftWorldEdit       *self,
	const CraftBlockPos  *min,
	const CraftBlockPos  *max,
	guint16            from,
	guint16            to,
	GError           **error
);

GHashTable *
craft_world_edit_count(
	CraftWorldEdit       *self,
	const CraftBlockPos  *min,
	const CraftBlockPos  *max,
	GError           **error
);

gboolean
craft_world_edit_save(
	CraftWorldEdit  *self,
	GError      **error
);

void
craft_world_edit_close(
	CraftWorldEdit *self
);

G_END_DECLS

#endif /* CRAFT_WORLD_EDIT_H */
