/* craft-rent.c - renting out plots, houses and shops (0.78)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The owner of a claim marks out a part of it and asks a rent, for so many
 * days at a time, and a deposit.  Whoever takes it pays the deposit (held
 * by the ledger) and the first rent.  From then on the place is theirs
 * alone: the landlord, co-owners and trusted players of the claim may
 * neither build in it nor open anything in it, and nothing pipes out of
 * it.  A townsperson's empty house or shop is rented the same way, from
 * the bank.
 *
 * Rent is taken from the tenant's account when it is due.  If it cannot
 * be, there are GRACE days to pay; then the lease ends and the deposit
 * pays what those days cost.
 *
 * When a lease ends, however it ends, the place is sealed (nobody may
 * touch it) until every container the tenant had there has been emptied
 * into the tenant's storage at the job board.  Containers in chunks that
 * are not loaded wait until someone comes near, and the seal waits with
 * them, so the landlord can never be there first.
 *
 * Threads: plots change only on the global phase, when no region runs, so
 * regions read them without the lock.  What a region changes itself (the
 * containers to empty) and what the portal reads is under the lock.
 */

#include "craft-server-private.h"
#include "craft-economy.h"

#include <math.h>
#include <string.h>

#define MAX_PLOTS    (1000u)
#define MAX_RENTED   (5u)       /* places one player may rent */
#define MAX_OFFERED  (20u)      /* and have to rent out */
#define LEAST_SIDE   (1)        /* blocks (0.90: a rack and the floor before it is a place too) */
#define LEAST_AREA   (2)
#define MOST_SIDE    (128)
#define MAX_WHEELS   (64u)      /* vehicles remembered in one place */
#define MAX_GUESTS   (16u)
#define DAY          (1200)     /* a game day in seconds of running */
#define GRACE        (2)        /* days to pay late */
#define TOWN_DAYS    (3)        /* what a town's people let for at a time */

typedef enum
{
	PLOT_FREE,
	PLOT_LET,
	PLOT_SEALED,    /* the lease is over, the containers not all emptied */
	N_STATES
} PlotState;

static const gchar *const state_names[N_STATES] = { "free", "let", "sealed" };

typedef struct
{
	guint       id;
	guint       claim;      /* 0: a town's building */
	PlotState   state;
	gchar      *name;
	gint        x0;
	gint        z0;
	gint        x1;
	gint        z1;
	gint64      price;
	guint       days;
	gint64      deposit;
	gchar      *tenant;     /* (nullable); kept while sealed */
	gint64      due;        /* the clock when the next rent is */
	gboolean    late;       /* told so */
	gboolean    ending;     /* over when what is paid for is used up */
	GPtrArray  *guests;     /* names */
	GHashTable *boxes;      /* (lock) block key → gint[3]: containers to empty */
	GHashTable *wheels;     /* (lock) a vehicle's lasting id → who of this place used it here last */
} Plot;

struct _CraftRent
{
	GMutex     lock;
	GPtrArray *plots;
	GHashTable *cells;      /* 16×16 column key → GPtrArray of Plot: every claim check asks */
	guint      next_id;
	guint      sealed;      /* how many are: regions look only when some are */
};

static void
plot_free(
	gpointer data
){
	Plot *p = data;

	g_free(p->name);
	g_free(p->tenant);
	g_ptr_array_unref(p->guests);
	g_hash_table_unref(p->boxes);
	g_hash_table_unref(p->wheels);
	g_free(p);
}

