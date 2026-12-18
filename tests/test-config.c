/* test-config.c - loading, validating, editing and saving configuration
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>

#include <glib/gstdio.h>
#include <string.h>

static const gchar user_file[] =
	"# my own header comment\n"
	"client:\n"
	"  graphics:\n"
	"    # I like it wide\n"
	"    fov: 90 # trailing note\n"
	"  mystery_option: 7\n"
	"server:\n"
	"  gameplay:\n"
	"    difficulty: brutal\n";

/* an empty config answers every getter with the schema default */
static void
test_defaults(void)
{
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autofree gchar *mode = craft_config_get_string(config, "server.gameplay.default_gamemode");
	g_auto(GStrv) hosts = craft_config_get_string_list(config, "server.computers.capabilities.http.allow_hosts");

	g_assert_cmpstr(mode, ==, "survival");
	g_assert_cmpint(craft_config_get_int(config, "client.graphics.fov"), ==, 75);
	g_assert_cmpfloat(craft_config_get_double(config, "client.audio.music_volume"), ==, 0.5);
	g_assert_false(craft_config_get_boolean(config, "server.computers.crispy_enabled"));
	g_assert_cmpuint(g_strv_length(hosts), ==, 0);
}

/* invalid values warn and fall back; unknown keys warn and are kept */
static void
test_validation(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftConfig) config = craft_config_new_from_data(user_file, &error);
	g_autofree gchar *difficulty = NULL;
	g_autofree gchar *text = NULL;

	g_assert_no_error(error);
	g_assert_cmpint(craft_config_get_int(config, "client.graphics.fov"), ==, 90);
	difficulty = craft_config_get_string(config, "server.gameplay.difficulty");
	g_assert_cmpstr(difficulty, ==, "normal");
	g_assert_cmpuint(craft_config_get_warnings(config)->len, ==, 2);
	text = craft_config_to_string(config, &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(text, "mystery_option"));
}

/* setters reject bad values and keep every comment around a change */
static void
test_set_preserves_comments(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftConfig) config = craft_config_new_from_data(user_file, &error);
	g_autofree gchar *text = NULL;

	g_assert_false(craft_config_set_int(config, "client.graphics.fov", 500, &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG);
	g_clear_error(&error);
	g_assert_false(craft_config_set_string(config, "server.gameplay.difficulty", "brutal", &error));
	g_clear_error(&error);

	g_assert_true(craft_config_set_int(config, "client.graphics.fov", 100, &error));
	g_assert_true(craft_config_set_string(config, "server.gameplay.difficulty", "peaceful", &error));
	g_assert_true(craft_config_set_double(config, "client.audio.master_volume", 0.25, &error));
	g_assert_true(craft_config_set_boolean(config, "server.gameplay.pvp", FALSE, &error));
	g_assert_no_error(error);

	text = craft_config_to_string(config, &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(text, "# my own header comment"));
	g_assert_nonnull(strstr(text, "# I like it wide"));
	g_assert_nonnull(strstr(text, "fov: 100"));
	g_assert_nonnull(strstr(text, "difficulty: peaceful"));
	/* a key that was absent gets its schema documentation */
	g_assert_nonnull(strstr(text, "# Overall volume."));
	g_assert_nonnull(strstr(text, "master_volume: 0.25"));

	/* and the document reads back with the new values */
	{
		g_autoptr(CraftConfig) again = craft_config_new_from_data(text, &error);

		g_assert_no_error(error);
		g_assert_cmpint(craft_config_get_int(again, "client.graphics.fov"), ==, 100);
		g_assert_cmpfloat(craft_config_get_double(again, "client.audio.master_volume"), ==, 0.25);
		g_assert_false(craft_config_get_boolean(again, "server.gameplay.pvp"));
	}
}

static void
on_changed(
	CraftConfig    *config,
	const gchar *key,
	gpointer     data
){
	(void)config;
	g_assert_cmpstr(key, ==, "client.graphics.fov");
	(*(guint *)data)++;
}

/* ::changed is detailed by key */
static void
test_changed_signal(void)
{
	g_autoptr(CraftConfig) config = craft_config_new();
	guint hits = 0;

	g_signal_connect(config, "changed::client.graphics.fov", G_CALLBACK(on_changed), &hits);
	g_assert_true(craft_config_set_int(config, "client.graphics.fov", 80, NULL));
	g_assert_true(craft_config_set_int(config, "client.graphics.view_distance", 8, NULL));
	g_assert_cmpuint(hits, ==, 1);
}

