/* craft-world-upgrade.c - bringing old worlds up to the current save format
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every world records the save format it was written in (`format` in
 * level.yaml; worlds from before the key existed are format 1).  When a
 * server or editor opens a world of an older format:
 *
 *   1. it checks that a step exists for every version between the world's
 *      and the current one, so it never starts what it cannot finish;
 *   2. it backs the whole world up as a .tar.zst archive;
 *   3. it runs the steps in order, 1 → 2 → 3 ..., recording the new
 *      format in level.yaml after each, so the steps a world went through
 *      are the steps every world goes through;
 *   4. if a step fails, it restores the backup and reports both.
 *
 * A world from a newer format than this build knows is refused untouched.
 * Each step only has to know two adjacent formats, which keeps old worlds
 * loadable forever at the cost of one small converter per change.
 */

#include "librecraft.h"

#include <string.h>

typedef struct
{
	guint                  from;
	gchar                 *description;
	CraftWorldUpgradeFunc  func;
	gpointer               user_data;
	GDestroyNotify         destroy;
} Step;

struct _CraftWorldUpgrader
{
	GObject    parent_instance;

	guint      base_version;  /* the oldest format any step starts from */
	GPtrArray *steps;         /* (element-type Step) owned */
	gchar     *backup_dir;    /* (nullable) */
};

G_DEFINE_FINAL_TYPE(CraftWorldUpgrader, craft_world_upgrader, G_TYPE_OBJECT)

enum
{
	SIGNAL_STEP,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
step_free(
	gpointer data
){
	Step *s = data;

	if (s->destroy != NULL)
		s->destroy(s->user_data);
	g_free(s->description);
	g_free(s);
}

static void
craft_world_upgrader_finalize(
	GObject *object
){
	CraftWorldUpgrader *self = CRAFT_WORLD_UPGRADER(object);

	g_ptr_array_unref(self->steps);
	g_free(self->backup_dir);
	G_OBJECT_CLASS(craft_world_upgrader_parent_class)->finalize(object);
}

static void
craft_world_upgrader_class_init(
	CraftWorldUpgraderClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_world_upgrader_finalize;

	/**
	 * CraftWorldUpgrader::step:
	 * @self: the upgrader
	 * @from: the format the step reads
	 * @to: the format it writes
	 * @description: what the step does
	 *
	 * Emitted before each step runs, for progress reports.
	 */
	signals[SIGNAL_STEP] =
		g_signal_new("step", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 3, G_TYPE_UINT, G_TYPE_UINT, G_TYPE_STRING);
}

static void
craft_world_upgrader_init(
	CraftWorldUpgrader *self
){
	self->steps = g_ptr_array_new_with_free_func(step_free);
	self->base_version = 1;
}

/**
 * craft_world_upgrader_new:
 * @base_version: the oldest format it accepts (1 for real worlds)
 *
 * An upgrader with no steps: tests and tools add their own.
 *
 * Returns: (transfer full): the upgrader
 */
CraftWorldUpgrader *
craft_world_upgrader_new(
	guint base_version
){
	CraftWorldUpgrader *self = g_object_new(CRAFT_TYPE_WORLD_UPGRADER, NULL);

	self->base_version = MAX(base_version, 1);
	return self;
}

/**
 * craft_world_upgrader_new_default:
 *
 * The upgrader servers and editors use: every built-in step, from
 * format 1 to %CRAFT_WORLD_FORMAT_VERSION.
 *
 * Returns: (transfer full): the upgrader
 */
CraftWorldUpgrader *
craft_world_upgrader_new_default(void)
{
	CraftWorldUpgrader *self = craft_world_upgrader_new(1);

	craft_world_upgrade_add_default_steps(self);
	return self;
}

/**
 * craft_world_upgrader_add_step:
 * @self: an upgrader
 * @from_version: the format the step converts from (to @from_version + 1)
 * @description: a short human description
 * @func: (scope notified): the converter
 * @user_data: data for @func
 * @destroy: (nullable): frees @user_data
 *
 * Adds (or replaces) the step out of @from_version.
 */
void
craft_world_upgrader_add_step(
	CraftWorldUpgrader    *self,
	guint                  from_version,
	const gchar           *description,
	CraftWorldUpgradeFunc  func,
	gpointer               user_data,
	GDestroyNotify         destroy
){
	Step *s;
	guint i;

	g_return_if_fail(CRAFT_IS_WORLD_UPGRADER(self));
	g_return_if_fail(func != NULL);
	g_return_if_fail(from_version >= 1);

	for (i = 0; i < self->steps->len; i++)
	{
		if (((Step *)g_ptr_array_index(self->steps, i))->from == from_version)
		{
			g_ptr_array_remove_index(self->steps, i);
			break;
		}
	}
	s = g_new0(Step, 1);
	s->from = from_version;
	s->description = g_strdup(description != NULL ? description : "");
	s->func = func;
	s->user_data = user_data;
	s->destroy = destroy;
	g_ptr_array_add(self->steps, s);
}

static Step *
find_step(
	CraftWorldUpgrader *self,
	guint               from
){
	guint i;

	for (i = 0; i < self->steps->len; i++)
	{
		Step *s = g_ptr_array_index(self->steps, i);

		if (s->from == from)
			return s;
	}
	return NULL;
}

/**
 * craft_world_upgrader_get_target_version:
 * @self: an upgrader
 *
 * Returns: the newest format its steps reach
 */
guint
craft_world_upgrader_get_target_version(
	CraftWorldUpgrader *self
){
	guint target;
	guint i;

	g_return_val_if_fail(CRAFT_IS_WORLD_UPGRADER(self), 0);
	target = self->base_version;
	for (i = 0; i < self->steps->len; i++)
		target = MAX(target, ((Step *)g_ptr_array_index(self->steps, i))->from + 1);
	return target;
}

/**
 * craft_world_upgrader_set_backup_dir:
 * @self: an upgrader
 * @dir: (nullable): where backups go; %NULL for the default beside the world
 */
void
craft_world_upgrader_set_backup_dir(
	CraftWorldUpgrader *self,
	const gchar        *dir
){
	g_return_if_fail(CRAFT_IS_WORLD_UPGRADER(self));
	g_free(self->backup_dir);
	self->backup_dir = (dir != NULL && *dir != '\0') ? g_strdup(dir) : NULL;
}

/* ── level.yaml's format key ─────────────────────────────────────────── */

/**
 * craft_world_read_format_version:
 * @world_dir: a world directory
 * @error: return location for a #GError
 *
 * Returns: the world's format: the `format` key of level.yaml, 1 when
 *   the key is missing (librecraft 0.1.0), or 0 on error
 */
guint
craft_world_read_format_version(
	const gchar  *world_dir,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(world_dir, "level.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *m;
	gint64 v;

	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: %s", path, local->message);
		return 0;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: not a mapping", path);
		return 0;
	}
	m = yaml_node_get_mapping(root);
	if (!yaml_mapping_has_member(m, "format"))
		return 1;
	v = yaml_mapping_get_int_member(m, "format");
	if (v < 1 || v > G_MAXINT)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: bad format %" G_GINT64_FORMAT, path, v);
		return 0;
	}
	return (guint)v;
}

