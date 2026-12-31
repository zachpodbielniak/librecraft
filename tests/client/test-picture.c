/* test-picture.c - client.graphics.quality and wet streets, by their pixels
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The whole client runs in a subprocess for each picture (a window per
 * process, on a private X server): one yard on a flat world, with a roof
 * over a part of it and a lamp, at a fixed time and a fixed view.  Checked:
 *
 *   /picture/looks      data/looks holds what it should, and the parameters
 *                       in it arrive (no window)
 *   /picture/off        off is the plain picture to the pixel: the same as on
 *                       a card without float targets, and as after a switch
 *                       from high while playing
 *   /picture/levels     each level at noon and midnight stays within bounds
 *                       of off; a lamp and its surroundings get brighter
 *   /picture/hud        the hotbar is drawn over the picture, unchanged
 *   /picture/resize     the window changes its size while playing
 *   /picture/wet        a wet yard is darker, the part under the roof is not
 *   /picture/weather    rain wets the ground and snow does not; no other
 *                       world has this one's rain on its ground
 *   /picture/budget     what a frame costs at each level
 *
 * Rendering is software OpenGL there, so nothing is compared with stored
 * pictures, only with others of the same run.
 */

#include <librecraft.h>
#include <librecraft-client.h>
#include <raylib.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>

#include "client/craft-client-private.h"

#define FRAMES (90)

/* what a scene is made of; handed to the subprocess in its environment */
typedef struct
{
	const gchar *name;       /* of the picture */
	const gchar *quality;
	const gchar *time;       /* ticks */
	const gchar *wet;        /* "wetness,puddles" or NULL */
	const gchar *event;      /* what happens on the way: "off" (the setting), "resize", or NULL */
	gboolean     no_float;   /* pretend a card without float targets */
	const gchar *pitch;
	const gchar *weather;    /* NULL: clear */
} Scene;

/* ── the subprocess ────────────────────────────────────────────────────── */

static guint64 frames_seen;
static gint64 first_frame;
static gint64 last_frame;

static gboolean weather_seen;

/*
 * check_weather:
 *
 * What the weather of the scene did to the ground so far, and what the same
 * rain does elsewhere: a step onto the Moon, Mars and into the Deep finds dry
 * ground and keeps it, and back home it starts dry again.
 */
static void
check_weather(
	CraftClient *client
){
	static const gdouble elsewhere[][3] = {
		{ CRAFT_MOON_ORIGIN_X + 0.5, 70.0, 0.5 }, { 0.5, 70.0, CRAFT_MARS_ORIGIN_Z + 0.5 }, { CRAFT_DEEP_ORIGIN_X + 0.5, 70.0, 0.5 }
	};
	const gdouble home[3] = { 0.5, 67.6, 6.5 };
	const gchar *weather = g_getenv("CRAFT_PICTURE_WEATHER");
	gfloat wet = 0.0f;
	gfloat puddles = 0.0f;
	guint i;

	if (g_strcmp0(weather, "clear") == 0)
		return;
	g_assert_nonnull(client->wet);
	lrg_voxel_wetness_get_state(client->wet, &wet, &puddles, NULL);
	g_test_message("%s: ground %.3f, puddles %.3f", weather, wet, puddles);
	if (g_strcmp0(weather, "rain") != 0)
	{
		/* (a shower of the world's own, before the scene had its say, leaves a
		 * trace on a busy machine; a minute of snow taken for rain would be 1) */
		g_assert_cmpfloat(wet, <, 0.08f);
		g_assert_cmpfloat(puddles, <, 0.03f);
		return;
	}
	g_assert_cmpfloat(wet, >, 0.0f);
	for (i = 0; i < G_N_ELEMENTS(elsewhere); i++)
	{
		craft_client_wet_frame(client, elsewhere[i], 1.0f, 0.25f);
		craft_client_wet_frame(client, elsewhere[i], 1.0f, 0.25f);
		lrg_voxel_wetness_get_state(client->wet, &wet, &puddles, NULL);
		g_assert_cmpfloat(wet + puddles, ==, 0.0f);
	}
	craft_client_wet_frame(client, home, 1.0f, 0.25f);
	lrg_voxel_wetness_get_state(client->wet, &wet, NULL, NULL);
	g_assert_cmpfloat(wet, >, 0.0f);
	g_assert_cmpfloat(wet, <, 0.05f);
}

