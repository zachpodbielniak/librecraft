/* craft-mod-install.h - installing a mod from a folder or an archive
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_MOD_INSTALL_H
#define CRAFT_MOD_INSTALL_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include "craft-mod.h"

G_BEGIN_DECLS

/**
 * CRAFT_MOD_INSTALL_MAX_FILES:
 *
 * The most files (and folders) a mod being installed may have.
 */
#define CRAFT_MOD_INSTALL_MAX_FILES (4096)

/**
 * CRAFT_MOD_INSTALL_MAX_BYTES:
 *
 * The most bytes it may take on the disk, unpacked.
 */
#define CRAFT_MOD_INSTALL_MAX_BYTES (G_GUINT64_CONSTANT(64) * 1024 * 1024)

/**
 * CRAFT_MOD_INSTALL_WARNING:
 *
 * What whoever installs a mod with code is told first.
 */
#define CRAFT_MOD_INSTALL_WARNING \
	"This mod is a program. It runs with your rights: it can read, change and delete your files and use your " \
	"network. Install it only if you trust whoever made it."

CraftMod *
craft_mod_install_stage(
	const gchar  *source,
	const gchar  *mods_dir,
	GError      **error
);

gchar *
craft_mod_install_finish(
	CraftMod     *staged,
	const gchar  *mods_dir,
	gboolean      replace,
	GError      **error
);

void
craft_mod_install_cancel(
	CraftMod *staged
);

gchar *
craft_mod_install_dup_default_dir(void);

gchar **
craft_mod_dup_search_paths(
	const gchar * const *configured
);

G_END_DECLS

#endif /* CRAFT_MOD_INSTALL_H */
