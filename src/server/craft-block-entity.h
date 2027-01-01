/* craft-block-entity.h - blocks that carry state: chests, furnaces
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_BLOCK_ENTITY_H
#define CRAFT_BLOCK_ENTITY_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "../common/game/craft-inventory.h"
#include "../common/game/craft-smelting.h"
#include "craft-entity.h"

G_BEGIN_DECLS

#define CRAFT_TYPE_BLOCK_ENTITY (craft_block_entity_get_type())
G_DECLARE_DERIVABLE_TYPE(CraftBlockEntity, craft_block_entity, CRAFT, BLOCK_ENTITY, GObject)

/**
 * CraftBlockEntityClass:
 * @parent_class: the parent class
 * @kind: the name it is saved and shown under ("chest", "furnace")
 * @tick: advances it one server tick (%NULL: it never ticks)
 * @save: adds its state to a vardict
 * @load: restores its state from a vardict (unknown keys ignored)
 * @accepts: whether @item may be put into container slot @slot by a
 *   player (%NULL: anything anywhere)
 * @describe: adds what its window shows beyond the slots (progress) to a
 *   vardict
 * @block_state: (nullable): the block state its block should show (a lit
 *   furnace: 1); after each tick the region writes it into the world and
 *   tells clients, which draw the block's variant for it.  %NULL: 0
 *
 * @signal_out: (nullable): the GPLstone signal it gives to what touches it,
 *   0 to 15, or -1 for none (0.124); call craft_gplstone_wake() when it
 *   becomes another
 * @signal_in: (nullable): what it does with the signal it gets, in place of
 *   being switched on and off by it; @region is its tick region, @signal the
 *   strongest, @joined how many blocks give it one
 * @signal_full: (nullable): how full it is, 0 to 1, for a comparator; %NULL:
 *   by what lies in its slots
 *
 * The base of every block entity: the state a block carries beyond its
 * id.  A block entity belongs to its block's tick region, is created when
 * its block is placed and destroyed (dropping its contents) when the
 * block goes.  It emits #CraftBlockEntity::changed whenever anything
 * saved or shown changes, so the server marks the chunk for saving and
 * refreshes open windows.
 */
struct _CraftBlockEntityClass
{
	GObjectClass  parent_class;

	const gchar  *kind;

	void     (*tick)     (CraftBlockEntity *self,
	                      CraftEntityTick  *ctx);
	void     (*save)     (CraftBlockEntity *self,
	                      GVariantDict     *state);
	void     (*load)     (CraftBlockEntity *self,
	                      GVariant         *state);
	gboolean (*accepts)  (CraftBlockEntity *self,
	                      guint             slot,
	                      guint16           item);
	void     (*describe) (CraftBlockEntity *self,
	                      GVariantDict     *props);
	guint16  (*block_state) (CraftBlockEntity *self);
	GVariant *(*call)    (CraftBlockEntity *self,
	                      gpointer          computer,
	                      const gchar      *method,
	                      GVariant         *args,
	                      gboolean         *handled,
	                      GError          **error);
	void     (*action)   (CraftBlockEntity *self,
	                      const gchar      *id,
	                      const gchar      *arg);

	gint     (*signal_out)  (CraftBlockEntity *self);
	void     (*signal_in)   (CraftBlockEntity *self,
	                         gpointer          region,
	                         guint             signal,
	                         guint             joined);
	gdouble  (*signal_full) (CraftBlockEntity *self);

	/*< private >*/
	gpointer _reserved[2];
};

gboolean
craft_block_entity_is_storage(
	const gchar *name
);

CraftBlockEntity *
craft_block_entity_new_for_block(
	const gchar        *block,
	CraftItemRegistry  *items,
	CraftSmeltingTable *smelting
);

const gchar *
craft_block_entity_get_kind(
	CraftBlockEntity *self
);

void
craft_block_entity_get_position(
	CraftBlockEntity *self,
	gint             *x,
	gint             *y,
	gint             *z
);

void
craft_block_entity_set_position(
	CraftBlockEntity *self,
	gint              x,
	gint              y,
	gint              z
);

void
craft_block_entity_set_inventory(
	CraftBlockEntity *self,
	CraftInventory   *inventory
);

CraftInventory *
craft_block_entity_get_inventory(
	CraftBlockEntity *self
);

void
craft_block_entity_set_owner(
	CraftBlockEntity *self,
	const gchar      *owner
);

const gchar *
craft_block_entity_get_owner(
	CraftBlockEntity *self
);

gboolean
craft_block_entity_get_enabled(
	CraftBlockEntity *self
);

void
craft_block_entity_set_enabled(
	CraftBlockEntity *self,
	gboolean          enabled
);

void
craft_block_entity_tick(
	CraftBlockEntity *self,
	CraftEntityTick  *ctx
);

GVariant *
craft_block_entity_save(
	CraftBlockEntity *self
);

void
craft_block_entity_load(
	CraftBlockEntity *self,
	GVariant         *state
);

gboolean
craft_block_entity_accepts(
	CraftBlockEntity *self,
	guint             slot,
	guint16           item
);

GVariant *
craft_block_entity_describe(
	CraftBlockEntity *self
);

void
craft_block_entity_changed(
	CraftBlockEntity *self
);

GVariant *
craft_block_entity_call(
	CraftBlockEntity *self,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
);

void
craft_block_entity_action(
	CraftBlockEntity *self,
	const gchar      *id,
	const gchar      *arg
);

/* ── chests ──────────────────────────────────────────────────────────── */

/**
 * CRAFT_CHEST_SIZE:
 *
 * Slots in a chest.
 */
#define CRAFT_CHEST_SIZE (27)

/**
 * CRAFT_STORAGE_SIZE:
 *
 * Slots in furniture that holds things (0.56): fridges, shelves, lockers.
 */
#define CRAFT_STORAGE_SIZE (18)

#define CRAFT_TYPE_CHEST (craft_chest_get_type())
G_DECLARE_FINAL_TYPE(CraftChest, craft_chest, CRAFT, CHEST, CraftBlockEntity)

/* ── furnaces ────────────────────────────────────────────────────────── */

/**
 * CraftFurnaceSlot:
 * @CRAFT_FURNACE_INPUT: what is smelted
 * @CRAFT_FURNACE_FUEL: what burns
 * @CRAFT_FURNACE_OUTPUT: what came out (players only take from it)
 *
 * The slots of a furnace.
 */
typedef enum
{
	CRAFT_FURNACE_INPUT,
	CRAFT_FURNACE_FUEL,
	CRAFT_FURNACE_OUTPUT
} CraftFurnaceSlot;

#define CRAFT_TYPE_FURNACE (craft_furnace_get_type())
G_DECLARE_FINAL_TYPE(CraftFurnace, craft_furnace, CRAFT, FURNACE, CraftBlockEntity)

gboolean
craft_furnace_step(
	CraftFurnace *self
);

gboolean
craft_furnace_is_burning(
	CraftFurnace *self
);

G_END_DECLS

#endif /* CRAFT_BLOCK_ENTITY_H */
