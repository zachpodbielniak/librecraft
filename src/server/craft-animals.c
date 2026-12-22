/* craft-animals.c - farm animals: breeding, growing up, leashes, products, animals.yaml (0.42)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * CraftAnimal is a passive mob with a farm life:
 *
 *   following  it walks after a player within 8 blocks holding one of its
 *              foods (its class's @foods).
 *   breeding   fed (a use with its food) a grown animal is in love for 30
 *              seconds; two of a kind in love within 8 blocks walk to each
 *              other and a baby is born.  Parents rest 5 minutes.  A baby
 *              is half size and grows up in 10 minutes (sooner when fed).
 *   leashes    a leash used on it ties it to that player (it is pulled
 *              along past 5 blocks, and the leash snaps past 16); used
 *              again it comes off.  A player using a fence post ties every
 *              animal leashed to them to the post: it stays within 4.
 *   products   a tame animal drops manure now and then (compost, nitre
 *              beds); a chicken lays eggs; a sheep sheared with shears
 *              gives wool, which grows back; a cow milked with a bucket
 *              fills it.
 *   saving     a tame animal (bred, fed or leashed) is parked when nobody
 *              is near and saved in animals.yaml like a robot; wild ones
 *              despawn as before.
 *
 * Everything runs on the thread ticking the animal's region, except the
 * park/unpark/save/load functions, which run on the global tick.
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <yaml-glib.h>
#include <math.h>
#include <string.h>

#define FOLLOW_RANGE    (8.0)
#define LOVE_TICKS      (600)     /* 30 s */
#define BREED_REST      (6000)    /* 5 min */
#define GROW_TICKS      (12000)   /* 10 min */
#define LEASH_SLACK     (5.0)
#define LEASH_SNAP      (16.0)
#define POST_REACH      (4.0)
#define MANURE_EVERY    (9000)    /* 7.5 min, tame animals */
#define WOOL_REGROW     (6000)
#define MAX_PARKED      (4096)
/* Fix: CWE-400 uncontrolled resource consumption: breeding doubled a herd
 * every few minutes without bound.  No baby when this many animals stand
 * within CROWD_RANGE of the parents, or the region holds this many in all. */
#define CROWD_MAX       (24)
#define CROWD_RANGE     (16.0)
#define REGION_MAX      (256)
#define ANIMALS_YAML    "animals.yaml"

typedef enum
{
	LEASH_NONE,
	LEASH_PLAYER,
	LEASH_POST
} LeashKind;

typedef struct
{
	guint     love;          /* ticks still in love */
	guint     rest;          /* ticks before it may breed again */
	guint     baby;          /* ticks still to grow up, 0: grown */
	gboolean  tame;
	LeashKind leash;
	guint     leash_player;  /* LEASH_PLAYER: the session id */
	gint      post[3];       /* LEASH_POST: the fence post */
	guint     product;       /* ticks to its next egg */
	guint     manure;        /* ticks to its next manure */
	gboolean  sheared;
	guint     wool;          /* ticks for its wool to grow back */
} CraftAnimalPrivate;

G_DEFINE_ABSTRACT_TYPE_WITH_PRIVATE(CraftAnimal, craft_animal, CRAFT_TYPE_MOB)

/* ── helpers ─────────────────────────────────────────────────────────── */

static void
drop_item(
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

static gboolean
eats(
	CraftAnimal *self,
	const gchar *item
){
	const gchar * const *f = CRAFT_ANIMAL_GET_CLASS(self)->foods;

	for (; f != NULL && *f != NULL; f++)
		if (g_strcmp0(*f, item) == 0)
			return TRUE;
	return FALSE;
}

/* its size: half grown as a baby */
static void
set_size(
	CraftAnimal *self
){
	CraftAnimalClass *k = CRAFT_ANIMAL_GET_CLASS(self);
	CraftAnimalPrivate *p = craft_animal_get_instance_private(self);
	gdouble f = (p->baby > 0) ? 0.5 : 1.0;

	craft_entity_set_size(CRAFT_ENTITY(self), k->adult_width * f, k->adult_height * f);
}

static CraftSession *
session_by_id(
	CraftTickRegion *region,
	guint            id
){
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (s->id == id)
			return s;
	}
	return NULL;
}

/* walk at (tx, tz) at @speed, facing it; stops within @near */
static void
walk_to(
	CraftEntity *entity,
	gdouble      tx,
	gdouble      tz,
	gdouble      speed,
	gdouble      near
){
	gdouble pos[3];
	gdouble vel[3];
	gdouble dx;
	gdouble dz;
	gdouble d;

	craft_entity_get_position(entity, pos);
	craft_entity_get_velocity(entity, vel);
	dx = tx - pos[0];
	dz = tz - pos[2];
	d = sqrt(dx * dx + dz * dz);
	if (d > near && d > 0.01)
	{
		vel[0] = dx / d * speed;
		vel[2] = dz / d * speed;
		craft_entity_set_yaw(entity, atan2(-dx, -dz) * 180.0 / G_PI);
	}
	else
		vel[0] = vel[2] = 0.0;
	craft_entity_set_velocity(entity, vel[0], vel[1], vel[2]);
}

