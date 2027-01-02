/* craft-client-rv.c - campers and the motorhome on the client (0.60): their
 * interiors drawn, walked in while they move, aimed at and used
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A camper's entity data (ENTITY_ADD / ENTITY_DATA) carries its interior's
 * bytes (`grid`) and its systems (`camper`); this file keeps an
 * LrgVoxelGrid per camper and, every frame:
 *
 *  - poses it where its vehicle is drawn (the local physics' copy when the
 *    player drives it or the trailer it pulls, else between its last two
 *    positions);
 *  - carries the player standing in it along: from its pose last frame to
 *    this one, turning their view with it (lrg_voxel_grid_carry()), so a
 *    player walks around a camper that drives;
 *  - adds its blocks to the player's collision (its floor and walls first,
 *    then the world: craft_client_rv_move());
 *  - aims at its blocks (craft_client_rv_aim()), which the dig and use
 *    keys turn into RV_DIG, RV_PLACE and RV_USE (the server decides);
 *  - draws it with the world's material (lrg_voxel_renderer_draw_grid()).
 *
 * The vehicle's own model is not drawn for a camper: its grid is its
 * outside too (siding, windows, wheels, the hitch).
 *
 * The rooms of a train's livable cars (0.74) come the same way, with the
 * train and the car they belong to (`car`), and are posed where the train
 * is drawn.  A closed car is its model from outside, with the doors of
 * its grid set into it, and its grid once the eye is in it or in another
 * car of the train; an open car, and one whose model is only a
 * chassis, is both at once.  One room at most
 * carries the player, so that nobody between two cars moves twice.
 */

#include "librecraft-client.h"
#include "craft-client-private.h"

#include <math.h>
#include <string.h>
#include <rlgl.h>

/* the most campers a client keeps an interior for at once */
#define MAX_RVS (64)
/* a car whose model is lower than this is a chassis under its grid */
#define DOOR_RISE   (0.55)
#define BARE_HEIGHT (2.5)

typedef struct
{
	guint          id;
	LrgVoxelGrid  *grid;      /* (owned) */
	gdouble        pos[3];    /* its pose last frame */
	gdouble        yaw;       /* radians */
	gboolean       posed;
	gdouble        battery;   /* Wh */
	gdouble        water;     /* mB */
	gboolean       generator;
	gboolean       climate;
	guint          train;     /* the train it is a car's room of, 0: a camper (0.74) */
	guint          car;
	CraftCarRoom   room;
	gboolean       bare;      /* its model is only what it stands on: the grid is always drawn */
	gboolean       inside;    /* its interior is drawn, not its model */
	LrgVoxelGrid  *outside;   /* (owned) (nullable) a closed car's doors alone */
	guint          outside_serial;
	GArray        *fittings;  /* (owned) (nullable) (element-type Fitting): its blocks drawn as models (0.83) */
	guint          fittings_serial;
} Rv;

/* a block of an interior that is drawn as a model */
typedef struct
{
	gint                     cell[3];
	guint                    model;
	CraftClientModelInstance instance;  /* turned within the interior */
} Fitting;

static void
rv_free(
	gpointer data
){
	Rv *rv = data;

	g_clear_object(&rv->grid);
	g_clear_object(&rv->outside);
	g_clear_pointer(&rv->fittings, g_array_unref);
	g_free(rv);
}

static GHashTable *
rvs(
	CraftClient *self
){
	if (self->rvs == NULL)
		self->rvs = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, rv_free);
	return self->rvs;
}

/**
 * craft_client_rv_data: (skip)
 * @self: a client
 * @id: an entity
 * @extra: what the server said of it
 *
 * Builds (or rebuilds) a camper's interior from its entity data.
 */
void
craft_client_rv_data(
	CraftClient *self,
	guint        id,
	GVariant    *extra
){
	g_autoptr(GVariant) grid = NULL;
	Rv *rv;

	/* Fix: CWE-20 — a grid is read against the block registry, which a server
	 * that sends entities before the world's names would not have given us yet */
	if (extra == NULL || self->registry == NULL)
		return;
	grid = g_variant_lookup_value(extra, "grid", G_VARIANT_TYPE_BYTESTRING);
	rv = g_hash_table_lookup(rvs(self), GUINT_TO_POINTER(id));
	/* Fix: CWE-770 — a server could make a client build a grid per entity id
	 * without end; more campers than anyone has in view are not built */
	if (rv == NULL && g_hash_table_size(rvs(self)) >= MAX_RVS)
		return;
	if (grid != NULL)
	{
		g_autoptr(GBytes) bytes = g_variant_get_data_as_bytes(grid);
		g_autoptr(GError) error = NULL;
		LrgVoxelGrid *g = lrg_voxel_grid_new_from_bytes(self->registry, bytes, 1.0f, &error);

		if (g == NULL)
		{
			g_warning("camper %u: its interior is unreadable: %s", id, error != NULL ? error->message : "?");
			return;
		}
		if (rv == NULL)
		{
			rv = g_new0(Rv, 1);
			rv->id = id;
			g_hash_table_insert(rvs(self), GUINT_TO_POINTER(id), rv);
		}
		else
		{
			/* the new copy takes the old pose: riders are not thrown */
			lrg_voxel_grid_set_pose(g, rv->pos[0], rv->pos[1], rv->pos[2], rv->yaw);
			g_object_unref(rv->grid);
			g_clear_object(&rv->outside);
			g_clear_pointer(&rv->fittings, g_array_unref);
		}
		rv->grid = g;
	}
	if (rv != NULL)
		g_variant_lookup(extra, "car", "(uu)", &rv->train, &rv->car);
	if (rv != NULL)
		g_variant_lookup(extra, "camper", "(ddbb)", &rv->battery, &rv->water, &rv->generator, &rv->climate);
}

/**
 * craft_client_rv_forget: (skip)
 * @self: a client
 * @id: an entity gone from view
 */
