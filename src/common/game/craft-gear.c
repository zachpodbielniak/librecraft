/* craft-gear.c - the grid inventory's data and placement rules (0.55)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * data/gear.yaml says how big every item is (listed, matched by a glob
 * of its name, or the default) and which items are containers with
 * grids: rigs, backpacks, secure containers and cases.  The placing
 * functions are pure: given a container's grids and the items already in
 * them (each knowing its size), does an item fit there, and where is
 * there room for it.  The server keeps a player's grids with them; the
 * client draws the same arithmetic; the tests check it without either.
 */

#include "librecraft.h"

#include <string.h>

typedef struct
{
	gchar         *glob;
	CraftGridSize  size;
} SizePattern;

struct _CraftGearTable
{
	GObject             parent_instance;

	CraftItemRegistry  *items;        /* (owned) */
	CraftGridSize       fallback;
	GHashTable         *sizes;        /* item id → CraftGridSize* */
	GPtrArray          *patterns;     /* SizePattern* */
	GHashTable         *containers;   /* item id → CraftGearContainer* */
	GHashTable         *meds;         /* item id set */
	CraftGearContainer  pockets;
};

G_DEFINE_FINAL_TYPE(CraftGearTable, craft_gear_table, G_TYPE_OBJECT)

static void
pattern_free(
	gpointer data
){
	SizePattern *p = data;

	g_free(p->glob);
	g_free(p);
}

static void
craft_gear_table_finalize(
	GObject *object
){
	CraftGearTable *self = CRAFT_GEAR_TABLE(object);

	g_clear_object(&self->items);
	g_clear_pointer(&self->sizes, g_hash_table_unref);
	g_clear_pointer(&self->patterns, g_ptr_array_unref);
	g_clear_pointer(&self->containers, g_hash_table_unref);
	g_clear_pointer(&self->meds, g_hash_table_unref);
	G_OBJECT_CLASS(craft_gear_table_parent_class)->finalize(object);
}

static void
craft_gear_table_class_init(
	CraftGearTableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_gear_table_finalize;
}

static void
craft_gear_table_init(
	CraftGearTable *self
){
	self->fallback.w = 1;
	self->fallback.h = 1;
	self->sizes = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	self->patterns = g_ptr_array_new_with_free_func(pattern_free);
	self->containers = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	self->meds = g_hash_table_new(g_direct_hash, g_direct_equal);
}

/* [w, h] from a YAML sequence; FALSE when it is not two numbers in 1..CRAFT_GRID_MAX_SIDE */
static gboolean
read_size(
	YamlNode      *n,
	CraftGridSize *out
){
	YamlSequence *s;
	gint64 w;
	gint64 h;

	if (n == NULL || yaml_node_get_node_type(n) != YAML_NODE_SEQUENCE)
		return FALSE;
	s = yaml_node_get_sequence(n);
	if (yaml_sequence_get_length(s) != 2)
		return FALSE;
	w = yaml_sequence_get_int_element(s, 0);
	h = yaml_sequence_get_int_element(s, 1);
	if (w < 1 || h < 1 || w > CRAFT_GRID_MAX_SIDE || h > CRAFT_GRID_MAX_SIDE)
		return FALSE;
	out->w = (guint8)w;
	out->h = (guint8)h;
	return TRUE;
}

/* a list of [w, h] into @c's grids */
static gboolean
read_grids(
	YamlSequence       *list,
	CraftGearContainer *c
){
	guint i;

	c->n_grids = 0;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && c->n_grids < CRAFT_GRID_MAX_GRIDS; i++)
		if (read_size(yaml_sequence_get_element(list, i), &c->grids[c->n_grids]))
			c->n_grids++;
	return c->n_grids > 0;
}

/**
 * craft_gear_table_load:
 * @data_dir: (nullable): the data directory (%NULL: the game's)
 * @items: the item registry
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): data/gear.yaml read, or %NULL
 */
