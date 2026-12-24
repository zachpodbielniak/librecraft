/* test-net.c - packets, connections and server addresses
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>

#include <glib/gstdio.h>
#include <string.h>
#include <sys/socket.h>

/* ── packets ─────────────────────────────────────────────────────────── */

/* decode what encode produced: the length prefix is stripped by readers */
static CraftPacket *
roundtrip(
	CraftPacket *packet,
	gsize     threshold
){
	g_autoptr(GBytes) frame = craft_packet_encode(packet, threshold);
	gsize len;
	const guint8 *data = g_bytes_get_data(frame, &len);
	guint32 length;
	g_autoptr(GError) error = NULL;
	CraftPacket *out;

	length = ((guint32)data[0] << 24) | ((guint32)data[1] << 16) | ((guint32)data[2] << 8) | data[3];
	g_assert_cmpuint(length + 4, ==, len);
	out = craft_packet_decode(data + 4, length, &error);
	g_assert_no_error(error);
	return out;
}

static void
test_packet_roundtrip(void)
{
	g_autoptr(CraftPacket) move = craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", 1.5, 64.0, -3.25, 90.0, -10.0, TRUE);
	g_autoptr(CraftPacket) back = roundtrip(move, G_MAXSIZE);
	gdouble x, y, z, yaw, pitch;
	gboolean ground;

	g_assert_cmpint(craft_packet_get_packet_type(back), ==, CRAFT_PACKET_MOVE);
	g_variant_get(craft_packet_get_body(back), "(dddddb)", &x, &y, &z, &yaw, &pitch, &ground);
	g_assert_cmpfloat(x, ==, 1.5);
	g_assert_cmpfloat(z, ==, -3.25);
	g_assert_true(ground);
}

/* large, repetitive bodies are compressed and come back intact */
static void
test_packet_compression(void)
{
	guint8 *blob = g_malloc0(100000);
	g_autoptr(CraftPacket) chunk = NULL;
	g_autoptr(CraftPacket) back = NULL;
	g_autoptr(GBytes) frame = NULL;
	g_autoptr(GVariant) bytes = NULL;
	gint cx, cy, cz;
	gsize n;

	blob[500] = 7;
	chunk = craft_packet_new_printf(CRAFT_PACKET_CHUNK, "(iii@ay)", 1, -2, 3,
	                             g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, blob, 100000, 1));
	frame = craft_packet_encode(chunk, 256);
	g_assert_cmpuint(g_bytes_get_size(frame), <, 2000);
	back = roundtrip(chunk, 256);
	g_variant_get(craft_packet_get_body(back), "(iii@ay)", &cx, &cy, &cz, &bytes);
	g_assert_cmpint(cy, ==, -2);
	g_assert_cmpmem(g_variant_get_fixed_array(bytes, &n, 1), n, blob, 100000);
	g_free(blob);
}

