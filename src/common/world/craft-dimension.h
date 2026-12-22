/* craft-dimension.h - the overworld and the Deep: which a place is in,
 * their borders, and how portals map one to the other
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_DIMENSION_H
#define CRAFT_DIMENSION_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CRAFT_DEEP_ORIGIN_X:
 *
 * Where the Deep's (0, 0) is in world coordinates: far east of any
 * overworld (whose border is at most 1048576), and inside the 22 bits a
 * block key holds.  The Deep is a band of the one world: chunks, regions,
 * saves and everything else treat it like any other place.
 */
#define CRAFT_DEEP_ORIGIN_X (1600000)

/**
 * CRAFT_DEEP_START_X:
 *
 * World X from which a place is in the Deep.
 */
#define CRAFT_DEEP_START_X (1300000)

/**
 * CRAFT_DEEP_SCALE:
 *
 * One block of the Deep is this many of the overworld.
 */
#define CRAFT_DEEP_SCALE (8)

/**
 * CRAFT_MOON_ORIGIN_X:
 *
 * Where the Moon's (0, 0) is in world coordinates (0.52): far west of any
 * overworld, the Deep's mirror; like it a band of the one world.
 */
#define CRAFT_MOON_ORIGIN_X (-1600000)

/**
 * CRAFT_MOON_START_X:
 *
 * World X at and below which a place is on the Moon.
 */
#define CRAFT_MOON_START_X (-1300000)

/**
 * CRAFT_MOON_GRAVITY:
 *
 * The Moon's gravity as a share of the overworld's.
 */
#define CRAFT_MOON_GRAVITY (1.0 / 6.0)

/**
 * CraftDimension:
 * @CRAFT_DIMENSION_OVERWORLD: the world above
 * @CRAFT_DIMENSION_DEEP: the hot world below, reached by portals
 * @CRAFT_DIMENSION_MOON: the Moon (0.52), reached by a crewed rocket
 *
 * Which world a place is in.
 */
typedef enum
{
	CRAFT_DIMENSION_OVERWORLD,
	CRAFT_DIMENSION_DEEP,
	CRAFT_DIMENSION_MOON
} CraftDimension;

CraftDimension
craft_dimension_at(
	gdouble x
);

const gchar *
craft_dimension_to_string(
	CraftDimension dimension
);

gdouble
craft_dimension_local_x(
	gdouble x
);

gdouble
craft_dimension_gravity(
	CraftDimension dimension
);

gint
craft_dimension_border(
	CraftDimension dimension,
	gint           border
);

gboolean
craft_dimension_in_border(
	gint    border,
	gdouble x,
	gdouble z
);

void
craft_dimension_portal_target(
	gdouble  x,
	gdouble  z,
	gdouble *out_x,
	gdouble *out_z
);

G_END_DECLS

#endif /* CRAFT_DIMENSION_H */