CraftGearTable *
craft_gear_table_load(
	const gchar        *data_dir,
	CraftItemRegistry  *items,
	GError            **error
){
	g_autoptr(CraftGearTable) self = NULL;
	g_autofree gchar *path = g_build_filename(data_dir != NULL ? data_dir : craft_get_data_dir(), "gear.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlNode *root;
	YamlMapping *top;
	YamlMapping *m;
	YamlSequence *seq;
	guint i;

	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(items), NULL);
	if (!yaml_parser_load_from_file(parser, path, error))
		return NULL;
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (top == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: not a mapping", path);
		return NULL;
	}
	self = g_object_new(CRAFT_TYPE_GEAR_TABLE, NULL);
	self->items = g_object_ref(items);
	read_size(yaml_mapping_get_member(top, "default"), &self->fallback);

	/* 1. sizes by name */
	m = yaml_mapping_get_mapping_member(top, "sizes");
	for (i = 0; m != NULL && i < yaml_mapping_get_size(m); i++)
	{
		guint16 id = craft_item_registry_lookup(items, yaml_mapping_get_key(m, i));
		CraftGridSize sz;

		if (id != CRAFT_ITEM_NONE && read_size(yaml_mapping_get_value(m, i), &sz))
			g_hash_table_replace(self->sizes, GUINT_TO_POINTER((guint)id), g_memdup2(&sz, sizeof(sz)));
	}
	/* 2. sizes by pattern, in order */
	seq = yaml_mapping_get_sequence_member(top, "patterns");
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq); i++)
	{
		YamlMapping *p = yaml_sequence_get_mapping_element(seq, i);
		SizePattern *sp;
		CraftGridSize sz;

		if (p == NULL || !yaml_mapping_has_member(p, "match") || !read_size(yaml_mapping_get_member(p, "size"), &sz))
			continue;
		sp = g_new0(SizePattern, 1);
		sp->glob = g_strdup(yaml_mapping_get_string_member(p, "match"));
		sp->size = sz;
		g_ptr_array_add(self->patterns, sp);
	}
	/* 3. the pockets */
	self->pockets.kind = CRAFT_GEAR_KIND_NONE;
	if (!read_grids(yaml_mapping_get_sequence_member(top, "pockets"), &self->pockets))
	{
		self->pockets.n_grids = 4;
		for (i = 0; i < 4; i++)
			self->pockets.grids[i].w = self->pockets.grids[i].h = 1;
	}
	/* 4. containers */
	m = yaml_mapping_get_mapping_member(top, "containers");
	for (i = 0; m != NULL && i < yaml_mapping_get_size(m); i++)
	{
		guint16 id = craft_item_registry_lookup(items, yaml_mapping_get_key(m, i));
		YamlNode *v = yaml_mapping_get_value(m, i);
		YamlMapping *e = (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(v) : NULL;
		CraftGearContainer *c;
		const gchar *kind;
		const gchar *accepts;

		if (id == CRAFT_ITEM_NONE || e == NULL)
			continue;
		/* a container's contents are found by the id in its stack's data word: a
		 * stack of two would be one id on two containers, so a container that
		 * stacks (a mod's items.yaml) is refused as a container */
		/* Fix: CWE-664 — splitting a stacked container copied its store id */
		if (craft_item_registry_get(items, id) != NULL && craft_item_registry_get(items, id)->max_stack > 1)
		{
			g_warning("gear.yaml: %s stacks (%u): a container must not; it is not a container",
			          yaml_mapping_get_key(m, i), craft_item_registry_get(items, id)->max_stack);
			continue;
		}
		c = g_new0(CraftGearContainer, 1);
		kind = yaml_mapping_has_member(e, "kind") ? yaml_mapping_get_string_member(e, "kind") : "case";
		c->kind = g_strcmp0(kind, "rig") == 0 ? CRAFT_GEAR_KIND_RIG : g_strcmp0(kind, "backpack") == 0 ? CRAFT_GEAR_KIND_BACKPACK
		          : g_strcmp0(kind, "secure") == 0 ? CRAFT_GEAR_KIND_SECURE : CRAFT_GEAR_KIND_CASE;
		accepts = yaml_mapping_has_member(e, "accepts") ? yaml_mapping_get_string_member(e, "accepts") : "any";
		c->accepts = g_strcmp0(accepts, "ammo") == 0 ? CRAFT_GEAR_ACCEPTS_AMMO : g_strcmp0(accepts, "meds") == 0 ? CRAFT_GEAR_ACCEPTS_MEDS
		             : g_strcmp0(accepts, "weapons") == 0 ? CRAFT_GEAR_ACCEPTS_WEAPONS : CRAFT_GEAR_ACCEPTS_ANY;
		if (!read_grids(yaml_mapping_get_sequence_member(e, "grids"), c))
		{
			g_free(c);
			continue;
		}
		g_hash_table_replace(self->containers, GUINT_TO_POINTER((guint)id), c);
	}
	/* 5. medicine */
	seq = yaml_mapping_get_sequence_member(top, "meds");
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq); i++)
	{
		guint16 id = craft_item_registry_lookup(items, yaml_sequence_get_string_element(seq, i));

		if (id != CRAFT_ITEM_NONE)
			g_hash_table_add(self->meds, GUINT_TO_POINTER((guint)id));
	}
	return g_steal_pointer(&self);
}

