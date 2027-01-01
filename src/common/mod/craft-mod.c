/* craft-mod.c - mods: discovery, sides, crispy compilation, loading
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A mod is a directory with a mod.yaml:
 *
 *   id: example_command         # [a-z0-9_], unique
 *   name: Example command
 *   version: "1.0"
 *   side: server                # client | server | both
 *   api: 1                      # the mod API it was written for
 *   source: example.c           # optional: C compiled by crispy
 *
 * and, optionally, data the server merges (YAML files in recipes/, and
 * smelting.yaml).
 *
 * The host (a server or a client) loads, in its paths' order, every mod
 * whose side includes its own and which is not disabled.  A code mod is
 * compiled once per source and flags (by content hash) into the cache
 * with crispy's gcc backend, opened with g_module_open() and kept
 * resident (a handler a mod forgot to disconnect never points at
 * unloaded code), and its `craft_mod_init` is called with the CraftMod.
 *
 * Mods are trusted native code with the game's privileges: installing one
 * is like installing a program.  The server never sends code to clients.
 */

#include "librecraft.h"
#include <glib/gstdio.h>
#include <string.h>
#include <errno.h>

#include <gmodule.h>
#include <yaml-glib.h>
#include <crispy.h>

#include "craft-mod-flags.h"

GType
craft_mod_side_get_type(void)
{
	static gsize id = 0;
	static const GFlagsValue values[] = {
		{ CRAFT_MOD_SIDE_CLIENT, "CRAFT_MOD_SIDE_CLIENT", "client" },
		{ CRAFT_MOD_SIDE_SERVER, "CRAFT_MOD_SIDE_SERVER", "server" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_flags_register_static(g_intern_static_string("CraftModSide"), values));
	return id;
}

GType
craft_mod_status_get_type(void)
{
	static gsize id = 0;
	static const GEnumValue values[] = {
		{ CRAFT_MOD_STATUS_FOUND, "CRAFT_MOD_STATUS_FOUND", "found" },
		{ CRAFT_MOD_STATUS_RUNNING, "CRAFT_MOD_STATUS_RUNNING", "running" },
		{ CRAFT_MOD_STATUS_DISABLED, "CRAFT_MOD_STATUS_DISABLED", "off" },
		{ CRAFT_MOD_STATUS_OTHER_SIDE, "CRAFT_MOD_STATUS_OTHER_SIDE", "other-side" },
		{ CRAFT_MOD_STATUS_FAILED, "CRAFT_MOD_STATUS_FAILED", "failed" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("CraftModStatus"), values));
	return id;
}

/**
 * craft_mod_status_to_string:
 * @status: a status
 *
 * Returns: (transfer none): `found`, `running`, `off`, `other-side` or
 *   `failed`
 */
const gchar *
craft_mod_status_to_string(
	CraftModStatus status
){
	static const gchar *const names[] = { "found", "running", "off", "other-side", "failed" };

	return ((guint)status < G_N_ELEMENTS(names)) ? names[status] : "?";
}

/* ── a mod ───────────────────────────────────────────────────────────── */

struct _CraftMod
{
	GObject       parent_instance;

	gchar        *id;
	gchar        *name;
	gchar        *version;
	gchar        *dir;
	gchar        *source;     /* (nullable) absolute */
	CraftModSide  side;
	CraftModSide  running;
	GObject      *host;       /* (unowned): the host outlives its mods */
	GModule      *module;     /* (nullable) resident */
	gboolean      started;
	/* 0.81 */
	gchar        *author;     /* (nullable) */
	gchar        *description;/* (nullable) */
	CraftModStatus status;
	gchar        *problem;    /* (nullable) why it did not load */
	GArray       *handlers;   /* ModHandler: what craft_mod_connect() connected */
	gboolean      types;      /* its code defines GTypes, which last as long as the program */
	gchar        *running_hash;   /* (nullable) the source it runs */
};

/* a signal handler of a mod's; the instance is watched, not owned */
typedef struct
{
	GWeakRef *instance;
	gulong    id;
} ModHandler;

G_DEFINE_FINAL_TYPE(CraftMod, craft_mod, G_TYPE_OBJECT)

/* disconnects everything craft_mod_connect() connected */
static void
drop_handlers(
	CraftMod *self
){
	guint i;

	for (i = 0; i < self->handlers->len; i++)
	{
		ModHandler *h = &g_array_index(self->handlers, ModHandler, i);
		GObject *o = g_weak_ref_get(h->instance);

		if (o != NULL && g_signal_handler_is_connected(o, h->id))
			g_signal_handler_disconnect(o, h->id);
		g_clear_object(&o);
		g_weak_ref_clear(h->instance);
		g_free(h->instance);
	}
	g_array_set_size(self->handlers, 0);
}

static void
craft_mod_finalize(
	GObject *object
){
	CraftMod *self = CRAFT_MOD(object);

	g_free(self->id);
	g_free(self->name);
	g_free(self->version);
	g_free(self->dir);
	g_free(self->source);
	g_free(self->author);
	g_free(self->description);
	g_free(self->problem);
	g_free(self->running_hash);
	drop_handlers(self);
	g_array_unref(self->handlers);
	G_OBJECT_CLASS(craft_mod_parent_class)->finalize(object);
}

static void
craft_mod_class_init(
	CraftModClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_mod_finalize;
}

static void
craft_mod_init(
	CraftMod *self
){
	self->handlers = g_array_new(FALSE, FALSE, sizeof(ModHandler));
}

/**
 * craft_mod_get_id:
 * @self: a mod
 *
 * Returns: (transfer none): its id
 */
const gchar *
craft_mod_get_id(
	CraftMod *self
){
	g_return_val_if_fail(CRAFT_IS_MOD(self), NULL);
	return self->id;
}

/**
 * craft_mod_get_version:
 * @self: a mod
 *
 * Returns: (transfer none): its version
 */
const gchar *
craft_mod_get_version(
	CraftMod *self
){
	g_return_val_if_fail(CRAFT_IS_MOD(self), NULL);
	return self->version;
}

/**
 * craft_mod_get_name:
 * @self: a mod
 *
 * Returns: (transfer none): its display name
 */
const gchar *
craft_mod_get_name(
	CraftMod *self
){
	g_return_val_if_fail(CRAFT_IS_MOD(self), NULL);
	return self->name;
}

/**
 * craft_mod_get_side:
 * @self: a mod
 *
 * Returns: where it may run
 */
CraftModSide
craft_mod_get_side(
	CraftMod *self
){
	g_return_val_if_fail(CRAFT_IS_MOD(self), 0);
	return self->side;
}

/**
 * craft_mod_get_running_side:
 * @self: a mod
 *
 * Returns: the side loading it now (a `both` mod loads once per side)
 */
CraftModSide
craft_mod_get_running_side(
	CraftMod *self
){
	g_return_val_if_fail(CRAFT_IS_MOD(self), 0);
	return self->running;
}

/**
 * craft_mod_get_directory:
 * @self: a mod
 *
 * Returns: (transfer none) (type filename): its directory
 */
const gchar *
craft_mod_get_directory(
	CraftMod *self
){
	g_return_val_if_fail(CRAFT_IS_MOD(self), NULL);
	return self->dir;
}

/**
 * craft_mod_get_host:
 * @self: a mod
 *
 * Returns: (transfer none): the #CraftServer or CraftClient loading it
 */
GObject *
craft_mod_get_host(
	CraftMod *self
){
	g_return_val_if_fail(CRAFT_IS_MOD(self), NULL);
	return self->host;
}

/**
 * craft_mod_get_author:
 * @self: a mod
 *
 * Returns: (transfer none) (nullable): who made it, when it says
 */
const gchar *
craft_mod_get_author(
	CraftMod *self
){
	g_return_val_if_fail(CRAFT_IS_MOD(self), NULL);
	return self->author;
}

/**
 * craft_mod_get_description:
 * @self: a mod
 *
 * Returns: (transfer none) (nullable): what it says it does
 */
const gchar *
craft_mod_get_description(
	CraftMod *self
){
	g_return_val_if_fail(CRAFT_IS_MOD(self), NULL);
	return self->description;
}

/**
 * craft_mod_get_status:
 * @self: a mod
 *
 * Returns: what became of it
 */
CraftModStatus
craft_mod_get_status(
	CraftMod *self
){
	g_return_val_if_fail(CRAFT_IS_MOD(self), CRAFT_MOD_STATUS_FAILED);
	return self->status;
}

/**
 * craft_mod_get_error:
 * @self: a mod
 *
 * Returns: (transfer none) (nullable): why it did not load, or why its
 *   last reload was refused
 */
const gchar *
craft_mod_get_error(
	CraftMod *self
){
	g_return_val_if_fail(CRAFT_IS_MOD(self), NULL);
	return self->problem;
}

/**
 * craft_mod_has_code:
 * @self: a mod
 *
 * Returns: whether it is a program (C), not only data
 */
gboolean
craft_mod_has_code(
	CraftMod *self
){
	g_return_val_if_fail(CRAFT_IS_MOD(self), FALSE);
	return self->source != NULL;
}

/* the regular files of a mod's subdirectory with one of two suffixes, sorted, as paths */
static GPtrArray *
files_in(
	const gchar *root,
	const gchar *sub,
	const gchar *suffix,
	const gchar *other,
	guint        depth
){
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *path = (sub != NULL) ? g_build_filename(root, sub, NULL) : g_strdup(root);
	g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL && out->len < 1024)
	{
		g_autofree gchar *full = g_build_filename(path, name, NULL);

		if (g_file_test(full, G_FILE_TEST_IS_REGULAR))
		{
			if (g_str_has_suffix(name, suffix) || (other != NULL && g_str_has_suffix(name, other)))
				g_ptr_array_add(out, g_steal_pointer(&full));
		}
		else if (depth > 0 && *name != '.' && g_file_test(full, G_FILE_TEST_IS_DIR) && !g_file_test(full, G_FILE_TEST_IS_SYMLINK))
			g_ptr_array_extend_and_steal(out, files_in(full, NULL, suffix, other, depth - 1));
	}
	g_ptr_array_sort_values(out, (GCompareFunc)g_strcmp0);
	return out;
}

