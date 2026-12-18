/* lc-socket-connection.c - a connection over a GIO stream (TCP, optionally TLS)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Each connection runs two threads: a reader that blocks on the stream,
 * decodes frames and queues packets for the simulation, and a writer that
 * drains the outbound queue.  The simulation therefore never blocks on the
 * network in either direction.  Closing cancels the reader's blocking read
 * and wakes the writer with a sentinel, after it has flushed a disconnect
 * packet telling the peer why.
 */

#include "librecraft.h"

#include <string.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

/* a distinct pointer that tells the writer to stop */
static LcPacket *const STOP_WRITER = (LcPacket *)&STOP_WRITER;

struct _LcSocketConnection
{
	GObject       parent_instance;

	GIOStream    *stream;       /* (owned) */
	gchar        *description;  /* (owned) */
	gsize         compress_threshold;

	GAsyncQueue  *inbound;      /* (owned) element-type LcPacket */
	GAsyncQueue  *outbound;     /* (owned) element-type LcPacket, or STOP_WRITER */
	GCancellable *cancellable;  /* (owned) cancels the reader */
	GThread      *reader;       /* (owned) */
	GThread      *writer;       /* (owned) */

	gint          closed;       /* atomic: 0 open, 1 closed */
};

static void lc_socket_connection_iface_init(LcConnectionInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LcSocketConnection, lc_socket_connection, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(LC_TYPE_CONNECTION, lc_socket_connection_iface_init))

/*
 * mark_closed:
 *
 * The one place the connection becomes closed: records the reason, wakes
 * both threads and emits ::closed.  Returns FALSE if it was already closed.
 */
static gboolean
mark_closed(
	LcSocketConnection *self,
	const gchar        *reason
){
	if (!g_atomic_int_compare_and_exchange(&self->closed, 0, 1))
		return FALSE;
	g_cancellable_cancel(self->cancellable);
	g_async_queue_push(self->outbound, STOP_WRITER);
	lc_connection_emit_closed(LC_CONNECTION(self), reason);
	return TRUE;
}

/* ── the reader thread ───────────────────────────────────────────────── */

static gpointer
reader_main(
	gpointer data
){
	LcSocketConnection *self = data;
	GInputStream *in = g_io_stream_get_input_stream(self->stream);
	g_autofree gchar *why = NULL;

	for (;;)
	{
		guint8 header[4];
		guint32 length;
		g_autofree guint8 *frame = NULL;
		gsize got;
		g_autoptr(GError) error = NULL;
		LcPacket *packet;

		/* the length, then exactly that many bytes */
		if (!g_input_stream_read_all(in, header, sizeof(header), &got, self->cancellable, &error) ||
		    got != sizeof(header))
		{
			why = g_strdup(error != NULL ? error->message : "connection closed by peer");
			break;
		}
		length = ((guint32)header[0] << 24) | ((guint32)header[1] << 16) |
		         ((guint32)header[2] << 8) | header[3];
		if (length < 3 || length > LC_PACKET_MAX_SIZE)
		{
			why = g_strdup_printf("protocol error: frame of %u bytes", length);
			break;
		}
		frame = g_malloc(length);
		if (!g_input_stream_read_all(in, frame, length, &got, self->cancellable, &error) || got != length)
		{
			why = g_strdup(error != NULL ? error->message : "connection closed by peer");
			break;
		}
		packet = lc_packet_decode(frame, length, &error);
		if (packet == NULL)
		{
			why = g_strdup_printf("protocol error: %s", error->message);
			break;
		}
		/*
		 * Look at the packet before queueing it: once pushed, the
		 * receiving thread owns it and may free it at any moment.
		 */
		if (lc_packet_get_packet_type(packet) == LC_PACKET_DISCONNECT)
		{
			const gchar *reason = NULL;

			g_variant_get(lc_packet_get_body(packet), "(&s)", &reason);
			why = g_strdup(reason);
			g_async_queue_push(self->inbound, packet);
			break;
		}
		g_async_queue_push(self->inbound, packet);
	}
	mark_closed(self, why);
	g_object_unref(self);
	return NULL;
}

/* ── the writer thread ───────────────────────────────────────────────── */

static gpointer
writer_main(
	gpointer data
){
	LcSocketConnection *self = data;
	GOutputStream *out = g_io_stream_get_output_stream(self->stream);

	for (;;)
	{
		LcPacket *packet;
		g_autoptr(GBytes) frame = NULL;
		g_autoptr(GError) error = NULL;
		gsize len;
		gconstpointer bytes;

		packet = g_async_queue_pop(self->outbound);
		if (packet == STOP_WRITER)
			break;
		frame = lc_packet_encode(packet, self->compress_threshold);
		lc_packet_unref(packet);
		bytes = g_bytes_get_data(frame, &len);
		/* never cancelled: a final disconnect must still go out */
		if (!g_output_stream_write_all(out, bytes, len, NULL, NULL, &error))
		{
			mark_closed(self, error->message);
			break;
		}
	}

	/* flush whatever was queued before the stop, then end the stream */
	for (;;)
	{
		LcPacket *rest = g_async_queue_try_pop(self->outbound);

		if (rest == NULL)
			break;
		if (rest != STOP_WRITER)
		{
			g_autoptr(GBytes) frame = lc_packet_encode(rest, self->compress_threshold);
			gsize len;
			gconstpointer bytes = g_bytes_get_data(frame, &len);

			g_output_stream_write_all(out, bytes, len, NULL, NULL, NULL);
			lc_packet_unref(rest);
		}
	}
	g_output_stream_flush(out, NULL, NULL);
	g_io_stream_close(self->stream, NULL, NULL);
	g_object_unref(self);
	return NULL;
}

