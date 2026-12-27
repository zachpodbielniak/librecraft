/* craft-recipe.c - crafting recipes and the recipe book
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A grid is width x width stacks, row-major (2 in the inventory, 3 at a
 * crafting table).  A shaped recipe matches its pattern anywhere in the
 * grid, as written or mirrored left to right, with every other cell
 * empty.  A shapeless recipe matches when the non-empty cells are exactly
 * its ingredients in any order.  Each matching cell gives up one item.
 *
 * Recipe files may name a tag instead of an item: `#planks` is any item
 * data/tags.yaml lists under `planks`.  The loader expands a recipe with
 * tags into one recipe per member (per combination when it names several
 * tags).  A mix of members counts too (0.97) where every one of them would
 * make the same thing: two oak and two spruce planks are a crafting table.
 * Where what comes out goes by the member, all of them have to be the same.
 */

#include "librecraft.h"

#include <yaml-glib.h>
#include <string.h>

/* ── CraftRecipe ─────────────────────────────────────────────────────── */

typedef struct
{
	guint16 result;
	guint16 count;
} CraftRecipePrivate;

G_DEFINE_ABSTRACT_TYPE_WITH_PRIVATE(CraftRecipe, craft_recipe, G_TYPE_OBJECT)

static void
craft_recipe_class_init(
	CraftRecipeClass *klass
){
	(void)klass;
}

static void
craft_recipe_init(
	CraftRecipe *self
){
	(void)self;
}

/**
 * craft_recipe_matches:
 * @self: a recipe
 * @grid: (array): @width x @width stacks, row-major
 * @width: the grid's side (2 or 3)
 *
 * Returns: whether @grid crafts this recipe
 */
gboolean
craft_recipe_matches(
	CraftRecipe          *self,
	const CraftItemStack *grid,
	guint                 width
){
	CraftRecipeClass *klass;

	g_return_val_if_fail(CRAFT_IS_RECIPE(self), FALSE);
	g_return_val_if_fail(grid != NULL, FALSE);
	klass = CRAFT_RECIPE_GET_CLASS(self);
	if (klass->matches == NULL)
		return FALSE;
	return klass->matches(self, grid, width);
}

/**
 * craft_recipe_get_result:
 * @self: a recipe
 * @out: (out caller-allocates): what it makes
 */
void
craft_recipe_get_result(
	CraftRecipe    *self,
	CraftItemStack *out
){
	CraftRecipePrivate *priv = craft_recipe_get_instance_private(self);

	g_return_if_fail(out != NULL);
	out->item = priv->result;
	out->count = priv->count;
	out->damage = 0;
}

/**
 * craft_recipe_set_result:
 * @self: a recipe
 * @item: the item made
 * @count: how many
 */
void
craft_recipe_set_result(
	CraftRecipe *self,
	guint16      item,
	guint16      count
){
	CraftRecipePrivate *priv = craft_recipe_get_instance_private(self);

	priv->result = item;
	priv->count = MAX(count, 1);
}

/* ── shaped ──────────────────────────────────────────────────────────── */

struct _CraftShapedRecipe
{
	CraftRecipe parent_instance;

	guint       width;
	guint       height;
	guint16    *cells;   /* row-major, CRAFT_ITEM_NONE for empty */
};

G_DEFINE_FINAL_TYPE(CraftShapedRecipe, craft_shaped_recipe, CRAFT_TYPE_RECIPE)

/*
 * shaped_fits:
 *
 * The pattern placed at (ox, oy), mirrored or not, matches exactly.
 */
static gboolean
shaped_fits(
	CraftShapedRecipe    *self,
	const CraftItemStack *grid,
	guint                 width,
	guint                 ox,
	guint                 oy,
	gboolean              mirror
){
	guint x;
	guint y;

	for (y = 0; y < width; y++)
	{
		for (x = 0; x < width; x++)
		{
			const CraftItemStack *g = &grid[y * width + x];
			guint16 want = CRAFT_ITEM_NONE;

			if (x >= ox && x < ox + self->width && y >= oy && y < oy + self->height)
			{
				guint px = mirror ? (self->width - 1 - (x - ox)) : (x - ox);

				want = self->cells[(y - oy) * self->width + px];
			}
			if (want == CRAFT_ITEM_NONE ? !craft_item_stack_is_empty(g) : (craft_item_stack_is_empty(g) || g->item != want))
				return FALSE;
		}
	}
	return TRUE;
}

