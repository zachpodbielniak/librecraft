/* test-server.c - a real server with scripted players
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Starts CraftServer in a temporary world, connects scripted players over an
 * in-process pair and over TCP, and checks the protocol from the client's
 * side: welcome, chunks, digging and placing (with broadcast to a second
 * player), refusals, chat commands, tick regions splitting and merging,
 * and a restart that reloads the edits.
 */

#include <librecraft.h>
#include <libsoup/soup.h>

#include <glib/gstdio.h>
#include <math.h>
#include <string.h>

typedef struct
{
	CraftConnection *conn;
	guint         id;
	gdouble       spawn[3];
	GHashTable   *chunks;   /* chunk key → LrgVoxelChunk */
	GPtrArray    *chat;     /* received chat lines */
	GPtrArray    *moves;      /* (element-type CraftPacket): the packets others moved by, as they came */
	GHashTable   *players;  /* other player ids seen */
	guint         block_changes;
	gint          last_change[4];
	guint16       last_state;    /* the state of the last block change */
	gchar        *mode;
	/* key authentication: the keys it offers in order, as the game client does */
	LrgAuthKeyring *keys;        /* (nullable) */
	gchar        *name;          /* the name it said hello with */
	GBytes       *nonce;
	gchar        *context;
	guint         next_key;
	guint         challenges;
	guint         refusals;
	gboolean      junk_reply;    /* answer a challenge with a chat line instead */
	GBytes       *replay_nonce;  /* (unowned) (nullable) sign this (another connection's) nonce instead */
	gchar        *dialed;        /* (nullable) the server name it signs for (default 127.0.0.1) */
	gchar        *claimed;       /* (nullable) the name it tells the server it signed for (default: dialed) */
} Bot;

static gchar *
make_world_dir(void)
{
	g_autoptr(GError) error = NULL;
	gchar *dir = g_dir_make_tmp("craft-server-XXXXXX", &error);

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

/* a small, flat, fast world: everything the tests need in a few chunks */
static CraftConfig *
test_config(
	const gchar *generator
){
	g_autoptr(GError) error = NULL;
	CraftConfig *c = craft_config_new();

	g_assert_true(craft_config_set_string(c, "server.world.generator", generator, &error));
	g_assert_true(craft_config_set_string(c, "server.world.seed", "1234", &error));
	g_assert_true(craft_config_set_int(c, "server.performance.view_distance", 2, &error));
	g_assert_true(craft_config_set_int(c, "server.performance.vertical_view_distance", 1, &error));
	g_assert_true(craft_config_set_int(c, "server.performance.chunk_sends_per_tick", 64, &error));
	g_assert_true(craft_config_set_int(c, "server.performance.chunk_unload_delay", 0, &error));
	g_assert_true(craft_config_set_int(c, "server.performance.region_section_size", 1, &error));
	g_assert_true(craft_config_set_int(c, "server.performance.region_merge_radius", 2, &error));
	g_assert_true(craft_config_set_int(c, "server.world.spawn_radius", 0, &error));
	g_assert_true(craft_config_set_int(c, "server.world.autosave_interval", 0, &error));
	g_assert_true(craft_config_set_int(c, "server.network.port", 0, &error));
	g_assert_true(craft_config_set_string(c, "server.network.bind_address", "127.0.0.1", &error));
	g_assert_true(craft_config_set_string(c, "server.gameplay.default_gamemode", "creative", &error));
	g_assert_no_error(error);
	return c;
}

static Bot *
bot_new(
	CraftConnection *conn
){
	Bot *b = g_new0(Bot, 1);

	b->conn = conn;
	b->chunks = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_object_unref);
	b->chat = g_ptr_array_new_with_free_func(g_free);
	b->moves = g_ptr_array_new_with_free_func((GDestroyNotify)craft_packet_unref);
	b->players = g_hash_table_new(g_direct_hash, g_direct_equal);
	return b;
}

static void
bot_free(
	Bot *b
){
	if (!craft_connection_is_closed(b->conn))
		craft_connection_close(b->conn, "bye");
	g_object_unref(b->conn);
	g_hash_table_unref(b->chunks);
	g_ptr_array_unref(b->chat);
	g_ptr_array_unref(b->moves);
	g_hash_table_unref(b->players);
	g_free(b->mode);
	g_clear_object(&b->keys);
	g_free(b->name);
	g_clear_pointer(&b->nonce, g_bytes_unref);
	g_free(b->context);
	g_free(b->dialed);
	g_free(b->claimed);
	g_free(b);
}

/* signs the challenge with the next key; out of keys, hangs up as the client does */
static void
bot_offer_key(
	Bot *b
){
	LrgAuthKey *key = (b->keys != NULL) ? lrg_auth_keyring_get_key(b->keys, b->next_key) : NULL;
	g_autoptr(GBytes) msg = NULL;
	g_autoptr(GBytes) sig = NULL;
	g_autofree gchar *line = NULL;

	if (b->junk_reply)
	{
		craft_connection_send(b->conn, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "let me in"));
		return;
	}
	if (key == NULL)
	{
		craft_connection_close(b->conn, "no key accepted");
		return;
	}
	b->next_key++;
	msg = lrg_auth_build_message(b->context, (b->replay_nonce != NULL) ? b->replay_nonce : b->nonce, b->name);
	sig = lrg_auth_key_sign(key, msg, NULL);
	line = lrg_auth_key_get_public_line(key);
	craft_connection_send(b->conn, craft_packet_new_printf(CRAFT_PACKET_AUTH_KEY, "(s@ayss)", line,
	                                                       g_variant_new_from_bytes(G_VARIANT_TYPE_BYTESTRING, sig, TRUE),
	                                                       "test",
	                                                       b->claimed != NULL ? b->claimed
	                                                       : (b->dialed != NULL ? b->dialed : "127.0.0.1")));
}

/*
 * bot_pump:
 *
 * Reads what arrived within @ms milliseconds and folds it into the bot.
 * Returns FALSE when the server disconnected it.
 */
static gboolean
bot_pump(
	Bot  *b,
	guint ms
){
	gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;

	for (;;)
	{
		gint64 left = until - g_get_monotonic_time();
		g_autoptr(CraftPacket) p = craft_connection_receive(b->conn, MAX(left, 0));
		GVariant *body;

		if (p == NULL)
			return !craft_connection_is_closed(b->conn) || left > 0;
		body = craft_packet_get_body(p);
		switch (craft_packet_get_packet_type(p))
		{
		case CRAFT_PACKET_AUTH_CHALLENGE:
			{
				g_autoptr(GVariant) nonce = NULL;
				const gchar *context = NULL;

				g_variant_get(body, "(@ay&s)", &nonce, &context);
				g_clear_pointer(&b->nonce, g_bytes_unref);
				g_free(b->context);
				b->nonce = g_variant_get_data_as_bytes(nonce);
				/* as the client: the server's context must be the game's, and
				 * the signature is for the name it dialed */
				g_assert_cmpstr(context, ==, CRAFT_AUTH_CONTEXT);
				{
					g_autofree gchar *host = craft_auth_host_of_address(b->dialed != NULL ? b->dialed : "127.0.0.1");

					b->context = craft_auth_context_for_host(host);
				}
				b->challenges++;
				bot_offer_key(b);
				break;
			}
		case CRAFT_PACKET_AUTH_REFUSED:
			b->refusals++;
			bot_offer_key(b);
			break;
		case CRAFT_PACKET_WELCOME:
			g_variant_lookup(body, "player-id", "u", &b->id);
			g_variant_lookup(body, "spawn", "(ddd)", &b->spawn[0], &b->spawn[1], &b->spawn[2]);
			g_free(b->mode);
			g_variant_lookup(body, "gamemode", "s", &b->mode);
			break;
		case CRAFT_PACKET_CHUNK:
			{
				gint x, y, z;
				g_autoptr(GVariant) blob = NULL;
				g_autoptr(GBytes) bytes = NULL;
				g_autoptr(GError) error = NULL;
				LrgVoxelChunk *chunk;
				CraftChunkPos cp;
				gint64 key;

				g_variant_get(body, "(iii@ay)", &x, &y, &z, &blob);
				bytes = g_variant_get_data_as_bytes(blob);
				chunk = lrg_voxel_chunk_new_from_bytes(bytes, &error);
				g_assert_no_error(error);
				cp.x = x;
				cp.y = y;
				cp.z = z;
				key = craft_chunk_pos_key(&cp);
				g_hash_table_insert(b->chunks, g_memdup2(&key, sizeof(key)), chunk);
				break;
			}
		case CRAFT_PACKET_CHUNK_UNLOAD:
			{
				CraftChunkPos cp;
				gint64 key;

				g_variant_get(body, "(iii)", &cp.x, &cp.y, &cp.z);
				key = craft_chunk_pos_key(&cp);
				g_hash_table_remove(b->chunks, &key);
				break;
			}
		case CRAFT_PACKET_BLOCK_CHANGE:
			{
				guint16 id;

				g_variant_get(body, "(iiiqq)", &b->last_change[0], &b->last_change[1], &b->last_change[2], &id, &b->last_state);
				b->last_change[3] = id;
				b->block_changes++;
				break;
			}
		case CRAFT_PACKET_CHAT:
			{
				const gchar *text;

				g_variant_get(body, "(&s)", &text);
				g_ptr_array_add(b->chat, g_strdup(text));
				break;
			}
		case CRAFT_PACKET_PLAYER_ADD:
			{
				guint id;

				g_variant_get(body, "(u&sdddddbd)", &id, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
				g_hash_table_add(b->players, GUINT_TO_POINTER(id));
				break;
			}
		case CRAFT_PACKET_PLAYER_MOVE:
			g_ptr_array_add(b->moves, craft_packet_ref(p));
			break;
		case CRAFT_PACKET_PLAYER_REMOVE:
			{
				guint id;

				g_variant_get(body, "(u)", &id);
				g_hash_table_remove(b->players, GUINT_TO_POINTER(id));
				break;
			}
		case CRAFT_PACKET_GAME_MODE:
			g_free(b->mode);
			g_variant_get(body, "(s)", &b->mode);
			break;
		case CRAFT_PACKET_DISCONNECT:
			return FALSE;
		default:
			break;
		}
	}
}

/* the block at a world position, from the chunks the bot holds (-1: unknown) */
static gint
bot_block(
	Bot *b,
	gint x,
	gint y,
	gint z
){
	CraftChunkPos cp;
	gint64 key;
	LrgVoxelChunk *chunk;

	craft_chunk_pos_from_block(x, y, z, &cp);
	key = craft_chunk_pos_key(&cp);
	chunk = g_hash_table_lookup(b->chunks, &key);
	if (chunk == NULL)
		return -1;
	return lrg_voxel_chunk_get(chunk, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31));
}

