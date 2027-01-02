/* test-playthrough.c - each world mode played through once (0.66)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The plan for the two scavenging modes asked for one scripted run each,
 * on the mode's own files and its own generator (the city), not a test
 * mode: a player joins zombie-survival or haul-or-nothing, finds the
 * grid inventory and the secure container on, loots a grocery's shelf,
 * puts something in the secure container, dies, is told where the body
 * lies, respawns with the secure container's contents and the mode's
 * respawn kit, walks back and loots the body.
 */

#include "craft-test-bot.h"

#include <math.h>
#include <string.h>

#define SEED_TEXT "librecraft"

/* the server's where values for GRID_PUT, as a client sends them */
enum { AT_SECURE = 5, PUT_GEAR = 10, PUT_DROP = 13 };

typedef struct
{
	gchar                 *dir;
	CraftConfig           *config;
	CraftServer           *server;
	Bot                   *bot;
	LrgVoxelBlockRegistry *reg;
	CraftItemRegistry     *items;
	CraftWorldGenerator   *gen;
} World;

typedef struct
{
	const gchar *mode;
	const gchar *kit;     /* an item of its respawn kit, besides the knife */
	gboolean     monsters;
} ModeCase;

static const ModeCase zombie_case = { "zombie-survival", "canned_beans", FALSE };
static const ModeCase haul_case = { "haul-or-nothing", "pistol", FALSE };
static const ModeCase below_case = { "zombie-survival", "canned_beans", TRUE };

#define ITEM(name) craft_item_registry_lookup(w->items, (name))

static void
setup(
	World         *w,
	gconstpointer  data
){
	const ModeCase *mc = data;
	g_autoptr(GError) error = NULL;

	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	/* the mode alone: its generator (the city) comes from its file */
	craft_config_set_string(w->config, "server.world.mode", mc->mode, NULL);
	craft_config_set_string(w->config, "server.world.seed", SEED_TEXT, NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.gameplay.spawn_protection", 0, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	/* nothing hunting the bot while it scripts its way through */
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", mc->monsters, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->grid_states > 0);
	w->reg = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->reg, NULL, NULL);
	w->gen = craft_world_generator_new(w->reg, "city3", craft_world_seed_from_string(SEED_TEXT), -256, 511, &error);
	g_assert_no_error(error);
}

static void
teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
	g_object_unref(w->config);
	g_object_unref(w->gen);
	g_object_unref(w->items);
	g_object_unref(w->reg);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

static void
command(
	World       *w,
	const gchar *format,
	...
){
	va_list args;
	g_autofree gchar *line = NULL;

	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 150);
}

/* the nearest place whose city plan names @needle, in rings from 0,0 */
static gboolean
find_place(
	World       *w,
	const gchar *needle,
	gint         reach,
	gint        *out_x,
	gint        *out_z
){
	gint r;

	for (r = 0; r <= reach; r += 2)
	{
		gint x;
		gint z;

		for (x = -r; x <= r; x += 2)
			for (z = -r; z <= r; z += 2)
			{
				g_autofree gchar *what = NULL;

				if (MAX(ABS(x), ABS(z)) != r)
					continue;
				what = craft_world_generator_city_at(w->gen, x, z);
				if (what != NULL && strstr(what, needle) != NULL)
				{
					*out_x = x;
					*out_z = z;
					return TRUE;
				}
			}
	}
	return FALSE;
}

/* a stocked shelf (a loot byte in its state) within 12 blocks of a lot */
static gboolean
find_shelf(
	World *w,
	gint   gx,
	gint   gz,
	gint  *ox,
	gint  *oy,
	gint  *oz
){
	static const gchar *const shelves[] = { "food_shelf", "snack_shelf" };
	gint base = craft_world_generator_surface_height(w->gen, gx, gz);
	guint k;
	gint x;
	gint y;
	gint z;

	for (k = 0; k < G_N_ELEMENTS(shelves); k++)
	{
		guint16 id = lrg_voxel_block_registry_lookup(w->reg, shelves[k]);

		for (y = base + 1; y <= base + 2; y++)
			for (x = gx - 12; x <= gx + 12; x++)
				for (z = gz - 12; z <= gz + 12; z++)
				{
					g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(w->gen), x >> 5, y >> 5, z >> 5);

					if (lrg_voxel_chunk_get(c, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31)) == id &&
					    (lrg_voxel_chunk_get_state(c, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31)) & 0xffu) != 0)
					{
						*ox = x;
						*oy = y;
						*oz = z;
						return TRUE;
					}
				}
	}
	return FALSE;
}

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

/* the items in the open window */
static guint
window_items(
	Bot *b
){
	guint i;
	guint n = 0;

	for (i = 0; i < G_N_ELEMENTS(b->container); i++)
		n += b->container[i].count;
	return n;
}

/* in_kit: the coal, or something a respawn kit hands out again */
static gboolean
in_kit(
	World   *w,
	guint16  item
){
	static const gchar *const kit[] = {
		"coal", "pocket_knife", "pistol", "round_9mm_fmj", "bandage", "water_bottle", "canned_beans", "baseball_bat", "torch"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(kit); i++)
		if (item == ITEM(kit[i]))
			return TRUE;
	return FALSE;
}

