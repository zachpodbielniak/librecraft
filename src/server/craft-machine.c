/* craft-machine.c - energy, fluids and the industrial machines
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The oil chain as block entities:
 *
 *   combustion_generator  burns any fuel into energy and pushes it down
 *                         cables;
 *   pumpjack              spends energy lifting crude from the reservoir
 *                         under it (the grade decides which crude fluid)
 *                         and pushes it down pipes;
 *   tank                  stores one fluid, feeds machines (never other
 *                         tanks) and fills empty canisters;
 *   refinery              spends energy splitting crude into products by
 *                         data/refining.yaml and pushes them to tanks.
 *
 * Energy and fluids move only by pushing: a producer offers what it has
 * through the tick context, which finds the handlers its cables or pipes
 * reach and shares it among them.  Fluids are interned strings, so names
 * compare by pointer.  Units: energy in "E", fluids in millibuckets.
 */

#include "librecraft.h"

#include <yaml-glib.h>

/* ── interfaces ──────────────────────────────────────────────────────── */

G_DEFINE_INTERFACE(CraftEnergyHandler, craft_energy_handler, G_TYPE_OBJECT)

static void
craft_energy_handler_default_init(
	CraftEnergyHandlerInterface *iface
){
	(void)iface;
}

/**
 * craft_energy_handler_insert:
 * @self: a handler
 * @amount: units offered
 * @simulate: only report how many it would take
 *
 * Returns: how many units it took (or would take)
 */
guint
craft_energy_handler_insert(
	CraftEnergyHandler *self,
	guint               amount,
	gboolean            simulate
){
	CraftEnergyHandlerInterface *iface;

	g_return_val_if_fail(CRAFT_IS_ENERGY_HANDLER(self), 0);
	iface = CRAFT_ENERGY_HANDLER_GET_IFACE(self);
	return (iface->insert != NULL) ? iface->insert(self, amount, simulate) : 0;
}

/**
 * craft_energy_handler_get_stored:
 * @self: a handler
 *
 * Returns: the units it holds
 */
guint
craft_energy_handler_get_stored(
	CraftEnergyHandler *self
){
	CraftEnergyHandlerInterface *iface;

	g_return_val_if_fail(CRAFT_IS_ENERGY_HANDLER(self), 0);
	iface = CRAFT_ENERGY_HANDLER_GET_IFACE(self);
	return (iface->get_stored != NULL) ? iface->get_stored(self) : 0;
}

/**
 * craft_energy_handler_get_capacity:
 * @self: a handler
 *
 * Returns: the most units it can hold
 */
guint
craft_energy_handler_get_capacity(
	CraftEnergyHandler *self
){
	CraftEnergyHandlerInterface *iface;

	g_return_val_if_fail(CRAFT_IS_ENERGY_HANDLER(self), 0);
	iface = CRAFT_ENERGY_HANDLER_GET_IFACE(self);
	return (iface->get_capacity != NULL) ? iface->get_capacity(self) : 0;
}

G_DEFINE_INTERFACE(CraftFluidHandler, craft_fluid_handler, G_TYPE_OBJECT)

static void
craft_fluid_handler_default_init(
	CraftFluidHandlerInterface *iface
){
	(void)iface;
}

/**
 * craft_fluid_handler_fill:
 * @self: a handler
 * @fluid: the fluid (any string; it is interned here)
 * @amount: millibuckets offered
 * @simulate: only report how much it would take
 *
 * Returns: how many millibuckets it took (or would take)
 */
guint
craft_fluid_handler_fill(
	CraftFluidHandler *self,
	const gchar       *fluid,
	guint              amount,
	gboolean           simulate
){
	CraftFluidHandlerInterface *iface;

	g_return_val_if_fail(CRAFT_IS_FLUID_HANDLER(self), 0);
	g_return_val_if_fail(fluid != NULL, 0);
	iface = CRAFT_FLUID_HANDLER_GET_IFACE(self);
	return (iface->fill != NULL) ? iface->fill(self, g_intern_string(fluid), amount, simulate) : 0;
}

/**
 * craft_fluid_handler_is_storage:
 * @self: a handler
 *
 * Returns: whether it only stores fluid (a tank)
 */
gboolean
craft_fluid_handler_is_storage(
	CraftFluidHandler *self
){
	CraftFluidHandlerInterface *iface;

	g_return_val_if_fail(CRAFT_IS_FLUID_HANDLER(self), FALSE);
	iface = CRAFT_FLUID_HANDLER_GET_IFACE(self);
	return (iface->is_storage != NULL) ? iface->is_storage(self) : FALSE;
}

/* ── the refining table ──────────────────────────────────────────────── */

struct _CraftRefiningTable
{
	GObject     parent_instance;

