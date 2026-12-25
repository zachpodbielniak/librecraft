/* craft-let.c - compute let to other players (0.90)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A player offers so many TF of their graphics compute at a price for a
 * game hour, to everybody, their party or one player; for nothing, it is
 * shared.  Whoever takes some of it reaches the owner's racks over the net
 * as if they were their own, for their AI, as long as the lease runs.
 *
 * Money: an hour is paid ahead into what the ledger holds.  At its end the
 * owner gets the part of it their racks really were there for, the renter
 * the rest back.  Whoever cannot pay the next hour has no lease any more:
 * nobody ever owes anything.
 *
 * Rack space for servers of one's own is a place to rent (craft-rent.c): a
 * cage around racks, sealed and emptied into the tenant's storage as every
 * rented place is.
 *
 * Threads: offers and leases change on the global tick (commands, the
 * second) under the lock; region threads and the portal read them under it.
 */
#include "librecraft.h"

#include "craft-economy.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

#define MAX_LETS      (4096u)
#define OWNER_OFFERS  (16u)
#define RENTER_LEASES (8u)
#define MOST_TF       (1e9)
#define MOST_PRICE    (1000000)
#define MOST_COINS    (G_GINT64_CONSTANT(1000000000000))
#define PAGE          (12u)
/* Fix: CWE-843 - no player can be called this: "party" one can */
#define PARTY         "@party"
#define LOOK_EVERY    (5u)       /* seconds between looks at whether the renter reaches the racks */

typedef struct
{
	guint    id;
	gchar   *owner;        /* (owned) lower case */
	gchar   *shown;        /* (owned) */
	gchar   *to;           /* (owned) (nullable): one player, PARTY, or everybody */
	gdouble  tf;           /* all there is of it */
	gint64   price;        /* a game hour for each 10 TF */
	CraftCurrency currency;  /* (0.91) */
} Offer;

typedef struct
{
	guint    id;
	guint    offer;
	gchar   *owner;        /* (owned) lower case */
	gchar   *renter;       /* (owned) lower case */
	gchar   *shown;        /* (owned) the renter's name */
	gdouble  tf;
	gint64   price;        /* an hour, for all of it */
	CraftCurrency currency;  /* (0.91) */
	gint64   held;         /* paid ahead for this hour */
	guint    served;       /* seconds of this hour the racks were there */
	guint    missed;
	guint64  hours;        /* that are over */
	guint64  good;         /* seconds served in all, and missed: the owner's record */
	guint64  bad;
	gboolean ending;       /* not renewed when this hour is over */
	gboolean reached;      /* a machine of the renter's could use it, last time that was looked at */
	guint    age;          /* seconds, for that */
} Lease;

#define MOST_STARTS (10)   /* starts of the server after which an hour nobody came for goes back */

/* an hour of units in a rack, paid and not yet earned (0.93).  It is here and
 * not with the rack, so that it is always of the same moment as the ledger */
typedef struct
{
	gint64  key;           /* the bay's */
	gchar  *tenant;        /* (owned) */
	gint64  amount;
	guint   starts;        /* of the server since it was paid: a rack that is gone does not come for it */
} BayHeld;

struct _CraftLets
{
	GMutex     lock;
	GPtrArray *offers;     /* (element-type Offer) (owned) */
	GPtrArray *leases;     /* (element-type Lease) (owned) */
	GPtrArray *bays;       /* (element-type BayHeld) (owned) what tenants of rack units paid ahead (0.93) */
	guint      next_id;
	guint      hour;       /* seconds an hour that is paid for lasts */
};

static void
offer_free(
	gpointer data
){
	Offer *o = data;

	g_free(o->owner);
	g_free(o->shown);
	g_free(o->to);
	g_free(o);
}

static void
lease_free(
	gpointer data
){
	Lease *l = data;

	g_free(l->owner);
	g_free(l->renter);
	g_free(l->shown);
	g_free(l);
}

static void
bay_held_free(
	gpointer data
){
	BayHeld *b = data;

	g_free(b->tenant);
	g_free(b);
}

/**
 * craft_let_init: (skip)
 * @self: the server
 */
void
craft_let_init(
	CraftServer *self
){
	CraftLets *t = g_new0(CraftLets, 1);

	g_mutex_init(&t->lock);
	t->offers = g_ptr_array_new_with_free_func(offer_free);
	t->leases = g_ptr_array_new_with_free_func(lease_free);
	t->bays = g_ptr_array_new_with_free_func(bay_held_free);
	t->next_id = 1;
	t->hour = (guint)craft_config_get_int(self->config, "server.compute.lease_hour_seconds");
	self->lets = t;
}

/**
 * craft_let_free: (skip)
 * @self: the server, its regions stopped
 */
void
craft_let_free(
	CraftServer *self
){
	if (self->lets == NULL)
		return;
	g_ptr_array_unref(self->lets->offers);
	g_ptr_array_unref(self->lets->leases);
	g_ptr_array_unref(self->lets->bays);
	g_mutex_clear(&self->lets->lock);
	g_free(self->lets);
	self->lets = NULL;
}

