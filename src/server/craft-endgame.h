/* craft-endgame.h - research desks, launch pads and the rocket (0.44)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_ENDGAME_H
#define CRAFT_ENDGAME_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-block-entity.h"
#include "craft-entity.h"
#include "craft-entities.h"

G_BEGIN_DECLS

#define CRAFT_TYPE_RESEARCH_DESK (craft_research_desk_get_type())
G_DECLARE_FINAL_TYPE(CraftResearchDesk, craft_research_desk, CRAFT, RESEARCH_DESK, CraftBlockEntity)

CraftBlockEntity *
craft_research_desk_new(
	CraftItemRegistry *items
);

#define CRAFT_TYPE_LAUNCH_PAD (craft_launch_pad_get_type())
G_DECLARE_FINAL_TYPE(CraftLaunchPad, craft_launch_pad, CRAFT, LAUNCH_PAD, CraftBlockEntity)

CraftBlockEntity *
craft_launch_pad_new(
	CraftItemRegistry *items
);

void
craft_launch_pad_set_by(
	CraftLaunchPad *self,
	const gchar    *name
);

#define CRAFT_TYPE_ROCKET (craft_rocket_get_type())
G_DECLARE_FINAL_TYPE(CraftRocket, craft_rocket, CRAFT, ROCKET, CraftEntity)

/**
 * CraftRocketPayload:
 * @CRAFT_ROCKET_EMPTY: nothing, or a crew that left it on the way
 * @CRAFT_ROCKET_SATELLITE: a satellite
 * @CRAFT_ROCKET_RELAY: a relay satellite, for the net between worlds (0.90)
 *
 * What a rocket takes into orbit.
 */
typedef enum
{
	CRAFT_ROCKET_EMPTY,
	CRAFT_ROCKET_SATELLITE,
	CRAFT_ROCKET_RELAY
} CraftRocketPayload;

CraftEntity *
craft_rocket_new(
	const gchar        *owner,
	CraftRocketPayload  payload
);

#define CRAFT_TYPE_CINDER_COLOSSUS (craft_cinder_colossus_get_type())
G_DECLARE_FINAL_TYPE(CraftCinderColossus, craft_cinder_colossus, CRAFT, CINDER_COLOSSUS, CraftMob)

G_END_DECLS

#endif /* CRAFT_ENDGAME_H */
