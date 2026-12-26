/*
 * craft-territory.c — who holds which part of a town (0.77)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A world mode's `territory:` says in which kinds of town the factions
 * hold ground.  Such a town is cut into districts (a village is one, a
 * town two by two, a metro three by three), each held by one faction,
 * drawn from the seed at first and saved once it is known:
 *
 *   patrol   a few of the holder's people walk its streets while a player
 *            is near.  Killed to the last, they are back the next day; but
 *            in a town that belongs to someone (`home`) that frees the
 *            district.
 *   fight    every `days` days another faction comes for it.  With a player
 *            near, that is a real fight: attackers come in from the edge,
 *            and it changes hands when the last defender falls first.
 *            With nobody near, or when nobody stayed to see the end, a
 *            throw of the dice decides.
 *
 * A district with a player's claim or hideout in it is never fought over.
 *
 * Threads: any region's; the districts are under the territory's lock,
 * which is never held while people are spawned or players written to.
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>

/* how far from a player a district comes alive */
#define NEWCOMERS     (96.0)    /* no patrols or fights this near the world's spawn */
#define NEAR          (56.0)
/* nobody appears nearer to a player than this */
#define OUT_OF_SIGHT  (22.0)
/* the most days made up for at once */
#define CATCH_UP      (40)
/* of a hundred attacks nobody sees, how many succeed; and of those by the town's own people */
#define UNSEEN_WINS   (35)
#define UNSEEN_HOME   (60)
/* people in a region past which nobody more is added */
#define CROWD         (70)

typedef struct
{
	gint64       key;
	gint         town[2];
	gint         centre[2];
	gint         half;       /* half a side */
	gint         ground;
	gint         ix;         /* its place in the town, from the north-west */
	gint         iz;
	gint         n;          /* districts along a side */
	const gchar *holder;     /* (interned) a faction */
	guint64      day;        /* the last day made up for */
	const gchar *rival;      /* (interned) (nullable) who comes for it today */
	gboolean     fighting;   /* and is here */
	guint64      until;      /* the level time the fight is over by */
	gint         def;        /* holders about */
	gint         att;        /* attackers about */
	guint64      patrol_day; /* the day after its patrol last set out */
} District;

typedef struct
{
	const gchar *holder;
	guint64      day;
} Kept;

struct _CraftTerritory
{
	GMutex      lock;
	GHashTable *districts;   /* gint64 centre → District */
	GHashTable *kept;        /* gint64 centre → Kept: as saved */
	gboolean    on;          /* server.gameplay.territory */
};

static gint64
key_of(
	gint x,
	gint z
){
	return ((gint64)x << 32) | (guint32)z;
}

/* a throw that is always the same for a place and a day */
static guint32
roll(
	CraftServer *self,
	gint64       key,
	guint64      day,
	guint32      salt
){
	guint64 h = (guint64)key * G_GUINT64_CONSTANT(0x9e3779b97f4a7c15) ^ (guint64)self->level->seed * G_GUINT64_CONSTANT(0xc2b2ae3d27d4eb4f);

	h ^= (day + 1) * G_GUINT64_CONSTANT(0xd6e8feb86659fd93) + salt;
	h ^= h >> 32;
	h *= G_GUINT64_CONSTANT(0xd6e8feb86659fd93);
	h ^= h >> 29;
	return (guint32)(h >> 16);
}

static const CraftWorldModeSettings *
rules_of(
	CraftServer *self
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);

	if (self->territory == NULL || !self->territory->on || self->people == NULL || self->generator == NULL || ms == NULL ||
	    ms->territory_holders == NULL || ms->territory_holders[0] == NULL || craft_world_generator_city_cell(self->generator) == 0)
		return NULL;
	return ms;
}

/* what sort of person a faction sends */
static const gchar *
kind_of(
	const CraftWorldModeSettings *ms,
	const gchar                  *faction
){
	guint i;

	for (i = 0; ms->territory_holders[i] != NULL; i++)
		if (g_strcmp0(ms->territory_holders[i], faction) == 0)
			return ms->territory_kinds[i];
	return NULL;
}

