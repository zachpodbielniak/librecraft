/* craft-web.c - the server's web listener: WebSockets for players, HTTP routes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One plain-HTTP port (server.web.port) on the server's network thread.
 * It is meant to sit behind an HTTPS terminator (nginx, a Cloudflare
 * Tunnel) that forwards to it, so it never does TLS itself:
 *
 *  - a WebSocket path (server.web.websocket_path) where players connect;
 *    each socket becomes a CraftConnection queued like a TCP one;
 *  - HTTP routes added with craft_web_add_handler(): the server adds
 *    /api/status, mods may add their own;
 *  - everything else goes to htmx-glib's router and middleware (the
 *    HtmxServer this listener is built on): the web portal mounts its
 *    pages there (craft-web-private.h).  libsoup sends a path to the
 *    longest matching handler, so a CraftWebHandler route wins over the
 *    portal's catch-all, and a WebSocket path over both.
 *
 * Routes see requests through CraftWebRequest, not libsoup, so the public
 * headers (and mods) do not depend on libsoup.  A handler runs on the
 * network thread: it may read only thread-safe state (statistics,
 * snapshots published by the global tick), never the world itself.
 *
 * Behind a proxy every peer is the proxy.  A peer listed in
 * server.web.trusted_proxies may name the real client in the one header
 * server.web.address_header names (X-Forwarded-For by default); anyone
 * else's headers are
 * ignored, so a player cannot pretend to be someone else's address.
 */

#include "librecraft.h"
#include "craft-web-private.h"
#include "common/net/craft-websocket-connection-private.h"

#include <string.h>

/*
 * The most a request body may hold.  Fix: CWE-400 / CWE-770: libsoup reads
 * a server request's whole body into memory before any handler sees it, and
 * nothing bounded it, so one client could make the server buffer gigabytes
 * (Content-Length or chunked) before the portal's form limits applied.  The
 * portal's biggest form is a few kilobytes.
 */
#define MAX_REQUEST_BODY (64 * 1024)
#define TOO_BIG_KEY      "craft-web-too-big"

struct _CraftWebRequest
{
	SoupServerMessage *msg;      /* (unowned) */
	const gchar       *path;
	GHashTable        *query;    /* (unowned) (nullable) */
	gchar             *remote;   /* (owned) the real client's address */
	gboolean           answered;
};

typedef struct
{
	CraftWeb        *web;        /* (unowned) owns the route */
	CraftWebHandler  handler;
	gpointer         user_data;
	GDestroyNotify   destroy;
} Route;

typedef struct
{
	CraftWeb               *web; /* (unowned) */
	gsize                   compress_threshold;
	CraftWebConnectionFunc  func;
	gpointer                user_data;
	GDestroyNotify          destroy;
} SocketRoute;

struct _CraftWeb
{
	GObject       parent_instance;

	HtmxServer   *htmx;          /* (owned) router, middleware; owns @server */
	SoupServer   *server;        /* (owned) used on @context only once listening */
	GMainContext *context;       /* (owned) (nullable) set by craft_web_listen() */
	GPtrArray    *proxies;       /* (owned) element-type GInetAddressMask */
	gchar        *address_header; /* (owned) the one header proxies name clients in */
	GHashTable   *paths;         /* (owned) routes added, for craft_web_has_handler() */
	guint16       port;
	gint          open_sockets;  /* atomic: WebSockets not yet closed */

	/* craft_web_stop(): the network thread signals when it is done */
	GMutex        stop_lock;
	GCond         stop_cond;
	gboolean      stopped;       /* guarded */
	gint64        stop_deadline; /* network thread only */
};

G_DEFINE_FINAL_TYPE(CraftWeb, craft_web, G_TYPE_OBJECT)

/* ── the real client's address ───────────────────────────────────────── */

