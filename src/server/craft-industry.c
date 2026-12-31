/* craft-industry.c - the oil chain of 0.26: distillation, cracking,
 * chemicals, fracking and flowback disposal
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One block entity type, CraftPlant, plays five machines by kind.  Each is
 * an electrical load (data/power.yaml, kind machine) that works a tick only
 * with 90 % of its watts, takes fluid from pipes (CraftFluidHandler) and
 * pushes what it makes down them:
 *
 *   distillation column  a base block with CRAFT_COLUMN_TRAYS trays stacked
 *                        on it.  Crude in; per batch each fraction goes to
 *                        the tray it condenses on (heaviest lowest) and out
 *                        through the pipes touching that tray; the residue
 *                        stays in the base and leaves as bitumen items.
 *   cracker              heavy fractions in (heavy oil, diesel), lighter
 *                        ones and ethylene out (data/refining.yaml).
 *   chemical plant       a fluid (ethylene) and up to two items into
 *                        plastic, rubber, fibreglass (data/chemistry.yaml).
 *   fracking rig         over a shale play: drills (600 ticks), fracks
 *                        (400 ticks of 50 mB of water a tick and a bag of
 *                        frac sand every 20), then produces light crude
 *                        and natural gas at a rate that falls with the
 *                        square of what is left of its sector (a steep
 *                        decline, as real shale wells), with flowback water
 *                        (30 % of what went in) at first, which must go to
 *                        a disposal well or the rig stops.
 *   disposal well        takes flowback down, 100 mB a tick.
 *
 * Tables (data/refining.yaml's column and cracking, data/chemistry.yaml)
 * load once for the process (craft_industry_table_get_default()).
 */

#include "librecraft.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

#define FEED_TANK        (8000)
#define PRODUCT_TANK     (4000)
#define PUSH_PER_TICK    (200)
#define RESIDUE_PER_ITEM (1000)
#define RUN_HOLD         (40)

#define DRILL_TICKS      (600)
#define FRAC_TICKS       (400)
#define FRAC_WATER       (50)      /* mB a tick */
#define FRAC_SAND_EVERY  (20)      /* ticks per bag */
#define FLOWBACK_SHARE   (0.3)     /* of the water that went in */
#define FLOWBACK_RATE    (25)      /* mB a tick while there is flowback */
#define SHALE_RATE       (40.0)    /* mB of oil a tick from fresh rock */
#define DISPOSAL_RATE    (100)     /* mB a tick */
#define WATER_TANK       (8000)

/* ── the tables ──────────────────────────────────────────────────────── */

typedef struct
{
	const gchar *fluid;     /* interned, or NULL for none */
	guint        mb;
	GPtrArray   *items;     /* (element-type utf8) interned item names */
	const gchar *result;    /* interned */
	guint        count;
	guint        ticks;
} Recipe;

struct _CraftIndustryTable
{
	GObject     parent_instance;

	guint       column_batch;
	guint       column_ticks;
	const gchar *trays[CRAFT_COLUMN_TRAYS];
	GHashTable *column;     /* interned crude → (interned fraction → mB) */
	guint       crack_batch;
	guint       crack_ticks;
	GHashTable *cracking;   /* interned feed → (interned product → mB) */
	GArray     *recipes;    /* (element-type Recipe) */
};

G_DEFINE_FINAL_TYPE(CraftIndustryTable, craft_industry_table, G_TYPE_OBJECT)

static void
craft_industry_table_finalize(
	GObject *object
){
	CraftIndustryTable *self = CRAFT_INDUSTRY_TABLE(object);
	guint i;

	g_hash_table_unref(self->column);
	g_hash_table_unref(self->cracking);
	for (i = 0; i < self->recipes->len; i++)
		g_ptr_array_unref(g_array_index(self->recipes, Recipe, i).items);
	g_array_unref(self->recipes);
	G_OBJECT_CLASS(craft_industry_table_parent_class)->finalize(object);
}

static void
craft_industry_table_class_init(
	CraftIndustryTableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_industry_table_finalize;
}

static void
craft_industry_table_init(
	CraftIndustryTable *self
){
	self->column = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)g_hash_table_unref);
	self->cracking = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)g_hash_table_unref);
	self->recipes = g_array_new(FALSE, TRUE, sizeof(Recipe));
	self->column_batch = 200;
	self->column_ticks = 10;
	self->crack_batch = 100;
	self->crack_ticks = 10;
}

/* a mapping of name → millibuckets (each 0..100000) */
static GHashTable *
yields_of(
	YamlMapping *m
){
	GHashTable *out = g_hash_table_new(g_direct_hash, g_direct_equal);
	guint i;

	for (i = 0; m != NULL && i < yaml_mapping_get_size(m); i++)
	{
		const gchar *key = yaml_mapping_get_key(m, i);

		g_hash_table_insert(out, (gpointer)g_intern_string(key),
		                    GUINT_TO_POINTER((guint)CLAMP(yaml_mapping_get_int_member(m, key), 0, 100000)));
	}
	return out;
}

static YamlMapping *
mapping_member(
	YamlMapping *m,
	const gchar *key
){
	return (m != NULL && yaml_mapping_has_member(m, key)) ? yaml_mapping_get_mapping_member(m, key) : NULL;
}

static guint
uint_member(
	YamlMapping *m,
	const gchar *key,
	guint        fallback,
	guint        lo,
	guint        hi
){
	if (m == NULL || !yaml_mapping_has_member(m, key))
		return fallback;
	return (guint)CLAMP(yaml_mapping_get_int_member(m, key), (gint64)lo, (gint64)hi);
}

