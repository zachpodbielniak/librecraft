/* craft-mod-install.c - installing a mod from a folder or an archive
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * In two steps, so that whoever installs can be told what it is before it
 * is: craft_mod_install_stage() copies the folder, or unpacks the archive,
 * into a hidden directory inside the mods directory and reads its
 * manifest; craft_mod_install_finish() moves it to where the game looks,
 * craft_mod_install_cancel() throws it away.  Nothing of the mod is
 * compiled or run in either.
 *
 * An archive is somebody else's: only plain files and folders come out of
 * it, only below the staging directory, and only so many and so much
 * (CWE-22, CWE-59, CWE-409).  The names of its entries are walked part by
 * part here and every file is made anew (O_EXCL | O_NOFOLLOW) in a
 * directory nobody else writes to; modes in it are ignored.
 *
 * There is no catalogue to download from.  A mod may be C, which runs with
 * the player's rights, and nothing here could tell a good one from a bad
 * one.
 */

#include "librecraft.h"

#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <glib/gstdio.h>

#define BLOCK (64 * 1024)
#define DEPTH (16)

typedef struct
{
	guint   files;
	guint64 bytes;
} Taken;

/* deletes a directory this file made, and what is in it; never through a link */
static void
remove_tree(
	const gchar *path
){
	if (g_file_test(path, G_FILE_TEST_IS_DIR) && !g_file_test(path, G_FILE_TEST_IS_SYMLINK))
	{
		g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
		const gchar *name;

		while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
		{
			g_autofree gchar *full = g_build_filename(path, name, NULL);

			remove_tree(full);
		}
		g_rmdir(path);
	}
	else
		g_unlink(path);
}

/* one more file or folder: within the limits? */
static gboolean
count_one(
	Taken   *t,
	GError **error
){
	if (++t->files <= CRAFT_MOD_INSTALL_MAX_FILES)
		return TRUE;
	g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "it has more than %d files", CRAFT_MOD_INSTALL_MAX_FILES);
	return FALSE;
}

static gboolean
count_bytes(
	Taken    *t,
	guint64   more,
	GError  **error
){
	if (more <= CRAFT_MOD_INSTALL_MAX_BYTES - MIN(t->bytes, CRAFT_MOD_INSTALL_MAX_BYTES))
	{
		t->bytes += more;
		return TRUE;
	}
	g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "it is bigger than %u MiB",
	            (guint)(CRAFT_MOD_INSTALL_MAX_BYTES / (1024 * 1024)));
	return FALSE;
}

/* a file nobody made before */
static gint
make_file(
	const gchar  *path,
	GError      **error
){
	gint fd = g_open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);

	if (fd < 0)
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot write %s: %s", path, g_strerror(errno));
	return fd;
}

static gboolean
write_all(
	gint           fd,
	const guint8  *data,
	gsize          len,
	GError       **error
){
	while (len > 0)
	{
		gssize n = write(fd, data, len);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot write: %s", g_strerror(errno));
			return FALSE;
		}
		data += n;
		len -= (gsize)n;
	}
	return TRUE;
}

/* copies a folder; links in it are left out, not followed */
static gboolean
copy_tree(
	const gchar  *from,
	const gchar  *to,
	guint         depth,
	Taken        *t,
	GError      **error
){
	g_autoptr(GDir) dir = g_dir_open(from, 0, error);
	const gchar *name;

	if (dir == NULL)
		return FALSE;
	while ((name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *a = g_build_filename(from, name, NULL);
		g_autofree gchar *b = g_build_filename(to, name, NULL);

		/* .git and editors' leftovers are not the mod */
		if (*name == '.' || g_file_test(a, G_FILE_TEST_IS_SYMLINK))
			continue;
		if (!count_one(t, error))
			return FALSE;
		if (g_file_test(a, G_FILE_TEST_IS_DIR))
		{
			if (depth == 0)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: folders too deep", a);
				return FALSE;
			}
			if (g_mkdir(b, 0755) != 0)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create %s: %s", b, g_strerror(errno));
				return FALSE;
			}
			if (!copy_tree(a, b, depth - 1, t, error))
				return FALSE;
		}
		else if (g_file_test(a, G_FILE_TEST_IS_REGULAR))
		{
			g_autofree guint8 *buf = g_malloc(BLOCK);
			gint in = g_open(a, O_RDONLY | O_NOFOLLOW | O_CLOEXEC, 0);
			gint out = (in >= 0) ? make_file(b, error) : -1;
			gssize n = 0;
			gboolean ok = out >= 0;

			while (ok && (n = read(in, buf, BLOCK)) > 0)
				ok = count_bytes(t, (guint64)n, error) && write_all(out, buf, (gsize)n, error);
			if (in < 0 || (ok && n < 0))
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot read %s: %s", a, g_strerror(errno));
				ok = FALSE;
			}
			if (in >= 0)
				close(in);
			if (out >= 0 && close(out) != 0 && ok)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot write %s: %s", b, g_strerror(errno));
				ok = FALSE;
			}
			if (!ok)
				return FALSE;
		}
	}
	return TRUE;
}

