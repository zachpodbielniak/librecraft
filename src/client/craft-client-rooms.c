/* craft-client-rooms.c - sounds in the place they are in (0.94): round corners,
 * through doors, dull behind walls, ringing in rooms and caves
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * libregnum's LrgAirSound does the listening; this gives it a place.  An
 * LrgAirGrid reads blocks itself, but works in single precision and reads all
 * of a world, so it gets a small world of its own: a copy of the blocks around
 * the listener, counted from an origin nearby.
 *
 *   window    WINDOW_H x WINDOW_V x WINDOW_H blocks.  When the listener nears
 *             its edge a new one is copied around them, a few layers a frame;
 *             its grid is made on another thread, and the old one serves until
 *             it is done.
 *   blocks    the copy has blocks of its own, one for each thing sound makes a
 *             difference of (`kinds`): hard, metal, wood, glass, soft, a door.
 *             Bare stone rings for six seconds in a house of ours, as it would
 *             in a tiled tank, so every few hard blocks are rough ones: about a
 *             second is left, as in a room somebody lives in.
 *   changes   the world says which: a door that opens is heard within a few
 *             frames.  Chunks that arrive in the window make a new one, once
 *             no more come for a while.
 *   levels    a sound has a loudness in decibels a metre off
 *             (craft_sound_space_level()), not a range: a shot carries far, a
 *             click does not.
 *
 * Threads: everything here is the game's thread but craft_sound_space_render(),
 * which the audio thread calls.  LrgAirSound is made for exactly that.
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>

#define WINDOW_H      (56)      /* blocks along x and z */
#define WINDOW_V      (28)      /* and up */
#define SLACK         (10)      /* blocks off the middle before a new window */
#define CELL          (0.5f)    /* metres: walls are a block thick */
#define LAYERS_FRAME  (7)       /* of a new window, copied a frame */
#define ORIGIN_FAR    (1500.0)  /* blocks from the origin before it moves */
#define FULL_SCALE    (100.0f)  /* decibels of a sample of 1: a game is not that loud */
#define MOST_SOUNDS   (48)
#define MOST_ROOMS    (6)
#define NEAREST       (0.6f)    /* metres: nearer, a sound is not louder */

typedef enum
{
	KIND_NONE,
	KIND_HARD,
	KIND_ROUGH,     /* some of the hard and metal ones */
	KIND_METAL,
	KIND_WOOD,
	KIND_GLASS,
	KIND_SOFT,
	KIND_DOOR,
	N_KINDS
} Kind;

/* by the names libregnum gives its materials */
static const gchar *const kinds[N_KINDS] = {
	NULL, "concrete", "concrete-block", "metal", "wood", "plate-glass", "soil", "door"
};

typedef struct
{
	LrgVoxelWorld *world;    /* (owned) the copy, blocks from the origin */
	LrgAirGrid    *grid;     /* (owned) */
	gint           min[3];   /* its first block, from the origin */
	gint           middle[3];
	gint           layers;   /* copied so far; WINDOW_V: all */
	gboolean       ready;    /* its grid has been made once */
} Window;

struct _CraftSoundSpace
{
	LrgVoxelWorld *source;     /* (owned) the game's */
	LrgVoxelBlockRegistry *heard; /* (owned) the copies' blocks: `kinds` */
	guint8        *kind;       /* (owned) by the game's block id */
	guint          n_kind;
	LrgAirSound   *sound;      /* (owned) */
	Window        *now;        /* (owned) (nullable): sounds go by this one */
	Window        *next;       /* (owned) (nullable): being made */
	gdouble        origin[3];  /* whole blocks */
	gboolean       placed;
	gfloat         ear[3];
	gfloat         under;      /* how much of the head is under water */
	gboolean       offline;
	gulong         handlers[4];
	guint          stale;      /* frames until chunks that came are read; 0: none came */
};

#define SETTLE  (45)   /* frames without a new chunk before the window is read again */

static void
window_free(
	Window *w
){
	if (w == NULL)
		return;
	g_clear_object(&w->grid);
	g_clear_object(&w->world);
	g_free(w);
}

