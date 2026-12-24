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
 * The same operations have a panel, "Librecraft" (View > Panels): two
 * corners, a block (or from/to) and buttons, with the answer below.
 *
 * `world` defaults to the editor's project directory.  Edits refuse while
 * the editor holds unsaved voxel edits of that world (pass force: true to
 * drop them); afterwards the world is reloaded so the viewport shows the
 * result.  A running server holds the world lock and makes them fail.
 */

#include <librecraft.h>
#include <json-glib/json-glib.h>
#include <glib/gstdio.h>
#include <string.h>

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

/* ── buildings (0.81) ────────────────────────────────────────────────── */

static const gchar *
text_param(
	JsonObject  *params,
	const gchar *name,
	const gchar *otherwise
){
	JsonNode *n = (params != NULL && json_object_has_member(params, name)) ? json_object_get_member(params, name) : NULL;

	return (n != NULL && JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_STRING) ? json_node_get_string(n) : otherwise;
}

/* the blocks of the game, for files read without a world */
static LrgVoxelBlockRegistry *
blocks(
	GError **error
){
	return craft_blocks_load(NULL, error);
}

/* {"file": ..., "problems": [...]} */
static JsonNode *
building_answer(
	const CraftBuilding   *b,
	LrgVoxelBlockRegistry *registry,
	const gchar           *file
){
	g_autoptr(GPtrArray) problems = craft_building_check(b, registry);
	g_autoptr(JsonBuilder) out = json_builder_new();
	guint i;

	json_builder_begin_object(out);
	json_builder_set_member_name(out, "name");
	json_builder_add_string_value(out, b->name);
	json_builder_set_member_name(out, "file");
	json_builder_add_string_value(out, file);
	json_builder_set_member_name(out, "problems");
	json_builder_begin_array(out);
	for (i = 0; i < problems->len; i++)
		json_builder_add_string_value(out, g_ptr_array_index(problems, i));
	json_builder_end_array(out);
	json_builder_end_object(out);
	return json_builder_get_root(out);
}

/*
 * method_building_export: craft.building.export
 *
 * Saves the box `min`-`max` of a world as a building of a mod: `file`,
 * whose street side is `front`.  `like`, `zones` (a list, or one text with
 * commas), `weight`, `floors` and `loot` (a table for every container that
 * has none of its own) are optional.  A file that is there is replaced
 * only with `replace: true`.
 */
static JsonNode *
method_building_export(
	LrgEditorServer  *server,
	JsonObject       *params,
	gpointer          user_data,
	GError          **error
){
	LrgEditorApp *app = user_data;
	g_autofree gchar *rv = NULL;
	g_autoptr(CraftWorldEdit) edit = NULL;
	g_autoptr(CraftBuilding) b = NULL;
	g_autoptr(CraftBuilding) again = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *base = NULL;
	const gchar *file = text_param(params, "file", NULL);
	const gchar *zones = text_param(params, "zones", NULL);
	const gchar *loot = text_param(params, "loot", NULL);
	CraftBlockPos min;
	CraftBlockPos max;

	(void)server;
	if (file == NULL || !g_str_has_suffix(file, ".yaml"))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "\"file\" must be a .yaml file: a mod's buildings/NAME.yaml");
		return NULL;
	}
	if (!get_pos(params, "min", &min, error) || !get_pos(params, "max", &max, error))
		return NULL;
	if (g_file_test(file, G_FILE_TEST_EXISTS) &&
	    !(json_object_has_member(params, "replace") && json_object_get_boolean_member(params, "replace")))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFLICT, "%s is there already: pass replace: true", file);
		return NULL;
	}
	edit = open_for_edit(app, params, FALSE, &rv, error);
	if (edit == NULL)
		return NULL;
	base = g_path_get_basename(file);
	base[strlen(base) - 5] = '\0';
	b = craft_building_capture(edit, &min, &max, text_param(params, "front", "north"), text_param(params, "name", base), error);
	if (b == NULL)
		return NULL;
	if (text_param(params, "like", NULL) != NULL)
	{
		g_free(b->like);
		b->like = g_strdup(text_param(params, "like", NULL));
	}
	if (zones != NULL)
	{
		guint i;

		g_strfreev(b->zones);
		b->zones = g_strsplit(zones, ",", -1);
		for (i = 0; b->zones[i] != NULL; i++)
			g_strstrip(b->zones[i]);
	}
	else if (json_object_has_member(params, "zones") && JSON_NODE_HOLDS_ARRAY(json_object_get_member(params, "zones")))
	{
		JsonArray *a = json_object_get_array_member(params, "zones");
		GPtrArray *list = g_ptr_array_new();
		guint i;

		for (i = 0; i < json_array_get_length(a); i++)
			g_ptr_array_add(list, g_strdup(json_array_get_string_element(a, i)));
		g_ptr_array_add(list, NULL);
		g_strfreev(b->zones);
		b->zones = (gchar **)g_ptr_array_free(list, FALSE);
	}
	if (json_object_has_member(params, "weight"))
		b->weight = json_object_get_double_member(params, "weight");
	if (json_object_has_member(params, "floors"))
	{
		b->floors = (gint)CLAMP(json_object_get_int_member(params, "floors"), 1, 20);
		b->floor_height = CLAMP(b->size[1] / b->floors, 3, 12);
	}
	if (loot != NULL && *loot != '\0' && !craft_building_fill_loot(b, craft_world_edit_get_registry(edit), loot, error))
		return NULL;
	text = craft_building_to_yaml(b, craft_world_edit_get_registry(edit));
	/* what the game would refuse is not left lying about as a building */
	{
		g_autofree gchar *part = g_strconcat(file, ".part", NULL);

		if (!g_file_set_contents(part, text, -1, error))
			return NULL;
		again = craft_building_load(part, craft_world_edit_get_registry(edit), error);
		if (again == NULL)
		{
			(void)g_unlink(part);
			return NULL;
		}
		if (g_rename(part, file) != 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot write %s", file);
			g_unlink(part);
			return NULL;
		}
	}
	return building_answer(again, craft_world_edit_get_registry(edit), file);
}