/* whether @address is one of the trusted proxies */
static gboolean
is_trusted(
	CraftWeb    *self,
	const gchar *address
){
	g_autoptr(GInetAddress) addr = NULL;
	guint i;

	if (address == NULL || self->proxies->len == 0)
		return FALSE;
	addr = g_inet_address_new_from_string(address);
	if (addr == NULL)
		return FALSE;
	for (i = 0; i < self->proxies->len; i++)
	{
		if (g_inet_address_mask_matches(g_ptr_array_index(self->proxies, i), addr))
			return TRUE;
	}
	return FALSE;
}

/* @text when it is an IP address (surrounding spaces ignored), else NULL */
static gchar *
valid_address(
	const gchar *text
){
	g_autofree gchar *copy = NULL;
	g_autoptr(GInetAddress) addr = NULL;

	if (text == NULL)
		return NULL;
	copy = g_strstrip(g_strdup(text));
	addr = g_inet_address_new_from_string(copy);
	return (addr != NULL) ? g_inet_address_to_string(addr) : NULL;
}

/*
 * forwarded_for:
 *
 * The client in an X-Forwarded-For list: each proxy appends the address
 * it got the request from, so the entries a client wrote itself are the
 * leftmost ones, and the client is the rightmost entry that is not one of
 * our own trusted proxies (the leftmost when every hop was ours).
 * Fix: CWE-348 / CWE-807 (trusting a client-supplied header).
 */
static gchar *
forwarded_for(
	CraftWeb    *self,
	const gchar *xff
){
	g_auto(GStrv) parts = NULL;
	gint n;
	gint i;

	if (xff == NULL)
		return NULL;
	parts = g_strsplit(xff, ",", -1);
	n = (gint)g_strv_length(parts);
	for (i = n - 1; i >= 0; i--)
	{
		gchar *found = valid_address(parts[i]);

		if (found == NULL)
			return NULL;
		if (i == 0 || !is_trusted(self, found))
			return found;
		g_free(found);
	}
	return NULL;
}

/*
 * real_address:
 *
 * The client's address: the peer's, or (when the peer is a trusted proxy)
 * the one it names in server.web.address_header.  A header that is not an
 * address, or is missing, leaves the peer's.
 *
 * Fix: CWE-348 / CWE-290 (spoofable client address): every one of
 * CF-Connecting-IP, X-Real-IP and X-Forwarded-For was read, first found
 * first.  Behind nginx (which appends to X-Forwarded-For but passes the
 * other two through as the client sent them) a client chose its own
 * address with a CF-Connecting-IP header and so got past
 * server.access.allowed_addresses and the sign-in rate limit.  Only the
 * header the operator names is believed now.
 */
static gchar *
real_address(
	CraftWeb          *self,
	SoupServerMessage *msg
){
	const gchar *peer = soup_server_message_get_remote_host(msg);
	SoupMessageHeaders *h;
	gchar *found = NULL;

	if (!is_trusted(self, peer))
		return g_strdup(peer != NULL ? peer : "unknown");
	h = soup_server_message_get_request_headers(msg);
	if (g_ascii_strcasecmp(self->address_header, "x-forwarded-for") == 0)
		found = forwarded_for(self, soup_message_headers_get_list(h, "X-Forwarded-For"));
	else
		found = valid_address(soup_message_headers_get_one(h, self->address_header));
	return (found != NULL) ? found : g_strdup(peer);
}

/**
 * craft_web_set_address_header:
 * @self: a web listener
 * @header: x-forwarded-for, cf-connecting-ip or x-real-ip (others read as
 *   x-forwarded-for)
 *
 * Which header trusted proxies name the client in (see real_address()).
 */
void
craft_web_set_address_header(
	CraftWeb    *self,
	const gchar *header
){
	g_return_if_fail(CRAFT_IS_WEB(self));

	g_free(self->address_header);
	if (header != NULL && (g_ascii_strcasecmp(header, "cf-connecting-ip") == 0 ||
	                       g_ascii_strcasecmp(header, "x-real-ip") == 0))
		self->address_header = g_ascii_strdown(header, -1);
	else
		self->address_header = g_strdup("x-forwarded-for");
}

/* ── request bodies ──────────────────────────────────────────────────── */

