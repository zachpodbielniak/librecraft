/* craft-world-upgrade-steps.c - the built-in world format converters
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One function per format change, each converting format N to N + 1 and
 * nothing else.  To change the save format:
 *
 *   1. bump CRAFT_WORLD_FORMAT_VERSION (craft-world-upgrade.h) and note
 *      what the new format is in its comment;
 *   2. add `upgrade_N_to_N1()` here and register it in
 *      craft_world_upgrade_add_default_steps();
 *   3. add a format-N fixture world to the upgrade tests.
 *
 * Steps never call code that parses the *current* format (CraftLevelInfo,
 * sessions): that code changes later, and an old step must keep working
 * on the files exactly as format N wrote them.
 */

#include "librecraft.h"

#include <string.h>

/* ── format 1 → 2 ────────────────────────────────────────────────────── */

/*
 * add_survival_stats:
 *
 * Format 2 players have health, food and an inventory (empty for players
 * who joined before survival existed).
 */
static gboolean
add_survival_stats(
	YamlMapping  *root,
	gpointer      user_data,
	GError      **error
){
	(void)user_data;
	(void)error;
	if (!yaml_mapping_has_member(root, "health"))
		yaml_mapping_set_int_member(root, "health", 20);
	if (!yaml_mapping_has_member(root, "food"))
		yaml_mapping_set_int_member(root, "food", 20);
	if (!yaml_mapping_has_member(root, "inventory"))
	{
		g_autoptr(YamlSequence) empty = yaml_sequence_new();

		yaml_mapping_set_sequence_member(root, "inventory", empty);
	}
	return TRUE;
}

