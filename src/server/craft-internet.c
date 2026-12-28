/* craft-internet.c - the game's own internet: addresses, routes, peers (0.84)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Nothing here touches the real network.  Addresses are numbers
 * (craft-ip.c); a message is a string handed from one in-game computer to
 * another after as long as its way takes.
 *
 * What there is:
 *   cells     every block that passes the net on, saved, as pipelines are:
 *             network cable, switches, and the machines themselves (racks
 *             side by side share a network); fibre apart from them.  Cells
 *             that touch are one component.
 *   hosts     what has an address: computers, racks, site controllers.
 *             They report once a second from their regions and keep their
 *             name and address while they are not loaded.
 *   routers   join the components they touch, a gateway fibre and the
 *             public net too.
 *   segment   a component, or the part of one with the same VLAN number:
 *             everything in it talks without a router.  Each player's
 *             machines in it have a /24 of their own range.
 *
 * The way from one host to another is the quickest over routers that
 * belong to either end (or let others through), found when first asked
 * for and kept until something changes.  Whether it may be gone is another
 * matter, decided by whose the ends are:
 *   the same owner        yes, but for the rules of routers on the way
 *   peers                 yes, on the ports the other one lets them use;
 *                         a peer whose range overlaps is seen under another
 *   over the public net   only a port its owner opened at a gateway
 *   anyone else           no
 *
 * Who asks something over the public net is answered at a port their
 * gateway lends them for a minute, open only to the one they asked.
 *
 * Traffic: every component and router is busy for as long as a message
 * takes at its speed; the next one waits.  So lines fill up without
 * anything being simulated bit by bit.
 *
 * Threads: one lock.  Regions report, look up and send; the global tick
 * finds components again and delivers, while the regions rest.
 *
 * Saved as internet.yaml (world format 48).
 */
#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>
#include <glib/gstdio.h>

#define INTERNET_YAML   "internet.yaml"
/* Fix: CWE-770 - cables are cheap: the graph, the hosts and what waits are capped */
#define MAX_CELLS       (262144u)
#define MAX_HOSTS       (20000u)
#define MAX_ROUTERS     (4096u)
#define MAX_WAITING     (8192u)
#define MAX_PEERS       (64u)
#define MAX_FORWARDS    (32u)
#define SENDS_A_SECOND  (64u)
#define WIRELESS_REACH  (48.0)
#define SILENT_US       (4 * G_USEC_PER_SEC)
/* a line so busy that a message would wait this long drops it */
#define MAX_WAIT_MS     (10000.0)
#define MAX_LOANS       (4096u)
#define LOAN_US         (60 * G_USEC_PER_SEC)
/* Fix: CWE-770 - one player's share of what all have to share */
#define OWNER_HOSTS     (1000u)
#define OWNER_ROUTERS   (200u)
#define HOST_LETTERS    (256u)
#define HOST_ERRANDS    (8u)
#define HOST_LOANS      (64u)
#define CALLS_A_SECOND  (200u)
#define DEAR_A_SECOND   (20u)
#define FILES_A_TICK    (4u)
#define OWNER_LETTERS   (2048u)
#define OWNER_ERRANDS   (128u)
#define OWNER_LOANS     (512u)
#define OWNER_BYTES     (4u << 20)  /* in files under way */
#define FILE_MAX        (262144)
#define FORGET_DAYS     (60u)     /* a machine not heard of for so long may be forgotten when room is short */
#define NAME_DAYS       (7u)      /* a public name is kept so long after it was paid */
#define PUBLIC_REACH    (160)     /* blocks from a settlement's edge its line reaches */

/* milliseconds and megabits a second of what a message passes */
#define MS_SEGMENT      (1.0)
#define MS_ROUTER       (1.0)
#define MS_FIBRE        (2.0)
#define MS_PUBLIC       (20.0)
#define MS_WIRELESS     (3.0)
#define MBIT_CABLE      (100.0)
#define MBIT_FAST       (1000.0)
#define MBIT_FIBRE      (10000.0)
#define MBIT_PUBLIC     (200.0)
#define MBIT_WIRELESS   (50.0)

typedef enum
{
	CELL_NONE,
	CELL_CABLE,      /* cable, switches, machines */
	CELL_FAST,       /* a switch: its component is quicker */
	CELL_WIRELESS,   /* a wireless point, a cable cell too */
	CELL_FIBRE,
	CELL_ROUTER,
	CELL_GATEWAY
} CellKind;

/* a place in the graph: a segment, a fibre component, or the public net */
typedef guint32 Place;
#define LEASE_PLACES  (16u)   /* pieces of network looked at on either side of a lease */
#define PLACE_NONE      (0u)
#define PLACE_PUBLIC    (0xffffffffu)
#define PLACE_FIBRE     (0x80000000u)
/* a line of data/links.yaml: like fibre no segment, with a number of its own */
#define PLACE_LINK(i)   (0xc0000000u | (Place)(i))
#define IS_LINK(p)      ((p) != PLACE_PUBLIC && ((p) >> 30) == 3u)
#define LINK_OF(p)      ((p) & 0xffffu)
#define SEGMENT(comp, vlan) (((Place)(comp) << 6) | (Place)(vlan))
#define MAX_VLAN        (63)

typedef struct
{
	guint64           id;
	CraftNetHostKind  kind;
	gint              at[3];
	gboolean          wireless;
	gchar            *owner;      /* (owned) lower case */
	gchar            *name;       /* (owned) */
	guint32           computer;
	gboolean          router;
	gboolean          fast;
	guint             firewall;
	guint32           address;
	guint32           fixed;      /* an address it insists on, else 0 */
	guint             vlan;
	GArray           *ports;      /* (owned) (element-type guint16): what its program listens on */
	GPtrArray        *shared;     /* (owned) (element-type utf8): who else may use it from afar */
	Place             place;
	gint64            heard;
	guint64           day;        /* the game day it was last heard */
	gboolean          visited;    /* (0.87) somebody else typed on it since its owner last trusted it */
	gboolean          stranger;   /* ... and was the last who did */
	gboolean          trusted;    /* its programs may act for its owner on others: not when it was somebody else's before */
	gint64            second;     /* the second it sent in, and how often */
	guint             sent;
	guint             asked;      /* calls in that second, and dear ones */
	guint             dear;
	guint             waiting;    /* its letters and errands under way */
	guint             errands;
} Host;

typedef struct
{
	guint   port;
	guint64 host;
	guint   to_port;
} Forward;

typedef struct
{
	gchar      *shown;            /* (owned) as written */
	CraftIpNet  range;
	guint       letters;          /* what all their computers have under way */
	guint       errands;
	gsize       bytes;
	guint64     filed;            /* the tick a file of theirs was last read or written */
} Owner;

/* a port of a gateway lent to one of its machines for the answer to what it sent */
typedef struct
{
	gint64  gateway;
	guint   port;
	guint64 host;
	guint   to_port;
	guint32 asked;                /* the public address that may answer */
	const Owner *by;
	gint64  until;
} Loan;

typedef struct
{
	gint64       key;
	gchar       *owner;           /* (owned) lower case */
	CraftNetRouterKind kind;
	gboolean     gateway;         /* its kind is that */
	gboolean     powered;
	gboolean     covered;         /* a dish under a roof */
	gint64       heard;
	gboolean     transit;         /* others' messages may pass */
	CraftIpRule  rules[CRAFT_IP_MAX_RULES];
	guint        n_rules;
	guint32      address;         /* its public address, 0 without */
	gchar       *public_name;     /* (owned) (nullable) */
	guint64      paid;            /* the game day up to which it is paid */
	GArray      *forwards;        /* (owned) (element-type Forward) */
	Place        places[16];      /* what it joins (VLANs apart: any of a component) */
	guint        n_places;
	guint        cost;            /* milliseconds added when ways are compared: larger is used later */
	guint        limit;           /* megabits a second it lets by, 0: all */
	gdouble      busy;            /* until when (ms) */
	guint64      bytes;           /* passed in all */
} Router;

typedef struct
{
	gchar    *a;                  /* (owned) lower case: who asked */
	gchar    *b;                  /* (owned) */
	gboolean  accepted;
	guint16   low[2];             /* the ports a lets b use, and b lets a */
	guint16   high[2];
	gboolean  open[2];
	gboolean  said[2];            /* whether a (b) has chosen those ports */
	CraftIpNet view[2];           /* the range under which a sees b, and b sees a; bits 0: not chosen yet */
} Peer;

typedef struct
{
	gdouble due;                  /* ms */
	guint64 sender;               /* whose it is, to count what is under way */
	Owner  *by;                   /* (owners are never forgotten) */
	guint64 to;                   /* a host */
	guint32 from;                 /* the address the receiver sees */
	guint   from_port;
	guint   port;
	gchar  *text;                 /* (owned) */
} Letter;

/* one step of a way: a router, and the place after it */
typedef struct
{
	gint64 router;
	Place  after;
} Hop;

/* something asked of another computer, done on the global tick */
typedef struct
{
	gdouble  due;
	guint64  from;
	guint64  to;
	guint32  number;
	Owner   *by;
	gsize    bytes;
	gchar   *what;                /* (owned) */
	gchar   *a;                   /* (owned) (nullable) */
	gchar   *b;                   /* (owned) (nullable) */
} Errand;

struct _CraftInternet
{
	GMutex      lock;
	GHashTable *cells;            /* block key → CellKind */
	GHashTable *comp;             /* block key → component (cable and fibre) */
	GHashTable *speed;            /* component → megabits as GUINT */
	GHashTable *busy;             /* Place → gdouble* until when */
	GHashTable *hosts;            /* id → Host (owned) */
	GHashTable *routers;          /* block key → Router (owned) */
	GHashTable *owners;           /* name → Owner (owned) */
	GPtrArray  *peers;            /* (element-type Peer) (owned) */
	GHashTable *names;            /* "owner\nname" → Host */
	GHashTable *addresses;        /* "owner address" → Host, as last settled */
	GArray     *joined;           /* (element-type Hop): a way over the public net, put together */
	guint64     day;
	CraftLinkTable *links;        /* (owned) (nullable) */
	gdouble     link_mbit[CRAFT_LINKS_MAX];  /* what each carries now, 0: down */
	GArray     *points;           /* (element-type gint64): wireless points */
	GHashTable *paths;            /* "place place owner owner" → GArray of gint64 router keys (nullable value: none) */
	GArray     *loans;            /* (element-type Loan) */
	guint       next_loan;
	GSequence  *letters;          /* (element-type Letter) by due */
	GSequence  *errands;          /* (element-type Errand) by due */
	guint32     next_errand;
	gboolean    dirty;            /* cells changed: components are to be found again */
	gboolean    moved;            /* hosts or routers changed: places and addresses are */
	guint64     searched;         /* the tick components were last searched */
	guint64     rebuilt;          /* ... and places settled */
	gboolean    changed;
};

/* ── small things ────────────────────────────────────────────────────── */

static gdouble
now_ms(void)
{
	return (gdouble)g_get_monotonic_time() / 1000.0;
}

static void
host_free(
	gpointer data
){
	Host *h = data;

	g_free(h->owner);
	g_free(h->name);
	g_array_unref(h->ports);
	g_ptr_array_unref(h->shared);
	g_free(h);
}

static void
router_free(
	gpointer data
){
	Router *r = data;

	g_free(r->owner);
	g_free(r->public_name);
	g_array_unref(r->forwards);
	g_free(r);
}

static void
owner_free(
	gpointer data
){
	Owner *o = data;

	g_free(o->shown);
	g_free(o);
}

static void
peer_free(
	gpointer data
){
	Peer *p = data;

	g_free(p->a);
	g_free(p->b);
	g_free(p);
}

static void
letter_free(
	gpointer data
){
	Letter *l = data;

	g_free(l->text);
	g_free(l);
}

static void
errand_free(
	gpointer data
){
	Errand *e = data;

	g_free(e->what);
	g_free(e->a);
	g_free(e->b);
	g_free(e);
}

static gint
by_due(
	gconstpointer a,
	gconstpointer b,
	gpointer      data
){
	(void)data;
	return (*(const gdouble *)a > *(const gdouble *)b) - (*(const gdouble *)a < *(const gdouble *)b);
}

/* a host's name comes into the table of names, or leaves it; under the lock */
static void
name_index(
	CraftInternet *n,
	Host          *h,
	gboolean       add
){
	g_autofree gchar *key = g_strdup_printf("%s\n%s", h->owner, h->name);

	if (add)
		g_hash_table_replace(n->names, g_steal_pointer(&key), h);
	else if (g_hash_table_lookup(n->names, key) == h)
		g_hash_table_remove(n->names, key);
}

/* takes a host's address away.  Fix: CWE-416 - always here: an entry left in
 * the table of addresses would outlive the host */
static void
take_address(
	CraftInternet *n,
	Host          *h
){
	g_autofree gchar *key = g_strdup_printf("%s %u", h->owner, h->address);

	if (g_hash_table_lookup(n->addresses, key) == h)
		g_hash_table_remove(n->addresses, key);
	h->address = 0;
}

/* forgets a host, everywhere; under the lock */
static void
drop_host(
	CraftInternet *n,
	guint64        id
){
	Host *h = g_hash_table_lookup(n->hosts, &id);

	if (h == NULL)
		return;
	name_index(n, h, FALSE);
	take_address(n, h);
	g_hash_table_remove(n->hosts, &id);
	n->moved = TRUE;
	n->changed = TRUE;
}

/* closes what gateways have open to a machine that is somebody else's now */
static void
close_doors(
	CraftInternet *n,
	guint64        id
){
	GHashTableIter iter;
	gpointer v;
	guint i;

	g_hash_table_iter_init(&iter, n->routers);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Router *r = v;

		for (i = 0; i < r->forwards->len; i++)
			if (g_array_index(r->forwards, Forward, i).host == id)
				g_array_remove_index_fast(r->forwards, i--);
	}
	for (i = 0; i < n->loans->len; i++)
		if (g_array_index(n->loans, Loan, i).host == id)
			g_array_remove_index_fast(n->loans, i--);
}

/* what a block is to the net, by its name (any cell of a tall one) */
static CellKind
cell_kind(
	const gchar *name
){
	if (name == NULL)
		return CELL_NONE;
	if (g_strcmp0(name, "network_cable") == 0 || g_strcmp0(name, "network_adapter") == 0 || g_strcmp0(name, "computer") == 0 ||
	    g_str_has_prefix(name, "rack_") || g_str_has_prefix(name, "workstation") || g_str_has_prefix(name, "site_controller"))
		return CELL_CABLE;
	if (g_strcmp0(name, "network_switch") == 0)
		return CELL_FAST;
	if (g_strcmp0(name, "wireless_point") == 0)
		return CELL_WIRELESS;
	if (g_strcmp0(name, "fibre_line") == 0)
		return CELL_FIBRE;
	if (g_strcmp0(name, "network_router") == 0)
		return CELL_ROUTER;
	if (g_strcmp0(name, "network_gateway") == 0)
		return CELL_GATEWAY;
	/* (0.90) they join cables as a router does */
	if (g_strcmp0(name, "satellite_uplink") == 0 || g_strcmp0(name, "deep_space_dish") == 0)
		return CELL_ROUTER;
	return CELL_NONE;
}

static gboolean
conducts(
	CellKind k
){
	return k == CELL_CABLE || k == CELL_FAST || k == CELL_WIRELESS;
}

/* the owner's row, made with a range of its own when there is none; under the lock */
static Owner *
owner_row(
	CraftInternet *n,
	const gchar   *name
){
	g_autofree gchar *key = g_utf8_strdown(name != NULL ? name : "", -1);
	Owner *o = g_hash_table_lookup(n->owners, key);

	if (o == NULL)
	{
		guint8 taken[256] = { 0 };
		GHashTableIter iter;
		gpointer v;
		guint i;

		g_hash_table_iter_init(&iter, n->owners);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			taken[(((Owner *)v)->range.address >> 16) & 255u] = 1;
		for (i = 1; i < 200 && taken[i]; i++)
			;
		o = g_new0(Owner, 1);
		o->shown = g_strdup(name != NULL ? name : "");
		o->range.address = (10u << 24) | ((i < 200 ? i : 1 + g_str_hash(key) % 199) << 16);
		o->range.bits = 16;
		g_hash_table_insert(n->owners, g_steal_pointer(&key), o);
		n->changed = TRUE;
	}
	return o;
}

/* the accepted peering of two owners, and which side @a is on; under the lock */
static Peer *
peering(
	CraftInternet *n,
	const gchar   *a,
	const gchar   *b,
	guint         *side
){
	guint i;

	for (i = 0; i < n->peers->len; i++)
	{
		Peer *p = g_ptr_array_index(n->peers, i);

		if ((g_strcmp0(p->a, a) == 0 && g_strcmp0(p->b, b) == 0) || (g_strcmp0(p->b, a) == 0 && g_strcmp0(p->a, b) == 0))
		{
			if (side != NULL)
				*side = (g_strcmp0(p->a, a) == 0) ? 0 : 1;
			return p;
		}
	}
	return NULL;
}

/*
 * view_of:
 *
 * The range under which @viewer sees the network of a peer: the peer's own,
 * unless that overlaps the viewer's or another peer's; then a free one from
 * 10.255 down.  Fix: CWE-290 - chosen once and kept: a peer who takes the
 * range of another must not come to stand where the viewer's rules expect
 * that one.  FALSE for who is no peer.
 */
static gboolean
view_of(
	CraftInternet *n,
	const gchar   *viewer,
	const gchar   *peer,
	CraftIpNet    *out
){
	guint side = 0;
	Peer *p = peering(n, viewer, peer, &side);
	CraftIpNet own;
	CraftIpNet theirs;
	CraftIpNet view;
	guint next = 255;

	if (p == NULL || !p->accepted)
		return FALSE;
	own = owner_row(n, viewer)->range;
	theirs = owner_row(n, peer)->range;
	view = theirs;
	if (p->view[side].bits != 0)
	{
		/* (a range that changed its size is seen where it was, so that rules for it hold) */
		view.address = p->view[side].address & (0xffffffffu << (32 - theirs.bits));
	}
	for (;;)
	{
		gboolean clash = view.bits != theirs.bits || craft_ip_net_overlaps(&view, &own);
		guint i;

		for (i = 0; !clash && i < n->peers->len; i++)
		{
			const Peer *q = g_ptr_array_index(n->peers, i);
			guint qs = (g_strcmp0(q->a, viewer) == 0) ? 0 : 1;

			if (q == p || (qs == 1 && g_strcmp0(q->b, viewer) != 0) || q->view[qs].bits == 0)
				continue;
			clash = craft_ip_net_overlaps(&q->view[qs], &view);
		}
		if (!clash)
			break;
		if (next < 200)
			return FALSE;
		view.address = (10u << 24) | (next-- << 16);
		view.bits = theirs.bits;
	}
	if (view.bits != p->view[side].bits || view.address != p->view[side].address)
	{
		p->view[side] = view;
		n->changed = TRUE;
	}
	*out = view;
	return TRUE;
}

/* the address under which @viewer (an owner) sees @h */
static guint32
seen_address(
	CraftInternet *n,
	const gchar   *viewer,
	const Host    *h
){
	CraftIpNet view;

	if (g_strcmp0(viewer, h->owner) == 0)
		return h->address;
	if (!view_of(n, viewer, h->owner, &view))
		return CRAFT_IP_NONE;
	return craft_ip_translate(&owner_row(n, h->owner)->range, &view, h->address);
}

/* ── the graph ───────────────────────────────────────────────────────── */

/**
 * craft_internet_init: (skip)
 * @self: the server
 */
void
craft_internet_init(
	CraftServer *self
){
	CraftInternet *n = g_new0(CraftInternet, 1);

	g_mutex_init(&n->lock);
	n->cells = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	n->comp = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	n->speed = g_hash_table_new(g_direct_hash, g_direct_equal);
	n->busy = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	n->hosts = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, host_free);
	n->routers = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, router_free);
	n->owners = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, owner_free);
	n->peers = g_ptr_array_new_with_free_func(peer_free);
	n->points = g_array_new(FALSE, FALSE, sizeof(gint64));
	n->names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	n->addresses = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	n->joined = g_array_new(FALSE, FALSE, sizeof(Hop));
	n->paths = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	n->loans = g_array_new(FALSE, FALSE, sizeof(Loan));
	n->letters = g_sequence_new(letter_free);
	n->errands = g_sequence_new(errand_free);
	n->next_errand = 1;
	/* (0.90) without its lines the net goes no further than fibre does */
	{
		g_autoptr(GError) error = NULL;

		n->links = craft_link_table_load(craft_get_data_dir(), &error);
		if (n->links == NULL)
			g_warning("%s", error->message);
	}
	self->internet = n;
}

static void
clear_paths(
	CraftInternet *n
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, n->paths);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (v != NULL)
			g_array_unref(v);
	g_hash_table_remove_all(n->paths);
}

/**
 * craft_internet_free: (skip)
 * @self: the server, its regions stopped
 */
void
craft_internet_free(
	CraftServer *self
){
	CraftInternet *n = self->internet;

	if (n == NULL)
		return;
	self->internet = NULL;
	clear_paths(n);
	g_hash_table_unref(n->paths);
	g_hash_table_unref(n->cells);
	g_hash_table_unref(n->comp);
	g_hash_table_unref(n->speed);
	g_hash_table_unref(n->busy);
	g_hash_table_unref(n->names);
	g_hash_table_unref(n->addresses);
	g_array_unref(n->joined);
	g_hash_table_unref(n->hosts);
	g_hash_table_unref(n->routers);
	g_hash_table_unref(n->owners);
	g_clear_object(&n->links);
	g_ptr_array_unref(n->peers);
	g_array_unref(n->points);
	g_array_unref(n->loans);
	g_sequence_free(n->letters);
	g_sequence_free(n->errands);
	g_mutex_clear(&n->lock);
	g_free(n);
}

/* a cell comes, goes or stays; under the lock */
static void
set_cell(
	CraftInternet *n,
	gint64         key,
	CellKind       kind
){
	CellKind was = (CellKind)GPOINTER_TO_UINT(g_hash_table_lookup(n->cells, &key));

	if (kind == CELL_NONE)
	{
		if (g_hash_table_remove(n->routers, &key))
			n->moved = TRUE;
		/* a rack or controller is known by its block: broken, it is gone (a
		 * computer keeps its name wherever it goes) */
		drop_host(n, (guint64)key);
	}
	if (was == kind || (kind != CELL_NONE && was == CELL_NONE && g_hash_table_size(n->cells) >= MAX_CELLS))
		return;
	if (kind == CELL_NONE)
		g_hash_table_remove(n->cells, &key);
	else
		g_hash_table_replace(n->cells, g_memdup2(&key, sizeof(key)), GUINT_TO_POINTER((guint)kind));
	n->dirty = TRUE;
	n->changed = TRUE;
}

