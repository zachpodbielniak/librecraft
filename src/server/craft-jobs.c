/* craft-jobs.c - the job board (0.78): work players and townspeople pay for
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Whoever posts a job hands over its reward at once: coins go to the
 * ledger's "@held" account, an item stack into the job itself.  So a job
 * that is done always pays, whether or not its poster is still there.
 *
 *  - fetch: bring things to a board; they go to the poster's storage and
 *    the reward is paid in the same step.
 *  - deliver: the goods stay with the board and the worker carries a
 *    sealed parcel; where it is to go, the goods are the receiver's.
 *    Losing the parcel loses nothing but the job.
 *  - build, other: the worker says it is done, the poster approves.  A
 *    poster who says nothing for REVIEW_DAYS has approved; one who
 *    disagrees disputes it, and an operator decides.
 *
 * Every job ends in exactly one place, finish(), which takes it off the
 * list before anything is paid: nothing can end twice.  What cannot be
 * paid now (a frozen or full account) is owed, and tried again.
 *
 * Storage is what the board keeps for a player: things fetched, goods
 * delivered, rewards, and what was in a rented place when the lease ended
 * (craft-rent.c).  Nobody else can reach it and it is never thrown away.
 *
 * Time is the board's own clock, in seconds the server has run: setting
 * the time of day does not end a lease, nor does a server that was off.
 *
 * Saved inside economy.yaml, with the ledger, in one write: the coins held
 * and what they are held for never disagree after a crash.
 *
 * Threads: everything changes on the global tick (commands and the tick
 * below), except storage, which a region thread fills when a lease ends;
 * the portal reads.  One lock covers it all, taken before the economy's.
 */

#include "craft-server-private.h"
#include "craft-economy.h"

#include <math.h>
#include <string.h>

#define MAX_JOBS       (1000u)
#define MAX_POSTED     (10u)     /* jobs one player may have up */
#define MAX_TAKEN      (3u)      /* and be doing */
#define MAX_TEXT       (120u)
#define BOARD_REACH    (5)
#define DAY            (1200)    /* a game day in seconds of running */
#define OPEN_DAYS      (14)      /* an untaken job comes down after this */
#define REVIEW_DAYS    (3)       /* silence this long, while the poster plays, is approval */
#define ABSENT_DAYS    (28)      /* a poster away this long: an operator decides */
#define MAX_KEPT       (256u)    /* stacks kept for someone before no more parcels are sent to them */
#define MAX_ROWS       (300u)    /* of others' jobs in BOARD */
#define ARRIVE         (6.0)     /* blocks from where a parcel is to go */
#define TOWN_REACH     (400)     /* how far from its middle a town's people post */

typedef enum
{
	JOB_FETCH,
	JOB_DELIVER,
	JOB_BUILD,
	JOB_OTHER,
	N_KINDS
} JobKind;

typedef enum
{
	JOB_OPEN,
	JOB_TAKEN,
	JOB_DONE,       /* the worker says so; the poster has not */
	JOB_DISPUTED,   /* an operator decides */
	N_STATES
} JobState;

static const gchar *const kind_names[N_KINDS] = { "fetch", "deliver", "build", "other" };
static const gchar *const state_names[N_STATES] = { "open", "taken", "done", "disputed" };

typedef struct
{
	guint           id;
	JobKind         kind;
	JobState        state;
	gchar          *poster;     /* a player, or a townsperson's name */
	gboolean        town;       /* posted by a townsperson: from the bank */
	gchar          *worker;     /* (nullable) */
	gchar          *receiver;   /* (nullable) deliver: whose the goods become */
	gchar          *text;
	gint64          coins;
	CraftItemStack  reward;     /* held, empty when it pays coins */
	CraftItemStack  cargo;      /* deliver: held until it arrives */
	guint16         want;       /* fetch */
	guint           count;
	gint            dest[2];    /* deliver: x, z */
	guint32         token;      /* the parcel's */
	gint64          limit;      /* seconds a worker has */
	gint64          until;      /* the clock when this state ends */
	gint64          expires;    /* the clock when it comes down if nobody does it */
	gint64          absent;     /* done: seconds the poster has been away */
	gboolean        told;       /* done: the poster was told since they came (not saved) */
	GString        *gave_up;    /* " name name ": who had it and may not have it again */
} Job;

typedef struct
{
	gchar  *to;
	gint64  amount;
	gchar  *why;
	CraftCurrency currency;   /* (0.91) */
} Owed;

/* what townspeople ask for and bring (data/jobs.yaml) */
typedef struct
{
	guint16 item;
	guint   count;
	gint64  price;      /* coins for that many */
} Good;

struct _CraftJobs
{
	GMutex      lock;
	GPtrArray  *jobs;       /* Job */
	GPtrArray  *owed;       /* Owed */
	GHashTable *storage;    /* lower-case name → GArray of CraftItemStack */
	GPtrArray  *unknown;    /* lines of economy.yaml: things of items this server does not have now */
	GArray     *goods;
	guint       next_id;
	gint64      clock;
	gint        skip;       /* (atomic) seconds to jump ahead (tests) */
	guint       ticks;
	gint64      town_day;   /* the last day townspeople posted and worked */
};

static void
job_free(
	gpointer data
){
	Job *j = data;

	g_free(j->poster);
	g_free(j->worker);
	g_free(j->receiver);
	g_free(j->text);
	if (j->gave_up != NULL)
		g_string_free(j->gave_up, TRUE);
	g_free(j);
}

static void
owed_free(
	gpointer data
){
	Owed *o = data;

	g_free(o->to);
	g_free(o->why);
	g_free(o);
}

static void
say(
	CraftServer  *self,
	CraftSession *to,
	const gchar  *format,
	...
) G_GNUC_PRINTF(3, 4);

static void
say(
	CraftServer  *self,
	CraftSession *to,
	const gchar  *format,
	...
){
	va_list args;
	g_autofree gchar *text = NULL;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	craft_server_reply(self, to, text);
}

/* a player by name, if here (the global tick) */
static CraftSession *
session_of(
	CraftServer *self,
	const gchar *name
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->sessions);
	while (name != NULL && g_hash_table_iter_next(&iter, NULL, &v))
		if (g_ascii_strcasecmp(((CraftSession *)v)->name, name) == 0)
			return v;
	return NULL;
}

static void
tell(
	CraftServer *self,
	const gchar *name,
	const gchar *text
){
	CraftSession *s = session_of(self, name);

	if (s != NULL)
	{
		say(self, s, "%s", text);
		s->board_dirty = TRUE;
	}
}

/* ── storage and what is owed ────────────────────────────────────────── */

/**
 * craft_storage_add: (skip)
 * @self: the server
 * @who: a player
 * @stack: what the board keeps for them (copied)
 *
 * Any thread.  Never refuses: storage has no size.
 */
void
craft_storage_add(
	CraftServer          *self,
	const gchar          *who,
	const CraftItemStack *stack
){
	CraftJobs *b = self->jobs;
	g_autofree gchar *key = g_ascii_strdown(who, -1);
	GArray *a;

	if (craft_item_stack_is_empty(stack))
		return;
	g_mutex_lock(&b->lock);
	a = g_hash_table_lookup(b->storage, key);
	if (a == NULL)
	{
		a = g_array_new(FALSE, FALSE, sizeof(CraftItemStack));
		g_hash_table_insert(b->storage, g_steal_pointer(&key), a);
	}
	g_array_append_val(a, *stack);
	g_mutex_unlock(&b->lock);
}

/**
 * craft_storage_count: (skip)
 * @self: the server
 * @who: a player
 *
 * Returns: how many stacks the board keeps for them
 */
