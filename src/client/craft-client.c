/* craft-client.c - the game client: window, input, rendering and its connection
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The client is a view of a server.  It keeps a copy of the chunks the
 * server sent (an LrgVoxelWorld), lights and meshes them with libregnum,
 * predicts its own player's movement and edits, and draws.  Playing alone
 * starts an CraftServer in this process on its own threads and talks to it
 * through an in-process connection pair: the same server, the same
 * protocol and the same code paths as multiplayer.
 *
 * The frame loop runs on the main thread (raylib's rule).  Each frame it
 * iterates the default GMainContext (address resolution and connecting
 * are asynchronous GIO), drains the packets that arrived, moves the
 * player, lets the lighting and the renderer catch up within their
 * budgets, and draws.
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>
#include <rlgl.h>

G_DEFINE_FINAL_TYPE(CraftClient, craft_client, G_TYPE_OBJECT)

static gboolean start_world (CraftClient          *self,
                             const gchar          *folder,
                             const CraftLevelInfo *new_level,
                             GError              **error);

/*
 * Chunk bytes are decoded on a small pool so a burst of chunks does not
 * stall the frame.  Every CHUNK gets a serial; a newer CHUNK for the same
 * chunk or an unload makes older results stale.  BLOCK_CHANGEs for a
 * chunk still being decoded are held and applied right after it is
 * inserted, so their order is kept.
 */
typedef struct
{
	gint64           key;
	gint             c[3];
	guint            serial;
	GBytes          *bytes;    /* (owned) */
	LrgVoxelChunk   *chunk;    /* (owned) (nullable) the result */
	gchar           *error;    /* (owned) (nullable) */
	GAsyncQueue     *results;  /* (owned) */
} CraftDecodedChunk;

typedef struct
{
	gint    x;
	gint    y;
	gint    z;
	guint16 id;
	guint16 state;
	gboolean fluid;   /* a waterlogged cell's fluid (CELL_FLUIDS), not the block */
} CraftHeldChange;

static void flush_pending_commands (CraftClient *self);

static void
decoded_chunk_free(
	CraftDecodedChunk *d
){
	g_clear_pointer(&d->bytes, g_bytes_unref);
	g_clear_object(&d->chunk);
	g_free(d->error);
	g_clear_pointer(&d->results, g_async_queue_unref);
	g_free(d);
}

/* decode_worker: a pool thread decodes one chunk's bytes (no shared state) */
static void
decode_worker(
	gpointer data,
	gpointer user_data
){
	CraftDecodedChunk *d = data;
	g_autoptr(GError) error = NULL;

	(void)user_data;
	d->chunk = lrg_voxel_chunk_new_from_bytes(d->bytes, &error);
	if (d->chunk == NULL)
		d->error = g_strdup(error->message);
	g_clear_pointer(&d->bytes, g_bytes_unref);
	g_async_queue_push(d->results, d);
}


/* chunk packets decoded per frame: keeps frames even while the world streams in */
#define CHUNKS_PER_FRAME (48)
#define PACKETS_PER_FRAME (2000)
#define BLOCK_ROUGHNESS   (0.75f) /* rougher takes the colour out of far grass at noon */
#define PAD_HOLD          (3)     /* frames --pad holds a button, and lets it go */
#define PAD_SETTLE        (40)    /* frames in a world before --pad starts */

static void
remote_player_free(
	gpointer data
){
	CraftRemotePlayer *p = data;

	g_free(p->name);
	g_free(p);
}

/**
 * craft_client_entity_free: (skip)
 * @data: (transfer full): an entity the client knew
 */
void
craft_client_entity_free(
	gpointer data
){
	CraftClientEntity *e = data;

	g_free(e->kind);
	g_free(e->vehicle);
	g_clear_pointer(&e->extra, g_variant_unref);
	g_free(e);
}

static void
chat_line_free(
	gpointer data
){
	CraftChatLine *l = data;

	g_free(l->text);
	g_free(l);
}

/**
 * craft_client_send: (skip)
 * @self: the client
 * @packet: (transfer full): a packet, consumed
 */
void
craft_client_send(
	CraftClient *self,
	CraftPacket *packet
){
	if (self->conn != NULL)
		craft_connection_send(self->conn, packet);
	craft_packet_unref(packet);
}

/*
 * set_status:
 *
 * What the screen shows while not playing; also logged.
 */
static void
set_status(
	CraftClient      *self,
	CraftClientState  state,
	const gchar   *text
){
	self->state = state;
	g_free(self->status);
	self->status = g_strdup(text);
	if (state == CRAFT_CLIENT_DISCONNECTED)
		g_message("%s", text);
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
craft_client_dispose(
	GObject *object
){
	CraftClient *self = CRAFT_CLIENT(object);

	if (self->cancellable != NULL)
		g_cancellable_cancel(self->cancellable);
	if (self->conn != NULL && !craft_connection_is_closed(self->conn))
		craft_connection_close(self->conn, "quit");
	if (self->integrated != NULL)
		craft_server_stop(self->integrated, "the host left");
	g_clear_object(&self->integrated);
	g_clear_object(&self->conn);
	G_OBJECT_CLASS(craft_client_parent_class)->dispose(object);
}

static void
craft_client_finalize(
	GObject *object
){
	CraftClient *self = CRAFT_CLIENT(object);

	if (self->mods != NULL)
		craft_mod_host_unload(self->mods);
	g_clear_object(&self->mods);
	g_clear_object(&self->config);
	g_clear_object(&self->cancellable);
	g_clear_object(&self->lighting);
	g_clear_object(&self->world);
	g_clear_object(&self->materials);
	g_clear_pointer(&self->container_kind, g_free);
	g_clear_pointer(&self->container_props, g_variant_unref);
	g_clear_object(&self->combat);
	craft_client_claims_free(self);
	g_clear_pointer(&self->plan, g_array_unref);
	craft_client_research_free(self);
	craft_client_recipes_shutdown(self);
	g_clear_pointer(&self->pending_book_item, g_free);
	g_clear_pointer(&self->pending_book_query, g_free);
	g_clear_pointer(&self->pending_track, g_strfreev);
	g_clear_object(&self->items);
	g_clear_pointer(&self->entities, g_hash_table_unref);
	g_clear_pointer(&self->machines, g_hash_table_unref);
	g_clear_pointer(&self->machine_kinds, g_array_unref);
	if (self->decode_pool != NULL)
		g_thread_pool_free(g_steal_pointer(&self->decode_pool), TRUE, TRUE);
	if (self->decoded != NULL)
	{
		CraftDecodedChunk *d;

		while ((d = g_async_queue_try_pop(self->decoded)) != NULL)
			decoded_chunk_free(d);
		g_clear_pointer(&self->decoded, g_async_queue_unref);
	}
	g_clear_pointer(&self->decoding, g_hash_table_unref);
	g_clear_pointer(&self->held_changes, g_hash_table_unref);
	g_clear_pointer(&self->parts, craft_parts_free);
	g_clear_object(&self->registry);
	g_clear_pointer(&self->players, g_hash_table_unref);
	g_clear_pointer(&self->rejoin, g_free);
	g_clear_pointer(&self->chat, g_ptr_array_unref);
	g_clear_pointer(&self->pending_commands, g_ptr_array_unref);
	if (self->chat_input != NULL)
		g_string_free(self->chat_input, TRUE);
	g_free(self->status);
	g_free(self->tip_more);
	g_free(self->died_of);
	g_clear_pointer(&self->usable, g_hash_table_unref);
	g_clear_pointer(&self->used_on, g_hash_table_unref);
	g_free(self->address);
	g_clear_object(&self->keyring);
	g_clear_pointer(&self->auth_nonce, g_bytes_unref);
	g_free(self->auth_context);
	g_free(self->shot_path);
	g_free(self->photo_script);
	craft_client_cutscene_free(self);
	g_free(self->mesh_signature);
	g_free(self->shadow_signature);
	g_free(self->pending_world);
	g_clear_pointer(&self->pending_level, craft_level_info_free);
	g_clear_pointer(&self->menu, craft_client_menu_free);
	g_clear_pointer(&self->world_mode, g_free);
	g_clear_pointer(&self->world_mode_label, g_free);
	g_clear_pointer(&self->grid_case, g_array_unref);
	g_clear_pointer(&self->body_marks, g_array_unref);
	g_clear_object(&self->gear_table);
	G_OBJECT_CLASS(craft_client_parent_class)->finalize(object);
}

enum
{
	SIGNAL_DRAW_HUD,
	N_CLIENT_SIGNALS
};

static guint client_signals[N_CLIENT_SIGNALS];

static void
craft_client_class_init(
	CraftClientClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = craft_client_dispose;
	G_OBJECT_CLASS(klass)->finalize = craft_client_finalize;

	/**
	 * CraftClient::draw-hud:
	 * @self: the client
	 * @width: the window's width in pixels
	 * @height: its height
	 * @scale: the GUI scale
	 *
	 * Emitted on the main thread while the HUD is drawn, after the game's
	 * own HUD: client mods draw here with raylib.
	 */
	client_signals[SIGNAL_DRAW_HUD] =
		g_signal_new("draw-hud", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 3, G_TYPE_INT, G_TYPE_INT, G_TYPE_INT);
}

/*
 * craft_client_emit_draw_hud:
 *
 * Lets client mods draw over the HUD.
 */
void
craft_client_emit_draw_hud(
	CraftClient *self,
	gint         scale
){
	g_signal_emit(self, client_signals[SIGNAL_DRAW_HUD], 0, self->width, self->height, scale);
}

/*
 * load_mods:
 *
 * The client side of every enabled mod (HUD mods, and `both` mods a server
 * may require).
 */
/**
 * craft_client_new_server_mods: (skip)
 * @self: a client running its own world
 *
 * Returns: (transfer full): the mods in `server.mods.paths`, found and not
 *   started: a single-player world may use some the client does not
 */
CraftModHost *
craft_client_new_server_mods(
	CraftClient *self
){
	g_auto(GStrv) configured = craft_config_get_string_list(self->config, "server.mods.paths");
	g_auto(GStrv) paths = craft_mod_dup_search_paths((const gchar * const *)configured);
	CraftModHost *host = craft_mod_host_new(CRAFT_MOD_SIDE_CLIENT, G_OBJECT(self), g_get_user_cache_dir());

	craft_mod_host_discover(host, (const gchar * const *)paths, NULL);
	return host;
}

/* what one's own server announced, without the mods that are data only:
 * the client has nothing of them to run */
static GVariant *
without_data_mods(
	CraftClient *self,
	GVariant    *mods
){
	g_autoptr(CraftModHost) host = craft_client_new_server_mods(self);
	GVariantBuilder b;
	GVariantIter iter;
	const gchar *id;
	const gchar *version;

	g_variant_builder_init(&b, G_VARIANT_TYPE("a(ss)"));
	g_variant_iter_init(&iter, mods);
	while (g_variant_iter_next(&iter, "(&s&s)", &id, &version))
	{
		CraftMod *mod = craft_mod_host_find(host, id);

		if (mod == NULL || craft_mod_has_code(mod))
			g_variant_builder_add(&b, "(ss)", id, version);
	}
	return g_variant_ref_sink(g_variant_builder_end(&b));
}

static void
load_mods(
	CraftClient *self
){
	g_auto(GStrv) paths = NULL;
	g_auto(GStrv) configured = NULL;
	g_auto(GStrv) disabled = NULL;
	g_autofree gchar *cache = g_build_filename(g_get_user_cache_dir(), "librecraft", "mods", NULL);

	if (!craft_config_get_boolean(self->config, "client.mods.enabled"))
		return;
	configured = craft_config_get_string_list(self->config, "client.mods.paths");
	paths = craft_mod_dup_search_paths((const gchar * const *)configured);
	disabled = craft_config_get_string_list(self->config, "client.mods.disabled");
	self->mods = craft_mod_host_new(CRAFT_MOD_SIDE_CLIENT, G_OBJECT(self), cache);
	craft_mod_host_load(self->mods, (const gchar * const *)paths, (const gchar * const *)disabled, NULL);
}

static void
craft_client_init(
	CraftClient *self
){
	self->cancellable = g_cancellable_new();
	self->players = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, remote_player_free);
	self->entities = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, craft_client_entity_free);
	self->health = 20.0;
	self->food = 20.0;
	self->air = 1.0;
	self->grid_size = 2;
	self->chat = g_ptr_array_new_with_free_func(chat_line_free);
	self->pending_commands = g_ptr_array_new_with_free_func(g_free);
	self->chat_input = g_string_new(NULL);
	craft_client_recipes_init(self);
	self->min_y = -256;
	self->max_y = 511;
	self->state = CRAFT_CLIENT_CONNECTING;
	self->status = g_strdup("Starting...");
	self->menu = craft_client_menu_new();
}

/**
 * craft_client_new:
 * @config: the client configuration (referenced)
 *
 * Returns: (transfer full): a client; connect it, then craft_client_run()
 */
CraftClient *
craft_client_new(
	CraftConfig *config
){
	CraftClient *self;

	g_return_val_if_fail(CRAFT_IS_CONFIG(config), NULL);

	self = g_object_new(CRAFT_TYPE_CLIENT, NULL);
	self->config = g_object_ref(config);
	self->registry = craft_blocks_load(NULL, NULL);
	if (self->registry != NULL)
		self->parts = craft_parts_new(self->registry);
	if (self->registry == NULL)
		self->registry = lrg_voxel_block_registry_new();
	self->world = lrg_voxel_world_new();
	lrg_voxel_world_set_registry(self->world, self->registry);
	craft_client_machines_init(self);
	self->prof_log = g_getenv("LIBRECRAFT_PROFILE") != NULL;
	/* a quarter of the cores (at least one) decode chunk bytes */
	self->decoded = g_async_queue_new();
	self->decoding = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	self->held_changes = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, (GDestroyNotify)g_array_unref);
	self->decode_pool = g_thread_pool_new(decode_worker, NULL, (gint)MAX(g_get_num_processors() / 4, 1u), FALSE, NULL);
	self->lighting = lrg_voxel_lighting_new(self->world);
	/* flood-fill light runs on a thread of its own (libregnum 0.22): each
	 * frame only copies back the light of relit chunks.  Without it the
	 * main thread lights, bounded per frame so a burst of chunks spreads
	 * over frames instead of stalling one. */
	lrg_voxel_lighting_set_budget(self->lighting,
	                              (guint)craft_config_get_int(config, "client.graphics.light_updates_per_frame"));
	lrg_voxel_lighting_set_threaded(self->lighting,
	                                craft_config_get_boolean(config, "client.graphics.lighting_thread"));
	{
		g_autoptr(GError) why = NULL;

		self->items = craft_item_registry_load(self->registry, NULL, &why);
		if (self->items == NULL)
			g_error("librecraft: the items do not load: %s", why->message);
	}
	craft_client_combat_load(self);
	/* (0.55) the grid inventory's sizes and containers, for its screen */
	self->grid_case = g_array_new(FALSE, TRUE, sizeof(CraftGridItem));
	self->body_marks = g_array_new(FALSE, TRUE, sizeof(gdouble));
	self->grid_open_case = -1;
	if (self->items != NULL)
		self->gear_table = craft_gear_table_load(NULL, self->items, NULL);
	if (self->compute_table == NULL)
	{
		g_autoptr(GError) why = NULL;

		self->compute_table = craft_compute_table_load(NULL, self->items, self->registry, &why);
		if (self->compute_table == NULL)
			g_message("librecraft: racks draw as boxes: %s", why->message);
	}
	craft_client_research_load(self);
	if (self->items != NULL)
		self->materials = craft_material_table_load(self->registry, self->items, NULL, NULL);
	if (self->items == NULL || self->materials == NULL)
		g_error("librecraft: the game data in %s does not load", craft_get_data_dir());
	craft_client_load_keys(self);
	load_mods(self);
	return self;
}

/* ── connecting ──────────────────────────────────────────────────────── */

static void
send_hello(
	CraftClient *self
){
	g_autofree gchar *name = craft_config_get_string(self->config, "client.player.name");

	/* a new connection: any earlier server's challenge is forgotten */
	g_clear_pointer(&self->auth_nonce, g_bytes_unref);
	g_clear_pointer(&self->auth_context, g_free);
	g_clear_object(&self->keyring);
	self->auth_next = 0;
	g_free(self->player_name);
	self->player_name = g_strdup(name);
	craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_HELLO, "(uss)", CRAFT_PROTOCOL_VERSION, name, CRAFT_VERSION_STRING));
	set_status(self, CRAFT_CLIENT_CONNECTING, "Joining the world...");
}

/**
 * craft_client_start_singleplayer:
 * @self: a new client
 * @world_name: the save to play (created when missing)
 * @error: return location for a #GError
 *
 * Starts the integrated server on its own threads with this client's
 * `server` settings and connects to it in-process.  With
 * client.integrated_server.open_to_lan it also listens on the network.
 *
 * Returns: %TRUE when the server started
 */
gboolean
craft_client_start_singleplayer(
	CraftClient     *self,
	const gchar  *world_name,
	GError      **error
){
	g_return_val_if_fail(CRAFT_IS_CLIENT(self), FALSE);
	g_return_val_if_fail(world_name != NULL, FALSE);

	return start_world(self, world_name, NULL, error);
}

/**
 * craft_client_saves_dir: (skip)
 * @self: the client
 *
 * Returns: (transfer full): where single-player worlds live
 */
gchar *
craft_client_saves_dir(
	CraftClient *self
){
	g_autofree gchar *saves = craft_config_get_string(self->config, "client.integrated_server.saves_directory");

	return craft_saves_resolve_dir(saves);
}

/*
 * start_world:
 *
 * Starts the integrated server on @folder (creating the world with
 * @new_level when the folder holds none) and joins it in-process.
 */
