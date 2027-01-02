/*
 * craft-brain.h: an agent that plays by itself (0.97)
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef CRAFT_BRAIN_H
#define CRAFT_BRAIN_H

#if !defined(LIBRECRAFT_CLIENT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft-client.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CraftBrainStep:
 * @CRAFT_BRAIN_STEP_NONE: nothing to do for the guide
 * @CRAFT_BRAIN_STEP_GATHER: have so many of something
 * @CRAFT_BRAIN_STEP_CRAFT: make something
 * @CRAFT_BRAIN_STEP_PLACE: set something down
 * @CRAFT_BRAIN_STEP_USE: use a block that stands somewhere
 * @CRAFT_BRAIN_STEP_SEARCH: look through containers
 * @CRAFT_BRAIN_STEP_CONSUME: eat or drink
 * @CRAFT_BRAIN_STEP_FIGHT: kill something
 * @CRAFT_BRAIN_STEP_GO: get to a place
 * @CRAFT_BRAIN_STEP_DRIVE: fuel a train or a vehicle, or drive it
 * @CRAFT_BRAIN_STEP_WAIT: let time pass
 * @CRAFT_BRAIN_STEP_STOW: put something into the secure container
 *
 * What a step of the guide asks for.
 */
typedef enum
{
	CRAFT_BRAIN_STEP_NONE,
	CRAFT_BRAIN_STEP_GATHER,
	CRAFT_BRAIN_STEP_CRAFT,
	CRAFT_BRAIN_STEP_PLACE,
	CRAFT_BRAIN_STEP_USE,
	CRAFT_BRAIN_STEP_SEARCH,
	CRAFT_BRAIN_STEP_CONSUME,
	CRAFT_BRAIN_STEP_FIGHT,
	CRAFT_BRAIN_STEP_GO,
	CRAFT_BRAIN_STEP_DRIVE,
	CRAFT_BRAIN_STEP_WAIT,
	CRAFT_BRAIN_STEP_STOW
} CraftBrainStep;

/**
 * CraftBrainRule:
 * @CRAFT_BRAIN_RULE_RESPAWN: dead
 * @CRAFT_BRAIN_RULE_FLEE: something is near and the player is nearly dead
 * @CRAFT_BRAIN_RULE_FIGHT: something is near
 * @CRAFT_BRAIN_RULE_CLOSE: a window is open that nobody needs
 * @CRAFT_BRAIN_RULE_HEAL: medicine is carried and wanted
 * @CRAFT_BRAIN_RULE_DRINK: thirsty, with something to drink
 * @CRAFT_BRAIN_RULE_EAT: hungry, with something to eat
 * @CRAFT_BRAIN_RULE_NIGHT: dark, where monsters walk: into a hole until morning
 * @CRAFT_BRAIN_RULE_FIND_FOOD: hungry, with nothing
 * @CRAFT_BRAIN_RULE_FETCH: what was lost when it died lies somewhere
 * @CRAFT_BRAIN_RULE_THINK: the guide's step is not understood yet
 * @CRAFT_BRAIN_RULE_STEP: what the guide says
 * @CRAFT_BRAIN_RULE_LOOT: a container nobody searched is near
 * @CRAFT_BRAIN_RULE_ROAM: see something else
 *
 * What the brain does next, the first that holds.
 */
typedef enum
{
	CRAFT_BRAIN_RULE_RESPAWN,
	CRAFT_BRAIN_RULE_FLEE,
	CRAFT_BRAIN_RULE_FIGHT,
	CRAFT_BRAIN_RULE_CLOSE,
	CRAFT_BRAIN_RULE_HEAL,
	CRAFT_BRAIN_RULE_DRINK,
	CRAFT_BRAIN_RULE_EAT,
	CRAFT_BRAIN_RULE_NIGHT,
	CRAFT_BRAIN_RULE_FIND_FOOD,
	CRAFT_BRAIN_RULE_FETCH,
	CRAFT_BRAIN_RULE_THINK,
	CRAFT_BRAIN_RULE_STEP,
	CRAFT_BRAIN_RULE_LOOT,
	CRAFT_BRAIN_RULE_ROAM
} CraftBrainRule;

