/* craft-smelting.c - furnace recipes and fuels
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * data/smelting.yaml lists what a furnace turns into what and how long a
 * fuel burns.  Times are in seconds in the file and in ticks (20 a
 * second) here.  Unknown item names are errors, as in the other tables:
 * a typo would otherwise make a recipe silently vanish.
 */

#include "librecraft.h"

#include <yaml-glib.h>

#define TICKS_PER_SECOND (20)

struct _CraftSmeltingTable
{
	GObject     parent_instance;

	GHashTable *recipes;   /* input id → CraftSmeltingRecipe* (owned) */
	GHashTable *fuels;     /* item id → burn ticks */
};

G_DEFINE_FINAL_TYPE(CraftSmeltingTable, craft_smelting_table, G_TYPE_OBJECT)

static void
craft_smelting_table_finalize(
	GObject *object
){
	CraftSmeltingTable *self = CRAFT_SMELTING_TABLE(object);

	g_clear_pointer(&self->recipes, g_hash_table_unref);
	g_clear_pointer(&self->fuels, g_hash_table_unref);
	G_OBJECT_CLASS(craft_smelting_table_parent_class)->finalize(object);
}

static void
craft_smelting_table_class_init(
	CraftSmeltingTableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_smelting_table_finalize;
}

static void
craft_smelting_table_init(
	CraftSmeltingTable *self
){
	self->recipes = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	self->fuels = g_hash_table_new(g_direct_hash, g_direct_equal);
}

/**
 * craft_smelting_table_new:
 *
 * Returns: (transfer full): an empty table
 */
CraftSmeltingTable *
craft_smelting_table_new(void)
{
	return g_object_new(CRAFT_TYPE_SMELTING_TABLE, NULL);
}

/* an item by name, or an error naming the file and the key */
static guint16
named(
	CraftItemRegistry  *items,
	const gchar        *name,
	const gchar        *path,
	GError            **error
){
	guint16 id = (name != NULL) ? craft_item_registry_lookup(items, name) : CRAFT_ITEM_NONE;

	if (id == CRAFT_ITEM_NONE)
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: unknown item \"%s\"", path, name != NULL ? name : "(missing)");
	return id;
}

/**
 * craft_smelting_table_load:
 * @items: the item registry
 * @path: (type filename) (nullable): the file; %NULL for smelting.yaml
 *   in the data directory
 * @error: return location for a #GError
 *
 * Reads `smelting:` ({ input, result, count, seconds }) and `fuels:`
 * ({ item, seconds }).
 *
 * Returns: (transfer full) (nullable): the table, or %NULL with @error set
 */
CraftSmeltingTable *
craft_smelting_table_load(
	CraftItemRegistry  *items,
	const gchar        *path,
	GError            **error
){
	g_autoptr(CraftSmeltingTable) self = NULL;
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *default_path = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *list;
	guint i;

	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(items), NULL);
	if (path == NULL)
		path = default_path = g_build_filename(craft_get_data_dir(), "smelting.yaml", NULL);

	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: not a mapping", path);
		return NULL;
	}
	top = yaml_node_get_mapping(root);
	self = craft_smelting_table_new();

	/* recipes */
	list = yaml_mapping_has_member(top, "smelting") ? yaml_mapping_get_sequence_member(top, "smelting") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		CraftSmeltingRecipe r;
		gdouble seconds;

		if (m == NULL)
			continue;
		r.input = named(items, yaml_mapping_get_string_member(m, "input"), path, error);
		if (r.input == CRAFT_ITEM_NONE)
			return NULL;
		r.result = named(items, yaml_mapping_get_string_member(m, "result"), path, error);
		if (r.result == CRAFT_ITEM_NONE)
			return NULL;
		r.count = (guint16)(yaml_mapping_has_member(m, "count") ? CLAMP(yaml_mapping_get_int_member(m, "count"), 1, 64) : 1);
		seconds = yaml_mapping_has_member(m, "seconds") ? yaml_mapping_get_double_member(m, "seconds") : 10.0;
		r.ticks = (guint)MAX(1.0, seconds * TICKS_PER_SECOND);
		craft_smelting_table_add(self, &r);
	}

	/* fuels */
	list = yaml_mapping_has_member(top, "fuels") ? yaml_mapping_get_sequence_member(top, "fuels") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		guint16 item;

		if (m == NULL)
			continue;
		item = named(items, yaml_mapping_get_string_member(m, "item"), path, error);
		if (item == CRAFT_ITEM_NONE)
			return NULL;
		craft_smelting_table_set_fuel(self, item,
		                              (guint)MAX(1.0, yaml_mapping_get_double_member(m, "seconds") * TICKS_PER_SECOND));
	}
	return g_steal_pointer(&self);
}

