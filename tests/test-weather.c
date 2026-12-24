/* test-weather.c - weather and seasons: the pure model
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * craft_weather_at() is a pure function of the seed, the climate cell, the
 * time and the biome: the same inputs give the same weather on every
 * server and client.  These check that, the seasons' cycle, the biomes'
 * temperatures, a desert staying dry, a mild biome having all kinds of
 * weather in sensible shares, cold turning rain to snow, what each kind
 * does to the sun, the wind and the crops, the intensity's range, and the
 * names round-tripping.
 */

#include <librecraft.h>

#include <math.h>
#include <string.h>

/* test_deterministic:
 * The same inputs give the same weather; a cell is one weather across. */
static void
test_deterministic(
	void
){
	CraftWeather a;
	CraftWeather b;
	guint64 t;
	guint differ = 0;

	for (t = 0; t < 40 * CRAFT_WEATHER_SPELL; t += CRAFT_WEATHER_SPELL / 3)
	{
		craft_weather_at(42, 100, -300, t, 8, "plains", &a);
		craft_weather_at(42, 100, -300, t, 8, "plains", &b);
		g_assert_cmpint(a.kind, ==, b.kind);
		g_assert_cmpint(a.season, ==, b.season);
		g_assert_cmpfloat(a.intensity, ==, b.intensity);
		g_assert_cmpfloat(a.temperature, ==, b.temperature);
		g_assert_cmpfloat(a.sunlight, ==, b.sunlight);
		g_assert_cmpfloat(a.wind, ==, b.wind);
		g_assert_cmpfloat(a.growth, ==, b.growth);
		/* two points of one cell have the same kind */
		craft_weather_at(42, 400, -50, t, 8, "plains", &b);
		g_assert_cmpint(a.kind, ==, b.kind);
		/* the next cell over sometimes differs */
		craft_weather_at(42, 100 + CRAFT_WEATHER_CELL, -300, t, 8, "plains", &b);
		differ += (a.kind != b.kind) ? 1 : 0;
	}
	g_assert_cmpuint(differ, >, 0);
	/* another seed, another sky (somewhere along the way) */
	differ = 0;
	for (t = 0; t < 40 * CRAFT_WEATHER_SPELL; t += CRAFT_WEATHER_SPELL)
	{
		craft_weather_at(42, 0, 0, t, 8, "plains", &a);
		craft_weather_at(43, 0, 0, t, 8, "plains", &b);
		differ += (a.kind != b.kind) ? 1 : 0;
	}
	g_assert_cmpuint(differ, >, 0);
}

/* test_seasons:
 * Four seasons of season_days days, from spring; names. */
static void
test_seasons(
	void
){
	g_assert_cmpint(craft_season_of(0, 8), ==, CRAFT_SEASON_SPRING);
	g_assert_cmpint(craft_season_of(8 * 24000 - 1, 8), ==, CRAFT_SEASON_SPRING);
	g_assert_cmpint(craft_season_of(8 * 24000, 8), ==, CRAFT_SEASON_SUMMER);
	g_assert_cmpint(craft_season_of(16 * 24000, 8), ==, CRAFT_SEASON_AUTUMN);
	g_assert_cmpint(craft_season_of(24 * 24000, 8), ==, CRAFT_SEASON_WINTER);
	g_assert_cmpint(craft_season_of(32 * 24000, 8), ==, CRAFT_SEASON_SPRING);
	g_assert_cmpint(craft_season_of(3 * 24000, 1), ==, CRAFT_SEASON_WINTER);
	/* a season of 0 days counts as one */
	g_assert_cmpint(craft_season_of(1 * 24000, 0), ==, CRAFT_SEASON_SUMMER);
	g_assert_cmpstr(craft_season_to_string(CRAFT_SEASON_AUTUMN), ==, "autumn");
	g_assert_cmpstr(craft_season_to_string((CraftSeason)7), ==, "winter");
}

/* test_biomes:
 * Temperatures by name; deserts are dry. */
