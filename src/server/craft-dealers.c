/* craft-dealers.c - who takes only librecoin (0.91)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * data/dealers.yaml says who there is.  Where one stands and what they have
 * is worked out from the world's seed and the days: every server agrees with
 * itself after a restart, and nothing about it needs saving but what was
 * sold.  A dealer is somebody to walk up to (CraftLibreDealer) who is there
 * only while a player is near; the trade window is a stall's.
 *
 * What is bought is paid from the account at once and waits at a drop for
 * its buyer, however long: they get it by walking there.
 *
 * Threads: one lock.  Windows and drops are looked at on region threads.
 * Under it only the economy's lock is taken.
 *
 * Saved in economy.yaml with the ledger, in one write.
 */
#include "craft-server-private.h"
#include "craft-economy.h"
#include "craft-trade.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

#define MAX_DEALERS  (16u)
#define MAX_GOODS    (64u)
#define MAX_OFFERS   (9u)
#define MAX_DROPS    (20000u)
#define OWN_DROPS    (32u)       /* one player's, waiting */
#define DAY          (24000u)
#define COME_NEAR    (48.0)      /* a player this near: the dealer is there */
#define GO_AWAY      (128.0)     /* (and twice as near for who is hard to see) */
#define PICK_UP      (4.0)

typedef struct
{
	gchar   *name;      /* (owned) the item's */
	guint16  item;
	guint    count;
	gint64   price;
	guint    stock;
	guint    sold;      /* in the period below */
} Good;

typedef struct
{
	gchar          *id;
	gchar          *label;
	CraftDimension  world;
	gboolean        town;
	gdouble         ring[2];
	guint           stays;
	guint           offers;
	guint           known;
	Good            goods[MAX_GOODS];
	guint           n_goods;
	/* where and what, for one period */
	guint64         period;
	gboolean        ready;
	gint            at[2];
	guint           has[MAX_OFFERS];
	guint           n_has;
} Dealer;

typedef struct
{
	gchar *who;         /* (owned) lower case */
	gchar *name;        /* (owned) the item's */
	guint  count;
	gint   at[2];
} Drop;

struct _CraftDealers
{
	GMutex   lock;
	Dealer  *dealers;
	guint    n_dealers;
	gdouble  drop[2];   /* near, far */
	GArray  *drops;     /* (element-type Drop) */
};

static void
drop_clear(
	gpointer data
){
	g_free(((Drop *)data)->who);
	g_free(((Drop *)data)->name);
}

static void
dealers_free(
	CraftDealers *t
){
	guint i;
	guint k;

	for (i = 0; i < t->n_dealers; i++)
	{
		g_free(t->dealers[i].id);
		g_free(t->dealers[i].label);
		for (k = 0; k < t->dealers[i].n_goods; k++)
			g_free(t->dealers[i].goods[k].name);
	}
	g_free(t->dealers);
	g_array_unref(t->drops);
	g_mutex_clear(&t->lock);
	g_free(t);
}

static const gchar *
text_of(
	YamlMapping *m,
	const gchar *key
){
	return (m != NULL && yaml_mapping_has_member(m, key)) ? yaml_mapping_get_string_member(m, key) : NULL;
}

static gint64
whole(
	YamlMapping *m,
	const gchar *key,
	gint64       least,
	gint64       most,
	gint64       otherwise
){
	return (m != NULL && yaml_mapping_has_member(m, key)) ? CLAMP(yaml_mapping_get_int_member(m, key), least, most) : otherwise;
}

