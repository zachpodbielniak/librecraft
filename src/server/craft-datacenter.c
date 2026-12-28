/* craft-datacenter.c - what all racks come to: sites, spare compute, projects (0.83)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Racks tick on their regions' threads; what a player's racks add up to is
 * kept here, for the whole server, under one lock.  Every rack reports once
 * a second (craft_compute_report()) and is told how busy to be; one that
 * has not reported for three seconds counts no more (its chunk is not
 * loaded, or it is gone).
 *
 * Spare compute works on the owner's project, if they picked one
 * (data/compute.yaml: projects): TF-hours add up, and each finished level
 * betters something for good.
 *
 * A powered site controller keeps the chunks around it loaded, as a chunk
 * loader does, server.compute.sites_per_player of them for each player.
 *
 * Saved as compute.yaml (world format 47): the next serial number, and
 * every player's project and levels.
 */
#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define COMPUTE_YAML  "compute.yaml"
/* a rack or controller silent this long is not there */
#define SILENT_US     (3 * G_USEC_PER_SEC)
#define MAX_RACKS     (100000)
#define REACH_RACKS   (64)       /* of one owner's that one computer's AI uses */
#define TF_A_MBIT     (100.0)    /* compute a megabit a second carries: 5 PF by wireless, 10 PF by cable, 1 EF by fibre */

typedef struct
{
	gchar             *owner;        /* (owned) lower case, "" for nobody */
	gchar             *name;         /* (owned) (nullable) */
	CraftRackReport    last;         /* its strings are not used */
	gint64             heard;
} RackRow;

typedef struct
{
	gchar    *owner;                 /* (owned) lower case */
	gchar    *name;                  /* (owned) (nullable) */
	gboolean  running;
	gboolean  free;                  /* an operator's: not counted */
	guint     number;                /* in the order they were placed */
	gint64    heard;
} SiteRow;

typedef struct
{
	gchar    *shown;                 /* (owned) the name as written */
	gint      project;               /* what they work on, -1: nothing */
	gdouble  *done;                  /* (owned) TF-hours into each project's next level */
	guint    *level;                 /* (owned) */
} OwnerRow;

struct _CraftCompute
{
	GMutex             lock;
	CraftComputeTable *table;        /* (owned) */
	guint              n_projects;
	GHashTable        *racks;        /* block key → RackRow (owned) */
	GHashTable        *sites;        /* block key → SiteRow (owned) */
	GHashTable        *owners;       /* lower case name → OwnerRow (owned) */
	guint32            next_serial;
	guint              next_site;
	GPtrArray         *finished;     /* (element-type utf8) (owned) lines to announce, "owner\nline" */
};

static void
rack_row_free(
	gpointer data
){
	RackRow *r = data;

	g_free(r->owner);
	g_free(r->name);
	g_free(r);
}

static void
site_row_free(
	gpointer data
){
	SiteRow *s = data;

	g_free(s->owner);
	g_free(s->name);
	g_free(s);
}

static void
owner_row_free(
	gpointer data
){
	OwnerRow *o = data;

	g_free(o->shown);
	g_free(o->done);
	g_free(o->level);
	g_free(o);
}

/* the row of @name, made when there is none; under the lock */
static OwnerRow *
owner_row(
	CraftCompute *c,
	const gchar  *name
){
	g_autofree gchar *key = g_utf8_strdown(name, -1);
	OwnerRow *o = g_hash_table_lookup(c->owners, key);

	if (o == NULL)
	{
		o = g_new0(OwnerRow, 1);
		o->shown = g_strdup(name);
		o->project = -1;
		o->done = g_new0(gdouble, MAX(c->n_projects, 1u));
		o->level = g_new0(guint, MAX(c->n_projects, 1u));
		g_hash_table_insert(c->owners, g_steal_pointer(&key), o);
	}
	return o;
}

/**
 * craft_compute_init: (skip)
 * @self: the server, its registries loaded
 *
 * Makes the service, and tells racks their table.
 */
void
craft_compute_init(
	CraftServer *self
){
	CraftCompute *c = g_new0(CraftCompute, 1);

	g_mutex_init(&c->lock);
	c->table = (craft_rack_get_table() != NULL) ? g_object_ref(craft_rack_get_table()) : NULL;
	c->n_projects = (c->table != NULL) ? craft_compute_table_get_n_projects(c->table) : 0;
	c->racks = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, rack_row_free);
	c->sites = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, site_row_free);
	c->owners = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, owner_row_free);
	c->finished = g_ptr_array_new_with_free_func(g_free);
	c->next_serial = 1;
	self->compute = c;
}

/**
 * craft_compute_free: (skip)
 * @self: the server, its regions stopped
 */
void
craft_compute_free(
	CraftServer *self
){
	CraftCompute *c = self->compute;

	if (c == NULL)
		return;
	self->compute = NULL;
	g_hash_table_unref(c->racks);
	g_hash_table_unref(c->sites);
	g_hash_table_unref(c->owners);
	g_ptr_array_unref(c->finished);
	g_clear_object(&c->table);
	g_mutex_clear(&c->lock);
	g_free(c);
}