static Plot *
plot_new(void)
{
	Plot *p = g_new0(Plot, 1);

	p->guests = g_ptr_array_new_with_free_func(g_free);
	p->boxes = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	p->wheels = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	return p;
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

static void
tell(
	CraftServer *self,
	const gchar *name,
	const gchar *format,
	...
) G_GNUC_PRINTF(3, 4);

static void
tell(
	CraftServer *self,
	const gchar *name,
	const gchar *format,
	...
){
	GHashTableIter iter;
	gpointer v;
	va_list args;
	g_autofree gchar *text = NULL;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	g_hash_table_iter_init(&iter, self->sessions);
	while (name != NULL && g_hash_table_iter_next(&iter, NULL, &v))
		if (g_ascii_strcasecmp(((CraftSession *)v)->name, name) == 0)
		{
			craft_server_reply(self, v, text);
			((CraftSession *)v)->board_dirty = TRUE;
		}
}

/* the plots by where they are, again, after one came or went (the global phase) */
static void
reindex(
	CraftRent *r
){
	guint i;
	gint x;
	gint z;

	g_hash_table_remove_all(r->cells);
	for (i = 0; i < r->plots->len; i++)
	{
		Plot *p = g_ptr_array_index(r->plots, i);

		for (x = p->x0 >> 4; x <= p->x1 >> 4; x++)
			for (z = p->z0 >> 4; z <= p->z1 >> 4; z++)
			{
				gint64 key = craft_block_key(x, 0, z);
				GPtrArray *a = g_hash_table_lookup(r->cells, &key);

				if (a == NULL)
				{
					a = g_ptr_array_new();
					g_hash_table_insert(r->cells, g_memdup2(&key, sizeof key), a);
				}
				g_ptr_array_add(a, p);
			}
	}
}

static Plot *
plot_at(
	CraftServer *self,
	gint         x,
	gint         z
){
	gint64 key = craft_block_key(x >> 4, 0, z >> 4);
	const GPtrArray *a = (self->rent != NULL) ? g_hash_table_lookup(self->rent->cells, &key) : NULL;
	guint i;

	for (i = 0; a != NULL && i < a->len; i++)
	{
		Plot *p = g_ptr_array_index(a, i);

		if (x >= p->x0 && x <= p->x1 && z >= p->z0 && z <= p->z1)
			return p;
	}
	return NULL;
}

/* whose a plot is: its claim's owner now, NULL for the server's or a town's */
static const gchar *
landlord_of(
	CraftServer *self,
	const Plot  *p
){
	const CraftClaim *c = (p->claim != 0 && self->claims != NULL) ? craft_claim_set_find(self->claims, p->claim) : NULL;

	return (c != NULL) ? c->owner : NULL;
}

static gboolean
is_tenant(
	const Plot  *p,
	const gchar *player
){
	return p->state == PLOT_LET && player != NULL && g_ascii_strcasecmp(p->tenant, player) == 0;
}

/* ── rights ──────────────────────────────────────────────────────────── */

/**
 * craft_rent_rights: (skip)
 * @self: the server
 * @player: (nullable): who wants to act
 * @x: block X
 * @z: block Z
 *
 * Region threads or the global tick.  A place that is let or sealed goes
 * before the claim it is in.
 *
 * Returns: %CRAFT_RENT_NONE when no lease says anything here, else whether
 *   @player may build and use things
 */
CraftRentRights
craft_rent_rights(
	CraftServer *self,
	const gchar *player,
	gint         x,
	gint         z
){
	const Plot *p = plot_at(self, x, z);
	guint i;

	if (p == NULL || p->state == PLOT_FREE)
		return CRAFT_RENT_NONE;
	if (is_tenant(p, player))
		return CRAFT_RENT_YES;
	for (i = 0; p->state == PLOT_LET && player != NULL && i < p->guests->len; i++)
		if (g_ascii_strcasecmp(g_ptr_array_index(p->guests, i), player) == 0)
			return CRAFT_RENT_YES;
	return CRAFT_RENT_NO;
}

/**
 * craft_rent_tenant_at: (skip)
 * @self: the server
 * @x: block X
 * @z: block Z
 *
 * Region threads or the global tick.
 *
 * Returns: (transfer none) (nullable): who rents the place there; what is
 *   in it works for them, whoever put it up
 */
const gchar *
craft_rent_tenant_at(
	CraftServer *self,
	gint         x,
	gint         z
){
	const Plot *p = plot_at(self, x, z);

	return (p != NULL && p->state == PLOT_LET) ? p->tenant : NULL;
}

/**
 * craft_rent_same: (skip)
 * @self: the server
 * @ax: block X of one end
 * @az: block Z
 * @bx: block X of the other
 * @bz: block Z
 *
 * Returns: whether a pipe or cable may join the two: not across the edge
 *   of a place that is let or sealed
 */
gboolean
craft_rent_same(
	CraftServer *self,
	gint         ax,
	gint         az,
	gint         bx,
	gint         bz
){
	const Plot *a = plot_at(self, ax, az);
	const Plot *b = plot_at(self, bx, bz);

	if (a != NULL && a->state == PLOT_FREE)
		a = NULL;
	if (b != NULL && b->state == PLOT_FREE)
		b = NULL;
	return a == b;
}

/**
 * craft_rent_area_let: (skip)
 * @self: the server
 * @x0: west edge
 * @z0: north edge
 * @x1: east edge
 * @z1: south edge
 * @any: whether places nobody rents count too
 *
 * Returns: whether a rented place is in the area (nothing explodes or
 *   burns there, whatever the landlord's claim allows)
 */
gboolean
craft_rent_area_let(
	CraftServer *self,
	gint         x0,
	gint         z0,
	gint         x1,
	gint         z1,
	gboolean     any
){
	guint i;

	for (i = 0; self->rent != NULL && i < self->rent->plots->len; i++)
	{
		const Plot *p = g_ptr_array_index(self->rent->plots, i);

		if ((any || p->state != PLOT_FREE) && p->x0 <= MAX(x0, x1) && p->x1 >= MIN(x0, x1) && p->z0 <= MAX(z0, z1) &&
		    p->z1 >= MIN(z0, z1))
			return TRUE;
	}
	return FALSE;
}

/**
 * craft_rent_note_box: (skip)
 * @self: the server
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Region threads: a container was made or opened here.  In a rented place
 * it is remembered, to be emptied for the tenant when the lease ends.
 */
void
craft_rent_note_box(
	CraftServer *self,
	gint         x,
	gint         y,
	gint         z
){
	Plot *p = plot_at(self, x, z);
	gint64 key = craft_block_key(x, y, z);
	gint at[3];

	if (p == NULL || p->state != PLOT_LET)
		return;
	at[0] = x;
	at[1] = y;
	at[2] = z;
	g_mutex_lock(&self->rent->lock);
	if (!g_hash_table_contains(p->boxes, &key))
		g_hash_table_insert(p->boxes, g_memdup2(&key, sizeof key), g_memdup2(at, sizeof at));
	g_mutex_unlock(&self->rent->lock);
}

/**
 * craft_rent_note_vehicle: (skip)
 * @self: the server
 * @who: a player who opened its cargo or got out of it
 * @uid: the vehicle's lasting id
 * @x: where it stands
 * @z: where it stands
 *
 * Region threads: used here by the tenant or a guest, so what is in it
 * when the lease ends is theirs.  Nobody else's vehicle is ever emptied.
 */
void
craft_rent_note_vehicle(
	CraftServer *self,
	const gchar *who,
	guint64      uid,
	gdouble      x,
	gdouble      z
){
	Plot *p = plot_at(self, (gint)floor(x), (gint)floor(z));
	const gchar *was;

	if (p == NULL || p->state != PLOT_LET || uid == 0 ||
	    craft_rent_rights(self, who, (gint)floor(x), (gint)floor(z)) != CRAFT_RENT_YES)
		return;
	g_mutex_lock(&self->rent->lock);
	was = g_hash_table_lookup(p->wheels, &uid);
	/* what the tenant used stays the tenant's, whoever gets in after them */
	if (was != NULL ? (g_ascii_strcasecmp(was, p->tenant) != 0 || g_ascii_strcasecmp(who, p->tenant) == 0) :
	    g_hash_table_size(p->wheels) < MAX_WHEELS)
		g_hash_table_replace(p->wheels, g_memdup2(&uid, sizeof uid), g_strdup(who));
	g_mutex_unlock(&self->rent->lock);
}

/**
 * craft_rent_claim_let: (skip)
 * @self: the server
 * @claim: a claim's number
 *
 * Returns: whether someone rents a part of it: its owner may not be rid
 *   of it (and of them) before the days they paid for are used up
 */
gboolean
craft_rent_claim_let(
	CraftServer *self,
	guint        claim
){
	guint i;

	for (i = 0; self->rent != NULL && i < self->rent->plots->len; i++)
	{
		const Plot *p = g_ptr_array_index(self->rent->plots, i);

		if (p->claim == claim && p->state != PLOT_FREE)
			return TRUE;
	}
	return FALSE;
}

/* ── a lease's end ───────────────────────────────────────────────────── */

/* what days past the due one cost, as far as there is grace */
static gint64
late_rent(
	CraftServer *self,
	const Plot  *p
){
	gint64 late = CLAMP(craft_jobs_clock(self) - p->due, (gint64)0, (gint64)GRACE * DAY);

	return p->price * late / ((gint64)p->days * DAY);
}

/* everything in @inv goes to the tenant's storage */
static void
empty_inventory(
	CraftServer    *self,
	const Plot     *p,
	CraftInventory *inv
){
	guint i;

	for (i = 0; inv != NULL && i < craft_inventory_get_size(inv); i++)
	{
		CraftItemStack st = *craft_inventory_get(inv, i);

		if (craft_item_stack_is_empty(&st))
			continue;
		craft_inventory_set(inv, i, NULL);
		craft_storage_add(self, p->tenant, &st);
	}
}

/* a container's things go to the tenant's storage */
static void
empty_box(
	CraftServer      *self,
	const Plot       *p,
	CraftBlockEntity *be
){
	empty_inventory(self, p, craft_block_entity_get_inventory(be));
	empty_inventory(self, p, craft_economy_vending_stock(be));
	craft_block_entity_changed(be);
}

/**
 * craft_rent_region_tick: (skip)
 * @self: the server
 * @region: a region
 *
 * The region's thread: empties the containers of sealed places in its
 * loaded chunks.  (Vehicles were emptied when the lease ended.)
 */
void
craft_rent_region_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	CraftRent *r = self->rent;
	guint i;

	if (r == NULL || r->sealed == 0)
		return;
	for (i = 0; i < r->plots->len; i++)
	{
		Plot *p = g_ptr_array_index(r->plots, i);
		GHashTableIter iter;
		gpointer v;

		if (p->state != PLOT_SEALED)
			continue;
		/* those in chunks that are here: emptied, and done with (this
		 * lock is taken before the board's) */
		g_mutex_lock(&r->lock);
		g_hash_table_iter_init(&iter, p->boxes);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			const gint *at = v;

			if (lrg_voxel_world_has_chunk(region->world, at[0] >> CRAFT_CHUNK_SHIFT, at[1] >> CRAFT_CHUNK_SHIFT,
			                              at[2] >> CRAFT_CHUNK_SHIFT))
			{
				CraftBlockEntity *be = craft_region_block_entity_at(region, at[0], at[1], at[2]);

				if (be != NULL)
					empty_box(self, p, be);
				g_hash_table_iter_remove(&iter);
			}
		}
		g_mutex_unlock(&r->lock);
	}
}