/**
 * craft_internet_block_changed: (skip)
 * @self: the server
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @old_id: what was there
 * @new_id: what is there now
 *
 * From any region thread, for every block that changes.
 */
void
craft_internet_block_changed(
	CraftServer *self,
	gint         x,
	gint         y,
	gint         z,
	guint16      old_id,
	guint16      new_id
){
	CraftInternet *n = self->internet;
	CellKind was = cell_kind(old_id != LRG_VOXEL_AIR ? lrg_voxel_block_registry_get_name(self->registry, old_id) : NULL);
	CellKind now = cell_kind(new_id != LRG_VOXEL_AIR ? lrg_voxel_block_registry_get_name(self->registry, new_id) : NULL);

	if (n == NULL || (was == CELL_NONE && now == CELL_NONE))
		return;
	g_mutex_lock(&n->lock);
	set_cell(n, craft_block_key(x, y, z), now);
	g_mutex_unlock(&n->lock);
}

/**
 * craft_internet_chunk_arrived: (skip)
 * @self: the server (global tick)
 * @chunk: a chunk that was just loaded
 * @cx: chunk X
 * @cy: chunk Y
 * @cz: chunk Z
 *
 * Cables laid before there was a net to join (0.83 and older) join it now.
 */
void
craft_internet_chunk_arrived(
	CraftServer   *self,
	LrgVoxelChunk *chunk,
	gint           cx,
	gint           cy,
	gint           cz
){
	static const gchar *const names[] = { "network_cable", "computer", "rack_full", "rack_half", "rack_open", "rack_tall", "rack_liquid", "rack_wall" };
	CraftInternet *n = self->internet;
	gboolean any = FALSE;
	guint i;
	guint x;
	guint y;
	guint z;

	if (n == NULL || lrg_voxel_chunk_is_uniform(chunk, NULL))
		return;
	for (i = 0; i < G_N_ELEMENTS(names) && !any; i++)
	{
		guint16 id = lrg_voxel_block_registry_lookup(self->registry, names[i]);

		any = id != LRG_VOXEL_AIR && lrg_voxel_chunk_count_id(chunk, id) > 0;
	}
	if (!any)
		return;
	g_mutex_lock(&n->lock);
	for (y = 0; y < LRG_VOXEL_CHUNK_SIZE; y++)
		for (z = 0; z < LRG_VOXEL_CHUNK_SIZE; z++)
			for (x = 0; x < LRG_VOXEL_CHUNK_SIZE; x++)
			{
				guint16 id = lrg_voxel_chunk_get(chunk, x, y, z);
				CellKind k = (id != LRG_VOXEL_AIR) ? cell_kind(lrg_voxel_block_registry_get_name(self->registry, id)) : CELL_NONE;

				if (k != CELL_NONE)
					set_cell(n, craft_block_key(cx * LRG_VOXEL_CHUNK_SIZE + (gint)x, cy * LRG_VOXEL_CHUNK_SIZE + (gint)y,
					                            cz * LRG_VOXEL_CHUNK_SIZE + (gint)z), k);
			}
	g_mutex_unlock(&n->lock);
}

static const gint sides[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };

static gint64
beside(
	gint64 key,
	guint  side
){
	gint x;
	gint y;
	gint z;

	craft_block_key_to_pos(key, &x, &y, &z);
	return craft_block_key(x + sides[side][0], y + sides[side][1], z + sides[side][2]);
}

/* finds the components of cable and of fibre again; under the lock */
static void
find_components(
	CraftInternet *n
){
	g_autoptr(GArray) todo = g_array_new(FALSE, FALSE, sizeof(gint64));
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint next = 1;

	g_hash_table_remove_all(n->comp);
	g_hash_table_remove_all(n->speed);
	/* the numbers of components change: so do the lines that were busy */
	g_hash_table_remove_all(n->busy);
	g_array_set_size(n->points, 0);
	g_hash_table_iter_init(&iter, n->cells);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		CellKind kind = (CellKind)GPOINTER_TO_UINT(v);
		gboolean fibre = kind == CELL_FIBRE;
		gdouble speed = fibre ? MBIT_FIBRE : MBIT_CABLE;
		guint i;

		if (kind == CELL_WIRELESS)
			g_array_append_val(n->points, *(gint64 *)k);
		if ((!fibre && !conducts(kind)) || g_hash_table_contains(n->comp, k))
			continue;
		g_array_set_size(todo, 0);
		g_array_append_val(todo, *(gint64 *)k);
		g_hash_table_insert(n->comp, g_memdup2(k, sizeof(gint64)), GUINT_TO_POINTER(next));
		for (i = 0; i < todo->len; i++)
		{
			gint64 at = g_array_index(todo, gint64, i);
			guint s;

			if ((CellKind)GPOINTER_TO_UINT(g_hash_table_lookup(n->cells, &at)) == CELL_FAST)
				speed = MBIT_FAST;
			for (s = 0; s < 6; s++)
			{
				gint64 b = beside(at, s);
				CellKind bk = (CellKind)GPOINTER_TO_UINT(g_hash_table_lookup(n->cells, &b));

				if ((fibre ? bk != CELL_FIBRE : !conducts(bk)) || g_hash_table_contains(n->comp, &b))
					continue;
				g_hash_table_insert(n->comp, g_memdup2(&b, sizeof(b)), GUINT_TO_POINTER(next));
				g_array_append_val(todo, b);
			}
		}
		g_hash_table_insert(n->speed, GUINT_TO_POINTER(next), GUINT_TO_POINTER((guint)speed));
		next++;
	}
}

/* the component a host is in: its block's, or a wireless point's in reach */
static guint
component_of(
	CraftInternet *n,
	const Host    *h
){
	gint64 key;
	guint best = 0;
	gdouble far = WIRELESS_REACH;
	guint i;

	if (!h->wireless)
	{
		key = craft_block_key(h->at[0], h->at[1], h->at[2]);
		return GPOINTER_TO_UINT(g_hash_table_lookup(n->comp, &key));
	}
	for (i = 0; i < n->points->len; i++)
	{
		gint64 p = g_array_index(n->points, gint64, i);
		gint x;
		gint y;
		gint z;
		gdouble d;

		craft_block_key_to_pos(p, &x, &y, &z);
		d = sqrt((gdouble)(x - h->at[0]) * (x - h->at[0]) + (gdouble)(y - h->at[1]) * (y - h->at[1]) + (gdouble)(z - h->at[2]) * (z - h->at[2]));
		if (d < far)
		{
			far = d;
			best = GPOINTER_TO_UINT(g_hash_table_lookup(n->comp, &p));
		}
	}
	return best;
}

static gint
host_order(
	gconstpointer a,
	gconstpointer b
){
	const Host *x = *(Host *const *)a;
	const Host *y = *(Host *const *)b;

	return (x->id > y->id) - (x->id < y->id);
}

/* whether a router joins a place, all VLANs of a component being one here */
static gboolean
router_joins(
	const Router *r,
	Place         p
){
	guint i;

	for (i = 0; i < r->n_places; i++)
		if (r->places[i] == p || (p != PLACE_PUBLIC && (p & PLACE_FIBRE) == 0 && r->places[i] != PLACE_PUBLIC &&
		                          (r->places[i] & PLACE_FIBRE) == 0 && (r->places[i] >> 6) == (p >> 6)))
			return TRUE;
	return FALSE;
}

static gboolean
router_up(
	CraftServer  *self,
	const Router *r
){
	(void)self;
	/* its chunk asleep, it keeps the state it had, as a pump station does */
	return r->powered;
}

/*
 * settle_places:
 *
 * Where every host and router is, then every host's address: a player's
 * machines in one segment share a /24 of their range, the one they already
 * have addresses of when they can, so that addresses stay when cables
 * change.
 */
static void
settle_places(
	CraftServer   *self,
	CraftInternet *n
){
	g_autoptr(GPtrArray) order = g_ptr_array_new();
	g_autoptr(GHashTable) nets = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);  /* "place owner" → third byte + 1 */
	g_autoptr(GHashTable) used = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);  /* "owner third" */
	g_autoptr(GHashTable) taken = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_hash_table_unref);
	GHashTableIter iter;
	gpointer v;
	guint pass;
	guint i;

	/* 1. routers */
	g_hash_table_iter_init(&iter, n->routers);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Router *r = v;
		guint s;

		r->n_places = 0;
		for (s = 0; s < 7; s++)
		{
			/* a rack that is a router is a cell of a component itself */
			gint64 b = (s < 6) ? beside(r->key, s) : r->key;
			guint c = GPOINTER_TO_UINT(g_hash_table_lookup(n->comp, &b));
			CellKind bk = (CellKind)GPOINTER_TO_UINT(g_hash_table_lookup(n->cells, &b));
			Place p;

			if (c == 0 || (bk == CELL_FIBRE && !r->gateway))
				continue;
			p = (bk == CELL_FIBRE) ? (PLACE_FIBRE | c) : SEGMENT(c, 0);
			if (!router_joins(r, p) && r->n_places < G_N_ELEMENTS(r->places) - 1)
				r->places[r->n_places++] = p;
		}
		if (r->gateway && r->address != 0)
			r->places[r->n_places++] = PLACE_PUBLIC;
		/* (0.90) through the sky: every line of its kind that is up here */
		if (n->links != NULL && r->kind >= CRAFT_NET_UPLINK)
		{
			gint x;
			gint y;
			gint z;
			guint l;

			craft_block_key_to_pos(r->key, &x, &y, &z);
			for (l = 0; l < craft_link_table_get_count(n->links) && r->n_places < G_N_ELEMENTS(r->places) - 1; l++)
			{
				const CraftLinkSpec *spec = craft_link_table_get(n->links, l);

				if (spec->dish == (r->kind == CRAFT_NET_DISH) && (spec->worlds & (1u << craft_dimension_at(x, z))) != 0 && n->link_mbit[l] > 0.0)
					r->places[r->n_places++] = PLACE_LINK(l);
			}
		}
	}

	/* 2. hosts, in a fixed order, so that the same world gives the same addresses */
	g_hash_table_iter_init(&iter, n->hosts);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		g_ptr_array_add(order, v);
	g_ptr_array_sort(order, host_order);
	for (i = 0; i < order->len; i++)
	{
		Host *h = g_ptr_array_index(order, i);
		guint c = component_of(n, h);

		h->place = (c != 0) ? SEGMENT(c, h->vlan) : PLACE_NONE;
	}

	/* 3. a /24 of its owner's range for each owner in each segment: first
	 * those who keep theirs, then new ones */
	for (pass = 0; pass < 2; pass++)
		for (i = 0; i < order->len; i++)
		{
			Host *h = g_ptr_array_index(order, i);
			g_autofree gchar *here = g_strdup_printf("%u %s", h->place, h->owner);
			const CraftIpNet *range;
			guint32 had = h->fixed != 0 ? h->fixed : h->address;
			guint third;

			if (h->place == PLACE_NONE || g_hash_table_contains(nets, here))
				continue;
			range = &owner_row(n, h->owner)->range;
			third = (pass == 0) ? (had >> 8) & 255u : (range->address >> 8) & 255u;
			if (pass == 0 && (had == 0 || !craft_ip_net_has(range, had)))
				continue;
			for (; third < 256; third++)
			{
				g_autofree gchar *mark = g_strdup_printf("%s %u", h->owner, third);

				if (!craft_ip_net_has(range, (range->address & 0xffff0000u) | (third << 8)))
					break;
				if (!g_hash_table_contains(used, mark))
				{
					g_hash_table_add(used, g_steal_pointer(&mark));
					g_hash_table_insert(nets, g_steal_pointer(&here), GUINT_TO_POINTER(third + 1));
					break;
				}
				if (pass == 0)
					break;
			}
		}

	/* 4. addresses: fixed ones, then what each had, then new */
	for (pass = 0; pass < 3; pass++)
		for (i = 0; i < order->len; i++)
		{
			Host *h = g_ptr_array_index(order, i);
			g_autofree gchar *here = g_strdup_printf("%u %s", h->place, h->owner);
			guint third = (h->place != PLACE_NONE) ? GPOINTER_TO_UINT(g_hash_table_lookup(nets, here)) : 0;
			CraftIpNet net;
			GHashTable *t;
			guint32 got;

			if (third == 0)
			{
				/* off the net it keeps its address for when it is back */
				if (pass == 2 && h->place != PLACE_NONE)
					h->address = 0;
				continue;
			}
			net.address = (owner_row(n, h->owner)->range.address & 0xffff0000u) | ((third - 1) << 8);
			net.bits = 24;
			t = g_hash_table_lookup(taken, here);
			if (t == NULL)
			{
				t = g_hash_table_new(g_direct_hash, g_direct_equal);
				g_hash_table_insert(taken, g_strdup(here), t);
			}
			if (h->address != 0 && g_hash_table_lookup(t, GUINT_TO_POINTER(h->address)) == h)
				continue;
			if (pass == 0 && (h->fixed == 0 || !craft_ip_net_has(&net, h->fixed) || g_hash_table_contains(t, GUINT_TO_POINTER(h->fixed))))
				continue;
			if (pass == 1 && (h->address == 0 || !craft_ip_net_has(&net, h->address) || g_hash_table_contains(t, GUINT_TO_POINTER(h->address))))
				continue;
			got = (pass == 0) ? h->fixed : (pass == 1) ? h->address : craft_ip_net_pick(&net, t, CRAFT_IP_NONE);
			if (got != h->address)
				n->changed = TRUE;
			h->address = got;
			if (got != 0)
				g_hash_table_insert(t, GUINT_TO_POINTER(got), h);
		}
	g_hash_table_remove_all(n->addresses);
	for (i = 0; i < order->len; i++)
	{
		Host *h = g_ptr_array_index(order, i);

		if (h->place != PLACE_NONE && h->address != 0)
			g_hash_table_replace(n->addresses, g_strdup_printf("%s %u", h->owner, h->address), h);
	}
	(void)self;
	clear_paths(n);
}

/* ── ways ────────────────────────────────────────────────────────────── */

typedef struct
{
	Place   place;
	gdouble cost;
	gint    from;       /* index of the place before it */
	Router *over;       /* the router between them */
	gboolean done;
} Stop;

static const gchar *const kind_names[] = { "router", "gateway", "uplink", "dish" };
static const gchar *const titles[] = { "Router", "Gateway", "Satellite uplink", "Deep space dish" };

static gdouble
place_ms(
	const CraftInternet *n,
	Place                p
){
	if (IS_LINK(p))
		return craft_link_table_get(n->links, LINK_OF(p))->ms;
	return (p == PLACE_PUBLIC) ? MS_PUBLIC : (p & PLACE_FIBRE) != 0 ? MS_FIBRE : MS_SEGMENT;
}

static gdouble
place_mbit(
	CraftInternet *n,
	Place          p
){
	guint c = (p & PLACE_FIBRE) != 0 ? (p & ~PLACE_FIBRE) : (p >> 6);
	guint s;

	if (p == PLACE_PUBLIC)
		return MBIT_PUBLIC;
	if (IS_LINK(p))
		return MAX(n->link_mbit[LINK_OF(p)], 1.0);
	s = GPOINTER_TO_UINT(g_hash_table_lookup(n->speed, GUINT_TO_POINTER(c)));
	return s > 0 ? (gdouble)s : MBIT_CABLE;
}

/*
 * find_way:
 *
 * The quickest way between two places over routers of either owner, or
 * ones that let others through.  Returns the routers as (block key, place
 * after it) pairs, NULL when there is none.
 */
static GArray *
search_way(
	CraftServer   *self,
	CraftInternet *n,
	Place          from,
	Place          to,
	const gchar   *a,
	const gchar   *b,
	gboolean       strangers
){
	g_autoptr(GArray) stops = NULL;
	g_autoptr(GHashTable) known_places = NULL;     /* Place → its stop + 1 */
	g_autoptr(GPtrArray) usable = NULL;
	GArray *way = NULL;
	Stop first = { from, 0.0, -1, NULL, FALSE };
	GHashTableIter iter;
	gpointer v;

	usable = g_ptr_array_new();
	g_hash_table_iter_init(&iter, n->routers);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Router *r = v;

		if (router_up(self, r) && r->n_places > 0 && ((strangers && r->transit) || g_strcmp0(r->owner, a) == 0 || g_strcmp0(r->owner, b) == 0))
			g_ptr_array_add(usable, r);
	}
	stops = g_array_new(FALSE, FALSE, sizeof(Stop));
	known_places = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_array_append_val(stops, first);
	g_hash_table_insert(known_places, GUINT_TO_POINTER(from), GUINT_TO_POINTER(1));
	for (;;)
	{
		gint best = -1;
		guint i;
		guint u;
		Stop here;

		for (i = 0; i < stops->len; i++)
			if (!g_array_index(stops, Stop, i).done && (best < 0 || g_array_index(stops, Stop, i).cost < g_array_index(stops, Stop, best).cost))
				best = (gint)i;
		if (best < 0)
			break;
		g_array_index(stops, Stop, best).done = TRUE;
		here = g_array_index(stops, Stop, best);
		if (here.place == to)
		{
			gint at = best;

			way = g_array_new(FALSE, FALSE, sizeof(Hop));
			while (g_array_index(stops, Stop, at).from >= 0)
			{
				Hop h = { g_array_index(stops, Stop, at).over->key, g_array_index(stops, Stop, at).place };

				g_array_prepend_val(way, h);
				at = g_array_index(stops, Stop, at).from;
			}
			break;
		}
		for (u = 0; u < usable->len; u++)
		{
			Router *r = g_ptr_array_index(usable, u);
			guint p;

			if (!router_joins(r, here.place))
				continue;
			for (p = 0; p <= r->n_places; p++)
			{
				/* (the VLAN one is going to, in a component it joins) */
				Place next = (p < r->n_places) ? r->places[p] : to;
				gdouble cost;
				guint k;

				if (next == here.place || (p == r->n_places && !router_joins(r, to)))
					continue;
				cost = here.cost + MS_ROUTER + r->cost + place_ms(n, next);
				k = GPOINTER_TO_UINT(g_hash_table_lookup(known_places, GUINT_TO_POINTER(next)));
				if (k > 0)
				{
					Stop *seen = &g_array_index(stops, Stop, k - 1);

					if (!seen->done && cost < seen->cost)
					{
						seen->cost = cost;
						seen->from = best;
						seen->over = r;
					}
				}
				else if (stops->len < 2000)
				{
					Stop fresh = { next, cost, best, r, FALSE };

					g_array_append_val(stops, fresh);
					g_hash_table_insert(known_places, GUINT_TO_POINTER(next), GUINT_TO_POINTER(stops->len));
				}
			}
		}
	}
	return way;
}

/*
 * find_way:
 *
 * The quickest way from one place to another for what @a sends to @b, as
 * steps, or %NULL; kept until something changes.  Not to be held over
 * another call.
 */
static GArray *
find_way(
	CraftServer   *self,
	CraftInternet *n,
	Place          from,
	Place          to,
	const gchar   *a,
	const gchar   *b
){
	g_autofree gchar *key = g_strdup_printf("%u %u %s %s", from, to, a, b);
	GArray *way;
	gpointer known;

	if (g_hash_table_lookup_extended(n->paths, key, NULL, &known))
		return known;
	/* Fix: CWE-300 - routers strangers lend come second, however quick: else
	 * anyone could lay a shorter line and draw what is sent through theirs */
	way = search_way(self, n, from, to, a, b, FALSE);
	if (way == NULL)
		way = search_way(self, n, from, to, a, b, TRUE);
	/* Fix: CWE-770 - no more ways remembered than a busy server needs */
	if (g_hash_table_size(n->paths) > 20000)
		clear_paths(n);
	g_hash_table_insert(n->paths, g_steal_pointer(&key), way);
	return way;
}

/* who an address or name means to @from: a host, or an open port at a gateway */
typedef struct
{
	Host    *host;
	Router  *gateway;      /* reached over the public net, through this one */
	guint32  address;      /* what the asker calls it */
	gchar   *service;      /* (owned) (nullable) one of the public net's own services */
} Target;

static const gchar *const services[] = { "weather", "market", "time" };

static Host *
host_at(
	CraftInternet *n,
	const gchar   *owner,
	guint32        address
){
	g_autofree gchar *key = g_strdup_printf("%s %u", owner, address);

	return g_hash_table_lookup(n->addresses, key);
}

static Host *
host_named(
	CraftInternet *n,
	const gchar   *owner,
	const gchar   *name
){
	g_autofree gchar *key = g_strdup_printf("%s\n%s", owner, name);

	return g_hash_table_lookup(n->names, key);
}

/* reads @text for @from; FALSE with a reason */
static gboolean
resolve(
	CraftInternet *n,
	const Host    *from,
	const gchar   *text,
	Target        *t,
	gchar        **why
){
	guint32 a;
	GHashTableIter iter;
	gpointer v;
	guint i;

	memset(t, 0, sizeof(*t));
	if (text == NULL || strlen(text) > 80)
	{
		*why = g_strdup("that is no name or address");
		return FALSE;
	}
	if (craft_ip_parse(text, &a))
	{
		t->address = a;
		if (craft_ip_net_has(&owner_row(n, from->owner)->range, a))
			t->host = host_at(n, from->owner, a);
		else if (craft_ip_is_private(a))
		{
			for (i = 0; i < n->peers->len && t->host == NULL; i++)
			{
				const Peer *p = g_ptr_array_index(n->peers, i);
				const gchar *other = (g_strcmp0(p->a, from->owner) == 0) ? p->b : (g_strcmp0(p->b, from->owner) == 0) ? p->a : NULL;
				CraftIpNet view;

				if (other == NULL || !p->accepted)
					continue;
				if (view_of(n, from->owner, other, &view) && craft_ip_net_has(&view, a))
					t->host = host_at(n, other, craft_ip_translate(&view, &owner_row(n, other)->range, a));
			}
			/* a friend's machine plugged into one's own cable has one's own range: above */
		}
		else
		{
			g_hash_table_iter_init(&iter, n->routers);
			while (g_hash_table_iter_next(&iter, NULL, &v))
				if (((Router *)v)->address == a)
					t->gateway = v;
		}
		if (t->host == NULL && t->gateway == NULL)
			*why = g_strdup_printf("nothing has the address %s", text);
		return t->host != NULL || t->gateway != NULL;
	}
	{
		g_autofree gchar *low = g_ascii_strdown(text, -1);
		gchar *dot = strchr(low, '.');

		if (dot != NULL)
			*dot++ = '\0';
		if (dot != NULL && g_strcmp0(dot, "net") == 0)
		{
			for (i = 0; i < G_N_ELEMENTS(services); i++)
				if (g_strcmp0(low, services[i]) == 0)
				{
					t->service = g_strdup(low);
					t->address = (100u << 24) | (i + 1);
					return TRUE;
				}
			g_hash_table_iter_init(&iter, n->routers);
			while (g_hash_table_iter_next(&iter, NULL, &v))
				if (((Router *)v)->address != 0 && g_strcmp0(((Router *)v)->public_name, low) == 0)
				{
					t->gateway = v;
					t->address = t->gateway->address;
				}
		}
		else
		{
			const Peer *p = (dot != NULL && g_strcmp0(dot, from->owner) != 0) ? peering(n, from->owner, dot, NULL) : NULL;

			/* Fix: CWE-203 - who is no peer is not told which names there are */
			if (dot == NULL || g_strcmp0(dot, from->owner) == 0 || (p != NULL && p->accepted))
				t->host = host_named(n, dot != NULL ? dot : from->owner, low);
			if (t->host != NULL)
				t->address = seen_address(n, from->owner, t->host);
		}
	}
	if (t->host == NULL && t->gateway == NULL)
		*why = g_strdup_printf("nothing is called %s", text);
	return t->host != NULL || t->gateway != NULL;
}

