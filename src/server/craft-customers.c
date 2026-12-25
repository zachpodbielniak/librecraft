/* craft-customers.c - towns and companies that rent compute (0.92)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Once a game day everybody with racks for others (servers kept for rent or
 * for anything) is asked by a few customers from data/customers.yaml.  Who
 * takes a contract puts a deposit down; from then on, every second, the
 * compute it is about has to be there beyond what is let to players.  At the
 * end the customer pays when the promise was kept; else the deposit is gone.
 * Nobody can owe anything.
 *
 * What a customer computes keeps the racks busy: every rack of the owner's
 * gives the same part of its work (craft_customers_take()), after tenants
 * and before projects and mining, so power and heat are real.
 *
 * Threads: one lock.  Everything but craft_customers_take() and
 * craft_customers_out() is on the global tick.  Under it only the locks of
 * librecoin and the economy are taken.
 *
 * Saved in economy.yaml with the ledger, in one write.
 */
#include "craft-server-private.h"
#include "craft-economy.h"
#include "craft-rack.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

#define MAX_CUSTOMERS (32u)
#define MAX_OFFERS    (6u)
#define MAX_CONTRACTS (4u)        /* one player's */
#define MAX_PLAYERS   (10000u)
#define DAY           (24000u)
#define LEAST_TF      (5.0)       /* nobody asks for less */
#define RECORD_MOST   (50)

typedef struct
{
	gchar    *id;
	gchar    *label;
	gchar    *what;
	gdouble   part[2];
	gdouble   hours[2];
	gdouble   uptime;
	gdouble   pay;
	gint      record;
	CraftCurrency currency;
} Customer;

/* an offer, and once taken a contract */
typedef struct
{
	guint     id;
	guint     customer;
	gdouble   tf;
	guint     hours;
	gint64    reward;
	gint64    deposit;
	guint     good;        /* seconds it was there */
	guint     bad;
} Work;

typedef struct
{
	gchar    *shown;       /* (owned) the name as written */
	gint      record;      /* good contracts less bad ones */
	guint64   day;         /* its offers are of */
	GArray   *offers;      /* (element-type Work) */
	GArray   *taken;       /* (element-type Work) */
	gdouble   out;         /* TF its contracts need */
	gdouble   part;        /* of what its racks have for others: 0 to 1 */
} Provider;

struct _CraftCustomers
{
	GMutex      lock;
	gboolean    on;        /* else nobody new asks; what is agreed goes on */
	Customer    customers[MAX_CUSTOMERS];
	guint       n_customers;
	guint       offers;
	gdouble     deposit;
	guint       hour;      /* seconds */
	guint       next_id;
	GHashTable *providers; /* name, lower case → Provider */
};

static void
provider_free(
	gpointer data
){
	Provider *p = data;

	g_free(p->shown);
	g_array_unref(p->offers);
	g_array_unref(p->taken);
	g_free(p);
}

/* the same without making one */
static Provider *
provider_find(
	CraftCustomers *c,
	const gchar    *name
){
	g_autofree gchar *key = g_utf8_strdown(name, -1);

	return g_hash_table_lookup(c->providers, key);
}

/* under the lock; NULL only when the world has too many */
static Provider *
provider_of(
	CraftCustomers *c,
	const gchar    *name
){
	g_autofree gchar *key = g_utf8_strdown(name, -1);
	Provider *p = g_hash_table_lookup(c->providers, key);

	if (p == NULL && g_hash_table_size(c->providers) < MAX_PLAYERS)
	{
		p = g_new0(Provider, 1);
		p->shown = g_strdup(name);
		p->day = G_MAXUINT64;
		p->offers = g_array_new(FALSE, FALSE, sizeof(Work));
		p->taken = g_array_new(FALSE, FALSE, sizeof(Work));
		g_hash_table_insert(c->providers, g_steal_pointer(&key), p);
	}
	return p;
}

static void say (CraftServer *self, const gchar *name, const gchar *format, ...) G_GNUC_PRINTF(3, 4);

