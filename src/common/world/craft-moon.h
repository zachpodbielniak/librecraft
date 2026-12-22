/* craft-moon.h - the Moon's terrain (0.52)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_MOON_H
#define CRAFT_MOON_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include <libregnum.h>

G_BEGIN_DECLS

typedef struct _CraftMoon CraftMoon;

CraftMoon *
craft_moon_new(
	LrgVoxelBlockRegistry *registry,
	guint32                seed
);

void
craft_moon_free(
	CraftMoon *self
);

void
craft_moon_set_seed(
	CraftMoon *self,
	guint32    seed
);

gint
craft_moon_surface_height(
	CraftMoon *self,
	gint       x,
	gint       z
);

void
craft_moon_generate(
	CraftMoon     *self,
	gint           cx,
	gint           cy,
	gint           cz,
	LrgVoxelChunk *chunk
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftMoon, craft_moon_free)

G_END_DECLS

#endif /* CRAFT_MOON_H */
