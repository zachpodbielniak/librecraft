/* craft-auth.c - the player's side of key authentication
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "librecraft.h"

#include <string.h>

/**
 * craft_auth_get_keys_directory:
 * @config: the client's configuration
 *
 * Where the player's keys are: client.auth.keys_directory, or keys/
 * beside the configuration file (`~/.config/librecraft/keys`).
 *
 * Returns: (transfer full): the directory
 */
gchar *
craft_auth_get_keys_directory(
	CraftConfig *config
){
	g_autofree gchar *set = NULL;
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *dir = NULL;

	g_return_val_if_fail(CRAFT_IS_CONFIG(config), NULL);

	set = craft_config_get_string(config, "client.auth.keys_directory");
	if (set != NULL && set[0] != '\0')
	{
		/* ~/ means home, as a player would write it */
		if (g_str_has_prefix(set, "~/"))
			return g_build_filename(g_get_home_dir(), set + 2, NULL);
		return g_steal_pointer(&set);
	}
	config_path = (craft_config_get_path(config) != NULL) ? g_strdup(craft_config_get_path(config))
	                                                     : craft_config_get_default_path(CRAFT_CONFIG_ROLE_CLIENT);
	dir = g_path_get_dirname(config_path);
	return g_build_filename(dir, "keys", NULL);
}

/**
 * craft_auth_load_keyring:
 * @config: the client's configuration
 * @error: return location for a #GError
 *
 * The player's keys, in the order they are offered: every usable key in
 * the keys directory by file name, then (with client.auth.offer_ssh_key)
 * `~/.ssh/id_ed25519`.  Files that are not usable keys are skipped and
 * logged; a missing directory is no keys.
 *
 * Returns: (transfer full) (nullable): the keyring
 */
LrgAuthKeyring *
craft_auth_load_keyring(
	CraftConfig  *config,
	GError      **error
){
	g_autoptr(LrgAuthKeyring) ring = lrg_auth_keyring_new();
	g_autofree gchar *dir = NULL;
	GPtrArray *skipped;
	guint i;

	g_return_val_if_fail(CRAFT_IS_CONFIG(config), NULL);

	dir = craft_auth_get_keys_directory(config);
	if (!lrg_auth_keyring_load_directory(ring, dir, error))
		return NULL;
	skipped = lrg_auth_keyring_get_skipped(ring);
	for (i = 0; i < skipped->len; i++)
		g_message("keys: %s/%s (skipped)", dir, (const gchar *)g_ptr_array_index(skipped, i));
	if (craft_config_get_boolean(config, "client.auth.offer_ssh_key"))
	{
		g_autofree gchar *ssh = g_build_filename(g_get_home_dir(), ".ssh", "id_ed25519", NULL);
		g_autoptr(GError) why = NULL;
		g_autoptr(LrgAuthKey) key = NULL;

		if (g_file_test(ssh, G_FILE_TEST_IS_REGULAR))
		{
			key = lrg_auth_key_new_from_private_file(ssh, &why);
			if (key != NULL)
				lrg_auth_keyring_add(ring, key);
			else
				g_message("keys: %s (skipped): %s", ssh, why->message);
		}
	}
	return g_steal_pointer(&ring);
}

/**
 * craft_auth_generate_key:
 * @config: the client's configuration (where the keys directory is)
 * @name: (nullable): the key's file name; %NULL for %CRAFT_AUTH_DEFAULT_KEY
 * @out_path: (out) (optional) (transfer full): where the private key went
 * @error: return location for a #GError
 *
 * Makes a new key in the keys directory (never overwriting one), labelled
 * with the player's name.
 *
 * Returns: (transfer full) (nullable): the key
 */
