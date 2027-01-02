/* craft-entities.c - the built-in entities: items, TNT and mobs
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-server-private.h"

#include <math.h>

/* ── dropped items ───────────────────────────────────────────────────── */

#define ITEM_DESPAWN_TICKS  (20 * 300)
#define ITEM_OF_DEAD_TICKS  (CRAFT_LYING_DAYS * 24000)
#define ITEM_PICKUP_DELAY   (10)

struct _CraftItemEntity
{
	CraftEntity    parent_instance;
	CraftItemStack stack;
	guint32        of_dead;   /* (0.97) who dropped it by dying (craft_lying_owner()), 0: nobody did */
	guint          thrown_by; /* (0.97) the player who threw it away and stands by it yet, 0: nobody */
	guint64        aboard;    /* (0.127) the camper or car it lies in, 0: none */
	gdouble        at[3];     /* where in it, in its own blocks */
	guint          car_id;    /* that one's entity, for the clients */
	guint          missing;   /* ticks it was not found */
	guint          serial;    /* what its interior looked like when it came to rest, + 1; 0: it moves */
	gboolean       looked;    /* whether it starts in one was looked at */
};

G_DEFINE_FINAL_TYPE(CraftItemEntity, craft_item_entity, CRAFT_TYPE_ENTITY)

/*
 * ride_belt:
 *
 * An item lying on a running belt (0.28) is carried toward the belt's
 * back (away from whoever placed it) at the belt's speed, and drawn to its
 * middle so a line of items stays on it.
 */
static void
ride_belt(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	static const gint back_of[4][2] = { { 0, 1 }, { -1, 0 }, { 0, -1 }, { 1, 0 } };
	LrgVoxelWorld *world = craft_entity_tick_get_world(ctx);
	gdouble p[3];
	gdouble v[3];
	gint bx;
	gint by;
	gint bz;
	gdouble speed;
	guint facing;

	craft_entity_get_position(entity, p);
	bx = (gint)floor(p[0]);
	by = (gint)floor(p[1] - 0.1);
	bz = (gint)floor(p[2]);
	if (!craft_entity_tick_block_is_loaded(ctx, bx, by, bz))
		return;
	speed = craft_entity_tick_belt_speed(ctx, bx, by, bz);
	if (speed <= 0.0)
		return;
	facing = (lrg_voxel_world_get_state(world, bx, by, bz) >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3;
	craft_entity_get_velocity(entity, v);
	/* at the end of the run (the next block is no belt and not open air), the
	 * item waits in the middle of the last belt for an inserter, instead of
	 * being shoved against (and up onto) what is there */
	{
		gint nx = bx + back_of[facing][0];
		gint nz = bz + back_of[facing][1];
		gdouble along = (p[0] - (bx + 0.5)) * back_of[facing][0] + (p[2] - (bz + 0.5)) * back_of[facing][1];
		guint16 next = craft_entity_tick_block_is_loaded(ctx, nx, by, nz) ? lrg_voxel_world_get_voxel(world, nx, by, nz) : LRG_VOXEL_AIR;
		guint16 above = craft_entity_tick_block_is_loaded(ctx, nx, by + 1, nz) ? lrg_voxel_world_get_voxel(world, nx, by + 1, nz) : LRG_VOXEL_AIR;
		gboolean end = craft_entity_tick_belt_speed(ctx, nx, by, nz) <= 0.0 &&
		               (next != LRG_VOXEL_AIR || above != LRG_VOXEL_AIR);

		if (end && along >= 0.0)
			speed = 0.0;
	}
	v[0] = back_of[facing][0] * speed + (back_of[facing][0] == 0 ? (bx + 0.5 - p[0]) * 4.0 : 0.0);
	v[2] = back_of[facing][1] * speed + (back_of[facing][1] == 0 ? (bz + 0.5 - p[2]) * 4.0 : 0.0);
	craft_entity_set_velocity(entity, v[0], v[1], v[2]);
}

/*
 * ride_car:
 *
 * What is dropped in a camper or a train's car falls on its floor and goes
 * where it goes (0.127).  The world knows nothing of those floors: a coat
 * thrown down in a car fell through onto the track, and the train left it
 * there.  Out of its door, it is the world's again.
 *
 * Returns: whether it is in one
 */
static gboolean
ride_car(
	CraftItemEntity *self,
	CraftEntityTick *ctx
){
	CraftEntity *entity = CRAFT_ENTITY(self);
	CraftVehicle *v;
	LrgVoxelGrid *grid;
	LrgVoxelMoveD mv;
	gdouble dt = craft_entity_tick_get_dt(ctx);
	gdouble pos[3];
	gdouble vel[3];
	gdouble motion[3];
	guint i;

	if (!self->looked)
	{
		self->looked = TRUE;
		craft_entity_get_position(entity, pos);
		v = (self->aboard == 0) ? craft_mobile_grid_aboard_at(ctx->region, pos, self->at) : NULL;
		if (v != NULL)
			self->aboard = craft_vehicle_get_uid(v);
	}
	if (self->aboard == 0)
		return FALSE;
	v = craft_car_room_find(ctx->region, self->aboard);
	if (v == NULL || craft_vehicle_get_camper(v) == NULL)
	{
		/* not there yet (the world was just loaded), or gone for good */
		if (++self->missing < 100)
		{
			craft_entity_set_velocity(entity, 0.0, 0.0, 0.0);
			return TRUE;
		}
		self->aboard = 0;
		self->car_id = 0;
		craft_entity_mark_data_changed(entity);
		return FALSE;
	}
	self->missing = 0;
	grid = ((CraftCamper *)craft_vehicle_get_camper(v))->grid;
	if (self->car_id != craft_entity_get_id(CRAFT_ENTITY(v)))
	{
		self->car_id = craft_entity_get_id(CRAFT_ENTITY(v));
		craft_entity_mark_data_changed(entity);
	}
	lrg_voxel_grid_to_world(grid, self->at, pos);
	if (!isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2]))
		return TRUE;
	/* at rest, for as long as nobody takes the floor away */
	if (self->serial == lrg_voxel_grid_get_serial(grid) + 1u)
	{
		craft_entity_set_position(entity, pos[0], pos[1], pos[2]);
		craft_entity_set_velocity(entity, 0.0, 0.0, 0.0);
		return TRUE;
	}
	craft_entity_get_velocity(entity, vel);
	vel[1] = MAX(vel[1] - 24.0 * dt, -30.0);
	for (i = 0; i < 3; i++)
		motion[i] = vel[i] * dt;
	lrg_voxel_grid_move_aabb_d(grid, pos, 0.125, 0.25, motion, 0.0, &mv);
	craft_entity_set_position(entity, mv.position[0], mv.position[1], mv.position[2]);
	if (!lrg_voxel_grid_contains_point(grid, mv.position, 0.2))
	{
		self->aboard = 0;
		self->car_id = 0;
		craft_entity_set_velocity(entity, vel[0], vel[1], vel[2]);
		craft_entity_mark_data_changed(entity);
		return FALSE;
	}
	lrg_voxel_grid_to_local(grid, mv.position, self->at);
	self->serial = 0;
	if (mv.hit_y)
		vel[1] = 0.0;
	if (mv.grounded || mv.hit_x || mv.hit_z)
		vel[0] = vel[2] = 0.0;
	if (mv.grounded)
		self->serial = lrg_voxel_grid_get_serial(grid) + 1u;
	craft_entity_set_velocity(entity, vel[0], vel[1], vel[2]);
	craft_entity_mark_data_changed(entity);
	return TRUE;
}