guint
craft_storage_count(
	CraftServer *self,
	const gchar *who
){
	g_autofree gchar *key = g_ascii_strdown(who, -1);
	GArray *a;
	guint n;

	g_mutex_lock(&self->jobs->lock);
	a = g_hash_table_lookup(self->jobs->storage, key);
	n = (a != NULL) ? a->len : 0;
	g_mutex_unlock(&self->jobs->lock);
	return n;
}

/* puts what fits of a player's storage into their pockets: how many stacks stay */
static guint
collect(
	CraftServer  *self,
	CraftSession *s,
	guint        *taken
){
	CraftJobs *b = self->jobs;
	g_autofree gchar *key = g_ascii_strdown(s->name, -1);
	GArray *a;
	guint i = 0;
	guint left = 0;

	*taken = 0;
	g_mutex_lock(&b->lock);
	a = g_hash_table_lookup(b->storage, key);
	while (a != NULL && i < a->len)
	{
		CraftItemStack *st = &g_array_index(a, CraftItemStack, i);
		guint rest = craft_inventory_add(s->inventory, st);

		if (rest < st->count)
			(*taken)++;
		if (rest == 0)
			g_array_remove_index(a, i);
		else
		{
			st->count = (guint16)rest;
			i++;
		}
	}
	if (a != NULL && a->len == 0)
	{
		g_hash_table_remove(b->storage, key);
		a = NULL;
	}
	left = (a != NULL) ? a->len : 0;
	g_mutex_unlock(&b->lock);
	s->inv_dirty = TRUE;
	return left;
}

/**
 * craft_held_pay_in: (skip)
 * @self: the server
 * @currency: of what
 * @to: a player, or "@bank"
 * @amount: how much of what is held
 * @why: for the ledger
 *
 * The global tick: pays coins out of what is held.  A payee who cannot be
 * paid now (frozen, full) is owed it and it is tried again.
 */
void
craft_held_pay_in(
	CraftServer   *self,
	CraftCurrency  currency,
	const gchar   *to,
	gint64         amount,
	const gchar   *why
){
	Owed *o;

	if (amount < 1 || craft_economy_transfer_in(self, currency, CRAFT_ECONOMY_HELD, to, amount, why, NULL))
		return;
	g_mutex_lock(&self->jobs->lock);
	/* (one line a payee and reason: a frozen landlord's rent comes in for weeks;
	 * no more than an account can hold, or it could never be paid) */
	{
		guint i;

		for (i = 0; i < self->jobs->owed->len; i++)
		{
			o = g_ptr_array_index(self->jobs->owed, i);
			if (o->currency == currency && g_ascii_strcasecmp(o->to, to) == 0 && g_strcmp0(o->why, why) == 0 && o->amount + amount <= G_GINT64_CONSTANT(1000000000000))
			{
				o->amount += amount;
				g_mutex_unlock(&self->jobs->lock);
				return;
			}
		}
	}
	o = g_new0(Owed, 1);
	o->to = g_strdup(to);
	o->amount = amount;
	o->why = g_strdup(why);
	o->currency = currency;
	g_ptr_array_add(self->jobs->owed, o);
	g_mutex_unlock(&self->jobs->lock);
}

/**
 * craft_held_pay: (skip)
 * @self: the server
 * @to: a player, or "@bank"
 * @amount: coins that are held
 * @why: for the ledger
 *
 * craft_held_pay_in() with coins.
 */
void
craft_held_pay(
	CraftServer *self,
	const gchar *to,
	gint64       amount,
	const gchar *why
){
	craft_held_pay_in(self, CRAFT_CURRENCY_COIN, to, amount, why);
}

/* tries again what could not be paid */
static void
pay_owed(
	CraftServer *self
){
	CraftJobs *b = self->jobs;
	guint i;

	g_mutex_lock(&b->lock);
	for (i = b->owed->len; i-- > 0;)
	{
		Owed *o = g_ptr_array_index(b->owed, i);

		if (craft_economy_transfer_in(self, o->currency, CRAFT_ECONOMY_HELD, o->to, o->amount, o->why, NULL))
			g_ptr_array_remove_index(b->owed, i);
	}
	g_mutex_unlock(&b->lock);
}

/**
 * craft_jobs_clock: (skip)
 * @self: the server
 *
 * Returns: the board's clock: seconds the server has run in this world
 */
gint64
craft_jobs_clock(
	CraftServer *self
){
	return self->jobs->clock;
}

/**
 * craft_jobs_skip: (skip)
 * @self: the server
 * @seconds: how far
 *
 * Any thread: the board's clock jumps ahead at its next second (tests).
 */
void
craft_jobs_skip(
	CraftServer *self,
	guint        seconds
){
	g_atomic_int_add(&self->jobs->skip, (gint)MIN(seconds, 100000000u));
}

/* ── a job's life ────────────────────────────────────────────────────── */

static Job *
find(
	CraftJobs *b,
	guint      id
){
	guint i;

	for (i = 0; i < b->jobs->len; i++)
		if (((Job *)g_ptr_array_index(b->jobs, i))->id == id)
			return g_ptr_array_index(b->jobs, i);
	return NULL;
}

/*
 * The one way a job ends.  It leaves the list first, then its reward goes
 * to the worker (@share 2), half and half (1) or back to the poster (0),
 * and a delivery's goods to the receiver or back.  An item reward is not
 * cut in two: split, it is the worker's.
 */
static void
finish(
	CraftServer *self,
	Job         *job,
	guint        share,
	const gchar *why
){
	CraftJobs *b = self->jobs;
	guint index = 0;
	const gchar *back = job->town ? "@bank" : job->poster;
	gint64 theirs = (share == 2) ? job->coins : (share == 1) ? job->coins / 2 : 0;
	gboolean arrived = (share == 2);

	g_mutex_lock(&b->lock);
	if (!g_ptr_array_find(b->jobs, job, &index))
	{
		g_mutex_unlock(&b->lock);
		return;
	}
	g_ptr_array_steal_index(b->jobs, index);
	g_mutex_unlock(&b->lock);
	if (job->worker == NULL)
		theirs = 0;
	craft_held_pay(self, job->worker != NULL ? job->worker : back, theirs, why);
	craft_held_pay(self, back, job->coins - theirs, "job refund");
	if (!craft_item_stack_is_empty(&job->reward))
		craft_storage_add(self, (share > 0 && job->worker != NULL) ? job->worker : job->poster, &job->reward);
	if (!craft_item_stack_is_empty(&job->cargo))
		craft_storage_add(self, (arrived && job->receiver != NULL) ? job->receiver : job->poster, &job->cargo);
	craft_claims_audit(self, "job %u (%s) of %s ended: %s to %s, %" G_GINT64_FORMAT " of %" G_GINT64_FORMAT " coins", job->id,
	                   kind_names[job->kind], job->poster, why, job->worker != NULL ? job->worker : "nobody", theirs, job->coins);
	job_free(job);
}

/* the parcel leaves the worker's pockets, if it is still in them */
static gboolean
take_parcel(
	CraftServer  *self,
	CraftSession *s,
	guint32       token
){
	guint16 parcel = craft_item_registry_lookup(self->items, "parcel");
	guint i;

	for (i = 0; s != NULL && i < craft_inventory_get_size(s->inventory); i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);

		if (st->item == parcel && !craft_item_stack_is_empty(st) && st->data == token)
		{
			craft_inventory_set(s->inventory, i, NULL);
			s->inv_dirty = TRUE;
			return TRUE;
		}
	}
	return FALSE;
}

static gboolean
has_given_up(
	const Job   *j,
	const gchar *name
){
	g_autofree gchar *key = g_ascii_strdown(name, -1);
	g_autofree gchar *word = g_strdup_printf(" %s ", key);

	return j->gave_up != NULL && strstr(j->gave_up->str, word) != NULL;
}

