/* librecraft-editor.c - the lrgeditor module: librecraft worlds in the editor
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A librecraft world directory is already a libregnum voxel world
 * (world.rvworld, regions/), so lrgeditor opens it as it is:
 *
 *   lrgeditor --module librecraft-editor.so --level <world>/world.rlevel
 *
 * (the `lrgeditor-librecraft` wrapper installed by `make install-local`
 * passes the module).  This module adds what the generic editor lacks:
 * bulk operations over whole boxes of the saved world, done with the
 * game's own generator so untouched chunks come out exactly as the game
 * would make them.  They are IPC methods, driven by `lrgeditorctl call`:
 *
 *   craft.info     {world?}                                  level and blocks
 *   craft.count    {world?, min:[x,y,z], max:[x,y,z]}        blocks in a box
 *   craft.fill     {world?, min, max, block, force?}          fill a box
 *   craft.replace  {world?, min, max, from, to, force?}       replace in a box
 *
 * `world` defaults to the editor's project directory.  Edits refuse while
 * the editor holds unsaved voxel edits of that world (pass force: true to
 * drop them); afterwards the world is reloaded so the viewport shows the
 * result.  A running server holds the world lock and makes them fail.
 */

#include <librecraft.h>
#include <json-glib/json-glib.h>

/* ── the game type a module must name ────────────────────────────────── */

#define CRAFT_TYPE_EDITOR_GAME (craft_editor_game_get_type())
G_DECLARE_FINAL_TYPE(CraftEditorGame, craft_editor_game, CRAFT, EDITOR_GAME, LrgGameTemplate)

struct _CraftEditorGame
{
	LrgGameTemplate parent_instance;
};

G_DEFINE_FINAL_TYPE(CraftEditorGame, craft_editor_game, LRG_TYPE_GAME_TEMPLATE)

static void
craft_editor_game_class_init(
	CraftEditorGameClass *klass
){
	(void)klass;
}

static void
craft_editor_game_init(
	CraftEditorGame *self
){
	(void)self;
}

/* ── parameters ──────────────────────────────────────────────────────── */

/*
 * world_dir:
 *
 * The world a request names, or the editor's project directory.
 */
static gchar *
world_dir(
	LrgEditorApp *app,
	JsonObject   *params
){
	if (params != NULL && json_object_has_member(params, "world"))
		return g_strdup(json_object_get_string_member(params, "world"));
	return g_strdup(lrg_editor_app_get_project_dir(app));
}

static gboolean
get_pos(
	JsonObject   *params,
	const gchar  *name,
	CraftBlockPos   *out,
	GError      **error
){
	JsonArray *a;

	if (params == NULL || !json_object_has_member(params, name) ||
	    json_node_get_node_type(json_object_get_member(params, name)) != JSON_NODE_ARRAY ||
	    json_array_get_length((a = json_object_get_array_member(params, name))) != 3)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "\"%s\" must be [x, y, z]", name);
		return FALSE;
	}
	out->x = (gint)json_array_get_int_element(a, 0);
	out->y = (gint)json_array_get_int_element(a, 1);
	out->z = (gint)json_array_get_int_element(a, 2);
	return TRUE;
}

/*
 * get_block:
 *
 * A block given by name ("stone", "air") or id.
 */
static gboolean
get_block(
	CraftWorldEdit  *edit,
	JsonObject   *params,
	const gchar  *name,
	guint16      *out,
	GError      **error
){
	JsonNode *n;

	if (params == NULL || !json_object_has_member(params, name))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "\"%s\" (a block name) is required", name);
		return FALSE;
	}
	n = json_object_get_member(params, name);
	if (json_node_get_value_type(n) == G_TYPE_STRING)
	{
		const gchar *s = json_node_get_string(n);

		if (g_strcmp0(s, "air") == 0)
		{
			*out = LRG_VOXEL_AIR;
			return TRUE;
		}
		*out = lrg_voxel_block_registry_lookup(craft_world_edit_get_registry(edit), s);
		if (*out == LRG_VOXEL_AIR)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "no block named \"%s\"", s);
			return FALSE;
		}
		return TRUE;
	}
	*out = (guint16)json_node_get_int(n);
	return TRUE;
}

/* ── methods ─────────────────────────────────────────────────────────── */

/*
 * open_for_edit:
 *
 * Opens the world, refusing to throw away the editor's unsaved voxel
 * edits unless asked to.
 */
static CraftWorldEdit *
open_for_edit(
	LrgEditorApp  *app,
	JsonObject    *params,
	gboolean       writes,
	gchar        **out_rvworld,
	GError       **error
){
	g_autofree gchar *dir = world_dir(app, params);
	gboolean force = params != NULL && json_object_has_member(params, "force") &&
	                 json_object_get_boolean_member(params, "force");

	*out_rvworld = g_build_filename(dir, "world.rvworld", NULL);
	if (writes && !force && lrg_editor_voxel_store_is_dirty(lrg_editor_app_get_editor(app), *out_rvworld))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFLICT,
		            "the editor has unsaved edits of this world: save them first, or pass force: true");
		return NULL;
	}
	return craft_world_edit_open(dir, error);
}

