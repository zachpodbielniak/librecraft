/* craft-inventory.c - slots of item stacks, and moving items between them
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server owns every inventory; clients send clicks and receive the
 * result.  The click rules here are the whole of inventory handling, so
 * they are pure functions of the slots and the cursor and tested directly.
 */

#include "librecraft.h"

#include <string.h>

struct _CraftInventory
{
	GObject            parent_instance;

	CraftItemStack    *slots;
	guint              size;
	CraftItemRegistry *items;   /* (owned) stack limits */
};

G_DEFINE_FINAL_TYPE(CraftInventory, craft_inventory, G_TYPE_OBJECT)

G_DEFINE_ENUM_TYPE(CraftClickButton, craft_click_button,
	G_DEFINE_ENUM_VALUE(CRAFT_CLICK_LEFT, "left"),
	G_DEFINE_ENUM_VALUE(CRAFT_CLICK_RIGHT, "right"),
	G_DEFINE_ENUM_VALUE(CRAFT_CLICK_SHIFT, "shift"),
	G_DEFINE_ENUM_VALUE(CRAFT_CLICK_THROW, "throw"),
	G_DEFINE_ENUM_VALUE(CRAFT_CLICK_THROW_ALL, "throw-all"))

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
craft_inventory_finalize(
	GObject *object
){
	CraftInventory *self = CRAFT_INVENTORY(object);

	g_free(self->slots);
	g_clear_object(&self->items);
	G_OBJECT_CLASS(craft_inventory_parent_class)->finalize(object);
}

static void
craft_inventory_class_init(
	CraftInventoryClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_inventory_finalize;

	/**
	 * CraftInventory::changed:
	 * @self: the inventory
	 * @slot: the slot that changed, or -1 for many
	 */
	signals[SIGNAL_CHANGED] =
		g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, G_TYPE_INT);
}

static void
craft_inventory_init(
	CraftInventory *self
){
	(void)self;
}

/**
 * craft_inventory_new:
 * @size: number of slots
 * @items: the item registry (for stack limits; referenced)
 *
 * Returns: (transfer full): an empty inventory
 */
CraftInventory *
craft_inventory_new(
	guint              size,
	CraftItemRegistry *items
){
	CraftInventory *self;

	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(items), NULL);
	self = g_object_new(CRAFT_TYPE_INVENTORY, NULL);
	self->size = size;
	self->slots = g_new0(CraftItemStack, MAX(size, 1));
	self->items = g_object_ref(items);
	return self;
}

/**
 * craft_inventory_get_items:
 * @self: an inventory
 *
 * Returns: (transfer none): the items it knows
 */
CraftItemRegistry *
craft_inventory_get_items(
	CraftInventory *self
){
	g_return_val_if_fail(CRAFT_IS_INVENTORY(self), NULL);
	return self->items;
}

/**
 * craft_inventory_get_size:
 * @self: an inventory
 *
 * Returns: the number of slots
 */
guint
craft_inventory_get_size(
	CraftInventory *self
){
	g_return_val_if_fail(CRAFT_IS_INVENTORY(self), 0);
	return self->size;
}

/**
 * craft_inventory_get:
 * @self: an inventory
 * @slot: a slot
 *
 * Returns: (transfer none): the stack in @slot
 */
const CraftItemStack *
craft_inventory_get(
	CraftInventory *self,
	guint           slot
){
	g_return_val_if_fail(CRAFT_IS_INVENTORY(self), NULL);
	g_return_val_if_fail(slot < self->size, NULL);
	return &self->slots[slot];
}

static guint
max_stack(
	CraftInventory *self,
	guint16         item
){
	const CraftItemDef *def = craft_item_registry_get(self->items, item);

	return def != NULL ? def->max_stack : 64;
}

/**
 * craft_inventory_set:
 * @self: an inventory
 * @slot: a slot
 * @stack: (nullable): the new content (%NULL empties it)
 */
void
craft_inventory_set(
	CraftInventory       *self,
	guint                 slot,
	const CraftItemStack *stack
){
	g_return_if_fail(CRAFT_IS_INVENTORY(self));
	g_return_if_fail(slot < self->size);

	if (craft_item_stack_is_empty(stack))
		craft_item_stack_clear(&self->slots[slot]);
	else
		self->slots[slot] = *stack;
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0, (gint)slot);
}