/* one of the holders that is not @but (NULL: any); NULL for none */
static const gchar *
other_than(
	const CraftWorldModeSettings *ms,
	const gchar                  *but,
	guint32                       r
){
	guint n = 0;
	guint i;

	for (i = 0; ms->territory_holders[i] != NULL; i++)
		n += g_strcmp0(ms->territory_holders[i], but) != 0;
	if (n == 0)
		return NULL;
	r %= n;
	for (i = 0; ms->territory_holders[i] != NULL; i++)
		if (g_strcmp0(ms->territory_holders[i], but) != 0 && r-- == 0)
			return g_intern_string(ms->territory_holders[i]);
	return NULL;
}

/* Is it where everyone first sets foot, or wakes with no bed?  Whoever holds
 * it on the map, it is left in peace: a hostile patrol there killed people
 * within seconds of joining, over and over. */
static gboolean
is_doorstep(
	CraftServer    *self,
	const District *d
){
	return fabs(self->level->spawn[0] - d->centre[0]) - d->half < NEWCOMERS &&
	       fabs(self->level->spawn[2] - d->centre[1]) - d->half < NEWCOMERS;
}

/**
 * craft_territory_by_the_door: (skip)
 * @self: the server
 * @x: block X
 * @z: block Z
 *
 * Returns: whether a place is by the world's spawn, where nobody armed is
 *   to appear (0.97)
 */
gboolean
craft_territory_by_the_door(
	CraftServer *self,
	gdouble      x,
	gdouble      z
){
	return fabs(self->level->spawn[0] - x) < NEWCOMERS && fabs(self->level->spawn[2] - z) < NEWCOMERS;
}

/* has a player made any of it their own? */
static gboolean
is_owned(
	CraftServer    *self,
	const District *d
){
	CraftClaimSet *claims = craft_claims_get(self);
	gboolean owned = claims != NULL && craft_claim_set_overlaps(claims, d->centre[0] - d->half, d->centre[1] - d->half,
	                                                           d->centre[0] + d->half, d->centre[1] + d->half, 0) != NULL;

	if (claims != NULL)
		craft_claim_set_unref(claims);
	return owned || is_doorstep(self, d) || craft_hideout_in_area(self, d->centre[0], d->centre[1], d->half);
}

/* ticks a fight goes on at most: then whoever has more left has it */
#define FIGHT_TICKS   (20 * 150)

/* how often this side wins a fight nobody sees */
static guint
odds_of(
	const CraftWorldModeSettings *ms,
	const gchar                  *side
){
	return (g_strcmp0(side, ms->territory_home) == 0) ? UNSEEN_HOME : UNSEEN_WINS;
}

/* the middle of a town that belongs to someone: too well held to be fought over */
static gboolean
is_heart(
	const CraftWorldModeSettings *ms,
	const District               *d
){
	return ms->territory_home != NULL && g_strcmp0(d->holder, ms->territory_home) == 0 && d->n == 3 && d->ix == 1 && d->iz == 1;
}

/* (lock) the days since it was last looked at */
static void
catch_up(
	CraftServer                  *self,
	const CraftWorldModeSettings *ms,
	District                     *d,
	gboolean                      owned
){
	guint64 today = craft_server_get_level_time(self) / 24000;
	guint every = MAX(1u, (guint)ms->territory_days);
	guint64 day;

	/* (a world whose time went back) */
	if (today < d->day)
		d->day = today;
	if (today == d->day)
		return;
	/* a fight nobody saw the end of */
	if (d->rival != NULL)
	{
		if (!owned && roll(self, d->key, d->day, 3) % 100 < odds_of(ms, d->rival))
			d->holder = d->rival;
		d->rival = NULL;
		d->fighting = FALSE;
	}
	for (day = MAX(d->day + 1, today > CATCH_UP ? today - CATCH_UP : 0); day <= today && !owned; day++)
	{
		const gchar *rival;

		if ((day + roll(self, d->key, 0, 1)) % every != 0)
			continue;
		/* its own people come for a district they lost; else anyone may */
		rival = (ms->territory_home != NULL && g_strcmp0(d->holder, ms->territory_home) != 0)
		        ? g_intern_string(ms->territory_home) : other_than(ms, d->holder, roll(self, d->key, day, 2));
		if (rival == NULL)
			continue;
		if (day == today)
			d->rival = rival;
		else if (roll(self, d->key, day, 3) % 100 < odds_of(ms, rival))
			d->holder = rival;
	}
	d->day = today;
}

