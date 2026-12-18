/* lc-packet.h - protocol messages and their wire framing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A packet is a type and a GVariant body of that type's fixed signature.
 * On the wire it is framed as
 *
 *   u32 length (big-endian, bytes after this field)
 *   u16 type   (big-endian)
 *   u8  flags  (bit 0: the body is zlib-compressed)
 *   ...        the body's GVariant serialisation
 *
 * Bodies are parsed as untrusted data: a body that is not of its type's
 * signature, or not in normal form, is a protocol error.
 */

#ifndef LC_PACKET_H
#define LC_PACKET_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LC_PROTOCOL_VERSION:
 *
 * Bumped on every incompatible protocol change; a client and server with
 * different versions refuse each other at the handshake.
 */
#define LC_PROTOCOL_VERSION (1)

/**
 * LC_PACKET_HEADER_SIZE:
 *
 * Bytes before a packet's body: length, type and flags.
 */
#define LC_PACKET_HEADER_SIZE (7)

/**
 * LC_PACKET_MAX_SIZE:
 *
 * The largest frame accepted (after the length field), compressed or not.
 */
#define LC_PACKET_MAX_SIZE (4 * 1024 * 1024)

/**
 * LcPacketType:
 * @LC_PACKET_HELLO: client → server `(uss)`: protocol version, player name, client version
 * @LC_PACKET_WELCOME: server → client `a{sv}`: the session (player-id u, blocks as,
 *   min-y i, max-y i, border i, spawn (ddd), gamemode s, motd s,
 *   view-distance u, crispy-computers b)
 * @LC_PACKET_DISCONNECT: either way `(s)`: the reason
 * @LC_PACKET_KEEPALIVE: either way `(t)`: a timestamp echoed back
 * @LC_PACKET_CHUNK: server → client `(iiiay)`: chunk x, y, z and its libregnum
 *   chunk bytes (LVCK)
 * @LC_PACKET_CHUNK_UNLOAD: server → client `(iii)`: forget a chunk
 * @LC_PACKET_BLOCK_CHANGE: server → client `(iiiq)`: x, y, z, block id
 * @LC_PACKET_MOVE: client → server `(dddddb)`: feet x, y, z, yaw, pitch, on ground
 * @LC_PACKET_TELEPORT: server → client `(ddddd)`: x, y, z, yaw, pitch the client must adopt
 * @LC_PACKET_DIG: client → server `(iii)`: break the block
 * @LC_PACKET_PLACE: client → server `(iiiq)`: place block id at x, y, z
 * @LC_PACKET_PLAYER_ADD: server → client `(usddddd)`: id, name, x, y, z, yaw, pitch
 * @LC_PACKET_PLAYER_MOVE: server → client `(uddddd)`: id, x, y, z, yaw, pitch
 * @LC_PACKET_PLAYER_REMOVE: server → client `(u)`: id
 * @LC_PACKET_CHAT: either way `(s)`: a message (client: what it typed;
 *   server: the line to show)
 * @LC_PACKET_GAME_MODE: server → client `(s)`: the player's new game mode
 * @LC_PACKET_TIME: server → client `(t)`: world time in ticks
 *
 * Every packet type.  Numbers are part of the protocol: only append.
 */
typedef enum
{
	LC_PACKET_HELLO = 1,
	LC_PACKET_WELCOME,
	LC_PACKET_DISCONNECT,
	LC_PACKET_KEEPALIVE,
	LC_PACKET_CHUNK,
	LC_PACKET_CHUNK_UNLOAD,
	LC_PACKET_BLOCK_CHANGE,
	LC_PACKET_MOVE,
	LC_PACKET_TELEPORT,
	LC_PACKET_DIG,
	LC_PACKET_PLACE,
	LC_PACKET_PLAYER_ADD,
	LC_PACKET_PLAYER_MOVE,
	LC_PACKET_PLAYER_REMOVE,
	LC_PACKET_CHAT,
	LC_PACKET_GAME_MODE,
	LC_PACKET_TIME,
	LC_PACKET_TYPE_LAST
} LcPacketType;

GType
lc_packet_type_get_type(void) G_GNUC_CONST;
#define LC_TYPE_PACKET_TYPE (lc_packet_type_get_type())

const gchar *
lc_packet_type_get_signature(
	LcPacketType type
);

/**
 * LcPacket:
 *
 * An immutable, reference-counted message.  Safe to share between
 * threads: send the same packet to many connections.
 */
typedef struct _LcPacket LcPacket;

GType
lc_packet_get_type(void) G_GNUC_CONST;
#define LC_TYPE_PACKET (lc_packet_get_type())

LcPacket *
lc_packet_new(
	LcPacketType  type,
	GVariant     *body
);

LcPacket *
lc_packet_new_printf(
	LcPacketType  type,
	const gchar  *format,
	...
);

LcPacket *
lc_packet_ref(
	LcPacket *packet
);

void
lc_packet_unref(
	LcPacket *packet
);

LcPacketType
lc_packet_get_packet_type(
	LcPacket *packet
);

GVariant *
lc_packet_get_body(
	LcPacket *packet
);

GBytes *
lc_packet_encode(
	LcPacket *packet,
	gsize     compress_threshold
);

LcPacket *
lc_packet_decode(
	const guint8  *frame,
	gsize          length,
	GError       **error
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcPacket, lc_packet_unref)

G_END_DECLS

#endif /* LC_PACKET_H */
