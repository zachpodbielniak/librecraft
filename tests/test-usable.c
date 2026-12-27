/* test-usable.c - what the use key does, as the server tells and does it (0.97)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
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
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	if (data != NULL)
		craft_config_set_string(w->config, "server.gameplay.inventory", data, NULL);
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

/* gives @count of @item and holds it */
static void
hold(
	World       *w,
	const gchar *item,
	guint        count
){
	gint slot;

	commandf(w, "/give Hero %s %u", item, count);
	BOT_WAIT(w->bot, bot_count(w->bot, ITEM(item)) >= count);
	slot = slot_with(w->bot, ITEM(item));
	g_assert_cmpint(slot, >=, 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot));
	bot_pump(w->bot, 60);
	w->bot->selected = (guint)slot;
}

static void
use(
	World *w,
	gint   x,
	gint   y,
	gint   z
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, y, z));
	bot_pump(w->bot, 200);
}

static gboolean
chat_has(
	World       *w,
	const gchar *text
){
	guint i;

	for (i = 0; i < w->bot->chat->len; i++)
		if (strstr(g_ptr_array_index(w->bot->chat, i), text) != NULL)
			return TRUE;
	return FALSE;
}

/* every machine, door and seed is in what the server says at login */
static void
test_told(
	World         *w,
	gconstpointer  data
){
	static const gchar *const answers[] = {
		"door", "door_open", "reinforced_door", "garage_door", "garage_door_open", "fridge", "locker", "gun_rack", "kitchen_cabinet", "electric_furnace",
		"distillation_column", "launch_pad", "research_desk", "vending_machine", "power_switch", "breaker", "bed", "chest", "crafting_table",
		"base_core", "hideout_stash", "network_router", "fusion_reactor", "ship_helm", "ship_reactor", "ship_bunk", "ship_breach", "ship_fire",
		"exchange_terminal", "wall_note", "code_note", "key_cabinet", "shed_lock", "pump_panel", "turntable_control", "emergency_generator",
		"card_reader", "code_dial", "blast_lever", "vent_cover", "door_crank", "breaker_red", "breaker_yellow", "breaker_green", "breaker_blue", NULL
	};
	/* (0.97: a ship's hull, deck and windows were all to be used, and aboard
	 * nobody could eat, drink or build) */
	static const gchar *const walls[] = { "stone", "dirt", "led_lamp", "floodlight", "glass", "cable", "ship_hull", "ship_floor", "ship_window",
	                                      "ship_shield", "ship_lamp", "habitat_panel", NULL };
	g_autoptr(GVariant) usable = g_variant_lookup_value(w->bot->welcome, "usable", G_VARIANT_TYPE("aq"));
	g_autoptr(GVariant) used_on = g_variant_lookup_value(w->bot->welcome, "used-on", G_VARIANT_TYPE("a(qaq)"));
	g_autoptr(GHashTable) set = g_hash_table_new(NULL, NULL);
	g_autoptr(GHashTable) on = g_hash_table_new(NULL, NULL);
	GVariantIter iter;
	GVariant *blocks;
	guint16 id;
	guint i;
	guint seeds = 0;

	(void)data;
	g_assert_nonnull(usable);
	g_assert_nonnull(used_on);
	g_variant_iter_init(&iter, usable);
	while (g_variant_iter_next(&iter, "q", &id))
		g_hash_table_add(set, GUINT_TO_POINTER((guint)id));
	for (i = 0; answers[i] != NULL; i++)
	{
		id = lrg_voxel_block_registry_lookup(w->blocks, answers[i]);
		g_assert_cmpuint(id, !=, LRG_VOXEL_AIR);
		if (!g_hash_table_contains(set, GUINT_TO_POINTER((guint)id)))
			g_error("%s cannot be used with something in the hand", answers[i]);
	}
	for (i = 0; walls[i] != NULL; i++)
		g_assert_false(g_hash_table_contains(set, GUINT_TO_POINTER((guint)lrg_voxel_block_registry_lookup(w->blocks, walls[i]))));
	/* what is used on what: tools on anything, every crop's seed on its soil */
	g_variant_iter_init(&iter, used_on);
	while (g_variant_iter_next(&iter, "(q@aq)", &id, &blocks))
	{
		g_hash_table_insert(on, GUINT_TO_POINTER((guint)id), GUINT_TO_POINTER((guint)g_variant_n_children(blocks) + 1));
		g_variant_unref(blocks);
	}
	g_assert_cmpuint(GPOINTER_TO_UINT(g_hash_table_lookup(on, GUINT_TO_POINTER((guint)ITEM("wrench")))), ==, 1);
	g_assert_cmpuint(GPOINTER_TO_UINT(g_hash_table_lookup(on, GUINT_TO_POINTER((guint)ITEM("wire_spool")))), ==, 2);
	g_assert_cmpuint(GPOINTER_TO_UINT(g_hash_table_lookup(on, GUINT_TO_POINTER((guint)ITEM("iron_hoe")))), >, 2);
	{
		static const gchar *const seed[] = { "wheat_seeds", "corn", "rapeseed", "cotton_seeds", "potato", "pumpkin_seeds", "berries", "compost", "lime", NULL };

		for (i = 0; seed[i] != NULL; i++)
			seeds += g_hash_table_contains(on, GUINT_TO_POINTER((guint)ITEM(seed[i]))) ? 1 : 0;
		g_assert_cmpuint(seeds, ==, 9);
	}
}

