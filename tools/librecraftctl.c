/* librecraftctl.c - drives a running librecraft from the shell, and lets agents do so
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A client of the socket `librecraft --control NAME` serves (0.97;
 * docs/control/index.org).  It calls the game's tools and prints their JSON
 * answers; `librecraftctl mcp` serves the same tools to an agent as a Model
 * Context Protocol server on its standard input and output, starting a game
 * of its own when asked to.
 *
 * It knows none of the tools by heart: the game describes them.
 */

#include "librecraft.h"

#include <libregnum.h>
#include <json-glib/json-glib.h>
#ifdef CRAFT_HAVE_AI
#include <mcp.h>
#endif

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <glib/gstdio.h>

#define EXIT_REFUSED   (1)      /* the game said no, or it did not work out */
#define EXIT_USAGE     (2)
#define EXIT_NO_GAME   (3)
#define SOCKET_ENV     "LIBRECRAFT_CONTROL"
#define STARTS_WITHIN  (60)     /* seconds a game may take to serve its socket */

static gchar   *opt_socket = NULL;
static gboolean opt_compact = FALSE;
/* (longer than the longest thing it can ask for: fifteen minutes up out of a deep
 * mine; after five the answer was lost halfway, 0.129) */
static gdouble  opt_timeout = 960.0;
static gboolean opt_start = FALSE;
static gboolean opt_version = FALSE;
static gboolean opt_license = FALSE;

static const GOptionEntry entries[] = {
	{ "socket", 's', 0, G_OPTION_ARG_STRING, &opt_socket,
	  "The game: the NAME given to librecraft --control, or a socket's path (default: $" SOCKET_ENV ", else the only game that serves one)", "NAME" },
	{ "compact", 'c', 0, G_OPTION_ARG_NONE, &opt_compact, "Print JSON on one line", NULL },
	{ "timeout", 'T', 0, G_OPTION_ARG_DOUBLE, &opt_timeout, "Seconds to wait for an answer (default 960)", "S" },
	{ "start", 0, 0, G_OPTION_ARG_NONE, &opt_start, "mcp: start a game when none serves the socket; it closes with the agent", NULL },
	{ "version", 'V', 0, G_OPTION_ARG_NONE, &opt_version, "Print the version and exit", NULL },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &opt_license, "Print the license and exit", NULL },
	{ NULL }
};

static const gchar help[] =
	"TOOL and its arguments:\n"
	"  name=value sets an argument; words without = fill the required ones in order.\n"
	"  tools            every tool, in a line each\n"
	"  help TOOL        a tool's arguments\n"
	"  games            the games that serve a socket\n"
	"  mcp              an MCP server on stdin and stdout, for agents\n"
	"\n"
	"Examples:\n"
	"  librecraft --control main &                       # a game that can be driven\n"
	"  librecraftctl world name=test mode=zombie-survival # start a world and wait until you stand in it\n"
	"  librecraftctl state radius=16                     # what there is\n"
	"  librecraftctl dig block='*_log' count=4           # four logs\n"
	"  librecraftctl craft crafting_table\n"
	"  librecraftctl walk entity='trader_*'\n"
	"  librecraftctl use entity='trader_*'\n"
	"  librecraftctl screen | yq .text                   # what the window says\n"
	"  librecraftctl click text='Settings'\n"
	"  librecraftctl say '/time set noon'\n"
	"  librecraftctl screenshot /tmp/shot.png\n"
	"  claude mcp add librecraft -- librecraftctl mcp --start   # let an agent play\n"
	"\n"
	"Exit status: 0 it worked, 1 the game refused or it did not work out, 2 wrong usage, 3 no game.\n"
	"License: AGPL-3.0-or-later (see --license)\n";

/* ── finding the game ────────────────────────────────────────────────── */

static gchar *
socket_path(
	const gchar *name
){
	g_autofree gchar *dir = NULL;
	g_autofree gchar *file = NULL;

	if (strchr(name, '/') != NULL)
		return g_canonicalize_filename(name, NULL);
	dir = lrg_control_runtime_dir("librecraft");
	file = g_strdup_printf("%s.sock", name);
	return g_build_filename(dir, file, NULL);
}

