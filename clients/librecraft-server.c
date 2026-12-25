/* librecraft-server.c - the dedicated (headless) librecraft server
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Runs CraftServer until SIGINT/SIGTERM or a `stop` command.  Lines typed on
 * standard input are server commands (list, say, gamemode, save, stop...).
 */

#include <librecraft.h>

#include <glib-unix.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static gchar    *opt_config = NULL;
static gchar    *opt_world = NULL;
static gint      opt_port = -1;
static gboolean  opt_generate = FALSE;
static gchar    *opt_install_mod = NULL;
static gchar    *opt_check_mod = NULL;
static gboolean  opt_yes = FALSE;
static gboolean  opt_version = FALSE;
static gboolean  opt_license = FALSE;

static GOptionEntry entries[] = {
	{ "config", 'c', 0, G_OPTION_ARG_FILENAME, &opt_config, "Read FILE instead of ./server.yaml", "FILE" },
	{ "world", 'w', 0, G_OPTION_ARG_FILENAME, &opt_world,
	  "World directory (overrides server.world.directory)", "DIR" },
	{ "port", 'p', 0, G_OPTION_ARG_INT, &opt_port, "TCP port (overrides server.network.port)", "PORT" },
	{ "generate-yaml-config", 0, 0, G_OPTION_ARG_NONE, &opt_generate,
	  "Print the complete commented default configuration and exit", NULL },
	{ "install-mod", 0, 0, G_OPTION_ARG_FILENAME, &opt_install_mod,
	  "Install a mod from a folder or an archive, after asking, and exit", "PATH" },
	{ "yes", 0, 0, G_OPTION_ARG_NONE, &opt_yes, "With --install-mod: do not ask", NULL },
	{ "check-mod", 0, 0, G_OPTION_ARG_FILENAME, &opt_check_mod,
	  "Check a mod's directory (its code compiles, its data loads) and exit", "DIR" },
	{ "version", 'V', 0, G_OPTION_ARG_NONE, &opt_version, "Print the version and exit", NULL },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &opt_license, "Print the license and exit", NULL },
	{ NULL, 0, 0, G_OPTION_ARG_NONE, NULL, NULL, NULL }
};

typedef struct
{
	GMainLoop *loop;
	CraftServer  *server;
} App;

static gboolean
on_signal(
	gpointer data
){
	App *app = data;

	g_message("stopping (signal)");
	g_main_loop_quit(app->loop);
	return G_SOURCE_REMOVE;
}

