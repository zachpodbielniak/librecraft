/* craft-computer-net.c - modems and http for computers
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Both reach beyond one computer's region, so both go through the server:
 *
 * Modems: a computer's transmit is queued (any region thread) and the
 * global tick, while every region is idle, hands it to each other
 * computer within server.computers.modem_range that has the channel
 * open, as a `modem_message` event (channel, reply channel, message,
 * distance).
 *
 * HTTP (opt-in: server.computers.capabilities.http): a request is checked
 * where it is made (scheme, the host allow-list, the per-computer rate)
 * and then runs on one service thread with its own main context.  There
 * the host is resolved, private, loopback, link-local and similar
 * addresses are refused, and the connection is pinned to the address
 * that passed (libsoup's remote-connectable), so a second DNS answer
 * cannot redirect it.  The body is read up to max_response_bytes.  The
 * answer comes back through a queue and the global tick delivers it to
 * the computer by id as `http_success` (id, status, body) or
 * `http_failure` (id, reason).
 */

#include "craft-server-private.h"

#include <libsoup/soup.h>

#define HTTP_TIMEOUT_SECONDS (15)
#define HTTP_CHUNK           (65536)
#define HTTP_DEADLINE_SECONDS (45)
#define MODEM_QUEUE_MAX      (4096)

typedef struct
{
	guint32  sender;
	gint     pos[3];
	guint    channel;
	guint    reply;
	gchar   *message;
} ModemMessage;

typedef struct
{
	guint32  computer;
	guint    id;
	gboolean ok;
	guint    status;
	GBytes  *body;       /* (nullable) */
	gchar   *error;      /* (nullable) */
} HttpResult;

typedef struct
{
	CraftServer  *server;
	guint32       computer;
	guint         id;
	GUri         *uri;
	gsize         max_bytes;
	gboolean      deny_private;
	SoupSession  *session;
	SoupMessage  *msg;
	GInputStream *stream;
	GByteArray   *body;
	GCancellable *cancel;     /* fires at the overall deadline */
	GSource      *deadline;   /* (nullable) the deadline's timeout */
} HttpRequest;

static void
modem_message_free(
	gpointer data
){
	ModemMessage *m = data;

	g_free(m->message);
	g_free(m);
}

static void
http_result_free(
	gpointer data
){
	HttpResult *r = data;

	g_clear_pointer(&r->body, g_bytes_unref);
	g_free(r->error);
	g_free(r);
}

static void
http_request_free(
	HttpRequest *req
){
	if (req->deadline != NULL)
	{
		g_source_destroy(req->deadline);
		g_source_unref(req->deadline);
	}
	g_clear_object(&req->cancel);
	g_clear_object(&req->stream);
	g_clear_object(&req->msg);
	g_clear_object(&req->session);
	g_clear_pointer(&req->uri, g_uri_unref);
	if (req->body != NULL)
		g_byte_array_unref(req->body);
	g_free(req);
}

/**
 * craft_computer_net_init: (skip)
 * @self: the server
 */
void
craft_computer_net_init(
	CraftServer *self
){
	self->modem_queue = g_async_queue_new_full(modem_message_free);
	self->http_results = g_async_queue_new_full(http_result_free);
	self->modem_range = (gint)craft_config_get_int(self->config, "server.computers.modem_range");
}

static gpointer
http_thread_main(
	gpointer data
){
	CraftServer *self = data;

	g_main_context_push_thread_default(self->http_context);
	g_main_loop_run(self->http_loop);
	g_main_context_pop_thread_default(self->http_context);
	return NULL;
}

/**
 * craft_computer_net_clear: (skip)
 * @self: the server
 *
 * Stops the http thread (requests in flight are dropped).
 */
void
craft_computer_net_clear(
	CraftServer *self
){
	if (self->http_thread != NULL)
	{
		g_main_loop_quit(self->http_loop);
		g_thread_join(self->http_thread);
		self->http_thread = NULL;
	}
	g_clear_pointer(&self->http_loop, g_main_loop_unref);
	g_clear_pointer(&self->http_context, g_main_context_unref);
	g_clear_pointer(&self->modem_queue, g_async_queue_unref);
	g_clear_pointer(&self->http_results, g_async_queue_unref);
}

