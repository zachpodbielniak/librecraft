/* craft-level-info.c - a world's identity and rules: level.yaml
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "librecraft.h"

#include <yaml-glib.h>

G_DEFINE_BOXED_TYPE(CraftLevelInfo, craft_level_info, craft_level_info_copy, craft_level_info_free)

/**
 * craft_level_info_new:
 *
 * A level with the schema's defaults for a new world (no seed chosen).
 *
 * Returns: (transfer full): a new record
 */
CraftLevelInfo *
craft_level_info_new(void)
{
	CraftLevelInfo *info;
	g_autoptr(GDateTime) now = g_date_time_new_now_local();

	info = g_new0(CraftLevelInfo, 1);
	info->name = g_strdup("world");
	info->generator = g_strdup("overworld3");
	info->mode = g_strdup("survival");
	info->pursuit = -1;
	info->min_y = -256;
	info->max_y = 511;
	info->border = 1000000;
	info->spawn[0] = 0.5;
	info->spawn[1] = 80.0;
	info->spawn[2] = 0.5;
	info->game_mode = CRAFT_GAME_MODE_SURVIVAL;
	info->difficulty = CRAFT_DIFFICULTY_NORMAL;
	info->created = g_date_time_format_iso8601(now);
	info->version = g_strdup(CRAFT_VERSION_STRING);
	/* new worlds start at 08:00, in daylight (tick 0 is 06:00) */
	info->time = 2000;
	return info;
}

/**
 * craft_level_info_copy:
 * @info: a record
 *
 * Returns: (transfer full): a deep copy
 */
CraftLevelInfo *
craft_level_info_copy(
	const CraftLevelInfo *info
){
	CraftLevelInfo *copy;

	g_return_val_if_fail(info != NULL, NULL);
	copy = g_memdup2(info, sizeof(CraftLevelInfo));
	copy->name = g_strdup(info->name);
	copy->generator = g_strdup(info->generator);
	copy->mode = g_strdup(info->mode);
	copy->created = g_strdup(info->created);
	copy->version = g_strdup(info->version);
	return copy;
}

/**
 * craft_level_info_free:
 * @info: (nullable): a record
 */
void
craft_level_info_free(
	CraftLevelInfo *info
){
	if (info == NULL)
		return;
	g_free(info->name);
	g_free(info->generator);
	g_free(info->mode);
	g_free(info->created);
	g_free(info->version);
	g_free(info);
}

/*
 * get_int / get_string:
 *
 * A member of @m when present and of the right kind, else @fallback.
 */
static gint64
get_int(
	YamlMapping *m,
	const gchar *key,
	gint64       fallback
){
	return yaml_mapping_has_member(m, key) ? yaml_mapping_get_int_member(m, key) : fallback;
}

static gchar *
get_string(
	YamlMapping *m,
	const gchar *key,
	const gchar *fallback
){
	const gchar *v = yaml_mapping_has_member(m, key) ? yaml_mapping_get_string_member(m, key) : NULL;

	return g_strdup(v != NULL ? v : fallback);
}

/**
 * craft_level_info_load:
 * @path: a `level.yaml`
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the record
 */
CraftLevelInfo *
craft_level_info_load(
	const gchar  *path,
	GError      **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	g_autoptr(CraftLevelInfo) info = NULL;
	YamlNode *root;
	YamlMapping *m;
	g_autofree gchar *mode = NULL;
	g_autofree gchar *difficulty = NULL;

	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: %s", path, local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: not a mapping", path);
		return NULL;
	}
	m = yaml_node_get_mapping(root);
	info = craft_level_info_new();
	g_free(info->name);
	info->name = get_string(m, "name", "world");
	info->seed = (guint32)get_int(m, "seed", 0);
	g_free(info->generator);
	info->generator = get_string(m, "generator", "classic");
	/* (0.54) worlds made before world modes are survival */
	g_free(info->mode);
	info->mode = get_string(m, "mode", "survival");
	{
		/* (0.76) absent: as the mode has it */
		static const gchar *const names[] = { "off", "easy", "normal", "hard" };
		g_autofree gchar *pursuit = get_string(m, "pursuit", "mode");
		guint i;

		for (i = 0; i < G_N_ELEMENTS(names); i++)
			if (g_strcmp0(pursuit, names[i]) == 0)
				info->pursuit = (gint)i;
	}
	info->min_y = (gint)get_int(m, "min_y", -256);
	info->max_y = (gint)get_int(m, "max_y", 511);
	info->border = (gint)get_int(m, "border", 1000000);
	if (yaml_mapping_has_member(m, "spawn"))
	{
		YamlSequence *s = yaml_mapping_get_sequence_member(m, "spawn");

		if (s != NULL && yaml_sequence_get_length(s) == 3)
		{
			info->spawn[0] = yaml_sequence_get_double_element(s, 0);
			info->spawn[1] = yaml_sequence_get_double_element(s, 1);
			info->spawn[2] = yaml_sequence_get_double_element(s, 2);
		}
	}
	mode = get_string(m, "game_mode", "survival");
	if (!craft_game_mode_from_string(mode, &info->game_mode))
		info->game_mode = CRAFT_GAME_MODE_SURVIVAL;
	difficulty = get_string(m, "difficulty", "normal");
	if (!craft_difficulty_from_string(difficulty, &info->difficulty))
		info->difficulty = CRAFT_DIFFICULTY_NORMAL;
	info->hardcore = yaml_mapping_has_member(m, "hardcore") && yaml_mapping_get_boolean_member(m, "hardcore");
	info->time = (guint64)get_int(m, "time", 0);
	g_free(info->created);
	info->created = get_string(m, "created", "");
	g_free(info->version);
	info->version = get_string(m, "version", CRAFT_VERSION_STRING);

	if (info->min_y > info->max_y)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: min_y %d is above max_y %d", path,
		            info->min_y, info->max_y);
		return NULL;
	}
	return g_steal_pointer(&info);
}

