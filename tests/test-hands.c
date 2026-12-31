/* test-hands.c - the off hand on the server: swapping, using, keeping, being seen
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

#define OFF CRAFT_ARMOUR_OFFHAND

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
swap(
	World *w
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SWAP_HANDS, "()"));
	bot_pump(w->bot, 150);
}

/* the swap key: whole stacks, wear and all, both ways, and nothing made or lost */
static void
test_swap(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint slot;

	(void)data;
	/* two empty hands: nothing to swap */
	swap(w);
	g_assert_cmpuint(b->armour[OFF].item, ==, CRAFT_ITEM_NONE);

	hold(w, "torch", 9);
	slot = b->selected;
	swap(w);
	g_assert_cmpuint(b->armour[OFF].item, ==, ITEM("torch"));
	g_assert_cmpuint(b->armour[OFF].count, ==, 9);
	g_assert_cmpuint(b->inv[slot].item, ==, CRAFT_ITEM_NONE);
	/* with something in both */
	hold(w, "stone", 5);
	slot = b->selected;
	swap(w);
	g_assert_cmpuint(b->armour[OFF].item, ==, ITEM("stone"));
	g_assert_cmpuint(b->armour[OFF].count, ==, 5);
	g_assert_cmpuint(b->inv[slot].item, ==, ITEM("torch"));
	g_assert_cmpuint(b->inv[slot].count, ==, 9);
	/* the command does the same */
	commandf(w, "/swap");
	g_assert_cmpuint(b->armour[OFF].item, ==, ITEM("torch"));
	g_assert_cmpuint(bot_count(b, ITEM("stone")), ==, 5);
}

/* placed with the off hand, a pickaxe in the hand: from its stack, by the hand's rules */
static void
test_place(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint16 torch = lrg_voxel_block_registry_lookup(w->blocks, "torch");
	guint slot;

	(void)data;
	hold(w, "torch", 3);
	swap(w);
	hold(w, "iron_pickaxe", 1);
	slot = b->selected;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_OFFHAND, "()"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + 2, 65, w->z, torch));
	BOT_WAIT(b, bot_block(b, w->x + 2, 65, w->z) == torch);
	bot_pump(b, 100);
	g_assert_cmpuint(b->armour[OFF].count, ==, 2);
	g_assert_cmpuint(b->inv[slot].item, ==, ITEM("iron_pickaxe"));
	/* the word holds for one action: the next is the hand's, which has no torch */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + 3, 65, w->z, torch));
	bot_pump(b, 200);
	g_assert_cmpuint(bot_block(b, w->x + 3, 65, w->z), ==, LRG_VOXEL_AIR);
	g_assert_cmpuint(b->armour[OFF].count, ==, 2);
	/* out of reach stays out of reach */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_OFFHAND, "()"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + 15, 65, w->z, torch));
	bot_pump(b, 200);
	g_assert_cmpuint(b->armour[OFF].count, ==, 2);
	/* the last one leaves the hand empty */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_OFFHAND, "()"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + 3, 65, w->z, torch));
	BOT_WAIT(b, bot_block(b, w->x + 3, 65, w->z) == torch);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_OFFHAND, "()"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + 1, 65, w->z + 2, torch));
	BOT_WAIT(b, bot_block(b, w->x + 1, 65, w->z + 2) == torch);
	bot_pump(b, 100);
	g_assert_cmpuint(b->armour[OFF].item, ==, CRAFT_ITEM_NONE);
	/* and an empty hand places nothing */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_OFFHAND, "()"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x - 1, 65, w->z + 2, torch));
	bot_pump(b, 200);
	g_assert_cmpuint(bot_block(b, w->x - 1, 65, w->z + 2), ==, LRG_VOXEL_AIR);
	g_assert_cmpuint(b->inv[slot].item, ==, ITEM("iron_pickaxe"));
	g_assert_cmpuint(bot_count(b, ITEM("torch")), ==, 0);
}

