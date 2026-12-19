/* craft-client-audio.c - sound effects, machine hums and music
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The sounds under data/ (generated, see assets/manifest.yaml):
 *
 *   sounds/<name>.ogg        one-shot effects (mono), and the four machine
 *                            loops (furnace, generator, pumpjack, refinery)
 *                            crossfaded at their ends so they repeat cleanly
 *   music/<track>_intro.ogg  each track's opening, played once
 *   music/<track>_loop.ogg   the rest, which repeats without a seam
 *
 * Three tracks follow where the player is: "industry" near a running
 * machine, "caves" underground or at night, "day" otherwise.  A change
 * of track fades the old one out over two seconds and starts the new one
 * from its intro.
 *
 * Effects are positional: louder near the listener, panned by which side
 * they are on.  Each effect has a few voices (sound aliases), so a burst
 * of the same sound (an explosion's blocks, footsteps) overlaps instead of
 * cutting itself off.  Volumes come from client.audio (master, effects,
 * ambient for the machine loops, music), read each frame so the settings
 * apply at once.
 *
 * Without an audio device (a headless display, no sound server) or with
 * client.audio.master_volume at 0 at start, nothing is opened and every
 * function here returns at once; a missing file is silence.  raylib's
 * audio runs its mixer on its own thread; every call here is from the
 * main thread.
 */

#include "craft-client-private.h"

#define VOICES          (4)      /* overlapping plays of one effect */
#define EFFECT_RANGE    (24.0)   /* blocks: inaudible beyond */
#define LOOP_RANGE      (16.0)   /* blocks: machine hums */
#define MACHINE_MUSIC   (24.0)   /* blocks: a running machine this near plays "industry" */
#define STEP_EVERY      (2.1)    /* blocks walked per footstep */
#define FADE_SECONDS    (2.0)
#define BLOCK_SOUNDS_PER_FRAME (3)

static const gchar *const sound_files[CRAFT_N_SOUNDS] = {
	"dig_stone", "dig_dirt", "dig_wood", "dig_glass", "place",
	"step_grass", "step_stone", "step_wood", "pickup", "eat",
	"splash", "click", "hurt", "zombie", "spider", "cow",
	"explosion", "computer_beep"
};

/* the machine loops: the block, its file and the state bit that means "on" */
#define N_LOOPS (4)
static const struct
{
	const gchar *block;
	const gchar *file;
} loop_art[N_LOOPS] = {
	{ "furnace",              "furnace_loop" },
	{ "combustion_generator", "generator_loop" },
	{ "pumpjack",             "pumpjack_loop" },
	{ "refinery",             "refinery_loop" },
};

typedef enum
{
	TRACK_NONE = -1,
	TRACK_DAY,
	TRACK_CAVES,
	TRACK_INDUSTRY,
	N_TRACKS
} Track;

static const gchar *const track_names[N_TRACKS] = { "day", "caves", "industry" };

struct _CraftClientAudio
{
	Sound    sounds[CRAFT_N_SOUNDS][VOICES];
	gboolean have[CRAFT_N_SOUNDS];
	guint    next[CRAFT_N_SOUNDS];

	Music    loops[N_LOOPS];
	gboolean have_loop[N_LOOPS];
	guint16  loop_ids[N_LOOPS];

	Music    intro[N_TRACKS];
	Music    body[N_TRACKS];
	gboolean have_track[N_TRACKS];
	Track    track;          /* playing, or fading out */
	Track    wanted;         /* what should play */
	gboolean in_body;        /* past the intro */
	gfloat   fade;           /* 1 = full, falls to 0 while switching */

	guint    block_sounds;   /* block sounds this frame */
	gdouble  stepped;        /* blocks walked since the last footstep */
	gdouble  last_pos[3];
	gboolean was_in_water;
	gdouble  last_health;
	gdouble  last_food;
};

/*
 * volume_of:
 *
 * A client.audio volume times the master volume, 0..1.
 */
