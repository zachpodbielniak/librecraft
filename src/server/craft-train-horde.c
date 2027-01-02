/* craft-train-horde.c - what follows a train one lives on (0.76)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * docs/gameplay/zombie-train.org is the player's side of this.
 *
 *   closeness    0 to 100 for each party's train (TrainBase.chase).  It grows
 *                while the train stands, faster at night, with the engine
 *                open and with every shot or alarm near, and falls with every
 *                block driven.  It rests while nobody of the party is in the
 *                game, and is never touched when the world's pursuit is off.
 *   the horde    at 100 it is there: crowds of real zombies come up the track
 *                behind the train every so often, more each time, until the
 *                train has left.  Never more than CROWD_CAP in a region.
 *   hulls        every car's box, published once a tick while the regions
 *                rest and read by them without a lock.  A zombie at one is
 *                kept out, beats on it, may climb on it, and is thrown off
 *                when the train is quick.  What the regions do to a hull they
 *                add to it atomically; the next global tick takes it in.
 *   damage       TrainCar.hurt, 0 to 100.  A car at 100 is open: they come in.
 *                An engine at 100 does not pull.  Steel and a wrench mend it.
 *
 * Only in worlds with `bases: train`: elsewhere nothing here does anything.
 */

#include "librecraft.h"
#include "craft-server-private.h"
#include "craft-railway-private.h"
#include "craft-vehicle-entity.h"

#include <math.h>
#include <string.h>

#define CROWD_CAP       (48)     /* zombies in the train's region, at most */
#define WAVE_SECONDS    (40)
#define THROW_SPEED     (8.0)    /* what clings falls off at this */
#define HIT_SPEED       (3.0)    /* what stands in the way is hit at this */
#define NOISE_REACH     (300.0)
#define NOISE_WORTH     (0.012)  /* closeness a block of a noise's radius adds */
#define NOISES_MAX      (256)
#define BASH_RATE       (0.045)  /* damage a second from a common zombie */
#define TOUCH           (0.6)

typedef struct
{
	guint    train;
	guint    car;
	gdouble  pos[3];      /* the middle of it, on the rails */
	gdouble  f[2];        /* its front, x and z */
	gdouble  side[2];
	gdouble  half_length;
	gdouble  half_width;
	gdouble  height;
	gdouble  speed;
	guint    armour;
	guint    shutters;
	guint    spikes;
	guint    plough;
	gboolean open;        /* a deck: anything climbs on it */
	gboolean breached;
	gint     damage;      /* (atomic) thousandths, since the last tick */
	gint     struck;      /* (atomic) zombies run into without a plough */
} Hull;

typedef struct
{
	gdouble pos[3];
	gdouble radius;
} Noise;

struct _CraftTrainHorde
{
	GArray *hulls;        /* (element-type Hull) written while the regions rest */
	GMutex  lock;
	GArray *noises;       /* (element-type Noise) under @lock */
	guint   second;       /* ticks since the last second's work */
};

/* how close a horde is after it killed whoever was there (of 100) */
#define FED (50.0)

/* how each pursuit goes: seconds till they are there, blocks that shake off
 * all of it, how big and how hard */
static const struct
{
	const gchar *name;
	gdouble      seconds;
	gdouble      blocks;
	gdouble      crowd;
	gdouble      force;
} pursuits[] = {
	{ "off",    0.0,   1.0,    0.0, 0.5 },
	{ "easy",   900.0, 1000.0, 0.35, 0.7 },
	{ "normal", 600.0, 1500.0, 0.6, 1.0 },
	{ "hard",   360.0, 2200.0, 1.0, 1.4 }
};

/**
 * craft_train_horde_new: (skip)
 *
 * Returns: (transfer full): what a railway keeps of it
 */
CraftTrainHorde *
craft_train_horde_new(void)
{
	CraftTrainHorde *h = g_new0(CraftTrainHorde, 1);

	h->hulls = g_array_new(FALSE, TRUE, sizeof(Hull));
	h->noises = g_array_new(FALSE, TRUE, sizeof(Noise));
	g_mutex_init(&h->lock);
	return h;
}

/**
 * craft_train_horde_free: (skip)
 * @h: (nullable) (transfer full): it
 */
void
craft_train_horde_free(
	CraftTrainHorde *h
){
	if (h == NULL)
		return;
	g_array_unref(h->hulls);
	g_array_unref(h->noises);
	g_mutex_clear(&h->lock);
	g_free(h);
}

/**
 * craft_train_horde_pursuit: (skip)
 * @self: the server
 *
 * Returns: how hard this world's trains are followed: the world's own choice
 *   (level.yaml), else its mode's
 */
