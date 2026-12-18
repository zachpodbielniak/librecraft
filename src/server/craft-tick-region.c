/* craft-tick-region.c - one tick of one region, on one pool thread
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Everything a region tick touches belongs to the region: its world
 * shard, its sessions and their per-session state.  Two regions tick at
 * the same time on different threads without sharing anything but
 * thread-safe objects (connections, the chat queue, the chunk request
 * set).  The merge margin between regions (at least 64 blocks) means
 * nothing a player does here can reach a block another region owns.
 *
 * A tick, per session:
 *   1. read what the client sent (moves, digs, placements, chat),
 *   2. keep its view: request missing chunks, send loaded ones (nearest
 *      first, within a per-tick budget), forget ones out of range,
 * then once for the region:
 *   3. tell each client which other players it sees and where they moved.
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define MAX_PACKETS_PER_TICK (256)

/**
 * craft_tick_region_new: (skip)
 * @id: the region id (for logs and the debug overlay)
 * @registry: the shared block registry
 *
 * Returns: (transfer full): an empty region
 */
CraftTickRegion *
craft_tick_region_new(
	guint                  id,
	LrgVoxelBlockRegistry *registry
){
	CraftTickRegion *r;

	r = g_new0(CraftTickRegion, 1);
	r->id = id;
	r->world = lrg_voxel_world_new();
	lrg_voxel_world_set_registry(r->world, registry);
	r->sections = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	r->sessions = g_ptr_array_new();
	return r;
}

/**
 * craft_tick_region_free: (skip)
 * @region: (nullable): a region; its chunks must already be saved or moved
 */
void
craft_tick_region_free(
	CraftTickRegion *region
){
	if (region == NULL)
		return;
	g_object_unref(region->world);
	g_hash_table_unref(region->sections);
	g_ptr_array_unref(region->sessions);
	g_free(region);
}

/* ── helpers ─────────────────────────────────────────────────────────── */

/*
 * kick:
 *
 * Marks a session for removal; the global tick drops it after this tick.
 */
static void
kick(
	CraftSession   *s,
	const gchar *reason
){
	if (s->kick == NULL)
		s->kick = g_strdup(reason);
}

/*
 * broadcast_block:
 *
 * Tells every client of the region that holds the chunk about a change.
 */
static void
broadcast_block(
	CraftTickRegion *region,
	gint          x,
	gint          y,
	gint          z,
	guint16       id
){
	CraftChunkPos cp;
	gint64 key;
	g_autoptr(CraftPacket) packet = NULL;
	guint i;

	craft_chunk_pos_from_block(x, y, z, &cp);
	key = craft_chunk_pos_key(&cp);
	packet = craft_packet_new_printf(CRAFT_PACKET_BLOCK_CHANGE, "(iiiq)", x, y, z, id);
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (g_hash_table_contains(s->sent, &key))
			craft_connection_send(s->conn, packet);
	}
}

/*
 * in_reach:
 *
 * Whether the block centre is within reach of the player's eyes (with a
 * block of slack for latency).
 */
static gboolean
in_reach(
	CraftSession *s,
	gint       x,
	gint       y,
	gint       z
){
	gdouble dx = (x + 0.5) - s->pos[0];
	gdouble dy = (y + 0.5) - (s->pos[1] + CRAFT_PLAYER_EYE_HEIGHT);
	gdouble dz = (z + 0.5) - s->pos[2];

	return dx * dx + dy * dy + dz * dz <= (CRAFT_REACH + 1.5) * (CRAFT_REACH + 1.5);
}

/*
 * block_loaded:
 *
 * Edits are only allowed in chunks this region holds.
 */
static gboolean
block_loaded(
	CraftTickRegion *region,
	gint          x,
	gint          y,
	gint          z
){
	CraftChunkPos cp;

	craft_chunk_pos_from_block(x, y, z, &cp);
	return lrg_voxel_world_has_chunk(region->world, cp.x, cp.y, cp.z);
}

/*
 * box_hits_player:
 *
 * Whether a block at x, y, z would overlap any player of the region:
 * blocks cannot be placed inside people.
 */
static gboolean
box_hits_player(
	CraftTickRegion *region,
	gint          x,
	gint          y,
	gint          z
){
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (s->mode == CRAFT_GAME_MODE_SPECTATOR)
			continue;
		if (s->pos[0] + CRAFT_PLAYER_HALF_WIDTH > x && s->pos[0] - CRAFT_PLAYER_HALF_WIDTH < x + 1 &&
		    s->pos[2] + CRAFT_PLAYER_HALF_WIDTH > z && s->pos[2] - CRAFT_PLAYER_HALF_WIDTH < z + 1 &&
		    s->pos[1] + CRAFT_PLAYER_HEIGHT > y && s->pos[1] < y + 1)
			return TRUE;
	}
	return FALSE;
}

