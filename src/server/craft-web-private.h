/* craft-web-private.h - what the web portal needs from the web listener
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The listener is built on htmx-glib's HtmxServer.  These accessors are
 * private because htmx-glib and libsoup stay out of the public headers
 * (mods add routes with craft_web_add_handler()).
 */

#ifndef CRAFT_WEB_PRIVATE_H
#define CRAFT_WEB_PRIVATE_H

#include "librecraft.h"

#include <htmx-glib.h>

G_BEGIN_DECLS

HtmxServer *
craft_web_get_htmx_server(
	CraftWeb *self
);

GMainContext *
craft_web_get_context(
	CraftWeb *self
);

gchar *
craft_web_dup_client_address(
	CraftWeb          *self,
	SoupServerMessage *msg
);

gboolean
craft_web_is_trusted_proxy(
	CraftWeb          *self,
	SoupServerMessage *msg
);

G_END_DECLS

#endif /* CRAFT_WEB_PRIVATE_H */
