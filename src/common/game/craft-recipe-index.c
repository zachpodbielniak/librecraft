/* craft-recipe-index.c - every way an item is made, for the recipe book (0.45)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The recipe book needs one answer to "how do I make X, and what is X
 * for?", but the game keeps its recipes in many files, each read by the
 * machine that uses it: crafting (data/recipes/), the furnace
 * (smelting.yaml), the workshop (processing.yaml), the refinery, column
 * and cracker (refining.yaml), the chemical plant (chemistry.yaml), the
 * traders (trade.yaml), block drops (materials.yaml), crops (crops.yaml)
 * and the world generators (ores).  CraftRecipeIndex reads all of them as
 * plain data into one list of entries, keyed by name in both directions
 * (making and using), with the tags and the tech tree's locks beside.
 *
 * It is name-based on purpose: the server builds it from its data
 * directory and its mods' and sends it whole in RECIPES (serialize), so
 * the client's book matches the server's game; nothing here needs an
 * item registry or a renderer, which keeps it testable headless.
 *
 * Crafting plans (craft_recipe_index_plan) resolve a goal down to raw
 * materials: they pick one recipe per item, break cycles, merge the same
 * intermediate across branches and subtract what the player has.
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"

#include <yaml-glib.h>
#include <string.h>

/* limits on a RECIPES packet: a hostile server cannot make the client
 * build a runaway index */
#define MAX_ENTRIES   (65536)
#define MAX_PARTS     (64)
#define MAX_NAME      (128)
#define MAX_TAGS      (4096)
#define MAX_MEMBERS   (1024)
#define MAX_COUNT     (1000000)   /* one part's count from the wire */
#define MAX_FANOUT    (1000000)   /* tag-input links an index may make */
#define MAX_BYTES     (32 << 20)  /* strings in an index from the wire */
#define MAX_PLAN_DEPTH (256)      /* a plan's deepest chain: past it, raw */
#define MAX_PLAN_WORK (200000)    /* recipes a plan may weigh in all */
#define MAX_WAYS      (64)        /* recipes per item a plan considers */
#define TICKS_PER_SEC (20.0)

struct _CraftRecipeIndex
{
	GObject     parent_instance;

	GPtrArray  *entries;   /* (element-type CraftRecipeEntry) */
	GHashTable *making;    /* name → GPtrArray of entries (not owned) */
	GHashTable *using;     /* name → GPtrArray of entries (not owned) */
	GHashTable *tags;      /* tag (no #) → GPtrArray of names */
	GHashTable *lock_id;   /* item → research node id */
	GHashTable *lock_name; /* item → research node name */
	GHashTable *labels;    /* machine block → its label (processing.yaml) */
	GHashTable *canisters; /* the items called <fluid>_canister (items.yaml, 0.97) */
	gboolean    finished;
};

G_DEFINE_FINAL_TYPE(CraftRecipeIndex, craft_recipe_index, G_TYPE_OBJECT)

/**
 * craft_recipe_kind_is_source:
 * @kind: a kind
 *
 * Returns: %TRUE for kinds that are where things come from rather than
 *   what they are made of (trades, drops, crops, finds)
 */
gboolean
craft_recipe_kind_is_source(
	CraftRecipeKind kind
){
	return kind == CRAFT_RECIPE_KIND_TRADE || kind == CRAFT_RECIPE_KIND_DROP ||
	       kind == CRAFT_RECIPE_KIND_GROW || kind == CRAFT_RECIPE_KIND_FOUND;
}

/* ── entries ─────────────────────────────────────────────────────────── */

static void
part_free(
	gpointer data
){
	CraftRecipePart *p = data;

	g_free(p->name);
	g_free(p);
}

static void
entry_free(
	gpointer data
){
	CraftRecipeEntry *e = data;
	guint i;

	g_free(e->station);
	g_free(e->station_label);
	for (i = 0; i < 9; i++)
		g_free(e->cells[i]);
	g_ptr_array_unref(e->inputs);
	g_ptr_array_unref(e->outputs);
	g_free(e->tool);
	g_free(e->note);
	g_free(e);
}

static CraftRecipeEntry *
entry_new(
	CraftRecipeKind  kind,
	const gchar     *station,
	const gchar     *station_label
){
	CraftRecipeEntry *e = g_new0(CraftRecipeEntry, 1);

	e->kind = kind;
	e->station = g_strdup(station != NULL ? station : "");
	e->station_label = g_strdup(station_label != NULL ? station_label : "");
	e->inputs = g_ptr_array_new_with_free_func(part_free);
	e->outputs = g_ptr_array_new_with_free_func(part_free);
	e->chance = 1.0;
	e->tool = g_strdup("");
	e->note = g_strdup("");
	return e;
}

/* adds @count of @name to @parts, merging with an existing part of it */
static void
add_part(
	GPtrArray   *parts,
	const gchar *name,
	guint        count
){
	CraftRecipePart *p;
	guint i;

	if (name == NULL || name[0] == '\0' || count == 0)
		return;
	for (i = 0; i < parts->len; i++)
	{
		p = g_ptr_array_index(parts, i);
		if (g_strcmp0(p->name, name) == 0)
		{
			/* saturating: a merge never wraps */
			p->count = (count > G_MAXUINT - p->count) ? G_MAXUINT : p->count + count;
			return;
		}
	}
	p = g_new0(CraftRecipePart, 1);
	p->name = g_strdup(name);
	p->count = count;
	g_ptr_array_add(parts, p);
}

