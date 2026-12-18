/* craft-machine.h - energy, fluids and the industrial machines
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

/* ── energy ──────────────────────────────────────────────────────────── */

#define CRAFT_TYPE_ENERGY_HANDLER (craft_energy_handler_get_type())
G_DECLARE_INTERFACE(CraftEnergyHandler, craft_energy_handler, CRAFT, ENERGY_HANDLER, GObject)

/**
 * CraftEnergyHandlerInterface:
 * @parent_iface: the parent interface
 * @insert: takes up to @amount units; returns how many it took (or would
 *   take, when @simulate)
 * @get_stored: the units it holds
 * @get_capacity: the most it can hold
 *
 * A block entity that stores energy.  Cables carry energy from producers
 * (which push it) to handlers that take it.
 */
struct _CraftEnergyHandlerInterface
{
	GTypeInterface parent_iface;

	guint (*insert)       (CraftEnergyHandler *self,
	                       guint               amount,
	                       gboolean            simulate);
	guint (*get_stored)   (CraftEnergyHandler *self);
	guint (*get_capacity) (CraftEnergyHandler *self);
};

guint
craft_energy_handler_insert(
	CraftEnergyHandler *self,
	guint               amount,
	gboolean            simulate
);

guint
craft_energy_handler_get_stored(
	CraftEnergyHandler *self
);

guint
craft_energy_handler_get_capacity(
	CraftEnergyHandler *self
);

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

#define CRAFT_TYPE_GENERATOR (craft_generator_get_type())
G_DECLARE_FINAL_TYPE(CraftGenerator, craft_generator, CRAFT, GENERATOR, CraftBlockEntity)

#define CRAFT_TYPE_PUMPJACK (craft_pumpjack_get_type())
G_DECLARE_FINAL_TYPE(CraftPumpjack, craft_pumpjack, CRAFT, PUMPJACK, CraftBlockEntity)

#define CRAFT_TYPE_TANK (craft_tank_get_type())
G_DECLARE_FINAL_TYPE(CraftTank, craft_tank, CRAFT, TANK, CraftBlockEntity)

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
craft_entity_tick_push_energy(
	CraftEntityTick  *ctx,
	CraftBlockEntity *from,
	guint             amount
);

guint
craft_entity_tick_push_fluid(
	CraftEntityTick  *ctx,
	CraftBlockEntity *from,
	const gchar      *fluid,
	guint             amount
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
