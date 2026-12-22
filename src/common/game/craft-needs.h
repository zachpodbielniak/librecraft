/* craft-needs.h - thirst and body warmth (0.54): the arithmetic
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_NEEDS_H
#define CRAFT_NEEDS_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CRAFT_NEEDS_BODY_NORMAL:
 *
 * A healthy body's temperature, °C.
 */
#define CRAFT_NEEDS_BODY_NORMAL (37.0)

/**
 * CraftNeedsState:
 * @CRAFT_NEEDS_STATE_FREEZING: below 33.5 °C: it hurts
 * @CRAFT_NEEDS_STATE_COLD: below 35 °C: hunger comes faster
 * @CRAFT_NEEDS_STATE_COMFORTABLE: between
 * @CRAFT_NEEDS_STATE_HOT: above 38.5 °C: thirst comes faster
 * @CRAFT_NEEDS_STATE_HEATSTROKE: above 40 °C: it hurts
 *
 * How a body temperature feels.
 */
typedef enum
{
	CRAFT_NEEDS_STATE_FREEZING,
	CRAFT_NEEDS_STATE_COLD,
	CRAFT_NEEDS_STATE_COMFORTABLE,
	CRAFT_NEEDS_STATE_HOT,
	CRAFT_NEEDS_STATE_HEATSTROKE
} CraftNeedsState;

/**
 * CraftNeedsWeather:
 * @temperature: the weather's temperature, 0 (frozen) .. 1 (scorching)
 * @night: it is night
 * @raining: rain or snow is falling where the player is (and reaches them)
 * @sheltered: a roof over the player
 * @wetness: 0 (dry) .. 1 (soaked)
 * @heat: °C added by fires, heaters and the like nearby
 * @insulation: °C of comfort from what the player wears
 *
 * What the air around a player is like, for craft_needs_feels().
 */
typedef struct
{
	gdouble  temperature;
	gboolean night;
	gboolean raining;
	gboolean sheltered;
	gdouble  wetness;
	gdouble  heat;
	gdouble  insulation;
} CraftNeedsWeather;

gdouble
craft_needs_feels(
	const CraftNeedsWeather *w
);

gdouble
craft_needs_body_target(
	gdouble feels
);

gdouble
craft_needs_body_step(
	gdouble body,
	gdouble target,
	gdouble rate,
	gdouble seconds
);

CraftNeedsState
craft_needs_state(
	gdouble body
);

const gchar *
craft_needs_state_to_string(
	CraftNeedsState state
);

gdouble
craft_needs_thirst_per_second(
	gdouble  body,
	gboolean sick,
	gdouble  rate
);

G_END_DECLS

#endif /* CRAFT_NEEDS_H */