/*
 * Ends a lease: @owes of the deposit goes to the landlord, the rest back
 * to the tenant; the place is sealed until it is emptied.
 */
static void
end_lease(
	CraftServer *self,
	Plot        *p,
	gint64       owes,
	const gchar *why
){
	const gchar *landlord = landlord_of(self, p);
	GHashTableIter iter;
	gpointer uid;
	gpointer user;

	/* the regions rest: vehicles used here are emptied at once, loaded or
	 * not, for whoever used them (those that have left keep their load) */
	g_hash_table_iter_init(&iter, p->wheels);
	while (g_hash_table_iter_next(&iter, &uid, &user))
		craft_vehicles_empty_for(self, *(guint64 *)uid, user, p->x0, p->z0, p->x1, p->z1);
	g_hash_table_remove_all(p->wheels);
	owes = CLAMP(owes, 0, p->deposit);
	g_mutex_lock(&self->rent->lock);
	p->state = PLOT_SEALED;
	self->rent->sealed++;
	p->ending = FALSE;
	p->late = FALSE;
	g_ptr_array_set_size(p->guests, 0);
	g_mutex_unlock(&self->rent->lock);
	craft_held_pay(self, landlord != NULL ? landlord : "@bank", owes, "late rent");
	craft_held_pay(self, p->tenant, p->deposit - owes, "deposit back");
	tell(self, p->tenant, "Your lease of %s is over (%s). What was in its containers will wait at a job board: /job collect.",
	     p->name, why);
	tell(self, landlord, "The lease of %s is over (%s).", p->name, why);
	craft_claims_audit(self, "lease of plot %u (%s) by %s ended: %s", p->id, p->name, p->tenant, why);
}

/**
 * craft_rent_second: (skip)
 * @self: the server
 *
 * The global tick, once a second: rents due, late and unpaid, leases
 * over, places emptied, claims gone.
 */