/* ── client packets ──────────────────────────────────────────────────── */

static void
handle_move(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	GVariant     *body
){
	gdouble x, y, z, yaw, pitch;
	gboolean ground;
	gdouble dx, dy, dz;
	gdouble limit;
	CraftLevelInfo *level;

	(void)region;
	g_variant_get(body, "(dddddb)", &x, &y, &z, &yaw, &pitch, &ground);
	level = self->level;
	if (!isfinite(x) || !isfinite(y) || !isfinite(z) || !isfinite(yaw) || !isfinite(pitch))
	{
		kick(s, "invalid position");
		return;
	}

	/*
	 * Movement is predicted by the client.  The server accepts it within
	 * the world and within a plausible distance per packet, and otherwise
	 * puts the player back where it last agreed.
	 */
	dx = x - s->pos[0];
	dy = y - s->pos[1];
	dz = z - s->pos[2];
	limit = (s->mode == CRAFT_GAME_MODE_SURVIVAL) ? 12.0 : 64.0;
	if (dx * dx + dy * dy + dz * dz > limit * limit ||
	    fabs(x) > level->border || fabs(z) > level->border ||
	    y < level->min_y - 64 || y > level->max_y + 256)
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_TELEPORT, "(ddddd)",
		                                        s->pos[0], s->pos[1], s->pos[2], s->yaw, s->pitch));
		return;
	}
	s->pos[0] = x;
	s->pos[1] = y;
	s->pos[2] = z;
	s->yaw = fmod(yaw, 360.0);
	s->pitch = CLAMP(pitch, -90.0, 90.0);
	s->on_ground = ground;
	s->moved = TRUE;
}

static void
handle_dig(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	GVariant     *body
){
	gint x, y, z;
	guint16 old;
	guint16 bedrock;

	g_variant_get(body, "(iii)", &x, &y, &z);
	if (s->mode == CRAFT_GAME_MODE_SPECTATOR || !in_reach(s, x, y, z) || !block_loaded(region, x, y, z) ||
	    y < self->level->min_y || y > self->level->max_y)
		goto refuse;
	old = lrg_voxel_world_get_voxel(region->world, x, y, z);
	bedrock = lrg_voxel_block_registry_lookup(self->registry, "bedrock");
	if (old == LRG_VOXEL_AIR || (old == bedrock && s->mode != CRAFT_GAME_MODE_CREATIVE))
		goto refuse;
	lrg_voxel_world_set_voxel(region->world, x, y, z, LRG_VOXEL_AIR);
	broadcast_block(region, x, y, z, LRG_VOXEL_AIR);
	return;

refuse:
	/* the client predicted the break: put its view right */
	if (block_loaded(region, x, y, z))
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_BLOCK_CHANGE, "(iiiq)", x, y, z,
		                                        lrg_voxel_world_get_voxel(region->world, x, y, z)));
}

static void
handle_place(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	GVariant     *body
){
	gint x, y, z;
	guint16 id;
	guint16 old;

	g_variant_get(body, "(iiiq)", &x, &y, &z, &id);
	if (s->mode == CRAFT_GAME_MODE_SPECTATOR || id == LRG_VOXEL_AIR ||
	    id >= lrg_voxel_block_registry_get_count(self->registry) ||
	    !in_reach(s, x, y, z) || !block_loaded(region, x, y, z) ||
	    y < self->level->min_y || y > self->level->max_y)
		goto refuse;
	old = lrg_voxel_world_get_voxel(region->world, x, y, z);
	/* only into air or a liquid, and never inside a player */
	if (old != LRG_VOXEL_AIR && lrg_voxel_block_registry_get_render_mode(self->registry, old) != LRG_VOXEL_RENDER_LIQUID)
		goto refuse;
	if (lrg_voxel_block_registry_is_collidable(self->registry, id) && box_hits_player(region, x, y, z))
		goto refuse;
	lrg_voxel_world_set_voxel(region->world, x, y, z, id);
	broadcast_block(region, x, y, z, id);
	return;

refuse:
	if (block_loaded(region, x, y, z))
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_BLOCK_CHANGE, "(iiiq)", x, y, z,
		                                        lrg_voxel_world_get_voxel(region->world, x, y, z)));
}

/*
 * read_packets:
 *
 * Drains what the client sent since the last tick (up to a cap, the rest
 * waits) and enforces the flood limit.
 */
