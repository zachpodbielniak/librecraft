/* craft-trade.c - traders, their stalls and the coin economy (0.37)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Settlements (villages and fuel outposts in the overworld, camps in the
 * Deep) are built by the world generators, which stay pure: all they put
 * down are blocks, among them a `trade_stall` whose block state names its
 * trader (low byte: 0 fuel buyer, 1 merchant, 2 deep dealer; bits 8-9
 * its facing).  Everything else happens here, on the server:
 *
 *   the table      data/trade.yaml: what each trader buys and sells, for
 *                  how many coins, how fast prices recover and stock
 *                  comes back (craft_trade_init()).
 *   the stall      a block entity (CraftTradeStall) made the first time
 *                  the stall is used or its trader appears.  It keeps its
 *                  trader, each bought item's glut (prices drop as you
 *                  flood it), each sold item's stock, and the game time it
 *                  last caught up; all saved with the chunk.  It has no
 *                  inventory: its window's slots are its offers, sent
 *                  as they are (craft_trade_stall_slots()), so nothing can
 *                  take them out (inserters, pipes, computers, breaking).
 *   the trader     a mob (CraftTrader; three kinds, so each draws its
 *                  own model) that stands behind its stall, wanders a few
 *                  blocks and cannot be hurt.  Mobs are not saved: a
 *                  region looks for stalls near its players every few
 *                  seconds (counting the stall block in each chunk, then
 *                  finding it) and puts a trader at any that has none.
 *   trading        using the stall or its trader opens the window: on the
 *                  left what it sells (give coins, get goods), on the
 *                  right what it buys (give goods, get coins).  A click on
 *                  either slot of an offer makes the trade once; a shift
 *                  click up to eight times.
 *
 * Prices.  A bought item's price is price / (1 + glut / 6), rounded,
 * never under one coin; each lot sold adds one to its glut, and the glut
 * halves every `recovery` ticks.  A sold item has `stock` lots at most;
 * one comes back every `restock` ticks.  Both catch up lazily from the
 * game time, whenever the stall is looked at.
 *
 * Threads: a stall and its trader belong to the region that ticks them;
 * the table is read-only after craft_trade_init().
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define MAX_TRADERS      (16)
#define STALL_SCAN_TICKS (100)    /* region ticks between stall searches */
#define SCAN_RADIUS      (2)      /* chunks round a player, horizontally */
#define TRADER_RANGE     (48.0)   /* a stall this near a player gets its trader */
#define LEASH            (3.0)    /* blocks a trader wanders from its spot */
#define SHIFT_TRADES     (8)
#define GLUT_STEP        (6.0)

/* ── the table ───────────────────────────────────────────────────────── */

typedef struct
{
	guint16 item;
	gchar  *name;
	guint   count;
	guint   price;
	guint   stock;    /* sells only */
} Offer;

typedef struct
{
	gchar  *name;      /* fuel_buyer */
	gchar  *label;     /* Fuel buyer */
	Offer   buys[CRAFT_TRADE_ROWS];
	guint   n_buys;
	Offer   sells[CRAFT_TRADE_ROWS];
	guint   n_sells;
} Trader;

struct _CraftTradeTable
{
	Trader  traders[MAX_TRADERS];
	Trader  scavenging[MAX_TRADERS];   /* (0.97) what one deals in where people live by scavenging; empty: the same */
	guint   n_traders;
	guint16 coin;
	guint16 stall;
	guint64 recovery;
	guint64 restock;
};

static void
trader_clear(
	Trader *tr
){
	guint k;

	g_free(tr->name);
	g_free(tr->label);
	for (k = 0; k < tr->n_buys; k++)
		g_free(tr->buys[k].name);
	for (k = 0; k < tr->n_sells; k++)
		g_free(tr->sells[k].name);
}

static void
table_free(
	CraftTradeTable *t
){
	guint i;

	if (t == NULL)
		return;
	for (i = 0; i < t->n_traders; i++)
	{
		trader_clear(&t->traders[i]);
		trader_clear(&t->scavenging[i]);
	}
	g_free(t);
}

/* parse_offers: a buys: or sells: list into @out (at most CRAFT_TRADE_ROWS) */
static gboolean
parse_offers(
	CraftServer   *self,
	const gchar   *path,
	const gchar   *trader,
	YamlMapping   *m,
	const gchar   *key,
	gboolean       sells,
	Offer         *out,
	guint         *n_out,
	GError       **error
){
	YamlSequence *list = yaml_mapping_has_member(m, key) ? yaml_mapping_get_sequence_member(m, key) : NULL;
	guint i;

	*n_out = 0;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *e = yaml_sequence_get_mapping_element(list, i);
		const gchar *name = (e != NULL) ? yaml_mapping_get_string_member(e, "item") : NULL;
		Offer *o;

		if (*n_out >= CRAFT_TRADE_ROWS)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s: %s: more than %d offers", path, trader, key,
			            CRAFT_TRADE_ROWS);
			return FALSE;
		}
		o = &out[*n_out];
		o->item = craft_item_registry_lookup(self->items, name);
		if (o->item == CRAFT_ITEM_NONE)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s: unknown item \"%s\"", path, trader,
			            name != NULL ? name : "");
			return FALSE;
		}
		o->name = g_strdup(name);
		o->count = yaml_mapping_has_member(e, "count") ? (guint)CLAMP(yaml_mapping_get_int_member(e, "count"), 1, 64) : 1;
		o->price = yaml_mapping_has_member(e, "price") ? (guint)CLAMP(yaml_mapping_get_int_member(e, "price"), 1, 64) : 1;
		o->stock = (sells && yaml_mapping_has_member(e, "stock"))
		           ? (guint)CLAMP(yaml_mapping_get_int_member(e, "stock"), 1, 999) : 8;
		(*n_out)++;
	}
	return TRUE;
}

/**
 * craft_trade_init: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Loads data/trade.yaml (a missing file is no traders).
 *
 * Returns: %FALSE when the file is broken
 */
