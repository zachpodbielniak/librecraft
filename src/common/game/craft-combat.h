/* craft-combat.h - damage types, weapons, armour, guns and ammunition (0.41)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_COMBAT_H
#define CRAFT_COMBAT_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-item.h"

G_BEGIN_DECLS

/**
 * CraftDamageType:
 * @CRAFT_DAMAGE_SLASH: blades
 * @CRAFT_DAMAGE_BLUNT: fists, hammers, falls, zombies
 * @CRAFT_DAMAGE_PIERCE: spears, arrows, spiders
 * @CRAFT_DAMAGE_BALLISTIC: bullets and shot
 * @CRAFT_DAMAGE_FIRE: flames, lava, incendiaries
 * @CRAFT_DAMAGE_BLAST: explosions
 * @CRAFT_DAMAGE_N_TYPES: how many there are
 *
 * What kind of harm something does; armour and mobs resist each type
 * differently.
 */
typedef enum
{
	CRAFT_DAMAGE_SLASH,
	CRAFT_DAMAGE_BLUNT,
	CRAFT_DAMAGE_PIERCE,
	CRAFT_DAMAGE_BALLISTIC,
	CRAFT_DAMAGE_FIRE,
	CRAFT_DAMAGE_BLAST,
	CRAFT_DAMAGE_N_TYPES
} CraftDamageType;

const gchar *
craft_damage_type_to_string(
	CraftDamageType type
);

CraftDamageType
craft_damage_type_from_string(
	const gchar *name
);

/**
 * CraftArmourSlot:
 * @CRAFT_ARMOUR_HEAD: helmets
 * @CRAFT_ARMOUR_CHEST: chestplates, vests and plate carriers
 * @CRAFT_ARMOUR_LEGS: leggings
 * @CRAFT_ARMOUR_FEET: boots
 * @CRAFT_ARMOUR_OFFHAND: the off hand: a shield
 * @CRAFT_ARMOUR_EARS: over the ears (0.94)
 * @CRAFT_ARMOUR_FACE: a mask (0.94)
 * @CRAFT_ARMOUR_BACK: a tank (0.94)
 * @CRAFT_ARMOUR_N_SLOTS: how many there are
 *
 * Where a piece is worn: a player's armour slots, in this order.
 */
typedef enum
{
	CRAFT_ARMOUR_HEAD,
	CRAFT_ARMOUR_CHEST,
	CRAFT_ARMOUR_LEGS,
	CRAFT_ARMOUR_FEET,
	CRAFT_ARMOUR_OFFHAND,
	CRAFT_ARMOUR_EARS,
	CRAFT_ARMOUR_FACE,
	CRAFT_ARMOUR_BACK,
	CRAFT_ARMOUR_N_SLOTS
} CraftArmourSlot;

/**
 * CraftDamage:
 * @amount: hit points before armour
 * @type: a #CraftDamageType
 * @penetration: armour points it goes through
 * @attacker: the entity or player id that did it (0: the world)
 * @crush: armour counts half (a war hammer)
 * @shield_break: a shield does not stop it (an axe)
 * @bleed: hit points more over the next three seconds (a knife)
 * @burn: seconds it sets the target alight
 * @lethal: it can kill (rubber batons cannot)
 *
 * One hit, as weapons, projectiles and mobs deal it.
 */
typedef struct
{
	gdouble          amount;
	CraftDamageType  type;
	gdouble          penetration;
	guint            attacker;
	gboolean         crush;
	gboolean         shield_break;
	gdouble          bleed;
	gdouble          burn;
	gboolean         lethal;
} CraftDamage;

gdouble
craft_damage_after_armour(
	const CraftDamage *damage,
	gdouble            armour
);

/**
 * CraftWeaponAbility:
 * @CRAFT_ABILITY_NONE: nothing more
 * @CRAFT_ABILITY_SWEEP: a sword's swing hits others near the target too
 * @CRAFT_ABILITY_SHIELD_BREAK: an axe goes through shields
 * @CRAFT_ABILITY_REACH: a spear reaches further
 * @CRAFT_ABILITY_CRUSH: a war hammer halves the target's armour
 * @CRAFT_ABILITY_BLEED: a knife's cut keeps bleeding
 *
 * What a melee weapon's class adds to its hits.
 */
typedef enum
{
	CRAFT_ABILITY_NONE,
	CRAFT_ABILITY_SWEEP,
	CRAFT_ABILITY_SHIELD_BREAK,
	CRAFT_ABILITY_REACH,
	CRAFT_ABILITY_CRUSH,
	CRAFT_ABILITY_BLEED
} CraftWeaponAbility;

/**
 * CraftWeaponSpec:
 * @item: the weapon item
 * @class_name: its class ("sword", "axe", "spear", "hammer", "knife")
 * @type: the damage it deals
 * @cooldown: ticks to recover a full swing (a hit sooner does less)
 * @reach: blocks it reaches
 * @ability: what its class adds
 *
 * A melee weapon.
 */
typedef struct
{
	guint16             item;
	const gchar        *class_name;
	CraftDamageType     type;
	guint               cooldown;
	gdouble             reach;
	CraftWeaponAbility  ability;
} CraftWeaponSpec;

/**
 * CraftArmourSpec:
 * @item: the piece
 * @slot: where it is worn
 * @protect: (array fixed-size=6): armour points against each #CraftDamageType
 * @block: a shield's share of a frontal hit it stops (0..1)
 *
 * A piece of armour, or a shield.
 */
typedef struct
{
	guint16          item;
	CraftArmourSlot  slot;
	gdouble          protect[CRAFT_DAMAGE_N_TYPES];
	gdouble          block;
} CraftArmourSpec;

