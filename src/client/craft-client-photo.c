/* craft-client-photo.c - photo mode: a camera that flies free of its player
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * self->photo is photo mode: there is one while it is open, and everything
 * it changes is in it.  The player, the settings and the window's own picture
 * are never touched, so leaving gives back exactly what was there, however it
 * comes about: the struct is freed.
 *
 *   - craft_client_eye() answers with the camera while it is open, so
 *     everything that is drawn, culled or lit by distance follows it.
 *   - craft_client_key_down() and _pressed() answer no: the player stands
 *     still, in the seat too, and is as easily hurt as before.
 *   - The server never hears of it.  Another hour is another sky, not another
 *     time.
 *
 * Where the camera may go is craft_client_photo_allows(): near its player,
 * not into anything solid, and only where a straight line from the player's
 * eye reaches it.  It sees what the player could see by leaning and turning,
 * not what is behind a wall or under the ground.
 *
 * docs/gameplay/photo-mode.org has the keys, the limits and what is not done.
 */

#include "librecraft-client.h"
#include "craft-client-private.h"
#include "craft-client-photo.h"

#include <math.h>
#include <string.h>

#define MIN_FOV     (8.0)
#define MAX_FOV     (110.0)
#define MAX_FOCUS   (500.0)
/* a jump of the player's eye in one frame that is no walk and no ride */
#define JUMP        (16.0)
#define NOTICE_TIME (6.0)
#define FLASH_TIME  (0.18)

/* f-numbers as lenses have them; 0 is a pinhole */
static const gfloat stops[] = { 0.0f, 16.0f, 11.0f, 8.0f, 5.6f, 4.0f, 2.8f, 2.0f, 1.4f, 1.0f };

static const struct { const gchar *name; const gchar *label; gint width; gint height; } sizes[] = {
	{ "window", "Window", 0, 0 }, { "1080p", "1920 x 1080", 1920, 1080 }, { "1440p", "2560 x 1440", 2560, 1440 },
	{ "4k", "3840 x 2160", 3840, 2160 }
};

static const gchar *const line_names[] = { "none", "thirds", "golden", "centre", "diagonals" };

static const gchar *const row_labels[CRAFT_PHOTO_N_ROWS] = {
	"Take the picture", "Size", "Zoom", "Roll", "Lens", "Focus", "Time of day", "Look", "Brightness", "Lines", "Yourself",
	"World", "Ray traced picture", "Reset", "Leave"
};

/* ── small things ────────────────────────────────────────────────────── */

/* which of sizes[] client.photo.size is */
static guint
size_index(
	CraftClient *self
){
	g_autofree gchar *name = craft_config_get_string(self->config, "client.photo.size");
	guint i;

	for (i = 0; i < G_N_ELEMENTS(sizes); i++)
		if (g_strcmp0(sizes[i].name, name) == 0)
			return i;
	return 0;
}

static guint
stop_index(
	gfloat aperture
){
	guint i;
	guint best = 0;

	for (i = 1; i < G_N_ELEMENTS(stops); i++)
		if (aperture > 0.0f && (best == 0 || fabsf(stops[i] - aperture) < fabsf(stops[best] - aperture)))
			best = i;
	return best;
}

/**
 * craft_client_photo_say: (skip)
 * @self: a client
 * @text: what became of a picture
 *
 * On the panel, or in the chat when photo mode is closed by now.
 */
void
craft_client_photo_say(
	CraftClient *self,
	const gchar *text
){
	CraftClientPhoto *p = self->photo;

	if (p == NULL || p->directed)
	{
		if (self->state == CRAFT_CLIENT_PLAYING)
			craft_client_add_chat(self, text);
		return;
	}
	g_free(p->notice);
	p->notice = g_strdup(text);
	p->notice_until = GetTime() + NOTICE_TIME;
}

/* ── opening and closing ─────────────────────────────────────────────── */

/* the camera, the lens and the look as they are when it opens */
static void
reset(
	CraftClient *self
){
	CraftClientPhoto *p = self->photo;
	gdouble dir[3];

	craft_client_player_eye(self, p->pos, dir);
	memcpy(p->anchor, p->pos, sizeof p->anchor);
	p->yaw = self->yaw;
	p->pitch = self->pitch;
	p->roll = 0.0;
	p->fov = CLAMP((gdouble)craft_config_get_int(self->config, "client.graphics.fov"), MIN_FOV, MAX_FOV);
	p->aperture = 0.0f;
	p->focus = 10.0;
	p->focus_auto = TRUE;
	p->hour = -1.0;
	p->lines = LRG_PHOTO_GRID_NONE;
	lrg_photo_look_reset(p->look);
	craft_client_photo_configure(self);
}

/**
 * craft_client_photo_forget_target: (skip)
 * @self: a client
 *
 * Nothing is aimed at or dug: no outline and no cracks in a picture.
 */
void
craft_client_photo_forget_target(
	CraftClient *self
){
	self->has_target = FALSE;
	self->rv_has_target = FALSE;
	self->looking_at = 0;
	self->digging = FALSE;
}

static void
open_camera(
	CraftClient *self,
	gboolean     directed
){
	CraftClientPhoto *p;

	if (self->photo != NULL || self->state != CRAFT_CLIENT_PLAYING || self->dead || self->window == NULL ||
	    self->inventory_open || self->board_open || self->book_open || self->research_open)
		return;
	p = g_new0(CraftClientPhoto, 1);
	self->photo = p;
	p->look = lrg_photo_look_new();
	p->speed = craft_config_get_double(self->config, "client.photo.speed");
	p->show_player = craft_config_get_boolean(self->config, "client.photo.show_player");
	p->freeze = craft_config_get_boolean(self->config, "client.photo.pause");
	p->panel = !directed;
	p->directed = directed;
	p->row = CRAFT_PHOTO_ROW_TAKE;
	p->fresh = TRUE;
	p->health = self->health;
	p->vehicle = self->vehicle;
	p->train = self->train;
	p->where = craft_dimension_at(self->pos[0], self->pos[2]);
	p->part[0] = p->part[2] = -1.0;
	p->part[1] = p->part[3] = 1.0;
	self->chat_open = FALSE;
	craft_client_photo_forget_target(self);
	reset(self);
}

/**
 * craft_client_photo_enter: (skip)
 * @self: a client
 *
 * Opens photo mode, the camera where the player's eye is.  Does nothing out
 * of a world, for the dead, or with a window open.
 */
void
craft_client_photo_enter(
	CraftClient *self
){
	open_camera(self, FALSE);
}

/**
 * craft_client_photo_lend: (skip)
 * @self: a client
 * @show_player: whether the player is in the picture
 *
 * The same camera for a cutscene (0.89): it moves @self->photo itself, every
 * frame, by rules of its own.  There is no panel, no key does anything, the
 * picture has the window's shape and the world goes on.
 * craft_client_photo_leave() closes it as it does the other.
 */
void
craft_client_photo_lend(
	CraftClient *self,
	gboolean     show_player
){
	open_camera(self, TRUE);
	if (self->photo == NULL || !self->photo->directed)
		return;
	self->photo->freeze = FALSE;
	self->photo->show_player = show_player;
}