static YamlMapping *
load_root(
	const gchar  *path,
	YamlParser   *parser,
	GError      **error
){
	g_autoptr(GError) local = NULL;
	YamlNode *root;

	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: not a mapping", path);
		return NULL;
	}
	return yaml_node_get_mapping(root);
}

/**
 * craft_industry_table_load:
 * @refining_path: (nullable) (type filename): refining.yaml (its column and
 *   cracking); %NULL for the data directory's
 * @chemistry_path: (nullable) (type filename): chemistry.yaml; %NULL for
 *   the data directory's
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the tables, or %NULL with @error
 */
CraftIndustryTable *
craft_industry_table_load(
	const gchar  *refining_path,
	const gchar  *chemistry_path,
	GError      **error
){
	g_autoptr(CraftIndustryTable) self = g_object_new(CRAFT_TYPE_INDUSTRY_TABLE, NULL);
	g_autoptr(YamlParser) rp = yaml_parser_new();
	g_autoptr(YamlParser) cp = yaml_parser_new();
	g_autofree gchar *rdef = NULL;
	g_autofree gchar *cdef = NULL;
	YamlMapping *top;
	YamlMapping *column;
	YamlMapping *cracking;
	YamlMapping *m;
	YamlSequence *seq;
	guint i;

	if (refining_path == NULL)
		refining_path = rdef = g_build_filename(craft_get_data_dir(), "refining.yaml", NULL);
	if (chemistry_path == NULL)
		chemistry_path = cdef = g_build_filename(craft_get_data_dir(), "chemistry.yaml", NULL);

	/* 1. the column: batch, ticks, the trays bottom to top, yields per crude */
	top = load_root(refining_path, rp, error);
	if (top == NULL)
		return NULL;
	column = mapping_member(top, "column");
	if (column == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: no column", refining_path);
		return NULL;
	}
	self->column_batch = uint_member(column, "batch", 200, 1, 100000);
	self->column_ticks = uint_member(column, "ticks", 10, 1, 72000);
	seq = yaml_mapping_has_member(column, "trays") ? yaml_mapping_get_sequence_member(column, "trays") : NULL;
	if (seq == NULL || yaml_sequence_get_length(seq) != CRAFT_COLUMN_TRAYS)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: column.trays must name %d fractions", refining_path,
		            CRAFT_COLUMN_TRAYS);
		return NULL;
	}
	for (i = 0; i < CRAFT_COLUMN_TRAYS; i++)
		self->trays[i] = g_intern_string(yaml_sequence_get_string_element(seq, i));
	m = mapping_member(column, "grades");
	for (i = 0; m != NULL && i < yaml_mapping_get_size(m); i++)
	{
		const gchar *crude = yaml_mapping_get_key(m, i);

		g_hash_table_insert(self->column, (gpointer)g_intern_string(crude), yields_of(mapping_member(m, crude)));
	}

	/* 2. the cracker */
	cracking = mapping_member(top, "cracking");
	self->crack_batch = uint_member(cracking, "batch", 100, 1, 100000);
	self->crack_ticks = uint_member(cracking, "ticks", 10, 1, 72000);
	m = mapping_member(cracking, "feeds");
	for (i = 0; m != NULL && i < yaml_mapping_get_size(m); i++)
	{
		const gchar *feed = yaml_mapping_get_key(m, i);

		g_hash_table_insert(self->cracking, (gpointer)g_intern_string(feed), yields_of(mapping_member(m, feed)));
	}

	/* 3. chemistry */
	top = load_root(chemistry_path, cp, error);
	if (top == NULL)
		return NULL;
	seq = yaml_mapping_has_member(top, "recipes") ? yaml_mapping_get_sequence_member(top, "recipes") : NULL;
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq); i++)
	{
		YamlMapping *r = yaml_sequence_get_mapping_element(seq, i);
		YamlSequence *items;
		const gchar *fluid;
		const gchar *result;
		Recipe rec;
		guint j;

		memset(&rec, 0, sizeof(rec));
		result = (r != NULL && yaml_mapping_has_member(r, "result")) ? yaml_mapping_get_string_member(r, "result") : NULL;
		if (result == NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: recipe %u has no result", chemistry_path, i);
			return NULL;
		}
		fluid = yaml_mapping_has_member(r, "fluid") ? yaml_mapping_get_string_member(r, "fluid") : NULL;
		rec.fluid = (fluid != NULL && fluid[0] != '\0') ? g_intern_string(fluid) : NULL;
		rec.mb = uint_member(r, "mb", 0, 0, FEED_TANK);
		rec.result = g_intern_string(result);
		rec.count = uint_member(r, "count", 1, 1, 64);
		rec.ticks = uint_member(r, "ticks", 40, 1, 72000);
		rec.items = g_ptr_array_new();
		items = yaml_mapping_has_member(r, "items") ? yaml_mapping_get_sequence_member(r, "items") : NULL;
		for (j = 0; items != NULL && j < yaml_sequence_get_length(items) && j < 2; j++)
			g_ptr_array_add(rec.items, (gpointer)g_intern_string(yaml_sequence_get_string_element(items, j)));
		g_array_append_val(self->recipes, rec);
	}
	return g_steal_pointer(&self);
}

/**
 * craft_industry_table_get_default:
 *
 * The game's tables, loaded once for the process; %NULL (with a message,
 * once) when they cannot be read.
 *
 * Returns: (transfer none) (nullable): the tables
 */
CraftIndustryTable *
craft_industry_table_get_default(void)
{
	static gsize once = 0;
	static CraftIndustryTable *table = NULL;

	if (g_once_init_enter(&once))
	{
		g_autoptr(GError) error = NULL;

		table = craft_industry_table_load(NULL, NULL, &error);
		if (table == NULL)
			g_message("industry: %s (columns, crackers and chemical plants stay idle)", error->message);
		g_once_init_leave(&once, 1);
	}
	return table;
}