CraftPursuit
craft_train_horde_pursuit(
	CraftServer *self
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);

	if (!craft_train_base_active(self))
		return CRAFT_PURSUIT_OFF;
	if (self->level->pursuit >= 0)
		return (CraftPursuit)MIN(self->level->pursuit, (gint)CRAFT_PURSUIT_HARD);
	return (ms != NULL) ? ms->pursuit : CRAFT_PURSUIT_OFF;
}

/**
 * craft_train_horde_command: (skip)
 * @self: the server
 * @op: whether an operator asks
 * @arg: (nullable): off, easy, normal, hard or mode; now, to have it there
 *   at once; %NULL to be told
 *
 * /pursuit.  Kept with the world.
 *
 * Returns: (transfer full): the answer
 */
gchar *
craft_train_horde_command(
	CraftServer *self,
	gboolean     op,
	const gchar *arg
){
	gint p;

	if (!craft_train_base_active(self))
		return g_strdup("pursuit: nobody lives on a train in this world");
	if (arg == NULL)
		return g_strdup_printf("pursuit: %s", pursuits[craft_train_horde_pursuit(self)].name);
	if (!op)
		return g_strdup("pursuit: operators only");
	if (g_ascii_strcasecmp(arg, "now") == 0)
	{
		CraftRailway *rail = self->railway;
		guint i;

		if (craft_train_horde_pursuit(self) == CRAFT_PURSUIT_OFF)
			return g_strdup("pursuit: it is off");
		g_rec_mutex_lock(&rail->lock);
		for (i = 0; rail->bases != NULL && i < rail->bases->len; i++)
			((TrainBase *)g_ptr_array_index(rail->bases, i))->chase = 100.0;
		g_rec_mutex_unlock(&rail->lock);
		return g_strdup("pursuit: they are coming");
	}
	if (g_ascii_strcasecmp(arg, "mode") == 0)
		p = -1;
	else
	{
		for (p = 0; p < (gint)G_N_ELEMENTS(pursuits) && g_ascii_strcasecmp(arg, pursuits[p].name) != 0; p++)
			;
		if (p == (gint)G_N_ELEMENTS(pursuits))
			return g_strdup("pursuit: off, easy, normal, hard, mode or now");
	}
	self->level->pursuit = p;
	/* (the guide speaks of the horde only where there is one, 0.121) */
	{
		GHashTableIter iter;
		gpointer v;

		g_hash_table_iter_init(&iter, self->sessions);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			((CraftSession *)v)->guide_dirty = TRUE;
	}
	return g_strdup_printf("pursuit: %s", pursuits[craft_train_horde_pursuit(self)].name);
}

/**
 * craft_train_horde_noise: (skip)
 * @self: the server
 * @pos: (array fixed-size=3): where
 * @radius: how far it is heard, blocks
 *
 * A shot, a blast, an alarm.  Any thread.
 */
void
craft_train_horde_noise(
	CraftServer   *self,
	const gdouble *pos,
	gdouble        radius
){
	CraftTrainHorde *h = (self->railway != NULL) ? self->railway->horde : NULL;
	Noise n;

	if (h == NULL || radius <= 0.0 || craft_train_horde_pursuit(self) == CRAFT_PURSUIT_OFF)
		return;
	memcpy(n.pos, pos, sizeof(n.pos));
	n.radius = radius;
	g_mutex_lock(&h->lock);
	if (h->noises->len < NOISES_MAX)
		g_array_append_val(h->noises, n);
	g_mutex_unlock(&h->lock);
}

/* ── hulls ───────────────────────────────────────────────────────────── */

static Train *
train_by_id(
	CraftRailway *rail,
	guint         id
){
	return g_hash_table_lookup(rail->trains, GUINT_TO_POINTER(id));
}

static void
tell_party(
	CraftServer  *self,
	CraftRailway *rail,
	TrainBase    *b,
	const gchar  *text,
	const gchar  *sound
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;

		if (craft_train_base_of(self, rail, s) != b)
			continue;
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
		if (sound != NULL)
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", sound, s->pos[0], s->pos[1] + 1.0, s->pos[2], 0.8));
	}
}

