/* test-guide.c - the guided first hours (0.71)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every guide the game ships can be followed: what its steps name exists,
 * can be had, and is researched by an earlier step where the tech tree
 * locks it.  The file reader refuses what is wrong and orders chapters
 * (extends, skip, after).  In a world with a mod's guide: each kind of
 * goal, progress out of order, skip, off, on, restart and chapters,
 * where the tech tree is off, over a restart, for who has played before,
 * and with a spoilt player file.
 */

#include "librecraft.h"
#include "craft-test-bot.h"
#include "server/craft-server-private.h"

#include <math.h>
#include <string.h>

typedef struct
{
	gchar             *dir;
	gchar             *mods;
	CraftConfig       *config;
	CraftServer       *server;
	Bot               *bot;
	CraftItemRegistry *items;
	LrgVoxelBlockRegistry *reg;
	gint               x;
	gint               z;
} World;

#define ITEM(n) craft_item_registry_lookup(w->items, (n))

static void
write_file(
	const gchar *dir,
	const gchar *name,
	const gchar *text
){
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);

	g_mkdir_with_parents(parent, 0755);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

/* ── the shipped guides ──────────────────────────────────────────────── */

/* had: @name can be got hold of: found, or made by what is researched so far */
static gboolean
had(
	CraftRecipeIndex *index,
	const gchar      *name,
	GHashTable       *researched
){
	const gchar *node = NULL;

	return !craft_recipe_index_locked_by(index, name, &node, NULL) || g_hash_table_contains(researched, node);
}

static void
test_shipped(void)
{
	static const gchar *const guides[] = { "survival", "creative-world", "wilderness", "scavenger", "zombie-survival", "zombie-train",
	                                       "haul-or-nothing" };
	static const gchar *const mobs[] = { "zombie", "cinder_colossus", "zombie_runner", "zombie_brute", "zombie_screamer", "zombie_crawler", NULL };
	static const gchar *const places[] = { "metro", "town", "village", "hamlet", "compound", NULL };
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(reg, NULL, NULL);
	g_autoptr(CraftRecipeIndex) index = craft_recipe_index_new();
	g_autoptr(CraftVehicleTable) vehicles = craft_vehicle_table_load(NULL, NULL);
	g_autoptr(GHashTable) tags = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_build_filename(craft_get_data_dir(), "guides", NULL);
	const gchar *dirs[2];
	g_autofree gchar *buildings = NULL;
	guint g;
	guint i;
	guint k;

	dirs[0] = dir;
	dirs[1] = NULL;
	{
		g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "worldgen", "city2.yaml", NULL);

		g_assert_true(g_file_get_contents(path, &buildings, NULL, NULL));
	}
	tags = craft_item_tags_load(items, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(craft_recipe_index_load_dir(index, NULL, TRUE, &error));
	craft_recipe_index_finish(index);
	for (g = 0; g < G_N_ELEMENTS(guides); g++)
	{
		g_autoptr(CraftGuide) guide = craft_guide_load(dirs, guides[g], tags, &error);
		g_autoptr(GHashTable) done = g_hash_table_new(g_str_hash, g_str_equal);

		g_assert_no_error(error);
		g_assert_cmpuint(guide->steps->len, >=, 3);
		for (i = 0; i < guide->steps->len; i++)
		{
			const CraftGuideStep *s = g_ptr_array_index(guide->steps, i);
			const gchar *p;
			gboolean any = FALSE;

			for (k = 0; s->near != NULL && s->near[k] != NULL; k++)
			{
				g_autofree gchar *line = g_strdup_printf("  - name: %s\n", s->near[k]);

				if (!craft_guide_near_is_far(s->near[k]) && strstr(buildings, line) == NULL)
					g_error("%s: %s: no building is called %s", guides[g], s->id, s->near[k]);
			}
			/* the panel is small: a step says it in three lines or four */
			g_assert_cmpuint(strlen(s->text), <=, 230);
			if (s->calm != NULL)
			{
				g_assert_cmpuint(strlen(s->calm), <=, 230);
				g_assert_null(strstr(s->calm, "horde"));
			}
			g_assert_cmpuint(strlen(s->title), <=, 40);
			for (p = strchr(s->text, '{'); p != NULL; p = strchr(p + 1, '{'))
			{
				const gchar *end = strchr(p, '}');
				g_autofree gchar *key = NULL;
				g_autofree gchar *path = NULL;

				g_assert_nonnull(end);
				key = g_strndup(p + 1, (gsize)(end - p - 1));
				path = g_strconcat("client.controls.keys.", key, NULL);
				if (craft_config_schema_lookup(path) == NULL)
					g_error("guide %s: %s: no key is called %s", guides[g], s->id, key);
			}
			for (k = 0; s->names[k] != NULL; k++)
			{
				const gchar *n = s->names[k];

				switch (s->goal)
				{
				case CRAFT_GUIDE_GOAL_KILL:
					g_assert_true(g_strv_contains(mobs, n));
					any = TRUE;
					break;
				case CRAFT_GUIDE_GOAL_MEET:
					g_assert_cmpstr(n, ==, "trader");
					any = TRUE;
					break;
				case CRAFT_GUIDE_GOAL_REACH:
					g_assert_true(g_strv_contains(places, n));
					any = TRUE;
					break;
				case CRAFT_GUIDE_GOAL_DRIVE:
					if (strcmp(n, "train") != 0 && craft_vehicle_table_lookup(vehicles, n) == NULL)
						g_error("guide %s: %s: nothing that drives is called %s", guides[g], s->id, n);
					any = TRUE;
					break;
				case CRAFT_GUIDE_GOAL_FUEL:
					g_assert_cmpstr(n, ==, "train");
					any = TRUE;
					break;
				case CRAFT_GUIDE_GOAL_RESEARCH:
					g_hash_table_add(done, (gpointer)n);
					any = TRUE;
					break;
				default:
					if (craft_item_registry_lookup(items, n) == CRAFT_ITEM_NONE &&
					    lrg_voxel_block_registry_lookup(reg, n) == LRG_VOXEL_AIR)
						g_error("guide %s: %s: nothing is called %s", guides[g], s->id, n);
					if (s->goal == CRAFT_GUIDE_GOAL_CRAFT)
					{
						GPtrArray *making = craft_recipe_index_making(index, n);

						any |= making != NULL && making->len > 0 && had(index, n, done);
					}
					else
						any |= had(index, n, done);
				}
			}
			/* a creative world has everything */
			if (!any && s->names[0] != NULL && g_strcmp0(guides[g], "creative-world") != 0)
				g_error("guide %s: %s: nothing before it unlocks what it asks for", guides[g], s->id);
		}
	}
}

/* every shipped mode names a guide that loads */
/* a node and all it requires are known */
static void
learn(
	CraftResearchTable      *table,
	const CraftResearchNode *n,
	gboolean                *known
){
	guint i;

	if (n == NULL || known[n->index])
		return;
	known[n->index] = TRUE;
	for (i = 0; i < n->requires->len; i++)
		learn(table, craft_research_table_get(table, g_array_index(n->requires, guint, i)), known);
}

/* what stands in the way of @item, NULL when there is a way to it: every way
 * counts, by hand or machine, and what is dug, grown, bought or found.  @open
 * holds what is being looked at (a thing is no way to itself), @can what is
 * settled: name → "" or what is missing (owned) */
