/* craft-client-palette.c - the look of the world: sky, light and texture grade
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * client.graphics.palette picks one of two looks:
 *
 *   vivid      (the default, 0.32) bright and cool: a saturated azure noon
 *              sky over pale cyan horizons, lavender and periwinkle dawns
 *              and dusks instead of orange ones, blue-lit nights you can
 *              see in; a brighter, cooler ambient so faces out of the sun
 *              read clearly; a cool white sun; softer corner shading and
 *              a brighter floor of light in caves; the block and item art
 *              lifted, more saturated and white-balanced a little cool;
 *              the Deep under an indigo haze in a cool light.
 *   classic    the look before 0.32: libregnum's built-in day cycle
 *              (orange dawns and dusks), the darker ambient, full corner
 *              shading, the art as painted, the Deep's red haze.
 *
 * The sky and light follow a change at once; the textures and the mesh
 * shading are applied when the window opens (the setting restarts).
 *
 * Everything here runs on the client's main thread.
 */

#include "craft-client-private.h"

#include <math.h>

/* the grade's version: part of the cached file's name, so a change to the
 * grade below never shows an old file */
#define GRADE_VERSION (2)

/* ── the palettes ──────────────────────────────────────────────────── */

typedef struct
{
	gfloat  hours;
	guint32 zenith;    /* 0xRRGGBBAA */
	guint32 horizon;
	guint32 sun;       /* alpha 0 hides the sun */
} SkyKey;

/* libregnum's built-in cycle, restored for classic */
static const SkyKey classic_sky[] = {
	{ 0.0f,  0x050A1EFFu, 0x141E37FFu, 0xFFFFFF00u },
	{ 6.0f,  0x46649BFFu, 0xF0965AFFu, 0xFFB46EFFu },
	{ 12.0f, 0x3C78DCFFu, 0xAACDF0FFu, 0xFFFAE6FFu },
	{ 18.0f, 0x3C4B87FFu, 0xE6825AFFu, 0xFF9650FFu },
};

/*
 * vivid: the cool cycle.  Nights are a deep but visible blue; the sun
 * comes up into periwinkle and lavender (a pale gold sun, never orange),
 * the day is a saturated azure over a pale cyan horizon, and it sets into
 * lavender and violet.
 */
static const SkyKey vivid_sky[] = {
	{ 0.0f,  0x0E1C44FFu, 0x22407AFFu, 0xFFFFFF00u },
	{ 4.5f,  0x1A2E66FFu, 0x4A5E9EFFu, 0xFFFFFF00u },
	{ 6.0f,  0x4C7AD0FFu, 0xC4C6F2FFu, 0xFFF0DCFFu },
	{ 8.5f,  0x3C8AEEFFu, 0xB2DEFFFFu, 0xFFFAF0FFu },
	{ 12.0f, 0x2E86F6FFu, 0xBCE8FFFFu, 0xFFFFF6FFu },
	{ 15.5f, 0x3C8AEEFFu, 0xB2DEFFFFu, 0xFFFAF0FFu },
	{ 18.0f, 0x3C5CBCFFu, 0xC4ACEAFFu, 0xFFE8DCFFu },
	{ 19.5f, 0x22337AFFu, 0x5A5AAEFFu, 0xFFFFFF00u },
};

static GrlColor
rgba(
	guint32 v
){
	GrlColor c;

	c.r = (guint8)((v >> 24) & 0xFF);
	c.g = (guint8)((v >> 16) & 0xFF);
	c.b = (guint8)((v >> 8) & 0xFF);
	c.a = (guint8)(v & 0xFF);
	return c;
}

/**
 * craft_client_palette_update: (skip)
 * @self: a client
 *
 * Reads client.graphics.palette into self->vivid.  Called with the other
 * graphics settings (configure_renderer()); the sky follows from the next
 * frame (craft_client_palette_sky()).
 */
void
craft_client_palette_update(
	CraftClient *self
){
	g_autofree gchar *palette = craft_config_get_string(self->config, "client.graphics.palette");

	self->vivid = (g_strcmp0(palette, "classic") != 0);
}

/**
 * craft_client_palette_sky: (skip)
 * @self: a client with a sky dome
 *
 * Gives the sky dome the palette's day cycle when the palette changed
 * since the last call (keyframes replace libregnum's built-in ones).
 */