/**
 * craft_smelting_table_add:
 * @self: a table
 * @recipe: the recipe (copied); a later recipe for the same input wins
 *
 * Adds a recipe.
 */
void
craft_smelting_table_add(
	CraftSmeltingTable        *self,
	const CraftSmeltingRecipe *recipe
){
	g_return_if_fail(CRAFT_IS_SMELTING_TABLE(self));
	g_return_if_fail(recipe != NULL && recipe->input != CRAFT_ITEM_NONE);
	g_hash_table_replace(self->recipes, GUINT_TO_POINTER((guint)recipe->input), g_memdup2(recipe, sizeof(*recipe)));
}

/**
 * craft_smelting_table_set_fuel:
 * @self: a table
 * @item: an item
 * @ticks: how long one burns (0: not a fuel)
 *
 * Makes @item a fuel.
 */
void
craft_smelting_table_set_fuel(
	CraftSmeltingTable *self,
	guint16             item,
	guint               ticks
){
	g_return_if_fail(CRAFT_IS_SMELTING_TABLE(self));
	if (ticks == 0)
		g_hash_table_remove(self->fuels, GUINT_TO_POINTER((guint)item));
	else
		g_hash_table_replace(self->fuels, GUINT_TO_POINTER((guint)item), GUINT_TO_POINTER(ticks));
}

/**
 * craft_smelting_table_lookup:
 * @self: a table
 * @input: an item
 *
 * Returns: (transfer none) (nullable): what @input smelts into, or %NULL
 */
const CraftSmeltingRecipe *
craft_smelting_table_lookup(
	CraftSmeltingTable *self,
	guint16             input
){
	g_return_val_if_fail(CRAFT_IS_SMELTING_TABLE(self), NULL);
	return g_hash_table_lookup(self->recipes, GUINT_TO_POINTER((guint)input));
}

/**
 * craft_smelting_table_get_fuel:
 * @self: a table
 * @item: an item
 *
 * Returns: how many ticks one @item burns, 0 if it is no fuel
 */
guint
craft_smelting_table_get_fuel(
	CraftSmeltingTable *self,
	guint16             item
){
	g_return_val_if_fail(CRAFT_IS_SMELTING_TABLE(self), 0);
	return GPOINTER_TO_UINT(g_hash_table_lookup(self->fuels, GUINT_TO_POINTER((guint)item)));
}

/**
 * craft_smelting_table_merge:
 * @self: a table
 * @other: recipes and fuels to add (a mod's); on the same input or fuel,
 *   @other wins
 */
void
craft_smelting_table_merge(
	CraftSmeltingTable *self,
	CraftSmeltingTable *other
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	g_return_if_fail(CRAFT_IS_SMELTING_TABLE(self));
	g_return_if_fail(CRAFT_IS_SMELTING_TABLE(other));
	g_hash_table_iter_init(&iter, other->recipes);
	while (g_hash_table_iter_next(&iter, &k, &v))
		craft_smelting_table_add(self, v);
	g_hash_table_iter_init(&iter, other->fuels);
	while (g_hash_table_iter_next(&iter, &k, &v))
		craft_smelting_table_set_fuel(self, (guint16)GPOINTER_TO_UINT(k), GPOINTER_TO_UINT(v));
}

/**
 * craft_smelting_table_take:
 * @self: a table
 * @other: (transfer none): what it is to hold; left empty
 *
 * Replaces everything in @self with what is in @other.  The same object
 * stays: furnaces hold references to it, and see the new recipes when a
 * mod is reloaded (0.81).  Only while nothing is reading it.
 */
void
craft_smelting_table_take(
	CraftSmeltingTable *self,
	CraftSmeltingTable *other
){
	GHashTable *t;

	g_return_if_fail(CRAFT_IS_SMELTING_TABLE(self));
	g_return_if_fail(CRAFT_IS_SMELTING_TABLE(other) && other != self);
	t = self->recipes;
	self->recipes = other->recipes;
	other->recipes = t;
	g_hash_table_remove_all(t);
	t = self->fuels;
	self->fuels = other->fuels;
	other->fuels = t;
	g_hash_table_remove_all(t);
}
