/* craft-town-life.h - who lives in a settlement, and their day (0.77)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_TOWN_LIFE_H
#define CRAFT_TOWN_LIFE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CraftTownJob:
 * @CRAFT_TOWN_JOB_NONE: no work (the old, the young, the idle)
 * @CRAFT_TOWN_JOB_SHOPKEEPER: behind a shop's counter
 * @CRAFT_TOWN_JOB_FARMER: in the fields and the barn
 * @CRAFT_TOWN_JOB_GUARD: on the streets and at the police station, by day or night
 * @CRAFT_TOWN_JOB_MECHANIC: at a garage or a gas station
 * @CRAFT_TOWN_JOB_DOCTOR: at the hospital
 * @CRAFT_TOWN_JOB_BARTENDER: at a restaurant, noon to midnight
 * @CRAFT_TOWN_JOB_BUILDER: about the town, mending it
 * @CRAFT_TOWN_JOB_DRIVER: at the warehouse
 * @CRAFT_TOWN_JOB_CLERK: at an office
 *
 * What a resident does for a living.
 */
typedef enum
{
	CRAFT_TOWN_JOB_NONE,
	CRAFT_TOWN_JOB_SHOPKEEPER,
	CRAFT_TOWN_JOB_FARMER,
	CRAFT_TOWN_JOB_GUARD,
	CRAFT_TOWN_JOB_MECHANIC,
	CRAFT_TOWN_JOB_DOCTOR,
	CRAFT_TOWN_JOB_BARTENDER,
	CRAFT_TOWN_JOB_BUILDER,
	CRAFT_TOWN_JOB_DRIVER,
	CRAFT_TOWN_JOB_CLERK,
	CRAFT_TOWN_N_JOBS
} CraftTownJob;

/**
 * CraftTownDoing:
 * @CRAFT_TOWN_DOING_SLEEP: in bed at home
 * @CRAFT_TOWN_DOING_HOME: at home, awake
 * @CRAFT_TOWN_DOING_WORK: at work
 * @CRAFT_TOWN_DOING_EAT: at a restaurant (at home where there is none)
 * @CRAFT_TOWN_DOING_SHOP: at a shop
 * @CRAFT_TOWN_DOING_SQUARE: out among the others, in a park or the middle of town
 *
 * What a resident does at an hour.
 */
typedef enum
{
	CRAFT_TOWN_DOING_SLEEP,
	CRAFT_TOWN_DOING_HOME,
	CRAFT_TOWN_DOING_WORK,
	CRAFT_TOWN_DOING_EAT,
	CRAFT_TOWN_DOING_SHOP,
	CRAFT_TOWN_DOING_SQUARE
} CraftTownDoing;

/**
 * CraftTownResident:
 * @id: its number in the settlement (its index in the list), the same in
 *   every run of a world
 * @first: (transfer none): its first name
 * @last: (transfer none): its family's name
 * @family: the number its household shares
 * @home: the lot it lives in (an index into the lots)
 * @work: the lot it works in, -1 for none
 * @job: its work
 * @night: it works the night (guards)
 * @temper: 0 (meek) to 100 (quick to anger)
 * @hash: its own number, from the seed
 *
 * One who lives in a settlement.  The strings are static.
 */
typedef struct
{
	guint         id;
	const gchar  *first;
	const gchar  *last;
	guint         family;
	gint          home;
	gint          work;
	CraftTownJob  job;
	gboolean      night;
	guint         temper;
	guint32       hash;
} CraftTownResident;

const gchar *
craft_town_job_to_string(
	CraftTownJob job
);

const gchar *
craft_town_doing_to_string(
	CraftTownDoing doing
);

GArray *
craft_town_population(
	GArray *lots,
	guint   max
);

CraftTownDoing
craft_town_resident_plan(
	const CraftTownResident *self,
	guint64                  level_time,
	gboolean                 rain
);

gint
craft_town_resident_place(
	const CraftTownResident *self,
	GArray                  *lots,
	CraftTownDoing           doing,
	guint64                  level_time
);

gboolean
craft_town_job_open(
	CraftTownJob job,
	guint64      level_time
);

G_END_DECLS

#endif /* CRAFT_TOWN_LIFE_H */
