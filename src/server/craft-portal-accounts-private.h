/* craft-portal-accounts-private.h - web portal accounts, passwords and login codes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The web portal's accounts: a name, a role and a PBKDF2 password
 * verifier each, kept in a YAML file the server writes.  Players get an
 * account from inside the game (/portal password, /portal code), an
 * operator from the console, and the very first administrator of a
 * server with no accounts from the setup code printed at startup.
 *
 * Every function is thread safe: the global tick changes accounts (chat
 * commands) while the network thread checks logins.  Hashing and
 * verifying are slow on purpose; call them off the network thread.
 */

#ifndef CRAFT_PORTAL_ACCOUNTS_PRIVATE_H
#define CRAFT_PORTAL_ACCOUNTS_PRIVATE_H

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CraftPortalRole:
 * @CRAFT_PORTAL_ROLE_NONE: no access (signed out, auth required)
 * @CRAFT_PORTAL_ROLE_VIEWER: the map, the player list and chat, read only
 * @CRAFT_PORTAL_ROLE_PLAYER: a viewer who may also chat
 * @CRAFT_PORTAL_ROLE_ADMIN: everything: console commands, kicks, accounts
 *
 * What a portal visitor may do; each role includes the ones before it.
 */
typedef enum
{
	CRAFT_PORTAL_ROLE_NONE = 0,
	CRAFT_PORTAL_ROLE_VIEWER,
	CRAFT_PORTAL_ROLE_PLAYER,
	CRAFT_PORTAL_ROLE_ADMIN
} CraftPortalRole;

/* PBKDF2-HMAC-SHA256 rounds for new verifiers; old ones keep theirs */
#define CRAFT_PORTAL_PASSWORD_ITERATIONS (600000)
#define CRAFT_PORTAL_PASSWORD_MIN        (8)
#define CRAFT_PORTAL_PASSWORD_MAX        (128)
/* a one-time code from /portal code lives this long */
#define CRAFT_PORTAL_CODE_SECONDS        (600)

const gchar *
craft_portal_role_to_string(
	CraftPortalRole role
);

CraftPortalRole
craft_portal_role_from_string(
	const gchar *text
);

gboolean
craft_portal_account_name_valid(
	const gchar *name
);

void
craft_portal_pbkdf2_sha256(
	const guint8 *password,
	gsize         password_len,
	const guint8 *salt,
	gsize         salt_len,
	guint         iterations,
	guint8       *out,
	gsize         out_len
);

gchar *
craft_portal_password_hash(
	const gchar  *password,
	guint         iterations,
	GError      **error
);

gboolean
craft_portal_password_verify(
	const gchar *encoded,
	const gchar *password
);

/**
 * CraftPortalAccountInfo:
 * @name: the account's name as it was given
 * @role: its role
 *
 * One account in craft_portal_accounts_list().
 */
typedef struct
{
	gchar           *name;
	CraftPortalRole  role;
} CraftPortalAccountInfo;

void
craft_portal_account_info_free(
	CraftPortalAccountInfo *info
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftPortalAccountInfo, craft_portal_account_info_free)

#define CRAFT_TYPE_PORTAL_ACCOUNTS (craft_portal_accounts_get_type())
G_DECLARE_FINAL_TYPE(CraftPortalAccounts, craft_portal_accounts, CRAFT, PORTAL_ACCOUNTS, GObject)

CraftPortalAccounts *
craft_portal_accounts_new(
	const gchar *path
);

const gchar *
craft_portal_accounts_get_path(
	CraftPortalAccounts *self
);

gboolean
craft_portal_accounts_load(
	CraftPortalAccounts  *self,
	GError              **error
);

guint
craft_portal_accounts_count(
	CraftPortalAccounts *self
);

GPtrArray *
craft_portal_accounts_list(
	CraftPortalAccounts *self
);

CraftPortalRole
craft_portal_accounts_get_role(
	CraftPortalAccounts *self,
	const gchar         *name
);

gboolean
craft_portal_accounts_set_password(
	CraftPortalAccounts  *self,
	const gchar          *name,
	CraftPortalRole       role,
	const gchar          *password,
	GError              **error
);

gboolean
craft_portal_accounts_set_role(
	CraftPortalAccounts  *self,
	const gchar          *name,
	CraftPortalRole       role,
	GError              **error
);

gboolean
craft_portal_accounts_remove(
	CraftPortalAccounts  *self,
	const gchar          *name,
	GError              **error
);

CraftPortalRole
craft_portal_accounts_verify(
	CraftPortalAccounts *self,
	const gchar         *name,
	const gchar         *password,
	gchar              **out_name
);

gchar *
craft_portal_accounts_issue_code(
	CraftPortalAccounts *self,
	const gchar         *name,
	CraftPortalRole      role
);

CraftPortalRole
craft_portal_accounts_redeem_code(
	CraftPortalAccounts *self,
	const gchar         *name,
	const gchar         *code,
	gchar              **out_name
);

gchar *
craft_portal_accounts_dup_setup_code(
	CraftPortalAccounts *self
);

gboolean
craft_portal_accounts_redeem_setup(
	CraftPortalAccounts  *self,
	const gchar          *code,
	const gchar          *name,
	const gchar          *password,
	GError              **error
);

G_END_DECLS

#endif /* CRAFT_PORTAL_ACCOUNTS_PRIVATE_H */
