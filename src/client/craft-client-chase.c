/* craft-client-chase.c - a train or a vehicle seen from outside while one drives it (0.121)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * From the cab one saw the line and nothing of the train.  The driver's view
 * is behind and over it now, turned by the mouse or the right stick as ever,
 * and a key goes into the cab and back.  What the picture is seen from is
 * craft_client_eye(), which asks here; where the player is does not change.
 *
 * The camera looks at a point over the cab from behind the last car, as far
 * as the train is long; the mouse wheel or the bumpers bring it nearer.  Rock in between brings it nearer, and it stays over the roofs of the
 * cars behind, so that it never looks at the inside of one.
 */

#include "craft-client-private.h"

#include <math.h>

#define ROOF      (7.4)    /* over the rails: higher than any car */
#define NEAREST   (1.2)
#define MARGIN    (0.45)   /* kept from rock */
#define OUT_SPEED (14.0)   /* blocks a second the camera draws back again */
#define PITCH     (-20.0)  /* how one looks down at it at first */
#define TAIL      (34.0)   /* a train longer than this behind the cab is not all in the picture */

/* the option that says which view this seat has; NULL: none to choose */
static const gchar *
option_of(
	CraftClient *self
){
	if (self->train != 0 && self->train_driving)
		return "client.controls.train_view";
	if (self->vehicle != 0 && self->driving)
		return "client.controls.vehicle_view";
	return NULL;
}

/**
 * craft_client_chase_active: (skip)
 * @self: a client
 *
 * Returns: whether the driver sees what they drive from outside
 */
gboolean
craft_client_chase_active(
	CraftClient *self
){
	const gchar *option = (self->photo == NULL && !self->dead) ? option_of(self) : NULL;
	g_autofree gchar *view = (option != NULL) ? craft_config_get_string(self->config, option) : NULL;

	return g_strcmp0(view, "outside") == 0;
}

/* how far the farthest car of the train one drives is */
typedef struct
{
	guint         train;
	const gdouble *at;
	gdouble       far_;
} Tail;

static void
farthest(
	guint                    train,
	guint                    car,
	const CraftRollingStock *rs,
	const gdouble           *pos,
	gdouble                  yaw,
	gdouble                  speed,
	gpointer                 user_data
){
	Tail *t = user_data;

	(void)car;
	(void)yaw;
	(void)speed;
	if (train == t->train)
		t->far_ = MAX(t->far_, hypot(pos[0] - t->at[0], pos[2] - t->at[2]) + ((rs != NULL) ? rs->length * 0.5 : 6.0));
}

/* where the camera looks, which way the thing points and how far off it is
 * seen from */
static gboolean
subject(
	CraftClient *self,
	gdouble     *at,
	gdouble     *yaw,
	gdouble     *length,
	gdouble     *floor_y
){
	if (self->train != 0)
	{
		if (!craft_client_trains_car_pose(self, self->train, self->train_car, at, yaw))
			return FALSE;
		{
			Tail tail = { self->train, at, 6.0 };

			craft_client_trains_foreach(self, farthest, &tail);
			*length = (MIN(tail.far_, TAIL) + 12.0) * ((self->chase_zoom > 0.0) ? self->chase_zoom : 1.0);
		}
		/* (the further off, the higher over the cars in between) */
		*floor_y = at[1] + ROOF + MIN(*length * 0.1, 4.0);
		at[1] += 3.6;
		return TRUE;
	}
	at[0] = self->vstate.pos[0];
	at[1] = self->vstate.pos[1] + 1.9;
	at[2] = self->vstate.pos[2];
	*floor_y = -G_MAXDOUBLE;
	*yaw = self->vstate.yaw;
	*length = 8.5 * ((self->chase_zoom > 0.0) ? self->chase_zoom : 1.0);
	return TRUE;
}

/**
 * craft_client_chase_eye: (skip)
 * @self: a client
 * @eye: (out) (array fixed-size=3): the camera's place
 * @dir: (out) (array fixed-size=3): the unit vector it looks along
 *
 * Returns: whether the picture is seen from there
 */
