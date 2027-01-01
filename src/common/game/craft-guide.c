/* craft-guide.c - reads a guide: data/guides/NAME.yaml
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A guide is chapters of steps (docs/gameplay/guide.org):
 *
 *   extends: survival          # that guide's chapters follow this one's
 *   skip: [first-day]          # but not these
 *   (a chapter with `after: ID` goes behind that chapter instead)
 *   chapters:
 *     - id: water
 *       title: Water
 *       steps:
 *         - id: bottle
 *           title: Fill a bottle
 *           text: "Hold an empty bottle and press {use} on water."
 *           goal: { have: [dirty_water_bottle], count: 1 }
 *
 * Everything is checked here, so the server can trust a guide it has: a
 * bad file is refused whole, with the step it is about.
 */

#include "librecraft.h"

#include <yaml-glib.h>
#include <string.h>

#define MAX_DEPTH (8)
#define MAX_STEPS (256)
#define MAX_COUNT (9999)

static const gchar *const goal_names[CRAFT_GUIDE_N_GOALS] = {
	"have", "craft", "place", "break", "use", "consume", "wear", "secure", "kill", "meet", "reach", "research", "nights",
	"drive", "fuel", "cars", "run"
};

static void
step_free(
	gpointer data
){
	CraftGuideStep *s = data;

	g_free(s->id);
	g_free(s->chapter);
	g_free(s->chapter_title);
	g_free(s->title);
	g_free(s->text);
	g_free(s->calm);
	g_strfreev(s->names);
	g_strfreev(s->near);
	g_free(s->back);
	g_free(s->back_for);
	g_free(s);
}

static void
guide_clear(
	gpointer data
){
	CraftGuide *g = data;

	g_free(g->name);
	g_ptr_array_unref(g->steps);
}

/**
 * craft_guide_ref:
 * @self: a guide
 *
 * Returns: (transfer full): @self with one more reference
 */
CraftGuide *
craft_guide_ref(
	CraftGuide *self
){
	return g_atomic_rc_box_acquire(self);
}

/**
 * craft_guide_unref:
 * @self: (transfer full): a guide
 *
 * Drops a reference.
 */
void
craft_guide_unref(
	CraftGuide *self
){
	g_atomic_rc_box_release_full(self, guide_clear);
}

G_DEFINE_BOXED_TYPE(CraftGuide, craft_guide, craft_guide_ref, craft_guide_unref)

/**
 * craft_guide_name_is_valid:
 * @name: (nullable): a guide's, chapter's or step's name
 *
 * Names go into file paths, commands and the player's file: short, of
 * letters, digits, `_` and `-`.
 *
 * Returns: whether @name is one
 */
gboolean
craft_guide_name_is_valid(
	const gchar *name
){
	const gchar *p;

	if (name == NULL || *name == '\0' || strlen(name) > 48)
		return FALSE;
	for (p = name; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '_' && *p != '-')
			return FALSE;
	return TRUE;
}

/**
 * craft_guide_find:
 * @self: a guide
 * @id: a step's id
 *
 * Returns: (transfer none) (nullable): the step
 */
const CraftGuideStep *
craft_guide_find(
	const CraftGuide *self,
	const gchar      *id
){
	guint i;

	g_return_val_if_fail(self != NULL, NULL);
	for (i = 0; i < self->steps->len; i++)
	{
		const CraftGuideStep *s = g_ptr_array_index(self->steps, i);

		if (g_strcmp0(s->id, id) == 0)
			return s;
	}
	return NULL;
}

/* ── reading ─────────────────────────────────────────────────────────── */

static const gchar *
text_of(
	YamlMapping *m,
	const gchar *key
){
	return (m != NULL && yaml_mapping_has_member(m, key)) ? yaml_mapping_get_string_member(m, key) : NULL;
}

static YamlMapping *
map_at(
	YamlSequence *q,
	guint         i
){
	YamlNode *n = yaml_sequence_get_element(q, i);

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
}

/* bad: an error about @where of guide @name */
static gboolean
bad(
	GError      **error,
	const gchar  *name,
	const gchar  *where,
	const gchar  *what
){
	g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "guide %s: %s: %s", name, where != NULL ? where : "?", what);
	return FALSE;
}