void
craft_client_rv_forget(
	CraftClient *self,
	guint        id
){
	if (self->rvs != NULL)
		g_hash_table_remove(self->rvs, GUINT_TO_POINTER(id));
}

/**
 * craft_client_rv_reset: (skip)
 * @self: a client
 *
 * Forgets every camper (a new world, a disconnect, shutdown).
 */
void
craft_client_rv_reset(
	CraftClient *self
){
	g_clear_pointer(&self->rvs, g_hash_table_unref);
	self->rv_has_target = FALSE;
}

/* where a camper's vehicle is drawn this frame */
static gboolean
vehicle_pose(
	CraftClient *self,
	guint        id,
	gdouble     *pos,
	gdouble     *yaw_deg
){
	CraftClientEntity *e = g_hash_table_lookup(self->entities, GUINT_TO_POINTER(id));
	gdouble f;
	guint k;

	if (e == NULL)
		return FALSE;
	if (id == self->vehicle && self->driving)
	{
		memcpy(pos, self->vstate.pos, sizeof(gdouble) * 3);
		*yaw_deg = self->vstate.yaw;
		return TRUE;
	}
	if (self->driving && id == self->ttrailer && e->towed_by == self->vehicle)
	{
		memcpy(pos, self->tstate.pos, sizeof(gdouble) * 3);
		*yaw_deg = self->tstate.yaw;
		return TRUE;
	}
	f = MIN(1.0, (g_get_monotonic_time() - e->moved_at) / 50000.0);
	for (k = 0; k < 3; k++)
		pos[k] = e->prev[k] + (e->pos[k] - e->prev[k]) * f;
	*yaw_deg = e->yaw;
	return TRUE;
}

/* outside_of: a closed car's doors alone, to set into its model; an open
 * one has the dark of the car behind it */
static void
outside_of(
	CraftClient *self,
	Rv          *rv
){
	guint16 dark = lrg_voxel_block_registry_lookup(self->registry, "car_doorway");
	guint sx;
	guint sy;
	guint sz;
	guint x;
	guint y;
	guint z;

	if (rv->outside != NULL && rv->outside_serial == lrg_voxel_grid_get_serial(rv->grid))
		return;
	lrg_voxel_grid_get_size(rv->grid, &sx, &sy, &sz);
	g_clear_object(&rv->outside);
	/* a little larger than life, so that they stand proud of the model */
	rv->outside = lrg_voxel_grid_new(self->registry, sx, sy, sz, 1.02f);
	rv->outside_serial = lrg_voxel_grid_get_serial(rv->grid);
	for (y = 0; rv->outside != NULL && y < sy; y++)
		for (z = 0; z < sz; z++)
			for (x = 0; x < sx; x++)
			{
				guint16 state = 0;
				guint16 id = lrg_voxel_grid_get_voxel(rv->grid, (gint)x, (gint)y, (gint)z, &state);
				guint16 open = LRG_VOXEL_AIR;

				if ((x != 0 && x != sx - 1 && z != 0 && z != sz - 1) ||
				    !craft_camper_door_of(self->registry, id, NULL, &open))
					continue;
				/* the panel on the outer edge of its cell (a half turn: facing
				 * is in the state's high byte), not on the inner */
				lrg_voxel_grid_set_voxel(rv->outside, (gint)x, (gint)y, (gint)z, id, (guint16)(state ^ (2u << 8)));
				if (id == open)
					lrg_voxel_grid_set_voxel(rv->outside, (x == 0) ? 1 : (x == sx - 1) ? (gint)sx - 2 : (gint)x, (gint)y,
					                         (z == 0) ? 1 : (z == sz - 1) ? (gint)sz - 2 : (gint)z, dark, 0);
			}
}

/**
 * craft_client_rv_frame: (skip)
 * @self: a client
 * @on_foot: the player walks (not seated in a vehicle or a train)
 *
 * Poses every camper and train car for this frame and carries the player
 * standing in one with it.
 */