static void
drop_leash(
	CraftAnimal     *self,
	CraftEntityTick *ctx
){
	CraftAnimalPrivate *p = craft_animal_get_instance_private(self);

	if (p->leash == LEASH_NONE)
		return;
	p->leash = LEASH_NONE;
	drop_item(CRAFT_ENTITY(self), ctx, "leash", 1);
	craft_entity_mark_data_changed(CRAFT_ENTITY(self));
}

/* ── the tick ────────────────────────────────────────────────────────── */

/*
 * craft_animal_tick:
 *
 * In order: timers (love, rest, growing up, wool, eggs, manure); then
 * what it walks at: its leash, a mate, a player's food; with nothing to
 * walk at, the passive mob's wandering (the parent tick).
 */
static void
craft_animal_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CraftAnimal *self = CRAFT_ANIMAL(entity);
	CraftAnimalClass *klass = CRAFT_ANIMAL_GET_CLASS(self);
	CraftAnimalPrivate *p = craft_animal_get_instance_private(self);
	gdouble speed = CRAFT_MOB_CLASS(klass)->speed;
	gdouble pos[3];
	gboolean steered = FALSE;
	guint i;

	craft_entity_get_position(entity, pos);

	/* 1. timers */
	if (p->love > 0)
		p->love--;
	if (p->rest > 0)
		p->rest--;
	if (p->baby > 0 && --p->baby == 0)
	{
		set_size(self);
		craft_entity_mark_data_changed(entity);
	}
	if (p->sheared && p->wool > 0 && --p->wool == 0)
	{
		p->sheared = FALSE;
		craft_entity_mark_data_changed(entity);
	}
	if (klass->product != NULL && p->baby == 0 && klass->product_every > 0)
	{
		if (p->product == 0)
			p->product = klass->product_every + (craft_entity_get_id(entity) * 977u) % klass->product_every;
		else if (--p->product == 0)
			drop_item(entity, ctx, klass->product, 1);
	}
	if (p->tame && p->baby == 0)
	{
		if (p->manure == 0)
			p->manure = MANURE_EVERY + (craft_entity_get_id(entity) * 613u) % MANURE_EVERY;
		else if (--p->manure == 0)
			drop_item(entity, ctx, "manure", 1);
	}

	/* 2. a leash: to its player (pulled past the slack, snapped past 16), or a post */
	if (p->leash == LEASH_PLAYER)
	{
		CraftSession *s = session_by_id(ctx->region, p->leash_player);
		gdouble d = (s != NULL) ? sqrt((s->pos[0] - pos[0]) * (s->pos[0] - pos[0]) + (s->pos[2] - pos[2]) * (s->pos[2] - pos[2]))
		            : LEASH_SNAP * 2.0;

		if (s == NULL || s->dead || d > LEASH_SNAP)
			drop_leash(self, ctx);
		else if (d > LEASH_SLACK)
		{
			walk_to(entity, s->pos[0], s->pos[2], MAX(speed, 1.0) * 2.0, LEASH_SLACK - 1.0);
			steered = TRUE;
		}
	}
	else if (p->leash == LEASH_POST)
	{
		guint16 id = lrg_voxel_world_has_chunk(ctx->region->world, p->post[0] >> CRAFT_CHUNK_SHIFT, p->post[1] >> CRAFT_CHUNK_SHIFT,
		                                       p->post[2] >> CRAFT_CHUNK_SHIFT)
		             ? lrg_voxel_world_get_voxel(ctx->region->world, p->post[0], p->post[1], p->post[2]) : LRG_VOXEL_AIR;
		gdouble dx = p->post[0] + 0.5 - pos[0];
		gdouble dz = p->post[2] + 0.5 - pos[2];

		/* the post is gone: the leash falls */
		if (id == LRG_VOXEL_AIR || !craft_animals_is_post(ctx->server, id))
			drop_leash(self, ctx);
		else if (dx * dx + dz * dz > POST_REACH * POST_REACH)
		{
			walk_to(entity, p->post[0] + 0.5, p->post[2] + 0.5, speed, POST_REACH - 1.0);
			steered = TRUE;
		}
	}

	/* 3. in love: to the nearest mate of its kind in love; close, a baby */
	if (!steered && p->love > 0)
	{
		CraftAnimal *mate = NULL;
		gdouble best = FOLLOW_RANGE * FOLLOW_RANGE;
		gdouble mp[3] = { 0.0, 0.0, 0.0 };
		guint crowd = 0;
		guint total = 0;

		for (i = 0; i < ctx->region->entities->len; i++)
		{
			CraftEntity *o = g_ptr_array_index(ctx->region->entities, i);
			CraftAnimalPrivate *op;
			gdouble at[3];
			gdouble d2;

			if (o == entity || !CRAFT_IS_ANIMAL(o) || craft_entity_is_removed(o))
				continue;
			/* the herd (any animal) near here and in the region, for the breeding cap */
			craft_entity_get_position(o, at);
			total++;
			if ((at[0] - pos[0]) * (at[0] - pos[0]) + (at[2] - pos[2]) * (at[2] - pos[2]) < CROWD_RANGE * CROWD_RANGE)
				crowd++;
			if (G_OBJECT_TYPE(o) != G_OBJECT_TYPE(entity))
				continue;
			op = craft_animal_get_instance_private(CRAFT_ANIMAL(o));
			/* a mate is grown and in love too */
			if (op->love == 0 || op->baby > 0)
				continue;
			d2 = (at[0] - pos[0]) * (at[0] - pos[0]) + (at[2] - pos[2]) * (at[2] - pos[2]);
			if (d2 < best)
			{
				best = d2;
				mate = CRAFT_ANIMAL(o);
				memcpy(mp, at, sizeof(mp));
			}
		}
		if (mate != NULL)
		{
			CraftAnimalPrivate *mpv = craft_animal_get_instance_private(mate);

			if (best < 1.5 * 1.5 && (crowd >= CROWD_MAX || total >= REGION_MAX))
			{
				/* too crowded: the love passes without a baby (the food is spent) */
				p->love = mpv->love = 0;
			}
			else if (best < 1.5 * 1.5)
			{
				g_autoptr(CraftEntity) baby = craft_mob_new(G_OBJECT_TYPE(entity));
				CraftAnimalPrivate *bp = craft_animal_get_instance_private(CRAFT_ANIMAL(baby));

				p->love = mpv->love = 0;
				p->rest = mpv->rest = BREED_REST;
				bp->baby = GROW_TICKS;
				bp->tame = TRUE;
				set_size(CRAFT_ANIMAL(baby));
				craft_entity_set_position(baby, (pos[0] + mp[0]) / 2.0, pos[1], (pos[2] + mp[2]) / 2.0);
				craft_region_spawn(ctx->server, ctx->region, baby);
			}
			else
			{
				walk_to(entity, mp[0], mp[2], speed, 1.0);
				steered = TRUE;
			}
		}
	}

	/* 4. a player near holding its food */
	if (!steered)
	{
		for (i = 0; i < ctx->region->sessions->len; i++)
		{
			CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);
			const CraftItemStack *held;
			const CraftItemDef *def;
			gdouble dx = s->pos[0] - pos[0];
			gdouble dz = s->pos[2] - pos[2];

			if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || dx * dx + dz * dz > FOLLOW_RANGE * FOLLOW_RANGE)
				continue;
			held = craft_inventory_get(s->inventory, s->selected);
			def = craft_item_stack_is_empty(held) ? NULL : craft_item_registry_get(ctx->server->items, held->item);
			if (def != NULL && eats(self, def->name))
			{
				walk_to(entity, s->pos[0], s->pos[2], speed, 2.0);
				steered = TRUE;
				break;
			}
		}
	}

	/* 5. moved by what it walks at, or wandering as any passive mob */
	if (steered)
		craft_entity_physics(entity, ctx, 32.0, 1.0);
	else
		CRAFT_ENTITY_CLASS(craft_animal_parent_class)->tick(entity, ctx);
}