/**
 * craft_compute_new_serial: (skip)
 * @self: the server
 *
 * Any thread.
 *
 * Returns: a serial number no server has had in this world (they start over
 *   after four million)
 */
guint32
craft_compute_new_serial(
	CraftServer *self
){
	CraftCompute *c = self->compute;
	guint32 n;

	if (c == NULL)
		return 1;
	g_mutex_lock(&c->lock);
	n = c->next_serial;
	c->next_serial = (n >= CRAFT_SERVER_MAX_SERIAL) ? 1 : n + 1;
	g_mutex_unlock(&c->lock);
	return n;
}

/* work done on the owner's project; under the lock */
static void
credit(
	CraftCompute          *c,
	OwnerRow              *o,
	const CraftRackReport *report,
	gdouble                gpu_any      /* what the AI left of the graphics work */
){
	const CraftComputeProject *p = (o->project >= 0) ? craft_compute_table_get_project(c->table, (guint)o->project) : NULL;
	const gdouble *done;
	gdouble cost;

	if (p == NULL)
		return;
	done = p->gpu ? report->gpu_done : report->cpu_done;
	o->done[o->project] += ((p->gpu ? gpu_any : done[CRAFT_RACK_JOB_ANY]) + done[CRAFT_RACK_JOB_PROJECT]) / 3600.0;
	cost = craft_compute_project_cost(p, o->level[o->project]);
	if (o->done[o->project] < cost)
		return;
	o->level[o->project]++;
	o->done[o->project] = 0.0;
	g_ptr_array_add(c->finished, g_strdup_printf("%s\n%s is done (level %u of %u): %s.", o->shown, p->label, o->level[o->project],
	                                             (guint)CRAFT_COMPUTE_PROJECT_LEVELS, p->what));
	if (o->level[o->project] >= CRAFT_COMPUTE_PROJECT_LEVELS)
		o->project = -1;
}

/**
 * craft_compute_report: (skip)
 * @self: the server
 * @report: what a rack does
 * @loads: (out caller-allocates): how busy each kind of its servers is to be
 *
 * Once a second from every loaded rack, on its region's thread.
 */
void
craft_compute_report(
	CraftServer           *self,
	const CraftRackReport *report,
	CraftRackLoads        *loads
){
	CraftCompute *c = self->compute;
	RackRow *r;
	gdouble left;
	gboolean busy = FALSE;     /* a project takes the graphics work left over */
	gboolean any;

	memset(loads, 0, sizeof(*loads));
	if (c == NULL)
		return;
	/* (0.87) questions to the AI come first: what is kept for them, and what is
	 * kept for nothing special */
	left = craft_ai_credit(self, report->key, report->gpu, report->gpu_done, loads->gpu);
	/* (0.92) then the customers who are no players */
	craft_customers_take(self, report->owner, &left, loads->gpu);
	g_mutex_lock(&c->lock);
	r = g_hash_table_lookup(c->racks, &report->key);
	if (r == NULL)
	{
		if (g_hash_table_size(c->racks) >= MAX_RACKS)
		{
			g_mutex_unlock(&c->lock);
			return;
		}
		r = g_new0(RackRow, 1);
		g_hash_table_insert(c->racks, g_memdup2(&report->key, sizeof(report->key)), r);
	}
	g_free(r->owner);
	r->owner = g_utf8_strdown(report->owner != NULL ? report->owner : "", -1);
	if (g_strcmp0(r->name, report->name) != 0)
	{
		g_free(r->name);
		r->name = g_strdup(report->name);
	}
	r->last = *report;
	r->last.owner = NULL;
	r->last.name = NULL;
	r->heard = g_get_monotonic_time();
	if (report->owner != NULL)
	{
		OwnerRow *o = owner_row(c, report->owner);
		const CraftComputeProject *p;

		p = (o->project >= 0) ? craft_compute_table_get_project(c->table, (guint)o->project) : NULL;
		busy = p != NULL && p->gpu;
		credit(c, o, report, left);
		p = (o->project >= 0) ? craft_compute_table_get_project(c->table, (guint)o->project) : NULL;
		if (p != NULL)
		{
			gdouble *want = p->gpu ? loads->gpu : loads->cpu;

			want[CRAFT_RACK_JOB_ANY] = 1.0;
			want[CRAFT_RACK_JOB_PROJECT] = 1.0;
			busy = busy || p->gpu;
		}
	}
	g_mutex_unlock(&c->lock);
	/* (0.91) what nothing else needs mines; what a tenant has leased and does
	 * not use too, until they do */
	if (craft_librecoin_work(self, report->owner, report->gpu_done[CRAFT_RACK_JOB_MINE], busy ? 0.0 : left, &any))
	{
		loads->gpu[CRAFT_RACK_JOB_MINE] = 1.0;
		if (any && !busy)
			loads->gpu[CRAFT_RACK_JOB_ANY] = 1.0;
	}
}