static gboolean
craft_shaped_recipe_matches(
	CraftRecipe          *recipe,
	const CraftItemStack *grid,
	guint                 width
){
	CraftShapedRecipe *self = CRAFT_SHAPED_RECIPE(recipe);
	guint ox;
	guint oy;

	if (self->width > width || self->height > width)
		return FALSE;
	for (oy = 0; oy + self->height <= width; oy++)
	{
		for (ox = 0; ox + self->width <= width; ox++)
		{
			if (shaped_fits(self, grid, width, ox, oy, FALSE) || shaped_fits(self, grid, width, ox, oy, TRUE))
				return TRUE;
		}
	}
	return FALSE;
}

static void
craft_shaped_recipe_finalize(
	GObject *object
){
	g_free(CRAFT_SHAPED_RECIPE(object)->cells);
	G_OBJECT_CLASS(craft_shaped_recipe_parent_class)->finalize(object);
}

static void
craft_shaped_recipe_class_init(
	CraftShapedRecipeClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_shaped_recipe_finalize;
	CRAFT_RECIPE_CLASS(klass)->matches = craft_shaped_recipe_matches;
}

static void
craft_shaped_recipe_init(
	CraftShapedRecipe *self
){
	(void)self;
}

/**
 * craft_shaped_recipe_new:
 * @width: pattern width (1..3)
 * @height: pattern height (1..3)
 * @cells: (array): @width x @height item ids, row-major (0 empty)
 *
 * Returns: (transfer full): the recipe (set its result)
 */
CraftRecipe *
craft_shaped_recipe_new(
	guint          width,
	guint          height,
	const guint16 *cells
){
	CraftShapedRecipe *self;

	g_return_val_if_fail(width >= 1 && width <= 3 && height >= 1 && height <= 3, NULL);
	self = g_object_new(CRAFT_TYPE_SHAPED_RECIPE, NULL);
	self->width = width;
	self->height = height;
	self->cells = g_memdup2(cells, sizeof(guint16) * width * height);
	return CRAFT_RECIPE(self);
}

/* ── shapeless ───────────────────────────────────────────────────────── */

struct _CraftShapelessRecipe
{
	CraftRecipe parent_instance;

	GArray     *ingredients;  /* guint16, sorted */
};

G_DEFINE_FINAL_TYPE(CraftShapelessRecipe, craft_shapeless_recipe, CRAFT_TYPE_RECIPE)

static gint
cmp_u16(
	gconstpointer a,
	gconstpointer b
){
	return (gint)*(const guint16 *)a - (gint)*(const guint16 *)b;
}

static gboolean
craft_shapeless_recipe_matches(
	CraftRecipe          *recipe,
	const CraftItemStack *grid,
	guint                 width
){
	CraftShapelessRecipe *self = CRAFT_SHAPELESS_RECIPE(recipe);
	g_autoptr(GArray) have = g_array_new(FALSE, FALSE, sizeof(guint16));
	guint i;

	for (i = 0; i < width * width; i++)
	{
		if (!craft_item_stack_is_empty(&grid[i]))
			g_array_append_val(have, grid[i].item);
	}
	if (have->len != self->ingredients->len)
		return FALSE;
	g_array_sort(have, cmp_u16);
	return memcmp(have->data, self->ingredients->data, sizeof(guint16) * have->len) == 0;
}

static void
craft_shapeless_recipe_finalize(
	GObject *object
){
	g_array_unref(CRAFT_SHAPELESS_RECIPE(object)->ingredients);
	G_OBJECT_CLASS(craft_shapeless_recipe_parent_class)->finalize(object);
}

static void
craft_shapeless_recipe_class_init(
	CraftShapelessRecipeClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_shapeless_recipe_finalize;
	CRAFT_RECIPE_CLASS(klass)->matches = craft_shapeless_recipe_matches;
}