static gfloat
volume_of(
	CraftClient *self,
	const gchar *key
){
	return (gfloat)CLAMP(craft_config_get_double(self->config, "client.audio.master_volume") *
	                     craft_config_get_double(self->config, key), 0.0, 1.0);
}

/*
 * place:
 *
 * How loud (0..1, by distance) and where (-1 left .. 1 right) a sound at
 * world position @pos is for the listener; @pos NULL is "here".
 */
static void
place(
	CraftClient   *self,
	const gdouble *pos,
	gdouble        range,
	gfloat        *out_gain,
	gfloat        *out_pan
){
	gdouble eye[3];
	gdouble dir[3];
	gdouble d[3];
	gdouble dist;
	gdouble yaw = self->yaw * G_PI / 180.0;
	gdouble right;
	guint a;

	*out_gain = 1.0f;
	*out_pan = 0.0f;
	if (pos == NULL)
		return;
	craft_client_eye(self, eye, dir);
	for (a = 0; a < 3; a++)
		d[a] = pos[a] - eye[a];
	dist = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
	if (dist >= range)
	{
		*out_gain = 0.0f;
		return;
	}
	/* a gentle curve: full within two blocks, silent at the range */
	*out_gain = (gfloat)pow(CLAMP(1.0 - (dist - 2.0) / (range - 2.0), 0.0, 1.0), 1.6);
	if (dist < 0.5)
		return;
	/* the listener's right is (cos yaw, 0, -sin yaw): yaw 0 looks to -Z */
	right = (d[0] * cos(yaw) - d[2] * sin(yaw)) / dist;
	*out_pan = (gfloat)CLAMP(right * 0.8, -1.0, 1.0);
}

/*
 * load_music:
 *
 * A music stream under the data directory, or an invalid one.
 */
static Music
load_music(
	const gchar *dir,
	const gchar *name,
	gboolean    *out_ok
){
	g_autofree gchar *file = g_strconcat(name, ".ogg", NULL);
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), dir, file, NULL);
	Music m;

	memset(&m, 0, sizeof m);
	*out_ok = FALSE;
	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return m;
	m = LoadMusicStream(path);
	*out_ok = IsMusicValid(m);
	return m;
}

/**
 * craft_client_audio_init:
 * @self: a client whose window is open
 *
 * Opens the audio device and loads every sound, loop and track there is.
 * Leaves @self->audio %NULL (silence) without a device or with the master
 * volume at 0.
 */
void
craft_client_audio_init(
	CraftClient *self
){
	CraftClientAudio *au;
	guint i;
	guint v;

	if (self->no_audio || craft_config_get_double(self->config, "client.audio.master_volume") <= 0.0)
		return;
	InitAudioDevice();
	if (!IsAudioDeviceReady())
	{
		g_message("librecraft: no audio device; playing silently");
		return;
	}
	au = g_new0(CraftClientAudio, 1);
	for (i = 0; i < CRAFT_N_SOUNDS; i++)
	{
		g_autofree gchar *file = g_strconcat(sound_files[i], ".ogg", NULL);
		g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "sounds", file, NULL);

		if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
			continue;
		au->sounds[i][0] = LoadSound(path);
		if (!IsSoundValid(au->sounds[i][0]))
			continue;
		/* the other voices share the first one's samples */
		for (v = 1; v < VOICES; v++)
			au->sounds[i][v] = LoadSoundAlias(au->sounds[i][0]);
		au->have[i] = TRUE;
	}
	for (i = 0; i < N_LOOPS; i++)
	{
		au->loops[i] = load_music("sounds", loop_art[i].file, &au->have_loop[i]);
		au->loop_ids[i] = lrg_voxel_block_registry_lookup(self->registry, loop_art[i].block);
		if (au->have_loop[i])
		{
			au->loops[i].looping = TRUE;
			SetMusicVolume(au->loops[i], 0.0f);
		}
	}
	for (i = 0; i < N_TRACKS; i++)
	{
		g_autofree gchar *intro = g_strconcat(track_names[i], "_intro", NULL);
		g_autofree gchar *body = g_strconcat(track_names[i], "_loop", NULL);
		gboolean ok_intro;
		gboolean ok_body;

		au->intro[i] = load_music("music", intro, &ok_intro);
		au->body[i] = load_music("music", body, &ok_body);
		au->have_track[i] = ok_intro && ok_body;
		if (ok_intro)
			au->intro[i].looping = FALSE;
		if (ok_body)
			au->body[i].looping = TRUE;
	}
	au->track = TRACK_NONE;
	au->wanted = TRACK_NONE;
	au->fade = 1.0f;
	au->last_health = -1.0;
	au->last_food = -1.0;
	self->audio = au;
}