static const gchar *
in_the_way(
	CraftRecipeIndex *index,
	const gchar      *item,
	GHashTable       *locked,
	GHashTable       *loot,
	GHashTable       *open,
	GHashTable       *can
){
	const gchar *settled = g_hash_table_lookup(can, item);
	const gchar *missing = NULL;
	GPtrArray *ways;
	gboolean found = FALSE;
	guint i;
	guint k;

	if (settled != NULL)
		return (*settled != '\0') ? settled : NULL;
	if (g_hash_table_contains(loot, item))
		return NULL;
	if (item[0] == '#')
	{
		GPtrArray *members = craft_recipe_index_tag_members(index, item);

		for (i = 0; members != NULL && i < members->len; i++)
		{
			missing = in_the_way(index, g_ptr_array_index(members, i), locked, loot, open, can);
			if (missing == NULL)
				return NULL;
		}
		return (missing != NULL) ? missing : item;
	}
	if (g_hash_table_contains(open, item))
		return item;
	ways = craft_recipe_index_making(index, item);
	g_hash_table_add(open, (gpointer)item);
	for (i = 0; ways != NULL && i < ways->len && !found; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(ways, i);
		const gchar *no = NULL;

		if (craft_recipe_kind_is_source(e->kind))
		{
			found = TRUE;
			break;
		}
		if (g_hash_table_contains(locked, item))
			no = item;
		/* (the machine for it has to be made as well, and the mould or die) */
		if (no == NULL && e->station != NULL && *e->station != '\0')
			no = in_the_way(index, e->station, locked, loot, open, can);
		if (no == NULL && e->tool != NULL && *e->tool != '\0')
			no = in_the_way(index, e->tool, locked, loot, open, can);
		for (k = 0; no == NULL && k < e->inputs->len; k++)
			no = in_the_way(index, ((CraftRecipePart *)g_ptr_array_index(e->inputs, k))->name, locked, loot, open, can);
		found = no == NULL;
		if (missing == NULL)
			missing = no;
	}
	g_hash_table_remove(open, item);
	/* (nothing makes it: it is there for the taking) */
	if (ways == NULL || ways->len == 0)
		found = TRUE;
	/* (what failed because of itself further up may still have a way: only the
	 * outermost answer is kept) */
	if (found || g_hash_table_size(open) == 0)
		g_hash_table_insert(can, g_strdup(item), g_strdup(found ? "" : missing));
	return found ? NULL : (g_hash_table_lookup(can, item) != NULL) ? g_hash_table_lookup(can, item) : missing;
}

/*
 * the guide asks for nothing before its time (0.97): what a step wants made,
 * and the samples of what it wants researched, can be made with what the steps
 * before it had one research.  A robot was asked for a chapter before rubber
 */
static void
test_order(void)
{
	static const gchar *const guides[] = { "survival", "creative-world", "wilderness", "scavenger", "living-world", "zombie-survival", "zombie-train", "haul-or-nothing" };
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(reg, NULL, NULL);
	g_autoptr(CraftRecipeIndex) index = craft_recipe_index_new();
	g_autoptr(CraftResearchTable) table = craft_research_table_load(NULL, items, NULL);
	g_autofree gchar *dir = g_build_filename(craft_get_data_dir(), "guides", NULL);
	const gchar *dirs[2] = { NULL, NULL };
	g_autoptr(GHashTable) tags = craft_item_tags_load(items, NULL, NULL);
	g_autofree gchar *looted = NULL;
	guint wrong = 0;
	guint g;

	dirs[0] = dir;
	{
		g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "loot.yaml", NULL);

		g_assert_true(g_file_get_contents(path, &looted, NULL, NULL));
	}
	g_assert_nonnull(table);
	g_assert_true(craft_recipe_index_load_dir(index, NULL, TRUE, NULL));
	craft_recipe_index_finish(index);
	for (g = 0; g < G_N_ELEMENTS(guides); g++)
	{
		g_autoptr(CraftGuide) guide = craft_guide_load(dirs, guides[g], tags, NULL);
		g_autofree gboolean *known = g_new0(gboolean, craft_research_table_get_count(table));
		/* (in the towns' modes one lives off what others left) */
		gboolean scavenged = g_str_has_prefix(guides[g], "zombie-") || strcmp(guides[g], "haul-or-nothing") == 0;
		g_autoptr(GHashTable) loot = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
		g_autoptr(GRegex) thing = g_regex_new("\\bitem: ([a-z0-9_]+)", 0, 0, NULL);
		g_autoptr(GMatchInfo) hit = NULL;
		guint i;

		if (scavenged)
			for (g_regex_match(thing, looted, 0, &hit); g_match_info_matches(hit); g_match_info_next(hit, NULL))
				g_hash_table_add(loot, g_match_info_fetch(hit, 1));
		for (i = 0; i < guide->steps->len; i++)
		{
			const CraftGuideStep *s = g_ptr_array_index(guide->steps, i);
			g_autoptr(GHashTable) locked = g_hash_table_new(g_str_hash, g_str_equal);
			g_autoptr(GHashTable) open = g_hash_table_new(g_str_hash, g_str_equal);
			g_autoptr(GHashTable) can = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
			g_autofree gchar *first = NULL;
			gboolean fine = FALSE;
			guint k;
			guint m;

			for (k = 0; k < craft_research_table_get_count(table); k++)
			{
				const CraftResearchNode *n = craft_research_table_get(table, k);

				for (m = 0; !known[k] && m < n->unlocks->len; m++)
					g_hash_table_add(locked, (gpointer)craft_item_registry_get(items, g_array_index(n->unlocks, guint16, m))->name);
			}
			if (s->goal == CRAFT_GUIDE_GOAL_RESEARCH)
			{
				for (k = 0; s->names[k] != NULL; k++)
				{
					const CraftResearchNode *n = craft_research_table_lookup(table, s->names[k]);

					for (m = 0; n != NULL && m < n->n_samples && first == NULL; m++)
						first = g_strdup(in_the_way(index, craft_item_registry_get(items, n->samples[m].item)->name, locked, loot, open, can));
					/* (and what it requires was asked for: "The Deep" was, and
					 * never the black powder it wants) */
					for (m = 0; n != NULL && m < n->requires->len && first == NULL; m++)
						if (!known[g_array_index(n->requires, guint, m)])
							first = g_strdup(craft_research_table_get(table, g_array_index(n->requires, guint, m))->id);
					learn(table, n, known);
				}
				fine = first == NULL;
			}
			else if (s->goal == CRAFT_GUIDE_GOAL_HAVE || s->goal == CRAFT_GUIDE_GOAL_CRAFT || s->goal == CRAFT_GUIDE_GOAL_PLACE ||
			         s->goal == CRAFT_GUIDE_GOAL_WEAR)
				/* one of them is enough */
				for (k = 0; s->names[k] != NULL && !fine; k++)
				{
					g_autofree gchar *what = g_strdup(in_the_way(index, s->names[k], locked, loot, open, can));

					fine = what == NULL;
					if (first == NULL)
						first = g_steal_pointer(&what);
				}
			else
				fine = TRUE;
			if (fine)
				continue;
			g_printerr("%s: \"%s\" (%s) needs %s, which nothing before it has one research\n", guides[g], s->title, s->id, first);
			wrong++;
		}
	}
	g_assert_cmpuint(wrong, ==, 0);
}

/*
 * and the tree itself has no dead end (0.97): what a node wants as samples
 * can be made with what it requires; and of what it unlocks something can be
 * made at once.  (Not all: a musket wants a barrel from another branch, and the
 * recipe book says so.)  Archery taught a bow strung with rubber
 */
