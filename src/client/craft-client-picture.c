/* craft-client-picture.c - the picture the world is drawn into: glow, film
 * curve, exposure
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * client.graphics.quality:
 *
 *   off      the world is drawn straight to the window, as it always was, to
 *            the pixel: nothing here runs.
 *   low, medium, high   it is drawn into a float target that holds more than
 *            white, and libregnum's post chain makes the window's picture
 *            of it: a slow automatic exposure, a glow round what is brighter
 *            than white, a film curve.  The chains are data/looks/NAME.rpost;
 *            what is not part of a chain (samples a pixel, how strongly lamps
 *            shine, what puddles mirror) is in the table below.
 *
 * Between craft_client_picture_begin() and _end() everything lands in the
 * target.  The HUD, the menus and the windows are drawn after it, straight to
 * the window: they are neither blurred nor recoloured.
 *
 * What shines has to be brighter than white, or snow at noon would glow like
 * a lamp.  Blocks that emit light do it in the voxel shader
 * (lrg_voxel_renderer_set_glow()); what is drawn without light (screens,
 * signal lamps, the sun) goes between craft_client_glow_begin() and _end().
 *
 * A card that cannot draw into float targets gets the picture of `off` and
 * one message.  Everything here is the main thread's.
 */

#include "craft-client-private.h"

#include <math.h>
#include <raylib.h>
#include <rlgl.h>

struct _CraftClientPicture
{
	LrgPostProcessor *post;       /* (owned) (nullable) NULL: off */
	LrgAutoExposure  *exposure;   /* (borrowed from post) (nullable) */
	gchar            *quality;    /* (owned) (nullable) the level applied */
	gboolean          capturing;
	gboolean          failed;     /* this card cannot; said once */
	Shader            glow;       /* id 0: none */
	gint              glow_gain;
	gboolean          glow_tried;
	gdouble           seen[3];    /* where the eye was: a jump starts afresh */
	gboolean          has_seen;
};

/* what a level is besides its chain */
typedef struct
{
	const gchar *name;
	guint        samples;       /* a pixel: the window's own do not reach a target */
	gfloat       glow;          /* of blocks that emit light */
	gboolean     ripples;       /* rings on puddles */
	gboolean     mirror;        /* puddles mirror the houses, not only the sky */
} Level;

static const Level levels[] = {
	{ "low", 2, 4.0f, FALSE, FALSE },
	{ "medium", 4, 5.0f, TRUE, FALSE },
	{ "high", 4, 5.0f, TRUE, TRUE },
};

/* brightens the bright parts of what is drawn without light */
static const gchar glow_fs[] =
	"#version 330\n"
	"in vec2 fragTexCoord;\n"
	"in vec4 fragColor;\n"
	"uniform sampler2D texture0;\n"
	"uniform vec4 colDiffuse;\n"
	"uniform float gain;\n"
	"out vec4 finalColor;\n"
	"void main() {\n"
	"    vec4 c = texture(texture0, fragTexCoord) * colDiffuse * fragColor;\n"
	"    float m = max(c.r, max(c.g, c.b));\n"
	"    finalColor = vec4(c.rgb * mix(1.0, gain, smoothstep(0.45, 0.9, m)), c.a);\n"
	"}\n";

static const Level *
level_of(
	const gchar *name
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(levels); i++)
		if (g_strcmp0(levels[i].name, name) == 0)
			return &levels[i];
	return NULL;
}

/* the level's chain, from its file */
static LrgPostProcessor *
chain_of(
	const Level *level,
	GError     **error
){
	g_autofree gchar *file = g_strdup_printf("%s.rpost", level->name);
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "looks", file, NULL);
	g_autoptr(LrgPostStack) stack = lrg_post_stack_new_from_file(path, error);
	g_autoptr(LrgPostProcessor) post = NULL;

	if (stack == NULL)
		return NULL;
	post = lrg_post_processor_new(1, 1);
	if (!lrg_post_stack_build(stack, post, error))
	{
		g_prefix_error(error, "%s: ", path);
		return NULL;
	}
	lrg_post_processor_set_samples(post, level->samples);
	return (LrgPostProcessor *)g_steal_pointer(&post);
}

/**
 * craft_client_picture_ready: (skip)
 * @self: a client
 *
 * Returns: whether the picture goes through a chain: not with the level off
 */
gboolean
craft_client_picture_ready(
	CraftClient *self
){
	return self->picture != NULL && self->picture->post != NULL;
}

/**
 * craft_client_picture_new_chain: (skip)
 * @self: a client
 *
 * A chain of its own for a picture beside the window's, which goes on
 * undisturbed: the level's, or one that does nothing where the picture is
 * plain (0.88).
 *
 * Returns: (transfer full): the chain, not resized to anything
 */