	guint       batch;
	guint       energy;
	guint       ticks;
	GHashTable *grades;    /* interned crude → GHashTable (interned product → GUINT mB) */
};

G_DEFINE_FINAL_TYPE(CraftRefiningTable, craft_refining_table, G_TYPE_OBJECT)

static void
craft_refining_table_finalize(
	GObject *object
){
	g_clear_pointer(&CRAFT_REFINING_TABLE(object)->grades, g_hash_table_unref);
	G_OBJECT_CLASS(craft_refining_table_parent_class)->finalize(object);
}

static void
craft_refining_table_class_init(
	CraftRefiningTableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_refining_table_finalize;
}

static void
craft_refining_table_init(
	CraftRefiningTable *self
){
	self->grades = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)g_hash_table_unref);
	self->batch = 100;
	self->energy = 60;
	self->ticks = 20;
}

/**
 * craft_refining_table_load:
 * @path: (type filename) (nullable): the file; %NULL for refining.yaml in
 *   the data directory
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the table, or %NULL with @error set
 */
CraftRefiningTable *
craft_refining_table_load(
	const gchar  *path,
	GError      **error
){
	g_autoptr(CraftRefiningTable) self = NULL;
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	g_autofree gchar *default_path = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlMapping *grades;
	guint i;

	if (path == NULL)
		path = default_path = g_build_filename(craft_get_data_dir(), "refining.yaml", NULL);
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
	top = yaml_node_get_mapping(root);
	self = g_object_new(CRAFT_TYPE_REFINING_TABLE, NULL);
	if (yaml_mapping_has_member(top, "batch"))
		self->batch = (guint)CLAMP(yaml_mapping_get_int_member(top, "batch"), 1, 100000);
	if (yaml_mapping_has_member(top, "energy"))
		self->energy = (guint)CLAMP(yaml_mapping_get_int_member(top, "energy"), 0, 1000000);
	if (yaml_mapping_has_member(top, "ticks"))
		self->ticks = (guint)CLAMP(yaml_mapping_get_int_member(top, "ticks"), 1, 72000);
	grades = yaml_mapping_has_member(top, "grades") ? yaml_mapping_get_mapping_member(top, "grades") : NULL;
	for (i = 0; grades != NULL && i < yaml_mapping_get_size(grades); i++)
	{
		YamlNode *v = yaml_mapping_get_value(grades, i);
		YamlMapping *m = (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(v) : NULL;
		GHashTable *products;
		guint j;

		if (m == NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: grade %s is not a mapping", path,
			            yaml_mapping_get_key(grades, i));
			return NULL;
		}
		products = g_hash_table_new(g_direct_hash, g_direct_equal);
		for (j = 0; j < yaml_mapping_get_size(m); j++)
			g_hash_table_insert(products, (gpointer)g_intern_string(yaml_mapping_get_key(m, j)),
			                    GUINT_TO_POINTER((guint)CLAMP(yaml_mapping_get_int_member(m, yaml_mapping_get_key(m, j)), 0, 100000)));
		g_hash_table_insert(self->grades, (gpointer)g_intern_string(yaml_mapping_get_key(grades, i)), products);
	}
	return g_steal_pointer(&self);
}

/**
 * craft_refining_table_products:
 * @self: a table
 * @crude: a crude fluid
 *
 * Returns: (transfer none) (nullable) (element-type utf8 guint): the
 *   products of one batch of @crude, %NULL when it is no crude
 */
GHashTable *
craft_refining_table_products(
	CraftRefiningTable *self,
	const gchar        *crude
){
	g_return_val_if_fail(CRAFT_IS_REFINING_TABLE(self), NULL);
	return (crude != NULL) ? g_hash_table_lookup(self->grades, g_intern_string(crude)) : NULL;
}

/**
 * craft_refining_table_get_batch:
 * @self: a table
 *
 * Returns: millibuckets of crude per batch
 */
guint
craft_refining_table_get_batch(
	CraftRefiningTable *self
){
	g_return_val_if_fail(CRAFT_IS_REFINING_TABLE(self), 0);
	return self->batch;
}

/**
 * craft_refining_table_get_energy:
 * @self: a table
 *
 * Returns: energy per batch
 */
guint
craft_refining_table_get_energy(
	CraftRefiningTable *self
){
	g_return_val_if_fail(CRAFT_IS_REFINING_TABLE(self), 0);
	return self->energy;
}

/**
 * craft_refining_table_get_ticks:
 * @self: a table
 *
 * Returns: ticks per batch
 */
guint
craft_refining_table_get_ticks(
	CraftRefiningTable *self
){
	g_return_val_if_fail(CRAFT_IS_REFINING_TABLE(self), 0);
	return self->ticks;
}

/* ── shared helpers ──────────────────────────────────────────────────── */