static void
say(
	CraftServer *self,
	const gchar *name,
	const gchar *format,
	...
){
	CraftSession *s = craft_server_find_session(self, name);
	g_autofree gchar *line = NULL;
	va_list args;

	if (s == NULL)
		return;
	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
}

static const gchar *
money(
	const Customer *who
){
	return (who->currency == CRAFT_CURRENCY_LIBRECOIN) ? "librecoin" : "coins";
}

/* ── the file ────────────────────────────────────────────────────────── */

static const gchar *
text_of(
	YamlMapping *m,
	const gchar *key
){
	return (m != NULL && yaml_mapping_has_member(m, key)) ? yaml_mapping_get_string_member(m, key) : NULL;
}

static gdouble
number_of(
	YamlMapping *m,
	const gchar *key,
	gdouble      least,
	gdouble      most,
	gdouble      otherwise
){
	gdouble d = (m != NULL && yaml_mapping_has_member(m, key)) ? yaml_mapping_get_double_member(m, key) : otherwise;

	return isfinite(d) ? CLAMP(d, least, most) : otherwise;
}

static gboolean
range_of(
	YamlMapping *m,
	const gchar *key,
	gdouble      least,
	gdouble      most,
	gdouble     *out
){
	YamlSequence *q = (m != NULL && yaml_mapping_has_member(m, key)) ? yaml_mapping_get_sequence_member(m, key) : NULL;

	if (q == NULL || yaml_sequence_get_length(q) != 2)
		return FALSE;
	out[0] = yaml_sequence_get_double_element(q, 0);
	out[1] = yaml_sequence_get_double_element(q, 1);
	return isfinite(out[0]) && isfinite(out[1]) && out[0] >= least && out[1] <= most && out[0] <= out[1];
}

/**
 * craft_customers_init: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * With server.compute.customers off, or no file, nobody new asks.
 *
 * Fix: CWE-404 - records and contracts are kept all the same, and saved.
 *
 * Returns: %FALSE when data/customers.yaml is broken
 */
gboolean
craft_customers_init(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "customers.yaml", NULL);
	g_autoptr(YamlParser) parser = NULL;
	CraftCustomers *c;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *list;
	guint i;

	parser = yaml_parser_new();
	if (g_file_test(path, G_FILE_TEST_EXISTS) && !yaml_parser_load_from_file(parser, path, error))
		return FALSE;
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	list = (top != NULL && yaml_mapping_has_member(top, "customers")) ? yaml_mapping_get_sequence_member(top, "customers") : NULL;
	c = g_new0(CraftCustomers, 1);
	g_mutex_init(&c->lock);
	c->providers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, provider_free);
	c->next_id = 1;
	c->on = craft_config_get_boolean(self->config, "server.compute.customers");
	c->hour = (guint)craft_config_get_int(self->config, "server.compute.lease_hour_seconds");
	c->offers = (guint)number_of(top, "offers", 0.0, MAX_OFFERS, 3.0);
	c->deposit = number_of(top, "deposit", 0.0, 1.0, 0.25);
	self->customers = c;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && c->n_customers < MAX_CUSTOMERS; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		Customer *who = &c->customers[c->n_customers++];
		gboolean ok;

		who->id = g_strdup(text_of(m, "id"));
		who->label = g_strdup(text_of(m, "label"));
		who->what = g_strdup(text_of(m, "what"));
		ok = who->id != NULL && *who->id != '\0' && strspn(who->id, "abcdefghijklmnopqrstuvwxyz0123456789_") == strlen(who->id) &&
		     who->label != NULL && who->what != NULL && range_of(m, "part", 0.0, 1.0, who->part) && range_of(m, "hours", 1.0, 1000.0, who->hours);
		who->uptime = number_of(m, "uptime", 0.0, 100.0, 90.0);
		who->pay = number_of(m, "pay", 0.01, 10000.0, 1.0);
		who->record = (gint)number_of(m, "record", 0.0, RECORD_MOST, 0.0);
		who->currency = (m != NULL && yaml_mapping_has_member(m, "librecoin") && yaml_mapping_get_boolean_member(m, "librecoin"))
		                ? CRAFT_CURRENCY_LIBRECOIN : CRAFT_CURRENCY_COIN;
		if (!ok)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY,
			            "%s: customer %u needs an id (a-z, 0-9, _), label, what, part (two numbers from 0 to 1) and hours (two)", path, i + 1);
			craft_customers_free(self);
			return FALSE;
		}
	}
	return TRUE;
}

