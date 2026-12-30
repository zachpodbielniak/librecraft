/* craft-item.c - items, stacks and the item registry
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Item ids: 0 is "no item"; ids 1..N are the blocks in block-id order
 * (so a block item's id equals its block id), then the entries of
 * data/items.yaml.  Saves store item *names*; the network uses ids, with
 * the names sent at login and checked by the client.
 */

#include <math.h>

#include "librecraft.h"

#include <yaml-glib.h>
#include <string.h>

G_DEFINE_ENUM_TYPE(CraftItemKind, craft_item_kind,
	G_DEFINE_ENUM_VALUE(CRAFT_ITEM_KIND_BLOCK, "block"),
	G_DEFINE_ENUM_VALUE(CRAFT_ITEM_KIND_MATERIAL, "material"),
	G_DEFINE_ENUM_VALUE(CRAFT_ITEM_KIND_TOOL, "tool"),
	G_DEFINE_ENUM_VALUE(CRAFT_ITEM_KIND_FOOD, "food"))

G_DEFINE_ENUM_TYPE(CraftToolType, craft_tool_type,
	G_DEFINE_ENUM_VALUE(CRAFT_TOOL_NONE, "none"),
	G_DEFINE_ENUM_VALUE(CRAFT_TOOL_PICKAXE, "pickaxe"),
	G_DEFINE_ENUM_VALUE(CRAFT_TOOL_AXE, "axe"),
	G_DEFINE_ENUM_VALUE(CRAFT_TOOL_SHOVEL, "shovel"),
	G_DEFINE_ENUM_VALUE(CRAFT_TOOL_SWORD, "sword"),
	G_DEFINE_ENUM_VALUE(CRAFT_TOOL_HOE, "hoe"))

/* ── CraftItemDef ────────────────────────────────────────────────────── */

G_DEFINE_BOXED_TYPE(CraftItemDef, craft_item_def, craft_item_def_ref, craft_item_def_unref)

/**
 * craft_item_def_ref:
 * @def: a definition
 *
 * Returns: (transfer full): @def
 */
CraftItemDef *
craft_item_def_ref(
	CraftItemDef *def
){
	g_return_val_if_fail(def != NULL, NULL);
	g_atomic_int_inc(&def->ref_count);
	return def;
}

/**
 * craft_item_def_unref:
 * @def: (nullable): a definition
 */
void
craft_item_def_unref(
	CraftItemDef *def
){
	if (def == NULL || !g_atomic_int_dec_and_test(&def->ref_count))
		return;
	g_free(def->name);
	g_free(def);
}

/* ── CraftItemStack ──────────────────────────────────────────────────── */

G_DEFINE_BOXED_TYPE(CraftItemStack, craft_item_stack, craft_item_stack_copy, craft_item_stack_free)

/**
 * craft_item_stack_copy:
 * @stack: a stack
 *
 * Returns: (transfer full): a copy
 */
CraftItemStack *
craft_item_stack_copy(
	const CraftItemStack *stack
){
	g_return_val_if_fail(stack != NULL, NULL);
	return g_memdup2(stack, sizeof(CraftItemStack));
}

/**
 * craft_item_stack_free:
 * @stack: (nullable): a stack
 */
void
craft_item_stack_free(
	CraftItemStack *stack
){
	g_free(stack);
}

/**
 * craft_item_stack_is_empty:
 * @stack: a stack
 *
 * Returns: %TRUE for an empty slot
 */
gboolean
craft_item_stack_is_empty(
	const CraftItemStack *stack
){
	return stack == NULL || stack->item == CRAFT_ITEM_NONE || stack->count == 0;
}

/**
 * craft_item_stack_clear:
 * @stack: a stack to empty
 */
void
craft_item_stack_clear(
	CraftItemStack *stack
){
	g_return_if_fail(stack != NULL);
	stack->item = CRAFT_ITEM_NONE;
	stack->count = 0;
	stack->damage = 0;
	stack->data = 0;
}

/**
 * craft_item_stack_can_merge:
 * @a: a stack
 * @b: another stack
 *
 * Whether @a and @b are the same kind of thing and so may share a slot:
 * the same item, the same wear and the same data (two floppy disks with
 * different ids never stack).  Counts are not compared.
 *
 * Returns: %TRUE when they may merge
 */
