/* craft-mars.h - Mars's terrain (0.79)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_MARS_H
#define CRAFT_MARS_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include <libregnum.h>

G_BEGIN_DECLS

/**
 * CraftMarsLand:
 * @CRAFT_MARS_PLAIN: rust plains, dust over red rock
 * @CRAFT_MARS_DUNES: fields of dunes
 * @CRAFT_MARS_CANYON: down in a canyon, its walls banded
 * @CRAFT_MARS_RIVER: a river bed, dry since long ago
 * @CRAFT_MARS_VOLCANO: the slopes of a great volcano
 * @CRAFT_MARS_ICE: an ice cap
 *
 * What the land is like at a place on Mars.
 */
typedef enum
{
	CRAFT_MARS_PLAIN,
	CRAFT_MARS_DUNES,
	CRAFT_MARS_CANYON,
	CRAFT_MARS_RIVER,
	CRAFT_MARS_VOLCANO,
	CRAFT_MARS_ICE
} CraftMarsLand;

typedef struct _CraftMars CraftMars;

CraftMars *
craft_mars_new(
	LrgVoxelBlockRegistry *registry,
	guint32                seed
);

void
craft_mars_free(
	CraftMars *self
);

void
craft_mars_set_seed(
	CraftMars *self,
	guint32    seed
);

guint32
craft_mars_get_seed(
	CraftMars *self
);

gint
craft_mars_surface_height(
	CraftMars     *self,
	gint           x,
	gint           z,
	CraftMarsLand *out_land
);

const gchar *
craft_mars_land_to_string(
	CraftMarsLand land
);

void
craft_mars_generate(
	CraftMars     *self,
	gint           cx,
	gint           cy,
	gint           cz,
	LrgVoxelChunk *chunk
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftMars, craft_mars_free)

G_END_DECLS

#endif /* CRAFT_MARS_H */