static gboolean
chat_contains(
	Bot         *b,
	const gchar *needle
){
	guint i;

	for (i = 0; i < b->chat->len; i++)
	{
		if (strstr(g_ptr_array_index(b->chat, i), needle) != NULL)
			return TRUE;
	}
	return FALSE;
}

static Bot *
join_local(
	CraftServer    *server,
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

/* waits until @cond holds, pumping the bot */
#define WAIT_FOR(bot, cond) \
	G_STMT_START { \
		guint _n; \
		for (_n = 0; _n < 400 && !(cond); _n++) \
			bot_pump((bot), 25); \
		g_assert_true(cond); \
	} G_STMT_END

/* ── tests ───────────────────────────────────────────────────────────── */

/* join, receive the world around spawn, dig and place, refusals */
static void
test_play(void)
{
	g_autofree gchar *dir = make_world_dir();
	g_autoptr(CraftConfig) config = test_config("flat");
	g_autoptr(CraftServer) server = craft_server_new(config, dir);
	g_autoptr(GError) error = NULL;
	Bot *alice;
	Bot *bob;
	gint sx;
	gint sz;
	gint ground;
	guint16 stone;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);

	g_assert_true(craft_server_start(server, FALSE, &error));
	g_assert_no_error(error);
	alice = join_local(server, "Alice");
	WAIT_FOR(alice, alice->id != 0);
	g_assert_cmpstr(alice->mode, ==, "creative");
	/* the flat world's grass is at y = 64: spawn stands on it */
	g_assert_cmpfloat(alice->spawn[1], >=, 65.0);
	sx = (gint)floor(alice->spawn[0]);
	sz = (gint)floor(alice->spawn[2]);
	WAIT_FOR(alice, bot_block(alice, sx, 64, sz) > 0 && bot_block(alice, sx + 40, 64, sz) > 0);
	ground = 64;

	/* a second player sees the first, and the first's edits */
	bob = join_local(server, "Bob");
	WAIT_FOR(bob, bob->id != 0 && g_hash_table_contains(bob->players, GUINT_TO_POINTER(alice->id)));
	WAIT_FOR(bob, bot_block(bob, sx, ground, sz) > 0);
	WAIT_FOR(alice, chat_contains(alice, "Bob joined"));

	craft_connection_send(alice->conn, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", sx + 1, ground, sz));
	WAIT_FOR(bob, bob->block_changes > 0 && bob->last_change[3] == 0);
	g_assert_cmpint(bob->last_change[0], ==, sx + 1);

	stone = lrg_voxel_block_registry_lookup(reg, "stone");
	craft_connection_send(alice->conn, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", sx + 2, ground + 1, sz, stone));
	WAIT_FOR(bob, bob->last_change[3] == stone);
	g_assert_cmpuint(bob->last_state, ==, 0);

	/* a furnace placed while looking towards -X (yaw 90) faces east,
	 * back at Alice: facing 1 in state bits 8-9 */
	{
		guint16 furnace = lrg_voxel_block_registry_lookup(reg, "furnace");

		craft_connection_send(alice->conn, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", alice->spawn[0],
		                                                           alice->spawn[1], alice->spawn[2], 90.0, 0.0, TRUE));
		bot_pump(alice, 100);
		craft_connection_send(alice->conn, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", sx - 2, ground + 1, sz,
		                                                           furnace));
		WAIT_FOR(bob, bob->last_change[3] == furnace);
		g_assert_cmpint(bob->last_change[0], ==, sx - 2);
		g_assert_cmpuint(bob->last_state, ==, (guint)LRG_VOXEL_FACING_EAST << CRAFT_BLOCK_STATE_FACING_SHIFT);
	}

	/* out of reach: refused, and the client is told the real block */
	alice->block_changes = 0;
	craft_connection_send(alice->conn, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", sx + 30, ground, sz));
	WAIT_FOR(alice, alice->block_changes > 0);
	g_assert_cmpint(alice->last_change[3], !=, 0);

	/* chat and a command reply */
	craft_connection_send(bob->conn, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "hello there"));
	WAIT_FOR(alice, chat_contains(alice, "<Bob> hello there"));
	craft_connection_send(bob->conn, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/list"));
	WAIT_FOR(bob, chat_contains(bob, "2 online"));
	/* Bob is no operator */
	craft_connection_send(bob->conn, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/gamemode survival"));
	WAIT_FOR(bob, chat_contains(bob, "operator"));

	/* a duplicate name is refused */
	{
		Bot *dup = join_local(server, "alice");

		bot_pump(dup, 300);
		g_assert_true(craft_connection_is_closed(dup->conn));
		g_assert_cmpuint(dup->id, ==, 0);
		bot_free(dup);
	}

	bot_free(bob);
	WAIT_FOR(alice, chat_contains(alice, "Bob left"));
	WAIT_FOR(alice, !g_hash_table_contains(alice->players, GUINT_TO_POINTER(2)));
	bot_free(alice);
	craft_server_stop(server, "test over");
	rm_rf(dir);
}

/*
 * Where somebody went is one packet for all who see it (0.110): with one made
 * for each of them, half of a busy tick went into that.  A local connection
 * hands over what the server sent, so the two must be the very same.
 */
static void
test_shared_moves(void)
{
	g_autofree gchar *dir = make_world_dir();
	g_autoptr(CraftConfig) config = test_config("flat");
	g_autoptr(CraftServer) server = craft_server_new(config, dir);
	g_autoptr(GError) error = NULL;
	Bot *alice;
	Bot *bob;
	Bot *carol;
	gboolean same = FALSE;
	guint i;
	guint k;

	g_assert_true(craft_server_start(server, FALSE, &error));
	g_assert_no_error(error);
	alice = join_local(server, "Alice");
	WAIT_FOR(alice, alice->id != 0);
	bob = join_local(server, "Bob");
	carol = join_local(server, "Carol");
	WAIT_FOR(bob, g_hash_table_contains(bob->players, GUINT_TO_POINTER(alice->id)));
	WAIT_FOR(carol, g_hash_table_contains(carol->players, GUINT_TO_POINTER(alice->id)));
	/* (a few steps: each of them sees at least one) */
	for (i = 0; i < 200 && !same; i++)
	{
		guint n;

		craft_connection_send(alice->conn, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", alice->spawn[0] + 0.02 * (i % 20),
		                                                           alice->spawn[1], alice->spawn[2], (gdouble)(i % 90), 0.0, TRUE));
		bot_pump(alice, 5);
		bot_pump(bob, 25);
		bot_pump(carol, 25);
		for (k = 0; k < bob->moves->len && !same; k++)
			for (n = 0; n < carol->moves->len; n++)
				same |= g_ptr_array_index(bob->moves, k) == g_ptr_array_index(carol->moves, n);
	}
	g_assert_cmpuint(bob->moves->len, >, 0);
	g_assert_cmpuint(carol->moves->len, >, 0);
	g_assert_true(same);
	bot_free(carol);
	bot_free(bob);
	bot_free(alice);
	craft_server_stop(server, "test over");
	rm_rf(dir);
}

/* the world's clock, in ticks */
static guint64
level_time(
	CraftServer *server
){
	CraftLevelInfo *level = craft_server_dup_level(server);
	guint64 t = level->time;

	craft_level_info_free(level);
	return t;
}

/*
 * server.world.daylight_cycle off (0.32): the time of day holds while the
 * world runs, /time set still moves it, and turning it back on (read once
 * a second) lets it run again
 */
static void
test_daylight_cycle(void)
{
	g_autofree gchar *dir = make_world_dir();
	g_autoptr(CraftConfig) config = test_config("flat");
	g_autoptr(CraftServer) server = NULL;
	g_autoptr(GError) error = NULL;
	Bot *alice;
	guint64 t0;

	g_assert_true(craft_config_set_boolean(config, "server.world.daylight_cycle", FALSE, &error));
	g_assert_no_error(error);
	server = craft_server_new(config, dir);
	g_assert_true(craft_server_start(server, FALSE, &error));
	g_assert_no_error(error);
	alice = join_local(server, "Alice");
	WAIT_FOR(alice, alice->id != 0);

	/* held: the world ticks, the clock does not */
	t0 = level_time(server);
	bot_pump(alice, 400);
	g_assert_false(craft_server_is_paused(server));
	g_assert_cmpuint(level_time(server), ==, t0);

	/* /time set still sets it, and it stays there */
	craft_server_run_command(server, "time set 6000");
	WAIT_FOR(alice, level_time(server) % 24000 == 6000);
	t0 = level_time(server);
	bot_pump(alice, 300);
	g_assert_cmpuint(level_time(server), ==, t0);

	/* on again: it runs */
	g_assert_true(craft_config_set_boolean(config, "server.world.daylight_cycle", TRUE, &error));
	g_assert_no_error(error);
	WAIT_FOR(alice, level_time(server) > t0 + 5);

	bot_free(alice);
	craft_server_stop(server, "test over");
	rm_rf(dir);
}

/*
 * single player pauses: the clock and every edit stop while the host
 * alone asks; a second player resumes the world, and leaving pauses it
 * again; lifting the request resumes it and the held edit lands
 */
static void
test_pause(void)
{
	g_autofree gchar *dir = make_world_dir();
	g_autoptr(CraftConfig) config = test_config("flat");
	g_autoptr(CraftServer) server = craft_server_new(config, dir);
	g_autoptr(GError) error = NULL;
	Bot *alice;
	Bot *bob;
	guint64 t0;
	gint sx;
	gint sz;

	g_assert_true(craft_server_start(server, FALSE, &error));
	g_assert_no_error(error);
	alice = join_local(server, "Alice");
	WAIT_FOR(alice, alice->id != 0);
	sx = (gint)floor(alice->spawn[0]);
	sz = (gint)floor(alice->spawn[2]);
	WAIT_FOR(alice, bot_block(alice, sx + 1, 64, sz) > 0);
	g_assert_false(craft_server_is_paused(server));

	/* paused: the clock stands still and a dig waits */
	craft_server_set_paused(server, TRUE);
	WAIT_FOR(alice, craft_server_is_paused(server));
	t0 = level_time(server);
	alice->block_changes = 0;
	craft_connection_send(alice->conn, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", sx + 1, 64, sz));
	bot_pump(alice, 400);
	g_assert_cmpuint(level_time(server), ==, t0);
	g_assert_cmpuint(alice->block_changes, ==, 0);
	g_assert_true(craft_server_is_paused(server));

	/* a second player: the world runs (Alice's dig with it) */
	bob = join_local(server, "Bob");
	WAIT_FOR(bob, bob->id != 0);
	WAIT_FOR(alice, !craft_server_is_paused(server) && alice->block_changes > 0);
	g_assert_cmpint(alice->last_change[3], ==, 0);
	WAIT_FOR(alice, level_time(server) > t0 + 5);

	/* Bob leaves: paused again, still asked */
	bot_free(bob);
	WAIT_FOR(alice, craft_server_is_paused(server));
	t0 = level_time(server);
	bot_pump(alice, 300);
	g_assert_cmpuint(level_time(server), ==, t0);

	/* lifted: running again */
	craft_server_set_paused(server, FALSE);
	WAIT_FOR(alice, !craft_server_is_paused(server) && level_time(server) > t0 + 5);

	bot_free(alice);
	craft_server_stop(server, "test over");
	rm_rf(dir);
}

/* ── the web listener ────────────────────────────────────────────────── */

static void
on_ws_connected(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	CraftConnection **out = data;
	g_autoptr(GError) error = NULL;

	(void)source;
	*out = craft_websocket_connection_connect_finish(result, &error);
	g_assert_no_error(error);
}

/* GET http://127.0.0.1:PORT/PATH, optionally with one extra header; the body */
static gchar *
http_get(
	guint16      port,
	const gchar *path,
	const gchar *header,
	const gchar *value,
	guint       *out_status
){
	g_autoptr(SoupSession) session = soup_session_new();
	g_autofree gchar *url = g_strdup_printf("http://127.0.0.1:%u%s", port, path);
	g_autoptr(SoupMessage) msg = soup_message_new(SOUP_METHOD_GET, url);
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;

	if (header != NULL)
		soup_message_headers_replace(soup_message_get_request_headers(msg), header, value);
	body = soup_session_send_and_read(session, msg, NULL, &error);
	g_assert_no_error(error);
	if (out_status != NULL)
		*out_status = soup_message_get_status(msg);
	return g_strndup(g_bytes_get_data(body, NULL), g_bytes_get_size(body));
}

/* a GET with two request headers; returns the body */
static gchar *
http_get2(
	guint16      port,
	const gchar *path,
	const gchar *h1,
	const gchar *v1,
	const gchar *h2,
	const gchar *v2
){
	g_autoptr(SoupSession) session = soup_session_new();
	g_autofree gchar *url = g_strdup_printf("http://127.0.0.1:%u%s", port, path);
	g_autoptr(SoupMessage) msg = soup_message_new(SOUP_METHOD_GET, url);
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;

	soup_message_headers_replace(soup_message_get_request_headers(msg), h1, v1);
	soup_message_headers_replace(soup_message_get_request_headers(msg), h2, v2);
	body = soup_session_send_and_read(session, msg, NULL, &error);
	g_assert_no_error(error);
	return g_strndup(g_bytes_get_data(body, NULL), g_bytes_get_size(body));
}

/*
 * the protocol over a WebSocket (ws://, as an HTTPS proxy forwards it):
 * joining, chunks, a packet far larger than one message (a 300 KB chat
 * line, split and joined again), /api/status, and the server's stop
 * reaching the player as a reason
 */
static void
test_websocket(void)
{
	g_autofree gchar *dir = make_world_dir();
	g_autoptr(CraftConfig) config = test_config("flat");
	g_autoptr(CraftServer) server = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *status = NULL;
	g_autofree gchar *big = NULL;
	CraftConnection *conn = NULL;
	guint code = 0;
	Bot *b;

	g_assert_true(craft_config_set_boolean(config, "server.web.enabled", TRUE, &error));
	g_assert_true(craft_config_set_int(config, "server.web.port", 0, &error));
	g_assert_true(craft_config_set_string(config, "server.motd", "web test", &error));
	server = craft_server_new(config, dir);
	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(craft_server_get_web_port(server), >, 0);

	url = g_strdup_printf("ws://127.0.0.1:%u%s", craft_server_get_web_port(server), CRAFT_WEBSOCKET_PATH);
	g_assert_true(craft_websocket_address_is_url(url));
	g_assert_true(craft_websocket_address_is_url("  WSS://example.com/librecraft"));
	g_assert_false(craft_websocket_address_is_url("example.com:26565"));
	craft_websocket_connection_connect_async(url, 5, 256, NULL, on_ws_connected, &conn);
	while (conn == NULL)
		g_main_context_iteration(NULL, TRUE);
	b = bot_new(conn);
	craft_connection_send(b->conn, craft_packet_new_printf(CRAFT_PACKET_HELLO, "(uss)", CRAFT_PROTOCOL_VERSION,
	                                                       "Webby", "test"));
	WAIT_FOR(b, b->id != 0);
	WAIT_FOR(b, g_hash_table_size(b->chunks) > 10);

	/* 300 KB in one packet: five messages on the wire; the server cuts chat to 256 */
	big = g_strnfill(300 * 1024, 'w');
	craft_connection_send(b->conn, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", big));
	WAIT_FOR(b, chat_contains(b, "<Webby> wwwwwwww"));

	/* the status API */
	status = http_get(craft_server_get_web_port(server), "/api/status", NULL, NULL, &code);
	g_assert_cmpuint(code, ==, 200);
	g_assert_nonnull(strstr(status, "\"game\":\"librecraft\""));
	g_assert_nonnull(strstr(status, "\"motd\":\"web test\""));
	g_assert_nonnull(strstr(status, "\"online\":1"));
	{
		g_autofree gchar *missing = http_get(craft_server_get_web_port(server), "/nothing", NULL, NULL, &code);

		g_assert_cmpuint(code, ==, 404);
	}

	/* stopping tells the player why, through the WebSocket */
	craft_server_stop(server, "test over");
	WAIT_FOR(b, craft_connection_is_closed(b->conn));
	g_assert_nonnull(strstr(craft_connection_get_close_reason(b->conn), "test over"));
	bot_free(b);
	rm_rf(dir);
}

/* answers with the client's address as the listener sees it */
static void
on_who(
	CraftWeb        *web,
	CraftWebRequest *request,
	gpointer         user_data
){
	(void)web;
	(void)user_data;
	craft_web_request_respond(request, 200, "text/plain", craft_web_request_get_remote_address(request), -1);
}

static gpointer
run_context(
	gpointer data
){
	GMainLoop *loop = data;

	g_main_context_push_thread_default(g_main_loop_get_context(loop));
	g_main_loop_run(loop);
	g_main_context_pop_thread_default(g_main_loop_get_context(loop));
	return NULL;
}

/*
 * routes and trusted proxies on a bare listener: a trusted peer names the
 * client in the one header server.web.address_header picks (by default
 * X-Forwarded-For, read from the right past our own proxies; then
 * CF-Connecting-IP), an untrusted one cannot, a header that is no address
 * is ignored, and a header other than the chosen one is never believed
 * (behind nginx a client could set CF-Connecting-IP itself)
 */
static void
test_web_routes(void)
{
	/* a second proxy of ours (10.x) sits in front of this one */
	static const gchar *const local[] = { "127.0.0.1", "10.0.0.0/8", NULL };
	static const gchar *const elsewhere[] = { "10.0.0.0/8", "::1", NULL };
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(GMainLoop) loop = g_main_loop_new(context, FALSE);
	g_autoptr(GError) error = NULL;
	GThread *thread;
	guint16 port;
	guint i;

	for (i = 0; i < 3; i++)
	{
		g_autoptr(CraftWeb) web = craft_web_new();
		g_autofree gchar *plain = NULL;
		g_autofree gchar *cf = NULL;
		g_autofree gchar *xff = NULL;
		g_autofree gchar *junk = NULL;
		g_autofree gchar *spoof = NULL;
		g_autofree gchar *mixed = NULL;
		/* i 0: trusted, X-Forwarded-For; 1: not trusted; 2: trusted, CF-Connecting-IP */
		gboolean trusted = (i != 1);
		gboolean cf_mode = (i == 2);

		craft_web_set_trusted_proxies(web, trusted ? local : elsewhere);
		if (cf_mode)
			craft_web_set_address_header(web, "cf-connecting-ip");
		craft_web_add_handler(web, "/who", on_who, NULL, NULL);
		g_assert_true(craft_web_has_handler(web, "/who"));
		g_assert_false(craft_web_has_handler(web, "/"));
		g_assert_true(craft_web_listen(web, context, "127.0.0.1", 0, &error));
		g_assert_no_error(error);
		port = craft_web_get_port(web);
		thread = g_thread_new("web-test", run_context, loop);

		plain = http_get(port, "/who", NULL, NULL, NULL);
		cf = http_get(port, "/who", "CF-Connecting-IP", "203.0.113.7", NULL);
		xff = http_get(port, "/who", "X-Forwarded-For", "198.51.100.4, 10.1.2.3", NULL);
		junk = http_get(port, "/who", "X-Forwarded-For", "evil; drop", NULL);
		/* CWE-348: what a client wrote itself (leftmost) is not believed */
		spoof = http_get(port, "/who", "X-Forwarded-For", "6.6.6.6, 198.51.100.4, 10.1.2.3", NULL);
		/* CWE-348: a client's own CF-Connecting-IP next to the proxy's X-Forwarded-For */
		mixed = http_get2(port, "/who", "CF-Connecting-IP", "6.6.6.6", "X-Forwarded-For", "198.51.100.4");
		g_assert_cmpstr(plain, ==, "127.0.0.1");
		g_assert_cmpstr(cf, ==, cf_mode ? "203.0.113.7" : "127.0.0.1");
		g_assert_cmpstr(xff, ==, (trusted && !cf_mode) ? "198.51.100.4" : "127.0.0.1");
		g_assert_cmpstr(junk, ==, "127.0.0.1");
		g_assert_cmpstr(spoof, ==, (trusted && !cf_mode) ? "198.51.100.4" : "127.0.0.1");
		g_assert_cmpstr(mixed, ==, cf_mode ? "6.6.6.6" : (trusted ? "198.51.100.4" : "127.0.0.1"));

		craft_web_stop(web, 200);
		g_main_loop_quit(loop);
		g_thread_join(thread);
	}
}

/* edits survive a restart; the editor files are written */
static void
test_persistence(void)
{
	g_autofree gchar *dir = make_world_dir();
	g_autoptr(CraftConfig) config = test_config("flat");
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	guint16 glass = lrg_voxel_block_registry_lookup(reg, "glass");
	gdouble spawn[3];
	gint x;
	gint z;

	{
		g_autoptr(CraftServer) server = craft_server_new(config, dir);
		Bot *b;

		g_assert_true(craft_server_start(server, FALSE, &error));
		/* a second server cannot open the same world */
		{
			g_autoptr(CraftServer) twin = craft_server_new(config, dir);
			g_autoptr(GError) e2 = NULL;

			g_assert_false(craft_server_start(twin, FALSE, &e2));
			g_assert_error(e2, CRAFT_ERROR, CRAFT_ERROR_WORLD);
		}
		b = join_local(server, "Builder");
		WAIT_FOR(b, b->id != 0);
		memcpy(spawn, b->spawn, sizeof(spawn));
		x = (gint)floor(spawn[0]) + 2;
		z = (gint)floor(spawn[2]);
		WAIT_FOR(b, bot_block(b, x, 64, z) > 0);
		craft_connection_send(b->conn, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, z, glass));
		craft_connection_send(b->conn, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", spawn[0] + 1.0, spawn[1],
		                                                 spawn[2], 45.0, 10.0, TRUE));
		WAIT_FOR(b, b->last_change[3] == glass);
		bot_free(b);
		craft_server_stop(server, NULL);
	}

	{
		g_autofree gchar *rv = g_build_filename(dir, "world.rvworld", NULL);
		g_autofree gchar *rl = g_build_filename(dir, "world.rlevel", NULL);
		g_autofree gchar *pl = g_build_filename(dir, "players", "Builder.yaml", NULL);

		g_assert_true(g_file_test(rv, G_FILE_TEST_IS_REGULAR));
		g_assert_true(g_file_test(rl, G_FILE_TEST_IS_REGULAR));
		g_assert_true(g_file_test(pl, G_FILE_TEST_IS_REGULAR));
	}

	{
		g_autoptr(CraftServer) server = craft_server_new(config, dir);
		Bot *b;

		g_assert_true(craft_server_start(server, FALSE, &error));
		g_assert_no_error(error);
		b = join_local(server, "Builder");
		WAIT_FOR(b, b->id != 0);
		/* back where it left, and its glass is still there */
		g_assert_cmpfloat(fabs(b->spawn[0] - (spawn[0] + 1.0)), <, 0.001);
		WAIT_FOR(b, bot_block(b, x, 65, z) == glass);
		bot_free(b);
		craft_server_stop(server, NULL);
	}
	rm_rf(dir);
}

/* players far apart tick in separate regions; meeting merges them */
static void
test_regions(void)
{
	g_autofree gchar *dir = make_world_dir();
	g_autoptr(CraftConfig) config = test_config("void");
	g_autoptr(CraftServer) server = craft_server_new(config, dir);
	g_autoptr(GError) error = NULL;
	CraftServerStats st;
	Bot *a;
	Bot *b;
	guint n;

	g_assert_true(craft_server_start(server, FALSE, &error));
	a = join_local(server, "North");
	b = join_local(server, "South");
	WAIT_FOR(a, a->id != 0);
	WAIT_FOR(b, b->id != 0);
	/* together at spawn: one region */
	for (n = 0; n < 40; n++, bot_pump(a, 25))
	{
		craft_server_get_stats(server, &st);
		if (st.regions == 1 && st.players == 2)
			break;
	}
	g_assert_cmpuint(st.regions, ==, 1);

	/* South walks far away in steps the server accepts (creative: 64 per move) */
	for (n = 1; n <= 20; n++)
	{
		craft_connection_send(b->conn, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", b->spawn[0],
		                                                 b->spawn[1], b->spawn[2] + n * 50.0, 0.0, 0.0, FALSE));
		bot_pump(b, 60);
	}
	for (n = 0; n < 80; n++, bot_pump(a, 25))
	{
		craft_server_get_stats(server, &st);
		if (st.regions == 2)
			break;
	}
	g_assert_cmpuint(st.regions, ==, 2);
	/* North no longer sees South */
	WAIT_FOR(a, !g_hash_table_contains(a->players, GUINT_TO_POINTER(b->id)));

	/* and back, a step at a time (a move longer than 64 is refused): the regions merge again */
	craft_server_run_command(server, "list");
	for (n = 20; n > 0; n--)
	{
		craft_connection_send(b->conn, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", b->spawn[0],
		                                                 b->spawn[1], b->spawn[2] + (n - 1) * 50.0, 0.0, 0.0, FALSE));
		bot_pump(b, 60);
	}
	for (n = 0; n < 80; n++, bot_pump(a, 25))
	{
		craft_server_get_stats(server, &st);
		if (st.regions == 1)
			break;
	}
	g_assert_cmpuint(st.regions, ==, 1);
	WAIT_FOR(a, g_hash_table_contains(a->players, GUINT_TO_POINTER(b->id)));

	bot_free(a);
	bot_free(b);
	craft_server_stop(server, NULL);
	rm_rf(dir);
}