static void
craft_item_entity_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	if (ctx == NULL || ctx->region == NULL || !ride_car(CRAFT_ITEM_ENTITY(entity), ctx))
	{
		if (ctx != NULL)
			ride_belt(entity, ctx);
		craft_entity_physics(entity, ctx, 24.0, 0.0);
	}
	/* (what somebody lost by dying waits its days with somebody near as well: who
	 * came back to life close by and sat out the night, nine minutes, found
	 * nothing of it in the morning, 0.100) */
	if (craft_entity_get_age(entity) > ((CRAFT_ITEM_ENTITY(entity)->of_dead != 0) ? ITEM_OF_DEAD_TICKS : ITEM_DESPAWN_TICKS))
		craft_entity_remove(entity);
}

static void
craft_item_entity_describe(
	CraftEntity     *entity,
	GVariantBuilder *extra
){
	CraftItemEntity *self = CRAFT_ITEM_ENTITY(entity);

	g_variant_builder_add(extra, "{sv}", "item", g_variant_new_uint16(self->stack.item));
	g_variant_builder_add(extra, "{sv}", "count", g_variant_new_uint16(self->stack.count));
	g_variant_builder_add(extra, "{sv}", "aboard", g_variant_new("(uddd)", self->car_id, self->at[0], self->at[1], self->at[2]));
}

static void
craft_item_entity_class_init(
	CraftItemEntityClass *klass
){
	CraftEntityClass *e = CRAFT_ENTITY_CLASS(klass);

	e->kind = "item";
	e->tick = craft_item_entity_tick;
	e->describe = craft_item_entity_describe;
	/* items do not take damage (explosions destroy them) */
}

static void
craft_item_entity_init(
	CraftItemEntity *self
){
	craft_entity_set_size(CRAFT_ENTITY(self), 0.125, 0.25);
	/* dropped things float on water and bob along with it */
	craft_entity_set_density(CRAFT_ENTITY(self), 700.0);
}

