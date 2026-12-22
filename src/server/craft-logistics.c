/* craft-logistics.c - conveyor belts, inserters, sorters and item pipes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Belts are plain blocks (conveyor_belt, fast_conveyor, express_conveyor:
 * 1.5, 3 and 6 blocks a second).  A powered conveyor drive runs the belts
 * it touches, a chain of up to CRAFT_DRIVE_REACH of them, by marking them
 * in its region every few ticks (craft_entity_tick_mark_belt()); a dropped
 * item lying on a running belt is carried along it, toward the belt's back
 * (away from whoever placed it), by craft_item_entity_tick().
 *
 * Inserters (and fast inserters, four times as often) take one item from
 * behind them (an inventory's output, or an item lying there or on a belt
 * there) and put it in front (into an inventory that takes it, down an
 * item pipe to the nearest inventory that does, onto a belt, or on the
 * ground).  A sorter puts items matching its filter in front and the rest
 * to its right.  The filter is an item in an inserter's or sorter's slot
 * (only its kind counts) or set by a computer (setFilter).  Drives and
 * inserters run on 200-250 V AC (data/power.yaml).
 */

#include "librecraft.h"

#include <math.h>
#include <string.h>

#define INSERTER_EVERY       (20)
#define FAST_INSERTER_EVERY  (5)
#define DRIVE_EVERY          (10)

static const gint front_of[4][3] = { { 0, 0, -1 }, { 1, 0, 0 }, { 0, 0, 1 }, { -1, 0, 0 } };

struct _CraftLogistic
{
	CraftBlockEntity   parent_instance;

	CraftLogisticKind  kind;
	CraftItemRegistry *items;     /* (owned) */
	const gchar       *filter;    /* interned item name set by a computer, or NULL */
	CraftPowerFlow     flow;
	gdouble            wanted;
	guint              ticks;
	guint              moved;     /* items moved (a drive: belts it runs) */
	guint              running;
};

static void craft_logistic_power_init (CraftPowerDeviceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftLogistic, craft_logistic, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_logistic_power_init))

static const gchar *const logistic_blocks[] = { "conveyor_drive", "inserter", "fast_inserter", "sorter" };

/**
 * craft_logistics_belt_speed:
 * @block: (nullable): a block name
 *
 * Returns: blocks a second the belt @block carries items, 0 for no belt
 */
gdouble
craft_logistics_belt_speed(
	const gchar *block
){
	if (g_strcmp0(block, "conveyor_belt") == 0)
		return 1.5;
	if (g_strcmp0(block, "fast_conveyor") == 0)
		return 3.0;
	if (g_strcmp0(block, "express_conveyor") == 0)
		return 6.0;
	return 0.0;
}

/* ── inventories ─────────────────────────────────────────────────────── */

/* the slots items may be taken from: a machine's outputs only, a chest's all */
static void
output_slots(
	CraftBlockEntity *e,
	guint            *first,
	guint            *last
){
	const gchar *kind = craft_block_entity_get_kind(e);
	CraftInventory *inv = craft_block_entity_get_inventory(e);
	guint n = (inv != NULL) ? craft_inventory_get_size(inv) : 0;

	*first = 1;
	*last = 0;    /* none */
	if (n == 0)
		return;
	if (g_strcmp0(kind, "chest") == 0)
	{
		*first = 0;
		*last = n - 1;
	}
	else if (g_strcmp0(kind, "furnace") == 0 && n >= 3)
		*first = *last = 2;
	else if (CRAFT_IS_PROCESSOR(e))
		*first = *last = craft_processor_output_slot(CRAFT_PROCESSOR(e));    /* a workshop machine (0.41) */
	else if (CRAFT_IS_PLANT(e))
		*first = *last = (craft_plant_get_kind(CRAFT_PLANT(e)) == CRAFT_PLANT_CHEMICAL) ? 2 : 0;
	else if (CRAFT_IS_POWER_UNIT(e) && craft_power_unit_get_spec(CRAFT_POWER_UNIT(e))->kind == CRAFT_POWER_KIND_CRAFTER && n >= 10)
		*first = *last = 9;    /* an auto-crafter's output (0.35) */
	else if (CRAFT_IS_POWER_UNIT(e) && n >= 2)
		*first = *last = 1;    /* a generator's empty canisters, an electric furnace's output */
	else if (g_strcmp0(kind, "tank") == 0 && n >= 2)
		*first = *last = 1;    /* full canisters */
}