/*
 * may_pass:
 *
 * Whether a message for @port may go from one host to another, and the way
 * it takes.  @port 0 is a ping: peers may always ping.  Over an open port
 * of the gateway @entry it is the public net that is crossed, from
 * @sender, the address of the gateway it left by; that is what rules see.
 */
static gboolean
may_pass(
	CraftServer    *self,
	CraftInternet  *n,
	const Host     *from,
	const Host     *to,
	const Router   *entry,
	guint32         sender,
	guint           outer,
	guint           port,
	gboolean        leased,
	GArray        **way,
	gchar         **why
){
	guint i;
	guint split = 0;              /* how many steps of the way are before the public net */

	if (from->place == PLACE_NONE)
	{
		*why = g_strdup(from->wireless ? "no wireless point in reach" : "it is not on a network: no cable touches it");
		return FALSE;
	}
	if (to->place == PLACE_NONE)
	{
		*why = g_strdup_printf("%s is not on a network", to->name);
		return FALSE;
	}
	/* 1. whose they are.  Fix: CWE-284 - on the same cable too: anyone can lay
	 * one up to somebody's wall */
	/* (0.90: a lease is the owner's word already; the way and every firewall
	 * on it are still asked) */
	if (entry == NULL && !leased && g_strcmp0(from->owner, to->owner) != 0)
	{
		guint side = 0;
		const Peer *p = peering(n, to->owner, from->owner, &side);

		if (p == NULL || !p->accepted)
		{
			*why = g_strdup_printf("%s is no peer of yours", owner_row(n, to->owner)->shown);
			return FALSE;
		}
		if (port != 0 && (!p->open[side] || port < p->low[side] || port > p->high[side]))
		{
			*why = g_strdup_printf("%s lets you use %s, not port %u", owner_row(n, to->owner)->shown,
			                       p->open[side] ? "other ports" : "none of their ports", port);
			return FALSE;
		}
	}
	/* 2. a way there */
	if (entry != NULL)
	{
		/* Fix: CWE-693 - out to the public net and in again, whatever shorter
		 * way there may be: past the gateway whose port it is */
		GArray *leg = entry->powered ? find_way(self, n, from->place, PLACE_PUBLIC, from->owner, from->owner) : NULL;
		gint best = -1;

		*way = NULL;
		g_array_set_size(n->joined, 0);
		if (leg != NULL)
		{
			g_array_append_vals(n->joined, leg->data, leg->len);
			split = leg->len;
			/* from the gateway that was addressed, not from any of its owner's */
			for (i = 0; i <= entry->n_places; i++)
			{
				Hop in = { entry->key, (i == 0) ? to->place : entry->places[i - 1] };

				if (in.after == PLACE_PUBLIC || !router_joins(entry, in.after))
					continue;
				leg = (in.after == to->place) ? NULL : find_way(self, n, in.after, to->place, to->owner, to->owner);
				if ((in.after != to->place && leg == NULL) || (best >= 0 && (gint)(leg != NULL ? leg->len : 0) >= best))
					continue;
				best = (leg != NULL) ? (gint)leg->len : 0;
				g_array_set_size(n->joined, split);
				g_array_append_val(n->joined, in);
				if (leg != NULL)
					g_array_append_vals(n->joined, leg->data, leg->len);
			}
		}
		if (best >= 0)
			*way = n->joined;
	}
	else
		*way = (from->place == to->place) ? NULL : find_way(self, n, from->place, to->place, from->owner, to->owner);
	if (*way == NULL && (entry != NULL || from->place != to->place))
	{
		*why = g_strdup_printf("no route to %s: no working line joins your networks", to->name);
		return FALSE;
	}
	/* 3. the rules of every router on it; the first that fits decides */
	for (i = 0; *way != NULL && i < (*way)->len; i++)
	{
		const Router *r = g_hash_table_lookup(n->routers, &g_array_index(*way, Hop, i).router);
		gboolean outside = entry != NULL && i < split;
		guint32 comes;
		guint32 goes;
		gint x;
		gint y;
		gint z;

		if (r == NULL || r->n_rules == 0)
			continue;
		/* across the public net each side knows the other by its public address */
		comes = (entry != NULL && !outside) ? sender : seen_address(n, r->owner, from);
		goes = outside ? entry->address : seen_address(n, r->owner, to);
		if (craft_ip_rules_allow(r->rules, r->n_rules, TRUE, comes, goes, outside ? outer : port))
			continue;
		craft_block_key_to_pos(r->key, &x, &y, &z);
		*why = g_strdup_printf("the firewall at %d %d %d refuses it", x, y, z);
		return FALSE;
	}
	return TRUE;
}

/* the time a message of @bytes needs over @way, and makes its lines busy for as long when @send */
static gdouble
time_over(
	CraftInternet *n,
	const Host    *from,
	const Host    *to,
	GArray        *way,
	gdouble        bytes,
	gboolean       send,
	gdouble       *slowest
){
	gdouble now = now_ms();
	gdouble t = now;
	gdouble slow = G_MAXDOUBLE;
	guint i;
	guint n_places = (way != NULL) ? way->len + 1 : 1;

	for (i = 0; i < n_places; i++)
	{
		Place p = (i == 0) ? from->place : g_array_index(way, Hop, i - 1).after;
		gdouble mbit = place_mbit(n, p);
		gdouble *busy = g_hash_table_lookup(n->busy, GUINT_TO_POINTER(p));
		gdouble takes = bytes * 8.0 / (mbit * 1000.0);

		/* a router that lets by only so much is a slow line of its own */
		if (i > 0)
		{
			Router *r = g_hash_table_lookup(n->routers, &g_array_index(way, Hop, i - 1).router);

			if (r != NULL && r->limit > 0)
			{
				gdouble mine = bytes * 8.0 / (r->limit * 1000.0);

				t = MAX(t, r->busy) + mine;
				if (send)
					r->busy = t;
				slow = MIN(slow, (gdouble)r->limit);
			}
		}
		if (busy != NULL && *busy > t)
			t = *busy;
		if (send)
		{
			if (busy == NULL)
			{
				busy = g_new0(gdouble, 1);
				g_hash_table_insert(n->busy, GUINT_TO_POINTER(p), busy);
			}
			*busy = t + takes;
			if (i > 0)
			{
				Router *r = g_hash_table_lookup(n->routers, &g_array_index(way, Hop, i - 1).router);

				if (r != NULL)
					r->bytes += (guint64)bytes;
			}
		}
		t += takes + place_ms(n, p) + (i > 0 ? MS_ROUTER : 0.0);
		slow = MIN(slow, mbit);
	}
	if (from->wireless || to->wireless)
	{
		t += MS_WIRELESS;
		slow = MIN(slow, MBIT_WIRELESS);
	}
	if (slowest != NULL)
		*slowest = slow;
	return t - now;
}

/* ── reports ─────────────────────────────────────────────────────────── */

/* a name nobody of @owner's has yet, from @wish; under the lock */
static gchar *
free_name(
	CraftInternet *n,
	const gchar   *owner,
	const gchar   *wish,
	guint64        id
){
	g_autoptr(GString) base = g_string_new(NULL);
	const gchar *c;
	guint i;

	for (c = (wish != NULL) ? wish : "host"; *c != '\0' && base->len < 18; c++)
		if (g_ascii_isalnum(*c))
			g_string_append_c(base, g_ascii_tolower(*c));
		else if (base->len > 0 && base->str[base->len - 1] != '-')
			g_string_append_c(base, '-');
	while (base->len > 0 && base->str[base->len - 1] == '-')
		g_string_truncate(base, base->len - 1);
	if (!craft_ip_name_is_valid(base->str))
		g_string_assign(base, "host");
	for (i = 1; i < 100000; i++)
	{
		g_autofree gchar *name = (i == 1) ? g_strdup(base->str) : g_strdup_printf("%s%u", base->str, i);
		Host *h = host_named(n, owner, name);

		if (h == NULL || h->id == id)
			return g_steal_pointer(&name);
	}
	return g_strdup("host");
}

/* how many machines an owner has on record; under the lock */
static guint
hosts_of(
	CraftInternet *n,
	const gchar   *owner
){
	GHashTableIter iter;
	gpointer v;
	guint count = 0;

	/* a small world needs no counting */
	if (g_hash_table_size(n->hosts) < OWNER_HOSTS)
		return 0;
	g_hash_table_iter_init(&iter, n->hosts);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		count += g_strcmp0(((Host *)v)->owner, owner) == 0;
	return count;
}

static guint
routers_of(
	CraftInternet *n,
	const gchar   *owner
){
	GHashTableIter iter;
	gpointer v;
	guint count = 0;

	if (g_hash_table_size(n->routers) < OWNER_ROUTERS)
		return 0;
	g_hash_table_iter_init(&iter, n->routers);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		count += g_strcmp0(((Router *)v)->owner, owner) == 0;
	return count;
}

/* whether there is room for one more machine of @owner.  What was silent for
 * long is forgotten for it, and only then: a player who was away finds their
 * names and addresses as they left them */
static gboolean
make_room(
	CraftInternet *n,
	const gchar   *owner
){
	gboolean own = hosts_of(n, owner) >= OWNER_HOSTS;
	const Host *oldest = NULL;
	GHashTableIter iter;
	gpointer v;

	if (!own && g_hash_table_size(n->hosts) < MAX_HOSTS)
		return TRUE;
	g_hash_table_iter_init(&iter, n->hosts);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const Host *h = v;

		if (h->day + FORGET_DAYS < n->day && (!own || g_strcmp0(h->owner, owner) == 0) && (oldest == NULL || h->day < oldest->day))
			oldest = h;
	}
	if (oldest == NULL)
		return FALSE;
	drop_host(n, oldest->id);
	return TRUE;
}

/**
 * craft_internet_host_gone: (skip)
 * @self: the server
 * @id: a machine that is no more, and had no block of its own
 *
 * Any thread.
 */
void
craft_internet_host_gone(
	CraftServer *self,
	guint64      id
){
	if (self->internet == NULL)
		return;
	g_mutex_lock(&self->internet->lock);
	drop_host(self->internet, id);
	g_mutex_unlock(&self->internet->lock);
}

/**
 * craft_internet_host: (skip)
 * @self: the server
 * @report: what a computer, rack or controller says of itself
 *
 * Once a second from its region's thread.
 */
void
craft_internet_host(
	CraftServer              *self,
	const CraftNetHostReport *report
){
	CraftInternet *n = self->internet;
	g_autofree gchar *owner = g_utf8_strdown(report->owner != NULL ? report->owner : "", -1);
	Host *h;

	if (n == NULL)
		return;
	g_mutex_lock(&n->lock);
	h = g_hash_table_lookup(n->hosts, &report->id);
	if (h == NULL)
	{
		if (!make_room(n, owner))
		{
			g_mutex_unlock(&n->lock);
			return;
		}
		h = g_new0(Host, 1);
		/* Fix: CWE-441 - a computer nobody here remembers may hold anybody's
		 * programs: only one that was never on before is its owner's own */
		h->trusted = report->made || report->computer == 0;
		h->id = report->id;
		h->owner = g_strdup(owner);
		h->ports = g_array_new(FALSE, FALSE, sizeof(guint16));
		h->shared = g_ptr_array_new_with_free_func(g_free);
		h->name = free_name(n, owner, report->name, h->id);
		g_hash_table_insert(n->hosts, g_memdup2(&h->id, sizeof(h->id)), h);
		name_index(n, h, TRUE);
		if (report->owner != NULL)
			owner_row(n, report->owner);
		n->moved = TRUE;
	}
	if (g_strcmp0(h->owner, owner) != 0)
	{
		/* (nor the name its programs may have given it, to be trusted by) */
		g_autofree gchar *name = free_name(n, owner, report->name, h->id);

		/* Fix: CWE-441 / CWE-672 - a machine given away takes no open door, no
		 * share and no trust with it: its programs are still the giver's */
		name_index(n, h, FALSE);
		close_doors(n, h->id);
		take_address(n, h);
		g_free(h->owner);
		h->owner = g_strdup(owner);
		g_free(h->name);
		h->name = g_steal_pointer(&name);
		name_index(n, h, TRUE);
		h->fixed = 0;
		h->vlan = 0;
		h->trusted = FALSE;
		h->visited = h->stranger = FALSE;
		g_ptr_array_set_size(h->shared, 0);
		g_array_set_size(h->ports, 0);
		n->moved = TRUE;
	}
	/* what is carried moves all the time: where it is on the net matters when
	 * it has gone a few blocks */
	if (h->wireless != report->wireless || abs(h->at[0] - report->at[0]) > (report->wireless ? 4 : 0) ||
	    abs(h->at[1] - report->at[1]) > (report->wireless ? 4 : 0) || abs(h->at[2] - report->at[2]) > (report->wireless ? 4 : 0) ||
	    h->router != report->router)
	{
		memcpy(h->at, report->at, sizeof(h->at));
		h->wireless = report->wireless;
		n->moved = TRUE;
	}
	h->kind = report->kind;
	h->computer = report->computer;
	h->fast = report->fast;
	h->firewall = report->firewall;
	h->router = report->router;
	h->heard = g_get_monotonic_time();
	h->day = n->day;
	/* a rack with a router in it is a gateway standing where it stands */
	{
		gint64 key = craft_block_key(h->at[0], h->at[1], h->at[2]);
		Router *r = h->wireless ? NULL : g_hash_table_lookup(n->routers, &key);

		if (h->router)
		{
			g_mutex_unlock(&n->lock);
			craft_internet_router(self, key, report->owner, CRAFT_NET_GATEWAY, report->powered, FALSE);
			return;
		}
		if (r != NULL && h->kind == CRAFT_NET_HOST_RACK && !report->guest)
		{
			g_hash_table_remove(n->routers, &key);
			n->moved = TRUE;
		}
	}
	g_mutex_unlock(&n->lock);
}

/**
 * craft_internet_router: (skip)
 * @self: the server
 * @key: its block
 * @owner: (nullable): whose it is
 * @gateway: whether it joins fibre and the public net too
 * @powered: whether it runs
 *
 * Once a second from its region's thread.
 */
void
craft_internet_router(
	CraftServer *self,
	gint64             key,
	const gchar       *owner,
	CraftNetRouterKind kind,
	gboolean           powered,
	gboolean           covered
){
	CraftInternet *n = self->internet;
	g_autofree gchar *who = g_utf8_strdown(owner != NULL ? owner : "", -1);
	Router *r;

	if (n == NULL)
		return;
	g_mutex_lock(&n->lock);
	r = g_hash_table_lookup(n->routers, &key);
	if (r == NULL && g_hash_table_size(n->routers) < MAX_ROUTERS && routers_of(n, who) < OWNER_ROUTERS)
	{
		r = g_new0(Router, 1);
		r->key = key;
		r->owner = g_strdup("");
		r->forwards = g_array_new(FALSE, FALSE, sizeof(Forward));
		g_hash_table_insert(n->routers, g_memdup2(&key, sizeof(key)), r);
		n->moved = TRUE;
	}
	if (r != NULL)
	{
		if (g_strcmp0(r->owner, who) != 0)
		{
			if (*r->owner != '\0')
				g_array_set_size(r->forwards, 0);
			g_free(r->owner);
			r->owner = g_strdup(who);
			if (owner != NULL)
				owner_row(n, owner);
			n->moved = TRUE;
		}
		if (r->kind != kind || r->powered != powered)
		{
			r->kind = kind;
			r->gateway = kind == CRAFT_NET_GATEWAY;
			r->powered = powered;
			n->moved = TRUE;
		}
		r->covered = covered;
		r->heard = g_get_monotonic_time();
	}
	g_mutex_unlock(&n->lock);
}

/**
 * craft_internet_stopped: (skip)
 * @self: the server
 * @id: a host's id
 *
 * Its program ended or it was switched off: it listens on nothing.
 */
void
craft_internet_stopped(
	CraftServer *self,
	guint64      id
){
	CraftInternet *n = self->internet;
	Host *h;

	if (n == NULL)
		return;
	g_mutex_lock(&n->lock);
	h = g_hash_table_lookup(n->hosts, &id);
	if (h != NULL)
		g_array_set_size(h->ports, 0);
	g_mutex_unlock(&n->lock);
}

/* ── what programs ask ───────────────────────────────────────────────── */

/* the n-th argument as text, or %NULL */
static gchar *
arg(
	GVariant *args,
	gsize     n
){
	g_autoptr(GVariant) v = NULL;

	if (args == NULL)
		return NULL;
	if (g_variant_is_of_type(args, G_VARIANT_TYPE("av")) || g_variant_is_of_type(args, G_VARIANT_TYPE_TUPLE))
	{
		if (n >= g_variant_n_children(args))
			return NULL;
		v = g_variant_get_child_value(args, n);
	}
	else if (n == 0)
		v = g_variant_ref(args);
	else
		return NULL;
	while (g_variant_is_of_type(v, G_VARIANT_TYPE_VARIANT))
	{
		GVariant *in = g_variant_get_variant(v);

		g_variant_unref(v);
		v = in;
	}
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING))
		return g_variant_dup_string(v, NULL);
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE))
		return g_strdup_printf("%.0f", g_variant_get_double(v));
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN))
		return g_strdup(g_variant_get_boolean(v) ? "true" : "false");
	return g_variant_print(v, FALSE);
}

static gboolean
port_of(
	const gchar *text,
	guint       *port
){
	guint64 v;

	return text != NULL && g_ascii_string_to_unsigned(text, 10, 1, 65535, &v, NULL) && (*port = (guint)v) > 0;
}

static gboolean
listens(
	const Host *h,
	guint       port
){
	guint i;

	for (i = 0; i < h->ports->len; i++)
		if (g_array_index(h->ports, guint16, i) == port)
			return TRUE;
	return FALSE;
}

/* whether @who (an owner) may use @h from afar: theirs, or shared with them */
static gboolean
may_use(
	const Host  *h,
	const gchar *who
){
	guint i;

	if (g_strcmp0(h->owner, who) == 0 && *who != '\0')
		return TRUE;
	for (i = 0; i < h->shared->len; i++)
		if (g_strcmp0(g_ptr_array_index(h->shared, i), who) == 0)
			return TRUE;
	return FALSE;
}

/* a port of @g for the answers to @h's @port, from @asked only */
static guint
lend(
	CraftInternet *n,
	const Router  *g,
	const Host    *h,
	guint          port,
	guint32        asked
){
	gint64 now = g_get_monotonic_time();
	Loan l;
	guint i;
	const Owner *by = owner_row(n, h->owner);
	guint count = 0;
	guint oldest = 0;
	guint theirs = 0;
	guint oldest_theirs = 0;

	for (i = 0; i < n->loans->len; i++)
	{
		Loan *o = &g_array_index(n->loans, Loan, i);

		if (o->until < now)
			g_array_remove_index(n->loans, i--);
		else if (o->gateway == g->key && o->host == h->id && o->to_port == port && o->asked == asked)
		{
			o->until = now + LOAN_US;
			return o->port;
		}
	}
	/* Fix: CWE-770 - so many each, and in all; the oldest makes room */
	for (i = 0; i < n->loans->len; i++)
	{
		if (g_array_index(n->loans, Loan, i).host == h->id && count++ == 0)
			oldest = i;
		if (g_array_index(n->loans, Loan, i).by == by && theirs++ == 0)
			oldest_theirs = i;
	}
	if (count >= HOST_LOANS)
		g_array_remove_index(n->loans, oldest);
	else if (theirs >= OWNER_LOANS)
		g_array_remove_index(n->loans, oldest_theirs);
	else if (n->loans->len >= MAX_LOANS)
		g_array_remove_index(n->loans, 0);
	n->next_loan = (n->next_loan + 1) % 16000;
	l.gateway = g->key;
	l.port = 49152 + n->next_loan;
	l.host = h->id;
	l.to_port = port;
	l.asked = asked;
	l.by = by;
	l.until = now + LOAN_US;
	g_array_append_val(n->loans, l);
	return l.port;
}

/* where the message for @t's @port ends up, through an open port at a
 * gateway; @sender is the public address it comes from */
static Host *
through_gateway(
	CraftInternet  *n,
	const Target   *t,
	guint32         sender,
	guint          *port,
	gchar         **why
){
	guint i;

	for (i = 0; i < t->gateway->forwards->len; i++)
	{
		const Forward *f = &g_array_index(t->gateway->forwards, Forward, i);
		Host *h = (f->port == *port) ? g_hash_table_lookup(n->hosts, &f->host) : NULL;

		/* Fix: CWE-863 - only to what is still its owner's */
		if (h != NULL && g_strcmp0(h->owner, t->gateway->owner) == 0)
		{
			*port = f->to_port;
			return h;
		}
	}
	for (i = 0; i < n->loans->len; i++)
	{
		const Loan *l = &g_array_index(n->loans, Loan, i);
		Host *h = (l->gateway == t->gateway->key && l->port == *port && l->asked == sender && l->until >= g_get_monotonic_time())
		          ? g_hash_table_lookup(n->hosts, &l->host) : NULL;

		if (h != NULL)
		{
			*port = l->to_port;
			return h;
		}
	}
	*why = g_strdup_printf("port %u is closed there", *port);
	return NULL;
}