/* one entry of the file; FALSE with @why when it makes no sense */
static gboolean
parse(
	CraftServer  *self,
	YamlMapping  *m,
	Dealer       *d,
	gchar       **why
){
	const gchar *world = text_of(m, "world");
	const gchar *near = text_of(m, "near");
	YamlSequence *ring = (m != NULL && yaml_mapping_has_member(m, "ring")) ? yaml_mapping_get_sequence_member(m, "ring") : NULL;
	YamlSequence *goods = (m != NULL && yaml_mapping_has_member(m, "goods")) ? yaml_mapping_get_sequence_member(m, "goods") : NULL;
	guint i;

	d->id = g_strdup(text_of(m, "id"));
	d->label = g_strdup(text_of(m, "label"));
	if (d->id == NULL || *d->id == '\0' || strspn(d->id, "abcdefghijklmnopqrstuvwxyz0123456789_") != strlen(d->id) || d->label == NULL)
	{
		*why = g_strdup("needs an id (a-z, 0-9, _) and a label");
		return FALSE;
	}
	if (g_strcmp0(world, "overworld") == 0)
		d->world = CRAFT_DIMENSION_OVERWORLD;
	else if (g_strcmp0(world, "moon") == 0)
		d->world = CRAFT_DIMENSION_MOON;
	else if (g_strcmp0(world, "mars") == 0)
		d->world = CRAFT_DIMENSION_MARS;
	else
	{
		*why = g_strdup("world is overworld, moon or mars");
		return FALSE;
	}
	d->town = g_strcmp0(near, "town") == 0;
	if (ring == NULL || yaml_sequence_get_length(ring) != 2)
	{
		*why = g_strdup("ring needs two distances");
		return FALSE;
	}
	d->ring[0] = CLAMP(yaml_sequence_get_double_element(ring, 0), 0.0, 20000.0);
	d->ring[1] = CLAMP(yaml_sequence_get_double_element(ring, 1), d->ring[0], 20000.0);
	d->stays = (guint)whole(m, "stays", 1, 1000, 4);
	d->offers = (guint)whole(m, "offers", 1, MAX_OFFERS, 5);
	d->known = (guint)whole(m, "known", 1, 10000, 1);
	for (i = 0; goods != NULL && i < yaml_sequence_get_length(goods) && d->n_goods < MAX_GOODS; i++)
	{
		YamlMapping *g = yaml_sequence_get_mapping_element(goods, i);
		const gchar *name = text_of(g, "item");
		Good *good = &d->goods[d->n_goods];

		good->item = (name != NULL) ? craft_item_registry_lookup(self->items, name) : CRAFT_ITEM_NONE;
		if (good->item == CRAFT_ITEM_NONE)
		{
			*why = g_strdup_printf("sells the unknown item \"%s\"", name != NULL ? name : "");
			return FALSE;
		}
		good->name = g_strdup(name);
		good->count = (guint)whole(g, "count", 1, 64, 1);
		/* (a window's slot shows no more than 65 535) */
		good->price = whole(g, "price", 1, 65535, 1);
		good->stock = (guint)whole(g, "stock", 1, 999, 1);
		d->n_goods++;
	}
	if (d->n_goods == 0)
		*why = g_strdup("sells nothing");
	return d->n_goods > 0;
}

/**
 * craft_dealers_init: (skip)
 * @self: the server, its items and librecoin ready
 * @error: return location for a #GError
 *
 * Returns: %FALSE when data/dealers.yaml is broken; without it there are no
 *   dealers
 */
gboolean
craft_dealers_init(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "dealers.yaml", NULL);
	g_autoptr(YamlParser) parser = NULL;
	g_autofree gchar *why = NULL;
	CraftDealers *t;
	YamlNode *root;
	YamlMapping *top;
	YamlMapping *drop;
	YamlSequence *list;
	guint i;

	/* (without the file there are no dealers, but drops still wait) */
	parser = yaml_parser_new();
	if (g_file_test(path, G_FILE_TEST_EXISTS) && !yaml_parser_load_from_file(parser, path, error))
		return FALSE;
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	list = (top != NULL && yaml_mapping_has_member(top, "dealers")) ? yaml_mapping_get_sequence_member(top, "dealers") : NULL;
	drop = (top != NULL && yaml_mapping_has_member(top, "drop")) ? yaml_mapping_get_mapping_member(top, "drop") : NULL;
	t = g_new0(CraftDealers, 1);
	g_mutex_init(&t->lock);
	t->drops = g_array_new(FALSE, FALSE, sizeof(Drop));
	g_array_set_clear_func(t->drops, drop_clear);
	t->drop[0] = (gdouble)whole(drop, "near", 0, 5000, 60);
	t->drop[1] = MAX((gdouble)whole(drop, "far", 0, 5000, 160), t->drop[0]);
	t->dealers = g_new0(Dealer, MAX_DEALERS);
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && t->n_dealers < MAX_DEALERS; i++)
	{
		t->n_dealers++;
		if (!parse(self, yaml_sequence_get_mapping_element(list, i), &t->dealers[i], &why))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: dealer %u %s", path, i + 1, why);
			dealers_free(t);
			return FALSE;
		}
	}
	self->dealers = t;
	return TRUE;
}

