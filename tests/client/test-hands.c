/* test-hands.c - which hand the use key belongs to, and what shines in one
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>
#include <librecraft-client.h>
#include "client/craft-client-private.h"

#include <math.h>

/* puts @item (or nothing) into the client's hand or off hand */
static void
take(
	CraftClient *self,
	gboolean     offhand,
	const gchar *item
){
	CraftItemStack *st = offhand ? &self->armour[CRAFT_ARMOUR_OFFHAND] : &self->inv[self->selected];

	craft_item_stack_clear(st);
	if (item == NULL)
		return;
	st->item = craft_item_registry_lookup(self->items, item);
	st->count = 1;
	g_assert_cmpuint(st->item, !=, CRAFT_ITEM_NONE);
}

static void
test_whose_turn(void)
{
	static const struct { const gchar *hand; const gchar *off; gboolean offs; } turns[] = {
		{ NULL, NULL, FALSE },
		{ NULL, "torch", TRUE },
		{ "iron_pickaxe", "torch", TRUE },
		{ "iron_spear", "torch", TRUE },       /* a melee weapon has no use for the key */
		{ "flashlight", "torch", TRUE },
		{ "stone", "torch", FALSE },           /* the hand's own block first */
		{ "bread", "torch", FALSE },
		{ "bucket", "torch", FALSE },          /* it may have a use the server knows */
		{ "iron_pickaxe", "bread", TRUE },
		{ "iron_pickaxe", "bandage", TRUE },
		{ "iron_pickaxe", "iron_shield", FALSE },
		{ "iron_pickaxe", "flashlight", FALSE },
		{ "iron_pickaxe", "iron_sword", FALSE },
		{ NULL, "revolver", FALSE }
	};
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(CraftClient) client = craft_client_new(config);
	g_autoptr(GError) error = NULL;
	guint i;

	if (client->registry == NULL)
		client->registry = craft_blocks_load(NULL, &error);
	g_assert_no_error(error);
	if (client->items == NULL)
		client->items = craft_item_registry_load(client->registry, NULL, &error);
	g_assert_no_error(error);
	if (client->combat == NULL)
		client->combat = craft_combat_table_load(NULL, client->items, &error);
	g_assert_no_error(error);
	for (i = 0; i < G_N_ELEMENTS(turns); i++)
	{
		take(client, FALSE, turns[i].hand);
		take(client, TRUE, turns[i].off);
		g_test_message("%s and %s", turns[i].hand != NULL ? turns[i].hand : "nothing", turns[i].off != NULL ? turns[i].off : "nothing");
		g_assert_true(craft_client_offhand_acts(client) == turns[i].offs);
	}
}

static void
test_light(void)
{
	CraftItemDef def = { 0 };
	guint glow = 9;
	guint beam = 9;

	g_assert_false(craft_client_hands_light(NULL, &glow, &beam));
	g_assert_cmpuint(glow, ==, 0);
	g_assert_cmpuint(beam, ==, 0);
	g_assert_false(craft_client_hands_light(&def, &glow, &beam));
	def.glow = 14;
	g_assert_true(craft_client_hands_light(&def, &glow, &beam));
	g_assert_cmpuint(glow, ==, 14);
	/* what has a beam shines that way only */
	def.beam = 18;
	g_assert_true(craft_client_hands_light(&def, &glow, &beam));
	g_assert_cmpuint(glow, ==, 0);
	g_assert_cmpuint(beam, ==, 18);
}

/* the key and the button are free for it */
static void
test_keys(void)
{
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autofree gchar *key = craft_config_get_string(config, "client.controls.keys.swap_hands");
	g_autofree gchar *button = craft_config_get_string(config, "client.controls.pad.swap_hands");
	guint k;

	g_assert_cmpstr(key, ==, "F");
	for (k = 0; k < CRAFT_N_KEYS; k++)
	{
		g_autofree gchar *other = craft_config_get_string(config, craft_client_key_option((CraftKey)k));

		if (k == CRAFT_KEY_SWAP_HANDS)
			continue;
		g_assert_cmpstr(key, !=, other);
		if (craft_pad_option((CraftKey)k) != NULL)
		{
			g_autofree gchar *its = craft_config_get_string(config, craft_pad_option((CraftKey)k));

			g_assert_cmpstr(button, !=, its);
		}
	}
}

