/* craft-machine.c - energy, fluids and the industrial machines
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The oil chain as block entities:
 *
 *   pumpjack              lifts crude from the reservoir under it while
 *                         its motor gets power (the grade decides which
 *                         crude fluid) and pushes it down pipes;
 *   tank                  stores one fluid, feeds machines (never other
 *                         tanks) and fills empty canisters;
 *   refinery              splits crude into products by data/refining.yaml
 *                         while powered and pushes them to tanks.
 *
 * Electricity is craft-power.c's (since 0.25): the pumpjack and refinery
 * are loads (CraftPowerDevice) with the voltage range and watts
 * data/power.yaml gives them, and work a tick only when they got at least
 * 90 % of their watts that tick.  Fluids move only by pushing: a producer
 * offers what it has through the tick context, which finds the handlers
 * its pipes reach and shares it among them.  Fluids are interned strings,
 * so names compare by pointer.  Units: watts, millibuckets.
 */

#include "librecraft.h"

#include <yaml-glib.h>

/* ── interfaces ──────────────────────────────────────────────────────── */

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

/* ── machines as loads ───────────────────────────────────────────────── */

/* ticks a machine keeps showing "running" after it last worked (no flicker) */
#define MACHINE_RUN_HOLD (40)

/*
 * A machine's power: its spec (data/power.yaml), what it asked for and
 * what it got last tick.  A machine works a tick when it got at least 90 %
 * of its watts; without a power table (electricity off) it always works.
 */
typedef struct
{
	CraftPowerFlow flow;
	gdouble        wanted;
} MachinePower;

static const CraftPowerSpec *
machine_spec(
	const gchar *block
){
	CraftPowerTable *table = craft_power_table_get_default();

	return (table != NULL) ? craft_power_table_get_spec(table, block) : NULL;
}

static guint
machine_ports(
	const gchar    *block,
	CraftPowerPort *ports
){
	const CraftPowerSpec *spec = machine_spec(block);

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

static gboolean
machine_powered(
	MachinePower *p,
	const gchar  *block
){
	const CraftPowerSpec *spec = machine_spec(block);

	if (spec == NULL || spec->watts <= 0.0)
		return TRUE;
	return p->flow.given >= spec->watts * 0.9;
}

static void
machine_power_bar(
	GVariantDict *props,
	MachinePower *p,
	const gchar  *block
){
	const CraftPowerSpec *spec = machine_spec(block);
	g_autofree gchar *key = NULL;

	if (spec == NULL)
		return;
	if (p->flow.fault != CRAFT_POWER_FAULT_NONE && p->flow.fault != CRAFT_POWER_FAULT_OVERLOAD)
		key = g_strdup_printf("bar:Power: %s (needs %.0f-%.0f V %s)", craft_power_fault_to_string(p->flow.fault),
		                      spec->min_voltage, spec->max_voltage, spec->current == CRAFT_POWER_DC ? "DC" : "AC");
	else
		key = g_strdup_printf("bar:Power %.0f of %.0f W at %.0f V", p->flow.given, spec->watts, p->flow.voltage);
	g_variant_dict_insert(props, key, "d", spec->watts > 0.0 ? CLAMP(p->flow.given / spec->watts, 0.0, 1.0) : 0.0);
}

/* ── the pumpjack ────────────────────────────────────────────────────── */

#define PUMPJACK_TANK      (4000)
#define PUMPJACK_RATE      (25.0)    /* mB per tick at full pressure, sweet */
#define PUMPJACK_PUSHES    (100)

struct _CraftPumpjack
{
	CraftBlockEntity  parent_instance;

	MachinePower      power;
	guint             crude;        /* mB in its tank */
	const gchar      *fluid;        /* interned crude kind, NULL until known */
	gboolean          looked;       /* searched for a reservoir */
	gboolean          has_oil;
	CraftOilReservoir reservoir;
	gdouble           remaining;    /* 0..1 of the reservoir, as last pumped */
	gdouble           carry;        /* fractional mB not yet pumped */
	guint             running;      /* ticks left showing "running" */
};

static void craft_pumpjack_power_init (CraftPowerDeviceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftPumpjack, craft_pumpjack, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_pumpjack_power_init))