/*
 * target_of:
 *
 * Where below @root an entry goes: its folders are made, one by one, and
 * none of them may be anything but a folder.  An absolute name, `..`, a
 * control character or a name too deep is an error; "" (the archive's own
 * top) gives %NULL without one.
 */
static gchar *
target_of(
	const gchar  *root,
	const gchar  *entry,
	Taken        *t,
	GError      **error
){
	g_auto(GStrv) parts = NULL;
	g_autoptr(GString) path = g_string_new(root);
	const gchar *last = NULL;
	const gchar *p;
	guint depth = 0;
	guint i;

	for (p = entry; p != NULL && *p != '\0'; p++)
		if (g_ascii_iscntrl(*p) || *p == '\\')
			break;
	if (entry == NULL || *p != '\0' || g_path_is_absolute(entry) || !g_utf8_validate(entry, -1, NULL))
	{
		g_autofree gchar *shown = g_strescape(entry != NULL ? entry : "", NULL);

		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "it has a file with an unsafe name (%s)", shown);
		return NULL;
	}
	parts = g_strsplit(entry, "/", -1);
	for (i = 0; parts[i] != NULL; i++)
	{
		if (*parts[i] == '\0' || strcmp(parts[i], ".") == 0)
			continue;
		if (strcmp(parts[i], "..") == 0 || strlen(parts[i]) > 200 || ++depth > DEPTH)
		{
			g_autofree gchar *shown = g_strescape(entry, NULL);

			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "it has a file with an unsafe name (%s)", shown);
			return NULL;
		}
		if (last != NULL)
		{
			g_string_append_printf(path, "/%s", last);
			if (g_mkdir(path->str, 0755) == 0)
			{
				if (!count_one(t, error))
					return NULL;
			}
			else if (errno != EEXIST || !g_file_test(path->str, G_FILE_TEST_IS_DIR) || g_file_test(path->str, G_FILE_TEST_IS_SYMLINK))
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create %s", path->str);
				return NULL;
			}
		}
		last = parts[i];
	}
	if (last == NULL)
		return NULL;
	g_string_append_printf(path, "/%s", last);
	return g_strdup(path->str);
}

