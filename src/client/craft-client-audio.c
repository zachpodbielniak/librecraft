/* craft-client-audio.c - sound effects, machine hums and music
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The sounds under data/ (generated, see assets/manifest.yaml):
 *
 *   sounds/<name>.ogg        one-shot effects (mono), the four machine
 *                            loops (furnace, generator, pumpjack, refinery)
 *                            and the four fluid loops (waterfall, pour,
 *                            river, lava), crossfaded at their ends so they
 *                            repeat cleanly
 *   music/<track>_intro.ogg  each track's opening, played once
 *   music/<track>_loop.ogg   the rest, which repeats without a seam
 *
 * Three tracks follow where the player is: "industry" near a running
 * machine, "caves" underground or at night, "day" otherwise.  A change
 * of track fades the old one out over two seconds and starts the new one
 * from its intro.
 *
 * Moving fluid is heard where it is seen: the renderer's meshes already
 * list every waterfall's foot and every running surface near the eye
 * (the splash spray uses the same list), and each kind plays its loop
 * from the nearest one, louder where many are together.  Splashes are
 * sized by how hard something lands, and lava and crude oil have their
 * own.
 *
 * Effects are positional: louder near the listener, panned by which side
 * they are on.  Each effect has a few voices (sound aliases), so a burst
 * of the same sound (an explosion's blocks, footsteps) overlaps instead of
 * cutting itself off.  Volumes come from client.audio (master, effects,
 * ambient for the machine loops, music), read each frame so the settings
 * apply at once.
 *
 * In rooms (0.94, client.audio.rooms): what has a place in the world goes
 * through craft-client-rooms.c instead, which knows walls, doors and caves; its
 * mix is one stream of raylib's.  Music, menus, weather, fluids and the engine
 * one sits on play as before.  And everything passes the player's ears last
 * (craft-client-ears.c).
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
#define ECHO_RANGE      (160.0)  /* blocks: a gunshot's echo (0.66) */
#define LOOP_RANGE      (16.0)   /* blocks: machine hums */
#define MACHINE_MUSIC   (24.0)   /* blocks: a running machine this near plays "industry" */
#define STEP_EVERY      (2.1)    /* blocks walked per footstep */
#define FADE_SECONDS    (2.0)
#define BLOCK_SOUNDS_PER_FRAME (3)
#define FLUID_RANGE     (24.0)   /* blocks: waterfalls and rivers */
#define FLUID_SCAN      (0.25)   /* seconds between looks for them */
#define FLUID_GLIDE     (2.5)    /* volume change per second: no pops as they come and go */

static const gchar *const sound_files[CRAFT_N_SOUNDS] = {
	"dig_stone", "dig_dirt", "dig_wood", "dig_glass", "place",
	"step_grass", "step_stone", "step_wood", "pickup", "eat",
	"splash", "click", "hurt", "zombie", "spider", "cow",
	"explosion", "computer_beep", "splash_small", "splash_big", "swim",
	"lava_splash", "oil_splash", "thunder_near", "thunder_far",
	/* 0.38 */
	"ash_wraith", "magma_brute", "breaker", "arc", "inserter",
	"trader", "coins", "crafter", "plug",
	/* 0.41 */
	"scrap_golem", "cinder_crawler",
	/* 0.42 */
	"pig", "chicken", "sheep",
	/* 0.44 */
	"colossus"
};

/* ambient loops placed at the nearest thing that makes them (0.38): a lit
 * light tower, an overhead wire, a village (its traders) */
typedef enum
{
	AMB_LIGHT_TOWER,
	AMB_POWER_LINE,
	AMB_VILLAGE,
	AMB_CLIMATE,    /* 0.66: a camper's heater/AC running */
	AMB_HORDE,      /* 0.66: many zombies together */
	AMB_RACKS,      /* 0.93: racks that run */
	AMB_WORKSTATION,
	AMB_DISH,
	AMB_DRONE,
	N_AMBIENT
} Ambient;

static const struct
{
	const gchar *file;
	gdouble      range;
} ambient_art[N_AMBIENT] = {
	{ "light_tower_loop", 20.0 },
	{ "power_line_loop",  10.0 },
	{ "village_loop",     32.0 },
	{ "hvac_loop",        10.0 },
	{ "horde_loop",       48.0 },
	{ "server_hum_loop",  14.0 },
	{ "workstation_loop",  6.0 },
	{ "dish_loop",        12.0 },
	{ "drone_loop",       16.0 },
};

#define DATACENTER_RACKS (4)   /* racks that run near one: a datacenter's music (0.93) */
#define HORDE_SIZE (5)   /* zombies in earshot that make a horde's moan */

/* the weather's loops (0.29): rain, and the wind of a storm; 0.66: the
 * howl of a blizzard, a heat wave's cicadas and rain drumming on a roof */
#define N_WEATHER_LOOPS (5)
static const gchar *const weather_files[N_WEATHER_LOOPS] = {
	"rain_loop", "storm_loop", "blizzard_loop", "heat_loop", "rain_roof_loop"
};

/* the engines of the vehicle being driven (0.30) */
#define N_ENGINES (13)
static const gchar *const engine_files[N_ENGINES] = {
	"motorcycle_loop", "atv_loop", "truck_loop",
	/* locomotives (0.48, data/rolling-stock.yaml `sound`) */
	"steam_loop", "railcar_loop", "diesel_loop", "diesel_electric_loop", "turbine_loop", "electric_loop",
	/* vessels (0.66): sails in the wind, a barge's diesel, the airship's props */
	"sail_loop", "boat_engine_loop", "airship_loop",
	/* the hover bike (0.93) */
	"hover_loop"
};

/* the fluid loops: what each plays from (the emitters the renderer finds)
 * and how quickly it gets louder with more of them close together */
typedef enum
{
	FLUID_WATERFALL,   /* water falling into a pool */
	FLUID_POUR,        /* water falling onto rock */
	FLUID_RIVER,       /* running water */
	FLUID_LAVA,        /* lava falling or running */
	FLUID_OIL,         /* crude oil falling or running: the pour, slowed */
	N_FLUID_LOOPS
} FluidLoop;

static const struct
{
	const gchar *file;
	gfloat       pitch;
	gfloat       crowd;    /* gain added per extra emitter in earshot */
	gfloat       base;     /* gain of a single emitter */
} fluid_art[N_FLUID_LOOPS] = {
	{ "waterfall_loop", 1.0f,  0.15f, 0.70f },
	{ "pour_loop",      1.0f,  0.15f, 0.60f },
	{ "river_loop",     1.0f,  0.04f, 0.30f },
	{ "lava_loop",      1.0f,  0.10f, 0.60f },
	{ "pour_loop",      0.55f, 0.10f, 0.50f },
};

/* the machine loops: the block, its file and the state bit that means "on" */
#define N_LOOPS (6)
static const struct
{
	const gchar *block;
	const gchar *file;
} loop_art[N_LOOPS] = {
	{ "furnace",              "furnace_loop" },
	{ "combustion_generator", "generator_loop" },
	{ "pumpjack",             "pumpjack_loop" },
	{ "refinery",             "refinery_loop" },
	/* 0.38: a running conveyor drive */
	{ "conveyor_drive",       "conveyor_loop" },
	/* 0.93 */
	{ "portable_reactor",     "reactor_loop" },
};

typedef enum
{
	TRACK_NONE = -1,
	TRACK_DAY,
	TRACK_CAVES,
	TRACK_INDUSTRY,
	TRACK_DEEP,       /* 0.38: anywhere in the Deep */
	TRACK_VILLAGE,    /* 0.38: by day near traders */
	TRACK_BOSS,       /* 0.44: a boss near */
	TRACK_LAUNCH,     /* 0.44: a rocket on its way up */
	TRACK_ZOMBIE,     /* 0.66: zombie-survival's own theme (day and night) */
	TRACK_HAUL,       /* 0.66: haul-or-nothing's */
	TRACK_ROAD,       /* 0.66: driving along a road (or sailing) */
	TRACK_SKY,        /* 0.66: aboard an airship in the air */
	TRACK_DATACENTER, /* 0.93: among racks that run */
	TRACK_MARS,       /* 0.93 */
	N_TRACKS
} Track;