/* what the regions did to the hulls since, taken into the cars */
static void
settle_hulls(
	CraftServer     *self,
	CraftRailway    *rail,
	CraftTrainHorde *h
){
	guint i;

	for (i = 0; i < h->hulls->len; i++)
	{
		Hull *u = &g_array_index(h->hulls, Hull, i);
		Train *t = train_by_id(rail, u->train);
		const CraftRollingStock *rs;
		TrainCar *car;
		gdouble before;

		if (t == NULL || u->car >= t->cars->len)
			continue;
		if (u->struck > 0)
			t->speed *= pow(0.97, MIN(u->struck, 10));
		if (u->damage <= 0)
			continue;
		car = &g_array_index(t->cars, TrainCar, u->car);
		before = car->hurt;
		car->hurt = MIN(100.0, car->hurt + u->damage / 1000.0);
		if (before < 100.0 && car->hurt >= 100.0)
		{
			g_autofree gchar *text = NULL;
			guint k;

			rs = craft_rolling_stock_table_get(rail->stock, car->kind);
			text = g_strdup_printf((rs != NULL && rs->traction != CRAFT_TRACTION_NONE)
			                       ? "They have wrecked the %s: it won't pull till it is mended."
			                       : "They have broken into the %s!", rs != NULL ? rs->label : "car");
			for (k = 0; k < rail->bases->len; k++)
			{
				TrainBase *b = g_ptr_array_index(rail->bases, k);

				if (t->owner != NULL && g_ascii_strcasecmp(b->who, t->owner) == 0)
					tell_party(self, rail, b, text, "zombie_bash");
			}
		}
	}
}

static void
publish_hulls(
	CraftRailway    *rail,
	CraftTrainHorde *h
){
	GHashTableIter iter;
	gpointer v;

	g_array_set_size(h->hulls, 0);
	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;
		guint i;

		/* nobody's, as it was found: nothing to them */
		if (t->owner == NULL || t->path->len == 0)
			continue;
		for (i = 0; i < t->cars->len; i++)
		{
			TrainCar *car = &g_array_index(t->cars, TrainCar, i);
			const CraftRollingStock *rs = craft_rolling_stock_table_get(rail->stock, car->kind);
			gdouble yaw;
			Hull u;

			if (rs == NULL || rs->traction == CRAFT_TRACTION_HAND)
				continue;
			memset(&u, 0, sizeof(u));
			craft_train_car_pose(rail, t, i, u.pos, &yaw);
			yaw *= G_PI / 180.0;
			u.train = t->id;
			u.car = i;
			u.f[0] = -sin(yaw);
			u.f[1] = -cos(yaw);
			u.side[0] = cos(yaw);
			u.side[1] = -sin(yaw);
			u.half_length = rs->length * 0.5;
			u.half_width = rs->width * 0.5;
			u.height = rs->height;
			u.speed = t->speed;
			u.armour = craft_train_fit_level(car, CRAFT_TRAIN_FIT_ARMOUR);
			/* (the armoured kinds come with some) */
			if (g_str_has_prefix(rs->name, "armoured_"))
				u.armour = MIN(4, u.armour + 1);
			u.shutters = craft_train_fit_level(car, CRAFT_TRAIN_FIT_SHUTTERS);
			u.spikes = craft_train_fit_level(car, CRAFT_TRAIN_FIT_SPIKES);
			u.plough = craft_train_fit_level(car, CRAFT_TRAIN_FIT_PLOUGH);
			u.open = g_strcmp0(rs->name, "deck_car") == 0 || rs->height < 2.0;
			u.breached = car->hurt >= 100.0;
			g_array_append_val(h->hulls, u);
		}
	}
}

/* @at in a hull's own frame: along it, up from the rails, across it */
static void
to_hull(
	const Hull    *u,
	const gdouble *at,
	gdouble       *out
){
	gdouble dx = at[0] - u->pos[0];
	gdouble dz = at[2] - u->pos[2];

	out[0] = dx * u->f[0] + dz * u->f[1];
	out[1] = at[1] - u->pos[1];
	out[2] = dx * u->side[0] + dz * u->side[1];
}

static void
from_hull(
	const Hull    *u,
	const gdouble *in,
	gdouble       *at
){
	at[0] = u->pos[0] + in[0] * u->f[0] + in[2] * u->side[0];
	at[1] = u->pos[1] + in[1];
	at[2] = u->pos[2] + in[0] * u->f[1] + in[2] * u->side[1];
}

static gboolean
within(
	const Hull    *u,
	const gdouble *in,
	gdouble        more
){
	return fabs(in[0]) <= u->half_length + more && fabs(in[2]) <= u->half_width + more && in[1] > -1.5 && in[1] < u->height;
}

/**
 * craft_train_horde_shields: (skip)
 * @self: the server
 * @from: (array fixed-size=3): who would hit
 * @to: (array fixed-size=3): and whom
 *
 * Any region's thread.
 *
 * Returns: whether a car's wall is between them: one is in a closed car that
 *   is not broken open, and the other is not in it
 */
gboolean
craft_train_horde_shields(
	CraftServer   *self,
	const gdouble *from,
	const gdouble *to
){
	CraftTrainHorde *h = (self->railway != NULL) ? self->railway->horde : NULL;
	guint i;

	for (i = 0; h != NULL && i < h->hulls->len; i++)
	{
		const Hull *u = &g_array_index(h->hulls, Hull, i);
		gdouble a[3];
		gdouble b[3];

		if (u->open || u->breached || fabs(to[0] - u->pos[0]) > 20.0 || fabs(to[2] - u->pos[2]) > 20.0)
			continue;
		to_hull(u, to, a);
		to_hull(u, from, b);
		if (within(u, a, 0.0) && !within(u, b, 0.0))
			return TRUE;
	}
	return FALSE;
}

