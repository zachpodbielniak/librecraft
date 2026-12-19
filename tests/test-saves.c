/* test-saves.c - the world list of the title menu: list, rename, back up, delete
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>

#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

static gchar *
tmp_dir(void)
{
	g_autoptr(GError) error = NULL;
	gchar *d = g_dir_make_tmp("craft-saves-XXXXXX", &error);

	g_assert_no_error(error);
	return d;
}

static void
rm_rf(
	const gchar *path
){
	g_autoptr(GDir) d = g_dir_open(path, 0, NULL);
	const gchar *n;

	while (d != NULL && (n = g_dir_read_name(d)) != NULL)
	{
		g_autofree gchar *c = g_build_filename(path, n, NULL);

		if (g_file_test(c, G_FILE_TEST_IS_DIR) && !g_file_test(c, G_FILE_TEST_IS_SYMLINK))
			rm_rf(c);
		else
			g_remove(c);
	}
	g_rmdir(path);
}

/* a small, fast world: flat, few chunks, nothing saved on a timer */
static CraftConfig *
test_config(void)
{
	g_autoptr(GError) error = NULL;
	CraftConfig *c = craft_config_new();

	g_assert_true(craft_config_set_string(c, "server.world.generator", "flat", &error));
	g_assert_true(craft_config_set_string(c, "server.world.seed", "1", &error));
	g_assert_true(craft_config_set_int(c, "server.performance.view_distance", 2, &error));
	g_assert_true(craft_config_set_int(c, "server.performance.vertical_view_distance", 1, &error));
	g_assert_true(craft_config_set_int(c, "server.world.spawn_radius", 0, &error));
	g_assert_true(craft_config_set_int(c, "server.world.autosave_interval", 0, &error));
	g_assert_true(craft_config_set_int(c, "server.network.port", 0, &error));
	g_assert_true(craft_config_set_string(c, "server.network.bind_address", "127.0.0.1", &error));
	g_assert_no_error(error);
	return c;
}

/*
 * make_world:
 *
 * Creates @folder in @saves through a real server start and stop, as the
 * New World screen does: with @level when given.
 */
static void
make_world(
	const gchar          *saves,
	const gchar          *folder,
	const CraftLevelInfo *level
){
	g_autoptr(CraftConfig) config = test_config();
	g_autofree gchar *dir = g_build_filename(saves, folder, NULL);
	g_autoptr(CraftServer) server = craft_server_new(config, dir);
	g_autoptr(GError) error = NULL;

	craft_server_set_new_level(server, level);
	g_assert_true(craft_server_start(server, FALSE, &error));
	g_assert_no_error(error);
	craft_server_stop(server, NULL);
}