/**
 * craft_item_entity_new:
 * @stack: what it carries
 *
 * Returns: (transfer full): a dropped item
 */
CraftEntity *
craft_item_entity_new(
	const CraftItemStack *stack
){
	CraftItemEntity *self = g_object_new(CRAFT_TYPE_ITEM_ENTITY, NULL);

	self->stack = *stack;
	return CRAFT_ENTITY(self);
}

/**
 * craft_item_entity_get_stack:
 * @self: a dropped item
 *
 * Returns: (transfer none): its stack
 */
const CraftItemStack *
craft_item_entity_get_stack(
	CraftItemEntity *self
){
	g_return_val_if_fail(CRAFT_IS_ITEM_ENTITY(self), NULL);
	return &self->stack;
}

/**
 * craft_item_entity_set_count:
 * @self: a dropped item
 * @count: what is left (0 removes it)
 */
void
craft_item_entity_set_count(
	CraftItemEntity *self,
	guint            count
){
	g_return_if_fail(CRAFT_IS_ITEM_ENTITY(self));
	self->stack.count = (guint16)count;
	if (count == 0)
		craft_entity_remove(CRAFT_ENTITY(self));
}

/**
 * craft_item_entity_set_of_dead:
 * @self: a dropped item
 * @of_dead: who dropped it by dying, as craft_lying_owner() has it; 0 for nobody
 *
 * What a player lost with their life is kept longest where nobody is (0.97,
 * craft-lying.c).
 */
void
craft_item_entity_set_of_dead(
	CraftItemEntity *self,
	guint32          of_dead
){
	g_return_if_fail(CRAFT_IS_ITEM_ENTITY(self));
	self->of_dead = of_dead;
}

/**
 * craft_item_entity_set_thrown_by:
 * @self: a dropped item
 * @player: who threw it away, 0 for nobody
 *
 * Whoever throws something away does not pick it up again before they have
 * stepped back from it (0.97): off a wall it came back into their pockets.
 */
void
craft_item_entity_set_thrown_by(
	CraftItemEntity *self,
	guint            player
){
	g_return_if_fail(CRAFT_IS_ITEM_ENTITY(self));
	self->thrown_by = player;
}

/**
 * craft_item_entity_get_thrown_by:
 * @self: a dropped item
 *
 * Returns: the player who threw it away and has not stepped back from it, 0
 *   for nobody
 */
guint
craft_item_entity_get_thrown_by(
	CraftItemEntity *self
){
	g_return_val_if_fail(CRAFT_IS_ITEM_ENTITY(self), 0);
	return self->thrown_by;
}

/**
 * craft_item_entity_get_of_dead:
 * @self: a dropped item
 *
 * Returns: who dropped it by dying (craft_lying_owner()), 0 for nobody
 */
guint32
craft_item_entity_get_of_dead(
	CraftItemEntity *self
){
	g_return_val_if_fail(CRAFT_IS_ITEM_ENTITY(self), 0);
	return self->of_dead;
}

/**
 * craft_item_entity_can_pick_up:
 * @self: a dropped item
 *
 * Returns: whether players may take it yet (a short delay after a drop)
 */
gboolean
craft_item_entity_can_pick_up(
	CraftItemEntity *self
){
	return craft_entity_get_age(CRAFT_ENTITY(self)) >= ITEM_PICKUP_DELAY &&
	       !craft_entity_is_removed(CRAFT_ENTITY(self));
}

/**
 * craft_item_entity_aboard: (skip)
 * @self: a dropped item
 * @uid: (out): the camper or car it lies in, 0: none
 * @at: (out caller-allocates) (array fixed-size=3): where in it
 */
void
craft_item_entity_aboard(
	CraftItemEntity *self,
	guint64         *uid,
	gdouble         *at
){
	*uid = self->aboard;
	memcpy(at, self->at, sizeof self->at);
}

/**
 * craft_item_entity_set_aboard: (skip)
 * @self: a dropped item
 * @uid: the camper or car it lies in
 * @at: (array fixed-size=3): where in it
 */
void
craft_item_entity_set_aboard(
	CraftItemEntity *self,
	guint64          uid,
	const gdouble   *at
){
	self->aboard = uid;
	memcpy(self->at, at, sizeof self->at);
	self->serial = 0;
	self->looked = (uid != 0);
}

/* ── primed TNT ──────────────────────────────────────────────────────── */

#define TNT_POWER (4.0)

struct _CraftPrimedTnt
{
	CraftEntity parent_instance;
	guint       fuse;
};

G_DEFINE_FINAL_TYPE(CraftPrimedTnt, craft_primed_tnt, CRAFT_TYPE_ENTITY)