/**
 * craft_customers_free: (skip)
 * @self: the server, its regions stopped
 */
void
craft_customers_free(
	CraftServer *self
){
	CraftCustomers *c = self->customers;
	guint i;

	if (c == NULL)
		return;
	for (i = 0; i < c->n_customers; i++)
	{
		g_free(c->customers[i].id);
		g_free(c->customers[i].label);
		g_free(c->customers[i].what);
	}
	g_hash_table_unref(c->providers);
	g_mutex_clear(&c->lock);
	g_clear_pointer(&self->customers, g_free);
}

/* ── what racks and others need to know ──────────────────────────────── */

/**
 * craft_customers_out: (skip)
 * @self: the server
 * @owner: a player, lower case
 *
 * Any thread.
 *
 * Returns: TF their customers need: neither theirs nor to be let meanwhile
 */
gdouble
craft_customers_out(
	CraftServer *self,
	const gchar *owner
){
	CraftCustomers *c = self->customers;
	const Provider *p;
	gdouble out;

	if (c == NULL)
		return 0.0;
	g_mutex_lock(&c->lock);
	p = g_hash_table_lookup(c->providers, owner);
	out = (p != NULL) ? p->out : 0.0;
	g_mutex_unlock(&c->lock);
	return out;
}

/**
 * craft_customers_take: (skip)
 * @self: the server
 * @owner: whose rack
 * @rent: TF-seconds its servers kept for rent did
 * @left: (inout): TF-seconds left of those kept for anything
 * @want: (inout) (array fixed-size=6): how busy each kind is to be
 *
 * Once a second from every loaded rack, on its region's thread: the
 * customers' part of its work.
 */
void
craft_customers_take(
	CraftServer *self,
	const gchar *owner,
	gdouble     *left,
	gdouble     *want
){
	CraftCustomers *c = self->customers;
	g_autofree gchar *key = NULL;
	const Provider *p;
	gdouble part = 0.0;

	if (c == NULL || owner == NULL)
		return;
	key = g_utf8_strdown(owner, -1);
	g_mutex_lock(&c->lock);
	p = g_hash_table_lookup(c->providers, key);
	if (p != NULL)
		part = CLAMP(p->part, 0.0, 1.0);
	g_mutex_unlock(&c->lock);
	if (part <= 0.0)
		return;
	*left *= 1.0 - part;
	want[CRAFT_RACK_JOB_RENT] = MAX(want[CRAFT_RACK_JOB_RENT], part);
	want[CRAFT_RACK_JOB_ANY] = MAX(want[CRAFT_RACK_JOB_ANY], part);
}

/* ── the day, the second, the end ────────────────────────────────────── */

static guint32
roll(
	CraftServer *self,
	const gchar *who,
	guint64      day,
	guint32      salt
){
	guint32 h = (guint32)self->level->seed ^ g_str_hash(who) ^ (guint32)day * 2654435761u ^ salt * 40503u;

	h ^= h >> 16;
	h *= 0x7feb352du;
	h ^= h >> 15;
	h *= 0x846ca68bu;
	return h ^ (h >> 16);
}

static gdouble
between(
	guint32        h,
	const gdouble *range
){
	return range[0] + (range[1] - range[0]) * (h % 1001u) / 1000.0;
}

