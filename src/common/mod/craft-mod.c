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
};

G_DEFINE_FINAL_TYPE(CraftMod, craft_mod, G_TYPE_OBJECT)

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
	(void)self;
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

/* ── the host ────────────────────────────────────────────────────────── */

struct _CraftModHost
{
	GObject       parent_instance;

	CraftModSide  side;
	GObject      *host;       /* (unowned) */
	gchar        *cache_dir;
	GPtrArray    *mods;       /* (element-type CraftMod) loaded, in order */
};

G_DEFINE_FINAL_TYPE(CraftModHost, craft_mod_host, G_TYPE_OBJECT)

static void
craft_mod_host_finalize(
	GObject *object
){
	CraftModHost *self = CRAFT_MOD_HOST(object);

	craft_mod_host_unload(self);
	g_ptr_array_unref(self->mods);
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

	g_return_val_if_fail(side == CRAFT_MOD_SIDE_SERVER || side == CRAFT_MOD_SIDE_CLIENT, NULL);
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
 * read_manifest:
 *
 * A mod from its directory's mod.yaml, or %NULL with @error set (the mod
 * is skipped and the reason logged).
 */
static CraftMod *
read_manifest(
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
	mod->name = g_strdup(yaml_mapping_has_member(m, "name") ? yaml_mapping_get_string_member(m, "name") : mod->id);
	mod->version = g_strdup(yaml_mapping_has_member(m, "version") ? yaml_mapping_get_string_member(m, "version") : "0");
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
		mod->source = g_build_filename(dir, source, NULL);
	}
	return g_steal_pointer(&mod);
}

/*
 * compile:
 *
 * The mod's shared object, compiled into the cache unless an identical
 * one (same source, flags and game version) is there already.
 */
static gchar *
compile(
	CraftModHost  *self,
	CraftMod      *mod,
	GError       **error
){
	g_autofree gchar *text = NULL;
	g_autofree gchar *hash = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *out = NULL;
	g_autoptr(GChecksum) sum = NULL;
	g_autoptr(CrispyGccCompiler) gcc = NULL;
	gsize len;

	if (!g_file_get_contents(mod->source, &text, &len, error))
		return NULL;
	sum = g_checksum_new(G_CHECKSUM_SHA256);
	g_checksum_update(sum, (const guchar *)text, (gssize)len);
	g_checksum_update(sum, (const guchar *)CRAFT_MOD_CFLAGS, -1);
	g_checksum_update(sum, (const guchar *)CRAFT_VERSION_STRING, -1);
	hash = g_strndup(g_checksum_get_string(sum), 16);
	name = g_strdup_printf("%s-%s.so", mod->id, hash);
	out = g_build_filename(self->cache_dir, name, NULL);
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
	if (!crispy_compiler_compile_shared(CRISPY_COMPILER(gcc), mod->source, out, CRAFT_MOD_CFLAGS, error))
		return NULL;
	return g_steal_pointer(&out);
}

/* loads and starts one mod; on failure it is skipped (logged by the caller) */
static gboolean
start(
	CraftModHost  *self,
	CraftMod      *mod,
	GError       **error
){
	g_autofree gchar *so = NULL;
	gpointer sym = NULL;

	mod->running = self->side;
	mod->host = self->host;
	if (mod->source == NULL)
	{
		mod->started = TRUE;   /* data only */
		return TRUE;
	}
	so = compile(self, mod, error);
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
	if (!((CraftModInitFunc)sym)(mod, error))
	{
		if (error != NULL && *error == NULL)
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "craft_mod_init failed");
		return FALSE;
	}
	mod->started = TRUE;
	return TRUE;
}

static gboolean
in_list(
	const gchar * const *list,
	const gchar         *id
){
	return list != NULL && g_strv_contains(list, id);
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
 * Loads every mod for this side.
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
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	guint loaded = 0;
	guint p;

	g_return_val_if_fail(CRAFT_IS_MOD_HOST(self), 0);
	(void)error;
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
			mod = read_manifest(mdir, &local);
			if (mod == NULL)
			{
				g_warning("mod %s skipped: %s", mdir, local->message);
				continue;
			}
			if ((mod->side & self->side) == 0 || in_list(disabled, mod->id) || g_hash_table_contains(seen, mod->id))
				continue;
			g_hash_table_add(seen, g_strdup(mod->id));
			if (!start(self, mod, &local))
			{
				g_warning("mod %s (%s) not loaded: %s", mod->id, mdir, local != NULL ? local->message : "?");
				continue;
			}
			g_message("loaded mod %s %s (%s side)", mod->id, mod->version,
			          self->side == CRAFT_MOD_SIDE_SERVER ? "server" : "client");
			g_ptr_array_add(self->mods, g_steal_pointer(&mod));
			loaded++;
		}
	}
	return loaded;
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
			g_hash_table_insert(mine, m->id, m->version);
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
		gpointer sym = NULL;

		if (m->started && m->module != NULL && g_module_symbol(m->module, "craft_mod_shutdown", &sym) && sym != NULL)
			((CraftModShutdownFunc)sym)(m);
		m->started = FALSE;
	}
	g_ptr_array_set_size(self->mods, 0);
}