/* every frame draws the HUD: count them once the yard is up */
static void
on_hud(
	CraftClient *client,
	gint         width,
	gint         height,
	gint         scale,
	gpointer     data
){
	(void)width;
	(void)height;
	(void)scale;
	(void)data;
	if (client->frames_playing < FRAMES / 3)
		return;
	last_frame = g_get_monotonic_time();
	if (client->shot_path != NULL && client->pending_commands->len == 0 && !weather_seen)
	{
		/* the rain may be a moment on its way, on a machine with much to do */
		if (g_strcmp0(g_getenv("CRAFT_PICTURE_WEATHER"), "rain") == 0 && client->wet != NULL)
		{
			gfloat wet = 0.0f;

			lrg_voxel_wetness_get_state(client->wet, &wet, NULL, NULL);
			if (wet <= 0.0f)
				return;
		}
		weather_seen = TRUE;
		check_weather(client);
	}
	if (frames_seen++ == 0)
		first_frame = last_frame;
}

/* on the client's own thread: it runs the main context between frames */
static gboolean
on_event(
	gpointer data
){
	CraftClient *client = data;
	const gchar *event = g_getenv("CRAFT_PICTURE_EVENT");

	if (client->frames_playing < 20)
		return G_SOURCE_CONTINUE;
	if (g_strcmp0(event, "off") == 0)
	{
		craft_config_set_string(client->config, "client.graphics.quality", "off", NULL);
		craft_client_apply_settings(client);
	}
	else if (g_strcmp0(event, "resize") == 0)
		SetWindowSize(700, 420);
	return G_SOURCE_REMOVE;
}