/* (0.121) driving: the two new keys are nobody else's, and on a controller only
 * actions of somebody on foot share their buttons */
static void
test_driving_keys(void)
{
	static const CraftKey mine[] = { CRAFT_KEY_DRIVE_VIEW, CRAFT_KEY_GO_INSIDE };
	static const CraftKey cab[] = { CRAFT_KEY_JUMP, CRAFT_KEY_SNEAK, CRAFT_KEY_TRAIN_REVERSE, CRAFT_KEY_HORN, CRAFT_KEY_CHAT, CRAFT_KEY_INVENTORY };
	g_autoptr(CraftConfig) config = craft_config_new();
	guint i;
	guint k;

	for (i = 0; i < G_N_ELEMENTS(mine); i++)
	{
		g_autofree gchar *key = craft_config_get_string(config, craft_client_key_option(mine[i]));
		g_autofree gchar *button = craft_config_get_string(config, craft_pad_option(mine[i]));

		g_assert_cmpint(craft_client_key_code(key), >, 0);
		g_assert_cmpstr(button, !=, "");
		for (k = 0; k < CRAFT_N_KEYS; k++)
		{
			g_autofree gchar *other = craft_config_get_string(config, craft_client_key_option((CraftKey)k));

			if (k != (guint)mine[i])
				g_assert_cmpstr(key, !=, other);
		}
		for (k = 0; k < G_N_ELEMENTS(cab); k++)
		{
			g_autofree gchar *its = craft_config_get_string(config, craft_pad_option(cab[k]));

			g_assert_cmpstr(button, !=, its);
		}
	}
	{
		g_autofree gchar *train = craft_config_get_string(config, "client.controls.train_view");
		g_autofree gchar *vehicle = craft_config_get_string(config, "client.controls.vehicle_view");

		g_assert_cmpstr(train, ==, "outside");
		g_assert_cmpstr(vehicle, ==, "inside");
	}
}

/* whatever can be used or hit has a size to aim at: people, robots and then bodies were forgotten once (0.96) */
static void
test_aimed(void)
{
	static const gchar *const kinds[] = {
		"body", "human", "robot", "trader_fuel", "trader_merchant", "trader_deep", "cow", "pig", "chicken", "sheep", "zombie",
		"zombie_runner", "zombie_brute", "zombie_screamer", "zombie_crawler", "spider", "scrap_golem", "sentinel", "ash_wraith",
		"magma_brute", "cinder_crawler", "cinder_colossus", "tnt"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
	{
		gdouble half = 0.0;
		gdouble height = 0.0;

		craft_client_creature_size(kinds[i], &half, &height);
		g_test_message("%s", kinds[i]);
		g_assert_cmpfloat(half, >, 0.0);
		g_assert_cmpfloat(height, >, 0.0);
	}
}

/* a jump clears a block however slow the picture (0.97): the client's
 * gravity and jump, stepped as it steps them */
static void
test_jump_height(
	void
){
	static const gdouble rates[] = { 10.0, 12.0, 15.0, 24.0, 30.0, 60.0, 144.0, 500.0 };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rates); i++)
	{
		gdouble dt = 1.0 / rates[i];
		guint n = craft_client_move_steps(dt);
		gdouble v = 9.0;
		gdouble y = 0.0;
		gdouble top = 0.0;

		g_assert_cmpuint(n, >=, 1);
		g_assert_cmpfloat(dt / n, <=, 1.0 / 60.0 + 1e-6);
		while (v > -9.0)
		{
			v -= 32.0 * dt / n;
			y += v * dt / n;
			top = MAX(top, y);
		}
		g_test_message("%.0f a second: %u steps, %.2f high", rates[i], n, top);
		g_assert_cmpfloat(top, >, 1.12);
		g_assert_cmpfloat(top, <, 1.3);
	}
	g_assert_cmpuint(craft_client_move_steps(0.0), ==, 1);
	g_assert_cmpuint(craft_client_move_steps(5.0), ==, 12);
}

