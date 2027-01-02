/* craft-packet.c - protocol messages and their wire framing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "librecraft.h"

#include <string.h>
#include <zlib.h>

struct _CraftPacket
{
	gint          ref_count;
	CraftPacketType  type;
	GVariant     *body;    /* (owned) a sunk reference */
};

G_DEFINE_BOXED_TYPE(CraftPacket, craft_packet, craft_packet_ref, craft_packet_unref)

G_DEFINE_ENUM_TYPE(CraftPacketType, craft_packet_type,
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_HELLO, "hello"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_WELCOME, "welcome"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_DISCONNECT, "disconnect"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_KEEPALIVE, "keepalive"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_CHUNK, "chunk"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_CHUNK_UNLOAD, "chunk-unload"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_BLOCK_CHANGE, "block-change"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_MOVE, "move"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_TELEPORT, "teleport"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_DIG, "dig"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_PLACE, "place"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_PLAYER_ADD, "player-add"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_PLAYER_MOVE, "player-move"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_PLAYER_REMOVE, "player-remove"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_CHAT, "chat"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_GAME_MODE, "game-mode"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_TIME, "time"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_INVENTORY, "inventory"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_SELECT_SLOT, "select-slot"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_INV_CLICK, "inv-click"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_CLOSE_WINDOW, "close-window"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_CREATIVE_SET, "creative-set"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_DROP, "drop"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_USE_BLOCK, "use-block"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_USE_ITEM, "use-item"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_DIG_START, "dig-start"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_HEALTH, "health"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_RESPAWN, "respawn"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_ATTACK, "attack"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_ENTITY_ADD, "entity-add"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_ENTITY_MOVE, "entity-move"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_ENTITY_REMOVE, "entity-remove"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_EXPLOSION, "explosion"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_CONTAINER, "container"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_COMPUTER_INPUT, "computer-input"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_VIEW_DISTANCE, "view-distance"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_AUTH_CHALLENGE, "auth-challenge"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_AUTH_KEY, "auth-key"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_AUTH_REFUSED, "auth-refused"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_BLOCK_STATES, "block-states"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_WEATHER, "weather"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_LIGHTNING, "lightning"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_INTERACT, "interact"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_VEHICLE_MOVE, "vehicle-move"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_DISMOUNT, "dismount"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_MOUNT, "mount"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_VEHICLE_STATE, "vehicle-state"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_ENTITY_DATA, "entity-data"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_CELL_FLUIDS, "cell-fluids"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_WIRES, "wires"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_CONTAINER_ACTION, "container-action"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_MONITOR, "monitor"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_SOUND, "sound"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_SHOOT, "shoot"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_RELOAD, "reload"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_CLAIMS, "claims"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_RESEARCH, "research"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_RECIPES, "recipes"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_RECIPE_FILL, "recipe-fill"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_POLLUTION, "pollution"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_RAILWAY, "railway"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_RAIL_SIGNALS, "rail-signals"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_TRAINS, "trains"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_TRAIN_RIDE, "train-ride"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_TRAIN_STATE, "train-state"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_TRAIN_CONTROL, "train-control"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_TRAIN_USE, "train-use"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_RADIATION, "radiation"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_OXYGEN, "oxygen"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_NEEDS, "needs"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_GRID_STATE, "grid-state"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_GRID_TAKE, "grid-take"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_GRID_PUT, "grid-put"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_GRID_QUICK, "grid-quick"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_GRID_OPEN, "grid-open"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_BODIES, "bodies"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_RV_DIG, "rv-dig"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_RV_PLACE, "rv-place"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_RV_USE, "rv-use"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_QUESTS, "quests"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_GUIDE, "guide"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_PARTY, "party"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_HORDE, "horde"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_BOARD, "board"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_SHIP, "ship"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_RACK, "rack"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_RACK_USE, "rack-use"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_BUILD_PLAN, "build-plan"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_CUTSCENE, "cutscene"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_CUTSCENE_STATE, "cutscene-state"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_HEARING, "hearing"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_GASES, "gases"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_SWAP_HANDS, "swap-hands"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_USE_OFFHAND, "use-offhand"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_HELD, "held"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_MENU, "menu"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_INV_USE, "inv-use"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_JAM, "jam"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_AGAINST, "against"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_HIT, "hit"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_TRAIN_LIGHTS, "train-lights"),
	G_DEFINE_ENUM_VALUE(CRAFT_PACKET_TYPE_LAST, "last"))

