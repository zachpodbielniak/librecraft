/* craft-block-entity.c - blocks that carry state: chests, furnaces
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A block entity is the part of a block that an id cannot hold.  The
 * base keeps the position and an optional inventory and turns inventory
 * changes into ::changed; subclasses add rules (which slot takes what)
 * and ticks.  State is saved as a vardict so a subclass can add keys
 * without a format change; unknown keys are ignored on load.
 */

#include "librecraft.h"
#include "craft-server-private.h"

typedef struct
{
	gint            pos[3];
	gboolean        disabled;      /* switched off (by a computer) */
	CraftInventory *inventory;   /* (owned) (nullable) */
	gulong          inventory_handler;
	gchar          *owner;         /* (owned) (nullable) who put it down (0.44) */
} CraftBlockEntityPrivate;

G_DEFINE_ABSTRACT_TYPE_WITH_PRIVATE(CraftBlockEntity, craft_block_entity, G_TYPE_OBJECT)

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
craft_block_entity_dispose(
	GObject *object
){
	CraftBlockEntityPrivate *p = craft_block_entity_get_instance_private(CRAFT_BLOCK_ENTITY(object));

	if (p->inventory != NULL && p->inventory_handler != 0)
		g_clear_signal_handler(&p->inventory_handler, p->inventory);
	g_clear_object(&p->inventory);
	g_clear_pointer(&p->owner, g_free);
	G_OBJECT_CLASS(craft_block_entity_parent_class)->dispose(object);
}

/* the base saves and loads the inventory, the rest is the subclass's */
static void
craft_block_entity_real_save(
	CraftBlockEntity *self,
	GVariantDict     *state
){
	CraftBlockEntityPrivate *p = craft_block_entity_get_instance_private(self);

	if (p->inventory != NULL)
		g_variant_dict_insert_value(state, "items", craft_inventory_to_variant(p->inventory));
	if (p->disabled)
		g_variant_dict_insert(state, "disabled", "b", TRUE);
	if (p->owner != NULL)
		g_variant_dict_insert(state, "owner", "s", p->owner);
}

static void
craft_block_entity_real_load(
	CraftBlockEntity *self,
	GVariant         *state
){
	CraftBlockEntityPrivate *p = craft_block_entity_get_instance_private(self);
	g_autoptr(GVariant) items = NULL;

	g_variant_lookup(state, "disabled", "b", &p->disabled);
	{
		const gchar *owner = NULL;

		/* a player's name (0.44): letters, digits and _ only */
		if (g_variant_lookup(state, "owner", "&s", &owner) && craft_claim_name_is_valid(owner))
			craft_block_entity_set_owner(self, owner);
	}
	if (p->inventory == NULL)
		return;
	items = craft_item_stacks_lookup(state, "items");
	if (items != NULL)
		craft_inventory_set_from_variant(p->inventory, items);
}