/* what is no block, food or medicine is not used from there */
static void
test_not_used(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	hold(w, "bucket", 1);
	swap(w);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_OFFHAND, "()"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_OFFHAND, "()"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + 2, 65, w->z, 1));
	bot_pump(b, 200);
	g_assert_cmpuint(b->armour[OFF].item, ==, ITEM("bucket"));
	g_assert_cmpuint(b->armour[OFF].count, ==, 1);
	g_assert_cmpuint(bot_block(b, w->x + 2, 65, w->z), ==, LRG_VOXEL_AIR);
}

/* the inventory's slot takes and splits stacks; the other places stay for what is worn there */
static void
test_slot(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint slot;

	(void)data;
	hold(w, "torch", 8);
	slot = b->selected;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", slot, (guint)CRAFT_CLICK_LEFT));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 46u + CRAFT_ARMOUR_HEAD, (guint)CRAFT_CLICK_LEFT));
	bot_pump(b, 150);
	g_assert_cmpuint(b->armour[CRAFT_ARMOUR_HEAD].item, ==, CRAFT_ITEM_NONE);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 46u + OFF, (guint)CRAFT_CLICK_LEFT));
	bot_pump(b, 150);
	g_assert_cmpuint(b->armour[OFF].count, ==, 8);
	g_assert_cmpuint(b->cursor.count, ==, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 46u + OFF, (guint)CRAFT_CLICK_RIGHT));
	bot_pump(b, 150);
	g_assert_cmpuint(b->armour[OFF].count, ==, 4);
	g_assert_cmpuint(b->cursor.count, ==, 4);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", slot, (guint)CRAFT_CLICK_LEFT));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 46u + OFF, (guint)CRAFT_CLICK_SHIFT));
	bot_pump(b, 150);
	g_assert_cmpuint(b->armour[OFF].item, ==, CRAFT_ITEM_NONE);
	g_assert_cmpuint(bot_count(b, ITEM("torch")), ==, 8);
}

static void
click(
	World            *w,
	guint             slot,
	CraftClickButton  button
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", slot, (guint)button));
	bot_pump(w->bot, 150);
}

/* out of the open inventory to the ground (0.112): from a slot and from the
 * cursor, one and all, nothing lost or doubled, and only what is one's own */
static void
test_throw(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint slot;

	(void)data;
	hold(w, "torch", 9);
	slot = b->selected;
	click(w, slot, CRAFT_CLICK_THROW);
	g_assert_cmpuint(bot_count(b, ITEM("torch")), ==, 8);
	/* half of it on the cursor: one of that, then the rest */
	click(w, slot, CRAFT_CLICK_RIGHT);
	g_assert_cmpuint(b->cursor.count, ==, 4);
	click(w, 100u, CRAFT_CLICK_THROW);
	g_assert_cmpuint(b->cursor.count, ==, 3);
	click(w, 100u, CRAFT_CLICK_THROW_ALL);
	g_assert_cmpuint(b->cursor.count, ==, 0);
	click(w, slot, CRAFT_CLICK_THROW_ALL);
	g_assert_cmpuint(b->inv[slot].count, ==, 0);
	g_assert_cmpuint(bot_count(b, ITEM("torch")), ==, 0);
	/* there is nothing more to throw, nor in slots there are none of */
	click(w, slot, CRAFT_CLICK_THROW_ALL);
	click(w, 100u, CRAFT_CLICK_THROW);
	click(w, 45u, CRAFT_CLICK_THROW_ALL);
	click(w, 99u, CRAFT_CLICK_THROW_ALL);
	click(w, 200u, CRAFT_CLICK_THROW_ALL);
	click(w, G_MAXUINT, CRAFT_CLICK_THROW_ALL);
	/* what is worn or in the off hand is not thrown by a slip */
	hold(w, "torch", 2);
	swap(w);
	click(w, 46u + OFF, CRAFT_CLICK_THROW_ALL);
	g_assert_cmpuint(b->armour[OFF].count, ==, 2);
	/* and all nine lie there: gone to and picked up they are nine again */
	commandf(w, "/tp Hero %d 65 %d", w->x + 30, w->z);
	bot_pump(b, 300);
	commandf(w, "/tp Hero %d 65 %d", w->x, w->z);
	{
		gint d;

		for (d = 0; d < 9 && bot_count(b, ITEM("torch")) < 9; d++)
		{
			commandf(w, "/tp Hero %d 65 %d", w->x - 1 + d % 3, w->z - 2 - d / 3 * 2);
			bot_pump(b, 400);
		}
	}
	g_test_message("picked up again: %u", bot_count(b, ITEM("torch")));
	g_assert_cmpuint(bot_count(b, ITEM("torch")), ==, 9);
}

