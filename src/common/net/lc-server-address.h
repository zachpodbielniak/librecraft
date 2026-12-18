/* lc-server-address.h - parsing "host[:port]" and resolving it (SRV aware)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_SERVER_ADDRESS_H
#define LC_SERVER_ADDRESS_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LcServerTarget:
 * @host: a host name or literal address to connect to
 * @port: the TCP port
 *
 * One place to try connecting, in order of preference.
 */
typedef struct
{
	gchar   *host;
	guint16  port;
} LcServerTarget;

GType
lc_server_target_get_type(void) G_GNUC_CONST;
#define LC_TYPE_SERVER_TARGET (lc_server_target_get_type())

LcServerTarget *
lc_server_target_new(
	const gchar *host,
	guint16      port
);

LcServerTarget *
lc_server_target_copy(
	const LcServerTarget *target
);

void
lc_server_target_free(
	LcServerTarget *target
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcServerTarget, lc_server_target_free)

gboolean
lc_server_address_parse(
	const gchar  *address,
	gchar       **out_host,
	guint16      *out_port,
	gboolean     *out_has_port,
	GError      **error
);

void
lc_server_address_resolve_async(
	const gchar         *address,
	gboolean             use_srv,
	GResolver           *resolver,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GPtrArray *
lc_server_address_resolve_finish(
	GAsyncResult  *result,
	GError       **error
);

void
lc_server_address_connect_async(
	const gchar         *address,
	gboolean             use_srv,
	guint                timeout_seconds,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GSocketConnection *
lc_server_address_connect_finish(
	GAsyncResult  *result,
	GError       **error
);

G_END_DECLS

#endif /* LC_SERVER_ADDRESS_H */
