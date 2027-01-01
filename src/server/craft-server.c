/* craft-server.c - the authoritative game server
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server runs a fixed-rate tick on its own thread (the *global tick*)
 * and splits the world into *tick regions* that run in parallel:
 *
 *   global phase (one thread)      parallel phase (tick pool)
 *   ─────────────────────────      ─────────────────────────────
 *   accept and greet players       region A: its players, its chunks
 *   drop leaving players           region B: its players, its chunks
 *   regroup sections into regions  ...
 *   hand loaded chunks to regions
 *   chat and commands
 *   clock, keepalive, autosave
 *
 * Regions are built from *sections* (section_size x section_size chunk
 * columns, the world's full height).  Every section within a player's
 * view is wanted; wanted sections closer than merge_radius sections to
 * each other belong to one region, so players who can see each other, or
 * whose views touch, always tick together.  A region owns an LrgVoxelWorld
 * *shard* holding exactly its sections' chunks: libregnum worlds are
 * single-owner, and this keeps them so without a single lock.  When
 * players separate, a region splits and chunks move to the new shard
 * (an O(1) pointer move); when they meet, regions merge.
 *
 * Chunk loading and generation run on a worker pool and come back
 * through a queue; region-file writes run on an I/O pool.
 */

#include "craft-server-private.h"
#include <json-glib/json-glib.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <string.h>
#include <unistd.h>

G_DEFINE_FINAL_TYPE(CraftServer, craft_server, G_TYPE_OBJECT)

enum
{
	SIGNAL_PLAYER_JOINED,
	SIGNAL_PLAYER_LEFT,
	SIGNAL_STOPPED,
	SIGNAL_MODE_PLAYER_DIED,
	SIGNAL_MODE_PLAYER_RESPAWNED,
	SIGNAL_MODE_TICK,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

#define STALE_US (3000 * G_TIME_SPAN_MILLISECOND)   /* a chunk request not renewed this long is dropped (0.61) */
#define HANDSHAKE_TIMEOUT_US (10 * G_USEC_PER_SEC)
#define KEEPALIVE_EVERY_TICKS (100)
#define EDITOR_HEIGHT_RANGE_LOW (-2)
#define EDITOR_HEIGHT_RANGE_HIGH (4)

/* ── sections ────────────────────────────────────────────────────────── */

/**
 * craft_server_section_key: (skip)
 * @sx: section X
 * @sz: section Z
 *
 * Returns: the hash key of a section
 */
gint64
craft_server_section_key(
	gint sx,
	gint sz
){
	return ((gint64)sx << 32) | (gint64)(guint32)sz;
}

/**
 * craft_server_section_unpack: (skip)
 * @key: a section key
 * @sx: (out): section X
 * @sz: (out): section Z
 */
void
craft_server_section_unpack(
	gint64  key,
	gint   *sx,
	gint   *sz
){
	*sx = (gint)(key >> 32);
	*sz = (gint)(gint32)(guint32)(key & 0xffffffff);
}

/*
 * floor_div:
 *
 * Integer division rounding toward negative infinity.
 */
static gint
floor_div(
	gint a,
	gint b
){
	gint q = a / b;

	if ((a % b != 0) && ((a < 0) != (b < 0)))
		q--;
	return q;
}

/**
 * craft_server_section_of_chunk: (skip)
 * @self: the server
 * @cx: chunk X
 * @cz: chunk Z
 *
 * Returns: the key of the section holding that chunk column
 */
gint64
craft_server_section_of_chunk(
	CraftServer *self,
	gint      cx,
	gint      cz
){
	return craft_server_section_key(floor_div(cx, self->section_size), floor_div(cz, self->section_size));
}

/**
 * craft_server_next_id: (skip)
 * @self: the server
 *
 * Returns: a fresh id for a player or an entity (thread safe: region
 *   threads spawn entities concurrently)
 */
guint
craft_server_next_id(
	CraftServer *self
){
	return (guint)g_atomic_int_add(&self->next_id, 1) + 1u;
}

/* ── saving off the tick ──────────────────────────────────────────────── */

/*
 * SaveItem:
 *
 * One chunk to store: a private copy (or the unloaded chunk itself) and
 * its block data.  Reference counted (g_atomic_rc_box): the I/O job and
 * the pending-saves table each hold one.  Never changed once made.
 */
typedef struct
{
	gint64         key;
	gint           c[3];
	LrgVoxelChunk *chunk;   /* (owned) */
	GVariant      *data;    /* (owned) (nullable) block data */
} SaveItem;

static void
save_item_clear(
	gpointer data
){
	SaveItem *item = data;

	g_clear_object(&item->chunk);
	g_clear_pointer(&item->data, g_variant_unref);
}

static void
save_item_release(
	gpointer data
){
	g_atomic_rc_box_release_full(data, save_item_clear);
}

/*
 * save_item_new:
 *
 * A save of chunk (cx, cy, cz) holding @chunk (a reference is taken) and
 * @data (taken).
 */
static SaveItem *
save_item_new(
	gint           cx,
	gint           cy,
	gint           cz,
	LrgVoxelChunk *chunk,
	GVariant      *data
){
	SaveItem *item = g_atomic_rc_box_new0(SaveItem);
	CraftChunkPos p = { cx, cy, cz };

	item->key = craft_chunk_pos_key(&p);
	item->c[0] = cx;
	item->c[1] = cy;
	item->c[2] = cz;
	item->chunk = g_object_ref(chunk);
	item->data = data;
	return item;
}

/*
 * queue_saves:
 *
 * Hands @items (element-type SaveItem, taken) to the I/O thread, which
 * stores each and then writes the region files.  Until an item is stored,
 * a reload of its chunk takes it from the pending table instead of the
 * region files.  With @wait, returns once every I/O job queued so far is
 * done (the final save at shutdown).
 */
static void
queue_saves(
	CraftServer *self,
	GPtrArray   *items,
	gboolean     wait
){
	guint i;

	g_mutex_lock(&self->save_lock);
	for (i = 0; i < items->len; i++)
	{
		SaveItem *item = g_ptr_array_index(items, i);

		g_hash_table_replace(self->pending_saves, g_memdup2(&item->key, sizeof item->key),
		                     g_atomic_rc_box_acquire(item));
		/* storage is newest now: the map drops its live copy */
		if (self->map != NULL)
			craft_map_forget_chunk(self->map, item->c[0], item->c[1], item->c[2]);
	}
	self->save_outstanding++;
	g_mutex_unlock(&self->save_lock);
	g_thread_pool_push(self->io_pool, items, NULL);
	if (wait)
	{
		g_mutex_lock(&self->save_lock);
		while (self->save_outstanding > 0)
			g_cond_wait(&self->save_cond, &self->save_lock);
		g_mutex_unlock(&self->save_lock);
	}
}

/*
 * take_pending_save:
 *
 * A copy of chunk @key and its block data when a save of it has not
 * reached the region files yet.  Any thread.
 */
static gboolean
take_pending_save(
	CraftServer    *self,
	gint64          key,
	LrgVoxelChunk **out_chunk,
	GVariant      **out_data
){
	SaveItem *item;

	g_mutex_lock(&self->save_lock);
	item = g_hash_table_lookup(self->pending_saves, &key);
	if (item != NULL)
		g_atomic_rc_box_acquire(item);
	g_mutex_unlock(&self->save_lock);
	if (item == NULL)
		return FALSE;
	*out_chunk = lrg_voxel_chunk_copy(item->chunk);
	*out_data = (item->data != NULL) ? g_variant_ref(item->data) : NULL;
	save_item_release(item);
	return TRUE;
}

/* ── workers ─────────────────────────────────────────────────────────── */

/*
 * mend_deep:
 *
 * Up to 0.96 a portal's platform could be laid into a chunk of the Deep that
 * was not there yet: it was saved with that and nothing else in it, and who
 * stepped off fell out of the world.  Such a chunk is told by its floor, which
 * is bedrock and cannot be dug: where there is none at all (something may have
 * fallen down there, so it need not be empty) the ground is made again round what was built, and the room over it stays open.
 *
 * Returns: whether it was one
 */
static gboolean
mend_deep(
	CraftServer          *self,
	const CraftChunkPos  *p,
	LrgVoxelChunk       **chunk
){
	g_autoptr(LrgVoxelChunk) fresh = NULL;
	guint16 bedrock = lrg_voxel_block_registry_lookup(self->registry, "bedrock");
	guint x;
	guint y;
	guint z;

	/* (the Deep's floor is at 0) */
	if (p->y != 0 || craft_world_generator_get_deep(self->generator) == NULL ||
	    craft_dimension_at((gdouble)p->x * CRAFT_CHUNK_SIZE, (gdouble)p->z * CRAFT_CHUNK_SIZE) != CRAFT_DIMENSION_DEEP)
		return FALSE;
	for (x = 0; x < CRAFT_CHUNK_SIZE; x++)
		for (z = 0; z < CRAFT_CHUNK_SIZE; z++)
			if (lrg_voxel_chunk_get(*chunk, x, 0, z) == bedrock)
				return FALSE;
	fresh = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(self->generator), p->x, p->y, p->z);
	if (fresh == NULL || lrg_voxel_chunk_get(fresh, 0, 0, 0) != bedrock)
		return FALSE;
	for (x = 0; x < CRAFT_CHUNK_SIZE; x++)
		for (z = 0; z < CRAFT_CHUNK_SIZE; z++)
		{
			guint open = 0;   /* cells over something built that stay clear */

			for (y = 0; y < CRAFT_CHUNK_SIZE; y++)
			{
				guint16 id = lrg_voxel_chunk_get(*chunk, x, y, z);

				guint16 fluid = LRG_VOXEL_AIR;
				guint16 fluid_state = 0;

				/* (what ran into the hole from the sides is not built) */
				if (lrg_voxel_block_registry_is_fluid(self->registry, id))
					id = LRG_VOXEL_AIR;
				if (id != LRG_VOXEL_AIR)
					open = 8;
				else if (open > 0)
					open--;
				else
					continue;
				/* (the floor is whole whatever lies on it) */
				if (lrg_voxel_chunk_get(fresh, x, y, z) == bedrock)
					continue;
				lrg_voxel_chunk_set_full(fresh, x, y, z, id, (id != LRG_VOXEL_AIR) ? lrg_voxel_chunk_get_state(*chunk, x, y, z) : 0);
				if (id != LRG_VOXEL_AIR && lrg_voxel_chunk_get_fluid(*chunk, x, y, z, &fluid, &fluid_state))
					lrg_voxel_chunk_set_fluid(fresh, x, y, z, fluid, fluid_state);
			}
		}
	g_message("chunk %d,%d,%d of the Deep had no ground: made again", p->x, p->y, p->z);
	g_object_unref(*chunk);
	*chunk = g_steal_pointer(&fresh);
	return TRUE;
}

/*
 * gen_worker:
 *
 * A pool thread loads a chunk from the region files or, when none is
 * stored, generates it.  The chunk is new, so nothing else holds it.
 */
static void
gen_worker(
	gpointer data,
	gpointer user_data
){
	CraftServer *self = user_data;
	gint64 *key = data;
	CraftChunkPos p;
	ChunkResult *result;
	LrgVoxelChunk *chunk = NULL;
	g_autoptr(GError) error = NULL;

	craft_chunk_pos_from_key(*key, &p);
	/* 0.61: wanted lately? A request nobody renewed for STALE_US (the player
	 * that asked moved on) is dropped; it is asked again if it is wanted */
	{
		gint64 *stamp;
		gboolean stale;

		g_mutex_lock(&self->pending_lock);
		stamp = g_hash_table_lookup(self->pending, key);
		stale = (stamp != NULL && g_get_monotonic_time() - *stamp > STALE_US);
		if (stale)
			g_hash_table_remove(self->pending, key);
		g_mutex_unlock(&self->pending_lock);
		if (stale)
		{
			g_free(key);
			return;
		}
	}
	result = g_new0(ChunkResult, 1);
	result->key = *key;
	g_free(key);

	/* saved a moment ago and not written yet: the newest copy is here */
	if (take_pending_save(self, result->key, &chunk, &result->block_data))
	{
		result->from_disk = TRUE;
		result->chunk = chunk;
		g_async_queue_push(self->loaded, result);
		return;
	}
	if (!lrg_voxel_region_store_load_chunk(self->store, p.x, p.y, p.z, &chunk, &error))
	{
		/* a damaged record is regenerated rather than taking the server down */
		g_warning("chunk %d,%d,%d: %s; regenerating it", p.x, p.y, p.z, error->message);
		chunk = NULL;
	}
	if (chunk != NULL)
	{
		result->mended = mend_deep(self, &p, &chunk);
		result->from_disk = TRUE;
		result->block_data = craft_block_data_store_load_chunk(self->block_data, p.x, p.y, p.z, &error);
		if (error != NULL)
			g_warning("block data of chunk %d,%d,%d: %s", p.x, p.y, p.z, error->message);
	}
	else
	{
		chunk = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(self->generator), p.x, p.y, p.z);
	}
	/* fridges, doors and the like of generators and older worlds: two high */
	if (chunk != NULL)
	{
		craft_parts_complete_chunk(self->parts, chunk);
		craft_wrecks_mend_chunk(self, chunk);
	}
	result->chunk = chunk;
	g_async_queue_push(self->loaded, result);
}

/*
 * io_worker:
 *
 * The one I/O thread: stores a batch of chunks (serialising and
 * compressing them here, not on the tick) and writes the region files.
 * One thread keeps the saves in order.
 */
static void
io_worker(
	gpointer data,
	gpointer user_data
){
	CraftServer *self = user_data;
	GPtrArray *items = data;
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; i < items->len; i++)
	{
		SaveItem *item = g_ptr_array_index(items, i);
		g_autoptr(GError) e = NULL;

		if (lrg_voxel_region_store_save_chunk(self->store, item->c[0], item->c[1], item->c[2], item->chunk, &e))
			craft_block_data_store_save_chunk(self->block_data, item->c[0], item->c[1], item->c[2],
			                                  (item->data != NULL) ? g_variant_ref(item->data) : NULL);
		else
			g_warning("saving chunk %d,%d,%d: %s", item->c[0], item->c[1], item->c[2], e->message);
		/* stored: a reload reads the store now (unless a newer save replaced it) */
		g_mutex_lock(&self->save_lock);
		if (g_hash_table_lookup(self->pending_saves, &item->key) == item)
			g_hash_table_remove(self->pending_saves, &item->key);
		g_mutex_unlock(&self->save_lock);
	}
	if (!lrg_voxel_region_store_flush(self->store, &error))
		g_warning("saving region files: %s", error->message);
	g_clear_error(&error);
	if (!craft_block_data_store_flush(self->block_data, &error))
		g_warning("saving block data: %s", error->message);
	g_ptr_array_unref(items);

	g_mutex_lock(&self->save_lock);
	self->save_outstanding--;
	g_cond_broadcast(&self->save_cond);
	g_mutex_unlock(&self->save_lock);
}

static void
chunk_result_free(
	gpointer data
){
	ChunkResult *r = data;

	g_clear_object(&r->chunk);
	g_clear_pointer(&r->block_data, g_variant_unref);
	g_free(r);
}

static void
chat_line_free(
	gpointer data
){
	ChatLine *l = data;

	/* a portal command that never ran (the server stopped) still answers */
	if (l->done != NULL)
		l->done(NULL, l->done_data);
	g_free(l->text);
	g_free(l->only);
	g_free(l);
}

/**
 * craft_server_request_chunk: (skip)
 * @self: the server
 * @key: a chunk key
 *
 * Asks the worker pool for a chunk unless it was already asked for.
 * Thread safe: called by region ticks.
 */
void
craft_server_request_chunk(
	CraftServer *self,
	gint64    key
){
	gboolean fresh;
	gint64 *stamp;
	gint64 now = g_get_monotonic_time();

	/* 0.61: each request is stamped with when it was last wanted; a worker
	 * skips one nobody has wanted for a while (a player driving by), so the
	 * queue never fills with chunks left behind */
	g_mutex_lock(&self->pending_lock);
	stamp = g_hash_table_lookup(self->pending, &key);
	fresh = (stamp == NULL);
	if (fresh)
	{
		stamp = g_new(gint64, 1);
		g_hash_table_insert(self->pending, g_memdup2(&key, sizeof(key)), stamp);
	}
	*stamp = now;
	g_mutex_unlock(&self->pending_lock);
	if (fresh)
		g_thread_pool_push(self->gen_pool, g_memdup2(&key, sizeof(key)), NULL);
}

/**
 * craft_server_set_region_tick_hook: (skip)
 * @self: the server, not yet started
 * @hook: (nullable): called at the start of each region tick
 * @data: its data
 *
 * Installs a hook on region ticks, for tests and profiling.
 */
void
craft_server_set_region_tick_hook(
	CraftServer         *self,
	CraftRegionTickHook  hook,
	gpointer             data
){
	g_return_if_fail(CRAFT_IS_SERVER(self));
	self->region_hook = hook;
	self->region_hook_data = data;
}

/**
 * craft_server_get_level_time: (skip)
 * @self: the server
 *
 * Returns: the level's time in ticks (any thread)
 */
guint64
craft_server_get_level_time(
	CraftServer *self
){
	guint64 t;

	g_mutex_lock(&self->level_lock);
	t = self->level->time;
	g_mutex_unlock(&self->level_lock);
	return t;
}

/* ── tick regions in parallel ────────────────────────────────────────── */

static void
tick_worker(
	gpointer data,
	gpointer user_data
){
	CraftServer *self = user_data;
	CraftTickRegion *region = data;

	craft_tick_region_tick(self, region);
	/* the lock orders everything the tick wrote before the global thread's next look */
	g_mutex_lock(&self->barrier_lock);
	region->busy = FALSE;
	self->barrier_left--;
	g_cond_broadcast(&self->barrier_cond);
	g_mutex_unlock(&self->barrier_lock);
}

/*
 * all_idle:
 *
 * Whether no region is in the middle of a tick: then the global tick may
 * touch any of them.  Only the global thread starts ticks, so the answer
 * stays true until it starts some.
 */
static gboolean
all_idle(
	CraftServer *self
){
	gboolean idle;

	g_mutex_lock(&self->barrier_lock);
	idle = (self->barrier_left == 0);
	g_mutex_unlock(&self->barrier_lock);
	return idle;
}

/* whether @region is idle (the global thread may touch it) */
static gboolean
region_idle(
	CraftServer     *self,
	CraftTickRegion *region
){
	gboolean idle;

	g_mutex_lock(&self->barrier_lock);
	idle = !region->busy;
	g_mutex_unlock(&self->barrier_lock);
	return idle;
}

/*
 * wait_idle:
 *
 * Waits for every region to finish its tick (shutdown, and callers
 * outside the tick loop that need the whole world).
 */
static void
wait_idle(
	CraftServer *self
){
	g_mutex_lock(&self->barrier_lock);
	while (self->barrier_left > 0)
		g_cond_wait(&self->barrier_cond, &self->barrier_lock);
	g_mutex_unlock(&self->barrier_lock);
}

/*
 * run_regions:
 *
 * The parallel phase.  Every idle region starts a tick on the pool; the
 * global tick waits for them until @deadline (most of the tick's time).
 * A region still running then keeps running: it is not waited for, so a
 * region that lags (a huge machine farm, a flood of TNT) slows only
 * itself.  It skips the ticks it misses (counted in its `lagged`) and
 * starts again on the first global tick after it finishes; meanwhile the
 * global tick does only what never touches a region (see
 * global_phase_begin).  With debug.single_threaded_ticks all regions run
 * here, one after another, and nobody lags.
 */
static void
run_regions(
	CraftServer *self,
	gint64       deadline
){
	guint i;

	if (self->single_threaded)
	{
		for (i = 0; i < self->regions->len; i++)
			craft_tick_region_tick(self, g_ptr_array_index(self->regions, i));
		return;
	}
	g_mutex_lock(&self->barrier_lock);
	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);

		if (r->busy)
		{
			r->lagged++;
			self->lagged_ticks++;
			continue;
		}
		r->busy = TRUE;
		self->barrier_left++;
		g_thread_pool_push(self->tick_pool, r, NULL);
	}
	while (self->barrier_left > 0)
	{
		if (!g_cond_wait_until(&self->barrier_cond, &self->barrier_lock, deadline))
			break;
	}
	g_mutex_unlock(&self->barrier_lock);
}

/* ── messages to players ─────────────────────────────────────────────── */

/*
 * broadcast_chat:
 *
 * Sends a line to every player and prints it on the console.
 */
static void
broadcast_chat(
	CraftServer    *self,
	const gchar *text
){
	g_autoptr(CraftPacket) packet = craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text);
	GHashTableIter iter;
	gpointer value;

	g_message("[chat] %s", text);
	if (self->portal != NULL)
		craft_portal_add_chat(self->portal, text);
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		craft_connection_send(((CraftSession *)value)->conn, packet);
}

/* ── commands and mods ───────────────────────────────────────────────── */

typedef struct
{
	gchar            *help;
	gchar            *owner;     /* (nullable) the mod that added it (0.81) */
	CraftCommandFunc  func;
	gpointer          data;
	GDestroyNotify    destroy;
} ModCommand;

static void
mod_command_free(
	gpointer data
){
	ModCommand *c = data;

	if (c->destroy != NULL)
		c->destroy(c->data);
	g_free(c->owner);
	g_free(c->help);
	g_free(c);
}

/**
 * craft_server_add_command:
 * @self: a server
 * @name: the command's name, without the slash
 * @help: (nullable): one line for /help
 * @func: (scope notified): what it does
 * @user_data: (closure): passed to @func
 * @destroy: (nullable): frees @user_data when the server goes
 *
 * Adds a chat command (for mods).  Built-in commands win over added ones
 * of the same name; a later addition replaces an earlier one.
 */
void
craft_server_add_command(
	CraftServer      *self,
	const gchar      *name,
	const gchar      *help,
	CraftCommandFunc  func,
	gpointer          user_data,
	GDestroyNotify    destroy
){
	ModCommand *c;

	g_return_if_fail(CRAFT_IS_SERVER(self));
	g_return_if_fail(name != NULL && func != NULL);
	c = g_new0(ModCommand, 1);
	c->help = g_strdup(help);
	c->func = func;
	c->data = user_data;
	c->destroy = destroy;
	/* (0.81) whose it is: it goes when the mod does */
	if (self->mods != NULL && craft_mod_host_get_starting(self->mods) != NULL)
		c->owner = g_strdup(craft_mod_get_id(craft_mod_host_get_starting(self->mods)));
	g_hash_table_replace(self->commands, g_strdup(name), c);
}

/**
 * craft_server_drop_mod_commands: (skip)
 * @self: the server
 * @id: a mod that stopped
 *
 * Takes away the commands it added.
 */
void
craft_server_drop_mod_commands(
	CraftServer *self,
	const gchar *id
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->commands);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (g_strcmp0(((ModCommand *)v)->owner, id) == 0)
			g_hash_table_iter_remove(&iter);
}

/**
 * craft_server_broadcast:
 * @self: a server
 * @text: a line
 *
 * Sends a chat line to every player.  Call it on the global tick (from a
 * command, or a player-joined/left handler).
 */
void
craft_server_broadcast(
	CraftServer *self,
	const gchar *text
){
	g_return_if_fail(CRAFT_IS_SERVER(self));
	g_return_if_fail(text != NULL);
	broadcast_chat(self, text);
}

/**
 * craft_server_get_mods:
 * @self: a server
 *
 * Returns: (transfer none) (element-type CraftMod) (nullable): the mods
 *   it loaded
 */
GPtrArray *
craft_server_get_mods(
	CraftServer *self
){
	g_return_val_if_fail(CRAFT_IS_SERVER(self), NULL);
	return self->mods != NULL ? craft_mod_host_get_mods(self->mods) : NULL;
}

/*
 * shared_dir_ok:
 *
 * The shared folder must be one plain name inside the world directory
 * that is none of the world's own entries: a value like "." or "regions"
 * would hand every computer the world's data.
 */
static gboolean
shared_dir_ok(
	const gchar *name
){
	static const gchar *const reserved[] = {
		"regions", "blockdata", "players", "computers", "editor", "backups",
		"level.yaml", "oil.yaml", "world.rvworld", "world.rlevel", "session.lock", "worldgen", "mods.yaml", NULL
	};
	guint i;

	if (name == NULL || *name == '\0' || *name == '.' || strchr(name, '/') != NULL || strchr(name, '\\') != NULL)
		return FALSE;
	for (i = 0; reserved[i] != NULL; i++)
		if (g_ascii_strcasecmp(name, reserved[i]) == 0)
			return FALSE;
	return TRUE;
}

/*
 * configure_computers:
 *
 * What computers may do on this server, from server.computers.*: the
 * runtimes it allows and the capabilities it grants.  crispy (native,
 * unsandboxed) needs server.computers.crispy_enabled, and in single-player
 * (an integrated server: it has an owner) client.computers.crispy_enabled
 * too, since the client's own config started the server.
 */
static void
configure_computers(
	CraftServer *self
){
	CraftComputerLimits *l = &self->computer_limits;
	g_autofree gchar *def = craft_config_get_string(self->config, "server.computers.default_runtime");
	g_autofree gchar *shared = craft_config_get_string(self->config, "server.computers.capabilities.shared_fs.directory");
	gboolean crispy;

	memset(l, 0, sizeof(*l));
	l->instructions = (guint64)craft_config_get_int(self->config, "server.computers.instructions_per_tick");
	self->computer_region_budget_us = (gint64)craft_config_get_int(self->config, "server.computers.region_budget_ms") * 1000;
	l->needs_power = craft_config_get_boolean(self->config, "server.computers.need_power") &&
	                 craft_config_get_boolean(self->config, "server.power.enabled");
	l->memory = (gsize)craft_config_get_int(self->config, "server.computers.max_memory");
	l->disk = (gsize)craft_config_get_int(self->config, "server.computers.max_disk");
	l->shelf = (gsize)craft_config_get_int(self->config, "server.computers.shelf_bytes_per_gb");
	l->shelf_most = (gsize)craft_config_get_int(self->config, "server.computers.max_shelf");
	l->floppy = (gsize)craft_config_get_int(self->config, "server.computers.floppy_size");

	/* 1. runtimes */
	if (craft_config_get_boolean(self->config, "server.computers.lua_enabled"))
		l->runtimes |= CRAFT_COMPUTER_RUNTIME_LUA;
	if (craft_config_get_boolean(self->config, "server.computers.tallow_enabled"))
		l->runtimes |= CRAFT_COMPUTER_RUNTIME_TALLOW;
	crispy = craft_config_get_boolean(self->config, "server.computers.crispy_enabled");
	if (crispy && self->owner != NULL && !craft_config_get_boolean(self->config, "client.computers.crispy_enabled"))
	{
		g_message("crispy computers stay off: single-player needs client.computers.crispy_enabled as well");
		crispy = FALSE;
	}
	if (crispy)
	{
		l->runtimes |= CRAFT_COMPUTER_RUNTIME_CRISPY;
		g_warning("crispy computers are enabled: every player who can place a computer can run native code on this server");
	}
	l->default_runtime = craft_computer_runtime_from_string(def);
	if ((l->runtimes & l->default_runtime) == 0)
	{
		/* the default is not allowed: the first allowed one, Lua first */
		l->default_runtime = (l->runtimes & CRAFT_COMPUTER_RUNTIME_LUA) ? CRAFT_COMPUTER_RUNTIME_LUA :
		                     (l->runtimes & CRAFT_COMPUTER_RUNTIME_TALLOW) ? CRAFT_COMPUTER_RUNTIME_TALLOW :
		                     CRAFT_COMPUTER_RUNTIME_CRISPY;
	}
	self->computers_enabled = craft_config_get_boolean(self->config, "server.computers.enabled") && l->runtimes != 0;
	self->crispy_computers = (self->computers_enabled && (l->runtimes & CRAFT_COMPUTER_RUNTIME_CRISPY) != 0);

	/* 2. capabilities */
	l->real_time_clock = craft_config_get_boolean(self->config, "server.computers.capabilities.real_time_clock.enabled");
	if (craft_config_get_boolean(self->config, "server.computers.capabilities.shared_fs.enabled") &&
	    !shared_dir_ok(shared))
		g_warning("server.computers.capabilities.shared_fs.directory \"%s\" is not a plain name of its own "
		          "in the world directory: no shared folder", shared != NULL ? shared : "");
	else if (craft_config_get_boolean(self->config, "server.computers.capabilities.shared_fs.enabled"))
	{
		g_free(self->computer_shared_dir);
		self->computer_shared_dir = g_build_filename(self->world_dir, shared, NULL);
		l->shared_dir = self->computer_shared_dir;
		l->shared_max = (gsize)craft_config_get_int(self->config, "server.computers.capabilities.shared_fs.max_size");
	}
	g_free(self->computer_native_cache);
	self->computer_native_cache = g_build_filename(g_get_user_cache_dir(), "librecraft", "computers", NULL);
	l->native_cache = self->computer_native_cache;
}

