/* craft-saves.h - the single-player worlds in a saves directory
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_SAVES_H
#define CRAFT_SAVES_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "common/core/craft-types.h"

G_BEGIN_DECLS

/**
 * CraftWorldSummary:
 * @folder: the world's directory name inside the saves directory
 * @path: the world's full path
 * @name: the name shown for it (level.yaml `name`, else @folder)
 * @seed: its seed
 * @generator: its generator kind (overworld, classic, flat, void)
 * @mode: its world mode (0.54: survival, zombie-survival, ...)
 * @game_mode: the game mode new players start in
 * @difficulty: its difficulty
 * @hardcore: one life
 * @last_played: when it was last saved, in seconds since the epoch
 * @format: its save format (see craft_world_read_format_version())
 * @size: bytes on disk
 * @locked: a server or an editor has it open now
 * @problem: (nullable): why it cannot be played (unreadable, made by a
 *   newer librecraft), or %NULL
 *
 * What the world list shows of one save.  An immutable value: the list
 * is read again after any change.
 */
typedef struct
{
	gchar           *folder;
	gchar           *path;
	gchar           *name;
	guint32          seed;
	gchar           *generator;
	gchar           *mode;
	CraftGameMode    game_mode;
	CraftDifficulty  difficulty;
	gboolean         hardcore;
	gint64           last_played;
	guint            format;
	guint64          size;
	gboolean         locked;
	gchar           *problem;
} CraftWorldSummary;

GType
craft_world_summary_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_WORLD_SUMMARY (craft_world_summary_get_type())

CraftWorldSummary *
craft_world_summary_copy(
	const CraftWorldSummary *summary
);

void
craft_world_summary_free(
	CraftWorldSummary *summary
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftWorldSummary, craft_world_summary_free)

gchar *
craft_saves_resolve_dir(
	const gchar *configured
);

GPtrArray *
craft_saves_list(
	const gchar  *saves_dir,
	GError      **error
);

CraftWorldSummary *
craft_saves_describe(
	const gchar  *saves_dir,
	const gchar  *folder,
	GError      **error
);

gboolean
craft_saves_folder_is_valid(
	const gchar *folder
);

gchar *
craft_saves_folder_for_name(
	const gchar *saves_dir,
	const gchar *name
);

gboolean
craft_saves_rename(
	const gchar  *saves_dir,
	const gchar  *folder,
	const gchar  *name,
	GError      **error
);

gchar *
craft_saves_backup(
	const gchar  *saves_dir,
	const gchar  *folder,
	GError      **error
);

gboolean
craft_saves_delete(
	const gchar  *saves_dir,
	const gchar  *folder,
	gchar       **backup,
	GError      **error
);

G_END_DECLS

#endif /* CRAFT_SAVES_H */