/* the socket meant: --socket, the environment, or the only one there is */
static gchar *
chosen_path(
	gboolean quiet
){
	const gchar *name = (opt_socket != NULL) ? opt_socket : g_getenv(SOCKET_ENV);
	g_autofree gchar *dir = NULL;
	g_auto(GStrv) live = NULL;

	if (name != NULL && *name != '\0')
		return socket_path(name);
	dir = lrg_control_runtime_dir("librecraft");
	live = lrg_control_list_instances(dir, TRUE);
	if (live != NULL && g_strv_length(live) == 1)
		return socket_path(live[0]);
	if (!quiet)
	{
		if (live == NULL || live[0] == NULL)
			g_printerr("librecraftctl: no game serves a socket: start one with librecraft --control NAME\n");
		else
		{
			g_autofree gchar *all = g_strjoinv(", ", live);

			g_printerr("librecraftctl: several games do: %s; say which with --socket\n", all);
		}
	}
	return NULL;
}

static LrgControlClient *
reach(
	const gchar  *path,
	GError      **error
){
	g_autoptr(LrgControlClient) c = lrg_control_client_new();

	lrg_control_client_set_timeout(c, (guint)(CLAMP(opt_timeout, 0.1, 86400.0) * 1000.0));
	if (!lrg_control_client_connect(c, path, error))
		return NULL;
	return g_steal_pointer(&c);
}

/* ── arguments ───────────────────────────────────────────────────────── */

static void
print_json(
	JsonNode *node
){
	g_autofree gchar *text = json_to_string(node, !opt_compact);

	g_print("%s\n", text);
}

/* the tool as the game describes it; %NULL with a message */
static JsonNode *
describe(
	LrgControlClient *c,
	const gchar      *tool,
	GError          **error
){
	g_autoptr(JsonObject) params = json_object_new();

	json_object_set_string_member(params, "method", tool);
	return lrg_control_client_call(c, "rpc.describe", params, error);
}

/* one word of the command line as an argument of its type */
static gboolean
set_argument(
	JsonObject  *params,
	const gchar *name,
	const gchar *type,
	const gchar *value
){
	if (g_strcmp0(type, "number") == 0 || g_str_has_prefix(type, "int"))
	{
		gchar *end = NULL;
		gdouble d = g_ascii_strtod(value, &end);

		if (end == value || *end != '\0' || !isfinite(d))
			return FALSE;
		if (g_str_has_prefix(type, "int"))
			json_object_set_int_member(params, name, (gint64)d);
		else
			json_object_set_double_member(params, name, d);
		return TRUE;
	}
	if (g_str_has_prefix(type, "bool"))
	{
		gboolean yes = g_ascii_strcasecmp(value, "true") == 0 || g_ascii_strcasecmp(value, "yes") == 0 || g_strcmp0(value, "1") == 0;

		if (!yes && g_ascii_strcasecmp(value, "false") != 0 && g_ascii_strcasecmp(value, "no") != 0 && g_strcmp0(value, "0") != 0)
			return FALSE;
		json_object_set_boolean_member(params, name, yes);
		return TRUE;
	}
	json_object_set_string_member(params, name, value);
	return TRUE;
}

/* the words after the tool as its arguments; %NULL after saying what is wrong */
static JsonObject *
arguments(
	JsonObject   *tool,
	gchar       **words
){
	g_autoptr(JsonObject) params = json_object_new();
	JsonArray *known = json_object_get_array_member(tool, "params");
	guint i;
	guint k;

	for (i = 0; words[i] != NULL; i++)
	{
		const gchar *eq = strchr(words[i], '=');
		JsonObject *p = NULL;
		const gchar *value = words[i];

		for (k = 0; eq != NULL && k < json_array_get_length(known) && p == NULL; k++)
		{
			JsonObject *q = json_array_get_object_element(known, k);
			const gchar *n = json_object_get_string_member(q, "name");

			if (strlen(n) == (gsize)(eq - words[i]) && strncmp(n, words[i], (gsize)(eq - words[i])) == 0)
			{
				p = q;
				value = eq + 1;
			}
		}
		/* a bare word: the next required argument that is not said yet */
		for (k = 0; p == NULL && k < json_array_get_length(known); k++)
		{
			JsonObject *q = json_array_get_object_element(known, k);

			if (json_object_get_boolean_member(q, "required") && !json_object_has_member(params, json_object_get_string_member(q, "name")))
				p = q;
		}
		if (p == NULL)
		{
			g_printerr("librecraftctl: %s has no argument for \"%s\" (librecraftctl help %s)\n", json_object_get_string_member(tool, "name"), words[i],
			           json_object_get_string_member(tool, "name"));
			return NULL;
		}
		if (!set_argument(params, json_object_get_string_member(p, "name"), json_object_get_string_member(p, "type"), value))
		{
			g_printerr("librecraftctl: %s must be a %s, not \"%s\"\n", json_object_get_string_member(p, "name"), json_object_get_string_member(p, "type"), value);
			return NULL;
		}
	}
	return g_steal_pointer(&params);
}

