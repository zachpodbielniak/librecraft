/* lc-local-connection.c - an in-process connection pair for single-player
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two LcLocalConnection objects share one Link: each end's send pushes
 * (a reference to) the packet onto the other end's queue, so a packet
 * crosses from the client's thread to the integrated server's without
 * being serialised.  Closing either end closes both.
 */

#include "librecraft.h"

typedef struct
{
	gint         ref_count;
	GMutex       lock;
	gboolean     closed;     /* guarded by lock */
	gchar       *reason;     /* guarded by lock */
	GAsyncQueue *queues[2];  /* (owned) element-type LcPacket: inbound per end */
} Link;

struct _LcLocalConnection
{
	GObject  parent_instance;

	Link    *link;  /* (owned) */
	guint    side;  /* 0: client end, 1: server end */
	gboolean emitted;
};

static void lc_local_connection_iface_init(LcConnectionInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LcLocalConnection, lc_local_connection, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(LC_TYPE_CONNECTION, lc_local_connection_iface_init))

static Link *
link_new(void)
{
	Link *link;

	link = g_new0(Link, 1);
	link->ref_count = 1;
	g_mutex_init(&link->lock);
	link->queues[0] = g_async_queue_new_full((GDestroyNotify)lc_packet_unref);
	link->queues[1] = g_async_queue_new_full((GDestroyNotify)lc_packet_unref);
	return link;
}

static void
link_unref(
	Link *link
){
	if (!g_atomic_int_dec_and_test(&link->ref_count))
		return;
	g_async_queue_unref(link->queues[0]);
	g_async_queue_unref(link->queues[1]);
	g_free(link->reason);
	g_mutex_clear(&link->lock);
	g_free(link);
}

static void
lc_local_connection_send(
	LcConnection *conn,
	LcPacket     *packet
){
	LcLocalConnection *self = LC_LOCAL_CONNECTION(conn);
	gboolean closed;

	g_mutex_lock(&self->link->lock);
	closed = self->link->closed;
	g_mutex_unlock(&self->link->lock);
	if (closed)
		return;
	g_async_queue_push(self->link->queues[1 - self->side], lc_packet_ref(packet));
}

static LcPacket *
lc_local_connection_receive(
	LcConnection *conn,
	gint64        timeout_us
){
	LcLocalConnection *self = LC_LOCAL_CONNECTION(conn);
	GAsyncQueue *queue = self->link->queues[self->side];

	/* what was sent before a close is still delivered */
	if (timeout_us <= 0)
		return g_async_queue_try_pop(queue);
	return g_async_queue_timeout_pop(queue, (guint64)timeout_us);
}

static void
lc_local_connection_close(
	LcConnection *conn,
	const gchar  *reason
){
	LcLocalConnection *self = LC_LOCAL_CONNECTION(conn);
	gboolean first;

	g_mutex_lock(&self->link->lock);
	first = !self->link->closed;
	if (first)
	{
		self->link->closed = TRUE;
		self->link->reason = g_strdup(reason != NULL ? reason : "closed");
	}
	g_mutex_unlock(&self->link->lock);

	/* tell the peer why, through its queue, before it sees the close */
	if (first)
	{
		g_async_queue_push(self->link->queues[1 - self->side],
		                   lc_packet_new_printf(LC_PACKET_DISCONNECT, "(s)",
		                                        reason != NULL ? reason : "closed"));
	}
	if (!self->emitted)
	{
		self->emitted = TRUE;
		lc_connection_emit_closed(conn, reason);
	}
}

static gboolean
lc_local_connection_is_closed(
	LcConnection *conn
){
	LcLocalConnection *self = LC_LOCAL_CONNECTION(conn);
	gboolean closed;

	g_mutex_lock(&self->link->lock);
	closed = self->link->closed;
	g_mutex_unlock(&self->link->lock);
	return closed;
}

static const gchar *
lc_local_connection_get_description(
	LcConnection *conn
){
	return LC_LOCAL_CONNECTION(conn)->side == 0 ? "local (client end)" : "local";
}

static void
lc_local_connection_iface_init(
	LcConnectionInterface *iface
){
	iface->send = lc_local_connection_send;
	iface->receive = lc_local_connection_receive;
	iface->close = lc_local_connection_close;
	iface->is_closed = lc_local_connection_is_closed;
	iface->get_description = lc_local_connection_get_description;
}

static void
lc_local_connection_finalize(
	GObject *object
){
	LcLocalConnection *self = LC_LOCAL_CONNECTION(object);

	g_clear_pointer(&self->link, link_unref);
	G_OBJECT_CLASS(lc_local_connection_parent_class)->finalize(object);
}

static void
lc_local_connection_class_init(
	LcLocalConnectionClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lc_local_connection_finalize;
}

static void
lc_local_connection_init(
	LcLocalConnection *self
){
	(void)self;
}

/**
 * lc_local_connection_new_pair:
 * @client_end: (out) (transfer full): the end the client uses
 * @server_end: (out) (transfer full): the end the server uses
 *
 * Two connected ends: what one sends, the other receives.
 */
void
lc_local_connection_new_pair(
	LcConnection **client_end,
	LcConnection **server_end
){
	LcLocalConnection *a;
	LcLocalConnection *b;
	Link *link;

	g_return_if_fail(client_end != NULL && server_end != NULL);

	link = link_new();
	a = g_object_new(LC_TYPE_LOCAL_CONNECTION, NULL);
	b = g_object_new(LC_TYPE_LOCAL_CONNECTION, NULL);
	a->link = link;
	a->side = 0;
	g_atomic_int_inc(&link->ref_count);
	b->link = link;
	b->side = 1;
	*client_end = LC_CONNECTION(a);
	*server_end = LC_CONNECTION(b);
}