static void
index_add(
	CraftRecipeIndex *self,
	CraftRecipeEntry *e
){
	e->index = self->entries->len;
	g_ptr_array_add(self->entries, e);
	self->finished = FALSE;
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
craft_recipe_index_finalize(
	GObject *object
){
	CraftRecipeIndex *self = CRAFT_RECIPE_INDEX(object);

	g_clear_pointer(&self->making, g_hash_table_unref);
	g_clear_pointer(&self->using, g_hash_table_unref);
	g_clear_pointer(&self->entries, g_ptr_array_unref);
	g_clear_pointer(&self->tags, g_hash_table_unref);
	g_clear_pointer(&self->lock_id, g_hash_table_unref);
	g_clear_pointer(&self->lock_name, g_hash_table_unref);
	g_clear_pointer(&self->labels, g_hash_table_unref);
	g_clear_pointer(&self->canisters, g_hash_table_unref);
	G_OBJECT_CLASS(craft_recipe_index_parent_class)->finalize(object);
}

static void
craft_recipe_index_class_init(
	CraftRecipeIndexClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_recipe_index_finalize;
}

static void
craft_recipe_index_init(
	CraftRecipeIndex *self
){
	self->entries = g_ptr_array_new_with_free_func(entry_free);
	self->making = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
	self->using = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
	self->tags = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
	self->lock_id = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->lock_name = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->labels = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->canisters = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

/**
 * craft_recipe_index_new:
 *
 * Returns: (transfer full): an empty index
 */
CraftRecipeIndex *
craft_recipe_index_new(void)
{
	return g_object_new(CRAFT_TYPE_RECIPE_INDEX, NULL);
}

/* ── reading the data files ─────────────────────────────────────────── */

/* the root mapping of @path, or NULL (a missing file is nothing; a broken
 * one an error) */
static YamlMapping *
load_root(
	YamlParser   *parser,
	const gchar  *path,
	GError      **error
){
	g_autoptr(GError) local = NULL;
	YamlNode *root;

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return NULL;
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	return (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
}

/* a scalar member as a string, or NULL */
static const gchar *
str_member(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = (m != NULL) ? yaml_mapping_get_member(m, key) : NULL;

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_string(n) : NULL;
}

/* a scalar member as a number, or @fallback */
static gdouble
num_member(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback
){
	const gchar *s = str_member(m, key);

	return (s != NULL && s[0] != '\0') ? g_ascii_strtod(s, NULL) : fallback;
}

/* a sequence element as a string, or NULL */
static const gchar *
str_element(
	YamlSequence *seq,
	guint         i
){
	YamlNode *n = yaml_sequence_get_element(seq, i);

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_string(n) : NULL;
}

/* data/recipes/<file>.yaml: shaped and shapeless crafting, tags kept as tags */
static gboolean
load_crafting(
	CraftRecipeIndex  *self,
	const gchar       *data_dir,
	GError           **error
){
	g_autofree gchar *dir_path = g_build_filename(data_dir, "recipes", NULL);
	g_autoptr(GDir) dir = g_dir_open(dir_path, 0, NULL);
	g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(g_free);
	const gchar *name;
	guint f;

	if (dir == NULL)
		return TRUE;
	while ((name = g_dir_read_name(dir)) != NULL)
		if (g_str_has_suffix(name, ".yaml"))
			g_ptr_array_add(files, g_build_filename(dir_path, name, NULL));
	g_ptr_array_sort_values(files, (GCompareFunc)g_strcmp0);
	for (f = 0; f < files->len; f++)
	{
		g_autoptr(YamlParser) parser = yaml_parser_new();
		YamlMapping *top;
		YamlSequence *list;
		guint i;

		top = load_root(parser, g_ptr_array_index(files, f), error);
		if (top == NULL && error != NULL && *error != NULL)
			return FALSE;
		list = (top != NULL) ? yaml_mapping_get_sequence_member(top, "recipes") : NULL;
		for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
		{
			YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
			const gchar *type = str_member(m, "type");
			const gchar *result = str_member(m, "result");
			guint count = (guint)num_member(m, "count", 1.0);
			CraftRecipeEntry *e;

			if (m == NULL || result == NULL)
				continue;
			if (g_strcmp0(type, "shapeless") == 0)
			{
				YamlSequence *ing = yaml_mapping_get_sequence_member(m, "ingredients");
				guint n = ing != NULL ? yaml_sequence_get_length(ing) : 0;
				guint k;

				/* four or fewer fit the inventory's own 2 x 2 grid */
				e = n <= 4 ? entry_new(CRAFT_RECIPE_KIND_SHAPELESS, "inventory", "Inventory grid")
				           : entry_new(CRAFT_RECIPE_KIND_SHAPELESS, "crafting_table", "Crafting table");
				for (k = 0; k < n; k++)
					add_part(e->inputs, str_element(ing, k), 1);
			}
			else
			{
				YamlSequence *pat = yaml_mapping_get_sequence_member(m, "pattern");
				YamlMapping *key = yaml_mapping_get_mapping_member(m, "key");
				guint h = pat != NULL ? MIN(yaml_sequence_get_length(pat), 3u) : 0;
				guint w = 0;
				guint r;
				guint c;

				for (r = 0; r < h; r++)
				{
					const gchar *row = str_element(pat, r);

					w = MAX(w, row != NULL ? MIN((guint)strlen(row), 3u) : 0u);
				}
				e = (w <= 2 && h <= 2) ? entry_new(CRAFT_RECIPE_KIND_SHAPED, "inventory", "Inventory grid")
				                       : entry_new(CRAFT_RECIPE_KIND_SHAPED, "crafting_table", "Crafting table");
				e->width = w;
				e->height = h;
				for (r = 0; r < h; r++)
				{
					const gchar *row = str_element(pat, r);

					for (c = 0; c < w; c++)
					{
						gchar letter[2] = { 0, 0 };
						const gchar *what;

						letter[0] = (row != NULL && c < strlen(row)) ? row[c] : ' ';
						what = (letter[0] != ' ') ? str_member(key, letter) : NULL;
						e->cells[r * 3 + c] = g_strdup(what != NULL ? what : "");
						add_part(e->inputs, what, 1);
					}
				}
			}
			add_part(e->outputs, result, MAX(count, 1u));
			index_add(self, e);
		}
	}
	return TRUE;
}

/* data/smelting.yaml (or a mod's): the furnace */
static gboolean
load_smelting(
	CraftRecipeIndex  *self,
	const gchar       *data_dir,
	GError           **error
){
	g_autofree gchar *path = g_build_filename(data_dir, "smelting.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlMapping *top = load_root(parser, path, error);
	YamlSequence *list;
	guint i;

	if (top == NULL)
		return error == NULL || *error == NULL;
	list = yaml_mapping_get_sequence_member(top, "smelting");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		CraftRecipeEntry *e;

		if (str_member(m, "input") == NULL || str_member(m, "result") == NULL)
			continue;
		e = entry_new(CRAFT_RECIPE_KIND_SMELT, "furnace", "Furnace");
		add_part(e->inputs, str_member(m, "input"), 1);
		add_part(e->outputs, str_member(m, "result"), (guint)num_member(m, "count", 1.0));
		/* (0.128: `seconds`, as the file has it: the book said ten for everything,
		 * and steel takes thirty) */
		e->seconds = num_member(m, "seconds", 10.0);
		index_add(self, e);
	}
	return TRUE;
}

/* data/processing.yaml: the workshop machines */
static gboolean
load_processing(
	CraftRecipeIndex  *self,
	const gchar       *data_dir,
	GError           **error
){
	g_autofree gchar *path = g_build_filename(data_dir, "processing.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlMapping *top = load_root(parser, path, error);
	YamlSequence *machines;
	YamlSequence *list;
	guint i;

	if (top == NULL)
		return error == NULL || *error == NULL;
	machines = yaml_mapping_get_sequence_member(top, "machines");
	for (i = 0; machines != NULL && i < yaml_sequence_get_length(machines); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(machines, i);

		if (str_member(m, "block") != NULL)
			g_hash_table_replace(self->labels, g_strdup(str_member(m, "block")),
			                     g_strdup(str_member(m, "label") != NULL ? str_member(m, "label") : str_member(m, "block")));
	}
	list = yaml_mapping_get_sequence_member(top, "recipes");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		YamlMapping *in = yaml_mapping_get_mapping_member(m, "in");
		const gchar *machine = str_member(m, "machine");
		CraftRecipeEntry *e;
		guint k;

		if (machine == NULL || str_member(m, "out") == NULL)
			continue;
		e = entry_new(CRAFT_RECIPE_KIND_MACHINE, machine, g_hash_table_lookup(self->labels, machine));
		for (k = 0; in != NULL && k < yaml_mapping_get_size(in); k++)
		{
			YamlNode *v = yaml_mapping_get_value(in, k);

			add_part(e->inputs, yaml_mapping_get_key(in, k),
			         (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_SCALAR) ? (guint)g_ascii_strtoull(yaml_node_get_string(v), NULL, 10) : 1u);
		}
		add_part(e->outputs, str_member(m, "out"), (guint)num_member(m, "count", 1.0));
		e->seconds = num_member(m, "seconds", 0.0);
		e->chance = num_member(m, "chance", 1.0);
		if (str_member(m, "tool") != NULL)
		{
			g_free(e->tool);
			e->tool = g_strdup(str_member(m, "tool"));
		}
		if (str_member(m, "drop") != NULL)
		{
			g_free(e->note);
			e->note = g_strdup_printf("poured down %s or more blocks of open fall into water", str_member(m, "drop"));
		}
		if (g_strcmp0(str_member(m, "air"), "carbon_dioxide") == 0)
		{
			g_free(e->note);
			e->note = g_strdup("only on Mars: it takes carbon dioxide from the air");
		}
		index_add(self, e);
	}
	return TRUE;
}

/* one refining table: @feed's batch splits into the fractions in @fractions */
static void
add_refine(
	CraftRecipeIndex *self,
	const gchar      *station,
	const gchar      *label,
	const gchar      *feed,
	guint             batch,
	gdouble           seconds,
	YamlMapping      *fractions
){
	CraftRecipeEntry *e = entry_new(CRAFT_RECIPE_KIND_REFINE, station, label);
	guint k;

	add_part(e->inputs, feed, batch);
	for (k = 0; fractions != NULL && k < yaml_mapping_get_size(fractions); k++)
	{
		YamlNode *v = yaml_mapping_get_value(fractions, k);

		if (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_SCALAR)
			add_part(e->outputs, yaml_mapping_get_key(fractions, k), (guint)g_ascii_strtoull(yaml_node_get_string(v), NULL, 10));
	}
	e->seconds = seconds;
	index_add(self, e);
}

/* data/refining.yaml: the refinery, the distillation column and the cracker */
static gboolean
load_refining(
	CraftRecipeIndex  *self,
	const gchar       *data_dir,
	GError           **error
){
	g_autofree gchar *path = g_build_filename(data_dir, "refining.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlMapping *top = load_root(parser, path, error);
	YamlMapping *grades;
	YamlMapping *column;
	YamlMapping *cracking;
	guint k;

	if (top == NULL)
		return error == NULL || *error == NULL;
	grades = yaml_mapping_get_mapping_member(top, "grades");
	for (k = 0; grades != NULL && k < yaml_mapping_get_size(grades); k++)
	{
		YamlNode *v = yaml_mapping_get_value(grades, k);

		add_refine(self, "refinery", "Refinery", yaml_mapping_get_key(grades, k), (guint)num_member(top, "batch", 100.0),
		           num_member(top, "ticks", 20.0) / TICKS_PER_SEC,
		           (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(v) : NULL);
	}
	column = yaml_mapping_get_mapping_member(top, "column");
	grades = (column != NULL) ? yaml_mapping_get_mapping_member(column, "grades") : NULL;
	for (k = 0; grades != NULL && k < yaml_mapping_get_size(grades); k++)
	{
		YamlNode *v = yaml_mapping_get_value(grades, k);

		add_refine(self, "distillation_column", "Distillation column", yaml_mapping_get_key(grades, k),
		           (guint)num_member(column, "batch", 200.0), num_member(column, "ticks", 10.0) / TICKS_PER_SEC,
		           (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(v) : NULL);
	}
	cracking = yaml_mapping_get_mapping_member(top, "cracking");
	grades = (cracking != NULL) ? yaml_mapping_get_mapping_member(cracking, "feeds") : NULL;
	for (k = 0; grades != NULL && k < yaml_mapping_get_size(grades); k++)
	{
		YamlNode *v = yaml_mapping_get_value(grades, k);

		add_refine(self, "cracker", "Cracker", yaml_mapping_get_key(grades, k), (guint)num_member(cracking, "batch", 100.0),
		           num_member(cracking, "ticks", 10.0) / TICKS_PER_SEC,
		           (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(v) : NULL);
	}
	return TRUE;
}

/* data/chemistry.yaml: the chemical plant */
static gboolean
load_chemistry(
	CraftRecipeIndex  *self,
	const gchar       *data_dir,
	GError           **error
){
	g_autofree gchar *path = g_build_filename(data_dir, "chemistry.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlMapping *top = load_root(parser, path, error);
	YamlSequence *list;
	guint i;

	if (top == NULL)
		return error == NULL || *error == NULL;
	list = yaml_mapping_get_sequence_member(top, "recipes");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		YamlSequence *items = yaml_mapping_get_sequence_member(m, "items");
		CraftRecipeEntry *e;
		guint k;

		if (str_member(m, "result") == NULL)
			continue;
		e = entry_new(CRAFT_RECIPE_KIND_CHEMISTRY, "chemical_plant", "Chemical plant");
		add_part(e->inputs, str_member(m, "fluid"), (guint)num_member(m, "mb", 0.0));
		for (k = 0; items != NULL && k < yaml_sequence_get_length(items); k++)
			add_part(e->inputs, str_element(items, k), 1);
		add_part(e->outputs, str_member(m, "result"), (guint)num_member(m, "count", 1.0));
		e->seconds = num_member(m, "ticks", 0.0) / TICKS_PER_SEC;
		index_add(self, e);
	}
	return TRUE;
}

/* data/trade.yaml: what traders sell (for coins) */
static gboolean
load_trade(
	CraftRecipeIndex  *self,
	const gchar       *data_dir,
	GError           **error
){
	g_autofree gchar *path = g_build_filename(data_dir, "trade.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlMapping *top = load_root(parser, path, error);
	YamlMapping *traders;
	guint t;

	if (top == NULL)
		return error == NULL || *error == NULL;
	traders = yaml_mapping_get_mapping_member(top, "traders");
	for (t = 0; traders != NULL && t < yaml_mapping_get_size(traders); t++)
	{
		YamlNode *v = yaml_mapping_get_value(traders, t);
		YamlMapping *tm = (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(v) : NULL;
		YamlMapping *alt = (tm != NULL && yaml_mapping_has_member(tm, "scavenging")) ? yaml_mapping_get_mapping_member(tm, "scavenging") : NULL;
		YamlSequence *lists[2] = { (tm != NULL) ? yaml_mapping_get_sequence_member(tm, "sells") : NULL,
		                           (alt != NULL) ? yaml_mapping_get_sequence_member(alt, "sells") : NULL };
		const gchar *label = str_member(tm, "label");
		const gchar *where = (tm != NULL && yaml_mapping_has_member(tm, "where")) ? str_member(tm, "where") : NULL;
		guint which;

		/* what they sell, and (0.97) what instead of it where people scavenge */
		for (which = 0; which < 2; which++)
		{
			YamlSequence *sells = lists[which];
			guint i;

			for (i = 0; sells != NULL && i < yaml_sequence_get_length(sells); i++)
			{
				YamlMapping *m = yaml_sequence_get_mapping_element(sells, i);
				CraftRecipeEntry *e;

				if (str_member(m, "item") == NULL)
					continue;
				e = entry_new(CRAFT_RECIPE_KIND_TRADE, yaml_mapping_get_key(traders, t),
				              label != NULL ? label : yaml_mapping_get_key(traders, t));
				add_part(e->inputs, "coin", (guint)num_member(m, "price", 1.0));
				add_part(e->outputs, str_member(m, "item"), (guint)num_member(m, "count", 1.0));
				g_free(e->note);
				/* (0.97) the Deep dealer is in the Deep, whatever its page said */
				e->note = g_strdup_printf("sold by a %s %s%s", label != NULL ? label : "trader",
				                          where != NULL ? where : "at villages and outposts", (which == 1) ? ", in the scavenging modes" : (alt != NULL) ? ", but not in the scavenging modes" : "");
				index_add(self, e);
			}
		}
	}
	return TRUE;
}

/* data/materials.yaml: blocks that drop something other than themselves */
static gboolean
load_drops(
	CraftRecipeIndex  *self,
	const gchar       *data_dir,
	GError           **error
){
	g_autofree gchar *path = g_build_filename(data_dir, "materials.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlMapping *top = load_root(parser, path, error);
	YamlMapping *mats;
	guint i;

	if (top == NULL)
		return error == NULL || *error == NULL;
	mats = yaml_mapping_get_mapping_member(top, "materials");
	for (i = 0; mats != NULL && i < yaml_mapping_get_size(mats); i++)
	{
		const gchar *block = yaml_mapping_get_key(mats, i);
		YamlNode *v = yaml_mapping_get_value(mats, i);
		YamlMapping *m = (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(v) : NULL;
		YamlSequence *drops = (m != NULL) ? yaml_mapping_get_sequence_member(m, "drops") : NULL;
		guint k;

		for (k = 0; drops != NULL && k < yaml_sequence_get_length(drops); k++)
		{
			YamlMapping *d = yaml_sequence_get_mapping_element(drops, k);
			const gchar *item = str_member(d, "item");
			g_autofree gchar *label = NULL;
			CraftRecipeEntry *e;

			if (item == NULL || g_strcmp0(item, block) == 0)
				continue;
			label = craft_recipe_humanize(block);
			e = entry_new(CRAFT_RECIPE_KIND_DROP, block, label);
			add_part(e->inputs, block, 1);
			add_part(e->outputs, item, (guint)num_member(d, "count", 1.0));
			e->chance = num_member(d, "chance", 1.0);
			g_free(e->note);
			e->note = g_strdup_printf("dug from %s", label);
			index_add(self, e);
		}
	}
	return TRUE;
}

/* data/crops.yaml: what a ripe crop gives */
static gboolean
load_crops(
	CraftRecipeIndex  *self,
	const gchar       *data_dir,
	GError           **error
){
	g_autofree gchar *path = g_build_filename(data_dir, "crops.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlMapping *top = load_root(parser, path, error);
	YamlSequence *list;
	guint i;

	if (top == NULL)
		return error == NULL || *error == NULL;
	list = yaml_mapping_get_sequence_member(top, "crops");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		YamlSequence *ripe = yaml_mapping_get_sequence_member(m, "ripe");
		const gchar *block = str_member(m, "block");
		const gchar *seed = str_member(m, "seed");
		g_autofree gchar *label = NULL;
		CraftRecipeEntry *e;
		guint k;

		if (block == NULL)
			continue;
		label = craft_recipe_humanize(block);
		e = entry_new(CRAFT_RECIPE_KIND_GROW, block, label);
		add_part(e->inputs, seed, 1);
		for (k = 0; ripe != NULL && k < yaml_sequence_get_length(ripe); k++)
		{
			YamlNode *n = yaml_sequence_get_element(ripe, k);
			YamlSequence *row = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(n) : NULL;
			const gchar *max = (row != NULL && yaml_sequence_get_length(row) > 2) ? str_element(row, 2) : "1";

			if (row != NULL && str_element(row, 0) != NULL)
				add_part(e->outputs, str_element(row, 0), (guint)MAX(1, g_ascii_strtoull(max != NULL ? max : "1", NULL, 10)));
		}
		g_free(e->note);
		e->note = g_strdup_printf("planted on %s and harvested ripe", str_member(m, "soil") != NULL ? str_member(m, "soil") : "farmland");
		index_add(self, e);
	}
	return TRUE;
}

static void
gstring_free(
	gpointer data
){
	g_string_free((GString *)data, TRUE);
}

/* data/worldgen/{overworld,deep}.yaml: where ores and stone are found */
static gboolean
load_finds(
	CraftRecipeIndex  *self,
	const gchar       *data_dir,
	GError           **error
){
	g_autofree gchar *over = g_build_filename(data_dir, "worldgen", "overworld.yaml", NULL);
	g_autofree gchar *deep = g_build_filename(data_dir, "worldgen", "deep.yaml", NULL);
	g_autoptr(YamlParser) p1 = yaml_parser_new();
	g_autoptr(YamlParser) p2 = yaml_parser_new();
	g_autoptr(GHashTable) notes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, gstring_free);
	YamlMapping *top;
	YamlSequence *ores;
	GHashTableIter it;
	gpointer key;
	gpointer value;
	guint i;
	static const gchar *const fluids[][2] = {
		{ "sweet_crude", "pumped by a pumpjack from an oil reservoir (find one with the prospector)" },
		{ "sour_crude", "pumped by a pumpjack from an oil reservoir (find one with the prospector)" },
		{ "heavy_crude", "pumped by a pumpjack from an oil reservoir (find one with the prospector)" },
		{ "natural_gas", "from a fracking rig over a shale play, or the distillation column's top tray" },
		{ "water", "any water: a river, a lake, the sea or a rain barrel" },
	};

	/* the overworld's ores, merged per block */
	top = load_root(p1, over, error);
	if (top == NULL && error != NULL && *error != NULL)
		return FALSE;
	ores = (top != NULL) ? yaml_mapping_get_sequence_member(top, "ores") : NULL;
	for (i = 0; ores != NULL && i < yaml_sequence_get_length(ores); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(ores, i);
		YamlSequence *biomes = yaml_mapping_get_sequence_member(m, "biomes");
		const gchar *block = str_member(m, "block");
		GString *s;
		guint k;

		if (block == NULL)
			continue;
		s = g_hash_table_lookup(notes, block);
		if (s == NULL)
		{
			s = g_string_new("overworld: ");
			g_hash_table_insert(notes, g_strdup(block), s);
		}
		else
			g_string_append(s, "; ");
		g_string_append_printf(s, "y %s to %s", str_member(m, "min-y") != NULL ? str_member(m, "min-y") : "?",
		                       str_member(m, "max-y") != NULL ? str_member(m, "max-y") : "?");
		for (k = 0; biomes != NULL && k < yaml_sequence_get_length(biomes); k++)
		{
			g_autofree gchar *b = craft_recipe_humanize(str_element(biomes, k));

			g_string_append_printf(s, "%s%s", k == 0 ? " in " : ", ", b);
		}
	}
	/* the Deep's ores are rates named <block>-ore */
	top = load_root(p2, deep, error);
	if (top == NULL && error != NULL && *error != NULL)
		return FALSE;
	for (i = 0; top != NULL && i < yaml_mapping_get_size(top); i++)
	{
		const gchar *k = yaml_mapping_get_key(top, i);
		g_autofree gchar *block = NULL;
		GString *s;

		if (!g_str_has_suffix(k, "-ore"))
			continue;
		block = g_strdup(k);
		g_strdelimit(block, "-", '_');
		s = g_hash_table_lookup(notes, block);
		if (s == NULL)
			g_hash_table_insert(notes, g_strdup(block), g_string_new("the Deep: in its rock"));
		else
			g_string_append(s, "; the Deep: in its rock");
	}
	g_hash_table_iter_init(&it, notes);
	while (g_hash_table_iter_next(&it, &key, &value))
	{
		CraftRecipeEntry *e = entry_new(CRAFT_RECIPE_KIND_FOUND, "world", "Found in the world");

		add_part(e->outputs, key, 1);
		g_free(e->note);
		e->note = g_strdup(((GString *)value)->str);
		index_add(self, e);
	}
	for (i = 0; i < G_N_ELEMENTS(fluids); i++)
	{
		CraftRecipeEntry *e = entry_new(CRAFT_RECIPE_KIND_FOUND, "world", "Found in the world");

		add_part(e->outputs, fluids[i][0], 1000);
		g_free(e->note);
		e->note = g_strdup(fluids[i][1]);
		index_add(self, e);
	}
	return TRUE;
}

/* data/tags.yaml */
static gboolean
load_tags(
	CraftRecipeIndex  *self,
	const gchar       *data_dir,
	GError           **error
){
	g_autofree gchar *path = g_build_filename(data_dir, "tags.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlMapping *top = load_root(parser, path, error);
	YamlMapping *map;
	guint i;

	if (top == NULL)
		return error == NULL || *error == NULL;
	map = yaml_mapping_get_mapping_member(top, "tags");
	for (i = 0; map != NULL && i < yaml_mapping_get_size(map); i++)
	{
		YamlNode *v = yaml_mapping_get_value(map, i);
		YamlSequence *seq = (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(v) : NULL;
		GPtrArray *members = g_hash_table_lookup(self->tags, yaml_mapping_get_key(map, i));
		guint k;

		if (members == NULL)
		{
			members = g_ptr_array_new_with_free_func(g_free);
			g_hash_table_insert(self->tags, g_strdup(yaml_mapping_get_key(map, i)), members);
		}
		for (k = 0; seq != NULL && k < yaml_sequence_get_length(seq); k++)
			/* (0.97) once each: a mod may list the game's again, and two planks
			 * counted as four */
			if (str_element(seq, k) != NULL && !g_ptr_array_find_with_equal_func(members, str_element(seq, k), g_str_equal, NULL))
				g_ptr_array_add(members, g_strdup(str_element(seq, k)));
	}
	return TRUE;
}

/* data/research.yaml: which node unlocks each item */
static gboolean
load_locks(
	CraftRecipeIndex  *self,
	const gchar       *data_dir,
	GError           **error
){
	g_autofree gchar *path = g_build_filename(data_dir, "research.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlMapping *top = load_root(parser, path, error);
	YamlSequence *nodes;
	guint i;

	if (top == NULL)
		return error == NULL || *error == NULL;
	nodes = yaml_mapping_get_sequence_member(top, "nodes");
	for (i = 0; nodes != NULL && i < yaml_sequence_get_length(nodes); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(nodes, i);
		YamlSequence *unl = (m != NULL) ? yaml_mapping_get_sequence_member(m, "unlocks") : NULL;
		guint k;

		if (str_member(m, "id") == NULL)
			continue;
		for (k = 0; unl != NULL && k < yaml_sequence_get_length(unl); k++)
		{
			if (str_element(unl, k) == NULL)
				continue;
			g_hash_table_replace(self->lock_id, g_strdup(str_element(unl, k)), g_strdup(str_member(m, "id")));
			g_hash_table_replace(self->lock_name, g_strdup(str_element(unl, k)),
			                     g_strdup(str_member(m, "name") != NULL ? str_member(m, "name") : str_member(m, "id")));
		}
	}
	return TRUE;
}

/* canisters: every <fluid>_canister is an empty canister filled with 1000
 * mB of <fluid> at a tank or fuel pump, for fluids the index makes or finds */
static void
add_fills(
	CraftRecipeIndex *self
){
	g_autoptr(GHashTable) fluids = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GHashTable) items = g_hash_table_new(g_str_hash, g_str_equal);
	GHashTableIter it;
	gpointer key;
	guint n = self->entries->len;
	guint i;
	guint k;

	/* fluids: outputs of refining and finds; canister items: any output or input */
	for (i = 0; i < n; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(self->entries, i);

		for (k = 0; k < e->outputs->len; k++)
		{
			const CraftRecipePart *p = g_ptr_array_index(e->outputs, k);

			if (e->kind == CRAFT_RECIPE_KIND_REFINE || (e->kind == CRAFT_RECIPE_KIND_FOUND && p->count >= 1000))
				g_hash_table_add(fluids, p->name);
			if (g_str_has_suffix(p->name, "_canister"))
				g_hash_table_add(items, p->name);
		}
		for (k = 0; k < e->inputs->len; k++)
		{
			const CraftRecipePart *p = g_ptr_array_index(e->inputs, k);

			if (g_str_has_suffix(p->name, "_canister"))
				g_hash_table_add(items, p->name);
		}
	}
	/* and those no recipe takes: kerosene for a rocket had no page (0.97) */
	g_hash_table_iter_init(&it, self->canisters);
	while (g_hash_table_iter_next(&it, &key, NULL))
		g_hash_table_add(items, key);
	g_hash_table_iter_init(&it, items);
	while (g_hash_table_iter_next(&it, &key, NULL))
	{
		g_autofree gchar *fluid = g_strndup(key, strlen(key) - strlen("_canister"));
		CraftRecipeEntry *e;

		if (!g_hash_table_contains(fluids, fluid))
			continue;
		e = entry_new(CRAFT_RECIPE_KIND_FILL, "tank", "Tank or fuel pump");
		add_part(e->inputs, "canister", 1);
		add_part(e->inputs, fluid, 1000);
		add_part(e->outputs, key, 1);
		g_free(e->note);
		e->note = g_strdup("put an empty canister in a tank's (or a fuel pump's) slot while it holds the fluid");
		index_add(self, e);
	}
}

/* data/sources.yaml (0.97): where what nobody makes comes from, in words */
static gboolean
load_sources(
	CraftRecipeIndex  *self,
	const gchar       *data_dir,
	GError           **error
){
	g_autofree gchar *path = g_build_filename(data_dir, "sources.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlMapping *top = load_root(parser, path, error);
	YamlSequence *list;
	guint i;

	if (top == NULL)
		return error == NULL || *error == NULL;
	list = yaml_mapping_get_sequence_member(top, "sources");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		YamlSequence *items = (m != NULL) ? yaml_mapping_get_sequence_member(m, "items") : NULL;
		guint k;

		for (k = 0; items != NULL && k < yaml_sequence_get_length(items); k++)
		{
			CraftRecipeEntry *e;

			if (str_element(items, k) == NULL)
				continue;
			e = entry_new(CRAFT_RECIPE_KIND_FOUND, "world", "Found in the world");
			add_part(e->outputs, str_element(items, k), 1);
			g_free(e->note);
			e->note = g_strdup(str_member(m, "from") != NULL ? str_member(m, "from") : "");
			index_add(self, e);
		}
	}
	return TRUE;
}

/* data/items.yaml: which canisters there are */
static gboolean
load_canisters(
	CraftRecipeIndex  *self,
	const gchar       *data_dir,
	GError           **error
){
	g_autofree gchar *path = g_build_filename(data_dir, "items.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlMapping *top = load_root(parser, path, error);
	YamlSequence *list;
	guint i;

	if (top == NULL)
		return error == NULL || *error == NULL;
	list = yaml_mapping_get_sequence_member(top, "items");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		const gchar *name = str_member(yaml_sequence_get_mapping_element(list, i), "name");

		if (name != NULL && g_str_has_suffix(name, "_canister"))
			g_hash_table_add(self->canisters, g_strdup(name));
	}
	return TRUE;
}

/**
 * craft_recipe_index_load_dir:
 * @self: an index
 * @data_dir: (type filename) (nullable): a data directory; %NULL for the
 *   game's
 * @base: %TRUE for the game's own data (every file and the world
 *   generators); %FALSE for a mod's (its recipes, smelting and tags)
 * @error: (nullable): where a broken file is reported
 *
 * Adds every recipe @data_dir holds.  Missing files are nothing.  Call
 * craft_recipe_index_finish() after the last directory.
 *
 * Returns: %FALSE on a file that does not parse
 */
gboolean
craft_recipe_index_load_dir(
	CraftRecipeIndex  *self,
	const gchar       *data_dir,
	gboolean           base,
	GError           **error
){
	const gchar *dir;

	g_return_val_if_fail(CRAFT_IS_RECIPE_INDEX(self), FALSE);
	dir = data_dir != NULL ? data_dir : craft_get_data_dir();
	if (!load_tags(self, dir, error) || !load_crafting(self, dir, error) || !load_smelting(self, dir, error))
		return FALSE;
	if (!base)
		return TRUE;
	return load_processing(self, dir, error) && load_refining(self, dir, error) && load_chemistry(self, dir, error) &&
	       load_trade(self, dir, error) && load_drops(self, dir, error) && load_crops(self, dir, error) &&
	       load_finds(self, dir, error) && load_locks(self, dir, error) && load_sources(self, dir, error) &&
	       load_canisters(self, dir, error);
}

/* appends @e to @table's list for @name (once) */
static void
link_name(
	GHashTable       *table,
	const gchar      *name,
	CraftRecipeEntry *e
){
	GPtrArray *list = g_hash_table_lookup(table, name);

	if (list == NULL)
	{
		list = g_ptr_array_new();
		g_hash_table_insert(table, g_strdup(name), list);
	}
	if (list->len == 0 || g_ptr_array_index(list, list->len - 1) != e)
		g_ptr_array_add(list, e);
}

/**
 * craft_recipe_index_finish:
 * @self: an index
 *
 * Adds the canister fills and builds the making and using maps.  A tag
 * input counts as using every member of the tag.  Safe to call again.
 */
void
craft_recipe_index_finish(
	CraftRecipeIndex *self
){
	guint i;
	guint k;
	guint t;

	g_return_if_fail(CRAFT_IS_RECIPE_INDEX(self));
	if (self->finished)
		return;
	/* fills once: a second finish after more directories redoes the maps only */
	for (i = 0; i < self->entries->len; i++)
		if (((CraftRecipeEntry *)g_ptr_array_index(self->entries, i))->kind == CRAFT_RECIPE_KIND_FILL)
			break;
	if (i == self->entries->len)
		add_fills(self);
	g_hash_table_remove_all(self->making);
	g_hash_table_remove_all(self->using);
	for (i = 0; i < self->entries->len; i++)
	{
		CraftRecipeEntry *e = g_ptr_array_index(self->entries, i);

		for (k = 0; k < e->outputs->len; k++)
			link_name(self->making, ((CraftRecipePart *)g_ptr_array_index(e->outputs, k))->name, e);
		/* a dug block is a source, not a use of it */
		if (e->kind == CRAFT_RECIPE_KIND_DROP)
			continue;
		for (k = 0; k < e->inputs->len; k++)
		{
			const gchar *name = ((CraftRecipePart *)g_ptr_array_index(e->inputs, k))->name;
			GPtrArray *members = (name[0] == '#') ? g_hash_table_lookup(self->tags, name + 1) : NULL;

			link_name(self->using, name, e);
			/* link_name skips a name whose list already ends with this entry,
			 * so two tag inputs sharing members link each member once */
			for (t = 0; members != NULL && t < members->len; t++)
				link_name(self->using, g_ptr_array_index(members, t), e);
		}
		if (e->tool[0] != '\0')
			link_name(self->using, e->tool, e);
	}
	self->finished = TRUE;
}

/**
 * craft_recipe_index_get_count:
 * @self: an index
 *
 * Returns: how many entries it holds
 */
guint
craft_recipe_index_get_count(
	CraftRecipeIndex *self
){
	g_return_val_if_fail(CRAFT_IS_RECIPE_INDEX(self), 0);
	return self->entries->len;
}

/**
 * craft_recipe_index_get:
 * @self: an index
 * @index: an entry's index
 *
 * Returns: (transfer none) (nullable): the entry, or %NULL past the end
 */
const CraftRecipeEntry *
craft_recipe_index_get(
	CraftRecipeIndex *self,
	guint             index
){
	g_return_val_if_fail(CRAFT_IS_RECIPE_INDEX(self), NULL);
	return index < self->entries->len ? g_ptr_array_index(self->entries, index) : NULL;
}

/**
 * craft_recipe_index_making:
 * @self: a finished index
 * @name: an item, block or fluid
 *
 * Returns: (transfer none) (nullable) (element-type CraftRecipeEntry):
 *   every way to make or get @name, or %NULL for none
 */
GPtrArray *
craft_recipe_index_making(
	CraftRecipeIndex *self,
	const gchar      *name
){
	g_return_val_if_fail(CRAFT_IS_RECIPE_INDEX(self), NULL);
	craft_recipe_index_finish(self);
	return name != NULL ? g_hash_table_lookup(self->making, name) : NULL;
}

/**
 * craft_recipe_index_using:
 * @self: a finished index
 * @name: an item, block, fluid or `#tag`
 *
 * Returns: (transfer none) (nullable) (element-type CraftRecipeEntry):
 *   every recipe that uses @name (or a tag it belongs to), or %NULL
 */
GPtrArray *
craft_recipe_index_using(
	CraftRecipeIndex *self,
	const gchar      *name
){
	g_return_val_if_fail(CRAFT_IS_RECIPE_INDEX(self), NULL);
	craft_recipe_index_finish(self);
	return name != NULL ? g_hash_table_lookup(self->using, name) : NULL;
}

/**
 * craft_recipe_index_tag_members:
 * @self: an index
 * @tag: a tag, with or without its `#`
 *
 * Returns: (transfer none) (nullable) (element-type utf8): its members
 */
GPtrArray *
craft_recipe_index_tag_members(
	CraftRecipeIndex *self,
	const gchar      *tag
){
	g_return_val_if_fail(CRAFT_IS_RECIPE_INDEX(self), NULL);
	if (tag == NULL)
		return NULL;
	return g_hash_table_lookup(self->tags, tag[0] == '#' ? tag + 1 : tag);
}

/**
 * craft_recipe_index_locked_by:
 * @self: an index
 * @name: an item
 * @node_id: (out) (optional) (transfer none): the tech tree node that
 *   unlocks it
 * @node_name: (out) (optional) (transfer none): that node's name
 *
 * Returns: %TRUE when the tech tree locks @name until a node is researched
 */
gboolean
craft_recipe_index_locked_by(
	CraftRecipeIndex  *self,
	const gchar       *name,
	const gchar      **node_id,
	const gchar      **node_name
){
	const gchar *id;

	g_return_val_if_fail(CRAFT_IS_RECIPE_INDEX(self), FALSE);
	id = (name != NULL) ? g_hash_table_lookup(self->lock_id, name) : NULL;
	if (node_id != NULL)
		*node_id = id;
	if (node_name != NULL)
		*node_name = (id != NULL) ? g_hash_table_lookup(self->lock_name, name) : NULL;
	return id != NULL;
}

/* ── the wire ────────────────────────────────────────────────────────── */

static GVariant *
parts_variant(
	GPtrArray *parts
){
	GVariantBuilder b;
	guint i;

	g_variant_builder_init(&b, G_VARIANT_TYPE("a(su)"));
	for (i = 0; i < parts->len; i++)
	{
		const CraftRecipePart *p = g_ptr_array_index(parts, i);

		g_variant_builder_add(&b, "(su)", p->name, p->count);
	}
	return g_variant_builder_end(&b);
}

/**
 * craft_recipe_index_serialize:
 * @self: an index
 *
 * Returns: (transfer floating): the index as #CRAFT_RECIPE_INDEX_VARIANT_TYPE
 */
GVariant *
craft_recipe_index_serialize(
	CraftRecipeIndex *self
){
	GVariantBuilder entries;
	GVariantBuilder tags;
	GVariantBuilder locks;
	GHashTableIter it;
	gpointer key;
	gpointer value;
	guint i;

	g_return_val_if_fail(CRAFT_IS_RECIPE_INDEX(self), NULL);
	craft_recipe_index_finish(self);
	g_variant_builder_init(&entries, G_VARIANT_TYPE("a(ussuuasa(su)a(su)ddss)"));
	for (i = 0; i < self->entries->len; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(self->entries, i);
		GVariantBuilder cells;
		guint c;

		g_variant_builder_init(&cells, G_VARIANT_TYPE("as"));
		for (c = 0; e->width > 0 && c < 9; c++)
			g_variant_builder_add(&cells, "s", e->cells[c] != NULL ? e->cells[c] : "");
		g_variant_builder_add(&entries, "(ussuu@as@a(su)@a(su)ddss)", (guint32)e->kind, e->station, e->station_label,
		                      e->width, e->height, g_variant_builder_end(&cells), parts_variant(e->inputs),
		                      parts_variant(e->outputs), e->seconds, e->chance, e->tool, e->note);
	}
	g_variant_builder_init(&tags, G_VARIANT_TYPE("a{sas}"));
	g_hash_table_iter_init(&it, self->tags);
	while (g_hash_table_iter_next(&it, &key, &value))
	{
		GPtrArray *members = value;
		GVariantBuilder mb;
		guint k;

		g_variant_builder_init(&mb, G_VARIANT_TYPE("as"));
		for (k = 0; k < members->len; k++)
			g_variant_builder_add(&mb, "s", g_ptr_array_index(members, k));
		g_variant_builder_add(&tags, "{s@as}", key, g_variant_builder_end(&mb));
	}
	g_variant_builder_init(&locks, G_VARIANT_TYPE("a{s(ss)}"));
	g_hash_table_iter_init(&it, self->lock_id);
	while (g_hash_table_iter_next(&it, &key, &value))
		g_variant_builder_add(&locks, "{s(ss)}", key, value, (const gchar *)g_hash_table_lookup(self->lock_name, key));
	return g_variant_new("(@a(ussuuasa(su)a(su)ddss)@a{sas}@a{s(ss)})", g_variant_builder_end(&entries),
	                     g_variant_builder_end(&tags), g_variant_builder_end(&locks));
}

/* a name from the wire: short, valid UTF-8 and without control characters */
static gboolean
name_ok(
	const gchar *s
){
	const gchar *p;

	if (s == NULL || strlen(s) > MAX_NAME || !g_utf8_validate(s, -1, NULL))
		return FALSE;
	for (p = s; *p != '\0'; p++)
		if ((guchar)*p < 0x20)
			return FALSE;
	return TRUE;
}

/* reads an a(su) into @parts; FALSE on anything out of bounds */
static gboolean
read_parts(
	GVariant  *v,
	GPtrArray *parts
){
	GVariantIter it;
	const gchar *name;
	guint32 count;

	if (g_variant_n_children(v) > MAX_PARTS)
		return FALSE;
	g_variant_iter_init(&it, v);
	while (g_variant_iter_next(&it, "(&su)", &name, &count))
	{
		if (!name_ok(name) || name[0] == '\0' || count > MAX_COUNT)
			return FALSE;
		add_part(parts, name, count);
	}
	return TRUE;
}

/**
 * craft_recipe_index_deserialize:
 * @variant: a #CRAFT_RECIPE_INDEX_VARIANT_TYPE value (from the server)
 * @error: (nullable): where a malformed one is reported
 *
 * Rebuilds an index sent by craft_recipe_index_serialize().  The server
 * is not trusted with the client's memory: sizes and names are bounded and
 * anything out of bounds refuses the whole index.
 *
 * Returns: (transfer full) (nullable): the index, finished
 */
CraftRecipeIndex *
craft_recipe_index_deserialize(
	GVariant  *variant,
	GError   **error
){
	g_autoptr(CraftRecipeIndex) self = NULL;
	g_autoptr(GVariant) entries = NULL;
	g_autoptr(GVariant) tags = NULL;
	g_autoptr(GVariant) locks = NULL;
	GVariantIter it;
	GVariant *child;
	const gchar *k;
	const gchar *id;
	const gchar *nm;
	gsize bytes = 0;
	guint64 fanout = 0;
	guint i;
	guint j;

	if (variant == NULL || !g_variant_is_of_type(variant, G_VARIANT_TYPE(CRAFT_RECIPE_INDEX_VARIANT_TYPE)))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL, "recipes: not a recipe index");
		return NULL;
	}
	self = craft_recipe_index_new();
	g_variant_get(variant, "(@a(ussuuasa(su)a(su)ddss)@a{sas}@a{s(ss)})", &entries, &tags, &locks);
	if (g_variant_n_children(entries) > MAX_ENTRIES || g_variant_n_children(tags) > MAX_TAGS ||
	    g_variant_n_children(locks) > MAX_ENTRIES)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL, "recipes: too many entries");
		return NULL;
	}
	/* 1. the entries */
	g_variant_iter_init(&it, entries);
	while ((child = g_variant_iter_next_value(&it)) != NULL)
	{
		g_autoptr(GVariant) owned = child;
		g_autoptr(GVariant) cells = NULL;
		g_autoptr(GVariant) ins = NULL;
		g_autoptr(GVariant) outs = NULL;
		guint32 kind;
		const gchar *station;
		const gchar *label;
		const gchar *tool;
		const gchar *note;
		guint32 w;
		guint32 h;
		gdouble seconds;
		gdouble chance;
		CraftRecipeEntry *e;
		guint c;

		g_variant_get(owned, "(u&s&suu@as@a(su)@a(su)dd&s&s)", &kind, &station, &label, &w, &h, &cells, &ins, &outs,
		              &seconds, &chance, &tool, &note);
		if (kind > CRAFT_RECIPE_KIND_FOUND || w > 3 || h > 3 || ((w == 0) != (h == 0)) ||
		    (w > 0 && g_variant_n_children(cells) != 9) ||
		    (w == 0 && g_variant_n_children(cells) != 0) || !name_ok(station) || !name_ok(label) || !name_ok(tool) ||
		    !g_utf8_validate(note, -1, NULL) || strlen(note) > 1024 || !(seconds >= 0.0 && seconds < 1e7) ||
		    !(chance >= 0.0 && chance <= 1.0))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL, "recipes: entry %u is malformed", self->entries->len);
			return NULL;
		}
		bytes += strlen(station) + strlen(label) + strlen(tool) + strlen(note) + g_variant_get_size(ins) + g_variant_get_size(outs) +
		         g_variant_get_size(cells);
		if (bytes > MAX_BYTES)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL, "recipes: the index is too large");
			return NULL;
		}
		e = entry_new((CraftRecipeKind)kind, station, label);
		e->width = w;
		e->height = h;
		for (c = 0; w > 0 && c < 9; c++)
		{
			g_autoptr(GVariant) cell = g_variant_get_child_value(cells, c);

			if (!name_ok(g_variant_get_string(cell, NULL)))
			{
				entry_free(e);
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL, "recipes: a cell name is malformed");
				return NULL;
			}
			e->cells[c] = g_variant_dup_string(cell, NULL);
		}
		e->seconds = seconds;
		e->chance = chance;
		g_free(e->tool);
		e->tool = g_strdup(tool);
		g_free(e->note);
		e->note = g_strdup(note);
		if (!read_parts(ins, e->inputs) || !read_parts(outs, e->outputs) || e->outputs->len == 0)
		{
			entry_free(e);
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL, "recipes: entry %u has bad parts", self->entries->len);
			return NULL;
		}
		index_add(self, e);
	}
	/* 2. the tags */
	{
		GVariantIter ti;
		GVariant *members;

		g_variant_iter_init(&ti, tags);
		while (g_variant_iter_next(&ti, "{&s@as}", &k, &members))
		{
			g_autoptr(GVariant) owned = members;
			GPtrArray *list;
			GVariantIter mi;
			const gchar *m;

			if (!name_ok(k) || g_variant_n_children(owned) > MAX_MEMBERS)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL, "recipes: a tag is malformed");
				return NULL;
			}
			list = g_ptr_array_new_with_free_func(g_free);
			g_hash_table_replace(self->tags, g_strdup(k), list);
			g_variant_iter_init(&mi, owned);
			while (g_variant_iter_next(&mi, "&s", &m))
				if (name_ok(m))
					g_ptr_array_add(list, g_strdup(m));
		}
	}
	/* 3. the locks */
	g_variant_iter_init(&it, locks);
	while (g_variant_iter_next(&it, "{&s(&s&s)}", &k, &id, &nm))
	{
		if (!name_ok(k) || !name_ok(id) || !name_ok(nm))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL, "recipes: a lock is malformed");
			return NULL;
		}
		g_hash_table_replace(self->lock_id, g_strdup(k), g_strdup(id));
		g_hash_table_replace(self->lock_name, g_strdup(k), g_strdup(nm));
	}
	/* 4. what finishing would link: every member of every tag input; a
	 * hostile index of big tags on many inputs is refused, not built */
	for (i = 0; i < self->entries->len; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(self->entries, i);

		fanout += e->inputs->len + e->outputs->len;
		for (j = 0; j < e->inputs->len; j++)
		{
			const gchar *name = ((CraftRecipePart *)g_ptr_array_index(e->inputs, j))->name;
			GPtrArray *members = (name[0] == '#') ? g_hash_table_lookup(self->tags, name + 1) : NULL;

			fanout += members != NULL ? members->len : 0;
		}
	}
	if (fanout > MAX_FANOUT)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL, "recipes: the index links too much");
		return NULL;
	}
	/* the server already made the fills: finishing only builds the maps */
	craft_recipe_index_finish(self);
	return g_steal_pointer(&self);
}