/* drops the connection of a request that sent too much */
static void
refuse_body(
	SoupServerMessage *msg
){
	GSocket *socket = soup_server_message_get_socket(msg);

	g_object_set_data(G_OBJECT(msg), TOO_BIG_KEY, GINT_TO_POINTER(1));
	g_message("web: dropping %s: request body over %d bytes", soup_server_message_get_remote_host(msg),
	          MAX_REQUEST_BODY);
	if (socket != NULL)
		g_socket_close(socket, NULL);
}

static void
on_body_headers(
	SoupServerMessage *msg,
	gpointer           user_data
){
	(void)user_data;
	/* a declared length over the limit is refused before a byte is read */
	if (soup_message_headers_get_content_length(soup_server_message_get_request_headers(msg)) > MAX_REQUEST_BODY)
		refuse_body(msg);
}

static void
on_body_chunk(
	SoupServerMessage *msg,
	GBytes            *chunk,
	gpointer           user_data
){
	gsize *total = user_data;

	*total += g_bytes_get_size(chunk);
	/* a chunked body declares nothing: counted as it arrives */
	if (*total > MAX_REQUEST_BODY && g_object_get_data(G_OBJECT(msg), TOO_BIG_KEY) == NULL)
		refuse_body(msg);
}

static void
free_total(
	gpointer  data,
	GClosure *closure
){
	(void)closure;
	g_free(data);
}

static void
on_request_started(
	SoupServer        *server,
	SoupServerMessage *msg,
	gpointer           user_data
){
	gsize *total = g_new0(gsize, 1);

	(void)server;
	(void)user_data;
	g_signal_connect(msg, "got-headers", G_CALLBACK(on_body_headers), NULL);
	g_signal_connect_data(msg, "got-chunk", G_CALLBACK(on_body_chunk), total, free_total, 0);
}

/* the portal's router must not see a request whose body was cut off */
static void
body_limit_middleware(
	HtmxContext        *context,
	HtmxMiddlewareNext  next,
	gpointer            next_data,
	gpointer            user_data
){
	SoupServerMessage *msg = htmx_request_get_message(htmx_context_get_request(context));

	(void)user_data;
	if (msg != NULL && g_object_get_data(G_OBJECT(msg), TOO_BIG_KEY) != NULL)
		return;
	next(context, next_data);
}

/* ── routes ──────────────────────────────────────────────────────────── */

static void
route_free(
	gpointer data
){
	Route *r = data;

	if (r->destroy != NULL)
		r->destroy(r->user_data);
	g_free(r);
}

static void
socket_route_free(
	gpointer data
){
	SocketRoute *r = data;

	if (r->destroy != NULL)
		r->destroy(r->user_data);
	g_free(r);
}

/* libsoup's callback for an HTTP route: wraps the request and calls the handler */
static void
on_request(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	Route *r = user_data;
	CraftWebRequest req;

	(void)server;
	req.msg = msg;
	req.path = path;
	req.query = query;
	req.remote = real_address(r->web, msg);
	req.answered = FALSE;
	r->handler(r->web, &req, r->user_data);
	if (!req.answered)
		soup_server_message_set_status(msg, SOUP_STATUS_INTERNAL_SERVER_ERROR, NULL);
	g_free(req.remote);
}

/* a WebSocket closed: one fewer for craft_web_stop() to wait for */
static void
on_socket_closed(
	SoupWebsocketConnection *ws,
	gpointer                 user_data
){
	CraftWeb *self = user_data;

	(void)ws;
	g_atomic_int_dec_and_test(&self->open_sockets);
}