gboolean
craft_item_stack_can_merge(
	const CraftItemStack *a,
	const CraftItemStack *b
){
	g_return_val_if_fail(a != NULL && b != NULL, FALSE);
	return a->item == b->item && a->damage == b->damage && a->data == b->data;
}

/**
 * craft_item_stack_to_variant:
 * @stack: a stack
 *
 * Returns: (transfer floating): @stack as %CRAFT_ITEM_STACK_VARIANT
 */
GVariant *
craft_item_stack_to_variant(
	const CraftItemStack *stack
){
	g_return_val_if_fail(stack != NULL, NULL);
	return g_variant_new(CRAFT_ITEM_STACK_VARIANT, stack->item, stack->count, stack->damage, stack->data);
}

/**
 * craft_item_stack_from_variant:
 * @variant: a `(qqqu)`, or an older `(qqq)` (data 0)
 * @out: (out caller-allocates): the stack
 *
 * Returns: %FALSE (and an empty @out) for any other type
 */
gboolean
craft_item_stack_from_variant(
	GVariant       *variant,
	CraftItemStack *out
){
	g_return_val_if_fail(out != NULL, FALSE);
	memset(out, 0, sizeof(*out));
	if (variant == NULL)
		return FALSE;
	if (g_variant_is_of_type(variant, G_VARIANT_TYPE(CRAFT_ITEM_STACK_VARIANT)))
	{
		g_variant_get(variant, CRAFT_ITEM_STACK_VARIANT, &out->item, &out->count, &out->damage, &out->data);
		return TRUE;
	}
	if (g_variant_is_of_type(variant, G_VARIANT_TYPE("(qqq)")))
	{
		g_variant_get(variant, "(qqq)", &out->item, &out->count, &out->damage);
		return TRUE;
	}
	return FALSE;
}

/**
 * craft_item_stacks_normalise:
 * @variant: (nullable): an `a(qqqu)`, or an older `a(qqq)`
 *
 * Saves from world format 16 and before hold stacks without data; this
 * turns either into the current %CRAFT_ITEM_STACKS_VARIANT so callers
 * read one type.
 *
 * Returns: (transfer full) (nullable): an `a(qqqu)`, or %NULL when
 *   @variant is %NULL or of another type
 */
GVariant *
craft_item_stacks_normalise(
	GVariant *variant
){
	GVariantBuilder b;
	GVariantIter iter;
	guint16 item;
	guint16 count;
	guint16 damage;

	if (variant == NULL)
		return NULL;
	if (g_variant_is_of_type(variant, G_VARIANT_TYPE(CRAFT_ITEM_STACKS_VARIANT)))
		return g_variant_ref_sink(variant);
	if (!g_variant_is_of_type(variant, G_VARIANT_TYPE("a(qqq)")))
		return NULL;
	g_variant_builder_init(&b, G_VARIANT_TYPE(CRAFT_ITEM_STACKS_VARIANT));
	g_variant_iter_init(&iter, variant);
	while (g_variant_iter_next(&iter, "(qqq)", &item, &count, &damage))
		g_variant_builder_add(&b, CRAFT_ITEM_STACK_VARIANT, item, count, damage, (guint32)0);
	return g_variant_ref_sink(g_variant_builder_end(&b));
}

/**
 * craft_item_stacks_lookup:
 * @dict: an `a{sv}`
 * @key: the key holding stacks
 *
 * Looks up stacks saved under @key in either the current or the older
 * type (see craft_item_stacks_normalise()).
 *
 * Returns: (transfer full) (nullable): an `a(qqqu)`, or %NULL
 */
GVariant *
craft_item_stacks_lookup(
	GVariant    *dict,
	const gchar *key
){
	g_autoptr(GVariant) v = NULL;

	g_return_val_if_fail(dict != NULL && key != NULL, NULL);
	v = g_variant_lookup_value(dict, key, NULL);
	return craft_item_stacks_normalise(v);
}

/* ── CraftItemRegistry ───────────────────────────────────────────────── */

struct _CraftItemRegistry
{
	GObject     parent_instance;

	GPtrArray  *defs;     /* (element-type CraftItemDef) index = id; [0] is NULL */
	GHashTable *by_name;  /* name → id */
};

G_DEFINE_FINAL_TYPE(CraftItemRegistry, craft_item_registry, G_TYPE_OBJECT)

