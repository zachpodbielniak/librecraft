/* test-ai.c - AI in the game's computers (0.87)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * No real AI is ever asked: this program is its own stand-in.  The service
 * starts it (CLAUDE_CODE_PATH) with the options it would give Claude Code;
 * it then writes what that program writes, and does what the question says:
 *
 *   SAY TEXT          answers [TEXT] (the question itself is on the screen too)
 *   CALL TOOL {JSON}  calls a tool of the game's and answers what it said
 *   LIST              answers the names of the tools it has
 *   LOOK              answers what it can see of the server's machine
 *   TOKEN             answers the token it was given
 *   FLOOD             never stops writing
 *   HANG              says nothing, for ever
 *   TWICE             goes through the game's door a second time
 */
#include "librecraft.h"
#include "../src/server/craft-server-private.h"
#include "craft-test-bot.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* ── the stand-in ────────────────────────────────────────────────────── */

typedef struct
{
	GSubprocess      *bridge;
	GDataInputStream *in;
	GOutputStream    *out;
	gint              id;
} Door;

/* starts the tool server the configuration names, as Claude Code would */
static gboolean
door_open(
	Door        *d,
	const gchar *config
){
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *game;
	JsonArray *args;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	guint i;

	if (!json_parser_load_from_file(parser, config, NULL))
		return FALSE;
	game = json_object_get_object_member(json_object_get_object_member(json_node_get_object(json_parser_get_root(parser)), "mcpServers"), "game");
	g_ptr_array_add(argv, (gpointer)json_object_get_string_member(game, "command"));
	args = json_object_get_array_member(game, "args");
	for (i = 0; i < json_array_get_length(args); i++)
		g_ptr_array_add(argv, (gpointer)json_array_get_string_element(args, i));
	g_ptr_array_add(argv, NULL);
	d->bridge = g_subprocess_newv((const gchar *const *)argv->pdata, G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE, NULL);
	if (d->bridge == NULL)
		return FALSE;
	d->in = g_data_input_stream_new(g_subprocess_get_stdout_pipe(d->bridge));
	d->out = g_subprocess_get_stdin_pipe(d->bridge);
	d->id = 0;
	return TRUE;
}

/* a request, and the answer to it (%NULL: the door is shut) */
static JsonObject *
door_ask(
	Door        *d,
	const gchar *method,
	const gchar *params
){
	g_autofree gchar *line = g_strdup_printf("{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"%s\",\"params\":%s}\n", ++d->id, method, params);

	if (!g_output_stream_write_all(d->out, line, strlen(line), NULL, NULL, NULL) || !g_output_stream_flush(d->out, NULL, NULL))
		return NULL;
	for (;;)
	{
		g_autofree gchar *back = g_data_input_stream_read_line(d->in, NULL, NULL, NULL);
		g_autoptr(JsonNode) node = (back != NULL) ? json_from_string(back, NULL) : NULL;

		if (back == NULL)
			return NULL;
		if (node != NULL && JSON_NODE_HOLDS_OBJECT(node) && json_object_get_int_member_with_default(json_node_get_object(node), "id", -1) == d->id)
			return json_node_dup_object(node);
	}
}

static gboolean
door_hello(
	Door *d
){
	static const gchar done[] = "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n";
	JsonObject *o = door_ask(d, "initialize", "{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{},\"clientInfo\":{\"name\":\"stand-in\",\"version\":\"1\"}}");
	gboolean ok = o != NULL && json_object_has_member(o, "result");

	g_clear_pointer(&o, json_object_unref);
	return ok && g_output_stream_write_all(d->out, done, sizeof(done) - 1, NULL, NULL, NULL) && g_output_stream_flush(d->out, NULL, NULL);
}

/* the names of the tools behind the door */
static gchar *
door_tools(
	Door *d
){
	JsonObject *o = door_ask(d, "tools/list", "{}");
	g_autoptr(GPtrArray) names = g_ptr_array_new();
	gchar *all;
	JsonObject *result = (o != NULL && json_object_has_member(o, "result")) ? json_object_get_object_member(o, "result") : NULL;
	JsonArray *list = (result != NULL && json_object_has_member(result, "tools")) ? json_object_get_array_member(result, "tools") : NULL;
	guint i;

	for (i = 0; list != NULL && i < json_array_get_length(list); i++)
		g_ptr_array_add(names, (gpointer)json_object_get_string_member(json_array_get_object_element(list, i), "name"));
	g_ptr_array_sort_values(names, (GCompareFunc)g_strcmp0);
	g_ptr_array_add(names, NULL);
	all = g_strjoinv(" ", (gchar **)names->pdata);
	g_clear_pointer(&o, json_object_unref);
	return all;
}

static gchar *
door_call(
	Door        *d,
	const gchar *tool,
	const gchar *args
){
	g_autofree gchar *params = g_strdup_printf("{\"name\":\"%s\",\"arguments\":%s}", tool, args);
	JsonObject *o = door_ask(d, "tools/call", params);
	JsonObject *result = (o != NULL && json_object_has_member(o, "result")) ? json_object_get_object_member(o, "result") : NULL;
	JsonArray *content = (result != NULL && json_object_has_member(result, "content")) ? json_object_get_array_member(result, "content") : NULL;
	gchar *text = NULL;

	if (content != NULL && json_array_get_length(content) > 0)
		text = g_strdup(json_object_get_string_member(json_array_get_object_element(content, 0), "text"));
	else
		text = g_strdup_printf("refused: %s", (o != NULL && json_object_has_member(o, "error"))
		                       ? json_object_get_string_member(json_object_get_object_member(o, "error"), "message") : "no answer");
	g_clear_pointer(&o, json_object_unref);
	return text;
}

/* one line of the program's stream */
static void
stand_in_says(
	const gchar *text
){
	g_autoptr(JsonNode) node = json_node_init_string(json_node_alloc(), text);
	g_autofree gchar *quoted = json_to_string(node, FALSE);

	g_print("{\"type\":\"assistant\",\"message\":{\"id\":\"m1\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"stub\",\"content\":"
	        "[{\"type\":\"text\",\"text\":%s}],\"stop_reason\":null,\"usage\":{\"input_tokens\":10,\"output_tokens\":1}},\"session_id\":\"s\"}\n", quoted);
	g_print("{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,\"num_turns\":1,\"result\":%s,\"session_id\":\"s\",\"stop_reason\":\"end_turn\","
	        "\"usage\":{\"input_tokens\":1000,\"output_tokens\":234,\"cache_read_input_tokens\":0,\"cache_creation_input_tokens\":0}}\n", quoted);
}

