/* craft-client-photo-shot.c - photo mode's picture: its lens and look, any
 * size of it, and the file
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The picture goes through a chain of its own: the one of
 * client.graphics.quality, made anew, with the lens before it and the look
 * behind it.  The window's chain waits untouched until photo mode closes.
 *
 *   world -> [lens] exposure glow film curve [look] [edges] -> vignette, grain
 *
 * A picture for a file is the same frame once more, straight after the
 * window's: drawn into a target of the picture's own size, with the same
 * exposure (the chain is told that no time has passed).  Where the card
 * cannot make a target so large it is drawn in parts, each with a margin the
 * lens and the glow can reach into.
 *
 * The pixels are read two frames later, when the card has them ready, and
 * handed to a thread that turns them the right way up, adds vignette and
 * grain and writes the PNG.  It writes to a name nobody had before.
 */

#include "librecraft-client.h"
#include "craft-client-private.h"
#include "craft-client-photo.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <string.h>
#include <unistd.h>
#include <glib/gstdio.h>
#include <raylib.h>
#include <rlgl.h>

/* pictures that may wait for their file at once: each is up to 33 MB */
#define MAX_FILES   (4u)
/* what a part of a picture is drawn wider on each side */
#define MARGIN      (160)
#define LEAST_PART  (512)
/* frames until the pixels are asked for */
#define READ_AFTER  (2u)

#define GL_MAX_TEXTURE_SIZE      (0x0D33)
#define GL_MAX_RENDERBUFFER_SIZE (0x84E8)

/* a picture on its way to its file: the thread's alone until @done */
typedef struct
{
	GThread      *thread;
	gint          done;         /* atomic */
	guint8       *rgba;         /* (owned) (malloc) */
	gint          width;
	gint          height;
	gboolean      upside_down;
	LrgPhotoLook *finish;       /* (owned) (nullable) */
	gchar        *dir;          /* (owned) */
	gchar        *file;         /* (owned) (nullable) a name asked for */
	gchar        *path;         /* (owned) (nullable) what it became */
	GError       *error;        /* (owned) (nullable) */
} File;

/* lrg_photo_look_get_vignette_factor() and _get_grain_value(), for the window */
static const gchar finish_fs[] =
	"#version 330\n"
	"in vec2 fragTexCoord;\n"
	"uniform sampler2D texture0;\n"
	"uniform vec4 look;\n"          /* vignette, its radius, grain, aspect */
	"uniform vec2 size;\n"
	"uniform int seed;\n"
	"out vec4 finalColor;\n"
	"uint hash(uint x, uint y, uint s) {\n"
	"    uint h = x * 374761393u + y * 668265263u + s * 2246822519u;\n"
	"    h = (h ^ (h >> 13u)) * 1274126177u;\n"
	"    return h ^ (h >> 16u);\n"
	"}\n"
	"void main() {\n"
	"    vec3 c = texture(texture0, fragTexCoord).rgb;\n"
	"    vec2 wide = vec2(look.w, 1.0);\n"
	"    float r = length((fragTexCoord - 0.5) * wide) / (0.5 * length(wide));\n"
	"    c *= 1.0 - look.x * smoothstep(look.y, 1.0, r);\n"
	"    uvec2 p = uvec2(fragTexCoord * size);\n"
	"    c += (float(hash(p.x, p.y, uint(seed)) & 65535u) / 65535.0 - 0.5) * look.z * 0.4;\n"
	"    finalColor = vec4(clamp(c, 0.0, 1.0), 1.0);\n"
	"}\n";

/* ── files ───────────────────────────────────────────────────────────── */

/*
 * claim:
 *
 * A file that was not there before, made empty: whoever else writes pictures
 * into the folder this second gets another name.
 *
 * Returns: (transfer full) (nullable): its path
 */