/* a bar for the window: label → fraction (0..1) */
static void
add_bar(
	GVariantDict *props,
	const gchar  *label,
	guint         have,
	guint         capacity
){
	g_autofree gchar *key = g_strdup_printf("bar:%s %u / %u", label, have, capacity);

	g_variant_dict_insert(props, key, "d", capacity > 0 ? (gdouble)have / capacity : 0.0);
}

static guint
energy_take(
	guint    *stored,
	guint     capacity,
	guint     amount,
	gboolean  simulate
){
	guint room = capacity - MIN(capacity, *stored);
	guint took = MIN(room, amount);

	if (!simulate)
		*stored += took;
	return took;
}

/* ── the combustion generator ────────────────────────────────────────── */

#define GENERATOR_CAPACITY (10000)
#define GENERATOR_MAKES    (20)    /* E per tick while burning */
#define GENERATOR_PUSHES   (80)    /* E per tick into the cables */

struct _CraftGenerator
{
	CraftBlockEntity    parent_instance;

	CraftSmeltingTable *smelting;   /* (owned) */
	guint               energy;
	guint               burn;
	guint               burn_total;
};

/*
 * MACHINE_RUN_HOLD:
 *
 * Ticks a pumpjack or refinery keeps showing "running" (block state bit
 * 0) after it last worked: energy arrives in bursts, and without the hold
 * the state (and the client's sound and animation) would flicker and each
 * flip would cost a BLOCK_CHANGE broadcast.
 */
#define MACHINE_RUN_HOLD (40)

static void craft_generator_energy_init (CraftEnergyHandlerInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftGenerator, craft_generator, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_ENERGY_HANDLER, craft_generator_energy_init))

static guint
generator_stored(
	CraftEnergyHandler *h
){
	return CRAFT_GENERATOR(h)->energy;
}

static guint
generator_capacity(
	CraftEnergyHandler *h
){
	(void)h;
	return GENERATOR_CAPACITY;
}

static void
craft_generator_energy_init(
	CraftEnergyHandlerInterface *iface
){
	/* a generator gives energy and takes none: no insert */
	iface->get_stored = generator_stored;
	iface->get_capacity = generator_capacity;
}

static void
craft_generator_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftGenerator *self = CRAFT_GENERATOR(entity);
	CraftInventory *inv = craft_block_entity_get_inventory(entity);
	gboolean changed = FALSE;

	/* 1. light fuel when the store has room for what it makes */
	if (self->burn == 0 && self->energy + GENERATOR_MAKES <= GENERATOR_CAPACITY)
	{
		CraftItemStack fuel = *craft_inventory_get(inv, 0);
		guint ticks = craft_item_stack_is_empty(&fuel) ? 0 : craft_smelting_table_get_fuel(self->smelting, fuel.item);

		if (ticks > 0)
		{
			self->burn = self->burn_total = ticks;
			fuel.count--;
			craft_inventory_set(inv, 0, fuel.count > 0 ? &fuel : NULL);
			changed = TRUE;
		}
	}
	/* 2. burn into the store */
	if (self->burn > 0)
	{
		self->burn--;
		self->energy = MIN(GENERATOR_CAPACITY, self->energy + GENERATOR_MAKES);
		changed = TRUE;
	}
	/* 3. push down the cables */
	if (self->energy > 0)
	{
		guint given = craft_entity_tick_push_energy(ctx, entity, MIN(self->energy, (guint)GENERATOR_PUSHES));

		if (given > 0)
		{
			self->energy -= given;
			changed = TRUE;
		}
	}
	if (changed)
		craft_block_entity_changed(entity);
}

static void
craft_generator_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftGenerator *self = CRAFT_GENERATOR(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_generator_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "energy", "u", self->energy);
	g_variant_dict_insert(state, "burn", "u", self->burn);
	g_variant_dict_insert(state, "burn-total", "u", self->burn_total);
}

static void
craft_generator_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftGenerator *self = CRAFT_GENERATOR(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_generator_parent_class)->load(entity, state);
	g_variant_lookup(state, "energy", "u", &self->energy);
	g_variant_lookup(state, "burn", "u", &self->burn);
	g_variant_lookup(state, "burn-total", "u", &self->burn_total);
	self->energy = MIN(self->energy, (guint)GENERATOR_CAPACITY);
	self->burn_total = MAX(self->burn_total, self->burn);
}

static gboolean
craft_generator_accepts(
	CraftBlockEntity *entity,
	guint             slot,
	guint16           item
){
	return slot == 0 && craft_smelting_table_get_fuel(CRAFT_GENERATOR(entity)->smelting, item) > 0;
}

static void
craft_generator_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftGenerator *self = CRAFT_GENERATOR(entity);

	add_bar(props, "Energy", self->energy, GENERATOR_CAPACITY);
	add_bar(props, "Fire", self->burn, MAX(self->burn_total, 1u));
}