/* libsoup's callback for a finished WebSocket handshake */
static void
on_websocket(
	SoupServer              *server,
	SoupServerMessage       *msg,
	const char              *path,
	SoupWebsocketConnection *ws,
	gpointer                 user_data
){
	SocketRoute *r = user_data;
	g_autofree gchar *remote = real_address(r->web, msg);
	g_autofree gchar *desc = NULL;
	g_autoptr(CraftConnection) conn = NULL;

	(void)server;
	(void)path;
	desc = g_strdup_printf("%s (websocket)", remote);
	g_atomic_int_inc(&r->web->open_sockets);
	g_signal_connect_object(ws, "closed", G_CALLBACK(on_socket_closed), r->web, 0);
	conn = craft_websocket_connection_new_for_socket(ws, r->web->context, desc, r->compress_threshold);
	/* the real client (through trusted proxies), for the server's address list */
	craft_websocket_connection_set_peer_address(conn, remote);
	r->func(r->web, conn, r->user_data);
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
craft_web_dispose(
	GObject *object
){
	CraftWeb *self = CRAFT_WEB(object);

	/* dropping libsoup's server frees the routes (their user data) */
	g_clear_object(&self->server);
	g_clear_object(&self->htmx);
	G_OBJECT_CLASS(craft_web_parent_class)->dispose(object);
}

static void
craft_web_finalize(
	GObject *object
){
	CraftWeb *self = CRAFT_WEB(object);

	g_ptr_array_unref(self->proxies);
	g_free(self->address_header);
	g_hash_table_unref(self->paths);
	g_clear_pointer(&self->context, g_main_context_unref);
	g_mutex_clear(&self->stop_lock);
	g_cond_clear(&self->stop_cond);
	G_OBJECT_CLASS(craft_web_parent_class)->finalize(object);
}

static void
craft_web_class_init(
	CraftWebClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = craft_web_dispose;
	object_class->finalize = craft_web_finalize;
}

static void
craft_web_init(
	CraftWeb *self
){
	g_autofree gchar *header = g_strdup_printf("librecraft/%s", CRAFT_VERSION_STRING);

	/*
	 * htmx-glib's server: its SoupServer runs the router (and middleware)
	 * for every path nothing more specific claims, and wipes request
	 * bodies (passwords) once they are answered.
	 */
	self->htmx = htmx_server_new();
	self->server = g_object_ref(htmx_server_get_soup_server(self->htmx));
	g_object_set(self->server, "server-header", header, NULL);
	g_signal_connect(self->server, "request-started", G_CALLBACK(on_request_started), NULL);
	htmx_server_use(self->htmx, body_limit_middleware, NULL, NULL);
	self->proxies = g_ptr_array_new_with_free_func(g_object_unref);
	self->address_header = g_strdup("x-forwarded-for");
	self->paths = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_mutex_init(&self->stop_lock);
	g_cond_init(&self->stop_cond);
}

/**
 * craft_web_new:
 *
 * A web listener with no routes; add them, then craft_web_listen().
 *
 * Returns: (transfer full): the listener
 */
CraftWeb *
craft_web_new(void)
{
	return g_object_new(CRAFT_TYPE_WEB, NULL);
}

/**
 * craft_web_set_trusted_proxies:
 * @self: a listener
 * @proxies: (array zero-terminated=1): addresses or networks (`127.0.0.1`,
 *   `::1`, `10.0.0.0/8`) allowed to name the real client in a header
 *
 * Entries that are not addresses or networks are ignored with a warning.
 */
void
craft_web_set_trusted_proxies(
	CraftWeb            *self,
	const gchar * const *proxies
){
	guint i;

	g_return_if_fail(CRAFT_IS_WEB(self));

	g_ptr_array_set_size(self->proxies, 0);
	for (i = 0; proxies != NULL && proxies[i] != NULL; i++)
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *entry = g_strstrip(g_strdup(proxies[i]));
		GInetAddressMask *mask;

		if (entry[0] == '\0')
			continue;
		mask = g_inet_address_mask_new_from_string(entry, &error);
		if (mask == NULL)
		{
			g_warning("server.web.trusted_proxies: \"%s\" is not an address or network: %s", entry, error->message);
			continue;
		}
		g_ptr_array_add(self->proxies, mask);
	}
}

/**
 * craft_web_add_handler:
 * @self: a listener, before craft_web_listen()
 * @path: the route (`/api/status`); it also answers paths below it unless
 *   a longer route does
 * @handler: (scope notified): answers requests on the network thread
 * @user_data: data for @handler
 * @destroy: (nullable): frees @user_data with the listener
 *
 * Adds an HTTP route.  See #CraftWebHandler for what a handler may touch.
 */
