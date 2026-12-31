/* craft-inventory.h - slots of item stacks, and moving items between them
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_INVENTORY_H
#define CRAFT_INVENTORY_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include "craft-item.h"

G_BEGIN_DECLS

/**
 * CRAFT_INVENTORY_HOTBAR:
 *
 * Slots 0..8 of a player inventory are the hotbar.
 */
#define CRAFT_INVENTORY_HOTBAR (9)

/**
 * CRAFT_INVENTORY_PLAYER_SIZE:
 *
 * A player's main inventory: the hotbar and three rows of nine.
 */
#define CRAFT_INVENTORY_PLAYER_SIZE (36)

/**
 * CraftClickButton:
 * @CRAFT_CLICK_LEFT: pick up, put down, merge or swap whole stacks
 * @CRAFT_CLICK_RIGHT: pick up half, or put down one
 * @CRAFT_CLICK_SHIFT: move the stack to the other part of the inventory
 * @CRAFT_CLICK_THROW: throw one of it to the ground (0.112)
 * @CRAFT_CLICK_THROW_ALL: throw all of it to the ground
 *
 * How a slot was clicked in an inventory screen.
 */
typedef enum
{
	CRAFT_CLICK_LEFT,
	CRAFT_CLICK_RIGHT,
	CRAFT_CLICK_SHIFT,
	CRAFT_CLICK_THROW,
	CRAFT_CLICK_THROW_ALL
} CraftClickButton;

GType
craft_click_button_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_CLICK_BUTTON (craft_click_button_get_type())

#define CRAFT_TYPE_INVENTORY (craft_inventory_get_type())
G_DECLARE_FINAL_TYPE(CraftInventory, craft_inventory, CRAFT, INVENTORY, GObject)

CraftInventory *
craft_inventory_new(
	guint              size,
	CraftItemRegistry *items
);

guint
craft_inventory_get_size(
	CraftInventory *self
);

CraftItemRegistry *
craft_inventory_get_items(
	CraftInventory *self
);

const CraftItemStack *
craft_inventory_get(
	CraftInventory *self,
	guint           slot
);

void
craft_inventory_set(
	CraftInventory       *self,
	guint                 slot,
	const CraftItemStack *stack
);

guint
craft_inventory_add(
	CraftInventory       *self,
	const CraftItemStack *stack
);

guint
craft_inventory_count(
	CraftInventory *self,
	guint16         item
);

void
craft_inventory_clear(
	CraftInventory *self
);

void
craft_inventory_click(
	CraftInventory   *self,
	guint             slot,
	CraftClickButton  button,
	CraftItemStack   *cursor
);

GVariant *
craft_inventory_to_variant(
	CraftInventory *self
);

void
craft_inventory_set_from_variant(
	CraftInventory *self,
	GVariant       *variant
);

G_END_DECLS

#endif /* CRAFT_INVENTORY_H */