/**
 * craft_dealers_free: (skip)
 * @self: the server, its regions stopped
 */
void
craft_dealers_free(
	CraftServer *self
){
	g_clear_pointer(&self->dealers, dealers_free);
}

/* ── where they are ──────────────────────────────────────────────────── */

static guint32
roll(
	CraftServer *self,
	const Dealer *d,
	guint64      period,
	guint32      salt
){
	guint32 h = (guint32)self->level->seed ^ (guint32)((guint64)self->level->seed >> 32) ^ g_str_hash(d->id) ^ (guint32)period * 2654435761u ^ salt * 40503u;

	h ^= h >> 16;
	h *= 0x7feb352du;
	h ^= h >> 15;
	h *= 0x846ca68bu;
	return h ^ (h >> 16);
}

/* a point between two distances of (x, z), inside the world's border */
static void
around(
	CraftServer   *self,
	guint32        h,
	gdouble        x,
	gdouble        z,
	const gdouble *ring,
	gint          *out
){
	gdouble a = (h % 6283u) / 1000.0;
	gdouble far_ = ring[0] + (ring[1] - ring[0]) * ((h >> 13) % 1000u) / 1000.0;

	/* (nearer and nearer to where one started, which is inside) */
	for (; far_ > 1.0 && !craft_dimension_in_border(self->level->border - 8, x + cos(a) * far_, z + sin(a) * far_); far_ *= 0.7)
		a += 1.0;
	out[0] = (gint)floor(x + cos(a) * far_);
	out[1] = (gint)floor(z + sin(a) * far_);
}

/* brings a dealer to today; under the lock */
static void
today(
	CraftServer *self,
	Dealer      *d
){
	static const gchar *const towns[] = { "metro", "town", "village", NULL };
	guint64 period = craft_server_get_level_time(self) / DAY / d->stays;
	gdouble x = self->level->spawn[0];
	gdouble z = self->level->spawn[2];
	gdouble town[3];
	guint order[MAX_GOODS];
	guint i;

	if (d->ready && d->period == period)
		return;
	if (d->ready)
		for (i = 0; i < d->n_goods; i++)
			d->goods[i].sold = 0;
	d->ready = TRUE;
	d->period = period;
	if (d->world == CRAFT_DIMENSION_MOON)
	{
		x = CRAFT_MOON_ORIGIN_X;
		z = 0.0;
	}
	else if (d->world == CRAFT_DIMENSION_MARS)
	{
		x = 0.0;
		z = CRAFT_MARS_ORIGIN_Z;
	}
	around(self, roll(self, d, period, 1), x, z, d->ring, d->at);
	if (d->town && craft_quests_nearest_place(self, d->at[0], d->at[1], towns, town))
	{
		d->at[0] = (gint)floor(town[0]);
		d->at[1] = (gint)floor(town[2]);
	}
	/* which goods: the first few of a shuffled list */
	for (i = 0; i < d->n_goods; i++)
		order[i] = i;
	for (i = d->n_goods; i > 1; i--)
	{
		guint k = roll(self, d, period, 100 + i) % i;
		guint was = order[i - 1];

		order[i - 1] = order[k];
		order[k] = was;
	}
	d->n_has = MIN(d->offers, d->n_goods);
	memcpy(d->has, order, d->n_has * sizeof(*order));
}

/* ── the one to walk up to ───────────────────────────────────────────── */

#define CRAFT_TYPE_LIBRE_DEALER (craft_libre_dealer_get_type())
G_DECLARE_FINAL_TYPE(CraftLibreDealer, craft_libre_dealer, CRAFT, LIBRE_DEALER, CraftTrader)

struct _CraftLibreDealer
{
	CraftTrader        parent_instance;
	guint              index;
	guint64            period;
	CraftBlockEntity  *stall;     /* (owned) (nullable): the window */
};

G_DEFINE_FINAL_TYPE(CraftLibreDealer, craft_libre_dealer, CRAFT_TYPE_TRADER)

/**
 * craft_dealers_is_one: (skip)
 * @entity: an entity
 *
 * Returns: whether they take librecoin (and have no contracts)
 */
gboolean
craft_dealers_is_one(
	CraftEntity *entity
){
	return CRAFT_IS_LIBRE_DEALER(entity);
}

