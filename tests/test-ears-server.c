/* test-ears-server.c - shots, blasts, walls and windows on a server (0.94)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * test-hearing.c has the numbers; here a player shoots in a field and in a
 * house, with and without something over the ears, and TNT goes off in the open
 * and behind a wall.
 */

#include "librecraft.h"
#include "server/craft-server-private.h"
#include "craft-test-bot.h"

#include <math.h>
#include <string.h>

typedef struct
{
	gchar                 *dir;
	CraftConfig           *config;
	CraftServer           *server;
	LrgVoxelBlockRegistry *blocks;
	CraftItemRegistry     *items;
	Bot                   *bot;
	gint                   x;
	gint                   z;
} World;

#define ITEM(name) craft_item_registry_lookup(w->items, (name))

static void
world_start(
	World *w
){
	g_autoptr(GError) error = NULL;

	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->inv_updates > 0);
}

static void
world_setup(
	World         *w,
	gconstpointer  data
){
	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", "flat", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.gameplay.spawn_protection", 0, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	if (g_strcmp0(data, "foul") == 0)
		craft_config_set_double(w->config, "server.combat.fouling", 10.0, NULL);
	else if (data != NULL)
		craft_config_set_double(w->config, "server.gameplay.tinnitus", 0.0, NULL);
	w->blocks = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->blocks, NULL, NULL);
	world_start(w);
	w->x = (gint)floor(w->bot->spawn[0]);
	w->z = (gint)floor(w->bot->spawn[2]);
	BOT_WAIT(w->bot, bot_block(w->bot, w->x, 64, w->z) > 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 0.0, 0.0, TRUE));
	bot_pump(w->bot, 150);
}

static void
world_stop(
	World *w
){
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
}

static void
world_teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	world_stop(w);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->blocks);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

static void
commandf(
	World       *w,
	const gchar *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
commandf(
	World       *w,
	const gchar *format,
	...
){
	g_autofree gchar *line = NULL;
	va_list args;

	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 120);
}

static gint
slot_with(
	Bot     *b,
	guint16  item
){
	gint i;

	for (i = 0; i < 36; i++)
		if (b->inv[i].item == item && b->inv[i].count > 0)
			return i;
	return -1;
}

/* the gun in hand, full */
static void
arm(
	World       *w,
	const gchar *gun,
	const gchar *round
){
	Bot *b = w->bot;
	gint slot;

	commandf(w, "/give Hero %s 1", gun);
	commandf(w, "/give Hero %s 40", round);
	BOT_WAIT(b, bot_count(b, ITEM(gun)) == 1 && bot_count(b, ITEM(round)) >= 40);
	slot = slot_with(b, ITEM(gun));
	g_assert_cmpint(slot, <, 9);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot));
	bot_pump(b, 60);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RELOAD, "()"));
	BOT_WAIT(b, craft_gun_data_count(b->inv[slot].data) > 0);
}

static void
shoot(
	World *w,
	guint  n,
	guint  every
){
	guint i;

	for (i = 0; i < n; i++)
	{
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SHOOT, "(ddd)", 0.0, 0.0, 1.0));
		bot_pump(w->bot, every);
	}
}

/* a house of 5 x 3 x 5 inside around the player */
static void
house(
	World *w
){
	commandf(w, "/fill %d 65 %d %d 68 %d stone_bricks", w->x - 3, w->z - 3, w->x + 3, w->z + 3);
	commandf(w, "/fill %d 65 %d %d 67 %d air", w->x - 2, w->z - 2, w->x + 2, w->z + 2);
	bot_pump(w->bot, 100);
}

/* a rifle in the field: nothing; the same in a house: they ring, and it is
 * still so after the player and the server were away; muffs keep it off */
