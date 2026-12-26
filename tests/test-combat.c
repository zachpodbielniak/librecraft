/* test-combat.c - the combat and workshop tables (0.41)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Hermetic: loads the game's own data/combat.yaml and data/processing.yaml
 * against its items and checks the rules they must keep: armour maths,
 * every firearm round made by some machine, the rare rounds really needing
 * the rare parts, and a gun's stack data packing.
 */

#include "librecraft.h"

typedef struct
{
	LrgVoxelBlockRegistry *blocks;
	CraftItemRegistry     *items;
	CraftCombatTable      *combat;
	CraftProcessingTable  *processing;
} Fixture;

static void
fixture_setup(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

	(void)data;
	f->blocks = craft_blocks_load(NULL, &error);
	g_assert_no_error(error);
	f->items = craft_item_registry_load(f->blocks, NULL, &error);
	g_assert_no_error(error);
	f->combat = craft_combat_table_load(NULL, f->items, &error);
	g_assert_no_error(error);
	f->processing = craft_processing_table_load(NULL, f->items, &error);
	g_assert_no_error(error);
}

static void
fixture_teardown(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	g_object_unref(f->processing);
	g_object_unref(f->combat);
	g_object_unref(f->items);
	g_object_unref(f->blocks);
}

#define ID(name) craft_item_registry_lookup(f->items, (name))

/* armour takes points / 25 of a hit, at most 80 %; penetration and crush reduce it */
static void
test_armour_maths(void)
{
	CraftDamage d = { 10.0, CRAFT_DAMAGE_BALLISTIC, 0.0, 0, FALSE, FALSE, 0.0, 0.0, TRUE };

	g_assert_cmpfloat_with_epsilon(craft_damage_after_armour(&d, 0.0), 10.0, 1e-9);
	g_assert_cmpfloat_with_epsilon(craft_damage_after_armour(&d, 12.5), 5.0, 1e-9);
	g_assert_cmpfloat_with_epsilon(craft_damage_after_armour(&d, 100.0), 2.0, 1e-9);
	/* AP through a scrap golem's 16 ballistic: 18 penetration, all of it */
	d.penetration = 18.0;
	g_assert_cmpfloat_with_epsilon(craft_damage_after_armour(&d, 16.0), 10.0, 1e-9);
	/* a hammer's crush halves armour first */
	d.penetration = 0.0;
	d.crush = TRUE;
	g_assert_cmpfloat_with_epsilon(craft_damage_after_armour(&d, 12.5), 7.5, 1e-9);
	/* nonsense never heals */
	d.amount = -5.0;
	g_assert_cmpfloat_with_epsilon(craft_damage_after_armour(&d, 0.0), 0.0, 1e-9);
	g_assert_cmpint(craft_damage_type_from_string("ballistic"), ==, CRAFT_DAMAGE_BALLISTIC);
	g_assert_cmpint(craft_damage_type_from_string("nonsense"), ==, CRAFT_DAMAGE_BLUNT);
}

/* the tables know their items: classes, slots, calibres */
static void
test_tables(
	Fixture       *f,
	gconstpointer  data
){
	const CraftWeaponSpec *w;
	const CraftArmourSpec *a;
	const CraftGunSpec *g;
	const CraftAmmoSpec *am;

	(void)data;
	w = craft_combat_table_weapon(f->combat, ID("steel_war_hammer"));
	g_assert_nonnull(w);
	g_assert_cmpint(w->ability, ==, CRAFT_ABILITY_CRUSH);
	g_assert_cmpint(w->type, ==, CRAFT_DAMAGE_BLUNT);
	w = craft_combat_table_weapon(f->combat, ID("iron_spear"));
	g_assert_cmpfloat(w->reach, >, 5.0);
	a = craft_combat_table_armour(f->combat, ID("plate_carrier"));
	g_assert_nonnull(a);
	g_assert_cmpint(a->slot, ==, CRAFT_ARMOUR_CHEST);
	g_assert_cmpfloat(a->protect[CRAFT_DAMAGE_BALLISTIC], >=, 20.0);
	a = craft_combat_table_armour(f->combat, ID("iron_shield"));
	g_assert_cmpint(a->slot, ==, CRAFT_ARMOUR_OFFHAND);
	g_assert_cmpfloat(a->block, >, 0.5);
	g = craft_combat_table_gun(f->combat, ID("bolt_rifle"));
	g_assert_cmpstr(g->calibre, ==, "30");
	g_assert_cmpfloat(g->zoom, >, 1.0);
	g = craft_combat_table_gun(f->combat, ID("smg"));
	g_assert_true(g->automatic);
	am = craft_combat_table_ammo(f->combat, ID("shell_12g_buckshot"));
	g_assert_cmpuint(am->pellets, ==, 8);
	g_assert_cmpuint(am->casing, ==, ID("shotgun_hull"));
	am = craft_combat_table_ammo(f->combat, ID("round_50_hei"));
	g_assert_cmpint(am->effect, ==, CRAFT_AMMO_EXPLODE);
	g_assert_cmpfloat(am->radius, >, 1.0);
	g_assert_nonnull(craft_combat_table_mob(f->combat, "scrap_golem"));
	g_assert_null(craft_combat_table_weapon(f->combat, ID("stick")));
}

