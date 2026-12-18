/* craft-world-backup.h - whole-world backups as .tar.zst archives
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_WORLD_BACKUP_H
#define CRAFT_WORLD_BACKUP_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

gchar *
craft_world_backup_default_dir(
	const gchar *world_dir
);

gchar *
craft_world_backup_create(
	const gchar  *world_dir,
	const gchar  *backup_dir,
	const gchar  *label,
	GError      **error
);

gboolean
craft_world_backup_restore(
	const gchar  *archive_path,
	const gchar  *world_dir,
	GError      **error
);

G_END_DECLS

#endif /* CRAFT_WORLD_BACKUP_H */
