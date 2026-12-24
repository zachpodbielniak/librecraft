/* craft-weather.c - weather and seasons: where it rains, snows and storms
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Weather is a pure function of the world seed, a climate cell
 * (CRAFT_WEATHER_CELL blocks across), the time and the biome, like the
 * terrain: nothing is stored, every server and client computes the same.
 *
 *   seasons   a year is four seasons of server.weather.season_days days;
 *             a world starts in spring.  Winter is 0.35 colder than the
 *             biome, summer 0.15 warmer; the sun is weaker in winter
 *             (0.55) and autumn (0.8); winter and autumn are windier.
 *   spells    every CRAFT_WEATHER_SPELL ticks each cell draws its weather
 *             from a hash of the seed, the cell and the spell: about 55 %
 *             clear, 30 % rain, 15 % storm (more rain in autumn, more
 *             clear in summer); a dry biome (desert, badlands) almost never
 *             rains; below a temperature of 0.3 rain falls as snow.  The
 *             intensity rises and falls over the spell.
 *   effects   sunlight (clouds: rain 0.35, storm 0.15, snow 0.3), wind
 *             (storm 2.2, rain 1.3) and crop growth (rain 1.4; winter 0.2)
 *             go to the solar panels, wind turbines and farms.
 */

#include "librecraft.h"

#include <math.h>
#include <string.h>

/**
 * craft_season_of:
 * @time: the world's time, ticks
 * @season_days: days a season lasts (at least 1)
 *
 * Returns: the season
 */
CraftSeason
craft_season_of(
	guint64 time,
	guint   season_days
){
	guint64 day = time / 24000;

	return (CraftSeason)((day / MAX(season_days, 1u)) % 4);
}

/**
 * craft_season_to_string:
 * @season: a season
 *
 * Returns: its name
 */
const gchar *
craft_season_to_string(
	CraftSeason season
){
	static const gchar *const names[] = { "spring", "summer", "autumn", "winter" };

	return names[(guint)season & 3];
}

/**
 * craft_weather_kind_to_string:
 * @kind: a weather
 *
 * Returns: its name
 */
const gchar *
craft_weather_kind_to_string(
	CraftWeatherKind kind
){
	static const gchar *const names[] = { "clear", "rain", "storm", "snow", "blizzard", "heat_wave", "dust_storm" };

	return ((guint)kind < G_N_ELEMENTS(names)) ? names[(guint)kind] : "clear";
}

/**
 * craft_weather_kind_from_string:
 * @text: clear, rain, storm, snow, blizzard, heat_wave or dust_storm
 * @out: (out): the weather
 *
 * Returns: whether @text named one
 */
gboolean
craft_weather_kind_from_string(
	const gchar      *text,
	CraftWeatherKind *out
){
	guint i;

	for (i = 0; i <= (guint)CRAFT_WEATHER_DUST_STORM; i++)
	{
		if (g_strcmp0(text, craft_weather_kind_to_string((CraftWeatherKind)i)) == 0)
		{
			*out = (CraftWeatherKind)i;
			return TRUE;
		}
	}
	return FALSE;
}

/**
 * craft_weather_biome_temperature:
 * @biome: (nullable): a biome's name
 * @out_dry: (out) (optional): whether it hardly ever rains there
 *
 * Returns: the biome's temperature, 0 (frozen) .. 1 (scorching), from its
 *   name (snowy, frozen, ice, taiga, peaks are cold; desert, badlands,
 *   savanna, jungle, volcanic are hot; the rest mild)
 */
gdouble
craft_weather_biome_temperature(
	const gchar *biome,
	gboolean    *out_dry
){
	static const gchar *const cold[] = { "snow", "frozen", "ice", "tundra", "peak", "glacier", NULL };
	static const gchar *const cool[] = { "taiga", "mountain", "alpine", NULL };
	static const gchar *const hot[] = { "desert", "badland", "savanna", "jungle", "volcan", "mesa", NULL };
	static const gchar *const dry[] = { "desert", "badland", "mesa", NULL };
	guint i;

	if (out_dry != NULL)
	{
		*out_dry = FALSE;
		for (i = 0; biome != NULL && dry[i] != NULL; i++)
			*out_dry = *out_dry || strstr(biome, dry[i]) != NULL;
	}
	for (i = 0; biome != NULL && cold[i] != NULL; i++)
		if (strstr(biome, cold[i]) != NULL)
			return 0.1;
	for (i = 0; biome != NULL && cool[i] != NULL; i++)
		if (strstr(biome, cool[i]) != NULL)
			return 0.35;
	for (i = 0; biome != NULL && hot[i] != NULL; i++)
		if (strstr(biome, hot[i]) != NULL)
			return 0.85;
	return 0.55;
}