static JsonNode *
method_info(
	LrgEditorServer  *server,
	JsonObject       *params,
	gpointer          user_data,
	GError          **error
){
	LrgEditorApp *app = user_data;
	g_autofree gchar *rv = NULL;
	g_autoptr(CraftWorldEdit) edit = NULL;
	g_autoptr(JsonBuilder) b = json_builder_new();
	const CraftLevelInfo *level;
	g_auto(GStrv) names = NULL;
	guint i;

	(void)server;
	edit = open_for_edit(app, params, FALSE, &rv, error);
	if (edit == NULL)
		return NULL;
	level = craft_world_edit_get_level(edit);
	names = craft_blocks_get_names(craft_world_edit_get_registry(edit));
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "name");
	json_builder_add_string_value(b, level->name);
	json_builder_set_member_name(b, "seed");
	json_builder_add_int_value(b, level->seed);
	json_builder_set_member_name(b, "generator");
	json_builder_add_string_value(b, level->generator);
	json_builder_set_member_name(b, "min_y");
	json_builder_add_int_value(b, level->min_y);
	json_builder_set_member_name(b, "max_y");
	json_builder_add_int_value(b, level->max_y);
	json_builder_set_member_name(b, "blocks");
	json_builder_begin_array(b);
	for (i = 0; names[i] != NULL; i++)
		json_builder_add_string_value(b, names[i]);
	json_builder_end_array(b);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}

static JsonNode *
method_count(
	LrgEditorServer  *server,
	JsonObject       *params,
	gpointer          user_data,
	GError          **error
){
	LrgEditorApp *app = user_data;
	g_autofree gchar *rv = NULL;
	g_autoptr(CraftWorldEdit) edit = NULL;
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(GHashTable) counts = NULL;
	CraftBlockPos min;
	CraftBlockPos max;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	(void)server;
	if (!get_pos(params, "min", &min, error) || !get_pos(params, "max", &max, error))
		return NULL;
	edit = open_for_edit(app, params, FALSE, &rv, error);
	if (edit == NULL)
		return NULL;
	counts = craft_world_edit_count(edit, &min, &max, error);
	if (counts == NULL)
		return NULL;
	json_builder_begin_object(b);
	g_hash_table_iter_init(&iter, counts);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		json_builder_set_member_name(b, k);
		json_builder_add_int_value(b, *(gint64 *)v);
	}
	json_builder_end_object(b);
	return json_builder_get_root(b);
}

/*
 * finish_edit:
 *
 * Saves, releases the world and makes the editor reload it.
 */
static JsonNode *
finish_edit(
	LrgEditorApp  *app,
	CraftWorldEdit   *edit,
	const gchar   *rvworld,
	gint64         changed,
	GError       **error
){
	JsonNode *out;

	if (changed < 0 || !craft_world_edit_save(edit, error))
		return NULL;
	craft_world_edit_close(edit);
	lrg_editor_voxel_store_forget(lrg_editor_app_get_editor(app), rvworld);
	out = json_node_new(JSON_NODE_OBJECT);
	json_node_take_object(out, json_object_new());
	json_object_set_int_member(json_node_get_object(out), "changed", changed);
	return out;
}

static JsonNode *
method_fill(
	LrgEditorServer  *server,
	JsonObject       *params,
	gpointer          user_data,
	GError          **error
){
	LrgEditorApp *app = user_data;
	g_autofree gchar *rv = NULL;
	g_autoptr(CraftWorldEdit) edit = NULL;
	CraftBlockPos min;
	CraftBlockPos max;
	guint16 block;

	(void)server;
	if (!get_pos(params, "min", &min, error) || !get_pos(params, "max", &max, error))
		return NULL;
	edit = open_for_edit(app, params, TRUE, &rv, error);
	if (edit == NULL || !get_block(edit, params, "block", &block, error))
		return NULL;
	return finish_edit(app, edit, rv, craft_world_edit_fill(edit, &min, &max, block, error), error);
}

static JsonNode *
method_replace(
	LrgEditorServer  *server,
	JsonObject       *params,
	gpointer          user_data,
	GError          **error
){
	LrgEditorApp *app = user_data;
	g_autofree gchar *rv = NULL;
	g_autoptr(CraftWorldEdit) edit = NULL;
	CraftBlockPos min;
	CraftBlockPos max;
	guint16 from;
	guint16 to;

	(void)server;
	if (!get_pos(params, "min", &min, error) || !get_pos(params, "max", &max, error))
		return NULL;
	edit = open_for_edit(app, params, TRUE, &rv, error);
	if (edit == NULL || !get_block(edit, params, "from", &from, error) || !get_block(edit, params, "to", &to, error))
		return NULL;
	return finish_edit(app, edit, rv, craft_world_edit_replace(edit, &min, &max, from, to, error), error);
}

/* ── the editor hook ─────────────────────────────────────────────────── */

static gboolean
librecraft_editor_init(
	LrgEditorApp  *app,
	GError       **error
){
	LrgEditorServer *server = lrg_editor_app_get_server(app);

	(void)error;
	if (server == NULL)
		return TRUE;
	lrg_editor_server_register_method(server, "craft.info", method_info, app, NULL);
	lrg_editor_server_register_method(server, "craft.count", method_count, app, NULL);
	lrg_editor_server_register_method(server, "craft.fill", method_fill, app, NULL);
	lrg_editor_server_register_method(server, "craft.replace", method_replace, app, NULL);
	g_message("librecraft editor module %s: craft.info, craft.count, craft.fill, craft.replace", craft_get_version());
	return TRUE;
}

LRG_DEFINE_GAME_MODULE(CRAFT_TYPE_EDITOR_GAME, "org.librecraft.Editor", "librecraft", CRAFT_VERSION_STRING)

LRG_DEFINE_GAME_MODULE_EDITOR(librecraft_editor_init)
