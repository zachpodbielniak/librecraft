/* craft-research.c - the tech tree from data/research.yaml (0.44)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Shared by the server (what may be made, what a research desk does) and
 * the client (the tech tree screen).  A node names the items it unlocks;
 * an item no node names is free from the start.  Researched sets are
 * byte arrays indexed by node (1: researched), so a set travels and saves
 * as a list of node ids.
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"

#include <yaml-glib.h>
#include <math.h>

#define MAX_NODES  (256)
#define MAX_ERAS   (32)

struct _CraftResearchTable
{
	GObject     parent_instance;

	GPtrArray  *nodes;     /* (element-type CraftResearchNode) owned */
	GPtrArray  *eras;      /* (element-type utf8) owned */
	GHashTable *by_id;     /* id → node */
	GHashTable *by_item;   /* item id → node unlocking it */
};

G_DEFINE_FINAL_TYPE(CraftResearchTable, craft_research_table, G_TYPE_OBJECT)

static void
node_free(
	gpointer data
){
	CraftResearchNode *n = data;

	guint i;

	for (i = 0; i < n->n_samples; i++)
	{
		g_clear_pointer(&n->samples[i].any, g_array_unref);
		g_free(n->samples[i].label);
	}
	g_free(n->id);
	g_free(n->name);
	g_clear_pointer(&n->requires, g_array_unref);
	g_clear_pointer(&n->unlocks, g_array_unref);
	g_free(n);
}

static void
craft_research_table_finalize(
	GObject *object
){
	CraftResearchTable *self = CRAFT_RESEARCH_TABLE(object);

	g_clear_pointer(&self->by_id, g_hash_table_unref);
	g_clear_pointer(&self->by_item, g_hash_table_unref);
	g_clear_pointer(&self->nodes, g_ptr_array_unref);
	g_clear_pointer(&self->eras, g_ptr_array_unref);
	G_OBJECT_CLASS(craft_research_table_parent_class)->finalize(object);
}

static void
craft_research_table_class_init(
	CraftResearchTableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_research_table_finalize;
}

static void
craft_research_table_init(
	CraftResearchTable *self
){
	self->nodes = g_ptr_array_new_with_free_func(node_free);
	self->eras = g_ptr_array_new_with_free_func(g_free);
	self->by_id = g_hash_table_new(g_str_hash, g_str_equal);
	self->by_item = g_hash_table_new(g_direct_hash, g_direct_equal);
}

static const gchar *
scalar(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = (m != NULL) ? yaml_mapping_get_member(m, key) : NULL;

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_string(n) : NULL;
}

static const gchar *
element(
	YamlSequence *seq,
	guint         i
){
	YamlNode *n = yaml_sequence_get_element(seq, i);

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_string(n) : NULL;
}

/**
 * craft_research_table_load:
 * @data_dir: (nullable): the data directory, or %NULL for craft_get_data_dir()
 * @items: the item registry
 * @error: return location for a #GError
 *
 * Reads data/research.yaml.  A node naming an unknown era or a node it
 * requires that is not listed before it is an error; unknown items in
 * samples or unlocks are skipped with a warning.  No file is no tree.
 *
 * Returns: (transfer full) (nullable): the tree
 */