/**
 * craft_client_audio_shutdown:
 * @self: a client
 *
 * Stops and frees everything and closes the device.
 */
void
craft_client_audio_shutdown(
	CraftClient *self
){
	CraftClientAudio *au = self->audio;
	guint i;
	guint v;

	if (au == NULL)
		return;
	for (i = 0; i < CRAFT_N_SOUNDS; i++)
	{
		if (!au->have[i])
			continue;
		for (v = 1; v < VOICES; v++)
			UnloadSoundAlias(au->sounds[i][v]);
		UnloadSound(au->sounds[i][0]);
	}
	for (i = 0; i < N_LOOPS; i++)
		if (au->have_loop[i])
			UnloadMusicStream(au->loops[i]);
	for (i = 0; i < N_TRACKS; i++)
	{
		if (IsMusicValid(au->intro[i]))
			UnloadMusicStream(au->intro[i]);
		if (IsMusicValid(au->body[i]))
			UnloadMusicStream(au->body[i]);
	}
	g_clear_pointer(&self->audio, g_free);
	CloseAudioDevice();
}

/**
 * craft_client_audio_play:
 * @self: a client
 * @sound: the effect
 * @pos: (nullable) (array fixed-size=3): where it happens, world
 *   coordinates; %NULL plays it at the listener
 *
 * Plays an effect on its next free voice, at the effects volume, fading
 * with distance and panned to its side.
 */
void
craft_client_audio_play(
	CraftClient   *self,
	CraftSound     sound,
	const gdouble *pos
){
	CraftClientAudio *au = self->audio;
	Sound s;
	gfloat gain;
	gfloat pan;

	if (au == NULL || (guint)sound >= CRAFT_N_SOUNDS || !au->have[sound])
		return;
	place(self, pos, EFFECT_RANGE, &gain, &pan);
	gain *= volume_of(self, "client.audio.effects_volume");
	if (gain <= 0.001f)
		return;
	s = au->sounds[sound][au->next[sound]];
	au->next[sound] = (au->next[sound] + 1) % VOICES;
	SetSoundVolume(s, gain);
	SetSoundPan(s, pan);
	/* a little pitch spread keeps repeats (steps, digs) from sounding canned */
	SetSoundPitch(s, 0.92f + 0.16f * (gfloat)g_random_double());
	PlaySound(s);
}

/*
 * material_sound:
 *
 * The dig/step family of a block, by its name: glass, wood, soft ground
 * or (everything else) stone.
 */
static CraftSound
material_sound(
	CraftClient *self,
	guint16      id,
	gboolean     step
){
	const gchar *name = lrg_voxel_block_registry_get_name(self->registry, id);

	if (name == NULL)
		return step ? CRAFT_SOUND_STEP_STONE : CRAFT_SOUND_DIG_STONE;
	if (strstr(name, "glass") != NULL)
		return step ? CRAFT_SOUND_STEP_STONE : CRAFT_SOUND_DIG_GLASS;
	if (strstr(name, "log") != NULL || strstr(name, "plank") != NULL || strstr(name, "wood") != NULL ||
	    strstr(name, "chest") != NULL || strstr(name, "crafting") != NULL)
		return step ? CRAFT_SOUND_STEP_WOOD : CRAFT_SOUND_DIG_WOOD;
	if (strstr(name, "dirt") != NULL || strstr(name, "grass") != NULL || strstr(name, "sand") != NULL ||
	    strstr(name, "gravel") != NULL || strstr(name, "clay") != NULL || strstr(name, "snow") != NULL ||
	    strstr(name, "leaves") != NULL || strstr(name, "needles") != NULL || strstr(name, "cactus") != NULL)
		return step ? CRAFT_SOUND_STEP_GRASS : CRAFT_SOUND_DIG_DIRT;
	return step ? CRAFT_SOUND_STEP_STONE : CRAFT_SOUND_DIG_STONE;
}

