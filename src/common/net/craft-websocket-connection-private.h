/* craft-websocket-connection-private.h - wrapping a libsoup WebSocket (server side)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Not installed: it exposes libsoup, which the public headers (and so
 * mods) do not depend on.
 */

#ifndef CRAFT_WEBSOCKET_CONNECTION_PRIVATE_H
#define CRAFT_WEBSOCKET_CONNECTION_PRIVATE_H

#ifndef LIBRECRAFT_COMPILATION
#error "craft-websocket-connection-private.h is internal to librecraft."
#endif

#include <libsoup/soup.h>
#include "librecraft.h"

G_BEGIN_DECLS

CraftConnection *
craft_websocket_connection_new_for_socket(
	SoupWebsocketConnection *ws,
	GMainContext            *context,
	const gchar             *description,
	gsize                    compress_threshold
);

void
craft_websocket_connection_set_peer_address(
	CraftConnection *conn,
	const gchar     *address
);

G_END_DECLS

#endif /* CRAFT_WEBSOCKET_CONNECTION_PRIVATE_H */
