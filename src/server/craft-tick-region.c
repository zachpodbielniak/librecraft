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

#define SUN_UP_UNTIL    (12500)   /* the sun is up from tick 0 of a day to here */
#define CROWD           (0.8)     /* mobs nearer to each other than this edge apart */
#define MAX_PACKETS_PER_TICK (256)
#define BLOCK_STATES_MAX     (8192)   /* changes per BLOCK_STATES packet: 128 KiB */

/*
 * ChunkPacket (0.72):
 *
 * A CHUNK as it was last sent. Players near each other want the same
 * chunks, and writing one out costs far more than handing the packet to
 * one more connection. It counts while the chunk is the same object
 * (which the reference keeps true) at the same revision.
 */
typedef struct
{
	LrgVoxelChunk *chunk;         /* (owned) */
	guint64        revision;
	CraftPacket   *packet;        /* (owned) */
	guint64        used;          /* the region's tick */
} ChunkPacket;

/* ticks a packet nobody asks for is kept, and the most kept */
#define CHUNK_PACKET_TICKS (100)
#define CHUNK_PACKETS_MAX  (4096)
/* time a region gives a tick's CHUNKs before the rest wait for the next:
 * twenty players arriving at once must not stop the world */
#define VIEW_BUDGET_US     (10000)

static void
chunk_packet_free(
	gpointer data
){
	ChunkPacket *c = data;

	g_object_unref(c->chunk);
	craft_packet_unref(c->packet);
	g_free(c);
}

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
	r->entities = g_ptr_array_new_with_free_func(g_object_unref);
	craft_region_blocks_init(r);
	r->rng = id * 2654435761u + 1u;
	r->chunk_packets = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, chunk_packet_free);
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
	g_hash_table_unref(region->chunk_packets);
	g_clear_pointer(&region->coords, g_array_unref);
	g_clear_pointer(&region->growing, g_ptr_array_unref);
	g_clear_pointer(&region->growing_at, g_array_unref);
	g_clear_pointer(&region->grows, g_free);
	g_object_unref(region->world);
	g_hash_table_unref(region->sections);
	g_ptr_array_unref(region->sessions);
	g_ptr_array_unref(region->entities);
	craft_region_blocks_free(region);
	g_free(region);
}

/* ── helpers ─────────────────────────────────────────────────────────── */

/**
 * craft_region_chunk_coords: (skip)
 * @region: a region, owned by the calling thread
 *
 * The region's chunks for passes that sample them (random ticks, the
 * weather): x, y, z each, in order. Listing and sorting thousands of
 * them takes longer than those passes, so the list is made anew only
 * every ten ticks: a chunk in it may be gone, a new one may be missing.
 *
 * Returns: (transfer none) (element-type gint): the coordinates
 */
GArray *
craft_region_chunk_coords(
	CraftTickRegion *region
){
	if (region->coords == NULL || region->coords->len == 0 || region->ticks - region->coords_at >= 10)
	{
		g_clear_pointer(&region->coords, g_array_unref);
		region->coords = lrg_voxel_world_get_chunk_coords(region->world);
		region->coords_at = region->ticks;
	}
	return region->coords;
}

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

/**
 * craft_region_broadcast_block: (skip)
 * @region: a region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @id: the new block
 *
 * Tells every client of the region that holds the chunk about a change.
 */
void
craft_region_broadcast_block(
	CraftTickRegion *region,
	gint          x,
	gint          y,
	gint          z,
	guint16       id
){
	craft_region_broadcast_block_state(region, x, y, z, id, 0);
}

/**
 * craft_region_broadcast_block_state: (skip)
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @id: the block
 * @state: its state (0 for a plain block)
 *
 * Tells every player holding the chunk what the block now is.
 */
void
craft_region_broadcast_block_state(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          id,
	guint16          state
){
	CraftChunkPos cp;
	gint64 key;
	g_autoptr(CraftPacket) packet = NULL;
	guint i;

	craft_chunk_pos_from_block(x, y, z, &cp);
	key = craft_chunk_pos_key(&cp);
	packet = craft_packet_new_printf(CRAFT_PACKET_BLOCK_CHANGE, "(iiiqq)", x, y, z, id, state);
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (g_hash_table_contains(s->sent, &key))
			craft_connection_send(s->conn, packet);
	}
}

static void broadcast_cells (CraftTickRegion *region, GArray *changes, CraftPacketType type);

/**
 * craft_region_broadcast_block_states: (skip)
 * @region: the region
 * @changes: (element-type LrgVoxelFluidChange): changed cells (their new
 *   id and state are sent)
 *
 * Tells every player what changed in the chunks it holds, in BLOCK_STATES
 * packets of at most BLOCK_STATES_MAX changes (a packet stays far below
 * the protocol's size limit however large the flood).
 */
void
craft_region_broadcast_block_states(
	CraftTickRegion *region,
	GArray          *changes
){
	broadcast_cells(region, changes, CRAFT_PACKET_BLOCK_STATES);
}

/**
 * craft_region_broadcast_cell_fluids: (skip)
 * @region: the region
 * @changes: (element-type LrgVoxelFluidChange): changed waterlogged cells
 *   (their new fluid and its state are sent; the box block stays)
 *
 * As craft_region_broadcast_block_states(), in CELL_FLUIDS packets (0.35.1).
 */
void
craft_region_broadcast_cell_fluids(
	CraftTickRegion *region,
	GArray          *changes
){
	broadcast_cells(region, changes, CRAFT_PACKET_CELL_FLUIDS);
}

/* broadcast_cells: the changes of @changes, as packets of @type with
 * (x, y, z, id, state) entries: one packet per chunk (more for a great
 * flood), handed to every player who holds that chunk (0.72; it was a
 * packet built for each player) */
static void
broadcast_cells(
	CraftTickRegion *region,
	GArray          *changes,
	CraftPacketType  type
){
	g_autoptr(GHashTable) chunks = NULL;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint i;
	guint j;

	if (changes == NULL || changes->len == 0 || region->sessions->len == 0)
		return;
	/* the changes by chunk, each chunk's in their order */
	chunks = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, (GDestroyNotify)g_array_unref);
	for (j = 0; j < changes->len; j++)
	{
		LrgVoxelFluidChange *c = &g_array_index(changes, LrgVoxelFluidChange, j);
		CraftChunkPos cp;
		gint64 key;
		GArray *list;

		craft_chunk_pos_from_block(c->x, c->y, c->z, &cp);
		key = craft_chunk_pos_key(&cp);
		list = g_hash_table_lookup(chunks, &key);
		if (list == NULL)
		{
			list = g_array_new(FALSE, FALSE, sizeof(guint));
			g_hash_table_insert(chunks, g_memdup2(&key, sizeof(key)), list);
		}
		g_array_append_val(list, j);
	}
	g_hash_table_iter_init(&iter, chunks);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		GArray *list = v;
		guint from;

		for (from = 0; from < list->len; from += BLOCK_STATES_MAX)
		{
			g_autoptr(CraftPacket) packet = NULL;

			for (i = 0; i < region->sessions->len; i++)
			{
				CraftSession *s = g_ptr_array_index(region->sessions, i);

				if (!g_hash_table_contains(s->sent, k))
					continue;
				/* built for the first who holds it */
				if (packet == NULL)
				{
					GVariantBuilder b;

					g_variant_builder_init(&b, G_VARIANT_TYPE("a(iiiqq)"));
					for (j = from; j < list->len && j < from + BLOCK_STATES_MAX; j++)
					{
						LrgVoxelFluidChange *c = &g_array_index(changes, LrgVoxelFluidChange, g_array_index(list, guint, j));

						g_variant_builder_add(&b, "(iiiqq)", c->x, c->y, c->z, c->new_id, c->new_state);
					}
					packet = craft_packet_new(type, g_variant_new("(@a(iiiqq))", g_variant_builder_end(&b)));
				}
				craft_connection_send(s->conn, packet);
			}
		}
	}
}

/* ── shared helpers (also used by craft-player.c) ────────────────────── */

/**
 * craft_region_spawn: (skip)
 * @self: the server
 * @region: the region it appears in
 * @entity: (transfer none): a new entity (referenced)
 *
 * Gives it an id and adds it to the region; clients see it on the
 * region's next visibility pass.
 */
void
craft_region_spawn(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftEntity     *entity
){
	craft_entity_set_id(entity, craft_server_next_id(self));
	g_ptr_array_add(region->entities, g_object_ref(entity));
}

/**
 * craft_region_sound: (skip)
 * @self: the server
 * @region: the region
 * @name: a sound under data/sounds, without ".ogg"
 * @x: where, world X
 * @y: world Y
 * @z: world Z
 *
 * Every player in the region hears it (SOUND); the client fades it by
 * distance.
 */
