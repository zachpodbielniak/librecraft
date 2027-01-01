/* craft-model-table.c - which blocks are drawn as models (data/models.yaml)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Until 0.82 the nine machines with models were a fixed table in
 * craft-client-machines.c.  They are data now, so that a model can be added
 * without touching code, also by a mod: a mod's models.yaml and models/ hold
 * the same as the game's, and an entry of a name or a block that is there
 * already takes its place.
 *
 * Reading is strict: a key nobody knows, a block that does not exist or a
 * size out of range is refused with the file and the entry in the message.
 * A mistake in how a thing looks is easier to find there than in the world.
 */

#include "librecraft.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

/* the most entries of one table (a bound against a runaway file) */
#define MAX_MODELS (4096)

struct _CraftModelTable
{
	LrgVoxelBlockRegistry *registry;  /* (owned) */
	GPtrArray             *defs;      /* (element-type CraftModelDef) */
	GHashTable            *by_name;   /* name (borrowed from the def) -> index */
};

static const gchar *const keys[] = {
	"name", "block", "file", "far", "icon", "turn", "fill", "height", "range", "moving", "glow", "shell", NULL
};

static void
def_free(
	gpointer data
){
	CraftModelDef *def = data;

	if (def == NULL)
		return;
	g_free(def->name);
	g_free(def->block);
	g_free(def->file);
	g_free(def->far);
	g_free(def->icon);
	g_clear_pointer(&def->shell, g_array_unref);
	g_free(def);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftModelDef, def_free)

/*
 * number:
 *
 * The number at @key, @fallback without the key.  The scalar is parsed here
 * because yaml-glib reads "abc" as 0.
 */
static gboolean
number(
	YamlMapping *m,
	const gchar *key,
	gdouble      minimum,
	gdouble      maximum,
	gfloat       fallback,
	const gchar *where,
	gfloat      *out,
	GError     **error
){
	YamlNode *node = yaml_mapping_get_member(m, key);
	const gchar *text;
	gchar *end = NULL;
	gdouble v;

	*out = fallback;
	if (node == NULL)
		return TRUE;
	text = (yaml_node_get_node_type(node) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(node) : NULL;
	v = (text != NULL) ? g_ascii_strtod(text, &end) : 0.0;
	if (text == NULL || end == text || *end != '\0' || !isfinite(v) || v < minimum || v > maximum)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s is a number from %g to %g", where, key, minimum, maximum);
		return FALSE;
	}
	*out = (gfloat)v;
	return TRUE;
}

/*
 * file_of:
 *
 * The path of the file named at @key in @dir/@sub, %NULL without the key.
 * Only a plain name is taken: a mod's table must not reach outside its
 * directory.
 */
static gboolean
file_of(
	YamlMapping  *m,
	const gchar  *key,
	const gchar  *suffix,
	const gchar  *dir,
	const gchar  *sub,
	gboolean      must_exist,
	const gchar  *where,
	gchar       **out,
	GError      **error
){
	YamlNode *node = yaml_mapping_get_member(m, key);
	const gchar *name;

	*out = NULL;
	if (node == NULL)
		return TRUE;
	name = (yaml_node_get_node_type(node) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(node) : NULL;
	if (name == NULL || *name == '\0' || *name == '.' || strpbrk(name, "/\\") != NULL || !g_str_has_suffix(name, suffix))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s is the name of a %s file in %s", where, key, suffix, sub);
		return FALSE;
	}
	*out = g_build_filename(dir, sub, name, NULL);
	if (must_exist && !g_file_test(*out, G_FILE_TEST_IS_REGULAR))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: there is no %s", where, *out);
		g_clear_pointer(out, g_free);
		return FALSE;
	}
	return TRUE;
}

