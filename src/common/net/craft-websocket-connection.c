/* craft-websocket-connection.c - a connection over a WebSocket (ws:// or wss://)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The game's byte stream (the same length-prefixed frames as over TCP)
 * travels in binary WebSocket messages of at most
 * CRAFT_WEBSOCKET_MESSAGE_MAX bytes: a frame may span messages and a
 * message may hold several frames, so a proxy's message size limit never
 * matters and the decoder is the TCP one.  This is what lets a server sit
 * behind an HTTPS terminator (nginx, a Cloudflare Tunnel): players connect
 * to wss://example.com/librecraft and the proxy forwards plain ws:// to
 * the server's web listener.
 *
 * Threads: libsoup's WebSocket is not thread safe, so it lives on one
 * GMainContext (the server's network thread, or a thread of its own on
 * the client) and is touched only there.  Sending queues the packet and
 * schedules a flush on that context; received packets go to an async
 * queue the simulation drains, as with CraftSocketConnection.  While the
 * socket is open its handlers hold a reference to the connection, dropped
 * when libsoup reports it closed; that is also when the client's own
 * thread ends.
 */

#include "librecraft.h"
#include "craft-websocket-connection-private.h"

#include <string.h>

/* the longest close reason a close frame carries (125 bytes minus the code) */
#define CLOSE_REASON_MAX (120)

/* the largest message accepted from a peer: ours never exceed 64 KiB */
#define INCOMING_MESSAGE_MAX (1024 * 1024)

/* seconds between WebSocket pings: keeps proxies from timing out an idle socket */
#define KEEPALIVE_SECONDS (20)

struct _CraftWebSocketConnection
{
	GObject                  parent_instance;

	GMainContext            *context;      /* (owned) where @ws lives */
	GMainLoop               *loop;         /* (owned) (nullable) our own loop (client), quit when closed */
	SoupWebsocketConnection *ws;           /* (owned) context only; cleared once closed */
	gchar                   *description;  /* (owned) */
	gchar                   *peer_address; /* (owned) (nullable) the real client, set by the server */
	gsize                    compress_threshold;

	GAsyncQueue             *inbound;      /* (owned) element-type CraftPacket */
	GByteArray              *rx;           /* (owned) context only: bytes of a partial frame */

	GMutex                   out_lock;
	GQueue                   out;          /* guarded: CraftPacket references to send */
	gboolean                 flush_queued; /* guarded: a flush is scheduled */
	gboolean                 close_after;  /* guarded: close the socket once @out is sent */
	gchar                   *close_reason; /* guarded (owned) (nullable) */

	gint                     closing;      /* atomic: set by the one caller that closes it */
	gint                     closed;       /* atomic: set after the reason is recorded */
};

static void craft_websocket_connection_iface_init(CraftConnectionInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftWebSocketConnection, craft_websocket_connection, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(CRAFT_TYPE_CONNECTION, craft_websocket_connection_iface_init))

/*
 * mark_closed:
 *
 * The one place the connection becomes closed (any thread): the reason is
 * recorded before the flag is set, then ::closed is emitted.  FALSE when
 * it already was.
 */
static gboolean
mark_closed(
	CraftWebSocketConnection *self,
	const gchar              *reason
){
	if (!g_atomic_int_compare_and_exchange(&self->closing, 0, 1))
		return FALSE;
	craft_connection_set_close_reason(CRAFT_CONNECTION(self), reason);
	g_atomic_int_set(&self->closed, 1);
	craft_connection_emit_closed(CRAFT_CONNECTION(self), reason);
	return TRUE;
}

/* ── the context side: flushing, receiving, closing ──────────────────── */

/*
 * flush:
 *
 * On the socket's context: sends every queued packet as one byte stream
 * cut into messages of at most CRAFT_WEBSOCKET_MESSAGE_MAX bytes, then
 * closes the socket if a close was asked for.
 */