/*
 * reply:
 *
 * Answers a command: to the player who typed it, or the console.
 */
static void
reply(
	CraftServer    *self,
	CraftSession   *to,
	const gchar *format,
	...
) G_GNUC_PRINTF(3, 4);

static void
reply(
	CraftServer    *self,
	CraftSession   *to,
	const gchar *format,
	...
){
	va_list args;
	g_autofree gchar *text = NULL;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	/* a command from the web portal: its answer goes back to the page */
	if (to == NULL && self->capture != NULL)
		g_string_append_printf(self->capture, "%s\n", text);
	else if (to == NULL)
		g_print("%s\n", text);
	else
		craft_session_send(to, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
}

/* the server of this process (0.44): block entities' window and computer
 * callbacks, which get no tick context, reach the research tree through it */
static CraftServer *default_server = NULL;

/**
 * craft_server_get_default: (skip)
 *
 * Returns: (transfer none) (nullable): the running server of this process
 */
CraftServer *
craft_server_get_default(void)
{
	return default_server;
}

/**
 * craft_server_reply: (skip)
 * @self: the server
 * @to: (nullable): the player who typed the command, or %NULL: the console
 *   (or the portal page that sent it)
 * @text: the answer
 *
 * Global tick: a command's answer (for commands handled in other files).
 */
void
craft_server_reply(
	CraftServer  *self,
	CraftSession *to,
	const gchar  *text
){
	reply(self, to, "%s", text);
}

/* ── world files ─────────────────────────────────────────────────────── */

/*
 * copy_file:
 *
 * Copies @src to @dst when they differ (editor sidecars).
 */
static void
copy_file(
	const gchar *src,
	const gchar *dst
){
	g_autofree gchar *data = NULL;
	gsize len;

	if (src == NULL || !g_file_get_contents(src, &data, &len, NULL))
		return;
	g_file_set_contents(dst, data, (gssize)len, NULL);
}

/*
 * write_editor_files:
 *
 * Makes the world directory a libregnum voxel world lrgeditor opens:
 * world.rvworld (blocks, recipe, seed, the region directory the server
 * writes) and world.rlevel (a level with one voxel-world node), with
 * copies of the block registry and recipe beside them so the editor needs
 * nothing from the game's install.
 */
static void
write_editor_files(
	CraftServer *self
){
	g_autofree gchar *dir = g_build_filename(self->world_dir, "editor", NULL);
	g_autofree gchar *blocks_src = g_build_filename(craft_get_data_dir(), "blocks.yaml", NULL);
	g_autofree gchar *blocks_dst = g_build_filename(dir, "blocks.yaml", NULL);
	const gchar *recipe = craft_world_generator_get_recipe_path(self->generator);
	g_autofree gchar *recipe_dst = NULL;
	g_autofree gchar *rvworld = NULL;
	g_autofree gchar *rvworld_path = g_build_filename(self->world_dir, "world.rvworld", NULL);
	g_autofree gchar *rlevel = NULL;
	g_autofree gchar *rlevel_path = g_build_filename(self->world_dir, "world.rlevel", NULL);
	g_autofree gchar *recipe_line = NULL;

	g_mkdir_with_parents(dir, 0755);
	copy_file(blocks_src, blocks_dst);
	/* an overworld's untouched chunks come from the game's own generator:
	 * the editor module registers it as `librecraft` (libregnum 0.24) */
	if (recipe != NULL && !g_str_has_suffix(recipe, ".rvgen"))
		recipe_line = g_strdup("generator: librecraft\n");
	else if (recipe != NULL)
	{
		g_autofree gchar *base = g_path_get_basename(recipe);

		recipe_dst = g_build_filename(dir, base, NULL);
		copy_file(recipe, recipe_dst);
		recipe_line = g_strdup_printf("recipe: editor/%s\n", base);
	}
	rvworld = g_strdup_printf(
		"# Written by librecraft: open world.rlevel with lrgeditor (or the\n"
		"# lrgeditor-librecraft wrapper) to edit this world in bulk.  Stop the\n"
		"# server first: a running server holds session.lock and overwrites\n"
		"# edited regions.\n"
		"rvworld: 1\n"
		"blocks: editor/blocks.yaml\n"
		"%s"
		"seed: %u\n"
		"regions: regions\n"
		"voxel-size: 1.0\n"
		"load-radius: 8\n"
		"height-range: [%d, %d]\n"
		"lighting: true\n"
		"save-id: %s\n",
		recipe_line != NULL ? recipe_line : "", self->level->seed,
		MAX(EDITOR_HEIGHT_RANGE_LOW, self->level->min_y >> CRAFT_CHUNK_SHIFT),
		MIN(EDITOR_HEIGHT_RANGE_HIGH, self->level->max_y >> CRAFT_CHUNK_SHIFT), "overworld");
	g_file_set_contents(rvworld_path, rvworld, -1, NULL);
	rlevel = g_strdup_printf(
		"# Written by librecraft: the world as an lrgeditor level.\n"
		"type: level\n"
		"name: \"%s\"\n"
		"default_view: 3d\n"
		"nodes:\n"
		"  - name: Overworld\n"
		"    guid: 1c000000-0000-4000-8000-000000000001\n"
		"    visual:\n"
		"      kind: voxel-world\n"
		"      asset: world.rvworld\n"
		"  - name: Spawn\n"
		"    guid: 1c000000-0000-4000-8000-000000000002\n"
		"    transform:\n"
		"      location: [%.1f, %.1f, %.1f]\n",
		self->level->name, self->level->spawn[0], self->level->spawn[1], self->level->spawn[2]);
	g_file_set_contents(rlevel_path, rlevel, -1, NULL);
}

/* what a player's first day needs is about: trees, grass, animals */
static gboolean
kind_biome(
	const gchar *name
){
	/* (not the deep forest: under its roof no animal lives) */
	static const gchar *const kind[] = { "plains", "forest", "birch_forest", "flower_field", "savanna", NULL };

	return name != NULL && g_strv_contains(kind, name);
}

/*
 * kind_ground:
 *
 * Whether a column is a good place to begin (0.97): green land, not far above
 * the sea, level enough all round to walk away from in any direction, with
 * trees within sight.
 */
static gboolean
kind_ground(
	CraftServer *self,
	gint         x,
	gint         z,
	gint         sea_level
){
	gint h = craft_world_generator_surface_height(self->generator, x, z);
	gint k;
	guint woods = 0;
	guint grass = 0;

	if (!kind_biome(craft_world_generator_biome_at(self->generator, x, z)) || h < sea_level + 2 || h > sea_level + 50)
		return FALSE;
	for (k = 0; k < 24; k++)
	{
		gdouble a = (k % 8) * G_PI / 4.0;
		gint r = 12 * (1 + k / 8);
		gint px = x + (gint)lrint(cos(a) * r);
		gint pz = z + (gint)lrint(sin(a) * r);
		const gchar *biome = craft_world_generator_biome_at(self->generator, px, pz);

		if (!craft_world_generator_is_land(self->generator, px, pz) ||
		    ABS(craft_world_generator_surface_height(self->generator, px, pz) - h) > 4 + r / 4)
			return FALSE;
		woods += (biome != NULL && strstr(biome, "forest") != NULL) ? 1 : 0;
	}
	/* (plains have a tree here and there: a wood within a minute's walk will do;
	 * and open grass within that, where animals graze) */
	for (k = 0; k < 16; k++)
	{
		gdouble a = k * G_PI / 8.0;
		const gchar *biome = craft_world_generator_biome_at(self->generator, x + (gint)(cos(a) * 110.0), z + (gint)(sin(a) * 110.0));

		woods += (biome != NULL && (strstr(biome, "forest") != NULL || strcmp(biome, "savanna") == 0)) ? 1 : 0;
		grass += (biome != NULL && (strcmp(biome, "plains") == 0 || strcmp(biome, "flower_field") == 0 || strcmp(biome, "savanna") == 0)) ? 1 : 0;
	}
	return woods > 0 && grass > 1;
}

/*
 * find_spawn:
 *
 * A dry column near 0,0 for a new world's spawn: the first one, walking
 * outward, whose terrain is above sea level.  In the open country of the
 * overworlds a kind one is looked for first (0.97): a new world put its player
 * on a snowed-in peak with cliffs all round.
 */
static void
find_spawn(
	CraftServer *self,
	gint      sea_level
){
	gint r;
	/* well inside the border: whoever stands outside it cannot take a step */
	gint most = MIN(1600, (gint)MIN(self->level->border, 100000) - 128 -
	                      (gint)craft_config_get_int(self->config, "server.world.spawn_radius"));

	if (craft_world_generator_city_cell(self->generator) == 0 && g_str_has_prefix(craft_world_generator_get_kind(self->generator), "overworld"))
		for (r = 0; r <= most; r += 40)
		{
			gint n = MAX(1, r / 8);
			gint k;

			for (k = 0; k < n; k++)
			{
				gdouble a = (gdouble)k / n * 2.0 * G_PI;
				gint x = (gint)lrint(cos(a) * r);
				gint z = (gint)lrint(sin(a) * r);

				if (kind_ground(self, x, z, sea_level))
				{
					self->level->spawn[0] = x + 0.5;
					self->level->spawn[1] = MIN(craft_world_generator_surface_height(self->generator, x, z) + 2, self->level->max_y);
					self->level->spawn[2] = z + 0.5;
					return;
				}
			}
		}

	for (r = 0; r <= 512; r += 8)
	{
		gint k;

		for (k = 0; k < MAX(1, r); k++)
		{
			gdouble a = (gdouble)k / MAX(1, r) * 2.0 * G_PI;
			gint x = (gint)lrint(cos(a) * r);
			gint z = (gint)lrint(sin(a) * r);
			gint h = craft_world_generator_surface_height(self->generator, x, z);

			if (craft_world_generator_is_land(self->generator, x, z) && h >= sea_level)
			{
				self->level->spawn[0] = x + 0.5;
				self->level->spawn[1] = MIN(h + 2, self->level->max_y);
				self->level->spawn[2] = z + 0.5;
				return;
			}
		}
	}
	self->level->spawn[1] = sea_level + 2;
}

/*
 * open_world:
 *
 * Loads level.yaml, or creates a new world from the configuration.
 */
static gboolean
open_world(
	CraftServer  *self,
	GError   **error
){
	g_autofree gchar *level_path = g_build_filename(self->world_dir, "level.yaml", NULL);
	g_autofree gchar *regions = g_build_filename(self->world_dir, "regions", NULL);
	gboolean fresh;

	if (g_mkdir_with_parents(self->world_dir, 0755) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create %s: %s", self->world_dir, g_strerror(errno));
		return FALSE;
	}
	self->lock_fd = craft_world_lock_acquire(self->world_dir, error);
	if (self->lock_fd < 0)
		return FALSE;
	self->registry = craft_blocks_load(NULL, error);
	if (self->registry == NULL)
		return FALSE;
	self->parts = craft_parts_new(self->registry);
	craft_wrecks_init(self);
	self->items = craft_item_registry_load(self->registry, NULL, error);
	if (self->items == NULL)
		return FALSE;
	/* which mods there are: some of their data is read with the game's below */
	if (!craft_server_mods_discover(self, error))
		return FALSE;
	self->materials = craft_material_table_load(self->registry, self->items, NULL, error);
	if (self->materials == NULL)
		return FALSE;
	self->refining = craft_refining_table_load(NULL, error);
	if (self->refining == NULL)
		return FALSE;
	craft_nature_lookup(self);
	/* crops (0.42) */
	self->crops = craft_crop_table_load(NULL, self->registry, self->items, error);
	if (self->crops == NULL)
		return FALSE;
	self->farming.water = lrg_voxel_block_registry_lookup(self->registry, "water");
	self->farming.heater = lrg_voxel_block_registry_lookup(self->registry, "greenhouse_heater");
	craft_weather_lookup(self);
	/* oil on the ground (0.46): after the weather (oil burns) */
	if (!craft_spills_init(self, error))
		return FALSE;
	/* the air (0.47) */
	if (!craft_pollution_init(self, error))
		return FALSE;
	/* track and trains (0.48) */
	if (!craft_railway_init(self, error))
		return FALSE;
	/* reactors and radiation (0.49) */
	craft_nuclear_init(self);
	craft_space_init(self);
	craft_ships_init(self);
	craft_grid_store_init(self);
	craft_bodies_init(self);
	craft_party_init(self);
	/* accounts and the ledger (0.50) */
	craft_economy_init(self);
	craft_jobs_init(self);
	craft_rent_init(self);
	craft_weather_configure(self);
	self->daylight_cycle = craft_config_get_boolean(self->config, "server.world.daylight_cycle");
	if (!craft_nature_init(self, error))
		return FALSE;
	if (!craft_trade_init(self, error))
		return FALSE;
	craft_fluids_init(self);
	craft_grid_init(self);
	craft_power_init(self);
	craft_quests_init(self);
	if (!craft_vehicles_init(self, error))
		return FALSE;
	craft_animals_init(self);
	craft_claims_init(self);
	if (!craft_robots_init(self, error))
		return FALSE;
	/* combat and the workshop (0.41) */
	self->combat = craft_combat_table_load(NULL, self->items, error);
	if (self->combat == NULL)
		return FALSE;
	/* how loud it all is (0.94) */
	if (!craft_gplstone_init(self, error))
		return FALSE;
	if (!craft_ears_init(self, error))
		return FALSE;
	if (!craft_gases_init(self, error))
		return FALSE;
	/* the grid inventory's sizes and containers (0.55) */
	self->gear = craft_gear_table_load(NULL, self->items, error);
	if (self->gear == NULL)
		return FALSE;
	/* racks, servers and coolers (0.83): before the service that adds them up */
	{
		g_autoptr(CraftComputeTable) racks = craft_compute_table_load(NULL, self->items, self->registry, error);

		if (racks == NULL)
			return FALSE;
		craft_rack_set_table(racks);
		craft_let_init(self);
		craft_outages_init(self);
		craft_talk_init(self);
		if (!craft_customers_init(self, error))
			return FALSE;
		if (!craft_librecoin_init(self, error))
			return FALSE;
		if (!craft_dealers_init(self, error))
			return FALSE;
		craft_compute_init(self);
		craft_internet_init(self);
		if (!craft_ai_init(self, error))
			return FALSE;
	}
	self->processing = craft_processing_table_load(NULL, self->items, error);
	if (self->processing == NULL)
		return FALSE;
	craft_processing_table_set_default(self->processing);
	/* people and factions (0.57): read once, then read-only */
	craft_people_init(self);
	craft_residents_init(self);
	/* the hideout (0.59) */
	craft_hideout_init(self);
	craft_combat_table_set_default(self->combat);
	self->firearms = craft_config_get_boolean(self->config, "server.combat.firearms");
	self->fouling = craft_config_get_double(self->config, "server.combat.fouling");
	self->net = craft_net_new();
	g_mutex_init(&self->mars_lock);
	g_mutex_init(&self->computer_ids_lock);
	self->computer_ids = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	configure_computers(self);
	craft_computer_net_init(self);
	/* the mods run, and what they add joins the game's (the recipes, the
	 * loot, the world modes, ...: craft-mods-server.c) */
	if (!craft_server_mods_start(self, error))
		return FALSE;
	/* (every table is there: what has a block entity does not move, 0.126) */
	craft_pistons_init(self);
	fresh = !g_file_test(level_path, G_FILE_TEST_EXISTS);
	if (fresh)
	{
		g_autofree gchar *seed = craft_config_get_string(self->config, "server.world.seed");
		g_autofree gchar *gen = craft_config_get_string(self->config, "server.world.generator");
		g_autofree gchar *world_mode = craft_config_get_string(self->config, "server.world.mode");
		g_autofree gchar *mode = craft_config_get_string(self->config, "server.gameplay.default_gamemode");
		g_autofree gchar *diff = craft_config_get_string(self->config, "server.gameplay.difficulty");

		self->level = craft_level_info_new();
		g_free(self->level->name);
		self->level->name = g_path_get_basename(self->world_dir);
		self->level->seed = craft_world_seed_from_string(seed);
		g_free(self->level->generator);
		self->level->generator = g_strdup(gen);
		g_free(self->level->mode);
		self->level->mode = g_strdup(world_mode);
		/* heights snap to whole chunks */
		self->level->min_y = ((gint)craft_config_get_int(self->config, "server.world.min_y") >> CRAFT_CHUNK_SHIFT)
		                     << CRAFT_CHUNK_SHIFT;
		self->level->max_y = (((gint)craft_config_get_int(self->config, "server.world.max_y") >> CRAFT_CHUNK_SHIFT)
		                      << CRAFT_CHUNK_SHIFT) + CRAFT_CHUNK_SIZE - 1;
		self->level->border = (gint)craft_config_get_int(self->config, "server.world.border");
		craft_game_mode_from_string(mode, &self->level->game_mode);
		craft_difficulty_from_string(diff, &self->level->difficulty);
		self->level->hardcore = craft_config_get_boolean(self->config, "server.gameplay.hardcore");
		/* the title menu's New World screen chose these instead */
		if (self->new_level != NULL)
		{
			if (self->new_level->name != NULL && *self->new_level->name != '\0')
			{
				g_free(self->level->name);
				self->level->name = g_strdup(self->new_level->name);
			}
			self->level->seed = self->new_level->seed;
			if (self->new_level->generator != NULL)
			{
				g_free(self->level->generator);
				self->level->generator = g_strdup(self->new_level->generator);
			}
			if (self->new_level->mode != NULL && *self->new_level->mode != '\0')
			{
				g_free(self->level->mode);
				self->level->mode = g_strdup(self->new_level->mode);
			}
			self->level->game_mode = self->new_level->game_mode;
			self->level->difficulty = self->new_level->difficulty;
			self->level->hardcore = self->new_level->hardcore;
			/* (0.120) this one was forgotten: a train world made with the
			 * horde off was followed by one all the same */
			self->level->pursuit = self->new_level->pursuit;
		}
	}
	else
	{
		g_autoptr(CraftWorldUpgrader) upgrader = craft_world_upgrader_new_default();
		g_autofree gchar *backup_dir = craft_config_get_string(self->config, "server.world.backup_directory");
		g_autofree gchar *backup = NULL;

		/* an older save format is backed up and converted before anything reads it */
		craft_world_upgrader_set_backup_dir(upgrader, backup_dir);
		if (!craft_world_upgrader_upgrade(upgrader, self->world_dir, &backup, error))
			return FALSE;
		if (backup != NULL)
			g_message("upgraded %s to world format %u; the old world is in %s", self->world_dir,
			          (guint)CRAFT_WORLD_FORMAT_VERSION, backup);
		self->level = craft_level_info_load(level_path, error);
		if (self->level == NULL)
			return FALSE;
	}

	/* the world mode (0.54): resolved and running before anything uses it; a new
	 * world whose generator is "mode" takes the mode's */
	if (!craft_server_mode_start(self, fresh, error))
		return FALSE;
	/* a new world keeps its own copy of the mods' buildings and places
	 * (0.81): its ground stays the same whatever becomes of the mods */
	if (fresh && !craft_server_mods_make_world(self, error))
		return FALSE;
	self->generator = craft_world_generator_new_for_world(self->registry, self->level->generator, self->level->seed,
	                                         self->level->min_y, self->level->max_y, self->world_dir, error);
	if (self->generator == NULL)
		return FALSE;
	if (fresh)
	{
		find_spawn(self, (gint)craft_config_get_int(self->config, "server.world.sea_level"));
		if (!craft_level_info_save(self->level, level_path, error))
			return FALSE;
		g_message("created world \"%s\" (seed %u, %s, y %d..%d)", self->level->name, self->level->seed,
		          self->level->generator, self->level->min_y, self->level->max_y);
	}
	if (!craft_grid_load_oil(self, error))
		return FALSE;
	if (!craft_net_load(self, error))
		return FALSE;
	if (!craft_vehicles_load(self, error))
		return FALSE;
	/* the tech tree and who has researched what (0.44) */
	if (!craft_progression_init(self, error) || !craft_progression_load(self, fresh, error))
		return FALSE;
	if (!craft_spills_load(self, error))
		return FALSE;
	if (!craft_pollution_load(self, error))
		return FALSE;
	if (!craft_railway_load(self, error))
		return FALSE;
	if (!craft_economy_load(self, error))
		return FALSE;
	if (!craft_mars_base_load(self, error))
		return FALSE;
	if (!craft_ships_load(self, error))
		return FALSE;
	default_server = self;
	if (!craft_claims_load(self, error))
		return FALSE;
	/* (0.55) what is in containers not worn, and bodies */
	if (!craft_grid_store_load(self, error) || !craft_bodies_load(self, error) || !craft_lying_load(self, error) || !craft_party_load(self, error) ||
	    !craft_compute_load(self, error) || !craft_internet_load(self, error) ||
	    !craft_ai_load(self, error))
		return FALSE;
	craft_talk_load(self);
	/* (0.57) compounds cleared, and when */
	craft_people_load_settlements(self, self->world_dir);
	craft_residents_load(self);
	craft_territory_init(self);
	craft_hideout_load(self, self->world_dir);
	if (!craft_animals_load(self, error))
		return FALSE;
	if (!craft_robots_load(self, error))
		return FALSE;
	self->store = lrg_voxel_region_store_new(regions);
	/* region files name their blocks: a changed block list (mods) is remapped by name on load */
	lrg_voxel_region_store_set_registry(self->store, self->registry);
	{
		g_autofree gchar *block_data = g_build_filename(self->world_dir, "blockdata", NULL);

		self->block_data = craft_block_data_store_new(block_data);
	}
	write_editor_files(self);
	return TRUE;
}

/*
 * save_world:
 *
 * Copies every modified chunk into the region store (the store copies
 * them, so the shards may change right after), then writes the region
 * files (on the I/O pool, or here when @wait), the level and the players.
 * Runs on the global tick, while no region ticks.
 */
static void
save_world(
	CraftServer *self,
	gboolean  wait
){
	g_autofree gchar *level_path = g_build_filename(self->world_dir, "level.yaml", NULL);
	g_autoptr(GError) error = NULL;
	GHashTableIter iter;
	gpointer value;
	GPtrArray *items;
	guint saved;
	guint i;

	/* the last save: everybody gets out first, as if they had left, so that
	 * nobody is written down in mid-air in a lander (0.79) */
	if (wait)
	{
		craft_railway_halt(self);
		g_hash_table_iter_init(&iter, self->sessions);
		while (g_hash_table_iter_next(&iter, NULL, &value))
		{
			CraftSession *s = value;

			if (s->region != NULL)
				craft_vehicles_session_left(self, s->region, s);
		}
	}

	/*
	 * The tick only copies each edited chunk (a palette copy, no
	 * serialising or compressing) and takes its block data; the I/O thread
	 * does the rest and reports a failed store.
	 */
	items = g_ptr_array_new();
	saved = 0;
	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);
		g_autoptr(GArray) mod = NULL;
		guint j;

		/* chunks with moving fluid are saved too: it keeps moving after a restart */
		craft_fluids_mark_awake_chunks(self, r);
		mod = lrg_voxel_world_get_modified_chunks(r->world);

		for (j = 0; j + 2 < mod->len; j += 3)
		{
			gint cx = g_array_index(mod, gint, j);
			gint cy = g_array_index(mod, gint, j + 1);
			gint cz = g_array_index(mod, gint, j + 2);
			g_autoptr(LrgVoxelChunk) copy = lrg_voxel_chunk_copy(lrg_voxel_world_get_chunk(r->world, cx, cy, cz));

			g_ptr_array_add(items, save_item_new(cx, cy, cz, copy, craft_region_chunk_data(self, r, cx, cy, cz, FALSE)));
			lrg_voxel_world_set_chunk_modified(r->world, cx, cy, cz, FALSE);
			if (lrg_voxel_world_has_chunk(r->world, cx, cy, cz))
				craft_fluids_chunk_was_saved(lrg_voxel_world_get_chunk(r->world, cx, cy, cz));
			saved++;
		}
	}
	queue_saves(self, items, wait);

	craft_grid_save_oil(self);
	craft_net_save(self);
	craft_vehicles_save(self);
	craft_robots_save(self);
	craft_animals_save(self);
	craft_grid_store_save(self);
	craft_bodies_save(self);
	craft_lying_save(self);
	craft_party_save(self);
	craft_compute_save(self);
	craft_internet_save(self);
	craft_ai_save(self);
	craft_talk_save(self);
	if (self->world_dir != NULL)
	{
		craft_people_save(self, self->world_dir);
		craft_residents_save(self);
		craft_territory_save(self);
		craft_hideout_save(self, self->world_dir);
	}
	craft_claims_save(self);
	craft_progression_save(self);
	craft_spills_save(self);
	craft_pollution_save(self);
	craft_railway_save(self);
	craft_economy_save(self);
	craft_ships_save(self);
	g_mutex_lock(&self->level_lock);
	if (!craft_level_info_save(self->level, level_path, &error))
		g_warning("saving %s: %s", level_path, error != NULL ? error->message : "?");
	g_mutex_unlock(&self->level_lock);
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		craft_car_room_note(self, value);
		craft_session_save(value, self->world_dir, self->items);
	}
	g_debug("saved %u chunks", saved);
}

/*
 * unload_chunk:
 *
 * Drops a chunk from its shard, storing it first when modified.
 */
static void
unload_chunk(
	CraftServer     *self,
	CraftTickRegion *region,
	gint          cx,
	gint          cy,
	gint          cz
){
	g_autoptr(GVariant) data = craft_region_chunk_data(self, region, cx, cy, cz, TRUE);

	/* block data changes mark the chunk modified, so this covers them, and
	 * fluid still moving in it is block data too; the chunk leaves the
	 * shard, so the save keeps it instead of a copy */
	if (lrg_voxel_world_is_chunk_modified(region->world, cx, cy, cz) || data != NULL)
	{
		GPtrArray *items = g_ptr_array_new();

		g_ptr_array_add(items, save_item_new(cx, cy, cz, lrg_voxel_world_get_chunk(region->world, cx, cy, cz),
		                                     g_steal_pointer(&data)));
		queue_saves(self, items, FALSE);
	}
	lrg_voxel_world_remove_chunk(region->world, cx, cy, cz);
}

/* ── regrouping regions ──────────────────────────────────────────────── */

/* union-find over section keys */
typedef struct
{
	GHashTable *parent;  /* gint64* → gint64* (both owned by keys table) */
} UnionFind;

static gint64 *
uf_find(
	UnionFind *uf,
	gint64    *k
){
	gint64 *p = g_hash_table_lookup(uf->parent, k);

	while (p != k)
	{
		gint64 *pp = g_hash_table_lookup(uf->parent, p);

		/* path halving */
		g_hash_table_insert(uf->parent, k, pp);
		k = pp;
		p = g_hash_table_lookup(uf->parent, k);
	}
	return k;
}

static void
uf_union(
	UnionFind *uf,
	gint64    *a,
	gint64    *b
){
	gint64 *ra = uf_find(uf, a);
	gint64 *rb = uf_find(uf, b);

	if (ra != rb)
		g_hash_table_insert(uf->parent, (*ra < *rb) ? rb : ra, (*ra < *rb) ? ra : rb);
}

/*
 * move_chunks:
 *
 * Sweeps a region's shard after sections changed owners: chunks whose
 * section another region owns now move there (an O(1) pointer move that
 * keeps the modified flag), chunks of sections nobody wants are saved and
 * unloaded.
 */