static void
test_tree(void)
{
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(reg, NULL, NULL);
	g_autoptr(CraftRecipeIndex) index = craft_recipe_index_new();
	g_autoptr(CraftResearchTable) table = craft_research_table_load(NULL, items, NULL);
	g_autoptr(GHashTable) none = g_hash_table_new(g_str_hash, g_str_equal);
	guint wrong = 0;
	guint pass;
	guint i;
	guint k;
	guint m;

	g_assert_nonnull(table);
	g_assert_true(craft_recipe_index_load_dir(index, NULL, TRUE, NULL));
	craft_recipe_index_finish(index);
	for (i = 0; i < craft_research_table_get_count(table); i++)
	{
		const CraftResearchNode *n = craft_research_table_get(table, i);
		g_autofree gboolean *known = g_new0(gboolean, craft_research_table_get_count(table));

		for (k = 0; k < n->requires->len; k++)
			learn(table, craft_research_table_get(table, g_array_index(n->requires, guint, k)), known);
		/* and what a desk works out only with power comes after the wire for it */
		{
			const CraftResearchNode *wire = craft_research_table_unlocked_by(table, craft_item_registry_lookup(items, "cable"));

			if (!n->by_hand && wire != NULL && !known[wire->index])
			{
				g_printerr("%s takes a desk with power, and does not require %s\n", n->id, wire->id);
				wrong++;
			}
		}
		for (pass = 0; pass < 2; pass++)
		{
			g_autoptr(GHashTable) locked = g_hash_table_new(g_str_hash, g_str_equal);
			g_autoptr(GHashTable) open = g_hash_table_new(g_str_hash, g_str_equal);
			g_autoptr(GHashTable) can = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
			g_autofree gchar *first = NULL;
			guint fine = 0;

			known[i] = pass == 1;
			for (k = 0; k < craft_research_table_get_count(table); k++)
				for (m = 0; !known[k] && m < craft_research_table_get(table, k)->unlocks->len; m++)
					g_hash_table_add(locked, (gpointer)craft_item_registry_get(items, g_array_index(craft_research_table_get(table, k)->unlocks, guint16, m))->name);
			for (k = 0; k < (pass == 0 ? n->n_samples : n->unlocks->len); k++)
			{
				const gchar *item = craft_item_registry_get(items, pass == 0 ? n->samples[k].item : g_array_index(n->unlocks, guint16, k))->name;
				const gchar *no = in_the_way(index, item, locked, none, open, can);

				if (no == NULL)
					fine++;
				else if (first == NULL)
					first = g_strdup_printf("%s, which wants %s", item, no);
			}
			if (first == NULL || (pass == 1 && fine > 0))
				continue;
			g_printerr("%s %s %s: not among what it requires\n", n->id, pass == 0 ? "is researched with" : "unlocks only things like", first);
			wrong++;
		}
	}
	g_assert_cmpuint(wrong, ==, 0);
}

/* a first meal counts whatever it is: canned soup did not, and "Eat something"
 * came back for ever (0.97) */
static void
test_every_meal(void)
{
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(reg, NULL, NULL);
	g_autofree gchar *dir = g_build_filename(craft_get_data_dir(), "guides", NULL);
	const gchar *dirs[2] = { NULL, NULL };
	g_autoptr(GHashTable) tags = NULL;
	g_autoptr(CraftGuide) guide = NULL;
	g_autoptr(GError) error = NULL;
	const CraftGuideStep *step = NULL;
	guint meals = 0;
	guint i;

	dirs[0] = dir;
	tags = craft_item_tags_load(items, NULL, &error);
	g_assert_no_error(error);
	guide = craft_guide_load(dirs, "survival", tags, &error);
	g_assert_no_error(error);
	for (i = 0; i < guide->steps->len && step == NULL; i++)
	{
		const CraftGuideStep *k = g_ptr_array_index(guide->steps, i);

		if (k->goal == CRAFT_GUIDE_GOAL_CONSUME && g_strv_contains((const gchar * const *)k->names, "bread"))
			step = k;
	}
	g_assert_nonnull(step);
	for (i = 1; i < craft_item_registry_get_count(items); i++)
	{
		const CraftItemDef *def = craft_item_registry_get(items, (guint16)i);

		if (def == NULL || def->food <= 0 || strstr(def->name, "rotten") != NULL)
			continue;
		meals++;
		if (!g_strv_contains((const gchar * const *)step->names, def->name))
			g_error("the guide does not count %s as a meal", def->name);
	}
	g_assert_cmpuint(meals, >=, 20);
}

static void
test_modes_have_guides(void)
{
	g_autoptr(CraftWorldModeTable) table = craft_world_mode_table_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_build_filename(craft_get_data_dir(), "modes", NULL);
	g_autofree gchar *gdir = g_build_filename(craft_get_data_dir(), "guides", NULL);
	static const gchar *const modes[] = { "survival", "creative-world", "wilderness", "scavenger", "zombie-survival", "zombie-train",
	                                      "haul-or-nothing" };
	guint i;

	g_assert_true(craft_world_mode_table_load_dir(table, dir, &error));
	g_assert_no_error(error);
	for (i = 0; i < G_N_ELEMENTS(modes); i++)
	{
		g_autoptr(CraftWorldModeSettings) s = craft_world_mode_table_resolve(table, modes[i], &error);

		g_assert_no_error(error);
		g_assert_cmpstr(s->guide, ==, modes[i]);
		{
			g_autofree gchar *file = g_strconcat(s->guide, ".yaml", NULL);
			g_autofree gchar *path = g_build_filename(gdir, file, NULL);

			g_assert_true(g_file_test(path, G_FILE_TEST_IS_REGULAR));
		}
	}
}

/* ── the file reader ─────────────────────────────────────────────────── */

#define STEP(id) "      - { id: " id ", title: T, text: X, goal: { have: [dirt] } }\n"
#define CHAPTER(id) "  - id: " id "\n    title: C\n"

/* order: the guide's step ids, joined */
static gchar *
order(
	const gchar *const *dirs,
	const gchar        *name
){
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftGuide) g = craft_guide_load(dirs, name, NULL, &error);
	GString *out = g_string_new(NULL);
	guint i;

	g_assert_no_error(error);
	for (i = 0; i < g->steps->len; i++)
		g_string_append_printf(out, "%s%s", i > 0 ? " " : "", ((CraftGuideStep *)g_ptr_array_index(g->steps, i))->id);
	return g_string_free(out, FALSE);
}

