/* craft-world-mode-table.c - world modes (0.54): the mode files and their
 * resolved settings
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A world mode is a world-wide ruleset chosen when a world is made
 * (survival, zombie-survival, haul-or-nothing, a mod's own): which
 * generator makes it, which inventory players carry, what death does,
 * which needs they have, what spawns, how they hold ground.  It is not the
 * per-player game mode (survival, creative, spectator), which still
 * applies inside it.
 *
 * Each mode is one YAML file, data/modes/<name>.yaml or a mod's
 * modes/<name>.yaml.  A mode may `extends:` another: its settings are the
 * parent's with its own laid over them.  Mappings merge key by key, so
 *
 *   extends: survival
 *   needs: { water: true }
 *
 * keeps survival's food and warmth settings and turns thirst on; lists and
 * plain values replace.  Chains resolve depth first; a cycle, an unknown
 * parent or a bad value is an error naming the file and the key.  Keys the
 * schema does not know are warned about (a typo should not pass quietly);
 * mods keep their own keys under `custom:`, which is merged like the rest
 * and handed to them untouched.
 *
 * The table is shared code: the server resolves its world's mode, the
 * client lists the modes on its New World screen.
 */

#include "librecraft.h"

#include <string.h>

/* ── settings ────────────────────────────────────────────────────────── */

static void
kit_item_free(
	gpointer data
){
	CraftWorldModeKitItem *k = data;

	g_free(k->item);
	g_free(k);
}

static void
spawn_free(
	gpointer data
){
	CraftWorldModeSpawn *s = data;

	g_free(s->mob);
	g_free(s->time);
	g_free(s->zone);
	g_free(s);
}

static void
settings_clear(
	gpointer data
){
	CraftWorldModeSettings *s = data;

	g_free(s->name);
	g_free(s->label);
	g_free(s->description);
	g_free(s->extends);
	g_free(s->class_name);
	g_free(s->generator);
	g_free(s->spawn_rule);
	g_free(s->default_gamemode);
	g_free(s->secure_container);
	g_clear_pointer(&s->respawn_kit, g_ptr_array_unref);
	g_clear_pointer(&s->start_kit, g_ptr_array_unref);
	g_clear_pointer(&s->start_cargo, g_ptr_array_unref);
	g_clear_pointer(&s->spawns, g_ptr_array_unref);
	g_strfreev(s->factions);
	g_strfreev(s->start_train);
	g_strfreev(s->town_classes);
	g_free(s->town_resident);
	g_free(s->town_guard);
	g_strfreev(s->territory_classes);
	g_free(s->territory_home);
	g_strfreev(s->territory_holders);
	g_strfreev(s->territory_kinds);
	g_clear_pointer(&s->loot, g_hash_table_unref);
	g_free(s->intro);
	g_free(s->guide);
	g_clear_pointer(&s->custom, yaml_mapping_unref);
}

/**
 * craft_world_mode_settings_ref:
 * @settings: a mode's settings
 *
 * Returns: (transfer full): @settings, with a new reference
 */
CraftWorldModeSettings *
craft_world_mode_settings_ref(
	CraftWorldModeSettings *settings
){
	g_return_val_if_fail(settings != NULL, NULL);
	return g_atomic_rc_box_acquire(settings);
}

/**
 * craft_world_mode_settings_unref:
 * @settings: (nullable) (transfer full): a mode's settings
 *
 * Drops a reference; the last one frees them.
 */
void
craft_world_mode_settings_unref(
	CraftWorldModeSettings *settings
){
	if (settings != NULL)
		g_atomic_rc_box_release_full(settings, settings_clear);
}

G_DEFINE_BOXED_TYPE(CraftWorldModeSettings, craft_world_mode_settings, craft_world_mode_settings_ref,
                    craft_world_mode_settings_unref)

/**
 * craft_world_mode_settings_get_loot:
 * @settings: a mode's settings
 * @table: a loot table's name
 *
 * Returns: (transfer none): the table to use in this mode: @table's
 *   replacement, or @table itself
 */
const gchar *
craft_world_mode_settings_get_loot(
	const CraftWorldModeSettings *settings,
	const gchar                  *table
){
	const gchar *to;

	g_return_val_if_fail(settings != NULL, table);
	to = (settings->loot != NULL && table != NULL) ? g_hash_table_lookup(settings->loot, table) : NULL;
	return (to != NULL) ? to : table;
}

