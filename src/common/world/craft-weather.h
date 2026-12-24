/* craft-weather.h - weather and seasons: where it rains, snows and storms
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_WEATHER_H
#define CRAFT_WEATHER_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CRAFT_WEATHER_CELL:
 *
 * Blocks across one climate cell: weather is the same over a cell and
 * changes from one to the next.
 */
#define CRAFT_WEATHER_CELL (512)

/**
 * CRAFT_WEATHER_SPELL:
 *
 * Ticks a spell of weather lasts (a few minutes); each cell draws its next
 * spell when one ends.
 */
#define CRAFT_WEATHER_SPELL (6000)

/**
 * CraftWeatherKind:
 * @CRAFT_WEATHER_CLEAR: sun (or stars)
 * @CRAFT_WEATHER_RAIN: rain
 * @CRAFT_WEATHER_STORM: heavy rain, wind and lightning
 * @CRAFT_WEATHER_SNOW: snow (rain where it is cold enough)
 * @CRAFT_WEATHER_BLIZZARD: a winter storm where it is cold: driving snow,
 *   bitter cold, no growth (0.65)
 * @CRAFT_WEATHER_HEAT_WAVE: a summer spell of fierce sun and heat that
 *   withers crops left dry (0.65)
 * @CRAFT_WEATHER_DUST_STORM: dust that hides the sun for a day, on Mars
 *   only (0.80)
 *
 * The weather of a place.
 */
typedef enum
{
	CRAFT_WEATHER_CLEAR,
	CRAFT_WEATHER_RAIN,
	CRAFT_WEATHER_STORM,
	CRAFT_WEATHER_SNOW,
	CRAFT_WEATHER_BLIZZARD,
	CRAFT_WEATHER_HEAT_WAVE,
	CRAFT_WEATHER_DUST_STORM
} CraftWeatherKind;

/**
 * CraftSeason:
 * @CRAFT_SEASON_SPRING: spring (a world starts in it)
 * @CRAFT_SEASON_SUMMER: summer
 * @CRAFT_SEASON_AUTUMN: autumn
 * @CRAFT_SEASON_WINTER: winter
 *
 * The season of a day.
 */
typedef enum
{
	CRAFT_SEASON_SPRING,
	CRAFT_SEASON_SUMMER,
	CRAFT_SEASON_AUTUMN,
	CRAFT_SEASON_WINTER
} CraftSeason;

/**
 * CraftWeather:
 * @kind: what falls
 * @intensity: how hard, 0..1
 * @season: the season
 * @temperature: 0 (frozen) .. 1 (scorching): the biome's, shifted by the
 *   season
 * @sunlight: what reaches a solar panel through the clouds and the
 *   season's low sun, 0..1 of the clear summer sun
 * @wind: what the season and the weather make of the breeze, a factor
 *   (1: as usual)
 * @growth: how fast crops grow, a factor (1: as usual)
 *
 * The weather and season at a place and time.
 */
typedef struct
{
	CraftWeatherKind kind;
	gdouble          intensity;
	CraftSeason      season;
	gdouble          temperature;
	gdouble          sunlight;
	gdouble          wind;
	gdouble          growth;
} CraftWeather;

CraftSeason
craft_season_of(
	guint64 time,
	guint   season_days
);

const gchar *
craft_season_to_string(
	CraftSeason season
);

const gchar *
craft_weather_kind_to_string(
	CraftWeatherKind kind
);

gboolean
craft_weather_kind_from_string(
	const gchar      *text,
	CraftWeatherKind *out
);

gdouble
craft_weather_biome_temperature(
	const gchar *biome,
	gboolean    *out_dry
);

void
craft_weather_at(
	guint32       seed,
	gint          x,
	gint          z,
	guint64       time,
	guint         season_days,
	const gchar  *biome,
	CraftWeather *out
);

void
craft_weather_apply(
	CraftWeather     *self,
	CraftWeatherKind  kind
);

void
craft_weather_mars_at(
	guint32       seed,
	gint          x,
	gint          z,
	guint64       time,
	CraftWeather *out
);

void
craft_weather_mars_storm(
	CraftWeather *self,
	gdouble       intensity
);

G_END_DECLS

#endif /* CRAFT_WEATHER_H */