/* ── modems ──────────────────────────────────────────────────────────── */

/**
 * craft_computer_net_transmit: (skip)
 * @self: the server
 * @sender: the sending computer's id
 * @pos: (array fixed-size=3): where it is
 * @channel: the channel
 * @reply: the channel replies should go to
 * @message: the message
 *
 * Queues a transmission (any thread).
 */
void
craft_computer_net_transmit(
	CraftServer *self,
	guint32      sender,
	const gint  *pos,
	guint        channel,
	guint        reply,
	const gchar *message
){
	ModemMessage *m;

	/*
	 * Fix: CWE-770 Allocation of Resources Without Limits - delivery drains
	 * 1024 messages a tick, but a program could queue tens of thousands of
	 * 64 KiB messages in one resume; past this the extras are dropped.
	 */
	if (g_async_queue_length(self->modem_queue) >= MODEM_QUEUE_MAX)
		return;
	m = g_new0(ModemMessage, 1);
	m->sender = sender;
	memcpy(m->pos, pos, sizeof(m->pos));
	m->channel = channel;
	m->reply = reply;
	m->message = g_strdup(message);
	g_async_queue_push(self->modem_queue, m);
}

/* every computer of every region, for delivery (regions are idle) */
static void
each_computer(
	CraftServer *self,
	void       (*fn) (CraftComputer *c, gpointer data),
	gpointer     data
){
	guint i;

	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);
		GHashTableIter iter;
		gpointer v;

		g_hash_table_iter_init(&iter, r->block_entities);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			if (CRAFT_IS_COMPUTER(v))
				fn(v, data);
	}
}

typedef struct
{
	ModemMessage *m;
	gint          range;
} Delivery;

static void
deliver_modem(
	CraftComputer *c,
	gpointer       data
){
	Delivery *d = data;
	gint x;
	gint y;
	gint z;
	gdouble dist;

	if (craft_computer_get_id(c) == d->m->sender || !craft_computer_modem_is_open(c, d->m->channel))
		return;
	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(c), &x, &y, &z);
	dist = sqrt((gdouble)(x - d->m->pos[0]) * (x - d->m->pos[0]) + (gdouble)(y - d->m->pos[1]) * (y - d->m->pos[1]) +
	            (gdouble)(z - d->m->pos[2]) * (z - d->m->pos[2]));
	if (dist > d->range)
		return;
	craft_computer_queue_event(c, g_variant_new_parsed("('modem_message', [<%u>, <%u>, <%s>, <%i>])", d->m->channel,
	                                                   d->m->reply, d->m->message, (gint32)floor(dist)));
}

typedef struct
{
	HttpResult *r;
	gboolean    done;
} HttpDelivery;

static void
deliver_http(
	CraftComputer *c,
	gpointer       data
){
	HttpDelivery *d = data;

	if (d->done || craft_computer_get_id(c) != d->r->computer)
		return;
	d->done = TRUE;
	if (d->r->ok)
	{
		gsize len;
		const gchar *bytes = g_bytes_get_data(d->r->body, &len);
		GVariantBuilder args;

		/* built by hand: the body is bytes (any encoding), one variant deep */
		g_variant_builder_init(&args, G_VARIANT_TYPE("av"));
		g_variant_builder_add(&args, "v", g_variant_new_uint32(d->r->id));
		g_variant_builder_add(&args, "v", g_variant_new_uint32(d->r->status));
		g_variant_builder_add(&args, "v", g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, bytes, len, 1));
		craft_computer_queue_event(c, g_variant_new("(sav)", "http_success", &args));
	}
	else
	{
		craft_computer_queue_event(c, g_variant_new_parsed("('http_failure', [<%u>, <%s>])", d->r->id, d->r->error));
	}
}

