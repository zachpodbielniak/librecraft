/* craft-town-life.c - who lives in a settlement, and their day (0.77)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Both are worked out, never stored: the people from the settlement's
 * lots (craft-town.h), which come from the seed; and what each does from
 * the clock.  So a town nobody is near costs nothing, and the same person
 * is in the same bed after a restart.  The server (craft-residents.c)
 * keeps only what players changed: deaths and memories.
 */

#include "librecraft.h"

#include <string.h>

#define DAY (24000)

/* names anyone may have: who a resident looks like is up to their job */
static const gchar *const first_names[] = {
	"Alex", "Robin", "Sam", "Kit", "Jo", "Casey", "Morgan", "Riley", "Quinn", "Rowan", "Sasha", "Jules",
	"Frankie", "Charlie", "Noor", "Kim", "Ash", "Toni", "Billie", "Remy", "Devon", "Skye", "Lou", "Marley",
	"Andie", "Shay", "Jamie", "Drew", "Reese", "Avery", "Blake", "Harper", "Nico", "Mika", "Ari", "Jess",
	"Pat", "Terry", "Chris", "Dana", "Lee", "Val", "Max", "Ollie", "Bo", "Gale", "Sidney", "Leslie"
};

static const gchar *const last_names[] = {
	"Abbott", "Alvarez", "Baker", "Bauer", "Birch", "Bowen", "Cole", "Costa", "Crane", "Dahl", "Dixon", "Doyle", "Ellis",
	"Farrow", "Finch", "Flint", "Gallo", "Grant", "Hale", "Hart", "Holt", "Iverson", "Jansen", "Kemp", "Klein", "Kovac",
	"Lane", "Lund", "Marsh", "Mercer", "Moss", "Nash", "Novak", "Okafor", "Ortega", "Park", "Penn", "Pike", "Quill", "Reed",
	"Rossi", "Sato", "Shaw", "Stone", "Sutter", "Tanaka", "Thorn", "Vance", "Vega", "Voss", "Ward", "Webb", "West", "Yates"
};

/* what each kind of building needs, a line for each kind of job there */
typedef struct
{
	const gchar  *layout;
	CraftTownJob  job;
	guint         count;
} Opening;

static const Opening openings[] = {
	{ "store",       CRAFT_TOWN_JOB_SHOPKEEPER, 1 },
	{ "gun_shop",    CRAFT_TOWN_JOB_SHOPKEEPER, 1 },
	{ "strip_mall",  CRAFT_TOWN_JOB_SHOPKEEPER, 2 },
	{ "gas_station", CRAFT_TOWN_JOB_MECHANIC,   1 },
	{ "garage",      CRAFT_TOWN_JOB_MECHANIC,   1 },
	{ "hospital",    CRAFT_TOWN_JOB_DOCTOR,     2 },
	{ "restaurant",  CRAFT_TOWN_JOB_BARTENDER,  1 },
	{ "police",      CRAFT_TOWN_JOB_GUARD,      4 },
	{ "barn",        CRAFT_TOWN_JOB_FARMER,     2 },
	{ "warehouse",   CRAFT_TOWN_JOB_DRIVER,     1 },
	{ "office",      CRAFT_TOWN_JOB_CLERK,      2 },
	{ "church",      CRAFT_TOWN_JOB_BUILDER,    1 }
};

/* when each works, in ticks from sunrise (0 is six in the morning) */
typedef struct
{
	const gchar *name;
	gint         from;
	gint         to;
	gboolean     outdoors;   /* rain stops it */
} JobHours;

static const JobHours hours[CRAFT_TOWN_N_JOBS] = {
	{ "none",       0,    0,     FALSE },
	{ "shopkeeper", 2000, 12000, FALSE },
	{ "farmer",     500,  11000, TRUE },
	{ "guard",      0,    12000, FALSE },
	{ "mechanic",   2000, 12000, FALSE },
	{ "doctor",     1500, 13000, FALSE },
	{ "bartender",  5000, 17500, FALSE },
	{ "builder",    1500, 11000, TRUE },
	{ "driver",     1000, 10500, FALSE },
	{ "clerk",      3000, 11000, FALSE }
};

