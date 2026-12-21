/* craft-trade.h - traders, their stalls and the coin economy
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_TRADE_H
#define CRAFT_TRADE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-block-entity.h"
#include "craft-entities.h"

G_BEGIN_DECLS

/**
 * CRAFT_TRADE_ROWS:
 *
 * Offers a trader shows on each side of its window (it buys at most this
 * many things and sells at most this many).
 */
#define CRAFT_TRADE_ROWS (6)

/**
 * CRAFT_TRADE_SLOTS:
 *
 * Slots in a trade window: per offer, what the player gives and what the
 * player gets; the sells side first (rows 0-5), then the buys side.
 */
#define CRAFT_TRADE_SLOTS (4 * CRAFT_TRADE_ROWS)

#define CRAFT_TYPE_TRADE_STALL (craft_trade_stall_get_type())
G_DECLARE_FINAL_TYPE(CraftTradeStall, craft_trade_stall, CRAFT, TRADE_STALL, CraftBlockEntity)

CraftBlockEntity *
craft_trade_stall_new(void);

GVariant *
craft_trade_stall_slots(
	CraftTradeStall *self
);

guint
craft_trade_stall_get_kind(
	CraftTradeStall *self
);

#define CRAFT_TYPE_TRADER (craft_trader_get_type())
G_DECLARE_DERIVABLE_TYPE(CraftTrader, craft_trader, CRAFT, TRADER, CraftMob)

/**
 * CraftTraderClass:
 * @parent_class: the mob class
 * @trader: which trader in data/trade.yaml it is (0 fuel buyer, ...)
 */
struct _CraftTraderClass
{
	CraftMobClass parent_class;

	guint trader;

	/*< private >*/
	gpointer _reserved[4];
};

#define CRAFT_TYPE_FUEL_TRADER (craft_fuel_trader_get_type())
G_DECLARE_FINAL_TYPE(CraftFuelTrader, craft_fuel_trader, CRAFT, FUEL_TRADER, CraftTrader)

#define CRAFT_TYPE_MERCHANT (craft_merchant_get_type())
G_DECLARE_FINAL_TYPE(CraftMerchant, craft_merchant, CRAFT, MERCHANT, CraftTrader)

#define CRAFT_TYPE_DEEP_DEALER (craft_deep_dealer_get_type())
G_DECLARE_FINAL_TYPE(CraftDeepDealer, craft_deep_dealer, CRAFT, DEEP_DEALER, CraftTrader)

void
craft_trader_get_home(
	CraftTrader *self,
	gint        *out
);

void
craft_trader_set_home(
	CraftTrader *self,
	const gint  *home
);

G_END_DECLS

#endif /* CRAFT_TRADE_H */
