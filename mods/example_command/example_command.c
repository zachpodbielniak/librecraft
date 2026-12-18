/* example_command.c - an example server mod
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Adds /hello and /mods, and greets players as they join.  The server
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

/* /mods: the server's mods */
static gchar *
list_mods(
	CraftServer         *server,
	const gchar         *player,
	const gchar * const *args,
	gpointer             user_data
){
	GPtrArray *mods = craft_server_get_mods(server);
	GString *s = g_string_new("mods:");
	guint i;

	(void)player;
	(void)args;
	(void)user_data;
	for (i = 0; mods != NULL && i < mods->len; i++)
		g_string_append_printf(s, " %s %s", craft_mod_get_id(g_ptr_array_index(mods, i)),
		                       craft_mod_get_version(g_ptr_array_index(mods, i)));
	return g_string_free(s, FALSE);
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
	craft_server_add_command(server, "mods", "lists the server's mods", list_mods, NULL, NULL);
	g_signal_connect(server, "player-joined", G_CALLBACK(on_joined), NULL);
	return TRUE;
}

G_MODULE_EXPORT void
craft_mod_shutdown(
	CraftMod *mod
){
	g_signal_handlers_disconnect_by_func(craft_mod_get_host(mod), G_CALLBACK(on_joined), NULL);
}
