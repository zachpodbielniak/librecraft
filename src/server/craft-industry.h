/* craft-industry.h - the oil chain of 0.26: distillation, cracking,
 * chemicals, fracking and flowback disposal
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_INDUSTRY_H
#define CRAFT_INDUSTRY_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-block-entity.h"

G_BEGIN_DECLS

/**
 * CRAFT_COLUMN_TRAYS:
 *
 * Trays a distillation column needs stacked on its base.
 */
#define CRAFT_COLUMN_TRAYS (5)

/**
 * CraftPlantKind:
 * @CRAFT_PLANT_COLUMN: a distillation column's base
 * @CRAFT_PLANT_CRACKER: a cracker
 * @CRAFT_PLANT_CHEMICAL: a chemical plant
 * @CRAFT_PLANT_FRACK: a fracking rig
 * @CRAFT_PLANT_DISPOSAL: a flowback disposal well
 *
 * What a #CraftPlant is.
 */
typedef enum
{
	CRAFT_PLANT_COLUMN,
	CRAFT_PLANT_CRACKER,
	CRAFT_PLANT_CHEMICAL,
	CRAFT_PLANT_FRACK,
	CRAFT_PLANT_DISPOSAL
} CraftPlantKind;

/**
 * CraftFrackPhase:
 * @CRAFT_FRACK_IDLE: not placed over shale, or not started
 * @CRAFT_FRACK_DRILLING: drilling down and along the layer
 * @CRAFT_FRACK_FRACKING: pumping frack fluid (water and sand) in
 * @CRAFT_FRACK_PRODUCING: oil and gas flowing (and flowback, at first)
 *
 * Where a fracking rig is in its work.
 */
typedef enum
{
	CRAFT_FRACK_IDLE,
	CRAFT_FRACK_DRILLING,
	CRAFT_FRACK_FRACKING,
	CRAFT_FRACK_PRODUCING
} CraftFrackPhase;

#define CRAFT_TYPE_INDUSTRY_TABLE (craft_industry_table_get_type())
G_DECLARE_FINAL_TYPE(CraftIndustryTable, craft_industry_table, CRAFT, INDUSTRY_TABLE, GObject)

CraftIndustryTable *
craft_industry_table_load(
	const gchar  *refining_path,
	const gchar  *chemistry_path,
	GError      **error
);

CraftIndustryTable *
craft_industry_table_get_default(void);

GHashTable *
craft_industry_table_column_yields(
	CraftIndustryTable *self,
	const gchar        *crude
);

const gchar *
craft_industry_table_get_tray(
	CraftIndustryTable *self,
	guint               index
);

GHashTable *
craft_industry_table_cracking_yields(
	CraftIndustryTable *self,
	const gchar        *feed
);

guint
craft_industry_table_get_n_recipes(
	CraftIndustryTable *self
);

#define CRAFT_TYPE_PLANT (craft_plant_get_type())
G_DECLARE_FINAL_TYPE(CraftPlant, craft_plant, CRAFT, PLANT, CraftBlockEntity)

CraftBlockEntity *
craft_plant_new_for_block(
	const gchar       *block,
	CraftItemRegistry *items
);

CraftPlantKind
craft_plant_get_kind(
	CraftPlant *self
);

guint
craft_plant_get_amount(
	CraftPlant  *self,
	const gchar *fluid
);

CraftFrackPhase
craft_plant_get_phase(
	CraftPlant *self
);

G_END_DECLS

#endif /* CRAFT_INDUSTRY_H */