/**
 * craft_industry_table_column_yields:
 * @self: the tables
 * @crude: a crude fluid
 *
 * Returns: (transfer none) (nullable) (element-type utf8 guint): what a
 *   column makes of a batch of @crude (each fraction and "residue")
 */
GHashTable *
craft_industry_table_column_yields(
	CraftIndustryTable *self,
	const gchar        *crude
){
	g_return_val_if_fail(CRAFT_IS_INDUSTRY_TABLE(self), NULL);
	return (crude != NULL) ? g_hash_table_lookup(self->column, g_intern_string(crude)) : NULL;
}

/**
 * craft_industry_table_get_tray:
 * @self: the tables
 * @index: 0 (the lowest) .. %CRAFT_COLUMN_TRAYS - 1
 *
 * Returns: (nullable): the fraction that tray gives off
 */
const gchar *
craft_industry_table_get_tray(
	CraftIndustryTable *self,
	guint               index
){
	g_return_val_if_fail(CRAFT_IS_INDUSTRY_TABLE(self), NULL);
	return (index < CRAFT_COLUMN_TRAYS) ? self->trays[index] : NULL;
}

/**
 * craft_industry_table_cracking_yields:
 * @self: the tables
 * @feed: a fluid
 *
 * Returns: (transfer none) (nullable) (element-type utf8 guint): what a
 *   cracker makes of a batch of @feed
 */
GHashTable *
craft_industry_table_cracking_yields(
	CraftIndustryTable *self,
	const gchar        *feed
){
	g_return_val_if_fail(CRAFT_IS_INDUSTRY_TABLE(self), NULL);
	return (feed != NULL) ? g_hash_table_lookup(self->cracking, g_intern_string(feed)) : NULL;
}

/**
 * craft_industry_table_get_n_recipes:
 * @self: the tables
 *
 * Returns: how many chemical plant recipes there are
 */
guint
craft_industry_table_get_n_recipes(
	CraftIndustryTable *self
){
	g_return_val_if_fail(CRAFT_IS_INDUSTRY_TABLE(self), 0);
	return self->recipes->len;
}

/* ── the plant ───────────────────────────────────────────────────────── */

struct _CraftPlant
{
	CraftBlockEntity   parent_instance;

	CraftPlantKind     kind;
	CraftItemRegistry *items;      /* (owned) */
	CraftPowerFlow     flow;
	gdouble            wanted;

	const gchar       *feed;       /* interned input fluid, NULL when empty */
	guint              feed_mb;
	GHashTable        *products;   /* interned fluid → GUINT mB waiting to go out */
	guint              progress;   /* ticks into the batch or recipe */
	guint              batches;    /* finished since its tick last told the air (0.47) */
	guint              residue;    /* a column's residue, mB */
	const gchar       *status;     /* what stops it, for its window (static) */

	/* a fracking rig */
	CraftFrackPhase    phase;
	guint              phase_ticks;
	gboolean           looked;
	gboolean           has_play;
	CraftShalePlay     play;
	gdouble            remaining;  /* of its sector, 0..1 */
	gdouble            carry;      /* fractional mB */
	guint              water_used;
	guint              flowback_left;

	guint              running;
};

static void craft_plant_power_init (CraftPowerDeviceInterface *iface);
static void craft_plant_fluid_init (CraftFluidHandlerInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftPlant, craft_plant, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_plant_power_init)
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_FLUID_HANDLER, craft_plant_fluid_init))

static const gchar *const block_of_kind[] = {
	"distillation_column", "cracker", "chemical_plant", "frack_rig", "disposal_well"
};

static const CraftPowerSpec *
plant_spec(
	CraftPlant *self
){
	CraftPowerTable *table = craft_power_table_get_default();

	return (table != NULL) ? craft_power_table_get_spec(table, block_of_kind[self->kind]) : NULL;
}

static guint
product(
	CraftPlant  *self,
	const gchar *fluid
){
	return GPOINTER_TO_UINT(g_hash_table_lookup(self->products, fluid));
}

static void
add_product(
	CraftPlant  *self,
	const gchar *fluid,
	guint        mb
){
	if (fluid == NULL || mb == 0)
		return;
	g_hash_table_insert(self->products, (gpointer)fluid, GUINT_TO_POINTER(MIN(product(self, fluid) + mb, (guint)PRODUCT_TANK)));
}

/* room for every yield of a batch (residue aside) */
static gboolean
room_for(
	CraftPlant *self,
	GHashTable *yields
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	g_hash_table_iter_init(&iter, yields);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (g_strcmp0(k, "residue") != 0 && product(self, k) + GPOINTER_TO_UINT(v) > PRODUCT_TANK)
			return FALSE;
	return TRUE;
}