/**
 * craft_let_bay_settle: (skip)
 * @self: the server
 * @key: a bay's key
 * @owner: (nullable): whose rack it is
 * @share: how much of the hour was served, 0 to 1
 *
 * Any thread.  The rack's owner gets what was served of what is held for
 * it, the tenant the rest; nothing, when nothing is held.
 */
void
craft_let_bay_settle(
	CraftServer *self,
	gint64       key,
	const gchar *owner,
	gdouble      share
){
	CraftLets *t = self->lets;
	BayHeld *b = NULL;
	gint64 due;
	guint i;

	if (t == NULL)
		return;
	g_mutex_lock(&t->lock);
	for (i = 0; i < t->bays->len && b == NULL; i++)
		if (((const BayHeld *)g_ptr_array_index(t->bays, i))->key == key)
			b = g_ptr_array_steal_index(t->bays, i);
	g_mutex_unlock(&t->lock);
	if (b == NULL)
		return;
	due = (owner != NULL) ? CLAMP((gint64)ceil((gdouble)b->amount * CLAMP(share, 0.0, 1.0)), 0, b->amount) : 0;
	if (due > 0)
		craft_held_pay(self, owner, due, "rack units");
	craft_held_pay(self, b->tenant, b->amount - due, "rack units not used");
	bay_held_free(b);
}

/**
 * craft_let_bay_wanted: (skip)
 * @self: the server
 * @key: a bay's key
 *
 * Any thread.  Its rack is there and somebody has the units: what is held
 * for them does not get old.
 */
void
craft_let_bay_wanted(
	CraftServer *self,
	gint64       key
){
	guint i;

	if (self->lets == NULL)
		return;
	g_mutex_lock(&self->lets->lock);
	for (i = 0; i < self->lets->bays->len; i++)
	{
		BayHeld *b = g_ptr_array_index(self->lets->bays, i);

		if (b->key == key)
			b->starts = 0;
	}
	g_mutex_unlock(&self->lets->lock);
}

/**
 * craft_let_bay_pay: (skip)
 * @self: the server
 * @key: a bay's key
 * @tenant: who pays
 * @amount: an hour's price
 * @why: (out) (optional) (transfer full): why not
 *
 * Any thread.  Takes an hour ahead and holds it.
 *
 * Returns: whether it could be paid
 */
gboolean
craft_let_bay_pay(
	CraftServer  *self,
	gint64        key,
	const gchar  *tenant,
	gint64        amount,
	gchar       **why
){
	CraftLets *t = self->lets;
	BayHeld *b;

	if (t == NULL)
		return FALSE;
	/* what an older moment left goes back first */
	craft_let_bay_settle(self, key, NULL, 0.0);
	if (amount < 1)
		return TRUE;
	if (!craft_economy_transfer(self, tenant, CRAFT_ECONOMY_HELD, amount, "rack units", why))
		return FALSE;
	b = g_new0(BayHeld, 1);
	b->key = key;
	b->tenant = g_strdup(tenant);
	b->amount = amount;
	g_mutex_lock(&t->lock);
	g_ptr_array_add(t->bays, b);
	g_mutex_unlock(&t->lock);
	return TRUE;
}

/* ── what others need to know ────────────────────────────────────────── */

/**
 * craft_let_of: (skip)
 * @self: the server
 * @renter: a player, lower case
 * @out: (element-type CraftLetShare): what they have leased is added; the
 *   names are to be freed
 *
 * Any thread.
 */
void
craft_let_of(
	CraftServer *self,
	const gchar *renter,
	GArray      *out
){
	CraftLets *t = self->lets;
	guint i;

	if (t == NULL)
		return;
	g_mutex_lock(&t->lock);
	for (i = 0; i < t->leases->len; i++)
	{
		const Lease *l = g_ptr_array_index(t->leases, i);
		CraftLetShare s;

		guint k;

		/* Fix: CWE-841 - what cannot be reached is not paid for, and so not had */
		if (g_strcmp0(l->renter, renter) != 0 || !l->reached)
			continue;
		/* several leases of one owner's are one share: each rack counts once */
		for (k = 0; k < out->len; k++)
			if (g_strcmp0(g_array_index(out, CraftLetShare, k).owner, l->owner) == 0)
				break;
		if (k < out->len)
		{
			g_array_index(out, CraftLetShare, k).tf += l->tf;
			continue;
		}
		s.owner = g_strdup(l->owner);
		s.tf = l->tf;
		g_array_append_val(out, s);
	}
	g_mutex_unlock(&t->lock);
}

/* TF of @owner's that are let; under the lock */
static gdouble
let_out(
	const CraftLets *t,
	const gchar     *owner
){
	gdouble sum = 0.0;
	guint i;

	for (i = 0; i < t->leases->len; i++)
	{
		const Lease *l = g_ptr_array_index(t->leases, i);

		if (g_strcmp0(l->owner, owner) == 0)
			sum += l->tf;
	}
	return sum;
}

