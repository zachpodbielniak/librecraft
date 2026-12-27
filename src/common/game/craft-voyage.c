/* craft-voyage.c - the crossing to Mars as numbers: launch windows, the
 * ship's air, power, heat and water, and what goes wrong on the way
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * It knows no world, no blocks and no players, only seconds: the server
 * ticks it while somebody is aboard and does to the crew what it says.  So
 * a whole crossing runs in a test in no time, and one with nobody aboard
 * waits by not being ticked.
 *
 * What goes wrong, and how far along, is settled by the seed when the ship
 * leaves: leaving the game and coming back does not draw again.
 */

#include "librecraft.h"

#include <math.h>
#include <string.h>

#define DAY_TICKS     (24000)
#define STORM_SECONDS (45.0)

/* shares of a store a second, for a ship of spares 1 */
#define BREATH        (1.0 / 3600.0)   /* one of the crew */
#define DRINK         (1.0 / 5400.0)
#define SCRUB         (1.0 / 240.0)    /* air made while there is power and water */
#define SCRUB_WATER   (1.0 / 3600.0)
#define LEAK_AIR      (1.0 / 90.0)
#define FIRE_AIR      (1.0 / 150.0)
#define FIRE_HULL     (1.0 / 240.0)
#define LEAK_HULL     (1.0 / 1200.0)
#define DRAW          (1.0 / 180.0)    /* what everything aboard uses */
#define CHARGE        (1.0 / 60.0)     /* what the reactor gives */
#define COOL          (1.0 / 120.0)
#define WARM          (1.0 / 60.0)

/* splitmix64: the next number of a seed's row */
static guint64
draw(
	guint64 *state
){
	guint64 z = (*state += G_GUINT64_CONSTANT(0x9e3779b97f4a7c15));

	z = (z ^ (z >> 30)) * G_GUINT64_CONSTANT(0xbf58476d1ce4e5b9);
	z = (z ^ (z >> 27)) * G_GUINT64_CONSTANT(0x94d049bb133111eb);
	return z ^ (z >> 31);
}

/**
 * craft_voyage_window:
 * @time: the world's time, ticks
 * @every_days: days from one window's opening to the next, at least 1
 * @open_days: days it stays open
 * @out_ticks: (out) (optional): ticks until it closes when open, until it
 *   opens when not
 *
 * The first window opens after @every_days, not on a new world's first day.
 *
 * Returns: whether a ship may leave for Mars now
 */
gboolean
craft_voyage_window(
	guint64  time,
	guint    every_days,
	guint    open_days,
	guint64 *out_ticks
){
	guint64 every = (guint64)MAX(every_days, 1u) * DAY_TICKS;
	guint64 open = MIN((guint64)MAX(open_days, 1u) * DAY_TICKS, every);
	guint64 in = time % every;
	gboolean is_open = time >= every && in < open;

	if (out_ticks != NULL)
		*out_ticks = is_open ? open - in : every - in;
	return is_open;
}

/**
 * craft_voyage_start:
 * @self: (out caller-allocates): the crossing to set up
 * @seed: decides what goes wrong and when
 * @length: seconds it takes, at least 10
 * @faults: how many things go wrong, at most %CRAFT_VOYAGE_MAX_FAULTS
 * @spares: how much longer than the smallest ship's its stores last, 1 to 4
 *
 * Every store full.  The faults are spread over the way, none in the first
 * or last tenth, and no kind comes twice before each has come once.
 */
void
craft_voyage_start(
	CraftVoyage *self,
	guint64      seed,
	gdouble      length,
	guint        faults,
	gdouble      spares
){
	guint8 bag[CRAFT_VOYAGE_N_FAULTS];
	guint left = 0;
	guint64 state = seed;
	guint i;

	g_return_if_fail(self != NULL);
	memset(self, 0, sizeof(*self));
	self->seed = seed;
	self->length = isfinite(length) ? MAX(length, 10.0) : 600.0;
	self->spares = isfinite(spares) ? CLAMP(spares, 1.0, 4.0) : 1.0;
	self->air = self->power = self->heat = self->water = self->hull = 1.0;
	self->n_faults = MIN(faults, (guint)CRAFT_VOYAGE_MAX_FAULTS);
	for (i = 0; i < self->n_faults; i++)
	{
		gdouble slot = self->length * 0.8 / self->n_faults;
		guint pick;

		if (left == 0)
			for (left = 0; left < CRAFT_VOYAGE_N_FAULTS; left++)
				bag[left] = (guint8)left;
		pick = (guint)(draw(&state) % left);
		self->faults[i] = bag[pick];
		bag[pick] = bag[--left];
		self->at[i] = self->length * 0.1 + slot * (i + (gdouble)(draw(&state) % 1000) / 1000.0 * 0.6);
	}
}