/**
 * craft_logistics_extract:
 * @entity: a block entity
 * @filter: an item to take only, or 0 for any
 * @out: (out caller-allocates): the one item taken
 *
 * Takes one item from an inventory's outputs (a chest's any slot, a
 * furnace's output, a generator's empty canisters...), never from what a
 * machine works on.
 *
 * Returns: whether one was taken
 */
gboolean
craft_logistics_extract(
	CraftBlockEntity *entity,
	guint16           filter,
	CraftItemStack   *out
){
	CraftInventory *inv;
	guint first;
	guint last;
	guint i;

	g_return_val_if_fail(CRAFT_IS_BLOCK_ENTITY(entity) && out != NULL, FALSE);
	inv = craft_block_entity_get_inventory(entity);
	if (inv == NULL)
		return FALSE;
	output_slots(entity, &first, &last);
	for (i = first; i <= last && i < craft_inventory_get_size(inv); i++)
	{
		CraftItemStack st = *craft_inventory_get(inv, i);

		if (craft_item_stack_is_empty(&st) || (filter != 0 && st.item != filter))
			continue;
		*out = st;
		out->count = 1;
		st.count--;
		craft_inventory_set(inv, i, st.count > 0 ? &st : NULL);
		craft_block_entity_changed(entity);
		return TRUE;
	}
	return FALSE;
}

/**
 * craft_logistics_insert:
 * @entity: a block entity
 * @stack: one item (only its kind and one of it count)
 * @items: the item registry (stack sizes)
 *
 * Puts one item in the first slot that takes it (a furnace's input or
 * fuel, a chest's any) with room: onto a stack of it first, then an empty
 * slot.
 *
 * Returns: whether it found a place
 */
gboolean
craft_logistics_insert(
	CraftBlockEntity     *entity,
	const CraftItemStack *stack,
	CraftItemRegistry    *items
){
	CraftInventory *inv;
	const CraftItemDef *def;
	guint max;
	guint pass;
	guint i;

	g_return_val_if_fail(CRAFT_IS_BLOCK_ENTITY(entity) && stack != NULL, FALSE);
	inv = craft_block_entity_get_inventory(entity);
	if (inv == NULL || craft_item_stack_is_empty(stack) || CRAFT_IS_COMPUTER(entity))
		return FALSE;
	def = (items != NULL) ? craft_item_registry_get(items, stack->item) : NULL;
	max = (def != NULL && def->max_stack > 0) ? def->max_stack : 64;
	/* an auto-crafter (0.35): only into the grid slots patterned for the
	 * item, the emptiest first, so a recipe's slots fill evenly */
	if (CRAFT_IS_POWER_UNIT(entity) && craft_power_unit_get_spec(CRAFT_POWER_UNIT(entity))->kind == CRAFT_POWER_KIND_CRAFTER)
	{
		gint best = -1;
		guint best_count = G_MAXUINT;

		for (i = 0; i < 9 && i < craft_inventory_get_size(inv); i++)
		{
			const CraftItemStack *have = craft_inventory_get(inv, i);
			guint count = craft_item_stack_is_empty(have) ? 0 : have->count;

			if (craft_power_unit_get_pattern(CRAFT_POWER_UNIT(entity), i) != stack->item || count >= max)
				continue;
			if (count < best_count)
			{
				best = (gint)i;
				best_count = count;
			}
		}
		if (best < 0)
			return FALSE;
		{
			CraftItemStack more = *stack;

			more.count = (guint16)(best_count + 1);
			more.damage = 0;
			craft_inventory_set(inv, (guint)best, &more);
			craft_block_entity_changed(entity);
		}
		return TRUE;
	}
	/* the slots a machine's outputs are never filled from outside */
	for (pass = 0; pass < 2; pass++)
	{
		for (i = 0; i < craft_inventory_get_size(inv); i++)
		{
			const CraftItemStack *have = craft_inventory_get(inv, i);
			guint first;
			guint last;

			output_slots(entity, &first, &last);
			if (g_strcmp0(craft_block_entity_get_kind(entity), "chest") != 0 && i >= first && i <= last)
				continue;
			if (!craft_block_entity_accepts(entity, i, stack->item))
				continue;
			if (pass == 0 && !craft_item_stack_is_empty(have) && craft_item_stack_can_merge(have, stack) && have->count < max)
			{
				CraftItemStack more = *have;

				more.count++;
				craft_inventory_set(inv, i, &more);
				craft_block_entity_changed(entity);
				return TRUE;
			}
			if (pass == 1 && craft_item_stack_is_empty(have))
			{
				CraftItemStack one = *stack;

				one.count = 1;
				craft_inventory_set(inv, i, &one);
				craft_block_entity_changed(entity);
				return TRUE;
			}
		}
	}
	return FALSE;
}