/**
 * craft_let_out: (skip)
 * @self: the server
 * @owner: a player, lower case
 *
 * Any thread.
 *
 * Returns: the TF of theirs that others have leased
 */
gdouble
craft_let_out(
	CraftServer *self,
	const gchar *owner
){
	gdouble sum;

	if (self->lets == NULL)
		return 0.0;
	g_mutex_lock(&self->lets->lock);
	sum = let_out(self->lets, owner);
	g_mutex_unlock(&self->lets->lock);
	return sum;
}

/* ── the clock ───────────────────────────────────────────────────────── */

static void
say(
	CraftServer *self,
	const gchar *who,
	const gchar *format,
	...
) G_GNUC_PRINTF(3, 4);

static void
say(
	CraftServer *self,
	const gchar *who,
	const gchar *format,
	...
){
	CraftSession *s = craft_server_find_session(self, who);
	g_autofree gchar *line = NULL;
	va_list args;

	if (s == NULL)
		return;
	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
}

/* the hour is over, or the lease: the owner gets what was served of it, the
 * renter the rest.  Whole coins: a broken one goes back */
static void
settle_hour(
	CraftServer *self,
	Lease       *l
){
	/* (a coin begun is a coin earned) */
	gint64 due = (l->served > 0) ? (l->held * l->served + self->lets->hour - 1) / self->lets->hour : 0;

	/* (what is left of an hour that ends early goes back as well) */
	due = CLAMP(due, 0, l->held);
	craft_held_pay_in(self, l->currency, l->owner, due, "compute let");
	craft_held_pay_in(self, l->currency, l->renter, l->held - due, "compute not used");
	l->held = 0;
	l->hours++;
	l->good += l->served;
	l->bad += l->missed;
	l->served = l->missed = 0;
}

/* takes the next hour's price; whether it could be paid */
static gboolean
pay_ahead(
	CraftServer  *self,
	Lease        *l,
	gchar       **why
){
	if (l->price > 0 && !craft_economy_transfer_in(self, l->currency, l->renter, CRAFT_ECONOMY_HELD, l->price, "compute", why))
		return FALSE;
	l->held = l->price;
	return TRUE;
}

static Offer *offer_of (CraftLets *t, guint id);
static gboolean open_to (CraftServer *self, const Offer *o, const gchar *who);

/* TF @owner has for others; asked of the racks once for each owner */
static gdouble
lettable(
	CraftServer *self,
	GHashTable  *known,
	const gchar *owner
){
	gdouble *tf = g_hash_table_lookup(known, owner);

	if (tf == NULL)
	{
		CraftComputeTotals have;

		craft_compute_totals(self, owner, &have);
		tf = g_new(gdouble, 1);
		*tf = have.lettable;
		g_hash_table_insert(known, g_strdup(owner), tf);
	}
	return *tf;
}

/* TF @renter has of @owner's */
static gdouble
leased_of(
	const CraftLets *t,
	const gchar     *renter,
	const gchar     *owner
){
	gdouble sum = 0.0;
	guint i;

	for (i = 0; i < t->leases->len; i++)
	{
		const Lease *l = g_ptr_array_index(t->leases, i);

		if (g_strcmp0(l->renter, renter) == 0 && g_strcmp0(l->owner, owner) == 0)
			sum += l->tf;
	}
	return sum;
}

/**
 * craft_let_tick: (skip)
 * @self: the server (its global tick)
 *
 * Once a second: whether the racks are there, and the hours that are over.
 */
void
craft_let_tick(
	CraftServer *self
){
	CraftLets *t = self->lets;
	g_autoptr(GHashTable) known = NULL;
	guint i;

	if (t == NULL || self->ticks % MAX(self->tick_rate, 1u) != 0)
		return;
	known = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_mutex_lock(&t->lock);
	for (i = t->leases->len; i-- > 0;)
	{
		Lease *l = g_ptr_array_index(t->leases, i);
		gdouble have = lettable(self, known, l->owner);
		g_autofree gchar *why = NULL;

		/* Fix: CWE-841 - racks nobody can get to are no service */
		if (l->age++ % LOOK_EVERY == 0)
			l->reached = craft_compute_serves(self, l->renter, l->owner) + 0.01 >= leased_of(t, l->renter, l->owner);
		/* all that was let has to be there, or whose share is missing? */
		if (l->reached && have + 0.01 >= let_out(t, l->owner))
			l->served++;
		else
			l->missed++;
		if (l->served + l->missed < t->hour)
			continue;
		/* one who never uses it, and so never pays, does not keep it from others */
		if (l->served == 0 && !l->reached && have > 0.0)
			l->ending = TRUE;
		settle_hour(self, l);
		/* Fix: CWE-863 - whom it is for is asked again: parties change */
		if (!l->ending && (offer_of(t, l->offer) == NULL || !open_to(self, offer_of(t, l->offer), l->renter)))
			l->ending = TRUE;
		if (!l->ending && pay_ahead(self, l, &why))
			continue;
		say(self, l->renter, l->ending ? "Your lease of %s's compute is over.%s" : "You cannot pay for %s's compute any longer (%s): the lease is over.",
		    l->owner, l->ending ? "" : why != NULL ? why : "no coins");
		say(self, l->owner, "%s no longer leases your compute.", l->shown);
		g_ptr_array_remove_index(t->leases, i);
	}
	g_mutex_unlock(&t->lock);
}