static void
craft_primed_tnt_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CraftPrimedTnt *self = CRAFT_PRIMED_TNT(entity);
	gdouble pos[3];

	craft_entity_physics(entity, ctx, 24.0, 0.0);
	if (self->fuse > 0)
	{
		self->fuse--;
		return;
	}
	craft_entity_get_position(entity, pos);
	pos[1] += 0.5;
	craft_entity_remove(entity);
	craft_entity_tick_explode(ctx, pos, TNT_POWER);
}

static void
craft_primed_tnt_describe(
	CraftEntity     *entity,
	GVariantBuilder *extra
){
	g_variant_builder_add(extra, "{sv}", "fuse", g_variant_new_uint32(CRAFT_PRIMED_TNT(entity)->fuse));
}

static void
craft_primed_tnt_class_init(
	CraftPrimedTntClass *klass
){
	CraftEntityClass *e = CRAFT_ENTITY_CLASS(klass);

	e->kind = "tnt";
	e->tick = craft_primed_tnt_tick;
	e->describe = craft_primed_tnt_describe;
}

static void
craft_primed_tnt_init(
	CraftPrimedTnt *self
){
	craft_entity_set_size(CRAFT_ENTITY(self), 0.49, 0.98);
	craft_entity_set_density(CRAFT_ENTITY(self), 1600.0);
	self->fuse = 80;
}

/**
 * craft_primed_tnt_new:
 * @fuse_ticks: ticks until it explodes (80 is four seconds)
 *
 * Returns: (transfer full): lit TNT
 */
CraftEntity *
craft_primed_tnt_new(
	guint fuse_ticks
){
	CraftPrimedTnt *self = g_object_new(CRAFT_TYPE_PRIMED_TNT, NULL);

	self->fuse = fuse_ticks;
	return CRAFT_ENTITY(self);
}

/* ── mobs ────────────────────────────────────────────────────────────── */

#define DESPAWN_RANGE   (128.0)
#define SUN_DAMAGE     (3.0)    /* a second in the sun, to a zombie of the night (0.97) */
#define SUN_LEAVES     (20.0)   /* and the others are gone when nobody is this near */
#define ATTACK_REACH    (1.6)
#define STAND_OFF       (0.95)   /* how near one comes to whom it hits */
#define ATTACK_COOLDOWN (20)

typedef struct
{
	guint   attack_cooldown;
	guint   stagger;         /* ticks it still goes where a blow threw it (0.97) */
	guint64 struck;          /* the age at which something may run it over again (0.127) */
	gdouble wander[2];   /* passive mobs: current direction */
	guint   wander_ticks;
	gdouble alert[3];    /* where a noise was heard (0.41) */
	guint   alert_ticks; /* ticks it still goes to look */
	gboolean nightly;    /* (0.97) one of the night's: daylight ends it */
	gboolean calm;       /* and in the sun it lets people be, unless hurt */
} CraftMobPrivate;

G_DEFINE_ABSTRACT_TYPE_WITH_PRIVATE(CraftMob, craft_mob, CRAFT_TYPE_ENTITY)

/*
 * difficulty_scale:
 *
 * Hostile damage by difficulty (easy weaker, hard stronger).
 */
static gdouble
difficulty_scale(
	CraftDifficulty d
){
	switch (d)
	{
	case CRAFT_DIFFICULTY_EASY: return 0.66;
	case CRAFT_DIFFICULTY_HARD: return 1.5;
	case CRAFT_DIFFICULTY_PEACEFUL: return 0.0;
	case CRAFT_DIFFICULTY_NORMAL:
	default: return 1.0;
	}
}

/*
 * wander:
 *
 * About a while in one direction, then stands a while, then in another:
 * what beasts do all day, and what a monster does that sees nobody (0.97; it
 * stood like a post before).
 */
static void
wander(
	CraftMob *self,
	gdouble  *vel,
	gdouble   pace
){
	CraftEntity *entity = CRAFT_ENTITY(self);
	CraftMobPrivate *p = craft_mob_get_instance_private(self);

	if (p->wander_ticks == 0)
	{
		guint32 h = (guint32)(craft_entity_get_id(entity) * 2654435761u) ^ (guint32)craft_entity_get_age(entity);
		gdouble a = (h % 628) / 100.0;

		/* stand still a third of the time */
		p->wander[0] = (h % 3 == 0) ? 0.0 : cos(a);
		p->wander[1] = (h % 3 == 0) ? 0.0 : sin(a);
		p->wander_ticks = 40 + h % 80;
		if (p->wander[0] != 0.0 || p->wander[1] != 0.0)
			craft_entity_set_yaw(entity, atan2(-p->wander[0], -p->wander[1]) * 180.0 / G_PI);
	}
	p->wander_ticks--;
	vel[0] = p->wander[0] * CRAFT_MOB_GET_CLASS(self)->speed * pace;
	vel[2] = p->wander[1] * CRAFT_MOB_GET_CLASS(self)->speed * pace;
}