static void
test_shots(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gdouble rang;

	(void)data;
	arm(w, "pistol", "round_9mm_fmj");
	shoot(w, 3, 350);
	bot_pump(b, 300);
	g_assert_cmpfloat(b->ringing, ==, 0.0);
	house(w);
	shoot(w, 1, 250);
	BOT_WAIT(b, b->ringing > 60.0);
	rang = b->ringing;
	g_test_message("one shot in the house: %.0f s", rang);
	/* it wanes */
	bot_pump(b, 3600);
	g_assert_cmpfloat(b->ringing, <, rang - 2.0);
	g_assert_cmpfloat(b->ringing, >, rang - 8.0);
	/* and is remembered */
	world_stop(w);
	world_start(w);
	b = w->bot;
	BOT_WAIT(b, b->ringing > 30.0);
	g_assert_cmpfloat(b->ringing, <, rang);
}

/* over the ears first: nothing, however much one shoots */
static void
test_muffs(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint slot;

	(void)data;
	arm(w, "pistol", "round_9mm_fmj");
	commandf(w, "/give Hero ear_muffs 1");
	BOT_WAIT(b, bot_count(b, ITEM("ear_muffs")) == 1);
	slot = slot_with(b, ITEM("ear_muffs"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->armour[CRAFT_ARMOUR_EARS].item == ITEM("ear_muffs"));
	house(w);
	shoot(w, 5, 350);
	bot_pump(b, 400);
	g_assert_cmpfloat(b->ringing, ==, 0.0);
	g_assert_cmpuint(b->hearings, ==, 0);
	/* off again: the next one counts */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 46u + CRAFT_ARMOUR_EARS, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->armour[CRAFT_ARMOUR_EARS].count == 0);
	shoot(w, 1, 250);
	BOT_WAIT(b, b->ringing > 60.0);
}

/* TNT seven blocks off: in the open it hurts and rings; behind a wall it hurts
 * little and rings less, and the window in sight of it is gone */
static void
test_blast(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gdouble open_hurt;
	gdouble open_rings;
	gdouble wall_hurt;

	(void)data;
	commandf(w, "/summon tnt %d.5 65 %d.5", w->x + 6, w->z);
	BOT_WAIT(b, b->health < 20.0 && b->ringing > 0.0);
	bot_pump(b, 300);
	open_hurt = 20.0 - b->health;
	open_rings = b->ringing;
	g_test_message("in the open: %.1f hurt, rings %.0f s", open_hurt, open_rings);
	g_assert_cmpfloat(open_rings, >, 200.0);
	/* on fresh ground further on, behind a wall that stands */
	w->z += 40;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 0.0, 0.0, TRUE));
	commandf(w, "/tp %d.5 65 %d.5", w->x, w->z);
	bot_pump(b, 800);
	commandf(w, "/fill %d 65 %d %d 75 %d bedrock", w->x + 2, w->z - 14, w->x + 2, w->z + 14);
	commandf(w, "/fill %d 66 %d %d 66 %d glass", w->x + 6, w->z + 12, w->x + 6, w->z + 13);
	commandf(w, "/fill %d 66 %d %d 66 %d glass", w->x - 3, w->z + 9, w->x - 3, w->z + 10);
	BOT_WAIT(b, bot_block(b, w->x + 6, 66, w->z + 12) != LRG_VOXEL_AIR && bot_block(b, w->x - 3, 66, w->z + 9) != LRG_VOXEL_AIR);
	open_hurt = b->health;
	commandf(w, "/summon tnt %d.5 65 %d.5", w->x + 6, w->z);
	BOT_WAIT(b, bot_block(b, w->x + 6, 66, w->z + 12) == LRG_VOXEL_AIR || bot_block(b, w->x + 6, 66, w->z + 13) == LRG_VOXEL_AIR);
	bot_pump(b, 400);
	wall_hurt = open_hurt - b->health;
	g_test_message("behind bedrock: %.1f hurt", wall_hurt);
	g_assert_cmpfloat(wall_hurt, <, 2.5);
	/* the pane behind the wall stands */
	g_assert_cmpuint(bot_block(b, w->x - 3, 66, w->z + 9), !=, LRG_VOXEL_AIR);
}