static void
move_chunks(
	CraftServer     *self,
	CraftTickRegion *from
){
	g_autoptr(GArray) coords = lrg_voxel_world_get_chunk_coords(from->world);
	guint i;

	for (i = 0; i + 2 < coords->len; i += 3)
	{
		gint cx = g_array_index(coords, gint, i);
		gint cy = g_array_index(coords, gint, i + 1);
		gint cz = g_array_index(coords, gint, i + 2);
		gint64 skey = craft_server_section_of_chunk(self, cx, cz);
		CraftTickRegion *owner = g_hash_table_lookup(self->section_owner, &skey);

		if (owner == from)
			continue;
		if (owner == NULL)
		{
			unload_chunk(self, from, cx, cy, cz);
			continue;
		}
		{
			g_autoptr(LrgVoxelChunk) chunk = g_object_ref(lrg_voxel_world_get_chunk(from->world, cx, cy, cz));
			gboolean modified = lrg_voxel_world_is_chunk_modified(from->world, cx, cy, cz);
			g_autoptr(GVariant) data = craft_region_chunk_data(self, from, cx, cy, cz, TRUE);

			lrg_voxel_world_insert_chunk(owner->world, cx, cy, cz, chunk);
			if (modified)
				lrg_voxel_world_set_chunk_modified(owner->world, cx, cy, cz, TRUE);
			lrg_voxel_world_remove_chunk(from->world, cx, cy, cz);
			craft_region_add_chunk_data(self, owner, data);
			craft_fluids_chunk_arrived(self, owner, cx, cy, cz);
		}
	}
}

/*
 * regroup:
 *
 * Recomputes which sections are wanted, groups them into regions (keeping
 * each existing region where it has the most sections, so shards move as
 * little as possible), moves or unloads chunks whose section changed, and
 * assigns every player to the region of the section it stands in.
 */
static void
regroup(
	CraftServer *self
){
	gint64 now = g_get_monotonic_time();
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	GHashTable *wanted;
	UnionFind uf;
	GHashTable *components;
	GHashTable *dirty;
	gint sr = (self->view_h + self->section_size - 1) / self->section_size + 1;
	guint i;

	/* 1. sections in some player's view are wanted now */
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;
		CraftChunkPos c;
		gint sx0;
		gint sz0;
		gint dx;
		gint dz;

		craft_chunk_pos_from_block((gint)floor(s->pos[0]), 0, (gint)floor(s->pos[2]), &c);
		craft_server_section_unpack(craft_server_section_of_chunk(self, c.x, c.z), &sx0, &sz0);
		for (dz = -sr; dz <= sr; dz++)
		{
			for (dx = -sr; dx <= sr; dx++)
			{
				gint64 key = craft_server_section_key(sx0 + dx, sz0 + dz);
				gint64 *t = g_hash_table_lookup(self->section_seen, &key);

				if (t == NULL)
					g_hash_table_insert(self->section_seen, g_memdup2(&key, sizeof(key)),
					                    g_memdup2(&now, sizeof(now)));
				else
					*t = now;
			}
		}
	}

	/* ...and around every powered chunk loader (0.27) */
	craft_net_loaders_wanted(self, self->section_seen, now);
	/* ...and every powered datacenter (0.83) */
	craft_compute_sites_wanted(self, self->section_seen, now);

	/* 2. ...and stay wanted for the unload delay after the last look */
	wanted = g_hash_table_new(g_int64_hash, g_int64_equal);
	g_hash_table_iter_init(&iter, self->section_seen);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		if (now - *(gint64 *)v > self->unload_delay_us)
			g_hash_table_iter_remove(&iter);
		else
			g_hash_table_add(wanted, k);
	}

	/* 3. connect wanted sections within merge_radius of each other */
	uf.parent = g_hash_table_new(g_int64_hash, g_int64_equal);
	g_hash_table_iter_init(&iter, wanted);
	while (g_hash_table_iter_next(&iter, &k, NULL))
		g_hash_table_insert(uf.parent, k, k);
	g_hash_table_iter_init(&iter, wanted);
	while (g_hash_table_iter_next(&iter, &k, NULL))
	{
		gint sx;
		gint sz;
		gint dx;
		gint dz;

		craft_server_section_unpack(*(gint64 *)k, &sx, &sz);
		for (dz = -self->merge_radius; dz <= self->merge_radius; dz++)
		{
			for (dx = 0; dx <= self->merge_radius; dx++)
			{
				gint64 nkey;
				gpointer nk;

				if (dx == 0 && dz <= 0)
					continue;
				nkey = craft_server_section_key(sx + dx, sz + dz);
				if (g_hash_table_lookup_extended(wanted, &nkey, &nk, NULL))
					uf_union(&uf, k, nk);
			}
		}
	}
	components = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)g_ptr_array_unref);
	g_hash_table_iter_init(&iter, wanted);
	while (g_hash_table_iter_next(&iter, &k, NULL))
	{
		gint64 *root = uf_find(&uf, k);
		GPtrArray *members = g_hash_table_lookup(components, root);

		if (members == NULL)
		{
			members = g_ptr_array_new();
			g_hash_table_insert(components, root, members);
		}
		g_ptr_array_add(members, k);
	}

	/* 4. each component keeps the unclaimed region owning most of it */
	dirty = g_hash_table_new(g_direct_hash, g_direct_equal);
	for (i = 0; i < self->regions->len; i++)
		((CraftTickRegion *)g_ptr_array_index(self->regions, i))->claimed = FALSE;
	g_hash_table_iter_init(&iter, components);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		GPtrArray *members = v;
		GHashTable *votes = g_hash_table_new(g_direct_hash, g_direct_equal);
		CraftTickRegion *best = NULL;
		guint best_votes = 0;
		GHashTableIter vi;
		gpointer vr;
		gpointer vc;
		guint m;

		for (m = 0; m < members->len; m++)
		{
			CraftTickRegion *o = g_hash_table_lookup(self->section_owner, g_ptr_array_index(members, m));

			if (o != NULL && !o->claimed)
				g_hash_table_insert(votes, o,
				                    GUINT_TO_POINTER(GPOINTER_TO_UINT(g_hash_table_lookup(votes, o)) + 1));
		}
		g_hash_table_iter_init(&vi, votes);
		while (g_hash_table_iter_next(&vi, &vr, &vc))
		{
			if (GPOINTER_TO_UINT(vc) > best_votes ||
			    (GPOINTER_TO_UINT(vc) == best_votes && best != NULL && ((CraftTickRegion *)vr)->id < best->id))
			{
				best = vr;
				best_votes = GPOINTER_TO_UINT(vc);
			}
		}
		g_hash_table_unref(votes);
		if (best == NULL)
		{
			best = craft_tick_region_new(++self->next_region_id, self->registry);
			best->server = self;
			g_ptr_array_add(self->regions, best);
		}
		best->claimed = TRUE;

		for (m = 0; m < members->len; m++)
		{
			gint64 *key = g_ptr_array_index(members, m);
			CraftTickRegion *old = g_hash_table_lookup(self->section_owner, key);

			if (old == best)
				continue;
			if (old != NULL)
			{
				g_hash_table_remove(old->sections, key);
				g_hash_table_add(dirty, old);
			}
			g_hash_table_insert(self->section_owner, g_memdup2(key, sizeof(gint64)), best);
			g_hash_table_add(best->sections, g_memdup2(key, sizeof(gint64)));
		}
	}

	/* 5. sections nobody wants any more lose their owner */
	g_hash_table_iter_init(&iter, self->section_owner);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		if (!g_hash_table_contains(wanted, k))
		{
			g_hash_table_remove(((CraftTickRegion *)v)->sections, k);
			g_hash_table_add(dirty, v);
			g_hash_table_iter_remove(&iter);
		}
	}

	/* 6. regions that lost sections hand their chunks on or unload them */
	g_hash_table_iter_init(&iter, dirty);
	while (g_hash_table_iter_next(&iter, &k, NULL))
		move_chunks(self, k);

	/* 7a. entities belong to the region of the section they are in */
	{
		g_autoptr(GPtrArray) all = g_ptr_array_new_with_free_func(g_object_unref);
		g_autoptr(GHashTable) vehicle_owner = g_hash_table_new(g_direct_hash, g_direct_equal);   /* id → region */
		guint pass;

		for (i = 0; i < self->regions->len; i++)
		{
			CraftTickRegion *r = g_ptr_array_index(self->regions, i);

			while (r->entities->len > 0)
				g_ptr_array_add(all, g_ptr_array_steal_index_fast(r->entities, r->entities->len - 1));
		}
		/* two passes: everything but hitched trailers, then hitched trailers,
		 * which go where their tug went (0.33: they tick together) */
		for (pass = 0; pass < 2; pass++)
		for (i = 0; i < all->len; i++)
		{
			CraftEntity *e = g_ptr_array_index(all, i);
			gdouble p[3];
			CraftChunkPos c;
			gint64 skey;
			CraftTickRegion *owner;
			gboolean hitched = CRAFT_IS_VEHICLE(e) && craft_vehicle_get_towed_by(CRAFT_VEHICLE(e)) != 0;

			if ((pass == 0) == hitched)
				continue;
			craft_entity_get_position(e, p);
			craft_chunk_pos_from_block((gint)floor(p[0]), 0, (gint)floor(p[2]), &c);
			skey = craft_server_section_of_chunk(self, c.x, c.z);
			owner = g_hash_table_lookup(self->section_owner, &skey);
			/* a driven vehicle goes where its driver goes (they tick together) */
			if (CRAFT_IS_VEHICLE(e) && craft_vehicle_get_rider(CRAFT_VEHICLE(e), 0) != 0)
			{
				CraftSession *d = g_hash_table_lookup(self->sessions,
				                                      GUINT_TO_POINTER(craft_vehicle_get_rider(CRAFT_VEHICLE(e), 0)));

				/* the region the driver is about to be in (sessions are placed
				 * by their own position, after this) */
				if (d != NULL)
				{
					CraftChunkPos dc;
					gint64 dkey;
					CraftTickRegion *dr;

					craft_chunk_pos_from_block((gint)floor(d->pos[0]), 0, (gint)floor(d->pos[2]), &dc);
					dkey = craft_server_section_of_chunk(self, dc.x, dc.z);
					dr = g_hash_table_lookup(self->section_owner, &dkey);
					if (dr != NULL)
						owner = dr;
				}
			}
			if (hitched)
			{
				CraftTickRegion *tr = g_hash_table_lookup(vehicle_owner,
				                                          GUINT_TO_POINTER(craft_vehicle_get_towed_by(CRAFT_VEHICLE(e))));

				if (tr != NULL)
					owner = tr;
			}
			if (craft_entity_is_removed(e))
				continue;
			if (owner != NULL && CRAFT_IS_VEHICLE(e))
				g_hash_table_insert(vehicle_owner, GUINT_TO_POINTER(craft_entity_get_id(e)), owner);
			if (owner != NULL)
				g_ptr_array_add(owner->entities, g_object_ref(e));
			/* nobody near: a vehicle is parked (saved) until its area loads
			 * again; anything else despawns */
			else if (CRAFT_IS_VEHICLE(e))
				craft_vehicles_park(self, CRAFT_VEHICLE(e));
			/* a robot (0.40) too: parked, its program stopped, until its area is back */
			else if (CRAFT_IS_ROBOT(e))
				craft_robots_park(self, CRAFT_ROBOT(e));
			/* a tame animal (0.42) too; a wild one goes */
			else if (CRAFT_IS_ANIMAL(e))
				craft_animals_park(self, CRAFT_ANIMAL(e));
			/* a body (0.55) too, until its area is back */
			else if (CRAFT_IS_BODY(e))
				craft_bodies_park(self, CRAFT_BODY(e));
			/* what lies on the ground (0.97) too: its time stands still */
			else if (CRAFT_IS_ITEM_ENTITY(e))
				craft_lying_park(self, CRAFT_ITEM_ENTITY(e));
		}
		/* and parked vehicles and robots whose area is back return to it */
		craft_vehicles_unpark(self);
		craft_robots_unpark(self);
		craft_animals_unpark(self);
		craft_bodies_unpark(self);
		craft_lying_unpark(self);
		craft_robots_count(self);
	}

	/* 7. regions left with no section are gone (their chunks moved or saved) */
	for (i = 0; i < self->regions->len;)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);

		if (g_hash_table_size(r->sections) == 0)
		{
			/* the array owns its regions: removing frees it */
			g_ptr_array_remove_index_fast(self->regions, i);
		}
		else
		{
			g_ptr_array_set_size(r->sessions, 0);
			i++;
		}
	}

	/* 8. players tick with the region of the section they stand in */
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;
		CraftChunkPos c;
		gint64 skey;

		craft_chunk_pos_from_block((gint)floor(s->pos[0]), 0, (gint)floor(s->pos[2]), &c);
		skey = craft_server_section_of_chunk(self, c.x, c.z);
		s->region = g_hash_table_lookup(self->section_owner, &skey);
		if (s->region != NULL)
			g_ptr_array_add(s->region->sessions, s);
	}

	/* 9. seats and riders agree again (a driver's vehicle came along; a
	 * passenger left in another region, a wreck or a parked one is let go) */
	craft_vehicles_reconcile(self);

	g_hash_table_unref(dirty);
	g_hash_table_unref(components);
	g_hash_table_unref(uf.parent);
	g_hash_table_unref(wanted);
}

/*
 * deliver_chunks:
 *
 * Hands chunks the workers finished to the region that owns their
 * section now; ones nobody wants any more are dropped.
 */
static void
deliver_chunks(
	CraftServer *self
){
	ChunkResult *r;
	GQueue later = G_QUEUE_INIT;
	guint held = g_queue_get_length(self->held_chunks);

	/* first what waited for a busy region, then what the workers finished */
	while ((r = (held > 0) ? g_queue_pop_head(self->held_chunks) : g_async_queue_try_pop(self->loaded)) != NULL)
	{
		CraftChunkPos p;
		gint64 skey;
		CraftTickRegion *owner;

		if (held > 0)
			held--;
		craft_chunk_pos_from_key(r->key, &p);
		skey = craft_server_section_of_chunk(self, p.x, p.z);
		owner = g_hash_table_lookup(self->section_owner, &skey);
		/* a region in a late tick owns its shard: the chunk waits for it */
		if (owner != NULL && r->chunk != NULL && !region_idle(self, owner))
		{
			g_queue_push_tail(&later, r);
			continue;
		}
		g_mutex_lock(&self->pending_lock);
		g_hash_table_remove(self->pending, &r->key);
		g_mutex_unlock(&self->pending_lock);
		if (owner != NULL && r->chunk != NULL && !lrg_voxel_world_has_chunk(owner->world, p.x, p.y, p.z))
		{
			if (r->from_disk)
				craft_fluids_chunk_was_saved(r->chunk);
			lrg_voxel_world_insert_chunk(owner->world, p.x, p.y, p.z, r->chunk);
			/* (saved as it is now, not mended again every time) */
			if (r->mended)
				lrg_voxel_world_set_chunk_modified(owner->world, p.x, p.y, p.z, TRUE);
			craft_region_add_chunk_data(self, owner, r->block_data);
			craft_fluids_chunk_arrived(self, owner, p.x, p.y, p.z);
			craft_parts_chunk_arrived(self, owner, p.x, p.y, p.z);
			craft_wrecks_chunk_arrived(self, owner, p.x, p.y, p.z);
			craft_internet_chunk_arrived(self, r->chunk, p.x, p.y, p.z);
		}
		chunk_result_free(r);
	}
	while ((r = g_queue_pop_head(&later)) != NULL)
		g_queue_push_tail(self->held_chunks, r);
}

/* ── players joining and leaving ─────────────────────────────────────── */

/*
 * valid_name:
 *
 * 3 to 16 ASCII letters, digits or underscores: safe in file names and
 * unambiguous in chat.
 */
static gboolean
valid_name(
	const gchar *name
){
	gsize len = strlen(name);
	gsize i;

	if (len < 3 || len > 16)
		return FALSE;
	for (i = 0; i < len; i++)
	{
		if (!g_ascii_isalnum(name[i]) && name[i] != '_')
			return FALSE;
	}
	return TRUE;
}

static CraftSession *
find_session_by_name(
	CraftServer    *self,
	const gchar *name
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		if (g_ascii_strcasecmp(((CraftSession *)v)->name, name) == 0)
			return v;
	}
	return NULL;
}

/**
 * craft_server_find_session: (skip)
 * @self: the server (global tick)
 * @name: a player's name
 *
 * Returns: (transfer none) (nullable): their session while they are on
 */
CraftSession *
craft_server_find_session(
	CraftServer *self,
	const gchar *name
){
	return (name != NULL) ? find_session_by_name(self, name) : NULL;
}

static gboolean
in_list(
	CraftConfig    *config,
	const gchar *key,
	const gchar *name
){
	g_auto(GStrv) list = craft_config_get_string_list(config, key);
	guint i;

	for (i = 0; list[i] != NULL; i++)
	{
		if (g_ascii_strcasecmp(list[i], name) == 0)
			return TRUE;
	}
	return FALSE;
}

/*
 * accept_player:
 *
 * A HELLO passed: create the session, restore the player or put it at
 * spawn, and send the welcome.  Its region is assigned by the next regroup.
 */
static void
accept_player(
	CraftServer     *self,
	CraftConnection *conn,
	const gchar  *name
){
	CraftSession *s;
	GVariantBuilder b;
	g_auto(GStrv) names = craft_blocks_get_names(self->registry);
	g_auto(GStrv) item_names = craft_item_registry_get_names(self->items);
	g_autofree gchar *motd = craft_config_get_string(self->config, "server.motd");
	g_autofree gchar *line = NULL;
	gboolean first_time = FALSE;

	s = craft_session_new(craft_server_next_id(self), conn, name);
	/* the server's view until the client sends VIEW_DISTANCE */
	s->view_h = self->view_h;
	s->view_v = self->view_v;
	craft_player_init(self, s);
	first_time = !craft_session_load(s, self->world_dir, self->items);
	if (first_time)
	{
		gint r = (gint)craft_config_get_int(self->config, "server.world.spawn_radius");
		gint dx = (r > 0) ? g_random_int_range(-r, r + 1) : 0;
		gint dz = (r > 0) ? g_random_int_range(-r, r + 1) : 0;
		gint x = (gint)floor(self->level->spawn[0]) + dx;
		gint z = (gint)floor(self->level->spawn[2]) + dz;
		gint h = craft_world_generator_surface_height(self->generator, x, z);

		/* a random column near spawn, standing on its terrain (or the spawn's height if lower) */
		s->pos[0] = x + 0.5;
		s->pos[1] = MIN(MAX((gdouble)h + 2.0, self->level->spawn[1]), (gdouble)self->level->max_y);
		s->pos[2] = z + 0.5;
		s->mode = self->level->game_mode;
		s->placed_ticks = 10 * MAX(self->tick_rate, 1u);
	}
	/* (0.96) their world is still loading: nobody shoots at them meanwhile */
	craft_player_shelter(self, s, FALSE);
	s->op = (self->owner != NULL && g_ascii_strcasecmp(self->owner, name) == 0) ||
	        in_list(self->config, "server.access.operators", name);

	g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&b, "{sv}", "player-id", g_variant_new_uint32(s->id));
	g_variant_builder_add(&b, "{sv}", "blocks", g_variant_new_strv((const gchar * const *)names, -1));
	g_variant_builder_add(&b, "{sv}", "items", g_variant_new_strv((const gchar * const *)item_names, -1));
	g_variant_builder_add(&b, "{sv}", "min-y", g_variant_new_int32(self->level->min_y));
	g_variant_builder_add(&b, "{sv}", "max-y", g_variant_new_int32(self->level->max_y));
	g_variant_builder_add(&b, "{sv}", "border", g_variant_new_int32(self->level->border));
	g_variant_builder_add(&b, "{sv}", "spawn", g_variant_new("(ddd)", s->pos[0], s->pos[1], s->pos[2]));
	g_variant_builder_add(&b, "{sv}", "gamemode", g_variant_new_string(craft_game_mode_to_string(s->mode)));
	g_variant_builder_add(&b, "{sv}", "motd", g_variant_new_string(motd));
	g_variant_builder_add(&b, "{sv}", "view-distance", g_variant_new_uint32((guint32)self->view_h));
	g_variant_builder_add(&b, "{sv}", "crispy-computers",
	                      g_variant_new_boolean(self->crispy_computers));
	g_variant_builder_add(&b, "{sv}", "difficulty", g_variant_new_string(craft_difficulty_to_string(self->level->difficulty)));
	/* (0.54) the world mode, for the client's menus and HUD */
	if (craft_server_mode_settings(self) != NULL)
	{
		const CraftWorldModeSettings *ms = craft_server_mode_settings(self);

		g_variant_builder_add(&b, "{sv}", "world-mode", g_variant_new_string(ms->name));
		g_variant_builder_add(&b, "{sv}", "world-mode-label", g_variant_new_string(ms->label));
		g_variant_builder_add(&b, "{sv}", "needs-water", g_variant_new_boolean(ms->need_water));
		g_variant_builder_add(&b, "{sv}", "needs-warmth", g_variant_new_boolean(ms->need_warmth));
	}
	g_variant_builder_add(&b, "{sv}", "mods",
	                      self->mods != NULL ? craft_mod_host_describe_shared(self->mods)
	                                         : g_variant_new_array(G_VARIANT_TYPE("(ss)"), NULL, 0));
	/* whose train cars the server's table has: a client must have the same */
	g_variant_builder_add(&b, "{sv}", "mod-stock", craft_server_mods_describe_stock(self));
	g_variant_builder_add(&b, "{sv}", "mods-required",
	                      g_variant_new_boolean(craft_config_get_boolean(self->config, "server.mods.require_matching_client_mods")));
	craft_usable_describe(self, &b);
	craft_session_send(s, craft_packet_new(CRAFT_PACKET_WELCOME, g_variant_builder_end(&b)));
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_TIME, "(t)", self->level->time));
	/* the recipe book (0.45): the whole index, serialized once and shared
	 * by every session (the index is read-only after loading) */
	if (self->recipes_wire != NULL)
	{
		craft_session_send(s, craft_packet_new(CRAFT_PACKET_RECIPES, g_variant_new("(@" CRAFT_RECIPE_INDEX_VARIANT_TYPE ")",
		                                                                            self->recipes_wire)));
	}
	/* the overhead wires (0.36): every span, then only when they change */
	{
		GVariant *spans = craft_net_spans(self, FALSE);

		if (spans != NULL)
		{
			craft_session_send(s, craft_packet_new(CRAFT_PACKET_WIRES, spans));
			g_variant_unref(spans);
		}
	}
	/* the railway (0.48): every piece of track and every signal */
	craft_railway_session_joined(self, s);
	memcpy(s->joined_at, s->pos, sizeof s->joined_at);
	s->joined_ticks = 60;
	/* the inventory and health go out on the player's first region tick */
	s->inv_dirty = TRUE;
	s->health_dirty = TRUE;
	g_hash_table_insert(self->sessions, GUINT_TO_POINTER(s->id), s);

	line = g_strdup_printf("%s joined the game", name);
	broadcast_chat(self, line);
	/* the world mode (0.54): its intro, and a first-timer's kit; (0.55) the secure container */
	craft_server_mode_player_joined(self, s, first_time);
	craft_grid_inv_give_secure(self, s);
	craft_guide_player_joined(self, s, first_time);
	craft_party_player_joined(self, s);
	g_signal_emit(self, signals[SIGNAL_PLAYER_JOINED], 0, name);
}

/* ── authentication ──────────────────────────────────────────────────── */

/* the longest public key line (key type, base64, comment) a client may offer */
#define MAX_AUTH_LINE (4096)

/* a connection that was sent a challenge and is offering keys */
typedef struct
{
	gchar   *name;      /* the player name from its HELLO */
	GBytes  *nonce;     /* the challenge it signs */
	guint    attempts;  /* keys offered so far */
} AuthWait;

static void
auth_wait_free(
	gpointer data
){
	AuthWait *w = data;

	g_free(w->name);
	g_bytes_unref(w->nonce);
	g_free(w);
}

/*
 * config_relative_path:
 *
 * @file as given, or (relative) beside the configuration file (the
 * working directory without one).
 */
static gchar *
config_relative_path(
	CraftServer *self,
	const gchar *file
){
	const gchar *config_path = craft_config_get_path(self->config);
	g_autofree gchar *dir = NULL;

	if (file == NULL || file[0] == '\0')
		return NULL;
	if (g_path_is_absolute(file))
		return g_strdup(file);
	dir = (config_path != NULL) ? g_path_get_dirname(config_path) : g_get_current_dir();
	return g_build_filename(dir, file, NULL);
}

/*
 * setup_auth:
 *
 * server.access.auth: the methods, the authorized keys and the address
 * list, as an LrgAuthPolicy (libregnum) the global tick uses.  A method
 * or address that does not parse stops the server: an operator who meant
 * to lock it down must not find it open.
 */
static gboolean
setup_auth(
	CraftServer  *self,
	GError      **error
){
	g_auto(GStrv) methods = craft_config_get_string_list(self->config, "server.access.auth.methods");
	g_auto(GStrv) addresses = craft_config_get_string_list(self->config, "server.access.auth.allowed_addresses");
	g_autofree gchar *joined = g_strjoinv(",", methods);
	g_autofree gchar *file = craft_config_get_string(self->config, "server.access.auth.authorized_keys");
	g_autoptr(LrgAuthAuthorizedKeys) keys = lrg_auth_authorized_keys_new();
	g_autoptr(GError) local = NULL;
	LrgAuthMethods m;
	GPtrArray *skipped;
	guint i;

	if (!lrg_auth_methods_from_string(joined, &m, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "server.access.auth.methods: %s", local->message);
		return FALSE;
	}
	self->auth = lrg_auth_policy_new(m);
	for (i = 0; addresses[i] != NULL; i++)
	{
		if (addresses[i][0] == '\0')
			continue;
		if (!lrg_auth_policy_add_address(self->auth, addresses[i], &local))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "server.access.auth.allowed_addresses: %s",
			            local->message);
			return FALSE;
		}
	}
	self->auth_keys_path = config_relative_path(self, file);
	if (self->auth_keys_path != NULL &&
	    !lrg_auth_authorized_keys_load_file(keys, self->auth_keys_path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "server.access.auth.authorized_keys: %s", local->message);
		return FALSE;
	}
	skipped = lrg_auth_authorized_keys_get_skipped(keys);
	for (i = 0; i < skipped->len; i++)
		g_warning("%s: %s (skipped)", self->auth_keys_path, (const gchar *)g_ptr_array_index(skipped, i));
	lrg_auth_policy_set_authorized_keys(self->auth, keys);
	self->auth_max_attempts = (guint)craft_config_get_int(self->config, "server.access.auth.max_attempts");
	{
		g_auto(GStrv) names = craft_config_get_string_list(self->config, "server.access.auth.server_names");
		guint n;

		g_clear_pointer(&self->auth_server_names, g_strfreev);
		self->auth_server_names = g_new0(gchar *, (names != NULL ? g_strv_length(names) : 0) + 1);
		{
			guint kept = 0;

			for (n = 0; names != NULL && names[n] != NULL; n++)
			{
				gchar *normal = craft_auth_host_of_address(names[n]);

				/*
				 * Fix: CWE-1286 - a name that normalises to nothing (".", "[]")
				 * would admit every client whose own text has no host; and
				 * skipping it could leave the list empty, which accepts any
				 * name.  A bad entry stops the server, as a bad address does.
				 */
				if (normal[0] == '\0')
				{
					g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG,
					            "server.access.auth.server_names: \"%s\" is not a server name", names[n]);
					g_free(normal);
					return FALSE;
				}
				self->auth_server_names[kept++] = normal;
			}
			n = kept;
		}
		if (n == 0 && lrg_auth_policy_wants_key(self->auth, "0.0.0.0"))
			g_message("warning: server.access.auth.server_names is empty: key signatures are not tied to this server's "
			          "name, so a server your players also join could relay their keys here");
	}

	if (m & LRG_AUTH_METHOD_NONE)
		g_message("auth: none (anyone may join)");
	else
		g_message("auth: %s%s%s (%u key%s in %s, %u address%s)", (m & LRG_AUTH_METHOD_KEY) ? "key" : "",
		          (m & LRG_AUTH_METHOD_KEY) && (m & LRG_AUTH_METHOD_ADDRESS) ? ", " : "",
		          (m & LRG_AUTH_METHOD_ADDRESS) ? "address" : "", lrg_auth_authorized_keys_get_n_entries(keys),
		          lrg_auth_authorized_keys_get_n_entries(keys) == 1 ? "" : "s",
		          self->auth_keys_path != NULL ? self->auth_keys_path : "(none)",
		          lrg_auth_policy_get_n_addresses(self->auth), lrg_auth_policy_get_n_addresses(self->auth) == 1 ? "" : "es");
	return TRUE;
}

/*
 * admission_refusal:
 *
 * Why @name may not join right now (taken, full, not whitelisted), or
 * %NULL.  Checked at the hello and again once a key is accepted (a
 * player may have joined under the name meanwhile).
 */