typedef struct
{
	GMutex lock;
	guint  slow_ticks;    /* ticks of the region holding South */
	guint  fast_ticks;    /* ticks of the region holding North */
} LagCount;

/* South's region takes 300 ms a tick; North's is quick */
static void
lag_hook(
	CraftServer *server,
	guint        region,
	const gchar *player,
	gpointer     data
){
	LagCount *c = data;

	(void)server;
	(void)region;
	g_mutex_lock(&c->lock);
	if (g_strcmp0(player, "South") == 0)
		c->slow_ticks++;
	else if (g_strcmp0(player, "North") == 0)
		c->fast_ticks++;
	g_mutex_unlock(&c->lock);
	if (g_strcmp0(player, "South") == 0)
		g_usleep(300 * 1000);
}

/* a region that lags slows only itself: the others keep their 20 ticks a second */
static void
test_region_lag(void)
{
	g_autofree gchar *dir = make_world_dir();
	g_autoptr(CraftConfig) config = test_config("void");
	g_autoptr(CraftServer) server = craft_server_new(config, dir);
	g_autoptr(GError) error = NULL;
	CraftServerStats st;
	LagCount count;
	Bot *a;
	Bot *b;
	guint n;
	guint fast0;
	guint slow0;
	gint64 t0;

	memset(&count, 0, sizeof(count));
	g_mutex_init(&count.lock);
	craft_server_set_region_tick_hook(server, lag_hook, &count);
	g_assert_true(craft_server_start(server, FALSE, &error));
	a = join_local(server, "North");
	b = join_local(server, "South");
	WAIT_FOR(a, a->id != 0);
	WAIT_FOR(b, b->id != 0);
	for (n = 1; n <= 20; n++)
	{
		craft_connection_send(b->conn, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", b->spawn[0],
		                                                 b->spawn[1], b->spawn[2] + n * 50.0, 0.0, 0.0, FALSE));
		bot_pump(b, 60);
	}
	for (n = 0; n < 200; n++, bot_pump(a, 25))
	{
		craft_server_get_stats(server, &st);
		if (st.regions == 2)
			break;
	}
	g_assert_cmpuint(st.regions, ==, 2);

	/* two seconds: North's region ticks about 40 times, South's about 6 */
	g_mutex_lock(&count.lock);
	fast0 = count.fast_ticks;
	slow0 = count.slow_ticks;
	g_mutex_unlock(&count.lock);
	t0 = g_get_monotonic_time();
	while (g_get_monotonic_time() - t0 < 2 * G_USEC_PER_SEC)
		bot_pump(a, 50);
	g_mutex_lock(&count.lock);
	g_assert_cmpuint(count.fast_ticks - fast0, >=, 25);
	g_assert_cmpuint(count.slow_ticks - slow0, <=, 10);
	g_mutex_unlock(&count.lock);
	craft_server_get_stats(server, &st);
	g_assert_cmpuint(st.lagged_ticks, >, 0);
	/* the full global phase still runs: a command gets its answer */
	craft_connection_send(a->conn, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/list"));
	WAIT_FOR(a, chat_contains(a, "2 online"));

	bot_free(a);
	bot_free(b);
	craft_server_stop(server, NULL);
	g_mutex_clear(&count.lock);
	rm_rf(dir);
}