static const gchar *const track_names[N_TRACKS] = {
	"day", "caves", "industry", "deep", "village", "boss", "launch", "zombie", "haul", "road", "sky", "datacenter", "mars"
};

#define ROAD_SPEED (5.0)   /* m/s: slower than this a vehicle is not a journey */

/* mode_track: a world mode's own theme, by its name (a mode derived from
 * zombie-survival or haul-or-nothing takes the theme when its name says so) */
static Track
mode_track(
	CraftClient *self
){
	if (self->world_mode == NULL)
		return TRACK_NONE;
	if (strstr(self->world_mode, "zombie") != NULL)
		return TRACK_ZOMBIE;
	if (strstr(self->world_mode, "haul") != NULL)
		return TRACK_HAUL;
	return TRACK_NONE;
}

#define ROOM_RATE   (48000u)
#define PITCHES     (12.0)   /* steps an octave a sound is kept in */
#define WAVES_MOST  (320)

struct _CraftClientAudio
{
	/* 0.94: rooms and ears */
	CraftSoundSpace *space;     /* (owned) (nullable) */
	CraftEarFilter *ears;       /* (owned) */
	GHashTable *waves;          /* "name@step" → LrgWaveData (owned); "name" → NULL: there is no such file */
	GQueue      wave_keys;      /* (element-type utf8) (owned) the table's keys, the oldest first */
	AudioStream stream;         /* the rooms' */
	gboolean    streaming;
	guint       loop_voice[N_LOOPS];
	guint       ambient_voice[N_AMBIENT];
	gdouble     ambient_at[N_AMBIENT][3];

	GHashTable *named;   /* name → Sound* (owned), sounds the server names (SOUND, 0.39) */
	Sound    sounds[CRAFT_N_SOUNDS][VOICES];
	gboolean have[CRAFT_N_SOUNDS];
	guint    next[CRAFT_N_SOUNDS];

	Music    loops[N_LOOPS];
	gboolean have_loop[N_LOOPS];
	guint16  loop_ids[N_LOOPS];

	Music    fluid[N_FLUID_LOOPS];
	gboolean have_fluid[N_FLUID_LOOPS];
	gfloat   fluid_gain[N_FLUID_LOOPS];     /* playing now */
	gfloat   fluid_target[N_FLUID_LOOPS];   /* gliding toward */
	gfloat   fluid_pan[N_FLUID_LOOPS];
	guint    fluid_heard[N_FLUID_LOOPS];    /* emitters in earshot, for F3 */
	gdouble  fluid_scan;                    /* seconds since the last look */
	guint16  water_id;
	guint16  lava_id;
	guint16  oil_id;

	Music    weather[N_WEATHER_LOOPS];
	gboolean have_weather[N_WEATHER_LOOPS];
	gfloat   weather_gain[N_WEATHER_LOOPS];
	gfloat   weather_target[N_WEATHER_LOOPS];

	Music    ambient[N_AMBIENT];
	gboolean have_ambient[N_AMBIENT];
	gfloat   ambient_gain[N_AMBIENT];

	guint16  coins_id;        /* the coin item: a trade's chink */
	guint    coins_had;       /* coins held at the last inventory */
	gboolean coins_known;

	Music    engine[N_ENGINES];
	gboolean have_engine[N_ENGINES];
	gint     engine_on;        /* the one running, -1: none */
	gfloat   engine_gain;
	gfloat   engine_pitch;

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
	gdouble  last_health;
	gdouble  last_food;
};

/* raylib's audio thread hands its callbacks nothing of ours: there is one
 * client with sound in a program, and this is how they find it */
static GMutex thread_lock;
static CraftClientAudio *thread_audio;

static void
on_rooms(
	void         *buffer,
	unsigned int  frames
){
	gboolean played = FALSE;

	/* (held by the game only while a world comes or goes: silence then) */
	if (g_mutex_trylock(&thread_lock))
	{
		if (thread_audio != NULL && thread_audio->space != NULL)
		{
			craft_sound_space_render(thread_audio->space, buffer, frames, ROOM_RATE);
			played = TRUE;
		}
		g_mutex_unlock(&thread_lock);
	}
	if (!played)
		memset(buffer, 0, sizeof(gfloat) * 2u * frames);
}

static void
on_mixed(
	void         *buffer,
	unsigned int  frames
){
	if (g_mutex_trylock(&thread_lock))
	{
		if (thread_audio != NULL)
			craft_ear_filter_run(thread_audio->ears, buffer, frames);
		g_mutex_unlock(&thread_lock);
	}
}

/* a sound's samples at @pitch, kept: %NULL without a file */
static LrgWaveData *
wave_of(
	CraftClientAudio *au,
	const gchar      *name,
	gdouble           pitch
){
	gint step = (gint)CLAMP(floor(log2(CLAMP(pitch, 0.25, 4.0)) * PITCHES + 0.5), -24.0, 24.0);
	g_autofree gchar *key = g_strdup_printf("%s@%d", name, step);
	g_autofree gchar *file = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(LrgWaveData) wave = NULL;
	gpointer had;

	if (g_hash_table_lookup_extended(au->waves, key, NULL, &had) || g_hash_table_lookup_extended(au->waves, name, NULL, &had))
		return had;
	/* Fix: CWE-770 - a server (or a player's tune on a loudspeaker) cannot make us
	 * keep sounds without end, nor crowd out all others: the oldest goes */
	while (g_hash_table_size(au->waves) >= WAVES_MOST)
	{
		g_autofree gchar *oldest = g_queue_pop_head(&au->wave_keys);

		if (oldest == NULL)
			return NULL;
		g_hash_table_remove(au->waves, oldest);
	}
	file = g_strconcat(name, ".ogg", NULL);
	path = g_build_filename(craft_get_data_dir(), "sounds", file, NULL);
	if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
		wave = lrg_wave_data_new_from_file(path, NULL);
	if (wave != NULL && step != 0)
	{
		/* the same samples, said to be of another rate: higher or lower */
		gsize n = 0;
		g_autofree gfloat *samples = lrg_wave_data_get_samples(wave, &n);
		g_autoptr(LrgWaveData) other = NULL;

		if (samples != NULL)
			other = lrg_wave_data_new_from_samples((guint)(lrg_wave_data_get_sample_rate(wave) * pow(2.0, step / PITCHES)), 32,
			                                       lrg_wave_data_get_channels(wave), (const guint8 *)samples, n * sizeof(gfloat));
		g_clear_object(&wave);
		wave = g_steal_pointer(&other);
	}
	had = g_steal_pointer(&wave);
	if (had == NULL)
	{
		/* no such sound at any pitch: one entry */
		g_free(key);
		key = g_strdup(name);
	}
	g_queue_push_tail(&au->wave_keys, g_strdup(key));
	g_hash_table_insert(au->waves, g_steal_pointer(&key), had);
	return had;
}

static void
wave_free(
	gpointer data
){
	if (data != NULL)
		g_object_unref(data);
}

/* decibels the player's volume takes; far below hearing for none */
static gdouble
volume_db(
	gfloat volume
){
	return (volume > 0.001f) ? 20.0 * log10(volume) : -120.0;
}

