/* lc-packet.c - protocol messages and their wire framing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "librecraft.h"

#include <string.h>
#include <zlib.h>

struct _LcPacket
{
	gint          ref_count;
	LcPacketType  type;
	GVariant     *body;    /* (owned) a sunk reference */
};

G_DEFINE_BOXED_TYPE(LcPacket, lc_packet, lc_packet_ref, lc_packet_unref)

G_DEFINE_ENUM_TYPE(LcPacketType, lc_packet_type,
	G_DEFINE_ENUM_VALUE(LC_PACKET_HELLO, "hello"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_WELCOME, "welcome"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_DISCONNECT, "disconnect"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_KEEPALIVE, "keepalive"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_CHUNK, "chunk"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_CHUNK_UNLOAD, "chunk-unload"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_BLOCK_CHANGE, "block-change"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_MOVE, "move"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_TELEPORT, "teleport"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_DIG, "dig"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_PLACE, "place"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_PLAYER_ADD, "player-add"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_PLAYER_MOVE, "player-move"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_PLAYER_REMOVE, "player-remove"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_CHAT, "chat"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_GAME_MODE, "game-mode"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_TIME, "time"),
	G_DEFINE_ENUM_VALUE(LC_PACKET_TYPE_LAST, "last"))

/* The body signature of every packet type, indexed by type. */
static const gchar *const signatures[LC_PACKET_TYPE_LAST] = {
	NULL,          /* 0 is not a packet */
	"(uss)",       /* HELLO */
	"a{sv}",       /* WELCOME */
	"(s)",         /* DISCONNECT */
	"(t)",         /* KEEPALIVE */
	"(iiiay)",     /* CHUNK */
	"(iii)",       /* CHUNK_UNLOAD */
	"(iiiq)",      /* BLOCK_CHANGE */
	"(dddddb)",    /* MOVE */
	"(ddddd)",     /* TELEPORT */
	"(iii)",       /* DIG */
	"(iiiq)",      /* PLACE */
	"(usddddd)",   /* PLAYER_ADD */
	"(uddddd)",    /* PLAYER_MOVE */
	"(u)",         /* PLAYER_REMOVE */
	"(s)",         /* CHAT */
	"(s)",         /* GAME_MODE */
	"(t)"          /* TIME */
};

#define FLAG_ZLIB (1u << 0)

/**
 * lc_packet_type_get_signature:
 * @type: a packet type
 *
 * Returns: (transfer none) (nullable): the GVariant type string of its
 *   body, or %NULL for an unknown type
 */
const gchar *
lc_packet_type_get_signature(
	LcPacketType type
){
	if ((gint)type <= 0 || type >= LC_PACKET_TYPE_LAST)
		return NULL;
	return signatures[type];
}

/**
 * lc_packet_new:
 * @type: the packet type
 * @body: (transfer floating): the body, of the type's signature
 *
 * Returns: (transfer full): a new packet
 */
LcPacket *
lc_packet_new(
	LcPacketType  type,
	GVariant     *body
){
	LcPacket *packet;
	const gchar *sig;

	sig = lc_packet_type_get_signature(type);
	g_return_val_if_fail(sig != NULL, NULL);
	g_return_val_if_fail(body != NULL, NULL);
	g_return_val_if_fail(g_variant_is_of_type(body, G_VARIANT_TYPE(sig)), NULL);

	packet = g_new0(LcPacket, 1);
	packet->ref_count = 1;
	packet->type = type;
	packet->body = g_variant_ref_sink(body);
	return packet;
}

/**
 * lc_packet_new_printf:
 * @type: the packet type
 * @format: a g_variant_new() format matching the type's signature
 * @...: the values
 *
 * Returns: (transfer full): a new packet
 */
LcPacket *
lc_packet_new_printf(
	LcPacketType  type,
	const gchar  *format,
	...
){
	va_list args;
	GVariant *body;

	va_start(args, format);
	body = g_variant_new_va(format, NULL, &args);
	va_end(args);
	return lc_packet_new(type, body);
}

/**
 * lc_packet_ref:
 * @packet: a packet
 *
 * Returns: (transfer full): @packet
 */
LcPacket *
lc_packet_ref(
	LcPacket *packet
){
	g_return_val_if_fail(packet != NULL, NULL);
	g_atomic_int_inc(&packet->ref_count);
	return packet;
}

/**
 * lc_packet_unref:
 * @packet: (nullable): a packet
 */
void
lc_packet_unref(
	LcPacket *packet
){
	if (packet == NULL)
		return;
	if (g_atomic_int_dec_and_test(&packet->ref_count))
	{
		g_variant_unref(packet->body);
		g_free(packet);
	}
}

/**
 * lc_packet_get_packet_type:
 * @packet: a packet
 *
 * Returns: its type
 */
LcPacketType
lc_packet_get_packet_type(
	LcPacket *packet
){
	g_return_val_if_fail(packet != NULL, 0);
	return packet->type;
}

/**
 * lc_packet_get_body:
 * @packet: a packet
 *
 * Returns: (transfer none): its body
 */
GVariant *
lc_packet_get_body(
	LcPacket *packet
){
	g_return_val_if_fail(packet != NULL, NULL);
	return packet->body;
}

/**
 * lc_packet_encode:
 * @packet: a packet
 * @compress_threshold: bodies at least this large are zlib-compressed;
 *   %G_MAXSIZE never compresses
 *
 * Returns: (transfer full): the frame, length field included
 */