/* ── power ───────────────────────────────────────────────────────────── */

static const CraftPowerSpec *
logistic_spec(
	CraftLogistic *self
){
	CraftPowerTable *table = craft_power_table_get_default();

	return (table != NULL) ? craft_power_table_get_spec(table, logistic_blocks[self->kind]) : NULL;
}

static guint
logistic_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	const CraftPowerSpec *spec = logistic_spec(CRAFT_LOGISTIC(dev));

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
logistic_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	CraftLogistic *self = CRAFT_LOGISTIC(dev);
	const CraftPowerSpec *spec = logistic_spec(self);

	(void)port;
	(void)dt;
	self->wanted = (spec != NULL && craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(dev))) ? spec->watts : 0.0;
	return self->wanted;
}

static void
logistic_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	(void)port;
	(void)dt;
	CRAFT_LOGISTIC(dev)->flow = *flow;
}

static void
craft_logistic_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = logistic_ports;
	iface->want = logistic_want;
	iface->settle = logistic_settle;
}

static gboolean
powered(
	CraftLogistic *self
){
	if (logistic_spec(self) == NULL)
		return craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(self));
	return self->wanted > 0.0 && self->flow.given >= self->wanted * 0.9;
}

/* ── the work ────────────────────────────────────────────────────────── */

/* the filter: a computer's, or the kind in the slot; 0 for none */
static guint16
filter_item(
	CraftLogistic *self
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));

	if (self->filter != NULL)
		return craft_item_registry_lookup(self->items, self->filter);
	if (inv != NULL && !craft_item_stack_is_empty(craft_inventory_get(inv, 0)))
		return craft_inventory_get(inv, 0)->item;
	return 0;
}

static const gchar *
block_at(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z
){
	LrgVoxelWorld *world = craft_entity_tick_get_world(ctx);

	return lrg_voxel_block_registry_get_name(lrg_voxel_world_get_registry(world), lrg_voxel_world_get_voxel(world, x, y, z));
}

/* runs the belts the drive touches, breadth first, CRAFT_DRIVE_REACH of them */
static guint
run_belts(
	CraftLogistic   *self,
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z
){
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	g_autoptr(GArray) queue = g_array_new(FALSE, FALSE, sizeof(gint) * 3);
	gint start[3] = { x, y, z };
	guint head;
	guint belts = 0;

	(void)self;
	g_array_append_vals(queue, start, 1);
	g_hash_table_add(seen, g_memdup2(&(gint64){ ((gint64)x << 40) ^ ((gint64)y << 20) ^ z }, sizeof(gint64)));
	for (head = 0; head < queue->len && belts < CRAFT_DRIVE_REACH; head++)
	{
		gint cur[3];
		guint d;
		static const gint dirs[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };

		memcpy(cur, &g_array_index(queue, gint, head * 3), sizeof(cur));
		for (d = 0; d < 6 && belts < CRAFT_DRIVE_REACH; d++)
		{
			gint n[3] = { cur[0] + dirs[d][0], cur[1] + dirs[d][1], cur[2] + dirs[d][2] };
			gint64 key = ((gint64)n[0] << 40) ^ ((gint64)n[1] << 20) ^ n[2];
			gdouble speed;

			if (g_hash_table_contains(seen, &key) || !craft_entity_tick_block_is_loaded(ctx, n[0], n[1], n[2]))
				continue;
			g_hash_table_add(seen, g_memdup2(&key, sizeof(key)));
			speed = craft_logistics_belt_speed(block_at(ctx, n[0], n[1], n[2]));
			if (speed <= 0.0)
				continue;
			craft_entity_tick_mark_belt(ctx, n[0], n[1], n[2], speed);
			belts++;
			g_array_append_vals(queue, n, 1);
		}
	}
	return belts;
}