static void
print_tool(
	JsonObject *tool,
	gboolean    whole
){
	JsonArray *params = json_object_get_array_member(tool, "params");
	GString *usage = g_string_new(json_object_get_string_member(tool, "name"));
	guint i;

	for (i = 0; i < json_array_get_length(params); i++)
	{
		JsonObject *p = json_array_get_object_element(params, i);
		gboolean needed = json_object_get_boolean_member(p, "required");

		g_string_append_printf(usage, needed ? " %s" : " [%s]", json_object_get_string_member(p, "name"));
	}
	g_print("%s\n    %s\n", usage->str, json_object_get_string_member(tool, "summary"));
	for (i = 0; whole && i < json_array_get_length(params); i++)
	{
		JsonObject *p = json_array_get_object_element(params, i);

		g_print("      %-10s %-8s %s\n", json_object_get_string_member(p, "name"), json_object_get_string_member(p, "type"),
		        json_object_get_string_member_with_default(p, "description", ""));
	}
	g_string_free(usage, TRUE);
}

/* every tool the game has */
static JsonArray *
all_tools(
	JsonNode *answer
){
	JsonObject *o;

	if (JSON_NODE_HOLDS_ARRAY(answer))
		return json_node_get_array(answer);
	o = json_node_get_object(answer);
	return json_object_has_member(o, "methods") ? json_object_get_array_member(o, "methods") : json_object_get_array_member(o, "commands");
}

/* ── the MCP server ──────────────────────────────────────────────────── */

#ifdef CRAFT_HAVE_AI

#define INSTRUCTIONS \
	"librecraft: a voxel game (survival, industry, trains, space, cities of the dead) running on the user's machine; you are its player. " \
	"Look with state (you, what is around, the guide's current step) and screenshot; screen reads the words and slots of an open window. " \
	"Act with walk, dig, place, use, fight, craft, hold, click, key and say; each answers when it is done, with what was gained and lost and what the chat said, " \
	"or why it did not work. The guide in state says what to do next; recipe says how things are made. Eat, drink and watch your health; nights are dangerous. " \
	"world starts a world (mode: survival, zombie-survival, haul-or-nothing, zombie-train...), respawn comes back after dying."

typedef struct
{
	LrgControlClient *client;
	GSubprocess      *game;      /* (nullable): started for the agent */
	GMainLoop        *loop;
} Mcp;

static McpToolResult *
on_tool(
	McpServer   *server,
	const gchar *name,
	JsonObject  *arguments_,
	gpointer     data
){
	Mcp *m = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) answer = NULL;
	g_autoptr(JsonObject) params = (arguments_ != NULL) ? json_object_ref(arguments_) : json_object_new();
	g_autofree gchar *picture = NULL;
	McpToolResult *result;

	(void)server;
	/* a picture comes back as one: where it is kept is no business of the agent's */
	if (g_strcmp0(name, "screenshot") == 0 && !json_object_has_member(params, "path"))
	{
		picture = g_strdup_printf("%s/librecraft-shot-%d.png", g_get_user_runtime_dir(), (gint)getpid());
		json_object_set_string_member(params, "path", picture);
	}
	answer = lrg_control_client_call(m->client, name, params, &error);
	if (answer == NULL)
	{
		result = mcp_tool_result_new(TRUE);
		mcp_tool_result_add_text(result, error->message);
		return result;
	}
	{
		g_autofree gchar *text = json_to_string(answer, FALSE);

		result = mcp_tool_result_new(FALSE);
		if (picture != NULL)
		{
			g_autofree gchar *bytes = NULL;
			gsize n = 0;

			if (g_file_get_contents(picture, &bytes, &n, NULL))
			{
				g_autofree gchar *encoded = g_base64_encode((const guchar *)bytes, n);

				mcp_tool_result_add_image(result, encoded, "image/png");
			}
			(void)g_unlink(picture);
		}
		else
			mcp_tool_result_add_text(result, text);
	}
	return result;
}

static void
on_gone(
	McpServer *server,
	gpointer   data
){
	(void)server;
	g_main_loop_quit(((Mcp *)data)->loop);
}

static void
on_started(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	g_autoptr(GError) error = NULL;

	if (!mcp_server_start_finish(MCP_SERVER(source), result, &error))
	{
		g_printerr("librecraftctl: mcp: %s\n", error->message);
		g_main_loop_quit(((Mcp *)data)->loop);
	}
}