/* ── names and search ────────────────────────────────────────────────── */

/**
 * craft_recipe_humanize:
 * @name: (nullable): an item name like `round_9mm_fmj` or a `#tag`
 *
 * Returns: (transfer full): what players read: "Round 9mm fmj", "Any
 *   planks"
 */
gchar *
craft_recipe_humanize(
	const gchar *name
){
	g_auto(GStrv) words = NULL;
	/* what its own window calls otherwise than its file does (0.97): one name
	 * for one thing, and the guide speaks of wall cabinets.  test-recipe-index
	 * holds these to data/compute.yaml and data/vehicles.yaml. */
	static const struct { const gchar *name; const gchar *label; } called[] = {
		{ "cable", "AC wire" },
		{ "rack_wall", "Wall cabinet" },
		{ "rack_half", "Half rack" },
		{ "rack_full", "Full rack" },
		{ "rack_tall", "Tall rack" },
		{ "rack_open", "Open frame" },
		{ "rack_liquid", "Liquid cooled rack" },
		{ "server_cpu_1", "Salvaged server" },
		{ "server_cpu_2", "Standard server" },
		{ "server_cpu_3", "Performance server" },
		{ "server_cpu_4", "Accelerated server" },
		{ "server_cpu_5", "Quantum server" },
		{ "server_gpu_1", "Salvaged GPU server" },
		{ "server_gpu_2", "Standard GPU server" },
		{ "server_gpu_3", "Performance GPU server" },
		{ "server_gpu_4", "Accelerator" },
		{ "server_gpu_5", "Quantum accelerator" },
		{ "server_storage_1", "Salvaged disk shelf" },
		{ "server_storage_2", "Disk shelf" },
		{ "server_storage_4", "Flash array" },
		{ "rack_power_strip", "Power strip" },
		{ "rack_blank", "Blank panel" },
		{ "motorcycle", "Off-road motorcycle" },
		{ "truck", "Pickup truck" },
		{ "boat", "Rowing boat" },
		{ "mars_rover", "Pressurised rover" },
		{ "fifth_wheel", "Fifth-wheel trailer" },
		{ "sailboat", "Sailing boat" },
		{ "barge", "River barge" },
	};
	GString *s;
	guint i;

	if (name == NULL || name[0] == '\0')
		return g_strdup("");
	/* (0.97) the oldest wire kept its first name in the files; everything that
	 * speaks of it says AC wire, and nobody found that in the recipe book */
	for (i = 0; i < G_N_ELEMENTS(called); i++)
		if (strcmp(name, called[i].name) == 0)
			return g_strdup(called[i].label);
	s = g_string_new(NULL);
	if (name[0] == '#')
	{
		g_string_append(s, "Any ");
		name++;
	}
	/* (0.97) word by word: calibres and abbreviations as they are written,
	 * and a cartridge named after what it is ("9mm FMJ round") */
	words = g_strsplit(g_str_has_prefix(name, "round_") ? name + 6 : name, "_", -1);
	for (i = 0; words[i] != NULL; i++)
	{
		static const gchar *const upper[] = { "ac", "ap", "atv", "cpu", "dc", "ew", "fmj", "gpu", "hei", "hv", "jhp", "led", "ns", "rdx", "rn", "rv",
		                                      "smg", "swc", "tnt", "wc" };
		guint k;

		if (i > 0)
			g_string_append_c(s, ' ');
		for (k = 0; k < G_N_ELEMENTS(upper) && g_strcmp0(words[i], upper[k]) != 0; k++)
			;
		if (k < G_N_ELEMENTS(upper))
		{
			g_autofree gchar *up = g_ascii_strup(words[i], -1);

			g_string_append(s, up);
		}
		else if (strcmp(words[i], "gplstone") == 0)
			g_string_append(s, "GPLstone");
		else
		{
			if (i == 0 && g_str_has_prefix(name, "round_") && words[i][0] >= '3' && words[i][0] <= '5')
				g_string_append_c(s, '.');
			g_string_append(s, words[i]);
		}
	}
	if (g_str_has_prefix(name, "round_"))
		g_string_append(s, " round");
	/* "Any planks" keeps its own capital; a plain name gets one */
	if (!g_str_has_prefix(s->str, "Any "))
		s->str[0] = g_ascii_toupper(s->str[0]);
	return g_string_free(s, FALSE);
}

