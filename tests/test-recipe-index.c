/* test-recipe-index.c - the recipe book's index, search and crafting plans (0.45)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two kinds of index: the game's own data (every name it mentions must be
 * a real item, block or fluid; known chains must resolve sensibly) and
 * small hand-written data directories that pin the planner's rules down
 * (merging, cycles, choices, unpacking, what the player has, locks).
 */

#include <librecraft.h>

#include <glib/gstdio.h>
#include <string.h>

/* ── helpers ─────────────────────────────────────────────────────────── */

typedef struct
{
	LrgVoxelBlockRegistry *blocks;
	CraftItemRegistry     *items;
	CraftRecipeIndex      *index;
} Data;

static void
data_setup(
	Data          *d,
	gconstpointer  unused
){
	g_autoptr(GError) error = NULL;

	(void)unused;
	d->blocks = craft_blocks_load(NULL, &error);
	g_assert_no_error(error);
	d->items = craft_item_registry_load(d->blocks, NULL, &error);
	g_assert_no_error(error);
	d->index = craft_recipe_index_new();
	g_assert_true(craft_recipe_index_load_dir(d->index, NULL, TRUE, &error));
	g_assert_no_error(error);
	craft_recipe_index_finish(d->index);
}

static void
data_teardown(
	Data          *d,
	gconstpointer  unused
){
	(void)unused;
	g_clear_object(&d->index);
	g_clear_object(&d->items);
	g_clear_object(&d->blocks);
}

/* a data directory with the given files (path, content, ...; NULL ends) */
static gchar *
make_dir(
	const gchar *first,
	...
){
	g_autoptr(GError) error = NULL;
	gchar *dir = g_dir_make_tmp("craft-recipe-index-XXXXXX", &error);
	const gchar *path;
	va_list ap;

	g_assert_no_error(error);
	va_start(ap, first);
	for (path = first; path != NULL; path = va_arg(ap, const gchar *))
	{
		const gchar *content = va_arg(ap, const gchar *);
		g_autofree gchar *full = g_build_filename(dir, path, NULL);
		g_autofree gchar *parent = g_path_get_dirname(full);

		g_assert_cmpint(g_mkdir_with_parents(parent, 0700), ==, 0);
		g_assert_true(g_file_set_contents(full, content, -1, &error));
		g_assert_no_error(error);
	}
	va_end(ap);
	return dir;
}

static void
remove_dir(
	const gchar *dir
){
	g_autoptr(GFile) f = g_file_new_for_path(dir);
	g_autoptr(GFileEnumerator) en = NULL;
	GFileInfo *info;

	en = g_file_enumerate_children(f, G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_TYPE,
	                               G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);
	while (en != NULL && (info = g_file_enumerator_next_file(en, NULL, NULL)) != NULL)
	{
		g_autofree gchar *child = g_build_filename(dir, g_file_info_get_name(info), NULL);

		if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY)
			remove_dir(child);
		else
			g_unlink(child);
		g_object_unref(info);
	}
	g_rmdir(dir);
}

static CraftRecipeIndex *
index_of(
	const gchar *dir
){
	g_autoptr(GError) error = NULL;
	CraftRecipeIndex *idx = craft_recipe_index_new();

	g_assert_true(craft_recipe_index_load_dir(idx, dir, TRUE, &error));
	g_assert_no_error(error);
	craft_recipe_index_finish(idx);
	return idx;
}

static const CraftRecipePlanRaw *
raw_of(
	const CraftRecipePlan *p,
	const gchar           *name
){
	guint i;

	for (i = 0; i < p->raw->len; i++)
		if (g_strcmp0(((CraftRecipePlanRaw *)g_ptr_array_index(p->raw, i))->name, name) == 0)
			return g_ptr_array_index(p->raw, i);
	return NULL;
}

static const CraftRecipePlanStep *
step_of(
	const CraftRecipePlan *p,
	const gchar           *name
){
	guint i;

	for (i = 0; i < p->steps->len; i++)
		if (g_strcmp0(((CraftRecipePlanStep *)g_ptr_array_index(p->steps, i))->name, name) == 0)
			return g_ptr_array_index(p->steps, i);
	return NULL;
}

/* ── the game's own data ─────────────────────────────────────────────── */

/* every name the index mentions is an item, a tag or a fluid it makes or
 * finds; every recipe has an output; every item can be looked up */
static void
test_data_names(
	Data          *d,
	gconstpointer  unused
){
	g_autoptr(GHashTable) fluids = g_hash_table_new(g_str_hash, g_str_equal);
	guint n = craft_recipe_index_get_count(d->index);
	guint made = 0;
	guint i;
	guint k;

	(void)unused;
	g_assert_cmpuint(n, >, 300);
	/* the fluids: what refining makes, what is found in bulk, what fills */
	for (i = 0; i < n; i++)
	{
		const CraftRecipeEntry *e = craft_recipe_index_get(d->index, i);

		g_assert_cmpuint(e->index, ==, i);
		g_assert_cmpuint(e->outputs->len, >, 0);
		for (k = 0; k < e->outputs->len; k++)
			if (e->kind == CRAFT_RECIPE_KIND_REFINE || (e->kind == CRAFT_RECIPE_KIND_FOUND &&
			    ((CraftRecipePart *)g_ptr_array_index(e->outputs, k))->count >= 1000))
				g_hash_table_add(fluids, ((CraftRecipePart *)g_ptr_array_index(e->outputs, k))->name);
		for (k = 0; k < e->inputs->len; k++)
			if (e->kind == CRAFT_RECIPE_KIND_REFINE || e->kind == CRAFT_RECIPE_KIND_FILL ||
			    e->kind == CRAFT_RECIPE_KIND_CHEMISTRY)
			{
				const gchar *name = ((CraftRecipePart *)g_ptr_array_index(e->inputs, k))->name;

				if (craft_item_registry_lookup(d->items, name) == CRAFT_ITEM_NONE)
					g_hash_table_add(fluids, (gpointer)name);
			}
	}
	for (i = 0; i < n; i++)
	{
		const CraftRecipeEntry *e = craft_recipe_index_get(d->index, i);
		GPtrArray *lists[2] = { e->inputs, e->outputs };
		guint l;

		for (l = 0; l < 2; l++)
			for (k = 0; k < lists[l]->len; k++)
			{
				const gchar *name = ((CraftRecipePart *)g_ptr_array_index(lists[l], k))->name;

				if (name[0] == '#')
				{
					g_assert_nonnull(craft_recipe_index_tag_members(d->index, name));
					continue;
				}
				if (craft_item_registry_lookup(d->items, name) == CRAFT_ITEM_NONE && !g_hash_table_contains(fluids, name))
					g_error("recipe %u (%s at %s) names \"%s\": no item, block or fluid of that name", i,
					        ((CraftRecipePart *)g_ptr_array_index(e->outputs, 0))->name, e->station, name);
			}
	}
	/* every item the crafting files make is in the index */
	for (i = 1; i < craft_item_registry_get_count(d->items); i++)
	{
		const CraftItemDef *def = craft_item_registry_get(d->items, (guint16)i);

		if (craft_recipe_index_making(d->index, def->name) != NULL)
			made++;
	}
	g_assert_cmpuint(made, >, craft_item_registry_get_count(d->items) / 2);
}

