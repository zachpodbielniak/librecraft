/* craft-dimension.c - the overworld and the Deep: which a place is in,
 * their borders, and how portals map one to the other
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The Deep is a band of the one world, far east of the overworld
 * (CRAFT_DEEP_ORIGIN_X): the server runs it with the same regions, saves
 * and lighting, and only the generator, the sky, weather, spawns and
 * borders ask which world a place is in.  Its border is the overworld's
 * divided by CRAFT_DEEP_SCALE around its origin, and a portal at (x, z)
 * leads to (x / 8, z / 8) of the Deep, or back to (x × 8, z × 8).
 */

#include "librecraft.h"

#include <math.h>

/**
 * craft_dimension_at:
 * @x: world X
 * @z: world Z
 *
 * The bands along X come first: the Deep and the Moon reach the whole way
 * north and south, as they did before there was anything along Z (0.79).
 *
 * Returns: the world a place is in
 */
CraftDimension
craft_dimension_at(
	gdouble x,
	gdouble z
){
	if (x >= CRAFT_DEEP_START_X)
		return CRAFT_DIMENSION_DEEP;
	if (x <= CRAFT_MOON_START_X)
		return CRAFT_DIMENSION_MOON;
	if (z >= CRAFT_MARS_START_Z)
		return CRAFT_DIMENSION_MARS;
	if (z <= CRAFT_TRANSIT_START_Z)
		return CRAFT_DIMENSION_TRANSIT;
	return CRAFT_DIMENSION_OVERWORLD;
}

/**
 * craft_dimension_to_string:
 * @dimension: a world
 *
 * Returns: its name ("overworld", "deep", "moon", "mars", "transit")
 */
const gchar *
craft_dimension_to_string(
	CraftDimension dimension
){
	switch (dimension)
	{
	case CRAFT_DIMENSION_DEEP:
		return "deep";
	case CRAFT_DIMENSION_MOON:
		return "moon";
	case CRAFT_DIMENSION_MARS:
		return "mars";
	case CRAFT_DIMENSION_TRANSIT:
		return "transit";
	case CRAFT_DIMENSION_OVERWORLD:
	default:
		return "overworld";
	}
}

/**
 * craft_dimension_local_x:
 * @x: world X
 * @z: world Z
 *
 * Returns: X as the world it is in counts it (the Deep's from its origin)
 */
gdouble
craft_dimension_local_x(
	gdouble x,
	gdouble z
){
	CraftDimension d = craft_dimension_at(x, z);

	return (d == CRAFT_DIMENSION_DEEP) ? x - CRAFT_DEEP_ORIGIN_X : (d == CRAFT_DIMENSION_MOON) ? x - CRAFT_MOON_ORIGIN_X : x;
}

/**
 * craft_dimension_local_z:
 * @x: world X
 * @z: world Z
 *
 * Returns: Z as the world it is in counts it (Mars's from its origin)
 */
gdouble
craft_dimension_local_z(
	gdouble x,
	gdouble z
){
	CraftDimension d = craft_dimension_at(x, z);

	return (d == CRAFT_DIMENSION_MARS) ? z - CRAFT_MARS_ORIGIN_Z : (d == CRAFT_DIMENSION_TRANSIT) ? z - CRAFT_TRANSIT_ORIGIN_Z : z;
}

/**
 * craft_dimension_border:
 * @dimension: a world
 * @border: the overworld's border (half its width), blocks
 *
 * Returns: that world's border, blocks from its own origin
 */
gint
craft_dimension_border(
	CraftDimension dimension,
	gint           border
){
	if (dimension == CRAFT_DIMENSION_DEEP)
		return MAX(border / CRAFT_DEEP_SCALE, 16);
	/* ships lie where they lie, however small the world is */
	if (dimension == CRAFT_DIMENSION_TRANSIT)
		return 250000;
	/* the Moon and Mars: a quarter of the overworld's border, at most 250 000 */
	if (dimension != CRAFT_DIMENSION_OVERWORLD)
		return CLAMP(border / 4, 64, 250000);
	return border;
}

/**
 * craft_dimension_gravity:
 * @dimension: a world
 *
 * Returns: its gravity as a share of the overworld's (the Moon's a
 *   sixth; in the crossing the ship's spin gives what Mars has)
 */
gdouble
craft_dimension_gravity(
	CraftDimension dimension
){
	if (dimension == CRAFT_DIMENSION_MOON)
		return CRAFT_MOON_GRAVITY;
	return (dimension == CRAFT_DIMENSION_MARS || dimension == CRAFT_DIMENSION_TRANSIT) ? CRAFT_MARS_GRAVITY : 1.0;
}

/**
 * craft_dimension_airless:
 * @dimension: a world
 *
 * Returns: whether there is nothing to breathe outside a closed room there
 *   (the Moon; Mars and the crossing, 0.79)
 */
gboolean
craft_dimension_airless(
	CraftDimension dimension
){
	return dimension == CRAFT_DIMENSION_MOON || dimension == CRAFT_DIMENSION_MARS || dimension == CRAFT_DIMENSION_TRANSIT;
}

/**
 * craft_dimension_in_border:
 * @border: the overworld's border, blocks
 * @x: world X
 * @z: world Z
 *
 * Returns: whether the place is inside its world's border (the Deep's
 *   around its origin)
 */
gboolean
craft_dimension_in_border(
	gint    border,
	gdouble x,
	gdouble z
){
	CraftDimension d;
	gint b;

	if (!isfinite(x) || !isfinite(z))
		return FALSE;
	d = craft_dimension_at(x, z);
	b = craft_dimension_border(d, border);
	return fabs(craft_dimension_local_x(x, z)) <= b && fabs(craft_dimension_local_z(x, z)) <= b;
}

/**
 * craft_dimension_portal_target:
 * @x: world X of a portal
 * @z: world Z
 * @out_x: (out): world X it leads to
 * @out_z: (out): world Z
 *
 * Where a portal leads: from the overworld to an eighth of the distance
 * in the Deep, and back eight times as far.
 */
void
craft_dimension_portal_target(
	gdouble  x,
	gdouble  z,
	gdouble *out_x,
	gdouble *out_z
){
	if (craft_dimension_at(x, z) == CRAFT_DIMENSION_DEEP)
	{
		*out_x = (x - CRAFT_DEEP_ORIGIN_X) * CRAFT_DEEP_SCALE;
		*out_z = z * CRAFT_DEEP_SCALE;
	}
	else
	{
		*out_x = CRAFT_DEEP_ORIGIN_X + x / CRAFT_DEEP_SCALE;
		*out_z = z / CRAFT_DEEP_SCALE;
	}
}
