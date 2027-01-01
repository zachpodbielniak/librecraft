/* test-gplstone.c - signals between blocks (0.124)
 *
 * Copyright (C) 2027 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What a gate and a comparator make of what they hear, then on a server:
 * dust and how far it runs, doors, lamps, machines, a clock, a chest that
 * is read, plates and sensors, TNT, a claim's border, and a restart.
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

#define ID(name) ((gint)lrg_voxel_block_registry_lookup(w->blocks, (name)))
/* beside the player, on the grass */
#define AT(dx, dz) w->x + (dx), 65, w->z + (dz)
#define STATE(dx, dz) (bot_state(w->bot, AT(dx, dz)) & 0xff)
#define BLOCK(dx, dz) bot_block(w->bot, AT(dx, dz))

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
stand(
	World   *w,
	gdouble  x,
	gdouble  z
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x, 65.0, z, 0.0, 0.0, TRUE));
	bot_pump(w->bot, 120);
}

static void
world_setup(
	World         *w,
	gconstpointer  data
){
	(void)data;
	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", "flat", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 3, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "creative", NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	w->blocks = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->blocks, NULL, NULL);
	world_start(w);
	w->x = (gint)floor(w->bot->spawn[0]);
	w->z = (gint)floor(w->bot->spawn[2]);
	BOT_WAIT(w->bot, bot_block(w->bot, w->x, 64, w->z) > 0 && bot_block(w->bot, w->x + 24, 64, w->z + 6) > 0);
	stand(w, w->x + 0.5, w->z + 0.5);
}

static void
world_teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->blocks);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

/* @name from (@dx, @dz) to (@ex, @ez), with a state or a facing ("" for none) */
static void
lay(
	World       *w,
	gint         dx,
	gint         dz,
	gint         ex,
	gint         ez,
	const gchar *name,
	const gchar *how
){
	g_autofree gchar *line = g_strdup_printf("/fill %d 65 %d %d 65 %d %s %s", w->x + dx, w->z + dz, w->x + ex, w->z + ez, name, how);

	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", g_strchomp(line)));
	BOT_WAIT(w->bot, BLOCK(ex, ez) == (g_strcmp0(name, "air") == 0 ? 0 : ID(name)));
	bot_pump(w->bot, 60);
}

static void
use(
	World *w,
	gint   dx,
	gint   dz
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", AT(dx, dz)));
	bot_pump(w->bot, 60);
}

/* ── what they make of it ────────────────────────────────────────────── */

static void
test_reckon(void)
{
	const gint none[3] = { -1, -1, -1 };
	const gint left[3] = { 9, 0, -1 };
	const gint both[3] = { 9, 3, -1 };
	const gint all[3] = { 15, 15, 15 };
	const gint right[3] = { -1, -1, 4 };

	g_assert_true(craft_gplstone_gate_output(CRAFT_GPLSTONE_GATE_NOT, none, FALSE));
	g_assert_false(craft_gplstone_gate_output(CRAFT_GPLSTONE_GATE_NOT, left, TRUE));
	g_assert_false(craft_gplstone_gate_output(CRAFT_GPLSTONE_GATE_AND, none, FALSE));
	g_assert_false(craft_gplstone_gate_output(CRAFT_GPLSTONE_GATE_AND, left, FALSE));
	g_assert_true(craft_gplstone_gate_output(CRAFT_GPLSTONE_GATE_AND, both, FALSE));
	g_assert_false(craft_gplstone_gate_output(CRAFT_GPLSTONE_GATE_OR, none, TRUE));
	g_assert_true(craft_gplstone_gate_output(CRAFT_GPLSTONE_GATE_OR, left, FALSE));
	g_assert_true(craft_gplstone_gate_output(CRAFT_GPLSTONE_GATE_XOR, left, FALSE));
	g_assert_false(craft_gplstone_gate_output(CRAFT_GPLSTONE_GATE_XOR, both, FALSE));
	g_assert_true(craft_gplstone_gate_output(CRAFT_GPLSTONE_GATE_XOR, all, FALSE));
	g_assert_true(craft_gplstone_gate_output(CRAFT_GPLSTONE_GATE_LATCH, left, FALSE));
	g_assert_true(craft_gplstone_gate_output(CRAFT_GPLSTONE_GATE_LATCH, none, TRUE));
	g_assert_false(craft_gplstone_gate_output(CRAFT_GPLSTONE_GATE_LATCH, none, FALSE));
	g_assert_false(craft_gplstone_gate_output(CRAFT_GPLSTONE_GATE_LATCH, right, TRUE));
	g_assert_false(craft_gplstone_gate_output(CRAFT_GPLSTONE_GATE_LATCH, all, TRUE));

	g_assert_cmpuint(craft_gplstone_compare(7, 7, FALSE), ==, 7);
	g_assert_cmpuint(craft_gplstone_compare(6, 7, FALSE), ==, 0);
	g_assert_cmpuint(craft_gplstone_compare(12, 7, TRUE), ==, 5);
	g_assert_cmpuint(craft_gplstone_compare(3, 7, TRUE), ==, 0);

	g_assert_cmpuint(craft_gplstone_fill_level(0.0), ==, 0);
	g_assert_cmpuint(craft_gplstone_fill_level(0.001), ==, 1);
	g_assert_cmpuint(craft_gplstone_fill_level(0.5), ==, 8);
	g_assert_cmpuint(craft_gplstone_fill_level(0.999), ==, 14);
	g_assert_cmpuint(craft_gplstone_fill_level(1.0), ==, 15);
	g_assert_cmpuint(craft_gplstone_fill_level(NAN), ==, 0);
}

