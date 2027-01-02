/* test-grid.c - the grid inventory (0.55): gear data and placement
 * arithmetic; a server with grid players: pockets, overflow falling,
 * weapon slots, wearing a backpack and taking it off with what is in it,
 * turning, stacking, quick slots, cases, the secure container; death
 * leaving a body (looted back, gone when empty), bodies on the HUD, and
 * everything kept over a restart
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-test-bot.h"
#include "server/craft-server-private.h"

#include <math.h>
#include <string.h>

/* the server's where and put values, as a client sends them */
enum { AT_WEAPON = 1, AT_POCKETS, AT_RIG, AT_BACKPACK, AT_SECURE, PUT_GEAR = 10, PUT_ARMOUR, PUT_CASE, PUT_DROP, PUT_TOOLBAR };

static void
write_file(
	const gchar *dir,
	const gchar *name,
	const gchar *text
){
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);

	g_assert_cmpint(g_mkdir_with_parents(parent, 0755), ==, 0);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

/* ── the data and the arithmetic ─────────────────────────────────────── */

static void
test_gear_table(void)
{
	g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(blocks, NULL, NULL);
	g_autoptr(CraftCombatTable) combat = craft_combat_table_load(NULL, items, NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftGearTable) t = craft_gear_table_load(NULL, items, &error);
	const CraftGearContainer *c;
	CraftGridSize sz;

	g_assert_no_error(error);
	g_assert_nonnull(t);
	craft_combat_table_set_default(combat);
#define ID(n) craft_item_registry_lookup(items, (n))
	/* sizes: listed, by pattern, the default */
	sz = craft_gear_table_size_of(t, ID("bolt_rifle"));
	g_assert_cmpuint(sz.w, ==, 5);
	g_assert_cmpuint(sz.h, ==, 1);
	sz = craft_gear_table_size_of(t, ID("iron_sword"));
	g_assert_cmpuint(sz.w, ==, 1);
	g_assert_cmpuint(sz.h, ==, 4);
	sz = craft_gear_table_size_of(t, ID("bread"));
	g_assert_cmpuint(sz.w, ==, 1);
	g_assert_cmpuint(sz.h, ==, 1);
	/* every container item exists, with grids */
	{
		static const gchar *const names[] = { "alpha_container", "beta_container", "gamma_container", "kappa_container",
		                                      "daypack", "tactical_backpack", "hiking_backpack", "raid_backpack",
		                                      "chest_rig", "tactical_vest", "armored_rig", "ammo_case", "med_case", "weapon_case" };
		guint i;

		for (i = 0; i < G_N_ELEMENTS(names); i++)
		{
			g_assert_cmpuint(ID(names[i]), !=, CRAFT_ITEM_NONE);
			c = craft_gear_table_container(t, ID(names[i]));
			g_assert_nonnull(c);
			g_assert_cmpuint(c->n_grids, >, 0);
		}
	}
	c = craft_gear_table_container(t, ID("gamma_container"));
	g_assert_cmpint(c->kind, ==, CRAFT_GEAR_KIND_SECURE);
	g_assert_cmpuint(c->grids[0].w, ==, 3);
	g_assert_cmpuint(c->grids[0].h, ==, 3);
	g_assert_null(craft_gear_table_container(t, ID("bread")));
	g_assert_cmpuint(craft_gear_table_pockets(t)->n_grids, ==, 4);
	/* what goes where */
	c = craft_gear_table_container(t, ID("ammo_case"));
	g_assert_true(craft_gear_table_accepts(t, c, ID("round_9mm_fmj")));
	g_assert_false(craft_gear_table_accepts(t, c, ID("bread")));
	g_assert_false(craft_gear_table_accepts(t, c, ID("med_case")));   /* no case in a case */
	c = craft_gear_table_container(t, ID("weapon_case"));
	g_assert_true(craft_gear_table_accepts(t, c, ID("pistol")));
	g_assert_true(craft_gear_table_accepts(t, c, ID("machete")));
	g_assert_false(craft_gear_table_accepts(t, c, ID("dirt")));
	c = craft_gear_table_container(t, ID("daypack"));
	g_assert_true(craft_gear_table_accepts(t, c, ID("dirt")));
	g_assert_true(craft_gear_table_accepts(t, c, ID("ammo_case")));
	g_assert_false(craft_gear_table_accepts(t, c, ID("alpha_container")));   /* secure containers are worn only */
#undef ID
}

static void
test_placing(void)
{
	CraftGearContainer c;
	CraftGridItem placed[4];
	CraftGridSize one = { 1, 1 };
	CraftGridSize rifle = { 5, 1 };
	CraftGridSize tall = { 1, 3 };
	guint g;
	guint x;
	guint y;
	gboolean rot;

	memset(&c, 0, sizeof(c));
	memset(placed, 0, sizeof(placed));
	c.n_grids = 2;
	c.grids[0].w = 4;
	c.grids[0].h = 4;
	c.grids[1].w = 2;
	c.grids[1].h = 2;
	/* inside the grid, not over its edge */
	g_assert_true(craft_grid_fits(&c, placed, 0, -1, tall, 0, 3, 1, FALSE));
	g_assert_false(craft_grid_fits(&c, placed, 0, -1, tall, 0, 3, 2, FALSE));
	g_assert_false(craft_grid_fits(&c, placed, 0, -1, rifle, 0, 0, 0, FALSE));    /* 5 long in a 4 wide grid */
	g_assert_false(craft_grid_fits(&c, placed, 0, -1, rifle, 0, 0, 0, TRUE));     /* nor 5 tall */
	g_assert_false(craft_grid_fits(&c, placed, 0, -1, one, 2, 0, 0, FALSE));      /* no such grid */
	g_assert_false(craft_grid_fits(&c, placed, 0, -1, one, 0, -1, 0, FALSE));
	/* a tall item at 1,0 (1×3): nothing over it, but beside it */
	placed[0].stack.item = 5;
	placed[0].stack.count = 1;
	placed[0].size = tall;
	placed[0].grid = 0;
	placed[0].x = 1;
	placed[0].y = 0;
	g_assert_false(craft_grid_fits(&c, placed, 1, -1, one, 0, 1, 2, FALSE));
	g_assert_true(craft_grid_fits(&c, placed, 1, -1, one, 0, 1, 3, FALSE));
	g_assert_true(craft_grid_fits(&c, placed, 1, -1, one, 0, 0, 0, FALSE));
	/* turned, it lies across: 3×1 from 0,0 crosses it */
	g_assert_false(craft_grid_fits(&c, placed, 1, -1, tall, 0, 0, 0, TRUE));
	g_assert_true(craft_grid_fits(&c, placed, 1, -1, tall, 0, 0, 3, TRUE));
	/* moving the item itself: skip it */
	g_assert_true(craft_grid_fits(&c, placed, 1, 0, tall, 0, 1, 1, FALSE));
	/* who is where */
	g_assert_cmpint(craft_grid_item_at(placed, 1, 0, 1, 2), ==, 0);
	g_assert_cmpint(craft_grid_item_at(placed, 1, 0, 2, 2), ==, -1);
	g_assert_cmpint(craft_grid_item_at(placed, 1, 1, 1, 0), ==, -1);
	/* room: the first place it fits, upright before turned */
	g_assert_true(craft_grid_find_space(&c, placed, 1, tall, &g, &x, &y, &rot));
	g_assert_cmpuint(g, ==, 0);
	g_assert_cmpuint(x, ==, 0);
	g_assert_cmpuint(y, ==, 0);
	g_assert_false(rot);
	/* a 2×2 grid takes a 3-long item only... nowhere: no room */
	c.grids[0].w = 1;
	c.grids[0].h = 1;
	placed[0].grid = 1;
	placed[0].x = 0;
	placed[0].y = 0;
	g_assert_false(craft_grid_find_space(&c, placed, 0, tall, &g, &x, &y, &rot));
	/* turned to fit: a 3×1 item in a 1×3 grid */
	c.n_grids = 1;
	c.grids[0].w = 1;
	c.grids[0].h = 3;
	{
		CraftGridSize wide = { 3, 1 };

		g_assert_true(craft_grid_find_space(&c, placed, 0, wide, &g, &x, &y, &rot));
		g_assert_true(rot);
	}
}