static gint
stand_in(
	gint    argc,
	gchar **argv
){
	g_autoptr(GInputStream) in = NULL;
	g_autoptr(GString) said = g_string_new(NULL);
	const gchar *config = NULL;
	g_autofree gchar *system = NULL;
	gchar buffer[4096];
	gssize n;
	gchar *what;
	gint i;

	for (i = 1; i + 1 < argc; i++)
	{
		if (g_strcmp0(argv[i], "--mcp-config") == 0)
			config = argv[i + 1];
		/* (the program's own instructions are replaced, not added to) */
		if (g_strcmp0(argv[i], "--system-prompt-file") == 0)
			g_file_get_contents(argv[i + 1], &system, NULL, NULL);
	}
	while ((n = read(STDIN_FILENO, buffer, sizeof(buffer))) > 0)
		g_string_append_len(said, buffer, n);
	if (said->len == 0)
		g_string_append(said, argv[argc - 1]);
	g_print("{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"s\",\"model\":\"stub\",\"tools\":[]}\n");
	/* what the foreman program asks (0.92), before anything a goal may say */
	if (strstr(said->str, "You are the foreman of a crew") != NULL)
	{
		Door d;
		g_autofree gchar *robots = NULL;
		g_autofree gchar *answer = NULL;
		gchar id[17] = "";
		gchar other[17] = "none";

		memset(&d, 0, sizeof(d));
		if (config != NULL && door_open(&d, config) && door_hello(&d))
			robots = door_call(&d, "my_robots", "{}");
		if (robots != NULL && strlen(robots) > 16)
		{
			/* the first run of sixteen hex digits: of the accepted plan once there
			 * is one, as the list may come in another order the next time */
			const gchar *accepted = strstr(said->str, "The plan, which I accepted:");
			const gchar *c;

			for (c = (accepted != NULL) ? accepted : robots; *c != '\0' && *id == '\0'; c++)
				if (strspn(c, "0123456789abcdef") >= 16)
					g_strlcpy(id, c, sizeof(id));
			/* and another robot's, if there is one: it is not wanted */
			for (c = strchr(robots, '\n'); c != NULL && *c != '\0'; c++)
				if (strspn(c, "0123456789abcdef") >= 16)
				{
					g_strlcpy(other, c, sizeof(other));
					break;
				}
		}
		if (strstr(said->str, "Load and start nothing yet") != NULL)
			answer = g_strdup_printf("1. %s goes up and down.\nIt may run out of battery. Robot %s stays off.", id, other);
		else if (strstr(said->str, "load it with load_robot") != NULL)
		{
			g_autofree gchar *args = g_strdup_printf("{\"robot\":\"%s\",\"name\":\"crew.lua\",\"text\":\"while true do robot.up() robot.down() end\","
			                                         "\"mode\":4,\"label\":\"crew\"}", id);

			answer = door_call(&d, "load_robot", args);
		}
		else
			answer = g_strdup("It goes up and down.");
		stand_in_says(answer);
	}
	else if ((what = strstr(said->str, "SAY ")) != NULL)
		{
		g_autofree gchar *back = g_strdup_printf("[%s]", g_strchomp(what + 4));

		stand_in_says(back);
	}
	else if (strstr(said->str, "LONG") != NULL)
	{
		g_autoptr(GString) out = g_string_new(NULL);

		while (out->len < 1200)
			g_string_append(out, "on and on ");
		g_string_append(out, "FINIS");
		stand_in_says(out->str);
	}
	else if (strstr(said->str, "HANG") != NULL)
		sleep(600);
	else if (strstr(said->str, "FLOOD") != NULL)
	{
		for (;;)
			g_print("{\"type\":\"assistant\",\"message\":{\"id\":\"m\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"stub\",\"content\":"
			        "[{\"type\":\"text\",\"text\":\"all work and no play \"}],\"stop_reason\":null},\"session_id\":\"s\"}\n");
	}
	else if (strstr(said->str, "TOKEN") != NULL)
	{
		g_autofree gchar *back = g_strdup_printf("token %s", g_getenv("CLAUDE_CODE_OAUTH_TOKEN") != NULL ? g_getenv("CLAUDE_CODE_OAUTH_TOKEN") : "none");

		stand_in_says(back);
	}
	else if (strstr(said->str, "LOOK") != NULL)
	{
		g_autoptr(GString) out = g_string_new(NULL);
		g_autoptr(GDir) here = g_dir_open(".", 0, NULL);
		guint files = 0;
		gboolean strict = FALSE;
		gboolean own = FALSE;
		gboolean bash = FALSE;

		while (here != NULL && g_dir_read_name(here) != NULL)
			files++;
		for (i = 1; i < argc; i++)
		{
			strict = strict || g_strcmp0(argv[i], "--strict-mcp-config") == 0;
			own = own || (g_strcmp0(argv[i], "--setting-sources") == 0 && i + 1 < argc && g_strcmp0(argv[i + 1], "local") == 0);
			bash = bash || (g_strcmp0(argv[i], "--disallowedTools") == 0 && i + 1 < argc && strstr(argv[i + 1], "Bash") != NULL);
		}
		g_string_append_printf(out, "files %u secret %s strict %d own %d nobash %d system %d", files, g_getenv("CRAFT_SECRET") != NULL ? "seen" : "hidden",
		                       strict, own, bash, system != NULL && strstr(system, "librecraft") != NULL);
		stand_in_says(out->str);
	}
	else
	{
		Door d;
		g_autofree gchar *text = NULL;

		memset(&d, 0, sizeof(d));
		if (config == NULL || !door_open(&d, config) || !door_hello(&d))
			text = g_strdup("no door");
		else if (strstr(said->str, "TWICE") != NULL)
		{
			Door second;
			g_autofree gchar *again = NULL;

			memset(&second, 0, sizeof(second));
			if (door_open(&second, config) && door_hello(&second))
				again = door_tools(&second);
			text = g_strdup_printf("second: [%s]", again != NULL ? again : "");
		}
		else if ((what = strstr(said->str, "CALL ")) != NULL)
		{
			g_auto(GStrv) parts = g_strsplit(what + 5, " ", 2);

			g_strchomp(parts[1] != NULL ? parts[1] : parts[0]);
			text = door_call(&d, parts[0], parts[1] != NULL ? parts[1] : "{}");
		}
		else
			text = door_tools(&d);
		stand_in_says(text);
	}
	return 0;
}

/* ── a world with a little compute in it ─────────────────────────────── */

typedef struct
{
	gchar                 *dir;
	CraftConfig           *config;
	CraftServer           *server;
	CraftItemRegistry     *items;
	LrgVoxelBlockRegistry *blocks;
	Bot                   *bot;
	gint                   x;
	gint                   z;
} World;

#define BLOCK(name) lrg_voxel_block_registry_lookup(w->blocks, (name))
#define ITEM(name)  craft_item_registry_lookup(w->items, (name))
#define AT(dx, y)   bot_block(w->bot, w->x + (dx), (y), w->z)

/* tiers a workstation's 10 TF reaches, and nothing to wait for */
static const gchar tiers_yaml[] =
	"tiers:\n"
	"  - { name: \"Tiny\", gpu: 1, provider: claude-code, model: haiku, effort: low, jobs: 1, words: 400, cost: %d, tools: %s }\n"
	"  - { name: \"Huge\", gpu: 5000, provider: claude-code, model: opus, effort: high, jobs: 8, words: 4000, cost: 0, tools: build, free: true }\n";

typedef struct
{
	const gchar *tools;       /* what the tier may */
	gint         requests;    /* a player's day; 0: no limit */
	gboolean     off;
	gint         tokens;      /* a player's day; 0: no limit */
	gboolean     token;       /* a folder of its own, with a token */
	gint         cost;        /* TF-seconds for 1000 tokens; 0: 5 */
	gboolean     quick;       /* hours of a second, for mining and leases */
} Setup;