static void
craft_generator_dispose(
	GObject *object
){
	g_clear_object(&CRAFT_GENERATOR(object)->smelting);
	G_OBJECT_CLASS(craft_generator_parent_class)->dispose(object);
}

/*
 * craft_generator_block_state (and the pumpjack's and refinery's below):
 *
 * State bit 0 is "running" (CRAFT_MACHINE_STATE_RUNNING): the client plays
 * the machine's sound and animates its model.  The region keeps the
 * facing bits around it (CRAFT_BLOCK_STATE_OWN_MASK).
 */
static guint16
craft_generator_block_state(
	CraftBlockEntity *entity
){
	return CRAFT_GENERATOR(entity)->burn > 0 ? CRAFT_MACHINE_STATE_RUNNING : 0;
}

static void
craft_generator_class_init(
	CraftGeneratorClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = craft_generator_dispose;
	be->kind = "combustion_generator";
	be->tick = craft_generator_tick;
	be->block_state = craft_generator_block_state;
	be->save = craft_generator_save;
	be->load = craft_generator_load;
	be->accepts = craft_generator_accepts;
	be->describe = craft_generator_describe;
}

static void
craft_generator_init(
	CraftGenerator *self
){
	(void)self;
}

/* ── the pumpjack ────────────────────────────────────────────────────── */

#define PUMPJACK_CAPACITY  (2000)
#define PUMPJACK_USES      (8)       /* E per tick while pumping */
#define PUMPJACK_TANK      (4000)
#define PUMPJACK_RATE      (25.0)    /* mB per tick at full pressure, sweet */
#define PUMPJACK_PUSHES    (100)

struct _CraftPumpjack
{
	CraftBlockEntity  parent_instance;

	guint             energy;
	guint             crude;        /* mB in its tank */
	const gchar      *fluid;        /* interned crude kind, NULL until known */
	gboolean          looked;       /* searched for a reservoir */
	gboolean          has_oil;
	CraftOilReservoir reservoir;
	gdouble           remaining;    /* 0..1 of the reservoir, as last pumped */
	gdouble           carry;        /* fractional mB not yet pumped */
	guint             running;      /* ticks left showing "running" */
};

static void craft_pumpjack_energy_init (CraftEnergyHandlerInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftPumpjack, craft_pumpjack, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_ENERGY_HANDLER, craft_pumpjack_energy_init))

static guint
pumpjack_insert(
	CraftEnergyHandler *h,
	guint               amount,
	gboolean            simulate
){
	CraftPumpjack *self = CRAFT_PUMPJACK(h);
	guint took = energy_take(&self->energy, PUMPJACK_CAPACITY, amount, simulate);

	if (took > 0 && !simulate)
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	return took;
}

static guint
pumpjack_stored(
	CraftEnergyHandler *h
){
	return CRAFT_PUMPJACK(h)->energy;
}

static guint
pumpjack_capacity(
	CraftEnergyHandler *h
){
	(void)h;
	return PUMPJACK_CAPACITY;
}

static void
craft_pumpjack_energy_init(
	CraftEnergyHandlerInterface *iface
){
	iface->insert = pumpjack_insert;
	iface->get_stored = pumpjack_stored;
	iface->get_capacity = pumpjack_capacity;
}

static const gchar *
crude_of(
	CraftOilGrade grade
){
	switch (grade)
	{
	case CRAFT_OIL_SOUR: return g_intern_static_string("sour_crude");
	case CRAFT_OIL_HEAVY: return g_intern_static_string("heavy_crude");
	case CRAFT_OIL_SWEET:
	default: return g_intern_static_string("sweet_crude");
	}
}

static void
craft_pumpjack_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftPumpjack *self = CRAFT_PUMPJACK(entity);
	gboolean changed = FALSE;

	/* 1. the first tick finds the reservoir under the well */
	if (!self->looked)
	{
		gint x;
		gint z;

		craft_block_entity_get_position(entity, &x, NULL, &z);
		self->has_oil = craft_entity_tick_reservoir_under(ctx, x, z, &self->reservoir);
		self->fluid = self->has_oil ? crude_of(self->reservoir.grade) : NULL;
		self->looked = TRUE;
		self->remaining = self->has_oil ? 1.0 : 0.0;
		changed = TRUE;
	}

	/* 2. pump: slower as the reservoir's pressure falls, heavy crude at half */
	if (self->has_oil && self->energy >= PUMPJACK_USES && self->crude < PUMPJACK_TANK)
	{
		gdouble rate = PUMPJACK_RATE * self->reservoir.pressure * MAX(0.1, sqrt(self->remaining)) *
		               (self->reservoir.grade == CRAFT_OIL_HEAVY ? 0.5 : 1.0);
		guint64 want;
		guint64 got;

		self->carry += rate;
		want = (guint64)self->carry;
		want = MIN(want, (guint64)(PUMPJACK_TANK - self->crude));
		got = (want > 0) ? craft_entity_tick_pump_oil(ctx, &self->reservoir, want, &self->remaining) : 0;
		self->carry -= (gdouble)want;
		self->crude += (guint)got;
		self->energy -= PUMPJACK_USES;
		if (got == 0 && want > 0)
			self->has_oil = (self->remaining > 0.0);
		self->running = MACHINE_RUN_HOLD;
		changed = TRUE;
	}
	else if (self->running > 0)
		self->running--;

	/* 3. push the crude down the pipes */
	if (self->crude > 0 && self->fluid != NULL)
	{
		guint given = craft_entity_tick_push_fluid(ctx, entity, self->fluid, MIN(self->crude, (guint)PUMPJACK_PUSHES));

		if (given > 0)
		{
			self->crude -= given;
			changed = TRUE;
		}
	}
	if (changed)
		craft_block_entity_changed(entity);
}