static void
craft_shapeless_recipe_init(
	CraftShapelessRecipe *self
){
	self->ingredients = g_array_new(FALSE, FALSE, sizeof(guint16));
}

/**
 * craft_shapeless_recipe_new:
 * @ingredients: (array length=n): item ids, in any order
 * @n: how many (1..9)
 *
 * Returns: (transfer full): the recipe (set its result)
 */
CraftRecipe *
craft_shapeless_recipe_new(
	const guint16 *ingredients,
	guint          n
){
	CraftShapelessRecipe *self;

	g_return_val_if_fail(n >= 1 && n <= 9, NULL);
	self = g_object_new(CRAFT_TYPE_SHAPELESS_RECIPE, NULL);
	g_array_append_vals(self->ingredients, ingredients, n);
	g_array_sort(self->ingredients, cmp_u16);
	return CRAFT_RECIPE(self);
}

/* ── the book ────────────────────────────────────────────────────────── */

struct _CraftRecipeBook
{
	GObject    parent_instance;
	GPtrArray *recipes;   /* (element-type CraftRecipe) */
	GPtrArray *mixes;     /* (element-type GArray): the items of each tag a recipe names, as guint16 */
	GHashTable *mixed;    /* the names of those tags → their array in @mixes */
};

G_DEFINE_FINAL_TYPE(CraftRecipeBook, craft_recipe_book, G_TYPE_OBJECT)

static void
craft_recipe_book_finalize(
	GObject *object
){
	g_ptr_array_unref(CRAFT_RECIPE_BOOK(object)->recipes);
	g_ptr_array_unref(CRAFT_RECIPE_BOOK(object)->mixes);
	g_hash_table_unref(CRAFT_RECIPE_BOOK(object)->mixed);
	G_OBJECT_CLASS(craft_recipe_book_parent_class)->finalize(object);
}

static void
craft_recipe_book_class_init(
	CraftRecipeBookClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_recipe_book_finalize;
}