/* ── a server with grid players ──────────────────────────────────────── */

typedef struct
{
	gchar             *dir;
	gchar             *mods;
	CraftConfig       *config;
	CraftServer       *server;
	CraftItemRegistry *items;
	LrgVoxelBlockRegistry *blocks;
	Bot               *bot;
} World;

/* a world of `grid-test`: survival with the grid inventory, a gamma
 * secure container, and bodies that last a day */
static void
start(
	World *w
){
	g_autoptr(GError) error = NULL;

	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->grid_states > 0);
	BOT_WAIT(w->bot, bot_block(w->bot, (gint)floor(w->bot->spawn[0]) + 1, 64, (gint)floor(w->bot->spawn[2])) > 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->bot->spawn[0], 65.0, w->bot->spawn[2],
	                                         0.0, 0.0, TRUE));
	bot_pump(w->bot, 100);
}

static void
stop(
	World *w
){
	bot_free(w->bot);
	w->bot = NULL;
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
}

static void
world_setup(
	World         *w,
	gconstpointer  data
){
	const gchar *paths[2];
	const gchar *disabled[] = { NULL };

	(void)data;
	w->dir = bot_tmp_dir();
	w->mods = g_build_filename(w->dir, "mods", NULL);
	write_file(w->mods, "gridmode/mod.yaml", "id: gridmode\nversion: \"1\"\nside: server\napi: 1\n");
	write_file(w->mods, "gridmode/modes/grid-test.yaml",
	           "extends: survival\nlabel: Grid test\ndescription: grids\nworld: { generator: flat }\n"
	           "inventory: { system: grid, secure_container: gamma_container }\n"
	           "death: { rule: body, body_days: 1 }\nsystems: { monsters: false }\n");
	paths[0] = w->mods;
	paths[1] = NULL;
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.mode", "grid-test", NULL);
	craft_config_set_string(w->config, "server.world.seed", "7", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	craft_config_set_string_list(w->config, "server.mods.paths", paths, NULL);
	craft_config_set_string_list(w->config, "server.mods.disabled", disabled, NULL);
	w->blocks = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->blocks, NULL, NULL);
	start(w);
}

static void
world_teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	if (w->bot != NULL)
		stop(w);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->blocks);
	bot_rm_rf(w->dir);
	g_free(w->dir);
	g_free(w->mods);
}

#define ITEM(name) craft_item_registry_lookup(w->items, (name))

static void
command(
	World       *w,
	const gchar *line
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 150);
}

/* the slot holding @item, -1 */
static gint
slot_with(
	Bot     *b,
	guint16  item
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(b->inv); i++)
		if (b->inv[i].item == item && b->inv[i].count > 0)
			return (gint)i;
	return -1;
}

static void
take(
	Bot   *b,
	guint  slot,
	guint  button
){
	guint before = b->inv_updates;

	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_GRID_TAKE, "(uu)", slot, button));
	BOT_WAIT(b, b->inv_updates > before);
}

static void
put(
	Bot      *b,
	guint     where,
	guint     grid,
	gint      x,
	gint      y,
	gboolean  rot
){
	guint before = b->inv_updates;

	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_GRID_PUT, "(uuiib)", where, grid, x, y, rot));
	BOT_WAIT(b, b->inv_updates > before);
	bot_pump(b, 60);
}

/* a stack straight onto the cursor (creative), then back to survival */
static void
on_cursor(
	World       *w,
	const gchar *item,
	guint        count
){
	Bot *b = w->bot;

	command(w, "/gamemode creative");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CREATIVE_SET, "(uqq)", 100u, ITEM(item), (guint16)count));
	BOT_WAIT(b, b->cursor.item == ITEM(item));
	command(w, "/gamemode survival");
}

/*
 * the toolbar (0.119): what is of use in the hand gets a key by itself and a
 * lump of coal makes room for it; a stack is put on a key and comes off again,
 * staying where it lies; and food is eaten out of the bag, without the hand
 */
