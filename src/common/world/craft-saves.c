/* craft-saves.c - the single-player worlds in a saves directory
 *
 * The title menu's world list: what each save is (read from its
 * level.yaml, never changed by reading), and the few things a player does
 * to a save from the menu: rename it, back it up, delete it.  A world in
 * use (its session.lock held by a server or an editor) is refused for
 * every change.  Deleting always writes a .tar.zst backup first, so a
 * deleted world can be brought back (see craft_world_backup_restore()).
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "librecraft.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <glib/gstdio.h>
#include <yaml-glib.h>

/* folders a world may not be called: the backups live in the first */
static const gchar *const reserved_folders[] = { "backups", ".", "..", NULL };

/* ── the boxed value ─────────────────────────────────────────────────── */

/**
 * craft_world_summary_copy:
 * @summary: a #CraftWorldSummary
 *
 * Returns: (transfer full): a deep copy
 */
CraftWorldSummary *
craft_world_summary_copy(
	const CraftWorldSummary *summary
){
	CraftWorldSummary *copy;

	g_return_val_if_fail(summary != NULL, NULL);

	copy = g_new(CraftWorldSummary, 1);
	*copy = *summary;
	copy->folder = g_strdup(summary->folder);
	copy->path = g_strdup(summary->path);
	copy->name = g_strdup(summary->name);
	copy->generator = g_strdup(summary->generator);
	copy->mode = g_strdup(summary->mode);
	copy->problem = g_strdup(summary->problem);
	return copy;
}

/**
 * craft_world_summary_free:
 * @summary: (nullable): a #CraftWorldSummary
 */
void
craft_world_summary_free(
	CraftWorldSummary *summary
){
	if (summary == NULL)
		return;
	g_free(summary->folder);
	g_free(summary->path);
	g_free(summary->name);
	g_free(summary->generator);
	g_free(summary->mode);
	g_free(summary->problem);
	g_free(summary);
}

G_DEFINE_BOXED_TYPE(CraftWorldSummary, craft_world_summary, craft_world_summary_copy, craft_world_summary_free)

/* ── reading ─────────────────────────────────────────────────────────── */

/**
 * craft_saves_resolve_dir:
 * @configured: (nullable): client.integrated_server.saves_directory
 *
 * Returns: (transfer full): @configured, or `saves` in the user data
 *   directory when it is empty
 */
gchar *
craft_saves_resolve_dir(
	const gchar *configured
){
	g_autofree gchar *base = NULL;

	if (configured != NULL && *configured != '\0')
		return g_strdup(configured);
	base = craft_get_user_data_dir();
	return g_build_filename(base, "saves", NULL);
}

/*
 * walk_size:
 *
 * Adds the bytes under @path to *@size and the newest modification time
 * of a file under it to *@newest.  Symbolic links are not followed: a
 * world never holds any, and following one could count (or loop over)
 * files outside it.
 */