static void
craft_animal_describe(
	CraftEntity     *entity,
	GVariantBuilder *extra
){
	CraftAnimalPrivate *p = craft_animal_get_instance_private(CRAFT_ANIMAL(entity));

	if (p->baby > 0)
		g_variant_builder_add(extra, "{sv}", "baby", g_variant_new_boolean(TRUE));
	if (p->sheared)
		g_variant_builder_add(extra, "{sv}", "sheared", g_variant_new_boolean(TRUE));
	if (p->leash == LEASH_PLAYER)
		g_variant_builder_add(extra, "{sv}", "leash-player", g_variant_new_uint32(p->leash_player));
	else if (p->leash == LEASH_POST)
		g_variant_builder_add(extra, "{sv}", "leash-post", g_variant_new("(iii)", p->post[0], p->post[1], p->post[2]));
}

static void
craft_animal_die(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	drop_leash(CRAFT_ANIMAL(entity), ctx);
}

static void
craft_animal_class_init(
	CraftAnimalClass *klass
){
	CRAFT_ENTITY_CLASS(klass)->tick = craft_animal_tick;
	CRAFT_ENTITY_CLASS(klass)->describe = craft_animal_describe;
	CRAFT_ENTITY_CLASS(klass)->die = craft_animal_die;
	CRAFT_MOB_CLASS(klass)->hostile = FALSE;
	klass->adult_width = 0.45;
	klass->adult_height = 1.0;
}

static void
craft_animal_init(
	CraftAnimal *self
){
	(void)self;
}

/* ── public bits ─────────────────────────────────────────────────────── */

/**
 * craft_animal_is_baby:
 * @self: an animal
 *
 * Returns: whether it is still growing up
 */
