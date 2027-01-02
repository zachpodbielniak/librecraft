/* craft-client-machines.c - blocks the client watches and draws as models
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The client keeps a table of the blocks in the chunks it holds that are
 * drawn as models (data/models.yaml) or have a sound of their own, with
 * their block states, so it can:
 *
 *   - say every frame where a model stands (craft-client-models.c draws
 *     them), turned by the block's facing, the pumpjack rocking while it
 *     runs;
 *   - find the nearest running machine of a kind for its sound loop and
 *     for the music (craft-client-audio.c).
 *
 * The table is filled when a chunk arrives (only chunks whose palette
 * holds such a block are scanned), updated by every block change and emptied
 * per chunk on unload.  A block with a model is made invisible in the
 * client's own registry, so the voxel mesher leaves a hole the model fills;
 * picking uses collision, so it is still targeted.
 *
 * Main thread only, like the rest of the client.
 */

#include "craft-client-private.h"

/* how far a running pumpjack leans to either side, degrees */
#define ROCK_DEGREES (0.12f * 180.0f / (gfloat)G_PI)

/* how far beyond white the lamps of a machine that lights nothing shine */
#define MACHINE_LAMP_SHINE (40u)

/* blocks tracked for sounds only (their boxes stay) */
static const gchar *const sound_only[] = { "furnace", "conveyor_drive", NULL };

/*
 * position_key:
 *
 * One 64-bit key per block position (x and z within ±2^25, y within
 * ±2^11, far beyond the world's bounds).
 */
static gint64
position_key(
	gint x,
	gint y,
	gint z
){
	return (gint64)((((guint64)(x + (1 << 25)) & 0x3ffffffu) << 38) |
	                (((guint64)(y + (1 << 11)) & 0xfffu) << 26) |
	                ((guint64)(z + (1 << 25)) & 0x3ffffffu));
}

/*
 * is_tracked:
 *
 * Whether block @id is one the table follows.
 */
static gboolean
is_tracked(
	CraftClient *self,
	guint16      id
){
	/* racks (0.83) are drawn by craft-client-racks.c, from the same list */
	if (id != LRG_VOXEL_AIR && craft_client_racks_spec(self, id) != NULL)
		return TRUE;
	return id < self->machine_kinds->len && g_array_index(self->machine_kinds, guint16, id) != 0;
}

/*
 * track:
 *
 * Records (or forgets, for blocks that are not machines) what stands at
 * (x, y, z).
 */
static void
track(
	CraftClient *self,
	gint         x,
	gint         y,
	gint         z,
	guint16      id,
	guint16      state
){
	gint64 key = position_key(x, y, z);
	CraftClientMachine *m;

	if (!is_tracked(self, id))
	{
		g_hash_table_remove(self->machines, &key);
		return;
	}
	m = g_new0(CraftClientMachine, 1);
	m->x = x;
	m->y = y;
	m->z = z;
	m->id = id;
	m->state = state;
	g_hash_table_replace(self->machines, g_memdup2(&key, sizeof key), m);
}

/* follow: blocks of @id are watched, and drawn as @model (0: only heard) */
static void
follow(
	CraftClient *self,
	guint16      id,
	guint        model
){
	if (id != LRG_VOXEL_AIR && id < self->machine_kinds->len)
		g_array_index(self->machine_kinds, guint16, id) = (guint16)(model + 1);
}

/**
 * craft_client_machines_init:
 * @self: a client with its registry
 *
 * Creates the table and resolves the blocks with sounds by name (a data
 * directory without them tracks nothing).  Those with models follow when the
 * models are loaded, craft_client_machines_models_loaded().
 */
void
craft_client_machines_init(
	CraftClient *self
){
	guint i;

	self->machines = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	self->machine_kinds = g_array_new(FALSE, TRUE, sizeof(guint16));
	g_array_set_size(self->machine_kinds, lrg_voxel_block_registry_get_count(self->registry));
	for (i = 0; sound_only[i] != NULL; i++)
		follow(self, lrg_voxel_block_registry_lookup(self->registry, sound_only[i]), 0);
}

/**
 * craft_client_machines_models_loaded:
 * @self: a client whose models were just loaded
 *
 * Follows the blocks that are drawn as models.
 */
