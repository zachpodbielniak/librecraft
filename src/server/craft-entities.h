/* craft-entities.h - the built-in entities: items, TNT and mobs
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_ENTITIES_H
#define CRAFT_ENTITIES_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include "craft-entity.h"

G_BEGIN_DECLS

/* a dropped item stack */
#define CRAFT_TYPE_ITEM_ENTITY (craft_item_entity_get_type())
G_DECLARE_FINAL_TYPE(CraftItemEntity, craft_item_entity, CRAFT, ITEM_ENTITY, CraftEntity)

CraftEntity *
craft_item_entity_new(
	const CraftItemStack *stack
);

const CraftItemStack *
craft_item_entity_get_stack(
	CraftItemEntity *self
);

void
craft_item_entity_set_count(
	CraftItemEntity *self,
	guint            count
);

void
craft_item_entity_set_of_dead(
	CraftItemEntity *self,
	gboolean         of_dead
);

void
craft_item_entity_set_thrown_by(
	CraftItemEntity *self,
	guint            player
);

guint
craft_item_entity_get_thrown_by(
	CraftItemEntity *self
);

gboolean
craft_item_entity_get_of_dead(
	CraftItemEntity *self
);

gboolean
craft_item_entity_can_pick_up(
	CraftItemEntity *self
);

/* lit TNT, exploding when its fuse runs out */
#define CRAFT_TYPE_PRIMED_TNT (craft_primed_tnt_get_type())
G_DECLARE_FINAL_TYPE(CraftPrimedTnt, craft_primed_tnt, CRAFT, PRIMED_TNT, CraftEntity)

CraftEntity *
craft_primed_tnt_new(
	guint fuse_ticks
);

/* the base of creatures: walking, chasing, attacking, wandering */
#define CRAFT_TYPE_MOB (craft_mob_get_type())
G_DECLARE_DERIVABLE_TYPE(CraftMob, craft_mob, CRAFT, MOB, CraftEntity)

/**
 * CraftMobClass:
 * @parent_class: the parent class
 * @hostile: attacks players (and only spawns in the dark, never on peaceful)
 * @speed: walking speed, blocks per second
 * @attack_damage: damage per hit on normal difficulty
 * @sight: how far it notices players
 * @max_health: health it spawns with
 * @attack_type: a #CraftDamageType for its hits (0.41)
 * @reach: (0.44) 0 for the usual reach; else it stops this far from its
 *   target and hits from there (big mobs)
 *
 * Mobs share movement and targeting; kinds set their numbers (and may
 * override the tick for special behaviour).
 */
struct _CraftMobClass
{
	CraftEntityClass parent_class;

	gboolean hostile;
	gdouble  speed;
	gdouble  attack_damage;
	gdouble  sight;
	gdouble  max_health;
	gint     attack_type;   /* a #CraftDamageType (0.41): blunt unless set */
	gdouble  reach;         /* (0.44) 0: the usual; else it stops this far off and hits from there (big mobs) */

	/*< private >*/
	gpointer _reserved[6];
};

gboolean
craft_mob_is_hostile(
	CraftMob *self
);

gboolean
craft_mob_take_alert(
	CraftMob *self,
	gdouble  *out
);

/**
 * CraftHuman:
 *
 * A person (0.57, src/server/craft-people.c): one of a faction from
 * data/factions.yaml, carrying a loadout from data/loadouts.yaml, who
 * sees, hears, shoots, takes cover, flees, loots bodies and holds posts.
 */
#define CRAFT_TYPE_HUMAN (craft_human_get_type())
G_DECLARE_FINAL_TYPE(CraftHuman, craft_human, CRAFT, HUMAN, CraftMob)

CraftEntity *
craft_human_new(
	const gchar *kind
);

const gchar *
craft_human_get_people_kind(
	CraftHuman *self
);

const gchar *
craft_human_get_faction(
	CraftHuman *self
);

#define CRAFT_TYPE_ZOMBIE (craft_zombie_get_type())
G_DECLARE_FINAL_TYPE(CraftZombie, craft_zombie, CRAFT, ZOMBIE, CraftMob)

/* the zombies of zombie-survival (0.58, src/server/craft-zombies.c) */
#define CRAFT_TYPE_ZOMBIE_RUNNER (craft_zombie_runner_get_type())
G_DECLARE_FINAL_TYPE(CraftZombieRunner, craft_zombie_runner, CRAFT, ZOMBIE_RUNNER, CraftMob)

#define CRAFT_TYPE_ZOMBIE_BRUTE (craft_zombie_brute_get_type())
G_DECLARE_FINAL_TYPE(CraftZombieBrute, craft_zombie_brute, CRAFT, ZOMBIE_BRUTE, CraftMob)

#define CRAFT_TYPE_ZOMBIE_SCREAMER (craft_zombie_screamer_get_type())
G_DECLARE_FINAL_TYPE(CraftZombieScreamer, craft_zombie_screamer, CRAFT, ZOMBIE_SCREAMER, CraftMob)

