/* craft-link-table.c - lines through the sky and between worlds (0.90)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * data/links.yaml: which worlds a device joins, how long a message takes
 * there, how much the line carries, and what has to be in orbit for it.
 * Pure: whether a line is up is worked out from the day and what orbits.
 */
#include "librecraft.h"

#include <math.h>
#include <yaml-glib.h>

struct _CraftLinkTable
{
	GObject    parent_instance;

	GPtrArray *links;    /* (element-type CraftLinkSpec) (owned) */
};

G_DEFINE_FINAL_TYPE(CraftLinkTable, craft_link_table, G_TYPE_OBJECT)

static void
link_free(
	gpointer data
){
	CraftLinkSpec *l = data;

	g_free(l->name);
	g_free(l);
}

static void
craft_link_table_finalize(
	GObject *object
){
	g_ptr_array_unref(CRAFT_LINK_TABLE(object)->links);
	G_OBJECT_CLASS(craft_link_table_parent_class)->finalize(object);
}

static void
craft_link_table_class_init(
	CraftLinkTableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_link_table_finalize;
}

static void
craft_link_table_init(
	CraftLinkTable *self
){
	self->links = g_ptr_array_new_with_free_func(link_free);
}

static gdouble
number_of(
	YamlMapping *m,
	const gchar *key
){
	gdouble d = yaml_mapping_has_member(m, key) ? yaml_mapping_get_double_member(m, key) : 0.0;

	return isfinite(d) ? CLAMP(d, 0.0, 1000000.0) : 0.0;
}

/* a world by its name, or -1 */
static gint
world_of(
	const gchar *name
){
	gint d;

	for (d = CRAFT_DIMENSION_OVERWORLD; d <= CRAFT_DIMENSION_TRANSIT; d++)
		if (g_strcmp0(craft_dimension_to_string((CraftDimension)d), name) == 0)
			return d;
	return -1;
}

/**
 * craft_link_table_load:
 * @data_dir: the data directory
 * @error: return location for a #GError
 *
 * Reads links.yaml.
 *
 * Returns: (transfer full) (nullable): the lines
 */
CraftLinkTable *
craft_link_table_load(
	const gchar  *data_dir,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(data_dir, "links.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(CraftLinkTable) self = g_object_new(CRAFT_TYPE_LINK_TABLE, NULL);
	YamlNode *root;
	YamlSequence *list = NULL;
	guint i;
	guint k;

	if (!yaml_parser_load_from_file(parser, path, error))
		return NULL;
	root = yaml_parser_get_root(parser);
	if (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
		list = yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "links");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		YamlSequence *worlds = (m != NULL) ? yaml_mapping_get_sequence_member(m, "worlds") : NULL;
		YamlMapping *sun = (m != NULL && yaml_mapping_has_member(m, "blocked")) ? yaml_mapping_get_mapping_member(m, "blocked") : NULL;
		const gchar *kind = (m != NULL && yaml_mapping_has_member(m, "kind")) ? yaml_mapping_get_string_member(m, "kind") : NULL;
		const gchar *name = (m != NULL && yaml_mapping_has_member(m, "name")) ? yaml_mapping_get_string_member(m, "name") : NULL;
		CraftLinkSpec *l;
		gboolean ok = name != NULL && worlds != NULL && (g_strcmp0(kind, "uplink") == 0 || g_strcmp0(kind, "dish") == 0) &&
		              self->links->len < CRAFT_LINKS_MAX;

		l = g_new0(CraftLinkSpec, 1);
		l->name = g_strdup(name);
		g_ptr_array_add(self->links, l);
		for (k = 0; ok && k < yaml_sequence_get_length(worlds); k++)
		{
			gint d = world_of(yaml_sequence_get_string_element(worlds, k));

			ok = d >= 0;
			l->worlds |= ok ? 1u << d : 0u;
		}
		if (ok)
		{
			l->dish = g_strcmp0(kind, "dish") == 0;
			l->ms = number_of(m, "ms");
			l->mbit = number_of(m, "mbit");
			l->satellites = (guint)number_of(m, "satellites");
			l->relays = (guint)number_of(m, "relays");
			l->share = number_of(m, "share");
			l->every = (sun != NULL) ? (guint)number_of(sun, "every") : 0;
			l->lasts = (sun != NULL) ? (guint)number_of(sun, "for") : 0;
			l->around = (sun != NULL) ? (guint)number_of(sun, "around") : 0;
		}
		if (!ok || l->worlds == 0 || l->mbit < 1.0 || (l->every != 0 && l->lasts >= l->every))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY,
			            "%s: line %u needs a name, kind (uplink or dish), worlds that exist and mbit, and the sun gone longer than it is in the way", path, i + 1);
			return NULL;
		}
	}
	return g_steal_pointer(&self);
}

/**
 * craft_link_table_get_count:
 * @self: the table
 *
 * Returns: how many lines
 */
guint
craft_link_table_get_count(
	CraftLinkTable *self
){
	g_return_val_if_fail(CRAFT_IS_LINK_TABLE(self), 0);
	return self->links->len;
}

/**
 * craft_link_table_get: (skip)
 * @self: the table
 * @index: which
 *
 * Returns: (nullable): the line
 */
const CraftLinkSpec *
craft_link_table_get(
	CraftLinkTable *self,
	guint           index
){
	g_return_val_if_fail(CRAFT_IS_LINK_TABLE(self), NULL);
	return (index < self->links->len) ? g_ptr_array_index(self->links, index) : NULL;
}

/**
 * craft_link_spec_speed: (skip)
 * @link: a line
 * @satellites: satellites in orbit
 * @relays: relay satellites in orbit
 * @day: the game day
 * @why: (out) (optional) (transfer none): what is missing when it is down
 *
 * Returns: the megabits a second it carries now, 0 when it is down
 */
gdouble
craft_link_spec_speed(
	const CraftLinkSpec  *link,
	guint                 satellites,
	guint                 relays,
	guint64               day,
	const gchar         **why
){
	const gchar *reason = NULL;

	g_return_val_if_fail(link != NULL, 0.0);
	if (satellites < link->satellites)
		reason = "it needs a satellite in orbit";
	else if (relays < link->relays)
		reason = "it needs a relay satellite";
	else if (link->every > 0 && relays < link->around && day % link->every >= link->every - link->lasts)
		reason = "the sun is in the way; another relay satellite would go around it";
	if (why != NULL)
		*why = reason;
	/* (at most eight times what it has with one: a dish is a dish) */
	return (reason != NULL) ? 0.0 : MIN(link->mbit + link->share * (relays - MIN(relays, link->relays)), link->mbit * 8.0);
}
