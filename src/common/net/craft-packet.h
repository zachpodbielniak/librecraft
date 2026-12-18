/* craft-packet.h - protocol messages and their wire framing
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

#ifndef CRAFT_PACKET_H
#define CRAFT_PACKET_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CRAFT_PROTOCOL_VERSION:
 *
 * Bumped on every incompatible protocol change; a client and server with
 * different versions refuse each other at the handshake.
 */
#define CRAFT_PROTOCOL_VERSION (1)

/**
 * CRAFT_PACKET_HEADER_SIZE:
 *
 * Bytes before a packet's body: length, type and flags.
 */
#define CRAFT_PACKET_HEADER_SIZE (7)

/**
 * CRAFT_PACKET_MAX_SIZE:
 *
 * The largest frame accepted (after the length field), compressed or not.
 */
#define CRAFT_PACKET_MAX_SIZE (4 * 1024 * 1024)

/**
 * CraftPacketType:
 * @CRAFT_PACKET_HELLO: client → server `(uss)`: protocol version, player name, client version
 * @CRAFT_PACKET_WELCOME: server → client `a{sv}`: the session (player-id u, blocks as,
 *   min-y i, max-y i, border i, spawn (ddd), gamemode s, motd s,
 *   view-distance u, crispy-computers b)
 * @CRAFT_PACKET_DISCONNECT: either way `(s)`: the reason
 * @CRAFT_PACKET_KEEPALIVE: either way `(t)`: a timestamp echoed back
 * @CRAFT_PACKET_CHUNK: server → client `(iiiay)`: chunk x, y, z and its libregnum
 *   chunk bytes (LVCK)
 * @CRAFT_PACKET_CHUNK_UNLOAD: server → client `(iii)`: forget a chunk
 * @CRAFT_PACKET_BLOCK_CHANGE: server → client `(iiiq)`: x, y, z, block id
 * @CRAFT_PACKET_MOVE: client → server `(dddddb)`: feet x, y, z, yaw, pitch, on ground
 * @CRAFT_PACKET_TELEPORT: server → client `(ddddd)`: x, y, z, yaw, pitch the client must adopt
 * @CRAFT_PACKET_DIG: client → server `(iii)`: break the block
 * @CRAFT_PACKET_PLACE: client → server `(iiiq)`: place block id at x, y, z
 * @CRAFT_PACKET_PLAYER_ADD: server → client `(usddddd)`: id, name, x, y, z, yaw, pitch
 * @CRAFT_PACKET_PLAYER_MOVE: server → client `(uddddd)`: id, x, y, z, yaw, pitch
 * @CRAFT_PACKET_PLAYER_REMOVE: server → client `(u)`: id
 * @CRAFT_PACKET_CHAT: either way `(s)`: a message (client: what it typed;
 *   server: the line to show)
 * @CRAFT_PACKET_GAME_MODE: server → client `(s)`: the player's new game mode
 * @CRAFT_PACKET_TIME: server → client `(t)`: world time in ticks
 *
 * Every packet type.  Numbers are part of the protocol: only append.
 */
typedef enum
{
	CRAFT_PACKET_HELLO = 1,
	CRAFT_PACKET_WELCOME,
	CRAFT_PACKET_DISCONNECT,
	CRAFT_PACKET_KEEPALIVE,
	CRAFT_PACKET_CHUNK,
	CRAFT_PACKET_CHUNK_UNLOAD,
	CRAFT_PACKET_BLOCK_CHANGE,
	CRAFT_PACKET_MOVE,
	CRAFT_PACKET_TELEPORT,
	CRAFT_PACKET_DIG,
	CRAFT_PACKET_PLACE,
	CRAFT_PACKET_PLAYER_ADD,
	CRAFT_PACKET_PLAYER_MOVE,
	CRAFT_PACKET_PLAYER_REMOVE,
	CRAFT_PACKET_CHAT,
	CRAFT_PACKET_GAME_MODE,
	CRAFT_PACKET_TIME,
	CRAFT_PACKET_TYPE_LAST
} CraftPacketType;

GType
craft_packet_type_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_PACKET_TYPE (craft_packet_type_get_type())

const gchar *
craft_packet_type_get_signature(
	CraftPacketType type
);

/**
 * CraftPacket:
 *
 * An immutable, reference-counted message.  Safe to share between
 * threads: send the same packet to many connections.
 */
typedef struct _CraftPacket CraftPacket;

GType
craft_packet_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_PACKET (craft_packet_get_type())

CraftPacket *
craft_packet_new(
	CraftPacketType  type,
	GVariant     *body
);

CraftPacket *
craft_packet_new_printf(
	CraftPacketType  type,
	const gchar  *format,
	...
);

CraftPacket *
craft_packet_ref(
	CraftPacket *packet
);

void
craft_packet_unref(
	CraftPacket *packet
);

CraftPacketType
craft_packet_get_packet_type(
	CraftPacket *packet
);

GVariant *
craft_packet_get_body(
	CraftPacket *packet
);

GBytes *
craft_packet_encode(
	CraftPacket *packet,
	gsize     compress_threshold
);

CraftPacket *
craft_packet_decode(
	const guint8  *frame,
	gsize          length,
	GError       **error
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftPacket, craft_packet_unref)

G_END_DECLS

#endif /* CRAFT_PACKET_H */