/* a garage door goes up as one, and comes down as far as nothing stands in it */
static void
test_garage(
	World         *w,
	gconstpointer  data
){
	guint16 shut = lrg_voxel_block_registry_lookup(w->blocks, "garage_door");
	guint16 rolled = lrg_voxel_block_registry_lookup(w->blocks, "garage_door_open");
	guint16 stone = lrg_voxel_block_registry_lookup(w->blocks, "stone");
	gint x = w->x;
	gint z = w->z + 2;
	gint i;
	gint k;

	(void)data;
	commandf(w, "/fill %d 65 %d %d 67 %d garage_door", x - 1, z, x + 1, z);
	BOT_WAIT(w->bot, bot_block(w->bot, x + 1, 67, z) == shut);
	use(w, x, 65, z);
	for (i = -1; i <= 1; i++)
	{
		g_assert_cmpuint(bot_block(w->bot, x + i, 67, z), ==, rolled);
		for (k = 65; k <= 66; k++)
			g_assert_cmpuint(bot_block(w->bot, x + i, k, z), ==, LRG_VOXEL_AIR);
	}
	/* down again, but not onto what stands there */
	commandf(w, "/fill %d 65 %d %d 65 %d stone", x + 1, z, x + 1, z);
	use(w, x, 67, z);
	for (i = -1; i <= 1; i++)
		g_assert_cmpuint(bot_block(w->bot, x + i, 67, z), ==, shut);
	g_assert_cmpuint(bot_block(w->bot, x, 65, z), ==, shut);
	g_assert_cmpuint(bot_block(w->bot, x + 1, 66, z), ==, shut);
	g_assert_cmpuint(bot_block(w->bot, x + 1, 65, z), ==, stone);
}

/* a bank terminal opens a window, and its buttons are commands that open it again (0.97) */
static void
test_bank(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 2;
	gint z = w->z;

	(void)data;
	commandf(w, "/give Hero coin 30");
	hold(w, "bank_terminal", 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, z, ITEM("bank_terminal")));
	BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)ITEM("bank_terminal"));
	use(w, x, 65, z);
	BOT_WAIT(b, chat_has(w, "1. Put in all you carry (30)"));
	commandf(w, "/bank deposit menu");
	BOT_WAIT(b, chat_has(w, "Your account: 30 coins. You carry 0."));
	g_assert_cmpuint(bot_count(b, ITEM("coin")), ==, 0);
	commandf(w, "/bank withdraw 10 menu");
	BOT_WAIT(b, chat_has(w, "Your account: 20 coins. You carry 10."));
	g_assert_cmpuint(bot_count(b, ITEM("coin")), ==, 10);
	/* one's own vending machine is run from a window too */
	hold(w, "vending_machine", 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, z + 2, ITEM("vending_machine")));
	BOT_WAIT(b, bot_block(b, x, 65, z + 2) == (gint)ITEM("vending_machine"));
	hold(w, "iron_ingot", 5);
	use(w, x, 65, z + 2);
	BOT_WAIT(b, chat_has(w, "1. Put in what you hold (5 Iron ingot)"));
	commandf(w, "/vend stock menu");
	BOT_WAIT(b, chat_has(w, "It sells Iron ingot, 5 in stock"));
	g_assert_null(b->container_kind);
}