GBytes *
lc_packet_encode(
	LcPacket *packet,
	gsize     compress_threshold
){
	gsize body_len;
	const guint8 *body;
	g_autofree guint8 *packed = NULL;
	gsize payload_len;
	const guint8 *payload;
	guint8 flags;
	guint8 *frame;
	guint32 total;

	g_return_val_if_fail(packet != NULL, NULL);

	body_len = g_variant_get_size(packet->body);
	body = g_variant_get_data(packet->body);
	payload = body;
	payload_len = body_len;
	flags = 0;

	/* compress when asked and when it actually helps */
	if (body_len >= compress_threshold && body_len > 0)
	{
		uLongf out_len;

		out_len = compressBound((uLong)body_len);
		packed = g_malloc(out_len);
		if (compress2(packed, &out_len, body, (uLong)body_len, Z_DEFAULT_COMPRESSION) == Z_OK &&
		    out_len + 4 < body_len)
		{
			payload = packed;
			payload_len = out_len;
			flags |= FLAG_ZLIB;
		}
	}

	/* a compressed body carries its original size first (u32, big-endian) */
	total = (guint32)(LC_PACKET_HEADER_SIZE - 4 + ((flags & FLAG_ZLIB) ? 4 : 0) + payload_len);
	frame = g_malloc(4 + total);
	frame[0] = (guint8)(total >> 24);
	frame[1] = (guint8)(total >> 16);
	frame[2] = (guint8)(total >> 8);
	frame[3] = (guint8)total;
	frame[4] = (guint8)((guint)packet->type >> 8);
	frame[5] = (guint8)packet->type;
	frame[6] = flags;
	if ((flags & FLAG_ZLIB) != 0)
	{
		frame[7] = (guint8)(body_len >> 24);
		frame[8] = (guint8)(body_len >> 16);
		frame[9] = (guint8)(body_len >> 8);
		frame[10] = (guint8)body_len;
		memcpy(frame + 11, payload, payload_len);
	}
	else if (payload_len > 0)
	{
		memcpy(frame + LC_PACKET_HEADER_SIZE, payload, payload_len);
	}
	return g_bytes_new_take(frame, 4 + total);
}

/**
 * lc_packet_decode:
 * @frame: (array length=length): one frame *after* its length field: type,
 *   flags and body
 * @length: bytes in @frame (the length field's value)
 * @error: return location for a #GError
 *
 * Parses untrusted input.  Fails with %LC_ERROR_PROTOCOL for an unknown
 * type, a corrupt compressed body, oversize data or a body that does not
 * match its type's signature in normal form.
 *
 * Returns: (transfer full) (nullable): the packet
 */
LcPacket *
lc_packet_decode(
	const guint8  *frame,
	gsize          length,
	GError       **error
){
	LcPacketType type;
	guint8 flags;
	const gchar *sig;
	g_autoptr(GBytes) body_bytes = NULL;
	g_autoptr(GVariant) body = NULL;

	g_return_val_if_fail(frame != NULL || length == 0, NULL);

	if (length < 3 || length > LC_PACKET_MAX_SIZE)
	{
		g_set_error(error, LC_ERROR, LC_ERROR_PROTOCOL, "bad packet length %" G_GSIZE_FORMAT, length);
		return NULL;
	}
	type = (LcPacketType)(((guint)frame[0] << 8) | frame[1]);
	flags = frame[2];
	sig = lc_packet_type_get_signature(type);
	if (sig == NULL)
	{
		g_set_error(error, LC_ERROR, LC_ERROR_PROTOCOL, "unknown packet type %u", (guint)type);
		return NULL;
	}
	if ((flags & ~FLAG_ZLIB) != 0)
	{
		g_set_error(error, LC_ERROR, LC_ERROR_PROTOCOL, "unknown packet flags 0x%02x", flags);
		return NULL;
	}

	if ((flags & FLAG_ZLIB) != 0)
	{
		guint32 raw_len;
		uLongf out_len;
		guint8 *raw;

		if (length < 7)
		{
			g_set_error(error, LC_ERROR, LC_ERROR_PROTOCOL, "truncated compressed packet");
			return NULL;
		}
		raw_len = ((guint32)frame[3] << 24) | ((guint32)frame[4] << 16) |
		          ((guint32)frame[5] << 8) | frame[6];
		if (raw_len > LC_PACKET_MAX_SIZE)
		{
			g_set_error(error, LC_ERROR, LC_ERROR_PROTOCOL, "compressed packet too large");
			return NULL;
		}
		raw = g_malloc(MAX(raw_len, 1));
		out_len = raw_len;
		if (uncompress(raw, &out_len, frame + 7, (uLong)(length - 7)) != Z_OK || out_len != raw_len)
		{
			g_free(raw);
			g_set_error(error, LC_ERROR, LC_ERROR_PROTOCOL, "corrupt compressed packet");
			return NULL;
		}
		body_bytes = g_bytes_new_take(raw, raw_len);
	}
	else
	{
		body_bytes = g_bytes_new(frame + 3, length - 3);
	}

	/* untrusted: parse, then insist on normal form (no aliasing tricks) */
	body = g_variant_ref_sink(g_variant_new_from_bytes(G_VARIANT_TYPE(sig), body_bytes, FALSE));
	if (!g_variant_is_normal_form(body))
	{
		g_set_error(error, LC_ERROR, LC_ERROR_PROTOCOL, "malformed %s packet body", sig);
		return NULL;
	}
	/* lc_packet_new() takes its own reference; ours is dropped on return */
	return lc_packet_new(type, body);
}