/**
 * craft_computer_net_deliver: (skip)
 * @self: the server
 *
 * The global tick's part: hands out queued modem messages and http
 * answers.  Regions are idle, so their computers may be touched.
 */
void
craft_computer_net_deliver(
	CraftServer *self
){
	ModemMessage *m;
	HttpResult *r;
	guint n;

	for (n = 0; n < 1024 && (m = g_async_queue_try_pop(self->modem_queue)) != NULL; n++)
	{
		Delivery d = { m, self->modem_range };

		each_computer(self, deliver_modem, &d);
		modem_message_free(m);
	}
	while ((r = g_async_queue_try_pop(self->http_results)) != NULL)
	{
		HttpDelivery d = { r, FALSE };

		each_computer(self, deliver_http, &d);
		http_result_free(r);
	}
}

/* ── http ────────────────────────────────────────────────────────────── */

static void
finish(
	HttpRequest *req,
	gboolean     ok,
	const gchar *error
){
	HttpResult *r = g_new0(HttpResult, 1);

	r->computer = req->computer;
	r->id = req->id;
	r->ok = ok;
	r->status = (req->msg != NULL) ? soup_message_get_status(req->msg) : 0;
	if (ok)
		r->body = g_byte_array_free_to_bytes(g_steal_pointer(&req->body));
	r->error = g_strdup(error);
	g_async_queue_push(req->server->http_results, r);
	http_request_free(req);
}

/*
 * is_private:
 *
 * Addresses a game server's computers must not reach: loopback, link-
 * local, site-local/ULA, multicast, unspecified, and carrier-grade NAT.
 */
static gboolean
is_private_v4(
	const guint8 *b
){
	return b[0] == 0 || b[0] == 10 || b[0] == 127 || (b[0] == 100 && (b[1] & 0xc0) == 64) ||
	       (b[0] == 169 && b[1] == 254) || (b[0] == 172 && (b[1] & 0xf0) == 16) ||
	       (b[0] == 192 && b[1] == 0 && b[2] == 0) || (b[0] == 192 && b[1] == 168) ||
	       (b[0] == 198 && (b[1] & 0xfe) == 18) || b[0] >= 224;
}

static gboolean
is_private(
	GInetAddress *a
){
	const guint8 *b = g_inet_address_to_bytes(a);
	guint i;
	gboolean zeros10 = TRUE;

	if (g_inet_address_get_is_loopback(a) || g_inet_address_get_is_link_local(a) || g_inet_address_get_is_site_local(a) ||
	    g_inet_address_get_is_multicast(a) || g_inet_address_get_is_any(a))
		return TRUE;
	if (g_inet_address_get_family(a) == G_SOCKET_FAMILY_IPV4)
		return is_private_v4(b);

	/* unique local fc00::/7 */
	if ((b[0] & 0xfe) == 0xfc)
		return TRUE;
	/*
	 * Fix: CWE-918 Server-Side Request Forgery - an AAAA record of
	 * ::ffff:127.0.0.1 (or ::ffff:169.254.169.254, 10.x, ...) is none of
	 * loopback, link-local or site-local to GLib's IPv6 tests, yet a
	 * dual-stack socket connects to the IPv4 address inside it.  The same
	 * goes for the other ways of embedding an IPv4 address: the deprecated
	 * IPv4-compatible ::a.b.c.d, NAT64 64:ff9b::/96 and 6to4 2002::/16.
	 * The embedded address is held to the IPv4 rules.
	 */
	for (i = 0; i < 10; i++)
		zeros10 = zeros10 && b[i] == 0;
	if (zeros10 && ((b[10] == 0xff && b[11] == 0xff) || (b[10] == 0 && b[11] == 0)))
		return is_private_v4(b + 12);
	if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xff && b[3] == 0x9b)
	{
		gboolean rest = TRUE;

		for (i = 4; i < 12; i++)
			rest = rest && b[i] == 0;
		if (rest)
			return is_private_v4(b + 12);
	}
	if (b[0] == 0x20 && b[1] == 0x02)
		return is_private_v4(b + 2);
	/* Teredo 2001::/32 and documentation 2001:db8::/32 carry no public service */
	return (b[0] == 0x20 && b[1] == 0x01 && ((b[2] == 0x00 && b[3] == 0x00) || (b[2] == 0x0d && b[3] == 0xb8)));
}