/* an old town's pump has some fuel left, for a canister or a jerry can; one just built has none (0.97) */
static void
test_pump(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 2;
	gint z = w->z;
	guint i;
	guint full = 0;
	guint got = 0;

	(void)data;
	/* set by nobody, as the generator does: a block without its entity */
	commandf(w, "/fill %d 65 %d %d 65 %d fuel_pump", x, z, x, z);
	world_stop(w);
	{
		g_autofree gchar *kept = g_build_filename(w->dir, "blockdata", NULL);

		bot_rm_rf(kept);
	}
	world_start(w);
	b = w->bot;
	BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)ITEM("fuel_pump"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 0.0, 0.0, TRUE));
	bot_pump(b, 150);
	hold(w, "canister", 4);
	use(w, x, 65, z);
	BOT_WAIT(b, bot_count(b, ITEM("gasoline_canister")) + bot_count(b, ITEM("diesel_canister")) == 1);
	g_assert_cmpuint(bot_count(b, ITEM("canister")), ==, 3);
	full = bot_count(b, ITEM("gasoline_canister"));
	/* the rest goes into a jerry can, and it is dry */
	hold(w, "jerry_can", 1);
	use(w, x, 65, z);
	for (i = 0; i < 36; i++)
		if (b->inv[i].item == ITEM("jerry_can"))
			got = b->inv[i].data;
	g_assert_cmpuint(got & 0xffffffu, >=, 1000);
	g_assert_cmpuint(got & 0xffffffu, <=, 13000);
	g_assert_cmpuint((got >> 24) & 3u, ==, (full == 1) ? 1 : 2);
	use(w, x, 65, z);
	BOT_WAIT(b, chat_has(w, "It is dry"));
	/* broken and set down again it is an empty one */
	commandf(w, "/fill %d 65 %d %d 66 %d air", x, z, x, z);
	hold(w, "fuel_pump", 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, z, ITEM("fuel_pump")));
	BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)ITEM("fuel_pump"));
	hold(w, "canister", 1);
	i = bot_count(b, ITEM("canister"));
	use(w, x, 65, z);
	bot_pump(b, 250);
	g_assert_cmpuint(bot_count(b, ITEM("canister")), ==, i);
}

/* of two pumps on one forecourt one has gasoline and the other diesel (0.97) */
static void
test_two_pumps(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 2;
	gint z = w->z;

	(void)data;
	commandf(w, "/fill %d 65 %d %d 65 %d fuel_pump", x, z - 2, x, z - 2);
	commandf(w, "/fill %d 65 %d %d 65 %d fuel_pump", x, z + 3, x, z + 3);
	world_stop(w);
	{
		g_autofree gchar *kept = g_build_filename(w->dir, "blockdata", NULL);

		bot_rm_rf(kept);
	}
	world_start(w);
	b = w->bot;
	BOT_WAIT(b, bot_block(b, x, 65, z + 3) == (gint)ITEM("fuel_pump"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 0.0, 0.0, TRUE));
	bot_pump(b, 150);
	hold(w, "canister", 4);
	use(w, x, 65, z - 2);
	BOT_WAIT(b, bot_count(b, ITEM("canister")) == 3);
	use(w, x, 65, z + 3);
	BOT_WAIT(b, bot_count(b, ITEM("canister")) == 2);
	BOT_WAIT(b, bot_count(b, ITEM("gasoline_canister")) == 1 && bot_count(b, ITEM("diesel_canister")) == 1);
}