/* a bed can be had by the first night: of the wool of three sheep (0.97) */
static void
test_data_bed(
	Data          *d,
	gconstpointer  unused
){
	GPtrArray *ways = craft_recipe_index_making(d->index, "bed");
	gboolean wool = FALSE;
	gboolean hay = FALSE;
	guint i;
	guint k;

	(void)unused;
	g_assert_nonnull(ways);
	for (i = 0; i < ways->len; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(ways, i);

		for (k = 0; k < e->inputs->len; k++)
		{
			const CraftRecipePart *part = g_ptr_array_index(e->inputs, k);

			wool |= g_strcmp0(part->name, "wool") == 0 && part->count == 3;
			hay |= g_strcmp0(part->name, "hay_bale") == 0 && part->count == 3;
		}
	}
	g_assert_true(wool);
	g_assert_true(hay);
	/* with the wool in the bag the plan is the wool, not 27 wheat, whichever
	 * way takes fewer steps; and with nothing in it there is a plan as well */
	{
		g_autoptr(GHashTable) have = g_hash_table_new(g_str_hash, g_str_equal);
		g_autoptr(CraftRecipePlan) ready = NULL;
		g_autoptr(CraftRecipePlan) none = NULL;
		const CraftRecipePlanStep *s;

		g_hash_table_insert(have, (gpointer)"wool", GUINT_TO_POINTER(3));
		/* (planks of two kinds are three planks) */
		g_hash_table_insert(have, (gpointer)"oak_planks", GUINT_TO_POINTER(2));
		g_hash_table_insert(have, (gpointer)"birch_planks", GUINT_TO_POINTER(1));
		ready = craft_recipe_index_plan(d->index, "bed", 1, have, NULL, NULL);
		g_assert_cmpuint(ready->steps->len, ==, 1);
		s = g_ptr_array_index(ready->steps, 0);
		g_assert_cmpstr(s->name, ==, "bed");
		g_assert_true(s->ready);
		g_hash_table_insert(have, (gpointer)"wool", GUINT_TO_POINTER(2));
		none = craft_recipe_index_plan(d->index, "bed", 1, have, NULL, NULL);
		g_assert_cmpuint(none->raw->len, >, 0);
	}
}

/* (0.123) what is grown is grown: a nitre bed takes wheat, not the hay bale
 * that nine wheat make */
static void
test_grown(
	Data          *d,
	gconstpointer  data
){
	g_autoptr(CraftRecipePlan) p = craft_recipe_index_plan(d->index, "nitre_bed", 1, NULL, NULL, NULL);
	gboolean wheat = FALSE;
	guint i;

	(void)data;
	g_assert_nonnull(p);
	for (i = 0; i < p->raw->len; i++)
	{
		const CraftRecipePlanRaw *r = g_ptr_array_index(p->raw, i);

		g_assert_cmpstr(r->name, !=, "hay_bale");
		wheat |= g_strcmp0(r->name, "wheat") == 0 && r->need == 1;
	}
	g_assert_true(wheat);
}

static void
test_data_kinds(
	Data          *d,
	gconstpointer  unused
){
	guint seen[CRAFT_RECIPE_KIND_FOUND + 1] = { 0 };
	guint i;

	(void)unused;
	for (i = 0; i < craft_recipe_index_get_count(d->index); i++)
		seen[craft_recipe_index_get(d->index, i)->kind]++;
	/* the game has every kind of source and recipe */
	for (i = 0; i <= CRAFT_RECIPE_KIND_FOUND; i++)
		if (seen[i] == 0)
			g_error("no recipe of kind %u in the game's data", i);
	/* a few known ones */
	{
		GPtrArray *glass = craft_recipe_index_making(d->index, "glass");
		GPtrArray *iron = craft_recipe_index_making(d->index, "iron_ore");
		GPtrArray *gas = craft_recipe_index_making(d->index, "gasoline_canister");
		gboolean smelt = FALSE;
		gboolean fill = FALSE;

		for (i = 0; glass != NULL && i < glass->len; i++)
			smelt |= ((CraftRecipeEntry *)g_ptr_array_index(glass, i))->kind == CRAFT_RECIPE_KIND_SMELT;
		g_assert_true(smelt);
		/* (0.128) each takes as long in the book as in the furnace */
		for (i = 0; i < craft_recipe_index_get_count(d->index); i++)
		{
			const CraftRecipeEntry *e = craft_recipe_index_get(d->index, i);
			const gchar *out = (e->outputs->len > 0) ? ((CraftRecipePart *)g_ptr_array_index(e->outputs, 0))->name : "";

			if (e->kind != CRAFT_RECIPE_KIND_SMELT)
				continue;
			if (strcmp(out, "steel_ingot") == 0)
				g_assert_cmpfloat(e->seconds, ==, 30.0);
			if (strcmp(out, "cooked_beef") == 0)
				g_assert_cmpfloat(e->seconds, ==, 5.0);
			if (strcmp(out, "glass") == 0)
				g_assert_cmpfloat(e->seconds, ==, 10.0);
		}
		g_assert_nonnull(iron);
		g_assert_cmpint(((CraftRecipeEntry *)g_ptr_array_index(iron, 0))->kind, ==, CRAFT_RECIPE_KIND_FOUND);
		g_assert_nonnull(strstr(((CraftRecipeEntry *)g_ptr_array_index(iron, 0))->note, "overworld"));
		for (i = 0; gas != NULL && i < gas->len; i++)
			fill |= ((CraftRecipeEntry *)g_ptr_array_index(gas, i))->kind == CRAFT_RECIPE_KIND_FILL;
		g_assert_true(fill);
	}
	/* research locks come from research.yaml */
	{
		const gchar *id = NULL;
		const gchar *name = NULL;

		g_assert_true(craft_recipe_index_locked_by(d->index, "musket", &id, &name));
		g_assert_cmpstr(id, ==, "powder");
		g_assert_cmpstr(name, ==, "Black powder");
		g_assert_false(craft_recipe_index_locked_by(d->index, "stick", NULL, NULL));
	}
}

static void
test_data_uses(
	Data          *d,
	gconstpointer  unused
){
	GPtrArray *uses = craft_recipe_index_using(d->index, "oak_planks");
	gboolean stick = FALSE;
	guint i;

	(void)unused;
	/* #planks recipes count as using oak planks */
	g_assert_nonnull(uses);
	for (i = 0; i < uses->len; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(uses, i);

		if (g_strcmp0(((CraftRecipePart *)g_ptr_array_index(e->outputs, 0))->name, "stick") == 0)
			stick = TRUE;
	}
	g_assert_true(stick);
	/* a dug block is not a use of it */
	uses = craft_recipe_index_using(d->index, "gravel");
	for (i = 0; uses != NULL && i < uses->len; i++)
		g_assert_cmpint(((CraftRecipeEntry *)g_ptr_array_index(uses, i))->kind, !=, CRAFT_RECIPE_KIND_DROP);
}

