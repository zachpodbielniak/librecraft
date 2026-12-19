/* craft-portal-accounts.c - web portal accounts, passwords and login codes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Accounts live in a YAML file (server.web.portal.auth.accounts_file),
 * one entry per account:
 *
 *   accounts:
 *     - name: alice
 *       role: admin
 *       password: "pbkdf2-sha256$120000$<salt hex>$<hash hex>"
 *
 * The server rewrites the whole file (atomically, mode 0600) after every
 * change; names are restricted to the characters player names use, so
 * nothing written needs quoting beyond the verifier's.  Two kinds of
 * secret never touch the file: one-time login codes (/portal code) and
 * the setup code that creates the first administrator, both kept in
 * memory and compared in constant time.
 */

#include "craft-portal-accounts-private.h"

#include "common/core/craft-error.h"

#include <yaml-glib.h>
#include <htmx-glib.h>
#include <string.h>

#define SCHEME          "pbkdf2-sha256"
#define SALT_BYTES      (16)
#define HASH_BYTES      (32)
#define MIN_ITERATIONS  (10000)
#define MAX_ITERATIONS  (10000000)
#define CODE_BYTES      (5)

/* ── roles and names ─────────────────────────────────────────────────── */

/**
 * craft_portal_role_to_string:
 * @role: a role
 *
 * Returns: (transfer none): `none`, `viewer`, `player` or `admin`
 */
const gchar *
craft_portal_role_to_string(
	CraftPortalRole role
){
	switch (role)
	{
	case CRAFT_PORTAL_ROLE_VIEWER:
		return "viewer";
	case CRAFT_PORTAL_ROLE_PLAYER:
		return "player";
	case CRAFT_PORTAL_ROLE_ADMIN:
		return "admin";
	case CRAFT_PORTAL_ROLE_NONE:
	default:
		return "none";
	}
}

/**
 * craft_portal_role_from_string:
 * @text: (nullable): a role's name, any case
 *
 * Returns: the role; %CRAFT_PORTAL_ROLE_NONE for anything else
 */
CraftPortalRole
craft_portal_role_from_string(
	const gchar *text
){
	if (text == NULL)
		return CRAFT_PORTAL_ROLE_NONE;
	if (g_ascii_strcasecmp(text, "viewer") == 0)
		return CRAFT_PORTAL_ROLE_VIEWER;
	if (g_ascii_strcasecmp(text, "player") == 0)
		return CRAFT_PORTAL_ROLE_PLAYER;
	if (g_ascii_strcasecmp(text, "admin") == 0)
		return CRAFT_PORTAL_ROLE_ADMIN;
	return CRAFT_PORTAL_ROLE_NONE;
}

/**
 * craft_portal_account_name_valid:
 * @name: (nullable): a proposed account name
 *
 * The rule player names follow: 3 to 16 letters, digits or underscores.
 * Accounts share it so a player's account is their name.
 *
 * Returns: %TRUE when @name may name an account
 */
gboolean
craft_portal_account_name_valid(
	const gchar *name
){
	gsize len;
	gsize i;

	if (name == NULL)
		return FALSE;
	len = strlen(name);
	if (len < 3 || len > 16)
		return FALSE;
	for (i = 0; i < len; i++)
	{
		if (!g_ascii_isalnum(name[i]) && name[i] != '_')
			return FALSE;
	}
	return TRUE;
}

/* ── PBKDF2-HMAC-SHA256 ──────────────────────────────────────────────── */

/**
 * craft_portal_pbkdf2_sha256:
 * @password: (array length=password_len): the secret
 * @password_len: its length
 * @salt: (array length=salt_len): the salt
 * @salt_len: its length
 * @iterations: rounds (at least 1)
 * @out: (array length=out_len) (out caller-allocates): the derived key
 * @out_len: how many bytes to derive
 *
 * PBKDF2 (RFC 8018) over HMAC-SHA256, built on GLib's #GHmac so the
 * server needs no crypto library of its own.  The keyed HMAC is set up
 * once and copied for every round, so each round costs two compressions.
 */
