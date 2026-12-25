/* test-portal.c - the web portal: passwords, accounts, the map, the pages
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Hermetic: the end-to-end tests run a real server on 127.0.0.1 with
 * ephemeral ports and talk HTTP to it with libsoup; files go to a
 * temporary directory.
 */

#include <librecraft.h>
#include "craft-test-bot.h"
#include "server/craft-portal-accounts-private.h"
#include "server/craft-map-private.h"
#include "server/craft-server-private.h"
#include "server/craft-railway-private.h"

#include <libsoup/soup.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <math.h>
#include <string.h>
#include <zlib.h>

/* ── helpers ─────────────────────────────────────────────────────────── */

static gchar *
make_dir(void)
{
	g_autoptr(GError) error = NULL;
	gchar *dir = g_dir_make_tmp("craft-portal-XXXXXX", &error);

	g_assert_no_error(error);
	return dir;
}

static void
rm_rf(
	const gchar *path
){
	g_autoptr(GFile) f = g_file_new_for_path(path);
	g_autoptr(GFileEnumerator) e = NULL;
	GFileInfo *info;

	e = g_file_enumerate_children(f, G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_TYPE,
	                              G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);
	while (e != NULL && (info = g_file_enumerator_next_file(e, NULL, NULL)) != NULL)
	{
		g_autofree gchar *child = g_build_filename(path, g_file_info_get_name(info), NULL);

		if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY)
			rm_rf(child);
		else
			g_remove(child);
		g_object_unref(info);
	}
	g_rmdir(path);
}

static gchar *
hex(
	const guint8 *data,
	gsize         len
){
	GString *s = g_string_new(NULL);
	gsize i;

	for (i = 0; i < len; i++)
		g_string_append_printf(s, "%02x", data[i]);
	return g_string_free(s, FALSE);
}

static guint32
be32(
	const guint8 *p
){
	return ((guint32)p[0] << 24) | ((guint32)p[1] << 16) | ((guint32)p[2] << 8) | (guint32)p[3];
}

/*
 * decode_png:
 *
 * Just enough PNG to read what craft_map_encode_png() writes: RGBA, one
 * IDAT, every row filter 0.  Returns width x height x 4 bytes.
 */
static guint8 *
decode_png(
	GBytes *png,
	guint  *out_w,
	guint  *out_h
){
	static const guint8 sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
	gsize len;
	const guint8 *p = g_bytes_get_data(png, &len);
	gsize at = 8;
	guint w = 0;
	guint h = 0;
	g_autoptr(GByteArray) idat = g_byte_array_new();
	g_autofree guint8 *raw = NULL;
	guint8 *rgba;
	uLongf raw_len;
	guint y;

	g_assert_cmpuint(len, >, 8);
	g_assert_cmpmem(p, 8, sig, 8);
	while (at + 12 <= len)
	{
		guint32 n = be32(p + at);
		const guint8 *type = p + at + 4;

		if (memcmp(type, "IHDR", 4) == 0)
		{
			w = be32(p + at + 8);
			h = be32(p + at + 12);
			g_assert_cmpuint(p[at + 16], ==, 8);
			g_assert_cmpuint(p[at + 17], ==, 6);
		}
		else if (memcmp(type, "IDAT", 4) == 0)
		{
			g_byte_array_append(idat, p + at + 8, n);
		}
		at += 12 + n;
	}
	g_assert_cmpuint(w, >, 0);
	raw_len = (uLongf)(w * 4 + 1) * h;
	raw = g_malloc(raw_len);
	g_assert_cmpint(uncompress(raw, &raw_len, idat->data, idat->len), ==, Z_OK);
	g_assert_cmpuint(raw_len, ==, (gsize)(w * 4 + 1) * h);
	rgba = g_malloc((gsize)w * h * 4);
	for (y = 0; y < h; y++)
	{
		g_assert_cmpuint(raw[y * (w * 4 + 1)], ==, 0);
		memcpy(rgba + (gsize)y * w * 4, raw + y * (w * 4 + 1) + 1, (gsize)w * 4);
	}
	*out_w = w;
	*out_h = h;
	return rgba;
}

/* ── passwords ───────────────────────────────────────────────────────── */

/* RFC 7914 section 11 and the widely published PBKDF2-HMAC-SHA256 vectors */
static void
test_pbkdf2(void)
{
	guint8 out[64];
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	g_autofree gchar *c = NULL;

	craft_portal_pbkdf2_sha256((const guint8 *)"password", 8, (const guint8 *)"salt", 4, 1, out, 32);
	a = hex(out, 32);
	g_assert_cmpstr(a, ==, "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b");
	craft_portal_pbkdf2_sha256((const guint8 *)"password", 8, (const guint8 *)"salt", 4, 2, out, 32);
	b = hex(out, 32);
	g_assert_cmpstr(b, ==, "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43");
	/* two output blocks */
	craft_portal_pbkdf2_sha256((const guint8 *)"passwd", 6, (const guint8 *)"salt", 4, 1, out, 64);
	c = hex(out, 64);
	g_assert_cmpstr(c, ==, "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc"
	                       "49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783");
}

static void
test_password(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *v = craft_portal_password_hash("correct horse", 10000, &error);
	g_autofree gchar *again = NULL;
	gchar *bad;

	g_assert_no_error(error);
	g_assert_true(g_str_has_prefix(v, "pbkdf2-sha256$10000$"));
	g_assert_true(craft_portal_password_verify(v, "correct horse"));
	g_assert_false(craft_portal_password_verify(v, "correct horsE"));
	g_assert_false(craft_portal_password_verify(v, ""));
	g_assert_false(craft_portal_password_verify(v, NULL));
	/* a fresh salt every time */
	again = craft_portal_password_hash("correct horse", 10000, &error);
	g_assert_cmpstr(v, !=, again);

	/* malformed verifiers never match */
	g_assert_false(craft_portal_password_verify("plain", "correct horse"));
	g_assert_false(craft_portal_password_verify("pbkdf2-sha256$1$00$00", "correct horse"));
	g_assert_false(craft_portal_password_verify("md5$10000$x$y", "correct horse"));
	g_assert_false(craft_portal_password_verify(NULL, "correct horse"));

	/* too short */
	bad = craft_portal_password_hash("short", 0, &error);
	g_assert_null(bad);
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT);
}

/* ── accounts ────────────────────────────────────────────────────────── */