void
craft_rent_second(
	CraftServer *self
){
	CraftRent *r = self->rent;
	gint64 clock = craft_jobs_clock(self);
	guint i;

	for (i = r->plots->len; i-- > 0;)
	{
		Plot *p = g_ptr_array_index(r->plots, i);
		const CraftClaim *c = (p->claim != 0 && self->claims != NULL) ? craft_claim_set_find(self->claims, p->claim) : NULL;
		gboolean gone = p->claim != 0 && (c == NULL || p->x0 < c->x0 || p->x1 > c->x1 || p->z0 < c->z0 || p->z1 > c->z1);
		const gchar *landlord = (c != NULL) ? c->owner : NULL;

		if (p->state == PLOT_LET)
		{
			/* many came and went: those that are not here now are forgotten */
			if (g_hash_table_size(p->wheels) > MAX_WHEELS / 2)
			{
				GHashTableIter iter;
				gpointer uid;

				g_hash_table_iter_init(&iter, p->wheels);
				while (g_hash_table_iter_next(&iter, &uid, NULL))
					if (!craft_vehicles_empty_for(self, *(guint64 *)uid, NULL, p->x0, p->z0, p->x1, p->z1))
						g_hash_table_iter_remove(&iter);
			}
			if (gone)
				end_lease(self, p, late_rent(self, p), "the claim is gone");
			else if (clock >= p->due && p->ending)
				end_lease(self, p, late_rent(self, p), "notice was given");
			else if (clock >= p->due && craft_economy_transfer(self, p->tenant, CRAFT_ECONOMY_HELD, p->price, "rent", NULL))
			{
				craft_held_pay(self, landlord != NULL ? landlord : "@bank", p->price, "rent");
				p->due += (gint64)p->days * DAY;
				p->late = FALSE;
			}
			else if (clock >= p->due + GRACE * DAY)
				end_lease(self, p, late_rent(self, p), "the rent was not paid");
			else if (clock >= p->due && !p->late)
			{
				p->late = TRUE;
				tell(self, p->tenant, "The rent of %s (%" G_GINT64_FORMAT " coins) is due and your account cannot pay it: "
				     "you have %d game days.", p->name, p->price, GRACE);
				tell(self, landlord, "%s is late with the rent of %s.", p->tenant, p->name);
			}
		}
		else if (p->state == PLOT_SEALED)
		{
			guint left;

			g_mutex_lock(&r->lock);
			left = g_hash_table_size(p->boxes);
			if (left == 0)
			{
				p->state = PLOT_FREE;
				r->sealed--;
				g_clear_pointer(&p->tenant, g_free);
				/* a town's building goes back to the town */
				if (gone || p->claim == 0)
				{
					g_ptr_array_remove_index(r->plots, i);
					reindex(r);
				}
			}
			g_mutex_unlock(&r->lock);
		}
		else if (gone)
		{
			g_mutex_lock(&r->lock);
			g_ptr_array_remove_index(r->plots, i);
			reindex(r);
			g_mutex_unlock(&r->lock);
		}
	}
}

/* ── the command ─────────────────────────────────────────────────────── */

static gboolean
number(
	const gchar *text,
	gint64       least,
	gint64       most,
	gint64      *out
){
	return text != NULL && g_ascii_string_to_signed(text, 10, least, most, out, NULL);
}

static void
describe(
	CraftServer  *self,
	CraftSession *to,
	const Plot   *p
){
	const gchar *landlord = landlord_of(self, p);
	GHashTableIter iter;
	gpointer v;

	say(self, to, "#%u %s of %s: %d %d to %d %d, %" G_GINT64_FORMAT " coins every %u days, deposit %" G_GINT64_FORMAT ", %s%s%s",
	    p->id, p->name, landlord != NULL ? landlord : (p->claim != 0) ? "the server" : "the town", p->x0, p->z0, p->x1, p->z1,
	    p->price, p->days, p->deposit, state_names[p->state], p->state == PLOT_LET ? " to " : "", p->state == PLOT_LET ? p->tenant : "");
	/* sealed for long: whoever goes near what is left is rid of it */
	g_mutex_lock(&self->rent->lock);
	g_hash_table_iter_init(&iter, p->boxes);
	if (p->state == PLOT_SEALED && g_hash_table_iter_next(&iter, NULL, &v))
		say(self, to, "  to be emptied when someone comes near: %d %d %d", ((gint *)v)[0], ((gint *)v)[1], ((gint *)v)[2]);
	g_mutex_unlock(&self->rent->lock);
}