static void
craft_block_entity_class_init(
	CraftBlockEntityClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = craft_block_entity_dispose;
	klass->save = craft_block_entity_real_save;
	klass->load = craft_block_entity_real_load;

	/**
	 * CraftBlockEntity::changed:
	 * @self: the block entity
	 *
	 * Its saved or shown state changed (contents, progress).
	 */
	signals[SIGNAL_CHANGED] =
		g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
craft_block_entity_init(
	CraftBlockEntity *self
){
	(void)self;
}

static void
on_inventory_changed(
	CraftInventory   *inventory,
	gint              slot,
	CraftBlockEntity *self
){
	(void)inventory;
	(void)slot;
	craft_block_entity_changed(self);
}

/**
 * craft_block_entity_set_inventory:
 * @self: a block entity without one yet
 * @inventory: (transfer full): its slots
 *
 * Gives a block entity its slots (subclass factories call it once).
 * Their changes emit #CraftBlockEntity::changed.
 */
void
craft_block_entity_set_inventory(
	CraftBlockEntity *self,
	CraftInventory   *inventory
){
	CraftBlockEntityPrivate *p;

	g_return_if_fail(CRAFT_IS_BLOCK_ENTITY(self));
	g_return_if_fail(CRAFT_IS_INVENTORY(inventory));
	p = craft_block_entity_get_instance_private(self);
	g_return_if_fail(p->inventory == NULL);
	p->inventory = inventory;
	p->inventory_handler = g_signal_connect(inventory, "changed", G_CALLBACK(on_inventory_changed), self);
}

/**
 * craft_block_entity_get_kind:
 * @self: a block entity
 *
 * Returns: (transfer none): its kind ("chest", "furnace")
 */
const gchar *
craft_block_entity_get_kind(
	CraftBlockEntity *self
){
	g_return_val_if_fail(CRAFT_IS_BLOCK_ENTITY(self), NULL);
	return CRAFT_BLOCK_ENTITY_GET_CLASS(self)->kind;
}

/**
 * craft_block_entity_get_position:
 * @self: a block entity
 * @x: (out) (optional): its block X
 * @y: (out) (optional): its block Y
 * @z: (out) (optional): its block Z
 *
 * Where its block is.
 */
void
craft_block_entity_get_position(
	CraftBlockEntity *self,
	gint             *x,
	gint             *y,
	gint             *z
){
	CraftBlockEntityPrivate *p;

	g_return_if_fail(CRAFT_IS_BLOCK_ENTITY(self));
	p = craft_block_entity_get_instance_private(self);
	if (x != NULL)
		*x = p->pos[0];
	if (y != NULL)
		*y = p->pos[1];
	if (z != NULL)
		*z = p->pos[2];
}

/**
 * craft_block_entity_set_position:
 * @self: a block entity
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Places it (the server does, when its block is placed or loaded).
 */
void
craft_block_entity_set_position(
	CraftBlockEntity *self,
	gint              x,
	gint              y,
	gint              z
){
	CraftBlockEntityPrivate *p;

	g_return_if_fail(CRAFT_IS_BLOCK_ENTITY(self));
	p = craft_block_entity_get_instance_private(self);
	p->pos[0] = x;
	p->pos[1] = y;
	p->pos[2] = z;
}

/**
 * craft_block_entity_get_inventory:
 * @self: a block entity
 *
 * Returns: (transfer none) (nullable): its slots, if it has any
 */
CraftInventory *
craft_block_entity_get_inventory(
	CraftBlockEntity *self
){
	CraftBlockEntityPrivate *p;

	g_return_val_if_fail(CRAFT_IS_BLOCK_ENTITY(self), NULL);
	p = craft_block_entity_get_instance_private(self);
	return p->inventory;
}

/**
 * craft_block_entity_set_owner:
 * @self: a block entity
 * @owner: (nullable): the player who put it down
 *
 * (0.44) Whose it is: research desks research for their owner, machines
 * make only what their owner has researched.
 */
void
craft_block_entity_set_owner(
	CraftBlockEntity *self,
	const gchar      *owner
){
	CraftBlockEntityPrivate *p;

	g_return_if_fail(CRAFT_IS_BLOCK_ENTITY(self));
	p = craft_block_entity_get_instance_private(self);
	g_free(p->owner);
	p->owner = g_strdup(owner);
}

/**
 * craft_block_entity_get_owner:
 * @self: a block entity
 *
 * Returns: (transfer none) (nullable): who put it down (%NULL: unknown,
 *   placed before 0.44 or by the world)
 */
const gchar *
craft_block_entity_get_owner(
	CraftBlockEntity *self
){
	g_return_val_if_fail(CRAFT_IS_BLOCK_ENTITY(self), NULL);
	return ((CraftBlockEntityPrivate *)craft_block_entity_get_instance_private(self))->owner;
}

/**
 * craft_block_entity_get_enabled:
 * @self: a block entity
 *
 * Returns: whether it is switched on (a disabled machine does nothing)
 */
gboolean
craft_block_entity_get_enabled(
	CraftBlockEntity *self
){
	CraftBlockEntityPrivate *p;

	g_return_val_if_fail(CRAFT_IS_BLOCK_ENTITY(self), FALSE);
	p = craft_block_entity_get_instance_private(self);
	return !p->disabled;
}

/**
 * craft_block_entity_set_enabled:
 * @self: a block entity
 * @enabled: switch it on or off
 *
 * Switches it; a disabled block entity is not ticked.
 */
void
craft_block_entity_set_enabled(
	CraftBlockEntity *self,
	gboolean          enabled
){
	CraftBlockEntityPrivate *p;

	g_return_if_fail(CRAFT_IS_BLOCK_ENTITY(self));
	p = craft_block_entity_get_instance_private(self);
	if (p->disabled == !enabled)
		return;
	p->disabled = !enabled;
	craft_block_entity_changed(self);
}

/**
 * craft_block_entity_tick:
 * @self: a block entity
 * @ctx: the region's tick context
 *
 * Advances it one server tick (if its kind ticks).
 */
void
craft_block_entity_tick(
	CraftBlockEntity *self,
	CraftEntityTick  *ctx
){
	CraftBlockEntityClass *klass;

	g_return_if_fail(CRAFT_IS_BLOCK_ENTITY(self));
	klass = CRAFT_BLOCK_ENTITY_GET_CLASS(self);
	if (klass->tick != NULL && craft_block_entity_get_enabled(self))
		klass->tick(self, ctx);
}

/**
 * craft_block_entity_save:
 * @self: a block entity
 *
 * Returns: (transfer floating): its state as `a{sv}`
 */
GVariant *
craft_block_entity_save(
	CraftBlockEntity *self
){
	GVariantDict d;

	g_return_val_if_fail(CRAFT_IS_BLOCK_ENTITY(self), NULL);
	g_variant_dict_init(&d, NULL);
	CRAFT_BLOCK_ENTITY_GET_CLASS(self)->save(self, &d);
	return g_variant_dict_end(&d);
}

/**
 * craft_block_entity_load:
 * @self: a block entity
 * @state: `a{sv}` from craft_block_entity_save()
 *
 * Restores its state.  Values of the wrong type are ignored.
 */
void
craft_block_entity_load(
	CraftBlockEntity *self,
	GVariant         *state
){
	g_return_if_fail(CRAFT_IS_BLOCK_ENTITY(self));
	g_return_if_fail(state != NULL && g_variant_is_of_type(state, G_VARIANT_TYPE_VARDICT));
	CRAFT_BLOCK_ENTITY_GET_CLASS(self)->load(self, state);
}

/**
 * craft_block_entity_accepts:
 * @self: a block entity
 * @slot: one of its slots
 * @item: an item
 *
 * Returns: whether a player may put @item into @slot
 */
gboolean
craft_block_entity_accepts(
	CraftBlockEntity *self,
	guint             slot,
	guint16           item
){
	CraftBlockEntityClass *klass;

	g_return_val_if_fail(CRAFT_IS_BLOCK_ENTITY(self), FALSE);
	klass = CRAFT_BLOCK_ENTITY_GET_CLASS(self);
	return (klass->accepts == NULL) ? TRUE : klass->accepts(self, slot, item);
}

/**
 * craft_block_entity_describe:
 * @self: a block entity
 *
 * Returns: (transfer floating): what its window shows beyond the slots,
 *   as `a{sv}` (empty for a chest)
 */
GVariant *
craft_block_entity_describe(
	CraftBlockEntity *self
){
	GVariantDict d;
	CraftBlockEntityClass *klass;
	GVariantIter iter;
	GVariant *props;
	const gchar *key;
	GVariant *value;

	g_return_val_if_fail(CRAFT_IS_BLOCK_ENTITY(self), NULL);
	klass = CRAFT_BLOCK_ENTITY_GET_CLASS(self);
	g_variant_dict_init(&d, NULL);
	if (klass->describe != NULL)
		klass->describe(self, &d);
	props = g_variant_dict_end(&d);
	/* (0.97) a button without words is one nobody can read, and its name was
	 * most likely put into its id, which nothing answers to: eight were */
	g_variant_iter_init(&iter, props);
	while (g_variant_iter_next(&iter, "{&sv}", &key, &value))
	{
		if (g_str_has_prefix(key, "button:") &&
		    (!g_variant_is_of_type(value, G_VARIANT_TYPE_STRING) || *g_variant_get_string(value, NULL) == '\0'))
			g_warning("%s: its button %s has no label", craft_block_entity_get_kind(self), key);
		g_variant_unref(value);
	}
	return props;
}

/**
 * craft_block_entity_changed:
 * @self: a block entity
 *
 * Emits #CraftBlockEntity::changed (subclasses call it when their own
 * state changes; inventory changes emit it already).
 */
void
craft_block_entity_changed(
	CraftBlockEntity *self
){
	g_return_if_fail(CRAFT_IS_BLOCK_ENTITY(self));
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/**
 * craft_block_entity_call:
 * @self: a block entity a computer reaches as a peripheral
 * @computer: (type CraftComputer): the computer calling (during its tick)
 * @method: the method's name
 * @args: (nullable): its argument (a tuple, or one value)
 * @handled: (out): whether @self knows @method; when not, the computer
 *   tries the methods every peripheral has (getInfo, getItems, ...)
 * @error: return location for a #GError
 *
 * A peripheral's own methods: a monitor's write(), a disk drive's
 * getDiskId().  Block entities without any leave @handled %FALSE.
 *
 * Returns: (transfer full) (nullable): the result
 */
GVariant *
craft_block_entity_call(
	CraftBlockEntity *self,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftBlockEntityClass *klass;

	g_return_val_if_fail(CRAFT_IS_BLOCK_ENTITY(self), NULL);
	g_return_val_if_fail(handled != NULL, NULL);
	*handled = FALSE;
	klass = CRAFT_BLOCK_ENTITY_GET_CLASS(self);
	if (klass->call == NULL)
		return NULL;
	return klass->call(self, computer, method, args, handled, error);
}

/**
 * craft_block_entity_action:
 * @self: a block entity with its window open
 * @id: the button pressed (a `button:<n>:<id>` property's id)
 * @arg: what came with it (often "")
 *
 * A button in its window was pressed (#CRAFT_PACKET_CONTAINER_ACTION).
 * Called on the thread ticking its region.
 */
void
craft_block_entity_action(
	CraftBlockEntity *self,
	const gchar      *id,
	const gchar      *arg
){
	CraftBlockEntityClass *klass;

	g_return_if_fail(CRAFT_IS_BLOCK_ENTITY(self));
	klass = CRAFT_BLOCK_ENTITY_GET_CLASS(self);
	if (klass->action != NULL && id != NULL)
		klass->action(self, id, arg != NULL ? arg : "");
}

/* ── chests ──────────────────────────────────────────────────────────── */

struct _CraftChest
{
	CraftBlockEntity parent_instance;
};

G_DEFINE_FINAL_TYPE(CraftChest, craft_chest, CRAFT_TYPE_BLOCK_ENTITY)

static void
craft_chest_class_init(
	CraftChestClass *klass
){
	CRAFT_BLOCK_ENTITY_CLASS(klass)->kind = "chest";
}

static void
craft_chest_init(
	CraftChest *self
){
	(void)self;
}

/* ── furnaces ────────────────────────────────────────────────────────── */

struct _CraftFurnace
{
	CraftBlockEntity    parent_instance;

	CraftSmeltingTable *smelting;     /* (owned) */
	CraftItemRegistry  *items;        /* (owned) */
	guint               burn;         /* ticks of fuel left */
	guint               burn_total;   /* what the current fuel lasted */
	guint               cook;         /* ticks into the current item */
	guint16             smoke;        /* a fuel lit since the last tick (0.47), told to the air */
};

G_DEFINE_FINAL_TYPE(CraftFurnace, craft_furnace, CRAFT_TYPE_BLOCK_ENTITY)

static void
craft_furnace_dispose(
	GObject *object
){
	CraftFurnace *self = CRAFT_FURNACE(object);

	g_clear_object(&self->smelting);
	g_clear_object(&self->items);
	G_OBJECT_CLASS(craft_furnace_parent_class)->dispose(object);
}

static void
craft_furnace_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftFurnace *self = CRAFT_FURNACE(entity);

	craft_furnace_step(self);
	/* the fuel it lit goes into the air (0.47) */
	if (self->smoke != 0)
	{
		const CraftItemDef *d = craft_item_registry_get(self->items, self->smoke);

		if (d != NULL)
			craft_pollution_from_item(entity, ctx, d->name, 1);
		self->smoke = 0;
	}
}

/* a burning furnace shows its lit variant (blocks.yaml: furnace variants) */
static guint16
craft_furnace_block_state(
	CraftBlockEntity *entity
){
	return craft_furnace_is_burning(CRAFT_FURNACE(entity)) ? 1 : 0;
}

static void
craft_furnace_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftFurnace *self = CRAFT_FURNACE(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_furnace_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "burn", "u", self->burn);
	g_variant_dict_insert(state, "burn-total", "u", self->burn_total);
	g_variant_dict_insert(state, "cook", "u", self->cook);
}

