/* craft-client-floodlights.c - beams: light towers, floodlights and work
 * lights shine as spot lights
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Block light (the voxel flood fill) lights every lamp evenly all round;
 * a floodlight is a beam.  Each frame the client gives the lit shader a
 * few spot lights (libregnum's LrgLightSet) beside the point lights the
 * voxel lighting keeps for emitters:
 *
 *   light towers   a towed light tower with its lights on: four beams from
 *                  the top of its mast, fanned across its front and tilted
 *                  down onto the ground round it.
 *   floodlights    a lit floodlight block: a beam out of its lens, away
 *                  from whoever set it down (its front looks at them),
 *                  tilted down.
 *   work lights    a lit work light: a shorter, wider beam the same way.
 *
 * Nearest first, MAX_BEAMS at most; the light set's own limits then pick
 * what reaches the screen.  Beams are client-side only: monsters keep
 * away from block light and from lit light towers (the server's rules).
 * Everything here runs on the main thread.
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>

#define MAX_BEAMS       (12)
#define EMITTER_RANGE   (64.0)
#define TOWER_RANGE     (96.0)

/* a beam to add: where, which way, how far and how wide */
typedef struct
{
	gdouble    pos[3];
	GrlVector3 dir;
	gfloat     radius;
	gfloat     inner;
	gfloat     outer;
	gfloat     intensity;
	gdouble    distance;
} Beam;

static gint
beam_nearer(
	gconstpointer a,
	gconstpointer b
){
	const Beam *x = a;
	const Beam *y = b;

	return (x->distance < y->distance) ? -1 : (x->distance > y->distance) ? 1 : 0;
}

/* a direction from a heading (degrees, the physics' convention: forward
 * is (-sin, -cos)) and a downward tilt (degrees) */
static GrlVector3
heading_dir(
	gdouble yaw,
	gdouble tilt
){
	gdouble r = yaw * G_PI / 180.0;
	gdouble t = tilt * G_PI / 180.0;
	GrlVector3 d;

	d.x = (gfloat)(-sin(r) * cos(t));
	d.y = (gfloat)(-sin(t));
	d.z = (gfloat)(-cos(r) * cos(t));
	return d;
}

/* the physics heading a block facing looks along: facing 0 looks -Z
 * (heading 0), 1 +X (heading 270), 2 +Z (180), 3 -X (90) */
static gdouble
facing_heading(
	guint facing
){
	static const gdouble headings[4] = { 0.0, 270.0, 180.0, 90.0 };

	return headings[facing & 3];
}

/**
 * craft_client_floodlights_clear: (skip)
 * @self: a client
 *
 * Removes the beams added last frame from the light set.
 */
void
craft_client_floodlights_clear(
	CraftClient *self
){
	guint i;

	if (self->spot_ids == NULL)
		return;
	for (i = 0; i < self->spot_ids->len; i++)
		if (self->lights != NULL)
			lrg_light_set_remove_point_light(self->lights, g_array_index(self->spot_ids, guint, i));
	g_array_set_size(self->spot_ids, 0);
}

/**
 * craft_client_floodlights_frame: (skip)
 * @self: a client in a world
 * @eye: the eye, world space
 *
 * Replaces last frame's beams with this frame's (after the voxel
 * lighting synced its point lights).
 */