void
craft_client_rv_frame(
	CraftClient *self,
	gboolean     on_foot
){
	GHashTableIter iter;
	gpointer value;
	Rv *in = NULL;
	guint pass;
	guint train = 0;
	gdouble eye[3];
	gdouble dir[3];

	if (self->rvs == NULL)
		return;
	/* 1. which one the player stands in, where they all were last frame:
	 * within its walls, or else on its edge */
	for (pass = 0; pass < 2 && in == NULL && on_foot && !self->dead; pass++)
	{
		g_hash_table_iter_init(&iter, self->rvs);
		while (in == NULL && g_hash_table_iter_next(&iter, NULL, &value))
			if (((Rv *)value)->posed &&
			    lrg_voxel_grid_contains_point(((Rv *)value)->grid, self->pos, pass == 0 ? 0.0 : 0.25))
				in = value;
	}

	/* 2. where they are now; that one takes the player along */
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Rv *rv = value;
		CraftClientEntity *e = g_hash_table_lookup(self->entities, GUINT_TO_POINTER(rv->id));
		const CraftVehicleSpec *spec = (e != NULL) ? craft_client_vehicle_spec(self, e) : NULL;
		gdouble pos[3];
		gdouble yaw_deg;
		gdouble yaw;

		if (rv->train != 0 ? !craft_client_trains_car_pose(self, rv->train, rv->car, pos, &yaw_deg)
		    : !vehicle_pose(self, rv->id, pos, &yaw_deg))
		{
			/* a train not (or no longer) sent: not where it was either */
			if (rv->train != 0)
				rv->posed = FALSE;
			continue;
		}
		yaw = yaw_deg * G_PI / 180.0;
		rv->room = (spec != NULL) ? spec->car_room : CRAFT_CAR_ROOM_NONE;
		if (rv->train != 0 && spec != NULL && self->rolling_stock != NULL)
		{
			gint kind = craft_rolling_stock_table_find(self->rolling_stock, spec->name);

			rv->bare = kind >= 0 && craft_rolling_stock_table_get(self->rolling_stock, (guint)kind)->height < BARE_HEIGHT;
		}
		/* (0.63) a hull rides its grid-y over (under) the vehicle's base */
		if (spec != NULL)
			pos[1] += spec->grid_y;
		lrg_voxel_grid_set_pose(rv->grid, pos[0], pos[1], pos[2], yaw);
		/* the player standing in it moves with it, and turns with it */
		if (rv == in)
		{
			gdouble dyaw = 0.0;
			gdouble d = (pos[0] - rv->pos[0]) * (pos[0] - rv->pos[0]) + (pos[1] - rv->pos[1]) * (pos[1] - rv->pos[1]) +
			            (pos[2] - rv->pos[2]) * (pos[2] - rv->pos[2]);

			/* a jump of more than a few blocks is a teleport or a snap: not a
			 * ride (a train at speed goes further in a slow frame) */
			if (d < (rv->train != 0 ? 144.0 : 16.0))
			{
				lrg_voxel_grid_carry(rv->grid, rv->pos, rv->yaw, self->pos, &dyaw);
				self->yaw = fmod(self->yaw + dyaw * 180.0 / G_PI + 360.0, 360.0);
			}
		}
		memcpy(rv->pos, pos, sizeof(pos));
		rv->yaw = yaw;
		rv->posed = TRUE;
	}

	/* 3. the train the eye is in shows its rooms */
	craft_client_eye(self, eye, dir);
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Rv *rv = value;

		if (rv->train != 0 && rv->posed && rv->room == CRAFT_CAR_ROOM_CLOSED &&
		    lrg_voxel_grid_contains_point(rv->grid, eye, 0.1))
			train = rv->train;
	}
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Rv *rv = value;

		rv->inside = train != 0 && rv->train == train;
		if (rv->train != 0 && rv->posed && !rv->bare && !rv->inside)
		{
			outside_of(self, rv);
			if (rv->outside != NULL)
				/* (a coach's body begins higher than the floor of its room: they hung
				 * out under it, which the driver sees all the time now, 0.121) */
				lrg_voxel_grid_set_pose(rv->outside, rv->pos[0], rv->pos[1] + DOOR_RISE, rv->pos[2], rv->yaw);
		}
	}
}

/*
 * door_step:
 *
 * How far up the floor behind an open door just ahead is (0.97): higher than
 * anyone jumps, so whoever walks at it is taken up.
 *
 * Returns: that height, 0 for no such door
 */
static gdouble
door_step(
	CraftClient   *self,
	Rv            *rv,
	const gdouble *motion
){
	gdouble ahead[3] = { self->pos[0], self->pos[1], self->pos[2] };
	gdouble in[3];
	gdouble len = sqrt(motion[0] * motion[0] + motion[2] * motion[2]);
	gdouble feet;
	gint y;

	if (!self->on_ground || len < 1e-6)
		return 0.0;
	lrg_voxel_grid_to_local(rv->grid, self->pos, in);
	feet = in[1];
	/* the cells just ahead, from a jump's height to the floor of the highest of them */
	ahead[0] += motion[0] / len * (CRAFT_PLAYER_HALF_WIDTH + 0.35);
	ahead[2] += motion[2] / len * (CRAFT_PLAYER_HALF_WIDTH + 0.35);
	lrg_voxel_grid_to_local(rv->grid, ahead, in);
	for (y = (gint)floor(feet) + 1; y <= (gint)floor(feet) + 2; y++)
	{
		gint x = (gint)floor(in[0]);
		gint z = (gint)floor(in[2]);
		guint16 id = lrg_voxel_grid_contains(rv->grid, x, y, z) ? lrg_voxel_grid_get_voxel(rv->grid, x, y, z, NULL) : LRG_VOXEL_AIR;
		guint16 open = LRG_VOXEL_AIR;

		if (id != LRG_VOXEL_AIR && craft_camper_door_of(self->registry, id, NULL, &open) && id == open)
			return y - feet + 0.02;
	}
	return 0.0;
}

/**
 * craft_client_rv_move: (skip)
 * @self: a client
 * @motion: (array fixed-size=3): the player's wanted move this frame
 * @out: (out caller-allocates): where they end up
 *
 * The player's move against the campers near them (their floors and
 * walls), then against the world.
 */
void
craft_client_rv_move(
	CraftClient   *self,
	const gdouble *motion,
	LrgVoxelMoveD *out
){
	gdouble m[3];
	gboolean grounded = FALSE;
	gboolean hit[3] = { FALSE, FALSE, FALSE };
	GHashTableIter iter;
	gpointer value;

	memcpy(m, motion, sizeof(m));
	if (self->rvs != NULL)
	{
		g_hash_table_iter_init(&iter, self->rvs);
		while (g_hash_table_iter_next(&iter, NULL, &value))
		{
			Rv *rv = value;
			LrgVoxelMoveD g;
			guint k;

			if (!rv->posed || !lrg_voxel_grid_contains_point(rv->grid, self->pos, 2.0))
				continue;
			lrg_voxel_grid_move_aabb_d(rv->grid, self->pos, CRAFT_PLAYER_HALF_WIDTH, CRAFT_PLAYER_HEIGHT, m, 0.55, &g);
			if (g.hit_x || g.hit_z)
			{
				gdouble up = door_step(self, rv, m);
				gdouble from[3] = { self->pos[0], self->pos[1] + up, self->pos[2] };
				gdouble on[3] = { m[0], 0.0, m[2] };
				LrgVoxelMoveD lifted;

				/* (the engine steps up from ground of the same grid only; and not
				 * under a roof too low for it) */
				if (up > 0.0)
				{
					gdouble rise[3] = { 0.0, up, 0.0 };
					LrgVoxelMoveD over;

					lrg_voxel_world_move_aabb_d(self->world, self->pos, CRAFT_PLAYER_HALF_WIDTH, CRAFT_PLAYER_HEIGHT, rise, 0.0, &over);
					if (over.hit_y)
						up = 0.0;
				}
				if (up > 0.0)
				{
					lrg_voxel_grid_move_aabb_d(rv->grid, from, CRAFT_PLAYER_HALF_WIDTH, CRAFT_PLAYER_HEIGHT, on, 0.0, &lifted);
					if (!lifted.hit_x && !lifted.hit_z)
					{
						g = lifted;
						g.grounded = TRUE;
						g.hit_y = TRUE;
					}
				}
			}
			/* what the camper let through is what the world gets to try */
			for (k = 0; k < 3; k++)
				m[k] = g.position[k] - self->pos[k];
			grounded = grounded || g.grounded;
			hit[0] = hit[0] || g.hit_x;
			hit[1] = hit[1] || g.hit_y;
			hit[2] = hit[2] || g.hit_z;
		}
	}
	lrg_voxel_world_move_aabb_d(self->world, self->pos, CRAFT_PLAYER_HALF_WIDTH, CRAFT_PLAYER_HEIGHT, m, 0.0, out);
	out->grounded = out->grounded || grounded;
	out->hit_x = out->hit_x || hit[0];
	out->hit_y = out->hit_y || hit[1];
	out->hit_z = out->hit_z || hit[2];
}

