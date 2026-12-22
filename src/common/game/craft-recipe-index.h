/* craft-recipe-index.h - every way an item is made, for the recipe book (0.45)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_RECIPE_INDEX_H
#define CRAFT_RECIPE_INDEX_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CraftRecipeKind:
 * @CRAFT_RECIPE_KIND_SHAPED: a crafting grid pattern
 * @CRAFT_RECIPE_KIND_SHAPELESS: crafting ingredients in any cells
 * @CRAFT_RECIPE_KIND_SMELT: a furnace
 * @CRAFT_RECIPE_KIND_MACHINE: a workshop machine (data/processing.yaml)
 * @CRAFT_RECIPE_KIND_REFINE: a refinery, distillation column or cracker
 *   (data/refining.yaml; amounts in mB)
 * @CRAFT_RECIPE_KIND_CHEMISTRY: the chemical plant (data/chemistry.yaml)
 * @CRAFT_RECIPE_KIND_FILL: a canister filled with a fluid at a tank or
 *   fuel pump
 * @CRAFT_RECIPE_KIND_TRADE: bought from a trader
 * @CRAFT_RECIPE_KIND_DROP: dropped by a block when it is dug
 * @CRAFT_RECIPE_KIND_GROW: harvested from a crop
 * @CRAFT_RECIPE_KIND_FOUND: found in the world (an ore, a fluid in a
 *   reservoir): a source, never crafted
 *
 * How a #CraftRecipeEntry makes its outputs.  Trades, drops, crops and
 * finds are *sources*: a crafting plan stops at them (raw materials).
 */
typedef enum
{
	CRAFT_RECIPE_KIND_SHAPED,
	CRAFT_RECIPE_KIND_SHAPELESS,
	CRAFT_RECIPE_KIND_SMELT,
	CRAFT_RECIPE_KIND_MACHINE,
	CRAFT_RECIPE_KIND_REFINE,
	CRAFT_RECIPE_KIND_CHEMISTRY,
	CRAFT_RECIPE_KIND_FILL,
	CRAFT_RECIPE_KIND_TRADE,
	CRAFT_RECIPE_KIND_DROP,
	CRAFT_RECIPE_KIND_GROW,
	CRAFT_RECIPE_KIND_FOUND
} CraftRecipeKind;

/**
 * CraftRecipePart:
 * @name: an item, block or fluid name, or `#tag` for any member of a tag
 * @count: how many (fluids: mB)
 *
 * One input or output of a recipe.
 */
typedef struct
{
	gchar *name;
	guint  count;
} CraftRecipePart;

/**
 * CraftRecipeEntry:
 * @index: its position in the index
 * @kind: how it is made
 * @station: the block, trader or crop it is made at or from ("inventory"
 *   for a 2 x 2 crafting recipe, "crafting_table" for a 3 x 3 one)
 * @station_label: what players read for @station
 * @width: a shaped recipe's pattern width (0 otherwise)
 * @height: a shaped recipe's pattern height
 * @cells: (array fixed-size=9): a shaped recipe's cells, row by row (an
 *   item, `#tag` or "" for empty)
 * @inputs: (element-type CraftRecipePart): what it uses up
 * @outputs: (element-type CraftRecipePart): what it makes
 * @seconds: how long one run takes (0: at once)
 * @chance: the chance the output comes out at all (1 for most)
 * @tool: a tool it needs and wears but does not use up ("" for none)
 * @note: extra text (where a source is found, a price)
 *
 * One way to make something.  Entries are immutable once in an index.
 */
typedef struct
{
	guint            index;
	CraftRecipeKind  kind;
	gchar           *station;
	gchar           *station_label;
	guint            width;
	guint            height;
	gchar           *cells[9];
	GPtrArray       *inputs;
	GPtrArray       *outputs;
	gdouble          seconds;
	gdouble          chance;
	gchar           *tool;
	gchar           *note;
} CraftRecipeEntry;

gboolean craft_recipe_kind_is_source (CraftRecipeKind kind);

#define CRAFT_TYPE_RECIPE_INDEX (craft_recipe_index_get_type())
G_DECLARE_FINAL_TYPE(CraftRecipeIndex, craft_recipe_index, CRAFT, RECIPE_INDEX, GObject)