/* the first chemistry recipe the plant has everything for, or NULL */
static const Recipe *
ready_recipe(
	CraftPlant *self
){
	CraftIndustryTable *t = craft_industry_table_get_default();
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	guint i;

	if (t == NULL || inv == NULL)
		return NULL;
	for (i = 0; i < t->recipes->len; i++)
	{
		const Recipe *r = &g_array_index(t->recipes, Recipe, i);
		const CraftItemStack *out = craft_inventory_get(inv, 2);
		guint16 result = craft_item_registry_lookup(self->items, r->result);
		guint j;
		gboolean ok = TRUE;

		if (r->fluid != NULL && (self->feed != r->fluid || self->feed_mb < r->mb))
			continue;
		for (j = 0; j < r->items->len && ok; j++)
		{
			guint16 need = craft_item_registry_lookup(self->items, g_ptr_array_index(r->items, j));
			const CraftItemStack *a = craft_inventory_get(inv, 0);
			const CraftItemStack *b = craft_inventory_get(inv, 1);

			/* two of a kind need two stacks or two items in one */
			ok = need != 0 && ((!craft_item_stack_is_empty(a) && a->item == need) || (!craft_item_stack_is_empty(b) && b->item == need));
		}
		if (!ok || result == 0)
			continue;
		if (!craft_item_stack_is_empty(out) && (out->item != result || out->count + r->count > 64))
			continue;
		return r;
	}
	return NULL;
}

/* ── CraftPowerDevice ────────────────────────────────────────────────── */

static guint
plant_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	const CraftPowerSpec *spec = plant_spec(CRAFT_PLANT(dev));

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
plant_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	CraftPlant *self = CRAFT_PLANT(dev);
	const CraftPowerSpec *spec = plant_spec(self);
	CraftIndustryTable *t = craft_industry_table_get_default();
	gdouble w = 0.0;

	(void)port;
	(void)dt;
	if (spec == NULL || t == NULL || !craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(dev)))
	{
		self->wanted = 0.0;
		return 0.0;
	}
	switch (self->kind)
	{
	case CRAFT_PLANT_COLUMN:
		if (self->feed != NULL && self->feed_mb >= t->column_batch)
			w = spec->watts;
		break;
	case CRAFT_PLANT_CRACKER:
		if (self->feed != NULL && self->feed_mb >= t->crack_batch)
			w = spec->watts;
		break;
	case CRAFT_PLANT_CHEMICAL:
		if (ready_recipe(self) != NULL)
			w = spec->watts;
		break;
	case CRAFT_PLANT_FRACK:
		/* drilling and fracking take everything; producing, the pumps a quarter */
		if (self->has_play && (self->phase == CRAFT_FRACK_DRILLING || self->phase == CRAFT_FRACK_FRACKING))
			w = spec->watts;
		else if (self->has_play && self->phase == CRAFT_FRACK_PRODUCING && self->remaining > 0.0)
			w = spec->watts * 0.25;
		break;
	case CRAFT_PLANT_DISPOSAL:
		if (self->feed_mb > 0)
			w = spec->watts;
		break;
	}
	self->wanted = w;
	return w;
}

static void
plant_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	(void)port;
	(void)dt;
	CRAFT_PLANT(dev)->flow = *flow;
}

static void
craft_plant_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = plant_ports;
	iface->want = plant_want;
	iface->settle = plant_settle;
}

/* powered this tick (90 % of what it wanted); always without a power table */
static gboolean
powered(
	CraftPlant *self
){
	if (plant_spec(self) == NULL)
		return TRUE;
	return self->wanted > 0.0 && self->flow.given >= self->wanted * 0.9;
}

/* ── CraftFluidHandler ───────────────────────────────────────────────── */

static gboolean
takes(
	CraftPlant  *self,
	const gchar *fluid
){
	CraftIndustryTable *t = craft_industry_table_get_default();
	guint i;

	if (t == NULL || fluid == NULL)
		return FALSE;
	switch (self->kind)
	{
	case CRAFT_PLANT_COLUMN:
		return g_hash_table_contains(t->column, fluid);
	case CRAFT_PLANT_CRACKER:
		return g_hash_table_contains(t->cracking, fluid);
	case CRAFT_PLANT_CHEMICAL:
		for (i = 0; i < t->recipes->len; i++)
			if (g_array_index(t->recipes, Recipe, i).fluid == fluid)
				return TRUE;
		return FALSE;
	case CRAFT_PLANT_FRACK:
		return g_strcmp0(fluid, "water") == 0;
	case CRAFT_PLANT_DISPOSAL:
		return g_strcmp0(fluid, "flowback") == 0;
	default:
		return FALSE;
	}
}

static guint
plant_fill(
	CraftFluidHandler *h,
	const gchar       *fluid,
	guint              amount,
	gboolean           simulate
){
	CraftPlant *self = CRAFT_PLANT(h);
	guint cap = (self->kind == CRAFT_PLANT_FRACK) ? WATER_TANK : FEED_TANK;
	guint took;

	fluid = g_intern_string(fluid);
	if (!takes(self, fluid) || (self->feed != NULL && self->feed != fluid && self->feed_mb > 0))
		return 0;
	took = MIN(amount, cap - MIN(cap, self->feed_mb));
	if (took > 0 && !simulate)
	{
		self->feed = fluid;
		self->feed_mb += took;
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	}
	return took;
}

static gboolean
plant_is_storage(
	CraftFluidHandler *h
){
	(void)h;
	return FALSE;
}

static void
craft_plant_fluid_init(
	CraftFluidHandlerInterface *iface
){
	iface->fill = plant_fill;
	iface->is_storage = plant_is_storage;
}

/* ── the work ────────────────────────────────────────────────────────── */

static void
use_feed(
	CraftPlant *self,
	guint       mb
){
	self->feed_mb -= MIN(mb, self->feed_mb);
	if (self->feed_mb == 0)
		self->feed = NULL;
}

/* pushes everything waiting from @at (its own block, or a tray) */
static gboolean
push_product(
	CraftPlant      *self,
	CraftEntityTick *ctx,
	const gchar     *fluid,
	gint             x,
	gint             y,
	gint             z
){
	guint have = product(self, fluid);
	guint given;

	if (have == 0 || ctx == NULL)
		return FALSE;
	given = craft_entity_tick_push_fluid_at(ctx, CRAFT_BLOCK_ENTITY(self), x, y, z, fluid, MIN(have, (guint)PUSH_PER_TICK));
	if (given == 0)
		return FALSE;
	g_hash_table_insert(self->products, (gpointer)fluid, GUINT_TO_POINTER(have - given));
	return TRUE;
}

