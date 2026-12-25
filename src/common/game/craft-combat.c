/* craft-combat.c - damage types, weapons, armour, guns and ammunition (0.41)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * data/combat.yaml says how everything fights (docs/gameplay/combat/):
 *
 *   classes   melee weapon classes: their damage type, swing cooldown,
 *             reach and ability (a sword sweeps, an axe breaks shields, a
 *             spear reaches, a hammer crushes armour, a knife bleeds)
 *   weapons   which item is of which class
 *   armour    pieces by slot with armour points against each damage type
 *             (and shields, in the off hand, with the share they block)
 *   guns      firearms and bows: calibre, magazine, rates, spread, recoil,
 *             noise, zoom
 *   ammo      rounds: calibre, damage, penetration, type, velocity,
 *             pellets, fouling, effect and the case they leave
 *   mobs      each monster's hide against each damage type
 *
 * The table is read once and shared read-only by every thread.  Items are
 * named; a name the item registry does not know is an error (a typo
 * should not silently disarm a gun).
 *
 * Armour works the same for players and mobs: armour points A against a
 * hit's type, less the hit's penetration (halved first by a war hammer),
 * take a share A / 25 of the damage, at most 80 %
 * (craft_damage_after_armour()).
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

static const gchar *const type_names[CRAFT_DAMAGE_N_TYPES] = {
	"slash", "blunt", "pierce", "ballistic", "fire", "blast"
};

/**
 * craft_damage_type_to_string:
 * @type: a damage type
 *
 * Returns: (transfer none): its name in data files
 */
const gchar *
craft_damage_type_to_string(
	CraftDamageType type
){
	return ((guint)type < CRAFT_DAMAGE_N_TYPES) ? type_names[type] : "blunt";
}

/**
 * craft_damage_type_from_string:
 * @name: (nullable): a damage type's name
 *
 * Returns: the type (blunt for anything else)
 */
CraftDamageType
craft_damage_type_from_string(
	const gchar *name
){
	guint i;

	for (i = 0; name != NULL && i < CRAFT_DAMAGE_N_TYPES; i++)
		if (g_strcmp0(name, type_names[i]) == 0)
			return (CraftDamageType)i;
	return CRAFT_DAMAGE_BLUNT;
}

/**
 * craft_damage_after_armour:
 * @damage: a hit
 * @armour: the target's armour points against its type
 *
 * Returns: the hit points that get through: armour less the hit's
 *   penetration (armour halved first by a crushing hit) takes a share of
 *   A / 25, at most 80 %
 */
gdouble
craft_damage_after_armour(
	const CraftDamage *damage,
	gdouble            armour
){
	gdouble a;

	g_return_val_if_fail(damage != NULL, 0.0);
	if (!isfinite(damage->amount) || damage->amount <= 0.0)
		return 0.0;
	a = isfinite(armour) ? MAX(armour, 0.0) : 0.0;
	if (damage->crush)
		a *= 0.5;
	a = MAX(0.0, a - (isfinite(damage->penetration) ? damage->penetration : 0.0));
	return damage->amount * (1.0 - MIN(0.8, a / 25.0));
}

/* ── the table ───────────────────────────────────────────────────────── */

typedef struct
{
	gchar              *name;
	CraftDamageType     type;
	guint               cooldown;
	gdouble             reach;
	CraftWeaponAbility  ability;
} WeaponClass;

struct _CraftCombatTable
{
	GObject     parent_instance;

	GHashTable *classes;   /* name → WeaponClass (owned) */
	GHashTable *weapons;   /* item → CraftWeaponSpec (owned) */
	GHashTable *armour;    /* item → CraftArmourSpec (owned) */
	GHashTable *guns;      /* item → CraftGunSpec (owned) */
	GHashTable *ammo;      /* item → CraftAmmoSpec (owned) */
	GHashTable *mobs;      /* kind → CraftMobArmour (owned) */
	GStringChunk *strings; /* calibres, class names, mob kinds */
};

G_DEFINE_FINAL_TYPE(CraftCombatTable, craft_combat_table, G_TYPE_OBJECT)