void
craft_portal_pbkdf2_sha256(
	const guint8 *password,
	gsize         password_len,
	const guint8 *salt,
	gsize         salt_len,
	guint         iterations,
	guint8       *out,
	gsize         out_len
){
	GHmac *keyed;
	guint32 block;
	gsize done;

	g_return_if_fail(out != NULL);
	g_return_if_fail(iterations > 0);

	keyed = g_hmac_new(G_CHECKSUM_SHA256, password, password_len);
	done = 0;
	for (block = 1; done < out_len; block++)
	{
		guint8 u[HASH_BYTES];
		guint8 t[HASH_BYTES];
		guint8 be[4];
		gsize len = HASH_BYTES;
		GHmac *h;
		guint i;
		guint j;
		gsize take;

		/* U1 = HMAC(P, S || INT(block)) */
		be[0] = (guint8)(block >> 24);
		be[1] = (guint8)(block >> 16);
		be[2] = (guint8)(block >> 8);
		be[3] = (guint8)block;
		h = g_hmac_copy(keyed);
		g_hmac_update(h, salt, (gssize)salt_len);
		g_hmac_update(h, be, 4);
		g_hmac_get_digest(h, u, &len);
		g_hmac_unref(h);
		memcpy(t, u, HASH_BYTES);

		/* Uj = HMAC(P, Uj-1); T = U1 ^ U2 ^ ... */
		for (i = 1; i < iterations; i++)
		{
			len = HASH_BYTES;
			h = g_hmac_copy(keyed);
			g_hmac_update(h, u, HASH_BYTES);
			g_hmac_get_digest(h, u, &len);
			g_hmac_unref(h);
			for (j = 0; j < HASH_BYTES; j++)
				t[j] ^= u[j];
		}
		take = MIN((gsize)HASH_BYTES, out_len - done);
		memcpy(out + done, t, take);
		done += take;
		htmx_secret_wipe(u, sizeof u);
		htmx_secret_wipe(t, sizeof t);
	}
	g_hmac_unref(keyed);
}

static gboolean
password_acceptable(
	const gchar  *password,
	GError      **error
){
	gsize len = (password != NULL) ? strlen(password) : 0;

	if (password == NULL || !g_utf8_validate(password, -1, NULL))
	{
		g_set_error_literal(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "the password is not text");
		return FALSE;
	}
	if (g_utf8_strlen(password, -1) < CRAFT_PORTAL_PASSWORD_MIN || len > CRAFT_PORTAL_PASSWORD_MAX)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT,
		            "a password needs %d to %d characters", CRAFT_PORTAL_PASSWORD_MIN, CRAFT_PORTAL_PASSWORD_MAX);
		return FALSE;
	}
	return TRUE;
}

/* fills @out with @len bytes decoded from lowercase hex, or fails */
static gboolean
hex_decode(
	const gchar *hex,
	guint8      *out,
	gsize        len
){
	gsize i;

	if (hex == NULL || strlen(hex) != len * 2)
		return FALSE;
	for (i = 0; i < len; i++)
	{
		gint hi = g_ascii_xdigit_value(hex[2 * i]);
		gint lo = g_ascii_xdigit_value(hex[2 * i + 1]);

		if (hi < 0 || lo < 0)
			return FALSE;
		out[i] = (guint8)((hi << 4) | lo);
	}
	return TRUE;
}

static gchar *
hex_encode(
	const guint8 *data,
	gsize         len
){
	static const gchar digits[] = "0123456789abcdef";
	gchar *hex = g_malloc(len * 2 + 1);
	gsize i;

	for (i = 0; i < len; i++)
	{
		hex[2 * i] = digits[data[i] >> 4];
		hex[2 * i + 1] = digits[data[i] & 0x0f];
	}
	hex[len * 2] = '\0';
	return hex;
}

/**
 * craft_portal_password_hash:
 * @password: the password (8 to 128 characters)
 * @iterations: PBKDF2 rounds; 0 for %CRAFT_PORTAL_PASSWORD_ITERATIONS
 * @error: return location for a #GError
 *
 * A verifier for @password: `pbkdf2-sha256$ROUNDS$SALT$HASH` with a fresh
 * 16-byte salt from the kernel, salt and hash in hex.  Slow on purpose.
 *
 * Returns: (transfer full) (nullable): the verifier
 */
