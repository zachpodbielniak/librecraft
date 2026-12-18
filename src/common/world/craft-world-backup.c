/* craft-world-backup.c - whole-world backups as .tar.zst archives
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A backup is a POSIX (pax) tar archive compressed with zstd, written with
 * libarchive.  Entries are relative to the world directory, so an archive
 * restores into any directory and lists cleanly with
 * `tar --zstd -tf backup.tar.zst`.  The session lock is never archived.
 *
 * Archives are written to a temporary name and renamed when complete, so
 * a crash never leaves a truncated file that looks like a backup.
 * Restoring extracts with libarchive's secure flags (no absolute paths,
 * no "..", no writing through symlinks): a tampered archive cannot write
 * outside the world directory (entries are checked to be relative and
 * free of ".." before extraction).
 */

#include "librecraft.h"

#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define COPY_BLOCK (64 * 1024)

/**
 * craft_world_backup_default_dir:
 * @world_dir: a world directory
 *
 * Backups go beside the world, in a `backups` directory next to it
 * (`saves/backups/` for single-player worlds), so deleting a world does
 * not delete its backups.
 *
 * Returns: (transfer full): the directory
 */
gchar *
craft_world_backup_default_dir(
	const gchar *world_dir
){
	g_autofree gchar *abs = NULL;
	g_autofree gchar *parent = NULL;

	g_return_val_if_fail(world_dir != NULL, NULL);

	abs = g_canonicalize_filename(world_dir, NULL);
	parent = g_path_get_dirname(abs);
	return g_build_filename(parent, "backups", NULL);
}

/*
 * set_archive_error:
 *
 * Copies libarchive's last error into a GError.
 */
static void
set_archive_error(
	GError       **error,
	struct archive *a,
	const gchar   *what
){
	const gchar *msg = archive_error_string(a);

	g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", what, msg != NULL ? msg : "archive error");
}

/*
 * add_file:
 *
 * Writes one file or directory entry (by its path relative to the world).
 */
static gboolean
add_file(
	struct archive  *a,
	const gchar     *full,
	const gchar     *rel,
	GError         **error
){
	struct stat st;
	struct archive_entry *entry;
	gboolean ok = TRUE;

	if (g_lstat(full, &st) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", full, g_strerror(errno));
		return FALSE;
	}
	/* worlds hold only directories and regular files */
	if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))
		return TRUE;
	entry = archive_entry_new();
	archive_entry_copy_stat(entry, &st);
	archive_entry_set_pathname(entry, rel);
	if (archive_write_header(a, entry) != ARCHIVE_OK)
	{
		set_archive_error(error, a, rel);
		archive_entry_free(entry);
		return FALSE;
	}
	if (S_ISREG(st.st_mode))
	{
		gint fd = open(full, O_RDONLY | O_CLOEXEC);
		guint8 buf[COPY_BLOCK];
		gssize n;

		if (fd < 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", full, g_strerror(errno));
			archive_entry_free(entry);
			return FALSE;
		}
		while ((n = read(fd, buf, sizeof(buf))) > 0)
		{
			if (archive_write_data(a, buf, (size_t)n) < 0)
			{
				set_archive_error(error, a, rel);
				ok = FALSE;
				break;
			}
		}
		if (n < 0 && ok)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", full, g_strerror(errno));
			ok = FALSE;
		}
		close(fd);
	}
	archive_entry_free(entry);
	return ok;
}

/*
 * add_tree:
 *
 * Archives @dir recursively in a stable (sorted) order.
 */
