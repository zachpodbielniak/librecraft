/* lc-world-generator.h - terrain for librecraft worlds
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_WORLD_GENERATOR_H
#define LC_WORLD_GENERATOR_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>

G_BEGIN_DECLS

#define LC_TYPE_WORLD_GENERATOR (lc_world_generator_get_type())
G_DECLARE_FINAL_TYPE(LcWorldGenerator, lc_world_generator, LC, WORLD_GENERATOR, LrgVoxelGenerator)

LcWorldGenerator *
lc_world_generator_new(
	LrgVoxelBlockRegistry  *registry,
	const gchar            *kind,
	guint32                 seed,
	gint                    min_y,
	gint                    max_y,
	GError                **error
);

const gchar *
lc_world_generator_get_kind(
	LcWorldGenerator *self
);

const gchar *
lc_world_generator_get_recipe_path(
	LcWorldGenerator *self
);

gint
lc_world_generator_surface_height(
	LcWorldGenerator *self,
	gint              x,
	gint              z
);

guint32
lc_world_seed_from_string(
	const gchar *text
);

G_END_DECLS

#endif /* LC_WORLD_GENERATOR_H */