static gboolean
upgrade_1_to_2(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *players = g_build_filename(ctx->world_dir, "players", NULL);
	g_autoptr(GDir) dir = NULL;
	const gchar *name;

	(void)user_data;
	if (!g_file_test(players, G_FILE_TEST_IS_DIR))
		return TRUE;
	dir = g_dir_open(players, 0, error);
	if (dir == NULL)
		return FALSE;
	while ((name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = NULL;

		if (!g_str_has_suffix(name, ".yaml"))
			continue;
		path = g_build_filename(players, name, NULL);
		if (!craft_world_upgrade_edit_yaml(path, add_survival_stats, NULL, error))
			return FALSE;
	}
	return TRUE;
}

/* ── format 2 → 3 ────────────────────────────────────────────────────── */

/*
 * upgrade_2_to_3:
 *
 * Format 3 keeps block entities and block ticks in blockdata/.  Format 2
 * had none (its furnaces were plain blocks: the server gives such a block
 * its entity when a player first uses it), so the directory starts empty.
 */
static gboolean
upgrade_2_to_3(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *dir = g_build_filename(ctx->world_dir, "blockdata", NULL);

	(void)user_data;
	if (g_mkdir_with_parents(dir, 0755) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create %s: %s", dir, g_strerror(errno));
		return FALSE;
	}
	return TRUE;
}

/* ── format 3 → 4 ────────────────────────────────────────────────────── */

/*
 * upgrade_3_to_4:
 *
 * Format 4 records the oil drawn from each reservoir in oil.yaml.  Older
 * worlds had no wells, so every reservoir is untouched.
 */
static gboolean
upgrade_3_to_4(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *path = g_build_filename(ctx->world_dir, "oil.yaml", NULL);

	(void)user_data;
	if (g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	return g_file_set_contents(path, "# Oil drawn from each reservoir (by reservoir cell), in millibuckets.\n"
	                                 "# Written by the server; reservoirs not listed are untouched.\n"
	                                 "reservoirs: []\n", -1, error);
}

/* ── format 4 → 5 ────────────────────────────────────────────────────── */

/*
 * upgrade_4_to_5:
 *
 * Format 5 keeps each computer's files in computers/<id>/; older worlds
 * had no computers.
 */
static gboolean
upgrade_4_to_5(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *dir = g_build_filename(ctx->world_dir, "computers", NULL);

	(void)user_data;
	if (g_mkdir_with_parents(dir, 0755) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create %s: %s", dir, g_strerror(errno));
		return FALSE;
	}
	return TRUE;
}

/* ── format 5 → 6 ────────────────────────────────────────────────────── */

/* blocks added with format 6: they sit at the end of blocks.yaml */
#define BLOCKS_ADDED_IN_6 (1)

/*
 * How many blocks (air aside) blocks.yaml had when format 6 was current.
 * Item ids are the blocks, then items.yaml, so a format 6 item id past
 * this many was an items.yaml entry; later builds append blocks, which
 * moves those entries up by the number added.  Never derive this from
 * the running build's registry: it keeps growing.
 */
#define BLOCKS_AT_FORMAT_6 (58)

/*
 * shift_state_items:
 *
 * A format 5 block entity's contents, by id in the 0.8 numbering (the
 * blocks then items.yaml, without the blocks added since), renumbered for
 * this build and given names (craft_item_registry_name_state_items()).
 */
static GVariant *
shift_state_items(
	CraftItemRegistry *items,
	guint              old_blocks,
	guint              now_blocks,
	GVariant          *state
){
	g_autoptr(GVariant) old = g_variant_lookup_value(state, "items", G_VARIANT_TYPE("a(qqq)"));
	g_autoptr(GVariant) named = g_variant_lookup_value(state, "item-names", G_VARIANT_TYPE("as"));
	GVariantBuilder out;
	GVariantDict dict;
	GVariantIter iter;
	guint16 item;
	guint16 count;
	guint16 damage;

	if (old == NULL)
		return g_variant_ref(state);
	/*
	 * Fix: CWE-682 Incorrect Calculation (the step is not repeatable) - a state that already carries
	 * `item-names` was written by this step (a first run that stopped
	 * before the world's version was raised, or a world saved by this
	 * build): its ids are current.  Shifting them again would turn every
	 * item past the blocks into the next one.
	 */
	if (named != NULL)
		return g_variant_ref(state);
	g_variant_builder_init(&out, G_VARIANT_TYPE("a(qqq)"));
	g_variant_iter_init(&iter, old);
	while (g_variant_iter_next(&iter, "(qqq)", &item, &count, &damage))
	{
		/* ids past the old blocks were items.yaml entries: the new blocks come before them now */
		if (item != CRAFT_ITEM_NONE && item > old_blocks && item <= G_MAXUINT16 - BLOCKS_ADDED_IN_6)
			item = (guint16)(item + BLOCKS_ADDED_IN_6);
		/* then from the format 6 numbering to this build's, to name it */
		if (item != CRAFT_ITEM_NONE && item > BLOCKS_AT_FORMAT_6 && now_blocks >= BLOCKS_AT_FORMAT_6 &&
		    item <= G_MAXUINT16 - (now_blocks - BLOCKS_AT_FORMAT_6))
			item = (guint16)(item + (now_blocks - BLOCKS_AT_FORMAT_6));
		g_variant_builder_add(&out, "(qqq)", item, count, damage);
	}
	g_variant_dict_init(&dict, state);
	g_variant_dict_insert_value(&dict, "items", g_variant_builder_end(&out));
	return craft_item_registry_name_state_items(items, g_variant_dict_end(&dict));
}

/*
 * rename_block_data:
 *
 * Rewrites every blockdata/ section file: each block entity's contents
 * renumbered and named (see shift_state_items()); block ticks as they were.
 */
static gboolean
rename_block_data(
	const gchar        *world_dir,
	CraftItemRegistry  *items,
	guint               old_blocks,
	guint               now_blocks,
	GError            **error
){
	g_autofree gchar *dir = g_build_filename(world_dir, "blockdata", NULL);
	g_autoptr(GDir) d = g_dir_open(dir, 0, NULL);
	const gchar *name;

	while (d != NULL && (name = g_dir_read_name(d)) != NULL)
	{
		g_autofree gchar *path = NULL;
		g_autofree gchar *contents = NULL;
		gsize length;
		g_autoptr(GBytes) bytes = NULL;
		g_autoptr(GVariant) root = NULL;
		g_autoptr(GVariant) written = NULL;
		GVariantBuilder sections;
		GVariantIter iter;
		gint cx;
		gint cy;
		gint cz;
		GVariant *chunk;

		if (!g_str_has_suffix(name, ".gvariant"))
			continue;
		path = g_build_filename(dir, name, NULL);
		if (!g_file_get_contents(path, &contents, &length, error))
			return FALSE;
		bytes = g_bytes_new_take(g_steal_pointer(&contents), length);
		root = g_variant_ref_sink(g_variant_new_from_bytes(G_VARIANT_TYPE("a((iii)v)"), bytes, FALSE));
		if (!g_variant_is_normal_form(root))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: damaged block data", path);
			return FALSE;
		}
		g_variant_builder_init(&sections, G_VARIANT_TYPE("a((iii)v)"));
		g_variant_iter_init(&iter, root);
		while (g_variant_iter_next(&iter, "((iii)v)", &cx, &cy, &cz, &chunk))
		{
			g_autoptr(GVariant) owned = chunk;
			g_autoptr(GVariant) entities = NULL;
			g_autoptr(GVariant) ticks = NULL;
			GVariantBuilder be;
			GVariantIter ei;
			gint x;
			gint y;
			gint z;
			const gchar *kind;
			GVariant *state;

			/*
			 * Fix: CWE-459 Incomplete Cleanup / data loss - a chunk entry of any
			 * other shape was left out of the rewritten file, and so lost.  What
			 * this step does not understand is carried over untouched.
			 */
			if (!g_variant_is_of_type(owned, G_VARIANT_TYPE(CRAFT_BLOCK_DATA_TYPE_STRING)))
			{
				g_variant_builder_add(&sections, "((iii)v)", cx, cy, cz, owned);
				continue;
			}
			entities = g_variant_get_child_value(owned, 0);
			ticks = g_variant_get_child_value(owned, 1);
			g_variant_builder_init(&be, G_VARIANT_TYPE("a(iiisa{sv})"));
			g_variant_iter_init(&ei, entities);
			while (g_variant_iter_next(&ei, "(iii&s@a{sv})", &x, &y, &z, &kind, &state))
			{
				g_autoptr(GVariant) old_state = state;
				g_autoptr(GVariant) named = shift_state_items(items, old_blocks, now_blocks, old_state);

				g_variant_builder_add(&be, "(iiis@a{sv})", x, y, z, kind, named);
			}
			g_variant_builder_add(&sections, "((iii)v)", cx, cy, cz,
			                      g_variant_new("(@a(iiisa{sv})@a(iiiu))", g_variant_builder_end(&be), ticks));
		}
		written = g_variant_ref_sink(g_variant_builder_end(&sections));
		if (!g_file_set_contents(path, g_variant_get_data(written), (gssize)g_variant_get_size(written), error))
			return FALSE;
	}
	return TRUE;
}

/*
 * upgrade_5_to_6:
 *
 * Format 6 block entities save their contents by item name as well as
 * id; format 5 ids were numbered without the blocks added since (item
 * ids are the blocks, then items.yaml), so they are renumbered first.
 *
 * Format 6 region files carry the name of every block id they use
 * (libregnum 0.19's region format 2), so a world whose blocks are added,
 * removed or reordered (mods) loads by name; chunks may also hold block
 * states (a lit furnace).  Older files name nothing: their ids are this
 * build's, since blocks.yaml only ever grows at the end.  Each stored
 * chunk is read and written back through a store that knows the block
 * names, so every region file names its blocks from now on.
 */
static gboolean
upgrade_5_to_6(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *regions = g_build_filename(ctx->world_dir, "regions", NULL);
	g_autoptr(LrgVoxelBlockRegistry) blocks = NULL;
	g_autoptr(LrgVoxelRegionStore) store = NULL;
	g_autoptr(GArray) chunks = NULL;
	guint i;

	(void)user_data;
	blocks = craft_blocks_load(NULL, error);
	if (blocks == NULL)
		return FALSE;
	/* 1. block entity contents: renumbered for the added blocks, and named */
	{
		g_autoptr(CraftItemRegistry) items = craft_item_registry_load(blocks, NULL, error);

		if (items == NULL)
			return FALSE;
		if (!rename_block_data(ctx->world_dir, items, BLOCKS_AT_FORMAT_6 - BLOCKS_ADDED_IN_6,
		                       lrg_voxel_block_registry_get_count(blocks) - 1, error))
			return FALSE;
	}
	/* 2. region files name their blocks */
	if (!g_file_test(regions, G_FILE_TEST_IS_DIR))
		return TRUE;
	store = lrg_voxel_region_store_new(regions);
	lrg_voxel_region_store_set_registry(store, blocks);
	chunks = lrg_voxel_region_store_list_chunks(store, error);
	if (chunks == NULL)
		return FALSE;
	for (i = 0; i + 2 < chunks->len; i += 3)
	{
		gint cx = g_array_index(chunks, gint, i);
		gint cy = g_array_index(chunks, gint, i + 1);
		gint cz = g_array_index(chunks, gint, i + 2);
		g_autoptr(LrgVoxelChunk) chunk = NULL;

		if (!lrg_voxel_region_store_load_chunk(store, cx, cy, cz, &chunk, error))
			return FALSE;
		if (chunk != NULL && !lrg_voxel_region_store_save_chunk(store, cx, cy, cz, chunk, error))
			return FALSE;
	}
	return lrg_voxel_region_store_flush(store, error);
}

/* ── format 6 → 7 ────────────────────────────────────────────────────── */

/*
 * upgrade_6_to_7:
 *
 * Format 7 (0.15) names the classic terrain generator `classic` (it was
 * `default`; new worlds use `overworld`), and players may carry a bed's
 * `spawn`.  Only level.yaml's `generator` changes: an old world keeps
 * the terrain it was made with, so new chunks still match old ones.
 * Edited as text so its comments and every other key stay as they are.
 */
static gboolean
upgrade_6_to_7(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *path = g_build_filename(ctx->world_dir, "level.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;
	GString *out;
	guint i;

	(void)user_data;
	if (!g_file_get_contents(path, &text, NULL, error))
		return FALSE;
	lines = g_strsplit(text, "\n", -1);
	out = g_string_new(NULL);
	for (i = 0; lines[i] != NULL; i++)
	{
		const gchar *l = lines[i];

		if (g_str_has_prefix(l, "generator:"))
		{
			g_autofree gchar *v = g_strstrip(g_strdup(l + strlen("generator:")));
			gchar *hash = strstr(v, " #");

			/* Fix: CWE-20 — `generator: default  # note` kept the old name (and the world then failed to load) */
			if (hash != NULL)
			{
				*hash = '\0';
				g_strchomp(v);
			}

			if (g_strcmp0(v, "default") == 0 || g_strcmp0(v, "\"default\"") == 0 || g_strcmp0(v, "'default'") == 0)
				l = "generator: classic";
		}
		g_string_append(out, l);
		if (lines[i + 1] != NULL)
			g_string_append_c(out, '\n');
	}
	if (!g_file_set_contents(path, out->str, (gssize)out->len, error))
	{
		g_string_free(out, TRUE);
		return FALSE;
	}
	g_string_free(out, TRUE);
	return TRUE;
}

/* ── format 7 → 8 ────────────────────────────────────────────────────── */

/*
 * upgrade_7_to_8:
 *
 * Format 8 (0.20) simulates fluids by amount: a fluid cell's block state
 * holds its millibuckets (state 0 is a full, still cell, so sources and
 * generated seas need no change).  The old flowing blocks drew water by
 * distance from its source; each becomes water (or lava) holding what it
 * looked like it held: water_flow_N (1..7) 1000 - 125 N mB, lava_flow_N
 * (1..3) 1000 - 250 N mB.  Only chunks holding one of them are written.
 */
static gboolean
upgrade_7_to_8(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *regions = g_build_filename(ctx->world_dir, "regions", NULL);
	g_autoptr(LrgVoxelBlockRegistry) blocks = NULL;
	g_autoptr(LrgVoxelRegionStore) store = NULL;
	g_autoptr(GArray) chunks = NULL;
	guint16 legacy[2][8];
	guint16 target[2];
	guint16 step[2] = { 125, 250 };
	guint level;
	guint kind;
	guint i;

	(void)user_data;
	if (!g_file_test(regions, G_FILE_TEST_IS_DIR))
		return TRUE;
	blocks = craft_blocks_load(NULL, error);
	if (blocks == NULL)
		return FALSE;
	target[0] = lrg_voxel_block_registry_lookup(blocks, "water");
	target[1] = lrg_voxel_block_registry_lookup(blocks, "lava");
	for (kind = 0; kind < 2; kind++)
		for (level = 0; level < 8; level++)
		{
			g_autofree gchar *name = g_strdup_printf("%s_flow_%u", kind == 0 ? "water" : "lava", level);

			legacy[kind][level] = (level == 0) ? LRG_VOXEL_AIR : lrg_voxel_block_registry_lookup(blocks, name);
		}

	store = lrg_voxel_region_store_new(regions);
	lrg_voxel_region_store_set_registry(store, blocks);
	chunks = lrg_voxel_region_store_list_chunks(store, error);
	if (chunks == NULL)
		return FALSE;
	for (i = 0; i + 2 < chunks->len; i += 3)
	{
		gint cx = g_array_index(chunks, gint, i);
		gint cy = g_array_index(chunks, gint, i + 1);
		gint cz = g_array_index(chunks, gint, i + 2);
		g_autoptr(LrgVoxelChunk) chunk = NULL;
		gboolean any = FALSE;
		guint x;
		guint y;
		guint z;

		if (!lrg_voxel_region_store_load_chunk(store, cx, cy, cz, &chunk, error))
			return FALSE;
		if (chunk == NULL)
			continue;
		for (kind = 0; kind < 2 && !any; kind++)
			for (level = 1; level < 8 && !any; level++)
				any = legacy[kind][level] != LRG_VOXEL_AIR && lrg_voxel_chunk_count_id(chunk, legacy[kind][level]) > 0;
		if (!any)
			continue;
		for (z = 0; z < LRG_VOXEL_CHUNK_SIZE; z++)
			for (y = 0; y < LRG_VOXEL_CHUNK_SIZE; y++)
				for (x = 0; x < LRG_VOXEL_CHUNK_SIZE; x++)
				{
					guint16 id = lrg_voxel_chunk_get(chunk, x, y, z);

					if (id == LRG_VOXEL_AIR)
						continue;
					for (kind = 0; kind < 2; kind++)
						for (level = 1; level < 8; level++)
							if (legacy[kind][level] != LRG_VOXEL_AIR && id == legacy[kind][level] &&
							    target[kind] != LRG_VOXEL_AIR)
							{
								guint amount = (guint)MAX(1000 - (gint)step[kind] * (gint)level, 50);

								lrg_voxel_chunk_set_full(chunk, x, y, z, target[kind],
								                         lrg_voxel_fluid_state_new(amount, LRG_VOXEL_FLUID_FLOW_NONE,
								                                                   FALSE));
							}
				}
		if (!lrg_voxel_region_store_save_chunk(store, cx, cy, cz, chunk, error))
			return FALSE;
	}
	return lrg_voxel_region_store_flush(store, error);
}

/* ── format 8 → 9 ────────────────────────────────────────────────────── */

/* one format 8 block entity's state in format 9 (@kind may change) */
static GVariant *
power_state(
	const gchar  *kind,
	GVariant     *state,
	const gchar **out_kind
){
	GVariantDict d;
	guint burn = 0;

	*out_kind = kind;
	g_variant_dict_init(&d, state);
	/* the pumpjack's and refinery's "energy" store is gone: they draw watts */
	g_variant_dict_remove(&d, "energy");
	if (g_strcmp0(kind, "combustion_generator") == 0)
	{
		/* the generator is a power unit: the fuel burning becomes heat in hand */
		*out_kind = "power_unit";
		if (g_variant_dict_lookup(&d, "burn", "u", &burn))
			g_variant_dict_insert(&d, "heat-j", "d", (gdouble)burn * 15000.0);
		g_variant_dict_remove(&d, "burn");
		g_variant_dict_remove(&d, "burn-total");
	}
	return g_variant_dict_end(&d);
}

/*
 * upgrade_8_to_9:
 *
 * Format 9 (0.25) has electricity: the combustion generator's block entity
 * is a power unit (kind "power_unit", the fuel it was burning kept as heat
 * in hand, its "E" store dropped), and the pumpjack and refinery lose
 * their "energy" store (they draw watts from a network).  Only blockdata/
 * changes; anything this step does not understand is carried over.
 */
static gboolean
upgrade_8_to_9(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *dir = g_build_filename(ctx->world_dir, "blockdata", NULL);
	g_autoptr(GDir) d = g_dir_open(dir, 0, NULL);
	const gchar *name;

	(void)user_data;
	while (d != NULL && (name = g_dir_read_name(d)) != NULL)
	{
		g_autofree gchar *path = NULL;
		g_autofree gchar *contents = NULL;
		gsize length;
		g_autoptr(GBytes) bytes = NULL;
		g_autoptr(GVariant) root = NULL;
		g_autoptr(GVariant) written = NULL;
		GVariantBuilder sections;
		GVariantIter iter;
		gint cx;
		gint cy;
		gint cz;
		GVariant *chunk;

		if (!g_str_has_suffix(name, ".gvariant"))
			continue;
		path = g_build_filename(dir, name, NULL);
		if (!g_file_get_contents(path, &contents, &length, error))
			return FALSE;
		bytes = g_bytes_new_take(g_steal_pointer(&contents), length);
		root = g_variant_ref_sink(g_variant_new_from_bytes(G_VARIANT_TYPE("a((iii)v)"), bytes, FALSE));
		if (!g_variant_is_normal_form(root))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: damaged block data", path);
			return FALSE;
		}
		g_variant_builder_init(&sections, G_VARIANT_TYPE("a((iii)v)"));
		g_variant_iter_init(&iter, root);
		while (g_variant_iter_next(&iter, "((iii)v)", &cx, &cy, &cz, &chunk))
		{
			g_autoptr(GVariant) owned = chunk;
			g_autoptr(GVariant) entities = NULL;
			g_autoptr(GVariant) ticks = NULL;
			GVariantBuilder be;
			GVariantIter ei;
			gint x;
			gint y;
			gint z;
			const gchar *kind;
			GVariant *state;

			if (!g_variant_is_of_type(owned, G_VARIANT_TYPE(CRAFT_BLOCK_DATA_TYPE_STRING)))
			{
				g_variant_builder_add(&sections, "((iii)v)", cx, cy, cz, owned);
				continue;
			}
			entities = g_variant_get_child_value(owned, 0);
			ticks = g_variant_get_child_value(owned, 1);
			g_variant_builder_init(&be, G_VARIANT_TYPE("a(iiisa{sv})"));
			g_variant_iter_init(&ei, entities);
			while (g_variant_iter_next(&ei, "(iii&s@a{sv})", &x, &y, &z, &kind, &state))
			{
				g_autoptr(GVariant) old_state = state;
				const gchar *new_kind = kind;
				GVariant *now = power_state(kind, old_state, &new_kind);

				g_variant_builder_add(&be, "(iiis@a{sv})", x, y, z, new_kind, now);
			}
			g_variant_builder_add(&sections, "((iii)v)", cx, cy, cz,
			                      g_variant_new("(@a(iiisa{sv})@a(iiiu))", g_variant_builder_end(&be), ticks));
		}
		written = g_variant_ref_sink(g_variant_builder_end(&sections));
		if (!g_file_set_contents(path, g_variant_get_data(written), (gssize)g_variant_get_size(written), error))
			return FALSE;
	}
	return TRUE;
}

/* ── format 9 → 10 ───────────────────────────────────────────────────── */

/*
 * upgrade_9_to_10:
 *
 * Format 10 (0.26) adds what a format 9 world cannot hold yet: fracked
 * shale sectors in oil.yaml (absent: none fracked) and plant block
 * entities.  Nothing changes in the files; the step records the format.
 */
static gboolean
upgrade_9_to_10(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* ── format 10 → 11 ──────────────────────────────────────────────────── */

/*
 * upgrade_10_to_11:
 *
 * Format 11 (0.27) keeps global networks as a graph in networks.yaml (so
 * they run where nothing is loaded): every high-voltage line block a
 * format 10 world already has is found in its region files and listed
 * there.  No pipelines or substations existed before.
 */
static gboolean
upgrade_10_to_11(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *regions = g_build_filename(ctx->world_dir, "regions", NULL);
	g_autofree gchar *path = g_build_filename(ctx->world_dir, "networks.yaml", NULL);
	g_autoptr(GString) text = g_string_new("# Global networks (pipelines, transmission lines) and chunk loaders.\n"
	                                       "# Written by the server; positions are blocks.\npower:\n");
	g_autoptr(LrgVoxelBlockRegistry) blocks = NULL;
	g_autoptr(LrgVoxelRegionStore) store = NULL;
	g_autoptr(GArray) chunks = NULL;
	guint16 line;
	guint found = 0;
	guint i;

	(void)user_data;
	if (g_file_test(regions, G_FILE_TEST_IS_DIR))
	{
		blocks = craft_blocks_load(NULL, error);
		if (blocks == NULL)
			return FALSE;
		line = lrg_voxel_block_registry_lookup(blocks, "hv_line");
		store = lrg_voxel_region_store_new(regions);
		lrg_voxel_region_store_set_registry(store, blocks);
		chunks = lrg_voxel_region_store_list_chunks(store, error);
		if (chunks == NULL)
			return FALSE;
		for (i = 0; line != LRG_VOXEL_AIR && i + 2 < chunks->len; i += 3)
		{
			gint cx = g_array_index(chunks, gint, i);
			gint cy = g_array_index(chunks, gint, i + 1);
			gint cz = g_array_index(chunks, gint, i + 2);
			g_autoptr(LrgVoxelChunk) chunk = NULL;
			guint x;
			guint y;
			guint z;

			/*
			 * Fix: CWE-754 improper check of an exceptional condition: one damaged chunk
			 * must not make the whole world impossible to upgrade (and open).  It is
			 * skipped with a warning, as the server would skip it on load; the
			 * lines it held are lost with it.
			 */
			{
				g_autoptr(GError) damaged = NULL;

				if (!lrg_voxel_region_store_load_chunk(store, cx, cy, cz, &chunk, &damaged))
				{
					g_warning("upgrade 10 to 11: skipping damaged chunk %d %d %d: %s", cx, cy, cz,
					          damaged != NULL ? damaged->message : "?");
					continue;
				}
			}
			if (chunk == NULL || lrg_voxel_chunk_count_id(chunk, line) == 0)
				continue;
			for (z = 0; z < LRG_VOXEL_CHUNK_SIZE; z++)
				for (y = 0; y < LRG_VOXEL_CHUNK_SIZE; y++)
					for (x = 0; x < LRG_VOXEL_CHUNK_SIZE; x++)
						/* Fix: CWE-770 no more than networks.yaml may hold (craft-network.c: NET_MAX_NODES) */
						if (found < 262144u && lrg_voxel_chunk_get(chunk, x, y, z) == line)
						{
							g_string_append_printf(text, "  - [%d, %d, %d]\n", cx * LRG_VOXEL_CHUNK_SIZE + (gint)x,
							                       cy * LRG_VOXEL_CHUNK_SIZE + (gint)y, cz * LRG_VOXEL_CHUNK_SIZE + (gint)z);
							found++;
						}
		}
	}
	if (found == 0)
		g_string_append(text, "  []\n");
	g_string_append(text, "pipe:\n  []\nends:\n  []\n");
	return g_file_set_contents(path, text->str, (gssize)text->len, error);
}

/* ── format 11 → 12 ──────────────────────────────────────────────────── */

/*
 * upgrade_11_to_12:
 *
 * Format 12 (0.30) may hold vehicles.yaml; no vehicles existed before,
 * so there is nothing to convert: a world without the file has none.
 */
static gboolean
upgrade_11_to_12(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* ── format 12 → 13 ──────────────────────────────────────────────────── */

/*
 * upgrade_12_to_13:
 *
 * Format 13 (0.31) lists portal blocks in networks.yaml; no portals
 * existed before, and the Deep's band was never generated, so there is
 * nothing to convert.
 */
static gboolean
upgrade_12_to_13(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* ── format 13 → 14 ──────────────────────────────────────────────────── */

/*
 * upgrade_13_to_14:
 *
 * Format 14 (0.34) adds optional keys to vehicles.yaml (uid, towed-by,
 * lights); a vehicle without them gets a new id, unhitched and dark, which
 * is what it was.  Nothing to convert.
 */
static gboolean
upgrade_13_to_14(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/*
 * upgrade_14_to_15:
 *
 * Format 15 (0.36) adds poles: and spans: to networks.yaml.  A world from
 * before has neither (utility poles are new), so nothing to convert.
 */
static gboolean
upgrade_14_to_15(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/*
 * upgrade_15_to_16:
 *
 * Format 16 (0.37) adds trade stalls' block entities to blockdata/.  A
 * world from before has no stalls (they are new), so nothing to convert;
 * its chunks generated from now on get settlements.
 */
static gboolean
upgrade_15_to_16(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/*
 * upgrade_16_to_17:
 *
 * Format 17 (0.39) gives item stacks a data word and adds disks/.  Every
 * reader takes an older stack as data 0 (craft_item_stacks_normalise()),
 * and a world from before has no floppies, so nothing to convert.
 */
static gboolean
upgrade_16_to_17(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/*
 * upgrade_17_to_18:
 *
 * Format 18 (0.40) adds robots.yaml.  A world from before has no robots,
 * so nothing to convert: a world without the file has none.
 */
static gboolean
upgrade_17_to_18(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/*
 * upgrade_18_to_19:
 *
 * Format 19 (0.41) lets a player's file hold what they wear (armour:) and
 * keeps sentry turrets' targets in blockdata/.  A world from before has
 * neither: a player without the key wears nothing, so nothing to convert.
 */
static gboolean
upgrade_18_to_19(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/*
 * upgrade_19_to_20:
 *
 * Format 20 (0.42) adds animals.yaml (kept animals), a player's
 * saturation, farmland's water, fertility and salt in its state (state 0,
 * all older farmland, reads as dry, fertility 4, no salt) and sprinklers
 * in blockdata/.  Nothing to convert.
 */
static gboolean
upgrade_19_to_20(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/*
 * upgrade_20_to_21:
 *
 * Format 21 (0.43) adds claims.yaml (land claims, their trust and flags,
 * and bought or granted claim area), claims-audit.log, and a player's
 * time played.  A world from before has no claims: nothing to convert.
 */
static gboolean
upgrade_20_to_21(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/*
 * upgrade_21_to_22:
 *
 * Format 22 (0.44) adds progression.yaml (the tech tree's research, teams,
 * stats and the orbit record) and block entities' owners.  A world made
 * before has no research: it plays on with progression off (`mode: off`),
 * which an operator may change with /research mode.
 */
static gboolean
upgrade_21_to_22(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *path = g_build_filename(ctx->world_dir, "progression.yaml", NULL);

	(void)user_data;
	if (g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	return g_file_set_contents(path, "# Progression: written by the 0.44 upgrade (the world was made before research).\n"
	                                 "mode: off\nsatellites: 0\nresearch: {}\nteams: {}\nstats: {}\n", -1, error);
}

/*
 * upgrade_22_to_23:
 *
 * Format 23 (0.46) adds spills.yaml: oil on the ground (stained ground,
 * films, watched oil cells; docs/gameplay/spills.org).  A world made before
 * has none.  Its generator kind is kept: an `overworld` world never gets
 * the new grass or oil pools, which belong to `overworld2`.
 */
static gboolean
upgrade_22_to_23(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *path = g_build_filename(ctx->world_dir, "spills.yaml", NULL);

	(void)user_data;
	if (g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	return g_file_set_contents(path, "# Oil spills: written by the 0.46 upgrade (the world had none).\ncells: []\n", -1, error);
}

/*
 * upgrade_23_to_24:
 *
 * Format 24 (0.47) adds pollution.yaml: the air's level per column and
 * what each player has put in it.  A world made before has clean air.
 */
static gboolean
upgrade_23_to_24(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *path = g_build_filename(ctx->world_dir, "pollution.yaml", NULL);

	(void)user_data;
	if (g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	return g_file_set_contents(path, "# Pollution: written by the 0.47 upgrade (the air was clean).\ncolumns: []\nemitted: {}\n", -1, error);
}

/*
 * upgrade_24_to_25:
 *
 * Format 25 (0.48) adds railways.yaml: railway track (nodes and the
 * pieces between them), stations, signals, overhead line masts, water
 * towers, points levers and trains.  A world made before has none.
 */
static gboolean
upgrade_24_to_25(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *path = g_build_filename(ctx->world_dir, "railways.yaml", NULL);

	(void)user_data;
	if (g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	return g_file_set_contents(path, "# Railways: written by the 0.48 upgrade (no track yet).\nnodes: []\nsegments: []\n"
	                           "stations: []\nsignals: []\nmasts: []\ntowers: []\nlevers: []\ntrains: []\n", -1, error);
}

/*
 * upgrade_25_to_26:
 *
 * Format 26 (0.50) adds economy.yaml: accounts, frozen accounts and the
 * ledger.  A world made before has no accounts yet.
 */
static gboolean
upgrade_25_to_26(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *path = g_build_filename(ctx->world_dir, "economy.yaml", NULL);

	(void)user_data;
	if (g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	return g_file_set_contents(path, "# The economy: written by the 0.50 upgrade (no accounts yet).\naccounts: {}\nfrozen: []\nledger: []\n",
	                           -1, error);
}

/* 26 → 27 (0.54): world modes; a world made before them is survival */
static gboolean
upgrade_26_to_27(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *path = g_build_filename(ctx->world_dir, "level.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *out = NULL;

	(void)user_data;
	if (!g_file_get_contents(path, &text, NULL, error))
		return FALSE;
	/* a line of its own; level.yaml is rewritten whole when the server next saves it */
	if (g_regex_match_simple("^mode:", text, G_REGEX_MULTILINE, 0))
		return TRUE;
	out = g_strdup_printf("%s%smode: survival\n", text, g_str_has_suffix(text, "\n") ? "" : "\n");
	return g_file_set_contents(path, out, -1, error);
}

/* 27 → 28 (0.55): the grid inventory's container store and bodies, both empty */
static gboolean
upgrade_27_to_28(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *containers = g_build_filename(ctx->world_dir, "containers.yaml", NULL);
	g_autofree gchar *bodies = g_build_filename(ctx->world_dir, "bodies.yaml", NULL);

	(void)user_data;
	if (!g_file_test(containers, G_FILE_TEST_EXISTS) &&
	    !g_file_set_contents(containers, "# written by the 0.55 upgrade (no containers yet)\nnext: 1\ncontainers: []\n", -1, error))
		return FALSE;
	if (!g_file_test(bodies, G_FILE_TEST_EXISTS) &&
	    !g_file_set_contents(bodies, "# written by the 0.55 upgrade (no bodies yet)\nbodies: []\n", -1, error))
		return FALSE;
	return TRUE;
}

/*
 * 28 → 29 (0.57): people and factions.  settlements.yaml, empty (no
 * compound has been cleared in a world that had no people); players have
 * no standing yet (the factions' start is used until they earn one).
 */
static gboolean
upgrade_28_to_29(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *path = g_build_filename(ctx->world_dir, "settlements.yaml", NULL);

	(void)user_data;
	if (!g_file_test(path, G_FILE_TEST_EXISTS) &&
	    !g_file_set_contents(path, "# written by the 0.57 upgrade (no compound cleared yet)\ncleared: []\n", -1, error))
		return FALSE;
	return TRUE;
}

/*
 * 29 → 30 (0.58): zombie-survival.  Player files may now say they are
 * infected; nobody was before, so nothing is written: the step records
 * the format.
 */
static gboolean
upgrade_29_to_30(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/*
 * 30 → 31 (0.59): the hideout.  hideouts.yaml, empty (no world had one).
 */
static gboolean
upgrade_30_to_31(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	g_autofree gchar *path = g_build_filename(ctx->world_dir, "hideouts.yaml", NULL);

	(void)user_data;
	if (!g_file_test(path, G_FILE_TEST_EXISTS) &&
	    !g_file_set_contents(path, "# written by the 0.59 upgrade (no hideouts yet)\nhideouts: []\n", -1, error))
		return FALSE;
	return TRUE;
}

/* 31 → 32 (0.60): campers keep their interiors in vehicles.yaml and a
 * player's spawn may be a camper's bed; no world before had campers */
static gboolean
upgrade_31_to_32(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 32 → 33 (0.62): campers may be locked and trust players; none was */
static gboolean
upgrade_32_to_33(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 33 → 34 (0.64): players may have contracts; none had */
static gboolean
upgrade_33_to_34(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 34 → 35 (0.68): jobs taken today and the claims' storms flag; none had either */
static gboolean
upgrade_34_to_35(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 35 → 36 (0.71): guides; a player file without one belongs to someone who has played before */
static gboolean
upgrade_35_to_36(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 36 → 37 (0.72): parties.yaml; a world without one has no parties */
static gboolean
upgrade_36_to_37(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 37 → 38 (0.73): life support keeps how full its room is (blockdata); one
 * without it starts full */
static gboolean
upgrade_37_to_38(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 38 → 39 (0.74): livable train cars name their room in vehicles.yaml; no
 * older world has one, and a car without gets a new room */
static gboolean
upgrade_38_to_39(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 39 → 40 (0.75): track says which piece of the world's own line it is; what
 * an older world has counts as laid by hand, and can be taken up as before */
static gboolean
upgrade_39_to_40(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 40 → 41 (0.76): railways.yaml lists who lives on which train; in an older
 * world nobody does */
static gboolean
upgrade_40_to_41(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 41 → 42 (0.77): residents.yaml, written once a town has something to
 * remember; in an older world none has */
static gboolean
upgrade_41_to_42(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 42 → 43 (0.78): economy.yaml also holds jobs, storage and leases; an
 * older world has none, and what is missing reads as none */
static gboolean
upgrade_42_to_43(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 43 → 44 (0.79): ships.yaml, written once a ship has flown; Mars and the
 * space between lie where no older world has a chunk */
static gboolean
upgrade_43_to_44(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 44 → 45 (0.80): progression.yaml may hold first-mars; the lost bases and
 * landers stand only in chunks of Mars made from now on */
static gboolean
upgrade_44_to_45(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 45 → 46 (0.81): mods.yaml and worldgen/ are new files, and a world without
 * them does as it did */
static gboolean
upgrade_45_to_46(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 46 → 47 (0.83): racks and compute.yaml are new; a world without them has
 * none */
static gboolean
upgrade_46_to_47(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 47 → 48 (0.84): internet.yaml is new; cables laid before join the net as
 * their chunks load */
static gboolean
upgrade_47_to_48(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 48 → 49 (0.87): ai.yaml is new: what the AI in computers cost today */
static gboolean
upgrade_48_to_49(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 49 → 50 (0.90): relay satellites, uplinks and dishes, compute let to others */
static gboolean
upgrade_49_to_50(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 50 → 51 (0.91): librecoin in the ledger, the pool and the exchange */
static gboolean
upgrade_50_to_51(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 51 → 52 (0.92): customers' contracts, servers that wear, townspeople who remember */
static gboolean
upgrade_51_to_52(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 52 → 53 (0.93): units of a rack that are let, with the tenants' servers */
static gboolean
upgrade_52_to_53(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 53 → 54 (0.94): players' ears, three more places to wear things */
static gboolean
upgrade_53_to_54(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 54 → 55 (0.95): stacks of anything in the off hand */
static gboolean
upgrade_54_to_55(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 55 → 56 (0.96): bodies that lie in a car or camper */
static gboolean
upgrade_55_to_56(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 56 → 57 (0.97): what lies on the ground */
static gboolean
upgrade_56_to_57(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 57 → 58 (0.113): what a refinery fills canisters with */
static gboolean
upgrade_57_to_58(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 58 → 59 (0.115): where a player's own machines stand */
static gboolean
upgrade_58_to_59(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 59 → 60 (0.121): a player may say in which car of a train they are */
static gboolean
upgrade_59_to_60(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/* 60 → 61 (0.127): a train may have its lights on, and what lies on the floor
 * of a car or camper says so */
static gboolean
upgrade_60_to_61(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	(void)ctx;
	(void)user_data;
	(void)error;
	return TRUE;
}

/**
 * craft_world_upgrade_add_default_steps:
 * @self: an upgrader
 *
 * Registers every built-in converter.
 */
void
craft_world_upgrade_add_default_steps(
	CraftWorldUpgrader *self
){
	g_return_if_fail(CRAFT_IS_WORLD_UPGRADER(self));
	craft_world_upgrader_add_step(self, 1, "record the format; give players health, food and an inventory",
	                              upgrade_1_to_2, NULL, NULL);
	craft_world_upgrader_add_step(self, 2, "add blockdata/ for block entities and block ticks",
	                              upgrade_2_to_3, NULL, NULL);
	craft_world_upgrader_add_step(self, 3, "add oil.yaml for reservoir depletion",
	                              upgrade_3_to_4, NULL, NULL);
	craft_world_upgrader_add_step(self, 4, "add computers/ for computer files",
	                              upgrade_4_to_5, NULL, NULL);
	craft_world_upgrader_add_step(self, 5, "name the blocks in every region file",
	                              upgrade_5_to_6, NULL, NULL);
	craft_world_upgrader_add_step(self, 6, "call the classic terrain generator `classic`",
	                              upgrade_6_to_7, NULL, NULL);
	craft_world_upgrader_add_step(self, 7, "turn the old flowing water and lava into simulated fluid",
	                              upgrade_7_to_8, NULL, NULL);
	craft_world_upgrader_add_step(self, 8, "make the combustion generator a power unit and drop the old energy stores",
	                              upgrade_8_to_9, NULL, NULL);
	craft_world_upgrader_add_step(self, 9, "make room for fracked shale (oil.yaml) and oil plants (nothing to convert)",
	                              upgrade_9_to_10, NULL, NULL);
	craft_world_upgrader_add_step(self, 10, "list the high-voltage lines in networks.yaml (global networks)",
	                              upgrade_10_to_11, NULL, NULL);
	craft_world_upgrader_add_step(self, 11, "make room for vehicles (vehicles.yaml; nothing to convert)",
	                              upgrade_11_to_12, NULL, NULL);
	craft_world_upgrader_add_step(self, 12, "make room for the Deep and its portals (nothing to convert)",
	                              upgrade_12_to_13, NULL, NULL);
	craft_world_upgrader_add_step(self, 13, "keep vehicles' ids, hitches and lights (nothing to convert)",
	                              upgrade_13_to_14, NULL, NULL);
	craft_world_upgrader_add_step(self, 14, "keep overhead wires between utility poles (nothing to convert)",
	                              upgrade_14_to_15, NULL, NULL);
	craft_world_upgrader_add_step(self, 15, "settlements and trade stalls (nothing to convert)",
	                              upgrade_15_to_16, NULL, NULL);
	craft_world_upgrader_add_step(self, 16, "item stacks carry data; floppy disks (nothing to convert)",
	                              upgrade_16_to_17, NULL, NULL);
	craft_world_upgrader_add_step(self, 17, "make room for robots (robots.yaml; nothing to convert)",
	                              upgrade_17_to_18, NULL, NULL);
	craft_world_upgrader_add_step(self, 18, "players wear armour; sentry turrets (nothing to convert)",
	                              upgrade_18_to_19, NULL, NULL);
	craft_world_upgrader_add_step(self, 19, "kept animals, saturation, farmland's water and fertility (nothing to convert)",
	                              upgrade_19_to_20, NULL, NULL);
	craft_world_upgrader_add_step(self, 20, "land claims (claims.yaml) and time played (nothing to convert)",
	                              upgrade_20_to_21, NULL, NULL);
	craft_world_upgrader_add_step(self, 21, "research (progression.yaml, off for this world) and owners of machines",
	                              upgrade_21_to_22, NULL, NULL);
	craft_world_upgrader_add_step(self, 22, "add spills.yaml for oil on the ground",
	                              upgrade_22_to_23, NULL, NULL);
	craft_world_upgrader_add_step(self, 23, "add pollution.yaml for the air",
	                              upgrade_23_to_24, NULL, NULL);
	craft_world_upgrader_add_step(self, 24, "add railways.yaml for track and trains",
	                              upgrade_24_to_25, NULL, NULL);
	craft_world_upgrader_add_step(self, 25, "add economy.yaml for accounts and the ledger",
	                              upgrade_25_to_26, NULL, NULL);
	craft_world_upgrader_add_step(self, 26, "world modes: a world made before them is survival",
	                              upgrade_26_to_27, NULL, NULL);
	craft_world_upgrader_add_step(self, 27, "the grid inventory: containers.yaml and bodies.yaml",
	                              upgrade_27_to_28, NULL, NULL);
	craft_world_upgrader_add_step(self, 28, "people and factions: settlements.yaml",
	                              upgrade_28_to_29, NULL, NULL);
	craft_world_upgrader_add_step(self, 29, "zombie-survival: infected players (nothing to convert)",
	                              upgrade_29_to_30, NULL, NULL);
	craft_world_upgrader_add_step(self, 30, "haul-or-nothing: hideouts.yaml",
	                              upgrade_30_to_31, NULL, NULL);
	craft_world_upgrader_add_step(self, 31, "campers: interiors in vehicles.yaml (nothing to convert)",
	                              upgrade_31_to_32, NULL, NULL);
	craft_world_upgrader_add_step(self, 32, "camper locks (nothing to convert)",
	                              upgrade_32_to_33, NULL, NULL);
	craft_world_upgrader_add_step(self, 33, "contracts (nothing to convert)",
	                              upgrade_33_to_34, NULL, NULL);
	craft_world_upgrader_add_step(self, 34, "jobs once a day and storm-proof claims (nothing to convert)",
	                              upgrade_34_to_35, NULL, NULL);
	craft_world_upgrader_add_step(self, 35, "guides for new players (nothing to convert)",
	                              upgrade_35_to_36, NULL, NULL);
	craft_world_upgrader_add_step(self, 36, "parties: parties.yaml (nothing to convert)",
	                              upgrade_36_to_37, NULL, NULL);
	craft_world_upgrader_add_step(self, 37, "airtight rooms: life support keeps its room's air (nothing to convert)",
	                              upgrade_37_to_38, NULL, NULL);
	craft_world_upgrader_add_step(self, 38, "train cars one lives in (nothing to convert)",
	                              upgrade_38_to_39, NULL, NULL);
	craft_world_upgrader_add_step(self, 39, "the endless line's track (nothing to convert)",
	                              upgrade_39_to_40, NULL, NULL);
	craft_world_upgrader_add_step(self, 40, "trains as bases (nothing to convert)",
	                              upgrade_40_to_41, NULL, NULL);
	craft_world_upgrader_add_step(self, 41, "living towns: residents.yaml (nothing to convert)",
	                              upgrade_41_to_42, NULL, NULL);
	craft_world_upgrader_add_step(self, 42, "jobs and rent: more in economy.yaml (nothing to convert)",
	                              upgrade_42_to_43, NULL, NULL);
	craft_world_upgrader_add_step(self, 43, "ships to Mars: ships.yaml (nothing to convert)",
	                              upgrade_43_to_44, NULL, NULL);
	craft_world_upgrader_add_step(self, 44, "the first base on Mars: more in progression.yaml (nothing to convert)",
	                              upgrade_44_to_45, NULL, NULL);
	craft_world_upgrader_add_step(self, 45, "a world's own mods: mods.yaml and worldgen/ (nothing to convert)",
	                              upgrade_45_to_46, NULL, NULL);
	craft_world_upgrader_add_step(self, 46, "racks and datacenters: compute.yaml (nothing to convert)",
	                              upgrade_46_to_47, NULL, NULL);
	craft_world_upgrader_add_step(self, 47, "the game's own internet: internet.yaml (nothing to convert)",
	                              upgrade_47_to_48, NULL, NULL);
	craft_world_upgrader_add_step(self, 48, "AI in computers: ai.yaml (nothing to convert)",
	                              upgrade_48_to_49, NULL, NULL);
	craft_world_upgrader_add_step(self, 49, "links between worlds and compute to let: more in internet.yaml, compute.yaml and progression.yaml (nothing to convert)",
	                              upgrade_49_to_50, NULL, NULL);
	craft_world_upgrader_add_step(self, 50, "librecoin: a second currency in economy.yaml (nothing to convert)",
	                              upgrade_50_to_51, NULL, NULL);
	craft_world_upgrader_add_step(self, 51, "customers' contracts in economy.yaml, talks.yaml, worn servers (nothing to convert)",
	                              upgrade_51_to_52, NULL, NULL);
	craft_world_upgrader_add_step(self, 52, "units of racks to let, in blockdata/ (nothing to convert)",
	                              upgrade_52_to_53, NULL, NULL);
	craft_world_upgrader_add_step(self, 53, "ears that ring, ears, face and back to wear things on: more in players/ (nothing to convert)",
	                              upgrade_53_to_54, NULL, NULL);
	craft_world_upgrader_add_step(self, 54, "whole stacks in the off hand: count and data in players/ (nothing to convert)",
	                              upgrade_54_to_55, NULL, NULL);
	craft_world_upgrader_add_step(self, 55, "bodies that lie in a car or camper, in bodies.yaml (nothing to convert)",
	                              upgrade_55_to_56, NULL, NULL);
	craft_world_upgrader_add_step(self, 56, "what lies on the ground: lying.yaml (nothing to convert)",
	                              upgrade_56_to_57, NULL, NULL);
	craft_world_upgrader_add_step(self, 57, "what a refinery fills canisters with, in blockdata/ (nothing to convert)",
	                              upgrade_57_to_58, NULL, NULL);
	craft_world_upgrader_add_step(self, 58, "where a player's own machines stand: more in players/ (nothing to convert)",
	                              upgrade_58_to_59, NULL, NULL);
	craft_world_upgrader_add_step(self, 59, "which car of a train a player is in: more in players/ (nothing to convert)",
	                              upgrade_59_to_60, NULL, NULL);
	craft_world_upgrader_add_step(self, 60, "trains' lights, and what lies in their cars: more in railways.yaml and lying.yaml (nothing to convert)",
	                              upgrade_60_to_61, NULL, NULL);
}