/* The parts of a train's car below its floor: the frame, the wheels (0.97).
 * They are its model's, not blocks, and a use went through them, although a
 * broken car says it is its wheels: they are the floor over them.  From just
 * over the rails, so that the track under a car is reached as before. */
#define UNDER_LOW  (0.8)
#define UNDER_HIGH (2.0)

static gboolean
aim_under(
	Rv             *rv,
	const gdouble  *eye,
	const gdouble  *dir,
	gdouble         best,
	LrgVoxelRayHit *hit
){
	gdouble far_[3] = { eye[0] + dir[0], eye[1] + dir[1], eye[2] + dir[2] };
	gdouble o[3];
	gdouble d[3];
	gdouble hi[3];
	gdouble lo[3] = { 0.0, UNDER_LOW, 0.0 };
	gdouble from = 0.0;
	gdouble to = best;
	guint sx;
	guint sy;
	guint sz;
	gint a;

	if (rv->train == 0)
		return FALSE;
	lrg_voxel_grid_get_size(rv->grid, &sx, &sy, &sz);
	lrg_voxel_grid_to_local(rv->grid, eye, o);
	lrg_voxel_grid_to_local(rv->grid, far_, d);
	hi[0] = sx;
	hi[1] = UNDER_HIGH;
	hi[2] = sz;
	/* from inside or above, the floor itself is what one looks at */
	if (o[1] >= UNDER_HIGH && o[0] > 0.0 && o[0] < hi[0] && o[2] > 0.0 && o[2] < hi[2])
		return FALSE;
	for (a = 0; a < 3; a++)
	{
		gdouble t1;
		gdouble t2;

		d[a] -= o[a];
		if (fabs(d[a]) < 1e-9)
		{
			if (o[a] < lo[a] || o[a] > hi[a])
				return FALSE;
			continue;
		}
		t1 = (lo[a] - o[a]) / d[a];
		t2 = (hi[a] - o[a]) / d[a];
		from = MAX(from, MIN(t1, t2));
		to = MIN(to, MAX(t1, t2));
	}
	if (from > to || from >= best)
		return FALSE;
	memset(hit, 0, sizeof *hit);
	hit->x = CLAMP((gint)floor(o[0] + d[0] * from), 0, (gint)sx - 1);
	hit->y = 1;
	hit->z = CLAMP((gint)floor(o[2] + d[2] * from), 0, (gint)sz - 1);
	hit->id = lrg_voxel_grid_get_voxel(rv->grid, hit->x, hit->y, hit->z, NULL);
	hit->prev_x = hit->x;
	hit->prev_y = 0;
	hit->prev_z = hit->z;
	hit->distance = from;
	return hit->id != LRG_VOXEL_AIR;
}

/**
 * craft_client_rv_aim: (skip)
 * @self: a client
 * @eye: (array fixed-size=3): the eye
 * @dir: (array fixed-size=3): where it looks
 * @max_distance: how far (the nearer world block's distance, or the reach)
 * @out_hit: (out caller-allocates): the cell hit, in its camper's grid
 * @out_id: (out): the camper
 *
 * Returns: whether a camper's block is nearer than @max_distance
 */
gboolean
craft_client_rv_aim(
	CraftClient    *self,
	const gdouble  *eye,
	const gdouble  *dir,
	gdouble         max_distance,
	LrgVoxelRayHit *out_hit,
	guint          *out_id
){
	GHashTableIter iter;
	gpointer value;
	gboolean found = FALSE;
	gdouble best = max_distance;
	const CraftItemDef *held = craft_client_held(self);
	/* what one builds or digs under a car is the ground there */
	gboolean under = !craft_client_key_down(self, CRAFT_KEY_ATTACK) && (held == NULL || held->kind != CRAFT_ITEM_KIND_BLOCK);

	if (self->rvs == NULL)
		return FALSE;
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Rv *rv = value;
		LrgVoxelRayHit hit;

		if (!rv->posed || !lrg_voxel_grid_contains_point(rv->grid, eye, max_distance + 1.0))
			continue;
		if (lrg_voxel_grid_raycast(rv->grid, LRG_VOXEL_RAY_VISIBLE, eye, dir, best, &hit) && hit.distance < best)
		{
			best = hit.distance;
			*out_hit = hit;
			*out_id = rv->id;
			found = TRUE;
		}
		if (under && aim_under(rv, eye, dir, best, &hit))
		{
			best = hit.distance;
			*out_hit = hit;
			*out_id = rv->id;
			found = TRUE;
		}
	}
	return found;
}

/**
 * craft_client_rv_voxel: (skip)
 * @self: a client
 * @at: (array fixed-size=3): a place in the world
 *
 * Returns: the block of a camper's or a car's room there, air for none (0.97)
 */