static gboolean
start_world(
	CraftClient          *self,
	const gchar          *folder,
	const CraftLevelInfo *new_level,
	GError              **error
){
	g_autofree gchar *saves = craft_client_saves_dir(self);
	g_autofree gchar *dir = NULL;
	g_autofree gchar *player = craft_config_get_string(self->config, "client.player.name");
	CraftConnection *client_end = NULL;
	CraftConnection *server_end = NULL;

	if (strchr(folder, '/') != NULL || g_strcmp0(folder, "..") == 0 || g_strcmp0(folder, ".") == 0 || *folder == '\0')
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "\"%s\" is not a world name", folder);
		return FALSE;
	}
	if (self->integrated != NULL || self->conn != NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "already in a world");
		return FALSE;
	}
	dir = g_build_filename(saves, folder, NULL);
	self->integrated = craft_server_new(self->config, dir);
	craft_server_set_owner(self->integrated, player);
	craft_server_set_new_level(self->integrated, new_level);
	if (!craft_server_start(self->integrated,
	                     craft_config_get_boolean(self->config, "client.integrated_server.open_to_lan"), error))
	{
		g_clear_object(&self->integrated);
		return FALSE;
	}
	craft_local_connection_new_pair(&client_end, &server_end);
	craft_server_add_connection(self->integrated, server_end);
	g_object_unref(server_end);
	self->conn = client_end;
	send_hello(self);
	return TRUE;
}

static void
on_connected(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	CraftClient *self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GSocketConnection) sock = NULL;

	(void)source;
	sock = craft_server_address_connect_finish(result, &error);
	if (sock == NULL)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			g_autofree gchar *msg = g_strdup_printf("Could not connect to %s: %s", self->address, error->message);

			set_status(self, CRAFT_CLIENT_DISCONNECTED, msg);
		}
		g_object_unref(self);
		return;
	}
	self->conn = craft_socket_connection_new(G_IO_STREAM(sock), self->address, 256);
	send_hello(self);
	g_object_unref(self);
}

/* a WebSocket address connected (or failed) */
static void
on_websocket_connected(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	CraftClient *self = user_data;
	g_autoptr(GError) error = NULL;
	CraftConnection *conn;

	(void)source;
	conn = craft_websocket_connection_connect_finish(result, &error);
	if (conn == NULL)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			g_autofree gchar *msg = g_strdup_printf("Could not connect to %s: %s", self->address, error->message);

			set_status(self, CRAFT_CLIENT_DISCONNECTED, msg);
		}
		g_object_unref(self);
		return;
	}
	/* cancelled while the handshake finished: the menu moved on */
	if (g_cancellable_is_cancelled(self->cancellable) || self->state != CRAFT_CLIENT_CONNECTING)
	{
		craft_connection_close(conn, "cancelled");
		g_object_unref(conn);
		g_object_unref(self);
		return;
	}
	self->conn = conn;
	send_hello(self);
	g_object_unref(self);
}

/**
 * craft_client_connect:
 * @self: a new client
 * @address: `host`, `host:port`, `[ipv6]:port`, or a `ws://` / `wss://`
 *   URL (a server's web listener, usually behind an HTTPS proxy)
 *
 * Connects in the background (the window shows progress): the SRV record
 * `_librecraft._tcp.<host>` is used when no port is given.  A WebSocket
 * URL is connected to as written (no SRV).
 */
void
craft_client_connect(
	CraftClient    *self,
	const gchar *address
){
	g_autofree gchar *msg = NULL;

	g_return_if_fail(CRAFT_IS_CLIENT(self));
	g_return_if_fail(address != NULL);

	g_free(self->address);
	self->address = g_strdup(address);
	msg = g_strdup_printf("Connecting to %s...", address);
	set_status(self, CRAFT_CLIENT_CONNECTING, msg);
	craft_config_set_string(self->config, "client.multiplayer.last_server", address, NULL);
	if (craft_websocket_address_is_url(address))
	{
		craft_websocket_connection_connect_async(address,
		                                         (guint)craft_config_get_int(self->config,
		                                                                     "client.multiplayer.connect_timeout"),
		                                         256, self->cancellable, on_websocket_connected, g_object_ref(self));
		return;
	}
	craft_server_address_connect_async(address, craft_config_get_boolean(self->config, "client.multiplayer.resolve_srv"),
	                                (guint)craft_config_get_int(self->config, "client.multiplayer.connect_timeout"),
	                                self->cancellable, on_connected, g_object_ref(self));
}

/* ── sessions: from the menu into a world and back ─────────────────── */

/*
 * reset_session:
 *
 * Ends the connection (and the integrated server, which saves the world:
 * this blocks) and forgets everything the server told us, so the next
 * world starts clean in the same window.  Chunks are removed through the
 * world, whose signals drop their meshes and light; decodes still on the
 * pool land later and are dropped (their serials are gone).
 */
static void
reset_session(
	CraftClient *self
){
	CraftDecodedChunk *d;

	/* (0.88) the camera and the picture being traced are of that world, and
	 * so is a cutscene (0.89) */
	craft_client_cutscene_reset(self);
	craft_client_photo_leave(self, NULL);
	craft_client_trace_cancel(self);
	/* the recipe book's index and goals belong to the world being left
	 * (the goals were saved as they changed) */
	craft_client_recipes_free(self);
	g_cancellable_cancel(self->cancellable);
	g_clear_object(&self->cancellable);
	self->cancellable = g_cancellable_new();
	if (self->conn != NULL && !craft_connection_is_closed(self->conn))
		craft_connection_close(self->conn, "quit");
	g_clear_object(&self->conn);
	if (self->integrated != NULL)
		craft_server_stop(self->integrated, "the host left");
	g_clear_object(&self->integrated);
	g_clear_pointer(&self->address, g_free);

	/* the world as the server described it */
	g_hash_table_remove_all(self->decoding);
	g_hash_table_remove_all(self->held_changes);
	while ((d = g_async_queue_try_pop(self->decoded)) != NULL)
		decoded_chunk_free(d);
	g_hash_table_remove_all(self->machines);
	lrg_voxel_world_clear(self->world);
	g_hash_table_remove_all(self->players);
	g_hash_table_remove_all(self->entities);
	craft_client_rv_reset(self);
	craft_client_quests_reset(self);
	craft_client_guide_reset(self);
	craft_client_board_reset(self);
	g_clear_pointer(&self->board_said, g_free);
	craft_client_party_reset(self);
	craft_client_splash_reset(self);
	craft_client_gore_reset(self);
	craft_client_weather_reset(self);
	craft_client_vehicles_reset(self);
	craft_client_trains_reset(self);
	craft_client_wires_reset(self);
	craft_client_monitors_reset(self);
	craft_client_racks_reset(self);
	self->dimension_shown = -1;
	self->sky_palette = -1;
	self->air_level = 0.0;
	self->rad_rate = 0.0;
	self->rad_dose = 0.0;
	self->rad_geiger = FALSE;
	self->o2_shown = FALSE;
	self->smog_shown = 0.0f;
	g_ptr_array_set_size(self->chat, 0);
	g_ptr_array_set_size(self->pending_commands, 0);
	self->min_y = -256;
	self->max_y = 511;
	self->border = 0;
	self->world_time = 0;

	/* the local player */
	self->player_id = 0;
	self->mode = CRAFT_GAME_MODE_SURVIVAL;
	memset(self->pos, 0, sizeof self->pos);
	memset(self->vel, 0, sizeof self->vel);
	self->yaw = 0.0;
	self->pitch = 0.0;
	self->on_ground = FALSE;
	self->flying = FALSE;
	self->selected = 0;
	memset(self->inv, 0, sizeof self->inv);
	memset(self->jammed, 0, sizeof self->jammed);
	memset(self->grid, 0, sizeof self->grid);
	memset(&self->cursor, 0, sizeof self->cursor);
	memset(&self->output, 0, sizeof self->output);
	memset(self->container, 0, sizeof self->container);
	self->container_size = 0;
	g_clear_pointer(&self->container_kind, g_free);
	g_clear_pointer(&self->container_props, g_variant_unref);
	self->grid_size = 2;
	self->health = 20.0;
	self->food = 20.0;
	self->air = 1.0;
	self->dead = FALSE;
	self->shake = 0.0;
	self->digging = FALSE;
	self->has_target = FALSE;
	self->inventory_open = FALSE;
	self->chat_open = FALSE;
	self->paused = FALSE;
	self->frames_playing = 0;
}

/**
 * craft_client_show_menu:
 * @self: a client
 *
 * Opens on the title menu instead of a world (the game started with no
 * --world or --connect).
 */
void
craft_client_show_menu(
	CraftClient *self
){
	g_return_if_fail(CRAFT_IS_CLIENT(self));

	set_status(self, CRAFT_CLIENT_MENU, "");
	craft_client_menu_open(self, CRAFT_MENU_TITLE);
}

/**
 * craft_client_open_menu:
 * @self: a client showing the menu
 * @screen: title, worlds, new-world, multiplayer, direct-connect,
 *   settings, keys, mods or install-mod
 *
 * Shows one screen of the menu (for --menu screenshots).
 *
 * Returns: %FALSE when @screen is not one of those
 */
gboolean
craft_client_open_menu(
	CraftClient *self,
	const gchar *screen
){
	static const struct { const gchar *name; CraftMenuScreen screen; } screens[] = {
		{ "title", CRAFT_MENU_TITLE }, { "worlds", CRAFT_MENU_WORLDS }, { "new-world", CRAFT_MENU_NEW_WORLD },
		{ "multiplayer", CRAFT_MENU_SERVERS }, { "direct-connect", CRAFT_MENU_DIRECT_CONNECT },
		{ "settings", CRAFT_MENU_SETTINGS }, { "keys", CRAFT_MENU_KEYS }, { "mods", CRAFT_MENU_MODS },
		{ "install-mod", CRAFT_MENU_INSTALL_MOD }
	};
	guint i;

	g_return_val_if_fail(CRAFT_IS_CLIENT(self), FALSE);

	for (i = 0; i < G_N_ELEMENTS(screens); i++)
	{
		if (g_strcmp0(screens[i].name, screen) == 0)
		{
			set_status(self, CRAFT_CLIENT_MENU, "");
			if (screens[i].screen != CRAFT_MENU_TITLE)
				craft_client_menu_open(self, CRAFT_MENU_TITLE);
			craft_client_menu_open(self, screens[i].screen);
			return TRUE;
		}
	}
	return FALSE;
}

/**
 * craft_client_request_world: (skip)
 * @self: the client, in the menu
 * @folder: the world's folder in the saves directory
 * @new_level: (nullable): how to make it when it does not exist yet
 *
 * Shows "Loading world..." and starts the world once that frame is on
 * screen (opening a world blocks while it is upgraded and its spawn is
 * found).
 */
void
craft_client_request_world(
	CraftClient          *self,
	const gchar          *folder,
	const CraftLevelInfo *new_level
){
	g_free(self->pending_world);
	self->pending_world = g_strdup(folder);
	g_clear_pointer(&self->pending_level, craft_level_info_free);
	if (new_level != NULL)
		self->pending_level = craft_level_info_copy(new_level);
	set_status(self, CRAFT_CLIENT_CONNECTING, new_level != NULL ? "Creating the world..." : "Loading the world...");
}

/**
 * craft_client_request_leave: (skip)
 * @self: the client
 *
 * Shows "Saving..." and goes back to the title menu once that frame is
 * on screen: the integrated server saves the world while we wait.
 */
void
craft_client_request_leave(
	CraftClient *self
){
	set_status(self, CRAFT_CLIENT_LEAVING, self->integrated != NULL ? "Saving the world..." : "Disconnecting...");
}

/**
 * craft_client_request_rejoin: (skip)
 * @self: the client
 *
 * Leaves, and joins the server it was on again (0.97).
 */
void
craft_client_request_rejoin(
	CraftClient *self
){
	g_free(self->rejoin);
	self->rejoin = g_strdup(self->address);
	craft_client_request_leave(self);
}

/*
 * run_pending:
 *
 * After a frame was presented: the blocking work its status screen
 * announced.
 */
static void
run_pending(
	CraftClient *self
){
	if (self->state == CRAFT_CLIENT_LEAVING)
	{
		g_clear_pointer(&self->pending_world, g_free);
		g_clear_pointer(&self->pending_level, craft_level_info_free);
		reset_session(self);
		set_status(self, CRAFT_CLIENT_MENU, "");
		craft_client_menu_open(self, CRAFT_MENU_TITLE);
		if (self->rejoin != NULL)
		{
			g_autofree gchar *to = g_steal_pointer(&self->rejoin);

			craft_client_connect(self, to);
		}
		return;
	}
	if (self->pending_world != NULL)
	{
		g_autofree gchar *folder = g_steal_pointer(&self->pending_world);
		g_autoptr(GError) error = NULL;

		reset_session(self);
		if (!start_world(self, folder, self->pending_level, &error))
		{
			g_autofree gchar *msg = g_strdup_printf("The world did not open: %s", error->message);

			set_status(self, CRAFT_CLIENT_DISCONNECTED, msg);
		}
		g_clear_pointer(&self->pending_level, craft_level_info_free);
	}
}

/**
 * craft_client_queue_command:
 * @self: a client
 * @line: a chat line or `/command`, sent once the world is joined
 */
void
craft_client_queue_command(
	CraftClient    *self,
	const gchar *line
){
	g_return_if_fail(CRAFT_IS_CLIENT(self));
	g_ptr_array_add(self->pending_commands, g_strdup(line));
}

/**
 * craft_client_set_screenshot:
 * @self: a client
 * @path: (nullable): a PNG to write, then quit
 * @settle_frames: frames to play first (the world streams in meanwhile)
 *
 * For documentation and progress screenshots.
 */
void
craft_client_set_screenshot(
	CraftClient    *self,
	const gchar *path,
	guint        settle_frames
){
	g_return_if_fail(CRAFT_IS_CLIENT(self));
	g_free(self->shot_path);
	self->shot_path = g_strdup(path);
	self->shot_settle = settle_frames;
}

/**
 * craft_client_set_screenshot_sequence:
 * @self: a client
 * @count: frames to write (1: just the one)
 * @step: frames between them
 *
 * With craft_client_set_screenshot(): writes @count frames, @step frames
 * apart, as PATH-000.png, PATH-001.png, ... (for animations), then quits.
 */
void
craft_client_set_screenshot_sequence(
	CraftClient *self,
	guint        count,
	guint        step
){
	g_return_if_fail(CRAFT_IS_CLIENT(self));
	self->shot_count = count;
	self->shot_step = MAX(step, 1u);
	self->shot_index = 0;
}

/**
 * craft_client_set_view:
 * @self: a client
 * @yaw: degrees, 0 looks toward -Z
 * @pitch: degrees, up positive
 *
 * Fixes the view direction (the mouse no longer turns it): for scripted
 * screenshots.
 */
void
craft_client_set_view(
	CraftClient *self,
	gdouble   yaw,
	gdouble   pitch
){
	g_return_if_fail(CRAFT_IS_CLIENT(self));
	self->yaw = yaw;
	self->pitch = CLAMP(pitch, -89.9, 89.9);
	self->view_forced = TRUE;
}

/**
 * craft_client_set_wetness:
 * @self: a client
 * @wetness: how wet the ground in the open is, 0 .. 1
 * @puddles: how full its puddles are, 0 .. 1
 *
 * Fixes how wet the ground looks, whatever the weather: for scripted
 * screenshots, which would have to wait minutes for a puddle.  Shows only
 * where client.graphics.quality is not off.
 */
void
craft_client_set_wetness(
	CraftClient *self,
	gdouble   wetness,
	gdouble   puddles
){
	g_return_if_fail(CRAFT_IS_CLIENT(self));
	self->wet_forced[0] = (gfloat)CLAMP(wetness, 0.0, 1.0);
	self->wet_forced[1] = (gfloat)CLAMP(puddles, 0.0, 1.0);
	self->wet_is_forced = TRUE;
}

/**
 * craft_client_set_drive:
 * @self: a client
 * @throttle: -1 .. 1, held while driving
 * @steer: -1 .. 1
 *
 * Holds the throttle and steering of whatever the player drives (for
 * screenshots of vehicles on the move, 0.60).
 */
void
craft_client_set_drive(
	CraftClient *self,
	gdouble      throttle,
	gdouble      steer
){
	g_return_if_fail(CRAFT_IS_CLIENT(self));
	self->drive_forced = TRUE;
	self->drive_throttle = CLAMP(throttle, -1.0, 1.0);
	self->drive_steer = CLAMP(steer, -1.0, 1.0);
}

/**
 * craft_client_set_drive_lift:
 * @self: a client
 * @lift: -1 .. 1, an aircraft's climb held with --drive (0.63)
 */
void
craft_client_set_drive_lift(
	CraftClient *self,
	gdouble      lift
){
	g_return_if_fail(CRAFT_IS_CLIENT(self));
	self->drive_lift = CLAMP(lift, -1.0, 1.0);
}

/**
 * craft_client_set_photo:
 * @self: a client
 * @script: (nullable): what is done in it, as `/photo` takes it: words with
 *   commas between them, e.g. "at=0 70 12,look=180 -10,lens=1.4,focus=6"
 *
 * Opens photo mode once the world is joined and the queued commands are
 * done, and sets its camera (scripted screenshots use it, 0.88).
 * docs/gameplay/photo-mode.org lists the words.
 */
void
craft_client_set_photo(
	CraftClient *self,
	const gchar *script
){
	g_return_if_fail(CRAFT_IS_CLIENT(self));
	g_free(self->photo_script);
	self->photo_script = g_strdup(script);
}

/*
 * craft_client_computer_input:
 *
 * Sends what was typed this frame to the open computer: characters,
 * named keys, Ctrl+V as a paste, Ctrl+T (terminate) and Ctrl+R (reboot).
 */
