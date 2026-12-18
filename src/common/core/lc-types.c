/* lc-types.c - value types and enumerations shared by client, server and mods
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "librecraft.h"

#include <string.h>

/* ── LcBlockPos ──────────────────────────────────────────────────────── */

G_DEFINE_BOXED_TYPE(LcBlockPos, lc_block_pos, lc_block_pos_copy, lc_block_pos_free)

/**
 * lc_block_pos_new:
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Returns: (transfer full): a new position
 */
LcBlockPos *
lc_block_pos_new(
	gint x,
	gint y,
	gint z
){
	LcBlockPos *pos;

	pos = g_new(LcBlockPos, 1);
	pos->x = x;
	pos->y = y;
	pos->z = z;
	return pos;
}

/**
 * lc_block_pos_copy:
 * @pos: a position
 *
 * Returns: (transfer full): a copy of @pos
 */
LcBlockPos *
lc_block_pos_copy(
	const LcBlockPos *pos
){
	g_return_val_if_fail(pos != NULL, NULL);
	return g_memdup2(pos, sizeof(LcBlockPos));
}

/**
 * lc_block_pos_free:
 * @pos: (nullable): a position
 */
void
lc_block_pos_free(
	LcBlockPos *pos
){
	g_free(pos);
}

/**
 * lc_block_pos_equal:
 * @a: a position
 * @b: another position
 *
 * Returns: %TRUE when both name the same block
 */
gboolean
lc_block_pos_equal(
	const LcBlockPos *a,
	const LcBlockPos *b
){
	g_return_val_if_fail(a != NULL && b != NULL, FALSE);
	return a->x == b->x && a->y == b->y && a->z == b->z;
}

/* ── LcChunkPos ──────────────────────────────────────────────────────── */

G_DEFINE_BOXED_TYPE(LcChunkPos, lc_chunk_pos, lc_chunk_pos_copy, lc_chunk_pos_free)

/**
 * lc_chunk_pos_copy:
 * @pos: a chunk position
 *
 * Returns: (transfer full): a copy of @pos
 */
LcChunkPos *
lc_chunk_pos_copy(
	const LcChunkPos *pos
){
	g_return_val_if_fail(pos != NULL, NULL);
	return g_memdup2(pos, sizeof(LcChunkPos));
}

/**
 * lc_chunk_pos_free:
 * @pos: (nullable): a chunk position
 */
void
lc_chunk_pos_free(
	LcChunkPos *pos
){
	g_free(pos);
}

/**
 * lc_chunk_pos_from_block:
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @out: (out caller-allocates): the chunk holding that block
 *
 * Floors toward negative infinity, so block -1 is in chunk -1.
 */
void
lc_chunk_pos_from_block(
	gint        x,
	gint        y,
	gint        z,
	LcChunkPos *out
){
	g_return_if_fail(out != NULL);
	/* arithmetic shift floors for negative values on every target we build */
	out->x = x >> LC_CHUNK_SHIFT;
	out->y = y >> LC_CHUNK_SHIFT;
	out->z = z >> LC_CHUNK_SHIFT;
}

/*
 * Keys pack 21 bits per axis (two's complement), the same range
 * libregnum accepts: plus or minus 2^20 chunks.
 */
#define KEY_BITS (21)
#define KEY_MASK ((gint64)((1 << KEY_BITS) - 1))

/**
 * lc_chunk_pos_key:
 * @pos: a chunk position
 *
 * Packs @pos into one integer, for hash tables keyed by chunk.
 *
 * Returns: the key
 */
gint64
lc_chunk_pos_key(
	const LcChunkPos *pos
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
 * lc_chunk_pos_from_key:
 * @key: a key from lc_chunk_pos_key()
 * @out: (out caller-allocates): the chunk position
 */
void
lc_chunk_pos_from_key(
	gint64      key,
	LcChunkPos *out
){
	g_return_if_fail(out != NULL);
	out->x = sign_extend(key >> (2 * KEY_BITS));
	out->y = sign_extend(key >> KEY_BITS);
	out->z = sign_extend(key);
}

/* ── enumerations ────────────────────────────────────────────────────── */

G_DEFINE_ENUM_TYPE(LcGameMode, lc_game_mode,
	G_DEFINE_ENUM_VALUE(LC_GAME_MODE_SURVIVAL, "survival"),
	G_DEFINE_ENUM_VALUE(LC_GAME_MODE_CREATIVE, "creative"),
	G_DEFINE_ENUM_VALUE(LC_GAME_MODE_SPECTATOR, "spectator"))

G_DEFINE_ENUM_TYPE(LcDifficulty, lc_difficulty,
	G_DEFINE_ENUM_VALUE(LC_DIFFICULTY_PEACEFUL, "peaceful"),
	G_DEFINE_ENUM_VALUE(LC_DIFFICULTY_EASY, "easy"),
	G_DEFINE_ENUM_VALUE(LC_DIFFICULTY_NORMAL, "normal"),
	G_DEFINE_ENUM_VALUE(LC_DIFFICULTY_HARD, "hard"))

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
 * lc_game_mode_to_string:
 * @mode: a game mode
 *
 * Returns: (transfer none) (nullable): its name ("survival", ...)
 */
const gchar *
lc_game_mode_to_string(
	LcGameMode mode
){
	return enum_nick(LC_TYPE_GAME_MODE, (gint)mode);
}

/**
 * lc_game_mode_from_string:
 * @text: (nullable): a game mode name
 * @out: (out): the mode
 *
 * Returns: %TRUE when @text names a mode
 */
gboolean
lc_game_mode_from_string(
	const gchar *text,
	LcGameMode  *out
){
	gint v;

	g_return_val_if_fail(out != NULL, FALSE);
	if (!enum_from_nick(LC_TYPE_GAME_MODE, text, &v))
		return FALSE;
	*out = (LcGameMode)v;
	return TRUE;
}

/**
 * lc_difficulty_to_string:
 * @difficulty: a difficulty
 *
 * Returns: (transfer none) (nullable): its name ("peaceful", ...)
 */
const gchar *
lc_difficulty_to_string(
	LcDifficulty difficulty
){
	return enum_nick(LC_TYPE_DIFFICULTY, (gint)difficulty);
}

/**
 * lc_difficulty_from_string:
 * @text: (nullable): a difficulty name
 * @out: (out): the difficulty
 *
 * Returns: %TRUE when @text names a difficulty
 */
gboolean
lc_difficulty_from_string(
	const gchar  *text,
	LcDifficulty *out
){
	gint v;

	g_return_val_if_fail(out != NULL, FALSE);
	if (!enum_from_nick(LC_TYPE_DIFFICULTY, text, &v))
		return FALSE;
	*out = (LcDifficulty)v;
	return TRUE;
}
