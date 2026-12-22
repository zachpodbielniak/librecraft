/* craft-nuclear.h - nuclear power (0.49): the reactor and corium
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_NUCLEAR_H
#define CRAFT_NUCLEAR_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include "craft-block-entity.h"

G_BEGIN_DECLS

#define CRAFT_TYPE_REACTOR (craft_reactor_get_type())
G_DECLARE_FINAL_TYPE(CraftReactor, craft_reactor, CRAFT, REACTOR, CraftBlockEntity)

CraftBlockEntity *
craft_reactor_new(
	CraftItemRegistry *items
);

gdouble
craft_reactor_get_temperature(
	CraftReactor *self
);

gdouble
craft_reactor_get_power(
	CraftReactor *self
);

void
craft_reactor_set_rods(
	CraftReactor *self,
	gdouble       inserted
);

#define CRAFT_TYPE_CORIUM (craft_corium_get_type())
G_DECLARE_FINAL_TYPE(CraftCorium, craft_corium, CRAFT, CORIUM, CraftBlockEntity)

CraftBlockEntity *
craft_corium_new(void);

G_END_DECLS

#endif /* CRAFT_NUCLEAR_H */