static gint
cell_of(
	gint v
){
	return (v >= 0) ? v / CRAFT_WEATHER_CELL : -((-v - 1) / CRAFT_WEATHER_CELL) - 1;
}

/**
 * craft_weather_apply:
 * @self: a weather
 * @kind: what falls (a cell's draw, or an operator's /weather)
 *
 * Fills in what @kind does to the sun, the wind and the crops in @self's
 * season (rain where it is cold enough falls as snow).
 */
void
craft_weather_apply(
	CraftWeather     *self,
	CraftWeatherKind  kind
){
	static const gdouble season_sun[] = { 0.9, 1.0, 0.8, 0.55 };
	static const gdouble season_wind[] = { 1.0, 0.8, 1.2, 1.3 };
	static const gdouble season_growth[] = { 1.2, 1.0, 0.8, 0.2 };
	gdouble clouds = 1.0;
	gdouble wind = 1.0;
	gdouble growth = 1.0;

	g_return_if_fail(self != NULL);
	if (kind == CRAFT_WEATHER_RAIN && self->temperature < 0.3)
		kind = CRAFT_WEATHER_SNOW;
	/* 0.80: only Mars has those (craft_weather_mars_at()) */
	if (kind == CRAFT_WEATHER_DUST_STORM)
		kind = CRAFT_WEATHER_CLEAR;
	self->kind = kind;
	switch (kind)
	{
	case CRAFT_WEATHER_RAIN:
		clouds = 0.35;
		wind = 1.3;
		growth = 1.4;
		break;
	case CRAFT_WEATHER_STORM:
		clouds = 0.15;
		wind = 2.2;
		growth = 1.4;
		break;
	case CRAFT_WEATHER_SNOW:
		clouds = 0.3;
		wind = 1.2;
		break;
	/* 0.65: the extremes */
	case CRAFT_WEATHER_BLIZZARD:
		clouds = 0.12;
		wind = 2.8;
		growth = 0.0;
		break;
	case CRAFT_WEATHER_HEAT_WAVE:
		clouds = 1.0;
		wind = 0.5;
		growth = 0.4;
		break;
	default:
		break;
	}
	self->sunlight = season_sun[self->season] * (1.0 - (1.0 - clouds) * MAX(self->intensity, 0.5));
	self->wind = season_wind[self->season] * wind;
	self->growth = season_growth[self->season] * growth;
}

/**
 * craft_weather_at:
 * @seed: the world seed
 * @x: block X
 * @z: block Z
 * @time: the world's time, ticks
 * @season_days: days a season lasts
 * @biome: (nullable): the biome there (its temperature, and whether it is
 *   dry)
 * @out: (out caller-allocates): the weather
 *
 * The weather and season at a place and time (see the top of this file).
 */
