/* craft-hits.c - what a blow looks like, and being run over (0.127)
 *
 * A creature that was hit only lost health, and one that died was gone from
 * one tick to the next.  Whoever is near is now told of every hit on a mob
 * (HIT): where, which way the blow went, how hard, and whether it was the
 * last.  The client makes the flinch, the blood and the fall of it
 * (src/client/craft-client-gore.c); nothing here depends on that.
 *
 * Vehicles and trains hurt what they drive into, by their speed and weight.
 *
 * Everything runs on the thread that ticks the region.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-server-private.h"

#include <math.h>

#define TOLD_WITHIN   (72.0)   /* blocks: whoever is nearer hears of a hit */
#define OVER_SPEED    (3.0)    /* blocks a second: slower only pushes */
#define PUSH_SPEED    (0.3)
#define OVER_AGAIN    (12u)    /* ticks until the same one is hit again */
#define OVER_DAMAGE   (2.5)    /* for each block a second, by a car of OVER_MASS */
#define OVER_MASS     (800.0)

/**
 * craft_hits_tell: (skip)
 * @ctx: the region's tick
 * @e: a mob that was hurt
 * @taken: the health it lost
 * @attacker: the player or entity that did it, 0 for none
 *
 * Tells everybody near.  Which way the blow went is what the region's blow
 * says (a vehicle, a train), or away from the attacker.
 */
void
craft_hits_tell(
	CraftEntityTick *ctx,
	CraftEntity     *e,
	gdouble          taken,
	guint            attacker
){
	CraftTickRegion *region = (ctx != NULL) ? ctx->region : NULL;
	g_autoptr(CraftPacket) packet = NULL;
	gdouble pos[3];
	gdouble dir[3] = { 0.0, 0.0, 0.0 };
	gdouble half;
	gdouble height;
	guint i;

	/* (the sun and the like burn: nobody bleeds of that, but they do fall) */
	if (region == NULL || !isfinite(taken) || (taken <= 0.0 && !craft_entity_is_removed(e)))
		return;
	craft_entity_get_position(e, pos);
	craft_entity_get_size(e, &half, &height);
	if (region->blow[0] != 0.0 || region->blow[2] != 0.0)
		memcpy(dir, region->blow, sizeof dir);
	else if (attacker != 0)
	{
		const gdouble *from = NULL;
		gdouble at[3];

		for (i = 0; i < region->sessions->len && from == NULL; i++)
		{
			CraftSession *s = g_ptr_array_index(region->sessions, i);

			if (s->id == attacker)
				from = s->pos;
		}
		if (from == NULL)
		{
			CraftEntity *by = craft_region_find_entity(region, attacker);

			if (by != NULL)
			{
				craft_entity_get_position(by, at);
				from = at;
			}
		}
		if (from != NULL)
		{
			gdouble d = MAX(hypot(pos[0] - from[0], pos[2] - from[2]), 0.01);

			dir[0] = (pos[0] - from[0]) / d * 4.0;
			dir[2] = (pos[2] - from[2]) / d * 4.0;
		}
	}
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (fabs(s->pos[0] - pos[0]) > TOLD_WITHIN || fabs(s->pos[1] - pos[1]) > TOLD_WITHIN || fabs(s->pos[2] - pos[2]) > TOLD_WITHIN)
			continue;
		if (packet == NULL)
			packet = craft_packet_new_printf(CRAFT_PACKET_HIT, "(uddddddb)", craft_entity_get_id(e), pos[0], pos[1] + height * 0.6, pos[2],
			                                 dir[0], dir[2], region->dry_hit ? 0.0 : MIN(taken, 100.0), craft_entity_is_removed(e));
		craft_session_send(s, craft_packet_ref(packet));
	}
}

/* whether @e stands in a box turned by @yaw (degrees) about @at */
static gboolean
in_the_way(
	CraftEntity   *e,
	const gdouble *at,
	gdouble        yaw,
	gdouble        half_length,
	gdouble        half_width,
	gdouble        height,
	gdouble       *across
){
	gdouble r = yaw * G_PI / 180.0;
	gdouble pos[3];
	gdouble half;
	gdouble tall;
	gdouble dx;
	gdouble dz;
	gdouble along;

	craft_entity_get_position(e, pos);
	craft_entity_get_size(e, &half, &tall);
	dx = pos[0] - at[0];
	dz = pos[2] - at[2];
	along = dx * -sin(r) + dz * -cos(r);
	*across = dx * cos(r) + dz * -sin(r);
	return fabs(along) < half_length + half && fabs(*across) < half_width + half &&
	       pos[1] < at[1] + height && pos[1] + tall > at[1];
}