/* ── /compute let, offers, lease ─────────────────────────────────────── */

static Offer *
offer_of(
	CraftLets *t,
	guint      id
){
	guint i;

	for (i = 0; i < t->offers->len; i++)
		if (((Offer *)g_ptr_array_index(t->offers, i))->id == id)
			return g_ptr_array_index(t->offers, i);
	return NULL;
}

/* whether @who may take it */
static gboolean
open_to(
	CraftServer *self,
	const Offer *o,
	const gchar *who
){
	if (g_strcmp0(o->owner, who) == 0)
		return FALSE;
	if (g_strcmp0(o->to, PARTY) != 0)
		return o->to == NULL || g_strcmp0(o->to, who) == 0;
	return craft_party_id_of(self, who) != 0 && craft_party_id_of(self, who) == craft_party_id_of(self, o->owner);
}

/* a number in words of a command, within bounds; FALSE when it is none */
static gboolean
number(
	const gchar *text,
	gdouble      least,
	gdouble      most,
	gdouble     *out
){
	gchar *end = NULL;

	*out = g_ascii_strtod(text, &end);
	return end != text && *end == '\0' && isfinite(*out) && *out >= least && *out <= most;
}

/* (0.91) a price: whole, and in librecoin when "lc" is after it */
static gboolean
priced(
	const gchar   *text,
	gdouble       *out,
	CraftCurrency *currency
){
	g_autofree gchar *digits = g_str_has_suffix(text, "lc") ? g_strndup(text, strlen(text) - 2) : g_strdup(text);

	*currency = (strlen(digits) < strlen(text)) ? CRAFT_CURRENCY_LIBRECOIN : CRAFT_CURRENCY_COIN;
	return number(digits, 1.0, MOST_PRICE, out) && *out == floor(*out);
}

static const gchar *
money(
	CraftCurrency currency
){
	return (currency == CRAFT_CURRENCY_LIBRECOIN) ? "librecoin" : "coins";
}

static gint64
hourly(
	const Offer *o,
	gdouble      tf
){
	return (gint64)ceil((gdouble)o->price * tf / 10.0);
}

/**
 * craft_let_command: (skip)
 * @self: the server (its global tick)
 * @from: who asks
 * @argc: words after /compute
 * @argv: them
 *
 * /compute let TF PRICE [PLAYER|party], share TF PLAYER|party, unlet N,
 * offers, lease N TF, leases, end N.
 *
 * Returns: whether that was one of these
 */