/* a blast outside a claim that keeps explosions out breaks no window in it */
static void
test_claim(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	commandf(w, "/gamemode creative");
	commandf(w, "/fill %d 66 %d %d 66 %d glass", w->x + 14, w->z - 1, w->x + 14, w->z + 1);
	commandf(w, "/fill %d 66 %d %d 66 %d glass", w->x - 14, w->z - 1, w->x - 14, w->z + 1);
	commandf(w, "/claim create %d %d %d %d", w->x + 12, w->z - 6, w->x + 20, w->z + 6);
	BOT_WAIT(b, bot_block(b, w->x + 14, 66, w->z) != LRG_VOXEL_AIR && bot_block(b, w->x - 14, 66, w->z) != LRG_VOXEL_AIR);
	commandf(w, "/summon tnt %d.5 65 %d.5", w->x, w->z);
	/* the pane as far off on the other side, where nobody claims, goes */
	BOT_WAIT(b, bot_block(b, w->x - 14, 66, w->z) == LRG_VOXEL_AIR);
	bot_pump(b, 400);
	g_assert_cmpuint(bot_block(b, w->x + 14, 66, w->z), !=, LRG_VOXEL_AIR);
	g_assert_cmpuint(bot_block(b, w->x + 14, 66, w->z + 1), !=, LRG_VOXEL_AIR);
}

/* a server may do without */
static void
test_off(
	World         *w,
	gconstpointer  data
){
	(void)data;
	arm(w, "pistol", "round_9mm_fmj");
	house(w);
	shoot(w, 3, 350);
	bot_pump(w->bot, 400);
	g_assert_cmpuint(w->bot->hearings, ==, 0);
}

/* a jam (0.123) is that gun's: the other one fires, the client is told of it,
 * and a reload clears it */
static void
test_jam(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint pistol;
	gint revolver;
	guint left;
	guint k;

	(void)data;
	arm(w, "revolver", "round_38_cast_rn");
	revolver = slot_with(b, ITEM("revolver"));
	arm(w, "pistol", "round_9mm_fmj");
	pistol = slot_with(b, ITEM("pistol"));
	for (k = 0; k < 120 && b->jammed[pistol] == CRAFT_ITEM_NONE; k++)
	{
		if (craft_gun_data_count(b->inv[pistol].data) == 0)
		{
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RELOAD, "()"));
			BOT_WAIT(b, craft_gun_data_count(b->inv[pistol].data) > 0);
		}
		shoot(w, 1, 300);
	}
	g_assert_cmpuint(b->jammed[pistol], ==, ITEM("pistol"));
	g_assert_true(bot_chat_contains(b, "Jammed"));
	/* it does nothing more */
	left = craft_gun_data_count(b->inv[pistol].data);
	shoot(w, 3, 300);
	g_assert_cmpuint(craft_gun_data_count(b->inv[pistol].data), ==, left);
	/* the other one is as good as ever, and that changes nothing for this one */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)revolver));
	bot_pump(b, 60);
	k = craft_gun_data_count(b->inv[revolver].data);
	shoot(w, 1, 300);
	BOT_WAIT(b, craft_gun_data_count(b->inv[revolver].data) == k - 1);
	g_assert_cmpuint(b->jammed[revolver], ==, CRAFT_ITEM_NONE);
	g_assert_cmpuint(b->jammed[pistol], ==, ITEM("pistol"));
	/* a reload clears it */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)pistol));
	bot_pump(b, 60);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RELOAD, "()"));
	BOT_WAIT(b, b->jammed[pistol] == CRAFT_ITEM_NONE);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/ears-server/shots", World, NULL, world_setup, test_shots, world_teardown);
	g_test_add("/ears-server/muffs", World, NULL, world_setup, test_muffs, world_teardown);
	g_test_add("/ears-server/blast", World, NULL, world_setup, test_blast, world_teardown);
	g_test_add("/ears-server/claim", World, NULL, world_setup, test_claim, world_teardown);
	g_test_add("/ears-server/jam", World, "foul", world_setup, test_jam, world_teardown);
	g_test_add("/ears-server/off", World, "off", world_setup, test_off, world_teardown);
	return g_test_run();
}
