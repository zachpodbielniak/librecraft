/* lc-blocks.h - the game's block registry
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_BLOCKS_H
#define LC_BLOCKS_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>

G_BEGIN_DECLS

LrgVoxelBlockRegistry *
lc_blocks_load(
	const gchar  *data_dir,
	GError      **error
);

gchar **
lc_blocks_get_names(
	LrgVoxelBlockRegistry *registry
);

gboolean
lc_blocks_check_names(
	LrgVoxelBlockRegistry  *registry,
	const gchar * const    *names,
	GError                **error
);

G_END_DECLS

#endif /* LC_BLOCKS_H */