/* craft.building.check: {file} */
static JsonNode *
method_building_check(
	LrgEditorServer  *server,
	JsonObject       *params,
	gpointer          user_data,
	GError          **error
){
	const gchar *file = text_param(params, "file", NULL);
	g_autoptr(LrgVoxelBlockRegistry) registry = NULL;
	g_autoptr(CraftBuilding) b = NULL;

	(void)server;
	(void)user_data;
	if (file == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "\"file\" is required");
		return NULL;
	}
	registry = blocks(error);
	b = (registry != NULL) ? craft_building_load(file, registry, error) : NULL;
	return (b != NULL) ? building_answer(b, registry, file) : NULL;
}

/* craft.building.place: {file, min: its lowest north-west corner, front} */
static JsonNode *
method_building_place(
	LrgEditorServer  *server,
	JsonObject       *params,
	gpointer          user_data,
	GError          **error
){
	LrgEditorApp *app = user_data;
	const gchar *file = text_param(params, "file", NULL);
	g_autofree gchar *rv = NULL;
	g_autoptr(CraftWorldEdit) edit = NULL;
	g_autoptr(CraftBuilding) b = NULL;
	CraftBlockPos at;

	(void)server;
	if (file == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "\"file\" is required");
		return NULL;
	}
	if (!get_pos(params, "min", &at, error))
		return NULL;
	edit = open_for_edit(app, params, TRUE, &rv, error);
	b = (edit != NULL) ? craft_building_load(file, craft_world_edit_get_registry(edit), error) : NULL;
	if (b == NULL)
		return NULL;
	return finish_edit(app, edit, rv, craft_building_place(b, edit, &at, text_param(params, "front", "north"), error), error);
}

/*
 * method_building_loot: craft.building.loot
 *
 * Marks the container `at` of a world with a loot `table`, for the next
 * export.  Meant for a world one builds in, not one that is played: the
 * container is filled from the table when it is first opened.
 */
static JsonNode *
method_building_loot(
	LrgEditorServer  *server,
	JsonObject       *params,
	gpointer          user_data,
	GError          **error
){
	LrgEditorApp *app = user_data;
	g_autofree gchar *rv = NULL;
	g_autoptr(CraftWorldEdit) edit = NULL;
	CraftBlockPos at;

	(void)server;
	if (!get_pos(params, "min", &at, error))
		return NULL;
	edit = open_for_edit(app, params, TRUE, &rv, error);
	if (edit == NULL)
		return NULL;
	return finish_edit(app, edit, rv, craft_building_mark_world_loot(edit, &at, text_param(params, "table", NULL), error), error);
}