/* lower case letters and digits only: "9 mm", "9mm" and "9_mm" are one */
static gchar *
fold(
	const gchar *s
){
	GString *out = g_string_new(NULL);
	const gchar *p;

	for (p = s != NULL ? s : ""; *p != '\0'; p++)
		if (g_ascii_isalnum(*p))
			g_string_append_c(out, g_ascii_tolower(*p));
	return g_string_free(out, FALSE);
}

/* is @q a subsequence of @t?  The span it covers, or -1 */
static gint
subsequence(
	const gchar *q,
	const gchar *t
){
	const gchar *first = NULL;
	const gchar *p = t;

	for (; *q != '\0'; q++)
	{
		p = strchr(p, *q);
		if (p == NULL)
			return -1;
		if (first == NULL)
			first = p;
		p++;
	}
	return first != NULL ? (gint)(p - first) : 0;
}

/* does @q match some window of @t with one letter changed, added or
 * dropped?  (a typo) */
static gboolean
one_typo(
	const gchar *q,
	const gchar *t
){
	gsize n = strlen(q);
	gsize m = strlen(t);
	gsize start;

	for (start = 0; start + n <= m + 1; start++)
	{
		gsize len;

		for (len = (n > 1 ? n - 1 : n); len <= n + 1 && start + len <= m; len++)
		{
			const gchar *w = t + start;
			gsize i = 0;
			gsize j = 0;
			guint edits = 0;

			while (i < n && j < len && edits <= 1)
			{
				if (q[i] == w[j])
				{
					i++;
					j++;
				}
				else
				{
					edits++;
					if (n - i > len - j)
						i++;
					else if (n - i < len - j)
						j++;
					else
					{
						i++;
						j++;
					}
				}
			}
			edits += (guint)((n - i) + (len - j));
			if (edits <= 1)
				return TRUE;
		}
	}
	return FALSE;
}

