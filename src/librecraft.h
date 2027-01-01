/* librecraft.h - the librecraft library: everything a server, client or mod needs
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Include only this header.  Internal headers refuse direct inclusion
 * unless LIBRECRAFT_COMPILATION is defined (the library's own build).
 * Client-only API (rendering, input) is in <librecraft-client.h>.
 */

#ifndef LIBRECRAFT_H
#define LIBRECRAFT_H

#define LIBRECRAFT_INSIDE

#include <glib-object.h>
#include <gio/gio.h>
#include <libregnum.h>

#include "craft-version.h"

#include "common/core/craft-error.h"
#include "common/core/craft-info.h"
#include "common/core/craft-judge.h"
#include "common/core/craft-types.h"
#include "common/net/craft-packet.h"
#include "common/net/craft-ip.h"
#include "common/net/craft-connection.h"
#include "common/net/craft-local-connection.h"
#include "common/net/craft-socket-connection.h"
#include "common/net/craft-websocket-connection.h"
#include "common/net/craft-server-address.h"
#include "common/net/craft-auth.h"
#include "common/world/craft-blocks.h"
#include "common/world/craft-parts.h"
#include "common/world/craft-wreck.h"
#include "common/world/craft-noise.h"
#include "common/world/craft-oil.h"
#include "common/world/craft-weather.h"
#include "common/world/craft-dimension.h"
#include "common/world/craft-deep.h"
#include "common/world/craft-moon.h"
#include "common/world/craft-mars.h"
#include "common/world/craft-mars-site.h"
#include "common/world/craft-world-generator.h"
#include "common/world/craft-level-info.h"
#include "common/world/craft-world-lock.h"
#include "common/world/craft-world-backup.h"
#include "common/world/craft-world-upgrade.h"
#include "common/world/craft-saves.h"
#include "common/game/craft-item.h"
#include "common/game/craft-combat.h"
#include "common/game/craft-research.h"
#include "common/game/craft-material.h"
#include "common/game/craft-inventory.h"
#include "common/game/craft-recipe.h"
#include "common/game/craft-recipe-index.h"
#include "common/game/craft-smelting.h"
#include "common/game/craft-vehicle.h"
#include "common/game/craft-voyage.h"
#include "common/game/craft-camper.h"
#include "common/game/craft-rail.h"
#include "common/world/craft-mainline.h"
#include "common/world/craft-town.h"
#include "common/game/craft-town-life.h"
#include "common/game/craft-world-mode-table.h"
#include "common/game/craft-cutscene.h"
#include "common/game/craft-guide.h"
#include "common/game/craft-needs.h"
#include "common/game/craft-model-table.h"
#include "common/game/craft-gear.h"
#include "common/game/craft-hearing.h"
#include "common/game/craft-compute.h"
#include "common/game/craft-ai-table.h"
#include "common/game/craft-link-table.h"
#include "common/game/craft-librecoin-rules.h"
#include "common/world/craft-block-data-store.h"
#include "common/world/craft-world-edit.h"
#include "common/world/craft-building.h"
#include "common/mod/craft-mod.h"
#include "common/mod/craft-world-mods.h"
#include "common/mod/craft-mod-install.h"
#include "server/craft-entity.h"
#include "server/craft-entities.h"
#include "server/craft-block-entity.h"
#include "server/craft-vehicle-entity.h"
#include "server/craft-trade.h"
#include "server/craft-machine.h"
#include "server/craft-power.h"
#include "server/craft-industry.h"
#include "server/craft-network.h"
#include "server/craft-logistics.h"
#include "server/craft-computer.h"
#include "server/craft-ai.h"
#include "server/craft-peripherals.h"
#include "server/craft-gplstone.h"
#include "server/craft-robot.h"
#include "server/craft-processors.h"
#include "server/craft-farming.h"
#include "server/craft-pollution.h"
#include "server/craft-railway.h"
#include "server/craft-nuclear.h"
#include "server/craft-economy.h"
#include "server/craft-space.h"
#include "server/craft-claims.h"
#include "server/craft-endgame.h"
#include "common/world/craft-world-physics.h"
#include "server/craft-web.h"
#include "server/craft-server.h"
#include "server/craft-world-mode.h"
#include "common/config/craft-config-schema.h"
#include "common/config/craft-config.h"

#undef LIBRECRAFT_INSIDE

#endif /* LIBRECRAFT_H */