/* stands and looks at whoever is near; goes when their time is up */
static void
craft_libre_dealer_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CraftLibreDealer *self = CRAFT_LIBRE_DEALER(entity);
	CraftDealers *t = ctx->server->dealers;
	gdouble pos[3];
	gdouble vel[3];
	gdouble target[3];
	guint player;

	craft_entity_get_position(entity, pos);
	craft_entity_get_velocity(entity, vel);
	if (craft_entity_get_age(entity) % 20 == 0)
	{
		gboolean gone = t == NULL || self->index >= t->n_dealers;

		if (!gone)
		{
			g_mutex_lock(&t->lock);
			today(ctx->server, &t->dealers[self->index]);
			gone = t->dealers[self->index].period != self->period;
			g_mutex_unlock(&t->lock);
		}
		if (gone || !craft_entity_tick_find_player(ctx, pos, GO_AWAY, &player, target))
		{
			craft_entity_remove(entity);
			return;
		}
	}
	if (craft_entity_tick_find_player(ctx, pos, 8.0, &player, target))
		craft_entity_set_yaw(entity, atan2(-(target[0] - pos[0]), -(target[2] - pos[2])) * 180.0 / G_PI);
	craft_entity_set_velocity(entity, 0.0, vel[1], 0.0);
	craft_entity_physics(entity, ctx, 32.0, 1.0);
}

static void
craft_libre_dealer_finalize(
	GObject *object
){
	g_clear_object(&CRAFT_LIBRE_DEALER(object)->stall);
	G_OBJECT_CLASS(craft_libre_dealer_parent_class)->finalize(object);
}

static void
craft_libre_dealer_class_init(
	CraftLibreDealerClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_libre_dealer_finalize;
	CRAFT_ENTITY_CLASS(klass)->kind = "trader_deep";
	CRAFT_ENTITY_CLASS(klass)->tick = craft_libre_dealer_tick;
}

static void
craft_libre_dealer_init(
	CraftLibreDealer *self
){
	(void)self;
}

/* the ground at (x, z) within a few dozen blocks of @y, or G_MININT */
static gint
ground(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	gint from = MIN(y + 48, self->level->max_y - 2);
	gint h;

	for (h = from; h > MAX(y - 64, self->level->min_y); h--)
	{
		if (!lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, h >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT))
			continue;
		if (lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(region->world, x, h, z)))
			return h + 1;
	}
	return G_MININT;
}

/* gives a player what waits for them here; the region's thread, no lock */
static void
collect(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftDealers *t = self->dealers;
	g_autofree gchar *who = g_utf8_strdown(s->name, -1);
	guint i;

	for (;;)
	{
		guint16 item = CRAFT_ITEM_NONE;
		guint count = 0;
		g_autofree gchar *line = NULL;

		g_mutex_lock(&t->lock);
		for (i = 0; i < t->drops->len; i++)
		{
			const Drop *d = &g_array_index(t->drops, Drop, i);

			if (g_strcmp0(d->who, who) != 0 || hypot(d->at[0] + 0.5 - s->pos[0], d->at[1] + 0.5 - s->pos[2]) > PICK_UP)
				continue;
			/* (an item a mod took away: it waits until the mod is back) */
			item = craft_item_registry_lookup(self->items, d->name);
			if (item == CRAFT_ITEM_NONE)
				continue;
			count = d->count;
			line = g_strdup_printf("Your drop: %u %s.", count, d->name);
			g_array_remove_index_fast(t->drops, i);
			break;
		}
		g_mutex_unlock(&t->lock);
		if (item == CRAFT_ITEM_NONE)
			return;
		craft_trade_give(self, region, s, item, count);
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
		s->contracts_dirty = TRUE;
		craft_session_sound(s, "drop_found");
		/* Fix: CWE-662 - when they leave, all is saved: not the thing in their
		 * pack without the drop being gone */
		s->board_moved = TRUE;
	}
}

/**
 * craft_dealers_region_tick: (skip)
 * @self: the server
 * @region: a region, on its tick
 *
 * Once a second: dealers near its players are there, and drops are fetched.
 */
