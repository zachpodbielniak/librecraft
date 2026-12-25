/* craft-cutscene.c - reads data/cutscenes/NAME.yaml (0.89)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A scene is a list of shots; a shot is a camera's way past something and the
 * ways to film it when there is no room for the best one.  Places are told
 * from the anchor: [right, up, ahead] of the way it faces, so that a scene
 * looks the same wherever and whichever way round it happens.
 *
 * The files are written by people, and by the authors of mods: whatever is
 * not understood is refused with the file, the place in it and what is wrong,
 * a misspelt word too.  docs/modding/cutscenes.org has the format.
 *
 * The player of them is craft-client-cutscene.c; this is data only, so that
 * `librecraft-server --check-mod` can read one.
 */

#include "librecraft.h"

#include <glib/gstdio.h>
#include <sys/stat.h>

#include <yaml-glib.h>
#include <math.h>
#include <stdarg.h>
#include <string.h>

#define MAX_FILE    (256 * 1024)
#define MAX_SHOTS   (32)
#define MAX_WAYS    (4096u)
#define MAX_TRIES   (16)
#define MAX_POINTS  (32)
#define MAX_NUMBERS (16)
#define MAX_CUES    (64)

/* where in a file we are, for its messages */
typedef struct
{
	const gchar *name;
	GError     **error;
	gchar        where[96];
} Reader;

/* ── the type ────────────────────────────────────────────────────────── */

/**
 * craft_cutscene_ref:
 * @self: a scene
 *
 * Returns: (transfer full): @self
 */
CraftCutscene *
craft_cutscene_ref(
	CraftCutscene *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_ref_count_inc(&self->refs);
	return self;
}

/**
 * craft_cutscene_unref:
 * @self: (transfer full): a scene
 */
void
craft_cutscene_unref(
	CraftCutscene *self
){
	guint i;
	guint k;

	g_return_if_fail(self != NULL);
	if (!g_atomic_ref_count_dec(&self->refs))
		return;
	for (i = 0; i < self->n_shots; i++)
	{
		for (k = 0; k < self->shots[i].n_tries; k++)
			g_free(self->shots[i].tries[k].path);
		g_free(self->shots[i].tries);
	}
	for (i = 0; i < self->n_lines; i++)
		g_free(self->lines[i].text);
	for (i = 0; i < self->n_sounds; i++)
		g_free(self->sounds[i].name);
	g_free(self->shots);
	g_free(self->lines);
	g_free(self->sounds);
	g_free(self->turns);
	g_free(self->shrink);
	g_free(self->title);
	g_free(self->name);
	g_free(self);
}

G_DEFINE_BOXED_TYPE(CraftCutscene, craft_cutscene, craft_cutscene_ref, craft_cutscene_unref)

/* ── reading ─────────────────────────────────────────────────────────── */

/* always FALSE, so that a reader can return it */
static gboolean G_GNUC_PRINTF(2, 3)
bad(
	Reader      *r,
	const gchar *format,
	...
){
	g_autofree gchar *what = NULL;
	va_list args;

	va_start(args, format);
	what = g_strdup_vprintf(format, args);
	va_end(args);
	g_set_error(r->error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "cutscene %s: %s%s%s", r->name, r->where, *r->where != '\0' ? ": " : "", what);
	return FALSE;
}

/* every member of @m is one of @known */
static gboolean
only(
	Reader            *r,
	YamlMapping       *m,
	const gchar *const *known
){
	guint i;

	for (i = 0; i < yaml_mapping_get_size(m); i++)
		if (!g_strv_contains(known, yaml_mapping_get_key(m, i)))
		{
			g_autofree gchar *words = g_strjoinv(", ", (gchar **)known);

			return bad(r, "there is no \"%s\" (known: %s)", yaml_mapping_get_key(m, i), words);
		}
	return TRUE;
}