static gchar *
claim(
	const gchar *dir,
	GError     **error
){
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autofree gchar *stamp = g_date_time_format(now, "%Y-%m-%d_%H-%M-%S");
	guint n;

	if (g_mkdir_with_parents(dir, 0755) != 0)
	{
		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno), "cannot make the folder %s: %s", dir, g_strerror(errno));
		return NULL;
	}
	for (n = 1; n < 1000; n++)
	{
		g_autofree gchar *name = (n == 1) ? g_strdup_printf("librecraft_photo_%s.png", stamp)
		                                  : g_strdup_printf("librecraft_photo_%s_%u.png", stamp, n);
		g_autofree gchar *path = g_build_filename(dir, name, NULL);
		gint fd = g_open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0644);

		if (fd >= 0)
		{
			close(fd);
			return (gchar *)g_steal_pointer(&path);
		}
		if (errno != EEXIST)
		{
			g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno), "cannot write into %s: %s", dir, g_strerror(errno));
			return NULL;
		}
	}
	g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_EXIST, "no free name in %s", dir);
	return NULL;
}

/* the thread of one picture */
static gpointer
write_file(
	gpointer data
){
	File *f = data;
	gsize stride = (gsize)f->width * 4u;
	g_autofree guint8 *row = g_malloc(stride);
	g_autofree gchar *part = NULL;
	gsize i;
	gint y;

	/* 1. the first row at the top; the alpha of glass and water is of no use
	 * to anyone who looks at the file */
	for (y = 0; f->upside_down && y < f->height / 2; y++)
	{
		guint8 *a = f->rgba + (gsize)y * stride;
		guint8 *b = f->rgba + (gsize)(f->height - 1 - y) * stride;

		memcpy(row, a, stride);
		memcpy(a, b, stride);
		memcpy(b, row, stride);
	}
	for (i = 3; i < stride * (gsize)f->height; i += 4)
		f->rgba[i] = 255;

	/* 2. vignette and grain: they belong to the whole picture */
	if (f->finish != NULL && !lrg_photo_look_is_identity(f->finish))
	{
		g_autoptr(GrlImage) image = grl_image_new_from_pixels(f->width, f->height, GRL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8, f->rgba);
		gsize size = 0;
		guint8 *pixels;

		lrg_photo_look_apply_image(f->finish, image, g_random_int());
		pixels = grl_image_get_pixels(image, &size);
		if (pixels != NULL && size >= stride * (gsize)f->height)
			memcpy(f->rgba, pixels, stride * (gsize)f->height);
	}

	/* 3. beside the name it will have, so that nobody sees half a picture */
	f->path = (f->file != NULL) ? g_strdup(f->file) : claim(f->dir, &f->error);
	if (f->path != NULL)
	{
		part = g_strconcat(f->path, ".part", NULL);
		if (!lrg_screenshot_write_png(part, f->rgba, f->width, f->height, (gint)stride, &f->error))
			(void)g_unlink(part);
		else if (g_rename(part, f->path) != 0)
		{
			g_set_error(&f->error, G_FILE_ERROR, g_file_error_from_errno(errno), "%s: %s", f->path, g_strerror(errno));
			(void)g_unlink(part);
		}
		/* the empty file that kept the name */
		if (f->error != NULL && f->file == NULL)
			(void)g_unlink(f->path);
	}
	g_atomic_int_set(&f->done, 1);
	return NULL;
}

static void
file_free(
	gpointer data
){
	File *f = data;

	if (f->thread != NULL)
		g_thread_join(f->thread);
	free(f->rgba);
	g_clear_object(&f->finish);
	g_free(f->dir);
	g_free(f->file);
	g_free(f->path);
	g_clear_error(&f->error);
	g_free(f);
}

/**
 * craft_client_photo_write: (skip)
 * @self: a client
 * @rgba: (transfer full): @width x @height x 4 bytes from malloc()
 * @width: pixels
 * @height: pixels
 * @upside_down: the first row is the bottom one, as a graphics card has it
 * @finish: (transfer full) (nullable): a look to put over it
 * @file: (nullable): the file to write, over whatever is there (a script
 *   named it); %NULL for a new one in the screenshots folder
 *
 * Writes a picture in a thread of its own and says when it is there.
 */
void
craft_client_photo_write(
	CraftClient  *self,
	guint8       *rgba,
	gint          width,
	gint          height,
	gboolean      upside_down,
	LrgPhotoLook *finish,
	const gchar  *file
){
	File *f = g_new0(File, 1);

	f->rgba = rgba;
	f->width = width;
	f->height = height;
	f->upside_down = upside_down;
	f->finish = finish;
	f->dir = craft_client_screenshots_dir(self);
	f->file = g_strdup(file);
	if (self->photo_files == NULL)
		self->photo_files = g_ptr_array_new_with_free_func(file_free);
	g_ptr_array_add(self->photo_files, f);
	f->thread = g_thread_try_new("photo", write_file, f, NULL);
	/* no thread to be had: then it takes a moment */
	if (f->thread == NULL)
		write_file(f);
}