LrgPostProcessor *
craft_client_picture_new_chain(
	CraftClient *self
){
	const Level *level = craft_client_picture_ready(self) ? level_of(self->picture->quality) : NULL;
	LrgPostProcessor *post = (level != NULL) ? chain_of(level, NULL) : NULL;

	if (post == NULL)
	{
		post = lrg_post_processor_new(1, 1);
		/* the plain picture holds nothing brighter than white */
		lrg_post_processor_set_hdr(post, FALSE);
		lrg_post_processor_set_samples(post, 4);
	}
	return post;
}

/**
 * craft_client_picture_set_glows: (skip)
 * @self: a client about to draw its world into a chain of its own, or done
 * @glows: whether that chain holds more than white
 *
 * What craft_client_picture_begin() and _end() say of the window's: lamps
 * may be brighter than white.
 */
void
craft_client_picture_set_glows(
	CraftClient *self,
	gboolean     glows
){
	if (craft_client_picture_ready(self))
		self->picture->capturing = glows;
}

/* the plain picture from now on: no chain, no lamps brighter than white */
static void
turn_off(
	CraftClient *self
){
	CraftClientPicture *p = self->picture;

	p->exposure = NULL;
	g_clear_object(&p->post);
	lrg_voxel_renderer_set_glow(self->renderer, 0.0f);
	craft_client_wet_configure(self, FALSE, FALSE, FALSE);
}

/**
 * craft_client_picture_preset: (skip)
 * @quality: client.graphics.quality
 * @host: what the game runs on
 *
 * Returns: (transfer none): the level that is: auto is low on a Steam Deck
 *   or Steam Frame, and medium anywhere else
 */
const gchar *
craft_client_picture_preset(
	const gchar         *quality,
	LrgControllerFamily  host
){
	if (g_strcmp0(quality, "auto") != 0)
		return quality;
	return (host == LRG_CONTROLLER_FAMILY_STEAM_DECK || host == LRG_CONTROLLER_FAMILY_STEAM_FRAME) ? "low" : "medium";
}

/**
 * craft_client_picture_configure: (skip)
 * @self: a client with its window open and its renderer made
 *
 * Applies client.graphics.quality, at once and without a restart.  A level
 * whose file is broken, or a card that cannot, leaves the plain picture.
 */
void
craft_client_picture_configure(
	CraftClient *self
){
	g_autofree gchar *asked = craft_config_get_string(self->config, "client.graphics.quality");
	const gchar *quality = craft_client_picture_preset(asked, lrg_controller_host_family());
	const Level *level = level_of(quality);
	CraftClientPicture *p;
	g_autoptr(LrgPostProcessor) post = NULL;
	g_autoptr(GError) error = NULL;

	if (self->picture == NULL)
		self->picture = g_new0(CraftClientPicture, 1);
	p = self->picture;
	if (g_strcmp0(p->quality, quality) == 0)
		return;
	g_free(p->quality);
	p->quality = g_strdup(quality);
	if (level == NULL || p->failed || lrg_light_set_get_shader(self->lights) == NULL)
	{
		turn_off(self);
		return;
	}

	post = chain_of(level, &error);
	if (post == NULL)
	{
		g_warning("librecraft: %s; the plain picture is drawn", error != NULL ? error->message : "the look cannot be read");
		turn_off(self);
		return;
	}
	/* follows the window's size by itself */
	lrg_post_processor_set_auto_resize(post, TRUE);
	g_clear_object(&p->post);
	p->post = g_steal_pointer(&post);
	{
		LrgPostEffect *effect = lrg_post_processor_get_effect(p->post, "auto-exposure");

		p->exposure = (effect != NULL) ? LRG_AUTO_EXPOSURE(effect) : NULL;
	}
	lrg_voxel_renderer_set_glow(self->renderer, level->glow);
	craft_client_wet_configure(self, TRUE, level->ripples, level->mirror);
}

/**
 * craft_client_picture_begin: (skip)
 * @self: a client about to clear the window for the world
 * @eye: (array fixed-size=3): the eye, world coordinates
 *
 * Sends what is drawn from here on into the target of the level, if there is
 * one.
 */