/* the landlord's: a part of their claim between the two corners marked */
static void
offer(
	CraftServer  *self,
	CraftSession *from,
	gboolean      op,
	gint          argc,
	gchar       **argv
){
	CraftRent *r = self->rent;
	gint64 cap = craft_config_get_int(self->config, "server.economy.transfer_cap");
	gint64 price;
	gint64 days;
	gint64 deposit;
	const CraftClaim *c;
	Plot *p;
	GString *name;
	guint offered = 0;
	guint k;
	gint i;

	if (argc < 3 || !number(argv[0], 1, cap > 0 ? cap : 1000000000, &price) || !number(argv[1], 1, 60, &days) ||
	    !number(argv[2], 0, cap > 0 ? cap : 1000000000, &deposit))
	{
		say(self, from, "rent: mark two corners (/rent corner, standing on each), then /rent offer PRICE DAYS DEPOSIT [NAME]");
		return;
	}
	if (from->rent_corners < 2)
	{
		say(self, from, "rent: stand on one corner and /rent corner, then on the other");
		return;
	}
	c = (self->claims_enabled && self->claims != NULL) ? craft_claim_set_at(self->claims, from->rent_corner[0][0], from->rent_corner[0][1]) : NULL;
	if (c == NULL || c != craft_claim_set_at(self->claims, from->rent_corner[1][0], from->rent_corner[1][1]))
	{
		say(self, from, "rent: both corners must be in one claim of yours");
		return;
	}
	if (!(c->owner != NULL ? g_ascii_strcasecmp(c->owner, from->name) == 0 : op))
	{
		say(self, from, "rent: only its owner may rent out a part of claim #%u", c->id);
		return;
	}
	if (r->plots->len >= MAX_PLOTS || craft_rent_area_let(self, from->rent_corner[0][0], from->rent_corner[0][1],
	                                                       from->rent_corner[1][0], from->rent_corner[1][1], TRUE))
	{
		say(self, from, r->plots->len >= MAX_PLOTS ? "rent: this world has as many as it can hold" : "rent: that overlaps another place to rent");
		return;
	}
	if ((gint64)(ABS(from->rent_corner[0][0] - from->rent_corner[1][0]) + 1) * (ABS(from->rent_corner[0][1] - from->rent_corner[1][1]) + 1) < LEAST_AREA ||
	    ABS(from->rent_corner[0][0] - from->rent_corner[1][0]) + 1 < LEAST_SIDE ||
	    ABS(from->rent_corner[0][1] - from->rent_corner[1][1]) + 1 < LEAST_SIDE ||
	    ABS(from->rent_corner[0][0] - from->rent_corner[1][0]) >= MOST_SIDE ||
	    ABS(from->rent_corner[0][1] - from->rent_corner[1][1]) >= MOST_SIDE)
	{
		say(self, from, "rent: a place is %d to %d blocks each way, and more than one", LEAST_SIDE, MOST_SIDE);
		return;
	}
	for (k = 0; k < r->plots->len; k++)
		offered += (g_strcmp0(landlord_of(self, g_ptr_array_index(r->plots, k)), c->owner) == 0 &&
		            ((Plot *)g_ptr_array_index(r->plots, k))->claim != 0);
	if (offered >= MAX_OFFERED && !op)
	{
		say(self, from, "rent: you have %u places to rent already", offered);
		return;
	}
	name = g_string_new(NULL);
	for (i = 3; i < argc; i++)
	{
		const gchar *ch;

		if (i > 3)
			g_string_append_c(name, ' ');
		for (ch = argv[i]; *ch != '\0' && name->len < 32; ch++)
			if (g_ascii_isprint(*ch) && *ch != '"' && *ch != '\\')
				g_string_append_c(name, *ch);
	}
	p = plot_new();
	p->id = r->next_id++;
	p->claim = c->id;
	if (name->len == 0)
		g_string_printf(name, "plot %u", p->id);
	p->name = g_string_free(name, FALSE);
	p->x0 = MIN(from->rent_corner[0][0], from->rent_corner[1][0]);
	p->x1 = MAX(from->rent_corner[0][0], from->rent_corner[1][0]);
	p->z0 = MIN(from->rent_corner[0][1], from->rent_corner[1][1]);
	p->z1 = MAX(from->rent_corner[0][1], from->rent_corner[1][1]);
	p->price = price;
	p->days = (guint)days;
	p->deposit = deposit;
	from->rent_corners = 0;
	g_mutex_lock(&r->lock);
	g_ptr_array_add(r->plots, p);
	reindex(r);
	g_mutex_unlock(&r->lock);
	say(self, from, "To rent: #%u %s. Take your own things out: what is in its containers when a lease ends is the tenant's.", p->id, p->name);
	craft_claims_audit(self, "%s offered plot %u in claim %u for %" G_GINT64_FORMAT, from->name, p->id, p->claim, price);
}

/* pays the deposit and the first rent, or takes nothing */
static void
take(
	CraftServer  *self,
	CraftSession *from,
	Plot         *p
){
	CraftRent *r = self->rent;
	const gchar *landlord = landlord_of(self, p);
	guint mine = 0;
	guint i;
	g_autofree gchar *why = NULL;

	for (i = 0; i < r->plots->len; i++)
		mine += is_tenant(g_ptr_array_index(r->plots, i), from->name);
	if (p->state != PLOT_FREE)
		say(self, from, p->state == PLOT_LET ? "rent: someone has it" : "rent: the last tenant's things are still being moved out");
	else if (landlord != NULL && g_ascii_strcasecmp(landlord, from->name) == 0)
		say(self, from, "rent: it is your own");
	else if (mine >= MAX_RENTED)
		say(self, from, "rent: you rent %u places already", mine);
	/* one payment for both, so there is no half of it */
	else if (!craft_economy_transfer(self, from->name, CRAFT_ECONOMY_HELD, p->price + p->deposit, "deposit and first rent", &why))
		say(self, from, "rent: %s", why);
	else
	{
		craft_held_pay(self, landlord != NULL ? landlord : "@bank", p->price, "rent");
		g_mutex_lock(&r->lock);
		p->tenant = g_strdup(from->name);
		p->state = PLOT_LET;
		p->due = craft_jobs_clock(self) + (gint64)p->days * DAY;
		p->late = FALSE;
		p->ending = FALSE;
		g_hash_table_remove_all(p->boxes);
		g_hash_table_remove_all(p->wheels);
		g_mutex_unlock(&r->lock);
		say(self, from, "%s is yours for %u game days, then %" G_GINT64_FORMAT " coins from your account each time.", p->name, p->days, p->price);
		tell(self, landlord, "%s rented %s.", from->name, p->name);
		craft_claims_audit(self, "%s rented plot %u (%s)", from->name, p->id, p->name);
	}
}

/* the empty town building the player stands in, made a plot (or the one it is) */
static Plot *
town_plot(
	CraftServer  *self,
	CraftSession *from
){
	CraftRent *r = self->rent;
	gint x = (gint)floor(from->pos[0]);
	gint z = (gint)floor(from->pos[2]);
	gint box[4];
	gint floors;
	gint64 area;
	Plot *p = plot_at(self, x, z);
	g_autofree gchar *name = NULL;

	if (p != NULL)
		return p;
	if (r->plots->len >= MAX_PLOTS || !craft_residents_vacant(self, x, z, box, &floors, &name) ||
	    craft_rent_area_let(self, box[0], box[1], box[2], box[3], TRUE) ||
	    (self->claims != NULL && craft_claim_set_overlaps(self->claims, box[0], box[1], box[2], box[3], 0) != NULL))
		return NULL;
	area = (gint64)(box[2] - box[0] + 1) * (box[3] - box[1] + 1) * MAX(floors, 1);
	p = plot_new();
	p->id = r->next_id++;
	p->name = g_steal_pointer(&name);
	p->x0 = box[0];
	p->z0 = box[1];
	p->x1 = box[2];
	p->z1 = box[3];
	p->price = MAX(area / 8, (gint64)5);
	p->days = TOWN_DAYS;
	p->deposit = p->price * 2;
	return p;
}

/**
 * craft_rent_command: (skip)
 * @self: the server
 * @from: (nullable): who typed it (%NULL: the console)
 * @op: whether they are an operator
 * @argc: words after "rent"
 * @argv: the words
 *
 * The global tick: /rent.
 */