gchar *
craft_portal_password_hash(
	const gchar  *password,
	guint         iterations,
	GError      **error
){
	g_autofree gchar *salt_hex = NULL;
	g_autofree gchar *hash_hex = NULL;
	guint8 salt[SALT_BYTES];
	guint8 hash[HASH_BYTES];

	if (!password_acceptable(password, error))
		return NULL;
	if (iterations == 0)
		iterations = CRAFT_PORTAL_PASSWORD_ITERATIONS;
	salt_hex = htmx_secret_new_hex(SALT_BYTES);
	if (!hex_decode(salt_hex, salt, sizeof salt))
	{
		g_set_error_literal(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "could not draw a salt");
		return NULL;
	}
	craft_portal_pbkdf2_sha256((const guint8 *)password, strlen(password), salt, sizeof salt, iterations, hash,
	                           sizeof hash);
	hash_hex = hex_encode(hash, sizeof hash);
	htmx_secret_wipe(hash, sizeof hash);
	return g_strdup_printf(SCHEME "$%u$%s$%s", iterations, salt_hex, hash_hex);
}

/**
 * craft_portal_password_verify:
 * @encoded: (nullable): a verifier from craft_portal_password_hash()
 * @password: (nullable): what the visitor typed
 *
 * Whether @password matches @encoded, the hashes compared in constant
 * time.  A malformed verifier (another scheme, too few or too many
 * rounds, a salt or hash of the wrong size) never matches.
 *
 * Returns: %TRUE when the password is right
 */
gboolean
craft_portal_password_verify(
	const gchar *encoded,
	const gchar *password
){
	g_auto(GStrv) parts = NULL;
	guint8 salt[SALT_BYTES];
	guint8 hash[HASH_BYTES];
	g_autofree gchar *got = NULL;
	g_autofree gchar *want = NULL;
	guint64 iterations;
	gchar *end;
	gboolean ok;

	if (encoded == NULL || password == NULL || strlen(password) > CRAFT_PORTAL_PASSWORD_MAX)
		return FALSE;
	parts = g_strsplit(encoded, "$", -1);
	if (g_strv_length(parts) != 4 || g_strcmp0(parts[0], SCHEME) != 0 || !g_ascii_isdigit(parts[1][0]))
		return FALSE;
	iterations = g_ascii_strtoull(parts[1], &end, 10);
	if (*end != '\0' || iterations < MIN_ITERATIONS || iterations > MAX_ITERATIONS)
		return FALSE;
	if (!hex_decode(parts[2], salt, sizeof salt) || strlen(parts[3]) != HASH_BYTES * 2)
		return FALSE;
	craft_portal_pbkdf2_sha256((const guint8 *)password, strlen(password), salt, sizeof salt, (guint)iterations,
	                           hash, sizeof hash);
	got = hex_encode(hash, sizeof hash);
	htmx_secret_wipe(hash, sizeof hash);
	want = g_ascii_strdown(parts[3], -1);
	ok = htmx_secret_equals(got, want);
	return ok;
}

/* ── accounts ────────────────────────────────────────────────────────── */

/**
 * craft_portal_account_info_free:
 * @info: (transfer full) (nullable): an entry from craft_portal_accounts_list()
 */
void
craft_portal_account_info_free(
	CraftPortalAccountInfo *info
){
	if (info == NULL)
		return;
	g_free(info->name);
	g_free(info);
}

typedef struct
{
	gchar           *name;      /* as given */
	CraftPortalRole  role;
	gchar           *verifier;  /* (nullable) an account made from a code has none yet */
} Account;

typedef struct
{
	gchar           *code;
	CraftPortalRole  role;
	gint64           expires;   /* monotonic us */
} LoginCode;

static void
account_free(
	gpointer data
){
	Account *a = data;

	g_free(a->name);
	htmx_secret_free(a->verifier);
	g_free(a);
}

static void
login_code_free(
	gpointer data
){
	LoginCode *c = data;

	htmx_secret_free(c->code);
	g_free(c);
}

struct _CraftPortalAccounts
{
	GObject     parent_instance;

	GMutex      lock;
	gchar      *path;        /* (nullable) memory only without it */
	GHashTable *accounts;    /* lowercase name -> Account */
	GHashTable *codes;       /* lowercase name -> LoginCode */
	gchar      *setup_code;  /* (nullable) while there is no account */
};

G_DEFINE_FINAL_TYPE(CraftPortalAccounts, craft_portal_accounts, G_TYPE_OBJECT)

static void
craft_portal_accounts_finalize(
	GObject *object
){
	CraftPortalAccounts *self = CRAFT_PORTAL_ACCOUNTS(object);

	g_hash_table_unref(self->accounts);
	g_hash_table_unref(self->codes);
	htmx_secret_free(self->setup_code);
	g_free(self->path);
	g_mutex_clear(&self->lock);
	G_OBJECT_CLASS(craft_portal_accounts_parent_class)->finalize(object);
}