/* read_def: one entry, checked */
static CraftModelDef *
read_def(
	CraftModelTable *self,
	YamlMapping     *m,
	const gchar     *dir,
	gboolean         must_exist,
	const gchar     *where,
	GError         **error
){
	g_autoptr(CraftModelDef) def = g_new0(CraftModelDef, 1);
	const gchar *moving;
	const gchar *glow;
	const gchar *name;
	gfloat height;
	guint i;

	for (i = 0; i < yaml_mapping_get_size(m); i++)
		if (!g_strv_contains(keys, yaml_mapping_get_key(m, i)))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: there is no key %s", where, yaml_mapping_get_key(m, i));
			return NULL;
		}

	/* 1. what it is drawn for, and what it is called */
	def->block = g_strdup(yaml_mapping_get_string_member(m, "block"));
	name = yaml_mapping_get_string_member(m, "name");
	def->name = g_strdup(name != NULL ? name : def->block);
	if (def->name == NULL || *def->name == '\0')
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: needs a block: or a name:", where);
		return NULL;
	}
	if (def->block != NULL)
	{
		def->id = lrg_voxel_block_registry_lookup(self->registry, def->block);
		if (def->id == LRG_VOXEL_AIR)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: there is no block %s", where, def->block);
			return NULL;
		}
	}

	/* 2. its files */
	if (!file_of(m, "file", ".glb", dir, "models", must_exist, where, &def->file, error) ||
	    !file_of(m, "far", ".glb", dir, "models", must_exist, where, &def->far, error) ||
	    !file_of(m, "icon", ".png", dir, "models/icons", must_exist, where, &def->icon, error))
		return NULL;
	if (def->file == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: needs a file:", where);
		return NULL;
	}

	/* 3. how it stands */
	if (!number(m, "turn", -360.0, 360.0, 0.0f, where, &def->turn, error) ||
	    !number(m, "fill", 0.05, 4.0, 0.0f, where, &def->fill, error) ||
	    !number(m, "height", 1.0, CRAFT_MODEL_MAX_HEIGHT, 1.0f, where, &height, error) ||
	    !number(m, "range", 8.0, 512.0, CRAFT_MODEL_DEFAULT_RANGE, where, &def->range, error))
		return NULL;
	def->height = (guint)height;
	if ((gfloat)def->height != height)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: height is 1 or 2 blocks", where);
		return NULL;
	}
	if (def->block != NULL)
	{
		g_autofree gchar *top = g_strconcat(def->block, "_top", NULL);
		guint16 id = lrg_voxel_block_registry_lookup(self->registry, top);

		/* a pair is one thing: with half of it drawn as boxes the other half
		 * would stand in the model or float over it */
		if ((def->height == 2) != (id != LRG_VOXEL_AIR))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", where,
			            def->height == 2 ? "height: 2 needs a block with a _top" : "the block has a _top, so it needs height: 2");
			return NULL;
		}
		def->top = id;
	}

	/* (0.120) the blocks the rest of it fills, when it is more than one: no
	 * part of a wrecked car is drawn as a box while the car is a model */
	if (yaml_mapping_has_member(m, "shell"))
	{
		YamlNode *node = yaml_mapping_get_member(m, "shell");
		YamlSequence *list = (yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(node) : NULL;

		if (list == NULL || def->block == NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: shell is a list of blocks, for an entry with a block:", where);
			return NULL;
		}
		def->shell = g_array_new(FALSE, FALSE, sizeof(guint16));
		for (i = 0; i < yaml_sequence_get_length(list); i++)
		{
			const gchar *part = yaml_sequence_get_string_element(list, i);
			guint16 id = (part != NULL) ? lrg_voxel_block_registry_lookup(self->registry, part) : LRG_VOXEL_AIR;

			if (id == LRG_VOXEL_AIR)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: shell: there is no block %s", where, part != NULL ? part : "without a name");
				return NULL;
			}
			g_array_append_val(def->shell, id);
		}
	}

	/* 4. what moves */
	moving = yaml_mapping_get_string_member(m, "moving");
	if (g_strcmp0(moving, "rock") == 0)
		def->moving = CRAFT_MODEL_MOVING_ROCK;
	else if (yaml_mapping_has_member(m, "moving") && g_strcmp0(moving, "none") != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: moving is none or rock", where);
		return NULL;
	}

	/* 5. when it shines */
	glow = yaml_mapping_get_string_member(m, "glow");
	if (g_strcmp0(glow, "always") == 0)
		def->glow = CRAFT_MODEL_GLOW_ALWAYS;
	else if (yaml_mapping_has_member(m, "glow") && g_strcmp0(glow, "running") != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: glow is running or always", where);
		return NULL;
	}
	return g_steal_pointer(&def);
}

/* read_file: the entries of @dir/models.yaml; none without the file */
static GPtrArray *
read_file(
	CraftModelTable *self,
	const gchar     *dir,
	gboolean         must_exist,
	GError         **error
){
	g_autofree gchar *path = g_build_filename(dir, "models.yaml", NULL);
	g_autoptr(GPtrArray) out = g_ptr_array_new_with_free_func(def_free);
	g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GHashTable) blocks = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *list;
	guint i;

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return g_steal_pointer(&out);
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	list = (top != NULL) ? yaml_mapping_get_sequence_member(top, "models") : NULL;
	if (list == NULL || yaml_sequence_get_length(list) > MAX_MODELS)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: needs a list models: of at most %d", path, MAX_MODELS);
		return NULL;
	}
	for (i = 0; i < yaml_sequence_get_length(list); i++)
	{
		YamlNode *node = yaml_sequence_get_element(list, i);
		YamlMapping *m = (yaml_node_get_node_type(node) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(node) : NULL;
		const gchar *who = (m != NULL) ? yaml_mapping_get_string_member(m, "name") : NULL;
		g_autofree gchar *where = NULL;
		CraftModelDef *def;

		if (who == NULL && m != NULL)
			who = yaml_mapping_get_string_member(m, "block");
		where = (who != NULL) ? g_strdup_printf("%s: model %s", path, who) : g_strdup_printf("%s: model %u", path, i + 1);
		if (m == NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: is no mapping", where);
			return NULL;
		}
		def = read_def(self, m, dir, must_exist, where, error);
		if (def == NULL)
			return NULL;
		g_ptr_array_add(out, def);
		if (!g_hash_table_add(seen, def->name) || (def->id != 0 && !g_hash_table_add(blocks, GUINT_TO_POINTER((guint)def->id))))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: is there twice", where);
			return NULL;
		}
	}
	return g_steal_pointer(&out);
}