/* the answer of one of the public net's own services; under the lock */
static gchar *
service_answer(
	CraftServer *self,
	const gchar *service,
	const Host  *from
){
	if (g_strcmp0(service, "weather") == 0)
	{
		CraftWeather w;

		craft_server_weather_at(self, from->at[0], from->at[2], &w);
		return g_strdup_printf("%s, %.0f degrees", craft_weather_kind_to_string(w.kind), -15.0 + 50.0 * w.temperature);
	}
	if (g_strcmp0(service, "time") == 0)
	{
		guint64 t;

		g_mutex_lock(&self->level_lock);
		t = self->level->time;
		g_mutex_unlock(&self->level_lock);
		return g_strdup_printf("day %" G_GUINT64_FORMAT ", %02u:%02u", t / 24000 + 1, (guint)((t / 1000 + 6) % 24), (guint)(t % 1000 * 60 / 1000));
	}
	return craft_economy_market_text(self);
}

/* queues a letter; under the lock */
static void
post(
	CraftInternet *n,
	Host          *sender,
	guint64        to,
	guint32        from,
	guint          from_port,
	guint          port,
	const gchar   *text,
	gdouble        ms
){
	Letter *l = g_new0(Letter, 1);

	l->due = now_ms() + ms;
	l->sender = sender->id;
	l->by = owner_row(n, sender->owner);
	l->by->letters++;
	sender->waiting++;
	l->to = to;
	l->from = from;
	l->from_port = from_port;
	l->port = port;
	l->text = g_strdup(text);
	g_sequence_insert_sorted(n->letters, l, by_due, NULL);
}

/* net.send(to, port, text [, from_port]) */
static GVariant *
do_send(
	CraftServer   *self,
	CraftInternet *n,
	Host          *h,
	GVariant      *args,
	gchar        **why
){
	g_autofree gchar *to = arg(args, 0);
	g_autofree gchar *port_text = arg(args, 1);
	g_autofree gchar *text = arg(args, 2);
	g_autofree gchar *back = arg(args, 3);
	Target t;
	Host *target;
	GArray *way = NULL;
	guint port;
	guint from_port = 0;
	guint outer = 0;               /* the port asked for, before the gateway */
	gdouble ms;
	guint32 sees;
	const Router *entry = NULL;
	const Router *mine = NULL;     /* the gateway it leaves by */

	if (text == NULL || !port_of(port_text, &port) || (back != NULL && !port_of(back, &from_port)))
	{
		*why = g_strdup("send(to, port, text [, from_port])");
		return NULL;
	}
	if (strlen(text) > CRAFT_NET_MESSAGE_MAX || !g_utf8_validate(text, -1, NULL))
	{
		*why = g_strdup("a message is text of at most 32 KiB");
		return NULL;
	}
	/* Fix: CWE-770 - a computer may send so many a second, and only so many wait in all */
	if (++h->sent > SENDS_A_SECOND || h->waiting >= HOST_LETTERS || owner_row(n, h->owner)->letters >= OWNER_LETTERS || g_sequence_get_length(n->letters) >= (gint)MAX_WAITING)
	{
		*why = g_strdup("too many messages: wait a moment");
		return NULL;
	}
	if (!resolve(n, h, to, &t, why))
		return NULL;
	if (t.service != NULL)
	{
		g_autofree gchar *service = g_steal_pointer(&t.service);
		g_autofree gchar *answer = NULL;

		if (h->place == PLACE_NONE || find_way(self, n, h->place, PLACE_PUBLIC, h->owner, h->owner) == NULL)
		{
			*why = g_strdup("no way to the public net: a gateway of yours has to join it");
			return NULL;
		}
		answer = service_answer(self, service, h);
		post(n, h, h->id, t.address, port, from_port != 0 ? from_port : port, answer, 2.0 * MS_PUBLIC);
		return g_variant_new_boolean(TRUE);
	}
	target = t.host;
	if (t.gateway != NULL)
	{
		GArray *out = (h->place != PLACE_NONE) ? find_way(self, n, h->place, PLACE_PUBLIC, h->owner, h->owner) : NULL;

		mine = (out != NULL && out->len > 0) ? g_hash_table_lookup(n->routers, &g_array_index(out, Hop, out->len - 1).router) : NULL;
		if (mine == NULL)
		{
			*why = g_strdup("no way to the public net: a gateway of yours has to join it");
			return NULL;
		}
		entry = t.gateway;
		outer = port;
		target = through_gateway(n, &t, mine->address, &port, why);
		if (target == NULL)
			return NULL;
	}
	if (!may_pass(self, n, h, target, entry, mine != NULL ? mine->address : 0, outer, port, FALSE, &way, why))
		return NULL;
	if (!listens(target, port) || target->computer == 0)
	{
		*why = g_strdup_printf("%s does not listen on port %u", target->name, port);
		return NULL;
	}
	/* (a message that is refused makes no line busier) */
	if (time_over(n, h, target, way, (gdouble)strlen(text) + 40.0, FALSE, NULL) > MAX_WAIT_MS)
	{
		*why = g_strdup("the line is jammed");
		return NULL;
	}
	ms = time_over(n, h, target, way, (gdouble)strlen(text) + 40.0, TRUE, NULL);
	/* a stranger's own address means nothing to who gets it: they see the gateway's */
	sees = seen_address(n, target->owner, h);
	if (entry != NULL)
	{
		sees = mine->address;
		if (from_port != 0)
			from_port = lend(n, mine, h, from_port, entry->address);
	}
	post(n, h, target->id, sees, from_port, port, text, ms);
	return g_variant_new_boolean(TRUE);
}

/* net.info(): where it is on the net */
static GVariant *
do_info(
	CraftInternet *n,
	Host          *h
){
	GVariantDict d;
	gchar a[CRAFT_IP_TEXT];
	GVariantBuilder ports;
	guint i;

	g_variant_dict_init(&d, NULL);
	g_variant_dict_insert(&d, "name", "s", h->name);
	g_variant_dict_insert(&d, "owner", "s", owner_row(n, h->owner)->shown);
	g_variant_dict_insert(&d, "address", "s", (h->place != PLACE_NONE && h->address != 0) ? craft_ip_format(h->address, a) : "");
	g_variant_dict_insert(&d, "range", "s", craft_ip_net_format(&owner_row(n, h->owner)->range, a));
	g_variant_dict_insert(&d, "online", "b", h->place != PLACE_NONE && h->address != 0);
	g_variant_dict_insert(&d, "wireless", "b", h->wireless);
	g_variant_dict_insert(&d, "fixed", "b", h->fixed != 0);
	g_variant_dict_insert(&d, "vlan", "d", (gdouble)h->vlan);
	g_variant_builder_init(&ports, G_VARIANT_TYPE("ad"));
	for (i = 0; i < h->ports->len; i++)
		g_variant_builder_add(&ports, "d", (gdouble)g_array_index(h->ports, guint16, i));
	g_variant_dict_insert_value(&d, "ports", g_variant_builder_end(&ports));
	return g_variant_dict_end(&d);
}

/* new searches one net.hosts() may start.  Fix: CWE-400 - every host may be on
 * a network of its own, and each search holds what all regions wait for */
#define HOSTS_SEARCHES (8)

/* whether it is known already how, or that nothing, gets from one to the other */
static gboolean
way_is_known(
	CraftInternet *n,
	const Host    *from,
	const Host    *to
){
	g_autofree gchar *key = NULL;

	if (from->place == to->place || from->place == PLACE_NONE || to->place == PLACE_NONE)
		return TRUE;
	key = g_strdup_printf("%u %u %s %s", from->place, to->place, from->owner, to->owner);
	return g_hash_table_contains(n->paths, key);
}

/* net.hosts(): what it can see: its owner's, and its peers'; `joined` is
 * whether a working line leads there (0.97: they stood in one list as if they
 * were one network, and none answered the other) */
static GVariant *
do_hosts(
	CraftServer   *self,
	CraftInternet *n,
	Host          *h
){
	GVariantBuilder b;
	GHashTableIter iter;
	gpointer v;
	guint count = 0;
	guint searched = 0;

	g_variant_builder_init(&b, G_VARIANT_TYPE("aa{sv}"));
	g_hash_table_iter_init(&iter, n->hosts);
	while (g_hash_table_iter_next(&iter, NULL, &v) && count < 64)
	{
		static const gchar *const kinds[] = { "computer", "pocket", "robot", "rack", "controller" };
		Host *o = v;
		const Peer *p = NULL;
		g_autofree gchar *no = NULL;
		GArray *way = NULL;
		gboolean joined = FALSE;
		gboolean asked = TRUE;
		gchar a[CRAFT_IP_TEXT];

		if (g_strcmp0(o->owner, h->owner) != 0 && ((p = peering(n, h->owner, o->owner, NULL)) == NULL || !p->accepted))
			continue;
		/* (the way is remembered, and not ours to free) */
		/* the rest says nothing about it: the next call finds these remembered */
		if (o != h && !way_is_known(n, h, o) && ++searched > HOSTS_SEARCHES)
			asked = FALSE;
		else
			joined = o == h || may_pass(self, n, h, o, NULL, 0, 0, 0, FALSE, &way, &no);
		g_variant_builder_open(&b, G_VARIANT_TYPE("a{sv}"));
		if (asked)
			g_variant_builder_add(&b, "{sv}", "joined", g_variant_new_boolean(joined));
		g_variant_builder_add(&b, "{sv}", "name", (p != NULL) ? g_variant_new_take_string(g_strdup_printf("%s.%s", o->name, o->owner)) : g_variant_new_string(o->name));
		g_variant_builder_add(&b, "{sv}", "kind", g_variant_new_string(kinds[MIN((guint)o->kind, 4u)]));
		g_variant_builder_add(&b, "{sv}", "address", g_variant_new_string((o->place != PLACE_NONE && o->address != 0) ? craft_ip_format(seen_address(n, h->owner, o), a) : ""));
		g_variant_builder_add(&b, "{sv}", "awake", g_variant_new_boolean(g_get_monotonic_time() - o->heard < SILENT_US));
		g_variant_builder_close(&b);
		count++;
	}
	return g_variant_builder_end(&b);
}

/* net.trace(to): every router on the way, and how long each takes */
static GVariant *
do_trace(
	CraftServer   *self,
	CraftInternet *n,
	Host          *h,
	GVariant      *args,
	gboolean       ping,
	gchar        **why
){
	g_autofree gchar *to = arg(args, 0);
	Target t;
	GArray *way = NULL;
	GVariantBuilder b;
	Host *target;
	gdouble ms;
	guint i;
	gchar a[CRAFT_IP_TEXT];

	if (!resolve(n, h, to, &t, why))
		return NULL;
	if (t.service != NULL || t.gateway != NULL)
	{
		GArray *out = (h->place != PLACE_NONE) ? find_way(self, n, h->place, PLACE_PUBLIC, h->owner, h->owner) : NULL;

		g_free(t.service);
		if (out == NULL)
		{
			*why = g_strdup("no way to the public net: a gateway of yours has to join it");
			return NULL;
		}
		if (ping)
			return g_variant_new_double(2.0 * (MS_PUBLIC + MS_SEGMENT + MS_ROUTER * (out->len + 1)));
		way = out;
		target = NULL;
	}
	else
	{
		target = t.host;
		if (!may_pass(self, n, h, target, NULL, 0, 0, 0, FALSE, &way, why))
			return NULL;
		if (ping)
		{
			if (g_get_monotonic_time() - target->heard > SILENT_US)
			{
				*why = g_strdup_printf("%s does not answer: it is off, or nobody is near it", target->name);
				return NULL;
			}
			return g_variant_new_double(2.0 * time_over(n, h, target, way, 64.0, FALSE, NULL));
		}
	}
	g_variant_builder_init(&b, G_VARIANT_TYPE("a(sds)"));
	ms = MS_SEGMENT + (h->wireless ? MS_WIRELESS : 0.0);
	for (i = 0; way != NULL && i < way->len; i++)
	{
		const Hop *hop = &g_array_index(way, Hop, i);
		const Router *r = g_hash_table_lookup(n->routers, &hop->router);
		g_autofree gchar *line = NULL;
		gint x;
		gint y;
		gint z;

		if (r == NULL)
			continue;
		ms += MS_ROUTER + place_ms(n, hop->after);
		craft_block_key_to_pos(r->key, &x, &y, &z);
		line = g_strdup_printf("%s%s%s at %d %d %d", owner_row(n, r->owner)->shown, *r->owner != '\0' ? "'s " : "", kind_names[r->kind], x, y, z);
		g_variant_builder_add(&b, "(sds)", line, ms,
		                      IS_LINK(hop->after) ? craft_link_table_get(n->links, LINK_OF(hop->after))->name : hop->after == PLACE_PUBLIC ? "public net" : (hop->after & PLACE_FIBRE) != 0 ? "fibre" : "cable");
	}
	if (target != NULL)
		g_variant_builder_add(&b, "(sds)", target->name, ms, craft_ip_format(t.address, a));
	else
		g_variant_builder_add(&b, "(sds)", to, ms + MS_SEGMENT, craft_ip_format(t.address, a));
	return g_variant_builder_end(&b);
}

/* net.remote(what, host [, a [, b]]): screen, key, char, get, put, list on another computer: answered by an event */
static GVariant *
do_remote(
	CraftServer   *self,
	CraftInternet *n,
	Host          *h,
	GVariant      *args,
	gchar        **why
){
	static const gchar *const known[] = { "screen", "key", "char", "paste", "get", "put", "list" };
	g_autofree gchar *what = arg(args, 0);
	g_autofree gchar *to = arg(args, 1);
	Target t;
	GArray *way = NULL;
	Errand *e;
	Owner *by = owner_row(n, h->owner);
	guint i;
	gdouble bytes = 200.0;

	for (i = 0; i < G_N_ELEMENTS(known) && g_strcmp0(known[i], what) != 0; i++)
		;
	if (i == G_N_ELEMENTS(known) || to == NULL)
	{
		*why = g_strdup("remote(\"screen\"|\"key\"|\"char\"|\"paste\"|\"get\"|\"put\"|\"list\", host, ...)");
		return NULL;
	}
	if (++h->sent > SENDS_A_SECOND || h->errands >= HOST_ERRANDS || by->errands >= OWNER_ERRANDS || g_sequence_get_length(n->errands) >= 1024)
	{
		*why = g_strdup("too many at once: wait a moment");
		return NULL;
	}
	if (!resolve(n, h, to, &t, why))
		return NULL;
	g_clear_pointer(&t.service, g_free);
	if (t.host == NULL || t.host->computer == 0)
	{
		*why = g_strdup("that is no computer");
		return NULL;
	}
	/* Fix: CWE-284 / CWE-862 - whose the asking computer is decides, not its
	 * address; port 22, so that a firewall or a peer can close it */
	if (!may_use(t.host, h->owner))
	{
		*why = g_strdup_printf("%s has not been shared with you", t.host->name);
		return NULL;
	}
	if (!may_pass(self, n, h, t.host, NULL, 0, 22, 22, FALSE, &way, why))
		return NULL;
	e = g_new0(Errand, 1);
	e->what = g_steal_pointer(&what);
	e->a = arg(args, 2);
	e->b = arg(args, 3);
	if ((e->a != NULL && strlen(e->a) > 4096) || (e->b != NULL && strlen(e->b) > FILE_MAX))
	{
		errand_free(e);
		*why = g_strdup("that is too long");
		return NULL;
	}
	bytes += (e->b != NULL) ? (gdouble)strlen(e->b) : 0.0;
	if (time_over(n, h, t.host, way, bytes, FALSE, NULL) > MAX_WAIT_MS)
	{
		errand_free(e);
		*why = g_strdup("the line is jammed");
		return NULL;
	}
	e->bytes = (e->b != NULL) ? strlen(e->b) : 0;
	if (by->bytes + e->bytes > OWNER_BYTES)
	{
		errand_free(e);
		*why = g_strdup("too many files at once: wait a moment");
		return NULL;
	}
	h->errands++;
	by->errands++;
	by->bytes += e->bytes;
	e->by = by;
	e->from = h->id;
	e->to = t.host->id;
	e->number = n->next_errand++;
	e->due = now_ms() + 2.0 * time_over(n, h, t.host, way, bytes, TRUE, NULL);
	g_sequence_insert_sorted(n->errands, e, by_due, NULL);
	return g_variant_new_double((gdouble)e->number);
}

/* adds or takes a rule; @what add or del; FALSE with a reason */
static gboolean
edit_rule(
	Router       *r,
	const gchar  *what,
	const gchar  *text,
	const gchar **why
){
	CraftIpRule rule;
	guint64 at;

	if (g_strcmp0(what, "add") == 0)
	{
		if (r->n_rules >= CRAFT_IP_MAX_RULES)
		{
			*why = "a firewall has at most 64 rules";
			return FALSE;
		}
		if (!craft_ip_rule_parse(text, &rule, why))
			return FALSE;
		r->rules[r->n_rules++] = rule;
		return TRUE;
	}
	if (g_strcmp0(what, "del") != 0 || text == NULL || !g_ascii_string_to_unsigned(text, 10, 1, MAX(r->n_rules, 1u), &at, NULL) || at > r->n_rules)
	{
		*why = "there is no such rule";
		return FALSE;
	}
	memmove(&r->rules[at - 1], &r->rules[at], (r->n_rules - at) * sizeof(CraftIpRule));
	r->n_rules--;
	return TRUE;
}

static gint
router_order(
	gconstpointer a,
	gconstpointer b
){
	const Router *x = *(Router *const *)a;
	const Router *y = *(Router *const *)b;

	return (x->key > y->key) - (x->key < y->key);
}

/* net.routers(): @h's owner's, in a fixed order; with @args (number, add|del, text) it changes one's rules */
static GVariant *
do_routers(
	CraftInternet *n,
	Host          *h,
	GVariant      *args,
	gchar        **why
){
	g_autoptr(GPtrArray) mine = g_ptr_array_new();
	g_autofree gchar *number = arg(args, 0);
	g_autofree gchar *what = arg(args, 1);
	g_autofree gchar *text = arg(args, 2);
	GVariantBuilder b;
	GHashTableIter iter;
	gpointer v;
	guint i;
	guint k;

	g_hash_table_iter_init(&iter, n->routers);
	while (*h->owner != '\0' && g_hash_table_iter_next(&iter, NULL, &v))
		if (g_strcmp0(((Router *)v)->owner, h->owner) == 0)
			g_ptr_array_add(mine, v);
	g_ptr_array_sort(mine, router_order);
	if (what != NULL)
	{
		const gchar *reason = "you have no router of that number";
		guint64 at;

		if (number == NULL || !g_ascii_string_to_unsigned(number, 10, 1, MAX(mine->len, 1u), &at, NULL) || at > mine->len ||
		    !edit_rule(g_ptr_array_index(mine, at - 1), what, text, &reason))
		{
			*why = g_strdup(reason);
			return NULL;
		}
		n->changed = TRUE;
	}
	g_variant_builder_init(&b, G_VARIANT_TYPE("aa{sv}"));
	for (i = 0; i < mine->len && i < 64; i++)
	{
		const Router *r = g_ptr_array_index(mine, i);
		GVariantBuilder rules;
		gint x;
		gint y;
		gint z;

		craft_block_key_to_pos(r->key, &x, &y, &z);
		g_variant_builder_init(&rules, G_VARIANT_TYPE("as"));
		for (k = 0; k < r->n_rules; k++)
		{
			g_autofree gchar *line = craft_ip_rule_format(&r->rules[k]);

			g_variant_builder_add(&rules, "s", line);
		}
		g_variant_builder_open(&b, G_VARIANT_TYPE("a{sv}"));
		g_variant_builder_add(&b, "{sv}", "kind", g_variant_new_string(kind_names[r->kind]));
		g_variant_builder_add(&b, "{sv}", "x", g_variant_new_double(x));
		g_variant_builder_add(&b, "{sv}", "y", g_variant_new_double(y));
		g_variant_builder_add(&b, "{sv}", "z", g_variant_new_double(z));
		g_variant_builder_add(&b, "{sv}", "running", g_variant_new_boolean(r->powered));
		g_variant_builder_add(&b, "{sv}", "public", g_variant_new_take_string(r->address != 0 ? g_strdup_printf("%s.net", r->public_name) : g_strdup("")));
		g_variant_builder_add(&b, "{sv}", "rules", g_variant_builder_end(&rules));
		g_variant_builder_close(&b);
	}
	return g_variant_builder_end(&b);
}

/**
 * craft_internet_call: (skip)
 * @self: the server
 * @id: the host that asks
 * @op: what: info, hosts, lookup, listen, unlisten, send, ping, trace,
 *   name, address, vlan, share, unshare, remote, routers
 * @args: (nullable): its arguments
 * @error: return location for a #GError
 *
 * What a program's net table does, on its region's thread.  Everything
 * that takes time answers at once whether it could be sent; what comes
 * back comes as an event.
 *
 * Returns: (transfer floating) (nullable): the answer
 */