static void
on_connected(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GSocketConnection **out = data;
	g_autoptr(GError) error = NULL;

	(void)source;
	*out = craft_server_address_connect_finish(result, &error);
	g_assert_no_error(error);
}

/* the same protocol over TCP, connecting through craft_server_address_connect_async() */
static void
test_tcp(void)
{
	g_autofree gchar *dir = make_world_dir();
	g_autoptr(CraftConfig) config = test_config("flat");
	g_autoptr(CraftServer) server = craft_server_new(config, dir);
	g_autoptr(GError) error = NULL;
	g_autoptr(GSocketConnection) sock = NULL;
	g_autofree gchar *address = NULL;
	Bot *b;

	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(craft_server_get_port(server), >, 0);
	address = g_strdup_printf("127.0.0.1:%u", craft_server_get_port(server));
	craft_server_address_connect_async(address, TRUE, 5, NULL, on_connected, &sock);
	while (sock == NULL)
		g_main_context_iteration(NULL, TRUE);

	b = bot_new(craft_socket_connection_new(G_IO_STREAM(sock), "test", 256));
	craft_connection_send(b->conn, craft_packet_new_printf(CRAFT_PACKET_HELLO, "(uss)", CRAFT_PROTOCOL_VERSION, "Remote", "test"));
	WAIT_FOR(b, b->id != 0);
	WAIT_FOR(b, g_hash_table_size(b->chunks) > 10);

	/* a wrong protocol version is refused with a reason */
	{
		g_autoptr(GSocketConnection) s2 = NULL;
		Bot *old;

		craft_server_address_connect_async(address, TRUE, 5, NULL, on_connected, &s2);
		while (s2 == NULL)
			g_main_context_iteration(NULL, TRUE);
		old = bot_new(craft_socket_connection_new(G_IO_STREAM(s2), "old", 256));
		craft_connection_send(old->conn, craft_packet_new_printf(CRAFT_PACKET_HELLO, "(uss)", 999, "Oldie", "test"));
		WAIT_FOR(old, craft_connection_is_closed(old->conn));
		g_assert_nonnull(strstr(craft_connection_get_close_reason(old->conn), "protocol version"));
		bot_free(old);
	}

	/* a 0.12 client's hello has three fields: refused by version, not read past them */
	{
		g_autoptr(GSocketConnection) s3 = NULL;
		Bot *old;

		craft_server_address_connect_async(address, TRUE, 5, NULL, on_connected, &s3);
		while (s3 == NULL)
			g_main_context_iteration(NULL, TRUE);
		old = bot_new(craft_socket_connection_new(G_IO_STREAM(s3), "old2", 256));
		craft_connection_send(old->conn, craft_packet_new_printf(CRAFT_PACKET_HELLO, "(uss)", 5u, "Older", "0.12.0"));
		WAIT_FOR(old, craft_connection_is_closed(old->conn));
		g_assert_nonnull(strstr(craft_connection_get_close_reason(old->conn), "protocol version 5"));
		bot_free(old);
	}

	bot_free(b);
	craft_server_stop(server, NULL);
	rm_rf(dir);
}