static void
test_biomes(
	void
){
	gboolean dry = TRUE;

	g_assert_cmpfloat(craft_weather_biome_temperature("snowy_tundra", &dry), <, 0.3);
	g_assert_false(dry);
	g_assert_cmpfloat(craft_weather_biome_temperature("taiga", NULL), <, 0.5);
	g_assert_cmpfloat(craft_weather_biome_temperature("desert", &dry), >, 0.7);
	g_assert_true(dry);
	g_assert_cmpfloat(craft_weather_biome_temperature("badlands", &dry), >, 0.7);
	g_assert_true(dry);
	g_assert_cmpfloat(craft_weather_biome_temperature("plains", &dry), ==, 0.55);
	g_assert_false(dry);
	/* no biome (a flat world) is mild */
	g_assert_cmpfloat(craft_weather_biome_temperature(NULL, &dry), ==, 0.55);
	g_assert_false(dry);
}

/* count: the kinds over many spells at one place */
static void
count(
	const gchar *biome,
	guint64      start,
	guint        spells,
	guint       *out
){
	guint i;

	memset(out, 0, sizeof(guint) * 6);
	for (i = 0; i < spells; i++)
	{
		CraftWeather w;

		craft_weather_at(7, (gint)(i * 37), (gint)(i * 91), start + (guint64)i * CRAFT_WEATHER_SPELL + 10, 100000, biome, &w);
		out[w.kind]++;
	}
}

/* test_shares:
 * A mild biome has every kind but snow in sensible shares; a desert stays
 * clear; a frozen biome never rains (its rain is snow). */
static void
test_shares(
	void
){
	guint n[6];

	count("plains", 0, 2000, n);
	g_assert_cmpuint(n[CRAFT_WEATHER_CLEAR], >, 800);
	g_assert_cmpuint(n[CRAFT_WEATHER_CLEAR], <, 1300);
	g_assert_cmpuint(n[CRAFT_WEATHER_RAIN], >, 400);
	g_assert_cmpuint(n[CRAFT_WEATHER_STORM], >, 150);
	g_assert_cmpuint(n[CRAFT_WEATHER_SNOW], ==, 0);

	count("desert", 0, 2000, n);
	g_assert_cmpuint(n[CRAFT_WEATHER_CLEAR], >=, 1800);
	g_assert_cmpuint(n[CRAFT_WEATHER_RAIN], ==, 0);

	count("snowy_tundra", 0, 2000, n);
	g_assert_cmpuint(n[CRAFT_WEATHER_RAIN], ==, 0);
	g_assert_cmpuint(n[CRAFT_WEATHER_SNOW], >, 300);
}

/* test_winter:
 * Winter is colder: a cool biome's rain falls as snow, crops nearly stop,
 * the sun is weaker. */
static void
test_winter(
	void
){
	guint64 winter = (guint64)3 * 8 * 24000;
	guint64 t;
	guint snow = 0;
	guint rain = 0;

	for (t = winter; t < winter + 8 * 24000; t += CRAFT_WEATHER_SPELL)
	{
		CraftWeather w;

		craft_weather_at(11, 0, 0, t + 1, 8, "taiga", &w);
		g_assert_cmpint(w.season, ==, CRAFT_SEASON_WINTER);
		g_assert_cmpfloat(w.temperature, <, 0.3);
		g_assert_cmpfloat(w.growth, <, 0.5);
		snow += (w.kind == CRAFT_WEATHER_SNOW) ? 1 : 0;
		rain += (w.kind == CRAFT_WEATHER_RAIN) ? 1 : 0;
	}
	g_assert_cmpuint(rain, ==, 0);
	g_assert_cmpuint(snow, >, 0);
}

/* test_effects:
 * What each kind does, at full strength in spring. */