/* a `stop` command ends the server from inside: notice it */
static gboolean
on_watch(
	gpointer data
){
	App *app = data;

	if (!craft_server_is_running(app->server))
	{
		g_main_loop_quit(app->loop);
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static gboolean
on_stdin(
	GIOChannel   *channel,
	GIOCondition  condition,
	gpointer      data
){
	App *app = data;
	g_autofree gchar *line = NULL;
	gsize len;
	GIOStatus st;

	(void)condition;
	st = g_io_channel_read_line(channel, &line, &len, NULL, NULL);
	if (st == G_IO_STATUS_EOF || st == G_IO_STATUS_ERROR)
		return G_SOURCE_REMOVE;
	if (line != NULL)
	{
		g_strstrip(line);
		if (*line != '\0')
			craft_server_run_command(app->server, line);
	}
	return G_SOURCE_CONTINUE;
}

/*
 * install_mod:
 *
 * --install-mod: shows what a mod is, asks when it is a program (or takes
 * --yes), and puts it where the game looks.
 */
static int
install_mod(
	const gchar *source
){
	g_autofree gchar *dir = craft_mod_install_dup_default_dir();
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftMod) mod = craft_mod_install_stage(source, dir, &error);
	g_autofree gchar *adds = NULL;
	g_autofree gchar *at = NULL;
	g_autofree gchar *to = NULL;
	gboolean there;

	if (mod == NULL)
	{
		g_printerr("librecraft-server: %s\n", error->message);
		return EXIT_FAILURE;
	}
	adds = craft_mod_dup_contents(mod);
	to = g_build_filename(dir, craft_mod_get_id(mod), NULL);
	there = g_file_test(to, G_FILE_TEST_EXISTS);
	g_print("%s %s (%s)%s%s\nIt adds: %s\n", craft_mod_get_name(mod), craft_mod_get_version(mod), craft_mod_get_id(mod),
	        craft_mod_get_author(mod) != NULL ? ", by " : "", craft_mod_get_author(mod) != NULL ? craft_mod_get_author(mod) : "", adds);
	if (craft_mod_has_code(mod))
		g_print("\n%s\n", CRAFT_MOD_INSTALL_WARNING);
	if (there)
		g_print("\nIt replaces the one in %s (kept in %s/.replaced).\n", to, dir);
	if (!opt_yes)
	{
		gchar answer[16] = "";

		g_print("\nInstall it? [y/N] ");
		if (fgets(answer, sizeof(answer), stdin) == NULL || (*answer != 'y' && *answer != 'Y'))
		{
			craft_mod_install_cancel(mod);
			g_print("Not installed.\n");
			return EXIT_FAILURE;
		}
	}
	at = craft_mod_install_finish(mod, dir, there, &error);
	if (at == NULL)
	{
		g_printerr("librecraft-server: %s\n", error->message);
		craft_mod_install_cancel(mod);
		return EXIT_FAILURE;
	}
	g_print("Installed in %s\n", at);
	return EXIT_SUCCESS;
}

/* --check-mod: everything that can be told without playing */
static int
check_mod(
	CraftConfig *config,
	const gchar *dir
){
	g_autoptr(GPtrArray) problems = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(CraftMod) mod = craft_server_check_mod(config, dir, problems);
	guint i;

	if (mod != NULL)
	{
		g_autofree gchar *adds = craft_mod_dup_contents(mod);

		g_print("%s %s (%s): %s\n", craft_mod_get_name(mod), craft_mod_get_version(mod), craft_mod_get_id(mod), adds);
	}
	for (i = 0; i < problems->len; i++)
		g_printerr("  %s\n", (const gchar *)g_ptr_array_index(problems, i));
	if (problems->len > 0)
		return EXIT_FAILURE;
	g_print("  no mistakes found\n");
	return EXIT_SUCCESS;
}

int
main(
	int   argc,
	char *argv[]
){
	g_autoptr(GOptionContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftConfig) config = NULL;
	g_autoptr(CraftServer) server = NULL;
	g_autoptr(GMainLoop) loop = NULL;
	g_autoptr(GIOChannel) in = NULL;
	g_autofree gchar *world = NULL;
	GPtrArray *warnings;
	App app;
	gint bridge;
	guint i;

	/* (0.87) started by the AI program, to talk to a running game */
	if (craft_ai_bridge(argc, argv, &bridge))
		return bridge;
	ctx = g_option_context_new("- run a librecraft server");
	g_option_context_add_main_entries(ctx, entries, NULL);
	g_option_context_set_description(ctx,
		"Examples:\n"
		"  librecraft-server                          # ./server.yaml, world in ./world\n"
		"  librecraft-server --config /srv/librecraft/server.yaml --port 30000\n"
		"  librecraft-server --generate-yaml-config > server.yaml\n"
		"  librecraft-server --install-mod ~/Downloads/my_mod.tar.gz\n"
		"  librecraft-server --check-mod mods/my_mod\n"
		"\n"
		"Players without a port in their address look up the SRV record\n"
		"  _librecraft._tcp.example.com. SRV 0 5 26565 host.example.com.\n"
		"\n"
		"Console commands: help, list, say <text>, gamemode <mode> <player>, kick <player>, save, regions, stop,\n"
		"  mods / mods on ID / mods off ID / mods reload ID,\n"
		"  portal users/add/role/remove/setup (web portal accounts),\n"
		"  auth / auth keys / auth add NAME ssh-ed25519 KEY / auth reload (who may join)\n"
		"\n"
		"License: AGPL-3.0-or-later (see --license)\n");
	if (!g_option_context_parse(ctx, &argc, &argv, &error))
	{
		g_printerr("librecraft-server: %s\n", error->message);
		return EXIT_FAILURE;
	}
	if (opt_version)
	{
		g_print("librecraft-server %s\n", craft_get_version());
		return EXIT_SUCCESS;
	}
	if (opt_license)
	{
		g_print("%s", craft_get_license_text());
		return EXIT_SUCCESS;
	}
	if (opt_generate)
	{
		g_print("%s", craft_config_get_default_yaml());
		return EXIT_SUCCESS;
	}

	config = craft_config_load(CRAFT_CONFIG_ROLE_SERVER, opt_config, &error);
	if (config == NULL)
	{
		g_printerr("librecraft-server: %s\n", error->message);
		return EXIT_FAILURE;
	}
	warnings = craft_config_get_warnings(config);
	for (i = 0; i < warnings->len; i++)
		g_printerr("librecraft-server: %s: %s\n", craft_config_get_path(config),
		           (const gchar *)g_ptr_array_index(warnings, i));
	if (opt_install_mod != NULL)
		return install_mod(opt_install_mod);
	if (opt_check_mod != NULL)
		return check_mod(config, opt_check_mod);
	if (opt_port >= 0 && !craft_config_set_int(config, "server.network.port", opt_port, &error))
	{
		g_printerr("librecraft-server: %s\n", error->message);
		return EXIT_FAILURE;
	}
	world = (opt_world != NULL) ? g_strdup(opt_world) : craft_config_get_string(config, "server.world.directory");

	server = craft_server_new(config, world);
	if (!craft_server_start(server, TRUE, &error))
	{
		g_printerr("librecraft-server: %s\n", error->message);
		return EXIT_FAILURE;
	}
	g_message("librecraft-server %s ready: world %s, port %u", craft_get_version(), world, craft_server_get_port(server));

	loop = g_main_loop_new(NULL, FALSE);
	app.loop = loop;
	app.server = server;
	g_unix_signal_add(SIGINT, on_signal, &app);
	g_unix_signal_add(SIGTERM, on_signal, &app);
	g_timeout_add(250, on_watch, &app);
	in = g_io_channel_unix_new(0);
	g_io_add_watch(in, G_IO_IN | G_IO_HUP, on_stdin, &app);
	g_main_loop_run(loop);

	craft_server_stop(server, "the server is shutting down");
	return EXIT_SUCCESS;
}
