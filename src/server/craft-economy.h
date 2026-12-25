/* craft-economy.h - the player economy (0.50): the vending machine
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_ECONOMY_H
#define CRAFT_ECONOMY_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include "craft-block-entity.h"

G_BEGIN_DECLS

/* the account that holds what jobs and leases will pay (0.78) */
#define CRAFT_ECONOMY_HELD "@held"

#define CRAFT_TYPE_VENDING_MACHINE (craft_vending_machine_get_type())
G_DECLARE_FINAL_TYPE(CraftVendingMachine, craft_vending_machine, CRAFT, VENDING_MACHINE, CraftBlockEntity)

/* (0.91) craft-librecoin.c */
#define CRAFT_TYPE_EXCHANGE_TERMINAL (craft_exchange_terminal_get_type())
G_DECLARE_FINAL_TYPE(CraftExchangeTerminal, craft_exchange_terminal, CRAFT, EXCHANGE_TERMINAL, CraftBlockEntity)

CraftBlockEntity *
craft_exchange_terminal_new(void);

CraftBlockEntity *
craft_vending_machine_new(
	CraftItemRegistry *items
);

G_END_DECLS

#endif /* CRAFT_ECONOMY_H */
