/* craft-processors.h - workshop machines that turn inputs into outputs by data/processing.yaml (0.41)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_PROCESSORS_H
#define CRAFT_PROCESSORS_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-block-entity.h"

G_BEGIN_DECLS

/**
 * CraftProcessorPower:
 * @CRAFT_PROCESSOR_UNPOWERED: works by itself (a nitre bed, a hand press)
 * @CRAFT_PROCESSOR_FUEL: burns furnace fuel from its fuel slot
 * @CRAFT_PROCESSOR_ELECTRIC: a power load (data/power.yaml, by its block)
 *
 * What drives a workshop machine.
 */
typedef enum
{
	CRAFT_PROCESSOR_UNPOWERED,
	CRAFT_PROCESSOR_FUEL,
	CRAFT_PROCESSOR_ELECTRIC
} CraftProcessorPower;

#define CRAFT_TYPE_PROCESSING_TABLE (craft_processing_table_get_type())
G_DECLARE_FINAL_TYPE(CraftProcessingTable, craft_processing_table, CRAFT, PROCESSING_TABLE, GObject)

CraftProcessingTable *
craft_processing_table_load(
	const gchar        *data_dir,
	CraftItemRegistry  *items,
	GError            **error
);

void
craft_processing_table_set_default(
	CraftProcessingTable *table
);

CraftProcessingTable *
craft_processing_table_get_default(void);

gboolean
craft_processing_table_has_machine(
	CraftProcessingTable *self,
	const gchar          *block
);

GPtrArray *
craft_processing_table_recipes_for(
	CraftProcessingTable *self,
	guint16               output
);

#define CRAFT_TYPE_PROCESSOR (craft_processor_get_type())
G_DECLARE_FINAL_TYPE(CraftProcessor, craft_processor, CRAFT, PROCESSOR, CraftBlockEntity)

CraftBlockEntity *
craft_processor_new_for_block(
	const gchar        *block,
	CraftItemRegistry  *items,
	CraftSmeltingTable *smelting
);

guint
craft_processor_output_slot(
	CraftProcessor *self
);

const gchar *
craft_processor_get_machine(
	CraftProcessor *self
);

/* the sentry turret (craft-turret.c) */
#define CRAFT_TYPE_TURRET (craft_turret_get_type())
G_DECLARE_FINAL_TYPE(CraftTurret, craft_turret, CRAFT, TURRET, CraftBlockEntity)

CraftBlockEntity *
craft_turret_new(
	CraftItemRegistry *items
);

G_END_DECLS

#endif /* CRAFT_PROCESSORS_H */