/* ages every file of a world: "last played" is its newest file */
static void
age_tree(
	const gchar *path,
	gint64       when
){
	g_autoptr(GFile) file = g_file_new_for_path(path);
	g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
	const gchar *n;

	while (dir != NULL && (n = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *child = g_build_filename(path, n, NULL);

		age_tree(child, when);
	}
	g_assert_true(g_file_set_attribute_uint64(file, G_FILE_ATTRIBUTE_TIME_MODIFIED, (guint64)when,
	                                          G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL));
}

static void
set_mtime(
	const gchar *saves,
	const gchar *folder,
	gint64       when
){
	g_autofree gchar *path = g_build_filename(saves, folder, NULL);

	age_tree(path, when);
}

/* a missing saves directory is an empty list; non-worlds are skipped */
static void
test_list_empty_and_skips(void)
{
	g_autofree gchar *saves = tmp_dir();
	g_autofree gchar *missing = g_build_filename(saves, "nope", NULL);
	g_autofree gchar *stray = g_build_filename(saves, "not_a_world", NULL);
	g_autofree gchar *backups_dir = g_build_filename(saves, "backups", NULL);
	g_autofree gchar *backups = g_build_filename(backups_dir, "level.yaml", NULL);
	g_autoptr(GPtrArray) none = NULL;
	g_autoptr(GPtrArray) list = NULL;
	g_autoptr(GError) error = NULL;

	none = craft_saves_list(missing, &error);
	g_assert_no_error(error);
	g_assert_nonnull(none);
	g_assert_cmpuint(none->len, ==, 0);

	g_mkdir_with_parents(stray, 0755);
	/* even a level.yaml inside backups/ is never a world */
	g_assert_cmpint(g_mkdir_with_parents(backups_dir, 0755), ==, 0);
	g_assert_true(g_file_set_contents(backups, "format: 7\n", -1, NULL));
	list = craft_saves_list(saves, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(list->len, ==, 0);
	rm_rf(saves);
}

/* what the list shows comes from level.yaml; the newest is first */
static void
test_list_describes(void)
{
	g_autofree gchar *saves = tmp_dir();
	g_autoptr(GPtrArray) list = NULL;
	g_autoptr(GError) error = NULL;
	CraftLevelInfo *level = craft_level_info_new();
	CraftWorldSummary *s;

	g_free(level->name);
	level->name = g_strdup("My \"Best\" World \\ ü");
	level->seed = 4242;
	g_free(level->generator);
	level->generator = g_strdup("void");
	level->game_mode = CRAFT_GAME_MODE_CREATIVE;
	level->difficulty = CRAFT_DIFFICULTY_PEACEFUL;
	level->hardcore = TRUE;
	make_world(saves, "best", level);
	make_world(saves, "older", NULL);
	set_mtime(saves, "older", 1000);
	craft_level_info_free(level);

	list = craft_saves_list(saves, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(list->len, ==, 2);
	s = g_ptr_array_index(list, 0);
	g_assert_cmpstr(s->folder, ==, "best");
	/* a name with quotes, a backslash and UTF-8 survives level.yaml */
	g_assert_cmpstr(s->name, ==, "My \"Best\" World \\ ü");
	g_assert_cmpuint(s->seed, ==, 4242);
	g_assert_cmpstr(s->generator, ==, "void");
	g_assert_cmpint(s->game_mode, ==, CRAFT_GAME_MODE_CREATIVE);
	g_assert_cmpint(s->difficulty, ==, CRAFT_DIFFICULTY_PEACEFUL);
	g_assert_true(s->hardcore);
	g_assert_cmpuint(s->format, ==, CRAFT_WORLD_FORMAT_VERSION);
	g_assert_null(s->problem);
	g_assert_false(s->locked);
	g_assert_cmpuint(s->size, >, 0);
	g_assert_cmpint(s->last_played, >, 1000);

	/* the world made from the configuration is named after its folder */
	s = g_ptr_array_index(list, 1);
	g_assert_cmpstr(s->folder, ==, "older");
	g_assert_cmpstr(s->name, ==, "older");
	g_assert_cmpstr(s->generator, ==, "flat");
	g_assert_cmpint(s->last_played, ==, 1000);
	rm_rf(saves);
}

/* a world from a newer librecraft, or a broken one, is listed with a problem */
static void
test_list_problems(void)
{
	g_autofree gchar *saves = tmp_dir();
	g_autofree gchar *future = g_build_filename(saves, "future", NULL);
	g_autofree gchar *broken = g_build_filename(saves, "broken", NULL);
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = g_strdup_printf("format: %u\nname: Tomorrow\nseed: 1\ngenerator: flat\n",
	                                         (guint)CRAFT_WORLD_FORMAT_VERSION + 1);
	g_autoptr(GPtrArray) list = NULL;
	guint i;

	g_mkdir_with_parents(future, 0755);
	g_mkdir_with_parents(broken, 0755);
	path = g_build_filename(future, "level.yaml", NULL);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	g_free(path);
	path = g_build_filename(broken, "level.yaml", NULL);
	g_assert_true(g_file_set_contents(path, "[ this is : not a mapping", -1, NULL));

	list = craft_saves_list(saves, NULL);
	g_assert_nonnull(list);
	g_assert_cmpuint(list->len, ==, 2);
	for (i = 0; i < list->len; i++)
	{
		CraftWorldSummary *s = g_ptr_array_index(list, i);

		g_assert_nonnull(s->problem);
		if (g_strcmp0(s->folder, "future") == 0)
			g_assert_nonnull(strstr(s->problem, "newer"));
		else
			g_assert_cmpstr(s->name, ==, "broken");
	}
	rm_rf(saves);
}

/* folder names for new worlds: plain, unique, never reserved */
static void
test_folder_for_name(void)
{
	g_autofree gchar *saves = tmp_dir();
	g_autofree gchar *taken = g_build_filename(saves, "Castle_Hill", NULL);
	g_autofree gchar *f = NULL;

	f = craft_saves_folder_for_name(saves, "Castle Hill");
	g_assert_cmpstr(f, ==, "Castle_Hill");
	g_free(f);
	g_mkdir_with_parents(taken, 0755);
	f = craft_saves_folder_for_name(saves, "Castle Hill");
	g_assert_cmpstr(f, ==, "Castle_Hill_2");
	g_free(f);
	f = craft_saves_folder_for_name(saves, "../../etc/passwd");
	g_assert_cmpstr(f, ==, "etcpasswd");
	g_free(f);
	f = craft_saves_folder_for_name(saves, "  !!!  ");
	g_assert_cmpstr(f, ==, "world");
	g_free(f);
	f = craft_saves_folder_for_name(saves, "backups");
	g_assert_cmpstr(f, ==, "world");
	g_free(f);
	f = craft_saves_folder_for_name(saves, "Ünïcode Wörld");
	g_assert_cmpstr(f, ==, "ncode_Wrld");

	g_assert_false(craft_saves_folder_is_valid(".hidden"));
	g_assert_false(craft_saves_folder_is_valid("a/b"));
	g_assert_false(craft_saves_folder_is_valid(".."));
	g_assert_false(craft_saves_folder_is_valid("Backups"));
	g_assert_false(craft_saves_folder_is_valid(""));
	g_assert_true(craft_saves_folder_is_valid("castle"));
	rm_rf(saves);
}

/* renaming touches only the name, keeping the format and comments */
static void
test_rename(void)
{
	g_autofree gchar *saves = tmp_dir();
	g_autofree gchar *level_path = g_build_filename(saves, "w", "level.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(CraftWorldSummary) s = NULL;
	g_autoptr(GError) error = NULL;

	make_world(saves, "w", NULL);
	g_assert_true(craft_saves_rename(saves, "w", "  The \"New\" Name  ", &error));
	g_assert_no_error(error);
	s = craft_saves_describe(saves, "w", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(s->name, ==, "The \"New\" Name");
	g_assert_cmpstr(s->folder, ==, "w");
	g_assert_cmpuint(s->format, ==, CRAFT_WORLD_FORMAT_VERSION);
	g_assert_true(g_file_get_contents(level_path, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "# librecraft world"));

	/* empty, too long or several lines: refused, nothing written */
	g_assert_false(craft_saves_rename(saves, "w", "   ", &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	g_assert_false(craft_saves_rename(saves, "w", "two\nlines", &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	g_assert_false(craft_saves_rename(saves, "../w", "x", &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	g_assert_false(craft_saves_rename(saves, "missing", "x", &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD);
	rm_rf(saves);
}

/* a world in use is never changed; it shows as locked */
static void
test_locked(void)
{
	g_autofree gchar *saves = tmp_dir();
	g_autofree gchar *dir = g_build_filename(saves, "busy", NULL);
	g_autoptr(CraftWorldSummary) s = NULL;
	g_autoptr(GError) error = NULL;
	gint fd;

	make_world(saves, "busy", NULL);
	fd = craft_world_lock_acquire(dir, &error);
	g_assert_no_error(error);
	g_assert_cmpint(fd, >=, 0);
	s = craft_saves_describe(saves, "busy", &error);
	g_assert_no_error(error);
	g_assert_true(s->locked);
	g_assert_false(craft_saves_rename(saves, "busy", "x", &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD);
	g_clear_error(&error);
	g_assert_null(craft_saves_backup(saves, "busy", &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD);
	g_clear_error(&error);
	g_assert_false(craft_saves_delete(saves, "busy", NULL, &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD);
	g_clear_error(&error);
	g_assert_true(g_file_test(dir, G_FILE_TEST_IS_DIR));
	craft_world_lock_release(fd);
	rm_rf(saves);
}

/* deleting leaves a backup that restores the world */
static void
test_backup_and_delete(void)
{
	g_autofree gchar *saves = tmp_dir();
	g_autofree gchar *dir = g_build_filename(saves, "doomed", NULL);
	g_autofree gchar *outside = g_build_filename(saves, "outside.txt", NULL);
	g_autofree gchar *link = g_build_filename(dir, "link-out", NULL);
	g_autofree gchar *manual = NULL;
	g_autofree gchar *backup = NULL;
	g_autofree gchar *restored = g_build_filename(saves, "restored", NULL);
	g_autofree gchar *restored_level = g_build_filename(restored, "level.yaml", NULL);
	g_autoptr(GError) error = NULL;

	make_world(saves, "doomed", NULL);
	g_assert_true(g_file_set_contents(outside, "keep me", -1, NULL));
	/* a link out of the world is removed, never followed */
	g_assert_cmpint(symlink(outside, link), ==, 0);
	g_unlink(link);

	manual = craft_saves_backup(saves, "doomed", &error);
	g_assert_no_error(error);
	g_assert_nonnull(manual);
	g_assert_true(g_str_has_suffix(manual, ".tar.zst"));
	g_assert_nonnull(strstr(manual, "backups"));
	g_assert_true(g_file_test(manual, G_FILE_TEST_IS_REGULAR));

	g_assert_cmpint(symlink(outside, link), ==, 0);
	g_assert_true(craft_saves_delete(saves, "doomed", &backup, &error));
	g_assert_no_error(error);
	g_assert_nonnull(backup);
	g_assert_nonnull(strstr(backup, "deleted"));
	g_assert_false(g_file_test(dir, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(outside, G_FILE_TEST_IS_REGULAR));
	g_assert_true(g_file_test(backup, G_FILE_TEST_IS_REGULAR));

	/* the backup brings it back */
	g_assert_true(craft_world_backup_restore(backup, restored, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_test(restored_level, G_FILE_TEST_IS_REGULAR));
	rm_rf(saves);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/saves/list-empty-and-skips", test_list_empty_and_skips);
	g_test_add_func("/saves/list-describes", test_list_describes);
	g_test_add_func("/saves/list-problems", test_list_problems);
	g_test_add_func("/saves/folder-for-name", test_folder_for_name);
	g_test_add_func("/saves/rename", test_rename);
	g_test_add_func("/saves/locked", test_locked);
	g_test_add_func("/saves/backup-and-delete", test_backup_and_delete);
	return g_test_run();
}