/* VIEW_DISTANCE: a client that draws 2 chunks across and 1 up is sent no
 * more than those, nor more than the server's own view */
static void
test_view_distance(void)
{
	g_autofree gchar *dir = make_world_dir();
	g_autoptr(CraftConfig) config = test_config("flat");
	g_autoptr(CraftServer) server = craft_server_new(config, dir);
	g_autoptr(GError) error = NULL;
	Bot *b;
	GHashTableIter iter;
	gpointer k;
	guint i;

	g_assert_true(craft_server_start(server, FALSE, &error));
	g_assert_no_error(error);
	b = join_local(server, "Near");
	craft_connection_send(b->conn, craft_packet_new_printf(CRAFT_PACKET_VIEW_DISTANCE, "(uu)", 2u, 1u));
	WAIT_FOR(b, b->id != 0 && g_hash_table_size(b->chunks) > 0);
	/* let the view fill */
	for (i = 0; i < 40; i++)
		bot_pump(b, 25);
	g_assert_cmpuint(g_hash_table_size(b->chunks), >, 0);
	/* (2 x 2 + 1)^2 columns of 3 rows at most, around the spawn's chunk */
	g_assert_cmpuint(g_hash_table_size(b->chunks), <=, 75);
	g_hash_table_iter_init(&iter, b->chunks);
	while (g_hash_table_iter_next(&iter, &k, NULL))
	{
		CraftChunkPos p;
		CraftChunkPos at;

		craft_chunk_pos_from_key(*(gint64 *)k, &p);
		craft_chunk_pos_from_block((gint)floor(b->spawn[0]), (gint)floor(b->spawn[1]), (gint)floor(b->spawn[2]), &at);
		g_assert_cmpint(ABS(p.x - at.x), <=, 2);
		g_assert_cmpint(ABS(p.z - at.z), <=, 2);
		g_assert_cmpint(ABS(p.y - at.y), <=, 1);
	}
	bot_free(b);
	craft_server_stop(server, NULL);
	rm_rf(dir);
}