/* starts a game of its own and waits until it serves @path */
static GSubprocess *
start_game(
	const gchar  *path,
	GError      **error
){
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *dir = (self != NULL) ? g_path_get_dirname(self) : NULL;
	g_autofree gchar *beside = (dir != NULL) ? g_build_filename(dir, "librecraft", NULL) : NULL;
	const gchar *program = (beside != NULL && g_file_test(beside, G_FILE_TEST_IS_EXECUTABLE)) ? beside : "librecraft";
	g_autofree gchar *home = g_path_get_dirname(path);
	/* (its own words must not get into the protocol's stream) */
	g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE);
	g_autoptr(GSubprocess) game = NULL;
	guint i;

	(void)g_mkdir_with_parents(home, 0700);
	game = g_subprocess_launcher_spawn(launcher, error, program, "--control", path, NULL);
	if (game == NULL)
		return NULL;
	for (i = 0; i < STARTS_WITHIN * 10; i++)
	{
		if (lrg_control_socket_is_live(path))
			return g_steal_pointer(&game);
		g_usleep(100000);
	}
	g_subprocess_force_exit(game);
	g_set_error(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "the game did not start within %d seconds", STARTS_WITHIN);
	return NULL;
}

static gint
serve_mcp(void)
{
	Mcp m = { NULL, NULL, NULL };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = chosen_path(opt_start);
	g_autoptr(McpServer) server = NULL;
	g_autoptr(McpStdioTransport) transport = NULL;
	g_autoptr(JsonNode) tools = NULL;
	JsonArray *list;
	guint i;

	if (path == NULL && opt_start)
	{
		g_autofree gchar *name = g_strdup_printf("agent-%d", (gint)getpid());

		path = socket_path(name);
	}
	if (path == NULL)
		return EXIT_NO_GAME;
	if (opt_start && !lrg_control_socket_is_live(path) && (m.game = start_game(path, &error)) == NULL)
	{
		g_printerr("librecraftctl: %s\n", error->message);
		return EXIT_NO_GAME;
	}
	m.client = reach(path, &error);
	if (m.client == NULL || (tools = lrg_control_client_call(m.client, "rpc.describe", NULL, &error)) == NULL)
	{
		g_printerr("librecraftctl: %s: %s\n", path, error->message);
		g_clear_object(&m.client);
		return EXIT_NO_GAME;
	}
	server = mcp_server_new("librecraft", craft_get_version());
	mcp_server_set_instructions(server, INSTRUCTIONS);
	list = all_tools(tools);
	for (i = 0; i < json_array_get_length(list); i++)
	{
		JsonObject *t = json_array_get_object_element(list, i);
		const gchar *name = json_object_get_string_member(t, "name");
		g_autoptr(McpTool) tool = NULL;
		JsonNode *schema = json_object_get_member(t, "schema");

		if (g_str_has_prefix(name, "rpc.") || g_str_has_prefix(name, "events."))
			continue;
		tool = mcp_tool_new(name, json_object_get_string_member(t, "summary"));
		/* an agent need not say where a picture goes */
		if (g_strcmp0(name, "screenshot") == 0)
		{
			g_autoptr(JsonNode) none = json_from_string("{\"type\":\"object\",\"properties\":{}}", NULL);

			mcp_tool_set_input_schema(tool, none);
		}
		else if (schema != NULL)
			mcp_tool_set_input_schema(tool, schema);
		mcp_tool_set_read_only_hint(tool, json_object_get_boolean_member(t, "read_only"));
		mcp_tool_set_destructive_hint(tool, json_object_get_boolean_member(t, "destructive"));
		mcp_tool_set_open_world_hint(tool, FALSE);
		mcp_server_add_tool(server, tool, on_tool, &m, NULL);
	}
	m.loop = g_main_loop_new(NULL, FALSE);
	transport = mcp_stdio_transport_new();
	mcp_server_set_transport(server, MCP_TRANSPORT(transport));
	g_signal_connect(server, "client-disconnected", G_CALLBACK(on_gone), &m);
	mcp_server_start_async(server, NULL, on_started, &m);
	g_main_loop_run(m.loop);
	/* a game started for the agent goes with it, saved */
	if (m.game != NULL)
	{
		g_autoptr(JsonNode) bye = lrg_control_client_call(m.client, "quit", NULL, NULL);

		(void)g_subprocess_wait(m.game, NULL, NULL);
		g_clear_object(&m.game);
	}
	g_clear_object(&m.client);
	g_main_loop_unref(m.loop);
	return EXIT_SUCCESS;
}