static const gchar *
admission_refusal(
	CraftServer *self,
	const gchar *name
){
	if (find_session_by_name(self, name) != NULL)
		return "a player with that name is already online";
	if (g_hash_table_size(self->sessions) >= self->max_players)
		return "the server is full";
	if (craft_config_get_boolean(self->config, "server.access.whitelist_enabled") &&
	    !in_list(self->config, "server.access.whitelist", name) && g_strcmp0(self->owner, name) != 0)
		return "you are not on the whitelist";
	return NULL;
}

/*
 * check_offered_key:
 *
 * An AUTH_KEY from a challenged connection.  Returns TRUE when it let the
 * player in; otherwise either tells the client to try its next key or
 * sets @out_refuse once its attempts are used up.
 */
static gboolean
check_offered_key(
	CraftServer   *self,
	CraftConnection *c,
	AuthWait      *wait,
	CraftPacket   *packet,
	const gchar  **out_refuse
){
	g_autoptr(GVariant) sig_v = NULL;
	g_autoptr(GBytes) signature = NULL;
	g_autoptr(LrgAuthKey) key = NULL;
	g_autofree gchar *fp = NULL;
	const gchar *line = NULL;
	const gchar *claimed = NULL;
	const gchar *signed_host = NULL;
	g_autofree gchar *host = NULL;
	g_autofree gchar *context = NULL;
	LrgAuthResult result;
	guint left;

	g_variant_get(craft_packet_get_body(packet), "(&s@ay&s&s)", &line, &sig_v, &claimed, &signed_host);
	host = craft_auth_host_of_address(signed_host);
	/* the host is never empty when names are set (see setup_auth()), so "" never matches */
	/*
	 * Fix: CWE-294 Authentication Bypass by Capture-replay (a relay): a
	 * server a player joined could pass this server's challenge on and
	 * forward the player's signature, joining here as them.  The player
	 * signs the name they dialed; a signature for a name this server does
	 * not answer to is refused before it is checked.
	 */
	if (self->auth_server_names != NULL && self->auth_server_names[0] != NULL &&
	    !g_strv_contains((const gchar * const *)self->auth_server_names, host))
	{
		/* the name is the client's text: not logged (CWE-117) */
		g_message("%s offered a key signed for another server's name from %s", wait->name,
		          craft_connection_get_description(c));
		*out_refuse = "your key was signed for another server's name (were you sent here through another server?)";
		return FALSE;
	}
	context = craft_auth_context_for_host(host);
	signature = g_variant_get_data_as_bytes(sig_v);
	/*
	 * Fix: CWE-400 (resource exhaustion): a pre-login client may send packets up to
	 * CRAFT_PACKET_MAX_SIZE; a public key line is ~100 bytes, so a long one is
	 * rejected before any base64 decoding or copying.
	 */
	if (strlen(line) > MAX_AUTH_LINE)
		result = LRG_AUTH_RESULT_MALFORMED;
	else
		result = lrg_auth_policy_check_key(self->auth, context, wait->nonce, wait->name, line, signature, &key);
	fp = (key != NULL) ? lrg_auth_key_get_fingerprint(key) : g_strdup("?");
	if (result == LRG_AUTH_RESULT_ACCEPTED)
	{
		g_message("%s proved their key %s (%s) from %s", wait->name, fp,
		          lrg_auth_key_get_comment(key) != NULL ? lrg_auth_key_get_comment(key) : "no comment",
		          craft_connection_get_description(c));
		return TRUE;
	}
	wait->attempts++;
	g_message("%s offered key %s from %s: %s", wait->name, fp, craft_connection_get_description(c),
	          lrg_auth_result_to_string(result));
	if (wait->attempts >= self->auth_max_attempts)
	{
		*out_refuse = "none of your keys is accepted here";
		return FALSE;
	}
	left = self->auth_max_attempts - wait->attempts;
	craft_connection_send(c, craft_packet_new_printf(CRAFT_PACKET_AUTH_REFUSED, "(us)", left,
	                                                 "this key is not accepted"));
	return FALSE;
}

/*
 * pump_handshakes:
 *
 * New connections: a HELLO (version, name, room on the server), then the
 * auth policy: the single-player host, a listed address or a server open
 * to all is in at once; otherwise, if keys are taken, the connection gets
 * a challenge and offers keys (AUTH_KEY) until one is accepted or its
 * attempts run out.  Everything in HANDSHAKE_TIMEOUT_US.
 */
static void
pump_handshakes(
	CraftServer *self
){
	CraftConnection *conn;
	gint64 now = g_get_monotonic_time();
	guint i;

	while ((conn = g_async_queue_try_pop(self->incoming)) != NULL)
	{
		g_ptr_array_add(self->handshakes, conn);
		g_hash_table_insert(self->handshake_started, conn, g_memdup2(&now, sizeof(now)));
	}
	for (i = 0; i < self->handshakes->len;)
	{
		CraftConnection *c = g_ptr_array_index(self->handshakes, i);
		AuthWait *wait = g_hash_table_lookup(self->auth_waits, c);
		g_autoptr(CraftPacket) packet = craft_connection_receive(c, 0);
		const gchar *refuse = NULL;
		g_autofree gchar *refuse_owned = NULL;
		g_autofree gchar *name = NULL;
		guint version;

		if (packet == NULL)
		{
			gint64 *started = g_hash_table_lookup(self->handshake_started, c);

			if (craft_connection_is_closed(c))
				refuse = "closed";
			else if (now - *started > HANDSHAKE_TIMEOUT_US)
				refuse = "handshake timed out";
			else
			{
				i++;
				continue;
			}
		}
		else if (wait != NULL)
		{
			/* challenged: only keys now */
			if (craft_packet_get_packet_type(packet) != CRAFT_PACKET_AUTH_KEY)
				refuse = "expected a key";
			else if (check_offered_key(self, c, wait, packet, &refuse))
				name = g_strdup(wait->name);
			else if (refuse == NULL)
			{
				i++;
				continue;
			}
		}
		else if (craft_packet_get_packet_type(packet) != CRAFT_PACKET_HELLO)
		{
			refuse = "expected a hello";
		}
		else
		{
			const gchar *hello_name = NULL;

			g_variant_get(craft_packet_get_body(packet), "(u&s&s)", &version, &hello_name, NULL);
			if (version != CRAFT_PROTOCOL_VERSION)
				refuse = refuse_owned = g_strdup_printf("protocol version %u, this server speaks %u",
				                                        version, CRAFT_PROTOCOL_VERSION);
			else if (!valid_name(hello_name))
				refuse = "names are 3 to 16 letters, digits or underscores";
			else
				refuse = admission_refusal(self, hello_name);
			if (refuse == NULL)
			{
				const gchar *address = craft_connection_get_peer_address(c);

				/*
				 * The in-process host is always in, and only it.  Fix: CWE-287 / CWE-636
				 * (fail open): a missing peer address used to mean "the host", so a remote
				 * connection whose address could not be read (a socket that is not an
				 * inet socket, one already reset) skipped authentication.  The host is
				 * now recognised by its type; anything else without an address is
				 * judged as "unknown", which no address list matches.
				 */
				if (CRAFT_IS_LOCAL_CONNECTION(c) ||
				    lrg_auth_policy_allows_address(self->auth, address != NULL ? address : "unknown"))
					name = g_strdup(hello_name);
				else if (lrg_auth_policy_wants_key(self->auth, address != NULL ? address : "unknown"))
				{
					AuthWait *w = g_new0(AuthWait, 1);
					g_autoptr(GBytes) nonce = lrg_auth_new_nonce();

					w->name = g_strdup(hello_name);
					w->nonce = g_bytes_ref(nonce);
					g_hash_table_insert(self->auth_waits, c, w);
					craft_connection_send(c, craft_packet_new_printf(CRAFT_PACKET_AUTH_CHALLENGE, "(@ays)",
						g_variant_new_from_bytes(G_VARIANT_TYPE_BYTESTRING, nonce, TRUE), CRAFT_AUTH_CONTEXT));
					i++;
					continue;
				}
				else
				{
					refuse = "this server admits listed addresses only";
				}
			}
		}

		/* in by key: someone may have taken the name or the last slot meanwhile */
		if (refuse == NULL && name != NULL && wait != NULL)
			refuse = admission_refusal(self, name);

		g_ptr_array_remove_index(self->handshakes, i);
		g_hash_table_remove(self->auth_waits, c);
		if (refuse == NULL)
			accept_player(self, c, name);
		else
		{
			g_message("refused %s: %s", craft_connection_get_description(c), refuse);
			craft_connection_close(c, refuse);
		}
		g_hash_table_remove(self->handshake_started, c);
		g_object_unref(c);
	}
}

/*
 * drop_players:
 *
 * Removes sessions a region marked (or whose connection closed): saves
 * them, tells everyone, frees them.
 */
static void
drop_players(
	CraftServer *self
){
	GHashTableIter iter;
	gpointer v;
	GPtrArray *gone = g_ptr_array_new();
	guint i;

	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;

		if (s->kick != NULL || craft_connection_is_closed(s->conn))
			g_ptr_array_add(gone, s);
	}
	for (i = 0; i < gone->len; i++)
	{
		CraftSession *s = g_ptr_array_index(gone, i);
		g_autofree gchar *line = g_strdup_printf("%s left the game", s->name);
		g_autofree gchar *name = g_strdup(s->name);
		GHashTableIter vi;
		gpointer ov;

		g_hash_table_steal(self->sessions, GUINT_TO_POINTER(s->id));
		/* what was in the crafting grid or on the cursor goes back first */
		/* (0.121) which car of a train they were in, while they are */
		craft_car_room_note(self, s);
		if (s->region != NULL)
		{
			craft_player_return_grid(self, s->region, s);
			/* their seat is free again */
			craft_vehicles_session_left(self, s->region, s);
		}
		/* a train's seat too (0.48) */
		craft_railway_session_left(self, s);
		/* its pocket computer stops and lets its id go, region or not */
		craft_pocket_session_left(self, s);
		craft_session_save(s, self->world_dir, self->items);
		/* (0.78) what they took from the board or gave it must not be in both
		 * files, or in neither, if the server dies before the next save */
		if (s->board_moved)
			self->save_soon = TRUE;
		/* (nor what they took from the ground or left on it; but nearly
		 * everybody did, so that one waits longer) */
		else if (s->ground_moved)
			self->save_later = TRUE;
		g_message("%s left (%s)", s->name, s->kick != NULL ? s->kick : "disconnected");
		/* anyone who could see it is told it is gone */
		g_hash_table_iter_init(&vi, self->sessions);
		while (g_hash_table_iter_next(&vi, NULL, &ov))
		{
			CraftSession *o = ov;

			if (g_hash_table_remove(o->visible, GUINT_TO_POINTER(s->id)))
				craft_session_send(o, craft_packet_new_printf(CRAFT_PACKET_PLAYER_REMOVE, "(u)", s->id));
		}
		if (s->region != NULL)
			g_ptr_array_remove(s->region->sessions, s);
		craft_session_free(s);
		broadcast_chat(self, line);
		g_signal_emit(self, signals[SIGNAL_PLAYER_LEFT], 0, name);
	}
	g_ptr_array_unref(gone);
}

/* ── chat and commands ───────────────────────────────────────────────── */

static void
set_game_mode(
	CraftServer    *self,
	CraftSession   *target,
	CraftGameMode   mode
){
	(void)self;
	target->mode = mode;
	craft_session_send(target, craft_packet_new_printf(CRAFT_PACKET_GAME_MODE, "(s)", craft_game_mode_to_string(mode)));
}

static void
teleport(
	CraftSession *s,
	gdouble    x,
	gdouble    y,
	gdouble    z
){
	s->pos[0] = x;
	s->pos[1] = y;
	s->pos[2] = z;
	s->put_ticks = 0;
	s->put_room = 0;
	s->moved = TRUE;
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_TELEPORT, "(ddddd)", x, y, z, s->yaw, s->pitch));
}

/* out of whatever they ride, or it takes them back to it (0.97) */
static void
unseat(
	CraftServer  *self,
	CraftSession *s
){
	if (s->region != NULL && s->vehicle != 0)
		craft_vehicles_dismount(self, s->region, s);
	if (s->region != NULL && s->train != 0)
		(void)craft_railway_dismount(self, s->region, s);
}

/**
 * craft_server_teleport: (skip)
 * @s: a player
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Moves a player (and tells their client); the global tick regroups them
 * into the region there (0.59: hideout travel).
 */
void
craft_server_teleport(
	CraftSession *s,
	gdouble       x,
	gdouble       y,
	gdouble       z
){
	teleport(s, x, y, z);
}

/*
 * coordinate:
 *
 * A command coordinate: a number, or `~` / `~N` relative to @current.
 */
static gdouble
coordinate(
	const gchar *text,
	gdouble      current
){
	gdouble v;

	if (text[0] == '~')
		v = current + (text[1] != '\0' ? g_ascii_strtod(text + 1, NULL) : 0.0);
	else
		v = g_ascii_strtod(text, NULL);
	/* Fix: CWE-681/CWE-190 — callers floor this into a gint: NaN, inf or 1e300 ("/grow 1e300 0 0",
	 * "/fill ... nan") made that cast undefined and the fill volume maths overflow; clamp to a
	 * range whose span still fits a gint */
	if (v != v)
		return 0.0;
	return CLAMP(v, -1.0e9, 1.0e9);
}

/*
 * broadcast_time:
 *
 * Every client's clock follows the world's.
 */
static void
broadcast_time(
	CraftServer *self
){
	g_autoptr(CraftPacket) packet = craft_packet_new_printf(CRAFT_PACKET_TIME, "(t)", self->level->time);
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		craft_connection_send(((CraftSession *)v)->conn, packet);
}

/**
 * craft_server_broadcast_time: (skip)
 * @self: the server
 *
 * Tells every player the time of day (global tick only).
 */
void
craft_server_broadcast_time(
	CraftServer *self
){
	broadcast_time(self);
}

/* ── /portal: web portal accounts from the game ──────────────────────── */

/* an answer worked out on another thread, delivered by the global tick */
typedef struct
{
	guint  session_id;   /* 0: the console */
	gchar *text;
} LateReply;

static void
late_reply_free(
	gpointer data
){
	LateReply *r = data;

	g_free(r->text);
	g_free(r);
}

typedef struct
{
	CraftPortalAccounts *accounts;  /* (owned) */
	CraftPortal         *portal;    /* (owned) (nullable) told to end the account's old sign-ins */
	GAsyncQueue         *replies;   /* (owned) */
	guint                session_id;
	gchar               *name;
	CraftPortalRole      role;      /* NONE keeps an existing account's */
	gchar               *password;  /* wiped */
} PasswordJob;

static void
password_job_free(
	gpointer data
){
	PasswordJob *j = data;

	g_object_unref(j->accounts);
	g_clear_object(&j->portal);
	g_async_queue_unref(j->replies);
	g_free(j->name);
	if (j->password != NULL)
	{
		memset(j->password, 0, strlen(j->password));
		g_free(j->password);
	}
	g_free(j);
}

/* a worker thread: PBKDF2 is slow, the tick must not wait for it */
static void
password_job_run(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	PasswordJob *j = task_data;
	g_autoptr(GError) error = NULL;
	LateReply *r = g_new0(LateReply, 1);

	(void)source;
	(void)cancellable;
	r->session_id = j->session_id;
	if (craft_portal_accounts_set_password(j->accounts, j->name, j->role, j->password, &error))
	{
		r->text = g_strdup_printf("Web portal account %s saved (%s).", j->name,
		                          craft_portal_role_to_string(craft_portal_accounts_get_role(j->accounts, j->name)));
		/* Fix: CWE-613: sessions the old password made must not outlive it */
		if (j->portal != NULL)
			craft_portal_forget_sessions(j->portal, j->name);
	}
	else
		r->text = g_strdup_printf("Web portal: %s", error->message);
	g_async_queue_push(j->replies, r);
	g_task_return_boolean(task, TRUE);
}

static void
password_job_start(
	CraftServer     *self,
	CraftSession    *from,
	const gchar     *name,
	CraftPortalRole  role,
	const gchar     *password
){
	g_autoptr(GTask) task = g_task_new(NULL, NULL, NULL, NULL);
	PasswordJob *j = g_new0(PasswordJob, 1);

	j->accounts = g_object_ref(self->portal_accounts);
	j->portal = (self->portal != NULL) ? g_object_ref(self->portal) : NULL;
	j->replies = g_async_queue_ref(self->late_replies);
	j->session_id = (from != NULL) ? from->id : 0;
	j->name = g_strdup(name);
	j->role = role;
	j->password = g_strdup(password);
	g_task_set_task_data(task, j, password_job_free);
	g_task_run_in_thread(task, password_job_run);
}

/*
 * portal_command:
 *
 * /portal: players get a one-time sign-in code or set their own password;
 * operators (and the console) manage accounts.
 */
static void
portal_command(
	CraftServer  *self,
	CraftSession *from,
	gboolean      op,
	gint          argc,
	gchar       **argv
){
	const gchar *sub = (argc >= 2) ? argv[1] : "help";

	if (self->portal_accounts == NULL)
	{
		reply(self, from, "The web portal is off on this server (server.web.portal.enabled).");
		return;
	}
	if (g_strcmp0(sub, "code") == 0)
	{
		CraftPortalRole role;
		g_autofree gchar *code = NULL;

		if (from == NULL)
		{
			reply(self, from, "Only players get sign-in codes; on the console use /portal add.");
			return;
		}
		/*
		 * An account's role, or what the player is in game, but never more
		 * than the player is in game.  Fix: CWE-287 / CWE-269: a player's
		 * name is not authenticated (anyone may join under a name nobody
		 * is using), so a code must not hand a stranger who typed an
		 * administrator's name that administrator's portal role: it is
		 * capped at player unless this session really is an operator.
		 * The account's password sign-in still gives its full role.
		 */
		role = craft_portal_accounts_get_role(self->portal_accounts, from->name);
		if (role == CRAFT_PORTAL_ROLE_NONE)
			role = from->op ? CRAFT_PORTAL_ROLE_ADMIN : CRAFT_PORTAL_ROLE_PLAYER;
		else if (!from->op)
			role = MIN(role, CRAFT_PORTAL_ROLE_PLAYER);
		code = craft_portal_accounts_issue_code(self->portal_accounts, from->name, role);
		reply(self, from, "Web portal code for %s: %.5s-%s (one use, ten minutes)%s%s", from->name, code, code + 5,
		      self->portal_url != NULL ? ". Sign in at " : "", self->portal_url != NULL ? self->portal_url : "");
	}
	else if (g_strcmp0(sub, "password") == 0 && argc == 3)
	{
		if (from == NULL)
		{
			reply(self, from, "On the console use /portal add NAME ROLE PASSWORD.");
			return;
		}
		/*
		 * Fix: CWE-287 / CWE-620: only a new account is made from the game.
		 * Player names are not authenticated, so letting whoever joined
		 * under an existing account's name set its password would be an
		 * account takeover (and an administrator's, at that).  The owner
		 * changes it on the portal's Account page (which asks for the
		 * current password), or an operator uses /portal add.
		 */
		if (craft_portal_accounts_get_role(self->portal_accounts, from->name) != CRAFT_PORTAL_ROLE_NONE)
		{
			reply(self, from, "You have a web portal account already: change its password on the portal's Account "
			                  "page, or ask an operator (/portal add).");
			return;
		}
		password_job_start(self, from, from->name, from->op ? CRAFT_PORTAL_ROLE_ADMIN : CRAFT_PORTAL_ROLE_PLAYER,
		                   argv[2]);
		reply(self, from, "Setting your web portal password...");
	}
	else if (!op && g_strcmp0(sub, "help") != 0)
	{
		reply(self, from, "you need to be an operator for /portal %s", sub);
	}
	else if (g_strcmp0(sub, "users") == 0)
	{
		g_autoptr(GPtrArray) list = craft_portal_accounts_list(self->portal_accounts);
		guint i;

		reply(self, from, "%u web portal account%s:", list->len, list->len == 1 ? "" : "s");
		for (i = 0; i < list->len; i++)
		{
			CraftPortalAccountInfo *a = g_ptr_array_index(list, i);

			reply(self, from, "  %s (%s)", a->name, craft_portal_role_to_string(a->role));
		}
	}
	else if (g_strcmp0(sub, "add") == 0 && argc == 5)
	{
		CraftPortalRole role = craft_portal_role_from_string(argv[3]);

		if (role == CRAFT_PORTAL_ROLE_NONE || !craft_portal_account_name_valid(argv[2]))
		{
			reply(self, from, "usage: /portal add NAME viewer|player|admin PASSWORD");
			return;
		}
		password_job_start(self, from, argv[2], role, argv[4]);
		reply(self, from, "Saving the web portal account %s...", argv[2]);
	}
	else if (g_strcmp0(sub, "role") == 0 && argc == 4)
	{
		g_autoptr(GError) error = NULL;
		CraftPortalRole role = craft_portal_role_from_string(argv[3]);

		if (craft_portal_accounts_set_role(self->portal_accounts, argv[2], role, &error))
			reply(self, from, "%s is now %s on the web portal.", argv[2], craft_portal_role_to_string(role));
		else
			reply(self, from, "Web portal: %s", error->message);
	}
	else if (g_strcmp0(sub, "remove") == 0 && argc == 3)
	{
		g_autoptr(GError) error = NULL;

		if (craft_portal_accounts_remove(self->portal_accounts, argv[2], &error))
			reply(self, from, "Deleted the web portal account %s.", argv[2]);
		else
			reply(self, from, "Web portal: %s", error->message);
	}
	else if (g_strcmp0(sub, "setup") == 0)
	{
		g_autofree gchar *code = craft_portal_accounts_dup_setup_code(self->portal_accounts);

		if (code != NULL)
			reply(self, from, "Web portal setup code: %s (open /setup on the portal)", code);
		else
			reply(self, from, "The web portal has accounts already: sign in, or /portal add.");
	}
	else
	{
		reply(self, from, "/portal code (a one-time sign-in code), /portal password NEWPASSWORD%s",
		      op ? "; operators: /portal users, add NAME ROLE PASSWORD, role NAME ROLE, remove NAME, setup" : "");
	}
}

/* global tick: answers worked out elsewhere reach their player */
static void
pump_late_replies(
	CraftServer *self
){
	LateReply *r;

	if (self->late_replies == NULL)
		return;
	while ((r = g_async_queue_try_pop(self->late_replies)) != NULL)
	{
		CraftSession *to = (r->session_id != 0)
		                 ? g_hash_table_lookup(self->sessions, GUINT_TO_POINTER(r->session_id))
		                 : NULL;

		if (r->session_id == 0 || to != NULL)
			reply(self, to, "%s", r->text);
		late_reply_free(r);
	}
}

/*
 * auth_command:
 *
 * /auth (operators): how players get in, the listed keys, adding a key
 * (appended to the authorized_keys file, tied to a name) and reloading.
 */
static void
auth_command(
	CraftServer  *self,
	CraftSession *from,
	gint          argc,
	gchar       **argv
){
	LrgAuthAuthorizedKeys *keys = lrg_auth_policy_get_authorized_keys(self->auth);
	const gchar *sub = (argc >= 2) ? argv[1] : "";
	g_autoptr(GError) error = NULL;
	guint i;

	if (sub[0] == '\0')
	{
		LrgAuthMethods m = lrg_auth_policy_get_methods(self->auth);

		reply(self, from, "auth: %s%s%s%s%s; %u key%s, %u address%s listed (/auth keys, /auth add NAME KEY, /auth reload)",
		      (m & LRG_AUTH_METHOD_NONE) ? "none " : "", (m & LRG_AUTH_METHOD_KEY) ? "key " : "",
		      (m & LRG_AUTH_METHOD_ADDRESS) ? "address " : "", self->auth_keys_path != NULL ? "from " : "",
		      self->auth_keys_path != NULL ? self->auth_keys_path : "", lrg_auth_authorized_keys_get_n_entries(keys),
		      lrg_auth_authorized_keys_get_n_entries(keys) == 1 ? "" : "s", lrg_auth_policy_get_n_addresses(self->auth),
		      lrg_auth_policy_get_n_addresses(self->auth) == 1 ? "" : "es");
	}
	else if (g_strcmp0(sub, "keys") == 0)
	{
		lrg_auth_authorized_keys_reload_if_changed(keys, NULL);
		reply(self, from, "%u authorized key%s:", lrg_auth_authorized_keys_get_n_entries(keys),
		      lrg_auth_authorized_keys_get_n_entries(keys) == 1 ? "" : "s");
		for (i = 0; i < lrg_auth_authorized_keys_get_n_entries(keys); i++)
		{
			const gchar *who = NULL;
			LrgAuthKey *k = lrg_auth_authorized_keys_get_entry(keys, i, &who);
			g_autofree gchar *fp = lrg_auth_key_get_fingerprint(k);

			reply(self, from, "  %s  %s  %s", who != NULL ? who : "(any name)", fp,
			      lrg_auth_key_get_comment(k) != NULL ? lrg_auth_key_get_comment(k) : "");
		}
	}
	else if (g_strcmp0(sub, "reload") == 0)
	{
		if (self->auth_keys_path == NULL ||
		    !lrg_auth_authorized_keys_load_file(keys, self->auth_keys_path, &error))
			reply(self, from, "auth: %s", error != NULL ? error->message : "no authorized_keys file is set");
		else
			reply(self, from, "auth: %u keys from %s", lrg_auth_authorized_keys_get_n_entries(keys),
			      self->auth_keys_path);
	}
	else if (g_strcmp0(sub, "add") == 0 && argc >= 5)
	{
		g_autofree gchar *line = g_strjoinv(" ", argv + 3);
		g_autoptr(LrgAuthKey) key = NULL;
		g_autofree gchar *pub = NULL;
		g_autofree gchar *entry = NULL;
		g_autofree gchar *fp = NULL;
		g_autoptr(GFile) file = NULL;
		g_autoptr(GFileOutputStream) out = NULL;

		if (!valid_name(argv[2]))
		{
			reply(self, from, "auth: %s is not a player name", argv[2]);
			return;
		}
		key = lrg_auth_key_new_from_public_line(line, &error);
		if (key == NULL)
		{
			reply(self, from, "auth: %s", error->message);
			return;
		}
		if (self->auth_keys_path == NULL)
		{
			reply(self, from, "auth: server.access.auth.authorized_keys is empty");
			return;
		}
		/* appended, so the operator's comments and order stay */
		pub = lrg_auth_key_get_public_line(key);
		/*
		 * Fix: CWE-93 (line format): when the file's last line has no newline the
		 * entry would be glued onto it as that line's comment, and the new key
		 * would silently not be listed.  Start on a fresh line in that case.
		 * (@argv[2] is a validated player name and @pub is rebuilt from the parsed
		 * key with control characters stripped, so neither can carry a newline or
		 * a quote.)
		 */
		{
			g_autofree gchar *existing = NULL;
			gsize existing_len = 0;
			gboolean needs_newline;

			needs_newline = g_file_get_contents(self->auth_keys_path, &existing, &existing_len, NULL) &&
			                existing_len > 0 && existing[existing_len - 1] != '\n';
			entry = g_strdup_printf("%sname=\"%s\" %s\n", needs_newline ? "\n" : "", argv[2], pub);
		}
		file = g_file_new_for_path(self->auth_keys_path);
		out = g_file_append_to(file, G_FILE_CREATE_NONE, NULL, &error);
		if (out == NULL || !g_output_stream_write_all(G_OUTPUT_STREAM(out), entry, strlen(entry), NULL, NULL, &error) ||
		    !g_output_stream_close(G_OUTPUT_STREAM(out), NULL, &error))
		{
			reply(self, from, "auth: %s", error->message);
			return;
		}
		lrg_auth_authorized_keys_load_file(keys, self->auth_keys_path, NULL);
		fp = lrg_auth_key_get_fingerprint(key);
		reply(self, from, "auth: %s may join with %s", argv[2], fp);
	}
	else
	{
		reply(self, from, "usage: /auth, /auth keys, /auth reload, /auth add NAME ssh-ed25519 KEY [comment]");
	}
}

/* up to six items whose names have a word of @name in them, those with most of
 * its words first; NULL when there is none */