/* ── the table ───────────────────────────────────────────────────────── */

typedef struct
{
	YamlNode *root;       /* (owned) the file's top mapping */
	gchar    *source;     /* (owned) where it came from, for messages */
} ModeFile;

struct _CraftWorldModeTable
{
	GObject     parent_instance;

	GHashTable *files;    /* name → ModeFile */
};

G_DEFINE_FINAL_TYPE(CraftWorldModeTable, craft_world_mode_table, G_TYPE_OBJECT)

static void
mode_file_free(
	gpointer data
){
	ModeFile *f = data;

	g_clear_pointer(&f->root, yaml_node_unref);
	g_free(f->source);
	g_free(f);
}

static void
craft_world_mode_table_finalize(
	GObject *object
){
	CraftWorldModeTable *self = CRAFT_WORLD_MODE_TABLE(object);

	g_clear_pointer(&self->files, g_hash_table_unref);
	G_OBJECT_CLASS(craft_world_mode_table_parent_class)->finalize(object);
}

static void
craft_world_mode_table_class_init(
	CraftWorldModeTableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_world_mode_table_finalize;
}

static void
craft_world_mode_table_init(
	CraftWorldModeTable *self
){
	self->files = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, mode_file_free);
}

/**
 * craft_world_mode_table_new:
 *
 * Returns: (transfer full): an empty table
 */
CraftWorldModeTable *
craft_world_mode_table_new(void)
{
	return g_object_new(CRAFT_TYPE_WORLD_MODE_TABLE, NULL);
}

static gint
compare_strings(
	gconstpointer a,
	gconstpointer b
){
	return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

/* a mode's name: lowercase letters, digits, '-' and '_' */
static gboolean
valid_name(
	const gchar *name
){
	const gchar *p;

	if (name == NULL || *name == '\0' || strlen(name) > 64)
		return FALSE;
	for (p = name; *p != '\0'; p++)
		if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '-' && *p != '_')
			return FALSE;
	return TRUE;
}

/* parses @root (taking it) as mode @name from @source */
static gboolean
add_root(
	CraftWorldModeTable  *self,
	const gchar          *name,
	YamlNode             *root,
	const gchar          *source,
	GError              **error
){
	ModeFile *f;

	if (!valid_name(name))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT,
		            "%s: a mode's name is lowercase letters, digits, - and _ (got \"%s\")", source, name);
		yaml_node_unref(root);
		return FALSE;
	}
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: a mode file is a mapping", source);
		if (root != NULL)
			yaml_node_unref(root);
		return FALSE;
	}
	/* a later file of the same name (a mod's) replaces an earlier one */
	f = g_new0(ModeFile, 1);
	f->root = root;
	f->source = g_strdup(source);
	g_hash_table_replace(self->files, g_strdup(name), f);
	return TRUE;
}

/**
 * craft_world_mode_table_add_data:
 * @self: a table
 * @name: the mode's name
 * @yaml: the mode file's text
 * @error: return location for a #GError
 *
 * Adds (or replaces) one mode from text: tests, and modes made by code.
 *
 * Returns: whether it parsed
 */
gboolean
craft_world_mode_table_add_data(
	CraftWorldModeTable  *self,
	const gchar          *name,
	const gchar          *yaml,
	GError              **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlNode *root;

	g_return_val_if_fail(CRAFT_IS_WORLD_MODE_TABLE(self), FALSE);
	g_return_val_if_fail(name != NULL && yaml != NULL, FALSE);
	if (!yaml_parser_load_from_data(parser, yaml, -1, error))
		return FALSE;
	root = yaml_parser_get_root(parser);
	return add_root(self, name, root != NULL ? yaml_node_ref(root) : NULL, name, error);
}

/**
 * craft_world_mode_table_load_dir:
 * @self: a table
 * @dir: a directory of `<name>.yaml` mode files
 * @error: return location for a #GError
 *
 * Adds every mode in @dir.  A missing directory adds nothing (a mod
 * without modes); a file that will not parse is an error.
 *
 * Returns: whether every file loaded
 */