static void
world_setup(
	World         *w,
	gconstpointer  data
){
	const Setup *how = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *tiers = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *text = g_strdup_printf(tiers_yaml, how->cost > 0 ? how->cost : 5, how->tools);

	g_setenv("CLAUDE_CODE_PATH", self, TRUE);
	g_setenv("CRAFT_SECRET", "the owner's", TRUE);
	g_unsetenv("ANTHROPIC_API_KEY");
	g_unsetenv("ANTHROPIC_AUTH_TOKEN");
	w->dir = bot_tmp_dir();
	tiers = g_strconcat(w->dir, "-tiers", NULL);
	file = g_build_filename(tiers, "ai.yaml", NULL);
	/* (nothing here looks at the login of whoever runs the tests) */
	g_setenv("CLAUDE_CONFIG_DIR", tiers, TRUE);
	g_mkdir_with_parents(tiers, 0700);
	g_assert_true(g_file_set_contents(file, text, -1, NULL));
	w->config = craft_config_new();
	if (how->token)
	{
		g_autofree gchar *secret = g_build_filename(tiers, "token", NULL);

		g_assert_true(g_file_set_contents(secret, "abc123\n", -1, NULL));
		craft_config_set_string(w->config, "server.ai.claude_home", tiers, NULL);
	}
	craft_config_set_string(w->config, "server.world.generator", "flat", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	/* (a storm burnt the workstation out that answers) */
	craft_config_set_boolean(w->config, "server.weather.enabled", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	craft_config_set_boolean(w->config, "server.computers.need_power", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.ai.enabled", !how->off, NULL);
	craft_config_set_string(w->config, "server.ai.tiers_directory", tiers, NULL);
	craft_config_set_int(w->config, "server.ai.player_requests_per_day", how->requests, NULL);
	craft_config_set_int(w->config, "server.ai.player_tokens_per_day", how->tokens, NULL);
	if (how->quick)
	{
		static const gchar *const ops[] = { "Ann", NULL };

		craft_config_set_int(w->config, "server.librecoin.hour_seconds", 1, NULL);
		/* (she builds on Mars by command) */
		craft_config_set_string_list(w->config, "server.access.operators", (const gchar *const *)ops, NULL);
	}
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->blocks = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->blocks, NULL, NULL);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->inv_updates > 0);
	w->x = (gint)floor(w->bot->spawn[0]);
	w->z = (gint)floor(w->bot->spawn[2]);
	BOT_WAIT(w->bot, AT(1, 64) > 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->bot->spawn[0], 65.0, w->bot->spawn[2],
	                                         0.0, 0.0, TRUE));
	bot_pump(w->bot, 100);
}

static void
world_teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->blocks);
	bot_rm_rf(w->dir);
	{
		g_autofree gchar *tiers = g_strconcat(w->dir, "-tiers", NULL);

		bot_rm_rf(tiers);
	}
	g_free(w->dir);
}

static void
command(
	World       *w,
	const gchar *line
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 150);
}

static void
commandf(
	World       *w,
	const gchar *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
commandf(
	World       *w,
	const gchar *format,
	...
){
	g_autofree gchar *line = NULL;
	va_list args;

	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	command(w, line);
}


/* opens the computer at @dx and types @line */
static void
typed(
	World       *w,
	gint         dx,
	const gchar *line
){
	commandf(w, "/use %d 65 %d", w->x + dx, w->z);
	BOT_WAIT(w->bot, g_strcmp0(w->bot->container_kind, "computer") == 0);
	commandf(w, "/type %d 65 %d %s", w->x + dx, w->z, line);
}

static gboolean
shows(
	World       *w,
	const gchar *text
){
	g_autoptr(GVariant) term = (w->bot->container_props != NULL) ? g_variant_lookup_value(w->bot->container_props, "term", G_VARIANT_TYPE("as")) : NULL;
	gsize i;

	for (i = 0; term != NULL && i < g_variant_n_children(term); i++)
	{
		const gchar *line;

		g_variant_get_child(term, i, "&s", &line);
		if (strstr(line, text) != NULL)
			return TRUE;
	}
	return FALSE;
}

/* waits for @text on the open screen; what is there instead is shown when it does not come */
static void
expect(
	World       *w,
	const gchar *text
){
	guint i;

	for (i = 0; i < 400 && !shows(w, text); i++)
		bot_pump(w->bot, 25);
	if (!shows(w, text))
	{
		g_autoptr(GVariant) term = (w->bot->container_props != NULL) ? g_variant_lookup_value(w->bot->container_props, "term", NULL) : NULL;
		g_autofree gchar *all = (term != NULL) ? g_variant_print(term, FALSE) : g_strdup("no window");

		g_printerr("waited for \"%s\": %s\n", text, all);
	}
	g_assert_true(shows(w, text));
}

/* @block of the player's own at (@dx, @dz) */
static void
own(
	World       *w,
	gint         dx,
	gint         dz,
	const gchar *block
){
	guint i;

	commandf(w, "/give Hero %s 1", block);
	BOT_WAIT(w->bot, bot_count(w->bot, ITEM(block)) > 0);
	for (i = 0; i < 9 && (w->bot->inv[i].item != ITEM(block) || w->bot->inv[i].count == 0); i++)
		;
	g_assert_cmpuint(i, <, 9);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + dx, 65, w->z + dz, BLOCK(block)));
	BOT_WAIT(w->bot, bot_block(w->bot, w->x + dx, 65, w->z + dz) == BLOCK(block));
}

/* electricity for the workstation at 4 */
static void
power(
	World *w
){
	commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x + 4, w->z + 1, w->x + 4, w->z + 1);
	commandf(w, "/fill %d 65 %d %d 65 %d small_generator", w->x + 4, w->z + 2, w->x + 4, w->z + 2);
	bot_pump(w->bot, 300);
	commandf(w, "/put %d 65 %d gasoline_canister 8", w->x + 4, w->z + 2);
}

/* a computer at 2, a workstation at 4, and a cable between them */
static void
office(
	World *w
){
	own(w, 3, 0, "network_cable");
	own(w, 2, 0, "computer");
	own(w, 4, 0, "workstation");
	power(w);
	/* it says so once a second */
	bot_pump(w->bot, 2500);
}

/* asks, and waits for @answer (blanks aside: the screen wraps) */
static gboolean
answers(
	World       *w,
	const gchar *answer
){
	g_autofree gchar *want = NULL;
	g_auto(GStrv) words = g_strsplit(answer, " ", -1);
	guint tries;

	want = g_strjoinv("", words);
	for (tries = 0; tries < 1600; tries++)
	{
		g_autoptr(GVariant) term = (w->bot->container_props != NULL) ? g_variant_lookup_value(w->bot->container_props, "term", G_VARIANT_TYPE("as")) : NULL;
		g_autoptr(GString) all = g_string_new(NULL);
		gsize i;

		for (i = 0; term != NULL && i < g_variant_n_children(term); i++)
		{
			const gchar *line;
			const gchar *c;

			g_variant_get_child(term, i, "&s", &line);
			for (c = line; *c != '\0'; c++)
				if (*c != ' ')
					g_string_append_c(all, *c);
		}
		if (strstr(all->str, want) != NULL)
			return TRUE;
		if (tries == 1599)
			g_printerr("waited for \"%s\": %s\n", want, all->str);
		bot_pump(w->bot, 25);
	}
	return FALSE;
}

/* the prompt is back: what is typed while a program runs is that program's */
static void
prompt(
	World *w
){
	guint tries;

	for (tries = 0; tries < 200; tries++)
	{
		g_autoptr(GVariant) term = (w->bot->container_props != NULL) ? g_variant_lookup_value(w->bot->container_props, "term", G_VARIANT_TYPE("as")) : NULL;
		gsize i;

		for (i = (term != NULL) ? g_variant_n_children(term) : 0; i > 0; i--)
		{
			g_autofree gchar *line = NULL;

			g_variant_get_child(term, i - 1, "s", &line);
			g_strstrip(line);
			if (*line == '\0')
				continue;
			if (g_strcmp0(line, ">") == 0)
				return;
			break;
		}
		bot_pump(w->bot, 25);
	}
}

static void
ask(
	World       *w,
	const gchar *question,
	const gchar *answer
){
	typed(w, 2, "clear");
	prompt(w);
	commandf(w, "/type %d 65 %d ai %s", w->x + 2, w->z, question);
	g_assert_true(answers(w, answer));
	prompt(w);
}

/* an answer, and what it cost the day */
static void
test_say(
	World         *w,
	gconstpointer  data
){
	(void)data;
	office(w);
	ask(w, "info", "Tiny, on 10 TF from 1 machine");
	ask(w, "SAY good morning", "[good morning]");
	command(w, "/ai usage");
	/* 1000 read and 234 written, as the program said */
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "hero: 1 requests, 1234 tokens"));
	ask(w, "SAY and good night", "[and good night]");
	command(w, "/ai usage");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "hero: 2 requests, 2468 tokens"));
}

