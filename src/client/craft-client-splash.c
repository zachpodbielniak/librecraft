/*
 * craft-client-splash.c - splash spray and ripples on fluids
 *
 * The client's half of moving fluid you can see (the texture's flow is
 * the other half, in the renderer). libregnum's LrgVoxelFluidFx does the
 * work: waterfalls' feet spray and ring, running surfaces ring with the
 * current (both found by the mesher, so they cost nothing to look for),
 * and this file adds the game's own events: the player, a mob or an item
 * falling in, and the wake of anything swimming at the surface.  Those
 * events also make their sounds here (craft_client_audio_splash(), and a
 * stroke while the player swims); the sounds play whatever the particle
 * setting, the spray only when it is on.
 *
 * Everything here is visual and runs on the client's main thread, the
 * one that owns the client's world copy. The amount follows
 * client.graphics.particles (all, decreased, minimal, off). A paused
 * single-player world freezes the spray in the air.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>

/* how often a swimmer at the surface leaves a ring, seconds */
#define WAKE_EVERY     (0.22)
/* a fall into fluid faster than this (blocks per second) splashes */
#define SPLASH_SPEED   (2.5)
/* entity moves (20 a second) between two wake rings */
#define ENTITY_WAKE    (5)
/* seconds between two swim-stroke sounds while the player swims */
#define SWIM_EVERY     (0.65)

/*
 * particle_level:
 *
 * client.graphics.particles as a number: 3 all, 2 decreased, 1 minimal,
 * 0 off.
 */
static guint
particle_level(
	CraftClient *self
){
	g_autofree gchar *v = craft_config_get_string(self->config, "client.graphics.particles");

	if (g_strcmp0(v, "off") == 0)
		return 0;
	if (g_strcmp0(v, "minimal") == 0)
		return 1;
	if (g_strcmp0(v, "decreased") == 0)
		return 2;
	return 3;
}

/*
 * apply_level:
 *
 * The caps and reach of a particle level: everything within 32 blocks,
 * fewer within 20, or only the game's own splashes (no ambient spray at
 * waterfalls and rivers) with small caps.
 */
static void
apply_level(
	CraftClient *self,
	guint        level
){
	LrgVoxelFluidFx *fx = self->fluid_fx;
	gboolean ambient = (level >= 2);

	if (level == self->fluid_fx_level)
		return;
	self->fluid_fx_level = level;
	switch (level)
	{
	case 3:
		lrg_voxel_fluid_fx_set_max_particles(fx, 2048);
		lrg_voxel_fluid_fx_set_max_ripples(fx, 256);
		lrg_voxel_fluid_fx_set_range(fx, 32.0);
		break;
	case 2:
		lrg_voxel_fluid_fx_set_max_particles(fx, 512);
		lrg_voxel_fluid_fx_set_max_ripples(fx, 96);
		lrg_voxel_fluid_fx_set_range(fx, 20.0);
		break;
	case 1:
		lrg_voxel_fluid_fx_set_max_particles(fx, 128);
		lrg_voxel_fluid_fx_set_max_ripples(fx, 32);
		break;
	default:
		lrg_voxel_fluid_fx_clear(fx);
		break;
	}
	if (lrg_voxel_fluid_fx_get_ambient(fx) != ambient)
		lrg_voxel_fluid_fx_set_ambient(fx, ambient);
}

/*
 * craft_client_splash_init:
 *
 * Creates the effects for the client's world copy (which lives as long as
 * the client: leaving a world clears it in place, and so these).
 */
void
craft_client_splash_init(
	CraftClient *self
){
	self->fluid_fx = lrg_voxel_fluid_fx_new(self->world);
	/* any seed will do (it is only spray), but a fixed one makes
	 * screenshots repeatable */
	lrg_voxel_fluid_fx_set_seed(self->fluid_fx, 0x1c0ffee);
	self->fluid_fx_level = G_MAXUINT;
	apply_level(self, particle_level(self));
}

/*
 * craft_client_splash_shutdown:
 *
 * Frees the effects; called while the window is still open, since their
 * two small textures go with its GL context.
 */