/* what a mod can hold: its file or directory, and what to call it */
static const struct
{
	const gchar *path;
	const gchar *label;
	gboolean     dir;
	gboolean     fixed;    /* read once: a change waits for a restart */
} contents[] = {
	{ "recipes", "recipes", TRUE, FALSE },
	{ "smelting.yaml", "smelting", FALSE, FALSE },
	{ "loot.yaml", "loot", FALSE, FALSE },
	{ "quests.yaml", "contracts", FALSE, FALSE },
	{ "jobs.yaml", "town jobs", FALSE, FALSE },
	{ "modes", "world modes", TRUE, FALSE },
	{ "guides", "guides", TRUE, FALSE },
	{ "cutscenes", "cutscenes", TRUE, FALSE },
	{ "factions.yaml", "factions", FALSE, TRUE },
	{ "loadouts.yaml", "loadouts", FALSE, TRUE },
	{ "rolling-stock.yaml", "train cars", FALSE, TRUE },
	{ "car-rooms.yaml", "car rooms", FALSE, TRUE },
	{ "models.yaml", "models", FALSE, FALSE },
	{ "gplstone.yaml", "what listens to GPLstone", FALSE, TRUE },
	{ "buildings", "buildings", TRUE, FALSE },
	{ "sites", "places along the line", TRUE, FALSE }
};

/**
 * craft_mod_dup_contents:
 * @self: a mod
 *
 * Returns: (transfer full): what it adds, for people: "code, recipes (2),
 *   world modes (1)", or "nothing"
 */