void
craft_region_sound(
	CraftServer     *self,
	CraftTickRegion *region,
	const gchar     *name,
	gdouble          x,
	gdouble          y,
	gdouble          z
){
	guint i;

	(void)self;
	for (i = 0; i < region->sessions->len; i++)
		craft_session_send(g_ptr_array_index(region->sessions, i),
		                   craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", name, x, y, z, 1.0));
}

/**
 * craft_region_sound_near: (skip)
 * @region: the region
 * @name: a sound
 * @x: where, world X
 * @y: world Y
 * @z: world Z
 *
 * craft_region_sound() for what wiring can set off without end: only those
 * within earshot of a click or a door are sent it (0.124).
 */
void
craft_region_sound_near(
	CraftTickRegion *region,
	const gchar     *name,
	gdouble          x,
	gdouble          y,
	gdouble          z
){
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (fabs(s->pos[0] - x) < 48.0 && fabs(s->pos[1] - y) < 48.0 && fabs(s->pos[2] - z) < 48.0)
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", name, x, y, z, 1.0));
	}
}

/**
 * craft_region_spawn_item: (skip)
 * @self: the server
 * @region: the region
 * @pos: (array fixed-size=3): where
 * @stack: what
 * @velocity: (nullable) (array fixed-size=3): a throw, or %NULL for a small hop
 */
void
craft_region_spawn_item(
	CraftServer          *self,
	CraftTickRegion      *region,
	const gdouble        *pos,
	const CraftItemStack *stack,
	const gdouble        *velocity
){
	g_autoptr(CraftEntity) e = NULL;

	if (craft_item_stack_is_empty(stack))
		return;
	e = craft_item_entity_new(stack);
	craft_entity_set_position(e, pos[0], pos[1], pos[2]);
	if (velocity != NULL)
		craft_entity_set_velocity(e, velocity[0], velocity[1], velocity[2]);
	else
		craft_entity_set_velocity(e, g_random_double_range(-1.0, 1.0), 2.5, g_random_double_range(-1.0, 1.0));
	craft_region_spawn(self, region, e);
}

/**
 * craft_region_find_entity: (skip)
 * @region: a region
 * @id: an entity id
 *
 * Returns: (transfer none) (nullable): the live entity with @id
 */
CraftEntity *
craft_region_find_entity(
	CraftTickRegion *region,
	guint            id
){
	guint i;

	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);

		if (craft_entity_get_id(e) == id && !craft_entity_is_removed(e))
			return e;
	}
	return NULL;
}

/**
 * craft_region_apply_edits: (skip)
 * @self: the server
 * @region: the region whose shard changed
 * @edits: (element-type CraftBlockEdit): changes already made
 * @drop_chance: chance each destroyed block drops its item (explosions)
 *
 * Broadcasts changed blocks, lets falling blocks above emptied cells
 * fall (broadcasting those too), and rolls drops.
 */
void
craft_region_apply_edits(
	CraftServer     *self,
	CraftTickRegion *region,
	GArray          *edits,
	gdouble          drop_chance
){
	g_autoptr(GArray) falls = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	guint drops = 0;
	guint i;

	for (i = 0; i < edits->len; i++)
	{
		CraftBlockEdit *e = &g_array_index(edits, CraftBlockEdit, i);

		/* with the block's state as it now is (a placed block's facing) */
		craft_region_broadcast_block_state(region, e->x, e->y, e->z, e->new_id,
		                                   lrg_voxel_world_get_state(region->world, e->x, e->y, e->z));
		craft_region_block_changed(self, region, e->x, e->y, e->z, e->old_id, e->new_id);
		if (e->new_id == LRG_VOXEL_AIR || craft_fluid_is_fluid(self, e->new_id))
			craft_world_settle_falling(region->world, self->materials, e->x, e->y + 1, e->z, falls);
		if (drop_chance > 0.0 && e->new_id == LRG_VOXEL_AIR && drops < 64 &&
		    !craft_parts_is_spare_drop(self, edits, i) && !craft_wrecks_is_spare_drop(self, edits, i) && g_random_double() < drop_chance)
		{
			g_autoptr(GArray) items = craft_material_table_roll_drops(self->materials, e->old_id, NULL, g_random_int());
			gdouble pos[3] = { e->x + 0.5, e->y + 0.5, e->z + 0.5 };
			guint j;

			/* blasts harvest like bare hands do not: anything breakable drops itself */
			if (items->len == 0 && !craft_material_table_get(self->materials, e->old_id)->drops_nothing)
			{
				CraftItemStack self_drop = { e->old_id, 1, 0, 0 };

				g_array_append_val(items, self_drop);
			}
			for (j = 0; j < items->len; j++, drops++)
				craft_region_spawn_item(self, region, pos, &g_array_index(items, CraftItemStack, j), NULL);
		}
	}
	for (i = 0; i < falls->len; i++)
	{
		CraftBlockEdit *e = &g_array_index(falls, CraftBlockEdit, i);

		craft_region_broadcast_block(region, e->x, e->y, e->z, e->new_id);
		craft_region_block_changed(self, region, e->x, e->y, e->z, e->old_id, e->new_id);
	}
}

/**
 * craft_region_explode: (skip)
 * @self: the server
 * @region: the region
 * @pos: (array fixed-size=3): the centre
 * @power: blast power
 *
 * Destroys blocks, lights TNT it reaches (short fuses), lets what lost
 * its support fall, hurts and throws entities and players, and tells
 * clients.  Everything it touches is within 2 x power + 3 blocks, inside
 * the region.
 */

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

	g_variant_get(body, "(dddddb)", &x, &y, &z, &yaw, &pitch, &ground);
	level = self->level;
	if (s->dead)
		return;
	if (!isfinite(x) || !isfinite(y) || !isfinite(z) || !isfinite(yaw) || !isfinite(pitch))
	{
		kick(s, "invalid position");
		return;
	}
	/* a rider sits where the vehicle puts them, and a traveller waits where
	 * the portal put them for the ground to load: they only look around */
	if (s->vehicle != 0 || s->train != 0 || s->portal_pending || s->crew_wait > 0)
	{
		s->yaw = fmod(yaw, 360.0);
		s->pitch = CLAMP(pitch, -90.0, 90.0);
		s->moved = TRUE;
		return;
	}
	/* (nor where they were before they were put off a train, or into one, 0.121) */
	{
		gdouble to[3];

		to[0] = x;
		to[1] = y;
		to[2] = z;
		if (!craft_car_room_move_counts(region, s, to))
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
	    !craft_dimension_in_border(level->border, x, z) ||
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
	craft_player_moved(self, region, s);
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
		case CRAFT_PACKET_CHAT:
			{
				ChatLine *line = g_new0(ChatLine, 1);
				const gchar *text;

				g_variant_get(body, "(&s)", &text);
				line->session_id = s->id;
				line->text = g_utf8_make_valid(text, (gssize)MIN(strlen(text), 256));
				/* Fix: CWE-117 -- a line is one line: with a newline in it a
				 * player could put words in another's mouth, on screen and in the log */
				{
					gchar *p;

					for (p = line->text; *p != '\0'; p = g_utf8_next_char(p))
						if ((guchar)*p < 0x20 || *p == 0x7f)
							*p = ' ';
				}
				g_async_queue_push(self->chat, line);
				break;
			}
		case CRAFT_PACKET_KEEPALIVE:
			break;
		case CRAFT_PACKET_DISCONNECT:
			kick(s, "left the game");
			break;
		default:
			{
				/* the guide (0.71) hears of food eaten, drinks and bandages: one less of what was held */
				const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
				CraftItemStack was = (held != NULL) ? *held : (CraftItemStack){ 0, 0, 0, 0 };
				gboolean use = craft_packet_get_packet_type(packet) == CRAFT_PACKET_USE_ITEM;

				if (!craft_player_handle(self, region, s, packet))
					kick(s, "unexpected packet");
				else if (use && was.count > 0 && (held = craft_inventory_get(s->inventory, s->selected)) != NULL &&
				         (held->item != was.item || held->count < was.count))
					craft_guide_event_item(self, s, CRAFT_GUIDE_GOAL_CONSUME, was.item, 1);
			}
			break;
		}
	}
	/* (0.97) never the host: a slow computer that was half a minute over its
	 * first look at a city threw its own player out of its own world */
	if (now - s->last_heard > self->timeout_us && !CRAFT_IS_LOCAL_CONNECTION(s->conn))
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
 * Recomputes the chunks in view when the player entered a new chunk (or
 * the chunk ahead changed). Distance weighs vertical a little more so the
 * ground under the player arrives before the sky.
 *
 * 0.61: a fast player (driving, on a train, in an airship) also wants the
 * chunks around where they will be in LEAD_SECONDS, and everything is
 * ordered by its distance from that point: what lies ahead is requested
 * and sent first, what they have passed last, so a vehicle no longer
 * drives off the edge of the loaded world.
 */
