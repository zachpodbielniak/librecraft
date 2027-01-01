/* craft-model-table.h - which blocks are drawn as models (data/models.yaml)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The table says how a model file stands in the world: the block it is
 * drawn for, its size, its turn, how many blocks it is high, how far it is
 * seen.  It only names files and never opens a model, so the server's mod
 * check and the tests read it without a window.
 */

#ifndef CRAFT_MODEL_TABLE_H
#define CRAFT_MODEL_TABLE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include <libregnum.h>

G_BEGIN_DECLS

/**
 * CRAFT_MODEL_MAX_HEIGHT:
 *
 * The most blocks one entry may be high: a block and its `NAME_top`.
 */
#define CRAFT_MODEL_MAX_HEIGHT (2)

/**
 * CRAFT_MODEL_DEFAULT_RANGE:
 *
 * How far a model is drawn when its entry does not say, in blocks.
 */
#define CRAFT_MODEL_DEFAULT_RANGE (96.0f)

/**
 * CraftModelMoving:
 * @CRAFT_MODEL_MOVING_NONE: it stands still
 * @CRAFT_MODEL_MOVING_ROCK: it nods while the machine runs (the pumpjack)
 *
 * What moves of a model.
 */
typedef enum
{
	CRAFT_MODEL_MOVING_NONE,
	CRAFT_MODEL_MOVING_ROCK
} CraftModelMoving;

/**
 * CraftModelGlow:
 * @CRAFT_MODEL_GLOW_RUNNING: while the block's state says it runs (or, for a
 *   lamp, is lit)
 * @CRAFT_MODEL_GLOW_ALWAYS: always: a sign, a vending machine.  Also for
 *   blocks whose state holds something else, such as what a shop's fridge
 *   was filled with
 *
 * When the glowing parts of a model shine.
 */
typedef enum
{
	CRAFT_MODEL_GLOW_RUNNING,
	CRAFT_MODEL_GLOW_ALWAYS
} CraftModelGlow;

/**
 * CraftModelDef: (skip)
 * @name: what code calls it (the block's name unless `name:` says else)
 * @block: (nullable): the block drawn as this model, %NULL for a model that
 *   only code draws
 * @id: @block's id, 0 without one
 * @top: the id of the block's upper half when @height is 2, else 0
 * @file: the model's path
 * @far: (nullable): the path of its simpler form for far away
 * @icon: (nullable): the path of the item's picture
 * @turn: degrees that point the model's front where the block looks
 * @fill: blocks its longest side spans, centred on its block; 0 keeps the
 *   file's own size and place (one unit is one block)
 * @height: blocks it is high, 1 or 2
 * @range: how far it is drawn, in blocks
 * @shell: (nullable) (element-type guint16): other blocks that are not drawn
 *   either, because this model stands where they are (0.120)
 * @moving: what moves
 * @glow: when its glowing parts shine
 *
 * One entry of the table.
 */
typedef struct
{
	gchar            *name;
	gchar            *block;
	guint16           id;
	guint16           top;
	gchar            *file;
	gchar            *far;
	gchar            *icon;
	gfloat            turn;
	gfloat            fill;
	guint             height;
	gfloat            range;
	GArray           *shell;
	CraftModelMoving  moving;
	CraftModelGlow    glow;
} CraftModelDef;

typedef struct _CraftModelTable CraftModelTable;

CraftModelTable *
craft_model_table_load(
	const gchar            *data_dir,
	LrgVoxelBlockRegistry  *registry,
	GError                **error
);

gboolean
craft_model_table_add_dir(
	CraftModelTable  *self,
	const gchar      *dir,
	GError          **error
);

void
craft_model_table_free(
	CraftModelTable *self
);

guint
craft_model_table_get_count(
	const CraftModelTable *self
);

const CraftModelDef *
craft_model_table_get(
	const CraftModelTable *self,
	guint                  index
);

gint
craft_model_table_find(
	const CraftModelTable *self,
	const gchar           *name
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftModelTable, craft_model_table_free)

G_END_DECLS

#endif /* CRAFT_MODEL_TABLE_H */