/* a block set on a cable in a trench goes over it, although one looks at the
 * cable's side and there is rock beside it (0.97) */
static void
test_place_in_trench(
	void
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, &error);
	g_autoptr(LrgVoxelWorld) world = lrg_voxel_world_new();
	guint16 stone = lrg_voxel_block_registry_lookup(reg, "stone");
	guint16 cable = lrg_voxel_block_registry_lookup(reg, "cable");
	gdouble eye[3] = { 8.5, 6.62, 9.6 };
	gdouble to[3] = { 8.5, 4.7, 8.6 };
	gdouble dir[3];
	gdouble n = 0.0;
	LrgVoxelRayHit hit;
	gint cell[3];
	gint x;
	gint z;
	guint k;

	g_assert_no_error(error);
	lrg_voxel_world_set_registry(world, reg);
	lrg_voxel_world_ensure_chunk(world, 0, 0, 0);
	/* ground, its top at 5, a trench along x at z 8 with a cable in it */
	for (x = 2; x < 15; x++)
		for (z = 2; z < 15; z++)
		{
			lrg_voxel_world_set_voxel(world, x, 3, z, stone);
			lrg_voxel_world_set_voxel(world, x, 4, z, z == 8 ? cable : stone);
		}
	/* down over the edge, until it is the cable's side one sees */
	for (hit.id = 0, hit.prev_y = 5; to[1] > 4.0 && (hit.id != cable || hit.prev_y != 4); to[1] -= 0.02)
	{
		for (k = 0, n = 0.0; k < 3; k++)
		{
			dir[k] = to[k] - eye[k];
			n += dir[k] * dir[k];
		}
		for (k = 0; k < 3; k++)
			dir[k] /= sqrt(n);
		g_assert_true(lrg_voxel_world_raycast(world, LRG_VOXEL_RAY_ANY, eye[0], eye[1], eye[2], dir[0], dir[1], dir[2], 6.0, &hit));
	}
	g_assert_cmpuint(hit.id, ==, cable);
	g_assert_cmpint(hit.prev_y, ==, 4);
	g_test_message("the side at %d %d %d", hit.prev_x, hit.prev_y, hit.prev_z);
	craft_client_place_cell(world, reg, eye, dir, &hit, cell);
	g_assert_cmpint(cell[0], ==, 8);
	g_assert_cmpint(cell[1], ==, 5);
	g_assert_cmpint(cell[2], ==, 8);
	/* on level ground nothing is different */
	eye[2] = 13.3;
	dir[0] = 0.0;
	dir[1] = -1.0;
	dir[2] = 0.0;
	g_assert_true(lrg_voxel_world_raycast(world, LRG_VOXEL_RAY_ANY, eye[0], eye[1], eye[2], dir[0], dir[1], dir[2], 6.0, &hit));
	craft_client_place_cell(world, reg, eye, dir, &hit, cell);
	g_assert_cmpint(cell[1], ==, 5);
	g_assert_cmpint(cell[2], ==, 13);
}

/* (0.127) in a cab only the lights, the view and the way inside share buttons
 * with what one does on foot, and each of the six has its own */
static void
test_light_keys(void)
{
	static const CraftKey cab[] = {
		CRAFT_KEY_LIGHT_HEAD, CRAFT_KEY_LIGHT_CARS, CRAFT_KEY_LIGHT_LEFT, CRAFT_KEY_LIGHT_RIGHT, CRAFT_KEY_DRIVE_VIEW, CRAFT_KEY_GO_INSIDE,
		CRAFT_KEY_JUMP, CRAFT_KEY_SNEAK, CRAFT_KEY_TRAIN_REVERSE, CRAFT_KEY_HORN, CRAFT_KEY_INVENTORY
	};
	g_autoptr(CraftConfig) config = craft_config_new();
	guint i;
	guint k;

	for (i = 0; i < G_N_ELEMENTS(cab); i++)
	{
		g_autofree gchar *key = craft_config_get_string(config, craft_client_key_option(cab[i]));
		g_autofree gchar *button = craft_config_get_string(config, craft_pad_option(cab[i]));

		g_assert_cmpint(craft_client_key_code(key), >, 0);
		for (k = 0; k < i; k++)
		{
			g_autofree gchar *other_key = craft_config_get_string(config, craft_client_key_option(cab[k]));
			g_autofree gchar *other = craft_config_get_string(config, craft_pad_option(cab[k]));

			g_assert_cmpstr(key, !=, other_key);
			g_assert_cmpstr(button, !=, other);
		}
	}
}