/**
 * craft_client_photo_files_poll: (skip)
 * @self: a client
 *
 * Says which pictures got written, or why not.
 */
void
craft_client_photo_files_poll(
	CraftClient *self
){
	guint i;

	for (i = 0; self->photo_files != NULL && i < self->photo_files->len; )
	{
		File *f = g_ptr_array_index(self->photo_files, i);
		g_autofree gchar *text = NULL;
		g_autofree gchar *name = NULL;

		if (!g_atomic_int_get(&f->done))
		{
			i++;
			continue;
		}
		if (f->error != NULL)
		{
			text = g_strdup_printf("No picture: %s", f->error->message);
			g_message("photo: %s", f->error->message);
		}
		else
		{
			name = g_path_get_basename(f->path);
			text = g_strdup_printf("%s (%d x %d)", name, f->width, f->height);
			g_message("photo: %s, %d x %d", f->path, f->width, f->height);
		}
		craft_client_photo_say(self, text);
		g_ptr_array_remove_index(self->photo_files, i);
	}
}

/**
 * craft_client_photo_files_wait: (skip)
 * @self: a client that is closing
 *
 * Until every picture is written: nobody loses one by quitting.
 */
void
craft_client_photo_files_wait(
	CraftClient *self
){
	guint i;

	for (i = 0; self->photo_files != NULL && i < self->photo_files->len; i++)
	{
		File *f = g_ptr_array_index(self->photo_files, i);

		if (f->thread != NULL)
			g_thread_join(g_steal_pointer(&f->thread));
	}
	/* the log still says which there are, and which not */
	craft_client_photo_files_poll(self);
	g_clear_pointer(&self->photo_files, g_ptr_array_unref);
}

/**
 * craft_client_photo_take: (skip)
 * @self: a client in photo mode
 * @file: (nullable): where to; %NULL for a new file in the usual folder
 *
 * Takes a picture with the next frame.
 */
void
craft_client_photo_take(
	CraftClient *self,
	const gchar *file
){
	CraftClientPhoto *p = self->photo;

	if (p->wanted || p->taken != 0)
		return;
	if (self->photo_files != NULL && self->photo_files->len >= MAX_FILES)
	{
		craft_client_photo_say(self, "One moment: the last pictures are still being written");
		return;
	}
	p->wanted = TRUE;
	g_free(p->wanted_file);
	p->wanted_file = g_strdup(file);
}

/* ── the chain ───────────────────────────────────────────────────────── */

/* the largest side a target may have on this card */
static gint
largest(
	CraftClientPhoto *p
){
	void (*get)(guint name, gint *value);
	gint a = 0;
	gint b = 0;

	if (p->most > 0)
		return p->most;
	*(void **)&get = rlGetProcAddress("glGetIntegerv");
	if (get == NULL)
		return 4096;
	get(GL_MAX_TEXTURE_SIZE, &a);
	get(GL_MAX_RENDERBUFFER_SIZE, &b);
	p->most = MAX(MIN(a, b), 1024);
	return p->most;
}

/**
 * craft_client_photo_copy_look: (skip)
 * @look: a look
 * @whole: all of it; else only the vignette and the grain, which lie over a
 *   finished picture
 *
 * Returns: (transfer full): a look nobody turns any more, for a thread
 */
LrgPhotoLook *
craft_client_photo_copy_look(
	LrgPhotoLook *look,
	gboolean      whole
){
	LrgPhotoLook *copy = lrg_photo_look_new();

	if (whole)
	{
		lrg_photo_look_set_exposure(copy, lrg_photo_look_get_exposure(look));
		lrg_photo_look_set_contrast(copy, lrg_photo_look_get_contrast(look));
		lrg_photo_look_set_saturation(copy, lrg_photo_look_get_saturation(look));
		lrg_photo_look_set_temperature(copy, lrg_photo_look_get_temperature(look));
		lrg_photo_look_set_tint(copy, lrg_photo_look_get_tint(look));
		lrg_photo_look_set_lift(copy, lrg_photo_look_get_lift(look));
		lrg_photo_look_set_gamma(copy, lrg_photo_look_get_gamma(look));
	}
	lrg_photo_look_set_vignette(copy, lrg_photo_look_get_vignette(look));
	lrg_photo_look_set_vignette_radius(copy, lrg_photo_look_get_vignette_radius(look));
	lrg_photo_look_set_grain(copy, lrg_photo_look_get_grain(look));
	return copy;
}