gboolean
craft_animal_is_baby(
	CraftAnimal *self
){
	g_return_val_if_fail(CRAFT_IS_ANIMAL(self), FALSE);
	return ((CraftAnimalPrivate *)craft_animal_get_instance_private(self))->baby > 0;
}

/**
 * craft_animal_is_tame:
 * @self: an animal
 *
 * Returns: whether it is kept (bred, fed or leashed): saved when parked
 */
gboolean
craft_animal_is_tame(
	CraftAnimal *self
){
	g_return_val_if_fail(CRAFT_IS_ANIMAL(self), FALSE);
	return ((CraftAnimalPrivate *)craft_animal_get_instance_private(self))->tame;
}

/* ── the four animals ────────────────────────────────────────────────── */

static const gchar *const cow_foods[] = { "wheat", "corn", NULL };
static const gchar *const pig_foods[] = { "potato", "corn", "berries", NULL };
static const gchar *const chicken_foods[] = { "wheat_seeds", "corn", "cotton_seeds", "pumpkin_seeds", NULL };
static const gchar *const sheep_foods[] = { "wheat", NULL };

/* cow: beef and leather; milk with a bucket */
struct _CraftCow { CraftAnimal parent_instance; };
G_DEFINE_FINAL_TYPE(CraftCow, craft_cow, CRAFT_TYPE_ANIMAL)

static void
craft_cow_die(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CRAFT_ENTITY_CLASS(craft_cow_parent_class)->die(entity, ctx);
	if (craft_animal_is_baby(CRAFT_ANIMAL(entity)))
		return;
	drop_item(entity, ctx, "raw_beef", 1 + craft_entity_get_id(entity) % 3);
	/* and its hide (0.41): leather for armour */
	if (craft_entity_get_id(entity) % 3 != 0)
		drop_item(entity, ctx, "leather", 1);
}

static void
craft_cow_class_init(
	CraftCowClass *klass
){
	CraftAnimalClass *a = CRAFT_ANIMAL_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->kind = "cow";
	CRAFT_ENTITY_CLASS(klass)->die = craft_cow_die;
	CRAFT_MOB_CLASS(klass)->speed = 1.0;
	CRAFT_MOB_CLASS(klass)->max_health = 10.0;
	a->foods = cow_foods;
	a->adult_width = 0.45;
	a->adult_height = 1.4;
}

static void
craft_cow_init(
	CraftCow *self
){
	set_size(CRAFT_ANIMAL(self));
}

/* pig: pork */
struct _CraftPig { CraftAnimal parent_instance; };
G_DEFINE_FINAL_TYPE(CraftPig, craft_pig, CRAFT_TYPE_ANIMAL)

static void
craft_pig_die(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CRAFT_ENTITY_CLASS(craft_pig_parent_class)->die(entity, ctx);
	if (!craft_animal_is_baby(CRAFT_ANIMAL(entity)))
		drop_item(entity, ctx, "raw_pork", 1 + craft_entity_get_id(entity) % 3);
}

static void
craft_pig_class_init(
	CraftPigClass *klass
){
	CraftAnimalClass *a = CRAFT_ANIMAL_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->kind = "pig";
	CRAFT_ENTITY_CLASS(klass)->die = craft_pig_die;
	CRAFT_MOB_CLASS(klass)->speed = 1.0;
	CRAFT_MOB_CLASS(klass)->max_health = 10.0;
	a->foods = pig_foods;
	a->adult_width = 0.45;
	a->adult_height = 0.9;
}

static void
craft_pig_init(
	CraftPig *self
){
	set_size(CRAFT_ANIMAL(self));
}

/* chicken: eggs while alive, feathers and meat when not */
struct _CraftChicken { CraftAnimal parent_instance; };
G_DEFINE_FINAL_TYPE(CraftChicken, craft_chicken, CRAFT_TYPE_ANIMAL)

static void
craft_chicken_die(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CRAFT_ENTITY_CLASS(craft_chicken_parent_class)->die(entity, ctx);
	if (craft_animal_is_baby(CRAFT_ANIMAL(entity)))
		return;
	drop_item(entity, ctx, "raw_chicken", 1);
	drop_item(entity, ctx, "feather", 1 + craft_entity_get_id(entity) % 3);
}

static void
craft_chicken_class_init(
	CraftChickenClass *klass
){
	CraftAnimalClass *a = CRAFT_ANIMAL_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->kind = "chicken";
	CRAFT_ENTITY_CLASS(klass)->die = craft_chicken_die;
	CRAFT_MOB_CLASS(klass)->speed = 1.2;
	CRAFT_MOB_CLASS(klass)->max_health = 4.0;
	a->foods = chicken_foods;
	a->product = "egg";
	a->product_every = 6000;
	a->adult_width = 0.25;
	a->adult_height = 0.7;
}

static void
craft_chicken_init(
	CraftChicken *self
){
	set_size(CRAFT_ANIMAL(self));
}

/* sheep: wool (shears, or when it dies) and mutton */
struct _CraftSheep { CraftAnimal parent_instance; };
G_DEFINE_FINAL_TYPE(CraftSheep, craft_sheep, CRAFT_TYPE_ANIMAL)

