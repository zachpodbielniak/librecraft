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
}