static void
read_packets(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	gint64 now = g_get_monotonic_time();
	guint n;

	for (n = 0; n < MAX_PACKETS_PER_TICK && s->kick == NULL; n++)
	{
		g_autoptr(CraftPacket) packet = craft_connection_receive(s->conn, 0);
		GVariant *body;

		if (packet == NULL)
			break;
		s->last_heard = now;
		if (now - s->rate_window >= G_USEC_PER_SEC)
		{
			s->rate_window = now;
			s->rate_count = 0;
		}
		if (++s->rate_count > self->max_packets_per_second)
		{
			kick(s, "too many packets");
			break;
		}
		body = craft_packet_get_body(packet);
		switch (craft_packet_get_packet_type(packet))
		{
		case CRAFT_PACKET_MOVE:
			handle_move(self, region, s, body);
			break;
		case CRAFT_PACKET_DIG:
			handle_dig(self, region, s, body);
			break;
		case CRAFT_PACKET_PLACE:
			handle_place(self, region, s, body);
			break;
		case CRAFT_PACKET_CHAT:
			{
				ChatLine *line = g_new0(ChatLine, 1);
				const gchar *text;

				g_variant_get(body, "(&s)", &text);
				line->session_id = s->id;
				line->text = g_utf8_make_valid(text, MIN(strlen(text), 256));
				g_async_queue_push(self->chat, line);
				break;
			}
		case CRAFT_PACKET_KEEPALIVE:
			break;
		case CRAFT_PACKET_DISCONNECT:
			kick(s, "left the game");
			break;
		default:
			kick(s, "unexpected packet");
			break;
		}
	}
	if (now - s->last_heard > self->timeout_us)
		kick(s, "timed out");
}

/* ── the player's view of the world ──────────────────────────────────── */

typedef struct
{
	gint64 key;
	gint   dist;
} Wanted;

static gint
compare_wanted(
	gconstpointer a,
	gconstpointer b
){
	const Wanted *wa = a;
	const Wanted *wb = b;

	if (wa->dist != wb->dist)
		return (wa->dist < wb->dist) ? -1 : 1;
	return (wa->key < wb->key) ? -1 : (wa->key > wb->key);
}

/*
 * refresh_wanted:
 *
 * Recomputes the chunks in view, nearest first, when the player entered a
 * new chunk.  Distance weighs vertical a little more so the ground under
 * the player arrives before the sky.
 */
static void
refresh_wanted(
	CraftServer  *self,
	CraftSession *s
){
	CraftChunkPos c;
	GArray *list;
	gint min_cy;
	gint max_cy;
	gint dx, dy, dz;
	guint i;

	craft_chunk_pos_from_block((gint)floor(s->pos[0]), (gint)floor(s->pos[1]), (gint)floor(s->pos[2]), &c);
	if (s->wanted_valid && c.x == s->wanted_center.x && c.y == s->wanted_center.y && c.z == s->wanted_center.z)
		return;
	s->wanted_center = c;
	s->wanted_valid = TRUE;

	min_cy = self->level->min_y >> CRAFT_CHUNK_SHIFT;
	max_cy = self->level->max_y >> CRAFT_CHUNK_SHIFT;
	list = g_array_new(FALSE, FALSE, sizeof(Wanted));
	for (dy = -self->view_v; dy <= self->view_v; dy++)
	{
		gint cy = c.y + dy;

		if (cy < min_cy || cy > max_cy)
			continue;
		for (dz = -self->view_h; dz <= self->view_h; dz++)
		{
			for (dx = -self->view_h; dx <= self->view_h; dx++)
			{
				Wanted w;
				CraftChunkPos p;

				if (dx * dx + dz * dz > self->view_h * self->view_h + self->view_h)
					continue;
				p.x = c.x + dx;
				p.y = cy;
				p.z = c.z + dz;
				w.key = craft_chunk_pos_key(&p);
				w.dist = dx * dx + dz * dz + 2 * dy * dy;
				g_array_append_val(list, w);
			}
		}
	}
	g_array_sort(list, compare_wanted);
	g_array_set_size(s->wanted, 0);
	for (i = 0; i < list->len; i++)
		g_array_append_val(s->wanted, g_array_index(list, Wanted, i).key);
	g_array_unref(list);
}

/*
 * update_view:
 *
 * Requests chunks the region lacks, sends loaded ones the client lacks
 * (budgeted per tick and per region), and unloads ones far out of view.
 */