void
craft_web_add_handler(
	CraftWeb        *self,
	const gchar     *path,
	CraftWebHandler  handler,
	gpointer         user_data,
	GDestroyNotify   destroy
){
	Route *r;

	g_return_if_fail(CRAFT_IS_WEB(self));
	g_return_if_fail(path != NULL && path[0] == '/');
	g_return_if_fail(handler != NULL);

	r = g_new0(Route, 1);
	r->web = self;
	r->handler = handler;
	r->user_data = user_data;
	r->destroy = destroy;
	g_hash_table_add(self->paths, g_strdup(path));
	soup_server_add_handler(self->server, path, on_request, r, route_free);
}

/**
 * craft_web_has_handler:
 * @self: a listener
 * @path: a route
 *
 * Returns: %TRUE when an HTTP route was added for exactly @path
 */
gboolean
craft_web_has_handler(
	CraftWeb    *self,
	const gchar *path
){
	g_return_val_if_fail(CRAFT_IS_WEB(self), FALSE);
	g_return_val_if_fail(path != NULL, FALSE);
	return g_hash_table_contains(self->paths, path);
}

/**
 * craft_web_add_websocket:
 * @self: a listener, before craft_web_listen()
 * @path: where players connect (`/librecraft`)
 * @compress_threshold: packet bodies at least this large are compressed
 * @func: (scope notified): receives each new connection on the network thread
 * @user_data: data for @func
 * @destroy: (nullable): frees @user_data with the listener
 *
 * Takes WebSocket handshakes on @path; each socket is wrapped as a
 * #CraftConnection for @func.
 */
void
craft_web_add_websocket(
	CraftWeb               *self,
	const gchar            *path,
	gsize                   compress_threshold,
	CraftWebConnectionFunc  func,
	gpointer                user_data,
	GDestroyNotify          destroy
){
	SocketRoute *r;

	g_return_if_fail(CRAFT_IS_WEB(self));
	g_return_if_fail(path != NULL && path[0] == '/');
	g_return_if_fail(func != NULL);

	r = g_new0(SocketRoute, 1);
	r->web = self;
	r->compress_threshold = compress_threshold;
	r->func = func;
	r->user_data = user_data;
	r->destroy = destroy;
	soup_server_add_websocket_handler(self->server, path, NULL, NULL, on_websocket, r, socket_route_free);
}

/**
 * craft_web_listen:
 * @self: a listener with its routes
 * @context: the context it serves on (the server's network thread's);
 *   not yet running on another thread
 * @bind_address: an address (`127.0.0.1` for a proxy on this machine,
 *   `::` for every address)
 * @port: the port; 0 picks a free one (craft_web_get_port())
 * @error: return location for a #GError
 *
 * Starts listening (plain HTTP: put an HTTPS terminator in front).
 *
 * Returns: %TRUE when listening
 */
gboolean
craft_web_listen(
	CraftWeb      *self,
	GMainContext  *context,
	const gchar   *bind_address,
	guint16        port,
	GError       **error
){
	g_autoptr(GInetAddress) addr = NULL;
	g_autoptr(GSocketAddress) sa = NULL;
	g_autoptr(GError) local = NULL;
	GSList *listeners;
	gboolean ok;

	g_return_val_if_fail(CRAFT_IS_WEB(self), FALSE);
	g_return_val_if_fail(context != NULL, FALSE);
	g_return_val_if_fail(self->context == NULL, FALSE);

	addr = g_inet_address_new_from_string(bind_address != NULL ? bind_address : "");
	if (addr == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "server.web.bind_address \"%s\" is not an address",
		            bind_address != NULL ? bind_address : "");
		return FALSE;
	}
	sa = g_inet_socket_address_new(addr, port);
	/* libsoup attaches its sockets to the thread-default context */
	g_main_context_push_thread_default(context);
	ok = soup_server_listen(self->server, sa, 0, &local);
	g_main_context_pop_thread_default(context);
	if (!ok)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot listen for the web on %s port %u: %s", bind_address,
		            port, local->message);
		return FALSE;
	}
	self->context = g_main_context_ref(context);
	listeners = soup_server_get_listeners(self->server);
	if (listeners != NULL)
	{
		g_autoptr(GSocketAddress) local_addr = g_socket_get_local_address(listeners->data, NULL);

		if (local_addr != NULL)
			self->port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(local_addr));
	}
	g_slist_free(listeners);
	return TRUE;
}