/**
 * craft_recipe_search_score:
 * @query: what the player typed
 * @name: an item's name
 * @label: (nullable): what players read for it
 *
 * Fuzzy matching for the recipe book's search box, case and punctuation
 * blind ("9mm" finds round_9mm_fmj): an exact match scores highest, then a
 * prefix, a substring, every word of the query somewhere, the letters in
 * order, and last one typo in a query of four or more letters.
 *
 * Returns: a score (higher is better), or -1 for no match; an empty query
 *   matches everything with 0
 */
gint
craft_recipe_search_score(
	const gchar *query,
	const gchar *name,
	const gchar *label
){
	g_autofree gchar *q = fold(query);
	g_autofree gchar *n = fold(name);
	g_autofree gchar *l = fold(label);
	g_auto(GStrv) words = NULL;
	const gchar *targets[2];
	gint best = -1;
	guint t;

	if (q[0] == '\0')
		return 0;
	targets[0] = n;
	targets[1] = l;
	for (t = 0; t < 2; t++)
	{
		const gchar *s = targets[t];
		const gchar *hit;
		gint sub;

		if (s[0] == '\0')
			continue;
		if (strcmp(s, q) == 0)
			return 1000;
		if (g_str_has_prefix(s, q))
			best = MAX(best, 900 - (gint)MIN(strlen(s) - strlen(q), 99u));
		hit = strstr(s, q);
		if (hit != NULL)
			best = MAX(best, 700 - (gint)MIN((gsize)(hit - s), 99u) - (gint)MIN(strlen(s), 99u) / 4);
		sub = subsequence(q, s);
		if (sub >= 0)
			best = MAX(best, 300 - MIN(sub - (gint)strlen(q), 200));
		if (strlen(q) >= 4 && best < 0 && one_typo(q, s))
			best = 100;
	}
	/* several words: each must appear (in the name or the label) */
	words = g_strsplit_set(query != NULL ? query : "", " \t_-", -1);
	if (g_strv_length(words) > 1)
	{
		guint w;
		gboolean all = TRUE;
		guint seen = 0;

		for (w = 0; words[w] != NULL; w++)
		{
			g_autofree gchar *fw = fold(words[w]);

			if (fw[0] == '\0')
				continue;
			seen++;
			if (strstr(n, fw) == NULL && strstr(l, fw) == NULL)
				all = FALSE;
		}
		if (all && seen > 1)
			best = MAX(best, 500);
	}
	return best;
}