static gboolean
tick_column(
	CraftPlant      *self,
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z
){
	CraftIndustryTable *t = craft_industry_table_get_default();
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	GHashTable *yields = craft_industry_table_column_yields(t, self->feed);
	gboolean changed = FALSE;
	guint i;

	/* 1. the trays must stand on the base, all five */
	for (i = 0; ctx != NULL && i < CRAFT_COLUMN_TRAYS; i++)
	{
		if (!craft_entity_tick_block_is(ctx, x, y + 1 + (gint)i, z, "distillation_tray"))
		{
			self->status = "needs five distillation trays stacked on it";
			return FALSE;
		}
	}
	self->status = (yields == NULL) ? "crude, by pipe" : NULL;

	/* 2. a batch: heat the crude, the fractions to their trays, the residue down */
	if (yields != NULL && self->feed_mb >= t->column_batch && powered(self) && room_for(self, yields))
	{
		self->running = RUN_HOLD;
		if (++self->progress >= t->column_ticks)
		{
			GHashTableIter iter;
			gpointer k;
			gpointer v;

			self->progress = 0;
			self->batches++;
			use_feed(self, t->column_batch);
			g_hash_table_iter_init(&iter, yields);
			while (g_hash_table_iter_next(&iter, &k, &v))
			{
				if (g_strcmp0(k, "residue") == 0)
					self->residue += GPOINTER_TO_UINT(v);
				else
					add_product(self, k, GPOINTER_TO_UINT(v));
			}
		}
		changed = TRUE;
	}

	/* 3. residue leaves as bitumen */
	while (inv != NULL && self->residue >= RESIDUE_PER_ITEM)
	{
		const CraftItemStack *st = craft_inventory_get(inv, 0);
		guint16 bitumen = craft_item_registry_lookup(self->items, "bitumen");
		CraftItemStack more = { bitumen, 1, 0, 0 };

		if (bitumen == 0 || (!craft_item_stack_is_empty(st) && (st->item != bitumen || st->count >= 64)))
			break;
		if (!craft_item_stack_is_empty(st))
			more.count = (guint16)(st->count + 1);
		craft_inventory_set(inv, 0, &more);
		self->residue -= RESIDUE_PER_ITEM;
		changed = TRUE;
	}

	/* 4. each fraction out through its own tray's pipes */
	for (i = 0; ctx != NULL && i < CRAFT_COLUMN_TRAYS; i++)
		changed |= push_product(self, ctx, t->trays[i], x, y + 1 + (gint)i, z);
	return changed;
}

static gboolean
tick_cracker(
	CraftPlant      *self,
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z
){
	CraftIndustryTable *t = craft_industry_table_get_default();
	GHashTable *yields = craft_industry_table_cracking_yields(t, self->feed);
	gboolean changed = FALSE;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	self->status = (yields == NULL) ? "heavy oil or diesel, by pipe from a refinery or a column" : NULL;
	if (yields != NULL && self->feed_mb >= t->crack_batch && powered(self) && room_for(self, yields))
	{
		self->running = RUN_HOLD;
		if (++self->progress >= t->crack_ticks)
		{
			self->progress = 0;
			self->batches++;
			use_feed(self, t->crack_batch);
			g_hash_table_iter_init(&iter, yields);
			while (g_hash_table_iter_next(&iter, &k, &v))
				add_product(self, k, GPOINTER_TO_UINT(v));
		}
		changed = TRUE;
	}
	{
		g_autoptr(GList) keys = g_hash_table_get_keys(self->products);
		GList *l;

		for (l = keys; l != NULL; l = l->next)
			changed |= push_product(self, ctx, l->data, x, y, z);
	}
	return changed;
}

static gboolean
tick_chemical(
	CraftPlant *self
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	const Recipe *r = ready_recipe(self);
	guint j;

	/* (0.117: "what a recipe needs" told nobody what that was) */
	if (r != NULL)
		self->status = NULL;
	else if (!craft_item_stack_is_empty(craft_inventory_get(inv, 2)) && self->feed_mb > 0)
		self->status = "what it made to be taken out";
	else if (self->feed_mb == 0)
		self->status = "ethylene, by pipe from a cracker; with sulfur in it makes rubber, else plastic";
	else
		self->status = "more ethylene";
	if (r == NULL)
	{
		if (self->progress == 0)
			return FALSE;
		self->progress = 0;
		return TRUE;
	}
	if (!powered(self))
		return FALSE;
	self->running = RUN_HOLD;
	if (++self->progress < r->ticks)
		return TRUE;
	self->progress = 0;
	self->batches++;
	if (r->fluid != NULL)
		use_feed(self, r->mb);
	for (j = 0; j < r->items->len; j++)
	{
		guint16 need = craft_item_registry_lookup(self->items, g_ptr_array_index(r->items, j));
		guint slot = (!craft_item_stack_is_empty(craft_inventory_get(inv, 0)) && craft_inventory_get(inv, 0)->item == need) ? 0 : 1;
		CraftItemStack st = *craft_inventory_get(inv, slot);

		st.count--;
		craft_inventory_set(inv, slot, st.count > 0 ? &st : NULL);
	}
	{
		const CraftItemStack *out = craft_inventory_get(inv, 2);
		CraftItemStack made = { craft_item_registry_lookup(self->items, r->result), (guint16)r->count, 0, 0 };

		if (!craft_item_stack_is_empty(out))
			made.count = (guint16)(out->count + r->count);
		craft_inventory_set(inv, 2, &made);
	}
	return TRUE;
}

