/* craft-config.c - comment-preserving YAML configuration
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * An CraftConfig owns one YAML tree parsed with comment capture.  Getters read
 * the tree and fall back to the schema default when a key is missing or
 * invalid; setters validate against the schema and change the tree in
 * place, carrying the old node's comments over, so a save writes the
 * user's file back with every comment and unknown key intact.
 *
 * Saving is atomic (write to a temporary file, then rename) and refuses to
 * overwrite a file that was changed on disk since it was loaded or last
 * saved (CRAFT_ERROR_CONFLICT): an editor open on the same file must never
 * lose its edits to a settings menu.
 */

#include "librecraft.h"
#include "craft-default-config.h"

#include <yaml-glib.h>

#include <glib/gstdio.h>
#include <errno.h>
#include <string.h>

struct _CraftConfig
{
	GObject    parent_instance;

	YamlNode  *root;         /* (owned) a mapping */
	gchar     *path;         /* (owned) (nullable) the file saves go to */
	GPtrArray *warnings;     /* (owned) (element-type utf8) */

	/*
	 * save_mutex serialises saves (they may run on GTask worker threads)
	 * and guards loaded_hash: the SHA-256 of the file as we last read or
	 * wrote it, NULL when the file did not exist.
	 */
	GMutex     save_mutex;
	gchar     *loaded_hash;
};

enum
{
	PROP_0,
	PROP_PATH,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(CraftConfig, craft_config, G_TYPE_OBJECT)

G_DEFINE_ENUM_TYPE(CraftConfigRole, craft_config_role,
	G_DEFINE_ENUM_VALUE(CRAFT_CONFIG_ROLE_CLIENT, "client"),
	G_DEFINE_ENUM_VALUE(CRAFT_CONFIG_ROLE_SERVER, "server"))

/* ── tree helpers ────────────────────────────────────────────────────── */

/*
 * lookup_node:
 *
 * Walks a dotted key through nested mappings.  Returns (transfer none) the
 * value node, or NULL when any component is missing or not a mapping.
 */
static YamlNode *
lookup_node(
	YamlNode    *root,
	const gchar *key
){
	g_auto(GStrv) parts = NULL;
	YamlNode *node;
	guint i;

	if (root == NULL)
		return NULL;
	parts = g_strsplit(key, ".", -1);
	node = root;
	for (i = 0; parts[i] != NULL; i++)
	{
		if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
			return NULL;
		node = yaml_mapping_get_member(yaml_node_get_mapping(node), parts[i]);
		if (node == NULL)
			return NULL;
	}
	return node;
}

/*
 * scalar_text:
 *
 * The raw text of a scalar node, or NULL for anything else.
 */
static const gchar *
scalar_text(
	YamlNode *node
){
	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SCALAR)
		return NULL;
	return yaml_node_get_scalar(node);
}

