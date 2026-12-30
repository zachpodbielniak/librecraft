/* test-gases.c - fumes, thin air, coal gas and diving on a server (0.94)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A player in a shut room with something that burns, with the door open, with
 * a mask; a seam's gas and a shot; and one who dives with and without a tank.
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

static void
world_setup(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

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
	/* (five seconds of the game in one: breath runs out in time) */
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.gases", data == NULL, NULL);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->blocks = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->blocks, NULL, NULL);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->inv_updates > 0);
	w->x = (gint)floor(w->bot->spawn[0]);
	w->z = (gint)floor(w->bot->spawn[2]);
	BOT_WAIT(w->bot, bot_block(w->bot, w->x, 64, w->z) > 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 0.0, 0.0, TRUE));
	bot_pump(w->bot, 150);
}

static void
world_teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->blocks);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

/* a room of 5 x 3 x 5 around the player */
static void
room(
	World *w
){
	commandf(w, "/fill %d 65 %d %d 68 %d stone_bricks", w->x - 3, w->z - 3, w->x + 3, w->z + 3);
	commandf(w, "/fill %d 65 %d %d 67 %d air", w->x - 2, w->z - 2, w->x + 2, w->z + 2);
	bot_pump(w->bot, 100);
}

static void
wear(
	World           *w,
	const gchar     *item,
	CraftArmourSlot  where
){
	Bot *b = w->bot;
	guint i;

	commandf(w, "/give Hero %s 1", item);
	BOT_WAIT(b, bot_count(b, ITEM(item)) == 1);
	for (i = 0; i < 36 && b->inv[i].item != ITEM(item); i++)
		;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", i, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->armour[where].item == ITEM(item));
}

/* smoke let out at the player's feet, as a machine there would (/gases, for
 * operators, does what burning does) */
static void
smoke(
	World *w,
	guint  units
){
	commandf(w, "/gases smoke %d 65 %d %u", w->x + 1, w->z, units);
}

/* a shut room: a headache, then harm; the door open: it is over */
static void
test_fumes(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gdouble health;

	(void)data;
	/* outside nothing stays */
	smoke(w, 4000);
	bot_pump(b, 1500);
	g_assert_cmpfloat(b->room_fumes, <, 0.1);
	g_assert_cmpfloat(b->health, ==, 20.0);
	room(w);
	smoke(w, 45);
	BOT_WAIT(b, b->room_fumes > 0.12);
	BOT_WAIT(b, bot_chat_contains(b, "Your head aches"));
	g_assert_cmpfloat(b->health, ==, 20.0);
	smoke(w, 250);
	/* thick as it is, the first breath takes one and not five: there is time
	 * to get out (0.104) */
	BOT_WAIT(b, b->health < 20.0);
	g_assert_cmpfloat(b->health, >=, 18.9);
	BOT_WAIT(b, b->health < 18.0);
	g_test_message("fumes %.2f %%, oxygen %.1f %%, health %.1f", b->room_fumes, b->room_oxygen, b->health);
	/* a hole in the roof */
	commandf(w, "/fill %d 68 %d %d 68 %d air", w->x, w->z, w->x, w->z);
	BOT_WAIT(b, b->room_fumes < 0.05);
	health = b->health;
	bot_pump(b, 1200);
	g_assert_cmpfloat(b->health, >=, health);
}

/* a mask takes the fumes, but makes no oxygen; a tank is air */
static void
test_mask(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	wear(w, "gas_mask", CRAFT_ARMOUR_FACE);
	room(w);
	smoke(w, 100);
	BOT_WAIT(b, b->armour[CRAFT_ARMOUR_FACE].damage >= 3);
	g_assert_cmpfloat(b->health, ==, 20.0);
	/* now so much that no oxygen is left: breath runs out, mask or no mask */
	smoke(w, 400);
	BOT_WAIT(b, b->room_oxygen < 15.0);
	BOT_WAIT(b, b->health < 20.0);
	g_test_message("in %.1f %% oxygen with a mask: health %.1f", b->room_oxygen, b->health);
}

/* gas of a seam: safe without a flame, thin or thick it does nothing; the
 * right part of it goes off at a torch */
static void
test_seam(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	commandf(w, "/give Hero gas_meter 1");
	room(w);
	commandf(w, "/gases gas %d 65 %d 6", w->x + 1, w->z);
	BOT_WAIT(b, b->room_gas > 5.0);
	g_assert_true(b->room_meter);
	bot_pump(b, 600);
	g_assert_cmpfloat(b->health, ==, 20.0);
	g_assert_cmpuint(bot_block(b, w->x + 3, 66, w->z), !=, LRG_VOXEL_AIR);
	commandf(w, "/fill %d 65 %d %d 65 %d torch", w->x - 2, w->z - 2, w->x - 2, w->z - 2);
	BOT_WAIT(b, b->health < 20.0 || b->dead);
	BOT_WAIT(b, b->room_gas < 1.0);
	g_test_message("it went off: health %.1f, rings %.0f s", b->health, b->ringing);
}

