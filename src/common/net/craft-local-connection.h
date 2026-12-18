/* craft-local-connection.h - an in-process connection pair for single-player
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_LOCAL_CONNECTION_H
#define CRAFT_LOCAL_CONNECTION_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include "craft-connection.h"

G_BEGIN_DECLS

#define CRAFT_TYPE_LOCAL_CONNECTION (craft_local_connection_get_type())
G_DECLARE_FINAL_TYPE(CraftLocalConnection, craft_local_connection, CRAFT, LOCAL_CONNECTION, GObject)

void
craft_local_connection_new_pair(
	CraftConnection **client_end,
	CraftConnection **server_end
);

G_END_DECLS

#endif /* CRAFT_LOCAL_CONNECTION_H */