/* (0.127) a hit bleeds, the dead are kept to be seen, and no server fills the
 * memory with either */
static void
test_gore(void)
{
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(CraftClient) client = craft_client_new(config);
	guint drops = 0;
	guint fallen = 0;
	guint i;

	for (i = 1; i <= 120; i++)
	{
		CraftClientEntity *e = g_new0(CraftClientEntity, 1);
		g_autoptr(GVariant) hit = NULL;

		e->id = i;
		e->kind = g_strdup("zombie");
		g_hash_table_replace(client->entities, GUINT_TO_POINTER(i), e);
		hit = g_variant_ref_sink(g_variant_new("(uddddddb)", i, 1.0, 2.0, 3.0, 4.0, 0.0, 1.0e300, i % 2 == 0));
		craft_client_gore_hit(client, hit);
		/* only one that died is taken over */
		g_assert_true(craft_client_gore_gone(client, e) == (i % 2 == 0));
		g_assert_true(g_hash_table_contains(client->entities, GUINT_TO_POINTER(i)) == (i % 2 != 0));
	}
	craft_client_gore_count(client, &drops, NULL, &fallen);
	g_assert_cmpuint(drops, >, 0);
	g_assert_cmpuint(drops, <=, 600);
	g_assert_cmpuint(fallen, ==, 48);
	/* places that are none, and creatures nobody knows */
	{
		g_autoptr(GVariant) nowhere = g_variant_ref_sink(g_variant_new("(uddddddb)", 1u, (gdouble)NAN, 2.0, 3.0, 0.0, 0.0, 5.0, TRUE));
		g_autoptr(GVariant) nobody = g_variant_ref_sink(g_variant_new("(uddddddb)", 99999u, 1.0, 2.0, 3.0, 0.0, 0.0, 5.0, TRUE));

		craft_client_gore_hit(client, nowhere);
		craft_client_gore_hit(client, nobody);
		g_assert_false(craft_client_gore_gone(client, g_hash_table_lookup(client->entities, GUINT_TO_POINTER(1u))));
	}
	craft_client_gore_reset(client);
	/* without blood they still fall */
	craft_config_set_boolean(config, "client.graphics.blood", FALSE, NULL);
	{
		g_autoptr(GVariant) hit = g_variant_ref_sink(g_variant_new("(uddddddb)", 1u, 1.0, 2.0, 3.0, 0.0, 0.0, 5.0, TRUE));

		craft_client_gore_hit(client, hit);
		g_assert_true(craft_client_gore_gone(client, g_hash_table_lookup(client->entities, GUINT_TO_POINTER(1u))));
	}
	craft_client_gore_count(client, &drops, NULL, &fallen);
	g_assert_cmpuint(drops, ==, 0);
	g_assert_cmpuint(fallen, ==, 1);
	craft_client_gore_reset(client);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/hands/driving-keys", test_driving_keys);
	g_test_add_func("/hands/jump-height", test_jump_height);
	g_test_add_func("/hands/place-in-trench", test_place_in_trench);
	g_test_add_func("/client/hands/whose-turn", test_whose_turn);
	g_test_add_func("/client/hands/light", test_light);
	g_test_add_func("/client/hands/keys", test_keys);
	g_test_add_func("/client/hands/aimed", test_aimed);
	g_test_add_func("/hands/light-keys", test_light_keys);
	g_test_add_func("/hands/gore", test_gore);
	return g_test_run();
}
