/* craft-recipe.h - crafting recipes and the recipe book
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_RECIPE_H
#define CRAFT_RECIPE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include "craft-item.h"

G_BEGIN_DECLS

#define CRAFT_TYPE_RECIPE (craft_recipe_get_type())
G_DECLARE_DERIVABLE_TYPE(CraftRecipe, craft_recipe, CRAFT, RECIPE, GObject)

/**
 * CraftRecipeClass:
 * @parent_class: the parent class
 * @matches: whether the @width x @width grid of stacks makes this recipe
 *
 * A crafting recipe.  Subclasses decide how a grid matches (a fixed
 * pattern, a bag of ingredients); mods may add their own kinds.
 */
struct _CraftRecipeClass
{
	GObjectClass parent_class;

	gboolean (*matches) (CraftRecipe          *self,
	                     const CraftItemStack *grid,
	                     guint                 width);

	/*< private >*/
	gpointer _reserved[8];
};

gboolean
craft_recipe_matches(
	CraftRecipe          *self,
	const CraftItemStack *grid,
	guint                 width
);

void
craft_recipe_get_result(
	CraftRecipe    *self,
	CraftItemStack *out
);

void
craft_recipe_set_result(
	CraftRecipe *self,
	guint16      item,
	guint16      count
);

#define CRAFT_TYPE_SHAPED_RECIPE (craft_shaped_recipe_get_type())
G_DECLARE_FINAL_TYPE(CraftShapedRecipe, craft_shaped_recipe, CRAFT, SHAPED_RECIPE, CraftRecipe)

CraftRecipe *
craft_shaped_recipe_new(
	guint          width,
	guint          height,
	const guint16 *cells
);

#define CRAFT_TYPE_SHAPELESS_RECIPE (craft_shapeless_recipe_get_type())
G_DECLARE_FINAL_TYPE(CraftShapelessRecipe, craft_shapeless_recipe, CRAFT, SHAPELESS_RECIPE, CraftRecipe)

CraftRecipe *
craft_shapeless_recipe_new(
	const guint16 *ingredients,
	guint          n
);

#define CRAFT_TYPE_RECIPE_BOOK (craft_recipe_book_get_type())
G_DECLARE_FINAL_TYPE(CraftRecipeBook, craft_recipe_book, CRAFT, RECIPE_BOOK, GObject)

CraftRecipeBook *
craft_recipe_book_new(void);

CraftRecipeBook *
craft_recipe_book_load(
	CraftItemRegistry  *items,
	const gchar        *data_dir,
	GError            **error
);

void
craft_recipe_book_add(
	CraftRecipeBook *self,
	CraftRecipe     *recipe
);

void
craft_recipe_book_merge(
	CraftRecipeBook *self,
	CraftRecipeBook *other
);

guint
craft_recipe_book_get_count(
	CraftRecipeBook *self
);

CraftRecipe *
craft_recipe_book_find(
	CraftRecipeBook      *self,
	const CraftItemStack *grid,
	guint                 width
);

GHashTable *
craft_item_tags_load(
	CraftItemRegistry  *items,
	const gchar        *data_dir,
	GError            **error
);

G_END_DECLS

#endif /* CRAFT_RECIPE_H */