static guint
pumpjack_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	(void)dev;
	return machine_ports("pumpjack", ports);
}

/* the motor runs while there is oil to lift and room for it */
static gdouble
pumpjack_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	CraftPumpjack *self = CRAFT_PUMPJACK(dev);
	const CraftPowerSpec *spec = machine_spec("pumpjack");

	(void)port;
	(void)dt;
	self->power.wanted = (spec != NULL && (!self->looked || self->has_oil) && self->crude < PUMPJACK_TANK) ? spec->watts : 0.0;
	return self->power.wanted;
}

static void
pumpjack_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	(void)port;
	(void)dt;
	CRAFT_PUMPJACK(dev)->power.flow = *flow;
}

static void
craft_pumpjack_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = pumpjack_ports;
	iface->want = pumpjack_want;
	iface->settle = pumpjack_settle;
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
	if (self->has_oil && machine_powered(&self->power, "pumpjack") && self->crude < PUMPJACK_TANK)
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
	g_variant_dict_insert(state, "crude", "u", self->crude);
}

static void
craft_pumpjack_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftPumpjack *self = CRAFT_PUMPJACK(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_pumpjack_parent_class)->load(entity, state);
	g_variant_lookup(state, "crude", "u", &self->crude);
	self->crude = MIN(self->crude, (guint)PUMPJACK_TANK);
}

static void
craft_pumpjack_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftPumpjack *self = CRAFT_PUMPJACK(entity);

	machine_power_bar(props, &self->power, "pumpjack");
	add_bar(props, self->fluid != NULL ? self->fluid : "Crude", self->crude, PUMPJACK_TANK);
	if (self->looked && self->has_oil)
	{
		gint y;
		g_autofree gchar *key = NULL;

		craft_block_entity_get_position(entity, NULL, &y, NULL);
		key = g_strdup_printf("bar:Reservoir: %s crude, %d down", craft_oil_grade_to_string(self->reservoir.grade),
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
#define TANK_KEPT     (6000)    /* ticks an emptied tank takes nothing but what it held (0.113) */

struct _CraftTank
{
	CraftBlockEntity   parent_instance;

	CraftItemRegistry *items;    /* (owned) */
	const gchar       *fluid;    /* interned, NULL when empty */
	guint              amount;
	const gchar       *was;      /* interned, NULL: what it held before it ran dry just now, */
	guint              dry;      /* and for how many ticks it has been (0.113) */
};

static void craft_tank_fluid_init (CraftFluidHandlerInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftTank, craft_tank, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_FLUID_HANDLER, craft_tank_fluid_init))

/**
 * craft_tank_get_contents: (skip)
 * @entity: a block entity
 * @fluid: (out) (optional) (transfer none): what it holds (interned), or
 *   %NULL
 *
 * What a tank holds (0.46: a broken tank spills its crude).
 *
 * Returns: the amount in mB; 0 for an empty tank or anything else
 */
guint
craft_tank_get_contents(
	CraftBlockEntity  *entity,
	const gchar      **fluid
){
	CraftTank *tank;

	if (fluid != NULL)
		*fluid = NULL;
	if (!G_TYPE_CHECK_INSTANCE_TYPE(entity, craft_tank_get_type()))
		return 0;
	tank = (CraftTank *)entity;
	if (fluid != NULL)
		*fluid = tank->fluid;
	return tank->fluid != NULL ? tank->amount : 0u;
}

/* empty: for some minutes it is kept for what was in it */
static void
tank_ran_dry(
	CraftTank *self
){
	self->was = self->fluid;
	self->dry = 0;
	self->fluid = NULL;
}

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
	/* (0.113) dry for a moment between pumpjack and refinery it took the
	 * refinery's lubricant, and no crude went through it ever again */
	if (self->fluid == NULL && self->was != NULL && self->was != fluid)
		return 0;
	took = MIN(amount, (guint)TANK_CAPACITY - self->amount);
	if (took > 0 && !simulate)
	{
		self->fluid = fluid;
		self->was = NULL;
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
		tank_ran_dry(self);
		changed = TRUE;
	}
	else if (self->was != NULL && ++self->dry > TANK_KEPT)
	{
		self->was = NULL;
		changed = TRUE;
	}
	if (changed)
		craft_block_entity_changed(entity);
}