/**
 * craft_client_photo_configure: (skip)
 * @self: a client in photo mode
 *
 * Gives the chain the lens and the look as they are set now.
 */
void
craft_client_photo_configure(
	CraftClient *self
){
	CraftClientPhoto *p = self->photo;

	if (p->post == NULL)
	{
		LrgPostEffect *effect;

		p->post = craft_client_picture_new_chain(self);
		lrg_post_processor_set_auto_resize(p->post, FALSE);
		effect = lrg_post_processor_get_effect(p->post, "bloom");
		p->bloom = (effect != NULL) ? LRG_BLOOM(effect) : NULL;
		if (p->bloom != NULL)
			g_object_get(p->bloom, "iterations", &p->bloom_steps, NULL);

		/* before everything: it blurs light, not a finished picture */
		p->dof = lrg_depth_of_field_new();
		lrg_depth_of_field_set_strength(p->dof, CRAFT_PHOTO_BLUR);
		lrg_depth_of_field_set_blades(p->dof, 7, 0.0f, 0.5f);
		/* after everything: the look, then the edges of what has one sample */
		p->grade = lrg_color_grade_new();
		lrg_post_effect_set_priority(LRG_POST_EFFECT(p->grade), 1000);
		p->smooth = lrg_fxaa_new();
		lrg_post_effect_set_priority(LRG_POST_EFFECT(p->smooth), 1010);
		lrg_post_processor_add_effect(p->post, LRG_POST_EFFECT(p->dof));
		lrg_post_processor_add_effect(p->post, LRG_POST_EFFECT(p->grade));
		lrg_post_processor_add_effect(p->post, LRG_POST_EFFECT(p->smooth));
		/* the chain holds them from here on */
		g_object_unref(p->dof);
		g_object_unref(p->grade);
		g_object_unref(p->smooth);
	}
	lrg_photo_look_configure_grade(p->look, p->grade);
	lrg_post_effect_set_enabled(LRG_POST_EFFECT(p->dof), p->aperture > 0.0f);
	lrg_post_effect_set_enabled(LRG_POST_EFFECT(p->smooth), p->aperture > 0.0f);
}