CraftResearchTable *
craft_research_table_load(
	const gchar        *data_dir,
	CraftItemRegistry  *items,
	GError            **error
){
	g_autofree gchar *path = g_build_filename(data_dir != NULL ? data_dir : craft_get_data_dir(), "research.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(CraftResearchTable) self = g_object_new(CRAFT_TYPE_RESEARCH_TABLE, NULL);
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *eras;
	YamlSequence *list;
	YamlSequence *hands;
	g_autoptr(GHashTable) tags = NULL;
	guint per_era[MAX_ERAS] = { 0 };
	guint i;

	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(items), NULL);
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return g_steal_pointer(&self);
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	eras = (top != NULL) ? yaml_mapping_get_sequence_member(top, "eras") : NULL;
	for (i = 0; eras != NULL && i < yaml_sequence_get_length(eras) && i < MAX_ERAS; i++)
		g_ptr_array_add(self->eras, g_strdup(element(eras, i) != NULL ? element(eras, i) : "?"));
	/* (0.97) the eras a desk without power will do for: power itself is
	 * something to research, and nobody could */
	hands = (top != NULL && yaml_mapping_has_member(top, "by-hand")) ? yaml_mapping_get_sequence_member(top, "by-hand") : NULL;
	tags = craft_item_tags_load(items, data_dir != NULL ? data_dir : craft_get_data_dir(), NULL);
	list = (top != NULL) ? yaml_mapping_get_sequence_member(top, "nodes") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && self->nodes->len < MAX_NODES; i++)
	{
		YamlNode *n = yaml_sequence_get_element(list, i);
		YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		YamlSequence *req = (m != NULL) ? yaml_mapping_get_sequence_member(m, "requires") : NULL;
		YamlSequence *unl = (m != NULL) ? yaml_mapping_get_sequence_member(m, "unlocks") : NULL;
		YamlMapping *samples = (m != NULL) ? yaml_mapping_get_mapping_member(m, "samples") : NULL;
		const gchar *id = scalar(m, "id");
		const gchar *era = scalar(m, "era");
		CraftResearchNode *node;
		guint k;

		if (id == NULL || g_hash_table_contains(self->by_id, id))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: node %u has no id or repeats one", path, i);
			return NULL;
		}
		node = g_new0(CraftResearchNode, 1);
		node->index = self->nodes->len;
		node->id = g_strdup(id);
		node->name = g_strdup(scalar(m, "name") != NULL ? scalar(m, "name") : id);
		node->requires = g_array_new(FALSE, FALSE, sizeof(guint));
		node->unlocks = g_array_new(FALSE, FALSE, sizeof(guint16));
		node->seconds = (scalar(m, "seconds") != NULL) ? g_ascii_strtod(scalar(m, "seconds"), NULL) : 30.0;
		if (!isfinite(node->seconds))
			node->seconds = 30.0;
		node->seconds = CLAMP(node->seconds, 1.0, 86400.0);
		g_ptr_array_add(self->nodes, node);
		g_hash_table_insert(self->by_id, node->id, node);
		for (k = 0; k < self->eras->len; k++)
			if (g_strcmp0(g_ptr_array_index(self->eras, k), era) == 0)
				break;
		if (k == self->eras->len)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: node %s: unknown era %s", path, id, era != NULL ? era : "(none)");
			return NULL;
		}
		node->era = k;
		for (k = 0; hands != NULL && k < yaml_sequence_get_length(hands); k++)
			node->by_hand |= g_strcmp0(element(hands, k), era) == 0;
		node->column = per_era[node->era]++;
		for (k = 0; req != NULL && k < yaml_sequence_get_length(req); k++)
		{
			CraftResearchNode *r = g_hash_table_lookup(self->by_id, element(req, k) != NULL ? element(req, k) : "");

			if (r == NULL || r == node)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: node %s requires %s, not listed before it", path, id,
				            element(req, k) != NULL ? element(req, k) : "?");
				return NULL;
			}
			g_array_append_val(node->requires, r->index);
		}
		if (samples != NULL)
		{
			g_autoptr(GList) keys = yaml_mapping_get_members(samples);
			GList *l;

			for (l = keys; l != NULL && node->n_samples < CRAFT_RESEARCH_MAX_SAMPLES; l = l->next)
			{
				const gchar *key = l->data;
				GPtrArray *of = (key[0] == '#' && tags != NULL) ? g_hash_table_lookup(tags, key + 1) : NULL;
				guint16 item = craft_item_registry_lookup(items, (of != NULL && of->len > 0) ? g_ptr_array_index(of, 0) : key);
				const gchar *count = scalar(samples, l->data);

				if (item == CRAFT_ITEM_NONE)
				{
					g_warning("%s: node %s: unknown sample %s", path, id, (const gchar *)l->data);
					continue;
				}
				node->samples[node->n_samples].item = item;
				node->samples[node->n_samples].count = (guint16)CLAMP(count != NULL ? g_ascii_strtoll(count, NULL, 10) : 1, 1, 64);
				if (of != NULL)
				{
					GArray *any = g_array_new(FALSE, FALSE, sizeof(guint16));
					guint t;

					for (t = 0; t < of->len; t++)
					{
						guint16 one = craft_item_registry_lookup(items, g_ptr_array_index(of, t));

						if (one != CRAFT_ITEM_NONE)
							g_array_append_val(any, one);
					}
					node->samples[node->n_samples].any = any;
					node->samples[node->n_samples].label = g_strdup_printf("%s of any kind", key + 1);
				}
				node->n_samples++;
			}
		}
		for (k = 0; unl != NULL && k < yaml_sequence_get_length(unl); k++)
		{
			guint16 item = craft_item_registry_lookup(items, element(unl, k));

			if (item == CRAFT_ITEM_NONE)
			{
				g_warning("%s: node %s unlocks unknown %s", path, id, element(unl, k) != NULL ? element(unl, k) : "?");
				continue;
			}
			g_array_append_val(node->unlocks, item);
			if (!g_hash_table_contains(self->by_item, GUINT_TO_POINTER((guint)item)))
				g_hash_table_insert(self->by_item, GUINT_TO_POINTER((guint)item), node);
		}
	}
	return g_steal_pointer(&self);
}