/**
 * craft_client_photo_leave: (skip)
 * @self: a client
 * @why: (nullable): said in the chat, when the player did not ask for it
 *
 * Closes photo mode, if it is open.
 */
void
craft_client_photo_leave(
	CraftClient *self,
	const gchar *why
){
	CraftClientPhoto *p = self->photo;

	if (p == NULL)
		return;
	craft_client_photo_release(self);
	self->photo = NULL;
	g_clear_object(&p->look);
	g_free(p->notice);
	g_free(p->wanted_file);
	g_free(p->taken_file);
	g_free(p);
	if (why != NULL && self->state == CRAFT_CLIENT_PLAYING)
		craft_client_add_chat(self, why);
}

/**
 * craft_client_photo_broken: (skip)
 * @self: a client whose camera is away from its player
 *
 * What brings it back without being asked: being hurt or dying, a window the
 * server opened, getting into or out of a seat, being put somewhere else.
 * To be asked once a frame.
 *
 * Returns: (nullable): why it has to end now, for the chat
 */
const gchar *
craft_client_photo_broken(
	CraftClient *self
){
	CraftClientPhoto *p = self->photo;
	gdouble eye[3];
	gdouble dir[3];
	const gchar *why = NULL;

	craft_client_player_eye(self, eye, dir);
	if (self->dead)
		why = "Photo mode ended: you died";
	else if (self->health < p->health - 1e-6)
		why = "Photo mode ended: you were hurt";
	else if (self->inventory_open || self->board_open || self->book_open || self->research_open || self->chat_open || self->paused)
		why = "Photo mode ended";
	else if (self->vehicle != p->vehicle || self->train != p->train)
		why = "Photo mode ended: your ride did";
	else if (craft_dimension_at(self->pos[0], self->pos[2]) != p->where ||
	         fabs(eye[0] - p->anchor[0]) + fabs(eye[1] - p->anchor[1]) + fabs(eye[2] - p->anchor[2]) > JUMP)
		why = "Photo mode ended: you are somewhere else";
	p->health = MAX(p->health, self->health);
	/* (a cutscene's camera does not ride along: the player does) */
	if (p->directed)
		memcpy(p->anchor, eye, sizeof p->anchor);
	return why;
}

/* whether photo mode is closed now, by the above or because the world is gone */
static gboolean
ended(
	CraftClient *self
){
	const gchar *why;

	if (self->state != CRAFT_CLIENT_PLAYING)
	{
		craft_client_photo_leave(self, NULL);
		return TRUE;
	}
	why = craft_client_photo_broken(self);
	if (why == NULL)
		return FALSE;
	craft_client_photo_leave(self, why);
	return TRUE;
}

/* ── where the camera may be ─────────────────────────────────────────── */

/* a fluid one cannot see through: from inside it, or from under its surface,
 * the camera would look at what is hidden */
static gboolean
murky(
	CraftClient   *self,
	const gdouble *at
){
	guint16 fluid = lrg_voxel_fluid_at_point(self->world, at[0], at[1], at[2], NULL);

	return fluid != LRG_VOXEL_AIR && fluid != self->eye_fluid &&
	       fluid != lrg_voxel_block_registry_lookup(self->registry, "water");
}

/**
 * craft_client_photo_allows: (skip)
 * @self: a client
 * @eye: (array fixed-size=3): the player's eye
 * @pos: (array fixed-size=3): where the camera would be
 *
 * The rule that keeps photo mode from being a way to look behind walls:
 * @pos is within client.photo.distance of @eye, in a chunk that is there, at
 * least CRAFT_PHOTO_RADIUS from anything solid and not in oil or lava; and
 * nothing solid, window panes included, lies on the straight line between
 * the two.  Only the camper or the car the player is in does not count.
 *
 * Returns: whether the camera may be there
 */
gboolean
craft_client_photo_allows(
	CraftClient   *self,
	const gdouble *eye,
	const gdouble *pos
){
	gdouble feet[3];
	gdouble dir[3];
	gdouble far;
	gdouble at;
	CraftChunkPos c;
	LrgVoxelRayHit hit;
	guint k;

	for (k = 0; k < 3; k++)
		dir[k] = pos[k] - eye[k];
	far = sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
	if (!(far <= craft_config_get_double(self->config, "client.photo.distance") + 1e-6))
		return FALSE;
	/* what has not arrived reads as air */
	craft_chunk_pos_from_block((gint)floor(pos[0]), (gint)floor(pos[1]), (gint)floor(pos[2]), &c);
	if (!lrg_voxel_world_has_chunk(self->world, c.x, c.y, c.z) && pos[1] <= self->max_y)
		return FALSE;
	feet[0] = pos[0];
	feet[1] = pos[1] - CRAFT_PHOTO_RADIUS;
	feet[2] = pos[2];
	if (!lrg_voxel_world_box_is_clear_d(self->world, feet, CRAFT_PHOTO_RADIUS, 2.0 * CRAFT_PHOTO_RADIUS))
		return FALSE;
	if (far < 1e-6)
		return TRUE;
	for (k = 0; k < 3; k++)
		dir[k] /= far;
	if (lrg_voxel_world_raycast(self->world, LRG_VOXEL_RAY_COLLIDABLE, eye[0], eye[1], eye[2], dir[0], dir[1], dir[2], far, &hit) ||
	    craft_client_rv_blocks(self, eye, dir, far))
		return FALSE;
	for (at = MIN(0.5, far); ; at = MIN(at + 0.5, far))
	{
		const gdouble here[3] = { eye[0] + dir[0] * at, eye[1] + dir[1] * at, eye[2] + dir[2] * at };

		if (murky(self, here))
			return FALSE;
		if (at >= far)
			return TRUE;
	}
}

/* the camera to @want when it may be there */
static gboolean
go(
	CraftClient   *self,
	const gdouble *eye,
	const gdouble *want
){
	gdouble limit = craft_config_get_double(self->config, "client.photo.distance");
	gdouble at[3];
	gdouble far = 0.0;
	guint k;

	for (k = 0; k < 3; k++)
		far += (want[k] - eye[k]) * (want[k] - eye[k]);
	far = sqrt(far);
	/* at the end of its line it slides round the player */
	for (k = 0; k < 3; k++)
		at[k] = (far > limit) ? eye[k] + (want[k] - eye[k]) * limit / far : want[k];
	if (!craft_client_photo_allows(self, eye, at))
		return FALSE;
	memcpy(self->photo->pos, at, sizeof at);
	return TRUE;
}

/*
 * pull_in:
 *
 * The camera is where it may no longer be (a door closed, its player was
 * carried behind a corner): along the line to the player, to the farthest
 * place short of what is in the way.  The eye itself is always allowed: the
 * player sees that much without a camera.
 */
