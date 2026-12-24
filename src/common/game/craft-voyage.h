/* craft-voyage.h - the crossing to Mars as numbers: launch windows, the
 * ship's air, power, heat and water, and what goes wrong on the way
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_VOYAGE_H
#define CRAFT_VOYAGE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CRAFT_VOYAGE_MAX_FAULTS:
 *
 * The most that goes wrong on one crossing.
 */
#define CRAFT_VOYAGE_MAX_FAULTS (8)

/**
 * CraftVoyageFault:
 * @CRAFT_VOYAGE_FAULT_LEAK: a hole in the hull: the air goes
 * @CRAFT_VOYAGE_FAULT_REACTOR: the reactor tripped: only the battery is left
 * @CRAFT_VOYAGE_FAULT_FIRE: it eats air and the hull
 * @CRAFT_VOYAGE_FAULT_DRIFT: off course: half the way is lost until corrected
 * @CRAFT_VOYAGE_FAULT_STORM: a solar storm: it passes, meanwhile one shelters
 * @CRAFT_VOYAGE_N_FAULTS: how many kinds there are
 *
 * What can go wrong.  All but the storm last until somebody mends them.
 */
typedef enum
{
	CRAFT_VOYAGE_FAULT_LEAK,
	CRAFT_VOYAGE_FAULT_REACTOR,
	CRAFT_VOYAGE_FAULT_FIRE,
	CRAFT_VOYAGE_FAULT_DRIFT,
	CRAFT_VOYAGE_FAULT_STORM,
	CRAFT_VOYAGE_N_FAULTS
} CraftVoyageFault;

/**
 * CraftVoyageState:
 * @CRAFT_VOYAGE_UNDER_WAY: it flies
 * @CRAFT_VOYAGE_ARRIVED: Mars is below
 * @CRAFT_VOYAGE_LOST: the hull gave out: a wreck
 *
 * How a crossing stands.
 */
typedef enum
{
	CRAFT_VOYAGE_UNDER_WAY,
	CRAFT_VOYAGE_ARRIVED,
	CRAFT_VOYAGE_LOST
} CraftVoyageState;

/**
 * CraftVoyage:
 * @seed: what decides the faults
 * @length: seconds the crossing takes with nothing wrong
 * @done: seconds of it behind the ship
 * @spares: 1 for the smallest ship, more for one with extra sections: how
 *   much longer its stores last
 * @air: 0 to 1
 * @power: the battery, 0 to 1
 * @heat: 0 (frozen) to 1 (comfortable)
 * @water: 0 to 1
 * @hull: 0 (lost) to 1
 * @storm_left: seconds of a solar storm to come
 * @active: a bit for each #CraftVoyageFault that is on now
 * @n_faults: how many it will have
 * @next: the one of @faults to come next
 * @faults: which, in order
 * @at: when: how many seconds of the way are behind the ship then
 *
 * A crossing.  A plain value: copy it freely.
 */
typedef struct
{
	guint64  seed;
	gdouble  length;
	gdouble  done;
	gdouble  spares;
	gdouble  air;
	gdouble  power;
	gdouble  heat;
	gdouble  water;
	gdouble  hull;
	gdouble  storm_left;
	guint    active;
	guint    n_faults;
	guint    next;
	guint8   faults[CRAFT_VOYAGE_MAX_FAULTS];
	gdouble  at[CRAFT_VOYAGE_MAX_FAULTS];
} CraftVoyage;

gboolean
craft_voyage_window(
	guint64  time,
	guint    every_days,
	guint    open_days,
	guint64 *out_ticks
);

void
craft_voyage_start(
	CraftVoyage *self,
	guint64      seed,
	gdouble      length,
	guint        faults,
	gdouble      spares
);

CraftVoyageState
craft_voyage_tick(
	CraftVoyage *self,
	gdouble      dt,
	guint        crew,
	guint       *out_began
);

gboolean
craft_voyage_has(
	const CraftVoyage *self,
	CraftVoyageFault   fault
);

gboolean
craft_voyage_mend(
	CraftVoyage      *self,
	CraftVoyageFault  fault
);

void
craft_voyage_force(
	CraftVoyage      *self,
	CraftVoyageFault  fault
);

const gchar *
craft_voyage_fault_to_string(
	CraftVoyageFault fault
);

gboolean
craft_voyage_check(
	CraftVoyage *self
);

G_END_DECLS

#endif /* CRAFT_VOYAGE_H */