gboolean
craft_let_command(
	CraftServer   *self,
	CraftSession  *from,
	gint           argc,
	gchar        **argv
){
	CraftLets *t = self->lets;
	const gchar *sub = (argc > 0) ? argv[0] : NULL;
	g_autofree gchar *who = NULL;
	gdouble tf;
	gdouble price = 0.0;
	guint i;
	guint mine = 0;

	if (t == NULL || from == NULL || sub == NULL)
		return FALSE;
	who = g_utf8_strdown(from->name, -1);
	g_mutex_lock(&t->lock);
	if ((g_strcmp0(sub, "let") == 0 && (argc == 3 || argc == 4)) || (g_strcmp0(sub, "share") == 0 && argc == 3))
	{
		gboolean shared = *sub == 's';
		CraftCurrency currency = CRAFT_CURRENCY_COIN;
		CraftComputeTotals have;
		const gchar *to = shared ? argv[2] : (argc == 4) ? argv[3] : NULL;

		for (i = 0; i < t->offers->len; i++)
			mine += g_strcmp0(((Offer *)g_ptr_array_index(t->offers, i))->owner, who) == 0 ? 1 : 0;
		if (!number(argv[1], 1.0, MOST_TF, &tf) || (!shared && !priced(argv[2], &price, &currency)))
			say(self, who, "/compute let TF PRICE [PLAYER|party]: whole coins (5) or librecoin (5lc) a game hour for every 10 TF. /compute share TF PLAYER|party costs them nothing.");
		else if (to != NULL && g_strcmp0(to, "party") != 0 && !craft_claim_name_is_valid(to))
			say(self, who, "That is no player's name.");
		else if ((craft_compute_totals(self, who, &have), have.lettable) < tf)
			say(self, who, "You have %.0f TF running that others may use (servers kept for rent or for anything).", have.lettable);
		else if (mine >= OWNER_OFFERS || t->offers->len >= MAX_LETS)
			say(self, who, "You have %u offers already: /compute unlet N takes one back.", mine);
		else
		{
			Offer *o = g_new0(Offer, 1);

			o->id = t->next_id++;
			o->owner = g_strdup(who);
			o->shown = g_strdup(from->name);
			o->to = (to == NULL) ? NULL : (g_strcmp0(to, "party") == 0) ? g_strdup(PARTY) : g_utf8_strdown(to, -1);
			o->tf = tf;
			o->price = (gint64)price;
			o->currency = currency;
			g_ptr_array_add(t->offers, o);
			if (shared)
				say(self, who, "Offer %u: %.0f TF for nothing, for %s.", o->id, tf, to);
			else
				say(self, who, "Offer %u: %.0f TF at %" G_GINT64_FORMAT " %s an hour for 10 TF, for %s. Racks kept for rent or for anything serve it.", o->id, tf,
				    o->price, money(currency), to != NULL ? to : "everybody");
		}
	}
	else if (g_strcmp0(sub, "unlet") == 0 && argc == 2)
	{
		Offer *o = offer_of(t, (guint)g_ascii_strtoull(argv[1], NULL, 10));

		if (o == NULL || (g_strcmp0(o->owner, who) != 0 && !from->op))
			say(self, who, "You have no such offer.");
		else
		{
			/* what is leased runs to the end of the hour that is paid */
			for (i = 0; i < t->leases->len; i++)
				if (((Lease *)g_ptr_array_index(t->leases, i))->offer == o->id)
					((Lease *)g_ptr_array_index(t->leases, i))->ending = TRUE;
			say(self, who, "Offer %u is withdrawn; leases of it end with this hour.", o->id);
			g_ptr_array_remove(t->offers, o);
		}
	}
	else if (g_strcmp0(sub, "offers") == 0)
	{
		guint page = (argc > 1) ? (guint)CLAMP(g_ascii_strtoull(argv[1], NULL, 10), 1u, 1000u) : 1u;
		guint shown = 0;
		guint skip = (page - 1) * PAGE;
		g_autoptr(GHashTable) known = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

		for (i = 0; i < t->offers->len; i++)
		{
			const Offer *o = g_ptr_array_index(t->offers, i);

			if (g_strcmp0(o->owner, who) != 0 && !open_to(self, o, who))
				continue;
			/* what is not running now is no offer */
			if (g_strcmp0(o->owner, who) != 0 && lettable(self, known, o->owner) <= 0.0)
				continue;
			if (skip > 0)
			{
				skip--;
				continue;
			}
			if (shown == PAGE)
			{
				say(self, who, "More: /compute offers %u", page + 1);
				break;
			}
			say(self, who, "%u: %s, %.0f TF, %" G_GINT64_FORMAT " %s an hour for 10 TF%s%s", o->id, o->shown, o->tf, o->price, money(o->currency), o->to != NULL ? ", for " : "",
			    o->to == NULL ? "" : g_strcmp0(o->to, PARTY) == 0 ? "the party" : o->to);
			shown++;
		}
		if (shown == 0)
			say(self, who, "Nobody lets compute to you now.");
	}
	else if (g_strcmp0(sub, "lease") == 0 && argc == 3)
	{
		Offer *o = offer_of(t, (guint)g_ascii_strtoull(argv[1], NULL, 10));
		CraftComputeTotals have;
		gdouble taken = 0.0;

		for (i = 0; i < t->leases->len; i++)
		{
			const Lease *l = g_ptr_array_index(t->leases, i);

			mine += g_strcmp0(l->renter, who) == 0 ? 1 : 0;
			taken += (o != NULL && l->offer == o->id) ? l->tf : 0.0;
		}
		if (o == NULL || !open_to(self, o, who))
			say(self, who, "There is no such offer for you.");
		else if (!number(argv[2], 1.0, MOST_TF, &tf) || tf > o->tf - taken)
			say(self, who, "Of that offer %.0f TF are left.", MAX(o->tf - taken, 0.0));
		else if (mine >= RENTER_LEASES || t->leases->len >= MAX_LETS)
			say(self, who, mine >= RENTER_LEASES ? "You have eight leases already." : "No more leases fit into this world.");
		else if (craft_compute_serves(self, who, o->owner) + 0.01 < leased_of(t, who, o->owner) + tf)
			say(self, who, "No computer of yours reaches that much of %s's racks: a cable, the public net or dishes at both ends.", o->shown);
		else
		{
			g_autofree gchar *why = NULL;
			Lease *l = NULL;

			craft_compute_totals(self, o->owner, &have);
			if (have.lettable - craft_customers_out(self, o->owner) < let_out(t, o->owner) + tf)
				say(self, who, "%s's racks do not have that much running now.", o->shown);
			else
			{
				l = g_new0(Lease, 1);
				l->offer = o->id;
				l->owner = g_strdup(o->owner);
				l->renter = g_strdup(who);
				l->shown = g_strdup(from->name);
				l->tf = tf;
				l->reached = TRUE;
				l->price = hourly(o, tf);
				l->currency = o->currency;
				if (!pay_ahead(self, l, &why))
				{
					say(self, who, "The first hour costs %" G_GINT64_FORMAT " %s: %s.", l->price, money(l->currency), why != NULL ? why : "you cannot pay that");
					lease_free(l);
				}
				else
				{
					l->id = t->next_id++;
					g_ptr_array_add(t->leases, l);
					say(self, who, "Lease %u: %.0f TF of %s's for %" G_GINT64_FORMAT " %s an hour, while your network reaches theirs. /compute end %u ends it.",
					    l->id, tf, o->shown, l->price, money(l->currency), l->id);
					say(self, o->owner, "%s leases %.0f TF of your compute for %" G_GINT64_FORMAT " %s an hour.", from->name, tf, l->price, money(l->currency));
				}
			}
		}
	}
	else if (g_strcmp0(sub, "leases") == 0)
	{
		for (i = 0; i < t->leases->len && mine < 20; i++)
		{
			const Lease *l = g_ptr_array_index(t->leases, i);
			guint64 all = l->good + l->bad + l->served + l->missed;

			if (g_strcmp0(l->renter, who) != 0 && g_strcmp0(l->owner, who) != 0)
				continue;
			mine++;
			say(self, who, "%u: %s from %s, %.0f TF, %" G_GINT64_FORMAT " %s an hour, there %.0f %% of the time%s", l->id, l->shown, l->owner, l->tf, l->price, money(l->currency),
			    all > 0 ? 100.0 * (gdouble)(l->good + l->served) / (gdouble)all : 100.0, l->ending ? ", ends with this hour" : "");
		}
		if (mine == 0)
			say(self, who, "You lease nothing and nobody leases yours.");
	}
	else if (g_strcmp0(sub, "end") == 0 && argc == 2)
	{
		guint id = (guint)g_ascii_strtoull(argv[1], NULL, 10);
		Lease *l = NULL;

		for (i = 0; i < t->leases->len && l == NULL; i++)
			if (((Lease *)g_ptr_array_index(t->leases, i))->id == id)
				l = g_ptr_array_index(t->leases, i);
		if (l == NULL || (g_strcmp0(l->renter, who) != 0 && g_strcmp0(l->owner, who) != 0))
			say(self, who, "You have no such lease.");
		else if (g_strcmp0(l->renter, who) == 0)
		{
			/* the renter may go at once, and gets back what is left of the hour */
			settle_hour(self, l);
			say(self, who, "The lease is over; what was left of the hour is yours again.");
			say(self, l->owner, "%s no longer leases your compute.", l->shown);
			g_ptr_array_remove(t->leases, l);
		}
		else
		{
			l->ending = TRUE;
			say(self, who, "The lease ends with this hour.");
			say(self, l->renter, "%s ends your lease with this hour.", l->owner);
		}
	}
	else
	{
		g_mutex_unlock(&t->lock);
		return FALSE;
	}
	g_mutex_unlock(&t->lock);
	return TRUE;
}