static void
add_warning(
	CraftConfig    *self,
	const gchar *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
add_warning(
	CraftConfig    *self,
	const gchar *format,
	...
){
	va_list args;
	gchar *msg;

	va_start(args, format);
	msg = g_strdup_vprintf(format, args);
	va_end(args);
	g_ptr_array_add(self->warnings, msg);
}

/*
 * validate_mapping:
 *
 * Records a warning for every unknown key and for every present option
 * whose value fails the schema.  Unknown keys stay in the tree and are
 * written back untouched: they may belong to a newer librecraft or a mod,
 * and silently deleting a user's settings is never acceptable.
 */
static void
validate_mapping(
	CraftConfig    *self,
	YamlMapping *mapping,
	const gchar *prefix
){
	guint i;
	guint n;

	n = yaml_mapping_get_size(mapping);
	for (i = 0; i < n; i++)
	{
		const gchar *name;
		g_autofree gchar *key = NULL;
		const CraftConfigOption *opt;
		YamlNode *value;

		name = yaml_mapping_get_key(mapping, i);
		value = yaml_mapping_get_value(mapping, i);
		key = (prefix != NULL) ? g_strdup_printf("%s.%s", prefix, name) : g_strdup(name);
		opt = craft_config_schema_lookup(key);
		if (opt == NULL)
		{
			add_warning(self, "unknown option \"%s\" (kept, ignored)", key);
			continue;
		}
		if (opt->type == CRAFT_CONFIG_TYPE_SECTION)
		{
			if (yaml_node_get_node_type(value) == YAML_NODE_MAPPING)
				validate_mapping(self, yaml_node_get_mapping(value), key);
			else if (yaml_node_get_node_type(value) != YAML_NODE_NULL)
				add_warning(self, "\"%s\" must be a section (mapping); its options use defaults", key);
			continue;
		}
		if (opt->type == CRAFT_CONFIG_TYPE_STRING_LIST)
		{
			if (yaml_node_get_node_type(value) != YAML_NODE_SEQUENCE &&
			    yaml_node_get_node_type(value) != YAML_NODE_NULL)
				add_warning(self, "\"%s\" must be a list; using the default", key);
			continue;
		}
		{
			g_autoptr(GError) err = NULL;
			const gchar *text;

			text = scalar_text(value);
			if (text == NULL)
			{
				add_warning(self, "\"%s\" must be a single value; using the default", key);
				continue;
			}
			if (!craft_config_option_validate(opt, text, &err))
				add_warning(self, "%s; using the default \"%s\"", err->message, opt->default_value);
		}
	}
}

/*
 * parse_into:
 *
 * Parses @text (from @origin, for messages) with comment capture and makes
 * it this config's tree.  An empty document means "all defaults".
 */
static gboolean
parse_into(
	CraftConfig     *self,
	const gchar  *text,
	const gchar  *origin,
	GError      **error
){
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	YamlNode *root;

	parser = yaml_parser_new();
	yaml_parser_set_capture_comments(parser, TRUE);
	if (!yaml_parser_load_from_data(parser, text, -1, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "%s: %s", origin, local->message);
		return FALSE;
	}
	root = yaml_parser_steal_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) == YAML_NODE_NULL)
	{
		g_autoptr(YamlMapping) empty = yaml_mapping_new();

		if (root != NULL)
			yaml_node_unref(root);
		root = yaml_node_new_mapping(empty);
	}
	if (yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		yaml_node_unref(root);
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG,
		            "%s: the top level must be a mapping of sections", origin);
		return FALSE;
	}
	g_clear_pointer(&self->root, yaml_node_unref);
	self->root = root;
	g_ptr_array_set_size(self->warnings, 0);
	validate_mapping(self, yaml_node_get_mapping(root), NULL);
	return TRUE;
}

/*
 * file_sha256:
 *
 * The hex SHA-256 of a file's content, or NULL when it cannot be read.
 */
