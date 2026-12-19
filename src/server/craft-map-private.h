/* craft-map-private.h - top-down map tiles of a world, for the web portal
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * CraftMap renders the world seen from above as PNG tiles.  A tile at
 * zoom Z is CRAFT_MAP_TILE_SIZE pixels square and each pixel is 2^Z
 * blocks, so tile (tx, tz) at zoom Z covers the blocks from
 * (tx * 128 * 2^Z, tz * 128 * 2^Z) on.
 *
 * Every chunk column (32 x 32 blocks) is summarised once: the colour of
 * its top block in each column of blocks, shaded by the slope and tinted
 * by the water above it.  A chunk's content comes from, newest first:
 * a live copy the server handed in (a loaded chunk players edited), the
 * chunk source (saves not written yet, then the region files) and
 * finally the world generator, which rebuilds every chunk nobody changed.
 *
 * Thread safe throughout.  Tiles are rendered on the map's own worker
 * threads; a request is answered on the caller's #GMainContext.
 */

#ifndef CRAFT_MAP_PRIVATE_H
#define CRAFT_MAP_PRIVATE_H

#include "librecraft.h"

G_BEGIN_DECLS

#define CRAFT_MAP_TILE_SIZE (128)
#define CRAFT_MAP_MAX_ZOOM  (2)

/**
 * CraftMapChunkFunc:
 * @user_data: the data given to craft_map_set_chunk_source()
 * @cx: chunk X
 * @cy: chunk Y
 * @cz: chunk Z
 * @out_chunk: (out) (transfer full) (nullable): the stored chunk
 *
 * Looks a chunk up in storage (pending saves, region files) without
 * generating it.  Runs on the map's worker threads.
 *
 * Returns: %TRUE when a stored chunk was found
 */
typedef gboolean (*CraftMapChunkFunc) (gpointer        user_data,
                                       gint            cx,
                                       gint            cy,
                                       gint            cz,
                                       LrgVoxelChunk **out_chunk);

/**
 * CraftMapTileFunc:
 * @png: (nullable): the tile as PNG, or %NULL when it could not be made
 * @user_data: the data given to craft_map_request_tile()
 *
 * Receives a rendered tile on the context it was asked from.
 */
typedef void (*CraftMapTileFunc) (GBytes   *png,
                                  gpointer  user_data);

#define CRAFT_TYPE_MAP (craft_map_get_type())
G_DECLARE_FINAL_TYPE(CraftMap, craft_map, CRAFT, MAP, GObject)

CraftMap *
craft_map_new(
	LrgVoxelBlockRegistry *registry,
	CraftWorldGenerator   *generator,
	gint                   min_y,
	gint                   max_y,
	guint                  threads,
	guint                  cache_columns,
	guint                  cache_tiles
);

void
craft_map_set_chunk_source(
	CraftMap          *self,
	CraftMapChunkFunc  func,
	gpointer           user_data,
	GDestroyNotify     destroy
);

void
craft_map_set_limit(
	CraftMap *self,
	gint      center_x,
	gint      center_z,
	gint      radius
);

gboolean
craft_map_tile_in_limit(
	CraftMap *self,
	gint      zoom,
	gint      tx,
	gint      tz
);

GBytes *
craft_map_lookup_tile(
	CraftMap *self,
	gint      zoom,
	gint      tx,
	gint      tz
);

void
craft_map_request_tile(
	CraftMap         *self,
	gint              zoom,
	gint              tx,
	gint              tz,
	GMainContext     *context,
	CraftMapTileFunc  func,
	gpointer          user_data,
	GDestroyNotify    destroy
);

GBytes *
craft_map_render_tile(
	CraftMap *self,
	gint      zoom,
	gint      tx,
	gint      tz
);

void
craft_map_update_chunk(
	CraftMap      *self,
	gint           cx,
	gint           cy,
	gint           cz,
	LrgVoxelChunk *copy
);

void
craft_map_forget_chunk(
	CraftMap *self,
	gint      cx,
	gint      cy,
	gint      cz
);

GArray *
craft_map_take_changes(
	CraftMap *self
);

guint64
craft_map_get_epoch(
	CraftMap *self
);

void
craft_map_shutdown(
	CraftMap *self
);

GBytes *
craft_map_encode_png(
	const guint8 *rgba,
	guint         width,
	guint         height
);

G_END_DECLS

#endif /* CRAFT_MAP_PRIVATE_H */