/* a hum in its place: begun, moved and ended as wanted.  @pos %NULL: no more */
static void
room_loop(
	CraftClientAudio *au,
	guint            *voice,
	const gchar      *name,
	const gdouble    *pos,
	gfloat            gain
){
	if (pos == NULL || gain <= 0.001f)
	{
		craft_sound_space_stop(au->space, *voice);
		*voice = 0;
		return;
	}
	if (*voice == 0 || !craft_sound_space_plays(au->space, *voice))
		*voice = craft_sound_space_play(au->space, wave_of(au, name, 1.0), craft_sound_space_level(name), pos, TRUE);
	craft_sound_space_move(au->space, *voice, pos, gain);
}

/* the space for the world there is now, or none */
static void
follow_world(
	CraftClient *self
){
	CraftClientAudio *au = self->audio;
	gboolean wanted = au->streaming && self->world != NULL && self->state == CRAFT_CLIENT_PLAYING &&
	                  craft_config_get_boolean(self->config, "client.audio.rooms");
	CraftSoundSpace *old = NULL;

	if (au->space != NULL && (!wanted || craft_sound_space_get_world(au->space) != self->world))
	{
		g_mutex_lock(&thread_lock);
		old = g_steal_pointer(&au->space);
		g_mutex_unlock(&thread_lock);
		craft_sound_space_free(old);
		memset(au->loop_voice, 0, sizeof(au->loop_voice));
		memset(au->ambient_voice, 0, sizeof(au->ambient_voice));
	}
	if (wanted && au->space == NULL)
	{
		CraftSoundSpace *space = craft_sound_space_new(self->world, ROOM_RATE, FALSE);

		g_mutex_lock(&thread_lock);
		au->space = space;
		g_mutex_unlock(&thread_lock);
	}
}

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
	for (i = 0; i < N_AMBIENT; i++)
	{
		au->ambient[i] = load_music("sounds", ambient_art[i].file, &au->have_ambient[i]);
		if (au->have_ambient[i])
		{
			au->ambient[i].looping = TRUE;
			SetMusicVolume(au->ambient[i], 0.0f);
		}
	}
	for (i = 0; i < N_FLUID_LOOPS; i++)
	{
		/* the oil loop is the pour file again: its own stream, since a
		 * stream plays at one pitch */
		au->fluid[i] = load_music("sounds", fluid_art[i].file, &au->have_fluid[i]);
		if (au->have_fluid[i])
		{
			au->fluid[i].looping = TRUE;
			SetMusicVolume(au->fluid[i], 0.0f);
			SetMusicPitch(au->fluid[i], fluid_art[i].pitch);
		}
	}
	for (i = 0; i < N_ENGINES; i++)
	{
		au->engine[i] = load_music("sounds", engine_files[i], &au->have_engine[i]);
		if (au->have_engine[i])
		{
			au->engine[i].looping = TRUE;
			SetMusicVolume(au->engine[i], 0.0f);
		}
	}
	au->engine_on = -1;
	for (i = 0; i < N_WEATHER_LOOPS; i++)
	{
		au->weather[i] = load_music("sounds", weather_files[i], &au->have_weather[i]);
		if (au->have_weather[i])
		{
			au->weather[i].looping = TRUE;
			SetMusicVolume(au->weather[i], 0.0f);
		}
	}
	au->water_id = lrg_voxel_block_registry_lookup(self->registry, "water");
	au->lava_id = lrg_voxel_block_registry_lookup(self->registry, "lava");
	au->oil_id = lrg_voxel_block_registry_lookup(self->registry, "crude_oil");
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
	/* 0.94: the rooms' stream, and the ears behind everything */
	au->waves = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, wave_free);
	au->ears = craft_ear_filter_new(ROOM_RATE);
	SetAudioStreamBufferSizeDefault(1024);
	au->stream = LoadAudioStream(ROOM_RATE, 32, 2);
	SetAudioStreamBufferSizeDefault(0);
	au->streaming = IsAudioStreamValid(au->stream);
	g_mutex_lock(&thread_lock);
	thread_audio = au;
	g_mutex_unlock(&thread_lock);
	if (au->streaming)
	{
		SetAudioStreamCallback(au->stream, on_rooms);
		PlayAudioStream(au->stream);
	}
	AttachAudioMixedProcessor(on_mixed);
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
	DetachAudioMixedProcessor(on_mixed);
	if (au->streaming)
	{
		StopAudioStream(au->stream);
		UnloadAudioStream(au->stream);
	}
	g_mutex_lock(&thread_lock);
	thread_audio = NULL;
	g_mutex_unlock(&thread_lock);
	craft_sound_space_free(g_steal_pointer(&au->space));
	g_clear_pointer(&au->ears, g_free);
	g_clear_pointer(&au->waves, g_hash_table_unref);
	g_queue_clear_full(&au->wave_keys, g_free);
	g_clear_pointer(&au->named, g_hash_table_unref);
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
	for (i = 0; i < N_FLUID_LOOPS; i++)
		if (au->have_fluid[i])
			UnloadMusicStream(au->fluid[i]);
	for (i = 0; i < N_AMBIENT; i++)
		if (au->have_ambient[i])
			UnloadMusicStream(au->ambient[i]);
	for (i = 0; i < N_WEATHER_LOOPS; i++)
		if (au->have_weather[i])
			UnloadMusicStream(au->weather[i]);
	for (i = 0; i < N_ENGINES; i++)
		if (au->have_engine[i])
			UnloadMusicStream(au->engine[i]);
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
	if (au->space != NULL && pos != NULL)
	{
		(void)craft_sound_space_play(au->space, wave_of(au, sound_files[sound], 0.92 + 0.16 * g_random_double()),
		                             craft_sound_space_level(sound_files[sound]) + volume_db(volume_of(self, "client.audio.effects_volume")),
		                             pos, FALSE);
		return;
	}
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

static void
named_sound_free(
	gpointer data
){
	Sound *s = data;

	if (IsSoundValid(*s))
		UnloadSound(*s);
	g_free(s);
}

/*
 * named_load:
 *
 * A sound the server names, loaded the first time and kept; %NULL when
 * there are already too many (a server cannot make us load without end).
 */
static Sound *
named_load(
	CraftClientAudio *au,
	const gchar      *name
){
	Sound *s;

	if (au->named == NULL)
		au->named = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, named_sound_free);
	s = g_hash_table_lookup(au->named, name);
	if (s == NULL)
	{
		g_autofree gchar *file = g_strconcat(name, ".ogg", NULL);
		g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "sounds", file, NULL);

		if (g_hash_table_size(au->named) >= 256)
			return NULL;
		s = g_new0(Sound, 1);
		if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
			*s = LoadSound(path);
		g_hash_table_insert(au->named, g_strdup(name), s);
	}
	return s;
}

/**
 * craft_client_audio_list_files: (skip)
 *
 * Every file the client's audio loads by itself (0.66, for the tests: each
 * must be there), relative to the data directory: "sounds/<name>.ogg" and
 * "music/<track>_{intro,loop}.ogg".  The sounds the server names (SOUND)
 * are not here.
 *
 * Returns: (transfer full) (element-type utf8): the paths
 */
GPtrArray *
craft_client_audio_list_files(void)
{
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	guint i;

	for (i = 0; i < CRAFT_N_SOUNDS; i++)
		g_ptr_array_add(out, g_strdup_printf("sounds/%s.ogg", sound_files[i]));
	for (i = 0; i < N_LOOPS; i++)
		g_ptr_array_add(out, g_strdup_printf("sounds/%s.ogg", loop_art[i].file));
	for (i = 0; i < N_AMBIENT; i++)
		g_ptr_array_add(out, g_strdup_printf("sounds/%s.ogg", ambient_art[i].file));
	for (i = 0; i < N_FLUID_LOOPS; i++)
		g_ptr_array_add(out, g_strdup_printf("sounds/%s.ogg", fluid_art[i].file));
	for (i = 0; i < N_ENGINES; i++)
		g_ptr_array_add(out, g_strdup_printf("sounds/%s.ogg", engine_files[i]));
	for (i = 0; i < N_WEATHER_LOOPS; i++)
		g_ptr_array_add(out, g_strdup_printf("sounds/%s.ogg", weather_files[i]));
	for (i = 0; i < N_TRACKS; i++)
	{
		g_ptr_array_add(out, g_strdup_printf("music/%s_intro.ogg", track_names[i]));
		g_ptr_array_add(out, g_strdup_printf("music/%s_loop.ogg", track_names[i]));
	}
	return out;
}