static void
test_toolbar(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint16 torch = ITEM("torch");
	guint16 bread = ITEM("bread");
	guint16 coal = ITEM("coal");
	guint held;
	gint s;
	guint i;

	(void)data;
	on_cursor(w, "hiking_backpack", 1);
	put(b, PUT_GEAR, 1, 0, 0, FALSE);
	BOT_WAIT(b, b->grid_gear[1].item == ITEM("hiking_backpack"));
	/* 1. five sorts of material on the keys, then torches: one of them goes */
	{
		static const gchar *const stuff[] = { "coal", "stick", "leather", "raw_iron", "raw_copper", "raw_tin", "paper", "feather", "flint" };

		for (i = 0; i < G_N_ELEMENTS(stuff); i++)
		{
			g_autofree gchar *line = g_strdup_printf("/give Hero %s 3", stuff[i]);

			command(w, line);
		}
		BOT_WAIT(b, bot_count(b, ITEM("flint")) == 3);
	}
	command(w, "/give Hero torch 4");
	BOT_WAIT(b, bot_count(b, torch) == 4);
	s = slot_with(b, torch);
	g_assert_cmpint(s, >=, 4);
	g_assert_cmpint(s, <, 9);
	g_assert_cmpuint(b->grid_where[s], !=, 0);
	g_assert_cmpuint(bot_count(b, coal), ==, 3);
	command(w, "/give Hero bed 1");
	BOT_WAIT(b, bot_count(b, ITEM("bed")) == 1);
	g_assert_cmpint(slot_with(b, ITEM("bed")), <, 9);
	/* 2. off the key, and it lies where it lay */
	s = slot_with(b, torch);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_GRID_QUICK, "(uu)", (guint)s, (guint)s));
	BOT_WAIT(b, slot_with(b, torch) >= 9);
	/* 3. from the cursor onto key 7: what was there keeps its place in the bag */
	take(b, (guint)slot_with(b, torch), 0);
	g_assert_cmpuint(b->cursor.item, ==, torch);
	{
		guint16 was = b->inv[6].item;
		guint n = (was != 0) ? bot_count(b, was) : 0;

		put(b, PUT_TOOLBAR, 2, 0, 0, FALSE);
		BOT_WAIT(b, b->inv[6].item == torch);
		g_assert_true(craft_item_stack_is_empty(&b->cursor));
		if (was != 0)
			g_assert_cmpuint(bot_count(b, was), ==, n);
	}
	/* a key that is none */
	on_cursor(w, "apple", 1);
	put(b, PUT_TOOLBAR, 5, 0, 0, FALSE);
	g_assert_cmpuint(b->cursor.item, ==, ITEM("apple"));
	put(b, PUT_DROP, 0, 0, 0, FALSE);
	/* 4. eaten out of the bag, with something else in the hand */
	command(w, "/give Hero bread 2");
	BOT_WAIT(b, bot_count(b, bread) >= 2);
	held = b->inv[0].item;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_USE, "(u)", (guint)slot_with(b, bread)));
	BOT_WAIT(b, bot_chat_contains(b, "You are not hungry."));
	g_assert_cmpuint(bot_count(b, bread), ==, 2);
	{
		GHashTableIter iter;
		gpointer v;

		g_hash_table_iter_init(&iter, w->server->sessions);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			((CraftSession *)v)->food = 8.0;
	}
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_USE, "(u)", (guint)slot_with(b, bread)));
	BOT_WAIT(b, bot_count(b, bread) == 1 && b->food > 8.0);
	g_assert_cmpuint(b->inv[0].item, ==, held);
	/* not coal, not a slot that is none */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_USE, "(u)", (guint)slot_with(b, coal)));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_USE, "(u)", 4000000000u));
	bot_pump(b, 200);
	g_assert_cmpuint(bot_count(b, coal), ==, 3);
	/* 5. a hat is put on from there */
	command(w, "/give Hero wool_hat 1");
	BOT_WAIT(b, bot_count(b, ITEM("wool_hat")) == 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_USE, "(u)", (guint)slot_with(b, ITEM("wool_hat"))));
	BOT_WAIT(b, slot_with(b, ITEM("wool_hat")) < 0);
}

/*
 * pockets, overflow, the secure container given, weapon slots, wearing a
 * backpack (its grid), turning, stacking, quick slots, taking the
 * backpack off with what is in it and on again
 */