static void
craft_furnace_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftFurnace *self = CRAFT_FURNACE(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_furnace_parent_class)->load(entity, state);
	g_variant_lookup(state, "burn", "u", &self->burn);
	g_variant_lookup(state, "burn-total", "u", &self->burn_total);
	g_variant_lookup(state, "cook", "u", &self->cook);
	self->burn_total = MAX(self->burn_total, self->burn);
}

/* input takes what smelts, fuel what burns, the output nothing */
static gboolean
craft_furnace_accepts(
	CraftBlockEntity *entity,
	guint             slot,
	guint16           item
){
	CraftFurnace *self = CRAFT_FURNACE(entity);

	switch (slot)
	{
	case CRAFT_FURNACE_INPUT:
		return craft_smelting_table_lookup(self->smelting, item) != NULL;
	case CRAFT_FURNACE_FUEL:
		return craft_smelting_table_get_fuel(self->smelting, item) > 0;
	default:
		return FALSE;
	}
}

static void
craft_furnace_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftFurnace *self = CRAFT_FURNACE(entity);
	const CraftItemStack *in = craft_inventory_get(craft_block_entity_get_inventory(entity), CRAFT_FURNACE_INPUT);
	const CraftSmeltingRecipe *r = craft_smelting_table_lookup(self->smelting, in->item);

	/* fractions, so the client needs no recipe table */
	g_variant_dict_insert(props, "burn", "d", self->burn_total > 0 ? (gdouble)self->burn / self->burn_total : 0.0);
	g_variant_dict_insert(props, "cook", "d", (r != NULL && r->ticks > 0) ? (gdouble)self->cook / r->ticks : 0.0);
}