/**
 * craft_train_horde_stops: (skip)
 * @self: the server
 * @a: (array fixed-size=3): where a shot is
 * @b: (array fixed-size=3): and where it would be a tick later
 * @t: (out): how far along that it meets a car's wall, 0 to 1
 *
 * Any region's thread.  A shot from inside goes out (a window, a slit); one
 * from outside does not come in, however many ticks it takes to cross.
 *
 * Returns: whether the wall of a closed car that is not broken open stops it
 */
gboolean
craft_train_horde_stops(
	CraftServer   *self,
	const gdouble *a,
	const gdouble *b,
	gdouble       *t
){
	CraftTrainHorde *h = (self->railway != NULL) ? self->railway->horde : NULL;
	gdouble best = 2.0;
	guint i;

	for (i = 0; h != NULL && i < h->hulls->len; i++)
	{
		const Hull *u = &g_array_index(h->hulls, Hull, i);
		gdouble lo[3] = { -u->half_length, -1.5, -u->half_width };
		gdouble hi[3] = { u->half_length, u->height, u->half_width };
		gdouble from[3];
		gdouble to[3];
		gdouble t0 = 0.0;
		gdouble t1 = 1.0;
		guint k;

		if (u->open || u->breached)
			continue;
		to_hull(u, a, from);
		to_hull(u, b, to);
		if (within(u, from, 0.0))
			continue;
		/* the box, one axis at a time */
		for (k = 0; k < 3 && t0 <= t1; k++)
		{
			gdouble d = to[k] - from[k];
			gdouble in;
			gdouble out;

			if (fabs(d) < 1e-9)
			{
				if (from[k] < lo[k] || from[k] > hi[k])
					t1 = -1.0;
				continue;
			}
			in = ((d > 0.0 ? lo[k] : hi[k]) - from[k]) / d;
			out = ((d > 0.0 ? hi[k] : lo[k]) - from[k]) / d;
			t0 = MAX(t0, in);
			t1 = MIN(t1, out);
		}
		if (t0 <= t1)
			best = MIN(best, t0);
	}
	*t = best;
	return best <= 1.0;
}

/*
 * keep_out:
 *
 * Cars are no blocks: whoever would walk into one is put back beside it.
 * By the nearest side, or the end when that is nearer; at a coupling that
 * may lead into the next car, and then by the side.  @shut_only: a deck, and
 * a car broken open, may be walked into.
 */
static void
keep_out(
	CraftEntity     *e,
	CraftTrainHorde *h,
	gboolean         shut_only
){
	gdouble pos[3];
	gdouble in[3];
	guint pass;
	guint i;

	craft_entity_get_position(e, pos);
	for (pass = 0; pass < 2; pass++)
		for (i = 0; i < h->hulls->len; i++)
		{
			const Hull *u = &g_array_index(h->hulls, Hull, i);

			if ((shut_only && (u->open || u->breached)) || fabs(pos[0] - u->pos[0]) > u->half_length + 3.0 ||
			    fabs(pos[2] - u->pos[2]) > u->half_length + 3.0)
				continue;
			to_hull(u, pos, in);
			if (!within(u, in, 0.3))
				continue;
			if (pass == 0 && u->half_length - fabs(in[0]) < u->half_width - fabs(in[2]))
				in[0] = (in[0] >= 0.0 ? 1.0 : -1.0) * (u->half_length + 0.35);
			else
				in[2] = (in[2] >= 0.0 ? 1.0 : -1.0) * (u->half_width + 0.35);
			from_hull(u, in, pos);
			craft_entity_set_position(e, pos[0], pos[1], pos[2]);
		}
}

/**
 * craft_train_horde_person: (skip)
 * @e: a person who is no player
 * @ctx: its region's tick
 *
 * Keeps them out of the shut cars people live in (0.78: they walked through
 * the walls, and fought whoever was inside).  On its region's thread.
 */
void
craft_train_horde_person(
	CraftEntity     *e,
	CraftEntityTick *ctx
){
	CraftTrainHorde *h = (ctx->server->railway != NULL) ? ctx->server->railway->horde : NULL;

	if (h != NULL && h->hulls->len > 0)
		keep_out(e, h, TRUE);
}

/* a zombie on or in a car reaches for whoever is there */
static void
claw(
	CraftEntity     *e,
	CraftEntityTick *ctx,
	const gdouble   *pos,
	gdouble          damage
){
	guint who;
	gdouble at[3];

	if (craft_entity_tick_find_player(ctx, pos, 2.2, &who, at) && !craft_train_horde_shields(ctx->server, pos, at))
		craft_entity_tick_hurt_player_typed(ctx, who, damage, CRAFT_MOB_GET_CLASS(e)->attack_type, craft_entity_get_id(e), pos);
}