GVariant *
craft_internet_call(
	CraftServer  *self,
	guint64       id,
	const gchar  *op,
	GVariant     *args,
	GError      **error
){
	CraftInternet *n = self->internet;
	g_autofree gchar *a = arg(args, 0);
	gchar *why = NULL;
	GVariant *out = NULL;
	Host *h;
	guint port;

	if (n == NULL)
		return NULL;
	g_mutex_lock(&n->lock);
	h = g_hash_table_lookup(n->hosts, &id);
	if (h != NULL)
	{
		gint64 second = g_get_monotonic_time() / G_USEC_PER_SEC;
		gboolean dear = g_strcmp0(op, "send") != 0 && g_strcmp0(op, "info") != 0 && g_strcmp0(op, "listen") != 0 && g_strcmp0(op, "unlisten") != 0 &&
		                g_strcmp0(op, "remote") != 0;

		if (second != h->second)
		{
			h->second = second;
			h->sent = h->asked = h->dear = 0;
		}
		/* Fix: CWE-400 - all of it runs under one lock every region needs */
		if (++h->asked > CALLS_A_SECOND || (dear && ++h->dear > DEAR_A_SECOND))
		{
			g_mutex_unlock(&n->lock);
			g_set_error_literal(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "too many at once: wait a moment");
			return NULL;
		}
	}
	if (h == NULL)
		why = g_strdup("it is just starting: try again in a second");
	/* Fix: CWE-441 - under its new owner's name it may take what comes, and no
	 * more: not look around, not write to their machines, not call home */
	else if (!h->trusted && g_strcmp0(op, "info") != 0 && g_strcmp0(op, "listen") != 0 && g_strcmp0(op, "unlisten") != 0)
		why = g_strdup_printf("%s may hold somebody else's programs: /net trust %s lets them act for you", h->name, h->name);
	else if (g_strcmp0(op, "info") == 0)
		out = do_info(n, h);
	else if (g_strcmp0(op, "hosts") == 0)
		out = do_hosts(self, n, h);
	else if (g_strcmp0(op, "routers") == 0)
		out = do_routers(n, h, args, &why);
	else if (g_strcmp0(op, "send") == 0)
		out = do_send(self, n, h, args, &why);
	else if (g_strcmp0(op, "ping") == 0 || g_strcmp0(op, "trace") == 0)
		out = do_trace(self, n, h, args, g_strcmp0(op, "ping") == 0, &why);
	else if (g_strcmp0(op, "remote") == 0)
		out = do_remote(self, n, h, args, &why);
	else if (g_strcmp0(op, "lookup") == 0)
	{
		Target t;
		gchar text[CRAFT_IP_TEXT];

		if (resolve(n, h, a, &t, &why))
			out = g_variant_new_string(craft_ip_format(t.address, text));
		g_clear_pointer(&t.service, g_free);
	}
	else if (g_strcmp0(op, "listen") == 0)
	{
		if (!port_of(a, &port))
			why = g_strdup("a port is a number from 1 to 65535");
		else if (!listens(h, port) && h->ports->len >= CRAFT_NET_PORTS_MAX)
			why = g_strdup("it listens on 32 ports already");
		else
		{
			guint16 p = (guint16)port;

			if (!listens(h, port))
				g_array_append_val(h->ports, p);
			out = g_variant_new_boolean(TRUE);
		}
	}
	else if (g_strcmp0(op, "unlisten") == 0)
	{
		guint i;

		for (i = 0; port_of(a, &port) && i < h->ports->len; i++)
			if (g_array_index(h->ports, guint16, i) == port)
				g_array_remove_index_fast(h->ports, i--);
		out = g_variant_new_boolean(TRUE);
	}
	else if (g_strcmp0(op, "name") == 0)
	{
		Host *other = (a != NULL) ? host_named(n, h->owner, a) : NULL;

		if (!craft_ip_name_is_valid(a))
			why = g_strdup("a name is up to 24 small letters, digits and hyphens");
		else if (other != NULL && other != h)
			why = g_strdup("another of your machines has that name");
		else
		{
			name_index(n, h, FALSE);
			g_free(h->name);
			h->name = g_strdup(a);
			name_index(n, h, TRUE);
			n->changed = TRUE;
			out = g_variant_new_boolean(TRUE);
		}
	}
	else if (g_strcmp0(op, "address") == 0)
	{
		guint32 want = 0;

		if (g_strcmp0(a, "auto") == 0)
		{
			n->moved = n->moved || h->fixed != 0;
			h->fixed = 0;
			out = g_variant_new_boolean(TRUE);
		}
		else if (!craft_ip_parse(a, &want) || !craft_ip_net_has(&owner_row(n, h->owner)->range, want) || (want & 255u) == 0 || (want & 255u) == 255u)
			why = g_strdup("that is no address of your range");
		else if (host_at(n, h->owner, want) != NULL && host_at(n, h->owner, want) != h)
			why = g_strdup("another of your machines has that address");
		else
		{
			n->moved = n->moved || h->fixed != want;
			h->fixed = want;
			n->changed = TRUE;
			out = g_variant_new_boolean(TRUE);
		}
	}
	else if (g_strcmp0(op, "vlan") == 0)
	{
		guint64 v;

		if (a == NULL || !g_ascii_string_to_unsigned(a, 10, 0, MAX_VLAN, &v, NULL))
			why = g_strdup("a VLAN is a number from 0 to 63");
		else
		{
			n->moved = n->moved || h->vlan != (guint)v;
			h->vlan = (guint)v;
			n->changed = TRUE;
			out = g_variant_new_boolean(TRUE);
		}
	}
	else if (g_strcmp0(op, "share") == 0 || g_strcmp0(op, "unshare") == 0)
	{
		g_autofree gchar *who = (a != NULL) ? g_utf8_strdown(a, -1) : NULL;
		guint i;

		if (who == NULL || !craft_claim_name_is_valid(who))
			why = g_strdup("that is no player's name");
		else
		{
			for (i = 0; i < h->shared->len; i++)
				if (g_strcmp0(g_ptr_array_index(h->shared, i), who) == 0)
					g_ptr_array_remove_index_fast(h->shared, i--);
			if (g_strcmp0(op, "share") == 0 && h->shared->len < 32)
				g_ptr_array_add(h->shared, g_steal_pointer(&who));
			n->changed = TRUE;
			out = g_variant_new_boolean(TRUE);
		}
	}
	else
		why = g_strdup("no such thing");
	g_mutex_unlock(&n->lock);
	if (why != NULL)
	{
		g_set_error_literal(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, why);
		g_free(why);
		g_clear_pointer(&out, g_variant_unref);
	}
	return out;
}

/**
 * craft_internet_reaches_for: (skip)
 * @self: the server
 * @from: a host's id
 * @to: another's
 * @leased: the other's owner has let it to the first's
 * @ms: (out) (optional): how long a message takes there
 * @mbit: (out) (optional): the slowest line on the way
 * @why: (out) (transfer full) (optional): why it does not
 *
 * Any thread.
 *
 * Returns: whether they can talk
 */
gboolean
craft_internet_reaches_for(
	CraftServer  *self,
	guint64       from,
	guint64       to,
	gboolean      leased,
	gdouble      *ms,
	gdouble      *mbit,
	gchar       **why
){
	CraftInternet *n = self->internet;
	g_autofree gchar *reason = NULL;
	gboolean ok = FALSE;
	Host *a;
	Host *b;
	GArray *way = NULL;

	if (n == NULL)
		return FALSE;
	g_mutex_lock(&n->lock);
	a = g_hash_table_lookup(n->hosts, &from);
	b = g_hash_table_lookup(n->hosts, &to);
	if (a == NULL || b == NULL)
		reason = g_strdup("it is not on a network");
	else if (may_pass(self, n, a, b, NULL, 0, 0, 0, leased, &way, &reason))
	{
		gdouble slow;
		gdouble t = time_over(n, a, b, way, 64.0, FALSE, &slow);

		ok = TRUE;
		if (ms != NULL)
			*ms = t;
		if (mbit != NULL)
			*mbit = slow;
	}
	g_mutex_unlock(&n->lock);
	if (why != NULL)
		*why = g_steal_pointer(&reason);
	return ok;
}

/**
 * craft_internet_typed: (skip)
 * @self: the server
 * @id: a computer
 * @who: who has just typed on it, there or over the net
 *
 * Fix: CWE-441 - what somebody else typed may have left a program behind:
 * from then on the AI answers nobody there, until its owner trusts it again
 * (/net trust NAME).
 */
void
craft_internet_typed(
	CraftServer *self,
	guint64      id,
	const gchar *who
){
	CraftInternet *n = self->internet;
	g_autofree gchar *name = g_utf8_strdown(who != NULL ? who : "", -1);
	Host *h;

	if (n == NULL)
		return;
	g_mutex_lock(&n->lock);
	h = g_hash_table_lookup(n->hosts, &id);
	if (h != NULL)
	{
		h->stranger = g_strcmp0(h->owner, name) != 0;
		if (h->stranger && !h->visited)
			n->changed = TRUE;
		h->visited = h->visited || h->stranger;
	}
	g_mutex_unlock(&n->lock);
}

/**
 * craft_internet_reaches: (skip)
 * @self: the server
 * @from: a host's id
 * @to: another's
 * @ms: (out) (optional): how long a message takes there
 * @mbit: (out) (optional): the slowest line on the way
 * @why: (out) (transfer full) (optional): why it does not
 *
 * Any thread.
 *
 * Returns: whether they can talk
 */
gboolean
craft_internet_reaches(
	CraftServer  *self,
	guint64       from,
	guint64       to,
	gdouble      *ms,
	gdouble      *mbit,
	gchar       **why
){
	return craft_internet_reaches_for(self, from, to, FALSE, ms, mbit, why);
}

/**
 * craft_internet_leased_reach: (skip)
 * @self: the server
 * @owner: a player, lower case
 * @to: (array length=n_to): hosts let to them
 * @n_to: how many
 * @reached: (out caller-allocates) (array length=n_to): which of them a
 *   computer of @owner's can use
 *
 * Machines on the same piece of network are the same here, so that a hundred
 * computers beside each other are one question.
 *
 * Fix: CWE-400 - at most LEASE_PLACES pieces on either side are looked at.
 */
void
craft_internet_leased_reach(
	CraftServer   *self,
	const gchar   *owner,
	const guint64 *to,
	guint          n_to,
	gboolean      *reached
){
	CraftInternet *n = self->internet;
	Host *mine[LEASE_PLACES];
	guint n_mine = 0;
	guint asked = 0;
	GHashTableIter iter;
	gpointer v;
	guint i;
	guint k;

	memset(reached, 0, n_to * sizeof(*reached));
	if (n == NULL)
		return;
	g_mutex_lock(&n->lock);
	g_hash_table_iter_init(&iter, n->hosts);
	while (n_mine < LEASE_PLACES && g_hash_table_iter_next(&iter, NULL, &v))
	{
		Host *h = v;

		if (h->computer == 0 || h->place == PLACE_NONE || g_strcmp0(h->owner, owner) != 0)
			continue;
		for (k = 0; k < n_mine && (mine[k]->place != h->place || mine[k]->vlan != h->vlan); k++)
			;
		if (k == n_mine)
			mine[n_mine++] = h;
	}
	for (i = 0; i < n_to; i++)
	{
		Host *b = g_hash_table_lookup(n->hosts, &to[i]);

		if (b == NULL || b->place == PLACE_NONE)
			continue;
		/* one beside it was asked about already */
		for (k = 0; k < i; k++)
		{
			const Host *other = g_hash_table_lookup(n->hosts, &to[k]);

			if (other != NULL && other->place == b->place && other->vlan == b->vlan)
				break;
		}
		if (k < i)
		{
			reached[i] = reached[k];
			continue;
		}
		if (asked++ >= LEASE_PLACES)
			break;
		for (k = 0; k < n_mine && !reached[i]; k++)
		{
			g_autofree gchar *why = NULL;
			GArray *way = NULL;

			reached[i] = may_pass(self, n, mine[k], b, NULL, 0, 0, 0, TRUE, &way, &why);
		}
	}
	g_mutex_unlock(&n->lock);
}

/**
 * craft_internet_firewalls: (skip)
 * @self: the server
 * @owner: a player, lower case
 *
 * Returns: the levels of all firewalls in their racks that run, together
 */
guint
craft_internet_firewalls(
	CraftServer *self,
	const gchar *owner
){
	CraftInternet *n = self->internet;
	GHashTableIter iter;
	gpointer v;
	guint sum = 0;

	if (n == NULL)
		return 0;
	g_mutex_lock(&n->lock);
	g_hash_table_iter_init(&iter, n->hosts);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (((const Host *)v)->place != PLACE_NONE && g_strcmp0(((const Host *)v)->owner, owner) == 0)
			sum += ((const Host *)v)->firewall;
	g_mutex_unlock(&n->lock);
	return sum;
}

/**
 * craft_internet_is_public: (skip)
 * @self: the server
 * @owner: a player, lower case
 *
 * Returns: whether a gateway of theirs is on the public net
 */
gboolean
craft_internet_is_public(
	CraftServer *self,
	const gchar *owner
){
	CraftInternet *n = self->internet;
	GHashTableIter iter;
	gpointer v;
	gboolean is = FALSE;

	if (n == NULL)
		return FALSE;
	g_mutex_lock(&n->lock);
	g_hash_table_iter_init(&iter, n->routers);
	while (!is && g_hash_table_iter_next(&iter, NULL, &v))
		is = ((const Router *)v)->address != 0 && g_strcmp0(((const Router *)v)->owner, owner) == 0;
	g_mutex_unlock(&n->lock);
	return is;
}

/**
 * craft_internet_own_computer: (skip)
 * @self: the server
 * @from: a computer
 * @name: the name of another one of the same owner's
 * @why: (out) (transfer full): why not
 *
 * Returns: its id, when @from can reach it; 0 otherwise
 */
guint32
craft_internet_own_computer(
	CraftServer  *self,
	guint64       from,
	const gchar  *name,
	gchar       **why
){
	CraftInternet *n = self->internet;
	g_autofree gchar *low = g_utf8_strdown(name, -1);
	GArray *way = NULL;
	guint32 id = 0;
	Host *a;
	Host *b;

	if (n == NULL)
		return 0;
	g_mutex_lock(&n->lock);
	a = g_hash_table_lookup(n->hosts, &from);
	b = (a != NULL && *a->owner != '\0') ? host_named(n, a->owner, low) : NULL;
	if (b == NULL || b->computer == 0)
		*why = g_strdup("the player has no computer of that name on the network");
	else if (may_pass(self, n, a, b, NULL, 0, 0, 0, FALSE, &way, why))
		id = b->computer;
	g_mutex_unlock(&n->lock);
	return id;
}

/**
 * craft_internet_computers_of: (skip)
 * @self: the server
 * @owner: a player, lower case
 * @out: (out caller-allocates) (array length=most): ids of their computers on a network
 * @most: how many fit
 *
 * Returns: how many there are in @out
 */
guint
craft_internet_computers_of(
	CraftServer *self,
	const gchar *owner,
	guint32     *out,
	guint        most
){
	CraftInternet *n = self->internet;
	GHashTableIter iter;
	gpointer v;
	guint count = 0;

	if (n == NULL)
		return 0;
	g_mutex_lock(&n->lock);
	g_hash_table_iter_init(&iter, n->hosts);
	while (count < most && g_hash_table_iter_next(&iter, NULL, &v))
	{
		const Host *h = v;

		if (h->computer != 0 && h->place != PLACE_NONE && g_strcmp0(h->owner, owner) == 0)
			out[count++] = h->computer;
	}
	g_mutex_unlock(&n->lock);
	return count;
}

/**
 * craft_internet_list_computers: (skip)
 * @self: the server
 * @from: a computer
 * @out: a line for every computer of the same owner's is added
 */
void
craft_internet_list_computers(
	CraftServer *self,
	guint64      from,
	GString     *out
){
	static const gchar *const kinds[] = { "computer", "pocket computer", "robot", "rack", "controller" };
	CraftInternet *n = self->internet;
	GHashTableIter iter;
	const Host *a;
	gpointer v;
	guint count = 0;

	if (n == NULL)
		return;
	g_mutex_lock(&n->lock);
	a = g_hash_table_lookup(n->hosts, &from);
	g_hash_table_iter_init(&iter, n->hosts);
	while (a != NULL && *a->owner != '\0' && count < 60 && g_hash_table_iter_next(&iter, NULL, &v))
	{
		const Host *h = v;

		if (h->computer == 0 || g_strcmp0(h->owner, a->owner) != 0)
			continue;
		g_string_append_printf(out, "%s: %s at %d %d %d%s%s\n", h->name, kinds[MIN((guint)h->kind, 4u)], h->at[0], h->at[1], h->at[2],
		                       h == a ? " (this one)" : "", h->place == PLACE_NONE ? ", not on a network" : "");
		count++;
	}
	g_mutex_unlock(&n->lock);
}

/**
 * craft_internet_touched: (skip)
 * @self: the server
 * @from: the computer that wrote to or typed on another one over the net
 * @id: that other one
 *
 * Fix: CWE-441 - what may hold somebody else's programs passes that on: a
 * file or a line it sends may be one of theirs, though it comes from a
 * computer of the same owner's.  So does what a player with a share puts
 * there.
 */
void
craft_internet_touched(
	CraftServer *self,
	guint64      from,
	guint64      id
){
	CraftInternet *n = self->internet;
	const Host *a;
	Host *b;

	if (n == NULL)
		return;
	g_mutex_lock(&n->lock);
	a = g_hash_table_lookup(n->hosts, &from);
	b = g_hash_table_lookup(n->hosts, &id);
	if (b != NULL && !b->visited && (a == NULL || !a->trusted || a->visited || g_strcmp0(a->owner, b->owner) != 0))
	{
		b->visited = TRUE;
		n->changed = TRUE;
	}
	g_mutex_unlock(&n->lock);
}

/**
 * craft_internet_asker: (skip)
 * @self: the server
 * @id: a computer
 * @owner: (out) (transfer full): whom its programs ask for, lower case
 * @why: (out) (transfer full): why nobody is to be asked for
 *
 * Returns: whether its programs may ask the AI at all
 */
gboolean
craft_internet_asker(
	CraftServer  *self,
	guint64       id,
	gchar       **owner,
	gchar       **why
){
	CraftInternet *n = self->internet;
	const Host *h;

	*owner = NULL;
	if (n == NULL)
	{
		*why = g_strdup("there is no network");
		return FALSE;
	}
	g_mutex_lock(&n->lock);
	h = g_hash_table_lookup(n->hosts, &id);
	if (h == NULL)
		*why = g_strdup("it is just starting: try again in a second");
	else if (*h->owner == '\0')
		*why = g_strdup("this computer belongs to nobody");
	else if (h->stranger)
		*why = g_strdup_printf("only %s may ask the AI here", h->owner);
	/* Fix: CWE-441 - every program on it asks in its owner's name and out of
	 * their share of the day */
	else if (!h->trusted || h->visited)
		*why = g_strdup_printf("somebody else may have left a program on it. /net trust %s says you have looked, and lets it ask the AI in your name", h->name);
	else
		*owner = g_strdup(h->owner);
	g_mutex_unlock(&n->lock);
	return *owner != NULL;
}

/* ── the global tick ─────────────────────────────────────────────────── */

static void
note_computer(
	CraftComputer *c,
	gpointer       data
){
	g_hash_table_replace(data, GUINT_TO_POINTER(craft_computer_get_id(c)), c);
}

/* whether a file is short enough to send, looked at before it is read */
static gboolean
short_file(
	CraftComputer *c,
	const gchar   *path
){
	g_autofree gchar *real = craft_computer_fs_resolve(c, path, FALSE, NULL);
	GStatBuf st;

	return real == NULL || g_stat(real, &st) != 0 || st.st_size <= FILE_MAX;
}

/* does an errand on the computer it is for, and tells the one that sent it */
static void
run_errand(
	CraftServer  *self,
	GHashTable   *computers,
	const Errand *e,
	guint32       to,
	guint32       back
){
	CraftComputer *c = g_hash_table_lookup(computers, GUINT_TO_POINTER(to));
	CraftComputer *asker = g_hash_table_lookup(computers, GUINT_TO_POINTER(back));
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok = TRUE;

	(void)self;
	if (asker == NULL)
		return;
	if (c == NULL || !craft_computer_is_on(c))
	{
		ok = FALSE;
		text = g_strdup("it is off, or nobody is near it");
	}
	else if (g_strcmp0(e->what, "screen") == 0)
		text = craft_computer_get_screen(c);
	else if (g_strcmp0(e->what, "key") == 0 || g_strcmp0(e->what, "char") == 0 || g_strcmp0(e->what, "paste") == 0)
	{
		craft_computer_typed_by(c, self, craft_block_entity_get_owner(CRAFT_BLOCK_ENTITY(asker)));
		craft_internet_touched(self, CRAFT_NET_COMPUTER_ID(e->from), CRAFT_NET_COMPUTER_ID(e->to));
		ok = craft_computer_input(c, e->what, e->a);
		text = g_strdup(ok ? "" : "it has no power");
	}
	else if (g_strcmp0(e->what, "get") == 0)
	{
		g_autoptr(GBytes) bytes = short_file(c, e->a != NULL ? e->a : "") ? craft_computer_fs_read(c, e->a != NULL ? e->a : "", &error) : NULL;
		gsize len = 0;
		const gchar *data = (bytes != NULL) ? g_bytes_get_data(bytes, &len) : NULL;

		if (bytes != NULL && len <= FILE_MAX && g_utf8_validate(data != NULL ? data : "", (gssize)len, NULL))
			text = g_strndup(data != NULL ? data : "", len);
	}
	else if (g_strcmp0(e->what, "put") == 0)
	{
		if (craft_computer_fs_write(c, e->a != NULL ? e->a : "", (const guint8 *)(e->b != NULL ? e->b : ""),
		                            e->b != NULL ? strlen(e->b) : 0, FALSE, &error))
		{
			craft_internet_touched(self, CRAFT_NET_COMPUTER_ID(e->from), CRAFT_NET_COMPUTER_ID(e->to));
			text = g_strdup("");
		}
	}
	else if (g_strcmp0(e->what, "list") == 0)
	{
		g_autoptr(GPtrArray) names = craft_computer_fs_list(c, e->a != NULL ? e->a : "", &error);
		guint i;

		if (names != NULL)
		{
			g_autoptr(GString) all = g_string_new(NULL);

			for (i = 0; i < names->len && all->len < 65536; i++)
				g_string_append_printf(all, "%s\n", (const gchar *)g_ptr_array_index(names, i));
			text = g_string_free(g_steal_pointer(&all), FALSE);
		}
	}
	if (text == NULL)
	{
		ok = FALSE;
		text = g_strdup(error != NULL ? error->message : "no such file, or too long a one");
	}
	{
		GVariantBuilder args;

		g_variant_builder_init(&args, G_VARIANT_TYPE("av"));
		g_variant_builder_add(&args, "v", g_variant_new_double((gdouble)e->number));
		g_variant_builder_add(&args, "v", g_variant_new_boolean(ok));
		g_variant_builder_add(&args, "v", g_variant_new_string(text));
		craft_computer_queue_event(asker, g_variant_new("(sav)", "net_reply", &args));
	}
}

/* the public net's line costs coins every game day; under the lock */
static void
collect(
	CraftServer   *self,
	CraftInternet *n
){
	guint64 day;
	gint64 price = craft_config_get_int(self->config, "server.network.public_price");
	GHashTableIter iter;
	gpointer v;

	g_mutex_lock(&self->level_lock);
	day = self->level->time / 24000;
	g_mutex_unlock(&self->level_lock);
	n->day = day;
	g_hash_table_iter_init(&iter, n->routers);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Router *r = v;

		if (r->address == 0 || r->paid > day)
			continue;
		if (price > 0 && *r->owner != '\0' && !craft_economy_transfer(self, r->owner, "@bank", price, "the public net", NULL))
		{
			CraftSession *s = craft_server_find_session(self, owner_row(n, r->owner)->shown);

			/* the name and the open ports are kept for when it is paid again */
			r->address = 0;
			n->moved = TRUE;
			if (s != NULL)
				craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
				                                              "Your gateway left the public net: there were no coins for it. /net public join takes it back."));
		}
		else
			r->paid = day + 1;
		n->changed = TRUE;
	}
}

/* what the lines through the sky carry now; under the lock */
static void
look_up(
	CraftServer   *self,
	CraftInternet *n
){
	guint satellites = craft_progression_satellites(self);
	guint relays = craft_progression_relays(self);
	guint i;

	for (i = 0; n->links != NULL && i < craft_link_table_get_count(n->links); i++)
	{
		gdouble mbit = craft_link_spec_speed(craft_link_table_get(n->links, i), satellites, relays, self->level->time / 24000, NULL);

		/* (a place that comes or goes changes every way there is) */
		if (mbit != n->link_mbit[i])
			n->moved = TRUE;
		n->link_mbit[i] = mbit;
	}
}

