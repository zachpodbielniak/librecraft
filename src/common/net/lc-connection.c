/* lc-connection.c - a bidirectional packet channel between client and server
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "librecraft.h"

G_DEFINE_INTERFACE(LcConnection, lc_connection, G_TYPE_OBJECT)

enum
{
	SIGNAL_CLOSED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* the close reason is kept on the instance, guarded for any thread */
static GQuark reason_quark;
G_LOCK_DEFINE_STATIC(reason_lock);

static void
lc_connection_default_init(
	LcConnectionInterface *iface
){
	reason_quark = g_quark_from_static_string("lc-connection-close-reason");

	/**
	 * LcConnection::closed:
	 * @self: the connection
	 * @reason: why it closed
	 *
	 * Emitted once, from whichever thread noticed the close (a reader
	 * thread for sockets).  Handlers must be thread safe; most code polls
	 * lc_connection_is_closed() from its tick instead.
	 */
	signals[SIGNAL_CLOSED] =
		g_signal_new("closed", G_TYPE_FROM_INTERFACE(iface), G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

/**
 * lc_connection_send:
 * @self: a connection
 * @packet: the packet (referenced, not stolen)
 *
 * Queues @packet; never blocks.  Packets sent on a closed connection are
 * dropped.  Thread safe.
 */
void
lc_connection_send(
	LcConnection *self,
	LcPacket     *packet
){
	LcConnectionInterface *iface;

	g_return_if_fail(LC_IS_CONNECTION(self));
	g_return_if_fail(packet != NULL);

	iface = LC_CONNECTION_GET_IFACE(self);
	g_return_if_fail(iface->send != NULL);
	iface->send(self, packet);
}

/**
 * lc_connection_receive:
 * @self: a connection
 * @timeout_us: microseconds to wait; 0 polls
 *
 * Returns: (transfer full) (nullable): the next packet, or %NULL when
 *   none arrived in time or the connection is closed and drained
 */
LcPacket *
lc_connection_receive(
	LcConnection *self,
	gint64        timeout_us
){
	LcConnectionInterface *iface;

	g_return_val_if_fail(LC_IS_CONNECTION(self), NULL);

	iface = LC_CONNECTION_GET_IFACE(self);
	g_return_val_if_fail(iface->receive != NULL, NULL);
	return iface->receive(self, timeout_us);
}

/**
 * lc_connection_close:
 * @self: a connection
 * @reason: (nullable): why, sent to the peer as a disconnect when possible
 *
 * Idempotent and thread safe.
 */
void
lc_connection_close(
	LcConnection *self,
	const gchar  *reason
){
	LcConnectionInterface *iface;

	g_return_if_fail(LC_IS_CONNECTION(self));

	iface = LC_CONNECTION_GET_IFACE(self);
	g_return_if_fail(iface->close != NULL);
	iface->close(self, reason);
}

/**
 * lc_connection_is_closed:
 * @self: a connection
 *
 * Returns: %TRUE once either side closed it
 */
gboolean
lc_connection_is_closed(
	LcConnection *self
){
	LcConnectionInterface *iface;

	g_return_val_if_fail(LC_IS_CONNECTION(self), TRUE);

	iface = LC_CONNECTION_GET_IFACE(self);
	g_return_val_if_fail(iface->is_closed != NULL, TRUE);
	return iface->is_closed(self);
}

/**
 * lc_connection_get_description:
 * @self: a connection
 *
 * Returns: (transfer none): who the peer is, for logs ("local",
 *   "[::1]:51234")
 */
const gchar *
lc_connection_get_description(
	LcConnection *self
){
	LcConnectionInterface *iface;

	g_return_val_if_fail(LC_IS_CONNECTION(self), "?");

	iface = LC_CONNECTION_GET_IFACE(self);
	if (iface->get_description == NULL)
		return G_OBJECT_TYPE_NAME(self);
	return iface->get_description(self);
}

/**
 * lc_connection_get_close_reason:
 * @self: a connection
 *
 * Returns: (transfer none) (nullable): the reason given when it closed
 */
const gchar *
lc_connection_get_close_reason(
	LcConnection *self
){
	const gchar *reason;

	g_return_val_if_fail(LC_IS_CONNECTION(self), NULL);
	G_LOCK(reason_lock);
	reason = g_object_get_qdata(G_OBJECT(self), reason_quark);
	G_UNLOCK(reason_lock);
	return reason;
}

/**
 * lc_connection_emit_closed:
 * @self: a connection
 * @reason: (nullable): why
 *
 * For implementations: records the reason and emits ::closed.  Call once.
 */
void
lc_connection_emit_closed(
	LcConnection *self,
	const gchar  *reason
){
	g_return_if_fail(LC_IS_CONNECTION(self));

	G_LOCK(reason_lock);
	g_object_set_qdata_full(G_OBJECT(self), reason_quark,
	                        g_strdup(reason != NULL ? reason : "closed"), g_free);
	G_UNLOCK(reason_lock);
	g_signal_emit(self, signals[SIGNAL_CLOSED], 0, reason != NULL ? reason : "closed");
}