/* the bolt rifle down to the ground: ores and logs, never a steel block,
 * the rifle last, each intermediate once */
static void
test_data_plan(
	Data          *d,
	gconstpointer  unused
){
	g_autoptr(CraftRecipePlan) p = craft_recipe_index_plan(d->index, "bolt_rifle", 1, NULL, NULL, NULL);
	g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
	const CraftRecipePlanStep *last;
	guint i;

	(void)unused;
	g_assert_false(p->done);
	g_assert_cmpuint(p->steps->len, >=, 5);
	last = g_ptr_array_index(p->steps, p->steps->len - 1);
	g_assert_cmpstr(last->name, ==, "bolt_rifle");
	g_assert_cmpuint(last->runs, ==, 1);
	g_assert_null(raw_of(p, "steel_block"));
	g_assert_nonnull(raw_of(p, "raw_iron"));
	for (i = 0; i < p->raw->len; i++)
	{
		const CraftRecipePlanRaw *r = g_ptr_array_index(p->raw, i);

		g_assert_cmpuint(r->need, >, 0);
		g_assert_cmpuint(r->have, ==, 0);
	}
	for (i = 0; i < p->steps->len; i++)
	{
		const CraftRecipePlanStep *s = g_ptr_array_index(p->steps, i);

		g_assert_false(g_hash_table_contains(seen, s->name));
		g_hash_table_add(seen, s->name);
		g_assert_false(s->ready);
		g_assert_cmpuint(s->makes, >=, s->runs);
	}
	/* holding the parts skips everything under them */
	{
		g_autoptr(GHashTable) have = g_hash_table_new(g_str_hash, g_str_equal);
		g_autoptr(CraftRecipePlan) q = NULL;

		g_hash_table_insert(have, "rifle_scope", GUINT_TO_POINTER(1));
		g_hash_table_insert(have, "gun_barrel", GUINT_TO_POINTER(1));
		g_hash_table_insert(have, "gun_receiver", GUINT_TO_POINTER(1));
		g_hash_table_insert(have, "gun_stock", GUINT_TO_POINTER(1));
		q = craft_recipe_index_plan(d->index, "bolt_rifle", 1, have, NULL, NULL);
		g_assert_cmpuint(q->steps->len, ==, 1);
		g_assert_true(((CraftRecipePlanStep *)g_ptr_array_index(q->steps, 0))->ready);
		g_assert_cmpuint(q->raw->len, ==, 0);
	}
}

/* ── the planner's rules on small data ───────────────────────────────── */

/* a needs 2 b + c; c needs 1 b; b is raw: three b in all, c made once */
static void
test_plan_merge(void)
{
	g_autofree gchar *dir = make_dir(
		"recipes/t.yaml",
		"recipes:\n"
		"  - { type: shapeless, ingredients: [b, b, c], result: a }\n"
		"  - { type: shapeless, ingredients: [b], result: c }\n",
		NULL);
	g_autoptr(CraftRecipeIndex) idx = index_of(dir);
	g_autoptr(CraftRecipePlan) p = craft_recipe_index_plan(idx, "a", 2, NULL, NULL, NULL);

	g_assert_cmpuint(p->steps->len, ==, 2);
	g_assert_cmpstr(((CraftRecipePlanStep *)g_ptr_array_index(p->steps, 0))->name, ==, "c");
	g_assert_cmpuint(step_of(p, "c")->runs, ==, 2);
	g_assert_cmpuint(step_of(p, "a")->runs, ==, 2);
	g_assert_cmpuint(raw_of(p, "b")->need, ==, 6);
	remove_dir(dir);
}

/* what the player has is used first, at every level */
static void
test_plan_have(void)
{
	g_autofree gchar *dir = make_dir(
		"recipes/t.yaml",
		"recipes:\n"
		"  - { type: shapeless, ingredients: [b, c], result: a }\n"
		"  - { type: shapeless, ingredients: [d, d], result: c, count: 2 }\n",
		NULL);
	g_autoptr(CraftRecipeIndex) idx = index_of(dir);
	g_autoptr(GHashTable) have = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(CraftRecipePlan) p = NULL;
	g_autoptr(CraftRecipePlan) done = NULL;

	g_hash_table_insert(have, "b", GUINT_TO_POINTER(5));
	g_hash_table_insert(have, "c", GUINT_TO_POINTER(1));
	g_hash_table_insert(have, "d", GUINT_TO_POINTER(1));
	/* 4 a: 4 b (have 5), 4 c (have 1: 3 more, 2 runs of 2), 4 d (have 1) */
	p = craft_recipe_index_plan(idx, "a", 4, have, NULL, NULL);
	g_assert_cmpuint(step_of(p, "c")->runs, ==, 2);
	g_assert_cmpuint(step_of(p, "c")->makes, ==, 4);
	g_assert_false(step_of(p, "c")->ready);
	g_assert_cmpuint(raw_of(p, "b")->need, ==, 4);
	g_assert_cmpuint(raw_of(p, "b")->have, ==, 4);
	g_assert_cmpuint(raw_of(p, "d")->need, ==, 4);
	g_assert_cmpuint(raw_of(p, "d")->have, ==, 1);
	/* the most missing first */
	g_assert_cmpstr(((CraftRecipePlanRaw *)g_ptr_array_index(p->raw, 0))->name, ==, "d");
	/* already holding enough: done */
	g_hash_table_insert(have, "a", GUINT_TO_POINTER(3));
	done = craft_recipe_index_plan(idx, "a", 3, have, NULL, NULL);
	g_assert_true(done->done);
	g_assert_cmpuint(done->steps->len, ==, 0);
	remove_dir(dir);
}

/* p and q are made from each other: the loop is broken (one of them is
 * raw) and the plan ends */
static void
test_plan_cycle(void)
{
	g_autofree gchar *dir = make_dir(
		"recipes/t.yaml",
		"recipes:\n"
		"  - { type: shapeless, ingredients: [q], result: p }\n"
		"  - { type: shapeless, ingredients: [p], result: q }\n"
		"  - { type: shapeless, ingredients: [p, x], result: goal }\n",
		NULL);
	g_autoptr(CraftRecipeIndex) idx = index_of(dir);
	g_autoptr(CraftRecipePlan) plan = craft_recipe_index_plan(idx, "goal", 1, NULL, NULL, NULL);

	g_assert_nonnull(raw_of(plan, "x"));
	g_assert_true(raw_of(plan, "p") != NULL || raw_of(plan, "q") != NULL);
	g_assert_cmpstr(((CraftRecipePlanStep *)g_ptr_array_index(plan->steps, plan->steps->len - 1))->name, ==, "goal");
	remove_dir(dir);
}

