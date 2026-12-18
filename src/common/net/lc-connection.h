/* lc-connection.h - a bidirectional packet channel between client and server
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_CONNECTION_H
#define LC_CONNECTION_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "lc-packet.h"

G_BEGIN_DECLS

#define LC_TYPE_CONNECTION (lc_connection_get_type())
G_DECLARE_INTERFACE(LcConnection, lc_connection, LC, CONNECTION, GObject)

/**
 * LcConnectionInterface:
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
struct _LcConnectionInterface
{
	GTypeInterface parent_iface;

	void          (*send)            (LcConnection *self,
	                                  LcPacket     *packet);
	LcPacket *    (*receive)         (LcConnection *self,
	                                  gint64        timeout_us);
	void          (*close)           (LcConnection *self,
	                                  const gchar  *reason);
	gboolean      (*is_closed)       (LcConnection *self);
	const gchar * (*get_description) (LcConnection *self);

	/*< private >*/
	gpointer _reserved[8];
};

void
lc_connection_send(
	LcConnection *self,
	LcPacket     *packet
);

LcPacket *
lc_connection_receive(
	LcConnection *self,
	gint64        timeout_us
);

void
lc_connection_close(
	LcConnection *self,
	const gchar  *reason
);

gboolean
lc_connection_is_closed(
	LcConnection *self
);

const gchar *
lc_connection_get_description(
	LcConnection *self
);

const gchar *
lc_connection_get_close_reason(
	LcConnection *self
);

void
lc_connection_emit_closed(
	LcConnection *self,
	const gchar  *reason
);

G_END_DECLS

#endif /* LC_CONNECTION_H */