/* ── on a server ─────────────────────────────────────────────────────── */

/* a lever, dust, a lamp; and no further than fifteen blocks */
static void
test_dust(
	World         *w,
	gconstpointer  data
){
	gint i;

	(void)data;
	lay(w, 2, 2, 2, 2, "gplstone_lever", "");
	lay(w, 3, 2, 20, 2, "gplstone_dust", "");
	lay(w, 5, 3, 5, 3, "gplstone_lamp", "");
	use(w, 2, 2);
	BOT_WAIT(w->bot, STATE(3, 2) == 15);
	for (i = 0; i < 18; i++)
		g_assert_cmpint(STATE(3 + i, 2), ==, MAX(15 - i, 0));
	BOT_WAIT(w->bot, BLOCK(5, 3) == ID("gplstone_lamp_open"));
	/* a gap cuts it, and mending it joins it again */
	lay(w, 4, 2, 4, 2, "air", "");
	BOT_WAIT(w->bot, STATE(5, 2) == 0 && STATE(3, 2) == 15 && BLOCK(5, 3) == ID("gplstone_lamp"));
	lay(w, 4, 2, 4, 2, "gplstone_dust", "");
	BOT_WAIT(w->bot, STATE(5, 2) == 13 && BLOCK(5, 3) == ID("gplstone_lamp_open"));
	use(w, 2, 2);
	BOT_WAIT(w->bot, STATE(3, 2) == 0 && STATE(17, 2) == 0 && BLOCK(5, 3) == ID("gplstone_lamp"));
	/* the lever taken away while it was on leaves nothing behind */
	use(w, 2, 2);
	BOT_WAIT(w->bot, STATE(3, 2) == 15);
	lay(w, 2, 2, 2, 2, "air", "");
	BOT_WAIT(w->bot, STATE(3, 2) == 0 && BLOCK(5, 3) == ID("gplstone_lamp"));
}

/* a repeater carries it on, one way only */
static void
test_repeater(
	World         *w,
	gconstpointer  data
){
	(void)data;
	/* set down looking north (-Z): its signal leaves to the south (+Z) */
	lay(w, 3, 1, 3, 1, "gplstone_block", "");
	lay(w, 3, 2, 3, 2, "gplstone_repeater", "north");
	lay(w, 3, 3, 3, 5, "gplstone_dust", "");
	BOT_WAIT(w->bot, STATE(3, 3) == 15 && STATE(3, 5) == 13);
	lay(w, 3, 1, 3, 1, "air", "");
	BOT_WAIT(w->bot, STATE(3, 3) == 0);
	/* against it nothing comes through */
	lay(w, 3, 1, 3, 1, "gplstone_dust", "");
	lay(w, 3, 6, 3, 6, "gplstone_block", "");
	BOT_WAIT(w->bot, STATE(3, 3) == 13);
	g_assert_cmpint(STATE(3, 1), ==, 0);
}

/* a door by a button: open while it is in, shut after; by a top half as well */
static void
test_door(
	World         *w,
	gconstpointer  data
){
	(void)data;
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", AT(2, 3), ID("door")));
	BOT_WAIT(w->bot, BLOCK(2, 3) == ID("door") && bot_block(w->bot, w->x + 2, 66, w->z + 3) == ID("door"));
	lay(w, 3, 3, 3, 3, "gplstone_button", "");
	use(w, 3, 3);
	BOT_WAIT(w->bot, BLOCK(2, 3) == ID("door_open") && bot_block(w->bot, w->x + 2, 66, w->z + 3) == ID("door_open"));
	BOT_WAIT(w->bot, BLOCK(2, 3) == ID("door") && bot_block(w->bot, w->x + 2, 66, w->z + 3) == ID("door"));
	/* nobody is shut in it: it waits until they are through */
	use(w, 3, 3);
	BOT_WAIT(w->bot, BLOCK(2, 3) == ID("door_open"));
	stand(w, w->x + 2.5, w->z + 3.5);
	bot_pump(w->bot, 1500);
	g_assert_cmpint(BLOCK(2, 3), ==, ID("door_open"));
	stand(w, w->x + 2.5, w->z + 5.5);
	BOT_WAIT(w->bot, BLOCK(2, 3) == ID("door"));
	/* one opened by hand, with nothing on, is left alone */
	use(w, 2, 3);
	BOT_WAIT(w->bot, BLOCK(2, 3) == ID("door_open"));
	bot_pump(w->bot, 300);
	g_assert_cmpint(BLOCK(2, 3), ==, ID("door_open"));
}

static CraftBlockEntity *
entity_at(
	World *w,
	gint   dx,
	gint   dz
){
	return craft_region_block_entity_at(craft_server_find_session(w->server, "Hero")->region, AT(dx, dz));
}

/* a machine obeys what is joined to it, and is its own again without */
static void
test_machine(
	World         *w,
	gconstpointer  data
){
	(void)data;
	lay(w, 3, 2, 3, 2, "furnace", "north");
	g_assert_true(craft_block_entity_get_enabled(entity_at(w, 3, 2)));
	lay(w, 2, 2, 2, 2, "gplstone_lever", "");
	BOT_WAIT(w->bot, !craft_block_entity_get_enabled(entity_at(w, 3, 2)));
	use(w, 2, 2);
	BOT_WAIT(w->bot, craft_block_entity_get_enabled(entity_at(w, 3, 2)));
	use(w, 2, 2);
	BOT_WAIT(w->bot, !craft_block_entity_get_enabled(entity_at(w, 3, 2)));
	lay(w, 2, 2, 2, 2, "air", "");
	BOT_WAIT(w->bot, craft_block_entity_get_enabled(entity_at(w, 3, 2)));
}