static void
scene(void)
{
	static const gchar *const yard[] = {
		"/gamemode creative", "/difficulty peaceful", "/tp 0.5 66 6.5",
		"/fill -14 64 -14 14 64 10 concrete",
		/* a roof on two walls to the left */
		"/fill -9 69 -8 -3 69 0 stone", "/fill -9 65 -8 -9 68 0 stone",
		/* a lamp to the right, before a wall */
		"/fill 3 65 -7 9 69 -7 bricks", "/fill 6 66 -5 6 66 -5 lamp", NULL
	};
	/* (0.93.3) and a torch on the ground in front, for the shine it must not lay there */
	const gchar *torch = g_getenv("CRAFT_PICTURE_TORCH");
	const gchar *dir = g_getenv("CRAFT_PICTURE_DIR");
	const gchar *wet = g_getenv("CRAFT_PICTURE_WET");
	g_autofree gchar *path = NULL;
	g_autofree gchar *saves = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *time = NULL;
	g_autofree gchar *cost = NULL;
	g_autofree gchar *weather = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftConfig) config = NULL;
	g_autoptr(CraftClient) client = NULL;
	guint i;

	/* only inside its subprocess: the parent runs it there */
	if (!g_test_subprocess())
	{
		g_test_skip("rendered by its checks in a subprocess");
		return;
	}
	path = g_strdup_printf("%s/%s.yaml", dir, g_getenv("CRAFT_PICTURE_NAME"));
	out = g_strdup_printf("%s/%s.png", dir, g_getenv("CRAFT_PICTURE_NAME"));
	file = g_strdup_printf("%s/%s.ms", dir, g_getenv("CRAFT_PICTURE_NAME"));
	saves = g_build_filename(dir, "saves", NULL);
	yaml = g_strdup_printf("client:\n"
	                       "  integrated_server: { saves_directory: '%s' }\n"
	                       "  display: { width: 960, height: 540, vsync: false, fps_limit: 1000 }\n"
	                       "  graphics: { quality: %s, view_distance: 3, vertical_view_distance: 2, shadows: false }\n"
	                       "server:\n"
	                       "  world: { generator: flat, seed: 7, daylight_cycle: false }\n"
	                       /* (nor does a pig walk into one picture and not the other) */
	                       "  gameplay: { spawn_animals: false, spawn_monsters: false }\n"
	                       /* (nor is it raining before the scene has its say; off, /weather
	                        * does nothing either) */
	                       "  weather: { enabled: %s }\n",
	                       saves, g_getenv("CRAFT_PICTURE_QUALITY"),
	                       g_strcmp0(g_getenv("CRAFT_PICTURE_WEATHER"), "clear") != 0 ? "true" : "false");
	g_assert_true(g_file_set_contents(path, yaml, -1, &error));
	g_assert_no_error(error);
	config = craft_config_load(CRAFT_CONFIG_ROLE_CLIENT, path, &error);
	g_assert_no_error(error);
	client = craft_client_new(config);
	craft_client_set_audio_enabled(client, FALSE);
	for (i = 0; yard[i] != NULL; i++)
		craft_client_queue_command(client, yard[i]);
	if (torch != NULL)
		craft_client_queue_command(client, torch);
	/* the weather last: a time that jumps ends what was said before */
	time = g_strdup_printf("/time set %s", g_getenv("CRAFT_PICTURE_TIME"));
	craft_client_queue_command(client, time);
	weather = g_strdup_printf("/weather %s 86400", g_getenv("CRAFT_PICTURE_WEATHER"));
	craft_client_queue_command(client, weather);
	/* the server says once a second what falls and what time it is, and the
	 * light follows: without this some pictures are of the hour before */
	craft_client_queue_command(client, g_strcmp0(g_getenv("CRAFT_PICTURE_WEATHER"), "rain") == 0 ? "/sleep 8" : "/sleep 3");
	craft_client_set_view(client, 0.0, g_ascii_strtod(g_getenv("CRAFT_PICTURE_PITCH"), NULL));
	craft_client_set_screenshot(client, out, FRAMES);
	if (wet != NULL)
	{
		g_auto(GStrv) parts = g_strsplit(wet, ",", 2);

		craft_client_set_wetness(client, g_ascii_strtod(parts[0], NULL), g_ascii_strtod(parts[1], NULL));
	}
	g_signal_connect(client, "draw-hud", G_CALLBACK(on_hud), NULL);
	if (g_getenv("CRAFT_PICTURE_EVENT") != NULL)
		g_timeout_add(50, on_event, client);
	g_assert_true(craft_client_start_singleplayer(client, g_getenv("CRAFT_PICTURE_NAME"), &error));
	g_assert_no_error(error);
	g_assert_cmpint(craft_client_run(client), ==, 0);
	g_assert_cmpuint(frames_seen, >, 10);
	g_assert_true(weather_seen);
	cost = g_strdup_printf("%.3f", (gdouble)(last_frame - first_frame) / 1000.0 / (gdouble)(frames_seen - 1));
	g_assert_true(g_file_set_contents(file, cost, -1, &error));
	g_assert_no_error(error);
}

/* ── the checks' side ──────────────────────────────────────────────────── */

static void
put_env(
	const gchar *key,
	const gchar *value
){
	if (value != NULL)
		g_setenv(key, value, TRUE);
	else
		g_unsetenv(key);
}

/* renders @s once and loads the picture; a scene asked for again is not
 * rendered again */