void
craft_weather_at(
	guint32       seed,
	gint          x,
	gint          z,
	guint64       time,
	guint         season_days,
	const gchar  *biome,
	CraftWeather *out
){
	static const gdouble season_temp[] = { 0.0, 0.15, -0.05, -0.35 };
	static const guint season_clear[] = { 50, 70, 40, 55 };   /* percent clear by season */
	gint cx = cell_of(x);
	gint cz = cell_of(z);
	guint64 spell = time / CRAFT_WEATHER_SPELL;
	guint32 h;
	guint roll;
	gboolean dry = FALSE;
	gdouble phase;
	CraftWeatherKind kind = CRAFT_WEATHER_CLEAR;

	g_return_if_fail(out != NULL);
	out->season = craft_season_of(time, season_days);
	out->temperature = CLAMP(craft_weather_biome_temperature(biome, &dry) + season_temp[out->season], 0.0, 1.0);
	h = lrg_voxel_hash3(cx, (gint)(spell & 0x7fffffff), cz, seed ^ 0x3ea7u);
	roll = h % 100;
	if (dry)
		roll = (roll < 95) ? 0 : roll;   /* a desert stays clear but for a rare storm */
	if (roll >= season_clear[out->season])
		kind = (roll >= 85) ? CRAFT_WEATHER_STORM : CRAFT_WEATHER_RAIN;
	/* 0.65: the extremes. A storm where it is freezing is a blizzard, and
	 * colder still; a clear summer spell where it is warm is now and then a
	 * heat wave, and hotter (a second hash, so the rain is as before) */
	if (kind == CRAFT_WEATHER_STORM && out->temperature < 0.3)
	{
		kind = CRAFT_WEATHER_BLIZZARD;
		out->temperature = MAX(0.0, out->temperature - 0.25);
	}
	else if (kind == CRAFT_WEATHER_CLEAR && out->season == CRAFT_SEASON_SUMMER && out->temperature >= 0.5 &&
	         lrg_voxel_hash3(cx, (gint)(spell & 0x7fffffff), cz, seed ^ 0x4ea7u) % 100 < 22)
	{
		kind = CRAFT_WEATHER_HEAT_WAVE;
		out->temperature = MIN(1.0, out->temperature + 0.3);
	}
	/* rises to its height mid-spell and eases off */
	phase = (gdouble)(time % CRAFT_WEATHER_SPELL) / CRAFT_WEATHER_SPELL;
	out->intensity = (kind == CRAFT_WEATHER_CLEAR) ? 0.0 : 0.3 + 0.7 * sin(G_PI * phase);
	craft_weather_apply(out, kind);
}

/**
 * craft_weather_mars_storm: (skip)
 * @self: the weather on Mars
 * @intensity: how thick the dust is, 0 (none) .. 1
 *
 * Fills in what a dust storm does: the sun reaches the ground at a tenth of
 * its strength in the thick of it, and the thin air blows.
 */
void
craft_weather_mars_storm(
	CraftWeather *self,
	gdouble       intensity
){
	g_return_if_fail(self != NULL);
	self->intensity = CLAMP(intensity, 0.0, 1.0);
	self->kind = (self->intensity > 0.0) ? CRAFT_WEATHER_DUST_STORM : CRAFT_WEATHER_CLEAR;
	/* half as far again from the sun as the Earth: 45 % of its light */
	self->sunlight = 0.45 * (1.0 - 0.9 * self->intensity);
	/* a gale there pushes like a breeze here */
	self->wind = 0.25 + 0.6 * self->intensity;
	self->growth = 0.3;
}

/**
 * craft_weather_mars_at: (skip)
 * @seed: the world seed
 * @x: block X, from Mars's origin
 * @z: block Z, from Mars's origin
 * @time: the world's time, ticks
 * @out: (out caller-allocates): the weather
 *
 * Mars's weather (0.80): clear, but for a dust storm on one day in six in
 * each region of 2048 blocks.  It takes an hour to rise and an hour to
 * settle and lasts the day between.  Pure, like the Earth's.
 */
void
craft_weather_mars_at(
	guint32       seed,
	gint          x,
	gint          z,
	guint64       time,
	CraftWeather *out
){
	gint cx = (gint)floor((gdouble)x / 2048.0);
	gint cz = (gint)floor((gdouble)z / 2048.0);
	guint64 day = time / 24000;
	gdouble t = (gdouble)(time % 24000);
	gdouble thick = 0.0;

	g_return_if_fail(out != NULL);
	memset(out, 0, sizeof(*out));
	/* a mild noon is as cold as our winter; the nights are far below it */
	out->temperature = (t < 12000.0) ? 0.25 * sin(G_PI * t / 12000.0) : 0.0;
	if (lrg_voxel_hash3(cx, (gint)(day & 0x7fffffff), cz, seed ^ 0xd057u) % 6 == 0)
		thick = CLAMP(MIN(t, 24000.0 - t) / 1000.0, 0.0, 1.0);
	craft_weather_mars_storm(out, thick);
}
