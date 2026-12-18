/* craft-local-connection.c - an in-process connection pair for single-player
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two CraftLocalConnection objects share one Link: each end's send pushes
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
	GAsyncQueue *queues[2];  /* (owned) element-type CraftPacket: inbound per end */
} Link;

struct _CraftLocalConnection
{
	GObject  parent_instance;

	Link    *link;  /* (owned) */
	guint    side;  /* 0: client end, 1: server end */
	gboolean emitted;
};

static void craft_local_connection_iface_init(CraftConnectionInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftLocalConnection, craft_local_connection, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(CRAFT_TYPE_CONNECTION, craft_local_connection_iface_init))

static Link *
link_new(void)
{
	Link *link;

	link = g_new0(Link, 1);
	link->ref_count = 1;
	g_mutex_init(&link->lock);
	link->queues[0] = g_async_queue_new_full((GDestroyNotify)craft_packet_unref);
	link->queues[1] = g_async_queue_new_full((GDestroyNotify)craft_packet_unref);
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
craft_local_connection_send(
	CraftConnection *conn,
	CraftPacket     *packet
){
	CraftLocalConnection *self = CRAFT_LOCAL_CONNECTION(conn);
	gboolean closed;

	g_mutex_lock(&self->link->lock);
	closed = self->link->closed;
	g_mutex_unlock(&self->link->lock);
	if (closed)
		return;
	g_async_queue_push(self->link->queues[1 - self->side], craft_packet_ref(packet));
}

static CraftPacket *
craft_local_connection_receive(
	CraftConnection *conn,
	gint64        timeout_us
){
	CraftLocalConnection *self = CRAFT_LOCAL_CONNECTION(conn);
	GAsyncQueue *queue = self->link->queues[self->side];

	/* what was sent before a close is still delivered */
	if (timeout_us <= 0)
		return g_async_queue_try_pop(queue);
	return g_async_queue_timeout_pop(queue, (guint64)timeout_us);
}

static void
craft_local_connection_close(
	CraftConnection *conn,
	const gchar  *reason
){
	CraftLocalConnection *self = CRAFT_LOCAL_CONNECTION(conn);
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
		                   craft_packet_new_printf(CRAFT_PACKET_DISCONNECT, "(s)",
		                                        reason != NULL ? reason : "closed"));
	}
	if (!self->emitted)
	{
		self->emitted = TRUE;
		craft_connection_emit_closed(conn, reason);
	}
}

static gboolean
craft_local_connection_is_closed(
	CraftConnection *conn
){
	CraftLocalConnection *self = CRAFT_LOCAL_CONNECTION(conn);
	gboolean closed;

	g_mutex_lock(&self->link->lock);
	closed = self->link->closed;
	g_mutex_unlock(&self->link->lock);
	return closed;
}

static const gchar *
craft_local_connection_get_description(
	CraftConnection *conn
){
	return CRAFT_LOCAL_CONNECTION(conn)->side == 0 ? "local (client end)" : "local";
}

static void
craft_local_connection_iface_init(
	CraftConnectionInterface *iface
){
	iface->send = craft_local_connection_send;
	iface->receive = craft_local_connection_receive;
	iface->close = craft_local_connection_close;
	iface->is_closed = craft_local_connection_is_closed;
	iface->get_description = craft_local_connection_get_description;
}

static void
craft_local_connection_finalize(
	GObject *object
){
	CraftLocalConnection *self = CRAFT_LOCAL_CONNECTION(object);

	g_clear_pointer(&self->link, link_unref);
	G_OBJECT_CLASS(craft_local_connection_parent_class)->finalize(object);
}

static void
craft_local_connection_class_init(
	CraftLocalConnectionClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_local_connection_finalize;
}

static void
craft_local_connection_init(
	CraftLocalConnection *self
){
	(void)self;
}

/**
 * craft_local_connection_new_pair:
 * @client_end: (out) (transfer full): the end the client uses
 * @server_end: (out) (transfer full): the end the server uses
 *
 * Two connected ends: what one sends, the other receives.
 */
void
craft_local_connection_new_pair(
	CraftConnection **client_end,
	CraftConnection **server_end
){
	CraftLocalConnection *a;
	CraftLocalConnection *b;
	Link *link;

	g_return_if_fail(client_end != NULL && server_end != NULL);

	link = link_new();
	a = g_object_new(CRAFT_TYPE_LOCAL_CONNECTION, NULL);
	b = g_object_new(CRAFT_TYPE_LOCAL_CONNECTION, NULL);
	a->link = link;
	a->side = 0;
	g_atomic_int_inc(&link->ref_count);
	b->link = link;
	b->side = 1;
	*client_end = CRAFT_CONNECTION(a);
	*server_end = CRAFT_CONNECTION(b);
}