gchar *
craft_mod_dup_contents(
	CraftMod *self
){
	GString *s = g_string_new(NULL);
	guint i;

	g_return_val_if_fail(CRAFT_IS_MOD(self), NULL);
	if (self->source != NULL)
		g_string_append(s, "code");
	for (i = 0; i < G_N_ELEMENTS(contents); i++)
	{
		if (contents[i].dir)
		{
			g_autoptr(GPtrArray) files = files_in(self->dir, contents[i].path, ".yaml", NULL, 0);

			if (files->len > 0)
				g_string_append_printf(s, "%s%s (%u)", s->len > 0 ? ", " : "", contents[i].label, files->len);
		}
		else
		{
			g_autofree gchar *path = g_build_filename(self->dir, contents[i].path, NULL);

			if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
				g_string_append_printf(s, "%s%s", s->len > 0 ? ", " : "", contents[i].label);
		}
	}
	if (s->len == 0)
		g_string_append(s, "nothing");
	return g_string_free(s, FALSE);
}

/**
 * craft_mod_dup_fixed_fingerprint:
 * @self: a mod
 *
 * A checksum of the data that is read once when the program starts
 * (factions, loadouts, train cars and their rooms): entities and saves
 * refer to those by number, so a change to them waits for a restart.
 *
 * Returns: (transfer full): the checksum
 */
gchar *
craft_mod_dup_fixed_fingerprint(
	CraftMod *self
){
	g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
	guint i;

	g_return_val_if_fail(CRAFT_IS_MOD(self), NULL);
	for (i = 0; i < G_N_ELEMENTS(contents); i++)
	{
		g_autofree gchar *path = NULL;
		g_autofree gchar *text = NULL;
		gsize len = 0;

		if (!contents[i].fixed)
			continue;
		path = g_build_filename(self->dir, contents[i].path, NULL);
		g_checksum_update(sum, (const guchar *)contents[i].path, -1);
		if (g_file_get_contents(path, &text, &len, NULL))
			g_checksum_update(sum, (const guchar *)text, (gssize)len);
	}
	return g_strdup(g_checksum_get_string(sum));
}

/**
 * craft_mod_connect: (skip)
 * @self: the mod connecting
 * @instance: (type GObject.Object): what emits the signal
 * @signal: the signal's name
 * @callback: the handler
 * @user_data: passed to @callback
 *
 * g_signal_connect() for mods: the handler is the mod's, and goes when the
 * mod is switched off or reloaded.  Use it for every handler; one
 * connected any other way stays behind until the mod's own
 * craft_mod_shutdown removes it.
 *
 * Returns: the handler's id
 */
gulong
craft_mod_connect(
	CraftMod    *self,
	gpointer     instance,
	const gchar *signal,
	GCallback    callback,
	gpointer     user_data
){
	ModHandler h;

	g_return_val_if_fail(CRAFT_IS_MOD(self), 0);
	g_return_val_if_fail(G_IS_OBJECT(instance), 0);
	h.id = g_signal_connect(instance, signal, callback, user_data);
	if (h.id == 0)
		return 0;
	h.instance = g_new0(GWeakRef, 1);
	g_weak_ref_init(h.instance, instance);
	g_array_append_val(self->handlers, h);
	return h.id;
}

/* ── the host ────────────────────────────────────────────────────────── */

struct _CraftModHost
{
	GObject       parent_instance;

	CraftModSide  side;
	GObject      *host;       /* (unowned) */
	gchar        *cache_dir;
	GPtrArray    *mods;       /* (element-type CraftMod) loaded, in order */
	GPtrArray    *found;      /* (element-type CraftMod) all of them, by id (0.81) */
	CraftMod     *starting;   /* (unowned) (nullable) the one whose init runs */
	CraftModStoppedFunc stopped;
	gpointer      stopped_data;
};

G_DEFINE_FINAL_TYPE(CraftModHost, craft_mod_host, G_TYPE_OBJECT)

static void
craft_mod_host_finalize(
	GObject *object
){
	CraftModHost *self = CRAFT_MOD_HOST(object);

	craft_mod_host_unload(self);
	g_ptr_array_unref(self->mods);
	g_ptr_array_unref(self->found);
	g_free(self->cache_dir);
	G_OBJECT_CLASS(craft_mod_host_parent_class)->finalize(object);
}

static void
craft_mod_host_class_init(
	CraftModHostClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_mod_host_finalize;
}

static void
craft_mod_host_init(
	CraftModHost *self
){
	self->mods = g_ptr_array_new_with_free_func(g_object_unref);
	self->found = g_ptr_array_new_with_free_func(g_object_unref);
}

/**
 * craft_mod_host_new:
 * @side: %CRAFT_MOD_SIDE_SERVER or %CRAFT_MOD_SIDE_CLIENT
 * @host: (transfer none): the server or client (outlives the host)
 * @cache_dir: (type filename): where compiled mods are kept
 *
 * Returns: (transfer full): a mod host with nothing loaded
 */
CraftModHost *
craft_mod_host_new(
	CraftModSide  side,
	GObject      *host,
	const gchar  *cache_dir
){
	CraftModHost *self;

	g_return_val_if_fail(side == CRAFT_MOD_SIDE_SERVER || side == CRAFT_MOD_SIDE_CLIENT || side == CRAFT_MOD_SIDE_BOTH, NULL);
	g_return_val_if_fail(cache_dir != NULL, NULL);
	self = g_object_new(CRAFT_TYPE_MOD_HOST, NULL);
	self->side = side;
	self->host = host;
	self->cache_dir = g_strdup(cache_dir);
	return self;
}

static gboolean
valid_id(
	const gchar *id
){
	const gchar *p;

	if (id == NULL || *id == '\0' || strlen(id) > 64)
		return FALSE;
	for (p = id; *p != '\0'; p++)
		if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '_')
			return FALSE;
	return TRUE;
}

/*
 * plain_text:
 *
 * @text as one line to show: what does not print becomes a space, and what
 * would turn the rest of the line around (U+202E and its like) goes, so
 * that a mod cannot write its own prompt.
 */