static void
craft_item_registry_finalize(
	GObject *object
){
	CraftItemRegistry *self = CRAFT_ITEM_REGISTRY(object);

	g_ptr_array_unref(self->defs);
	g_hash_table_unref(self->by_name);
	G_OBJECT_CLASS(craft_item_registry_parent_class)->finalize(object);
}

static void
craft_item_registry_class_init(
	CraftItemRegistryClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_item_registry_finalize;
}

static void
craft_item_registry_init(
	CraftItemRegistry *self
){
	self->defs = g_ptr_array_new_with_free_func((GDestroyNotify)craft_item_def_unref);
	g_ptr_array_add(self->defs, NULL);
	self->by_name = g_hash_table_new(g_str_hash, g_str_equal);
}

static CraftItemDef *
add_def(
	CraftItemRegistry *self,
	const gchar       *name
){
	CraftItemDef *def = g_new0(CraftItemDef, 1);

	def->ref_count = 1;
	def->id = (guint16)self->defs->len;
	def->name = g_strdup(name);
	def->max_stack = 64;
	def->damage = 1.0;
	def->color[0] = def->color[1] = def->color[2] = 200;
	def->color[3] = 255;
	def->icon = -1;
	g_ptr_array_add(self->defs, def);
	g_hash_table_insert(self->by_name, def->name, GUINT_TO_POINTER(def->id));
	return def;
}

/* `glow:` and `beam:` (0.95): the light an item gives in either hand */
static void
held_light(
	YamlMapping  *m,
	CraftItemDef *def
){
	if (yaml_mapping_has_member(m, "glow"))
		def->glow = (guint)CLAMP(yaml_mapping_get_int_member(m, "glow"), 0, 15);
	if (yaml_mapping_has_member(m, "beam"))
		def->beam = (guint)CLAMP(yaml_mapping_get_int_member(m, "beam"), 0, 64);
}

/*
 * parse_color:
 *
 * "#rrggbb" or "#rrggbbaa" into @out; anything else leaves it.
 */
static void
parse_color(
	const gchar *text,
	guint8      *out
){
	guint len;
	guint i;

	if (text == NULL || text[0] != '#')
		return;
	len = (guint)strlen(text + 1);
	if (len != 6 && len != 8)
		return;
	for (i = 0; i < len / 2; i++)
	{
		gint hi = g_ascii_xdigit_value(text[1 + 2 * i]);
		gint lo = g_ascii_xdigit_value(text[2 + 2 * i]);

		if (hi < 0 || lo < 0)
			return;
		out[i] = (guint8)(hi * 16 + lo);
	}
}

static const gchar *
str_member(
	YamlMapping *m,
	const gchar *key
){
	return yaml_mapping_has_member(m, key) ? yaml_mapping_get_string_member(m, key) : NULL;
}

/*
 * load_items:
 *
 * Reads data/items.yaml into definitions after the block items.
 */