/**
 * craft_train_horde_zombie: (skip)
 * @e: a zombie
 * @ctx: its region's tick
 * @c: what it remembers of the car it is on
 * @strength: how hard it hits blocks, a common one 1
 *
 * A zombie and the cars near it: before its own mind.  On its region's
 * thread; reads the hulls, which nobody writes while regions tick.
 *
 * Returns: whether that was its tick (it rides, or was hit)
 */
gboolean
craft_train_horde_zombie(
	CraftEntity     *e,
	CraftEntityTick *ctx,
	CraftTrainCling *c,
	gdouble          strength
){
	CraftServer *self = ctx->server;
	CraftTrainHorde *h = (self->railway != NULL) ? self->railway->horde : NULL;
	guint second = MAX(self->tick_rate, 1u);
	guint64 now = ctx->region->ticks + craft_entity_get_id(e);
	gdouble dt = craft_entity_tick_get_dt(ctx);
	Hull *u = NULL;
	gdouble pos[3];
	gdouble in[3];
	gdouble rate;
	guint i;

	if (h == NULL || h->hulls->len == 0)
	{
		c->on = FALSE;
		return FALSE;
	}
	craft_entity_get_position(e, pos);
	for (i = 0; i < h->hulls->len; i++)
	{
		Hull *o = &g_array_index(h->hulls, Hull, i);

		if (c->on)
		{
			if (o->train == c->train && o->car == c->car)
			{
				u = o;
				break;
			}
			continue;
		}
		if (fabs(pos[0] - o->pos[0]) > o->half_length + 3.0 || fabs(pos[2] - o->pos[2]) > o->half_length + 3.0)
			continue;
		to_hull(o, pos, in);
		if (within(o, in, TOUCH))
		{
			u = o;
			break;
		}
	}
	if (u == NULL)
	{
		c->on = FALSE;
		return FALSE;
	}
	/* (coupling renumbers trains: what was its car may be another, far off) */
	if (c->on)
	{
		to_hull(u, pos, in);
		if (!within(u, in, 4.0) && in[1] > u->height + 4.0)
		{
			c->on = FALSE;
			return FALSE;
		}
	}
	rate = BASH_RATE * pow(MAX(strength, 0.1), 0.7) * pursuits[craft_train_horde_pursuit(self)].force *
	       (1.0 - 0.2 * u->armour) * (1.0 - 0.2 * u->shutters);

	/* 1. on it: it goes where the car goes */
	if (c->on)
	{
		if (u->speed > THROW_SPEED - 1.5 * u->spikes)
		{
			gdouble out = (c->at[2] >= 0.0) ? 1.0 : -1.0;

			c->on = FALSE;
			c->at[2] = out * (u->half_width + 1.2);
			from_hull(u, c->at, pos);
			craft_entity_set_position(e, pos[0], pos[1], pos[2]);
			craft_entity_set_velocity(e, u->side[0] * out * 5.0, 3.0, u->side[1] * out * 5.0);
			craft_entity_hurt(e, ctx, 6.0 + 3.0 * u->spikes, 0);
			return TRUE;
		}
		/* broken open: in from the roof */
		if (u->breached && !u->open && c->at[1] > u->height - 0.5)
			c->at[1] = 1.1;
		/* along the roof, or the aisle, to whoever is there */
		{
			guint who;
			gdouble at[3];
			gdouble to[3];

			if (craft_entity_tick_find_player(ctx, pos, 24.0, &who, at))
			{
				gdouble step = CRAFT_MOB_GET_CLASS(e)->speed * 0.6 * dt;

				to_hull(u, at, to);
				/* each to a place of its own, not all in one spot, while the wall holds */
				if (!u->breached && within(u, to, 1.0))
				{
					to[0] += ((gint)(craft_entity_get_id(e) % 9) - 4) * 0.8;
					to[2] += ((gint)(craft_entity_get_id(e) / 9 % 3) - 1) * 1.1;
				}
				if (within(u, to, 4.0) && fabs(to[0] - c->at[0]) + fabs(to[2] - c->at[2]) > 1.2)
				{
					c->at[0] = CLAMP(c->at[0] + CLAMP(to[0] - c->at[0], -step, step), 1.0 - u->half_length, u->half_length - 1.0);
					c->at[2] = CLAMP(c->at[2] + CLAMP(to[2] - c->at[2], -step, step), 0.6 - u->half_width, u->half_width - 0.6);
					craft_entity_set_yaw(e, atan2(pos[0] - at[0], pos[2] - at[2]) * 180.0 / G_PI);
				}
			}
		}
		from_hull(u, c->at, pos);
		craft_entity_set_position(e, pos[0], pos[1], pos[2]);
		craft_entity_set_velocity(e, 0.0, 0.0, 0.0);
		g_atomic_int_add(&u->damage, (gint)(rate * dt * 1000.0 + 0.5));
		if (now % second == 0)
		{
			claw(e, ctx, pos, CRAFT_MOB_GET_CLASS(e)->attack_damage);
			if (u->spikes > 0)
				craft_entity_hurt(e, ctx, 1.5 * u->spikes, 0);
		}
		return TRUE;
	}

	/* 2. in the way of a moving train */
	if (u->speed > HIT_SPEED)
	{
		gdouble out = (in[2] >= 0.0) ? 1.0 : -1.0;
		gboolean front = fabs(in[0]) > u->half_length - 2.0;

		in[2] = out * (u->half_width + TOUCH + 0.3);
		in[1] = MAX(in[1], 0.0);
		from_hull(u, in, pos);
		craft_entity_set_position(e, pos[0], pos[1], pos[2]);
		craft_entity_set_velocity(e, u->side[0] * out * 4.0, 3.0, u->side[1] * out * 4.0);
		if (front && u->plough == 0)
			g_atomic_int_inc(&u->struck);
		/* (0.127) which way it went, for the blood */
		ctx->region->blow[0] = u->side[0] * out * u->speed;
		ctx->region->blow[2] = u->side[1] * out * u->speed;
		craft_entity_hurt(e, ctx, u->speed * (front ? 2.5 * (1.0 + u->plough) : 0.8), 0);
		memset(ctx->region->blow, 0, sizeof ctx->region->blow);
		return TRUE;
	}

	/* 3. at the side of a slow one: kept out, beating on it, perhaps up it */
	g_atomic_int_add(&u->damage, (gint)(rate * dt * 1000.0 + 0.5));
	if (now % second == 0)
	{
		if (u->spikes > 0)
			craft_entity_hurt(e, ctx, 1.0 * u->spikes, 0);
		if (craft_entity_is_removed(e))
			return TRUE;
		if (g_random_int_range(0, 6) == 0)
			craft_region_sound(self, ctx->region, "zombie_bash", pos[0], pos[1] + 1.0, pos[2]);
		if ((u->breached && !u->open) || g_random_double() < (u->open ? 0.2 : 0.025 - 0.006 * u->spikes))
		{
			c->on = TRUE;
			c->train = u->train;
			c->car = u->car;
			c->at[0] = CLAMP(in[0], 1.0 - u->half_length, u->half_length - 1.0);
			c->at[1] = u->open ? 1.6 : u->breached ? 1.1 : u->height + 0.05; /* (on it, not in it, whatever the rounding) */
			c->at[2] = CLAMP(in[2], 0.6 - u->half_width, u->half_width - 0.6);
			return TRUE;
		}
	}
	keep_out(e, h, FALSE);
	return FALSE;
}