static void
walk_size(
	const gchar *path,
	guint64     *size,
	gint64      *newest,
	guint        depth
){
	GStatBuf st;
	g_autoptr(GDir) dir = NULL;
	const gchar *entry;

	if (depth > 8 || g_lstat(path, &st) != 0)
		return;
	if (S_ISLNK(st.st_mode))
		return;
	if (!S_ISDIR(st.st_mode))
	{
		*size += (guint64)st.st_size;
		/* the lock file is touched by merely opening the world */
		if ((gint64)st.st_mtime > *newest && !g_str_has_suffix(path, "session.lock"))
			*newest = (gint64)st.st_mtime;
		return;
	}
	dir = g_dir_open(path, 0, NULL);
	if (dir == NULL)
		return;
	while ((entry = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *child = g_build_filename(path, entry, NULL);

		walk_size(child, size, newest, depth + 1);
	}
}

/*
 * world_is_locked:
 *
 * Whether a server or an editor holds the world now.  Taking the lock
 * and letting it go at once is the only reliable test (flock).
 */
static gboolean
world_is_locked(
	const gchar *world_dir
){
	g_autoptr(GError) error = NULL;
	gint fd = craft_world_lock_acquire(world_dir, &error);

	if (fd < 0)
		return g_error_matches(error, CRAFT_ERROR, CRAFT_ERROR_WORLD);
	craft_world_lock_release(fd);
	return FALSE;
}

/**
 * craft_saves_folder_is_valid:
 * @folder: a folder name
 *
 * Returns: %TRUE when @folder can name a world: one path component, not
 *   hidden, not the backups folder
 */
gboolean
craft_saves_folder_is_valid(
	const gchar *folder
){
	guint i;

	if (folder == NULL || *folder == '\0' || *folder == '.' || strchr(folder, '/') != NULL ||
	    strchr(folder, '\\') != NULL || strlen(folder) > 64)
		return FALSE;
	for (i = 0; reserved_folders[i] != NULL; i++)
		if (g_ascii_strcasecmp(folder, reserved_folders[i]) == 0)
			return FALSE;
	return g_utf8_validate(folder, -1, NULL);
}

/**
 * craft_saves_describe:
 * @saves_dir: the saves directory
 * @folder: a world's folder in it
 * @error: return location for a #GError
 *
 * Reads one world without changing it.  A folder with a level.yaml that
 * does not load still gives a summary (with @problem set), so the menu
 * can show it and offer to delete it.
 *
 * Returns: (transfer full) (nullable): the summary, or %NULL when
 *   @folder is not a world (no level.yaml)
 */
CraftWorldSummary *
craft_saves_describe(
	const gchar  *saves_dir,
	const gchar  *folder,
	GError      **error
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *level_path = NULL;
	g_autoptr(GError) local = NULL;
	CraftLevelInfo *info;
	CraftWorldSummary *s;

	g_return_val_if_fail(saves_dir != NULL, NULL);
	g_return_val_if_fail(folder != NULL, NULL);

	if (!craft_saves_folder_is_valid(folder))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "\"%s\" is not a world folder", folder);
		return NULL;
	}
	path = g_build_filename(saves_dir, folder, NULL);
	level_path = g_build_filename(path, "level.yaml", NULL);
	if (!g_file_test(level_path, G_FILE_TEST_IS_REGULAR))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s is not a world (no level.yaml)", path);
		return NULL;
	}

	s = g_new0(CraftWorldSummary, 1);
	s->folder = g_strdup(folder);
	s->path = g_strdup(path);
	walk_size(path, &s->size, &s->last_played, 0);
	s->locked = world_is_locked(path);
	s->format = craft_world_read_format_version(path, &local);
	g_clear_error(&local);

	/* the format tells whether this build can open it at all */
	if (s->format == 0)
		s->problem = g_strdup("its level.yaml does not load");
	else if (s->format > CRAFT_WORLD_FORMAT_VERSION)
		s->problem = g_strdup_printf("made by a newer librecraft (format %u, this one reads up to %u)", s->format,
		                             (guint)CRAFT_WORLD_FORMAT_VERSION);

	info = craft_level_info_load(level_path, &local);
	if (info == NULL)
	{
		if (s->problem == NULL)
			s->problem = g_strdup(local->message);
		s->name = g_strdup(folder);
		s->generator = g_strdup("?");
		s->mode = g_strdup("?");
		return s;
	}
	s->name = g_strdup(info->name != NULL && *info->name != '\0' ? info->name : folder);
	s->seed = info->seed;
	s->generator = g_strdup(info->generator != NULL ? info->generator : "classic");
	s->mode = g_strdup(info->mode != NULL ? info->mode : "survival");
	s->game_mode = info->game_mode;
	s->difficulty = info->difficulty;
	s->hardcore = info->hardcore;
	craft_level_info_free(info);
	return s;
}

/* newest first; then by name, so equal times keep a stable order */
static gint
compare_summaries(
	gconstpointer a,
	gconstpointer b
){
	const CraftWorldSummary *x = *(const CraftWorldSummary * const *)a;
	const CraftWorldSummary *y = *(const CraftWorldSummary * const *)b;

	if (x->last_played != y->last_played)
		return x->last_played > y->last_played ? -1 : 1;
	return g_utf8_collate(x->name, y->name);
}

/**
 * craft_saves_list:
 * @saves_dir: the saves directory
 * @error: return location for a #GError
 *
 * Every world in @saves_dir, the last played first.  A saves directory
 * that does not exist yet holds no worlds (not an error).
 *
 * Returns: (transfer full) (element-type CraftWorldSummary): the worlds,
 *   or %NULL when the directory cannot be read
 */