/* adds @owner's racks that @from can talk to, at most @most TF of them: the TF added */
static gdouble
reach_of(
	CraftServer *self,
	guint64      from,
	const gchar *owner,
	gboolean     leased,
	gdouble      most,
	GArray      *racks
){
	CraftCompute *c = self->compute;
	gint64 now = g_get_monotonic_time();
	guint first = racks->len;
	gdouble sum = 0.0;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint i;

	/* noted first: the net has a lock of its own */
	g_mutex_lock(&c->lock);
	g_hash_table_iter_init(&iter, c->racks);
	while (g_hash_table_iter_next(&iter, &k, &v) && racks->len - first < REACH_RACKS)
	{
		const RackRow *r = v;
		CraftAiRack a;

		a.key = *(gint64 *)k;
		a.leased = leased;
		a.tf = r->last.gpu[CRAFT_RACK_JOB_ANY] + r->last.gpu[leased ? CRAFT_RACK_JOB_RENT : CRAFT_RACK_JOB_AI];
		if (a.tf > 0.0 && now - r->heard <= SILENT_US && g_strcmp0(r->owner, owner) == 0)
			g_array_append_val(racks, a);
	}
	g_mutex_unlock(&c->lock);
	for (i = first; i < racks->len; i++)
	{
		CraftAiRack *a = &g_array_index(racks, CraftAiRack, i);
		gdouble mbit = 0.0;

		if (!craft_internet_reaches_for(self, from, (guint64)a->key, leased, NULL, &mbit, NULL))
		{
			g_array_remove_index_fast(racks, i--);
			continue;
		}
		a->tf = MIN(a->tf, mbit * TF_A_MBIT);
		sum += a->tf;
	}
	/* no more than there is to have: each gives its part */
	if (sum > most)
	{
		for (i = first; i < racks->len; i++)
			g_array_index(racks, CraftAiRack, i).tf *= most / sum;
		sum = most;
	}
	return sum;
}

/**
 * craft_compute_reach: (skip)
 * @self: the server
 * @from: a host's id: the computer that wants to compute
 * @owner: for whom, lower case
 * @racks: (element-type CraftAiRack): those it reaches are added
 *
 * What a computer has for its AI: the graphics compute of its owner's
 * racks that it can talk to, no more of each than the slowest line on the
 * way carries, less what they have let to others, and (0.90) what they
 * have leased.  Global tick or a region's thread, no lock held.
 *
 * Returns: TF in all
 */
gdouble
craft_compute_reach(
	CraftServer *self,
	guint64      from,
	const gchar *owner,
	GArray      *racks
){
	g_autoptr(GArray) shares = NULL;
	CraftComputeTotals have;
	gdouble sum;
	guint i;

	if (self->compute == NULL || owner == NULL || *owner == '\0')
		return 0.0;
	/* servers kept for rent serve what is let first, then those for anything */
	craft_compute_totals(self, owner, &have);
	sum = reach_of(self, from, owner, FALSE,
	               MAX(have.lettable - have.for_rent - MAX(craft_let_out(self, owner) + craft_customers_out(self, owner) - have.for_rent, 0.0), 0.0) + have.for_ai, racks);
	shares = g_array_new(FALSE, FALSE, sizeof(CraftLetShare));
	craft_let_of(self, owner, shares);
	for (i = 0; i < shares->len; i++)
	{
		CraftLetShare *s = &g_array_index(shares, CraftLetShare, i);

		sum += reach_of(self, from, s->owner, TRUE, s->tf, racks);
		g_free(s->owner);
	}
	return sum;
}

/**
 * craft_compute_serves: (skip)
 * @self: the server
 * @renter: a player, lower case
 * @owner: another, lower case
 *
 * No lock of the net or the racks held.
 *
 * Returns: TF of @owner's racks for others that a computer of @renter's
 *   reaches
 */
gdouble
craft_compute_serves(
	CraftServer *self,
	const gchar *renter,
	const gchar *owner
){
	CraftCompute *c = self->compute;
	guint64 keys[REACH_RACKS];
	gdouble tf[REACH_RACKS];
	gboolean reached[REACH_RACKS];
	gint64 now = g_get_monotonic_time();
	gdouble sum = 0.0;
	guint n = 0;
	guint i;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	if (c == NULL)
		return 0.0;
	/* noted first: the net has a lock of its own */
	g_mutex_lock(&c->lock);
	g_hash_table_iter_init(&iter, c->racks);
	while (n < REACH_RACKS && g_hash_table_iter_next(&iter, &k, &v))
	{
		const RackRow *r = v;

		tf[n] = r->last.gpu[CRAFT_RACK_JOB_ANY] + r->last.gpu[CRAFT_RACK_JOB_RENT];
		if (tf[n] > 0.0 && now - r->heard <= SILENT_US && g_strcmp0(r->owner, owner) == 0)
			keys[n++] = (guint64)*(gint64 *)k;
	}
	g_mutex_unlock(&c->lock);
	craft_internet_leased_reach(self, renter, keys, n, reached);
	for (i = 0; i < n; i++)
		sum += reached[i] ? tf[i] : 0.0;
	return sum;
}