void
craft_client_computer_input(
	CraftClient *self
){
	static const struct { gint key; const gchar *name; } keys[] = {
		{ KEY_ENTER, "enter" }, { KEY_KP_ENTER, "enter" }, { KEY_BACKSPACE, "backspace" }, { KEY_TAB, "tab" },
		{ KEY_UP, "up" }, { KEY_DOWN, "down" }, { KEY_LEFT, "left" }, { KEY_RIGHT, "right" },
		{ KEY_HOME, "home" }, { KEY_END, "end" }, { KEY_DELETE, "delete" }
	};
	gboolean ctrl = IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL);
	const gchar *layout = NULL;
	gint c;
	guint i;

	/* (0.70) the on-screen keyboard opens with a computer; at a robot's
	 * panel, which has buttons and slots too, only when asked for */
	if (self->container_props != NULL)
		g_variant_lookup(self->container_props, "layout", "&s", &layout);
	craft_ui_text(NULL, g_strcmp0(layout, "robot") != 0);
	if (ctrl)
	{
		if (IsKeyPressed(KEY_T))
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_COMPUTER_INPUT, "(ss)", "terminate", ""));
		if (IsKeyPressed(KEY_R))
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_COMPUTER_INPUT, "(ss)", "reboot", ""));
		if (IsKeyPressed(KEY_V))
		{
			const gchar *clip = GetClipboardText();

			if (clip != NULL && g_utf8_validate(clip, -1, NULL))
			{
				g_autofree gchar *cut = g_utf8_substring(clip, 0, MIN(g_utf8_strlen(clip, -1), 4096));

				craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_COMPUTER_INPUT, "(ss)", "paste", cut));
			}
		}
		while (craft_ui_char() > 0)
			;
		return;
	}
	while ((c = craft_ui_char()) > 0)
	{
		gchar buf[8];
		gint n = g_unichar_to_utf8((gunichar)c, buf);

		buf[n] = '\0';
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_COMPUTER_INPUT, "(ss)", "char", buf));
	}
	for (i = 0; i < G_N_ELEMENTS(keys); i++)
		if (craft_ui_key_pressed(keys[i].key) || IsKeyPressedRepeat(keys[i].key))
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_COMPUTER_INPUT, "(ss)", "key", keys[i].name));
}

/**
 * craft_client_set_pad_script:
 * @self: a client not yet running
 * @script: (nullable): buttons to press, e.g. "down*2,a,wait,b"
 *
 * Plays with a pretend gamepad that presses @script's buttons once the
 * menu or the world has settled (scripted screenshots and tests): a, b,
 * x, y, up, down, left, right, lb, rb, lt, rt, view, menu, ls, rs, wait, each
 * with an optional *TIMES, and the sticks ls-left, ls-right, ls-up,
 * ls-down, rs-up, rs-down with *FRAMES.
 */
void
craft_client_set_pad_script(
	CraftClient *self,
	const gchar *script
){
	g_return_if_fail(CRAFT_IS_CLIENT(self));
	g_free(self->pad_script);
	self->pad_script = g_strdup(script);
}

/**
 * craft_client_set_audio_enabled:
 * @self: a client not yet running
 * @enabled: %FALSE to play silently
 *
 * With audio disabled the client opens no audio device at all (tests and
 * scripted screenshots: the private Xvfb display does not keep sound off
 * the speakers).  The client.audio settings are not touched, so nothing
 * of it is saved.
 */
void
craft_client_set_audio_enabled(
	CraftClient *self,
	gboolean     enabled
){
	g_return_if_fail(CRAFT_IS_CLIENT(self));
	self->no_audio = !enabled;
}

/**
 * craft_client_set_debug_visible:
 * @self: a client
 * @visible: show the F3 debug overlay
 *
 * Shows or hides the debug overlay, as F3 does (scripted screenshots use
 * it to show the renderer's triangle count).
 */
void
craft_client_set_debug_visible(
	CraftClient *self,
	gboolean     visible
){
	g_return_if_fail(CRAFT_IS_CLIENT(self));
	self->debug = visible ? TRUE : FALSE;
}

/*
 * craft_client_world_paused:
 *
 * Whether the world itself is paused, not just the menu open: only a
 * single-player world, and only once its server has stopped ticking (it
 * does not while a second player is online).
 */
gboolean
craft_client_world_paused(
	CraftClient *self
){
	return self->integrated != NULL && self->state == CRAFT_CLIENT_PLAYING &&
	       craft_server_is_paused(self->integrated);
}

/**
 * craft_client_set_paused:
 * @self: a client
 * @paused: show the pause menu
 *
 * Opens the pause menu once a world is joined, as Escape does (for
 * screenshots of it).
 */
void
craft_client_set_paused(
	CraftClient *self,
	gboolean     paused
){
	g_return_if_fail(CRAFT_IS_CLIENT(self));
	self->paused = paused ? TRUE : FALSE;
	if (self->paused)
		craft_client_menu_open(self, CRAFT_MENU_PAUSE);
}

/**
 * craft_client_set_inventory_open:
 * @self: a client
 * @open: show the inventory screen
 *
 * Opens or closes the inventory screen (scripted screenshots use it).
 */
void
craft_client_set_inventory_open(
	CraftClient *self,
	gboolean     open
){
	g_return_if_fail(CRAFT_IS_CLIENT(self));
	if (self->inventory_open && !open)
	{
		g_clear_pointer(&self->container_kind, g_free);
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));
	}
	self->inventory_open = open;
}

/**
 * craft_client_set_research_open:
 * @self: a client
 * @open: show the tech tree
 *
 * Opens or closes the tech tree screen (scripted screenshots use it, 0.44).
 */
void
craft_client_set_research_open(
	CraftClient *self,
	gboolean     open
){
	g_return_if_fail(CRAFT_IS_CLIENT(self));
	self->research_open = open ? TRUE : FALSE;
}

/**
 * craft_client_show_recipes:
 * @self: a client
 * @item: (nullable): an item for the recipe book to open on
 * @query: (nullable): text for its search box
 * @track: (nullable) (array zero-terminated=1): items to track (one each)
 *
 * Opens the recipe book once the server's recipes arrive (scripted
 * screenshots use it, 0.45).  With only @track the book stays shut and
 * the tracker's sidebar shows them.
 */
void
craft_client_show_recipes(
	CraftClient         *self,
	const gchar         *item,
	const gchar         *query,
	const gchar * const *track
){
	g_return_if_fail(CRAFT_IS_CLIENT(self));
	g_free(self->pending_book_item);
	self->pending_book_item = g_strdup(item);
	g_free(self->pending_book_query);
	self->pending_book_query = g_strdup(query);
	g_strfreev(self->pending_track);
	self->pending_track = g_strdupv((gchar **)track);
}

/* ── packets from the server ─────────────────────────────────────────── */

static void
handle_welcome(
	CraftClient *self,
	GVariant *body
){
	g_autofree const gchar **names = NULL;
	g_autofree gchar *mode = NULL;
	g_autofree gchar *motd = NULL;
	g_autoptr(GError) error = NULL;
	gboolean crispy = FALSE;

	g_variant_lookup(body, "player-id", "u", &self->player_id);
	g_variant_lookup(body, "min-y", "i", &self->min_y);
	g_variant_lookup(body, "max-y", "i", &self->max_y);
	g_variant_lookup(body, "border", "i", &self->border);
	g_variant_lookup(body, "spawn", "(ddd)", &self->pos[0], &self->pos[1], &self->pos[2]);
	g_variant_lookup(body, "gamemode", "s", &mode);
	g_variant_lookup(body, "motd", "s", &motd);
	g_variant_lookup(body, "crispy-computers", "b", &crispy);
	if (mode != NULL)
		craft_game_mode_from_string(mode, &self->mode);
	/* (0.97) which blocks answer to the use key, and what is used on them */
	g_clear_pointer(&self->usable, g_hash_table_unref);
	g_clear_pointer(&self->used_on, g_hash_table_unref);
	{
		g_autoptr(GVariant) usable = g_variant_lookup_value(body, "usable", G_VARIANT_TYPE("aq"));
		g_autoptr(GVariant) used_on = g_variant_lookup_value(body, "used-on", G_VARIANT_TYPE("a(qaq)"));

		if (usable != NULL && used_on != NULL)
		{
			GVariantIter iter;
			GVariant *on;
			guint16 id;

			self->usable = g_hash_table_new(NULL, NULL);
			g_variant_iter_init(&iter, usable);
			while (g_variant_iter_next(&iter, "q", &id))
				g_hash_table_add(self->usable, GUINT_TO_POINTER((guint)id));
			self->used_on = g_hash_table_new_full(NULL, NULL, NULL, (GDestroyNotify)g_variant_unref);
			g_variant_iter_init(&iter, used_on);
			while (g_variant_iter_next(&iter, "(q@aq)", &id, &on))
				g_hash_table_replace(self->used_on, GUINT_TO_POINTER((guint)id), on);
		}
	}
	/* (0.54) the world mode; NEEDS turns its bars on */
	g_clear_pointer(&self->world_mode, g_free);
	g_clear_pointer(&self->world_mode_label, g_free);
	g_variant_lookup(body, "world-mode", "s", &self->world_mode);
	g_variant_lookup(body, "world-mode-label", "s", &self->world_mode_label);
	/* (0.55) GRID_STATE says when the player carries the grid inventory */
	craft_client_grid_reset(self);
	self->needs_flags = 0;
	self->thirst = 20.0;
	self->body_temp = CRAFT_NEEDS_BODY_NORMAL;

	/* same block ids on both sides, or nothing would look right */
	if (!g_variant_lookup(body, "blocks", "^a&s", &names) ||
	    !craft_blocks_check_names(self->registry, (const gchar * const *)names, &error))
	{
		g_autofree gchar *msg = g_strdup_printf("Incompatible server: %s",
		                                        error != NULL ? error->message : "no block list");

		craft_connection_close(self->conn, "incompatible blocks");
		set_status(self, CRAFT_CLIENT_DISCONNECTED, msg);
		return;
	}
	{
		g_autofree const gchar **items = NULL;
		g_auto(GStrv) ours = craft_item_registry_get_names(self->items);
		guint n;

		if (!g_variant_lookup(body, "items", "^a&s", &items) ||
		    g_strv_length((gchar **)items) != g_strv_length(ours))
		{
			craft_connection_close(self->conn, "incompatible items");
			set_status(self, CRAFT_CLIENT_DISCONNECTED, "Incompatible server: its items differ from this game's");
			return;
		}
		for (n = 0; items[n] != NULL; n++)
		{
			if (g_strcmp0(items[n], ours[n]) != 0)
			{
				g_autofree gchar *msg = g_strdup_printf("Incompatible server: item %u is \"%s\" there, \"%s\" here",
				                                        n + 1, items[n], ours[n]);

				craft_connection_close(self->conn, "incompatible items");
				set_status(self, CRAFT_CLIENT_DISCONNECTED, msg);
				return;
			}
		}
	}
	/* a server may require the same `both` mods the client has */
	{
		g_autoptr(GVariant) mods = g_variant_lookup_value(body, "mods", G_VARIANT_TYPE("a(ss)"));
		gboolean required = FALSE;

		g_variant_lookup(body, "mods-required", "b", &required);
		if (mods != NULL && required)
		{
			g_autoptr(CraftModHost) none = NULL;
			g_autofree gchar *problem = NULL;

			if (self->mods == NULL)
				none = craft_mod_host_new(CRAFT_MOD_SIDE_CLIENT, G_OBJECT(self), g_get_user_cache_dir());
			if (self->integrated != NULL)
			{
				GVariant *less = without_data_mods(self, mods);

				g_variant_unref(mods);
				mods = less;
			}
			problem = craft_mod_host_check_shared(self->mods != NULL ? self->mods : none, mods);
			if (problem != NULL)
			{
				g_autofree gchar *msg = g_strdup_printf("This server needs the same mods: %s", problem);

				craft_connection_close(self->conn, "mods differ");
				set_status(self, CRAFT_CLIENT_DISCONNECTED, msg);
				return;
			}
		}
	}
	/* the cars of its trains, some from mods (0.81) */
	{
		g_autoptr(GVariant) stock = g_variant_lookup_value(body, "mod-stock", G_VARIANT_TYPE("a(ss)"));
		g_autofree gchar *problem = craft_client_trains_set_mods(self, stock);

		if (problem != NULL)
		{
			g_autofree gchar *msg = g_strdup_printf("Cannot join this server: %s", problem);

			craft_connection_close(self->conn, "mods differ");
			set_status(self, CRAFT_CLIENT_DISCONNECTED, msg);
			return;
		}
	}
	/* a server running native-code computers needs the player's consent */
	if (crispy && self->integrated == NULL &&
	    !craft_config_get_boolean(self->config, "client.computers.allow_joining_crispy_servers"))
	{
		craft_connection_close(self->conn, "declined crispy computers");
		set_status(self, CRAFT_CLIENT_DISCONNECTED,
		           "This server runs crispy (native C) computers. Set client.computers."
		           "allow_joining_crispy_servers: true to join it.");
		return;
	}

	/* in: the view distances let the server send only what this client
	 * draws (after the welcome since protocol 7: before it, the server
	 * may still be checking keys) */
	craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_VIEW_DISTANCE, "(uu)",
	                                                (guint)craft_config_get_int(self->config, "client.graphics.view_distance"),
	                                                (guint)craft_config_get_int(self->config,
	                                                                            "client.graphics.vertical_view_distance")));
	set_status(self, CRAFT_CLIENT_PLAYING, "");
	/* (0.89) before any --exec line can bring one about */
	craft_client_cutscene_configure(self);
	if (motd != NULL && self->integrated == NULL)
		craft_client_add_chat(self, motd);
	flush_pending_commands(self);
}

/*
 * flush_pending_commands:
 *
 * Sends the queued --exec lines in order.  A line `/sleep SECONDS` (0.46)
 * is the client's own: it holds the rest back that long (seconds of
 * playing), so a scripted run can let the world move between commands;
 * `/respawn` (0.55) presses the death screen's button.
 */
static void
flush_pending_commands(
	CraftClient *self
){
	guint sent = 0;

	if (GetTime() < self->pending_resume)
		return;
	while (sent < self->pending_commands->len)
	{
		const gchar *line = g_ptr_array_index(self->pending_commands, sent);

		/* (0.88) a /photo waits until the picture before it is taken */
		if (g_str_has_prefix(line, "/photo") && craft_client_photo_taking(self))
			break;
		sent++;
		if (g_str_has_prefix(line, "/sleep "))
		{
			self->pending_resume = GetTime() + CLAMP(g_ascii_strtod(line + 7, NULL), 0.0, 600.0);
			break;
		}
		/* (0.55) /respawn: the death screen's button, for scripted runs */
		if (g_strcmp0(line, "/respawn") == 0)
		{
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
			continue;
		}
		/* (0.88) /photo WORDS: photo mode, for scripted runs */
		if (g_strcmp0(line, "/photo") == 0 || g_str_has_prefix(line, "/photo "))
		{
			craft_client_photo_run(self, line + strlen("/photo"));
			continue;
		}
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	}
	g_ptr_array_remove_range(self->pending_commands, 0, sent);
}

/*
 * offer_next_key:
 *
 * The server wants a key: sign its challenge with the next key of the
 * keyring and send it.  Out of keys, give up with a message saying how
 * to get in (no keys at all: how to make one).
 */
static void
offer_next_key(
	CraftClient *self
){
	g_autofree gchar *name = craft_config_get_string(self->config, "client.player.name");
	g_autoptr(GBytes) message = NULL;
	g_autoptr(GBytes) signature = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *fp = NULL;
	g_autofree gchar *status = NULL;
	g_autofree gchar *host = NULL;
	LrgAuthKey *key;
	guint n;

	if (self->keyring == NULL)
	{
		self->keyring = craft_auth_load_keyring(self->config, &error);
		if (self->keyring == NULL)
		{
			g_message("keys: %s", error->message);
			self->keyring = lrg_auth_keyring_new();
		}
	}
	n = lrg_auth_keyring_get_n_keys(self->keyring);
	key = lrg_auth_keyring_get_key(self->keyring, self->auth_next);
	if (key == NULL)
	{
		g_autofree gchar *dir = craft_auth_get_keys_directory(self->config);
		g_autofree gchar *msg = NULL;

		if (n == 0)
			msg = g_strdup_printf("This server wants a key and you have none. Make one with "
			                      "`librecraft --generate-key`, then send the server's operator the line "
			                      "in %s/%s.pub.", dir, CRAFT_AUTH_DEFAULT_KEY);
		else
			msg = g_strdup_printf("This server accepts none of your %u key%s (in %s). Send its operator "
			                      "your public key (`librecraft --list-keys` prints them).", n, n == 1 ? "" : "s", dir);
		craft_connection_close(self->conn, "no key accepted");
		set_status(self, CRAFT_CLIENT_DISCONNECTED, msg);
		return;
	}
	self->auth_next++;
	message = lrg_auth_build_message(self->auth_context, self->auth_nonce, name);
	host = craft_auth_host_of_address(self->address);
	signature = lrg_auth_key_sign(key, message, &error);
	if (signature == NULL)
	{
		g_message("keys: cannot sign with %s: %s", lrg_auth_keyring_get_key_name(self->keyring, self->auth_next - 1),
		          error->message);
		offer_next_key(self);
		return;
	}
	line = lrg_auth_key_get_public_line(key);
	fp = lrg_auth_key_get_fingerprint(key);
	craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_AUTH_KEY, "(s@ayss)", line,
	                                                g_variant_new_from_bytes(G_VARIANT_TYPE_BYTESTRING, signature, TRUE),
	                                                fp, host));
	status = g_strdup_printf("Proving who you are (key %u of %u)...", self->auth_next, n);
	set_status(self, CRAFT_CLIENT_CONNECTING, status);
}

static void
handle_auth_challenge(
	CraftClient *self,
	GVariant    *body
){
	g_autoptr(GVariant) nonce = NULL;
	const gchar *context = NULL;

	g_variant_get(body, "(@ay&s)", &nonce, &context);
	/*
	 * Fix: CWE-345 / CWE-863 (signing what a server chooses): only a join in
	 * progress is answered, and only for the context this game uses.  A server
	 * that named another context (or challenged a client already playing) could
	 * collect a signature valid wherever that context is accepted.
	 */
	if (self->state != CRAFT_CLIENT_CONNECTING || g_strcmp0(context, CRAFT_AUTH_CONTEXT) != 0)
	{
		/* the context is the server's text: not logged (CWE-117) */
		g_message("keys: ignoring a challenge that is not for joining");
		return;
	}
	g_clear_pointer(&self->auth_nonce, g_bytes_unref);
	g_free(self->auth_context);
	self->auth_nonce = g_variant_get_data_as_bytes(nonce);
	/* signed for the server the player dialed, not anything the server
	 * says: a server passing another's challenge on gets a signature that
	 * other server refuses */
	{
		g_autofree gchar *host = craft_auth_host_of_address(self->address);

		self->auth_context = craft_auth_context_for_host(host);
	}
	self->auth_next = 0;
	offer_next_key(self);
}