GPtrArray *
craft_saves_list(
	const gchar  *saves_dir,
	GError      **error
){
	g_autoptr(GPtrArray) worlds = NULL;
	g_autoptr(GDir) dir = NULL;
	g_autoptr(GError) local = NULL;
	const gchar *entry;

	g_return_val_if_fail(saves_dir != NULL, NULL);

	worlds = g_ptr_array_new_with_free_func((GDestroyNotify)craft_world_summary_free);
	if (!g_file_test(saves_dir, G_FILE_TEST_EXISTS))
		return g_steal_pointer(&worlds);
	dir = g_dir_open(saves_dir, 0, &local);
	if (dir == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", saves_dir, local->message);
		return NULL;
	}
	while ((entry = g_dir_read_name(dir)) != NULL)
	{
		CraftWorldSummary *s;

		/* anything without a level.yaml (backups, stray files) is skipped */
		if (!craft_saves_folder_is_valid(entry))
			continue;
		s = craft_saves_describe(saves_dir, entry, NULL);
		if (s != NULL)
			g_ptr_array_add(worlds, s);
	}
	g_ptr_array_sort(worlds, compare_summaries);
	return g_steal_pointer(&worlds);
}

/**
 * craft_saves_folder_for_name:
 * @saves_dir: the saves directory
 * @name: the name a player typed for a new world
 *
 * A folder for a new world called @name: its letters, digits, `-` and
 * `_` (spaces become `_`, anything else is dropped), at most 32
 * characters, `world` when nothing is left, and `_2`, `_3`... when the
 * folder is taken.
 *
 * Returns: (transfer full): a free folder name
 */
gchar *
craft_saves_folder_for_name(
	const gchar *saves_dir,
	const gchar *name
){
	g_autoptr(GString) base = g_string_new(NULL);
	const gchar *p;
	guint n;

	g_return_val_if_fail(saves_dir != NULL, NULL);

	for (p = name != NULL ? name : ""; *p != '\0' && base->len < 32; p++)
	{
		if (g_ascii_isalnum(*p) || *p == '-' || *p == '_')
			g_string_append_c(base, *p);
		else if (*p == ' ' && base->len > 0 && base->str[base->len - 1] != '_')
			g_string_append_c(base, '_');
	}
	while (base->len > 0 && base->str[base->len - 1] == '_')
		g_string_truncate(base, base->len - 1);
	if (base->len == 0 || !craft_saves_folder_is_valid(base->str))
		g_string_assign(base, "world");

	for (n = 1; n < 10000; n++)
	{
		g_autofree gchar *folder = n == 1 ? g_strdup(base->str) : g_strdup_printf("%s_%u", base->str, n);
		g_autofree gchar *path = g_build_filename(saves_dir, folder, NULL);

		if (!g_file_test(path, G_FILE_TEST_EXISTS))
			return g_steal_pointer(&folder);
	}
	/* ten thousand worlds of one name: fall back to a unique stamp */
	return g_strdup_printf("%s_%" G_GINT64_FORMAT, base->str, g_get_real_time());
}

/* ── changing ────────────────────────────────────────────────────────── */

/*
 * open_unlocked:
 *
 * The world's path, with its lock taken (released by the caller), or
 * %NULL when it is not a world or is in use.
 */
static gchar *
open_unlocked(
	const gchar  *saves_dir,
	const gchar  *folder,
	gint         *lock_fd,
	GError      **error
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *level_path = NULL;

	*lock_fd = -1;
	if (!craft_saves_folder_is_valid(folder))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "\"%s\" is not a world folder", folder);
		return NULL;
	}
	path = g_build_filename(saves_dir, folder, NULL);
	level_path = g_build_filename(path, "level.yaml", NULL);
	if (!g_file_test(level_path, G_FILE_TEST_IS_REGULAR))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s is not a world (no level.yaml)", path);
		return NULL;
	}
	*lock_fd = craft_world_lock_acquire(path, error);
	if (*lock_fd < 0)
		return NULL;
	return g_steal_pointer(&path);
}

static gboolean
set_name(
	YamlMapping  *root,
	gpointer      user_data,
	GError      **error
){
	(void)error;
	yaml_mapping_set_string_member(root, "name", (const gchar *)user_data);
	return TRUE;
}

/**
 * craft_saves_rename:
 * @saves_dir: the saves directory
 * @folder: the world's folder
 * @name: its new name (1 to 64 characters, one line)
 * @error: return location for a #GError
 *
 * Changes the name the world is shown by; the folder stays.  Only the
 * `name` key of level.yaml changes (comments and the format are kept),
 * so an old world renamed is still upgraded when it is next played.
 *
 * Returns: %TRUE on success
 */