/* unpacks an archive below @root */
static gboolean
unpack(
	const gchar  *source,
	const gchar  *root,
	Taken        *t,
	GError      **error
){
	struct archive *in = archive_read_new();
	struct archive_entry *entry;
	gboolean ok = TRUE;
	gint r = ARCHIVE_OK;
	guint headers = 0;

	archive_read_support_filter_all(in);
	archive_read_support_format_tar(in);
	archive_read_support_format_zip(in);
	if (archive_read_open_filename(in, source, BLOCK) != ARCHIVE_OK)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "not a tar or zip archive: %s", archive_error_string(in) != NULL ? archive_error_string(in) : "?");
		archive_read_free(in);
		return FALSE;
	}
	while (ok && (r = archive_read_next_header(in, &entry)) == ARCHIVE_OK)
	{
		g_autofree gchar *target = NULL;
		g_autoptr(GError) local = NULL;
		const void *buf;
		size_t size;
		la_int64_t offset;
		guint64 at = 0;
		gint fd;

		/* 0. what is skipped below is counted, too: headers, and the bytes
		 * that came out of the compression */
		if (++headers > 4 * CRAFT_MOD_INSTALL_MAX_FILES || archive_filter_bytes(in, 0) > 2 * (la_int64_t)CRAFT_MOD_INSTALL_MAX_BYTES)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "it is bigger than a mod may be");
			ok = FALSE;
			break;
		}
		/* 1. files and folders only: a link could lead out of here */
		if (archive_entry_hardlink(entry) != NULL || archive_entry_symlink(entry) != NULL ||
		    (archive_entry_filetype(entry) != AE_IFREG && archive_entry_filetype(entry) != AE_IFDIR))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "it has a link or a device in it: only files and folders are taken");
			ok = FALSE;
			break;
		}
		/* a folder has no bytes: skipping some would unpack them uncounted */
		if (archive_entry_filetype(entry) == AE_IFDIR && archive_entry_size(entry) != 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "it has a folder with something in place of files");
			ok = FALSE;
			break;
		}
		target = target_of(root, archive_entry_pathname(entry), t, &local);
		if (local != NULL)
		{
			g_propagate_error(error, g_steal_pointer(&local));
			ok = FALSE;
			break;
		}
		if (target == NULL)
		{
			/* the archive's own top: a folder, or nonsense */
			if (archive_entry_filetype(entry) == AE_IFDIR)
				continue;
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "it has a file without a name");
			ok = FALSE;
			break;
		}
		if (archive_entry_filetype(entry) == AE_IFDIR)
		{
			if (g_mkdir(target, 0755) == 0)
				ok = count_one(t, error);
			else if (errno != EEXIST || !g_file_test(target, G_FILE_TEST_IS_DIR))
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create %s", target);
				ok = FALSE;
			}
			continue;
		}
		/* 2. what is in the file: counted as it comes, not as the header says */
		if (!count_one(t, error) || (fd = make_file(target, error)) < 0)
		{
			ok = FALSE;
			break;
		}
		while (ok && (r = archive_read_data_block(in, &buf, &size, &offset)) == ARCHIVE_OK)
		{
			/* holes in a sparse file are written out: they count too */
			if (offset < 0 || (guint64)offset < at || !count_bytes(t, (guint64)offset - at, error) || !count_bytes(t, size, error))
			{
				if (error != NULL && *error == NULL)
					g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "the archive is damaged");
				ok = FALSE;
				break;
			}
			if ((guint64)offset > at && lseek(fd, (off_t)offset, SEEK_SET) < 0)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot write %s: %s", target, g_strerror(errno));
				ok = FALSE;
				break;
			}
			ok = write_all(fd, buf, size, error);
			at = (guint64)offset + size;
		}
		if (close(fd) != 0 && ok)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot write %s: %s", target, g_strerror(errno));
			ok = FALSE;
		}
		if (ok && r != ARCHIVE_EOF)
			break;
	}
	if (ok && r != ARCHIVE_EOF)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "the archive is damaged: %s", archive_error_string(in) != NULL ? archive_error_string(in) : "?");
		ok = FALSE;
	}
	archive_read_free(in);
	return ok;
}

/**
 * craft_mod_install_dup_default_dir:
 *
 * Returns: (transfer full) (type filename): where mods are installed:
 *   `librecraft/mods` in the user's data directory, which is in
 *   `client.mods.paths` and `server.mods.paths` unless they were changed
 */
gchar *
craft_mod_install_dup_default_dir(void)
{
	return g_build_filename(g_get_user_data_dir(), "librecraft", "mods", NULL);
}

/**
 * craft_mod_dup_search_paths:
 * @configured: (array zero-terminated=1) (nullable): `client.mods.paths` or
 *   `server.mods.paths`
 *
 * Returns: (transfer full) (array zero-terminated=1): where to look for
 *   mods: the configured directories, then where they are installed.  Of
 *   two mods with one id the first found wins, so a directory being worked
 *   on goes before an installed copy
 */