static gboolean
flush(
	gpointer data
){
	CraftWebSocketConnection *self = data;
	GQueue packets = G_QUEUE_INIT;
	g_autofree gchar *reason = NULL;
	g_autoptr(GByteArray) stream = g_byte_array_new();
	gboolean close_now;
	CraftPacket *p;
	gsize off;

	g_mutex_lock(&self->out_lock);
	packets = self->out;
	g_queue_init(&self->out);
	self->flush_queued = FALSE;
	close_now = self->close_after;
	if (close_now)
		reason = g_strdup(self->close_reason);
	g_mutex_unlock(&self->out_lock);

	while ((p = g_queue_pop_head(&packets)) != NULL)
	{
		g_autoptr(GBytes) frame = craft_packet_encode(p, self->compress_threshold);
		gsize len;
		gconstpointer bytes = g_bytes_get_data(frame, &len);

		g_byte_array_append(stream, bytes, (guint)len);
		craft_packet_unref(p);
	}
	if (self->ws == NULL || soup_websocket_connection_get_state(self->ws) != SOUP_WEBSOCKET_STATE_OPEN)
		return G_SOURCE_REMOVE;
	for (off = 0; off < stream->len; off += CRAFT_WEBSOCKET_MESSAGE_MAX)
		soup_websocket_connection_send_binary(self->ws, stream->data + off,
		                                      MIN((gsize)CRAFT_WEBSOCKET_MESSAGE_MAX, stream->len - off));
	if (close_now)
	{
		/* a close frame's reason is short: the DISCONNECT packet carries the whole one */
		if (reason != NULL && strlen(reason) > CLOSE_REASON_MAX)
			reason[CLOSE_REASON_MAX] = '\0';
		soup_websocket_connection_close(self->ws, SOUP_WEBSOCKET_CLOSE_NORMAL,
		                                (reason != NULL && g_utf8_validate(reason, -1, NULL)) ? reason : NULL);
	}
	return G_SOURCE_REMOVE;
}

/*
 * schedule_flush:
 *
 * Asks the socket's context to flush (any thread).  Called without the
 * lock held: the context may run the flush at once when it is this
 * thread's.
 */
static void
schedule_flush(
	CraftWebSocketConnection *self
){
	gboolean schedule;

	g_mutex_lock(&self->out_lock);
	schedule = !self->flush_queued;
	self->flush_queued = TRUE;
	g_mutex_unlock(&self->out_lock);
	if (schedule)
		g_main_context_invoke_full(self->context, G_PRIORITY_DEFAULT, flush, g_object_ref(self), g_object_unref);
}

/* queues a close of the socket after what is already queued (any thread) */
static void
queue_close(
	CraftWebSocketConnection *self,
	const gchar              *reason
){
	g_mutex_lock(&self->out_lock);
	self->close_after = TRUE;
	if (self->close_reason == NULL)
		self->close_reason = g_strdup(reason != NULL ? reason : "closed");
	g_mutex_unlock(&self->out_lock);
	schedule_flush(self);
}

/*
 * on_message:
 *
 * On the context: appends the message to the byte stream and queues every
 * whole frame in it.  A text message or a bad frame is a protocol error;
 * a DISCONNECT closes the connection with the peer's reason.
 */
static void
on_message(
	SoupWebsocketConnection *ws,
	gint                     type,
	GBytes                  *message,
	gpointer                 user_data
){
	CraftWebSocketConnection *self = user_data;
	gsize len;
	gconstpointer bytes = g_bytes_get_data(message, &len);
	guint used = 0;

	(void)ws;
	if (g_atomic_int_get(&self->closed))
		return;
	if (type != SOUP_WEBSOCKET_DATA_BINARY)
	{
		mark_closed(self, "protocol error: a text message");
		queue_close(self, "protocol error");
		return;
	}
	g_byte_array_append(self->rx, bytes, (guint)len);
	while (self->rx->len - used >= 4)
	{
		const guint8 *h = self->rx->data + used;
		guint32 length = ((guint32)h[0] << 24) | ((guint32)h[1] << 16) | ((guint32)h[2] << 8) | h[3];
		g_autoptr(GError) error = NULL;
		CraftPacket *packet;

		if (length < 3 || length > CRAFT_PACKET_MAX_SIZE)
		{
			g_autofree gchar *why = g_strdup_printf("protocol error: frame of %u bytes", length);

			mark_closed(self, why);
			queue_close(self, "protocol error");
			return;
		}
		if (self->rx->len - used - 4 < length)
			break;
		packet = craft_packet_decode(h + 4, length, &error);
		used += 4 + length;
		if (packet == NULL)
		{
			g_autofree gchar *why = g_strdup_printf("protocol error: %s", error->message);

			mark_closed(self, why);
			queue_close(self, "protocol error");
			return;
		}
		/* look before pushing: once pushed the simulation may free it */
		if (craft_packet_get_packet_type(packet) == CRAFT_PACKET_DISCONNECT)
		{
			const gchar *reason = NULL;
			g_autofree gchar *why = NULL;

			g_variant_get(craft_packet_get_body(packet), "(&s)", &reason);
			why = g_strdup(reason);
			g_async_queue_push(self->inbound, packet);
			mark_closed(self, why);
			queue_close(self, why);
			return;
		}
		g_async_queue_push(self->inbound, packet);
	}
	if (used > 0)
		g_byte_array_remove_range(self->rx, 0, used);
}