/* whether nothing solid stands between a vehicle's middle and @e: its nose
 * reaches into a wall it is parked at */
static gboolean
in_reach_of(
	CraftTickRegion *region,
	const gdouble   *from,
	const gdouble   *to
){
	gdouble d[3] = { to[0] - from[0], to[1] - from[1], to[2] - from[2] };
	gdouble far_ = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
	LrgVoxelRayHit hit;

	return far_ < 0.05 || !lrg_voxel_world_raycast(region->world, LRG_VOXEL_RAY_COLLIDABLE, from[0], from[1] + 0.9, from[2],
	                                               d[0] / far_, d[1] / far_, d[2] / far_, far_, &hit);
}

/* struck by something of @speed going along @dir (unit, x and z) */
static void
strike(
	CraftEntityTick *ctx,
	CraftEntity     *e,
	const gdouble   *dir,
	gdouble          across,
	gdouble          yaw,
	gdouble          speed,
	gdouble          amount,
	guint            attacker
){
	CraftTickRegion *region = ctx->region;
	gdouble r = yaw * G_PI / 180.0;
	gdouble out = (across >= 0.0) ? 1.0 : -1.0;
	gdouble pos[3];

	craft_entity_get_position(e, pos);
	if (amount > 0.0)
	{
		CraftDamage d = { 0.0, CRAFT_DAMAGE_BLUNT, 0.0, 0, FALSE, FALSE, 0.0, 0.0, TRUE };

		d.amount = amount;
		d.attacker = attacker;
		region->blow[0] = dir[0] * speed;
		region->blow[1] = 0.0;
		region->blow[2] = dir[1] * speed;
		craft_combat_hurt_entity(ctx, e, &d);
		memset(region->blow, 0, sizeof region->blow);
		craft_region_sound_near(region, "zombie_bash", pos[0], pos[1] + 1.0, pos[2]);
	}
	if (craft_entity_is_removed(e))
		return;
	/* ahead of it, up and to the side it stood on */
	craft_entity_set_velocity(e, dir[0] * speed * 0.8 + cos(r) * out * 2.5, 3.0 + MIN(speed * 0.2, 3.0),
	                          dir[1] * speed * 0.8 - sin(r) * out * 2.5);
	craft_mob_stagger(CRAFT_MOB(e), OVER_AGAIN);
}

/**
 * craft_hits_run_over: (skip)
 * @self: the server
 * @region: the driver's region
 * @s: who drives
 * @v: a land vehicle that just moved
 * @from: (array fixed-size=3): from here
 * @speed: as fast as the server saw it go, blocks a second
 *
 * What stands in the way of a car is hurt by its speed and weight and thrown
 * ahead of it.  In somebody else's claim only monsters are, as with a weapon.
 */