void
craft_client_machines_models_loaded(
	CraftClient *self
){
	guint i;

	for (i = 0; self->model_table != NULL && i < craft_model_table_get_count(self->model_table); i++)
	{
		const CraftModelDef *def = craft_model_table_get(self->model_table, i);
		guint model = (def->id != 0) ? craft_client_models_lookup(self, def->name) : 0;

		if (model != 0)
			follow(self, def->id, model);
	}
}

/**
 * craft_client_machines_chunk_added:
 * @self: a client
 * @cx: chunk X
 * @cy: chunk Y
 * @cz: chunk Z
 *
 * Records the machines of a chunk that just arrived.  The chunk's palette
 * is asked first, so the common chunk without machines costs one lookup per
 * kind, not 32768.
 */
void
craft_client_machines_chunk_added(
	CraftClient *self,
	gint         cx,
	gint         cy,
	gint         cz
){
	LrgVoxelChunk *chunk;
	const gint64 now = g_get_monotonic_time();
	gboolean any = FALSE;
	gint x;
	gint y;
	gint z;
	guint i;

	if (self->machines == NULL)
		return;
	craft_client_machines_chunk_removed(self, cx, cy, cz);
	chunk = lrg_voxel_world_get_chunk(self->world, cx, cy, cz);
	if (chunk == NULL)
		return;
	for (i = 1; i < lrg_voxel_block_registry_get_count(self->registry) && !any; i++)
		any = is_tracked(self, (guint16)i) && lrg_voxel_chunk_count_id(chunk, (guint16)i) > 0;
	if (!any)
		return;
	for (z = 0; z < CRAFT_CHUNK_SIZE; z++)
		for (y = 0; y < CRAFT_CHUNK_SIZE; y++)
			for (x = 0; x < CRAFT_CHUNK_SIZE; x++)
			{
				guint16 id = lrg_voxel_chunk_get(chunk, x, y, z);

				if (is_tracked(self, id))
				{
					gint64 key = position_key(cx * CRAFT_CHUNK_SIZE + x, cy * CRAFT_CHUNK_SIZE + y, cz * CRAFT_CHUNK_SIZE + z);
					CraftClientMachine *m;

					track(self, cx * CRAFT_CHUNK_SIZE + x, cy * CRAFT_CHUNK_SIZE + y, cz * CRAFT_CHUNK_SIZE + z,
					      id, lrg_voxel_chunk_get_state(chunk, x, y, z));
					m = g_hash_table_lookup(self->machines, &key);
					if (m != NULL)
						m->since = now;
				}
			}
}

/**
 * craft_client_machines_chunk_removed:
 * @self: a client
 * @cx: chunk X
 * @cy: chunk Y
 * @cz: chunk Z
 *
 * Forgets the machines of a chunk the server unloaded (or is resending).
 */
void
craft_client_machines_chunk_removed(
	CraftClient *self,
	gint         cx,
	gint         cy,
	gint         cz
){
	GHashTableIter iter;
	gpointer v;

	if (self->machines == NULL)
		return;
	g_hash_table_iter_init(&iter, self->machines);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftClientMachine *m = v;
		CraftChunkPos c;

		craft_chunk_pos_from_block(m->x, m->y, m->z, &c);
		if (c.x == cx && c.y == cy && c.z == cz)
			g_hash_table_iter_remove(&iter);
	}
}

/**
 * craft_client_set_block:
 * @self: a client
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @id: the new block
 * @state: its state
 *
 * Changes a block of the client's world (a server BLOCK_CHANGE or the
 * client's own prediction): the voxel, the machine table and the sound of
 * breaking or placing (none when the block was already that, as after a
 * prediction the server confirms).
 */
void
craft_client_set_block(
	CraftClient *self,
	gint         x,
	gint         y,
	gint         z,
	guint16      id,
	guint16      state
){
	guint16 old = lrg_voxel_world_get_voxel(self->world, x, y, z);
	guint16 old_state = lrg_voxel_world_get_state(self->world, x, y, z);

	lrg_voxel_world_set_voxel_full(self->world, x, y, z, id, state);
	/* the same block changing state: a breaker, an inserter (0.38) */
	if (old == id && old_state != state)
		craft_client_audio_state_changed(self, x, y, z, id, old_state, state);
	if (self->machines != NULL)
		track(self, x, y, z, id, state);
	if (old != id)
		craft_client_audio_block_changed(self, x, y, z, old, id);
}