static void
pull_in(
	CraftClient   *self,
	const gdouble *eye
){
	CraftClientPhoto *p = self->photo;
	gdouble way[3];
	gdouble good[3];
	gdouble far = 0.0;
	gdouble at;
	guint k;

	for (k = 0; k < 3; k++)
	{
		way[k] = p->pos[k] - eye[k];
		far += way[k] * way[k];
	}
	far = sqrt(far);
	memcpy(good, eye, sizeof good);
	for (at = 0.1; at < far; at += 0.1)
	{
		gdouble here[3];

		for (k = 0; k < 3; k++)
			here[k] = eye[k] + way[k] / far * at;
		if (!craft_client_photo_allows(self, eye, here))
		{
			/* right at the eye a wall may be nearer than the camera is wide */
			if (at < 0.5)
				continue;
			break;
		}
		memcpy(good, here, sizeof good);
	}
	memcpy(p->pos, good, sizeof good);
}

/**
 * craft_client_photo_move: (skip)
 * @self: a client in photo mode
 * @motion: (array fixed-size=3): the way it would go, blocks
 *
 * Moves the camera as far as it may, in steps shorter than anything is
 * thick; along a wall it slides.
 */
void
craft_client_photo_move(
	CraftClient   *self,
	const gdouble *motion
){
	CraftClientPhoto *p = self->photo;
	gdouble eye[3];
	gdouble dir[3];
	gdouble len = sqrt(motion[0] * motion[0] + motion[1] * motion[1] + motion[2] * motion[2]);
	guint steps = (guint)CLAMP(ceil(len / 0.2), 1.0, 1000.0);
	guint i;
	guint k;

	if (!(len > 0.0))
		return;
	craft_client_player_eye(self, eye, dir);
	for (i = 0; i < steps; i++)
	{
		gdouble want[3];

		for (k = 0; k < 3; k++)
			want[k] = p->pos[k] + motion[k] / steps;
		if (go(self, eye, want))
			continue;
		for (k = 0; k < 3; k++)
		{
			memcpy(want, p->pos, sizeof want);
			want[k] += motion[k] / steps;
			(void)go(self, eye, want);
		}
	}
}

/* ── what the rest of the client asks ────────────────────────────────── */

/* the camera's own directions: ahead, to the right, up, rolled */
static void
axes(
	const CraftClientPhoto *p,
	gdouble                *dir,
	gdouble                *right,
	gdouble                *up
){
	gdouble yaw = p->yaw * G_PI / 180.0;
	gdouble pitch = p->pitch * G_PI / 180.0;
	gdouble roll = p->roll * G_PI / 180.0;
	gdouble r[3];
	gdouble u[3];
	guint k;

	dir[0] = -sin(yaw) * cos(pitch);
	dir[1] = sin(pitch);
	dir[2] = -cos(yaw) * cos(pitch);
	r[0] = cos(yaw);
	r[1] = 0.0;
	r[2] = -sin(yaw);
	u[0] = r[1] * dir[2] - r[2] * dir[1];
	u[1] = r[2] * dir[0] - r[0] * dir[2];
	u[2] = r[0] * dir[1] - r[1] * dir[0];
	/* rolled clockwise as the camera sees it */
	for (k = 0; k < 3; k++)
	{
		if (right != NULL)
			right[k] = r[k] * cos(roll) - u[k] * sin(roll);
		if (up != NULL)
			up[k] = u[k] * cos(roll) + r[k] * sin(roll);
	}
}

/**
 * craft_client_photo_eye: (skip)
 * @self: a client
 * @eye: (out) (array fixed-size=3): the camera
 * @dir: (out) (array fixed-size=3): where it looks
 *
 * Returns: %FALSE, and nothing written, with photo mode closed
 */
gboolean
craft_client_photo_eye(
	CraftClient *self,
	gdouble     *eye,
	gdouble     *dir
){
	if (self->photo == NULL)
		return FALSE;
	memcpy(eye, self->photo->pos, 3 * sizeof(gdouble));
	axes(self->photo, dir, NULL, NULL);
	return TRUE;
}

/**
 * craft_client_photo_lens: (skip)
 * @self: a client
 * @up: (out) (array fixed-size=3): what is up in the picture
 * @fov: (out): degrees from its top to its bottom
 * @aspect: (out) (optional): its width over its height
 *
 * The camera's, or with photo mode closed the player's.
 */
void
craft_client_photo_lens(
	CraftClient *self,
	gfloat      *up,
	gfloat      *fov,
	gfloat      *aspect
){
	if (self->photo == NULL)
	{
		up[0] = up[2] = 0.0f;
		up[1] = 1.0f;
		*fov = (gfloat)craft_config_get_int(self->config, "client.graphics.fov");
		if (aspect != NULL)
			*aspect = (gfloat)self->width / (gfloat)MAX(self->height, 1);
	}
	else
	{
		gdouble dir[3];
		gdouble u[3];
		gint w;
		gint h;
		guint k;

		axes(self->photo, dir, NULL, u);
		for (k = 0; k < 3; k++)
			up[k] = (gfloat)u[k];
		*fov = (gfloat)self->photo->fov;
		craft_client_photo_aspect(self, &w, &h);
		if (aspect != NULL)
			*aspect = (gfloat)w / (gfloat)h;
	}
}

/**
 * craft_client_photo_zoom: (skip)
 * @self: a client
 *
 * How much larger things are seen than through the player's own eye: how far
 * away a model may be before a simpler one will do.
 *
 * Returns: 1 or more
 */
gdouble
craft_client_photo_zoom(
	CraftClient *self
){
	gdouble own = (gdouble)craft_config_get_int(self->config, "client.graphics.fov");

	if (self->photo == NULL)
		return MAX(self->zoom, 1.0);
	return MAX(tan(own * G_PI / 360.0) / tan(self->photo->fov * G_PI / 360.0), 1.0);
}

/**
 * craft_client_photo_hour: (skip)
 * @self: a client
 * @hour: the world's hour, 0 .. 24
 *
 * Returns: the hour the sky is drawn at
 */
gdouble
craft_client_photo_hour(
	CraftClient *self,
	gdouble      hour
){
	return (self->photo != NULL && self->photo->hour >= 0.0) ? self->photo->hour : hour;
}

/**
 * craft_client_photo_sees_player: (skip)
 * @self: a client
 *
 * Returns: whether the player is drawn: wanted in the picture, and seen from
 *   a camera that is outside of them
 */
gboolean
craft_client_photo_sees_player(
	CraftClient *self
){
	if (self->photo == NULL)
		return craft_client_chase_active(self);
	return self->photo->show_player && craft_client_photo_outside(self);
}

/**
 * craft_client_photo_outside: (skip)
 * @self: a client
 *
 * Returns: whether the picture is seen from outside the player: then the cab
 *   round them is drawn as well
 */
gboolean
craft_client_photo_outside(
	CraftClient *self
){
	const CraftClientPhoto *p = self->photo;

	if (p == NULL)
		return craft_client_chase_active(self);
	return fabs(p->pos[0] - self->pos[0]) > 0.55 || fabs(p->pos[2] - self->pos[2]) > 0.55 ||
	       p->pos[1] < self->pos[1] - 0.2 || p->pos[1] > self->pos[1] + 2.1;
}