G_DEFINE_ENUM_TYPE(CraftCutsceneState, craft_cutscene_state,
	G_DEFINE_ENUM_VALUE(CRAFT_CUTSCENE_STATE_OFF, "off"),
	G_DEFINE_ENUM_VALUE(CRAFT_CUTSCENE_STATE_ON, "on"),
	G_DEFINE_ENUM_VALUE(CRAFT_CUTSCENE_STATE_OVER, "over"))

/* The body signature of every packet type, indexed by type. */
static const gchar *const signatures[CRAFT_PACKET_TYPE_LAST] = {
	NULL,          /* 0 is not a packet */
	"(uss)",       /* HELLO */
	"a{sv}",       /* WELCOME */
	"(s)",         /* DISCONNECT */
	"(t)",         /* KEEPALIVE */
	"(iiiay)",     /* CHUNK */
	"(iii)",       /* CHUNK_UNLOAD */
	"(iiiqq)",     /* BLOCK_CHANGE */
	"(dddddb)",    /* MOVE */
	"(ddddd)",     /* TELEPORT */
	"(iii)",       /* DIG */
	"(iiiq)",      /* PLACE */
	"(usdddddbd)",  /* PLAYER_ADD */
	"(udddddbd)",  /* PLAYER_MOVE */
	"(u)",         /* PLAYER_REMOVE */
	"(s)",         /* CHAT */
	"(s)",         /* GAME_MODE */
	"(t)",         /* TIME */
	"(a(qqqu)a(qqqu)(qqqu)(qqqu)uua(qqqu))", /* INVENTORY */
	"(u)",         /* SELECT_SLOT */
	"(uu)",        /* INV_CLICK */
	"(u)",         /* CLOSE_WINDOW */
	"(uqq)",       /* CREATIVE_SET */
	"(b)",         /* DROP */
	"(iii)",       /* USE_BLOCK */
	"(u)",         /* USE_ITEM */
	"(iii)",       /* DIG_START */
	"(ddbd)",      /* HEALTH */
	"(u)",         /* RESPAWN */
	"(u)",         /* ATTACK */
	"(usdddda{sv})", /* ENTITY_ADD */
	"(udddd)",     /* ENTITY_MOVE */
	"(u)",         /* ENTITY_REMOVE */
	"(dddd)",      /* EXPLOSION */
	"(sa(qqqu)a{sv})", /* CONTAINER */
	"(ss)",        /* COMPUTER_INPUT */
	"(uu)",        /* VIEW_DISTANCE */
	"(ays)",       /* AUTH_CHALLENGE */
	"(sayss)",      /* AUTH_KEY */
	"(us)",        /* AUTH_REFUSED */
	"(a(iiiqq))",  /* BLOCK_STATES */
	"(yydddd)",    /* WEATHER */
	"(iiib)",      /* LIGHTNING */
	"(ub)",        /* INTERACT */
	"(uddddd)",    /* VEHICLE_MOVE */
	"(u)",         /* DISMOUNT */
	"(ubdddd)",    /* MOUNT */
	"(udddd)",     /* VEHICLE_STATE */
	"(ua{sv})",    /* ENTITY_DATA */
	"(a(iiiqq))",  /* CELL_FLUIDS */
	"(a(iiiiii))", /* WIRES */
	"(ss)",        /* CONTAINER_ACTION */
	"(iiiyyyqqa(uyy))", /* MONITOR */
	"(sdddd)",     /* SOUND */
	"(ddd)",       /* SHOOT */
	"()",          /* RELOAD */
	"(a(uiiiisssu))", /* CLAIMS */
	"(sass)",        /* RESEARCH */
	"((a(ussuuasa(su)a(su)ddss)a{sas}a{s(ss)}))", /* RECIPES */
	"(asb)",         /* RECIPE_FILL */
	"(dddd)",        /* POLLUTION */
	"(a(udddddddddb)a(iii))", /* RAILWAY */
	"(a(iiiyy))",    /* RAIL_SIGNALS */
	"(a(uqda(qudddd)))", /* TRAINS */
	"(uuub)",        /* TRAIN_RIDE */
	"(dddddds)",     /* TRAIN_STATE */
	"(uddyb)",       /* TRAIN_CONTROL */
	"(uuy)",         /* TRAIN_USE */
	"(ddb)",         /* RADIATION */
	"(ubbyb)",       /* OXYGEN */
	"(ddddu)",       /* NEEDS */
	"(a(qqqu)a(yyyyb)ia(qqquyyyb))", /* GRID_STATE */
	"(uu)",          /* GRID_TAKE */
	"(uuiib)",       /* GRID_PUT */
	"(uu)",          /* GRID_QUICK */
	"(i)",           /* GRID_OPEN */
	"(a(ddd))",      /* BODIES */
	"(uiii)",        /* RV_DIG */
	"(uiiiq)",       /* RV_PLACE */
	"(uiiib)",       /* RV_USE */
	"(a(ssddb))",    /* QUESTS */
	"(ssssuuubddbs)", /* GUIDE */
	"(ba(sdddddb)a(ussddd))", /* PARTY */
	"(yybu)",      /* HORDE */
	"(bxa(uyyssssx)a(ussssxuxxs)a(su))",  /* BOARD */
	"(ddddddddu)",                        /* SHIP */
	"(iiiya(yqy))",                      /* RACK */
	"(iiiyb)",                           /* RACK_USE */
	"(a(iiiq))",                         /* BUILD_PLAN */
	"(sudddda{sv})",                     /* CUTSCENE */
	"(u)",                               /* CUTSCENE_STATE */
	"(d)",                               /* HEARING: seconds ears ring yet */
	"(dddbd)",                           /* GASES: percent of fumes, oxygen, coal gas; a meter; how bad, 0 to 1 */
	"()",                                /* SWAP_HANDS */
	"()",                                /* USE_OFFHAND */
	"(uqq)",                             /* HELD: player, item in the hand, item in the off hand */
	"(ssa(ssb))",                        /* MENU: title, words, rows of label, command, may */
	"(u)",                               /* INV_USE: an inventory slot */
	"(uq)",                              /* JAM: a slot of the keys, the gun in it or 0 */
	"(y)",                               /* AGAINST: a side of the next PLACE's cell */
	"(uddddddb)",                        /* HIT: a creature, where, which way, how hard, whether it died */
	"(uy)"                               /* TRAIN_LIGHTS: a train, its lights */
};