static void
test_reader(void)
{
	static const gchar *const wrong[] = {
		"chapters: []\n",
		"[1, 2]\n",
		"chapters:\n" CHAPTER("a") "    steps: []\n",
		"chapters:\n  - { title: no id, steps: [] }\n",
		"chapters:\n" CHAPTER("a") "    steps:\n      - { id: x, title: T, goal: { have: [dirt] } }\n",
		"chapters:\n" CHAPTER("a") "    steps:\n      - { id: \"../x\", title: T, text: X, goal: { have: [dirt] } }\n",
		"chapters:\n" CHAPTER("a") "    steps:\n      - { id: x, title: T, text: X }\n",
		"chapters:\n" CHAPTER("a") "    steps:\n      - { id: x, title: T, text: X, goal: { dance: [dirt] } }\n",
		"chapters:\n" CHAPTER("a") "    steps:\n      - { id: x, title: T, text: X, goal: { have: [dirt], craft: [dirt] } }\n",
		"chapters:\n" CHAPTER("a") "    steps:\n      - { id: x, title: T, text: X, goal: { have: [] } }\n",
		"chapters:\n" CHAPTER("a") "    steps:\n      - { id: x, title: T, text: X, goal: { have: dirt } }\n",
		"chapters:\n" CHAPTER("a") "    steps:\n      - { id: x, title: T, text: X, goal: { have: [\"#nothing\"] } }\n",
		"chapters:\n" CHAPTER("a") "    steps:\n      - { id: x, title: T, text: X, goal: { have: [dirt], count: 0 } }\n",
		"chapters:\n" CHAPTER("a") "    steps:\n      - { id: x, title: T, text: X, goal: { nights: 99999 } }\n",
		"chapters:\n" CHAPTER("a") "    steps:\n      - { id: x, title: T, text: X, goal: { cars: 0 } }\n",
		"chapters:\n" CHAPTER("a") "    steps:\n      - { id: x, title: T, text: X, goal: { drive: 300 } }\n",
		"chapters:\n" CHAPTER("a") "    steps:\n" STEP("x") STEP("x"),
		"chapters:\n" CHAPTER("a") "    after: nowhere\n    steps:\n" STEP("x"),
		"extends: wrong\nchapters:\n" CHAPTER("a") "    steps:\n" STEP("x"),
		"extends: ../../etc/passwd\nchapters:\n" CHAPTER("a") "    steps:\n" STEP("x"),
		"extends: missing\nchapters:\n" CHAPTER("a") "    steps:\n" STEP("x"),
		"chapters: \"text\"\n",
		"chapters:\n" CHAPTER("a") "    steps:\n      - { id: x, title: T, text: X, back: refinery, goal: { break: [dirt] } }\n",
		"chapters:\n" CHAPTER("a") "    steps:\n      - { id: x, title: T, text: X, back: { count: 2 }, goal: { break: [dirt] } }\n",
		"chapters:\n" CHAPTER("a") "    steps:\n      - { id: x, title: T, text: X, back: { refinery: gasoline_canister, count: 0 }, goal: { break: [dirt] } }\n",
		"chapters:\n" CHAPTER("a") "    steps:\n      - { id: x, title: T, text: X, back: { refinery: gasoline_canister }, near: [oil_seep], goal: { break: [dirt] } }\n",
		"{ unclosed\n",
	};
	g_autofree gchar *root = bot_tmp_dir();
	g_autofree gchar *mod = g_build_filename(root, "mod", NULL);
	const gchar *dirs[3];
	guint i;

	dirs[0] = root;
	dirs[1] = mod;
	dirs[2] = NULL;
	for (i = 0; i < G_N_ELEMENTS(wrong); i++)
	{
		g_autoptr(GError) error = NULL;

		write_file(root, "wrong.yaml", wrong[i]);
		if (craft_guide_load(dirs, "wrong", NULL, &error) != NULL)
			g_error("taken: %s", wrong[i]);
		g_assert_nonnull(error);
	}
	{
		g_autoptr(GError) error = NULL;

		g_assert_null(craft_guide_load(dirs, "../wrong", NULL, &error));
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT);
	}
	/* its own chapters first, the parent's after, but for the skipped;
	 * `after:` puts one behind a parent's */
	write_file(root, "base.yaml", "chapters:\n" CHAPTER("a") "    steps:\n" STEP("a1") STEP("a2") CHAPTER("b") "    steps:\n" STEP("b1")
	                              CHAPTER("c") "    steps:\n" STEP("c1"));
	write_file(root, "kid.yaml", "extends: base\nskip: [b]\nchapters:\n" CHAPTER("k") "    steps:\n" STEP("k1") CHAPTER("m")
	                             "    after: a\n    steps:\n" STEP("m1") STEP("m2"));
	{
		g_autofree gchar *base = order(dirs, "base");
		g_autofree gchar *kid = order(dirs, "kid");

		g_assert_cmpstr(base, ==, "a1 a2 b1 c1");
		g_assert_cmpstr(kid, ==, "k1 a1 a2 m1 m2 c1");
	}
	/* a mod's file of the same name stands for the game's; a chapter of the
	 * same id stands for the parent's */
	write_file(mod, "base.yaml", "chapters:\n" CHAPTER("a") "    steps:\n" STEP("z1"));
	write_file(root, "kid.yaml", "extends: base\nchapters:\n" CHAPTER("a") "    steps:\n" STEP("k1"));
	{
		g_autofree gchar *base = order(dirs, "base");
		g_autofree gchar *kid = order(dirs, "kid");

		g_assert_cmpstr(base, ==, "z1");
		g_assert_cmpstr(kid, ==, "k1");
	}
	bot_rm_rf(root);
}

/* ── in a world ──────────────────────────────────────────────────────── */

static const gchar guide_text[] =
	"chapters:\n"
	"  - id: first\n"
	"    title: First things\n"
	"    steps:\n"
	"      - { id: logs, title: Get logs, text: \"{attack} a tree\", goal: { have: [\"#logs\"], count: 2 } }\n"
	"      - { id: far, title: Find a village, text: X, goal: { reach: [village] } }\n"
	"      - { id: planks, title: Make planks, text: X, goal: { craft: [\"#planks\"], count: 4 } }\n"
	"      - { id: dirt, title: Place dirt, text: X, goal: { place: [dirt], count: 2 } }\n"
	"      - { id: dig, title: Dig, text: X, goal: { break: [grass] } }\n"
	"      - { id: chest, title: Use a chest, text: X, goal: { use: [chest] } }\n"
	"  - id: second\n"
	"    title: Second things\n"
	"    steps:\n"
	"      - { id: study, title: Research, text: X, goal: { research: [research] } }\n"
	"      - { id: eat, title: Eat, text: X, goal: { consume: [apple] } }\n"
	"      - { id: drink, title: Drink, text: X, goal: { consume: [water_bottle] } }\n"
	"      - { id: night, title: A night, text: X, goal: { nights: 1 } }\n"
	"      - { id: fight, title: Fight, text: X, goal: { kill: [zombie] } }\n"
	"      - { id: safe, title: Keep it safe, text: X, goal: { secure: 1 } }\n";

static void
start(
	World *w
){
	g_autoptr(GError) error = NULL;

	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0);
	w->x = (gint)floor(w->bot->spawn[0]);
	w->z = (gint)floor(w->bot->spawn[2]);
	BOT_WAIT(w->bot, bot_block(w->bot, w->x + 1, 64, w->z) > 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->bot->spawn[0], 65.0, w->bot->spawn[2], 0.0, 0.0, TRUE));
	bot_pump(w->bot, 200);
}

static void
stop(
	World *w
){
	bot_free(w->bot);
	w->bot = NULL;
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
}