static void
test_playthrough(
	World         *w,
	gconstpointer  data
){
	const ModeCase *mc = data;
	Bot *b = w->bot;
	gint gx = 0;
	gint gz = 0;
	gint sx = 0;
	gint sy = 0;
	gint sz = 0;
	guint i;
	guint looted;
	guint body = 0;
	guint16 kept = 0;
	guint kept_n = 0;

	/* 1. joined: the mode, the grid inventory, the secure container worn */
	g_assert_cmpstr(b->world_mode, ==, mc->mode);
	BOT_WAIT(b, b->grid_gear[2].item == ITEM("alpha_container"));
	/* 0.68: the hauler's kit comes in a rig, worn, with room for a parcel */
	if (data == &haul_case)
	{
		BOT_WAIT(b, b->grid_gear[0].item == ITEM("chest_rig"));
		g_assert_cmpuint(bot_count(b, ITEM("chest_rig")), ==, 0);
		command(w, "/give Hero parcel 1");
		BOT_WAIT(b, bot_count(b, ITEM("parcel")) == 1);
		command(w, "/clear Hero parcel");
	}
	/* 0.71: the zombie survivor's too: a bottle of water does not go in a pocket */
	else if (g_strcmp0(mc->mode, "zombie-survival") == 0)
	{
		BOT_WAIT(b, b->grid_gear[0].item == ITEM("chest_rig"));
		BOT_WAIT(b, bot_count(b, ITEM("water_bottle")) == 1 && bot_count(b, ITEM("canned_beans")) == 1);
		g_assert_false(bot_chat_contains(b, "No room"));
	}

	/* 2. a daypack on the back (the hauler comes with one, 0.128: what the guide
	 * asks for first goes into nothing smaller), then coal into the secure
	 * container */
	if (data == &haul_case || g_strcmp0(mc->mode, "zombie-survival") == 0)
		BOT_WAIT(b, b->grid_gear[1].item == ITEM("daypack"));
	else
	{
		command(w, "/gamemode creative");
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CREATIVE_SET, "(uqq)", 100u, ITEM("daypack"), (guint16)1));
		BOT_WAIT(b, b->cursor.item == ITEM("daypack"));
		command(w, "/gamemode survival");
		{
			guint before = b->inv_updates;

			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_GRID_PUT, "(uuiib)", (guint)PUT_GEAR, 1u, 0, 0, FALSE));
			BOT_WAIT(b, b->inv_updates > before && b->grid_gear[1].item == ITEM("daypack"));
		}
	}
	command(w, "/give Hero coal 3");
	BOT_WAIT(b, bot_count(b, ITEM("coal")) == 3);
	{
		guint before = b->inv_updates;
		gint s = slot_with(b, ITEM("coal"));

		g_assert_cmpint(s, >=, 0);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_GRID_TAKE, "(uu)", (guint)s, 0u));
		BOT_WAIT(b, b->inv_updates > before);
		before = b->inv_updates;
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_GRID_PUT, "(uuiib)", (guint)AT_SECURE, 0u, 0, 0, FALSE));
		BOT_WAIT(b, b->inv_updates > before);
		bot_pump(b, 60);
	}

	/* 3. a shop's shelf looted (creative to get there, survival to open it) */
	g_assert_true(find_place(w, ":convenience_store", 160, &gx, &gz));
	g_assert_true(find_shelf(w, gx, gz, &sx, &sy, &sz));
	command(w, "/gamemode creative");
	command(w, "/tp %d %d %d", sx, sy, sz + 1);
	BOT_WAIT(b, bot_block(b, sx, sy, sz) > 0);
	command(w, "/gamemode survival");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", sx, sy, sz));
	BOT_WAIT(b, g_strcmp0(b->container_kind, "chest") == 0 && window_items(b) > 0);
	looted = window_items(b);
	for (i = 0; i < G_N_ELEMENTS(b->container); i++)
		if (b->container[i].count > 0)
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + i, (guint)CRAFT_CLICK_SHIFT));
	bot_pump(b, 200);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	bot_pump(b, 60);
	g_assert_cmpuint(looted, >, 0);
	/* what came off the shelf is in the pockets now: it goes on the body */
	for (i = 0; i < G_N_ELEMENTS(b->inv) && kept == 0; i++)
		if (b->inv[i].count > 0 && !in_kit(w, b->inv[i].item))
		{
			kept = b->inv[i].item;
			kept_n = bot_count(b, kept);
		}
	g_assert_cmpuint(kept, !=, 0);

	/* 4. dead: a body, and told where it lies */
	command(w, "/kill");
	BOT_WAIT(b, b->dead);
	BOT_WAIT(b, bot_count_kind(b, "body") == 1);
	BOT_WAIT(b, bot_chat_contains(b, "Your body lies where you fell"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	BOT_WAIT(b, !b->dead);

	/* 5. respawned: the secure container's coal, the knife and the kit; the loot on the body */
	BOT_WAIT(b, bot_count(b, ITEM("coal")) == 3);
	BOT_WAIT(b, bot_count(b, ITEM("pocket_knife")) >= 1 && bot_count(b, ITEM(mc->kit)) >= 1);
	g_assert_cmpuint(bot_count(b, kept), <, kept_n);
	BOT_WAIT(b, b->bodies_packets > 0 && b->body_marks == 1);

	/* 6. back to the body (where the shelf was) and loot it */
	command(w, "/gamemode creative");
	command(w, "/tp %d %d %d", sx, sy, sz + 1);
	command(w, "/gamemode survival");
	BOT_WAIT(b, bot_count_kind(b, "body") == 1);
	{
		GHashTableIter iter;
		gpointer k;
		gpointer v;

		g_hash_table_iter_init(&iter, b->entities);
		while (g_hash_table_iter_next(&iter, &k, &v))
			if (g_strcmp0(v, "body") == 0)
				body = GPOINTER_TO_UINT(k);
	}
	g_assert_cmpuint(body, !=, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", body, FALSE));
	BOT_WAIT(b, window_items(b) > 0);
	/* the fresh rig off (the body's own takes its place) */
	if (b->grid_gear[0].item != 0)
	{
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_GRID_TAKE, "(uu)", 100u, 0u));
		BOT_WAIT(b, b->cursor.item == ITEM("chest_rig"));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_GRID_PUT, "(uuiib)", (guint)PUT_DROP, 0u, 0, 0, FALSE));
		BOT_WAIT(b, b->cursor.count == 0 && b->grid_gear[0].item == 0);
	}
	/* the body's rig and daypack (with the loot in them) on again, then the rest */
	for (i = 0; i < G_N_ELEMENTS(b->container); i++)
	{
		guint16 gear = b->container[i].item;
		guint where = (gear == ITEM("chest_rig")) ? 0 : 1;
		guint before = b->inv_updates;

		if (b->container[i].count == 0 || (gear != ITEM("daypack") && gear != ITEM("chest_rig")))
			continue;
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + i, 0u));
		BOT_WAIT(b, b->cursor.item == gear);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_GRID_PUT, "(uuiib)", (guint)PUT_GEAR, where, 0, 0, FALSE));
		BOT_WAIT(b, b->inv_updates > before && b->grid_gear[where].item == gear);
	}
	for (i = 0; i < G_N_ELEMENTS(b->container); i++)
		if (b->container[i].count > 0)
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + i, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, bot_count(b, kept) >= kept_n);
}