/**
 * craft_internet_global_tick: (skip)
 * @self: the server (its global tick: the regions rest)
 *
 * Finds networks again after changes, and delivers what is due.
 */
void
craft_internet_global_tick(
	CraftServer *self
){
	CraftInternet *n = self->internet;
	g_autoptr(GPtrArray) letters = NULL;
	g_autoptr(GPtrArray) errands = NULL;
	g_autoptr(GHashTable) computers = NULL;
	GSequenceIter *at;
	gdouble now = now_ms();
	guint files = 0;
	guint i;

	if (n == NULL)
		return;
	g_mutex_lock(&n->lock);
	/* Fix: CWE-400 - a large graph changed every tick is searched less often */
	{
		gboolean search = n->dirty && self->ticks >= n->searched + 4 + g_hash_table_size(n->cells) / 2048 + g_hash_table_size(n->hosts) / 256;

		if (search || (n->moved && self->ticks >= n->rebuilt + 4 + g_hash_table_size(n->hosts) / 256))
		{
			if (search)
			{
				find_components(n);
				n->dirty = FALSE;
				n->searched = self->ticks;
			}
			settle_places(self, n);
			n->moved = FALSE;
			n->rebuilt = self->ticks;
		}
	}
	if (self->ticks % 100 == 0)
	{
		collect(self, n);
		look_up(self, n);
	}
	letters = g_ptr_array_new_with_free_func(letter_free);
	while (g_sequence_get_length(n->letters) > 0 && letters->len < 1024)
	{
		GSequenceIter *first = g_sequence_get_begin_iter(n->letters);
		Letter *l = g_sequence_get(first);
		Letter *copy;

		if (l->due > now)
			break;
		copy = g_memdup2(l, sizeof(*l));
		copy->text = g_strdup(l->text);
		g_ptr_array_add(letters, copy);
		g_sequence_remove(first);
	}
	errands = g_ptr_array_new_with_free_func(errand_free);
	/* Fix: CWE-400 - files are read and written here, while everything rests: a
	 * few a tick, one a player; screens and keys do not wait for them */
	at = g_sequence_get_begin_iter(n->errands);
	for (i = 0; i < 1024 && !g_sequence_iter_is_end(at) && errands->len < 64; i++)
	{
		GSequenceIter *here = at;
		Errand *e = g_sequence_get(here);
		gboolean file = g_strcmp0(e->what, "get") == 0 || g_strcmp0(e->what, "put") == 0 || g_strcmp0(e->what, "list") == 0;
		Errand *copy;

		if (e->due > now)
			break;
		at = g_sequence_iter_next(at);
		if (file && (files >= FILES_A_TICK || e->by->filed == self->ticks))
			continue;
		if (file)
		{
			files++;
			e->by->filed = self->ticks;
		}
		copy = g_memdup2(e, sizeof(*e));
		copy->what = g_strdup(e->what);
		copy->a = g_strdup(e->a);
		copy->b = g_strdup(e->b);
		g_ptr_array_add(errands, copy);
		g_sequence_remove(here);
	}
	/* who they are for, while the lock is held; delivered without it, since a
	 * computer's own calls take it */
	for (i = 0; i < letters->len; i++)
	{
		Letter *l = g_ptr_array_index(letters, i);
		const Host *h = g_hash_table_lookup(n->hosts, &l->to);
		Host *sender = g_hash_table_lookup(n->hosts, &l->sender);

		l->by->letters--;
		if (sender != NULL && sender->waiting > 0)
			sender->waiting--;
		l->to = (h != NULL) ? h->computer : 0;
	}
	for (i = 0; i < errands->len; i++)
	{
		Errand *e = g_ptr_array_index(errands, i);
		const Host *to = g_hash_table_lookup(n->hosts, &e->to);
		Host *from = g_hash_table_lookup(n->hosts, &e->from);

		e->by->errands--;
		e->by->bytes -= e->bytes;
		if (from != NULL && from->errands > 0)
			from->errands--;
		/* (what was shared may have been taken back on the way) */
		e->to = (to != NULL && from != NULL && may_use(to, from->owner)) ? to->computer : 0;
		e->from = (from != NULL) ? from->computer : 0;
	}
	g_mutex_unlock(&n->lock);
	if (letters->len + errands->len == 0)
		return;
	computers = g_hash_table_new(g_direct_hash, g_direct_equal);
	craft_computer_net_each(self, note_computer, computers);

	for (i = 0; i < letters->len; i++)
	{
		const Letter *l = g_ptr_array_index(letters, i);
		CraftComputer *c = (l->to != 0) ? g_hash_table_lookup(computers, GUINT_TO_POINTER((guint)l->to)) : NULL;
		gchar a[CRAFT_IP_TEXT];
		GVariantBuilder args;

		if (c == NULL)
			continue;
		g_variant_builder_init(&args, G_VARIANT_TYPE("av"));
		g_variant_builder_add(&args, "v", g_variant_new_string(craft_ip_format(l->from, a)));
		g_variant_builder_add(&args, "v", g_variant_new_double((gdouble)l->port));
		g_variant_builder_add(&args, "v", g_variant_new_string(l->text));
		g_variant_builder_add(&args, "v", g_variant_new_double((gdouble)l->from_port));
		craft_computer_queue_event(c, g_variant_new("(sav)", "net_message", &args));
	}
	for (i = 0; i < errands->len; i++)
	{
		const Errand *e = g_ptr_array_index(errands, i);

		run_errand(self, computers, e, (guint32)e->to, (guint32)e->from);
	}
}

/* ── /net ────────────────────────────────────────────────────────────── */

static void
say(
	CraftSession *to,
	const gchar  *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
say(
	CraftSession *to,
	const gchar  *format,
	...
){
	g_autofree gchar *line = NULL;
	va_list args;

	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	if (to != NULL)
		craft_session_send(to, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	else
		g_message("%s", line);
}

/* the gateway or router of @who nearest to @s, within eight blocks (an
 * operator with none there: anyone's); under the lock */
static Router *
router_near(
	CraftInternet *n,
	CraftSession  *s,
	const gchar   *who,
	gboolean       op,
	gboolean       gateway,
	gboolean       anyone
){
	GHashTableIter iter;
	gpointer v;
	Router *best = NULL;
	gdouble far = 8.0;

	g_hash_table_iter_init(&iter, n->routers);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Router *r = v;
		gint x;
		gint y;
		gint z;
		gdouble d;

		if ((gateway && !r->gateway) || (!anyone && g_strcmp0(r->owner, who) != 0))
			continue;
		craft_block_key_to_pos(r->key, &x, &y, &z);
		d = sqrt((x + 0.5 - s->pos[0]) * (x + 0.5 - s->pos[0]) + (y + 0.5 - s->pos[1]) * (y + 0.5 - s->pos[1]) + (z + 0.5 - s->pos[2]) * (z + 0.5 - s->pos[2]));
		if (d <= far)
		{
			far = d;
			best = r;
		}
	}
	return (best != NULL || !op || anyone) ? best : router_near(n, s, who, TRUE, gateway, TRUE);
}

/* "any", "none", "80" or "8000-8010" */
static gboolean
ports_from(
	const gchar *text,
	gboolean    *open,
	guint16     *low,
	guint16     *high
){
	g_autofree gchar *line = NULL;
	CraftIpRule rule;

	*open = TRUE;
	*low = 1;
	*high = 65535;
	if (text == NULL || g_strcmp0(text, "any") == 0)
		return TRUE;
	if (g_strcmp0(text, "none") == 0)
	{
		*open = FALSE;
		return TRUE;
	}
	line = g_strdup_printf("allow any to any port %s", text);
	if (!craft_ip_rule_parse(line, &rule, NULL))
		return FALSE;
	*low = (guint16)rule.port_low;
	*high = (guint16)rule.port_high;
	return TRUE;
}

static gchar *
ports_to(
	const Peer *p,
	guint       side
){
	if (!p->open[side])
		return g_strdup("none");
	if (p->low[side] <= 1 && p->high[side] == 65535)
		return g_strdup("any");
	return (p->low[side] == p->high[side]) ? g_strdup_printf("%u", p->low[side]) : g_strdup_printf("%u-%u", p->low[side], p->high[side]);
}

/* whether the public net's line reaches (x, z): a settlement near, or the server says anywhere */
static gboolean
public_reaches(
	CraftServer *self,
	gint         x,
	gint         z
){
	static const gint look[9][2] = { { 0, 0 }, { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 }, { 1, 1 }, { -1, 1 }, { 1, -1 }, { -1, -1 } };
	guint i;

	if (craft_config_get_boolean(self->config, "server.network.public_anywhere"))
		return TRUE;
	if (self->generator == NULL || craft_dimension_at((gdouble)x, (gdouble)z) != CRAFT_DIMENSION_OVERWORLD)
		return FALSE;
	for (i = 0; i < G_N_ELEMENTS(look); i++)
	{
		gint cx;
		gint cz;
		gint half;
		gint ground;
		gint pitch;

		if (craft_world_generator_settlement(self->generator, x + look[i][0] * PUBLIC_REACH, z + look[i][1] * PUBLIC_REACH, &cx, &cz, &half, &ground, &pitch) != NULL &&
		    abs(x - cx) <= half + PUBLIC_REACH && abs(z - cz) <= half + PUBLIC_REACH)
			return TRUE;
	}
	return FALSE;
}

static void
command_peer(
	CraftServer   *self,
	CraftInternet *n,
	CraftSession  *from,
	const gchar   *who,
	gint           argc,
	gchar        **argv
){
	const gchar *what = (argc >= 1) ? argv[0] : "list";
	g_autofree gchar *other = (argc >= 2) ? g_utf8_strdown(argv[1], -1) : NULL;
	CraftSession *them;
	guint side = 0;
	Peer *p;
	guint i;

	if (g_strcmp0(what, "list") == 0)
	{
		guint shown = 0;

		for (i = 0; i < n->peers->len; i++)
		{
			const Peer *q = g_ptr_array_index(n->peers, i);
			gboolean first = g_strcmp0(q->a, who) == 0;
			const gchar *name = first ? q->b : g_strcmp0(q->b, who) == 0 ? q->a : NULL;
			g_autofree gchar *mine = NULL;
			g_autofree gchar *theirs = NULL;
			gchar range[CRAFT_IP_TEXT];
			CraftIpNet view;

			if (name == NULL)
				continue;
			shown++;
			if (!q->accepted)
			{
				say(from, first ? "%s has not answered yet." : "%s asks to be your peer: /net peer accept %s", owner_row(n, name)->shown, name);
				continue;
			}
			mine = ports_to(q, first ? 0 : 1);
			theirs = ports_to(q, first ? 1 : 0);
			if (!view_of(n, who, name, &view))
				view.bits = 0;
			say(from, "%s, seen as %s: may use your ports %s, lets you use %s.", owner_row(n, name)->shown, craft_ip_net_format(&view, range), mine, theirs);
		}
		if (shown == 0)
			say(from, "You have no peers. /net peer ask PLAYER asks for one.");
		return;
	}
	if (other == NULL || !craft_claim_name_is_valid(other) || g_strcmp0(other, who) == 0)
	{
		say(from, "/net peer list, ask PLAYER [PORTS], accept PLAYER [PORTS], ports PLAYER PORTS, end PLAYER. PORTS: any, none, 80 or 8000-8010.");
		return;
	}
	p = peering(n, who, other, &side);
	them = craft_server_find_session(self, argv[1]);
	if (g_strcmp0(what, "ask") == 0 || g_strcmp0(what, "accept") == 0 || g_strcmp0(what, "ports") == 0)
	{
		gboolean open;
		gboolean fresh = p == NULL || !p->said[side];
		guint16 low;
		guint16 high;
		CraftIpNet view;

		if (!ports_from(argc >= 3 ? argv[2] : NULL, &open, &low, &high))
		{
			say(from, "Ports are written any, none, 80 or 8000-8010.");
			return;
		}
		if (g_strcmp0(what, "ask") == 0 && p == NULL)
		{
			guint mine = 0;

			for (i = 0; i < n->peers->len; i++)
				mine += g_strcmp0(((Peer *)g_ptr_array_index(n->peers, i))->a, who) == 0 || g_strcmp0(((Peer *)g_ptr_array_index(n->peers, i))->b, who) == 0;
			if (mine >= MAX_PEERS || n->peers->len >= 10000)
			{
				say(from, "You have as many peers as one can have.");
				return;
			}
			p = g_new0(Peer, 1);
			p->a = g_strdup(who);
			p->b = g_strdup(other);
			side = 0;
			g_ptr_array_add(n->peers, p);
			say(from, "Asked %s.", argv[1]);
			if (them != NULL)
				say(them, "%s asks to join your networks: /net peer accept %s [PORTS] lets them use your open ports.", from->name, from->name);
		}
		else if (p == NULL)
		{
			say(from, "%s has not asked. /net peer ask %s", argv[1], argv[1]);
			return;
		}
		else if (g_strcmp0(what, "accept") == 0)
		{
			/* only who was asked can accept */
			if (side == 0 && !p->accepted)
			{
				say(from, "It is for %s to accept.", argv[1]);
				return;
			}
			p->accepted = TRUE;
			view_of(n, p->a, p->b, &view);
			view_of(n, p->b, p->a, &view);
			say(from, "You and %s are peers.", argv[1]);
			if (them != NULL)
				say(them, "%s accepted: your networks are peers.", from->name);
		}
		/* (asked again without ports, what was let in stays as it was) */
		if (argc >= 3 || fresh)
		{
			p->open[side] = open;
			p->low[side] = low;
			p->high[side] = high;
			p->said[side] = TRUE;
		}
		if (g_strcmp0(what, "ports") == 0)
			say(from, "Done.");
	}
	else if (g_strcmp0(what, "end") == 0 && p != NULL)
	{
		g_ptr_array_remove(n->peers, p);
		say(from, "You and %s are no peers any more.", argv[1]);
		if (them != NULL)
			say(them, "%s ended the peering.", from->name);
	}
	else
		say(from, "You and %s are no peers.", argv[1]);
	n->changed = TRUE;
	clear_paths(n);
}

static void
command_public(
	CraftServer   *self,
	CraftInternet *n,
	CraftSession  *from,
	const gchar   *who,
	gboolean       op,
	gint           argc,
	gchar        **argv
){
	const gchar *what = (argc >= 1) ? argv[0] : "";
	Router *r = router_near(n, from, who, op, TRUE, FALSE);
	gchar a[CRAFT_IP_TEXT];
	gint x;
	gint y;
	gint z;
	guint port;
	guint i;

	if (r == NULL)
	{
		say(from, "Stand within eight blocks of a gateway of yours.");
		return;
	}
	craft_block_key_to_pos(r->key, &x, &y, &z);
	if (g_strcmp0(what, "join") == 0)
	{
		const gchar *name = (argc >= 2) ? argv[1] : r->public_name;
		gint64 price = craft_config_get_int(self->config, "server.network.public_price");
		g_autofree gchar *error = NULL;
		GHashTableIter iter;
		gpointer v;
		gboolean clash = FALSE;
		guint32 best = (100u << 24) | (64u << 16) | 10u;
		guint64 day;

		if (!public_reaches(self, x, z))
		{
			say(from, "The public net's line does not reach here: put a gateway within %d blocks of a town, and fibre to it.", PUBLIC_REACH);
			return;
		}
		if (name == NULL || !craft_ip_name_is_valid(name))
		{
			say(from, "/net public join NAME: up to 24 small letters, digits and hyphens. Others reach it as NAME.net.");
			return;
		}
		for (i = 0; i < G_N_ELEMENTS(services); i++)
			clash = clash || g_strcmp0(services[i], name) == 0;
		g_hash_table_iter_init(&iter, n->routers);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			clash = clash || (v != r && g_strcmp0(((Router *)v)->public_name, name) == 0 &&
			                  (((Router *)v)->address != 0 || ((Router *)v)->paid + NAME_DAYS >= n->day));
		if (clash)
		{
			say(from, "%s.net is taken.", name);
			return;
		}
		if (r->address == 0)
		{
			gboolean again = TRUE;

			while (again)
			{
				again = FALSE;
				g_hash_table_iter_init(&iter, n->routers);
				while (g_hash_table_iter_next(&iter, NULL, &v))
					if (((Router *)v)->address == best)
					{
						best++;
						again = TRUE;
					}
			}
			g_mutex_lock(&self->level_lock);
			day = self->level->time / 24000;
			g_mutex_unlock(&self->level_lock);
			if (price > 0 && r->paid <= day && *r->owner != '\0' && !craft_economy_transfer(self, r->owner, "@bank", price, "the public net", &error))
			{
				say(from, "The public net costs %" G_GINT64_FORMAT " coins a day, from your account. %s", price, error != NULL ? error : "");
				return;
			}
			r->paid = MAX(r->paid, day + 1);
			r->address = best;
		}
		if (name != r->public_name)
		{
			g_free(r->public_name);
			r->public_name = g_strdup(name);
		}
		say(from, "This gateway is %s.net, %s, on the public net. Nothing of yours can be reached from it until you open a port: /net public open PORT HOST[:PORT]",
		    r->public_name, craft_ip_format(r->address, a));
	}
	else if (g_strcmp0(what, "leave") == 0)
	{
		r->address = 0;
		say(from, "This gateway left the public net.");
	}
	else if (g_strcmp0(what, "open") == 0 && argc == 3 && port_of(argv[1], &port))
	{
		g_auto(GStrv) to = g_strsplit(argv[2], ":", 2);
		Host *h = (to[0] != NULL) ? host_named(n, r->owner, to[0]) : NULL;
		Forward f = { port, 0, port };

		if (h == NULL || (to[1] != NULL && !port_of(to[1], &f.to_port)))
		{
			say(from, "You have no machine called %s.", to[0] != NULL ? to[0] : "");
			return;
		}
		f.host = h->id;
		for (i = 0; i < r->forwards->len; i++)
			if (g_array_index(r->forwards, Forward, i).port == port)
				g_array_remove_index_fast(r->forwards, i--);
		if (r->forwards->len >= MAX_FORWARDS)
		{
			say(from, "A gateway opens at most %u ports.", MAX_FORWARDS);
			return;
		}
		g_array_append_val(r->forwards, f);
		say(from, "Anyone on the public net reaches port %u of %s at port %u of this gateway.", f.to_port, h->name, port);
	}
	else if (g_strcmp0(what, "close") == 0 && argc == 2 && port_of(argv[1], &port))
	{
		for (i = 0; i < r->forwards->len; i++)
			if (g_array_index(r->forwards, Forward, i).port == port)
				g_array_remove_index_fast(r->forwards, i--);
		say(from, "Port %u is closed.", port);
	}
	else
	{
		say(from, "/net public join NAME, leave, open PORT HOST[:PORT], close PORT (standing by your gateway).");
		return;
	}
	n->moved = TRUE;
	n->changed = TRUE;
}

static void
command_rule(
	CraftInternet *n,
	CraftSession  *from,
	const gchar   *who,
	gboolean       op,
	gint           argc,
	gchar        **argv
){
	Router *r = router_near(n, from, who, op, FALSE, FALSE);
	const gchar *what = (argc >= 1) ? argv[0] : "list";
	guint i;

	if (r == NULL)
	{
		say(from, "Stand within eight blocks of a router or gateway of yours.");
		return;
	}
	if (g_strcmp0(what, "add") == 0 && argc >= 5)
	{
		g_autofree gchar *text = g_strjoinv(" ", argv + 1);
		const gchar *why = NULL;

		if (edit_rule(r, "add", text, &why))
			say(from, "Rule %u added.", r->n_rules);
		else
			say(from, "%s", why);
	}
	else if (g_strcmp0(what, "del") == 0 && argc == 2)
	{
		const gchar *why = NULL;

		say(from, "%s", edit_rule(r, "del", argv[1], &why) ? "Gone." : why);
	}
	else if ((g_strcmp0(what, "cost") == 0 || g_strcmp0(what, "limit") == 0) && argc == 2)
	{
		guint64 v;

		if (!g_ascii_string_to_unsigned(argv[1], 10, 0, 10000, &v, NULL))
			say(from, "That is a number from 0 to 10000.");
		else if (*what == 'c')
		{
			r->cost = (guint)v;
			say(from, "Ways through here count %u ms longer than they are: others are taken first.", r->cost);
		}
		else
		{
			r->limit = (guint)v;
			say(from, r->limit > 0 ? "At most %u Mbit/s pass through here." : "All that comes passes through here (%u).", r->limit);
		}
		clear_paths(n);
	}
	else if (g_strcmp0(what, "transit") == 0)
	{
		r->transit = !r->transit;
		say(from, r->transit ? "Others' messages may pass through here." : "Only your own and your peers' messages pass through here.");
		clear_paths(n);
	}
	else
	{
		if (r->n_rules == 0)
			say(from, "No rules: everything you and your peers may send passes. /net rule add allow|deny FROM to TO [port N], del N, transit, cost MS, limit MBIT.");
		for (i = 0; i < r->n_rules; i++)
		{
			g_autofree gchar *line = craft_ip_rule_format(&r->rules[i]);

			say(from, "%u. %s", i + 1, line);
		}
	}
	n->changed = TRUE;
}

/**
 * craft_internet_command: (skip)
 * @self: the server (its global tick)
 * @from: (nullable): who asks
 * @op: whether they are an operator
 * @argc: words after /net
 * @argv: them
 */
void
craft_internet_command(
	CraftServer   *self,
	CraftSession  *from,
	gboolean       op,
	gint           argc,
	gchar        **argv
){
	CraftInternet *n = self->internet;
	const gchar *sub = (argc >= 1) ? argv[0] : "";
	g_autofree gchar *who = NULL;
	GHashTableIter iter;
	gpointer v;

	if (n == NULL || from == NULL)
		return;
	who = g_utf8_strdown(from->name, -1);
	g_mutex_lock(&n->lock);
	if (g_strcmp0(sub, "peer") == 0)
		command_peer(self, n, from, who, argc - 1, argv + 1);
	else if (g_strcmp0(sub, "public") == 0)
		command_public(self, n, from, who, op, argc - 1, argv + 1);
	else if (g_strcmp0(sub, "rule") == 0)
		command_rule(n, from, who, op, argc - 1, argv + 1);
	else if (g_strcmp0(sub, "range") == 0 && argc == 2)
	{
		CraftIpNet net;

		if (!craft_ip_net_parse(argv[1], &net) || net.bits < 16 || net.bits > 24 || !craft_ip_is_private(net.address))
			say(from, "A range is written 10.7.0.0/16: 10 first, and from /16 to /24.");
		else
		{
			owner_row(n, from->name)->range = net;
			g_hash_table_iter_init(&iter, n->hosts);
			while (g_hash_table_iter_next(&iter, NULL, &v))
				if (g_strcmp0(((Host *)v)->owner, who) == 0)
				{
					((Host *)v)->fixed = 0;
					take_address(n, v);
				}
			n->moved = TRUE;
			n->changed = TRUE;
			say(from, "Your machines get addresses of %s now.", argv[1]);
		}
	}
	else if (g_strcmp0(sub, "name") == 0 && argc == 2)
	{
		Host *best = NULL;
		gdouble far = 5.0;

		g_hash_table_iter_init(&iter, n->hosts);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			Host *h = v;
			gdouble d = sqrt((h->at[0] + 0.5 - from->pos[0]) * (h->at[0] + 0.5 - from->pos[0]) + (h->at[1] + 0.5 - from->pos[1]) * (h->at[1] + 0.5 - from->pos[1]) +
			                 (h->at[2] + 0.5 - from->pos[2]) * (h->at[2] + 0.5 - from->pos[2]));

			if (g_strcmp0(h->owner, who) == 0 && !h->wireless && d < far)
			{
				far = d;
				best = h;
			}
		}
		if (best == NULL)
			say(from, "Stand by the machine you want to name.");
		else if (!craft_ip_name_is_valid(argv[1]) || (host_named(n, who, argv[1]) != NULL && host_named(n, who, argv[1]) != best))
			say(from, "A name is up to 24 small letters, digits and hyphens, and no other machine of yours has it.");
		else
		{
			say(from, "%s is called %s now.", best->name, argv[1]);
			name_index(n, best, FALSE);
			g_free(best->name);
			best->name = g_strdup(argv[1]);
			name_index(n, best, TRUE);
			n->changed = TRUE;
		}
	}
	else if ((g_strcmp0(sub, "trust") == 0 || g_strcmp0(sub, "distrust") == 0) && argc == 2)
	{
		Host *h = host_named(n, who, argv[1]);

		if (h == NULL || h->computer == 0)
			say(from, "You have no computer called %s.", argv[1]);
		else
		{
			h->trusted = *sub == 't';
			if (h->trusted)
				h->visited = FALSE;
			n->changed = TRUE;
			say(from, h->trusted ? "Programs on %s may use your other computers and change your routers." :
			    "Programs on %s may no longer use your other computers or change your routers.", h->name);
		}
	}
	else if (g_strcmp0(sub, "hosts") == 0)
	{
		guint count = 0;

		g_hash_table_iter_init(&iter, n->hosts);
		while (g_hash_table_iter_next(&iter, NULL, &v) && count < 40)
		{
			const Host *h = v;
			gchar a[CRAFT_IP_TEXT];

			if (g_strcmp0(h->owner, who) != 0)
				continue;
			say(from, "%s  %s  at %d %d %d%s", h->name, h->place != PLACE_NONE && h->address != 0 ? craft_ip_format(h->address, a) : "not on a network",
			    h->at[0], h->at[1], h->at[2], h->vlan != 0 ? "  (VLAN)" : "");
			count++;
		}
		if (count == 0)
			say(from, "You have no machines on a network.");
	}
	else if (*sub == '\0')
	{
		guint hosts = 0;
		guint on = 0;
		guint routers = 0;
		guint peers = 0;
		guint i;
		gchar a[CRAFT_IP_TEXT];

		g_hash_table_iter_init(&iter, n->hosts);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			if (g_strcmp0(((Host *)v)->owner, who) == 0)
			{
				hosts++;
				on += ((Host *)v)->place != PLACE_NONE;
			}
		g_hash_table_iter_init(&iter, n->routers);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			routers += g_strcmp0(((Router *)v)->owner, who) == 0;
		for (i = 0; i < n->peers->len; i++)
		{
			const Peer *p = g_ptr_array_index(n->peers, i);

			peers += p->accepted && (g_strcmp0(p->a, who) == 0 || g_strcmp0(p->b, who) == 0);
		}
		say(from, "Your range is %s: %u of %u machines on a network, %u routers and gateways, %u peers.",
		    craft_ip_net_format(&owner_row(n, from->name)->range, a), on, hosts, routers, peers);
		say(from, "/net hosts, name NAME, trust NAME, distrust NAME, range NET, peer ..., public ..., rule ...");
	}
	else
		say(from, "/net, /net hosts, name NAME, trust NAME, distrust NAME, range NET, peer ..., public ..., rule ...");
	g_mutex_unlock(&n->lock);
}