/*
 * craft_mob_real_tick:
 *
 * Hostile mobs walk at the nearest player in sight and hit it when close;
 * peaceful ones wander.  Both step up single blocks (step height 1), so
 * they climb terrain without a jump model.  A hostile mob with no player
 * within 128 blocks despawns, as do all hostiles on peaceful.
 */
static void
craft_mob_real_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CraftMob *self = CRAFT_MOB(entity);
	CraftMobClass *klass = CRAFT_MOB_GET_CLASS(self);
	CraftMobPrivate *p = craft_mob_get_instance_private(self);
	gdouble pos[3];
	gdouble vel[3];
	gdouble target[3];
	guint player;

	craft_entity_get_position(entity, pos);
	craft_entity_get_velocity(entity, vel);
	if (p->attack_cooldown > 0)
		p->attack_cooldown--;

	/* (0.97) thrown back by a blow: its feet are not its own for a moment.
	 * It walked on in the next tick before, so that no blow ever moved it */
	if (p->stagger > 0)
	{
		p->stagger--;
		craft_entity_tick_keep_out(ctx, pos, vel);
		craft_entity_set_velocity(entity, vel[0] * 0.86, vel[1], vel[2] * 0.86);
		craft_entity_physics(entity, ctx, 32.0, 1.0);
		return;
	}
	if (klass->hostile)
	{
		/* despawn with nobody near: spectators count as somebody (0.34) */
		if (craft_entity_tick_get_difficulty(ctx) == CRAFT_DIFFICULTY_PEACEFUL ||
		    !craft_entity_tick_anyone_near(ctx, pos, DESPAWN_RANGE))
		{
			craft_entity_remove(entity);
			return;
		}
		if (!(p->calm && craft_entity_get_health(entity) >= klass->max_health) &&
		    craft_entity_tick_find_player(ctx, pos, klass->sight, &player, target))
		{
			gdouble dx = target[0] - pos[0];
			gdouble dz = target[2] - pos[2];
			gdouble dy = target[1] - pos[1];
			gdouble d = sqrt(dx * dx + dz * dz);
			/* a big mob (0.44) stands off at its own reach rather than walk into its target */
			gdouble reach = (klass->reach > 0.0) ? klass->reach : ATTACK_REACH;
			gdouble half;
			gdouble tall;

			craft_entity_get_size(entity, &half, &tall);
			if (d > 0.01)
			{
				/* (0.97) face to face, not in the same place */
				gboolean close = d < ((klass->reach > 0.0) ? reach * 0.8 : STAND_OFF);

				vel[0] = close ? 0.0 : dx / d * klass->speed;
				vel[2] = close ? 0.0 : dz / d * klass->speed;
				craft_entity_set_yaw(entity, atan2(-dx, -dz) * 180.0 / G_PI);
			}
			if (d < reach && fabs(dy) < MAX(2.0, reach * 0.8) && p->attack_cooldown == 0 &&
			    craft_entity_tick_can_strike(ctx, pos, tall, target))
			{
				/* its own kind of hit (0.41): a spider's bite pierces, a wraith burns */
				craft_entity_tick_hurt_player_typed(ctx, player,
				                                    klass->attack_damage * difficulty_scale(craft_entity_tick_get_difficulty(ctx)),
				                                    klass->attack_type, craft_entity_get_id(entity), pos);
				p->attack_cooldown = ATTACK_COOLDOWN;
			}
			p->alert_ticks = 0;
		}
		else if (p->alert_ticks > 0)
		{
			/* a gunshot heard (0.41): it goes to look */
			gdouble dx = p->alert[0] - pos[0];
			gdouble dz = p->alert[2] - pos[2];
			gdouble d = sqrt(dx * dx + dz * dz);

			p->alert_ticks--;
			if (d > 1.5)
			{
				vel[0] = dx / d * klass->speed;
				vel[2] = dz / d * klass->speed;
				craft_entity_set_yaw(entity, atan2(-dx, -dz) * 180.0 / G_PI);
			}
			else
			{
				vel[0] = vel[2] = 0.0;
				p->alert_ticks = 0;
			}
		}
		else
			wander(self, vel, 0.45);
	}
	else
		wander(self, vel, 1.0);
	craft_entity_tick_crowd(ctx, entity, pos, vel);
	/* (0.59) not into a hideout */
	craft_entity_tick_keep_out(ctx, pos, vel);
	craft_entity_set_velocity(entity, vel[0], vel[1], vel[2]);
	craft_entity_physics(entity, ctx, 32.0, 1.0);
}

/**
 * craft_mob_set_nightly:
 * @self: a mob
 * @nightly: whether it is one of the night's own
 *
 * The monsters the dark brings by itself do not outlast it (0.97): see
 * craft_mob_in_the_sun().  Summoned ones, bosses and a world mode's own are
 * not of the night.
 */