gboolean
craft_client_chase_eye(
	CraftClient *self,
	gdouble     *eye,
	gdouble     *dir
){
	gdouble at[3];
	gdouble back[3];
	gdouble own[3];
	gdouble yaw;
	gdouble length;
	gdouble least;
	gdouble far_;
	gdouble d;
	LrgVoxelRayHit hit;

	if (!craft_client_chase_active(self) || !subject(self, at, &yaw, &length, &least))
		return FALSE;
	craft_client_player_eye(self, own, dir);
	far_ = length;
	/* over the cars behind: then it looks down at the cab from there */
	eye[0] = at[0] - dir[0] * far_;
	eye[1] = MAX(at[1] - dir[1] * far_, least);
	eye[2] = at[2] - dir[2] * far_;
	back[0] = eye[0] - at[0];
	back[1] = eye[1] - at[1];
	back[2] = eye[2] - at[2];
	d = sqrt(back[0] * back[0] + back[1] * back[1] + back[2] * back[2]);
	if (d < 0.1)
		return FALSE;
	back[0] /= d;
	back[1] /= d;
	back[2] /= d;
	/* in front of whatever is in between: a tunnel's wall, a hill, a tree */
	if (lrg_voxel_world_raycast(self->world, LRG_VOXEL_RAY_COLLIDABLE, at[0], at[1], at[2], back[0], back[1], back[2], d + MARGIN, &hit))
		d = MAX(hit.distance - MARGIN, NEAREST);
	/* nearer at once, and back out in its own time (see craft_client_chase_frame()) */
	d = MIN(d, MAX(self->chase_far, NEAREST));
	eye[0] = at[0] + back[0] * d;
	eye[1] = at[1] + back[1] * d;
	eye[2] = at[2] + back[2] * d;
	dir[0] = -back[0];
	dir[1] = -back[1];
	dir[2] = -back[2];
	return TRUE;
}

/**
 * craft_client_chase_frame: (skip)
 * @self: a client
 * @dt: seconds since the last frame
 * @keys: whether keys are the game's now, not a window's
 *
 * Once a frame for a driver: the key that changes the view, the camera
 * drawing back, and the view turning with what is driven.
 */
void
craft_client_chase_frame(
	CraftClient *self,
	gdouble      dt,
	gboolean     keys
){
	const gchar *option = option_of(self);
	gboolean outside;
	gdouble at[3];
	gdouble yaw = 0.0;
	gdouble length;
	gdouble least;
	gdouble eye[3];
	gdouble dir[3];

	if (option == NULL || self->photo != NULL)
	{
		self->chase_seat = 0;
		return;
	}
	outside = craft_client_chase_active(self);
	if (keys && craft_client_key_pressed(self, CRAFT_KEY_DRIVE_VIEW))
	{
		outside = !outside;
		craft_config_set_string(self->config, option, outside ? "outside" : "inside", NULL);
		craft_client_save_settings(self);
		self->chase_far = NEAREST;
		if (outside)
			self->pitch = MIN(self->pitch, PITCH);
	}
	if (!subject(self, at, &yaw, &length, &least))
		return;
	/* just sat down: along the way it points, a little from above */
	if (self->chase_seat != ((self->train != 0) ? self->train : self->vehicle))
	{
		self->chase_seat = (self->train != 0) ? self->train : self->vehicle;
		self->chase_yaw = yaw;
		self->chase_far = length;
		if (outside && !self->view_forced)
		{
			self->yaw = fmod(yaw + 360.0, 360.0);
			self->pitch = PITCH;
		}
		return;
	}
	/* it turns with the train (a vehicle's own code turns the view with that,
	 * craft-client-vehicle.c) */
	if (self->train != 0 && !self->view_forced)
	{
		gdouble turned = fmod(yaw - self->chase_yaw + 900.0, 360.0) - 180.0;

		/* (not when it jumps: another car, a train that was lifted elsewhere) */
		if (fabs(turned) < 30.0)
			self->yaw = fmod(self->yaw + turned + 360.0, 360.0);
	}
	self->chase_yaw = yaw;
	/* how far it is now, and a little further */
	if (outside && craft_client_chase_eye(self, eye, dir))
		self->chase_far = MIN(sqrt((eye[0] - at[0]) * (eye[0] - at[0]) + (eye[1] - at[1]) * (eye[1] - at[1]) + (eye[2] - at[2]) * (eye[2] - at[2])) +
		                      OUT_SPEED * MIN(dt, 0.1), length + 6.0);
}

/**
 * craft_client_chase_scroll: (skip)
 * @self: a client
 * @by: what the wheel turned, or a bumper: above 0 nearer
 *
 * Returns: whether that was the camera's: the driver sees from outside
 */
gboolean
craft_client_chase_scroll(
	CraftClient *self,
	gdouble      by
){
	if (!craft_client_chase_active(self))
		return FALSE;
	if (by != 0.0)
		self->chase_zoom = CLAMP(((self->chase_zoom > 0.0) ? self->chase_zoom : 1.0) * ((by > 0.0) ? 0.88 : 1.0 / 0.88), 0.35, 1.8);
	return TRUE;
}
