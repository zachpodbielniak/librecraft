/* craft-client-weather.c - rain, snow, storms and lightning on the client
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server tells the player the weather where they stand (WEATHER, once
 * a second when it changes) and every strike within 256 blocks
 * (LIGHTNING).  Here:
 *
 *   falling    libregnum's LrgVoxelWeatherFx keeps rain streaks or snow
 *              flakes around the eye, only under open sky, landing on what
 *              they reach (rain rings on water through the splash
 *              effects).  client.graphics.particles scales how many (off:
 *              none).  The wind slants them: a storm blows hard.
 *   sky        clouds darken the sky, the ambient light and the sun (rain
 *              by up to 45 %, a storm 60 %, snow 30 %), easing over a few
 *              seconds rather than at once.
 *   lightning  a flash that lights the sky and fades in a third of a
 *              second, a jagged bolt from high above down to the block it
 *              struck for a quarter of a second, and its thunder, delayed
 *              by the distance (sound travels 343 m/s: a block is a metre).
 *   sound      the rain loop at the rain's strength times how open the
 *              sky is around the player (muffled indoors), the wind loop
 *              in storms and snow.
 *
 * A paused single-player world holds everything still.  Everything here
 * is the main thread's.
 */

#include "craft-client-private.h"

#include <math.h>
#include <rlgl.h>

#define FLASH_FADE    (3.0f)    /* per second */
#define BOLT_SECONDS  (0.25f)
#define BOLT_HEIGHT   (90.0)    /* blocks above the strike the bolt starts */
#define SOUND_SPEED   (343.0)   /* blocks per second */
#define SKY_EASE      (0.4f)    /* per second, toward the weather's darkness */

typedef struct
{
	gdouble when;      /* seconds left */
	gdouble distance;
	gfloat  pan;
} CraftClientThunder;

/* the darkness the weather asks for, 0 .. 1 */
static gfloat
darkness(
	CraftClient *self
){
	if (!self->has_weather)
		return 0.0f;
	switch (self->weather.kind)
	{
	case CRAFT_WEATHER_RAIN:
		return 0.45f * (gfloat)self->weather.intensity;
	case CRAFT_WEATHER_STORM:
		return 0.6f * (gfloat)MAX(self->weather.intensity, 0.5);
	case CRAFT_WEATHER_SNOW:
		return 0.3f * (gfloat)self->weather.intensity;
	/* 0.65: a blizzard is a white-out */
	case CRAFT_WEATHER_BLIZZARD:
		return 0.55f * (gfloat)MAX(self->weather.intensity, 0.6);
	/* 0.80: how thick Mars's dust is (its own colours: craft-client.c) */
	case CRAFT_WEATHER_DUST_STORM:
		return CRAFT_CLIENT_DUST_DARK * (gfloat)self->weather.intensity;
	default:
		return 0.0f;
	}
}

/* how many streaks or flakes the particle setting allows at full strength */
static guint
particle_cap(
	CraftClient *self
){
	const gchar *level = craft_config_get_string(self->config, "client.graphics.particles");

	if (g_strcmp0(level, "off") == 0)
		return 0;
	if (g_strcmp0(level, "minimal") == 0)
		return 600;
	if (g_strcmp0(level, "decreased") == 0)
		return 1800;
	return 4096;
}

/**
 * craft_client_weather_init:
 * @self: a client
 *
 * Creates the rain and snow for the client's world copy.
 */
void
craft_client_weather_init(
	CraftClient *self
){
	self->weather_fx = lrg_voxel_weather_fx_new(self->world);
	/* a fixed seed keeps screenshots repeatable */
	lrg_voxel_weather_fx_set_seed(self->weather_fx, 0x5eaf00d);
	lrg_voxel_weather_fx_set_range(self->weather_fx, 20.0);
	if (self->fluid_fx != NULL)
		lrg_voxel_weather_fx_set_fluid_fx(self->weather_fx, self->fluid_fx);
	self->thunder = g_array_new(FALSE, FALSE, sizeof(CraftClientThunder));
}

/**
 * craft_client_weather_shutdown:
 * @self: a client
 *
 * Frees it, while the window (its texture's GL context) is still open.
 */
void
craft_client_weather_shutdown(
	CraftClient *self
){
	g_clear_object(&self->weather_fx);
	g_clear_pointer(&self->thunder, g_array_unref);
}