/**
 * craft_client_photo_wants_pointer: (skip)
 * @self: a client
 *
 * Returns: whether the mouse is a pointer on the panel now
 */
gboolean
craft_client_photo_wants_pointer(
	CraftClient *self
){
	return self->photo != NULL && self->photo->pointer && self->photo->panel;
}

/**
 * craft_client_photo_pauses: (skip)
 * @self: a client
 *
 * Returns: whether photo mode asks for the world to stand still
 */
gboolean
craft_client_photo_pauses(
	CraftClient *self
){
	return self->photo != NULL && self->photo->freeze;
}

/**
 * craft_client_photo_busy: (skip)
 * @self: a client
 *
 * Returns: whether a scripted run has to wait: for --photo, or for a picture
 *   that is still being made
 */
gboolean
craft_client_photo_busy(
	CraftClient *self
){
	return self->photo_script != NULL || self->trace != NULL || (self->photo_files != NULL && self->photo_files->len > 0) ||
	       craft_client_photo_taking(self);
}

/**
 * craft_client_photo_taking: (skip)
 * @self: a client
 *
 * Returns: whether a picture was asked for that the graphics card has not
 *   given back yet: until then no other can be taken
 */
gboolean
craft_client_photo_taking(
	CraftClient *self
){
	return self->photo != NULL && (self->photo->wanted || self->photo->taken != 0);
}

/**
 * craft_client_photo_aspect: (skip)
 * @self: a client in photo mode
 * @width: (out): the pictures' width in pixels
 * @height: (out): their height
 */
void
craft_client_photo_aspect(
	CraftClient *self,
	gint        *width,
	gint        *height
){
	/* a film is as large as the screen */
	guint i = (self->photo != NULL && self->photo->directed) ? 0 : size_index(self);

	*width = (sizes[i].width > 0) ? sizes[i].width : MAX(self->width, 1);
	*height = (sizes[i].height > 0) ? sizes[i].height : MAX(self->height, 1);
}

/**
 * craft_client_photo_frame: (skip)
 * @self: a client in photo mode
 * @x: (out): left
 * @y: (out): top
 * @width: (out): width
 * @height: (out): height
 *
 * The part of the window the picture fills: all of it, but for bars where
 * the picture has another shape.  What is in it is what will be in the file.
 */
void
craft_client_photo_frame(
	CraftClient *self,
	gint        *x,
	gint        *y,
	gint        *width,
	gint        *height
){
	gint w;
	gint h;

	craft_client_photo_aspect(self, &w, &h);
	*width = MAX(self->width, 1);
	*height = MAX(self->height, 1);
	if ((gint64)w * *height > (gint64)h * *width)
		*height = MAX((gint)((gint64)*width * h / w), 1);
	else
		*width = MAX((gint)((gint64)*height * w / h), 1);
	*x = (self->width - *width) / 2;
	*y = (self->height - *height) / 2;
}

/* ── focus ───────────────────────────────────────────────────────────── */

/* how far along the ray someone at @feet is hit, or @best */
static gdouble
hits_someone(
	const gdouble *eye,
	const gdouble *dir,
	const gdouble *feet,
	gdouble        radius,
	gdouble        height,
	gdouble        best
){
	gdouble at[3];
	gdouble flat = sqrt(dir[0] * dir[0] + dir[2] * dir[2]);
	gdouble along;

	if (flat < 1e-3)
		return best;
	/* where the ray passes closest, seen from above, and how high it is there */
	along = ((feet[0] - eye[0]) * dir[0] + (feet[2] - eye[2]) * dir[2]) / (flat * flat);
	at[0] = eye[0] + dir[0] * along - feet[0];
	at[1] = eye[1] + dir[1] * along - feet[1];
	at[2] = eye[2] + dir[2] * along - feet[2];
	if (along <= 0.1 || along >= best || at[0] * at[0] + at[2] * at[2] > radius * radius || at[1] < 0.0 || at[1] > height)
		return best;
	return along;
}

/* how far away what is in the middle of the picture is */
static gdouble
measure(
	CraftClient *self
){
	CraftClientPhoto *p = self->photo;
	gdouble dir[3];
	gdouble best = MAX_FOCUS;
	LrgVoxelRayHit hit;
	GHashTableIter iter;
	gpointer v;
	guint id;

	axes(p, dir, NULL, NULL);
	if (lrg_voxel_world_raycast(self->world, LRG_VOXEL_RAY_VISIBLE, p->pos[0], p->pos[1], p->pos[2], dir[0], dir[1], dir[2], best, &hit))
		best = hit.distance;
	if (craft_client_rv_aim(self, p->pos, dir, best, &hit, &id))
		best = hit.distance;
	g_hash_table_iter_init(&iter, self->players);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		best = hits_someone(p->pos, dir, ((CraftRemotePlayer *)v)->pos, 0.45, 1.9, best);
	g_hash_table_iter_init(&iter, self->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftClientEntity *e = v;
		gdouble hw;
		gdouble h;
		const CraftVehicleSpec *spec = craft_client_vehicle_spec(self, e);

		craft_client_creature_size(e->kind, &hw, &h);
		if (spec != NULL)
		{
			hw = spec->half_width;
			h = spec->height;
		}
		best = hits_someone(p->pos, dir, e->pos, hw, h, best);
	}
	if (craft_client_photo_sees_player(self))
		best = hits_someone(p->pos, dir, self->pos, 0.45, 1.9, best);
	return CLAMP(best, 0.2, MAX_FOCUS);
}

/* ── the controls ────────────────────────────────────────────────────── */

/**
 * craft_client_photo_change: (skip)
 * @self: a client in photo mode
 * @row: a control
 * @by: steps up, or down below 0
 *
 * What the arrows, the d-pad and a click on either side of a value do.
 */