static void
craft_pumpjack_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftPumpjack *self = CRAFT_PUMPJACK(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_pumpjack_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "energy", "u", self->energy);
	g_variant_dict_insert(state, "crude", "u", self->crude);
}

static void
craft_pumpjack_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftPumpjack *self = CRAFT_PUMPJACK(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_pumpjack_parent_class)->load(entity, state);
	g_variant_lookup(state, "energy", "u", &self->energy);
	g_variant_lookup(state, "crude", "u", &self->crude);
	self->energy = MIN(self->energy, (guint)PUMPJACK_CAPACITY);
	self->crude = MIN(self->crude, (guint)PUMPJACK_TANK);
}

static void
craft_pumpjack_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftPumpjack *self = CRAFT_PUMPJACK(entity);

	add_bar(props, "Energy", self->energy, PUMPJACK_CAPACITY);
	add_bar(props, self->fluid != NULL ? self->fluid : "Crude", self->crude, PUMPJACK_TANK);
	if (self->looked && self->has_oil)
	{
		gint y;
		g_autofree gchar *key = NULL;

		craft_block_entity_get_position(entity, NULL, &y, NULL);
		key = g_strdup_printf("bar:Reservoir (%s crude, %d blocks down)", craft_oil_grade_to_string(self->reservoir.grade),
		                      y - self->reservoir.center[1]);

		g_variant_dict_insert(props, key, "d", self->remaining);
	}
	else if (self->looked)
	{
		g_variant_dict_insert(props, "text:No oil under this well", "d", 0.0);
	}
}

static guint16
craft_pumpjack_block_state(
	CraftBlockEntity *entity
){
	return CRAFT_PUMPJACK(entity)->running > 0 ? CRAFT_MACHINE_STATE_RUNNING : 0;
}

static void
craft_pumpjack_class_init(
	CraftPumpjackClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	be->kind = "pumpjack";
	be->tick = craft_pumpjack_tick;
	be->block_state = craft_pumpjack_block_state;
	be->save = craft_pumpjack_save;
	be->load = craft_pumpjack_load;
	be->describe = craft_pumpjack_describe;
}

static void
craft_pumpjack_init(
	CraftPumpjack *self
){
	(void)self;
}

/* ── the tank ────────────────────────────────────────────────────────── */

#define TANK_CAPACITY (16000)
#define TANK_PUSHES   (100)
#define CANISTER_MB   (1000)

struct _CraftTank
{
	CraftBlockEntity   parent_instance;

	CraftItemRegistry *items;    /* (owned) */
	const gchar       *fluid;    /* interned, NULL when empty */
	guint              amount;
};

static void craft_tank_fluid_init (CraftFluidHandlerInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftTank, craft_tank, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_FLUID_HANDLER, craft_tank_fluid_init))

static guint
tank_fill(
	CraftFluidHandler *h,
	const gchar       *fluid,
	guint              amount,
	gboolean           simulate
){
	CraftTank *self = CRAFT_TANK(h);
	guint took;

	if (self->fluid != NULL && self->fluid != fluid)
		return 0;
	took = MIN(amount, (guint)TANK_CAPACITY - self->amount);
	if (took > 0 && !simulate)
	{
		self->fluid = fluid;
		self->amount += took;
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	}
	return took;
}

static gboolean
tank_is_storage(
	CraftFluidHandler *h
){
	(void)h;
	return TRUE;
}

static void
craft_tank_fluid_init(
	CraftFluidHandlerInterface *iface
){
	iface->fill = tank_fill;
	iface->is_storage = tank_is_storage;
}