void
craft_client_splash_shutdown(
	CraftClient *self
){
	g_clear_object(&self->fluid_fx);
}

/*
 * craft_client_splash_reset:
 *
 * Leaving a world: nothing of its spray may show in the next one.
 */
void
craft_client_splash_reset(
	CraftClient *self
){
	if (self->fluid_fx != NULL)
		lrg_voxel_fluid_fx_clear(self->fluid_fx);
	self->wake_timer = 0.0;
	self->swim_timer = 0.0;
}

/*
 * craft_client_splash_frame:
 *
 * One frame: the particle setting, the sky's light, and the update (the
 * waterfalls and rivers near @eye come from the renderer's meshes).
 */
void
craft_client_splash_frame(
	CraftClient   *self,
	const gdouble *eye,
	gfloat         daylight
){
	guint level;

	if (self->fluid_fx == NULL)
		return;
	level = particle_level(self);
	apply_level(self, level);
	if (level == 0)
		return;
	lrg_voxel_fluid_fx_set_daylight(self->fluid_fx, daylight);
	/* a paused world holds its spray where it is */
	lrg_voxel_fluid_fx_update(self->fluid_fx, craft_client_world_paused(self) ? 0.0f : GetFrameTime(),
	                          self->renderer, eye[0], eye[1], eye[2]);
}

/*
 * craft_client_splash_draw:
 *
 * Draws the spray and rings; inside the 3D mode, after the world and its
 * models, so rings show on the water.
 */
void
craft_client_splash_draw(
	CraftClient *self
){
	if (self->fluid_fx == NULL || self->fluid_fx_level == 0)
		return;
	lrg_voxel_fluid_fx_draw(self->fluid_fx, self->renderer);
}

/*
 * craft_client_splash_describe:
 *
 * The F3 overlay's line: what is in flight and how many waterfalls and
 * river cells play near the eye.
 */
gchar *
craft_client_splash_describe(
	CraftClient *self
){
	if (self->fluid_fx == NULL || self->fluid_fx_level == 0)
		return g_strdup("Splashes: off");
	return g_strdup_printf("Splashes: %u drops, %u rings, %u emitters",
	                       lrg_voxel_fluid_fx_get_particle_count(self->fluid_fx),
	                       lrg_voxel_fluid_fx_get_ripple_count(self->fluid_fx),
	                       lrg_voxel_fluid_fx_get_emitter_count(self->fluid_fx));
}

/*
 * craft_client_splash_player:
 *
 * The local player's splashes, from one physics step: falling in
 * (@was_fraction was dry, @wet is wet, falling fast enough) throws spray
 * and a ring sized by the speed; swimming or wading with the surface
 * across the body leaves a ring every WAKE_EVERY seconds while moving.
 */
void
craft_client_splash_player(
	CraftClient               *self,
	gdouble                    was_fraction,
	const LrgVoxelFluidSample *wet,
	gdouble                    dt
){
	gboolean fx = (self->fluid_fx != NULL && self->fluid_fx_level != 0);
	gdouble speed;

	if (wet->fluid == LRG_VOXEL_AIR || self->flying || self->mode == CRAFT_GAME_MODE_SPECTATOR)
	{
		self->wake_timer = 0.0;
		self->swim_timer = 0.0;
		return;
	}
	/* 1. getting in: falling in splashes by the speed, wading in plops */
	if (was_fraction < 0.05 && wet->fraction >= 0.05)
	{
		gboolean falling = (self->vel[1] < -SPLASH_SPEED);
		gfloat strength = falling ? (gfloat)CLAMP(-self->vel[1] / 6.0, 0.3, 3.0) : 0.2f;

		craft_client_audio_splash(self, wet->fluid, strength, NULL);
		if (fx && falling)
			lrg_voxel_fluid_fx_splash(self->fluid_fx, self->pos[0], wet->surface, self->pos[2], wet->fluid,
			                          strength);
	}

	/* 2. a wake (and the sound of swimming) while the surface is across
	 * the body */
	speed = sqrt(self->vel[0] * self->vel[0] + self->vel[2] * self->vel[2]);
	if (wet->fraction <= 0.05 || wet->fraction >= 0.95 || speed < 0.8)
	{
		self->wake_timer = 0.0;
		self->swim_timer = 0.0;
		return;
	}
	self->swim_timer += dt;
	if (self->swim_timer >= SWIM_EVERY)
	{
		self->swim_timer = 0.0;
		craft_client_audio_play(self, CRAFT_SOUND_SWIM, NULL);
	}
	if (!fx)
		return;
	self->wake_timer += dt;
	if (self->wake_timer < WAKE_EVERY)
		return;
	self->wake_timer = 0.0;
	lrg_voxel_fluid_fx_ripple(self->fluid_fx, self->pos[0], wet->surface, self->pos[2], wet->fluid,
	                          (gfloat)MIN(0.6 + speed * 0.1, 1.2));
}