/**
 * craft_gear_table_size_of:
 * @self: the gear table
 * @item: an item id
 *
 * Returns: how many cells it takes, unrotated
 */
CraftGridSize
craft_gear_table_size_of(
	CraftGearTable *self,
	guint16         item
){
	CraftGridSize *sz;
	const CraftItemDef *def;
	guint i;

	g_return_val_if_fail(CRAFT_IS_GEAR_TABLE(self), self->fallback);
	sz = g_hash_table_lookup(self->sizes, GUINT_TO_POINTER((guint)item));
	if (sz != NULL)
		return *sz;
	def = craft_item_registry_get(self->items, item);
	for (i = 0; def != NULL && i < self->patterns->len; i++)
	{
		SizePattern *p = g_ptr_array_index(self->patterns, i);

		if (g_pattern_match_simple(p->glob, def->name))
			return p->size;
	}
	return self->fallback;
}

/**
 * craft_gear_table_container:
 * @self: the gear table
 * @item: an item id
 *
 * Returns: (transfer none) (nullable): its grids, %NULL when it is not a
 *   container
 */
const CraftGearContainer *
craft_gear_table_container(
	CraftGearTable *self,
	guint16         item
){
	g_return_val_if_fail(CRAFT_IS_GEAR_TABLE(self), NULL);
	return g_hash_table_lookup(self->containers, GUINT_TO_POINTER((guint)item));
}

/**
 * craft_gear_table_pockets:
 * @self: the gear table
 *
 * Returns: (transfer none): the pockets everyone has
 */
const CraftGearContainer *
craft_gear_table_pockets(
	CraftGearTable *self
){
	g_return_val_if_fail(CRAFT_IS_GEAR_TABLE(self), NULL);
	return &self->pockets;
}

/**
 * craft_gear_table_accepts:
 * @self: the gear table
 * @container: a container's grids
 * @item: an item id
 *
 * Returns: whether the container's grids take the item: a case only what
 *   it is for; and no container takes a secure container, nor a case into
 *   a case (cases nest in grids of worn gear, not in each other)
 */
gboolean
craft_gear_table_accepts(
	CraftGearTable           *self,
	const CraftGearContainer *container,
	guint16                   item
){
	const CraftGearContainer *inner;
	CraftCombatTable *combat;
	const CraftItemDef *def;

	g_return_val_if_fail(CRAFT_IS_GEAR_TABLE(self) && container != NULL, FALSE);
	inner = craft_gear_table_container(self, item);
	if (inner != NULL && inner->kind == CRAFT_GEAR_KIND_SECURE)
		return FALSE;
	if (inner != NULL && container->kind == CRAFT_GEAR_KIND_CASE)
		return FALSE;
	combat = craft_combat_table_get_default();
	def = craft_item_registry_get(self->items, item);
	switch (container->accepts)
	{
	case CRAFT_GEAR_ACCEPTS_AMMO:
		return (combat != NULL && craft_combat_table_ammo(combat, item) != NULL) ||
		       (def != NULL && (g_str_has_suffix(def->name, "arrow") || g_str_has_suffix(def->name, "_arrows")));
	case CRAFT_GEAR_ACCEPTS_MEDS:
		return g_hash_table_contains(self->meds, GUINT_TO_POINTER((guint)item));
	case CRAFT_GEAR_ACCEPTS_WEAPONS:
		return combat != NULL && (craft_combat_table_gun(combat, item) != NULL || craft_combat_table_weapon(combat, item) != NULL);
	case CRAFT_GEAR_ACCEPTS_ANY:
	default:
		return TRUE;
	}
}