/* today's offers; under the lock, @tf what is free of theirs */
static void
ask(
	CraftServer    *self,
	CraftCustomers *c,
	Provider       *p,
	guint64         day,
	gdouble         tf
){
	gint64 most = craft_config_get_int(self->config, "server.economy.transfer_cap");
	guint i;
	guint tries;

	g_array_set_size(p->offers, 0);
	p->day = day;
	for (tries = 0; tries < 4 * c->offers && p->offers->len < c->offers && c->n_customers > 0; tries++)
	{
		guint who = roll(self, p->shown, day, tries * 7 + 1) % c->n_customers;
		const Customer *k = &c->customers[who];
		gboolean twice = FALSE;
		Work w;

		for (i = 0; i < p->offers->len; i++)
			twice = twice || g_array_index(p->offers, Work, i).customer == who;
		memset(&w, 0, sizeof(w));
		w.tf = floor(tf * between(roll(self, p->shown, day, tries * 7 + 2), k->part));
		/* (who asks for no record asks everybody: a bad one can be mended) */
		if (twice || (k->record > 0 && p->record < k->record) || w.tf < LEAST_TF || (k->currency == CRAFT_CURRENCY_LIBRECOIN && !craft_librecoin_is_on(self)))
			continue;
		w.customer = who;
		w.hours = (guint)between(roll(self, p->shown, day, tries * 7 + 3), k->hours);
		w.reward = MAX((gint64)floor(w.tf / 10.0 * k->pay * w.hours), 1);
		/* Fix: CWE-840 - no customer makes up for the scarcity of the thing: a
		 * tenth of what the world mines in that time, at most */
		if (k->currency == CRAFT_CURRENCY_LIBRECOIN)
			w.reward = CLAMP((gint64)floor(craft_librecoin_day_reward(self) * 0.1 * w.hours / 24.0), 1, w.reward);
		else if (most > 0)
			w.reward = MIN(w.reward, most);
		w.deposit = (gint64)ceil((gdouble)w.reward * c->deposit);
		w.id = c->next_id++;
		g_array_append_val(p->offers, w);
	}
}

/* a contract is over: under the lock */
static void
finish(
	CraftServer    *self,
	CraftCustomers *c,
	Provider       *p,
	const Work     *w
){
	const Customer *k = &c->customers[w->customer];
	gdouble there = 100.0 * w->good / MAX(w->good + w->bad, 1u);

	if (there + 1e-9 >= k->uptime)
	{
		craft_held_pay_in(self, k->currency, p->shown, w->deposit, "deposit back");
		/* (the customer's own: the bank stands for everybody who is no player) */
		if (!craft_economy_transfer_in(self, k->currency, "@bank", CRAFT_ECONOMY_HELD, w->reward, "customer", NULL))
			g_message("librecraft: a customer's reward could not be held");
		else
			craft_held_pay_in(self, k->currency, p->shown, w->reward, k->id);
		p->record = MIN(p->record + 1, RECORD_MOST);
		craft_session_sound(craft_server_find_session(self, p->shown), "customer_paid");
		say(self, p->shown, "%s is content (%.0f %%): %" G_GINT64_FORMAT " %s, and your deposit back.", k->label, there, w->reward, money(k));
	}
	else
	{
		craft_held_pay_in(self, k->currency, "@bank", w->deposit, "deposit lost");
		p->record = MAX(p->record - 2, -10);
		say(self, p->shown, "%s wanted %.0f %% and had %.0f %%: your deposit of %" G_GINT64_FORMAT " %s is gone.", k->label, k->uptime, there,
		    w->deposit, money(k));
	}
}

/**
 * craft_customers_tick: (skip)
 * @self: the server (its global tick)
 *
 * Once a second: whether the compute is there, and contracts that are over.
 */