static void
handle_chunk(
	CraftClient *self,
	GVariant *body
){
	g_autoptr(GVariant) blob = NULL;
	CraftDecodedChunk *d = g_new0(CraftDecodedChunk, 1);
	CraftChunkPos p;
	gint64 *k = g_new(gint64, 1);

	g_variant_get(body, "(iii@ay)", &d->c[0], &d->c[1], &d->c[2], &blob);
	p.x = d->c[0];
	p.y = d->c[1];
	p.z = d->c[2];
	d->key = craft_chunk_pos_key(&p);
	d->bytes = g_variant_get_data_as_bytes(blob);
	if (++self->decode_serial == 0)
		self->decode_serial = 1;
	d->serial = self->decode_serial;
	d->results = g_async_queue_ref(self->decoded);
	*k = d->key;
	g_hash_table_replace(self->decoding, k, GUINT_TO_POINTER(d->serial));
	g_thread_pool_push(self->decode_pool, d, NULL);
}

/*
 * insert_decoded:
 *
 * Inserts the decoded chunks that are still wanted (at most @max): the
 * world (lighting and meshing follow from its signals), the machine
 * table, then the block changes held for it.
 */
static void
insert_decoded(
	CraftClient *self,
	guint        max
){
	CraftDecodedChunk *d;
	guint n = 0;

	while (n < max && (d = g_async_queue_try_pop(self->decoded)) != NULL)
	{
		gpointer serial = g_hash_table_lookup(self->decoding, &d->key);

		if (serial == NULL || GPOINTER_TO_UINT(serial) != d->serial)
		{
			decoded_chunk_free(d);
			continue;
		}
		g_hash_table_remove(self->decoding, &d->key);
		if (d->chunk == NULL)
			g_warning("bad chunk %d,%d,%d from the server: %s", d->c[0], d->c[1], d->c[2], d->error);
		else
		{
			gint64 t0 = g_get_monotonic_time();
			GArray *held;

			lrg_voxel_world_insert_chunk(self->world, d->c[0], d->c[1], d->c[2], d->chunk);
			self->prof_insert += (gdouble)(g_get_monotonic_time() - t0);
			craft_client_machines_chunk_added(self, d->c[0], d->c[1], d->c[2]);
			held = g_hash_table_lookup(self->held_changes, &d->key);
			if (held != NULL)
			{
				guint i;

				for (i = 0; i < held->len; i++)
				{
					CraftHeldChange *h = &g_array_index(held, CraftHeldChange, i);

					if (h->fluid)
						lrg_voxel_world_set_fluid(self->world, h->x, h->y, h->z, h->id, h->state);
					else
						craft_client_set_block(self, h->x, h->y, h->z, h->id, h->state);
				}
				g_hash_table_remove(self->held_changes, &d->key);
			}
			n++;
		}
		decoded_chunk_free(d);
	}
}

static void
handle_player_add(
	CraftClient *self,
	GVariant *body
){
	CraftRemotePlayer *p = g_new0(CraftRemotePlayer, 1);

	gdouble seat = 0.0;

	g_variant_get(body, "(usdddddbd)", &p->id, &p->name, &p->pos[0], &p->pos[1], &p->pos[2], &p->yaw, &p->pitch, &p->seated, &seat);
	memcpy(p->body.pos, p->pos, sizeof p->pos);
	memcpy(p->body.prev, p->pos, sizeof p->pos);
	p->body.yaw = p->seated ? seat : p->yaw;
	g_hash_table_replace(self->players, GUINT_TO_POINTER(p->id), p);
}

/*
 * receive_block:
 *
 * A block change from the server (BLOCK_CHANGE, or one of BLOCK_STATES).
 * The state picks the block's variant (a lit furnace) or a fluid's level;
 * the machine table and the break/place sound follow.  A chunk still
 * being decoded gets it right after it is inserted.
 */
static void
receive_block(
	CraftClient *self,
	gint         x,
	gint         y,
	gint         z,
	guint16      id,
	guint16      state
){
	CraftChunkPos c;
	gint64 key;

	craft_chunk_pos_from_block(x, y, z, &c);
	key = craft_chunk_pos_key(&c);
	if (g_hash_table_contains(self->decoding, &key))
	{
		GArray *held = g_hash_table_lookup(self->held_changes, &key);
		CraftHeldChange h = { x, y, z, id, state, FALSE };

		if (held == NULL)
		{
			held = g_array_new(FALSE, FALSE, sizeof(CraftHeldChange));
			g_hash_table_insert(self->held_changes, g_memdup2(&key, sizeof key), held);
		}
		g_array_append_val(held, h);
	}
	else if (lrg_voxel_world_has_chunk(self->world, c.x, c.y, c.z))
		craft_client_set_block(self, x, y, z, id, state);
}

/* receive_fluid: a waterlogged cell's fluid, held like a block change while
 * its chunk is still being decoded */
static void
receive_fluid(
	CraftClient *self,
	gint         x,
	gint         y,
	gint         z,
	guint16      id,
	guint16      state
){
	CraftChunkPos c;
	gint64 key;

	if (id != LRG_VOXEL_AIR && !lrg_voxel_block_registry_is_fluid(self->registry, id))
		return;   /* a server may only put fluids beside blocks */
	craft_chunk_pos_from_block(x, y, z, &c);
	key = craft_chunk_pos_key(&c);
	if (g_hash_table_contains(self->decoding, &key))
	{
		GArray *held = g_hash_table_lookup(self->held_changes, &key);
		CraftHeldChange h = { x, y, z, id, state, TRUE };

		if (held == NULL)
		{
			held = g_array_new(FALSE, FALSE, sizeof(CraftHeldChange));
			g_hash_table_insert(self->held_changes, g_memdup2(&key, sizeof key), held);
		}
		g_array_append_val(held, h);
	}
	else if (lrg_voxel_world_has_chunk(self->world, c.x, c.y, c.z))
		lrg_voxel_world_set_fluid(self->world, x, y, z, id, state);
}

/*
 * pump_packets:
 *
 * Applies what the server sent since the last frame.  Chunk packets are
 * capped per frame; the rest wait in the connection's queue.
 */