/* a door does not shut on somebody who stands in it */
static void
test_doorway(
	World         *w,
	gconstpointer  data
){
	guint16 open = lrg_voxel_block_registry_lookup(w->blocks, "door_open");
	guint16 shut = lrg_voxel_block_registry_lookup(w->blocks, "door");
	gint x = w->x + 2;
	gint z = w->z;

	(void)data;
	hold(w, "door", 1);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, z, shut));
	BOT_WAIT(w->bot, bot_block(w->bot, x, 66, z) == shut);
	use(w, x, 65, z);
	g_assert_cmpuint(bot_block(w->bot, x, 65, z), ==, open);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, 65.0, z + 0.5, 0.0, 0.0, TRUE));
	bot_pump(w->bot, 200);
	use(w, x, 65, z);
	g_assert_cmpuint(bot_block(w->bot, x, 65, z), ==, open);
	g_assert_cmpuint(bot_block(w->bot, x, 66, z), ==, open);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 2.0, 65.0, z + 0.5, 0.0, 0.0, TRUE));
	bot_pump(w->bot, 200);
	use(w, x, 65, z);
	g_assert_cmpuint(bot_block(w->bot, x, 65, z), ==, shut);
}

/* seeds the client never sent before: a potato into farmland, with the packet it sends now */
static void
test_potato(
	World         *w,
	gconstpointer  data
){
	gint x = w->x + 2;
	gint z = w->z;

	(void)data;
	hold(w, "iron_hoe", 1);
	commandf(w, "/fill %d 64 %d %d 64 %d dirt", x, z, x, z);
	use(w, x, 64, z);
	g_assert_cmpuint(bot_block(w->bot, x, 64, z), ==, lrg_voxel_block_registry_lookup(w->blocks, "farmland"));
	hold(w, "potato", 2);
	use(w, x, 64, z);
	g_assert_cmpuint(bot_block(w->bot, x, 65, z), ==, lrg_voxel_block_registry_lookup(w->blocks, "potato_crop"));
	g_assert_cmpuint(bot_count(w->bot, ITEM("potato")), ==, 1);
}

/* the wrong fuel is said and keeps one out; the right one goes in, from the seat too */
static void
test_fuel(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	GHashTableIter iter;
	gpointer id;
	gpointer kind;
	guint truck = 0;

	(void)data;
	/* (one set down has an empty tank; a summoned one is full) */
	hold(w, "truck", 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 0.0, -35.0, TRUE));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
	bot_pump(b, 250);
	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &id, &kind))
		if (g_strcmp0(kind, "vehicle") == 0)
			truck = GPOINTER_TO_UINT(id);
	g_assert_cmpuint(truck, !=, 0);
	hold(w, "gasoline_canister", 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", truck, FALSE));
	bot_pump(b, 200);
	g_assert_true(chat_has(w, "runs on diesel"));
	g_assert_cmpuint(b->mount_id, ==, 0);
	g_assert_cmpuint(bot_count(b, ITEM("gasoline_canister")), ==, 1);
	/* in, with an empty hand: told that it is empty */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", 8u));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", truck, FALSE));
	BOT_WAIT(b, b->mount_id == truck);
	bot_pump(b, 100);
	g_assert_true(chat_has(w, "tank is empty"));
	hold(w, "diesel_canister", 2);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", truck, FALSE));
	BOT_WAIT(b, b->vfuel > 0.0);
	g_assert_cmpuint(bot_count(b, ITEM("diesel_canister")), ==, 1);
	g_assert_cmpuint(b->mount_id, ==, truck);
}

/* what somebody died of is said */
static void
test_cause(
	World         *w,
	gconstpointer  data
){
	gdouble y;
	guint falls;

	(void)data;
	/* (a step first: the first landing is free) */
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 1.5, 65.0, w->z + 0.5, 0.0, 0.0, TRUE));
	bot_pump(w->bot, 200);
	/* (the server measures a bot's fall between the places it accepts: a few of them do) */
	for (falls = 0; falls < 8 && !w->bot->dead; falls++)
	{
		commandf(w, "/tp Hero %d 85 %d", w->x + 1, w->z);
		bot_pump(w->bot, 150);
		for (y = 85.0; y > 65.0 && !w->bot->dead; y -= 1.0)
		{
			bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 1.5, y, w->z + 0.5, 0.0, 0.0, FALSE));
			bot_pump(w->bot, 50);
		}
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 1.5, 65.0, w->z + 0.5, 0.0, 0.0, TRUE));
		bot_pump(w->bot, 200);
	}
	BOT_WAIT(w->bot, w->bot->dead);
	bot_pump(w->bot, 100);
	g_assert_true(chat_has(w, "Hero died: a fall"));
}

