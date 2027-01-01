/* craft-world-mode-table.h - world modes (0.54): the mode files and their
 * resolved settings
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_WORLD_MODE_TABLE_H
#define CRAFT_WORLD_MODE_TABLE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include <yaml-glib.h>

G_BEGIN_DECLS

/**
 * CraftInventorySystem:
 * @CRAFT_INVENTORY_SYSTEM_CLASSIC: 36 slots and armour (every mode before 0.54)
 * @CRAFT_INVENTORY_SYSTEM_GRID: gear and grids, Tarkov-like (0.55)
 *
 * Which inventory players carry in a world.
 */
typedef enum
{
	CRAFT_INVENTORY_SYSTEM_CLASSIC,
	CRAFT_INVENTORY_SYSTEM_GRID
} CraftInventorySystem;

/**
 * CraftDeathRule:
 * @CRAFT_DEATH_RULE_DROP: everything carried falls where the player died
 * @CRAFT_DEATH_RULE_BODY: a body keeps it, to be looted back (0.55; until
 *   then it drops)
 * @CRAFT_DEATH_RULE_KEEP: the player keeps everything
 *
 * What happens to a player's things when they die.
 */
typedef enum
{
	CRAFT_DEATH_RULE_DROP,
	CRAFT_DEATH_RULE_BODY,
	CRAFT_DEATH_RULE_KEEP
} CraftDeathRule;

/**
 * CraftBaseRule:
 * @CRAFT_BASE_RULE_NONE: no bases (no claims either)
 * @CRAFT_BASE_RULE_CLAIMS: land claims, as in survival
 * @CRAFT_BASE_RULE_HIDEOUT: a hideout: a base core and its safe zone (0.59)
 * @CRAFT_BASE_RULE_TRAIN: a train on the endless line (0.76)
 *
 * How players hold ground.
 */
typedef enum
{
	CRAFT_BASE_RULE_NONE,
	CRAFT_BASE_RULE_CLAIMS,
	CRAFT_BASE_RULE_HIDEOUT,
	CRAFT_BASE_RULE_TRAIN
} CraftBaseRule;

/**
 * CraftPursuit:
 * @CRAFT_PURSUIT_OFF: nothing follows the train: only fuel and loot move it on
 * @CRAFT_PURSUIT_EASY: a small horde, slow to come
 * @CRAFT_PURSUIT_NORMAL: the mode as it is meant
 * @CRAFT_PURSUIT_HARD: a large one, soon there
 *
 * How hard the horde follows a party's train (0.76).
 */
typedef enum
{
	CRAFT_PURSUIT_OFF,
	CRAFT_PURSUIT_EASY,
	CRAFT_PURSUIT_NORMAL,
	CRAFT_PURSUIT_HARD
} CraftPursuit;

/**
 * CraftWorldModeKitItem:
 * @item: an item's name
 * @count: how many
 *
 * One line of a respawn kit.
 */
typedef struct
{
	gchar *item;
	guint  count;
} CraftWorldModeKitItem;

/**
 * CraftWorldModeSpawn:
 * @mob: what spawns (a mob kind: zombie, spider, ...)
 * @weight: how often, against the others in the table
 * @time: "day", "night" or "any"
 * @zone: where (a zone name the generator knows, or "any")
 * @group: how many come together (at least 1)
 *
 * One line of a mode's spawn table.
 */
typedef struct
{
	gchar  *mob;
	guint   weight;
	gchar  *time;
	gchar  *zone;
	guint   group;
} CraftWorldModeSpawn;