/* ── closeness ───────────────────────────────────────────────────────── */

/* the ground to stand on at or just under @y; FALSE when not loaded or none */
static gboolean
footing(
	CraftServer     *self,
	CraftTickRegion *r,
	gint             x,
	gint            *y,
	gint             z
){
	gint k;

	for (k = 3; k > -8; k--)
	{
		if (!lrg_voxel_world_has_chunk(r->world, x >> CRAFT_CHUNK_SHIFT, (*y + k) >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT))
			return FALSE;
		if (lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(r->world, x, *y + k, z)) &&
		    !lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(r->world, x, *y + k + 1, z)))
		{
			*y += k + 1;
			return TRUE;
		}
	}
	return FALSE;
}

/*
 * wave:
 *
 * A crowd up the track behind the train, else from any side there is ground
 * on.  How many came.
 */
static guint
wave(
	CraftServer  *self,
	CraftRailway *rail,
	Train        *t,
	guint         size
){
	gdouble rear[3];
	gdouble yaw;
	CraftTickRegion *r;
	guint n = 0;
	guint k;

	craft_train_car_pose(rail, t, t->cars->len - 1, rear, &yaw);
	r = craft_rail_cell_region(self, NULL, (gint)floor(rear[0]), (gint)floor(rear[1]), (gint)floor(rear[2]));
	if (r == NULL)
		return 0;
	for (k = 0; k < r->entities->len; k++)
		if (craft_mob_is_zombie(g_ptr_array_index(r->entities, k)))
			n++;
	size = (n >= CROWD_CAP) ? 0 : MIN(size, CROWD_CAP - n);
	n = 0;
	yaw *= G_PI / 180.0;
	for (k = 0; k < size; k++)
	{
		guint tries;

		for (tries = 0; tries < 8; tries++)
		{
			/* the first tries keep to the track, the rest go round */
			gdouble a = yaw + (tries < 3 ? 0.0 : (tries - 2) * 1.1);
			gdouble d = g_random_double_range(34.0, 54.0) - tries * 2.0;
			gdouble w = g_random_double_range(-2.0, 2.0);
			gint x = (gint)floor(rear[0] + sin(a) * d + cos(a) * w);
			gint z = (gint)floor(rear[2] + cos(a) * d - sin(a) * w);
			gint y = (gint)floor(rear[1]);

			if (craft_rail_cell_region(self, NULL, x, y, z) != r || !footing(self, r, x, &y, z))
				continue;
			craft_zombies_send(self, r, x + 0.5, y, z + 0.5, rear);
			n++;
			break;
		}
	}
	return n;
}