/**
 * craft_let_html: (skip)
 * @self: the server
 *
 * Any thread: the portal's list of what is to be had.
 *
 * Returns: (transfer full): HTML, everything in it escaped
 */
gchar *
craft_let_html(
	CraftServer *self
){
	CraftLets *t = self->lets;
	g_autoptr(GString) out = g_string_new(NULL);
	g_autoptr(GHashTable) known = NULL;
	guint i;
	guint k;
	guint n = 0;

	if (t == NULL)
		return g_strdup("");
	known = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_mutex_lock(&t->lock);
	g_string_append(out, "<table><tr><th>Offer</th><th>From</th><th>Compute</th><th>Left</th><th>An hour for 10 TF</th><th>Record</th></tr>");
	for (i = 0; i < t->offers->len && n < 200; i++)
	{
		const Offer *o = g_ptr_array_index(t->offers, i);
		g_autofree gchar *name = g_markup_escape_text(o->shown, -1);
		gdouble left = o->tf;
		guint64 good = 0;
		guint64 bad = 0;

		/* (what is for one player or a party is nobody else's business) */
		if (o->to != NULL)
			continue;
		if (lettable(self, known, o->owner) <= 0.0)
			continue;
		for (k = 0; k < t->leases->len; k++)
		{
			const Lease *l = g_ptr_array_index(t->leases, k);

			left -= (l->offer == o->id) ? l->tf : 0.0;
			if (g_strcmp0(l->owner, o->owner) == 0)
			{
				good += l->good + l->served;
				bad += l->bad + l->missed;
			}
		}
		g_string_append_printf(out, "<tr><td>%u</td><td>%s</td><td>%.0f TF</td><td>%.0f TF</td><td>%" G_GINT64_FORMAT " %s</td><td>", o->id, name, o->tf, MAX(left, 0.0), o->price, money(o->currency));
		if (good + bad > 0)
			g_string_append_printf(out, "there %.0f %% of the time</td></tr>", 100.0 * (gdouble)good / (gdouble)(good + bad));
		else
			g_string_append(out, "new</td></tr>");
		n++;
	}
	g_mutex_unlock(&t->lock);
	if (n == 0)
		return g_strdup("<p class=\"muted\">Nobody lets compute now. In the game: <code>/compute let TF PRICE</code>.</p>");
	g_string_append(out, "</table><p>In the game: <code>/compute lease OFFER TF</code>.</p>");
	return g_string_free(g_steal_pointer(&out), FALSE);
}