/* back on the board for someone else */
static void
reopen(
	CraftServer *self,
	Job         *j
){
	if (j->kind == JOB_DELIVER)
		take_parcel(self, session_of(self, j->worker), j->token);
	/* once each: nobody keeps a job from others by taking it again and again */
	if (j->gave_up == NULL)
		j->gave_up = g_string_new(" ");
	if (j->gave_up->len < 1000)
	{
		g_autofree gchar *key = g_ascii_strdown(j->worker, -1);

		g_string_append_printf(j->gave_up, "%s ", key);
	}
	g_clear_pointer(&j->worker, g_free);
	j->token = 0;
	j->state = JOB_OPEN;
	j->until = MAX(j->expires, self->jobs->clock + 1);
}

static const gchar *
item_name(
	CraftServer *self,
	guint16      item
){
	const CraftItemDef *d = (item != CRAFT_ITEM_NONE) ? craft_item_registry_get(self->items, item) : NULL;

	return (d != NULL) ? d->name : "nothing";
}

/* the same for reading: "iron ingot" */
static gchar *
plain_name(
	CraftServer *self,
	guint16      item
){
	return g_strdelimit(g_strdup(item_name(self, item)), "_", ' ');
}

/* "120 coins" or "3 iron ingot" */
static gchar *
reward_text(
	CraftServer *self,
	const Job   *j
){
	g_autofree gchar *thing = plain_name(self, j->reward.item);

	if (!craft_item_stack_is_empty(&j->reward))
		return g_strdup_printf("%u %s", (guint)j->reward.count, thing);
	return g_strdup_printf("%" G_GINT64_FORMAT " coins", j->coins);
}

/* what is asked, for the list */
static gchar *
work_text(
	CraftServer *self,
	const Job   *j
){
	g_autofree gchar *thing = plain_name(self, j->want);

	if (j->kind == JOB_FETCH)
		return g_strdup_printf("bring %u %s%s%s", j->count, thing, j->text[0] != '\0' ? ": " : "", j->text);
	if (j->kind == JOB_DELIVER)
		return g_strdup_printf("take a parcel to %d %d for %s%s%s", j->dest[0], j->dest[1], j->receiver,
		                       j->text[0] != '\0' ? ": " : "", j->text);
	return g_strdup(j->text);
}

/* ── townspeople ─────────────────────────────────────────────────────── */

/*
 * Once a game day: each player in a peopled town may find a new job there
 * from one of its people (paid by the bank, at most one a town a day), and
 * townspeople do one fetch job that has been up a day, if they can get the
 * thing and it pays at least half as much again as it is worth.
 */
static void
town_day(
	CraftServer *self
){
	CraftJobs *b = self->jobs;
	GHashTableIter iter;
	gpointer v;
	guint i;
	guint k;

	/* 1. someone in town takes a player's job (where there are towns with people) */
	for (i = 0; craft_residents_anywhere(self) && i < b->jobs->len; i++)
	{
		Job *j = g_ptr_array_index(b->jobs, i);

		if (j->town || j->kind != JOB_FETCH || j->state != JOB_OPEN || j->coins < 1 ||
		    j->until - b->clock > (OPEN_DAYS - 1) * DAY)
			continue;
		for (k = 0; k < b->goods->len; k++)
		{
			const Good *g = &g_array_index(b->goods, Good, k);
			g_autofree gchar *line = NULL;
			CraftItemStack st = { j->want, 0, 0, 0 };
			guint left = j->count;
			guint most = craft_item_registry_get(self->items, j->want)->max_stack;

			/* worth: price a piece, times how many, and half again */
			if (g->item != j->want || j->coins * 2 * (gint64)g->count < g->price * 3 * (gint64)j->count)
				continue;
			while (left > 0)
			{
				st.count = (guint16)MIN(left, MAX(most, 1u));
				left -= st.count;
				craft_storage_add(self, j->poster, &st);
			}
			line = g_strdup_printf("Someone from town did your job #%u: %u %s wait at a job board.", j->id, j->count,
			                       item_name(self, j->want));
			tell(self, j->poster, line);
			/* the bank is the worker: the coins leave the world again */
			g_free(j->worker);
			j->worker = g_strdup("@bank");
			finish(self, j, 2, "job done in town");
			i = b->jobs->len;
			break;
		}
	}
	/* 2. someone in town needs something */
	g_hash_table_iter_init(&iter, self->sessions);
	while (b->goods->len > 0 && g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;
		gint middle[2];
		g_autofree gchar *who = NULL;
		const Good *g;
		Job *j;

		if (b->jobs->len >= MAX_JOBS || !craft_residents_poster(self, s->pos[0], s->pos[2], TOWN_REACH, middle, &who))
			continue;
		/* one up in each town at a time */
		for (i = 0; i < b->jobs->len; i++)
		{
			const Job *o = g_ptr_array_index(b->jobs, i);

			if (o->town && o->dest[0] == middle[0] && o->dest[1] == middle[1])
				break;
		}
		if (i < b->jobs->len)
			continue;
		g = &g_array_index(b->goods, Good, g_random_int_range(0, (gint32)b->goods->len));
		if (!craft_economy_transfer(self, "@bank", CRAFT_ECONOMY_HELD, g->price, "town job", NULL))
			continue;
		j = g_new0(Job, 1);
		j->id = b->next_id++;
		j->kind = JOB_FETCH;
		j->town = TRUE;
		j->poster = g_steal_pointer(&who);
		j->text = g_strdup("");
		j->coins = g->price;
		j->want = g->item;
		j->count = g->count;
		j->dest[0] = middle[0];
		j->dest[1] = middle[1];
		j->limit = DAY;
		j->until = b->clock + OPEN_DAYS * DAY;
		j->expires = j->until;
		g_mutex_lock(&b->lock);
		g_ptr_array_add(b->jobs, j);
		g_mutex_unlock(&b->lock);
	}
}

/* ── the tick ────────────────────────────────────────────────────────── */

/**
 * craft_jobs_tick: (skip)
 * @self: the server
 *
 * The global tick: the clock, time limits, what is owed, and the board's
 * window for players who have it open.
 */
void
craft_jobs_tick(
	CraftServer *self
){
	CraftJobs *b = self->jobs;
	GHashTableIter iter;
	gpointer v;
	gint64 step;
	guint i;

	if (b == NULL)
		return;
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;

		/* twice a second at most, however often they ask: it can be long */
		if ((!s->board_open && !s->board_dirty) || self->ticks - s->board_sent < self->tick_rate / 2)
			continue;
		craft_jobs_send(self, s, s->board_open);
		s->board_sent = self->ticks;
		s->board_open = FALSE;
		s->board_dirty = FALSE;
	}
	if (++b->ticks < MAX(self->tick_rate, 1u))
		return;
	b->ticks = 0;
	step = 1 + g_atomic_int_exchange(&b->skip, 0);
	b->clock += step;
	for (i = b->jobs->len; i-- > 0;)
	{
		Job *j = g_ptr_array_index(b->jobs, i);
		g_autofree gchar *line = NULL;

		/* done, says the worker: the poster's days run only while they are
		 * here to look at it, and they hear of it when they come */
		if (j->state == JOB_DONE)
		{
			if (session_of(self, j->poster) == NULL)
			{
				j->told = FALSE;
				j->until += step;
				j->absent += step;
				if (j->absent >= ABSENT_DAYS * DAY)
				{
					j->state = JOB_DISPUTED;
					craft_claims_audit(self, "job %u: %s has not been here to approve %s: an operator decides", j->id, j->poster,
					                   j->worker);
				}
				continue;
			}
			if (!j->told)
			{
				g_autofree gchar *news = g_strdup_printf("%s says your job #%u is done: /job approve %u, or /job dispute %u.",
				                                         j->worker, j->id, j->id, j->id);

				j->told = TRUE;
				tell(self, j->poster, news);
			}
		}
		if (b->clock < j->until || j->state == JOB_DISPUTED)
			continue;
		if (j->state == JOB_OPEN)
		{
			line = g_strdup_printf("Nobody took your job #%u: its reward is back with you.", j->id);
			tell(self, j->poster, line);
			finish(self, j, 0, "job not taken");
		}
		else if (j->state == JOB_TAKEN)
		{
			line = g_strdup_printf("Job #%u ran out of time and is open again.", j->id);
			tell(self, j->worker, line);
			tell(self, j->poster, line);
			reopen(self, j);
		}
		else
		{
			line = g_strdup_printf("Job #%u was not answered in time, so it is approved.", j->id);
			tell(self, j->worker, line);
			tell(self, j->poster, line);
			finish(self, j, 2, "job approved by time");
		}
	}
	if (b->clock % 5 == 0)
		pay_owed(self);
	if (b->clock / DAY != b->town_day)
	{
		b->town_day = b->clock / DAY;
		town_day(self);
	}
	craft_rent_second(self);
}