/* ── the panel ───────────────────────────────────────────────────────── */

/*
 * CraftEditorPanel:
 *
 * The widgets of the Librecraft panel.  Owned by the panel widget (freed
 * when it is destroyed); the editor app outlives it.
 */
typedef struct
{
	LrgEditorApp *app;
	LrgTextInput *min;
	LrgTextInput *max;
	LrgTextInput *block;
	LrgTextInput *to;
	LrgTextInput *file;     /* a mod's buildings/NAME.yaml */
	LrgTextInput *front;    /* north, south, east or west */
	LrgTextInput *like;     /* "store: commercial, downtown" */
	LrgLabel     *result;
} CraftEditorPanel;

/* "x y z" (spaces or commas) as a JSON array member of @params */
static gboolean
put_pos(
	JsonObject   *params,
	const gchar  *name,
	const gchar  *text,
	GError      **error
){
	g_auto(GStrv) parts = g_strsplit_set(text != NULL ? text : "", " ,", -1);
	JsonArray *a = json_array_new();
	guint i;

	for (i = 0; parts[i] != NULL; i++)
	{
		gchar *end = NULL;
		gint64 v;

		if (*parts[i] == '\0')
			continue;
		v = g_ascii_strtoll(parts[i], &end, 10);
		if (end == NULL || *end != '\0')
			break;
		json_array_add_int_element(a, v);
	}
	if (parts[i] != NULL || json_array_get_length(a) != 3)
	{
		json_array_unref(a);
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: type three numbers, x y z", name);
		return FALSE;
	}
	json_object_set_array_member(params, name, a);
	return TRUE;
}

typedef JsonNode *(*MethodFunc) (LrgEditorServer *server, JsonObject *params, gpointer user_data, GError **error);

/* runs @method with what the panel holds and shows the answer */
static void
panel_run(
	CraftEditorPanel *p,
	MethodFunc        method,
	gboolean          box,
	const gchar      *block_key,
	const gchar      *to_key
){
	g_autoptr(JsonObject) params = json_object_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) out = NULL;
	g_autofree gchar *text = NULL;

	if (box && (!put_pos(params, "min", lrg_text_input_get_text(p->min), &error) ||
	            !put_pos(params, "max", lrg_text_input_get_text(p->max), &error)))
	{
		lrg_label_set_text(p->result, error->message);
		return;
	}
	if (block_key != NULL)
		json_object_set_string_member(params, block_key, lrg_text_input_get_text(p->block));
	if (to_key != NULL)
		json_object_set_string_member(params, to_key, lrg_text_input_get_text(p->to));
	out = method(NULL, params, p->app, &error);
	if (out == NULL)
	{
		lrg_label_set_text(p->result, error != NULL ? error->message : "failed");
		return;
	}
	text = json_to_string(out, TRUE);
	lrg_label_set_text(p->result, text);
}

static void
on_info(
	LrgWidget *button,
	gpointer   data
){
	(void)button;
	panel_run(data, method_info, FALSE, NULL, NULL);
}

static void
on_count(
	LrgWidget *button,
	gpointer   data
){
	(void)button;
	panel_run(data, method_count, TRUE, NULL, NULL);
}

static void
on_fill(
	LrgWidget *button,
	gpointer   data
){
	(void)button;
	panel_run(data, method_fill, TRUE, "block", NULL);
}

static void
on_replace(
	LrgWidget *button,
	gpointer   data
){
	(void)button;
	panel_run(data, method_replace, TRUE, "from", "to");
}

/* @text in the panel's result, broken into lines that fit its width */
static void
say_wrapped(
	CraftEditorPanel *p,
	const gchar      *text
){
	g_autoptr(GString) out = g_string_new(NULL);
	g_auto(GStrv) words = NULL;
	guint column = 0;
	guint i;
	g_autoptr(GString) spaced = g_string_new(text);

	g_string_replace(spaced, "\n", " \n", 0);
	words = g_strsplit(spaced->str, " ", -1);
	for (i = 0; words[i] != NULL; i++)
	{
		guint n = (guint)g_utf8_strlen(words[i], -1);

		if (words[i][0] == '\n')
			column = 0;
		else if (column > 0 && column + n + 1 > 32)
		{
			g_string_append_c(out, '\n');
			column = 0;
		}
		else if (column > 0)
		{
			g_string_append_c(out, ' ');
			column++;
		}
		g_string_append(out, words[i]);
		column += n;
	}
	lrg_label_set_text(p->result, out->str);
}