/* takes one item from the block behind (its inventory, or lying there or on its belt) */
static gboolean
take_from(
	CraftLogistic   *self,
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z,
	guint16          filter,
	CraftItemStack  *out
){
	CraftBlockEntity *src = craft_entity_tick_block_entity_at(ctx, x, y, z);
	gint sx;
	gint sy;
	gint sz;

	/* Fix: CWE-284 - an inserter outside a claim must not empty a chest inside it */
	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &sx, &sy, &sz);
	if (!craft_entity_tick_claims_link(ctx, sx, sz, x, z))
		return FALSE;
	if (src != NULL && craft_block_entity_get_inventory(src) != NULL)
		return craft_logistics_extract(src, filter, out);
	if (craft_logistics_belt_speed(block_at(ctx, x, y, z)) > 0.0 && craft_entity_tick_take_item(ctx, x, y + 1, z, filter, out))
		return TRUE;
	return craft_entity_tick_take_item(ctx, x, y, z, filter, out);
}

/* puts one item into the block at (x, y, z): an inventory, an item pipe, a belt, the ground */
static gboolean
put_into(
	CraftLogistic        *self,
	CraftEntityTick      *ctx,
	gint                  x,
	gint                  y,
	gint                  z,
	const CraftItemStack *stack
){
	CraftBlockEntity *dst = craft_entity_tick_block_entity_at(ctx, x, y, z);
	const gchar *block;
	gdouble pos[3] = { x + 0.5, y + 0.15, z + 0.5 };
	gint sx;
	gint sy;
	gint sz;

	/* Fix: CWE-284 - nor may it fill (or drop things on) land of a claim it does not stand in */
	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &sx, &sy, &sz);
	if (!craft_entity_tick_claims_link(ctx, sx, sz, x, z))
		return FALSE;
	if (dst != NULL)
		return craft_block_entity_get_inventory(dst) != NULL && craft_logistics_insert(dst, stack, self->items);
	if (craft_entity_tick_insert_via_pipes(ctx, CRAFT_BLOCK_ENTITY(self), x, y, z, stack))
		return TRUE;
	block = block_at(ctx, x, y, z);
	if (craft_logistics_belt_speed(block) > 0.0)
	{
		/* one item to a spot: wait for the last one to move on */
		if (craft_entity_tick_items_at(ctx, x, y + 1, z) > 0)
			return FALSE;
		pos[1] = y + 1.05;
		craft_entity_tick_place_item(ctx, pos, stack);
		return TRUE;
	}
	if (g_strcmp0(block, "air") == 0 || block == NULL)
	{
		craft_entity_tick_place_item(ctx, pos, stack);
		return TRUE;
	}
	return FALSE;
}