void
craft_client_photo_change(
	CraftClient  *self,
	CraftPhotoRow row,
	gint          by
){
	CraftClientPhoto *p = self->photo;

	switch (row)
	{
	case CRAFT_PHOTO_ROW_SIZE:
		{
			guint n = G_N_ELEMENTS(sizes);

			craft_config_set_string(self->config, "client.photo.size",
			                        sizes[(size_index(self) + n + (guint)(by % (gint)n + (gint)n)) % n].name, NULL);
			break;
		}
	case CRAFT_PHOTO_ROW_ZOOM:
		/* the same step looks the same at both ends */
		p->fov = CLAMP(p->fov * pow(0.95, by), MIN_FOV, MAX_FOV);
		break;
	case CRAFT_PHOTO_ROW_ROLL:
		p->roll = CLAMP(p->roll + by, -180.0, 180.0);
		break;
	case CRAFT_PHOTO_ROW_LENS:
		p->aperture = stops[CLAMP((gint)stop_index(p->aperture) + by, 0, (gint)G_N_ELEMENTS(stops) - 1)];
		break;
	case CRAFT_PHOTO_ROW_FOCUS:
		p->focus_auto = FALSE;
		p->focus = CLAMP(p->focus * pow(1.06, by), 0.2, MAX_FOCUS);
		break;
	case CRAFT_PHOTO_ROW_HOUR:
		if (p->hour < 0.0)
			p->hour = floor(fmod(self->world_time / 1000.0 + 6.0, 24.0) * 4.0) / 4.0;
		p->hour = fmod(p->hour + 0.25 * by + 24.0 * 100.0, 24.0);
		break;
	case CRAFT_PHOTO_ROW_LOOK:
		{
			gfloat exposure = lrg_photo_look_get_exposure(p->look);
			LrgPhotoLook *was = lrg_photo_look_new_for_preset(lrg_photo_look_get_preset(p->look));
			gfloat own = exposure - lrg_photo_look_get_exposure(was);
			gint to = ((gint)lrg_photo_look_get_preset(p->look) + by) % LRG_PHOTO_PRESET_COUNT;

			/* the brightness is the player's, on top of the look's */
			g_object_unref(was);
			lrg_photo_look_apply_preset(p->look, (LrgPhotoPreset)((to + LRG_PHOTO_PRESET_COUNT) % LRG_PHOTO_PRESET_COUNT));
			lrg_photo_look_set_exposure(p->look, lrg_photo_look_get_exposure(p->look) + own);
			break;
		}
	case CRAFT_PHOTO_ROW_EXPOSURE:
		lrg_photo_look_set_exposure(p->look, lrg_photo_look_get_exposure(p->look) + 0.1f * (gfloat)by);
		break;
	case CRAFT_PHOTO_ROW_LINES:
		p->lines = (LrgPhotoGrid)(((gint)p->lines + by % 5 + 5) % 5);
		break;
	case CRAFT_PHOTO_ROW_PLAYER:
		p->show_player = !p->show_player;
		craft_config_set_boolean(self->config, "client.photo.show_player", p->show_player, NULL);
		break;
	case CRAFT_PHOTO_ROW_WORLD:
		p->freeze = !p->freeze;
		break;
	default:
		return;
	}
	craft_client_photo_configure(self);
}

/**
 * craft_client_photo_activate: (skip)
 * @self: a client in photo mode; it may be closed afterwards
 * @row: a control
 *
 * What Enter, the pad's button and a click on its name do.
 */
void
craft_client_photo_activate(
	CraftClient  *self,
	CraftPhotoRow row
){
	CraftClientPhoto *p = self->photo;

	switch (row)
	{
	case CRAFT_PHOTO_ROW_TAKE:
		craft_client_audio_play_named(self, "camera_shutter", self->photo->pos, 1.0);
		craft_client_photo_take(self, NULL);
		break;
	case CRAFT_PHOTO_ROW_FOCUS:
		/* on the middle and there it stays; once more, and it follows again */
		p->focus_auto = !p->focus_auto;
		p->focus = measure(self);
		break;
	case CRAFT_PHOTO_ROW_HOUR:
		p->hour = -1.0;
		break;
	case CRAFT_PHOTO_ROW_TRACE:
		if (self->trace != NULL)
			craft_client_trace_cancel(self);
		else
			craft_client_trace_start(self, NULL);
		break;
	case CRAFT_PHOTO_ROW_RESET:
		reset(self);
		break;
	case CRAFT_PHOTO_ROW_LEAVE:
		craft_client_photo_leave(self, NULL);
		break;
	default:
		craft_client_photo_change(self, row, 1);
		break;
	}
}

/* what a control is set to */
static gchar *
value_of(
	CraftClient  *self,
	CraftPhotoRow row
){
	const CraftClientPhoto *p = self->photo;

	switch (row)
	{
	case CRAFT_PHOTO_ROW_SIZE:
		return g_strdup(sizes[size_index(self)].label);
	case CRAFT_PHOTO_ROW_ZOOM:
		return g_strdup_printf("%.0f mm", 12.0 / tan(p->fov * G_PI / 360.0));
	case CRAFT_PHOTO_ROW_ROLL:
		return g_strdup_printf("%.0f degrees", p->roll);
	case CRAFT_PHOTO_ROW_LENS:
		return p->aperture > 0.0f ? g_strdup_printf("f/%.3g", p->aperture) : g_strdup("all sharp");
	case CRAFT_PHOTO_ROW_FOCUS:
		if (p->aperture <= 0.0f)
			return g_strdup("-");
		return g_strdup_printf(p->focus >= MAX_FOCUS ? "%sfar" : "%s%.1f m", p->focus_auto ? "middle, " : "", p->focus);
	case CRAFT_PHOTO_ROW_HOUR:
		if (p->hour < 0.0)
			return g_strdup("as it is");
		return g_strdup_printf("%02d:%02d", (gint)p->hour, (gint)(fmod(p->hour, 1.0) * 60.0 + 0.5) % 60);
	case CRAFT_PHOTO_ROW_LOOK:
		return g_strdup(lrg_photo_preset_get_label(lrg_photo_look_get_preset(p->look)));
	case CRAFT_PHOTO_ROW_EXPOSURE:
		return g_strdup_printf("%+.1f", lrg_photo_look_get_exposure(p->look));
	case CRAFT_PHOTO_ROW_LINES:
		return g_strdup(line_names[p->lines]);
	case CRAFT_PHOTO_ROW_PLAYER:
		return g_strdup(p->show_player ? "in the picture" : "hidden");
	case CRAFT_PHOTO_ROW_WORLD:
		return g_strdup(self->integrated == NULL ? "goes on" : !p->freeze ? "goes on" :
		                craft_client_world_paused(self) ? "stands still" : "goes on (others play)");
	case CRAFT_PHOTO_ROW_TRACE:
		return (self->trace != NULL) ? g_strdup_printf("%.0f %%: stop", craft_client_trace_progress(self) * 100.0) : g_strdup("start");
	default:
		return NULL;
	}
}

/* whether left and right change it, or only a press does something */
static gboolean
has_steps(
	CraftPhotoRow row
){
	return row != CRAFT_PHOTO_ROW_TAKE && row != CRAFT_PHOTO_ROW_TRACE && row != CRAFT_PHOTO_ROW_RESET && row != CRAFT_PHOTO_ROW_LEAVE;
}

/* an arrow key, once and again while it is held */
static gboolean
arrow(
	gint key
){
	return IsKeyPressed(key) || IsKeyPressedRepeat(key);
}