/* the default generator: bedrock floor, deepslate, air outside the bounds */
static void
test_generator(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, &error);
	g_autoptr(CraftWorldGenerator) gen = NULL;
	g_autoptr(LrgVoxelChunk) bottom = NULL;
	g_autoptr(LrgVoxelChunk) below = NULL;
	g_autoptr(LrgVoxelChunk) deep = NULL;
	g_autoptr(LrgVoxelChunk) again = NULL;
	guint16 bedrock = lrg_voxel_block_registry_lookup(reg, "bedrock");
	guint16 deepslate = lrg_voxel_block_registry_lookup(reg, "deepslate");

	g_assert_no_error(error);
	gen = craft_world_generator_new(reg, "default", 42, -256, 511, &error);
	g_assert_no_error(error);
	bottom = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(gen), 0, -8, 0);
	g_assert_cmpuint(lrg_voxel_chunk_get(bottom, 3, 0, 7), ==, bedrock);
	below = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(gen), 0, -9, 0);
	g_assert_true(lrg_voxel_chunk_is_empty(below));
	deep = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(gen), 5, -4, 5);
	g_assert_cmpuint(lrg_voxel_chunk_count_id(deep, deepslate), >, 1000);
	/* deterministic */
	again = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(gen), 5, -4, 5);
	g_assert_cmpuint(lrg_voxel_chunk_checksum(deep), ==, lrg_voxel_chunk_checksum(again));
	g_assert_cmpuint(craft_world_seed_from_string("12"), ==, 12);
	g_assert_cmpuint(craft_world_seed_from_string("librecraft"), ==, craft_world_seed_from_string("librecraft"));
}

/* an overworld's world.rvworld names the librecraft generator, and
 * libregnum's loader builds the world's own generator from it */