/* untrusted frames: unknown types, bad flags and garbage bodies fail */
static void
test_packet_malformed(void)
{
	const guint8 unknown[] = { 0x7f, 0x00, 0x00, 0x00 };
	const guint8 flags[] = { 0x00, 0x03, 0x80, 0x00, 0x00, 0x00, 0x00 };
	const guint8 zlib_junk[] = { 0x00, 0x05, 0x01, 0x00, 0x00, 0x10, 0x00, 0xde, 0xad };
	g_autoptr(GError) error = NULL;

	g_assert_null(craft_packet_decode(unknown, sizeof(unknown), &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL);
	g_clear_error(&error);
	g_assert_null(craft_packet_decode(flags, sizeof(flags), &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL);
	g_clear_error(&error);
	g_assert_null(craft_packet_decode(zlib_junk, sizeof(zlib_junk), &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL);
	g_clear_error(&error);
	/* a string body that is not valid UTF-8 / not normal form */
	{
		const guint8 chat[] = { 0x00, 0x0f, 0x00, 'h', 'i', 0xff };

		g_assert_null(craft_packet_decode(chat, sizeof(chat), &error));
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_PROTOCOL);
	}
}

/* ── connections ─────────────────────────────────────────────────────── */

static void
check_pair(
	CraftConnection *a,
	CraftConnection *b
){
	g_autoptr(CraftPacket) hello = craft_packet_new_printf(CRAFT_PACKET_HELLO, "(uss)", CRAFT_PROTOCOL_VERSION, "Alex", "test");
	g_autoptr(CraftPacket) got = NULL;
	g_autoptr(CraftPacket) reply = NULL;
	g_autoptr(CraftPacket) bye = NULL;
	const gchar *name;
	const gchar *reason;

	craft_connection_send(a, hello);
	got = craft_connection_receive(b, 2 * G_USEC_PER_SEC);
	g_assert_nonnull(got);
	g_assert_cmpint(craft_packet_get_packet_type(got), ==, CRAFT_PACKET_HELLO);
	g_variant_get(craft_packet_get_body(got), "(u&s&s)", NULL, &name, NULL);
	g_assert_cmpstr(name, ==, "Alex");

	craft_connection_send(b, craft_packet_new_printf(CRAFT_PACKET_KEEPALIVE, "(t)", (guint64)42));
	reply = craft_connection_receive(a, 2 * G_USEC_PER_SEC);
	g_assert_nonnull(reply);
	g_assert_cmpint(craft_packet_get_packet_type(reply), ==, CRAFT_PACKET_KEEPALIVE);

	/* nothing more: a poll returns at once */
	g_assert_null(craft_connection_receive(a, 0));

	/* closing one end delivers the reason to the other */
	craft_connection_close(a, "see you");
	g_assert_true(craft_connection_is_closed(a));
	bye = craft_connection_receive(b, 2 * G_USEC_PER_SEC);
	g_assert_nonnull(bye);
	g_assert_cmpint(craft_packet_get_packet_type(bye), ==, CRAFT_PACKET_DISCONNECT);
	g_variant_get(craft_packet_get_body(bye), "(&s)", &reason);
	g_assert_cmpstr(reason, ==, "see you");
}

static void
test_local_pair(void)
{
	CraftConnection *client = NULL;
	CraftConnection *server = NULL;

	craft_local_connection_new_pair(&client, &server);
	check_pair(client, server);
	g_assert_true(craft_connection_is_closed(server));
	g_object_unref(client);
	g_object_unref(server);
}

/* a real socket pair through GIO, with the reader and writer threads */
static void
test_socket_pair(void)
{
	gint fds[2];
	g_autoptr(GSocket) sa = NULL;
	g_autoptr(GSocket) sb = NULL;
	g_autoptr(GSocketConnection) ca = NULL;
	g_autoptr(GSocketConnection) cb = NULL;
	CraftConnection *a;
	CraftConnection *b;
	guint spins;

	g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), ==, 0);
	sa = g_socket_new_from_fd(fds[0], NULL);
	sb = g_socket_new_from_fd(fds[1], NULL);
	ca = g_socket_connection_factory_create_connection(sa);
	cb = g_socket_connection_factory_create_connection(sb);
	a = craft_socket_connection_new(G_IO_STREAM(ca), "a", 64);
	b = craft_socket_connection_new(G_IO_STREAM(cb), "b", 64);
	check_pair(a, b);

	/* b's reader sees the stream end and closes b as well */
	for (spins = 0; spins < 200 && !craft_connection_is_closed(b); spins++)
		g_usleep(10000);
	g_assert_true(craft_connection_is_closed(b));
	g_object_unref(a);
	g_object_unref(b);
}

/* ── addresses ───────────────────────────────────────────────────────── */