/* ── placing ─────────────────────────────────────────────────────────── */

/* the cells an item covers, rotated or not */
static void
covered(
	CraftGridSize  size,
	gboolean       rotated,
	gint          *w,
	gint          *h
){
	*w = rotated ? size.h : size.w;
	*h = rotated ? size.w : size.h;
}

/**
 * craft_grid_fits:
 * @container: the grids
 * @placed: (array length=n_placed): what is in them
 * @n_placed: how many
 * @skip: an index of @placed to leave out (the item being moved), or -1
 * @size: the item's size, unrotated
 * @grid: which grid
 * @x: column of its top left cell
 * @y: row
 * @rotated: turned a quarter
 *
 * Returns: whether the item fits there: inside the grid and over no other
 */
gboolean
craft_grid_fits(
	const CraftGearContainer *container,
	const CraftGridItem      *placed,
	guint                     n_placed,
	gint                      skip,
	CraftGridSize             size,
	guint                     grid,
	gint                      x,
	gint                      y,
	gboolean                  rotated
){
	gint w;
	gint h;
	guint i;

	g_return_val_if_fail(container != NULL, FALSE);
	if (grid >= container->n_grids || x < 0 || y < 0)
		return FALSE;
	covered(size, rotated, &w, &h);
	if (x + w > container->grids[grid].w || y + h > container->grids[grid].h)
		return FALSE;
	for (i = 0; i < n_placed; i++)
	{
		gint ow;
		gint oh;

		if ((gint)i == skip || placed[i].grid != grid || craft_item_stack_is_empty(&placed[i].stack))
			continue;
		covered(placed[i].size, placed[i].rotated, &ow, &oh);
		if (x < placed[i].x + ow && placed[i].x < x + w && y < placed[i].y + oh && placed[i].y < y + h)
			return FALSE;
	}
	return TRUE;
}

/**
 * craft_grid_find_space:
 * @container: the grids
 * @placed: (array length=n_placed): what is in them
 * @n_placed: how many
 * @size: the item's size, unrotated
 * @grid: (out): where it fits: the grid
 * @x: (out): column
 * @y: (out): row
 * @rotated: (out): whether it had to turn
 *
 * The first place it fits: grid by grid, row by row, column by column,
 * upright before turned.
 *
 * Returns: whether there is room
 */
gboolean
craft_grid_find_space(
	const CraftGearContainer *container,
	const CraftGridItem      *placed,
	guint                     n_placed,
	CraftGridSize             size,
	guint                    *grid,
	guint                    *x,
	guint                    *y,
	gboolean                 *rotated
){
	guint g;
	guint r;

	g_return_val_if_fail(container != NULL && grid != NULL && x != NULL && y != NULL && rotated != NULL, FALSE);
	for (g = 0; g < container->n_grids; g++)
		for (r = 0; r < 2; r++)
		{
			gint yy;
			gint xx;

			if (r == 1 && size.w == size.h)
				continue;
			for (yy = 0; yy < container->grids[g].h; yy++)
				for (xx = 0; xx < container->grids[g].w; xx++)
					if (craft_grid_fits(container, placed, n_placed, -1, size, g, xx, yy, r == 1))
					{
						*grid = g;
						*x = (guint)xx;
						*y = (guint)yy;
						*rotated = (r == 1);
						return TRUE;
					}
		}
	return FALSE;
}

/**
 * craft_grid_item_at:
 * @placed: (array length=n_placed): what is in a container's grids
 * @n_placed: how many
 * @grid: which grid
 * @x: a cell's column
 * @y: its row
 *
 * Returns: the index of the item covering the cell, or -1
 */
gint
craft_grid_item_at(
	const CraftGridItem *placed,
	guint                n_placed,
	guint                grid,
	gint                 x,
	gint                 y
){
	guint i;

	for (i = 0; i < n_placed; i++)
	{
		gint w;
		gint h;

		if (placed[i].grid != grid || craft_item_stack_is_empty(&placed[i].stack))
			continue;
		covered(placed[i].size, placed[i].rotated, &w, &h);
		if (x >= placed[i].x && x < placed[i].x + w && y >= placed[i].y && y < placed[i].y + h)
			return (gint)i;
	}
	return -1;
}