static void
weapon_class_free(
	gpointer data
){
	WeaponClass *c = data;

	g_free(c->name);
	g_free(c);
}

static void
craft_combat_table_finalize(
	GObject *object
){
	CraftCombatTable *self = CRAFT_COMBAT_TABLE(object);

	g_hash_table_unref(self->classes);
	g_hash_table_unref(self->weapons);
	g_hash_table_unref(self->armour);
	g_hash_table_unref(self->guns);
	g_hash_table_unref(self->ammo);
	g_hash_table_unref(self->mobs);
	g_string_chunk_free(self->strings);
	G_OBJECT_CLASS(craft_combat_table_parent_class)->finalize(object);
}

static void
craft_combat_table_class_init(
	CraftCombatTableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_combat_table_finalize;
}

static void
craft_combat_table_init(
	CraftCombatTable *self
){
	self->classes = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, weapon_class_free);
	self->weapons = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	self->armour = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	self->guns = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	self->ammo = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	self->mobs = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, g_free);
	self->strings = g_string_chunk_new(256);
}

/* a scalar member's text, or %NULL */
static const gchar *
scalar(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = yaml_mapping_get_member(m, key);

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(n) : NULL;
}

/* a number member, clamped; @fallback when missing or not a number */
static gdouble
num(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback,
	gdouble      lo,
	gdouble      hi
){
	const gchar *t = scalar(m, key);
	gchar *end = NULL;
	gdouble v;

	if (t == NULL)
		return fallback;
	v = g_ascii_strtod(t, &end);
	if (end == t || !isfinite(v))
		return fallback;
	return CLAMP(v, lo, hi);
}

/* the item a member names; 0 and an error when it is not one */
static guint16
item_of(
	YamlMapping        *m,
	const gchar        *key,
	CraftItemRegistry  *items,
	const gchar        *path,
	GError            **error
){
	const gchar *name = scalar(m, key);
	guint16 id = (name != NULL) ? craft_item_registry_lookup(items, name) : CRAFT_ITEM_NONE;

	if (id == CRAFT_ITEM_NONE && error != NULL && *error == NULL)
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: no item called \"%s\"", path, name != NULL ? name : "");
	return id;
}

/* the six damage-type members of an entry */
static void
protections(
	YamlMapping *m,
	gdouble     *out
){
	guint i;

	for (i = 0; i < CRAFT_DAMAGE_N_TYPES; i++)
		out[i] = num(m, type_names[i], 0.0, 0.0, 100.0);
}

static YamlSequence *
section(
	YamlNode    *root,
	const gchar *key
){
	return (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
	       ? yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), key) : NULL;
}

static YamlMapping *
element(
	YamlSequence *list,
	guint         i
){
	YamlNode *n = yaml_sequence_get_element(list, i);

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
}

static CraftWeaponAbility
ability_from_string(
	const gchar *name
){
	if (g_strcmp0(name, "sweep") == 0)
		return CRAFT_ABILITY_SWEEP;
	if (g_strcmp0(name, "shield-break") == 0)
		return CRAFT_ABILITY_SHIELD_BREAK;
	if (g_strcmp0(name, "reach") == 0)
		return CRAFT_ABILITY_REACH;
	if (g_strcmp0(name, "crush") == 0)
		return CRAFT_ABILITY_CRUSH;
	if (g_strcmp0(name, "bleed") == 0)
		return CRAFT_ABILITY_BLEED;
	return CRAFT_ABILITY_NONE;
}

static CraftAmmoEffect
effect_from_string(
	const gchar *name
){
	if (g_strcmp0(name, "fire") == 0)
		return CRAFT_AMMO_FIRE;
	if (g_strcmp0(name, "explode") == 0)
		return CRAFT_AMMO_EXPLODE;
	if (g_strcmp0(name, "tracer") == 0)
		return CRAFT_AMMO_TRACER;
	if (g_strcmp0(name, "nonlethal") == 0)
		return CRAFT_AMMO_NONLETHAL;
	return CRAFT_AMMO_PLAIN;
}