static void
craft_furnace_class_init(
	CraftFurnaceClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = craft_furnace_dispose;
	be->kind = "furnace";
	be->tick = craft_furnace_tick;
	be->save = craft_furnace_save;
	be->load = craft_furnace_load;
	be->accepts = craft_furnace_accepts;
	be->describe = craft_furnace_describe;
	be->block_state = craft_furnace_block_state;
}

static void
craft_furnace_init(
	CraftFurnace *self
){
	(void)self;
}

/*
 * output_fits:
 *
 * Whether @r's result can go onto the output slot.
 */
static gboolean
output_fits(
	CraftFurnace              *self,
	const CraftSmeltingRecipe *r
){
	const CraftItemStack *out = craft_inventory_get(craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self)),
	                                                CRAFT_FURNACE_OUTPUT);
	const CraftItemDef *def = craft_item_registry_get(self->items, r->result);

	if (craft_item_stack_is_empty(out))
		return TRUE;
	return out->item == r->result && def != NULL && out->count + r->count <= def->max_stack;
}

/**
 * craft_furnace_step:
 * @self: a furnace
 *
 * One tick of smelting: lights new fuel when there is something to smelt
 * and room for it, advances the current item while burning (finishing it
 * moves one input to the output), and lets progress cool when the fire is
 * out.  Emits ::changed when anything moved.
 *
 * Returns: whether anything changed
 */