static void
craft_sheep_die(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CraftAnimalPrivate *p = craft_animal_get_instance_private(CRAFT_ANIMAL(entity));

	CRAFT_ENTITY_CLASS(craft_sheep_parent_class)->die(entity, ctx);
	if (craft_animal_is_baby(CRAFT_ANIMAL(entity)))
		return;
	drop_item(entity, ctx, "raw_mutton", 1 + craft_entity_get_id(entity) % 2);
	if (!p->sheared)
		drop_item(entity, ctx, "wool", 1);
}

static void
craft_sheep_class_init(
	CraftSheepClass *klass
){
	CraftAnimalClass *a = CRAFT_ANIMAL_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->kind = "sheep";
	CRAFT_ENTITY_CLASS(klass)->die = craft_sheep_die;
	CRAFT_MOB_CLASS(klass)->speed = 1.0;
	CRAFT_MOB_CLASS(klass)->max_health = 8.0;
	a->foods = sheep_foods;
	a->adult_width = 0.45;
	a->adult_height = 1.3;
}

static void
craft_sheep_init(
	CraftSheep *self
){
	set_size(CRAFT_ANIMAL(self));
}

/* ── server side: players and animals ────────────────────────────────── */

/**
 * craft_animals_new: (skip)
 * @kind: cow, pig, chicken or sheep
 *
 * Returns: (transfer full) (nullable): a new animal of that kind
 */
CraftEntity *
craft_animals_new(
	const gchar *kind
){
	if (g_strcmp0(kind, "cow") == 0)
		return craft_mob_new(CRAFT_TYPE_COW);
	if (g_strcmp0(kind, "pig") == 0)
		return craft_mob_new(CRAFT_TYPE_PIG);
	if (g_strcmp0(kind, "chicken") == 0)
		return craft_mob_new(CRAFT_TYPE_CHICKEN);
	if (g_strcmp0(kind, "sheep") == 0)
		return craft_mob_new(CRAFT_TYPE_SHEEP);
	return NULL;
}

/**
 * craft_animals_is_post: (skip)
 * @self: the server
 * @id: a block id
 *
 * Returns: whether a leash ties to that block (a fence)
 */
gboolean
craft_animals_is_post(
	CraftServer *self,
	guint16      id
){
	const gchar *name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(self->registry, id) : NULL;

	return name != NULL && (g_str_has_suffix(name, "_fence") || g_str_has_suffix(name, "fence_post"));
}

/* one off the held stack in survival; @into replaces it when given (a bucket filled) */
static void
use_held(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *into
){
	CraftItemStack st = *craft_inventory_get(s->inventory, s->selected);

	if (s->mode != CRAFT_GAME_MODE_SURVIVAL && into == NULL)
		return;
	if (s->mode == CRAFT_GAME_MODE_SURVIVAL || into != NULL)
	{
		if (st.count <= 1)
			craft_inventory_set(s->inventory, s->selected, NULL);
		else
		{
			st.count--;
			craft_inventory_set(s->inventory, s->selected, &st);
		}
	}
	if (into != NULL)
	{
		CraftItemStack full = { 0, 1, 0, 0 };

		full.item = craft_item_registry_lookup(self->items, into);
		if (full.item != CRAFT_ITEM_NONE && craft_inventory_add(s->inventory, &full) > 0)
		{
			gdouble pos[3] = { s->pos[0], s->pos[1] + 1.0, s->pos[2] };

			craft_region_spawn_item(self, s->region, pos, &full, NULL);
		}
	}
	s->inv_dirty = TRUE;
}

/* wear the held tool one use (shears) */
static void
wear_held(
	CraftSession       *s,
	const CraftItemDef *def
){
	CraftItemStack st = *craft_inventory_get(s->inventory, s->selected);

	if (s->mode != CRAFT_GAME_MODE_SURVIVAL)
		return;
	st.damage++;
	craft_inventory_set(s->inventory, s->selected, (def->durability > 0 && st.damage >= def->durability) ? NULL : &st);
	s->inv_dirty = TRUE;
}

static void
say(
	CraftSession *s,
	const gchar  *text
){
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
}

/**
 * craft_animals_interact: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player
 * @id: the entity used
 *
 * A player's use on an animal with what they hold: food (follow, breed,
 * grow), a leash (on and off), shears (a sheep's wool), a bucket (a cow's
 * milk).  The animal must be within reach.
 *
 * Returns: whether @id was an animal (the use is spent)
 */