static void
craft_tank_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftTank *self = CRAFT_TANK(entity);
	CraftInventory *inv = craft_block_entity_get_inventory(entity);
	gboolean changed = FALSE;

	/* 1. fill a canister: empty ones in slot 0, full ones out to slot 1 */
	if (self->fluid != NULL && self->amount >= CANISTER_MB)
	{
		CraftItemStack in = *craft_inventory_get(inv, 0);
		CraftItemStack out = *craft_inventory_get(inv, 1);
		g_autofree gchar *name = g_strdup_printf("%s_canister", self->fluid);
		guint16 full = craft_item_registry_lookup(self->items, name);
		const CraftItemDef *def = craft_item_registry_get(self->items, full);

		if (full != CRAFT_ITEM_NONE && def != NULL && !craft_item_stack_is_empty(&in) &&
		    in.item == craft_item_registry_lookup(self->items, "canister") &&
		    (craft_item_stack_is_empty(&out) || (out.item == full && out.count < def->max_stack)))
		{
			in.count--;
			craft_inventory_set(inv, 0, in.count > 0 ? &in : NULL);
			if (craft_item_stack_is_empty(&out))
			{
				out.item = full;
				out.count = 1;
				out.damage = 0;
			}
			else
			{
				out.count++;
			}
			craft_inventory_set(inv, 1, &out);
			self->amount -= CANISTER_MB;
			changed = TRUE;
		}
	}
	/* 2. feed machines (never other tanks) */
	if (self->fluid != NULL && self->amount > 0)
	{
		guint given = craft_entity_tick_push_fluid(ctx, entity, self->fluid, MIN(self->amount, (guint)TANK_PUSHES));

		if (given > 0)
		{
			self->amount -= given;
			changed = TRUE;
		}
	}
	if (self->amount == 0 && self->fluid != NULL)
	{
		self->fluid = NULL;
		changed = TRUE;
	}
	if (changed)
		craft_block_entity_changed(entity);
}

static void
craft_tank_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftTank *self = CRAFT_TANK(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_tank_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "fluid", "s", self->fluid != NULL ? self->fluid : "");
	g_variant_dict_insert(state, "amount", "u", self->amount);
}

static void
craft_tank_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftTank *self = CRAFT_TANK(entity);
	const gchar *fluid = NULL;

	CRAFT_BLOCK_ENTITY_CLASS(craft_tank_parent_class)->load(entity, state);
	g_variant_lookup(state, "amount", "u", &self->amount);
	g_variant_lookup(state, "fluid", "&s", &fluid);
	self->amount = MIN(self->amount, (guint)TANK_CAPACITY);
	self->fluid = (fluid != NULL && *fluid != '\0' && self->amount > 0) ? g_intern_string(fluid) : NULL;
	if (self->fluid == NULL)
		self->amount = 0;
}

static gboolean
craft_tank_accepts(
	CraftBlockEntity *entity,
	guint             slot,
	guint16           item
){
	CraftTank *self = CRAFT_TANK(entity);

	return slot == 0 && item == craft_item_registry_lookup(self->items, "canister");
}

static void
craft_tank_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftTank *self = CRAFT_TANK(entity);

	add_bar(props, self->fluid != NULL ? self->fluid : "Empty", self->amount, TANK_CAPACITY);
}

static void
craft_tank_dispose(
	GObject *object
){
	g_clear_object(&CRAFT_TANK(object)->items);
	G_OBJECT_CLASS(craft_tank_parent_class)->dispose(object);
}

static void
craft_tank_class_init(
	CraftTankClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = craft_tank_dispose;
	be->kind = "tank";
	be->tick = craft_tank_tick;
	be->save = craft_tank_save;
	be->load = craft_tank_load;
	be->accepts = craft_tank_accepts;
	be->describe = craft_tank_describe;
}

static void
craft_tank_init(
	CraftTank *self
){
	(void)self;
}

/**
 * craft_tank_get_fluid:
 * @self: a tank
 *
 * Returns: (transfer none) (nullable): what it holds
 */
const gchar *
craft_tank_get_fluid(
	CraftTank *self
){
	g_return_val_if_fail(CRAFT_IS_TANK(self), NULL);
	return self->fluid;
}

/**
 * craft_tank_get_amount:
 * @self: a tank
 *
 * Returns: millibuckets it holds
 */
guint
craft_tank_get_amount(
	CraftTank *self
){
	g_return_val_if_fail(CRAFT_IS_TANK(self), 0);
	return self->amount;
}

/* ── the refinery ────────────────────────────────────────────────────── */

#define REFINERY_CAPACITY  (4000)
#define REFINERY_CRUDE     (8000)
#define REFINERY_PRODUCT   (4000)
#define REFINERY_PUSHES    (50)

struct _CraftRefinery
{
	CraftBlockEntity  parent_instance;