static void
test_overworld_rvworld(void)
{
	g_autofree gchar *dir = make_world_dir();
	g_autoptr(CraftConfig) config = test_config("overworld");
	g_autoptr(GError) error = NULL;
	g_autofree gchar *rv = g_build_filename(dir, "world.rvworld", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	g_autoptr(LrgVoxelGenerator) via = NULL;
	g_autoptr(CraftWorldGenerator) direct = NULL;
	g_autoptr(LrgVoxelChunk) a = NULL;
	g_autoptr(LrgVoxelChunk) b = NULL;
	g_autoptr(LrgVoxelWorldComponent) comp = NULL;
	g_autoptr(CraftLevelInfo) level = NULL;
	g_autofree gchar *level_path = g_build_filename(dir, "level.yaml", NULL);

	{
		g_autoptr(CraftServer) server = craft_server_new(config, dir);

		g_assert_true(craft_server_start(server, FALSE, &error));
		g_assert_no_error(error);
		craft_server_stop(server, NULL);
	}
	g_assert_true(g_file_get_contents(rv, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "generator: librecraft"));
	g_assert_null(strstr(text, "recipe:"));

	/* without the factory the world does not load; with it, it does */
	comp = lrg_voxel_world_component_new();
	g_assert_false(lrg_voxel_world_component_load_asset(comp, rv, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	craft_world_generator_register_factory();
	g_assert_true(lrg_voxel_world_component_load_asset(comp, rv, &error));
	g_assert_no_error(error);

	/* and it is the world's generator: the same chunk as the game's */
	level = craft_level_info_load(level_path, &error);
	g_assert_no_error(error);
	via = lrg_voxel_generator_new_from_factory("librecraft", reg, NULL, 0, dir, &error);
	g_assert_no_error(error);
	direct = craft_world_generator_new(reg, "overworld", level->seed, level->min_y, level->max_y, &error);
	g_assert_no_error(error);
	a = lrg_voxel_generator_generate(via, 1, 2, -1);
	b = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(direct), 1, 2, -1);
	g_assert_cmpuint(lrg_voxel_chunk_checksum(a), ==, lrg_voxel_chunk_checksum(b));
	g_assert_true(lrg_voxel_generator_unregister_factory("librecraft"));
}

/* bulk edits on a stopped world, refused while a server holds it */
static void
test_world_edit(void)
{
	g_autofree gchar *dir = make_world_dir();
	g_autoptr(CraftConfig) config = test_config("flat");
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftServer) server = craft_server_new(config, dir);
	g_autoptr(CraftWorldEdit) edit = NULL;
	g_autoptr(GHashTable) counts = NULL;
	CraftBlockPos lo = { -3, 64, -3 };
	CraftBlockPos hi = { 3, 70, 3 };
	CraftBlockPos p0 = { 0, 65, 0 };
	CraftBlockPos p1 = { 0, 66, 0 };
	CraftBlockPos huge0 = { -100000, 0, -100000 };
	CraftBlockPos huge1 = { 100000, 10, 100000 };
	guint16 glass;
	guint16 grass;
	gint64 n;

	g_assert_true(craft_server_start(server, FALSE, &error));
	/* the running server holds the world */
	g_assert_null(craft_world_edit_open(dir, &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD);
	g_clear_error(&error);
	craft_server_stop(server, NULL);

	edit = craft_world_edit_open(dir, &error);
	g_assert_no_error(error);
	glass = lrg_voxel_block_registry_lookup(craft_world_edit_get_registry(edit), "glass");
	grass = lrg_voxel_block_registry_lookup(craft_world_edit_get_registry(edit), "grass");
	/* the flat world: one layer of grass at y = 64 across the box */
	counts = craft_world_edit_count(edit, &lo, &hi, &error);
	g_assert_no_error(error);
	g_assert_cmpint(*(gint64 *)g_hash_table_lookup(counts, "grass"), ==, 49);
	g_assert_cmpint(craft_world_edit_replace(edit, &lo, &hi, grass, glass, &error), ==, 49);
	n = craft_world_edit_fill(edit, &p0, &p1, glass, &error);
	g_assert_cmpint(n, ==, 2);
	g_assert_no_error(error);
	/* a box over the limit is refused before doing anything */
	g_assert_cmpint(craft_world_edit_fill(edit, &huge0, &huge1, glass, &error), ==, -1);
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	craft_world_edit_close(edit);

	/* the server sees the edits */
	{
		g_autoptr(CraftServer) again = craft_server_new(config, dir);
		Bot *b;

		g_assert_true(craft_server_start(again, FALSE, &error));
		b = join_local(again, "Checker");
		WAIT_FOR(b, b->id != 0);
		WAIT_FOR(b, bot_block(b, 2, 64, 2) == glass && bot_block(b, 0, 66, 0) == glass);
		bot_free(b);
		craft_server_stop(again, NULL);
	}
	rm_rf(dir);
}

/* ── authentication (protocol 7) ─────────────────────────────────────── */

/* a TCP bot that says hello as @name and holds @keys (taken; nullable) */
static Bot *
auth_bot(
	CraftServer    *server,
	const gchar    *name,
	LrgAuthKeyring *keys
){
	g_autofree gchar *address = g_strdup_printf("127.0.0.1:%u", craft_server_get_port(server));
	g_autoptr(GSocketConnection) sock = NULL;
	Bot *b;

	craft_server_address_connect_async(address, FALSE, 5, NULL, on_connected, &sock);
	while (sock == NULL)
		g_main_context_iteration(NULL, TRUE);
	b = bot_new(craft_socket_connection_new(G_IO_STREAM(sock), name, 256));
	b->keys = keys;
	b->name = g_strdup(name);
	craft_connection_send(b->conn, craft_packet_new_printf(CRAFT_PACKET_HELLO, "(uss)", CRAFT_PROTOCOL_VERSION, name, "test"));
	return b;
}

static LrgAuthKeyring *
keyring_of(
	LrgAuthKey *first,
	...
) G_GNUC_NULL_TERMINATED;

static LrgAuthKeyring *
keyring_of(
	LrgAuthKey *first,
	...
){
	LrgAuthKeyring *ring = lrg_auth_keyring_new();
	va_list args;
	LrgAuthKey *k;

	va_start(args, first);
	for (k = first; k != NULL; k = va_arg(args, LrgAuthKey *))
		lrg_auth_keyring_add(ring, k);
	va_end(args);
	return ring;
}

static void
append_key(
	const gchar *path,
	const gchar *name,
	LrgAuthKey  *key
){
	g_autofree gchar *old = NULL;
	g_autofree gchar *line = lrg_auth_key_get_public_line(key);
	g_autofree gchar *text = NULL;

	if (!g_file_get_contents(path, &old, NULL, NULL))
		old = g_strdup("# test keys\n");
	text = g_strdup_printf("%sname=\"%s\" %s\n", old, name, line);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

/*
 * key authentication: a client offering two keys gets in with the second;
 * a key tied to another name, unknown keys past the attempt limit, no key
 * at all and a reply that is not a key are refused; a key added to the
 * file while the server runs works at once; the single-player host (an
 * in-process connection) needs no key
 */
static void
test_auth_keys(void)
{
	g_autofree gchar *dir = make_world_dir();
	g_autofree gchar *keyfile = g_build_filename(dir, "authorized_keys", NULL);
	g_autoptr(CraftConfig) config = test_config("flat");
	g_autoptr(CraftServer) server = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgAuthKey) alice = lrg_auth_key_generate("alice", NULL);
	g_autoptr(LrgAuthKey) bob = lrg_auth_key_generate("bob", NULL);
	g_autoptr(LrgAuthKey) junk1 = lrg_auth_key_generate(NULL, NULL);
	g_autoptr(LrgAuthKey) junk2 = lrg_auth_key_generate(NULL, NULL);
	g_autoptr(LrgAuthKey) junk3 = lrg_auth_key_generate(NULL, NULL);
	const gchar *methods[] = { "key", NULL };
	Bot *b;

	append_key(keyfile, "Alice_1", alice);
	g_assert_true(craft_config_set_string_list(config, "server.access.auth.methods", methods, &error));
	g_assert_true(craft_config_set_string(config, "server.access.auth.authorized_keys", keyfile, &error));
	g_assert_true(craft_config_set_int(config, "server.access.auth.max_attempts", 3, &error));
	g_assert_no_error(error);
	server = craft_server_new(config, dir);
	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);

	/* two keys: the first is not listed, the second is (for this name) */
	b = auth_bot(server, "Alice_1", keyring_of(bob, alice, NULL));
	WAIT_FOR(b, b->id != 0);
	g_assert_cmpuint(b->challenges, ==, 1);
	g_assert_cmpuint(b->refusals, ==, 1);
	bot_free(b);

	/* alice's key under another name */
	b = auth_bot(server, "Mallory", keyring_of(alice, NULL));
	WAIT_FOR(b, craft_connection_is_closed(b->conn));
	g_assert_cmpuint(b->id, ==, 0);
	g_assert_cmpuint(b->refusals, ==, 1);
	bot_free(b);

	/* unknown keys until the server's limit */
	b = auth_bot(server, "Spammer", keyring_of(junk1, junk2, junk3, bob, NULL));
	WAIT_FOR(b, craft_connection_is_closed(b->conn));
	g_assert_cmpuint(b->id, ==, 0);
	g_assert_nonnull(strstr(craft_connection_get_close_reason(b->conn), "none of your keys"));
	g_assert_cmpuint(b->next_key, ==, 3);
	bot_free(b);

	/* no keys at all */
	b = auth_bot(server, "Nobody", NULL);
	WAIT_FOR(b, craft_connection_is_closed(b->conn));
	g_assert_cmpuint(b->challenges, ==, 1);
	g_assert_cmpuint(b->id, ==, 0);
	bot_free(b);

	/* something other than a key */
	b = auth_bot(server, "Talker", NULL);
	b->junk_reply = TRUE;
	WAIT_FOR(b, craft_connection_is_closed(b->conn));
	g_assert_nonnull(strstr(craft_connection_get_close_reason(b->conn), "expected a key"));
	bot_free(b);

	/* an operator adds bob's key: it works for the very next join */
	append_key(keyfile, "Bob_2", bob);
	b = auth_bot(server, "bob_2", keyring_of(bob, NULL));
	WAIT_FOR(b, b->id != 0);
	g_assert_cmpuint(b->refusals, ==, 0);
	bot_free(b);

	/* the in-process host never needs one */
	b = join_local(server, "Host");
	WAIT_FOR(b, b->id != 0);
	g_assert_cmpuint(b->challenges, ==, 0);
	bot_free(b);

	craft_server_stop(server, NULL);
	rm_rf(dir);
}

/*
 * a signature made for one connection's challenge is worthless on another
 * (the nonce is fresh per challenge), and a challenge's own context and
 * name are signed (replay, CWE-294)
 */
static void
test_auth_replay(void)
{
	g_autofree gchar *dir = make_world_dir();
	g_autofree gchar *keyfile = g_build_filename(dir, "authorized_keys", NULL);
	g_autoptr(CraftConfig) config = test_config("flat");
	g_autoptr(CraftServer) server = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgAuthKey) alice = lrg_auth_key_generate("alice", NULL);
	const gchar *methods[] = { "key", NULL };
	Bot *first;
	Bot *second;

	append_key(keyfile, "Alice_1", alice);
	g_assert_true(craft_config_set_string_list(config, "server.access.auth.methods", methods, &error));
	g_assert_true(craft_config_set_string(config, "server.access.auth.authorized_keys", keyfile, &error));
	server = craft_server_new(config, dir);
	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);

	/* an eavesdropper's connection that only collects a nonce */
	first = auth_bot(server, "Alice_1", NULL);
	first->junk_reply = TRUE;
	WAIT_FOR(first, first->nonce != NULL);
	g_assert_nonnull(first->nonce);

	/* the key's owner would sign this for the first connection; offering it on a second fails */
	second = auth_bot(server, "Alice_1", keyring_of(alice, NULL));
	second->replay_nonce = first->nonce;
	WAIT_FOR(second, craft_connection_is_closed(second->conn));
	g_assert_cmpuint(second->id, ==, 0);
	bot_free(second);
	bot_free(first);

	craft_server_stop(server, NULL);
	rm_rf(dir);
}

/*
 * a relay (CWE-294): a signature made for another server's name is
 * refused when server.access.auth.server_names is set, even with a valid
 * key and the right nonce; the names compare without case, port or a
 * trailing dot
 */