/* ── crafting plans ──────────────────────────────────────────────────── */

G_DEFINE_BOXED_TYPE(CraftRecipePlan, craft_recipe_plan, craft_recipe_plan_copy, craft_recipe_plan_free)

static void
raw_free(
	gpointer data
){
	CraftRecipePlanRaw *r = data;

	g_free(r->name);
	g_free(r);
}

static void
step_free(
	gpointer data
){
	CraftRecipePlanStep *s = data;

	g_free(s->name);
	g_free(s);
}

/**
 * craft_recipe_plan_free:
 * @plan: (nullable): a plan
 */
void
craft_recipe_plan_free(
	CraftRecipePlan *plan
){
	if (plan == NULL)
		return;
	g_free(plan->goal);
	g_ptr_array_unref(plan->raw);
	g_ptr_array_unref(plan->steps);
	g_free(plan);
}

/**
 * craft_recipe_plan_copy:
 * @plan: a plan
 *
 * Its steps point at entries of the index it came from, which must
 * outlive the copy.
 *
 * Returns: (transfer full): a copy
 */
CraftRecipePlan *
craft_recipe_plan_copy(
	const CraftRecipePlan *plan
){
	CraftRecipePlan *c;
	guint i;

	g_return_val_if_fail(plan != NULL, NULL);
	c = g_new0(CraftRecipePlan, 1);
	c->goal = g_strdup(plan->goal);
	c->count = plan->count;
	c->done = plan->done;
	c->raw = g_ptr_array_new_with_free_func(raw_free);
	c->steps = g_ptr_array_new_with_free_func(step_free);
	for (i = 0; i < plan->raw->len; i++)
	{
		const CraftRecipePlanRaw *r = g_ptr_array_index(plan->raw, i);
		CraftRecipePlanRaw *n = g_new0(CraftRecipePlanRaw, 1);

		*n = *r;
		n->name = g_strdup(r->name);
		g_ptr_array_add(c->raw, n);
	}
	for (i = 0; i < plan->steps->len; i++)
	{
		const CraftRecipePlanStep *s = g_ptr_array_index(plan->steps, i);
		CraftRecipePlanStep *n = g_new0(CraftRecipePlanStep, 1);

		*n = *s;
		n->name = g_strdup(s->name);
		g_ptr_array_add(c->steps, n);
	}
	return c;
}