static void
update_view(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	GHashTable *in_view;
	GHashTableIter iter;
	gpointer k;
	guint sends;
	guint i;

	refresh_wanted(self, s);
	in_view = g_hash_table_new(g_int64_hash, g_int64_equal);
	sends = 0;
	for (i = 0; i < s->wanted->len; i++)
	{
		gint64 *key = &g_array_index(s->wanted, gint64, i);
		CraftChunkPos p;
		LrgVoxelChunk *chunk;

		g_hash_table_add(in_view, key);
		if (g_hash_table_contains(s->sent, key))
			continue;
		craft_chunk_pos_from_key(*key, &p);
		chunk = lrg_voxel_world_get_chunk(region->world, p.x, p.y, p.z);
		if (chunk == NULL)
		{
			craft_server_request_chunk(self, *key);
			continue;
		}
		if (sends >= self->chunk_sends_per_tick)
			continue;
		{
			g_autoptr(GBytes) bytes = lrg_voxel_chunk_to_bytes(chunk, FALSE);
			GVariant *blob = g_variant_new_from_bytes(G_VARIANT_TYPE_BYTESTRING, bytes, TRUE);

			craft_session_send(s, craft_packet_new(CRAFT_PACKET_CHUNK, g_variant_new("(iii@ay)", p.x, p.y, p.z, blob)));
		}
		g_hash_table_add(s->sent, g_memdup2(key, sizeof(gint64)));
		sends++;
	}

	/* chunks the client holds that left its view: tell it to drop them */
	g_hash_table_iter_init(&iter, s->sent);
	while (g_hash_table_iter_next(&iter, &k, NULL))
	{
		if (!g_hash_table_contains(in_view, k))
		{
			CraftChunkPos p;

			craft_chunk_pos_from_key(*(gint64 *)k, &p);
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHUNK_UNLOAD, "(iii)", p.x, p.y, p.z));
			g_hash_table_iter_remove(&iter);
		}
	}
	g_hash_table_unref(in_view);
}

/*
 * update_players:
 *
 * Each client is told about the region's other players within its view
 * distance, and where those that moved went.
 */
static void
update_players(
	CraftServer     *self,
	CraftTickRegion *region
){
	gdouble range = (gdouble)(self->view_h * CRAFT_CHUNK_SIZE);
	guint i;
	guint j;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *viewer = g_ptr_array_index(region->sessions, i);
		GHashTable *now_visible = g_hash_table_new(g_direct_hash, g_direct_equal);
		GHashTableIter iter;
		gpointer id;

		for (j = 0; j < region->sessions->len; j++)
		{
			CraftSession *other = g_ptr_array_index(region->sessions, j);
			gdouble dx;
			gdouble dz;

			if (other == viewer || other->kick != NULL)
				continue;
			dx = other->pos[0] - viewer->pos[0];
			dz = other->pos[2] - viewer->pos[2];
			if (dx * dx + dz * dz > range * range)
				continue;
			g_hash_table_add(now_visible, GUINT_TO_POINTER(other->id));
			if (!g_hash_table_contains(viewer->visible, GUINT_TO_POINTER(other->id)))
			{
				craft_session_send(viewer, craft_packet_new_printf(CRAFT_PACKET_PLAYER_ADD, "(usddddd)", other->id,
				                                             other->name, other->pos[0], other->pos[1],
				                                             other->pos[2], other->yaw, other->pitch));
			}
			else if (other->moved)
			{
				craft_session_send(viewer, craft_packet_new_printf(CRAFT_PACKET_PLAYER_MOVE, "(uddddd)", other->id,
				                                             other->pos[0], other->pos[1], other->pos[2],
				                                             other->yaw, other->pitch));
			}
		}
		/* players gone from view (or from the region) */
		g_hash_table_iter_init(&iter, viewer->visible);
		while (g_hash_table_iter_next(&iter, &id, NULL))
		{
			if (!g_hash_table_contains(now_visible, id))
				craft_session_send(viewer, craft_packet_new_printf(CRAFT_PACKET_PLAYER_REMOVE, "(u)", GPOINTER_TO_UINT(id)));
		}
		g_hash_table_unref(viewer->visible);
		viewer->visible = now_visible;
	}
	for (i = 0; i < region->sessions->len; i++)
		((CraftSession *)g_ptr_array_index(region->sessions, i))->moved = FALSE;
}

/**
 * craft_tick_region_tick: (skip)
 * @self: the server
 * @region: the region, owned by the calling thread for the tick
 *
 * Runs one tick of @region.
 */
void
craft_tick_region_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	gint64 start = g_get_monotonic_time();
	guint i;

	lrg_voxel_world_begin_batch(region->world);
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (craft_connection_is_closed(s->conn))
			kick(s, "connection lost");
		if (s->kick != NULL)
			continue;
		read_packets(self, region, s);
		if (s->kick == NULL)
			update_view(self, region, s);
	}
	lrg_voxel_world_end_batch(region->world);
	update_players(self, region);
	/* the shard's dirty list is for renderers; the server has none */
	g_array_unref(lrg_voxel_world_take_dirty_chunks(region->world));
	region->tick_us = g_get_monotonic_time() - start;
}
