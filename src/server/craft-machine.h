/* craft-machine.h - fluids and the industrial machines
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_MACHINE_H
#define CRAFT_MACHINE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-block-entity.h"

G_BEGIN_DECLS

/* ── fluids ──────────────────────────────────────────────────────────── */

#define CRAFT_TYPE_FLUID_HANDLER (craft_fluid_handler_get_type())
G_DECLARE_INTERFACE(CraftFluidHandler, craft_fluid_handler, CRAFT, FLUID_HANDLER, GObject)

/**
 * CraftFluidHandlerInterface:
 * @parent_iface: the parent interface
 * @fill: takes up to @amount millibuckets of @fluid (an interned string);
 *   returns how many it took (or would take, when @simulate)
 * @is_storage: whether it only stores (a tank): stores do not push into
 *   other stores, so two tanks never pass fluid back and forth
 *
 * A block entity that takes fluids.  Pipes carry fluids from block
 * entities that push them to handlers that take them.
 */
struct _CraftFluidHandlerInterface
{
	GTypeInterface parent_iface;

	guint    (*fill)       (CraftFluidHandler *self,
	                        const gchar       *fluid,
	                        guint              amount,
	                        gboolean           simulate);
	gboolean (*is_storage) (CraftFluidHandler *self);
};

guint
craft_tank_get_contents(
	CraftBlockEntity  *entity,
	const gchar      **fluid
);

guint
craft_fluid_handler_fill(
	CraftFluidHandler *self,
	const gchar       *fluid,
	guint              amount,
	gboolean           simulate
);

gboolean
craft_fluid_handler_is_storage(
	CraftFluidHandler *self
);

/* ── refining ────────────────────────────────────────────────────────── */

#define CRAFT_TYPE_REFINING_TABLE (craft_refining_table_get_type())
G_DECLARE_FINAL_TYPE(CraftRefiningTable, craft_refining_table, CRAFT, REFINING_TABLE, GObject)

CraftRefiningTable *
craft_refining_table_load(
	const gchar  *path,
	GError      **error
);

GHashTable *
craft_refining_table_products(
	CraftRefiningTable *self,
	const gchar        *crude
);

guint
craft_refining_table_get_batch(
	CraftRefiningTable *self
);

guint
craft_refining_table_get_energy(
	CraftRefiningTable *self
);

guint
craft_refining_table_get_ticks(
	CraftRefiningTable *self
);

/* ── the machines ────────────────────────────────────────────────────── */

#define CRAFT_TYPE_PUMPJACK (craft_pumpjack_get_type())
G_DECLARE_FINAL_TYPE(CraftPumpjack, craft_pumpjack, CRAFT, PUMPJACK, CraftBlockEntity)

#define CRAFT_TYPE_TANK (craft_tank_get_type())
G_DECLARE_FINAL_TYPE(CraftTank, craft_tank, CRAFT, TANK, CraftBlockEntity)

const gchar *
craft_refinery_no_room(
	CraftBlockEntity *entity,
	GHashTable       *yields
);

const gchar *
craft_refinery_get_full(
	CraftBlockEntity *entity
);

const gchar *
craft_refinery_get_tap(
	CraftBlockEntity *entity
);

const gchar *
craft_refinery_most(
	CraftBlockEntity *entity,
	guint             least
);

guint
craft_refinery_drain(
	CraftBlockEntity *entity,
	const gchar      *fluid,
	guint             want
);

void
craft_tank_leave_some(
	CraftBlockEntity *entity,
	guint64           roll,
	const gchar      *beside
);

guint
craft_tank_drain(
	CraftTank   *self,
	const gchar *fluid,
	guint        want
);

#define CRAFT_TYPE_REFINERY (craft_refinery_get_type())
G_DECLARE_FINAL_TYPE(CraftRefinery, craft_refinery, CRAFT, REFINERY, CraftBlockEntity)

CraftBlockEntity *
craft_machine_new_for_block(
	const gchar        *block,
	CraftItemRegistry  *items,
	CraftSmeltingTable *smelting
);

const gchar *
craft_tank_get_fluid(
	CraftTank *self
);

guint
craft_tank_get_amount(
	CraftTank *self
);

/* the tick context, for machines (implemented by the server) */

guint
craft_entity_tick_push_fluid(
	CraftEntityTick  *ctx,
	CraftBlockEntity *from,
	const gchar      *fluid,
	guint             amount
);

guint
craft_entity_tick_push_fluid_at(
	CraftEntityTick  *ctx,
	CraftBlockEntity *from,
	gint              x,
	gint              y,
	gint              z,
	const gchar      *fluid,
	guint             amount
);

gboolean
craft_entity_tick_shale_under(
	CraftEntityTick *ctx,
	gint             x,
	gint             z,
	CraftShalePlay  *out
);

guint64
craft_entity_tick_pump_shale(
	CraftEntityTick      *ctx,
	const CraftShalePlay *play,
	gint                  x,
	gint                  z,
	guint64               wanted,
	gdouble              *remaining
);

gboolean
craft_entity_tick_block_is(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z,
	const gchar     *block
);

CraftBlockEntity *
craft_entity_tick_block_entity_at(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z
);

gboolean
craft_entity_tick_claims_link(
	CraftEntityTick *ctx,
	gint             ax,
	gint             az,
	gint             bx,
	gint             bz
);

gboolean
craft_entity_tick_may_make(
	CraftEntityTick *ctx,
	const gchar     *owner,
	guint16          item
);

gboolean
craft_entity_tick_block_is_loaded(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z
);

void
craft_entity_tick_mark_belt(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z,
	gdouble          speed
);

gdouble
craft_entity_tick_belt_speed(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z
);

void
craft_entity_tick_place_item(
	CraftEntityTick      *ctx,
	const gdouble        *pos,
	const CraftItemStack *stack
);

guint
craft_entity_tick_items_at(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z
);

gboolean
craft_entity_tick_take_item(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z,
	guint16          filter,
	CraftItemStack  *out
);

gboolean
craft_entity_tick_insert_via_pipes(
	CraftEntityTick      *ctx,
	CraftBlockEntity     *from,
	gint                  x,
	gint                  y,
	gint                  z,
	const CraftItemStack *stack
);

guint
craft_entity_tick_take_fluid(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z,
	const gchar     *fluid,
	guint            want
);

gboolean
craft_entity_tick_pour_fluid(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z,
	const gchar     *fluid,
	guint            amount
);

CraftSmeltingTable *
craft_entity_tick_get_smelting(
	CraftEntityTick *ctx
);

CraftRefiningTable *
craft_entity_tick_get_refining(
	CraftEntityTick *ctx
);

guint64
craft_entity_tick_pump_oil(
	CraftEntityTick         *ctx,
	const CraftOilReservoir *reservoir,
	guint64                  wanted,
	gdouble                 *remaining
);

gboolean
craft_entity_tick_reservoir_under(
	CraftEntityTick   *ctx,
	gint               x,
	gint               z,
	CraftOilReservoir *out
);

G_END_DECLS

#endif /* CRAFT_MACHINE_H */
