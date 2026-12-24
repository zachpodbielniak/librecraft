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
 * CRAFT_MARS_ORIGIN_Z:
 *
 * Where Mars's (0, 0) is in world coordinates (0.79): far south of any
 * overworld.  The bands along X are taken, so it and the crossing lie along Z.
 */
#define CRAFT_MARS_ORIGIN_Z (1600000)

/**
 * CRAFT_MARS_START_Z:
 *
 * World Z from which a place (neither in the Deep nor on the Moon) is on
 * Mars.
 */
#define CRAFT_MARS_START_Z (1300000)

/**
 * CRAFT_TRANSIT_ORIGIN_Z:
 *
 * The middle of the empty band ships cross to Mars in (0.79), far north.
 */
#define CRAFT_TRANSIT_ORIGIN_Z (-1600000)

/**
 * CRAFT_TRANSIT_START_Z:
 *
 * World Z at and below which a place (neither in the Deep nor on the Moon)
 * is in the crossing.
 */
#define CRAFT_TRANSIT_START_Z (-1300000)

/**
 * CRAFT_MARS_GRAVITY:
 *
 * Mars's gravity as a share of the overworld's.
 */
#define CRAFT_MARS_GRAVITY (0.38)

/**
 * CraftDimension:
 * @CRAFT_DIMENSION_OVERWORLD: the world above
 * @CRAFT_DIMENSION_DEEP: the hot world below, reached by portals
 * @CRAFT_DIMENSION_MOON: the Moon (0.52), reached by a crewed rocket
 * @CRAFT_DIMENSION_MARS: Mars (0.79), reached by a ship built on the Moon
 * @CRAFT_DIMENSION_TRANSIT: the space between, where that ship flies (0.79)
 *
 * Which world a place is in.
 */
typedef enum
{
	CRAFT_DIMENSION_OVERWORLD,
	CRAFT_DIMENSION_DEEP,
	CRAFT_DIMENSION_MOON,
	CRAFT_DIMENSION_MARS,
	CRAFT_DIMENSION_TRANSIT
} CraftDimension;

CraftDimension
craft_dimension_at(
	gdouble x,
	gdouble z
);

const gchar *
craft_dimension_to_string(
	CraftDimension dimension
);

gdouble
craft_dimension_local_x(
	gdouble x,
	gdouble z
);

gdouble
craft_dimension_local_z(
	gdouble x,
	gdouble z
);

gdouble
craft_dimension_gravity(
	CraftDimension dimension
);

gboolean
craft_dimension_airless(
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