gboolean
craft_trade_init(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "trade.yaml", NULL);
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	CraftTradeTable *t = g_new0(CraftTradeTable, 1);
	YamlNode *root;
	YamlMapping *top;
	YamlMapping *traders;
	guint i;

	t->coin = craft_item_registry_lookup(self->items, "coin");
	t->stall = lrg_voxel_block_registry_lookup(self->registry, "trade_stall");
	t->recovery = 12000;
	t->restock = 6000;
	self->trade = t;
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (top == NULL)
		return TRUE;
	if (yaml_mapping_has_member(top, "recovery"))
		t->recovery = (guint64)CLAMP(yaml_mapping_get_int_member(top, "recovery"), 20, 24000 * 30);
	if (yaml_mapping_has_member(top, "restock"))
		t->restock = (guint64)CLAMP(yaml_mapping_get_int_member(top, "restock"), 20, 24000 * 30);
	traders = yaml_mapping_has_member(top, "traders") ? yaml_mapping_get_mapping_member(top, "traders") : NULL;
	for (i = 0; traders != NULL && i < yaml_mapping_get_size(traders) && i < MAX_TRADERS; i++)
	{
		YamlNode *n = yaml_mapping_get_value(traders, i);
		YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		Trader *tr = &t->traders[t->n_traders];
		const gchar *name = yaml_mapping_get_key(traders, i);
		const gchar *label;

		if (m == NULL)
			continue;
		label = yaml_mapping_has_member(m, "label") ? yaml_mapping_get_string_member(m, "label") : name;
		tr->name = g_strdup(name);
		tr->label = g_strdup(label != NULL ? label : name);
		t->n_traders++;
		if (!parse_offers(self, path, name, m, "buys", FALSE, tr->buys, &tr->n_buys, error) ||
		    !parse_offers(self, path, name, m, "sells", TRUE, tr->sells, &tr->n_sells, error))
			return FALSE;
		if (yaml_mapping_has_member(m, "scavenging"))
		{
			Trader *alt = &t->scavenging[t->n_traders - 1];
			YamlMapping *sm = yaml_mapping_get_mapping_member(m, "scavenging");

			alt->name = g_strdup(tr->name);
			alt->label = g_strdup(tr->label);
			if (sm != NULL && (!parse_offers(self, path, name, sm, "buys", FALSE, alt->buys, &alt->n_buys, error) ||
			                   !parse_offers(self, path, name, sm, "sells", TRUE, alt->sells, &alt->n_sells, error)))
				return FALSE;
		}
	}
	if (t->n_traders > 0 && t->coin == CRAFT_ITEM_NONE)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: traders need the item \"coin\"", path);
		return FALSE;
	}
	return TRUE;
}

/**
 * craft_trade_clear: (skip)
 * @self: the server
 */
void
craft_trade_clear(
	CraftServer *self
){
	g_clear_pointer(&self->trade, table_free);
}

/* the trader a stall's state names, or NULL */
static const Trader *
trader_of(
	CraftServer *self,
	guint        kind
){
	if (self->trade == NULL || kind >= self->trade->n_traders)
		return NULL;
	/* cash and gold watches come off the dead in the modes with people to fight,
	 * and nobody bought them (0.97) */
	{
		const Trader *alt = &self->trade->scavenging[kind];
		const CraftWorldModeSettings *ms = craft_server_mode_settings(self);

		if (alt->n_buys + alt->n_sells > 0 && ms != NULL && ms->factions != NULL && ms->factions[0] != NULL)
			return alt;
	}
	return &self->trade->traders[kind];
}

/**
 * craft_trade_goods: (skip)
 * @self: the server
 * @trader: a trader
 *
 * What @trader deals in, in words (0.93.2): somebody who speaks for them has
 * to know it, or makes goods up.  The table does not change while the server
 * runs, so any thread may ask.
 *
 * Returns: (transfer full) (nullable): "You sell ruby, 1 for 40 coins; ... You
 *   buy ...", or %NULL for a trader without a list
 */
gchar *
craft_trade_goods(
	CraftServer *self,
	CraftTrader *trader
){
	const Trader *t = trader_of(self, CRAFT_TRADER_GET_CLASS(trader)->trader);
	GString *out;
	guint side;
	guint i;

	if (t == NULL || t->n_sells + t->n_buys == 0)
		return NULL;
	out = g_string_new(NULL);
	for (side = 0; side < 2; side++)
	{
		const Offer *offers = (side == 0) ? t->sells : t->buys;
		guint n = (side == 0) ? t->n_sells : t->n_buys;

		for (i = 0; i < n; i++)
		{
			g_autofree gchar *name = g_strdelimit(g_strdup(offers[i].name), "_", ' ');

			g_string_append_printf(out, "%s%s, %u for %u coin%s", i > 0 ? "; " : (side == 0) ? "You sell: " : "You buy: ",
			                       name, offers[i].count, offers[i].price, offers[i].price == 1 ? "" : "s");
		}
		if (n > 0)
			g_string_append(out, ". ");
	}
	return g_string_free(out, FALSE);
}

/* ── the stall ───────────────────────────────────────────────────────── */

struct _CraftTradeStall
{
	CraftBlockEntity parent_instance;

	guint       kind;      /* G_MAXUINT until it is first looked at */
	guint64     time;      /* game time its stock last caught up to (whole lots) */
	guint64     glut_time; /* game time its gluts last decayed to */
	GHashTable *glut;      /* item name → gdouble* */
	GHashTable *stock;     /* item name → GUINT, lots left */
	GVariant   *slots;     /* the window's slots, as last worked out */
	GPtrArray  *rows;      /* (element-type utf8) "row:N=text" lines for the window */
	gchar      *label;
	gint        dealer;    /* (0.91) one of craft-dealers.c's, whose offers are not in the table; -1: none */
	gdouble     markup;    /* what it asks over its price, and pays under it (0.77: a resident's opinion) */
};