/*
 * is_fluid:
 *
 * Whether a block is a fluid (they flow all the time: no sounds).
 */
static gboolean
is_fluid(
	CraftClient *self,
	guint16      id
){
	return id != LRG_VOXEL_AIR &&
	       lrg_voxel_block_registry_get_render_mode(self->registry, id) == LRG_VOXEL_RENDER_LIQUID;
}

/**
 * craft_client_audio_block_changed:
 * @self: a client
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @old_id: what was there
 * @new_id: what is there now
 *
 * The sound of a block breaking (by what it was made of) or being placed.
 * Fluids flowing make none, and at most a few play per frame, so an
 * explosion is one boom and a handful of cracks rather than a hundred.
 */
void
craft_client_audio_block_changed(
	CraftClient *self,
	gint         x,
	gint         y,
	gint         z,
	guint16      old_id,
	guint16      new_id
){
	CraftClientAudio *au = self->audio;
	gdouble pos[3] = { x + 0.5, y + 0.5, z + 0.5 };

	if (au == NULL || au->block_sounds >= BLOCK_SOUNDS_PER_FRAME || is_fluid(self, old_id) || is_fluid(self, new_id))
		return;
	au->block_sounds++;
	if (new_id == LRG_VOXEL_AIR)
		craft_client_audio_play(self, material_sound(self, old_id, FALSE), pos);
	else
		craft_client_audio_play(self, CRAFT_SOUND_PLACE, pos);
}

/*
 * choose_track:
 *
 * Which track fits where the player is.
 */
static Track
choose_track(
	CraftClient *self
){
	CraftClientAudio *au = self->audio;
	gdouble eye[3];
	gdouble dir[3];
	gdouble hour;
	guint i;

	/* the title menu and the loading screens play the calm day theme */
	if (self->state != CRAFT_CLIENT_PLAYING)
		return TRACK_DAY;
	for (i = 1; i < N_LOOPS; i++)
		if (craft_client_nearest_machine(self, au->loop_ids[i], CRAFT_MACHINE_STATE_RUNNING, MACHINE_MUSIC, NULL) != NULL)
			return TRACK_INDUSTRY;
	craft_client_eye(self, eye, dir);
	/* world time: 0 is 06:00, 24000 a day; night runs 19:00 to 05:00 */
	hour = fmod(self->world_time / 1000.0 + 6.0, 24.0);
	if (eye[1] < 50.0 || hour >= 19.0 || hour < 5.0)
		return TRACK_CAVES;
	return TRACK_DAY;
}

/*
 * update_music:
 *
 * Feeds the playing track, moves from its intro into its loop, and fades
 * between tracks when the place changes.
 */
