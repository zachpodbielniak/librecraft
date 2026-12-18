/* craft-types.c - value types and enumerations shared by client, server and mods
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "librecraft.h"

#include <string.h>

/* ── CraftBlockPos ──────────────────────────────────────────────────────── */

G_DEFINE_BOXED_TYPE(CraftBlockPos, craft_block_pos, craft_block_pos_copy, craft_block_pos_free)

/**
 * craft_block_pos_new:
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Returns: (transfer full): a new position
 */
CraftBlockPos *
craft_block_pos_new(
	gint x,
	gint y,
	gint z
){
	CraftBlockPos *pos;

	pos = g_new(CraftBlockPos, 1);
	pos->x = x;
	pos->y = y;
	pos->z = z;
	return pos;
}

/**
 * craft_block_pos_copy:
 * @pos: a position
 *
 * Returns: (transfer full): a copy of @pos
 */
CraftBlockPos *
craft_block_pos_copy(
	const CraftBlockPos *pos
){
	g_return_val_if_fail(pos != NULL, NULL);
	return g_memdup2(pos, sizeof(CraftBlockPos));
}

/**
 * craft_block_pos_free:
 * @pos: (nullable): a position
 */
void
craft_block_pos_free(
	CraftBlockPos *pos
){
	g_free(pos);
}

/**
 * craft_block_pos_equal:
 * @a: a position
 * @b: another position
 *
 * Returns: %TRUE when both name the same block
 */
gboolean
craft_block_pos_equal(
	const CraftBlockPos *a,
	const CraftBlockPos *b
){
	g_return_val_if_fail(a != NULL && b != NULL, FALSE);
	return a->x == b->x && a->y == b->y && a->z == b->z;
}

/* ── CraftChunkPos ──────────────────────────────────────────────────────── */

G_DEFINE_BOXED_TYPE(CraftChunkPos, craft_chunk_pos, craft_chunk_pos_copy, craft_chunk_pos_free)

/**
 * craft_chunk_pos_copy:
 * @pos: a chunk position
 *
 * Returns: (transfer full): a copy of @pos
 */
CraftChunkPos *
craft_chunk_pos_copy(
	const CraftChunkPos *pos
){
	g_return_val_if_fail(pos != NULL, NULL);
	return g_memdup2(pos, sizeof(CraftChunkPos));
}

/**
 * craft_chunk_pos_free:
 * @pos: (nullable): a chunk position
 */
void
craft_chunk_pos_free(
	CraftChunkPos *pos
){
	g_free(pos);
}

/**
 * craft_chunk_pos_from_block:
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @out: (out caller-allocates): the chunk holding that block
 *
 * Floors toward negative infinity, so block -1 is in chunk -1.
 */
void
craft_chunk_pos_from_block(
	gint        x,
	gint        y,
	gint        z,
	CraftChunkPos *out
){
	g_return_if_fail(out != NULL);
	/* arithmetic shift floors for negative values on every target we build */
	out->x = x >> CRAFT_CHUNK_SHIFT;
	out->y = y >> CRAFT_CHUNK_SHIFT;
	out->z = z >> CRAFT_CHUNK_SHIFT;
}

/*
 * Keys pack 21 bits per axis (two's complement), the same range
 * libregnum accepts: plus or minus 2^20 chunks.
 */
#define KEY_BITS (21)
#define KEY_MASK ((gint64)((1 << KEY_BITS) - 1))

/**
 * craft_chunk_pos_key:
 * @pos: a chunk position
 *
 * Packs @pos into one integer, for hash tables keyed by chunk.
 *
 * Returns: the key
 */
gint64
craft_chunk_pos_key(
	const CraftChunkPos *pos
){
	g_return_val_if_fail(pos != NULL, 0);
	return (((gint64)pos->x & KEY_MASK) << (2 * KEY_BITS)) |
	       (((gint64)pos->y & KEY_MASK) << KEY_BITS) |
	       ((gint64)pos->z & KEY_MASK);
}

/*
 * sign_extend:
 *
 * The signed value of a KEY_BITS-wide field.
 */
static gint
sign_extend(
	gint64 field
){
	field &= KEY_MASK;
	if ((field & ((gint64)1 << (KEY_BITS - 1))) != 0)
		field -= ((gint64)1 << KEY_BITS);
	return (gint)field;
}