static void
craft_logistic_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftLogistic *self = CRAFT_LOGISTIC(entity);
	guint every;
	gint x;
	gint y;
	gint z;
	guint facing;
	const gint *f;
	const gint *r;

	if (ctx == NULL)
		return;
	if (self->running > 0)
		self->running--;
	if (!powered(self))
		return;
	craft_block_entity_get_position(entity, &x, &y, &z);
	self->ticks++;

	/* 1. a drive: its belts run */
	if (self->kind == CRAFT_LOGISTIC_DRIVE)
	{
		if (self->ticks % DRIVE_EVERY == 1)
		{
			guint belts = run_belts(self, ctx, x, y, z);

			if (belts != self->moved)
				craft_block_entity_changed(entity);
			self->moved = belts;
		}
		self->running = (self->moved > 0) ? 40 : 0;
		return;
	}

	/* 2. an inserter or sorter: one item, now and then */
	every = (self->kind == CRAFT_LOGISTIC_FAST_INSERTER) ? FAST_INSERTER_EVERY : INSERTER_EVERY;
	if (self->ticks % every != 0)
		return;
	facing = (lrg_voxel_world_get_state(craft_entity_tick_get_world(ctx), x, y, z) >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3;
	f = front_of[facing];
	r = front_of[(facing + 1) & 3];
	{
		guint16 filter = filter_item(self);
		CraftItemStack item = { 0, 0, 0, 0 };
		gboolean match;
		const gint *to;

		/* a sorter takes anything; an inserter only its filter's kind */
		if (!take_from(self, ctx, x - f[0], y, z - f[2], (self->kind == CRAFT_LOGISTIC_SORTER) ? 0 : filter, &item))
			return;
		match = (filter == 0 || item.item == filter);
		to = (self->kind == CRAFT_LOGISTIC_SORTER && !match) ? r : f;
		if (!put_into(self, ctx, x + to[0], y, z + to[2], &item))
		{
			/* nowhere to go: back where it came from */
			if (!put_into(self, ctx, x - f[0], y, z - f[2], &item))
			{
				gdouble pos[3] = { x - f[0] + 0.5, y + 1.05, z - f[2] + 0.5 };

				craft_entity_tick_place_item(ctx, pos, &item);
			}
			return;
		}
		self->moved++;
		self->running = 10;
		craft_block_entity_changed(entity);
	}
}

/* ── saving, the window ──────────────────────────────────────────────── */

static void
craft_logistic_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftLogistic *self = CRAFT_LOGISTIC(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_logistic_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "filter", "s", self->filter != NULL ? self->filter : "");
	g_variant_dict_insert(state, "moved", "u", self->moved);
}

static void
craft_logistic_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftLogistic *self = CRAFT_LOGISTIC(entity);
	const gchar *filter = NULL;

	CRAFT_BLOCK_ENTITY_CLASS(craft_logistic_parent_class)->load(entity, state);
	if (g_variant_lookup(state, "filter", "&s", &filter) && filter != NULL && filter[0] != '\0')
		craft_logistic_set_filter(self, filter);
	g_variant_lookup(state, "moved", "u", &self->moved);
}

static gboolean
craft_logistic_accepts(
	CraftBlockEntity *entity,
	guint             slot,
	guint16           item
){
	(void)item;
	/* only the filter slot: any one item shows its kind */
	return CRAFT_LOGISTIC(entity)->kind != CRAFT_LOGISTIC_DRIVE && slot == 0;
}

static void
craft_logistic_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftLogistic *self = CRAFT_LOGISTIC(entity);
	const CraftPowerSpec *spec = logistic_spec(self);
	g_autofree gchar *line = NULL;
	g_autofree gchar *key = NULL;
	guint16 filter = filter_item(self);
	const CraftItemDef *def = (filter != 0) ? craft_item_registry_get(self->items, filter) : NULL;

	if (self->kind == CRAFT_LOGISTIC_DRIVE)
		line = g_strdup_printf("%s: runs %u belts", powered(self) ? "Running" : "Off (needs power)", self->moved);
	else
		line = g_strdup_printf("%s: %u moved; filter %s", powered(self) ? "Running" : "Off (needs power)", self->moved,
		                       def != NULL ? def->name : "none");
	key = g_strdup_printf("bar:%s", line);
	g_variant_dict_insert(props, key, "d", powered(self) ? 1.0 : 0.0);
	if (spec != NULL && self->flow.fault != CRAFT_POWER_FAULT_NONE && self->flow.fault != CRAFT_POWER_FAULT_OVERLOAD)
	{
		g_autofree gchar *fault = g_strdup_printf("bar:Power: %s (needs %.0f-%.0f V AC)",
		                                          craft_power_fault_to_string(self->flow.fault), spec->min_voltage,
		                                          spec->max_voltage);

		g_variant_dict_insert(props, fault, "d", 0.0);
	}
}