static void
on_block(
	LrgVoxelWorld *world,
	gint           x,
	gint           y,
	gint           z,
	guint          before,
	guint          now,
	gpointer       user_data
){
	(void)world;
	(void)before;
	(void)now;
	craft_sound_space_block(user_data, x, y, z);
}

static void
on_chunk(
	LrgVoxelWorld *world,
	gint           x,
	gint           y,
	gint           z,
	gpointer       user_data
){
	CraftSoundSpace *self = user_data;
	gint at[3] = { x, y, z };
	static const gint half[3] = { WINDOW_H / 2, WINDOW_V / 2, WINDOW_H / 2 };
	guint k;

	(void)world;
	if (!self->placed)
		return;
	for (k = 0; k < 3; k++)
	{
		gdouble lo = (gdouble)at[k] * LRG_VOXEL_CHUNK_SIZE - self->origin[k] - self->ear[k];

		if (lo > half[k] + SLACK || lo + LRG_VOXEL_CHUNK_SIZE < -half[k] - SLACK)
			return;
	}
	self->stale = SETTLE;
}

static Kind
kind_of(
	const gchar *name
){
	static const struct { const gchar *has; Kind kind; } known[] = {
		{ "door", KIND_DOOR }, { "glass", KIND_GLASS }, { "ice", KIND_GLASS },
		{ "grass", KIND_SOFT }, { "dirt", KIND_SOFT }, { "sand", KIND_SOFT }, { "gravel", KIND_SOFT }, { "snow", KIND_SOFT },
		{ "leaves", KIND_SOFT }, { "wool", KIND_SOFT }, { "mud", KIND_SOFT }, { "clay", KIND_SOFT }, { "farmland", KIND_SOFT },
		{ "podzol", KIND_SOFT }, { "moss_block", KIND_SOFT }, { "regolith", KIND_SOFT }, { "hay", KIND_SOFT }, { "bed", KIND_SOFT },
		{ "carpet", KIND_SOFT }, { "plank", KIND_WOOD }, { "log", KIND_WOOD }, { "wood", KIND_WOOD }, { "crate", KIND_WOOD },
		{ "bookshelf", KIND_WOOD }, { "siding", KIND_WOOD }, { "steel", KIND_METAL }, { "iron", KIND_METAL }, { "metal", KIND_METAL },
		{ "plate", KIND_METAL }, { "copper", KIND_METAL }, { "bronze", KIND_METAL }, { "car_", KIND_METAL }, { "camper_", KIND_METAL }
	};
	guint i;

	for (i = 0; name != NULL && i < G_N_ELEMENTS(known); i++)
		if (strstr(name, known[i].has) != NULL && g_strcmp0(name, "sandstone") != 0 && g_strcmp0(name, "bedrock") != 0)
			return known[i].kind;
	return KIND_HARD;
}

/**
 * craft_sound_space_new: (skip)
 * @world: the client's blocks
 * @rate: samples a second
 * @offline: for tests: craft_sound_space_update() does all of its work at once
 *
 * Returns: (transfer full): a place without anything around it yet
 */
CraftSoundSpace *
craft_sound_space_new(
	LrgVoxelWorld *world,
	guint          rate,
	gboolean       offline
){
	CraftSoundSpace *self = g_new0(CraftSoundSpace, 1);
	LrgVoxelBlockRegistry *registry;
	guint i;

	self->source = g_object_ref(world);
	/* what each block is to the ear */
	self->heard = lrg_voxel_block_registry_new();
	for (i = 1; i < N_KINDS; i++)
		(void)lrg_voxel_block_registry_add(self->heard, kinds[i], NULL);
	registry = lrg_voxel_world_get_registry(world);
	self->n_kind = (registry != NULL) ? lrg_voxel_block_registry_get_count(registry) : 0;
	self->kind = g_new0(guint8, MAX(self->n_kind, 1u));
	for (i = 1; i < self->n_kind; i++)
		self->kind[i] = (guint8)kind_of(lrg_voxel_block_registry_get_name(registry, (guint16)i));
	self->sound = lrg_air_sound_new(rate, MOST_SOUNDS);
	self->offline = offline;
	lrg_air_sound_set_full_scale(self->sound, FULL_SCALE);
	lrg_air_sound_set_max_responses(self->sound, MOST_ROOMS);
	/* no waves worked out while playing: the ways and the rooms' own ringing
	 * are enough for blocks, and cost a hundredth */
	lrg_air_sound_set_live(self->sound, 0.0f, 0.5f, 12.0f, NULL);
	lrg_air_sound_set_offline(self->sound, offline);
	self->handlers[0] = g_signal_connect(world, "voxel-changed", G_CALLBACK(on_block), self);
	self->handlers[1] = g_signal_connect(world, "voxel-state-changed", G_CALLBACK(on_block), self);
	self->handlers[2] = g_signal_connect(world, "chunk-loaded", G_CALLBACK(on_chunk), self);
	self->handlers[3] = g_signal_connect(world, "chunk-changed", G_CALLBACK(on_chunk), self);
	return self;
}