void
craft_customers_tick(
	CraftServer *self
){
	CraftCustomers *c = self->customers;
	g_autoptr(GPtrArray) names = NULL;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint n;

	if (c == NULL || self->ticks % MAX(self->tick_rate, 1u) != 0)
		return;
	/* whose turn it is first: the lets and the racks have locks of their own,
	 * and a lease asks this one under the lets' */
	names = g_ptr_array_new_with_free_func(g_free);
	g_mutex_lock(&c->lock);
	g_hash_table_iter_init(&iter, c->providers);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (((Provider *)v)->taken->len > 0)
			g_ptr_array_add(names, g_strdup(k));
	g_mutex_unlock(&c->lock);
	for (n = 0; n < names->len; n++)
	{
		const gchar *name = g_ptr_array_index(names, n);
		CraftComputeTotals have;
		gdouble tenants = craft_let_out(self, name);
		Provider *p;
		gboolean there;
		guint i;

		craft_compute_totals(self, name, &have);
		g_mutex_lock(&c->lock);
		p = g_hash_table_lookup(c->providers, name);
		if (p == NULL)
		{
			g_mutex_unlock(&c->lock);
			continue;
		}
		p->out = 0.0;
		for (i = 0; i < p->taken->len; i++)
			p->out += g_array_index(p->taken, Work, i).tf;
		there = have.lettable - tenants + 0.01 >= p->out;
		/* (what there is of it works for them even when it is not enough) */
		p->part = (have.lettable > 0.0) ? MIN(p->out / have.lettable, 1.0) : 0.0;
		for (i = p->taken->len; i-- > 0;)
		{
			Work *w = &g_array_index(p->taken, Work, i);

			if (there)
				w->good++;
			else
				w->bad++;
			if (w->good + w->bad < w->hours * c->hour)
				continue;
			finish(self, c, p, w);
			p->out -= w->tf;
			g_array_remove_index(p->taken, i);
		}
		if (p->taken->len == 0)
			p->out = p->part = 0.0;
		g_mutex_unlock(&c->lock);
	}
}

/* ── /compute customers, serve, contracts, giveup ────────────────────── */

/**
 * craft_customers_command: (skip)
 * @self: the server (its global tick)
 * @from: who asks
 * @argc: words after /compute
 * @argv: them
 *
 * /compute customers, serve N, contracts, giveup N.
 *
 * Returns: whether that was one of these
 */