/**
 * craft_client_nearest_machine:
 * @self: a client
 * @id: the block kind
 * @state_bit: a state bit it must have set (0: any state)
 * @range: blocks from the eye
 * @out_distance: (out) (optional): its distance from the eye
 *
 * Returns: (nullable) (transfer none): the nearest such machine within
 *   @range, or %NULL
 */
const CraftClientMachine *
craft_client_nearest_machine(
	CraftClient *self,
	guint16      id,
	guint16      state_bit,
	gdouble      range,
	gdouble     *out_distance
){
	const CraftClientMachine *best = NULL;
	gdouble best_d2 = range * range;
	gdouble eye[3];
	gdouble dir[3];
	GHashTableIter iter;
	gpointer v;

	if (self->machines == NULL || id == 0)
		return NULL;
	craft_client_eye(self, eye, dir);
	g_hash_table_iter_init(&iter, self->machines);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftClientMachine *m = v;
		gdouble dx = m->x + 0.5 - eye[0];
		gdouble dy = m->y + 0.5 - eye[1];
		gdouble dz = m->z + 0.5 - eye[2];
		gdouble d2 = dx * dx + dy * dy + dz * dz;

		if (m->id != id || (state_bit != 0 && (m->state & state_bit) == 0) || d2 > best_d2)
			continue;
		best = m;
		best_d2 = d2;
	}
	if (out_distance != NULL)
		*out_distance = sqrt(best_d2);
	return best;
}

/*
 * model_light:
 *
 * The light a model at a block's place stands in.  Its own cells may be
 * solid to light, so the cell above it is asked; with a ceiling there, the
 * brightest of the cells beside it.
 */
static void
model_light(
	CraftClient *self,
	gdouble      x,
	gdouble      y,
	gdouble      z,
	guint        height,
	guint8      *tint
){
	static const gdouble beside[4][2] = { { 1.0, 0.0 }, { -1.0, 0.0 }, { 0.0, 1.0 }, { 0.0, -1.0 } };
	gint above = (gint)floor(y + height + 0.2);
	guint i;

	craft_client_models_light(self, x, y + height + 0.2, z, tint);
	if (lrg_voxel_world_get_light(self->world, (gint)floor(x), above, (gint)floor(z)) != 0)
		return;
	for (i = 0; i < 4; i++)
	{
		guint8 other[4];

		craft_client_models_light(self, x + beside[i][0], y + height - 0.8, z + beside[i][1], other);
		if (other[0] > tint[0])
			memcpy(tint, other, sizeof other);
	}
}

/**
 * craft_client_machines_model_of:
 * @self: a client
 * @id: a block
 * @state: its state
 * @instance: (out): the copy that stands for it, its place and light not yet
 *   set
 * @def: (out) (optional): its entry of the model table
 *
 * How a block that is drawn as a model stands: turned to its facing, nodding
 * when that is what it does while it runs.
 *
 * Returns: the model, 0 when the block is drawn as boxes
 */
guint
craft_client_machines_model_of(
	CraftClient               *self,
	guint16                    id,
	guint16                    state,
	CraftClientModelInstance  *instance,
	const CraftModelDef      **def
){
	const CraftModelDef *entry;
	guint model;

	/* 0: not one, or a rack, which draws itself; 1: only heard */
	model = (id < self->machine_kinds->len) ? g_array_index(self->machine_kinds, guint16, id) : 0;
	if (model <= 1)
		return 0;
	model--;
	entry = craft_model_table_get(self->model_table, model - 1);
	craft_client_model_instance_init(instance, 0.0, 0.0, 0.0);
	/* facing 0 looks to -Z, then clockwise seen from above (-90 degrees each) */
	instance->yaw = -90.0f * (gfloat)lrg_voxel_block_registry_facing_of(self->registry, id, state);
	if (entry->glow == CRAFT_MODEL_GLOW_ALWAYS || (state & CRAFT_MACHINE_STATE_RUNNING) != 0)
	{
		guint light = lrg_voxel_block_registry_emission_of(self->registry, id, state);

		/* as bright as the mesher makes a block that emits as much, in three
		 * steps; the small lamp of a machine is just a little over white */
		memset(instance->glow, 255, 3);
		instance->glow[3] = (guint8)((light > 0) ? MIN((light + 4) / 5, 3u) * 85u : MACHINE_LAMP_SHINE);
	}
	if (def != NULL)
		*def = entry;
	return model;
}