/**
 * craft_sound_space_free: (skip)
 * @self: (nullable): a place; the audio thread is done with it
 */
void
craft_sound_space_free(
	CraftSoundSpace *self
){
	guint i;

	if (self == NULL)
		return;
	for (i = 0; i < G_N_ELEMENTS(self->handlers); i++)
		g_clear_signal_handler(&self->handlers[i], self->source);
	g_clear_object(&self->sound);
	window_free(self->now);
	window_free(self->next);
	g_clear_object(&self->source);
	g_clear_object(&self->heard);
	g_free(self->kind);
	g_free(self);
}

/* ── the window ──────────────────────────────────────────────────────── */

static Window *
window_new(
	CraftSoundSpace *self,
	const gint      *middle
){
	Window *w = g_new0(Window, 1);

	w->world = lrg_voxel_world_new();
	g_object_set(w->world, "registry", self->heard, NULL);
	memcpy(w->middle, middle, sizeof(w->middle));
	w->min[0] = middle[0] - WINDOW_H / 2;
	w->min[1] = middle[1] - WINDOW_V / 2;
	w->min[2] = middle[2] - WINDOW_H / 2;
	return w;
}

/* what the copy has for the block at world @x, @y, @z */
static guint16
heard_block(
	CraftSoundSpace *self,
	gint             x,
	gint             y,
	gint             z
){
	guint16 id = lrg_voxel_world_get_voxel(self->source, x, y, z);
	Kind kind;

	if (id == LRG_VOXEL_AIR || id >= self->n_kind ||
	    !craft_hearing_block_stops(lrg_voxel_world_get_registry(self->source), id, lrg_voxel_world_get_state(self->source, x, y, z)))
		return LRG_VOXEL_AIR;
	kind = self->kind[id];
	/* (by its place, so that a block is always the same) */
	if ((kind == KIND_HARD || kind == KIND_METAL) && (((guint)x * 7u + (guint)y * 3u + (guint)z * 5u) & 3u) == 0)
		kind = KIND_ROUGH;
	return (guint16)kind;
}

/* copies a few layers more; TRUE when all are there */
static gboolean
window_copy(
	CraftSoundSpace *self,
	Window          *w
){
	gint most = self->offline ? WINDOW_V : MIN(w->layers + LAYERS_FRAME, WINDOW_V);

	for (; w->layers < most; w->layers++)
	{
		gint y = w->min[1] + w->layers;
		gint x;
		gint z;

		for (z = w->min[2]; z < w->min[2] + WINDOW_H; z++)
			for (x = w->min[0]; x < w->min[0] + WINDOW_H; x++)
			{
				guint16 id = heard_block(self, x + (gint)self->origin[0], y + (gint)self->origin[1], z + (gint)self->origin[2]);

				if (id != LRG_VOXEL_AIR)
					lrg_voxel_world_set_voxel(w->world, x, y, z, id);
			}
	}
	if (w->layers < WINDOW_V)
		return FALSE;
	if (w->grid == NULL)
	{
		gfloat min[3] = { (gfloat)w->min[0], (gfloat)w->min[1], (gfloat)w->min[2] };
		gfloat size[3] = { (gfloat)WINDOW_H, (gfloat)WINDOW_V, (gfloat)WINDOW_H };

		w->grid = lrg_air_grid_new(min, size, CELL);
		(void)lrg_air_grid_add_voxels(w->grid, w->world);
	}
	return TRUE;
}