static Image
render(
	const Scene *s
){
	g_autofree gchar *path = g_strdup_printf("%s/%s.png", g_getenv("CRAFT_PICTURE_DIR"), s->name);
	Image img;

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
	{
		guint i;

		put_env("CRAFT_PICTURE_NAME", s->name);
		put_env("CRAFT_PICTURE_QUALITY", s->quality);
		put_env("CRAFT_PICTURE_TIME", s->time);
		put_env("CRAFT_PICTURE_WET", s->wet);
		put_env("CRAFT_PICTURE_EVENT", s->event);
		put_env("CRAFT_PICTURE_PITCH", s->pitch != NULL ? s->pitch : "-24");
		put_env("CRAFT_PICTURE_WEATHER", s->weather != NULL ? s->weather : "clear");
		put_env("LIBRECRAFT_NO_FLOAT_TARGETS", s->no_float ? "1" : NULL);
		/* the private X server may still be starting (as in test-client.c) */
		for (i = 0; i < 2; i++)
		{
			g_test_trap_subprocess("/picture/scene", 600 * G_USEC_PER_SEC,
			                       i == 0 ? G_TEST_SUBPROCESS_DEFAULT : G_TEST_SUBPROCESS_INHERIT_STDERR);
			if (g_test_trap_has_passed())
				break;
			g_test_message("%s failed", s->name);
			g_usleep(2 * G_USEC_PER_SEC);
		}
		g_test_trap_assert_passed();
	}
	img = LoadImage(path);
	g_assert_nonnull(img.data);
	ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
	g_test_message("%s", path);
	return img;
}

/* the mean brightness of a rectangle, fractions of the picture */
static gdouble
mean(
	Image  img,
	gfloat x0,
	gfloat y0,
	gfloat x1,
	gfloat y1
){
	const guint8 *px = img.data;
	gdouble sum = 0.0;
	gdouble n = 0.0;
	gint x;
	gint y;

	for (y = (gint)(y0 * img.height); y < (gint)(y1 * img.height); y++)
		for (x = (gint)(x0 * img.width); x < (gint)(x1 * img.width); x++)
		{
			const guint8 *c = px + ((gsize)y * img.width + x) * 4;

			sum += 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2];
			n += 1.0;
		}
	return sum / MAX(n, 1.0);
}

/* pixels that differ, without the bottom left (chat lines fade by the clock)
 * and the top right (what to do next) */
static guint
differing(
	Image a,
	Image b
){
	const guint8 *pa = a.data;
	const guint8 *pb = b.data;
	guint n = 0;
	gint x;
	gint y;

	g_assert_cmpint(a.width, ==, b.width);
	g_assert_cmpint(a.height, ==, b.height);
	/* from below the horizon: there the farthest chunks may have arrived in
	 * one picture and not yet in the other */
	for (y = a.height / 4; y < a.height; y++)
		for (x = a.width / 2; x < a.width; x++)
		{
			gsize i = ((gsize)y * a.width + x) * 4;

			n += (memcmp(pa + i, pb + i, 3) != 0) ? 1 : 0;
		}
	return n;
}

static void
test_looks(void)
{
	static const gchar *const names[] = { "low", "medium", "high" };
	gfloat before = 0.0f;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		g_autofree gchar *file = g_strdup_printf("%s.rpost", names[i]);
		g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "looks", file, NULL);
		g_autoptr(GError) error = NULL;
		g_autoptr(LrgPostStack) stack = lrg_post_stack_new_from_file(path, &error);
		g_autoptr(LrgPostProcessor) post = lrg_post_processor_new(8, 8);
		LrgPostEffect *exposure;
		LrgPostEffect *bloom;
		LrgPostEffect *tone;
		gfloat most;
		gfloat least;

		g_assert_no_error(error);
		g_assert_true(lrg_post_stack_build(stack, post, &error));
		g_assert_no_error(error);
		exposure = lrg_post_processor_get_effect(post, "auto-exposure");
		bloom = lrg_post_processor_get_effect(post, "bloom");
		tone = lrg_post_processor_get_effect(post, "tonemap");
		g_assert_true(LRG_IS_AUTO_EXPOSURE(exposure) && LRG_IS_BLOOM(bloom) && LRG_IS_TONEMAP(tone));
		/* values of ours, not the engine's: a parameter in the wrong place
		 * of the file is kept and does nothing */
		g_assert_cmpint(lrg_tonemap_get_operator(LRG_TONEMAP(tone)), ==, LRG_TONEMAP_OPERATOR_FILMIC);
		/* snow in the sun reaches 1.15 at most and must not glow */
		g_assert_cmpfloat(lrg_bloom_get_threshold(LRG_BLOOM(bloom)), >, 1.1f);
		/* night stays night */
		g_object_get(exposure, "max-exposure", &most, "min-exposure", &least, NULL);
		g_assert_cmpfloat(most, <=, 0.3f);
		g_assert_cmpfloat(least, >=, -0.5f);
		/* each level glows more than the one before */
		g_assert_cmpfloat(lrg_bloom_get_intensity(LRG_BLOOM(bloom)), >, before);
		before = lrg_bloom_get_intensity(LRG_BLOOM(bloom));
	}
}