/* a gate that hears itself ticks for ever, and the server does not mind;
 * using it makes another gate of it */
static void
test_gate(
	World         *w,
	gconstpointer  data
){
	guint changes = 0;
	guint i;
	gint was;

	(void)data;
	/* out to the south, round, and in again from the north */
	lay(w, 3, 1, 3, 1, "gplstone_dust", "");
	lay(w, 4, 1, 4, 3, "gplstone_dust", "");
	lay(w, 3, 3, 3, 3, "gplstone_dust", "");
	lay(w, 3, 2, 3, 2, "gplstone_gate", "north");
	was = STATE(3, 3);
	for (i = 0; i < 200 && changes < 6; i++)
	{
		bot_pump(w->bot, 20);
		if (STATE(3, 3) != was)
			changes++;
		was = STATE(3, 3);
	}
	g_assert_cmpuint(changes, >=, 6);
	lay(w, 4, 2, 4, 2, "air", "");
	BOT_WAIT(w->bot, STATE(3, 3) == 15);
	bot_pump(w->bot, 300);
	g_assert_cmpint(STATE(3, 3), ==, 15);
	/* AND: nothing comes in */
	use(w, 3, 2);
	BOT_WAIT(w->bot, STATE(3, 2) == 2 && STATE(3, 3) == 0);
	g_assert_true(bot_chat_contains(w->bot, "Gate: AND"));
}

/* left on, right off: and it remembers */
static void
test_latch(
	World         *w,
	gconstpointer  data
){
	(void)data;
	lay(w, 3, 2, 3, 2, "gplstone_gate", "north");
	lay(w, 4, 2, 4, 2, "gplstone_button", "");
	lay(w, 2, 2, 2, 2, "gplstone_button", "");
	use(w, 3, 2);
	use(w, 3, 2);
	use(w, 3, 2);
	use(w, 3, 2);
	g_assert_true(bot_chat_contains(w->bot, "Gate: LATCH"));
	/* (it was on as a NOT gate) */
	use(w, 2, 2);
	BOT_WAIT(w->bot, STATE(2, 2) == 0 && (STATE(3, 2) & 1) == 0);
	lay(w, 3, 3, 3, 3, "gplstone_lamp", "");
	use(w, 2, 2);
	BOT_WAIT(w->bot, BLOCK(3, 3) == ID("gplstone_lamp") && STATE(2, 2) == 0);
	use(w, 4, 2);
	BOT_WAIT(w->bot, BLOCK(3, 3) == ID("gplstone_lamp_open"));
	BOT_WAIT(w->bot, STATE(4, 2) == 0);
	bot_pump(w->bot, 300);
	g_assert_cmpint(BLOCK(3, 3), ==, ID("gplstone_lamp_open"));
	use(w, 2, 2);
	BOT_WAIT(w->bot, BLOCK(3, 3) == ID("gplstone_lamp"));
}

/* a comparator tells how full a chest is, without being told that it changed */
static void
test_chest(
	World         *w,
	gconstpointer  data
){
	CraftItemStack st = { 0, 0, 0, 0 };
	CraftInventory *inv;
	guint i;

	(void)data;
	lay(w, 3, 1, 3, 1, "chest", "south");
	lay(w, 3, 2, 3, 2, "gplstone_comparator", "north");
	lay(w, 3, 3, 3, 3, "gplstone_dust", "");
	bot_pump(w->bot, 600);
	g_assert_cmpint(STATE(3, 3), ==, 0);
	inv = craft_block_entity_get_inventory(entity_at(w, 3, 1));
	st.item = craft_item_registry_lookup(w->items, "coal");
	st.count = 1;
	craft_inventory_set(inv, 0, &st);
	BOT_WAIT(w->bot, STATE(3, 3) == 1);
	st.count = 64;
	for (i = 0; i < craft_inventory_get_size(inv); i++)
		craft_inventory_set(inv, i, &st);
	BOT_WAIT(w->bot, STATE(3, 3) == 15);
}

/* who steps on a plate, and who comes near a sensor */
static void
test_feet(
	World         *w,
	gconstpointer  data
){
	(void)data;
	lay(w, 3, 3, 3, 3, "gplstone_plate", "");
	lay(w, 4, 3, 4, 3, "gplstone_lamp", "");
	lay(w, 20, 3, 20, 3, "gplstone_sensor", "");
	bot_pump(w->bot, 800);
	g_assert_cmpint(BLOCK(4, 3), ==, ID("gplstone_lamp"));
	g_assert_cmpint(STATE(20, 3), ==, 0);
	stand(w, w->x + 3.5, w->z + 3.5);
	BOT_WAIT(w->bot, BLOCK(4, 3) == ID("gplstone_lamp_open"));
	bot_pump(w->bot, 1200);
	g_assert_cmpint(BLOCK(4, 3), ==, ID("gplstone_lamp_open"));
	stand(w, w->x + 3.5, w->z + 6.5);
	BOT_WAIT(w->bot, BLOCK(4, 3) == ID("gplstone_lamp"));
	stand(w, w->x + 10.5, w->z + 3.5);
	stand(w, w->x + 17.5, w->z + 3.5);
	BOT_WAIT(w->bot, STATE(20, 3) >= 5);
	stand(w, w->x + 10.5, w->z + 3.5);
	BOT_WAIT(w->bot, STATE(20, 3) == 0);
}