/* a building's request: what the Buildings panel holds */
static void
building_run(
	CraftEditorPanel *p,
	MethodFunc        method,
	gboolean          box
){
	g_autoptr(JsonObject) params = json_object_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) out = NULL;
	g_autofree gchar *text = NULL;
	const gchar *front = lrg_text_input_get_text(p->front);
	const gchar *like = lrg_text_input_get_text(p->like);
	const gchar *loot = lrg_text_input_get_text(p->block);

	if (!put_pos(params, "min", lrg_text_input_get_text(p->min), &error) ||
	    (box && !put_pos(params, "max", lrg_text_input_get_text(p->max), &error)))
	{
		if (method != method_building_check)
		{
			say_wrapped(p, box ? "from and to: three numbers each, x y z" : "from: three numbers, x y z");
			return;
		}
		g_clear_error(&error);
	}
	{
		const gchar *file = lrg_text_input_get_text(p->file);
		g_autofree gchar *home = (file != NULL && g_str_has_prefix(file, "~/")) ? g_build_filename(g_get_home_dir(), file + 2, NULL) : NULL;

		json_object_set_string_member(params, "file", home != NULL ? home : file != NULL ? file : "");
	}
	json_object_set_string_member(params, "front", front != NULL && *front != '\0' ? front : "north");
	/* "like: zone, zone" */
	if (like != NULL && *like != '\0')
	{
		g_auto(GStrv) parts = g_strsplit(like, ":", 2);

		json_object_set_string_member(params, "like", g_strstrip(parts[0]));
		if (parts[1] != NULL)
			json_object_set_string_member(params, "zones", parts[1]);
	}
	if (loot != NULL && *loot != '\0')
	{
		json_object_set_string_member(params, "loot", loot);
		json_object_set_string_member(params, "table", loot);
	}
	/* the button is pressed again and again as one draws */
	json_object_set_boolean_member(params, "replace", TRUE);
	out = method(NULL, params, p->app, &error);
	if (out == NULL)
	{
		say_wrapped(p, error != NULL ? error->message : "failed");
		return;
	}
	if (json_object_has_member(json_node_get_object(out), "problems"))
	{
		JsonArray *problems = json_object_get_array_member(json_node_get_object(out), "problems");
		GString *lines = g_string_new(method == method_building_export ? "Saved. " : "");
		guint i;

		g_string_append(lines, json_array_get_length(problems) == 0 ? "No mistakes found." : "To mend:");
		for (i = 0; i < json_array_get_length(problems); i++)
			g_string_append_printf(lines, "\n- %s", json_array_get_string_element(problems, i));
		text = g_string_free(lines, FALSE);
	}
	else
		text = json_to_string(out, TRUE);
	say_wrapped(p, text);
}

static void
on_building_save(
	LrgWidget *button,
	gpointer   data
){
	(void)button;
	building_run(data, method_building_export, TRUE);
}

static void
on_building_place(
	LrgWidget *button,
	gpointer   data
){
	(void)button;
	building_run(data, method_building_place, FALSE);
}

static void
on_building_check(
	LrgWidget *button,
	gpointer   data
){
	(void)button;
	building_run(data, method_building_check, FALSE);
}

static void
on_building_loot(
	LrgWidget *button,
	gpointer   data
){
	(void)button;
	building_run(data, method_building_loot, FALSE);
}

/* adds @child (transfer full) to @box: the container keeps its own reference */
static void
adopt(
	LrgContainer *box,
	gpointer      child
){
	lrg_container_add_child(box, LRG_WIDGET(child));
	g_object_unref(child);
}

/* a captioned row: the caption, then @child (transfer none: the caller adopts nothing) */
static void
add_row(
	LrgContainer *box,
	const gchar  *caption,
	LrgWidget    *child
){
	LrgHBox *row = lrg_hbox_new();

	lrg_container_set_spacing(LRG_CONTAINER(row), 6.0f);
	adopt(LRG_CONTAINER(row), lrg_label_new(caption));
	lrg_container_add_child(LRG_CONTAINER(row), child);
	adopt(box, row);
}