/* ingots are smelted from ore, not unpacked from a block made of ingots */
static void
test_plan_unpack(void)
{
	g_autofree gchar *dir = make_dir(
		"recipes/t.yaml",
		"recipes:\n"
		"  - { type: shapeless, ingredients: [ingot, ingot, ingot, ingot, ingot, ingot, ingot, ingot, ingot], result: block }\n"
		"  - { type: shapeless, ingredients: [block], result: ingot, count: 9 }\n"
		"  - { type: shapeless, ingredients: [ingot, ingot], result: tool }\n",
		"smelting.yaml",
		"smelting:\n"
		"  - { input: ore, result: ingot }\n",
		NULL);
	g_autoptr(CraftRecipeIndex) idx = index_of(dir);
	g_autoptr(CraftRecipePlan) p = craft_recipe_index_plan(idx, "tool", 1, NULL, NULL, NULL);

	g_assert_null(raw_of(p, "block"));
	g_assert_cmpuint(raw_of(p, "ore")->need, ==, 2);
	g_assert_cmpint(step_of(p, "ingot")->entry->kind, ==, CRAFT_RECIPE_KIND_SMELT);
	remove_dir(dir);
}

/* the player's pick wins; a pick that does not make the item is ignored */
static void
test_plan_choices(void)
{
	g_autofree gchar *dir = make_dir(
		"recipes/t.yaml",
		"recipes:\n"
		"  - { type: shapeless, ingredients: [m], result: x }\n"
		"  - { type: shapeless, ingredients: [n, n], result: x }\n"
		"  - { type: shapeless, ingredients: [x], result: y }\n",
		NULL);
	g_autoptr(CraftRecipeIndex) idx = index_of(dir);
	g_autoptr(GHashTable) choices = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(CraftRecipePlan) a = craft_recipe_index_plan(idx, "y", 1, NULL, NULL, NULL);
	g_autoptr(CraftRecipePlan) b = NULL;
	g_autoptr(CraftRecipePlan) c = NULL;
	GPtrArray *making = craft_recipe_index_making(idx, "x");

	g_assert_nonnull(raw_of(a, "m"));
	g_hash_table_insert(choices, "x", GUINT_TO_POINTER(((CraftRecipeEntry *)g_ptr_array_index(making, 1))->index + 1));
	b = craft_recipe_index_plan(idx, "y", 1, NULL, choices, NULL);
	g_assert_cmpuint(raw_of(b, "n")->need, ==, 2);
	g_assert_null(raw_of(b, "m"));
	/* the entry for y is no way to make x: the default is used */
	g_hash_table_insert(choices, "x", GUINT_TO_POINTER(((CraftRecipeEntry *)g_ptr_array_index(craft_recipe_index_making(idx, "y"), 0))->index + 1));
	c = craft_recipe_index_plan(idx, "y", 1, NULL, choices, NULL);
	g_assert_nonnull(raw_of(c, "m"));
	remove_dir(dir);
}

/* tags: the member the player has most of; locked steps flagged; tools once */
static void
test_plan_tags_locks_tools(void)
{
	g_autofree gchar *dir = make_dir(
		"tags.yaml",
		"tags:\n"
		"  wood: [pine, birch]\n",
		"recipes/t.yaml",
		"recipes:\n"
		"  - { type: shaped, pattern: [\"W\", \"W\"], key: { W: \"#wood\" }, result: rod }\n",
		"processing.yaml",
		"machines:\n"
		"  - { block: lathe, label: \"Lathe\", inputs: 1, power: electric, tool: true }\n"
		"recipes:\n"
		"  - { machine: lathe, in: { rod: 1 }, tool: chisel, out: peg, count: 1, seconds: 4 }\n",
		"research.yaml",
		"nodes:\n"
		"  - { id: carving, name: \"Carving\", unlocks: [peg] }\n",
		NULL);
	g_autoptr(CraftRecipeIndex) idx = index_of(dir);
	g_autoptr(GHashTable) have = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GHashTable) locked = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(CraftRecipePlan) p = NULL;
	const CraftRecipeEntry *lathe;

	g_hash_table_insert(have, "birch", GUINT_TO_POINTER(9));
	g_hash_table_add(locked, "peg");
	p = craft_recipe_index_plan(idx, "peg", 3, have, NULL, locked);
	/* the shaped rod keeps its tag in its cells */
	g_assert_cmpstr(step_of(p, "rod")->entry->cells[0], ==, "#wood");
	g_assert_cmpuint(raw_of(p, "birch")->need, ==, 6);
	g_assert_null(raw_of(p, "pine"));
	g_assert_true(step_of(p, "rod")->ready);
	g_assert_cmpuint(raw_of(p, "chisel")->need, ==, 1);
	g_assert_true(step_of(p, "peg")->locked);
	g_assert_false(step_of(p, "rod")->locked);
	lathe = step_of(p, "peg")->entry;
	g_assert_cmpstr(lathe->station_label, ==, "Lathe");
	g_assert_cmpstr(lathe->tool, ==, "chisel");
	g_assert_cmpfloat(lathe->seconds, ==, 4.0);
	g_assert_true(craft_recipe_index_locked_by(idx, "peg", NULL, NULL));
	/* (0.97) two of one wood and two of the other are four of wood: six are
	 * wanted, two are missing, and four are enough for two rods */
	g_hash_table_insert(have, "birch", GUINT_TO_POINTER(2));
	g_hash_table_insert(have, "pine", GUINT_TO_POINTER(2));
	{
		g_autoptr(CraftRecipePlan) six = craft_recipe_index_plan(idx, "rod", 3, have, NULL, NULL);
		g_autoptr(CraftRecipePlan) four = craft_recipe_index_plan(idx, "rod", 2, have, NULL, NULL);
		guint missing = 0;
		guint i;

		for (i = 0; i < six->raw->len; i++)
		{
			const CraftRecipePlanRaw *r = g_ptr_array_index(six->raw, i);

			missing += r->need - r->have;
		}
		g_assert_cmpuint(missing, ==, 2);
		g_assert_false(step_of(six, "rod")->ready);
		g_assert_true(step_of(four, "rod")->ready);
		for (i = 0; i < four->raw->len; i++)
			g_assert_cmpuint(((CraftRecipePlanRaw *)g_ptr_array_index(four->raw, i))->need, ==,
			                 ((CraftRecipePlanRaw *)g_ptr_array_index(four->raw, i))->have);
	}
	remove_dir(dir);
}

/* ── search, names and the wire ──────────────────────────────────────── */

/* what a window calls a thing is what the inventory and the recipe book call
 * it (0.97) */
