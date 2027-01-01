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
	return g_test_run();
}
