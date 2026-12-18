/* craft-socket-connection.h - a connection over a GIO stream (TCP, optionally TLS)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_SOCKET_CONNECTION_H
#define CRAFT_SOCKET_CONNECTION_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <gio/gio.h>
#include "craft-connection.h"

G_BEGIN_DECLS

#define CRAFT_TYPE_SOCKET_CONNECTION (craft_socket_connection_get_type())
G_DECLARE_FINAL_TYPE(CraftSocketConnection, craft_socket_connection, CRAFT, SOCKET_CONNECTION, GObject)

CraftConnection *
craft_socket_connection_new(
	GIOStream   *stream,
	const gchar *description,
	gsize        compress_threshold
);

G_END_DECLS

#endif /* CRAFT_SOCKET_CONNECTION_H */