static void
test_labels(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(blocks, NULL, NULL);
	g_autoptr(CraftComputeTable) compute = craft_compute_table_load(NULL, items, blocks, &error);
	g_autoptr(CraftVehicleTable) vehicles = craft_vehicle_table_load(NULL, NULL);
	guint n = 0;
	guint i;

	g_assert_no_error(error);
	for (i = 1; i < craft_item_registry_get_count(items); i++)
	{
		const CraftItemDef *d = craft_item_registry_get(items, (guint16)i);
		const CraftGearSpec *gear = craft_compute_table_get_gear(compute, (guint16)i);
		const CraftRackSpec *rack;
		const CraftCoolerSpec *cooler;
		const CraftVehicleSpec *vehicle;
		g_autofree gchar *label = NULL;
		guint16 block;

		if (d == NULL)
			continue;
		label = craft_recipe_humanize(d->name);
		block = lrg_voxel_block_registry_lookup(blocks, d->name);
		rack = (block != LRG_VOXEL_AIR) ? craft_compute_table_get_rack(compute, block) : NULL;
		cooler = (block != LRG_VOXEL_AIR) ? craft_compute_table_get_cooler(compute, block) : NULL;
		vehicle = craft_vehicle_table_lookup(vehicles, d->name);
		if (gear != NULL)
			g_assert_cmpstr(label, ==, gear->label);
		if (rack != NULL)
			g_assert_cmpstr(label, ==, rack->label);
		if (cooler != NULL)
			g_assert_cmpstr(label, ==, cooler->label);
		if (vehicle != NULL)
			g_assert_cmpstr(label, ==, vehicle->label);
		n += gear != NULL || rack != NULL || cooler != NULL || vehicle != NULL;
	}
	g_assert_cmpuint(n, >, 40);
}

static void
test_search(void)
{
	g_autofree gchar *h = craft_recipe_humanize("round_9mm_fmj");
	g_autofree gchar *t = craft_recipe_humanize("#planks");

	g_assert_cmpstr(h, ==, "9mm FMJ round");
	g_assert_cmpstr(t, ==, "Any planks");
	/* empty matches all; exact beats prefix beats substring beats letters */
	g_assert_cmpint(craft_recipe_search_score("", "stone", "Stone"), ==, 0);
	g_assert_cmpint(craft_recipe_search_score("stone", "stone", "Stone"), >,
	                craft_recipe_search_score("stone", "stone_bricks", "Stone bricks"));
	g_assert_cmpint(craft_recipe_search_score("stone", "stone_bricks", "Stone bricks"), >,
	                craft_recipe_search_score("stone", "cobblestone", "Cobblestone"));
	g_assert_cmpint(craft_recipe_search_score("stone", "cobblestone", "Cobblestone"), >,
	                craft_recipe_search_score("stne", "cobblestone", "Cobblestone"));
	/* punctuation and case blind: "9mm" and "9 MM" find round_9mm_fmj */
	g_assert_cmpint(craft_recipe_search_score("9mm", "round_9mm_fmj", "9mm FMJ round"), >, 0);
	g_assert_cmpint(craft_recipe_search_score("9 MM", "round_9mm_fmj", "9mm FMJ round"), >, 0);
	/* several words, in any order */
	g_assert_cmpint(craft_recipe_search_score("fmj 9mm", "round_9mm_fmj", "9mm FMJ round"), >=, 500);
	/* one typo in a longer word */
	g_assert_cmpint(craft_recipe_search_score("pickaxw", "iron_pickaxe", "Iron pickaxe"), >, 0);
	g_assert_cmpint(craft_recipe_search_score("zzzz", "iron_pickaxe", "Iron pickaxe"), ==, -1);
	g_assert_cmpint(craft_recipe_search_score("ab", "iron_pickaxe", "Iron pickaxe"), ==, -1);
}

static void
test_wire(
	Data          *d,
	gconstpointer  unused
){
	g_autoptr(GVariant) v = g_variant_ref_sink(craft_recipe_index_serialize(d->index));
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftRecipeIndex) back = NULL;
	guint i;

	(void)unused;
	g_assert_true(g_variant_is_of_type(v, G_VARIANT_TYPE(CRAFT_RECIPE_INDEX_VARIANT_TYPE)));
	back = craft_recipe_index_deserialize(v, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(craft_recipe_index_get_count(back), ==, craft_recipe_index_get_count(d->index));
	for (i = 0; i < craft_recipe_index_get_count(back); i += 37)
	{
		const CraftRecipeEntry *a = craft_recipe_index_get(d->index, i);
		const CraftRecipeEntry *b = craft_recipe_index_get(back, i);
		guint c;

		g_assert_cmpint(a->kind, ==, b->kind);
		g_assert_cmpstr(a->station, ==, b->station);
		g_assert_cmpuint(a->width, ==, b->width);
		g_assert_cmpuint(a->inputs->len, ==, b->inputs->len);
		g_assert_cmpuint(a->outputs->len, ==, b->outputs->len);
		for (c = 0; a->width > 0 && c < 9; c++)
			g_assert_cmpstr(a->cells[c] != NULL ? a->cells[c] : "", ==, b->cells[c]);
		g_assert_cmpstr(a->note, ==, b->note);
	}
	g_assert_nonnull(craft_recipe_index_tag_members(back, "planks"));
	g_assert_true(craft_recipe_index_locked_by(back, "musket", NULL, NULL));
	/* the plan from the copy is the plan from the original */
	{
		g_autoptr(CraftRecipePlan) p1 = craft_recipe_index_plan(d->index, "bolt_rifle", 1, NULL, NULL, NULL);
		g_autoptr(CraftRecipePlan) p2 = craft_recipe_index_plan(back, "bolt_rifle", 1, NULL, NULL, NULL);

		g_assert_cmpuint(p1->steps->len, ==, p2->steps->len);
		g_assert_cmpuint(p1->raw->len, ==, p2->raw->len);
	}
}

/* a hostile server's index is refused whole */
static void
test_wire_malformed(void)
{
	static const gchar *const bad[] = {
		/* an unknown kind */
		"([(uint32 99, 'x', 'X', uint32 0, uint32 0, @as [], @a(su) [], [('a', uint32 1)], 0.0, 1.0, '', '')], @a{sas} {}, @a{s(ss)} {})",
		/* a 4-wide pattern */
		"([(uint32 0, 'x', 'X', uint32 4, uint32 1, ['', '', '', '', '', '', '', '', ''], @a(su) [], [('a', uint32 1)], 0.0, 1.0, '', '')], @a{sas} {}, @a{s(ss)} {})",
		/* a pattern with too few cells */
		"([(uint32 0, 'x', 'X', uint32 1, uint32 1, ['a'], @a(su) [], [('a', uint32 1)], 0.0, 1.0, '', '')], @a{sas} {}, @a{s(ss)} {})",
		/* no output */
		"([(uint32 2, 'x', 'X', uint32 0, uint32 0, @as [], @a(su) [], @a(su) [], 0.0, 1.0, '', '')], @a{sas} {}, @a{s(ss)} {})",
		/* a control character in a name */
		"([(uint32 2, 'x', 'X', uint32 0, uint32 0, @as [], @a(su) [], [('a\\nb', uint32 1)], 0.0, 1.0, '', '')], @a{sas} {}, @a{s(ss)} {})",
		/* a negative time and a chance over one */
		"([(uint32 2, 'x', 'X', uint32 0, uint32 0, @as [], @a(su) [], [('a', uint32 1)], -1.0, 1.0, '', '')], @a{sas} {}, @a{s(ss)} {})",
		"([(uint32 2, 'x', 'X', uint32 0, uint32 0, @as [], @a(su) [], [('a', uint32 1)], 1.0, 2.0, '', '')], @a{sas} {}, @a{s(ss)} {})",
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(GVariant) v = g_variant_ref_sink(g_variant_new_parsed(bad[i]));
		g_autoptr(CraftRecipeIndex) idx = craft_recipe_index_deserialize(v, &error);

		g_assert_null(idx);
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL);
	}
	/* the wrong type altogether */
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(GVariant) v = g_variant_ref_sink(g_variant_new_string("recipes"));

		g_assert_null(craft_recipe_index_deserialize(v, &error));
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL);
	}
}