	guint             energy;
	const gchar      *crude;      /* interned, NULL when empty */
	guint             crude_mb;
	GHashTable       *products;   /* interned product → GUINT mB */
	guint             progress;   /* ticks into the batch */
	guint             running;    /* ticks left showing "running" */
};

static void craft_refinery_energy_init (CraftEnergyHandlerInterface *iface);
static void craft_refinery_fluid_init  (CraftFluidHandlerInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftRefinery, craft_refinery, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_ENERGY_HANDLER, craft_refinery_energy_init)
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_FLUID_HANDLER, craft_refinery_fluid_init))

static guint
refinery_insert(
	CraftEnergyHandler *h,
	guint               amount,
	gboolean            simulate
){
	CraftRefinery *self = CRAFT_REFINERY(h);
	guint took = energy_take(&self->energy, REFINERY_CAPACITY, amount, simulate);

	if (took > 0 && !simulate)
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	return took;
}

static guint
refinery_stored(
	CraftEnergyHandler *h
){
	return CRAFT_REFINERY(h)->energy;
}

static guint
refinery_capacity(
	CraftEnergyHandler *h
){
	(void)h;
	return REFINERY_CAPACITY;
}

static void
craft_refinery_energy_init(
	CraftEnergyHandlerInterface *iface
){
	iface->insert = refinery_insert;
	iface->get_stored = refinery_stored;
	iface->get_capacity = refinery_capacity;
}

/* only crude goes in, one kind at a time */
static guint
refinery_fill(
	CraftFluidHandler *h,
	const gchar       *fluid,
	guint              amount,
	gboolean           simulate
){
	CraftRefinery *self = CRAFT_REFINERY(h);
	guint took;

	if (!g_str_has_suffix(fluid, "_crude") || (self->crude != NULL && self->crude != fluid))
		return 0;
	took = MIN(amount, (guint)REFINERY_CRUDE - self->crude_mb);
	if (took > 0 && !simulate)
	{
		self->crude = fluid;
		self->crude_mb += took;
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	}
	return took;
}

static void
craft_refinery_fluid_init(
	CraftFluidHandlerInterface *iface
){
	iface->fill = refinery_fill;
}

static void
craft_refinery_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftRefinery *self = CRAFT_REFINERY(entity);
	CraftRefiningTable *table = craft_entity_tick_get_refining(ctx);
	GHashTable *yields = craft_refining_table_products(table, self->crude);
	gboolean changed = FALSE;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	/* 1. refine a batch when there is crude, energy and room for every product */
	if (yields != NULL && self->crude_mb >= craft_refining_table_get_batch(table) &&
	    self->energy >= craft_refining_table_get_energy(table))
	{
		gboolean room = TRUE;

		g_hash_table_iter_init(&iter, yields);
		while (room && g_hash_table_iter_next(&iter, &k, &v))
			room = GPOINTER_TO_UINT(g_hash_table_lookup(self->products, k)) + GPOINTER_TO_UINT(v) <= REFINERY_PRODUCT;
		if (room)
			self->running = MACHINE_RUN_HOLD;
		if (room && ++self->progress >= craft_refining_table_get_ticks(table))
		{
			self->progress = 0;
			self->crude_mb -= craft_refining_table_get_batch(table);
			self->energy -= craft_refining_table_get_energy(table);
			g_hash_table_iter_init(&iter, yields);
			while (g_hash_table_iter_next(&iter, &k, &v))
				g_hash_table_insert(self->products, k,
				                    GUINT_TO_POINTER(GPOINTER_TO_UINT(g_hash_table_lookup(self->products, k)) + GPOINTER_TO_UINT(v)));
			if (self->crude_mb == 0)
				self->crude = NULL;
		}
		changed = TRUE;
	}

	else if (self->running > 0)
		self->running--;

	/* 2. push every product to the tanks */
	g_hash_table_iter_init(&iter, self->products);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		guint have = GPOINTER_TO_UINT(v);
		guint given;

		if (have == 0)
			continue;
		given = craft_entity_tick_push_fluid(ctx, entity, k, MIN(have, (guint)REFINERY_PUSHES));
		if (given > 0)
		{
			g_hash_table_iter_replace(&iter, GUINT_TO_POINTER(have - given));
			changed = TRUE;
		}
	}
	if (changed)
		craft_block_entity_changed(entity);
}

static void
craft_refinery_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftRefinery *self = CRAFT_REFINERY(entity);
	GVariantBuilder b;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	CRAFT_BLOCK_ENTITY_CLASS(craft_refinery_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "energy", "u", self->energy);
	g_variant_dict_insert(state, "crude", "s", self->crude != NULL ? self->crude : "");
	g_variant_dict_insert(state, "crude-mb", "u", self->crude_mb);
	g_variant_dict_insert(state, "progress", "u", self->progress);
	g_variant_builder_init(&b, G_VARIANT_TYPE("a{su}"));
	g_hash_table_iter_init(&iter, self->products);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (GPOINTER_TO_UINT(v) > 0)
			g_variant_builder_add(&b, "{su}", (const gchar *)k, GPOINTER_TO_UINT(v));
	g_variant_dict_insert_value(state, "products", g_variant_builder_end(&b));
}