/* (lock) the same, for a district nobody need be near */
static void
bring_up(
	CraftServer                  *self,
	const CraftWorldModeSettings *ms,
	District                     *d
){
	if (craft_server_get_level_time(self) / 24000 != d->day)
		catch_up(self, ms, d, is_owned(self, d) || is_heart(ms, d));
}

/* (lock) district @ix, @iz of a town */
static District *
district(
	CraftServer                  *self,
	const CraftWorldModeSettings *ms,
	gint                          cx,
	gint                          cz,
	gint                          half,
	gint                          ground,
	gint                          n,
	gint                          ix,
	gint                          iz
){
	CraftTerritory *t = self->territory;
	gint side = MAX(1, half / n);
	gint x = cx - half + side + ix * 2 * half / n;
	gint z = cz - half + side + iz * 2 * half / n;
	gint64 key = key_of(x, z);
	District *d = g_hash_table_lookup(t->districts, &key);
	Kept *kept;

	if (d != NULL)
		return d;
	d = g_new0(District, 1);
	d->key = key;
	d->town[0] = cx;
	d->town[1] = cz;
	d->centre[0] = x;
	d->centre[1] = z;
	d->half = side;
	d->ground = ground;
	d->ix = ix;
	d->iz = iz;
	d->n = n;
	kept = g_hash_table_lookup(t->kept, &key);
	if (kept != NULL && kind_of(ms, kept->holder) != NULL)
	{
		d->holder = kept->holder;
		d->day = kept->day;
	}
	else
	{
		/* a town of someone's: theirs, but for a few; the middle always */
		gboolean middle = n == 1 || (n == 3 && ix == 1 && iz == 1);

		if (ms->territory_home != NULL && (middle || roll(self, key, 0, 4) % 1000 >= (guint)(ms->territory_share * 1000.0)))
			d->holder = g_intern_string(ms->territory_home);
		else
			d->holder = other_than(ms, ms->territory_home, roll(self, key, 0, 5));
		d->day = craft_server_get_level_time(self) / 24000;
	}
	g_hash_table_insert(t->districts, g_memdup2(&key, sizeof key), d);
	return d;
}

/* the town at a place, and how many districts it is wide; 0: none here */
static gint
town_here(
	CraftServer                  *self,
	const CraftWorldModeSettings *ms,
	gint                          x,
	gint                          z,
	gint                         *cx,
	gint                         *cz,
	gint                         *half,
	gint                         *ground
){
	const gchar *cls;

	*half = 0;
	cls = craft_world_generator_settlement(self->generator, x, z, cx, cz, half, ground, NULL);
	if (cls == NULL || *half <= 0 || ms->territory_classes == NULL || !g_strv_contains((const gchar *const *)ms->territory_classes, cls))
		return 0;
	return g_strcmp0(cls, "metro") == 0 ? 3 : g_strcmp0(cls, "town") == 0 ? 2 : 1;
}

/* where in its town: "north-east", "middle" */
static const gchar *
part_of(
	const District *d
){
	static const gchar *const three[9] = { "north-west", "north", "north-east", "west", "middle", "east", "south-west", "south", "south-east" };

	if (d->n == 1)
		return "whole";
	return (d->n == 2) ? three[d->iz * 6 + d->ix * 2] : three[d->iz * 3 + d->ix];
}