/* the next render() of @s draws it anew */
static void
forget(
	const Scene *s
){
	g_autofree gchar *path = g_strdup_printf("%s/%s.png", g_getenv("CRAFT_PICTURE_DIR"), s->name);

	g_assert_cmpint(g_unlink(path), ==, 0);
}

/* whether @scene looks as @plain does, to the pixel.  Each picture is a run of
 * its own of a world that lives: on a busy machine something small had moved
 * (21 pixels, once in many runs, 0.101; 158 in another, 0.109).  What a level
 * of quality changes is there every time, so they get a second go and no more:
 * both of them, drawn anew, for either may have been the odd one.  (Until 0.109
 * the second go read the first one's file again.) */
static void
assert_same(
	const Scene *plain,
	const Scene *scene
){
	guint n = 1;
	guint i;

	for (i = 0; i < 2 && n != 0; i++)
	{
		Image off;
		Image img;

		if (i > 0)
		{
			forget(plain);
			forget(scene);
		}
		off = render(plain);
		img = render(scene);
		n = differing(off, img);
		UnloadImage(img);
		UnloadImage(off);
		if (n != 0)
			g_test_message("%u pixels differ", n);
	}
	g_assert_cmpuint(n, ==, 0);
}

static void
test_off(void)
{
	static const Scene plain = { "off-steep", "off", "6000", NULL, NULL, FALSE, "-40", NULL };
	static const Scene poor = { "no-float", "medium", "6000", NULL, NULL, TRUE, "-40", NULL };
	static const Scene turned = { "turned-off", "high", "6000", NULL, "off", FALSE, "-40", NULL };
	static const Scene high = { "high-steep", "high", "6000", NULL, NULL, FALSE, "-40", NULL };
	Image off;
	Image img;

	assert_same(&plain, &poor);
	/* the marks of what shines are in the meshes by then, and mean nothing */
	assert_same(&plain, &turned);
	/* (and the comparison does see a picture that is another) */
	off = render(&plain);
	img = render(&high);
	g_assert_cmpuint(differing(off, img), >, 10000);
	UnloadImage(img);
	UnloadImage(off);
}

