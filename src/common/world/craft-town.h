/* craft-town.h - the buildings and streets of a settlement, as the server sees them (0.77)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_TOWN_H
#define CRAFT_TOWN_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-world-generator.h"

G_BEGIN_DECLS

/**
 * CraftTownLot:
 * @building: (transfer none): the blueprint's name ("house_small", ...), or
 *   "park", "plaza", "car_park", "field" for an open block
 * @layout: (transfer none): how its inside is laid out ("house", "store",
 *   ...); the same as @building for an open block
 * @zone: (transfer none): the zone it stands in ("suburb", ...)
 * @x0: its least X (the building, or the open block)
 * @z0: its least Z
 * @x1: its greatest X
 * @z1: its greatest Z
 * @ground: the height of its ground (the top block)
 * @floors: how many floors it has (0: open ground)
 * @floor_height: from one floor's slab to the next
 * @door: where its front door is planned (X, Z); an open block's middle
 * @front: the sidewalk before it (X, Z)
 * @hash: the lot's own number, from the seed
 *
 * A building or an open block of a settlement.  The strings belong to
 * the generator.
 */
typedef struct
{
	const gchar *building;
	const gchar *layout;
	const gchar *zone;
	gint         x0;
	gint         z0;
	gint         x1;
	gint         z1;
	gint         ground;
	gint         floors;
	gint         floor_height;
	gint         door[2];
	gint         front[2];
	guint32      hash;
} CraftTownLot;

/**
 * CraftTownPoint:
 * @x: block X
 * @z: block Z
 *
 * A step of a way through a settlement's streets.
 */
typedef struct
{
	gint x;
	gint z;
} CraftTownPoint;

GArray *
craft_world_generator_town_lots(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z
);

GArray *
craft_world_generator_town_route(
	CraftWorldGenerator *self,
	gint                 x0,
	gint                 z0,
	gint                 x1,
	gint                 z1
);

G_END_DECLS

#endif /* CRAFT_TOWN_H */