/* a stack in the off hand is there after a restart, and falls when its holder dies */
static void
test_kept_and_dropped(
	World         *w,
	gconstpointer  data
){
	(void)data;
	hold(w, "torch", 9);
	swap(w);
	world_stop(w);
	world_start(w);
	bot_pump(w->bot, 200);
	g_assert_cmpuint(w->bot->armour[OFF].item, ==, ITEM("torch"));
	g_assert_cmpuint(w->bot->armour[OFF].count, ==, 9);
	commandf(w, "/kill Hero");
	BOT_WAIT(w->bot, w->bot->dead);
	bot_pump(w->bot, 150);
	g_assert_cmpuint(w->bot->armour[OFF].item, ==, CRAFT_ITEM_NONE);
	/* the swap key does nothing for the dead */
	swap(w);
	g_assert_cmpuint(w->bot->armour[OFF].item, ==, CRAFT_ITEM_NONE);
}

/* others see what is in both hands, when it changes and when they come */
static void
test_seen(
	World         *w,
	gconstpointer  data
){
	Bot *other;
	guint told;

	(void)data;
	hold(w, "torch", 2);
	swap(w);
	hold(w, "iron_sword", 1);
	other = bot_join(w->server, "Watcher");
	BOT_WAIT(other, other->id != 0 && other->helds > 0);
	g_assert_cmpuint(other->held_by, ==, w->bot->id);
	g_assert_cmpuint(other->held[0], ==, ITEM("iron_sword"));
	g_assert_cmpuint(other->held[1], ==, ITEM("torch"));
	told = other->helds;
	swap(w);
	BOT_WAIT(other, other->helds > told);
	g_assert_cmpuint(other->held[0], ==, ITEM("torch"));
	g_assert_cmpuint(other->held[1], ==, ITEM("iron_sword"));
	/* anyone may type it: the watcher is no operator */
	bot_send(other, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/swap"));
	BOT_WAIT(other, bot_chat_contains(other, "nothing changed hands"));
	/* and are told nothing while it stays */
	told = other->helds;
	bot_pump(other, 400);
	g_assert_cmpuint(other->helds, ==, told);
	bot_free(other);
}

/* how many of @item there are in the inventory and the off hand together */
static guint
all_of(
	World   *w,
	guint16  item
){
	return bot_count(w->bot, item) + ((w->bot->armour[OFF].item == item) ? w->bot->armour[OFF].count : 0u);
}

/* with the grid inventory: what comes back needs a place there, and a weapon's slot is for weapons */
static void
test_grid(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint16 torch = ITEM("torch");
	guint16 sword = ITEM("iron_sword");
	guint slot;
	guint i;

	(void)data;
	BOT_WAIT(b, b->grid_on);
	commandf(w, "/give Hero torch 6");
	BOT_WAIT(b, bot_count(b, torch) == 6);
	for (slot = 0; slot < G_N_ELEMENTS(b->inv) && b->inv[slot].item != torch; slot++)
		;
	g_assert_cmpuint(slot, <, G_N_ELEMENTS(b->inv));
	/* onto the first quick slot, and into the hand */
	if (slot != 4)
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_GRID_QUICK, "(uu)", slot, 4u));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", 4u));
	bot_pump(b, 200);
	g_assert_cmpuint(b->inv[4].item, ==, torch);
	swap(w);
	g_assert_cmpuint(b->armour[OFF].item, ==, torch);
	g_assert_cmpuint(b->armour[OFF].count, ==, 6);
	g_assert_cmpuint(b->inv[4].item, ==, CRAFT_ITEM_NONE);
	/* back and forth: never more, never fewer */
	for (i = 0; i < 5; i++)
	{
		swap(w);
		g_assert_cmpuint(all_of(w, torch), ==, 6);
		g_assert_cmpuint(b->inv[4].item, ==, (i % 2 == 0) ? torch : CRAFT_ITEM_NONE);
	}
	swap(w);
	g_assert_cmpuint(b->armour[OFF].item, ==, torch);
	/* a sword in its slot: the torches may not go there, and both stay */
	commandf(w, "/wear iron_sword");
	bot_pump(b, 150);
	g_assert_cmpuint(b->inv[3].item, ==, sword);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", 3u));
	swap(w);
	g_assert_cmpuint(b->inv[3].item, ==, sword);
	g_assert_cmpuint(b->armour[OFF].item, ==, torch);
	g_assert_cmpuint(b->armour[OFF].count, ==, 6);
	g_assert_true(bot_chat_contains(b, "No room"));
	/* placed from there: a torch fewer, the sword where it was */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_OFFHAND, "()"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + 2, 65, w->z, lrg_voxel_block_registry_lookup(w->blocks, "torch")));
	bot_pump(b, 250);
	g_assert_cmpuint(b->armour[OFF].count, ==, 5);
	g_assert_cmpuint(b->inv[3].item, ==, sword);
	g_assert_cmpuint(all_of(w, torch), ==, 5);
}