/* read_goal: `{ have: [...], count: N }` (or `nights: N`, `secure: N`, `cars: N`) */
static gboolean
read_goal(
	const gchar     *guide,
	CraftGuideStep  *s,
	YamlMapping     *m,
	GHashTable      *tags,
	GError         **error
){
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	gint64 count = 1;
	gint goal = -1;
	guint i;

	if (m == NULL)
		return bad(error, guide, s->id, "needs a goal");
	for (i = 0; i < CRAFT_GUIDE_N_GOALS; i++)
		if (yaml_mapping_has_member(m, goal_names[i]))
		{
			if (goal >= 0)
				return bad(error, guide, s->id, "one goal a step");
			goal = (gint)i;
		}
	if (goal < 0)
		return bad(error, guide, s->id, "an unknown goal");
	if (goal == CRAFT_GUIDE_GOAL_NIGHTS || goal == CRAFT_GUIDE_GOAL_SECURE || goal == CRAFT_GUIDE_GOAL_CARS)
		count = yaml_mapping_get_int_member(m, goal_names[goal]);
	else
	{
		YamlNode *v = yaml_mapping_get_member(m, goal_names[goal]);
		YamlSequence *q = (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(v) : NULL;

		if (yaml_mapping_has_member(m, "count"))
			count = yaml_mapping_get_int_member(m, "count");
		for (i = 0; q != NULL && i < yaml_sequence_get_length(q); i++)
		{
			const gchar *n = yaml_sequence_get_string_element(q, i);
			GPtrArray *members = (n != NULL && *n == '#' && tags != NULL) ? g_hash_table_lookup(tags, n + 1) : NULL;
			guint k;

			if (n == NULL || (*n == '#' && members == NULL))
				return bad(error, guide, s->id, "an unknown tag or a name that is not text");
			if (members == NULL)
				g_ptr_array_add(names, g_strdup(n));
			for (k = 0; members != NULL && k < members->len; k++)
				g_ptr_array_add(names, g_strdup(g_ptr_array_index(members, k)));
		}
		if (names->len == 0)
			return bad(error, guide, s->id, "its goal needs a list of names");
	}
	if (count < 1 || count > MAX_COUNT)
		return bad(error, guide, s->id, "a count from 1 to 9999");
	g_ptr_array_add(names, NULL);
	s->goal = (CraftGuideGoal)goal;
	s->count = (guint)count;
	s->names = (gchar **)g_ptr_array_free(g_steal_pointer(&names), FALSE);
	return TRUE;
}

/**
 * craft_guide_near_is_far:
 * @kind: what a step's `near` names
 *
 * Whether it is a thing of the land, looked for far and wide: every other is
 * a building.
 *
 * Returns: %TRUE for `lava_pool` and `oil_seep`
 */
gboolean
craft_guide_near_is_far(
	const gchar *kind
){
	return g_strcmp0(kind, "lava_pool") == 0 || g_strcmp0(kind, "oil_seep") == 0;
}

/* read_chapter: its steps at the end of @out */
static gboolean
read_chapter(
	const gchar  *guide,
	YamlMapping  *m,
	GHashTable   *tags,
	GPtrArray    *out,
	GError      **error
){
	const gchar *id = text_of(m, "id");
	const gchar *title = text_of(m, "title");
	YamlSequence *steps = (m != NULL && yaml_mapping_has_member(m, "steps")) ? yaml_mapping_get_sequence_member(m, "steps") : NULL;
	guint n;
	guint i;
	guint k;

	if (!craft_guide_name_is_valid(id) || title == NULL)
		return bad(error, guide, id, "a chapter needs an id and a title");
	n = steps != NULL ? yaml_sequence_get_length(steps) : 0;
	if (n == 0 || out->len + n > MAX_STEPS)
		return bad(error, guide, id, "a chapter needs steps (a guide holds 256)");
	for (i = 0; i < n; i++)
	{
		YamlMapping *sm = map_at(steps, i);
		CraftGuideStep *s = g_new0(CraftGuideStep, 1);

		/* owned by @out from here: a refusal below frees it with the rest */
		g_ptr_array_add(out, s);
		s->id = g_strdup(text_of(sm, "id"));
		s->chapter = g_strdup(id);
		s->chapter_title = g_strdup(title);
		s->number = i + 1;
		s->chapter_steps = n;
		s->aside = yaml_mapping_has_member(m, "aside") && yaml_mapping_get_boolean_member(m, "aside");
		s->title = g_strdup(text_of(sm, "title"));
		s->text = g_strdup(text_of(sm, "text"));
		s->calm = g_strdup(text_of(sm, "calm"));
		if (!craft_guide_name_is_valid(s->id) || s->title == NULL || s->text == NULL)
			return bad(error, guide, s->id != NULL ? s->id : id, "a step needs an id, a title and a text");
		for (k = 0; k + 1 < out->len; k++)
			if (g_strcmp0(((CraftGuideStep *)g_ptr_array_index(out, k))->id, s->id) == 0)
				return bad(error, guide, s->id, "two steps with this id");
		if (!read_goal(guide, s, yaml_mapping_has_member(sm, "goal") ? yaml_mapping_get_mapping_member(sm, "goal") : NULL,
		               tags, error))
			return FALSE;
		/* where such things are to be had: the marker's way there */
		if (yaml_mapping_has_member(sm, "near"))
		{
			YamlSequence *q = yaml_mapping_get_sequence_member(sm, "near");
			g_autoptr(GPtrArray) near = g_ptr_array_new_with_free_func(g_free);

			for (k = 0; q != NULL && k < yaml_sequence_get_length(q) && k < 16; k++)
				if (yaml_sequence_get_string_element(q, k) != NULL)
					g_ptr_array_add(near, g_strdup(yaml_sequence_get_string_element(q, k)));
			if (near->len == 0)
				return bad(error, guide, s->id, "`near` is a list of buildings, or lava_pool, or oil_seep");
			/* (the one is looked for close by, the other far and wide) */
			for (k = 1; k < near->len; k++)
				if (craft_guide_near_is_far(g_ptr_array_index(near, k)) || craft_guide_near_is_far(g_ptr_array_index(near, 0)))
					return bad(error, guide, s->id, "`near` has buildings, or a lava_pool or an oil_seep alone");
			/* (these have a marker of their own) */
			if (s->goal == CRAFT_GUIDE_GOAL_REACH || s->goal == CRAFT_GUIDE_GOAL_MEET)
				return bad(error, guide, s->id, "`near` does not go with a goal to reach or meet");
			g_ptr_array_add(near, NULL);
			s->near = (gchar **)g_ptr_array_free(g_steal_pointer(&near), FALSE);
		}
		/* a machine of their own, and what is to be fetched from it (0.115) */
		if (yaml_mapping_has_member(sm, "back"))
		{
			YamlNode *node = yaml_mapping_get_member(sm, "back");
			YamlMapping *q = (yaml_node_get_node_type(node) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(node) : NULL;
			gint64 many = 1;

			if (q == NULL || yaml_mapping_get_size(q) < 1)
				return bad(error, guide, s->id, "`back` is one machine and what is fetched from it");
			/* (the key that is not `count` is the machine) */
			for (k = 0; k < yaml_mapping_get_size(q) && s->back == NULL; k++)
				if (g_strcmp0(yaml_mapping_get_key(q, k), "count") != 0)
					s->back = g_strdup(yaml_mapping_get_key(q, k));
			s->back_for = (s->back != NULL) ? g_strdup(text_of(q, s->back)) : NULL;
			if (yaml_mapping_has_member(q, "count"))
				many = yaml_mapping_get_int_member(q, "count");
			if (!craft_guide_name_is_valid(s->back) || !craft_guide_name_is_valid(s->back_for) || many < 1 || many > MAX_COUNT)
				return bad(error, guide, s->id, "`back` is one machine and what is fetched from it");
			if (s->near != NULL || s->goal == CRAFT_GUIDE_GOAL_REACH || s->goal == CRAFT_GUIDE_GOAL_MEET)
				return bad(error, guide, s->id, "`back` does not go with `near`, nor with a goal to reach or meet");
			s->back_count = (guint)many;
		}
	}
	return TRUE;
}

/* move_behind: the steps of chapter @id behind those of chapter @after */
static gboolean
move_behind(
	GPtrArray   *steps,
	const gchar *id,
	const gchar *after
){
	g_autoptr(GPtrArray) sorted = g_ptr_array_new();
	gboolean found = FALSE;
	guint i;
	guint k;

	for (i = 0; i < steps->len; i++)
	{
		CraftGuideStep *s = g_ptr_array_index(steps, i);
		CraftGuideStep *next = (i + 1 < steps->len) ? g_ptr_array_index(steps, i + 1) : NULL;

		if (g_strcmp0(s->chapter, id) != 0)
			g_ptr_array_add(sorted, s);
		if (g_strcmp0(s->chapter, after) != 0 || g_strcmp0(after, id) == 0 ||
		    (next != NULL && g_strcmp0(next->chapter, after) == 0))
			continue;
		/* the end of @after */
		found = TRUE;
		for (k = 0; k < steps->len; k++)
			if (g_strcmp0(((CraftGuideStep *)g_ptr_array_index(steps, k))->chapter, id) == 0)
				g_ptr_array_add(sorted, g_ptr_array_index(steps, k));
	}
	if (!found)
		return FALSE;
	memcpy(steps->pdata, sorted->pdata, steps->len * sizeof(gpointer));
	return TRUE;
}

/* read_file: @name's chapters, then those of what it extends */
static gboolean
read_file(
	const gchar *const  *dirs,
	const gchar         *name,
	GHashTable          *tags,
	GHashTable          *skip,
	guint                depth,
	GPtrArray           *out,
	GError             **error
){
	g_autofree gchar *path = NULL;
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GPtrArray) behind = g_ptr_array_new_with_free_func(g_free);
	YamlNode *root;
	YamlMapping *m;
	YamlSequence *q;
	guint i;

	if (!craft_guide_name_is_valid(name))
		return bad(error, name != NULL ? name : "?", "name", "letters, digits, _ and - only");
	if (depth > MAX_DEPTH)
		return bad(error, name, "extends", "too deep, or in a circle");
	/* the last directory that has it wins: a mod may replace a guide */
	for (i = 0; dirs[i] != NULL; i++)
	{
		g_autofree gchar *file = g_strconcat(name, ".yaml", NULL);
		g_autofree gchar *p = g_build_filename(dirs[i], file, NULL);

		if (g_file_test(p, G_FILE_TEST_IS_REGULAR))
		{
			g_free(path);
			path = g_steal_pointer(&p);
		}
	}
	if (path == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no guide named %s", name);
		return FALSE;
	}
	if (!yaml_parser_load_from_file(parser, path, error))
	{
		g_prefix_error(error, "%s: ", path);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	m = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (m == NULL)
		return bad(error, name, "file", "not a mapping");
	q = yaml_mapping_has_member(m, "chapters") ? yaml_mapping_get_sequence_member(m, "chapters") : NULL;
	for (i = 0; q != NULL && i < yaml_sequence_get_length(q); i++)
	{
		YamlMapping *c = map_at(q, i);
		const gchar *id = text_of(c, "id");

		/* a chapter with a name already read stands for the older one's */
		if (id != NULL && g_hash_table_contains(skip, id))
			continue;
		if (!read_chapter(name, c, tags, out, error))
			return FALSE;
		g_hash_table_add(skip, g_strdup(id));
		if (text_of(c, "after") != NULL)
		{
			g_ptr_array_add(behind, g_strdup(id));
			g_ptr_array_add(behind, g_strdup(text_of(c, "after")));
		}
	}
	q = yaml_mapping_has_member(m, "skip") ? yaml_mapping_get_sequence_member(m, "skip") : NULL;
	for (i = 0; q != NULL && i < yaml_sequence_get_length(q); i++)
		if (yaml_sequence_get_string_element(q, i) != NULL)
			g_hash_table_add(skip, g_strdup(yaml_sequence_get_string_element(q, i)));
	if (text_of(m, "extends") != NULL && !read_file(dirs, text_of(m, "extends"), tags, skip, depth + 1, out, error))
		return FALSE;
	for (i = 0; i + 1 < behind->len; i += 2)
		if (!move_behind(out, g_ptr_array_index(behind, i), g_ptr_array_index(behind, i + 1)))
			return bad(error, name, g_ptr_array_index(behind, i), "`after:` names no other chapter");
	return TRUE;
}

/**
 * craft_guide_load:
 * @dirs: (array zero-terminated=1): where guides are, a mod's after the
 *   game's
 * @name: the guide's name
 * @tags: (nullable) (element-type utf8 GPtrArray): the item tags
 *   (craft_item_tags_load()), for names that begin with `#`
 * @error: return location for a #GError
 *
 * Reads NAME.yaml and what it extends.
 *
 * Returns: (transfer full) (nullable): the guide
 */
CraftGuide *
craft_guide_load(
	const gchar *const  *dirs,
	const gchar         *name,
	GHashTable          *tags,
	GError             **error
){
	g_autoptr(GPtrArray) steps = g_ptr_array_new_with_free_func(step_free);
	g_autoptr(GHashTable) skip = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	CraftGuide *self;

	g_return_val_if_fail(dirs != NULL, NULL);
	if (!read_file(dirs, name, tags, skip, 0, steps, error))
		return NULL;
	if (steps->len == 0)
	{
		bad(error, name, "chapters", "no steps");
		return NULL;
	}
	self = g_atomic_rc_box_new0(CraftGuide);
	self->name = g_strdup(name);
	self->steps = g_steal_pointer(&steps);
	return self;
}