static void
setup(
	World         *w,
	gconstpointer  data
){
	const gchar *paths[2];
	const gchar *disabled[] = { NULL };

	w->dir = bot_tmp_dir();
	w->mods = g_build_filename(w->dir, "mods", NULL);
	write_file(w->mods, "gmode/mod.yaml", "id: gmode\nversion: \"1\"\nside: server\napi: 1\n");
	write_file(w->mods, "gmode/modes/guide-test.yaml",
	           "extends: survival\nlabel: Guide test\ndescription: a guide\nworld: { generator: flat }\n"
	           "guide: guide-test\nsystems: { monsters: false }\nneeds: { water: true, water_rate: 10 }\ninventory: { system: grid, secure_container: alpha_container }\n");
	write_file(w->mods, "gmode/guides/guide-test.yaml", guide_text);
	/* and a chapter beside the way */
	write_file(w->mods, "gmode/modes/guide-aside.yaml", "extends: guide-test\nlabel: Guide aside\ndescription: a guide\nguide: guide-aside\n");
	write_file(w->mods, "gmode/guides/guide-aside.yaml",
	           "chapters:\n"
	           "  - id: one\n    title: One\n    steps:\n      - { id: a, title: Step A, text: X, goal: { break: [bedrock] } }\n"
	           "  - id: two\n    title: Two\n    aside: true\n    steps:\n      - { id: b, title: Step B, text: X, goal: { break: [bedrock] } }\n"
	           "  - id: three\n    title: Three\n    steps:\n      - { id: c, title: Step C, text: X, goal: { research: [research] } }\n"
	           "      - { id: d, title: Step D, text: X, goal: { break: [bedrock] } }\n");
	/* machines that have to run */
	write_file(w->mods, "gmode/modes/guide-run.yaml", "extends: guide-test\nlabel: Guide run\ndescription: a guide\nguide: guide-run\n");
	write_file(w->mods, "gmode/guides/guide-run.yaml",
	           "chapters:\n"
	           "  - id: power\n    title: Power\n    steps:\n"
	           "      - { id: lamp, title: A lamp, text: X, goal: { run: [incandescent_lamp] } }\n"
	           "      - { id: jack, title: Pump, text: X, goal: { run: [pumpjack] } }\n"
	           "      - { id: end, title: The end, text: X, goal: { break: [bedrock] } }\n");
	/* the way back to a machine of their own */
	write_file(w->mods, "gmode/modes/guide-back.yaml", "extends: guide-test\nlabel: Guide back\ndescription: a guide\nguide: guide-back\ninventory: { system: classic }\n");
	write_file(w->mods, "gmode/guides/guide-back.yaml",
	           "chapters:\n"
	           "  - id: industry\n    title: Industry\n    steps:\n"
	           "      - { id: chemistry, title: Chemistry, text: X, back: { refinery: gasoline_canister, count: 2 }, goal: { research: [chemistry] } }\n");
	/* a world of cities, with the old trading villages between them */
	write_file(w->mods, "gmode/modes/guide-city.yaml",
	           "extends: guide-test\nlabel: Guide city\ndescription: a guide\nworld: { generator: city3 }\nguide: guide-city\n");
	write_file(w->mods, "gmode/guides/guide-city.yaml",
	           "chapters:\n  - id: out\n    title: Out\n    steps:\n"
	           "      - { id: far, title: Find a village, text: X, goal: { reach: [hamlet] } }\n"
	           "      - { id: who, title: Meet a trader, text: X, goal: { meet: [trader] } }\n"
	           "      - { id: dirt, title: Place dirt, text: X, goal: { place: [dirt] } }\n"
	           "      - { id: dig, title: Dig, text: X, near: [house_small, house_medium, bungalow, cottage, duplex, townhouse, farmhouse, convenience_store, corner_store], goal: { break: [bedrock] } }\n"
	           "      - { id: land, title: Find a pool, text: X, near: [lava_pool], goal: { break: [bedrock] } }\n"
	           "      - { id: oil, title: Find a seep, text: X, near: [oil_seep], goal: { break: [bedrock] } }\n");
	paths[0] = w->mods;
	paths[1] = NULL;
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.mode", g_strcmp0(data, "city") == 0 ? "guide-city" : g_strcmp0(data, "aside") == 0 ? "guide-aside" : g_strcmp0(data, "run") == 0 ? "guide-run" : g_strcmp0(data, "back") == 0 ? "guide-back" : "guide-test", NULL);
	craft_config_set_string(w->config, "server.world.seed", g_strcmp0(data, "city") == 0 ? "12" : "5", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_string(w->config, "server.progression.mode", g_strcmp0(data, "no-research") == 0 ? "off" : "player", NULL);
	craft_config_set_string_list(w->config, "server.mods.paths", paths, NULL);
	craft_config_set_string_list(w->config, "server.mods.disabled", disabled, NULL);
	w->reg = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->reg, NULL, NULL);
	start(w);
}

static void
teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	if (w->bot != NULL)
		stop(w);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->reg);
	bot_rm_rf(w->dir);
	g_free(w->dir);
	g_free(w->mods);
}

static void
command(
	World       *w,
	const gchar *line
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 150);
}

#define AT(title_) (w->bot->guide_state == 1 && g_strcmp0(w->bot->guide_title, (title_)) == 0)

/* hold: @item in the hand */
static void
hold(
	World       *w,
	const gchar *item
){
	guint i;

	for (i = 0; i < 200 && bot_count(w->bot, ITEM(item)) == 0; i++)
		bot_pump(w->bot, 25);
	for (i = 0; i < 96 && bot_count(w->bot, ITEM(item)) == 0; i++)
		if (w->bot->inv[i].count > 0)
			g_printerr("%s: slot %u has %s\n", item, i, craft_item_registry_get(w->items, w->bot->inv[i].item)->name);
	g_assert_cmpuint(bot_count(w->bot, ITEM(item)), >, 0);
	/* in the grid inventory a thing is bound to a quick slot first */
	for (i = 0; i < 96 && w->bot->inv[i].item != ITEM(item); i++)
		;
	g_assert_cmpuint(i, <, 96);
	if (i >= 9)
	{
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_GRID_QUICK, "(uu)", i, 4u));
		i = 4;
		BOT_WAIT(w->bot, w->bot->inv[4].item == ITEM(item));
	}
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	bot_pump(w->bot, 60);
}