gboolean
craft_world_mode_table_load_dir(
	CraftWorldModeTable  *self,
	const gchar          *dir,
	GError              **error
){
	g_autoptr(GDir) d = NULL;
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	const gchar *entry;
	guint i;

	g_return_val_if_fail(CRAFT_IS_WORLD_MODE_TABLE(self), FALSE);
	g_return_val_if_fail(dir != NULL, FALSE);
	if (!g_file_test(dir, G_FILE_TEST_IS_DIR))
		return TRUE;
	d = g_dir_open(dir, 0, error);
	if (d == NULL)
		return FALSE;
	while ((entry = g_dir_read_name(d)) != NULL)
		if (g_str_has_suffix(entry, ".yaml"))
			g_ptr_array_add(names, g_strdup(entry));
	/* in name order: the same table on every machine */
	g_ptr_array_sort(names, compare_strings);
	for (i = 0; i < names->len; i++)
	{
		const gchar *file = *(const gchar **)&g_ptr_array_index(names, i);
		g_autofree gchar *path = g_build_filename(dir, file, NULL);
		g_autofree gchar *name = g_strndup(file, strlen(file) - 5);
		g_autoptr(YamlParser) parser = yaml_parser_new();
		YamlNode *root;

		if (!yaml_parser_load_from_file(parser, path, error))
		{
			g_prefix_error(error, "%s: ", path);
			return FALSE;
		}
		root = yaml_parser_get_root(parser);
		if (!add_root(self, name, root != NULL ? yaml_node_ref(root) : NULL, path, error))
			return FALSE;
	}
	return TRUE;
}

/**
 * craft_world_mode_table_list:
 * @self: a table
 *
 * Returns: (transfer full) (array zero-terminated=1): every mode's name,
 *   sorted, `survival` first
 */
gchar **
craft_world_mode_table_list(
	CraftWorldModeTable *self
){
	GPtrArray *out;
	GHashTableIter iter;
	gpointer key;

	g_return_val_if_fail(CRAFT_IS_WORLD_MODE_TABLE(self), NULL);
	out = g_ptr_array_new();
	g_hash_table_iter_init(&iter, self->files);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		g_ptr_array_add(out, g_strdup(key));
	g_ptr_array_sort(out, compare_strings);
	/* the plain game comes first */
	{
		guint i;

		for (i = 1; i < out->len; i++)
			if (g_strcmp0(g_ptr_array_index(out, i), "survival") == 0)
			{
				gpointer s = g_ptr_array_steal_index(out, i);

				g_ptr_array_insert(out, 0, s);
				break;
			}
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/**
 * craft_world_mode_table_has:
 * @self: a table
 * @name: a mode's name
 *
 * Returns: whether the table knows the mode
 */
gboolean
craft_world_mode_table_has(
	CraftWorldModeTable *self,
	const gchar         *name
){
	g_return_val_if_fail(CRAFT_IS_WORLD_MODE_TABLE(self), FALSE);
	return name != NULL && g_hash_table_contains(self->files, name);
}

/* ── resolving ───────────────────────────────────────────────────────── */

/* @over laid on @base: mappings merge key by key, everything else replaces; a new node */
static YamlNode *
merge(
	YamlNode *base,
	YamlNode *over
){
	g_autoptr(YamlMapping) out = NULL;
	YamlMapping *a;
	YamlMapping *b;
	guint i;

	if (base == NULL || yaml_node_get_node_type(base) != YAML_NODE_MAPPING ||
	    over == NULL || yaml_node_get_node_type(over) != YAML_NODE_MAPPING)
		return yaml_node_copy(over != NULL ? over : base);
	a = yaml_node_get_mapping(base);
	b = yaml_node_get_mapping(over);
	out = yaml_mapping_new();
	for (i = 0; i < yaml_mapping_get_size(a); i++)
	{
		g_autoptr(YamlNode) copy = yaml_node_copy(yaml_mapping_get_value(a, i));

		yaml_mapping_set_member(out, yaml_mapping_get_key(a, i), copy);
	}
	for (i = 0; i < yaml_mapping_get_size(b); i++)
	{
		const gchar *key = yaml_mapping_get_key(b, i);
		YamlNode *mine = yaml_mapping_get_member(out, key);
		g_autoptr(YamlNode) v = merge(mine, yaml_mapping_get_value(b, i));

		yaml_mapping_set_member(out, key, v);
	}
	return yaml_node_new_mapping(out);
}

/* the merged mapping of @name and everything it extends; @seen catches cycles */
static YamlNode *
resolve_node(
	CraftWorldModeTable  *self,
	const gchar          *name,
	GHashTable           *seen,
	GError              **error
){
	ModeFile *f = g_hash_table_lookup(self->files, name);
	YamlMapping *m;
	const gchar *parent;
	g_autoptr(YamlNode) base = NULL;

	if (f == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no world mode called \"%s\"", name);
		return NULL;
	}
	if (g_hash_table_contains(seen, name))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: extends: a cycle through \"%s\"", f->source, name);
		return NULL;
	}
	g_hash_table_add(seen, g_strdup(name));
	m = yaml_node_get_mapping(f->root);
	parent = yaml_mapping_has_member(m, "extends") ? yaml_mapping_get_string_member(m, "extends") : NULL;
	if (parent == NULL)
		return yaml_node_copy(f->root);
	base = resolve_node(self, parent, seen, error);
	if (base == NULL)
	{
		g_prefix_error(error, "%s: extends %s: ", f->source, parent);
		return NULL;
	}
	return merge(base, f->root);
}