gboolean
craft_customers_command(
	CraftServer   *self,
	CraftSession  *from,
	gint           argc,
	gchar        **argv
){
	CraftCustomers *c = self->customers;
	const gchar *sub = (argc > 0) ? argv[0] : NULL;
	g_autofree gchar *key = NULL;
	CraftComputeTotals have;
	Provider *p;
	gdouble free_tf;
	guint id;
	guint i;

	if (from == NULL || sub == NULL ||
	    (g_strcmp0(sub, "customers") != 0 && g_strcmp0(sub, "serve") != 0 && g_strcmp0(sub, "contracts") != 0 && g_strcmp0(sub, "giveup") != 0))
		return FALSE;
	if (c == NULL)
	{
		say(self, from->name, "Nobody rents compute in this world but players.");
		return TRUE;
	}
	key = g_utf8_strdown(from->name, -1);
	craft_compute_totals(self, key, &have);
	id = (argc > 1) ? (guint)g_ascii_strtoull(argv[1], NULL, 10) : 0;
	free_tf = have.lettable - craft_let_out(self, key);
	g_mutex_lock(&c->lock);
	/* (a row only for who has something to offer) */
	p = provider_find(c, from->name);
	if (p == NULL && free_tf >= LEAST_TF && c->on)
		p = provider_of(c, from->name);
	if (p == NULL)
	{
		g_mutex_unlock(&c->lock);
		say(self, from->name, "Nobody asks today. Customers want graphics compute kept for rent or for anything. Your record is 0.");
		return TRUE;
	}
	free_tf -= p->out;
	if (g_strcmp0(sub, "customers") == 0)
	{
		guint64 day = craft_server_get_level_time(self) / DAY;

		/* asked once a day, by what there is when one first looks */
		if (p->day != day && free_tf >= LEAST_TF && c->on)
			ask(self, c, p, day, free_tf);
		if (p->day != day || p->offers->len == 0)
			say(self, from->name, "Nobody asks today. Customers want graphics compute kept for rent or for anything.");
		for (i = 0; p->day == day && i < p->offers->len; i++)
		{
			const Work *w = &g_array_index(p->offers, Work, i);
			const Customer *k = &c->customers[w->customer];

			say(self, from->name, "%u: %s, %s. %.0f TF for %u hours, there %.0f %% of the time: %" G_GINT64_FORMAT " %s, deposit %" G_GINT64_FORMAT ".",
			    w->id, k->label, k->what, w->tf, w->hours, k->uptime, w->reward, money(k), w->deposit);
		}
		say(self, from->name, "Your record is %d. /compute serve N takes one.", p->record);
	}
	else if (g_strcmp0(sub, "serve") == 0)
	{
		g_autofree gchar *why = NULL;

		for (i = 0; i < p->offers->len && g_array_index(p->offers, Work, i).id != id; i++)
			;
		if (i == p->offers->len || p->day != craft_server_get_level_time(self) / DAY)
			say(self, from->name, "Nobody asks for that today: /compute customers.");
		else if (p->taken->len >= MAX_CONTRACTS)
			say(self, from->name, "You have %u contracts already.", p->taken->len);
		else
		{
			Work w = g_array_index(p->offers, Work, i);
			const Customer *k = &c->customers[w.customer];

			if (w.tf > free_tf + 0.01)
				say(self, from->name, "You have %.0f TF free for that now.", MAX(free_tf, 0.0));
			else if (w.deposit > 0 && !craft_economy_transfer_in(self, k->currency, from->name, CRAFT_ECONOMY_HELD, w.deposit, "deposit", &why))
				say(self, from->name, "The deposit is %" G_GINT64_FORMAT " %s: %s", w.deposit, money(k), why);
			else
			{
				g_array_remove_index(p->offers, i);
				g_array_append_val(p->taken, w);
				p->out += w.tf;
				say(self, from->name, "Done. %s has %.0f TF of yours for %u hours. Keep the racks running.", k->label, w.tf, w.hours);
			}
		}
	}
	else if (g_strcmp0(sub, "contracts") == 0)
	{
		for (i = 0; i < p->taken->len; i++)
		{
			const Work *w = &g_array_index(p->taken, Work, i);
			const Customer *k = &c->customers[w->customer];
			guint gone = w->good + w->bad;

			say(self, from->name, "%u: %s, %.0f TF, %.1f of %u hours over, there %.0f %% (needs %.0f %%): %" G_GINT64_FORMAT " %s.", w->id, k->label, w->tf,
			    (gdouble)gone / c->hour, w->hours, gone > 0 ? 100.0 * w->good / gone : 100.0, k->uptime, w->reward, money(k));
		}
		if (p->taken->len == 0)
			say(self, from->name, "You have no contracts. Your record is %d.", p->record);
	}
	else
	{
		for (i = 0; i < p->taken->len && g_array_index(p->taken, Work, i).id != id; i++)
			;
		if (i == p->taken->len)
			say(self, from->name, "You have no such contract.");
		else
		{
			Work w = g_array_index(p->taken, Work, i);

			/* as if the rest of the time nothing had been there */
			w.good = 0;
			w.bad = 1;
			g_array_remove_index(p->taken, i);
			p->out = MAX(p->out - w.tf, 0.0);
			if (p->taken->len == 0)
				p->out = p->part = 0.0;
			finish(self, c, p, &w);
		}
	}
	g_mutex_unlock(&c->lock);
	return TRUE;
}

/* ── economy.yaml ────────────────────────────────────────────────────── */

/**
 * craft_customers_save: (skip)
 * @self: the server
 * @out: economy.yaml so far
 *
 * Contracts and records; offers are made again.
 */