void
craft_client_picture_begin(
	CraftClient   *self,
	const gdouble *eye
){
	CraftClientPicture *p = self->picture;

	if (p == NULL || p->post == NULL)
		return;
	/* another place altogether: eyes do not adapt from the world left behind */
	if (p->exposure != NULL && (!p->has_seen || fabs(eye[0] - p->seen[0]) + fabs(eye[1] - p->seen[1]) + fabs(eye[2] - p->seen[2]) > 64.0))
		lrg_auto_exposure_reset(p->exposure);
	p->seen[0] = eye[0];
	p->seen[1] = eye[1];
	p->seen[2] = eye[2];
	p->has_seen = TRUE;

	lrg_post_processor_begin_capture(p->post);
	/* (LIBRECRAFT_NO_FLOAT_TARGETS stands for such a card, for the tests) */
	if (lrg_post_processor_get_capture_texture(p->post) == 0 || !lrg_post_processor_is_hdr_active(p->post) ||
	    g_getenv("LIBRECRAFT_NO_FLOAT_TARGETS") != NULL)
	{
		lrg_post_processor_end_capture(p->post);
		p->failed = TRUE;
		turn_off(self);
		g_message("this graphics card cannot draw into float targets: client.graphics.quality is off");
		craft_client_add_chat(self, "Picture quality: off (not possible on this graphics card)");
		return;
	}
	p->capturing = TRUE;
}

/**
 * craft_client_picture_end: (skip)
 * @self: a client that has drawn the world
 *
 * Makes the window's picture of the target.  What is drawn after it is drawn
 * over the picture and stays as it is.
 */
void
craft_client_picture_end(
	CraftClient *self
){
	CraftClientPicture *p = self->picture;
	guint texture;

	if (p == NULL || !p->capturing)
		return;
	p->capturing = FALSE;
	lrg_post_processor_end_capture(p->post);
	/* a paused world holds its exposure too */
	texture = lrg_post_processor_process(p->post, lrg_post_processor_get_capture_texture(p->post),
	                                     craft_client_world_paused(self) ? 0.0f : GetFrameTime());
	/*
	 * Copied, not blended (which lrg_post_processor_render() does): glass
	 * and water leave an alpha below one in the target, and there is nothing
	 * behind the world that should show through it.
	 */
	rlDrawRenderBatchActive();
	rlDisableColorBlend();
	rlDisableDepthTest();
	lrg_post_effect_draw_fullscreen(texture, (guint)self->width, (guint)self->height);
	rlDrawRenderBatchActive();
	rlEnableColorBlend();
}

/**
 * craft_client_picture_glows: (skip)
 * @self: a client
 *
 * Returns: whether the world is drawn into a target that holds more than
 *   white
 */
gboolean
craft_client_picture_glows(
	CraftClient *self
){
	return self->picture != NULL && self->picture->capturing;
}

/**
 * craft_client_glow_shader: (skip)
 * @self: a client drawing its world
 * @gain: how many times brighter the bright parts come out
 * @out: (out caller-allocates): the shader, set to @gain
 *
 * For meshes, whose material names its shader itself: what
 * craft_client_glow_begin() does for all else.
 *
 * Returns: whether there is one; not in the plain picture
 */
gboolean
craft_client_glow_shader(
	CraftClient *self,
	gfloat       gain,
	Shader      *out
){
	CraftClientPicture *p = self->picture;

	if (p == NULL || !p->capturing)
		return FALSE;
	if (!p->glow_tried)
	{
		p->glow_tried = TRUE;
		p->glow = LoadShaderFromMemory(NULL, glow_fs);
		if (p->glow.id == rlGetShaderIdDefault())
			p->glow.id = 0;
		else
			p->glow_gain = GetShaderLocation(p->glow, "gain");
	}
	if (p->glow.id == 0)
		return FALSE;
	SetShaderValue(p->glow, p->glow_gain, &gain, SHADER_UNIFORM_FLOAT);
	*out = p->glow;
	return TRUE;
}

/**
 * craft_client_glow_begin: (skip)
 * @self: a client drawing its world
 * @gain: how many times brighter the bright parts come out
 *
 * What is drawn without light until craft_client_glow_end() shines: a
 * screen, a signal lamp, the sun.  Does nothing in the plain picture.  Not
 * for models drawn with a shader of their own.
 */
void
craft_client_glow_begin(
	CraftClient *self,
	gfloat       gain
){
	Shader glow;

	if (!craft_client_glow_shader(self, gain, &glow))
		return;
	rlDrawRenderBatchActive();
	BeginShaderMode(glow);
}

/**
 * craft_client_glow_end: (skip)
 * @self: a client
 *
 * Ends craft_client_glow_begin().
 */
void
craft_client_glow_end(
	CraftClient *self
){
	CraftClientPicture *p = self->picture;

	if (p != NULL && p->capturing && p->glow.id != 0)
		EndShaderMode();
}