/**
 * craft_inventory_add:
 * @self: an inventory
 * @stack: items to add
 *
 * Tops up stacks of the same item first, then fills empty slots, in slot
 * order (the hotbar first in a player inventory).
 *
 * Returns: how many did not fit
 */
guint
craft_inventory_add(
	CraftInventory       *self,
	const CraftItemStack *stack
){
	guint left;
	guint limit;
	guint pass;
	guint i;

	g_return_val_if_fail(CRAFT_IS_INVENTORY(self), 0);
	if (craft_item_stack_is_empty(stack))
		return 0;
	left = stack->count;
	limit = max_stack(self, stack->item);
	for (pass = 0; pass < 2 && left > 0; pass++)
	{
		for (i = 0; i < self->size && left > 0; i++)
		{
			CraftItemStack *s = &self->slots[i];
			guint room;

			if (pass == 0 && (s->count == 0 || !craft_item_stack_can_merge(s, stack)))
				continue;
			if (pass == 1 && !craft_item_stack_is_empty(s))
				continue;
			if (pass == 1)
			{
				s->item = stack->item;
				s->damage = stack->damage;
				s->data = stack->data;
				s->count = 0;
			}
			room = limit - MIN(limit, s->count);
			room = MIN(room, left);
			s->count = (guint16)(s->count + room);
			left -= room;
		}
	}
	if (left != stack->count)
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0, -1);
	return left;
}

/**
 * craft_inventory_count:
 * @self: an inventory
 * @item: an item id
 *
 * Returns: how many of @item it holds
 */
guint
craft_inventory_count(
	CraftInventory *self,
	guint16         item
){
	guint n = 0;
	guint i;

	g_return_val_if_fail(CRAFT_IS_INVENTORY(self), 0);
	for (i = 0; i < self->size; i++)
	{
		if (self->slots[i].item == item)
			n += self->slots[i].count;
	}
	return n;
}

/**
 * craft_inventory_clear:
 * @self: an inventory
 */
void
craft_inventory_clear(
	CraftInventory *self
){
	g_return_if_fail(CRAFT_IS_INVENTORY(self));
	memset(self->slots, 0, sizeof(CraftItemStack) * self->size);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0, -1);
}

/*
 * shift_move:
 *
 * Moves a slot's stack to the other part of a player inventory: hotbar →
 * main rows, main rows → hotbar (other sizes: anywhere else).
 */
static void
shift_move(
	CraftInventory *self,
	guint           slot
){
	CraftItemStack moving = self->slots[slot];
	guint lo;
	guint hi;
	guint limit = max_stack(self, moving.item);
	guint pass;
	guint i;

	if (self->size == CRAFT_INVENTORY_PLAYER_SIZE)
	{
		lo = (slot < CRAFT_INVENTORY_HOTBAR) ? CRAFT_INVENTORY_HOTBAR : 0;
		hi = (slot < CRAFT_INVENTORY_HOTBAR) ? self->size : CRAFT_INVENTORY_HOTBAR;
	}
	else
	{
		lo = 0;
		hi = self->size;
	}
	for (pass = 0; pass < 2 && moving.count > 0; pass++)
	{
		for (i = lo; i < hi && moving.count > 0; i++)
		{
			CraftItemStack *s = &self->slots[i];
			guint room;

			if (i == slot)
				continue;
			if (pass == 0 && (s->item != moving.item || s->count == 0))
				continue;
			if (pass == 1 && !craft_item_stack_is_empty(s))
				continue;
			if (pass == 1)
			{
				s->item = moving.item;
				s->damage = moving.damage;
				s->count = 0;
			}
			room = MIN(limit - MIN(limit, s->count), moving.count);
			s->count = (guint16)(s->count + room);
			moving.count = (guint16)(moving.count - room);
		}
	}
	if (moving.count == 0)
		craft_item_stack_clear(&moving);
	self->slots[slot] = moving;
}

/**
 * craft_inventory_click:
 * @self: an inventory
 * @slot: the clicked slot
 * @button: how
 * @cursor: (inout): the stack held on the mouse cursor
 *
 * Left: pick the whole stack up, put the cursor down, merge into a stack
 * of the same item (up to its limit) or swap.  Right: with an empty
 * cursor pick up half (rounded up); else put one down on an empty or
 * matching slot.  Shift: move the stack to the other part of the
 * inventory.
 */