/**
 * craft_world_upgrade_edit_yaml:
 * @path: a YAML file of the world
 * @edit: (scope call): changes the document's top-level mapping
 * @user_data: data for @edit
 * @error: return location for a #GError
 *
 * Loads @path with its comments, lets @edit change it, and writes it
 * back atomically with the comments kept: the tool upgrade steps use for
 * level.yaml and the player files.
 *
 * Returns: %TRUE on success
 */
gboolean
craft_world_upgrade_edit_yaml(
	const gchar         *path,
	CraftWorldYamlEdit   edit,
	gpointer             user_data,
	GError             **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(YamlGenerator) gen = yaml_generator_new();
	g_autoptr(GError) local = NULL;
	g_autofree gchar *text = NULL;
	YamlNode *root;
	gsize len;

	yaml_parser_set_capture_comments(parser, TRUE);
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: not a mapping", path);
		return FALSE;
	}
	if (!edit(yaml_node_get_mapping(root), user_data, error))
	{
		g_prefix_error(error, "%s: ", path);
		return FALSE;
	}
	yaml_generator_set_emit_comments(gen, TRUE);
	yaml_generator_set_root(gen, root);
	text = yaml_generator_to_data(gen, &len, &local);
	if (text == NULL || !g_file_set_contents_full(path, text, (gssize)len, G_FILE_SET_CONTENTS_CONSISTENT, 0644, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", path, local != NULL ? local->message : "?");
		return FALSE;
	}
	return TRUE;
}

static gboolean
set_format(
	YamlMapping  *root,
	gpointer      user_data,
	GError      **error
){
	(void)error;
	yaml_mapping_set_int_member(root, "format", GPOINTER_TO_UINT(user_data));
	return TRUE;
}