static void
craft_portal_accounts_class_init(
	CraftPortalAccountsClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_portal_accounts_finalize;
}

static void
craft_portal_accounts_init(
	CraftPortalAccounts *self
){
	g_mutex_init(&self->lock);
	self->accounts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, account_free);
	self->codes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, login_code_free);
}

/* under the lock: a setup code exists exactly while there are no accounts */
static void
update_setup_code(
	CraftPortalAccounts *self
){
	if (g_hash_table_size(self->accounts) > 0)
	{
		g_clear_pointer(&self->setup_code, htmx_secret_free);
		return;
	}
	if (self->setup_code == NULL)
		self->setup_code = htmx_secret_new_hex(CODE_BYTES);
}

/**
 * craft_portal_accounts_new:
 * @path: (nullable): the accounts file; %NULL keeps accounts in memory only
 *
 * An empty account list; craft_portal_accounts_load() reads the file.
 *
 * Returns: (transfer full): the accounts
 */
CraftPortalAccounts *
craft_portal_accounts_new(
	const gchar *path
){
	CraftPortalAccounts *self = g_object_new(CRAFT_TYPE_PORTAL_ACCOUNTS, NULL);

	self->path = g_strdup(path);
	update_setup_code(self);
	return self;
}

/**
 * craft_portal_accounts_get_path:
 * @self: the accounts
 *
 * Returns: (transfer none) (nullable): the file they are kept in
 */
const gchar *
craft_portal_accounts_get_path(
	CraftPortalAccounts *self
){
	g_return_val_if_fail(CRAFT_IS_PORTAL_ACCOUNTS(self), NULL);
	return self->path;
}

/**
 * craft_portal_accounts_load:
 * @self: the accounts
 * @error: return location for a #GError
 *
 * Reads the accounts file, replacing what is in memory.  A missing file
 * is an empty list; entries with a bad name or role are skipped with a
 * warning.
 *
 * Returns: %TRUE unless the file exists and cannot be read or parsed
 */
gboolean
craft_portal_accounts_load(
	CraftPortalAccounts  *self,
	GError              **error
){
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlSequence *list = NULL;
	guint i;

	g_return_val_if_fail(CRAFT_IS_PORTAL_ACCOUNTS(self), FALSE);

	if (self->path == NULL || !g_file_test(self->path, G_FILE_TEST_EXISTS))
	{
		g_mutex_lock(&self->lock);
		g_hash_table_remove_all(self->accounts);
		update_setup_code(self);
		g_mutex_unlock(&self->lock);
		return TRUE;
	}
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, self->path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "%s: %s", self->path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	if (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING &&
	    yaml_mapping_has_member(yaml_node_get_mapping(root), "accounts"))
		list = yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "accounts");

	g_mutex_lock(&self->lock);
	g_hash_table_remove_all(self->accounts);
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		const gchar *name;
		const gchar *password;
		CraftPortalRole role;
		Account *a;

		if (m == NULL)
			continue;
		name = yaml_mapping_has_member(m, "name") ? yaml_mapping_get_string_member(m, "name") : NULL;
		role = craft_portal_role_from_string(yaml_mapping_has_member(m, "role")
		                                     ? yaml_mapping_get_string_member(m, "role") : NULL);
		password = yaml_mapping_has_member(m, "password") ? yaml_mapping_get_string_member(m, "password") : NULL;
		if (!craft_portal_account_name_valid(name) || role == CRAFT_PORTAL_ROLE_NONE)
		{
			g_warning("%s: account %u has no valid name or role; skipped", self->path, i + 1);
			continue;
		}
		a = g_new0(Account, 1);
		a->name = g_strdup(name);
		a->role = role;
		a->verifier = (password != NULL && password[0] != '\0') ? g_strdup(password) : NULL;
		g_hash_table_replace(self->accounts, g_ascii_strdown(name, -1), a);
	}
	update_setup_code(self);
	g_mutex_unlock(&self->lock);
	return TRUE;
}

static gint
compare_accounts(
	gconstpointer a,
	gconstpointer b
){
	const Account *x = *(Account * const *)a;
	const Account *y = *(Account * const *)b;

	return g_ascii_strcasecmp(x->name, y->name);
}