/* string lists round-trip */
static void
test_string_list(void)
{
	g_autoptr(CraftConfig) config = craft_config_new();
	const gchar *hosts[] = { "api.example.com", "*.example.org", NULL };
	g_auto(GStrv) got = NULL;

	g_assert_true(craft_config_set_string_list(config, "server.computers.capabilities.http.allow_hosts", hosts, NULL));
	got = craft_config_get_string_list(config, "server.computers.capabilities.http.allow_hosts");
	g_assert_cmpstrv(got, hosts);
}

/* a missing file starts from the full default; saving writes it atomically
 * and a file edited behind our back is never overwritten */
static void
test_save_and_conflict(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("craft-config-XXXXXX", &error);
	g_autofree gchar *path = g_build_filename(dir, "sub", "config.yaml", NULL);
	g_autoptr(CraftConfig) config = NULL;
	g_autofree gchar *written = NULL;

	g_assert_no_error(error);
	config = craft_config_load(CRAFT_CONFIG_ROLE_CLIENT, path, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(craft_config_get_path(config), ==, path);
	g_assert_true(craft_config_set_int(config, "client.graphics.fov", 95, &error));
	g_assert_true(craft_config_save(config, &error));
	g_assert_no_error(error);

	g_assert_true(g_file_get_contents(path, &written, NULL, NULL));
	g_assert_nonnull(strstr(written, "fov: 95"));
	g_assert_nonnull(strstr(written, "# Vertical field of view in degrees."));

	/* saving again after our own write is fine */
	g_assert_true(craft_config_set_int(config, "client.graphics.fov", 96, &error));
	g_assert_true(craft_config_save(config, &error));
	g_assert_no_error(error);

	/* someone edits the file: we refuse to clobber it */
	g_assert_true(g_file_set_contents(path, "client:\n  graphics:\n    fov: 60\n", -1, NULL));
	g_assert_true(craft_config_set_int(config, "client.graphics.fov", 97, &error));
	g_assert_false(craft_config_save(config, &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFLICT);

	g_remove(path);
	g_rmdir(g_path_get_dirname(path));
	g_rmdir(dir);
}

static void
on_saved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	g_autoptr(GError) error = NULL;

	g_assert_true(craft_config_save_finish(CRAFT_CONFIG(source), result, &error));
	g_assert_no_error(error);
	g_main_loop_quit(data);
}

/* the asynchronous save writes off the calling thread */
static void
test_save_async(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("craft-config-XXXXXX", &error);
	g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
	g_autoptr(CraftConfig) config = craft_config_load(CRAFT_CONFIG_ROLE_CLIENT, path, &error);
	g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
	g_autoptr(CraftConfig) again = NULL;

	g_assert_true(craft_config_set_string(config, "client.player.name", "Steve_2", &error));
	craft_config_save_async(config, NULL, on_saved, loop);
	g_main_loop_run(loop);
	again = craft_config_new_from_file(path, &error);
	g_assert_no_error(error);
	{
		g_autofree gchar *name = craft_config_get_string(again, "client.player.name");

		g_assert_cmpstr(name, ==, "Steve_2");
	}
	g_remove(path);
	g_rmdir(dir);
}

/* the default paths honour their environment overrides */
static void
test_default_paths(void)
{
	g_autofree gchar *server = NULL;
	g_autofree gchar *client = NULL;

	g_setenv("LIBRECRAFT_SERVER_CONFIG", "/tmp/x/server.yaml", TRUE);
	server = craft_config_get_default_path(CRAFT_CONFIG_ROLE_SERVER);
	g_assert_cmpstr(server, ==, "/tmp/x/server.yaml");
	g_unsetenv("LIBRECRAFT_SERVER_CONFIG");
	g_unsetenv("LIBRECRAFT_CONFIG");
	client = craft_config_get_default_path(CRAFT_CONFIG_ROLE_CLIENT);
	g_assert_true(g_str_has_suffix(client, "/librecraft/config.yaml"));
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	/* first: it changes the environment, which must happen before threads */
	g_test_add_func("/config/default-paths", test_default_paths);
	g_test_add_func("/config/defaults", test_defaults);
	g_test_add_func("/config/validation", test_validation);
	g_test_add_func("/config/set-preserves-comments", test_set_preserves_comments);
	g_test_add_func("/config/changed-signal", test_changed_signal);
	g_test_add_func("/config/string-list", test_string_list);
	g_test_add_func("/config/save-and-conflict", test_save_and_conflict);
	g_test_add_func("/config/save-async", test_save_async);
	return g_test_run();
}