/**
 * craft_client_audio_play_named:
 * @self: a client
 * @name: a sound file under data/sounds, without ".ogg"
 * @pos: (nullable) (array fixed-size=3): where it plays
 * @pitch: 1 as recorded
 *
 * Plays a sound the server names (a speaker's note, SOUND packets): each
 * name is loaded the first time it is heard and kept.  A name that is not
 * a plain word, or has no file, plays nothing.
 */
void
craft_client_audio_play_named(
	CraftClient   *self,
	const gchar   *name,
	const gdouble *pos,
	gdouble        pitch
){
	CraftClientAudio *au = self->audio;
	Sound *s;
	const gchar *p;
	gfloat gain;
	gfloat pan;

	if (au == NULL || name == NULL || *name == '\0' || strlen(name) > 48 || !isfinite(pitch))
		return;
	/* Fix: CWE-22 - the server names a file: only plain words, never a path */
	for (p = name; *p != '\0'; p++)
		if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '_')
			return;
	/* 0.94: in rooms a shot carries as far as it does, and echoes where it does */
	if (au->space != NULL && pos != NULL)
	{
		(void)craft_sound_space_play(au->space, wave_of(au, name, pitch),
		                             craft_sound_space_level(name) + volume_db(volume_of(self, "client.audio.effects_volume")), pos, FALSE);
		return;
	}
	/* 0.66: a gunshot further off than its crack carries is heard as its
	 * echo off the buildings, to ECHO_RANGE */
	if (pos != NULL && g_str_has_prefix(name, "shot_") && strcmp(name, "shot_suppressed") != 0)
	{
		gdouble eye[3];
		gdouble dir[3];
		gdouble d;
		Sound *echo;

		craft_client_eye(self, eye, dir);
		d = sqrt((pos[0] - eye[0]) * (pos[0] - eye[0]) + (pos[1] - eye[1]) * (pos[1] - eye[1]) +
		         (pos[2] - eye[2]) * (pos[2] - eye[2]));
		echo = (d > EFFECT_RANGE * 0.6 && d < ECHO_RANGE) ? named_load(au, "gunshot_echo") : NULL;
		if (echo != NULL && IsSoundValid(*echo))
		{
			place(self, pos, ECHO_RANGE, &gain, &pan);
			gain *= volume_of(self, "client.audio.effects_volume") * 0.9f;
			if (gain > 0.001f)
			{
				SetSoundVolume(*echo, gain);
				SetSoundPan(*echo, pan);
				SetSoundPitch(*echo, (gfloat)CLAMP(pitch, 0.5, 2.0));
				PlaySound(*echo);
			}
		}
	}
	s = named_load(au, name);
	if (s == NULL || !IsSoundValid(*s))
		return;
	place(self, pos, EFFECT_RANGE, &gain, &pan);
	gain *= volume_of(self, "client.audio.effects_volume");
	if (gain <= 0.001f)
		return;
	SetSoundVolume(*s, gain);
	SetSoundPan(*s, pan);
	SetSoundPitch(*s, (gfloat)CLAMP(pitch, 0.25, 4.0));
	PlaySound(*s);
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