static gboolean
load_items(
	CraftItemRegistry  *self,
	const gchar        *path,
	GError            **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlSequence *list;
	guint i;

	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING ||
	    !yaml_mapping_has_member(yaml_node_get_mapping(root), "items"))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: expected an `items:` list", path);
		return FALSE;
	}
	list = yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "items");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		const gchar *name = (m != NULL) ? str_member(m, "name") : NULL;
		const gchar *kind;
		const gchar *tool;
		CraftItemDef *def;

		if (name == NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: item %u has no name", path, i + 1);
			return FALSE;
		}
		/* `block-item: true` (0.33) refines the item of a block of that name
		 * (its stack, durability, icon) instead of adding one: a work light
		 * carries its charge as its durability */
		if (g_strcmp0(str_member(m, "block-item"), "true") == 0)
		{
			def = g_hash_table_contains(self->by_name, name)
			      ? g_ptr_array_index(self->defs, GPOINTER_TO_UINT(g_hash_table_lookup(self->by_name, name))) : NULL;
			if (def == NULL || def->block == LRG_VOXEL_AIR)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: \"%s\" is marked block-item but is no block",
				            path, name);
				return FALSE;
			}
			if (yaml_mapping_has_member(m, "stack"))
				def->max_stack = (guint)CLAMP(yaml_mapping_get_int_member(m, "stack"), 1, 64);
			if (yaml_mapping_has_member(m, "durability"))
				def->durability = (guint)CLAMP(yaml_mapping_get_int_member(m, "durability"), 0, 65535);
			if (yaml_mapping_has_member(m, "icon"))
				def->icon = (gint)CLAMP(yaml_mapping_get_int_member(m, "icon"), -1, 4095);
			held_light(m, def);
			continue;
		}
		if (g_hash_table_contains(self->by_name, name))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: \"%s\" is defined twice", path, name);
			return FALSE;
		}
		def = add_def(self, name);
		kind = str_member(m, "kind");
		def->kind = (g_strcmp0(kind, "tool") == 0) ? CRAFT_ITEM_KIND_TOOL :
		            (g_strcmp0(kind, "food") == 0) ? CRAFT_ITEM_KIND_FOOD : CRAFT_ITEM_KIND_MATERIAL;
		tool = str_member(m, "tool");
		def->tool = (g_strcmp0(tool, "pickaxe") == 0) ? CRAFT_TOOL_PICKAXE :
		            (g_strcmp0(tool, "axe") == 0) ? CRAFT_TOOL_AXE :
		            (g_strcmp0(tool, "shovel") == 0) ? CRAFT_TOOL_SHOVEL :
		            (g_strcmp0(tool, "sword") == 0) ? CRAFT_TOOL_SWORD :
		            (g_strcmp0(tool, "hoe") == 0) ? CRAFT_TOOL_HOE : CRAFT_TOOL_NONE;
		if (def->kind == CRAFT_ITEM_KIND_TOOL)
			def->max_stack = 1;
		if (yaml_mapping_has_member(m, "stack"))
			def->max_stack = (guint)CLAMP(yaml_mapping_get_int_member(m, "stack"), 1, 64);
		if (yaml_mapping_has_member(m, "tier"))
			def->tier = (guint)CLAMP(yaml_mapping_get_int_member(m, "tier"), 0, 10);
		def->speed = yaml_mapping_has_member(m, "speed") ? yaml_mapping_get_double_member(m, "speed") : 1.0;
		if (yaml_mapping_has_member(m, "durability"))
			def->durability = (guint)CLAMP(yaml_mapping_get_int_member(m, "durability"), 0, 65535);
		if (yaml_mapping_has_member(m, "damage"))
			def->damage = yaml_mapping_get_double_member(m, "damage");
		if (yaml_mapping_has_member(m, "food"))
			def->food = (guint)CLAMP(yaml_mapping_get_int_member(m, "food"), 0, 20);
		/* saturation (0.42): half its food unless it says; at most 20 */
		def->saturation = yaml_mapping_has_member(m, "saturation")
		                  ? yaml_mapping_get_double_member(m, "saturation") : def->food / 2.0;
		if (!isfinite(def->saturation))
			def->saturation = 0.0;
		def->saturation = CLAMP(def->saturation, 0.0, 20.0);
		/* heal (0.56): medicine; a use restores this much health (at most 20) */
		if (yaml_mapping_has_member(m, "heal"))
			def->heal = yaml_mapping_get_double_member(m, "heal");
		if (!isfinite(def->heal))
			def->heal = 0.0;
		def->heal = CLAMP(def->heal, 0.0, 20.0);
		held_light(m, def);
		parse_color(str_member(m, "color"), def->color);
		/* icons are cosmetic: an out-of-range index just draws the colour */
		if (yaml_mapping_has_member(m, "icon"))
			def->icon = (gint)CLAMP(yaml_mapping_get_int_member(m, "icon"), -1, 4095);
	}
	return TRUE;
}

/**
 * craft_item_registry_load:
 * @blocks: the block registry (each block becomes an item)
 * @data_dir: (nullable): the data directory, or %NULL for craft_get_data_dir()
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the registry
 */
CraftItemRegistry *
craft_item_registry_load(
	LrgVoxelBlockRegistry  *blocks,
	const gchar            *data_dir,
	GError                **error
){
	g_autoptr(CraftItemRegistry) self = NULL;
	g_autofree gchar *path = NULL;
	guint n;
	guint id;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(blocks), NULL);

	self = g_object_new(CRAFT_TYPE_ITEM_REGISTRY, NULL);
	n = lrg_voxel_block_registry_get_count(blocks);
	for (id = 1; id < n; id++)
	{
		CraftItemDef *def = add_def(self, lrg_voxel_block_registry_get_name(blocks, (guint16)id));

		def->kind = CRAFT_ITEM_KIND_BLOCK;
		def->block = (guint16)id;
		/* (0.95) what shines as it is set down shines in the hand: a torch, a
		 * lantern; a lamp that needs power or a furnace that needs fire do not */
		def->glow = lrg_voxel_block_registry_emission_of(blocks, (guint16)id, 0);
		lrg_voxel_block_registry_get_color(blocks, (guint16)id, def->color);
		def->color[3] = 255;
	}
	path = g_build_filename(data_dir != NULL ? data_dir : craft_get_data_dir(), "items.yaml", NULL);
	if (!load_items(self, path, error))
		return NULL;
	return g_steal_pointer(&self);
}