static LrgButton *
add_button(
	LrgContainer     *row,
	const gchar      *label,
	GCallback         handler,
	CraftEditorPanel *p
){
	LrgButton *b = lrg_button_new(label);

	g_signal_connect(b, "clicked", handler, p);
	adopt(row, b);
	return b;
}

/* @box (transfer full) in @panel, scrolling when the dock is short */
static void
set_scrolled(
	LrgDockPanel *panel,
	LrgWidget    *box
){
	LrgScrollBox *scroll = lrg_scroll_box_new();

	lrg_scroll_box_set_hscroll(scroll, FALSE);
	lrg_scroll_box_set_child(scroll, box);
	g_object_unref(box);
	lrg_dock_panel_set_child(panel, LRG_WIDGET(scroll));
	g_object_unref(scroll);
}

/* the building designer: a box of the world, saved as a mod's building */
static void
add_building_panel(
	LrgEditorApp *app
){
	CraftEditorPanel *p = g_new0(CraftEditorPanel, 1);
	LrgVBox *box = lrg_vbox_new();
	LrgHBox *first = lrg_hbox_new();
	LrgHBox *second = lrg_hbox_new();
	LrgDockPanel *panel;

	p->app = app;
	g_object_set_data_full(G_OBJECT(box), "craft-panel", p, g_free);
	lrg_container_set_spacing(LRG_CONTAINER(box), 6.0f);
	lrg_container_set_padding(LRG_CONTAINER(box), 8.0f);
	p->file = lrg_text_input_new_with_placeholder("my_mod/buildings/shop.yaml");
	lrg_text_input_set_max_length(p->file, 1024);
	p->min = lrg_text_input_new_with_placeholder("x y z: floor slab");
	p->max = lrg_text_input_new_with_placeholder("x y z: roof");
	p->front = lrg_text_input_new_with_placeholder("north: its street side");
	p->like = lrg_text_input_new_with_placeholder("store: downtown");
	p->block = lrg_text_input_new_with_placeholder("kitchen");
	add_row(LRG_CONTAINER(box), "file ", LRG_WIDGET(p->file));
	add_row(LRG_CONTAINER(box), "from ", LRG_WIDGET(p->min));
	add_row(LRG_CONTAINER(box), "to   ", LRG_WIDGET(p->max));
	add_row(LRG_CONTAINER(box), "front", LRG_WIDGET(p->front));
	add_row(LRG_CONTAINER(box), "like ", LRG_WIDGET(p->like));
	add_row(LRG_CONTAINER(box), "loot ", LRG_WIDGET(p->block));
	/* the rows hold the inputs now; the panel's pointers are borrowed */
	g_object_unref(p->file);
	g_object_unref(p->min);
	g_object_unref(p->max);
	g_object_unref(p->front);
	g_object_unref(p->like);
	g_object_unref(p->block);
	lrg_container_set_spacing(LRG_CONTAINER(first), 6.0f);
	lrg_container_set_spacing(LRG_CONTAINER(second), 6.0f);
	add_button(LRG_CONTAINER(first), "Save", G_CALLBACK(on_building_save), p);
	add_button(LRG_CONTAINER(first), "Check", G_CALLBACK(on_building_check), p);
	add_button(LRG_CONTAINER(second), "Place at from", G_CALLBACK(on_building_place), p);
	add_button(LRG_CONTAINER(second), "Mark loot", G_CALLBACK(on_building_loot), p);
	adopt(LRG_CONTAINER(box), first);
	adopt(LRG_CONTAINER(box), second);
	p->result = lrg_label_new("");
	adopt(LRG_CONTAINER(box), p->result);

	panel = lrg_dock_panel_new("librecraft-buildings", "Buildings");
	lrg_dock_panel_set_closable(panel, TRUE);
	set_scrolled(panel, LRG_WIDGET(box));
	lrg_editor_app_add_panel(app, panel, "tab:inspector");
	g_object_unref(panel);
}

/*
 * add_panel:
 *
 * Builds the Librecraft panel and docks it beside the inspector.  The
 * state struct lives as long as the panel's content box.
 */