/**
 * CraftWorldModeSettings:
 * @name: the mode's name (its file's name)
 * @label: what menus call it
 * @description: one or two sentences for the menus
 * @extends: (nullable): the mode it is built on
 * @class_name: (nullable): a registered CraftWorldMode subclass to run it
 * @generator: (nullable): the world generator new worlds of this mode use
 * @spawn_rule: where new players appear: "world" (the world's spawn) or
 *   "scatter" (a random place near it)
 * @default_gamemode: (nullable): the game mode new players get
 * @inventory: the inventory system
 * @secure_container: (nullable): the secure container new players have
 * @melee_slot: players have a melee slot that survives death
 * @death: what dying does to what a player carries
 * @body_days: how many game days a body lasts
 * @respawn_kit: (element-type CraftWorldModeKitItem): what a player gets
 *   when they first join and each time they respawn
 * @start_kit: (element-type CraftWorldModeKitItem): (0.119) what they get on
 *   top of it the first time, and never again
 * @need_food: hunger
 * @need_water: thirst (0.54)
 * @need_warmth: body temperature (0.54)
 * @water_rate: how fast thirst comes (1: the standard)
 * @warmth_rate: how fast the body warms and cools (1: the standard)
 * @monsters: hostile mobs spawn
 * @animals: animals spawn
 * @research: the tech tree gates crafting
 * @pollution: the air is polluted by what burns
 * @spawns: (element-type CraftWorldModeSpawn): the mode's own spawn table
 *   (empty: the game's)
 * @factions: (array zero-terminated=1) (nullable): factions present (0.57)
 * @bases: how players hold ground
 * @loot: (element-type utf8 utf8) (nullable): loot table name → its
 *   replacement in this mode
 * @intro: (nullable): what a player is told when they join
 * @guide: (nullable): the guide new players follow (0.71): a file in
 *   data/guides/ or a mod's guides/; "none" for no guide
 * @custom: (nullable): the resolved `custom:` mapping, for mods' own keys
 * @zombies_break: (0.58) zombies break through blocks in their way
 * @zombies_infection: (0.58) the chance a zombie's bite infects (0: never)
 * @zombies_hordes: (0.58) hordes come at night
 * @horde_size: (0.58) zombies in a horde (at least)
 * @crowd: (0.97) how many monsters are about a player by day at most
 * @crowd_night: (0.97) and by night
 * @pursuit: (0.76) how hard a horde follows the party's train
 * @craft_stock: (0.76) whether locomotives and cars can be crafted (or must be found)
 * @train_hints: (0.76) whether who is stuck at a hidden stop is helped after ten minutes
 * @start_train: (0.76) (array zero-terminated=1): the rolling stock a party starts with
 * @start_fuel: (0.76) how full its engine's tank is, 0 to 1
 * @start_cargo: (element-type CraftWorldModeKitItem): (0.119) what lies in the
 *   cabinets of the car they live in
 * @start_heater: (0.119) whether its heater is on from the start
 * @town_classes: (0.77) (array zero-terminated=1): the settlements people live in
 *   (village, town, metro); empty for none
 * @town_resident: (0.77) (nullable): the kind of person who lives there (data/factions.yaml)
 * @town_guard: (0.77) (nullable): the kind who guards it
 * @town_active: (0.77) how many residents are about near the players of a region, at most
 * @territory_classes: (0.77) (nullable) (array zero-terminated=1): the settlements factions hold parts of
 * @territory_home: (0.77) (nullable): the faction such a town belongs to, if any
 * @territory_holders: (0.77) (nullable) (array zero-terminated=1): the factions that hold ground
 * @territory_kinds: (0.77) (nullable) (array zero-terminated=1): the kind of person each sends
 * @territory_days: (0.77) days between fights over a district
 * @territory_share: (0.77) of a town's outer districts, how many others hold at first, 0 to 1
 * @territory_squad: (0.77) how many people hold a district
 *
 * A world mode's settings, after `extends:` is resolved: the parent's
 * settings with the mode's own over them.  Immutable once made: shared
 * between threads without a lock.
 */
typedef struct
{
	gchar                 *name;
	gchar                 *label;
	gchar                 *description;
	gchar                 *extends;
	gchar                 *class_name;
	gchar                 *generator;
	gchar                 *spawn_rule;
	gchar                 *default_gamemode;
	CraftInventorySystem   inventory;
	gchar                 *secure_container;
	gboolean               melee_slot;
	CraftDeathRule         death;
	gdouble                body_days;
	GPtrArray             *respawn_kit;
	GPtrArray             *start_kit;
	GPtrArray             *start_cargo;
	gboolean               start_heater;
	gboolean               need_food;
	gboolean               need_water;
	gboolean               need_warmth;
	gdouble                water_rate;
	gdouble                warmth_rate;
	gboolean               monsters;
	gboolean               animals;
	gboolean               research;
	gboolean               pollution;
	GPtrArray             *spawns;
	gchar                **factions;
	CraftBaseRule          bases;
	gboolean               scavenging;
	GHashTable            *loot;
	gchar                 *intro;
	gchar                 *guide;
	YamlMapping           *custom;
	gboolean               zombies_break;
	gdouble                zombies_infection;
	gboolean               zombies_hordes;
	gdouble                horde_size;
	gdouble                crowd;
	gdouble                crowd_night;
	CraftPursuit           pursuit;
	gboolean               craft_stock;
	gboolean               train_hints;
	gchar                **start_train;
	gdouble                start_fuel;
	gchar                **town_classes;
	gchar                 *town_resident;
	gchar                 *town_guard;
	gdouble                town_active;
	gchar                **territory_classes;
	gchar                 *territory_home;
	gchar                **territory_holders;
	gchar                **territory_kinds;
	gdouble                territory_days;
	gdouble                territory_share;
	gdouble                territory_squad;
} CraftWorldModeSettings;

GType
craft_world_mode_settings_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_WORLD_MODE_SETTINGS (craft_world_mode_settings_get_type())

CraftWorldModeSettings *
craft_world_mode_settings_ref(
	CraftWorldModeSettings *settings
);

void
craft_world_mode_settings_unref(
	CraftWorldModeSettings *settings
);

const gchar *
craft_world_mode_settings_get_loot(
	const CraftWorldModeSettings *settings,
	const gchar                  *table
);

#define CRAFT_TYPE_WORLD_MODE_TABLE (craft_world_mode_table_get_type())
G_DECLARE_FINAL_TYPE(CraftWorldModeTable, craft_world_mode_table, CRAFT, WORLD_MODE_TABLE, GObject)

CraftWorldModeTable *
craft_world_mode_table_new(void);

gboolean
craft_world_mode_table_load_dir(
	CraftWorldModeTable  *self,
	const gchar          *dir,
	GError              **error
);

gboolean
craft_world_mode_table_add_data(
	CraftWorldModeTable  *self,
	const gchar          *name,
	const gchar          *yaml,
	GError              **error
);

gchar **
craft_world_mode_table_list(
	CraftWorldModeTable *self
);

gboolean
craft_world_mode_table_has(
	CraftWorldModeTable *self,
	const gchar         *name
);

CraftWorldModeSettings *
craft_world_mode_table_resolve(
	CraftWorldModeTable  *self,
	const gchar          *name,
	GError              **error
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftWorldModeSettings, craft_world_mode_settings_unref)

G_END_DECLS

#endif /* CRAFT_WORLD_MODE_TABLE_H */