static gboolean
tick_frack(
	CraftPlant      *self,
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	gboolean changed = FALSE;

	/* 1. the first tick: is there shale under it? */
	if (!self->looked && ctx != NULL)
	{
		self->looked = TRUE;
		self->has_play = craft_entity_tick_shale_under(ctx, x, z, &self->play);
		if (self->has_play && self->phase == CRAFT_FRACK_IDLE)
		{
			self->phase = CRAFT_FRACK_DRILLING;
			self->remaining = 1.0;
		}
		changed = TRUE;
	}
	if (!self->has_play)
	{
		self->status = "no shale under here (a prospector finds it)";
		return changed;
	}
	self->status = NULL;

	switch (self->phase)
	{
	case CRAFT_FRACK_DRILLING:
		/* 2. down to the layer and along it */
		if (powered(self))
		{
			self->running = RUN_HOLD;
			if (++self->phase_ticks >= DRILL_TICKS)
			{
				self->phase = CRAFT_FRACK_FRACKING;
				self->phase_ticks = 0;
			}
			changed = TRUE;
		}
		else
			self->status = "drilling: needs power (400-500 V AC)";
		break;
	case CRAFT_FRACK_FRACKING:
		/* 3. water and sand at high pressure into the rock */
		{
			const CraftItemStack *sand = craft_inventory_get(inv, 0);
			guint16 frac = craft_item_registry_lookup(self->items, "frac_sand");
			gboolean need_sand = (self->phase_ticks % FRAC_SAND_EVERY) == 0;

			if (self->feed_mb < FRAC_WATER)
				self->status = "fracking: needs water by pipe";
			else if (need_sand && (craft_item_stack_is_empty(sand) || sand->item != frac))
				self->status = "fracking: needs frac sand";
			else if (!powered(self))
				self->status = "fracking: needs power";
			else
			{
				if (need_sand)
				{
					CraftItemStack st = *sand;

					st.count--;
					craft_inventory_set(inv, 0, st.count > 0 ? &st : NULL);
				}
				use_feed(self, FRAC_WATER);
				self->water_used += FRAC_WATER;
				self->running = RUN_HOLD;
				if (++self->phase_ticks >= FRAC_TICKS)
				{
					self->phase = CRAFT_FRACK_PRODUCING;
					self->phase_ticks = 0;
					self->flowback_left = (guint)(self->water_used * FLOWBACK_SHARE);
				}
				changed = TRUE;
			}
		}
		break;
	case CRAFT_FRACK_PRODUCING:
		/* 4. oil and gas, falling off with what is left; flowback first */
		if (product(self, "flowback") >= PRODUCT_TANK)
			self->status = "flowback has nowhere to go: pipe it to a disposal well";
		else if (!powered(self))
			self->status = (self->remaining <= 0.0) ? "the rock is spent" : "producing: needs power";
		else if (ctx != NULL)
		{
			guint64 want;
			guint64 got;
			const gchar *crude = g_intern_static_string("sweet_crude");
			const gchar *gas = g_intern_static_string("natural_gas");

			self->carry += SHALE_RATE * self->remaining * self->remaining;
			want = (guint64)self->carry;
			want = MIN(want, (guint64)(PRODUCT_TANK - MIN(product(self, crude), (guint)PRODUCT_TANK)));
			got = (want > 0) ? craft_entity_tick_pump_shale(ctx, &self->play, x, z, want, &self->remaining) : 0;
			self->carry -= (gdouble)want;
			add_product(self, crude, (guint)got);
			add_product(self, gas, (guint)(got * self->play.gas_ratio));
			if (self->flowback_left > 0)
			{
				guint fb = MIN(self->flowback_left, (guint)FLOWBACK_RATE);

				add_product(self, g_intern_static_string("flowback"), fb);
				self->flowback_left -= fb;
			}
			if (got > 0)
				self->running = RUN_HOLD;
			changed = TRUE;
		}
		break;
	default:
		break;
	}
	changed |= push_product(self, ctx, g_intern_static_string("sweet_crude"), x, y, z);
	changed |= push_product(self, ctx, g_intern_static_string("natural_gas"), x, y, z);
	changed |= push_product(self, ctx, g_intern_static_string("flowback"), x, y, z);
	return changed;
}

static gboolean
tick_disposal(
	CraftPlant *self
){
	if (self->feed_mb == 0)
	{
		self->status = "flowback";
		return FALSE;
	}
	self->status = NULL;
	if (!powered(self))
	{
		self->status = "needs power";
		return FALSE;
	}
	use_feed(self, DISPOSAL_RATE);
	self->running = RUN_HOLD;
	return TRUE;
}

static void
craft_plant_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftPlant *self = CRAFT_PLANT(entity);
	gboolean changed = FALSE;
	gint x;
	gint y;
	gint z;

	if (craft_industry_table_get_default() == NULL)
		return;
	craft_block_entity_get_position(entity, &x, &y, &z);
	switch (self->kind)
	{
	case CRAFT_PLANT_COLUMN:
		changed = tick_column(self, ctx, x, y, z);
		break;
	case CRAFT_PLANT_CRACKER:
		changed = tick_cracker(self, ctx, x, y, z);
		break;
	case CRAFT_PLANT_CHEMICAL:
		changed = tick_chemical(self);
		break;
	case CRAFT_PLANT_FRACK:
		changed = tick_frack(self, ctx, x, y, z);
		/* a rig at work pollutes every tick it runs */
		if (self->running > 0 && changed)
			self->batches++;
		break;
	case CRAFT_PLANT_DISPOSAL:
		changed = tick_disposal(self);
		break;
	}
	/* the air (0.47): what it finished, by its block (data/pollution.yaml) */
	if (self->batches > 0)
	{
		static const gchar *const blocks[] = { "distillation_column", "cracker", "chemical_plant", "frack_rig", "disposal_well" };

		craft_pollution_from_machine(entity, ctx, (guint)self->kind < G_N_ELEMENTS(blocks) ? blocks[self->kind] : NULL,
		                             self->batches);
		self->batches = 0;
	}
	if (self->running > 0)
		self->running--;
	if (changed)
		craft_block_entity_changed(entity);
}