void
craft_client_palette_sky(
	CraftClient *self
){
	const SkyKey *keys = self->vivid ? vivid_sky : classic_sky;
	guint n = self->vivid ? G_N_ELEMENTS(vivid_sky) : G_N_ELEMENTS(classic_sky);
	guint i;

	if (self->sky == NULL || self->sky_palette == (self->vivid ? 1 : 0))
		return;
	lrg_sky_dome_clear_keyframes(self->sky);
	for (i = 0; i < n; i++)
	{
		GrlColor z = rgba(keys[i].zenith);
		GrlColor h = rgba(keys[i].horizon);
		GrlColor s = rgba(keys[i].sun);

		lrg_sky_dome_add_keyframe(self->sky, keys[i].hours, &z, &h, &s);
	}
	self->sky_palette = self->vivid ? 1 : 0;
}

/**
 * craft_client_palette_ambient: (skip)
 * @self: a client
 * @zenith: the sky's zenith colour now
 * @horizon: the sky's horizon colour now
 * @day: how far the sun is up, 0 .. 1
 * @out: (out): the ambient light
 *
 * The light a face gets from the sky, whatever the sun does.  classic is
 * the darker blend before 0.32; vivid leans on the pale horizon, so faces
 * out of the sun are bright and a little cool rather than murky, and the
 * night keeps a blue light to see by.
 */
void
craft_client_palette_ambient(
	CraftClient    *self,
	const GrlColor *zenith,
	const GrlColor *horizon,
	gfloat          day,
	GrlColor       *out
){
	if (!self->vivid)
	{
		out->r = (guint8)lrintf(20.0f + day * (0.32f * zenith->r + 0.24f * horizon->r));
		out->g = (guint8)lrintf(24.0f + day * (0.32f * zenith->g + 0.24f * horizon->g));
		out->b = (guint8)lrintf(42.0f + day * (0.32f * zenith->b + 0.24f * horizon->b));
	}
	else
	{
		/* night (day 0): a moonlit blue; day: mostly the horizon's colour */
		gfloat r = 44.0f + 0.30f * horizon->r;
		gfloat g = 56.0f + 0.30f * horizon->g;
		gfloat b = 92.0f + 0.30f * horizon->b;
		gfloat dr = 20.0f + 0.60f * horizon->r + 0.12f * zenith->r;
		gfloat dg = 22.0f + 0.60f * horizon->g + 0.12f * zenith->g;
		gfloat db = 24.0f + 0.60f * horizon->b + 0.12f * zenith->b;

		out->r = (guint8)lrintf(CLAMP(r + (dr - r) * day, 0.0f, 255.0f));
		out->g = (guint8)lrintf(CLAMP(g + (dg - g) * day, 0.0f, 255.0f));
		out->b = (guint8)lrintf(CLAMP(b + (db - b) * day, 0.0f, 255.0f));
	}
	out->a = 255;
}

/**
 * craft_client_palette_deep: (skip)
 * @self: a client
 * @zenith: (out): the haze overhead
 * @horizon: (out): the haze at eye level (also the clear and fog colour)
 * @ambient: (out): the light everywhere
 *
 * The Deep has no sun and no sky: a haze and a light everywhere (lava,
 * vents and embers do the rest).  classic: a smouldering red; vivid: an
 * indigo haze in a cool, bright light.  (0.97) dark enough to be rock in the
 * distance: the fog has its colour.
 */
void
craft_client_palette_deep(
	CraftClient *self,
	GrlColor    *zenith,
	GrlColor    *horizon,
	GrlColor    *ambient
){
	if (!self->vivid)
	{
		*zenith = (GrlColor){ 44, 12, 8, 255 };
		*horizon = (GrlColor){ 82, 26, 13, 255 };
		*ambient = (GrlColor){ 125, 72, 52, 255 };
	}
	else
	{
		*zenith = (GrlColor){ 18, 18, 46, 255 };
		*horizon = (GrlColor){ 36, 35, 80, 255 };
		*ambient = (GrlColor){ 150, 156, 212, 255 };
	}
}

/**
 * craft_client_palette_min_light: (skip)
 * @self: a client
 * @deep: whether the eye is in the Deep
 *
 * Returns: the floor of baked light for the mesher (how dark an unlit
 *   face may get): caves brighter in vivid, the Deep's glow in both
 */
