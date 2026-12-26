/* craft-material.h - how blocks break, what they drop and how they resist blasts
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_MATERIAL_H
#define CRAFT_MATERIAL_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include "craft-item.h"

G_BEGIN_DECLS

/**
 * CraftDrop:
 * @item: the item dropped
 * @count: how many
 * @chance: probability 0..1
 *
 * One possible drop of a block.
 */
typedef struct
{
	guint16 item;
	guint16 count;
	gdouble chance;
} CraftDrop;

/**
 * CraftMaterial:
 * @hardness: seconds to break by hand when no tool is needed; 0 instant;
 *   negative: unbreakable in survival
 * @tool: the tool that suits it
 * @tier: the lowest tool tier that harvests it
 * @resistance: blast resistance
 * @falls: falls when unsupported (sand, gravel)
 * @drops: (element-type CraftDrop): what it drops; %NULL drops itself
 * @drops_nothing: drops nothing at all
 *
 * The breaking rules of one block.
 */
typedef struct
{
	gdouble        hardness;
	CraftToolType  tool;
	guint          tier;
	gdouble        resistance;
	gboolean       falls;
	GArray        *drops;
	gboolean       drops_nothing;
} CraftMaterial;

#define CRAFT_TYPE_MATERIAL_TABLE (craft_material_table_get_type())
G_DECLARE_FINAL_TYPE(CraftMaterialTable, craft_material_table, CRAFT, MATERIAL_TABLE, GObject)

CraftMaterialTable *
craft_material_table_load(
	LrgVoxelBlockRegistry  *blocks,
	CraftItemRegistry      *items,
	const gchar            *data_dir,
	GError                **error
);

const CraftMaterial *
craft_material_table_get(
	CraftMaterialTable *self,
	guint16             block
);

gdouble
craft_material_table_break_time(
	CraftMaterialTable  *self,
	guint16              block,
	const CraftItemDef  *tool
);

gboolean
craft_material_table_harvests(
	CraftMaterialTable  *self,
	guint16              block,
	const CraftItemDef  *tool
);

const CraftItemDef *
craft_material_table_needs(
	CraftMaterialTable *self,
	guint16             block,
	CraftItemRegistry  *items
);

GArray *
craft_material_table_roll_drops(
	CraftMaterialTable  *self,
	guint16              block,
	const CraftItemDef  *tool,
	guint32              seed
);

G_END_DECLS

#endif /* CRAFT_MATERIAL_H */