static void
test_levels(void)
{
	static const Scene noon[] = {
		{ "noon-off", "off", "6000", NULL, NULL, FALSE, NULL, NULL },
		{ "noon-low", "low", "6000", NULL, NULL, FALSE, NULL, NULL },
		{ "noon-medium", "medium", "6000", NULL, NULL, FALSE, NULL, NULL },
		{ "noon-high", "high", "6000", NULL, NULL, FALSE, NULL, NULL },
	};
	static const Scene night[] = {
		{ "night-off", "off", "18000", NULL, NULL, FALSE, NULL, NULL },
		{ "night-low", "low", "18000", NULL, NULL, FALSE, NULL, NULL },
		{ "night-medium", "medium", "18000", NULL, NULL, FALSE, NULL, NULL },
		{ "night-high", "high", "18000", NULL, NULL, FALSE, NULL, NULL },
	};
	gdouble day_off = 0.0;
	gdouble dark_off = 0.0;
	gdouble halo_off = 0.0;
	gdouble lamp_off = 0.0;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(noon); i++)
	{
		Image day = render(&noon[i]);
		Image dark = render(&night[i]);
		gdouble d = mean(day, 0.0f, 0.0f, 1.0f, 1.0f);
		gdouble n = mean(dark, 0.0f, 0.0f, 1.0f, 1.0f);
		/* the lamp, and the wall round it against the wall further off */
		gdouble lamp = mean(dark, 0.706f, 0.215f, 0.729f, 0.252f);
		gdouble halo = mean(dark, 0.735f, 0.200f, 0.748f, 0.260f) - mean(dark, 0.770f, 0.200f, 0.783f, 0.260f);

		g_test_message("%s: noon %.1f, midnight %.1f, lamp %.1f, halo %.1f", noon[i].quality, d, n, lamp, halo);
		if (i == 0)
		{
			day_off = d;
			dark_off = n;
			halo_off = halo;
			lamp_off = lamp;
		}
		else
		{
			/* noon neither washes out nor goes dull, night stays dark */
			g_assert_cmpfloat(d, >, day_off * 0.88);
			g_assert_cmpfloat(d, <, day_off * 1.12);
			g_assert_cmpfloat(d, <, 200.0);
			g_assert_cmpfloat(n, >, dark_off * 0.88);
			g_assert_cmpfloat(n, <, dark_off * 1.25);
			g_assert_cmpfloat(n, <, 90.0);
			/* the lamp shines, and lights what is beside it */
			g_assert_cmpfloat(lamp, >, lamp_off + 15.0);
			g_assert_cmpfloat(halo, >, halo_off + 1.0);
		}
		UnloadImage(day);
		UnloadImage(dark);
	}
}

static void
test_hud(void)
{
	static const Scene off = { "noon-off", "off", "6000", NULL, NULL, FALSE, NULL, NULL };
	static const Scene high = { "noon-high", "high", "6000", NULL, NULL, FALSE, NULL, NULL };
	Image a = render(&off);
	Image b = render(&high);
	guint frame_a = 0;
	guint frame_b = 0;
	gint x;
	gint y;

	/* the frame of the slot in hand is drawn opaque in one colour: it is
	 * that very colour in both, for as many pixels */
	for (y = a.height * 9 / 10; y < a.height; y++)
		for (x = a.width / 4; x < a.width * 3 / 4; x++)
		{
			Color p = GetImageColor(a, x, y);
			Color q = GetImageColor(b, x, y);

			frame_a += (p.r == 245 && p.g == 245 && p.b == 245) ? 1 : 0;
			frame_b += (q.r == 245 && q.g == 245 && q.b == 245) ? 1 : 0;
		}
	g_test_message("the frame of the slot in hand: %u and %u pixels", frame_a, frame_b);
	g_assert_cmpuint(frame_a, >, 20);
	g_assert_cmpuint(frame_a, ==, frame_b);
	UnloadImage(a);
	UnloadImage(b);
}

static void
test_resize(void)
{
	static const Scene still = { "noon-high", "high", "6000", NULL, NULL, FALSE, NULL, NULL };
	static const Scene sized = { "resized", "high", "6000", NULL, "resize", FALSE, NULL, NULL };
	Image a = render(&still);
	Image b = render(&sized);

	g_test_message("%d x %d, then %d x %d", a.width, a.height, b.width, b.height);
	if (a.width == b.width)
		g_test_skip("this display does not let the window change its size");
	else
	{
		g_assert_cmpint(b.width, <, a.width);
		/* the world fills the new window: sky above, ground below, as bright */
		g_assert_cmpfloat_with_epsilon(mean(b, 0.0f, 0.0f, 1.0f, 0.1f), mean(a, 0.0f, 0.0f, 1.0f, 0.1f), 25.0);
		g_assert_cmpfloat_with_epsilon(mean(b, 0.55f, 0.6f, 1.0f, 0.85f), mean(a, 0.55f, 0.6f, 1.0f, 0.85f), 25.0);
	}
	UnloadImage(a);
	UnloadImage(b);
}

