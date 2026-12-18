/* lc-types.h - value types and enumerations shared by client, server and mods
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_TYPES_H
#define LC_TYPES_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LC_CHUNK_SIZE:
 *
 * Edge length of a (cubic) chunk in blocks; matches libregnum's
 * LRG_VOXEL_CHUNK_SIZE.
 */
#define LC_CHUNK_SIZE (32)

/**
 * LC_CHUNK_SHIFT:
 *
 * log2 of %LC_CHUNK_SIZE.
 */
#define LC_CHUNK_SHIFT (5)

/**
 * LC_PLAYER_HALF_WIDTH:
 *
 * Half the width of a player's collision box, in blocks.
 */
#define LC_PLAYER_HALF_WIDTH (0.3)

/**
 * LC_PLAYER_HEIGHT:
 *
 * Height of a player's collision box, in blocks.
 */
#define LC_PLAYER_HEIGHT (1.8)

/**
 * LC_PLAYER_EYE_HEIGHT:
 *
 * Height of a player's eyes above their feet, in blocks.
 */
#define LC_PLAYER_EYE_HEIGHT (1.62)

/**
 * LC_REACH:
 *
 * Furthest a player may break or place a block, in blocks from the eye.
 */
#define LC_REACH (6.0)

/**
 * LcBlockPos:
 * @x: block X
 * @y: block Y (up)
 * @z: block Z
 *
 * A block coordinate.  An immutable value: pass by pointer, copy with
 * lc_block_pos_copy().
 */
typedef struct
{
	gint x;
	gint y;
	gint z;
} LcBlockPos;

GType
lc_block_pos_get_type(void) G_GNUC_CONST;
#define LC_TYPE_BLOCK_POS (lc_block_pos_get_type())

LcBlockPos *
lc_block_pos_new(
	gint x,
	gint y,
	gint z
);

LcBlockPos *
lc_block_pos_copy(
	const LcBlockPos *pos
);

void
lc_block_pos_free(
	LcBlockPos *pos
);

gboolean
lc_block_pos_equal(
	const LcBlockPos *a,
	const LcBlockPos *b
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcBlockPos, lc_block_pos_free)

/**
 * LcChunkPos:
 * @x: chunk X (block X >> %LC_CHUNK_SHIFT)
 * @y: chunk Y
 * @z: chunk Z
 *
 * A chunk coordinate.
 */
typedef struct
{
	gint x;
	gint y;
	gint z;
} LcChunkPos;

GType
lc_chunk_pos_get_type(void) G_GNUC_CONST;
#define LC_TYPE_CHUNK_POS (lc_chunk_pos_get_type())

LcChunkPos *
lc_chunk_pos_copy(
	const LcChunkPos *pos
);

void
lc_chunk_pos_free(
	LcChunkPos *pos
);

void
lc_chunk_pos_from_block(
	gint        x,
	gint        y,
	gint        z,
	LcChunkPos *out
);

gint64
lc_chunk_pos_key(
	const LcChunkPos *pos
);

void
lc_chunk_pos_from_key(
	gint64      key,
	LcChunkPos *out
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcChunkPos, lc_chunk_pos_free)

/**
 * LcGameMode:
 * @LC_GAME_MODE_SURVIVAL: gather, craft, take damage (the default)
 * @LC_GAME_MODE_CREATIVE: unlimited blocks, flight, no damage
 * @LC_GAME_MODE_SPECTATOR: fly through everything, change nothing
 *
 * How a player plays.
 */
typedef enum
{
	LC_GAME_MODE_SURVIVAL,
	LC_GAME_MODE_CREATIVE,
	LC_GAME_MODE_SPECTATOR
} LcGameMode;

GType
lc_game_mode_get_type(void) G_GNUC_CONST;
#define LC_TYPE_GAME_MODE (lc_game_mode_get_type())

const gchar *
lc_game_mode_to_string(
	LcGameMode mode
);

gboolean
lc_game_mode_from_string(
	const gchar *text,
	LcGameMode  *out
);

/**
 * LcDifficulty:
 * @LC_DIFFICULTY_PEACEFUL: no monsters, health regenerates
 * @LC_DIFFICULTY_EASY: few, weak monsters
 * @LC_DIFFICULTY_NORMAL: the intended balance
 * @LC_DIFFICULTY_HARD: more and stronger monsters
 *
 * How dangerous the world is.
 */
typedef enum
{
	LC_DIFFICULTY_PEACEFUL,
	LC_DIFFICULTY_EASY,
	LC_DIFFICULTY_NORMAL,
	LC_DIFFICULTY_HARD
} LcDifficulty;

GType
lc_difficulty_get_type(void) G_GNUC_CONST;
#define LC_TYPE_DIFFICULTY (lc_difficulty_get_type())

const gchar *
lc_difficulty_to_string(
	LcDifficulty difficulty
);

gboolean
lc_difficulty_from_string(
	const gchar  *text,
	LcDifficulty *out
);

G_END_DECLS

#endif /* LC_TYPES_H */