static void
update_music(
	CraftClient *self,
	gdouble      dt
){
	CraftClientAudio *au = self->audio;
	gfloat vol = volume_of(self, "client.audio.music_volume");
	Track want = choose_track(self);

	if (want != TRACK_NONE && !au->have_track[want])
		want = TRACK_NONE;
	au->wanted = want;

	/* switching: fade the old track out, then start the new one */
	if (au->track != au->wanted)
	{
		au->fade -= (gfloat)(dt / FADE_SECONDS);
		if (au->track == TRACK_NONE || au->fade <= 0.0f)
		{
			if (au->track != TRACK_NONE)
			{
				StopMusicStream(au->intro[au->track]);
				StopMusicStream(au->body[au->track]);
			}
			au->track = au->wanted;
			au->in_body = FALSE;
			au->fade = 1.0f;
			if (au->track != TRACK_NONE)
				PlayMusicStream(au->intro[au->track]);
		}
	}
	if (au->track == TRACK_NONE)
		return;

	/* the intro once, then the loop for good */
	if (!au->in_body)
	{
		Music *m = &au->intro[au->track];

		UpdateMusicStream(*m);
		SetMusicVolume(*m, vol * MAX(au->fade, 0.0f));
		if (!IsMusicStreamPlaying(*m) || GetMusicTimePlayed(*m) >= GetMusicTimeLength(*m) - 0.05f)
		{
			StopMusicStream(*m);
			au->in_body = TRUE;
			PlayMusicStream(au->body[au->track]);
		}
	}
	else
	{
		UpdateMusicStream(au->body[au->track]);
		SetMusicVolume(au->body[au->track], vol * MAX(au->fade, 0.0f));
	}
}

/*
 * update_loops:
 *
 * Each machine hum plays at the nearest running machine of its kind (the
 * furnace's "running" is its lit bit), fading with distance; silent and
 * paused when there is none.
 */
static void
update_loops(
	CraftClient *self
){
	CraftClientAudio *au = self->audio;
	gfloat ambient = volume_of(self, "client.audio.ambient_volume");
	guint i;

	for (i = 0; i < N_LOOPS; i++)
	{
		const CraftClientMachine *m;
		gfloat gain = 0.0f;
		gfloat pan = 0.0f;

		if (!au->have_loop[i])
			continue;
		m = craft_client_nearest_machine(self, au->loop_ids[i], CRAFT_MACHINE_STATE_RUNNING, LOOP_RANGE, NULL);
		if (m != NULL)
		{
			gdouble pos[3] = { m->x + 0.5, m->y + 0.5, m->z + 0.5 };

			place(self, pos, LOOP_RANGE, &gain, &pan);
			gain *= ambient;
		}
		if (gain > 0.001f)
		{
			if (!IsMusicStreamPlaying(au->loops[i]))
				PlayMusicStream(au->loops[i]);
			SetMusicVolume(au->loops[i], gain);
			SetMusicPan(au->loops[i], pan);
			UpdateMusicStream(au->loops[i]);
		}
		else if (IsMusicStreamPlaying(au->loops[i]))
			PauseMusicStream(au->loops[i]);
	}
}

/*
 * update_player_sounds:
 *
 * Footsteps by the ground underfoot, a splash on entering water, a grunt
 * when hurt and the crunch of eating (health and food from the server).
 */
static void
update_player_sounds(
	CraftClient *self
){
	CraftClientAudio *au = self->audio;
	gdouble dx = self->pos[0] - au->last_pos[0];
	gdouble dz = self->pos[2] - au->last_pos[2];
	guint16 at_feet;
	gboolean in_water;

	memcpy(au->last_pos, self->pos, sizeof au->last_pos);
	if (self->state != CRAFT_CLIENT_PLAYING || self->dead)
		return;

	/* steps: only walking on the ground, and not a teleport's jump */
	if (self->on_ground && !self->flying && self->mode != CRAFT_GAME_MODE_SPECTATOR &&
	    dx * dx + dz * dz < 4.0)
	{
		au->stepped += sqrt(dx * dx + dz * dz);
		if (au->stepped >= STEP_EVERY)
		{
			guint16 below = lrg_voxel_world_get_voxel(self->world, (gint)floor(self->pos[0]),
			                                          (gint)floor(self->pos[1] - 0.2), (gint)floor(self->pos[2]));

			au->stepped = 0.0;
			if (below != LRG_VOXEL_AIR && !is_fluid(self, below))
				craft_client_audio_play(self, material_sound(self, below, TRUE), NULL);
		}
	}

	at_feet = lrg_voxel_world_get_voxel(self->world, (gint)floor(self->pos[0]), (gint)floor(self->pos[1] + 0.1),
	                                    (gint)floor(self->pos[2]));
	in_water = is_fluid(self, at_feet);
	if (in_water && !au->was_in_water)
		craft_client_audio_play(self, CRAFT_SOUND_SPLASH, NULL);
	au->was_in_water = in_water;

	if (au->last_health >= 0.0 && self->health < au->last_health - 0.01)
		craft_client_audio_play(self, CRAFT_SOUND_HURT, NULL);
	if (au->last_food >= 0.0 && self->food > au->last_food + 0.01)
		craft_client_audio_play(self, CRAFT_SOUND_EAT, NULL);
	au->last_health = self->health;
	au->last_food = self->food;
}