G_DEFINE_FINAL_TYPE(CraftTradeStall, craft_trade_stall, CRAFT_TYPE_BLOCK_ENTITY)

static void
craft_trade_stall_finalize(
	GObject *object
){
	CraftTradeStall *self = CRAFT_TRADE_STALL(object);

	g_clear_pointer(&self->glut, g_hash_table_unref);
	g_clear_pointer(&self->stock, g_hash_table_unref);
	g_clear_pointer(&self->slots, g_variant_unref);
	g_clear_pointer(&self->rows, g_ptr_array_unref);
	g_clear_pointer(&self->label, g_free);
	G_OBJECT_CLASS(craft_trade_stall_parent_class)->finalize(object);
}

static void
craft_trade_stall_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftTradeStall *self = CRAFT_TRADE_STALL(entity);
	GVariantBuilder glut;
	GVariantBuilder stock;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	g_variant_builder_init(&glut, G_VARIANT_TYPE("a{sd}"));
	g_hash_table_iter_init(&iter, self->glut);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (*(gdouble *)v > 0.01)
			g_variant_builder_add(&glut, "{sd}", (const gchar *)k, *(gdouble *)v);
	g_variant_builder_init(&stock, G_VARIANT_TYPE("a{su}"));
	g_hash_table_iter_init(&iter, self->stock);
	while (g_hash_table_iter_next(&iter, &k, &v))
		g_variant_builder_add(&stock, "{su}", (const gchar *)k, GPOINTER_TO_UINT(v));
	g_variant_dict_insert(state, "trader", "u", self->kind);
	g_variant_dict_insert(state, "time", "t", self->time);
	g_variant_dict_insert(state, "glut-time", "t", self->glut_time);
	g_variant_dict_insert_value(state, "glut", g_variant_builder_end(&glut));
	g_variant_dict_insert_value(state, "stock", g_variant_builder_end(&stock));
}

static void
craft_trade_stall_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftTradeStall *self = CRAFT_TRADE_STALL(entity);
	g_autoptr(GVariant) glut = g_variant_lookup_value(state, "glut", G_VARIANT_TYPE("a{sd}"));
	g_autoptr(GVariant) stock = g_variant_lookup_value(state, "stock", G_VARIANT_TYPE("a{su}"));
	GVariantIter iter;
	const gchar *name;
	gdouble d;
	guint u;

	g_variant_lookup(state, "trader", "u", &self->kind);
	g_variant_lookup(state, "time", "t", &self->time);
	if (!g_variant_lookup(state, "glut-time", "t", &self->glut_time))
		self->glut_time = self->time;
	if (glut != NULL)
	{
		g_variant_iter_init(&iter, glut);
		while (g_variant_iter_next(&iter, "{&sd}", &name, &d))
			if (isfinite(d) && d > 0.0)
				g_hash_table_insert(self->glut, g_strdup(name), g_memdup2(&(gdouble){ MIN(d, 1000.0) }, sizeof(gdouble)));
	}
	if (stock != NULL)
	{
		g_variant_iter_init(&iter, stock);
		while (g_variant_iter_next(&iter, "{&su}", &name, &u))
			g_hash_table_insert(self->stock, g_strdup(name), GUINT_TO_POINTER(MIN(u, 999u)));
	}
}

static gboolean
craft_trade_stall_accepts(
	CraftBlockEntity *entity,
	guint             slot,
	guint16           item
){
	(void)entity;
	(void)slot;
	(void)item;
	return FALSE;
}

static void
craft_trade_stall_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftTradeStall *self = CRAFT_TRADE_STALL(entity);
	guint i;

	g_variant_dict_insert(props, "layout", "s", "trader");
	g_variant_dict_insert(props, "title", "s", self->label != NULL ? self->label : "Trader");
	for (i = 0; self->rows != NULL && i < self->rows->len; i++)
	{
		const gchar *line = g_ptr_array_index(self->rows, i);
		const gchar *eq = strchr(line, '=');

		if (eq != NULL)
		{
			g_autofree gchar *key = g_strndup(line, (gsize)(eq - line));

			g_variant_dict_insert(props, key, "s", eq + 1);
		}
	}
}

static void
craft_trade_stall_class_init(
	CraftTradeStallClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = craft_trade_stall_finalize;
	be->kind = "trade_stall";
	be->save = craft_trade_stall_save;
	be->load = craft_trade_stall_load;
	be->accepts = craft_trade_stall_accepts;
	be->describe = craft_trade_stall_describe;
}

static void
craft_trade_stall_init(
	CraftTradeStall *self
){
	self->markup = 1.0;
	self->dealer = -1;
	self->kind = G_MAXUINT;
	self->glut = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->stock = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->rows = g_ptr_array_new_with_free_func(g_free);
}

/**
 * craft_trade_stall_new:
 *
 * Returns: (transfer full): a stall that has not met its trader yet
 */
CraftBlockEntity *
craft_trade_stall_new(void)
{
	return g_object_new(CRAFT_TYPE_TRADE_STALL, NULL);
}

/**
 * craft_trade_stall_slots:
 * @self: a stall
 *
 * Returns: (transfer full): its window's slots, `a(qqqu)` (item, count,
 *   damage), CRAFT_TRADE_SLOTS of them
 */
GVariant *
craft_trade_stall_slots(
	CraftTradeStall *self
){
	g_return_val_if_fail(CRAFT_IS_TRADE_STALL(self), NULL);
	if (self->slots == NULL)
		return g_variant_new_array(G_VARIANT_TYPE(CRAFT_ITEM_STACK_VARIANT), NULL, 0);
	return g_variant_ref(self->slots);
}

/**
 * craft_trade_stall_get_kind:
 * @self: a stall
 *
 * Returns: its trader (G_MAXUINT: not known yet)
 */
guint
craft_trade_stall_get_kind(
	CraftTradeStall *self
){
	g_return_val_if_fail(CRAFT_IS_TRADE_STALL(self), G_MAXUINT);
	return self->kind;
}