/* under the lock: writes every account, sorted by name, atomically */
static gboolean
save_locked(
	CraftPortalAccounts  *self,
	GError              **error
){
	g_autoptr(GPtrArray) sorted = g_ptr_array_new();
	GString *out;
	GHashTableIter iter;
	gpointer v;
	g_autoptr(GError) local = NULL;
	gboolean ok;
	guint i;

	if (self->path == NULL)
		return TRUE;
	g_hash_table_iter_init(&iter, self->accounts);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		g_ptr_array_add(sorted, v);
	g_ptr_array_sort(sorted, compare_accounts);

	out = g_string_new("# librecraft web portal accounts, written by the server.\n"
	                   "# Change them with /portal commands (in game or on the console)\n"
	                   "# or on the portal's admin page; passwords are PBKDF2 verifiers.\n"
	                   "accounts:\n");
	if (sorted->len == 0)
	{
		g_string_truncate(out, out->len - 1);
		g_string_append(out, " []\n");
	}
	for (i = 0; i < sorted->len; i++)
	{
		Account *a = g_ptr_array_index(sorted, i);

		/* names, roles and verifiers hold only [A-Za-z0-9_$-]: nothing to escape */
		g_string_append_printf(out, "  - name: %s\n    role: %s\n", a->name, craft_portal_role_to_string(a->role));
		if (a->verifier != NULL)
			g_string_append_printf(out, "    password: \"%s\"\n", a->verifier);
	}
	ok = g_file_set_contents_full(self->path, out->str, (gssize)out->len, G_FILE_SET_CONTENTS_CONSISTENT, 0600,
	                              &local);
	htmx_secret_wipe(out->str, out->len);
	g_string_free(out, TRUE);
	if (!ok)
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "saving %s: %s", self->path, local->message);
	return ok;
}

/**
 * craft_portal_accounts_count:
 * @self: the accounts
 *
 * Returns: how many accounts there are
 */
guint
craft_portal_accounts_count(
	CraftPortalAccounts *self
){
	guint n;

	g_return_val_if_fail(CRAFT_IS_PORTAL_ACCOUNTS(self), 0);
	g_mutex_lock(&self->lock);
	n = g_hash_table_size(self->accounts);
	g_mutex_unlock(&self->lock);
	return n;
}

/**
 * craft_portal_accounts_list:
 * @self: the accounts
 *
 * Returns: (transfer full) (element-type CraftPortalAccountInfo): every
 *   account, sorted by name
 */
GPtrArray *
craft_portal_accounts_list(
	CraftPortalAccounts *self
){
	g_autoptr(GPtrArray) sorted = g_ptr_array_new();
	GPtrArray *list;
	GHashTableIter iter;
	gpointer v;
	guint i;

	g_return_val_if_fail(CRAFT_IS_PORTAL_ACCOUNTS(self), NULL);
	list = g_ptr_array_new_with_free_func((GDestroyNotify)craft_portal_account_info_free);
	g_mutex_lock(&self->lock);
	g_hash_table_iter_init(&iter, self->accounts);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		g_ptr_array_add(sorted, v);
	g_ptr_array_sort(sorted, compare_accounts);
	for (i = 0; i < sorted->len; i++)
	{
		Account *a = g_ptr_array_index(sorted, i);
		CraftPortalAccountInfo *info = g_new0(CraftPortalAccountInfo, 1);

		info->name = g_strdup(a->name);
		info->role = a->role;
		g_ptr_array_add(list, info);
	}
	g_mutex_unlock(&self->lock);
	return list;
}

/**
 * craft_portal_accounts_get_role:
 * @self: the accounts
 * @name: an account name (any case)
 *
 * Returns: its role; %CRAFT_PORTAL_ROLE_NONE when there is no such account
 */
CraftPortalRole
craft_portal_accounts_get_role(
	CraftPortalAccounts *self,
	const gchar         *name
){
	g_autofree gchar *key = NULL;
	CraftPortalRole role = CRAFT_PORTAL_ROLE_NONE;
	Account *a;

	g_return_val_if_fail(CRAFT_IS_PORTAL_ACCOUNTS(self), CRAFT_PORTAL_ROLE_NONE);
	if (name == NULL)
		return CRAFT_PORTAL_ROLE_NONE;
	key = g_ascii_strdown(name, -1);
	g_mutex_lock(&self->lock);
	a = g_hash_table_lookup(self->accounts, key);
	if (a != NULL)
		role = a->role;
	g_mutex_unlock(&self->lock);
	return role;
}