static void
craft_recipe_book_init(
	CraftRecipeBook *self
){
	self->recipes = g_ptr_array_new_with_free_func(g_object_unref);
	self->mixes = g_ptr_array_new_with_free_func((GDestroyNotify)g_array_unref);
	self->mixed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

/* @id may lie in a grid mixed with the other items of the tag @name */
static void
note_mix(
	CraftRecipeBook *self,
	const gchar     *name,
	guint16          id
){
	GArray *ids = g_hash_table_lookup(self->mixed, name);
	guint i;

	if (id == CRAFT_ITEM_NONE)
		return;
	if (ids == NULL)
	{
		ids = g_array_new(FALSE, FALSE, sizeof(guint16));
		g_ptr_array_add(self->mixes, ids);
		g_hash_table_insert(self->mixed, g_strdup(name), ids);
	}
	for (i = 0; i < ids->len; i++)
		if (g_array_index(ids, guint16, i) == id)
			return;
	g_array_append_val(ids, id);
}

/**
 * craft_recipe_book_new:
 *
 * Returns: (transfer full): an empty book
 */
CraftRecipeBook *
craft_recipe_book_new(void)
{
	return g_object_new(CRAFT_TYPE_RECIPE_BOOK, NULL);
}

/**
 * craft_recipe_book_add:
 * @self: a book
 * @recipe: (transfer none): a recipe (referenced)
 */
void
craft_recipe_book_add(
	CraftRecipeBook *self,
	CraftRecipe     *recipe
){
	g_return_if_fail(CRAFT_IS_RECIPE_BOOK(self));
	g_return_if_fail(CRAFT_IS_RECIPE(recipe));
	g_ptr_array_add(self->recipes, g_object_ref(recipe));
}

/**
 * craft_recipe_book_get_count:
 * @self: a book
 *
 * Returns: the number of recipes
 */
guint
craft_recipe_book_get_count(
	CraftRecipeBook *self
){
	g_return_val_if_fail(CRAFT_IS_RECIPE_BOOK(self), 0);
	return self->recipes->len;
}

/* the recipe the grid makes just as it lies there */
static CraftRecipe *
find_exact(
	CraftRecipeBook      *self,
	const CraftItemStack *grid,
	guint                 width
){
	CraftRecipe *loose = NULL;
	guint i;

	/* (0.97) a pattern somebody laid out is meant before one that takes the
	 * same things anyhow: three copper in a row are a DC wire, not a cable */
	for (i = 0; i < self->recipes->len; i++)
	{
		CraftRecipe *r = g_ptr_array_index(self->recipes, i);

		if (!craft_recipe_matches(r, grid, width))
			continue;
		if (!CRAFT_IS_SHAPELESS_RECIPE(r))
			return r;
		if (loose == NULL)
			loose = r;
	}
	return loose;
}

/**
 * craft_recipe_book_find:
 * @self: a book
 * @grid: (array): @width x @width stacks
 * @width: 2 or 3
 *
 * Returns: (transfer none) (nullable): the first recipe @grid makes
 */
CraftRecipe *
craft_recipe_book_find(
	CraftRecipeBook      *self,
	const CraftItemStack *grid,
	guint                 width
){
	CraftRecipe *r;
	guint n = width * width;
	guint t;
	guint i;
	guint k;

	g_return_val_if_fail(CRAFT_IS_RECIPE_BOOK(self), NULL);
	g_return_val_if_fail(width <= 3, NULL);
	r = find_exact(self, grid, width);
	/* (0.97) several kinds of one tag: as if they were all of one kind, when
	 * it makes the same thing whichever of them that is */
	for (t = 0; r == NULL && t < self->mixes->len; t++)
	{
		const GArray *ids = g_ptr_array_index(self->mixes, t);
		gboolean of_it[9] = { FALSE };
		guint16 kinds[9];
		guint n_kinds = 0;
		CraftItemStack made = { 0, 0, 0, 0 };

		for (i = 0; i < n; i++)
		{
			for (k = 0; k < ids->len && !of_it[i] && !craft_item_stack_is_empty(&grid[i]); k++)
				of_it[i] = g_array_index(ids, guint16, k) == grid[i].item;
			if (!of_it[i])
				continue;
			for (k = 0; k < n_kinds && kinds[k] != grid[i].item; k++)
				;
			if (k == n_kinds)
				kinds[n_kinds++] = grid[i].item;
		}
		if (n_kinds < 2)
			continue;
		for (k = 0; k < n_kinds; k++)
		{
			CraftItemStack as[9];
			CraftItemStack out = { 0, 0, 0, 0 };
			CraftRecipe *one;

			memcpy(as, grid, sizeof(CraftItemStack) * n);
			for (i = 0; i < n; i++)
				if (of_it[i])
					as[i].item = kinds[k];
			one = find_exact(self, as, width);
			if (one == NULL)
				break;
			craft_recipe_get_result(one, &out);
			if (k > 0 && (out.item != made.item || out.count != made.count))
				break;
			made = out;
			r = one;
		}
		if (k < n_kinds)
			r = NULL;
	}
	return r;
}

/*
 * item_named:
 *
 * An item id by name, with an error naming the file for unknown ones.
 */
static guint16
item_named(
	CraftItemRegistry  *items,
	const gchar        *name,
	const gchar        *path,
	GError            **error
){
	guint16 id = craft_item_registry_lookup(items, name);

	if (id == CRAFT_ITEM_NONE)
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: unknown item \"%s\"", path, name != NULL ? name : "");
	return id;
}

/* a name with tags replaced by the member chosen for them */
static const gchar *
resolve(
	GHashTable  *subst,
	const gchar *name
){
	const gchar *member;

	if (name != NULL && name[0] == '#' && subst != NULL && (member = g_hash_table_lookup(subst, name + 1)) != NULL)
		return member;
	return name;
}