/* glut_of: the glut of a bought item (a pointer kept in the stall) */
static gdouble *
glut_of(
	CraftTradeStall *self,
	const gchar     *name
){
	gdouble *g = g_hash_table_lookup(self->glut, name);

	if (g == NULL)
	{
		g = g_new0(gdouble, 1);
		g_hash_table_insert(self->glut, g_strdup(name), g);
	}
	return g;
}

/* stock_of: lots of a sold item left (full when never sold) */
static guint
stock_of(
	CraftTradeStall *self,
	const Offer     *o
){
	gpointer v;

	if (!g_hash_table_lookup_extended(self->stock, o->name, NULL, &v))
		return o->stock;
	return MIN(GPOINTER_TO_UINT(v), o->stock);
}

/* buy_price: what the trader pays now for one lot of @o */
static guint
buy_price(
	CraftTradeStall *self,
	const Offer     *o
){
	gdouble glut = *glut_of(self, o->name);

	/* a friend is asked less, not paid more: else one could buy and sell back at a gain */
	return MAX(1u, (guint)floor((gdouble)o->price / (1.0 + glut / GLUT_STEP) / MAX(self->markup, 1.0) + 0.5));
}

/* ask_price: what the trader asks now for one lot of @o */
static guint
ask_price(
	CraftTradeStall *self,
	const Offer     *o
){
	return MAX(1u, (guint)ceil((gdouble)o->price * self->markup - 1e-6));
}

/**
 * craft_trade_stall_new_named: (skip)
 * @self: the server
 * @table: a trader's name in data/trade.yaml
 *
 * A stall that is no block: what a town's shopkeeper sells (0.77).
 *
 * Returns: (transfer full) (nullable): it, %NULL for no such trader
 */
CraftBlockEntity *
craft_trade_stall_new_named(
	CraftServer *self,
	const gchar *table
){
	guint i;

	for (i = 0; self->trade != NULL && i < self->trade->n_traders; i++)
		if (g_strcmp0(self->trade->traders[i].name, table) == 0)
		{
			CraftBlockEntity *be = craft_trade_stall_new();
			CraftTradeStall *stall = CRAFT_TRADE_STALL(be);

			stall->kind = i;
			stall->time = stall->glut_time = craft_server_get_level_time(self);
			return be;
		}
	return NULL;
}

/**
 * craft_trade_stall_new_dealer: (skip)
 * @index: one of data/dealers.yaml
 * @label: what the window is called
 *
 * Returns: (transfer full): a stall that is no block, for librecoin (0.91)
 */
CraftBlockEntity *
craft_trade_stall_new_dealer(
	guint        index,
	const gchar *label
){
	CraftBlockEntity *be = craft_trade_stall_new();

	CRAFT_TRADE_STALL(be)->dealer = (gint)index;
	CRAFT_TRADE_STALL(be)->label = g_strdup(label);
	return be;
}

/**
 * craft_trade_stall_set_markup: (skip)
 * @self: a stall
 * @markup: 1.0 for its prices as they are
 */
void
craft_trade_stall_set_markup(
	CraftTradeStall *self,
	gdouble          markup
){
	self->markup = markup;
}

/*
 * catch_up:
 *
 * Brings a stall to the present: its trader (from its block state, the
 * first time), gluts decayed and stock come back since it was last
 * looked at.
 */
static void
catch_up(
	CraftServer      *self,
	CraftTickRegion  *region,
	CraftTradeStall  *stall
){
	const Trader *tr;
	guint64 now = craft_server_get_level_time(self);
	guint64 dt;
	gint x;
	gint y;
	gint z;
	guint i;

	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(stall), &x, &y, &z);
	if (stall->kind == G_MAXUINT)
	{
		stall->kind = lrg_voxel_world_get_state(region->world, x, y, z) & 0xffu;
		stall->time = now;
		stall->glut_time = now;
	}
	tr = trader_of(self, stall->kind);
	g_free(stall->label);
	stall->label = g_strdup(tr != NULL ? tr->label : "Closed stall");
	if (tr == NULL)
		return;
	/* gluts halve every `recovery` ticks, from when they last decayed */
	if (now > stall->glut_time)
	{
		GHashTableIter iter;
		gpointer v;
		gdouble f = pow(0.5, (gdouble)(now - stall->glut_time) / (gdouble)self->trade->recovery);

		g_hash_table_iter_init(&iter, stall->glut);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			*(gdouble *)v *= f;
		stall->glut_time = now;
	}
	/* (a world whose time went back: start counting again from now) */
	if (now < stall->time)
		stall->time = now;
	dt = now - stall->time;
	/* a lot of each sold item comes back every `restock` ticks; the
	 * remainder of the wait is kept so slow refills still happen */
	{
		guint64 lots = dt / self->trade->restock;

		if (lots > 0)
		{
			for (i = 0; i < tr->n_sells; i++)
			{
				const Offer *o = &tr->sells[i];
				guint have = stock_of(stall, o);

				g_hash_table_insert(stall->stock, g_strdup(o->name),
				                    GUINT_TO_POINTER((guint)MIN((guint64)o->stock, have + lots)));
			}
			stall->time += lots * self->trade->restock;
		}
	}
}

/* the same window for a dealer: what they have, for librecoin (0.91) */
static void
refresh_dealer(
	CraftServer     *self,
	CraftTradeStall *stall
){
	guint16 token = craft_item_registry_lookup(self->items, "librecoin");
	GVariantBuilder b;
	guint i;

	g_ptr_array_set_size(stall->rows, 0);
	g_variant_builder_init(&b, G_VARIANT_TYPE(CRAFT_ITEM_STACKS_VARIANT));
	for (i = 0; i < 2 * CRAFT_TRADE_ROWS; i++)
	{
		guint16 item = 0;
		guint count = 0;
		guint price = 0;
		guint left = 0;
		gboolean there = i < CRAFT_TRADE_ROWS && craft_dealers_offer(self, (guint)stall->dealer, i, &item, &count, &price, &left);

		g_variant_builder_add(&b, "(qqqu)", there ? token : 0, (guint16)price, 0, (guint32)0);
		g_variant_builder_add(&b, "(qqqu)", there ? item : 0, (guint16)(left > 0 ? count : 0), 0, (guint32)0);
		if (there)
			g_ptr_array_add(stall->rows, left > 0 ? g_strdup_printf("row:%u=%u left", i, left) : g_strdup_printf("row:%u=sold out", i));
	}
	g_clear_pointer(&stall->slots, g_variant_unref);
	stall->slots = g_variant_ref_sink(g_variant_builder_end(&b));
}