/*
 * quote_yaml:
 *
 * @text as a YAML double-quoted scalar: backslashes, quotes and control
 * characters escaped (UTF-8 is written as is), so any name a player
 * types reads back unchanged.
 */
static gchar *
quote_yaml(
	const gchar *text
){
	GString *out = g_string_new("\"");
	const guchar *p;

	for (p = (const guchar *)(text != NULL ? text : ""); *p != '\0'; p++)
	{
		if (*p == '\\' || *p == '"')
		{
			g_string_append_c(out, '\\');
			g_string_append_c(out, (gchar)*p);
		}
		else if (*p < 0x20 || *p == 0x7f)
			g_string_append_printf(out, "\\x%02x", *p);
		else
			g_string_append_c(out, (gchar)*p);
	}
	g_string_append_c(out, '"');
	return g_string_free(out, FALSE);
}

/**
 * craft_level_info_save:
 * @info: a record
 * @path: the `level.yaml` to write (atomically)
 * @error: return location for a #GError
 *
 * Returns: %TRUE on success
 */
gboolean
craft_level_info_save(
	const CraftLevelInfo  *info,
	const gchar        *path,
	GError            **error
){
	g_autofree gchar *text = NULL;
	g_autofree gchar *name = NULL;
	g_autoptr(GError) local = NULL;
	gchar sx[G_ASCII_DTOSTR_BUF_SIZE];
	gchar sy[G_ASCII_DTOSTR_BUF_SIZE];
	gchar sz[G_ASCII_DTOSTR_BUF_SIZE];

	g_return_val_if_fail(info != NULL, FALSE);

	name = quote_yaml(info->name);
	g_ascii_dtostr(sx, sizeof(sx), info->spawn[0]);
	g_ascii_dtostr(sy, sizeof(sy), info->spawn[1]);
	g_ascii_dtostr(sz, sizeof(sz), info->spawn[2]);
	text = g_strdup_printf(
		"# librecraft world: written by the server, safe to read.\n"
		"# seed, generator, mode, min_y and max_y are fixed when the world is made.\n"
		"format: %u\n"
		"name: %s\n"
		"seed: %u\n"
		"generator: %s\n"
		"mode: %s\n"
		"pursuit: %s\n"
		"min_y: %d\n"
		"max_y: %d\n"
		"border: %d\n"
		"spawn: [%s, %s, %s]\n"
		"game_mode: %s\n"
		"difficulty: %s\n"
		"hardcore: %s\n"
		"time: %" G_GUINT64_FORMAT "\n"
		"created: \"%s\"\n"
		"version: \"%s\"\n",
		(guint)CRAFT_WORLD_FORMAT_VERSION, name, info->seed, info->generator,
		(info->mode != NULL && *info->mode != '\0') ? info->mode : "survival",
		info->pursuit == 0 ? "off" : info->pursuit == 1 ? "easy" : info->pursuit == 2 ? "normal" : info->pursuit == 3 ? "hard" : "mode", info->min_y, info->max_y, info->border,
		sx, sy, sz, craft_game_mode_to_string(info->game_mode), craft_difficulty_to_string(info->difficulty),
		info->hardcore ? "true" : "false", info->time,
		info->created != NULL ? info->created : "", CRAFT_VERSION_STRING);
	if (!g_file_set_contents_full(path, text, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0644, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s", local->message);
		return FALSE;
	}
	return TRUE;
}