/* every gun's calibre has rounds, and every firearm round comes out of a machine */
static void
test_every_round_is_made(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GPtrArray) ammo = craft_combat_table_list_ammo(f->combat);
	g_autoptr(GPtrArray) guns = craft_combat_table_list_guns(f->combat);
	guint i;
	guint j;

	(void)data;
	for (i = 0; i < guns->len; i++)
	{
		const CraftGunSpec *g = g_ptr_array_index(guns, i);
		gboolean any = FALSE;

		for (j = 0; j < ammo->len; j++)
			any = any || g_strcmp0(((const CraftAmmoSpec *)g_ptr_array_index(ammo, j))->calibre, g->calibre) == 0;
		g_assert_true(any);
	}
	for (i = 0; i < ammo->len; i++)
	{
		const CraftAmmoSpec *a = g_ptr_array_index(ammo, i);
		g_autoptr(GPtrArray) makers = NULL;
		const CraftItemDef *def = craft_item_registry_get(f->items, a->item);

		/* arrows, bolts and paper cartridges are crafted by hand */
		if (g_strcmp0(a->calibre, "arrow") == 0 || g_strcmp0(a->calibre, "bolt") == 0 || g_strcmp0(a->calibre, "musket") == 0)
			continue;
		makers = craft_processing_table_recipes_for(f->processing, a->item);
		if (makers->len == 0)
			g_test_message("no machine makes %s", def->name);
		g_assert_cmpuint(makers->len, >, 0);
		g_assert_cmpstr(g_ptr_array_index(makers, 0), ==, "reloading_press");
	}
	/* the rare parts: AP cores and carbide come only from the arc furnace,
	 * tungsten only from crushing Deep basalt, RDX only from the reactor */
	{
		g_autoptr(GPtrArray) core = craft_processing_table_recipes_for(f->processing, ID("ap_core"));
		g_autoptr(GPtrArray) carbide = craft_processing_table_recipes_for(f->processing, ID("tungsten_carbide"));
		g_autoptr(GPtrArray) tungsten = craft_processing_table_recipes_for(f->processing, ID("tungsten_concentrate"));
		g_autoptr(GPtrArray) rdx = craft_processing_table_recipes_for(f->processing, ID("rdx"));

		g_assert_cmpuint(core->len, ==, 1);
		g_assert_cmpstr(g_ptr_array_index(core, 0), ==, "arc_furnace");
		g_assert_cmpstr(g_ptr_array_index(carbide, 0), ==, "arc_furnace");
		g_assert_cmpstr(g_ptr_array_index(tungsten, 0), ==, "ore_crusher");
		g_assert_cmpstr(g_ptr_array_index(rdx, 0), ==, "chem_reactor");
	}
}

/* a gun's loaded round, count and fouling share its stack's data */
static void
test_gun_data(void)
{
	guint32 d = craft_gun_data_make(1234, 30, 200);

	g_assert_cmpuint(craft_gun_data_round(d), ==, 1234);
	g_assert_cmpuint(craft_gun_data_count(d), ==, 30);
	g_assert_cmpuint(craft_gun_data_fouling(d), ==, 200);
	g_assert_cmpuint(craft_gun_data_count(craft_gun_data_make(7, 0, 0)), ==, 0);
}

/* what is listed as a weapon hits harder than a fist (0.97: the bat, the
 * crowbar, the fire axe, the machete and the pocket knife did not) */
static void
test_weapons_hurt(
	Fixture       *f,
	gconstpointer  data
){
	guint weapons = 0;
	guint bad = 0;
	guint i;

	(void)data;
	for (i = 1; i < craft_item_registry_get_count(f->items); i++)
	{
		const CraftItemDef *def = craft_item_registry_get(f->items, (guint16)i);

		if (def == NULL)
			continue;
		if (craft_combat_table_weapon(f->combat, (guint16)i) != NULL)
		{
			weapons++;
			if (def->damage < 2.0 && bad++ < 20)
				g_printerr("%s hits like a fist\n", def->name);
		}
	}
	g_assert_cmpuint(weapons, >, 40);
	g_assert_cmpuint(bad, ==, 0);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/combat/armour-maths", test_armour_maths);
	g_test_add("/combat/tables", Fixture, NULL, fixture_setup, test_tables, fixture_teardown);
	g_test_add("/combat/weapons-hurt", Fixture, NULL, fixture_setup, test_weapons_hurt, fixture_teardown);
	g_test_add("/combat/every-round-is-made", Fixture, NULL, fixture_setup, test_every_round_is_made, fixture_teardown);
	g_test_add_func("/combat/gun-data", test_gun_data);
	return g_test_run();
}