/* one number from two: a resident's choices, the same in every run */
static guint32
mix(
	guint32 a,
	guint32 b
){
	guint32 h = a ^ (b * 0x9e3779b1u);

	h ^= h >> 16;
	h *= 0x85ebca6bu;
	h ^= h >> 13;
	h *= 0xc2b2ae35u;
	return h ^ (h >> 16);
}

/**
 * craft_town_job_to_string:
 * @job: a job
 *
 * Returns: (transfer none): its name
 */
const gchar *
craft_town_job_to_string(
	CraftTownJob job
){
	g_return_val_if_fail((guint)job < CRAFT_TOWN_N_JOBS, "none");
	return hours[job].name;
}

/**
 * craft_town_doing_to_string:
 * @doing: what someone does
 *
 * Returns: (transfer none): its name
 */
const gchar *
craft_town_doing_to_string(
	CraftTownDoing doing
){
	static const gchar *const names[] = { "sleep", "home", "work", "eat", "shop", "square" };

	g_return_val_if_fail((guint)doing < G_N_ELEMENTS(names), "home");
	return names[doing];
}

/* the unemployed grown resident who lives nearest a lot; -1 for none */
static gint
nearest_idle(
	GArray             *people,
	GArray             *lots,
	const CraftTownLot *at
){
	gint best = -1;
	gint best_d = G_MAXINT;
	guint i;

	for (i = 0; i < people->len; i++)
	{
		const CraftTownResident *r = &g_array_index(people, CraftTownResident, i);
		const CraftTownLot *h = &g_array_index(lots, CraftTownLot, r->home);
		gint d;

		/* one in five has no work */
		if (r->job != CRAFT_TOWN_JOB_NONE || r->hash % 5u == 0)
			continue;
		d = ABS(h->door[0] - at->door[0]) + ABS(h->door[1] - at->door[1]);
		if (d < best_d)
		{
			best_d = d;
			best = (gint)i;
		}
	}
	return best;
}

/**
 * craft_town_population:
 * @lots: (element-type CraftTownLot): a settlement's lots
 *   (craft_world_generator_town_lots())
 * @max: at most this many people
 *
 * Who lives there: one to three in a house, two to six in an apartment
 * building, each household with a name of its own; then the work, every
 * shop and station taking who lives nearest.  A settlement with neither
 * police nor barn (a village) still has two guards and a farmer.
 *
 * Returns: (transfer full) (element-type CraftTownResident): the people
 */
GArray *
craft_town_population(
	GArray *lots,
	guint   max
){
	GArray *people = g_array_new(FALSE, TRUE, sizeof(CraftTownResident));
	gboolean guarded = FALSE;
	gboolean farmed = FALSE;
	guint family = 0;
	guint i;
	guint j;
	guint k;

	g_return_val_if_fail(lots != NULL, people);
	/* 1. the households */
	for (i = 0; i < lots->len && people->len < max; i++)
	{
		const CraftTownLot *l = &g_array_index(lots, CraftTownLot, i);
		gboolean house = g_strcmp0(l->layout, "house") == 0;
		guint n;

		if (!house && g_strcmp0(l->layout, "apartment") != 0)
			continue;
		/* a family of two to four; a household or two on each floor of a block */
		n = house ? 2 + mix(l->hash, 1) % 3u : (guint)MAX(2, l->floors) * 2u + mix(l->hash, 1) % 5u;
		for (j = 0; j < n && people->len < max; j++)
		{
			CraftTownResident r;

			memset(&r, 0, sizeof r);
			r.id = people->len;
			r.hash = mix(l->hash, 100 + j);
			/* a house is one family; in an apartment building, each two are */
			if (j == 0 || (!house && j % 2 == 0))
				family++;
			r.family = family;
			r.first = first_names[r.hash % G_N_ELEMENTS(first_names)];
			r.last = last_names[mix(l->hash, 200 + (house ? 0 : j / 2)) % G_N_ELEMENTS(last_names)];
			r.home = (gint)i;
			r.work = -1;
			r.temper = mix(r.hash, 3) % 101u;
			g_array_append_val(people, r);
		}
	}
	/* 2. their work */
	for (i = 0; i < lots->len; i++)
	{
		const CraftTownLot *l = &g_array_index(lots, CraftTownLot, i);

		for (k = 0; k < G_N_ELEMENTS(openings); k++)
		{
			if (g_strcmp0(l->layout, openings[k].layout) != 0)
				continue;
			guarded |= openings[k].job == CRAFT_TOWN_JOB_GUARD;
			farmed |= openings[k].job == CRAFT_TOWN_JOB_FARMER;
			for (j = 0; j < openings[k].count; j++)
			{
				gint who = nearest_idle(people, lots, l);
				CraftTownResident *r;

				if (who < 0)
					break;
				r = &g_array_index(people, CraftTownResident, who);
				r->job = openings[k].job;
				r->work = (gint)i;
				r->night = r->job == CRAFT_TOWN_JOB_GUARD && (j & 1);
			}
		}
	}
	/* 3. a village's own: they work from home */
	for (j = 0; j < 3; j++)
	{
		gint who = -1;

		if (lots->len == 0 || (j < 2 && guarded) || (j == 2 && farmed))
			continue;
		who = nearest_idle(people, lots, &g_array_index(lots, CraftTownLot, (lots->len / 3) * j));
		if (who >= 0)
		{
			CraftTownResident *r = &g_array_index(people, CraftTownResident, who);

			r->job = (j < 2) ? CRAFT_TOWN_JOB_GUARD : CRAFT_TOWN_JOB_FARMER;
			r->night = j == 1;
		}
	}
	return people;
}