/**
 * craft_voyage_has:
 * @self: a crossing
 * @fault: a kind of trouble
 *
 * Returns: whether the ship has it now
 */
gboolean
craft_voyage_has(
	const CraftVoyage *self,
	CraftVoyageFault   fault
){
	g_return_val_if_fail(self != NULL && fault < CRAFT_VOYAGE_N_FAULTS, FALSE);
	return (self->active & (1u << fault)) != 0;
}

/**
 * craft_voyage_mend:
 * @self: a crossing
 * @fault: what somebody has put right
 *
 * Returns: whether there was something to mend (a storm cannot be)
 */
gboolean
craft_voyage_mend(
	CraftVoyage      *self,
	CraftVoyageFault  fault
){
	if (!craft_voyage_has(self, fault) || fault == CRAFT_VOYAGE_FAULT_STORM)
		return FALSE;
	self->active &= ~(1u << fault);
	return TRUE;
}

/**
 * craft_voyage_tick:
 * @self: a crossing
 * @dt: seconds passed, at most 1
 * @crew: how many breathe aboard
 * @out_began: (out) (optional): a bit for each fault that began just now
 *
 * The stores run down, the machines make them up while they have power, and
 * the ship goes on.  An empty store harms the crew, which is the caller's to
 * do; only a hull at nothing ends the crossing.
 *
 * Once there, nothing new goes wrong and nobody uses the stores up: they
 * wait for a window, maybe for days.  What is broken stays so until it is
 * mended, and then the stores recover.
 *
 * Returns: how it stands
 */
CraftVoyageState
craft_voyage_tick(
	CraftVoyage *self,
	gdouble      dt,
	guint        crew,
	guint       *out_began
){
	gdouble per;
	gboolean live;
	gboolean orbit;
	guint began = 0;

	g_return_val_if_fail(self != NULL, CRAFT_VOYAGE_LOST);
	if (out_began != NULL)
		*out_began = 0;
	if (self->hull <= 0.0)
		return CRAFT_VOYAGE_LOST;
	orbit = self->done >= self->length;
	dt = isfinite(dt) ? CLAMP(dt, 0.0, 1.0) : 0.0;
	per = dt / self->spares;

	/* 1. what is due goes wrong; one already on is not made worse */
	while (!orbit && self->next < self->n_faults && self->at[self->next] <= self->done)
	{
		guint bit = 1u << self->faults[self->next++];

		if (bit == 1u << CRAFT_VOYAGE_FAULT_STORM)
			self->storm_left = STORM_SECONDS;
		began |= bit & ~self->active;
		self->active |= bit;
	}
	if (self->storm_left > 0.0 && (self->storm_left -= dt) <= 0.0)
	{
		self->storm_left = 0.0;
		self->active &= ~(1u << CRAFT_VOYAGE_FAULT_STORM);
	}

	/* 2. power first: the rest hangs on it */
	if (!craft_voyage_has(self, CRAFT_VOYAGE_FAULT_REACTOR))
		self->power += CHARGE * per;
	self->power = CLAMP(self->power - DRAW * per, 0.0, 1.0);
	live = self->power > 0.0;

	/* 3. air, water and heat */
	if (!orbit)
	{
		self->air -= BREATH * crew * per;
		self->water -= DRINK * crew * per;
	}
	if (craft_voyage_has(self, CRAFT_VOYAGE_FAULT_LEAK))
	{
		self->air -= LEAK_AIR * per;
		self->hull -= LEAK_HULL * per;
	}
	if (craft_voyage_has(self, CRAFT_VOYAGE_FAULT_FIRE))
	{
		self->air -= FIRE_AIR * per;
		self->hull -= FIRE_HULL * per;
		/* it goes out by itself when it has nothing left to burn in */
		if (self->air <= 0.0)
			self->active &= ~(1u << CRAFT_VOYAGE_FAULT_FIRE);
	}
	if (live && (orbit || self->water > 0.0) && self->air < 1.0)
	{
		self->air += SCRUB * per;
		self->water -= orbit ? 0.0 : SCRUB_WATER * per;
	}
	self->heat += (live ? WARM : -COOL) * per;
	self->air = CLAMP(self->air, 0.0, 1.0);
	self->water = CLAMP(self->water, 0.0, 1.0);
	self->heat = CLAMP(self->heat, 0.0, 1.0);
	self->hull = CLAMP(self->hull, 0.0, 1.0);

	/* 4. on the way: half as fast while off course */
	if (!orbit)
		self->done += dt * (craft_voyage_has(self, CRAFT_VOYAGE_FAULT_DRIFT) ? 0.5 : 1.0);
	/* who has arrived is on course (0.97): it went on in orbit, and the helm
	 * corrected a course nobody flew instead of giving out landers */
	if (self->done >= self->length)
		self->active &= ~(1u << CRAFT_VOYAGE_FAULT_DRIFT);
	if (out_began != NULL)
		*out_began = began & (self->active | ~(1u << CRAFT_VOYAGE_FAULT_DRIFT));
	if (self->hull <= 0.0)
		return CRAFT_VOYAGE_LOST;
	return (self->done >= self->length) ? CRAFT_VOYAGE_ARRIVED : CRAFT_VOYAGE_UNDER_WAY;
}