/* next_to_socket: a power socket on one of the six sides */
static gboolean
next_to_socket(
	CraftClient *self,
	gint         x,
	gint         y,
	gint         z
){
	static const gint d[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
	guint16 socket = lrg_voxel_block_registry_lookup(self->registry, "power_socket");
	guint i;

	if (socket == LRG_VOXEL_AIR)
		return FALSE;
	for (i = 0; i < 6; i++)
		if (lrg_voxel_world_get_voxel(self->world, x + d[i][0], y + d[i][1], z + d[i][2]) == socket)
			return TRUE;
	return FALSE;
}

/* nearest_trader: the nearest trader within @range, its position into @out */
static gboolean
nearest_trader(
	CraftClient *self,
	gdouble      range,
	gdouble     *out
){
	GHashTableIter iter;
	gpointer v;
	gdouble best = range * range;
	gboolean found = FALSE;

	g_hash_table_iter_init(&iter, self->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftClientEntity *e = v;
		gdouble dx;
		gdouble dy;
		gdouble dz;

		if (e->kind == NULL || !g_str_has_prefix(e->kind, "trader_"))
			continue;
		dx = e->pos[0] - self->pos[0];
		dy = e->pos[1] - self->pos[1];
		dz = e->pos[2] - self->pos[2];
		if (dx * dx + dy * dy + dz * dz < best)
		{
			best = dx * dx + dy * dy + dz * dz;
			memcpy(out, e->pos, sizeof(e->pos));
			found = TRUE;
		}
	}
	return found;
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
	{
		const gchar *was = lrg_voxel_block_registry_get_name(self->registry, old_id);
		const gchar *now = lrg_voxel_block_registry_get_name(self->registry, new_id);

		/* a wire burning out (overload: it turns to fire) arcs */
		if (g_strcmp0(now, "fire") == 0 &&
		    (g_strcmp0(was, "cable") == 0 || g_strcmp0(was, "dc_wire") == 0 || g_strcmp0(was, "industrial_cable") == 0 ||
		     g_strcmp0(was, "power_socket") == 0))
		{
			craft_client_audio_play(self, CRAFT_SOUND_ARC, pos);
			return;
		}
		/* a socket, or a block set against one: plugged in */
		if (new_id != LRG_VOXEL_AIR && (g_strcmp0(now, "power_socket") == 0 || next_to_socket(self, x, y, z)))
		{
			craft_client_audio_play(self, CRAFT_SOUND_PLUG, pos);
			return;
		}
	}
	if (new_id == LRG_VOXEL_AIR)
		craft_client_audio_play(self, material_sound(self, old_id, FALSE), pos);
	else
		craft_client_audio_play(self, CRAFT_SOUND_PLACE, pos);
}

/**
 * craft_client_audio_state_changed:
 * @self: a client
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @id: the block (unchanged)
 * @old_state: its state before
 * @new_state: its state now
 *
 * Sounds of machines changing state (0.38): a breaker opening clacks, a
 * fuse blowing arcs, an inserter swinging whirs, an auto-crafter making
 * something thunks (their "running" bit going on or off).
 */
void
craft_client_audio_state_changed(
	CraftClient *self,
	gint         x,
	gint         y,
	gint         z,
	guint16      id,
	guint16      old_state,
	guint16      new_state
){
	gdouble pos[3] = { x + 0.5, y + 0.5, z + 0.5 };
	gboolean was_on = (old_state & CRAFT_MACHINE_STATE_RUNNING) != 0;
	gboolean is_on = (new_state & CRAFT_MACHINE_STATE_RUNNING) != 0;
	const gchar *name;

	if (self->audio == NULL || was_on == is_on)
		return;
	name = lrg_voxel_block_registry_get_name(self->registry, id);
	if (g_strcmp0(name, "breaker") == 0 && !is_on)
		craft_client_audio_play(self, CRAFT_SOUND_BREAKER, pos);
	else if (g_strcmp0(name, "breaker") == 0 || g_strcmp0(name, "power_switch") == 0)
		craft_client_audio_play(self, CRAFT_SOUND_CLICK, pos);
	else if (g_strcmp0(name, "fuse") == 0 && !is_on)
		craft_client_audio_play(self, CRAFT_SOUND_ARC, pos);
	else if ((g_strcmp0(name, "inserter") == 0 || g_strcmp0(name, "fast_inserter") == 0) && is_on)
		craft_client_audio_play(self, CRAFT_SOUND_INSERTER, pos);
	else if (g_strcmp0(name, "auto_crafter") == 0 && is_on)
		craft_client_audio_play(self, CRAFT_SOUND_CRAFTER, pos);
}

/**
 * craft_client_audio_window_opened:
 * @self: a client
 * @kind: the window's kind
 *
 * A trade stall's window opening: the trader greets (0.38).
 */
void
craft_client_audio_window_opened(
	CraftClient *self,
	const gchar *kind
){
	if (self->audio != NULL && g_strcmp0(kind, "trade_stall") == 0)
		craft_client_audio_play(self, CRAFT_SOUND_TRADER, NULL);
}

/**
 * craft_client_audio_inventory_changed:
 * @self: a client
 *
 * The inventory came: coins coming or going at a trade stall chink (0.38).
 */
void
craft_client_audio_inventory_changed(
	CraftClient *self
){
	CraftClientAudio *au = self->audio;
	guint coins = 0;
	guint i;

	if (au == NULL)
		return;
	if (au->coins_id == 0)
		au->coins_id = craft_item_registry_lookup(self->items, "coin");
	for (i = 0; i < 36; i++)
		if (self->inv[i].item == au->coins_id && au->coins_id != 0)
			coins += self->inv[i].count;
	if (au->coins_known && coins != au->coins_had && g_strcmp0(self->container_kind, "trade_stall") == 0)
		craft_client_audio_play(self, CRAFT_SOUND_COINS, NULL);
	au->coins_had = coins;
	au->coins_known = TRUE;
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
	/* a boss near, or a rocket climbing (0.44), outranks every place */
	{
		GHashTableIter iter;
		gpointer v;
		gboolean rocket = FALSE;

		g_hash_table_iter_init(&iter, self->entities);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			CraftClientEntity *e = v;
			gdouble dx = e->pos[0] - self->pos[0];
			gdouble dz = e->pos[2] - self->pos[2];
			const gchar *boss = NULL;

			if (e->extra != NULL && g_variant_lookup(e->extra, "boss", "&s", &boss) && dx * dx + dz * dz < 96.0 * 96.0)
				return TRACK_BOSS;
			if (g_strcmp0(e->kind, "rocket") == 0)
				rocket = TRUE;
		}
		if (rocket)
			return TRACK_LAUNCH;
	}
	/* 0.66: aboard an airship, the sky's theme; a journey by road or
	 * water, the road's */
	if (self->vehicle != 0 && self->vspec != NULL)
	{
		if (self->vspec->mode == CRAFT_VEHICLE_AIR)
			return TRACK_SKY;
		if ((self->vspec->mode == CRAFT_VEHICLE_LAND || self->vspec->mode == CRAFT_VEHICLE_WATER) &&
		    fabs(self->vstate.speed) >= ROAD_SPEED)
			return TRACK_ROAD;
	}
	/* the Deep has its own theme wherever you are in it (0.38) */
	if (craft_dimension_at(self->pos[0], self->pos[2]) == CRAFT_DIMENSION_DEEP)
		return TRACK_DEEP;
	{
		gdouble rack[3];

		if (craft_client_racks_busy(self, 14.0, rack) >= DATACENTER_RACKS)
			return TRACK_DATACENTER;
	}
	if (craft_dimension_at(self->pos[0], self->pos[2]) == CRAFT_DIMENSION_MARS)
		return TRACK_MARS;
	for (i = 1; i < N_LOOPS; i++)
		if (craft_client_nearest_machine(self, au->loop_ids[i], CRAFT_MACHINE_STATE_RUNNING, MACHINE_MUSIC, NULL) != NULL)
			return TRACK_INDUSTRY;
	craft_client_eye(self, eye, dir);
	/* world time: 0 is 06:00, 24000 a day; night runs 19:00 to 05:00 */
	hour = fmod(self->world_time / 1000.0 + 6.0, 24.0);
	/* 0.66: the zombie and haul modes play their own theme day and night */
	if (mode_track(self) != TRACK_NONE)
		return mode_track(self);
	if (eye[1] < 50.0 || hour >= 19.0 || hour < 5.0)
		return TRACK_CAVES;
	/* by day near traders: the village theme (0.38) */
	{
		gdouble where[3];

		if (nearest_trader(self, 40.0, where))
			return TRACK_VILLAGE;
	}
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

			if (au->space != NULL)
			{
				room_loop(au, &au->loop_voice[i], loop_art[i].file, pos, ambient);
				continue;
			}
			place(self, pos, LOOP_RANGE, &gain, &pan);
			gain *= ambient;
		}
		else if (au->space != NULL)
			room_loop(au, &au->loop_voice[i], NULL, NULL, 0.0f);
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

/* span_distance: how far the listener is from an overhead span (the
 * straight line between its poles' crossarms), and the nearest point */