/* the first tag @m names that @subst has not chosen a member for yet */
static const gchar *
open_tag(
	YamlMapping *m,
	GHashTable  *subst
){
	YamlSequence *ing = yaml_mapping_has_member(m, "ingredients") ? yaml_mapping_get_sequence_member(m, "ingredients") : NULL;
	YamlMapping *key = yaml_mapping_has_member(m, "key") ? yaml_mapping_get_mapping_member(m, "key") : NULL;
	guint i;

	for (i = 0; ing != NULL && i < yaml_sequence_get_length(ing); i++)
	{
		const gchar *n = yaml_sequence_get_string_element(ing, i);

		if (n != NULL && n[0] == '#' && !g_hash_table_contains(subst, n + 1))
			return n + 1;
	}
	for (i = 0; key != NULL && i < yaml_mapping_get_size(key); i++)
	{
		const gchar *n = yaml_node_get_scalar(yaml_mapping_get_value(key, i));

		if (n != NULL && n[0] == '#' && !g_hash_table_contains(subst, n + 1))
			return n + 1;
	}
	return NULL;
}

static CraftRecipe *
parse_recipe(
	CraftItemRegistry  *items,
	YamlMapping        *m,
	GHashTable         *subst,
	const gchar        *path,
	GError            **error
){
	const gchar *type = yaml_mapping_has_member(m, "type") ? yaml_mapping_get_string_member(m, "type") : "shaped";
	guint16 result = item_named(items, yaml_mapping_has_member(m, "result")
	                                   ? yaml_mapping_get_string_member(m, "result") : NULL, path, error);
	guint16 count = (guint16)(yaml_mapping_has_member(m, "count") ? CLAMP(yaml_mapping_get_int_member(m, "count"), 1, 64) : 1);
	CraftRecipe *recipe = NULL;

	if (result == CRAFT_ITEM_NONE)
		return NULL;
	if (g_strcmp0(type, "shapeless") == 0)
	{
		YamlSequence *ing = yaml_mapping_get_sequence_member(m, "ingredients");
		guint16 ids[9];
		guint n = ing != NULL ? yaml_sequence_get_length(ing) : 0;
		guint i;

		if (n < 1 || n > 9)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: a shapeless recipe needs 1 to 9 ingredients", path);
			return NULL;
		}
		for (i = 0; i < n; i++)
		{
			ids[i] = item_named(items, resolve(subst, yaml_sequence_get_string_element(ing, i)), path, error);
			if (ids[i] == CRAFT_ITEM_NONE)
				return NULL;
		}
		recipe = craft_shapeless_recipe_new(ids, n);
	}
	else
	{
		YamlSequence *pattern = yaml_mapping_get_sequence_member(m, "pattern");
		YamlMapping *key = yaml_mapping_get_mapping_member(m, "key");
		guint16 cells[9];
		guint h = pattern != NULL ? yaml_sequence_get_length(pattern) : 0;
		guint w = 0;
		guint x;
		guint y;

		for (y = 0; y < h; y++)
			w = MAX(w, (guint)strlen(yaml_sequence_get_string_element(pattern, y)));
		if (h < 1 || h > 3 || w < 1 || w > 3 || key == NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: a shaped recipe needs a 1-3 x 1-3 pattern and a key", path);
			return NULL;
		}
		for (y = 0; y < h; y++)
		{
			const gchar *row = yaml_sequence_get_string_element(pattern, y);

			for (x = 0; x < w; x++)
			{
				gchar c = (x < strlen(row)) ? row[x] : ' ';
				gchar k[2] = { c, '\0' };

				cells[y * w + x] = CRAFT_ITEM_NONE;
				if (c == ' ')
					continue;
				if (!yaml_mapping_has_member(key, k))
				{
					g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: '%c' is not in the key", path, c);
					return NULL;
				}
				cells[y * w + x] = item_named(items, resolve(subst, yaml_mapping_get_string_member(key, k)), path, error);
				if (cells[y * w + x] == CRAFT_ITEM_NONE)
					return NULL;
			}
		}
		recipe = craft_shaped_recipe_new(w, h, cells);
	}
	craft_recipe_set_result(recipe, result, count);
	return recipe;
}

/*
 * add_expanded:
 *
 * Adds the recipe @m describes to @book, once per choice of member for
 * each tag it names (@subst holds the choices made so far).
 */