static gchar *
plain_text(
	const gchar *text
){
	g_autofree gchar *valid = g_utf8_make_valid(text, -1);
	GString *out = g_string_new(NULL);
	const gchar *p;

	for (p = valid; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_type(c) == G_UNICODE_FORMAT)
			continue;
		if (g_unichar_isprint(c))
			g_string_append_unichar(out, c);
		else
			g_string_append_c(out, ' ');
	}
	return g_string_free(out, FALSE);
}

/* a line of the manifest for people: printable, and no longer than a screen shows */
static gchar *
text_member(
	YamlMapping *m,
	const gchar *key,
	const gchar *fallback,
	gsize        max
){
	const gchar *v = yaml_mapping_has_member(m, key) ? yaml_mapping_get_string_member(m, key) : fallback;
	gchar *out;

	if (v == NULL)
		return NULL;
	out = plain_text(v);
	if (g_utf8_strlen(out, -1) > (glong)max)
		*g_utf8_offset_to_pointer(out, (glong)max) = '\0';
	return out;
}

/**
 * craft_mod_new_from_directory:
 * @dir: (type filename): a mod's directory
 * @error: return location for a #GError
 *
 * Reads a mod's mod.yaml.  Nothing is loaded.
 *
 * Returns: (transfer full) (nullable): the mod, or %NULL when its manifest
 *   is missing or wrong
 */
CraftMod *
craft_mod_new_from_directory(
	const gchar  *dir,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(dir, "mod.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(CraftMod) mod = NULL;
	YamlNode *root;
	YamlMapping *m;
	const gchar *side;
	const gchar *source;

	if (!yaml_parser_load_from_file(parser, path, error))
		return NULL;
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: not a mapping", path);
		return NULL;
	}
	m = yaml_node_get_mapping(root);
	mod = g_object_new(CRAFT_TYPE_MOD, NULL);
	mod->dir = g_strdup(dir);
	mod->id = g_strdup(yaml_mapping_has_member(m, "id") ? yaml_mapping_get_string_member(m, "id") : NULL);
	if (!valid_id(mod->id))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: the id must be [a-z0-9_], 1 to 64 long", path);
		return NULL;
	}
	mod->name = text_member(m, "name", mod->id, 64);
	mod->version = text_member(m, "version", "0", 24);
	mod->author = text_member(m, "author", NULL, 64);
	mod->description = text_member(m, "description", NULL, 240);
	side = yaml_mapping_has_member(m, "side") ? yaml_mapping_get_string_member(m, "side") : "";
	if (g_strcmp0(side, "client") == 0)
		mod->side = CRAFT_MOD_SIDE_CLIENT;
	else if (g_strcmp0(side, "server") == 0)
		mod->side = CRAFT_MOD_SIDE_SERVER;
	else if (g_strcmp0(side, "both") == 0)
		mod->side = CRAFT_MOD_SIDE_BOTH;
	else
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: side must be client, server or both", path);
		return NULL;
	}
	if (yaml_mapping_has_member(m, "api") && yaml_mapping_get_int_member(m, "api") > CRAFT_MOD_API_VERSION)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_VERSION_MISMATCH, "%s: needs mod API %" G_GINT64_FORMAT " (this is %d)",
		            path, yaml_mapping_get_int_member(m, "api"), CRAFT_MOD_API_VERSION);
		return NULL;
	}
	source = yaml_mapping_has_member(m, "source") ? yaml_mapping_get_string_member(m, "source") : NULL;
	if (source != NULL)
	{
		/* a file inside the mod's directory, nothing else */
		if (g_path_is_absolute(source) || strstr(source, "..") != NULL || !g_str_has_suffix(source, ".c"))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: source must be a .c file in the mod", path);
			return NULL;
		}
		{
			/* "./a.c" and "src//a.c" as the files are listed */
			g_autofree gchar *plain = g_canonicalize_filename(source, "/");

			mod->source = g_build_filename(dir, plain + 1, NULL);
		}
	}
	return g_steal_pointer(&mod);
}

/*
 * source_hash:
 *
 * What a mod's object is made from: every .c, .h and .inc file in it (a change
 * to an included one counts), the flags and the game's version.  Also
 * says whether the code defines GTypes.
 */
static gchar *
source_hash(
	CraftMod  *mod,
	gboolean  *out_types,
	GError   **error
){
	g_autoptr(GPtrArray) files = files_in(mod->dir, NULL, ".c", ".h", 8);
	g_autoptr(GPtrArray) more = files_in(mod->dir, NULL, ".inc", NULL, 8);
	gboolean seen = FALSE;
	g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
	guint i;

	*out_types = FALSE;
	if (!g_file_test(mod->source, G_FILE_TEST_IS_REGULAR))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: no such file", mod->source);
		return NULL;
	}
	g_ptr_array_extend_and_steal(files, g_steal_pointer(&more));
	for (i = 0; i < files->len; i++)
	{
		const gchar *path = g_ptr_array_index(files, i);
		g_autofree gchar *text = NULL;
		gsize len;

		if (!g_file_get_contents(path, &text, &len, error))
			return NULL;
		seen |= strcmp(path, mod->source) == 0;
		g_checksum_update(sum, (const guchar *)path + strlen(mod->dir), -1);
		g_checksum_update(sum, (const guchar *)text, (gssize)len);
		if (strstr(text, "G_DEFINE_") != NULL || strstr(text, "g_type_register_static") != NULL)
			*out_types = TRUE;
	}
	/* one the list left out (in a linked folder, or very deep): an object
	 * kept under a hash without its source would be the wrong one the day
	 * the source changes */
	if (!seen)
	{
		g_autofree gchar *text = NULL;
		gsize len;

		if (!g_file_get_contents(mod->source, &text, &len, error))
			return NULL;
		g_checksum_update(sum, (const guchar *)text, (gssize)len);
		if (strstr(text, "G_DEFINE_") != NULL || strstr(text, "g_type_register_static") != NULL)
			*out_types = TRUE;
	}
	g_checksum_update(sum, (const guchar *)CRAFT_MOD_CFLAGS, -1);
	g_checksum_update(sum, (const guchar *)CRAFT_VERSION_STRING, -1);
	return g_strndup(g_checksum_get_string(sum), 16);
}