void
craft_mob_set_nightly(
	CraftMob *self,
	gboolean  nightly
){
	CraftMobPrivate *p = craft_mob_get_instance_private(self);

	g_return_if_fail(CRAFT_IS_MOB(self));
	p->nightly = nightly;
}

/**
 * craft_mob_get_nightly:
 * @self: a mob
 *
 * Returns: whether it is one of the night's own
 */
gboolean
craft_mob_get_nightly(
	CraftMob *self
){
	CraftMobPrivate *p = craft_mob_get_instance_private(self);

	g_return_val_if_fail(CRAFT_IS_MOB(self), FALSE);
	return p->nightly;
}

/**
 * craft_mob_in_the_sun:
 * @self: one of the night's
 * @ctx: the tick
 * @sun: whether the sun shines on it now
 *
 * Once a second.  A zombie burns in the sun; anything else becomes calm,
 * bites only who hurt it, and is gone once nobody is close.
 */
void
craft_mob_in_the_sun(
	CraftMob        *self,
	CraftEntityTick *ctx,
	gboolean         sun
){
	CraftMobPrivate *p = craft_mob_get_instance_private(self);
	gdouble pos[3];

	g_return_if_fail(CRAFT_IS_MOB(self));
	p->calm = sun && !CRAFT_IS_ZOMBIE(self);
	if (!sun)
		return;
	if (!p->calm)
	{
		/* (burnt, not wounded) */
		if (ctx->region != NULL)
			ctx->region->dry_hit = TRUE;
		craft_entity_hurt(CRAFT_ENTITY(self), ctx, SUN_DAMAGE, 0);
		if (ctx->region != NULL)
			ctx->region->dry_hit = FALSE;
		return;
	}
	craft_entity_get_position(CRAFT_ENTITY(self), pos);
	if (!craft_entity_tick_anyone_near(ctx, pos, SUN_LEAVES))
		craft_entity_remove(CRAFT_ENTITY(self));
}

/**
 * craft_mob_stagger:
 * @self: a mob
 * @ticks: for how long
 *
 * A blow took its balance: until it has it back it goes where the blow
 * throws it.  The big ones, which keep their distance, stand like rocks.
 */
void
craft_mob_stagger(
	CraftMob *self,
	guint     ticks
){
	CraftMobPrivate *p;

	g_return_if_fail(CRAFT_IS_MOB(self));
	if (CRAFT_MOB_GET_CLASS(self)->reach > 0.0)
		return;
	p = craft_mob_get_instance_private(self);
	p->stagger = MAX(p->stagger, ticks);
}

/**
 * craft_mob_struck: (skip)
 * @self: a mob something drives into
 * @ticks: how long it counts as one blow
 *
 * Returns: whether this is a new blow, and not the same one still (0.127)
 */
gboolean
craft_mob_struck(
	CraftMob *self,
	guint     ticks
){
	CraftMobPrivate *p = craft_mob_get_instance_private(self);
	guint64 age = craft_entity_get_age(CRAFT_ENTITY(self));

	if (age < p->struck)
		return FALSE;
	p->struck = age + ticks;
	return TRUE;
}

/**
 * craft_mob_alert:
 * @self: a mob
 * @pos: (array fixed-size=3): where a noise was
 *
 * A hostile mob that hears a gunshot comes to look (for ten seconds,
 * unless it sees a player first).
 */
void
craft_mob_alert(
	CraftMob      *self,
	const gdouble *pos
){
	CraftMobPrivate *p;

	g_return_if_fail(CRAFT_IS_MOB(self));
	if (!CRAFT_MOB_GET_CLASS(self)->hostile)
		return;
	p = craft_mob_get_instance_private(self);
	memcpy(p->alert, pos, sizeof(p->alert));
	p->alert_ticks = 200;
}

/**
 * craft_mob_take_alert:
 * @self: a mob
 * @out: (out caller-allocates) (array fixed-size=3): where the noise was
 *
 * For mobs with their own minds (people, 0.57): takes the noise it last
 * heard, if any, and forgets it.
 *
 * Returns: whether it had heard one
 */
gboolean
craft_mob_take_alert(
	CraftMob *self,
	gdouble  *out
){
	CraftMobPrivate *p;

	g_return_val_if_fail(CRAFT_IS_MOB(self), FALSE);
	p = craft_mob_get_instance_private(self);
	if (p->alert_ticks == 0)
		return FALSE;
	memcpy(out, p->alert, sizeof(p->alert));
	p->alert_ticks = 0;
	return TRUE;
}

static void
craft_mob_class_init(
	CraftMobClass *klass
){
	CRAFT_ENTITY_CLASS(klass)->tick = craft_mob_real_tick;
	klass->speed = 1.0;
	klass->sight = 16.0;
	klass->max_health = 10.0;
}

