/* craft-needs.c - thirst and body warmth (0.54): the arithmetic
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Pure functions, shared so the tests can check them without a server
 * (the server's side is src/server/craft-needs.c).
 *
 * Warmth.  What the air *feels* like, °C:
 *
 *   -20 + 55 × the weather's temperature    (0.5 is about 7 °C, 0.75 about 21 °C)
 *   - 6 at night, - 3 in rain, + 5 under a roof
 *   - 8 × wetness, + the heat of fires and heaters nearby (at most 25)
 *   + the insulation of what is worn
 *
 * The body heads for 37 °C + 0.12 × (feels - 18), kept within 30..42:
 * feeling 18 °C keeps it at 37, -10 drives it to 33.6, 45 to 40.2.  It
 * moves a fiftieth of the way a second (times the mode's warmth rate), at
 * most 0.05 °C a second, so a cold night takes minutes to bite and a fire
 * minutes to undo it.
 *
 * Thirst: 20 points; one every 40 seconds (a full bar lasts about 13
 * minutes, two thirds of a day), twice as fast hot and three times sick,
 * times the mode's water rate.
 */

#include "librecraft.h"

#include <math.h>

/**
 * craft_needs_feels:
 * @w: the air around a player
 *
 * Returns: what it feels like, °C
 */
gdouble
craft_needs_feels(
	const CraftNeedsWeather *w
){
	gdouble c;

	g_return_val_if_fail(w != NULL, 18.0);
	c = -20.0 + 55.0 * CLAMP(w->temperature, 0.0, 1.0);
	if (w->night)
		c -= 6.0;
	if (w->raining)
		c -= 3.0;
	if (w->sheltered)
		c += 5.0;
	c -= 8.0 * CLAMP(w->wetness, 0.0, 1.0);
	c += CLAMP(w->heat, 0.0, 25.0);
	c += MAX(w->insulation, 0.0);
	return c;
}

/**
 * craft_needs_body_target:
 * @feels: what the air feels like, °C
 *
 * Returns: the temperature the body heads for, °C
 */
gdouble
craft_needs_body_target(
	gdouble feels
){
	if (!isfinite(feels))
		return CRAFT_NEEDS_BODY_NORMAL;
	return CLAMP(CRAFT_NEEDS_BODY_NORMAL + 0.12 * (feels - 18.0), 30.0, 42.0);
}

/**
 * craft_needs_body_step:
 * @body: the body's temperature now, °C
 * @target: where it is heading
 * @rate: the mode's warmth rate (1: standard)
 * @seconds: how long
 *
 * Returns: the body's temperature after @seconds
 */
gdouble
craft_needs_body_step(
	gdouble body,
	gdouble target,
	gdouble rate,
	gdouble seconds
){
	gdouble step;

	if (!isfinite(body))
		body = CRAFT_NEEDS_BODY_NORMAL;
	step = (target - body) * 0.02 * MAX(rate, 0.0) * seconds;
	step = CLAMP(step, -0.05 * MAX(rate, 0.0) * seconds, 0.05 * MAX(rate, 0.0) * seconds);
	return body + step;
}

/**
 * craft_needs_state:
 * @body: a body temperature, °C
 *
 * Returns: how it feels
 */
CraftNeedsState
craft_needs_state(
	gdouble body
){
	if (body < 33.5)
		return CRAFT_NEEDS_STATE_FREEZING;
	if (body < 35.0)
		return CRAFT_NEEDS_STATE_COLD;
	if (body > 40.0)
		return CRAFT_NEEDS_STATE_HEATSTROKE;
	if (body > 38.5)
		return CRAFT_NEEDS_STATE_HOT;
	return CRAFT_NEEDS_STATE_COMFORTABLE;
}

/**
 * craft_needs_state_to_string:
 * @state: a state
 *
 * Returns: (transfer none): its name for players ("Freezing", "Cold", ...)
 */
const gchar *
craft_needs_state_to_string(
	CraftNeedsState state
){
	static const gchar *const names[] = { "Freezing", "Cold", "Comfortable", "Hot", "Heatstroke" };

	return ((guint)state < G_N_ELEMENTS(names)) ? names[state] : "Comfortable";
}

/**
 * craft_needs_thirst_per_second:
 * @body: the body's temperature, °C
 * @sick: sick from dirty water
 * @rate: the mode's water rate (1: standard)
 *
 * Returns: thirst points lost a second
 */
gdouble
craft_needs_thirst_per_second(
	gdouble  body,
	gboolean sick,
	gdouble  rate
){
	/* (0.97: 40 before; a full player is dry in some 25 minutes) */
	gdouble r = 1.0 / 75.0;

	if (craft_needs_state(body) >= CRAFT_NEEDS_STATE_HOT)
		r *= 2.0;
	if (sick)
		r *= 3.0;
	return r * MAX(rate, 0.0);
}