gboolean
craft_animals_interact(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint            id
){
	CraftEntity *e = craft_region_find_entity(region, id);
	CraftAnimal *a;
	CraftAnimalPrivate *p;
	const CraftItemStack *held;
	const CraftItemDef *def;
	gdouble pos[3];
	gdouble dx;
	gdouble dy;
	gdouble dz;

	if (e == NULL || !CRAFT_IS_ANIMAL(e) || craft_entity_is_removed(e) || s->dead)
		return FALSE;
	a = CRAFT_ANIMAL(e);
	p = craft_animal_get_instance_private(a);
	craft_entity_get_position(e, pos);
	dx = pos[0] - s->pos[0];
	dy = pos[1] - s->pos[1];
	dz = pos[2] - s->pos[2];
	if (dx * dx + dy * dy + dz * dz > 6.0 * 6.0)
		return TRUE;
	held = craft_inventory_get(s->inventory, s->selected);
	def = craft_item_stack_is_empty(held) ? NULL : craft_item_registry_get(self->items, held->item);
	if (def == NULL)
		return TRUE;

	/* 1. its food: a baby grows sooner; a grown one, rested, falls in love */
	if (eats(a, def->name))
	{
		if (p->baby > 0)
			p->baby = (p->baby > GROW_TICKS / 5) ? p->baby - GROW_TICKS / 5 : 1;
		else if (p->rest == 0 && p->love == 0)
			p->love = LOVE_TICKS;
		else
			return TRUE;
		p->tame = TRUE;
		use_held(self, s, NULL);
		return TRUE;
	}
	/* 2. a leash: on (to this player), or off again (back in hand) */
	if (g_strcmp0(def->name, "leash") == 0)
	{
		if (p->leash == LEASH_NONE)
		{
			CraftItemStack st = *held;

			p->leash = LEASH_PLAYER;
			p->leash_player = s->id;
			p->tame = TRUE;
			/* spent in every mode: taking it off gives one back, so a
			 * creative player must not mint them */
			st.count--;
			craft_inventory_set(s->inventory, s->selected, st.count > 0 ? &st : NULL);
			s->inv_dirty = TRUE;
		}
		craft_entity_mark_data_changed(e);
		return TRUE;
	}
	if (p->leash != LEASH_NONE && (p->leash != LEASH_PLAYER || p->leash_player == s->id) &&
	    g_strcmp0(def->name, "shears") != 0 && g_strcmp0(def->name, "bucket") != 0)
	{
		CraftItemStack leash = { 0, 1, 0, 0 };

		leash.item = craft_item_registry_lookup(self->items, "leash");
		p->leash = LEASH_NONE;
		if (craft_inventory_add(s->inventory, &leash) > 0)
			craft_region_spawn_item(self, region, pos, &leash, NULL);
		s->inv_dirty = TRUE;
		craft_entity_mark_data_changed(e);
		return TRUE;
	}
	/* 3. shears on a woolly sheep */
	if (g_strcmp0(def->name, "shears") == 0 && CRAFT_IS_SHEEP(e))
	{
		CraftItemStack wool = { 0, 0, 0, 0 };

		if (p->sheared || p->baby > 0)
		{
			say(s, "It has no wool to shear yet.");
			return TRUE;
		}
		p->sheared = TRUE;
		p->wool = WOOL_REGROW;
		p->tame = TRUE;
		wool.item = craft_item_registry_lookup(self->items, "wool");
		wool.count = (guint16)g_random_int_range(1, 4);
		pos[1] += 0.8;
		if (wool.item != CRAFT_ITEM_NONE)
			craft_region_spawn_item(self, region, pos, &wool, NULL);
		wear_held(s, def);
		craft_region_sound(self, region, "shears", pos[0], pos[1], pos[2]);
		craft_entity_mark_data_changed(e);
		return TRUE;
	}
	/* 4. a bucket on a cow: milk */
	if (g_strcmp0(def->name, "bucket") == 0 && CRAFT_IS_COW(e) && p->baby == 0)
	{
		use_held(self, s, "milk_bucket");
		craft_region_sound(self, region, "milk", pos[0], pos[1] + 0.5, pos[2]);
		return TRUE;
	}
	return TRUE;
}

/**
 * craft_animals_tie: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player
 * @x: block X of a fence post the player used
 * @y: block Y
 * @z: block Z
 *
 * Every animal leashed to this player is tied to the post.
 *
 * Returns: how many were tied
 */
guint
craft_animals_tie(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z
){
	guint n = 0;
	guint i;

	if (!craft_animals_is_post(self, lrg_voxel_world_get_voxel(region->world, x, y, z)))
		return 0;
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		CraftAnimalPrivate *p;

		if (!CRAFT_IS_ANIMAL(e) || craft_entity_is_removed(e))
			continue;
		p = craft_animal_get_instance_private(CRAFT_ANIMAL(e));
		if (p->leash != LEASH_PLAYER || p->leash_player != s->id)
			continue;
		p->leash = LEASH_POST;
		p->post[0] = x;
		p->post[1] = y;
		p->post[2] = z;
		craft_entity_mark_data_changed(e);
		n++;
	}
	return n;
}

/* ── parking and animals.yaml ────────────────────────────────────────── */

typedef struct
{
	gchar    *kind;
	gdouble   pos[3];
	gdouble   health;
	guint     baby;
	guint     rest;
	gboolean  sheared;
	guint     wool;
	gboolean  posted;
	gint      post[3];
} Parked;

static void
parked_free(
	gpointer data
){
	Parked *p = data;

	g_free(p->kind);
	g_free(p);
}