void
craft_inventory_click(
	CraftInventory   *self,
	guint             slot,
	CraftClickButton  button,
	CraftItemStack   *cursor
){
	CraftItemStack *s;
	guint limit;

	g_return_if_fail(CRAFT_IS_INVENTORY(self));
	g_return_if_fail(cursor != NULL);
	if (slot >= self->size)
		return;
	s = &self->slots[slot];

	switch (button)
	{
	case CRAFT_CLICK_SHIFT:
		if (!craft_item_stack_is_empty(s))
			shift_move(self, slot);
		break;

	case CRAFT_CLICK_RIGHT:
		if (craft_item_stack_is_empty(cursor))
		{
			guint half = (s->count + 1u) / 2u;

			if (half == 0)
				return;
			*cursor = *s;
			cursor->count = (guint16)half;
			s->count = (guint16)(s->count - half);
			if (s->count == 0)
				craft_item_stack_clear(s);
		}
		else if (craft_item_stack_is_empty(s) || craft_item_stack_can_merge(s, cursor))
		{
			limit = max_stack(self, cursor->item);
			if (craft_item_stack_is_empty(s))
			{
				*s = *cursor;
				s->count = 0;
			}
			if (s->count >= limit)
				return;
			s->count++;
			cursor->count--;
			if (cursor->count == 0)
				craft_item_stack_clear(cursor);
		}
		break;

	/* (the ground is the server's business) */
	case CRAFT_CLICK_THROW:
	case CRAFT_CLICK_THROW_ALL:
		return;

	case CRAFT_CLICK_LEFT:
	default:
		if (!craft_item_stack_is_empty(cursor) && !craft_item_stack_is_empty(s) &&
		    craft_item_stack_can_merge(s, cursor))
		{
			guint room;

			limit = max_stack(self, s->item);
			room = MIN(limit - MIN(limit, s->count), cursor->count);
			s->count = (guint16)(s->count + room);
			cursor->count = (guint16)(cursor->count - room);
			if (cursor->count == 0)
				craft_item_stack_clear(cursor);
		}
		else
		{
			CraftItemStack tmp = *s;

			*s = *cursor;
			*cursor = tmp;
			if (craft_item_stack_is_empty(s))
				craft_item_stack_clear(s);
			if (craft_item_stack_is_empty(cursor))
				craft_item_stack_clear(cursor);
		}
		break;
	}
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0, (gint)slot);
}

/**
 * craft_inventory_to_variant:
 * @self: an inventory
 *
 * Returns: (transfer floating): the slots as %CRAFT_ITEM_STACKS_VARIANT
 *   (item, count, damage, data)
 */
GVariant *
craft_inventory_to_variant(
	CraftInventory *self
){
	GVariantBuilder b;
	guint i;

	g_return_val_if_fail(CRAFT_IS_INVENTORY(self), NULL);
	g_variant_builder_init(&b, G_VARIANT_TYPE(CRAFT_ITEM_STACKS_VARIANT));
	for (i = 0; i < self->size; i++)
		g_variant_builder_add_value(&b, craft_item_stack_to_variant(&self->slots[i]));
	return g_variant_builder_end(&b);
}

/**
 * craft_inventory_set_from_variant:
 * @self: an inventory
 * @variant: an `a(qqqu)` from craft_inventory_to_variant() (or an older
 *   `a(qqq)`); extra entries are ignored, missing ones leave slots empty
 */
void
craft_inventory_set_from_variant(
	CraftInventory *self,
	GVariant       *variant
){
	g_autoptr(GVariant) stacks = NULL;
	gsize n;
	gsize i;

	g_return_if_fail(CRAFT_IS_INVENTORY(self));
	stacks = craft_item_stacks_normalise(variant);
	g_return_if_fail(stacks != NULL);
	memset(self->slots, 0, sizeof(CraftItemStack) * self->size);
	n = MIN(g_variant_n_children(stacks), (gsize)self->size);
	for (i = 0; i < n; i++)
	{
		g_autoptr(GVariant) one = g_variant_get_child_value(stacks, i);

		craft_item_stack_from_variant(one, &self->slots[i]);
	}
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0, -1);
}
