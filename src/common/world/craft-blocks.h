/* craft-blocks.h - the game's block registry
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_BLOCKS_H
#define CRAFT_BLOCKS_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>

G_BEGIN_DECLS

LrgVoxelBlockRegistry *
craft_blocks_load(
	const gchar  *data_dir,
	GError      **error
);

gchar **
craft_blocks_get_names(
	LrgVoxelBlockRegistry *registry
);

gboolean
craft_blocks_check_names(
	LrgVoxelBlockRegistry  *registry,
	const gchar * const    *names,
	GError                **error
);

void
craft_blocks_untint_textured(
	LrgVoxelBlockRegistry *registry
);

G_END_DECLS

#endif /* CRAFT_BLOCKS_H */