/* a plain number, all of it */
static gboolean
number_of(
	YamlNode *node,
	gdouble  *out
){
	const gchar *text;
	gchar *end;

	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SCALAR)
		return FALSE;
	text = yaml_node_get_scalar(node);
	if (text == NULL || *text == '\0')
		return FALSE;
	*out = g_ascii_strtod(text, &end);
	return *end == '\0' && isfinite(*out);
}

/*
 * numbers:
 *
 * The member @key: one number, or a list of @least to @most of them, each
 * within @low .. @high.  A single one where two are wanted is both.
 *
 * Returns: %FALSE with the error set; %TRUE with @n 0 when there is none
 */
static gboolean
numbers(
	Reader      *r,
	YamlMapping *m,
	const gchar *key,
	guint        least,
	guint        most,
	gdouble      low,
	gdouble      high,
	gdouble     *out,
	guint       *n
){
	YamlNode *node = yaml_mapping_get_member(m, key);
	YamlSequence *list;
	guint i;

	*n = 0;
	if (node == NULL)
		return TRUE;
	if (yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE)
	{
		list = yaml_node_get_sequence(node);
		*n = yaml_sequence_get_length(list);
		if (*n < least || *n > most)
			return bad(r, "%s wants %u to %u numbers, not %u", key, least, most, *n);
		for (i = 0; i < *n; i++)
			if (!number_of(yaml_sequence_get_element(list, i), &out[i]))
				return bad(r, "%s: number %u is none", key, i + 1);
	}
	else
	{
		if (least > 2 || !number_of(node, &out[0]))
			return bad(r, "%s wants %s", key, (least > 2) ? "a list of numbers" : "a number");
		*n = 1;
		if (least == 2)
			out[(*n)++] = out[0];
	}
	for (i = 0; i < *n; i++)
		if (out[i] < low || out[i] > high)
			return bad(r, "%s: %g is not within %g and %g", key, out[i], low, high);
	return TRUE;
}

/* exactly @want numbers when it is there; else @out stays */
static gboolean
some(
	Reader      *r,
	YamlMapping *m,
	const gchar *key,
	guint        want,
	gdouble      low,
	gdouble      high,
	gdouble     *out
){
	gdouble v[MAX_NUMBERS];
	guint n;

	if (!numbers(r, m, key, want, want, low, high, v, &n))
		return FALSE;
	if (n > 0)
		memcpy(out, v, want * sizeof(gdouble));
	return TRUE;
}