/**
 * CraftAmmoEffect:
 * @CRAFT_AMMO_PLAIN: a hit, nothing more
 * @CRAFT_AMMO_FIRE: sets what it hits alight
 * @CRAFT_AMMO_EXPLODE: bursts where it hits (HEI)
 * @CRAFT_AMMO_TRACER: draws a glowing trail
 * @CRAFT_AMMO_NONLETHAL: hurts and knocks back, never kills
 *
 * What a round does besides its damage.
 */
typedef enum
{
	CRAFT_AMMO_PLAIN,
	CRAFT_AMMO_FIRE,
	CRAFT_AMMO_EXPLODE,
	CRAFT_AMMO_TRACER,
	CRAFT_AMMO_NONLETHAL
} CraftAmmoEffect;

/**
 * CraftAmmoSpec:
 * @item: the round (an arrow, a cartridge, a shell)
 * @calibre: what fires it ("9mm", "12g", "arrow"...)
 * @damage: hit points a projectile does
 * @penetration: armour points (and block hardness) it goes through
 * @type: its damage type
 * @velocity: blocks a second leaving the barrel (a bow's at full draw)
 * @pellets: projectiles a round makes (shot)
 * @spread: degrees of its own spread (shot), added to the gun's
 * @fouling: how much it fouls a barrel a shot (black powder, cast lead)
 * @effect: what it does besides
 * @radius: an explosive round's blast radius, blocks
 * @casing: (nullable): the empty case a shot leaves (to reload), or %NULL
 *
 * A round of ammunition.
 */
typedef struct
{
	guint16          item;
	const gchar     *calibre;
	gdouble          damage;
	gdouble          penetration;
	CraftDamageType  type;
	gdouble          velocity;
	guint            pellets;
	gdouble          spread;
	guint            fouling;
	CraftAmmoEffect  effect;
	gdouble          radius;
	guint16          casing;
} CraftAmmoSpec;

/**
 * CraftGunSpec:
 * @item: the gun (or bow)
 * @calibre: the rounds it takes
 * @magazine: rounds it holds loaded (0: a bow, drawn from the inventory)
 * @fire_ticks: ticks between shots at least
 * @reload_ticks: ticks a reload takes
 * @draw_ticks: a bow's draw to full strength (0: a gun)
 * @spread: degrees of spread
 * @recoil: degrees the view kicks up a shot
 * @noise: blocks within which a shot alerts monsters
 * @automatic: fires while the trigger is held
 * @zoom: a scope's magnification (0: none)
 * @damage_scale: its rounds' damage times this (a longer barrel)
 *
 * A firearm or a bow.
 */
typedef struct
{
	guint16      item;
	const gchar *calibre;
	guint        magazine;
	guint        fire_ticks;
	guint        reload_ticks;
	guint        draw_ticks;
	gdouble      spread;
	gdouble      recoil;
	gdouble      noise;
	gboolean     automatic;
	gdouble      zoom;
	gdouble      damage_scale;
} CraftGunSpec;

/**
 * CraftMobArmour:
 * @kind: the mob's kind
 * @protect: (array fixed-size=6): its armour points against each type
 *
 * How hard a mob's hide is (data/combat.yaml `mobs:`).
 */
typedef struct
{
	const gchar *kind;
	gdouble      protect[CRAFT_DAMAGE_N_TYPES];
} CraftMobArmour;

#define CRAFT_TYPE_COMBAT_TABLE (craft_combat_table_get_type())
G_DECLARE_FINAL_TYPE(CraftCombatTable, craft_combat_table, CRAFT, COMBAT_TABLE, GObject)

CraftCombatTable *
craft_combat_table_load(
	const gchar        *data_dir,
	CraftItemRegistry  *items,
	GError            **error
);

const CraftWeaponSpec *
craft_combat_table_weapon(
	CraftCombatTable *self,
	guint16           item
);

const CraftArmourSpec *
craft_combat_table_armour(
	CraftCombatTable *self,
	guint16           item
);

const CraftGunSpec *
craft_combat_table_gun(
	CraftCombatTable *self,
	guint16           item
);

const CraftAmmoSpec *
craft_combat_table_ammo(
	CraftCombatTable *self,
	guint16           item
);

const CraftMobArmour *
craft_combat_table_mob(
	CraftCombatTable *self,
	const gchar      *kind
);

GPtrArray *
craft_combat_table_list_ammo(
	CraftCombatTable *self
);

GPtrArray *
craft_combat_table_list_guns(
	CraftCombatTable *self
);

void
craft_combat_table_set_default(
	CraftCombatTable *table
);

CraftCombatTable *
craft_combat_table_get_default(void);

/* ── a gun's stack data: what it has loaded ──────────────────────────── */

/**
 * craft_gun_data_round:
 * @data: a gun stack's data
 *
 * A loaded gun's stack data holds the round it is loaded with (bits
 * 0-15), how many (bits 16-23) and its barrel's fouling (bits 24-31).
 *
 * Returns: the item id of the loaded round (0: none)
 */
#define craft_gun_data_round(data)   ((guint16)((data) & 0xFFFFu))
#define craft_gun_data_count(data)   ((guint)(((data) >> 16) & 0xFFu))
#define craft_gun_data_fouling(data) ((guint)(((data) >> 24) & 0xFFu))
#define craft_gun_data_make(round, count, fouling) \
	((guint32)((round) & 0xFFFFu) | ((guint32)((count) & 0xFFu) << 16) | ((guint32)((fouling) & 0xFFu) << 24))

G_END_DECLS

#endif /* CRAFT_COMBAT_H */
