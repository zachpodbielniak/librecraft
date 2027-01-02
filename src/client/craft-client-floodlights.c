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
 *   held things    (0.95) what a player holds in either hand, you or another:
 *                  a flashlight's beam where they look, a torch's or a
 *                  lantern's light all round.
 *
 * Nearest first, MAX_BEAMS at most; the light set's own limits then pick
 * what reaches the screen.  Beams are client-side only: monsters keep
 * away from block light and from lit light towers (the server's rules).
 * Everything here runs on the main thread.
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>

#define MAX_BEAMS       (32)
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
	gboolean   round;      /* it shines all round: no beam */
	GrlColor   color;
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

/*
 * add_held:
 *
 * The light of an item in a hand (0.95).  It comes from the holder's head
 * rather than the hand: next to the thing itself (and to the other hand's)
 * it would only burn that out.
 */
static void
add_held(
	GArray             *beams,
	const CraftItemDef *def,
	const gdouble      *head,
	gdouble             yaw,
	gdouble             pitch,
	const gdouble      *eye
){
	Beam b;
	guint glow;
	guint beam;

	if (!craft_client_hands_light(def, &glow, &beam))
		return;
	memset(&b, 0, sizeof(b));
	memcpy(b.pos, head, sizeof(b.pos));
	b.distance = sqrt((head[0] - eye[0]) * (head[0] - eye[0]) + (head[2] - eye[2]) * (head[2] - eye[2]));
	if (b.distance > EMITTER_RANGE)
		return;
	if (beam > 0)
	{
		b.dir = heading_dir(yaw, -pitch);
		b.radius = (gfloat)beam;
		b.inner = 13.0f;
		b.outer = 25.0f;
		b.intensity = 2.4f;
		b.color = (GrlColor){ 235, 244, 255, 255 };
	}
	else
	{
		b.round = TRUE;
		b.pos[1] += 0.3;
		b.radius = (gfloat)glow + 1.0f;
		b.intensity = 1.5f * (gfloat)glow / 15.0f;
		/* its own colour, paler */
		b.color = (GrlColor){ (guint8)(128 + def->color[0] / 2), (guint8)(128 + def->color[1] / 2), (guint8)(128 + def->color[2] / 2), 255 };
	}
	g_array_append_val(beams, b);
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

/* where a train's lamps are gathered */
typedef struct
{
	GArray        *beams;
	const gdouble *eye;
} LampWalk;

/* what each lamp of a train throws.  Those on the two sides of a car are one
 * light over its roof: thirty cars would fill the list */
static void
add_train_lamp(
	const gdouble *pos,
	gdouble        heading,
	gdouble        tilt,
	guint          which,
	gpointer       user_data
){
	LampWalk *w = user_data;
	GrlColor cold = { 235, 244, 255, 255 };
	GrlColor warm = { 255, 214, 160, 255 };
	gdouble d = hypot(pos[0] - w->eye[0], pos[2] - w->eye[2]);
	Beam b;

	if (d > TOWER_RANGE)
		return;
	memcpy(b.pos, pos, sizeof(b.pos));
	b.dir = heading_dir(heading, tilt);
	b.distance = d;
	b.round = FALSE;
	b.color = cold;
	switch (which)
	{
	case CRAFT_TRAIN_LIGHTS_HEAD:
		b.radius = 110.0f;
		b.inner = 12.0f;
		b.outer = 28.0f;
		b.intensity = 6.0f;
		/* (the one that matters most: never left out for a farther car's) */
		b.distance = d * 0.25;
		break;
	case CRAFT_TRAIN_LIGHTS_INSIDE:
		b.round = TRUE;
		b.color = warm;
		b.radius = 10.0f;
		b.inner = b.outer = 0.0f;
		b.intensity = 1.5f;
		break;
	case CRAFT_TRAIN_LIGHTS_OUTSIDE:
		b.color = warm;
		b.radius = 11.0f;
		b.inner = 40.0f;
		b.outer = 75.0f;
		b.intensity = 1.4f;
		break;
	default:
		b.radius = 75.0f;
		b.inner = 34.0f;
		b.outer = 60.0f;
		b.intensity = 3.0f;
		break;
	}
	g_array_append_val(w->beams, b);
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
			b.round = FALSE;
			b.color = white;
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
			b.round = FALSE;
			b.color = white;
			g_array_append_val(beams, b);
		}
	}

	/* 3. what players hold */
	if (!self->dead)
	{
		gdouble head[3] = { self->pos[0], self->pos[1] + 1.6, self->pos[2] };

		add_held(beams, craft_client_held(self), head, self->yaw, self->pitch, eye);
		add_held(beams, craft_client_offhand(self), head, self->yaw, self->pitch, eye);
	}
	g_hash_table_iter_init(&iter, self->players);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftRemotePlayer *p = v;
		gdouble head[3] = { p->pos[0], p->pos[1] + 1.6, p->pos[2] };

		for (i = 0; i < 2; i++)
			if (p->held[i] != CRAFT_ITEM_NONE)
				add_held(beams, craft_item_registry_get(self->items, p->held[i]), head, p->yaw, p->pitch, eye);
	}

	/* 4. trains (0.127) */
	{
		LampWalk walk = { beams, eye };

		craft_client_trains_lamps(self, add_train_lamp, &walk);
	}

	/* 5. the nearest MAX_BEAMS, into the light set */
	g_array_sort(beams, beam_nearer);
	for (i = 0; i < beams->len && i < MAX_BEAMS; i++)
	{
		const Beam *b = &g_array_index(beams, Beam, i);
		guint id = lrg_light_set_add_point_light(self->lights, b->pos[0], b->pos[1], b->pos[2], &b->color, b->radius);

		if (!b->round)
			lrg_light_set_set_spot_light(self->lights, id, &b->dir, b->inner, b->outer);
		lrg_light_set_set_point_light_intensity(self->lights, id, b->intensity);
		g_array_append_val(self->spot_ids, id);
		if (self->trace != NULL && !b->round)
			craft_client_trace_add_beam(self, b->pos, &b->dir, b->radius, b->inner, b->outer, b->intensity);
	}
}
