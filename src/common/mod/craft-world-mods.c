/* craft-world-mods.c - which mods a world switches off or on (mods.yaml)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * `server.mods.disabled` is for every world of a computer.  A world may
 * differ (0.81): `<world>/mods.yaml` lists what is on or off in it.  It is
 * written by /mods on|off and by the menu; a world without one does as the
 * configuration says.
 */

#include "librecraft.h"

#include <string.h>
#include <yaml-glib.h>

G_DEFINE_BOXED_TYPE(CraftWorldMods, craft_world_mods, craft_world_mods_copy, craft_world_mods_free)

static GHashTable *
new_set(void)
{
	return g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

/* as CraftMod's ids: nothing that would need quoting in the file */
static gboolean
plain_id(
	const gchar *id
){
	gsize i;

	if (id == NULL || *id == '\0' || strlen(id) > 64)
		return FALSE;
	for (i = 0; id[i] != '\0'; i++)
		if (!g_ascii_islower(id[i]) && !g_ascii_isdigit(id[i]) && id[i] != '_')
			return FALSE;
	return TRUE;
}

/**
 * craft_world_mods_copy:
 * @self: a list
 *
 * Returns: (transfer full): a copy
 */
CraftWorldMods *
craft_world_mods_copy(
	const CraftWorldMods *self
){
	CraftWorldMods *c;
	GHashTableIter iter;
	gpointer k;

	g_return_val_if_fail(self != NULL, NULL);
	c = g_new0(CraftWorldMods, 1);
	c->on = new_set();
	c->off = new_set();
	c->drop_missing_cars = self->drop_missing_cars;
	g_hash_table_iter_init(&iter, self->on);
	while (g_hash_table_iter_next(&iter, &k, NULL))
		g_hash_table_add(c->on, g_strdup(k));
	g_hash_table_iter_init(&iter, self->off);
	while (g_hash_table_iter_next(&iter, &k, NULL))
		g_hash_table_add(c->off, g_strdup(k));
	return c;
}

/**
 * craft_world_mods_free:
 * @self: (nullable) (transfer full): a list
 */
void
craft_world_mods_free(
	CraftWorldMods *self
){
	if (self == NULL)
		return;
	g_hash_table_unref(self->on);
	g_hash_table_unref(self->off);
	g_free(self);
}

static void
read_ids(
	YamlMapping *top,
	const gchar *key,
	GHashTable  *out
){
	YamlSequence *seq = yaml_mapping_has_member(top, key) ? yaml_mapping_get_sequence_member(top, key) : NULL;
	guint i;

	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && i < 1024; i++)
	{
		const gchar *id = yaml_sequence_get_string_element(seq, i);

		if (plain_id(id))
			g_hash_table_add(out, g_strdup(id));
	}
}

/**
 * craft_world_mods_load:
 * @world_dir: (type filename): a world
 *
 * Reads a world's mods.yaml.  None, or one that does not read (with a
 * message), says nothing about any mod.
 *
 * Returns: (transfer full): what it says
 */
CraftWorldMods *
craft_world_mods_load(
	const gchar *world_dir
){
	CraftWorldMods *self = g_new0(CraftWorldMods, 1);
	g_autofree gchar *path = NULL;
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) error = NULL;
	YamlNode *root;
	YamlMapping *top;

	self->on = new_set();
	self->off = new_set();
	g_return_val_if_fail(world_dir != NULL, self);
	path = g_build_filename(world_dir, "mods.yaml", NULL);
	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return self;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, &error))
	{
		g_message("librecraft: %s: %s", path, error->message);
		return self;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
		return self;
	top = yaml_node_get_mapping(root);
	read_ids(top, "on", self->on);
	read_ids(top, "off", self->off);
	self->drop_missing_cars = yaml_mapping_has_member(top, "drop_missing_cars") &&
	                          yaml_mapping_get_boolean_member(top, "drop_missing_cars");
	return self;
}