static void
test_tnt(
	World         *w,
	gconstpointer  data
){
	(void)data;
	lay(w, 8, 3, 8, 3, "tnt", "");
	lay(w, 4, 3, 7, 3, "gplstone_dust", "");
	lay(w, 3, 3, 3, 3, "gplstone_lever", "");
	bot_pump(w->bot, 200);
	g_assert_cmpint(BLOCK(8, 3), ==, ID("tnt"));
	use(w, 3, 3);
	BOT_WAIT(w->bot, BLOCK(8, 3) == 0 && bot_count_kind(w->bot, "tnt") == 1);
}

/* a lever at a fence opens nothing behind it, and dust does not run in */
static void
test_claim(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *line = g_strdup_printf("/claim admin %d %d %d %d", w->x + 4, w->z + 1, w->x + 12, w->z + 9);

	(void)data;
	lay(w, 4, 2, 4, 2, "gplstone_lamp", "");
	lay(w, 4, 4, 6, 4, "gplstone_dust", "");
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 200);
	g_assert_true(craft_claims_link_allows(w->server, w->x + 4, w->z + 2, w->x + 5, w->z + 2));
	g_assert_false(craft_claims_link_allows(w->server, w->x + 3, w->z + 2, w->x + 4, w->z + 2));
	lay(w, 3, 2, 3, 2, "gplstone_block", "");
	lay(w, 2, 4, 2, 4, "gplstone_block", "");
	lay(w, 3, 4, 3, 4, "gplstone_dust", "");
	BOT_WAIT(w->bot, STATE(3, 4) == 15);
	bot_pump(w->bot, 300);
	g_assert_cmpint(BLOCK(4, 2), ==, ID("gplstone_lamp"));
	g_assert_cmpint(STATE(4, 4), ==, 0);
	/* within it all is as ever */
	lay(w, 5, 2, 5, 2, "gplstone_block", "");
	BOT_WAIT(w->bot, BLOCK(4, 2) == ID("gplstone_lamp_open"));
}

/* what somebody switched off stays so, whatever is broken at their border */
static void
test_border(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *line = g_strdup_printf("/claim admin %d %d %d %d", w->x + 4, w->z + 1, w->x + 12, w->z + 9);

	(void)data;
	lay(w, 4, 2, 4, 2, "furnace", "north");
	lay(w, 4, 4, 4, 4, "garage_door", "west");
	lay(w, 3, 4, 3, 4, "garage_door", "west");
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 200);
	craft_block_entity_set_enabled(entity_at(w, 4, 2), FALSE);
	lay(w, 3, 2, 3, 2, "gplstone_block", "");
	lay(w, 3, 2, 3, 2, "air", "");
	bot_pump(w->bot, 300);
	g_assert_false(craft_block_entity_get_enabled(entity_at(w, 4, 2)));
	/* and one's own garage door does not take theirs along */
	lay(w, 3, 5, 3, 5, "gplstone_block", "");
	BOT_WAIT(w->bot, BLOCK(3, 4) == ID("garage_door_open"));
	bot_pump(w->bot, 200);
	g_assert_cmpint(BLOCK(4, 4), ==, ID("garage_door"));
}

/* a garage door, three high and three wide, by a lever at its foot: up and down */
static void
test_garage(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *line = g_strdup_printf("/fill %d 65 %d %d 67 %d garage_door north", w->x + 3, w->z + 3, w->x + 5, w->z + 3);
	guint i;

	(void)data;
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	BOT_WAIT(w->bot, BLOCK(5, 3) == ID("garage_door") && bot_block(w->bot, w->x + 5, 67, w->z + 3) == ID("garage_door"));
	lay(w, 2, 3, 2, 3, "gplstone_lever", "");
	for (i = 0; i < 2; i++)
	{
		use(w, 2, 3);
		BOT_WAIT(w->bot, BLOCK(3, 3) == 0 && BLOCK(5, 3) == 0 && bot_block(w->bot, w->x + 4, 67, w->z + 3) == ID("garage_door_open"));
		use(w, 2, 3);
		BOT_WAIT(w->bot, BLOCK(3, 3) == ID("garage_door") && BLOCK(5, 3) == ID("garage_door") && bot_block(w->bot, w->x + 4, 67, w->z + 3) == ID("garage_door"));
	}
}

/* saved on, found on; and it still goes off */
static void
test_restart(
	World         *w,
	gconstpointer  data
){
	(void)data;
	lay(w, 3, 3, 3, 3, "gplstone_lever", "");
	lay(w, 4, 3, 6, 3, "gplstone_dust", "");
	lay(w, 7, 3, 7, 3, "gplstone_lamp", "");
	lay(w, 4, 4, 4, 4, "gplstone_port", "");
	use(w, 3, 3);
	BOT_WAIT(w->bot, BLOCK(7, 3) == ID("gplstone_lamp_open"));
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
	world_start(w);
	BOT_WAIT(w->bot, BLOCK(7, 3) == ID("gplstone_lamp_open") && STATE(4, 3) == 15);
	/* (a port looks for itself what comes in) */
	BOT_WAIT(w->bot, (STATE(4, 4) & 1) == 1);
	stand(w, w->x + 0.5, w->z + 0.5);
	use(w, 3, 3);
	BOT_WAIT(w->bot, BLOCK(7, 3) == ID("gplstone_lamp") && STATE(6, 3) == 0);
}

