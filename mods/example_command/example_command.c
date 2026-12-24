/* example_command.c - an example server mod
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Adds /hello, and greets players as they join.  The server
 * compiles this file with crispy when it loads the mod; it runs inside
 * the server with the server's privileges.
 */

#include <librecraft.h>
#include <gmodule.h>

/* /hello [words...]: answers the player */
static gchar *
hello(
	CraftServer         *server,
	const gchar         *player,
	const gchar * const *args,
	gpointer             user_data
){
	g_autofree gchar *said = g_strjoinv(" ", (gchar **)args);

	(void)server;
	(void)user_data;
	if (*said != '\0')
		return g_strdup_printf("Hello, %s! You said: %s", player != NULL ? player : "console", said);
	return g_strdup_printf("Hello, %s!", player != NULL ? player : "console");
}

static void
on_joined(
	CraftServer *server,
	const gchar *name,
	gpointer     user_data
){
	g_autofree gchar *text = g_strdup_printf("Welcome, %s! Try /hello.", name);

	(void)user_data;
	craft_server_broadcast(server, text);
}

G_MODULE_EXPORT gboolean
craft_mod_init(
	CraftMod  *mod,
	GError   **error
){
	CraftServer *server = CRAFT_SERVER(craft_mod_get_host(mod));

	(void)error;
	craft_server_add_command(server, "hello", "greets you", hello, NULL, NULL);
	/* craft_mod_connect(): gone by itself when the mod stops or is reloaded */
	craft_mod_connect(mod, server, "player-joined", G_CALLBACK(on_joined), NULL);
	return TRUE;
}