void
craft_customers_save(
	CraftServer *self,
	GString     *out
){
	CraftCustomers *c = self->customers;
	GHashTableIter iter;
	gpointer v;
	guint i;

	if (c == NULL)
		return;
	g_mutex_lock(&c->lock);
	g_string_append_printf(out, "next_contract: %u\ncontract_hour: %u\nproviders:\n", c->next_id, c->hour);
	g_hash_table_iter_init(&iter, c->providers);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const Provider *p = v;

		if (p->record == 0 && p->taken->len == 0)
			continue;
		/* (names and ids are letters, digits and _) */
		g_string_append_printf(out, "  - player: \"%s\"\n    record: %d\n    contracts:\n", p->shown, p->record);
		for (i = 0; i < p->taken->len; i++)
		{
			const Work *w = &g_array_index(p->taken, Work, i);
			gchar tf[G_ASCII_DTOSTR_BUF_SIZE];

			g_ascii_formatd(tf, sizeof(tf), "%.2f", w->tf);
			g_string_append_printf(out, "      - { id: %u, customer: \"%s\", tf: %s, hours: %u, reward: %" G_GINT64_FORMAT ", deposit: %" G_GINT64_FORMAT
			                       ", currency: %s, good: %u, bad: %u }\n", w->id, c->customers[w->customer].id, tf, w->hours, w->reward, w->deposit,
			                       money(&c->customers[w->customer]), w->good, w->bad);
		}
	}
	g_mutex_unlock(&c->lock);
}

/**
 * craft_customers_load: (skip)
 * @self: the server
 * @top: economy.yaml
 *
 * A customer who is gone from the file gives the deposit back.
 */
void
craft_customers_load(
	CraftServer *self,
	YamlMapping *top
){
	CraftCustomers *c = self->customers;
	YamlSequence *list = yaml_mapping_has_member(top, "providers") ? yaml_mapping_get_sequence_member(top, "providers") : NULL;
	gdouble was;
	guint i;
	guint k;
	guint n;

	if (c == NULL)
		return;
	was = number_of(top, "contract_hour", 1.0, 86400.0, c->hour);
	g_mutex_lock(&c->lock);
	c->next_id = (guint)number_of(top, "next_contract", 1.0, G_MAXINT32, 1.0);
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		const gchar *name = text_of(m, "player");
		YamlSequence *q = (m != NULL && yaml_mapping_has_member(m, "contracts")) ? yaml_mapping_get_sequence_member(m, "contracts") : NULL;
		Provider *p = (name != NULL && craft_claim_name_is_valid(name)) ? provider_of(c, name) : NULL;

		if (p == NULL)
			continue;
		p->record = (gint)number_of(m, "record", -10.0, RECORD_MOST, 0.0);
		for (k = 0; q != NULL && k < yaml_sequence_get_length(q); k++)
		{
			YamlMapping *e = yaml_sequence_get_mapping_element(q, k);
			CraftCurrency currency = g_strcmp0(text_of(e, "currency"), "librecoin") == 0 ? CRAFT_CURRENCY_LIBRECOIN : CRAFT_CURRENCY_COIN;
			Work w;

			memset(&w, 0, sizeof(w));
			w.deposit = (gint64)number_of(e, "deposit", 0.0, 1e12, 0.0);
			for (n = 0; n < c->n_customers && g_strcmp0(c->customers[n].id, text_of(e, "customer")) != 0; n++)
				;
			w.tf = number_of(e, "tf", 0.0, 1e9, 0.0);
			if (n == c->n_customers || c->customers[n].currency != currency || w.tf <= 0.0 || p->taken->len >= MAX_CONTRACTS)
			{
				craft_held_pay_in(self, currency, name, w.deposit, "deposit back");
				continue;
			}
			w.customer = n;
			w.id = (guint)number_of(e, "id", 0.0, G_MAXINT32, 0.0);
			w.hours = (guint)number_of(e, "hours", 1.0, 1000.0, 1.0);
			w.reward = (gint64)number_of(e, "reward", 0.0, 1e12, 0.0);
			/* (an hour may have been longer when it was saved) */
			w.good = (guint)(number_of(e, "good", 0.0, 1e8, 0.0) * c->hour / was);
			w.bad = (guint)(number_of(e, "bad", 0.0, 1e8, 0.0) * c->hour / was);
			c->next_id = MAX(c->next_id, w.id + 1);
			p->out += w.tf;
			g_array_append_val(p->taken, w);
		}
	}
	g_mutex_unlock(&c->lock);
}