static void
write_ids(
	GString     *out,
	const gchar *key,
	GHashTable  *ids
){
	g_autoptr(GList) list = g_list_sort(g_hash_table_get_keys(ids), (GCompareFunc)g_strcmp0);
	GList *l;

	g_string_append_printf(out, "%s: [", key);
	for (l = list; l != NULL; l = l->next)
		g_string_append_printf(out, "%s%s", l != list ? ", " : "", (const gchar *)l->data);
	g_string_append(out, "]\n");
}

/**
 * craft_world_mods_save:
 * @self: a list
 * @world_dir: (type filename): a world
 * @error: return location for a #GError
 *
 * Writes a world's mods.yaml (through a temporary file: a crash leaves the
 * old one).
 *
 * Returns: whether it was written
 */
gboolean
craft_world_mods_save(
	const CraftWorldMods  *self,
	const gchar           *world_dir,
	GError               **error
){
	g_autofree gchar *path = NULL;
	g_autoptr(GString) out = g_string_new("# Which mods this world uses, where it differs from server.mods.disabled\n"
	                                      "# (/mods on ID, /mods off ID, or the world's Mods page in the menu).\n");

	g_return_val_if_fail(self != NULL && world_dir != NULL, FALSE);
	path = g_build_filename(world_dir, "mods.yaml", NULL);
	write_ids(out, "on", self->on);
	write_ids(out, "off", self->off);
	if (self->drop_missing_cars)
		g_string_append(out, "drop_missing_cars: true\n");
	return g_file_set_contents(path, out->str, (gssize)out->len, error);
}

/**
 * craft_world_mods_get:
 * @self: a list
 * @id: a mod's id
 *
 * Returns: what the world says about it
 */
CraftWorldModChoice
craft_world_mods_get(
	const CraftWorldMods *self,
	const gchar          *id
){
	g_return_val_if_fail(self != NULL && id != NULL, CRAFT_WORLD_MOD_DEFAULT);
	return g_hash_table_contains(self->off, id) ? CRAFT_WORLD_MOD_OFF
	       : g_hash_table_contains(self->on, id) ? CRAFT_WORLD_MOD_ON : CRAFT_WORLD_MOD_DEFAULT;
}

/**
 * craft_world_mods_set:
 * @self: a list
 * @id: a mod's id
 * @choice: what the world is to say about it
 */
void
craft_world_mods_set(
	CraftWorldMods      *self,
	const gchar         *id,
	CraftWorldModChoice  choice
){
	g_return_if_fail(self != NULL);
	if (!plain_id(id))
		return;
	g_hash_table_remove(self->on, id);
	g_hash_table_remove(self->off, id);
	if (choice == CRAFT_WORLD_MOD_ON)
		g_hash_table_add(self->on, g_strdup(id));
	else if (choice == CRAFT_WORLD_MOD_OFF)
		g_hash_table_add(self->off, g_strdup(id));
}

/**
 * craft_world_mods_dup_disabled:
 * @self: a list
 * @configured: (array zero-terminated=1) (nullable): what the
 *   configuration switches off
 *
 * Returns: (transfer full) (array zero-terminated=1): the ids that are off
 *   in this world
 */