static CraftArmourSlot
slot_from_string(
	const gchar *name
){
	if (g_strcmp0(name, "head") == 0)
		return CRAFT_ARMOUR_HEAD;
	if (g_strcmp0(name, "chest") == 0)
		return CRAFT_ARMOUR_CHEST;
	if (g_strcmp0(name, "legs") == 0)
		return CRAFT_ARMOUR_LEGS;
	if (g_strcmp0(name, "feet") == 0)
		return CRAFT_ARMOUR_FEET;
	if (g_strcmp0(name, "ears") == 0)
		return CRAFT_ARMOUR_EARS;
	if (g_strcmp0(name, "face") == 0)
		return CRAFT_ARMOUR_FACE;
	if (g_strcmp0(name, "back") == 0)
		return CRAFT_ARMOUR_BACK;
	return CRAFT_ARMOUR_OFFHAND;
}

/**
 * craft_combat_table_load:
 * @data_dir: (nullable) (type filename): the data directory, or %NULL
 * @items: the item registry the names are looked up in
 * @error: return location for a #GError
 *
 * Reads data/combat.yaml (see the top of the file).  A missing file is
 * an empty table (nothing has armour, every weapon is a plain one).
 *
 * Returns: (transfer full) (nullable): the table
 */
CraftCombatTable *
craft_combat_table_load(
	const gchar        *data_dir,
	CraftItemRegistry  *items,
	GError            **error
){
	g_autofree gchar *path = g_build_filename(data_dir != NULL ? data_dir : craft_get_data_dir(), "combat.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(CraftCombatTable) self = g_object_new(CRAFT_TYPE_COMBAT_TABLE, NULL);
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlNode *classes;
	YamlSequence *list;
	guint i;

	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(items), NULL);
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return g_steal_pointer(&self);
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);

	/* 1. melee classes */
	classes = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
	          ? yaml_mapping_get_member(yaml_node_get_mapping(root), "classes") : NULL;
	if (classes != NULL && yaml_node_get_node_type(classes) == YAML_NODE_MAPPING)
	{
		YamlMapping *cm = yaml_node_get_mapping(classes);
		g_autoptr(GList) keys = yaml_mapping_get_members(cm);
		GList *k;

		for (k = keys; k != NULL; k = k->next)
		{
			YamlNode *n = yaml_mapping_get_member(cm, k->data);
			YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
			WeaponClass *c;

			if (m == NULL)
				continue;
			c = g_new0(WeaponClass, 1);
			c->name = g_strdup(k->data);
			c->type = craft_damage_type_from_string(scalar(m, "type"));
			c->cooldown = (guint)num(m, "cooldown", 12, 1, 200);
			c->reach = num(m, "reach", 4.5, 1.0, 8.0);
			c->ability = ability_from_string(scalar(m, "ability"));
			g_hash_table_replace(self->classes, c->name, c);
		}
	}

	/* 2. which weapon is which class */
	list = section(root, "weapons");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = element(list, i);
		WeaponClass *c;
		CraftWeaponSpec *w;

		if (m == NULL)
			continue;
		c = g_hash_table_lookup(self->classes, scalar(m, "class") != NULL ? scalar(m, "class") : "");
		w = g_new0(CraftWeaponSpec, 1);
		w->item = item_of(m, "item", items, path, error);
		if (w->item == CRAFT_ITEM_NONE || c == NULL)
		{
			if (c == NULL && error != NULL && *error == NULL)
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: weapon %u has no known class", path, i);
			g_free(w);
			return NULL;
		}
		w->class_name = c->name;
		w->type = c->type;
		w->cooldown = c->cooldown;
		w->reach = c->reach;
		w->ability = c->ability;
		g_hash_table_replace(self->weapons, GUINT_TO_POINTER(w->item), w);
	}

	/* 3. armour and shields */
	list = section(root, "armour");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = element(list, i);
		CraftArmourSpec *a;

		if (m == NULL)
			continue;
		a = g_new0(CraftArmourSpec, 1);
		a->item = item_of(m, "item", items, path, error);
		if (a->item == CRAFT_ITEM_NONE)
		{
			g_free(a);
			return NULL;
		}
		a->slot = slot_from_string(scalar(m, "slot"));
		protections(m, a->protect);
		a->block = num(m, "block", 0.0, 0.0, 1.0);
		g_hash_table_replace(self->armour, GUINT_TO_POINTER(a->item), a);
	}

	/* 4. guns and bows */
	list = section(root, "guns");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = element(list, i);
		CraftGunSpec *g;
		const gchar *zoom;

		if (m == NULL)
			continue;
		g = g_new0(CraftGunSpec, 1);
		g->item = item_of(m, "item", items, path, error);
		if (g->item == CRAFT_ITEM_NONE || scalar(m, "calibre") == NULL)
		{
			if (error != NULL && *error == NULL)
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: gun %u has no calibre", path, i);
			g_free(g);
			return NULL;
		}
		g->calibre = g_string_chunk_insert_const(self->strings, scalar(m, "calibre"));
		g->magazine = (guint)num(m, "magazine", 1, 0, 200);
		g->fire_ticks = (guint)num(m, "fire-ticks", 10, 1, 1000);
		g->reload_ticks = (guint)num(m, "reload-ticks", 40, 1, 2000);
		g->draw_ticks = (guint)num(m, "draw-ticks", 0, 0, 200);
		g->spread = num(m, "spread", 1.0, 0.0, 45.0);
		g->recoil = num(m, "recoil", 2.0, 0.0, 45.0);
		g->noise = num(m, "noise", 32.0, 0.0, 256.0);
		g->automatic = g_strcmp0(scalar(m, "automatic"), "true") == 0;
		zoom = scalar(m, "zoom");
		g->zoom = (zoom != NULL) ? num(m, "zoom", 0.0, 0.0, 16.0) : 0.0;
		g->damage_scale = num(m, "damage-scale", 1.0, 0.1, 5.0);
		g_hash_table_replace(self->guns, GUINT_TO_POINTER(g->item), g);
	}

	/* 5. ammunition */
	list = section(root, "ammo");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = element(list, i);
		CraftAmmoSpec *a;

		if (m == NULL)
			continue;
		a = g_new0(CraftAmmoSpec, 1);
		a->item = item_of(m, "item", items, path, error);
		if (a->item == CRAFT_ITEM_NONE || scalar(m, "calibre") == NULL)
		{
			if (error != NULL && *error == NULL)
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: round %u has no calibre", path, i);
			g_free(a);
			return NULL;
		}
		a->calibre = g_string_chunk_insert_const(self->strings, scalar(m, "calibre"));
		a->damage = num(m, "damage", 4.0, 0.0, 200.0);
		a->penetration = num(m, "penetration", 0.0, 0.0, 100.0);
		a->type = craft_damage_type_from_string(scalar(m, "type") != NULL ? scalar(m, "type") : "ballistic");
		a->velocity = num(m, "velocity", 120.0, 5.0, 1000.0);
		a->pellets = (guint)num(m, "pellets", 1, 1, 32);
		a->spread = num(m, "spread", 0.0, 0.0, 45.0);
		a->fouling = (guint)num(m, "fouling", 1, 0, 255);
		a->effect = effect_from_string(scalar(m, "effect"));
		a->radius = num(m, "radius", 0.0, 0.0, 6.0);
		a->casing = (scalar(m, "casing") != NULL) ? item_of(m, "casing", items, path, error) : CRAFT_ITEM_NONE;
		if (scalar(m, "casing") != NULL && a->casing == CRAFT_ITEM_NONE)
		{
			g_free(a);
			return NULL;
		}
		g_hash_table_replace(self->ammo, GUINT_TO_POINTER(a->item), a);
	}

	/* 6. monsters' hides */
	list = section(root, "mobs");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = element(list, i);
		CraftMobArmour *a;

		if (m == NULL || scalar(m, "kind") == NULL)
			continue;
		a = g_new0(CraftMobArmour, 1);
		a->kind = g_string_chunk_insert_const(self->strings, scalar(m, "kind"));
		protections(m, a->protect);
		g_hash_table_replace(self->mobs, (gpointer)a->kind, a);
	}
	return g_steal_pointer(&self);
}