static void
test_goals(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	const gchar *cells[] = { "oak_log", "", "", "", NULL };
	guint cheers;
	guint n;

	(void)data;
	/* a new player is shown the first step at once */
	BOT_WAIT(b, AT("Get logs"));
	g_assert_cmpstr(b->guide_chapter, ==, "First things");
	g_assert_cmpuint(b->guide_number, ==, 1);
	g_assert_cmpuint(b->guide_total, ==, 6);
	g_assert_cmpuint(b->guide_cheers, ==, 0);

	/* a backpack (gear slot 1): pockets hold little */
	command(w, "/gamemode creative");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CREATIVE_SET, "(uqq)", 100u, ITEM("daypack"), (guint16)1));
	command(w, "/gamemode survival");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_GRID_PUT, "(uuiib)", 10u, 1u, 0, 0, FALSE));
	BOT_WAIT(b, b->grid_gear[1].item == ITEM("daypack"));

	/* ahead of its turn: dirt placed now counts for later */
	command(w, "/give Hero dirt 2");
	hold(w, "dirt");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + 2, 65, w->z, ITEM("dirt")));
	BOT_WAIT(b, bot_block(b, w->x + 2, 65, w->z) == (gint)ITEM("dirt"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + 2, 65, w->z + 1, ITEM("dirt")));
	BOT_WAIT(b, bot_block(b, w->x + 2, 65, w->z + 1) == (gint)ITEM("dirt"));

	/* have: any of a tag's, the count shown, done with the second; a flat
	 * world has no village: that step is passed over */
	command(w, "/give Hero oak_log 1");
	BOT_WAIT(b, AT("Get logs") && g_strcmp0(b->guide_progress, "1/2") == 0);
	command(w, "/give Hero birch_log 1");
	BOT_WAIT(b, AT("Make planks"));
	g_assert_cmpuint(b->guide_cheers, ==, 1);
	g_assert_false(b->guide_place);

	/* craft; placing is done already: on to digging */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RECIPE_FILL, "(^asb)", cells, FALSE));
	BOT_WAIT(b, b->output.item == ITEM("oak_planks"));
	g_assert_true(AT("Make planks"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 45, CRAFT_CLICK_LEFT));
	BOT_WAIT(b, AT("Dig"));

	/* break */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG_START, "(iii)", w->x + 1, 64, w->z));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", w->x + 1, 64, w->z));
	BOT_WAIT(b, AT("Use a chest"));

	/* use */
	{
		g_autofree gchar *fill = g_strdup_printf("/fill %d 65 %d %d 65 %d chest", w->x - 2, w->z, w->x - 2, w->z);

		command(w, fill);
	}
	BOT_WAIT(b, bot_block(b, w->x - 2, 65, w->z) == (gint)ITEM("chest"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", w->x - 2, 65, w->z));
	BOT_WAIT(b, AT("Research"));
	g_assert_cmpstr(b->guide_chapter, ==, "Second things");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));

	/* research; a meal is passed over while one is full (0.97), but not in a
	 * chapter one has asked for */
	command(w, "/research grant Hero research");
	BOT_WAIT(b, !AT("Research"));
	g_assert_false(AT("Eat"));
	command(w, "/guide chapter second");
	BOT_WAIT(b, AT("Eat"));

	/* consume: with a full stomach nothing is eaten and nothing counts */
	command(w, "/give Hero apple 2");
	hold(w, "apple");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0));
	bot_pump(b, 300);
	g_assert_true(AT("Eat"));
	command(w, "/guide skip");
	BOT_WAIT(b, AT("Drink"));
	/* they are thirsty by now (ten times as fast here) */
	command(w, "/give Hero water_bottle 1");
	hold(w, "water_bottle");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0));
	/* a night: day alone is not one, and by day what comes after it is shown
	 * (0.97); from the afternoon it is next; dusk, then the morning */
	command(w, "/time set 1000");
	/* (whoever asked for its chapter by name sees it by day as well) */
	bot_pump(b, 1200);
	g_assert_true(AT("A night"));
	command(w, "/guide chapter first");
	BOT_WAIT(b, AT("Fight"));
	bot_pump(b, 1200);
	g_assert_true(AT("Fight"));
	command(w, "/time set 10500");
	BOT_WAIT(b, AT("A night"));
	command(w, "/time set 14000");
	bot_pump(b, 1300);
	g_assert_true(AT("A night"));
	cheers = b->guide_cheers;
	command(w, "/time set 24100");
	BOT_WAIT(b, AT("Fight"));
	g_assert_cmpuint(b->guide_cheers, ==, cheers + 1);

	/* kill */
	command(w, "/time set 14000");
	command(w, "/give Hero steel_sword 1");
	hold(w, "steel_sword");
	command(w, "/summon zombie");
	cheers = b->guide_cheers;
	for (n = 0; n < 200 && AT("Fight"); n++)
	{
		GHashTableIter iter;
		gpointer k;
		gpointer v;

		g_hash_table_iter_init(&iter, b->entities);
		while (g_hash_table_iter_next(&iter, &k, &v))
			if (g_strcmp0(v, "zombie") == 0)
			{
				bot_send(b, craft_packet_new_printf(CRAFT_PACKET_ATTACK, "(u)", GPOINTER_TO_UINT(k)));
				break;
			}
		bot_pump(b, 150);
	}
	g_assert_true(AT("Keep it safe"));
	g_assert_cmpuint(b->guide_cheers, ==, cheers + 1);

	/* the secure container (5: CRAFT_GRID_AT_SECURE) */
	command(w, "/gamemode creative");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CREATIVE_SET, "(uqq)", 100u, ITEM("dirt"), (guint16)1));
	command(w, "/gamemode survival");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_GRID_PUT, "(uuiib)", 5u, 0u, 0, 0, FALSE));
	BOT_WAIT(b, b->guide_state == 2);
	/* told once that it is over; from then on it is off, and says so */
	command(w, "/guide on");
	BOT_WAIT(b, bot_chat_contains(b, "You have done everything"));
}

static void
test_commands(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint packets;

	(void)data;
	BOT_WAIT(b, AT("Get logs"));
	/* the chapters and how far; the village step is not counted here */
	command(w, "/guide");
	BOT_WAIT(b, bot_chat_contains(b, "first (0/5), second (0/6)"));
	command(w, "/guide skip");
	BOT_WAIT(b, AT("Make planks"));
	g_assert_cmpuint(b->guide_cheers, ==, 0);
	/* a chapter: its steps first, then what is left */
	command(w, "/guide chapter second");
	BOT_WAIT(b, AT("Research"));
	command(w, "/guide chapter nowhere");
	g_assert_true(AT("Research"));
	/* off: nothing shown, nothing counted */
	command(w, "/guide off");
	BOT_WAIT(b, b->guide_state == 0);
	command(w, "/research grant Hero research");
	packets = b->guide_packets;
	bot_pump(b, 1300);
	g_assert_cmpuint(b->guide_packets, ==, packets);
	/* on: where it was; what is true already is seen at the next look */
	command(w, "/guide on");
	command(w, "/guide chapter second");
	BOT_WAIT(b, AT("Eat"));
	command(w, "/guide restart");
	BOT_WAIT(b, AT("Get logs"));
	command(w, "/guide dance");
	BOT_WAIT(b, bot_chat_contains(b, "usage: /guide"));

	/* over a restart: the steps done, the chapter asked for */
	command(w, "/guide skip");
	command(w, "/guide chapter second");
	BOT_WAIT(b, AT("Eat") || AT("Research"));
	BOT_WAIT(b, AT("Eat"));
	stop(w);
	start(w);
	b = w->bot;
	BOT_WAIT(b, AT("Eat"));
	command(w, "/guide");
	BOT_WAIT(b, bot_chat_contains(b, "first (1/5), second (1/6)"));

	/* who left it off is not shown it again */
	command(w, "/guide off");
	stop(w);
	start(w);
	b = w->bot;
	bot_pump(b, 1300);
	g_assert_cmpuint(b->guide_state, ==, 0);
}

/*
 * a chapter beside the way (0.97) comes in its turn, but whoever is past it
 * is not led back: they get it when all else is done
 */
static void
test_aside(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	BOT_WAIT(b, AT("Step A"));
	/* something further on is done: on from there, past the one beside it */
	command(w, "/guide chapter three");
	BOT_WAIT(b, AT("Step C"));
	command(w, "/guide skip");
	BOT_WAIT(b, AT("Step D"));
	command(w, "/guide chapter one");
	BOT_WAIT(b, AT("Step A"));
	command(w, "/guide skip");
	BOT_WAIT(b, AT("Step D"));
	/* asked for by name it is shown all the same */
	command(w, "/guide chapter two");
	BOT_WAIT(b, AT("Step B"));
	command(w, "/guide chapter three");
	BOT_WAIT(b, AT("Step D"));
	/* a mod is reloaded: the guide is read anew, and nobody is left with a
	 * step of the old one */
	command(w, "/mods reload gmode");
	bot_pump(b, 2600);
	g_assert_true(AT("Step D"));
	command(w, "/guide skip");
	BOT_WAIT(b, AT("Step B"));
}