/**
 * craft_web_get_port:
 * @self: a listener
 *
 * Returns: the port it listens on; 0 before craft_web_listen()
 */
guint16
craft_web_get_port(
	CraftWeb *self
){
	g_return_val_if_fail(CRAFT_IS_WEB(self), 0);
	return self->port;
}

/* on the network thread: waits for open sockets to finish closing, then
 * drops every connection and listener and wakes craft_web_stop() */
static gboolean
stop_poll(
	gpointer data
){
	CraftWeb *self = data;

	if (g_atomic_int_get(&self->open_sockets) > 0 && g_get_monotonic_time() < self->stop_deadline)
		return G_SOURCE_CONTINUE;
	soup_server_disconnect(self->server);
	g_mutex_lock(&self->stop_lock);
	self->stopped = TRUE;
	g_cond_broadcast(&self->stop_cond);
	g_mutex_unlock(&self->stop_lock);
	return G_SOURCE_REMOVE;
}

static gboolean
stop_begin(
	gpointer data
){
	CraftWeb *self = data;
	GSource *poll = g_timeout_source_new(20);

	g_source_set_callback(poll, stop_poll, g_object_ref(self), g_object_unref);
	g_source_attach(poll, self->context);
	g_source_unref(poll);
	return G_SOURCE_REMOVE;
}

/**
 * craft_web_stop:
 * @self: a listening listener
 * @timeout_ms: how long to let open WebSockets finish closing
 *
 * Stops listening once the WebSockets (already told to close: the server
 * closes every session before this) have closed, or after @timeout_ms.
 * Call from any thread but the network thread, while its loop still runs.
 */
void
craft_web_stop(
	CraftWeb *self,
	guint     timeout_ms
){
	gint64 until;

	g_return_if_fail(CRAFT_IS_WEB(self));
	if (self->context == NULL)
		return;
	self->stop_deadline = g_get_monotonic_time() + (gint64)timeout_ms * 1000;
	g_main_context_invoke_full(self->context, G_PRIORITY_DEFAULT, stop_begin, g_object_ref(self), g_object_unref);
	/* the network loop might already be gone: never wait much longer */
	until = self->stop_deadline + G_USEC_PER_SEC / 2;
	g_mutex_lock(&self->stop_lock);
	while (!self->stopped)
	{
		if (!g_cond_wait_until(&self->stop_cond, &self->stop_lock, until))
			break;
	}
	g_mutex_unlock(&self->stop_lock);
}

/* ── requests ────────────────────────────────────────────────────────── */

/**
 * craft_web_request_get_method:
 * @request: a request
 *
 * Returns: (transfer none): `GET`, `HEAD`, `POST`, ...
 */
const gchar *
craft_web_request_get_method(
	CraftWebRequest *request
){
	g_return_val_if_fail(request != NULL, NULL);
	return soup_server_message_get_method(request->msg);
}

/**
 * craft_web_request_get_path:
 * @request: a request
 *
 * Returns: (transfer none): the path asked for (decoded)
 */
const gchar *
craft_web_request_get_path(
	CraftWebRequest *request
){
	g_return_val_if_fail(request != NULL, NULL);
	return request->path;
}

/**
 * craft_web_request_get_query:
 * @request: a request
 * @name: a query parameter
 *
 * Returns: (transfer none) (nullable): its value
 */