static gchar *
items_like(
	CraftServer *self,
	const gchar *name
){
	g_auto(GStrv) words = NULL;
	g_autofree gchar *lower = g_ascii_strdown(name, MIN((gssize)strlen(name), 48));
	g_autoptr(GString) out = g_string_new(NULL);
	guint found = 0;
	guint most;

	words = g_strsplit(lower, "_", 6);
	for (most = g_strv_length(words); most > 0 && found == 0; most--)
	{
		guint i;

		for (i = 1; i < craft_item_registry_get_count(self->items) && found < 6; i++)
		{
			const CraftItemDef *def = craft_item_registry_get(self->items, (guint16)i);
			guint n = 0;
			guint k;

			for (k = 0; def != NULL && def->name != NULL && words[k] != NULL; k++)
				n += (strlen(words[k]) > 2 && strstr(def->name, words[k]) != NULL) ? 1 : 0;
			if (n >= most)
				g_string_append_printf(out, "%s%s", found++ > 0 ? ", " : "", def->name);
		}
	}
	return (found > 0) ? g_string_free(g_steal_pointer(&out), FALSE) : NULL;
}

/*
 * run_command:
 *
 * The commands of a server: typed in chat with a leading `/`, or on the
 * dedicated server's console (@from NULL, always an operator).
 */