#define FLAG_ZLIB (1u << 0)

/**
 * craft_packet_type_get_signature:
 * @type: a packet type
 *
 * Returns: (transfer none) (nullable): the GVariant type string of its
 *   body, or %NULL for an unknown type
 */
const gchar *
craft_packet_type_get_signature(
	CraftPacketType type
){
	if ((gint)type <= 0 || type >= CRAFT_PACKET_TYPE_LAST)
		return NULL;
	return signatures[type];
}

/**
 * craft_packet_new:
 * @type: the packet type
 * @body: (transfer floating): the body, of the type's signature
 *
 * Returns: (transfer full): a new packet
 */
CraftPacket *
craft_packet_new(
	CraftPacketType  type,
	GVariant     *body
){
	CraftPacket *packet;
	const gchar *sig;

	sig = craft_packet_type_get_signature(type);
	g_return_val_if_fail(sig != NULL, NULL);
	g_return_val_if_fail(body != NULL, NULL);
	g_return_val_if_fail(g_variant_is_of_type(body, G_VARIANT_TYPE(sig)), NULL);

	packet = g_new0(CraftPacket, 1);
	packet->ref_count = 1;
	packet->type = type;
	packet->body = g_variant_ref_sink(body);
	return packet;
}

/**
 * craft_packet_new_printf:
 * @type: the packet type
 * @format: a g_variant_new() format matching the type's signature
 * @...: the values
 *
 * Returns: (transfer full): a new packet
 */
CraftPacket *
craft_packet_new_printf(
	CraftPacketType  type,
	const gchar  *format,
	...
){
	va_list args;
	GVariant *body;

	va_start(args, format);
	body = g_variant_new_va(format, NULL, &args);
	va_end(args);
	return craft_packet_new(type, body);
}

