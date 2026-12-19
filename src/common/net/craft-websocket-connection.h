/* craft-websocket-connection.h - a connection over a WebSocket (ws:// or wss://)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_WEBSOCKET_CONNECTION_H
#define CRAFT_WEBSOCKET_CONNECTION_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <gio/gio.h>
#include "craft-connection.h"

G_BEGIN_DECLS

/**
 * CRAFT_WEBSOCKET_PATH:
 *
 * The path a server's web listener takes players on by default
 * (server.web.websocket_path).
 */
#define CRAFT_WEBSOCKET_PATH "/librecraft"

/**
 * CRAFT_WEBSOCKET_MESSAGE_MAX:
 *
 * The largest WebSocket message either side sends: longer packet frames
 * are split over several messages (some proxies limit message sizes).
 */
#define CRAFT_WEBSOCKET_MESSAGE_MAX (64 * 1024)

#define CRAFT_TYPE_WEBSOCKET_CONNECTION (craft_websocket_connection_get_type())
G_DECLARE_FINAL_TYPE(CraftWebSocketConnection, craft_websocket_connection, CRAFT, WEBSOCKET_CONNECTION, GObject)

gboolean
craft_websocket_address_is_url(
	const gchar *address
);

void
craft_websocket_connection_connect_async(
	const gchar         *url,
	guint                timeout_seconds,
	gsize                compress_threshold,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

CraftConnection *
craft_websocket_connection_connect_finish(
	GAsyncResult  *result,
	GError       **error
);

G_END_DECLS

#endif /* CRAFT_WEBSOCKET_CONNECTION_H */