/*
 * compile:
 *
 * The mod's shared object, compiled into the cache unless an identical
 * one is there already.  Written beside it and moved into place, so that
 * a compile cut short never leaves half an object to load.
 */
static gchar *
compile(
	CraftModHost  *self,
	CraftMod      *mod,
	const gchar   *hash,
	GError       **error
){
	g_autofree gchar *name = g_strdup_printf("%s-%s.so", mod->id, hash);
	g_autofree gchar *out = g_build_filename(self->cache_dir, name, NULL);
	g_autofree gchar *part = NULL;
	g_autoptr(CrispyGccCompiler) gcc = NULL;

	if (g_file_test(out, G_FILE_TEST_EXISTS))
		return g_steal_pointer(&out);
	if (g_mkdir_with_parents(self->cache_dir, 0700) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create %s", self->cache_dir);
		return NULL;
	}
	gcc = crispy_gcc_compiler_new(error);
	if (gcc == NULL)
		return NULL;
	part = g_strdup_printf("%s.%08x.part", out, g_random_int());
	if (!crispy_compiler_compile_shared(CRISPY_COMPILER(gcc), mod->source, part, CRAFT_MOD_CFLAGS, error))
	{
		g_unlink(part);
		return NULL;
	}
	if (g_rename(part, out) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot write %s: %s", out, g_strerror(errno));
		g_unlink(part);
		return NULL;
	}
	return g_steal_pointer(&out);
}

/* stops a mod: its own shutdown, then whatever it left connected */
static void
stop(
	CraftModHost *self,
	CraftMod     *mod
){
	gpointer sym = NULL;

	if (mod->started && mod->module != NULL && g_module_symbol(mod->module, "craft_mod_shutdown", &sym) && sym != NULL)
		((CraftModShutdownFunc)sym)(mod);
	mod->started = FALSE;
	drop_handlers(mod);
	if (self->stopped != NULL)
		self->stopped(self, mod, self->stopped_data);
}

/* loads and starts one mod; on failure what its init had done is undone */
static gboolean
start(
	CraftModHost  *self,
	CraftMod      *mod,
	GError       **error
){
	g_autofree gchar *so = NULL;
	g_autofree gchar *hash = NULL;
	g_autoptr(GError) local = NULL;
	gpointer sym = NULL;
	gboolean ok;

	mod->running = self->side;
	mod->host = self->host;
	if (mod->source == NULL)
	{
		mod->started = TRUE;   /* data only */
		return TRUE;
	}
	hash = source_hash(mod, &mod->types, error);
	so = (hash != NULL) ? compile(self, mod, hash, error) : NULL;
	if (so == NULL)
		return FALSE;
	mod->module = g_module_open(so, G_MODULE_BIND_LAZY | G_MODULE_BIND_LOCAL);
	if (mod->module == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "%s", g_module_error());
		return FALSE;
	}
	g_module_make_resident(mod->module);
	if (!g_module_symbol(mod->module, "craft_mod_init", &sym) || sym == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "no craft_mod_init in %s", mod->source);
		return FALSE;
	}
	self->starting = mod;
	ok = ((CraftModInitFunc)sym)(mod, &local);
	self->starting = NULL;
	if (!ok)
	{
		stop(self, mod);
		if (local != NULL)
			g_propagate_error(error, g_steal_pointer(&local));
		else
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "craft_mod_init failed");
		return FALSE;
	}
	g_free(mod->running_hash);
	mod->running_hash = g_steal_pointer(&hash);
	mod->started = TRUE;
	return TRUE;
}

static void
set_problem(
	CraftMod     *mod,
	const GError *error
){
	const gchar *text = (error != NULL) ? error->message : NULL;

	/* files are named within the mod: a list has no room for whole paths,
	 * and players who may see it need not know the server's */
	if (text != NULL && mod->dir != NULL && g_str_has_prefix(text, mod->dir) && text[strlen(mod->dir)] == G_DIR_SEPARATOR)
		text += strlen(mod->dir) + 1;
	g_free(mod->problem);
	mod->problem = (text != NULL) ? plain_text(text) : NULL;
}

static gboolean
in_list(
	const gchar * const *list,
	const gchar         *id
){
	return list != NULL && g_strv_contains(list, id);
}

static gint
by_id(
	gconstpointer a,
	gconstpointer b
){
	return g_strcmp0(((const CraftMod *)a)->id, ((const CraftMod *)b)->id);
}

/**
 * craft_mod_host_set_stopped_func: (skip)
 * @self: a mod host
 * @func: (nullable): called when a mod stops
 * @user_data: passed to @func
 */
void
craft_mod_host_set_stopped_func(
	CraftModHost        *self,
	CraftModStoppedFunc  func,
	gpointer             user_data
){
	g_return_if_fail(CRAFT_IS_MOD_HOST(self));
	self->stopped = func;
	self->stopped_data = user_data;
}

/**
 * craft_mod_host_discover:
 * @self: a mod host with nothing running
 * @paths: (array zero-terminated=1): directories holding mod directories
 *   ("~" is the home directory); earlier paths win on duplicate ids
 * @disabled: (array zero-terminated=1) (nullable): ids not to load
 *
 * Finds every mod and reads its manifest, starting none.  A manifest that
 * does not read is remembered as failed, by its directory's name.  The
 * mods are in the order of their ids, whichever path each is in, so that
 * a server and its clients merge the same data in the same order.
 */