/* builds an index variant of @n entries: entry i makes "n<i>" from
 * "n<i+1>" (a chain @n deep), with @tags tags of @members members each
 * and every entry also taking @tag_inputs of those tags */
static GVariant *
hostile_index(
	guint n,
	guint tags,
	guint members,
	guint tag_inputs
){
	GVariantBuilder entries;
	GVariantBuilder tagb;
	guint i;
	guint k;

	g_variant_builder_init(&entries, G_VARIANT_TYPE("a(ussuuasa(su)a(su)ddss)"));
	for (i = 0; i < n; i++)
	{
		GVariantBuilder ins;
		GVariantBuilder outs;
		g_autofree gchar *in = g_strdup_printf("n%u", i + 1);
		g_autofree gchar *out = g_strdup_printf("n%u", i);

		g_variant_builder_init(&ins, G_VARIANT_TYPE("a(su)"));
		g_variant_builder_add(&ins, "(su)", in, 1);
		for (k = 0; k < tag_inputs && k < tags; k++)
		{
			g_autofree gchar *t = g_strdup_printf("#t%u", k);

			g_variant_builder_add(&ins, "(su)", t, 1);
		}
		g_variant_builder_init(&outs, G_VARIANT_TYPE("a(su)"));
		g_variant_builder_add(&outs, "(su)", out, 1);
		g_variant_builder_add(&entries, "(ussuu@as@a(su)@a(su)ddss)", (guint32)CRAFT_RECIPE_KIND_SHAPELESS, "inventory",
		                      "Inventory grid", 0, 0, g_variant_new_array(G_VARIANT_TYPE_STRING, NULL, 0),
		                      g_variant_builder_end(&ins), g_variant_builder_end(&outs), 0.0, 1.0, "", "");
	}
	g_variant_builder_init(&tagb, G_VARIANT_TYPE("a{sas}"));
	for (i = 0; i < tags; i++)
	{
		GVariantBuilder mb;
		g_autofree gchar *t = g_strdup_printf("t%u", i);

		g_variant_builder_init(&mb, G_VARIANT_TYPE("as"));
		for (k = 0; k < members; k++)
		{
			g_autofree gchar *m = g_strdup_printf("m%u", k);

			g_variant_builder_add(&mb, "s", m);
		}
		g_variant_builder_add(&tagb, "{s@as}", t, g_variant_builder_end(&mb));
	}
	return g_variant_ref_sink(g_variant_new("(@a(ussuuasa(su)a(su)ddss)@a{sas}@a{s(ss)})", g_variant_builder_end(&entries),
	                                        g_variant_builder_end(&tagb), g_variant_new_array(G_VARIANT_TYPE("{s(ss)}"), NULL, 0)));
}

/* a hostile server cannot hang or crash the client through its index:
 * deep chains plan quickly (raw past the depth limit), a huge tag fan-out
 * is refused before it is built, counts and pattern sizes are bounded */
static void
test_wire_hostile(void)
{
	/* a chain 20000 deep: accepted, and planning it stops at the limit */
	{
		g_autoptr(GVariant) v = hostile_index(20000, 0, 0, 0);
		g_autoptr(GError) error = NULL;
		g_autoptr(CraftRecipeIndex) idx = craft_recipe_index_deserialize(v, &error);
		g_autoptr(CraftRecipePlan) p = NULL;

		g_assert_no_error(error);
		p = craft_recipe_index_plan(idx, "n0", 1, NULL, NULL, NULL);
		g_assert_cmpuint(p->steps->len, <=, 300);
		g_assert_cmpuint(p->raw->len, ==, 1);
	}
	/* 4000 entries each taking 64 tags of 1000 members: refused whole */
	{
		g_autoptr(GVariant) v = hostile_index(4000, 64, 1000, 63);
		g_autoptr(GError) error = NULL;
		g_autoptr(CraftRecipeIndex) idx = craft_recipe_index_deserialize(v, &error);

		g_assert_null(idx);
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL);
	}
	/* a count past the limit, and a pattern with a width but no height */
	{
		static const gchar *const bad[] = {
			"([(uint32 2, 'x', 'X', uint32 0, uint32 0, @as [], [('a', uint32 4000000000)], [('b', uint32 1)], 0.0, 1.0, '', '')], @a{sas} {}, @a{s(ss)} {})",
			"([(uint32 0, 'x', 'X', uint32 2, uint32 0, ['', '', '', '', '', '', '', '', ''], @a(su) [], [('b', uint32 1)], 0.0, 1.0, '', '')], @a{sas} {}, @a{s(ss)} {})",
		};
		guint i;

		for (i = 0; i < G_N_ELEMENTS(bad); i++)
		{
			g_autoptr(GError) error = NULL;
			g_autoptr(GVariant) v = g_variant_ref_sink(g_variant_new_parsed(bad[i]));

			g_assert_null(craft_recipe_index_deserialize(v, &error));
			g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL);
		}
	}
	/* big counts that are allowed never wrap a plan into "nothing needed" */
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(GVariant) v = g_variant_ref_sink(g_variant_new_parsed(
			"([(uint32 2, 'x', 'X', uint32 0, uint32 0, @as [], [('a', uint32 1000000)], [('b', uint32 1)], 0.0, 1.0, '', ''),"
			"  (uint32 2, 'x', 'X', uint32 0, uint32 0, @as [], [('b', uint32 1000000)], [('c', uint32 1)], 0.0, 1.0, '', '')],"
			" @a{sas} {}, @a{s(ss)} {})"));
		g_autoptr(CraftRecipeIndex) idx = craft_recipe_index_deserialize(v, &error);
		g_autoptr(CraftRecipePlan) p = NULL;

		g_assert_no_error(error);
		p = craft_recipe_index_plan(idx, "c", 5000, NULL, NULL, NULL);
		g_assert_cmpuint(raw_of(p, "a")->need, ==, G_MAXUINT);
	}
}