/**
 * craft_internet_window: (skip)
 * @self: the server
 * @key: a router's or gateway's block
 * @who: who looks at it
 * @op: whether they are an operator
 *
 * Its window: how it does for anyone; its rules, open ports and peers, with
 * their buttons, for its owner only.
 *
 * Returns: (transfer floating): the window's lines and buttons
 */
GVariant *
craft_internet_window(
	CraftServer *self,
	gint64       key,
	const gchar *who,
	gboolean     op
){
	CraftInternet *n = self->internet;
	g_autofree gchar *me = g_utf8_strdown(who, -1);
	g_autofree gchar *text = craft_internet_describe(self, key);
	g_auto(GStrv) lines = g_strsplit(text, "\n", 0);
	GVariantDict d;
	const Router *r;
	guint button = 10;
	guint i;

	g_variant_dict_init(&d, NULL);
	g_variant_dict_insert(&d, "title", "s", titles[CRAFT_NET_ROUTER]);
	for (i = 0; lines[i] != NULL; i++)
		if (*lines[i] != '\0')
		{
			g_autofree gchar *k = g_strdup_printf("text:%s", lines[i]);

			g_variant_dict_insert(&d, k, "s", "");
		}
	g_mutex_lock(&n->lock);
	r = g_hash_table_lookup(n->routers, &key);
	if (r != NULL)
		g_variant_dict_insert(&d, "title", "s", titles[r->kind]);
	if (r != NULL && (op || (g_strcmp0(r->owner, me) == 0 && *me != '\0')))
	{
		for (i = 0; i < r->n_rules && i < 8; i++)
		{
			g_autofree gchar *rule = craft_ip_rule_format(&r->rules[i]);
			g_autofree gchar *k = g_strdup_printf("text:%u. %s", i + 1, rule);
			g_autofree gchar *b = g_strdup_printf("button:%02u:rule:%u", button++, i + 1);
			g_autofree gchar *label = g_strdup_printf("Drop %u", i + 1);

			g_variant_dict_insert(&d, k, "s", "");
			g_variant_dict_insert(&d, b, "s", label);
		}
		for (i = 0; r->address != 0 && i < r->forwards->len && i < 8; i++)
		{
			const Forward *f = &g_array_index(r->forwards, Forward, i);
			const Host *h = g_hash_table_lookup(n->hosts, &f->host);
			g_autofree gchar *k = g_strdup_printf("text:open %u to %s:%u", f->port, h != NULL ? h->name : "?", f->to_port);
			g_autofree gchar *b = g_strdup_printf("button:%02u:close:%u", button++, f->port);
			g_autofree gchar *label = g_strdup_printf("Close %u", f->port);

			g_variant_dict_insert(&d, k, "s", "");
			g_variant_dict_insert(&d, b, "s", label);
		}
		for (i = 0; i < n->peers->len && button < 40; i++)
		{
			const Peer *p = g_ptr_array_index(n->peers, i);
			gboolean asked = g_strcmp0(p->a, r->owner) == 0;
			const gchar *other = asked ? p->b : g_strcmp0(p->b, r->owner) == 0 ? p->a : NULL;
			g_autofree gchar *k = NULL;

			if (other == NULL)
				continue;
			k = g_strdup_printf("text:peer %s%s", owner_row(n, other)->shown, p->accepted ? "" : asked ? " (asked)" : " asks");
			g_variant_dict_insert(&d, k, "s", "");
			if (!p->accepted && !asked)
			{
				g_autofree gchar *b = g_strdup_printf("button:%02u:accept:%s", button++, other);

				g_variant_dict_insert(&d, b, "s", "Accept");
			}
			{
				g_autofree gchar *b = g_strdup_printf("button:%02u:end:%s", button++, other);

				g_variant_dict_insert(&d, b, "s", p->accepted ? "End" : "Refuse");
			}
		}
		g_variant_dict_insert(&d, "button:50:block", "s", "Block all");
		g_variant_dict_insert(&d, "button:51:web", "s", "Only web");
		g_variant_dict_insert(&d, "button:52:transit", "s", r->transit ? "*Transit" : "Transit");
		if (r->gateway)
			g_variant_dict_insert(&d, "button:53:public", "s", r->address != 0 ? "*Public" : "Public");
	}
	g_mutex_unlock(&n->lock);
	return g_variant_dict_end(&d);
}

/**
 * craft_internet_window_action: (skip)
 * @self: the server
 * @s: who pressed it
 * @key: the router's block
 * @id: the button
 *
 * On the player's region thread.
 */
void
craft_internet_window_action(
	CraftServer  *self,
	CraftSession *s,
	gint64        key,
	const gchar  *id
){
	CraftInternet *n = self->internet;
	g_autofree gchar *me = g_utf8_strdown(s->name, -1);
	const gchar *line = NULL;
	Router *r;
	guint i;

	g_mutex_lock(&n->lock);
	r = g_hash_table_lookup(n->routers, &key);
	/* Fix: CWE-862 - the window may be open to others; its settings are its owner's */
	if (r != NULL && (s->op || (g_strcmp0(r->owner, me) == 0 && *me != '\0')))
	{
		const gchar *why = NULL;

		if (g_str_has_prefix(id, "rule:"))
			edit_rule(r, "del", id + 5, &why);
		else if (g_strcmp0(id, "block") == 0)
			edit_rule(r, "add", "deny any to any", &why);
		else if (g_strcmp0(id, "web") == 0)
		{
			edit_rule(r, "add", "allow any to any port 80", &why);
			edit_rule(r, "add", "deny any to any", &why);
		}
		else if (g_strcmp0(id, "transit") == 0)
			r->transit = !r->transit;
		else if (g_str_has_prefix(id, "close:"))
		{
			guint port = 0;

			for (i = 0; port_of(id + 6, &port) && i < r->forwards->len; i++)
				if (g_array_index(r->forwards, Forward, i).port == port)
					g_array_remove_index_fast(r->forwards, i--);
		}
		else if (g_str_has_prefix(id, "accept:") || g_str_has_prefix(id, "end:"))
		{
			gboolean accept = *id == 'a';
			CraftIpNet view;
			guint side = 0;
			Peer *p = peering(n, r->owner, strchr(id, ':') + 1, &side);

			if (p != NULL && !accept)
				g_ptr_array_remove(n->peers, p);
			else if (p != NULL && side == 1 && !p->accepted)
			{
				p->accepted = TRUE;
				p->said[1] = TRUE;
				view_of(n, p->a, p->b, &view);
				view_of(n, p->b, p->a, &view);
				p->open[1] = TRUE;
				p->low[1] = 1;
				p->high[1] = 65535;
			}
		}
		else if (g_strcmp0(id, "public") == 0)
		{
			if (r->address != 0)
				r->address = 0;
			else
				line = "Say how it is to be called there: /net public join NAME, standing here.";
			n->moved = TRUE;
		}
		if (why != NULL)
			line = why;
		clear_paths(n);
		n->changed = TRUE;
	}
	else
		line = "It is not yours.";
	g_mutex_unlock(&n->lock);
	if (line != NULL)
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	s->container_dirty = TRUE;
}

/**
 * craft_internet_describe: (skip)
 * @self: the server
 * @key: a router's or gateway's block
 *
 * Returns: (transfer full): what its window says, a line each
 */
gchar *
craft_internet_describe(
	CraftServer *self,
	gint64       key
){
	CraftInternet *n = self->internet;
	g_autoptr(GString) out = g_string_new(NULL);
	const Router *r;
	guint cables = 0;
	guint fibres = 0;
	guint i;
	gchar a[CRAFT_IP_TEXT];

	if (n == NULL)
		return g_strdup("");
	g_mutex_lock(&n->lock);
	r = g_hash_table_lookup(n->routers, &key);
	if (r != NULL)
	{
		for (i = 0; i < r->n_places; i++)
			if (r->places[i] != PLACE_PUBLIC && !IS_LINK(r->places[i]))
				*((r->places[i] & PLACE_FIBRE) != 0 ? &fibres : &cables) += 1;
		g_string_append_printf(out, "%s\njoins %u cable network%s%s\n", r->powered ? "running" : r->covered ? "something is above it: it needs the open sky" : "no electricity", cables, cables == 1 ? "" : "s",
		                       fibres > 0 ? " and fibre" : "");
		/* (0.90) each line through the sky, and why one is down */
		if (n->links != NULL && r->kind >= CRAFT_NET_UPLINK)
		{
			guint satellites = craft_progression_satellites(self);
			guint relays = craft_progression_relays(self);
			gint x;
			gint y;
			gint z;

			craft_block_key_to_pos(r->key, &x, &y, &z);
			for (i = 0; i < craft_link_table_get_count(n->links); i++)
			{
				const CraftLinkSpec *l = craft_link_table_get(n->links, i);
				const gchar *why = NULL;
				gdouble mbit;

				if (l->dish != (r->kind == CRAFT_NET_DISH) || (l->worlds & (1u << craft_dimension_at(x, z))) == 0)
					continue;
				mbit = craft_link_spec_speed(l, satellites, relays, self->level->time / 24000, &why);
				if (mbit > 0.0)
					g_string_append_printf(out, "%s: up, %.0f megabits, %.1f s there\n", l->name, mbit, l->ms / 1000.0);
				else
					g_string_append_printf(out, "%s: down, %s\n", l->name, why);
			}
		}
		else if (cables + fibres < 2 && r->address == 0)
			g_string_append(out, "it has nothing to join yet: lay a second cable or fibre to it\n");
		if (r->address != 0)
			g_string_append_printf(out, "%s.net, %s, %u ports open\n", r->public_name, craft_ip_format(r->address, a), r->forwards->len);
		g_string_append_printf(out, "%u rules, %.1f MB passed\n", r->n_rules, (gdouble)r->bytes / 1e6);
	}
	g_mutex_unlock(&n->lock);
	return g_string_free(g_steal_pointer(&out), FALSE);
}

/* where a place is drawn: worlds lie side by side, 400 blocks apart, not the
 * millions they are */
static void
map_at(
	gint     x,
	gint     z,
	gdouble *out
){
	out[0] = craft_dimension_local_x(x, z) + 400.0 * (gint)craft_dimension_at(x, z);
	out[1] = craft_dimension_local_z(x, z);
}

/* a drawing from above: machines as dots, routers as squares, lines between those that share a cable or fibre */
static void
draw_map(
	CraftInternet *n,
	GPtrArray     *hosts,
	const gchar   *who,
	GString       *out
){
	g_autoptr(GPtrArray) routers = g_ptr_array_new();
	GHashTableIter iter;
	gpointer v;
	gdouble lo[2] = { G_MAXDOUBLE, G_MAXDOUBLE };
	gdouble hi[2] = { -G_MAXDOUBLE, -G_MAXDOUBLE };
	gdouble scale;
	gdouble at[2];
	gdouble to[2];
	guint i;
	guint k;
	guint lines = 0;

	g_hash_table_iter_init(&iter, n->routers);
	while (g_hash_table_iter_next(&iter, NULL, &v) && routers->len < 200)
		if (who == NULL || g_strcmp0(((Router *)v)->owner, who) == 0)
		{
			gint x;
			gint y;
			gint z;

			craft_block_key_to_pos(((Router *)v)->key, &x, &y, &z);
			map_at(x, z, at);
			lo[0] = MIN(lo[0], at[0]);
			lo[1] = MIN(lo[1], at[1]);
			hi[0] = MAX(hi[0], at[0]);
			hi[1] = MAX(hi[1], at[1]);
			g_ptr_array_add(routers, v);
		}
	for (i = 0; i < hosts->len && i < 500; i++)
	{
		const Host *h = g_ptr_array_index(hosts, i);

		map_at(h->at[0], h->at[2], at);
		lo[0] = MIN(lo[0], at[0]);
		lo[1] = MIN(lo[1], at[1]);
		hi[0] = MAX(hi[0], at[0]);
		hi[1] = MAX(hi[1], at[1]);
	}
	if (hosts->len + routers->len == 0)
		return;
	scale = 560.0 / MAX(MAX(hi[0] - lo[0], hi[1] - lo[1]), 8.0);
	g_string_append(out, "<svg viewBox=\"0 0 640 640\" width=\"640\" height=\"640\" style=\"max-width:100%;background:#14181d\" role=\"img\" aria-label=\"Map of the network\">");
#define SX(p) (30.0 + ((p)[0] - lo[0]) * scale)
#define SY(p) (40.0 + ((p)[1] - lo[1]) * scale)
	for (i = 0; i < routers->len; i++)
	{
		const Router *r = g_ptr_array_index(routers, i);
		gint x;
		gint y;
		gint z;

		craft_block_key_to_pos(r->key, &x, &y, &z);
		map_at(x, z, at);
		for (k = 0; k < hosts->len && k < 500; k++)
		{
			const Host *h = g_ptr_array_index(hosts, k);

			if (h->place != PLACE_NONE && lines < 1500 && router_joins(r, h->place) && lines++ < 1500)
			{
				map_at(h->at[0], h->at[2], to);
				g_string_append_printf(out, "<line x1=\"%.0f\" y1=\"%.0f\" x2=\"%.0f\" y2=\"%.0f\" stroke=\"#5b6673\"/>", SX(at), SY(at), SX(to), SY(to));
			}
		}
		for (k = i + 1; k < routers->len; k++)
		{
			const Router *o = g_ptr_array_index(routers, k);
			const gchar *color = NULL;
			guint p;
			gint ox;
			gint oy;
			gint oz;

			for (p = 0; p < r->n_places; p++)
				if (router_joins(o, r->places[p]))
					color = (r->places[p] == PLACE_PUBLIC) ? "#4aa3df" : IS_LINK(r->places[p]) ? "#b48ce0" : (r->places[p] & PLACE_FIBRE) != 0 ? "#e0a030" : "#5b6673";
			if (color == NULL || lines++ >= 3000)
				continue;
			craft_block_key_to_pos(o->key, &ox, &oy, &oz);
			map_at(ox, oz, to);
			g_string_append_printf(out, "<line x1=\"%.0f\" y1=\"%.0f\" x2=\"%.0f\" y2=\"%.0f\" stroke=\"%s\" stroke-width=\"3\"/>", SX(at), SY(at), SX(to), SY(to), color);
		}
		g_string_append_printf(out, "<rect x=\"%.0f\" y=\"%.0f\" width=\"14\" height=\"14\" fill=\"%s\"/>", SX(at) - 7, SY(at) - 7, r->powered ? "#6fbf73" : "#c0392b");
	}
	for (i = 0; i < hosts->len && i < 500; i++)
	{
		const Host *h = g_ptr_array_index(hosts, i);
		g_autofree gchar *name = g_markup_escape_text(h->name, -1);

		map_at(h->at[0], h->at[2], at);
		g_string_append_printf(out, "<circle cx=\"%.0f\" cy=\"%.0f\" r=\"5\" fill=\"%s\"/><text x=\"%.0f\" y=\"%.0f\" fill=\"#cfd6dd\" font-size=\"11\">%s</text>",
		                       SX(at), SY(at), h->place != PLACE_NONE ? "#7ec8e3" : "#c0392b", SX(at) + 8, SY(at) + 4, name);
	}
#undef SX
#undef SY
	g_string_append(out, "</svg><p>Green squares are routers and gateways; orange lines fibre, violet ones through the sky, blue ones the public net, grey ones cable. Worlds are drawn side by side. Red does not work.</p>");
}

/**
 * craft_internet_html: (skip)
 * @self: the server
 * @owner: whose networks
 * @admin: show everyone's
 *
 * The portal's Network page: machines by network, and what joins them.
 *
 * Returns: (transfer full): HTML, everything in it escaped
 */
gchar *
craft_internet_html(
	CraftServer *self,
	const gchar *owner,
	gboolean     admin
){
	CraftInternet *n = self->internet;
	g_autofree gchar *who = g_utf8_strdown(owner != NULL ? owner : "", -1);
	g_autoptr(GString) out = g_string_new(NULL);
	const gchar *const head = ("<table><tr><th>Machine</th><th>Address</th><th>Where</th><th>Network</th></tr>");
	g_autoptr(GPtrArray) order = g_ptr_array_new();
	GHashTableIter iter;
	gpointer v;
	guint i;

	if (n == NULL)
		return g_strdup("");
	g_mutex_lock(&n->lock);
	g_hash_table_iter_init(&iter, n->hosts);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (admin || g_strcmp0(((Host *)v)->owner, who) == 0)
			g_ptr_array_add(order, v);
	g_ptr_array_sort(order, host_order);
	draw_map(n, order, admin ? NULL : who, out);
	g_string_append(out, head);
	for (i = 0; i < order->len && i < 500; i++)
	{
		const Host *h = g_ptr_array_index(order, i);
		g_autofree gchar *name = g_markup_escape_text(h->name, -1);
		g_autofree gchar *whose = g_markup_escape_text(owner_row(n, h->owner)->shown, -1);
		gchar a[CRAFT_IP_TEXT];

		g_string_append_printf(out, "<tr><td>%s%s%s</td><td>%s</td><td>%d %d %d</td><td>%s</td></tr>", name, admin ? " of " : "", admin ? whose : "",
		                       h->address != 0 ? craft_ip_format(h->address, a) : "", h->at[0], h->at[1], h->at[2],
		                       h->place != PLACE_NONE ? "connected" : "not connected");
	}
	g_string_append(out, "</table><h2>Routers and gateways</h2><table><tr><th>Where</th><th>Public name</th><th>State</th><th>Passed</th></tr>");
	g_hash_table_iter_init(&iter, n->routers);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const Router *r = v;
		g_autofree gchar *name = g_markup_escape_text(r->public_name != NULL && r->address != 0 ? r->public_name : "", -1);
		gint x;
		gint y;
		gint z;

		if (!admin && g_strcmp0(r->owner, who) != 0)
			continue;
		craft_block_key_to_pos(r->key, &x, &y, &z);
		g_string_append_printf(out, "<tr><td>%d %d %d</td><td>%s%s</td><td>%s</td><td>%.1f MB</td></tr>", x, y, z, name, *name != '\0' ? ".net" : "",
		                       r->powered ? "running" : "no electricity", (gdouble)r->bytes / 1e6);
	}
	g_string_append(out, "</table>");
	g_mutex_unlock(&n->lock);
	return g_string_free(g_steal_pointer(&out), FALSE);
}