/* ── economy.yaml ────────────────────────────────────────────────────── */

/**
 * craft_let_save: (skip)
 * @self: the server
 * @out: economy.yaml so far
 *
 * Fix: CWE-662 - in the file with the ledger, so that a lease and the coins
 * held for it are never of two different moments.
 */
void
craft_let_save(
	CraftServer *self,
	GString     *out
){
	CraftLets *t = self->lets;
	guint i;

	if (t == NULL)
		return;
	g_mutex_lock(&t->lock);
	g_string_append_printf(out, "next_let: %u\nlease_hour: %u\ncompute_offers:\n", t->next_id, t->hour);
	for (i = 0; i < t->offers->len; i++)
	{
		const Offer *o = g_ptr_array_index(t->offers, i);
		g_autofree gchar *shown = craft_net_yaml_quote(o->shown);
		g_autofree gchar *to = craft_net_yaml_quote(o->to != NULL ? o->to : "");
		gchar tf[G_ASCII_DTOSTR_BUF_SIZE];

		g_ascii_formatd(tf, sizeof(tf), "%.2f", o->tf);
		g_string_append_printf(out, "  - { id: %u, owner: %s, to: %s, tf: %s, price: %" G_GINT64_FORMAT ", currency: %s }\n", o->id, shown, to, tf, o->price, money(o->currency));
	}
	if (t->offers->len == 0)
		g_string_append(out, "  []\n");
	g_string_append(out, "compute_leases:\n");
	for (i = 0; i < t->leases->len; i++)
	{
		const Lease *l = g_ptr_array_index(t->leases, i);
		g_autofree gchar *owner = craft_net_yaml_quote(l->owner);
		g_autofree gchar *renter = craft_net_yaml_quote(l->shown);
		gchar tf[G_ASCII_DTOSTR_BUF_SIZE];

		g_ascii_formatd(tf, sizeof(tf), "%.2f", l->tf);
		g_string_append_printf(out, "  - { id: %u, offer: %u, owner: %s, renter: %s, tf: %s, price: %" G_GINT64_FORMAT ", held: %" G_GINT64_FORMAT
		                       ", served: %u, missed: %u, hours: %" G_GUINT64_FORMAT ", good: %" G_GUINT64_FORMAT ", bad: %" G_GUINT64_FORMAT ", currency: %s, ending: %s }\n", l->id,
		                       l->offer, owner, renter, tf, l->price, l->held, l->served, l->missed, l->hours, l->good, l->bad, money(l->currency), l->ending ? "true" : "false");
	}
	if (t->leases->len == 0)
		g_string_append(out, "  []\n");
	if (t->bays->len > 0)
		g_string_append(out, "rack_units:\n");
	for (i = 0; i < t->bays->len; i++)
	{
		const BayHeld *b = g_ptr_array_index(t->bays, i);
		g_autofree gchar *tenant = craft_net_yaml_quote(b->tenant);

		g_string_append_printf(out, "  - { key: \"%" G_GINT64_FORMAT "\", tenant: %s, held: %" G_GINT64_FORMAT ", starts: %u }\n", b->key, tenant, b->amount, b->starts);
	}
	g_mutex_unlock(&t->lock);
}

static gint64
whole(
	YamlMapping *m,
	const gchar *key,
	gint64       most
){
	return yaml_mapping_has_member(m, key) ? CLAMP(yaml_mapping_get_int_member(m, key), 0, most) : 0;
}

static CraftCurrency
currency_of(
	YamlMapping *m
){
	return (yaml_mapping_has_member(m, "currency") && g_strcmp0(yaml_mapping_get_string_member(m, "currency"), "librecoin") == 0)
	       ? CRAFT_CURRENCY_LIBRECOIN : CRAFT_CURRENCY_COIN;
}

/**
 * craft_let_load: (skip)
 * @self: the server
 * @top: economy.yaml
 *
 * A damaged entry is left out.
 */