/* ── the command ─────────────────────────────────────────────────────── */

/* a typed line made safe to keep and show */
static gchar *
clean(
	gchar **words,
	gint    n
){
	GString *out = g_string_new(NULL);
	gint i;

	for (i = 0; i < n; i++)
	{
		const gchar *p;

		if (i > 0 && out->len < MAX_TEXT)
			g_string_append_c(out, ' ');
		for (p = words[i]; *p != '\0' && out->len < MAX_TEXT; p = g_utf8_next_char(p))
		{
			gunichar c = g_utf8_get_char_validated(p, -1);

			if (c == (gunichar)-1 || c == (gunichar)-2)
				break;
			if (g_unichar_isprint(c))
				g_string_append_unichar(out, c);
		}
	}
	return g_string_free(out, FALSE);
}

static gboolean
number(
	const gchar *text,
	gint64       least,
	gint64       most,
	gint64      *out
){
	return text != NULL && g_ascii_string_to_signed(text, 10, least, most, out, NULL);
}

/* posting: every refusal comes before anything is taken */
static void
post(
	CraftServer  *self,
	CraftSession *from,
	gint          argc,
	gchar       **argv
){
	CraftJobs *b = self->jobs;
	CraftItemStack held = *craft_inventory_get(from->inventory, from->selected);
	gint64 cap = craft_config_get_int(self->config, "server.economy.transfer_cap");
	gint64 coins = 0;
	gint64 v = 0;
	gboolean by_item;
	guint mine = 0;
	guint i;
	gint at = 2;
	Job *j;
	JobKind kind;
	g_autofree gchar *why = NULL;

	for (kind = 0; kind < N_KINDS; kind++)
		if (argc >= 2 && g_strcmp0(argv[0], kind_names[kind]) == 0)
			break;
	by_item = (argc >= 2 && g_strcmp0(argv[1], "held") == 0);
	if (kind == N_KINDS || (!by_item && !number(argv[1], 1, cap > 0 ? cap : G_GINT64_CONSTANT(1000000000), &coins)))
	{
		say(self, from, "job: post fetch REWARD ITEM COUNT [words], post deliver COINS X Z [PLAYER] (the goods in your hand), "
		    "post build REWARD words, post other REWARD words; REWARD is coins, or 'held' for what is in your hand");
		return;
	}
	for (i = 0; i < b->jobs->len; i++)
	{
		const Job *o = g_ptr_array_index(b->jobs, i);

		mine += (!o->town && g_ascii_strcasecmp(o->poster, from->name) == 0);
	}
	if (mine >= MAX_POSTED || b->jobs->len >= MAX_JOBS)
	{
		say(self, from, "job: %s", mine >= MAX_POSTED ? "you have ten jobs up already" : "the board is full");
		return;
	}
	if ((by_item || kind == JOB_DELIVER) && craft_item_stack_is_empty(&held))
	{
		say(self, from, "job: hold %s first", by_item ? "the reward" : "the goods to deliver");
		return;
	}
	if (by_item && kind == JOB_DELIVER)
	{
		say(self, from, "job: a delivery pays coins (your hand holds the goods)");
		return;
	}
	j = g_new0(Job, 1);
	j->kind = kind;
	j->limit = 2 * DAY;
	if (kind == JOB_FETCH)
	{
		j->want = (argc >= 4) ? craft_item_registry_lookup(self->items, argv[2]) : CRAFT_ITEM_NONE;
		if (j->want == CRAFT_ITEM_NONE || !number(argv[3], 1, 2304, &v))
		{
			say(self, from, "job: post fetch REWARD ITEM COUNT: an item's name (as the recipe book has it) and 1 to 2304");
			job_free(j);
			return;
		}
		j->count = (guint)v;
		at = 4;
	}
	else if (kind == JOB_DELIVER)
	{
		gint64 x;
		gint64 z;

		if (argc < 4 || !number(argv[2], -1900000, 1900000, &x) || !number(argv[3], -1900000, 1900000, &z) ||
		    (argc >= 5 && !craft_claim_name_is_valid(argv[4])))
		{
			say(self, from, "job: post deliver COINS X Z [PLAYER]");
			job_free(j);
			return;
		}
		j->dest[0] = (gint)x;
		j->dest[1] = (gint)z;
		j->receiver = g_strdup(argc >= 5 ? argv[4] : from->name);
		at = 5;
		if (craft_storage_count(self, j->receiver) >= MAX_KEPT)
		{
			say(self, from, "job: %s has too much waiting at the board already", j->receiver);
			job_free(j);
			return;
		}
	}
	else if (argc < 3)
	{
		say(self, from, "job: say what is to be done");
		job_free(j);
		return;
	}
	j->text = clean(argv + MIN(at, argc), MAX(argc - at, 0));
	/* the reward is handed over now, or there is no job */
	if (!by_item && !craft_economy_transfer(self, from->name, CRAFT_ECONOMY_HELD, coins, "job reward held", &why))
	{
		say(self, from, "job: %s", why);
		job_free(j);
		return;
	}
	j->coins = coins;
	if (by_item || kind == JOB_DELIVER)
	{
		if (by_item)
			j->reward = held;
		else
			j->cargo = held;
		craft_inventory_set(from->inventory, from->selected, NULL);
		from->inv_dirty = TRUE;
	}
	j->id = b->next_id++;
	j->poster = g_strdup(from->name);
	j->until = b->clock + OPEN_DAYS * DAY;
	j->expires = j->until;
	from->board_moved = TRUE;
	g_mutex_lock(&b->lock);
	g_ptr_array_add(b->jobs, j);
	g_mutex_unlock(&b->lock);
	say(self, from, "Job #%u is up; its reward is held by the board.", j->id);
}

static void
list(
	CraftServer  *self,
	CraftSession *from
){
	CraftJobs *b = self->jobs;
	guint i;
	guint n = 0;

	for (i = b->jobs->len; i-- > 0 && n < 20;)
	{
		const Job *j = g_ptr_array_index(b->jobs, i);
		g_autofree gchar *work = work_text(self, j);
		g_autofree gchar *pays = reward_text(self, j);

		say(self, from, "#%u [%s] %s: %s, pays %s%s%s", j->id, state_names[j->state], j->poster, work, pays,
		    j->worker != NULL ? ", taken by " : "", j->worker != NULL ? j->worker : "");
		n++;
	}
	if (n == 0)
		say(self, from, "job: nothing on the board");
}