/* ── internet.yaml ───────────────────────────────────────────────────── */

static gint
key_order(
	gconstpointer a,
	gconstpointer b
){
	gint x[2][3];

	craft_block_key_to_pos(*(const gint64 *)a, &x[0][0], &x[0][1], &x[0][2]);
	craft_block_key_to_pos(*(const gint64 *)b, &x[1][0], &x[1][1], &x[1][2]);
	if (x[0][1] != x[1][1])
		return x[0][1] - x[1][1];
	if (x[0][2] != x[1][2])
		return x[0][2] - x[1][2];
	return x[0][0] - x[1][0];
}

/**
 * craft_internet_save: (skip)
 * @self: the server
 */
void
craft_internet_save(
	CraftServer *self
){
	static const gchar *const kinds[] = { "", "cable", "switch", "point", "fibre", "router", "gateway" };
	CraftInternet *n = self->internet;
	g_autofree gchar *path = NULL;
	g_autoptr(GString) out = NULL;
	g_autoptr(GArray) keys = NULL;
	g_autoptr(GError) error = NULL;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint i;

	if (n == NULL || self->world_dir == NULL)
		return;
	path = g_build_filename(self->world_dir, INTERNET_YAML, NULL);
	out = g_string_new("# The game's own internet (0.84): written by the server.\n# cells: [kind, x, y, z, how many in a row along x]\ncells:\n");
	g_mutex_lock(&n->lock);
	keys = g_array_sized_new(FALSE, FALSE, sizeof(gint64), g_hash_table_size(n->cells));
	g_hash_table_iter_init(&iter, n->cells);
	while (g_hash_table_iter_next(&iter, &k, NULL))
		g_array_append_val(keys, *(gint64 *)k);
	g_array_sort(keys, key_order);
	for (i = 0; i < keys->len;)
	{
		CellKind kind = (CellKind)GPOINTER_TO_UINT(g_hash_table_lookup(n->cells, &g_array_index(keys, gint64, i)));
		gint x;
		gint y;
		gint z;
		guint run = 1;

		craft_block_key_to_pos(g_array_index(keys, gint64, i), &x, &y, &z);
		while (i + run < keys->len && g_array_index(keys, gint64, i + run) == craft_block_key(x + (gint)run, y, z) &&
		       (CellKind)GPOINTER_TO_UINT(g_hash_table_lookup(n->cells, &g_array_index(keys, gint64, i + run))) == kind)
			run++;
		g_string_append_printf(out, "  - [%s, %d, %d, %d, %u]\n", kinds[kind], x, y, z, run);
		i += run;
	}
	if (keys->len == 0)
		g_string_append(out, "  []\n");
	g_string_append(out, "owners:\n");
	g_hash_table_iter_init(&iter, n->owners);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const Owner *o = v;
		g_autofree gchar *name = craft_net_yaml_quote(o->shown);
		gchar a[CRAFT_IP_TEXT];

		g_string_append_printf(out, "  - { name: %s, range: \"%s\" }\n", name, craft_ip_net_format(&o->range, a));
	}
	if (g_hash_table_size(n->owners) == 0)
		g_string_append(out, "  []\n");
	g_string_append(out, "hosts:\n");
	g_hash_table_iter_init(&iter, n->hosts);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const Host *h = v;
		g_autofree gchar *name = craft_net_yaml_quote(h->name);
		g_autofree gchar *owner = craft_net_yaml_quote(h->owner);
		gchar a[CRAFT_IP_TEXT];
		gchar f[CRAFT_IP_TEXT];

		g_string_append_printf(out, "  - { id: \"%" G_GINT64_MODIFIER "x\", kind: %u, computer: %u, wireless: %s, at: [%d, %d, %d], owner: %s, name: %s, address: \"%s\", fixed: \"%s\", vlan: %u, trusted: %s, visited: %s, day: %" G_GUINT64_FORMAT ", shared: [",
		                       h->id, (guint)h->kind, h->computer, h->wireless ? "true" : "false", h->at[0], h->at[1], h->at[2], owner, name,
		                       craft_ip_format(h->address, a), craft_ip_format(h->fixed, f), h->vlan, h->trusted ? "true" : "false", h->visited ? "true" : "false", h->day);
		for (i = 0; i < h->shared->len; i++)
		{
			g_autofree gchar *with = craft_net_yaml_quote(g_ptr_array_index(h->shared, i));

			g_string_append_printf(out, "%s%s", i > 0 ? ", " : "", with);
		}
		g_string_append(out, "] }\n");
	}
	if (g_hash_table_size(n->hosts) == 0)
		g_string_append(out, "  []\n");
	g_string_append(out, "routers:\n");
	g_hash_table_iter_init(&iter, n->routers);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const Router *r = v;
		g_autofree gchar *owner = craft_net_yaml_quote(r->owner);
		g_autofree gchar *name = craft_net_yaml_quote(r->public_name != NULL ? r->public_name : "");
		gchar a[CRAFT_IP_TEXT];
		gint x;
		gint y;
		gint z;

		craft_block_key_to_pos(r->key, &x, &y, &z);
		g_string_append_printf(out, "  - at: [%d, %d, %d]\n    owner: %s\n    gateway: %s\n    kind: %u\n    powered: %s\n    transit: %s\n    cost: %u\n    limit: %u\n    public: \"%s\"\n    name: %s\n    paid: %" G_GUINT64_FORMAT "\n    open:\n",
		                       x, y, z, owner, r->gateway ? "true" : "false", (guint)r->kind, r->powered ? "true" : "false", r->transit ? "true" : "false", r->cost, r->limit,
		                       craft_ip_format(r->address, a), name, r->paid);
		for (i = 0; i < r->forwards->len; i++)
		{
			const Forward *f = &g_array_index(r->forwards, Forward, i);

			g_string_append_printf(out, "      - [%u, \"%" G_GINT64_MODIFIER "x\", %u]\n", f->port, f->host, f->to_port);
		}
		if (r->forwards->len == 0)
			g_string_append(out, "      []\n");
		g_string_append(out, "    rules:\n");
		for (i = 0; i < r->n_rules; i++)
		{
			g_autofree gchar *rule = craft_ip_rule_format(&r->rules[i]);

			g_string_append_printf(out, "      - \"%s\"\n", rule);
		}
		if (r->n_rules == 0)
			g_string_append(out, "      []\n");
	}
	if (g_hash_table_size(n->routers) == 0)
		g_string_append(out, "  []\n");
	g_string_append(out, "peers:\n");
	for (i = 0; i < n->peers->len; i++)
	{
		const Peer *p = g_ptr_array_index(n->peers, i);
		g_autofree gchar *a = craft_net_yaml_quote(p->a);
		g_autofree gchar *b = craft_net_yaml_quote(p->b);
		g_autofree gchar *pa = ports_to(p, 0);
		g_autofree gchar *pb = ports_to(p, 1);
		gchar va[CRAFT_IP_TEXT];
		gchar vb[CRAFT_IP_TEXT];

		g_string_append_printf(out, "  - { asked: %s, of: %s, accepted: %s, ports: [\"%s\", \"%s\"], seen: [\"%s\", \"%s\"] }\n", a, b, p->accepted ? "true" : "false", pa, pb,
		                       craft_ip_net_format(&p->view[0], va), craft_ip_net_format(&p->view[1], vb));
	}
	if (n->peers->len == 0)
		g_string_append(out, "  []\n");
	n->changed = FALSE;
	g_mutex_unlock(&n->lock);
	if (!g_file_set_contents_full(path, out->str, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0644, &error))
		g_warning("could not save " INTERNET_YAML ": %s", error->message);
}

static const gchar *
text_of(
	YamlMapping *m,
	const gchar *key
){
	return (m != NULL && yaml_mapping_has_member(m, key)) ? yaml_mapping_get_string_member(m, key) : NULL;
}

static gboolean
truth(
	YamlMapping *m,
	const gchar *key
){
	return yaml_mapping_has_member(m, key) && yaml_mapping_get_boolean_member(m, key);
}

static gboolean
place_of(
	YamlMapping *m,
	gint        *at
){
	YamlSequence *s = yaml_mapping_get_sequence_member(m, "at");
	guint i;

	if (s == NULL || yaml_sequence_get_length(s) != 3)
		return FALSE;
	for (i = 0; i < 3; i++)
		at[i] = (gint)CLAMP(yaml_sequence_get_int_element(s, i), -30000000, 30000000);
	return TRUE;
}

/**
 * craft_internet_load: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads internet.yaml, when there is one.  A damaged entry is left out.
 *
 * Returns: whether it could be read
 */
gboolean
craft_internet_load(
	CraftServer  *self,
	GError      **error
){
	static const gchar *const kinds[] = { "", "cable", "switch", "point", "fibre", "router", "gateway" };
	CraftInternet *n = self->internet;
	g_autofree gchar *path = g_build_filename(self->world_dir, INTERNET_YAML, NULL);
	g_autoptr(YamlParser) parser = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *list;
	guint i;
	guint k;

	if (n == NULL || !g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, error))
		return FALSE;
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (top == NULL)
		return TRUE;
	list = yaml_mapping_get_sequence_member(top, "cells");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlSequence *c = yaml_sequence_get_sequence_element(list, i);
		gint at[3];
		gint64 run;

		if (c == NULL || yaml_sequence_get_length(c) != 5)
			continue;
		for (k = 1; k < G_N_ELEMENTS(kinds) && g_strcmp0(kinds[k], yaml_sequence_get_string_element(c, 0)) != 0; k++)
			;
		if (k == G_N_ELEMENTS(kinds))
			continue;
		at[0] = (gint)yaml_sequence_get_int_element(c, 1);
		at[1] = (gint)yaml_sequence_get_int_element(c, 2);
		at[2] = (gint)yaml_sequence_get_int_element(c, 3);
		for (run = CLAMP(yaml_sequence_get_int_element(c, 4), 0, (gint64)MAX_CELLS); run > 0; run--)
			set_cell(n, craft_block_key(at[0]++, at[1], at[2]), (CellKind)k);
	}
	list = yaml_mapping_get_sequence_member(top, "owners");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		CraftIpNet net;

		if (text_of(m, "name") != NULL && craft_ip_net_parse(text_of(m, "range"), &net) && craft_ip_is_private(net.address) && net.bits >= 16 && net.bits <= 24)
			owner_row(n, text_of(m, "name"))->range = net;
	}
	list = yaml_mapping_get_sequence_member(top, "hosts");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && i < MAX_HOSTS; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		YamlSequence *shared;
		guint64 id;
		Host *h;
		gint at[3];

		if (m == NULL || text_of(m, "id") == NULL || !g_ascii_string_to_unsigned(text_of(m, "id"), 16, 1, G_MAXUINT64, &id, NULL) || !place_of(m, at) ||
		    !craft_ip_name_is_valid(text_of(m, "name")) || g_hash_table_contains(n->hosts, &id))
			continue;
		h = g_new0(Host, 1);
		h->id = id;
		h->kind = (CraftNetHostKind)CLAMP(yaml_mapping_get_int_member(m, "kind"), 0, CRAFT_NET_HOST_CONTROLLER);
		h->computer = (guint32)yaml_mapping_get_int_member(m, "computer");
		h->wireless = truth(m, "wireless");
		memcpy(h->at, at, sizeof(at));
		h->owner = g_utf8_strdown(text_of(m, "owner") != NULL ? text_of(m, "owner") : "", -1);
		h->name = g_strdup(text_of(m, "name"));
		h->ports = g_array_new(FALSE, FALSE, sizeof(guint16));
		h->shared = g_ptr_array_new_with_free_func(g_free);
		craft_ip_parse(text_of(m, "address"), &h->address);
		craft_ip_parse(text_of(m, "fixed"), &h->fixed);
		h->vlan = (guint)CLAMP(yaml_mapping_get_int_member(m, "vlan"), 0, MAX_VLAN);
		h->trusted = truth(m, "trusted");
		h->visited = truth(m, "visited");
		h->day = (guint64)MAX(yaml_mapping_get_int_member(m, "day"), 0);
		shared = yaml_mapping_get_sequence_member(m, "shared");
		for (k = 0; shared != NULL && k < yaml_sequence_get_length(shared) && k < 32; k++)
			if (craft_claim_name_is_valid(yaml_sequence_get_string_element(shared, k)))
				g_ptr_array_add(h->shared, g_utf8_strdown(yaml_sequence_get_string_element(shared, k), -1));
		g_hash_table_insert(n->hosts, g_memdup2(&h->id, sizeof(h->id)), h);
		name_index(n, h, TRUE);
	}
	list = yaml_mapping_get_sequence_member(top, "routers");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && i < MAX_ROUTERS; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		YamlSequence *seq;
		Router *r;
		gint at[3];

		if (m == NULL || !place_of(m, at))
			continue;
		r = g_new0(Router, 1);
		r->key = craft_block_key(at[0], at[1], at[2]);
		r->owner = g_utf8_strdown(text_of(m, "owner") != NULL ? text_of(m, "owner") : "", -1);
		r->gateway = truth(m, "gateway");
		r->kind = r->gateway ? CRAFT_NET_GATEWAY : (CraftNetRouterKind)CLAMP(yaml_mapping_has_member(m, "kind") ? yaml_mapping_get_int_member(m, "kind") : 0, 0, CRAFT_NET_DISH);
		r->powered = truth(m, "powered");
		r->transit = truth(m, "transit");
		r->cost = (guint)CLAMP(yaml_mapping_get_int_member(m, "cost"), 0, 10000);
		r->limit = (guint)CLAMP(yaml_mapping_get_int_member(m, "limit"), 0, 10000);
		craft_ip_parse(text_of(m, "public"), &r->address);
		if (craft_ip_name_is_valid(text_of(m, "name")))
			r->public_name = g_strdup(text_of(m, "name"));
		if (r->public_name == NULL || (r->address >> 24) != 100u)
			r->address = 0;
		r->paid = (guint64)MAX(yaml_mapping_get_int_member(m, "paid"), 0);
		r->forwards = g_array_new(FALSE, FALSE, sizeof(Forward));
		seq = yaml_mapping_get_sequence_member(m, "open");
		for (k = 0; seq != NULL && k < yaml_sequence_get_length(seq) && k < MAX_FORWARDS; k++)
		{
			YamlSequence *e = yaml_sequence_get_sequence_element(seq, k);
			Forward f;

			if (e == NULL || yaml_sequence_get_length(e) != 3 ||
			    !g_ascii_string_to_unsigned(yaml_sequence_get_string_element(e, 1), 16, 1, G_MAXUINT64, &f.host, NULL))
				continue;
			f.port = (guint)CLAMP(yaml_sequence_get_int_element(e, 0), 1, 65535);
			f.to_port = (guint)CLAMP(yaml_sequence_get_int_element(e, 2), 1, 65535);
			g_array_append_val(r->forwards, f);
		}
		seq = yaml_mapping_get_sequence_member(m, "rules");
		for (k = 0; seq != NULL && k < yaml_sequence_get_length(seq) && r->n_rules < CRAFT_IP_MAX_RULES; k++)
			if (craft_ip_rule_parse(yaml_sequence_get_string_element(seq, k), &r->rules[r->n_rules], NULL))
				r->n_rules++;
		g_hash_table_replace(n->routers, g_memdup2(&r->key, sizeof(r->key)), r);
	}
	list = yaml_mapping_get_sequence_member(top, "peers");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && i < 10000; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		YamlSequence *ports = (m != NULL) ? yaml_mapping_get_sequence_member(m, "ports") : NULL;
		Peer *p;

		if (text_of(m, "asked") == NULL || text_of(m, "of") == NULL || ports == NULL || yaml_sequence_get_length(ports) != 2)
			continue;
		p = g_new0(Peer, 1);
		p->a = g_utf8_strdown(text_of(m, "asked"), -1);
		p->b = g_utf8_strdown(text_of(m, "of"), -1);
		p->accepted = truth(m, "accepted");
		p->said[0] = TRUE;
		p->said[1] = p->accepted;
		for (k = 0; k < 2; k++)
			if (!ports_from(yaml_sequence_get_string_element(ports, k), &p->open[k], &p->low[k], &p->high[k]))
				p->open[k] = FALSE;
		ports = yaml_mapping_get_sequence_member(m, "seen");
		for (k = 0; ports != NULL && k < 2 && k < yaml_sequence_get_length(ports); k++)
			if (!craft_ip_net_parse(yaml_sequence_get_string_element(ports, k), &p->view[k]) || !craft_ip_is_private(p->view[k].address))
				p->view[k].bits = 0;
		g_ptr_array_add(n->peers, p);
	}
	n->dirty = TRUE;
	n->moved = TRUE;
	return TRUE;
}

/* ── routers, gateways, switches and wireless points as blocks ───────── */

struct _CraftNetDevice
{
	CraftBlockEntity  parent_instance;

	gchar            *block;     /* (owned) */
	CraftPowerFlow    power;
	gboolean          running;
	gboolean          covered;   /* something is between it and the sky */
	guint             age;
};

static void craft_net_device_power_init (CraftPowerDeviceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftNetDevice, craft_net_device, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_net_device_power_init))

static const CraftPowerSpec *
device_spec(
	CraftNetDevice *self
){
	CraftPowerTable *table = craft_power_table_get_default();

	return (table != NULL) ? craft_power_table_get_spec(table, self->block) : NULL;
}

static guint
device_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	const CraftPowerSpec *spec = device_spec(CRAFT_NET_DEVICE(dev));

	if (spec == NULL)
		return 0;
	memset(ports, 0, sizeof(CraftPowerPort) * 2);
	ports[0].role = CRAFT_POWER_ROLE_LOAD;
	ports[0].current = spec->current;
	ports[0].min_voltage = spec->min_voltage;
	ports[0].max_voltage = spec->max_voltage;
	ports[0].faces = CRAFT_POWER_FACES_ALL;
	return 1;
}

static gdouble
device_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	const CraftPowerSpec *spec = device_spec(CRAFT_NET_DEVICE(dev));

	(void)port;
	(void)dt;
	return (spec != NULL && craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(dev))) ? spec->watts : 0.0;
}

static void
device_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	(void)port;
	(void)dt;
	CRAFT_NET_DEVICE(dev)->power = *flow;
}

static void
craft_net_device_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = device_ports;
	iface->want = device_want;
	iface->settle = device_settle;
}

static CraftNetRouterKind
kind_of(
	const gchar *block
){
	return g_strcmp0(block, "network_gateway") == 0 ? CRAFT_NET_GATEWAY : g_strcmp0(block, "satellite_uplink") == 0 ? CRAFT_NET_UPLINK
	       : g_strcmp0(block, "deep_space_dish") == 0 ? CRAFT_NET_DISH : CRAFT_NET_ROUTER;
}

/* whether a block is above it, within 64 in what is loaded */
static gboolean
is_covered(
	CraftBlockEntity       *entity,
	struct _CraftTickRegion *region,
	gint                    high
){
	gint x;
	gint y;
	gint z;
	gint i;

	craft_block_entity_get_position(entity, &x, &y, &z);
	for (i = high; i < 64; i++)
	{
		CraftChunkPos c;

		craft_chunk_pos_from_block(x, y + i, z, &c);
		if (!lrg_voxel_world_has_chunk(region->world, c.x, c.y, c.z))
			return FALSE;
		if (lrg_voxel_world_get_voxel(region->world, x, y + i, z) != LRG_VOXEL_AIR)
			return TRUE;
	}
	return FALSE;
}

static void
craft_net_device_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftNetDevice *self = CRAFT_NET_DEVICE(entity);
	const CraftPowerSpec *spec = device_spec(self);
	gboolean on = spec == NULL || self->power.given >= spec->watts * 0.9;
	CraftNetRouterKind kind = kind_of(self->block);
	gint x;
	gint y;
	gint z;

	memset(&self->power, 0, sizeof(self->power));
	/* (0.90) a dish under a roof hears nothing */
	if (kind >= CRAFT_NET_UPLINK)
	{
		if (self->age % 20 == 0)
			self->covered = is_covered(entity, ctx->region, kind == CRAFT_NET_DISH ? 2 : 1);
		on = on && !self->covered;
	}
	if (on == self->running && self->age++ % 20 != 0)
		return;
	self->running = on;
	craft_block_entity_get_position(entity, &x, &y, &z);
	craft_internet_router(ctx->server, craft_block_key(x, y, z), craft_block_entity_get_owner(entity), kind, on, self->covered);
	/* an open window follows it */
	{
		guint i;

		for (i = 0; i < ctx->region->sessions->len; i++)
		{
			CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

			if (s->container_open && s->container_vehicle == 0 && s->container[0] == x && s->container[1] == y && s->container[2] == z)
				s->container_dirty = TRUE;
		}
	}
}

static void
craft_net_device_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftNetDevice *self = CRAFT_NET_DEVICE(entity);
	CraftServer *server = craft_server_get_default();
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;
	gint x;
	gint y;
	gint z;
	guint i;

	craft_block_entity_get_position(entity, &x, &y, &z);
	g_variant_dict_insert(props, "title", "s", titles[kind_of(self->block)]);
	if (server == NULL)
		return;
	text = craft_internet_describe(server, craft_block_key(x, y, z));
	lines = g_strsplit(text, "\n", 0);
	for (i = 0; lines[i] != NULL; i++)
		if (*lines[i] != '\0')
		{
			g_autofree gchar *key = g_strdup_printf("text:%s", lines[i]);

			g_variant_dict_insert(props, key, "s", "");
		}
	g_variant_dict_insert(props, "text:/net rule, /net public, /net peer set it up", "s", "");
}

static void
craft_net_device_finalize(
	GObject *object
){
	g_clear_pointer(&CRAFT_NET_DEVICE(object)->block, g_free);
	G_OBJECT_CLASS(craft_net_device_parent_class)->finalize(object);
}

static void
craft_net_device_class_init(
	CraftNetDeviceClass *klass
){
	CraftBlockEntityClass *entity = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = craft_net_device_finalize;
	entity->kind = "network_router";
	entity->tick = craft_net_device_tick;
	entity->describe = craft_net_device_describe;
}

static void
craft_net_device_init(
	CraftNetDevice *self
){
	(void)self;
}

/**
 * craft_net_device_new_for_block: (skip)
 * @block: a block's name
 *
 * Returns: (transfer full) (nullable): a router or gateway, or %NULL
 */
CraftBlockEntity *
craft_net_device_new_for_block(
	const gchar *block
){
	CraftNetDevice *d;

	if (g_strcmp0(block, "network_router") != 0 && kind_of(block) == CRAFT_NET_ROUTER)
		return NULL;
	d = g_object_new(CRAFT_TYPE_NET_DEVICE, NULL);
	d->block = g_strdup(block);
	return CRAFT_BLOCK_ENTITY(d);
}