static void
test_accounts(void)
{
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *path = g_build_filename(dir, "accounts.yaml", NULL);
	g_autoptr(CraftPortalAccounts) acc = craft_portal_accounts_new(path);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *setup = NULL;
	g_autofree gchar *code = NULL;
	g_autofree gchar *who = NULL;
	g_autofree gchar *stored = NULL;
	g_autoptr(GPtrArray) list = NULL;
	struct stat st;

	g_assert_true(craft_portal_accounts_load(acc, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(craft_portal_accounts_count(acc), ==, 0);

	/* the setup code exists while there is no account, and works once */
	setup = craft_portal_accounts_dup_setup_code(acc);
	g_assert_nonnull(setup);
	g_assert_false(craft_portal_accounts_redeem_setup(acc, "nope", "Boss", "boss password", &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_true(craft_portal_accounts_redeem_setup(acc, setup, "Boss", "boss password", &error));
	g_assert_no_error(error);
	g_assert_null(craft_portal_accounts_dup_setup_code(acc));
	g_assert_false(craft_portal_accounts_redeem_setup(acc, setup, "Other", "boss password", &error));
	g_clear_error(&error);
	g_assert_cmpint(craft_portal_accounts_get_role(acc, "boss"), ==, CRAFT_PORTAL_ROLE_ADMIN);

	/* the file: written, private, read back */
	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
	g_assert_true(craft_portal_accounts_set_password(acc, "alice_1", CRAFT_PORTAL_ROLE_PLAYER, "alice password",
	                                                 &error));
	g_assert_no_error(error);
	{
		g_autoptr(CraftPortalAccounts) back = craft_portal_accounts_new(path);

		g_assert_true(craft_portal_accounts_load(back, &error));
		g_assert_cmpuint(craft_portal_accounts_count(back), ==, 2);
		g_assert_cmpint(craft_portal_accounts_verify(back, "ALICE_1", "alice password", &stored), ==,
		                CRAFT_PORTAL_ROLE_PLAYER);
		g_assert_cmpstr(stored, ==, "alice_1");
		g_assert_cmpint(craft_portal_accounts_verify(back, "alice_1", "wrong password", NULL), ==,
		                CRAFT_PORTAL_ROLE_NONE);
		g_assert_cmpint(craft_portal_accounts_verify(back, "nobody", "alice password", NULL), ==,
		                CRAFT_PORTAL_ROLE_NONE);
	}

	/* a new password keeps the role unless a role is given */
	g_assert_true(craft_portal_accounts_set_password(acc, "alice_1", CRAFT_PORTAL_ROLE_NONE, "another password",
	                                                 &error));
	g_assert_cmpint(craft_portal_accounts_get_role(acc, "alice_1"), ==, CRAFT_PORTAL_ROLE_PLAYER);
	g_assert_true(craft_portal_accounts_set_role(acc, "alice_1", CRAFT_PORTAL_ROLE_VIEWER, &error));
	g_assert_cmpint(craft_portal_accounts_get_role(acc, "alice_1"), ==, CRAFT_PORTAL_ROLE_VIEWER);
	g_assert_false(craft_portal_accounts_set_role(acc, "ghost", CRAFT_PORTAL_ROLE_VIEWER, &error));
	g_clear_error(&error);
	list = craft_portal_accounts_list(acc);
	g_assert_cmpuint(list->len, ==, 2);
	g_assert_cmpstr(((CraftPortalAccountInfo *)g_ptr_array_index(list, 0))->name, ==, "alice_1");

	/* bad names and passwords */
	g_assert_false(craft_portal_accounts_set_password(acc, "no spaces", CRAFT_PORTAL_ROLE_PLAYER, "long enough",
	                                                  &error));
	g_clear_error(&error);
	g_assert_false(craft_portal_accounts_set_password(acc, "bob", CRAFT_PORTAL_ROLE_PLAYER, "short", &error));
	g_clear_error(&error);
	g_assert_false(craft_portal_account_name_valid("ab"));
	g_assert_false(craft_portal_account_name_valid("a<script>"));
	g_assert_true(craft_portal_account_name_valid("Steve_99"));

	/* one-time codes: right once, wrong never, dashes ignored */
	code = craft_portal_accounts_issue_code(acc, "Steve_99", CRAFT_PORTAL_ROLE_PLAYER);
	g_assert_cmpuint(strlen(code), ==, 10);
	g_assert_cmpint(craft_portal_accounts_redeem_code(acc, "Steve_99", "0000000000", NULL), ==,
	                CRAFT_PORTAL_ROLE_NONE);
	{
		g_autofree gchar *dashed = g_strdup_printf("%.5s-%s", code, code + 5);

		g_assert_cmpint(craft_portal_accounts_redeem_code(acc, "steve_99", dashed, &who), ==,
		                CRAFT_PORTAL_ROLE_PLAYER);
		g_assert_cmpstr(who, ==, "steve_99");
		g_assert_cmpint(craft_portal_accounts_redeem_code(acc, "Steve_99", dashed, NULL), ==,
		                CRAFT_PORTAL_ROLE_NONE);
	}

	/* removing the last account brings the setup code back */
	g_assert_true(craft_portal_accounts_remove(acc, "alice_1", &error));
	g_assert_true(craft_portal_accounts_remove(acc, "boss", &error));
	g_assert_no_error(error);
	g_assert_cmpuint(craft_portal_accounts_count(acc), ==, 0);
	g_free(setup);
	setup = craft_portal_accounts_dup_setup_code(acc);
	g_assert_nonnull(setup);
	rm_rf(dir);
}

/* ── the map ─────────────────────────────────────────────────────────── */

typedef struct
{
	GBytes  *png;
	gboolean done;
} TileResult;

static void
on_tile(
	GBytes   *png,
	gpointer  user_data
){
	TileResult *r = user_data;

	r->png = (png != NULL) ? g_bytes_ref(png) : NULL;
	r->done = TRUE;
}

static void
pixel(
	const guint8 *rgba,
	guint         w,
	guint         x,
	guint         y,
	guint8       *out
){
	memcpy(out, rgba + ((gsize)y * w + x) * 4, 4);
}

static void
test_map(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, &error);
	g_autoptr(CraftWorldGenerator) gen = NULL;
	g_autoptr(CraftMap) map = NULL;
	g_autoptr(GBytes) first = NULL;
	g_autoptr(GBytes) second = NULL;
	g_autoptr(LrgVoxelChunk) slab = NULL;
	g_autoptr(GArray) changes = NULL;
	g_autoptr(GMainContext) ctx = g_main_context_new();
	g_autofree guint8 *a = NULL;
	g_autofree guint8 *b = NULL;
	TileResult res = { NULL, FALSE };
	guint16 bricks;
	guint8 want[4];
	guint8 got[4];
	guint8 other[4];
	guint w;
	guint h;
	guint x;
	guint z;
	guint i;

	g_assert_no_error(error);
	gen = craft_world_generator_new(blocks, "flat", 1234, -64, 255, &error);
	g_assert_no_error(error);
	map = craft_map_new(blocks, gen, -64, 255, 1, 64, 16);

	/* a flat world: every pixel solid, all one colour (no slope) */
	first = craft_map_render_tile(map, 0, 0, 0);
	a = decode_png(first, &w, &h);
	g_assert_cmpuint(w, ==, CRAFT_MAP_TILE_SIZE);
	g_assert_cmpuint(h, ==, CRAFT_MAP_TILE_SIZE);
	pixel(a, w, 0, 0, other);
	g_assert_cmpuint(other[3], ==, 255);
	for (z = 0; z < h; z += 17)
		for (x = 0; x < w; x += 13)
		{
			pixel(a, w, x, z, got);
			g_assert_cmpmem(got, 4, other, 4);
		}

	/* a live copy (an edited, unsaved chunk) high up wins: a brick slab over
	 * chunk column (0, 0) shows in exact brick colour, its neighbour does not */
	bricks = lrg_voxel_block_registry_lookup(blocks, "bricks");
	g_assert_cmpuint(bricks, !=, 0);
	lrg_voxel_block_registry_get_color(blocks, bricks, want);
	slab = lrg_voxel_chunk_new();
	for (z = 0; z < 32; z++)
		for (x = 0; x < 32; x++)
			lrg_voxel_chunk_set(slab, x, 5, z, bricks);
	craft_map_update_chunk(map, 0, 6, 0, g_steal_pointer(&slab));
	changes = craft_map_take_changes(map);
	g_assert_cmpuint(changes->len, ==, 2);
	g_assert_cmpint(g_array_index(changes, gint, 0), ==, 0);
	g_assert_cmpint(g_array_index(changes, gint, 1), ==, 0);
	g_assert_cmpuint(craft_map_get_epoch(map), >, 0);

	second = craft_map_render_tile(map, 0, 0, 0);
	b = decode_png(second, &w, &h);
	pixel(b, w, 3, 3, got);
	g_assert_cmpmem(got, 3, want, 3);
	pixel(b, w, 40, 3, got);
	g_assert_cmpmem(got, 4, other, 4);

	/* a save caught up: the live copy goes, the generator's world is back */
	craft_map_forget_chunk(map, 0, 6, 0);
	{
		g_autoptr(GBytes) third = craft_map_render_tile(map, 0, 0, 0);
		g_autofree guint8 *c = decode_png(third, &w, &h);

		pixel(c, w, 3, 3, got);
		g_assert_cmpmem(got, 4, other, 4);
	}

	/* asynchronous requests are cached until a chunk under them changes */
	g_assert_null(craft_map_lookup_tile(map, 1, 0, 0));
	craft_map_request_tile(map, 1, 0, 0, ctx, on_tile, &res, NULL);
	for (i = 0; i < 500 && !res.done; i++)
	{
		g_main_context_iteration(ctx, FALSE);
		g_usleep(10000);
	}
	g_assert_true(res.done);
	g_assert_nonnull(res.png);
	g_bytes_unref(res.png);
	{
		g_autoptr(GBytes) cached = craft_map_lookup_tile(map, 1, 0, 0);

		g_assert_nonnull(cached);
	}
	slab = lrg_voxel_chunk_new();
	craft_map_update_chunk(map, 2, 0, 2, g_steal_pointer(&slab));
	g_assert_null(craft_map_lookup_tile(map, 1, 0, 0));

	/* the drawn area: farther tiles are refused, columns outside it clear */
	craft_map_set_limit(map, 0, 0, 64);
	g_assert_true(craft_map_tile_in_limit(map, 0, 0, 0));
	g_assert_true(craft_map_tile_in_limit(map, 0, -1, -1));
	g_assert_false(craft_map_tile_in_limit(map, 0, 5, 0));
	g_assert_false(craft_map_tile_in_limit(map, 3, 0, 0));
	g_assert_false(craft_map_tile_in_limit(map, -1, 0, 0));
	g_assert_false(craft_map_tile_in_limit(map, 0, G_MAXINT32 / 4, 0));
	{
		g_autoptr(GBytes) edge = craft_map_render_tile(map, 0, -1, 0);
		g_autofree guint8 *c = decode_png(edge, &w, &h);

		pixel(c, w, 0, 0, got);
		g_assert_cmpuint(got[3], ==, 0);
		pixel(c, w, 127, 0, got);
		g_assert_cmpuint(got[3], ==, 255);
	}

	/* after shutdown, requests answer at once with nothing */
	craft_map_shutdown(map);
	res.done = FALSE;
	res.png = NULL;
	craft_map_request_tile(map, 2, 3, 3, ctx, on_tile, &res, NULL);
	for (i = 0; i < 100 && !res.done; i++)
		g_main_context_iteration(ctx, FALSE);
	g_assert_true(res.done);
	g_assert_null(res.png);
}

/* ── the portal over HTTP ────────────────────────────────────────────── */

typedef struct
{
	SoupSession *session;
	guint16      port;
	gchar       *csrf;
	gboolean     htmx_get;  /* GETs carry HX-Request (an htmx refresh) */
} Browser;

static void
browser_init(
	Browser *b,
	guint16  port
){
	g_autoptr(SoupCookieJar) jar = soup_cookie_jar_new();

	b->session = soup_session_new();
	soup_session_add_feature(b->session, SOUP_SESSION_FEATURE(jar));
	b->port = port;
	b->htmx_get = FALSE;
	b->csrf = NULL;
}

static void
browser_clear(
	Browser *b
){
	g_clear_object(&b->session);
	g_clear_pointer(&b->csrf, g_free);
}

/*
 * request:
 *
 * One request, redirects not followed.  @form (nullable) is POSTed with
 * this site's Origin and, when known, the CSRF token.
 */
static gchar *
request(
	Browser     *b,
	const gchar *method,
	const gchar *path,
	GHashTable  *form,
	gboolean     csrf,
	guint       *out_status,
	gchar      **out_location
){
	g_autofree gchar *url = g_strdup_printf("http://127.0.0.1:%u%s", b->port, path);
	g_autofree gchar *origin = g_strdup_printf("http://127.0.0.1:%u", b->port);
	g_autoptr(SoupMessage) msg = NULL;
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;
	SoupMessageHeaders *h;

	if (form != NULL)
		msg = soup_message_new_from_encoded_form(method, url, soup_form_encode_hash(form));
	else
		msg = soup_message_new(method, url);
	soup_message_add_flags(msg, SOUP_MESSAGE_NO_REDIRECT);
	h = soup_message_get_request_headers(msg);
	if (b->htmx_get && g_strcmp0(method, "GET") == 0)
		soup_message_headers_replace(h, "HX-Request", "true");
	if (g_strcmp0(method, "POST") == 0)
	{
		soup_message_headers_replace(h, "Origin", origin);
		soup_message_headers_replace(h, "HX-Request", "true");
		if (csrf && b->csrf != NULL)
			soup_message_headers_replace(h, "X-CSRF-Token", b->csrf);
	}
	body = soup_session_send_and_read(b->session, msg, NULL, &error);
	g_assert_no_error(error);
	*out_status = soup_message_get_status(msg);
	if (out_location != NULL)
	{
		const gchar *loc = soup_message_headers_get_one(soup_message_get_response_headers(msg), "Location");

		if (loc == NULL)
			loc = soup_message_headers_get_one(soup_message_get_response_headers(msg), "HX-Redirect");
		*out_location = g_strdup(loc);
	}
	/* an empty body has no data pointer: still a string */
	if (g_bytes_get_size(body) == 0)
		return g_strdup("");
	return g_strndup(g_bytes_get_data(body, NULL), g_bytes_get_size(body));
}

static gchar *
get(
	Browser     *b,
	const gchar *path,
	guint       *out_status,
	gchar      **out_location
){
	return request(b, "GET", path, NULL, FALSE, out_status, out_location);
}

/* remembers the page's CSRF token (from <body hx-headers>) */
static void
take_csrf(
	Browser     *b,
	const gchar *page
){
	const gchar *at = strstr(page, "X-CSRF-Token\": \"");

	g_assert_nonnull(at);
	at += strlen("X-CSRF-Token\": \"");
	g_free(b->csrf);
	b->csrf = g_strndup(at, 64);
}

static GHashTable *
form_new(
	const gchar *first_key,
	...
) G_GNUC_NULL_TERMINATED;

static GHashTable *
form_new(
	const gchar *first_key,
	...
){
	GHashTable *f = g_hash_table_new(g_str_hash, g_str_equal);
	va_list args;
	const gchar *k;

	va_start(args, first_key);
	for (k = first_key; k != NULL; k = va_arg(args, const gchar *))
		g_hash_table_insert(f, (gpointer)k, va_arg(args, gchar *));
	va_end(args);
	return f;
}

static CraftConfig *
portal_config(
	const gchar *accounts,
	gboolean     auth
){
	g_autoptr(GError) error = NULL;
	CraftConfig *c = craft_config_new();

	g_assert_true(craft_config_set_string(c, "server.world.generator", "flat", &error));
	g_assert_true(craft_config_set_int(c, "server.performance.view_distance", 2, &error));
	g_assert_true(craft_config_set_int(c, "server.performance.vertical_view_distance", 1, &error));
	g_assert_true(craft_config_set_int(c, "server.world.autosave_interval", 0, &error));
	g_assert_true(craft_config_set_int(c, "server.network.port", 0, &error));
	g_assert_true(craft_config_set_string(c, "server.network.bind_address", "127.0.0.1", &error));
	g_assert_true(craft_config_set_boolean(c, "server.web.enabled", TRUE, &error));
	g_assert_true(craft_config_set_int(c, "server.web.port", 0, &error));
	g_assert_true(craft_config_set_boolean(c, "server.web.portal.enabled", TRUE, &error));
	g_assert_true(craft_config_set_string(c, "server.web.portal.auth.accounts_file", accounts, &error));
	g_assert_true(craft_config_set_boolean(c, "server.web.portal.auth.enabled", auth, &error));
	g_assert_true(craft_config_set_int(c, "server.web.portal.map.radius", 256, &error));
	g_assert_no_error(error);
	return c;
}

/*
 * the portal end to end: first-run setup, sign-in, the dashboard, the
 * console, chat (through the server and back), tiles, the live stream,
 * the forgery checks, sign-out
 */
static void
test_web(void)
{
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *world = g_build_filename(dir, "world", NULL);
	g_autofree gchar *accounts = g_build_filename(dir, "portal-accounts.yaml", NULL);
	g_autoptr(CraftConfig) config = portal_config(accounts, TRUE);
	g_autoptr(CraftServer) server = craft_server_new(config, world);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *setup = NULL;
	Browser b;
	Browser stranger;
	guint status = 0;
	guint i;

	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);
	browser_init(&b, craft_server_get_web_port(server));
	browser_init(&stranger, craft_server_get_web_port(server));

	/* no account yet: everything leads to the setup page */
	{
		g_autofree gchar *loc = NULL;
		g_autofree gchar *body = get(&b, "/", &status, &loc);

		g_assert_cmpuint(status, ==, 303);
		g_assert_true(g_str_has_suffix(loc, "/setup"));
	}

	/* setup: a wrong code, a foreign Origin, then the real code */
	setup = craft_portal_accounts_dup_setup_code(server->portal_accounts);
	g_assert_nonnull(setup);
	{
		g_autoptr(GHashTable) f = form_new("code", "0000000000", "name", "Boss", "password", "boss password",
		                                   "password2", "boss password", NULL);
		g_autofree gchar *body = request(&b, "POST", "/setup", f, FALSE, &status, NULL);

		g_assert_cmpuint(status, ==, 400);
		g_assert_nonnull(strstr(body, "not right"));
	}
	{
		g_autofree gchar *url = g_strdup_printf("http://127.0.0.1:%u/setup", b.port);
		g_autoptr(GHashTable) f = form_new("code", setup, "name", "Boss", "password", "boss password",
		                                   "password2", "boss password", NULL);
		g_autoptr(SoupMessage) msg = soup_message_new_from_encoded_form("POST", url, soup_form_encode_hash(f));
		g_autoptr(GBytes) body = NULL;

		soup_message_add_flags(msg, SOUP_MESSAGE_NO_REDIRECT);
		soup_message_headers_replace(soup_message_get_request_headers(msg), "Origin", "https://evil.example");
		body = soup_session_send_and_read(b.session, msg, NULL, &error);
		g_assert_no_error(error);
		g_assert_cmpuint(soup_message_get_status(msg), ==, 403);
	}
	{
		g_autoptr(GHashTable) f = form_new("code", setup, "name", "Boss", "password", "boss password",
		                                   "password2", "boss password", NULL);
		g_autofree gchar *loc = NULL;
		g_autofree gchar *body = request(&b, "POST", "/setup", f, FALSE, &status, &loc);

		g_assert_cmpuint(status, ==, 303);
		g_assert_true(g_str_has_suffix(loc, "/admin"));
	}
	g_assert_cmpint(craft_portal_accounts_get_role(server->portal_accounts, "boss"), ==, CRAFT_PORTAL_ROLE_ADMIN);

	/* signed in as an administrator */
	{
		g_autofree gchar *page = get(&b, "/admin", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, "Portal accounts"));
		take_csrf(&b, page);
	}
	{
		g_autofree gchar *page = get(&b, "/", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, "map-config"));
		g_assert_nonnull(strstr(page, "sse-connect=\"/events\""));
	}

	/* the console: runs, answers; without the token: refused */
	{
		g_autoptr(GHashTable) f = form_new("command", "list", NULL);
		g_autofree gchar *body = request(&b, "POST", "/admin/command", f, TRUE, &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(body, "0 online"));
	}
	{
		g_autoptr(GHashTable) f = form_new("command", "list", NULL);
		g_autofree gchar *body = request(&b, "POST", "/admin/command", f, FALSE, &status, NULL);

		g_assert_cmpuint(status, ==, 403);
	}

	/* chat goes through the server's global tick and comes back */
	{
		g_autoptr(GHashTable) f = form_new("text", "hi <from> the web", NULL);
		g_autofree gchar *body = request(&b, "POST", "/chat", f, TRUE, &status, NULL);

		g_assert_cmpuint(status, ==, 204);
	}
	for (i = 0; i < 300; i++)
	{
		g_autofree gchar *chat = get(&b, "/chat", &status, NULL);

		if (strstr(chat, "[web] &lt;Boss&gt; hi &lt;from&gt; the web") != NULL)
			break;
		g_usleep(20000);
	}
	g_assert_cmpuint(i, <, 300);

	/* tiles: drawn on a worker, then cached; outside the radius: none */
	for (i = 0; i < 2; i++)
	{
		g_autofree gchar *png = get(&b, "/map/tile/0/0/0.png", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_cmpmem(png, 4, "\211PNG", 4);
	}
	{
		g_autofree gchar *body = get(&b, "/map/tile/0/99/0.png", &status, NULL);

		g_assert_cmpuint(status, ==, 404);
	}

	/* the live stream opens for the signed in, not for strangers */
	{
		g_autofree gchar *url = g_strdup_printf("http://127.0.0.1:%u/events", b.port);
		g_autoptr(SoupMessage) msg = soup_message_new("GET", url);
		g_autoptr(GInputStream) in = soup_session_send(b.session, msg, NULL, &error);
		gchar buf[64];
		gssize n;

		g_assert_no_error(error);
		g_assert_cmpuint(soup_message_get_status(msg), ==, 200);
		g_assert_cmpstr(soup_message_headers_get_content_type(soup_message_get_response_headers(msg), NULL), ==,
		                "text/event-stream");
		n = g_input_stream_read(in, buf, sizeof buf, NULL, &error);
		g_assert_cmpint(n, >, 0);
		g_input_stream_close(in, NULL, NULL);
	}
	{
		g_autofree gchar *body = get(&stranger, "/events", &status, NULL);

		g_assert_cmpuint(status, ==, 403);
	}
	{
		g_autofree gchar *loc = NULL;
		g_autofree gchar *body = get(&stranger, "/", &status, &loc);

		g_assert_cmpuint(status, ==, 303);
		g_assert_true(g_str_has_suffix(loc, "/login"));
	}
	{
		g_autofree gchar *body = get(&stranger, "/map/tile/0/0/0.png", &status, NULL);

		g_assert_cmpuint(status, ==, 403);
	}

	/* a stranger signs in: a wrong password, then the right one */
	{
		g_autoptr(GHashTable) f = form_new("kind", "password", "name", "Boss", "secret", "not it at all", NULL);
		g_autofree gchar *body = request(&stranger, "POST", "/login", f, FALSE, &status, NULL);

		g_assert_cmpuint(status, ==, 401);
	}
	{
		g_autoptr(GHashTable) f = form_new("kind", "password", "name", "boss", "secret", "boss password", NULL);
		g_autofree gchar *loc = NULL;
		g_autofree gchar *body = request(&stranger, "POST", "/login", f, FALSE, &status, &loc);

		g_assert_cmpuint(status, ==, 303);
		g_assert_true(g_str_has_suffix(loc, "/"));
	}
	{
		g_autofree gchar *body = get(&stranger, "/admin", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
	}

	/* signing out ends the session */
	{
		g_autoptr(GHashTable) f = form_new("x", "y", NULL);
		g_autofree gchar *body = request(&b, "POST", "/logout", f, TRUE, &status, NULL);
		g_autofree gchar *after = get(&b, "/admin", &status, NULL);

		g_assert_cmpuint(status, ==, 303);
	}

	browser_clear(&b);
	browser_clear(&stranger);
	craft_server_stop(server, NULL);
	rm_rf(dir);
}

/* auth off: every visitor has the anonymous role (viewer: no chat, no admin) */
static void
test_web_open(void)
{
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *world = g_build_filename(dir, "world", NULL);
	g_autofree gchar *accounts = g_build_filename(dir, "portal-accounts.yaml", NULL);
	g_autoptr(CraftConfig) config = portal_config(accounts, FALSE);
	g_autoptr(CraftServer) server = craft_server_new(config, world);
	g_autoptr(GError) error = NULL;
	Browser b;
	guint status = 0;

	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);
	browser_init(&b, craft_server_get_web_port(server));
	{
		g_autofree gchar *page = get(&b, "/", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_null(strstr(page, "chat-form"));
	}
	{
		g_autoptr(GHashTable) f = form_new("text", "hello", "name", "guest_1", NULL);
		g_autofree gchar *body = request(&b, "POST", "/chat", f, FALSE, &status, NULL);

		g_assert_cmpuint(status, ==, 403);
	}
	{
		g_autofree gchar *body = get(&b, "/admin", &status, NULL);

		g_assert_cmpuint(status, ==, 403);
	}
	{
		/* where a party is: only for the signed in (0.72) */
		g_autofree gchar *body = get(&b, "/api/party", &status, NULL);

		g_assert_cmpuint(status, ==, 403);
	}
	{
		/* the power page is for players (0.36) */
		g_autofree gchar *body = get(&b, "/power", &status, NULL);

		g_assert_cmpuint(status, ==, 403);
	}
	{
		g_autofree gchar *png = get(&b, "/map/tile/0/0/0.png", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
	}
	browser_clear(&b);
	craft_server_stop(server, NULL);
	rm_rf(dir);
}


/* player_sign_in: @b as @name, who has an account with that password */
static void
player_sign_in(
	Browser     *b,
	const gchar *name
){
	g_autoptr(GHashTable) f = form_new("kind", "password", "name", name, "secret", "a long password", NULL);
	g_autofree gchar *body = NULL;
	guint status = 0;

	body = request(b, "POST", "/login", f, FALSE, &status, NULL);
	g_assert_cmpuint(status, ==, 303);
}

/* the map's party (0.72): one's own members and markers, nobody else's */
static void
test_party_portal(void)
{
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *world = g_build_filename(dir, "world", NULL);
	g_autofree gchar *accounts = g_build_filename(dir, "portal-accounts.yaml", NULL);
	g_autoptr(CraftConfig) config = portal_config(accounts, TRUE);
	g_autoptr(CraftServer) server = craft_server_new(config, world);
	g_autoptr(GError) error = NULL;
	Browser ann;
	Browser cat;
	Browser stranger;
	Bot *a;
	Bot *b;
	guint status = 0;
	guint i;

	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);
	g_assert_true(craft_portal_accounts_set_password(server->portal_accounts, "Ann", CRAFT_PORTAL_ROLE_PLAYER, "a long password", &error));
	g_assert_true(craft_portal_accounts_set_password(server->portal_accounts, "Cat", CRAFT_PORTAL_ROLE_PLAYER, "a long password", &error));
	g_assert_no_error(error);
	browser_init(&ann, craft_server_get_web_port(server));
	browser_init(&cat, craft_server_get_web_port(server));
	browser_init(&stranger, craft_server_get_web_port(server));
	player_sign_in(&ann, "Ann");
	player_sign_in(&cat, "Cat");
	{
		g_autofree gchar *body = get(&ann, "/api/party", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_cmpstr(body, ==, "[]");
	}
	{
		g_autofree gchar *body = get(&stranger, "/api/party", &status, NULL);

		g_assert_cmpuint(status, ==, 403);
	}

	a = bot_join(server, "Ann");
	b = bot_join(server, "Bob");
	BOT_WAIT(a, a->id != 0);
	BOT_WAIT(b, b->id != 0);
	bot_send(a, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/party invite Bob"));
	BOT_WAIT(b, bot_chat_contains(b, "/party join"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/party join"));
	BOT_WAIT(a, bot_chat_contains(a, "Bob joined"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/party mark 12 70 34 <b>Well</b>"));
	BOT_WAIT(a, bot_chat_contains(a, "marked"));

	/* the snapshot follows within its second or so */
	for (i = 0; i < 200; i++)
	{
		g_autofree gchar *body = get(&ann, "/api/party", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		if (strstr(body, "Bob") != NULL && strstr(body, "Well") != NULL)
			break;
		bot_pump(a, 10);
		bot_pump(b, 10);
	}
	g_assert_cmpuint(i, <, 200);
	/* Cat is in none: nothing, though there is a party */
	{
		g_autofree gchar *body = get(&cat, "/api/party", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_cmpstr(body, ==, "[]");
	}
	bot_free(a);
	bot_free(b);
	browser_clear(&ann);
	browser_clear(&cat);
	browser_clear(&stranger);
	craft_server_stop(server, NULL);
	rm_rf(dir);
}

/* ── security regressions ────────────────────────────────────────────── */

/* a scripted player on an in-process connection */
static Bot *
join_local(
	CraftServer *server,
	const gchar *name
){
	CraftConnection *client = NULL;
	CraftConnection *server_end = NULL;
	Bot *b;

	craft_local_connection_new_pair(&client, &server_end);
	craft_server_add_connection(server, server_end);
	g_object_unref(server_end);
	b = bot_new(client);
	craft_connection_send(client, craft_packet_new_printf(CRAFT_PACKET_HELLO, "(uss)", CRAFT_PROTOCOL_VERSION, name, "test"));
	return b;
}

/*
 * the power page (0.36): a generator feeding an auto-crafter down a cable
 * shows up as one AC network with its supply, demand and wire; the page's
 * refresh (an htmx request) answers with the rows alone
 */
static void
test_power_page(void)
{
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *world = g_build_filename(dir, "world", NULL);
	g_autofree gchar *accounts = g_build_filename(dir, "portal-accounts.yaml", NULL);
	g_autoptr(CraftConfig) config = portal_config(accounts, FALSE);
	g_autoptr(CraftServer) server = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *page = NULL;
	Browser b;
	Bot *bot;
	guint status = 0;
	guint i;
	gint x;
	gint z;

	g_assert_true(craft_config_set_string(config, "server.web.portal.auth.anonymous_role", "player", &error));
	server = craft_server_new(config, world);
	craft_server_set_owner(server, "Boss");
	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);
	browser_init(&b, craft_server_get_web_port(server));
	page = get(&b, "/power", &status, NULL);
	g_assert_cmpuint(status, ==, 200);
	g_assert_nonnull(strstr(page, "No power networks are loaded."));
	g_assert_nonnull(strstr(page, "href=\"/power\""));
	g_clear_pointer(&page, g_free);

	bot = join_local(server, "Boss");
	for (i = 0; i < 400 && bot->id == 0; i++)
		bot_pump(bot, 25);
	g_assert_cmpuint(bot->id, !=, 0);
	x = (gint)floor(bot->spawn[0]) + 2;
	z = (gint)floor(bot->spawn[2]) + 2;
	/* the chunks there first (slow while the whole suite runs) */
	for (i = 0; i < 1200 && (bot_block(bot, x, 65, z) < 0 || bot_block(bot, x + 3, 65, z) < 0); i++)
		bot_pump(bot, 25);
	g_assert_cmpint(bot_block(bot, x + 3, 65, z), >=, 0);
	{
		gchar *lines[] = {
			g_strdup_printf("/fill %d 65 %d %d 65 %d small_generator", x, z, x, z),
			g_strdup_printf("/fill %d 65 %d %d 65 %d cable", x + 1, z, x + 2, z),
			g_strdup_printf("/fill %d 65 %d %d 65 %d auto_crafter", x + 3, z, x + 3, z),
			g_strdup_printf("/put %d 65 %d gasoline_canister 16", x, z),
			NULL
		};

		for (i = 0; lines[i] != NULL; i++)
		{
			craft_connection_send(bot->conn, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", lines[i]));
			g_free(lines[i]);
		}
	}
	{
		g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, &error);
		gint crafter = lrg_voxel_block_registry_lookup(blocks, "auto_crafter");

		for (i = 0; i < 1200 && bot_block(bot, x + 3, 65, z) != crafter; i++)
			bot_pump(bot, 25);
		g_assert_cmpint(bot_block(bot, x + 3, 65, z), ==, crafter);
	}
	/* the snapshot comes a few times a second (up to 30 s: the suite runs in parallel) */
	for (i = 0; i < 300; i++)
	{
		bot_pump(bot, 100);
		page = get(&b, "/power", &status, NULL);
		if (strstr(page, "AC wire (240 V)") != NULL && strstr(page, "240 V</td>") != NULL)
			break;
		if (i + 1 == 300)
			g_test_message("last page: %s", page);
		g_clear_pointer(&page, g_free);
	}
	g_assert_nonnull(page);
	g_test_message("%s", strstr(page, "<dl class=\"stats\">"));
	g_assert_nonnull(strstr(page, "2 wire, 2 devices"));
	g_assert_nonnull(strstr(page, "<dt>Networks</dt><dd>1</dd>"));
	g_clear_pointer(&page, g_free);
	{
		g_autofree gchar *rows = NULL;

		b.htmx_get = TRUE;
		rows = get(&b, "/power", &status, NULL);
		b.htmx_get = FALSE;
		g_assert_cmpuint(status, ==, 200);
		g_assert_null(strstr(rows, "<html"));
		g_assert_nonnull(strstr(rows, "power-table"));
	}
	bot_free(bot);
	browser_clear(&b);
	craft_server_stop(server, NULL);
	rm_rf(dir);
}

typedef struct
{
	gboolean done;
	gssize   n;
} ReadState;

static void
on_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ReadState *r = user_data;
	g_autoptr(GError) error = NULL;

	r->n = g_input_stream_read_finish(G_INPUT_STREAM(source), result, &error);
	r->done = TRUE;
}

/* whether the stream reaches its end (or breaks) within @seconds */
static gboolean
stream_ends(
	GInputStream *in,
	guint         seconds
){
	gint64 until = g_get_monotonic_time() + (gint64)seconds * G_USEC_PER_SEC;
	g_autoptr(GCancellable) cancel = g_cancellable_new();
	gchar buf[65536];

	while (g_get_monotonic_time() < until)
	{
		ReadState r = { FALSE, 0 };

		g_input_stream_read_async(in, buf, sizeof buf, G_PRIORITY_DEFAULT, cancel, on_read, &r);
		while (!r.done && g_get_monotonic_time() < until)
		{
			g_main_context_iteration(NULL, FALSE);
			g_usleep(2000);
		}
		if (!r.done)
		{
			g_cancellable_cancel(cancel);
			while (!r.done)
				g_main_context_iteration(NULL, TRUE);
			return FALSE;
		}
		if (r.n <= 0)
			return TRUE;
	}
	return FALSE;
}

static GInputStream *
stream_open(
	Browser *b
){
	g_autofree gchar *url = g_strdup_printf("http://127.0.0.1:%u/events", b->port);
	g_autoptr(SoupMessage) msg = soup_message_new("GET", url);
	g_autoptr(GError) error = NULL;
	GInputStream *in = soup_session_send(b->session, msg, NULL, &error);
	gchar buf[64];

	g_assert_no_error(error);
	g_assert_cmpuint(soup_message_get_status(msg), ==, 200);
	/* the "hello" comment */
	g_assert_cmpint(g_input_stream_read(in, buf, sizeof buf, NULL, &error), >, 0);
	return in;
}

static void
sign_in(
	Browser     *b,
	const gchar *name,
	const gchar *password
){
	g_autoptr(GHashTable) f = form_new("kind", "password", "name", name, "secret", password, NULL);
	g_autofree gchar *body = NULL;
	g_autofree gchar *page = NULL;
	guint status = 0;

	body = request(b, "POST", "/login", f, FALSE, &status, NULL);
	g_assert_cmpuint(status, ==, 303);
	page = get(b, "/account", &status, NULL);
	g_assert_cmpuint(status, ==, 200);
	take_csrf(b, page);
}

/*
 * Log lines the portal wrote, for the log checks.  The library logs with
 * structured logging (G_LOG_USE_STRUCTURED), which handlers set with
 * g_log_set_handler() never see: a writer function (set once per process)
 * copies each message into the array while a test has one installed.
 */
static GMutex capture_lock;
static GPtrArray *capture_lines = NULL;

static GLogWriterOutput
capture_writer(
	GLogLevelFlags         level,
	const GLogField       *fields,
	gsize                  n_fields,
	gpointer               user_data
){
	gsize i;

	(void)user_data;
	g_mutex_lock(&capture_lock);
	for (i = 0; capture_lines != NULL && i < n_fields; i++)
	{
		if (g_strcmp0(fields[i].key, "MESSAGE") == 0 && fields[i].value != NULL)
			g_ptr_array_add(capture_lines, g_strdup(fields[i].value));
	}
	g_mutex_unlock(&capture_lock);
	return g_log_writer_default(level, fields, n_fields, NULL);
}

static void
capture_start(
	GPtrArray *lines
){
	static gboolean installed = FALSE;

	if (!installed)
	{
		g_log_set_writer_func(capture_writer, NULL, NULL);
		installed = TRUE;
	}
	g_mutex_lock(&capture_lock);
	capture_lines = lines;
	g_mutex_unlock(&capture_lock);
}

static void
capture_clear(void)
{
	g_mutex_lock(&capture_lock);
	if (capture_lines != NULL)
		g_ptr_array_set_size(capture_lines, 0);
	g_mutex_unlock(&capture_lock);
}

static gboolean
logged(
	GPtrArray   *lines,
	const gchar *needle
){
	gboolean found = FALSE;
	guint i;

	g_mutex_lock(&capture_lock);
	for (i = 0; i < lines->len; i++)
	{
		if (strstr(g_ptr_array_index(lines, i), needle) != NULL)
			found = TRUE;
	}
	g_mutex_unlock(&capture_lock);
	return found;
}

/* whether no captured line holds a newline or an escape */
static gboolean
logged_clean(
	GPtrArray *lines
){
	gboolean clean = TRUE;
	guint i;

	g_mutex_lock(&capture_lock);
	for (i = 0; i < lines->len; i++)
	{
		if (strchr(g_ptr_array_index(lines, i), '\n') != NULL || strchr(g_ptr_array_index(lines, i), '\033') != NULL)
			clean = FALSE;
	}
	g_mutex_unlock(&capture_lock);
	return clean;
}

/* a request the server hangs up on, or refuses, is no 2xx */
static gboolean
refused_big(
	Browser *b,
	gsize    size
){
	g_autofree gchar *url = g_strdup_printf("http://127.0.0.1:%u/login", b->port);
	g_autofree gchar *origin = g_strdup_printf("http://127.0.0.1:%u", b->port);
	g_autofree gchar *junk = g_malloc(size);
	g_autoptr(SoupMessage) msg = soup_message_new("POST", url);
	g_autoptr(GBytes) payload = NULL;
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;

	memset(junk, 'a', size);
	payload = g_bytes_new(junk, size);
	soup_message_set_request_body_from_bytes(msg, "application/x-www-form-urlencoded", payload);
	soup_message_headers_replace(soup_message_get_request_headers(msg), "Origin", origin);
	soup_message_add_flags(msg, SOUP_MESSAGE_NO_REDIRECT);
	body = soup_session_send_and_read(b->session, msg, NULL, &error);
	return body == NULL || soup_message_get_status(msg) >= 400;
}

/*
 * what the portal must not let through: a stream that outlives its
 * sign-in, sessions that outlive a password, log lines forged by a name,
 * a password in the log, a body of any size, a code that grants more than
 * the player is, a password changed by whoever typed a name
 */
static void
test_web_security(void)
{
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *world = g_build_filename(dir, "world", NULL);
	g_autofree gchar *accounts = g_build_filename(dir, "portal-accounts.yaml", NULL);
	g_autoptr(CraftConfig) config = portal_config(accounts, TRUE);
	g_autoptr(CraftServer) server = craft_server_new(config, world);
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) lines = g_ptr_array_new_with_free_func(g_free);
	GInputStream *stream;
	Browser b;
	Browser p;
	Browser p2;
	Bot *bot;
	guint status = 0;
	guint i;

	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);
	g_assert_true(craft_portal_accounts_set_password(server->portal_accounts, "boss", CRAFT_PORTAL_ROLE_ADMIN,
	                                                 "boss password", &error));
	g_assert_true(craft_portal_accounts_set_password(server->portal_accounts, "peon_1", CRAFT_PORTAL_ROLE_ADMIN,
	                                                 "peon password", &error));
	g_assert_true(craft_portal_accounts_set_password(server->portal_accounts, "peon_2", CRAFT_PORTAL_ROLE_ADMIN,
	                                                 "peon password", &error));
	g_assert_no_error(error);
	capture_start(lines);
	browser_init(&b, craft_server_get_web_port(server));
	browser_init(&p, craft_server_get_web_port(server));
	browser_init(&p2, craft_server_get_web_port(server));
	sign_in(&b, "boss", "boss password");

	/* a live stream ends with the account it was opened for */
	sign_in(&p, "peon_1", "peon password");
	stream = stream_open(&p);
	{
		g_autoptr(GHashTable) f = form_new("name", "peon_1", NULL);
		g_autofree gchar *body = request(&b, "POST", "/admin/accounts/delete", f, TRUE, &status, NULL);

		g_assert_cmpuint(status, ==, 200);
	}
	g_assert_true(stream_ends(stream, 5));
	g_object_unref(stream);

	/* ... and with a sign-out */
	sign_in(&p2, "peon_2", "peon password");
	stream = stream_open(&p2);
	{
		g_autoptr(GHashTable) f = form_new("x", "y", NULL);
		g_autofree gchar *body = request(&p2, "POST", "/logout", f, TRUE, &status, NULL);

		/* htmx gets an HX-Redirect */
		g_assert_cmpuint(status, ==, 200);
	}
	g_assert_true(stream_ends(stream, 5));
	g_object_unref(stream);

	/* an administrator resetting a password ends the sessions of the old one */
	g_assert_true(craft_portal_accounts_set_password(server->portal_accounts, "peon_1", CRAFT_PORTAL_ROLE_ADMIN,
	                                                 "peon password", &error));
	sign_in(&p, "peon_1", "peon password");
	{
		g_autofree gchar *page = get(&p, "/admin", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
	}
	{
		g_autoptr(GHashTable) f = form_new("name", "peon_1", "role", "admin", "password", "another password", NULL);
		g_autofree gchar *body = request(&b, "POST", "/admin/accounts", f, TRUE, &status, NULL);

		g_assert_cmpuint(status, ==, 200);
	}
	{
		g_autofree gchar *page = get(&p, "/admin", &status, NULL);

		g_assert_cmpuint(status, ==, 303);
	}
	{
		g_autofree gchar *page = get(&b, "/admin", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
	}

	/* changing one's own password keeps that session and ends the others */
	sign_in(&p, "peon_1", "another password");
	sign_in(&p2, "peon_1", "another password");
	{
		g_autoptr(GHashTable) f = form_new("current", "another password", "password", "third password",
		                                   "password2", "third password", NULL);
		g_autofree gchar *body = request(&p, "POST", "/account", f, TRUE, &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(body, "changed"));
	}
	{
		g_autofree gchar *page = get(&p, "/admin", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
	}
	{
		g_autofree gchar *page = get(&p2, "/admin", &status, NULL);

		g_assert_cmpuint(status, ==, 303);
	}

	/* a name is no way to forge log lines */
	capture_clear();
	{
		g_autoptr(GHashTable) f = form_new("kind", "password", "name", "bad\nweb portal: boss signed in (admin)\033[31m",
		                                   "secret", "x", NULL);
		g_autofree gchar *body = request(&p2, "POST", "/login", f, FALSE, &status, NULL);

		g_assert_cmpuint(status, ==, 401);
	}
	g_assert_true(logged(lines, "failed sign-in for \"bad?web portal"));
	g_assert_true(logged_clean(lines));

	/* a password given to /portal add never reaches the log, however it is spelled */
	capture_clear();
	{
		g_autoptr(GHashTable) f = form_new("command", "/portal add carol_1 viewer \"pass word 1\"", NULL);
		g_autofree gchar *body = request(&b, "POST", "/admin/command", f, TRUE, &status, NULL);

		g_assert_cmpuint(status, ==, 200);
	}
	{
		g_autoptr(GHashTable) f = form_new("command", "portal  add\tdave_1 viewer   secretsecret", NULL);
		g_autofree gchar *body = request(&b, "POST", "/admin/command", f, TRUE, &status, NULL);

		g_assert_cmpuint(status, ==, 200);
	}
	{
		g_autoptr(GHashTable) f = form_new("command", "/\"portal\" password hunter2hunter2", NULL);
		g_autofree gchar *body = request(&b, "POST", "/admin/command", f, TRUE, &status, NULL);

		g_assert_cmpuint(status, ==, 200);
	}
	g_assert_true(logged(lines, "ran /portal add carol_1 viewer ********"));
	g_assert_true(logged(lines, "ran /portal add dave_1 viewer ********"));
	g_assert_true(logged(lines, "ran /portal password ********"));
	g_assert_false(logged(lines, "pass word"));
	g_assert_false(logged(lines, "secretsecret"));
	g_assert_false(logged(lines, "hunter2"));

	/* a request body of any size is not read */
	g_assert_true(refused_big(&b, 400 * 1024));
	{
		g_autofree gchar *page = get(&b, "/admin", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
	}
	g_assert_true(logged(lines, "request body over"));

	/* in game: a code gives no more than the player is; a name's password is not set from the game */
	bot = join_local(server, "Boss");
	for (i = 0; i < 400 && bot->id == 0; i++)
		bot_pump(bot, 25);
	g_assert_cmpuint(bot->id, !=, 0);
	craft_connection_send(bot->conn, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/portal code"));
	for (i = 0; i < 400 && !bot_chat_contains(bot, "Web portal code for Boss: "); i++)
		bot_pump(bot, 25);
	g_assert_true(bot_chat_contains(bot, "Web portal code for Boss: "));
	{
		const gchar *code = NULL;
		g_autofree gchar *typed = NULL;
		guint n;

		for (n = 0; n < bot->chat->len && code == NULL; n++)
		{
			const gchar *line = g_ptr_array_index(bot->chat, n);
			const gchar *at = strstr(line, "Web portal code for Boss: ");

			if (at != NULL)
				code = at + strlen("Web portal code for Boss: ");
		}
		typed = g_strndup(code, 11);
		{
			g_autoptr(GHashTable) f = form_new("kind", "code", "name", "Boss", "secret", typed, NULL);
			g_autofree gchar *body = request(&p2, "POST", "/login", f, FALSE, &status, NULL);

			g_assert_cmpuint(status, ==, 303);
		}
	}
	{
		/* Boss is an administrator by password; by code, someone who typed that name is a player */
		g_autofree gchar *page = get(&p2, "/admin", &status, NULL);

		g_assert_cmpuint(status, ==, 403);
	}
	craft_connection_send(bot->conn, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/portal password hijacked_pw1"));
	for (i = 0; i < 400 && !bot_chat_contains(bot, "account already"); i++)
		bot_pump(bot, 25);
	g_assert_true(bot_chat_contains(bot, "account already"));
	g_assert_cmpint(craft_portal_accounts_verify(server->portal_accounts, "boss", "boss password", NULL), ==,
	                CRAFT_PORTAL_ROLE_ADMIN);
	g_assert_cmpint(craft_portal_accounts_verify(server->portal_accounts, "boss", "hijacked_pw1", NULL), ==,
	                CRAFT_PORTAL_ROLE_NONE);
	bot_free(bot);

	/* a name nobody has yet still makes its own account from the game */
	bot = join_local(server, "Newbie");
	for (i = 0; i < 400 && bot->id == 0; i++)
		bot_pump(bot, 25);
	craft_connection_send(bot->conn, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/portal password newbie password"));
	craft_connection_send(bot->conn, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/portal password newbie_pw_1"));
	for (i = 0; i < 400 && craft_portal_accounts_get_role(server->portal_accounts, "newbie") == CRAFT_PORTAL_ROLE_NONE; i++)
		bot_pump(bot, 25);
	g_assert_cmpint(craft_portal_accounts_verify(server->portal_accounts, "newbie", "newbie_pw_1", NULL), ==,
	                CRAFT_PORTAL_ROLE_PLAYER);
	bot_free(bot);

	g_mutex_lock(&capture_lock);
	capture_lines = NULL;
	g_mutex_unlock(&capture_lock);
	browser_clear(&b);
	browser_clear(&p);
	browser_clear(&p2);
	craft_server_stop(server, NULL);
	rm_rf(dir);
}


/* a reader that stops reading is cut off; one that keeps up is not */
static void
test_web_stream_backlog(void)
{
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *world = g_build_filename(dir, "world", NULL);
	g_autofree gchar *accounts = g_build_filename(dir, "portal-accounts.yaml", NULL);
	g_autoptr(CraftConfig) config = portal_config(accounts, FALSE);
	g_autoptr(CraftServer) server = craft_server_new(config, world);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *fat = g_malloc(8192);
	GInputStream *slow;
	GInputStream *stalled;
	Browser b;
	guint i;

	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);
	browser_init(&b, craft_server_get_web_port(server));
	memset(fat, 'x', 8191);
	fat[8191] = '\0';

	/* more chunks in all than the limit, but small and spread out: the socket takes them all */
	slow = stream_open(&b);
	for (i = 0; i < 1200; i++)
	{
		craft_portal_add_chat(server->portal, "a short line");
		if (i % 60 == 59)
			g_usleep(60000);
	}
	g_usleep(300000);
	craft_portal_forget_sessions(server->portal, "nobody");
	g_assert_false(stream_ends(slow, 2));
	g_object_unref(slow);

	/* tens of megabytes nobody reads outgrow every socket buffer */
	stalled = stream_open(&b);
	for (i = 0; i < 6000; i++)
		craft_portal_add_chat(server->portal, fat);
	g_usleep(1500000);
	craft_portal_forget_sessions(server->portal, "nobody");
	g_assert_true(stream_ends(stalled, 20));
	g_object_unref(stalled);

	browser_clear(&b);
	craft_server_stop(server, NULL);
	rm_rf(dir);
}

/* the map: far tiles, the edge of the range, and a flood of tiles */
typedef struct
{
	GMutex lock;
} Gate;

static gboolean
gated_source(
	gpointer        user_data,
	gint            cx,
	gint            cy,
	gint            cz,
	LrgVoxelChunk **out_chunk
){
	Gate *gate = user_data;

	(void)cx;
	(void)cy;
	(void)cz;
	g_mutex_lock(&gate->lock);
	g_mutex_unlock(&gate->lock);
	*out_chunk = NULL;
	return FALSE;
}

static void
test_map_security(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, &error);
	g_autoptr(CraftWorldGenerator) gen = NULL;
	g_autoptr(CraftMap) map = NULL;
	g_autoptr(GMainContext) ctx = g_main_context_new();
	TileResult *results = g_new0(TileResult, 700);
	Gate gate;
	guint refused = 0;
	guint i;

	g_assert_no_error(error);
	gen = craft_world_generator_new(blocks, "flat", 1234, -64, 255, &error);
	g_assert_no_error(error);
	map = craft_map_new(blocks, gen, -64, 255, 1, 64, 16);

	/* the whole tile must fit 32 bits: the last tile of either side, not one past it */
	g_assert_true(craft_map_tile_in_limit(map, 0, -(1 << 24), -(1 << 24)));
	g_assert_true(craft_map_tile_in_limit(map, 0, (1 << 24) - 1, (1 << 24) - 1));
	g_assert_false(craft_map_tile_in_limit(map, 0, 1 << 24, 0));
	g_assert_false(craft_map_tile_in_limit(map, 0, 0, 1 << 24));
	g_assert_false(craft_map_tile_in_limit(map, 0, -(1 << 24) - 1, 0));
	g_assert_true(craft_map_tile_in_limit(map, 2, (1 << 22) - 1, -(1 << 22)));
	g_assert_false(craft_map_tile_in_limit(map, 2, 1 << 22, 0));
	{
		/* G_MININT as a block coordinate must not overflow the floor division */
		g_autoptr(GBytes) png = craft_map_render_tile(map, 0, -(1 << 24), -(1 << 24));
		g_autoptr(GBytes) far = craft_map_render_tile(map, 0, (1 << 24) - 1, (1 << 24) - 1);

		g_assert_nonnull(png);
		g_assert_nonnull(far);
	}
	/* a radius and centre at the edge of an int do not wrap */
	craft_map_set_limit(map, G_MAXINT32 - 10, G_MININT32 + 10, 1000000);
	g_assert_true(craft_map_tile_in_limit(map, 0, (1 << 24) - 1, -(1 << 24)));
	g_assert_false(craft_map_tile_in_limit(map, 0, 0, 0));
	craft_map_set_limit(map, 0, 0, 0);

	/* tiles in flight are capped: with the worker stuck, the rest are refused at once */
	g_mutex_init(&gate.lock);
	g_mutex_lock(&gate.lock);
	craft_map_set_chunk_source(map, gated_source, &gate, NULL);
	for (i = 0; i < 700; i++)
		craft_map_request_tile(map, 0, (gint)i, 0, ctx, on_tile, &results[i], NULL);
	for (i = 0; i < 50; i++)
		g_main_context_iteration(ctx, FALSE);
	for (i = 0; i < 700; i++)
	{
		if (results[i].done)
		{
			g_assert_null(results[i].png);
			refused++;
		}
	}
	g_assert_cmpuint(refused, ==, 700 - 512);
	g_mutex_unlock(&gate.lock);
	craft_map_shutdown(map);
	for (i = 0; i < 100; i++)
		g_main_context_iteration(ctx, FALSE);
	for (i = 0; i < 700; i++)
		g_assert_true(results[i].done);
	g_mutex_clear(&gate.lock);
	g_free(results);
}

/*
 * land claims on the portal (0.43): the admin page lists them, admin
 * actions (grant area, resize, rename with a hostile name, delete) run as
 * console commands, the map's config carries them; a player's own page
 * needs a signed-in account and acts only as that player
 */
static void
test_claims_portal(void)
{
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *world = g_build_filename(dir, "world", NULL);
	g_autofree gchar *accounts = g_build_filename(dir, "portal-accounts.yaml", NULL);
	g_autoptr(CraftConfig) config = portal_config(accounts, TRUE);
	g_autoptr(CraftServer) server = craft_server_new(config, world);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *setup = NULL;
	Browser b;
	Browser ann;
	Browser stranger;
	guint status = 0;

	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);
	browser_init(&b, craft_server_get_web_port(server));
	browser_init(&ann, craft_server_get_web_port(server));
	browser_init(&stranger, craft_server_get_web_port(server));
	setup = craft_portal_accounts_dup_setup_code(server->portal_accounts);
	{
		g_autoptr(GHashTable) f = form_new("code", setup, "name", "Boss", "password", "boss password",
		                                   "password2", "boss password", NULL);
		g_autofree gchar *body = request(&b, "POST", "/setup", f, FALSE, &status, NULL);

		g_assert_cmpuint(status, ==, 303);
	}
	{
		g_autofree gchar *page = get(&b, "/admin", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, "Land claims"));
		g_assert_nonnull(strstr(page, "No claims."));
		take_csrf(&b, page);
	}

	/* an admin claim from the console, then the table and the map show it */
	{
		g_autoptr(GHashTable) f = form_new("command", "/claim admin 100 100 120 120", NULL);
		g_autofree gchar *out = request(&b, "POST", "/admin/command", f, TRUE, &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(out, "Claimed 441 columns as #1"));
	}
	{
		g_autofree gchar *body = NULL;
		guint i;

		for (i = 0; i < 40; i++)
		{
			g_clear_pointer(&body, g_free);
			body = get(&b, "/admin/claims?q=Admin", &status, NULL);
			if (strstr(body, "Admin claim 1") != NULL)
				break;
			g_usleep(50000);
		}
		g_assert_nonnull(strstr(body, "Admin claim 1"));
		g_assert_nonnull(strstr(body, "100 100 to 120 120"));
	}
	{
		g_autofree gchar *page = get(&b, "/", &status, NULL);

		g_assert_nonnull(strstr(page, "\"claims\":[{\"id\":1"));
	}

	/* admin actions: grant area, resize, a hostile name, delete */
	{
		g_autoptr(GHashTable) f = form_new("do", "bonus", "a", "Ann", "b", "5000", NULL);
		g_autofree gchar *out = request(&b, "POST", "/admin/claims/act", f, TRUE, &status, NULL);

		g_assert_nonnull(strstr(out, "Ann may now claim 9096 columns"));
	}
	{
		g_autoptr(GHashTable) f = form_new("do", "resize", "id", "1", "a", "100 100 130 130", NULL);
		g_autofree gchar *out = request(&b, "POST", "/admin/claims/act", f, TRUE, &status, NULL);

		g_assert_nonnull(strstr(out, "Claim #1 resized"));
	}
	{
		g_autoptr(GHashTable) f = form_new("do", "rename", "id", "1", "a", "x'; /stop \"<b>", NULL);
		g_autofree gchar *out = request(&b, "POST", "/admin/claims/act", f, TRUE, &status, NULL);
		g_autofree gchar *table = NULL;

		g_assert_nonnull(strstr(out, "Claim #1 updated"));
		table = get(&b, "/admin/claims", &status, NULL);
		/* quoted whole into the name (double quotes dropped), escaped on the page; the server runs on */
		g_assert_nonnull(strstr(table, "x&apos;; /stop &lt;b&gt;"));
		g_assert_true(craft_server_is_running(server));
	}
	{
		g_autoptr(GHashTable) f = form_new("do", "nonsense", "id", "1", NULL);
		g_autofree gchar *out = request(&b, "POST", "/admin/claims/act", f, TRUE, &status, NULL);

		g_assert_nonnull(strstr(out, "not something a claim form sends"));
	}

	/* a player's own page: an account needed; its actions act only as them */
	{
		g_autoptr(GHashTable) f = form_new("name", "Ann", "role", "player", "password", "ann password", NULL);
		g_autofree gchar *out = request(&b, "POST", "/admin/accounts", f, TRUE, &status, NULL);

		g_assert_cmpuint(status, ==, 200);
	}
	{
		g_autofree gchar *loc = NULL;
		g_autofree gchar *body = get(&stranger, "/claims", &status, &loc);

		g_assert_cmpuint(status, ==, 303);
	}
	sign_in(&ann, "Ann", "ann password");
	{
		g_autofree gchar *page = get(&ann, "/claims", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, "no claims yet"));
	}
	{
		g_autoptr(GHashTable) f = form_new("do", "abandon", "id", "1", NULL);
		g_autofree gchar *out = request(&ann, "POST", "/claims/act", f, TRUE, &status, NULL);

		g_assert_nonnull(strstr(out, "Only its owner and co-owners"));
	}
	{
		/* not an admin's to ask */
		g_autoptr(GHashTable) f = form_new("do", "delete", "id", "1", NULL);
		g_autofree gchar *out = request(&ann, "POST", "/admin/claims/act", f, TRUE, &status, NULL);

		g_assert_cmpuint(status, ==, 403);
	}
	{
		g_autoptr(GHashTable) f = form_new("do", "delete", "id", "1", NULL);
		g_autofree gchar *out = request(&b, "POST", "/admin/claims/act", f, TRUE, &status, NULL);

		g_assert_nonnull(strstr(out, "Claim #1 deleted"));
	}
	browser_clear(&b);
	browser_clear(&ann);
	browser_clear(&stranger);
	craft_server_stop(server, NULL);
	rm_rf(dir);
}

/*
 * the progress page (0.44): no orbit yet; after a launch (its name
 * escaped) the record line and the leaderboard show it
 */
static void
test_progress_portal(void)
{
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *world = g_build_filename(dir, "world", NULL);
	g_autofree gchar *accounts = g_build_filename(dir, "portal-accounts.yaml", NULL);
	g_autoptr(CraftConfig) config = portal_config(accounts, TRUE);
	g_autoptr(CraftServer) server = craft_server_new(config, world);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *setup = NULL;
	Browser b;
	guint status = 0;

	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);
	browser_init(&b, craft_server_get_web_port(server));
	setup = craft_portal_accounts_dup_setup_code(server->portal_accounts);
	{
		g_autoptr(GHashTable) f = form_new("code", setup, "name", "Boss", "password", "boss password",
		                                   "password2", "boss password", NULL);
		g_autofree gchar *body = request(&b, "POST", "/setup", f, FALSE, &status, NULL);

		g_assert_cmpuint(status, ==, 303);
	}
	{
		g_autofree gchar *page = get(&b, "/progress", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, "No satellite has reached orbit yet."));
		g_assert_nonnull(strstr(page, "Leaderboard"));
		g_assert_nonnull(strstr(page, "each player researches alone"));
	}
	/* a launch by a player with a hostile name, then another */
	craft_progression_orbit(server, "<i>Eve");
	craft_progression_orbit(server, "Ann");
	{
		g_autofree gchar *page = get(&b, "/progress", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, "launched by <strong>&lt;i&gt;Eve</strong>"));
		g_assert_null(strstr(page, "<i>Eve"));
		g_assert_nonnull(strstr(page, "Satellites in orbit: 2."));
		g_assert_nonnull(strstr(page, "<td>Ann</td>"));
	}
	browser_clear(&b);
	craft_server_stop(server, NULL);
	rm_rf(dir);
}

/* the Recipes page (0.45): search, an item's recipes and plan, escaping */
static void
test_recipes_portal(void)
{
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *world = g_build_filename(dir, "world", NULL);
	g_autofree gchar *accounts = g_build_filename(dir, "portal-accounts.yaml", NULL);
	g_autoptr(CraftConfig) config = portal_config(accounts, TRUE);
	g_autoptr(CraftServer) server = craft_server_new(config, world);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *setup = NULL;
	Browser b;
	guint status = 0;

	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);
	browser_init(&b, craft_server_get_web_port(server));
	setup = craft_portal_accounts_dup_setup_code(server->portal_accounts);
	{
		g_autoptr(GHashTable) f = form_new("code", setup, "name", "Boss", "password", "boss password",
		                                   "password2", "boss password", NULL);
		g_autofree gchar *body = request(&b, "POST", "/setup", f, FALSE, &status, NULL);

		g_assert_cmpuint(status, ==, 303);
	}
	{
		g_autofree gchar *page = get(&b, "/recipes", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, "href=\"/recipes\" class=\"here\""));
		g_assert_nonnull(strstr(page, " items</h3>"));
	}
	{
		g_autofree gchar *page = get(&b, "/recipes?q=9mm", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, ">Round 9mm fmj</a>"));
		g_assert_null(strstr(page, ">Bolt rifle</a>"));
	}
	{
		g_autofree gchar *page = get(&b, "/recipes?item=bolt_rifle", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, "<h2>Bolt rifle</h2>"));
		g_assert_nonnull(strstr(page, "How to make it (1)"));
		g_assert_nonnull(strstr(page, "href=\"/recipes?item=gun_barrel\""));
		g_assert_nonnull(strstr(page, "To make one from scratch"));
		g_assert_nonnull(strstr(page, "Unlocked by research"));
	}
	/* a hostile item name is not an item; a hostile query is escaped */
	{
		g_autofree gchar *page = get(&b, "/recipes?item=%3Cscript%3E&q=%3Cb%3Ex", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_null(strstr(page, "<script>"));
		g_assert_null(strstr(page, "<b>x"));
		g_assert_nonnull(strstr(page, "&lt;b&gt;x"));
		g_assert_null(strstr(page, "<h2>"));
	}
	browser_clear(&b);
	craft_server_stop(server, NULL);
	rm_rf(dir);
}

/* the Air page (0.47): clean at first, then a dirty column and who made it */
static void
test_pollution_portal(void)
{
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *world = g_build_filename(dir, "world", NULL);
	g_autofree gchar *accounts = g_build_filename(dir, "portal-accounts.yaml", NULL);
	g_autoptr(CraftConfig) config = portal_config(accounts, TRUE);
	g_autoptr(CraftServer) server = craft_server_new(config, world);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *setup = NULL;
	Browser b;
	guint status = 0;

	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);
	browser_init(&b, craft_server_get_web_port(server));
	setup = craft_portal_accounts_dup_setup_code(server->portal_accounts);
	{
		g_autoptr(GHashTable) f = form_new("code", setup, "name", "Boss", "password", "boss password",
		                                   "password2", "boss password", NULL);
		g_autofree gchar *body = request(&b, "POST", "/setup", f, FALSE, &status, NULL);

		g_assert_cmpuint(status, ==, 303);
	}
	{
		g_autofree gchar *page = get(&b, "/pollution", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, "The air is clean everywhere."));
		g_assert_nonnull(strstr(page, "Nobody yet."));
	}
	craft_pollution_emit(server, NULL, 40, 64, 40, 700.0, "Ann");
	{
		g_autofree gchar *page = get(&b, "/pollution", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, "<td>48 48</td><td>700</td><td>bad air</td>"));
		g_assert_nonnull(strstr(page, "<td>1</td><td>Ann</td><td>700</td>"));
	}
	browser_clear(&b);
	craft_server_stop(server, NULL);
	rm_rf(dir);
}