/*
 * refresh:
 *
 * Works out the window: per sold offer, slot 2r what the player gives
 * (coins) and 2r + 1 what they get; per bought offer the same from slot
 * 2 * CRAFT_TRADE_ROWS.  A row line per offer says what it is and, for a
 * sold item, how many lots are left.
 */
static void
refresh(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftTradeStall *stall
){
	const Trader *tr;
	GVariantBuilder b;
	guint i;

	if (stall->dealer >= 0)
	{
		refresh_dealer(self, stall);
		return;
	}
	catch_up(self, region, stall);
	tr = trader_of(self, stall->kind);
	g_ptr_array_set_size(stall->rows, 0);
	g_variant_builder_init(&b, G_VARIANT_TYPE(CRAFT_ITEM_STACKS_VARIANT));
	for (i = 0; i < 2 * CRAFT_TRADE_ROWS; i++)
	{
		gboolean sells = i < CRAFT_TRADE_ROWS;
		guint r = sells ? i : i - CRAFT_TRADE_ROWS;
		const Offer *o = (tr == NULL) ? NULL : sells ? (r < tr->n_sells ? &tr->sells[r] : NULL)
		                                             : (r < tr->n_buys ? &tr->buys[r] : NULL);

		if (o == NULL)
		{
			g_variant_builder_add(&b, "(qqqu)", 0, 0, 0, (guint32)0);
			g_variant_builder_add(&b, "(qqqu)", 0, 0, 0, (guint32)0);
			continue;
		}
		if (sells)
		{
			guint left = stock_of(stall, o);

			g_variant_builder_add(&b, "(qqqu)", self->trade->coin, (guint16)ask_price(stall, o), 0, (guint32)0);
			g_variant_builder_add(&b, "(qqqu)", o->item, left > 0 ? (guint16)o->count : 0, 0, (guint32)0);
			if (left > 0)
				g_ptr_array_add(stall->rows, g_strdup_printf("row:%u=%u left", i, left));
			else
				g_ptr_array_add(stall->rows, g_strdup_printf("row:%u=sold out", i));
		}
		else
		{
			guint price = buy_price(stall, o);

			g_variant_builder_add(&b, "(qqqu)", o->item, (guint16)o->count, 0, (guint32)0);
			g_variant_builder_add(&b, "(qqqu)", self->trade->coin, (guint16)price, 0, (guint32)0);
			g_ptr_array_add(stall->rows, g_strdup_printf("row:%u=%s", i, price < o->price ? "glutted" : "wanted"));
		}
	}
	g_clear_pointer(&stall->slots, g_variant_unref);
	stall->slots = g_variant_ref_sink(g_variant_builder_end(&b));
}

/* take_from: removes @count of @item from a player's inventory (they have it) */
static void
take_from(
	CraftSession *s,
	guint16       item,
	guint         count
){
	guint i;

	for (i = 0; i < craft_inventory_get_size(s->inventory) && count > 0; i++)
	{
		CraftItemStack st = *craft_inventory_get(s->inventory, i);
		guint n;

		if (st.item != item || st.count == 0)
			continue;
		n = MIN((guint)st.count, count);
		st.count = (guint16)(st.count - n);
		count -= n;
		if (st.count == 0)
			craft_item_stack_clear(&st);
		craft_inventory_set(s->inventory, i, &st);
	}
	s->inv_dirty = TRUE;
}

/**
 * craft_trade_give: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @item: what
 * @count: how many
 *
 * Into the inventory, the rest at the player's feet.
 */
void
craft_trade_give(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint16          item,
	guint            count
){
	while (count > 0)
	{
		const CraftItemDef *def = craft_item_registry_get(self->items, item);
		guint stack = MIN(count, def != NULL ? def->max_stack : 64u);
		CraftItemStack st = { item, (guint16)stack, 0, 0 };
		guint left = craft_inventory_add(s->inventory, &st);

		if (left > 0)
		{
			gdouble pos[3] = { s->pos[0], s->pos[1] + 1.0, s->pos[2] };

			st.count = (guint16)left;
			craft_region_spawn_item(self, region, pos, &st, NULL);
		}
		count -= stack;
	}
	s->inv_dirty = TRUE;
}

/*
 * trade_once:
 *
 * One trade at offer slot @slot (either of its two slots).
 *
 * Returns: whether it happened (FALSE: not enough to give, sold out)
 */
static gboolean
trade_once(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftTradeStall *stall,
	guint            slot
){
	const Trader *tr = trader_of(self, stall->kind);
	guint row = slot / 2;
	gboolean sells = row < CRAFT_TRADE_ROWS;
	guint r = sells ? row : row - CRAFT_TRADE_ROWS;

	if (tr == NULL)
		return FALSE;
	if (sells)
	{
		const Offer *o = (r < tr->n_sells) ? &tr->sells[r] : NULL;
		guint left;

		if (o == NULL)
			return FALSE;
		left = stock_of(stall, o);
		if (left == 0 || !craft_economy_charge(self, s, self->trade->coin, ask_price(stall, o), "a trader"))
			return FALSE;
		craft_trade_give(self, region, s, o->item, o->count);
		g_hash_table_insert(stall->stock, g_strdup(o->name), GUINT_TO_POINTER(left - 1));
	}
	else
	{
		const Offer *o = (r < tr->n_buys) ? &tr->buys[r] : NULL;
		guint price;

		if (o == NULL || craft_inventory_count(s->inventory, o->item) < o->count)
			return FALSE;
		price = buy_price(stall, o);
		take_from(s, o->item, o->count);
		craft_trade_give(self, region, s, self->trade->coin, price);
		*glut_of(stall, o->name) += 1.0;
	}
	return TRUE;
}