guint16
craft_client_rv_voxel(
	CraftClient   *self,
	const gdouble *at
){
	GHashTableIter iter;
	gpointer value;

	if (self->rvs == NULL)
		return LRG_VOXEL_AIR;
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Rv *rv = value;
		gdouble in[3];
		gint cell[3];

		if (!rv->posed || !lrg_voxel_grid_contains_point(rv->grid, at, 0.0))
			continue;
		lrg_voxel_grid_to_local(rv->grid, at, in);
		cell[0] = (gint)floor(in[0]);
		cell[1] = (gint)floor(in[1]);
		cell[2] = (gint)floor(in[2]);
		if (lrg_voxel_grid_contains(rv->grid, cell[0], cell[1], cell[2]))
			return lrg_voxel_grid_get_voxel(rv->grid, cell[0], cell[1], cell[2], NULL);
	}
	return LRG_VOXEL_AIR;
}

/**
 * craft_client_rv_find: (skip)
 * @self: a client
 * @what: a block's name, * for anything
 * @radius: how far
 * @out_id: (out): the camper or car it is in
 * @cell: (out) (array fixed-size=3): its cell there
 *
 * The nearest fitting of a kind in the campers and cars about (0.97): what
 * is in them is in no chunk.
 *
 * Returns: whether there is one
 */
gboolean
craft_client_rv_find(
	CraftClient *self,
	const gchar *what,
	gdouble      radius,
	guint       *out_id,
	gint        *cell
){
	g_autoptr(GPatternSpec) spec = g_pattern_spec_new(what);
	GHashTableIter iter;
	gpointer value;
	gdouble best = radius;
	gboolean found = FALSE;

	if (self->rvs == NULL)
		return FALSE;
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Rv *rv = value;
		guint size[3];
		guint i;

		if (!rv->posed)
			continue;
		lrg_voxel_grid_get_size(rv->grid, &size[0], &size[1], &size[2]);
		for (i = 0; i < size[0] * size[1] * size[2]; i++)
		{
			gint at[3] = { (gint)(i % size[0]), (gint)(i / size[0] % size[1]), (gint)(i / size[0] / size[1]) };
			guint16 id = lrg_voxel_grid_get_voxel(rv->grid, at[0], at[1], at[2], NULL);
			const gchar *name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(self->registry, id) : NULL;
			gdouble mid[3];
			gdouble d;

			if (name == NULL || !g_pattern_spec_match_string(spec, name) || !craft_client_rv_middle(self, rv->id, at, mid))
				continue;
			d = sqrt((mid[0] - self->pos[0]) * (mid[0] - self->pos[0]) + (mid[1] - self->pos[1]) * (mid[1] - self->pos[1]) +
			         (mid[2] - self->pos[2]) * (mid[2] - self->pos[2]));
			if (d >= best)
				continue;
			best = d;
			*out_id = rv->id;
			memcpy(cell, at, sizeof(at));
			found = TRUE;
		}
	}
	return found;
}

/**
 * craft_client_rv_middle: (skip)
 * @self: a client
 * @id: a camper or a car's room
 * @cell: (array fixed-size=3): a cell of it
 * @at: (out) (array fixed-size=3): where the cell's middle is in the world
 *
 * Returns: whether it is known here
 */
gboolean
craft_client_rv_middle(
	CraftClient *self,
	guint        id,
	const gint  *cell,
	gdouble     *at
){
	Rv *rv = (self->rvs != NULL) ? g_hash_table_lookup(self->rvs, GUINT_TO_POINTER(id)) : NULL;
	gdouble in[3] = { cell[0] + 0.5, cell[1] + 0.5, cell[2] + 0.5 };

	if (rv == NULL || !rv->posed)
		return FALSE;
	lrg_voxel_grid_to_world(rv->grid, in, at);
	return TRUE;
}

/**
 * craft_client_rv_settle: (skip)
 * @self: a client
 * @near_: (array fixed-size=3): a place in a train car, as the server had it
 * @at: (out) (array fixed-size=3): where to stand in that car as it is now
 *
 * A moving car is drawn a little away from where the server had it when it
 * put somebody in.  The free place on its floor that is nearest to that.
 *
 * Returns: whether there is a car about, and room in it
 */
gboolean
craft_client_rv_settle(
	CraftClient   *self,
	const gdouble *near_,
	gdouble       *at
){
	GHashTableIter iter;
	gpointer value;
	gdouble best = 5.0;     /* as far as one goes before its place is heard of */
	gboolean found = FALSE;

	if (self->rvs == NULL)
		return FALSE;
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Rv *rv = value;
		guint size[3];
		gint c[3];

		if (rv->train == 0 || !rv->posed)
			continue;
		lrg_voxel_grid_get_size(rv->grid, &size[0], &size[1], &size[2]);
		for (c[1] = 1; c[1] + 1 < (gint)size[1]; c[1]++)
			for (c[2] = 1; c[2] + 1 < (gint)size[2]; c[2]++)
				for (c[0] = 1; c[0] + 1 < (gint)size[0]; c[0]++)
				{
					gdouble in[3] = { c[0] + 0.5, c[1] + 0.02, c[2] + 0.5 };
					gdouble p[3];
					gdouble d;

					if (lrg_voxel_grid_get_voxel(rv->grid, c[0], c[1], c[2], NULL) != LRG_VOXEL_AIR ||
					    lrg_voxel_grid_get_voxel(rv->grid, c[0], c[1] + 1, c[2], NULL) != LRG_VOXEL_AIR ||
					    lrg_voxel_grid_get_voxel(rv->grid, c[0], c[1] - 1, c[2], NULL) == LRG_VOXEL_AIR)
						continue;
					lrg_voxel_grid_to_world(rv->grid, in, p);
					d = sqrt((p[0] - near_[0]) * (p[0] - near_[0]) + (p[2] - near_[2]) * (p[2] - near_[2])) + 2.0 * fabs(p[1] - near_[1]);
					if (d >= best)
						continue;
					best = d;
					memcpy(at, p, sizeof(p));
					found = TRUE;
				}
	}
	return found;
}