/* ── saving, the window ──────────────────────────────────────────────── */

static void
craft_plant_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftPlant *self = CRAFT_PLANT(entity);
	GVariantBuilder products;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	CRAFT_BLOCK_ENTITY_CLASS(craft_plant_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "feed", "s", self->feed != NULL ? self->feed : "");
	g_variant_dict_insert(state, "feed-mb", "u", self->feed_mb);
	g_variant_builder_init(&products, G_VARIANT_TYPE("a{su}"));
	g_hash_table_iter_init(&iter, self->products);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (GPOINTER_TO_UINT(v) > 0)
			g_variant_builder_add(&products, "{su}", (const gchar *)k, GPOINTER_TO_UINT(v));
	g_variant_dict_insert_value(state, "products", g_variant_builder_end(&products));
	g_variant_dict_insert(state, "progress", "u", self->progress);
	g_variant_dict_insert(state, "residue", "u", self->residue);
	g_variant_dict_insert(state, "phase", "u", (guint)self->phase);
	g_variant_dict_insert(state, "phase-ticks", "u", self->phase_ticks);
	g_variant_dict_insert(state, "water-used", "u", self->water_used);
	g_variant_dict_insert(state, "flowback-left", "u", self->flowback_left);
}

static void
craft_plant_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftPlant *self = CRAFT_PLANT(entity);
	g_autoptr(GVariant) products = NULL;
	const gchar *feed = NULL;
	guint phase = 0;

	CRAFT_BLOCK_ENTITY_CLASS(craft_plant_parent_class)->load(entity, state);
	if (g_variant_lookup(state, "feed", "&s", &feed) && feed != NULL && feed[0] != '\0' && takes(self, g_intern_string(feed)))
		self->feed = g_intern_string(feed);
	g_variant_lookup(state, "feed-mb", "u", &self->feed_mb);
	if (self->feed == NULL)
		self->feed_mb = 0;
	self->feed_mb = MIN(self->feed_mb, (guint)MAX(FEED_TANK, WATER_TANK));
	products = g_variant_lookup_value(state, "products", G_VARIANT_TYPE("a{su}"));
	if (products != NULL)
	{
		GVariantIter iter;
		const gchar *k;
		guint mb;

		g_variant_iter_init(&iter, products);
		while (g_variant_iter_next(&iter, "{&su}", &k, &mb) && g_hash_table_size(self->products) < 16)
			add_product(self, g_intern_string(k), mb);
	}
	g_variant_lookup(state, "progress", "u", &self->progress);
	g_variant_lookup(state, "residue", "u", &self->residue);
	g_variant_lookup(state, "phase", "u", &phase);
	g_variant_lookup(state, "phase-ticks", "u", &self->phase_ticks);
	g_variant_lookup(state, "water-used", "u", &self->water_used);
	g_variant_lookup(state, "flowback-left", "u", &self->flowback_left);
	/* never trust numbers from disk */
	self->phase = (phase <= CRAFT_FRACK_PRODUCING) ? (CraftFrackPhase)phase : CRAFT_FRACK_IDLE;
	self->progress = MIN(self->progress, 72000u);
	self->residue = MIN(self->residue, 64u * RESIDUE_PER_ITEM);
	self->phase_ticks = MIN(self->phase_ticks, (guint)MAX(DRILL_TICKS, FRAC_TICKS));
	self->water_used = MIN(self->water_used, (guint)(FRAC_TICKS * FRAC_WATER));
	self->flowback_left = MIN(self->flowback_left, (guint)(FRAC_TICKS * FRAC_WATER));
	/* a rig looks for its shale again (and keeps its phase) */
	self->looked = FALSE;
}

static gboolean
craft_plant_accepts(
	CraftBlockEntity *entity,
	guint             slot,
	guint16           item
){
	CraftPlant *self = CRAFT_PLANT(entity);
	const CraftItemDef *def = craft_item_registry_get(self->items, item);

	if (def == NULL)
		return FALSE;
	switch (self->kind)
	{
	case CRAFT_PLANT_FRACK:
		return slot == 0 && g_strcmp0(def->name, "frac_sand") == 0;
	case CRAFT_PLANT_CHEMICAL:
		return slot < 2;
	default:
		return FALSE;   /* a column's bitumen only comes out */
	}
}

static void
bar(
	GVariantDict *props,
	const gchar  *label,
	gdouble       fraction
){
	g_autofree gchar *key = g_strdup_printf("bar:%s", label);

	g_variant_dict_insert(props, key, "d", CLAMP(fraction, 0.0, 1.0));
}