/**
 * craft_trade_take_coins: (skip)
 * @self: the server
 * @s: a player
 * @count: how many coins
 *
 * Returns: whether they had them (and so have them no more)
 */
gboolean
craft_trade_take_coins(
	CraftServer  *self,
	CraftSession *s,
	guint         count
){
	if (self->trade == NULL || self->trade->coin == CRAFT_ITEM_NONE)
		return FALSE;
	return count == 0 || craft_economy_charge(self, s, self->trade->coin, count, "a service");
}

/**
 * craft_trade_click: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player with a stall's window open
 * @stall: the stall
 * @slot: the slot clicked
 * @shift: a shift click (up to eight trades)
 *
 * A click in a trade window.  The cursor is not used: what is given comes
 * from the inventory, what is got goes to it.
 */
void
craft_trade_click(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftTradeStall *stall,
	guint            slot,
	gboolean         shift
){
	guint n;
	guint done = 0;
	gint64 had;

	if (slot >= CRAFT_TRADE_SLOTS || s->dead)
		return;
	/* (0.91) a dealer: one at a time, and only what the window showed */
	if (stall->dealer >= 0)
	{
		guint16 shows = CRAFT_ITEM_NONE;
		guint row = slot / 2;

		if (stall->slots != NULL && 2 * row + 1 < g_variant_n_children(stall->slots))
			g_variant_get_child(stall->slots, 2 * row + 1, "(qqqu)", &shows, NULL, NULL, NULL);
		if (shows != CRAFT_ITEM_NONE)
			craft_dealers_buy(self, s, (guint)stall->dealer, row, shows);
		refresh(self, region, stall);
		s->container_dirty = TRUE;
		return;
	}
	refresh(self, region, stall);
	had = craft_economy_balance(self, s->name);
	for (n = 0; n < (shift ? SHIFT_TRADES : 1u); n++)
	{
		if (!trade_once(self, region, s, stall, slot))
			break;
		done++;
	}
	if (done == 0)
	{
		guint row = slot / 2;
		const Trader *tr = trader_of(self, stall->kind);
		const gchar *line = "You do not have enough of that.";

		/* (0.97) which of the two it is */
		if (row < CRAFT_TRADE_ROWS)
			line = (tr != NULL && row < tr->n_sells && stock_of(stall, &tr->sells[row]) == 0)
			       ? "Sold out for today." : "Not enough coins, on you or in your account.";
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	}
	else
	{
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(stall));
		craft_residents_traded(self, region, s);
		/* what came out of the account is said: nobody sees it go */
		if (craft_economy_balance(self, s->name) < had)
		{
			g_autofree gchar *line = g_strdup_printf("%" G_GINT64_FORMAT " coins from your account (%" G_GINT64_FORMAT " left).",
			                                         had - craft_economy_balance(self, s->name), craft_economy_balance(self, s->name));

			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
		}
	}
	refresh(self, region, stall);
	s->container_dirty = TRUE;
}

/**
 * craft_trade_prepare: (skip)
 * @self: the server
 * @region: its region
 * @stall: a stall about to be shown
 *
 * Brings its offers up to date before its window is sent.
 */
void
craft_trade_prepare(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftTradeStall *stall
){
	refresh(self, region, stall);
}

/* ── the trader ──────────────────────────────────────────────────────── */

typedef struct
{
	gint    home[3];     /* its stall */
	gdouble spot[3];     /* where it stands */
	gboolean placed;
	guint   wander_ticks;
	gdouble wander[2];
} CraftTraderPrivate;

G_DEFINE_TYPE_WITH_PRIVATE(CraftTrader, craft_trader, CRAFT_TYPE_MOB)

/* the way a facing (bits 8-9 of a block state) looks: north, east, south, west */
static const gint facing_dir[4][2] = { { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 } };

/*
 * craft_trader_real_tick:
 *
 * Stays by its stall: wanders a little round its spot, turns to the
 * nearest player in reach, and goes when its stall does.
 */
static void
craft_trader_real_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CraftTrader *self = CRAFT_TRADER(entity);
	CraftTraderPrivate *p = craft_trader_get_instance_private(self);
	LrgVoxelWorld *world = craft_entity_tick_get_world(ctx);
	gdouble pos[3];
	gdouble vel[3];
	gdouble target[3];
	guint player;
	gdouble dx;
	gdouble dz;

	craft_entity_get_position(entity, pos);
	craft_entity_get_velocity(entity, vel);
	/* its stall gone (broken, or its chunk left the region): it goes too */
	if (ctx->server->trade == NULL ||
	    !lrg_voxel_world_has_chunk(world, p->home[0] >> 5, p->home[1] >> 5, p->home[2] >> 5) ||
	    lrg_voxel_world_get_voxel(world, p->home[0], p->home[1], p->home[2]) != ctx->server->trade->stall)
	{
		craft_entity_remove(entity);
		return;
	}
	if (!p->placed)
	{
		memcpy(p->spot, pos, sizeof(pos));
		p->placed = TRUE;
	}
	if (craft_entity_tick_find_player(ctx, pos, 5.0, &player, target))
	{
		/* someone to serve: stand still and face them */
		vel[0] = vel[2] = 0.0;
		dx = target[0] - pos[0];
		dz = target[2] - pos[2];
		craft_entity_set_yaw(entity, atan2(-dx, -dz) * 180.0 / G_PI);
	}
	else
	{
		if (p->wander_ticks == 0)
		{
			guint32 h = (guint32)(craft_entity_get_id(entity) * 2654435761u) ^ (guint32)craft_entity_get_age(entity);
			gdouble a = (h % 628) / 100.0;

			/* stand about half the time; drift back when too far */
			dx = p->spot[0] - pos[0];
			dz = p->spot[2] - pos[2];
			if (dx * dx + dz * dz > LEASH * LEASH)
			{
				gdouble d = sqrt(dx * dx + dz * dz);

				p->wander[0] = dx / d;
				p->wander[1] = dz / d;
			}
			else
			{
				p->wander[0] = (h % 2 == 0) ? 0.0 : cos(a) * 0.6;
				p->wander[1] = (h % 2 == 0) ? 0.0 : sin(a) * 0.6;
			}
			p->wander_ticks = 40 + h % 80;
			if (p->wander[0] != 0.0 || p->wander[1] != 0.0)
				craft_entity_set_yaw(entity, atan2(-p->wander[0], -p->wander[1]) * 180.0 / G_PI);
		}
		p->wander_ticks--;
		vel[0] = p->wander[0] * CRAFT_MOB_GET_CLASS(self)->speed;
		vel[2] = p->wander[1] * CRAFT_MOB_GET_CLASS(self)->speed;
	}
	craft_entity_set_velocity(entity, vel[0], vel[1], vel[2]);
	craft_entity_physics(entity, ctx, 32.0, 1.0);
}