void
craft_mod_host_discover(
	CraftModHost        *self,
	const gchar * const *paths,
	const gchar * const *disabled
){
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	guint p;

	g_return_if_fail(CRAFT_IS_MOD_HOST(self));
	g_return_if_fail(self->mods->len == 0);
	g_ptr_array_set_size(self->found, 0);
	for (p = 0; paths != NULL && paths[p] != NULL; p++)
	{
		g_autofree gchar *root = (g_str_has_prefix(paths[p], "~/"))
		                         ? g_build_filename(g_get_home_dir(), paths[p] + 2, NULL) : g_strdup(paths[p]);
		g_autoptr(GDir) dir = g_dir_open(root, 0, NULL);
		g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
		const gchar *name;
		guint i;

		if (dir == NULL)
			continue;
		while ((name = g_dir_read_name(dir)) != NULL)
			if (*name != '.')
				g_ptr_array_add(names, g_strdup(name));
		g_ptr_array_sort_values(names, (GCompareFunc)g_strcmp0);
		for (i = 0; i < names->len; i++)
		{
			g_autofree gchar *mdir = g_build_filename(root, g_ptr_array_index(names, i), NULL);
			g_autofree gchar *manifest = g_build_filename(mdir, "mod.yaml", NULL);
			g_autoptr(GError) local = NULL;
			g_autoptr(CraftMod) mod = NULL;

			if (!g_file_test(manifest, G_FILE_TEST_IS_REGULAR))
				continue;
			mod = craft_mod_new_from_directory(mdir, &local);
			if (mod == NULL)
			{
				g_warning("mod %s skipped: %s", mdir, local->message);
				mod = g_object_new(CRAFT_TYPE_MOD, NULL);
				mod->dir = g_strdup(mdir);
				mod->id = g_utf8_make_valid(g_ptr_array_index(names, i), -1);
				mod->name = g_strdup(mod->id);
				mod->version = g_strdup("?");
				mod->status = CRAFT_MOD_STATUS_FAILED;
				set_problem(mod, local);
			}
			else if (g_hash_table_contains(seen, mod->id))
				continue;
			else if ((mod->side & self->side) == 0)
				mod->status = CRAFT_MOD_STATUS_OTHER_SIDE;
			else if (in_list(disabled, mod->id))
				mod->status = CRAFT_MOD_STATUS_DISABLED;
			else
				mod->status = CRAFT_MOD_STATUS_FOUND;
			if (mod->status != CRAFT_MOD_STATUS_FAILED)
				g_hash_table_add(seen, g_strdup(mod->id));
			g_ptr_array_add(self->found, g_steal_pointer(&mod));
		}
	}
	g_ptr_array_sort_values(self->found, by_id);
}

/**
 * craft_mod_host_start_found:
 * @self: a mod host that has discovered its mods
 *
 * Starts every mod found for this side and not switched off.  One that
 * does not start is skipped with a warning, and remembers why.
 *
 * Returns: how many run
 */
guint
craft_mod_host_start_found(
	CraftModHost *self
){
	guint i;

	g_return_val_if_fail(CRAFT_IS_MOD_HOST(self), 0);
	for (i = 0; i < self->found->len; i++)
	{
		CraftMod *mod = g_ptr_array_index(self->found, i);
		g_autoptr(GError) local = NULL;

		if (mod->status != CRAFT_MOD_STATUS_FOUND)
			continue;
		if (!start(self, mod, &local))
		{
			g_warning("mod %s (%s) not loaded: %s", mod->id, mod->dir, local != NULL ? local->message : "?");
			mod->status = CRAFT_MOD_STATUS_FAILED;
			set_problem(mod, local);
			continue;
		}
		mod->status = CRAFT_MOD_STATUS_RUNNING;
		g_message("loaded mod %s %s (%s side)", mod->id, mod->version,
		          self->side == CRAFT_MOD_SIDE_SERVER ? "server" : "client");
		g_ptr_array_add(self->mods, g_object_ref(mod));
	}
	return self->mods->len;
}

/**
 * craft_mod_host_load:
 * @self: a mod host
 * @paths: (array zero-terminated=1): directories holding mod directories
 *   ("~" is the home directory); earlier paths win on duplicate ids
 * @disabled: (array zero-terminated=1) (nullable): ids not to load
 * @error: return location for a #GError (only for unusable paths; a bad
 *   mod is skipped with a warning)
 *
 * Finds and starts every mod for this side: craft_mod_host_discover() and
 * craft_mod_host_start_found() in one.
 *
 * Returns: how many mods were loaded
 */
guint
craft_mod_host_load(
	CraftModHost        *self,
	const gchar * const *paths,
	const gchar * const *disabled,
	GError             **error
){
	g_return_val_if_fail(CRAFT_IS_MOD_HOST(self), 0);
	(void)error;
	craft_mod_host_discover(self, paths, disabled);
	return craft_mod_host_start_found(self);
}

/**
 * craft_mod_host_get_found:
 * @self: a mod host
 *
 * Returns: (transfer none) (element-type CraftMod): every mod found, also
 *   those switched off, failed or for the other side, by id
 */
GPtrArray *
craft_mod_host_get_found(
	CraftModHost *self
){
	g_return_val_if_fail(CRAFT_IS_MOD_HOST(self), NULL);
	return self->found;
}

/**
 * craft_mod_host_find:
 * @self: a mod host
 * @id: a mod's id
 *
 * Returns: (transfer none) (nullable): the mod, whatever its status
 */
CraftMod *
craft_mod_host_find(
	CraftModHost *self,
	const gchar  *id
){
	guint i;

	g_return_val_if_fail(CRAFT_IS_MOD_HOST(self), NULL);
	for (i = 0; i < self->found->len; i++)
		if (g_strcmp0(CRAFT_MOD(g_ptr_array_index(self->found, i))->id, id) == 0)
			return g_ptr_array_index(self->found, i);
	return NULL;
}

/**
 * craft_mod_host_get_starting:
 * @self: a mod host
 *
 * Returns: (transfer none) (nullable): the mod whose craft_mod_init is
 *   running, so that what it registers can be marked as its own
 */