/* tells everyone in the region who is in or near the town */
static void
tell_town(
	CraftTickRegion *region,
	const gint      *town,
	gint             reach,
	const gchar     *text
){
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (MAX(fabs(s->pos[0] - town[0]), fabs(s->pos[2] - town[1])) <= reach)
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
	}
}

/* (lock) the attackers have it: they are its patrol now.  What to tell the town */
static gchar *
take(
	CraftServer *self,
	District    *d
){
	const gchar *was = d->holder;

	d->holder = d->rival;
	d->def = d->att;
	d->att = 0;
	d->rival = NULL;
	d->fighting = FALSE;
	return g_strdup_printf("The %s have taken this ground from the %s.", craft_people_faction_label(self, d->holder),
	                       craft_people_faction_label(self, was));
}

/* (lock) the attackers are beaten: not again today */
static gchar *
drive_off(
	CraftServer *self,
	District    *d
){
	gchar *line = g_strdup_printf("The %s have been driven off.", craft_people_faction_label(self, d->rival));

	d->att = 0;
	d->rival = NULL;
	d->fighting = FALSE;
	return line;
}

/*
 * send_out:
 *
 * Puts up to @count people of @kind on a district's streets, out of every
 * player's sight.  @edge: attackers, a little way from one of those who
 * hold it, whom they make for.
 *
 * Returns: how many
 */
static gint
send_out(
	CraftServer     *self,
	CraftTickRegion *region,
	const District  *d,
	const gchar     *kind,
	gint             count,
	gboolean         edge
){
	gdouble aim[2] = { d->centre[0], d->centre[1] };
	gint n = 0;
	gint tries;
	guint k;

	/* attackers make for whoever holds it */
	for (k = 0; edge && k < region->entities->len; k++)
	{
		CraftEntity *o = g_ptr_array_index(region->entities, k);
		gdouble at[3];

		if (!CRAFT_IS_HUMAN(o) || craft_human_get_district(CRAFT_HUMAN(o)) != d->key || craft_entity_is_removed(o))
			continue;
		craft_entity_get_position(o, at);
		aim[0] = at[0];
		aim[1] = at[2];
		break;
	}
	for (tries = 0; tries < count * 60 && n < count; tries++)
	{
		gint x = d->centre[0] + g_random_int_range(-d->half, d->half + 1);
		gint z = d->centre[1] + g_random_int_range(-d->half, d->half + 1);
		g_autofree gchar *what = NULL;
		g_autoptr(CraftEntity) e = NULL;
		gdouble post[3];
		gboolean seen = FALSE;
		guint i;

		/* from a little way off, but no further than they can fight across */
		if (edge && (hypot(x - aim[0], z - aim[1]) < 14.0 || hypot(x - aim[0], z - aim[1]) > 34.0))
			continue;
		if (!lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, (d->ground + 1) >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT))
			continue;
		for (i = 0; i < region->sessions->len && !seen; i++)
		{
			CraftSession *s = g_ptr_array_index(region->sessions, i);

			seen = hypot(s->pos[0] - x, s->pos[2] - z) < OUT_OF_SIGHT;
		}
		if (seen)
			continue;
		what = craft_world_generator_city_at(self->generator, x, z);
		if (what == NULL || !g_str_has_suffix(what, " street") ||
		    lrg_voxel_world_get_voxel(region->world, x, d->ground + 1, z) != LRG_VOXEL_AIR ||
		    lrg_voxel_world_get_voxel(region->world, x, d->ground + 2, z) != LRG_VOXEL_AIR)
			continue;
		/* a patrol keeps where it is; attackers make for the middle */
		post[0] = edge ? aim[0] : x + 0.5;
		post[1] = d->ground + 1.0;
		post[2] = edge ? aim[1] : z + 0.5;
		e = craft_human_new(kind);
		craft_human_set_district(CRAFT_HUMAN(e), d->key, post);
		craft_entity_set_position(e, x + 0.5, d->ground + 1.0, z + 0.5);
		craft_region_spawn(self, region, e);
		n++;
	}
	return n;
}