/**
 * craft_world_write_format_version:
 * @world_dir: a world directory
 * @version: the format it now has
 * @error: return location for a #GError
 *
 * Returns: %TRUE when level.yaml records @version
 */
gboolean
craft_world_write_format_version(
	const gchar  *world_dir,
	guint         version,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(world_dir, "level.yaml", NULL);

	return craft_world_upgrade_edit_yaml(path, set_format, GUINT_TO_POINTER(version), error);
}

/* ── running the chain ───────────────────────────────────────────────── */

/**
 * craft_world_upgrader_upgrade:
 * @self: an upgrader
 * @world_dir: a world nobody else holds (take the world lock first)
 * @out_backup: (out) (optional) (nullable) (transfer full): the backup made,
 *   or %NULL when the world was already current
 * @error: return location for a #GError
 *
 * Brings @world_dir to craft_world_upgrader_get_target_version(): backs it
 * up, then runs every step from the world's format on.  Fails with
 * %CRAFT_ERROR_VERSION_MISMATCH for a world newer than the upgrader knows
 * or older than its oldest step, before touching anything.  When a step
 * fails, the world is restored from the backup.
 *
 * Returns: %TRUE when the world is at the target format
 */
gboolean
craft_world_upgrader_upgrade(
	CraftWorldUpgrader  *self,
	const gchar         *world_dir,
	gchar              **out_backup,
	GError             **error
){
	g_autofree gchar *backup = NULL;
	guint version;
	guint target;
	guint v;

	g_return_val_if_fail(CRAFT_IS_WORLD_UPGRADER(self), FALSE);
	g_return_val_if_fail(world_dir != NULL, FALSE);

	if (out_backup != NULL)
		*out_backup = NULL;
	version = craft_world_read_format_version(world_dir, error);
	if (version == 0)
		return FALSE;
	target = craft_world_upgrader_get_target_version(self);
	if (version == target)
		return TRUE;
	if (version > target)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_VERSION_MISMATCH,
		            "%s was saved by a newer librecraft (world format %u; this one reads up to %u)",
		            world_dir, version, target);
		return FALSE;
	}

	/* 1. every step must exist before anything changes */
	for (v = version; v < target; v++)
	{
		if (find_step(self, v) == NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_VERSION_MISMATCH,
			            "%s is world format %u and no converter from format %u exists", world_dir, version, v);
			return FALSE;
		}
	}

	/* 2. a full backup first */
	{
		g_autofree gchar *label = g_strdup_printf("v%u", version);

		backup = craft_world_backup_create(world_dir, self->backup_dir, label, error);
		if (backup == NULL)
		{
			g_prefix_error(error, "not upgrading %s, the backup failed: ", world_dir);
			return FALSE;
		}
	}
	g_message("upgrading %s from world format %u to %u (backup: %s)", world_dir, version, target, backup);

	/* 3. each step, recording progress after it */
	for (v = version; v < target; v++)
	{
		Step *s = find_step(self, v);
		CraftWorldUpgradeContext ctx;
		g_autoptr(GError) step_error = NULL;

		/* checked above; kept so the compiler can see it too */
		if (s == NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_VERSION_MISMATCH, "no converter from format %u", v);
			return FALSE;
		}
		ctx.world_dir = world_dir;
		ctx.from_version = v;
		ctx.to_version = v + 1;
		g_signal_emit(self, signals[SIGNAL_STEP], 0, v, v + 1, s->description);
		g_message("  format %u -> %u: %s", v, v + 1, s->description);
		if (!s->func(&ctx, s->user_data, &step_error) ||
		    !craft_world_write_format_version(world_dir, v + 1, step_error == NULL ? &step_error : NULL))
		{
			g_autoptr(GError) restore_error = NULL;

			/* 4. put the world back as it was */
			if (craft_world_backup_restore(backup, world_dir, &restore_error))
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD,
				            "upgrading %s from format %u to %u failed (%s); the world was restored from %s",
				            world_dir, v, v + 1, step_error != NULL ? step_error->message : "?", backup);
			else
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD,
				            "upgrading %s from format %u to %u failed (%s) and restoring %s failed too (%s)",
				            world_dir, v, v + 1, step_error != NULL ? step_error->message : "?", backup,
				            restore_error->message);
			return FALSE;
		}
	}
	if (out_backup != NULL)
		*out_backup = g_steal_pointer(&backup);
	return TRUE;
}