/**
 * craft_client_weather_reset:
 * @self: a client
 *
 * Leaving a world: a clear sky until the next one says otherwise.
 */
void
craft_client_weather_reset(
	CraftClient *self
){
	if (self->weather_fx != NULL)
	{
		lrg_voxel_weather_fx_clear(self->weather_fx);
		lrg_voxel_weather_fx_set_precipitation(self->weather_fx, LRG_VOXEL_PRECIPITATION_NONE, 0.0f);
	}
	memset(&self->weather, 0, sizeof(self->weather));
	self->has_weather = FALSE;
	self->weather_shown = 0.0f;
	craft_client_wet_reset(self);
	self->flash = 0.0f;
	self->bolt_time = 0.0f;
	if (self->thunder != NULL)
		g_array_set_size(self->thunder, 0);
	craft_client_audio_set_weather(self, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
}

/**
 * craft_client_weather_packet:
 * @self: a client
 * @type: %CRAFT_PACKET_WEATHER or %CRAFT_PACKET_LIGHTNING
 * @body: its body
 *
 * The weather where the player is, or a strike near them.
 */
void
craft_client_weather_packet(
	CraftClient     *self,
	CraftPacketType  type,
	GVariant        *body
){
	if (type == CRAFT_PACKET_WEATHER)
	{
		guchar kind;
		guchar season;

		g_variant_get(body, "(yydddd)", &kind, &season, &self->weather.intensity, &self->weather.temperature,
		              &self->weather.sunlight, &self->weather.wind);
		self->weather.kind = (CraftWeatherKind)MIN(kind, (guchar)CRAFT_WEATHER_DUST_STORM);
		self->weather.season = (CraftSeason)MIN(season, (guchar)CRAFT_SEASON_WINTER);
		/* a server's numbers are checked like any other input */
		self->weather.intensity = isfinite(self->weather.intensity) ? CLAMP(self->weather.intensity, 0.0, 1.0) : 0.0;
		self->weather.temperature = isfinite(self->weather.temperature) ? CLAMP(self->weather.temperature, 0.0, 1.0) : 0.5;
		self->weather.sunlight = isfinite(self->weather.sunlight) ? CLAMP(self->weather.sunlight, 0.0, 1.0) : 1.0;
		self->weather.wind = isfinite(self->weather.wind) ? CLAMP(self->weather.wind, 0.0, 5.0) : 1.0;
		self->has_weather = TRUE;
	}
	else if (type == CRAFT_PACKET_LIGHTNING)
	{
		gint x;
		gint y;
		gint z;
		gboolean rod;
		gdouble eye[3];
		gdouble dir[3];
		gdouble dx;
		gdouble dz;
		gdouble distance;
		CraftClientThunder t;

		g_variant_get(body, "(iiib)", &x, &y, &z, &rod);
		craft_client_eye(self, eye, dir);
		self->bolt[0] = x + 0.5;
		self->bolt[1] = y + 1.0;
		self->bolt[2] = z + 0.5;
		self->bolt_time = BOLT_SECONDS;
		self->bolt_seed = (guint32)g_random_int();
		dx = self->bolt[0] - eye[0];
		dz = self->bolt[2] - eye[2];
		distance = sqrt(dx * dx + dz * dz);
		self->flash = (gfloat)CLAMP(1.2 - distance / 200.0, 0.3, 1.0);
		/* thunder arrives at the speed of sound, from the bolt's side */
		t.when = MIN(distance, 256.0) / SOUND_SPEED;
		t.distance = distance;
		{
			gdouble right[2] = { -dir[2], dir[0] };
			gdouble len = sqrt(right[0] * right[0] + right[1] * right[1]);
			gdouble side = (len > 1e-6 && distance > 1e-6) ? (dx * right[0] + dz * right[1]) / (len * distance) : 0.0;

			t.pan = (gfloat)CLAMP(0.5 - 0.4 * side, 0.0, 1.0);
		}
		if (self->thunder != NULL && self->thunder->len < 16)
			g_array_append_val(self->thunder, t);
	}
}

/**
 * craft_client_weather_sky:
 * @self: a client
 * @horizon: (inout): the sky's colour at the horizon
 * @ambient: (inout): the ambient light
 * @day: (inout): the sun's strength, 0..1
 *
 * Clouds darken the sky, the ambient light and the sun; a lightning flash
 * lights them.
 */
void
craft_client_weather_sky(
	CraftClient *self,
	GrlColor    *horizon,
	GrlColor    *ambient,
	gfloat      *day
){
	gfloat dark = self->weather_shown;
	gfloat flash = self->flash;
	GrlColor zenith;
	guint8 grey;

	/* the dome itself: its zenith and horizon grey and darken the same way */
	lrg_sky_dome_get_zenith_color(self->sky, &zenith);
	grey = (guint8)(0.3f * zenith.r + 0.59f * zenith.g + 0.11f * zenith.b);
	zenith.r = (guint8)CLAMP((zenith.r * (1.0f - dark * 0.6f) + grey * dark * 0.6f) * (1.0f - dark * 0.65f) + 255.0f * flash * 0.5f, 0.0f, 255.0f);
	zenith.g = (guint8)CLAMP((zenith.g * (1.0f - dark * 0.6f) + grey * dark * 0.6f) * (1.0f - dark * 0.65f) + 255.0f * flash * 0.5f, 0.0f, 255.0f);
	zenith.b = (guint8)CLAMP((zenith.b * (1.0f - dark * 0.6f) + grey * dark * 0.6f) * (1.0f - dark * 0.6f) + 255.0f * flash * 0.55f, 0.0f, 255.0f);
	lrg_sky_dome_set_zenith_color(self->sky, &zenith);

	/* the sky greys toward a cloud colour as well as darkening */
	grey = (guint8)(0.3f * horizon->r + 0.59f * horizon->g + 0.11f * horizon->b);
	horizon->r = (guint8)CLAMP((horizon->r * (1.0f - dark * 0.5f) + grey * dark * 0.5f) * (1.0f - dark * 0.6f) + 255.0f * flash * 0.6f, 0.0f, 255.0f);
	horizon->g = (guint8)CLAMP((horizon->g * (1.0f - dark * 0.5f) + grey * dark * 0.5f) * (1.0f - dark * 0.6f) + 255.0f * flash * 0.6f, 0.0f, 255.0f);
	horizon->b = (guint8)CLAMP((horizon->b * (1.0f - dark * 0.5f) + grey * dark * 0.5f) * (1.0f - dark * 0.55f) + 255.0f * flash * 0.65f, 0.0f, 255.0f);
	lrg_sky_dome_set_horizon_color(self->sky, horizon);
	ambient->r = (guint8)CLAMP(ambient->r * (1.0f - dark * 0.5f) + 200.0f * flash, 0.0f, 255.0f);
	ambient->g = (guint8)CLAMP(ambient->g * (1.0f - dark * 0.5f) + 200.0f * flash, 0.0f, 255.0f);
	ambient->b = (guint8)CLAMP(ambient->b * (1.0f - dark * 0.45f) + 220.0f * flash, 0.0f, 255.0f);
	*day *= 1.0f - dark;

	/* smog (0.47): the sky and the light turn a dull brownish grey with the
	 * air's level, from the haze mark (a hint) to the bad air mark (thick) */
	if (self->smog_shown > 0.0f)
	{
		gfloat s = self->smog_shown;
		const gfloat smog[3] = { 150.0f, 132.0f, 98.0f };

		horizon->r = (guint8)(horizon->r * (1.0f - 0.7f * s) + smog[0] * 0.7f * s);
		horizon->g = (guint8)(horizon->g * (1.0f - 0.7f * s) + smog[1] * 0.7f * s);
		horizon->b = (guint8)(horizon->b * (1.0f - 0.7f * s) + smog[2] * 0.7f * s);
		lrg_sky_dome_set_horizon_color(self->sky, horizon);
		lrg_sky_dome_get_zenith_color(self->sky, &zenith);
		zenith.r = (guint8)(zenith.r * (1.0f - 0.55f * s) + smog[0] * 0.55f * s);
		zenith.g = (guint8)(zenith.g * (1.0f - 0.55f * s) + smog[1] * 0.55f * s);
		zenith.b = (guint8)(zenith.b * (1.0f - 0.55f * s) + smog[2] * 0.55f * s);
		lrg_sky_dome_set_zenith_color(self->sky, &zenith);
		ambient->r = (guint8)(ambient->r * (1.0f - 0.25f * s) + smog[0] * 0.25f * s);
		ambient->g = (guint8)(ambient->g * (1.0f - 0.25f * s) + smog[1] * 0.25f * s);
		ambient->b = (guint8)(ambient->b * (1.0f - 0.3f * s) + smog[2] * 0.3f * s);
		*day *= 1.0f - 0.3f * s;
	}
}

/**
 * craft_client_smog_frame: (skip)
 * @self: a client
 * @dt: seconds since the last frame
 *
 * Eases the smog drawn toward the air's level (POLLUTION).
 */
void
craft_client_smog_frame(
	CraftClient *self,
	gdouble      dt
){
	gfloat want = 0.0f;

	if (self->air_haze > 0.0 && self->air_bad > self->air_haze && self->air_level > self->air_haze * 0.5)
		want = (gfloat)CLAMP((self->air_level - self->air_haze * 0.5) / (self->air_bad - self->air_haze * 0.5), 0.0, 1.0);
	self->smog_shown += (want - self->smog_shown) * (gfloat)CLAMP(dt * 0.5, 0.0, 1.0);
}

/**
 * craft_client_smog_hud: (skip)
 * @self: a client
 * @scale: the GUI scale
 *
 * The haze over the view, and a line saying what the air is like when it
 * is not clean.
 */
void
craft_client_smog_hud(
	CraftClient *self,
	gint         scale
){
	const gchar *what = NULL;
	Color c = { 230, 210, 150, 255 };

	if (self->smog_shown > 0.01f)
		DrawRectangle(0, 0, self->width, self->height, (Color){ 120, 104, 70, (guint8)(70.0f * self->smog_shown) });
	if (self->air_bad > 0.0 && self->air_level >= self->air_bad)
	{
		what = "Bad air: you heal at half speed";
		c = (Color){ 240, 140, 110, 255 };
	}
	else if (self->air_acid > 0.0 && self->air_level >= self->air_acid)
		what = self->weather_shown > 0.2f ? "Acid rain: crops grow slowly and wear their soil" : "Heavy smog: rain here falls acid";
	else if (self->air_haze > 0.0 && self->air_level >= self->air_haze)
		what = "Smog";
	if (what != NULL)
	{
		const gchar *line = TextFormat("%s (air %.0f)", what, self->air_level);
		gint fs = 9 * scale;

		DrawText(line, 9 * scale, self->height - 42 * scale + 1, fs, (Color){ 0, 0, 0, 160 });
		DrawText(line, 8 * scale, self->height - 42 * scale, fs, c);
	}
}

/**
 * craft_client_weather_frame:
 * @self: a client
 * @eye: (array fixed-size=3): the eye, world coordinates
 * @daylight: the sky's brightness this frame
 *
 * One frame: the falling rain or snow, the sky easing toward the weather,
 * the flash fading, thunder arriving, the loops' volumes.
 */
void
craft_client_weather_frame(
	CraftClient   *self,
	const gdouble *eye,
	gfloat         daylight
){
	gboolean paused = craft_client_world_paused(self);
	gfloat dt = paused ? 0.0f : GetFrameTime();
	LrgVoxelPrecipitation kind = LRG_VOXEL_PRECIPITATION_NONE;
	gfloat intensity = (gfloat)self->weather.intensity;
	gfloat target = darkness(self);
	gfloat exposure;
	guint cap;
	guint i;

	if (self->weather_fx == NULL)
		return;

	/* 1. the sky eases toward the weather; the flash and bolt fade */
	self->weather_shown += CLAMP(target - self->weather_shown, -SKY_EASE * dt, SKY_EASE * dt);
	self->flash = MAX(0.0f, self->flash - FLASH_FADE * dt);
	self->bolt_time = MAX(0.0f, self->bolt_time - dt);

	/* 2. what falls, how much and how it slants */
	if (self->has_weather && intensity > 0.0f)
	{
		if (self->weather.kind == CRAFT_WEATHER_RAIN || self->weather.kind == CRAFT_WEATHER_STORM)
			kind = LRG_VOXEL_PRECIPITATION_RAIN;
		else if (self->weather.kind == CRAFT_WEATHER_SNOW || self->weather.kind == CRAFT_WEATHER_BLIZZARD)
			kind = LRG_VOXEL_PRECIPITATION_SNOW;
	}
	if (self->weather.kind == CRAFT_WEATHER_STORM)
		intensity = MAX(intensity, 0.6f);
	/* 0.65: a blizzard's snow at its thickest */
	if (self->weather.kind == CRAFT_WEATHER_BLIZZARD)
		intensity = 1.0f;
	cap = particle_cap(self);
	if (lrg_voxel_weather_fx_get_max_particles(self->weather_fx) != cap)
		lrg_voxel_weather_fx_set_max_particles(self->weather_fx, cap);
	lrg_voxel_weather_fx_set_precipitation(self->weather_fx, kind, intensity);
	{
		/* a breeze from the west, stronger in a storm, veering slowly */
		gfloat strength = (gfloat)MAX(self->weather.wind - 0.8, 0.0) * 3.0f;
		gfloat angle = (gfloat)(self->world_time % 24000) / 24000.0f * 2.0f * (gfloat)G_PI;

		lrg_voxel_weather_fx_set_wind(self->weather_fx, strength * cosf(angle * 0.25f), strength * 0.4f * sinf(angle));
	}
	lrg_voxel_weather_fx_set_daylight(self->weather_fx, daylight);
	if (dt > 0.0f)
		lrg_voxel_weather_fx_update(self->weather_fx, dt, eye[0], eye[1], eye[2]);
	craft_client_wet_frame(self, eye, (kind == LRG_VOXEL_PRECIPITATION_RAIN) ? intensity : 0.0f, dt);
	exposure = craft_client_rv_indoors(self) ? 0.0f : lrg_voxel_weather_fx_get_exposure(self->weather_fx);

	/* 3. thunder, as it arrives */
	for (i = 0; self->thunder != NULL && i < self->thunder->len; )
	{
		CraftClientThunder *t = &g_array_index(self->thunder, CraftClientThunder, i);

		t->when -= dt;
		if (t->when <= 0.0)
		{
			craft_client_audio_thunder(self, t->distance, t->pan);
			g_array_remove_index_fast(self->thunder, i);
		}
		else
			i++;
	}

	/* 4. the loops: rain muffled indoors, wind in storms and snow */
	if (paused || self->state != CRAFT_CLIENT_PLAYING)
		craft_client_audio_set_weather(self, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
	else
	{
		/* 0.66: under a roof the rain drums on it instead; a blizzard
		 * howls (its own loop, not the storm's wind); a heat wave's
		 * cicadas sing by day out in the open */
		gboolean blizzard = self->weather.kind == CRAFT_WEATHER_BLIZZARD;
		gfloat raining = (kind == LRG_VOXEL_PRECIPITATION_RAIN) ? intensity : 0.0f;
		gfloat wind = (!blizzard && (self->weather.kind == CRAFT_WEATHER_STORM || self->weather.kind == CRAFT_WEATHER_DUST_STORM ||
		                            kind == LRG_VOXEL_PRECIPITATION_SNOW))
		              ? intensity * (0.35f + 0.65f * exposure) * (self->weather.kind == CRAFT_WEATHER_SNOW ? 0.5f : 1.0f)
		              : 0.0f;
		gdouble hour = fmod(self->world_time / 1000.0 + 6.0, 24.0);   /* (what is heard: never photo mode's hour) */
		gfloat heat = (self->weather.kind == CRAFT_WEATHER_HEAT_WAVE && hour >= 8.0 && hour < 19.0)
		              ? 0.6f * (0.2f + 0.8f * exposure) : 0.0f;

		craft_client_audio_set_weather(self, raining * (0.1f + 0.9f * exposure), wind,
		                               blizzard ? intensity * (0.35f + 0.65f * exposure) : 0.0f, heat,
		                               raining * 0.9f * (1.0f - exposure));
	}
}

/**
 * craft_client_weather_draw:
 * @self: a client
 *
 * The rain or snow and a lightning bolt; inside the 3D mode, after the
 * world and the splashes.
 */
void
craft_client_weather_draw(
	CraftClient *self
){
	if (self->weather_fx == NULL)
		return;
	lrg_voxel_weather_fx_draw(self->weather_fx, self->renderer);
	if (self->bolt_time > 0.0f)
	{
		/* a jagged path down from high above, the same while it shows */
		guint32 seed = self->bolt_seed;
		Vector3 a = { (gfloat)(self->bolt[0] - self->origin[0]), (gfloat)(self->bolt[1] + BOLT_HEIGHT - self->origin[1]),
		              (gfloat)(self->bolt[2] - self->origin[2]) };
		guint alpha = (guint)(255.0f * CLAMP(self->bolt_time / BOLT_SECONDS, 0.0f, 1.0f));
		gint step;

		for (step = 1; step <= 18; step++)
		{
			Vector3 b;
			gfloat jitter = (step == 18) ? 0.0f : 2.2f;

			seed = seed * 1664525u + 1013904223u;
			b.x = (gfloat)(self->bolt[0] - self->origin[0]) + jitter * ((gfloat)((seed >> 8) & 0xffff) / 32768.0f - 1.0f);
			seed = seed * 1664525u + 1013904223u;
			b.z = (gfloat)(self->bolt[2] - self->origin[2]) + jitter * ((gfloat)((seed >> 8) & 0xffff) / 32768.0f - 1.0f);
			b.y = (gfloat)(self->bolt[1] + BOLT_HEIGHT * (1.0 - step / 18.0) - self->origin[1]);
			DrawCylinderEx(a, b, 0.12f, 0.12f, 4, (Color){ 230, 235, 255, (guint8)alpha });
			DrawCylinderEx(a, b, 0.35f, 0.35f, 6, (Color){ 160, 170, 255, (guint8)(alpha / 4) });
			a = b;
		}
	}
}

/**
 * craft_client_weather_describe:
 * @self: a client
 *
 * The F3 overlay's line.
 *
 * Returns: (transfer full): the line
 */
gchar *
craft_client_weather_describe(
	CraftClient *self
){
	if (!self->has_weather || self->weather_fx == NULL)
		return g_strdup("Weather: (none yet)");
	return g_strdup_printf("Weather: %s %.0f %%, %s, temperature %.2f, sun %.0f %%, wind x%.1f; %u falling, "
	                       "sky open %.0f %%%s",
	                       craft_weather_kind_to_string(self->weather.kind), self->weather.intensity * 100.0,
	                       craft_season_to_string(self->weather.season), self->weather.temperature,
	                       self->weather.sunlight * 100.0, self->weather.wind,
	                       lrg_voxel_weather_fx_get_particle_count(self->weather_fx),
	                       lrg_voxel_weather_fx_get_exposure(self->weather_fx) * 100.0,
	                       lrg_voxel_weather_fx_is_sheltered(self->weather_fx) ? ", sheltered" : "");
}

/* ── radiation (0.49) ────────────────────────────────────────────────── */

/**
 * craft_client_radiation_frame: (skip)
 * @self: a client
 * @dt: seconds since the last frame
 *
 * A Geiger counter in hand clicks, faster the more radiation there is (a
 * random wait, as a real one counts).
 */
void
craft_client_radiation_frame(
	CraftClient *self,
	gdouble      dt
){
	gdouble per_second;

	if (!self->rad_geiger)
		return;
	/* a few background counts a second, then the field's */
	per_second = MIN(40.0, 0.3 + self->rad_rate * 4.0);
	self->rad_click -= dt;
	if (self->rad_click > 0.0)
		return;
	self->rad_click = -log(MAX(1e-6, g_random_double())) / per_second;
	craft_client_audio_play_named(self, "geiger_click", self->pos, 0.9 + 0.2 * g_random_double());
}

/**
 * craft_client_radiation_hud: (skip)
 * @self: a client drawing its HUD
 * @scale: the GUI scale
 *
 * The Geiger counter's reading, and sickness when the dose is high.
 */
void
craft_client_radiation_hud(
	CraftClient *self,
	gint         scale
){
	const gchar *line = NULL;
	Color c = { 200, 240, 140, 255 };
	gint fs = 9 * scale;

	if (self->rad_geiger)
		line = TextFormat("Geiger counter: %.2f mSv/min, dose %.0f mSv", self->rad_rate, self->rad_dose);
	if (self->rad_dose >= 100.0)
	{
		line = TextFormat("%s (dose %.0f mSv%s)", self->rad_dose >= 300.0 ? "Severe radiation sickness" : "Radiation sickness",
		                  self->rad_dose, self->rad_geiger ? TextFormat(", %.2f mSv/min", self->rad_rate) : "");
		c = (Color){ 240, 120, 100, 255 };
	}
	if (line == NULL)
		return;
	DrawText(line, 9 * scale, self->height - 54 * scale + 1, fs, (Color){ 0, 0, 0, 160 });
	DrawText(line, 8 * scale, self->height - 54 * scale, fs, c);
}


/**
 * craft_client_oxygen_hud: (skip)
 * @self: a client
 * @scale: the HUD's scale
 *
 * On the Moon (0.52): a gauge over the hotbar of the room's air (0.73)
 * where it can be breathed, else of the suit's oxygen; amber while a room
 * leaks, red and a warning when low or when there is neither.
 */
void
craft_client_oxygen_hud(
	CraftClient *self,
	gint         scale
){
	gint w = 120 * scale;
	gint h = 6 * scale;
	gint x = self->width / 2 - w / 2;
	gint y = self->height - 64 * scale;
	gint fs = 9 * scale;
	gfloat f;
	Color bar;
	const gchar *line;

	if (!self->o2_shown || !craft_dimension_airless(craft_dimension_at(self->pos[0], self->pos[2])))
		return;
	/* 0.80: what makes a walk on Mars worse now */
	if (craft_dimension_at(self->pos[0], self->pos[2]) == CRAFT_DIMENSION_MARS)
	{
		guint64 t = self->world_time % 24000;
		gboolean night = t >= 13000 && t < 23000;
		gboolean dust = self->has_weather && self->weather.kind == CRAFT_WEATHER_DUST_STORM && self->weather.intensity > 0.2;
		const gchar *why = dust ? (night ? "Dust storm, and a freezing night" : "Dust storm: little sun gets through")
		                        : (night && !self->o2_air) ? "Freezing: the suit's heater uses its supply twice as fast" : NULL;

		if (why != NULL)
			DrawText(why, 8 * scale, self->height - 42 * scale, fs, (Color){ 250, 205, 150, 255 });
	}
	f = (gfloat)MIN(self->o2_left, 600u) / 600.0f;
	if (self->o2_leak)
	{
		line = self->o2_suit ? TextFormat("The air is leaking out! %u%%  Suit %u:%02u", (guint)self->o2_room, self->o2_left / 60, self->o2_left % 60)
		                     : TextFormat("The air is leaking out! %u%%", (guint)self->o2_room);
		bar = (Color){ 255, 170, 60, 255 };
		f = self->o2_room / 100.0f;
	}
	else if (self->o2_air)
	{
		line = TextFormat("Air: %u%%", (guint)self->o2_room);
		bar = (Color){ 120, 200, 255, 255 };
		f = self->o2_room / 100.0f;
	}
	else if (!self->o2_suit)
	{
		line = (self->o2_room > 0) ? "The air is too thin!" : "No air and no space suit!";
		bar = (Color){ 230, 70, 60, 255 };
		f = 0.0f;
	}
	else
	{
		line = TextFormat("Suit oxygen: %u:%02u", self->o2_left / 60, self->o2_left % 60);
		bar = (self->o2_left < 60) ? (Color){ 230, 70, 60, 255 } : (Color){ 120, 200, 255, 255 };
	}
	DrawRectangle(x - 1, y - 1, w + 2, h + 2, (Color){ 0, 0, 0, 170 });
	DrawRectangle(x, y, (gint)(w * f), h, bar);
	DrawText(line, x + 1, y - fs - 2 * scale + 1, fs, (Color){ 0, 0, 0, 160 });
	DrawText(line, x, y - fs - 2 * scale, fs, bar);
}

/**
 * craft_client_moon_draw_earth: (skip)
 * @self: a client
 *
 * The Earth hangs in the Moon's black sky (0.52): a blue sphere with
 * green land and white cloud, far off in the south-east, drawn before
 * the terrain (so anything nearer covers it).
 */
void
craft_client_moon_draw_earth(
	CraftClient *self
){
	Vector3 dir = { 0.42f, 0.55f, 0.72f };
	gfloat dist = 180.0f;
	gfloat r = 14.0f;
	Vector3 c;
	Vector3 back;
	Vector3 u;
	Vector3 v;
	gfloat n;
	guint i;
	/* land and cloud on the face towards the Moon: across, up (in units of
	 * the radius), size; kind 0 land, 1 cloud */
	static const gfloat spots[][4] = {
		{ -0.35f, 0.25f, 0.34f, 0.0f },
		{ 0.30f, -0.25f, 0.30f, 0.0f },
		{ -0.05f, -0.45f, 0.20f, 0.0f },
		{ 0.10f, 0.55f, 0.22f, 1.0f },
		{ -0.50f, -0.30f, 0.16f, 1.0f },
		{ 0.52f, 0.20f, 0.16f, 1.0f },
	};

	if (craft_dimension_at(self->pos[0], self->pos[2]) != CRAFT_DIMENSION_MOON)
		return;
	n = sqrtf(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
	dir.x /= n;
	dir.y /= n;
	dir.z /= n;
	c.x = (gfloat)(self->pos[0] - self->origin[0]) + dir.x * dist;
	c.y = (gfloat)(self->pos[1] + 1.6 - self->origin[1]) + dir.y * dist;
	c.z = (gfloat)(self->pos[2] - self->origin[2]) + dir.z * dist;
	/* a frame on the face that looks back: back towards the eye, u across, v up */
	back.x = -dir.x;
	back.y = -dir.y;
	back.z = -dir.z;
	u.x = dir.z;
	u.y = 0.0f;
	u.z = -dir.x;
	n = sqrtf(u.x * u.x + u.z * u.z);
	u.x /= n;
	u.z /= n;
	v.x = back.y * u.z - back.z * u.y;
	v.y = back.z * u.x - back.x * u.z;
	v.z = back.x * u.y - back.y * u.x;
	DrawSphereEx(c, r, 24, 24, (Color){ 46, 110, 200, 255 });
	for (i = 0; i < G_N_ELEMENTS(spots); i++)
	{
		/* a small sphere just under the near face: it shows as a patch on the disc */
		gfloat a = spots[i][0];
		gfloat b = spots[i][1];
		gfloat depth = sqrtf(MAX(0.0f, 1.0f - a * a - b * b)) * 0.92f;
		Vector3 p;

		p.x = c.x + (u.x * a + v.x * b + back.x * depth) * r;
		p.y = c.y + (u.y * a + v.y * b + back.y * depth) * r;
		p.z = c.z + (u.z * a + v.z * b + back.z * depth) * r;
		DrawSphereEx(p, r * spots[i][2], 12, 12,
		             spots[i][3] > 0.5f ? (Color){ 240, 244, 248, 255 } : (Color){ 70, 150, 80, 255 });
	}
}

/**
 * craft_client_needs_hud: (skip)
 * @self: a client
 * @x0: the hotbar's left edge
 * @total: the hotbar's width
 * @bar_y: the health and food row's top
 * @scale: the HUD's scale
 *
 * Thirst and warmth (0.54), where the world mode has them: ten drops over
 * the food bar (blue, brown while sick), and over the health bar how the
 * body is ("Cold 34.6 C", the air it feels, wet; the HUD's font has no
 * degree sign).
 */
void
craft_client_needs_hud(
	CraftClient *self,
	gint         x0,
	gint         total,
	gint         bar_y,
	gint         scale
){
	gint row = bar_y - 10 * scale;
	gint i;

	if (self->needs_flags & 1u)
	{
		Color drop = (self->needs_flags & 4u) ? (Color){ 150, 120, 70, 255 } : (Color){ 70, 150, 235, 255 };

		for (i = 0; i < 10; i++)
		{
			gint dx = x0 + total - (i + 1) * 9 * scale;
			gdouble t = self->thirst - i * 2.0;

			DrawRectangle(dx, row, 8 * scale, 8 * scale, (Color){ 0, 20, 40, 200 });
			if (t > 0.0)
				DrawRectangle(dx + scale, row + scale, (gint)(6 * scale * MIN(t, 2.0) / 2.0), 6 * scale, drop);
		}
	}
	if (self->needs_flags & 2u)
	{
		CraftNeedsState st = craft_needs_state(self->body_temp);
		Color c = (st <= CRAFT_NEEDS_STATE_COLD) ? (Color){ 140, 200, 255, 255 }
		          : (st >= CRAFT_NEEDS_STATE_HOT) ? (Color){ 255, 140, 80, 255 } : (Color){ 220, 220, 220, 255 };
		gint fs = 7 * scale;
		/* over the health bar only: the air's reading goes when it would run into the drops */
		const gchar *line = TextFormat("%s %.1fC  air %.0fC%s", craft_needs_state_to_string(st), self->body_temp,
		                               self->feels, self->wetness > 0.3 ? " wet" : "");

		if (MeasureText(line, fs) > total / 2 - 4 * scale)
			line = TextFormat("%s %.1fC%s", craft_needs_state_to_string(st), self->body_temp, self->wetness > 0.3 ? " wet" : "");

		DrawText(line, x0 + 1, row + 1, fs, (Color){ 0, 0, 0, 160 });
		DrawText(line, x0, row, fs, c);
	}
}