static gboolean
add_tree(
	struct archive  *a,
	const gchar     *root,
	const gchar     *rel,
	GError         **error
){
	g_autofree gchar *dir_path = (rel != NULL) ? g_build_filename(root, rel, NULL) : g_strdup(root);
	g_autoptr(GDir) dir = NULL;
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	const gchar *name;
	guint i;

	dir = g_dir_open(dir_path, 0, error);
	if (dir == NULL)
		return FALSE;
	while ((name = g_dir_read_name(dir)) != NULL)
	{
		if (rel == NULL && strcmp(name, "session.lock") == 0)
			continue;
		g_ptr_array_add(names, g_strdup(name));
	}
	g_ptr_array_sort_values(names, (GCompareFunc)g_strcmp0);
	for (i = 0; i < names->len; i++)
	{
		const gchar *n = g_ptr_array_index(names, i);
		g_autofree gchar *child_rel = (rel != NULL) ? g_build_filename(rel, n, NULL) : g_strdup(n);
		g_autofree gchar *child = g_build_filename(root, child_rel, NULL);

		if (!add_file(a, child, child_rel, error))
			return FALSE;
		if (g_file_test(child, G_FILE_TEST_IS_DIR) && !g_file_test(child, G_FILE_TEST_IS_SYMLINK) &&
		    !add_tree(a, root, child_rel, error))
			return FALSE;
	}
	return TRUE;
}

/**
 * craft_world_backup_create:
 * @world_dir: the world to back up
 * @backup_dir: (nullable): where to put the archive, or %NULL for
 *   craft_world_backup_default_dir()
 * @label: (nullable): a short tag in the file name ("v1" for an upgrade
 *   from format 1)
 * @error: return location for a #GError
 *
 * Writes `<backup_dir>/<world>-<label>-<YYYYmmdd-HHMMSS>.tar.zst`.
 *
 * Returns: (transfer full) (nullable): the archive's path
 */
gchar *
craft_world_backup_create(
	const gchar  *world_dir,
	const gchar  *backup_dir,
	const gchar  *label,
	GError      **error
){
	g_autofree gchar *dir = NULL;
	g_autofree gchar *abs = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *stamp = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *tmp = NULL;
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	struct archive *a;
	gboolean ok;

	g_return_val_if_fail(world_dir != NULL, NULL);

	dir = (backup_dir != NULL) ? g_strdup(backup_dir) : craft_world_backup_default_dir(world_dir);
	if (g_mkdir_with_parents(dir, 0755) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create %s: %s", dir, g_strerror(errno));
		return NULL;
	}
	abs = g_canonicalize_filename(world_dir, NULL);
	base = g_path_get_basename(abs);
	stamp = g_date_time_format(now, "%Y%m%d-%H%M%S");
	file = (label != NULL) ? g_strdup_printf("%s-%s-%s.tar.zst", base, label, stamp)
	                       : g_strdup_printf("%s-%s.tar.zst", base, stamp);
	path = g_build_filename(dir, file, NULL);
	tmp = g_strdup_printf("%s.partial", path);

	a = archive_write_new();
	archive_write_set_format_pax_restricted(a);
	if (archive_write_add_filter_zstd(a) != ARCHIVE_OK || archive_write_open_filename(a, tmp) != ARCHIVE_OK)
	{
		set_archive_error(error, a, tmp);
		archive_write_free(a);
		g_remove(tmp);
		return NULL;
	}
	ok = add_tree(a, abs, NULL, error);
	if (archive_write_close(a) != ARCHIVE_OK && ok)
	{
		set_archive_error(error, a, tmp);
		ok = FALSE;
	}
	archive_write_free(a);
	if (!ok || g_rename(tmp, path) != 0)
	{
		if (ok)
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", path, g_strerror(errno));
		g_remove(tmp);
		return NULL;
	}
	return g_steal_pointer(&path);
}

/*
 * remove_contents:
 *
 * Empties a directory except its session lock (held by whoever restores).
 */
static gboolean
remove_contents(
	const gchar  *dir_path,
	gboolean      top,
	GError      **error
){
	g_autoptr(GDir) dir = g_dir_open(dir_path, 0, error);
	const gchar *name;

	if (dir == NULL)
		return FALSE;
	while ((name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *child = g_build_filename(dir_path, name, NULL);

		if (top && strcmp(name, "session.lock") == 0)
			continue;
		if (g_file_test(child, G_FILE_TEST_IS_DIR) && !g_file_test(child, G_FILE_TEST_IS_SYMLINK))
		{
			if (!remove_contents(child, FALSE, error))
				return FALSE;
			if (g_rmdir(child) != 0)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", child, g_strerror(errno));
				return FALSE;
			}
		}
		else if (g_remove(child) != 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", child, g_strerror(errno));
			return FALSE;
		}
	}
	return TRUE;
}