/**
 * craft_client_rv_to_world: (skip)
 * @self: a client
 * @id: a camper's or car room's entity
 * @at: (array fixed-size=3): a place in it, in its own blocks
 * @out: (out caller-allocates) (array fixed-size=3): where that is now
 *
 * Returns: %FALSE when its interior is not known here (0.127)
 */
gboolean
craft_client_rv_to_world(
	CraftClient   *self,
	guint          id,
	const gdouble *at,
	gdouble       *out
){
	const Rv *rv = (self->rvs != NULL) ? g_hash_table_lookup(self->rvs, GUINT_TO_POINTER(id)) : NULL;

	if (rv == NULL || !rv->posed)
		return FALSE;
	lrg_voxel_grid_to_world(rv->grid, at, out);
	return TRUE;
}

/**
 * craft_client_rv_train: (skip)
 * @self: a client
 *
 * Returns: the train the player stands in a car of, 0: none (0.127)
 */
guint
craft_client_rv_train(
	CraftClient *self
){
	GHashTableIter iter;
	gpointer value;

	if (self->rvs == NULL)
		return 0;
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		const Rv *rv = value;

		if (rv->train != 0 && rv->posed && lrg_voxel_grid_contains_point(rv->grid, self->pos, 0.0))
			return rv->train;
	}
	return 0;
}

/**
 * craft_client_rv_in_car: (skip)
 * @self: a client
 *
 * Returns: whether the player stands in the room of a railway car (0.121)
 */
gboolean
craft_client_rv_in_car(
	CraftClient *self
){
	GHashTableIter iter;
	gpointer value;

	if (self->rvs == NULL)
		return FALSE;
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		const Rv *rv = value;

		if (rv->train != 0 && rv->posed && lrg_voxel_grid_contains_point(rv->grid, self->pos, 0.0))
			return TRUE;
	}
	return FALSE;
}

/**
 * craft_client_rv_blocks: (skip)
 * @self: a client
 * @from: (array fixed-size=3): where the line starts
 * @dir: (array fixed-size=3): its direction, unit length
 * @distance: how long it is
 *
 * Whether a camper or a car's room stands in a line.  The one @from is in
 * does not count: whoever sits in it looks out of its windows, and photo
 * mode's camera may show it from outside (0.88).
 *
 * Returns: whether one does
 */
gboolean
craft_client_rv_blocks(
	CraftClient   *self,
	const gdouble *from,
	const gdouble *dir,
	gdouble        distance
){
	GHashTableIter iter;
	gpointer value;

	if (self->rvs == NULL)
		return FALSE;
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Rv *rv = value;
		LrgVoxelRayHit hit;

		if (rv->posed && lrg_voxel_grid_contains_point(rv->grid, from, distance + 1.0) &&
		    !lrg_voxel_grid_contains_point(rv->grid, from, 0.1) &&
		    lrg_voxel_grid_raycast(rv->grid, LRG_VOXEL_RAY_VISIBLE, from, dir, distance, &hit))
			return TRUE;
	}
	return FALSE;
}

/**
 * craft_client_rv_hides: (skip)
 * @self: a client
 * @from: (array fixed-size=3): the start of a line
 * @dir: (array fixed-size=3): its direction, unit length
 * @distance: how long it is
 *
 * Whether anything solid of a camper or a car stands in a line, the one
 * @from is in as well (0.97): its cupboards hide who sits behind them.
 *
 * Returns: whether something does
 */
gboolean
craft_client_rv_hides(
	CraftClient   *self,
	const gdouble *from,
	const gdouble *dir,
	gdouble        distance
){
	GHashTableIter iter;
	gpointer value;

	if (self->rvs == NULL)
		return FALSE;
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Rv *rv = value;
		LrgVoxelRayHit hit;

		gdouble at[3] = { from[0], from[1], from[2] };
		gdouble left = distance;
		guint k;

		if (!rv->posed || !lrg_voxel_grid_contains_point(rv->grid, from, distance + 1.0))
			continue;
		/* (through its windows one sees: on from behind the pane) */
		for (k = 0; k < 8 && left > 0.0 && lrg_voxel_grid_raycast(rv->grid, LRG_VOXEL_RAY_COLLIDABLE, at, dir, left, &hit); k++)
		{
			gdouble on = hit.distance + 0.5;

			if (lrg_voxel_block_registry_get_light_opacity(self->registry, hit.id) != 0)
				return TRUE;
			at[0] += dir[0] * on;
			at[1] += dir[1] * on;
			at[2] += dir[2] * on;
			left -= on;
		}
	}
	return FALSE;
}

/**
 * craft_client_rv_foreach: (skip)
 * @self: a client
 * @func: called with each interior drawn this frame, at its place
 * @data: for @func
 */
void
craft_client_rv_foreach(
	CraftClient  *self,
	void        (*func) (CraftClient  *self,
	                     LrgVoxelGrid *grid,
	                     gpointer      data),
	gpointer      data
){
	GHashTableIter iter;
	gpointer value;

	if (self->rvs == NULL)
		return;
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Rv *rv = value;

		if (!rv->posed)
			continue;
		/* as craft_client_rv_draw() has it */
		if (rv->train == 0 || rv->bare || rv->inside)
			func(self, rv->grid, data);
		else if (rv->outside != NULL)
			func(self, rv->outside, data);
	}
}

/**
 * craft_client_rv_set_block: (skip)
 * @self: a client
 * @id: a camper
 * @x: grid X
 * @y: grid Y
 * @z: grid Z
 * @block: the block predicted (the server's word follows)
 * @state: its state
 */
void
craft_client_rv_set_block(
	CraftClient *self,
	guint        id,
	gint         x,
	gint         y,
	gint         z,
	guint16      block,
	guint16      state
){
	Rv *rv = (self->rvs != NULL) ? g_hash_table_lookup(self->rvs, GUINT_TO_POINTER(id)) : NULL;

	if (rv != NULL)
		lrg_voxel_grid_set_voxel(rv->grid, x, y, z, block, state);
}