/* ── LcConnection ────────────────────────────────────────────────────── */

static void
lc_socket_connection_send(
	LcConnection *conn,
	LcPacket     *packet
){
	LcSocketConnection *self = LC_SOCKET_CONNECTION(conn);

	if (g_atomic_int_get(&self->closed))
		return;
	g_async_queue_push(self->outbound, lc_packet_ref(packet));
}

static LcPacket *
lc_socket_connection_receive(
	LcConnection *conn,
	gint64        timeout_us
){
	LcSocketConnection *self = LC_SOCKET_CONNECTION(conn);

	if (timeout_us <= 0)
		return g_async_queue_try_pop(self->inbound);
	return g_async_queue_timeout_pop(self->inbound, (guint64)timeout_us);
}

static void
lc_socket_connection_close(
	LcConnection *conn,
	const gchar  *reason
){
	LcSocketConnection *self = LC_SOCKET_CONNECTION(conn);

	if (g_atomic_int_get(&self->closed))
		return;
	/* queued ahead of the stop marker, so the writer sends it */
	g_async_queue_push(self->outbound,
	                   lc_packet_new_printf(LC_PACKET_DISCONNECT, "(s)", reason != NULL ? reason : "closed"));
	mark_closed(self, reason);
}

static gboolean
lc_socket_connection_is_closed(
	LcConnection *conn
){
	return g_atomic_int_get(&LC_SOCKET_CONNECTION(conn)->closed) != 0;
}

static const gchar *
lc_socket_connection_get_description(
	LcConnection *conn
){
	return LC_SOCKET_CONNECTION(conn)->description;
}

static void
lc_socket_connection_iface_init(
	LcConnectionInterface *iface
){
	iface->send = lc_socket_connection_send;
	iface->receive = lc_socket_connection_receive;
	iface->close = lc_socket_connection_close;
	iface->is_closed = lc_socket_connection_is_closed;
	iface->get_description = lc_socket_connection_get_description;
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
lc_socket_connection_dispose(
	GObject *object
){
	LcSocketConnection *self = LC_SOCKET_CONNECTION(object);

	/*
	 * The threads hold their own references, so by the time the last one
	 * goes they have finished: joining here only reaps them.
	 */
	if (self->reader != NULL && g_thread_self() != self->reader)
		g_thread_join(g_steal_pointer(&self->reader));
	if (self->writer != NULL && g_thread_self() != self->writer)
		g_thread_join(g_steal_pointer(&self->writer));
	G_OBJECT_CLASS(lc_socket_connection_parent_class)->dispose(object);
}

static void
lc_socket_connection_finalize(
	GObject *object
){
	LcSocketConnection *self = LC_SOCKET_CONNECTION(object);

	/* a thread finishing as the last holder cannot join itself */
	if (self->reader != NULL)
		g_thread_unref(self->reader);
	if (self->writer != NULL)
		g_thread_unref(self->writer);
	g_clear_object(&self->stream);
	g_clear_object(&self->cancellable);
	g_clear_pointer(&self->description, g_free);
	g_clear_pointer(&self->inbound, g_async_queue_unref);
	if (self->outbound != NULL)
	{
		LcPacket *p;

		while ((p = g_async_queue_try_pop(self->outbound)) != NULL)
		{
			if (p != STOP_WRITER)
				lc_packet_unref(p);
		}
		g_async_queue_unref(self->outbound);
	}
	G_OBJECT_CLASS(lc_socket_connection_parent_class)->finalize(object);
}

static void
lc_socket_connection_class_init(
	LcSocketConnectionClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lc_socket_connection_dispose;
	object_class->finalize = lc_socket_connection_finalize;
}

static void
lc_socket_connection_init(
	LcSocketConnection *self
){
	self->inbound = g_async_queue_new_full((GDestroyNotify)lc_packet_unref);
	self->outbound = g_async_queue_new();
	self->cancellable = g_cancellable_new();
}

/**
 * lc_socket_connection_new:
 * @stream: (transfer none): a connected stream (a #GSocketConnection or a
 *   #GTlsConnection)
 * @description: (nullable): the peer, for logs
 * @compress_threshold: compress bodies of at least this many bytes
 *
 * Starts the reader and writer threads at once.
 *
 * Returns: (transfer full): the connection
 */
LcConnection *
lc_socket_connection_new(
	GIOStream   *stream,
	const gchar *description,
	gsize        compress_threshold
){
	LcSocketConnection *self;

	g_return_val_if_fail(G_IS_IO_STREAM(stream), NULL);

	self = g_object_new(LC_TYPE_SOCKET_CONNECTION, NULL);
	self->stream = g_object_ref(stream);
	self->description = g_strdup(description != NULL ? description : "remote");
	self->compress_threshold = compress_threshold;
	if (G_IS_SOCKET_CONNECTION(stream))
	{
		GSocket *sock = g_socket_connection_get_socket(G_SOCKET_CONNECTION(stream));

		/* small packets (moves, block changes) must not wait for Nagle */
		g_socket_set_option(sock, IPPROTO_TCP, TCP_NODELAY, 1, NULL);
	}
	self->reader = g_thread_new("lc-net-read", reader_main, g_object_ref(self));
	self->writer = g_thread_new("lc-net-write", writer_main, g_object_ref(self));
	return LC_CONNECTION(self);
}