static void
pump_packets(
	CraftClient *self
){
	guint n;

	if (self->conn == NULL)
		return;
	/* chunks decoded since the last frame first, so their held changes
	 * apply before newer packets */
	insert_decoded(self, CHUNKS_PER_FRAME);
	for (n = 0; n < PACKETS_PER_FRAME; n++)
	{
		g_autoptr(CraftPacket) p = craft_connection_receive(self->conn, 0);
		GVariant *body;

		if (p == NULL)
			break;
		body = craft_packet_get_body(p);
		switch (craft_packet_get_packet_type(p))
		{
		case CRAFT_PACKET_WELCOME:
			handle_welcome(self, body);
			/* (who left aboard a train is put back into it within seconds, and it
			 * may still be rolling, 0.121) */
			self->going_in = g_get_monotonic_time() + 12 * G_USEC_PER_SEC;
			break;
		case CRAFT_PACKET_AUTH_CHALLENGE:
			handle_auth_challenge(self, body);
			break;
		case CRAFT_PACKET_AUTH_REFUSED:
			/* that key was not it: the next one */
			if (self->auth_nonce != NULL && self->state == CRAFT_CLIENT_CONNECTING)
				offer_next_key(self);
			break;
		case CRAFT_PACKET_CHUNK:
			handle_chunk(self, body);
			break;
		case CRAFT_PACKET_CHUNK_UNLOAD:
			{
				gint x, y, z;

				g_variant_get(body, "(iii)", &x, &y, &z);
				/* a decode still on its way is dropped when it lands */
				{
					CraftChunkPos p = { x, y, z };
					gint64 key = craft_chunk_pos_key(&p);

					g_hash_table_remove(self->decoding, &key);
					g_hash_table_remove(self->held_changes, &key);
				}
				craft_client_machines_chunk_removed(self, x, y, z);
				lrg_voxel_world_remove_chunk(self->world, x, y, z);
				break;
			}
		case CRAFT_PACKET_BLOCK_CHANGE:
			{
				gint x, y, z;
				guint16 id;
				guint16 state;

				g_variant_get(body, "(iiiqq)", &x, &y, &z, &id, &state);
				receive_block(self, x, y, z, id, state);
				break;
			}
		case CRAFT_PACKET_BLOCK_STATES:
			{
				g_autoptr(GVariant) list = g_variant_get_child_value(body, 0);
				GVariantIter iter;
				gint x, y, z;
				guint16 id;
				guint16 state;

				/* a tick of flowing fluid: many cells at once */
				g_variant_iter_init(&iter, list);
				while (g_variant_iter_next(&iter, "(iiiqq)", &x, &y, &z, &id, &state))
					receive_block(self, x, y, z, id, state);
				break;
			}
		case CRAFT_PACKET_CELL_FLUIDS:
			{
				/* fluid beside box blocks (0.35.1): the block stays */
				g_autoptr(GVariant) list = g_variant_get_child_value(body, 0);
				GVariantIter iter;
				gint x, y, z;
				guint16 id;
				guint16 state;

				g_variant_iter_init(&iter, list);
				while (g_variant_iter_next(&iter, "(iiiqq)", &x, &y, &z, &id, &state))
					receive_fluid(self, x, y, z, id, state);
				break;
			}
		case CRAFT_PACKET_WIRES:
			craft_client_wires_packet(self, body);
			break;
		case CRAFT_PACKET_GRID_STATE:
			/* the grid inventory (0.55) */
			craft_client_grid_packet(self, body);
			break;
		case CRAFT_PACKET_BODIES:
			craft_client_bodies_packet(self, body);
			break;
		case CRAFT_PACKET_GUIDE:
			craft_client_guide_packet(self, body);
			break;
		case CRAFT_PACKET_MENU:
			craft_client_choices_packet(self, body);
			break;
		case CRAFT_PACKET_BOARD:
			craft_client_board_packet(self, body);
			break;
		case CRAFT_PACKET_PARTY:
			/* (0.72) who plays with them, and their markers */
			craft_client_party_packet(self, body);
			break;
		case CRAFT_PACKET_QUESTS:
			/* contracts (0.64) */
			craft_client_quests_packet(self, body);
			break;
		case CRAFT_PACKET_NEEDS:
			/* thirst and warmth (0.54) */
			g_variant_get(body, "(ddddu)", &self->thirst, &self->body_temp, &self->wetness, &self->feels, &self->needs_flags);
			if (!isfinite(self->thirst) || !isfinite(self->body_temp) || !isfinite(self->wetness) || !isfinite(self->feels))
			{
				self->thirst = 20.0;
				self->body_temp = CRAFT_NEEDS_BODY_NORMAL;
				self->wetness = 0.0;
				self->feels = 18.0;
			}
			self->thirst = CLAMP(self->thirst, 0.0, 20.0);
			break;
		case CRAFT_PACKET_HORDE:
			{
				/* what follows the train one lives on (0.76) */
				guchar pursuit;
				guchar close;

				g_variant_get(body, "(yybu)", &pursuit, &close, &self->horde_here, &self->horde_left);
				self->horde_pursuit = pursuit;
				self->horde_close = MIN(close, 100u);
				self->horde_at = g_get_monotonic_time();
				break;
			}
		case CRAFT_PACKET_OXYGEN:
			/* the Moon (0.52): air and suit; off it, the gauge goes */
			g_variant_get(body, "(ubbyb)", &self->o2_left, &self->o2_air, &self->o2_suit, &self->o2_room, &self->o2_leak);
			self->o2_room = MIN(self->o2_room, 100u);
			self->o2_left = MIN(self->o2_left, 3600u);
			self->o2_shown = craft_dimension_airless(craft_dimension_at(self->pos[0], self->pos[2]));
			break;
		case CRAFT_PACKET_SHIP:
			craft_client_ship_state(self, body);
			break;
		case CRAFT_PACKET_GASES:
			g_variant_get(body, "(dddbd)", &self->room_fumes, &self->room_oxygen, &self->room_gas, &self->room_meter, &self->room_bad);
			if (!isfinite(self->room_fumes) || !isfinite(self->room_oxygen) || !isfinite(self->room_gas) || !isfinite(self->room_bad))
			{
				self->room_fumes = self->room_gas = self->room_bad = 0.0;
				self->room_oxygen = 21.0;
			}
			break;
		case CRAFT_PACKET_HEARING:
		{
			gdouble ringing;

			g_variant_get(body, "(d)", &ringing);
			craft_client_ears_state(self, ringing);
			break;
		}
		case CRAFT_PACKET_JAM:
		{
			guint slot;
			guint16 item;

			g_variant_get(body, "(uq)", &slot, &item);
			if (slot < G_N_ELEMENTS(self->jammed))
				self->jammed[slot] = item;
			break;
		}
		case CRAFT_PACKET_RADIATION:
			g_variant_get(body, "(ddb)", &self->rad_rate, &self->rad_dose, &self->rad_geiger);
			if (!isfinite(self->rad_rate) || !isfinite(self->rad_dose))
				self->rad_rate = self->rad_dose = 0.0;
			break;
		case CRAFT_PACKET_RAILWAY:
		case CRAFT_PACKET_RAIL_SIGNALS:
		case CRAFT_PACKET_TRAINS:
		case CRAFT_PACKET_TRAIN_RIDE:
		case CRAFT_PACKET_TRAIN_STATE:
			/* railways (0.48) */
			craft_client_trains_packet(self, craft_packet_get_packet_type(p), body);
			break;
		case CRAFT_PACKET_RACK:
			craft_client_racks_packet(self, body);
			break;
		case CRAFT_PACKET_BUILD_PLAN:
			craft_client_plan_packet(self, body);
			break;
		case CRAFT_PACKET_CUTSCENE:
			craft_client_cutscene_packet(self, body);
			break;
		case CRAFT_PACKET_MONITOR:
			craft_client_monitors_packet(self, body);
			break;
		case CRAFT_PACKET_RESEARCH:
			craft_client_research_packet(self, body);
			break;
		case CRAFT_PACKET_POLLUTION:
			g_variant_get(body, "(dddd)", &self->air_level, &self->air_haze, &self->air_acid, &self->air_bad);
			break;
		case CRAFT_PACKET_RECIPES:
			craft_client_recipes_packet(self, body);
			break;
		case CRAFT_PACKET_CLAIMS:
			craft_client_claims_packet(self, body);
			break;
		case CRAFT_PACKET_SOUND:
			{
				const gchar *name;
				gdouble at[3];
				gdouble pitch;

				g_variant_get(body, "(&sdddd)", &name, &at[0], &at[1], &at[2], &pitch);
				craft_client_audio_play_named(self, name, at, pitch);
				break;
			}
		case CRAFT_PACKET_TELEPORT:
			{
				gdouble t[5];
				guint a;
				gboolean sane = TRUE;

				/* a server may only put us somewhere real: finite, inside
				 * the 30-million-block world limit, and an angle */
				g_variant_get(body, "(ddddd)", &t[0], &t[1], &t[2], &t[3], &t[4]);
				for (a = 0; a < 5; a++)
					sane = sane && isfinite(t[a]) && fabs(t[a]) <= 3.0e7;
				if (!sane)
				{
					g_warning("ignoring a teleport to an impossible place");
					break;
				}
				memcpy(self->pos, t, sizeof(self->pos));
				/* (0.121) into the car behind a cab: where that is drawn now, which
				 * at full speed is blocks from where the server had it */
				if (self->going_in != 0 && g_get_monotonic_time() - self->going_in < 3 * G_USEC_PER_SEC &&
				    craft_client_rv_settle(self, t, self->pos))
					self->going_in = 0;
				/* --view is for pictures: it holds wherever one is put */
				if (!self->view_forced)
				{
					self->yaw = t[3];
					self->pitch = t[4];
					/* one who never looked anywhere is new here */
					self->look_about = (t[3] == 0.0 && t[4] == 0.0) ? 0.4 : 0.0;
				}
				self->vel[0] = self->vel[1] = self->vel[2] = 0.0;
				break;
			}
		case CRAFT_PACKET_PLAYER_ADD:
			handle_player_add(self, body);
			break;
		case CRAFT_PACKET_PLAYER_MOVE:
			{
				guint id;
				CraftRemotePlayer *rp;
				gdouble x, y, z, yaw, pitch, seat;
				gboolean seated;

				g_variant_get(body, "(udddddbd)", &id, &x, &y, &z, &yaw, &pitch, &seated, &seat);
				rp = g_hash_table_lookup(self->players, GUINT_TO_POINTER(id));
				if (rp != NULL)
				{
					rp->pos[0] = x;
					rp->pos[1] = y;
					rp->pos[2] = z;
					rp->yaw = yaw;
					rp->pitch = pitch;
					rp->seated = seated;
					/* (who sits looks about with the head, not the whole body) */
					craft_client_person_moved(&rp->body, rp->pos, seated ? seat : yaw);
				}
				break;
			}
		case CRAFT_PACKET_HELD:
			{
				guint id;
				guint16 hand;
				guint16 off;
				CraftRemotePlayer *rp;

				g_variant_get(body, "(uqq)", &id, &hand, &off);
				rp = g_hash_table_lookup(self->players, GUINT_TO_POINTER(id));
				if (rp != NULL)
				{
					rp->held[0] = hand;
					rp->held[1] = off;
				}
				break;
			}
		case CRAFT_PACKET_PLAYER_REMOVE:
			{
				guint id;

				g_variant_get(body, "(u)", &id);
				g_hash_table_remove(self->players, GUINT_TO_POINTER(id));
				break;
			}
		case CRAFT_PACKET_CHAT:
			{
				const gchar *text;

				g_variant_get(body, "(&s)", &text);
				craft_client_add_chat(self, text);
				if (self->board_open)
				{
					g_free(self->board_said);
					self->board_said = g_strdup(text);
				}
				break;
			}
		case CRAFT_PACKET_GAME_MODE:
			{
				const gchar *mode;

				g_variant_get(body, "(&s)", &mode);
				craft_game_mode_from_string(mode, &self->mode);
				self->flying = (self->mode == CRAFT_GAME_MODE_SPECTATOR);
				break;
			}
		case CRAFT_PACKET_TIME:
			g_variant_get(body, "(t)", &self->world_time);
			break;
		case CRAFT_PACKET_MOUNT:
		case CRAFT_PACKET_VEHICLE_STATE:
			craft_client_vehicles_packet(self, craft_packet_get_packet_type(p), body);
			break;
		case CRAFT_PACKET_WEATHER:
		case CRAFT_PACKET_LIGHTNING:
			craft_client_weather_packet(self, craft_packet_get_packet_type(p), body);
			break;
		case CRAFT_PACKET_INVENTORY:
			{
				g_autoptr(GVariant) inv = NULL;
				g_autoptr(GVariant) grid = NULL;
				g_autoptr(GVariant) armour = NULL;
				guint old_grid = self->grid_size;
				GVariantIter iter;
				guint i;

				g_variant_get(body, "(@a(qqqu)@a(qqqu)(qqqu)(qqqu)uu@a(qqqu))", &inv, &grid,
				              &self->cursor.item, &self->cursor.count, &self->cursor.damage, &self->cursor.data,
				              &self->output.item, &self->output.count, &self->output.damage, &self->output.data,
				              &self->selected, &self->grid_size, &armour);
				/* what the player wears (0.41) */
				memset(self->armour, 0, sizeof(self->armour));
				g_variant_iter_init(&iter, armour);
				for (i = 0; i < G_N_ELEMENTS(self->armour) &&
				     g_variant_iter_next(&iter, "(qqqu)", &self->armour[i].item, &self->armour[i].count,
				                         &self->armour[i].damage, &self->armour[i].data); i++)
					;
				memset(self->inv, 0, sizeof(self->inv));
				memset(self->jammed, 0, sizeof(self->jammed));
				memset(self->grid, 0, sizeof(self->grid));
				g_variant_iter_init(&iter, inv);
				for (i = 0; i < G_N_ELEMENTS(self->inv) && g_variant_iter_next(&iter, "(qqqu)", &self->inv[i].item, &self->inv[i].count,
				                                          &self->inv[i].damage, &self->inv[i].data); i++)
					;
				g_variant_iter_init(&iter, grid);
				for (i = 0; i < 9 && g_variant_iter_next(&iter, "(qqqu)", &self->grid[i].item, &self->grid[i].count,
				                                         &self->grid[i].damage, &self->grid[i].data); i++)
					;
				self->selected = MIN(self->selected, CRAFT_HOTBAR_SIZE - 1);
				craft_client_audio_inventory_changed(self);
				/* a crafting table opened */
				if (self->grid_size == 3 && old_grid != 3)
					self->inventory_open = TRUE;
				break;
			}
		case CRAFT_PACKET_HEALTH:
			{
				gdouble was = self->health;

				g_variant_get(body, "(ddbd)", &self->health, &self->food, &self->dead, &self->air);
				if (self->health < was)
					self->hurt_at = g_get_monotonic_time();
				/* (0.51) a hit shakes the pad, by how hard */
				if (self->health < was && craft_config_get_boolean(self->config, "client.controls.pad.rumble"))
					craft_pad_rumble(self->pad, MIN(1.0, (was - self->health) / 8.0), 0.4, 200);
				break;
			}
		case CRAFT_PACKET_ENTITY_ADD:
			{
				CraftClientEntity *e = g_new0(CraftClientEntity, 1);
				g_autoptr(GVariant) extra = NULL;

				g_variant_get(body, "(usdddd@a{sv})", &e->id, &e->kind, &e->pos[0], &e->pos[1], &e->pos[2],
				              &e->yaw, &extra);
				/* Fix: CWE-20 - no place that is no number: whatever looks for the nearest would trip over it */
				if (!isfinite(e->pos[0]) || !isfinite(e->pos[1]) || !isfinite(e->pos[2]) || !isfinite(e->yaw))
				{
					e->pos[0] = e->pos[1] = e->pos[2] = 0.0;
					e->yaw = 0.0;
				}
				memcpy(e->prev, e->pos, sizeof(e->pos));
				g_variant_lookup(extra, "item", "q", &e->item);
				g_variant_lookup(extra, "count", "q", &e->count);
				g_variant_lookup(extra, "vehicle", "s", &e->vehicle);
				craft_client_entity_apply_data(e, extra);
				/* 0.60: a camper's interior */
				craft_client_rv_data(self, e->id, extra);
				e->extra = g_variant_ref(extra);
				e->born = e->moved_at = g_get_monotonic_time();
				if (g_strcmp0(e->kind, "body") == 0)
					craft_client_gore_body(self, e);
				g_hash_table_replace(self->entities, GUINT_TO_POINTER(e->id), e);
				break;
			}
		case CRAFT_PACKET_ENTITY_DATA:
			{
				/* an entity we see changed its data (0.33): hitched, lights */
				guint id;
				g_autoptr(GVariant) extra = NULL;
				CraftClientEntity *e;

				g_variant_get(body, "(u@a{sv})", &id, &extra);
				e = g_hash_table_lookup(self->entities, GUINT_TO_POINTER(id));
				if (e != NULL)
				{
					craft_client_entity_apply_data(e, extra);
					craft_client_rv_data(self, id, extra);
					/* what it says of itself now (0.42: a baby grown, a leash) */
					g_clear_pointer(&e->extra, g_variant_unref);
					e->extra = g_variant_ref(extra);
				}
				break;
			}
		case CRAFT_PACKET_ENTITY_MOVE:
			{
				guint id;
				gdouble x, y, z, yaw;
				CraftClientEntity *e;

				g_variant_get(body, "(udddd)", &id, &x, &y, &z, &yaw);
				e = g_hash_table_lookup(self->entities, GUINT_TO_POINTER(id));
				if (e != NULL && isfinite(x) && isfinite(y) && isfinite(z) && isfinite(yaw))
				{
					memcpy(e->prev, e->pos, sizeof(e->pos));
					e->pos[0] = x;
					e->pos[1] = y;
					e->pos[2] = z;
					e->yaw = yaw;
					e->moved_at = g_get_monotonic_time();
					/* falling in, or a wake at the surface */
					craft_client_splash_entity(self, e);
				}
				break;
			}
		case CRAFT_PACKET_ENTITY_REMOVE:
			{
				guint id;

				g_variant_get(body, "(u)", &id);
				craft_client_rv_forget(self, id);
				/* an item vanishing at our feet is one we picked up */
				{
					CraftClientEntity *e = g_hash_table_lookup(self->entities, GUINT_TO_POINTER(id));

					if (e != NULL && e->item != 0)
					{
						gdouble dx = e->pos[0] - self->pos[0];
						gdouble dy = e->pos[1] - self->pos[1] - 0.8;
						gdouble dz = e->pos[2] - self->pos[2];

						if (dx * dx + dy * dy + dz * dz < 2.5 * 2.5)
							craft_client_audio_play(self, CRAFT_SOUND_PICKUP, NULL);
					}
					/* (0.127) the dead are seen to fall */
					if (craft_client_gore_gone(self, e))
						break;
				}
				g_hash_table_remove(self->entities, GUINT_TO_POINTER(id));
				break;
			}
		case CRAFT_PACKET_HIT:
			craft_client_gore_hit(self, body);
			break;
		case CRAFT_PACKET_EXPLOSION:
			{
				gdouble pos[3];
				gdouble power;

				g_variant_get(body, "(dddd)", &pos[0], &pos[1], &pos[2], &power);
				craft_client_audio_play(self, CRAFT_SOUND_EXPLOSION, pos);
				/* (0.51) an explosion near shakes the pad */
				if (craft_config_get_boolean(self->config, "client.controls.pad.rumble") && isfinite(power))
				{
					gdouble d = sqrt((pos[0] - self->pos[0]) * (pos[0] - self->pos[0]) + (pos[2] - self->pos[2]) * (pos[2] - self->pos[2]));

					if (d < power * 6.0)
						craft_pad_rumble(self->pad, 1.0 - d / (power * 6.0), 0.6, 450);
				}
				self->shake = 0.35;
				break;
			}
		case CRAFT_PACKET_CONTAINER:
			{
				const gchar *kind;
				g_autoptr(GVariant) slots = NULL;
				g_autoptr(GVariant) props = NULL;
				GVariantIter iter;
				guint16 item;
				guint16 count;
				guint16 damage;
				guint32 data;
				guint i = 0;

				g_variant_get(body, "(&s@a(qqqu)@a{sv})", &kind, &slots, &props);
				if (*kind == '\0')
				{
					/* the server closed it (the block went, or we walked off) */
					g_clear_pointer(&self->container_kind, g_free);
					self->inventory_open = FALSE;
					break;
				}
				/* a computer's screen opening chirps; a trader greets */
				if (g_strcmp0(kind, "computer") == 0 && g_strcmp0(self->container_kind, "computer") != 0)
					craft_client_audio_play(self, CRAFT_SOUND_COMPUTER_BEEP, NULL);
				if (!self->inventory_open || self->container_kind == NULL)
					self->container_page = 0;
				if (g_strcmp0(kind, self->container_kind) != 0)
					craft_client_audio_window_opened(self, kind);
				g_free(self->container_kind);
				self->container_kind = g_strdup(kind);
				memset(self->container, 0, sizeof(self->container));
				g_variant_iter_init(&iter, slots);
				while (i < G_N_ELEMENTS(self->container) && g_variant_iter_next(&iter, "(qqqu)", &item, &count, &damage, &data))
				{
					self->container[i].item = item;
					self->container[i].count = count;
					self->container[i].damage = damage;
					self->container[i].data = data;
					i++;
				}
				self->container_size = i;
				self->container_burn = 0.0;
				self->container_cook = 0.0;
				g_variant_lookup(props, "burn", "d", &self->container_burn);
				g_variant_lookup(props, "cook", "d", &self->container_cook);
				g_clear_pointer(&self->container_props, g_variant_unref);
				self->container_props = g_variant_ref(props);
				self->inventory_open = TRUE;
			}
			break;
		case CRAFT_PACKET_KEEPALIVE:
			craft_client_send(self, craft_packet_ref(p));
			break;
		case CRAFT_PACKET_DISCONNECT:
			{
				const gchar *reason;
				g_autofree gchar *msg = NULL;

				g_variant_get(body, "(&s)", &reason);
				/* (the screen's title says "Disconnected" already) */
				msg = g_strdup(reason);
				if (*msg != '\0')
					msg[0] = g_ascii_toupper(msg[0]);
				set_status(self, CRAFT_CLIENT_DISCONNECTED, msg);
				break;
			}
		default:
			break;
		}
	}
	if (craft_connection_is_closed(self->conn) && self->state != CRAFT_CLIENT_DISCONNECTED &&
	    craft_connection_receive(self->conn, 0) == NULL)
	{
		g_autofree gchar *msg = g_strdup_printf("Connection lost: %s",
		                                        craft_connection_get_close_reason(self->conn) != NULL
		                                        ? craft_connection_get_close_reason(self->conn) : "closed");

		set_status(self, CRAFT_CLIENT_DISCONNECTED, msg);
	}
}

/* ── drawing ─────────────────────────────────────────────────────────── */

/*
 * apply_sky:
 *
 * Sun, sky colours and ambient light for the time of day: a day is 24000
 * ticks starting at 06:00.  Returns the horizon colour for the clear.
 */
static GrlColor
apply_sky(
	CraftClient *self,
	gfloat   *out_day
){
	gfloat dust = 0.0f;
	gfloat fog;
	gfloat hours = (gfloat)craft_client_photo_hour(self, fmod(self->world_time / 1000.0 + 6.0, 24.0));
	GrlVector3 sun;
	GrlColor sun_color;
	GrlColor zenith;
	GrlColor horizon;
	GrlColor amb;
	gfloat day;

	craft_client_palette_sky(self);
	lrg_sky_dome_set_time_of_day(self->sky, hours);
	lrg_sky_dome_get_sun_direction(self->sky, &sun);
	lrg_sky_dome_get_sun_color(self->sky, &sun_color);
	lrg_sky_dome_get_zenith_color(self->sky, &zenith);
	lrg_sky_dome_get_horizon_color(self->sky, &horizon);
	day = CLAMP(sun.y * 4.0f + 0.2f, 0.0f, 1.0f);
	/* the palette (0.32): vivid is brighter and cooler, classic as before */
	craft_client_palette_ambient(self, &zenith, &horizon, day, &amb);
	/* clouds darken the sky, the ambient and the sun; lightning lights them */
	craft_client_weather_sky(self, &horizon, &amb, &day);
	/* the Deep (0.31): no sun and no sky; a haze and a light everywhere
	 * (lava and embers do the rest), coloured by the palette */
	if (craft_dimension_at(self->pos[0], self->pos[2]) == CRAFT_DIMENSION_DEEP)
	{
		GrlColor haze;

		craft_client_palette_deep(self, &haze, &horizon, &amb);
		lrg_sky_dome_set_zenith_color(self->sky, &haze);
		lrg_sky_dome_set_horizon_color(self->sky, &horizon);
		day = 0.0f;
	}
	/* the Moon (0.52) and the way to Mars (0.79): no air, so a black sky by
	 * day and night, the sun hard and white, and the ground lit flat grey
	 * where it is not */
	if (craft_dimension_at(self->pos[0], self->pos[2]) == CRAFT_DIMENSION_MOON ||
	    craft_dimension_at(self->pos[0], self->pos[2]) == CRAFT_DIMENSION_TRANSIT)
	{
		GrlColor black = { 4, 4, 8, 255 };
		GrlColor low = { 10, 10, 16, 255 };

		lrg_sky_dome_set_zenith_color(self->sky, &black);
		lrg_sky_dome_set_horizon_color(self->sky, &low);
		horizon = low;
		amb.r = amb.g = 96;
		amb.b = 104;
		day = MAX(day, 0.75f);
	}
	/* Mars (0.79): fine dust fills its thin air: butterscotch by day, and blue
	 * round a sun that is low, the wrong way about from the Earth */
	if (craft_dimension_at(self->pos[0], self->pos[2]) == CRAFT_DIMENSION_MARS)
	{
		gfloat low = CLAMP(1.0f - fabsf(sun.y) * 5.0f, 0.0f, 1.0f);
		gfloat d = CLAMP(day, 0.0f, 1.0f);
		GrlColor top;

		/* 0.80: the blue of a low sun does not fade with the daylight, which is
		 * nearly gone by then: it is mixed in until the sun is down */
		low *= CLAMP(d * 5.0f, 0.0f, 1.0f);
		top.r = (guint8)((6.0f + 150.0f * d) * (1.0f - low) + 44.0f * low);
		top.g = (guint8)((5.0f + 104.0f * d) * (1.0f - low) + 52.0f * low);
		top.b = (guint8)((9.0f + 66.0f * d) * (1.0f - low) + 78.0f * low);
		top.a = 255;
		horizon.r = (guint8)((14.0f + 206.0f * d) * (1.0f - low) + 112.0f * low);
		horizon.g = (guint8)((9.0f + 152.0f * d) * (1.0f - low) + 152.0f * low);
		horizon.b = (guint8)((9.0f + 102.0f * d) * (1.0f - low) + 196.0f * low);
		lrg_sky_dome_set_zenith_color(self->sky, &top);
		lrg_sky_dome_set_horizon_color(self->sky, &horizon);
		amb.r = (guint8)(34.0f + 86.0f * d);
		amb.g = (guint8)(28.0f + 66.0f * d);
		amb.b = (guint8)(30.0f + 50.0f * d);
		/* 0.80: a dust storm: one brown all round, and the ground lost in it
		 * a few dozen blocks away */
		dust = CLAMP(self->weather_shown / CRAFT_CLIENT_DUST_DARK, 0.0f, 1.0f);
		if (dust > 0.0f)
		{
			GrlColor brown = { (guint8)(22.0f + 150.0f * d), (guint8)(14.0f + 88.0f * d), (guint8)(9.0f + 44.0f * d), 255 };

			horizon.r = (guint8)(horizon.r + (brown.r - horizon.r) * dust);
			horizon.g = (guint8)(horizon.g + (brown.g - horizon.g) * dust);
			horizon.b = (guint8)(horizon.b + (brown.b - horizon.b) * dust);
			top.r = (guint8)(top.r + (brown.r - top.r) * dust);
			top.g = (guint8)(top.g + (brown.g - top.g) * dust);
			top.b = (guint8)(top.b + (brown.b - top.b) * dust);
			lrg_sky_dome_set_zenith_color(self->sky, &top);
			lrg_sky_dome_set_horizon_color(self->sky, &horizon);
		}
	}
	/* (indoors one sees across the room, whatever blows outside: the fog
	 * goes by distance) */
	fog = 0.045f * dust * dust;
	/* (0.97) the Deep: rock fades into the haze before the loaded world ends.
	 * It stood there cut off against a flat blue, like a sky with holes */
	if (craft_dimension_at(self->pos[0], self->pos[2]) == CRAFT_DIMENSION_DEEP)
		fog = 2.2f / (CRAFT_CHUNK_SIZE * (gfloat)CLAMP(craft_config_get_int(self->config, "client.graphics.view_distance"), 3, 12));
	lrg_light_set_set_fog(self->lights, LRG_FOG_TYPE_EXPONENTIAL, &horizon, fog, 0.0f, 0.0f);
	lrg_light_set_set_ambient(self->lights, &amb);
	if (day > 0.01f)
	{
		GrlVector3 dir = { -sun.x, -sun.y, -sun.z };
		GrlColor lit;

		lit.r = (guint8)(sun_color.r * day);
		lit.g = (guint8)(sun_color.g * day);
		lit.b = (guint8)(sun_color.b * day);
		lit.a = 255;
		lrg_light_set_set_directional(self->lights, &dir, &lit);
		craft_client_trace_set_light(self, &sun, &lit, &amb, &horizon, fog);
	}
	else
	{
		lrg_light_set_set_directional(self->lights, NULL, NULL);
		craft_client_trace_set_light(self, &sun, NULL, &amb, &horizon, fog);
	}
	*out_day = day;
	self->daylight = day;
	return horizon;
}