/**
 * craft_portal_accounts_set_password:
 * @self: the accounts
 * @name: the account (created when missing)
 * @role: its role; %CRAFT_PORTAL_ROLE_NONE keeps an existing account's
 *   role (a new one becomes a player)
 * @password: the new password, 8 to 128 characters
 * @error: return location for a #GError
 *
 * Sets an account's password and saves the file.  Hashes first, outside
 * the lock: slow on purpose.
 *
 * Returns: %TRUE when saved
 */
gboolean
craft_portal_accounts_set_password(
	CraftPortalAccounts  *self,
	const gchar          *name,
	CraftPortalRole       role,
	const gchar          *password,
	GError              **error
){
	g_autofree gchar *key = NULL;
	gchar *verifier;
	Account *a;
	gboolean ok;

	g_return_val_if_fail(CRAFT_IS_PORTAL_ACCOUNTS(self), FALSE);
	if (!craft_portal_account_name_valid(name))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT,
		            "an account name has 3 to 16 letters, digits or underscores");
		return FALSE;
	}
	verifier = craft_portal_password_hash(password, 0, error);
	if (verifier == NULL)
		return FALSE;
	key = g_ascii_strdown(name, -1);
	g_mutex_lock(&self->lock);
	a = g_hash_table_lookup(self->accounts, key);
	if (a == NULL)
	{
		a = g_new0(Account, 1);
		a->name = g_strdup(name);
		a->role = (role != CRAFT_PORTAL_ROLE_NONE) ? role : CRAFT_PORTAL_ROLE_PLAYER;
		g_hash_table_replace(self->accounts, g_strdup(key), a);
	}
	else if (role != CRAFT_PORTAL_ROLE_NONE)
	{
		a->role = role;
	}
	htmx_secret_free(a->verifier);
	a->verifier = verifier;
	update_setup_code(self);
	ok = save_locked(self, error);
	g_mutex_unlock(&self->lock);
	return ok;
}

/**
 * craft_portal_accounts_set_role:
 * @self: the accounts
 * @name: an existing account
 * @role: its new role (not %CRAFT_PORTAL_ROLE_NONE)
 * @error: return location for a #GError
 *
 * Returns: %TRUE when changed and saved
 */
gboolean
craft_portal_accounts_set_role(
	CraftPortalAccounts  *self,
	const gchar          *name,
	CraftPortalRole       role,
	GError              **error
){
	g_autofree gchar *key = NULL;
	Account *a;
	gboolean ok;

	g_return_val_if_fail(CRAFT_IS_PORTAL_ACCOUNTS(self), FALSE);
	if (role == CRAFT_PORTAL_ROLE_NONE || name == NULL)
	{
		g_set_error_literal(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "the role is viewer, player or admin");
		return FALSE;
	}
	key = g_ascii_strdown(name, -1);
	g_mutex_lock(&self->lock);
	a = g_hash_table_lookup(self->accounts, key);
	if (a == NULL)
	{
		g_mutex_unlock(&self->lock);
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "there is no account %s", name);
		return FALSE;
	}
	a->role = role;
	ok = save_locked(self, error);
	g_mutex_unlock(&self->lock);
	return ok;
}

/**
 * craft_portal_accounts_remove:
 * @self: the accounts
 * @name: an account
 * @error: return location for a #GError
 *
 * Deletes an account (and any code issued for it) and saves the file.
 *
 * Returns: %TRUE when removed and saved
 */
gboolean
craft_portal_accounts_remove(
	CraftPortalAccounts  *self,
	const gchar          *name,
	GError              **error
){
	g_autofree gchar *key = NULL;
	gboolean ok;

	g_return_val_if_fail(CRAFT_IS_PORTAL_ACCOUNTS(self), FALSE);
	if (name == NULL)
	{
		g_set_error_literal(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no account named");
		return FALSE;
	}
	key = g_ascii_strdown(name, -1);
	g_mutex_lock(&self->lock);
	g_hash_table_remove(self->codes, key);
	if (!g_hash_table_remove(self->accounts, key))
	{
		g_mutex_unlock(&self->lock);
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "there is no account %s", name);
		return FALSE;
	}
	update_setup_code(self);
	ok = save_locked(self, error);
	g_mutex_unlock(&self->lock);
	return ok;
}

