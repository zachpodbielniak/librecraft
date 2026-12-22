/* craft-railway.h - railways (0.48): the train station and the overhead
 * line mast, the railway's two block entities
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_RAILWAY_H
#define CRAFT_RAILWAY_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include "craft-block-entity.h"

G_BEGIN_DECLS

#define CRAFT_TYPE_TRAIN_STATION (craft_train_station_get_type())
G_DECLARE_FINAL_TYPE(CraftTrainStation, craft_train_station, CRAFT, TRAIN_STATION, CraftBlockEntity)

CraftBlockEntity *
craft_train_station_new(void);

#define CRAFT_TYPE_CATENARY_MAST (craft_catenary_mast_get_type())
G_DECLARE_FINAL_TYPE(CraftCatenaryMast, craft_catenary_mast, CRAFT, CATENARY_MAST, CraftBlockEntity)

CraftBlockEntity *
craft_catenary_mast_new(void);

gboolean
craft_railway_valid_station_name(
	const gchar *name
);

G_END_DECLS

#endif /* CRAFT_RAILWAY_H */