void
craft_rent_command(
	CraftServer   *self,
	CraftSession  *from,
	gboolean       op,
	gint           argc,
	gchar        **argv
){
	CraftRent *r = self->rent;
	const gchar *sub = (argc > 0) ? argv[0] : "list";
	const gchar *landlord;
	Plot *p = NULL;
	gboolean mine;
	gint64 id;
	guint i;

	if (from != NULL)
		from->board_dirty = TRUE;
	if (g_strcmp0(sub, "list") == 0)
	{
		for (i = 0; i < r->plots->len; i++)
			describe(self, from, g_ptr_array_index(r->plots, i));
		if (r->plots->len == 0)
			say(self, from, "rent: nothing is to rent (in a town's empty building: /rent here)");
		return;
	}
	if (from != NULL && (g_strcmp0(sub, "corner") == 0 || g_strcmp0(sub, "offer") == 0 || g_strcmp0(sub, "here") == 0))
	{
		if (sub[0] == 'c')
		{
			/* the newest two count */
			memcpy(from->rent_corner[0], from->rent_corner[1], sizeof from->rent_corner[0]);
			from->rent_corner[1][0] = (gint)floor(from->pos[0]);
			from->rent_corner[1][1] = (gint)floor(from->pos[2]);
			from->rent_corners = MIN(from->rent_corners + 1, 2u);
			say(self, from, from->rent_corners < 2 ? "rent: one corner; now stand on the other" :
			    "rent: two corners: /rent offer PRICE DAYS DEPOSIT [NAME]");
		}
		else if (sub[0] == 'o')
			offer(self, from, op, argc - 1, argv + 1);
		else
		{
			p = town_plot(self, from);
			if (p == NULL)
				say(self, from, "rent: nothing to rent where you stand");
			else if (argc >= 2 && g_strcmp0(argv[1], "take") == 0 && !from->dead)
			{
				gboolean added = g_ptr_array_find(r->plots, p, NULL);

				if (!added)
				{
					g_mutex_lock(&r->lock);
					g_ptr_array_add(r->plots, p);
					reindex(r);
					g_mutex_unlock(&r->lock);
				}
				take(self, from, p);
				if (!added && p->state == PLOT_FREE)
				{
					g_mutex_lock(&r->lock);
					g_ptr_array_remove(r->plots, p);
					reindex(r);
					g_mutex_unlock(&r->lock);
				}
			}
			else
			{
				describe(self, from, p);
				if (p->state == PLOT_FREE)
					say(self, from, "rent: /rent here take");
				/* only looked at: not kept */
				if (!g_ptr_array_find(r->plots, p, NULL))
					plot_free(p);
			}
		}
		return;
	}
	if (argc >= 2 && number(argv[1][0] == '@' ? argv[1] + 1 : argv[1], 1, G_MAXUINT32, &id))
		for (i = 0; i < r->plots->len; i++)
			if (((Plot *)g_ptr_array_index(r->plots, i))->id == (guint)id)
				p = g_ptr_array_index(r->plots, i);
	if (p == NULL)
	{
		say(self, from, "rent: list, corner, offer, here; take, leave, guest, unguest, end or withdraw and a place's number");
		return;
	}
	landlord = landlord_of(self, p);
	mine = (from != NULL && landlord != NULL && g_ascii_strcasecmp(landlord, from->name) == 0) || (op && landlord == NULL);
	if (g_strcmp0(sub, "take") == 0 && from != NULL && !from->dead)
		take(self, from, p);
	else if (g_strcmp0(sub, "leave") == 0 && from != NULL)
	{
		if (!is_tenant(p, from->name))
			say(self, from, "rent: you do not rent #%u", p->id);
		else
			end_lease(self, p, late_rent(self, p), "the tenant left");
	}
	else if ((g_strcmp0(sub, "guest") == 0 || g_strcmp0(sub, "unguest") == 0) && from != NULL && argc >= 3)
	{
		if (!is_tenant(p, from->name))
			say(self, from, "rent: you do not rent #%u", p->id);
		else if (!craft_claim_name_is_valid(argv[2]))
			say(self, from, "rent: no such name");
		else
		{
			g_mutex_lock(&r->lock);
			for (i = p->guests->len; i-- > 0;)
				if (g_ascii_strcasecmp(g_ptr_array_index(p->guests, i), argv[2]) == 0)
					g_ptr_array_remove_index(p->guests, i);
			if (sub[0] == 'g' && p->guests->len < MAX_GUESTS)
				g_ptr_array_add(p->guests, g_strdup(argv[2]));
			g_mutex_unlock(&r->lock);
			say(self, from, "rent: %s %s build and use things in %s", argv[2], sub[0] == 'g' ? "may" : "may no longer", p->name);
		}
	}
	else if (g_strcmp0(sub, "end") == 0)
	{
		if (!mine)
			say(self, from, "rent: #%u is not yours to end", p->id);
		else if (p->state != PLOT_LET)
			say(self, from, "rent: nobody rents #%u", p->id);
		else
		{
			p->ending = TRUE;
			tell(self, p->tenant, "Your lease of %s will not go on: it ends when the days you paid for do.", p->name);
			say(self, from, "rent: the lease of #%u ends when its paid days do", p->id);
		}
	}
	else if (g_strcmp0(sub, "withdraw") == 0)
	{
		if (!mine && !op)
			say(self, from, "rent: #%u is not yours", p->id);
		else if (p->state != PLOT_FREE)
			say(self, from, "rent: #%u is let: /rent end first", p->id);
		else
		{
			say(self, from, "rent: #%u is no longer to rent", p->id);
			g_mutex_lock(&r->lock);
			g_ptr_array_remove(r->plots, p);
			reindex(r);
			g_mutex_unlock(&r->lock);
		}
	}
	else
		describe(self, from, p);
}

/* ── what the client and the portal see ──────────────────────────────── */

