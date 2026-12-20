/* craft-auth.h - the player's side of key authentication
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A server with server.access.auth.methods including `key` challenges a
 * joining player to prove they hold a key it lists (libregnum's
 * LrgAuthPolicy).  The player's keys are unencrypted Ed25519 keys in
 * OpenSSH format, kept in a directory (client.auth.keys_directory,
 * default keys/ beside config.yaml) and offered in file-name order, as
 * SSH offers its keys.  These helpers find that directory, load the
 * keyring and make a key; the game client and `librecraft --generate-key`
 * share them.
 */

#ifndef CRAFT_AUTH_H
#define CRAFT_AUTH_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>

#include "common/config/craft-config.h"

G_BEGIN_DECLS

/**
 * CRAFT_AUTH_CONTEXT:
 *
 * What a player signs is tied to this, so a signature made to join a
 * librecraft server is worthless anywhere else (protocol 7).  Since
 * protocol 9 the signature is also tied to the server name the player
 * dialed (craft_auth_context_for_host()), so a server the player joins
 * cannot pass the challenge of another on and join that one as them.
 */
#define CRAFT_AUTH_CONTEXT "librecraft-join-v2"

/**
 * CRAFT_AUTH_DEFAULT_KEY:
 *
 * The file name `librecraft --generate-key` uses without a name.
 */
#define CRAFT_AUTH_DEFAULT_KEY "id_ed25519"

gchar *
craft_auth_get_keys_directory(
	CraftConfig *config
);

LrgAuthKeyring *
craft_auth_load_keyring(
	CraftConfig  *config,
	GError      **error
);

LrgAuthKey *
craft_auth_generate_key(
	CraftConfig  *config,
	const gchar  *name,
	gchar       **out_path,
	GError      **error
);

gchar *
craft_auth_host_of_address(
	const gchar *address
);

gchar *
craft_auth_context_for_host(
	const gchar *host
);

G_END_DECLS

#endif /* CRAFT_AUTH_H */