static void
test_auth_relay(void)
{
	g_autofree gchar *dir = make_world_dir();
	g_autofree gchar *keyfile = g_build_filename(dir, "authorized_keys", NULL);
	g_autoptr(CraftConfig) config = test_config("flat");
	g_autoptr(CraftServer) server = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgAuthKey) alice = lrg_auth_key_generate("alice", NULL);
	const gchar *methods[] = { "key", NULL };
	const gchar *names[] = { "play.example.com", "127.0.0.1", NULL };
	Bot *b;

	append_key(keyfile, "Alice_1", alice);
	g_assert_true(craft_config_set_string_list(config, "server.access.auth.methods", methods, &error));
	g_assert_true(craft_config_set_string(config, "server.access.auth.authorized_keys", keyfile, &error));
	g_assert_true(craft_config_set_string_list(config, "server.access.auth.server_names", names, &error));
	server = craft_server_new(config, dir);
	g_assert_true(craft_server_start(server, TRUE, &error));
	g_assert_no_error(error);

	/* the player meant to join evil.example, which passed this server's challenge on */
	b = auth_bot(server, "Alice_1", keyring_of(alice, NULL));
	b->dialed = g_strdup("evil.example:26565");
	WAIT_FOR(b, craft_connection_is_closed(b->conn));
	g_assert_cmpuint(b->id, ==, 0);
	bot_free(b);

	/*
	 * Fix: CWE-294 - the relay rewrites the name the packet claims to one this
	 * server answers to: the signature was made for the name dialed, so the
	 * context the server rebuilds differs and the key is refused.
	 */
	b = auth_bot(server, "Alice_1", keyring_of(alice, NULL));
	b->dialed = g_strdup("evil.example");
	b->claimed = g_strdup("play.example.com");
	WAIT_FOR(b, craft_connection_is_closed(b->conn) || b->refusals > 0);
	g_assert_cmpuint(b->id, ==, 0);
	bot_free(b);

	/* the same player dialing this server by one of its names gets in */
	b = auth_bot(server, "Alice_1", keyring_of(alice, NULL));
	b->dialed = g_strdup("Play.Example.COM.:26565");
	WAIT_FOR(b, b->id != 0);
	g_assert_cmpuint(b->id, !=, 0);
	bot_free(b);

	craft_server_stop(server, NULL);
	rm_rf(dir);
}

/* the server name a signature is bound to, from every address form */
static void
test_auth_host_of_address(void)
{
	static const gchar *const cases[][2] = {
		{ "play.example.com", "play.example.com" },
		{ "Play.Example.com:26565", "play.example.com" },
		{ "play.example.com.", "play.example.com" },
		{ "192.0.2.10:1234", "192.0.2.10" },
		{ "[2001:db8::1]:26565", "2001:db8::1" },
		{ "2001:db8::1", "2001:db8::1" },
		{ "wss://Play.Example.com/librecraft", "play.example.com" },
		{ "ws://127.0.0.1:26580/librecraft", "127.0.0.1" },
		{ "ws://[::1]:26580/librecraft", "::1" },
		{ "", "" },
		/* an address has one spelling, whatever the player or operator typed */
		{ "0:0:0:0:0:0:0:1", "::1" },
		{ "[2001:0DB8:0:0:0:0:0:1]:26565", "2001:db8::1" },
		/* nothing that names no host */
		{ ".", "" },
		{ "[]", "" },
		{ "ws:///path", "" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *host = craft_auth_host_of_address(cases[i][0]);

		g_assert_cmpstr(host, ==, cases[i][1]);
	}
	/* Fix: CWE-400 - a client's text far past any DNS name is no host */
	{
		g_autofree gchar *huge = g_strnfill(100000, 'a');
		g_autofree gchar *host = craft_auth_host_of_address(huge);

		g_assert_cmpstr(host, ==, "");
	}
	{
		g_autofree gchar *ctx = craft_auth_context_for_host("play.example.com");

		g_assert_cmpstr(ctx, ==, CRAFT_AUTH_CONTEXT " host=play.example.com");
	}
}

/* address authentication, alone and beside keys; bad settings stop the server */
static void
test_auth_addresses(void)
{
	g_autofree gchar *dir = make_world_dir();
	g_autoptr(GError) error = NULL;
	const gchar *addr_only[] = { "address", NULL };
	const gchar *both[] = { "key", "address", NULL };
	const gchar *elsewhere[] = { "10.0.0.0/8", NULL };
	const gchar *local[] = { "10.0.0.0/8", "127.0.0.1", NULL };
	const gchar *bad_method[] = { "password", NULL };
	const gchar *bad_address[] = { "not-an-address", NULL };
	Bot *b;

	/* only 10/8: a connection from 127.0.0.1 is turned away without a challenge */
	{
		g_autoptr(CraftConfig) config = test_config("flat");
		g_autoptr(CraftServer) server = NULL;

		craft_config_set_string_list(config, "server.access.auth.methods", addr_only, NULL);
		craft_config_set_string_list(config, "server.access.auth.allowed_addresses", elsewhere, NULL);
		server = craft_server_new(config, dir);
		g_assert_true(craft_server_start(server, TRUE, &error));
		b = auth_bot(server, "Outsider", NULL);
		WAIT_FOR(b, craft_connection_is_closed(b->conn));
		g_assert_nonnull(strstr(craft_connection_get_close_reason(b->conn), "listed addresses"));
		g_assert_cmpuint(b->challenges, ==, 0);
		bot_free(b);
		craft_server_stop(server, NULL);
	}

	/* keys or addresses: 127.0.0.1 is listed, so no challenge */
	{
		g_autoptr(CraftConfig) config = test_config("flat");
		g_autoptr(CraftServer) server = NULL;

		craft_config_set_string_list(config, "server.access.auth.methods", both, NULL);
		craft_config_set_string_list(config, "server.access.auth.allowed_addresses", local, NULL);
		server = craft_server_new(config, dir);
		g_assert_true(craft_server_start(server, TRUE, &error));
		b = auth_bot(server, "Neighbour", NULL);
		WAIT_FOR(b, b->id != 0);
		g_assert_cmpuint(b->challenges, ==, 0);
		bot_free(b);
		craft_server_stop(server, NULL);
	}

	/* a method or an address that does not parse: the server does not start open */
	{
		g_autoptr(CraftConfig) config = test_config("flat");
		g_autoptr(CraftServer) server = NULL;

		craft_config_set_string_list(config, "server.access.auth.methods", bad_method, NULL);
		server = craft_server_new(config, dir);
		g_assert_false(craft_server_start(server, TRUE, &error));
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG);
		g_clear_error(&error);
	}
	{
		g_autoptr(CraftConfig) config = test_config("flat");
		g_autoptr(CraftServer) server = NULL;

		craft_config_set_string_list(config, "server.access.auth.methods", addr_only, NULL);
		craft_config_set_string_list(config, "server.access.auth.allowed_addresses", bad_address, NULL);
		server = craft_server_new(config, dir);
		g_assert_false(craft_server_start(server, TRUE, &error));
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG);
		g_clear_error(&error);
	}
	/* a server name that is no name ("." is nothing once normalised): not
	 * skipped (an all-bad list would end up empty and accept any name) */
	{
		g_autoptr(CraftConfig) config = test_config("flat");
		g_autoptr(CraftServer) server = NULL;
		const gchar *bad_names[] = { ".", NULL };

		craft_config_set_string_list(config, "server.access.auth.server_names", bad_names, NULL);
		server = craft_server_new(config, dir);
		g_assert_false(craft_server_start(server, TRUE, &error));
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG);
		g_clear_error(&error);
	}
	rm_rf(dir);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/server/generator", test_generator);
	g_test_add_func("/server/play", test_play);
	g_test_add_func("/server/shared-moves", test_shared_moves);
	g_test_add_func("/server/pause", test_pause);
	g_test_add_func("/server/daylight-cycle", test_daylight_cycle);
	g_test_add_func("/server/view-distance", test_view_distance);
	g_test_add_func("/server/persistence", test_persistence);
	g_test_add_func("/server/regions", test_regions);
	g_test_add_func("/server/region-lag", test_region_lag);
	g_test_add_func("/server/tcp", test_tcp);
	g_test_add_func("/server/auth-keys", test_auth_keys);
	g_test_add_func("/server/auth-addresses", test_auth_addresses);
	g_test_add_func("/server/auth-replay", test_auth_replay);
	g_test_add_func("/server/auth-relay", test_auth_relay);
	g_test_add_func("/server/auth-host-of-address", test_auth_host_of_address);
	g_test_add_func("/server/websocket", test_websocket);
	g_test_add_func("/server/web-routes", test_web_routes);
	g_test_add_func("/server/world-edit", test_world_edit);
	g_test_add_func("/server/overworld-rvworld", test_overworld_rvworld);
	return g_test_run();
}