/* turning and rolling: the mouse, the right stick, a Valve pad's gyro */
static void
turn(
	CraftClient *self,
	gdouble      dt
){
	CraftClientPhoto *p = self->photo;
	/* the closer it looks the finer it turns */
	gdouble fine = p->fov / 75.0;
	gdouble pad_turn[2];
	gdouble turned[2] = { 0.0, 0.0 };
	gdouble roll = p->roll * G_PI / 180.0;

	if (self->cursor_locked && self->look_settle > 0)
	{
		self->look_settle--;
		(void)GetMouseDelta();
	}
	else if (self->cursor_locked && !self->view_forced)
	{
		Vector2 md = GetMouseDelta();

		turned[0] = md.x * 0.12 * self->sensitivity;
		turned[1] = (self->invert_y ? md.y : -md.y) * 0.12 * self->sensitivity;
	}
	craft_pad_look(self->pad, &pad_turn[0], &pad_turn[1]);
	turned[0] += pad_turn[0];
	turned[1] += pad_turn[1];
	if (craft_pad_connected(self->pad))
	{
		gdouble speed = craft_config_get_double(self->config, "client.controls.pad.look_speed") * dt;
		gdouble rx;
		gdouble ry;

		craft_pad_stick(self->pad, TRUE, &rx, &ry);
		turned[0] += rx * fabs(rx) * speed;
		turned[1] += (craft_config_get_boolean(self->config, "client.controls.pad.invert_y") ? ry : -ry) * fabs(ry) * speed;
	}
	/* to the right is to the right of the picture, however it is rolled */
	p->yaw = fmod(p->yaw - (turned[0] * cos(roll) + turned[1] * sin(roll)) * fine + 360.0, 360.0);
	p->pitch = CLAMP(p->pitch + (turned[1] * cos(roll) - turned[0] * sin(roll)) * fine, -89.9, 89.9);
	roll = ((IsKeyDown(KEY_E) || craft_pad_nav_down(self->pad, CRAFT_PAD_NAV_NEXT)) ? 1.0 : 0.0) -
	       ((IsKeyDown(KEY_Q) || craft_pad_nav_down(self->pad, CRAFT_PAD_NAV_PREV)) ? 1.0 : 0.0);
	if (roll != 0.0)
		p->roll = CLAMP(p->roll + roll * 30.0 * dt, -180.0, 180.0);
}

/* flying: the walking keys and the left stick, along where it looks */
static void
fly(
	CraftClient *self,
	gdouble      dt
){
	CraftClientPhoto *p = self->photo;
	gdouble dir[3];
	gdouble right[3];
	gdouble ahead;
	gdouble aside;
	gdouble up;
	gdouble speed = p->speed;
	gdouble way[3];
	gdouble len = 0.0;
	gdouble sx = 0.0;
	gdouble sy = 0.0;
	guint k;

	ahead = (craft_client_key_held(self, CRAFT_KEY_FORWARD) ? 1.0 : 0.0) - (craft_client_key_held(self, CRAFT_KEY_BACK) ? 1.0 : 0.0);
	aside = (craft_client_key_held(self, CRAFT_KEY_RIGHT) ? 1.0 : 0.0) - (craft_client_key_held(self, CRAFT_KEY_LEFT) ? 1.0 : 0.0);
	/* the pad's jump and sneak are the panel's buttons: its triggers go up and down */
	up = (IsKeyDown(self->keys[CRAFT_KEY_JUMP]) || craft_pad_nav_down(self->pad, CRAFT_PAD_NAV_QUICK) ? 1.0 : 0.0) -
	     (IsKeyDown(self->keys[CRAFT_KEY_SNEAK]) || craft_pad_nav_down(self->pad, CRAFT_PAD_NAV_TURN) ? 1.0 : 0.0);
	if (craft_pad_connected(self->pad))
	{
		/* as far as it is pushed, slow near the middle */
		craft_pad_stick(self->pad, FALSE, &sx, &sy);
		if (sx != 0.0 || sy != 0.0)
		{
			ahead = -sy * fabs(sy);
			aside = sx * fabs(sx);
		}
	}
	if (craft_client_key_held(self, CRAFT_KEY_SPRINT))
		speed *= 3.0;
	if (IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT))
		speed *= 0.25;
	axes(p, dir, right, NULL);
	for (k = 0; k < 3; k++)
	{
		way[k] = dir[k] * ahead + right[k] * aside + (k == 1 ? up : 0.0);
		len += way[k] * way[k];
	}
	len = MAX(sqrt(len), 1.0);
	for (k = 0; k < 3; k++)
		way[k] = way[k] / len * speed * dt;
	craft_client_photo_move(self, way);
}

/* the panel by keys and by pad; its mouse is in the drawing */
static void
work_panel(
	CraftClient *self
){
	CraftClientPhoto *p = self->photo;
	gfloat wheel = GetMouseWheelMove();
	gint by;

	if (arrow(KEY_DOWN) || craft_ui_pad_fired(CRAFT_PAD_NAV_DOWN))
		p->row = (p->row + 1) % CRAFT_PHOTO_N_ROWS;
	if (arrow(KEY_UP) || craft_ui_pad_fired(CRAFT_PAD_NAV_UP))
		p->row = (p->row + CRAFT_PHOTO_N_ROWS - 1) % CRAFT_PHOTO_N_ROWS;
	by = ((arrow(KEY_RIGHT) || craft_ui_pad_fired(CRAFT_PAD_NAV_RIGHT)) ? 1 : 0) -
	     ((arrow(KEY_LEFT) || craft_ui_pad_fired(CRAFT_PAD_NAV_LEFT)) ? 1 : 0);
	if (by != 0 && has_steps((CraftPhotoRow)p->row))
		craft_client_photo_change(self, (CraftPhotoRow)p->row, by);
	if (wheel != 0.0f)
		craft_client_photo_change(self, CRAFT_PHOTO_ROW_ZOOM, wheel > 0.0f ? 1 : -1);
	if (IsKeyPressed(KEY_F) || (craft_ui_pad_mode() && craft_client_key_hit(self, CRAFT_KEY_ZOOM)))
		craft_client_photo_activate(self, CRAFT_PHOTO_ROW_FOCUS);
	if (IsKeyPressed(KEY_G))
		craft_client_photo_change(self, CRAFT_PHOTO_ROW_LINES, 1);
	if (IsKeyPressed(KEY_H) || craft_ui_pad_edge(CRAFT_PAD_NAV_ALT))
		p->panel = !p->panel;
	if (IsKeyPressed(KEY_TAB))
	{
		p->pointer = !p->pointer || !p->panel;
		p->panel |= p->pointer;
	}
	if (craft_client_key_hit(self, CRAFT_KEY_SCREENSHOT) || craft_ui_pad_edge(CRAFT_PAD_NAV_SHIFT))
		craft_client_photo_take(self, NULL);
	/* last: it may close photo mode.  A row nobody sees is not pressed: then
	 * the button takes the picture */
	if (IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_KP_ENTER) || craft_ui_pad_edge(CRAFT_PAD_NAV_ACCEPT))
		craft_client_photo_activate(self, p->panel ? (CraftPhotoRow)p->row : CRAFT_PHOTO_ROW_TAKE);
}

/**
 * craft_client_photo_update: (skip)
 * @self: a client, its player moved for this frame
 * @dt: seconds since the last frame
 *
 * Pictures that got ready, what closes photo mode, the camera and its
 * controls.  Does nothing much with photo mode closed.
 */