static void on_read (GObject *source, GAsyncResult *result, gpointer data);

static void
read_more(
	HttpRequest *req
){
	g_input_stream_read_bytes_async(req->stream, HTTP_CHUNK, G_PRIORITY_DEFAULT, req->cancel, on_read, req);
}

static void
on_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	HttpRequest *req = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) chunk = g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), result, &error);

	if (chunk == NULL)
	{
		finish(req, FALSE, error->message);
		return;
	}
	if (g_bytes_get_size(chunk) == 0)
	{
		finish(req, TRUE, NULL);
		return;
	}
	if (req->body->len + g_bytes_get_size(chunk) > req->max_bytes)
	{
		finish(req, FALSE, "response too large");
		return;
	}
	g_byte_array_append(req->body, g_bytes_get_data(chunk, NULL), (guint)g_bytes_get_size(chunk));
	read_more(req);
}

static void
on_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	HttpRequest *req = data;
	g_autoptr(GError) error = NULL;

	req->stream = soup_session_send_finish(SOUP_SESSION(source), result, &error);
	if (req->stream == NULL)
	{
		finish(req, FALSE, error->message);
		return;
	}
	req->body = g_byte_array_new();
	read_more(req);
}

static void
on_resolved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	HttpRequest *req = data;
	g_autoptr(GError) error = NULL;
	GList *addresses = g_resolver_lookup_by_name_finish(G_RESOLVER(source), result, &error);
	GInetAddress *pick = NULL;
	GList *l;
	g_autoptr(GSocketAddress) pinned = NULL;

	if (addresses == NULL)
	{
		finish(req, FALSE, error != NULL ? error->message : "cannot resolve the host");
		return;
	}
	/* every address must pass, or a later lookup could pick a bad one */
	for (l = addresses; l != NULL; l = l->next)
	{
		if (req->deny_private && is_private(l->data))
		{
			g_resolver_free_addresses(addresses);
			finish(req, FALSE, "the host resolves to a private address");
			return;
		}
		if (pick == NULL)
			pick = l->data;
	}
	pinned = g_inet_socket_address_new(pick, (guint16)g_uri_get_port(req->uri));
	g_resolver_free_addresses(addresses);

	{
		/* direct: a system proxy would connect somewhere other than the pinned address */
		g_autoptr(GProxyResolver) direct = g_simple_proxy_resolver_new(NULL, NULL);

		req->session = soup_session_new_with_options("remote-connectable", pinned, "proxy-resolver", direct,
		                                             "timeout", HTTP_TIMEOUT_SECONDS,
		                                             "user-agent", "librecraft-computer/" CRAFT_VERSION_STRING, NULL);
	}
	req->msg = soup_message_new_from_uri(SOUP_METHOD_GET, req->uri);
	/* redirects are the program's business (and stay on the pinned address anyway) */
	soup_message_add_flags(req->msg, SOUP_MESSAGE_NO_REDIRECT);
	soup_session_send_async(req->session, req->msg, G_PRIORITY_DEFAULT, req->cancel, on_sent, req);
}

static gboolean
on_deadline(
	gpointer data
){
	HttpRequest *req = data;

	/* whatever is pending ends with G_IO_ERROR_CANCELLED and finish() cleans up */
	g_cancellable_cancel(req->cancel);
	return G_SOURCE_REMOVE;
}