/* the RECIPES and RECIPE_FILL packets carry their bodies */
static void
test_packets(
	Data          *d,
	gconstpointer  unused
){
	g_autoptr(CraftPacket) recipes = NULL;
	g_autoptr(CraftPacket) fill = NULL;
	const gchar *cells[] = { "oak_planks", "", "", "oak_planks", NULL };

	(void)unused;
	recipes = craft_packet_new(CRAFT_PACKET_RECIPES, g_variant_new("(@" CRAFT_RECIPE_INDEX_VARIANT_TYPE ")",
	                                                               craft_recipe_index_serialize(d->index)));
	g_assert_nonnull(recipes);
	fill = craft_packet_new_printf(CRAFT_PACKET_RECIPE_FILL, "(^asb)", cells, TRUE);
	g_assert_nonnull(fill);
	g_assert_cmpstr(craft_packet_type_get_signature(CRAFT_PACKET_RECIPE_FILL), ==, "(asb)");
	g_assert_cmpint(CRAFT_PROTOCOL_VERSION, >=, 19);
}

/* every recipe, laid out as it says, gives what it says (0.97): fourteen gave
 * something else, whose pattern was the same and came first (an iron axe was
 * a fire axe, a boat a feeding trough) */
static void
test_yields(
	Data          *d,
	gconstpointer  unused
){
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftRecipeBook) book = craft_recipe_book_load(d->items, NULL, &error);
	guint tried = 0;
	guint bad = 0;
	guint i;

	(void)unused;
	g_assert_no_error(error);
	for (i = 0; i < craft_recipe_index_get_count(d->index); i++)
	{
		const CraftRecipeEntry *e = craft_recipe_index_get(d->index, i);
		const gchar *want;
		CraftItemStack grid[9];
		CraftItemStack out;
		CraftRecipe *r;
		guint k;

		if (e->kind != CRAFT_RECIPE_KIND_SHAPED && e->kind != CRAFT_RECIPE_KIND_SHAPELESS)
			continue;
		want = ((CraftRecipePart *)g_ptr_array_index(e->outputs, 0))->name;
		memset(grid, 0, sizeof(grid));
		for (k = 0; k < 9; k++)
		{
			const gchar *name = e->cells[k];
			GPtrArray *m = (name != NULL && name[0] == '#') ? craft_recipe_index_tag_members(d->index, name + 1) : NULL;

			if (name == NULL || *name == '\0')
				continue;
			grid[k].item = craft_item_registry_lookup(d->items, m != NULL ? g_ptr_array_index(m, m->len - 1) : name);
			grid[k].count = 1;
			g_assert_cmpuint(grid[k].item, !=, 0);
		}
		/* (one that takes them anyhow has no cells: its things, one after another) */
		if (e->kind == CRAFT_RECIPE_KIND_SHAPELESS)
		{
			guint at = 0;
			guint n;

			for (k = 0; k < e->inputs->len; k++)
			{
				const CraftRecipePart *p = g_ptr_array_index(e->inputs, k);
				GPtrArray *m = (p->name[0] == '#') ? craft_recipe_index_tag_members(d->index, p->name + 1) : NULL;

				for (n = 0; n < p->count && at < 9; n++, at++)
				{
					grid[at].item = craft_item_registry_lookup(d->items, m != NULL ? g_ptr_array_index(m, m->len - 1) : p->name);
					grid[at].count = 1;
				}
			}
		}
		tried++;
		r = craft_recipe_book_find(book, grid, 3);
		craft_item_stack_clear(&out);
		if (r != NULL)
			craft_recipe_get_result(r, &out);
		if (out.item != craft_item_registry_lookup(d->items, want) && bad++ < 30)
			g_printerr("%s comes out as %s\n", want, out.item != 0 ? craft_item_registry_get(d->items, out.item)->name : "nothing");
	}
	g_assert_cmpuint(tried, >, 400);
	g_assert_cmpuint(bad, ==, 0);
}

/* ── what can be reached (0.97) ───────────────────────────────────────── */

static gboolean
part_have(
	Data        *d,
	GHashTable  *have,
	const gchar *name
){
	GPtrArray *m = (name[0] == '#') ? craft_recipe_index_tag_members(d->index, name + 1) : NULL;
	guint i;

	if (name[0] != '#')
		return g_hash_table_contains(have, name);
	for (i = 0; m != NULL && i < m->len; i++)
		if (g_hash_table_contains(have, g_ptr_array_index(m, i)))
			return TRUE;
	return FALSE;
}

/* makes and researches all that can be made and researched of @have, until
 * nothing new comes of it; no trader and no chest helps.  @deep: the Deep's
 * ores are to be had */
static void
close_over(
	Data               *d,
	CraftResearchTable *research,
	GHashTable         *have,
	guint8             *done,
	gboolean            deep
){
	gboolean more = TRUE;
	guint i;
	guint k;

	while (more)
	{
		more = FALSE;
		for (i = 0; i < craft_recipe_index_get_count(d->index); i++)
		{
			const CraftRecipeEntry *e = craft_recipe_index_get(d->index, i);
			gboolean ok = e->kind != CRAFT_RECIPE_KIND_TRADE &&
			              (e->kind != CRAFT_RECIPE_KIND_FOUND || g_str_has_prefix(e->note, "overworld:") || (deep && g_str_has_prefix(e->note, "the Deep: in its rock")) || g_str_has_prefix(e->note, "any water") ||
			               /* (what a machine brings up takes the machine: natural gas was
			                * wanted for the research that unlocks all that gives it) */
			               (g_str_has_prefix(e->note, "pumped by") && g_hash_table_contains(have, "pumpjack")) ||
			               (g_str_has_prefix(e->note, "from a fracking") &&
			                (g_hash_table_contains(have, "frack_rig") || g_hash_table_contains(have, "distillation_column"))));

			for (k = 0; k < e->inputs->len && ok; k++)
				ok = part_have(d, have, ((CraftRecipePart *)g_ptr_array_index(e->inputs, k))->name);
			/* the machine it is made in, and the mould or die it takes */
			if (ok && !craft_recipe_kind_is_source(e->kind) && craft_item_registry_lookup(d->items, e->station) != 0)
				ok = g_hash_table_contains(have, e->station);
			if (ok && *e->tool != '\0' && craft_item_registry_lookup(d->items, e->tool) != 0)
				ok = g_hash_table_contains(have, e->tool);
			for (k = 0; k < e->outputs->len && ok; k++)
			{
				const gchar *name = ((CraftRecipePart *)g_ptr_array_index(e->outputs, k))->name;
				const gchar *id = NULL;

				if (g_hash_table_contains(have, name))
					continue;
				if ((e->kind == CRAFT_RECIPE_KIND_SHAPED || e->kind == CRAFT_RECIPE_KIND_SHAPELESS || e->kind == CRAFT_RECIPE_KIND_MACHINE) &&
				    craft_recipe_index_locked_by(d->index, name, &id, NULL) && !done[craft_research_table_lookup(research, id)->index])
					continue;
				g_hash_table_add(have, (gpointer)name);
				more = TRUE;
			}
		}
		for (i = 0; g_hash_table_contains(have, "research_desk") && i < craft_research_table_get_count(research); i++)
		{
			const CraftResearchNode *n = craft_research_table_get(research, i);
			gboolean ok = !done[i] && craft_research_node_available(n, done);

			/* a desk that takes power takes something that makes it, and a way to it */
			ok = ok && (n->by_hand || (g_hash_table_contains(have, "cable") &&
			                           ((g_hash_table_contains(have, "small_generator") && g_hash_table_contains(have, "gasoline_canister")) ||
			                            g_hash_table_contains(have, "combustion_generator"))));
			for (k = 0; k < n->n_samples && ok; k++)
				ok = g_hash_table_contains(have, craft_item_registry_get(d->items, n->samples[k].item)->name);
			if (ok)
			{
				done[i] = 1;
				more = TRUE;
			}
		}
	}
}