/* the keys the schema knows, a level at a time ("" the top) */
static const gchar *const known_top[] = {
	"extends", "class", "label", "description", "world", "inventory", "death", "needs", "systems", "spawns",
	"factions", "bases", "loot", "intro", "custom", "zombies", "guide", "train", "towns", "territory", "trade", "start_kit", NULL
};
static const gchar *const known_zombies[] = { "break_blocks", "infection", "hordes", "horde_size", "crowd", "crowd_night", NULL };
static const gchar *const known_territory[] = { "classes", "home", "holders", "days", "share", "squad", NULL };
static const gchar *const known_towns[] = { "classes", "resident", "guard", "active", NULL };
static const gchar *const known_train[] = { "pursuit", "craft_stock", "hints", "start", "start_fuel", "start_cargo", "start_heater", NULL };
static const gchar *const known_world[] = { "generator", "spawn", "gamemode", NULL };
static const gchar *const known_inventory[] = { "system", "secure_container", "melee_slot", NULL };
static const gchar *const known_death[] = { "rule", "body_days", "respawn_kit", NULL };
static const gchar *const known_needs[] = { "food", "water", "warmth", "water_rate", "warmth_rate", NULL };
static const gchar *const known_systems[] = { "monsters", "animals", "research", "pollution", NULL };

/* warns about keys of @m not in @known (under @where of @mode) */
static void
check_keys(
	const gchar         *mode,
	const gchar         *where,
	YamlMapping         *m,
	const gchar * const *known
){
	guint i;

	for (i = 0; m != NULL && i < yaml_mapping_get_size(m); i++)
		if (!g_strv_contains(known, yaml_mapping_get_key(m, i)))
			g_warning("world mode %s: unknown key %s%s%s (mods: put your own under custom:)", mode, where,
			          *where != '\0' ? "." : "", yaml_mapping_get_key(m, i));
}

/* a scalar member as text, or NULL */
static const gchar *
text_of(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = (m != NULL) ? yaml_mapping_get_member(m, key) : NULL;

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(n) : NULL;
}

/* a boolean member: TRUE/FALSE, or @fallback when missing; a non-boolean is an error */
static gboolean
bool_of(
	YamlMapping  *m,
	const gchar  *key,
	gboolean      fallback,
	gboolean     *out,
	const gchar  *mode,
	GError      **error
){
	const gchar *t = text_of(m, key);

	if (t == NULL)
	{
		*out = fallback;
		return TRUE;
	}
	if (g_ascii_strcasecmp(t, "true") == 0 || g_ascii_strcasecmp(t, "yes") == 0 || g_ascii_strcasecmp(t, "on") == 0)
		*out = TRUE;
	else if (g_ascii_strcasecmp(t, "false") == 0 || g_ascii_strcasecmp(t, "no") == 0 || g_ascii_strcasecmp(t, "off") == 0)
		*out = FALSE;
	else
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "world mode %s: %s: true or false, not \"%s\"",
		            mode, key, t);
		return FALSE;
	}
	return TRUE;
}