/* a grid that is up to date, or gets there on its own thread */
static void
window_update(
	CraftSoundSpace *self,
	Window          *w
){
	if (self->offline)
	{
		(void)lrg_air_grid_update(w->grid);
		(void)lrg_air_grid_update(w->grid);   /* (rooms that a wall parted: one later) */
		w->ready = TRUE;
	}
	else if (lrg_air_grid_update_in_background(w->grid, 0))
		w->ready = TRUE;
}

static gboolean
window_holds(
	const Window *w,
	const gfloat *at,
	gint          slack
){
	return fabs(at[0] - (gdouble)w->middle[0]) <= slack && fabs(at[2] - (gdouble)w->middle[2]) <= slack &&
	       fabs(at[1] - (gdouble)w->middle[1]) <= slack / 2;
}

static void
to_local(
	CraftSoundSpace *self,
	const gdouble   *pos,
	gfloat          *out
){
	guint k;

	for (k = 0; k < 3; k++)
		out[k] = (gfloat)(pos[k] - self->origin[k]);
}

/**
 * craft_sound_space_block: (skip)
 * @self: a place
 * @x: world X
 * @y: world Y
 * @z: world Z
 *
 * The block at @x, @y, @z changed (or its state: a door).
 */
void
craft_sound_space_block(
	CraftSoundSpace *self,
	gint             x,
	gint             y,
	gint             z
){
	Window *both[2];
	guint16 id;
	gint at[3];
	guint i;

	if (!self->placed)
		return;
	at[0] = x - (gint)self->origin[0];
	at[1] = y - (gint)self->origin[1];
	at[2] = z - (gint)self->origin[2];
	id = heard_block(self, x, y, z);
	both[0] = self->now;
	both[1] = self->next;
	for (i = 0; i < 2; i++)
	{
		Window *w = both[i];

		/* (a layer that is not copied yet is read as it is then) */
		if (w == NULL || at[0] < w->min[0] || at[0] >= w->min[0] + WINDOW_H || at[2] < w->min[2] || at[2] >= w->min[2] + WINDOW_H ||
		    at[1] < w->min[1] || at[1] >= w->min[1] + w->layers)
			continue;
		if (lrg_voxel_world_get_voxel(w->world, at[0], at[1], at[2]) != id)
			lrg_voxel_world_set_voxel(w->world, at[0], at[1], at[2], id);
	}
}

/**
 * craft_sound_space_update: (skip)
 * @self: a place
 * @eye: (array fixed-size=3): the listener's head, world space
 * @yaw: where they look (degrees)
 * @pitch: (degrees)
 * @under: how much of the head is under water, 0 to 1
 *
 * Once a frame, after what moved and began.
 */
