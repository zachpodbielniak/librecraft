/* craft-server-address.h - parsing "host[:port]" and resolving it (SRV aware)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_SERVER_ADDRESS_H
#define CRAFT_SERVER_ADDRESS_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * CraftServerTarget:
 * @host: a host name or literal address to connect to
 * @port: the TCP port
 *
 * One place to try connecting, in order of preference.
 */
typedef struct
{
	gchar   *host;
	guint16  port;
} CraftServerTarget;

GType
craft_server_target_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_SERVER_TARGET (craft_server_target_get_type())

CraftServerTarget *
craft_server_target_new(
	const gchar *host,
	guint16      port
);

CraftServerTarget *
craft_server_target_copy(
	const CraftServerTarget *target
);

void
craft_server_target_free(
	CraftServerTarget *target
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftServerTarget, craft_server_target_free)

gboolean
craft_server_address_parse(
	const gchar  *address,
	gchar       **out_host,
	guint16      *out_port,
	gboolean     *out_has_port,
	GError      **error
);

void
craft_server_address_resolve_async(
	const gchar         *address,
	gboolean             use_srv,
	GResolver           *resolver,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GPtrArray *
craft_server_address_resolve_finish(
	GAsyncResult  *result,
	GError       **error
);

void
craft_server_address_connect_async(
	const gchar         *address,
	gboolean             use_srv,
	guint                timeout_seconds,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GSocketConnection *
craft_server_address_connect_finish(
	GAsyncResult  *result,
	GError       **error
);

G_END_DECLS

#endif /* CRAFT_SERVER_ADDRESS_H */