gfloat
craft_client_palette_min_light(
	CraftClient *self,
	gboolean     deep
){
	if (deep)
		return self->vivid ? 0.62f : 0.5f;
	return self->vivid ? 0.16f : 0.08f;
}

/**
 * craft_client_palette_ao_strength: (skip)
 * @self: a client
 *
 * Returns: how dark ambient-occluded corners get: softer in vivid
 */
gfloat
craft_client_palette_ao_strength(
	CraftClient *self
){
	return self->vivid ? 0.6f : 1.0f;
}

/* ── the texture grade ─────────────────────────────────────────────── */

/*
 * grade_pixel:
 *
 * One pixel of art, vivid: more saturated around its own luminance (the
 * art stays recognisable), mid-tones lifted, then white-balanced a little
 * cool.  Fully transparent pixels are left alone (cutouts keep their
 * edges).
 */
static void
grade_pixel(
	guint8 *p
){
	gfloat c[3];
	gfloat l;
	gint k;

	if (p[3] == 0)
		return;
	for (k = 0; k < 3; k++)
		c[k] = (gfloat)p[k] / 255.0f;
	l = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
	for (k = 0; k < 3; k++)
	{
		c[k] = l + (c[k] - l) * 1.25f;
		c[k] = powf(CLAMP(c[k], 0.0f, 1.0f), 0.82f);
	}
	c[0] *= 0.97f;
	c[2] = c[2] * 1.04f + 0.01f;
	for (k = 0; k < 3; k++)
		p[k] = (guint8)lrintf(CLAMP(c[k], 0.0f, 1.0f) * 255.0f);
}

/**
 * craft_client_palette_graded_path: (skip)
 * @self: a client
 * @relative: an image under the data directory (textures/blocks.png)
 *
 * The art the palette draws: the original for classic; for vivid a
 * graded copy written to the user's cache directory
 * (librecraft/palette/), made afresh each start so it always follows the
 * shipped art.  When the copy cannot be made the original is used, with a
 * message.
 *
 * Returns: (transfer full) (nullable): the path, or %NULL when the
 *   original is not there
 */
gchar *
craft_client_palette_graded_path(
	CraftClient *self,
	const gchar *relative
){
	g_autofree gchar *src = g_build_filename(craft_get_data_dir(), relative, NULL);
	g_autofree gchar *base = g_path_get_basename(relative);

	return craft_client_palette_graded_file(self, src, base);
}

/**
 * craft_client_palette_graded_file: (skip)
 * @self: a client
 * @path: an image anywhere, such as a mod's
 * @base: what its graded copy is called in the cache; one name for one image
 *
 * As craft_client_palette_graded_path(), for a file outside the data
 * directory.
 *
 * Returns: (transfer full) (nullable): the path, or %NULL when the
 *   original is not there
 */
gchar *
craft_client_palette_graded_file(
	CraftClient *self,
	const gchar *path,
	const gchar *base
){
	g_autofree gchar *src = g_strdup(path);
	g_autofree gchar *dir = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *dst = NULL;
	Image img;
	guint8 *px;
	gsize i;
	gsize n;

	if (!g_file_test(src, G_FILE_TEST_IS_REGULAR))
		return NULL;
	if (!self->vivid)
		return g_steal_pointer(&src);

	/* 1. read it as 8-bit RGBA */
	img = LoadImage(src);
	if (img.data == NULL)
	{
		g_message("librecraft: %s does not load for the palette; drawing it as painted", src);
		return g_steal_pointer(&src);
	}
	ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);

	/* 2. grade every pixel */
	px = (guint8 *)img.data;
	n = (gsize)img.width * (gsize)img.height;
	for (i = 0; i < n; i++)
		grade_pixel(&px[i * 4]);

	/* 3. write it to the cache: blocks.png -> vivid-1-blocks.png */
	dir = g_build_filename(g_get_user_cache_dir(), "librecraft", "palette", NULL);
	name = g_strdup_printf("vivid-%d-%s", GRADE_VERSION, base);
	dst = g_build_filename(dir, name, NULL);
	if (g_mkdir_with_parents(dir, 0700) != 0 || !ExportImage(img, dst))
	{
		g_message("librecraft: cannot write %s; drawing %s as painted", dst, path);
		UnloadImage(img);
		return g_steal_pointer(&src);
	}
	UnloadImage(img);
	return g_steal_pointer(&dst);
}
