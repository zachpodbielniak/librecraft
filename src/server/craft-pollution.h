/* craft-pollution.h - the air quality monitor (0.47)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_POLLUTION_H
#define CRAFT_POLLUTION_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include "craft-block-entity.h"
#include "craft-entity.h"

G_BEGIN_DECLS

#define CRAFT_TYPE_AIR_MONITOR (craft_air_monitor_get_type())
G_DECLARE_FINAL_TYPE(CraftAirMonitor, craft_air_monitor, CRAFT, AIR_MONITOR, CraftBlockEntity)

CraftBlockEntity *
craft_air_monitor_new(void);

void
craft_pollution_from_fuel(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx,
	const gchar      *fuel,
	gdouble           mb
);

void
craft_pollution_from_item(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx,
	const gchar      *item,
	guint             count
);

void
craft_pollution_from_machine(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx,
	const gchar      *block,
	guint             runs
);

G_END_DECLS

#endif /* CRAFT_POLLUTION_H */