#define LEAD_SECONDS (3.0)
#define LANDER_DOWN  (4)       /* chunks a lander's crew is always sent downwards, and how far around */
#define LANDER_WIDE  (1)

static void
add_wanted(
	GArray     *list,
	GHashTable *seen,
	const CraftChunkPos *p,
	const CraftChunkPos *lead
){
	Wanted w;
	gint dx = p->x - lead->x;
	gint dy = p->y - lead->y;
	gint dz = p->z - lead->z;

	w.key = craft_chunk_pos_key(p);
	if (g_hash_table_contains(seen, &w.key))
		return;
	g_hash_table_add(seen, g_memdup2(&w.key, sizeof(w.key)));
	w.dist = dx * dx + dz * dz + 2 * dy * dy;
	g_array_append_val(list, w);
}

static void
refresh_wanted(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftChunkPos c;
	CraftChunkPos lead;
	GArray *list;
	g_autoptr(GHashTable) seen = NULL;
	gint min_cy;
	gint max_cy;
	gint dx, dy, dz;
	gdouble ahead[3];
	gdouble reach;
	gdouble len;
	guint a;
	guint i;
	/* whoever lands a lander must know its height, however little they have
	 * chosen to see: the warning to fire comes at seventy blocks (0.97) */
	gint down = 0;

	/* (and a while after: one that hops would have them sent each time) */
	if (s->view_v < LANDER_DOWN)
	{
		if (craft_vehicles_flies_lander(region, s))
			s->view_down_for = self->tick_rate * 5;
		else if (s->view_down_for > 0)
			s->view_down_for--;
		down = (s->view_down_for > 0) ? LANDER_DOWN : 0;
	}

	craft_chunk_pos_from_block((gint)floor(s->pos[0]), (gint)floor(s->pos[1]), (gint)floor(s->pos[2]), &c);
	/* the point ahead: where its speed takes it, no further than half the view */
	reach = s->view_h * CRAFT_CHUNK_SIZE * 0.5;
	for (a = 0; a < 3; a++)
		ahead[a] = s->stream_vel[a] * LEAD_SECONDS;
	ahead[1] = 0.0;
	len = sqrt(ahead[0] * ahead[0] + ahead[2] * ahead[2]);
	if (len > reach)
		for (a = 0; a < 3; a++)
			ahead[a] *= reach / len;
	craft_chunk_pos_from_block((gint)floor(s->pos[0] + ahead[0]), (gint)floor(s->pos[1]), (gint)floor(s->pos[2] + ahead[2]), &lead);
	if (s->wanted_valid && s->wanted_down == down && c.x == s->wanted_center.x && c.y == s->wanted_center.y && c.z == s->wanted_center.z &&
	    lead.x == s->wanted_lead.x && lead.z == s->wanted_lead.z)
		return;
	s->wanted_center = c;
	s->wanted_lead = lead;
	s->wanted_down = down;
	s->wanted_valid = TRUE;

	min_cy = self->level->min_y >> CRAFT_CHUNK_SHIFT;
	max_cy = self->level->max_y >> CRAFT_CHUNK_SHIFT;
	list = g_array_new(FALSE, FALSE, sizeof(Wanted));
	seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	for (dy = -s->view_v; dy <= s->view_v; dy++)
	{
		gint cy = c.y + dy;

		if (cy < min_cy || cy > max_cy)
			continue;
		for (dz = -s->view_h; dz <= s->view_h; dz++)
			for (dx = -s->view_h; dx <= s->view_h; dx++)
			{
				CraftChunkPos p;

				if (dx * dx + dz * dz > s->view_h * s->view_h + s->view_h)
					continue;
				/* around the player, and (moving) around the point ahead too */
				p.x = c.x + dx;
				p.y = cy;
				p.z = c.z + dz;
				add_wanted(list, seen, &p, &lead);
				if (lead.x != c.x || lead.z != c.z)
				{
					p.x = lead.x + dx;
					p.z = lead.z + dz;
					add_wanted(list, seen, &p, &lead);
				}
			}
	}
	for (dy = s->view_v + 1; dy <= down && c.y - dy >= min_cy; dy++)
		for (dz = -LANDER_WIDE; dz <= LANDER_WIDE; dz++)
			for (dx = -LANDER_WIDE; dx <= LANDER_WIDE; dx++)
			{
				CraftChunkPos p;

				p.x = c.x + dx;
				p.y = c.y - dy;
				p.z = c.z + dz;
				add_wanted(list, seen, &p, &lead);
			}
	g_array_sort(list, compare_wanted);
	g_array_set_size(s->wanted, 0);
	for (i = 0; i < list->len; i++)
		g_array_append_val(s->wanted, g_array_index(list, Wanted, i).key);
	g_array_unref(list);
	s->wanted_next = 0;
	s->wanted_fresh = TRUE;
}

/* estimate_speed: the player's speed since the last view update (smoothed;
 * a jump of more than four chunks is a teleport, not a speed) */
static void
estimate_speed(
	CraftServer  *self,
	CraftSession *s
){
	gdouble tps = (gdouble)MAX(self->tick_rate, 1u);
	gdouble d[3];
	gdouble dd;
	guint a;

	if (!s->stream_seen)
	{
		memcpy(s->stream_prev, s->pos, sizeof(s->stream_prev));
		memset(s->stream_vel, 0, sizeof(s->stream_vel));
		s->stream_seen = TRUE;
		return;
	}
	for (a = 0; a < 3; a++)
		d[a] = s->pos[a] - s->stream_prev[a];
	dd = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
	for (a = 0; a < 3; a++)
		s->stream_vel[a] = (dd > (4.0 * CRAFT_CHUNK_SIZE) * (4.0 * CRAFT_CHUNK_SIZE)) ? 0.0
		                   : s->stream_vel[a] * 0.9 + d[a] * tps * 0.1;
	memcpy(s->stream_prev, s->pos, sizeof(s->stream_prev));
}

/* chunk_packet: @chunk as a CHUNK, the one sent before when it is the same still */
static CraftPacket *
chunk_packet(
	CraftTickRegion     *region,
	gint64               key,
	const CraftChunkPos *p,
	LrgVoxelChunk       *chunk
){
	ChunkPacket *c = g_hash_table_lookup(region->chunk_packets, &key);
	guint64 revision = lrg_voxel_chunk_get_revision(chunk);

	if (c == NULL || c->chunk != chunk || c->revision != revision)
	{
		g_autoptr(GBytes) bytes = lrg_voxel_chunk_to_bytes(chunk, FALSE);
		GVariant *blob = g_variant_new_from_bytes(G_VARIANT_TYPE_BYTESTRING, bytes, TRUE);

		c = g_new0(ChunkPacket, 1);
		c->chunk = g_object_ref(chunk);
		c->revision = revision;
		c->packet = craft_packet_new(CRAFT_PACKET_CHUNK, g_variant_new("(iii@ay)", p->x, p->y, p->z, blob));
		g_hash_table_replace(region->chunk_packets, g_memdup2(&key, sizeof(key)), c);
	}
	c->used = region->ticks;
	return c->packet;
}

/* prune_packets: once in a while, those nobody has asked for lately go
 * (all of them, when there are too many) */
static void
prune_packets(
	CraftTickRegion *region
){
	GHashTableIter iter;
	gpointer v;
	gboolean all = g_hash_table_size(region->chunk_packets) > CHUNK_PACKETS_MAX;

	if (!all && region->ticks % CHUNK_PACKET_TICKS != 0)
		return;
	g_hash_table_iter_init(&iter, region->chunk_packets);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (all || region->ticks - ((ChunkPacket *)v)->used > CHUNK_PACKET_TICKS)
			g_hash_table_iter_remove(&iter);
}

/* unload_left: chunks the client holds that left its view: tell it to drop them */
static void
unload_left(
	CraftSession *s
){
	g_autoptr(GHashTable) in_view = g_hash_table_new(g_int64_hash, g_int64_equal);
	GHashTableIter iter;
	gpointer k;
	guint i;

	for (i = 0; i < s->wanted->len; i++)
		g_hash_table_add(in_view, &g_array_index(s->wanted, gint64, i));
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
}