/**
 * craft_chunk_pos_from_key:
 * @key: a key from craft_chunk_pos_key()
 * @out: (out caller-allocates): the chunk position
 */
void
craft_chunk_pos_from_key(
	gint64      key,
	CraftChunkPos *out
){
	g_return_if_fail(out != NULL);
	out->x = sign_extend(key >> (2 * KEY_BITS));
	out->y = sign_extend(key >> KEY_BITS);
	out->z = sign_extend(key);
}

/* ── enumerations ────────────────────────────────────────────────────── */

G_DEFINE_ENUM_TYPE(CraftGameMode, craft_game_mode,
	G_DEFINE_ENUM_VALUE(CRAFT_GAME_MODE_SURVIVAL, "survival"),
	G_DEFINE_ENUM_VALUE(CRAFT_GAME_MODE_CREATIVE, "creative"),
	G_DEFINE_ENUM_VALUE(CRAFT_GAME_MODE_SPECTATOR, "spectator"))

G_DEFINE_ENUM_TYPE(CraftDifficulty, craft_difficulty,
	G_DEFINE_ENUM_VALUE(CRAFT_DIFFICULTY_PEACEFUL, "peaceful"),
	G_DEFINE_ENUM_VALUE(CRAFT_DIFFICULTY_EASY, "easy"),
	G_DEFINE_ENUM_VALUE(CRAFT_DIFFICULTY_NORMAL, "normal"),
	G_DEFINE_ENUM_VALUE(CRAFT_DIFFICULTY_HARD, "hard"))

/*
 * enum_nick / enum_from_nick:
 *
 * The configuration and the protocol spell enumerations by their GType
 * nicks, so one table serves both.
 */
static const gchar *
enum_nick(
	GType type,
	gint  value
){
	GEnumClass *klass;
	GEnumValue *ev;
	const gchar *nick;

	klass = g_type_class_ref(type);
	ev = g_enum_get_value(klass, value);
	nick = (ev != NULL) ? ev->value_nick : NULL;
	g_type_class_unref(klass);
	return nick;
}

static gboolean
enum_from_nick(
	GType        type,
	const gchar *text,
	gint        *out
){
	GEnumClass *klass;
	GEnumValue *ev;

	if (text == NULL)
		return FALSE;
	klass = g_type_class_ref(type);
	ev = g_enum_get_value_by_nick(klass, text);
	if (ev != NULL)
		*out = ev->value;
	g_type_class_unref(klass);
	return ev != NULL;
}

/**
 * craft_game_mode_to_string:
 * @mode: a game mode
 *
 * Returns: (transfer none) (nullable): its name ("survival", ...)
 */
const gchar *
craft_game_mode_to_string(
	CraftGameMode mode
){
	return enum_nick(CRAFT_TYPE_GAME_MODE, (gint)mode);
}

/**
 * craft_game_mode_from_string:
 * @text: (nullable): a game mode name
 * @out: (out): the mode
 *
 * Returns: %TRUE when @text names a mode
 */
gboolean
craft_game_mode_from_string(
	const gchar *text,
	CraftGameMode  *out
){
	gint v;

	g_return_val_if_fail(out != NULL, FALSE);
	if (!enum_from_nick(CRAFT_TYPE_GAME_MODE, text, &v))
		return FALSE;
	*out = (CraftGameMode)v;
	return TRUE;
}

/**
 * craft_difficulty_to_string:
 * @difficulty: a difficulty
 *
 * Returns: (transfer none) (nullable): its name ("peaceful", ...)
 */
const gchar *
craft_difficulty_to_string(
	CraftDifficulty difficulty
){
	return enum_nick(CRAFT_TYPE_DIFFICULTY, (gint)difficulty);
}

/**
 * craft_difficulty_from_string:
 * @text: (nullable): a difficulty name
 * @out: (out): the difficulty
 *
 * Returns: %TRUE when @text names a difficulty
 */
gboolean
craft_difficulty_from_string(
	const gchar  *text,
	CraftDifficulty *out
){
	gint v;

	g_return_val_if_fail(out != NULL, FALSE);
	if (!enum_from_nick(CRAFT_TYPE_DIFFICULTY, text, &v))
		return FALSE;
	*out = (CraftDifficulty)v;
	return TRUE;
}