static void
draw_shadows(
	CraftClient     *self,
	const gfloat *eye,
	const gfloat *fwd
){
	gfloat up[3];
	gfloat fov;
	gfloat aspect;
	GrlShader *caster;
	guint n;
	guint p;

	craft_client_photo_lens(self, up, &fov, &aspect);
	n = lrg_shadow_renderer_update(self->shadows, self->lights, eye, fwd, up, fov, aspect, 0.1f);
	caster = lrg_shadow_renderer_get_caster_shader(self->shadows);
	if (n == 0 || caster == NULL)
		return;
	for (p = 0; p < n; p++)
	{
		if (!lrg_shadow_renderer_begin_pass(self->shadows, p))
			continue;
		lrg_voxel_renderer_draw_casters(self->renderer, caster);
		craft_client_draw_model_casters(self, caster);
		rlDrawRenderBatchActive();
		lrg_shadow_renderer_end_pass(self->shadows);
	}
}

static void draw_scene(CraftClient *self, gpointer data);

/* what draw_world() has worked out for draw_scene() */
typedef struct
{
	gfloat   eye[3];    /* render space */
	GrlColor horizon;
} Scene;

/*
 * draw_world:
 *
 * Everything that is worked out once a frame, then the scene: into the window
 * or the target of client.graphics.quality, or as often as photo mode wants
 * it (0.88: a picture larger than the window is the same frame once more).
 */
static void
draw_world(
	CraftClient *self
){
	Scene scene;
	gdouble eye[3];
	gdouble dir[3];
	gfloat feye[3];
	gfloat ffwd[3];
	gfloat day;
	gfloat up[3];
	gfloat fov;

	craft_client_eye(self, eye, dir);
	/*
	 * Camera-relative rendering: geometry is drawn relative to an origin
	 * at the eye's block, so floats stay exact a million blocks out.  The
	 * camera, the sky, shadows and everything drawn below are in that
	 * render space (world minus origin); lights keep world positions and
	 * the light set uploads them relative to the same origin.
	 */
	self->origin[0] = floor(eye[0]);
	self->origin[1] = floor(eye[1]);
	self->origin[2] = floor(eye[2]);
	feye[0] = (gfloat)(eye[0] - self->origin[0]);
	feye[1] = (gfloat)(eye[1] - self->origin[1]);
	feye[2] = (gfloat)(eye[2] - self->origin[2]);
	ffwd[0] = (gfloat)dir[0];
	ffwd[1] = (gfloat)dir[1];
	ffwd[2] = (gfloat)dir[2];
	lrg_camera3d_set_position_xyz(self->camera, feye[0], feye[1], feye[2]);
	lrg_camera3d_set_target_xyz(self->camera, feye[0] + ffwd[0], feye[1] + ffwd[1], feye[2] + ffwd[2]);
	/* a scope narrows the view (0.41); a camera rolls and has a lens (0.88) */
	craft_client_photo_lens(self, up, &fov, NULL);
	lrg_camera3d_set_up_xyz(self->camera, up[0], up[1], up[2]);
	lrg_camera3d_set_fovy(self->camera, (self->photo != NULL) ? fov : (gfloat)(fov / MAX(self->zoom, 1.0)));

	lrg_voxel_renderer_set_origin(self->renderer, self->origin[0], self->origin[1], self->origin[2]);
	/* flowing fluid's texture runs on a clock of its own: it stops while a
	 * single-player world is paused and stays frozen with the setting off */
	if (craft_config_get_boolean(self->config, "client.graphics.animated_fluids") && !craft_client_world_paused(self))
		self->fluid_clock += GetFrameTime();
	lrg_voxel_renderer_set_animation_time(self->renderer, self->fluid_clock);
	/* the Deep (0.31) has no sky light: a higher floor of baked light so its
	 * caverns read as glowing rock, not black; the two worlds are never in
	 * view together, so crossing over remeshes what is held */
	if ((gint)craft_dimension_at(eye[0], eye[2]) != self->dimension_shown)
	{
		self->dimension_shown = (gint)craft_dimension_at(eye[0], eye[2]);
		lrg_voxel_mesher_set_min_light(lrg_voxel_renderer_get_mesher(self->renderer),
		                               craft_client_palette_min_light(self, self->dimension_shown == CRAFT_DIMENSION_DEEP));
		lrg_voxel_renderer_remesh_all(self->renderer);
	}
	CRAFT_PROF_BEGIN(self, CRAFT_PROF_MESHING);
	lrg_voxel_renderer_update_d(self->renderer, eye[0], eye[1], eye[2]);
	CRAFT_PROF_END(self, CRAFT_PROF_MESHING);
	scene.horizon = apply_sky(self, &day);
	/* spray and rings move with the frame (and hold still while paused) */
	craft_client_splash_frame(self, eye, day);
	craft_client_gore_frame(self, GetFrameTime());
	if (!craft_client_world_paused(self))
		craft_client_hands_update(self, GetFrameTime());
	craft_client_weather_frame(self, eye, day);
	craft_client_smog_frame(self, GetFrameTime());
	craft_client_radiation_frame(self, GetFrameTime());
	lrg_voxel_lighting_sync_light_set(self->lighting, self->lights, eye[0], eye[1], eye[2], 12, 1.6f);
	/* beams (0.33): light towers, floodlights and work lights as spot lights */
	craft_client_floodlights_frame(self, eye);
	lrg_light_set_set_origin(self->lights, self->origin[0], self->origin[1], self->origin[2]);

	/* what is drawn as a model this frame, said once for all passes.  Whoever
	 * draws with craft_client_models_add() is called from here */
	craft_client_models_begin(self);
	craft_client_machines_gather(self);
	craft_client_rv_gather(self);

	if (self->shadows != NULL && day > 0.01f)
	{
		CRAFT_PROF_BEGIN(self, CRAFT_PROF_SHADOWS);
		draw_shadows(self, feye, ffwd);
		CRAFT_PROF_END(self, CRAFT_PROF_SHADOWS);
	}
	/* light selection is by world distance */
	lrg_light_set_apply(self->lights, (gfloat)eye[0], (gfloat)eye[1], (gfloat)eye[2]);
	/* monitor pictures go into their textures before the 3D pass (0.39), and
	 * before the world's target is bound: they leave the window bound */
	craft_client_monitors_update(self);
	/* from here to craft_client_picture_end() the world goes into the target
	 * of client.graphics.quality, or straight to the window with it off */
	memcpy(scene.eye, feye, sizeof scene.eye);
	if (self->photo != NULL)
	{
		craft_client_photo_draw(self, draw_scene, &scene);
		return;
	}
	craft_client_picture_begin(self, eye);
	draw_scene(self, &scene);
	craft_client_picture_end(self);
}

/* How rough the lit shader takes what it draws to be, until told again.  The
 * engine keeps a roughness for every kind of block, but the shader never
 * hears of it: blocks were drawn with what a
 * model without a material gets, half polished, and each torch laid a white
 * shine on dry ground.  Rain makes the ground smoother than this by itself,
 * and glass and water have a program of their own. */
static void
surface_roughness(
	CraftClient *self,
	gfloat       roughness
){
	gfloat pbr[4] = { LRG_LIGHT_SET_DEFAULT_METALLIC, 0.0f, 1.0f, 1.0f };

	if (self->model_shader == NULL)
		return;
	pbr[1] = roughness;
	SetShaderValue(*self->model_shader, GetShaderLocation(*self->model_shader, "pbrParams"), pbr, SHADER_UNIFORM_VEC4);
}

/*
 * draw_scene:
 *
 * The world into whatever target is bound, through self->camera.  Drawn again
 * in the same frame (self->drawn_before) nothing in it moves on.
 */
static void
draw_scene(
	CraftClient *self,
	gpointer     data
){
	const Scene *scene = data;
	gboolean indoors;
	GrlVector3 cam;
	GHashTableIter iter;
	gpointer v;

	ClearBackground((Color){ scene->horizon.r, scene->horizon.g, scene->horizon.b, 255 });
	lrg_camera_begin(LRG_CAMERA(self->camera));
	craft_client_photo_projection(self);
	cam.x = scene->eye[0];
	cam.y = scene->eye[1];
	cam.z = scene->eye[2];
	lrg_sky_dome_draw(self->sky, &cam);
	craft_client_picture_draw_sun(self, scene->eye);
	/* the Earth over the Moon (0.52) */
	craft_client_moon_draw_earth(self);
	craft_client_ship_draw_sky(self);
	CRAFT_PROF_BEGIN(self, CRAFT_PROF_WORLD);
	/* the blocks that are models go before the voxels: glass and water, which
	 * the renderer draws last, then tint what is behind them.  Not from inside
	 * a camper or a car: there the rain has to come first */
	indoors = craft_client_rv_indoors(self);
	self->model_shader = (lrg_light_set_get_shader(self->lights) != NULL)
	                     ? (Shader *)grl_shader_get_handle(lrg_light_set_get_shader(self->lights)) : NULL;
	if (!indoors)
		craft_client_models_draw(self);
	surface_roughness(self, BLOCK_ROUGHNESS);
	lrg_voxel_renderer_draw(self->renderer);
	/* (0.74) under a camper's or a car's roof the rain goes first, so that
	 * the walls cover it and it is only seen through the windows */
	if (indoors)
	{
		craft_client_weather_draw(self);
		rlDrawRenderBatchActive();
	}
	/* campers' interiors (0.60), with the world's material */
	craft_client_rv_draw(self, FALSE);
	craft_client_rv_draw(self, TRUE);
	/* (0.95) the player's hands, lit and drawn as the blocks are */
	craft_client_hands_draw(self);
	surface_roughness(self, LRG_LIGHT_SET_DEFAULT_ROUGHNESS);

	/* other players */
	g_hash_table_iter_init(&iter, self->players);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftRemotePlayer *p = v;
		gdouble at[3];

		craft_client_draw_person(self, &p->body, p->name, p->seated, at);
		if (!p->seated)
			craft_client_hands_draw_player(self, at, p->yaw, p->held);
	}
	/* (0.88) and the one whose camera it is */
	if (craft_client_photo_sees_player(self))
	{
		guint16 held[2];
		gdouble at[3];

		held[0] = self->inv[self->selected].item;
		held[1] = self->armour[CRAFT_ARMOUR_OFFHAND].item;
		if (!self->drawn_before && !self->shadow_pass)
			craft_client_person_moved(&self->own_body, self->pos, self->vehicle != 0 ? self->vstate.yaw : self->yaw);
		craft_client_draw_person(self, &self->own_body, craft_config_get_string(self->config, "client.player.name"),
		                         self->vehicle != 0 || self->train != 0, at);
		if (self->vehicle == 0 && self->train == 0)
			craft_client_hands_draw_player(self, at, self->yaw, held);
	}

	/* models draw lit (the light set's shader) in the colour pass */
	craft_client_draw_entities(self);
	craft_client_gore_draw(self);
	if (indoors)
		craft_client_models_draw(self);
	craft_client_racks_draw(self);
	/* trains (0.48) */
	craft_client_trains_draw(self);
	self->model_shader = NULL;
	/* railway track, overhead lines and signal lamps (0.48) */
	craft_client_trains_draw_track(self);
	/* overhead wires between utility poles (0.36) */
	craft_client_wires_draw(self);
	/* monitor walls' pictures (0.39) */
	craft_client_monitors_draw(self);
	/* where a server in hand would go (0.83) */
	craft_client_racks_draw_ghost(self);
	craft_client_plan_draw(self);
	/* claim borders with a stake in hand (0.43) */
	craft_client_claims_draw(self);
	/* spray and rings last: blended over the water, depth not written */
	craft_client_splash_draw(self);
	/* rain and snow over everything, then a bolt */
	if (!indoors)
		craft_client_weather_draw(self);
	CRAFT_PROF_END(self, CRAFT_PROF_WORLD);

	/* the block being dug darkens as it nears breaking */
	if (self->digging && self->dig_progress > 0.0)
	{
		Vector3 c = { (gfloat)(self->dig[0] + 0.5 - self->origin[0]), (gfloat)(self->dig[1] + 0.5 - self->origin[1]),
		              (gfloat)(self->dig[2] + 0.5 - self->origin[2]) };

		DrawCube(c, 1.01f, 1.01f, 1.01f, (Color){ 0, 0, 0, (guint8)(40 + 150 * MIN(self->dig_progress, 1.0)) });
	}

	/* the targeted block's outline: its boxes for a box-shaped block
	 * (0.33, libregnum's turned boxes), else the cell */
	if (self->has_target && !self->rv_has_target && self->state == CRAFT_CLIENT_PLAYING)
	{
		guint16 id = lrg_voxel_world_get_voxel(self->world, self->target.x, self->target.y, self->target.z);
		guint16 state = lrg_voxel_world_get_state(self->world, self->target.x, self->target.y, self->target.z);
		LrgVoxelBox boxes[LRG_VOXEL_BOX_MAX];
		guint n = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_boxes_of(self->registry, id, state, FALSE, boxes) : 0;
		guint i;

		if (n == 0)
		{
			Vector3 c = { (gfloat)(self->target.x + 0.5 - self->origin[0]), (gfloat)(self->target.y + 0.5 - self->origin[1]),
			              (gfloat)(self->target.z + 0.5 - self->origin[2]) };

			DrawCubeWires(c, 1.004f, 1.004f, 1.004f, (Color){ 20, 20, 20, 220 });
		}
		for (i = 0; i < n; i++)
		{
			const LrgVoxelBox *bx = &boxes[i];
			Vector3 c = { (gfloat)(self->target.x - self->origin[0]) + (bx->min[0] + bx->max[0]) * 0.5f,
			              (gfloat)(self->target.y - self->origin[1]) + (bx->min[1] + bx->max[1]) * 0.5f,
			              (gfloat)(self->target.z - self->origin[2]) + (bx->min[2] + bx->max[2]) * 0.5f };

			DrawCubeWires(c, bx->max[0] - bx->min[0] + 0.004f, bx->max[1] - bx->min[1] + 0.004f,
			              bx->max[2] - bx->min[2] + 0.004f, (Color){ 20, 20, 20, 220 });
		}
	}
	lrg_camera_end(LRG_CAMERA(self->camera));
}

/* ── the frame loop ──────────────────────────────────────────────────── */

/* whether a menu or a window is open: a gamepad works that, not the player */
static gboolean
ui_open(
	CraftClient *self
){
	return self->state != CRAFT_CLIENT_PLAYING || self->paused || self->chat_open || self->inventory_open ||
	       self->research_open || self->board_open || self->book_open || self->dead;
}

/*
 * run_pad_script:
 *
 * --pad: presses the script's buttons on the pretend pad, one after the
 * other, each held for PAD_HOLD frames and let go for as many ("wait"
 * holds none; "a*3" is three presses; "ls-right*20" pushes the stick for
 * twenty frames).  It starts once the menu or the world has settled.
 */
static void
run_pad_script(
	CraftClient *self
){
	static const struct { const gchar *name; gint button; } buttons[] = {
		{ "a", GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN }, { "b", GRL_GAMEPAD_BUTTON_RIGHT_FACE_RIGHT },
		{ "x", GRL_GAMEPAD_BUTTON_RIGHT_FACE_LEFT }, { "y", GRL_GAMEPAD_BUTTON_RIGHT_FACE_UP },
		{ "up", GRL_GAMEPAD_BUTTON_LEFT_FACE_UP }, { "down", GRL_GAMEPAD_BUTTON_LEFT_FACE_DOWN },
		{ "left", GRL_GAMEPAD_BUTTON_LEFT_FACE_LEFT }, { "right", GRL_GAMEPAD_BUTTON_LEFT_FACE_RIGHT },
		{ "lb", GRL_GAMEPAD_BUTTON_LEFT_TRIGGER_1 }, { "rb", GRL_GAMEPAD_BUTTON_RIGHT_TRIGGER_1 },
		{ "view", GRL_GAMEPAD_BUTTON_MIDDLE_LEFT }, { "menu", GRL_GAMEPAD_BUTTON_MIDDLE_RIGHT },
		{ "lt", GRL_GAMEPAD_BUTTON_LEFT_TRIGGER_2 }, { "rt", GRL_GAMEPAD_BUTTON_RIGHT_TRIGGER_2 },
		{ "ls", GRL_GAMEPAD_BUTTON_LEFT_THUMB }, { "rs", GRL_GAMEPAD_BUTTON_RIGHT_THUMB }
	};
	static const struct { const gchar *name; gint axis; gfloat value; } sticks[] = {
		{ "ls-left", GRL_GAMEPAD_AXIS_LEFT_X, -1.0f }, { "ls-right", GRL_GAMEPAD_AXIS_LEFT_X, 1.0f },
		{ "ls-up", GRL_GAMEPAD_AXIS_LEFT_Y, -1.0f }, { "ls-down", GRL_GAMEPAD_AXIS_LEFT_Y, 1.0f },
		{ "rs-up", GRL_GAMEPAD_AXIS_RIGHT_Y, -1.0f }, { "rs-down", GRL_GAMEPAD_AXIS_RIGHT_Y, 1.0f }
	};
	g_auto(GStrv) steps = NULL;
	guint at;
	guint i;
	guint k;

	if (self->pad_mock == NULL || self->pad_script_done)
		return;
	/* (0.77) after the last --exec line, so what it brings about can be used */
	if (self->state == CRAFT_CLIENT_PLAYING ? self->frames_playing < PAD_SETTLE || self->pending_commands->len > 0 : self->state != CRAFT_CLIENT_MENU || self->frames_in_menu < 5)
		return;
	/* everything up, then what this frame holds down */
	for (i = 0; i < G_N_ELEMENTS(buttons); i++)
		lrg_input_mock_set_gamepad_button_state(self->pad_mock, 0, buttons[i].button, LRG_KEY_STATE_UP);
	for (i = 0; i < G_N_ELEMENTS(sticks); i++)
		lrg_input_mock_set_gamepad_axis(self->pad_mock, 0, sticks[i].axis, 0.0f);
	at = self->pad_script_frame++;
	steps = g_strsplit(self->pad_script, ",", -1);
	for (i = 0; steps[i] != NULL; i++)
	{
		gchar *star = strchr(steps[i], '*');
		guint times = (star != NULL) ? (guint)CLAMP(g_ascii_strtoull(star + 1, NULL, 10), 1, 10000) : 1;
		gboolean stick = FALSE;
		guint frames;

		if (star != NULL)
			*star = '\0';
		for (k = 0; k < G_N_ELEMENTS(sticks); k++)
			stick |= g_strcmp0(sticks[k].name, steps[i]) == 0;
		frames = stick ? times : times * PAD_HOLD * 2;
		if (at >= frames)
		{
			at -= frames;
			continue;
		}
		for (k = 0; k < G_N_ELEMENTS(sticks); k++)
			if (g_strcmp0(sticks[k].name, steps[i]) == 0)
				lrg_input_mock_set_gamepad_axis(self->pad_mock, 0, sticks[k].axis, sticks[k].value);
		for (k = 0; k < G_N_ELEMENTS(buttons); k++)
			if (g_strcmp0(buttons[k].name, steps[i]) == 0 && at % (PAD_HOLD * 2) < PAD_HOLD)
				lrg_input_mock_set_gamepad_button_state(self->pad_mock, 0, buttons[k].button,
				                                        at % (PAD_HOLD * 2) == 0 ? LRG_KEY_STATE_PRESSED : LRG_KEY_STATE_DOWN);
		return;
	}
	self->pad_script_done = TRUE;
}