/*
 * update_view:
 *
 * Requests chunks the region lacks, sends loaded ones the client lacks
 * (at most chunk_sends_per_tick, and no more once the region's time for
 * it, @until, is over: then one each), and unloads ones far out of view.
 * A player who holds all they want costs nothing here (0.72).
 */
static void
update_view(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint64           until
){
	guint sends = 0;
	gboolean gap = FALSE;
	gboolean ask;
	guint i;

	estimate_speed(self, s);
	refresh_wanted(self, region, s);
	/* a request is renewed while it is waited for, four times a second */
	ask = s->wanted_fresh || region->ticks % MAX(self->tick_rate / 4, 1u) == 0;
	if (s->wanted_fresh)
	{
		unload_left(s);
		s->wanted_fresh = FALSE;
	}
	for (i = s->wanted_next; i < s->wanted->len; i++)
	{
		gint64 key = g_array_index(s->wanted, gint64, i);
		CraftChunkPos p;
		LrgVoxelChunk *chunk;

		if (!g_hash_table_contains(s->sent, &key))
		{
			craft_chunk_pos_from_key(key, &p);
			chunk = lrg_voxel_world_get_chunk(region->world, p.x, p.y, p.z);
			if (chunk != NULL && sends < self->chunk_sends_per_tick && (sends == 0 || g_get_monotonic_time() < until))
			{
				craft_connection_send(s->conn, chunk_packet(region, key, &p, chunk));
				g_hash_table_add(s->sent, g_memdup2(&key, sizeof(key)));
				sends++;
			}
			else
			{
				gap = TRUE;
				if (chunk == NULL && ask)
					craft_server_request_chunk(self, key);
			}
		}
		/* the next look starts at the first one still missing */
		if (!gap)
			s->wanted_next = i + 1;
	}
}

/* look_seated: whether @s sits in something, and which way that faces (0.97: a
 * driver stood in the cab, through its roof) */
static void
look_seated(
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftEntity *e = (s->vehicle != 0) ? craft_region_find_entity(region, s->vehicle) : NULL;

	s->sits = s->vehicle != 0 || s->train != 0;
	if (e != NULL && CRAFT_IS_VEHICLE(e))
	{
		CraftVehicleState st;

		craft_vehicle_get_state(CRAFT_VEHICLE(e), &st);
		s->seat_yaw = st.yaw;
	}
}

/* one packet for everybody who sees the same thing (0.110): a packet does not
 * change once it is made, and a connection takes a reference of its own.  With
 * fifty players about, making one for each viewer was a third of the tick */
static void
send_shared(
	CraftSession *viewer,
	CraftPacket  *packet
){
	craft_session_send(viewer, craft_packet_ref(packet));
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
	/* where each of them went, made when the first one sees it */
	g_autoptr(GPtrArray) moves = g_ptr_array_new_with_free_func((GDestroyNotify)craft_packet_unref);
	guint i;
	guint j;

	g_ptr_array_set_size(moves, (gint)region->sessions->len);
	/* (0.95) what everybody holds, for those who see them */
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		guint16 now[2];

		now[0] = (s->inventory != NULL && !s->dead) ? craft_inventory_get(s->inventory, s->selected)->item : CRAFT_ITEM_NONE;
		now[1] = (s->armour != NULL && !s->dead) ? craft_inventory_get(s->armour, CRAFT_ARMOUR_OFFHAND)->item : CRAFT_ITEM_NONE;
		s->held_changed = now[0] != s->held_told[0] || now[1] != s->held_told[1];
		s->held_told[0] = now[0];
		s->held_told[1] = now[1];
		look_seated(region, s);
	}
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
			gboolean fresh;

			/* (0.89) nor whoever is in a rocket already */
			if (other == viewer || other->kick != NULL || other->crew_wait > 0)
				continue;
			/* (0.97) nor the dead: they stood over their own bodies until they came
			 * back, in the way of whoever looked for what they carried */
			if (other->dead)
				continue;
			dx = other->pos[0] - viewer->pos[0];
			dz = other->pos[2] - viewer->pos[2];
			if (dx * dx + dz * dz > range * range)
				continue;
			g_hash_table_add(now_visible, GUINT_TO_POINTER(other->id));
			fresh = !g_hash_table_contains(viewer->visible, GUINT_TO_POINTER(other->id));
			if (fresh)
			{
				craft_session_send(viewer, craft_packet_new_printf(CRAFT_PACKET_PLAYER_ADD, "(usdddddbd)", other->id,
				                                             other->name, other->pos[0], other->pos[1],
				                                             other->pos[2], other->yaw, other->pitch, other->sits, other->seat_yaw));
			}
			else if (other->moved)
			{
				if (g_ptr_array_index(moves, j) == NULL)
					g_ptr_array_index(moves, j) = craft_packet_new_printf(CRAFT_PACKET_PLAYER_MOVE, "(udddddbd)", other->id,
					                                                      other->pos[0], other->pos[1], other->pos[2],
					                                                      other->yaw, other->pitch, other->sits, other->seat_yaw);
				send_shared(viewer, g_ptr_array_index(moves, j));
			}
			if (other->held_changed || (fresh && (other->held_told[0] != CRAFT_ITEM_NONE || other->held_told[1] != CRAFT_ITEM_NONE)))
				craft_session_send(viewer, craft_packet_new_printf(CRAFT_PACKET_HELD, "(uqq)", other->id, other->held_told[0],
				                                                   other->held_told[1]));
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


/* ── explosions ──────────────────────────────────────────────────────── */

/**
 * craft_region_explode: (skip)
 * @self: the server
 * @region: the region (its thread)
 * @pos: (array fixed-size=3): the centre
 * @power: blast power (TNT 4)
 * @party: the party of the player whose shot it was, 0: nobody's.  Its
 *   members, the shooter aside, are not hurt while they do not fight
 *   each other (0.72)
 * @owner: that player, 0: nobody
 *
 * Breaks blocks where claims allow it, hurts and throws what is near.
 */