void
craft_client_floodlights_frame(
	CraftClient   *self,
	const gdouble *eye
){
	g_autoptr(GArray) beams = g_array_new(FALSE, FALSE, sizeof(Beam));
	GHashTableIter iter;
	gpointer v;
	guint16 flood = lrg_voxel_block_registry_lookup(self->registry, "floodlight");
	guint16 work = lrg_voxel_block_registry_lookup(self->registry, "work_light");
	GrlColor white = { 235, 244, 255, 255 };
	guint i;

	if (self->spot_ids == NULL)
		self->spot_ids = g_array_new(FALSE, FALSE, sizeof(guint));
	craft_client_floodlights_clear(self);
	if (self->lights == NULL)
		return;

	/* 1. light towers with their lights on */
	g_hash_table_iter_init(&iter, self->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftClientEntity *e = v;
		const CraftVehicleSpec *spec = craft_client_vehicle_spec(self, e);
		gdouble at[3];
		gdouble yaw;
		gdouble d;
		gint k;

		if (spec == NULL || spec->floodlights == 0 || !e->lights)
			continue;
		memcpy(at, e->pos, sizeof(at));
		yaw = e->yaw;
		/* the trailer this client is pulling draws (and shines) where it is drawn */
		if (self->driving && e->id == self->ttrailer && e->towed_by == self->vehicle)
		{
			memcpy(at, self->tstate.pos, sizeof(at));
			yaw = self->tstate.yaw;
		}
		d = sqrt((at[0] - eye[0]) * (at[0] - eye[0]) + (at[2] - eye[2]) * (at[2] - eye[2]));
		if (d > TOWER_RANGE)
			continue;
		for (k = 0; k < (gint)MIN(spec->floodlights, 4u); k++)
		{
			static const gdouble fan[4] = { -55.0, -18.0, 18.0, 55.0 };
			Beam b;

			b.pos[0] = at[0];
			b.pos[1] = at[1] + spec->mast;
			b.pos[2] = at[2];
			b.dir = heading_dir(yaw + fan[k], 30.0);
			b.radius = 48.0f;
			b.inner = 22.0f;
			b.outer = 40.0f;
			b.intensity = 2.5f;   /* LED tower heads: far brighter than a lamp */
			b.distance = d;
			g_array_append_val(beams, b);
		}
	}

	/* 2. lit floodlight and work light blocks among the emitters */
	if (self->lighting != NULL && (flood != LRG_VOXEL_AIR || work != LRG_VOXEL_AIR))
	{
		g_autoptr(GArray) emitters = lrg_voxel_lighting_get_emitters(self->lighting, eye[0], eye[1], eye[2], EMITTER_RANGE, 64);

		for (i = 0; emitters != NULL && i < emitters->len; i++)
		{
			const LrgVoxelEmitter *em = &g_array_index(emitters, LrgVoxelEmitter, i);
			guint16 state;
			guint facing;
			gdouble heading;
			Beam b;

			if (em->id != flood && em->id != work)
				continue;
			state = lrg_voxel_world_get_state(self->world, em->x, em->y, em->z);
			facing = lrg_voxel_block_registry_facing_of(self->registry, em->id, state);
			/* a block's front looks at whoever set it down; a floodlight or a
			 * work light shines the other way, where they were looking (its
			 * lens is on its back) */
			heading = facing_heading(facing) + 180.0;
			b.dir = heading_dir(heading, (em->id == flood) ? 20.0 : 12.0);
			b.pos[0] = em->x + 0.5 + b.dir.x * 0.45;
			b.pos[1] = em->y + 0.6;
			b.pos[2] = em->z + 0.5 + b.dir.z * 0.45;
			b.radius = (em->id == flood) ? 36.0f : 18.0f;
			b.inner = (em->id == flood) ? 16.0f : 28.0f;
			b.outer = (em->id == flood) ? 30.0f : 50.0f;
			b.intensity = (em->id == flood) ? 2.0f : 1.4f;
			b.distance = em->distance;
			g_array_append_val(beams, b);
		}
	}

	/* 3. the nearest MAX_BEAMS, into the light set */
	g_array_sort(beams, beam_nearer);
	for (i = 0; i < beams->len && i < MAX_BEAMS; i++)
	{
		const Beam *b = &g_array_index(beams, Beam, i);
		guint id = lrg_light_set_add_point_light(self->lights, b->pos[0], b->pos[1], b->pos[2], &white, b->radius);

		lrg_light_set_set_spot_light(self->lights, id, &b->dir, b->inner, b->outer);
		lrg_light_set_set_point_light_intensity(self->lights, id, b->intensity);
		g_array_append_val(self->spot_ids, id);
		if (self->trace != NULL)
			craft_client_trace_add_beam(self, b->pos, &b->dir, b->radius, b->inner, b->outer, b->intensity);
	}
}
