/* lc-world-edit.h - bulk operations on a saved world
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_WORLD_EDIT_H
#define LC_WORLD_EDIT_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>
#include "../core/lc-types.h"
#include "lc-level-info.h"

G_BEGIN_DECLS

/**
 * LC_WORLD_EDIT_MAX_CHUNKS:
 *
 * The most chunks one operation may touch (a box of about 1.4 billion
 * blocks), so a typo cannot run for hours.
 */
#define LC_WORLD_EDIT_MAX_CHUNKS (65536)

#define LC_TYPE_WORLD_EDIT (lc_world_edit_get_type())
G_DECLARE_FINAL_TYPE(LcWorldEdit, lc_world_edit, LC, WORLD_EDIT, GObject)

LcWorldEdit *
lc_world_edit_open(
	const gchar  *world_dir,
	GError      **error
);

LrgVoxelBlockRegistry *
lc_world_edit_get_registry(
	LcWorldEdit *self
);

const LcLevelInfo *
lc_world_edit_get_level(
	LcWorldEdit *self
);

gint64
lc_world_edit_fill(
	LcWorldEdit       *self,
	const LcBlockPos  *min,
	const LcBlockPos  *max,
	guint16            id,
	GError           **error
);

gint64
lc_world_edit_replace(
	LcWorldEdit       *self,
	const LcBlockPos  *min,
	const LcBlockPos  *max,
	guint16            from,
	guint16            to,
	GError           **error
);

GHashTable *
lc_world_edit_count(
	LcWorldEdit       *self,
	const LcBlockPos  *min,
	const LcBlockPos  *max,
	GError           **error
);

gboolean
lc_world_edit_save(
	LcWorldEdit  *self,
	GError      **error
);

void
lc_world_edit_close(
	LcWorldEdit *self
);

G_END_DECLS

#endif /* LC_WORLD_EDIT_H */
