/* craft-guide.h - the guided first hours (0.71): a world mode's list of
 * steps for new players, from data/guides/
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_GUIDE_H
#define CRAFT_GUIDE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CraftGuideGoal:
 * @CRAFT_GUIDE_GOAL_HAVE: carry the items (worn ones count)
 * @CRAFT_GUIDE_GOAL_CRAFT: make them in a crafting grid
 * @CRAFT_GUIDE_GOAL_PLACE: place the blocks
 * @CRAFT_GUIDE_GOAL_BREAK: break the blocks
 * @CRAFT_GUIDE_GOAL_USE: use (right-click) the blocks
 * @CRAFT_GUIDE_GOAL_CONSUME: eat, drink or apply the items
 * @CRAFT_GUIDE_GOAL_WEAR: wear one of the items (armour or gear)
 * @CRAFT_GUIDE_GOAL_SECURE: keep things in the secure container
 * @CRAFT_GUIDE_GOAL_KILL: kill mobs of the kinds
 * @CRAFT_GUIDE_GOAL_MEET: talk to (use) a mob of the kinds
 * @CRAFT_GUIDE_GOAL_REACH: stand in a settlement of the kinds
 * @CRAFT_GUIDE_GOAL_RESEARCH: have the tech tree's nodes researched
 * @CRAFT_GUIDE_GOAL_NIGHTS: live through nights
 * @CRAFT_GUIDE_GOAL_DRIVE: drive the vehicles (or `train`), blocks (0.97)
 * @CRAFT_GUIDE_GOAL_FUEL: put fuel in the vehicles (or `train`) (0.97)
 * @CRAFT_GUIDE_GOAL_CARS: have a train this long, cars (0.97)
 * @CRAFT_GUIDE_GOAL_RUN: stand near the machines while they work (0.100)
 *
 * What finishes a step.
 */
typedef enum
{
	CRAFT_GUIDE_GOAL_HAVE,
	CRAFT_GUIDE_GOAL_CRAFT,
	CRAFT_GUIDE_GOAL_PLACE,
	CRAFT_GUIDE_GOAL_BREAK,
	CRAFT_GUIDE_GOAL_USE,
	CRAFT_GUIDE_GOAL_CONSUME,
	CRAFT_GUIDE_GOAL_WEAR,
	CRAFT_GUIDE_GOAL_SECURE,
	CRAFT_GUIDE_GOAL_KILL,
	CRAFT_GUIDE_GOAL_MEET,
	CRAFT_GUIDE_GOAL_REACH,
	CRAFT_GUIDE_GOAL_RESEARCH,
	CRAFT_GUIDE_GOAL_NIGHTS,
	CRAFT_GUIDE_GOAL_DRIVE,
	CRAFT_GUIDE_GOAL_FUEL,
	CRAFT_GUIDE_GOAL_CARS,
	CRAFT_GUIDE_GOAL_RUN,
	CRAFT_GUIDE_N_GOALS
} CraftGuideGoal;

/**
 * CraftGuideStep:
 * @id: its name, unique in the guide (saved in the player's file)
 * @chapter: the chapter it is in
 * @chapter_title: that chapter's title
 * @number: its number in the chapter, from 1
 * @chapter_steps: how many steps the chapter has
 * @title: what to do, in a few words
 * @text: how; `{inventory}` and the like stand for the player's own key
 * @calm: (nullable): the text instead where no horde follows the train
 *   (0.121, `calm:`): it spoke of one in worlds made without
 * @goal: what finishes it
 * @names: (array zero-terminated=1): what the goal counts, tags expanded
 * @count: how many
 * @near: (nullable): kinds of building (a city's blueprints), or
 *   `lava_pool` or `oil_seep`, the marker leads to the nearest of (0.97)
 * @back: (nullable): a machine of the player's own the marker leads back to
 *   (0.115, `back: { refinery: gasoline_canister }`), ...
 * @back_for: (nullable): ... until they carry so many of this
 * @back_count: how many: 1 unless the file says
 * @aside: of a chapter beside the way (0.97, `aside: true`): who is further on
 *   already is not led back to it, and gets it at the end
 *
 * One step of a guide.
 */
typedef struct
{
	gchar           *id;
	gchar           *chapter;
	gchar           *chapter_title;
	guint            number;
	guint            chapter_steps;
	gchar           *title;
	gchar           *text;
	gchar           *calm;
	CraftGuideGoal   goal;
	gchar          **names;
	guint            count;
	gchar          **near;
	gchar           *back;
	gchar           *back_for;
	guint            back_count;
	gboolean         aside;
} CraftGuideStep;

/**
 * CraftGuide:
 * @name: the guide's name (its file's)
 * @steps: (element-type CraftGuideStep): every step in order
 *
 * A guide, after `extends:` is resolved.  Immutable: shared between
 * threads without a lock.
 */
typedef struct
{
	gchar     *name;
	GPtrArray *steps;
} CraftGuide;

GType
craft_guide_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_GUIDE (craft_guide_get_type())

CraftGuide *
craft_guide_load(
	const gchar *const  *dirs,
	const gchar         *name,
	GHashTable          *tags,
	GError             **error
);

CraftGuide *
craft_guide_ref(
	CraftGuide *self
);

void
craft_guide_unref(
	CraftGuide *self
);

const CraftGuideStep *
craft_guide_find(
	const CraftGuide *self,
	const gchar      *id
);

gboolean
craft_guide_near_is_far(
	const gchar *kind
);

gboolean
craft_guide_name_is_valid(
	const gchar *name
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftGuide, craft_guide_unref)

G_END_DECLS

#endif /* CRAFT_GUIDE_H */