static void
on_error(
	SoupWebsocketConnection *ws,
	GError                  *error,
	gpointer                 user_data
){
	CraftWebSocketConnection *self = user_data;

	(void)ws;
	g_debug("websocket %s: %s", self->description, error->message);
}

/*
 * on_closed:
 *
 * On the context, once the socket is closed (by either side, or lost):
 * the connection is closed if it was not, libsoup's object is released
 * here on its own thread, the client's thread is told to end, and the
 * reference the open socket held is dropped (possibly the last).
 */
static void
on_closed(
	SoupWebsocketConnection *ws,
	gpointer                 user_data
){
	CraftWebSocketConnection *self = user_data;
	const gchar *data = soup_websocket_connection_get_close_data(ws);

	mark_closed(self, (data != NULL && data[0] != '\0') ? data : "connection closed by peer");
	g_signal_handlers_disconnect_by_data(ws, self);
	g_clear_object(&self->ws);
	if (self->loop != NULL)
		g_main_loop_quit(self->loop);
	g_object_unref(self);
}

/* ── CraftConnection ─────────────────────────────────────────────────── */

static void
craft_websocket_connection_send(
	CraftConnection *conn,
	CraftPacket     *packet
){
	CraftWebSocketConnection *self = CRAFT_WEBSOCKET_CONNECTION(conn);

	if (g_atomic_int_get(&self->closed))
		return;
	g_mutex_lock(&self->out_lock);
	g_queue_push_tail(&self->out, craft_packet_ref(packet));
	g_mutex_unlock(&self->out_lock);
	schedule_flush(self);
}

static CraftPacket *
craft_websocket_connection_receive(
	CraftConnection *conn,
	gint64           timeout_us
){
	CraftWebSocketConnection *self = CRAFT_WEBSOCKET_CONNECTION(conn);

	if (timeout_us <= 0)
		return g_async_queue_try_pop(self->inbound);
	return g_async_queue_timeout_pop(self->inbound, (guint64)timeout_us);
}

/*
 * close: the peer is told why (a DISCONNECT, sent before the close
 * frame), then the socket closes on its context.
 */
static void
craft_websocket_connection_close(
	CraftConnection *conn,
	const gchar     *reason
){
	CraftWebSocketConnection *self = CRAFT_WEBSOCKET_CONNECTION(conn);

	if (g_atomic_int_get(&self->closed))
		return;
	g_mutex_lock(&self->out_lock);
	g_queue_push_tail(&self->out,
	                  craft_packet_new_printf(CRAFT_PACKET_DISCONNECT, "(s)", reason != NULL ? reason : "closed"));
	g_mutex_unlock(&self->out_lock);
	if (mark_closed(self, reason))
		queue_close(self, reason);
}

static gboolean
craft_websocket_connection_is_closed(
	CraftConnection *conn
){
	return g_atomic_int_get(&CRAFT_WEBSOCKET_CONNECTION(conn)->closed) != 0;
}

static const gchar *
craft_websocket_connection_get_peer_address(
	CraftConnection *conn
){
	return CRAFT_WEBSOCKET_CONNECTION(conn)->peer_address;
}

/**
 * craft_websocket_connection_set_peer_address: (skip)
 * @conn: a server-side WebSocket connection, before anyone else holds it
 * @address: (nullable): the client's address (through trusted proxies)
 *
 * Records the address craft_connection_get_peer_address() reports.
 */
void
craft_websocket_connection_set_peer_address(
	CraftConnection *conn,
	const gchar     *address
){
	CraftWebSocketConnection *self = CRAFT_WEBSOCKET_CONNECTION(conn);

	g_free(self->peer_address);
	self->peer_address = g_strdup(address);
}

static const gchar *
craft_websocket_connection_get_description(
	CraftConnection *conn
){
	return CRAFT_WEBSOCKET_CONNECTION(conn)->description;
}