/**
 * craft_voyage_force:
 * @self: a crossing
 * @fault: what goes wrong at its next tick
 *
 * For tests and operators: in place of the next one due, or after the last.
 */
void
craft_voyage_force(
	CraftVoyage      *self,
	CraftVoyageFault  fault
){
	g_return_if_fail(self != NULL && fault < CRAFT_VOYAGE_N_FAULTS);
	if (self->next >= self->n_faults)
	{
		if (self->n_faults < CRAFT_VOYAGE_MAX_FAULTS)
			self->n_faults++;
		self->next = self->n_faults - 1;
	}
	self->faults[self->next] = (guint8)fault;
	self->at[self->next] = 0.0;
}

/**
 * craft_voyage_fault_to_string:
 * @fault: a kind of trouble
 *
 * Returns: its name: "leak", "reactor", "fire", "drift", "storm"
 */
const gchar *
craft_voyage_fault_to_string(
	CraftVoyageFault fault
){
	static const gchar *const names[CRAFT_VOYAGE_N_FAULTS] = { "leak", "reactor", "fire", "drift", "storm" };

	g_return_val_if_fail(fault < CRAFT_VOYAGE_N_FAULTS, "none");
	return names[fault];
}

/**
 * craft_voyage_check:
 * @self: (inout): a crossing read from a save
 *
 * Fix: CWE-1284 - a damaged or edited save gives any numbers: what can be
 * put within bounds is, and the rest is refused.
 *
 * Returns: whether it can be flown
 */
gboolean
craft_voyage_check(
	CraftVoyage *self
){
	gdouble *shares[] = { &self->air, &self->power, &self->heat, &self->water, &self->hull };
	guint i;

	if (!isfinite(self->length) || self->length < 10.0 || self->length > 86400.0 || !isfinite(self->done) || self->done < 0.0 ||
	    !isfinite(self->spares) || !isfinite(self->storm_left) || self->n_faults > CRAFT_VOYAGE_MAX_FAULTS ||
	    self->next > self->n_faults)
		return FALSE;
	for (i = 0; i < self->n_faults; i++)
		if (self->faults[i] >= CRAFT_VOYAGE_N_FAULTS || !isfinite(self->at[i]))
			return FALSE;
	for (i = 0; i < G_N_ELEMENTS(shares); i++)
	{
		if (!isfinite(*shares[i]))
			return FALSE;
		*shares[i] = CLAMP(*shares[i], 0.0, 1.0);
	}
	self->spares = CLAMP(self->spares, 1.0, 4.0);
	self->storm_left = CLAMP(self->storm_left, 0.0, STORM_SECONDS);
	self->active &= (1u << CRAFT_VOYAGE_N_FAULTS) - 1;
	return TRUE;
}