static void
test_address_parse(void)
{
	struct { const gchar *in; const gchar *host; guint16 port; gboolean has; } ok[] = {
		{ "example.com", "example.com", CRAFT_DEFAULT_PORT, FALSE },
		{ " example.com:1234 ", "example.com", 1234, TRUE },
		{ "192.168.1.10", "192.168.1.10", CRAFT_DEFAULT_PORT, FALSE },
		{ "[::1]:9000", "::1", 9000, TRUE },
		{ "[fe80::1]", "fe80::1", CRAFT_DEFAULT_PORT, FALSE },
		{ "2001:db8::5", "2001:db8::5", CRAFT_DEFAULT_PORT, FALSE }
	};
	const gchar *bad[] = { "", ":25", "host:", "host:0", "host:70000", "host:12a", "[::1", "[::1]x", "[]:5" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(ok); i++)
	{
		g_autofree gchar *host = NULL;
		guint16 port;
		gboolean has;
		g_autoptr(GError) error = NULL;

		g_assert_true(craft_server_address_parse(ok[i].in, &host, &port, &has, &error));
		g_assert_no_error(error);
		g_assert_cmpstr(host, ==, ok[i].host);
		g_assert_cmpuint(port, ==, ok[i].port);
		g_assert_cmpint(has, ==, ok[i].has);
	}
	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autofree gchar *host = NULL;
		guint16 port;
		g_autoptr(GError) error = NULL;

		g_assert_false(craft_server_address_parse(bad[i], &host, &port, NULL, &error));
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_ADDRESS);
	}
}

/*
 * A resolver that answers SRV lookups from a table and records what it
 * was asked, so the SRV logic is tested without DNS.
 */
typedef struct
{
	GResolver  parent_instance;
	gchar     *asked;     /* the last SRV name looked up */
	GList     *answer;    /* element-type GSrvTarget, or NULL for "not found" */
} FakeResolver;

typedef struct
{
	GResolverClass parent_class;
} FakeResolverClass;

static GType fake_resolver_get_type(void);
G_DEFINE_TYPE(FakeResolver, fake_resolver, G_TYPE_RESOLVER)

static GList *
copy_targets(
	GList *in
){
	GList *out = NULL;
	GList *l;

	for (l = in; l != NULL; l = l->next)
		out = g_list_append(out, g_srv_target_copy(l->data));
	return out;
}

static void
fake_lookup_service_async(
	GResolver           *resolver,
	const gchar         *rrname,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	FakeResolver *self = (FakeResolver *)resolver;
	g_autoptr(GTask) task = g_task_new(resolver, cancellable, callback, user_data);

	g_free(self->asked);
	self->asked = g_strdup(rrname);
	if (self->answer == NULL)
		g_task_return_new_error(task, G_RESOLVER_ERROR, G_RESOLVER_ERROR_NOT_FOUND, "no SRV record");
	else
		g_task_return_pointer(task, copy_targets(self->answer), (GDestroyNotify)g_resolver_free_targets);
}

static GList *
fake_lookup_service_finish(
	GResolver     *resolver,
	GAsyncResult  *result,
	GError       **error
){
	(void)resolver;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
fake_resolver_finalize(
	GObject *object
){
	FakeResolver *self = (FakeResolver *)object;

	g_free(self->asked);
	g_resolver_free_targets(self->answer);
	G_OBJECT_CLASS(fake_resolver_parent_class)->finalize(object);
}

static void
fake_resolver_class_init(
	FakeResolverClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = fake_resolver_finalize;
	G_RESOLVER_CLASS(klass)->lookup_service_async = fake_lookup_service_async;
	G_RESOLVER_CLASS(klass)->lookup_service_finish = fake_lookup_service_finish;
}

static void
fake_resolver_init(
	FakeResolver *self
){
	(void)self;
}

static void
on_resolved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GPtrArray **out = data;
	GError *error = NULL;

	(void)source;
	*out = craft_server_address_resolve_finish(result, &error);
	if (*out == NULL)
	{
		*out = g_ptr_array_new();
		g_ptr_array_add(*out, error);
	}
}