/* one district near a player: its patrol, and today's fight */
static void
district_tick(
	CraftServer                  *self,
	CraftTickRegion              *region,
	const CraftWorldModeSettings *ms,
	District                     *d,
	guint                         people
){
	CraftTerritory *t = self->territory;
	guint64 now = craft_server_get_level_time(self);
	guint64 hour = now % 24000;
	gboolean owned = is_owned(self, d);
	gint squad = MAX(1, (gint)ms->territory_squad);
	const gchar *patrol = NULL;
	const gchar *attack = NULL;
	District was;
	gint n;

	/* 1. what is due */
	g_mutex_lock(&t->lock);
	owned = owned || is_heart(ms, d);
	catch_up(self, ms, d, owned);
	if (owned && !d->fighting)
		d->rival = NULL;
	if (people < CROWD && d->def <= 0 && d->patrol_day != now / 24000 + 1 && !d->fighting &&
	    (g_strcmp0(d->holder, ms->territory_home) == 0 || !is_doorstep(self, d)))
	{
		/* (marked first: another region may look at the same district) */
		d->patrol_day = now / 24000 + 1;
		patrol = kind_of(ms, d->holder);
	}
	else if (people < CROWD && d->rival != NULL && !d->fighting && d->def > 0 && hour >= 1500 && hour < 18000)
	{
		d->fighting = TRUE;
		d->until = now + FIGHT_TICKS;
		attack = kind_of(ms, d->rival);
	}
	else if (d->fighting && now > d->until)
	{
		/* neither can get at the other */
		g_autofree gchar *line = (d->att > d->def) ? take(self, d) : drive_off(self, d);

		was = *d;
		g_mutex_unlock(&t->lock);
		tell_town(region, was.town, was.half * was.n + 64, line);
		return;
	}
	was = *d;
	g_mutex_unlock(&t->lock);

	/* 2. a patrol; where the town's own people guard it, a small one */
	if (patrol != NULL)
	{
		n = send_out(self, region, &was, patrol, (g_strcmp0(was.holder, ms->territory_home) == 0) ? MAX(1, squad / 2) : squad, FALSE);
		g_mutex_lock(&t->lock);
		d->def += n;
		if (n == 0)
			d->patrol_day = 0;
		g_mutex_unlock(&t->lock);
	}
	/* 3. an attack */
	if (attack != NULL)
	{
		n = send_out(self, region, &was, attack, squad + 1, TRUE);
		g_mutex_lock(&t->lock);
		d->att += n;
		if (n == 0)
			d->fighting = FALSE;
		g_mutex_unlock(&t->lock);
		if (n > 0)
		{
			g_autofree gchar *line = (was.n == 1)
				? g_strdup_printf("The %s are attacking the %s here!", craft_people_faction_label(self, was.rival), craft_people_faction_label(self, was.holder))
				: g_strdup_printf("The %s are attacking the %s in the %s of town!", craft_people_faction_label(self, was.rival),
				                  craft_people_faction_label(self, was.holder), part_of(&was));

			tell_town(region, was.town, was.half * was.n + 64, line);
		}
	}
}

/**
 * craft_territory_region_tick: (skip)
 * @self: the server
 * @region: a region (its thread), once a second
 */