/**
 * craft_tank_leave_some: (skip)
 * @entity: a tank nobody filled
 * @roll: what decides how much
 * @beside: (nullable): what the pump beside it holds
 *
 * What an old town's fuel pump still has: 2 to 14 buckets, gasoline three
 * times of five and else diesel (0.97).
 */
void
craft_tank_leave_some(
	CraftBlockEntity *entity,
	guint64           roll,
	const gchar      *beside
){
	CraftTank *self;

	g_return_if_fail(CRAFT_IS_TANK(entity));
	self = CRAFT_TANK(entity);
	if (self->fluid != NULL)
		return;
	roll = (roll * G_GUINT64_CONSTANT(0x9E3779B97F4A7C15)) >> 24;
	/* (0.97) a forecourt has both: the second pump is not what the first is */
	if (beside != NULL)
		self->fluid = g_intern_static_string((g_strcmp0(beside, "gasoline") == 0) ? "diesel" : "gasoline");
	else
		self->fluid = g_intern_static_string((roll % 5u < 3u) ? "gasoline" : "diesel");
	self->amount = (2u + (guint)((roll >> 8) % 13u)) * CANISTER_MB;
}

/**
 * craft_tank_drain:
 * @self: a tank (or fuel pump)
 * @fluid: the fluid wanted
 * @want: mB wanted
 *
 * Takes fluid out (a vehicle filling up at a fuel pump).
 *
 * Returns: mB taken: 0 when it holds another fluid or none
 */
guint
craft_tank_drain(
	CraftTank   *self,
	const gchar *fluid,
	guint        want
){
	guint took;

	g_return_val_if_fail(CRAFT_IS_TANK(self), 0);
	if (self->fluid == NULL || g_strcmp0(self->fluid, fluid) != 0)
		return 0;
	took = MIN(want, self->amount);
	self->amount -= took;
	if (self->amount == 0)
		tank_ran_dry(self);
	if (took > 0)
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	return took;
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

	g_autofree gchar *empty = (self->was != NULL) ? g_strdup_printf("Empty, kept for %s", self->was) : g_strdup("Empty");

	add_bar(props, self->fluid != NULL ? self->fluid : empty, self->amount, TANK_CAPACITY);
}

static void
craft_tank_dispose(
	GObject *object
){
	g_clear_object(&CRAFT_TANK(object)->items);
	G_OBJECT_CLASS(craft_tank_parent_class)->dispose(object);
}

/* for a comparator (0.124) */
static gdouble
craft_tank_signal_full(
	CraftBlockEntity *entity
){
	return (gdouble)craft_tank_get_contents(entity, NULL) / TANK_CAPACITY;
}

static void
craft_tank_class_init(
	CraftTankClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = craft_tank_dispose;
	be->kind = "tank";
	be->signal_full = craft_tank_signal_full;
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

#define REFINERY_CRUDE     (8000)
#define REFINERY_PRODUCT   (4000)
#define REFINERY_PUSHES    (50)

struct _CraftRefinery
{
	CraftBlockEntity  parent_instance;

	MachinePower      power;
	const gchar      *crude;      /* interned, NULL when empty */
	guint             crude_mb;
	GHashTable       *products;   /* interned product → GUINT mB */
	const gchar      *full;       /* interned: the product there is no room for any more, it stands still for that; NULL: none (0.113) */
	const gchar      *tap;        /* interned: what a canister held to it gets, NULL: what there is most of (0.113) */
	guint             progress;   /* ticks into the batch */
	guint             running;    /* ticks left showing "running" */
};

static void craft_refinery_power_init (CraftPowerDeviceInterface *iface);
static void craft_refinery_fluid_init  (CraftFluidHandlerInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftRefinery, craft_refinery, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_refinery_power_init)
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_FLUID_HANDLER, craft_refinery_fluid_init))

