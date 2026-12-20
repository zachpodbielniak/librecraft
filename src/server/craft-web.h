/* craft-web.h - the server's web listener: WebSockets for players, HTTP routes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_WEB_H
#define CRAFT_WEB_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <gio/gio.h>
#include "common/net/craft-connection.h"

G_BEGIN_DECLS

#define CRAFT_TYPE_WEB (craft_web_get_type())
G_DECLARE_FINAL_TYPE(CraftWeb, craft_web, CRAFT, WEB, GObject)

/**
 * CraftWebRequest:
 *
 * An HTTP request being answered.  Valid only during the #CraftWebHandler
 * call that receives it; the handler answers with craft_web_request_respond()
 * before returning (no answer is a 500).
 */
typedef struct _CraftWebRequest CraftWebRequest;

/**
 * CraftWebHandler:
 * @web: the listener
 * @request: the request; answer it before returning
 * @user_data: the handler's data
 *
 * Answers a request on a route.  Runs on the server's network thread, so
 * it must never touch the world, regions or sessions (they belong to the
 * tick threads): it reads only thread-safe state, such as
 * craft_server_get_stats() or snapshots the global tick publishes, and it
 * must return quickly (every other route and every WebSocket of the
 * server waits meanwhile).
 */
typedef void (*CraftWebHandler) (CraftWeb        *web,
                                 CraftWebRequest *request,
                                 gpointer         user_data);

/**
 * CraftWebConnectionFunc:
 * @web: the listener
 * @connection: (transfer none): a new player connection (take a reference)
 * @user_data: the function's data
 *
 * Receives each WebSocket that finished its handshake, on the network
 * thread.  The server queues it like a TCP connection.
 */
typedef void (*CraftWebConnectionFunc) (CraftWeb        *web,
                                        CraftConnection *connection,
                                        gpointer         user_data);

CraftWeb *
craft_web_new(void);

void
craft_web_set_trusted_proxies(
	CraftWeb            *self,
	const gchar * const *proxies
);

void
craft_web_set_address_header(
	CraftWeb    *self,
	const gchar *header
);

void
craft_web_add_handler(
	CraftWeb        *self,
	const gchar     *path,
	CraftWebHandler  handler,
	gpointer         user_data,
	GDestroyNotify   destroy
);

gboolean
craft_web_has_handler(
	CraftWeb    *self,
	const gchar *path
);

void
craft_web_add_websocket(
	CraftWeb               *self,
	const gchar            *path,
	gsize                   compress_threshold,
	CraftWebConnectionFunc  func,
	gpointer                user_data,
	GDestroyNotify          destroy
);

gboolean
craft_web_listen(
	CraftWeb      *self,
	GMainContext  *context,
	const gchar   *bind_address,
	guint16        port,
	GError       **error
);

guint16
craft_web_get_port(
	CraftWeb *self
);

void
craft_web_stop(
	CraftWeb *self,
	guint     timeout_ms
);

const gchar *
craft_web_request_get_method(
	CraftWebRequest *request
);

const gchar *
craft_web_request_get_path(
	CraftWebRequest *request
);

const gchar *
craft_web_request_get_query(
	CraftWebRequest *request,
	const gchar     *name
);

const gchar *
craft_web_request_get_header(
	CraftWebRequest *request,
	const gchar     *name
);

const gchar *
craft_web_request_get_remote_address(
	CraftWebRequest *request
);

void
craft_web_request_respond(
	CraftWebRequest *request,
	guint            status,
	const gchar     *content_type,
	const gchar     *body,
	gssize           length
);

G_END_DECLS

#endif /* CRAFT_WEB_H */