/**
 * craft_rent_describe: (skip)
 * @self: the server
 * @s: a player
 *
 * Returns: (transfer floating): the places to rent, as BOARD has them:
 *   id, name, landlord, tenant, state, price, days, deposit, seconds until
 *   the rent is due, where
 */
GVariant *
craft_rent_describe(
	CraftServer  *self,
	CraftSession *s
){
	CraftRent *r = self->rent;
	GVariantBuilder b;
	guint i;

	(void)s;
	g_variant_builder_init(&b, G_VARIANT_TYPE("a(ussssxuxxs)"));
	for (i = 0; i < r->plots->len; i++)
	{
		const Plot *p = g_ptr_array_index(r->plots, i);
		const gchar *landlord = landlord_of(self, p);
		g_autofree gchar *where = g_strdup_printf("%d %d, %dx%d", (p->x0 + p->x1) / 2, (p->z0 + p->z1) / 2, p->x1 - p->x0 + 1,
		                                          p->z1 - p->z0 + 1);

		g_variant_builder_add(&b, "(ussssxuxxs)", p->id, p->name, landlord != NULL ? landlord : (p->claim != 0) ? "the server" : "the town",
		                      p->tenant != NULL ? p->tenant : "", p->ending ? "ending" : p->late ? "late" : state_names[p->state],
		                      p->price, p->days, p->deposit,
		                      p->state == PLOT_LET ? MAX(p->due - craft_jobs_clock(self), (gint64)0) : (gint64)0, where);
	}
	return g_variant_builder_end(&b);
}

/**
 * craft_rent_html: (skip)
 * @self: the server
 *
 * Any thread (the portal).
 *
 * Returns: (transfer full): the places to rent as a table, everything
 *   escaped; who rents a place is not said
 */
gchar *
craft_rent_html(
	CraftServer *self
){
	CraftRent *r = self->rent;
	GString *out = g_string_new("<table class=\"table\"><tr><th>#</th><th>Place</th><th>Where</th><th>Rent</th><th>Deposit</th><th>State</th></tr>\n");
	guint i;

	g_mutex_lock(&r->lock);
	for (i = 0; i < r->plots->len; i++)
	{
		const Plot *p = g_ptr_array_index(r->plots, i);
		g_autofree gchar *row = g_markup_printf_escaped("<tr><td>%u</td><td>%s</td><td>%d %d</td><td>%" G_GINT64_FORMAT
		                                                " every %u days</td><td>%" G_GINT64_FORMAT "</td><td>%s</td></tr>\n", p->id,
		                                                p->name, (p->x0 + p->x1) / 2, (p->z0 + p->z1) / 2, p->price, p->days,
		                                                p->deposit, state_names[p->state]);

		g_string_append(out, row);
	}
	if (r->plots->len == 0)
		g_string_append(out, "<tr><td colspan=\"6\">Nothing is to rent.</td></tr>\n");
	g_mutex_unlock(&r->lock);
	g_string_append(out, "</table>\n");
	return g_string_free(out, FALSE);
}

/* ── saving ──────────────────────────────────────────────────────────── */

/**
 * craft_rent_save: (skip)
 * @self: the server
 * @out: economy.yaml so far
 *
 * The global phase: adds the places to rent and their leases.
 */
void
craft_rent_save(
	CraftServer *self,
	GString     *out
){
	CraftRent *r = self->rent;
	GHashTableIter iter;
	gpointer key;
	gpointer v;
	guint i;
	guint k;

	g_mutex_lock(&r->lock);
	g_string_append_printf(out, "next-plot: %u\nplots:\n", r->next_id);
	for (i = 0; i < r->plots->len; i++)
	{
		const Plot *p = g_ptr_array_index(r->plots, i);

		/* names hold no quotes or backslashes (offer(), the generator's) */
		g_string_append_printf(out, "  - id: %u\n    claim: %u\n    state: %s\n    name: \"%s\"\n    area: [%d, %d, %d, %d]\n"
		                       "    price: %" G_GINT64_FORMAT "\n    days: %u\n    deposit: %" G_GINT64_FORMAT "\n    due: %"
		                       G_GINT64_FORMAT "\n    ending: %s\n", p->id, p->claim, state_names[p->state], p->name, p->x0, p->z0,
		                       p->x1, p->z1, p->price, p->days, p->deposit, p->due, p->ending ? "true" : "false");
		if (p->tenant != NULL)
			g_string_append_printf(out, "    tenant: \"%s\"\n", p->tenant);
		g_string_append(out, "    guests: [");
		for (k = 0; k < p->guests->len; k++)
			g_string_append_printf(out, "%s\"%s\"", k > 0 ? ", " : "", (const gchar *)g_ptr_array_index(p->guests, k));
		g_string_append(out, "]\n    boxes: [");
		k = 0;
		g_hash_table_iter_init(&iter, p->boxes);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			const gint *at = v;

			g_string_append_printf(out, "%s%d, %d, %d", k++ > 0 ? ", " : "", at[0], at[1], at[2]);
		}
		g_string_append(out, "]\n    vehicles: [");
		k = 0;
		g_hash_table_iter_init(&iter, p->wheels);
		while (g_hash_table_iter_next(&iter, &key, &v))
			g_string_append_printf(out, "%s\"%" G_GUINT64_FORMAT " %s\"", k++ > 0 ? ", " : "", *(guint64 *)key, (const gchar *)v);
		g_string_append(out, "]\n");
	}
	g_mutex_unlock(&r->lock);
}

/**
 * craft_rent_load: (skip)
 * @self: the server
 * @top: economy.yaml
 *
 * Starting: the places to rent as they were.  Of two that overlap, or one
 * that makes no sense, the deposit goes back to the tenant.
 */