/* a field of it, switched: done within a few ticks */
static void
test_field(
	World         *w,
	gconstpointer  data
){
	gint64 began;
	guint i;

	(void)data;
	lay(w, 2, 1, 2, 1, "gplstone_lever", "");
	lay(w, 3, 1, 34, 32, "gplstone_dust", "");
	began = g_get_monotonic_time();
	for (i = 0; i < 6; i++)
	{
		use(w, 2, 1);
		BOT_WAIT(w->bot, STATE(3, 1) == ((i & 1u) ? 0 : 15) && STATE(9, 9) == ((i & 1u) ? 0 : 1));
	}
	g_assert_cmpint(g_get_monotonic_time() - began, <, 6 * G_USEC_PER_SEC);
}

/* what a computer says to a port */
static void
test_port(void)
{
	g_autoptr(CraftBlockEntity) port = craft_gplstone_port_new();
	CraftBlockEntityClass *klass = CRAFT_BLOCK_ENTITY_GET_CLASS(port);
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) on = g_variant_ref_sink(g_variant_new_boolean(TRUE));
	g_autoptr(GVariant) seven = g_variant_ref_sink(g_variant_new_double(7.0));
	g_autoptr(GVariant) much = g_variant_ref_sink(g_variant_new_double(99.0));
	g_autoptr(GVariant) word = g_variant_ref_sink(g_variant_new_string("on"));
	g_autoptr(GVariant) told = NULL;
	gboolean handled = FALSE;

	g_assert_null(klass->call(port, NULL, "setOutput", on, &handled, &error));
	g_assert_no_error(error);
	g_assert_true(handled);
	g_assert_cmpint(klass->signal_out(port), ==, 15);
	klass->call(port, NULL, "setOutput", seven, &handled, &error);
	g_assert_no_error(error);
	told = klass->call(port, NULL, "getOutput", NULL, &handled, &error);
	g_assert_cmpint(g_variant_get_int64(told), ==, 7);
	klass->call(port, NULL, "setOutput", much, &handled, &error);
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	klass->call(port, NULL, "setOutput", word, &handled, &error);
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT);
	g_assert_cmpint(klass->signal_out(port), ==, 7);
	klass->call(port, NULL, "explode", NULL, &handled, NULL);
	g_assert_false(handled);
}

/* ── hanging (0.126) ─────────────────────────────────────────────────── */

/* sets down @name at a cell, as the client does: looking there, against a side */
static void
set_down(
	World       *w,
	gint         x,
	gint         y,
	gint         z,
	const gchar *name,
	guint        against,
	gdouble      pitch
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 0.0, pitch, TRUE));
	if (against < 6)
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_AGAINST, "(y)", (guchar)against));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, y, z, ID(name)));
	bot_pump(w->bot, 150);
}

/* a lever goes onto the wall it is set against, works what is behind that, and
 * comes off with it */
static void
test_hung(
	World         *w,
	gconstpointer  data
){
	const gint x = w->x + 3;
	const gint z = w->z;

	(void)data;
	lay(w, 3, 0, 3, 0, "stone", "");
	lay(w, 4, 0, 4, 0, "gplstone_lamp", "");
	/* its wall is to the east of it */
	set_down(w, x - 1, 65, z, "gplstone_lever", 0, 0.0);
	g_assert_cmpint(BLOCK(2, 0), ==, ID("gplstone_lever_wall"));
	g_assert_cmpint(BLOCK(4, 0), ==, ID("gplstone_lamp"));
	use(w, 2, 0);
	BOT_WAIT(w->bot, BLOCK(4, 0) == ID("gplstone_lamp_open"));
	use(w, 2, 0);
	BOT_WAIT(w->bot, BLOCK(4, 0) == ID("gplstone_lamp"));
	use(w, 2, 0);
	BOT_WAIT(w->bot, BLOCK(4, 0) == ID("gplstone_lamp_open"));
	/* the wall gone: it drops, and the lamp is dark */
	lay(w, 3, 0, 3, 0, "air", "");
	BOT_WAIT(w->bot, BLOCK(2, 0) == 0 && BLOCK(4, 0) == ID("gplstone_lamp") && bot_count_kind(w->bot, "item") == 1);
	/* against nothing it stands on the floor, whatever a client says */
	set_down(w, x - 1, 65, z, "gplstone_button", 0, 0.0);
	g_assert_cmpint(BLOCK(2, 0), ==, ID("gplstone_button"));
	/* what was said counts for one block only */
	lay(w, 3, 0, 3, 0, "stone", "");
	set_down(w, x, 66, z, "gplstone_lever", 3, 0.0);
	g_assert_cmpint(bot_block(w->bot, x, 66, z), ==, ID("gplstone_lever"));
	/* under a ceiling */
	lay(w, 2, 0, 2, 0, "air", "");
	{
		g_autofree gchar *line = g_strdup_printf("/fill %d 67 %d %d 67 %d stone", x - 1, z, x - 1, z);

		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
		BOT_WAIT(w->bot, bot_block(w->bot, x - 1, 67, z) == ID("stone"));
	}
	set_down(w, x - 1, 66, z, "gplstone_button", 2, 0.0);
	g_assert_cmpint(bot_block(w->bot, x - 1, 66, z), ==, ID("gplstone_button_ceiling"));
}

/* ── pistons (0.126) ─────────────────────────────────────────────────── */