/* what gives light in a hand */
static void
test_lights(void)
{
	g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(blocks, NULL, NULL);
	static const struct { const gchar *name; gboolean glow; gboolean beam; } lights[] = {
		{ "torch", TRUE, FALSE }, { "lamp", TRUE, FALSE }, { "flashlight", FALSE, TRUE }, { "stone", FALSE, FALSE },
		{ "led_lamp", FALSE, FALSE },   /* it needs power */
		{ "iron_sword", FALSE, FALSE }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(lights); i++)
	{
		const CraftItemDef *def = craft_item_registry_get(items, craft_item_registry_lookup(items, lights[i].name));

		g_assert_nonnull(def);
		g_test_message("%s: glow %u beam %u", def->name, def->glow, def->beam);
		g_assert_true((def->glow > 0) == lights[i].glow);
		g_assert_true((def->beam > 0) == lights[i].beam);
	}
	g_assert_cmpfloat(craft_item_registry_get(items, craft_item_registry_lookup(items, "work_light"))->beam, >, 0);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/hands/lights", test_lights);
	g_test_add("/hands/swap", World, NULL, world_setup, test_swap, world_teardown);
	g_test_add("/hands/place", World, NULL, world_setup, test_place, world_teardown);
	g_test_add("/hands/not-used", World, NULL, world_setup, test_not_used, world_teardown);
	g_test_add("/hands/slot", World, NULL, world_setup, test_slot, world_teardown);
	g_test_add("/hands/throw", World, NULL, world_setup, test_throw, world_teardown);
	g_test_add("/hands/kept-and-dropped", World, NULL, world_setup, test_kept_and_dropped, world_teardown);
	g_test_add("/hands/seen", World, NULL, world_setup, test_seen, world_teardown);
	g_test_add("/hands/grid", World, "grid", world_setup, test_grid, world_teardown);
	return g_test_run();
}