#define CRAFT_TYPE_ZOMBIE_CRAWLER (craft_zombie_crawler_get_type())
G_DECLARE_FINAL_TYPE(CraftZombieCrawler, craft_zombie_crawler, CRAFT, ZOMBIE_CRAWLER, CraftMob)

gboolean
craft_mob_is_zombie(
	CraftEntity *entity
);

#define CRAFT_TYPE_SPIDER (craft_spider_get_type())
G_DECLARE_FINAL_TYPE(CraftSpider, craft_spider, CRAFT, SPIDER, CraftMob)

/**
 * CraftAnimalClass:
 * @parent_class: the parent class
 * @foods: (array zero-terminated=1): what it eats: held, it follows; fed,
 *   it breeds (and a baby grows faster)
 * @product: (nullable): what it lays now and then (a chicken's eggs)
 * @product_every: ticks between them
 * @adult_width: half width when grown (babies are half of it)
 * @adult_height: height when grown
 *
 * A farm animal (0.42): wanders as a passive mob, follows food, breeds,
 * grows up, can be led on a leash or tied to a fence post, drops manure
 * when tame, and is saved (animals.yaml) once tame: bred, fed or leashed.
 */
struct _CraftAnimalClass
{
	CraftMobClass        parent_class;

	const gchar * const *foods;
	const gchar         *product;
	guint                product_every;
	gdouble              adult_width;
	gdouble              adult_height;

	/*< private >*/
	gpointer _reserved[6];
};

#define CRAFT_TYPE_ANIMAL (craft_animal_get_type())
G_DECLARE_DERIVABLE_TYPE(CraftAnimal, craft_animal, CRAFT, ANIMAL, CraftMob)

gboolean
craft_animal_is_baby(
	CraftAnimal *self
);

gboolean
craft_animal_is_tame(
	CraftAnimal *self
);

#define CRAFT_TYPE_COW (craft_cow_get_type())
G_DECLARE_FINAL_TYPE(CraftCow, craft_cow, CRAFT, COW, CraftAnimal)

/* 0.42: the farm's other animals */
#define CRAFT_TYPE_PIG (craft_pig_get_type())
G_DECLARE_FINAL_TYPE(CraftPig, craft_pig, CRAFT, PIG, CraftAnimal)

#define CRAFT_TYPE_CHICKEN (craft_chicken_get_type())
G_DECLARE_FINAL_TYPE(CraftChicken, craft_chicken, CRAFT, CHICKEN, CraftAnimal)

#define CRAFT_TYPE_SHEEP (craft_sheep_get_type())
G_DECLARE_FINAL_TYPE(CraftSheep, craft_sheep, CRAFT, SHEEP, CraftAnimal)

/* the Deep's mobs (0.31) */
#define CRAFT_TYPE_ASH_WRAITH (craft_ash_wraith_get_type())
G_DECLARE_FINAL_TYPE(CraftAshWraith, craft_ash_wraith, CRAFT, ASH_WRAITH, CraftMob)

#define CRAFT_TYPE_MAGMA_BRUTE (craft_magma_brute_get_type())
G_DECLARE_FINAL_TYPE(CraftMagmaBrute, craft_magma_brute, CRAFT, MAGMA_BRUTE, CraftMob)

/* 0.41: armoured monsters (their hides in data/combat.yaml) */
#define CRAFT_TYPE_SCRAP_GOLEM (craft_scrap_golem_get_type())
G_DECLARE_FINAL_TYPE(CraftScrapGolem, craft_scrap_golem, CRAFT, SCRAP_GOLEM, CraftMob)

#define CRAFT_TYPE_SENTINEL (craft_sentinel_get_type())
G_DECLARE_FINAL_TYPE(CraftSentinel, craft_sentinel, CRAFT, SENTINEL, CraftMob)

#define CRAFT_TYPE_CINDER_CRAWLER (craft_cinder_crawler_get_type())
G_DECLARE_FINAL_TYPE(CraftCinderCrawler, craft_cinder_crawler, CRAFT, CINDER_CRAWLER, CraftMob)

CraftEntity *
craft_mob_new(
	GType type
);

/* ── projectiles (0.41, craft-combat-server.c) ──────────────────────── */

#define CRAFT_TYPE_PROJECTILE (craft_projectile_get_type())
G_DECLARE_FINAL_TYPE(CraftProjectile, craft_projectile, CRAFT, PROJECTILE, CraftEntity)

void
craft_mob_set_nightly(
	CraftMob *self,
	gboolean  nightly
);

gboolean
craft_mob_get_nightly(
	CraftMob *self
);

void
craft_mob_in_the_sun(
	CraftMob        *self,
	CraftEntityTick *ctx,
	gboolean         sun
);

void
craft_mob_stagger(
	CraftMob *self,
	guint     ticks
);

void
craft_mob_alert(
	CraftMob      *self,
	const gdouble *pos
);

G_END_DECLS

#endif /* CRAFT_ENTITIES_H */