/* how many of @name there are in a row of cells */
static guint
count_row(
	World       *w,
	gint         from,
	gint         to,
	gint         dz,
	const gchar *name
){
	guint n = 0;
	gint i;

	for (i = from; i <= to; i++)
		if (BLOCK(i, dz) == ID(name))
			n++;
	return n;
}

/* out with three blocks before it, in without them; a sticky one takes one back */
static void
test_piston(
	World         *w,
	gconstpointer  data
){
	(void)data;
	lay(w, 3, 2, 3, 2, "gplstone_piston", "east");
	lay(w, 4, 2, 6, 2, "stone", "");
	lay(w, 2, 2, 2, 2, "gplstone_lever", "");
	use(w, 2, 2);
	BOT_WAIT(w->bot, BLOCK(3, 2) == ID("gplstone_piston_out") && BLOCK(4, 2) == ID("gplstone_piston_head") && BLOCK(5, 2) == ID("stone") && BLOCK(7, 2) == ID("stone"));
	g_assert_cmpuint(count_row(w, 2, 10, 2, "stone"), ==, 3);
	use(w, 2, 2);
	BOT_WAIT(w->bot, BLOCK(3, 2) == ID("gplstone_piston") && BLOCK(4, 2) == 0);
	g_assert_cmpint(BLOCK(5, 2), ==, ID("stone"));
	/* sticky, and its facing is kept */
	lay(w, 3, 4, 3, 4, "gplstone_sticky_piston", "east");
	lay(w, 4, 4, 4, 4, "stone", "");
	lay(w, 2, 4, 2, 4, "gplstone_lever", "");
	use(w, 2, 4);
	BOT_WAIT(w->bot, BLOCK(4, 4) == ID("gplstone_piston_head") && BLOCK(5, 4) == ID("stone"));
	g_assert_cmpint(bot_state(w->bot, AT(3, 4)) >> 8, ==, 1);
	use(w, 2, 4);
	BOT_WAIT(w->bot, BLOCK(3, 4) == ID("gplstone_sticky_piston") && BLOCK(4, 4) == ID("stone") && BLOCK(5, 4) == 0);
}

/* what it does not move: too many, a chest, half a door, bedrock */
static void
test_piston_stuck(
	World         *w,
	gconstpointer  data
){
	static const gchar *const never[] = { "chest", "furnace", "bedrock", "computer", "obsidian", "loot_chest", "fridge" };
	guint i;

	(void)data;
	lay(w, 3, 2, 3, 2, "gplstone_piston", "east");
	lay(w, 2, 2, 2, 2, "gplstone_lever", "");
	use(w, 2, 2);
	BOT_WAIT(w->bot, BLOCK(3, 2) == ID("gplstone_piston_out"));
	use(w, 2, 2);
	BOT_WAIT(w->bot, BLOCK(3, 2) == ID("gplstone_piston"));
	for (i = 0; i < G_N_ELEMENTS(never); i++)
	{
		lay(w, 4, 2, 4, 2, never[i], "");
		use(w, 2, 2);
		bot_pump(w->bot, 400);
		g_assert_cmpint(BLOCK(3, 2), ==, ID("gplstone_piston"));
		g_assert_cmpint(BLOCK(4, 2), ==, ID(never[i]));
		use(w, 2, 2);
		lay(w, 4, 2, 4, 2, "air", "");
	}
	/* twelve go, thirteen do not */
	lay(w, 4, 2, 16, 2, "stone", "");
	use(w, 2, 2);
	bot_pump(w->bot, 400);
	g_assert_cmpint(BLOCK(3, 2), ==, ID("gplstone_piston"));
	use(w, 2, 2);
	lay(w, 16, 2, 16, 2, "air", "");
	use(w, 2, 2);
	BOT_WAIT(w->bot, BLOCK(3, 2) == ID("gplstone_piston_out") && BLOCK(16, 2) == ID("stone"));
	g_assert_cmpuint(count_row(w, 2, 20, 2, "stone"), ==, 12);
}

/* sand that lies on what is moved is still there, a crop that is hit drops what
 * it bears, and nobody is walled in by what comes back (found in review) */
static void
test_piston_keeps(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *pile = g_strdup_printf("/fill %d 66 %d %d 68 %d sand", w->x + 4, w->z + 2, w->x + 5, w->z + 2);
	guint sand;
	guint i;
	gint x;
	gint y;

	(void)data;
	lay(w, 3, 2, 3, 2, "gplstone_sticky_piston", "east");
	lay(w, 4, 2, 5, 2, "stone", "");
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", pile));
	BOT_WAIT(w->bot, bot_block(w->bot, w->x + 5, 68, w->z + 2) == ID("sand"));
	lay(w, 2, 2, 2, 2, "gplstone_lever", "");
	for (i = 0; i < 6; i++)
	{
		use(w, 2, 2);
		BOT_WAIT(w->bot, BLOCK(3, 2) == ((i & 1u) ? ID("gplstone_sticky_piston") : ID("gplstone_piston_out")));
	}
	bot_pump(w->bot, 300);
	for (sand = 0, x = 2; x < 9; x++)
		for (y = 65; y < 70; y++)
			if (bot_block(w->bot, w->x + x, y, w->z + 2) == ID("sand"))
				sand++;
	g_assert_cmpuint(sand, ==, 6);
	g_assert_cmpuint(count_row(w, 2, 9, 2, "stone"), ==, 2);
	/* a ripe crop */
	lay(w, 3, 5, 3, 5, "gplstone_piston", "east");
	lay(w, 4, 5, 4, 5, "wheat_crop", "3");
	lay(w, 2, 5, 2, 5, "gplstone_block", "");
	BOT_WAIT(w->bot, BLOCK(4, 5) == ID("gplstone_piston_head") && bot_count_kind(w->bot, "item") >= 1);
	/* beside the rod: the head goes in, and the block stays where it is */
	lay(w, 3, 8, 3, 8, "gplstone_sticky_piston", "east");
	lay(w, 4, 8, 4, 8, "stone", "");
	lay(w, 2, 8, 2, 8, "gplstone_block", "");
	BOT_WAIT(w->bot, BLOCK(5, 8) == ID("stone"));
	stand(w, w->x + 4.5, w->z + 7.9);
	lay(w, 2, 8, 2, 8, "air", "");
	BOT_WAIT(w->bot, BLOCK(3, 8) == ID("gplstone_sticky_piston"));
	g_assert_cmpint(BLOCK(4, 8), ==, 0);
	g_assert_cmpint(BLOCK(5, 8), ==, ID("stone"));
}