/* the program sees nothing of the machine it runs on */
static void
test_confined(
	World         *w,
	gconstpointer  data
){
	(void)data;
	office(w);
	ask(w, "LOOK", "files 0 secret hidden strict 1 own 1 nobash 1 system 1");
	/* its folder and the door are gone with the answer */
	bot_pump(w->bot, 300);
	{
		g_autoptr(GDir) run = g_dir_open(g_get_user_runtime_dir(), 0, NULL);
		const gchar *name;
		guint inside = 0;

		while (run != NULL && (name = g_dir_read_name(run)) != NULL)
			if (g_str_has_prefix(name, "librecraft-ai-"))
			{
				g_autofree gchar *path = g_build_filename(g_get_user_runtime_dir(), name, NULL);
				GStatBuf st;

				if (g_stat(path, &st) == 0)
					g_assert_cmpuint(st.st_mode & 0077, ==, 0);
				inside++;
			}
		g_assert_cmpuint(inside, >=, 1);
	}
}

/* the tools a tier has, and no more; one caller through the door */
static void
test_tools(
	World         *w,
	gconstpointer  data
){
	(void)data;
	office(w);
	ask(w, "LIST", "docs list_files load_robot look my_computers my_land my_machines my_robots my_storage read_file read_screen recipe robot_screen write_file");
	ask(w, "TWICE", "second: []");
	/* what is not on the list is refused too */
	ask(w, "CALL switch_machine {\"x\":0,\"y\":0,\"z\":0,\"on\":true}", "refused:");
}

/* files, programs, recipes */
static void
test_code(
	World         *w,
	gconstpointer  data
){
	(void)data;
	office(w);
	ask(w, "CALL write_file {\"path\":\"hi.lua\",\"text\":\"print(6*7)\"}", "written: 10 bytes. It compiles.");
	typed(w, 2, "clear");
	typed(w, 2, "hi");
	expect(w, "42");
	ask(w, "CALL read_file {\"path\":\"hi.lua\"}", "print(6*7)");
	ask(w, "CALL write_file {\"path\":\"bad.lua\",\"text\":\"print(\"}", "But it does not compile: bad.lua:1:");
	/* nothing that starts by itself, nothing outside its own files */
	ask(w, "CALL write_file {\"path\":\"startup.lua\",\"text\":\"x\"}", "that file runs by itself");
	ask(w, "CALL write_file {\"path\":\"a/../startup.lua\",\"text\":\"x\"}", "that file runs by itself");
	ask(w, "CALL read_file {\"path\":\"../../level.yaml\"}", "outside the computer");
	ask(w, "CALL docs {\"topic\":\"../ai\"}", "topics: lua");
	ask(w, "CALL docs {\"topic\":\"net\"}", "net.request(");
	ask(w, "CALL recipe {\"item\":\"stick\"}", "4 stick");
	/* a box so large that its size is no number any more */
	ask(w, "CALL look {\"x0\":-30000000,\"y0\":-4096,\"z0\":-30000000,\"x1\":30000000,\"y1\":4096,\"z1\":30000000}", "at most 4096 blocks");
	/* a file of the server's is no file here */
	ask(w, "SAY @/etc/passwd", "/etc/passwd]");
	g_assert_false(shows(w, "[@"));
	/* the ai program knows whether there is a new file */
	ask(w, "write tool.lua SAY nothing", "Nothing was saved.");
}

/* another computer of the player's, over the net */
static void
test_other_computer(
	World         *w,
	gconstpointer  data
){
	(void)data;
	office(w);
	own(w, 3, 1, "computer");
	bot_pump(w->bot, 1500);
	commandf(w, "/use %d 65 %d", w->x + 3, w->z + 1);
	commandf(w, "/type %d 65 %d ip name lab", w->x + 3, w->z + 1);
	bot_pump(w->bot, 500);
	ask(w, "CALL my_computers {}", "lab: computer at");
	ask(w, "CALL write_file {\"computer\":\"lab\",\"path\":\"n.lua\",\"text\":\"print(12*12)\"}", "It compiles.");
	ask(w, "CALL run_program {\"computer\":\"lab\",\"command\":\"n\"}", "typed.");
	ask(w, "CALL read_screen {\"computer\":\"lab\"}", "144");
	/* not the one that is busy answering, and none that is not there */
	ask(w, "CALL run_program {\"command\":\"n\"}", "busy with your own answer");
	ask(w, "CALL read_file {\"computer\":\"ann\",\"path\":\"x\"}", "no computer of that name");
}

/* somebody else at the keyboard */
static void
test_stranger(
	World         *w,
	gconstpointer  data
){
	Bot *ann;

	(void)data;
	office(w);
	ask(w, "CALL my_storage {}", "0 chests");
	ann = bot_join(w->server, "Ann");
	BOT_WAIT(ann, ann->id != 0);
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->bot->spawn[0], 65.0, w->bot->spawn[2] + 1.0, 0.0, 0.0, TRUE));
	bot_pump(ann, 200);
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", w->x + 2, 65, w->z));
	BOT_WAIT(ann, g_strcmp0(ann->container_kind, "computer") == 0);
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_COMPUTER_INPUT, "(ss)", "paste", "ai SAY hello"));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_COMPUTER_INPUT, "(ss)", "key", "enter"));
	g_assert_true(answers(w, "only hero may ask the AI here"));
	prompt(w);
	/* the owner again: but Ann may have left something there */
	ask(w, "SAY hello again", "/net trust computer says you have looked");
	command(w, "/ai usage");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "hero:"));
	g_assert_false(bot_chat_contains(w->bot, "ann:"));
	command(w, "/net trust computer");
	ask(w, "CALL my_storage {}", "0 chests");
	bot_free(ann);
}

/* what a computer with somebody else's programs sends another one is theirs too */
static void
test_passed_on(
	World         *w,
	gconstpointer  data
){
	Bot *ann;

	(void)data;
	office(w);
	own(w, 3, 1, "computer");
	bot_pump(w->bot, 1500);
	commandf(w, "/use %d 65 %d", w->x + 3, w->z + 1);
	commandf(w, "/type %d 65 %d ip name lab", w->x + 3, w->z + 1);
	bot_pump(w->bot, 500);
	ask(w, "CALL my_storage {}", "0 chests");
	ann = bot_join(w->server, "Ann");
	BOT_WAIT(ann, ann->id != 0);
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->bot->spawn[0], 65.0, w->bot->spawn[2] + 1.0, 0.0, 0.0, TRUE));
	bot_pump(ann, 200);
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", w->x + 3, 65, w->z + 1));
	BOT_WAIT(ann, g_strcmp0(ann->container_kind, "computer") == 0);
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_COMPUTER_INPUT, "(ss)", "paste", "= net.remote(\"put\", \"computer\", \"x.lua\", \"ai.start('mine')\")"));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_COMPUTER_INPUT, "(ss)", "key", "enter"));
	bot_pump(ann, 2500);
	typed(w, 2, "clear");
	prompt(w);
	typed(w, 2, "ls");
	expect(w, "x.lua");
	ask(w, "SAY hello", "/net trust computer says you have looked");
	bot_free(ann);
}

/* a personal login answers the server's owner alone */
static void
test_personal(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *path = g_build_filename(g_getenv("CLAUDE_CONFIG_DIR"), ".claude.json", NULL);

	(void)data;
	office(w);
	g_assert_true(g_file_set_contents(path, "{\"oauthAccount\":{\"emailAddress\":\"somebody@example.invalid\"}}", -1, NULL));
	ask(w, "SAY mine", "[mine]");
	craft_server_set_owner(w->server, "Somebody");
	ask(w, "SAY yours", "set up for its owner alone");
	/* no file that says so is no proof that there is no account */
	g_assert_cmpint(g_unlink(path), ==, 0);
	ask(w, "SAY yours", "set up for its owner alone");
	command(w, "/ai usage");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "hero: 1 requests"));
	/* with a key there is no account to tell of */
	g_setenv("ANTHROPIC_API_KEY", "none", TRUE);
	ask(w, "SAY anyone", "[anyone]");
	g_unsetenv("ANTHROPIC_API_KEY");
	craft_server_set_owner(w->server, "Hero");
}