static guint16
craft_logistic_block_state(
	CraftBlockEntity *entity
){
	return CRAFT_LOGISTIC(entity)->running > 0 ? CRAFT_MACHINE_STATE_RUNNING : 0;
}

static void
craft_logistic_dispose(
	GObject *object
){
	g_clear_object(&CRAFT_LOGISTIC(object)->items);
	G_OBJECT_CLASS(craft_logistic_parent_class)->dispose(object);
}

static void
craft_logistic_class_init(
	CraftLogisticClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = craft_logistic_dispose;
	be->kind = "logistic";
	be->tick = craft_logistic_tick;
	be->save = craft_logistic_save;
	be->load = craft_logistic_load;
	be->accepts = craft_logistic_accepts;
	be->describe = craft_logistic_describe;
	be->block_state = craft_logistic_block_state;
}

static void
craft_logistic_init(
	CraftLogistic *self
){
	(void)self;
}

/**
 * craft_logistic_new_for_block:
 * @block: a block name
 * @items: the item registry
 *
 * Returns: (transfer full) (nullable): the device @block is, or %NULL
 */
CraftBlockEntity *
craft_logistic_new_for_block(
	const gchar       *block,
	CraftItemRegistry *items
){
	guint i;

	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(items), NULL);
	for (i = 0; i < G_N_ELEMENTS(logistic_blocks); i++)
	{
		if (g_strcmp0(block, logistic_blocks[i]) == 0)
		{
			CraftLogistic *self = g_object_new(CRAFT_TYPE_LOGISTIC, NULL);

			self->kind = (CraftLogisticKind)i;
			self->items = g_object_ref(items);
			if (self->kind != CRAFT_LOGISTIC_DRIVE)
				craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(self), craft_inventory_new(1, items));
			return CRAFT_BLOCK_ENTITY(self);
		}
	}
	return NULL;
}

/**
 * craft_logistic_get_kind:
 * @self: a device
 *
 * Returns: what it is
 */
CraftLogisticKind
craft_logistic_get_kind(
	CraftLogistic *self
){
	g_return_val_if_fail(CRAFT_IS_LOGISTIC(self), CRAFT_LOGISTIC_DRIVE);
	return self->kind;
}

/**
 * craft_logistic_set_filter:
 * @self: an inserter or sorter
 * @item: (nullable): an item's name, or %NULL (or "") for none (the slot's
 *   item, if any, then filters)
 *
 * What it moves (an inserter) or sends in front (a sorter); a computer's
 * setFilter.
 *
 * Returns: whether @item is an item (or none)
 */
gboolean
craft_logistic_set_filter(
	CraftLogistic *self,
	const gchar   *item
){
	g_return_val_if_fail(CRAFT_IS_LOGISTIC(self), FALSE);

	if (item == NULL || item[0] == '\0')
	{
		self->filter = NULL;
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
		return TRUE;
	}
	if (craft_item_registry_lookup(self->items, item) == 0)
		return FALSE;
	self->filter = g_intern_string(item);
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	return TRUE;
}

/**
 * craft_logistic_get_filter:
 * @self: an inserter or sorter
 *
 * Returns: (nullable): the filter a computer set, or %NULL
 */
const gchar *
craft_logistic_get_filter(
	CraftLogistic *self
){
	g_return_val_if_fail(CRAFT_IS_LOGISTIC(self), NULL);
	return self->filter;
}

/**
 * craft_logistic_get_moved:
 * @self: a device
 *
 * Returns: items it has moved (a drive: the belts it runs)
 */
guint
craft_logistic_get_moved(
	CraftLogistic *self
){
	g_return_val_if_fail(CRAFT_IS_LOGISTIC(self), 0);
	return self->moved;
}