CraftMod *
craft_mod_host_get_starting(
	CraftModHost *self
){
	g_return_val_if_fail(CRAFT_IS_MOD_HOST(self), NULL);
	return self->starting;
}

/**
 * craft_mod_host_set_failed:
 * @self: a mod host
 * @mod: one it found and has not started
 * @error: why it will not be
 *
 * Marks a mod as one that did not load, for a reason the host cannot see.
 */
void
craft_mod_host_set_failed(
	CraftModHost *self,
	CraftMod     *mod,
	const GError *error
){
	g_return_if_fail(CRAFT_IS_MOD_HOST(self) && CRAFT_IS_MOD(mod));
	g_return_if_fail(mod->status != CRAFT_MOD_STATUS_RUNNING);
	mod->status = CRAFT_MOD_STATUS_FAILED;
	set_problem(mod, error);
}

/**
 * craft_mod_host_prepare:
 * @self: a mod host
 * @mod: (transfer none): one of its mods
 * @error: return location for a #GError
 *
 * Compiles a mod's code as it is on disk now, into the cache, and starts
 * nothing.  gcc takes a second or two, so a server does this on a thread
 * of its own and reloads the mod between two ticks afterwards.  Any
 * thread: it reads only what never changes in @mod.
 *
 * Returns: whether it compiled (a mod without code always does)
 */
gboolean
craft_mod_host_prepare(
	CraftModHost  *self,
	CraftMod      *mod,
	GError       **error
){
	g_autoptr(CraftMod) fresh = NULL;
	g_autofree gchar *hash = NULL;
	g_autofree gchar *so = NULL;
	gboolean types;

	g_return_val_if_fail(CRAFT_IS_MOD_HOST(self) && CRAFT_IS_MOD(mod), FALSE);
	fresh = craft_mod_new_from_directory(mod->dir, error);
	if (fresh == NULL)
		return FALSE;
	if (fresh->source == NULL)
		return TRUE;
	hash = source_hash(fresh, &types, error);
	so = (hash != NULL) ? compile(self, fresh, hash, error) : NULL;
	return so != NULL;
}

/* puts @fresh where @old is in @list */
static void
swap_in(
	GPtrArray *list,
	CraftMod  *old,
	CraftMod  *fresh
){
	guint i;

	if (g_ptr_array_find(list, old, &i))
	{
		list->pdata[i] = g_object_ref(fresh);
		g_object_unref(old);
	}
}

/**
 * craft_mod_host_reload:
 * @self: a mod host
 * @id: a running mod
 * @error: return location for a #GError
 *
 * Reads the mod again from its directory and starts it in place of the
 * one running.  The new code is compiled and opened before the old one
 * stops; when the new one's craft_mod_init fails, the old one is started
 * again.  Refused: another id or side, and changed code that defines
 * GTypes (a type cannot be registered twice in one program).
 *
 * Returns: whether the new one runs; %FALSE leaves the old one running
 */
gboolean
craft_mod_host_reload(
	CraftModHost  *self,
	const gchar   *id,
	GError       **error
){
	g_autoptr(CraftMod) old = NULL;
	g_autoptr(CraftMod) fresh = NULL;
	g_autoptr(GError) local = NULL;
	CraftMod *found;

	g_return_val_if_fail(CRAFT_IS_MOD_HOST(self), FALSE);
	found = craft_mod_host_find(self, id);
	if (found == NULL || found->status != CRAFT_MOD_STATUS_RUNNING)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no mod called %s is running", id);
		return FALSE;
	}
	old = g_object_ref(found);
	/* 1. the new one, as far as it goes without stopping the old one */
	fresh = craft_mod_new_from_directory(old->dir, &local);
	if (fresh != NULL && (g_strcmp0(fresh->id, old->id) != 0 || fresh->side != old->side))
		g_set_error(&local, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "its id or side changed: that needs a restart");
	else if (fresh != NULL && fresh->source != NULL)
	{
		g_autofree gchar *hash = source_hash(fresh, &fresh->types, &local);

		if (hash != NULL && (old->types || fresh->types) && g_strcmp0(hash, old->running_hash) != 0)
			g_set_error(&local, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT,
			            "its code defines GObject types, which last until the program ends: that change needs a restart");
		else if (hash != NULL)
		{
			g_autofree gchar *so = compile(self, fresh, hash, &local);

			(void)so;
		}
	}
	/* 2. the change */
	if (local == NULL)
	{
		stop(self, old);
		if (start(self, fresh, &local))
		{
			fresh->status = CRAFT_MOD_STATUS_RUNNING;
			swap_in(self->found, old, fresh);
			swap_in(self->mods, old, fresh);
			g_message("reloaded mod %s %s", fresh->id, fresh->version);
			return TRUE;
		}
		/* 3. it would not start: the old one again (its object is still open) */
		if (old->module == NULL)
			old->started = TRUE;
		else
		{
			g_autoptr(GError) again = NULL;
			gpointer sym = NULL;

			self->starting = old;
			old->started = g_module_symbol(old->module, "craft_mod_init", &sym) && sym != NULL &&
			               ((CraftModInitFunc)sym)(old, &again);
			self->starting = NULL;
			if (!old->started)
			{
				stop(self, old);
				old->status = CRAFT_MOD_STATUS_FAILED;
				g_ptr_array_remove(self->mods, old);
				g_prefix_error(&local, "neither the new nor the old one starts: ");
			}
		}
	}
	set_problem(old, local);
	g_propagate_error(error, g_steal_pointer(&local));
	return FALSE;
}

/**
 * craft_mod_host_set_enabled:
 * @self: a mod host
 * @id: a mod
 * @enabled: whether it should run
 * @error: return location for a #GError
 *
 * Starts a mod that is off (or that failed), or stops one that runs.
 *
 * Returns: whether it is now as asked
 */