/* the Trains page (0.48): none, then a train (its owner's name escaped) and a station */
static void
test_trains_portal(void)
{
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *world = g_build_filename(dir, "world", NULL);
	g_autofree gchar *accounts = g_build_filename(dir, "portal-accounts.yaml", NULL);
	g_autoptr(CraftConfig) config = portal_config(accounts, TRUE);
	g_autoptr(CraftServer) server = craft_server_new(config, world);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *setup = NULL;
	Browser b;
	guint status = 0;

	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);
	browser_init(&b, craft_server_get_web_port(server));
	setup = craft_portal_accounts_dup_setup_code(server->portal_accounts);
	{
		g_autoptr(GHashTable) f = form_new("code", setup, "name", "Boss", "password", "boss password",
		                                   "password2", "boss password", NULL);
		g_autofree gchar *body = request(&b, "POST", "/setup", f, FALSE, &status, NULL);

		g_assert_cmpuint(status, ==, 303);
	}
	{
		g_autofree gchar *page = get(&b, "/trains", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, "No trains yet."));
		g_assert_nonnull(strstr(page, "No stations yet."));
	}
	/* a straight piece of track, a train on it, a station beside it */
	{
		CraftRailway *rail = server->railway;
		RailNode *a = g_new0(RailNode, 1);
		RailNode *z = g_new0(RailNode, 1);
		RailSegment *sg = g_new0(RailSegment, 1);
		RailStation *st = g_new0(RailStation, 1);
		gdouble pa[3] = { 0.5, 65.0, 0.5 };
		gdouble pb[3] = { 0.5, 65.0, -59.5 };
		gint64 *key = g_new(gint64, 1);
		Train *t;

		g_rec_mutex_lock(&rail->lock);
		g_assert_true(craft_rail_geom_make(pa, NULL, pb, &sg->geom));
		a->id = 1;
		z->id = 2;
		memcpy(a->pos, pa, sizeof(pa));
		memcpy(z->pos, pb, sizeof(pb));
		a->dir[1] = -1.0;
		z->dir[1] = -1.0;
		sg->id = 1;
		sg->node[0] = 1;
		sg->node[1] = 2;
		sg->side[0] = 1;
		sg->side[1] = 0;
		a->ends[1][0].seg = 1;
		a->n[1] = 1;
		z->ends[0][0].seg = 1;
		z->ends[0][0].end = 1;
		z->n[0] = 1;
		g_hash_table_insert(rail->nodes, GUINT_TO_POINTER(1), a);
		g_hash_table_insert(rail->nodes, GUINT_TO_POINTER(2), z);
		g_hash_table_insert(rail->segments, GUINT_TO_POINTER(1), sg);
		rail->next_node = 3;
		rail->next_seg = 2;
		t = craft_train_place(server, rail, 2, 1, 30.0, -1, "<b>Bad</b>", TRUE, NULL);
		g_assert_nonnull(t);
		st->pos[0] = 3;
		st->pos[1] = 65;
		st->pos[2] = -10;
		*key = craft_block_key(3, 65, -10);
		st->key = *key;
		st->name = g_strdup("Docks");
		st->mode = RAIL_STATION_LOAD;
		g_hash_table_insert(rail->stations, key, st);
		g_rec_mutex_unlock(&rail->lock);
	}
	{
		g_autofree gchar *page = get(&b, "/trains", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, "Diesel locomotive"));
		g_assert_nonnull(strstr(page, "&lt;b&gt;Bad&lt;/b&gt;"));
		g_assert_null(strstr(page, "<b>Bad</b>"));
		g_assert_nonnull(strstr(page, "<td>Docks</td><td>3 65 -10</td><td>load</td>"));
	}
	browser_clear(&b);
	craft_server_stop(server, NULL);
	rm_rf(dir);
}

