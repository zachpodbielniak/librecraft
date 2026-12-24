/* craft-level-info.h - a world's identity and rules: level.yaml
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_LEVEL_INFO_H
#define CRAFT_LEVEL_INFO_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "../core/craft-types.h"

G_BEGIN_DECLS

/**
 * CraftLevelInfo:
 * @name: the world's display name
 * @seed: the generator seed
 * @generator: `overworld`, `classic`, `flat` or `void`
 * @mode: the world mode (0.54: `survival`, `zombie-survival`, ...;
 *   data/modes/), fixed when the world is made
 * @pursuit: how hard the horde follows a train one lives on (0.76), a
 *   #CraftPursuit; -1: as the mode has it
 * @min_y: lowest block (a multiple of 32)
 * @max_y: highest block (one below a multiple of 32)
 * @border: distance from 0,0 to the world border on X and Z
 * @spawn: (array fixed-size=3): where new players appear (feet)
 * @game_mode: the mode new players get
 * @difficulty: the world's difficulty
 * @hardcore: death is permanent
 * @time: world time in ticks (20 per second)
 * @created: ISO 8601 creation time
 * @version: the librecraft version that last wrote the file
 *
 * The contents of a world's `level.yaml`: fixed when the world is made
 * (seed, bounds, generator) plus the rules and clock that change in play.
 * A plain record owned by the server's global tick; copy it to hand it to
 * another thread.
 */
typedef struct
{
	gchar        *name;
	guint32       seed;
	gchar        *generator;
	gchar        *mode;
	gint          pursuit;
	gint          min_y;
	gint          max_y;
	gint          border;
	gdouble       spawn[3];
	CraftGameMode    game_mode;
	CraftDifficulty  difficulty;
	gboolean      hardcore;
	guint64       time;
	gchar        *created;
	gchar        *version;
} CraftLevelInfo;

GType
craft_level_info_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_LEVEL_INFO (craft_level_info_get_type())

CraftLevelInfo *
craft_level_info_new(void);

CraftLevelInfo *
craft_level_info_copy(
	const CraftLevelInfo *info
);

void
craft_level_info_free(
	CraftLevelInfo *info
);

CraftLevelInfo *
craft_level_info_load(
	const gchar  *path,
	GError      **error
);

gboolean
craft_level_info_save(
	const CraftLevelInfo  *info,
	const gchar        *path,
	GError            **error
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftLevelInfo, craft_level_info_free)

G_END_DECLS

#endif /* CRAFT_LEVEL_INFO_H */