/**
 * craft_client_picture_draw_sun: (skip)
 * @self: a client that has drawn its sky, in the 3D mode
 * @eye: (array fixed-size=3): the eye, in render space
 *
 * The sky dome's sun is white at most, which is no brighter than a cloud.
 * This lays a disc of light over it, which glows; low over the horizon it is
 * larger and the glow spreads along the sky.
 */
void
craft_client_picture_draw_sun(
	CraftClient  *self,
	const gfloat *eye
){
	GrlVector3 sun;
	GrlColor c;
	gfloat low;
	gfloat size;
	gfloat up[3];
	gfloat right[3];
	gfloat len;
	const gfloat far = 900.0f;
	guint i;

	if (!craft_client_picture_glows(self) || self->weather_shown > 0.35f)
		return;
	lrg_sky_dome_get_sun_direction(self->sky, &sun);
	lrg_sky_dome_get_sun_color(self->sky, &c);
	if (c.a == 0 || sun.y < -0.03f || craft_dimension_at(self->pos[0], self->pos[2]) == CRAFT_DIMENSION_DEEP)
		return;
	low = CLAMP(1.0f - sun.y * 3.0f, 0.0f, 1.0f);
	size = far * (0.020f + 0.012f * low);
	/* two directions across the way to the sun */
	len = sqrtf(sun.x * sun.x + sun.z * sun.z);
	right[0] = (len > 1e-4f) ? -sun.z / len : 1.0f;
	right[1] = 0.0f;
	right[2] = (len > 1e-4f) ? sun.x / len : 0.0f;
	up[0] = right[1] * sun.z - right[2] * sun.y;
	up[1] = right[2] * sun.x - right[0] * sun.z;
	up[2] = right[0] * sun.y - right[1] * sun.x;

	craft_client_glow_begin(self, 2.0f + 0.8f * low);
	rlDisableDepthMask();
	rlDisableBackfaceCulling();
	rlBegin(RL_TRIANGLES);
	/* clouds thin it out */
	rlColor4ub(c.r, c.g, c.b, (guint8)(255.0f * CLAMP(1.0f - self->weather_shown / 0.35f, 0.0f, 1.0f)));
	for (i = 0; i < 24; i++)
	{
		gfloat a = (gfloat)i * (gfloat)G_PI / 12.0f;
		gfloat b = (gfloat)(i + 1) * (gfloat)G_PI / 12.0f;

		rlVertex3f(eye[0] + sun.x * far, eye[1] + sun.y * far, eye[2] + sun.z * far);
		rlVertex3f(eye[0] + sun.x * far + (right[0] * cosf(a) + up[0] * sinf(a)) * size,
		           eye[1] + sun.y * far + (right[1] * cosf(a) + up[1] * sinf(a)) * size,
		           eye[2] + sun.z * far + (right[2] * cosf(a) + up[2] * sinf(a)) * size);
		rlVertex3f(eye[0] + sun.x * far + (right[0] * cosf(b) + up[0] * sinf(b)) * size,
		           eye[1] + sun.y * far + (right[1] * cosf(b) + up[1] * sinf(b)) * size,
		           eye[2] + sun.z * far + (right[2] * cosf(b) + up[2] * sinf(b)) * size);
	}
	rlEnd();
	rlDrawRenderBatchActive();
	rlEnableBackfaceCulling();
	rlEnableDepthMask();
	craft_client_glow_end(self);
}

/**
 * craft_client_picture_describe: (skip)
 * @self: a client
 *
 * The F3 overlay's line.
 *
 * Returns: (transfer full): the line
 */
gchar *
craft_client_picture_describe(
	CraftClient *self
){
	const CraftClientPicture *p = self->picture;
	g_autofree gchar *wet = craft_client_wet_describe(self);

	if (p == NULL || p->post == NULL)
		return g_strdup_printf("Picture: %s", (p != NULL && p->failed) ? "off (this card cannot)" : "off");
	return g_strdup_printf("Picture: %s, %u x %u, %u samples, %u passes; %s", p->quality,
	                       lrg_post_processor_get_width(p->post), lrg_post_processor_get_height(p->post),
	                       lrg_post_processor_get_active_samples(p->post), lrg_post_processor_get_pass_count(p->post), wet);
}

/**
 * craft_client_picture_shutdown: (skip)
 * @self: a client whose window is still open
 *
 * Frees the targets and shaders.
 */
void
craft_client_picture_shutdown(
	CraftClient *self
){
	CraftClientPicture *p = self->picture;

	if (p == NULL)
		return;
	if (p->glow.id != 0)
		UnloadShader(p->glow);
	g_clear_object(&p->post);
	g_free(p->quality);
	g_clear_pointer(&self->picture, g_free);
}