/* fill: one block at @x, @y, @z, and the client has it */
static void
put_block(
	World       *w,
	gint         x,
	gint         y,
	gint         z,
	const gchar *block
){
	g_autofree gchar *line = g_strdup_printf("/fill %d %d %d %d %d %d %s", x, y, z, x, y, z, block);

	command(w, line);
	BOT_WAIT(w->bot, bot_block(w->bot, x, y, z) == (gint)ITEM(block));
}

/* run (0.100): a machine that only stands there is not enough; the prospector's
 * marker leads to the oil */
static void
test_run(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	CraftOilReservoir r;
	gint x = w->x + 3;
	gint z = w->z + 3;
	const guint32 seed = 5;
	g_autofree gchar *tp = NULL;

	(void)data;
	BOT_WAIT(b, AT("A lamp"));
	/* a lamp in the dark */
	put_block(w, x, 65, z, "incandescent_lamp");
	put_block(w, x + 1, 65, z, "cable");
	put_block(w, x + 2, 65, z, "combustion_generator");
	bot_pump(b, 1500);
	g_assert_true(AT("A lamp"));
	{
		g_autofree gchar *put = g_strdup_printf("/put %d 65 %d coal 8", x + 2, z);

		command(w, put);
	}
	BOT_WAIT(b, AT("Pump"));
	g_assert_false(b->guide_place);

	/* a pumpjack with power, but no oil below: the step waits */
	g_assert_false(craft_oil_reservoir_under(seed, x + 2, z + 2, -256, &r));
	put_block(w, x + 2, 65, z + 1, "cable");
	put_block(w, x + 2, 65, z + 2, "pumpjack");
	bot_pump(b, 1500);
	g_assert_true(AT("Pump"));

	/* the prospector shows the way, on the screen as well */
	g_assert_true(craft_oil_reservoir_nearest(seed, w->x, w->z, 1024, -256, &r));
	tp = g_strdup_printf("/tp %d 65 %d", r.center[0] - 40, r.center[2]);
	command(w, tp);
	BOT_WAIT(b, bot_block(b, r.center[0] - 40, 64, r.center[2]) > 0);
	command(w, "/give Hero prospector 1");
	hold(w, "prospector");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0));
	BOT_WAIT(b, b->guide_place);
	g_assert_true(AT("Pump"));
	g_assert_cmpfloat(fabs(b->guide_at[0] - (r.center[0] + 0.5)), <, 0.01);
	g_assert_cmpfloat(fabs(b->guide_at[1] - (r.center[2] + 0.5)), <, 0.01);
}

/* no tech tree: its steps are passed over */
static void
test_no_research(
	World         *w,
	gconstpointer  data
){
	(void)data;
	BOT_WAIT(w->bot, AT("Get logs"));
	command(w, "/guide chapter second");
	BOT_WAIT(w->bot, AT("Eat"));
	command(w, "/guide");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "second (0/5)"));
}

/* rewrite: Hero's file with @guide in place of its guide: part */
static void
rewrite(
	World       *w,
	const gchar *guide
){
	g_autofree gchar *path = g_build_filename(w->dir, "players", "Hero.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GString) out = g_string_new(NULL);
	g_auto(GStrv) lines = NULL;
	gboolean in = FALSE;
	guint i;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "\nguide:\n"));
	lines = g_strsplit(text, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
	{
		in = g_str_has_prefix(lines[i], "guide:") || (in && lines[i][0] == ' ');
		if (!in && lines[i][0] != '\0')
			g_string_append_printf(out, "%s\n", lines[i]);
	}
	g_string_append(out, guide);
	g_assert_true(g_file_set_contents(path, out->str, -1, NULL));
}

/* back (0.115): the marker leads to a machine of their own for what is fetched
 * there, then to the desk, stays through a new start, and goes with the machine */
static void
test_back(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x - 1;
	gint z = w->z + 2;
	g_autofree gchar *path = g_build_filename(w->dir, "players", "Hero.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *line = NULL;

	(void)data;
	BOT_WAIT(b, AT("Chemistry"));
	/* neither of the two stands anywhere, and somebody's refinery is not theirs */
	put_block(w, x, 65, z, "refinery");
	bot_pump(b, 1500);
	g_assert_false(b->guide_place);
	g_assert_cmpstr(b->guide_own, ==, "");

	/* one they work with is */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, 65, z));
	BOT_WAIT(b, b->guide_place);
	g_assert_cmpstr(b->guide_own, ==, "refinery");
	g_assert_cmpfloat(fabs(b->guide_at[0] - (x + 0.5)), <, 0.01);
	g_assert_cmpfloat(fabs(b->guide_at[1] - (z + 0.5)), <, 0.01);

	/* their file keeps it: nothing else tells whose it is */
	stop(w);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	line = g_strdup_printf("\"refinery\": [%d, 65, %d]", x, z);
	g_assert_nonnull(strstr(text, line));
	start(w);
	b = w->bot;
	BOT_WAIT(b, AT("Chemistry") && b->guide_place);
	g_assert_cmpstr(b->guide_own, ==, "refinery");

	/* one canister is not the two; with both, and no sulfur yet, it leads nowhere */
	command(w, "/give Hero gasoline_canister 1");
	bot_pump(b, 1500);
	g_assert_cmpstr(b->guide_own, ==, "refinery");
	command(w, "/give Hero gasoline_canister 1");
	BOT_WAIT(b, !b->guide_place);
	/* and with that to the desk they set down */
	command(w, "/give Hero research_desk 1");
	hold(w, "research_desk");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + 2, 65, z, ITEM("research_desk")));
	BOT_WAIT(b, bot_block(b, w->x + 2, 65, z) == (gint)ITEM("research_desk"));
	bot_pump(b, 1300);
	g_assert_false(b->guide_place);
	command(w, "/give Hero sulfur 4");
	BOT_WAIT(b, b->guide_place);
	g_assert_cmpstr(b->guide_own, ==, "research_desk");
	g_assert_cmpfloat(fabs(b->guide_at[0] - (w->x + 2.5)), <, 0.01);

	/* nonsense in the file is left out; and a desk it does not name (from before
	 * 0.115) is found, for it is theirs and stands about */
	stop(w);
	rewrite(w, "guide:\n  on: true\n  places:\n    \"refinery\": [99999999999999, 1, 2]\n    \"../x\": [1, 2, 3]\n"
	           "    \"tank\": [1, 2]\n    \"well\": 7\n");
	start(w);
	b = w->bot;
	BOT_WAIT(b, AT("Chemistry") && b->guide_place);
	g_assert_cmpstr(b->guide_own, ==, "research_desk");
	g_assert_cmpfloat(fabs(b->guide_at[0] - (w->x + 2.5)), <, 0.01);

	/* it is taken away: nothing leads there any more */
	put_block(w, w->x + 2, 65, z, "stone");
	BOT_WAIT(b, !b->guide_place);
	g_assert_cmpstr(b->guide_own, ==, "");
}