static gdouble
span_distance(
	const CraftClientWire *w,
	const gdouble         *p,
	gdouble               *out
){
	gdouble a[3] = { w->a[0] + 0.5, w->a[1] + 0.9, w->a[2] + 0.5 };
	gdouble b[3] = { w->b[0] + 0.5, w->b[1] + 0.9, w->b[2] + 0.5 };
	gdouble ab[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
	gdouble len2 = ab[0] * ab[0] + ab[1] * ab[1] + ab[2] * ab[2];
	gdouble t = (len2 > 0.0) ? ((p[0] - a[0]) * ab[0] + (p[1] - a[1]) * ab[1] + (p[2] - a[2]) * ab[2]) / len2 : 0.0;
	guint k;

	t = CLAMP(t, 0.0, 1.0);
	for (k = 0; k < 3; k++)
		out[k] = a[k] + ab[k] * t;
	return sqrt((out[0] - p[0]) * (out[0] - p[0]) + (out[1] - p[1]) * (out[1] - p[1]) + (out[2] - p[2]) * (out[2] - p[2]));
}

/*
 * update_ambient:
 *
 * The ambient loops (0.38), each at the nearest thing that makes it: a lit
 * light tower's generator, the hum of the nearest overhead wire, the
 * sounds of a village (its nearest trader, by day).  Volumes glide so a
 * source coming into range does not pop.
 */
static void
update_ambient(
	CraftClient *self,
	gdouble      dt,
	gboolean     paused
){
	CraftClientAudio *au = self->audio;
	gfloat ambient = volume_of(self, "client.audio.ambient_volume");
	guint i;

	for (i = 0; i < N_AMBIENT; i++)
	{
		gdouble where[3] = { 0.0, 0.0, 0.0 };
		gboolean found = FALSE;
		gfloat gain = 0.0f;
		gfloat pan = 0.0f;
		gfloat step = (gfloat)(dt * 1.5);

		if (!au->have_ambient[i])
			continue;
		if (paused)
		{
			if (IsMusicStreamPlaying(au->ambient[i]))
				PauseMusicStream(au->ambient[i]);
			if (au->space != NULL)
				room_loop(au, &au->ambient_voice[i], NULL, NULL, 0.0f);
			continue;
		}
		if (i == AMB_LIGHT_TOWER)
		{
			GHashTableIter iter;
			gpointer v;
			gdouble best = ambient_art[i].range * ambient_art[i].range;

			g_hash_table_iter_init(&iter, self->entities);
			while (g_hash_table_iter_next(&iter, NULL, &v))
			{
				CraftClientEntity *e = v;
				gdouble d2;

				if (!e->lights)
					continue;
				d2 = (e->pos[0] - self->pos[0]) * (e->pos[0] - self->pos[0]) +
				     (e->pos[2] - self->pos[2]) * (e->pos[2] - self->pos[2]);
				if (d2 < best)
				{
					best = d2;
					memcpy(where, e->pos, sizeof(where));
					found = TRUE;
				}
			}
		}
		else if (i == AMB_POWER_LINE && self->wires != NULL)
		{
			gdouble best = ambient_art[i].range;
			guint k;

			for (k = 0; k < self->wires->len; k++)
			{
				gdouble near[3];
				gdouble d = span_distance(&g_array_index(self->wires, CraftClientWire, k), self->pos, near);

				if (d < best)
				{
					best = d;
					memcpy(where, near, sizeof(where));
					found = TRUE;
				}
			}
		}
		else if (i == AMB_VILLAGE)
		{
			gdouble hour = fmod(self->world_time / 1000.0 + 6.0, 24.0);

			found = hour >= 6.0 && hour < 19.0 && nearest_trader(self, ambient_art[i].range, where);
		}
		else if (i == AMB_CLIMATE)
			found = craft_client_rv_nearest_climate(self, ambient_art[i].range, where);
		else if (i == AMB_RACKS)
			found = craft_client_racks_busy(self, ambient_art[i].range, where) > 0;
		else if (i == AMB_WORKSTATION || i == AMB_DISH)
		{
			guint16 id = lrg_voxel_block_registry_lookup(self->registry, (i == AMB_DISH) ? "deep_space_dish" : "workstation");
			const CraftClientMachine *m = craft_client_nearest_machine(self, id, 0, ambient_art[i].range, NULL);

			if (m != NULL)
			{
				where[0] = m->x + 0.5;
				where[1] = m->y + 0.5;
				where[2] = m->z + 0.5;
				found = TRUE;
			}
		}
		else if (i == AMB_DRONE)
		{
			GHashTableIter iter;
			gpointer v;
			gdouble best = ambient_art[i].range * ambient_art[i].range;

			g_hash_table_iter_init(&iter, self->entities);
			while (g_hash_table_iter_next(&iter, NULL, &v))
			{
				CraftClientEntity *e = v;
				const gchar *model = NULL;
				gdouble dx = e->pos[0] - self->pos[0];
				gdouble dz = e->pos[2] - self->pos[2];

				if (g_strcmp0(e->kind, "robot") != 0 || e->extra == NULL || !g_variant_lookup(e->extra, "model", "&s", &model) ||
				    g_strcmp0(model, "cargo_drone") != 0 || dx * dx + dz * dz >= best)
					continue;
				best = dx * dx + dz * dz;
				memcpy(where, e->pos, sizeof(where));
				found = TRUE;
			}
		}
		else if (i == AMB_HORDE)
		{
			/* the moan of a horde: from the middle of the zombies in earshot */
			GHashTableIter iter;
			gpointer v;
			gdouble r2 = ambient_art[i].range * ambient_art[i].range;
			guint n = 0;

			g_hash_table_iter_init(&iter, self->entities);
			while (g_hash_table_iter_next(&iter, NULL, &v))
			{
				CraftClientEntity *e = v;
				gdouble dx = e->pos[0] - self->pos[0];
				gdouble dz = e->pos[2] - self->pos[2];

				if (e->kind == NULL || !g_str_has_prefix(e->kind, "zombie") || dx * dx + dz * dz >= r2)
					continue;
				where[0] += e->pos[0];
				where[1] += e->pos[1];
				where[2] += e->pos[2];
				n++;
			}
			if (n >= HORDE_SIZE)
			{
				where[0] /= n;
				where[1] /= n;
				where[2] /= n;
				found = TRUE;
			}
		}
		if (found && au->space == NULL)
		{
			place(self, where, (gfloat)ambient_art[i].range, &gain, &pan);
			gain *= ambient;
		}
		else if (found)
			gain = ambient;
		/* glide toward it */
		if (au->ambient_gain[i] < gain)
			au->ambient_gain[i] = MIN(gain, au->ambient_gain[i] + step);
		else
			au->ambient_gain[i] = MAX(gain, au->ambient_gain[i] - step);
		/* 0.94: in its place, among walls */
		if (au->space != NULL)
		{
			if (found)
				memcpy(au->ambient_at[i], where, sizeof(where));
			room_loop(au, &au->ambient_voice[i], ambient_art[i].file, au->ambient_at[i], au->ambient_gain[i]);
			continue;
		}
		if (au->ambient_gain[i] > 0.001f)
		{
			if (!IsMusicStreamPlaying(au->ambient[i]))
				PlayMusicStream(au->ambient[i]);
			SetMusicVolume(au->ambient[i], au->ambient_gain[i]);
			SetMusicPan(au->ambient[i], pan);
			UpdateMusicStream(au->ambient[i]);
		}
		else if (IsMusicStreamPlaying(au->ambient[i]))
			PauseMusicStream(au->ambient[i]);
	}
}

/*
 * update_player_sounds:
 *
 * Footsteps by the ground underfoot, a grunt when hurt (splashes come
 * from the physics step, craft_client_splash_player()) and the crunch of eating (health and food from the server).
 */
static void
update_player_sounds(
	CraftClient *self
){
	CraftClientAudio *au = self->audio;
	gdouble dx = self->pos[0] - au->last_pos[0];
	gdouble dz = self->pos[2] - au->last_pos[2];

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
			{
				gdouble feet[3] = { self->pos[0], self->pos[1] + 0.1, self->pos[2] };

				craft_client_audio_play(self, material_sound(self, below, TRUE), au->space != NULL ? feet : NULL);
			}
		}
	}

	if (au->last_health >= 0.0 && self->health < au->last_health - 0.01)
		craft_client_audio_play(self, CRAFT_SOUND_HURT, NULL);
	if (au->last_food >= 0.0 && self->food > au->last_food + 0.01)
		craft_client_audio_play(self, CRAFT_SOUND_EAT, NULL);
	au->last_health = self->health;
	au->last_food = self->food;
}

/**
 * craft_client_audio_splash:
 * @self: a client
 * @fluid: the fluid landed in (a block id)
 * @strength: how hard: about 0.2 for stepping in, 1 for a jump, 3 for a
 *   long fall
 * @pos: (nullable) (array fixed-size=3): where, world coordinates; %NULL
 *   is the listener (the player's own splash)
 *
 * The sound of something entering a fluid: lava sizzles, crude oil glugs,
 * and water plops, splashes or crashes by @strength.
 */
void
craft_client_audio_splash(
	CraftClient   *self,
	guint16        fluid,
	gfloat         strength,
	const gdouble *pos
){
	CraftClientAudio *au = self->audio;
	CraftSound sound;

	if (au == NULL || fluid == LRG_VOXEL_AIR)
		return;
	if (fluid == au->lava_id)
		sound = CRAFT_SOUND_LAVA_SPLASH;
	else if (fluid == au->oil_id)
		sound = CRAFT_SOUND_OIL_SPLASH;
	else if (strength < 0.5f)
		sound = CRAFT_SOUND_SPLASH_SMALL;
	else if (strength < 1.5f)
		sound = CRAFT_SOUND_SPLASH;
	else
		sound = CRAFT_SOUND_SPLASH_BIG;
	craft_client_audio_play(self, sound, pos);
}

/*
 * fluid_loop_of:
 *
 * Which loop an emitter plays, or N_FLUID_LOOPS for none (a fluid without
 * a sound of its own).
 */
static FluidLoop
fluid_loop_of(
	CraftClientAudio           *au,
	const LrgVoxelFluidEmitter *e
){
	if (e->block == au->lava_id)
		return FLUID_LAVA;
	if (e->block == au->oil_id)
		return FLUID_OIL;
	if (e->block != au->water_id)
		return N_FLUID_LOOPS;
	switch (e->kind)
	{
	case LRG_VOXEL_FLUID_EMITTER_SPLASH:
		return FLUID_WATERFALL;
	case LRG_VOXEL_FLUID_EMITTER_IMPACT:
		return FLUID_POUR;
	default:
		return FLUID_RIVER;
	}
}