static gchar *
file_sha256(
	const gchar *path
){
	g_autofree gchar *data = NULL;
	gsize len;

	if (!g_file_get_contents(path, &data, &len, NULL))
		return NULL;
	return g_compute_checksum_for_data(G_CHECKSUM_SHA256, (const guchar *)data, len);
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
craft_config_finalize(
	GObject *object
){
	CraftConfig *self = CRAFT_CONFIG(object);

	g_clear_pointer(&self->root, yaml_node_unref);
	g_clear_pointer(&self->path, g_free);
	g_clear_pointer(&self->warnings, g_ptr_array_unref);
	g_clear_pointer(&self->loaded_hash, g_free);
	g_mutex_clear(&self->save_mutex);
	G_OBJECT_CLASS(craft_config_parent_class)->finalize(object);
}

static void
craft_config_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	CraftConfig *self = CRAFT_CONFIG(object);

	switch (prop_id)
	{
	case PROP_PATH:
		g_value_set_string(value, self->path);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
craft_config_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	CraftConfig *self = CRAFT_CONFIG(object);

	switch (prop_id)
	{
	case PROP_PATH:
		craft_config_set_path(self, g_value_get_string(value));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
craft_config_class_init(
	CraftConfigClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->finalize = craft_config_finalize;
	object_class->get_property = craft_config_get_property;
	object_class->set_property = craft_config_set_property;

	/**
	 * CraftConfig:path: (nullable)
	 *
	 * The file craft_config_save() writes, or %NULL for an in-memory config.
	 */
	props[PROP_PATH] =
		g_param_spec_string("path", NULL, NULL, NULL,
		                    G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);

	/**
	 * CraftConfig::changed:
	 * @self: the config
	 * @key: the dotted key of the option that changed
	 *
	 * Emitted after a setter stored a new value (before it is saved).
	 * Detailed by the key, so `changed::client.graphics.fov` watches one
	 * option.
	 */
	signals[SIGNAL_CHANGED] =
		g_signal_new("changed", G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST | G_SIGNAL_DETAILED,
		             0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
craft_config_init(
	CraftConfig *self
){
	g_autoptr(YamlMapping) empty = yaml_mapping_new();

	self->root = yaml_node_new_mapping(empty);
	self->warnings = g_ptr_array_new_with_free_func(g_free);
	g_mutex_init(&self->save_mutex);
}

/* ── construction and paths ──────────────────────────────────────────── */

/**
 * craft_config_get_default_yaml:
 *
 * The complete, commented default configuration compiled into the
 * library: what `--generate-yaml-config` prints.
 *
 * Returns: (transfer none): the YAML text
 */
const gchar *
craft_config_get_default_yaml(void)
{
	return craft_default_config_yaml;
}

/**
 * craft_config_get_default_path:
 * @role: which program asks
 *
 * The client's file is `$LIBRECRAFT_CONFIG`, else
 * `$XDG_CONFIG_HOME/librecraft/config.yaml`.  A dedicated server's is
 * `$LIBRECRAFT_SERVER_CONFIG`, else `server.yaml` in the working directory.
 *
 * Returns: (transfer full): the path
 */
gchar *
craft_config_get_default_path(
	CraftConfigRole role
){
	const gchar *env;

	if (role == CRAFT_CONFIG_ROLE_SERVER)
	{
		env = g_getenv("LIBRECRAFT_SERVER_CONFIG");
		if (env != NULL && *env != '\0')
			return g_strdup(env);
		return g_strdup("server.yaml");
	}
	env = g_getenv("LIBRECRAFT_CONFIG");
	if (env != NULL && *env != '\0')
		return g_strdup(env);
	return g_build_filename(g_get_user_config_dir(), "librecraft", "config.yaml", NULL);
}

/**
 * craft_config_new:
 *
 * An in-memory configuration holding nothing: every getter returns the
 * schema default.
 *
 * Returns: (transfer full): a new #CraftConfig
 */
CraftConfig *
craft_config_new(void)
{
	return g_object_new(CRAFT_TYPE_CONFIG, NULL);
}

/**
 * craft_config_new_from_data:
 * @text: a YAML document
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the configuration, or %NULL when
 *   @text is not a YAML mapping
 */
CraftConfig *
craft_config_new_from_data(
	const gchar  *text,
	GError      **error
){
	g_autoptr(CraftConfig) self = NULL;

	g_return_val_if_fail(text != NULL, NULL);

	self = craft_config_new();
	if (!parse_into(self, text, "configuration", error))
		return NULL;
	return g_steal_pointer(&self);
}

/**
 * craft_config_new_from_file:
 * @path: a YAML file
 * @error: return location for a #GError
 *
 * Reads @path, which later saves write back to.
 *
 * Returns: (transfer full) (nullable): the configuration, or %NULL when
 *   the file cannot be read or parsed
 */
CraftConfig *
craft_config_new_from_file(
	const gchar  *path,
	GError      **error
){
	g_autoptr(CraftConfig) self = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GError) local = NULL;
	gsize len;

	g_return_val_if_fail(path != NULL, NULL);

	if (!g_file_get_contents(path, &text, &len, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s", local->message);
		return NULL;
	}
	self = craft_config_new();
	if (!parse_into(self, text, path, error))
		return NULL;
	self->path = g_strdup(path);
	self->loaded_hash = g_compute_checksum_for_data(G_CHECKSUM_SHA256, (const guchar *)text, len);
	return g_steal_pointer(&self);
}

/**
 * craft_config_load:
 * @role: which program loads it (decides the default path)
 * @explicit_path: (nullable): a file given with `--config`, or %NULL
 * @error: return location for a #GError
 *
 * Loads @explicit_path or the role's default path.  When that file does
 * not exist yet the result starts from the full commented default config,
 * so the first save writes a complete, documented file there.
 *
 * Returns: (transfer full) (nullable): the configuration, or %NULL when an
 *   existing file cannot be read or parsed
 */
CraftConfig *
craft_config_load(
	CraftConfigRole   role,
	const gchar   *explicit_path,
	GError       **error
){
	g_autofree gchar *path = NULL;
	CraftConfig *self;

	path = (explicit_path != NULL) ? g_strdup(explicit_path) : craft_config_get_default_path(role);
	if (g_file_test(path, G_FILE_TEST_EXISTS))
		return craft_config_new_from_file(path, error);

	self = craft_config_new_from_data(craft_default_config_yaml, error);
	if (self != NULL)
		self->path = g_steal_pointer(&path);
	return self;
}

/**
 * craft_config_get_path:
 * @self: a #CraftConfig
 *
 * Returns: (transfer none) (nullable): the file saves go to
 */
const gchar *
craft_config_get_path(
	CraftConfig *self
){
	g_return_val_if_fail(CRAFT_IS_CONFIG(self), NULL);
	return self->path;
}

/**
 * craft_config_set_path:
 * @self: a #CraftConfig
 * @path: (nullable): the file saves go to
 *
 * Changing the path forgets the conflict hash: the new file is compared
 * from its next read or write.
 */
void
craft_config_set_path(
	CraftConfig    *self,
	const gchar *path
){
	g_return_if_fail(CRAFT_IS_CONFIG(self));

	if (g_strcmp0(self->path, path) == 0)
		return;
	g_free(self->path);
	self->path = g_strdup(path);
	g_mutex_lock(&self->save_mutex);
	g_clear_pointer(&self->loaded_hash, g_free);
	if (path != NULL)
		self->loaded_hash = file_sha256(path);
	g_mutex_unlock(&self->save_mutex);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_PATH]);
}

/**
 * craft_config_get_warnings:
 * @self: a #CraftConfig
 *
 * Problems found while loading: unknown keys and invalid values (which
 * fall back to their defaults).  Programs print them at startup.
 *
 * Returns: (transfer none) (element-type utf8): the warnings
 */
GPtrArray *
craft_config_get_warnings(
	CraftConfig *self
){
	g_return_val_if_fail(CRAFT_IS_CONFIG(self), NULL);
	return self->warnings;
}

/* ── getters ─────────────────────────────────────────────────────────── */

/*
 * valid_text:
 *
 * The scalar text stored for @key when it is present and valid for the
 * option, else the schema default.  Returns (transfer none).
 */
static const gchar *
valid_text(
	CraftConfig             *self,
	const gchar          *key,
	const CraftConfigOption *opt
){
	const gchar *text;

	text = scalar_text(lookup_node(self->root, key));
	if (text != NULL && craft_config_option_validate(opt, text, NULL))
		return text;
	return opt->default_value;
}

/*
 * require_option:
 *
 * The schema entry for @key, which must exist: asking for an option that
 * is not in the schema is a programming error.
 */
static const CraftConfigOption *
require_option(
	const gchar *key
){
	const CraftConfigOption *opt;

	opt = craft_config_schema_lookup(key);
	if (opt == NULL)
		g_critical("craft_config: \"%s\" is not in the configuration schema", key);
	return opt;
}

/**
 * craft_config_is_set:
 * @self: a #CraftConfig
 * @key: a dotted option key
 *
 * Returns: %TRUE when the file holds a value for @key (valid or not)
 */
gboolean
craft_config_is_set(
	CraftConfig    *self,
	const gchar *key
){
	g_return_val_if_fail(CRAFT_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(key != NULL, FALSE);
	return lookup_node(self->root, key) != NULL;
}

/**
 * craft_config_get_string:
 * @self: a #CraftConfig
 * @key: a string or enum option key
 *
 * Returns: (transfer full): the value, or the schema default
 */
gchar *
craft_config_get_string(
	CraftConfig    *self,
	const gchar *key
){
	const CraftConfigOption *opt;

	g_return_val_if_fail(CRAFT_IS_CONFIG(self), NULL);
	opt = require_option(key);
	if (opt == NULL)
		return g_strdup("");
	return g_strdup(valid_text(self, key, opt));
}

/**
 * craft_config_get_int:
 * @self: a #CraftConfig
 * @key: an integer option key
 *
 * Returns: the value, or the schema default
 */
gint64
craft_config_get_int(
	CraftConfig    *self,
	const gchar *key
){
	const CraftConfigOption *opt;

	g_return_val_if_fail(CRAFT_IS_CONFIG(self), 0);
	opt = require_option(key);
	if (opt == NULL)
		return 0;
	return g_ascii_strtoll(valid_text(self, key, opt), NULL, 10);
}

/**
 * craft_config_get_double:
 * @self: a #CraftConfig
 * @key: a number option key
 *
 * Returns: the value, or the schema default
 */
gdouble
craft_config_get_double(
	CraftConfig    *self,
	const gchar *key
){
	const CraftConfigOption *opt;

	g_return_val_if_fail(CRAFT_IS_CONFIG(self), 0.0);
	opt = require_option(key);
	if (opt == NULL)
		return 0.0;
	return g_ascii_strtod(valid_text(self, key, opt), NULL);
}

/**
 * craft_config_get_boolean:
 * @self: a #CraftConfig
 * @key: a boolean option key
 *
 * Returns: the value, or the schema default
 */
gboolean
craft_config_get_boolean(
	CraftConfig    *self,
	const gchar *key
){
	const CraftConfigOption *opt;

	g_return_val_if_fail(CRAFT_IS_CONFIG(self), FALSE);
	opt = require_option(key);
	if (opt == NULL)
		return FALSE;
	return g_ascii_strcasecmp(valid_text(self, key, opt), "true") == 0;
}

/**
 * craft_config_get_string_list:
 * @self: a #CraftConfig
 * @key: a string-list option key
 *
 * Non-string elements of the stored list are skipped.
 *
 * Returns: (transfer full) (array zero-terminated=1): the list, or the
 *   schema default
 */
gchar **
craft_config_get_string_list(
	CraftConfig    *self,
	const gchar *key
){
	const CraftConfigOption *opt;
	YamlNode *node;
	GPtrArray *out;
	YamlSequence *seq;
	guint i;
	guint n;

	g_return_val_if_fail(CRAFT_IS_CONFIG(self), NULL);
	opt = require_option(key);
	node = lookup_node(self->root, key);
	if (opt == NULL || node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
	{
		if (opt == NULL || opt->default_value == NULL || *opt->default_value == '\0')
			return g_new0(gchar *, 1);
		return g_strsplit(opt->default_value, ",", -1);
	}
	out = g_ptr_array_new();
	seq = yaml_node_get_sequence(node);
	n = yaml_sequence_get_length(seq);
	for (i = 0; i < n; i++)
	{
		const gchar *text = scalar_text(yaml_sequence_get_element(seq, i));

		if (text != NULL)
			g_ptr_array_add(out, g_strdup(text));
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/* ── setters ─────────────────────────────────────────────────────────── */

/*
 * add_doc_comments:
 *
 * Gives a newly created node its schema documentation as leading comment
 * lines, preceded by a blank line, like the generated default file.
 */
static void
add_doc_comments(
	YamlNode    *node,
	const gchar *key
){
	const CraftConfigOption *opt;
	g_auto(GStrv) lines = NULL;
	guint i;

	opt = craft_config_schema_lookup(key);
	yaml_node_set_blank_before(node, TRUE);
	if (opt == NULL || opt->doc == NULL)
		return;
	lines = g_strsplit(opt->doc, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
		yaml_node_add_leading_comment(node, lines[i]);
}

/*
 * ensure_parent:
 *
 * Returns (transfer none) the mapping that holds @key's leaf, creating
 * missing section mappings (with their schema doc as a comment) on the
 * way.  A malformed section (not a mapping) is replaced, keeping its
 * comments.
 */
static YamlMapping *
ensure_parent(
	CraftConfig    *self,
	const gchar *key
){
	g_auto(GStrv) parts = g_strsplit(key, ".", -1);
	YamlMapping *mapping;
	GString *path;
	guint i;

	mapping = yaml_node_get_mapping(self->root);
	path = g_string_new(NULL);
	for (i = 0; parts[i] != NULL && parts[i + 1] != NULL; i++)
	{
		YamlNode *child;

		if (path->len > 0)
			g_string_append_c(path, '.');
		g_string_append(path, parts[i]);
		child = yaml_mapping_get_member(mapping, parts[i]);
		if (child == NULL || yaml_node_get_node_type(child) != YAML_NODE_MAPPING)
		{
			g_autoptr(YamlMapping) fresh = yaml_mapping_new();
			g_autoptr(YamlNode) node = yaml_node_new_mapping(fresh);

			if (child != NULL)
			{
				yaml_node_set_leading_comments(node, yaml_node_get_leading_comments(child));
				yaml_node_set_trailing_comment(node, yaml_node_get_trailing_comment(child));
				yaml_node_set_blank_before(node, yaml_node_get_blank_before(child));
			}
			else
			{
				add_doc_comments(node, path->str);
			}
			yaml_mapping_set_member(mapping, parts[i], node);
			child = yaml_mapping_get_member(mapping, parts[i]);
		}
		mapping = yaml_node_get_mapping(child);
	}
	g_string_free(path, TRUE);
	return mapping;
}

/*
 * replace_value:
 *
 * Stores @node (transfer full) at @key, carrying over the comments and
 * blank line of the node it replaces (yaml-glib's setters drop them with
 * the old value).  A new key gets its schema doc as a leading comment.
 * Emits ::changed.
 */
static void
replace_value(
	CraftConfig    *self,
	const gchar *key,
	YamlNode    *node
){
	YamlMapping *parent;
	YamlNode *old;
	const gchar *leaf;

	parent = ensure_parent(self, key);
	leaf = strrchr(key, '.');
	leaf = (leaf != NULL) ? leaf + 1 : key;
	old = yaml_mapping_get_member(parent, leaf);
	if (old != NULL)
	{
		yaml_node_set_leading_comments(node, yaml_node_get_leading_comments(old));
		yaml_node_set_trailing_comment(node, yaml_node_get_trailing_comment(old));
		yaml_node_set_blank_before(node, yaml_node_get_blank_before(old));
	}
	else
	{
		add_doc_comments(node, key);
	}
	yaml_mapping_set_member(parent, leaf, node);
	yaml_node_unref(node); /* the mapping took its own reference */
	g_signal_emit(self, signals[SIGNAL_CHANGED], g_quark_from_string(key), key);
}

/*
 * check_option:
 *
 * @key must name an option of @type (string setters also write enums)
 * and @text, when given, must be valid for it.
 */
static gboolean
check_option(
	const gchar   *key,
	CraftConfigType   type,
	const gchar   *text,
	GError       **error
){
	const CraftConfigOption *opt;

	opt = craft_config_schema_lookup(key);
	if (opt == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "unknown option \"%s\"", key);
		return FALSE;
	}
	if (opt->type != type && !(type == CRAFT_CONFIG_TYPE_STRING && opt->type == CRAFT_CONFIG_TYPE_ENUM))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "option \"%s\" has a different type", key);
		return FALSE;
	}
	if (text != NULL)
		return craft_config_option_validate(opt, text, error);
	return TRUE;
}

/**
 * craft_config_set_string:
 * @self: a #CraftConfig
 * @key: a string or enum option key
 * @value: the new value
 * @error: return location for a #GError
 *
 * Returns: %TRUE if the value was valid and stored (not yet saved)
 */
gboolean
craft_config_set_string(
	CraftConfig     *self,
	const gchar  *key,
	const gchar  *value,
	GError      **error
){
	const CraftConfigOption *opt;

	g_return_val_if_fail(CRAFT_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(key != NULL && value != NULL, FALSE);

	if (!check_option(key, CRAFT_CONFIG_TYPE_STRING, value, error))
		return FALSE;
	opt = craft_config_schema_lookup(key);
	replace_value(self, key,
	              yaml_node_new_scalar(value, opt->type == CRAFT_CONFIG_TYPE_ENUM
	                                          ? YAML_SCALAR_STYLE_PLAIN
	                                          : YAML_SCALAR_STYLE_DOUBLE_QUOTED));
	return TRUE;
}

/**
 * craft_config_set_int:
 * @self: a #CraftConfig
 * @key: an integer option key
 * @value: the new value
 * @error: return location for a #GError
 *
 * Returns: %TRUE if the value was in range and stored (not yet saved)
 */
gboolean
craft_config_set_int(
	CraftConfig     *self,
	const gchar  *key,
	gint64        value,
	GError      **error
){
	g_autofree gchar *text = NULL;

	g_return_val_if_fail(CRAFT_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(key != NULL, FALSE);

	text = g_strdup_printf("%" G_GINT64_FORMAT, value);
	if (!check_option(key, CRAFT_CONFIG_TYPE_INT, text, error))
		return FALSE;
	replace_value(self, key, yaml_node_new_scalar(text, YAML_SCALAR_STYLE_PLAIN));
	return TRUE;
}

/**
 * craft_config_set_double:
 * @self: a #CraftConfig
 * @key: a number option key
 * @value: the new value
 * @error: return location for a #GError
 *
 * Returns: %TRUE if the value was in range and stored (not yet saved)
 */
gboolean
craft_config_set_double(
	CraftConfig     *self,
	const gchar  *key,
	gdouble       value,
	GError      **error
){
	gchar buf[G_ASCII_DTOSTR_BUF_SIZE];

	g_return_val_if_fail(CRAFT_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(key != NULL, FALSE);

	g_ascii_dtostr(buf, sizeof(buf), value);
	if (!check_option(key, CRAFT_CONFIG_TYPE_DOUBLE, buf, error))
		return FALSE;
	/* keep a decimal point so the file reads as a number, not an int */
	if (strchr(buf, '.') == NULL && strchr(buf, 'e') == NULL && strlen(buf) + 2 < sizeof(buf))
		strcat(buf, ".0");
	replace_value(self, key, yaml_node_new_scalar(buf, YAML_SCALAR_STYLE_PLAIN));
	return TRUE;
}

/**
 * craft_config_set_boolean:
 * @self: a #CraftConfig
 * @key: a boolean option key
 * @value: the new value
 * @error: return location for a #GError
 *
 * Returns: %TRUE if stored (not yet saved)
 */
gboolean
craft_config_set_boolean(
	CraftConfig     *self,
	const gchar  *key,
	gboolean      value,
	GError      **error
){
	g_return_val_if_fail(CRAFT_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(key != NULL, FALSE);

	if (!check_option(key, CRAFT_CONFIG_TYPE_BOOLEAN, value ? "true" : "false", error))
		return FALSE;
	replace_value(self, key, yaml_node_new_scalar(value ? "true" : "false", YAML_SCALAR_STYLE_PLAIN));
	return TRUE;
}

/**
 * craft_config_set_string_list:
 * @self: a #CraftConfig
 * @key: a string-list option key
 * @value: (array zero-terminated=1): the new list
 * @error: return location for a #GError
 *
 * Returns: %TRUE if stored (not yet saved)
 */
gboolean
craft_config_set_string_list(
	CraftConfig            *self,
	const gchar         *key,
	const gchar * const *value,
	GError             **error
){
	g_autoptr(YamlSequence) seq = NULL;
	guint i;

	g_return_val_if_fail(CRAFT_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(key != NULL && value != NULL, FALSE);

	if (!check_option(key, CRAFT_CONFIG_TYPE_STRING_LIST, NULL, error))
		return FALSE;
	seq = yaml_sequence_new();
	for (i = 0; value[i] != NULL; i++)
	{
		g_autoptr(YamlNode) item = yaml_node_new_scalar(value[i], YAML_SCALAR_STYLE_DOUBLE_QUOTED);

		/* the sequence takes its own reference */
		yaml_sequence_add_element(seq, item);
	}
	replace_value(self, key, yaml_node_new_sequence(seq));
	return TRUE;
}

/* ── saving ──────────────────────────────────────────────────────────── */

/**
 * craft_config_to_string:
 * @self: a #CraftConfig
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the YAML document with comments
 */
gchar *
craft_config_to_string(
	CraftConfig  *self,
	GError   **error
){
	g_autoptr(YamlGenerator) gen = NULL;
	gsize len;

	g_return_val_if_fail(CRAFT_IS_CONFIG(self), NULL);

	gen = yaml_generator_new();
	yaml_generator_set_emit_comments(gen, TRUE);
	yaml_generator_set_root(gen, self->root);
	return yaml_generator_to_data(gen, &len, error);
}

/*
 * write_locked:
 *
 * The conflict check and the atomic write.  Called with save_mutex held,
 * on any thread.  @text is the document made by the caller.
 */
static gboolean
write_locked(
	CraftConfig     *self,
	const gchar  *path,
	const gchar  *text,
	GError      **error
){
	g_autofree gchar *current = NULL;
	g_autofree gchar *dir = NULL;
	g_autoptr(GError) local = NULL;

	current = file_sha256(path);
	if (current != NULL && g_strcmp0(current, self->loaded_hash) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFLICT,
		            "%s changed on disk since it was loaded; not overwriting it", path);
		return FALSE;
	}
	dir = g_path_get_dirname(path);
	if (g_mkdir_with_parents(dir, 0700) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create %s: %s", dir, g_strerror(errno));
		return FALSE;
	}
	if (!g_file_set_contents_full(path, text, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s", local->message);
		return FALSE;
	}
	g_free(self->loaded_hash);
	self->loaded_hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, text, -1);
	return TRUE;
}

/**
 * craft_config_save:
 * @self: a #CraftConfig with a path
 * @error: return location for a #GError
 *
 * Writes the configuration to its path, comments included, atomically.
 * Fails with %CRAFT_ERROR_CONFLICT when the file was changed on disk since it
 * was loaded or last saved.  Blocks; UIs use craft_config_save_async().
 *
 * Returns: %TRUE on success
 */
gboolean
craft_config_save(
	CraftConfig  *self,
	GError   **error
){
	g_autofree gchar *text = NULL;
	gboolean ok;

	g_return_val_if_fail(CRAFT_IS_CONFIG(self), FALSE);

	if (self->path == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "this configuration has no file to save to");
		return FALSE;
	}
	text = craft_config_to_string(self, error);
	if (text == NULL)
		return FALSE;
	g_mutex_lock(&self->save_mutex);
	ok = write_locked(self, self->path, text, error);
	g_mutex_unlock(&self->save_mutex);
	return ok;
}

typedef struct
{
	gchar *path;
	gchar *text;
} SaveJob;

static void
save_job_free(
	gpointer data
){
	SaveJob *job = data;

	g_free(job->path);
	g_free(job->text);
	g_free(job);
}

/* the worker thread: the document was already made on the caller's thread */
static void
save_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	CraftConfig *self = CRAFT_CONFIG(source);
	SaveJob *job = data;
	GError *error = NULL;
	gboolean ok;

	(void)cancellable;
	g_mutex_lock(&self->save_mutex);
	ok = write_locked(self, job->path, job->text, &error);
	g_mutex_unlock(&self->save_mutex);
	if (ok)
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

/**
 * craft_config_save_async:
 * @self: a #CraftConfig with a path
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (nullable): called once the file is written
 * @user_data: data for @callback
 *
 * craft_config_save() without blocking: the document is made now (so later
 * changes do not leak into this save), the conflict check and the write
 * run on a worker thread.  Saves are serialised in the order they run.
 */
void
craft_config_save_async(
	CraftConfig            *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) error = NULL;
	SaveJob *job;
	gchar *text;

	g_return_if_fail(CRAFT_IS_CONFIG(self));

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, craft_config_save_async);
	if (self->path == NULL)
	{
		g_task_return_new_error(task, CRAFT_ERROR, CRAFT_ERROR_IO, "this configuration has no file to save to");
		return;
	}
	text = craft_config_to_string(self, &error);
	if (text == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	job = g_new0(SaveJob, 1);
	job->path = g_strdup(self->path);
	job->text = text;
	g_task_set_task_data(task, job, save_job_free);
	g_task_run_in_thread(task, save_thread);
}

/**
 * craft_config_save_finish:
 * @self: a #CraftConfig
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the file was written
 */
gboolean
craft_config_save_finish(
	CraftConfig      *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(CRAFT_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}