/* From bare hands to Mars: with what data/sources.yaml says each world has,
 * all research can be done and every recipe made, and each world only takes
 * things from those before it.  A nitre bed once took the saltpetre that
 * only a nitre bed gives, and everything after black powder was closed. */
static void
test_reachable(
	Data          *d,
	gconstpointer  unused
){
	static const struct { const gchar *world; const gchar *opens[13]; } stages[] = {
		/* the way to the Deep */
		{ "overworld", { "portal_igniter", "portal_frame", NULL } },
		/* what calls the Colossus, for its heart, and the way to the Moon */
		{ "deep",      { "colossus_altar", "cinder_effigy", "launch_pad", "rocket_engine", "rocket_hull", "guidance_unit", "kerosene_canister", "liquid_oxygen_canister",
		                 "crew_capsule", "return_capsule", "space_suit", "life_support", NULL } },
		/* the way to Mars */
		{ "moon",      { "mission_control", "command_module", "living_module", "cargo_module", "engineering_module", "fusion_drive",
		                 "fuel_rod", "helium3_cell", "mars_lander", NULL } },
		{ "mars",      { "quantum_chip", NULL } }
	};
	/* placed by the game as it is used, not got */
	static const gchar *const not_got[] = { "door", "garage_door", "camper_door", "contaminated_soil", NULL };
	/* in no hand's reach on purpose: ids are for good, and these are no more */
	static const gchar *const retired[] = { "house_key", NULL };
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftResearchTable) research = craft_research_table_load(NULL, d->items, &error);
	g_autoptr(GHashTable) have = g_hash_table_new(g_str_hash, g_str_equal);
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "sources.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autofree guint8 *done = NULL;
	YamlSequence *list;
	guint bad = 0;
	guint s;
	guint i;
	guint k;

	(void)unused;
	g_assert_no_error(error);
	g_assert_true(yaml_parser_load_from_file(parser, path, &error));
	list = yaml_mapping_get_sequence_member(yaml_node_get_mapping(yaml_parser_get_root(parser)), "sources");
	done = g_new0(guint8, craft_research_table_get_count(research));
	for (s = 0; s < G_N_ELEMENTS(stages); s++)
	{
		for (i = 0; i < yaml_sequence_get_length(list); i++)
		{
			YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
			const gchar *world = yaml_mapping_has_member(m, "world") ? yaml_mapping_get_string_member(m, "world") : "overworld";
			YamlSequence *items = yaml_mapping_get_sequence_member(m, "items");

			for (k = 0; k < yaml_sequence_get_length(items); k++)
			{
				const gchar *name = yaml_sequence_get_string_element(items, k);

				if (craft_item_registry_lookup(d->items, name) == 0)
					g_error("sources.yaml: there is no %s", name);
				if (g_strcmp0(world, stages[s].world) == 0)
					g_hash_table_add(have, (gpointer)name);
			}
		}
		close_over(d, research, have, done, s > 0);
		for (k = 0; stages[s].opens[k] != NULL; k++)
			if (!g_hash_table_contains(have, stages[s].opens[k]))
			{
				guint n_;

				for (i = 0; i < craft_research_table_get_count(research); i++)
				{
					const CraftResearchNode *n = craft_research_table_get(research, i);

					for (n_ = 0; n_ < n->n_samples && !done[i] && craft_research_node_available(n, done); n_++)
						if (!g_hash_table_contains(have, craft_item_registry_get(d->items, n->samples[n_].item)->name))
							g_printerr("%s wants %s\n", n->id, craft_item_registry_get(d->items, n->samples[n_].item)->name);
				}
				g_error("%s cannot be made of what there is up to %s", stages[s].opens[k], stages[s].world);
			}
	}
	for (i = 0; i < craft_research_table_get_count(research); i++)
		if (!done[i] && bad++ < 20)
			g_printerr("research out of reach: %s\n", craft_research_table_get(research, i)->id);
	for (i = 1; i < craft_item_registry_get_count(d->items); i++)
	{
		const CraftItemDef *def = craft_item_registry_get(d->items, (guint16)i);
		GPtrArray *ways;

		if (def == NULL || g_hash_table_contains(have, def->name) || g_strv_contains(not_got, def->name) || g_strv_contains(retired, def->name))
			continue;
		ways = craft_recipe_index_making(d->index, def->name);
		/* (a block nobody makes is the world's: scenery) */
		if ((def->kind != CRAFT_ITEM_KIND_BLOCK || (ways != NULL && ways->len > 0)) && bad++ < 40)
			g_printerr("out of reach: %s\n", def->name);
	}
	g_assert_cmpuint(bad, ==, 0);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/recipe-index/data/names", Data, NULL, data_setup, test_data_names, data_teardown);
	g_test_add("/recipe-index/data/kinds", Data, NULL, data_setup, test_data_kinds, data_teardown);
	g_test_add("/recipe-index/data/bed", Data, NULL, data_setup, test_data_bed, data_teardown);
	g_test_add("/recipe-index/data/grown", Data, NULL, data_setup, test_grown, data_teardown);
	g_test_add("/recipe-index/data/uses", Data, NULL, data_setup, test_data_uses, data_teardown);
	g_test_add("/recipe-index/data/yields", Data, NULL, data_setup, test_yields, data_teardown);
	g_test_add("/recipe-index/data/reachable", Data, NULL, data_setup, test_reachable, data_teardown);
	g_test_add("/recipe-index/data/plan", Data, NULL, data_setup, test_data_plan, data_teardown);
	g_test_add_func("/recipe-index/plan/merge", test_plan_merge);
	g_test_add_func("/recipe-index/plan/have", test_plan_have);
	g_test_add_func("/recipe-index/plan/cycle", test_plan_cycle);
	g_test_add_func("/recipe-index/plan/unpack", test_plan_unpack);
	g_test_add_func("/recipe-index/plan/choices", test_plan_choices);
	g_test_add_func("/recipe-index/plan/tags-locks-tools", test_plan_tags_locks_tools);
	g_test_add_func("/recipe-index/labels", test_labels);
	g_test_add_func("/recipe-index/search", test_search);
	g_test_add("/recipe-index/wire", Data, NULL, data_setup, test_wire, data_teardown);
	g_test_add_func("/recipe-index/wire/malformed", test_wire_malformed);
	g_test_add_func("/recipe-index/wire/hostile", test_wire_hostile);
	g_test_add("/recipe-index/packets", Data, NULL, data_setup, test_packets, data_teardown);
	return g_test_run();
}