/*
 * scan_fluids:
 *
 * Looks (four times a second) at the waterfalls and running surfaces the
 * renderer's meshes list near the eye and sets each loop's target: the
 * loudest single emitter's gain (by distance), raised the more of them
 * are in earshot, panned toward where they are on balance.
 */
static void
scan_fluids(
	CraftClient *self
){
	CraftClientAudio *au = self->audio;
	g_autoptr(GArray) emitters = NULL;
	gdouble eye[3];
	gdouble dir[3];
	gfloat loudest[N_FLUID_LOOPS];
	gfloat pan_sum[N_FLUID_LOOPS];
	gfloat gain_sum[N_FLUID_LOOPS];
	guint i;

	memset(loudest, 0, sizeof loudest);
	memset(pan_sum, 0, sizeof pan_sum);
	memset(gain_sum, 0, sizeof gain_sum);
	memset(au->fluid_heard, 0, sizeof au->fluid_heard);
	craft_client_eye(self, eye, dir);
	emitters = lrg_voxel_renderer_collect_fluid_emitters(self->renderer, eye[0], eye[1], eye[2], FLUID_RANGE);
	for (i = 0; i < emitters->len; i++)
	{
		const LrgVoxelFluidEmitter *e = &g_array_index(emitters, LrgVoxelFluidEmitter, i);
		gdouble pos[3] = { e->x, e->y, e->z };
		FluidLoop loop = fluid_loop_of(au, e);
		gfloat gain;
		gfloat pan;

		if (loop == N_FLUID_LOOPS)
			continue;
		place(self, pos, FLUID_RANGE, &gain, &pan);
		if (gain <= 0.001f)
			continue;
		/* a thin trickle is quieter than a full fall or a fast river */
		gain *= (gfloat)CLAMP(0.4 + 0.6 * e->strength, 0.4, 1.0);
		au->fluid_heard[loop]++;
		loudest[loop] = MAX(loudest[loop], gain);
		pan_sum[loop] += pan * gain;
		gain_sum[loop] += gain;
	}
	for (i = 0; i < N_FLUID_LOOPS; i++)
	{
		gfloat crowd;

		if (au->fluid_heard[i] == 0)
		{
			au->fluid_target[i] = 0.0f;
			continue;
		}
		crowd = fluid_art[i].base + fluid_art[i].crowd * (gfloat)(au->fluid_heard[i] - 1);
		au->fluid_target[i] = loudest[i] * MIN(crowd, 1.0f);
		au->fluid_pan[i] = pan_sum[i] / gain_sum[i];
	}
}

/*
 * pause_fluid_loops:
 *
 * Silences the fluid loops at once (out of a world, or paused): a stream
 * left playing without updates would repeat its last buffer.
 */
static void
pause_fluid_loops(
	CraftClientAudio *au
){
	guint i;

	for (i = 0; i < N_FLUID_LOOPS; i++)
	{
		au->fluid_gain[i] = 0.0f;
		au->fluid_target[i] = 0.0f;
		au->fluid_heard[i] = 0;
		if (au->have_fluid[i] && IsMusicStreamPlaying(au->fluid[i]))
			PauseMusicStream(au->fluid[i]);
	}
	au->fluid_scan = FLUID_SCAN;
}

/*
 * update_fluid_loops:
 *
 * Once a frame: rescans now and then, glides each loop's volume toward
 * its target (so walking past a waterfall's edge or a river's bend never
 * pops), and keeps the playing ones fed.
 */
static void
update_fluid_loops(
	CraftClient *self,
	gdouble      dt
){
	CraftClientAudio *au = self->audio;
	gfloat ambient = volume_of(self, "client.audio.ambient_volume");
	gfloat step = (gfloat)(FLUID_GLIDE * dt);
	guint i;

	if (self->renderer == NULL)
		return;
	au->fluid_scan += dt;
	if (au->fluid_scan >= FLUID_SCAN)
	{
		au->fluid_scan = 0.0;
		scan_fluids(self);
	}
	for (i = 0; i < N_FLUID_LOOPS; i++)
	{
		gfloat d;

		if (!au->have_fluid[i])
			continue;
		d = au->fluid_target[i] - au->fluid_gain[i];
		au->fluid_gain[i] += CLAMP(d, -step, step);
		if (au->fluid_gain[i] * ambient > 0.001f)
		{
			if (!IsMusicStreamPlaying(au->fluid[i]))
				PlayMusicStream(au->fluid[i]);
			SetMusicVolume(au->fluid[i], au->fluid_gain[i] * ambient);
			SetMusicPan(au->fluid[i], au->fluid_pan[i]);
			UpdateMusicStream(au->fluid[i]);
		}
		else if (IsMusicStreamPlaying(au->fluid[i]))
			PauseMusicStream(au->fluid[i]);
	}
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

		/* the Deep's two have their own voices since 0.38 */
		/* every kind of zombie (0.58) groans alike */
		if (g_str_has_prefix(e->kind, "zombie"))
			sound = CRAFT_SOUND_ZOMBIE;
		else if (g_strcmp0(e->kind, "ash_wraith") == 0)
			sound = CRAFT_SOUND_ASH_WRAITH;
		else if (g_strcmp0(e->kind, "magma_brute") == 0)
			sound = CRAFT_SOUND_MAGMA_BRUTE;
		else if (g_strcmp0(e->kind, "scrap_golem") == 0 || g_strcmp0(e->kind, "sentinel") == 0)
			sound = CRAFT_SOUND_SCRAP_GOLEM;
		else if (g_strcmp0(e->kind, "cinder_crawler") == 0)
			sound = CRAFT_SOUND_CINDER_CRAWLER;
		else if (g_strcmp0(e->kind, "spider") == 0)
			sound = CRAFT_SOUND_SPIDER;
		else if (g_strcmp0(e->kind, "cow") == 0)
			sound = CRAFT_SOUND_COW;
		else if (g_strcmp0(e->kind, "pig") == 0)
			sound = CRAFT_SOUND_PIG;
		else if (g_strcmp0(e->kind, "chicken") == 0)
			sound = CRAFT_SOUND_CHICKEN;
		else if (g_strcmp0(e->kind, "sheep") == 0)
			sound = CRAFT_SOUND_SHEEP;
		else if (g_strcmp0(e->kind, "cinder_colossus") == 0)
			sound = CRAFT_SOUND_COLOSSUS;
		else
			continue;
		if (g_random_double() < dt / 8.0)
		{
			gdouble pos[3] = { e->pos[0], e->pos[1] + 1.0, e->pos[2] };

			craft_client_audio_play(self, sound, pos);
		}
	}
}

/*
 * update_weather_loops:
 *
 * Glides the rain and wind loops toward what the weather asked for
 * (craft_client_audio_set_weather()), at the ambient volume; @paused
 * stops them where they are.
 */
static void
update_weather_loops(
	CraftClient *self,
	gdouble      dt,
	gboolean     paused
){
	CraftClientAudio *au = self->audio;
	gfloat ambient = volume_of(self, "client.audio.ambient_volume");
	gfloat step = (gfloat)(dt * 0.6);
	guint i;

	for (i = 0; i < N_WEATHER_LOOPS; i++)
	{
		if (!au->have_weather[i])
			continue;
		if (paused)
		{
			if (IsMusicStreamPlaying(au->weather[i]))
				PauseMusicStream(au->weather[i]);
			continue;
		}
		au->weather_gain[i] += CLAMP(au->weather_target[i] - au->weather_gain[i], -step, step);
		if (au->weather_gain[i] * ambient > 0.001f)
		{
			if (!IsMusicStreamPlaying(au->weather[i]))
				PlayMusicStream(au->weather[i]);
			SetMusicVolume(au->weather[i], au->weather_gain[i] * ambient);
			UpdateMusicStream(au->weather[i]);
		}
		else if (IsMusicStreamPlaying(au->weather[i]))
			PauseMusicStream(au->weather[i]);
	}
}