/* the Market and Wallet pages (0.50): an account, its ledger, the admin's view */
static void
test_economy_portal(void)
{
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *world = g_build_filename(dir, "world", NULL);
	g_autofree gchar *accounts = g_build_filename(dir, "portal-accounts.yaml", NULL);
	g_autoptr(CraftConfig) config = portal_config(accounts, TRUE);
	g_autoptr(CraftServer) server = craft_server_new(config, world);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *setup = NULL;
	Browser b;
	guint status = 0;

	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);
	browser_init(&b, craft_server_get_web_port(server));
	setup = craft_portal_accounts_dup_setup_code(server->portal_accounts);
	{
		g_autoptr(GHashTable) f = form_new("code", setup, "name", "Boss", "password", "boss password",
		                                   "password2", "boss password", NULL);
		g_autofree gchar *body = request(&b, "POST", "/setup", f, FALSE, &status, NULL);

		g_assert_cmpuint(status, ==, 303);
	}
	g_assert_true(craft_economy_transfer(server, "@bank", "Boss", 250, "granted", NULL));
	g_assert_true(craft_economy_transfer(server, "Boss", "Ann", 50, "pay", NULL));
	{
		g_autofree gchar *page = get(&b, "/market", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, "Nothing is for sale."));
	}
	{
		g_autofree gchar *page = get(&b, "/market?q=<script>", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_null(strstr(page, "<script>"));
	}
	{
		g_autofree gchar *page = get(&b, "/jobs", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, "Nothing on the board."));
		g_assert_nonnull(strstr(page, "Nothing is to rent."));
	}
	{
		CraftNetHostReport net = { CRAFT_NET_HOST_RACK, 77, { 1, 2, 3 }, FALSE, "Boss", "Attic", 0, FALSE, FALSE, FALSE, FALSE, 0, FALSE };
		g_autofree gchar *page = NULL;

		craft_internet_host(server, &net);
		page = get(&b, "/network", &status, NULL);
		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, "attic of Boss"));
		g_assert_nonnull(strstr(page, "not connected"));
	}
	{
		g_autofree gchar *page = get(&b, "/wallet", &status, NULL);

		g_assert_cmpuint(status, ==, 200);
		g_assert_nonnull(strstr(page, "200 coins"));
		g_assert_nonnull(strstr(page, "<td>Boss</td><td>Ann</td><td>50</td><td>pay</td>"));
		/* the admin sees every account */
		g_assert_nonnull(strstr(page, "Every account"));
		g_assert_nonnull(strstr(page, "<td>ann</td><td>50</td>"));
	}
	browser_clear(&b);
	craft_server_stop(server, NULL);
	rm_rf(dir);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/portal/pbkdf2", test_pbkdf2);
	g_test_add_func("/portal/password", test_password);
	g_test_add_func("/portal/accounts", test_accounts);
	g_test_add_func("/portal/map", test_map);
	g_test_add_func("/portal/web", test_web);
	g_test_add_func("/portal/web-open", test_web_open);
	g_test_add_func("/portal/power", test_power_page);
	g_test_add_func("/portal/web-security", test_web_security);
	g_test_add_func("/portal/web-stream-backlog", test_web_stream_backlog);
	g_test_add_func("/portal/map-security", test_map_security);
	g_test_add_func("/portal/claims", test_claims_portal);
	g_test_add_func("/portal/progress", test_progress_portal);
	g_test_add_func("/portal/recipes", test_recipes_portal);
	g_test_add_func("/portal/pollution", test_pollution_portal);
	g_test_add_func("/portal/trains", test_trains_portal);
	g_test_add_func("/portal/economy", test_economy_portal);
	g_test_add_func("/portal/party", test_party_portal);
	return g_test_run();
}