/**
 * craft_compute_storage: (skip)
 * @self: the server
 * @owner: a player
 *
 * Returns: GB of storage their racks have running
 */
gdouble
craft_compute_storage(
	CraftServer *self,
	const gchar *owner
){
	CraftComputeTotals have;

	craft_compute_totals(self, owner, &have);
	return have.storage;
}

/**
 * craft_compute_forget: (skip)
 * @self: the server
 * @key: the block of a rack or controller that is gone
 */
void
craft_compute_forget(
	CraftServer *self,
	gint64       key
){
	CraftCompute *c = self->compute;

	if (c == NULL)
		return;
	g_mutex_lock(&c->lock);
	g_hash_table_remove(c->racks, &key);
	g_hash_table_remove(c->sites, &key);
	g_mutex_unlock(&c->lock);
}

/* the row of the controller at @key, made when there is none; under the lock */
static SiteRow *
site_row(
	CraftCompute *c,
	gint64        key
){
	SiteRow *s = g_hash_table_lookup(c->sites, &key);

	if (s == NULL)
	{
		s = g_new0(SiteRow, 1);
		s->owner = g_strdup("");
		s->number = c->next_site++;
		g_hash_table_insert(c->sites, g_memdup2(&key, sizeof(key)), s);
	}
	return s;
}

/**
 * craft_compute_site_placed: (skip)
 * @self: the server
 * @key: the block of a site controller just placed
 * @owner: who placed it
 * @unlimited: they are an operator: it does not count
 *
 * Fix: CWE-799 - counted as it is placed, so that several placed in one
 * tick are not all let by.
 */
void
craft_compute_site_placed(
	CraftServer *self,
	gint64       key,
	const gchar *owner,
	gboolean     unlimited
){
	CraftCompute *c = self->compute;
	SiteRow *s;

	if (c == NULL)
		return;
	g_mutex_lock(&c->lock);
	s = site_row(c, key);
	g_free(s->owner);
	s->owner = g_utf8_strdown(owner, -1);
	s->free = unlimited;
	g_mutex_unlock(&c->lock);
}

/**
 * craft_compute_controller: (skip)
 * @self: the server
 * @key: a site controller's block
 * @owner: (nullable): whose it is
 * @name: (nullable): the site's name
 * @running: whether it has its electricity
 *
 * Once a second from every loaded site controller.
 */
void
craft_compute_controller(
	CraftServer *self,
	gint64       key,
	const gchar *owner,
	const gchar *name,
	gboolean     running
){
	CraftCompute *c = self->compute;
	SiteRow *s;

	if (c == NULL)
		return;
	g_mutex_lock(&c->lock);
	s = site_row(c, key);
	g_free(s->owner);
	g_free(s->name);
	s->owner = g_utf8_strdown(owner != NULL ? owner : "", -1);
	s->name = g_strdup(name);
	s->running = running;
	s->heard = g_get_monotonic_time();
	g_mutex_unlock(&c->lock);
}

/**
 * craft_compute_owner_sites: (skip)
 * @self: the server
 * @owner: a player
 *
 * Returns: how many site controllers they have, running or not
 */
guint
craft_compute_owner_sites(
	CraftServer *self,
	const gchar *owner
){
	CraftCompute *c = self->compute;
	g_autofree gchar *who = g_utf8_strdown(owner, -1);
	GHashTableIter iter;
	gpointer v;
	guint n = 0;

	if (c == NULL)
		return 0;
	g_mutex_lock(&c->lock);
	g_hash_table_iter_init(&iter, c->sites);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (g_strcmp0(((SiteRow *)v)->owner, who) == 0 && !((SiteRow *)v)->free)
			n++;
	g_mutex_unlock(&c->lock);
	return n;
}

typedef struct
{
	const SiteRow *site;
	gint64         key;
} SiteAt;

/* by owner, and in the order they placed them */
static gint
by_owner(
	gconstpointer a,
	gconstpointer b
){
	const SiteAt *x = a;
	const SiteAt *y = b;
	gint c = g_strcmp0(x->site->owner, y->site->owner);

	if (c != 0)
		return c;
	if (x->site->number != y->site->number)
		return (x->site->number < y->site->number) ? -1 : 1;
	return (x->key < y->key) ? -1 : x->key > y->key;
}

/**
 * craft_compute_sites_wanted: (skip)
 * @self: the server (global tick)
 * @wanted: section key → monotonic time, as players' views mark them
 * @now: the monotonic time
 *
 * Keeps the chunks around every running site controller loaded.
 */
