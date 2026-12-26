/* craft-material.c - how blocks break, what they drop and how they resist blasts
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Rules come from data/materials.yaml by block name.  Breaking time
 * follows the familiar model:
 *
 *   needs a tool the player lacks:   hardness x 5, drops nothing
 *   the right tool of enough tier:   hardness x 1.5 / tool speed
 *   anything else:                   hardness x 1.5
 *
 * (hardness is "seconds by hand" for blocks that need no tool, which is
 * the x 1.5 case with speed 1, so the file reads naturally.)
 */

#include "librecraft.h"

#include <yaml-glib.h>

struct _CraftMaterialTable
{
	GObject        parent_instance;

	CraftMaterial *materials;   /* index = block id */
	guint          count;
	CraftMaterial  fallback;
};

G_DEFINE_FINAL_TYPE(CraftMaterialTable, craft_material_table, G_TYPE_OBJECT)

static void
craft_material_table_finalize(
	GObject *object
){
	CraftMaterialTable *self = CRAFT_MATERIAL_TABLE(object);
	guint i;

	for (i = 0; i < self->count; i++)
	{
		if (self->materials[i].drops != NULL)
			g_array_unref(self->materials[i].drops);
	}
	g_free(self->materials);
	G_OBJECT_CLASS(craft_material_table_parent_class)->finalize(object);
}

static void
craft_material_table_class_init(
	CraftMaterialTableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_material_table_finalize;
}

static void
craft_material_table_init(
	CraftMaterialTable *self
){
	self->fallback.hardness = 1.0;
	self->fallback.resistance = 0.5;
}

static CraftToolType
tool_from_name(
	const gchar *name
){
	if (g_strcmp0(name, "pickaxe") == 0)
		return CRAFT_TOOL_PICKAXE;
	if (g_strcmp0(name, "axe") == 0)
		return CRAFT_TOOL_AXE;
	if (g_strcmp0(name, "shovel") == 0)
		return CRAFT_TOOL_SHOVEL;
	return CRAFT_TOOL_NONE;
}

/*
 * parse_material:
 *
 * One entry of the file into @mat.  Unknown drop items are errors: a typo
 * would otherwise silently make a block drop nothing.
 */
static gboolean
parse_material(
	CraftItemRegistry  *items,
	const gchar        *block_name,
	YamlMapping        *m,
	CraftMaterial      *mat,
	GError            **error
){
	if (yaml_mapping_has_member(m, "hardness"))
		mat->hardness = yaml_mapping_get_double_member(m, "hardness");
	if (yaml_mapping_has_member(m, "tool"))
		mat->tool = tool_from_name(yaml_mapping_get_string_member(m, "tool"));
	if (yaml_mapping_has_member(m, "tier"))
		mat->tier = (guint)CLAMP(yaml_mapping_get_int_member(m, "tier"), 0, 10);
	if (yaml_mapping_has_member(m, "resistance"))
		mat->resistance = yaml_mapping_get_double_member(m, "resistance");
	if (yaml_mapping_has_member(m, "falls"))
		mat->falls = yaml_mapping_get_boolean_member(m, "falls");
	if (yaml_mapping_has_member(m, "drops"))
	{
		YamlNode *d = yaml_mapping_get_member(m, "drops");

		if (yaml_node_get_node_type(d) == YAML_NODE_SCALAR)
		{
			mat->drops_nothing = (g_strcmp0(yaml_node_get_scalar(d), "none") == 0);
		}
		else if (yaml_node_get_node_type(d) == YAML_NODE_SEQUENCE)
		{
			YamlSequence *seq = yaml_node_get_sequence(d);
			guint i;

			mat->drops = g_array_new(FALSE, TRUE, sizeof(CraftDrop));
			for (i = 0; i < yaml_sequence_get_length(seq); i++)
			{
				YamlMapping *dm = yaml_sequence_get_mapping_element(seq, i);
				CraftDrop drop;
				const gchar *item = (dm != NULL && yaml_mapping_has_member(dm, "item"))
				                    ? yaml_mapping_get_string_member(dm, "item") : NULL;

				drop.item = craft_item_registry_lookup(items, item);
				if (drop.item == CRAFT_ITEM_NONE)
				{
					g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s drops unknown item \"%s\"",
					            block_name, item != NULL ? item : "");
					return FALSE;
				}
				drop.count = (guint16)(yaml_mapping_has_member(dm, "count")
				                       ? CLAMP(yaml_mapping_get_int_member(dm, "count"), 1, 64) : 1);
				drop.chance = yaml_mapping_has_member(dm, "chance") ? yaml_mapping_get_double_member(dm, "chance") : 1.0;
				g_array_append_val(mat->drops, drop);
			}
		}
	}
	return TRUE;
}

/**
 * craft_material_table_load:
 * @blocks: the block registry
 * @items: the item registry (drops)
 * @data_dir: (nullable): the data directory, or %NULL for the default
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the table
 */