void
craft_region_explode(
	CraftServer     *self,
	CraftTickRegion *region,
	const gdouble   *pos,
	gdouble          power,
	guint            party,
	guint            owner
){
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	g_autoptr(GArray) kept = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	guint16 tnt = lrg_voxel_block_registry_lookup(self->registry, "tnt");
	gdouble reach = power * 2.0;
	gint min[3];
	gint max[3];
	CraftEntityTick ctx;
	guint i;

	power = CLAMP(power, 0.0, CRAFT_MAX_EXPLOSION_POWER);
	/* a claim that forbids explosions (0.43) anywhere in its reach: no block breaks */
	if (craft_config_get_boolean(self->config, "server.gameplay.explosions_break_blocks") &&
	    craft_claims_area_allows(self, (gint)floor(pos[0] - reach) - 1, (gint)floor(pos[2] - reach) - 1,
	                             (gint)floor(pos[0] + reach) + 1, (gint)floor(pos[2] + reach) + 1, CRAFT_CLAIM_FLAG_EXPLOSIONS))
	{
		craft_world_explode(region->world, self->materials, pos, power, g_random_int(), edits);
		/* TNT caught in the blast lights with a short fuse instead of dropping */
		for (i = 0; i < edits->len; i++)
		{
			CraftBlockEdit *e = &g_array_index(edits, CraftBlockEdit, i);

			/* (0.76) a bunker's walls stand: the block is put back */
			if (craft_train_sites_guards(self, e->x, e->y, e->z))
			{
				lrg_voxel_world_set_voxel(region->world, e->x, e->y, e->z, e->old_id);
				continue;
			}
			if (e->old_id == tnt && tnt != LRG_VOXEL_AIR)
			{
				g_autoptr(CraftEntity) lit = craft_primed_tnt_new(10 + g_random_int_range(0, 20));

				craft_entity_set_position(lit, e->x + 0.5, e->y, e->z + 0.5);
				craft_region_spawn(self, region, lit);
				craft_region_broadcast_block(region, e->x, e->y, e->z, LRG_VOXEL_AIR);
				craft_region_block_changed(self, region, e->x, e->y, e->z, e->old_id, LRG_VOXEL_AIR);
			}
			else
			{
				g_array_append_val(kept, *e);
			}
		}
		/* (0.94) windows go further off than walls */
		craft_ears_windows(self, region, pos, power, kept);
		craft_region_apply_edits(self, region, kept, 1.0 / MAX(power, 1.0));

		/* structures that lost their support come down */
		g_array_set_size(edits, 0);
		for (i = 0; i < 3; i++)
		{
			min[i] = (gint)floor(pos[i] - reach) - 1;
			max[i] = (gint)floor(pos[i] + reach) + 1;
		}
		/*
		 * Search the full 64 blocks up: a tower whose base was blown out
		 * must be inside the box whole, or its top would count as support
		 * from outside and the tower would stay up (or tear apart).
		 */
		max[1] = min[1] + 63;
		craft_world_collapse(region->world, self->materials, min, max, edits);
		for (i = 0; i < edits->len; i++)
		{
			CraftBlockEdit *e = &g_array_index(edits, CraftBlockEdit, i);

			/* a falling chest or furnace keeps its block but spills its contents */
			craft_region_broadcast_block(region, e->x, e->y, e->z, e->new_id);
			craft_region_block_changed(self, region, e->x, e->y, e->z, e->old_id, e->new_id);
		}
	}

	craft_train_sites_exploded(self, region, pos, power);

	/* hurt and throw what is near: damage falls off with distance */
	ctx.server = self;
	ctx.region = region;
	ctx.dt = 1.0 / self->tick_rate;
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gdouble p[3];
		gdouble d;
		gdouble f;

		if (craft_entity_is_removed(e))
			continue;
		craft_entity_get_position(e, p);
		d = sqrt((p[0] - pos[0]) * (p[0] - pos[0]) + (p[1] - pos[1]) * (p[1] - pos[1]) + (p[2] - pos[2]) * (p[2] - pos[2]));
		if (d >= reach)
			continue;
		f = 1.0;
		/* (0.94) what stands between takes its part, and a way round is longer */
		if (!CRAFT_IS_ITEM_ENTITY(e) && !CRAFT_IS_PRIMED_TNT(e))
		{
			gdouble middle[3] = { p[0], p[1] + 0.6, p[2] };

			f = craft_ears_shelter(region, pos, middle, &d);
			if (d >= reach)
				continue;
		}
		f *= 1.0 - d / reach;
		if (CRAFT_IS_ITEM_ENTITY(e))
			craft_entity_remove(e);
		else if (CRAFT_IS_PRIMED_TNT(e))
			craft_entity_set_velocity(e, (p[0] - pos[0]) * f * 4.0, 6.0 * f, (p[2] - pos[2]) * f * 4.0);
		else
		{
			craft_entity_hurt(e, &ctx, f * 7.0 * power, 0);
			craft_entity_set_velocity(e, (p[0] - pos[0]) / MAX(d, 0.1) * f * 12.0, 8.0 * f,
			                          (p[2] - pos[2]) / MAX(d, 0.1) * f * 12.0);
		}
	}
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		gdouble d = sqrt((s->pos[0] - pos[0]) * (s->pos[0] - pos[0]) + (s->pos[1] + 0.9 - pos[1]) * (s->pos[1] + 0.9 - pos[1]) +
		                 (s->pos[2] - pos[2]) * (s->pos[2] - pos[2]));

		gdouble f = 0.0;

		if (d < reach)
		{
			gdouble middle[3] = { s->pos[0], s->pos[1] + 0.9, s->pos[2] };

			f = craft_ears_shelter(region, pos, middle, &d);
			f *= MAX(1.0 - d / reach, 0.0);
		}
		if (f > 0.0 && (party == 0 || s->party_id != party || s->party_fire || s->id == owner))
			craft_player_hurt_by(self, region, s, f * 7.0 * power, "explosion");
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_EXPLOSION, "(dddd)", pos[0], pos[1], pos[2], power));
	}
	craft_ears_blast(self, region, pos, power);
}

/* ── the entity tick context ─────────────────────────────────────────── */

/**
 * craft_entity_tick_get_world:
 * @ctx: a tick context
 *
 * Returns: (transfer none): the region's world shard
 */
LrgVoxelWorld *
craft_entity_tick_get_world(
	CraftEntityTick *ctx
){
	return ctx->region->world;
}

/**
 * craft_entity_tick_get_dt:
 * @ctx: a tick context
 *
 * Returns: seconds per tick
 */
gdouble
craft_entity_tick_get_dt(
	CraftEntityTick *ctx
){
	return ctx->dt;
}

/**
 * craft_entity_tick_get_recipes:
 * @ctx: a tick context
 *
 * Returns: (transfer none): the server's crafting recipes (read-only; an
 *   auto-crafter matches its grid against them, 0.35)
 */
CraftRecipeBook *
craft_entity_tick_get_recipes(
	CraftEntityTick *ctx
){
	return ctx->server->recipes;
}

/**
 * craft_entity_tick_get_time:
 * @ctx: a tick context
 *
 * Returns: world time in ticks
 */
guint64
craft_entity_tick_get_time(
	CraftEntityTick *ctx
){
	return craft_server_get_level_time(ctx->server);
}

/**
 * craft_entity_tick_get_difficulty:
 * @ctx: a tick context
 *
 * Returns: the world's difficulty
 */
CraftDifficulty
craft_entity_tick_get_difficulty(
	CraftEntityTick *ctx
){
	return ctx->server->level->difficulty;
}

/**
 * craft_entity_tick_get_items:
 * @ctx: a tick context
 *
 * Returns: (transfer none): the item registry
 */
CraftItemRegistry *
craft_entity_tick_get_items(
	CraftEntityTick *ctx
){
	return ctx->server->items;
}

/**
 * craft_entity_tick_find_player:
 * @ctx: a tick context
 * @pos: (array fixed-size=3): from where
 * @range: how far to look
 * @out_id: (out) (optional): the nearest living survival or creative player
 * @out_pos: (out caller-allocates) (optional) (array fixed-size=3): its feet
 *
 * Returns: whether such a player is within @range (spectators and the
 *   dead are not found)
 */
gboolean
craft_entity_tick_find_player(
	CraftEntityTick *ctx,
	const gdouble   *pos,
	gdouble          range,
	guint           *out_id,
	gdouble         *out_pos
){
	CraftSession *best = NULL;
	gdouble best_d = range * range;
	guint i;

	for (i = 0; i < ctx->region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);
		gdouble dx = s->pos[0] - pos[0];
		gdouble dy = s->pos[1] - pos[1];
		gdouble dz = s->pos[2] - pos[2];
		gdouble d = dx * dx + dy * dy + dz * dz;

		/* (0.91) a stealth suit: seen at half the distance */
		if (s->hidden)
			d *= 4.0;
		if (s->dead || s->kick != NULL || s->mode == CRAFT_GAME_MODE_SPECTATOR || d > best_d)
			continue;
		/* nobody attacks a player in a hideout (0.59), or just back in the world (0.96) */
		if (craft_player_untouchable(ctx->server, s))
			continue;
		best = s;
		best_d = d;
	}
	if (best == NULL)
		return FALSE;
	if (out_id != NULL)
		*out_id = best->id;
	if (out_pos != NULL)
	{
		out_pos[0] = best->pos[0];
		out_pos[1] = best->pos[1];
		out_pos[2] = best->pos[2];
	}
	return TRUE;
}

/**
 * craft_entity_tick_walled:
 * @ctx: the region's tick context
 * @from: (array fixed-size=3): a mob's position
 * @to: (array fixed-size=3): who it would hit
 *
 * Returns: whether the wall of a train's car is between them (0.76)
 */
gboolean
craft_entity_tick_walled(
	CraftEntityTick *ctx,
	const gdouble   *from,
	const gdouble   *to
){
	return craft_train_horde_shields(ctx->server, from, to);
}

/**
 * craft_entity_tick_can_strike:
 * @ctx: the region's tick context
 * @from: (array fixed-size=3): a mob's position
 * @tall: how tall the mob is
 * @to: (array fixed-size=3): the feet of who it would hit
 *
 * Whether a blow or a bite gets from one to the other (0.98).  The distance
 * alone decided before, and a zombie bit through the wall of a shelter, down
 * through its roof and up through the floor.  One free line from its knees or
 * its chest to the legs, the body or the head of the other is enough: over a
 * fence, round the edge of a stair and through an open door it still lands.
 * A giant strikes from up there as well: down into a hole, and over a wall
 * that only hides who stands behind it.
 *
 * Returns: whether nothing solid is between them
 */
gboolean
craft_entity_tick_can_strike(
	CraftEntityTick *ctx,
	const gdouble   *from,
	gdouble          tall,
	const gdouble   *to
){
	/* (never from over its own head: a spider bit across a step that its player
	 * could not hit it over) */
	const gdouble arms[] = { MIN(1.3, tall * 0.72), MIN(0.4, tall * 0.4), tall * 0.8 };
	static const gdouble parts[] = { 1.5, 0.9, 0.3 };
	guint i;
	guint k;

	if (craft_entity_tick_walled(ctx, from, to))
		return FALSE;
	for (i = 0; i < ((tall >= 3.0) ? 3u : 2u); i++)
		for (k = 0; k < G_N_ELEMENTS(parts); k++)
		{
			gdouble d[3] = { to[0] - from[0], to[1] + parts[k] - from[1] - arms[i], to[2] - from[2] };
			gdouble far_ = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
			LrgVoxelRayHit hit;

			if (far_ < 0.05 ||
			    !lrg_voxel_world_raycast(ctx->region->world, LRG_VOXEL_RAY_COLLIDABLE, from[0], from[1] + arms[i], from[2],
			                             d[0] / far_, d[1] / far_, d[2] / far_, far_, &hit))
				return TRUE;
		}
	return FALSE;
}