static void
test_carrying(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint s;
	guint i;

	(void)data;
	/* 1. the secure container the mode gives */
	g_assert_true(b->grid_on);
	BOT_WAIT(b, b->grid_gear[2].item == ITEM("gamma_container"));
	g_assert_cmpuint(b->grid_gear[0].item, ==, 0);
	g_assert_cmpuint(b->grid_gear[1].item, ==, 0);

	/* 2. pockets: four 1×1; a fifth stack has no room and falls */
	command(w, "/give Hero dirt 1");
	command(w, "/give Hero cobblestone 1");
	command(w, "/give Hero stick 1");
	command(w, "/give Hero coal 1");
	BOT_WAIT(b, bot_count(b, ITEM("coal")) == 1);
	for (i = 0; i < G_N_ELEMENTS(b->inv); i++)
		if (b->inv[i].count > 0)
			g_assert_cmpuint(b->grid_where[i], ==, AT_POCKETS);
	command(w, "/give Hero glass 1");
	bot_pump(b, 300);
	g_assert_cmpuint(bot_count(b, ITEM("glass")), ==, 0);
	BOT_WAIT(b, bot_chat_contains(b, "No room: it fell at your feet."));
	/* (0.71) it stays there: not picked up and dropped again for ever */
	bot_pump(b, 2500);
	for (i = 0, s = 0; i < b->chat->len; i++)
		s += strstr(g_ptr_array_index(b->chat, i), "No room") != NULL;
	g_assert_cmpint(s, ==, 1);
	g_assert_cmpuint(bot_count(b, ITEM("glass")), ==, 0);

	/* 3. a backpack worn: its grid takes the rest */
	on_cursor(w, "daypack", 1);
	put(b, PUT_GEAR, 1, 0, 0, FALSE);
	BOT_WAIT(b, b->grid_gear[1].item == ITEM("daypack"));
	g_assert_true(craft_item_stack_is_empty(&b->cursor));
	command(w, "/give Hero bread 5");
	BOT_WAIT(b, bot_count(b, ITEM("bread")) == 5);
	s = slot_with(b, ITEM("bread"));
	g_assert_cmpuint(b->grid_where[s], ==, AT_BACKPACK);

	/* 4. weapon slots take only their kind: a machete in melee, not bread */
	on_cursor(w, "machete", 1);
	put(b, AT_WEAPON, 2, 0, 0, FALSE);      /* the holster: guns only */
	g_assert_cmpuint(b->cursor.item, ==, ITEM("machete"));
	put(b, AT_WEAPON, 3, 0, 0, FALSE);
	BOT_WAIT(b, b->inv[3].item == ITEM("machete"));

	/* 5. a tall item turned on its side: a fire axe (1×3) across the backpack */
	on_cursor(w, "fire_axe", 1);
	put(b, AT_BACKPACK, 0, 0, 3, TRUE);
	s = slot_with(b, ITEM("fire_axe"));
	g_assert_cmpint(s, >=, 0);
	g_assert_true(b->grid_rot[s]);
	g_assert_cmpuint(b->grid_cell[s][2], ==, 3);
	/* upright it would not fit there (row 3 of 4): refused, the cursor keeps it */
	take(b, (guint)s, 0);
	put(b, AT_BACKPACK, 0, 0, 3, FALSE);
	g_assert_cmpuint(b->cursor.item, ==, ITEM("fire_axe"));
	put(b, AT_BACKPACK, 0, 3, 0, FALSE);
	g_assert_true(craft_item_stack_is_empty(&b->cursor));

	/* 6. stacking onto the same item: 3 more bread on the bread */
	on_cursor(w, "bread", 3);
	s = slot_with(b, ITEM("bread"));
	put(b, AT_BACKPACK, b->grid_cell[s][0], b->grid_cell[s][1], b->grid_cell[s][2], FALSE);
	BOT_WAIT(b, bot_count(b, ITEM("bread")) == 8);

	/* 7. bound to quick slot 5 (slot 4), still in the backpack */
	s = slot_with(b, ITEM("bread"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_GRID_QUICK, "(uu)", (guint)s, 4u));
	BOT_WAIT(b, b->inv[4].item == ITEM("bread"));
	g_assert_cmpuint(b->grid_where[4], ==, AT_BACKPACK);

	/* 8. the backpack off: its things go with it (stored), the bread too */
	take(b, 101, 0);
	g_assert_cmpuint(b->cursor.item, ==, ITEM("daypack"));
	g_assert_cmpuint(b->cursor.data, !=, 0);
	g_assert_cmpuint(bot_count(b, ITEM("bread")), ==, 0);
	g_assert_cmpuint(craft_grid_store_count(w->server, b->cursor.data), ==, 3);   /* bread, the axe, the glass picked up */
	/* a backpack with things in it is not folded into the pockets */
	put(b, AT_POCKETS, 0, 0, 0, FALSE);
	g_assert_cmpuint(b->cursor.item, ==, ITEM("daypack"));
	/* worn again: they come back, the store entry used up */
	{
		guint32 id = b->cursor.data;

		put(b, PUT_GEAR, 1, 0, 0, FALSE);
		BOT_WAIT(b, bot_count(b, ITEM("bread")) == 8);
		g_assert_cmpuint(bot_count(b, ITEM("fire_axe")), ==, 1);
		g_assert_cmpuint(craft_grid_store_count(w->server, id), ==, 0);
	}

	/* 9. the secure container keeps things too: dirt from a pocket into it */
	s = slot_with(b, ITEM("dirt"));
	take(b, (guint)s, 0);
	put(b, AT_SECURE, 0, 1, 1, FALSE);
	s = slot_with(b, ITEM("dirt"));
	g_assert_cmpuint(b->grid_where[s], ==, AT_SECURE);

	/* 10. a case: an ammo case in the backpack, opened, rounds in, bread refused */
	on_cursor(w, "ammo_case", 1);
	/* a free 2×2: the bread and glass sit top left, the axe down the right column */
	put(b, AT_BACKPACK, 0, 1, 2, FALSE);
	s = slot_with(b, ITEM("ammo_case"));
	g_assert_cmpint(s, >=, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_GRID_OPEN, "(i)", s));
	BOT_WAIT(b, b->open_case == s);
	on_cursor(w, "round_9mm_fmj", 20);
	put(b, PUT_CASE, 0, 0, 0, FALSE);
	BOT_WAIT(b, b->case_items == 1);
	on_cursor(w, "apple", 1);
	put(b, PUT_CASE, 0, 1, 0, FALSE);
	g_assert_cmpuint(b->cursor.item, ==, ITEM("apple"));
	g_assert_cmpuint(b->case_items, ==, 1);
	/* the rounds back out */
	command(w, "/gamemode creative");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CREATIVE_SET, "(uqq)", 100u, 0, 0));
	command(w, "/gamemode survival");
	take(b, 200, 0);
	g_assert_cmpuint(b->cursor.item, ==, ITEM("round_9mm_fmj"));
	g_assert_cmpuint(b->cursor.count, ==, 20);
	BOT_WAIT(b, b->case_items == 0);

	/* 12. shift-moving into an open furnace keeps its slot rules: bread (not
	 * smeltable, not fuel) is refused, coal goes to the fuel slot, never the
	 * output (the security review's fix, CWE-863) */
	{
		gint fx = (gint)floor(b->spawn[0]) + 2;
		gint fz = (gint)floor(b->spawn[2]) + 2;
		guint k;
		gint bs;
		gint cs;

		command(w, "/gamemode creative");
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", fx, 65, fz, ITEM("furnace")));
		BOT_WAIT(b, bot_block(b, fx, 65, fz) == (gint)ITEM("furnace"));
		command(w, "/gamemode survival");
		command(w, "/give Hero bread 3");
		command(w, "/give Hero coal 4");
		BOT_WAIT(b, slot_with(b, ITEM("bread")) >= 0 && slot_with(b, ITEM("coal")) >= 0);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", fx, 65, fz));
		BOT_WAIT(b, g_strcmp0(b->container_kind, "furnace") == 0);
		bs = slot_with(b, ITEM("bread"));
		take(b, (guint)bs, 2);   /* shift */
		bot_pump(b, 150);
		g_assert_cmpint(slot_with(b, ITEM("bread")), >=, 0);
		for (k = 0; k < 3; k++)
			g_assert_cmpuint(b->container[k].item, !=, ITEM("bread"));
		cs = slot_with(b, ITEM("coal"));
		take(b, (guint)cs, 2);
		BOT_WAIT(b, slot_with(b, ITEM("coal")) < 0);
		g_assert_cmpuint(b->container[2].item, !=, ITEM("coal"));   /* never the output */
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
		bot_pump(b, 60);
	}

	/* 11. classic clicks on a grid player's own slots do nothing */
	{
		CraftItemStack before = b->inv[3];

		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 3u, 0u));
		bot_pump(b, 200);
		g_assert_cmpuint(b->inv[3].item, ==, before.item);
	}
}

/*
 * death leaves a body: everything but the melee weapon and the secure
 * container's; the owner is told where it is; anyone loots it; empty, it
 * goes.  Restarted, the body and the worn gear are all still there.
 */
static void
test_body(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint s;
	guint i;
	gdouble died_at[3];

	(void)data;
	BOT_WAIT(b, b->grid_gear[2].item == ITEM("gamma_container"));
	on_cursor(w, "daypack", 1);
	put(b, PUT_GEAR, 1, 0, 0, FALSE);
	on_cursor(w, "machete", 1);
	put(b, AT_WEAPON, 3, 0, 0, FALSE);
	command(w, "/give Hero bread 6");
	command(w, "/give Hero coal 3");
	BOT_WAIT(b, bot_count(b, ITEM("bread")) == 6 && bot_count(b, ITEM("coal")) == 3);
	/* the coal into the secure container */
	s = slot_with(b, ITEM("coal"));
	take(b, (guint)s, 0);
	put(b, AT_SECURE, 0, 0, 0, FALSE);

	/* 1. dead: a body with the backpack (and the bread in it) */
	died_at[0] = b->spawn[0];
	died_at[1] = 65.0;
	died_at[2] = b->spawn[2];
	command(w, "/kill");
	BOT_WAIT(b, b->dead);
	BOT_WAIT(b, bot_count_kind(b, "body") == 1);
	BOT_WAIT(b, bot_chat_contains(b, "Your body lies where you fell"));
	g_assert_cmpuint(bot_count(b, ITEM("machete")), ==, 1);   /* kept */
	g_assert_cmpuint(bot_count(b, ITEM("coal")), ==, 3);      /* kept, secure */
	g_assert_cmpuint(bot_count(b, ITEM("bread")), ==, 0);
	g_assert_cmpuint(b->grid_gear[1].item, ==, 0);            /* the backpack is on the body */
	g_assert_cmpuint(b->grid_gear[2].item, ==, ITEM("gamma_container"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	BOT_WAIT(b, !b->dead);
	/* 2. told where it lies */
	BOT_WAIT(b, b->bodies_packets > 0 && b->body_marks == 1);
	g_assert_cmpfloat(fabs(b->body_mark[0] - died_at[0]), <, 2.0);

	/* 3. restarted: the body is still there, and the secure container's coal */
	stop(w);
	start(w);
	b = w->bot;
	BOT_WAIT(b, b->grid_gear[2].item == ITEM("gamma_container"));
	g_assert_cmpuint(bot_count(b, ITEM("coal")), ==, 3);
	BOT_WAIT(b, bot_count_kind(b, "body") == 1);

	/* 4. looted: open it, shift every stack into the grids (the backpack first) */
	{
		GHashTableIter iter;
		gpointer k;
		gpointer v;
		guint id = 0;

		g_hash_table_iter_init(&iter, b->entities);
		while (g_hash_table_iter_next(&iter, &k, &v))
			if (g_strcmp0(v, "body") == 0)
				id = GPOINTER_TO_UINT(k);
		g_assert_cmpuint(id, !=, 0);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, FALSE));
		BOT_WAIT(b, b->container[0].item == ITEM("daypack"));
	}
	/* the backpack onto the back: take it from the body to the cursor, then wear it */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u, 0u));
	BOT_WAIT(b, b->cursor.item == ITEM("daypack"));
	put(b, PUT_GEAR, 1, 0, 0, FALSE);
	BOT_WAIT(b, b->grid_gear[1].item == ITEM("daypack"));
	/* the rest (the bread was in the pockets) shift-clicked back; the body, empty, goes */
	for (i = 0; i < 4; i++)
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + i, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, bot_count(b, ITEM("bread")) == 6);
	BOT_WAIT(b, bot_count_kind(b, "body") == 0);
}