static void
test_wet(void)
{
	static const Scene dry = { "noon-medium", "medium", "6000", NULL, NULL, FALSE, NULL, NULL };
	static const Scene wet = { "wet-medium", "medium", "6000", "1,0", NULL, FALSE, NULL, NULL };
	static const Scene pools = { "pools-high", "high", "6000", "1,1", NULL, FALSE, NULL, NULL };
	static const Scene dry_off = { "noon-off", "off", "6000", NULL, NULL, FALSE, NULL, NULL };
	static const Scene wet_off = { "wet-off", "off", "6000", "1,1", NULL, FALSE, NULL, NULL };
	Image a = render(&dry);
	Image b = render(&wet);
	Image c = render(&pools);
	gdouble open_dry = mean(a, 0.55f, 0.70f, 0.95f, 0.85f);
	gdouble open_wet = mean(b, 0.55f, 0.70f, 0.95f, 0.85f);
	gdouble roof_dry = mean(a, 0.24f, 0.365f, 0.315f, 0.395f);
	gdouble roof_wet = mean(b, 0.24f, 0.365f, 0.315f, 0.395f);

	g_test_message("in the open %.1f dry, %.1f wet; under the roof %.1f and %.1f", open_dry, open_wet, roof_dry, roof_wet);
	g_assert_cmpfloat(open_wet, <, open_dry * 0.85);
	/* (the exposure may follow the darker picture a little) */
	g_assert_cmpfloat_with_epsilon(roof_wet, roof_dry, roof_dry * 0.06);
	g_assert_cmpuint(differing(b, c), >, 5000);
	UnloadImage(a);
	UnloadImage(b);
	UnloadImage(c);
	/* off knows no rain on the ground */
	a = render(&dry_off);
	b = render(&wet_off);
	g_assert_cmpuint(differing(a, b), ==, 0);
	UnloadImage(a);
	UnloadImage(b);
}

/* (0.93.3) dry ground is no mirror: under a torch it is lit about as much
 * towards the viewer, where a shine would lie, as to the side of it */
static void
test_dry(void)
{
	static const Scene still = { "dry-torch", "medium", "6000", NULL, NULL, FALSE, NULL, NULL };
	Image a;
	gdouble toward;
	gdouble beside;

	g_setenv("CRAFT_PICTURE_TORCH", "/fill 0 65 1 0 65 1 torch", TRUE);
	a = render(&still);
	g_unsetenv("CRAFT_PICTURE_TORCH");
	toward = mean(a, 0.487f, 0.46f, 0.513f, 0.53f);
	beside = 0.5 * (mean(a, 0.42f, 0.46f, 0.446f, 0.53f) + mean(a, 0.554f, 0.46f, 0.58f, 0.53f));
	g_test_message("ground before the torch %.1f, beside it %.1f", toward, beside);
	g_assert_cmpfloat(toward, <, beside * 1.18);
	UnloadImage(a);
}

static void
test_weather(void)
{
	/* the scene checks itself (check_weather()) */
	static const Scene rain = { "weather-rain", "medium", "6000", NULL, NULL, FALSE, NULL, "rain" };
	static const Scene snow = { "weather-snow", "medium", "6000", NULL, NULL, FALSE, NULL, "snow" };

	UnloadImage(render(&rain));
	UnloadImage(render(&snow));
}