/*
 * second_of_two:
 *
 * Whether the block at a place is the second of two equal ones, one on the
 * other.  Generated shops stack a shelf on a shelf, both of them lower
 * halves, and craft_parts_complete_chunk() leaves them so: together they are
 * the two blocks high that one model is, so the first draws it for both.  A
 * longer column goes in pairs from its foot.
 */
static gboolean
second_of_two(
	CraftClient              *self,
	const CraftClientMachine *m
){
	guint under = 0;

	while (under < CRAFT_CHUNK_SIZE && lrg_voxel_world_get_voxel(self->world, m->x, m->y - 1 - (gint)under, m->z) == m->id)
		under++;
	return (under & 1u) != 0;
}

/*
 * stands_somewhere:
 *
 * A chunk comes with all its desks at once, and its floors and walls take a
 * while to be meshed: from a train whole offices hung in the air (0.127).  So
 * a model waits for what it stands on, its own chunk and the one below it.
 * One with nothing in it to be drawn never gets a mesh: after a while it is
 * shown all the same.
 */
#define WAITS_FOR_A_FLOOR (8 * G_USEC_PER_SEC)

static gboolean
stands_somewhere(
	CraftClient        *self,
	CraftClientMachine *m,
	gint64              now
){
	CraftChunkPos own;
	CraftChunkPos below;

	if (m->shown || m->since == 0 || self->renderer == NULL)
		return TRUE;
	craft_chunk_pos_from_block(m->x, m->y, m->z, &own);
	craft_chunk_pos_from_block(m->x, m->y - 1, m->z, &below);
	m->shown = now - m->since > WAITS_FOR_A_FLOOR ||
	           (lrg_voxel_renderer_get_chunk_mesh(self->renderer, below.x, below.y, below.z, NULL, NULL) &&
	            lrg_voxel_renderer_get_chunk_mesh(self->renderer, own.x, own.y, own.z, NULL, NULL));
	return m->shown;
}

/**
 * craft_client_machines_gather:
 * @self: a client, between craft_client_models_begin() and the first pass
 *
 * Adds every tracked block that has a model to this frame.  A running
 * pumpjack nods: the model rocks a few degrees about its long axis.
 */
void
craft_client_machines_gather(
	CraftClient *self
){
	GHashTableIter iter;
	gpointer v;
	gdouble eye[3];
	gdouble dir[3];
	gfloat t = (gfloat)GetTime();
	const gint64 now = g_get_monotonic_time();

	if (self->machines == NULL || self->model_table == NULL)
		return;
	craft_client_eye(self, eye, dir);
	g_hash_table_iter_init(&iter, self->machines);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftClientMachine *m = v;
		CraftClientModelInstance instance;
		const CraftModelDef *def;
		gdouble dx = m->x + 0.5 - eye[0];
		gdouble dz = m->z + 0.5 - eye[2];
		guint model = craft_client_machines_model_of(self, m->id, m->state, &instance, &def);

		/* (looked at here too: the light of what is too far costs more) */
		if (model == 0 || dx * dx + dz * dz > (gdouble)def->range * def->range)
			continue;
		if (def->height > 1 && second_of_two(self, m))
			continue;
		if (!stands_somewhere(self, m, now))
			continue;
		instance.pos[0] = m->x + 0.5;
		instance.pos[1] = m->y;
		instance.pos[2] = m->z + 0.5;
		if (def->moving == CRAFT_MODEL_MOVING_ROCK && (m->state & CRAFT_MACHINE_STATE_RUNNING) != 0)
			instance.nod = ROCK_DEGREES * sinf(t * 2.2f + (gfloat)(m->x * 7 + m->z * 13));
		model_light(self, instance.pos[0], instance.pos[1], instance.pos[2], def->height, instance.tint);
		craft_client_models_add(self, model, &instance);
	}
}