/*
 * a backpack that goes straight onto the back, out of a body with a
 * shift-click and from the ground, brings what is in it (0.97)
 */
static void
test_bag_brings_contents(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint id = 0;

	(void)data;
	BOT_WAIT(b, b->grid_gear[2].item == ITEM("gamma_container"));
	on_cursor(w, "daypack", 1);
	put(b, PUT_GEAR, 1, 0, 0, FALSE);
	command(w, "/give Hero bread 6");
	BOT_WAIT(b, bot_count(b, ITEM("bread")) == 6);
	take(b, (guint)slot_with(b, ITEM("bread")), 0);
	put(b, AT_BACKPACK, 0, 0, 0, FALSE);
	command(w, "/kill");
	BOT_WAIT(b, b->dead);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	BOT_WAIT(b, !b->dead);
	BOT_WAIT(b, bot_count_kind(b, "body") == 1);
	g_assert_cmpuint(bot_count(b, ITEM("bread")), ==, 0);
	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (g_strcmp0(v, "body") == 0)
			id = GPOINTER_TO_UINT(k);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, FALSE));
	BOT_WAIT(b, b->container[0].item == ITEM("daypack"));
	/* 1. out of the body */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->grid_gear[1].item == ITEM("daypack"));
	BOT_WAIT(b, bot_count(b, ITEM("bread")) == 6);
	g_assert_cmpuint(b->grid_where[slot_with(b, ITEM("bread"))], ==, AT_BACKPACK);
	/* 2. off, onto the ground, and picked up again */
	take(b, 101u, 0);
	BOT_WAIT(b, b->cursor.item == ITEM("daypack"));
	g_assert_cmpuint(bot_count(b, ITEM("bread")), ==, 0);
	put(b, PUT_DROP, 0, 0, 0, FALSE);
	BOT_WAIT(b, b->cursor.item == 0);
	/* (not while they stand by it: what one throws away does not come back,
	 * until one has stepped away from it) */
	{
		const gdouble *at = NULL;

		bot_pump(b, 800);
		g_hash_table_iter_init(&iter, b->entities);
		while (g_hash_table_iter_next(&iter, &k, &v))
			if (g_strcmp0(v, "item") == 0)
				at = g_hash_table_lookup(b->entity_pos, k);
		g_assert_nonnull(at);
		{
			g_autofree gchar *there = g_strdup_printf("/tp %.2f 65 %.2f", at[0] + 0.5, at[2]);
			g_autofree gchar *away = g_strdup_printf("/tp %.2f 65 %.2f", at[0] + 6.0, at[2]);

			command(w, away);
			bot_pump(b, 300);
			g_assert_cmpuint(b->grid_gear[1].item, ==, 0);
			command(w, there);
		}
	}
	BOT_WAIT(b, b->grid_gear[1].item == ITEM("daypack"));
	BOT_WAIT(b, bot_count(b, ITEM("bread")) == 6);
}

/* a crowbar fits into no pocket: it changes places with the knife one has;
 * and the knife does not with the crowbar (0.97) */
static void
test_better_weapon(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = (gint)floor(b->spawn[0]) + 2;
	gint z = (gint)floor(b->spawn[2]);
	g_autofree gchar *fill = g_strdup_printf("/fill %d 65 %d %d 65 %d chest", x, z, x, z);
	g_autofree gchar *put_crowbar = g_strdup_printf("/put %d 65 %d crowbar 1", x, z);

	(void)data;
	on_cursor(w, "pocket_knife", 1);
	put(b, AT_WEAPON, 3, 0, 0, FALSE);
	BOT_WAIT(b, b->inv[3].item == ITEM("pocket_knife"));
	command(w, fill);
	BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)ITEM("chest"));
	command(w, put_crowbar);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, 65, z));
	BOT_WAIT(b, b->container[0].item == ITEM("crowbar"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->inv[3].item == ITEM("crowbar") && b->container[0].item == ITEM("pocket_knife"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u, (guint)CRAFT_CLICK_SHIFT));
	bot_pump(b, 300);
	g_assert_cmpuint(b->inv[3].item, ==, ITEM("crowbar"));
	g_assert_cmpuint(bot_count(b, ITEM("crowbar")), ==, 1);
}

/* (0.128) what /Take all/ leaves for want of room is named, not "the rest" */
static void
test_left_named(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = (gint)floor(b->spawn[0]) + 2;
	gint z = (gint)floor(b->spawn[2]);
	guint i;

	(void)data;
	command(w, "/give Hero dirt 2560");
	bot_pump(b, 300);
	{
		g_autofree gchar *fill = g_strdup_printf("/fill %d 65 %d %d 65 %d chest", x, z, x, z);
		g_autofree gchar *first = g_strdup_printf("/put %d 65 %d car_battery 1", x, z);
		g_autofree gchar *second = g_strdup_printf("/put %d 65 %d wool_hat 1", x, z);
		g_autofree gchar *third = g_strdup_printf("/put %d 65 %d car_battery 1", x, z);

		command(w, fill);
		BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)ITEM("chest"));
		command(w, first);
		command(w, second);
		command(w, third);
	}
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, 65, z));
	BOT_WAIT(b, b->container[2].item == ITEM("car_battery"));
	for (i = 0; i < 3; i++)
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + i, (guint)CRAFT_CLICK_SHIFT));
	/* (the hat goes on the head; a battery is named once) */
	BOT_WAIT(b, bot_chat_contains(b, "No room for: Car battery (2x2, for a bigger bag)") || bot_chat_contains(b, "No room for: Car Battery (2x2, for a bigger bag)"));
	g_assert_false(bot_chat_contains(b, "bag), "));
	g_assert_cmpuint(b->container[0].item, ==, ITEM("car_battery"));
}