/**
 * craft_portal_accounts_verify:
 * @self: the accounts
 * @name: (nullable): the name typed
 * @password: (nullable): the password typed
 * @out_name: (out) (optional) (transfer full): the account's name as stored
 *
 * Checks a login.  The PBKDF2 work happens outside the lock, and an
 * unknown name costs as much as a wrong password (a dummy verifier is
 * checked), so timing does not reveal which names exist.
 *
 * Returns: the account's role; %CRAFT_PORTAL_ROLE_NONE when the name or
 *   password is wrong
 */
CraftPortalRole
craft_portal_accounts_verify(
	CraftPortalAccounts *self,
	const gchar         *name,
	const gchar         *password,
	gchar              **out_name
){
	/* a verifier for no password anyone can type (its hash is all zeros) */
	static const gchar dummy[] = SCHEME "$600000$00000000000000000000000000000000$"
	                             "0000000000000000000000000000000000000000000000000000000000000000";
	g_autofree gchar *key = NULL;
	g_autofree gchar *verifier = NULL;
	g_autofree gchar *stored_name = NULL;
	CraftPortalRole role = CRAFT_PORTAL_ROLE_NONE;
	Account *a;

	g_return_val_if_fail(CRAFT_IS_PORTAL_ACCOUNTS(self), CRAFT_PORTAL_ROLE_NONE);
	if (out_name != NULL)
		*out_name = NULL;
	if (name != NULL && craft_portal_account_name_valid(name))
	{
		key = g_ascii_strdown(name, -1);
		g_mutex_lock(&self->lock);
		a = g_hash_table_lookup(self->accounts, key);
		if (a != NULL && a->verifier != NULL)
		{
			verifier = g_strdup(a->verifier);
			stored_name = g_strdup(a->name);
			role = a->role;
		}
		g_mutex_unlock(&self->lock);
	}
	if (!craft_portal_password_verify(verifier != NULL ? verifier : dummy, password) || verifier == NULL)
		return CRAFT_PORTAL_ROLE_NONE;
	if (out_name != NULL)
		*out_name = g_steal_pointer(&stored_name);
	return role;
}

/**
 * craft_portal_accounts_issue_code:
 * @self: the accounts
 * @name: who it signs in as (a player's name)
 * @role: the role the code grants
 *
 * A one-time login code for @name, valid for %CRAFT_PORTAL_CODE_SECONDS.
 * It replaces any code issued to @name before.  No account is needed:
 * a player who never set a password signs in with it.
 *
 * Returns: (transfer full): the code (ten hex digits)
 */
gchar *
craft_portal_accounts_issue_code(
	CraftPortalAccounts *self,
	const gchar         *name,
	CraftPortalRole      role
){
	LoginCode *c;

	g_return_val_if_fail(CRAFT_IS_PORTAL_ACCOUNTS(self), NULL);
	g_return_val_if_fail(craft_portal_account_name_valid(name), NULL);
	c = g_new0(LoginCode, 1);
	c->code = htmx_secret_new_hex(CODE_BYTES);
	c->role = role;
	c->expires = g_get_monotonic_time() + (gint64)CRAFT_PORTAL_CODE_SECONDS * G_USEC_PER_SEC;
	g_mutex_lock(&self->lock);
	/*
	 * Fix: CWE-770: a code nobody redeemed stayed in the table for good (it
	 * was only dropped when someone tried it), so a stream of joins under
	 * fresh names, each asking for a code, grew it without end.  Expired
	 * ones go whenever a new one is issued.
	 */
	{
		GHashTableIter iter;
		gpointer v;
		gint64 now = g_get_monotonic_time();

		g_hash_table_iter_init(&iter, self->codes);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			if (((LoginCode *)v)->expires <= now)
				g_hash_table_iter_remove(&iter);
		}
	}
	g_hash_table_replace(self->codes, g_ascii_strdown(name, -1), c);
	g_mutex_unlock(&self->lock);
	return g_strdup(c->code);
}

/**
 * craft_portal_accounts_redeem_code:
 * @self: the accounts
 * @name: (nullable): the name typed
 * @code: (nullable): the code typed (dashes and spaces ignored)
 * @out_name: (out) (optional) (transfer full): the name, as the player has it
 *
 * Signs in with a one-time code; a right code is used up, a wrong one is
 * not (the login form is rate limited instead).
 *
 * Returns: the role it grants; %CRAFT_PORTAL_ROLE_NONE when wrong or expired
 */