/* a player's say on one job */
static void
on_job(
	CraftServer  *self,
	CraftSession *from,
	gboolean      op,
	const gchar  *sub,
	Job          *j,
	const gchar  *arg,
	gboolean      at_board
){
	CraftJobs *b = self->jobs;
	const gchar *me = (from != NULL) ? from->name : NULL;
	gboolean poster = me != NULL && !j->town && g_ascii_strcasecmp(j->poster, me) == 0;
	gboolean worker = me != NULL && j->worker != NULL && g_ascii_strcasecmp(j->worker, me) == 0;
	guint id = j->id;
	g_autofree gchar *line = NULL;

	if (g_strcmp0(sub, "rule") == 0)
	{
		guint share = (g_strcmp0(arg, "worker") == 0) ? 2 : (g_strcmp0(arg, "split") == 0) ? 1 : 0;

		if (!op)
			say(self, from, "job: operators only");
		else if (share == 0 && g_strcmp0(arg, "poster") != 0)
			say(self, from, "job: rule ID worker, poster or split");
		/* its own poster or worker does not judge it, operator or not */
		else if (poster || worker)
			say(self, from, "job: it is yours: another operator decides");
		else if (j->state != JOB_DISPUTED)
			say(self, from, "job: #%u is not disputed", id);
		else
		{
			line = g_strdup_printf("An operator settled job #%u: %s.", id,
			                       share == 2 ? "the worker is paid" : share == 1 ? "it is split" : "the poster keeps the reward");
			tell(self, j->poster, line);
			tell(self, j->worker, line);
			finish(self, j, share, "job ruled");
			say(self, from, "job: #%u settled", id);
		}
	}
	else if (me == NULL)
		say(self, from, "job: players only");
	else if (g_strcmp0(sub, "take") == 0)
	{
		CraftItemStack parcel = { craft_item_registry_lookup(self->items, "parcel"), 1, 0, 0 };
		guint doing = 0;
		guint i;

		for (i = 0; i < b->jobs->len; i++)
		{
			const Job *o = g_ptr_array_index(b->jobs, i);

			doing += (o->worker != NULL && g_ascii_strcasecmp(o->worker, me) == 0);
		}
		if (!at_board)
			say(self, from, "job: stand within five blocks of a job board");
		else if (poster)
			say(self, from, "job: it is your own");
		else if (j->state != JOB_OPEN)
			say(self, from, "job: #%u is taken", id);
		else if (has_given_up(j, me))
			say(self, from, "job: you had #%u once: it is someone else's turn", id);
		else if (doing >= MAX_TAKEN)
			say(self, from, "job: you have three already");
		else
		{
			if (j->kind == JOB_DELIVER)
			{
				do
					j->token = g_random_int();
				while (j->token == 0);
				parcel.data = j->token;
				if (parcel.item == CRAFT_ITEM_NONE || craft_inventory_add(from->inventory, &parcel) > 0)
				{
					j->token = 0;
					say(self, from, "job: make room for the parcel first");
					return;
				}
				from->inv_dirty = TRUE;
				from->board_moved = TRUE;
			}
			j->worker = g_strdup(me);
			j->state = JOB_TAKEN;
			j->until = b->clock + j->limit;
			line = g_strdup_printf("%s took your job #%u.", me, id);
			tell(self, j->poster, line);
			say(self, from, "Job #%u is yours; you have %" G_GINT64_FORMAT " minutes.", id, j->limit / 60);
		}
	}
	else if (g_strcmp0(sub, "drop") == 0)
	{
		if (!worker || (j->state != JOB_TAKEN && j->state != JOB_DONE))
			say(self, from, "job: you are not doing #%u", id);
		else
		{
			line = g_strdup_printf("%s gave up your job #%u: it is open again.", me, id);
			tell(self, j->poster, line);
			reopen(self, j);
			if (from != NULL)
				from->board_moved = TRUE;
			say(self, from, "job: #%u is open again", id);
		}
	}
	else if (g_strcmp0(sub, "done") == 0)
	{
		if (!worker || j->state != JOB_TAKEN)
			say(self, from, "job: you are not doing #%u", id);
		else if (j->kind == JOB_FETCH)
		{
			/* plain things only, or a broken tool would pass for a new one */
			guint have = 0;
			guint left = j->count;
			guint i;

			for (i = 0; i < craft_inventory_get_size(from->inventory); i++)
			{
				const CraftItemStack *st = craft_inventory_get(from->inventory, i);

				if (!craft_item_stack_is_empty(st) && st->item == j->want && st->damage == 0 && st->data == 0)
					have += st->count;
			}
			if (!at_board)
				say(self, from, "job: hand it in at a job board");
			else if (have < j->count)
				say(self, from, "job: you have %u of %u %s", have, j->count, item_name(self, j->want));
			else
			{
				for (i = 0; i < craft_inventory_get_size(from->inventory) && left > 0; i++)
				{
					CraftItemStack st = *craft_inventory_get(from->inventory, i);
					CraftItemStack part = st;

					if (craft_item_stack_is_empty(&st) || st.item != j->want || st.damage != 0 || st.data != 0)
						continue;
					part.count = (guint16)MIN(left, (guint)st.count);
					st.count = (guint16)(st.count - part.count);
					left -= part.count;
					craft_inventory_set(from->inventory, i, st.count > 0 ? &st : NULL);
					if (!j->town)
						craft_storage_add(self, j->poster, &part);
				}
				from->inv_dirty = TRUE;
				from->board_moved = TRUE;
				line = g_strdup_printf("%s did your job #%u: %u %s wait at a job board.", me, id, j->count, item_name(self, j->want));
				if (!j->town)
					tell(self, j->poster, line);
				finish(self, j, 2, "job done");
				say(self, from, "Done: job #%u paid (an item reward waits: /job collect).", id);
			}
		}
		else if (j->kind == JOB_DELIVER)
		{
			if (hypot(from->pos[0] - (j->dest[0] + 0.5), from->pos[2] - (j->dest[1] + 0.5)) > ARRIVE)
				say(self, from, "job: it goes to %d %d", j->dest[0], j->dest[1]);
			else if (!take_parcel(self, from, j->token))
				say(self, from, "job: you do not have its parcel");
			else
			{
				from->board_moved = TRUE;
				line = g_strdup_printf("%s delivered job #%u: the goods wait at a job board.", me, id);
				tell(self, j->poster, line);
				if (g_ascii_strcasecmp(j->receiver, j->poster) != 0)
					tell(self, j->receiver, line);
				finish(self, j, 2, "job done");
				say(self, from, "Delivered: job #%u paid.", id);
			}
		}
		else
		{
			j->state = JOB_DONE;
			/* the poster is told by the tick, now or when they are here */
			j->until = b->clock + REVIEW_DAYS * DAY;
			j->absent = 0;
			j->told = FALSE;
			say(self, from, "job: %s has three days of play to answer", j->poster);
		}
	}
	else if (!poster)
		say(self, from, "job: #%u is not yours", id);
	else if (g_strcmp0(sub, "approve") == 0)
	{
		if (j->state == JOB_OPEN || (j->kind != JOB_BUILD && j->kind != JOB_OTHER))
			say(self, from, "job: #%u has nothing to approve", id);
		else
		{
			line = g_strdup_printf("%s approved job #%u: you are paid.", me, id);
			tell(self, j->worker, line);
			finish(self, j, 2, "job approved");
			say(self, from, "job: #%u approved and paid", id);
		}
	}
	else if (g_strcmp0(sub, "dispute") == 0)
	{
		if (j->state != JOB_DONE)
			say(self, from, "job: #%u is not waiting for you", id);
		else
		{
			j->state = JOB_DISPUTED;
			line = g_strdup_printf("%s disputes job #%u: an operator will decide.", me, id);
			tell(self, j->worker, line);
			say(self, from, "job: an operator will decide #%u; its reward stays held", id);
			craft_claims_audit(self, "job %u is disputed: %s against %s", id, me, j->worker);
		}
	}
	else if (g_strcmp0(sub, "cancel") == 0)
	{
		if (j->state != JOB_OPEN)
			say(self, from, "job: #%u is taken: it can be cancelled when it is open", id);
		else
		{
			finish(self, j, 0, "job cancelled");
			say(self, from, "job: #%u is down (things you handed over: /job collect)", id);
		}
	}
	else
		say(self, from, "job: list, post, take, done, drop, approve, dispute, cancel, collect");
}