/*
 * safe_relative:
 *
 * A path inside the world: not empty, not absolute, no ".." component.
 */
static gboolean
safe_relative(
	const gchar *path
){
	g_auto(GStrv) parts = NULL;
	guint i;

	if (path == NULL || *path == '\0' || g_path_is_absolute(path))
		return FALSE;
	parts = g_strsplit(path, "/", -1);
	for (i = 0; parts[i] != NULL; i++)
	{
		if (strcmp(parts[i], "..") == 0)
			return FALSE;
	}
	return TRUE;
}

/**
 * craft_world_backup_restore:
 * @archive_path: a backup made by craft_world_backup_create()
 * @world_dir: the world directory to replace (created when missing)
 * @error: return location for a #GError
 *
 * Replaces the world's contents with the archive's.  The caller must hold
 * the world (no server running on it).
 *
 * Returns: %TRUE on success
 */
gboolean
craft_world_backup_restore(
	const gchar  *archive_path,
	const gchar  *world_dir,
	GError      **error
){
	struct archive *in;
	struct archive *out;
	struct archive_entry *entry;
	g_autofree gchar *abs = NULL;
	gboolean ok = TRUE;
	gint r;

	g_return_val_if_fail(archive_path != NULL && world_dir != NULL, FALSE);

	if (g_mkdir_with_parents(world_dir, 0755) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create %s: %s", world_dir, g_strerror(errno));
		return FALSE;
	}
	abs = g_canonicalize_filename(world_dir, NULL);

	in = archive_read_new();
	archive_read_support_filter_all(in);
	archive_read_support_format_tar(in);
	if (archive_read_open_filename(in, archive_path, COPY_BLOCK) != ARCHIVE_OK)
	{
		set_archive_error(error, in, archive_path);
		archive_read_free(in);
		return FALSE;
	}
	if (!remove_contents(abs, TRUE, error))
	{
		archive_read_free(in);
		return FALSE;
	}
	out = archive_write_disk_new();
	archive_write_disk_set_options(out, ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_PERM |
	                                    ARCHIVE_EXTRACT_SECURE_NODOTDOT | ARCHIVE_EXTRACT_SECURE_SYMLINKS);
	while ((r = archive_read_next_header(in, &entry)) == ARCHIVE_OK)
	{
		const gchar *rel = archive_entry_pathname(entry);
		g_autofree gchar *target = NULL;
		const void *buf;
		size_t size;
		la_int64_t offset;

		/*
		 * Entries are relative to the world.  An absolute path or a ".."
		 * component would write outside it: refuse the archive.  (The
		 * entry is then pointed at its absolute target, which
		 * libarchive's own no-absolute-paths guard would reject.)
		 */
		if (!safe_relative(rel))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: unsafe path \"%s\" in the archive",
			            archive_path, rel != NULL ? rel : "");
			ok = FALSE;
			break;
		}
		target = g_build_filename(abs, rel, NULL);
		archive_entry_set_pathname(entry, target);
		if (archive_write_header(out, entry) != ARCHIVE_OK)
		{
			set_archive_error(error, out, target);
			ok = FALSE;
			break;
		}
		while ((r = archive_read_data_block(in, &buf, &size, &offset)) == ARCHIVE_OK)
		{
			if (archive_write_data_block(out, buf, size, offset) != ARCHIVE_OK)
			{
				set_archive_error(error, out, target);
				ok = FALSE;
				break;
			}
		}
		if (!ok)
			break;
		if (r != ARCHIVE_EOF)
		{
			set_archive_error(error, in, archive_path);
			ok = FALSE;
			break;
		}
		archive_write_finish_entry(out);
	}
	if (ok && r != ARCHIVE_EOF)
	{
		set_archive_error(error, in, archive_path);
		ok = FALSE;
	}
	archive_write_close(out);
	archive_write_free(out);
	archive_read_free(in);
	return ok;
}