/* fittings_of: the blocks of an interior that are drawn as models, looked
 * for again when the interior changed */
static void
fittings_of(
	CraftClient *self,
	Rv          *rv
){
	guint sx;
	guint sy;
	guint sz;
	guint x;
	guint y;
	guint z;

	if (rv->fittings != NULL && rv->fittings_serial == lrg_voxel_grid_get_serial(rv->grid))
		return;
	if (rv->fittings == NULL)
		rv->fittings = g_array_new(FALSE, FALSE, sizeof(Fitting));
	g_array_set_size(rv->fittings, 0);
	rv->fittings_serial = lrg_voxel_grid_get_serial(rv->grid);
	lrg_voxel_grid_get_size(rv->grid, &sx, &sy, &sz);
	for (y = 0; y < sy; y++)
		for (z = 0; z < sz; z++)
			for (x = 0; x < sx; x++)
			{
				guint16 state = 0;
				guint16 id = lrg_voxel_grid_get_voxel(rv->grid, (gint)x, (gint)y, (gint)z, &state);
				Fitting f;

				f.model = craft_client_machines_model_of(self, id, state, &f.instance, NULL);
				if (f.model == 0)
					continue;
				f.cell[0] = (gint)x;
				f.cell[1] = (gint)y;
				f.cell[2] = (gint)z;
				g_array_append_val(rv->fittings, f);
			}
}

/**
 * craft_client_rv_gather: (skip)
 * @self: a client, between craft_client_models_begin() and the first pass
 *
 * Adds the fridges and generators in campers and train cars to this frame's
 * models: the interior's mesh leaves them out, as the world's does.
 */
void
craft_client_rv_gather(
	CraftClient *self
){
	GHashTableIter iter;
	gpointer value;
	guint i;

	if (self->rvs == NULL)
		return;
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Rv *rv = value;

		if (!rv->posed || (rv->train != 0 && !rv->bare && !rv->inside))
			continue;
		fittings_of(self, rv);
		for (i = 0; i < rv->fittings->len; i++)
		{
			const Fitting *f = &g_array_index(rv->fittings, Fitting, i);
			CraftClientModelInstance instance = f->instance;
			gdouble local[3];

			local[0] = f->cell[0] + 0.5;
			local[1] = f->cell[1];
			local[2] = f->cell[2] + 0.5;
			lrg_voxel_grid_to_world(rv->grid, local, instance.pos);
			instance.yaw += (gfloat)(rv->yaw * 180.0 / G_PI);
			craft_client_models_add(self, f->model, &instance);
		}
	}
}

/**
 * craft_client_rv_draw: (skip)
 * @self: a client
 * @transparent: the transparent pass (windows) or the opaque one
 *
 * Draws every camper in view, inside the 3D pass.
 */
void
craft_client_rv_draw(
	CraftClient *self,
	gboolean     transparent
){
	GHashTableIter iter;
	gpointer value;

	if (self->rvs == NULL || self->renderer == NULL)
		return;
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Rv *rv = value;

		if (!rv->posed)
			continue;
		/* 0.74: from outside a closed car is its model and these doors */
		if (rv->train != 0 && !rv->bare && !rv->inside)
		{
			if (rv->outside != NULL)
				lrg_voxel_renderer_draw_grid(self->renderer, rv->outside, transparent);
			continue;
		}
		lrg_voxel_renderer_draw_grid(self->renderer, rv->grid, transparent);
	}
	/* the aimed block's outline, turned with its camper */
	if (!transparent && self->rv_has_target)
	{
		Rv *rv = g_hash_table_lookup(self->rvs, GUINT_TO_POINTER(self->rv_target_id));
		gfloat m[16];

		if (rv != NULL)
		{
			lrg_voxel_grid_get_model_matrix(rv->grid, self->origin, m);
			rlDrawRenderBatchActive();
			rlPushMatrix();
			rlMultMatrixf(m);
			DrawCubeWires((Vector3){ self->rv_target.x + 0.5f, self->rv_target.y + 0.5f, self->rv_target.z + 0.5f },
			              1.01f, 1.01f, 1.01f, (Color){ 20, 20, 20, 200 });
			rlDrawRenderBatchActive();
			rlPopMatrix();
		}
	}
}

/**
 * craft_client_rv_is_camper: (skip)
 * @self: a client
 * @id: an entity
 *
 * Returns: whether it is a camper whose interior is drawn (its model is not)
 */
gboolean
craft_client_rv_is_camper(
	CraftClient *self,
	guint        id
){
	return self->rvs != NULL && g_hash_table_contains(self->rvs, GUINT_TO_POINTER(id));
}

/**
 * craft_client_rv_car: (skip)
 * @self: a client
 * @id: an entity
 * @train: (out): the train it is a car's room of
 * @car: (out): which car
 * @below: (out): the player stands lower than its floor, beside it
 *
 * Returns: whether it is one (not a camper)
 */
gboolean
craft_client_rv_car(
	CraftClient *self,
	guint        id,
	guint       *train,
	guint       *car,
	gboolean    *below
){
	Rv *rv = (self->rvs != NULL) ? g_hash_table_lookup(self->rvs, GUINT_TO_POINTER(id)) : NULL;
	gdouble l[3];

	if (rv == NULL || rv->train == 0)
		return FALSE;
	lrg_voxel_grid_to_local(rv->grid, self->pos, l);
	*train = rv->train;
	*car = rv->car;
	*below = l[1] < 1.6;
	return TRUE;
}

/**
 * craft_client_rv_car_side: (skip)
 * @self: a client
 * @train: a train
 * @car: a livable car of it
 * @from: (array fixed-size=3): somebody
 * @at: (out) (array fixed-size=3): the place on its floor's edge nearest to them
 *
 * Returns: whether its room is known here (0.97)
 */