/* runs one resolution to completion on the default context */
static GPtrArray *
resolve(
	const gchar  *address,
	FakeResolver *fake
){
	GPtrArray *out = NULL;

	craft_server_address_resolve_async(address, TRUE, G_RESOLVER(fake), NULL, on_resolved, &out);
	while (out == NULL)
		g_main_context_iteration(NULL, TRUE);
	return out;
}

static void
test_address_srv(void)
{
	FakeResolver *fake = g_object_new(fake_resolver_get_type(), NULL);
	GPtrArray *t;
	CraftServerTarget *first;

	/* a record: its targets, in priority order, with their ports */
	fake->answer = g_list_append(fake->answer, g_srv_target_new("backup.example.com", 30000, 20, 0));
	fake->answer = g_list_append(fake->answer, g_srv_target_new("mc.example.com", 25999, 10, 5));
	fake->answer = g_srv_target_list_sort(fake->answer);
	t = resolve("example.com", fake);
	g_assert_cmpstr(fake->asked, ==, "_librecraft._tcp.example.com");
	g_assert_cmpuint(t->len, ==, 2);
	first = g_ptr_array_index(t, 0);
	g_assert_cmpstr(first->host, ==, "mc.example.com");
	g_assert_cmpuint(first->port, ==, 25999);
	g_ptr_array_unref(t);

	/* an explicit port skips SRV entirely */
	g_clear_pointer(&fake->asked, g_free);
	t = resolve("example.com:4000", fake);
	g_assert_null(fake->asked);
	g_assert_cmpuint(((CraftServerTarget *)g_ptr_array_index(t, 0))->port, ==, 4000);
	g_ptr_array_unref(t);

	/* a literal address never asks DNS for SRV */
	t = resolve("10.0.0.5", fake);
	g_assert_null(fake->asked);
	g_ptr_array_unref(t);

	/* no record: the host on the default port */
	g_resolver_free_targets(fake->answer);
	fake->answer = NULL;
	t = resolve("plain.example.org", fake);
	g_assert_cmpstr(fake->asked, ==, "_librecraft._tcp.plain.example.org");
	first = g_ptr_array_index(t, 0);
	g_assert_cmpstr(first->host, ==, "plain.example.org");
	g_assert_cmpuint(first->port, ==, CRAFT_DEFAULT_PORT);
	g_ptr_array_unref(t);

	/* a "." target: the domain says no service */
	fake->answer = g_list_append(NULL, g_srv_target_new(".", 0, 0, 0));
	t = resolve("none.example.net", fake);
	g_assert_cmpuint(t->len, ==, 1);
	g_assert_error((GError *)g_ptr_array_index(t, 0), CRAFT_ERROR, CRAFT_ERROR_ADDRESS);
	g_error_free(g_ptr_array_index(t, 0));
	g_ptr_array_unref(t);

	g_object_unref(fake);
}

/*
 * the player's keys: keys/ beside the configuration file unless set,
 * made there (never twice under one name), offered in name order, with
 * files that are not keys skipped
 */