void
craft_sound_space_update(
	CraftSoundSpace *self,
	const gdouble   *eye,
	gdouble          yaw,
	gdouble          pitch,
	gdouble          under
){
	/* what of the pressure in the air gets under water: little, and the treble
	 * least (63 Hz to 8 kHz) */
	static const gfloat drowned[8] = { 0.50f, 0.42f, 0.30f, 0.18f, 0.10f, 0.06f, 0.035f, 0.02f };
	gfloat forward[3];
	gdouble y = yaw * G_PI / 180.0;
	gdouble p = pitch * G_PI / 180.0;
	gint middle[3];
	guint k;

	if (!isfinite(eye[0]) || !isfinite(eye[1]) || !isfinite(eye[2]))
		return;
	/* 1. the origin: far from it single precision would tell */
	if (!self->placed || fabs(eye[0] - self->origin[0]) > ORIGIN_FAR || fabs(eye[1] - self->origin[1]) > ORIGIN_FAR ||
	    fabs(eye[2] - self->origin[2]) > ORIGIN_FAR)
	{
		lrg_audio_source_reset(LRG_AUDIO_SOURCE(self->sound));
		lrg_air_sound_set_grid(self->sound, NULL);
		window_free(self->now);
		window_free(self->next);
		self->now = self->next = NULL;
		for (k = 0; k < 3; k++)
			self->origin[k] = floor(eye[k]);
		self->placed = TRUE;
	}
	to_local(self, eye, self->ear);

	/* 2. the window */
	for (k = 0; k < 3; k++)
		middle[k] = (gint)floorf(self->ear[k]);
	/* (while one is being copied it waits: that one may have missed them) */
	if (self->stale > 0 && !(self->stale == 1 && self->next != NULL) && --self->stale == 0)
		self->next = window_new(self, middle);
	else if (self->next == NULL && (self->now == NULL || !window_holds(self->now, self->ear, SLACK)))
		self->next = window_new(self, middle);
	/* (whoever is faster than it is made starts it over) */
	else if (self->next != NULL && !window_holds(self->next, self->ear, 2 * SLACK))
	{
		window_free(self->next);
		self->next = window_new(self, middle);
	}
	if (self->next != NULL && window_copy(self, self->next))
	{
		window_update(self, self->next);
		if (self->next->ready)
		{
			lrg_air_sound_set_grid(self->sound, self->next->grid);
			window_free(self->now);
			self->now = g_steal_pointer(&self->next);
		}
	}
	else if (self->now != NULL)
		window_update(self, self->now);

	/* 3. the listener */
	forward[0] = (gfloat)(-sin(y) * cos(p));
	forward[1] = (gfloat)sin(p);
	forward[2] = (gfloat)(-cos(y) * cos(p));
	/* (straight up or down there is no left and right) */
	if (fabs(cos(p)) < 0.05)
	{
		forward[0] = (gfloat)-sin(y);
		forward[1] = 0.0f;
		forward[2] = (gfloat)-cos(y);
	}
	lrg_air_sound_set_listener(self->sound, self->ear, forward, NULL);
	if (fabs(under - self->under) > 0.01)
	{
		self->under = (gfloat)CLAMP(under, 0.0, 1.0);
		lrg_air_sound_set_immersion(self->sound, self->under, drowned);
	}
	lrg_air_sound_update(self->sound);
}

/**
 * craft_sound_space_get_world: (skip)
 * @self: a place
 *
 * Returns: (transfer none): the blocks it listens to
 */
LrgVoxelWorld *
craft_sound_space_get_world(
	CraftSoundSpace *self
){
	return self->source;
}

/* ── sounds ──────────────────────────────────────────────────────────── */

/**
 * craft_sound_space_level: (skip)
 * @name: a sound's file, without ".ogg"
 *
 * Returns: how loud it is a metre off, in the decibels of this game: 100 fills
 *   the loudspeaker
 */
gdouble
craft_sound_space_level(
	const gchar *name
){
	static const struct { const gchar *begins; gdouble level; } levels[] = {
		/* (the first that fits) */
		{ "shot_suppressed", 104 }, { "shot_coil", 108 }, { "shot_anti", 134 }, { "shot_bow", 92 }, { "shot_longbow", 92 },
		{ "shot_shortbow", 92 }, { "shot_crossbow", 94 }, { "shot_smg", 124 }, { "shot_pistol", 125 }, { "shot_", 128 },
		{ "explosion", 136 }, { "colossus", 118 }, { "zombie_scream", 116 }, { "alarm", 116 }, { "zombie", 104 }, { "magma_brute", 110 },
		{ "scrap_golem", 108 }, { "step_", 90 }, { "click", 88 }, { "gun_click", 90 }, { "gun_reload", 94 }, { "pickup", 90 }, { "place", 97 },
		{ "dig_", 98 }, { "ricochet", 106 }, { "computer_beep", 96 }, { "generator_loop", 106 }, { "pumpjack_loop", 105 },
		{ "refinery_loop", 107 }, { "furnace_loop", 96 }, { "horde_loop", 112 }, { "village_loop", 100 }, { "drone_loop", 104 },
		{ "power_line_loop", 90 }, { "hvac_loop", 92 }, { "workstation_loop", 88 }, { "server_hum_loop", 98 }
	};
	guint i;

	for (i = 0; name != NULL && i < G_N_ELEMENTS(levels); i++)
		if (g_str_has_prefix(name, levels[i].begins))
			return levels[i].level;
	return 102.0;
}