gboolean
craft_furnace_step(
	CraftFurnace *self
){
	CraftInventory *inv;
	CraftItemStack in = { 0, 0, 0, 0 };
	CraftItemStack fuel = { 0, 0, 0, 0 };
	const CraftSmeltingRecipe *r;
	gboolean can;
	gboolean changed = FALSE;

	g_return_val_if_fail(CRAFT_IS_FURNACE(self), FALSE);
	inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	in = *craft_inventory_get(inv, CRAFT_FURNACE_INPUT);
	fuel = *craft_inventory_get(inv, CRAFT_FURNACE_FUEL);
	r = craft_item_stack_is_empty(&in) ? NULL : craft_smelting_table_lookup(self->smelting, in.item);
	can = (r != NULL && output_fits(self, r));

	/* 1. light the next fuel when the fire is out and there is work */
	if (self->burn == 0 && can && !craft_item_stack_is_empty(&fuel))
	{
		guint ticks = craft_smelting_table_get_fuel(self->smelting, fuel.item);

		if (ticks > 0)
		{
			self->burn = self->burn_total = ticks;
			self->smoke = fuel.item;
			fuel.count--;
			if (fuel.count == 0)
				craft_item_stack_clear(&fuel);
			craft_inventory_set(inv, CRAFT_FURNACE_FUEL, &fuel);
			changed = TRUE;
		}
	}

	/* 2. burn, and cook while there is something to cook */
	if (self->burn > 0)
	{
		self->burn--;
		changed = TRUE;
		if (can)
		{
			self->cook++;
			if (self->cook >= r->ticks)
			{
				CraftItemStack out = *craft_inventory_get(inv, CRAFT_FURNACE_OUTPUT);

				self->cook = 0;
				in.count--;
				if (in.count == 0)
					craft_item_stack_clear(&in);
				craft_inventory_set(inv, CRAFT_FURNACE_INPUT, &in);
				if (craft_item_stack_is_empty(&out))
				{
					out.item = r->result;
					out.count = r->count;
					out.damage = 0;
				}
				else
				{
					out.count = (guint16)(out.count + r->count);
				}
				craft_inventory_set(inv, CRAFT_FURNACE_OUTPUT, &out);
			}
		}
		else if (self->cook > 0)
		{
			self->cook = 0;
		}
	}
	/* 3. out of fuel: the half-cooked item cools */
	else if (self->cook > 0)
	{
		self->cook = (self->cook > 2) ? self->cook - 2 : 0;
		changed = TRUE;
	}

	if (changed)
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	return changed;
}

