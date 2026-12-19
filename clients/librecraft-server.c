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
#include <stdlib.h>
#include <string.h>

static gchar    *opt_config = NULL;
static gchar    *opt_world = NULL;
static gint      opt_port = -1;
static gboolean  opt_generate = FALSE;
static gboolean  opt_version = FALSE;
static gboolean  opt_license = FALSE;

static GOptionEntry entries[] = {
	{ "config", 'c', 0, G_OPTION_ARG_FILENAME, &opt_config, "Read FILE instead of ./server.yaml", "FILE" },
	{ "world", 'w', 0, G_OPTION_ARG_FILENAME, &opt_world,
	  "World directory (overrides server.world.directory)", "DIR" },
	{ "port", 'p', 0, G_OPTION_ARG_INT, &opt_port, "TCP port (overrides server.network.port)", "PORT" },
	{ "generate-yaml-config", 0, 0, G_OPTION_ARG_NONE, &opt_generate,
	  "Print the complete commented default configuration and exit", NULL },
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
	guint i;

	ctx = g_option_context_new("- run a librecraft server");
	g_option_context_add_main_entries(ctx, entries, NULL);
	g_option_context_set_description(ctx,
		"Examples:\n"
		"  librecraft-server                          # ./server.yaml, world in ./world\n"
		"  librecraft-server --config /srv/librecraft/server.yaml --port 30000\n"
		"  librecraft-server --generate-yaml-config > server.yaml\n"
		"\n"
		"Players without a port in their address look up the SRV record\n"
		"  _librecraft._tcp.example.com. SRV 0 5 26565 host.example.com.\n"
		"\n"
		"Console commands: help, list, say <text>, gamemode <mode> <player>, kick <player>, save, regions, stop,\n"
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
