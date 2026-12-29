/* craft-world-generator.h - terrain for librecraft worlds
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_WORLD_GENERATOR_H
#define CRAFT_WORLD_GENERATOR_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>

G_BEGIN_DECLS

#define CRAFT_TYPE_WORLD_GENERATOR (craft_world_generator_get_type())
G_DECLARE_FINAL_TYPE(CraftWorldGenerator, craft_world_generator, CRAFT, WORLD_GENERATOR, LrgVoxelGenerator)

CraftWorldGenerator *
craft_world_generator_new(
	LrgVoxelBlockRegistry  *registry,
	const gchar            *kind,
	guint32                 seed,
	gint                    min_y,
	gint                    max_y,
	GError                **error
);

const gchar *
craft_world_generator_get_kind(
	CraftWorldGenerator *self
);

CraftDeep *
craft_world_generator_get_deep(
	CraftWorldGenerator *self
);

const gchar *
craft_world_generator_get_recipe_path(
	CraftWorldGenerator *self
);

gboolean
craft_world_generator_mars_site_at(
	CraftWorldGenerator *self,
	CraftMarsSiteKind    kind,
	gint                 x,
	gint                 z,
	CraftMarsSite       *out_site
);

gint
craft_world_generator_surface_height(
	CraftWorldGenerator *self,
	gint              x,
	gint              z
);

gboolean
craft_world_generator_oil_seep_in(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	gint                 size,
	gint                *out_x,
	gint                *out_z
);

gboolean
craft_world_generator_lava_pool_in(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	gint                 size,
	gint                *out_x,
	gint                *out_z
);

const gchar *
craft_world_generator_biome_at(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z
);

gboolean craft_world_generator_kind_has_pools (const gchar *kind);
gchar *
craft_world_generator_city_at(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z
);

gchar *
craft_world_generator_city_under(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 y,
	gint                 z
);

gboolean
craft_world_generator_rail_row(
	CraftWorldGenerator *self,
	gint                 z,
	gint                *line_z,
	gint                *bed_y
);

gint
craft_world_generator_city_cell(
	CraftWorldGenerator *self
);

const gchar *
craft_world_generator_settlement(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	gint                *centre_x,
	gint                *centre_z,
	gint                *half,
	gint                *ground,
	gint                *pitch
);

gboolean
craft_world_generator_is_land(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z
);

gint
craft_world_generator_get_sea_level(
	CraftWorldGenerator *self
);

gboolean
craft_world_generator_locate(
	CraftWorldGenerator *self,
	const gchar         *what,
	const gchar         *name,
	gint                 x,
	gint                 z,
	gint                 radius,
	gint                *out_x,
	gint                *out_y,
	gint                *out_z
);

void
craft_world_generator_register_factory(void);

guint32
craft_world_seed_from_string(
	const gchar *text
);

gboolean
craft_world_generator_pool(
	CraftWorldGenerator     *self,
	const CraftOilReservoir *r,
	gint                    *radius
);

CraftWorldGenerator *
craft_world_generator_new_for_world(
	LrgVoxelBlockRegistry  *registry,
	const gchar            *kind,
	guint32                 seed,
	gint                    min_y,
	gint                    max_y,
	const gchar            *world_dir,
	GError                **error
);

gint
craft_world_generator_collect_extras(
	LrgVoxelBlockRegistry  *registry,
	const gchar            *kind,
	GPtrArray              *mods,
	const gchar            *world_dir,
	GError                **error
);

gboolean
craft_world_generator_check_extra(
	LrgVoxelBlockRegistry  *registry,
	GPtrArray              *buildings,
	GPtrArray              *sites,
	GError                **error
);

G_END_DECLS

#endif /* CRAFT_WORLD_GENERATOR_H */