/* rooms that everybody left do not fill the server's list: seventy little
 * ones, and later a new one still gets its fumes; none of it on the Moon */
static void
test_many(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint i;

	(void)data;
	commandf(w, "/fill %d 66 %d %d 66 %d stone", w->x + 4, w->z - 10, w->x + 23, w->z + 10);
	commandf(w, "/fill %d 65 %d %d 65 %d stone", w->x + 4, w->z - 10, w->x + 23, w->z + 10);
	for (i = 0; i < 140; i++)
	{
		g_autofree gchar *line = g_strdup_printf("/fill %d 65 %d %d 65 %d air", w->x + 4 + (gint)(i % 20), w->z - 10 + 2 * (gint)(i / 20),
		                                         w->x + 4 + (gint)(i % 20), w->z - 10 + 2 * (gint)(i / 20));
		g_autofree gchar *let = g_strdup_printf("/gases gas %d 65 %d 0.0044", w->x + 4 + (gint)(i % 20), w->z - 10 + 2 * (gint)(i / 20));

		if (i % 2 == 0)
		{
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", let));
			bot_pump(b, 25);
		}
	}
	bot_pump(b, 200);
	g_test_message("%u rooms", craft_gases_get_n_rooms(w->server));
	g_assert_cmpuint(craft_gases_get_n_rooms(w->server), >, 40);
	/* (their little is gone after some seconds, whoever looks) */
	bot_pump(b, 10000);
	room(w);
	smoke(w, 100);
	BOT_WAIT(b, b->room_fumes > 0.12);
	g_test_message("%u rooms are left", craft_gases_get_n_rooms(w->server));
	g_assert_cmpuint(craft_gases_get_n_rooms(w->server), <, 10);
}

static void
test_off(
	World         *w,
	gconstpointer  data
){
	(void)data;
	room(w);
	smoke(w, 400);
	bot_pump(w->bot, 1500);
	g_assert_cmpfloat(w->bot->health, ==, 20.0);
	g_assert_cmpfloat(w->bot->room_fumes, ==, 0.0);
}

/* under water: without anything breath runs out; with mask and tank it does
 * not, the tank empties a second a second, and fills again above */
static void
test_dive(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint used;

	(void)data;
	commandf(w, "/fill %d 50 %d %d 64 %d stone", w->x - 4, w->z - 4, w->x + 4, w->z + 4);
	commandf(w, "/fill %d 51 %d %d 64 %d water", w->x - 3, w->z - 3, w->x + 3, w->z + 3);
	bot_pump(b, 300);
	commandf(w, "/tp %d.5 52 %d.5", w->x, w->z);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 52.0, w->z + 0.5, 0.0, 0.0, FALSE));
	BOT_WAIT(b, b->air < 0.7);
	wear(w, "diving_mask", CRAFT_ARMOUR_FACE);
	wear(w, "scuba_tank", CRAFT_ARMOUR_BACK);
	BOT_WAIT(b, b->air >= 0.999);
	BOT_WAIT(b, b->armour[CRAFT_ARMOUR_BACK].damage >= 4);
	g_assert_cmpfloat(b->health, >=, 18.0);
	g_assert_cmpfloat(b->air, >=, 0.999);
	used = b->armour[CRAFT_ARMOUR_BACK].damage;
	/* up again: the pump */
	commandf(w, "/tp %d.5 65 %d.5", w->x + 8, w->z);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 8.5, 65.0, w->z + 0.5, 0.0, 0.0, TRUE));
	BOT_WAIT(b, b->armour[CRAFT_ARMOUR_BACK].damage < used);
	/* the mask's snorkel: the head just under */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 46u + CRAFT_ARMOUR_BACK, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->armour[CRAFT_ARMOUR_BACK].count == 0);
	commandf(w, "/tp %d.5 63 %d.5", w->x, w->z);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 63.0, w->z + 0.5, 0.0, 0.0, FALSE));
	bot_pump(b, 1500);
	g_assert_cmpfloat(b->air, >=, 0.999);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/gases/fumes", World, NULL, world_setup, test_fumes, world_teardown);
	g_test_add("/gases/mask", World, NULL, world_setup, test_mask, world_teardown);
	g_test_add("/gases/seam", World, NULL, world_setup, test_seam, world_teardown);
	g_test_add("/gases/many", World, NULL, world_setup, test_many, world_teardown);
	g_test_add("/gases/off", World, "off", world_setup, test_off, world_teardown);
	g_test_add("/gases/dive", World, NULL, world_setup, test_dive, world_teardown);
	return g_test_run();
}