gchar **
craft_world_mods_dup_disabled(
	const CraftWorldMods *self,
	const gchar * const  *configured
){
	GPtrArray *out = g_ptr_array_new();
	GHashTableIter iter;
	gpointer k;
	guint i;

	g_return_val_if_fail(self != NULL, NULL);
	for (i = 0; configured != NULL && configured[i] != NULL; i++)
		if (!g_hash_table_contains(self->on, configured[i]) && !g_hash_table_contains(self->off, configured[i]))
			g_ptr_array_add(out, g_strdup(configured[i]));
	g_hash_table_iter_init(&iter, self->off);
	while (g_hash_table_iter_next(&iter, &k, NULL))
		g_ptr_array_add(out, g_strdup(k));
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/**
 * craft_world_mods_dup_cars: (skip)
 * @mod: a mod
 *
 * Returns: (transfer full): the names of the train cars it adds, a set
 */
GHashTable *
craft_world_mods_dup_cars(
	CraftMod *mod
){
	GHashTable *out = new_set();
	CraftRollingStockTable *table = craft_rolling_stock_table_load(NULL, NULL);
	guint n;
	guint i;

	if (table == NULL)
		return out;
	n = craft_rolling_stock_table_get_count(table);
	if (craft_rolling_stock_table_add_dir(table, craft_mod_get_directory(mod), FALSE, NULL))
		for (i = n; i < craft_rolling_stock_table_get_count(table); i++)
			g_hash_table_add(out, g_strdup(craft_rolling_stock_table_get(table, i)->name));
	craft_rolling_stock_table_free(table);
	return out;
}

/* the top mapping of a YAML file of a world; %NULL: none */
static YamlMapping *
top_of(
	YamlParser  *parser,
	const gchar *dir,
	const gchar *file
){
	g_autofree gchar *path = g_build_filename(dir, file, NULL);
	YamlNode *root;

	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR) || !yaml_parser_load_from_file(parser, path, NULL))
		return NULL;
	root = yaml_parser_get_root(parser);
	return (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
}

/**
 * craft_world_mods_dup_need:
 * @world_dir: (type filename): a world nobody runs
 * @mod: a mod
 *
 * Whether the world would not open without @mod: its mode is the mod's, or
 * a train in it has one of the mod's cars.
 *
 * Returns: (transfer full) (nullable): why, for people; %NULL when it is
 *   not needed
 */
gchar *
craft_world_mods_dup_need(
	const gchar *world_dir,
	CraftMod    *mod
){
	g_autoptr(YamlParser) level = yaml_parser_new();
	g_autoptr(YamlParser) rails = yaml_parser_new();
	g_autoptr(GHashTable) cars = NULL;
	YamlMapping *top;
	YamlSequence *trains;
	guint i;
	guint k;

	g_return_val_if_fail(world_dir != NULL && CRAFT_IS_MOD(mod), NULL);
	/* 1. the mode, unless the game has one of that name */
	top = top_of(level, world_dir, "level.yaml");
	if (top != NULL && yaml_mapping_has_member(top, "mode") && yaml_mapping_get_string_member(top, "mode") != NULL &&
	    strchr(yaml_mapping_get_string_member(top, "mode"), '/') == NULL)
	{
		const gchar *mode = yaml_mapping_get_string_member(top, "mode");
		g_autofree gchar *file = g_strconcat(mode, ".yaml", NULL);
		g_autofree gchar *theirs = g_build_filename(craft_mod_get_directory(mod), "modes", file, NULL);
		g_autofree gchar *ours = g_build_filename(craft_get_data_dir(), "modes", file, NULL);

		if (g_file_test(theirs, G_FILE_TEST_EXISTS) && !g_file_test(ours, G_FILE_TEST_EXISTS))
			return g_strdup_printf("this world runs in its mode, %s", mode);
	}
	/* 2. the trains */
	cars = craft_world_mods_dup_cars(mod);
	if (g_hash_table_size(cars) == 0)
		return NULL;
	top = top_of(rails, world_dir, "railways.yaml");
	trains = (top != NULL) ? yaml_mapping_get_sequence_member(top, "trains") : NULL;
	for (i = 0; trains != NULL && i < yaml_sequence_get_length(trains); i++)
	{
		YamlMapping *t = yaml_sequence_get_mapping_element(trains, i);
		YamlSequence *list = (t != NULL) ? yaml_mapping_get_sequence_member(t, "cars") : NULL;

		for (k = 0; list != NULL && k < yaml_sequence_get_length(list); k++)
		{
			YamlMapping *c = yaml_sequence_get_mapping_element(list, k);
			const gchar *kind = (c != NULL) ? yaml_mapping_get_string_member(c, "kind") : NULL;

			if (kind != NULL && g_hash_table_contains(cars, kind))
				return g_strdup_printf("a train in this world has its car %s", kind);
		}
	}
	return NULL;
}