void
craft_territory_region_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	const CraftWorldModeSettings *ms = rules_of(self);
	guint people = 0;
	guint i;

	if (ms == NULL || self->level->difficulty == CRAFT_DIFFICULTY_PEACEFUL)
		return;
	for (i = 0; i < region->entities->len; i++)
		people += CRAFT_IS_HUMAN(g_ptr_array_index(region->entities, i));
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		const gchar *ground_of = NULL;
		g_autofree gchar *crossed = NULL;
		gint cx;
		gint cz;
		gint half;
		gint ground;
		gint n;
		gint ix;
		gint iz;

		if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
			continue;
		n = town_here(self, ms, (gint)floor(s->pos[0]), (gint)floor(s->pos[2]), &cx, &cz, &half, &ground);
		for (iz = 0; iz < n; iz++)
			for (ix = 0; ix < n; ix++)
			{
				District *d;
				gdouble dx;
				gdouble dz;

				/* (a district is never freed while the server runs) */
				g_mutex_lock(&self->territory->lock);
				d = district(self, ms, cx, cz, half, ground, n, ix, iz);
				g_mutex_unlock(&self->territory->lock);
				dx = fabs(s->pos[0] - d->centre[0]) - d->half;
				dz = fabs(s->pos[2] - d->centre[1]) - d->half;
				if (MAX(dx, dz) > NEAR)
					continue;
				district_tick(self, region, ms, d, people);
				if (dx <= 0.0 && dz <= 0.0 && !is_doorstep(self, d))
				{
					g_mutex_lock(&self->territory->lock);
					ground_of = d->holder;
					g_mutex_unlock(&self->territory->lock);
				}
			}
		/* whose ground one walks onto */
		crossed = g_strdup_printf("You are on ground held by the %s.", craft_people_faction_label(self, ground_of));
		if (ground_of != NULL && ground_of != s->ground_of && (s->ground_of != NULL || g_strcmp0(ground_of, ms->territory_home) != 0))
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", crossed));
		s->ground_of = ground_of;
	}
}

/**
 * craft_territory_lost: (skip)
 * @self: the server
 * @region: the region it happened in
 * @key: the district of someone who is no longer about
 * @faction: (nullable): their faction
 * @killed: killed, not merely gone home as nobody is near
 * @killer: (nullable): the player who did it
 */
void
craft_territory_lost(
	CraftServer     *self,
	CraftTickRegion *region,
	gint64           key,
	const gchar     *faction,
	gboolean         killed,
	CraftSession    *killer
){
	const CraftWorldModeSettings *ms = rules_of(self);
	g_autofree gchar *line = NULL;
	const gchar *label = craft_people_faction_label(self, faction);
	District *d;
	gint town[2] = { 0, 0 };
	gint reach = 0;

	if (ms == NULL)
		return;
	g_mutex_lock(&self->territory->lock);
	d = g_hash_table_lookup(self->territory->districts, &key);
	if (d == NULL)
	{
		g_mutex_unlock(&self->territory->lock);
		return;
	}
	town[0] = d->town[0];
	town[1] = d->town[1];
	reach = d->half * d->n + 64;
	if (d->fighting && g_strcmp0(faction, d->rival) == 0)
	{
		d->att = MAX(0, d->att - 1);
		if (d->att == 0)
		{
			d->fighting = FALSE;
			/* beaten: not again today.  (gone as nobody is near: the dice, tomorrow) */
			if (killed)
				line = drive_off(self, d);
		}
	}
	else if (g_strcmp0(faction, d->holder) == 0)
	{
		d->def = MAX(0, d->def - 1);
		if (d->def == 0 && !killed)
			d->patrol_day = 0;
		else if (d->def == 0 && d->fighting && d->att > 0)
			line = take(self, d);
		else if (d->def == 0 && killer != NULL && ms->territory_home != NULL && g_strcmp0(d->holder, ms->territory_home) != 0)
		{
			/* freed: its own people are back at once */
			d->holder = g_intern_string(ms->territory_home);
			d->patrol_day = 0;
			d->rival = NULL;
			line = g_strdup_printf("%s has freed this ground of the %s. The %s will remember it.", killer->name, label,
			                       craft_people_faction_label(self, d->holder));
		}
	}
	g_mutex_unlock(&self->territory->lock);
	if (line != NULL && region != NULL)
		tell_town(region, town, reach, line);
}

/**
 * craft_territory_is_occupied: (skip)
 * @self: the server
 * @x: a block X
 * @z: a block Z
 *
 * Returns: whether the ground belongs to a town but others hold it
 */