LrgAuthKey *
craft_auth_generate_key(
	CraftConfig  *config,
	const gchar  *name,
	gchar       **out_path,
	GError      **error
){
	g_autofree gchar *dir = NULL;
	g_autofree gchar *player = NULL;
	g_autofree gchar *comment = NULL;
	LrgAuthKey *key;

	g_return_val_if_fail(CRAFT_IS_CONFIG(config), NULL);

	if (name == NULL || name[0] == '\0')
		name = CRAFT_AUTH_DEFAULT_KEY;
	dir = craft_auth_get_keys_directory(config);
	player = craft_config_get_string(config, "client.player.name");
	comment = g_strdup_printf("%s@librecraft", player != NULL ? player : "player");
	key = lrg_auth_keyring_generate(dir, name, comment, error);
	if (key != NULL && out_path != NULL)
		*out_path = g_build_filename(dir, name, NULL);
	return key;
}

/**
 * craft_auth_host_of_address:
 * @address: what the player connects to: `host`, `host:port`, `[v6]:port`,
 *   a bare IPv6 address, or a `ws://` / `wss://` URL
 *
 * The server name in an address, as a key signature is bound to it:
 * lower case, without a port, a trailing dot or IPv6 brackets.  The name
 * is the one the player typed (before any SRV lookup), since that is the
 * server they mean to join.
 *
 * Returns: (transfer full): the host; empty when there is none
 */
gchar *
craft_auth_host_of_address(
	const gchar *address
){
	g_autofree gchar *host = NULL;
	const gchar *colon;
	gsize len;

	if (address == NULL)
		return g_strdup("");
	if (strstr(address, "://") != NULL)
	{
		g_autoptr(GUri) uri = g_uri_parse(address, G_URI_FLAGS_NONE, NULL);

		host = g_strdup((uri != NULL && g_uri_get_host(uri) != NULL) ? g_uri_get_host(uri) : "");
	}
	else if (address[0] == '[')
	{
		const gchar *end = strchr(address, ']');

		host = (end != NULL) ? g_strndup(address + 1, (gsize)(end - address - 1)) : g_strdup(address + 1);
	}
	else if ((colon = strchr(address, ':')) != NULL && strchr(colon + 1, ':') == NULL)
		host = g_strndup(address, (gsize)(colon - address));
	else
		host = g_strdup(address);
	/* GUri keeps IPv6 hosts bracketed in some versions */
	if (host[0] == '[')
	{
		gchar *inner = g_strndup(host + 1, strlen(host + 1) - (g_str_has_suffix(host, "]") ? 1 : 0));

		g_free(host);
		host = inner;
	}
	len = strlen(host);
	while (len > 0 && host[len - 1] == '.')
		host[--len] = '\0';
	/*
	 * Fix: CWE-178 Improper Handling of Case / CWE-20 - an IP address has
	 * many spellings (0:0:0:0:0:0:0:1, ::1, ::0001): a player typing one
	 * and an operator listing another would never match, and the same
	 * address could sign for several "names".  An address is reduced to
	 * its canonical text, a name to lower case.
	 */
	{
		g_autoptr(GInetAddress) inet = g_inet_address_new_from_string(host);

		if (inet != NULL)
			return g_inet_address_to_string(inet);
	}
	/*
	 * Fix: CWE-400 - a client sends this text itself (AUTH_KEY) up to the
	 * packet limit; no DNS name is longer than 253 bytes, so anything longer
	 * has no host (it matches no configured name).
	 */
	if (len > 253)
		return g_strdup("");
	return g_ascii_strdown(host, -1);
}

/**
 * craft_auth_context_for_host:
 * @host: a server name as craft_auth_host_of_address() gives it
 *
 * The context a join signature is made in: %CRAFT_AUTH_CONTEXT and the
 * server name.  A server checks it against the names it answers to
 * (server.access.auth.server_names), so a signature made for one server
 * is refused by every other.
 *
 * Returns: (transfer full): the context
 */
gchar *
craft_auth_context_for_host(
	const gchar *host
){
	return g_strdup_printf("%s host=%s", CRAFT_AUTH_CONTEXT, host != NULL ? host : "");
}