void
craft_dealers_region_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	CraftDealers *t = self->dealers;
	guint i;
	guint k;

	if (t == NULL || region->sessions->len == 0 || region->ticks % 20 != region->id % 20)
		return;
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
			continue;
		collect(self, region, s);
		for (k = 0; k < t->n_dealers && craft_librecoin_is_on(self); k++)
		{
			Dealer *d = &t->dealers[k];
			g_autoptr(CraftEntity) e = NULL;
			guint64 period;
			gint at[2];
			gint y;
			gint home[3];
			guint n;
			gboolean there = FALSE;

			g_mutex_lock(&t->lock);
			today(self, d);
			memcpy(at, d->at, sizeof(at));
			period = d->period;
			g_mutex_unlock(&t->lock);
			if (hypot(at[0] + 0.5 - s->pos[0], at[1] + 0.5 - s->pos[2]) > COME_NEAR)
				continue;
			for (n = 0; n < region->entities->len && !there; n++)
			{
				CraftEntity *o = g_ptr_array_index(region->entities, n);

				there = CRAFT_IS_LIBRE_DEALER(o) && !craft_entity_is_removed(o) && CRAFT_LIBRE_DEALER(o)->index == k;
			}
			if (there || (y = ground(self, region, at[0], (gint)floor(s->pos[1]), at[1])) == G_MININT)
				continue;
			e = craft_mob_new(CRAFT_TYPE_LIBRE_DEALER);
			CRAFT_LIBRE_DEALER(e)->index = k;
			CRAFT_LIBRE_DEALER(e)->period = period;
			CRAFT_LIBRE_DEALER(e)->stall = craft_trade_stall_new_dealer(k, d->label);
			home[0] = at[0];
			home[1] = y;
			home[2] = at[1];
			craft_trader_set_home(CRAFT_TRADER(e), home);
			craft_entity_set_position(e, at[0] + 0.5, y, at[1] + 0.5);
			craft_region_spawn(self, region, e);
		}
	}
}

static gboolean
in_reach(
	CraftEntity  *e,
	CraftSession *s
){
	gdouble at[3];

	craft_entity_get_position(e, at);
	return hypot(hypot(at[0] - s->pos[0], at[1] - s->pos[1]), at[2] - s->pos[2]) <= CRAFT_REACH + 1.5;
}

/**
 * craft_dealers_interact: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @entity: whom they used
 *
 * Returns: whether that was a dealer (handled)
 */
gboolean
craft_dealers_interact(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftEntity     *entity
){
	if (!CRAFT_IS_LIBRE_DEALER(entity))
		return FALSE;
	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || craft_entity_is_removed(entity) || !in_reach(entity, s))
		return TRUE;
	craft_session_sound(s, "dealer");
	craft_player_return_grid(self, region, s);
	s->container_open = TRUE;
	s->container_vehicle = craft_entity_get_id(entity);
	craft_player_send_container(self, region, s);
	return TRUE;
}

/**
 * craft_dealers_container: (skip)
 * @region: a region
 * @s: a player with an entity's window open
 *
 * Returns: (transfer none) (nullable): the dealer's stall, %NULL when it is
 *   none, or they have gone or are out of reach
 */
CraftBlockEntity *
craft_dealers_container(
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftEntity *e = craft_region_find_entity(region, s->container_vehicle);

	if (e == NULL || !CRAFT_IS_LIBRE_DEALER(e) || craft_entity_is_removed(e) || !in_reach(e, s))
		return NULL;
	return CRAFT_LIBRE_DEALER(e)->stall;
}

/* ── trade ───────────────────────────────────────────────────────────── */

/**
 * craft_dealers_offer: (skip)
 * @self: the server
 * @index: a dealer
 * @row: which of what they have
 * @item: (out): what it is
 * @count: (out): how many at once
 * @price: (out): librecoin for that
 * @left: (out): how often it can be had
 *
 * Returns: whether there is such a row
 */
gboolean
craft_dealers_offer(
	CraftServer *self,
	guint        index,
	guint        row,
	guint16     *item,
	guint       *count,
	guint       *price,
	guint       *left
){
	CraftDealers *t = self->dealers;
	gboolean ok = FALSE;

	if (t == NULL || index >= t->n_dealers)
		return FALSE;
	g_mutex_lock(&t->lock);
	today(self, &t->dealers[index]);
	if (row < t->dealers[index].n_has)
	{
		const Good *g = &t->dealers[index].goods[t->dealers[index].has[row]];

		*item = g->item;
		*count = g->count;
		*price = (guint)g->price;
		*left = g->stock - MIN(g->sold, g->stock);
		ok = TRUE;
	}
	g_mutex_unlock(&t->lock);
	return ok;
}

