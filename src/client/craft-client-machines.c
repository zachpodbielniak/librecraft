/* craft-client-machines.c - machine blocks the client watches and draws
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The client keeps a table of the machine blocks in the chunks it holds
 * (furnaces, combustion generators, pumpjacks, refineries and tanks) with
 * their block states, so it can:
 *
 *   - draw the pumpjack, refinery, generator and tank as models
 *     (data/models/<machine>.glb) instead of textured cubes, turned by
 *     their facing, the pumpjack rocking while it runs;
 *   - find the nearest running machine of a kind for its sound loop and
 *     for the music (craft-client-audio.c).
 *
 * The table is filled when a chunk arrives (only chunks whose palette
 * holds a machine are scanned), updated by every block change and emptied
 * per chunk on unload.  A machine with a model has its block made
 * invisible in the client's own registry, so the voxel mesher leaves a
 * hole the model fills; picking uses collision, so it is still targeted,
 * and its item icon still draws from its tiles.
 *
 * Main thread only, like the rest of the client.
 */

#include "craft-client-private.h"

/* how far machine models are drawn, in blocks */
#define MACHINE_DRAW_RANGE (96.0)

/* the machines with models: which block, which file, and the extra turn
 * that points the model's front where the block's facing looks */
typedef struct
{
	const gchar *block;
	const gchar *file;
	gfloat       yaw_offset;   /* degrees */
	gfloat       fill;         /* fraction of the block the model spans */
	gboolean     rocks;        /* nods while running (the pumpjack) */
} MachineArt;

static const MachineArt machine_art[CRAFT_CLIENT_N_MACHINES] = {
	{ "pumpjack",             "pumpjack.glb",  0.0f, 1.00f, TRUE },
	{ "refinery",             "refinery.glb",  0.0f, 1.00f, FALSE },
	{ "combustion_generator", "generator.glb", 0.0f, 1.00f, FALSE },
	{ "tank",                 "tank.glb",      0.0f, 1.00f, FALSE },
	/* 0.33: a tripod work light, a little smaller than its block */
	{ "work_light",           "work_light.glb", 0.0f, 0.85f, FALSE },
	/* 0.41: the sentry turret on its mount */
	{ "sentry_turret",        "sentry_turret.glb", 0.0f, 0.90f, FALSE },
	/* 0.49: nuclear power */
	{ "reactor_core",         "reactor_core.glb",  0.0f, 1.00f, FALSE },
	{ "steam_turbine",        "steam_turbine.glb", 0.0f, 1.00f, FALSE },
	{ "centrifuge",           "centrifuge.glb",    0.0f, 0.95f, FALSE },
};

/* blocks tracked for sounds only (their cube stays) */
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
 * Whether block @id is a machine the table follows.
 */
static gboolean
is_tracked(
	CraftClient *self,
	guint16      id
){
	guint i;

	if (id == LRG_VOXEL_AIR)
		return FALSE;
	/* racks (0.83) are drawn by craft-client-racks.c, from the same list */
	if (craft_client_racks_spec(self, id) != NULL)
		return TRUE;
	for (i = 0; i < CRAFT_CLIENT_N_MACHINES; i++)
		if (self->machine_ids[i] == id)
			return TRUE;
	for (i = 0; sound_only[i] != NULL; i++)
		if (lrg_voxel_block_registry_lookup(self->registry, sound_only[i]) == id)
			return TRUE;
	return FALSE;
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
	m = g_new(CraftClientMachine, 1);
	m->x = x;
	m->y = y;
	m->z = z;
	m->id = id;
	m->state = state;
	g_hash_table_replace(self->machines, g_memdup2(&key, sizeof key), m);
}

/**
 * craft_client_machines_init:
 * @self: a client with its registry
 *
 * Creates the machine table and resolves the machine blocks by name (a
 * data directory without them tracks nothing).
 */