/**
 * craft_jobs_command: (skip)
 * @self: the server
 * @from: (nullable): who typed it (%NULL: the console)
 * @op: whether they are an operator
 * @argc: words after "job"
 * @argv: the words
 *
 * The global tick: /job.
 */
void
craft_jobs_command(
	CraftServer   *self,
	CraftSession  *from,
	gboolean       op,
	gint           argc,
	gchar        **argv
){
	const gchar *sub = (argc > 0) ? argv[0] : "list";
	gboolean at_board = from != NULL && craft_economy_near_block(self, from, "job_board", BOARD_REACH);
	gint64 id = 0;

	if (from != NULL)
		from->board_dirty = TRUE;
	if (g_strcmp0(sub, "list") == 0)
		list(self, from);
	else if (g_strcmp0(sub, "post") == 0 || g_strcmp0(sub, "collect") == 0)
	{
		if (from == NULL || from->dead)
			say(self, from, "job: players only");
		else if (!at_board)
			say(self, from, "job: stand within five blocks of a job board");
		else if (sub[0] == 'p')
			post(self, from, argc - 1, argv + 1);
		else
		{
			guint taken;
			guint left = collect(self, from, &taken);

			from->board_moved |= (taken > 0);
			if (taken == 0 && left == 0)
				say(self, from, "job: nothing is kept for you");
			else
				say(self, from, "job: took %u stacks%s", taken, left > 0 ? "; your pockets are full, the rest stays" : "");
		}
	}
	else if (argc < 2 || !number(argv[1][0] == '@' ? argv[1] + 1 : argv[1], 1, G_MAXUINT32, &id))
		say(self, from, "job: list, post, collect; take, done, drop, approve, dispute or cancel and a job's number");
	else
	{
		Job *j = find(self->jobs, (guint)id);

		if (j == NULL)
			say(self, from, "job: there is no #%u", (guint)id);
		else if (from != NULL && from->dead)
			say(self, from, "job: not now");
		else
			on_job(self, from, op, sub, j, argc >= 3 ? argv[2] : NULL, at_board);
	}
}

/* ── what the client and the portal see ──────────────────────────────── */

/**
 * craft_jobs_send: (skip)
 * @self: the server
 * @s: a player
 * @open: whether their board window opens (else it is only brought up to date)
 *
 * The global tick: a BOARD packet with the jobs, the places to rent, what
 * is kept for them and their balance.
 */
void
craft_jobs_send(
	CraftServer  *self,
	CraftSession *s,
	gboolean      open
){
	CraftJobs *b = self->jobs;
	g_autofree gchar *key = g_ascii_strdown(s->name, -1);
	GVariantBuilder jobs;
	GVariantBuilder kept;
	GArray *a;
	guint rows = 0;
	guint i;

	g_variant_builder_init(&jobs, G_VARIANT_TYPE("a(uyyssssx)"));
	g_variant_builder_init(&kept, G_VARIANT_TYPE("a(su)"));
	g_mutex_lock(&b->lock);
	for (i = b->jobs->len; i-- > 0;)
	{
		const Job *j = g_ptr_array_index(b->jobs, i);
		gboolean mine = g_ascii_strcasecmp(j->poster, s->name) == 0 || (j->worker != NULL && g_ascii_strcasecmp(j->worker, s->name) == 0);
		g_autofree gchar *work = NULL;
		g_autofree gchar *pays = NULL;

		if (!mine && rows++ >= MAX_ROWS)
			continue;
		work = work_text(self, j);
		pays = reward_text(self, j);
		g_variant_builder_add(&jobs, "(uyyssssx)", j->id, (guchar)j->kind, (guchar)j->state, j->poster,
		                      j->worker != NULL ? j->worker : "", work, pays, MAX(j->until - b->clock, (gint64)0));
	}
	a = g_hash_table_lookup(b->storage, key);
	for (i = 0; a != NULL && i < a->len && i < 256; i++)
	{
		const CraftItemStack *st = &g_array_index(a, CraftItemStack, i);

		g_variant_builder_add(&kept, "(su)", item_name(self, st->item), (guint)st->count);
	}
	g_mutex_unlock(&b->lock);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_BOARD, "(bxa(uyyssssx)@a(ussssxuxxs)a(su))", open,
	                                              craft_economy_balance(self, s->name), &jobs, craft_rent_describe(self, s),
	                                              &kept));
}

/**
 * craft_jobs_html: (skip)
 * @self: the server
 *
 * Any thread (the portal).
 *
 * Returns: (transfer full): the board as a table, everything escaped
 */
gchar *
craft_jobs_html(
	CraftServer *self
){
	CraftJobs *b = self->jobs;
	GString *out = g_string_new("<table class=\"table\"><tr><th>#</th><th>By</th><th>Work</th><th>Pays</th><th>State</th></tr>\n");
	guint i;

	g_mutex_lock(&b->lock);
	for (i = b->jobs->len; i-- > 0;)
	{
		const Job *j = g_ptr_array_index(b->jobs, i);
		g_autofree gchar *work = work_text(self, j);
		g_autofree gchar *pays = reward_text(self, j);
		g_autofree gchar *row = g_markup_printf_escaped("<tr><td>%u</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td></tr>\n",
		                                                j->id, j->poster, work, pays, state_names[j->state]);

		g_string_append(out, row);
	}
	if (b->jobs->len == 0)
		g_string_append(out, "<tr><td colspan=\"5\">Nothing on the board.</td></tr>\n");
	g_mutex_unlock(&b->lock);
	g_string_append(out, "</table>\n");
	return g_string_free(out, FALSE);
}

/* ── saving ──────────────────────────────────────────────────────────── */

static void
put_text(
	GString     *out,
	const gchar *text
){
	const gchar *c;

	g_string_append_c(out, '"');
	for (c = text; c != NULL && *c != '\0'; c++)
	{
		if (*c == '"' || *c == '\\')
			g_string_append_c(out, '\\');
		if ((guchar)*c >= 0x20 && *c != 0x7f)
			g_string_append_c(out, *c);
	}
	g_string_append_c(out, '"');
}

static void
put_stack(
	CraftServer          *self,
	GString              *out,
	const CraftItemStack *st
){
	g_string_append_printf(out, "[\"%s\", %u, %u, %u]", item_name(self, st->item), (guint)st->count, (guint)st->damage, st->data);
}

static const gchar *
get_text(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = yaml_mapping_get_member(m, key);

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(n) : NULL;
}

static gint64
get_number(
	YamlMapping *m,
	const gchar *key,
	gint64       least,
	gint64       most
){
	const gchar *t = get_text(m, key);

	return CLAMP((t != NULL) ? g_ascii_strtoll(t, NULL, 10) : 0, least, most);
}

static gboolean
get_stack(
	CraftServer    *self,
	YamlSequence   *q,
	CraftItemStack *st
){
	const gchar *name;

	memset(st, 0, sizeof *st);
	if (q == NULL || yaml_sequence_get_length(q) != 4)
		return FALSE;
	name = yaml_sequence_get_string_element(q, 0);
	st->item = (name != NULL) ? craft_item_registry_lookup(self->items, name) : CRAFT_ITEM_NONE;
	st->count = (guint16)CLAMP(yaml_sequence_get_int_element(q, 1), 0, G_MAXUINT16);
	st->damage = (guint16)CLAMP(yaml_sequence_get_int_element(q, 2), 0, G_MAXUINT16);
	st->data = (guint32)CLAMP(yaml_sequence_get_int_element(q, 3), 0, (gint64)G_MAXUINT32);
	return !craft_item_stack_is_empty(st);
}

