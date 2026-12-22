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

	/*< private >*/
	gpointer _reserved[7];
};

gboolean
craft_mob_is_hostile(
	CraftMob *self
);

#define CRAFT_TYPE_ZOMBIE (craft_zombie_get_type())
G_DECLARE_FINAL_TYPE(CraftZombie, craft_zombie, CRAFT, ZOMBIE, CraftMob)

#define CRAFT_TYPE_SPIDER (craft_spider_get_type())
G_DECLARE_FINAL_TYPE(CraftSpider, craft_spider, CRAFT, SPIDER, CraftMob)

#define CRAFT_TYPE_COW (craft_cow_get_type())
G_DECLARE_FINAL_TYPE(CraftCow, craft_cow, CRAFT, COW, CraftMob)

/* the Deep's mobs (0.31) */
#define CRAFT_TYPE_ASH_WRAITH (craft_ash_wraith_get_type())
G_DECLARE_FINAL_TYPE(CraftAshWraith, craft_ash_wraith, CRAFT, ASH_WRAITH, CraftMob)

#define CRAFT_TYPE_MAGMA_BRUTE (craft_magma_brute_get_type())
G_DECLARE_FINAL_TYPE(CraftMagmaBrute, craft_magma_brute, CRAFT, MAGMA_BRUTE, CraftMob)

/* 0.41: armoured monsters (their hides in data/combat.yaml) */
#define CRAFT_TYPE_SCRAP_GOLEM (craft_scrap_golem_get_type())
G_DECLARE_FINAL_TYPE(CraftScrapGolem, craft_scrap_golem, CRAFT, SCRAP_GOLEM, CraftMob)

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
craft_mob_alert(
	CraftMob      *self,
	const gdouble *pos
);

G_END_DECLS

#endif /* CRAFT_ENTITIES_H */