void
craft_client_photo_update(
	CraftClient *self,
	gdouble      dt
){
	CraftClientPhoto *p;
	gdouble eye[3];
	gdouble dir[3];
	guint k;

	craft_client_photo_files_poll(self);
	craft_client_trace_poll(self);
	/* --photo: when the --exec lines are done and their world is drawn */
	if (self->photo_script != NULL && self->state == CRAFT_CLIENT_PLAYING && self->pending_commands->len == 0 &&
	    GetTime() >= self->pending_resume && self->frames_playing >= self->shot_from + MAX(self->shot_settle, 30u) &&
	    (lrg_voxel_renderer_is_meshing_idle(self->renderer) || self->frames_playing >= self->shot_from + 3 * MAX(self->shot_settle, 30u)))
	{
		g_autofree gchar *script = g_steal_pointer(&self->photo_script);

		craft_client_photo_run(self, script);
		self->shot_from = self->frames_playing;
	}
	p = self->photo;
	/* (0.89) a cutscene has its own way of all this */
	if (p == NULL || p->directed || ended(self))
		return;
	dt = MIN(dt, 0.1);

	/* 1. along with its player: a train goes on, water carries */
	craft_client_player_eye(self, eye, dir);
	for (k = 0; k < 3; k++)
	{
		p->pos[k] += eye[k] - p->anchor[k];
		p->anchor[k] = eye[k];
	}
	if (!craft_client_photo_allows(self, eye, p->pos))
		pull_in(self, eye);
	/* campers and cars show their inside to whoever is in it: the camera,
	 * also while the world stands still and nobody else asks */
	if (craft_client_world_paused(self))
		craft_client_rv_frame(self, FALSE);

	/* 2. the controls, not with the key that opened it */
	if (p->fresh)
		p->fresh = FALSE;
	else
	{
		if (IsKeyPressed(KEY_ESCAPE) || craft_client_key_hit(self, CRAFT_KEY_PHOTO) || craft_ui_pad_edge(CRAFT_PAD_NAV_BACK) ||
		    craft_ui_pad_edge(CRAFT_PAD_NAV_MENU))
		{
			craft_client_photo_leave(self, NULL);
			return;
		}
		turn(self, dt);
		fly(self, dt);
		work_panel(self);
		if (self->photo == NULL)
			return;
	}

	/* 3. what follows from it */
	if (p->focus_auto && p->aperture > 0.0f)
	{
		/* a lens turns, it does not jump */
		gdouble want = measure(self);

		p->focus = (self->view_forced) ? want : p->focus * pow(want / p->focus, 1.0 - exp(-12.0 * dt));
	}
	p->flash = MAX(0.0, p->flash - dt);
}

/* ── scripts ─────────────────────────────────────────────────────────── */

/* numbers with spaces between them; how many there were */
static guint
numbers(
	const gchar *text,
	gdouble     *out,
	guint        most
){
	guint n = 0;

	while (n < most)
	{
		gchar *end;

		out[n] = g_ascii_strtod(text, &end);
		if (end == text || !isfinite(out[n]))
			break;
		text = end;
		n++;
	}
	return n;
}

static gint
index_of(
	const gchar *const *names,
	guint               n,
	const gchar        *name
){
	guint i;

	for (i = 0; i < n; i++)
		if (g_ascii_strcasecmp(names[i], name) == 0)
			return (gint)i;
	return -1;
}

/* one word of a script; FALSE: it makes no sense */
static gboolean
run_word(
	CraftClient *self,
	const gchar *word,
	const gchar *value
){
	CraftClientPhoto *p = self->photo;
	gdouble v[3];
	guint n = numbers(value, v, 3);
	gboolean on = g_strcmp0(value, "on") == 0;

	if (strcmp(word, "at") == 0 && n == 3)
	{
		gdouble eye[3];
		gdouble dir[3];

		/* no rule is different for a script */
		craft_client_player_eye(self, eye, dir);
		memcpy(p->pos, v, sizeof v);
		if (!craft_client_photo_allows(self, eye, p->pos))
		{
			pull_in(self, eye);
			g_message("photo: the camera may not be at %s; it is at %.2f %.2f %.2f", value, p->pos[0], p->pos[1], p->pos[2]);
		}
	}
	else if (strcmp(word, "look") == 0 && n == 2)
	{
		p->yaw = fmod(v[0] + 720.0, 360.0);
		p->pitch = CLAMP(v[1], -89.9, 89.9);
	}
	else if (strcmp(word, "face") == 0 && n == 3)
	{
		gdouble d[3] = { v[0] - p->pos[0], v[1] - p->pos[1], v[2] - p->pos[2] };

		p->yaw = fmod(atan2(-d[0], -d[2]) * 180.0 / G_PI + 360.0, 360.0);
		p->pitch = CLAMP(atan2(d[1], sqrt(d[0] * d[0] + d[2] * d[2])) * 180.0 / G_PI, -89.9, 89.9);
	}
	else if (strcmp(word, "roll") == 0 && n == 1)
		p->roll = CLAMP(v[0], -180.0, 180.0);
	else if (strcmp(word, "fov") == 0 && n == 1)
		p->fov = CLAMP(v[0], MIN_FOV, MAX_FOV);
	else if (strcmp(word, "lens") == 0 && n == 1)
		p->aperture = (v[0] > 0.0) ? (gfloat)CLAMP(v[0], 1.0, 32.0) : 0.0f;
	else if (strcmp(word, "focus") == 0 && (n == 1 || strcmp(value, "auto") == 0))
	{
		p->focus_auto = n == 0;
		if (n == 1)
			p->focus = CLAMP(v[0], 0.2, MAX_FOCUS);
	}
	else if (strcmp(word, "hour") == 0 && (n == 1 || strcmp(value, "world") == 0))
		p->hour = (n == 1) ? fmod(CLAMP(v[0], 0.0, 24.0), 24.0) : -1.0;
	else if (strcmp(word, "style") == 0)
	{
		guint i;

		for (i = 0; i < LRG_PHOTO_PRESET_COUNT; i++)
			if (g_ascii_strcasecmp(lrg_photo_preset_get_label((LrgPhotoPreset)i), value) == 0)
				break;
		if (i == LRG_PHOTO_PRESET_COUNT)
			return FALSE;
		lrg_photo_look_apply_preset(p->look, (LrgPhotoPreset)i);
	}
	else if (strcmp(word, "brightness") == 0 && n == 1)
		lrg_photo_look_set_exposure(p->look, (gfloat)v[0]);
	else if (strcmp(word, "lines") == 0 && index_of(line_names, G_N_ELEMENTS(line_names), value) >= 0)
		p->lines = (LrgPhotoGrid)index_of(line_names, G_N_ELEMENTS(line_names), value);
	else if (strcmp(word, "size") == 0)
		return craft_config_set_string(self->config, "client.photo.size", value, NULL);
	else if (strcmp(word, "player") == 0)
		p->show_player = on;
	else if (strcmp(word, "panel") == 0)
		p->panel = on;
	else if (strcmp(word, "freeze") == 0)
		p->freeze = on;
	else if (strcmp(word, "take") == 0)
		craft_client_photo_take(self, *value != '\0' ? value : NULL);
	else if (strcmp(word, "trace") == 0)
		craft_client_trace_start(self, *value != '\0' ? value : NULL);
	else
		return FALSE;
	return TRUE;
}

/**
 * craft_client_photo_run: (skip)
 * @self: a client
 * @words: what --photo and `/photo` take: WORD=VALUE with commas between
 *
 * Opens photo mode if it is closed and does @words in their order: at, look,
 * face, roll, fov, lens, focus, hour, style, brightness, lines, size, player,
 * panel, freeze, take, trace; `leave` closes it.
 */