static void
run_command(
	CraftServer    *self,
	CraftSession   *from,
	const gchar *line
){
	g_auto(GStrv) argv = NULL;
	gint argc;
	gboolean op = (from == NULL) || from->op;
	const gchar *cmd;

	/* what is said to the party is not a command line: quotes, # and all (0.72) */
	if (from != NULL && (g_str_has_prefix(line, "/p ") || g_str_has_prefix(line, "p ")))
	{
		const gchar *text = strchr(line, ' ');

		while (*text == ' ')
			text++;
		if (*text != '\0' && !craft_party_say(self, from, text))
			reply(self, from, "You are in no party. /party invite PLAYER starts one.");
		return;
	}
	if (!g_shell_parse_argv(line, &argc, &argv, NULL) || argc == 0)
		return;
	cmd = argv[0][0] == '/' ? argv[0] + 1 : argv[0];

	if (g_strcmp0(cmd, "help") == 0)
	{
		g_auto(GStrv) lines = craft_help_lines((argc > 1) ? argv[1] : NULL, from == NULL || from->op);
		guint k;

		for (k = 0; lines[k] != NULL; k++)
			reply(self, from, "%s", lines[k]);
		if (argc == 1 && g_hash_table_size(self->commands) > 0)
		{
			g_autoptr(GList) names = g_list_sort(g_hash_table_get_keys(self->commands), (GCompareFunc)g_strcmp0);
			GList *l;

			for (l = names; l != NULL; l = l->next)
			{
				ModCommand *c = g_hash_table_lookup(self->commands, l->data);

				reply(self, from, "/%s: %s (mod)", (const gchar *)l->data, c->help != NULL ? c->help : "");
			}
		}
	}
	else if (g_strcmp0(cmd, "list") == 0)
	{
		GHashTableIter iter;
		gpointer v;
		GString *names = g_string_new(NULL);

		g_hash_table_iter_init(&iter, self->sessions);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			g_string_append_printf(names, "%s%s", names->len > 0 ? ", " : "", ((CraftSession *)v)->name);
		reply(self, from, "%u online: %s", g_hash_table_size(self->sessions), names->str);
		g_string_free(names, TRUE);
	}
	else if (g_strcmp0(cmd, "seed") == 0)
	{
		reply(self, from, "seed: %u", self->level->seed);
	}
	else if (g_strcmp0(cmd, "regions") == 0)
	{
		guint i;

		reply(self, from, "%u tick regions:", self->regions->len);
		for (i = 0; i < self->regions->len; i++)
		{
			CraftTickRegion *r = g_ptr_array_index(self->regions, i);

			reply(self, from, "  region %u: %u sections, %u chunks, %u players, %.2f ms, %" G_GUINT64_FORMAT " ticks lagged",
			      r->id, g_hash_table_size(r->sections), lrg_voxel_world_get_chunk_count(r->world),
			      r->sessions->len, r->tick_us / 1000.0, r->lagged);
		}
	}
	else if (g_strcmp0(cmd, "portal") == 0)
	{
		portal_command(self, from, op, argc, argv);
	}
	else if (g_strcmp0(cmd, "weather") == 0 && argc == 1)
	{
		gint wx = (from != NULL) ? (gint)floor(from->pos[0]) : (gint)floor(self->level->spawn[0]);
		gint wz = (from != NULL) ? (gint)floor(from->pos[2]) : (gint)floor(self->level->spawn[2]);
		CraftWeather w;

		/* the regions rest in the global phase: reading the weather is safe */
		craft_server_weather_at(self, wx, wz, &w);
		reply(self, from, "weather at %d %d: %s (%.0f %%), %s, temperature %.2f, sun %.0f %%, wind x%.1f%s", wx, wz,
		      craft_weather_kind_to_string(w.kind), w.intensity * 100.0, craft_season_to_string(w.season),
		      w.temperature, w.sunlight * 100.0, w.wind,
		      (self->weather.forced && self->level->time < self->weather.forced_until) ? " (set by an operator)" : "");
	}
	else if (g_strcmp0(cmd, "research") == 0 || g_strcmp0(cmd, "team") == 0)
	{
		/* the tech tree and teams (0.44): anyone, operators for the rest */
		craft_progression_command(self, from, op, g_strcmp0(cmd, "team") == 0, argc - 1, argv + 1);
	}
	/* world modes (0.54): anyone may ask */
	else if (g_strcmp0(cmd, "mode") == 0)
		craft_server_mode_command(self, from, op, argc - 1, argv + 1);
	else if (g_strcmp0(cmd, "pay") == 0 || g_strcmp0(cmd, "balance") == 0 || g_strcmp0(cmd, "bank") == 0 ||
	         g_strcmp0(cmd, "vend") == 0 || g_strcmp0(cmd, "economy") == 0)
	{
		/* the economy (0.50): each checks its own rights */
		craft_economy_command(self, from, op, cmd, argc - 1, argv + 1);
	}
	/* the job board and places to rent (0.78): each checks its own rights */
	else if (g_strcmp0(cmd, "mods") == 0)
		craft_server_mods_command(self, from, op, argc - 1, argv + 1);
	else if (g_strcmp0(cmd, "job") == 0)
		craft_jobs_command(self, from, op, argc - 1, argv + 1);
	else if (g_strcmp0(cmd, "librecoin") == 0)
		craft_librecoin_command(self, from, op, argc - 1, argv + 1);
	else if (g_strcmp0(cmd, "compute") == 0)
		craft_compute_command(self, from, op, argc - 1, argv + 1);
	else if (g_strcmp0(cmd, "net") == 0)
		craft_internet_command(self, from, op, argc - 1, argv + 1);
	else if (g_strcmp0(cmd, "ai") == 0)
		craft_ai_command(self, from, op, argc - 1, argv + 1);
	else if (g_strcmp0(cmd, "swap") == 0 && argc == 1 && from != NULL)
	{
		/* (0.95) the swap key, for a pad without a button for it: anyone's */
		if (!craft_player_swap_hands(self, from))
			reply(self, from, "swap: nothing changed hands");
	}
	else if (g_strcmp0(cmd, "talk") == 0 && from != NULL)
	{
		/* (0.92) to a townsperson or a trader */
		g_autofree gchar *said = g_strjoinv(" ", argv + 1);

		craft_talk_command(self, from, said);
	}
	else if (g_strcmp0(cmd, "forecast") == 0 && from != NULL)
		craft_weather_forecast(self, from);
	else if (g_strcmp0(cmd, "rent") == 0)
		craft_rent_command(self, from, op, argc - 1, argv + 1);
	else if (g_strcmp0(cmd, "bay") == 0 && from != NULL && from->region != NULL)
	{
		/* (0.93) units of the rack they look at, to let or to rent */
		CraftBlockEntity *rack = NULL;
		g_autofree gchar *line = NULL;
		gint at[3];

		if (craft_player_aimed_block(self, from->region, from, 6.5, at))
			rack = craft_region_block_entity_at(from->region, at[0], craft_parts_main_y(self, from->region, at[0], at[1], at[2]), at[2]);
		if (rack == NULL || !CRAFT_IS_RACK(rack))
			reply(self, from, "Look at a rack first.");
		else
		{
			line = craft_rack_bay_command(self, from, CRAFT_RACK(rack), argc - 1, argv + 1);
			reply(self, from, "%s", line);
		}
	}
	else if (g_strcmp0(cmd, "reactor") == 0)
	{
		/* nuclear power (0.49): anyone reads, operators change */
		craft_nuclear_command(self, from, op, argc - 1, argv + 1);
	}
	else if (g_strcmp0(cmd, "track") == 0 || g_strcmp0(cmd, "train") == 0 || g_strcmp0(cmd, "station") == 0)
	{
		/* railways (0.48): anyone, each subcommand checks its own rights */
		craft_railway_command(self, from, op, cmd, argc - 1, argv + 1);
	}
	else if ((g_strcmp0(cmd, "claim") == 0 || g_strcmp0(cmd, "claims") == 0) && craft_server_mode_settings(self) != NULL &&
	         craft_server_mode_settings(self)->bases != CRAFT_BASE_RULE_CLAIMS)
		reply(self, from, "This world's mode (%s) has no land claims.", craft_server_mode_settings(self)->label);
	else if (g_strcmp0(cmd, "claim") == 0 || g_strcmp0(cmd, "claims") == 0)
	{
		/* land claims (0.43): anyone, each subcommand checks its own rights */
		craft_claims_command(self, from, op, argc - 1, argv + 1);
	}
	else if ((g_strcmp0(cmd, "contract") == 0 || g_strcmp0(cmd, "contracts") == 0) && from != NULL)
	{
		/* (0.64) contracts: the list, offers, accept N, abandon N */
		g_autofree gchar *line = craft_quests_command(self, from, argc - 1, argv + 1);

		if (*line != '\0')
			reply(self, from, "%s", line);
	}
	else if (g_strcmp0(cmd, "party") == 0 && from != NULL)
	{
		/* (0.72) parties: anyone; some things only who leads one */
		g_autofree gchar *line = craft_party_command(self, from, argc - 1, argv + 1);

		if (line != NULL)
			reply(self, from, "%s", line);
	}
	else if (g_strcmp0(cmd, "guide") == 0 && from != NULL)
	{
		/* (0.71) the guide: each player's own */
		g_autofree gchar *line = craft_guide_command(self, from, argc - 1, argv + 1);

		reply(self, from, "%s", line);
	}
	else if (g_strcmp0(cmd, "camper") == 0 && from != NULL)
	{
		/* (0.62) a camper's owner, lock and trusted players: anyone may ask, its owner decides */
		g_autofree gchar *line = craft_mobile_grid_command(self, from, argc - 1, argv + 1);

		reply(self, from, "%s", line);
	}
	/* (0.97) some below are anyone's, and see to what only operators may
	 * themselves: they were out of every other player's reach */
	else if (!op && g_strcmp0(cmd, "hideout") != 0 && g_strcmp0(cmd, "pursuit") != 0 && g_strcmp0(cmd, "town") != 0 &&
	         g_strcmp0(cmd, "rep") != 0 && (g_strcmp0(cmd, "pollution") != 0 || argc != 1))
	{
		reply(self, from, "you need to be an operator for /%s", cmd);
	}
	else if (g_strcmp0(cmd, "tick") == 0)
	{
		/* (0.72) where the ticks' time goes */
		if (argc == 2 && g_strcmp0(argv[1], "reset") == 0)
		{
			craft_server_reset_tick_profile(self);
			reply(self, from, "Measuring from now on.");
		}
		else
		{
			g_autofree gchar *text = craft_server_describe_tick_profile(self);

			reply(self, from, "%s", text);
		}
	}
	else if (g_strcmp0(cmd, "ship") == 0 && from != NULL)
	{
		/* (0.79, operators) a ship to Mars without parts, trouble aboard, time skipped */
		g_autofree gchar *line = craft_ships_command(self, from, argc - 1, argv + 1);

		reply(self, from, "%s", line);
	}
	else if (g_strcmp0(cmd, "cutscene") == 0 && from != NULL && from->region != NULL)
	{
		/* (0.89, operators) a scene about what they look at, for its author and for pictures */
		if (argc != 2)
			reply(self, from, "usage: /cutscene NAME (rocket_launch, crew_launch, mars_landing, mars_touchdown, blast_door, colossus, datacenter, or a mod's), looking at what it is about");
		else
		{
			g_autofree gchar *line = craft_cutscenes_command(self, from, argv[1]);

			reply(self, from, "%s", line);
		}
	}
	else if (g_strcmp0(cmd, "autodrive") == 0 && argc >= 3 && from != NULL && from->region != NULL)
	{
		/* (0.60, operators) the nearest vehicle of a kind drives itself:
		 * /autodrive KIND THROTTLE [STEER], or /autodrive KIND off */
		CraftVehicle *best = NULL;
		gdouble best_d = 32.0 * 32.0;
		gboolean off = g_strcmp0(argv[2], "off") == 0;
		gdouble throttle = off ? 0.0 : g_ascii_strtod(argv[2], NULL);
		gdouble steer = (argc >= 4) ? g_ascii_strtod(argv[3], NULL) : 0.0;
		gdouble lift = (argc >= 5) ? g_ascii_strtod(argv[4], NULL) : 0.0;
		guint i;

		for (i = 0; i < from->region->entities->len; i++)
		{
			CraftEntity *e = g_ptr_array_index(from->region->entities, i);
			gdouble p[3];
			gdouble d;

			if (!CRAFT_IS_VEHICLE(e) || craft_entity_is_removed(e) ||
			    g_strcmp0(craft_vehicle_get_spec(CRAFT_VEHICLE(e))->name, argv[1]) != 0)
				continue;
			craft_entity_get_position(e, p);
			d = (p[0] - from->pos[0]) * (p[0] - from->pos[0]) + (p[2] - from->pos[2]) * (p[2] - from->pos[2]);
			if (d < best_d)
			{
				best_d = d;
				best = CRAFT_VEHICLE(e);
			}
		}
		if (best == NULL || !isfinite(throttle) || !isfinite(steer) || !isfinite(lift))
			reply(self, from, "autodrive: no %s within 32 blocks", argv[1]);
		else
		{
			craft_vehicle_set_autopilot(best, !off, throttle, steer, lift);
			reply(self, from, off ? "The %s stops driving itself." : "The %s drives itself.", argv[1]);
		}
	}
	else if (g_strcmp0(cmd, "ride") == 0 && argc >= 2 && from != NULL && from->region != NULL)
	{
		/* (0.60, operators) into the nearest vehicle of a kind within 16 blocks:
		 * for tests and screenshots (a camper's cab, a passenger seat) */
		CraftVehicle *best = NULL;
		gdouble best_d = 16.0 * 16.0;
		guint seat = (argc >= 3) ? (guint)CLAMP(g_ascii_strtoll(argv[2], NULL, 10), 0, 1) : 0;
		guint i;

		for (i = 0; i < from->region->entities->len; i++)
		{
			CraftEntity *e = g_ptr_array_index(from->region->entities, i);
			gdouble p[3];
			gdouble d;

			if (!CRAFT_IS_VEHICLE(e) || craft_entity_is_removed(e) ||
			    g_strcmp0(craft_vehicle_get_spec(CRAFT_VEHICLE(e))->name, argv[1]) != 0)
				continue;
			craft_entity_get_position(e, p);
			d = (p[0] - from->pos[0]) * (p[0] - from->pos[0]) + (p[2] - from->pos[2]) * (p[2] - from->pos[2]);
			if (d < best_d)
			{
				best_d = d;
				best = CRAFT_VEHICLE(e);
			}
		}
		if (best == NULL)
			reply(self, from, "ride: no %s within 16 blocks", argv[1]);
		else
			craft_vehicles_mount(self, from->region, from, best, seat);
	}
	else if (g_strcmp0(cmd, "hideout") == 0)
	{
		/* (0.59) the hideout: where, trust, travel */
		g_autofree gchar *line = craft_hideout_command(self, from, argc - 1, argv + 1);

		reply(self, from, "%s", line);
	}
	else if (g_strcmp0(cmd, "horde") == 0 && from != NULL && from->region != NULL)
	{
		/* (0.58) operators: a horde comes for you now */
		guint size = (argc >= 2) ? (guint)CLAMP(g_ascii_strtoll(argv[1], NULL, 10), 1, 64) : 12;

		if (!op)
			reply(self, from, "horde: operators only");
		else
			reply(self, from, "a horde of %u is coming", craft_zombies_horde(self, from->region, from, size));
	}
	else if (g_strcmp0(cmd, "pursuit") == 0)
	{
		/* (0.76) how hard the horde follows the trains */
		g_autofree gchar *line = craft_train_horde_command(self, op, argc >= 2 ? argv[1] : NULL);

		reply(self, from, "%s", line);
	}
	else if (g_strcmp0(cmd, "town") == 0 && from != NULL)
	{
		/* (0.77) the town one is in: who lives here, what is open, who holds it */
		g_autofree gchar *line = NULL;

		if (argc == 3 && g_strcmp0(argv[1], "attack") == 0)
			line = op ? craft_territory_command(self, from, argv[2]) : g_strdup("town: only operators may start a fight");
		else
			line = craft_residents_describe(self, from);
		reply(self, from, "%s", line);
	}
	else if (g_strcmp0(cmd, "rep") == 0)
	{
		/* (0.57) standings with the factions */
		g_autofree gchar *line = craft_people_command(self, from, op, argc - 1, argv + 1);

		reply(self, from, "%s", line);
	}
	/* /gases smoke|gas X Y Z AMOUNT (0.94): as if so much had burnt, or come out
	 * of a seam, there; for setting up a world and for trying out a room */
	else if (g_strcmp0(cmd, "gases") == 0 && argc == 6 && from != NULL && from->region != NULL)
	{
		gdouble at[4];
		guint k;

		for (k = 0; k < 3; k++)
			at[k] = coordinate(argv[2 + k], from->pos[k]);
		at[3] = g_ascii_strtod(argv[5], NULL);
		if (!isfinite(at[0]) || !isfinite(at[1]) || !isfinite(at[2]) || !isfinite(at[3]) || fabs(at[0]) > 3.0e7 || fabs(at[2]) > 3.0e7 ||
		    at[1] < self->level->min_y || at[1] > self->level->max_y || at[3] < 0.0 || at[3] > 1.0e5)
			reply(self, from, "gases smoke|gas X Y Z AMOUNT");
		else
		{
			craft_gases_let(self, from->region, (gint)floor(at[0]), (gint)floor(at[1]), (gint)floor(at[2]), at[3], g_strcmp0(argv[1], "gas") == 0);
			reply(self, from, "let out %.1f of %s", at[3], g_strcmp0(argv[1], "gas") == 0 ? "gas" : "smoke");
		}
	}
	else if (g_strcmp0(cmd, "wear") == 0 && argc == 2 && from != NULL)
	{
		/* (0.55) gear straight onto the grid inventory */
		g_autofree gchar *line = craft_grid_inv_wear(self, from, argv[1]);

		reply(self, from, "%s", line);
	}
	else if (g_strcmp0(cmd, "weather") == 0 && (argc == 2 || argc == 3))
	{
		CraftWeatherKind kind;
		guint64 seconds = (argc == 3) ? g_ascii_strtoull(argv[2], NULL, 10) : 300;

		if (!craft_weather_kind_from_string(argv[1], &kind) || seconds > 86400 * 7)
			reply(self, from, "usage: /weather [clear|rain|storm|snow|blizzard|heat_wave|dust_storm] [seconds, default 300] (dust storms: on Mars only)");
		else
		{
			craft_weather_force(self, kind, (guint)seconds);
			reply(self, from, "weather: %s for %" G_GUINT64_FORMAT " seconds", argv[1], seconds);
		}
	}
	else if (g_strcmp0(cmd, "weather") == 0 && (argc == 4 || argc == 5) && g_strcmp0(argv[1], "tick") == 0)
	{
		gdouble ref[3] = { self->level->spawn[0], self->level->spawn[1], self->level->spawn[2] };
		gint p[2];
		gint y;
		CraftChunkPos c;
		gint64 skey;
		CraftTickRegion *r;

		if (from != NULL)
			memcpy(ref, from->pos, sizeof(ref));
		p[0] = (gint)floor(coordinate(argv[2], ref[0]));
		p[1] = (gint)floor(coordinate(argv[3], ref[2]));
		craft_chunk_pos_from_block(p[0], (gint)floor(ref[1]), p[1], &c);
		skey = craft_server_section_of_chunk(self, c.x, c.z);
		r = g_hash_table_lookup(self->section_owner, &skey);
		/* regions are idle in the global phase */
		y = (r != NULL) ? craft_weather_apply_column(self, r, p[0], p[1]) : G_MININT;
		/* 0.68: a square around it too (at most 65 across), what of it this region has */
		if (r != NULL && argc == 5)
		{
			gint reach = (gint)CLAMP(g_ascii_strtoll(argv[4], NULL, 10), 0, 32);
			gint dx;
			gint dz;

			for (dz = -reach; dz <= reach; dz++)
				for (dx = -reach; dx <= reach; dx++)
					if (dx != 0 || dz != 0)
						craft_weather_apply_column(self, r, p[0] + dx, p[1] + dz);
		}
		if (y == G_MININT)
			reply(self, from, "weather tick: nothing under open sky at %d %d", p[0], p[1]);
		else
			reply(self, from, "weather ticked the block at %d %d %d", p[0], y, p[1]);
	}
	else if (g_strcmp0(cmd, "lightning") == 0 && (argc == 1 || argc == 3))
	{
		gdouble ref[3] = { self->level->spawn[0], self->level->spawn[1], self->level->spawn[2] };
		gint p[2];
		gint at[3];
		gboolean rod = FALSE;
		CraftChunkPos c;
		gint64 skey;
		CraftTickRegion *r;

		if (from != NULL)
			memcpy(ref, from->pos, sizeof(ref));
		p[0] = (argc == 3) ? (gint)floor(coordinate(argv[1], ref[0])) : (gint)floor(ref[0]);
		p[1] = (argc == 3) ? (gint)floor(coordinate(argv[2], ref[2])) : (gint)floor(ref[2]);
		craft_chunk_pos_from_block(p[0], (gint)floor(ref[1]), p[1], &c);
		skey = craft_server_section_of_chunk(self, c.x, c.z);
		r = g_hash_table_lookup(self->section_owner, &skey);
		/* regions are idle in the global phase */
		if (r == NULL || !craft_weather_strike(self, r, p[0], p[1], (gint)floor(ref[1]), at, &rod))
			reply(self, from, "lightning: nothing loaded at %d %d", p[0], p[1]);
		else
			reply(self, from, "lightning struck %s at %d %d %d", rod ? "a lightning rod" : "the block", at[0], at[1], at[2]);
	}
	else if (g_strcmp0(cmd, "auth") == 0)
	{
		auth_command(self, from, argc, argv);
	}
	else if (g_strcmp0(cmd, "kick") == 0 && argc >= 2)
	{
		CraftSession *target = find_session_by_name(self, argv[1]);
		g_autofree gchar *why = (argc > 2) ? g_strjoinv(" ", argv + 2) : g_strdup("Kicked by an operator");

		if (target == NULL)
		{
			reply(self, from, "%s is not online", argv[1]);
		}
		else
		{
			/* drop_players() says goodbye with the reason on the next tick */
			if (target->kick == NULL)
				target->kick = g_strdup(why);
			reply(self, from, "kicked %s: %s", target->name, why);
		}
	}
	else if (g_strcmp0(cmd, "say") == 0 && argc > 1)
	{
		g_autofree gchar *text = g_strjoinv(" ", argv + 1);
		g_autofree gchar *msg = g_strdup_printf("[%s] %s", from != NULL ? from->name : "Server", text);

		broadcast_chat(self, msg);
	}
	else if (g_strcmp0(cmd, "gamemode") == 0 && argc >= 2)
	{
		CraftGameMode mode;
		CraftSession *target = (argc >= 3) ? find_session_by_name(self, argv[2]) : from;

		if (!craft_game_mode_from_string(argv[1], &mode))
			reply(self, from, "game modes: survival, creative, spectator");
		else if (target == NULL)
			reply(self, from, "no such player");
		else
		{
			set_game_mode(self, target, mode);
			reply(self, from, "%s is now in %s mode", target->name, argv[1]);
		}
	}
	else if (g_strcmp0(cmd, "tp") == 0 && from != NULL && (argc == 4 || argc == 2))
	{
		if (argc == 4 || find_session_by_name(self, argv[1]) != NULL)
			unseat(self, from);
		if (argc == 4)
			teleport(from, coordinate(argv[1], from->pos[0]), coordinate(argv[2], from->pos[1]),
			         coordinate(argv[3], from->pos[2]));
		else
		{
			CraftSession *to = find_session_by_name(self, argv[1]);

			if (to == NULL)
				reply(self, from, "no such player");
			else
				teleport(from, to->pos[0], to->pos[1], to->pos[2]);
		}
	}
	/* somebody else, to somebody or somewhere (0.97) */
	else if (g_strcmp0(cmd, "tp") == 0 && (argc == 3 || argc == 5))
	{
		CraftSession *who = find_session_by_name(self, argv[1]);
		CraftSession *to = (argc == 3) ? find_session_by_name(self, argv[2]) : NULL;

		if (who == NULL || (argc == 3 && to == NULL))
			reply(self, from, "no such player");
		else
		{
			unseat(self, who);
			if (to != NULL)
				teleport(who, to->pos[0], to->pos[1], to->pos[2]);
			else
				teleport(who, coordinate(argv[2], who->pos[0]), coordinate(argv[3], who->pos[1]), coordinate(argv[4], who->pos[2]));
			reply(self, from, "%s is at %.0f %.0f %.0f", who->name, who->pos[0], who->pos[1], who->pos[2]);
		}
	}
	else if (g_strcmp0(cmd, "grow") == 0 && argc == 4 && from != NULL)
	{
		gint p[3];
		CraftChunkPos c;
		gint64 skey;
		CraftTickRegion *r;
		gint k;

		for (k = 0; k < 3; k++)
			p[k] = (gint)floor(coordinate(argv[1 + k], from->pos[k]));
		craft_chunk_pos_from_block(p[0], p[1], p[2], &c);
		skey = craft_server_section_of_chunk(self, c.x, c.z);
		r = g_hash_table_lookup(self->section_owner, &skey);
		/* regions are idle in the global phase */
		if (r == NULL || !lrg_voxel_world_has_chunk(r->world, c.x, c.y, c.z))
			reply(self, from, "grow: that block is not loaded");
		else if (craft_nature_grow(self, r, p[0], p[1], p[2]))
			reply(self, from, "grew the block at %d %d %d", p[0], p[1], p[2]);
		else
			reply(self, from, "grow: nothing grows at %d %d %d", p[0], p[1], p[2]);
	}
	else if (g_strcmp0(cmd, "biome") == 0)
	{
		gint bx = (from != NULL) ? (gint)floor(from->pos[0]) : (gint)floor(self->level->spawn[0]);
		gint bz = (from != NULL) ? (gint)floor(from->pos[2]) : (gint)floor(self->level->spawn[2]);
		const gchar *biome = craft_world_generator_biome_at(self->generator, bx, bz);

		reply(self, from, "biome at %d %d: %s", bx, bz, (biome != NULL) ? biome : "(none)");
	}
	else if (g_strcmp0(cmd, "locate") == 0 && argc == 3)
	{
		gint lx = (from != NULL) ? (gint)floor(from->pos[0]) : (gint)floor(self->level->spawn[0]);
		gint lz = (from != NULL) ? (gint)floor(from->pos[2]) : (gint)floor(self->level->spawn[2]);
		gint fx;
		gint fy;
		gint fz;

		/* searching is pure generator work: safe on the global tick */
		/* the search runs on the global tick: keep it to about a second */
		if (craft_world_generator_locate(self->generator, argv[1], argv[2], lx, lz, 4000, &fx, &fy, &fz))
			reply(self, from, "%s %s at %d %d %d (%d blocks away)", argv[1], argv[2], fx, fy, fz,
			      (gint)sqrt((gdouble)(fx - lx) * (fx - lx) + (gdouble)(fz - lz) * (fz - lz)));
		else
			reply(self, from, "no %s \"%s\" within 4000 blocks", argv[1], argv[2]);
	}
	else if (g_strcmp0(cmd, "time") == 0 && argc == 3 && g_strcmp0(argv[1], "set") == 0)
	{
		guint64 day = self->level->time / 24000 * 24000;
		guint64 t;

		/* names are times of day; a number is ticks into the current day */
		if (g_strcmp0(argv[2], "day") == 0)
			t = 1000;
		else if (g_strcmp0(argv[2], "noon") == 0)
			t = 6000;
		else if (g_strcmp0(argv[2], "sunset") == 0)
			t = 12000;
		else if (g_strcmp0(argv[2], "night") == 0)
			t = 14000;
		else if (g_strcmp0(argv[2], "midnight") == 0)
			t = 18000;
		else
			t = g_ascii_strtoull(argv[2], NULL, 10) % 24000;
		g_mutex_lock(&self->level_lock);
		self->level->time = day + t;
		g_mutex_unlock(&self->level_lock);
		broadcast_time(self);
		reply(self, from, "time set to %" G_GUINT64_FORMAT, t);
	}
	else if (g_strcmp0(cmd, "time") == 0 && argc == 3 && g_strcmp0(argv[1], "add") == 0)
	{
		/* /time add TICKS (0.46): move the world on, days at a time (a day is
		 * 24000); growth, spills and research catch up on their next pass */
		guint64 t = MIN(g_ascii_strtoull(argv[2], NULL, 10), (guint64)24000 * 3650);

		g_mutex_lock(&self->level_lock);
		self->level->time += t;
		g_mutex_unlock(&self->level_lock);
		broadcast_time(self);
		reply(self, from, "time moved on %" G_GUINT64_FORMAT " ticks (%.1f days)", t, t / 24000.0);
	}
	else if (g_strcmp0(cmd, "give") == 0 && argc >= 3)
	{
		CraftSession *target = find_session_by_name(self, argv[1]);
		CraftItemStack st = { 0, 0, 0, 0 };
		guint left;

		st.item = craft_item_registry_lookup(self->items, argv[2]);
		st.count = (guint16)CLAMP(argc >= 4 ? g_ascii_strtoll(argv[3], NULL, 10) : 1, 1, 64 * 36);
		st.damage = 0;
		/* (0.97) which of the two is wrong, and what they may have meant */
		if (target == NULL)
		{
			g_autofree gchar *who = g_utf8_make_valid(argv[1], (gssize)MIN(strlen(argv[1]), (gsize)32));

			reply(self, from, "Nobody called %s is here. (give <player> <item> [count])", who);
		}
		else if (st.item == CRAFT_ITEM_NONE)
		{
			/* Fix: CWE-176 - cut in the middle of a character it was no text */
			g_autofree gchar *said = g_utf8_make_valid(argv[2], (gssize)MIN(strlen(argv[2]), (gsize)48));
			g_autofree gchar *like = items_like(self, argv[2]);

			reply(self, from, "No item is called %s.%s%s", said, like != NULL ? " Like it: " : "", like != NULL ? like : "");
		}
		else
		{
			guint total = st.count;
			guint max = craft_item_registry_get(self->items, st.item)->max_stack;

			/* in stacks of the item's limit */
			left = 0;
			while (total > 0)
			{
				CraftItemStack part = st;

				part.count = (guint16)MIN(total, max);
				total -= part.count;
				left += craft_inventory_add(target->inventory, &part);
			}
			target->inv_dirty = TRUE;
			if (left >= st.count)
				reply(self, from, "%s has no room for %s.", target->name, argv[2]);
			else
				reply(self, from, "gave %s %u %s", target->name, (guint)st.count - left, argv[2]);
		}
	}
	else if (g_strcmp0(cmd, "pollution") == 0 && from != NULL)
	{
		/* the air (0.47): /pollution tells the level here; /pollution add N
		 * (operators) puts N units in this column */
		gint px = (gint)floor(from->pos[0]);
		gint pz = (gint)floor(from->pos[2]);

		if (argc == 3 && g_strcmp0(argv[1], "add") == 0)
			craft_pollution_emit(self, NULL, px, (gint)from->pos[1], pz, CLAMP(g_ascii_strtod(argv[2], NULL), 0.0, 100000.0), NULL);
		reply(self, from, "the air here: %.0f", craft_pollution_at(self, px, pz));
	}
	else if (g_strcmp0(cmd, "spill") == 0 && argc == 2 && from != NULL && from->region != NULL)
	{
		/* an oil spill at the operator's feet (0.46): /spill AMOUNT (mB) */
		guint64 amount = g_ascii_strtoull(argv[1], NULL, 10);

		if (amount == 0)
			reply(self, from, "usage: /spill AMOUNT (mB of crude oil, at most 64000)");
		else
			craft_spills_command(self, from->region, from, (guint)MIN(amount, (guint64)64000));
	}
	else if (g_strcmp0(cmd, "summon") == 0 && argc >= 2 && from != NULL && from->region != NULL)
	{
		g_autoptr(CraftEntity) e = NULL;

		if (g_strcmp0(argv[1], "zombie") == 0)
			e = craft_mob_new(CRAFT_TYPE_ZOMBIE);
		else if (g_strcmp0(argv[1], "spider") == 0)
			e = craft_mob_new(CRAFT_TYPE_SPIDER);
		else if (g_strcmp0(argv[1], "cow") == 0)
			e = craft_mob_new(CRAFT_TYPE_COW);
		else if (g_strcmp0(argv[1], "ash_wraith") == 0)
			e = craft_mob_new(CRAFT_TYPE_ASH_WRAITH);
		else if (g_strcmp0(argv[1], "pig") == 0 || g_strcmp0(argv[1], "chicken") == 0 || g_strcmp0(argv[1], "sheep") == 0)
			e = craft_animals_new(argv[1]);
		else if (g_strcmp0(argv[1], "magma_brute") == 0)
			e = craft_mob_new(CRAFT_TYPE_MAGMA_BRUTE);
		else if (g_strcmp0(argv[1], "scrap_golem") == 0)
			e = craft_mob_new(CRAFT_TYPE_SCRAP_GOLEM);
		else if (g_strcmp0(argv[1], "sentinel") == 0)
			e = craft_mob_new(CRAFT_TYPE_SENTINEL);
		else if (g_strcmp0(argv[1], "cinder_crawler") == 0)
			e = craft_mob_new(CRAFT_TYPE_CINDER_CRAWLER);
		else if (g_strcmp0(argv[1], "cinder_colossus") == 0)
			e = craft_mob_new(CRAFT_TYPE_CINDER_COLOSSUS);
		else if (g_strcmp0(argv[1], "rocket") == 0)
			e = craft_rocket_new(NULL, CRAFT_ROCKET_EMPTY);   /* empty: it climbs and burns out, no satellite (0.44) */
		/* (0.90) with something aboard: for operators who set up a world */
		else if (g_strcmp0(argv[1], "relay_rocket") == 0 || g_strcmp0(argv[1], "satellite_rocket") == 0)
			e = craft_rocket_new(from->name, argv[1][0] == 'r' ? CRAFT_ROCKET_RELAY : CRAFT_ROCKET_SATELLITE);
		else if (g_strcmp0(argv[1], "tnt") == 0)
			e = craft_primed_tnt_new(80);
		/* (0.57) people, and any kind a mod registered */
		else if ((e = craft_mob_kind_new(argv[1])) != NULL)
			;
		else if (self->robot_table != NULL && craft_robot_table_lookup(self->robot_table, argv[1]) != NULL)
		{
			/* a robot (0.40): on the block given (or beside the summoner), the facing after it (0-3) */
			gdouble at[3];
			gint block[3];
			gint k;

			for (k = 0; k < 3; k++)
				at[k] = (argc >= 5) ? coordinate(argv[2 + k], from->pos[k]) : from->pos[k] + (k == 0 ? 2.0 : 0.0);
			if (!isfinite(at[0]) || !isfinite(at[1]) || !isfinite(at[2]) ||
			    !craft_dimension_in_border(self->level->border, at[0], at[2]) ||
			    at[1] < self->level->min_y || at[1] > self->level->max_y)
			{
				reply(self, from, "summon: that place is not in the world");
				return;
			}
			for (k = 0; k < 3; k++)
				block[k] = (gint)floor(at[k]);
			craft_robots_summon(self, from->region, argv[1], block, (argc >= 6) ? (gint)CLAMP(g_ascii_strtod(argv[5], NULL), 0, 3) : 0,
			                    from->name);
			reply(self, from, "summoned %s", argv[1]);
			return;
		}
		else if (self->vehicle_table != NULL && craft_vehicle_table_lookup(self->vehicle_table, argv[1]) != NULL)
		{
			/* a vehicle (0.30): full tank, facing the summoner's way (or the yaw given after x y z) */
			const CraftVehicleSpec *spec = craft_vehicle_table_lookup(self->vehicle_table, argv[1]);
			CraftVehicle *v = craft_vehicle_new(spec, self->items);
			CraftVehicleState st;

			if (spec->car_room != CRAFT_CAR_ROOM_NONE)
			{
				g_object_unref(v);
				reply(self, from, "summon: %s goes on a track: /train spawn %s", spec->name, spec->name);
				return;
			}
			memset(&st, 0, sizeof(st));
			st.pos[0] = (argc >= 5) ? coordinate(argv[2], from->pos[0]) : from->pos[0] + 3.0;
			st.pos[1] = (argc >= 5) ? coordinate(argv[3], from->pos[1]) : from->pos[1];
			st.pos[2] = (argc >= 5) ? coordinate(argv[4], from->pos[2]) : from->pos[2];
			st.yaw = (argc >= 6) ? g_ascii_strtod(argv[5], NULL) : from->yaw;
			st.fuel = spec->tank;
			/* Fix: CWE-1284 — "nan", "inf" or a position out of the world (the web portal and
			 * mods run commands too) would put a vehicle where no region, chunk or
			 * (gint) cast can place it: nothing is summoned */
			if (!isfinite(st.pos[0]) || !isfinite(st.pos[1]) || !isfinite(st.pos[2]) ||
			    !craft_dimension_in_border(self->level->border, st.pos[0], st.pos[2]) ||
			    st.pos[1] < self->level->min_y || st.pos[1] > self->level->max_y + 1)
			{
				g_object_unref(v);
				reply(self, from, "summon: that place is not in the world");
				return;
			}
			craft_vehicle_set_state(v, &st);
			/* 0.60: a camper's interior, the summoner's to fit out */
			craft_mobile_grid_attach(self, v, from->name);
			e = CRAFT_ENTITY(v);
		}
		if (e == NULL)
			reply(self, from, "summon: there is no %s. An animal, a monster, a person, a vehicle or a robot by its name (cow, zombie, raider, truck, worker_robot)", argv[1]);
		else
		{
			gdouble x = (argc >= 5) ? coordinate(argv[2], from->pos[0]) : from->pos[0] + 3.0;
			gdouble y = (argc >= 5) ? coordinate(argv[3], from->pos[1]) : from->pos[1];
			gdouble z = (argc >= 5) ? coordinate(argv[4], from->pos[2]) : from->pos[2];

			craft_entity_set_position(e, x, y, z);
			craft_region_spawn(self, from->region, e);
			reply(self, from, "summoned %s", argv[1]);
		}
	}
	else if (g_strcmp0(cmd, "wire") == 0 && argc == 7)
	{
		/* /wire X Y Z X Y Z (0.36): strings a span between two utility poles,
		 * as a wire spool would (no spool used) */
		const gdouble *origin = (from != NULL) ? from->pos : self->level->spawn;
		gint a[3];
		gint b[3];
		gint k;
		const gchar *why = NULL;

		for (k = 0; k < 3; k++)
		{
			gdouble av = coordinate(argv[1 + k], origin[k]);
			gdouble bv = coordinate(argv[4 + k], origin[k]);

			if (!isfinite(av) || !isfinite(bv) || fabs(av) > 3.0e7 || fabs(bv) > 3.0e7)
			{
				reply(self, from, "wire: those are not places in the world");
				return;
			}
			a[k] = (gint)floor(av);
			b[k] = (gint)floor(bv);
		}
		if (craft_net_add_span(self, a, b, &why))
			reply(self, from, "wired %d %d %d to %d %d %d", a[0], a[1], a[2], b[0], b[1], b[2]);
		else
			reply(self, from, "wire: %s", why);
	}
	else if (g_strcmp0(cmd, "fill") == 0 && (argc == 8 || argc == 9))
	{
		static const gchar *const facings[] = { "north", "east", "south", "west" };
		/* ~ is relative to the player, or to the spawn on the console (and the web portal) */
		const gdouble *origin = (from != NULL) ? from->pos : self->level->spawn;
		gint a[3];
		gint b[3];
		gint lo[3];
		gint hi[3];
		guint16 id = (g_strcmp0(argv[7], "air") == 0) ? LRG_VOXEL_AIR : lrg_voxel_block_registry_lookup(self->registry, argv[7]);
		guint16 state = 0;
		gint facing = -1;
		gint64 volume;
		guint changed = 0;
		gint k;

		/* an optional facing for facing blocks: north (-Z) .. west (-X), or a
		 * raw block state as a number (a crop's stage, a loot chest's table) */
		if (argc == 9 && g_ascii_isdigit(argv[8][0]))
		{
			state = (guint16)MIN(g_ascii_strtoull(argv[8], NULL, 10), G_MAXUINT16);
			facing = 4;
		}
		else if (argc == 9)
			for (k = 0; k < 4; k++)
				if (g_ascii_strcasecmp(argv[8], facings[k]) == 0)
					facing = k;
		if (facing >= 0 && facing < 4)
			state = lrg_voxel_block_registry_state_with_facing(self->registry, id, 0, (guint)facing);

		for (k = 0; k < 3; k++)
		{
			a[k] = (gint)floor(coordinate(argv[1 + k], origin[k]));
			b[k] = (gint)floor(coordinate(argv[4 + k], origin[k]));
			lo[k] = MIN(a[k], b[k]);
			hi[k] = MAX(a[k], b[k]);
		}
		volume = (gint64)(hi[0] - lo[0] + 1) * (hi[1] - lo[1] + 1) * (hi[2] - lo[2] + 1);
		if (id == LRG_VOXEL_AIR && g_strcmp0(argv[7], "air") != 0)
			reply(self, from, "no block named %s", argv[7]);
		else if (argc == 9 && facing < 0)
			reply(self, from, "fill: facing is north, east, south or west, not %s", argv[8]);
		else if (volume > 32768)
			reply(self, from, "fill: at most 32768 blocks (that is %" G_GINT64_FORMAT ")", volume);
		else
		{
			gint x;
			gint y;
			gint z;

			/* regions are idle in the global phase: write each loaded cell in its owner's shard */
			for (z = lo[2]; z <= hi[2]; z++)
				for (y = MAX(lo[1], self->level->min_y); y <= MIN(hi[1], self->level->max_y); y++)
					for (x = lo[0]; x <= hi[0]; x++)
					{
						CraftChunkPos c;
						gint64 skey;
						CraftTickRegion *r;

						craft_chunk_pos_from_block(x, y, z, &c);
						skey = craft_server_section_of_chunk(self, c.x, c.z);
						r = g_hash_table_lookup(self->section_owner, &skey);
						if (r == NULL || !lrg_voxel_world_has_chunk(r->world, c.x, c.y, c.z) ||
						    (lrg_voxel_world_get_voxel(r->world, x, y, z) == id &&
						     lrg_voxel_world_get_state(r->world, x, y, z) == state))
							continue;
						{
							guint16 was = lrg_voxel_world_get_voxel(r->world, x, y, z);

							lrg_voxel_world_set_voxel(r->world, x, y, z, id);
							if (state != 0)
								lrg_voxel_world_set_state(r->world, x, y, z, state);
							craft_region_broadcast_block_state(r, x, y, z, id, state);
							if (was != id)
								craft_region_block_changed(self, r, x, y, z, was, id);
						}
						changed++;
					}
			/* fridges, doors: the top layer gets its upper halves */
			if (craft_parts_upper(self->parts, id) != LRG_VOXEL_AIR && hi[1] < self->level->max_y)
				for (z = lo[2]; z <= hi[2]; z++)
					for (x = lo[0]; x <= hi[0]; x++)
					{
						CraftChunkPos c;
						gint64 skey;
						CraftTickRegion *r;

						craft_chunk_pos_from_block(x, hi[1], z, &c);
						skey = craft_server_section_of_chunk(self, c.x, c.z);
						r = g_hash_table_lookup(self->section_owner, &skey);
						if (r != NULL && lrg_voxel_world_has_chunk(r->world, c.x, c.y, c.z) &&
						    lrg_voxel_world_get_voxel(r->world, x, hi[1], z) == id &&
						    craft_parts_other_half(self->parts, r->world, x, hi[1], z, id) == 0)
							craft_parts_stand(self, r, x, hi[1], z);
					}
			reply(self, from, "filled %u blocks", changed);
		}
	}
	else if (g_strcmp0(cmd, "use") == 0 && argc == 4 && from != NULL && from->region != NULL)
	{
		gint p[3];
		gint k;
		CraftChunkPos c;

		for (k = 0; k < 3; k++)
			p[k] = (gint)floor(coordinate(argv[1 + k], from->pos[k]));
		craft_chunk_pos_from_block(p[0], p[1], p[2], &c);
		if (!lrg_voxel_world_has_chunk(from->region->world, c.x, c.y, c.z))
			reply(self, from, "use: that block is not loaded near you");
		else
		{
			/* a robot standing there (0.40): its panel, as using it would */
			guint ei;
			gboolean robot = FALSE;

			for (ei = 0; ei < from->region->entities->len && !robot; ei++)
			{
				CraftEntity *e = g_ptr_array_index(from->region->entities, ei);
				gint b[3];

				if (craft_entity_is_removed(e))
					continue;
				/* or somebody who takes librecoin (0.91) */
				if (!CRAFT_IS_ROBOT(e))
				{
					gdouble at[3];

					craft_entity_get_position(e, at);
					/* (0.93.1: but where a block was set in their place, that block is meant) */
					robot = (gint)floor(at[0]) == p[0] && (gint)floor(at[2]) == p[2] &&
					        lrg_voxel_world_get_voxel(from->region->world, p[0], p[1], p[2]) == LRG_VOXEL_AIR && craft_dealers_interact(self, from->region, from, e);
					continue;
				}
				craft_robot_get_block(CRAFT_ROBOT(e), b);
				if (b[0] == p[0] && b[1] == p[1] && b[2] == p[2])
					robot = craft_robots_interact(self, from->region, from, craft_entity_get_id(e), FALSE);
			}
			if (!robot)
				craft_player_use_block(self, from->region, from, p[0], p[1], p[2]);
		}
	}
	else if (g_strcmp0(cmd, "type") == 0 && argc >= 5 && from != NULL)
	{
		gint p[3];
		gint k;
		CraftChunkPos c;
		gint64 skey;
		CraftTickRegion *r;
		CraftBlockEntity *be = NULL;

		for (k = 0; k < 3; k++)
			p[k] = (gint)floor(coordinate(argv[1 + k], from->pos[k]));
		craft_chunk_pos_from_block(p[0], p[1], p[2], &c);
		skey = craft_server_section_of_chunk(self, c.x, c.z);
		r = g_hash_table_lookup(self->section_owner, &skey);
		if (r != NULL && lrg_voxel_world_has_chunk(r->world, c.x, c.y, c.z))
			be = craft_region_block_entity_at(r, p[0], p[1], p[2]);
		/* a robot standing there (0.40): its computer */
		if (r != NULL && be == NULL)
		{
			guint ei;

			for (ei = 0; ei < r->entities->len && be == NULL; ei++)
			{
				CraftEntity *e = g_ptr_array_index(r->entities, ei);
				gint b[3];

				if (!CRAFT_IS_ROBOT(e) || craft_entity_is_removed(e))
					continue;
				craft_robot_get_block(CRAFT_ROBOT(e), b);
				if (b[0] == p[0] && b[1] == p[1] && b[2] == p[2])
					be = CRAFT_BLOCK_ENTITY(craft_robot_get_computer(CRAFT_ROBOT(e)));
			}
		}
		if (be == NULL || !CRAFT_IS_COMPUTER(be))
			reply(self, from, "type: no computer at %d %d %d", p[0], p[1], p[2]);
		else
		{
			/* the raw rest of the line: shell parsing would eat the program's quotes */
			const gchar *text = line;
			guint skip;

			for (skip = 0; skip < 4; skip++)
			{
				while (*text != '\0' && g_ascii_isspace(*text))
					text++;
				while (*text != '\0' && !g_ascii_isspace(*text))
					text++;
			}
			while (*text != '\0' && g_ascii_isspace(*text))
				text++;
			/* typed as a paste, then Enter, so it reaches read() whole */
			craft_computer_turn_on(CRAFT_COMPUTER(be));
			craft_computer_typed_by(CRAFT_COMPUTER(be), self, from->name);
			if (!craft_computer_input(CRAFT_COMPUTER(be), "paste", text) || !craft_computer_input(CRAFT_COMPUTER(be), "key", "enter"))
				reply(self, from, "That computer has no power: nothing was typed.");
		}
	}
	else if (g_strcmp0(cmd, "runtime") == 0 && (argc == 4 || argc == 5) && from != NULL)
	{
		/* /runtime X Y Z [lua|tallow|crispy]: show or change what a computer runs */
		gint p[3];
		gint k;
		CraftChunkPos c;
		gint64 skey;
		CraftTickRegion *r;
		CraftBlockEntity *be = NULL;

		for (k = 0; k < 3; k++)
			p[k] = (gint)floor(coordinate(argv[1 + k], from->pos[k]));
		craft_chunk_pos_from_block(p[0], p[1], p[2], &c);
		skey = craft_server_section_of_chunk(self, c.x, c.z);
		r = g_hash_table_lookup(self->section_owner, &skey);
		if (r != NULL && lrg_voxel_world_has_chunk(r->world, c.x, c.y, c.z))
			be = craft_region_block_entity_at(r, p[0], p[1], p[2]);
		/* a robot standing there (0.40): its computer */
		if (r != NULL && be == NULL)
		{
			guint ei;

			for (ei = 0; ei < r->entities->len && be == NULL; ei++)
			{
				CraftEntity *e = g_ptr_array_index(r->entities, ei);
				gint b[3];

				if (!CRAFT_IS_ROBOT(e) || craft_entity_is_removed(e))
					continue;
				craft_robot_get_block(CRAFT_ROBOT(e), b);
				if (b[0] == p[0] && b[1] == p[1] && b[2] == p[2])
					be = CRAFT_BLOCK_ENTITY(craft_robot_get_computer(CRAFT_ROBOT(e)));
			}
		}
		if (be == NULL || !CRAFT_IS_COMPUTER(be))
			reply(self, from, "runtime: no computer at %d %d %d", p[0], p[1], p[2]);
		else if (argc == 4)
			reply(self, from, "runtime: %s",
			      craft_computer_runtime_to_string(craft_computer_get_runtime(CRAFT_COMPUTER(be))));
		else
		{
			g_autoptr(GError) error = NULL;

			if (!craft_computer_set_runtime(CRAFT_COMPUTER(be), craft_computer_runtime_from_string(argv[4]), &error))
				reply(self, from, "runtime: %s", error->message);
			else
				reply(self, from, "runtime: now %s (it boots again)", argv[4]);
		}
	}
	else if (g_strcmp0(cmd, "own") == 0 && (argc == 4 || argc == 5) && from != NULL)
	{
		/* /own X Y Z [PLAYER]: whose a machine or chest is (0.87); what an
		 * operator filled in belongs to nobody */
		const gchar *who = (argc == 5) ? argv[4] : from->name;
		CraftBlockEntity *be = NULL;
		CraftTickRegion *r;
		CraftChunkPos c;
		gint64 skey;
		gint p[3];
		gint k;

		for (k = 0; k < 3; k++)
			p[k] = (gint)floor(coordinate(argv[1 + k], from->pos[k]));
		craft_chunk_pos_from_block(p[0], p[1], p[2], &c);
		skey = craft_server_section_of_chunk(self, c.x, c.z);
		r = g_hash_table_lookup(self->section_owner, &skey);
		if (r != NULL && lrg_voxel_world_has_chunk(r->world, c.x, c.y, c.z))
			be = craft_region_ensure_block_entity(self, r, p[0], p[1], p[2]);
		if (be == NULL)
			reply(self, from, "own: nothing at %d %d %d belongs to anybody", p[0], p[1], p[2]);
		else if (!craft_claim_name_is_valid(who))
			reply(self, from, "own: that is no player's name");
		else
		{
			craft_block_entity_set_owner(be, who);
			if (CRAFT_IS_ROBOT_DOCK(be))
				craft_robot_dock_set_owner(CRAFT_ROBOT_DOCK(be), who);
			reply(self, from, "it is %s's now", who);
		}
	}
	else if (g_strcmp0(cmd, "put") == 0 && (argc >= 5 && argc <= 7) && from != NULL)
	{
		gint p[3];
		gint k;
		CraftChunkPos c;
		gint64 skey;
		CraftTickRegion *r;
		CraftBlockEntity *be = NULL;
		CraftInventory *inv;
		CraftItemStack st = { 0, 0, 0, 0 };
		const CraftItemDef *def;

		for (k = 0; k < 3; k++)
			p[k] = (gint)floor(coordinate(argv[1 + k], from->pos[k]));
		craft_chunk_pos_from_block(p[0], p[1], p[2], &c);
		skey = craft_server_section_of_chunk(self, c.x, c.z);
		r = g_hash_table_lookup(self->section_owner, &skey);
		st.item = craft_item_registry_lookup(self->items, argv[4]);
		def = craft_item_registry_get(self->items, st.item);
		st.count = (guint16)((argc >= 6) ? CLAMP(g_ascii_strtoll(argv[5], NULL, 10), 1, 64) : 1);
		st.damage = 0;
		if (r != NULL && lrg_voxel_world_has_chunk(r->world, c.x, c.y, c.z))
			be = craft_region_ensure_block_entity(self, r, p[0], p[1], p[2]);
		inv = (be != NULL) ? craft_block_entity_get_inventory(be) : NULL;
		if (inv == NULL)
			reply(self, from, "put: no container at %d %d %d", p[0], p[1], p[2]);
		else if (def == NULL)
			reply(self, from, "no item named %s", argv[4]);
		else if (argc == 7)
		{
			guint slot = (guint)g_ascii_strtoull(argv[6], NULL, 10);

			if (slot >= craft_inventory_get_size(inv))
				reply(self, from, "put: no slot %u", slot);
			else
			{
				st.count = (guint16)MIN((guint)st.count, def->max_stack);
				craft_inventory_set(inv, slot, &st);
				reply(self, from, "put %u %s into slot %u", st.count, def->name, slot);
			}
		}
		else
		{
			guint left = craft_inventory_add(inv, &st);

			reply(self, from, "put %u %s", st.count - left, def->name);
		}
	}
	else if (g_strcmp0(cmd, "kill") == 0 && argc >= 2 && (g_strcmp0(argv[1], "people") == 0 || g_strcmp0(argv[1], "mobs") == 0) &&
	         from != NULL && from->region != NULL)
	{
		/* (0.57) operators: the people within RADIUS (32) die by the caller's hand
		 * (standing, bodies and a compound's clearing follow as if they had);
		 * (0.58) `/kill mobs` does it to every hostile mob, zombies and people */
		gboolean mobs = g_strcmp0(argv[1], "mobs") == 0;
		gdouble radius = (argc >= 3) ? CLAMP(g_ascii_strtod(argv[2], NULL), 1.0, 512.0) : 32.0;
		CraftEntityTick ctx = { self, from->region, 0.05 };
		guint n = 0;
		guint i;

		if (!op)
		{
			reply(self, from, "kill people: operators only");
			return;
		}
		if (!isfinite(radius))
			radius = 32.0;
		for (i = 0; i < from->region->entities->len; i++)
		{
			CraftEntity *e = g_ptr_array_index(from->region->entities, i);
			gdouble at[3];

			if (craft_entity_is_removed(e) || !(mobs ? (CRAFT_IS_MOB(e) && craft_mob_is_hostile(CRAFT_MOB(e))) : CRAFT_IS_HUMAN(e)))
				continue;
			craft_entity_get_position(e, at);
			if (fabs(at[0] - from->pos[0]) > radius || fabs(at[2] - from->pos[2]) > radius)
				continue;
			craft_entity_hurt(e, &ctx, 100000.0, from->id);
			n++;
		}
		reply(self, from, mobs ? "killed %u mobs" : "killed %u people", n);
	}
	else if (g_strcmp0(cmd, "kill") == 0 && (argc == 2 || (argc == 1 && from != NULL)))
	{
		/* (0.97: `/kill Bob` took no notice of the name, and killed who typed it) */
		CraftSession *who = (argc == 2) ? find_session_by_name(self, argv[1]) : from;

		if (who == NULL)
			reply(self, from, "no such player");
		else if (who->mode != CRAFT_GAME_MODE_SURVIVAL || who->dead || who->region == NULL)
			reply(self, from, "%s can't be killed now", who->name);
		else
		{
			who->hurt_cooldown = 0;
			craft_player_hurt_by(self, who->region, who, 1000.0, "command");
			if (!who->dead)
				reply(self, from, "%s can't be killed now", who->name);
			else if (who != from)
				reply(self, from, "killed %s", who->name);
		}
	}
	else if (g_strcmp0(cmd, "difficulty") == 0 && argc >= 2)
	{
		CraftDifficulty d;

		if (!craft_difficulty_from_string(argv[1], &d))
			reply(self, from, "difficulties: peaceful, easy, normal, hard");
		else
		{
			g_mutex_lock(&self->level_lock);
			self->level->difficulty = d;
			g_mutex_unlock(&self->level_lock);
			reply(self, from, "difficulty is now %s", argv[1]);
		}
	}
	else if (g_strcmp0(cmd, "spawn") == 0 && from != NULL)
	{
		teleport(from, self->level->spawn[0], self->level->spawn[1], self->level->spawn[2]);
	}
	else if (g_strcmp0(cmd, "save") == 0)
	{
		save_world(self, FALSE);
		reply(self, from, "saving the world");
	}
	else if (g_strcmp0(cmd, "stop") == 0)
	{
		g_free(self->stop_reason);
		self->stop_reason = g_strdup("the server is stopping");
		g_atomic_int_set(&self->running, 0);
	}
	else
	{
		ModCommand *c = g_hash_table_lookup(self->commands, cmd);

		if (c == NULL)
		{
			/* one there is, written wrongly: how it goes (0.97) */
			g_auto(GStrv) how = craft_help_lines(cmd, TRUE);
			g_autofree gchar *start = g_strdup_printf("/%s ", cmd);

			if (how[0] != NULL && g_str_has_prefix(how[0], start))
				reply(self, from, "That is written %s", how[0]);
			else
				reply(self, from, "unknown command /%s (try /help)", cmd);
		}
		else
		{
			g_autofree gchar *answer = c->func(self, from != NULL ? from->name : NULL, (const gchar * const *)argv + 1, c->data);

			if (answer != NULL)
				reply(self, from, "%s", answer);
		}
	}
}