void
craft_client_machines_init(
	CraftClient *self
){
	guint i;

	self->machines = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	for (i = 0; i < CRAFT_CLIENT_N_MACHINES; i++)
		self->machine_ids[i] = lrg_voxel_block_registry_lookup(self->registry, machine_art[i].block);
}

/**
 * craft_client_machines_chunk_added:
 * @self: a client
 * @cx: chunk X
 * @cy: chunk Y
 * @cz: chunk Z
 *
 * Records the machines of a chunk that just arrived.  The chunk's palette
 * is asked first, so the common chunk without machines costs a few
 * lookups, not 32768.
 */
void
craft_client_machines_chunk_added(
	CraftClient *self,
	gint         cx,
	gint         cy,
	gint         cz
){
	LrgVoxelChunk *chunk;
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
	for (i = 0; i < CRAFT_CLIENT_N_MACHINES && !any; i++)
		any = self->machine_ids[i] != 0 && lrg_voxel_chunk_count_id(chunk, self->machine_ids[i]) > 0;
	for (i = 0; sound_only[i] != NULL && !any; i++)
	{
		guint16 id = lrg_voxel_block_registry_lookup(self->registry, sound_only[i]);

		any = id != 0 && lrg_voxel_chunk_count_id(chunk, id) > 0;
	}
	if (self->compute_table != NULL)
		for (i = 1; i < lrg_voxel_block_registry_get_count(self->registry) && !any; i++)
			any = craft_client_racks_spec(self, (guint16)i) != NULL && lrg_voxel_chunk_count_id(chunk, (guint16)i) > 0;
	if (!any)
		return;
	for (z = 0; z < CRAFT_CHUNK_SIZE; z++)
		for (y = 0; y < CRAFT_CHUNK_SIZE; y++)
			for (x = 0; x < CRAFT_CHUNK_SIZE; x++)
			{
				guint16 id = lrg_voxel_chunk_get(chunk, x, y, z);

				if (is_tracked(self, id))
					track(self, cx * CRAFT_CHUNK_SIZE + x, cy * CRAFT_CHUNK_SIZE + y, cz * CRAFT_CHUNK_SIZE + z,
					      id, lrg_voxel_chunk_get_state(chunk, x, y, z));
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

/**
 * craft_client_machines_load_models:
 * @self: a client whose window is open
 *
 * Loads each machine's model and fits it into its block (the longest side
 * spans the block, centred, standing on the floor), then hides that
 * block's cube.  A missing model leaves the textured cube.
 */
void
craft_client_machines_load_models(
	CraftClient *self
){
	guint i;

	for (i = 0; i < CRAFT_CLIENT_N_MACHINES; i++)
	{
		const MachineArt *art = &machine_art[i];
		CraftClientMachineModel *mm = &self->machine_models[i];
		g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "models", art->file, NULL);
		BoundingBox box;
		gfloat w;
		gfloat h;
		gfloat d;

		if (self->machine_ids[i] == 0 || !g_file_test(path, G_FILE_TEST_IS_REGULAR))
			continue;
		mm->model = LoadModel(path);
		if (!IsModelValid(mm->model))
		{
			g_message("librecraft: %s does not load; drawing the block instead", path);
			continue;
		}
		mm->loaded = TRUE;
		box = GetModelBoundingBox(mm->model);
		w = box.max.x - box.min.x;
		h = box.max.y - box.min.y;
		d = box.max.z - box.min.z;
		mm->scale = art->fill / MAX(MAX(w, d), MAX(h, 1e-3f));
		mm->lift = -box.min.y * mm->scale;
		mm->centre[0] = (box.min.x + box.max.x) * 0.5f * mm->scale;
		mm->centre[1] = (box.min.z + box.max.z) * 0.5f * mm->scale;
		/* the model replaces the cube; collision and picking stay */
		lrg_voxel_block_registry_set_render_mode(self->registry, self->machine_ids[i], LRG_VOXEL_RENDER_INVISIBLE);
	}
}

/**
 * craft_client_machines_unload_models:
 * @self: a client whose window is still open
 *
 * Frees the machine models (GPU side).
 */
void
craft_client_machines_unload_models(
	CraftClient *self
){
	guint i;

	for (i = 0; i < CRAFT_CLIENT_N_MACHINES; i++)
	{
		if (self->machine_models[i].loaded)
			UnloadModel(self->machine_models[i].model);
		memset(&self->machine_models[i], 0, sizeof self->machine_models[i]);
	}
}

/*
 * rotate_x:
 *
 * The matrix of a turn of @radians about the X axis (raylib's column-major
 * layout, as raymath's MatrixRotateX).
 */
static Matrix
rotate_x(
	gfloat radians
){
	Matrix m;
	gfloat c = cosf(radians);
	gfloat s = sinf(radians);

	memset(&m, 0, sizeof m);
	m.m0 = 1.0f;
	m.m5 = c;
	m.m6 = s;
	m.m9 = -s;
	m.m10 = c;
	m.m15 = 1.0f;
	return m;
}

/**
 * craft_client_draw_machines:
 * @self: a client inside its 3D pass
 *
 * Draws every tracked machine that has a model and is within range, in
 * render space, turned by its facing.  A running pumpjack nods: the model
 * rocks a few degrees about its long axis.
 */
void
craft_client_draw_machines(
	CraftClient *self
){
	GHashTableIter iter;
	gpointer v;
	gdouble eye[3];
	gdouble dir[3];
	gfloat t = (gfloat)GetTime();

	if (self->machines == NULL)
		return;
	craft_client_racks_draw(self);
	craft_client_eye(self, eye, dir);
	g_hash_table_iter_init(&iter, self->machines);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftClientMachine *m = v;
		const MachineArt *art = NULL;
		CraftClientMachineModel *mm = NULL;
		gdouble dx = m->x + 0.5 - eye[0];
		gdouble dz = m->z + 0.5 - eye[2];
		gfloat yaw;
		gfloat rad;
		gfloat cx;
		gfloat cz;
		guint i;

		if (dx * dx + dz * dz > MACHINE_DRAW_RANGE * MACHINE_DRAW_RANGE)
			continue;
		for (i = 0; i < CRAFT_CLIENT_N_MACHINES; i++)
			if (self->machine_ids[i] == m->id && self->machine_models[i].loaded)
			{
				art = &machine_art[i];
				mm = &self->machine_models[i];
			}
		if (mm == NULL)
			continue;

		/* facing 0 looks to -Z, then clockwise seen from above (-90° each) */
		yaw = art->yaw_offset - 90.0f * (gfloat)lrg_voxel_block_registry_facing_of(self->registry, m->id, m->state);
		rad = yaw * G_PI / 180.0f;
		/* the model's centre turns with it, so the turned model stays in its block */
		cx = mm->centre[0] * cosf(rad) + mm->centre[1] * sinf(rad);
		cz = -mm->centre[0] * sinf(rad) + mm->centre[1] * cosf(rad);
		craft_client_model_shader(self, &mm->model);
		if (art->rocks && (m->state & CRAFT_MACHINE_STATE_RUNNING) != 0)
			mm->model.transform = rotate_x(0.12f * sinf(t * 2.2f + (gfloat)(m->x * 7 + m->z * 13)));
		else
			mm->model.transform = rotate_x(0.0f);
		{
			/* the block's own cell is solid to light: sample above it */
			guint8 l = (guint8)(255.0f * craft_client_light_at(self, m->x + 0.5, m->y + 1.2, m->z + 0.5,
			                                                   self->model_shader == NULL));
			Color tint = { l, l, l, 255 };

			DrawModelEx(mm->model,
			            (Vector3){ (gfloat)(m->x + 0.5 - self->origin[0]) - cx,
			                       (gfloat)(m->y - self->origin[1]) + mm->lift,
			                       (gfloat)(m->z + 0.5 - self->origin[2]) - cz },
			            (Vector3){ 0.0f, 1.0f, 0.0f }, yaw, (Vector3){ mm->scale, mm->scale, mm->scale }, tint);
		}
	}
}
