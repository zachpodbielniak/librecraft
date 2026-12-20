/* craft-logistics.h - conveyor belts, inserters, sorters and item pipes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_LOGISTICS_H
#define CRAFT_LOGISTICS_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-block-entity.h"

G_BEGIN_DECLS

/**
 * CRAFT_DRIVE_REACH:
 *
 * Belts one conveyor drive runs (touching belts, in a chain).
 */
#define CRAFT_DRIVE_REACH (64)

/**
 * CraftLogisticKind:
 * @CRAFT_LOGISTIC_DRIVE: a conveyor drive: runs the belts it touches
 * @CRAFT_LOGISTIC_INSERTER: moves an item from behind it to in front, now
 *   and then
 * @CRAFT_LOGISTIC_FAST_INSERTER: the same, four times as often
 * @CRAFT_LOGISTIC_SORTER: moves items matching its filter to the front,
 *   the others to its right
 *
 * What a #CraftLogistic is.
 */
typedef enum
{
	CRAFT_LOGISTIC_DRIVE,
	CRAFT_LOGISTIC_INSERTER,
	CRAFT_LOGISTIC_FAST_INSERTER,
	CRAFT_LOGISTIC_SORTER
} CraftLogisticKind;

#define CRAFT_TYPE_LOGISTIC (craft_logistic_get_type())
G_DECLARE_FINAL_TYPE(CraftLogistic, craft_logistic, CRAFT, LOGISTIC, CraftBlockEntity)

CraftBlockEntity *
craft_logistic_new_for_block(
	const gchar       *block,
	CraftItemRegistry *items
);

CraftLogisticKind
craft_logistic_get_kind(
	CraftLogistic *self
);

gboolean
craft_logistic_set_filter(
	CraftLogistic *self,
	const gchar   *item
);

const gchar *
craft_logistic_get_filter(
	CraftLogistic *self
);

guint
craft_logistic_get_moved(
	CraftLogistic *self
);

gdouble
craft_logistics_belt_speed(
	const gchar *block
);

gboolean
craft_logistics_insert(
	CraftBlockEntity     *entity,
	const CraftItemStack *stack,
	CraftItemRegistry    *items
);

gboolean
craft_logistics_extract(
	CraftBlockEntity  *entity,
	guint16            filter,
	CraftItemStack    *out
);

G_END_DECLS

#endif /* CRAFT_LOGISTICS_H */
