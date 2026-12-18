/* lc-local-connection.h - an in-process connection pair for single-player
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_LOCAL_CONNECTION_H
#define LC_LOCAL_CONNECTION_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include "lc-connection.h"

G_BEGIN_DECLS

#define LC_TYPE_LOCAL_CONNECTION (lc_local_connection_get_type())
G_DECLARE_FINAL_TYPE(LcLocalConnection, lc_local_connection, LC, LOCAL_CONNECTION, GObject)

void
lc_local_connection_new_pair(
	LcConnection **client_end,
	LcConnection **server_end
);

G_END_DECLS

#endif /* LC_LOCAL_CONNECTION_H */