CraftMaterialTable *
craft_material_table_load(
	LrgVoxelBlockRegistry  *blocks,
	CraftItemRegistry      *items,
	const gchar            *data_dir,
	GError                **error
){
	g_autoptr(CraftMaterialTable) self = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *mats;
	guint i;

	self = g_object_new(CRAFT_TYPE_MATERIAL_TABLE, NULL);
	self->count = lrg_voxel_block_registry_get_count(blocks);
	self->materials = g_new0(CraftMaterial, self->count);
	for (i = 0; i < self->count; i++)
		self->materials[i] = self->fallback;

	path = g_build_filename(data_dir != NULL ? data_dir : craft_get_data_dir(), "materials.yaml", NULL);
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING ||
	    (mats = yaml_mapping_get_mapping_member(yaml_node_get_mapping(root), "materials")) == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: expected a `materials:` mapping", path);
		return NULL;
	}
	for (i = 0; i < yaml_mapping_get_size(mats); i++)
	{
		const gchar *name = yaml_mapping_get_key(mats, i);
		YamlNode *v = yaml_mapping_get_value(mats, i);
		guint16 block = lrg_voxel_block_registry_lookup(blocks, name);

		if (block == LRG_VOXEL_AIR)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: no block named \"%s\"", path, name);
			return NULL;
		}
		if (yaml_node_get_node_type(v) != YAML_NODE_MAPPING ||
		    !parse_material(items, name, yaml_node_get_mapping(v), &self->materials[block], error))
		{
			if (error != NULL && *error == NULL)
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s must be a mapping", path, name);
			return NULL;
		}
	}
	return g_steal_pointer(&self);
}

/**
 * craft_material_table_get:
 * @self: a table
 * @block: a block id
 *
 * Returns: (transfer none): the block's rules
 */
const CraftMaterial *
craft_material_table_get(
	CraftMaterialTable *self,
	guint16             block
){
	g_return_val_if_fail(CRAFT_IS_MATERIAL_TABLE(self), NULL);
	if (block >= self->count)
		return &self->fallback;
	return &self->materials[block];
}

/*
 * tool_suits:
 *
 * The held item is the block's tool, of at least the needed tier.
 */
static gboolean
tool_suits(
	const CraftMaterial *mat,
	const CraftItemDef  *tool
){
	return tool != NULL && mat->tool != CRAFT_TOOL_NONE && tool->tool == mat->tool && tool->tier >= MAX(mat->tier, 1);
}

/**
 * craft_material_table_harvests:
 * @self: a table
 * @block: a block id
 * @tool: (nullable): the held item
 *
 * Returns: whether breaking @block with @tool yields drops
 */
gboolean
craft_material_table_harvests(
	CraftMaterialTable  *self,
	guint16              block,
	const CraftItemDef  *tool
){
	const CraftMaterial *mat = craft_material_table_get(self, block);

	if (mat->tier == 0)
		return TRUE;
	return tool_suits(mat, tool);
}

/**
 * craft_material_table_needs:
 * @self: a table
 * @block: a block id
 * @items: the items
 *
 * The least tool a block gives anything to (0.97): what a player with a
 * lesser one, or none, is told.
 *
 * Returns: (transfer none) (nullable): it, %NULL when the hand will do or
 *   nothing does
 */
const CraftItemDef *
craft_material_table_needs(
	CraftMaterialTable *self,
	guint16             block,
	CraftItemRegistry  *items
){
	const CraftMaterial *mat = craft_material_table_get(self, block);
	const CraftItemDef *least = NULL;
	guint i;

	if (mat->tier == 0 || mat->drops_nothing || mat->hardness < 0.0)
		return NULL;
	for (i = 1; i < craft_item_registry_get_count(items); i++)
	{
		const CraftItemDef *def = craft_item_registry_get(items, (guint16)i);

		if (def != NULL && tool_suits(mat, def) && (least == NULL || def->tier < least->tier))
			least = def;
	}
	return least;
}

/**
 * craft_material_table_break_time:
 * @self: a table
 * @block: a block id
 * @tool: (nullable): the held item
 *
 * Returns: seconds to break @block in survival; negative when it cannot
 *   be broken
 */
gdouble
craft_material_table_break_time(
	CraftMaterialTable  *self,
	guint16              block,
	const CraftItemDef  *tool
){
	const CraftMaterial *mat = craft_material_table_get(self, block);

	if (mat->hardness < 0.0)
		return -1.0;
	if (mat->hardness == 0.0)
		return 0.0;
	if (!craft_material_table_harvests(self, block, tool))
		return mat->hardness * 5.0;
	if (tool != NULL && tool->tool == mat->tool && mat->tool != CRAFT_TOOL_NONE)
		return mat->hardness * 1.5 / MAX(tool->speed, 0.1);
	/* no tool needed: hardness is already seconds by hand */
	return (mat->tool == CRAFT_TOOL_NONE || mat->tier == 0) ? mat->hardness : mat->hardness * 1.5;
}

/**
 * craft_material_table_roll_drops:
 * @self: a table
 * @block: the broken block
 * @tool: (nullable): what broke it
 * @seed: randomness for chance drops (callers pass a per-break value)
 *
 * Returns: (transfer full) (element-type CraftItemStack): what falls out
 */
GArray *
craft_material_table_roll_drops(
	CraftMaterialTable  *self,
	guint16              block,
	const CraftItemDef  *tool,
	guint32              seed
){
	const CraftMaterial *mat = craft_material_table_get(self, block);
	GArray *out = g_array_new(FALSE, TRUE, sizeof(CraftItemStack));
	g_autoptr(GRand) rand = g_rand_new_with_seed(seed);
	guint i;

	if (mat->drops_nothing || !craft_material_table_harvests(self, block, tool))
		return out;
	if (mat->drops == NULL)
	{
		CraftItemStack s = { block, 1, 0, 0 };

		g_array_append_val(out, s);
		return out;
	}
	for (i = 0; i < mat->drops->len; i++)
	{
		CraftDrop *d = &g_array_index(mat->drops, CraftDrop, i);

		if (d->chance >= 1.0 || g_rand_double(rand) < d->chance)
		{
			CraftItemStack s = { d->item, d->count, 0, 0 };

			g_array_append_val(out, s);
		}
	}
	return out;
}