/* the pixels of a picture taken a moment ago */
static void
read_taken(
	CraftClient *self
){
	CraftClientPhoto *p = self->photo;
	guint8 *px;

	if (p->taken == 0 || ++p->taken_age < READ_AFTER)
		return;
	rlDrawRenderBatchActive();
	px = rlReadTexturePixels(p->taken, p->taken_size[0], p->taken_size[1], RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
	rlUnloadTexture(p->taken);
	p->taken = 0;
	if (px == NULL)
		craft_client_photo_say(self, "No picture: the graphics card does not give it back");
	else
		craft_client_photo_write(self, px, p->taken_size[0], p->taken_size[1], TRUE, g_steal_pointer(&p->taken_finish), p->taken_file);
	g_clear_pointer(&p->taken_file, g_free);
}

static void
drop_target(
	CraftClientPhoto *p
){
	if (p->fbo != 0)
		rlUnloadFramebuffer(p->fbo);
	if (p->fbo_color != 0)
		rlUnloadTexture(p->fbo_color);
	if (p->fbo_depth != 0)
		rlUnloadTexture(p->fbo_depth);
	p->fbo = p->fbo_color = p->fbo_depth = 0;
}

/**
 * craft_client_photo_release: (skip)
 * @self: a client in photo mode, its window open
 *
 * Frees what photo mode has on the graphics card.  A picture that is still
 * there goes to its file.
 */
void
craft_client_photo_release(
	CraftClient *self
){
	CraftClientPhoto *p = self->photo;

	/* whoever presses the shutter and Escape still has a picture */
	p->taken_age = READ_AFTER;
	read_taken(self);
	drop_target(p);
	g_clear_object(&p->taken_finish);
	g_clear_object(&p->post);
	p->dof = NULL;
	p->grade = NULL;
	p->smooth = NULL;
	p->bloom = NULL;
	if (p->finish.id != 0)
		UnloadShader(p->finish);
	p->finish.id = 0;
	p->finish_tried = FALSE;
}

/* the target the lens needs: its depth is a texture, which the chain's own is
 * not.  FALSE: there is none of that size here */
static gboolean
lens_target(
	CraftClientPhoto *p,
	gint              width,
	gint              height
){
	gboolean hdr = lrg_post_processor_get_hdr(p->post);

	if (p->fbo != 0 && p->fbo_size[0] == width && p->fbo_size[1] == height)
		return TRUE;
	drop_target(p);
	p->fbo_size[0] = width;
	p->fbo_size[1] = height;
	p->fbo_color = rlLoadTexture(NULL, width, height, hdr ? RL_PIXELFORMAT_UNCOMPRESSED_R16G16B16A16
	                                                     : RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8, 1);
	p->fbo_depth = rlLoadTextureDepth(width, height, FALSE);
	p->fbo = rlLoadFramebuffer();
	if (p->fbo_color == 0 || p->fbo_depth == 0 || p->fbo == 0)
	{
		drop_target(p);
		return FALSE;
	}
	rlTextureParameters(p->fbo_color, RL_TEXTURE_MIN_FILTER, RL_TEXTURE_FILTER_LINEAR);
	rlTextureParameters(p->fbo_color, RL_TEXTURE_MAG_FILTER, RL_TEXTURE_FILTER_LINEAR);
	rlTextureParameters(p->fbo_color, RL_TEXTURE_WRAP_S, RL_TEXTURE_WRAP_CLAMP);
	rlTextureParameters(p->fbo_color, RL_TEXTURE_WRAP_T, RL_TEXTURE_WRAP_CLAMP);
	rlTextureParameters(p->fbo_depth, RL_TEXTURE_MIN_FILTER, RL_TEXTURE_FILTER_NEAREST);
	rlTextureParameters(p->fbo_depth, RL_TEXTURE_MAG_FILTER, RL_TEXTURE_FILTER_NEAREST);
	rlTextureParameters(p->fbo_depth, RL_TEXTURE_WRAP_S, RL_TEXTURE_WRAP_CLAMP);
	rlTextureParameters(p->fbo_depth, RL_TEXTURE_WRAP_T, RL_TEXTURE_WRAP_CLAMP);
	rlFramebufferAttach(p->fbo, p->fbo_color, RL_ATTACHMENT_COLOR_CHANNEL0, RL_ATTACHMENT_TEXTURE2D, 0);
	rlFramebufferAttach(p->fbo, p->fbo_depth, RL_ATTACHMENT_DEPTH, RL_ATTACHMENT_TEXTURE2D, 0);
	if (!rlFramebufferComplete(p->fbo))
	{
		drop_target(p);
		return FALSE;
	}
	return TRUE;
}

/**
 * craft_client_photo_projection: (skip)
 * @self: a client in its 3D pass
 *
 * In photo mode, replaces the projection of that pass: the picture's shape
 * rather than the target's, and only a part of it where it is drawn in parts.
 */
void
craft_client_photo_projection(
	CraftClient *self
){
	CraftClientPhoto *p = self->photo;
	gdouble near = rlGetCullDistanceNear();
	gdouble far = rlGetCullDistanceFar();
	gdouble top;
	gdouble right;
	gint w;
	gint h;
	Matrix m;

	if (p == NULL)
		return;
	craft_client_photo_aspect(self, &w, &h);
	top = near * tan(p->fov * G_PI / 360.0);
	right = top * (gdouble)w / (gdouble)h;
	rlMatrixMode(RL_PROJECTION);
	/* the whole one: a lens is that of the picture, not of a part */
	rlLoadIdentity();
	rlFrustum(-right, right, -top, top, near, far);
	m = rlGetMatrixProjection();
	p->projection[0] = m.m0;
	p->projection[1] = m.m1;
	p->projection[2] = m.m2;
	p->projection[3] = m.m3;
	p->projection[4] = m.m4;
	p->projection[5] = m.m5;
	p->projection[6] = m.m6;
	p->projection[7] = m.m7;
	p->projection[8] = m.m8;
	p->projection[9] = m.m9;
	p->projection[10] = m.m10;
	p->projection[11] = m.m11;
	p->projection[12] = m.m12;
	p->projection[13] = m.m13;
	p->projection[14] = m.m14;
	p->projection[15] = m.m15;
	rlLoadIdentity();
	rlFrustum(right * p->part[0], right * p->part[1], top * p->part[2], top * p->part[3], near, far);
	rlMatrixMode(RL_MODELVIEW);
}

/*
 * draw_through:
 *
 * The scene, or the part of it p->part says, through the lens, the chain and
 * the look, @width x @height large.  @whole is the height of the whole
 * picture: the lens and the glow are as large as that asks for.
 *
 * Returns: the texture it is in, the chain's own; 0 when there is no target
 *   of that size
 */
static guint
draw_through(
	CraftClient         *self,
	CraftClientSceneFunc scene,
	gpointer             data,
	gint                 width,
	gint                 height,
	gint                 whole,
	gfloat               dt
){
	CraftClientPhoto *p = self->photo;
	gboolean lens = p->aperture > 0.0f;
	guint from;
	guint out;

	if (p->bloom != NULL)
	{
		/* each step doubles the halo: as wide in a large picture as in the
		 * window, seen side by side */
		gint more = (gint)floor(log((gdouble)whole / MAX(self->height, 1)) / log(2.0) + 0.5);

		g_object_set(p->bloom, "iterations", (guint)CLAMP((gint)p->bloom_steps + more, 1, 8), NULL);
	}
	lrg_post_processor_resize(p->post, (guint)width, (guint)height);
	if (lens)
	{
		rlDrawRenderBatchActive();
		if (!lens_target(p, width, height))
			return 0;
		lrg_post_effect_bind_framebuffer(p->fbo, (guint)width, (guint)height);
		from = p->fbo_color;
	}
	else
	{
		lrg_post_processor_begin_capture(p->post);
		from = lrg_post_processor_get_capture_texture(p->post);
		if (from == 0)
		{
			lrg_post_processor_end_capture(p->post);
			return 0;
		}
	}
	craft_client_picture_set_glows(self, TRUE);
	scene(self, data);
	craft_client_picture_set_glows(self, FALSE);
	rlDrawRenderBatchActive();
	if (lens)
	{
		lrg_post_effect_bind_framebuffer(0, (guint)self->width, (guint)self->height);
		lrg_depth_of_field_set_focus_distance(p->dof, (gfloat)p->focus);
		lrg_depth_of_field_set_aperture(p->dof, p->aperture);
		lrg_depth_of_field_set_max_blur(p->dof, (gfloat)MIN(40.0 * whole / 1080.0, 120.0));
		lrg_post_processor_set_scene_depth(p->post, p->fbo_depth, p->projection, (guint)whole);
	}
	else
		lrg_post_processor_end_capture(p->post);
	out = lrg_post_processor_process(p->post, from, dt);
	/* the texture is this frame's */
	lrg_post_processor_set_scene_depth(p->post, 0, NULL, 0);
	return out;
}

/* ── the window ──────────────────────────────────────────────────────── */

/* what draw_through() made into the window's part for it, with the vignette
 * and the grain the file's thread puts over a picture */
static void
show(
	CraftClient *self,
	guint        texture,
	gint         x,
	gint         y,
	gint         width,
	gint         height
){
	CraftClientPhoto *p = self->photo;
	Texture2D t = { texture, width, height, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 };
	gboolean finish = lrg_photo_look_has_finish(p->look);

	if (finish && !p->finish_tried)
	{
		p->finish_tried = TRUE;
		p->finish = LoadShaderFromMemory(NULL, finish_fs);
		if (p->finish.id == rlGetShaderIdDefault())
			p->finish.id = 0;
	}
	ClearBackground(BLACK);
	rlDrawRenderBatchActive();
	/* copied, not blended: as craft_client_picture_end() */
	rlDisableColorBlend();
	rlDisableDepthTest();
	if (finish && p->finish.id != 0)
	{
		gfloat v[4];
		gfloat size[2] = { (gfloat)width, (gfloat)height };
		/* the grain moves, as film's does */
		gint seed = (gint)(self->frames_playing & 0xffffu);

		v[0] = lrg_photo_look_get_vignette(p->look);
		v[1] = lrg_photo_look_get_vignette_radius(p->look);
		v[2] = lrg_photo_look_get_grain(p->look);
		v[3] = (gfloat)width / (gfloat)height;
		SetShaderValue(p->finish, GetShaderLocation(p->finish, "look"), v, SHADER_UNIFORM_VEC4);
		SetShaderValue(p->finish, GetShaderLocation(p->finish, "size"), size, SHADER_UNIFORM_VEC2);
		SetShaderValue(p->finish, GetShaderLocation(p->finish, "seed"), &seed, SHADER_UNIFORM_INT);
		BeginShaderMode(p->finish);
	}
	DrawTexturePro(t, (Rectangle){ 0.0f, 0.0f, (gfloat)width, -(gfloat)height },
	               (Rectangle){ (gfloat)x, (gfloat)y, (gfloat)width, (gfloat)height }, (Vector2){ 0.0f, 0.0f }, 0.0f, WHITE);
	if (finish && p->finish.id != 0)
		EndShaderMode();
	rlDrawRenderBatchActive();
	rlEnableColorBlend();
}

/* ── the file's picture ──────────────────────────────────────────────── */

/* a plain texture to keep what the chain lends for a moment; 0: none */
static guint
keep_texture(
	guint *fbo,
	gint   width,
	gint   height
){
	guint t = rlLoadTexture(NULL, width, height, RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8, 1);

	*fbo = rlLoadFramebuffer();
	if (t != 0 && *fbo != 0)
	{
		rlFramebufferAttach(*fbo, t, RL_ATTACHMENT_COLOR_CHANNEL0, RL_ATTACHMENT_TEXTURE2D, 0);
		if (rlFramebufferComplete(*fbo))
			return t;
	}
	if (t != 0)
		rlUnloadTexture(t);
	if (*fbo != 0)
		rlUnloadFramebuffer(*fbo);
	return 0;
}

/* @texture over the whole of a new keep_texture(), which it returns */
static guint
keep(
	CraftClient *self,
	guint        texture,
	gint         width,
	gint         height
){
	guint fbo = 0;
	guint t;

	rlDrawRenderBatchActive();
	t = keep_texture(&fbo, width, height);
	if (t != 0)
	{
		lrg_post_effect_bind_framebuffer(fbo, (guint)width, (guint)height);
		rlDisableColorBlend();
		rlDisableDepthTest();
		lrg_post_effect_draw_fullscreen(texture, (guint)width, (guint)height);
		rlDrawRenderBatchActive();
		rlEnableColorBlend();
		/* (the framebuffer goes, what was drawn stays) */
		lrg_post_effect_bind_framebuffer(0, (guint)self->width, (guint)self->height);
		rlFramebufferAttach(fbo, 0, RL_ATTACHMENT_COLOR_CHANNEL0, RL_ATTACHMENT_TEXTURE2D, 0);
		rlUnloadFramebuffer(fbo);
	}
	lrg_post_effect_bind_framebuffer(0, (guint)self->width, (guint)self->height);
	return t;
}

/*
 * draw_parts:
 *
 * A picture in parts of at most @part pixels, put together in memory.  The
 * parts are read at once: this is for cards that cannot do better, and takes
 * the time it takes.
 *
 * Returns: (nullable): the pixels, bottom row first, from malloc()
 */
static guint8 *
draw_parts(
	CraftClient         *self,
	CraftClientSceneFunc scene,
	gpointer             data,
	gint                 width,
	gint                 height,
	gint                 part
){
	CraftClientPhoto *p = self->photo;
	guint8 *all = malloc((gsize)width * (gsize)height * 4u);
	gint step = part - 2 * MARGIN;
	gint x;
	gint y;
	gint row;

	p->tiles = 0;
	for (y = 0; all != NULL && y < height; y += step)
		for (x = 0; all != NULL && x < width; x += step)
		{
			gint w = MIN(step, width - x);
			gint h = MIN(step, height - y);
			guint got;
			guint kept = 0;
			guint8 *px = NULL;

			/* y counts from the bottom, as the card does */
			p->part[0] = 2.0 * (x - MARGIN) / width - 1.0;
			p->part[1] = 2.0 * (x - MARGIN + part) / width - 1.0;
			p->part[2] = 2.0 * (y - MARGIN) / height - 1.0;
			p->part[3] = 2.0 * (y - MARGIN + part) / height - 1.0;
			got = draw_through(self, scene, data, part, part, height, 0.0f);
			if (got != 0)
				kept = keep(self, got, part, part);
			if (kept != 0)
			{
				px = rlReadTexturePixels(kept, part, part, RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
				rlUnloadTexture(kept);
			}
			if (px == NULL)
			{
				free(all);
				all = NULL;
				break;
			}
			for (row = 0; row < h; row++)
				memcpy(all + ((gsize)(y + row) * (gsize)width + (gsize)x) * 4u,
				       px + ((gsize)(MARGIN + row) * (gsize)part + MARGIN) * 4u, (gsize)w * 4u);
			free(px);
			p->tiles++;
		}
	p->part[0] = p->part[2] = -1.0;
	p->part[1] = p->part[3] = 1.0;
	return all;
}

/* the picture that was asked for, after the window has had this frame */
static void
take(
	CraftClient         *self,
	CraftClientSceneFunc scene,
	gpointer             data
){
	CraftClientPhoto *p = self->photo;
	g_autofree gchar *file = g_steal_pointer(&p->wanted_file);
	gint most = largest(p);
	gint width;
	gint height;
	gint part;
	guint got = 0;

	p->wanted = FALSE;
	p->tiles = 1;
	craft_client_photo_aspect(self, &width, &height);
	self->drawn_before = TRUE;
	/* 1. in one piece */
	if (MAX(width, height) <= most)
	{
		got = draw_through(self, scene, data, width, height, height, 0.0f);
		if (got != 0)
			p->taken = keep(self, got, width, height);
	}
	if (p->taken != 0)
	{
		p->taken_size[0] = width;
		p->taken_size[1] = height;
		p->taken_age = 0;
		g_free(p->taken_file);
		p->taken_file = g_steal_pointer(&file);
		g_clear_object(&p->taken_finish);
		p->taken_finish = craft_client_photo_copy_look(p->look, FALSE);
	}
	else
	{
		/* 2. in ever smaller ones */
		guint8 *px = NULL;

		for (part = MIN(most, 2048); px == NULL && part >= LEAST_PART; part /= 2)
			px = draw_parts(self, scene, data, width, height, part);
		if (px != NULL)
			craft_client_photo_write(self, px, width, height, TRUE, craft_client_photo_copy_look(p->look, FALSE), file);
		else
		{
			g_autofree gchar *why = g_strdup_printf("No picture: this graphics card has no room to draw %d x %d. Try a smaller size",
			                                        width, height);

			g_message("photo: %s", why);
			craft_client_photo_say(self, why);
		}
	}
	self->drawn_before = FALSE;
	/* the shutter */
	p->flash = 0.18;
}

/**
 * craft_client_photo_draw: (skip)
 * @self: a client in photo mode, everything of this frame worked out
 * @scene: draws the world into the target that is bound
 * @data: for @scene
 *
 * The world into the window, and into a file's picture when one is wanted.
 */
void
craft_client_photo_draw(
	CraftClient         *self,
	CraftClientSceneFunc scene,
	gpointer             data
){
	CraftClientPhoto *p = self->photo;
	gint x;
	gint y;
	gint w;
	gint h;
	guint got;

	read_taken(self);
	craft_client_photo_frame(self, &x, &y, &w, &h);
	got = draw_through(self, scene, data, w, h, h, GetFrameTime());
	if (got == 0 && p->aperture > 0.0f)
	{
		/* a card that cannot give the lens what it needs: without it, then */
		p->aperture = 0.0f;
		craft_client_photo_configure(self);
		craft_client_photo_say(self, "This graphics card cannot draw through a lens");
		got = draw_through(self, scene, data, w, h, h, GetFrameTime());
	}
	if (got != 0)
		show(self, got, x, y, w, h);
	else
		/* no targets at all: straight to the window */
		scene(self, data);
	if (self->trace != NULL)
		craft_client_trace_collect(self);
	if (p->wanted)
		take(self, scene, data);
}
