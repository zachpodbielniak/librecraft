/* craft-space.h - beyond orbit (0.52): life support
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_SPACE_H
#define CRAFT_SPACE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include "craft-block-entity.h"

G_BEGIN_DECLS

#define CRAFT_TYPE_LIFE_SUPPORT (craft_life_support_get_type())
G_DECLARE_FINAL_TYPE(CraftLifeSupport, craft_life_support, CRAFT, LIFE_SUPPORT, CraftBlockEntity)

CraftBlockEntity *
craft_life_support_new(void);

G_END_DECLS

#endif /* CRAFT_SPACE_H */