static void
add_panel(
	LrgEditorApp *app
){
	CraftEditorPanel *p = g_new0(CraftEditorPanel, 1);
	LrgVBox *box = lrg_vbox_new();
	LrgHBox *buttons = lrg_hbox_new();
	LrgHBox *edits = lrg_hbox_new();
	LrgDockPanel *panel;

	p->app = app;
	g_object_set_data_full(G_OBJECT(box), "craft-panel", p, g_free);
	lrg_container_set_spacing(LRG_CONTAINER(box), 6.0f);
	lrg_container_set_padding(LRG_CONTAINER(box), 8.0f);
	adopt(LRG_CONTAINER(box), lrg_label_new("Bulk edits of the saved world"));
	p->min = lrg_text_input_new_with_placeholder("x y z");
	p->max = lrg_text_input_new_with_placeholder("x y z");
	p->block = lrg_text_input_new_with_placeholder("stone (replace: from)");
	p->to = lrg_text_input_new_with_placeholder("air (replace: to)");
	add_row(LRG_CONTAINER(box), "corner", LRG_WIDGET(p->min));
	add_row(LRG_CONTAINER(box), "corner", LRG_WIDGET(p->max));
	add_row(LRG_CONTAINER(box), "block ", LRG_WIDGET(p->block));
	add_row(LRG_CONTAINER(box), "to    ", LRG_WIDGET(p->to));
	/* the rows hold the inputs now; the panel's pointers are borrowed */
	g_object_unref(p->min);
	g_object_unref(p->max);
	g_object_unref(p->block);
	g_object_unref(p->to);
	lrg_container_set_spacing(LRG_CONTAINER(buttons), 6.0f);
	lrg_container_set_spacing(LRG_CONTAINER(edits), 6.0f);
	add_button(LRG_CONTAINER(buttons), "Info", G_CALLBACK(on_info), p);
	add_button(LRG_CONTAINER(buttons), "Count", G_CALLBACK(on_count), p);
	add_button(LRG_CONTAINER(edits), "Fill", G_CALLBACK(on_fill), p);
	add_button(LRG_CONTAINER(edits), "Replace", G_CALLBACK(on_replace), p);
	adopt(LRG_CONTAINER(box), buttons);
	adopt(LRG_CONTAINER(box), edits);
	p->result = lrg_label_new("");
	adopt(LRG_CONTAINER(box), p->result);

	panel = lrg_dock_panel_new("librecraft", "Librecraft");
	lrg_dock_panel_set_closable(panel, TRUE);
	set_scrolled(panel, LRG_WIDGET(box));
	lrg_editor_app_add_panel(app, panel, "tab:inspector");
	g_object_unref(panel);
}

/* ── the editor hook ─────────────────────────────────────────────────── */

static gboolean
librecraft_editor_init(
	LrgEditorApp  *app,
	GError       **error
){
	LrgEditorServer *server = lrg_editor_app_get_server(app);

	(void)error;
	/* worlds whose world.rvworld says `generator: librecraft` */
	craft_world_generator_register_factory();
	add_building_panel(app);
	add_panel(app);
	if (server == NULL)
		return TRUE;
	lrg_editor_server_register_method(server, "craft.info", method_info, app, NULL);
	lrg_editor_server_register_method(server, "craft.count", method_count, app, NULL);
	lrg_editor_server_register_method(server, "craft.fill", method_fill, app, NULL);
	lrg_editor_server_register_method(server, "craft.replace", method_replace, app, NULL);
	lrg_editor_server_register_method(server, "craft.building.export", method_building_export, app, NULL);
	lrg_editor_server_register_method(server, "craft.building.check", method_building_check, app, NULL);
	lrg_editor_server_register_method(server, "craft.building.place", method_building_place, app, NULL);
	lrg_editor_server_register_method(server, "craft.building.loot", method_building_loot, app, NULL);
	g_message("librecraft editor module %s: craft.info, craft.count, craft.fill, craft.replace, craft.building.*", craft_get_version());
	return TRUE;
}

LRG_DEFINE_GAME_MODULE(CRAFT_TYPE_EDITOR_GAME, "org.librecraft.Editor", "librecraft", CRAFT_VERSION_STRING)

LRG_DEFINE_GAME_MODULE_EDITOR(librecraft_editor_init)