/* a second of one party's train */
static void
chase(
	CraftServer  *self,
	CraftRailway *rail,
	TrainBase    *b,
	CraftPursuit  p,
	GArray       *noises
){
	static const struct { gdouble at; const gchar *text; } warnings[] = {
		{ 50.0, "Something stirs far down the line behind you." },
		{ 75.0, "You can hear them now, a long way back. Time to think about leaving." },
		{ 90.0, "They are close. Get everyone aboard." }
	};
	guint64 time = craft_server_get_level_time(self) % 24000;
	GHashTableIter iter;
	gpointer v;
	Train *t = NULL;
	guint index = 0;
	gdouble before = b->chase;
	gdouble grow = 0.0;
	gdouble pos[3];
	gdouble yaw;
	guint members = 0;
	guint near = 0;
	gboolean fell = FALSE;
	guint left;
	guint i;

	if (b->room != 0)
		t = craft_train_base_train(rail, b, &index);
	if (t == NULL)
		return;
	craft_train_car_pose(rail, t, index, pos, &yaw);
	/* it waits for people: nobody comes back to a wrecked train */
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;

		if (craft_train_base_of(self, rail, s) != b)
			continue;
		members++;
		if (s->mode != CRAFT_GAME_MODE_SURVIVAL || s->dead || fabs(s->pos[0] - pos[0]) >= 120.0 || fabs(s->pos[2] - pos[2]) >= 120.0)
			continue;
		/* (0.123) who just came back into the world is let be for a while */
		if (s->quiet_ticks == 0 && s->shelter_ticks == 0)
			near++;
		fell = fell || s->fell;
		s->fell = FALSE;
	}
	if (members == 0)
		return;
	/* (0.123) it killed them and nobody else stands there: it has had its fill
	 * and falls back.  Its waves came on over whoever woke up in the train with
	 * a pocket knife, nine deaths in a minute and a half */
	if (fell && near == 0 && b->chase > FED)
	{
		b->chase = FED;
		if (b->here)
			tell_party(self, rail, b, "They have had their fill and drift off down the line. They will be back.", NULL);
		b->here = FALSE;
	}

	/* 1. closer while it stands, further while it goes */
	if (t->speed > 1.0)
		b->chase = MAX(0.0, b->chase - t->speed * 100.0 / pursuits[p].blocks);
	else
	{
		guint quiet = 0;

		for (i = 0; i < t->cars->len; i++)
			quiet = MAX(quiet, craft_train_fit_level(&g_array_index(t->cars, TrainCar, i), CRAFT_TRAIN_FIT_QUIET));
		grow = 100.0 / pursuits[p].seconds;
		if (time >= 13000 && time < 23000)
			grow *= 1.25;
		/* an engine worked while standing is heard for miles */
		if (t->throttle > 0.0)
			grow *= 1.0 + 0.5 * (1.0 - quiet / 3.0);
		b->chase += grow;
	}
	for (i = 0; i < noises->len; i++)
	{
		const Noise *n = &g_array_index(noises, Noise, i);

		if (fabs(n->pos[0] - pos[0]) < NOISE_REACH && fabs(n->pos[2] - pos[2]) < NOISE_REACH)
			b->chase += n->radius * NOISE_WORTH;
	}
	b->chase = CLAMP(b->chase, 0.0, 100.0);

	/* 2. what the party hears of it */
	for (i = 0; i < G_N_ELEMENTS(warnings); i++)
		if (before < warnings[i].at && b->chase >= warnings[i].at && !b->here)
			tell_party(self, rail, b, warnings[i].text, (i == 2) ? "zombie_scream" : NULL);
	if (!b->here && b->chase >= 100.0)
	{
		b->here = TRUE;
		b->waves = 0;
		b->next_wave = 0;
		tell_party(self, rail, b, "The horde is here! Drive!", "zombie_scream");
	}
	else if (b->here && b->chase < 85.0)
	{
		b->here = FALSE;
		tell_party(self, rail, b, "You have left them behind, for now.", NULL);
	}

	/* 3. and the real ones, where somebody sees them */
	if (b->here && near > 0 && self->level->difficulty != CRAFT_DIFFICULTY_PEACEFUL && t->speed < THROW_SPEED)
	{
		if (b->next_wave > 0)
			b->next_wave--;
		else
		{
			const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
			gdouble size = MAX(4, ms->horde_size) * pursuits[p].crowd * (1.0 + 0.15 * MIN(b->waves, 6));

			if (wave(self, rail, t, (guint)ceil(size)) > 0)
			{
				b->waves++;
				b->next_wave = WAVE_SECONDS;
			}
			else
				b->next_wave = 5;
		}
	}

	left = (grow > 0.0 && b->chase < 100.0) ? (guint)((100.0 - b->chase) / grow) : 0;
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;

		if (craft_train_base_of(self, rail, s) == b)
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_HORDE, "(yybu)", (guchar)p, (guchar)b->chase, b->here, left));
	}
}

