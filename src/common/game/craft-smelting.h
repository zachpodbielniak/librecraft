/* craft-smelting.h - furnace recipes and fuels
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_SMELTING_H
#define CRAFT_SMELTING_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-item.h"

G_BEGIN_DECLS

/**
 * CraftSmeltingRecipe:
 * @input: the item that goes in
 * @result: what comes out
 * @count: how many come out
 * @ticks: how long one takes, in server ticks
 *
 * One furnace recipe.
 */
typedef struct
{
	guint16 input;
	guint16 result;
	guint16 count;
	guint   ticks;
} CraftSmeltingRecipe;

#define CRAFT_TYPE_SMELTING_TABLE (craft_smelting_table_get_type())
G_DECLARE_FINAL_TYPE(CraftSmeltingTable, craft_smelting_table, CRAFT, SMELTING_TABLE, GObject)

CraftSmeltingTable *
craft_smelting_table_new(void);

CraftSmeltingTable *
craft_smelting_table_load(
	CraftItemRegistry  *items,
	const gchar        *path,
	GError            **error
);

void
craft_smelting_table_add(
	CraftSmeltingTable        *self,
	const CraftSmeltingRecipe *recipe
);

void
craft_smelting_table_set_fuel(
	CraftSmeltingTable *self,
	guint16             item,
	guint               ticks
);

void
craft_smelting_table_merge(
	CraftSmeltingTable *self,
	CraftSmeltingTable *other
);

const CraftSmeltingRecipe *
craft_smelting_table_lookup(
	CraftSmeltingTable *self,
	guint16             input
);

guint
craft_smelting_table_get_fuel(
	CraftSmeltingTable *self,
	guint16             item
);

void
craft_smelting_table_take(
	CraftSmeltingTable *self,
	CraftSmeltingTable *other
);

G_END_DECLS

#endif /* CRAFT_SMELTING_H */