static void
test_effects(
	void
){
	CraftWeather clear = { CRAFT_WEATHER_CLEAR, 0.0, CRAFT_SEASON_SPRING, 0.55, 0, 0, 0 };
	CraftWeather rain = clear;
	CraftWeather storm = clear;
	CraftWeather snow = clear;
	CraftWeather cold = clear;

	craft_weather_apply(&clear, CRAFT_WEATHER_CLEAR);
	rain.intensity = 1.0;
	craft_weather_apply(&rain, CRAFT_WEATHER_RAIN);
	storm.intensity = 1.0;
	craft_weather_apply(&storm, CRAFT_WEATHER_STORM);
	snow.intensity = 1.0;
	craft_weather_apply(&snow, CRAFT_WEATHER_SNOW);
	cold.intensity = 1.0;
	cold.temperature = 0.1;
	craft_weather_apply(&cold, CRAFT_WEATHER_RAIN);

	g_assert_cmpint(rain.kind, ==, CRAFT_WEATHER_RAIN);
	g_assert_cmpfloat(clear.sunlight, >, rain.sunlight);
	g_assert_cmpfloat(rain.sunlight, >, storm.sunlight);
	g_assert_cmpfloat(storm.wind, >, rain.wind);
	g_assert_cmpfloat(rain.wind, >, clear.wind);
	g_assert_cmpfloat(rain.growth, >, clear.growth);
	g_assert_cmpfloat(snow.sunlight, <, clear.sunlight);
	/* rain in the cold is snow */
	g_assert_cmpint(cold.kind, ==, CRAFT_WEATHER_SNOW);
	/* a light shower dims the sun less than a downpour */
	rain.intensity = 0.3;
	craft_weather_apply(&rain, CRAFT_WEATHER_RAIN);
	storm.sunlight = rain.sunlight;
	rain.intensity = 1.0;
	craft_weather_apply(&rain, CRAFT_WEATHER_RAIN);
	g_assert_cmpfloat(storm.sunlight, >=, rain.sunlight);
}

/* test_intensity:
 * Clear is 0; rain and storms are 0.3 .. 1 over their spell. */
static void
test_intensity(
	void
){
	guint64 t;
	gdouble low = 2.0;
	gdouble high = -1.0;

	for (t = 0; t < 200 * (guint64)CRAFT_WEATHER_SPELL; t += 97)
	{
		CraftWeather w;

		craft_weather_at(5, 0, 0, t, 8, "plains", &w);
		if (w.kind == CRAFT_WEATHER_CLEAR)
			g_assert_cmpfloat(w.intensity, ==, 0.0);
		else
		{
			low = MIN(low, w.intensity);
			high = MAX(high, w.intensity);
		}
		g_assert_cmpfloat(w.sunlight, >=, 0.0);
		g_assert_cmpfloat(w.sunlight, <=, 1.0);
	}
	g_assert_cmpfloat(low, >=, 0.3 - 1e-9);
	g_assert_cmpfloat(low, <, 0.35);
	g_assert_cmpfloat(high, >, 0.95);
	g_assert_cmpfloat(high, <=, 1.0);
}

/* test_names:
 * Kinds round-trip through their names; others are refused. */
static void
test_names(
	void
){
	CraftWeatherKind k;
	guint i;

	for (i = 0; i <= (guint)CRAFT_WEATHER_DUST_STORM; i++)
	{
		g_assert_true(craft_weather_kind_from_string(craft_weather_kind_to_string((CraftWeatherKind)i), &k));
		g_assert_cmpuint(k, ==, i);
	}
	g_assert_false(craft_weather_kind_from_string("hail", &k));
	g_assert_false(craft_weather_kind_from_string(NULL, &k));
}


/* test_extremes (0.65): a cold storm is a blizzard (colder, no growth, a
 * fierce wind); a warm summer now and then has a heat wave (hotter, the sun
 * full, crops slowed); neither comes in a mild spring */