/* a folder of its own with a token in it answers everybody */
static void
test_token(
	World         *w,
	gconstpointer  data
){
	(void)data;
	office(w);
	craft_server_set_owner(w->server, "Somebody");
	ask(w, "TOKEN", "token abc123");
	craft_server_set_owner(w->server, "Hero");
}

/* what the tools read counts, also when the question is stopped before its end */
static void
test_dear(
	World         *w,
	gconstpointer  data
){
	(void)data;
	office(w);
	typed(w, 2, "= fs.write(\"big.txt\", (\"0123456789\"):rep(2400), false)");
	bot_pump(w->bot, 300);
	/* 6 000 to begin with, 400 set aside for the answer, 6 000 for the file: over 12 000 */
	ask(w, "CALL read_file {\"path\":\"big.txt\"}", "the network is congested today");
}

/* a program that never stops, one that never starts, and Ctrl+T */
static void
test_wild(
	World         *w,
	gconstpointer  data
){
	(void)data;
	office(w);
	ask(w, "FLOOD", "as long as this model's answers get");
	typed(w, 2, "clear");
	typed(w, 2, "ai HANG");
	bot_pump(w->bot, 1500);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_COMPUTER_INPUT, "(ss)", "terminate", ""));
	g_assert_true(answers(w, "stopped"));
	/* its place is free again */
	ask(w, "SAY still here", "[still here]");
	/* and the server can stop in the middle of one (world_teardown()) */
	typed(w, 2, "ai HANG");
	bot_pump(w->bot, 1000);
}

/* no compute, no answer; and none once it is gone */
static void
test_compute(
	World         *w,
	gconstpointer  data
){
	(void)data;
	own(w, 2, 0, "computer");
	bot_pump(w->bot, 1500);
	ask(w, "SAY hello", "an AI needs 1 TF of graphics compute; this computer reaches 0 TF of yours");
	/* a workstation it is not joined to is no use */
	own(w, 4, 0, "workstation");
	power(w);
	bot_pump(w->bot, 1500);
	ask(w, "SAY hello", "reaches 0 TF of yours");
	own(w, 3, 0, "network_cable");
	bot_pump(w->bot, 2500);
	ask(w, "SAY hello", "[hello]");
}

/* (0.90) somebody else's workstation, leased: it answers while the lease
 * lasts, and a question begun under it gets nothing once it is over */
static void
test_leased(
	World         *w,
	gconstpointer  data
){
	Bot *bob;

	(void)data;
	office(w);
	bob = bot_join(w->server, "Bob");
	BOT_WAIT(bob, bob->id != 0);
	commandf(w, "/own %d 65 %d Bob", w->x + 4, w->z);
	bot_pump(w->bot, 2500);
	ask(w, "SAY hello", "reaches 0 TF of yours");
	bot_send(bob, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/compute let 10 1"));
	BOT_WAIT(bob, bot_chat_contains(bob, "Offer 1: 10 TF"));
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Hero", 100, "granted", NULL));
	command(w, "/compute lease 1 10");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "10 TF of Bob's"));
	bot_pump(w->bot, 1500);
	ask(w, "info", "Tiny, on 10 TF from 1 machine");
	ask(w, "SAY hello", "[hello]");
	/* 300 tokens are 15 seconds of 10 TF here */
	typed(w, 2, "clear");
	prompt(w);
	typed(w, 2, "ai LONG");
	bot_pump(w->bot, 4000);
	g_assert_true(shows(w, "on and on"));
	g_assert_false(shows(w, "FINIS"));
	command(w, "/compute end 2");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "The lease is over"));
	bot_pump(w->bot, 20000);
	g_assert_false(shows(w, "FINIS"));
	bot_free(bob);
}

/* a merchant beside the player */
static void
stall(
	World *w
){
	guint i;

	commandf(w, "/fill %d 65 %d %d 65 %d trade_stall 513", w->x, w->z + 3, w->x, w->z + 3);
	for (i = 0; i < 400; i++)
	{
		GHashTableIter iter;
		gpointer v;
		gboolean there = FALSE;

		g_hash_table_iter_init(&iter, w->bot->entities);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			there = there || g_strcmp0(v, "trader_merchant") == 0;
		if (there)
			break;
		bot_pump(w->bot, 25);
	}
}

/* (0.92) a trader who answers, remembers, and can do nothing but talk */
static void
test_talk(
	World         *w,
	gconstpointer  data
){
	(void)data;
	stall(w);
	/* no compute: what they always say */
	command(w, "/talk SAY good day");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Are you buying?"));
	office(w);
	/* (one of their computers has to run: that is what reaches the racks) */
	typed(w, 2, "clear");
	bot_pump(w->bot, 1500);
	command(w, "/talk SAY good day");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "The trader: [good day Answer as yourself.]"));
	/* the second time it is told what was said the first */
	/* (a line a second is taken) */
	bot_pump(w->bot, 1200);
	command(w, "/talk and how are you");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Now the player says: and how are you Answer as yourself.]"));
	g_assert_false(bot_chat_contains(w->bot, "0 chests"));
	/* they are told what they deal in, and make nothing up (0.93.2) */
	{
		gboolean met = FALSE;
		guint i;
		guint k;

		for (i = 0; i < w->server->regions->len; i++)
		{
			CraftTickRegion *region = g_ptr_array_index(w->server->regions, i);

			for (k = 0; k < region->entities->len; k++)
			{
				CraftEntity *e = g_ptr_array_index(region->entities, k);
				g_autofree gchar *goods = CRAFT_IS_MERCHANT(e) ? craft_trade_goods(w->server, CRAFT_TRADER(e)) : NULL;

				if (goods == NULL)
					continue;
				met = TRUE;
				g_assert_nonnull(strstr(goods, "You sell: ruby, 1 for 40 coins; "));
				g_assert_nonnull(strstr(goods, "You buy: "));
			}
		}
		g_assert_true(met);
	}
}

/* nobody who only talks gets at a tool */
static void
test_talk_tools(
	World         *w,
	gconstpointer  data
){
	(void)data;
	stall(w);
	office(w);
	typed(w, 2, "clear");
	bot_pump(w->bot, 1500);
	/* the stand-in says the names of the tools it has: none */
	command(w, "/talk what can you do for me");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "The trader: "));
	g_assert_true(bot_chat_contains(w->bot, "I lost my thread"));
	g_assert_false(bot_chat_contains(w->bot, "my_storage"));
	/* a computer's question does */
	ask(w, "what can you do for me", "my_storage");
}

/* (0.92) a crew of one: planned, accepted, loaded, started, and stopped when
 * its battery budget is gone, whatever the AI thinks of it */