/**
 * craft_combat_table_weapon:
 * @self: a table
 * @item: an item id
 *
 * Returns: (transfer none) (nullable): the item as a melee weapon
 */
const CraftWeaponSpec *
craft_combat_table_weapon(
	CraftCombatTable *self,
	guint16           item
){
	g_return_val_if_fail(CRAFT_IS_COMBAT_TABLE(self), NULL);
	return g_hash_table_lookup(self->weapons, GUINT_TO_POINTER(item));
}

/**
 * craft_combat_table_armour:
 * @self: a table
 * @item: an item id
 *
 * Returns: (transfer none) (nullable): the item as armour (or a shield)
 */
const CraftArmourSpec *
craft_combat_table_armour(
	CraftCombatTable *self,
	guint16           item
){
	g_return_val_if_fail(CRAFT_IS_COMBAT_TABLE(self), NULL);
	return g_hash_table_lookup(self->armour, GUINT_TO_POINTER(item));
}

/**
 * craft_combat_table_gun:
 * @self: a table
 * @item: an item id
 *
 * Returns: (transfer none) (nullable): the item as a gun or bow
 */
const CraftGunSpec *
craft_combat_table_gun(
	CraftCombatTable *self,
	guint16           item
){
	g_return_val_if_fail(CRAFT_IS_COMBAT_TABLE(self), NULL);
	return g_hash_table_lookup(self->guns, GUINT_TO_POINTER(item));
}