/* gives something that has no room, and waits until the player is told that
 * this one, not one before it, fell at their feet */
static void
give_and_fall(
	World       *w,
	const gchar *give
){
	Bot *b = w->bot;
	guint said = b->chat->len;
	gboolean fell = FALSE;
	gint64 until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	guint i;

	command(w, give);
	while (!fell && g_get_monotonic_time() < until)
	{
		bot_pump(b, 50);
		for (i = said; i < b->chat->len; i++)
			fell |= strstr(g_ptr_array_index(b->chat, i), "it fell at your feet") != NULL;
	}
	g_assert_true(fell);
}

/*
 * without a backpack a pickaxe fits nowhere but where the pocket knife is
 * (0.97): the knife goes into a pocket; with no room for the knife either
 * the pickaxe falls, as before
 */
static void
test_pickaxe_without_bag(
	World         *w,
	gconstpointer  data
){
	static const gchar *const small[] = { "dirt", "cobblestone", "stick", "coal" };
	Bot *b = w->bot;
	guint i;

	(void)data;
	on_cursor(w, "pocket_knife", 1);
	put(b, AT_WEAPON, 3, 0, 0, FALSE);
	BOT_WAIT(b, b->inv[3].item == ITEM("pocket_knife"));
	/* (one over the back, where the first goes since 0.122) */
	command(w, "/give Hero iron_shovel 1");
	BOT_WAIT(b, b->inv[1].item == ITEM("iron_shovel"));
	command(w, "/give Hero stone_pickaxe 1");
	BOT_WAIT(b, b->inv[3].item == ITEM("stone_pickaxe"));
	g_assert_cmpuint(bot_count(b, ITEM("pocket_knife")), ==, 1);
	g_assert_cmpuint(bot_count_kind(b, "item"), ==, 0);
	/* a second one is no smaller than the first: it falls */
	command(w, "/give Hero iron_pickaxe 1");
	BOT_WAIT(b, bot_count_kind(b, "item") == 1);
	g_assert_cmpuint(b->inv[3].item, ==, ITEM("stone_pickaxe"));
	g_assert_cmpuint(bot_count(b, ITEM("pocket_knife")), ==, 1);
	/* the knife back in its slot, the pockets full: neither has room (away from
	 * what lies about, which would go into the empty slot) */
	command(w, "/tp Hero ~40 ~ ~");
	bot_pump(b, 1500);
	take(b, 3, 0);
	put(b, PUT_DROP, 0, 0, 0, FALSE);
	command(w, "/tp Hero ~40 ~ ~");
	bot_pump(b, 1500);
	take(b, (guint)slot_with(b, ITEM("pocket_knife")), 0);
	put(b, AT_WEAPON, 3, 0, 0, FALSE);
	BOT_WAIT(b, b->inv[3].item == ITEM("pocket_knife"));
	for (i = 0; i < G_N_ELEMENTS(small); i++)
	{
		g_autofree gchar *give = g_strdup_printf("/give Hero %s 1", small[i]);

		command(w, give);
		BOT_WAIT(b, bot_count(b, ITEM(small[i])) == 1);
	}
	give_and_fall(w, "/give Hero wooden_pickaxe 1");
	g_assert_cmpuint(b->inv[3].item, ==, ITEM("pocket_knife"));
	g_assert_cmpuint(bot_count(b, ITEM("wooden_pickaxe")), ==, 0);
	/* a crowbar is worth more than a wooden pickaxe: it stays, room or not */
	command(w, "/tp Hero ~40 ~ ~");
	bot_pump(b, 1500);
	take(b, (guint)slot_with(b, ITEM("dirt")), 0);
	put(b, PUT_DROP, 0, 0, 0, FALSE);
	take(b, 3, 0);
	put(b, PUT_DROP, 0, 0, 0, FALSE);
	command(w, "/tp Hero ~40 ~ ~");
	bot_pump(b, 1500);
	on_cursor(w, "crowbar", 1);
	put(b, AT_WEAPON, 3, 0, 0, FALSE);
	BOT_WAIT(b, b->inv[3].item == ITEM("crowbar"));
	on_cursor(w, "daypack", 1);
	put(b, PUT_GEAR, 1, 0, 0, FALSE);
	BOT_WAIT(b, b->grid_gear[1].item == ITEM("daypack"));
	/* two pickaxes fill the pack but for a row: the crowbar would fit there */
	command(w, "/give Hero wooden_pickaxe 1");
	command(w, "/give Hero wooden_pickaxe 1");
	BOT_WAIT(b, bot_count(b, ITEM("wooden_pickaxe")) == 2);
	give_and_fall(w, "/give Hero wooden_pickaxe 1");
	g_assert_cmpuint(b->inv[3].item, ==, ITEM("crowbar"));
	g_assert_cmpuint(bot_count(b, ITEM("wooden_pickaxe")), ==, 2);
}

/* what one throws away at one's feet stays there (0.97): beside a wall it
 * came back into the pockets half a second later */
static void
test_thrown_stays(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	g_autofree gchar *walls = g_strdup_printf("/fill %d 65 %d %d 67 %d stone", (gint)floor(b->spawn[0]) - 1, (gint)floor(b->spawn[2]) - 1,
	                                          (gint)floor(b->spawn[0]) + 1, (gint)floor(b->spawn[2]) + 1);
	g_autofree gchar *inside = g_strdup_printf("/fill %d 65 %d %d 66 %d air", (gint)floor(b->spawn[0]), (gint)floor(b->spawn[2]),
	                                           (gint)floor(b->spawn[0]), (gint)floor(b->spawn[2]));

	(void)data;
	command(w, "/give Hero bread 6");
	BOT_WAIT(b, bot_count(b, ITEM("bread")) == 6);
	command(w, walls);
	command(w, inside);
	take(b, (guint)slot_with(b, ITEM("bread")), 0);
	BOT_WAIT(b, b->cursor.item == ITEM("bread"));
	put(b, PUT_DROP, 0, 0, 0, FALSE);
	BOT_WAIT(b, b->cursor.item == 0);
	bot_pump(b, 2500);
	g_assert_cmpuint(bot_count(b, ITEM("bread")), ==, 0);
}

/* the first thing lying about, 0 for none */
static guint
item_lying(
	Bot *b
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (g_strcmp0(v, "item") == 0)
			return GPOINTER_TO_UINT(k);
	return 0;
}

/*
 * free cells here and there are made one place (0.97): by T, which also puts
 * half stacks together, and by itself before something falls at one's feet
 */