/* the window as it is, into the screenshots' folder */
static void
save_screenshot(
	CraftClient *self
){
	g_autofree gchar *dir = craft_client_screenshots_dir(self);
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autofree gchar *stamp = g_date_time_format(now, "%Y-%m-%d_%H-%M-%S");
	g_autofree gchar *file = g_strdup_printf("librecraft_%s.png", stamp);
	g_autofree gchar *path = NULL;

	g_mkdir_with_parents(dir, 0755);
	path = g_build_filename(dir, file, NULL);
	TakeScreenshot(path);
	craft_client_add_chat(self, "Screenshot saved");
}

/**
 * craft_client_screenshots_dir: (skip)
 * @self: a client
 *
 * Returns: (transfer full): where screenshots and photos go
 *   (client.screenshots.directory); it may not exist yet
 */
gchar *
craft_client_screenshots_dir(
	CraftClient *self
){
	g_autofree gchar *dir = craft_config_get_string(self->config, "client.screenshots.directory");
	const gchar *pics;

	if (*dir != '\0')
		return (gchar *)g_steal_pointer(&dir);
	pics = g_get_user_special_dir(G_USER_DIRECTORY_PICTURES);
	return g_build_filename(pics != NULL ? pics : g_get_home_dir(), "librecraft", NULL);
}

static void
handle_global_keys(
	CraftClient *self
){
	if (self->chat_open)
	{
		craft_client_handle_chat_input(self);
		return;
	}
	/* out of a world, the menu and status screens take every key */
	if (self->state != CRAFT_CLIENT_PLAYING)
		return;
	if (self->inventory_open && g_strcmp0(self->container_kind, "computer") == 0)
	{
		/* at a computer every key types; only Escape leaves */
		if (craft_ui_key_pressed(KEY_ESCAPE) || self->dead)
		{
			self->inventory_open = FALSE;
			g_clear_pointer(&self->container_kind, g_free);
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));
			return;
		}
		craft_client_computer_input(self);
		return;
	}
	/* the recipe book (0.45): it takes every key while open */
	if (self->book_open)
	{
		craft_client_recipes_input(self);
		return;
	}
	/* the job board (0.78) */
	self->digit_spent = FALSE;
	if (self->board_open)
	{
		craft_client_board_input(self);
		return;
	}
	/* the tech tree (0.44): the research key or Escape closes it */
	if (self->research_open)
	{
		if (craft_ui_key_pressed(KEY_ESCAPE) || craft_client_key_pressed(self, CRAFT_KEY_RESEARCH) || self->dead)
			self->research_open = FALSE;
		return;
	}
	/* (0.97) the creative palette's search field has the keyboard */
	if (self->inventory_open && self->palette_typing && !self->dead)
	{
		gsize n = strlen(self->palette_query);
		gint ch;

		craft_ui_text(self->palette_query, TRUE);
		while ((ch = craft_ui_char()) > 0)
			if (ch >= 32 && ch < 127 && n + 1 < sizeof self->palette_query)
			{
				self->palette_query[n++] = (gchar)ch;
				self->palette_query[n] = '\0';
				self->palette_page = 0;
			}
		if ((craft_ui_key_pressed(KEY_BACKSPACE) || IsKeyPressedRepeat(KEY_BACKSPACE)) && n > 0)
		{
			self->palette_query[n - 1] = '\0';
			self->palette_page = 0;
		}
		if (craft_ui_key_pressed(KEY_ESCAPE) || craft_ui_key_pressed(KEY_ENTER) || craft_ui_key_pressed(KEY_KP_ENTER))
			self->palette_typing = FALSE;
		return;
	}
	self->palette_typing = FALSE;
	if (self->inventory_open)
	{
		/* the book over the player's own grid or a crafting table */
		if (craft_client_key_pressed(self, CRAFT_KEY_RECIPE_BOOK) && self->container_kind == NULL && !self->dead)
		{
			craft_client_recipes_open(self, NULL);
			return;
		}
		if (craft_ui_key_pressed(KEY_ESCAPE) || craft_client_key_pressed(self, CRAFT_KEY_INVENTORY) || self->dead)
		{
			self->inventory_open = FALSE;
			g_clear_pointer(&self->container_kind, g_free);
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));
		}
		return;
	}
	/* (0.88) photo mode reads its own (craft_client_photo_update()) */
	if (self->photo != NULL)
	{
		if (craft_client_cutscene_playing(self) && craft_client_key_hit(self, CRAFT_KEY_SCREENSHOT))
			save_screenshot(self);
		return;
	}
	/* (0.89) the Escape that skipped a cutscene does no more than that */
	if (craft_client_cutscene_skipped(self))
		return;
	/* paused, the pause menu takes the keys (Escape goes back a screen) */
	if (self->paused)
		return;
	if (craft_ui_key_pressed(KEY_ESCAPE) || (!craft_ui_takes_pad() && craft_pad_menu_pressed(self->pad)))
	{
		self->paused = TRUE;
		craft_client_menu_open(self, CRAFT_MENU_PAUSE);
		return;
	}
	if (craft_client_key_pressed(self, CRAFT_KEY_CHAT) || craft_client_key_pressed(self, CRAFT_KEY_COMMAND))
	{
		self->chat_open = TRUE;
		g_string_truncate(self->chat_input, 0);
		if (craft_client_key_pressed(self, CRAFT_KEY_COMMAND))
			g_string_append_c(self->chat_input, '/');
		/* the key that opened chat is not typed into it */
		while (craft_ui_char() > 0)
			;
	}
	if (craft_client_key_pressed(self, CRAFT_KEY_INVENTORY) && !self->dead)
		self->inventory_open = TRUE;
	if (craft_client_key_pressed(self, CRAFT_KEY_RESEARCH) && !self->dead && self->research != NULL)
		self->research_open = TRUE;
	if (craft_client_key_pressed(self, CRAFT_KEY_RECIPE_BOOK) && !self->dead)
		craft_client_recipes_open(self, NULL);
	if (craft_client_key_pressed(self, CRAFT_KEY_PARTY_MARK) && !self->dead)
		craft_client_party_mark(self);
	/* (0.127) in a train's car: its lights */
	if (self->train == 0)
		craft_client_trains_on_foot(self);
	if (craft_client_key_pressed(self, CRAFT_KEY_TRACKER))
	{
		self->tracker_hud = !self->tracker_hud;
		craft_config_set_boolean(self->config, "client.recipes.hud_tracker", self->tracker_hud, NULL);
	}
	if (craft_client_key_pressed(self, CRAFT_KEY_PHOTO) && !self->dead && !self->inventory_open && !self->research_open &&
	    !self->book_open && !self->chat_open)
	{
		craft_client_photo_enter(self);
		return;
	}
	if (craft_client_key_pressed(self, CRAFT_KEY_DEBUG))
		self->debug = !self->debug;
	if (craft_client_key_pressed(self, CRAFT_KEY_FULLSCREEN))
		ToggleFullscreen();
	if (craft_client_key_pressed(self, CRAFT_KEY_SCREENSHOT))
		save_screenshot(self);
}

/*
 * update_cursor:
 *
 * The mouse is captured while playing and free in menus and chat.
 */
static void
update_cursor(
	CraftClient *self
){
	gboolean want = (self->state == CRAFT_CLIENT_PLAYING && !self->paused && !self->chat_open && !self->view_forced &&
	                 !self->inventory_open && !self->research_open && !self->board_open && !self->book_open && !self->dead &&
	                 !craft_client_photo_wants_pointer(self));

	if (want && !self->cursor_locked)
	{
		DisableCursor();
		self->cursor_locked = TRUE;
		self->look_settle = 2;
	}
	else if (!want && self->cursor_locked)
	{
		EnableCursor();
		self->cursor_locked = FALSE;
	}
	/* (0.70) one pointer at a time: the pad's is drawn by craft_ui_draw() */
	if (!want && craft_ui_pad_mode() && !IsCursorHidden())
		HideCursor();
	else if (!want && !craft_ui_pad_mode() && IsCursorHidden())
		ShowCursor();
}

/*
 * take_scripted_screenshot:
 *
 * --screenshot: after the settle frames, once the lighting caught up,
 * write the frame and quit.
 */
static gboolean
take_scripted_screenshot(
	CraftClient *self
){
	Image image;
	gboolean now = FALSE;

	if (self->shot_path == NULL)
		return FALSE;
	/* (0.70) not before the pretend pad has pressed everything */
	if (self->pad_script != NULL && !self->pad_script_done)
		return FALSE;
	/* (0.89) --cutscene says when: the moment itself, settled or not */
	{
		guint when = craft_client_cutscene_shot(self);

		if (when == 1)
			return FALSE;
		if (when == 3)
		{
			g_printerr("librecraft: the cutscene did not come, or was over too soon\n");
			self->exit_status = 1;
			return TRUE;
		}
		now = when == 2;
	}
	/* (0.88) nor before the pictures --photo asked for are written */
	if (!now && self->state == CRAFT_CLIENT_PLAYING && self->pending_commands->len == 0 && craft_client_photo_busy(self))
	{
		/* (while --photo waits for its own turn the frames go on counting) */
		if (self->photo_script == NULL)
			self->shot_from = self->frames_playing;
		return FALSE;
	}
	/* a menu (--menu) settles in a few frames: nothing streams in */
	if (self->state == CRAFT_CLIENT_MENU)
	{
		if (self->frames_in_menu < MIN(self->shot_settle, 10u))
			return FALSE;
	}
	else if (self->state != CRAFT_CLIENT_PLAYING)
		return FALSE;
	else if (now)
		;
	/* (0.74) the frames count from the last --exec line, however long its /sleeps */
	else if (self->pending_commands->len > 0)
	{
		self->shot_from = self->frames_playing;
		return FALSE;
	}
	else if (self->frames_playing - self->shot_from < self->shot_settle ||
	    ((!lrg_voxel_lighting_is_idle(self->lighting) || !lrg_voxel_renderer_is_meshing_idle(self->renderer)) &&
	     self->frames_playing - self->shot_from < self->shot_settle * 3))
		return FALSE;
	/* --sequence: numbered frames @shot_step apart once settled */
	if (self->shot_count > 1)
	{
		g_autofree gchar *base = g_str_has_suffix(self->shot_path, ".png")
		                         ? g_strndup(self->shot_path, strlen(self->shot_path) - 4) : g_strdup(self->shot_path);
		g_autofree gchar *path = NULL;

		if (self->shot_index > 0 && self->frames_playing < self->shot_next)
			return FALSE;
		path = g_strdup_printf("%s-%03u.png", base, self->shot_index);
		rlDrawRenderBatchActive();
		image = LoadImageFromScreen();
		if (!ExportImage(image, path))
		{
			g_printerr("librecraft: could not write %s\n", path);
			self->exit_status = 1;
		}
		UnloadImage(image);
		self->shot_index++;
		self->shot_next = self->frames_playing + MAX(self->shot_step, 1u);
		if (self->shot_index < self->shot_count && self->exit_status == 0)
			return FALSE;
		g_message("%u screenshots written to %s-NNN.png", self->shot_index, base);
		return TRUE;
	}
	rlDrawRenderBatchActive();
	image = LoadImageFromScreen();
	if (!ExportImage(image, self->shot_path))
	{
		g_printerr("librecraft: could not write %s\n", self->shot_path);
		self->exit_status = 1;
	}
	UnloadImage(image);
	g_message("screenshot written to %s", self->shot_path);
	return TRUE;
}

static const gchar *const prof_names[CRAFT_N_PROF] = {
	"packets", "player", "light", "mesh", "shadow", "world", "hud", "present", "frame"
};

/*
 * profile_window:
 *
 * Every two seconds turns the sums into milliseconds per frame (shown by
 * F3) and, with LIBRECRAFT_PROFILE set, prints them with the renderer's
 * and lighting's counts on stderr.  The phases are CPU time on this
 * thread; "present" includes waiting for the GPU and vsync.
 */
static void
profile_window(
	CraftClient *self
){
	gint64 now = g_get_monotonic_time();
	guint i;

	self->prof_frames++;
	if (self->prof_window == 0)
		self->prof_window = now;
	if (now - self->prof_window < 2 * G_USEC_PER_SEC)
		return;
	for (i = 0; i < CRAFT_N_PROF; i++)
	{
		self->prof_avg[i] = self->prof_sum[i] / 1000.0 / MAX(self->prof_frames, 1u);
		self->prof_sum[i] = 0.0;
	}
	if (self->prof_log)
	{
		g_autofree gchar *line = craft_client_profile_line(self);
		LrgVoxelRendererStats rs;

		lrg_voxel_renderer_get_stats(self->renderer, &rs);
		g_printerr("profile: %.1f fps | %s | insert %.1f | chunks %u drawn %u tris %" G_GUINT64_FORMAT
		           " pending %u\n",
		           self->prof_frames * (gdouble)G_USEC_PER_SEC / (gdouble)(now - self->prof_window), line,
		           self->prof_insert / 1000.0 / MAX(self->prof_frames, 1u),
		           lrg_voxel_world_get_chunk_count(self->world), rs.drawn,
		           lrg_voxel_renderer_get_drawn_triangles(self->renderer), rs.pending);
		self->prof_insert = 0.0;
	}
	self->prof_frames = 0;
	self->prof_window = now;
}

/**
 * craft_client_profile_line:
 * @self: a client
 *
 * Returns: (transfer full): the last window's milliseconds per frame by
 *   phase, for the debug overlay
 */
gchar *
craft_client_profile_line(
	CraftClient *self
){
	GString *s = g_string_new("ms:");
	guint i;

	for (i = 0; i < CRAFT_N_PROF; i++)
		g_string_append_printf(s, " %s %.1f", prof_names[i], self->prof_avg[i]);
	return g_string_free(s, FALSE);
}

/* ── settings that apply while the game runs ─────────────────────── */

/*
 * configure_renderer:
 *
 * Pushes the graphics settings into the renderer.  The ones that change
 * how chunks are meshed (ambient occlusion, smooth lighting, texture
 * arrays, far detail) remesh every chunk when they changed since the
 * last call; the rest apply from the next frame.
 */