static Parked *
park_record(
	CraftAnimal *a
){
	CraftAnimalPrivate *pv = craft_animal_get_instance_private(a);
	Parked *p = g_new0(Parked, 1);

	p->kind = g_strdup(craft_entity_get_kind(CRAFT_ENTITY(a)));
	craft_entity_get_position(CRAFT_ENTITY(a), p->pos);
	p->health = craft_entity_get_health(CRAFT_ENTITY(a));
	p->baby = pv->baby;
	p->rest = pv->rest;
	p->sheared = pv->sheared;
	p->wool = pv->wool;
	/* a leash to a player does not keep; a post does */
	p->posted = pv->leash == LEASH_POST;
	memcpy(p->post, pv->post, sizeof(p->post));
	return p;
}

static CraftEntity *
unpark(
	const Parked *p
){
	CraftEntity *e = craft_animals_new(p->kind);
	CraftAnimalPrivate *pv;

	if (e == NULL)
		return NULL;
	pv = craft_animal_get_instance_private(CRAFT_ANIMAL(e));
	pv->tame = TRUE;
	pv->baby = p->baby;
	pv->rest = p->rest;
	pv->sheared = p->sheared;
	pv->wool = p->wool;
	if (p->posted)
	{
		pv->leash = LEASH_POST;
		memcpy(pv->post, p->post, sizeof(pv->post));
	}
	set_size(CRAFT_ANIMAL(e));
	craft_entity_set_position(e, p->pos[0], p->pos[1], p->pos[2]);
	craft_entity_set_health(e, CLAMP(p->health, 1.0, CRAFT_MOB_GET_CLASS(e)->max_health));
	return e;
}

/**
 * craft_animals_park: (skip)
 * @self: the server
 * @animal: an animal nobody is near any more
 *
 * Global tick: a tame animal is kept until its area loads again (a wild
 * one just goes).
 */
void
craft_animals_park(
	CraftServer *self,
	CraftAnimal *animal
){
	if (!craft_animal_is_tame(animal))
		return;
	if (self->parked_animals->len >= MAX_PARKED)
	{
		g_warning("animals: %u are kept already, one is lost", MAX_PARKED);
		return;
	}
	g_ptr_array_add(self->parked_animals, park_record(animal));
}

/**
 * craft_animals_unpark: (skip)
 * @self: the server
 *
 * Global tick: kept animals whose area a region owns again go back into it.
 */
void
craft_animals_unpark(
	CraftServer *self
){
	guint i;

	for (i = 0; i < self->parked_animals->len;)
	{
		Parked *p = g_ptr_array_index(self->parked_animals, i);
		CraftChunkPos c;
		gint64 skey;
		CraftTickRegion *owner;
		CraftEntity *e;

		craft_chunk_pos_from_block((gint)floor(p->pos[0]), (gint)floor(p->pos[1]), (gint)floor(p->pos[2]), &c);
		skey = craft_server_section_of_chunk(self, c.x, c.z);
		owner = g_hash_table_lookup(self->section_owner, &skey);
		if (owner == NULL || !lrg_voxel_world_has_chunk(owner->world, c.x, c.y, c.z))
		{
			i++;
			continue;
		}
		e = unpark(p);
		if (e != NULL)
		{
			craft_entity_set_id(e, craft_server_next_id(self));
			g_ptr_array_add(owner->entities, e);
		}
		g_ptr_array_remove_index_fast(self->parked_animals, i);
	}
}

static void
append_record(
	GString      *text,
	const Parked *p
){
	g_string_append_printf(text, "  - { kind: %s, pos: [%.3f, %.3f, %.3f], health: %.2f, baby: %u, rest: %u, sheared: %s, wool: %u",
	                       p->kind, p->pos[0], p->pos[1], p->pos[2], p->health, p->baby, p->rest,
	                       p->sheared ? "true" : "false", p->wool);
	if (p->posted)
		g_string_append_printf(text, ", post: [%d, %d, %d]", p->post[0], p->post[1], p->post[2]);
	g_string_append(text, " }\n");
}

/**
 * craft_animals_save: (skip)
 * @self: the server
 *
 * Global tick (between region ticks): writes every tame animal, loaded or
 * parked, to animals.yaml.
 */
void
craft_animals_save(
	CraftServer *self
){
	g_autofree gchar *path = NULL;
	g_autoptr(GString) text = NULL;
	g_autoptr(GError) error = NULL;
	guint i;
	guint j;

	if (self->world_dir == NULL || self->parked_animals == NULL)
		return;
	path = g_build_filename(self->world_dir, ANIMALS_YAML, NULL);
	text = g_string_new("# Kept animals (bred, fed or leashed): written by the server.\nanimals:\n");
	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);

		for (j = 0; j < r->entities->len; j++)
		{
			CraftEntity *e = g_ptr_array_index(r->entities, j);
			Parked *p;

			if (!CRAFT_IS_ANIMAL(e) || craft_entity_is_removed(e) || !craft_animal_is_tame(CRAFT_ANIMAL(e)))
				continue;
			p = park_record(CRAFT_ANIMAL(e));
			append_record(text, p);
			parked_free(p);
		}
	}
	for (i = 0; i < self->parked_animals->len; i++)
		append_record(text, g_ptr_array_index(self->parked_animals, i));
	if (!g_file_set_contents(path, text->str, (gssize)text->len, &error))
		g_warning("saving %s: %s", path, error->message);
}