/* one recipe line may expand to at most this many recipes */
#define MAX_EXPANSIONS (1024)

static gboolean
add_expanded(
	CraftRecipeBook    *book,
	CraftItemRegistry  *items,
	GHashTable         *tags,
	YamlMapping        *m,
	GHashTable         *subst,
	guint              *made,
	const gchar        *path,
	GError            **error
){
	const gchar *tag = open_tag(m, subst);
	GPtrArray *members;
	guint i;

	if (tag == NULL)
	{
		g_autoptr(CraftRecipe) r = NULL;

		/* several big tags in one recipe multiply: refuse a runaway */
		if (++(*made) > MAX_EXPANSIONS)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY,
			            "%s: a recipe expands to more than %u recipes; name fewer tags in it", path, MAX_EXPANSIONS);
			return FALSE;
		}
		r = parse_recipe(items, m, subst, path, error);
		if (r == NULL)
			return FALSE;
		craft_recipe_book_add(book, r);
		return TRUE;
	}
	members = g_hash_table_lookup(tags, tag);
	if (members == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: unknown tag \"#%s\" (data/tags.yaml)", path, tag);
		return FALSE;
	}
	/* (what may lie mixed in a grid, craft_recipe_book_find()) */
	for (i = 0; i < members->len; i++)
		note_mix(book, tag, craft_item_registry_lookup(items, g_ptr_array_index(members, i)));
	for (i = 0; i < members->len; i++)
	{
		gboolean ok;

		g_hash_table_insert(subst, (gpointer)tag, g_ptr_array_index(members, i));
		ok = add_expanded(book, items, tags, m, subst, made, path, error);
		g_hash_table_remove(subst, tag);
		if (!ok)
			return FALSE;
	}
	return TRUE;
}

/**
 * craft_item_tags_load:
 * @items: (nullable): the item registry, to check the members exist
 * @data_dir: (nullable): the data directory, or %NULL for the default
 * @error: return location for a #GError
 *
 * Reads data/tags.yaml: `tags: { name: [item, ...] }`.  A missing file is
 * no tags.
 *
 * Returns: (transfer full) (element-type utf8 GPtrArray): tag name to its
 *   member item names
 */
