/* craft-connection.h - a bidirectional packet channel between client and server
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_CONNECTION_H
#define CRAFT_CONNECTION_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-packet.h"

G_BEGIN_DECLS

#define CRAFT_TYPE_CONNECTION (craft_connection_get_type())
G_DECLARE_INTERFACE(CraftConnection, craft_connection, CRAFT, CONNECTION, GObject)

/**
 * CraftConnectionInterface:
 * @parent_iface: the parent interface
 * @send: queue @packet for the peer; never blocks; thread safe
 * @receive: the next packet from the peer, waiting up to @timeout_us
 *   microseconds (0: do not wait); %NULL when none arrived or when closed
 * @close: shut the connection down; idempotent; thread safe
 * @is_closed: whether the connection is closed (by either side)
 * @get_description: a human description of the peer, for logs
 *
 * The transport every client/server exchange goes through.  The
 * dedicated server and remote clients use a socket; single-player uses an
 * in-process pair.  Sending and receiving may happen on different
 * threads, and the simulation never waits on the network: it drains what
 * arrived at the start of each tick.
 */
struct _CraftConnectionInterface
{
	GTypeInterface parent_iface;

	void          (*send)            (CraftConnection *self,
	                                  CraftPacket     *packet);
	CraftPacket *    (*receive)         (CraftConnection *self,
	                                  gint64        timeout_us);
	void          (*close)           (CraftConnection *self,
	                                  const gchar  *reason);
	gboolean      (*is_closed)       (CraftConnection *self);
	const gchar * (*get_description) (CraftConnection *self);
	const gchar * (*get_peer_address) (CraftConnection *self);

	/*< private >*/
	gpointer _reserved[7];
};

void
craft_connection_send(
	CraftConnection *self,
	CraftPacket     *packet
);

CraftPacket *
craft_connection_receive(
	CraftConnection *self,
	gint64        timeout_us
);

void
craft_connection_close(
	CraftConnection *self,
	const gchar  *reason
);

gboolean
craft_connection_is_closed(
	CraftConnection *self
);

const gchar *
craft_connection_get_peer_address(
	CraftConnection *self
);

const gchar *
craft_connection_get_description(
	CraftConnection *self
);

const gchar *
craft_connection_get_close_reason(
	CraftConnection *self
);

void
craft_connection_set_close_reason(
	CraftConnection *self,
	const gchar     *reason
);

void
craft_connection_emit_closed(
	CraftConnection *self,
	const gchar  *reason
);

G_END_DECLS

#endif /* CRAFT_CONNECTION_H */