/**
 * craft_combat_table_ammo:
 * @self: a table
 * @item: an item id
 *
 * Returns: (transfer none) (nullable): the item as a round
 */
const CraftAmmoSpec *
craft_combat_table_ammo(
	CraftCombatTable *self,
	guint16           item
){
	g_return_val_if_fail(CRAFT_IS_COMBAT_TABLE(self), NULL);
	return g_hash_table_lookup(self->ammo, GUINT_TO_POINTER(item));
}

/**
 * craft_combat_table_mob:
 * @self: a table
 * @kind: a mob's kind
 *
 * Returns: (transfer none) (nullable): its hide
 */
const CraftMobArmour *
craft_combat_table_mob(
	CraftCombatTable *self,
	const gchar      *kind
){
	g_return_val_if_fail(CRAFT_IS_COMBAT_TABLE(self), NULL);
	return (kind != NULL) ? g_hash_table_lookup(self->mobs, kind) : NULL;
}

/* every value of @table, in item order */
static GPtrArray *
values_by_item(
	GHashTable *table
){
	GPtrArray *out = g_ptr_array_new();
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, table);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		g_ptr_array_add(out, v);
	return out;
}

/**
 * craft_combat_table_list_ammo:
 * @self: a table
 *
 * Returns: (transfer container) (element-type CraftAmmoSpec): every round
 */
GPtrArray *
craft_combat_table_list_ammo(
	CraftCombatTable *self
){
	g_return_val_if_fail(CRAFT_IS_COMBAT_TABLE(self), NULL);
	return values_by_item(self->ammo);
}

/**
 * craft_combat_table_list_guns:
 * @self: a table
 *
 * Returns: (transfer container) (element-type CraftGunSpec): every gun
 */
GPtrArray *
craft_combat_table_list_guns(
	CraftCombatTable *self
){
	g_return_val_if_fail(CRAFT_IS_COMBAT_TABLE(self), NULL);
	return values_by_item(self->guns);
}

static CraftCombatTable *default_table = NULL;

/**
 * craft_combat_table_set_default:
 * @table: (nullable) (transfer none): the table block entities made from now use
 *
 * The server sets this once it has loaded data/combat.yaml: sentry turrets
 * are made by block name from any region thread and only read it.
 */
void
craft_combat_table_set_default(
	CraftCombatTable *table
){
	if (table != NULL)
		g_object_ref(table);
	g_clear_object(&default_table);
	default_table = table;
}

/**
 * craft_combat_table_get_default:
 *
 * Returns: (transfer none) (nullable): the server's combat table
 */
CraftCombatTable *
craft_combat_table_get_default(void)
{
	return default_table;
}