/* a number member within [lo, hi], or @fallback when missing */
static gboolean
number_of(
	YamlMapping  *m,
	const gchar  *key,
	gdouble       fallback,
	gdouble       lo,
	gdouble       hi,
	gdouble      *out,
	const gchar  *mode,
	GError      **error
){
	const gchar *t = text_of(m, key);
	gchar *end = NULL;
	gdouble v;

	if (t == NULL)
	{
		*out = fallback;
		return TRUE;
	}
	v = g_ascii_strtod(t, &end);
	if (end == t || *end != '\0' || !(v >= lo && v <= hi))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "world mode %s: %s: a number from %g to %g, not \"%s\"",
		            mode, key, lo, hi, t);
		return FALSE;
	}
	*out = v;
	return TRUE;
}

/* one of @choices (index into it), or @fallback when missing */
static gboolean
choice_of(
	YamlMapping          *m,
	const gchar          *key,
	const gchar * const  *choices,
	gint                  fallback,
	gint                 *out,
	const gchar          *mode,
	GError              **error
){
	const gchar *t = text_of(m, key);
	gint i;

	if (t == NULL)
	{
		*out = fallback;
		return TRUE;
	}
	for (i = 0; choices[i] != NULL; i++)
		if (g_strcmp0(choices[i], t) == 0)
		{
			*out = i;
			return TRUE;
		}
	{
		g_autofree gchar *all = g_strjoinv(", ", (gchar **)choices);

		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "world mode %s: %s: one of %s, not \"%s\"", mode, key,
		            all, t);
	}
	return FALSE;
}

/* a kit, called @key in the file: a mapping item: count */
static gboolean
read_kit(
	CraftWorldModeSettings  *s,
	const gchar             *key,
	GPtrArray               *kit,
	YamlNode                *n,
	GError                 **error
){
	guint i;

	if (n == NULL)
		return TRUE;
	if (yaml_node_get_node_type(n) == YAML_NODE_MAPPING)
	{
		YamlMapping *m = yaml_node_get_mapping(n);

		for (i = 0; i < yaml_mapping_get_size(m); i++)
		{
			CraftWorldModeKitItem *k = g_new0(CraftWorldModeKitItem, 1);
			YamlNode *v = yaml_mapping_get_value(m, i);
			gint64 c = (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_SCALAR) ? yaml_node_get_int(v) : 1;

			k->item = g_strdup(yaml_mapping_get_key(m, i));
			k->count = (guint)CLAMP(c, 1, 9999);
			g_ptr_array_add(kit, k);
		}
		return TRUE;
	}
	g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "world mode %s: %s: a mapping of item: count",
	            s->name, key);
	return FALSE;
}

/* the spawn table: a list of { mob, weight, time, zone, group } */
static gboolean
read_spawns(
	CraftWorldModeSettings  *s,
	YamlSequence            *list,
	GError                 **error
){
	guint i;

	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlNode *n = yaml_sequence_get_element(list, i);
		YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		CraftWorldModeSpawn *sp;
		gdouble weight;
		gdouble group;
		const gchar *time;

		if (m == NULL || text_of(m, "mob") == NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "world mode %s: spawns[%u]: needs a mob", s->name, i);
			return FALSE;
		}
		if (!number_of(m, "weight", 1, 0, 100000, &weight, s->name, error) ||
		    !number_of(m, "group", 1, 1, 64, &group, s->name, error))
			return FALSE;
		time = text_of(m, "time") != NULL ? text_of(m, "time") : "any";
		if (g_strcmp0(time, "day") != 0 && g_strcmp0(time, "night") != 0 && g_strcmp0(time, "any") != 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "world mode %s: spawns[%u].time: day, night or any",
			            s->name, i);
			return FALSE;
		}
		sp = g_new0(CraftWorldModeSpawn, 1);
		sp->mob = g_strdup(text_of(m, "mob"));
		sp->weight = (guint)weight;
		sp->time = g_strdup(time);
		sp->zone = g_strdup(text_of(m, "zone") != NULL ? text_of(m, "zone") : "any");
		sp->group = (guint)group;
		g_ptr_array_add(s->spawns, sp);
	}
	return TRUE;
}