/*
 * A stack that is @who's by economy.yaml goes to their storage; one of an
 * item this server does not know is kept as a line for the next start.
 */
static void
restore(
	CraftServer  *self,
	const gchar  *who,
	YamlSequence *q
){
	CraftItemStack st;
	const gchar *name;

	if (get_stack(self, q, &st))
	{
		craft_storage_add(self, who, &st);
		return;
	}
	if (q == NULL || yaml_sequence_get_length(q) != 4)
		return;
	name = yaml_sequence_get_string_element(q, 0);
	if (name == NULL || name[0] == '\0' || strlen(name) > 64 || strpbrk(name, "\"\\\n") != NULL ||
	    craft_item_registry_lookup(self->items, name) != CRAFT_ITEM_NONE || self->jobs->unknown->len >= 100000)
		return;
	g_ptr_array_add(self->jobs->unknown, g_strdup_printf("[\"%s\", [\"%s\", %" G_GINT64_FORMAT ", %" G_GINT64_FORMAT ", %"
	                G_GINT64_FORMAT "]]", who, name, (gint64)yaml_sequence_get_int_element(q, 1),
	                (gint64)yaml_sequence_get_int_element(q, 2), (gint64)yaml_sequence_get_int_element(q, 3)));
}

/**
 * craft_jobs_save: (skip)
 * @self: the server
 * @out: economy.yaml so far
 *
 * The global phase: adds the board, storage and what is owed.
 */
void
craft_jobs_save(
	CraftServer *self,
	GString     *out
){
	CraftJobs *b = self->jobs;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint i;

	g_mutex_lock(&b->lock);
	g_string_append_printf(out, "clock: %" G_GINT64_FORMAT "\ntown-day: %" G_GINT64_FORMAT "\nnext-job: %u\njobs:\n", b->clock,
	                       b->town_day, b->next_id);
	for (i = 0; i < b->jobs->len; i++)
	{
		const Job *j = g_ptr_array_index(b->jobs, i);

		g_string_append_printf(out, "  - id: %u\n    kind: %s\n    state: %s\n    town: %s\n    poster: ", j->id, kind_names[j->kind],
		                       state_names[j->state], j->town ? "true" : "false");
		put_text(out, j->poster);
		if (j->worker != NULL)
		{
			g_string_append(out, "\n    worker: ");
			put_text(out, j->worker);
		}
		if (j->receiver != NULL)
		{
			g_string_append(out, "\n    receiver: ");
			put_text(out, j->receiver);
		}
		g_string_append(out, "\n    text: ");
		put_text(out, j->text);
		g_string_append_printf(out, "\n    coins: %" G_GINT64_FORMAT "\n    dest-x: %d\n    dest-z: %d\n    token: %u\n    limit: %"
		                       G_GINT64_FORMAT "\n    until: %" G_GINT64_FORMAT "\n    expires: %" G_GINT64_FORMAT
		                       "\n    absent: %" G_GINT64_FORMAT "\n", j->coins, j->dest[0], j->dest[1], j->token, j->limit, j->until,
		                       j->expires, j->absent);
		if (j->gave_up != NULL)
			g_string_append_printf(out, "    gave-up: \"%s\"\n", j->gave_up->str);
		if (j->kind == JOB_FETCH)
			g_string_append_printf(out, "    want: \"%s\"\n    count: %u\n", item_name(self, j->want), j->count);
		if (!craft_item_stack_is_empty(&j->reward))
		{
			g_string_append(out, "    reward: ");
			put_stack(self, out, &j->reward);
			g_string_append_c(out, '\n');
		}
		if (!craft_item_stack_is_empty(&j->cargo))
		{
			g_string_append(out, "    cargo: ");
			put_stack(self, out, &j->cargo);
			g_string_append_c(out, '\n');
		}
	}
	g_string_append(out, "owed:\n");
	for (i = 0; i < b->owed->len; i++)
	{
		const Owed *o = g_ptr_array_index(b->owed, i);

		g_string_append(out, "  - to: ");
		put_text(out, o->to);
		g_string_append_printf(out, "\n    coins: %" G_GINT64_FORMAT "\n    why: ", o->amount);
		put_text(out, o->why);
		g_string_append(out, o->currency == CRAFT_CURRENCY_LIBRECOIN ? "\n    currency: librecoin\n" : "\n");
	}
	g_string_append(out, "storage:\n");
	g_hash_table_iter_init(&iter, b->storage);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		GArray *a = v;

		g_string_append(out, "  ");
		put_text(out, k);
		g_string_append(out, ":\n");
		for (i = 0; i < a->len; i++)
		{
			g_string_append(out, "    - ");
			put_stack(self, out, &g_array_index(a, CraftItemStack, i));
			g_string_append_c(out, '\n');
		}
	}
	/* things of items there are none of now (a mod left out?): kept as they came */
	g_string_append(out, "unknown:\n");
	for (i = 0; i < b->unknown->len; i++)
		g_string_append_printf(out, "  - %s\n", (const gchar *)g_ptr_array_index(b->unknown, i));
	g_mutex_unlock(&b->lock);
}

/**
 * craft_jobs_load: (skip)
 * @self: the server
 * @top: economy.yaml
 *
 * Starting: the board as it was.  A job that makes no sense is left out
 * with a message; the coins held for it go to whoever posted it.
 */