static void
craft_plant_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftPlant *self = CRAFT_PLANT(entity);
	const CraftPowerSpec *spec = plant_spec(self);
	g_autofree gchar *power = NULL;
	g_autofree gchar *feed = NULL;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	if (spec != NULL)
	{
		/* (0.117: cracker, column and chemical plant were all called "Plant") */
		g_variant_dict_insert(props, "title", "s", spec->label);
		if (self->flow.fault != CRAFT_POWER_FAULT_NONE && self->flow.fault != CRAFT_POWER_FAULT_OVERLOAD)
			power = g_strdup_printf("Power: %s (needs %.0f-%.0f V AC)", craft_power_fault_to_string(self->flow.fault),
			                        spec->min_voltage, spec->max_voltage);
		else
			power = g_strdup_printf("Power %.1f of %.1f kW at %.0f V", self->flow.given / 1000.0, spec->watts / 1000.0,
			                        self->flow.voltage);
		bar(props, power, spec->watts > 0.0 ? self->flow.given / spec->watts : 0.0);
	}
	feed = g_strdup_printf("%s %u mB", self->feed != NULL ? self->feed : (self->kind == CRAFT_PLANT_FRACK ? "water" : "input"),
	                       self->feed_mb);
	bar(props, feed, (gdouble)self->feed_mb / (self->kind == CRAFT_PLANT_FRACK ? WATER_TANK : FEED_TANK));
	g_hash_table_iter_init(&iter, self->products);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		g_autofree gchar *line = NULL;

		if (GPOINTER_TO_UINT(v) == 0)
			continue;
		line = g_strdup_printf("%s %u mB", (const gchar *)k, GPOINTER_TO_UINT(v));
		bar(props, line, (gdouble)GPOINTER_TO_UINT(v) / PRODUCT_TANK);
	}
	if (self->kind == CRAFT_PLANT_FRACK && self->has_play)
	{
		static const gchar *const names[] = { "idle", "drilling", "fracking", "producing" };
		g_autofree gchar *phase = g_strdup_printf("%s (%u ticks), %.0f %% of its rock left", names[self->phase],
		                                          self->phase_ticks, self->remaining * 100.0);

		bar(props, phase, self->phase == CRAFT_FRACK_DRILLING ? (gdouble)self->phase_ticks / DRILL_TICKS
		                  : self->phase == CRAFT_FRACK_FRACKING ? (gdouble)self->phase_ticks / FRAC_TICKS : self->remaining);
	}
	/* it has all it needs but not the watts: the bar above says how many, and
	 * nobody took it for the reason (0.117) */
	if (self->status == NULL && self->wanted > 0.0 && !powered(self))
		self->status = "enough power, nine tenths of what it takes";
	if (self->status != NULL)
	{
		g_autofree gchar *line = g_strdup_printf("Waiting: %s", self->status);

		bar(props, line, 0.0);
	}
}

static guint16
craft_plant_block_state(
	CraftBlockEntity *entity
){
	return CRAFT_PLANT(entity)->running > 0 ? CRAFT_MACHINE_STATE_RUNNING : 0;
}

static void
craft_plant_finalize(
	GObject *object
){
	CraftPlant *self = CRAFT_PLANT(object);

	g_hash_table_unref(self->products);
	g_clear_object(&self->items);
	G_OBJECT_CLASS(craft_plant_parent_class)->finalize(object);
}

static void
craft_plant_class_init(
	CraftPlantClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = craft_plant_finalize;
	be->kind = "plant";
	be->tick = craft_plant_tick;
	be->save = craft_plant_save;
	be->load = craft_plant_load;
	be->accepts = craft_plant_accepts;
	be->describe = craft_plant_describe;
	be->block_state = craft_plant_block_state;
}

static void
craft_plant_init(
	CraftPlant *self
){
	self->products = g_hash_table_new(g_direct_hash, g_direct_equal);
}

/**
 * craft_plant_new_for_block:
 * @block: a block name
 * @items: the item registry
 *
 * Returns: (transfer full) (nullable): the plant @block is, or %NULL
 */
CraftBlockEntity *
craft_plant_new_for_block(
	const gchar       *block,
	CraftItemRegistry *items
){
	CraftPlant *self;
	guint i;
	guint slots[] = { 1, 0, 3, 1, 0 };

	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(items), NULL);
	for (i = 0; i < G_N_ELEMENTS(block_of_kind); i++)
	{
		if (g_strcmp0(block, block_of_kind[i]) != 0)
			continue;
		self = g_object_new(CRAFT_TYPE_PLANT, NULL);
		self->kind = (CraftPlantKind)i;
		self->items = g_object_ref(items);
		if (slots[i] > 0)
			craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(self), craft_inventory_new(slots[i], items));
		return CRAFT_BLOCK_ENTITY(self);
	}
	return NULL;
}

/**
 * craft_plant_get_kind:
 * @self: a plant
 *
 * Returns: what it is
 */
CraftPlantKind
craft_plant_get_kind(
	CraftPlant *self
){
	g_return_val_if_fail(CRAFT_IS_PLANT(self), CRAFT_PLANT_COLUMN);
	return self->kind;
}

/**
 * craft_plant_get_amount:
 * @self: a plant
 * @fluid: its input or one of its products
 *
 * Returns: millibuckets of @fluid in it (waiting to go out, or its feed)
 */
guint
craft_plant_get_amount(
	CraftPlant  *self,
	const gchar *fluid
){
	g_return_val_if_fail(CRAFT_IS_PLANT(self), 0);
	fluid = g_intern_string(fluid);
	if (fluid == self->feed)
		return self->feed_mb;
	return product(self, fluid);
}

/**
 * craft_plant_get_phase:
 * @self: a fracking rig
 *
 * Returns: where it is in its work
 */
CraftFrackPhase
craft_plant_get_phase(
	CraftPlant *self
){
	g_return_val_if_fail(CRAFT_IS_PLANT(self), CRAFT_FRACK_IDLE);
	return self->phase;
}