/**
 * craft_train_horde_global_tick: (skip)
 * @self: the server
 *
 * Every tick, while the regions rest: takes in what was done to the cars,
 * publishes where they are, and once a second moves each horde along.
 */
void
craft_train_horde_global_tick(
	CraftServer *self
){
	CraftRailway *rail = self->railway;
	CraftPursuit p;

	if (!craft_train_base_active(self) || rail->bases == NULL)
		return;
	p = craft_train_horde_pursuit(self);
	g_rec_mutex_lock(&rail->lock);
	settle_hulls(self, rail, rail->horde);
	if (++rail->horde->second >= MAX(self->tick_rate, 1u))
	{
		g_autoptr(GArray) noises = NULL;
		guint i;

		rail->horde->second = 0;
		g_mutex_lock(&rail->horde->lock);
		noises = rail->horde->noises;
		rail->horde->noises = g_array_new(FALSE, TRUE, sizeof(Noise));
		g_mutex_unlock(&rail->horde->lock);
		for (i = 0; i < rail->bases->len; i++)
		{
			craft_train_leads_second(self, rail, g_ptr_array_index(rail->bases, i));
			if (p != CRAFT_PURSUIT_OFF)
				chase(self, rail, g_ptr_array_index(rail->bases, i), p, noises);
		}
	}
	publish_hulls(rail, rail->horde);
	g_rec_mutex_unlock(&rail->lock);
}

/**
 * craft_train_horde_mend: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player with a wrench in hand
 * @car: a damaged car of theirs
 * @rs: its kind
 *
 * A steel ingot puts a quarter of it right.  On the player's region's
 * thread, under the railway's lock.
 */
void
craft_train_horde_mend(
	CraftServer             *self,
	CraftTickRegion         *region,
	CraftSession            *s,
	TrainCar                *car,
	const CraftRollingStock *rs
){
	guint16 steel = craft_item_registry_lookup(self->items, "steel_ingot");
	guint i;

	if (s->mode != CRAFT_GAME_MODE_CREATIVE)
	{
		for (i = 0; i < craft_inventory_get_size(s->inventory); i++)
			if (steel != CRAFT_ITEM_NONE && craft_inventory_get(s->inventory, i)->item == steel)
				break;
		if (i == craft_inventory_get_size(s->inventory))
		{
			craft_rail_tell(s, "%s: %.0f%% damaged. Mending it takes a steel ingot for each quarter.", rs->label, car->hurt);
			return;
		}
		/* (0.124: two ingots are all that is found beside a hidden car, and a
		 * click on one's own train ate them) */
		if (self->railway != NULL && craft_train_sites_wants(self->railway, s->pos, "steel_ingot"))
		{
			guint have = 0;
			guint k;

			for (k = 0; k < craft_inventory_get_size(s->inventory); k++)
				if (craft_inventory_get(s->inventory, k)->item == steel)
					have += craft_inventory_get(s->inventory, k)->count;
			if (have <= 2)
			{
				craft_rail_tell(s, "Keep your steel: the broken car beside you needs two for its wheels. This is your own %s.", rs->label);
				return;
			}
		}
		{
			CraftItemStack st = *craft_inventory_get(s->inventory, i);

			st.count--;
			craft_inventory_set(s->inventory, i, st.count > 0 ? &st : NULL);
			s->inv_dirty = TRUE;
		}
	}
	car->hurt = MAX(0.0, car->hurt - 25.0);
	craft_region_sound(self, region, "breaker", s->pos[0], s->pos[1] + 1.0, s->pos[2]);
	if (car->hurt > 0.0)
		craft_rail_tell(s, "%s: %.0f%% damaged.", rs->label, car->hurt);
	else
		craft_rail_tell(s, "%s: as good as new.", rs->label);
}