const gchar *
craft_web_request_get_query(
	CraftWebRequest *request,
	const gchar     *name
){
	g_return_val_if_fail(request != NULL, NULL);
	g_return_val_if_fail(name != NULL, NULL);
	return (request->query != NULL) ? g_hash_table_lookup(request->query, name) : NULL;
}

/**
 * craft_web_request_get_header:
 * @request: a request
 * @name: a header name (any case)
 *
 * Returns: (transfer none) (nullable): its value
 */
const gchar *
craft_web_request_get_header(
	CraftWebRequest *request,
	const gchar     *name
){
	g_return_val_if_fail(request != NULL, NULL);
	g_return_val_if_fail(name != NULL, NULL);
	return soup_message_headers_get_one(soup_server_message_get_request_headers(request->msg), name);
}

/**
 * craft_web_request_get_remote_address:
 * @request: a request
 *
 * Returns: (transfer none): the client's address (the forwarded one when
 *   the peer is a trusted proxy)
 */
const gchar *
craft_web_request_get_remote_address(
	CraftWebRequest *request
){
	g_return_val_if_fail(request != NULL, NULL);
	return request->remote;
}

/**
 * craft_web_request_respond:
 * @request: a request not answered yet
 * @status: the HTTP status (200, 404, ...)
 * @content_type: (nullable): the body's type (`application/json`)
 * @body: (nullable) (array length=length): the body; copied
 * @length: its length, or -1 when it is a string
 *
 * Answers the request.  A HEAD request gets the headers only.
 */
void
craft_web_request_respond(
	CraftWebRequest *request,
	guint            status,
	const gchar     *content_type,
	const gchar     *body,
	gssize           length
){
	g_return_if_fail(request != NULL);
	g_return_if_fail(!request->answered);

	request->answered = TRUE;
	soup_server_message_set_status(request->msg, status, NULL);
	soup_message_headers_replace(soup_server_message_get_response_headers(request->msg), "Cache-Control", "no-store");
	if (body == NULL)
		return;
	if (length < 0)
		length = (gssize)strlen(body);
	soup_server_message_set_response(request->msg, content_type != NULL ? content_type : "application/octet-stream",
	                                 SOUP_MEMORY_COPY, body, (gsize)length);
}

/* ── for the web portal (craft-web-private.h) ────────────────────────── */

/**
 * craft_web_get_htmx_server: (skip)
 * @self: a listener
 *
 * The htmx-glib server underneath: add routes to its router and
 * middleware before craft_web_listen().  Its handlers run on the network
 * thread.
 *
 * Returns: (transfer none): the server
 */
HtmxServer *
craft_web_get_htmx_server(
	CraftWeb *self
){
	g_return_val_if_fail(CRAFT_IS_WEB(self), NULL);
	return self->htmx;
}

/**
 * craft_web_get_context: (skip)
 * @self: a listener
 *
 * Returns: (transfer none) (nullable): the network thread's context once
 *   listening
 */
GMainContext *
craft_web_get_context(
	CraftWeb *self
){
	g_return_val_if_fail(CRAFT_IS_WEB(self), NULL);
	return self->context;
}

/**
 * craft_web_dup_client_address: (skip)
 * @self: a listener
 * @msg: a request it received
 *
 * The client's address, through trusted proxies (as for the routes).
 *
 * Returns: (transfer full): the address
 */
gchar *
craft_web_dup_client_address(
	CraftWeb          *self,
	SoupServerMessage *msg
){
	g_return_val_if_fail(CRAFT_IS_WEB(self), NULL);
	g_return_val_if_fail(msg != NULL, NULL);
	return real_address(self, msg);
}

/**
 * craft_web_is_trusted_proxy: (skip)
 * @self: a listener
 * @msg: a request it received
 *
 * Returns: whether the peer is a trusted proxy (whose X-Forwarded-Proto
 *   and X-Forwarded-Host may be believed)
 */
gboolean
craft_web_is_trusted_proxy(
	CraftWeb          *self,
	SoupServerMessage *msg
){
	g_return_val_if_fail(CRAFT_IS_WEB(self), FALSE);
	return is_trusted(self, soup_server_message_get_remote_host(msg));
}