/* traders cannot be hurt (they are the settlement's, not prey) */
static void
craft_trader_hurt(
	CraftEntity     *entity,
	CraftEntityTick *ctx,
	gdouble          amount,
	guint            attacker
){
	(void)entity;
	(void)ctx;
	(void)amount;
	(void)attacker;
}

static void
craft_trader_class_init(
	CraftTraderClass *klass
){
	CraftMobClass *m = CRAFT_MOB_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->tick = craft_trader_real_tick;
	CRAFT_ENTITY_CLASS(klass)->hurt = craft_trader_hurt;
	m->hostile = FALSE;
	m->speed = 1.2;
	m->sight = 8.0;
	m->max_health = 20.0;
}

static void
craft_trader_init(
	CraftTrader *self
){
	craft_entity_set_size(CRAFT_ENTITY(self), 0.3, 1.8);
}

/**
 * craft_trader_get_home:
 * @self: a trader
 * @out: (out caller-allocates) (array fixed-size=3): its stall's block
 */
void
craft_trader_get_home(
	CraftTrader *self,
	gint        *out
){
	CraftTraderPrivate *p;

	g_return_if_fail(CRAFT_IS_TRADER(self));
	p = craft_trader_get_instance_private(self);
	memcpy(out, p->home, sizeof(p->home));
}

/**
 * craft_trader_set_home:
 * @self: a trader
 * @home: (array fixed-size=3): its stall's block
 */
void
craft_trader_set_home(
	CraftTrader *self,
	const gint  *home
){
	CraftTraderPrivate *p;

	g_return_if_fail(CRAFT_IS_TRADER(self));
	p = craft_trader_get_instance_private(self);
	memcpy(p->home, home, sizeof(p->home));
}

struct _CraftFuelTrader { CraftTrader parent_instance; };
G_DEFINE_FINAL_TYPE(CraftFuelTrader, craft_fuel_trader, CRAFT_TYPE_TRADER)
static void craft_fuel_trader_class_init(CraftFuelTraderClass *klass)
{
	CRAFT_ENTITY_CLASS(klass)->kind = "trader_fuel";
	CRAFT_TRADER_CLASS(klass)->trader = 0;
}
static void craft_fuel_trader_init(CraftFuelTrader *self) { (void)self; }

struct _CraftMerchant { CraftTrader parent_instance; };
G_DEFINE_FINAL_TYPE(CraftMerchant, craft_merchant, CRAFT_TYPE_TRADER)
static void craft_merchant_class_init(CraftMerchantClass *klass)
{
	CRAFT_ENTITY_CLASS(klass)->kind = "trader_merchant";
	CRAFT_TRADER_CLASS(klass)->trader = 1;
}
static void craft_merchant_init(CraftMerchant *self) { (void)self; }

struct _CraftDeepDealer { CraftTrader parent_instance; };
G_DEFINE_FINAL_TYPE(CraftDeepDealer, craft_deep_dealer, CRAFT_TYPE_TRADER)
static void craft_deep_dealer_class_init(CraftDeepDealerClass *klass)
{
	CRAFT_ENTITY_CLASS(klass)->kind = "trader_deep";
	CRAFT_TRADER_CLASS(klass)->trader = 2;
}
static void craft_deep_dealer_init(CraftDeepDealer *self) { (void)self; }

/* ── stalls near players get their traders ───────────────────────────── */

/* find_stalls: every stall block of a chunk into the region's set */
static void
find_stalls(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             cx,
	gint             cy,
	gint             cz,
	LrgVoxelChunk   *chunk
){
	guint x;
	guint y;
	guint z;

	for (y = 0; y < CRAFT_CHUNK_SIZE; y++)
		for (z = 0; z < CRAFT_CHUNK_SIZE; z++)
			for (x = 0; x < CRAFT_CHUNK_SIZE; x++)
				if (lrg_voxel_chunk_get(chunk, x, y, z) == self->trade->stall)
				{
					gint64 key = craft_block_key(cx * CRAFT_CHUNK_SIZE + (gint)x, cy * CRAFT_CHUNK_SIZE + (gint)y,
					                             cz * CRAFT_CHUNK_SIZE + (gint)z);

					g_hash_table_add(region->stalls, g_memdup2(&key, sizeof(key)));
				}
}

/* has_trader: a trader of this stall is in the region */
static gboolean
has_trader(
	CraftTickRegion *region,
	const gint      *home
){
	guint i;

	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gint h[3];

		if (!CRAFT_IS_TRADER(e) || craft_entity_is_removed(e))
			continue;
		craft_trader_get_home(CRAFT_TRADER(e), h);
		if (h[0] == home[0] && h[1] == home[1] && h[2] == home[2])
			return TRUE;
	}
	return FALSE;
}