static void
test_foreman(
	World         *w,
	gconstpointer  data
){
	guint16 item = ITEM("worker_robot");
	guint i;

	(void)data;
	office(w);
	command(w, "/give Hero worker_robot 1");
	BOT_WAIT(w->bot, bot_count(w->bot, item) == 1);
	for (i = 0; i < 9 && w->bot->inv[i].item != item; i++)
		;
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->bot->spawn[0], 65.0, w->bot->spawn[2], 180.0, -40.0, TRUE));
	bot_pump(w->bot, 100);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
	BOT_WAIT(w->bot, bot_count(w->bot, item) == 0);
	typed(w, 2, "= #ai.robots() .. ' robots ' .. ai.robots()[1].capacity");
	expect(w, "1 robots 200");
	typed(w, 2, "= ai.crew('stop', 'ffffffffffffffff')");
	expect(w, "no such robot");
	/* no is no */
	typed(w, 2, "clear");
	prompt(w);
	typed(w, 2, "foreman -b 3 go up and down");
	expect(w, "Go ahead?");
	g_assert_true(shows(w, "goes up and down"));
	commandf(w, "/type %d 65 %d no", w->x + 2, w->z);
	expect(w, "Nothing was done.");
	/* a second robot the plan only speaks of is not in the crew (0.93.2) */
	commandf(w, "/summon worker_robot %d 65 %d 0", w->x - 3, w->z - 3);
	bot_pump(w->bot, 400);
	typed(w, 2, "= #ai.robots() .. ' robots now'");
	expect(w, "2 robots now");
	typed(w, 2, "clear");
	prompt(w);
	typed(w, 2, "foreman -b 3 go up and down");
	expect(w, "Go ahead?");
	commandf(w, "/type %d 65 %d yes", w->x + 2, w->z);
	expect(w, "1 at work");
	for (i = 0; i < 1600 && !shows(w, "budget is used up"); i++)
		bot_pump(w->bot, 25);
	g_assert_true(shows(w, "budget is used up"));
	prompt(w);
	typed(w, 2, "= ai.robots()[1].on and 'still on' or 'it stands still'");
	expect(w, "it stands still");
}

/* ── all of it, once ─────────────────────────────────────────────────── */

/* a block at (dx, dz) of the player's place, whose it is then */
static void
put(
	World       *w,
	gint         dx,
	gint         dz,
	gint         ex,
	const gchar *block,
	gboolean     own_it
){
	commandf(w, "/fill %d 65 %d %d 65 %d %s", w->x + dx, w->z + dz, w->x + ex, w->z + dz, block);
	if (own_it)
		commandf(w, "/own %d 65 %d", w->x + dx, w->z + dz);
}

/* a reactor at (dx, dz) with something to burn */
static void
reactor(
	World *w,
	gint   dx,
	gint   dz
){
	put(w, dx, dz, dx, "portable_reactor", FALSE);
	commandf(w, "/put %d 65 %d enriched_uranium 4 0", w->x + dx, w->z + dz);
}

static void
says_so(
	World       *w,
	Bot         *b,
	const gchar *line,
	const gchar *answer
){
	guint i;

	g_ptr_array_set_size(b->chat, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 150);
	for (i = 0; i < 200 && !bot_chat_contains(b, answer); i++)
		bot_pump(b, 25);
	if (!bot_chat_contains(b, answer))
		for (i = 0; i < b->chat->len; i++)
			g_printerr("%s: %s\n", line, (const gchar *)g_ptr_array_index(b->chat, i));
	g_assert_true(bot_chat_contains(b, answer));
}

/* waits until the player's racks have more (or, @more FALSE, none) */
static void
has_compute(
	World    *w,
	gboolean  more
){
	CraftComputeTotals have;
	guint i;

	for (i = 0; i < 400; i++)
	{
		craft_compute_totals(w->server, "hero", &have);
		if ((have.gpu > 0.0) == more)
			return;
		bot_pump(w->bot, 25);
	}
	g_assert_not_reached();
}

/*
 * The plan's play-through: a rack built and filled, overheated and reset;
 * two buildings joined by two fibres, one cut, then the other; a peer; the
 * AI; compute leased to a player on Mars; mining; a dealer.
 */
static void
test_everything(
	World         *w,
	gconstpointer  data
){
	static const struct { const gchar *item; guint unit; } gear[] = { { "server_cpu_1", 0 }, { "server_gpu_2", 5 }, { "server_gpu_3", 12 } };
	Bot *ann;
	guint i;

	(void)data;
	/* 1. a rack, its electricity, and three levels of servers put in by hand */
	put(w, 3, 0, 3, "rack_full", TRUE);
	put(w, 3, -1, 17, "cable", FALSE);
	reactor(w, 2, -1);
	for (i = 0; i < G_N_ELEMENTS(gear); i++)
	{
		guint slot;

		commandf(w, "/give Hero %s 1", gear[i].item);
		BOT_WAIT(w->bot, bot_count(w->bot, ITEM(gear[i].item)) == 1);
		for (slot = 0; slot < 9 && w->bot->inv[slot].item != ITEM(gear[i].item); slot++)
			;
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", slot));
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_RACK_USE, "(iiiyb)", w->x + 3, 65, w->z, (guchar)gear[i].unit, FALSE));
		BOT_WAIT(w->bot, bot_count(w->bot, ITEM(gear[i].item)) == 0);
	}
	has_compute(w, TRUE);
	/* 2. too hot: it switches itself off, and stays off until it is told */
	commandf(w, "/compute heat %d 65 %d 95", w->x + 3, w->z);
	has_compute(w, FALSE);
	commandf(w, "/compute heat %d 65 %d 25", w->x + 3, w->z);
	bot_pump(w->bot, 1500);
	has_compute(w, FALSE);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", w->x + 3, 65, w->z));
	BOT_WAIT(w->bot, g_strcmp0(w->bot->container_kind, "rack") == 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "reset", ""));
	has_compute(w, TRUE);
	/* 3. another building, two fibres to it */
	put(w, 2, 0, 2, "computer", TRUE);
	put(w, 4, 0, 5, "network_cable", FALSE);
	put(w, 6, 0, 6, "network_gateway", TRUE);
	put(w, 7, 0, 16, "fibre_line", FALSE);
	put(w, 17, 0, 17, "network_gateway", TRUE);
	put(w, 18, 0, 18, "network_cable", FALSE);
	put(w, 19, 0, 19, "computer", TRUE);
	put(w, 5, 1, 5, "network_gateway", TRUE);
	put(w, 4, 1, 4, "cable", FALSE);
	reactor(w, 3, 1);
	put(w, 5, 2, 18, "fibre_line", FALSE);
	put(w, 18, 1, 18, "network_gateway", TRUE);
	put(w, 19, 1, 19, "cable", FALSE);
	reactor(w, 20, 1);
	/* (a window closes when one stands too far from it) */
	commandf(w, "/tp %d.5 65 %d.5", w->x + 19, w->z + 3);
	bot_pump(w->bot, 500);
	typed(w, 19, "ip name far");
	bot_pump(w->bot, 2500);
	commandf(w, "/tp %d.5 65 %d.5", w->x, w->z + 3);
	bot_pump(w->bot, 500);
	typed(w, 2, "ping far");
	expect(w, "answer from far");
	put(w, 10, 0, 10, "air", FALSE);
	bot_pump(w->bot, 1500);
	typed(w, 2, "clear");
	prompt(w);
	typed(w, 2, "ping far");
	expect(w, "answer from far");
	prompt(w);
	put(w, 10, 2, 10, "air", FALSE);
	bot_pump(w->bot, 1500);
	typed(w, 2, "clear");
	prompt(w);
	typed(w, 2, "ping far");
	bot_pump(w->bot, 3000);
	g_assert_false(shows(w, "answer from far"));
	put(w, 10, 0, 10, "fibre_line", FALSE);
	/* 4. a friend, who peers */
	ann = bot_join(w->server, "Ann");
	BOT_WAIT(ann, ann->id != 0 && ann->inv_updates > 0);
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/net peer ask Hero"));
	bot_pump(w->bot, 300);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/net peer accept Ann"));
	bot_pump(w->bot, 300);
	/* 5. the AI writes a program */
	typed(w, 2, "clear");
	bot_pump(w->bot, 1500);
	ask(w, "CALL write_file {\"path\":\"hi.lua\",\"text\":\"print(6*7)\"}", "hi.lua");
	typed(w, 2, "hi");
	expect(w, "42");
	/* 6. a dish here, one on Mars, and compute leased across */
	put(w, 18, -1, 18, "network_cable", FALSE);
	put(w, 17, -2, 17, "cable", FALSE);
	put(w, 18, -2, 18, "deep_space_dish", TRUE);
	command(w, "/summon relay_rocket");
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Ann", 500, "granted", NULL));
	{
		static const gchar *const there[] = {
			"/gamemode creative", "/tp 0.5 200 1600004.5", "", "", "/fill -6 149 1599996 6 149 1600006 concrete", "/fill -6 150 1599996 6 156 1600006 air",
			"/tp 0.5 151 1600004.5", "/fill -2 150 1600000 -2 150 1600000 deep_space_dish", "/fill -1 150 1600000 0 150 1600000 network_cable",
			"/fill 1 150 1600000 1 150 1600000 computer", "/fill -3 150 1600000 -3 150 1600000 cable", "/fill -4 150 1600000 -4 150 1600000 portable_reactor",
			"/put -4 150 1600000 enriched_uranium 4 0", "/own -2 150 1600000", "/own 1 150 1600000", "/use 1 150 1600000"
		};
		g_autoptr(GArray) racks = g_array_new(FALSE, FALSE, sizeof(CraftAiRack));
		guint32 id = 0;
		gdouble tf = 0.0;

		for (i = 0; i < G_N_ELEMENTS(there); i++)
		{
			if (*there[i] != '\0')
				bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", there[i]));
			bot_pump(ann, *there[i] != '\0' ? 400 : 3000);
			bot_pump(w->bot, 50);
		}
		for (i = 0; i < 400 && craft_internet_computers_of(w->server, "ann", &id, 1) == 0; i++)
			bot_pump(ann, 50);
		g_assert_cmpuint(id, !=, 0);
		says_so(w, w->bot, "/compute let 100 1", "Offer 1");
		/* (the sky is looked at every five seconds) */
		for (i = 0; i < 90; i++)
		{
			bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/compute lease 1 50"));
			bot_pump(ann, 1000);
			bot_pump(w->bot, 50);
			if (bot_chat_contains(ann, "50 TF of Hero's"))
				break;
		}
		g_assert_true(bot_chat_contains(ann, "50 TF of Hero's"));
		tf = craft_compute_reach(w->server, CRAFT_NET_COMPUTER_ID(id), "ann", racks);
		g_assert_cmpfloat_with_epsilon(tf, 50.0, 0.5);
	}
	/* 7. what is left mines */
	says_so(w, w->bot, "/librecoin mine on", "mine when nothing else needs them");
	for (i = 0; i < 60 && craft_economy_balance_in(w->server, CRAFT_CURRENCY_LIBRECOIN, "Hero") == 0; i++)
		bot_pump(w->bot, 1000);
	g_assert_cmpint(craft_economy_balance_in(w->server, CRAFT_CURRENCY_LIBRECOIN, "Hero"), >, 0);
	/* 8. and buys something, with a little help */
	{
		gint at[2] = { 0, 0 };
		guint dealer = 0;
		gint64 before;
		GHashTableIter iter;
		gpointer k;
		gpointer v;

		g_assert_true(craft_economy_transfer_in(w->server, CRAFT_CURRENCY_LIBRECOIN, "@bank", "Hero", 5000, "granted", NULL));
		says_so(w, w->bot, "/librecoin dealers", "The broker: at ");
		for (i = 0; i < w->bot->chat->len; i++)
		{
			const gchar *line = strstr(g_ptr_array_index(w->bot->chat, i), "The broker: at ");

			if (line != NULL)
				g_assert_cmpint(sscanf(line, "The broker: at %d %d", &at[0], &at[1]), ==, 2);
		}
		commandf(w, "/tp %d.5 66 %d.5", at[0] + 2, at[1]);
		for (i = 0; i < 400 && dealer == 0; i++)
		{
			bot_pump(w->bot, 25);
			g_hash_table_iter_init(&iter, w->bot->entities);
			while (g_hash_table_iter_next(&iter, &k, &v))
				if (g_strcmp0(v, "trader_deep") == 0)
					dealer = GPOINTER_TO_UINT(k);
		}
		g_assert_cmpuint(dealer, !=, 0);
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", dealer, FALSE));
		BOT_WAIT(w->bot, g_strcmp0(w->bot->container_kind, "trade_stall") == 0);
		before = craft_economy_balance_in(w->server, CRAFT_CURRENCY_LIBRECOIN, "Hero");
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 201u, (guint)CRAFT_CLICK_LEFT));
		BOT_WAIT(w->bot, bot_chat_contains(w->bot, "It waits for you at "));
		g_assert_cmpint(craft_economy_balance_in(w->server, CRAFT_CURRENCY_LIBRECOIN, "Hero"), <, before);
	}
	bot_free(ann);
}