gboolean
craft_mod_host_set_enabled(
	CraftModHost  *self,
	const gchar   *id,
	gboolean       enabled,
	GError       **error
){
	CraftMod *mod;
	g_autoptr(CraftMod) fresh = NULL;
	g_autoptr(GError) local = NULL;
	guint i;

	g_return_val_if_fail(CRAFT_IS_MOD_HOST(self), FALSE);
	mod = craft_mod_host_find(self, id);
	if (mod == NULL || mod->status == CRAFT_MOD_STATUS_OTHER_SIDE)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no mod called %s is here", id);
		return FALSE;
	}
	if (enabled == (mod->status == CRAFT_MOD_STATUS_RUNNING))
		return TRUE;
	if (!enabled)
	{
		if (mod->status == CRAFT_MOD_STATUS_RUNNING)
			stop(self, mod);
		mod->status = CRAFT_MOD_STATUS_DISABLED;
		g_ptr_array_remove(self->mods, mod);
		return TRUE;
	}
	/* as it is on disk now: it may have been mended since it failed */
	fresh = craft_mod_new_from_directory(mod->dir, &local);
	if (fresh != NULL && g_strcmp0(fresh->id, mod->id) != 0)
		g_set_error(&local, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "its id changed: that needs a restart");
	if (local != NULL || (fresh->side & self->side) == 0 || !start(self, fresh, &local))
	{
		if (local == NULL)
			g_set_error(&local, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "it is for the other side now");
		mod->status = CRAFT_MOD_STATUS_FAILED;
		set_problem(mod, local);
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}
	fresh->status = CRAFT_MOD_STATUS_RUNNING;
	swap_in(self->found, mod, fresh);
	for (i = 0; i < self->mods->len; i++)
		if (g_strcmp0(CRAFT_MOD(g_ptr_array_index(self->mods, i))->id, id) > 0)
			break;
	g_ptr_array_insert(self->mods, (gint)i, g_object_ref(fresh));
	return TRUE;
}

/**
 * craft_mod_host_get_mods:
 * @self: a mod host
 *
 * Returns: (transfer none) (element-type CraftMod): the loaded mods
 */
GPtrArray *
craft_mod_host_get_mods(
	CraftModHost *self
){
	g_return_val_if_fail(CRAFT_IS_MOD_HOST(self), NULL);
	return self->mods;
}

/**
 * craft_mod_host_describe_shared:
 * @self: a mod host
 *
 * Returns: (transfer floating): the loaded `both` mods as `a(ss)` (id,
 *   version), sorted by id: what clients must match
 */
GVariant *
craft_mod_host_describe_shared(
	CraftModHost *self
){
	GVariantBuilder b;
	g_autoptr(GPtrArray) both = g_ptr_array_new();
	guint i;

	g_return_val_if_fail(CRAFT_IS_MOD_HOST(self), NULL);
	for (i = 0; i < self->mods->len; i++)
		if (CRAFT_MOD(g_ptr_array_index(self->mods, i))->side == CRAFT_MOD_SIDE_BOTH)
			g_ptr_array_add(both, g_ptr_array_index(self->mods, i));
	g_variant_builder_init(&b, G_VARIANT_TYPE("a(ss)"));
	for (i = 0; i < both->len; i++)
	{
		CraftMod *m = g_ptr_array_index(both, i);

		g_variant_builder_add(&b, "(ss)", m->id, m->version);
	}
	return g_variant_builder_end(&b);
}

/**
 * craft_mod_host_check_shared:
 * @self: a client's mod host
 * @server_mods: `a(ss)` the server announced
 *
 * Returns: (transfer full) (nullable): why the client's `both` mods do
 *   not match the server's, or %NULL when they do
 */
gchar *
craft_mod_host_check_shared(
	CraftModHost *self,
	GVariant     *server_mods
){
	g_autoptr(GHashTable) mine = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GHashTable) idle = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GString) problems = g_string_new(NULL);
	GVariantIter iter;
	const gchar *id;
	const gchar *version;
	guint i;

	g_return_val_if_fail(CRAFT_IS_MOD_HOST(self), NULL);
	for (i = 0; i < self->mods->len; i++)
	{
		CraftMod *m = g_ptr_array_index(self->mods, i);

		if (m->side == CRAFT_MOD_SIDE_BOTH)
		{
			g_hash_table_insert(mine, m->id, m->version);
			/* data the server does not have is data this client does not use */
			if (m->source == NULL)
				g_hash_table_add(idle, m->id);
		}
	}
	g_variant_iter_init(&iter, server_mods);
	while (g_variant_iter_next(&iter, "(&s&s)", &id, &version))
	{
		const gchar *have = g_hash_table_lookup(mine, id);

		if (have == NULL)
			g_string_append_printf(problems, "%smissing %s %s", problems->len > 0 ? ", " : "", id, version);
		else if (g_strcmp0(have, version) != 0)
			g_string_append_printf(problems, "%s%s %s (server has %s)", problems->len > 0 ? ", " : "", id, have, version);
		g_hash_table_remove(mine, id);
	}
	{
		GHashTableIter it;
		gpointer k;

		g_hash_table_iter_init(&it, mine);
		while (g_hash_table_iter_next(&it, &k, NULL))
			if (!g_hash_table_contains(idle, k))
				g_string_append_printf(problems, "%s%s is not on the server", problems->len > 0 ? ", " : "", (const gchar *)k);
	}
	return problems->len > 0 ? g_strdup(problems->str) : NULL;
}

/**
 * craft_mod_host_unload:
 * @self: a mod host
 *
 * Calls every started code mod's `craft_mod_shutdown` (last loaded
 * first).  The code stays mapped.
 */
void
craft_mod_host_unload(
	CraftModHost *self
){
	guint i;

	g_return_if_fail(CRAFT_IS_MOD_HOST(self));
	for (i = self->mods->len; i > 0; i--)
	{
		CraftMod *m = g_ptr_array_index(self->mods, i - 1);

		stop(self, m);
		m->status = CRAFT_MOD_STATUS_FOUND;
	}
	g_ptr_array_set_size(self->mods, 0);
}