/* spawn_trader: the stall's trader, behind its counter */
static void
spawn_trader(
	CraftServer     *self,
	CraftTickRegion *region,
	const gint      *home
){
	guint16 state = lrg_voxel_world_get_state(region->world, home[0], home[1], home[2]);
	guint kind = state & 0xffu;
	guint facing = (state >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3u;
	GType type;
	g_autoptr(CraftEntity) t = NULL;
	gint bx = home[0] - facing_dir[facing][0];
	gint bz = home[2] - facing_dir[facing][1];
	gint by = home[1];

	if (trader_of(self, kind) == NULL)
		return;
	type = (kind == 0) ? CRAFT_TYPE_FUEL_TRADER : (kind == 1) ? CRAFT_TYPE_MERCHANT : CRAFT_TYPE_DEEP_DEALER;
	/* behind the counter if there is room, else on top of the stall */
	if (lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(region->world, bx, by, bz)) ||
	    lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(region->world, bx, by + 1, bz)))
	{
		bx = home[0];
		bz = home[2];
		by = home[1] + 1;
	}
	t = craft_mob_new(type);
	craft_trader_set_home(CRAFT_TRADER(t), home);
	craft_entity_set_position(t, bx + 0.5, by, bz + 0.5);
	craft_entity_set_yaw(t, (gdouble)facing * -90.0);
	craft_region_spawn(self, region, t);
}

/**
 * craft_trade_region_tick: (skip)
 * @self: the server
 * @region: a region, on its tick
 *
 * Every STALL_SCAN_TICKS: finds the stalls in the chunks round its players
 * (a chunk is searched again only when it changed), forgets stalls that
 * are gone, and puts a trader at each stall near a player that has none.
 */
void
craft_trade_region_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	GHashTableIter iter;
	gpointer k;
	guint i;

	if (self->trade == NULL || self->trade->stall == LRG_VOXEL_AIR || self->trade->n_traders == 0 ||
	    region->sessions->len == 0 || (region->ticks % STALL_SCAN_TICKS) != (region->id % STALL_SCAN_TICKS))
		return;
	/* 1. search the chunks round each player that changed since last time */
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		gint pc[3] = { (gint)floor(s->pos[0]) >> 5, (gint)floor(s->pos[1]) >> 5, (gint)floor(s->pos[2]) >> 5 };
		gint dx;
		gint dy;
		gint dz;

		for (dx = -SCAN_RADIUS; dx <= SCAN_RADIUS; dx++)
			for (dz = -SCAN_RADIUS; dz <= SCAN_RADIUS; dz++)
				for (dy = -1; dy <= 1; dy++)
				{
					gint cx = pc[0] + dx;
					gint cy = pc[1] + dy;
					gint cz = pc[2] + dz;
					LrgVoxelChunk *chunk;
					CraftChunkPos cp = { cx, cy, cz };
					gint64 ckey = craft_chunk_pos_key(&cp);
					guint rev;

					if (!lrg_voxel_world_has_chunk(region->world, cx, cy, cz))
						continue;
					chunk = lrg_voxel_world_get_chunk(region->world, cx, cy, cz);
					rev = lrg_voxel_chunk_get_revision(chunk);
					if (g_hash_table_contains(region->stall_scans, &ckey) &&
					    GPOINTER_TO_UINT(g_hash_table_lookup(region->stall_scans, &ckey)) == rev + 1)
						continue;
					g_hash_table_replace(region->stall_scans, g_memdup2(&ckey, sizeof(ckey)), GUINT_TO_POINTER(rev + 1));
					if (lrg_voxel_chunk_count_id(chunk, self->trade->stall) > 0)
						find_stalls(self, region, cx, cy, cz, chunk);
				}
	}
	/* 2. stalls: gone ones forgotten, near ones staffed */
	g_hash_table_iter_init(&iter, region->stalls);
	while (g_hash_table_iter_next(&iter, &k, NULL))
	{
		gint home[3];
		gboolean near = FALSE;

		craft_block_key_to_pos(*(gint64 *)k, &home[0], &home[1], &home[2]);
		if (!lrg_voxel_world_has_chunk(region->world, home[0] >> 5, home[1] >> 5, home[2] >> 5) ||
		    lrg_voxel_world_get_voxel(region->world, home[0], home[1], home[2]) != self->trade->stall)
		{
			g_hash_table_iter_remove(&iter);
			continue;
		}
		for (i = 0; i < region->sessions->len && !near; i++)
		{
			CraftSession *s = g_ptr_array_index(region->sessions, i);
			gdouble ddx = s->pos[0] - (home[0] + 0.5);
			gdouble ddz = s->pos[2] - (home[2] + 0.5);
			gdouble ddy = s->pos[1] - home[1];

			near = ddx * ddx + ddz * ddz + ddy * ddy < TRADER_RANGE * TRADER_RANGE;
		}
		if (near && !has_trader(region, home))
			spawn_trader(self, region, home);
	}
}

/**
 * craft_trade_interact: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @entity: the entity they used
 *
 * A trader used: its stall's window opens.
 *
 * Returns: whether @entity was a trader (handled)
 */
gboolean
craft_trade_interact(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftEntity     *entity
){
	gdouble pos[3];
	gint home[3];
	gdouble d;

	if (!CRAFT_IS_TRADER(entity))
		return FALSE;
	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
		return TRUE;
	craft_entity_get_position(entity, pos);
	d = sqrt((pos[0] - s->pos[0]) * (pos[0] - s->pos[0]) + (pos[1] - s->pos[1]) * (pos[1] - s->pos[1]) +
	         (pos[2] - s->pos[2]) * (pos[2] - s->pos[2]));
	if (d > CRAFT_REACH + 1.5)
		return TRUE;
	craft_trader_get_home(CRAFT_TRADER(entity), home);
	craft_player_open_block(self, region, s, home[0], home[1], home[2]);
	return TRUE;
}