static gboolean
flag(
	Reader      *r,
	YamlMapping *m,
	const gchar *key,
	gboolean    *out
){
	YamlNode *node = yaml_mapping_get_member(m, key);
	const gchar *text;

	if (node == NULL)
		return TRUE;
	text = (yaml_node_get_node_type(node) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(node) : NULL;
	if (g_strcmp0(text, "true") != 0 && g_strcmp0(text, "false") != 0)
		return bad(r, "%s wants true or false", key);
	*out = *text == 't';
	return TRUE;
}

static const gchar *
word(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *node = yaml_mapping_get_member(m, key);

	return (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(node) : NULL;
}

/* the list @key of mappings; FALSE: it is something else, or too long */
static gboolean
list_of(
	Reader        *r,
	YamlMapping   *m,
	const gchar   *key,
	guint          most,
	YamlSequence **out,
	guint         *n
){
	YamlNode *node = yaml_mapping_get_member(m, key);
	guint i;

	*out = NULL;
	*n = 0;
	if (node == NULL)
		return TRUE;
	if (yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
		return bad(r, "%s wants a list", key);
	*out = yaml_node_get_sequence(node);
	*n = yaml_sequence_get_length(*out);
	if (*n > most)
		return bad(r, "%s: %u are too many (at most %u)", key, *n, most);
	for (i = 0; i < *n; i++)
		if (yaml_node_get_node_type(yaml_sequence_get_element(*out, i)) != YAML_NODE_MAPPING)
			return bad(r, "%s: number %u is no mapping", key, i + 1);
	return TRUE;
}

/* the camera's way: [r, u, a], or a list of those */
static gboolean
read_path(
	Reader           *r,
	YamlMapping      *m,
	CraftCutsceneTry *t
){
	YamlNode *node = yaml_mapping_get_member(m, "path");
	YamlSequence *list;
	gboolean single;
	guint i;
	guint k;

	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
		return bad(r, "path wants a place, [right, up, ahead], or a list of them");
	list = yaml_node_get_sequence(node);
	if (yaml_sequence_get_length(list) == 0)
		return bad(r, "path is empty");
	single = yaml_node_get_node_type(yaml_sequence_get_element(list, 0)) == YAML_NODE_SCALAR;
	t->n_points = single ? 1 : yaml_sequence_get_length(list);
	if (t->n_points > MAX_POINTS)
		return bad(r, "path: %u places are too many (at most %u)", t->n_points, MAX_POINTS);
	t->path = g_new0(gfloat, t->n_points * 3);
	for (i = 0; i < t->n_points; i++)
	{
		YamlNode *one = single ? node : yaml_sequence_get_element(list, i);
		YamlSequence *three = (yaml_node_get_node_type(one) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(one) : NULL;
		gdouble v[3];

		if (three == NULL || yaml_sequence_get_length(three) != 3)
			return bad(r, "path: place %u is not [right, up, ahead]", i + 1);
		for (k = 0; k < 3; k++)
		{
			if (!number_of(yaml_sequence_get_element(three, k), &v[k]))
				return bad(r, "path: place %u is not three numbers", i + 1);
			t->path[i * 3 + k] = (gfloat)v[k];
		}
		if (v[0] * v[0] + v[1] * v[1] + v[2] * v[2] > CRAFT_CUTSCENE_FAR * CRAFT_CUTSCENE_FAR)
			return bad(r, "path: place %u is more than %g blocks away", i + 1, CRAFT_CUTSCENE_FAR);
	}
	return TRUE;
}

/* what a way to film a shot may say, and a shot for all of its ways */
#define TRY_WORDS "look", "look_entity", "follow", "fov", "roll", "exposure", "shake", "lens"

static gboolean
read_look(
	Reader           *r,
	YamlMapping      *m,
	const gchar      *key,
	CraftCutsceneTry *t
){
	YamlNode *node = yaml_mapping_get_member(m, key);
	YamlSequence *list;
	guint i;
	guint k;

	if (node == NULL)
		return TRUE;
	if (yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE || yaml_sequence_get_length(yaml_node_get_sequence(node)) == 0)
		return bad(r, "%s wants [right, up, ahead], or two of them: from and to", key);
	list = yaml_node_get_sequence(node);
	if (yaml_node_get_node_type(yaml_sequence_get_element(list, 0)) == YAML_NODE_SCALAR)
	{
		if (!some(r, m, key, 3, -200.0, 200.0, t->look[0]))
			return FALSE;
		memcpy(t->look[1], t->look[0], sizeof(t->look[0]));
	}
	else
	{
		if (yaml_sequence_get_length(list) != 2)
			return bad(r, "%s wants one place, or two: from and to", key);
		for (i = 0; i < 2; i++)
		{
			YamlNode *one = yaml_sequence_get_element(list, i);
			YamlSequence *three = (yaml_node_get_node_type(one) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(one) : NULL;

			for (k = 0; k < 3; k++)
				if (three == NULL || yaml_sequence_get_length(three) != 3 ||
				    !number_of(yaml_sequence_get_element(three, k), &t->look[i][k]) || fabs(t->look[i][k]) > 200.0)
					return bad(r, "%s: place %u is not [right, up, ahead] within 200", key, i + 1);
		}
	}
	t->at_entity = strcmp(key, "look_entity") == 0;
	return TRUE;
}

static gboolean
read_try(
	Reader           *r,
	YamlMapping      *m,
	CraftCutsceneTry *t
){
	if (yaml_mapping_has_member(m, "look") && yaml_mapping_has_member(m, "look_entity"))
		return bad(r, "look and look_entity do not go together");
	if (yaml_mapping_has_member(m, "follow") && !yaml_mapping_has_member(m, "look_entity") && !t->at_entity)
		return bad(r, "follow goes with look_entity");
	return some(r, m, "follow", 2, 0.0, 1.0, t->follow) && read_look(r, m, "look", t) && read_look(r, m, "look_entity", t) &&
	       some(r, m, "fov", 2, 8.0, 110.0, t->fov) && some(r, m, "roll", 2, -45.0, 45.0, t->roll) &&
	       some(r, m, "exposure", 2, -8.0, 4.0, t->exposure) && some(r, m, "shake", 2, 0.0, 4.0, t->shake) &&
	       some(r, m, "lens", 1, 0.0, 32.0, &t->lens);
}

/* "in-out-sine" and the like, by the engine's names for them */
static gboolean
read_ease(
	Reader        *r,
	YamlMapping   *m,
	LrgEasingType *out
){
	const gchar *text = word(m, "ease");
	g_autoptr(GEnumClass) klass = NULL;
	g_autofree gchar *longer = NULL;
	GEnumValue *v;

	if (!yaml_mapping_has_member(m, "ease"))
		return TRUE;
	klass = g_type_class_ref(LRG_TYPE_EASING_TYPE);
	v = (text != NULL) ? g_enum_get_value_by_nick(klass, text) : NULL;
	if (v == NULL && text != NULL)
	{
		longer = g_strconcat("ease-", text, NULL);
		v = g_enum_get_value_by_nick(klass, longer);
	}
	if (v == NULL)
		return bad(r, "there is no ease \"%s\" (linear, in-sine, out-quad, in-out-cubic, ...)", text != NULL ? text : "");
	*out = (LrgEasingType)v->value;
	return TRUE;
}

static gboolean
read_shot(
	Reader            *r,
	YamlMapping       *m,
	CraftCutsceneShot *shot
){
	static const gchar *const known[] = { "seconds", "ease", "ways", "path", TRY_WORDS, NULL };
	static const gchar *const known_way[] = { "path", TRY_WORDS, NULL };
	g_autofree gchar *where = g_strdup(r->where);
	CraftCutsceneTry base;
	YamlSequence *ways;
	guint n;
	guint i;

	if (!only(r, m, known))
		return FALSE;
	shot->ease = LRG_EASING_EASE_IN_OUT_SINE;
	if (!yaml_mapping_has_member(m, "seconds"))
		return bad(r, "seconds is missing");
	if (!some(r, m, "seconds", 1, 0.2, CRAFT_CUTSCENE_LONGEST, &shot->seconds) || !read_ease(r, m, &shot->ease))
		return FALSE;
	memset(&base, 0, sizeof(base));
	base.fov[0] = base.fov[1] = 55.0;
	base.follow[0] = base.follow[1] = 1.0;
	base.look[0][1] = base.look[1][1] = 1.0;
	if (!read_try(r, m, &base) || !list_of(r, m, "ways", MAX_TRIES, &ways, &n))
		return FALSE;
	if ((n > 0) == yaml_mapping_has_member(m, "path"))
		return bad(r, "a shot has either a path, or ways with a path each");
	shot->n_tries = MAX(n, 1u);
	shot->tries = g_new0(CraftCutsceneTry, shot->n_tries);
	if (n == 0)
	{
		shot->tries[0] = base;
		return read_path(r, m, &shot->tries[0]);
	}
	for (i = 0; i < n; i++)
	{
		YamlMapping *way = yaml_sequence_get_mapping_element(ways, i);

		g_snprintf(r->where, sizeof(r->where), "%s, way %u", where, i + 1);
		shot->tries[i] = base;
		if (!only(r, way, known_way) || !read_try(r, way, &shot->tries[i]) || !read_path(r, way, &shot->tries[i]))
			return FALSE;
	}
	g_strlcpy(r->where, where, sizeof(r->where));
	return TRUE;
}

/* a sound of the game's; what a mod brings itself cannot be heard yet */
static gboolean
is_sound(
	const gchar *name
){
	g_autofree gchar *file = NULL;
	g_autofree gchar *path = NULL;
	const gchar *p;

	if (name == NULL || *name == '\0')
		return FALSE;
	for (p = name; *p != '\0'; p++)
		if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '_')
			return FALSE;
	file = g_strconcat(name, ".ogg", NULL);
	path = g_build_filename(craft_get_data_dir(), "sounds", file, NULL);
	return g_file_test(path, G_FILE_TEST_IS_REGULAR);
}

static gboolean
read_cues(
	Reader        *r,
	YamlMapping   *m,
	CraftCutscene *self
){
	static const gchar *const line_words[] = { "at", "for", "text", NULL };
	static const gchar *const sound_words[] = { "at", "name", "pitch", NULL };
	YamlSequence *list;
	guint n;
	guint i;

	if (!list_of(r, m, "subtitles", MAX_CUES, &list, &n))
		return FALSE;
	self->lines = g_new0(CraftCutsceneLine, MAX(n, 1u));
	self->n_lines = n;
	for (i = 0; i < n; i++)
	{
		YamlMapping *one = yaml_sequence_get_mapping_element(list, i);
		CraftCutsceneLine *line = &self->lines[i];
		const gchar *text = word(one, "text");

		g_snprintf(r->where, sizeof(r->where), "subtitle %u", i + 1);
		line->seconds = 3.0;
		if (!only(r, one, line_words) || !some(r, one, "at", 1, 0.0, CRAFT_CUTSCENE_LONGEST, &line->at) ||
		    !some(r, one, "for", 1, 0.2, CRAFT_CUTSCENE_LONGEST, &line->seconds))
			return FALSE;
		if (text == NULL || *text == '\0' || strlen(text) > 240)
			return bad(r, "text wants 1 to 240 letters");
		if (line->at >= self->seconds)
			return bad(r, "at %g is after the end (%g)", line->at, self->seconds);
		line->text = g_strdup(text);
	}
	*r->where = '\0';
	if (!list_of(r, m, "sounds", MAX_CUES, &list, &n))
		return FALSE;
	self->sounds = g_new0(CraftCutsceneSound, MAX(n, 1u));
	self->n_sounds = n;
	for (i = 0; i < n; i++)
	{
		YamlMapping *one = yaml_sequence_get_mapping_element(list, i);
		CraftCutsceneSound *sound = &self->sounds[i];
		const gchar *file = word(one, "name");

		g_snprintf(r->where, sizeof(r->where), "sound %u", i + 1);
		sound->pitch = 1.0;
		if (!only(r, one, sound_words) || !some(r, one, "at", 1, 0.0, CRAFT_CUTSCENE_LONGEST, &sound->at) ||
		    !some(r, one, "pitch", 1, 0.25, 4.0, &sound->pitch))
			return FALSE;
		if (!is_sound(file))
			return bad(r, "there is no sound \"%s\" in data/sounds", file != NULL ? file : "");
		if (sound->at >= self->seconds)
			return bad(r, "at %g is after the end (%g)", sound->at, self->seconds);
		sound->name = g_strdup(file);
	}
	*r->where = '\0';
	return TRUE;
}

static gboolean
read_scene(
	Reader        *r,
	YamlMapping   *m,
	CraftCutscene *self
){
	static const gchar *const known[] = {
		"title", "about", "once", "player", "letterbox", "fade", "open", "turns", "mirror", "nearer", "lights", "shots", "subtitles",
		"sounds", NULL
	};
	guint ways = 0;
	gdouble v[MAX_NUMBERS];
	YamlSequence *shots;
	const gchar *text;
	guint n;
	guint i;

	if (!only(r, m, known))
		return FALSE;
	/* 1. what holds for all of it */
	self->title = g_strdup(word(m, "title") != NULL ? word(m, "title") : self->name);
	text = word(m, "about");
	if (text != NULL && strcmp(text, "entity") != 0 && strcmp(text, "place") != 0)
		return bad(r, "about wants place or entity");
	self->needs_entity = g_strcmp0(text, "entity") == 0;
	self->player = TRUE;
	self->mirror = TRUE;
	self->letterbox = 2.35;
	self->fade[0] = self->fade[1] = 0.4;
	self->open[1] = 1.5;
	if (!flag(r, m, "once", &self->once) || !flag(r, m, "player", &self->player) || !flag(r, m, "mirror", &self->mirror) ||
	    !some(r, m, "letterbox", 1, 0.0, 4.0, &self->letterbox) || !some(r, m, "fade", 2, 0.0, 5.0, self->fade) ||
	    !some(r, m, "open", 3, -4.0, 4.0, self->open) || !some(r, m, "lights", 2, 0.0, CRAFT_CUTSCENE_LONGEST, self->lights))
		return FALSE;
	if (self->letterbox > 0.0 && self->letterbox < 1.0)
		return bad(r, "letterbox: %g is higher than wide; 0 is none", self->letterbox);
	if (hypot(self->open[0], self->open[2]) > 2.0)
		return bad(r, "open is more than 2 blocks beside the anchor");
	if (self->lights[1] < self->lights[0])
		return bad(r, "lights: they end before they begin");
	if (!numbers(r, m, "turns", 1, MAX_NUMBERS, -360.0, 360.0, v, &n))
		return FALSE;
	if (n == 0)
		v[n++] = 0.0;
	self->turns = g_memdup2(v, n * sizeof(gdouble));
	self->n_turns = n;
	if (!numbers(r, m, "nearer", 1, MAX_NUMBERS, 0.1, 1.0, v, &n))
		return FALSE;
	if (n == 0)
		v[n++] = 1.0;
	self->shrink = g_memdup2(v, n * sizeof(gdouble));
	self->n_shrink = n;

	/* 2. the shots */
	if (!list_of(r, m, "shots", MAX_SHOTS, &shots, &n))
		return FALSE;
	if (n == 0)
		return bad(r, "it has no shots");
	self->shots = g_new0(CraftCutsceneShot, n);
	self->n_shots = n;
	for (i = 0; i < n; i++)
	{
		g_snprintf(r->where, sizeof(r->where), "shot %u", i + 1);
		if (!read_shot(r, yaml_sequence_get_mapping_element(shots, i), &self->shots[i]))
			return FALSE;
		self->seconds += self->shots[i].seconds;
		ways += self->shots[i].n_tries * self->n_shrink * self->n_turns * 2;
	}
	*r->where = '\0';
	/* Fix: CWE-400 - every way is tried in the world before a scene begins */
	if (ways > MAX_WAYS)
		return bad(r, "%u ways to film it are too many (ways x nearer x turns x 2, at most %u)", ways, MAX_WAYS);
	if (self->seconds > CRAFT_CUTSCENE_LONGEST)
		return bad(r, "%g seconds are too long (at most %g)", self->seconds, CRAFT_CUTSCENE_LONGEST);

	/* 3. what is read and heard */
	return read_cues(r, m, self);
}

/**
 * craft_cutscene_parse:
 * @name: what the scene is called: a-z, 0-9 and _
 * @text: its YAML
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the scene, or %NULL with an error that
 *   says what is wrong and where
 */
CraftCutscene *
craft_cutscene_parse(
	const gchar *name,
	const gchar *text,
	GError     **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(CraftCutscene) self = NULL;
	g_autoptr(GError) local = NULL;
	Reader r = { name, error, "" };
	YamlNode *root;
	const gchar *p;

	g_return_val_if_fail(name != NULL && text != NULL, NULL);

	for (p = name; g_ascii_islower(*p) || g_ascii_isdigit(*p) || *p == '_'; p++)
		;
	if (*p != '\0' || p == name || p - name > 48)
	{
		(void)bad(&r, "a name is 1 to 48 of a-z, 0-9 and _");
		return NULL;
	}
	if (!yaml_parser_load_from_data(parser, text, -1, &local))
	{
		(void)bad(&r, "%s", local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		(void)bad(&r, "it is no mapping");
		return NULL;
	}
	self = g_new0(CraftCutscene, 1);
	g_atomic_ref_count_init(&self->refs);
	self->name = g_strdup(name);
	if (!read_scene(&r, yaml_node_get_mapping(root), self))
		return NULL;
	return (CraftCutscene *)g_steal_pointer(&self);
}

/**
 * craft_cutscene_load:
 * @path: a file, NAME.yaml
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the scene called NAME, or %NULL
 */
CraftCutscene *
craft_cutscene_load(
	const gchar *path,
	GError     **error
){
	g_autofree gchar *base = NULL;
	g_autofree gchar *text = NULL;
	gsize size = 0;

	g_return_val_if_fail(path != NULL, NULL);

	base = g_path_get_basename(path);
	if (g_str_has_suffix(base, ".yaml"))
		base[strlen(base) - 5] = '\0';
	/* Fix: CWE-400 - looked at before it is read: a mod's "scene" may be a
	 * pipe or a device without end */
	{
		GStatBuf st;

		if (g_stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > MAX_FILE)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "cutscene %s: it is no file, or larger than %d KiB", base, MAX_FILE / 1024);
			return NULL;
		}
	}
	if (!g_file_get_contents(path, &text, &size, error))
		return NULL;
	if (size > MAX_FILE || strlen(text) != size)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "cutscene %s: it is no text, or larger than %d KiB", base, MAX_FILE / 1024);
		return NULL;
	}
	return craft_cutscene_parse(base, text, error);
}

/**
 * craft_cutscene_table_new:
 *
 * Returns: (transfer full) (element-type utf8 CraftCutscene): an empty table
 *   of scenes by their names
 */
GHashTable *
craft_cutscene_table_new(void)
{
	return g_hash_table_new_full(g_str_hash, g_str_equal, NULL, (GDestroyNotify)craft_cutscene_unref);
}

/**
 * craft_cutscene_load_dir:
 * @table: (element-type utf8 CraftCutscene): from craft_cutscene_table_new()
 * @dir: a directory; one that is not there has none
 * @problems: (element-type utf8) (nullable): what is wrong with a file is
 *   added here
 *
 * Adds the directory's scenes; one of the same name is replaced, so that a
 * mod can have the game's scenes its own way.
 *
 * Returns: how many there were
 */
guint
craft_cutscene_load_dir(
	GHashTable  *table,
	const gchar *dir,
	GPtrArray   *problems
){
	g_autoptr(GDir) d = NULL;
	const gchar *name;
	guint n = 0;

	g_return_val_if_fail(table != NULL && dir != NULL, 0);

	d = g_dir_open(dir, 0, NULL);
	while (d != NULL && (name = g_dir_read_name(d)) != NULL)
	{
		g_autofree gchar *path = NULL;
		g_autoptr(GError) error = NULL;
		CraftCutscene *one;

		if (!g_str_has_suffix(name, ".yaml"))
			continue;
		path = g_build_filename(dir, name, NULL);
		one = craft_cutscene_load(path, &error);
		if (one == NULL)
		{
			if (problems != NULL)
				g_ptr_array_add(problems, g_strdup(error->message));
			continue;
		}
		/* the key is the scene's own: it goes with the scene */
		g_hash_table_replace(table, one->name, one);
		n++;
	}
	return n;
}