static void
pump_chat(
	CraftServer *self
){
	ChatLine *line;

	while ((line = g_async_queue_try_pop(self->chat)) != NULL)
	{
		CraftSession *from = (line->session_id != 0)
		                  ? g_hash_table_lookup(self->sessions, GUINT_TO_POINTER(line->session_id))
		                  : NULL;

		if (line->done != NULL)
		{
			g_autofree gchar *output = NULL;

			/* a portal administrator's command: runs as the console, replies captured */
			self->capture = g_string_new(NULL);
			run_command(self, NULL, line->text);
			output = g_string_free(g_steal_pointer(&self->capture), FALSE);
			line->done(output, line->done_data);
			line->done = NULL;
		}
		else if (line->announce && line->only != NULL)
		{
			CraftSession *one = find_session_by_name(self, line->only);

			if (one != NULL)
				craft_session_send(one, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line->text));
		}
		else if (line->announce)
		{
			broadcast_chat(self, line->text);
		}
		else if (line->session_id != 0 && from == NULL)
		{
			/* the player left before its line was read */
		}
		else if (line->text[0] == '/' || line->session_id == 0)
		{
			run_command(self, from, line->text);
		}
		else if (line->text[0] != '\0')
		{
			g_autofree gchar *msg = g_strdup_printf("<%s> %s", from->name, line->text);

			broadcast_chat(self, msg);
		}
		chat_line_free(line);
	}
}

/* ── the web portal ──────────────────────────────────────────────────── */

/* global ticks between snapshots for the portal (4 a second at 20 TPS) */
#define PORTAL_PUBLISH_TICKS (5)
/* live chunk copies handed to the map per scan, at most */
#define MAP_COPIES_PER_SCAN  (256)
#define PORTAL_MAX_NETWORKS  (512)   /* power networks shown on the portal (0.36) */

/* global tick: what browsers are told about the world */
static void
portal_publish(
	CraftServer *self
){
	CraftPortalSnapshot *snap = craft_portal_snapshot_new();
	CraftServerStats stats;
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;
		CraftPortalPlayer *p = g_new0(CraftPortalPlayer, 1);

		p->name = g_strdup(s->name);
		p->pos[0] = s->pos[0];
		p->pos[1] = s->pos[1];
		p->pos[2] = s->pos[2];
		p->yaw = s->yaw;
		p->health = s->health;
		p->food = s->food;
		p->mode = s->mode;
		p->op = s->op;
		p->dead = s->dead;
		p->sleeping = s->sleeping;
		g_ptr_array_add(snap->players, p);
	}
	craft_server_get_stats(self, &stats);
	snap->time = self->level->time;
	snap->paused = craft_server_is_paused(self);
	snap->max_players = self->max_players;
	snap->regions = stats.regions;
	snap->chunks = stats.chunks;
	snap->tick_ms = stats.last_tick_us / 1000.0;
	snap->lagged_ticks = stats.lagged_ticks;
	snap->spawn[0] = self->level->spawn[0];
	snap->spawn[1] = self->level->spawn[1];
	snap->spawn[2] = self->level->spawn[2];
	snap->difficulty = self->level->difficulty;
	snap->game_mode = self->level->game_mode;
	snap->world_name = g_strdup(self->level->name);
	snap->generator = g_strdup(self->level->generator);
	snap->seed = self->level->seed;
	snap->border = self->level->border;
	/* the power networks (0.36): every region is idle here, so its grid's
	 * last solve can be read; a copy goes to the portal's thread */
	{
		guint r;

		for (r = 0; r < self->regions->len; r++)
			craft_power_grid_summarize(self, g_ptr_array_index(self->regions, r), snap->power, PORTAL_MAX_NETWORKS);
		craft_net_span_counts(self, &snap->poles, &snap->spans);
	}
	g_ptr_array_unref(snap->places);
	snap->places = craft_party_places(self);
	craft_portal_publish(self->portal, snap);
}

/*
 * map_scan:
 *
 * Global tick, every region idle: hands the map a copy of every loaded
 * chunk edited since it last looked (its revision moved), so the map
 * shows building and digging before the next save.  Chunks no one
 * changed since they were stored need nothing: the map reads storage.
 */
static void
map_scan(
	CraftServer *self
){
	g_autoptr(GHashTable) now = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	GHashTableIter iter;
	gpointer k;
	guint copies = 0;
	guint i;

	if (self->map_seen == NULL)
		self->map_seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);
		g_autoptr(GArray) coords = lrg_voxel_world_get_chunk_coords(r->world);
		guint j;

		for (j = 0; j + 2 < coords->len; j += 3)
		{
			gint cx = g_array_index(coords, gint, j);
			gint cy = g_array_index(coords, gint, j + 1);
			gint cz = g_array_index(coords, gint, j + 2);
			CraftChunkPos pos = { cx, cy, cz };
			gint64 key = craft_chunk_pos_key(&pos);
			LrgVoxelChunk *chunk;
			guint64 rev;
			guint64 *seen;

			if (!lrg_voxel_world_is_chunk_modified(r->world, cx, cy, cz))
				continue;
			chunk = lrg_voxel_world_get_chunk(r->world, cx, cy, cz);
			if (chunk == NULL)
				continue;
			rev = lrg_voxel_chunk_get_revision(chunk);
			seen = g_hash_table_lookup(self->map_seen, &key);
			if (seen == NULL || *seen != rev)
			{
				/* too many at once: the rest next scan (their revision still differs) */
				if (copies >= MAP_COPIES_PER_SCAN)
					continue;
				craft_map_update_chunk(self->map, cx, cy, cz, lrg_voxel_chunk_copy(chunk));
				copies++;
				if (seen == NULL)
				{
					seen = g_new(guint64, 1);
					g_hash_table_insert(self->map_seen, g_memdup2(&key, sizeof key), seen);
				}
				*seen = rev;
			}
			g_hash_table_add(now, g_memdup2(&key, sizeof key));
		}
	}
	/* unloaded or saved since: forget them */
	g_hash_table_iter_init(&iter, self->map_seen);
	while (g_hash_table_iter_next(&iter, &k, NULL))
	{
		if (!g_hash_table_contains(now, k))
			g_hash_table_iter_remove(&iter);
	}
}

/* global tick, every region idle */
static void
portal_tick(
	CraftServer *self
){
	gint64 now;

	pump_late_replies(self);
	if (self->portal == NULL)
		return;
	if (self->ticks % PORTAL_PUBLISH_TICKS == 0)
		portal_publish(self);
	now = g_get_monotonic_time();
	if (self->map != NULL && now - self->last_map_scan >= self->map_scan_us)
	{
		self->last_map_scan = now;
		map_scan(self);
	}
}

/**
 * craft_server_queue_portal_chat: (skip)
 * @self: the server
 * @name: who wrote it on the portal
 * @text: the line
 *
 * Any thread: a chat line from the web portal, shown to every player as
 * `[web] <name> text` on the next global tick.
 */
void
craft_server_queue_portal_chat(
	CraftServer *self,
	const gchar *name,
	const gchar *text
){
	ChatLine *line;

	g_return_if_fail(CRAFT_IS_SERVER(self));
	g_return_if_fail(name != NULL && text != NULL);
	line = g_new0(ChatLine, 1);
	line->announce = TRUE;
	line->text = g_strdup_printf("[web] <%s> %s", name, text);
	g_async_queue_push(self->chat, line);
}

/**
 * craft_server_queue_portal_command: (skip)
 * @self: the server
 * @line: a command line (`/time set day`)
 * @done: (scope async): gets the command's replies on the global tick, or
 *   %NULL output if the server stops first
 * @user_data: data for @done
 *
 * Any thread: runs a command as the console (a portal administrator's).
 */
void
craft_server_queue_portal_command(
	CraftServer            *self,
	const gchar            *line,
	CraftPortalCommandDone  done,
	gpointer                user_data
){
	ChatLine *l;

	g_return_if_fail(CRAFT_IS_SERVER(self));
	g_return_if_fail(line != NULL && done != NULL);
	l = g_new0(ChatLine, 1);
	l->text = g_strdup(line);
	l->done = done;
	l->done_data = user_data;
	g_async_queue_push(self->chat, l);
}

/* the map's chunk source: a save not written yet, then the region files */
static gboolean
map_chunk_source(
	gpointer        user_data,
	gint            cx,
	gint            cy,
	gint            cz,
	LrgVoxelChunk **out_chunk
){
	CraftServer *self = user_data;
	CraftChunkPos p = { cx, cy, cz };
	g_autoptr(GVariant) data = NULL;
	g_autoptr(GError) error = NULL;

	*out_chunk = NULL;
	if (take_pending_save(self, craft_chunk_pos_key(&p), out_chunk, &data))
		return TRUE;
	if (!lrg_voxel_region_store_load_chunk(self->store, cx, cy, cz, out_chunk, &error))
		return FALSE;
	return *out_chunk != NULL;
}

/* ── the global tick ─────────────────────────────────────────────────── */

/*
 * global_phase_begin:
 *
 * The global tick's work before the regions run.  Most of it reaches into
 * regions (players leaving touch every session, commands edit the world,
 * regrouping moves chunks, deliveries reach computers), so it runs only
 * while every region is idle.  While one still runs a late tick, only
 * chunk deliveries to idle regions happen; the rest (queued, nothing is
 * lost) runs on the first global tick after it finishes.
 */
static void
global_phase_begin(
	CraftServer *self
){
	if (!all_idle(self))
	{
		/*
		 * Regions that keep lagging in turn could keep the world from ever
		 * being idle at this point: after a second without a full phase,
		 * wait for them once.
		 */
		if (++self->partial_phases < (guint)self->tick_rate)
		{
			deliver_chunks(self);
			return;
		}
		wait_idle(self);
	}
	self->partial_phases = 0;
	drop_players(self);
	pump_handshakes(self);
	craft_server_mods_tick(self);
	pump_chat(self);
	/* the claims around each player (0.43) */
	craft_claims_sync(self);
	/* research (0.44) */
	craft_progression_sync(self);
	/* radiation sources age out; cores that melted down blow (0.49) */
	craft_nuclear_global_tick(self);
	craft_space_global_tick(self);
	craft_ships_global_tick(self);
	craft_bodies_global_tick(self);
	craft_party_global_tick(self);
	/* jobs, rents due and what is owed (0.78) */
	craft_jobs_tick(self);
	craft_compute_global_tick(self);
	craft_let_tick(self);
	craft_customers_tick(self);
	craft_outages_tick(self);
	craft_librecoin_tick(self);
	craft_internet_global_tick(self);
	craft_ai_global_tick(self);
	/* world modes (0.54): their signals, on this thread */
	craft_server_mode_global_tick(self);
	portal_tick(self);
	craft_nature_sleep_check(self);
	craft_computer_net_deliver(self);
	regroup(self);
	/* livable cars' rooms to where their cars went (0.74): here, not after the
	 * trains move, because a region that lags may still be ticking then */
	craft_car_rooms_global_tick(self);
	craft_train_base_global_tick(self);
	craft_train_horde_global_tick(self);
	deliver_chunks(self);
}

static void
global_phase_end(
	CraftServer *self,
	gint64    tick_start
){
	gint64 now = g_get_monotonic_time();
	gint64 autosave = craft_config_get_int(self->config, "server.world.autosave_interval") * G_USEC_PER_SEC;
	GHashTableIter iter;
	gpointer v;
	gint64 slowest = 0;
	guint chunks = 0;
	guint i;

	/* the time of day stands still with server.world.daylight_cycle off
	 * (0.32: for builders and screenshots); /time set still moves it */
	if (self->daylight_cycle)
	{
		g_mutex_lock(&self->level_lock);
		self->level->time++;
		g_mutex_unlock(&self->level_lock);
	}
	self->ticks++;
	/* weather settings, once a second (regions read the copies); the air moves */
	if (self->ticks % 20 == 0)
	{
		craft_pollution_step(self);
		craft_weather_configure(self);
		self->daylight_cycle = craft_config_get_boolean(self->config, "server.world.daylight_cycle");
	}
	/* pipelines and transmission lines move between region ticks */
	craft_net_tick(self);
	/* trains run on the global network (0.48); signals settle; track changes are told */
	craft_railway_global_tick(self);
	/* hideout travel (0.59): vehicles and their drivers to their cores */
	craft_hideout_global_tick(self);
	/* strung or cut wires (0.36): everyone is told */
	{
		GVariant *spans = craft_net_spans(self, TRUE);

		if (spans != NULL)
		{
			GHashTableIter si;
			gpointer sv;

			g_hash_table_iter_init(&si, self->sessions);
			while (g_hash_table_iter_next(&si, NULL, &sv))
				craft_session_send(sv, craft_packet_new(CRAFT_PACKET_WIRES, spans));
			g_variant_unref(spans);
		}
	}
	if (self->ticks % 20 == 0 || self->ticks % KEEPALIVE_EVERY_TICKS == 0)
	{
		g_autoptr(CraftPacket) time = craft_packet_new_printf(CRAFT_PACKET_TIME, "(t)", self->level->time);
		g_autoptr(CraftPacket) ka = craft_packet_new_printf(CRAFT_PACKET_KEEPALIVE, "(t)", (guint64)now);

		g_hash_table_iter_init(&iter, self->sessions);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			if (self->ticks % 20 == 0)
				craft_connection_send(((CraftSession *)v)->conn, time);
			if (self->ticks % KEEPALIVE_EVERY_TICKS == 0)
				craft_connection_send(((CraftSession *)v)->conn, ka);
		}
	}
	/* save_soon: everything at once, so that no two files disagree, but not
	 * for every player who comes and goes */
	if (((autosave > 0 && now - self->last_autosave >= autosave) ||
	     (self->save_soon && now - self->last_autosave >= 10 * G_USEC_PER_SEC) ||
	     (self->save_later && now - self->last_autosave >= 60 * G_USEC_PER_SEC)) && all_idle(self))
	{
		GHashTableIter si;
		gpointer sv;

		g_hash_table_iter_init(&si, self->sessions);
		while (g_hash_table_iter_next(&si, NULL, &sv))
			((CraftSession *)sv)->ground_moved = FALSE;
		self->save_soon = FALSE;
		self->save_later = FALSE;
		self->last_autosave = now;
		save_world(self, FALSE);
	}

	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);

		/* a busy region's shard is its thread's: count it next time */
		if (!region_idle(self, r))
			continue;
		craft_tick_profile_region(self, r);
		slowest = MAX(slowest, r->tick_us);
		chunks += lrg_voxel_world_get_chunk_count(r->world);
		if (self->profile && r->tick_us > G_USEC_PER_SEC / self->tick_rate)
			g_message("region %u took %.1f ms (%u players)", r->id, r->tick_us / 1000.0, r->sessions->len);
	}
	g_mutex_lock(&self->stats_lock);
	self->stats.ticks = self->ticks;
	self->stats.regions = self->regions->len;
	self->stats.chunks = chunks;
	self->stats.players = g_hash_table_size(self->sessions);
	self->stats.last_tick_us = g_get_monotonic_time() - tick_start;
	self->stats.max_region_us = slowest;
	self->stats.lagged_ticks = self->lagged_ticks;
	self->profile_sum[CRAFT_TICK_PHASE_GLOBAL_END] += g_get_monotonic_time() - now;
	craft_tick_profile_tick(self, self->stats.last_tick_us);
	g_mutex_unlock(&self->stats_lock);
}

/*
 * shutdown_world:
 *
 * After the last tick: everyone is told why, everything is saved and the
 * shards are freed.
 */
static void
shutdown_world(
	CraftServer *self
){
	GHashTableIter iter;
	gpointer v;
	guint i;

	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;

		g_free(s->kick);
		s->kick = g_strdup(self->stop_reason != NULL ? self->stop_reason : "the server stopped");
	}
	save_world(self, TRUE);
	g_hash_table_remove_all(self->sessions);
	for (i = 0; i < self->handshakes->len; i++)
		craft_connection_close(g_ptr_array_index(self->handshakes, i), "the server stopped");
	g_ptr_array_set_size(self->handshakes, 0);
	g_hash_table_remove_all(self->handshake_started);
	g_ptr_array_set_size(self->regions, 0);
	g_hash_table_remove_all(self->section_owner);
	g_message("world saved");
}

/* ── pausing (single player) ─────────────────────────────────────────── */

/*
 * may_pause:
 *
 * Whether this tick is a paused one: the host asked (its pause menu is
 * open) and it is alone in the world.  A second player (open to LAN)
 * keeps the world running whatever the host does, and so does one still
 * logging in, which is let in first.  A region still finishing a late
 * tick is waited for by running normally until it is done.
 */
static gboolean
may_pause(
	CraftServer *self
){
	return g_atomic_int_get(&self->pause_wanted) &&
	       g_hash_table_size(self->sessions) == 1 &&
	       self->handshakes->len == 0 &&
	       all_idle(self);
}

/*
 * paused_tick:
 *
 * A tick of a paused world: no region runs, so nothing moves, grows,
 * burns, cooks or computes, and the clock stands still.  The world is
 * saved once on pausing (the moment a player is most likely to quit).
 * What still happens: players leaving and joining (a join ends the
 * pause), chunks finished by the generator are filed away, and the
 * keepalive goes out so the connection is known to be alive.  The host's
 * packets wait in its connection; its client sends none but keepalive
 * replies while paused (see craft_client_world_paused()), so resuming
 * does not flood the region.
 */
static void
paused_tick(
	CraftServer *self
){
	if (!g_atomic_int_get(&self->paused))
	{
		g_atomic_int_set(&self->paused, 1);
		self->paused_ticks = 0;
		save_world(self, FALSE);
		g_message("paused");
	}
	self->paused_ticks++;
	drop_players(self);
	pump_handshakes(self);
	deliver_chunks(self);
	if (self->paused_ticks % KEEPALIVE_EVERY_TICKS == 0)
	{
		g_autoptr(CraftPacket) ka = craft_packet_new_printf(CRAFT_PACKET_KEEPALIVE, "(t)",
		                                                    (guint64)g_get_monotonic_time());
		GHashTableIter iter;
		gpointer v;

		g_hash_table_iter_init(&iter, self->sessions);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			craft_connection_send(((CraftSession *)v)->conn, ka);
	}
}

static gpointer
tick_main(
	gpointer data
){
	CraftServer *self = data;
	gint64 interval = G_USEC_PER_SEC / self->tick_rate;
	gint64 next = g_get_monotonic_time();

	self->last_autosave = next;
	while (g_atomic_int_get(&self->running))
	{
		gint64 start = g_get_monotonic_time();
		gint64 begun;
		gint64 now;

		if (may_pause(self))
			paused_tick(self);
		else
		{
			if (g_atomic_int_get(&self->paused))
			{
				g_atomic_int_set(&self->paused, 0);
				g_message("resumed after %.1f s", self->paused_ticks / (gdouble)self->tick_rate);
			}
			global_phase_begin(self);
			begun = g_get_monotonic_time();
			self->profile_sum[CRAFT_TICK_PHASE_GLOBAL_BEGIN] += begun - start;
			/* the regions get most of the tick; the global phase the rest */
			run_regions(self, start + interval * 4 / 5);
			self->profile_sum[CRAFT_TICK_PHASE_REGIONS] += g_get_monotonic_time() - begun;
			global_phase_end(self, start);
		}

		next += interval;
		now = g_get_monotonic_time();
		if (next > now)
			g_usleep((gulong)(next - now));
		else if (now - next > G_USEC_PER_SEC)
		{
			g_message("running %.1f s behind; skipping ahead", (now - next) / (gdouble)G_USEC_PER_SEC);
			next = now;
		}
	}
	/* the last late ticks finish before anything is saved */
	wait_idle(self);
	shutdown_world(self);
	return NULL;
}

/* ── the network listener ────────────────────────────────────────────── */

static gboolean
on_incoming(
	GSocketService    *service,
	GSocketConnection *connection,
	GObject           *source,
	gpointer           user_data
){
	CraftServer *self = user_data;
	g_autoptr(GSocketAddress) remote = g_socket_connection_get_remote_address(connection, NULL);
	g_autofree gchar *desc = NULL;

	(void)service;
	(void)source;
	if (remote != NULL && G_IS_INET_SOCKET_ADDRESS(remote))
	{
		g_autofree gchar *ip = g_inet_address_to_string(
			g_inet_socket_address_get_address(G_INET_SOCKET_ADDRESS(remote)));

		desc = g_strdup_printf("[%s]:%u", ip, g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(remote)));
	}
	g_async_queue_push(self->incoming, craft_socket_connection_new(G_IO_STREAM(connection), desc,
	                                                            self->compress_threshold));
	return TRUE;
}

/* ── the web listener ────────────────────────────────────────────────── */

/* a player's WebSocket finished its handshake: queued like a TCP connection */
static void
on_web_connection(
	CraftWeb        *web,
	CraftConnection *connection,
	gpointer         user_data
){
	CraftServer *self = user_data;

	(void)web;
	g_async_queue_push(self->incoming, g_object_ref(connection));
}

/*
 * on_status:
 *
 * GET /api/status, on the network thread: only thread-safe state (the
 * statistics snapshot, the pause flag, values fixed at start).
 */
static void
on_status(
	CraftWeb        *web,
	CraftWebRequest *request,
	gpointer         user_data
){
	CraftServer *self = user_data;
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(JsonGenerator) gen = json_generator_new();
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *text = NULL;
	CraftServerStats stats;

	(void)web;
	if (g_strcmp0(craft_web_request_get_method(request), "GET") != 0 &&
	    g_strcmp0(craft_web_request_get_method(request), "HEAD") != 0)
	{
		craft_web_request_respond(request, 405, "text/plain", "GET only\n", -1);
		return;
	}
	craft_server_get_stats(self, &stats);
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "game");
	json_builder_add_string_value(b, "librecraft");
	json_builder_set_member_name(b, "version");
	json_builder_add_string_value(b, CRAFT_VERSION_STRING);
	json_builder_set_member_name(b, "protocol");
	json_builder_add_int_value(b, CRAFT_PROTOCOL_VERSION);
	json_builder_set_member_name(b, "motd");
	json_builder_add_string_value(b, self->web_motd);
	json_builder_set_member_name(b, "players");
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "online");
	json_builder_add_int_value(b, stats.players);
	json_builder_set_member_name(b, "max");
	json_builder_add_int_value(b, self->max_players);
	json_builder_end_object(b);
	json_builder_set_member_name(b, "paused");
	json_builder_add_boolean_value(b, craft_server_is_paused(self));
	json_builder_set_member_name(b, "ticks");
	json_builder_add_int_value(b, (gint64)stats.ticks);
	json_builder_end_object(b);
	root = json_builder_get_root(b);
	json_generator_set_root(gen, root);
	text = json_generator_to_data(gen, NULL);
	craft_web_request_respond(request, 200, "application/json", text, -1);
}

/* GET /: what this port is (for checking a proxy's setup by hand) */
static void
on_root(
	CraftWeb        *web,
	CraftWebRequest *request,
	gpointer         user_data
){
	CraftServer *self = user_data;
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;

	(void)web;
	if (g_strcmp0(craft_web_request_get_path(request), "/") != 0)
	{
		craft_web_request_respond(request, 404, "text/plain", "not found\n", -1);
		return;
	}
	path = craft_config_get_string(self->config, "server.web.websocket_path");
	text = g_strdup_printf("librecraft %s server.\nPlayers connect with wss://THIS-HOST%s (or ws:// without TLS).\n",
	                       CRAFT_VERSION_STRING, path);
	craft_web_request_respond(request, 200, "text/plain; charset=utf-8", text, -1);
}

/*
 * accounts_path:
 *
 * server.web.portal.auth.accounts_file, a relative path taken from the
 * configuration file's directory (beside server.yaml, or the client's
 * config.yaml for a LAN world), or the working directory without one.
 */
static gchar *
accounts_path(
	CraftServer *self
){
	g_autofree gchar *file = craft_config_get_string(self->config, "server.web.portal.auth.accounts_file");
	const gchar *config_path = craft_config_get_path(self->config);
	g_autofree gchar *dir = NULL;

	if (file == NULL || file[0] == '\0')
		return NULL;
	if (g_path_is_absolute(file))
		return g_steal_pointer(&file);
	dir = (config_path != NULL) ? g_path_get_dirname(config_path) : g_get_current_dir();
	return g_build_filename(dir, file, NULL);
}

/*
 * start_portal:
 *
 * The web portal (server.web.portal) on the web listener, before it
 * listens: its accounts, its map (a renderer with its own threads) and
 * its routes.
 */
static gboolean
start_portal(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = accounts_path(self);
	g_autofree gchar *url = craft_config_get_string(self->config, "server.web.portal.public_url");

	self->portal_accounts = craft_portal_accounts_new(path);
	if (!craft_portal_accounts_load(self->portal_accounts, error))
		return FALSE;
	self->late_replies = g_async_queue_new_full(late_reply_free);
	if (url != NULL && url[0] != '\0')
	{
		gsize len = strlen(url);

		/* without a trailing slash, so "/login" can follow */
		self->portal_url = g_strndup(url, (len > 1 && url[len - 1] == '/') ? len - 1 : len);
	}
	if (craft_config_get_boolean(self->config, "server.web.portal.map.enabled"))
	{
		gint radius = (gint)craft_config_get_int(self->config, "server.web.portal.map.radius");

		self->map = craft_map_new(self->registry, self->generator, self->level->min_y, self->level->max_y,
		                          (guint)craft_config_get_int(self->config, "server.web.portal.map.threads"),
		                          (guint)craft_config_get_int(self->config, "server.web.portal.map.cache_columns"),
		                          (guint)craft_config_get_int(self->config, "server.web.portal.map.cache_tiles"));
		craft_map_set_chunk_source(self->map, map_chunk_source, self, NULL);
		craft_map_set_limit(self->map, (gint)self->level->spawn[0], (gint)self->level->spawn[2], radius);
		self->map_scan_us = craft_config_get_int(self->config, "server.web.portal.map.refresh_seconds") * G_USEC_PER_SEC;
	}
	self->portal = craft_portal_new(self, self->config, self->web, self->map, self->portal_accounts, error);
	if (self->portal == NULL)
		return FALSE;
	if (craft_config_get_boolean(self->config, "server.web.portal.auth.enabled"))
	{
		g_autofree gchar *code = craft_portal_accounts_dup_setup_code(self->portal_accounts);

		if (code != NULL)
			g_message("web portal: no accounts yet. Open /setup on the portal and enter the setup code %s "
			          "to create the first administrator (or run /portal add NAME admin PASSWORD here)", code);
		else
			g_message("web portal: %u account%s in %s", craft_portal_accounts_count(self->portal_accounts),
			          craft_portal_accounts_count(self->portal_accounts) == 1 ? "" : "s",
			          path != NULL ? path : "memory");
	}
	else
	{
		g_autofree gchar *role = craft_config_get_string(self->config, "server.web.portal.auth.anonymous_role");

		g_message("web portal: sign-in is OFF; every visitor is a %s", role);
	}
	return TRUE;
}

