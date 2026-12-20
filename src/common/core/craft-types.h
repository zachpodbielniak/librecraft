/* craft-types.h - value types and enumerations shared by client, server and mods
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_TYPES_H
#define CRAFT_TYPES_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CRAFT_CHUNK_SIZE:
 *
 * Edge length of a (cubic) chunk in blocks; matches libregnum's
 * LRG_VOXEL_CHUNK_SIZE.
 */
#define CRAFT_CHUNK_SIZE (32)

/**
 * CRAFT_CHUNK_SHIFT:
 *
 * log2 of %CRAFT_CHUNK_SIZE.
 */
#define CRAFT_CHUNK_SHIFT (5)

/**
 * CRAFT_PLAYER_HALF_WIDTH:
 *
 * Half the width of a player's collision box, in blocks.
 */
#define CRAFT_PLAYER_HALF_WIDTH (0.3)

/**
 * CRAFT_PLAYER_HEIGHT:
 *
 * Height of a player's collision box, in blocks.
 */
#define CRAFT_PLAYER_HEIGHT (1.8)

/**
 * CRAFT_PLAYER_EYE_HEIGHT:
 *
 * Height of a player's eyes above their feet, in blocks.
 */
#define CRAFT_PLAYER_EYE_HEIGHT (1.62)

/**
 * CRAFT_PLAYER_AIR_TICKS:
 *
 * Ticks of breath a player has under water (15 seconds at 20 ticks a
 * second) before drowning starts to hurt.
 */
#define CRAFT_PLAYER_AIR_TICKS (300)

/**
 * CRAFT_REACH:
 *
 * Furthest a player may break or place a block, in blocks from the eye.
 */
#define CRAFT_REACH (6.0)

/**
 * CraftBlockPos:
 * @x: block X
 * @y: block Y (up)
 * @z: block Z
 *
 * A block coordinate.  An immutable value: pass by pointer, copy with
 * craft_block_pos_copy().
 */
typedef struct
{
	gint x;
	gint y;
	gint z;
} CraftBlockPos;

GType
craft_block_pos_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_BLOCK_POS (craft_block_pos_get_type())

CraftBlockPos *
craft_block_pos_new(
	gint x,
	gint y,
	gint z
);

CraftBlockPos *
craft_block_pos_copy(
	const CraftBlockPos *pos
);

void
craft_block_pos_free(
	CraftBlockPos *pos
);

gboolean
craft_block_pos_equal(
	const CraftBlockPos *a,
	const CraftBlockPos *b
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftBlockPos, craft_block_pos_free)

/**
 * CraftChunkPos:
 * @x: chunk X (block X >> %CRAFT_CHUNK_SHIFT)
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
} CraftChunkPos;

GType
craft_chunk_pos_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_CHUNK_POS (craft_chunk_pos_get_type())

CraftChunkPos *
craft_chunk_pos_copy(
	const CraftChunkPos *pos
);

void
craft_chunk_pos_free(
	CraftChunkPos *pos
);

void
craft_chunk_pos_from_block(
	gint        x,
	gint        y,
	gint        z,
	CraftChunkPos *out
);

gint64
craft_chunk_pos_key(
	const CraftChunkPos *pos
);

void
craft_chunk_pos_from_key(
	gint64      key,
	CraftChunkPos *out
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftChunkPos, craft_chunk_pos_free)

/**
 * CraftGameMode:
 * @CRAFT_GAME_MODE_SURVIVAL: gather, craft, take damage (the default)
 * @CRAFT_GAME_MODE_CREATIVE: unlimited blocks, flight, no damage
 * @CRAFT_GAME_MODE_SPECTATOR: fly through everything, change nothing
 *
 * How a player plays.
 */
typedef enum
{
	CRAFT_GAME_MODE_SURVIVAL,
	CRAFT_GAME_MODE_CREATIVE,
	CRAFT_GAME_MODE_SPECTATOR
} CraftGameMode;

GType
craft_game_mode_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_GAME_MODE (craft_game_mode_get_type())

const gchar *
craft_game_mode_to_string(
	CraftGameMode mode
);

gboolean
craft_game_mode_from_string(
	const gchar *text,
	CraftGameMode  *out
);

/**
 * CraftDifficulty:
 * @CRAFT_DIFFICULTY_PEACEFUL: no monsters, health regenerates
 * @CRAFT_DIFFICULTY_EASY: few, weak monsters
 * @CRAFT_DIFFICULTY_NORMAL: the intended balance
 * @CRAFT_DIFFICULTY_HARD: more and stronger monsters
 *
 * How dangerous the world is.
 */
typedef enum
{
	CRAFT_DIFFICULTY_PEACEFUL,
	CRAFT_DIFFICULTY_EASY,
	CRAFT_DIFFICULTY_NORMAL,
	CRAFT_DIFFICULTY_HARD
} CraftDifficulty;

GType
craft_difficulty_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_DIFFICULTY (craft_difficulty_get_type())

const gchar *
craft_difficulty_to_string(
	CraftDifficulty difficulty
);

gboolean
craft_difficulty_from_string(
	const gchar  *text,
	CraftDifficulty *out
);

G_END_DECLS

#endif /* CRAFT_TYPES_H */