void
craft_compute_sites_wanted(
	CraftServer *self,
	GHashTable  *wanted,
	gint64       now
){
	CraftCompute *c = self->compute;
	g_autoptr(GArray) at = NULL;
	g_autoptr(GArray) sites = NULL;
	g_autoptr(GArray) gone = NULL;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	gint64 limit;
	gint64 before = 0;
	guint i;

	if (c == NULL)
		return;
	limit = craft_config_get_int(self->config, "server.compute.sites_per_player");
	at = g_array_new(FALSE, FALSE, sizeof(gint64));
	gone = g_array_new(FALSE, FALSE, sizeof(gint64));
	g_mutex_lock(&c->lock);
	/* their first so many: a limit that was lowered, or got around, holds */
	sites = g_array_sized_new(FALSE, FALSE, sizeof(SiteAt), g_hash_table_size(c->sites));
	g_hash_table_iter_init(&iter, c->sites);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		SiteAt a = { v, *(gint64 *)k };

		g_array_append_val(sites, a);
	}
	g_array_sort(sites, by_owner);
	for (i = 0; i < sites->len; i++)
	{
		const SiteAt *a = &g_array_index(sites, SiteAt, i);

		if (i == 0 || g_strcmp0(g_array_index(sites, SiteAt, i - 1).site->owner, a->site->owner) != 0)
			before = 0;
		if (a->site->running && *a->site->owner != '\0' && (a->site->free || before < limit))
			g_array_append_val(at, a->key);
		before += !a->site->free;
	}
	g_mutex_unlock(&c->lock);
	if (at->len == 0)
		return;
	craft_net_keep_loaded(self, at, "site_controller", wanted, now, gone);
	for (i = 0; i < gone->len; i++)
		craft_compute_forget(self, g_array_index(gone, gint64, i));
}

/**
 * craft_compute_level: (skip)
 * @self: the server
 * @owner: (nullable): a player
 * @project: a project's id
 *
 * Any thread.
 *
 * Returns: how often they have finished it
 */
guint
craft_compute_level(
	CraftServer *self,
	const gchar *owner,
	const gchar *project
){
	CraftCompute *c = self->compute;
	g_autofree gchar *who = NULL;
	OwnerRow *o;
	guint level = 0;
	gint p;

	if (c == NULL || owner == NULL || c->table == NULL || (p = craft_compute_table_find_project(c->table, project)) < 0)
		return 0;
	who = g_utf8_strdown(owner, -1);
	g_mutex_lock(&c->lock);
	o = g_hash_table_lookup(c->owners, who);
	if (o != NULL)
		level = o->level[p];
	g_mutex_unlock(&c->lock);
	return level;
}

/**
 * craft_compute_bonus: (skip)
 * @self: the server
 * @owner: (nullable): a player
 * @project: a project's id
 *
 * Returns: what the levels they finished add up to, 0 for none
 */
gdouble
craft_compute_bonus(
	CraftServer *self,
	const gchar *owner,
	const gchar *project
){
	CraftCompute *c = self->compute;
	guint level = craft_compute_level(self, owner, project);

	if (level == 0)
		return 0.0;
	return craft_compute_table_get_project(c->table, (guint)craft_compute_table_find_project(c->table, project))->bonus * level;
}

/**
 * craft_compute_start_project: (skip)
 * @self: the server
 * @owner: (nullable): whose compute
 * @id: a project's id, "none" to stop
 * @why: (out) (optional): why not
 *
 * What was already computed of another project is kept for when it goes on.
 *
 * Returns: whether they now work on it
 */
gboolean
craft_compute_start_project(
	CraftServer  *self,
	const gchar  *owner,
	const gchar  *id,
	const gchar **why
){
	CraftCompute *c = self->compute;
	const gchar *reason = NULL;
	OwnerRow *o;
	gint p;

	if (c == NULL || c->table == NULL || owner == NULL)
		reason = "There is nobody to do it for.";
	else
	{
		p = craft_compute_table_find_project(c->table, id);
		g_mutex_lock(&c->lock);
		o = owner_row(c, owner);
		if (p < 0 && g_strcmp0(id, "none") != 0)
			reason = "There is no project of that name.";
		else if (p >= 0 && o->level[p] >= CRAFT_COMPUTE_PROJECT_LEVELS)
			reason = "That project is finished.";
		else
			o->project = p;
		g_mutex_unlock(&c->lock);
	}
	if (why != NULL)
		*why = reason;
	return reason == NULL;
}

/**
 * craft_compute_totals: (skip)
 * @self: the server
 * @owner: (nullable): a player
 * @out: (out caller-allocates): what their loaded racks come to
 */
void
craft_compute_totals(
	CraftServer        *self,
	const gchar        *owner,
	CraftComputeTotals *out
){
	CraftCompute *c = self->compute;
	g_autofree gchar *who = g_utf8_strdown(owner != NULL ? owner : "", -1);
	gint64 now = g_get_monotonic_time();
	GHashTableIter iter;
	gpointer v;

	memset(out, 0, sizeof(*out));
	if (c == NULL)
		return;
	g_mutex_lock(&c->lock);
	g_hash_table_iter_init(&iter, c->racks);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RackRow *r = v;
		guint j;

		if (now - r->heard > SILENT_US || g_strcmp0(r->owner, who) != 0)
			continue;
		out->racks++;
		out->servers += r->last.servers;
		out->running += r->last.running;
		out->storage += r->last.storage;
		out->watts += r->last.watts;
		out->alarms += (r->last.alarms & ~CRAFT_RACK_ALARM_BATTERY) != 0;
		out->hottest = MAX(out->hottest, r->last.temperature);
		for (j = 0; j < CRAFT_RACK_N_JOBS; j++)
		{
			out->cpu += r->last.cpu[j];
			out->gpu += r->last.gpu[j];
		}
		out->lettable += r->last.gpu[CRAFT_RACK_JOB_ANY] + r->last.gpu[CRAFT_RACK_JOB_RENT];
		out->for_rent += r->last.gpu[CRAFT_RACK_JOB_RENT];
		out->for_ai += r->last.gpu[CRAFT_RACK_JOB_AI];
	}
	g_mutex_unlock(&c->lock);
}