/**
 * craft_client_audio_set_engine:
 * @self: a client
 * @loop: (nullable): the engine loop of the vehicle driven
 *   ("motorcycle_loop", "atv_loop", "truck_loop"), or %NULL for none
 * @gain: 0 (off: an empty tank) .. 1
 * @pitch: the playback rate: higher with speed
 *
 * The engine of the vehicle being driven, at the effects volume.
 */
void
craft_client_audio_set_engine(
	CraftClient *self,
	const gchar *loop,
	gfloat       gain,
	gfloat       pitch
){
	CraftClientAudio *au = self->audio;
	gint which = -1;
	guint i;

	if (au == NULL)
		return;
	for (i = 0; loop != NULL && i < N_ENGINES; i++)
		if (g_strcmp0(loop, engine_files[i]) == 0 && au->have_engine[i])
			which = (gint)i;
	if (which != au->engine_on && au->engine_on >= 0 && IsMusicStreamPlaying(au->engine[au->engine_on]))
		PauseMusicStream(au->engine[au->engine_on]);
	au->engine_on = which;
	au->engine_gain = CLAMP(gain, 0.0f, 1.0f);
	au->engine_pitch = CLAMP(pitch, 0.5f, 2.5f);
}

/* update_engine: the engine loop plays while the world does */
static void
update_engine(
	CraftClient *self,
	gboolean     paused
){
	CraftClientAudio *au = self->audio;
	Music m;
	gfloat gain;

	if (au->engine_on < 0)
		return;
	m = au->engine[au->engine_on];
	gain = au->engine_gain * volume_of(self, "client.audio.effects_volume") * 0.7f;
	if (paused || gain <= 0.001f)
	{
		if (IsMusicStreamPlaying(m))
			PauseMusicStream(m);
		return;
	}
	if (!IsMusicStreamPlaying(m))
		PlayMusicStream(m);
	SetMusicVolume(m, gain);
	SetMusicPitch(m, au->engine_pitch);
	UpdateMusicStream(m);
}

/**
 * craft_client_audio_set_weather:
 * @self: a client
 * @rain: how loud the rain should be, 0..1 (its strength times how open
 *   the sky is around the player)
 * @wind: how loud the wind should be, 0..1
 * @blizzard: how loud a blizzard's howl should be, 0..1 (0.66)
 * @heat: how loud a heat wave's cicadas should be, 0..1 (0.66)
 * @roof: how loud rain on the roof overhead should be, 0..1 (0.66)
 *
 * The weather's loops glide toward these over a second or two.
 */
void
craft_client_audio_set_weather(
	CraftClient *self,
	gfloat       rain,
	gfloat       wind,
	gfloat       blizzard,
	gfloat       heat,
	gfloat       roof
){
	CraftClientAudio *au = self->audio;

	if (au == NULL)
		return;
	au->weather_target[0] = CLAMP(rain, 0.0f, 1.0f);
	au->weather_target[1] = CLAMP(wind, 0.0f, 1.0f);
	au->weather_target[2] = CLAMP(blizzard, 0.0f, 1.0f);
	au->weather_target[3] = CLAMP(heat, 0.0f, 1.0f);
	au->weather_target[4] = CLAMP(roof, 0.0f, 1.0f);
}

/**
 * craft_client_audio_thunder:
 * @self: a client
 * @distance: blocks to the strike
 * @pan: 0 (left) .. 1 (right), 0.5 ahead
 *
 * Thunder: a crack close by, a rumble further off, fainter with distance
 * (heard to 256 blocks), at the effects volume.
 */
void
craft_client_audio_thunder(
	CraftClient *self,
	gdouble      distance,
	gfloat       pan
){
	CraftClientAudio *au = self->audio;
	CraftSound sound = (distance < 48.0) ? CRAFT_SOUND_THUNDER_NEAR : CRAFT_SOUND_THUNDER_FAR;
	gfloat gain;
	Sound s;

	if (au == NULL || !au->have[sound])
		return;
	gain = (gfloat)CLAMP(1.0 - distance / 256.0, 0.0, 1.0) * volume_of(self, "client.audio.effects_volume");
	if (gain <= 0.001f)
		return;
	s = au->sounds[sound][au->next[sound]];
	au->next[sound] = (au->next[sound] + 1) % VOICES;
	SetSoundVolume(s, gain);
	SetSoundPan(s, CLAMP(pan, 0.0f, 1.0f));
	SetSoundPitch(s, 0.9f + 0.2f * (gfloat)g_random_double());
	PlaySound(s);
}

/**
 * craft_client_audio_update:
 * @self: a client
 * @dt: seconds since the last frame
 *
 * Once a frame: music, machine hums, moving fluid, the player's own
 * sounds and the mobs'.  Resets the per-frame block-sound budget.
 */
void
craft_client_audio_update(
	CraftClient *self,
	gdouble      dt
){
	CraftClientAudio *au = self->audio;

	if (au == NULL)
	{
		/* (without sound the mark on the screen still counts down) */
		craft_client_ears_frame(self, NULL, dt);
		return;
	}
	au->block_sounds = 0;
	craft_client_ears_frame(self, au->ears, dt);
	follow_world(self);
	if (au->space != NULL)
	{
		gdouble eye[3];
		gdouble dir[3];

		craft_client_eye(self, eye, dir);
		craft_sound_space_update(au->space, eye, self->yaw, self->pitch, self->eye_fluid != LRG_VOXEL_AIR ? 1.0 : 0.0);
	}
	if (self->state != CRAFT_CLIENT_PLAYING || craft_client_world_paused(self))
	{
		guint i;

		/* out of a world (or in a paused one) no machine hums: a loop
		 * left playing without updates would repeat its last buffer */
		for (i = 0; i < N_LOOPS; i++)
			if (au->have_loop[i] && IsMusicStreamPlaying(au->loops[i]))
				PauseMusicStream(au->loops[i]);
		pause_fluid_loops(au);
		update_ambient(self, dt, TRUE);
		update_weather_loops(self, dt, TRUE);
		update_engine(self, TRUE);
		update_music(self, dt);
		return;
	}
	update_music(self, dt);
	update_loops(self);
	update_fluid_loops(self, dt);
	update_ambient(self, dt, FALSE);
	update_weather_loops(self, dt, FALSE);
	update_engine(self, FALSE);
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
	guint fluids = 0;
	guint flowing = 0;
	guint ambients = 0;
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
	for (i = 0; i < N_FLUID_LOOPS; i++)
	{
		fluids += au->have_fluid[i] ? 1 : 0;
		flowing += (au->have_fluid[i] && IsMusicStreamPlaying(au->fluid[i])) ? 1 : 0;
	}
	for (i = 0; i < N_AMBIENT; i++)
		ambients += (au->have_ambient[i] && IsMusicStreamPlaying(au->ambient[i])) ? 1 : 0;
	return g_strdup_printf("audio: %u/%u sounds, %u/%u hums (%u on), %u ambient on, %u/%u fluid loops (%u on: "
	                       "falls %u, pours %u, river %u, lava %u, oil %u), %u/%u tracks; music %s%s",
	                       sounds, (guint)CRAFT_N_SOUNDS, loops, (guint)N_LOOPS, hums, ambients, fluids,
	                       (guint)N_FLUID_LOOPS, flowing, au->fluid_heard[FLUID_WATERFALL],
	                       au->fluid_heard[FLUID_POUR], au->fluid_heard[FLUID_RIVER], au->fluid_heard[FLUID_LAVA],
	                       au->fluid_heard[FLUID_OIL], tracks, (guint)N_TRACKS,
	                       au->track == TRACK_NONE ? "none" : track_names[au->track],
	                       au->track == TRACK_NONE ? "" : (au->in_body ? " (loop)" : " (intro)"));
}