#endif /* CRAFT_HAVE_AI */

/* ── the program ─────────────────────────────────────────────────────── */

int
main(
	int   argc,
	char *argv[]
){
	g_autoptr(GOptionContext) ctx = g_option_context_new("TOOL [ARGUMENT...] - drive a running librecraft");
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(LrgControlClient) client = NULL;
	g_autoptr(JsonNode) tool = NULL;
	g_autoptr(JsonNode) answer = NULL;
	g_autoptr(JsonObject) params = NULL;

	g_option_context_add_main_entries(ctx, entries, NULL);
	g_option_context_set_description(ctx, help);
	if (!g_option_context_parse(ctx, &argc, &argv, &error))
	{
		g_printerr("librecraftctl: %s\n", error->message);
		return EXIT_USAGE;
	}
	if (opt_version)
	{
		g_print("librecraftctl %s\n", craft_get_version());
		return EXIT_SUCCESS;
	}
	if (opt_license)
	{
		g_print("%s", craft_get_license_text());
		return EXIT_SUCCESS;
	}
	if (argc < 2)
	{
		g_autofree gchar *text = g_option_context_get_help(ctx, TRUE, NULL);

		g_printerr("%s", text);
		return EXIT_USAGE;
	}
	if (g_strcmp0(argv[1], "games") == 0)
	{
		g_autofree gchar *dir = lrg_control_runtime_dir("librecraft");
		g_auto(GStrv) live = lrg_control_list_instances(dir, TRUE);
		guint i;

		for (i = 0; live != NULL && live[i] != NULL; i++)
			g_print("%s\n", live[i]);
		return EXIT_SUCCESS;
	}
	if (g_strcmp0(argv[1], "mcp") == 0)
	{
#ifdef CRAFT_HAVE_AI
		return serve_mcp();
#else
		g_printerr("librecraftctl: this build has no MCP server (AI=0)\n");
		return EXIT_USAGE;
#endif
	}
	path = chosen_path(FALSE);
	if (path == NULL)
		return EXIT_NO_GAME;
	client = reach(path, &error);
	if (client == NULL)
	{
		g_printerr("librecraftctl: %s: %s\n", path, error->message);
		return EXIT_NO_GAME;
	}
	if (g_strcmp0(argv[1], "tools") == 0)
	{
		JsonArray *list;
		guint i;

		answer = lrg_control_client_call(client, "rpc.describe", NULL, &error);
		if (answer == NULL)
		{
			g_printerr("librecraftctl: %s\n", error->message);
			return EXIT_REFUSED;
		}
		list = all_tools(answer);
		for (i = 0; i < json_array_get_length(list); i++)
			if (strchr(json_object_get_string_member(json_array_get_object_element(list, i), "name"), '.') == NULL)
				print_tool(json_array_get_object_element(list, i), FALSE);
		return EXIT_SUCCESS;
	}
	if (g_strcmp0(argv[1], "help") == 0 && argc == 2)
	{
		g_autofree gchar *text = g_option_context_get_help(ctx, TRUE, NULL);

		g_print("%s", text);
		return EXIT_SUCCESS;
	}
	tool = describe(client, (g_strcmp0(argv[1], "help") == 0) ? argv[2] : argv[1], &error);
	if (tool == NULL)
	{
		g_printerr("librecraftctl: %s\n", error->message);
		return EXIT_USAGE;
	}
	if (g_strcmp0(argv[1], "help") == 0)
	{
		print_tool(json_node_get_object(tool), TRUE);
		return EXIT_SUCCESS;
	}
	params = arguments(json_node_get_object(tool), argv + 2);
	if (params == NULL)
		return EXIT_USAGE;
	/* a picture's path is the shell's, not the game's */
	if (g_strcmp0(argv[1], "screenshot") == 0 && json_object_has_member(params, "path"))
	{
		g_autofree gchar *whole = g_canonicalize_filename(json_object_get_string_member(params, "path"), NULL);

		json_object_set_string_member(params, "path", whole);
	}
	answer = lrg_control_client_call(client, argv[1], params, &error);
	if (answer == NULL)
	{
		g_printerr("librecraftctl: %s\n", error->message);
		return EXIT_REFUSED;
	}
	print_json(answer);
	if (JSON_NODE_HOLDS_OBJECT(answer) && json_object_has_member(json_node_get_object(answer), "ok") &&
	    !json_object_get_boolean_member(json_node_get_object(answer), "ok"))
		return EXIT_REFUSED;
	return EXIT_SUCCESS;
}