/**
 * craft_packet_ref:
 * @packet: a packet
 *
 * Returns: (transfer full): @packet
 */
CraftPacket *
craft_packet_ref(
	CraftPacket *packet
){
	g_return_val_if_fail(packet != NULL, NULL);
	g_atomic_int_inc(&packet->ref_count);
	return packet;
}

/**
 * craft_packet_unref:
 * @packet: (nullable): a packet
 */
void
craft_packet_unref(
	CraftPacket *packet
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
 * craft_packet_get_packet_type:
 * @packet: a packet
 *
 * Returns: its type
 */
CraftPacketType
craft_packet_get_packet_type(
	CraftPacket *packet
){
	g_return_val_if_fail(packet != NULL, 0);
	return packet->type;
}

/**
 * craft_packet_get_body:
 * @packet: a packet
 *
 * Returns: (transfer none): its body
 */
GVariant *
craft_packet_get_body(
	CraftPacket *packet
){
	g_return_val_if_fail(packet != NULL, NULL);
	return packet->body;
}

/**
 * craft_packet_encode:
 * @packet: a packet
 * @compress_threshold: bodies at least this large are zlib-compressed;
 *   %G_MAXSIZE never compresses
 *
 * Returns: (transfer full): the frame, length field included
 */
GBytes *
craft_packet_encode(
	CraftPacket *packet,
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
	total = (guint32)(CRAFT_PACKET_HEADER_SIZE - 4 + ((flags & FLAG_ZLIB) ? 4 : 0) + payload_len);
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
		memcpy(frame + CRAFT_PACKET_HEADER_SIZE, payload, payload_len);
	}
	return g_bytes_new_take(frame, 4 + total);
}

/**
 * craft_packet_decode:
 * @frame: (array length=length): one frame *after* its length field: type,
 *   flags and body
 * @length: bytes in @frame (the length field's value)
 * @error: return location for a #GError
 *
 * Parses untrusted input.  Fails with %CRAFT_ERROR_PROTOCOL for an unknown
 * type, a corrupt compressed body, oversize data or a body that does not
 * match its type's signature in normal form.
 *
 * Returns: (transfer full) (nullable): the packet
 */
CraftPacket *
craft_packet_decode(
	const guint8  *frame,
	gsize          length,
	GError       **error
){
	CraftPacketType type;
	guint8 flags;
	const gchar *sig;
	g_autoptr(GBytes) body_bytes = NULL;
	g_autoptr(GVariant) body = NULL;

	g_return_val_if_fail(frame != NULL || length == 0, NULL);

	if (length < 3 || length > CRAFT_PACKET_MAX_SIZE)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL, "bad packet length %" G_GSIZE_FORMAT, length);
		return NULL;
	}
	type = (CraftPacketType)(((guint)frame[0] << 8) | frame[1]);
	flags = frame[2];
	sig = craft_packet_type_get_signature(type);
	if (sig == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL, "unknown packet type %u", (guint)type);
		return NULL;
	}
	if ((flags & ~FLAG_ZLIB) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL, "unknown packet flags 0x%02x", flags);
		return NULL;
	}

	if ((flags & FLAG_ZLIB) != 0)
	{
		guint32 raw_len;
		uLongf out_len;
		guint8 *raw;

		if (length < 7)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL, "truncated compressed packet");
			return NULL;
		}
		raw_len = ((guint32)frame[3] << 24) | ((guint32)frame[4] << 16) |
		          ((guint32)frame[5] << 8) | frame[6];
		if (raw_len > CRAFT_PACKET_MAX_SIZE)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL, "compressed packet too large");
			return NULL;
		}
		raw = g_malloc(MAX(raw_len, 1));
		out_len = raw_len;
		if (uncompress(raw, &out_len, frame + 7, (uLong)(length - 7)) != Z_OK || out_len != raw_len)
		{
			g_free(raw);
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL, "corrupt compressed packet");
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
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL, "malformed %s packet body", sig);
		return NULL;
	}
	/* craft_packet_new() takes its own reference; ours is dropped on return */
	return craft_packet_new(type, body);
}