static gboolean
start_request(
	gpointer data
){
	HttpRequest *req = data;
	g_autoptr(GResolver) resolver = g_resolver_get_default();

	/*
	 * Fix: CWE-400 / CWE-770 - libsoup's timeout is per socket operation, so
	 * a server sending one byte every 14 seconds (or a resolver that never
	 * answers) kept the request, its session and its socket alive for hours,
	 * and 60 such requests a minute per computer piled up.  The whole
	 * request now has a deadline.
	 */
	req->deadline = g_timeout_source_new_seconds(HTTP_DEADLINE_SECONDS);
	g_source_set_callback(req->deadline, on_deadline, req, NULL);
	g_source_attach(req->deadline, g_main_context_get_thread_default());
	g_resolver_lookup_by_name_async(resolver, g_uri_get_host(req->uri), req->cancel, on_resolved, req);
	return G_SOURCE_REMOVE;
}

/**
 * craft_computer_net_http_get: (skip)
 * @self: the server
 * @computer: the requesting computer's id
 * @id: the request's id (the computer's)
 * @url: the URL
 * @error: return location for a #GError
 *
 * Checks a request against the policy and starts it on the http thread.
 * Any thread may call it.
 *
 * Returns: %TRUE when the request was started (its answer comes as an
 *   event), %FALSE with @error when it is refused
 */
gboolean
craft_computer_net_http_get(
	CraftServer  *self,
	guint32       computer,
	guint         id,
	const gchar  *url,
	GError      **error
){
	g_autoptr(GUri) uri = NULL;
	g_auto(GStrv) allow = NULL;
	const gchar *scheme;
	const gchar *host;
	gboolean allowed = FALSE;
	HttpRequest *req;
	guint i;

	if (!craft_config_get_boolean(self->config, "server.computers.capabilities.http.enabled"))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "http is not enabled on this server");
		return FALSE;
	}
	/* 1. a well-formed http(s) URL */
	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
	scheme = (uri != NULL) ? g_uri_get_scheme(uri) : NULL;
	host = (uri != NULL) ? g_uri_get_host(uri) : NULL;
	if (uri == NULL || host == NULL || (g_strcmp0(scheme, "http") != 0 && g_strcmp0(scheme, "https") != 0) ||
	    g_uri_get_userinfo(uri) != NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "not an http or https URL");
		return FALSE;
	}
	/* 2. the host is on the allow-list (empty: nothing is) */
	allow = craft_config_get_string_list(self->config, "server.computers.capabilities.http.allow_hosts");
	for (i = 0; allow != NULL && allow[i] != NULL && !allowed; i++)
		allowed = g_pattern_match_simple(allow[i], host);
	if (!allowed)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s is not an allowed host", host);
		return FALSE;
	}

	/* 3. start the service thread the first time */
	g_mutex_lock(&self->http_lock);
	if (self->http_thread == NULL)
	{
		self->http_context = g_main_context_new();
		self->http_loop = g_main_loop_new(self->http_context, FALSE);
		self->http_thread = g_thread_new("craft-http", http_thread_main, self);
	}
	g_mutex_unlock(&self->http_lock);

	req = g_new0(HttpRequest, 1);
	req->cancel = g_cancellable_new();
	req->server = self;
	req->computer = computer;
	req->id = id;
	req->max_bytes = (gsize)craft_config_get_int(self->config, "server.computers.capabilities.http.max_response_bytes");
	req->deny_private = craft_config_get_boolean(self->config, "server.computers.capabilities.http.deny_private_ranges");
	/* the port is explicit from here on: the pinned address needs it */
	req->uri = g_uri_build(G_URI_FLAGS_ENCODED, scheme, NULL, host,
	                       g_uri_get_port(uri) > 0 ? g_uri_get_port(uri) : (g_strcmp0(scheme, "https") == 0 ? 443 : 80),
	                       g_uri_get_path(uri), g_uri_get_query(uri), NULL);
	/*
	 * Fix: CWE-362 Race Condition - g_main_context_invoke() runs the
	 * function right here when the service thread has not yet started its
	 * loop (the first request), putting the resolver and libsoup callbacks
	 * on this region thread's default context where nothing dispatches
	 * them.  An idle source always runs on the service thread.
	 */
	{
		g_autoptr(GSource) idle = g_idle_source_new();

		g_source_set_callback(idle, start_request, req, NULL);
		g_source_attach(idle, self->http_context);
	}
	return TRUE;
}