/* not over somebody's border, neither way */
static void
test_piston_claim(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *line = g_strdup_printf("/claim admin %d %d %d %d", w->x + 6, w->z + 1, w->x + 14, w->z + 9);

	(void)data;
	lay(w, 3, 2, 3, 2, "gplstone_piston", "east");
	lay(w, 4, 2, 5, 2, "stone", "");
	lay(w, 4, 4, 4, 4, "gplstone_sticky_piston", "east");
	lay(w, 6, 4, 6, 4, "gold_ore", "");
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 200);
	lay(w, 2, 2, 2, 2, "gplstone_block", "");
	lay(w, 3, 4, 3, 4, "gplstone_block", "");
	BOT_WAIT(w->bot, BLOCK(4, 4) == ID("gplstone_piston_out"));
	g_assert_cmpint(BLOCK(3, 2), ==, ID("gplstone_piston"));
	g_assert_cmpint(BLOCK(6, 2), ==, 0);
	lay(w, 3, 4, 3, 4, "air", "");
	BOT_WAIT(w->bot, BLOCK(4, 4) == ID("gplstone_sticky_piston"));
	g_assert_cmpint(BLOCK(6, 4), ==, ID("gold_ore"));
	g_assert_cmpint(BLOCK(5, 4), ==, 0);
}

/* nothing goes over the edge of the world, and nobody */
static void
test_piston_edge(
	World         *w,
	gconstpointer  data
){
	gint border = w->server->level->border;

	(void)data;
	lay(w, 3, 2, 3, 2, "gplstone_piston", "east");
	lay(w, 4, 2, 4, 2, "stone", "");
	lay(w, 2, 2, 2, 2, "gplstone_lever", "");
	/* the edge is drawn close: the cell after the stone is out of it */
	w->server->level->border = w->x + 5;
	use(w, 2, 2);
	bot_pump(w->bot, 400);
	g_assert_cmpint(BLOCK(3, 2), ==, ID("gplstone_piston"));
	g_assert_cmpint(BLOCK(4, 2), ==, ID("stone"));
	w->server->level->border = border;
	use(w, 2, 2);
	use(w, 2, 2);
	BOT_WAIT(w->bot, BLOCK(5, 2) == ID("stone"));
}

/* who stands before it is moved, or, with a wall behind them, keeps it in */
static void
test_piston_shoves(
	World         *w,
	gconstpointer  data
){
	(void)data;
	lay(w, 3, 2, 3, 2, "gplstone_piston", "east");
	stand(w, w->x + 4.5, w->z + 2.5);
	lay(w, 2, 2, 2, 2, "gplstone_block", "");
	BOT_WAIT(w->bot, BLOCK(4, 2) == ID("gplstone_piston_head"));
	g_assert_cmpfloat(craft_server_find_session(w->server, "Hero")->pos[0], >, w->x + 5.2);
	lay(w, 2, 2, 2, 2, "air", "");
	BOT_WAIT(w->bot, BLOCK(3, 2) == ID("gplstone_piston"));
	stand(w, w->x + 4.5, w->z + 2.5);
	lay(w, 5, 2, 5, 2, "stone", "");
	{
		g_autofree gchar *line = g_strdup_printf("/fill %d 66 %d %d 66 %d bedrock", w->x + 5, w->z + 2, w->x + 5, w->z + 2);

		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
		bot_pump(w->bot, 150);
	}
	lay(w, 2, 2, 2, 2, "gplstone_block", "");
	bot_pump(w->bot, 1200);
	g_assert_cmpint(BLOCK(3, 2), ==, ID("gplstone_piston"));
	/* gone: now it comes out */
	stand(w, w->x + 4.5, w->z + 5.5);
	BOT_WAIT(w->bot, BLOCK(3, 2) == ID("gplstone_piston_out"));
}

/* the head or the body broken: both are gone, and one piston lies there */
static void
test_piston_broken(
	World         *w,
	gconstpointer  data
){
	gint at;

	(void)data;
	for (at = 4; at >= 3; at--)
	{
		guint before = bot_count_kind(w->bot, "item");

		lay(w, 3, 2, 3, 2, "gplstone_sticky_piston", "east");
		lay(w, 2, 2, 2, 2, "gplstone_block", "");
		BOT_WAIT(w->bot, BLOCK(4, 2) == ID("gplstone_piston_head"));
		lay(w, at, 2, at, 2, "air", "");
		BOT_WAIT(w->bot, BLOCK(3, 2) == 0 && BLOCK(4, 2) == 0);
		BOT_WAIT(w->bot, bot_count_kind(w->bot, "item") == before + 1);
		lay(w, 2, 2, 2, 2, "air", "");
	}
}