static void
craft_websocket_connection_iface_init(
	CraftConnectionInterface *iface
){
	iface->send = craft_websocket_connection_send;
	iface->receive = craft_websocket_connection_receive;
	iface->close = craft_websocket_connection_close;
	iface->is_closed = craft_websocket_connection_is_closed;
	iface->get_description = craft_websocket_connection_get_description;
	iface->get_peer_address = craft_websocket_connection_get_peer_address;
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
craft_websocket_connection_finalize(
	GObject *object
){
	CraftWebSocketConnection *self = CRAFT_WEBSOCKET_CONNECTION(object);

	/* the open socket holds a reference: by now libsoup's object is gone */
	g_warn_if_fail(self->ws == NULL);
	g_queue_clear_full(&self->out, (GDestroyNotify)craft_packet_unref);
	g_mutex_clear(&self->out_lock);
	g_free(self->close_reason);
	g_byte_array_unref(self->rx);
	g_async_queue_unref(self->inbound);
	g_free(self->description);
	g_free(self->peer_address);
	g_clear_pointer(&self->loop, g_main_loop_unref);
	g_main_context_unref(self->context);
	G_OBJECT_CLASS(craft_websocket_connection_parent_class)->finalize(object);
}

static void
craft_websocket_connection_class_init(
	CraftWebSocketConnectionClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_websocket_connection_finalize;
}

static void
craft_websocket_connection_init(
	CraftWebSocketConnection *self
){
	self->inbound = g_async_queue_new_full((GDestroyNotify)craft_packet_unref);
	self->rx = g_byte_array_new();
	g_mutex_init(&self->out_lock);
	g_queue_init(&self->out);
}

/**
 * craft_websocket_connection_new_for_socket: (skip)
 * @ws: an open libsoup WebSocket
 * @context: the context @ws belongs to (its signals are dispatched there)
 * @description: a human description of the peer, for logs
 * @compress_threshold: bodies at least this large are compressed
 *
 * Wraps @ws; it is touched only on @context from now on.  Call on
 * @context's thread (the server's network thread, in the WebSocket
 * handler).
 *
 * Returns: (transfer full): the connection
 */
CraftConnection *
craft_websocket_connection_new_for_socket(
	SoupWebsocketConnection *ws,
	GMainContext            *context,
	const gchar             *description,
	gsize                    compress_threshold
){
	CraftWebSocketConnection *self;

	g_return_val_if_fail(SOUP_IS_WEBSOCKET_CONNECTION(ws), NULL);
	g_return_val_if_fail(context != NULL, NULL);

	self = g_object_new(CRAFT_TYPE_WEBSOCKET_CONNECTION, NULL);
	self->context = g_main_context_ref(context);
	self->ws = g_object_ref(ws);
	self->description = g_strdup(description != NULL ? description : "websocket");
	self->compress_threshold = compress_threshold;
	soup_websocket_connection_set_max_incoming_payload_size(ws, INCOMING_MESSAGE_MAX);
	soup_websocket_connection_set_keepalive_interval(ws, KEEPALIVE_SECONDS);
	/* the open socket's reference, dropped in on_closed */
	g_object_ref(self);
	g_signal_connect(ws, "message", G_CALLBACK(on_message), self);
	g_signal_connect(ws, "error", G_CALLBACK(on_error), self);
	g_signal_connect(ws, "closed", G_CALLBACK(on_closed), self);
	if (soup_websocket_connection_get_state(ws) == SOUP_WEBSOCKET_STATE_CLOSED)
		on_closed(ws, self);
	return CRAFT_CONNECTION(self);
}

/* ── connecting (the client) ─────────────────────────────────────────── */

/**
 * craft_websocket_address_is_url:
 * @address: what the player typed
 *
 * Returns: %TRUE when @address is a `ws://` or `wss://` URL (connected to
 *   with craft_websocket_connection_connect_async(), not over TCP)
 */
gboolean
craft_websocket_address_is_url(
	const gchar *address
){
	g_autofree gchar *lower = NULL;

	g_return_val_if_fail(address != NULL, FALSE);
	while (g_ascii_isspace(*address))
		address++;
	lower = g_ascii_strdown(address, 6);
	return g_str_has_prefix(lower, "ws://") || g_str_has_prefix(lower, "wss://");
}

typedef struct
{
	gchar        *url;          /* http(s) form of the ws(s) URL */
	gchar        *description;
	guint         timeout;
	gsize         compress_threshold;
	GTask        *task;         /* (owned) returns to the caller's context */
	GMainContext *context;      /* (owned) the connection's own context */
	GMainLoop    *loop;         /* (owned) */
	SoupSession  *session;      /* (owned) the thread's; only the handshake uses it */
} ConnectJob;

static void
connect_job_free(
	ConnectJob *job
){
	g_free(job->url);
	g_free(job->description);
	g_clear_object(&job->task);
	g_clear_object(&job->session);
	g_clear_pointer(&job->loop, g_main_loop_unref);
	g_clear_pointer(&job->context, g_main_context_unref);
	g_free(job);
}

/* on the connection's thread: the handshake finished */
static void
on_handshake(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ConnectJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(SoupWebsocketConnection) ws = NULL;
	CraftWebSocketConnection *conn;

	ws = soup_session_websocket_connect_finish(SOUP_SESSION(source), result, &error);
	if (ws == NULL)
	{
		g_task_return_error(job->task, g_steal_pointer(&error));
		g_main_loop_quit(job->loop);
		return;
	}
	conn = CRAFT_WEBSOCKET_CONNECTION(craft_websocket_connection_new_for_socket(ws, job->context, job->description,
	                                                                            job->compress_threshold));
	/* the thread's loop now runs until the socket closes */
	conn->loop = g_main_loop_ref(job->loop);
	g_task_return_pointer(job->task, conn, g_object_unref);
}

/*
 * connect_main:
 *
 * The connection's own thread: runs the handshake, then the socket, on a
 * private context until it closes (on_closed quits the loop, as does a
 * failed handshake).
 */
static gpointer
connect_main(
	gpointer data
){
	ConnectJob *job = data;
	g_autoptr(SoupMessage) msg = NULL;

	g_main_context_push_thread_default(job->context);
	job->session = soup_session_new_with_options("timeout", job->timeout, NULL);
	msg = soup_message_new(SOUP_METHOD_GET, job->url);
	if (msg == NULL)
	{
		g_task_return_new_error(job->task, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "\"%s\" is not a valid address",
		                        job->description);
	}
	else
	{
		soup_session_websocket_connect_async(job->session, msg, NULL, NULL, G_PRIORITY_DEFAULT,
		                                     g_task_get_cancellable(job->task), on_handshake, job);
		g_main_loop_run(job->loop);
	}
	g_main_context_pop_thread_default(job->context);
	connect_job_free(job);
	return NULL;
}

/**
 * craft_websocket_connection_connect_async:
 * @url: `ws://host[:port]/path` or `wss://host[:port]/path`
 * @timeout_seconds: the handshake's timeout; 0 for libsoup's
 * @compress_threshold: bodies at least this large are compressed
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called on the caller's thread-default context
 * @user_data: data for @callback
 *
 * Connects to a server's web listener, typically through an HTTPS
 * terminator (wss://).  The connection gets a thread of its own for the
 * socket, which ends when it closes.  `wss://` needs a TLS backend for
 * GIO (glib-networking).
 */
void
craft_websocket_connection_connect_async(
	const gchar         *url,
	guint                timeout_seconds,
	gsize                compress_threshold,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	ConnectJob *job;
	const gchar *rest;
	gboolean tls;
	GThread *thread;

	g_return_if_fail(url != NULL);

	job = g_new0(ConnectJob, 1);
	job->task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(job->task, craft_websocket_connection_connect_async);
	/* a socket that opened as the caller cancelled is still returned, so
	 * the caller closes it: dropped unseen it would stay open */
	g_task_set_check_cancellable(job->task, FALSE);
	while (g_ascii_isspace(*url))
		url++;
	job->description = g_strstrip(g_strdup(url));
	if (!craft_websocket_address_is_url(job->description))
	{
		g_task_return_new_error(job->task, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT,
		                        "\"%s\" is not a ws:// or wss:// address", job->description);
		connect_job_free(job);
		return;
	}
	/* libsoup takes the handshake's URL as http(s) */
	tls = g_ascii_tolower(job->description[2]) == 's';
	rest = job->description + (tls ? 6 : 5);
	job->url = g_strconcat(tls ? "https://" : "http://", rest, NULL);
	job->timeout = timeout_seconds;
	job->compress_threshold = compress_threshold;
	job->context = g_main_context_new();
	job->loop = g_main_loop_new(job->context, FALSE);
	thread = g_thread_new("craft-websocket", connect_main, job);
	g_thread_unref(thread);
}

/**
 * craft_websocket_connection_connect_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the connection
 */
CraftConnection *
craft_websocket_connection_connect_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}