/* a time of day within [from, to), which may pass midnight */
static gboolean
within(
	gint t,
	gint from,
	gint to
){
	from = ((from % DAY) + DAY) % DAY;
	to = ((to % DAY) + DAY) % DAY;
	return (from <= to) ? (t >= from && t < to) : (t >= from || t < to);
}

/**
 * craft_town_resident_plan:
 * @self: a resident
 * @level_time: the world's time in ticks (a day is 24000, from sunrise)
 * @rain: it rains there
 *
 * What someone does at a time: work, a meal at noon, an evening out or at
 * the shops, home, and bed.  Everyone keeps slightly different hours, so
 * the streets fill and empty by degrees.
 *
 * Returns: what they do
 */
CraftTownDoing
craft_town_resident_plan(
	const CraftTownResident *self,
	guint64                  level_time,
	gboolean                 rain
){
	const JobHours *h;
	gint t;
	gint shift;
	gint from;
	gint to;
	guint32 today;

	g_return_val_if_fail(self != NULL, CRAFT_TOWN_DOING_HOME);
	h = &hours[self->job];
	/* early or late by up to half an hour */
	shift = (gint)(self->hash % 1001u) - 500;
	t = ((gint)(level_time % DAY) + shift + DAY) % DAY;
	today = mix(self->hash, (guint32)(level_time / DAY));
	from = h->from;
	to = h->to;
	if (self->night)
	{
		from = 12000;
		to = DAY;
	}

	/* 1. work, with a meal in the middle of the day */
	if (self->job != CRAFT_TOWN_JOB_NONE && within(t, from, to == DAY ? DAY - 1 : to))
	{
		/* those who serve or watch eat where they stand */
		if (!self->night && t >= 6000 && t < 7000 && self->job != CRAFT_TOWN_JOB_BARTENDER && self->job != CRAFT_TOWN_JOB_GUARD &&
		    self->job != CRAFT_TOWN_JOB_SHOPKEEPER && self->job != CRAFT_TOWN_JOB_DOCTOR)
			return CRAFT_TOWN_DOING_EAT;
		return (rain && h->outdoors) ? CRAFT_TOWN_DOING_HOME : CRAFT_TOWN_DOING_WORK;
	}
	/* 2. bed: eight hours, by day for who works the night */
	if (self->night ? within(t, 500, 8500) : within(t, MAX(15500, to + 500), DAY - 500))
		return CRAFT_TOWN_DOING_SLEEP;
	/* 3. the rest of the day: out, by a choice made afresh for each part of it */
	switch (mix(today, (guint32)(t / 2000)) % 5u)
	{
	case 0:
		return CRAFT_TOWN_DOING_HOME;
	case 1:
		/* the shops shut at dusk */
		return craft_town_job_open(CRAFT_TOWN_JOB_SHOPKEEPER, (guint64)t) ? CRAFT_TOWN_DOING_SHOP : CRAFT_TOWN_DOING_EAT;
	case 2:
		return craft_town_job_open(CRAFT_TOWN_JOB_BARTENDER, (guint64)t) ? CRAFT_TOWN_DOING_EAT : CRAFT_TOWN_DOING_HOME;
	default:
		return (rain || t > 14500) ? CRAFT_TOWN_DOING_HOME : CRAFT_TOWN_DOING_SQUARE;
	}
}