/**
 * craft_furnace_is_burning:
 * @self: a furnace
 *
 * Returns: whether its fire is lit
 */
gboolean
craft_furnace_is_burning(
	CraftFurnace *self
){
	g_return_val_if_fail(CRAFT_IS_FURNACE(self), FALSE);
	return self->burn > 0;
}

/* ── the factory ─────────────────────────────────────────────────────── */

/**
 * craft_block_entity_is_storage: (skip)
 * @name: (nullable): a block's name
 *
 * Returns: whether the block is furniture that holds things (0.56): a
 *   fridge, shelves, a locker, a car's trunk; a generated one keeps a loot
 *   table in its low state byte until it is first opened or broken
 */
gboolean
craft_block_entity_is_storage(
	const gchar *name
){
	static const gchar *const storage[] = {
		"fridge", "food_shelf", "snack_shelf", "checkout_counter", "kitchen_cabinet", "locker",
		"gun_rack", "office_desk", "chest_freezer", "dumpster", "car_trunk", "supply_locker",
		/* (0.120) what was left in the boot of a wrecked car */
		"wreck_trunk",
		/* (0.97) the generator had put loot into these all along, and nobody
		 * could open them: the parts for a hidden car lay beside it for good */
		"toolbox", "barrel", "pallet"
	};
	guint i;

	for (i = 0; name != NULL && i < G_N_ELEMENTS(storage); i++)
		if (g_strcmp0(name, storage[i]) == 0)
			return TRUE;
	return FALSE;
}