static void
test_player_files(
	World         *w,
	gconstpointer  data
){
	(void)data;
	BOT_WAIT(w->bot, AT("Get logs"));

	/* a player from before 0.71: no guide until they ask */
	stop(w);
	rewrite(w, "");
	start(w);
	bot_pump(w->bot, 1300);
	g_assert_cmpuint(w->bot->guide_packets, ==, 0);
	command(w, "/guide on");
	BOT_WAIT(w->bot, AT("Get logs"));

	/* what cannot be a step is left out, the rest kept */
	stop(w);
	rewrite(w, "guide:\n  on: true\n  chapter: \"../../x\"\n  steps:\n    \"logs\": -1\n    \"../evil\": 3\n    \"planks\": 999999999999\n"
	           "    \"dirt\": [1]\n    \"dig\": -7\n    \"gone\": 2\n");
	start(w);
	BOT_WAIT(w->bot, AT("Make planks"));
	g_assert_cmpstr(w->bot->guide_progress, ==, "0/4");

	/* a guide that is not a mapping at all */
	stop(w);
	rewrite(w, "guide: [1, 2]\n");
	start(w);
	command(w, "/guide on");
	BOT_WAIT(w->bot, AT("Get logs"));
	stop(w);
	rewrite(w, "guide:\n  on: true\n  steps: \"all\"\n");
	start(w);
	BOT_WAIT(w->bot, AT("Get logs"));
}

/* server.guide.enabled off, and a mode without one */
static void
test_disabled(
	World         *w,
	gconstpointer  data
){
	(void)data;
	stop(w);
	craft_config_set_boolean(w->config, "server.guide.enabled", FALSE, NULL);
	start(w);
	command(w, "/guide");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "This world has no guide"));
	g_assert_cmpuint(w->bot->guide_packets, ==, 0);
}

/* the host is never timed out of their own world, however long their machine
 * is busy (0.97) */
static void
test_slow_host(
	World         *w,
	gconstpointer  data
){
	(void)data;
	stop(w);
	craft_config_set_int(w->config, "server.network.timeout", 5, NULL);
	start(w);
	g_usleep(7 * G_USEC_PER_SEC);
	command(w, "/list");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "1 online: Hero"));
	/* a command there is, written wrongly, says how it goes */
	command(w, "/tp 1 2 3 4 5 6");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "That is written /tp [WHO] X Y Z"));
	command(w, "/nonsense");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "unknown command /nonsense"));
	command(w, "/tp Hero 40 80 40");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Hero is at 40 80 40"));
}

/* /help (0.97): topics, the commands of one, how one is written; and only
 * what the asker may use */
static void
test_help(void)
{
	g_auto(GStrv) all = craft_help_lines(NULL, TRUE);
	g_auto(GStrv) some = craft_help_lines(NULL, FALSE);
	g_auto(GStrv) one = craft_help_lines("/give", TRUE);
	g_auto(GStrv) hidden = craft_help_lines("give", FALSE);
	g_auto(GStrv) topic = craft_help_lines("money", FALSE);
	g_autofree gchar *shown = g_strjoinv("\n", some);
	guint i;

	g_assert_cmpuint(g_strv_length(all), ==, 10);
	for (i = 0; all[i] != NULL; i++)
		g_assert_cmpuint(strlen(all[i]), <, 120);
	g_assert_null(strstr(shown, " give"));
	g_assert_nonnull(strstr(shown, " pay"));
	g_assert_cmpuint(g_strv_length(one), ==, 1);
	g_assert_cmpstr(one[0], ==, "/give PLAYER ITEM [COUNT]: an item");
	g_assert_cmpstr(hidden[0], ==, "There is no command or topic give.");
	g_assert_cmpuint(g_strv_length(topic), >, 4);
	g_assert_true(g_str_has_prefix(topic[0], "/balance: "));
}

/* (0.97) the old trading villages are villages as well: a player stood at a
 * trader's stall and was told to go and find one */
static void
test_hamlet(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	const gchar *line = NULL;
	gint at[3];
	guint i;

	(void)data;
	BOT_WAIT(b, AT("Find a village"));
	command(w, "/gamemode creative");
	command(w, "/locate structure village");
	BOT_WAIT(b, bot_chat_contains(b, "structure village at "));
	for (i = 0; i < b->chat->len; i++)
		if (strstr(g_ptr_array_index(b->chat, i), "structure village at ") != NULL)
			line = strstr(g_ptr_array_index(b->chat, i), " at ");
	g_assert_nonnull(line);
	g_assert_cmpint(sscanf(line, " at %d %d %d", &at[0], &at[1], &at[2]), ==, 3);
	{
		g_autofree gchar *go = g_strdup_printf("/tp %d %d %d", at[0], at[1] + 2, at[2]);

		command(w, go);
	}
	BOT_WAIT(b, AT("Meet a trader"));
	/* and the marker leads to one, once they have come to their stall */
	BOT_WAIT(b, b->guide_place);
	command(w, "/guide skip");
	BOT_WAIT(b, AT("Place dirt") && !b->guide_place);
	/* (0.97) a step with `near` leads to a building of that kind: into a town first */
	command(w, "/guide skip");
	BOT_WAIT(b, AT("Dig"));
	{
		gint64 until = g_get_monotonic_time() + 40 * G_USEC_PER_SEC;

		while (!b->guide_place && g_get_monotonic_time() < until)
			bot_pump(b, 200);
		g_assert_true(b->guide_place);
	}
	/* and one with a lava pool leads there, further off than any building is looked for */
	command(w, "/guide skip");
	BOT_WAIT(b, AT("Find a pool"));
	{
		gint64 until = g_get_monotonic_time() + 90 * G_USEC_PER_SEC;

		while (!b->guide_place && g_get_monotonic_time() < until)
			bot_pump(b, 200);
		g_assert_true(b->guide_place);
	}
	/* (0.99) and one with an oil seep to that: a single black block in the wide land */
	command(w, "/guide skip");
	BOT_WAIT(b, AT("Find a seep"));
	{
		gint64 until = g_get_monotonic_time() + 90 * G_USEC_PER_SEC;

		while (!b->guide_place && g_get_monotonic_time() < until)
			bot_pump(b, 200);
		g_assert_true(b->guide_place);
	}
	/* and the village is there: some cells' villages gave way to a road or a town, and
	 * were pointed to all the same */
	{
		guint16 stall = lrg_voxel_block_registry_lookup(w->reg, "trade_stall");
		gboolean there = FALSE;
		gint dx;
		gint dy;
		gint dz;

		bot_pump(b, 2000);
		for (dx = -28; dx <= 28; dx++)
			for (dz = -28; dz <= 28; dz++)
				for (dy = -10; dy <= 10; dy++)
					there = there || bot_block(b, at[0] + dx, at[1] + dy, at[2] + dz) == stall;
		g_assert_true(there);
	}
}

gint
main(
	gint    argc,
	gchar **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/guide/help", test_help);
	g_test_add_func("/guide/shipped", test_shipped);
	g_test_add_func("/guide/every-meal", test_every_meal);
	g_test_add_func("/guide/order", test_order);
	g_test_add_func("/guide/tree", test_tree);
	g_test_add_func("/guide/modes", test_modes_have_guides);
	g_test_add_func("/guide/reader", test_reader);
	g_test_add("/guide/goals", World, NULL, setup, test_goals, teardown);
	g_test_add("/guide/slow-host", World, NULL, setup, test_slow_host, teardown);
	g_test_add("/guide/commands", World, NULL, setup, test_commands, teardown);
	g_test_add("/guide/aside", World, "aside", setup, test_aside, teardown);
	g_test_add("/guide/run", World, "run", setup, test_run, teardown);
	g_test_add("/guide/back", World, "back", setup, test_back, teardown);
	g_test_add("/guide/hamlet", World, "city", setup, test_hamlet, teardown);
	g_test_add("/guide/no-research", World, "no-research", setup, test_no_research, teardown);
	g_test_add("/guide/player-files", World, NULL, setup, test_player_files, teardown);
	g_test_add("/guide/disabled", World, NULL, setup, test_disabled, teardown);
	return g_test_run();
}