static void
test_tidy(
	World         *w,
	gconstpointer  data
){
	static const gchar *const small[] = { "dirt", "cobblestone", "stick", "coal" };
	Bot *b = w->bot;
	guint stacks = 0;
	guint i;

	(void)data;
	on_cursor(w, "daypack", 1);
	put(b, PUT_GEAR, 1, 0, 0, FALSE);
	BOT_WAIT(b, b->grid_gear[1].item == ITEM("daypack"));
	/* the pockets are full */
	for (i = 0; i < G_N_ELEMENTS(small); i++)
	{
		g_autofree gchar *give = g_strdup_printf("/give Hero %s 1", small[i]);

		command(w, give);
		BOT_WAIT(b, bot_count(b, ITEM(small[i])) == 1);
	}
	/* 1. T: two half stacks are one */
	on_cursor(w, "glass", 3);
	put(b, AT_BACKPACK, 0, 1, 1, FALSE);
	on_cursor(w, "glass", 2);
	put(b, AT_BACKPACK, 0, 2, 2, FALSE);
	g_assert_cmpuint(bot_count(b, ITEM("glass")), ==, 5);
	{
		guint before = b->inv_updates;

		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_GRID_OPEN, "(i)", CRAFT_GRID_TIDY));
		BOT_WAIT(b, b->inv_updates > before);
	}
	for (i = 0; i < G_N_ELEMENTS(b->inv); i++)
		stacks += (b->inv[i].item == ITEM("glass") && b->inv[i].count > 0) ? 1 : 0;
	g_assert_cmpuint(stacks, ==, 1);
	g_assert_cmpuint(bot_count(b, ITEM("glass")), ==, 5);
	/* 2. two single things in the middle of a pack of four by four leave no
	 * room for a pickaxe, two by three, though fourteen cells are free */
	take(b, (guint)slot_with(b, ITEM("glass")), 0);
	put(b, AT_BACKPACK, 0, 1, 1, FALSE);
	on_cursor(w, "torch", 2);
	put(b, AT_BACKPACK, 0, 2, 2, FALSE);
	command(w, "/give Hero wooden_pickaxe 1");
	BOT_WAIT(b, bot_count(b, ITEM("wooden_pickaxe")) == 1);
	command(w, "/give Hero iron_pickaxe 1");
	BOT_WAIT(b, bot_count(b, ITEM("iron_pickaxe")) == 1);
	bot_pump(b, 500);
	g_assert_cmpuint(bot_count_kind(b, "item"), ==, 0);
	g_assert_cmpuint(bot_count(b, ITEM("glass")), ==, 5);
	g_assert_cmpuint(bot_count(b, ITEM("torch")), ==, 2);
	/* 2b. the same for what lies on the ground: thrown away, the two things
	 * back in the middle, and picked up again on coming back to it */
	take(b, (guint)slot_with(b, ITEM("iron_pickaxe")), 0);
	put(b, PUT_DROP, 0, 0, 0, FALSE);
	BOT_WAIT(b, bot_count_kind(b, "item") == 1);
	take(b, (guint)slot_with(b, ITEM("glass")), 0);
	put(b, AT_BACKPACK, 0, 1, 1, FALSE);
	take(b, (guint)slot_with(b, ITEM("torch")), 0);
	put(b, AT_BACKPACK, 0, 2, 2, FALSE);
	g_assert_cmpuint(bot_count(b, ITEM("iron_pickaxe")), ==, 0);
	{
		gdouble at[3];

		memcpy(at, g_hash_table_lookup(b->entity_pos, GUINT_TO_POINTER(item_lying(b))), sizeof(at));
		command(w, "/tp Hero ~12 ~ ~");
		bot_pump(b, 1200);
		{
			g_autofree gchar *back = g_strdup_printf("/tp Hero %.2f %.2f %.2f", at[0], at[1], at[2]);

			command(w, back);
		}
	}
	BOT_WAIT(b, bot_count(b, ITEM("iron_pickaxe")) == 1);
	g_assert_cmpuint(bot_count(b, ITEM("glass")), ==, 5);
	g_assert_cmpuint(bot_count(b, ITEM("torch")), ==, 2);
	/* 3. and what really has no room falls, as before */
	for (i = 0; i < 4; i++)
		command(w, "/give Hero iron_pickaxe 1");
	BOT_WAIT(b, bot_count_kind(b, "item") >= 1);
	/* (0.130: one of them may have the place of the wooden one over the back) */
	g_assert_cmpuint(bot_count(b, ITEM("iron_pickaxe")) + bot_count(b, ITEM("wooden_pickaxe")), <=, 4);
	g_assert_cmpuint(bot_count(b, ITEM("glass")), ==, 5);
}

/*
 * who comes back with a rig on (a respawn kit's) finds what was in the one
 * they died with laid out on their body (0.97): it was hidden in there, and
 * could not be had
 */
static void
test_body_laid_out(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint id = 0;
	guint i;

	(void)data;
	BOT_WAIT(b, b->grid_gear[2].item == ITEM("gamma_container"));
	on_cursor(w, "daypack", 1);
	put(b, PUT_GEAR, 1, 0, 0, FALSE);
	BOT_WAIT(b, b->grid_gear[1].item == ITEM("daypack"));
	command(w, "/give Hero bread 6");
	BOT_WAIT(b, bot_count(b, ITEM("bread")) == 6);
	i = (guint)slot_with(b, ITEM("bread"));
	take(b, i, 0);
	put(b, AT_BACKPACK, 0, 0, 0, FALSE);
	command(w, "/kill");
	BOT_WAIT(b, b->dead);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	BOT_WAIT(b, !b->dead);
	on_cursor(w, "daypack", 1);
	put(b, PUT_GEAR, 1, 0, 0, FALSE);
	BOT_WAIT(b, b->grid_gear[1].item == ITEM("daypack"));
	BOT_WAIT(b, bot_count_kind(b, "body") == 1);
	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (g_strcmp0(v, "body") == 0)
			id = GPOINTER_TO_UINT(k);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, FALSE));
	BOT_WAIT(b, b->container[0].item == ITEM("daypack") && b->container[1].item == ITEM("bread"));
	g_assert_cmpuint(b->container[1].count, ==, 6);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 201u, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, bot_count(b, ITEM("bread")) == 6);
	/* and there is no more in the old one: it is not doubled */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, FALSE));
	bot_pump(b, 300);
	g_assert_cmpuint(b->container[1].item, ==, 0);
	g_assert_cmpuint(bot_count(b, ITEM("bread")), ==, 6);
}

/* a body with nothing on it but a rig like the one its owner wears goes when
 * they look into it (0.122); that of somebody else, or with a loaf on it, stays */
