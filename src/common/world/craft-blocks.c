/* craft-blocks.c - the game's block registry
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Blocks are libregnum voxel blocks loaded from data/blocks.yaml, so the
 * same registry drives the server, the client's mesher and lrgeditor.
 * Ids are positions in that file.  At login the server sends every name
 * in id order and the client checks its own registry agrees.
 */

#include "librecraft.h"

/**
 * craft_blocks_load:
 * @data_dir: (nullable): the data directory, or %NULL for craft_get_data_dir()
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the registry from `blocks.yaml`
 */
LrgVoxelBlockRegistry *
craft_blocks_load(
	const gchar  *data_dir,
	GError      **error
){
	g_autoptr(LrgVoxelBlockRegistry) registry = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GError) local = NULL;

	path = g_build_filename(data_dir != NULL ? data_dir : craft_get_data_dir(), "blocks.yaml", NULL);
	registry = lrg_voxel_block_registry_new();
	if (!lrg_voxel_block_registry_load_from_file(registry, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return NULL;
	}
	return g_steal_pointer(&registry);
}

/**
 * craft_blocks_get_names:
 * @registry: a block registry
 *
 * Returns: (transfer full) (array zero-terminated=1): every block name in
 *   id order, starting with id 1 (air is implied)
 */
gchar **
craft_blocks_get_names(
	LrgVoxelBlockRegistry *registry
){
	GPtrArray *out;
	guint n;
	guint id;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), NULL);

	out = g_ptr_array_new();
	n = lrg_voxel_block_registry_get_count(registry);
	for (id = 1; id < n; id++)
		g_ptr_array_add(out, g_strdup(lrg_voxel_block_registry_get_name(registry, (guint16)id)));
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/**
 * craft_blocks_check_names:
 * @registry: our registry
 * @names: (array zero-terminated=1): the peer's block names in id order
 * @error: return location for a #GError
 *
 * Returns: %TRUE when every id means the same block on both sides
 */
gboolean
craft_blocks_check_names(
	LrgVoxelBlockRegistry  *registry,
	const gchar * const    *names,
	GError                **error
){
	g_auto(GStrv) ours = NULL;
	guint i;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), FALSE);
	g_return_val_if_fail(names != NULL, FALSE);

	ours = craft_blocks_get_names(registry);
	for (i = 0; names[i] != NULL || ours[i] != NULL; i++)
	{
		if (g_strcmp0(names[i], ours[i]) != 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY,
			            "block %u is \"%s\" on the server but \"%s\" here (different game data or mods)",
			            i + 1, names[i] != NULL ? names[i] : "(none)", ours[i] != NULL ? ours[i] : "(none)");
			return FALSE;
		}
	}
	return TRUE;
}