/**
 * craft_item_registry_get_count:
 * @self: a registry
 *
 * Returns: the number of ids, 0 (no item) included
 */
guint
craft_item_registry_get_count(
	CraftItemRegistry *self
){
	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(self), 0);
	return self->defs->len;
}

/**
 * craft_item_registry_get:
 * @self: a registry
 * @id: an item id
 *
 * Returns: (transfer none) (nullable): the definition, %NULL for 0 or an
 *   unknown id
 */
const CraftItemDef *
craft_item_registry_get(
	CraftItemRegistry *self,
	guint16            id
){
	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(self), NULL);
	if (id == CRAFT_ITEM_NONE || id >= self->defs->len)
		return NULL;
	return g_ptr_array_index(self->defs, id);
}

/**
 * craft_item_registry_lookup:
 * @self: a registry
 * @name: an item name
 *
 * Returns: its id, or %CRAFT_ITEM_NONE
 */
guint16
craft_item_registry_lookup(
	CraftItemRegistry *self,
	const gchar       *name
){
	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(self), CRAFT_ITEM_NONE);
	if (name == NULL)
		return CRAFT_ITEM_NONE;
	return (guint16)GPOINTER_TO_UINT(g_hash_table_lookup(self->by_name, name));
}

/**
 * craft_item_registry_cooked:
 * @self: a registry
 * @raw: (nullable): an item
 *
 * What a piece of raw food becomes over a fire: raw_NAME and cooked_NAME, by
 * their names, so that a mod's meat is known as well.
 *
 * Returns: (transfer none) (nullable): the cooked one, when it feeds better;
 *   %NULL for anything else
 */
const CraftItemDef *
craft_item_registry_cooked(
	CraftItemRegistry  *self,
	const CraftItemDef *raw
){
	g_autofree gchar *name = NULL;
	const CraftItemDef *done;

	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(self), NULL);
	if (raw == NULL || raw->food <= 0 || !g_str_has_prefix(raw->name, "raw_"))
		return NULL;
	name = g_strconcat("cooked_", raw->name + strlen("raw_"), NULL);
	done = craft_item_registry_get(self, craft_item_registry_lookup(self, name));
	return (done != NULL && done->food > raw->food) ? done : NULL;
}

/**
 * craft_item_registry_for_block:
 * @self: a registry
 * @block: a block id
 *
 * Returns: the item that places @block (the same id), or %CRAFT_ITEM_NONE
 */
guint16
craft_item_registry_for_block(
	CraftItemRegistry *self,
	guint16            block
){
	const CraftItemDef *def = craft_item_registry_get(self, block);

	return (def != NULL && def->kind == CRAFT_ITEM_KIND_BLOCK) ? block : CRAFT_ITEM_NONE;
}

/**
 * craft_item_registry_get_names:
 * @self: a registry
 *
 * Returns: (transfer full) (array zero-terminated=1): names in id order
 *   from id 1
 */
gchar **
craft_item_registry_get_names(
	CraftItemRegistry *self
){
	GPtrArray *out = g_ptr_array_new();
	guint i;

	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(self), NULL);
	for (i = 1; i < self->defs->len; i++)
		g_ptr_array_add(out, g_strdup(((CraftItemDef *)g_ptr_array_index(self->defs, i))->name));
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/* ── saved contents by name ──────────────────────────────────────────── */

/*
 * Item ids are positions (the blocks, then items.yaml), so a block added
 * to blocks.yaml moves every later item.  Saved contents therefore carry
 * the names too: `items` `a(qqqu)` (id, count, damage, data) is joined by
 * `item-names` `as`, one name per entry, and loading prefers the names.
 */