static void
test_auth_keys(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tmp = g_dir_make_tmp("craft-keys-XXXXXX", &error);
	g_autofree gchar *config_path = g_build_filename(tmp, "config.yaml", NULL);
	g_autofree gchar *want_dir = g_build_filename(tmp, "keys", NULL);
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *junk = NULL;
	g_autofree gchar *custom = g_build_filename(tmp, "elsewhere", NULL);
	g_autofree gchar *custom_got = NULL;
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(LrgAuthKey) main_key = NULL;
	g_autoptr(LrgAuthKey) work_key = NULL;
	g_autoptr(LrgAuthKeyring) ring = NULL;

	g_assert_no_error(error);
	craft_config_set_path(config, config_path);
	craft_config_set_string(config, "client.player.name", "Tester_1", NULL);
	dir = craft_auth_get_keys_directory(config);
	g_assert_cmpstr(dir, ==, want_dir);

	main_key = craft_auth_generate_key(config, NULL, &path, &error);
	g_assert_no_error(error);
	g_assert_nonnull(main_key);
	g_assert_true(g_str_has_suffix(path, "/keys/" CRAFT_AUTH_DEFAULT_KEY));
	g_assert_cmpstr(lrg_auth_key_get_comment(main_key), ==, "Tester_1@librecraft");
	work_key = craft_auth_generate_key(config, "a_work", NULL, &error);
	g_assert_no_error(error);
	g_assert_null(craft_auth_generate_key(config, NULL, NULL, &error));
	g_assert_error(error, LRG_AUTH_ERROR, LRG_AUTH_ERROR_EXISTS);
	g_clear_error(&error);
	junk = g_build_filename(want_dir, "README", NULL);
	g_assert_true(g_file_set_contents(junk, "my keys", -1, NULL));

	ring = craft_auth_load_keyring(config, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(lrg_auth_keyring_get_n_keys(ring), ==, 2);
	g_assert_true(lrg_auth_key_equal(lrg_auth_keyring_get_key(ring, 0), work_key));
	g_assert_true(lrg_auth_key_equal(lrg_auth_keyring_get_key(ring, 1), main_key));
	g_assert_cmpuint(lrg_auth_keyring_get_skipped(ring)->len, ==, 1);

	/* a directory of one's own; ~/ is home */
	craft_config_set_string(config, "client.auth.keys_directory", custom, NULL);
	custom_got = craft_auth_get_keys_directory(config);
	g_assert_cmpstr(custom_got, ==, custom);
	craft_config_set_string(config, "client.auth.keys_directory", "~/lc-keys", NULL);
	{
		g_autofree gchar *home = craft_auth_get_keys_directory(config);
		g_autofree gchar *want = g_build_filename(g_get_home_dir(), "lc-keys", NULL);

		g_assert_cmpstr(home, ==, want);
	}
	{
		g_autofree gchar *f1 = g_build_filename(want_dir, CRAFT_AUTH_DEFAULT_KEY, NULL);
		g_autofree gchar *f2 = g_build_filename(want_dir, CRAFT_AUTH_DEFAULT_KEY ".pub", NULL);
		g_autofree gchar *f3 = g_build_filename(want_dir, "a_work", NULL);
		g_autofree gchar *f4 = g_build_filename(want_dir, "a_work.pub", NULL);

		g_remove(f1);
		g_remove(f2);
		g_remove(f3);
		g_remove(f4);
		g_remove(junk);
		g_rmdir(want_dir);
		g_rmdir(tmp);
	}
}

/* the reason is recorded before the connection reports closed and again as
 * ::closed goes out: text handed out in between must stay valid (it was
 * freed under the thread reading it) */
static void
test_close_reason(void)
{
	g_autoptr(CraftConnection) a = NULL;
	g_autoptr(CraftConnection) b = NULL;
	const gchar *why;

	craft_local_connection_new_pair(&a, &b);
	g_assert_null(craft_connection_get_close_reason(a));
	craft_connection_set_close_reason(a, "expected a key");
	why = craft_connection_get_close_reason(a);
	craft_connection_emit_closed(a, "expected a key");
	g_assert_true(craft_connection_get_close_reason(a) == why);
	g_assert_cmpstr(why, ==, "expected a key");
	/* the first reason stays */
	craft_connection_set_close_reason(a, "something else");
	g_assert_cmpstr(craft_connection_get_close_reason(a), ==, "expected a key");
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/net/packet/roundtrip", test_packet_roundtrip);
	g_test_add_func("/net/packet/compression", test_packet_compression);
	g_test_add_func("/net/packet/malformed", test_packet_malformed);
	g_test_add_func("/net/connection/local-pair", test_local_pair);
	g_test_add_func("/net/connection/socket-pair", test_socket_pair);
	g_test_add_func("/net/address/parse", test_address_parse);
	g_test_add_func("/net/address/srv", test_address_srv);
	g_test_add_func("/net/auth-keys", test_auth_keys);
	g_test_add_func("/net/close-reason", test_close_reason);
	return g_test_run();
}