/*
 * craft_client_splash_entity:
 *
 * A mob's or an item's splashes, on each move the server sends (twenty a
 * second): falling into fluid splashes (an item lightly) and is heard,
 * and moving at the surface leaves a ring every few moves.
 */
void
craft_client_splash_entity(
	CraftClient       *self,
	CraftClientEntity *e
){
	gboolean item = (e->item != 0);
	gboolean fx = (self->fluid_fx != NULL && self->fluid_fx_level != 0);
	gdouble  now_surface = 0.0;
	gdouble  dx;
	gdouble  dz;
	guint16  now;
	guint16  before;

	if (!fx && self->audio == NULL)
		return;
	now = lrg_voxel_fluid_at_point(self->world, e->pos[0], e->pos[1] + 0.1, e->pos[2], &now_surface);
	if (now == LRG_VOXEL_AIR)
		return;
	/* fluid_at_point() accepted the point, so it floors safely: a falling
	 * column is part air (it counts as wet only up to its amount), so
	 * something falling down a waterfall would seem to splash in and out
	 * of it all the way down; it splashes where the column lands */
	if (lrg_voxel_fluid_state_get_flow(lrg_voxel_world_get_state(self->world, (gint)floor(e->pos[0]),
	                                                             (gint)floor(e->pos[1] + 0.1),
	                                                             (gint)floor(e->pos[2])))
	    == LRG_VOXEL_FLUID_FLOW_DOWN)
		return;
	before = lrg_voxel_fluid_at_point(self->world, e->prev[0], e->prev[1] + 0.1, e->prev[2], NULL);

	/* 1. falling in: the drop over the last move, at twenty moves a second */
	if (before == LRG_VOXEL_AIR && e->prev[1] > e->pos[1])
	{
		gdouble fall = (e->prev[1] - e->pos[1]) * 20.0;
		gfloat strength = item ? 0.35f : (gfloat)CLAMP(fall / 6.0, 0.3, 2.0);
		gdouble at[3] = { e->pos[0], now_surface, e->pos[2] };

		craft_client_audio_splash(self, now, strength, at);
		if (fx)
			lrg_voxel_fluid_fx_splash(self->fluid_fx, e->pos[0], now_surface, e->pos[2], now, strength);
		return;
	}

	/* 2. a wake: moving, with the surface near the feet (it swims or
	 * wades); the cell at the feet must be the top of the body, not water
	 * with more water over it (a mob walking a lake's floor) */
	if (!fx)
		return;
	dx = e->pos[0] - e->prev[0];
	dz = e->pos[2] - e->prev[2];
	if (dx * dx + dz * dz < 0.02 * 0.02 || now_surface - e->pos[1] > 1.2 ||
	    lrg_voxel_fluid_at_point(self->world, e->pos[0], now_surface + 0.05, e->pos[2], NULL) != LRG_VOXEL_AIR)
		return;
	if (++e->wake % ENTITY_WAKE != 0)
		return;
	lrg_voxel_fluid_fx_ripple(self->fluid_fx, e->pos[0], now_surface, e->pos[2], now, item ? 0.3f : 0.7f);
}