void
craft_client_photo_run(
	CraftClient *self,
	const gchar *words
){
	g_auto(GStrv) list = g_strsplit(words, ",", -1);
	guint i;

	craft_client_cutscene_stop(self);
	craft_client_photo_enter(self);
	for (i = 0; list[i] != NULL; i++)
	{
		gchar *word = g_strstrip(list[i]);
		gchar *value = strchr(word, '=');

		if (*word == '\0')
			continue;
		if (self->photo == NULL)
		{
			g_message("photo: closed before \"%s\"", word);
			return;
		}
		if (strcmp(word, "leave") == 0)
		{
			craft_client_photo_leave(self, NULL);
			return;
		}
		if (value != NULL)
			*value++ = '\0';
		if (!run_word(self, word, value != NULL ? value : ""))
			g_message("photo: \"%s\" of \"%s\" makes no sense", word, value != NULL ? value : "");
		craft_client_photo_configure(self);
	}
}

/* ── the panel ───────────────────────────────────────────────────────── */

/* @text cut to @width, with a shadow */
static void
label(
	const gchar *text,
	gint         x,
	gint         y,
	gint         size,
	Color        color
){
	DrawText(text, x + MAX(size / 10, 1), y + MAX(size / 10, 1), size, (Color){ 0, 0, 0, (guint8)(color.a * 3 / 4) });
	DrawText(text, x, y, size, color);
}

/* what the buttons do, by the name of what is in the player's hands */
static gchar *
hints(
	CraftClient *self
){
	CraftPad *pad = self->pad;

	if (craft_ui_pad_mode())
		return g_strdup_printf("%s %s down, up   %s %s roll   %s picture   %s panel   %s leave", craft_pad_role_label(pad, "trigger-left"),
		                       craft_pad_role_label(pad, "trigger-right"), craft_pad_role_label(pad, "page-previous"),
		                       craft_pad_role_label(pad, "page-next"), craft_pad_role_label(pad, "face-north"),
		                       craft_pad_role_label(pad, "face-west"), craft_pad_role_label(pad, "face-east"));
	return g_strdup("Arrows, Enter   Tab mouse   Wheel zoom   Q E roll   F focus   G lines   H hide   Esc leave");
}

/**
 * craft_client_photo_draw_panel: (skip)
 * @self: a client in photo mode, its picture in the window
 * @scale: the HUD's scale
 *
 * The lines, the shutter's blink and the controls, over the picture and in
 * no file.  Reads the mouse as it draws, like the windows.
 */
void
craft_client_photo_draw_panel(
	CraftClient *self,
	gint         scale
){
	CraftClientPhoto *p = self->photo;
	/* as large as the menus' letters, but it leaves the picture its place */
	gint u = MAX(MIN(MAX(scale, (self->height + 179) / 360), self->height * 3 / 5 / (CRAFT_PHOTO_N_ROWS * 11 + 6)), 1);
	gint size = 8 * u;
	gint row_h = 11 * u;
	gint w = 190 * u;
	gint h = CRAFT_PHOTO_N_ROWS * row_h + 6 * u;
	gint x = self->width - w - 5 * u;
	gint y = (self->height - h) / 2;
	gint fx;
	gint fy;
	gint fw;
	gint fh;
	gint clicked = -1;
	gint by = 0;
	guint i;

	craft_client_photo_frame(self, &fx, &fy, &fw, &fh);
	if (p->lines != LRG_PHOTO_GRID_NONE)
	{
		gfloat line[4 * LRG_PHOTO_OVERLAY_MAX_GRID_LINES];
		guint n = lrg_photo_overlay_get_grid_lines(p->lines, (gfloat)fx, (gfloat)fy, (gfloat)fw, (gfloat)fh, line,
		                                           LRG_PHOTO_OVERLAY_MAX_GRID_LINES);

		for (i = 0; i < n; i++)
			DrawLineEx((Vector2){ line[i * 4], line[i * 4 + 1] }, (Vector2){ line[i * 4 + 2], line[i * 4 + 3] }, (gfloat)MAX(u / 2, 1) + 0.5f,
			           (Color){ 255, 255, 255, 120 });
	}
	if (p->flash > 0.0)
		DrawRectangle(fx, fy, fw, fh, (Color){ 255, 255, 255, (guint8)(200.0 * p->flash / FLASH_TIME) });
	if (p->notice != NULL && GetTime() < p->notice_until)
	{
		gint tw = MeasureText(p->notice, size);

		DrawRectangle((self->width - tw) / 2 - 4 * u, self->height - 30 * u, tw + 8 * u, size + 5 * u, (Color){ 0, 0, 0, 150 });
		label(p->notice, (self->width - tw) / 2, self->height - 28 * u, size, RAYWHITE);
	}
	if (!p->panel)
		return;

	DrawRectangle(x, y, w, h, (Color){ 12, 14, 18, 170 });
	for (i = 0; i < CRAFT_PHOTO_N_ROWS; i++)
	{
		Rectangle r = { (gfloat)x, (gfloat)(y + 3 * u + (gint)i * row_h), (gfloat)w, (gfloat)row_h };
		g_autofree gchar *value = value_of(self, (CraftPhotoRow)i);
		gboolean on = p->row == i;
		Vector2 m = GetMousePosition();
		gboolean over = p->pointer && CheckCollisionPointRec(m, r);
		Color c = on ? (Color){ 255, 236, 150, 255 } : (Color){ 225, 228, 235, 255 };

		if (on || over)
			DrawRectangleRec(r, on ? (Color){ 255, 236, 150, 38 } : (Color){ 255, 255, 255, 24 });
		label(row_labels[i], x + 5 * u, (gint)r.y + 2 * u, size, c);
		if (value != NULL)
		{
			gint vw = MeasureText(value, size);
			gint mid = x + 138 * u;

			label(value, mid - vw / 2, (gint)r.y + 2 * u, size, c);
			if (has_steps((CraftPhotoRow)i) && (on || over))
			{
				label("<", x + 92 * u, (gint)r.y + 2 * u, size, c);
				label(">", x + w - 9 * u, (gint)r.y + 2 * u, size, c);
			}
		}
		if (over && IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
		{
			clicked = (gint)i;
			/* beside the value: a step; on the name: what Enter does */
			if (has_steps((CraftPhotoRow)i) && m.x >= (gfloat)(x + 90 * u))
				by = (m.x < (gfloat)(x + 138 * u)) ? -1 : 1;
		}
	}
	{
		g_autofree gchar *text = hints(self);
		gint small = 6 * u;

		label(text, 5 * u, self->height - small - 4 * u, small, (Color){ 225, 228, 235, 210 });
	}
	if (clicked < 0)
		return;
	p->row = (guint)clicked;
	if (by != 0)
		craft_client_photo_change(self, (CraftPhotoRow)clicked, by);
	else
		craft_client_photo_activate(self, (CraftPhotoRow)clicked);
}