/* under the streets (0.69): what the mode's table keeps there comes to a
 * player in a sewer on their own level, at noon */
static void
test_below(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint64 until;
	gint feet = 0;
	gint x = 0;
	gint z = 0;
	gint r;
	gboolean found = FALSE;
	guint below = 0;

	(void)data;
	/* 1. a walkway: open with a floor under it */
	for (r = 0; r <= 120 && !found; r += 2)
		for (x = -r; x <= r && !found; x++)
			for (z = -r; z <= r; z++)
			{
				gint ground = 0;
				g_autofree gchar *what = NULL;
				g_autoptr(LrgVoxelChunk) c = NULL;

				if (MAX(ABS(x), ABS(z)) != r)
					continue;
				craft_world_generator_settlement(w->gen, x, z, NULL, NULL, NULL, &ground, NULL);
				feet = ground - 8;
				what = craft_world_generator_city_under(w->gen, x, feet, z);
				if (what == NULL || strstr(what, "sewer") == NULL)
					continue;
				c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(w->gen), x >> 5, (feet - 1) >> 5, z >> 5);
				if (!lrg_voxel_block_registry_is_collidable(w->reg, lrg_voxel_chunk_get(c, (guint)(x & 31), (guint)((feet - 1) & 31), (guint)(z & 31))))
					continue;
				found = TRUE;
				break;
			}
	g_assert_true(found);
	x--;    /* the loop's step */
	command(w, "/gamemode creative");
	command(w, "/time set noon");
	command(w, "/tp %d %d %d", x, feet, z);
	/* 2. wait for company on this level */
	until = g_get_monotonic_time() + 50 * G_USEC_PER_SEC;
	while (below == 0 && g_get_monotonic_time() < until)
	{
		GHashTableIter iter;
		gpointer k;
		gpointer v;

		bot_pump(b, 200);
		g_hash_table_iter_init(&iter, b->entities);
		while (g_hash_table_iter_next(&iter, &k, &v))
		{
			const gdouble *at = g_hash_table_lookup(b->entity_pos, k);

			if (at != NULL && g_str_has_prefix(v, "zombie") && ABS(at[1] - feet) < 5.0)
				below++;
		}
	}
	g_assert_cmpuint(below, >, 0);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/playthrough/zombie-survival", World, &zombie_case, setup, test_playthrough, teardown);
	g_test_add("/playthrough/haul-or-nothing", World, &haul_case, setup, test_playthrough, teardown);
	g_test_add("/playthrough/below", World, &below_case, setup, test_below, teardown);
	return g_test_run();
}