/* the resolved mapping @m as settings */
static CraftWorldModeSettings *
parse_settings(
	const gchar  *name,
	YamlMapping  *m,
	GError      **error
){
	static const gchar *const inventories[] = { "classic", "grid", NULL };
	static const gchar *const deaths[] = { "drop", "body", "keep", NULL };
	static const gchar *const bases[] = { "none", "claims", "hideout", "train", NULL };
	static const gchar *const pursuits[] = { "off", "easy", "normal", "hard", NULL };
	static const gchar *const spawn_rules[] = { "world", "scatter", NULL };
	static const gchar *const gamemodes[] = { "survival", "creative", "spectator", NULL };
	CraftWorldModeSettings *s = g_atomic_rc_box_new0(CraftWorldModeSettings);
	YamlMapping *world = yaml_mapping_get_mapping_member(m, "world");
	YamlMapping *inv = yaml_mapping_get_mapping_member(m, "inventory");
	YamlMapping *death = yaml_mapping_get_mapping_member(m, "death");
	YamlMapping *needs = yaml_mapping_get_mapping_member(m, "needs");
	YamlMapping *systems = yaml_mapping_get_mapping_member(m, "systems");
	YamlMapping *zombies = yaml_mapping_get_mapping_member(m, "zombies");
	YamlMapping *train = yaml_mapping_get_mapping_member(m, "train");
	YamlMapping *towns = yaml_mapping_get_mapping_member(m, "towns");
	YamlMapping *territory = yaml_mapping_get_mapping_member(m, "territory");
	gint choice;

	s->name = g_strdup(name);
	s->respawn_kit = g_ptr_array_new_with_free_func(kit_item_free);
	s->start_kit = g_ptr_array_new_with_free_func(kit_item_free);
	s->start_cargo = g_ptr_array_new_with_free_func(kit_item_free);
	s->spawns = g_ptr_array_new_with_free_func(spawn_free);
	s->loot = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	check_keys(name, "", m, known_top);
	check_keys(name, "world", world, known_world);
	check_keys(name, "inventory", inv, known_inventory);
	check_keys(name, "death", death, known_death);
	check_keys(name, "needs", needs, known_needs);
	check_keys(name, "systems", systems, known_systems);
	check_keys(name, "zombies", zombies, known_zombies);
	check_keys(name, "train", train, known_train);
	check_keys(name, "towns", towns, known_towns);
	check_keys(name, "territory", territory, known_territory);

	/* 1. names */
	s->label = g_strdup(text_of(m, "label") != NULL ? text_of(m, "label") : name);
	s->description = g_strdup(text_of(m, "description") != NULL ? text_of(m, "description") : "");
	s->extends = g_strdup(text_of(m, "extends"));
	s->class_name = g_strdup(text_of(m, "class"));
	s->intro = g_strdup(text_of(m, "intro"));
	s->guide = g_strdup(text_of(m, "guide"));

	/* 2. the world */
	s->generator = g_strdup(text_of(world, "generator"));
	if (!choice_of(world, "spawn", spawn_rules, 0, &choice, name, error))
		goto fail;
	s->spawn_rule = g_strdup(spawn_rules[choice]);
	if (text_of(world, "gamemode") != NULL)
	{
		if (!choice_of(world, "gamemode", gamemodes, 0, &choice, name, error))
			goto fail;
		s->default_gamemode = g_strdup(gamemodes[choice]);
	}

	/* 3. the inventory */
	if (!choice_of(inv, "system", inventories, 0, &choice, name, error))
		goto fail;
	s->inventory = (CraftInventorySystem)choice;
	s->secure_container = g_strdup(text_of(inv, "secure_container"));
	if (!bool_of(inv, "melee_slot", FALSE, &s->melee_slot, name, error))
		goto fail;

	/* 4. death */
	if (!choice_of(death, "rule", deaths, 0, &choice, name, error) ||
	    !number_of(death, "body_days", 3, 0, 1000, &s->body_days, name, error) ||
	    !read_kit(s, "death.respawn_kit", s->respawn_kit, death != NULL ? yaml_mapping_get_member(death, "respawn_kit") : NULL, error) ||
	    !read_kit(s, "start_kit", s->start_kit, yaml_mapping_get_member(m, "start_kit"), error))
		goto fail;
	s->death = (CraftDeathRule)choice;

	/* 5. needs */
	if (!bool_of(needs, "food", TRUE, &s->need_food, name, error) ||
	    !bool_of(needs, "water", FALSE, &s->need_water, name, error) ||
	    !bool_of(needs, "warmth", FALSE, &s->need_warmth, name, error) ||
	    !number_of(needs, "water_rate", 1, 0, 100, &s->water_rate, name, error) ||
	    !number_of(needs, "warmth_rate", 1, 0, 100, &s->warmth_rate, name, error))
		goto fail;

	/* 6. systems */
	if (!bool_of(systems, "monsters", TRUE, &s->monsters, name, error) ||
	    !bool_of(systems, "animals", TRUE, &s->animals, name, error) ||
	    !bool_of(systems, "research", TRUE, &s->research, name, error) ||
	    !bool_of(systems, "pollution", TRUE, &s->pollution, name, error))
		goto fail;

	/* 6b. (0.58) what zombies do */
	if (!bool_of(zombies, "break_blocks", FALSE, &s->zombies_break, name, error) ||
	    !number_of(zombies, "infection", 0, 0, 1, &s->zombies_infection, name, error) ||
	    !bool_of(zombies, "hordes", FALSE, &s->zombies_hordes, name, error) ||
	    !number_of(zombies, "horde_size", 10, 1, 64, &s->horde_size, name, error) ||
	    !number_of(zombies, "crowd", 8, 0, 64, &s->crowd, name, error) ||
	    !number_of(zombies, "crowd_night", MAX(s->crowd, 8.0), 0, 64, &s->crowd_night, name, error))
		goto fail;

	/* 7. spawns, factions, bases, loot */
	/* the train one lives on (0.76) */
	if (!choice_of(train, "pursuit", pursuits, CRAFT_PURSUIT_OFF, &choice, name, error))
		goto fail;
	s->pursuit = (CraftPursuit)choice;
	if (!bool_of(train, "craft_stock", TRUE, &s->craft_stock, name, error) ||
	    !bool_of(train, "hints", TRUE, &s->train_hints, name, error) ||
	    !number_of(train, "start_fuel", 0.4, 0, 1, &s->start_fuel, name, error) ||
	    !bool_of(train, "start_heater", FALSE, &s->start_heater, name, error) ||
	    !read_kit(s, "train.start_cargo", s->start_cargo, train != NULL ? yaml_mapping_get_member(train, "start_cargo") : NULL, error))
		goto fail;
	{
		YamlSequence *q = (train != NULL) ? yaml_mapping_get_sequence_member(train, "start") : NULL;
		GPtrArray *names = g_ptr_array_new();
		guint i;

		for (i = 0; q != NULL && i < yaml_sequence_get_length(q) && i < 8; i++)
			if (yaml_sequence_get_string_element(q, i) != NULL)
				g_ptr_array_add(names, g_strdup(yaml_sequence_get_string_element(q, i)));
		g_ptr_array_add(names, NULL);
		s->start_train = (gchar **)g_ptr_array_free(names, FALSE);
	}
	/* the towns people live in (0.77) */
	{
		YamlSequence *q = (towns != NULL) ? yaml_mapping_get_sequence_member(towns, "classes") : NULL;
		GPtrArray *names = g_ptr_array_new();
		guint i;

		for (i = 0; q != NULL && i < yaml_sequence_get_length(q) && i < 8; i++)
			if (yaml_sequence_get_string_element(q, i) != NULL)
				g_ptr_array_add(names, g_strdup(yaml_sequence_get_string_element(q, i)));
		g_ptr_array_add(names, NULL);
		s->town_classes = (gchar **)g_ptr_array_free(names, FALSE);
	}
	if (towns != NULL)
	{
		s->town_resident = g_strdup(text_of(towns, "resident"));
		s->town_guard = g_strdup(text_of(towns, "guard"));
	}
	if (!number_of(towns, "active", 40, 0, 120, &s->town_active, name, error))
		goto fail;
	/* who holds which part of a town (0.77) */
	if (territory != NULL)
	{
		YamlSequence *q = yaml_mapping_get_sequence_member(territory, "classes");
		YamlMapping *h = yaml_mapping_get_mapping_member(territory, "holders");
		GPtrArray *names = g_ptr_array_new();
		GPtrArray *who = g_ptr_array_new();
		GPtrArray *kinds = g_ptr_array_new();
		guint i;

		for (i = 0; q != NULL && i < yaml_sequence_get_length(q) && i < 8; i++)
			if (yaml_sequence_get_string_element(q, i) != NULL)
				g_ptr_array_add(names, g_strdup(yaml_sequence_get_string_element(q, i)));
		for (i = 0; h != NULL && i < yaml_mapping_get_size(h) && i < 16; i++)
			if (text_of(h, yaml_mapping_get_key(h, i)) != NULL)
			{
				g_ptr_array_add(who, g_strdup(yaml_mapping_get_key(h, i)));
				g_ptr_array_add(kinds, g_strdup(text_of(h, yaml_mapping_get_key(h, i))));
			}
		g_ptr_array_add(names, NULL);
		g_ptr_array_add(who, NULL);
		g_ptr_array_add(kinds, NULL);
		s->territory_classes = (gchar **)g_ptr_array_free(names, FALSE);
		s->territory_holders = (gchar **)g_ptr_array_free(who, FALSE);
		s->territory_kinds = (gchar **)g_ptr_array_free(kinds, FALSE);
		s->territory_home = g_strdup(text_of(territory, "home"));
	}
	if (!number_of(territory, "days", 4, 1, 1000, &s->territory_days, name, error) ||
	    !number_of(territory, "share", 0.25, 0, 1, &s->territory_share, name, error) ||
	    !number_of(territory, "squad", 4, 1, 12, &s->territory_squad, name, error))
		goto fail;
	if (!read_spawns(s, yaml_mapping_get_sequence_member(m, "spawns"), error))
		goto fail;
	{
		YamlSequence *f = yaml_mapping_get_sequence_member(m, "factions");
		GPtrArray *names = g_ptr_array_new();
		guint i;

		for (i = 0; f != NULL && i < yaml_sequence_get_length(f); i++)
			if (yaml_sequence_get_string_element(f, i) != NULL)
				g_ptr_array_add(names, g_strdup(yaml_sequence_get_string_element(f, i)));
		g_ptr_array_add(names, NULL);
		s->factions = (gchar **)g_ptr_array_free(names, FALSE);
	}
	if (!choice_of(m, "bases", bases, 1, &choice, name, error))
		goto fail;
	s->bases = (CraftBaseRule)choice;
	{
		static const gchar *const trades[] = { "usual", "scavenging", NULL };

		if (!choice_of(m, "trade", trades, 0, &choice, name, error))
			goto fail;
		s->scavenging = choice == 1;
	}
	{
		YamlMapping *loot = yaml_mapping_get_mapping_member(m, "loot");
		guint i;

		for (i = 0; loot != NULL && i < yaml_mapping_get_size(loot); i++)
			if (text_of(loot, yaml_mapping_get_key(loot, i)) != NULL)
				g_hash_table_replace(s->loot, g_strdup(yaml_mapping_get_key(loot, i)),
				                     g_strdup(text_of(loot, yaml_mapping_get_key(loot, i))));
	}
	/* 8. a mod's own keys, as they are */
	if (yaml_mapping_get_mapping_member(m, "custom") != NULL)
		s->custom = yaml_mapping_ref(yaml_mapping_get_mapping_member(m, "custom"));
	return s;

fail:
	craft_world_mode_settings_unref(s);
	return NULL;
}