void
craft_jobs_load(
	CraftServer *self,
	YamlMapping *top
){
	CraftJobs *b = self->jobs;
	YamlSequence *list_ = yaml_mapping_get_sequence_member(top, "jobs");
	YamlSequence *owed = yaml_mapping_get_sequence_member(top, "owed");
	YamlMapping *storage = yaml_mapping_get_mapping_member(top, "storage");
	YamlSequence *unknown = yaml_mapping_get_sequence_member(top, "unknown");
	guint i;
	guint k;

	b->clock = get_number(top, "clock", 0, G_MAXINT64 / 4);
	b->town_day = get_number(top, "town-day", 0, G_MAXINT64 / 4);
	b->next_id = (guint)get_number(top, "next-job", 1, G_MAXUINT32 - 1);
	for (i = 0; list_ != NULL && i < yaml_sequence_get_length(list_) && b->jobs->len < MAX_JOBS; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list_, i);
		Job *j;
		const gchar *kind;
		const gchar *state;
		const gchar *want;
		YamlSequence *reward;
		YamlSequence *cargo;
		gboolean ok;

		if (m == NULL)
			continue;
		j = g_new0(Job, 1);
		kind = get_text(m, "kind");
		state = get_text(m, "state");
		for (k = 0; k < N_KINDS && g_strcmp0(kind, kind_names[k]) != 0; k++)
			;
		j->kind = (JobKind)k;
		for (k = 0; k < N_STATES && g_strcmp0(state, state_names[k]) != 0; k++)
			;
		j->state = (JobState)k;
		j->id = (guint)get_number(m, "id", 0, G_MAXUINT32 - 1);
		j->town = g_strcmp0(get_text(m, "town"), "true") == 0;
		j->poster = g_strdup(get_text(m, "poster"));
		j->worker = g_strdup(get_text(m, "worker"));
		j->receiver = g_strdup(get_text(m, "receiver"));
		j->text = g_strdup(get_text(m, "text") != NULL ? get_text(m, "text") : "");
		j->coins = get_number(m, "coins", 0, G_GINT64_CONSTANT(1000000000000));
		j->dest[0] = (gint)get_number(m, "dest-x", -1900000, 1900000);
		j->dest[1] = (gint)get_number(m, "dest-z", -1900000, 1900000);
		j->token = (guint32)get_number(m, "token", 0, G_MAXUINT32);
		j->limit = get_number(m, "limit", 60, 100 * DAY);
		j->until = get_number(m, "until", 0, b->clock + 100 * DAY);
		want = get_text(m, "want");
		j->want = (want != NULL) ? craft_item_registry_lookup(self->items, want) : CRAFT_ITEM_NONE;
		j->count = (guint)get_number(m, "count", 0, 2304);
		j->expires = get_number(m, "expires", 0, b->clock + 100 * DAY);
		j->absent = get_number(m, "absent", 0, ABSENT_DAYS * DAY);
		if (get_text(m, "gave-up") != NULL && strpbrk(get_text(m, "gave-up"), "\"\\\n") == NULL)
			j->gave_up = g_string_new(get_text(m, "gave-up"));
		reward = yaml_mapping_get_sequence_member(m, "reward");
		cargo = yaml_mapping_get_sequence_member(m, "cargo");
		ok = (reward == NULL || get_stack(self, reward, &j->reward)) && (cargo == NULL || get_stack(self, cargo, &j->cargo)) &&
		     j->poster != NULL && (j->town || craft_claim_name_is_valid(j->poster)) && j->id != 0 && find(b, j->id) == NULL &&
		     j->kind < N_KINDS && j->state < N_STATES && (j->worker == NULL || craft_claim_name_is_valid(j->worker)) &&
		     (j->state == JOB_OPEN) == (j->worker == NULL) && (j->kind != JOB_FETCH || (j->want != CRAFT_ITEM_NONE && j->count > 0)) &&
		     (j->kind != JOB_DELIVER || (j->receiver != NULL && craft_claim_name_is_valid(j->receiver)));
		if (!ok)
		{
			g_message("librecraft: economy.yaml: job %u makes no sense and was left out", j->id);
			if (j->poster != NULL && craft_claim_name_is_valid(j->poster) && !j->town)
			{
				craft_held_pay(self, j->poster, j->coins, "job lost");
				restore(self, j->poster, reward);
				restore(self, j->poster, cargo);
			}
			else
				craft_held_pay(self, "@bank", j->coins, "job lost");
			job_free(j);
			continue;
		}
		b->next_id = MAX(b->next_id, j->id + 1);
		g_ptr_array_add(b->jobs, j);
	}
	for (i = 0; owed != NULL && i < yaml_sequence_get_length(owed) && i < 100000; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(owed, i);
		const gchar *to = (m != NULL) ? get_text(m, "to") : NULL;

		if (to != NULL && (g_strcmp0(to, "@bank") == 0 || craft_claim_name_is_valid(to)))
			craft_held_pay_in(self, g_strcmp0(get_text(m, "currency"), "librecoin") == 0 ? CRAFT_CURRENCY_LIBRECOIN : CRAFT_CURRENCY_COIN, to,
			                  get_number(m, "coins", 0, G_GINT64_CONSTANT(1000000000000)), get_text(m, "why"));
	}
	for (i = 0; storage != NULL && i < yaml_mapping_get_size(storage); i++)
	{
		const gchar *who = yaml_mapping_get_key(storage, i);
		YamlSequence *q = yaml_mapping_get_sequence_member(storage, who);

		for (k = 0; q != NULL && craft_claim_name_is_valid(who) && k < yaml_sequence_get_length(q); k++)
			restore(self, who, yaml_sequence_get_sequence_element(q, k));
	}
	for (i = 0; unknown != NULL && i < yaml_sequence_get_length(unknown); i++)
	{
		YamlSequence *q = yaml_sequence_get_sequence_element(unknown, i);
		const gchar *who = (q != NULL && yaml_sequence_get_length(q) == 2) ? yaml_sequence_get_string_element(q, 0) : NULL;

		if (who != NULL && craft_claim_name_is_valid(who))
			restore(self, who, yaml_sequence_get_sequence_element(q, 1));
	}
}

/**
 * craft_jobs_goods_new: (skip)
 *
 * Returns: (transfer full): an empty list for craft_jobs_goods_add()
 */
GArray *
craft_jobs_goods_new(void)
{
	return g_array_new(FALSE, FALSE, sizeof(Good));
}

/**
 * craft_jobs_goods_add: (skip)
 * @self: the server
 * @list: goods
 * @path: a jobs file, the game's or a mod's
 * @strict: goods that are wrong are an error (a mod's), not left out
 * @error: return location for a #GError
 *
 * Adds what a file says townspeople ask for.  With an error nothing was.
 *
 * Returns: whether the file was right
 */
gboolean
craft_jobs_goods_add(
	CraftServer  *self,
	GArray       *list,
	const gchar  *path,
	gboolean      strict,
	GError      **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlNode *root;
	YamlSequence *goods;
	guint before = list->len;
	guint i;

	if (!yaml_parser_load_from_file(parser, path, error))
	{
		g_prefix_error(error, "%s: ", path);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	goods = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
	        ? yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "goods") : NULL;
	for (i = 0; goods != NULL && i < yaml_sequence_get_length(goods) && list->len < 1024; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(goods, i);
		const gchar *name = (m != NULL) ? get_text(m, "item") : NULL;
		Good g;

		g.item = (name != NULL) ? craft_item_registry_lookup(self->items, name) : CRAFT_ITEM_NONE;
		g.count = (m != NULL) ? (guint)get_number(m, "count", 0, 2304) : 0;
		g.price = (m != NULL) ? get_number(m, "price", 0, 1000000) : 0;
		if (g.item != CRAFT_ITEM_NONE && g.count != 0 && g.price != 0)
			g_array_append_val(list, g);
		else if (strict)
		{
			g_array_set_size(list, before);
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: goods %u (%s): an item, a count and a price", path, i + 1,
			            name != NULL ? name : "?");
			return FALSE;
		}
		else
			g_message("librecraft: jobs.yaml: goods %u (%s) left out", i + 1, name != NULL ? name : "?");
	}
	return TRUE;
}

/**
 * craft_jobs_set_goods: (skip)
 * @self: the server
 * @list: (transfer full): what townspeople ask for from now on
 */
void
craft_jobs_set_goods(
	CraftServer *self,
	GArray      *list
){
	CraftJobs *b = self->jobs;

	g_mutex_lock(&b->lock);
	g_array_unref(b->goods);
	b->goods = list;
	g_mutex_unlock(&b->lock);
}

/**
 * craft_jobs_init: (skip)
 * @self: the server (its items loaded)
 *
 * Reads data/jobs.yaml: what townspeople ask for and bring.
 */
void
craft_jobs_init(
	CraftServer *self
){
	CraftJobs *b = g_new0(CraftJobs, 1);
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "jobs.yaml", NULL);
	g_autoptr(GError) error = NULL;

	g_mutex_init(&b->lock);
	b->jobs = g_ptr_array_new_with_free_func(job_free);
	b->owed = g_ptr_array_new_with_free_func(owed_free);
	b->storage = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_array_unref);
	b->goods = craft_jobs_goods_new();
	b->unknown = g_ptr_array_new_with_free_func(g_free);
	b->next_id = 1;
	self->jobs = b;
	if (!craft_jobs_goods_add(self, b->goods, path, FALSE, &error))
		g_message("librecraft: %s", error->message);
}

/**
 * craft_jobs_free: (skip)
 * @self: the server
 */
void
craft_jobs_free(
	CraftServer *self
){
	CraftJobs *b = self->jobs;

	if (b == NULL)
		return;
	g_ptr_array_unref(b->jobs);
	g_ptr_array_unref(b->owed);
	g_hash_table_unref(b->storage);
	g_ptr_array_unref(b->unknown);
	g_array_unref(b->goods);
	g_mutex_clear(&b->lock);
	g_free(b);
	self->jobs = NULL;
}