/**
 * craft_town_job_open:
 * @job: a job
 * @level_time: the world's time in ticks
 *
 * Returns: whether who does @job is at it then (a shop's hours)
 */
gboolean
craft_town_job_open(
	CraftTownJob job,
	guint64      level_time
){
	gint t = (gint)(level_time % DAY);

	g_return_val_if_fail((guint)job < CRAFT_TOWN_N_JOBS, FALSE);
	/* someone is always on guard */
	return job == CRAFT_TOWN_JOB_GUARD || (t >= hours[job].from && t < hours[job].to);
}

/* does a lot serve for something? */
static gboolean
lot_serves(
	const CraftTownLot *l,
	CraftTownDoing      doing
){
	if (doing == CRAFT_TOWN_DOING_EAT)
		return g_strcmp0(l->layout, "restaurant") == 0;
	if (doing == CRAFT_TOWN_DOING_SHOP)
		return g_strcmp0(l->layout, "store") == 0 || g_strcmp0(l->layout, "strip_mall") == 0 || g_strcmp0(l->layout, "gun_shop") == 0;
	return g_strcmp0(l->layout, "park") == 0 || g_strcmp0(l->layout, "plaza") == 0;
}

/**
 * craft_town_resident_place:
 * @self: a resident
 * @lots: (element-type CraftTownLot): the settlement's lots
 * @doing: what they do
 * @level_time: the world's time in ticks
 *
 * Where they do it: home, work, or one of the three nearest places to
 * home that serve, another each day.
 *
 * Returns: a lot's index; their home where the settlement has no such
 *   place, -1 for the middle of town (nowhere to meet but the streets)
 */
gint
craft_town_resident_place(
	const CraftTownResident *self,
	GArray                  *lots,
	CraftTownDoing           doing,
	guint64                  level_time
){
	const CraftTownLot *home;
	gint near[3] = { -1, -1, -1 };
	gint dist[3] = { G_MAXINT, G_MAXINT, G_MAXINT };
	guint n = 0;
	guint i;

	g_return_val_if_fail(self != NULL && lots != NULL && (guint)self->home < lots->len, -1);
	if (doing == CRAFT_TOWN_DOING_SLEEP || doing == CRAFT_TOWN_DOING_HOME)
		return self->home;
	if (doing == CRAFT_TOWN_DOING_WORK)
		return (self->work >= 0) ? self->work : self->home;
	home = &g_array_index(lots, CraftTownLot, self->home);
	for (i = 0; i < lots->len; i++)
	{
		const CraftTownLot *l = &g_array_index(lots, CraftTownLot, i);
		gint d;
		gint k;

		if (!lot_serves(l, doing))
			continue;
		d = ABS(l->door[0] - home->door[0]) + ABS(l->door[1] - home->door[1]);
		/* insert into the three nearest */
		for (k = 2; k >= 0 && d < dist[k]; k--)
			if (k < 2)
			{
				dist[k + 1] = dist[k];
				near[k + 1] = near[k];
			}
		if (k < 2)
		{
			dist[k + 1] = d;
			near[k + 1] = (gint)i;
			n = MIN(n + 1, 3u);
		}
	}
	if (n == 0)
		return (doing == CRAFT_TOWN_DOING_SQUARE) ? -1 : self->home;
	return near[mix(self->hash, (guint32)(level_time / DAY)) % n];
}