static guint
refinery_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	(void)dev;
	return machine_ports("refinery", ports);
}

/* it draws its watts while it has a batch's crude to work on */
static gdouble
refinery_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	CraftRefinery *self = CRAFT_REFINERY(dev);
	const CraftPowerSpec *spec = machine_spec("refinery");

	(void)port;
	(void)dt;
	self->power.wanted = (spec != NULL && self->crude != NULL && self->crude_mb > 0) ? spec->watts : 0.0;
	return self->power.wanted;
}

static void
refinery_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	(void)port;
	(void)dt;
	CRAFT_REFINERY(dev)->power.flow = *flow;
}

static void
craft_refinery_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = refinery_ports;
	iface->want = refinery_want;
	iface->settle = refinery_settle;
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

/**
 * craft_refinery_no_room: (skip)
 * @entity: a refinery
 * @yields: (element-type utf8 guint): what a batch makes, interned product → mB
 *
 * The product a batch more would not fit of (0.113): it stands still until
 * some of that is out.
 *
 * Returns: (transfer none) (nullable): its name, %NULL when all of it fits
 */
const gchar *
craft_refinery_no_room(
	CraftBlockEntity *entity,
	GHashTable       *yields
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	g_return_val_if_fail(CRAFT_IS_REFINERY(entity), NULL);
	g_return_val_if_fail(yields != NULL, NULL);
	g_hash_table_iter_init(&iter, yields);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (GPOINTER_TO_UINT(g_hash_table_lookup(CRAFT_REFINERY(entity)->products, k)) + GPOINTER_TO_UINT(v) > REFINERY_PRODUCT)
			return k;
	return NULL;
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

	/* 1. refine (a tick of a batch) when there is crude, power and room for every product */
	if (yields != NULL && self->crude_mb >= craft_refining_table_get_batch(table) &&
	    machine_powered(&self->power, "refinery"))
	{
		gboolean room;

		self->full = craft_refinery_no_room(entity, yields);
		room = self->full == NULL;
		if (room)
			self->running = MACHINE_RUN_HOLD;
		if (room && ++self->progress >= craft_refining_table_get_ticks(table))
		{
			self->progress = 0;
			/* a batch done: its smoke (0.47) */
			craft_pollution_from_machine(entity, ctx, "refinery", 1);
			self->crude_mb -= craft_refining_table_get_batch(table);
			g_hash_table_iter_init(&iter, yields);
			while (g_hash_table_iter_next(&iter, &k, &v))
				g_hash_table_insert(self->products, k,
				                    GUINT_TO_POINTER(GPOINTER_TO_UINT(g_hash_table_lookup(self->products, k)) + GPOINTER_TO_UINT(v)));
			if (self->crude_mb == 0)
				self->crude = NULL;
		}
		changed = TRUE;
	}

	else
	{
		self->full = NULL;
		if (self->running > 0)
			self->running--;
	}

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

/* the product of that name it has made some of already, as its own string;
 * NULL: none is (a name from a client or a file is not kept as it comes) */
static const gchar *
refinery_product(
	CraftRefinery *self,
	const gchar   *name
){
	GHashTableIter iter;
	gpointer k;

	g_hash_table_iter_init(&iter, self->products);
	while (g_hash_table_iter_next(&iter, &k, NULL))
		if (g_strcmp0(k, name) == 0)
			return k;
	return NULL;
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
	g_variant_dict_insert(state, "crude", "s", self->crude != NULL ? self->crude : "");
	g_variant_dict_insert(state, "crude-mb", "u", self->crude_mb);
	g_variant_dict_insert(state, "progress", "u", self->progress);
	g_variant_builder_init(&b, G_VARIANT_TYPE("a{su}"));
	g_hash_table_iter_init(&iter, self->products);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (GPOINTER_TO_UINT(v) > 0)
			g_variant_builder_add(&b, "{su}", (const gchar *)k, GPOINTER_TO_UINT(v));
	g_variant_dict_insert_value(state, "products", g_variant_builder_end(&b));
	if (self->tap != NULL)
		g_variant_dict_insert(state, "tap", "s", self->tap);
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
	g_variant_lookup(state, "crude-mb", "u", &self->crude_mb);
	g_variant_lookup(state, "progress", "u", &self->progress);
	g_variant_lookup(state, "crude", "&s", &crude);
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
	{
		const gchar *tap = NULL;

		self->tap = g_variant_lookup(state, "tap", "&s", &tap) ? refinery_product(self, tap) : NULL;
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
	guint n = 0;

	machine_power_bar(props, &self->power, "refinery");
	add_bar(props, self->crude != NULL ? self->crude : "Crude", self->crude_mb, REFINERY_CRUDE);
	keys = g_list_sort(keys, (GCompareFunc)g_strcmp0);
	/* (it stood still, and nothing said why) */
	if (self->full != NULL)
	{
		g_autofree gchar *line = g_strdup_printf("text:Stopped: full of %s. Take some out.", self->full);

		g_variant_dict_insert(props, g_strdelimit(line, "_", ' '), "d", 0.0);
	}
	/* (0.124: a bolt had taken the pumpjack, and here it said 0 of 8000) */
	else if (self->crude_mb == 0)
		g_variant_dict_insert(props, "text:No crude comes in. A pumpjack over oil, with power, pumps it through pipes.", "d", 0.0);
	/* what a canister held to it gets (0.113): of heavy crude it took eighteen
	 * cans of other things before there was one of gasoline */
	if (keys != NULL)
		g_variant_dict_insert(props, "button:00:tap:", "s", (self->tap == NULL) ? "*Fill: any" : "Fill: any");
	for (l = keys; l != NULL; l = l->next)
	{
		g_autofree gchar *id = g_strdup_printf("button:%02u:tap:%s", ++n, (const gchar *)l->data);
		g_autofree gchar *label = g_strdup_printf("%sFill: %s", (self->tap == l->data) ? "*" : "", (const gchar *)l->data);

		add_bar(props, l->data, GPOINTER_TO_UINT(g_hash_table_lookup(self->products, l->data)), REFINERY_PRODUCT);
		g_variant_dict_insert(props, id, "s", g_strdelimit(label, "_", ' '));
	}
}

static void
craft_refinery_action(
	CraftBlockEntity *entity,
	const gchar      *id,
	const gchar      *arg
){
	CraftRefinery *self = CRAFT_REFINERY(entity);

	(void)arg;
	if (!g_str_has_prefix(id, "tap:"))
		return;
	self->tap = refinery_product(self, id + 4);
	craft_block_entity_changed(entity);
}

/**
 * craft_refinery_get_full: (skip)
 * @entity: a refinery, or anything
 *
 * Returns: (transfer none) (nullable): the product it has no more room for
 *   and stands still for, %NULL for none (0.113)
 */
const gchar *
craft_refinery_get_full(
	CraftBlockEntity *entity
){
	return CRAFT_IS_REFINERY(entity) ? CRAFT_REFINERY(entity)->full : NULL;
}

/**
 * craft_refinery_get_tap: (skip)
 * @entity: a refinery, or anything
 *
 * Returns: (transfer none) (nullable): the product its canisters are filled
 *   with, %NULL for whatever there is most of (0.113)
 */
const gchar *
craft_refinery_get_tap(
	CraftBlockEntity *entity
){
	return CRAFT_IS_REFINERY(entity) ? CRAFT_REFINERY(entity)->tap : NULL;
}

/**
 * craft_refinery_most: (skip)
 * @entity: a block entity
 * @least: how much there has to be
 *
 * Returns: (transfer none) (nullable): the product a refinery has most of,
 *   %NULL with less than @least of each, or for anything else (0.97)
 */
const gchar *
craft_refinery_most(
	CraftBlockEntity *entity,
	guint             least
){
	const gchar *best = NULL;
	guint most = 0;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	if (!CRAFT_IS_REFINERY(entity))
		return NULL;
	/* (it was told what: that or nothing) */
	if (CRAFT_REFINERY(entity)->tap != NULL)
		return (GPOINTER_TO_UINT(g_hash_table_lookup(CRAFT_REFINERY(entity)->products, CRAFT_REFINERY(entity)->tap)) >= MAX(least, 1u))
		       ? CRAFT_REFINERY(entity)->tap : NULL;
	g_hash_table_iter_init(&iter, CRAFT_REFINERY(entity)->products);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (GPOINTER_TO_UINT(v) >= MAX(least, 1u) && GPOINTER_TO_UINT(v) > most)
		{
			most = GPOINTER_TO_UINT(v);
			best = k;
		}
	return best;
}

/**
 * craft_refinery_drain: (skip)
 * @entity: a refinery
 * @fluid: (transfer none): a product, as craft_refinery_most() gives it
 * @want: mB wanted
 *
 * Returns: mB taken out (0.97)
 */
guint
craft_refinery_drain(
	CraftBlockEntity *entity,
	const gchar      *fluid,
	guint             want
){
	CraftRefinery *self;
	guint have;
	guint took;

	g_return_val_if_fail(CRAFT_IS_REFINERY(entity), 0);
	self = CRAFT_REFINERY(entity);
	have = GPOINTER_TO_UINT(g_hash_table_lookup(self->products, fluid));
	took = MIN(have, want);
	if (took > 0)
	{
		g_hash_table_insert(self->products, (gpointer)fluid, GUINT_TO_POINTER(have - took));
		craft_block_entity_changed(entity);
	}
	return took;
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
	be->action = craft_refinery_action;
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
	/* logistics (0.28): conveyor drives, inserters, sorters */
	{
		CraftBlockEntity *l = craft_logistic_new_for_block(block, items);

		if (l != NULL)
			return l;
	}
	/* global networks' devices (0.27): substations, terminals, pumps, valves, meters, loaders */
	{
		CraftBlockEntity *unit = craft_net_unit_new_for_block(block);

		if (unit != NULL)
			return unit;
	}
	/* the oil chain of 0.26: columns, crackers, chemical plants, rigs, wells */
	{
		CraftBlockEntity *plant = craft_plant_new_for_block(block, items);

		if (plant != NULL)
			return plant;
	}
	if (g_strcmp0(block, "pumpjack") == 0)
		return g_object_new(CRAFT_TYPE_PUMPJACK, NULL);
	/* a fuel pump (0.30) is a tank that vehicles fill from */
	if (g_strcmp0(block, "tank") == 0 || g_strcmp0(block, "fuel_pump") == 0)
	{
		CraftTank *t = g_object_new(CRAFT_TYPE_TANK, NULL);

		t->items = g_object_ref(items);
		craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(t), craft_inventory_new(2, items));
		return CRAFT_BLOCK_ENTITY(t);
	}
	if (g_strcmp0(block, "refinery") == 0)
		return g_object_new(CRAFT_TYPE_REFINERY, NULL);
	/* every other device of data/power.yaml (generators, panels, lamps...) */
	{
		CraftPowerTable *table = craft_power_table_get_default();
		const CraftPowerSpec *spec = (table != NULL) ? craft_power_table_get_spec(table, block) : NULL;

		if (spec != NULL && spec->kind != CRAFT_POWER_KIND_MACHINE)
			return craft_power_unit_new(spec, items, smelting);
	}
	return NULL;
}