gboolean
craft_saves_rename(
	const gchar  *saves_dir,
	const gchar  *folder,
	const gchar  *name,
	GError      **error
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *level_path = NULL;
	g_autofree gchar *clean = NULL;
	gboolean ok;
	gint fd;

	g_return_val_if_fail(saves_dir != NULL, FALSE);
	g_return_val_if_fail(folder != NULL, FALSE);

	clean = name != NULL ? g_strstrip(g_strdup(name)) : g_strdup("");
	if (*clean == '\0' || g_utf8_strlen(clean, -1) > 64 || !g_utf8_validate(clean, -1, NULL) ||
	    strpbrk(clean, "\n\r") != NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "a world name is 1 to 64 characters on one line");
		return FALSE;
	}
	path = open_unlocked(saves_dir, folder, &fd, error);
	if (path == NULL)
		return FALSE;
	level_path = g_build_filename(path, "level.yaml", NULL);
	ok = craft_world_upgrade_edit_yaml(level_path, set_name, clean, error);
	craft_world_lock_release(fd);
	return ok;
}

/**
 * craft_saves_backup:
 * @saves_dir: the saves directory
 * @folder: the world's folder
 * @error: return location for a #GError
 *
 * Archives the world into the `backups` folder of @saves_dir.
 *
 * Returns: (transfer full) (nullable): the archive's path
 */
gchar *
craft_saves_backup(
	const gchar  *saves_dir,
	const gchar  *folder,
	GError      **error
){
	g_autofree gchar *path = NULL;
	gchar *archive;
	gint fd;

	g_return_val_if_fail(saves_dir != NULL, NULL);
	g_return_val_if_fail(folder != NULL, NULL);

	path = open_unlocked(saves_dir, folder, &fd, error);
	if (path == NULL)
		return NULL;
	archive = craft_world_backup_create(path, NULL, "manual", error);
	craft_world_lock_release(fd);
	return archive;
}

/*
 * remove_tree:
 *
 * Deletes @path and everything under it.  Links are removed, never
 * followed, so nothing outside the world is touched.
 */
static gboolean
remove_tree(
	const gchar  *path,
	GError      **error
){
	GStatBuf st;

	if (g_lstat(path, &st) != 0)
		return TRUE;
	if (S_ISDIR(st.st_mode))
	{
		g_autoptr(GDir) dir = NULL;
		g_autoptr(GError) local = NULL;
		const gchar *entry;

		dir = g_dir_open(path, 0, &local);
		if (dir == NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", path, local->message);
			return FALSE;
		}
		while ((entry = g_dir_read_name(dir)) != NULL)
		{
			g_autofree gchar *child = g_build_filename(path, entry, NULL);

			if (!remove_tree(child, error))
				return FALSE;
		}
		if (g_rmdir(path) != 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", path, g_strerror(errno));
			return FALSE;
		}
		return TRUE;
	}
	if (g_unlink(path) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", path, g_strerror(errno));
		return FALSE;
	}
	return TRUE;
}

/**
 * craft_saves_delete:
 * @saves_dir: the saves directory
 * @folder: the world's folder
 * @backup: (out) (optional) (transfer full): the backup it leaves
 * @error: return location for a #GError
 *
 * Archives the world into the `backups` folder, then removes it.  When
 * the backup cannot be written nothing is removed.
 *
 * Returns: %TRUE when the world is gone
 */
gboolean
craft_saves_delete(
	const gchar  *saves_dir,
	const gchar  *folder,
	gchar       **backup,
	GError      **error
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *archive = NULL;
	gboolean ok;
	gint fd;

	g_return_val_if_fail(saves_dir != NULL, FALSE);
	g_return_val_if_fail(folder != NULL, FALSE);

	if (backup != NULL)
		*backup = NULL;
	path = open_unlocked(saves_dir, folder, &fd, error);
	if (path == NULL)
		return FALSE;
	archive = craft_world_backup_create(path, NULL, "deleted", error);
	if (archive == NULL)
	{
		g_prefix_error(error, "not deleted, the backup failed: ");
		craft_world_lock_release(fd);
		return FALSE;
	}
	/* the lock file goes with the rest; holding it until then keeps a
	 * server from opening the world while it is half removed */
	ok = remove_tree(path, error);
	craft_world_lock_release(fd);
	if (ok && backup != NULL)
		*backup = g_steal_pointer(&archive);
	return ok;
}