typedef struct
{
	CraftRecipeIndex *index;
	GHashTable       *have;     /* name → GUINT_TO_POINTER(count) (not owned) */
	GHashTable       *choices;  /* name → GUINT_TO_POINTER(entry index + 1) (not owned) */
	GHashTable       *locked;   /* set of locked names (not owned) */
	GHashTable       *chosen;   /* name → entry (or NULL: raw) */
	GHashTable       *depth;    /* name → GUINT_TO_POINTER(depth + 1) */
	GHashTable       *stack;    /* names being resolved (cycle guard) */
	GHashTable       *tag_pick; /* #tag → member */
	GHashTable       *lent;     /* name → how many of it stand in for another member of a tag */
	guint             level;    /* how deep choose() is now */
	guint             work;     /* recipes weighed so far */
} Planner;

static guint
have_of(
	Planner     *p,
	const gchar *name
){
	return (p->have != NULL) ? GPOINTER_TO_UINT(g_hash_table_lookup(p->have, name)) : 0u;
}

/* the concrete item a tag input stands for: the member the player has most
 * of, else the first that can be made, else the first */
static const gchar *
resolve_tag(
	Planner     *p,
	const gchar *name
){
	GPtrArray *members;
	const gchar *pick = NULL;
	guint best = 0;
	guint i;

	if (name[0] != '#')
		return name;
	pick = g_hash_table_lookup(p->tag_pick, name);
	if (pick != NULL)
		return pick;
	members = craft_recipe_index_tag_members(p->index, name);
	if (members == NULL || members->len == 0)
		return name;
	for (i = 0; i < members->len; i++)
		if (have_of(p, g_ptr_array_index(members, i)) > best)
		{
			best = have_of(p, g_ptr_array_index(members, i));
			pick = g_ptr_array_index(members, i);
		}
	for (i = 0; pick == NULL && i < members->len; i++)
	{
		GPtrArray *making = craft_recipe_index_making(p->index, g_ptr_array_index(members, i));
		guint k;

		for (k = 0; making != NULL && k < making->len; k++)
			if (!craft_recipe_kind_is_source(((CraftRecipeEntry *)g_ptr_array_index(making, k))->kind))
				pick = g_ptr_array_index(members, i);
	}
	if (pick == NULL)
		pick = g_ptr_array_index(members, 0);
	g_hash_table_insert(p->tag_pick, (gpointer)name, (gpointer)pick);
	return pick;
}

/*
 * from_the_others:
 *
 * A tag takes any of its members together (0.97): two oak and a birch log are
 * three logs.  What the picked member falls short of @count is taken from
 * what the player has of the others and needs for nothing else so far.
 *
 * Returns: how many of @count are still asked of the picked member
 */
static guint64
from_the_others(
	Planner     *p,
	GHashTable  *need,
	const gchar *tag,
	const gchar *picked,
	guint64      count
){
	GPtrArray *members = (tag[0] == '#') ? craft_recipe_index_tag_members(p->index, tag) : NULL;
	guint own = have_of(p, picked);
	guint spoken = GPOINTER_TO_UINT(g_hash_table_lookup(need, picked)) + GPOINTER_TO_UINT(g_hash_table_lookup(p->lent, picked));
	guint64 short_of = (own > spoken) ? ((count > own - spoken) ? count - (own - spoken) : 0) : count;
	guint i;

	for (i = 0; members != NULL && i < members->len && short_of > 0; i++)
	{
		const gchar *other = g_ptr_array_index(members, i);
		guint has = have_of(p, other);
		guint out;
		guint take;

		if (has == 0 || g_strcmp0(other, picked) == 0)
			continue;
		out = GPOINTER_TO_UINT(g_hash_table_lookup(need, other)) + GPOINTER_TO_UINT(g_hash_table_lookup(p->lent, other));
		if (out >= has)
			continue;
		take = (guint)MIN((guint64)(has - out), short_of);
		g_hash_table_insert(p->lent, (gpointer)other, GUINT_TO_POINTER(GPOINTER_TO_UINT(g_hash_table_lookup(p->lent, other)) + take));
		short_of -= take;
		count -= take;
	}
	return count;
}

/* how many of @name one run of @e makes */
static guint
makes_of(
	const CraftRecipeEntry *e,
	const gchar            *name
){
	guint i;

	for (i = 0; i < e->outputs->len; i++)
	{
		const CraftRecipePart *o = g_ptr_array_index(e->outputs, i);

		if (g_strcmp0(o->name, name) == 0)
			return MAX(o->count, 1u);
	}
	return 1;
}

static guint choose (Planner *p, const gchar *name);

/* whether the player has all that one run of @e takes, a tag's things of
 * whatever kinds they are */
static gboolean
in_hand(
	Planner                *p,
	const CraftRecipeEntry *e
){
	guint i;
	guint k;

	for (i = 0; i < e->inputs->len; i++)
	{
		const CraftRecipePart *in = g_ptr_array_index(e->inputs, i);
		GPtrArray *members = (in->name[0] == '#') ? craft_recipe_index_tag_members(p->index, in->name) : NULL;
		guint64 has = (members == NULL) ? have_of(p, in->name) : 0;

		for (k = 0; members != NULL && k < members->len; k++)
			has += have_of(p, g_ptr_array_index(members, k));
		if (has < in->count)
			return FALSE;
	}
	return e->inputs->len > 0;
}

/* an "unpacking" recipe: one item into several of @name, where that item
 * is itself made from @name (a steel block into nine ingots).  A plan
 * should make ingots the real way, not by packing and unpacking blocks. */
static gboolean
is_unpack(
	Planner                *p,
	const CraftRecipeEntry *e,
	const gchar            *name
){
	const CraftRecipePart *in;
	GPtrArray *back;
	guint i;
	guint k;

	if (e->inputs->len != 1 || makes_of(e, name) <= 1)
		return FALSE;
	in = g_ptr_array_index(e->inputs, 0);
	if (in->count != 1)
		return FALSE;
	back = craft_recipe_index_making(p->index, in->name);
	for (i = 0; back != NULL && i < back->len && i < MAX_WAYS; i++)
	{
		const CraftRecipeEntry *b = g_ptr_array_index(back, i);

		for (k = 0; k < b->inputs->len; k++)
			if (g_strcmp0(((CraftRecipePart *)g_ptr_array_index(b->inputs, k))->name, name) == 0)
				return TRUE;
	}
	return FALSE;
}

/* the depth of @e's tree, or G_MAXUINT when an input is being resolved
 * (using it would loop) */
static guint
entry_depth(
	Planner                *p,
	const CraftRecipeEntry *e
){
	guint deepest = 0;
	guint i;

	for (i = 0; i < e->inputs->len; i++)
	{
		const gchar *in = resolve_tag(p, ((CraftRecipePart *)g_ptr_array_index(e->inputs, i))->name);

		if (g_hash_table_contains(p->stack, in))
			return G_MAXUINT;
		deepest = MAX(deepest, choose(p, in));
	}
	if (e->tool[0] != '\0' && g_hash_table_contains(p->stack, e->tool))
		return G_MAXUINT;
	return deepest + 1;
}