CraftRecipeIndex *
craft_recipe_index_new(void);

gboolean
craft_recipe_index_load_dir(
	CraftRecipeIndex  *self,
	const gchar       *data_dir,
	gboolean           base,
	GError           **error
);

void
craft_recipe_index_finish(
	CraftRecipeIndex *self
);

guint
craft_recipe_index_get_count(
	CraftRecipeIndex *self
);

const CraftRecipeEntry *
craft_recipe_index_get(
	CraftRecipeIndex *self,
	guint             index
);

GPtrArray *
craft_recipe_index_making(
	CraftRecipeIndex *self,
	const gchar      *name
);

GPtrArray *
craft_recipe_index_using(
	CraftRecipeIndex *self,
	const gchar      *name
);

GPtrArray *
craft_recipe_index_tag_members(
	CraftRecipeIndex *self,
	const gchar      *tag
);

gboolean
craft_recipe_index_locked_by(
	CraftRecipeIndex  *self,
	const gchar       *name,
	const gchar      **node_id,
	const gchar      **node_name
);

GVariant *
craft_recipe_index_serialize(
	CraftRecipeIndex *self
);

CraftRecipeIndex *
craft_recipe_index_deserialize(
	GVariant  *variant,
	GError   **error
);

/**
 * CRAFT_RECIPE_INDEX_VARIANT_TYPE:
 *
 * The #GVariant type of craft_recipe_index_serialize(): the entries, the
 * tags and the research locks (item → node id and name).
 */
#define CRAFT_RECIPE_INDEX_VARIANT_TYPE "(a(ussuuasa(su)a(su)ddss)a{sas}a{s(ss)})"

gint
craft_recipe_search_score(
	const gchar *query,
	const gchar *name,
	const gchar *label
);

gchar *
craft_recipe_humanize(
	const gchar *name
);

/* ── crafting plans ─────────────────────────────────────────────────── */

/**
 * CraftRecipePlanRaw:
 * @name: a raw material (or an item with no recipe here)
 * @need: how many the plan needs in all
 * @have: how many of them the player has
 *
 * One line of a plan's shopping list.
 */
typedef struct
{
	gchar *name;
	guint  need;
	guint  have;
} CraftRecipePlanRaw;

/**
 * CraftRecipePlanStep:
 * @entry: the recipe (owned by the index)
 * @name: the output this step is for
 * @runs: how many times to run the recipe
 * @makes: how many of @name that gives
 * @ready: %TRUE when the player has every input for all @runs now
 * @locked: %TRUE when the tech tree still locks @name for the player
 *
 * One step of a plan, in crafting order (the goal last).
 */
typedef struct
{
	const CraftRecipeEntry *entry;
	gchar                  *name;
	guint                   runs;
	guint                   makes;
	gboolean                ready;
	gboolean                locked;
} CraftRecipePlanStep;

/**
 * CraftRecipePlan:
 * @goal: what the plan makes
 * @count: how many
 * @raw: (element-type CraftRecipePlanRaw): the shopping list, most
 *   missing first
 * @steps: (element-type CraftRecipePlanStep): the steps, inputs first
 * @done: %TRUE when the player already has @count of @goal
 *
 * Everything needed to make @count of @goal from what a player has.
 */
typedef struct
{
	gchar     *goal;
	guint      count;
	GPtrArray *raw;
	GPtrArray *steps;
	gboolean   done;
} CraftRecipePlan;

GType            craft_recipe_plan_get_type (void) G_GNUC_CONST;
#define CRAFT_TYPE_RECIPE_PLAN (craft_recipe_plan_get_type())

CraftRecipePlan *
craft_recipe_index_plan(
	CraftRecipeIndex *self,
	const gchar      *goal,
	guint             count,
	GHashTable       *have,
	GHashTable       *choices,
	GHashTable       *locked
);

CraftRecipePlan *
craft_recipe_plan_copy(
	const CraftRecipePlan *plan
);

void
craft_recipe_plan_free(
	CraftRecipePlan *plan
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftRecipePlan, craft_recipe_plan_free)

G_END_DECLS

#endif /* CRAFT_RECIPE_INDEX_H */