static void
configure_renderer(
	CraftClient *self
){
	LrgVoxelMesher *mesher = lrg_voxel_renderer_get_mesher(self->renderer);
	gboolean ao = craft_config_get_boolean(self->config, "client.graphics.ambient_occlusion");
	gboolean smooth = craft_config_get_boolean(self->config, "client.graphics.smooth_lighting");
	gboolean array = craft_config_get_boolean(self->config, "client.graphics.texture_array");
	gint64 lod_levels = craft_config_get_int(self->config, "client.graphics.lod_levels");
	gint64 lod_distance = craft_config_get_int(self->config, "client.graphics.lod_distance");
	g_autofree gchar *signature = NULL;
	gint workers;

	/* the palette (0.32) shades the mesh too: corner shading and the light
	 * floor (set in the draw path when the world shown changes) */
	craft_client_palette_update(self);
	signature = g_strdup_printf("%d %d %d %" G_GINT64_FORMAT " %" G_GINT64_FORMAT " %d", ao, smooth, array,
	                            lod_levels, lod_distance, self->vivid);

	/*
	 * Chunks are meshed on worker threads (libregnum copies each chunk and
	 * its neighbours, meshes the copy on a pool and installs the result),
	 * so a burst of new chunks no longer stalls the frame; the budget is
	 * the meshes installed (and uploaded) per frame.  0 workers means one
	 * per core minus two, at least one.  The pool is sized once: a change
	 * applies at the next start.
	 */
	if (self->mesh_signature == NULL)
	{
		workers = (gint)craft_config_get_int(self->config, "client.graphics.mesh_workers");
		if (workers <= 0)
			workers = MAX((gint)g_get_num_processors() - 2, 1);
		lrg_voxel_renderer_set_mesh_workers(self->renderer, (guint)workers);
	}
	lrg_voxel_renderer_set_mesh_budget(self->renderer,
	                                   (guint)craft_config_get_int(self->config, "client.graphics.chunk_uploads_per_frame"));
	/* chunks the eye cannot see through open cells (caves under the
	 * ground, the inside of hills) are not drawn (libregnum 0.22) */
	lrg_voxel_renderer_set_occlusion_culling(self->renderer,
	                                         craft_config_get_boolean(self->config, "client.graphics.occlusion_culling"));
	lrg_voxel_renderer_set_shadow_sky_culling(self->renderer,
	                                          craft_config_get_boolean(self->config, "client.graphics.shadow_sky_culling"));
	lrg_voxel_renderer_set_view_distance(self->renderer,
	                                     (gfloat)((craft_config_get_int(self->config, "client.graphics.view_distance") + 1)
	                                              * CRAFT_CHUNK_SIZE));
	lrg_voxel_lighting_set_budget(self->lighting,
	                              (guint)craft_config_get_int(self->config, "client.graphics.light_updates_per_frame"));
	if (g_strcmp0(signature, self->mesh_signature) == 0)
		return;

	/* far chunks meshed downsampled (libregnum 0.22.1): full detail within
	 * lod_distance chunks, half beyond, a quarter beyond twice that */
	lrg_voxel_renderer_set_lod(self->renderer, (guint)lod_levels, (guint)lod_distance);
	lrg_voxel_mesher_set_ambient_occlusion(mesher, ao);
	lrg_voxel_mesher_set_ao_strength(mesher, craft_client_palette_ao_strength(self));
	self->dimension_shown = -1;     /* the light floor follows the palette */
	lrg_voxel_mesher_set_smooth_lighting(mesher, smooth);
	/* textured faces merge in texture-array mode; libregnum falls back to
	 * the atlas (with a warning) where GL has no texture arrays */
	lrg_voxel_renderer_set_texture_array(self->renderer, array);
	if (self->mesh_signature != NULL)
		lrg_voxel_renderer_remesh_all(self->renderer);
	g_free(self->mesh_signature);
	self->mesh_signature = g_steal_pointer(&signature);
}

/*
 * configure_shadows:
 *
 * Makes (or drops) the sun's shadow maps for client.graphics.shadows and
 * shadow_quality.  Without the lit shader there are no shadows at all.
 */
static void
configure_shadows(
	CraftClient *self
){
	gboolean on = craft_config_get_boolean(self->config, "client.graphics.shadows");
	g_autofree gchar *quality = craft_config_get_string(self->config, "client.graphics.shadow_quality");
	g_autofree gchar *signature = g_strdup_printf("%d %s", on, quality);

	if (g_strcmp0(signature, self->shadow_signature) == 0)
		return;
	g_free(self->shadow_signature);
	self->shadow_signature = g_steal_pointer(&signature);

	if (self->shadows != NULL)
	{
		lrg_light_set_set_shadow_renderer(self->lights, NULL);
		g_clear_object(&self->shadows);
	}
	if (!on || lrg_light_set_get_shader(self->lights) == NULL)
		return;
	self->shadows = lrg_shadow_renderer_new();
	/*
	 * Every cascade redraws the terrain it covers, so shadows cost about
	 * as much as the world itself per cascade: low 1 x 1024 px over 64
	 * blocks, medium 2 x 1024 over 96, high 3 x 2048 over 220.
	 */
	if (g_strcmp0(quality, "high") == 0)
		lrg_shadow_renderer_set_sun(self->shadows, 2048, 3, 220.0f, 0.65f);
	else if (g_strcmp0(quality, "low") == 0)
		lrg_shadow_renderer_set_sun(self->shadows, 1024, 1, 64.0f, 0.65f);
	else
		lrg_shadow_renderer_set_sun(self->shadows, 1024, 2, 96.0f, 0.7f);
	lrg_shadow_renderer_set_filter(self->shadows, 1);
	lrg_shadow_renderer_set_strength(self->shadows, 0.75f);
	lrg_light_set_set_shadow_renderer(self->lights, self->shadows);
}

/**
 * craft_client_apply_settings: (skip)
 * @self: the client, with its window open
 *
 * Applies changed settings now: keys, mouse, frame rate, fullscreen,
 * graphics and shadows; the server is told the new view distance.
 * Volumes and the GUI scale are read every frame anyway.  V-sync, the
 * window size and the mesh workers apply at the next start.
 */
void
craft_client_apply_settings(
	CraftClient *self
){
	gint fps = (gint)craft_config_get_int(self->config, "client.display.fps_limit");

	craft_client_load_keys(self);
	craft_pad_load_roles(self->pad, self->config);
	if (self->window == NULL)
		return;
	grl_window_set_target_fps(self->window,
	                          fps > 0 ? fps : (craft_config_get_boolean(self->config, "client.display.vsync") ? 0 : 240));
	if (craft_config_get_boolean(self->config, "client.display.fullscreen") != IsWindowFullscreen())
		ToggleFullscreen();
	configure_renderer(self);
	configure_shadows(self);
	craft_client_picture_configure(self);
	craft_client_cutscene_configure(self);
	if (self->state == CRAFT_CLIENT_PLAYING && self->conn != NULL)
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_VIEW_DISTANCE, "(uu)",
		                                                (guint)craft_config_get_int(self->config,
		                                                                            "client.graphics.view_distance"),
		                                                (guint)craft_config_get_int(self->config,
		                                                                            "client.graphics.vertical_view_distance")));
}

/**
 * craft_client_save_settings: (skip)
 * @self: the client
 *
 * Writes the settings to the configuration file (creating it from the
 * commented defaults the first time), keeping the user's comments.  A
 * file changed by hand while the game ran is not overwritten: the
 * conflict is logged and the chat says so.
 */
void
craft_client_save_settings(
	CraftClient *self
){
	const gchar *path = craft_config_get_path(self->config);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;

	if (path == NULL)
		return;
	dir = g_path_get_dirname(path);
	if (g_mkdir_with_parents(dir, 0755) != 0)
	{
		g_warning("settings not saved: cannot create %s", dir);
		return;
	}
	if (!craft_config_save(self->config, &error))
	{
		g_warning("settings not saved: %s", error->message);
		if (self->state == CRAFT_CLIENT_PLAYING)
			craft_client_add_chat(self, "Settings not saved: the file changed on disk");
	}
}

/**
 * craft_client_serve_control:
 * @self: a client
 * @name: a socket's path, or a bare name for one in the private runtime
 *   directory (`$XDG_RUNTIME_DIR/librecraft/NAME.sock`)
 * @error: return location for a #GError
 *
 * Lets librecraftctl and the agents behind its MCP server drive this client
 * (0.97; docs/control/index.org).
 *
 * Returns: whether it listens
 */
gboolean
craft_client_serve_control(
	CraftClient  *self,
	const gchar  *name,
	GError      **error
){
	g_return_val_if_fail(CRAFT_IS_CLIENT(self), FALSE);
	g_return_val_if_fail(name != NULL, FALSE);

	if (self->control == NULL)
		self->control = craft_control_new(self);
	if (craft_control_listen(self->control, name, error))
		return TRUE;
	g_clear_pointer(&self->control, craft_control_free);
	return FALSE;
}

/**
 * craft_client_run:
 * @self: a client that was started or connected
 *
 * Opens the window and plays until the player quits.  Stops the
 * integrated server (saving the world) before returning.
 *
 * Returns: the process exit status
 */
gint
craft_client_run(
	CraftClient *self
){
	guint flags = FLAG_WINDOW_RESIZABLE | FLAG_MSAA_4X_HINT;
	gint fps;

	g_return_val_if_fail(CRAFT_IS_CLIENT(self), 1);

	if (craft_config_get_boolean(self->config, "client.display.vsync"))
		flags |= FLAG_VSYNC_HINT;
	SetConfigFlags(flags);
	SetTraceLogLevel(LOG_WARNING);
	self->width = (gint)craft_config_get_int(self->config, "client.display.width");
	self->height = (gint)craft_config_get_int(self->config, "client.display.height");
	self->window = grl_window_new(self->width, self->height, "librecraft");
	SetExitKey(KEY_NULL);
	fps = (gint)craft_config_get_int(self->config, "client.display.fps_limit");
	grl_window_set_target_fps(self->window, fps > 0 ? fps : (craft_config_get_boolean(self->config, "client.display.vsync") ? 0 : 240));
	if (craft_config_get_boolean(self->config, "client.display.fullscreen"))
		ToggleFullscreen();

	self->camera = lrg_camera3d_new();
	/* before the renderer meshes anything: it untints the textured blocks
	 * and hides the cubes of machines that draw as models */
	craft_client_assets_load(self);
	craft_client_audio_init(self);
	self->renderer = lrg_voxel_renderer_new(self->world);
	configure_renderer(self);
	craft_client_splash_init(self);
	craft_client_weather_init(self);
	craft_client_vehicles_init(self);
	craft_client_trains_init(self);
	/* the first gamepad (0.51); Valve's pads read from the kernel in front of
	 * raylib's, so a Steam Controller's grips, trackpads and gyro work (0.53) */
	if (self->pad_script != NULL)
	{
		/* a pretend Xbox pad, pressed by the script (screenshots, tests) */
		self->pad_mock = lrg_input_mock_new();
		lrg_input_mock_set_gamepad_available(self->pad_mock, 0, TRUE);
		lrg_input_mock_set_gamepad_name(self->pad_mock, 0, "Xbox Series X Controller");
		lrg_input_mock_set_gamepad_ids(self->pad_mock, 0, 0x045e, 0x0b12);
		self->pad = craft_pad_new(LRG_INPUT(g_object_ref(self->pad_mock)), self->config);
	}
	/* (0.97) a pad lying about must not play along with an agent */
	else if (craft_config_get_boolean(self->config, "client.controls.pad.enabled") && self->control == NULL)
	{
		if (craft_config_get_boolean(self->config, "client.controls.pad.steam"))
		{
			g_autoptr(LrgInputMerge) merge = lrg_input_merge_new();
			g_autoptr(LrgInput) steam = lrg_input_steam_controller_new();
			g_autoptr(LrgInput) glfw = LRG_INPUT(lrg_input_gamepad_new());

			lrg_input_merge_add(merge, steam);
			lrg_input_merge_add(merge, glfw);
			self->pad = craft_pad_new(LRG_INPUT(g_steal_pointer(&merge)), self->config);
			craft_pad_set_steam(self->pad, LRG_INPUT_STEAM_CONTROLLER(steam));
		}
		else
			self->pad = craft_pad_new(LRG_INPUT(lrg_input_gamepad_new()), self->config);
	}
	self->lights = lrg_light_set_new();
	self->sky = lrg_sky_dome_new();
	lrg_sky_dome_set_radius(self->sky, 3000.0f);
	if (lrg_light_set_get_shader(self->lights) == NULL)
		lrg_voxel_mesher_set_face_shading(lrg_voxel_renderer_get_mesher(self->renderer), TRUE);
	else
		lrg_voxel_renderer_set_shader(self->renderer, lrg_light_set_get_shader(self->lights));
	configure_shadows(self);
	craft_client_picture_configure(self);

	while (!self->quit && !grl_window_should_close(self->window))
	{
		gdouble dt = GetFrameTime();
		gboolean shot;

		/* GIO work (resolving, connecting) completes on this context */
		while (g_main_context_iteration(NULL, FALSE))
			;
		self->width = GetScreenWidth();
		self->height = GetScreenHeight();
		/* (0.97) what librecraftctl or an agent presses this frame */
		if (self->control != NULL)
			craft_control_frame(self->control, dt);
		CRAFT_PROF_BEGIN(self, CRAFT_PROF_FRAME);
		CRAFT_PROF_BEGIN(self, CRAFT_PROF_PACKETS);
		pump_packets(self);
		CRAFT_PROF_END(self, CRAFT_PROF_PACKETS);
		/* this frame's input, before anything reads it: the pad (in the
		 * menus too, 0.70), then what the screens see of it */
		run_pad_script(self);
		if (craft_pad_poll(self->pad))
			self->pad_news = TRUE;
		craft_ui_begin(self->pad, ui_open(self), self->width, self->height, dt);
		/* (0.89) a key that ends a cutscene does what it does at once */
		craft_client_cutscene_input(self);
		handle_global_keys(self);
		update_cursor(self);
		/* single player: the pause menu pauses the world (the server
		 * decides whether it can: not with a second player online) */
		if (self->integrated != NULL)
			craft_server_set_paused(self->integrated, self->state == CRAFT_CLIENT_PLAYING &&
			                        (self->paused || craft_client_photo_pauses(self)));
		if (self->state == CRAFT_CLIENT_PLAYING)
		{
			CRAFT_PROF_BEGIN(self, CRAFT_PROF_PLAYER);
			craft_client_update_player(self, dt);
			CRAFT_PROF_END(self, CRAFT_PROF_PLAYER);
			self->frames_playing++;
			/* --exec lines held back by a /sleep */
			if (self->pending_commands->len > 0)
				flush_pending_commands(self);
		}
		/* (0.88) after the player has moved: the camera follows */
		craft_client_photo_update(self, dt);
		craft_client_cutscene_update(self);
		craft_client_audio_update(self, dt);
		self->shake = MAX(0.0, self->shake - dt);
		CRAFT_PROF_BEGIN(self, CRAFT_PROF_LIGHTING);
		lrg_voxel_lighting_update(self->lighting);
		CRAFT_PROF_END(self, CRAFT_PROF_LIGHTING);
		if (self->integrated != NULL && !craft_server_is_running(self->integrated) && self->state == CRAFT_CLIENT_PLAYING)
			set_status(self, CRAFT_CLIENT_DISCONNECTED, "The world was stopped");

		grl_window_begin_drawing(self->window);
		/* (0.97) an agent that reads the state needs no picture of it */
		if (self->state == CRAFT_CLIENT_PLAYING && self->control != NULL && craft_control_blind(self->control))
		{
			craft_client_eye(self, self->origin, (gdouble[3]){ 0.0, 0.0, 0.0 });
			ClearBackground((Color){ 24, 26, 32, 255 });
		}
		else if (self->state == CRAFT_CLIENT_PLAYING)
			draw_world(self);
		CRAFT_PROF_BEGIN(self, CRAFT_PROF_HUD);
		craft_client_draw_hud(self);
		/* the title menu, the pause menu and the status screens; they
		 * read their mouse and keys while they draw */
		craft_client_menu_draw(self);
		craft_ui_draw(self->pad, self->state == CRAFT_CLIENT_PLAYING && !self->paused,
		              self->state == CRAFT_CLIENT_PLAYING && self->inventory_open && !self->book_open && !self->paused);
		CRAFT_PROF_END(self, CRAFT_PROF_HUD);
		if (self->state == CRAFT_CLIENT_MENU)
			self->frames_in_menu++;
		shot = take_scripted_screenshot(self);
		if (self->control != NULL)
			craft_control_drawn(self->control);
		CRAFT_PROF_BEGIN(self, CRAFT_PROF_PRESENT);
		grl_window_end_drawing(self->window);
		CRAFT_PROF_END(self, CRAFT_PROF_PRESENT);
		CRAFT_PROF_END(self, CRAFT_PROF_FRAME);
		profile_window(self);
		if (shot)
			break;
		/* starting or leaving a world blocks: its status frame is up now */
		run_pending(self);
		if (self->shot_path != NULL && self->state == CRAFT_CLIENT_DISCONNECTED)
		{
			g_printerr("librecraft: %s\n", self->status);
			self->exit_status = 1;
			break;
		}
	}

	g_clear_pointer(&self->control, craft_control_free);
	/* leave cleanly: the server (ours or remote) saves us, then GPU, then window */
	if (self->conn != NULL && !craft_connection_is_closed(self->conn))
		craft_connection_close(self->conn, "quit");
	if (self->integrated != NULL)
	{
		craft_server_stop(self->integrated, "the host left");
		g_clear_object(&self->integrated);
	}
	if (craft_config_get_path(self->config) != NULL && g_file_test(craft_config_get_path(self->config), G_FILE_TEST_EXISTS))
	{
		g_autoptr(GError) error = NULL;

		/* remember the last server; keeps the user's comments */
		if (!craft_config_save(self->config, &error))
			g_message("settings not saved: %s", error->message);
	}
	/* (0.88) a traced picture is given up, one being written is finished */
	craft_client_cutscene_stop(self);
	craft_client_photo_leave(self, NULL);
	craft_client_trace_finish(self);
	craft_client_photo_files_wait(self);
	lrg_light_set_set_shadow_renderer(self->lights, NULL);
	lrg_voxel_renderer_release_gpu(self->renderer);
	craft_client_picture_shutdown(self);
	craft_client_wet_configure(self, FALSE, FALSE, FALSE);
	craft_client_hands_clear(self);
	craft_client_assets_unload(self);
	craft_client_audio_shutdown(self);
	g_clear_object(&self->hearing);
	g_clear_object(&self->shadows);
	/* its textures go with the window, so before it closes */
	craft_client_weather_shutdown(self);
	craft_client_vehicles_shutdown(self);
	craft_client_rv_reset(self);
	craft_client_quests_reset(self);
	craft_client_guide_reset(self);
	craft_client_board_reset(self);
	g_clear_pointer(&self->board_said, g_free);
	g_clear_pointer(&self->player_name, g_free);
	craft_client_party_reset(self);
	craft_client_trains_shutdown(self);
	g_clear_pointer(&self->pad, craft_pad_free);
	g_clear_object(&self->pad_mock);
	g_clear_pointer(&self->pad_script, g_free);
	craft_ui_reset();
	craft_client_splash_shutdown(self);
	craft_client_gore_reset(self);
	g_clear_object(&self->renderer);
	g_clear_object(&self->sky);
	craft_client_floodlights_clear(self);
	craft_client_hands_clear(self);
	g_clear_pointer(&self->spot_ids, g_array_unref);
	craft_client_wires_shutdown(self);
	craft_client_monitors_shutdown(self);
	craft_client_racks_shutdown(self);
	g_clear_object(&self->compute_table);
	g_clear_object(&self->lights);
	g_clear_object(&self->camera);
	g_clear_object(&self->window);
	return self->exit_status;
}
