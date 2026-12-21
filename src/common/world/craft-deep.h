/* craft-deep.h - the Deep's terrain: caverns between a bedrock floor and
 * a rock roof, lava seas, basalt columns, ash, ores and geothermal vents
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_DEEP_H
#define CRAFT_DEEP_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>

G_BEGIN_DECLS

typedef struct _CraftDeep CraftDeep;

CraftDeep *
craft_deep_new(
	LrgVoxelBlockRegistry  *registry,
	const gchar            *path,
	guint32                 seed,
	GError                **error
);

void
craft_deep_free(
	CraftDeep *self
);

void
craft_deep_set_seed(
	CraftDeep *self,
	guint32    seed
);

void
craft_deep_generate(
	CraftDeep     *self,
	gint           cx,
	gint           cy,
	gint           cz,
	LrgVoxelChunk *chunk
);

gint
craft_deep_floor_height(
	CraftDeep *self,
	gint       x,
	gint       z
);

gint
craft_deep_lava_level(
	CraftDeep *self
);

gboolean
craft_deep_camp_at(
	CraftDeep *self,
	gint       qx,
	gint       qz,
	gint      *out_x,
	gint      *out_y,
	gint      *out_z
);

gboolean
craft_deep_vent_at(
	CraftDeep *self,
	gint       x,
	gint       z,
	gint      *out_y
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftDeep, craft_deep_free)

G_END_DECLS

#endif /* CRAFT_DEEP_H */