static void
craft_refinery_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftRefinery *self = CRAFT_REFINERY(entity);
	const gchar *crude = NULL;
	g_autoptr(GVariant) products = NULL;

	CRAFT_BLOCK_ENTITY_CLASS(craft_refinery_parent_class)->load(entity, state);
	g_variant_lookup(state, "energy", "u", &self->energy);
	g_variant_lookup(state, "crude-mb", "u", &self->crude_mb);
	g_variant_lookup(state, "progress", "u", &self->progress);
	g_variant_lookup(state, "crude", "&s", &crude);
	self->energy = MIN(self->energy, (guint)REFINERY_CAPACITY);
	self->crude_mb = MIN(self->crude_mb, (guint)REFINERY_CRUDE);
	self->crude = (crude != NULL && *crude != '\0' && self->crude_mb > 0) ? g_intern_string(crude) : NULL;
	if (self->crude == NULL)
		self->crude_mb = 0;
	products = g_variant_lookup_value(state, "products", G_VARIANT_TYPE("a{su}"));
	if (products != NULL)
	{
		GVariantIter iter;
		const gchar *name;
		guint32 mb;

		g_variant_iter_init(&iter, products);
		while (g_variant_iter_next(&iter, "{&su}", &name, &mb))
			g_hash_table_insert(self->products, (gpointer)g_intern_string(name),
			                    GUINT_TO_POINTER(MIN(mb, (guint32)REFINERY_PRODUCT)));
	}
}

static void
craft_refinery_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftRefinery *self = CRAFT_REFINERY(entity);
	g_autoptr(GList) keys = g_hash_table_get_keys(self->products);
	GList *l;

	add_bar(props, "Energy", self->energy, REFINERY_CAPACITY);
	add_bar(props, self->crude != NULL ? self->crude : "Crude", self->crude_mb, REFINERY_CRUDE);
	keys = g_list_sort(keys, (GCompareFunc)g_strcmp0);
	for (l = keys; l != NULL; l = l->next)
		add_bar(props, l->data, GPOINTER_TO_UINT(g_hash_table_lookup(self->products, l->data)), REFINERY_PRODUCT);
}

static void
craft_refinery_finalize(
	GObject *object
){
	g_clear_pointer(&CRAFT_REFINERY(object)->products, g_hash_table_unref);
	G_OBJECT_CLASS(craft_refinery_parent_class)->finalize(object);
}

static guint16
craft_refinery_block_state(
	CraftBlockEntity *entity
){
	return CRAFT_REFINERY(entity)->running > 0 ? CRAFT_MACHINE_STATE_RUNNING : 0;
}

static void
craft_refinery_class_init(
	CraftRefineryClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = craft_refinery_finalize;
	be->kind = "refinery";
	be->tick = craft_refinery_tick;
	be->block_state = craft_refinery_block_state;
	be->save = craft_refinery_save;
	be->load = craft_refinery_load;
	be->describe = craft_refinery_describe;
}

static void
craft_refinery_init(
	CraftRefinery *self
){
	self->products = g_hash_table_new(g_direct_hash, g_direct_equal);
}

/* ── the factory ─────────────────────────────────────────────────────── */

/**
 * craft_machine_new_for_block:
 * @block: a block name
 * @items: the item registry
 * @smelting: the fuel table
 *
 * Returns: (transfer full) (nullable): the machine for @block, or %NULL
 */
CraftBlockEntity *
craft_machine_new_for_block(
	const gchar        *block,
	CraftItemRegistry  *items,
	CraftSmeltingTable *smelting
){
	if (g_strcmp0(block, "combustion_generator") == 0)
	{
		CraftGenerator *g = g_object_new(CRAFT_TYPE_GENERATOR, NULL);

		g->smelting = g_object_ref(smelting);
		craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(g), craft_inventory_new(1, items));
		return CRAFT_BLOCK_ENTITY(g);
	}
	if (g_strcmp0(block, "pumpjack") == 0)
		return g_object_new(CRAFT_TYPE_PUMPJACK, NULL);
	if (g_strcmp0(block, "tank") == 0)
	{
		CraftTank *t = g_object_new(CRAFT_TYPE_TANK, NULL);

		t->items = g_object_ref(items);
		craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(t), craft_inventory_new(2, items));
		return CRAFT_BLOCK_ENTITY(t);
	}
	if (g_strcmp0(block, "refinery") == 0)
		return g_object_new(CRAFT_TYPE_REFINERY, NULL);
	return NULL;
}