CraftPortalRole
craft_portal_accounts_redeem_code(
	CraftPortalAccounts *self,
	const gchar         *name,
	const gchar         *code,
	gchar              **out_name
){
	g_autofree gchar *key = NULL;
	g_autofree gchar *typed = NULL;
	CraftPortalRole role = CRAFT_PORTAL_ROLE_NONE;
	LoginCode *c;
	const gchar *p;
	GString *clean;

	g_return_val_if_fail(CRAFT_IS_PORTAL_ACCOUNTS(self), CRAFT_PORTAL_ROLE_NONE);
	if (out_name != NULL)
		*out_name = NULL;
	if (!craft_portal_account_name_valid(name) || code == NULL)
		return CRAFT_PORTAL_ROLE_NONE;
	clean = g_string_new(NULL);
	for (p = code; *p != '\0' && clean->len < 64; p++)
	{
		if (g_ascii_isxdigit(*p))
			g_string_append_c(clean, g_ascii_tolower(*p));
	}
	typed = g_string_free(clean, FALSE);
	key = g_ascii_strdown(name, -1);
	g_mutex_lock(&self->lock);
	c = g_hash_table_lookup(self->codes, key);
	if (c != NULL && c->expires <= g_get_monotonic_time())
	{
		g_hash_table_remove(self->codes, key);
		c = NULL;
	}
	if (c != NULL && htmx_secret_equals(c->code, typed))
	{
		role = c->role;
		g_hash_table_remove(self->codes, key);
	}
	g_mutex_unlock(&self->lock);
	if (role != CRAFT_PORTAL_ROLE_NONE && out_name != NULL)
		*out_name = g_strdup(name);
	return role;
}

/**
 * craft_portal_accounts_dup_setup_code:
 * @self: the accounts
 *
 * The code that creates the first administrator; there is one exactly
 * while no account exists (the server prints it at startup).
 *
 * Returns: (transfer full) (nullable): the code
 */
gchar *
craft_portal_accounts_dup_setup_code(
	CraftPortalAccounts *self
){
	gchar *code;

	g_return_val_if_fail(CRAFT_IS_PORTAL_ACCOUNTS(self), NULL);
	g_mutex_lock(&self->lock);
	code = g_strdup(self->setup_code);
	g_mutex_unlock(&self->lock);
	return code;
}

/**
 * craft_portal_accounts_redeem_setup:
 * @self: the accounts
 * @code: the setup code typed
 * @name: the first administrator's name
 * @password: their password
 * @error: return location for a #GError
 *
 * Creates the first administrator, once: the code is gone as soon as any
 * account exists.
 *
 * Returns: %TRUE when the account was created
 */
gboolean
craft_portal_accounts_redeem_setup(
	CraftPortalAccounts  *self,
	const gchar          *code,
	const gchar          *name,
	const gchar          *password,
	GError              **error
){
	g_autofree gchar *typed = NULL;
	g_autofree gchar *verifier = NULL;
	Account *a;
	gboolean ok;

	g_return_val_if_fail(CRAFT_IS_PORTAL_ACCOUNTS(self), FALSE);
	if (!craft_portal_account_name_valid(name))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT,
		            "an account name has 3 to 16 letters, digits or underscores");
		return FALSE;
	}
	if (code != NULL)
	{
		typed = g_strstrip(g_ascii_strdown(code, -1));
	}
	/* hash first (slow), then check and insert under one lock: two
	 * setups racing cannot both make an administrator */
	verifier = craft_portal_password_hash(password, 0, error);
	if (verifier == NULL)
		return FALSE;
	g_mutex_lock(&self->lock);
	if (self->setup_code == NULL || g_hash_table_size(self->accounts) > 0 ||
	    !htmx_secret_equals(self->setup_code, typed))
	{
		g_mutex_unlock(&self->lock);
		g_set_error_literal(error, CRAFT_ERROR, CRAFT_ERROR_DENIED, "that setup code is not right (or setup is done)");
		return FALSE;
	}
	a = g_new0(Account, 1);
	a->name = g_strdup(name);
	a->role = CRAFT_PORTAL_ROLE_ADMIN;
	a->verifier = g_steal_pointer(&verifier);
	g_hash_table_replace(self->accounts, g_ascii_strdown(name, -1), a);
	update_setup_code(self);
	ok = save_locked(self, error);
	g_mutex_unlock(&self->lock);
	return ok;
}
