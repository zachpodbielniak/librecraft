/* craft-connection.c - a bidirectional packet channel between client and server
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "librecraft.h"

G_DEFINE_INTERFACE(CraftConnection, craft_connection, G_TYPE_OBJECT)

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
craft_connection_default_init(
	CraftConnectionInterface *iface
){
	reason_quark = g_quark_from_static_string("craft-connection-close-reason");

	/**
	 * CraftConnection::closed:
	 * @self: the connection
	 * @reason: why it closed
	 *
	 * Emitted once, from whichever thread noticed the close (a reader
	 * thread for sockets).  Handlers must be thread safe; most code polls
	 * craft_connection_is_closed() from its tick instead.
	 */
	signals[SIGNAL_CLOSED] =
		g_signal_new("closed", G_TYPE_FROM_INTERFACE(iface), G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

/**
 * craft_connection_send:
 * @self: a connection
 * @packet: the packet (referenced, not stolen)
 *
 * Queues @packet; never blocks.  Packets sent on a closed connection are
 * dropped.  Thread safe.
 */
void
craft_connection_send(
	CraftConnection *self,
	CraftPacket     *packet
){
	CraftConnectionInterface *iface;

	g_return_if_fail(CRAFT_IS_CONNECTION(self));
	g_return_if_fail(packet != NULL);

	iface = CRAFT_CONNECTION_GET_IFACE(self);
	g_return_if_fail(iface->send != NULL);
	iface->send(self, packet);
}

/**
 * craft_connection_receive:
 * @self: a connection
 * @timeout_us: microseconds to wait; 0 polls
 *
 * Returns: (transfer full) (nullable): the next packet, or %NULL when
 *   none arrived in time or the connection is closed and drained
 */
CraftPacket *
craft_connection_receive(
	CraftConnection *self,
	gint64        timeout_us
){
	CraftConnectionInterface *iface;

	g_return_val_if_fail(CRAFT_IS_CONNECTION(self), NULL);

	iface = CRAFT_CONNECTION_GET_IFACE(self);
	g_return_val_if_fail(iface->receive != NULL, NULL);
	return iface->receive(self, timeout_us);
}

/**
 * craft_connection_close:
 * @self: a connection
 * @reason: (nullable): why, sent to the peer as a disconnect when possible
 *
 * Idempotent and thread safe.
 */
void
craft_connection_close(
	CraftConnection *self,
	const gchar  *reason
){
	CraftConnectionInterface *iface;

	g_return_if_fail(CRAFT_IS_CONNECTION(self));

	iface = CRAFT_CONNECTION_GET_IFACE(self);
	g_return_if_fail(iface->close != NULL);
	iface->close(self, reason);
}

/**
 * craft_connection_is_closed:
 * @self: a connection
 *
 * Returns: %TRUE once either side closed it
 */
gboolean
craft_connection_is_closed(
	CraftConnection *self
){
	CraftConnectionInterface *iface;

	g_return_val_if_fail(CRAFT_IS_CONNECTION(self), TRUE);

	iface = CRAFT_CONNECTION_GET_IFACE(self);
	g_return_val_if_fail(iface->is_closed != NULL, TRUE);
	return iface->is_closed(self);
}

/**
 * craft_connection_get_peer_address:
 * @self: a connection
 *
 * The address of the other end, for decisions (the server's address
 * list): the remote IP of a TCP connection, the real client of a
 * WebSocket (through trusted proxies).
 *
 * Returns: (transfer none) (nullable): the address, or %NULL for an
 *   in-process connection (the single-player host)
 */
const gchar *
craft_connection_get_peer_address(
	CraftConnection *self
){
	CraftConnectionInterface *iface;

	g_return_val_if_fail(CRAFT_IS_CONNECTION(self), NULL);

	iface = CRAFT_CONNECTION_GET_IFACE(self);
	if (iface->get_peer_address == NULL)
		return NULL;
	return iface->get_peer_address(self);
}

/**
 * craft_connection_get_description:
 * @self: a connection
 *
 * Returns: (transfer none): who the peer is, for logs ("local",
 *   "[::1]:51234")
 */
const gchar *
craft_connection_get_description(
	CraftConnection *self
){
	CraftConnectionInterface *iface;

	g_return_val_if_fail(CRAFT_IS_CONNECTION(self), "?");

	iface = CRAFT_CONNECTION_GET_IFACE(self);
	if (iface->get_description == NULL)
		return G_OBJECT_TYPE_NAME(self);
	return iface->get_description(self);
}

/**
 * craft_connection_get_close_reason:
 * @self: a connection
 *
 * Returns: (transfer none) (nullable): the reason given when it closed;
 *   valid as long as @self
 */
const gchar *
craft_connection_get_close_reason(
	CraftConnection *self
){
	const gchar *reason;

	g_return_val_if_fail(CRAFT_IS_CONNECTION(self), NULL);
	G_LOCK(reason_lock);
	reason = g_object_get_qdata(G_OBJECT(self), reason_quark);
	G_UNLOCK(reason_lock);
	return reason;
}

/**
 * craft_connection_set_close_reason:
 * @self: a connection
 * @reason: (nullable): why it is closing
 *
 * For implementations: records the reason (the first one given stays, so
 * the text handed out lives as long as the connection) before it reports
 * itself closed, so that a thread seeing craft_connection_is_closed()
 * return %TRUE always finds a reason (craft_connection_emit_closed()
 * records it too, for implementations that close in one step).
 */
void
craft_connection_set_close_reason(
	CraftConnection *self,
	const gchar     *reason
){
	g_return_if_fail(CRAFT_IS_CONNECTION(self));

	G_LOCK(reason_lock);
	/* Fix: CWE-416 - the first reason stays: it was recorded again as ::closed
	 * went out, which freed the text another thread had just been given by
	 * craft_connection_get_close_reason() */
	if (g_object_get_qdata(G_OBJECT(self), reason_quark) == NULL)
		g_object_set_qdata_full(G_OBJECT(self), reason_quark,
		                        g_strdup(reason != NULL ? reason : "closed"), g_free);
	G_UNLOCK(reason_lock);
}

/**
 * craft_connection_emit_closed:
 * @self: a connection
 * @reason: (nullable): why
 *
 * For implementations: records the reason and emits ::closed.  Call once.
 */
void
craft_connection_emit_closed(
	CraftConnection *self,
	const gchar  *reason
){
	g_return_if_fail(CRAFT_IS_CONNECTION(self));

	craft_connection_set_close_reason(self, reason);
	g_signal_emit(self, signals[SIGNAL_CLOSED], 0, reason != NULL ? reason : "closed");
}