/**
 * craft_dealers_buy: (skip)
 * @self: the server
 * @s: a player with the dealer's window open
 * @index: the dealer
 * @row: which of what they have
 * @expects: the item the player's window shows there
 *
 * On the player's region thread.  Paid at once; it waits at a drop.
 */
void
craft_dealers_buy(
	CraftServer  *self,
	CraftSession *s,
	guint         index,
	guint         row,
	guint16       expects
){
	CraftDealers *t = self->dealers;
	g_autofree gchar *line = NULL;
	g_autofree gchar *why = NULL;
	g_autofree gchar *who = g_utf8_strdown(s->name, -1);
	guint waiting = 0;
	guint i;
	Good *g = NULL;

	if (t == NULL || index >= t->n_dealers || !craft_librecoin_is_on(self))
		return;
	g_mutex_lock(&t->lock);
	today(self, &t->dealers[index]);
	if (row < t->dealers[index].n_has)
		g = &t->dealers[index].goods[t->dealers[index].has[row]];
	for (i = 0; i < t->drops->len; i++)
		waiting += g_strcmp0(g_array_index(t->drops, Drop, i).who, who) == 0 ? 1 : 0;
	/* Fix: CWE-367 - the day may have turned since the window was drawn:
	 * nobody pays for what they did not see */
	if (g == NULL || g->item != expects)
		line = g_strdup("Too late: that is gone. Look again.");
	else if (g->sold >= g->stock)
		line = g_strdup("Sold out.");
	else if (waiting >= OWN_DROPS || t->drops->len >= MAX_DROPS)
		line = g_strdup("Fetch what waits for you first.");
	else if (!craft_economy_transfer_in(self, CRAFT_CURRENCY_LIBRECOIN, s->name, "@bank", g->price, t->dealers[index].id, &why))
		line = g_strdup(why != NULL ? why : "The bank refuses.");
	else
	{
		Drop d;

		g->sold++;
		d.who = g_steal_pointer(&who);
		d.name = g_strdup(g->name);
		d.count = g->count;
		around(self, g_random_int(), t->dealers[index].at[0], t->dealers[index].at[1], t->drop, d.at);
		g_array_append_val(t->drops, d);
		line = g_strdup_printf("Done. It waits for you at %d %d.", d.at[0], d.at[1]);
		s->contracts_dirty = TRUE;
	}
	g_mutex_unlock(&t->lock);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
}

/**
 * craft_dealers_append: (skip)
 * @self: the server
 * @s: a player
 * @b: (inout): QUESTS' rows
 *
 * The drops that wait for them, after their contracts.
 */
void
craft_dealers_append(
	CraftServer     *self,
	CraftSession    *s,
	GVariantBuilder *b
){
	CraftDealers *t = self->dealers;
	g_autofree gchar *who = NULL;
	guint shown = 0;
	guint i;

	if (t == NULL)
		return;
	who = g_utf8_strdown(s->name, -1);
	g_mutex_lock(&t->lock);
	for (i = 0; i < t->drops->len && shown < 4; i++)
	{
		const Drop *d = &g_array_index(t->drops, Drop, i);
		g_autofree gchar *title = NULL;

		if (g_strcmp0(d->who, who) != 0)
			continue;
		title = g_strdup_printf("Drop: %u %s", d->count, d->name);
		g_variant_builder_add(b, "(ssddb)", title, "walk there", (gdouble)d->at[0], (gdouble)d->at[1], TRUE);
		shown++;
	}
	g_mutex_unlock(&t->lock);
}

/**
 * craft_dealers_tell: (skip)
 * @self: the server
 * @s: a player who asks where the dealers are
 */