/**
 * craft_entity_tick_keep_out:
 * @ctx: the region's tick context
 * @pos: (array fixed-size=3): a mob's position
 * @vel: (array fixed-size=3) (inout): its velocity
 *
 * Mobs do not walk into a hideout (0.59): the step that would take one in
 * is stopped.
 */
void
craft_entity_tick_keep_out(
	CraftEntityTick *ctx,
	const gdouble   *pos,
	gdouble         *vel
){
	craft_hideout_keep_out(ctx->server, pos, vel, ctx->dt);
}

/**
 * craft_entity_tick_crowd:
 * @ctx: the region's tick context
 * @entity: a mob
 * @pos: (array fixed-size=3): its position
 * @vel: (array fixed-size=3) (inout): its velocity
 *
 * Mobs that stand in one another edge apart (0.97): a horde is a crowd, not
 * a stack.
 */
void
craft_entity_tick_crowd(
	CraftEntityTick *ctx,
	CraftEntity     *entity,
	const gdouble   *pos,
	gdouble         *vel
){
	guint i;

	for (i = 0; i < ctx->region->entities->len; i++)
	{
		CraftEntity *o = g_ptr_array_index(ctx->region->entities, i);
		gdouble at[3];
		gdouble dx;
		gdouble dz;
		gdouble d;

		if (o == entity || !CRAFT_IS_MOB(o) || craft_entity_is_removed(o))
			continue;
		craft_entity_get_position(o, at);
		dx = pos[0] - at[0];
		dz = pos[2] - at[2];
		if (fabs(dx) >= CROWD || fabs(dz) >= CROWD || fabs(pos[1] - at[1]) >= 1.5)
			continue;
		d = sqrt(dx * dx + dz * dz);
		if (d >= CROWD)
			continue;
		/* in the very same place: each its own way, by its number */
		if (d < 0.01)
		{
			gdouble a = (craft_entity_get_id(entity) * 2.399963);

			dx = cos(a);
			dz = sin(a);
			d = 1.0;
			vel[0] += dx * 1.6;
			vel[2] += dz * 1.6;
			continue;
		}
		vel[0] += dx / d * (CROWD - d) * 2.2;
		vel[2] += dz / d * (CROWD - d) * 2.2;
	}
}

/**
 * craft_entity_tick_anyone_near:
 * @ctx: the region's tick context
 * @pos: (array fixed-size=3): a position
 * @range: blocks
 *
 * Whether any player at all (spectators included, not the dead) is within
 * @range: what keeps a monster from despawning.  A spectator is not a
 * target (craft_entity_tick_find_player() skips them) but still someone
 * watching: before 0.34 a world seen only by a spectator lost every monster
 * at once.
 *
 * Returns: whether someone is within @range
 */
gboolean
craft_entity_tick_anyone_near(
	CraftEntityTick *ctx,
	const gdouble   *pos,
	gdouble          range
){
	guint i;

	for (i = 0; i < ctx->region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);
		gdouble dx = s->pos[0] - pos[0];
		gdouble dy = s->pos[1] - pos[1];
		gdouble dz = s->pos[2] - pos[2];

		/* (0.97) somebody who lies there dead and has not come back yet counts:
		 * what killed them was gone in the same moment, and a camp with it */
		if (s->kick == NULL && dx * dx + dy * dy + dz * dz <= range * range)
			return TRUE;
	}
	return FALSE;
}

/**
 * craft_entity_tick_hurt_player:
 * @ctx: a tick context
 * @player: a player id
 * @amount: damage
 */
void
craft_entity_tick_hurt_player(
	CraftEntityTick *ctx,
	guint            player,
	gdouble          amount
){
	guint i;

	for (i = 0; i < ctx->region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

		if (s->id == player)
			craft_player_hurt_by(ctx->server, ctx->region, s, amount, "mob");
	}
}

/**
 * craft_entity_tick_hurt_player_typed:
 * @ctx: a tick context
 * @player: a player id
 * @amount: damage
 * @type: a #CraftDamageType
 * @attacker: the entity's id
 * @from: (array fixed-size=3): where it struck from (a shield's direction)
 *
 * A mob's hit, through the player's armour (0.41).
 */
void
craft_entity_tick_hurt_player_typed(
	CraftEntityTick *ctx,
	guint            player,
	gdouble          amount,
	gint             type,
	guint            attacker,
	const gdouble   *from
){
	guint i;

	for (i = 0; i < ctx->region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

		if (s->id == player)
		{
			CraftDamage d;

			memset(&d, 0, sizeof(d));
			d.amount = amount;
			d.type = (CraftDamageType)CLAMP(type, 0, CRAFT_DAMAGE_N_TYPES - 1);
			d.attacker = attacker;
			d.lethal = TRUE;
			d.burn = (d.type == CRAFT_DAMAGE_FIRE) ? 3.0 : 0.0;
			craft_combat_hurt_player(ctx->server, ctx->region, s, &d, from);
			/* a zombie's bite may infect (0.58, the mode's chance) */
			{
				CraftEntity *e = craft_region_find_entity(ctx->region, attacker);

				if (e != NULL && craft_mob_is_zombie(e))
					craft_zombies_bitten(ctx->server, s);
			}
		}
	}
}

/**
 * craft_entity_tick_spawn:
 * @ctx: a tick context
 * @entity: (transfer none): a new entity
 */
void
craft_entity_tick_spawn(
	CraftEntityTick *ctx,
	CraftEntity     *entity
){
	craft_region_spawn(ctx->server, ctx->region, entity);
}

/**
 * craft_entity_tick_spawn_item:
 * @ctx: a tick context
 * @pos: (array fixed-size=3): where
 * @stack: what
 */
void
craft_entity_tick_spawn_item(
	CraftEntityTick      *ctx,
	const gdouble        *pos,
	const CraftItemStack *stack
){
	craft_region_spawn_item(ctx->server, ctx->region, pos, stack, NULL);
}

/**
 * craft_entity_tick_explode:
 * @ctx: a tick context
 * @pos: (array fixed-size=3): the centre
 * @power: blast power (TNT 4)
 */
void
craft_entity_tick_explode(
	CraftEntityTick *ctx,
	const gdouble   *pos,
	gdouble          power
){
	craft_region_explode(ctx->server, ctx->region, pos, power, 0, 0);
}

/* ── entities and spawning ───────────────────────────────────────────── */

static guint32
region_rand(
	CraftTickRegion *region
){
	/* xorshift32: deterministic per region, no locks */
	region->rng ^= region->rng << 13;
	region->rng ^= region->rng >> 17;
	region->rng ^= region->rng << 5;
	return region->rng;
}

/*
 * solid_at / open_at:
 *
 * For spawning: a standable floor and two free cells above it.
 */
static gboolean
solid_at(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);

	return id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_collidable(self->registry, id);
}

static gboolean
emits_light_near(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	gint dx;
	gint dy;
	gint dz;

	for (dy = -4; dy <= 4; dy++)
		for (dz = -6; dz <= 6; dz++)
			for (dx = -6; dx <= 6; dx++)
			{
				guint16 id = lrg_voxel_world_get_voxel(region->world, x + dx, y + dy, z + dz);

				if (id != LRG_VOXEL_AIR && lrg_voxel_block_registry_get_emission(self->registry, id) > 0)
					return TRUE;
			}
	return FALSE;
}

static gboolean
open_to_sky(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	gint dy;

	for (dy = 1; dy < 64; dy++)
	{
		if (solid_at(self, region, x, y + dy, z))
			return FALSE;
	}
	return TRUE;
}

static guint
count_mobs(
	CraftTickRegion *region,
	gboolean         hostile
){
	guint n = 0;
	guint i;

	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);

		if (CRAFT_IS_MOB(e) && !craft_entity_is_removed(e) && craft_mob_is_hostile(CRAFT_MOB(e)) == hostile)
			n++;
	}
	return n;
}

/* how far off an animal still is "here", and how many times as many as may be
 * there a region holds in all */
#define GAME_AROUND (64.0)
#define GAME_IN_ALL (6u)