static void
craft_mob_init(
	CraftMob *self
){
	(void)self;
}

/**
 * craft_mob_is_hostile:
 * @self: a mob
 *
 * Returns: whether it attacks players
 */
gboolean
craft_mob_is_hostile(
	CraftMob *self
){
	g_return_val_if_fail(CRAFT_IS_MOB(self), FALSE);
	/* a town's residents (0.77) are people, but no threat: they neither fill
	 * the monsters' cap nor draw a turret's fire */
	if (CRAFT_IS_HUMAN(self) && craft_human_get_life(CRAFT_HUMAN(self)) != NULL)
		return FALSE;
	return CRAFT_MOB_GET_CLASS(self)->hostile;
}

/**
 * craft_mob_new:
 * @type: a #CraftMob subtype
 *
 * Returns: (transfer full): the mob, at full health
 */
CraftEntity *
craft_mob_new(
	GType type
){
	CraftEntity *mob;

	g_return_val_if_fail(g_type_is_a(type, CRAFT_TYPE_MOB), NULL);
	mob = g_object_new(type, NULL);
	craft_entity_set_health(mob, CRAFT_MOB_GET_CLASS(mob)->max_health);
	return mob;
}

/* zombie: craft-zombies.c (0.58) */

/* spider: fast, low and wide */
struct _CraftSpider { CraftMob parent_instance; };
G_DEFINE_FINAL_TYPE(CraftSpider, craft_spider, CRAFT_TYPE_MOB)

static void
craft_spider_class_init(
	CraftSpiderClass *klass
){
	CraftMobClass *m = CRAFT_MOB_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->kind = "spider";
	m->attack_type = CRAFT_DAMAGE_PIERCE;
	m->hostile = TRUE;
	m->speed = 3.2;
	m->attack_damage = 2.0;
	m->sight = 16.0;
	m->max_health = 16.0;
}

static void
craft_spider_init(
	CraftSpider *self
){
	craft_entity_set_size(CRAFT_ENTITY(self), 0.7, 0.9);
	craft_entity_set_density(CRAFT_ENTITY(self), 950.0);
}

/* cow: wanders, drops beef */

/* drop_some: a mob's drop at its feet */
static void
drop_some(
	CraftEntity     *entity,
	CraftEntityTick *ctx,
	const gchar     *item,
	guint            count
){
	CraftItemStack st = { 0, 0, 0, 0 };
	gdouble pos[3];

	st.item = craft_item_registry_lookup(craft_entity_tick_get_items(ctx), item);
	st.count = (guint16)count;
	craft_entity_get_position(entity, pos);
	pos[1] += 0.5;
	if (st.item != CRAFT_ITEM_NONE && st.count > 0)
		craft_entity_tick_spawn_item(ctx, pos, &st);
}

/* ash wraith (the Deep, 0.31): quick and frail, sees far, drops sulfur */
struct _CraftAshWraith { CraftMob parent_instance; };
G_DEFINE_FINAL_TYPE(CraftAshWraith, craft_ash_wraith, CRAFT_TYPE_MOB)

static void
craft_ash_wraith_die(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	drop_some(entity, ctx, "sulfur", 1 + craft_entity_get_id(entity) % 2);
}

static void
craft_ash_wraith_class_init(
	CraftAshWraithClass *klass
){
	CraftMobClass *m = CRAFT_MOB_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->kind = "ash_wraith";
	CRAFT_ENTITY_CLASS(klass)->die = craft_ash_wraith_die;
	m->attack_type = CRAFT_DAMAGE_FIRE;
	m->hostile = TRUE;
	m->speed = 2.2;
	m->attack_damage = 3.0;
	m->sight = 24.0;
	m->max_health = 14.0;
}

static void
craft_ash_wraith_init(
	CraftAshWraith *self
){
	craft_entity_set_size(CRAFT_ENTITY(self), 0.3, 2.1);
	/* light as ash: it floats on lava */
	craft_entity_set_density(CRAFT_ENTITY(self), 600.0);
}

/* magma brute (the Deep, 0.31): slow, tough, hits hard, drops ember crystals */
/*
 * the scrap golem (0.41): rusted machinery that walks at night.  Slow and
 * tough, plated against blades, arrows and bullets (cast lead flattens on
 * it): armour-piercing rounds, explosives and a war hammer's blunt crush
 * are what stop it.  It drops scrap steel and electronics.
 */
struct _CraftScrapGolem { CraftMob parent_instance; };
G_DEFINE_FINAL_TYPE(CraftScrapGolem, craft_scrap_golem, CRAFT_TYPE_MOB)

static void
craft_scrap_golem_die(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	drop_some(entity, ctx, "steel_ingot", 1 + craft_entity_get_id(entity) % 3);
	drop_some(entity, ctx, "electronic_scrap", 1);
}