/* the owner's daily limit, which a restart does not lift */
static void
test_limit(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

	(void)data;
	office(w);
	ask(w, "SAY one", "[one]");
	ask(w, "SAY two", "[two]");
	ask(w, "SAY three", "the network is congested today");
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0);
	bot_pump(w->bot, 3000);
	ask(w, "SAY four", "the network is congested today");
}

/* off is off */
static void
test_off(
	World         *w,
	gconstpointer  data
){
	(void)data;
	office(w);
	ask(w, "SAY hello", "AI is switched off on this server");
}

/* switches the player's own machine, and nobody else's */
static void
test_operate(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *mine = NULL;
	g_autofree gchar *not_mine = NULL;

	(void)data;
	office(w);
	own(w, -3, 0, "furnace");
	mine = g_strdup_printf("CALL switch_machine {\"x\":%d,\"y\":65,\"z\":%d,\"on\":false}", w->x - 3, w->z);
	ask(w, mine, "furnace at");
	ask(w, "CALL my_machines {\"kind\":\"furnace\"}", ", off");
	commandf(w, "/fill %d 65 %d %d 65 %d furnace", w->x - 2, w->z, w->x - 2, w->z);
	BOT_WAIT(w->bot, AT(-2, 65) == BLOCK("furnace"));
	not_mine = g_strdup_printf("CALL switch_machine {\"x\":%d,\"y\":65,\"z\":%d,\"on\":false}", w->x - 2, w->z);
	ask(w, not_mine, "the player has no machine there");
	ask(w, "CALL stop_robot {\"robot\":\"00000000000000aa\"}", "the player has no such robot");
}

/* a robot: loaded, started, read, stopped; its program is checked first */
static void
test_robot(
	World         *w,
	gconstpointer  data
){
	guint16 item = ITEM("worker_robot");
	g_autofree gchar *uid = NULL;
	g_autofree gchar *line = NULL;
	guint i;

	(void)data;
	office(w);
	ask(w, "CALL my_robots {}", "the player has no robot");
	command(w, "/give Hero worker_robot 1");
	BOT_WAIT(w->bot, bot_count(w->bot, item) == 1);
	for (i = 0; i < 9 && w->bot->inv[i].item != item; i++)
		;
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->bot->spawn[0], 65.0, w->bot->spawn[2], 0.0, -40.0, TRUE));
	bot_pump(w->bot, 100);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
	BOT_WAIT(w->bot, bot_count_kind(w->bot, "robot") == 1);
	/* its id, as its own panel's program would tell it */
	{
		guint r;

		bot_pump(w->bot, 300);
		for (r = 0; r < w->server->regions->len && uid == NULL; r++)
		{
			CraftTickRegion *region = g_ptr_array_index(w->server->regions, r);
			guint k;

			for (k = 0; k < region->entities->len; k++)
				if (CRAFT_IS_ROBOT(g_ptr_array_index(region->entities, k)))
					uid = g_strdup_printf("%016" G_GINT64_MODIFIER "x", craft_robot_get_uid(g_ptr_array_index(region->entities, k)));
		}
	}
	g_assert_nonnull(uid);
	ask(w, "CALL my_robots {}", uid);
	/* what it holds: a plan needs to know (0.93.2) */
	ask(w, "CALL my_robots {}", "tool: none; cargo: empty");
	line = g_strdup_printf("CALL load_robot {\"robot\":\"%s\",\"name\":\"job.lua\",\"text\":\"print(\",\"mode\":2}", uid);
	ask(w, line, "not loaded, it does not compile");
	g_free(line);
	line = g_strdup_printf("CALL load_robot {\"robot\":\"%s\",\"name\":\"job.lua\",\"text\":\"print(11*11) sleep(60)\",\"mode\":2,\"label\":\"Sum\"}", uid);
	ask(w, line, "done");
	ask(w, "CALL my_robots {}", "2=job.lua");
	g_free(line);
	/* a mode without a program does not count as work */
	line = g_strdup_printf("CALL start_robot {\"robot\":\"%s\",\"mode\":1}", uid);
	ask(w, line, "mode 1 has no program");
	g_free(line);
	line = g_strdup_printf("CALL start_robot {\"robot\":\"%s\",\"mode\":2}", uid);
	ask(w, line, "done");
	g_free(line);
	line = g_strdup_printf("CALL robot_screen {\"robot\":\"%s\"}", uid);
	ask(w, line, "121");
	g_free(line);
	line = g_strdup_printf("CALL stop_robot {\"robot\":\"%s\"}", uid);
	ask(w, line, "done");
	/* the program that would start by itself is the player's to write */
	g_free(line);
	line = g_strdup_printf("CALL load_robot {\"robot\":\"%s\",\"name\":\"startup.lua\",\"text\":\"x=1\",\"mode\":1}", uid);
	ask(w, line, "not startup");
}