static void
test_spare_rig(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint id = 0;

	(void)data;
	on_cursor(w, "chest_rig", 1);
	put(b, PUT_GEAR, 0, 0, 0, FALSE);
	BOT_WAIT(b, b->grid_gear[0].item == ITEM("chest_rig"));
	command(w, "/give Hero bread 2");
	BOT_WAIT(b, bot_count(b, ITEM("bread")) == 2);
	command(w, "/kill");
	BOT_WAIT(b, b->dead);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	BOT_WAIT(b, !b->dead);
	on_cursor(w, "chest_rig", 1);
	put(b, PUT_GEAR, 0, 0, 0, FALSE);
	BOT_WAIT(b, b->grid_gear[0].item == ITEM("chest_rig"));
	BOT_WAIT(b, bot_count_kind(b, "body") == 1);
	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (g_strcmp0(v, "body") == 0)
			id = GPOINTER_TO_UINT(k);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, FALSE));
	BOT_WAIT(b, b->container[0].item == ITEM("bread") || b->container[1].item == ITEM("bread"));
	g_assert_cmpint(bot_count_kind(b, "body"), ==, 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (b->container[0].item == ITEM("bread")) ? 200u : 201u, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, bot_count(b, ITEM("bread")) == 2);
	BOT_WAIT(b, bot_count_kind(b, "body") == 0);
	g_assert_cmpuint(b->grid_gear[0].item, ==, ITEM("chest_rig"));
}

/* with a gun over the back the lesser pickaxe lies in the bag: the better one
 * takes its very place, and one in the secure container is let be (0.133) */
static void
test_better_in_the_bag(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint was;
	gint now;
	guint i;

	(void)data;
	command(w, "/give Hero lever_rifle 1");
	BOT_WAIT(b, b->inv[0].item == ITEM("lever_rifle"));
	command(w, "/give Hero shotgun 1");
	BOT_WAIT(b, b->inv[1].item == ITEM("shotgun"));
	on_cursor(w, "crowbar", 1);
	put(b, AT_WEAPON, 3, 0, 0, FALSE);
	BOT_WAIT(b, b->inv[3].item == ITEM("crowbar"));
	on_cursor(w, "daypack", 1);
	put(b, PUT_GEAR, 1, 0, 0, FALSE);
	BOT_WAIT(b, b->grid_gear[1].item == ITEM("daypack"));
	on_cursor(w, "wooden_pickaxe", 1);
	put(b, AT_BACKPACK, 0, 0, 0, FALSE);
	BOT_WAIT(b, bot_count(b, ITEM("wooden_pickaxe")) == 1);
	/* the rest of the bag full of what does not stack */
	for (i = 0; i < 24 && bot_count_kind(b, "item") == 0; i++)
	{
		command(w, "/give Hero car_battery 1");
		bot_pump(b, 150);
	}
	BOT_WAIT(b, bot_count_kind(b, "item") >= 1);
	g_assert_cmpuint(bot_count(b, ITEM("wooden_pickaxe")), ==, 1);
	was = slot_with(b, ITEM("wooden_pickaxe"));
	command(w, "/give Hero stone_pickaxe 1");
	BOT_WAIT(b, bot_count(b, ITEM("stone_pickaxe")) == 1);
	BOT_WAIT(b, bot_count(b, ITEM("wooden_pickaxe")) == 0);
	now = slot_with(b, ITEM("stone_pickaxe"));
	g_assert_cmpint(now, ==, was);
	g_assert_cmpuint(b->inv[1].item, ==, ITEM("shotgun"));
	BOT_WAIT(b, bot_count_kind(b, "item") >= 2);
}

/* a pickaxe goes over the back, beside whatever is there to fight with, and a
 * second one nowhere; a gun's slots take no crowbar (0.122) */
static void
test_over_the_back(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	on_cursor(w, "crowbar", 1);
	put(b, AT_WEAPON, 1, 0, 0, FALSE);
	bot_pump(b, 300);
	g_assert_cmpuint(b->inv[1].item, ==, 0);
	put(b, AT_WEAPON, 3, 0, 0, FALSE);
	BOT_WAIT(b, b->inv[3].item == ITEM("crowbar"));
	command(w, "/give Hero stone_pickaxe 1");
	BOT_WAIT(b, b->inv[1].item == ITEM("stone_pickaxe"));
	g_assert_cmpuint(b->inv[3].item, ==, ITEM("crowbar"));
	g_assert_cmpuint(bot_count_kind(b, "item"), ==, 0);
	/* (one no better finds no room) */
	give_and_fall(w, "/give Hero wooden_pickaxe 1");
	g_assert_cmpuint(b->inv[1].item, ==, ITEM("stone_pickaxe"));
	/* (0.130) a better one takes its place, and the old one is not lost: it
	 * lies beside the wooden one */
	command(w, "/give Hero iron_pickaxe 1");
	BOT_WAIT(b, b->inv[1].item == ITEM("iron_pickaxe"));
	BOT_WAIT(b, bot_count_kind(b, "item") == 2);
	g_assert_cmpuint(bot_count(b, ITEM("iron_pickaxe")), ==, 1);
	g_assert_cmpuint(bot_count(b, ITEM("stone_pickaxe")), ==, 0);
	/* an axe is no better pickaxe */
	give_and_fall(w, "/give Hero steel_axe 1");
	g_assert_cmpuint(b->inv[1].item, ==, ITEM("iron_pickaxe"));
	g_assert_cmpuint(b->inv[3].item, ==, ITEM("crowbar"));
	/* and a rifle still has the first slot */
	command(w, "/give Hero lever_rifle 1");
	BOT_WAIT(b, b->inv[0].item == ITEM("lever_rifle"));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/grid/gear-table", test_gear_table);
	g_test_add_func("/grid/placing", test_placing);
	g_test_add("/grid/carrying", World, NULL, world_setup, test_carrying, world_teardown);
	g_test_add("/grid/toolbar", World, NULL, world_setup, test_toolbar, world_teardown);
	g_test_add("/grid/body", World, NULL, world_setup, test_body, world_teardown);
	g_test_add("/grid/bag-brings-contents", World, NULL, world_setup, test_bag_brings_contents, world_teardown);
	g_test_add("/grid/better-weapon", World, NULL, world_setup, test_better_weapon, world_teardown);
	g_test_add("/grid/left-named", World, NULL, world_setup, test_left_named, world_teardown);
	g_test_add("/grid/pickaxe-without-bag", World, NULL, world_setup, test_pickaxe_without_bag, world_teardown);
	g_test_add("/grid/better-in-the-bag", World, NULL, world_setup, test_better_in_the_bag, world_teardown);
	g_test_add("/grid/over-the-back", World, NULL, world_setup, test_over_the_back, world_teardown);
	g_test_add("/grid/spare-rig", World, NULL, world_setup, test_spare_rig, world_teardown);
	g_test_add("/grid/thrown-stays", World, NULL, world_setup, test_thrown_stays, world_teardown);
	g_test_add("/grid/tidy", World, NULL, world_setup, test_tidy, world_teardown);
	g_test_add("/grid/body-laid-out", World, NULL, world_setup, test_body_laid_out, world_teardown);
	return g_test_run();
}