/* a container's stack nobody has room for stays in it */
static void
test_no_room(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint i;
	gint x = w->x + 2;
	gint z = w->z;

	(void)data;
	g_assert_true(b->grid_on);
	commandf(w, "/fill %d 65 %d %d 65 %d chest", x, z, x, z);
	commandf(w, "/put %d 65 %d stone 64 0", x, z);
	commandf(w, "/put %d 65 %d iron_helmet 1 1", x, z);
	/* full pockets */
	for (i = 0; i < 24; i++)
		commandf(w, "/give Hero cobblestone 64");
	use(w, x, 65, z);
	BOT_WAIT(b, b->container_kind != NULL && b->container[0].count == 64);
	/* (what the pockets could not take fell, and why is said; again only later) */
	BOT_WAIT(b, chat_has(w, "No room: it fell at your feet"));
	g_assert_false(chat_has(w, "No room for: Cobblestone"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u, (guint)CRAFT_CLICK_SHIFT));
	bot_pump(b, 250);
	g_assert_cmpuint(b->container[0].count, ==, 64);
	g_assert_true(chat_has(w, "No room"));
	i = bot_count(b, ITEM("cobblestone"));
	/* a bag goes on the back, and then there is room (0.97) */
	commandf(w, "/put %d 65 %d daypack 1 2", x, z);
	BOT_WAIT(b, b->container[2].item == ITEM("daypack"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 202u, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->container[2].item == CRAFT_ITEM_NONE);
	/* (what lay about their feet goes in at once) */
	BOT_WAIT(b, bot_count(b, ITEM("cobblestone")) > i);
	/* a helmet goes onto the head instead */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 201u, (guint)CRAFT_CLICK_SHIFT));
	bot_pump(b, 250);
	g_assert_cmpuint(b->container[1].item, ==, CRAFT_ITEM_NONE);
	g_assert_cmpuint(b->armour[CRAFT_ARMOUR_HEAD].item, ==, ITEM("iron_helmet"));
}

#define ADD(path, func, inventory) g_test_add("/usable/" path, World, inventory, world_setup, func, world_teardown)

/* what one wears goes on by the use key (0.97), into its place, if that is free */
static void
test_wear(
	World         *w,
	gconstpointer  data
){
	guint16 helmet = craft_item_registry_lookup(w->server->items, "iron_helmet");
	guint k;

	(void)data;
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/gamemode survival"));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/give Hero iron_helmet 2"));
	BOT_WAIT(w->bot, bot_count(w->bot, helmet) == 2);
	for (k = 0; k < 2; k++)
	{
		guint i;

		for (i = 0; i < 9 && w->bot->inv[i].item != helmet; i++)
			;
		g_assert_cmpuint(i, <, 9);
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
		/* the first on the head, the second changes places with it */
		BOT_WAIT(w->bot, bot_count(w->bot, helmet) == 1);
		bot_pump(w->bot, 200);
	}
	g_assert_cmpuint(bot_count(w->bot, helmet), ==, 1);
	/* another kind: the two change places, and there is one of each still */
	{
		guint16 steel = craft_item_registry_lookup(w->server->items, "steel_helmet");
		guint i;

		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/give Hero steel_helmet 1"));
		BOT_WAIT(w->bot, bot_count(w->bot, steel) == 1);
		for (i = 0; i < 9 && w->bot->inv[i].item != steel; i++)
			;
		g_assert_cmpuint(i, <, 9);
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
		BOT_WAIT(w->bot, bot_count(w->bot, steel) == 0 && bot_count(w->bot, helmet) == 2);
		g_assert_cmpuint(w->bot->inv[i].item, ==, helmet);
		BOT_WAIT(w->bot, w->bot->armour[CRAFT_ARMOUR_HEAD].item == steel);
	}
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	ADD("wear", test_wear, "classic");
	ADD("told", test_told, NULL);
	ADD("garage", test_garage, NULL);
	ADD("bank", test_bank, NULL);
	ADD("pump", test_pump, NULL);
	ADD("two-pumps", test_two_pumps, NULL);
	ADD("doorway", test_doorway, NULL);
	ADD("potato", test_potato, NULL);
	ADD("fuel", test_fuel, NULL);
	ADD("cause", test_cause, NULL);
	ADD("no-room", test_no_room, "grid");
	return g_test_run();
}