/* set down by where one looks: down at it, it points up, and the other way */
static void
test_piston_ways(
	World         *w,
	gconstpointer  data
){
	(void)data;
	set_down(w, AT(2, 1), "gplstone_piston", 255, -70.0);
	g_assert_cmpint(BLOCK(2, 1), ==, ID("gplstone_piston_up"));
	set_down(w, AT(2, 3), "gplstone_piston", 255, 70.0);
	g_assert_cmpint(BLOCK(2, 3), ==, ID("gplstone_piston_down"));
	set_down(w, AT(2, 2), "gplstone_piston", 255, 0.0);
	g_assert_cmpint(BLOCK(2, 2), ==, ID("gplstone_piston"));
	/* up, with a block and who stands on that */
	lay(w, 3, 1, 3, 1, "gplstone_block", "");
	BOT_WAIT(w->bot, BLOCK(2, 1) == ID("gplstone_piston_out_up") && bot_block(w->bot, w->x + 2, 66, w->z + 1) == ID("gplstone_piston_head_up"));
}

/* a clock for a while: never a block more or less, and sand falls where it may */
static void
test_piston_clock(
	World         *w,
	gconstpointer  data
){
	guint moved = 0;
	gint was;
	guint i;

	(void)data;
	lay(w, 3, 2, 3, 2, "gplstone_sticky_piston", "east");
	lay(w, 4, 2, 4, 2, "gold_ore", "");
	/* a NOT gate into itself, over the top of the piston's row */
	lay(w, 2, 4, 2, 4, "gplstone_gate", "south");
	lay(w, 2, 3, 2, 3, "gplstone_dust", "");
	lay(w, 1, 3, 1, 5, "gplstone_dust", "");
	lay(w, 2, 5, 2, 5, "gplstone_dust", "");
	lay(w, 2, 2, 2, 2, "gplstone_dust", "");
	was = BLOCK(3, 2);
	for (i = 0; i < 300 && moved < 12; i++)
	{
		bot_pump(w->bot, 20);
		if (BLOCK(3, 2) != was)
			moved++;
		was = BLOCK(3, 2);
	}
	g_assert_cmpuint(moved, >=, 12);
	lay(w, 1, 4, 1, 4, "air", "");
	bot_pump(w->bot, 600);
	g_assert_cmpuint(count_row(w, 1, 9, 2, "gold_ore"), ==, 1);
	g_assert_cmpuint(bot_count_kind(w->bot, "item"), ==, 0);
	g_assert_cmpuint(count_row(w, 1, 9, 2, "gplstone_sticky_piston") + count_row(w, 1, 9, 2, "gplstone_piston_out"), ==, 1);
}

/* out when the server stops, out when it is back, and in when it is told */
static void
test_piston_restart(
	World         *w,
	gconstpointer  data
){
	(void)data;
	lay(w, 3, 2, 3, 2, "gplstone_sticky_piston", "east");
	lay(w, 4, 2, 4, 2, "stone", "");
	lay(w, 2, 2, 2, 2, "gplstone_lever", "");
	use(w, 2, 2);
	BOT_WAIT(w->bot, BLOCK(5, 2) == ID("stone"));
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
	world_start(w);
	BOT_WAIT(w->bot, BLOCK(3, 2) == ID("gplstone_piston_out") && BLOCK(5, 2) == ID("stone"));
	stand(w, w->x + 0.5, w->z + 0.5);
	use(w, 2, 2);
	BOT_WAIT(w->bot, BLOCK(3, 2) == ID("gplstone_sticky_piston") && BLOCK(4, 2) == ID("stone") && BLOCK(5, 2) == 0);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/gplstone/reckon", test_reckon);
	g_test_add_func("/gplstone/port", test_port);
#define ON_SERVER(name, fn) g_test_add("/gplstone/" name, World, NULL, world_setup, fn, world_teardown)
	ON_SERVER("dust", test_dust);
	ON_SERVER("repeater", test_repeater);
	ON_SERVER("door", test_door);
	ON_SERVER("machine", test_machine);
	ON_SERVER("gate", test_gate);
	ON_SERVER("latch", test_latch);
	ON_SERVER("chest", test_chest);
	ON_SERVER("feet", test_feet);
	ON_SERVER("tnt", test_tnt);
	ON_SERVER("claim", test_claim);
	ON_SERVER("border", test_border);
	ON_SERVER("garage", test_garage);
	ON_SERVER("restart", test_restart);
	ON_SERVER("field", test_field);
	ON_SERVER("hung", test_hung);
	ON_SERVER("piston", test_piston);
	ON_SERVER("piston-stuck", test_piston_stuck);
	ON_SERVER("piston-keeps", test_piston_keeps);
	ON_SERVER("piston-claim", test_piston_claim);
	ON_SERVER("piston-edge", test_piston_edge);
	ON_SERVER("piston-shoves", test_piston_shoves);
	ON_SERVER("piston-broken", test_piston_broken);
	ON_SERVER("piston-ways", test_piston_ways);
	ON_SERVER("piston-clock", test_piston_clock);
	ON_SERVER("piston-restart", test_piston_restart);
	return g_test_run();
}