gboolean
craft_territory_is_occupied(
	CraftServer *self,
	gint         x,
	gint         z
){
	const CraftWorldModeSettings *ms = rules_of(self);
	gboolean occupied;
	District *d;
	gint cx;
	gint cz;
	gint half;
	gint ground;
	gint n;

	if (ms == NULL || ms->territory_home == NULL || (n = town_here(self, ms, x, z, &cx, &cz, &half, &ground)) == 0)
		return FALSE;
	g_mutex_lock(&self->territory->lock);
	d = district(self, ms, cx, cz, half, ground, n, CLAMP((x - cx + half) * n / (2 * half), 0, n - 1),
	             CLAMP((z - cz + half) * n / (2 * half), 0, n - 1));
	bring_up(self, ms, d);
	occupied = g_strcmp0(d->holder, ms->territory_home) != 0;
	g_mutex_unlock(&self->territory->lock);
	return occupied;
}

/**
 * craft_territory_describe: (skip)
 * @self: the server
 * @x: a block X
 * @z: a block Z
 *
 * Returns: (transfer full) (nullable): who holds each part of the town
 *   there, a line; %NULL where nobody holds ground
 */
gchar *
craft_territory_describe(
	CraftServer *self,
	gint         x,
	gint         z
){
	const CraftWorldModeSettings *ms = rules_of(self);
	GString *out;
	gint cx;
	gint cz;
	gint half;
	gint ground;
	gint n;
	gint i;

	if (ms == NULL || (n = town_here(self, ms, x, z, &cx, &cz, &half, &ground)) == 0)
		return NULL;
	out = g_string_new("Held by: ");
	g_mutex_lock(&self->territory->lock);
	for (i = 0; i < n * n; i++)
	{
		District *d = district(self, ms, cx, cz, half, ground, n, i % n, i / n);

		bring_up(self, ms, d);
		g_string_append_printf(out, "%s%s %s%s", i > 0 ? ", " : "", part_of(d), craft_people_faction_label(self, d->holder),
		                       d->fighting ? " (fighting)" : "");
	}
	g_mutex_unlock(&self->territory->lock);
	return g_string_free(out, FALSE);
}

/**
 * craft_territory_command: (skip)
 * @self: the server
 * @from: an operator
 * @faction: a faction to attack where they stand
 *
 * `/town attack FACTION`: brings on today's fight, for trying things out.
 *
 * Returns: (transfer full): what to answer
 */
gchar *
craft_territory_command(
	CraftServer  *self,
	CraftSession *from,
	const gchar  *faction
){
	const CraftWorldModeSettings *ms = rules_of(self);
	gchar *line = NULL;
	District *d;
	gint x = (gint)floor(from->pos[0]);
	gint z = (gint)floor(from->pos[2]);
	gint cx;
	gint cz;
	gint half;
	gint ground;
	gint n;

	if (ms == NULL || (n = town_here(self, ms, x, z, &cx, &cz, &half, &ground)) == 0)
		return g_strdup("town: nobody holds ground here");
	if (kind_of(ms, faction) == NULL)
		return g_strdup("town: no such faction holds ground in this world");
	g_mutex_lock(&self->territory->lock);
	d = district(self, ms, cx, cz, half, ground, n, CLAMP((x - cx + half) * n / (2 * half), 0, n - 1),
	             CLAMP((z - cz + half) * n / (2 * half), 0, n - 1));
	if (d->fighting || g_strcmp0(d->holder, faction) == 0)
		line = g_strdup("town: they are here already");
	else
	{
		d->rival = g_intern_string(faction);
		line = g_strdup_printf("town: the %s will come for the %s by day", craft_people_faction_label(self, faction), part_of(d));
	}
	g_mutex_unlock(&self->territory->lock);
	return line;
}

/* ========================================================================
 * saving
 * ======================================================================== */

/**
 * craft_territory_save: (skip)
 * @self: the server
 *
 * territory.yaml (0.77): each district anyone has come near, its holder
 * and the last day made up for.
 */