static void
craft_scrap_golem_class_init(
	CraftScrapGolemClass *klass
){
	CraftMobClass *m = CRAFT_MOB_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->kind = "scrap_golem";
	CRAFT_ENTITY_CLASS(klass)->die = craft_scrap_golem_die;
	m->hostile = TRUE;
	m->speed = 1.1;
	m->attack_damage = 8.0;
	m->attack_type = CRAFT_DAMAGE_BLUNT;
	m->sight = 20.0;
	m->max_health = 60.0;
}

static void
craft_scrap_golem_init(
	CraftScrapGolem *self
){
	craft_entity_set_size(CRAFT_ENTITY(self), 0.7, 2.4);
	craft_entity_set_health(CRAFT_ENTITY(self), CRAFT_MOB_GET_CLASS(self)->max_health);
}

/*
 * the sentinel (0.80): a guard drone of the lost base on Mars, quick and
 * watchful, plated against small arms; craft-mars-base.c calls them.
 */
struct _CraftSentinel { CraftMob parent_instance; };
G_DEFINE_FINAL_TYPE(CraftSentinel, craft_sentinel, CRAFT_TYPE_MOB)

static void
craft_sentinel_die(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	drop_some(entity, ctx, "electronic_scrap", 1 + craft_entity_get_id(entity) % 2);
	if (craft_entity_get_id(entity) % 4 == 0)
		drop_some(entity, ctx, "battery_cell", 1);
}

static void
craft_sentinel_class_init(
	CraftSentinelClass *klass
){
	CraftMobClass *m = CRAFT_MOB_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->kind = "sentinel";
	CRAFT_ENTITY_CLASS(klass)->die = craft_sentinel_die;
	m->hostile = TRUE;
	m->speed = 3.0;
	m->attack_damage = 5.0;
	m->sight = 28.0;
	m->max_health = 32.0;
}

static void
craft_sentinel_init(
	CraftSentinel *self
){
	craft_entity_set_size(CRAFT_ENTITY(self), 0.5, 1.3);
	craft_entity_set_health(CRAFT_ENTITY(self), CRAFT_MOB_GET_CLASS(self)->max_health);
}

/*
 * the cinder crawler (0.41): a shelled beast of the Deep, low and fast,
 * its shell hard against blades and bullets and fire; it drops sulfur and
 * the ember dust tracers and dragon's breath need.
 */
struct _CraftCinderCrawler { CraftMob parent_instance; };
G_DEFINE_FINAL_TYPE(CraftCinderCrawler, craft_cinder_crawler, CRAFT_TYPE_MOB)

static void
craft_cinder_crawler_die(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	drop_some(entity, ctx, "sulfur", 1 + craft_entity_get_id(entity) % 2);
	drop_some(entity, ctx, "ember_dust", 2);
}

static void
craft_cinder_crawler_class_init(
	CraftCinderCrawlerClass *klass
){
	CraftMobClass *m = CRAFT_MOB_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->kind = "cinder_crawler";
	CRAFT_ENTITY_CLASS(klass)->die = craft_cinder_crawler_die;
	m->hostile = TRUE;
	m->speed = 3.0;
	m->attack_damage = 4.0;
	m->attack_type = CRAFT_DAMAGE_PIERCE;
	m->sight = 18.0;
	m->max_health = 24.0;
}

static void
craft_cinder_crawler_init(
	CraftCinderCrawler *self
){
	craft_entity_set_size(CRAFT_ENTITY(self), 0.8, 0.8);
	craft_entity_set_health(CRAFT_ENTITY(self), CRAFT_MOB_GET_CLASS(self)->max_health);
}

struct _CraftMagmaBrute { CraftMob parent_instance; };
G_DEFINE_FINAL_TYPE(CraftMagmaBrute, craft_magma_brute, CRAFT_TYPE_MOB)

static void
craft_magma_brute_die(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	drop_some(entity, ctx, "ember_crystal", 1 + craft_entity_get_id(entity) % 2);
}

static void
craft_magma_brute_class_init(
	CraftMagmaBruteClass *klass
){
	CraftMobClass *m = CRAFT_MOB_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->kind = "magma_brute";
	CRAFT_ENTITY_CLASS(klass)->die = craft_magma_brute_die;
	m->attack_type = CRAFT_DAMAGE_FIRE;
	m->hostile = TRUE;
	m->speed = 0.9;
	m->attack_damage = 7.0;
	m->sight = 14.0;
	m->max_health = 40.0;
}

static void
craft_magma_brute_init(
	CraftMagmaBrute *self
){
	craft_entity_set_size(CRAFT_ENTITY(self), 0.5, 2.2);
	craft_entity_set_density(CRAFT_ENTITY(self), 2600.0);
}