/*
 * start_web:
 *
 * The web listener (server.web), on the network thread's context before
 * that thread starts: the WebSocket path, /api/status and either the web
 * portal or a plain answer at /.
 */
static gboolean
start_web(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *bind = craft_config_get_string(self->config, "server.web.bind_address");
	g_autofree gchar *path = craft_config_get_string(self->config, "server.web.websocket_path");
	g_auto(GStrv) proxies = craft_config_get_string_list(self->config, "server.web.trusted_proxies");
	guint16 port = (guint16)craft_config_get_int(self->config, "server.web.port");

	if (path == NULL || path[0] != '/')
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "server.web.websocket_path must start with /");
		return FALSE;
	}
	self->web_motd = craft_config_get_string(self->config, "server.motd");
	if (self->web == NULL)
		self->web = craft_web_new();
	craft_web_set_trusted_proxies(self->web, (const gchar * const *)proxies);
	{
		g_autofree gchar *header = craft_config_get_string(self->config, "server.web.address_header");

		craft_web_set_address_header(self->web, header);
	}
	craft_web_add_websocket(self->web, path, self->compress_threshold, on_web_connection, self, NULL);
	if (craft_config_get_boolean(self->config, "server.web.status_api"))
		craft_web_add_handler(self->web, "/api/status", on_status, self, NULL);
	if (craft_config_get_boolean(self->config, "server.web.portal.enabled"))
	{
		/* the portal answers / and everything under it nothing else claims */
		if (!start_portal(self, error))
		{
			g_clear_object(&self->web);
			return FALSE;
		}
	}
	else if (!craft_web_has_handler(self->web, "/"))
	{
		/* a page someone added for / wins over the plain answer */
		craft_web_add_handler(self->web, "/", on_root, self, NULL);
	}
	if (!craft_web_listen(self->web, self->net_context, bind, port, error))
	{
		g_clear_object(&self->web);
		return FALSE;
	}
	g_message("web listener on http://%s:%u (players: ws://...%s)", bind, craft_web_get_port(self->web), path);
	return TRUE;
}

static gpointer
net_main(
	gpointer data
){
	CraftServer *self = data;

	g_main_context_push_thread_default(self->net_context);
	g_main_loop_run(self->net_loop);
	g_main_context_pop_thread_default(self->net_context);
	return NULL;
}

/*
 * start_listener:
 *
 * Listens on server.network.bind_address:port on the network thread's
 * context.  Port 0 picks a free port (tests, LAN worlds).
 */
static gboolean
start_listener(
	CraftServer  *self,
	GError   **error
){
	g_autofree gchar *bind = craft_config_get_string(self->config, "server.network.bind_address");
	g_autoptr(GInetAddress) addr = g_inet_address_new_from_string(bind);
	g_autoptr(GSocketAddress) sa = NULL;
	g_autoptr(GSocketAddress) effective = NULL;
	g_autoptr(GError) local = NULL;
	guint16 port = (guint16)craft_config_get_int(self->config, "server.network.port");

	if (addr == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "server.network.bind_address \"%s\" is not an address", bind);
		return FALSE;
	}
	self->net_context = g_main_context_new();
	self->net_loop = g_main_loop_new(self->net_context, FALSE);
	g_main_context_push_thread_default(self->net_context);
	self->service = g_socket_service_new();
	sa = g_inet_socket_address_new(addr, port);
	if (!g_socket_listener_add_address(G_SOCKET_LISTENER(self->service), sa, G_SOCKET_TYPE_STREAM,
	                                   G_SOCKET_PROTOCOL_TCP, NULL, &effective, &local))
	{
		g_main_context_pop_thread_default(self->net_context);
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot listen on %s port %u: %s", bind, port, local->message);
		return FALSE;
	}
	self->port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(effective));
	g_signal_connect(self->service, "incoming", G_CALLBACK(on_incoming), self);
	g_socket_service_start(self->service);
	g_main_context_pop_thread_default(self->net_context);
	/* the web listener shares the network thread; set up before it runs */
	if (craft_config_get_boolean(self->config, "server.web.enabled") && !start_web(self, error))
	{
		g_socket_service_stop(self->service);
		g_socket_listener_close(G_SOCKET_LISTENER(self->service));
		return FALSE;
	}
	self->net_thread = g_thread_new("craft-net-listen", net_main, self);
	if (self->portal != NULL)
		craft_portal_start(self->portal);
	g_message("listening on %s port %u", bind, self->port);
	return TRUE;
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
craft_server_dispose(
	GObject *object
){
	CraftServer *self = CRAFT_SERVER(object);

	craft_server_stop(self, NULL);
	G_OBJECT_CLASS(craft_server_parent_class)->dispose(object);
}

static void
craft_server_finalize(
	GObject *object
){
	CraftServer *self = CRAFT_SERVER(object);

	g_clear_object(&self->auth);
	g_clear_pointer(&self->auth_server_names, g_strfreev);
	g_clear_pointer(&self->auth_keys_path, g_free);
	g_clear_pointer(&self->auth_waits, g_hash_table_unref);
	g_clear_object(&self->portal);
	g_clear_object(&self->map);
	g_clear_object(&self->portal_accounts);
	g_clear_pointer(&self->portal_url, g_free);
	g_clear_pointer(&self->map_seen, g_hash_table_unref);
	g_clear_pointer(&self->late_replies, g_async_queue_unref);
	g_clear_object(&self->web);
	g_free(self->web_motd);
	g_clear_object(&self->config);
	g_clear_object(&self->recipes);
	g_clear_object(&self->smelting);
	g_clear_object(&self->recipe_index);
	g_clear_pointer(&self->recipes_wire, g_variant_unref);
	g_clear_object(&self->refining);
	g_clear_pointer(&self->loot, g_hash_table_unref);
	craft_trade_clear(self);
	g_clear_pointer(&self->weather.flammable, g_hash_table_unref);
	g_clear_pointer(&self->weather.fragile, g_hash_table_unref);
	craft_server_mods_free(self);
	g_clear_object(&self->mods);
	g_clear_pointer(&self->commands, g_hash_table_unref);
	g_clear_object(&self->block_data);
	craft_grid_clear(self);
	craft_power_clear(self);
	g_clear_pointer(&self->net, craft_net_free);
	craft_vehicles_clear(self);
	craft_quests_free(self);
	craft_guide_stop(self);
	craft_robots_clear(self);
	craft_animals_clear(self);
	craft_claims_clear(self);
	if (default_server == self)
		default_server = NULL;
	craft_progression_clear(self);
	craft_spills_free(self);
	craft_pollution_free(self);
	craft_railway_free(self);
	craft_nuclear_free(self);
	craft_space_free(self);
	craft_ships_free(self);
	g_clear_pointer(&self->mars_logs, g_ptr_array_unref);
	g_clear_pointer(&self->mars_guards, g_hash_table_unref);
	g_mutex_clear(&self->mars_lock);
	craft_bodies_free(self);
	craft_party_free(self);
	craft_people_free(self);
	craft_residents_free(self);
	craft_territory_free(self);
	craft_hideout_free(self);
	craft_grid_store_free(self);
	g_clear_object(&self->gear);
	craft_server_mode_free(self);
	craft_rent_free(self);
	craft_ai_free(self);
	craft_compute_free(self);
	craft_let_free(self);
	craft_customers_free(self);
	craft_outages_free(self);
	craft_talk_free(self);
	craft_dealers_free(self);
	craft_librecoin_free(self);
	craft_internet_free(self);
	craft_rack_set_table(NULL);
	craft_jobs_free(self);
	craft_economy_free(self);
	if (self->combat != NULL && craft_combat_table_get_default() == self->combat)
		craft_combat_table_set_default(NULL);
	g_clear_object(&self->combat);
	craft_ears_clear(self);
	craft_gplstone_clear(self);
	craft_pistons_clear(self);
	craft_gases_free(self);
	if (self->processing != NULL && craft_processing_table_get_default() == self->processing)
		craft_processing_table_set_default(NULL);
	g_clear_object(&self->processing);
	g_clear_object(&self->crops);
	if (self->computer_ids != NULL)
	{
		g_clear_pointer(&self->computer_ids, g_hash_table_unref);
		g_mutex_clear(&self->computer_ids_lock);
	}
	craft_computer_net_clear(self);
	g_clear_object(&self->materials);
	g_clear_object(&self->items);
	g_clear_pointer(&self->parts, craft_parts_free);
	g_clear_object(&self->registry);
	g_clear_object(&self->generator);
	g_clear_object(&self->store);
	g_clear_pointer(&self->level, craft_level_info_free);
	g_clear_pointer(&self->regions, g_ptr_array_unref);
	g_clear_pointer(&self->section_owner, g_hash_table_unref);
	g_clear_pointer(&self->section_seen, g_hash_table_unref);
	g_clear_pointer(&self->sessions, g_hash_table_unref);
	g_clear_pointer(&self->handshakes, g_ptr_array_unref);
	g_clear_pointer(&self->handshake_started, g_hash_table_unref);
	g_clear_pointer(&self->incoming, g_async_queue_unref);
	g_clear_pointer(&self->loaded, g_async_queue_unref);
	g_clear_pointer(&self->chat, g_async_queue_unref);
	g_clear_pointer(&self->pending, g_hash_table_unref);
	g_clear_pointer(&self->pending_saves, g_hash_table_unref);
	g_clear_pointer(&self->world_dir, g_free);
	g_clear_pointer(&self->stop_reason, g_free);
	g_clear_pointer(&self->owner, g_free);
	g_clear_pointer(&self->new_level, craft_level_info_free);
	g_clear_pointer(&self->computer_shared_dir, g_free);
	g_clear_pointer(&self->computer_native_cache, g_free);
	g_mutex_clear(&self->level_lock);
	g_clear_pointer(&self->biome_cells, g_free);
	g_clear_pointer(&self->biome_names, g_ptr_array_unref);
	g_mutex_clear(&self->pending_lock);
	g_mutex_clear(&self->save_lock);
	g_cond_clear(&self->save_cond);
	g_mutex_clear(&self->barrier_lock);
	g_mutex_clear(&self->stats_lock);
	g_cond_clear(&self->barrier_cond);
	g_queue_free_full(self->held_chunks, (GDestroyNotify)chunk_result_free);
	craft_world_lock_release(self->lock_fd);
	G_OBJECT_CLASS(craft_server_parent_class)->finalize(object);
}

static void
craft_server_class_init(
	CraftServerClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = craft_server_dispose;
	object_class->finalize = craft_server_finalize;

	/**
	 * CraftServer::player-joined:
	 * @self: the server
	 * @name: the player's name
	 *
	 * A player passed the handshake.  Emitted on the server's tick
	 * thread: handlers must be thread safe (or forward to their own
	 * context with g_main_context_invoke()).
	 */
	signals[SIGNAL_PLAYER_JOINED] =
		g_signal_new("player-joined", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * CraftServer::player-left:
	 * @self: the server
	 * @name: the player's name
	 *
	 * A player left or was dropped.  Emitted on the tick thread.
	 */
	signals[SIGNAL_PLAYER_LEFT] =
		g_signal_new("player-left", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * CraftServer::stopped:
	 * @self: the server
	 * @reason: why
	 *
	 * The server stopped and saved the world.  Emitted on the thread that
	 * called craft_server_stop().
	 */
	signals[SIGNAL_STOPPED] =
		g_signal_new("stopped", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * CraftServer::mode-player-died:
	 * @self: the server
	 * @name: the player
	 * @cause: (nullable): what killed them ("fall", "zombie", "player:Name", ...)
	 *
	 * A player died (0.54), after the world mode decided what happens to
	 * what they carried.  Emitted on the tick thread, a tick or so after.
	 */
	signals[SIGNAL_MODE_PLAYER_DIED] =
		g_signal_new("mode-player-died", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_STRING);

	/**
	 * CraftServer::mode-player-respawned:
	 * @self: the server
	 * @name: the player
	 *
	 * A player came back after dying and was given the mode's respawn kit
	 * (0.54).  Emitted on the tick thread.
	 */
	signals[SIGNAL_MODE_PLAYER_RESPAWNED] =
		g_signal_new("mode-player-respawned", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * CraftServer::mode-tick:
	 * @self: the server
	 * @mode: the world's #CraftWorldMode
	 *
	 * Once a second of world time (0.54), for mods that run a mode's
	 * clockwork without subclassing it.  Emitted on the tick thread with
	 * the regions idle, like a command: a handler may run commands.
	 */
	signals[SIGNAL_MODE_TICK] =
		g_signal_new("mode-tick", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL, G_TYPE_NONE, 1, CRAFT_TYPE_WORLD_MODE);
}

/**
 * craft_server_emit_mode_event: (skip)
 * @self: the server
 * @kind: 0 died, 1 respawned, 2 the once-a-second tick
 * @player: (nullable): the player
 * @cause: (nullable): a death's cause
 *
 * Emits a world mode signal (the global tick only).
 */
void
craft_server_emit_mode_event(
	CraftServer *self,
	gint         kind,
	const gchar *player,
	const gchar *cause
){
	if (kind == 0)
		g_signal_emit(self, signals[SIGNAL_MODE_PLAYER_DIED], 0, player, cause);
	else if (kind == 1)
		g_signal_emit(self, signals[SIGNAL_MODE_PLAYER_RESPAWNED], 0, player);
	else if (self->world_mode != NULL)
		g_signal_emit(self, signals[SIGNAL_MODE_TICK], 0, self->world_mode);
}

static void
craft_server_init(
	CraftServer *self
){
	self->lock_fd = -1;
	g_mutex_init(&self->level_lock);
	g_mutex_init(&self->pending_lock);
	g_mutex_init(&self->save_lock);
	g_cond_init(&self->save_cond);
	g_mutex_init(&self->barrier_lock);
	g_mutex_init(&self->stats_lock);
	g_cond_init(&self->barrier_cond);
	self->held_chunks = g_queue_new();
	self->regions = g_ptr_array_new_with_free_func((GDestroyNotify)craft_tick_region_free);
	self->section_owner = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	self->section_seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	self->sessions = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)craft_session_free);
	self->handshakes = g_ptr_array_new();
	self->handshake_started = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	self->incoming = g_async_queue_new_full(g_object_unref);
	self->loaded = g_async_queue_new_full(chunk_result_free);
	self->chat = g_async_queue_new_full(chat_line_free);
	self->commands = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, mod_command_free);
	self->pending = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	self->pending_saves = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, save_item_release);
	self->auth_waits = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, auth_wait_free);
}

/* ── public API ──────────────────────────────────────────────────────── */

/**
 * craft_server_new:
 * @config: the configuration (its `server` section is read; referenced)
 * @world_dir: the world directory (created when missing)
 *
 * Returns: (transfer full): a stopped server; craft_server_start() runs it
 */
CraftServer *
craft_server_new(
	CraftConfig    *config,
	const gchar *world_dir
){
	CraftServer *self;

	g_return_val_if_fail(CRAFT_IS_CONFIG(config), NULL);
	g_return_val_if_fail(world_dir != NULL, NULL);

	self = g_object_new(CRAFT_TYPE_SERVER, NULL);
	self->config = g_object_ref(config);
	self->world_dir = g_strdup(world_dir);
	return self;
}

/*
 * thread_count:
 *
 * A configured thread count, where 0 means "decide from the CPU".
 */
static gint
thread_count(
	CraftConfig    *config,
	const gchar *key,
	gint         fallback
){
	gint n = (gint)craft_config_get_int(config, key);

	return (n > 0) ? n : MAX(1, fallback);
}

/**
 * craft_server_start:
 * @self: a stopped server
 * @listen: accept network connections (a dedicated server, or a LAN
 *   world); %FALSE serves only craft_server_add_connection()
 * @error: return location for a #GError
 *
 * Opens (or creates) the world and starts the tick, worker and network
 * threads.
 *
 * Returns: %TRUE when the server is running
 */
gboolean
craft_server_start(
	CraftServer  *self,
	gboolean   listen,
	GError   **error
){
	guint cpus = g_get_num_processors();

	g_return_val_if_fail(CRAFT_IS_SERVER(self), FALSE);
	g_return_val_if_fail(self->tick_thread == NULL, FALSE);

	self->section_size = (gint)craft_config_get_int(self->config, "server.performance.region_section_size");
	self->merge_radius = (gint)craft_config_get_int(self->config, "server.performance.region_merge_radius");
	self->view_h = (gint)craft_config_get_int(self->config, "server.performance.view_distance");
	self->view_v = (gint)craft_config_get_int(self->config, "server.performance.vertical_view_distance");
	self->chunk_sends_per_tick = (guint)craft_config_get_int(self->config, "server.performance.chunk_sends_per_tick");
	self->unload_delay_us = craft_config_get_int(self->config, "server.performance.chunk_unload_delay") * G_USEC_PER_SEC;
	self->tick_rate = (guint)craft_config_get_int(self->config, "server.performance.tick_rate");
	self->max_players = (guint)craft_config_get_int(self->config, "server.network.max_players");
	self->compress_threshold = (gsize)craft_config_get_int(self->config, "server.network.compression_threshold");
	self->max_packets_per_second = (guint)craft_config_get_int(self->config, "server.network.max_packets_per_second");
	self->timeout_us = craft_config_get_int(self->config, "server.network.timeout") * G_USEC_PER_SEC;
	self->single_threaded = craft_config_get_boolean(self->config, "debug.single_threaded_ticks");
	self->profile = craft_config_get_boolean(self->config, "debug.profile_ticks");
	self->spawn_monsters = craft_config_get_boolean(self->config, "server.gameplay.spawn_monsters");
	self->spawn_animals = craft_config_get_boolean(self->config, "server.gameplay.spawn_animals");
	self->keep_inventory = craft_config_get_boolean(self->config, "server.gameplay.keep_inventory");
	self->pvp = craft_config_get_boolean(self->config, "server.gameplay.pvp");

	/*
	 * Regions must stay at least 64 blocks apart so nothing a tick does
	 * (explosions, mob sight) can reach into another region.
	 */
	if (self->merge_radius * self->section_size * CRAFT_CHUNK_SIZE < 64)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG,
		            "region_merge_radius x region_section_size must keep regions 64 blocks apart (2 chunks)");
		return FALSE;
	}
	if (!setup_auth(self, error))
		return FALSE;
	if (!open_world(self, error))
		return FALSE;

	self->tick_pool = g_thread_pool_new(tick_worker, self,
	                                    thread_count(self->config, "server.performance.tick_threads", (gint)cpus),
	                                    FALSE, NULL);
	self->gen_pool = g_thread_pool_new(gen_worker, self,
	                                   thread_count(self->config, "server.performance.worker_threads",
	                                                MAX(2, (gint)cpus / 2)),
	                                   FALSE, NULL);
	/* one writer: region files are flushed in order */
	self->io_pool = g_thread_pool_new(io_worker, self, 1, FALSE, NULL);

	if (listen && !start_listener(self, error))
		return FALSE;
	g_atomic_int_set(&self->running, 1);
	self->tick_thread = g_thread_new("craft-server-tick", tick_main, self);
	return TRUE;
}

/**
 * craft_server_stop:
 * @self: a server
 * @reason: (nullable): told to every player
 *
 * Stops ticking, saves the world, disconnects everyone and joins every
 * thread.  Idempotent; also run when the last reference goes.
 */
void
craft_server_stop(
	CraftServer    *self,
	const gchar *reason
){
	g_return_if_fail(CRAFT_IS_SERVER(self));

	if (self->tick_thread == NULL)
		return;
	if (reason != NULL && self->stop_reason == NULL)
		self->stop_reason = g_strdup(reason);
	g_atomic_int_set(&self->running, 0);
	g_thread_join(g_steal_pointer(&self->tick_thread));
	craft_ai_stop(self);
	/* (what the last answers really cost is known only now) */
	craft_ai_save(self);
	craft_talk_save(self);

	if (self->service != NULL)
	{
		g_socket_service_stop(self->service);
		g_socket_listener_close(G_SOCKET_LISTENER(self->service));
		/* portal commands still queued answer that they never ran */
		{
			ChatLine *line;

			while ((line = g_async_queue_try_pop(self->chat)) != NULL)
				chat_line_free(line);
		}
		/* the portal answers whatever waits (tiles, commands, logins) while
		 * the network loop still runs */
		if (self->portal != NULL)
			craft_portal_shutdown(self->portal);
		/* WebSockets told to close by the last tick get a moment to say so */
		if (self->web != NULL)
			craft_web_stop(self->web, 1000);
		g_main_loop_quit(self->net_loop);
		g_thread_join(g_steal_pointer(&self->net_thread));
		g_clear_object(&self->web);
		g_clear_object(&self->service);
		g_clear_pointer(&self->net_loop, g_main_loop_unref);
		g_clear_pointer(&self->net_context, g_main_context_unref);
	}
	/* queued generation is pointless now; running jobs finish */
	g_thread_pool_free(g_steal_pointer(&self->gen_pool), TRUE, TRUE);
	g_thread_pool_free(g_steal_pointer(&self->io_pool), FALSE, TRUE);
	g_thread_pool_free(g_steal_pointer(&self->tick_pool), FALSE, TRUE);
	craft_world_lock_release(self->lock_fd);
	self->lock_fd = -1;
	if (self->mods != NULL)
		craft_mod_host_unload(self->mods);
	g_signal_emit(self, signals[SIGNAL_STOPPED], 0,
	              self->stop_reason != NULL ? self->stop_reason : "stopped");
}

/**
 * craft_server_is_running:
 * @self: a server
 *
 * Returns: %TRUE between a successful start and the last tick (a `/stop`
 *   command ends it from inside)
 */
gboolean
craft_server_is_running(
	CraftServer *self
){
	g_return_val_if_fail(CRAFT_IS_SERVER(self), FALSE);
	return g_atomic_int_get(&self->running) != 0;
}

/**
 * craft_server_set_paused:
 * @self: a server
 * @paused: whether the host's pause menu is open
 *
 * Asks a single-player world to pause (the integrated server's host calls
 * it as its pause menu opens and closes; any thread).  The world pauses
 * only while the host is its only player: with a second player online
 * (open to LAN) it keeps running.  craft_server_is_paused() says whether
 * it has.
 */
void
craft_server_set_paused(
	CraftServer *self,
	gboolean     paused
){
	g_return_if_fail(CRAFT_IS_SERVER(self));
	g_atomic_int_set(&self->pause_wanted, paused ? 1 : 0);
}

/**
 * craft_server_is_paused:
 * @self: a server
 *
 * Returns: %TRUE while the world is paused (from the first paused tick
 *   after craft_server_set_paused() until the first running one after it
 *   is lifted or a second player joins); any thread
 */
gboolean
craft_server_is_paused(
	CraftServer *self
){
	g_return_val_if_fail(CRAFT_IS_SERVER(self), FALSE);
	return g_atomic_int_get(&self->paused) != 0;
}

/**
 * craft_server_add_connection:
 * @self: a running server
 * @connection: a connection whose peer will send a HELLO (referenced)
 *
 * How the integrated server receives its local player.  Thread safe.
 */
void
craft_server_add_connection(
	CraftServer     *self,
	CraftConnection *connection
){
	g_return_if_fail(CRAFT_IS_SERVER(self));
	g_return_if_fail(CRAFT_IS_CONNECTION(connection));
	g_async_queue_push(self->incoming, g_object_ref(connection));
}

/**
 * craft_server_run_command:
 * @self: a running server
 * @line: a console command (`list`, `say hello`, `stop`, ...)
 *
 * Runs on the next tick, as an operator, answering on stdout.  Thread safe.
 */
void
craft_server_run_command(
	CraftServer    *self,
	const gchar *line
){
	ChatLine *cl;

	g_return_if_fail(CRAFT_IS_SERVER(self));
	g_return_if_fail(line != NULL);

	cl = g_new0(ChatLine, 1);
	cl->session_id = 0;
	cl->text = g_strdup(line);
	g_async_queue_push(self->chat, cl);
}

/**
 * craft_server_get_port:
 * @self: a server
 *
 * Returns: the TCP port it listens on, 0 when not listening
 */
guint16
craft_server_get_port(
	CraftServer *self
){
	g_return_val_if_fail(CRAFT_IS_SERVER(self), 0);
	return self->port;
}

/**
 * craft_server_get_web_port:
 * @self: a server
 *
 * Returns: the web listener's port (server.web), 0 when it is off
 */
guint16
craft_server_get_web_port(
	CraftServer *self
){
	g_return_val_if_fail(CRAFT_IS_SERVER(self), 0);
	return (self->web != NULL) ? craft_web_get_port(self->web) : 0;
}

/**
 * craft_server_get_web:
 * @self: a running server
 *
 * The web listener, for adding routes (a web portal's pages and JSON, a
 * mod's): add them before craft_server_start(); they are served when
 * server.web.enabled is on (otherwise the listener never listens).  See
 * #CraftWebHandler for what a route may touch.
 *
 * Returns: (transfer none) (nullable): the listener; %NULL once started
 *   without server.web.enabled
 */
CraftWeb *
craft_server_get_web(
	CraftServer *self
){
	g_return_val_if_fail(CRAFT_IS_SERVER(self), NULL);
	if (self->web == NULL && self->tick_thread == NULL)
		self->web = craft_web_new();
	return self->web;
}

/**
 * craft_server_get_recipe_index: (skip)
 * @self: a server
 *
 * Returns: (transfer none) (nullable): the recipe book's index (game and
 *   mods), read-only after start-up
 */
CraftRecipeIndex *
craft_server_get_recipe_index(
	CraftServer *self
){
	g_return_val_if_fail(CRAFT_IS_SERVER(self), NULL);
	return g_atomic_pointer_get(&self->recipe_index);
}

/**
 * craft_server_get_world_dir:
 * @self: a server
 *
 * Returns: (transfer none): the world directory
 */
const gchar *
craft_server_get_world_dir(
	CraftServer *self
){
	g_return_val_if_fail(CRAFT_IS_SERVER(self), NULL);
	return self->world_dir;
}

/**
 * craft_server_dup_level:
 * @self: a started server
 *
 * Returns: (transfer full) (nullable): a copy of the level record
 */
CraftLevelInfo *
craft_server_dup_level(
	CraftServer *self
){
	CraftLevelInfo *copy;

	g_return_val_if_fail(CRAFT_IS_SERVER(self), NULL);
	g_mutex_lock(&self->level_lock);
	copy = (self->level != NULL) ? craft_level_info_copy(self->level) : NULL;
	g_mutex_unlock(&self->level_lock);
	return copy;
}

/**
 * craft_server_get_stats:
 * @self: a server
 * @out: (out caller-allocates): the latest statistics
 */
void
craft_server_get_stats(
	CraftServer      *self,
	CraftServerStats *out
){
	g_return_if_fail(CRAFT_IS_SERVER(self));
	g_return_if_fail(out != NULL);
	g_mutex_lock(&self->stats_lock);
	*out = self->stats;
	g_mutex_unlock(&self->stats_lock);
}

/**
 * craft_server_set_new_level:
 * @self: a server, before craft_server_start()
 * @level: (nullable): the settings of a world created by this start
 *
 * When the world directory holds no world yet, it is made with @level's
 * name, seed, generator, game mode, difficulty and hardcore flag instead
 * of the server.world and server.gameplay settings (its heights and
 * border still come from the configuration).  An existing world keeps
 * its own; @level is then ignored.
 */
void
craft_server_set_new_level(
	CraftServer          *self,
	const CraftLevelInfo *level
){
	g_return_if_fail(CRAFT_IS_SERVER(self));

	g_clear_pointer(&self->new_level, craft_level_info_free);
	if (level != NULL)
		self->new_level = craft_level_info_copy(level);
}

/**
 * craft_server_set_owner:
 * @self: a server, before craft_server_start()
 * @player_name: (nullable): the single-player world's owner
 *
 * The owner is always an operator and always passes the whitelist.
 */
void
craft_server_set_owner(
	CraftServer    *self,
	const gchar *player_name
){
	g_return_if_fail(CRAFT_IS_SERVER(self));
	g_free(self->owner);
	self->owner = g_strdup(player_name);
}