void
craft_dealers_tell(
	CraftServer  *self,
	CraftSession *s
){
	CraftDealers *t = self->dealers;
	guint64 now = craft_server_get_level_time(self);
	guint i;

	if (t == NULL || t->n_dealers == 0)
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "Nobody deals in librecoin here."));
		return;
	}
	g_mutex_lock(&t->lock);
	for (i = 0; i < t->n_dealers; i++)
	{
		Dealer *d = &t->dealers[i];
		g_autofree gchar *line = NULL;
		guint64 left;
		gint x;
		gint z;

		today(self, d);
		left = d->stays - now / DAY % d->stays;
		x = (gint)floor((gdouble)d->at[0] / d->known + 0.5) * (gint)d->known;
		z = (gint)floor((gdouble)d->at[1] / d->known + 0.5) * (gint)d->known;
		line = g_strdup_printf("%s: %s %d %d%s%s, for %" G_GUINT64_FORMAT " more day%s.", d->label, d->known > 1 ? "somewhere about" : "at", x, z,
		                       d->world == CRAFT_DIMENSION_OVERWORLD ? "" : " on ",
		                       d->world == CRAFT_DIMENSION_MOON ? "the Moon" : d->world == CRAFT_DIMENSION_MARS ? "Mars" : "", left, left == 1 ? "" : "s");
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	}
	g_mutex_unlock(&t->lock);
}

/* ── economy.yaml ────────────────────────────────────────────────────── */

/**
 * craft_dealers_save: (skip)
 * @self: the server
 * @out: economy.yaml so far
 */
void
craft_dealers_save(
	CraftServer *self,
	GString     *out
){
	CraftDealers *t = self->dealers;
	guint i;
	guint k;

	if (t == NULL)
		return;
	g_mutex_lock(&t->lock);
	/* (ids, items and names are letters, digits and _) */
	g_string_append(out, "dealers_sold:\n");
	for (i = 0; i < t->n_dealers; i++)
		for (k = 0; k < t->dealers[i].n_goods; k++)
			if (t->dealers[i].goods[k].sold > 0)
				g_string_append_printf(out, "  - { dealer: \"%s\", period: %" G_GUINT64_FORMAT ", item: \"%s\", sold: %u }\n", t->dealers[i].id,
				                       t->dealers[i].period, t->dealers[i].goods[k].name, t->dealers[i].goods[k].sold);
	g_string_append(out, "dealers_drops:\n");
	for (i = 0; i < t->drops->len; i++)
	{
		const Drop *d = &g_array_index(t->drops, Drop, i);

		g_string_append_printf(out, "  - { player: \"%s\", item: \"%s\", count: %u, x: %d, z: %d }\n", d->who, d->name, d->count, d->at[0], d->at[1]);
	}
	g_mutex_unlock(&t->lock);
}

/**
 * craft_dealers_load: (skip)
 * @self: the server
 * @top: economy.yaml
 *
 * A damaged entry is left out.
 */
void
craft_dealers_load(
	CraftServer *self,
	YamlMapping *top
){
	CraftDealers *t = self->dealers;
	YamlSequence *list;
	guint i;
	guint k;
	guint n;

	if (t == NULL)
		return;
	g_mutex_lock(&t->lock);
	list = yaml_mapping_has_member(top, "dealers_sold") ? yaml_mapping_get_sequence_member(top, "dealers_sold") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);

		for (k = 0; k < t->n_dealers; k++)
		{
			Dealer *d = &t->dealers[k];

			if (g_strcmp0(d->id, text_of(m, "dealer")) != 0)
				continue;
			today(self, d);
			for (n = 0; n < d->n_goods; n++)
				if (g_strcmp0(d->goods[n].name, text_of(m, "item")) == 0 && (guint64)whole(m, "period", 0, G_MAXINT64, 0) == d->period)
					d->goods[n].sold = (guint)whole(m, "sold", 0, 999, 0);
		}
	}
	list = yaml_mapping_has_member(top, "dealers_drops") ? yaml_mapping_get_sequence_member(top, "dealers_drops") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && t->drops->len < MAX_DROPS; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		const gchar *who = text_of(m, "player");
		const gchar *item = text_of(m, "item");
		Drop d;

		if (who == NULL || !craft_claim_name_is_valid(who) || item == NULL || strlen(item) > 64 ||
		    strspn(item, "abcdefghijklmnopqrstuvwxyz0123456789_") != strlen(item))
			continue;
		d.who = g_utf8_strdown(who, -1);
		d.name = g_strdup(item);
		d.count = (guint)whole(m, "count", 1, 64, 1);
		d.at[0] = (gint)whole(m, "x", -30000000, 30000000, 0);
		d.at[1] = (gint)whole(m, "z", -30000000, 30000000, 0);
		g_array_append_val(t->drops, d);
	}
	g_mutex_unlock(&t->lock);
}