/* 12.5 TF, 3.2 PF */
static gchar *
flops(
	gdouble tf
){
	return (tf >= 1000.0) ? g_strdup_printf("%.1f PF", tf / 1000.0) : g_strdup_printf("%.4g TF", tf);
}

/**
 * craft_compute_describe: (skip)
 * @self: the server
 * @owner: (nullable): a player
 * @props: a window's lines and buttons are added to it
 */
void
craft_compute_describe(
	CraftServer  *self,
	const gchar  *owner,
	GVariantDict *props
){
	CraftCompute *c = self->compute;
	CraftComputeTotals t;
	g_autofree gchar *line = NULL;
	guint i;

	craft_compute_totals(self, owner, &t);
	{
		g_autofree gchar *cpu = flops(t.cpu);
		g_autofree gchar *gpu = flops(t.gpu);
		g_autofree gchar *racks = g_strdup_printf("text:%u rack%s, %u of %u servers running", t.racks, t.racks == 1 ? "" : "s", t.running, t.servers);
		g_autofree gchar *compute = g_strdup_printf("text:GPU %s, CPU %s, storage %.0f GB", gpu, cpu, t.storage);
		g_autofree gchar *heat = g_strdup_printf("text:%.1f kW, the hottest at %.0f degrees", t.watts / 1000.0, t.hottest);

		g_variant_dict_insert(props, racks, "s", "");
		g_variant_dict_insert(props, compute, "s", "");
		g_variant_dict_insert(props, heat, "s", "");
	}
	if (t.alarms > 0)
	{
		line = g_strdup_printf("text:%u rack%s looking after", t.alarms, t.alarms == 1 ? " needs" : "s need");
		g_variant_dict_insert(props, line, "s", "");
	}
	if (c == NULL || c->table == NULL || owner == NULL)
		return;
	g_mutex_lock(&c->lock);
	{
		OwnerRow *o = owner_row(c, owner);

		for (i = 0; i < c->n_projects; i++)
		{
			const CraftComputeProject *p = craft_compute_table_get_project(c->table, i);
			gdouble cost = craft_compute_project_cost(p, o->level[i]);
			g_autofree gchar *id = g_strdup_printf("button:%02u:project:%s", 10 + i, p->id);
			g_autofree gchar *label = NULL;

			if (o->level[i] >= CRAFT_COMPUTE_PROJECT_LEVELS)
				continue;
			label = g_strdup_printf("%s%s %u: %.0f %%", o->project == (gint)i ? "> " : "", p->label, o->level[i] + 1, 100.0 * o->done[i] / cost);
			g_variant_dict_insert(props, id, "s", label);
		}
	}
	g_mutex_unlock(&c->lock);
}

/**
 * craft_compute_global_tick: (skip)
 * @self: the server (its global tick)
 *
 * Tells players of projects their racks finished, and drops racks that
 * have been silent for long.
 */
void
craft_compute_global_tick(
	CraftServer *self
){
	CraftCompute *c = self->compute;
	g_autoptr(GPtrArray) lines = NULL;
	guint i;

	if (c == NULL || self->ticks % 20 != 0)
		return;
	g_mutex_lock(&c->lock);
	if (c->finished->len > 0)
	{
		lines = g_steal_pointer(&c->finished);
		c->finished = g_ptr_array_new_with_free_func(g_free);
	}
	if (self->ticks % 1200 == 0)
	{
		gint64 now = g_get_monotonic_time();
		GHashTableIter iter;
		gpointer v;

		g_hash_table_iter_init(&iter, c->racks);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			if (now - ((RackRow *)v)->heard > 60 * G_USEC_PER_SEC)
				g_hash_table_iter_remove(&iter);
	}
	g_mutex_unlock(&c->lock);
	for (i = 0; lines != NULL && i < lines->len; i++)
	{
		g_auto(GStrv) half = g_strsplit(g_ptr_array_index(lines, i), "\n", 2);
		CraftSession *s = craft_server_find_session(self, half[0]);

		if (s != NULL)
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", half[1]));
	}
}