/* put: @def into the table, over an entry of its name or its block */
static void
put(
	CraftModelTable *self,
	CraftModelDef   *def
){
	guint i;

	for (i = 0; i < self->defs->len; i++)
	{
		CraftModelDef *old = g_ptr_array_index(self->defs, i);

		if (g_strcmp0(old->name, def->name) != 0 && (def->id == 0 || old->id != def->id))
			continue;
		g_hash_table_remove(self->by_name, old->name);
		self->defs->pdata[i] = def;
		g_hash_table_insert(self->by_name, def->name, GUINT_TO_POINTER(i));
		def_free(old);
		return;
	}
	g_ptr_array_add(self->defs, def);
	g_hash_table_insert(self->by_name, def->name, GUINT_TO_POINTER(self->defs->len - 1));
}

/**
 * craft_model_table_add_dir: (skip)
 * @self: a table
 * @dir: a mod's directory, with a models.yaml and a models/ in it
 * @error: return location for a #GError
 *
 * Adds a mod's models.  One for a block (or of a name) the table has takes
 * its place.  Every file named has to be there.  After a mistake nothing was
 * added.
 *
 * Returns: whether the file was right, or not there
 */
gboolean
craft_model_table_add_dir(
	CraftModelTable  *self,
	const gchar      *dir,
	GError          **error
){
	g_autoptr(GPtrArray) defs = NULL;
	guint i;

	g_return_val_if_fail(self != NULL && dir != NULL, FALSE);

	defs = read_file(self, dir, TRUE, error);
	if (defs == NULL)
		return FALSE;
	g_ptr_array_set_free_func(defs, NULL);
	for (i = 0; i < defs->len; i++)
		put(self, g_ptr_array_index(defs, i));
	return TRUE;
}

/**
 * craft_model_table_load: (skip)
 * @data_dir: (nullable): where models.yaml is (the data directory)
 * @registry: the blocks
 * @error: return location for a #GError
 *
 * Reads the game's table.  A file it names may be missing: a server's data
 * directory has no art, and a client without it draws the block's boxes.
 *
 * Returns: (transfer full) (nullable): the table (empty without a
 *   models.yaml), or %NULL when it is malformed
 */
CraftModelTable *
craft_model_table_load(
	const gchar            *data_dir,
	LrgVoxelBlockRegistry  *registry,
	GError                **error
){
	g_autoptr(CraftModelTable) self = NULL;
	g_autoptr(GPtrArray) defs = NULL;
	guint i;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), NULL);

	self = g_new0(CraftModelTable, 1);
	self->registry = g_object_ref(registry);
	self->defs = g_ptr_array_new_with_free_func(def_free);
	self->by_name = g_hash_table_new(g_str_hash, g_str_equal);
	defs = read_file(self, data_dir != NULL ? data_dir : craft_get_data_dir(), FALSE, error);
	if (defs == NULL)
		return NULL;
	g_ptr_array_set_free_func(defs, NULL);
	for (i = 0; i < defs->len; i++)
		put(self, g_ptr_array_index(defs, i));
	return g_steal_pointer(&self);
}

/**
 * craft_model_table_free: (skip)
 * @self: (nullable): a table
 */
void
craft_model_table_free(
	CraftModelTable *self
){
	if (self == NULL)
		return;
	g_clear_pointer(&self->by_name, g_hash_table_unref);
	g_clear_pointer(&self->defs, g_ptr_array_unref);
	g_clear_object(&self->registry);
	g_free(self);
}

/**
 * craft_model_table_get_count: (skip)
 * @self: a table
 *
 * Returns: how many entries it has
 */
guint
craft_model_table_get_count(
	const CraftModelTable *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->defs->len;
}

/**
 * craft_model_table_get: (skip)
 * @self: a table
 * @index: below craft_model_table_get_count()
 *
 * Returns: (transfer none) (nullable): the entry
 */
const CraftModelDef *
craft_model_table_get(
	const CraftModelTable *self,
	guint                  index
){
	g_return_val_if_fail(self != NULL, NULL);
	return (index < self->defs->len) ? g_ptr_array_index(self->defs, index) : NULL;
}

/**
 * craft_model_table_find: (skip)
 * @self: a table
 * @name: (nullable): an entry's name
 *
 * Returns: its index, -1 without one
 */
gint
craft_model_table_find(
	const CraftModelTable *self,
	const gchar           *name
){
	gpointer index;

	g_return_val_if_fail(self != NULL, -1);
	if (name == NULL || !g_hash_table_lookup_extended(self->by_name, name, NULL, &index))
		return -1;
	return (gint)GPOINTER_TO_UINT(index);
}
