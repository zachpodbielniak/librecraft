/* lc-socket-connection.h - a connection over a GIO stream (TCP, optionally TLS)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_SOCKET_CONNECTION_H
#define LC_SOCKET_CONNECTION_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <gio/gio.h>
#include "lc-connection.h"

G_BEGIN_DECLS

#define LC_TYPE_SOCKET_CONNECTION (lc_socket_connection_get_type())
G_DECLARE_FINAL_TYPE(LcSocketConnection, lc_socket_connection, LC, SOCKET_CONNECTION, GObject)

LcConnection *
lc_socket_connection_new(
	GIOStream   *stream,
	const gchar *description,
	gsize        compress_threshold
);

G_END_DECLS

#endif /* LC_SOCKET_CONNECTION_H */
