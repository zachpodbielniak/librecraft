/* craft-block-data-store.h - per-chunk block entities and block ticks on disk
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_BLOCK_DATA_STORE_H
#define CRAFT_BLOCK_DATA_STORE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CRAFT_BLOCK_DATA_TYPE_STRING:
 *
 * The GVariant type of one chunk's block data: its block entities
 * (position, kind, state) and its pending block ticks (position, ticks
 * left).
 */
#define CRAFT_BLOCK_DATA_TYPE_STRING "(a(iiisa{sv})a(iiiu))"

#define CRAFT_TYPE_BLOCK_DATA_STORE (craft_block_data_store_get_type())
G_DECLARE_FINAL_TYPE(CraftBlockDataStore, craft_block_data_store, CRAFT, BLOCK_DATA_STORE, GObject)

CraftBlockDataStore *
craft_block_data_store_new(
	const gchar *directory
);

GVariant *
craft_block_data_store_load_chunk(
	CraftBlockDataStore  *self,
	gint                  cx,
	gint                  cy,
	gint                  cz,
	GError              **error
);

void
craft_block_data_store_save_chunk(
	CraftBlockDataStore *self,
	gint                 cx,
	gint                 cy,
	gint                 cz,
	GVariant            *data
);

gboolean
craft_block_data_store_flush(
	CraftBlockDataStore  *self,
	GError              **error
);

G_END_DECLS

#endif /* CRAFT_BLOCK_DATA_STORE_H */