void
craft_territory_save(
	CraftServer *self
){
	CraftTerritory *t = self->territory;
	g_autofree gchar *path = NULL;
	g_autoptr(GString) out = g_string_new("# librecraft territory (0.77): districts of towns: [x, z, who holds it, day]\ndistricts:\n");
	g_autoptr(GError) error = NULL;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	if (t == NULL || self->world_dir == NULL)
		return;
	path = g_build_filename(self->world_dir, "territory.yaml", NULL);
	g_mutex_lock(&t->lock);
	g_hash_table_iter_init(&iter, t->districts);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		const District *d = v;
		Kept *kept = g_new0(Kept, 1);

		kept->holder = d->holder;
		kept->day = d->day;
		g_hash_table_replace(t->kept, g_memdup2(k, sizeof(gint64)), kept);
	}
	if (g_hash_table_size(t->kept) == 0)
		g_string_append(out, "  []\n");
	g_hash_table_iter_init(&iter, t->kept);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		const Kept *kept = v;
		gint64 key = *(gint64 *)k;

		g_string_append_printf(out, "  - [%d, %d, %s, %" G_GUINT64_FORMAT "]\n", (gint)(key >> 32), (gint)(gint32)(guint32)key,
		                       kept->holder, kept->day);
	}
	g_mutex_unlock(&t->lock);
	if (!g_file_set_contents_full(path, out->str, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0644, &error))
		g_message("librecraft: could not save %s: %s", path, error->message);
}

static void
load(
	CraftServer *self
){
	g_autofree gchar *path = NULL;
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlNode *root;
	YamlSequence *list;
	guint i;

	if (self->world_dir == NULL)
		return;
	path = g_build_filename(self->world_dir, "territory.yaml", NULL);
	if (!g_file_test(path, G_FILE_TEST_EXISTS) || !yaml_parser_load_from_file(parser, path, NULL))
		return;
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
		return;
	list = yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "districts");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && i < 65536; i++)
	{
		YamlNode *node = yaml_sequence_get_element(list, i);
		YamlSequence *q = (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(node) : NULL;
		const gchar *holder = (q != NULL && yaml_sequence_get_length(q) >= 4) ? yaml_sequence_get_string_element(q, 2) : NULL;
		Kept *kept;
		gint64 key;

		/* (a faction that means nothing here is ignored when its district is next seen; but never
		 * write back something that is not a plain name) */
		if (holder == NULL || *holder == '\0' || strlen(holder) > 32 ||
		    strspn(holder, "abcdefghijklmnopqrstuvwxyz0123456789_") != strlen(holder))
			continue;
		key = key_of((gint)CLAMP(yaml_sequence_get_int_element(q, 0), G_MININT32, G_MAXINT32),
		             (gint)CLAMP(yaml_sequence_get_int_element(q, 1), G_MININT32, G_MAXINT32));
		kept = g_new0(Kept, 1);
		kept->holder = g_intern_string(holder);
		kept->day = (guint64)CLAMP(yaml_sequence_get_int_element(q, 3), 0, G_MAXINT32);
		g_hash_table_replace(self->territory->kept, g_memdup2(&key, sizeof key), kept);
	}
}

/**
 * craft_territory_init: (skip)
 * @self: the server, its people and world loaded
 */
void
craft_territory_init(
	CraftServer *self
){
	CraftTerritory *t = g_new0(CraftTerritory, 1);

	g_mutex_init(&t->lock);
	t->districts = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	t->kept = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	/* (off, who holds what is still loaded and saved again) */
	t->on = craft_config_get_boolean(self->config, "server.gameplay.territory");
	self->territory = t;
	load(self);
}

/**
 * craft_territory_free: (skip)
 * @self: the server
 */
void
craft_territory_free(
	CraftServer *self
){
	CraftTerritory *t = g_steal_pointer(&self->territory);

	if (t == NULL)
		return;
	g_hash_table_unref(t->districts);
	g_hash_table_unref(t->kept);
	g_mutex_clear(&t->lock);
	g_free(t);
}