static gdouble
num_at(
	YamlSequence *seq,
	guint         i,
	gboolean     *ok
){
	YamlNode *n = (seq != NULL && i < yaml_sequence_get_length(seq)) ? yaml_sequence_get_element(seq, i) : NULL;
	const gchar *s = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_string(n) : NULL;
	gchar *end = NULL;
	gdouble v;

	if (s == NULL)
	{
		*ok = FALSE;
		return 0.0;
	}
	v = g_ascii_strtod(s, &end);
	if (end == s || !isfinite(v))
		*ok = FALSE;
	return v;
}

static gdouble
member_num(
	YamlMapping *m,
	const gchar *key,
	gdouble      lo,
	gdouble      hi
){
	YamlNode *n = yaml_mapping_get_member(m, key);
	const gchar *s = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_string(n) : NULL;
	gdouble v = (s != NULL) ? g_ascii_strtod(s, NULL) : 0.0;

	return isfinite(v) ? CLAMP(v, lo, hi) : lo;
}

/**
 * craft_animals_load: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads animals.yaml into the parked list (they come back as their areas
 * load).  The file is input: an unknown kind, a position not a number or
 * outside the world is dropped; numbers are clamped.
 *
 * Returns: %FALSE when the file exists but cannot be read
 */
gboolean
craft_animals_load(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(self->world_dir, ANIMALS_YAML, NULL);
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlSequence *list;
	guint i;

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	list = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
	       ? yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "animals") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && self->parked_animals->len < MAX_PARKED; i++)
	{
		YamlNode *n = yaml_sequence_get_element(list, i);
		YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		YamlSequence *pos = (m != NULL) ? yaml_mapping_get_sequence_member(m, "pos") : NULL;
		YamlSequence *post = (m != NULL) ? yaml_mapping_get_sequence_member(m, "post") : NULL;
		YamlNode *kn = (m != NULL) ? yaml_mapping_get_member(m, "kind") : NULL;
		const gchar *kind = (kn != NULL && yaml_node_get_node_type(kn) == YAML_NODE_SCALAR) ? yaml_node_get_string(kn) : NULL;
		g_autoptr(CraftEntity) probe = NULL;
		gboolean ok = TRUE;
		Parked *p;
		guint k;

		if (m == NULL || pos == NULL || yaml_sequence_get_length(pos) != 3 || (probe = craft_animals_new(kind)) == NULL)
			continue;
		p = g_new0(Parked, 1);
		p->kind = g_strdup(craft_entity_get_kind(probe));
		for (k = 0; k < 3; k++)
			p->pos[k] = num_at(pos, k, &ok);
		if (!ok || fabs(p->pos[0]) > 3.0e7 || fabs(p->pos[2]) > 3.0e7 ||
		    p->pos[1] < self->level->min_y || p->pos[1] > self->level->max_y + 1)
		{
			parked_free(p);
			continue;
		}
		p->health = member_num(m, "health", 1.0, 100.0);
		p->baby = (guint)member_num(m, "baby", 0, GROW_TICKS);
		p->rest = (guint)member_num(m, "rest", 0, BREED_REST);
		p->wool = (guint)member_num(m, "wool", 0, WOOL_REGROW);
		{
			YamlNode *sn = yaml_mapping_get_member(m, "sheared");

			p->sheared = sn != NULL && yaml_node_get_node_type(sn) == YAML_NODE_SCALAR &&
			             g_strcmp0(yaml_node_get_string(sn), "true") == 0;
		}
		if (post != NULL && yaml_sequence_get_length(post) == 3)
		{
			gboolean pok = TRUE;

			for (k = 0; k < 3; k++)
				p->post[k] = (gint)CLAMP(num_at(post, k, &pok), -3.0e7, 3.0e7);
			/* a post must be near its animal */
			p->posted = pok && fabs(p->post[0] - p->pos[0]) < 32.0 && fabs(p->post[2] - p->pos[2]) < 32.0 &&
			            fabs(p->post[1] - p->pos[1]) < 32.0;
		}
		g_ptr_array_add(self->parked_animals, p);
	}
	return TRUE;
}

/**
 * craft_animals_init: (skip)
 * @self: the server
 */
void
craft_animals_init(
	CraftServer *self
){
	if (self->parked_animals == NULL)
		self->parked_animals = g_ptr_array_new_with_free_func(parked_free);
}

/**
 * craft_animals_clear: (skip)
 * @self: the server
 */
void
craft_animals_clear(
	CraftServer *self
){
	g_clear_pointer(&self->parked_animals, g_ptr_array_unref);
}