/**
 * craft_block_entity_new_for_block:
 * @block: a block name
 * @items: the item registry
 * @smelting: the furnace recipes
 *
 * Returns: (transfer full) (nullable): a new block entity for @block, or
 *   %NULL when that block carries none
 */
CraftBlockEntity *
craft_block_entity_new_for_block(
	const gchar        *block,
	CraftItemRegistry  *items,
	CraftSmeltingTable *smelting
){
	CraftBlockEntity *e;

	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(items), NULL);
	if (g_strcmp0(block, "chest") == 0)
	{
		e = g_object_new(CRAFT_TYPE_CHEST, NULL);
		craft_block_entity_set_inventory(e, craft_inventory_new(CRAFT_CHEST_SIZE, items));
		return e;
	}
	/* a hideout's stations (0.59) */
	if ((e = craft_hideout_station_new(block, items)) != NULL)
		return e;
	/* furniture that holds things (0.56): a smaller chest */
	if (craft_block_entity_is_storage(block))
	{
		e = g_object_new(CRAFT_TYPE_CHEST, NULL);
		craft_block_entity_set_inventory(e, craft_inventory_new(CRAFT_STORAGE_SIZE, items));
		return e;
	}
	if (g_strcmp0(block, "furnace") == 0)
	{
		CraftFurnace *f;

		g_return_val_if_fail(CRAFT_IS_SMELTING_TABLE(smelting), NULL);
		f = g_object_new(CRAFT_TYPE_FURNACE, NULL);
		f->smelting = g_object_ref(smelting);
		f->items = g_object_ref(items);
		craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(f), craft_inventory_new(3, items));
		return CRAFT_BLOCK_ENTITY(f);
	}
	if (g_strcmp0(block, "computer") == 0)
		return craft_computer_new(items);
	if (g_strcmp0(block, "gplstone_port") == 0)
		return craft_gplstone_port_new();
	if (g_strcmp0(block, "trade_stall") == 0)
		return craft_trade_stall_new();
	/* disk drives, monitors, speakers, radios, adapters (0.39) */
	e = craft_peripheral_new_for_block(block, items);
	if (e != NULL)
		return e;
	if (g_strcmp0(block, "research_desk") == 0)
		return craft_research_desk_new(items);
	if (g_strcmp0(block, "launch_pad") == 0)
		return craft_launch_pad_new(items);
	if (g_strcmp0(block, "ship_helm") == 0)
		return craft_ship_helm_new();
	if (g_strcmp0(block, "mission_control") == 0)
		return craft_mission_control_new(items);
	if (g_strcmp0(block, "sprinkler") == 0)
		return craft_sprinkler_new();
	if (g_strcmp0(block, "sentry_turret") == 0)
		return craft_turret_new(items);
	/* the economy (0.50) */
	if (g_strcmp0(block, "vending_machine") == 0)
		return craft_vending_machine_new(items);
	if (g_strcmp0(block, "exchange_terminal") == 0)
		return craft_exchange_terminal_new();
	/* routers and gateways (0.84) */
	if ((e = craft_net_device_new_for_block(block)) != NULL)
		return e;
	/* racks and what cools them (0.83) */
	if ((e = craft_rack_new_for_block(block, items)) != NULL)
		return e;
	if (g_strcmp0(block, "life_support") == 0)
		return craft_life_support_new();
	/* nuclear power (0.49) */
	if (g_strcmp0(block, "reactor_core") == 0)
		return craft_reactor_new(items);
	if (g_strcmp0(block, "corium") == 0)
		return craft_corium_new();
	/* railways (0.48) */
	if (g_strcmp0(block, "train_station") == 0)
		return craft_train_station_new();
	if (g_strcmp0(block, "catenary_mast") == 0)
		return craft_catenary_mast_new();
	if (g_strcmp0(block, "air_quality_monitor") == 0)
		return craft_air_monitor_new();
	/* workshop machines (0.41, data/processing.yaml) */
	if (smelting != NULL && (e = craft_processor_new_for_block(block, items, smelting)) != NULL)
		return e;
	return craft_machine_new_for_block(block, items, smelting);
}