/**
 * craft_research_table_get_count:
 * @self: a tree
 *
 * Returns: how many nodes it has
 */
guint
craft_research_table_get_count(
	CraftResearchTable *self
){
	g_return_val_if_fail(CRAFT_IS_RESEARCH_TABLE(self), 0);
	return self->nodes->len;
}

/**
 * craft_research_table_get:
 * @self: a tree
 * @index: 0..count-1
 *
 * Returns: (transfer none) (nullable): a node
 */
const CraftResearchNode *
craft_research_table_get(
	CraftResearchTable *self,
	guint               index
){
	g_return_val_if_fail(CRAFT_IS_RESEARCH_TABLE(self), NULL);
	return (index < self->nodes->len) ? g_ptr_array_index(self->nodes, index) : NULL;
}

/**
 * craft_research_table_lookup:
 * @self: a tree
 * @id: (nullable): a node's id
 *
 * Returns: (transfer none) (nullable): that node
 */
const CraftResearchNode *
craft_research_table_lookup(
	CraftResearchTable *self,
	const gchar        *id
){
	g_return_val_if_fail(CRAFT_IS_RESEARCH_TABLE(self), NULL);
	return (id != NULL) ? g_hash_table_lookup(self->by_id, id) : NULL;
}

/**
 * craft_research_table_unlocked_by:
 * @self: a tree
 * @item: an item id
 *
 * Returns: (transfer none) (nullable): the node that unlocks it (%NULL:
 *   free from the start)
 */
const CraftResearchNode *
craft_research_table_unlocked_by(
	CraftResearchTable *self,
	guint16             item
){
	g_return_val_if_fail(CRAFT_IS_RESEARCH_TABLE(self), NULL);
	return g_hash_table_lookup(self->by_item, GUINT_TO_POINTER((guint)item));
}

/**
 * craft_research_table_get_n_eras:
 * @self: a tree
 *
 * Returns: how many eras it has
 */
guint
craft_research_table_get_n_eras(
	CraftResearchTable *self
){
	g_return_val_if_fail(CRAFT_IS_RESEARCH_TABLE(self), 0);
	return self->eras->len;
}

/**
 * craft_research_table_get_era:
 * @self: a tree
 * @era: an era's index
 *
 * Returns: (transfer none) (nullable): its name
 */
const gchar *
craft_research_table_get_era(
	CraftResearchTable *self,
	guint               era
){
	g_return_val_if_fail(CRAFT_IS_RESEARCH_TABLE(self), NULL);
	return (era < self->eras->len) ? g_ptr_array_index(self->eras, era) : NULL;
}

/**
 * craft_research_sample_takes:
 * @sample: something a node asks for
 * @item: an item
 *
 * Returns: whether @item will do for it: it is it, or one of its tag's
 */
gboolean
craft_research_sample_takes(
	const CraftResearchSample *sample,
	guint16                    item
){
	guint i;

	for (i = 0; sample->any != NULL && i < sample->any->len; i++)
		if (g_array_index(sample->any, guint16, i) == item)
			return TRUE;
	return sample->item == item;
}

/**
 * craft_research_node_available:
 * @node: a node
 * @done: (array): researched flags, one per node
 *
 * Returns: whether every node it requires is researched (and it is not)
 */
gboolean
craft_research_node_available(
	const CraftResearchNode *node,
	const guint8            *done
){
	guint i;

	g_return_val_if_fail(node != NULL && done != NULL, FALSE);
	if (done[node->index])
		return FALSE;
	for (i = 0; i < node->requires->len; i++)
		if (!done[g_array_index(node->requires, guint, i)])
			return FALSE;
	return TRUE;
}