/* a plan is only a plan until the player says so; then out of their chest, and back */
static void
test_build(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *plan = NULL;
	g_autofree gchar *far = NULL;
	g_autofree gchar *chest = NULL;
	gint i;

	(void)data;
	office(w);
	plan = g_strdup_printf("CALL propose_build {\"title\":\"a wall\",\"boxes\":[{\"x0\":%d,\"y0\":65,\"z0\":%d,\"x1\":%d,\"y1\":66,\"z1\":%d,\"block\":\"bricks\"}]}",
	                       w->x - 4, w->z + 3, w->x - 2, w->z + 3);
	ask(w, plan, "not on land the player has claimed");
	commandf(w, "/claim create %d %d %d %d", w->x - 6, w->z - 6, w->x + 6, w->z + 6);
	bot_pump(w->bot, 300);
	own(w, -2, 0, "chest");
	ask(w, plan, "still lack: 6 bricks");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "/ai accept or /ai reject"));
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "6 blocks to place and 0 to remove"));
	/* nothing stands there yet, whatever a computer says */
	typed(w, 2, "ai accept");
	bot_pump(w->bot, 800);
	g_assert_cmpuint(bot_block(w->bot, w->x - 4, 65, w->z + 3), ==, LRG_VOXEL_AIR);
	commandf(w, "/put %d 65 %d bricks 6", w->x - 2, w->z);
	bot_pump(w->bot, 300);
	/* another one in its place: the word may have been meant for the first */
	ask(w, plan, "planned: 6 blocks");
	command(w, "/ai accept");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "has just changed its plan"));
	bot_pump(w->bot, 2000);
	command(w, "/ai accept");
	for (i = -4; i <= -2; i++)
	{
		BOT_WAIT(w->bot, bot_block(w->bot, w->x + i, 65, w->z + 3) == BLOCK("bricks"));
		BOT_WAIT(w->bot, bot_block(w->bot, w->x + i, 66, w->z + 3) == BLOCK("bricks"));
	}
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "\"a wall\" is done"));
	ask(w, "CALL my_storage {\"item\":\"bricks\"}", "1 chests");
	/* the next plan does not take the last one's undo away */
	{
		g_autofree gchar *next = g_strdup_printf("CALL propose_build {\"title\":\"next\",\"boxes\":[{\"x0\":%d,\"y0\":65,\"z0\":%d,\"x1\":%d,\"y1\":65,\"z1\":%d,\"block\":\"bricks\"}]}",
		                                          w->x - 4, w->z + 5, w->x - 4, w->z + 5);

		ask(w, next, "planned: 1 blocks");
	}
	command(w, "/ai undo");
	for (i = -4; i <= -2; i++)
		BOT_WAIT(w->bot, bot_block(w->bot, w->x + i, 65, w->z + 3) == LRG_VOXEL_AIR);
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "all is as it was"));
	ask(w, "CALL my_storage {\"item\":\"bricks\"}", "1 chests: 6 bricks");
	/* beyond the claim, and over a chest: not even a plan */
	far = g_strdup_printf("CALL propose_build {\"title\":\"far\",\"boxes\":[{\"x0\":%d,\"y0\":65,\"z0\":%d,\"x1\":%d,\"y1\":65,\"z1\":%d,\"block\":\"bricks\"}]}",
	                      w->x + 5, w->z + 3, w->x + 8, w->z + 3);
	ask(w, far, "Nothing was planned.");
	chest = g_strdup_printf("CALL propose_build {\"title\":\"chest\",\"boxes\":[{\"x0\":%d,\"y0\":65,\"z0\":%d,\"x1\":%d,\"y1\":65,\"z1\":%d,\"block\":\"air\"}]}",
	                        w->x - 2, w->z, w->x - 2, w->z);
	ask(w, chest, "that is for the player");
	/* what lies buried stays unknown */
	{
		g_autofree gchar *look = g_strdup_printf("CALL look {\"x0\":%d,\"y0\":60,\"z0\":%d,\"x1\":%d,\"y1\":60,\"z1\":%d}", w->x, w->z, w->x + 1, w->z);

		ask(w, look, "buried");
	}
}

int
main(
	int    argc,
	char **argv
){
	static const Setup code = { "code", 0, FALSE, 0, FALSE, 0, FALSE };
	static const Setup operate = { "operate", 0, FALSE, 0, FALSE, 0, FALSE };
	static const Setup build = { "build", 0, FALSE, 0, FALSE, 0, FALSE };
	static const Setup two = { "code", 2, FALSE, 0, FALSE, 0, FALSE };
	static const Setup off = { "code", 0, TRUE, 0, FALSE, 0, FALSE };
	static const Setup token = { "code", 0, FALSE, 0, TRUE, 0, FALSE };
	static const Setup dear = { "code", 0, FALSE, 12000, FALSE, 0, FALSE };
	static const Setup slow = { "code", 0, FALSE, 0, FALSE, 500, FALSE };
	static const Setup quick = { "code", 0, FALSE, 0, FALSE, 0, TRUE };
	gint status;
	gint i;

	/* what the service starts is this program again: as the bridge, or as the AI */
	if (craft_ai_bridge(argc, argv, &status))
		return status;
	for (i = 1; i < argc; i++)
		if (g_strcmp0(argv[i], "--print") == 0)
			return stand_in(argc, argv);
	g_test_init(&argc, &argv, NULL);
	if (!craft_ai_is_built_in())
	{
		g_print("1..0 # SKIP built with AI=0\n");
		return 0;
	}
#define ADD(name, how, func) g_test_add("/ai/" name, World, &how, world_setup, func, world_teardown)
	ADD("say", code, test_say);
	ADD("confined", code, test_confined);
	ADD("tools", code, test_tools);
	ADD("code", code, test_code);
	ADD("other-computer", operate, test_other_computer);
	ADD("passed-on", code, test_passed_on);
	ADD("personal", code, test_personal);
	ADD("token", token, test_token);
	ADD("dear", dear, test_dear);
	ADD("stranger", code, test_stranger);
	ADD("wild", code, test_wild);
	ADD("compute", code, test_compute);
	ADD("leased", slow, test_leased);
	ADD("talk", code, test_talk);
	ADD("talk-tools", code, test_talk_tools);
	ADD("foreman", code, test_foreman);
	ADD("everything", quick, test_everything);
	ADD("limit", two, test_limit);
	ADD("off", off, test_off);
	ADD("operate", operate, test_operate);
	ADD("robot", operate, test_robot);
	ADD("build", build, test_build);
	return g_test_run();
}