/**
 * craft_sound_space_play: (skip)
 * @self: a place
 * @wave: a recording
 * @level: how loud it is a metre off (craft_sound_space_level())
 * @pos: (array fixed-size=3): where it is, world space
 * @loop: whether it begins again
 *
 * Returns: its number, 0 when it does not play
 */
guint
craft_sound_space_play(
	CraftSoundSpace *self,
	LrgWaveData     *wave,
	gdouble          level,
	const gdouble   *pos,
	gboolean         loop
){
	gfloat at[3];

	if (!self->placed || wave == NULL || !isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2]) || !isfinite(level))
		return 0;
	to_local(self, pos, at);
	if (fabsf(at[0]) > 4.0 * ORIGIN_FAR || fabsf(at[1]) > 4.0 * ORIGIN_FAR || fabsf(at[2]) > 4.0 * ORIGIN_FAR)
		return 0;
	/* (in one's own head it would be as loud as can be) */
	if (fabsf(at[0] - self->ear[0]) < NEAREST && fabsf(at[1] - self->ear[1]) < NEAREST && fabsf(at[2] - self->ear[2]) < NEAREST)
		at[1] = self->ear[1] - NEAREST;
	return lrg_air_sound_play_wave(self->sound, wave, (gfloat)level, loop, at);
}

/**
 * craft_sound_space_move: (skip)
 * @self: a place
 * @id: a sound that plays
 * @pos: (array fixed-size=3): where it is now
 * @gain: how loud, 1 as it began
 */
void
craft_sound_space_move(
	CraftSoundSpace *self,
	guint            id,
	const gdouble   *pos,
	gdouble          gain
){
	gfloat at[3];

	if (id == 0 || !self->placed || !isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2]))
		return;
	to_local(self, pos, at);
	lrg_air_sound_move(self->sound, id, at, NULL);
	lrg_air_sound_set_gain(self->sound, id, isfinite(gain) ? (gfloat)CLAMP(gain, 0.0, 8.0) : 0.0f);
}

/**
 * craft_sound_space_stop: (skip)
 * @self: a place
 * @id: a sound, 0: none
 */
void
craft_sound_space_stop(
	CraftSoundSpace *self,
	guint            id
){
	if (id != 0)
		lrg_air_sound_stop(self->sound, id);
}

/**
 * craft_sound_space_plays: (skip)
 * @self: a place
 * @id: a sound
 *
 * Returns: whether it still plays
 */
gboolean
craft_sound_space_plays(
	CraftSoundSpace *self,
	guint            id
){
	return id != 0 && lrg_air_sound_is_playing(self->sound, id);
}

/**
 * craft_sound_space_reset: (skip)
 * @self: a place
 *
 * Another world, or none: silence, and nothing around.
 */
void
craft_sound_space_reset(
	CraftSoundSpace *self
){
	lrg_audio_source_reset(LRG_AUDIO_SOURCE(self->sound));
	self->placed = FALSE;
}

/**
 * craft_sound_space_ready: (skip)
 * @self: a place
 *
 * Returns: whether it knows the blocks around the listener yet
 */
gboolean
craft_sound_space_ready(
	CraftSoundSpace *self
){
	return self->now != NULL;
}

/**
 * craft_sound_space_render: (skip)
 * @self: a place
 * @out: (array) (out): @frames times two samples
 * @frames: how many
 * @rate: samples a second
 *
 * The audio thread's part.
 */
void
craft_sound_space_render(
	CraftSoundSpace *self,
	gfloat          *out,
	guint            frames,
	guint            rate
){
	memset(out, 0, sizeof(gfloat) * 2u * frames);
	(void)lrg_audio_source_render(LRG_AUDIO_SOURCE(self->sound), out, frames, 2, rate);
}