/**
 * CraftBrainSense:
 * @dead: the player is dead
 * @window: a window is open
 * @health: 0 to 20
 * @food: 0 to 20
 * @water: 0 to 20 (20 in a mode without thirst)
 * @foe: how far the nearest enemy is, below 0 for none
 * @medicine: some is carried
 * @drink: something to drink is carried
 * @meal: something to eat is carried
 * @step: what the guide asks for
 * @understood: whether @step is known
 * @step_rests: it failed a moment ago
 * @loot: a container nobody searched is near
 * @food_rests: food was looked for in vain a moment ago
 * @night: it is dark, and nothing keeps it from digging in
 * @lost: what it dropped when it died lies within reach of a walk
 * @game: an animal is near that it has a use for
 * @unarmed: whoever is near shoots from afar, and it has no gun (0.122)
 *
 * What the table decides by.
 */
typedef struct
{
	gboolean       dead;
	gboolean       window;
	gdouble        health;
	gdouble        food;
	gdouble        water;
	gdouble        foe;
	guint          foes;
	gboolean       medicine;
	gboolean       drink;
	gboolean       meal;
	CraftBrainStep step;
	gboolean       understood;
	gboolean       step_rests;
	gboolean       loot;
	gboolean       food_rests;
	gboolean       night;
	gboolean       lost;
	gboolean       game;
	gboolean       unarmed;
} CraftBrainSense;

guint
craft_brain_second_fire(
	guint    makes,
	gdouble  burns,
	gdouble  piece,
	gboolean another
);

gboolean
craft_brain_mends(
	gboolean already,
	gdouble  health,
	gdouble  food
);

CraftBrainRule
craft_brain_decide(
	const CraftBrainSense *sense
);

/* the cracker and chemical plant beside a refinery: how many pieces (0.117) */
#define CRAFT_BRAIN_WORKS (11)

/* what is where about a refinery */
typedef enum
{
	CRAFT_BRAIN_CELL_OPEN,
	CRAFT_BRAIN_CELL_EARTH,
	CRAFT_BRAIN_CELL_SHUT,
	CRAFT_BRAIN_CELL_PIPE,
	CRAFT_BRAIN_CELL_WIRE,
	CRAFT_BRAIN_CELL_CABLE,
	CRAFT_BRAIN_CELL_FLUID,
	CRAFT_BRAIN_CELL_ENGINE,
	CRAFT_BRAIN_CELL_CRACKER,
	CRAFT_BRAIN_CELL_PLANT,
	CRAFT_BRAIN_CELL_HOLLOW
} CraftBrainCell;

gboolean
craft_brain_lay_out(
	const guint8 *cells,
	gint          size,
	gint          out[CRAFT_BRAIN_WORKS][2]
);

const CraftResearchNode *
craft_brain_study(
	CraftResearchTable *table,
	const guint8       *done,
	const gchar        *title
);

const gchar *
craft_brain_leftover(
	const gchar *const *names,
	const guint        *counts,
	guint               n_slots,
	const gchar        *wanted,
	const gchar        *read
);

gdouble
craft_brain_flees_at(
	guint foes
);

const gchar *
craft_brain_rule_to_string(
	CraftBrainRule rule
);

guint
craft_brain_next_sample(
	const guint *wants,
	const guint *inside,
	const guint *held,
	guint        n,
	guint        from
);

CraftBrainStep
craft_brain_read_step(
	const gchar *title,
	const gchar *text
);

GPtrArray *
craft_brain_named_in(
	const gchar         *text,
	const gchar * const *names,
	guint                most
);

const gchar *
craft_brain_titled(
	const gchar         *title,
	const gchar * const *names
);

const gchar *
craft_brain_meant(
	const gchar         *title,
	const gchar         *text,
	const gchar * const *names
);

/**
 * CraftBrainWay:
 * @to: where it goes
 * @best: how near it has been
 * @round: how often it has gone round something
 * @legs: how many legs of this round are left
 *
 * A long way on foot, and what is in the way of it.
 */
typedef struct
{
	gdouble to[2];
	gdouble best;
	guint   round;
	guint   legs;
} CraftBrainWay;

gboolean
craft_brain_way_on(
	CraftBrainWay *way,
	const gdouble  from[2],
	const gdouble  to[2],
	gdouble        next[2]
);

const gchar *
craft_brain_easiest(
	CraftRecipeIndex *index,
	GPtrArray        *names,
	GHashTable       *have
);

G_END_DECLS

#endif /* CRAFT_BRAIN_H */