/*
 * count_game:
 * @near: (nullable): where, or %NULL for all of them
 *
 * The wild animals of a region.  (0.97: everybody peaceful was counted, so six
 * townspeople, traders or sheep of one's own kept all game away.)  Those near
 * a player are counted for that player (0.109): two sheep in a hole two
 * hundred blocks behind it were all the badlands might have, and it walked
 * through empty country until it starved.
 */
static guint
count_game(
	CraftTickRegion *region,
	const gdouble   *near
){
	guint n = 0;
	guint i;

	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gdouble at[3];

		if (!CRAFT_IS_ANIMAL(e) || craft_entity_is_removed(e) || craft_animal_is_tame(CRAFT_ANIMAL(e)))
			continue;
		craft_entity_get_position(e, at);
		if (near == NULL || hypot(at[0] - near[0], at[2] - near[2]) <= GAME_AROUND)
			n++;
	}
	return n;
}

/* how many players share the game about a place */
static guint
players_near(
	CraftTickRegion *region,
	const gdouble   *near
){
	guint n = 0;
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		const CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (!s->dead && s->mode != CRAFT_GAME_MODE_SPECTATOR && hypot(s->pos[0] - near[0], s->pos[2] - near[2]) <= GAME_AROUND)
			n++;
	}
	return MAX(n, 1);
}

/* a tree: neither ground to stand on nor a roof, for an animal (0.109: none
 * ever lived in a jungle) */
static gboolean
is_tree(
	CraftServer *self,
	guint16      id
){
	const gchar *name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(self->registry, id) : NULL;

	return name != NULL && (g_str_has_suffix(name, "_leaves") || g_str_has_suffix(name, "_log"));
}

/* whether only trees are over a cell */
static gboolean
under_trees(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	gint dy;

	for (dy = 1; dy < 64; dy++)
		if (solid_at(self, region, x, y + dy, z) && !is_tree(self, lrg_voxel_world_get_voxel(region->world, x, y + dy, z)))
			return FALSE;
	return TRUE;
}

/* the ground of dry and of cold country, where little lives (0.97: nothing did,
 * and who set out across the badlands starved there) */
static gboolean
is_barren(
	CraftServer *self,
	guint16      id
){
	static const gchar *const ground[] = { "snow", "sand", "red_sand", "moss_block", "podzol", "mud", NULL };
	const gchar *name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(self->registry, id) : NULL;

	return name != NULL && (g_strv_contains(ground, name) || g_str_has_suffix(name, "_terracotta"));
}

/*
 * spawn_mobs:
 *
 * Once a second: monsters in the dark (at night under the open sky, or
 * anywhere under a roof or in the rock; trees are none, 0.118) away from lights, 24 to 40 blocks from a player;
 * animals on grass by day, and a few sheep and chickens in dry and cold
 * country.  The cap for monsters grows with the region's players, that for
 * animals holds for the country about each player.
 */
static void
spawn_mobs(
	CraftServer     *self,
	CraftTickRegion *region
){
	guint64 day_tick = craft_server_get_level_time(self) % 24000;
	gboolean night = day_tick >= 13000 && day_tick < 23000;
	guint players = region->sessions->len;
	guint i;
	gboolean mode_spawned;

	if (players == 0)
		return;
	/* (0.54) a world mode with its own spawn table spawns instead of the game's monsters */
	/* a village's guards and a compound's garrison (0.57) */
	craft_people_region_tick(self, region);
	craft_residents_region_tick(self, region);
	/* leases that ended: the tenant's things are kept for them (0.78) */
	craft_rent_region_tick(self, region);
	craft_territory_region_tick(self, region);
	/* hordes at night (0.58) */
	craft_zombies_region_tick(self, region);
	/* the lost base's sentinels (0.80) */
	craft_mars_base_region_tick(self, region);
	mode_spawned = craft_server_mode_spawn_tick(self, region);
	/* the night's monsters do not outlast it (0.97): a pack that found a
	 * player by night stood at the door all day before */
	{
		CraftEntityTick ctx;
		guint n = region->entities->len;

		memset(&ctx, 0, sizeof ctx);
		ctx.server = self;
		ctx.region = region;
		for (i = 0; i < n; i++)
		{
			CraftEntity *e = g_ptr_array_index(region->entities, i);
			gdouble at[3];

			if (!CRAFT_IS_MOB(e) || !craft_mob_get_nightly(CRAFT_MOB(e)) || craft_entity_is_removed(e))
				continue;
			craft_entity_get_position(e, at);
			/* (among trees as well, 0.118: a wood kept its pack all day) */
			craft_mob_in_the_sun(CRAFT_MOB(e), &ctx, day_tick < SUN_UP_UNTIL &&
			                     under_trees(self, region, (gint)floor(at[0]), (gint)floor(at[1]), (gint)floor(at[2])));
		}
	}
	for (i = 0; i < players; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		guint attempt;

		if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
			continue;
		for (attempt = 0; attempt < 3; attempt++)
		{
			gdouble a = (region_rand(region) % 6283) / 1000.0;
			gdouble r = 24.0 + region_rand(region) % 17;
			gint x = (gint)floor(s->pos[0] + cos(a) * r);
			gint z = (gint)floor(s->pos[2] + sin(a) * r);
			gint y;
			gboolean found = FALSE;
			gboolean hostile = (region_rand(region) % 4) != 0;

			for (y = (gint)s->pos[1] + 16; y > (gint)s->pos[1] - 24; y--)
			{
				if (solid_at(self, region, x, y - 1, z) && !solid_at(self, region, x, y, z) &&
				    !solid_at(self, region, x, y + 1, z) &&
				    lrg_voxel_world_get_voxel(region->world, x, y, z) == LRG_VOXEL_AIR &&
				    (hostile || !is_tree(self, lrg_voxel_world_get_voxel(region->world, x, y - 1, z))))
				{
					found = TRUE;
					break;
				}
			}
			if (!found)
				continue;
			/* the Moon (0.52), Mars and the crossing (0.79): nothing lives there */
			if (craft_dimension_airless(craft_dimension_at(x, z)))
				continue;
			/* the Deep (0.31): only its own monsters, dark or not (it has no
			 * sky; its glow does not keep them away), and no animals */
			if (craft_dimension_at(x, z) == CRAFT_DIMENSION_DEEP)
			{
				if (!self->spawn_monsters || self->level->difficulty == CRAFT_DIFFICULTY_PEACEFUL ||
				    count_mobs(region, TRUE) >= 8 * players || region_rand(region) % 2 != 0)
					continue;
				/* (0.97) a claim keeps them out here as well, and so do the quiet
				 * after somebody's return and a Colossus that is awake: that is a
				 * fight of its own, with crawlers of its own */
				{
					gdouble at[3] = { x + 0.5, y, z + 0.5 };

					if (!craft_claims_flag(self, x, z, CRAFT_CLAIM_FLAG_MONSTERS) || craft_player_quiet_near(region, at) ||
					    craft_endgame_colossus_near(region, at))
						continue;
				}
				{
					guint roll = region_rand(region) % 6;
					/* 0.41: cinder crawlers too */
					g_autoptr(CraftEntity) mob = craft_mob_new(roll < 2 ? CRAFT_TYPE_MAGMA_BRUTE
					                                           : roll < 4 ? CRAFT_TYPE_CINDER_CRAWLER : CRAFT_TYPE_ASH_WRAITH);

					craft_entity_set_position(mob, x + 0.5, y, z + 0.5);
					craft_region_spawn(self, region, mob);
				}
				continue;
			}
			if (hostile)
			{
				gboolean sky = open_to_sky(self, region, x, y, z);

				if (mode_spawned)
					continue;
				/* a claim may keep monsters out (0.43); a hideout always does (0.59) */
				if (!craft_claims_flag(self, x, z, CRAFT_CLAIM_FLAG_MONSTERS))
					continue;
				{
					gdouble at[3] = { x + 0.5, y, z + 0.5 };

					if (craft_hideout_safe(self, at) || craft_player_quiet_near(region, at))
						continue;
				}
				if (!self->spawn_monsters || self->level->difficulty == CRAFT_DIFFICULTY_PEACEFUL ||
				    count_mobs(region, TRUE) >= 8 * players ||
				    /* (the shade of a tree is no dark, 0.118: they came out of every
				     * wood at noon, one after another, for as long as one stood there) */
				    (!night && (sky || under_trees(self, region, x, y, z))) || emits_light_near(self, region, x, y, z) ||
				    craft_vehicles_light_tower_near(region, x, y, z))
					continue;
				{
					guint roll = region_rand(region) % 24;
					/* 0.41: now and then a scrap golem (at night on the surface) */
					g_autoptr(CraftEntity) mob = craft_mob_new((roll == 0 && sky) ? CRAFT_TYPE_SCRAP_GOLEM
					                                           : (roll % 3 == 0) ? CRAFT_TYPE_SPIDER : CRAFT_TYPE_ZOMBIE);

					craft_mob_set_nightly(CRAFT_MOB(mob), TRUE);
					craft_entity_set_position(mob, x + 0.5, y, z + 0.5);
					craft_region_spawn(self, region, mob);
				}
			}
			else
			{
				guint16 under = lrg_voxel_world_get_voxel(region->world, x, y - 1, z);
				gboolean barren = !craft_nature_is_grass(self, under);

				if (!self->spawn_animals || night || (barren && !is_barren(self, under)) ||
				    craft_dimension_at(x, z) != CRAFT_DIMENSION_OVERWORLD || !under_trees(self, region, x, y, z) ||
				    count_game(region, s->pos) >= (barren ? 2u : 6u) * players_near(region, s->pos) || count_game(region, NULL) >= 6 * GAME_IN_ALL * players || region_rand(region) % (barren ? 15 : 5) != 0)
					continue;
				{
					/* 0.42: cows, pigs, sheep and chickens (the last two live anywhere) */
					static const gchar *const kinds[] = { "sheep", "chicken", "cow", "pig" };
					g_autoptr(CraftEntity) cow = craft_animals_new(kinds[region_rand(region) % (barren ? 2 : G_N_ELEMENTS(kinds))]);

					craft_entity_set_position(cow, x + 0.5, y, z + 0.5);
					craft_region_spawn(self, region, cow);
				}
			}
		}
	}
}