gchar **
craft_mod_dup_search_paths(
	const gchar * const *configured
){
	GPtrArray *out = g_ptr_array_new();
	guint i;

	for (i = 0; configured != NULL && configured[i] != NULL; i++)
		g_ptr_array_add(out, g_strdup(configured[i]));
	g_ptr_array_add(out, craft_mod_install_dup_default_dir());
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/* the hidden directory a staged mod is in */
static gchar *
stage_of(
	CraftMod *mod
){
	g_autofree gchar *dir = g_strdup(craft_mod_get_directory(mod));

	while (dir != NULL && strlen(dir) > 1)
	{
		g_autofree gchar *base = g_path_get_basename(dir);
		gchar *up;

		if (g_str_has_prefix(base, ".installing-"))
			return g_steal_pointer(&dir);
		up = g_path_get_dirname(dir);
		if (strcmp(up, dir) == 0 || strcmp(up, ".") == 0)
		{
			g_free(up);
			break;
		}
		g_free(dir);
		dir = up;
	}
	return NULL;
}

/* what a game that ended while installing left behind, a day ago or more */
static void
clean_stages(
	const gchar *mods_dir
){
	g_autoptr(GDir) dir = g_dir_open(mods_dir, 0, NULL);
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(mods_dir, name, NULL);
		GStatBuf st;

		if (g_str_has_prefix(name, ".installing-") && g_lstat(path, &st) == 0 && S_ISDIR(st.st_mode) &&
		    now - (gint64)st.st_mtime > 24 * 60 * 60)
			remove_tree(path);
	}
}

/* another folder of @mods_dir that holds the mod @id; %NULL: none */
static gchar *
elsewhere(
	const gchar *mods_dir,
	const gchar *id
){
	g_autoptr(GDir) dir = g_dir_open(mods_dir, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(mods_dir, name, NULL);
		g_autofree gchar *manifest = g_build_filename(path, "mod.yaml", NULL);
		g_autoptr(CraftMod) mod = NULL;

		if (*name == '.' || strcmp(name, id) == 0 || !g_file_test(manifest, G_FILE_TEST_IS_REGULAR))
			continue;
		mod = craft_mod_new_from_directory(path, NULL);
		if (mod != NULL && strcmp(craft_mod_get_id(mod), id) == 0)
			return g_steal_pointer(&path);
	}
	return NULL;
}

/**
 * craft_mod_install_stage:
 * @source: (type filename): a mod's folder, or an archive (tar, with any
 *   usual compression, or zip) of one
 * @mods_dir: (type filename): the directory to install into (created)
 * @error: return location for a #GError
 *
 * Copies or unpacks a mod beside the others, hidden, and reads what it
 * is.  Its mod.yaml is at the top, or in the only folder there.
 *
 * Returns: (transfer full) (nullable): the mod, for
 *   craft_mod_install_finish() or craft_mod_install_cancel()
 */
CraftMod *
craft_mod_install_stage(
	const gchar  *source,
	const gchar  *mods_dir,
	GError      **error
){
	g_autofree gchar *stage = NULL;
	g_autofree gchar *root = NULL;
	g_autofree gchar *manifest = NULL;
	g_autofree gchar *from = NULL;
	Taken t = { 0, 0 };
	CraftMod *mod = NULL;
	gboolean ok;

	g_return_val_if_fail(source != NULL && mods_dir != NULL, NULL);
	from = g_canonicalize_filename(source, NULL);
	if (!g_file_test(from, G_FILE_TEST_EXISTS))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: there is no such file or folder", from);
		return NULL;
	}
	if (g_mkdir_with_parents(mods_dir, 0755) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create %s: %s", mods_dir, g_strerror(errno));
		return NULL;
	}
	clean_stages(mods_dir);
	{
		g_autofree gchar *abs = g_canonicalize_filename(mods_dir, NULL);
		g_autofree gchar *inside = g_strconcat(from, "/", NULL);

		/* a folder that holds the mods directory would be copied into itself */
		if (g_strcmp0(abs, from) == 0 || g_str_has_prefix(abs, inside))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s holds the mods directory: give the mod's own folder", from);
			return NULL;
		}
		stage = g_build_filename(abs, ".installing-XXXXXX", NULL);
	}
	if (g_mkdtemp_full(stage, 0700) == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot write to %s: %s", mods_dir, g_strerror(errno));
		return NULL;
	}
	root = g_strdup(stage);
	ok = g_file_test(from, G_FILE_TEST_IS_DIR) ? copy_tree(from, stage, DEPTH, &t, error) : unpack(from, stage, &t, error);
	if (ok)
	{
		manifest = g_build_filename(stage, "mod.yaml", NULL);
		/* archives usually hold one folder */
		if (!g_file_test(manifest, G_FILE_TEST_IS_REGULAR))
		{
			g_autoptr(GDir) dir = g_dir_open(stage, 0, NULL);
			const gchar *only = (dir != NULL) ? g_dir_read_name(dir) : NULL;

			if (only != NULL && g_dir_read_name(dir) == NULL)
			{
				g_free(root);
				root = g_build_filename(stage, only, NULL);
			}
		}
		mod = craft_mod_new_from_directory(root, error);
	}
	if (mod == NULL)
	{
		remove_tree(stage);
		g_prefix_error(error, "%s: ", from);
	}
	return mod;
}