void
craft_rent_load(
	CraftServer *self,
	YamlMapping *top
){
	CraftRent *r = self->rent;
	YamlSequence *q = yaml_mapping_get_sequence_member(top, "plots");
	guint i;
	guint k;

	r->next_id = (guint)CLAMP(yaml_mapping_get_int_member(top, "next-plot"), 1, (gint64)G_MAXUINT32 - 1);
	for (i = 0; q != NULL && i < yaml_sequence_get_length(q) && r->plots->len < MAX_PLOTS; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(q, i);
		YamlSequence *area = (m != NULL) ? yaml_mapping_get_sequence_member(m, "area") : NULL;
		YamlSequence *list;
		const gchar *state;
		const gchar *name;
		const gchar *tenant;
		Plot *p;

		if (m == NULL)
			continue;
		state = yaml_mapping_get_string_member(m, "state");
		name = yaml_mapping_get_string_member(m, "name");
		tenant = yaml_mapping_has_member(m, "tenant") ? yaml_mapping_get_string_member(m, "tenant") : NULL;
		p = plot_new();
		p->id = (guint)CLAMP(yaml_mapping_get_int_member(m, "id"), 0, (gint64)G_MAXUINT32 - 1);
		p->claim = (guint)CLAMP(yaml_mapping_get_int_member(m, "claim"), 0, (gint64)G_MAXUINT32);
		for (k = 0; k < N_STATES && g_strcmp0(state, state_names[k]) != 0; k++)
			;
		p->state = (PlotState)k;
		p->name = g_strdelimit(g_strndup(name != NULL ? name : "a place", 48), "\"\\\n", ' ');
		if (area != NULL && yaml_sequence_get_length(area) == 4)
		{
			p->x0 = (gint)CLAMP(yaml_sequence_get_int_element(area, 0), -2000000, 2000000);
			p->z0 = (gint)CLAMP(yaml_sequence_get_int_element(area, 1), -2000000, 2000000);
			p->x1 = (gint)CLAMP(yaml_sequence_get_int_element(area, 2), -2000000, 2000000);
			p->z1 = (gint)CLAMP(yaml_sequence_get_int_element(area, 3), -2000000, 2000000);
		}
		p->price = CLAMP(yaml_mapping_get_int_member(m, "price"), 1, 1000000000);
		p->days = (guint)CLAMP(yaml_mapping_get_int_member(m, "days"), 1, 60);
		p->deposit = CLAMP(yaml_mapping_get_int_member(m, "deposit"), 0, 1000000000);
		p->due = MAX(yaml_mapping_get_int_member(m, "due"), (gint64)0);
		p->ending = yaml_mapping_get_boolean_member(m, "ending");
		p->tenant = (tenant != NULL && craft_claim_name_is_valid(tenant)) ? g_strdup(tenant) : NULL;
		list = yaml_mapping_get_sequence_member(m, "guests");
		for (k = 0; list != NULL && k < yaml_sequence_get_length(list) && k < MAX_GUESTS; k++)
			if (craft_claim_name_is_valid(yaml_sequence_get_string_element(list, k)))
				g_ptr_array_add(p->guests, g_strdup(yaml_sequence_get_string_element(list, k)));
		if (p->state >= N_STATES || p->id == 0 || area == NULL || p->x1 < p->x0 || p->z1 < p->z0 ||
		    p->x1 - p->x0 >= MOST_SIDE || p->z1 - p->z0 >= MOST_SIDE ||
		    (p->state != PLOT_FREE) != (p->tenant != NULL) || craft_rent_area_let(self, p->x0, p->z0, p->x1, p->z1, TRUE))
		{
			g_message("librecraft: economy.yaml: place to rent %u makes no sense and was left out", p->id);
			if (p->state == PLOT_LET && p->tenant != NULL)
				craft_held_pay(self, p->tenant, p->deposit, "deposit back");
			plot_free(p);
			continue;
		}
		list = yaml_mapping_get_sequence_member(m, "boxes");
		for (k = 0; list != NULL && k + 2 < yaml_sequence_get_length(list); k += 3)
		{
			gint at[3];
			gint64 key;

			at[0] = (gint)CLAMP(yaml_sequence_get_int_element(list, k), p->x0, p->x1);
			at[1] = (gint)CLAMP(yaml_sequence_get_int_element(list, k + 1), -4096, 4096);
			at[2] = (gint)CLAMP(yaml_sequence_get_int_element(list, k + 2), p->z0, p->z1);
			key = craft_block_key(at[0], at[1], at[2]);
			g_hash_table_replace(p->boxes, g_memdup2(&key, sizeof key), g_memdup2(at, sizeof at));
		}
		list = yaml_mapping_get_sequence_member(m, "vehicles");
		for (k = 0; list != NULL && k < yaml_sequence_get_length(list) && k < MAX_WHEELS; k++)
		{
			const gchar *text = yaml_sequence_get_string_element(list, k);
			gchar *end = NULL;
			guint64 uid = (text != NULL) ? g_ascii_strtoull(text, &end, 10) : 0;

			if (uid != 0 && *end == ' ' && craft_claim_name_is_valid(end + 1))
				g_hash_table_replace(p->wheels, g_memdup2(&uid, sizeof uid), g_strdup(end + 1));
		}
		r->sealed += (p->state == PLOT_SEALED);
		r->next_id = MAX(r->next_id, p->id + 1);
		g_ptr_array_add(r->plots, p);
	}
	reindex(r);
}

/**
 * craft_rent_init: (skip)
 * @self: the server
 */
void
craft_rent_init(
	CraftServer *self
){
	CraftRent *r = g_new0(CraftRent, 1);

	g_mutex_init(&r->lock);
	r->plots = g_ptr_array_new_with_free_func(plot_free);
	r->cells = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
	r->next_id = 1;
	self->rent = r;
}

/**
 * craft_rent_free: (skip)
 * @self: the server
 */
void
craft_rent_free(
	CraftServer *self
){
	CraftRent *r = self->rent;

	if (r == NULL)
		return;
	g_hash_table_unref(r->cells);
	g_ptr_array_unref(r->plots);
	g_mutex_clear(&r->lock);
	g_free(r);
	self->rent = NULL;
}