/*
 * tick_entities:
 *
 * Every entity ticks once; ones spawned during the pass tick from the
 * next tick on.
 */
static void
tick_entities(
	CraftServer     *self,
	CraftTickRegion *region
){
	CraftEntityTick ctx;
	guint n = region->entities->len;
	guint i;

	ctx.server = self;
	ctx.region = region;
	ctx.dt = 1.0 / self->tick_rate;
	for (i = 0; i < n && i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);

		if (!craft_entity_is_removed(e))
			craft_entity_tick(e, &ctx);
	}
}

/*
 * update_entities:
 *
 * Each client is told about entities within its view distance (add,
 * move, remove), then removed entities leave the region.
 */
static void
update_entities(
	CraftServer     *self,
	CraftTickRegion *region
){
	gdouble range = (gdouble)(self->view_h * CRAFT_CHUNK_SIZE);
	g_autoptr(GHashTable) moved = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_autoptr(GHashTable) redescribed = g_hash_table_new(g_direct_hash, g_direct_equal);
	/* where each of them went, and what became of it, made when the first one sees it */
	g_autoptr(GPtrArray) moves = g_ptr_array_new_with_free_func((GDestroyNotify)craft_packet_unref);
	g_autoptr(GPtrArray) words = g_ptr_array_new_with_free_func((GDestroyNotify)craft_packet_unref);
	guint i;
	guint j;

	g_ptr_array_set_size(moves, (gint)region->entities->len);
	g_ptr_array_set_size(words, (gint)region->entities->len);
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);

		if (craft_entity_take_moved(e))
			g_hash_table_add(moved, e);
		if (craft_entity_take_data_changed(e))
			g_hash_table_add(redescribed, e);
	}
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *viewer = g_ptr_array_index(region->sessions, i);
		GHashTable *now = g_hash_table_new(g_direct_hash, g_direct_equal);
		GHashTableIter iter;
		gpointer id;

		for (j = 0; j < region->entities->len; j++)
		{
			CraftEntity *e = g_ptr_array_index(region->entities, j);
			guint eid = craft_entity_get_id(e);
			gdouble p[3];
			gdouble dx;
			gdouble dz;

			if (craft_entity_is_removed(e))
				continue;
			craft_entity_get_position(e, p);
			dx = p[0] - viewer->pos[0];
			dz = p[2] - viewer->pos[2];
			if (dx * dx + dz * dz > range * range)
				continue;
			g_hash_table_add(now, GUINT_TO_POINTER(eid));
			if (!g_hash_table_contains(viewer->visible_entities, GUINT_TO_POINTER(eid)))
				craft_session_send(viewer, craft_packet_new(CRAFT_PACKET_ENTITY_ADD,
				                   g_variant_new("(usdddd@a{sv})", eid, craft_entity_get_kind(e), p[0], p[1], p[2],
				                                 craft_entity_get_yaw(e), craft_entity_describe(e))));
			else
			{
				if (g_hash_table_contains(moved, e))
				{
					if (g_ptr_array_index(moves, j) == NULL)
						g_ptr_array_index(moves, j) = craft_packet_new_printf(CRAFT_PACKET_ENTITY_MOVE, "(udddd)", eid, p[0], p[1],
						                                                      p[2], craft_entity_get_yaw(e));
					send_shared(viewer, g_ptr_array_index(moves, j));
				}
				/* its data changed (0.33): a trailer hitched, lights switched */
				if (g_hash_table_contains(redescribed, e))
				{
					if (g_ptr_array_index(words, j) == NULL)
						g_ptr_array_index(words, j) = craft_packet_new(CRAFT_PACKET_ENTITY_DATA,
						                                               g_variant_new("(u@a{sv})", eid, craft_entity_describe(e)));
					send_shared(viewer, g_ptr_array_index(words, j));
				}
			}
		}
		g_hash_table_iter_init(&iter, viewer->visible_entities);
		while (g_hash_table_iter_next(&iter, &id, NULL))
		{
			if (!g_hash_table_contains(now, id))
				craft_session_send(viewer, craft_packet_new_printf(CRAFT_PACKET_ENTITY_REMOVE, "(u)", GPOINTER_TO_UINT(id)));
		}
		g_hash_table_unref(viewer->visible_entities);
		viewer->visible_entities = now;
	}
	for (i = 0; i < region->entities->len;)
	{
		if (craft_entity_is_removed(g_ptr_array_index(region->entities, i)))
			g_ptr_array_remove_index_fast(region->entities, i);
		else
			i++;
	}
}

/* phase_done: the time since @mark was @phase's (0.72) */
static void
phase_done(
	CraftTickRegion *region,
	CraftTickPhase   phase,
	gint64          *mark
){
	gint64 now = g_get_monotonic_time();

	region->phase_us[phase] += now - *mark;
	*mark = now;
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
	gint64 mark = start;
	guint i;

	if (self->region_hook != NULL)
		self->region_hook(self, region->id,
		                  region->sessions->len > 0 ? ((CraftSession *)g_ptr_array_index(region->sessions, 0))->name : NULL,
		                  self->region_hook_data);
	lrg_voxel_world_begin_batch(region->world);
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (craft_connection_is_closed(s->conn))
			kick(s, "connection lost");
		if (s->kick != NULL)
			continue;
		read_packets(self, region, s);
	}
	phase_done(region, CRAFT_TICK_PHASE_PACKETS, &mark);
	/* another player first each tick: when the time runs out it is not
	 * always the same ones who wait */
	prune_packets(region);
	region->view_first++;
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, (region->view_first + i) % region->sessions->len);

		if (s->kick == NULL)
			update_view(self, region, s, mark + VIEW_BUDGET_US);
	}
	phase_done(region, CRAFT_TICK_PHASE_VIEWS, &mark);
	tick_entities(self, region);
	phase_done(region, CRAFT_TICK_PHASE_ENTITIES, &mark);
	craft_region_tick_blocks(self, region);
	phase_done(region, CRAFT_TICK_PHASE_BLOCKS, &mark);
	craft_weather_region_tick(self, region);
	phase_done(region, CRAFT_TICK_PHASE_WEATHER, &mark);
	if (++region->ticks % self->tick_rate == 0)
		spawn_mobs(self, region);
	/* traders at the stalls near players (0.37) */
	craft_trade_region_tick(self, region);
	craft_dealers_region_tick(self, region);
	phase_done(region, CRAFT_TICK_PHASE_SPAWNING, &mark);
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (s->kick == NULL)
			craft_player_tick(self, region, s);
	}
	/* (what was built or blown up since: nothing waits while regions are made anew) */
	craft_gplstone_settle(self, region);
	lrg_voxel_world_end_batch(region->world);
	phase_done(region, CRAFT_TICK_PHASE_PLAYERS, &mark);
	update_players(self, region);
	update_entities(self, region);
	/* the shard's dirty list is for renderers; the server has none */
	g_array_unref(lrg_voxel_world_take_dirty_chunks(region->world));
	phase_done(region, CRAFT_TICK_PHASE_SENDING, &mark);
	region->tick_us = g_get_monotonic_time() - start;
}