/*
 * update_mobs:
 *
 * Now and then a nearby mob speaks: on average every eight seconds each.
 */
static void
update_mobs(
	CraftClient *self,
	gdouble      dt
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftClientEntity *e = v;
		CraftSound sound;

		if (g_strcmp0(e->kind, "zombie") == 0)
			sound = CRAFT_SOUND_ZOMBIE;
		else if (g_strcmp0(e->kind, "spider") == 0)
			sound = CRAFT_SOUND_SPIDER;
		else if (g_strcmp0(e->kind, "cow") == 0)
			sound = CRAFT_SOUND_COW;
		else
			continue;
		if (g_random_double() < dt / 8.0)
		{
			gdouble pos[3] = { e->pos[0], e->pos[1] + 1.0, e->pos[2] };

			craft_client_audio_play(self, sound, pos);
		}
	}
}

/**
 * craft_client_audio_update:
 * @self: a client
 * @dt: seconds since the last frame
 *
 * Once a frame: music, machine hums, the player's own sounds and the
 * mobs'.  Resets the per-frame block-sound budget.
 */
void
craft_client_audio_update(
	CraftClient *self,
	gdouble      dt
){
	CraftClientAudio *au = self->audio;

	if (au == NULL)
		return;
	au->block_sounds = 0;
	if (self->state != CRAFT_CLIENT_PLAYING || craft_client_world_paused(self))
	{
		guint i;

		/* out of a world (or in a paused one) no machine hums: a loop
		 * left playing without updates would repeat its last buffer */
		for (i = 0; i < N_LOOPS; i++)
			if (au->have_loop[i] && IsMusicStreamPlaying(au->loops[i]))
				PauseMusicStream(au->loops[i]);
		update_music(self, dt);
		return;
	}
	update_music(self, dt);
	update_loops(self);
	update_player_sounds(self);
	update_mobs(self, dt);
}

/**
 * craft_client_audio_describe:
 * @self: a client
 *
 * One line for the debug overlay: what loaded and what is playing.
 *
 * Returns: (transfer full): the line
 */
gchar *
craft_client_audio_describe(
	CraftClient *self
){
	CraftClientAudio *au = self->audio;
	guint sounds = 0;
	guint loops = 0;
	guint hums = 0;
	guint tracks = 0;
	guint i;

	if (au == NULL)
		return g_strdup("audio off");
	for (i = 0; i < CRAFT_N_SOUNDS; i++)
		sounds += au->have[i] ? 1 : 0;
	for (i = 0; i < N_LOOPS; i++)
	{
		loops += au->have_loop[i] ? 1 : 0;
		hums += (au->have_loop[i] && IsMusicStreamPlaying(au->loops[i])) ? 1 : 0;
	}
	for (i = 0; i < N_TRACKS; i++)
		tracks += au->have_track[i] ? 1 : 0;
	return g_strdup_printf("audio: %u/%u sounds, %u/%u hums (%u on), %u/%u tracks; music %s%s",
	                       sounds, (guint)CRAFT_N_SOUNDS, loops, (guint)N_LOOPS, hums, tracks, (guint)N_TRACKS,
	                       au->track == TRACK_NONE ? "none" : track_names[au->track],
	                       au->track == TRACK_NONE ? "" : (au->in_body ? " (loop)" : " (intro)"));
}