/**
 * craft_mod_install_finish:
 * @staged: (transfer none): from craft_mod_install_stage(); of no use
 *   afterwards
 * @mods_dir: (type filename): the same directory
 * @replace: whether a mod of the same id there may be replaced
 * @error: return location for a #GError
 *
 * Moves a staged mod to where the game looks for it.  One it replaces is
 * kept in `.replaced/` beside it.  With an error the staged one is still
 * there, to finish otherwise or to cancel.
 *
 * Returns: (transfer full) (nullable) (type filename): its directory
 */
gchar *
craft_mod_install_finish(
	CraftMod     *staged,
	const gchar  *mods_dir,
	gboolean      replace,
	GError      **error
){
	g_autofree gchar *to = NULL;
	g_autofree gchar *old = NULL;
	g_autofree gchar *stage = NULL;

	g_return_val_if_fail(CRAFT_IS_MOD(staged) && mods_dir != NULL, NULL);
	stage = stage_of(staged);
	g_return_val_if_fail(stage != NULL, NULL);
	to = g_build_filename(mods_dir, craft_mod_get_id(staged), NULL);
	{
		g_autofree gchar *other = elsewhere(mods_dir, craft_mod_get_id(staged));

		/* the game takes the first of two: which one would be a guess */
		if (other != NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s is the mod %s already: move that folder away first",
			            other, craft_mod_get_id(staged));
			return NULL;
		}
	}
	if (g_file_test(to, G_FILE_TEST_EXISTS) || g_file_test(to, G_FILE_TEST_IS_SYMLINK))
	{
		g_autofree gchar *kept = g_build_filename(mods_dir, ".replaced", NULL);
		g_autofree gchar *name = NULL;

		if (!replace)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "a mod called %s is installed already", craft_mod_get_id(staged));
			return NULL;
		}
		name = g_strdup_printf("%s-%" G_GINT64_FORMAT "-%04x", craft_mod_get_id(staged), g_get_real_time() / G_USEC_PER_SEC,
		                       g_random_int() & 0xffffu);
		old = g_build_filename(kept, name, NULL);
		/* the two change places in one step where the file system can: a
		 * power cut then never leaves the mod missing, nor the old one
		 * where it would be cleaned away */
		if (g_mkdir_with_parents(kept, 0755) == 0 && g_rename(craft_mod_get_directory(staged), old) == 0)
		{
			if (renameat2(AT_FDCWD, old, AT_FDCWD, to, RENAME_EXCHANGE) == 0)
				goto in_place;
			if (g_rename(old, craft_mod_get_directory(staged)) != 0)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot move %s back: %s", old, g_strerror(errno));
				return NULL;
			}
		}
		if (g_mkdir_with_parents(kept, 0755) != 0 || g_rename(to, old) != 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot move the old %s away: %s", to, g_strerror(errno));
			return NULL;
		}
	}
	if (g_rename(craft_mod_get_directory(staged), to) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot move it to %s: %s", to, g_strerror(errno));
		if (old != NULL)
			g_rename(old, to);
		return NULL;
	}
in_place:
	g_chmod(to, 0755);
	/* (an archive with a folder in it leaves the staging directory empty) */
	if (g_file_test(stage, G_FILE_TEST_IS_DIR))
		remove_tree(stage);
	return g_steal_pointer(&to);
}

/**
 * craft_mod_install_cancel:
 * @staged: from craft_mod_install_stage()
 *
 * Throws a staged mod away.
 */
void
craft_mod_install_cancel(
	CraftMod *staged
){
	g_autofree gchar *stage = NULL;

	g_return_if_fail(CRAFT_IS_MOD(staged));
	stage = stage_of(staged);
	if (stage != NULL)
		remove_tree(stage);
}