static void
test_extremes(
	void
){
	guint64 winter = (guint64)3 * 8 * 24000;
	guint64 summer = (guint64)1 * 8 * 24000;
	guint64 t;
	guint blizzards = 0;
	guint heat = 0;
	guint n[6];

	for (t = winter; t < winter + 8 * 24000; t += CRAFT_WEATHER_SPELL / 2)
	{
		guint i;

		for (i = 0; i < 40; i++)
		{
			CraftWeather w;

			craft_weather_at(11 + i, (gint)(i * 600), 0, t + 1, 8, "taiga", &w);
			if (w.kind == CRAFT_WEATHER_BLIZZARD)
			{
				blizzards++;
				g_assert_cmpfloat(w.growth, ==, 0.0);
				g_assert_cmpfloat(w.wind, >, 3.0);
				g_assert_cmpfloat(w.temperature, <, 0.1);
			}
		}
	}
	g_assert_cmpuint(blizzards, >, 0);
	for (t = summer; t < summer + 8 * 24000; t += CRAFT_WEATHER_SPELL / 2)
	{
		guint i;

		for (i = 0; i < 40; i++)
		{
			CraftWeather w;

			craft_weather_at(11 + i, (gint)(i * 600), 0, t + 1, 8, "plains", &w);
			g_assert_cmpint(w.kind, !=, CRAFT_WEATHER_BLIZZARD);
			if (w.kind == CRAFT_WEATHER_HEAT_WAVE)
			{
				heat++;
				g_assert_cmpfloat(w.temperature, >, 0.9);
				g_assert_cmpfloat(w.growth, <, 0.5);
			}
		}
	}
	g_assert_cmpuint(heat, >, 0);
	/* spring forever (season_days huge, as count() uses): none */
	count("plains", 0, 2000, n);
	g_assert_cmpuint(n[CRAFT_WEATHER_BLIZZARD], ==, 0);
	g_assert_cmpuint(n[CRAFT_WEATHER_HEAT_WAVE], ==, 0);
}

/* test_mars (0.80): one day in six or so a dust storm, for the whole day in a
 * whole region; it rises and settles, takes nine tenths of the sun, and never
 * comes to the Earth */
static void
test_mars(
	void
){
	CraftWeather w;
	CraftWeather e;
	guint stormy = 0;
	guint day;

	for (day = 0; day < 600; day++)
	{
		guint64 noon = (guint64)day * 24000 + 6000;
		gdouble thick;

		craft_weather_mars_at(77, 100, -300, noon, &w);
		craft_weather_mars_at(77, 1900, -1900, noon, &e);
		g_assert_cmpint(w.kind, ==, e.kind);
		g_assert_true(w.kind == CRAFT_WEATHER_CLEAR || w.kind == CRAFT_WEATHER_DUST_STORM);
		g_assert_cmpfloat(w.temperature, <=, 0.25);
		thick = w.intensity;
		if (w.kind == CRAFT_WEATHER_CLEAR)
		{
			g_assert_cmpfloat_with_epsilon(w.sunlight, 0.45, 1e-9);
			continue;
		}
		stormy++;
		g_assert_cmpfloat(thick, ==, 1.0);
		g_assert_cmpfloat(w.sunlight, <, 0.05);
		craft_weather_mars_at(77, 100, -300, noon - 6000 + 100, &w);
		g_assert_cmpfloat(w.intensity, <, 0.2);
		craft_weather_mars_at(77, 100, -300, noon + 18000 - 100, &w);
		g_assert_cmpfloat(w.intensity, <, 0.2);
		g_assert_cmpfloat(w.temperature, ==, 0.0);
	}
	g_assert_cmpuint(stormy, >, 60);
	g_assert_cmpuint(stormy, <, 150);
	memset(&w, 0, sizeof(w));
	w.temperature = 0.5;
	craft_weather_apply(&w, CRAFT_WEATHER_DUST_STORM);
	g_assert_cmpint(w.kind, ==, CRAFT_WEATHER_CLEAR);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/weather/deterministic", test_deterministic);
	g_test_add_func("/weather/seasons", test_seasons);
	g_test_add_func("/weather/mars", test_mars);
	g_test_add_func("/weather/biomes", test_biomes);
	g_test_add_func("/weather/shares", test_shares);
	g_test_add_func("/weather/winter", test_winter);
	g_test_add_func("/weather/effects", test_effects);
	g_test_add_func("/weather/intensity", test_intensity);
	g_test_add_func("/weather/names", test_names);
	g_test_add_func("/weather/extremes", test_extremes);
	return g_test_run();
}
