/* craft-entity.c - things in the world that are not blocks or players
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-server-private.h"

#include <math.h>

typedef struct
{
	guint    id;
	gdouble  pos[3];
	gdouble  vel[3];
	gdouble  yaw;
	gdouble  half_width;
	gdouble  height;
	gdouble  health;
	gboolean removed;
	gboolean on_ground;
	gboolean moved;
	gboolean data_changed;   /* its describe() data changed since it was sent (0.33) */
	guint64  age;
	gdouble  density;    /* kg/m^3: floats in denser fluid, sinks in lighter */
} CraftEntityPrivate;

G_DEFINE_ABSTRACT_TYPE_WITH_PRIVATE(CraftEntity, craft_entity, G_TYPE_OBJECT)

enum
{
	SIGNAL_HURT,
	SIGNAL_DIED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

#define PRIV(self) ((CraftEntityPrivate *)craft_entity_get_instance_private(CRAFT_ENTITY(self)))

static void
craft_entity_real_tick(
	CraftEntity     *self,
	CraftEntityTick *ctx
){
	craft_entity_physics(self, ctx, 32.0, 0.0);
}

static void
craft_entity_real_hurt(
	CraftEntity     *self,
	CraftEntityTick *ctx,
	gdouble          amount,
	guint            attacker
){
	CraftEntityPrivate *p = PRIV(self);

	(void)attacker;
	if (p->removed)
		return;
	p->health -= amount;
	if (p->health <= 0.0)
	{
		CraftEntityClass *klass = CRAFT_ENTITY_GET_CLASS(self);

		if (klass->die != NULL)
			klass->die(self, ctx);
		g_signal_emit(self, signals[SIGNAL_DIED], 0);
		p->removed = TRUE;
	}
}

static void
craft_entity_class_init(
	CraftEntityClass *klass
){
	klass->kind = "entity";
	klass->tick = craft_entity_real_tick;
	klass->hurt = craft_entity_real_hurt;

	/**
	 * CraftEntity::hurt:
	 * @self: the entity
	 * @amount: the damage taken
	 *
	 * Emitted on the region thread after the entity took damage.
	 */
	signals[SIGNAL_HURT] =
		g_signal_new("hurt", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, G_TYPE_DOUBLE);

	/**
	 * CraftEntity::died:
	 * @self: the entity
	 *
	 * Emitted on the region thread when its health reached zero.
	 */
	signals[SIGNAL_DIED] =
		g_signal_new("died", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
craft_entity_init(
	CraftEntity *self
){
	CraftEntityPrivate *p = PRIV(self);

	p->half_width = 0.3;
	p->height = 0.9;
	p->health = 1.0;
	p->moved = TRUE;
	p->density = 900.0;
}

/**
 * craft_entity_action:
 * @self: an entity whose window a player has open (a robot's panel)
 * @session: (type gpointer): the player's session (CraftSession, private)
 * @id: the button pressed
 * @arg: what came with it
 *
 * A button in the entity's window was pressed.  Called on the thread
 * ticking its region.
 */
void
craft_entity_action(
	CraftEntity *self,
	gpointer     session,
	const gchar *id,
	const gchar *arg
){
	CraftEntityClass *klass;

	g_return_if_fail(CRAFT_IS_ENTITY(self));
	klass = CRAFT_ENTITY_GET_CLASS(self);
	if (klass->action != NULL && id != NULL)
		klass->action(self, session, id, arg != NULL ? arg : "");
}

/**
 * craft_entity_get_kind:
 * @self: an entity
 *
 * Returns: (transfer none): its kind name
 */
const gchar *
craft_entity_get_kind(
	CraftEntity *self
){
	g_return_val_if_fail(CRAFT_IS_ENTITY(self), NULL);
	return CRAFT_ENTITY_GET_CLASS(self)->kind;
}

/**
 * craft_entity_get_id:
 * @self: an entity
 *
 * Returns: its id (shared with players' ids; 0 until spawned)
 */
guint
craft_entity_get_id(
	CraftEntity *self
){
	g_return_val_if_fail(CRAFT_IS_ENTITY(self), 0);
	return PRIV(self)->id;
}

/**
 * craft_entity_set_id:
 * @self: an entity
 * @id: the id the server gave it
 */
void
craft_entity_set_id(
	CraftEntity *self,
	guint        id
){
	g_return_if_fail(CRAFT_IS_ENTITY(self));
	PRIV(self)->id = id;
}

/**
 * craft_entity_get_position:
 * @self: an entity
 * @out: (out caller-allocates) (array fixed-size=3): its feet
 */
void
craft_entity_get_position(
	CraftEntity *self,
	gdouble     *out
){
	CraftEntityPrivate *p;

	g_return_if_fail(CRAFT_IS_ENTITY(self));
	p = PRIV(self);
	out[0] = p->pos[0];
	out[1] = p->pos[1];
	out[2] = p->pos[2];
}

/**
 * craft_entity_set_position:
 * @self: an entity
 * @x: feet X
 * @y: feet Y
 * @z: feet Z
 */
void
craft_entity_set_position(
	CraftEntity *self,
	gdouble      x,
	gdouble      y,
	gdouble      z
){
	CraftEntityPrivate *p;

	g_return_if_fail(CRAFT_IS_ENTITY(self));
	p = PRIV(self);
	p->pos[0] = x;
	p->pos[1] = y;
	p->pos[2] = z;
	p->moved = TRUE;
}

/**
 * craft_entity_get_velocity:
 * @self: an entity
 * @out: (out caller-allocates) (array fixed-size=3): blocks per second
 */
void
craft_entity_get_velocity(
	CraftEntity *self,
	gdouble     *out
){
	CraftEntityPrivate *p;

	g_return_if_fail(CRAFT_IS_ENTITY(self));
	p = PRIV(self);
	out[0] = p->vel[0];
	out[1] = p->vel[1];
	out[2] = p->vel[2];
}

/**
 * craft_entity_set_velocity:
 * @self: an entity
 * @x: X speed
 * @y: Y speed
 * @z: Z speed
 */
void
craft_entity_set_velocity(
	CraftEntity *self,
	gdouble      x,
	gdouble      y,
	gdouble      z
){
	CraftEntityPrivate *p;

	g_return_if_fail(CRAFT_IS_ENTITY(self));
	p = PRIV(self);
	p->vel[0] = x;
	p->vel[1] = y;
	p->vel[2] = z;
}

/**
 * craft_entity_set_density:
 * @self: an entity
 * @density: kilograms per cubic metre (water is 1000)
 *
 * How the entity behaves in fluid: lighter than a fluid it floats in it
 * (partly out of it), heavier it sinks. The default, 900, floats in water
 * and sinks in crude oil.
 */
void
craft_entity_set_density(
	CraftEntity *self,
	gdouble      density
){
	g_return_if_fail(CRAFT_IS_ENTITY(self));
	g_return_if_fail(density > 0.0);
	PRIV(self)->density = density;
}

/**
 * craft_entity_get_density:
 * @self: an entity
 *
 * Returns: its density, kg/m^3
 */
gdouble
craft_entity_get_density(
	CraftEntity *self
){
	g_return_val_if_fail(CRAFT_IS_ENTITY(self), 900.0);
	return PRIV(self)->density;
}

/**
 * craft_entity_get_yaw:
 * @self: an entity
 *
 * Returns: the direction it faces, degrees (0: -Z)
 */
gdouble
craft_entity_get_yaw(
	CraftEntity *self
){
	g_return_val_if_fail(CRAFT_IS_ENTITY(self), 0.0);
	return PRIV(self)->yaw;
}

/**
 * craft_entity_set_yaw:
 * @self: an entity
 * @yaw: degrees
 */
void
craft_entity_set_yaw(
	CraftEntity *self,
	gdouble      yaw
){
	g_return_if_fail(CRAFT_IS_ENTITY(self));
	PRIV(self)->yaw = yaw;
	PRIV(self)->moved = TRUE;
}

/**
 * craft_entity_set_size:
 * @self: an entity
 * @half_width: half its width, blocks
 * @height: its height, blocks
 */
void
craft_entity_set_size(
	CraftEntity *self,
	gdouble      half_width,
	gdouble      height
){
	g_return_if_fail(CRAFT_IS_ENTITY(self));
	PRIV(self)->half_width = half_width;
	PRIV(self)->height = height;
}

/**
 * craft_entity_get_size:
 * @self: an entity
 * @half_width: (out): half its width
 * @height: (out): its height
 */
void
craft_entity_get_size(
	CraftEntity *self,
	gdouble     *half_width,
	gdouble     *height
){
	g_return_if_fail(CRAFT_IS_ENTITY(self));
	*half_width = PRIV(self)->half_width;
	*height = PRIV(self)->height;
}

/**
 * craft_entity_get_health:
 * @self: an entity
 *
 * Returns: its health
 */
gdouble
craft_entity_get_health(
	CraftEntity *self
){
	g_return_val_if_fail(CRAFT_IS_ENTITY(self), 0.0);
	return PRIV(self)->health;
}

/**
 * craft_entity_set_health:
 * @self: an entity
 * @health: its health
 */
void
craft_entity_set_health(
	CraftEntity *self,
	gdouble      health
){
	g_return_if_fail(CRAFT_IS_ENTITY(self));
	PRIV(self)->health = health;
}

/**
 * craft_entity_is_removed:
 * @self: an entity
 *
 * Returns: whether it is gone (the region drops it after the tick)
 */
gboolean
craft_entity_is_removed(
	CraftEntity *self
){
	g_return_val_if_fail(CRAFT_IS_ENTITY(self), TRUE);
	return PRIV(self)->removed;
}

/**
 * craft_entity_remove:
 * @self: an entity
 */
void
craft_entity_remove(
	CraftEntity *self
){
	g_return_if_fail(CRAFT_IS_ENTITY(self));
	PRIV(self)->removed = TRUE;
}

/**
 * craft_entity_is_on_ground:
 * @self: an entity
 *
 * Returns: whether it stood on a block after its last physics step
 */
gboolean
craft_entity_is_on_ground(
	CraftEntity *self
){
	g_return_val_if_fail(CRAFT_IS_ENTITY(self), FALSE);
	return PRIV(self)->on_ground;
}

/**
 * craft_entity_get_age:
 * @self: an entity
 *
 * Returns: ticks since it spawned
 */
guint64
craft_entity_get_age(
	CraftEntity *self
){
	g_return_val_if_fail(CRAFT_IS_ENTITY(self), 0);
	return PRIV(self)->age;
}

/**
 * craft_entity_set_age:
 * @self: an entity
 * @age: ticks since it spawned
 *
 * For one that comes back from being parked or saved.
 */
void
craft_entity_set_age(
	CraftEntity *self,
	guint64      age
){
	g_return_if_fail(CRAFT_IS_ENTITY(self));
	PRIV(self)->age = age;
}

/**
 * craft_entity_mark_data_changed:
 * @self: an entity
 *
 * Says its kind-specific data (what #CraftEntityClass.describe adds)
 * changed: players who already see it get it again (ENTITY_DATA) at the
 * region's next entity sync.
 */
void
craft_entity_mark_data_changed(
	CraftEntity *self
){
	g_return_if_fail(CRAFT_IS_ENTITY(self));
	PRIV(self)->data_changed = TRUE;
}

/**
 * craft_entity_take_data_changed:
 * @self: an entity
 *
 * Returns: whether its data changed since the last call (clears it)
 */
gboolean
craft_entity_take_data_changed(
	CraftEntity *self
){
	gboolean changed;

	g_return_val_if_fail(CRAFT_IS_ENTITY(self), FALSE);
	changed = PRIV(self)->data_changed;
	PRIV(self)->data_changed = FALSE;
	return changed;
}

/**
 * craft_entity_take_moved:
 * @self: an entity
 *
 * Returns: whether it moved or turned since the last call (clears it)
 */
gboolean
craft_entity_take_moved(
	CraftEntity *self
){
	gboolean moved;

	g_return_val_if_fail(CRAFT_IS_ENTITY(self), FALSE);
	moved = PRIV(self)->moved;
	PRIV(self)->moved = FALSE;
	return moved;
}

/**
 * craft_entity_tick:
 * @self: an entity
 * @ctx: the region's tick context
 */
void
craft_entity_tick(
	CraftEntity     *self,
	CraftEntityTick *ctx
){
	g_return_if_fail(CRAFT_IS_ENTITY(self));
	PRIV(self)->age++;
	if (CRAFT_ENTITY_GET_CLASS(self)->tick != NULL)
		CRAFT_ENTITY_GET_CLASS(self)->tick(self, ctx);
}

/**
 * craft_entity_hurt:
 * @self: an entity
 * @ctx: the region's tick context
 * @amount: damage
 * @attacker: the attacking player or entity id, 0 for none
 */
void
craft_entity_hurt(
	CraftEntity     *self,
	CraftEntityTick *ctx,
	gdouble          amount,
	guint            attacker
){
	gdouble before;

	g_return_if_fail(CRAFT_IS_ENTITY(self));
	before = craft_entity_is_removed(self) ? -1.0 : craft_entity_get_health(self);
	if (CRAFT_ENTITY_GET_CLASS(self)->hurt != NULL)
		CRAFT_ENTITY_GET_CLASS(self)->hurt(self, ctx, amount, attacker);
	/* (0.127) those near see it */
	if (before >= 0.0 && CRAFT_IS_MOB(self))
		craft_hits_tell(ctx, self, before - craft_entity_get_health(self), attacker);
	g_signal_emit(self, signals[SIGNAL_HURT], 0, amount);
}

/**
 * craft_entity_describe:
 * @self: an entity
 *
 * Returns: (transfer floating): kind-specific data for clients (`a{sv}`)
 */
GVariant *
craft_entity_describe(
	CraftEntity *self
){
	GVariantBuilder b;

	g_return_val_if_fail(CRAFT_IS_ENTITY(self), NULL);
	g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
	if (CRAFT_ENTITY_GET_CLASS(self)->describe != NULL)
		CRAFT_ENTITY_GET_CLASS(self)->describe(self, &b);
	return g_variant_builder_end(&b);
}

/**
 * craft_entity_physics:
 * @self: an entity
 * @ctx: the region's tick context
 * @gravity: downward acceleration, blocks per second squared (0: none)
 * @step_height: ledges it walks up without jumping
 *
 * Applies gravity and moves by the velocity with libregnum's block mover;
 * blocked axes stop their velocity, landing applies ground friction to
 * the horizontal speed of things that are not walking (callers set it
 * each tick when they walk).  In fluid the entity is buoyed up by the
 * fluid it displaces (by its density against the fluid's), slowed by the
 * fluid's drag and carried along by its current.
 */
void
craft_entity_physics(
	CraftEntity     *self,
	CraftEntityTick *ctx,
	gdouble          gravity,
	gdouble          step_height
){
	CraftEntityPrivate *p = PRIV(self);
	gdouble dt = craft_entity_tick_get_dt(ctx);
	gdouble motion[3];
	LrgVoxelMoveD mv;
	LrgVoxelFluidSample wet;
	gdouble lo[3] = { p->pos[0] - p->half_width, p->pos[1], p->pos[2] - p->half_width };
	gdouble hi[3] = { p->pos[0] + p->half_width, p->pos[1] + p->height, p->pos[2] + p->half_width };

	p->vel[1] = MAX(p->vel[1] - gravity * dt, -60.0);
	if (gravity > 0.0 && lrg_voxel_fluid_sample_box(craft_entity_tick_get_world(ctx), lo, hi, &wet))
	{
		/* Archimedes: the displaced fluid's weight, against our own */
		gdouble f = wet.fraction;
		gdouble drag = (2.0 + 8.0 * (1.0 - wet.viscosity)) * f;
		gdouble carry = MIN(1.0, f * 1.5) * MIN(1.0, 3.0 * dt);
		guint a;

		p->vel[1] += gravity * (wet.density / p->density) * f * dt;
		for (a = 0; a < 3; a++)
		{
			p->vel[a] *= exp(-drag * dt);
			if (a != 1)
				p->vel[a] += (wet.flow[a] - p->vel[a]) * carry;
		}
		p->vel[1] += wet.flow[1] * carry;
	}
	motion[0] = p->vel[0] * dt;
	motion[1] = p->vel[1] * dt;
	motion[2] = p->vel[2] * dt;
	if (motion[0] == 0.0 && motion[1] == 0.0 && motion[2] == 0.0)
		return;
	/* in double: mobs far from the origin collide as exactly as near it */
	lrg_voxel_world_move_aabb_d(craft_entity_tick_get_world(ctx), p->pos, p->half_width, p->height,
	                            motion, step_height, &mv);
	/* a fence (0.42) is too tall to step onto: a step that lands on one is
	 * refused, so pens hold animals (and fences hold out monsters) */
	if (step_height > 0.0 && mv.position[1] > p->pos[1] + 0.01 && mv.grounded)
	{
		LrgVoxelWorld *world = craft_entity_tick_get_world(ctx);
		LrgVoxelBlockRegistry *reg = lrg_voxel_world_get_registry(world);
		gint fy = (gint)floor(mv.position[1] - 0.05);
		gint x0 = (gint)floor(mv.position[0] - p->half_width);
		gint x1 = (gint)floor(mv.position[0] + p->half_width);
		gint z0 = (gint)floor(mv.position[2] - p->half_width);
		gint z1 = (gint)floor(mv.position[2] + p->half_width);
		gint bx;
		gint bz;

		/* every cell under its feet, not only its middle: its edge may be the part on the post */
		for (bx = x0; bx <= x1; bx++)
			for (bz = z0; bz <= z1; bz++)
			{
				guint16 under = lrg_voxel_world_get_voxel(world, bx, fy, bz);
				const gchar *name = (under != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(reg, under) : NULL;

				if (name != NULL && (g_str_has_suffix(name, "_fence") || g_str_has_suffix(name, "_railing") ||
				                     g_str_has_suffix(name, "_fence_gate")))
				{
					p->vel[0] = p->vel[2] = 0.0;
					return;
				}
			}
	}
	if (fabs(mv.position[0] - p->pos[0]) > 1e-4 || fabs(mv.position[1] - p->pos[1]) > 1e-4 ||
	    fabs(mv.position[2] - p->pos[2]) > 1e-4)
		p->moved = TRUE;
	p->pos[0] = mv.position[0];
	p->pos[1] = mv.position[1];
	p->pos[2] = mv.position[2];
	p->on_ground = mv.grounded;
	if (mv.hit_x)
		p->vel[0] = 0.0;
	if (mv.hit_y)
		p->vel[1] = 0.0;
	if (mv.hit_z)
		p->vel[2] = 0.0;
	if (p->on_ground)
	{
		p->vel[0] *= 0.6;
		p->vel[2] *= 0.6;
	}
}