void
craft_hits_run_over(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftVehicle    *v,
	const gdouble   *from,
	gdouble          speed
){
	const CraftVehicleSpec *spec = craft_vehicle_get_spec(v);
	CraftEntityTick ctx;
	gdouble at[3];
	gdouble now[3];
	gdouble dir[2];
	gdouble way;
	gdouble yaw;
	gdouble length;
	guint i;

	/* Fix: CWE-602 - never faster than the vehicle can go, whatever a burst of
	 * late moves looks like */
	speed = MIN(speed, spec->max_speed);
	if (!isfinite(speed) || speed < PUSH_SPEED || spec->mode != CRAFT_VEHICLE_LAND)
		return;
	craft_entity_get_position(CRAFT_ENTITY(v), at);
	memcpy(now, at, sizeof now);
	dir[0] = at[0] - from[0];
	dir[1] = at[2] - from[2];
	way = hypot(dir[0], dir[1]);
	if (way < 1e-4)
		return;
	dir[0] /= way;
	dir[1] /= way;
	/* all of the way since the last move counts: those of a slow client come
	 * blocks apart, and it drove through what stood between two of them.  (A
	 * car without a length of its own is over twice as long as wide.) */
	length = MAX(spec->half_length, spec->half_width * (spec->mass >= 500.0 ? 2.2 : 1.5)) + 0.2;
	yaw = atan2(-dir[0], -dir[1]) * 180.0 / G_PI;
	at[0] = (at[0] + from[0]) * 0.5;
	at[2] = (at[2] + from[2]) * 0.5;
	at[1] = MIN(at[1], from[1]);
	length += MIN(way, 16.0) * 0.5;
	ctx.server = self;
	ctx.region = region;
	ctx.dt = 1.0 / MAX(self->tick_rate, 1u);
	/* (what dies may leave things, which are added behind) */
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gdouble across;
		gdouble pos[3];

		if (!CRAFT_IS_MOB(e) || craft_entity_is_removed(e) ||
		    !in_the_way(e, at, yaw, length, spec->half_width + 0.1, spec->height, &across))
			continue;
		/* Fix: CWE-863 - not through a wall: rocking a truck at a house killed who lived in it */
		craft_entity_get_position(e, pos);
		if (!in_reach_of(region, now, pos))
			continue;
		/* slowly, it makes its way through: nobody stands in the cab */
		if (speed < OVER_SPEED)
		{
			gdouble r = yaw * G_PI / 180.0;
			gdouble out = (across >= 0.0) ? 3.0 : -3.0;
			gdouble vel[3];

			craft_entity_get_velocity(e, vel);
			craft_entity_set_velocity(e, dir[0] * speed + cos(r) * out, vel[1], dir[1] * speed - sin(r) * out);
			craft_mob_stagger(CRAFT_MOB(e), 3);
			continue;
		}
		if (!craft_mob_struck(CRAFT_MOB(e), OVER_AGAIN))
			continue;
		if (!craft_mob_is_hostile(CRAFT_MOB(e)) &&
		    !craft_claims_check(self, s, (gint)floor(pos[0]), (gint)floor(pos[1]), (gint)floor(pos[2]), CRAFT_CLAIM_ACTION_BUILD))
			continue;
		/* (who fights is no longer sheltered, whatever with) */
		craft_player_end_shelter(s);
		strike(&ctx, e, dir, across, yaw, speed, speed * OVER_DAMAGE * CLAMP(spec->mass / OVER_MASS, 0.3, 2.0), s->id);
		if (craft_entity_is_removed(e))
			craft_progression_stat(self, s->name, "kills", 1);
	}
}

/**
 * craft_hits_by_car: (skip)
 * @self: the server
 * @region: a region
 * @at: (array fixed-size=3): the middle of a train's car
 * @yaw: its heading, degrees
 * @length: its length
 * @width: its width
 * @height: its height
 * @room: one lives in it: who is that high up is aboard
 * @velocity: blocks a second along its heading, negative backwards
 *
 * Monsters in the way of any train are run over; other creatures are only
 * thrown clear (a line past a farm would empty it).  Where trains are bases
 * the horde's zombies are dealt with by craft-train-horde.c.
 */
void
craft_hits_by_car(
	CraftServer     *self,
	CraftTickRegion *region,
	const gdouble   *at,
	gdouble          yaw,
	gdouble          length,
	gdouble          width,
	gdouble          height,
	gboolean         room,
	gdouble          velocity
){
	gdouble r = yaw * G_PI / 180.0;
	gdouble sign = (velocity < 0.0) ? -1.0 : 1.0;
	gdouble dir[2] = { -sin(r) * sign, -cos(r) * sign };
	CraftEntityTick ctx;
	guint i;

	if (fabs(velocity) < OVER_SPEED)
		return;
	ctx.server = self;
	ctx.region = region;
	ctx.dt = 1.0 / MAX(self->tick_rate, 1u);
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gdouble across;
		gdouble pos[3];

		if (!CRAFT_IS_MOB(e) || craft_entity_is_removed(e))
			continue;
		craft_entity_get_position(e, pos);
		if ((room && pos[1] > at[1] + 0.9) || !in_the_way(e, at, yaw, length * 0.5, width * 0.5 + 0.1, height, &across) ||
		    !craft_mob_struck(CRAFT_MOB(e), OVER_AGAIN))
			continue;
		strike(&ctx, e, dir, across, yaw, fabs(velocity), craft_mob_is_hostile(CRAFT_MOB(e)) ? fabs(velocity) * OVER_DAMAGE : 0.0, 0);
	}
}