static void
say(
	CraftSession *to,
	const gchar  *line
){
	if (to != NULL)
		craft_session_send(to, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	else
		g_message("%s", line);
}

/**
 * craft_compute_command: (skip)
 * @self: the server
 * @from: (nullable): who asks, %NULL for the console
 * @op: whether they are an operator
 * @argc: words after /compute
 * @argv: them
 *
 * /compute [PLAYER], /compute projects, /compute project ID|none, and for
 * operators /compute heat X Y Z DEGREES.
 */
void
craft_compute_command(
	CraftServer   *self,
	CraftSession  *from,
	gboolean       op,
	gint           argc,
	gchar        **argv
){
	CraftCompute *c = self->compute;
	const gchar *sub = (argc >= 1) ? argv[0] : NULL;
	const gchar *who = (from != NULL) ? from->name : NULL;
	guint i;

	if (c == NULL || c->table == NULL)
		return;
	if (g_strcmp0(sub, "projects") == 0)
	{
		for (i = 0; i < c->n_projects; i++)
		{
			const CraftComputeProject *p = craft_compute_table_get_project(c->table, i);
			guint level = craft_compute_level(self, who, p->id);
			g_autofree gchar *line = (level >= CRAFT_COMPUTE_PROJECT_LEVELS)
			                         ? g_strdup_printf("%s: %s. Finished.", p->id, p->what)
			                         : g_strdup_printf("%s: %s. Level %u takes %.0f TF-hours of %s.", p->id, p->what, level + 1,
			                                           craft_compute_project_cost(p, level), p->gpu ? "GPU" : "CPU");

			say(from, line);
		}
		return;
	}
	/* (0.90) letting it to others, and leasing theirs */
	if (craft_let_command(self, from, argc, argv) || craft_customers_command(self, from, argc, argv))
		return;
	if (g_strcmp0(sub, "project") == 0 && argc == 2 && who != NULL)
	{
		const gchar *why = NULL;

		if (craft_compute_start_project(self, who, argv[1], &why))
			say(from, g_strcmp0(argv[1], "none") == 0 ? "Your spare compute rests." : "Your spare compute works on it.");
		else
			say(from, why);
		return;
	}
	/* the regions rest while the global tick runs commands */
	if (g_strcmp0(sub, "heat") == 0 && op && argc == 5)
	{
		gint at[3];
		CraftChunkPos cp;
		gint64 key;
		CraftTickRegion *region;
		CraftBlockEntity *be = NULL;

		for (i = 0; i < 3; i++)
			at[i] = (gint)CLAMP(g_ascii_strtoll(argv[1 + i], NULL, 10), -30000000, 30000000);
		craft_chunk_pos_from_block(at[0], at[1], at[2], &cp);
		key = craft_server_section_of_chunk(self, cp.x, cp.z);
		region = g_hash_table_lookup(self->section_owner, &key);
		if (region != NULL)
			be = craft_region_block_entity_at(region, at[0], at[1], at[2]);
		if (be != NULL && CRAFT_IS_RACK(be))
			craft_rack_set_temperature(CRAFT_RACK(be), g_ascii_strtod(argv[4], NULL));
		say(from, (be != NULL && CRAFT_IS_RACK(be)) ? "Done." : "There is no rack there.");
		return;
	}
	if (sub != NULL && op && craft_claim_name_is_valid(sub))
		who = sub;
	else if (sub != NULL)
	{
		say(from, "/compute: what your racks come to. /compute projects, /compute project ID|none: what spare compute works on. /compute let, share, unlet, offers, lease, leases, end: for and from others.");
		return;
	}
	if (who == NULL)
		return;
	{
		CraftComputeTotals t;
		g_autofree gchar *cpu = NULL;
		g_autofree gchar *gpu = NULL;
		g_autofree gchar *line = NULL;

		craft_compute_totals(self, who, &t);
		cpu = flops(t.cpu);
		gpu = flops(t.gpu);
		line = g_strdup_printf("%s: %u rack%s, %u of %u servers running: GPU %s, CPU %s, %.0f GB, %.1f kW, hottest %.0f degrees.", who, t.racks, t.racks == 1 ? "" : "s",
		                       t.running, t.servers, gpu, cpu, t.storage, t.watts / 1000.0, t.hottest);
		say(from, line);
	}
}

/* ── compute.yaml ────────────────────────────────────────────────────── */

/**
 * craft_compute_save: (skip)
 * @self: the server
 */
void
craft_compute_save(
	CraftServer *self
){
	CraftCompute *c = self->compute;
	g_autofree gchar *path = NULL;
	g_autoptr(GString) out = NULL;
	g_autoptr(GError) error = NULL;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint i;

	if (c == NULL || self->world_dir == NULL)
		return;
	path = g_build_filename(self->world_dir, COMPUTE_YAML, NULL);
	out = g_string_new("# Compute (0.83): serial numbers given to servers, and what players' racks\n# work on and have finished; written by the server.\n");
	g_mutex_lock(&c->lock);
	/* sites: a datacenter wakes with the server, though nobody is near */
	g_string_append_printf(out, "next_serial: %u\nsites:\n", c->next_serial);
	g_hash_table_iter_init(&iter, c->sites);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		const SiteRow *s = v;
		g_autofree gchar *name = craft_net_yaml_quote(s->owner);
		gint x;
		gint y;
		gint z;

		craft_block_key_to_pos(*(gint64 *)k, &x, &y, &z);
		g_string_append_printf(out, "  - { at: [%d, %d, %d], owner: %s, running: %s, free: %s, number: %u }\n", x, y, z, name,
		                       s->running ? "true" : "false", s->free ? "true" : "false", s->number);
	}
	if (g_hash_table_size(c->sites) == 0)
		g_string_append(out, "  []\n");
	g_string_append(out, "owners:\n");
	g_hash_table_iter_init(&iter, c->owners);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		OwnerRow *o = v;
		g_autofree gchar *name = craft_net_yaml_quote(o->shown);

		g_string_append_printf(out, "  - player: %s\n    project: %s\n    projects:\n", name,
		                       o->project >= 0 ? craft_compute_table_get_project(c->table, (guint)o->project)->id : "none");
		for (i = 0; i < c->n_projects; i++)
		{
			gchar done[G_ASCII_DTOSTR_BUF_SIZE];

			g_ascii_formatd(done, sizeof(done), "%.6f", o->done[i]);
			g_string_append_printf(out, "      - { id: %s, level: %u, done: %s }\n", craft_compute_table_get_project(c->table, i)->id, o->level[i], done);
		}
		if (c->n_projects == 0)
			g_string_append(out, "      []\n");
	}
	if (g_hash_table_size(c->owners) == 0)
		g_string_append(out, "  []\n");
	g_mutex_unlock(&c->lock);
	if (!g_file_set_contents_full(path, out->str, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0644, &error))
		g_warning("could not save " COMPUTE_YAML ": %s", error->message);
}