/* picks how to make @name (memoised) and returns its depth: 0 for raw */
static guint
choose(
	Planner     *p,
	const gchar *name
){
	GPtrArray *making;
	const CraftRecipeEntry *best = NULL;
	guint best_depth = G_MAXUINT;
	gpointer forced;
	gboolean scan;
	guint i;

	if (g_hash_table_contains(p->depth, name))
		return GPOINTER_TO_UINT(g_hash_table_lookup(p->depth, name)) - 1;
	/* a chain too deep, or a plan that has weighed too much: raw from here
	 * (the game's own chains are a dozen deep; this bounds a hostile index) */
	if (p->level >= MAX_PLAN_DEPTH || p->work >= MAX_PLAN_WORK)
	{
		g_hash_table_insert(p->chosen, (gpointer)name, NULL);
		g_hash_table_insert(p->depth, (gpointer)name, GUINT_TO_POINTER(1));
		return 0;
	}
	p->level++;
	g_hash_table_add(p->stack, (gpointer)name);
	making = craft_recipe_index_making(p->index, name);
	/* 1. the player's choice, when it still makes this */
	forced = (p->choices != NULL) ? g_hash_table_lookup(p->choices, name) : NULL;
	if (forced != NULL)
	{
		const CraftRecipeEntry *e = craft_recipe_index_get(p->index, GPOINTER_TO_UINT(forced) - 1);

		if (e != NULL && making != NULL && !craft_recipe_kind_is_source(e->kind) && g_ptr_array_find(making, e, NULL))
		{
			guint d = entry_depth(p, e);

			if (d != G_MAXUINT)
			{
				best = e;
				best_depth = d;
			}
		}
	}
	/* 2. else what can be made right now (0.97: with three wool in the bag it
	 * asked for 27 wheat, as a bed of hay takes fewer steps) */
	for (i = 0; best == NULL && p->have != NULL && making != NULL && i < making->len && i < MAX_WAYS; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(making, i);
		guint d;

		if (craft_recipe_kind_is_source(e->kind) || is_unpack(p, e, name) || !in_hand(p, e))
			continue;
		p->work++;
		d = entry_depth(p, e);
		if (d != G_MAXUINT)
		{
			best = e;
			best_depth = d;
		}
	}
	/* 3. else the shallowest tree, then the first listed; unpacking recipes
	 * only when nothing else works */
	scan = (best == NULL);
	for (i = 0; scan && making != NULL && i < making->len && i < MAX_WAYS; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(making, i);
		guint d;

		p->work++;
		if (craft_recipe_kind_is_source(e->kind) || is_unpack(p, e, name))
			continue;
		d = entry_depth(p, e);
		if (d != G_MAXUINT && d < best_depth)
		{
			best = e;
			best_depth = d;
		}
	}
	/* (0.123: nor when it is grown or dug.  Three wheat for a nitre bed were "a
	 * hay bale", which is nine wheat) */
	for (i = 0; scan && best == NULL && making != NULL && i < making->len && i < MAX_WAYS; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(making, i);

		if (e->kind == CRAFT_RECIPE_KIND_GROW || e->kind == CRAFT_RECIPE_KIND_DROP)
			scan = FALSE;
	}
	for (i = 0; scan && best == NULL && making != NULL && i < making->len && i < MAX_WAYS; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(making, i);
		guint d;

		if (craft_recipe_kind_is_source(e->kind))
			continue;
		d = entry_depth(p, e);
		if (d != G_MAXUINT)
		{
			best = e;
			best_depth = d;
		}
	}
	g_hash_table_remove(p->stack, name);
	p->level--;
	g_hash_table_insert(p->chosen, (gpointer)name, (gpointer)best);
	if (best == NULL)
		best_depth = 0;
	g_hash_table_insert(p->depth, (gpointer)name, GUINT_TO_POINTER(best_depth + 1));
	return best_depth;
}

/* post-order: inputs before what they make */
static void
order(
	Planner     *p,
	const gchar *name,
	GHashTable  *seen,
	GPtrArray   *out,
	guint        level
){
	const CraftRecipeEntry *e;
	guint i;

	if (g_hash_table_contains(seen, name) || level > MAX_PLAN_DEPTH + 1)
		return;
	g_hash_table_add(seen, (gpointer)name);
	e = g_hash_table_lookup(p->chosen, name);
	for (i = 0; e != NULL && i < e->inputs->len; i++)
		order(p, resolve_tag(p, ((CraftRecipePart *)g_ptr_array_index(e->inputs, i))->name), seen, out, level + 1);
	if (e != NULL && e->tool[0] != '\0')
		order(p, e->tool, seen, out, level + 1);
	g_ptr_array_add(out, (gpointer)name);
}

static gint
raw_cmp(
	gconstpointer a,
	gconstpointer b
){
	const CraftRecipePlanRaw *x = *(CraftRecipePlanRaw *const *)a;
	const CraftRecipePlanRaw *y = *(CraftRecipePlanRaw *const *)b;
	guint mx = x->need > x->have ? x->need - x->have : 0;
	guint my = y->need > y->have ? y->need - y->have : 0;

	if (mx != my)
		return mx < my ? 1 : -1;
	return g_strcmp0(x->name, y->name);
}

/**
 * craft_recipe_index_plan:
 * @self: a finished index
 * @goal: what to make
 * @count: how many
 * @have: (nullable) (element-type utf8 guint): what the player has, name →
 *   GUINT_TO_POINTER(count)
 * @choices: (nullable) (element-type utf8 guint): recipes the player
 *   picked, name → GUINT_TO_POINTER(entry index + 1)
 * @locked: (nullable) (element-type utf8 utf8): names the tech tree still
 *   locks for the player (a set): their steps are flagged locked
 *
 * Resolves @goal down to raw materials.  One recipe is picked per item
 * (the player's, else one all of whose inputs the player has, else the
 * shallowest tree, then the first listed), a recipe that would
 * loop back into an item being resolved is skipped (or the item becomes
 * raw), the same intermediate is counted once across branches, and what
 * the player has of any item is used before anything is made for it.
 *
 * Returns: (transfer full): the plan
 */
CraftRecipePlan *
craft_recipe_index_plan(
	CraftRecipeIndex *self,
	const gchar      *goal,
	guint             count,
	GHashTable       *have,
	GHashTable       *choices,
	GHashTable       *locked
){
	Planner p;
	g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GHashTable) need = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GHashTable) left = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GPtrArray) post = g_ptr_array_new();
	CraftRecipePlan *plan;
	const gchar *g;
	gint i;
	guint k;

	g_return_val_if_fail(CRAFT_IS_RECIPE_INDEX(self), NULL);
	g_return_val_if_fail(goal != NULL, NULL);
	craft_recipe_index_finish(self);
	memset(&p, 0, sizeof p);
	p.index = self;
	p.have = have;
	p.choices = choices;
	p.locked = locked;
	p.chosen = g_hash_table_new(g_str_hash, g_str_equal);
	p.depth = g_hash_table_new(g_str_hash, g_str_equal);
	p.stack = g_hash_table_new(g_str_hash, g_str_equal);
	p.tag_pick = g_hash_table_new(g_str_hash, g_str_equal);
	p.lent = g_hash_table_new(g_str_hash, g_str_equal);

	plan = g_new0(CraftRecipePlan, 1);
	plan->goal = g_strdup(goal);
	plan->count = MAX(count, 1u);
	plan->raw = g_ptr_array_new_with_free_func(raw_free);
	plan->steps = g_ptr_array_new_with_free_func(step_free);
	g = g_intern_string(goal);

	/* 1. a recipe for every item in the tree, then an order (inputs first) */
	choose(&p, g);
	order(&p, g, seen, post, 0);

	/* 2. demand, from the goal down: what the player has goes first, then
	 * runs of the chosen recipe; raw items gather on the shopping list */
	g_hash_table_insert(need, (gpointer)g, GUINT_TO_POINTER(plan->count));
	plan->done = have_of(&p, g) >= plan->count;
	for (i = (gint)post->len - 1; i >= 0; i--)
	{
		const gchar *name = g_ptr_array_index(post, i);
		const CraftRecipeEntry *e = g_hash_table_lookup(p.chosen, name);
		guint n = GPOINTER_TO_UINT(g_hash_table_lookup(need, name));
		guint lent = GPOINTER_TO_UINT(g_hash_table_lookup(p.lent, name));
		guint own = have_of(&p, name) - MIN(lent, have_of(&p, name));
		guint use = MIN(own, n);
		guint rest = n - use;

		g_hash_table_insert(left, (gpointer)name, GUINT_TO_POINTER(own - use));
		if (n == 0)
			continue;
		if (e == NULL)
		{
			CraftRecipePlanRaw *r = g_new0(CraftRecipePlanRaw, 1);

			r->name = g_strdup(name);
			r->need = n;
			r->have = MIN(own, n);
			g_ptr_array_add(plan->raw, r);
			continue;
		}
		if (rest > 0)
		{
			CraftRecipePlanStep *s = g_new0(CraftRecipePlanStep, 1);
			guint per = makes_of(e, name);

			s->entry = e;
			s->name = g_strdup(name);
			s->locked = p.locked != NULL && g_hash_table_contains(p.locked, name);
			s->runs = rest / per + (rest % per != 0 ? 1u : 0u);
			s->makes = (s->runs > G_MAXUINT / per) ? G_MAXUINT : s->runs * per;
			for (k = 0; k < e->inputs->len; k++)
			{
				const CraftRecipePart *in = g_ptr_array_index(e->inputs, k);
				const gchar *iname = resolve_tag(&p, in->name);

				guint64 more = from_the_others(&p, need, in->name, iname, (guint64)in->count * s->runs) +
				               GPOINTER_TO_UINT(g_hash_table_lookup(need, iname));

				/* saturating: hostile counts never wrap into "nothing needed" */
				g_hash_table_insert(need, (gpointer)iname, GUINT_TO_POINTER((guint)MIN(more, (guint64)G_MAXUINT)));
			}
			/* a tool is needed once, not per run */
			if (e->tool[0] != '\0' && GPOINTER_TO_UINT(g_hash_table_lookup(need, e->tool)) == 0)
				g_hash_table_insert(need, (gpointer)g_intern_string(e->tool), GUINT_TO_POINTER(1));
			g_ptr_array_add(plan->steps, s);
		}
	}
	/* steps were gathered goal first: craft inputs first */
	for (k = 0; k < plan->steps->len / 2; k++)
	{
		gpointer t = plan->steps->pdata[k];

		plan->steps->pdata[k] = plan->steps->pdata[plan->steps->len - 1 - k];
		plan->steps->pdata[plan->steps->len - 1 - k] = t;
	}
	/* 3. a step is ready when everything it takes is in hand now */
	for (k = 0; k < plan->steps->len; k++)
	{
		CraftRecipePlanStep *s = g_ptr_array_index(plan->steps, k);
		guint j;

		s->ready = TRUE;
		for (j = 0; j < s->entry->inputs->len; j++)
		{
			const CraftRecipePart *in = g_ptr_array_index(s->entry->inputs, j);

			GPtrArray *members = (in->name[0] == '#') ? craft_recipe_index_tag_members(self, in->name) : NULL;
			guint64 has = (members == NULL) ? have_of(&p, resolve_tag(&p, in->name)) : 0;
			guint m;

			for (m = 0; members != NULL && m < members->len; m++)
				has += have_of(&p, g_ptr_array_index(members, m));
			if (has < (guint64)in->count * s->runs)
				s->ready = FALSE;
		}
		if (s->entry->tool[0] != '\0' && have_of(&p, s->entry->tool) == 0)
			s->ready = FALSE;
	}
	g_ptr_array_sort(plan->raw, raw_cmp);

	g_hash_table_unref(p.chosen);
	g_hash_table_unref(p.depth);
	g_hash_table_unref(p.stack);
	g_hash_table_unref(p.tag_pick);
	g_hash_table_unref(p.lent);
	return plan;
}