static void
test_budget(void)
{
	static const Scene scenes[] = {
		{ "noon-off", "off", "6000", NULL, NULL, FALSE, NULL, NULL },
		{ "noon-low", "low", "6000", NULL, NULL, FALSE, NULL, NULL },
		{ "noon-medium", "medium", "6000", NULL, NULL, FALSE, NULL, NULL },
		{ "noon-high", "high", "6000", NULL, NULL, FALSE, NULL, NULL },
		{ "pools-high", "high", "6000", "1,1", NULL, FALSE, NULL, NULL },
	};
	gdouble off = 0.0;
	guint i;

	/* software OpenGL, on a machine that runs other tests: what matters is
	 * that no level costs a multiple nobody expects */
	for (i = 0; i < G_N_ELEMENTS(scenes); i++)
	{
		g_autofree gchar *path = g_strdup_printf("%s/%s.ms", g_getenv("CRAFT_PICTURE_DIR"), scenes[i].name);
		g_autofree gchar *text = NULL;
		gdouble ms;

		UnloadImage(render(&scenes[i]));
		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		ms = g_ascii_strtod(text, NULL);
		g_test_message("%s: %.1f ms a frame (software OpenGL)", scenes[i].name, ms);
		if (i == 0)
			off = ms;
		else
			g_assert_cmpfloat(ms, <, off * 8.0 + 50.0);
	}
}

/* remove_tree: a directory and everything under it */
static void
remove_tree(
	const gchar *path
){
	g_autoptr(GDir) d = g_dir_open(path, 0, NULL);
	const gchar *name;

	while (d != NULL && (name = g_dir_read_name(d)) != NULL)
	{
		g_autofree gchar *child = g_build_filename(path, name, NULL);

		if (g_file_test(child, G_FILE_TEST_IS_DIR) && !g_file_test(child, G_FILE_TEST_IS_SYMLINK))
			remove_tree(child);
		else
			g_remove(child);
	}
	g_rmdir(path);
}

/* (0.93) auto is low on Valve's own machines and medium anywhere else; what
 * is chosen stays what it is */
static void
test_preset(void)
{
	g_assert_cmpstr(craft_client_picture_preset("auto", LRG_CONTROLLER_FAMILY_STEAM_DECK), ==, "low");
	g_assert_cmpstr(craft_client_picture_preset("auto", LRG_CONTROLLER_FAMILY_STEAM_FRAME), ==, "low");
	g_assert_cmpstr(craft_client_picture_preset("auto", LRG_CONTROLLER_FAMILY_UNKNOWN), ==, "medium");
	g_assert_cmpstr(craft_client_picture_preset("high", LRG_CONTROLLER_FAMILY_STEAM_DECK), ==, "high");
	g_assert_cmpstr(craft_client_picture_preset("off", LRG_CONTROLLER_FAMILY_UNKNOWN), ==, "off");
}

int
main(
	int    argc,
	char **argv
){
	g_autofree gchar *dir = NULL;
	g_autoptr(GError) error = NULL;
	gint ret;

	g_test_init(&argc, &argv, NULL);
	SetTraceLogLevel(LOG_WARNING);
	if (g_getenv("CRAFT_PICTURE_DIR") == NULL)
	{
		dir = g_dir_make_tmp("craft-picture-XXXXXX", &error);
		g_assert_no_error(error);
		g_setenv("CRAFT_PICTURE_DIR", dir, TRUE);
	}
	g_test_add_func("/picture/preset", test_preset);
	g_test_add_func("/picture/scene", scene);
	g_test_add_func("/picture/looks", test_looks);
	g_test_add_func("/picture/off", test_off);
	g_test_add_func("/picture/levels", test_levels);
	g_test_add_func("/picture/hud", test_hud);
	g_test_add_func("/picture/resize", test_resize);
	g_test_add_func("/picture/wet", test_wet);
	g_test_add_func("/picture/dry", test_dry);
	g_test_add_func("/picture/weather", test_weather);
	g_test_add_func("/picture/budget", test_budget);
	ret = g_test_run();
	/* CRAFT_TEST_KEEP_SCENES=1 keeps the pictures to look at */
	if (dir != NULL && g_getenv("CRAFT_TEST_KEEP_SCENES") == NULL)
		remove_tree(dir);
	return ret;
}