/**
 * craft_compute_load: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads compute.yaml, when there is one.  A damaged entry is left out.
 *
 * Returns: whether it could be read
 */
gboolean
craft_compute_load(
	CraftServer  *self,
	GError      **error
){
	CraftCompute *c = self->compute;
	g_autofree gchar *path = g_build_filename(self->world_dir, COMPUTE_YAML, NULL);
	g_autoptr(YamlParser) parser = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *list;
	guint i;
	guint k;

	if (c == NULL || !g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, error))
		return FALSE;
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (top == NULL)
		return TRUE;
	if (yaml_mapping_has_member(top, "next_serial"))
		c->next_serial = (guint32)CLAMP(yaml_mapping_get_int_member(top, "next_serial"), 1, CRAFT_SERVER_MAX_SERIAL);
	list = yaml_mapping_get_sequence_member(top, "sites");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && i < 10000; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		YamlSequence *at = (m != NULL) ? yaml_mapping_get_sequence_member(m, "at") : NULL;
		const gchar *owner = (m != NULL && yaml_mapping_has_member(m, "owner")) ? yaml_mapping_get_string_member(m, "owner") : NULL;
		SiteRow *s;

		if (at == NULL || yaml_sequence_get_length(at) != 3 || owner == NULL || (*owner != '\0' && !craft_claim_name_is_valid(owner)))
			continue;
		s = site_row(c, craft_block_key((gint)yaml_sequence_get_int_element(at, 0), (gint)yaml_sequence_get_int_element(at, 1),
		                                (gint)yaml_sequence_get_int_element(at, 2)));
		g_free(s->owner);
		s->owner = g_utf8_strdown(owner, -1);
		s->running = yaml_mapping_has_member(m, "running") && yaml_mapping_get_boolean_member(m, "running");
		s->free = yaml_mapping_has_member(m, "free") && yaml_mapping_get_boolean_member(m, "free");
		s->number = (guint)CLAMP(yaml_mapping_get_int_member(m, "number"), 0, 1000000000);
		c->next_site = MAX(c->next_site, s->number + 1);
	}
	list = yaml_mapping_get_sequence_member(top, "owners");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		const gchar *name = (m != NULL && yaml_mapping_has_member(m, "player")) ? yaml_mapping_get_string_member(m, "player") : NULL;
		YamlSequence *levels;
		OwnerRow *o;

		if (name == NULL || !craft_claim_name_is_valid(name) || c->table == NULL)
			continue;
		o = owner_row(c, name);
		levels = yaml_mapping_get_sequence_member(m, "projects");
		for (k = 0; levels != NULL && k < yaml_sequence_get_length(levels); k++)
		{
			YamlMapping *l = yaml_sequence_get_mapping_element(levels, k);
			gint p = (l != NULL && yaml_mapping_has_member(l, "id")) ? craft_compute_table_find_project(c->table, yaml_mapping_get_string_member(l, "id")) : -1;
			gdouble done;

			if (p < 0)
				continue;
			o->level[p] = (guint)CLAMP(yaml_mapping_get_int_member(l, "level"), 0, CRAFT_COMPUTE_PROJECT_LEVELS);
			done = yaml_mapping_get_double_member(l, "done");
			o->done[p] = (isfinite(done) && done > 0.0) ? done : 0.0;
		}
		o->project = yaml_mapping_has_member(m, "project") ? craft_compute_table_find_project(c->table, yaml_mapping_get_string_member(m, "project")) : -1;
		if (o->project >= 0 && o->level[o->project] >= CRAFT_COMPUTE_PROJECT_LEVELS)
			o->project = -1;
	}
	return TRUE;
}