/**
 * craft_item_registry_name_state_items:
 * @self: the item registry the ids are from
 * @state: (transfer floating): a saved block entity `a{sv}`
 *
 * Returns: (transfer full): @state with `item-names` added for its
 *   `items` (or @state itself, referenced, when it has none)
 */
GVariant *
craft_item_registry_name_state_items(
	CraftItemRegistry *self,
	GVariant          *state
){
	g_autoptr(GVariant) owned = NULL;
	g_autoptr(GVariant) items = NULL;
	GVariantDict dict;
	GVariantBuilder names;
	GVariantIter iter;
	guint16 item;
	guint16 count;
	guint16 damage;
	guint32 data;

	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(self), NULL);
	g_return_val_if_fail(state != NULL, NULL);
	/* a floating state (straight from craft_block_entity_save()) is taken over */
	owned = g_variant_ref_sink(state);
	items = craft_item_stacks_lookup(owned, "items");
	if (items == NULL)
		return g_variant_ref(owned);
	g_variant_builder_init(&names, G_VARIANT_TYPE("as"));
	g_variant_iter_init(&iter, items);
	while (g_variant_iter_next(&iter, CRAFT_ITEM_STACK_VARIANT, &item, &count, &damage, &data))
	{
		const CraftItemDef *def = (item != CRAFT_ITEM_NONE) ? craft_item_registry_get(self, item) : NULL;

		g_variant_builder_add(&names, "s", def != NULL ? def->name : "");
	}
	g_variant_dict_init(&dict, owned);
	g_variant_dict_insert_value(&dict, "item-names", g_variant_builder_end(&names));
	return g_variant_ref_sink(g_variant_dict_end(&dict));
}

/**
 * craft_item_registry_resolve_state_items:
 * @self: the item registry to load into
 * @state: (transfer floating): a saved block entity `a{sv}`
 *
 * The other way: when @state has `item-names`, its `items` get the ids
 * those names have now (an unknown name empties its slot, with a
 * warning).  Older saves without names keep their ids.
 *
 * Returns: (transfer full): the state to load
 */
GVariant *
craft_item_registry_resolve_state_items(
	CraftItemRegistry *self,
	GVariant          *state
){
	g_autoptr(GVariant) owned = NULL;
	g_autoptr(GVariant) items = NULL;
	g_autoptr(GVariant) names = NULL;
	GVariantDict dict;
	GVariantBuilder out;
	gsize i;

	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(self), NULL);
	g_return_val_if_fail(state != NULL, NULL);
	/* a floating state (straight from craft_block_entity_save()) is taken over */
	owned = g_variant_ref_sink(state);
	items = craft_item_stacks_lookup(owned, "items");
	names = g_variant_lookup_value(owned, "item-names", G_VARIANT_TYPE("as"));
	if (items == NULL)
		return g_variant_ref(owned);
	if (names == NULL || g_variant_n_children(names) != g_variant_n_children(items))
	{
		/* no names: keep the ids, but hand back the current stack type */
		g_variant_dict_init(&dict, owned);
		g_variant_dict_insert_value(&dict, "items", items);
		return g_variant_ref_sink(g_variant_dict_end(&dict));
	}
	g_variant_builder_init(&out, G_VARIANT_TYPE(CRAFT_ITEM_STACKS_VARIANT));
	for (i = 0; i < g_variant_n_children(items); i++)
	{
		guint16 item;
		guint16 count;
		guint16 damage;
		guint32 data;
		const gchar *name;

		g_variant_get_child(items, i, CRAFT_ITEM_STACK_VARIANT, &item, &count, &damage, &data);
		g_variant_get_child(names, i, "&s", &name);
		if (*name == '\0')
			item = CRAFT_ITEM_NONE;
		else
		{
			item = craft_item_registry_lookup(self, name);
			if (item == CRAFT_ITEM_NONE)
			{
				g_warning("saved contents: unknown item \"%s\" dropped", name);
				count = 0;
				damage = 0;
				data = 0;
			}
		}
		g_variant_builder_add(&out, CRAFT_ITEM_STACK_VARIANT, item, item == CRAFT_ITEM_NONE ? 0 : count, damage,
		                      item == CRAFT_ITEM_NONE ? (guint32)0 : data);
	}
	g_variant_dict_init(&dict, owned);
	g_variant_dict_insert_value(&dict, "items", g_variant_builder_end(&out));
	return g_variant_ref_sink(g_variant_dict_end(&dict));
}