/**
 * craft_world_mode_table_resolve:
 * @self: a table
 * @name: a mode's name
 * @error: return location for a #GError
 *
 * The mode's settings: everything it extends, then its own, checked.
 *
 * Returns: (transfer full) (nullable): the settings, %NULL with @error set
 *   for an unknown mode, a cycle or a bad value
 */
CraftWorldModeSettings *
craft_world_mode_table_resolve(
	CraftWorldModeTable  *self,
	const gchar          *name,
	GError              **error
){
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(YamlNode) merged = NULL;
	ModeFile *f;
	CraftWorldModeSettings *s;

	g_return_val_if_fail(CRAFT_IS_WORLD_MODE_TABLE(self), NULL);
	g_return_val_if_fail(name != NULL, NULL);
	merged = resolve_node(self, name, seen, error);
	if (merged == NULL)
		return NULL;
	s = parse_settings(name, yaml_node_get_mapping(merged), error);
	if (s == NULL)
	{
		f = g_hash_table_lookup(self->files, name);
		g_prefix_error(error, "%s: ", f != NULL ? f->source : name);
		return NULL;
	}
	/* `extends` and `class` are the mode's own, not inherited: a child names its own parent */
	f = g_hash_table_lookup(self->files, name);
	g_free(s->extends);
	s->extends = g_strdup(text_of(yaml_node_get_mapping(f->root), "extends"));
	return s;
}