void
craft_let_load(
	CraftServer         *self,
	struct _YamlMapping *top
){
	CraftLets *t = self->lets;
	YamlSequence *list;
	gint64 was;
	guint i;

	if (t == NULL)
		return;
	was = MAX(whole(top, "lease_hour", 86400), 1);
	t->next_id = (guint)MAX(whole(top, "next_let", G_MAXINT32), 1);
	list = yaml_mapping_get_sequence_member(top, "compute_offers");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && t->offers->len < MAX_LETS; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		const gchar *owner = (m != NULL && yaml_mapping_has_member(m, "owner")) ? yaml_mapping_get_string_member(m, "owner") : NULL;
		const gchar *to = (m != NULL && yaml_mapping_has_member(m, "to")) ? yaml_mapping_get_string_member(m, "to") : NULL;
		gdouble tf = (m != NULL && yaml_mapping_has_member(m, "tf")) ? yaml_mapping_get_double_member(m, "tf") : 0.0;
		Offer *o;

		if (owner == NULL || !craft_claim_name_is_valid(owner) || !isfinite(tf) || tf <= 0.0 || tf > MOST_TF)
			continue;
		o = g_new0(Offer, 1);
		o->id = (guint)whole(m, "id", G_MAXINT32);
		o->owner = g_utf8_strdown(owner, -1);
		o->shown = g_strdup(owner);
		o->to = (to != NULL && *to != '\0') ? g_utf8_strdown(to, -1) : NULL;
		o->tf = tf;
		o->price = whole(m, "price", MOST_PRICE);
		o->currency = currency_of(m);
		t->next_id = MAX(t->next_id, o->id + 1);
		g_ptr_array_add(t->offers, o);
	}
	list = yaml_mapping_get_sequence_member(top, "compute_leases");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		const gchar *owner = (m != NULL && yaml_mapping_has_member(m, "owner")) ? yaml_mapping_get_string_member(m, "owner") : NULL;
		const gchar *renter = (m != NULL && yaml_mapping_has_member(m, "renter")) ? yaml_mapping_get_string_member(m, "renter") : NULL;
		gdouble tf = (m != NULL && yaml_mapping_has_member(m, "tf")) ? yaml_mapping_get_double_member(m, "tf") : 0.0;
		Lease *l;

		if (owner == NULL || renter == NULL || !craft_claim_name_is_valid(owner) || !craft_claim_name_is_valid(renter) || !isfinite(tf) || tf <= 0.0 || tf > MOST_TF ||
		    t->leases->len >= MAX_LETS)
		{
			/* what was paid for it goes back all the same */
			if (renter != NULL && craft_claim_name_is_valid(renter))
				craft_held_pay_in(self, currency_of(m), renter, whole(m, "held", MOST_COINS), "compute not used");
			continue;
		}
		l = g_new0(Lease, 1);
		l->id = (guint)whole(m, "id", G_MAXINT32);
		l->offer = (guint)whole(m, "offer", G_MAXINT32);
		l->owner = g_utf8_strdown(owner, -1);
		l->renter = g_utf8_strdown(renter, -1);
		l->shown = g_strdup(renter);
		l->tf = tf;
		l->price = whole(m, "price", MOST_COINS);
		l->currency = currency_of(m);
		l->held = whole(m, "held", l->price);
		/* (an hour may have been longer when it was saved) */
		l->served = (guint)(whole(m, "served", was) * t->hour / was);
		l->missed = (guint)MIN(whole(m, "missed", was) * t->hour / was, t->hour - l->served);
		l->hours = (guint64)whole(m, "hours", G_MAXINT64);
		l->good = (guint64)whole(m, "good", G_MAXINT64 / 2);
		l->bad = (guint64)whole(m, "bad", G_MAXINT64 / 2);
		l->ending = yaml_mapping_has_member(m, "ending") && yaml_mapping_get_boolean_member(m, "ending");
		t->next_id = MAX(t->next_id, l->id + 1);
		g_ptr_array_add(t->leases, l);
	}
	list = yaml_mapping_has_member(top, "rack_units") ? yaml_mapping_get_sequence_member(top, "rack_units") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		const gchar *key = (m != NULL && yaml_mapping_has_member(m, "key")) ? yaml_mapping_get_string_member(m, "key") : NULL;
		const gchar *tenant = (m != NULL && yaml_mapping_has_member(m, "tenant")) ? yaml_mapping_get_string_member(m, "tenant") : NULL;
		BayHeld *b;

		if (key == NULL || tenant == NULL || !craft_claim_name_is_valid(tenant))
			continue;
		if (whole(m, "starts", 1000) >= MOST_STARTS)
		{
			craft_held_pay(self, tenant, whole(m, "held", MOST_COINS), "rack units not used");
			continue;
		}
		b = g_new0(BayHeld, 1);
		b->starts = (guint)whole(m, "starts", 1000) + 1;
		b->key = g_ascii_strtoll(key, NULL, 10);
		b->tenant = g_strdup(tenant);
		b->amount = whole(m, "held", MOST_COINS);
		g_ptr_array_add(t->bays, b);
	}
}