GHashTable *
craft_item_tags_load(
	CraftItemRegistry  *items,
	const gchar        *data_dir,
	GError            **error
){
	g_autoptr(GHashTable) tags = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
	g_autofree gchar *path = g_build_filename(data_dir != NULL ? data_dir : craft_get_data_dir(), "tags.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *map;
	guint i;

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return g_steal_pointer(&tags);
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	map = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
	      ? yaml_mapping_get_mapping_member(yaml_node_get_mapping(root), "tags") : NULL;
	for (i = 0; map != NULL && i < yaml_mapping_get_size(map); i++)
	{
		YamlNode *v = yaml_mapping_get_value(map, i);
		YamlSequence *seq = (yaml_node_get_node_type(v) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(v) : NULL;
		GPtrArray *members = g_ptr_array_new_with_free_func(g_free);
		guint k;

		for (k = 0; seq != NULL && k < yaml_sequence_get_length(seq); k++)
		{
			const gchar *n = yaml_sequence_get_string_element(seq, k);

			/* Fix: CWE-476 — a non-string member gave a NULL name that later crashed or confused expansion */
			if (n == NULL || (items != NULL && craft_item_registry_lookup(items, n) == CRAFT_ITEM_NONE))
			{
				g_ptr_array_unref(members);
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: tag %s: unknown item \"%s\"", path,
				            yaml_mapping_get_key(map, i), n != NULL ? n : "");
				return NULL;
			}
			g_ptr_array_add(members, g_strdup(n));
		}
		g_hash_table_insert(tags, g_strdup(yaml_mapping_get_key(map, i)), members);
	}
	return g_steal_pointer(&tags);
}

/**
 * craft_recipe_book_load:
 * @items: the item registry
 * @data_dir: (nullable): the data directory (every .yaml file in its `recipes` directory is read,
 *   sorted by name), or %NULL for the default
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the book
 */
CraftRecipeBook *
craft_recipe_book_load(
	CraftItemRegistry  *items,
	const gchar        *data_dir,
	GError            **error
){
	g_autoptr(CraftRecipeBook) self = craft_recipe_book_new();
	g_autofree gchar *dir_path = g_build_filename(data_dir != NULL ? data_dir : craft_get_data_dir(), "recipes", NULL);
	g_autoptr(GDir) dir = NULL;
	g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GHashTable) tags = NULL;
	const gchar *name;
	guint f;

	tags = craft_item_tags_load(items, data_dir, error);
	if (tags == NULL)
		return NULL;
	/* (0.97) a mod's recipes know the game's tags as well, with what the mod
	 * adds to them: `#planks` was unknown there, and the mod was refused */
	if (data_dir != NULL)
	{
		GHashTable *ours = craft_item_tags_load(items, NULL, error);
		GHashTableIter iter;
		gpointer key;
		gpointer v;

		if (ours == NULL)
			return NULL;
		g_hash_table_iter_init(&iter, tags);
		while (g_hash_table_iter_next(&iter, &key, &v))
		{
			GPtrArray *members = g_hash_table_lookup(ours, key);
			guint k;

			if (members == NULL)
			{
				members = g_ptr_array_new_with_free_func(g_free);
				g_hash_table_insert(ours, g_strdup(key), members);
			}
			for (k = 0; k < ((GPtrArray *)v)->len; k++)
				if (!g_ptr_array_find_with_equal_func(members, g_ptr_array_index((GPtrArray *)v, k), g_str_equal, NULL))
					g_ptr_array_add(members, g_strdup(g_ptr_array_index((GPtrArray *)v, k)));
		}
		g_hash_table_unref(tags);
		tags = ours;
	}

	dir = g_dir_open(dir_path, 0, NULL);
	if (dir == NULL)
		return g_steal_pointer(&self);
	while ((name = g_dir_read_name(dir)) != NULL)
	{
		if (g_str_has_suffix(name, ".yaml"))
			g_ptr_array_add(files, g_build_filename(dir_path, name, NULL));
	}
	g_ptr_array_sort_values(files, (GCompareFunc)g_strcmp0);
	for (f = 0; f < files->len; f++)
	{
		const gchar *path = g_ptr_array_index(files, f);
		g_autoptr(YamlParser) parser = yaml_parser_new();
		g_autoptr(GError) local = NULL;
		YamlNode *root;
		YamlSequence *list;
		guint i;

		if (!yaml_parser_load_from_file(parser, path, &local))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
			return NULL;
		}
		root = yaml_parser_get_root(parser);
		list = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
		       ? yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "recipes") : NULL;
		for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
		{
			YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
			g_autoptr(GHashTable) subst = g_hash_table_new(g_str_hash, g_str_equal);
			guint made = 0;

			if (m == NULL)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: recipes[%u] is not a mapping", path, i);
				return NULL;
			}
			if (!add_expanded(self, items, tags, m, subst, &made, path, error))
				return NULL;
		}
	}
	return g_steal_pointer(&self);
}

/**
 * craft_recipe_book_merge:
 * @self: a book
 * @other: recipes to add (a mod's)
 *
 * Adds every recipe of @other; @other is left as it was.
 */
void
craft_recipe_book_merge(
	CraftRecipeBook *self,
	CraftRecipeBook *other
){
	guint i;

	g_return_if_fail(CRAFT_IS_RECIPE_BOOK(self));
	g_return_if_fail(CRAFT_IS_RECIPE_BOOK(other));
	for (i = 0; i < other->recipes->len; i++)
		craft_recipe_book_add(self, g_ptr_array_index(other->recipes, i));
	/* (0.97) and what may be mixed: a mod's own tags, and what it adds to ours */
	{
		GHashTableIter iter;
		gpointer name;
		gpointer v;

		g_hash_table_iter_init(&iter, other->mixed);
		while (g_hash_table_iter_next(&iter, &name, &v))
		{
			const GArray *ids = v;

			for (i = 0; i < ids->len; i++)
				note_mix(self, name, g_array_index(ids, guint16, i));
		}
	}
}