gboolean
craft_client_rv_car_side(
	CraftClient   *self,
	guint          train,
	guint          car,
	const gdouble *from,
	gdouble       *at
){
	GHashTableIter iter;
	gpointer value;

	if (self->rvs == NULL)
		return FALSE;
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Rv *rv = value;
		gdouble l[3];
		guint sx;
		guint sz;

		if (!rv->posed || rv->train != train || rv->car != car)
			continue;
		lrg_voxel_grid_get_size(rv->grid, &sx, NULL, &sz);
		lrg_voxel_grid_to_local(rv->grid, from, l);
		l[0] = CLAMP(l[0], 0.4, sx - 0.4);
		l[1] = 1.7;
		l[2] = CLAMP(l[2], 0.4, sz - 0.4);
		lrg_voxel_grid_to_world(rv->grid, l, at);
		return TRUE;
	}
	return FALSE;
}

/**
 * craft_client_rv_has_car: (skip)
 * @self: a client
 * @train: a train
 * @car: a car of it
 * @inside: (out): the car's own model is not to be drawn
 *
 * Returns: whether its room is known here (and is what one aims at)
 */
gboolean
craft_client_rv_has_car(
	CraftClient *self,
	guint        train,
	guint        car,
	gboolean    *inside
){
	GHashTableIter iter;
	gpointer value;

	*inside = FALSE;
	if (self->rvs == NULL)
		return FALSE;
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Rv *rv = value;

		if (rv->train != train || rv->car != car || !rv->posed)
			continue;
		*inside = rv->inside && !rv->bare;
		return TRUE;
	}
	return FALSE;
}

/**
 * craft_client_rv_indoors: (skip)
 * @self: a client
 *
 * Returns: whether the eye is in a camper or a car, under its roof (0.74:
 *   no rain falls there)
 */
gboolean
craft_client_rv_indoors(
	CraftClient *self
){
	GHashTableIter iter;
	gpointer value;
	gdouble eye[3];
	gdouble dir[3];

	if (self->rvs == NULL)
		return FALSE;
	craft_client_eye(self, eye, dir);
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Rv *rv = value;
		gdouble l[3];
		guint sy;
		gint y;

		if (!rv->posed || !lrg_voxel_grid_contains_point(rv->grid, eye, 0.0))
			continue;
		lrg_voxel_grid_to_local(rv->grid, eye, l);
		lrg_voxel_grid_get_size(rv->grid, NULL, &sy, NULL);
		for (y = (gint)floor(l[1]) + 1; y < (gint)sy; y++)
			if (lrg_voxel_grid_get_voxel(rv->grid, (gint)floor(l[0]), y, (gint)floor(l[2]), NULL) != LRG_VOXEL_AIR)
				return TRUE;
	}
	return FALSE;
}

/**
 * craft_client_rv_nearest_climate: (skip)
 * @self: a client
 * @range: blocks
 * @out_pos: (out) (array fixed-size=3): where it is
 *
 * The nearest camper within @range whose heater/AC runs (0.66: its hum).
 *
 * Returns: whether there is one
 */
gboolean
craft_client_rv_nearest_climate(
	CraftClient *self,
	gdouble      range,
	gdouble     *out_pos
){
	GHashTableIter iter;
	gpointer v;
	gdouble best = range * range;
	gboolean found = FALSE;

	if (self->rvs == NULL)
		return FALSE;
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Rv *rv = v;
		gdouble d2;

		if (!rv->climate || !rv->posed)
			continue;
		d2 = (rv->pos[0] - self->pos[0]) * (rv->pos[0] - self->pos[0]) +
		     (rv->pos[1] - self->pos[1]) * (rv->pos[1] - self->pos[1]) +
		     (rv->pos[2] - self->pos[2]) * (rv->pos[2] - self->pos[2]);
		if (d2 < best)
		{
			best = d2;
			memcpy(out_pos, rv->pos, 3 * sizeof(gdouble));
			found = TRUE;
		}
	}
	return found;
}

/* how one gets from a railway car into its cab, in the words of what is in the hands */
static const gchar *
cab_hint(
	CraftClient *self,
	gchar       *out,
	gsize        size
){
	const gchar *glyph = craft_pad_connected(self->pad) ? craft_pad_glyph(self->pad, CRAFT_KEY_GO_INSIDE) : NULL;
	g_autofree gchar *key = craft_config_get_string(self->config, "client.controls.keys.go_inside");

	g_snprintf(out, size, "   %s to the cab", (glyph != NULL) ? glyph : key);
	return out;
}

/**
 * craft_client_rv_hud: (skip)
 * @self: a client
 *
 * Returns: (transfer full) (nullable): the camper the player stands in,
 *   its battery, water and systems, for the HUD
 */
gchar *
craft_client_rv_hud(
	CraftClient *self
){
	GHashTableIter iter;
	gpointer value;

	if (self->rvs == NULL)
		return NULL;
	g_hash_table_iter_init(&iter, self->rvs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Rv *rv = value;
		CraftClientEntity *e;
		const CraftVehicleSpec *spec;
		gchar hint[64];

		if (!rv->posed || !lrg_voxel_grid_contains_point(rv->grid, self->pos, 0.0))
			continue;
		e = g_hash_table_lookup(self->entities, GUINT_TO_POINTER(rv->id));
		spec = (e != NULL) ? craft_client_vehicle_spec(self, e) : NULL;
		if (spec == NULL)
			continue;
		return g_strdup_printf("%s   battery %.0f %%   water %.0f L%s%s%s", spec->label,
		                       spec->battery > 0.0 ? rv->battery / spec->battery * 100.0 : 0.0, rv->water / 1000.0,
		                       rv->generator ? "   generator running" : "",
		                       rv->climate ? "   heater/AC on" : "", (rv->train != 0) ? cab_hint(self, hint, sizeof(hint)) : "");
	}
	return NULL;
}
