/* test-hideout.c - haul-or-nothing's hideout (0.59)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A real server with a mode (from a test mod) whose bases are hideouts:
 * a base core makes one (and only one); an expansion grows it, outside it
 * is refused; a scav leaves a player in the hideout alone and goes for
 * them outside; another player cannot break blocks in it; a station's
 * upgrade takes its price from the player; a fuelled generator runs a
 * workbench that makes what it is given; the hideout outlives a restart;
 * a vehicle carries its driver to an outpost; the shipped mode loads.
 */

#include "librecraft.h"
#include "server/craft-server-private.h"
#include "craft-test-bot.h"

#include <string.h>

typedef struct
{
	gchar             *dir;
	gchar             *mods;
	CraftConfig       *config;
	CraftServer       *server;
	Bot               *bot;
	LrgVoxelBlockRegistry *reg;
	CraftItemRegistry *items;
	gint               x;      /* the core */
	gint               y;
	gint               z;
} World;

static void
write_file(
	const gchar *dir,
	const gchar *name,
	const gchar *text
){
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);

	g_mkdir_with_parents(parent, 0755);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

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
	BOT_WAIT(w->bot, w->bot->id != 0);
	BOT_WAIT(w->bot, bot_block(w->bot, (gint)floor(w->bot->spawn[0]), (gint)floor(w->bot->spawn[1]) - 1,
	                           (gint)floor(w->bot->spawn[2])) >= 0);
	bot_pump(w->bot, 200);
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
commandf(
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

#define WAIT_LONG(bot, cond, seconds) \
	G_STMT_START { \
		guint _n; \
		for (_n = 0; _n < (seconds) * 40 && !(cond); _n++) \
			bot_pump((bot), 25); \
		g_assert_true(cond); \
	} G_STMT_END

static guint16
block_id(
	World       *w,
	const gchar *name
){
	guint16 id = lrg_voxel_block_registry_lookup(w->reg, name);

	g_assert_cmpuint(id, !=, LRG_VOXEL_AIR);
	return id;
}

/* places @name at (x, y, z) as the bot (creative) */
static void
place(
	World       *w,
	const gchar *name,
	gint         x,
	gint         y,
	gint         z
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, y, z, block_id(w, name)));
	bot_pump(w->bot, 200);
}

/* the world, the bot in creative, a hideout core beside the spawn */
static void
setup(
	World         *w,
	gconstpointer  data
){
	const gchar *paths[2];
	const gchar *disabled[] = { NULL };

	(void)data;
	w->dir = bot_tmp_dir();
	w->mods = g_build_filename(w->dir, "mods", NULL);
	write_file(w->mods, "hmode/mod.yaml", "id: hmode\nversion: \"1\"\nside: server\napi: 1\n");
	write_file(w->mods, "hmode/modes/hideout-test.yaml",
	           "extends: survival\nlabel: Hideout test\ndescription: hideouts\nworld: { generator: flat }\n"
	           "factions: [scavs, villagers]\ntrade: scavenging\nbases: hideout\nsystems: { monsters: false }\n");
	paths[0] = w->mods;
	paths[1] = NULL;
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.mode", "hideout-test", NULL);
	craft_config_set_string(w->config, "server.world.seed", "7", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 3, NULL);
	craft_config_set_int(w->config, "server.gameplay.spawn_protection", 0, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "creative", NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	craft_config_set_string_list(w->config, "server.mods.paths", paths, NULL);
	craft_config_set_string_list(w->config, "server.mods.disabled", disabled, NULL);
	w->reg = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->reg, NULL, NULL);
	start(w);
	w->x = (gint)floor(w->bot->spawn[0]) + 2;
	w->z = (gint)floor(w->bot->spawn[2]);
	w->y = (gint)floor(w->bot->spawn[1]);
	while (w->y > 0 && bot_block(w->bot, w->x, w->y - 1, w->z) == 0)
		w->y--;
	place(w, "base_core", w->x, w->y, w->z);
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Your hideout: 12 blocks each way."));
}

static void
teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	if (w->bot != NULL)
		stop(w);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->reg);
	bot_rm_rf(w->dir);
	g_free(w->dir);
	g_free(w->mods);
}

/* one core a player; expansions inside grow it, outside are refused */
static void
test_zones(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	/* (0.124) nothing reaches in from beside it, an inserter, a computer or a signal; out it may */
	g_assert_false(craft_claims_link_allows(w->server, w->x + 13, w->z, w->x + 12, w->z));
	g_assert_true(craft_claims_link_allows(w->server, w->x + 12, w->z, w->x + 13, w->z));
	g_assert_true(craft_claims_link_allows(w->server, w->x + 11, w->z, w->x + 12, w->z));
	place(w, "base_core", w->x + 4, w->y, w->z);
	BOT_WAIT(b, bot_chat_contains(b, "You have a hideout already"));
	g_assert_cmpint(bot_block(b, w->x + 4, w->y, w->z), ==, 0);
	place(w, "hideout_expansion", w->x - 3, w->y, w->z);
	BOT_WAIT(b, bot_chat_contains(b, "Your hideout grows: 20 blocks each way."));
	commandf(w, "/hideout");
	BOT_WAIT(b, bot_chat_contains(b, "20 blocks each way (1 expansions)"));
	/* far outside it: refused */
	commandf(w, "/tp %d %d %d", w->x + 40, w->y, w->z);
	BOT_WAIT(b, bot_block(b, w->x + 41, w->y - 1, w->z) > 0);
	place(w, "hideout_expansion", w->x + 41, w->y, w->z);
	BOT_WAIT(b, bot_chat_contains(b, "An expansion goes inside your own hideout."));
	/* the expansion broken: smaller again */
	commandf(w, "/tp %d %d %d", w->x, w->y, w->z + 2);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", w->x - 3, w->y, w->z));
	BOT_WAIT(b, bot_block(b, w->x - 3, w->y, w->z) == 0);
	g_ptr_array_set_size(b->chat, 0);
	commandf(w, "/hideout");
	BOT_WAIT(b, bot_chat_contains(b, "12 blocks each way (0 expansions)"));
}

/* a scav leaves a player in the hideout alone, and goes for them outside it */
static void
test_safety(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	commandf(w, "/gamemode survival");
	commandf(w, "/tp %d.5 %d %d.5", w->x, w->y, w->z + 2);
	/* just outside the zone (12): it sees the player, but leaves them */
	commandf(w, "/summon scav %d.5 %d %d.5", w->x + 15, w->y, w->z + 2);
	BOT_WAIT(b, bot_count_kind(b, "human") == 1);
	bot_pump(b, 8000);
	g_assert_cmpfloat(b->health, ==, 20.0);
	/* out of it: fair game */
	commandf(w, "/tp %d.5 %d %d.5", w->x + 20, w->y, w->z + 2);
	WAIT_LONG(b, b->health < 20.0, 40);
}

/* another player may not break blocks in it, and may outside */
static void
test_building(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	Bot *o;
	gint ox = w->x + 30;

	(void)data;
	commandf(w, "/fill %d %d %d %d %d %d stone", w->x + 2, w->y, w->z + 2, w->x + 2, w->y, w->z + 2);
	commandf(w, "/fill %d %d %d %d %d %d stone", ox, w->y, w->z, ox, w->y, w->z);
	o = bot_join(w->server, "Other");
	BOT_WAIT(o, o->id != 0);
	BOT_WAIT(o, bot_block(o, w->x + 2, w->y, w->z + 2) > 0);
	/* in Hero's hideout: refused */
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/gamemode creative"));
	bot_pump(o, 200);
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", w->x + 2, w->y, w->z + 2));
	BOT_WAIT(o, bot_chat_contains(o, "someone else's hideout"));
	g_assert_cmpint(bot_block(b, w->x + 2, w->y, w->z + 2), >, 0);
	/* (0.97) what the guides tell every player to say is every player's; the rest stays the operators' */
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/hideout"));
	BOT_WAIT(o, bot_chat_contains(o, "hideout: you have none"));
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/pollution"));
	BOT_WAIT(o, bot_chat_contains(o, "the air here:"));
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/rep"));
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/town"));
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/pursuit"));
	bot_pump(o, 300);
	g_assert_false(bot_chat_contains(o, "operator for /rep"));
	g_assert_false(bot_chat_contains(o, "operator for /town"));
	g_assert_false(bot_chat_contains(o, "operator for /pursuit"));
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/pollution add 100"));
	BOT_WAIT(o, bot_chat_contains(o, "operator for /pollution"));
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/horde 5"));
	BOT_WAIT(o, bot_chat_contains(o, "operator for /horde"));
	bot_free(o);
	bot_pump(b, 300);
}

/* (0.129) a station carried outside: the guide's marker leads home, and who
 * sets it down there is told where that is; inside it stands */
static void
test_way_home(
	World         *w,
	gconstpointer  data
){
	CraftSession *s = NULL;
	GHashTableIter iter;
	gpointer v;
	gdouble at[2] = { 0.0, 0.0 };
	Bot *b = w->bot;

	(void)data;
	g_hash_table_iter_init(&iter, w->server->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		s = v;
	g_assert_nonnull(s);
	commandf(w, "/gamemode survival");
	commandf(w, "/tp %d.5 %d %d.5", w->x + 60, w->y, w->z);
	bot_pump(b, 300);
	/* nothing to take there yet */
	g_assert_false(craft_hideout_home(w->server, s, at));
	commandf(w, "/give Hero intel_desk 1");
	BOT_WAIT(b, bot_count(b, lrg_voxel_block_registry_lookup(w->reg, "intel_desk")) == 1);
	g_assert_true(craft_hideout_home(w->server, s, at));
	g_assert_cmpfloat(fabs(at[0] - w->x), <, 12.0);
	g_assert_cmpfloat(fabs(at[1] - w->z), <, 12.0);
	commandf(w, "/gamemode creative");
	place(w, "intel_desk", w->x + 62, w->y, w->z);
	BOT_WAIT(b, bot_chat_contains(b, "Your hideout is"));
	g_assert_true(bot_chat_contains(b, "blocks west."));
	/* home: no marker, and it stands */
	commandf(w, "/tp %d.5 %d %d.5", w->x + 1, w->y, w->z + 1);
	bot_pump(b, 300);
	g_assert_false(craft_hideout_home(w->server, s, at));
}

/* a station's upgrade takes its price; a fuelled generator runs a workbench */
static void
test_stations(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint gx = w->x - 2;
	gint bx = w->x - 4;

	(void)data;
	place(w, "hideout_generator", gx, w->y, w->z);
	place(w, "hideout_workbench", bx, w->y, w->z);
	BOT_WAIT(b, bot_block(b, bx, w->y, w->z) == (gint)block_id(w, "hideout_workbench"));
	/* the upgrade: refused without the price, taken with it */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", bx, w->y, w->z));
	BOT_WAIT(b, b->container_kind != NULL);
	/* the button a player clicks is the one the station answers to (0.97: its
	 * name was in its id, and a click did nothing) */
	{
		const gchar *label = NULL;

		BOT_WAIT(b, b->container_props != NULL && g_variant_lookup(b->container_props, "button:9:upgrade", "&s", &label));
		g_assert_cmpstr(label, ==, "Upgrade");
	}
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "upgrade", ""));
	BOT_WAIT(b, bot_chat_contains(b, "You do not have what the upgrade needs."));
	commandf(w, "/gamemode survival");
	commandf(w, "/give Hero iron_ingot 12");
	commandf(w, "/give Hero duct_tape 2");
	commandf(w, "/give Hero toolbox 1");
	BOT_WAIT(b, bot_count(b, craft_item_registry_lookup(w->items, "iron_ingot")) == 12);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "upgrade", ""));
	BOT_WAIT(b, bot_chat_contains(b, "Workbench: level 2."));
	BOT_WAIT(b, bot_count(b, craft_item_registry_lookup(w->items, "iron_ingot")) == 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	bot_pump(b, 100);
	/* fuel for the generator; a crowbar's makings in the workbench (45 seconds) */
	commandf(w, "/put %d %d %d coal 4", gx, w->y, w->z);
	commandf(w, "/put %d %d %d iron_ingot 2 0", bx, w->y, w->z);
	commandf(w, "/put %d %d %d duct_tape 1 1", bx, w->y, w->z);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", bx, w->y, w->z));
	BOT_WAIT(b, b->container_kind != NULL);
	{
		guint16 crowbar = craft_item_registry_lookup(w->items, "crowbar");
		guint i;
		gboolean made = FALSE;
		guint n;

		for (n = 0; n < 90 * 40 && !made; n++)
		{
			bot_pump(b, 25);
			for (i = 0; i < 9; i++)
				made = made || b->container[i].item == crowbar;
		}
		g_assert_true(made);
	}
}

/* a stash's slots open level by level, and its window says how many (0.97:
 * it showed nine whatever its level, and an upgrade bought nothing) */
static void
test_stash(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint sx = w->x - 2;
	guint16 pick = craft_item_registry_lookup(w->items, "iron_pickaxe");
	guint slots = 0;
	guint i;
	guint k;

	(void)data;
	place(w, "hideout_stash", sx, w->y, w->z);
	BOT_WAIT(b, bot_block(b, sx, w->y, w->z) == (gint)block_id(w, "hideout_stash"));
	commandf(w, "/gamemode survival");
	/* thirty things that do not stack */
	commandf(w, "/give Hero iron_pickaxe 30");
	BOT_WAIT(b, bot_count(b, pick) == 30);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", sx, w->y, w->z));
	BOT_WAIT(b, b->container_props != NULL && g_variant_lookup(b->container_props, "slots", "u", &slots));
	g_assert_cmpuint(slots, ==, 27);
	for (i = 0; i < 36; i++)
		if (b->inv[i].item == pick)
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", i, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, bot_count(b, pick) == 3);
	bot_pump(b, 300);
	g_assert_cmpuint(bot_count(b, pick), ==, 3);
	/* the next level: twice the room */
	commandf(w, "/give Hero chest 4");
	commandf(w, "/give Hero iron_ingot 8");
	commandf(w, "/give Hero duct_tape 2");
	BOT_WAIT(b, bot_count(b, craft_item_registry_lookup(w->items, "duct_tape")) == 2);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "upgrade", ""));
	BOT_WAIT(b, bot_chat_contains(b, "Stash: level 2."));
	BOT_WAIT(b, g_variant_lookup(b->container_props, "slots", "u", &slots) && slots == 54);
	for (i = 0; i < 36; i++)
		if (b->inv[i].item == pick)
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", i, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, bot_count(b, pick) == 0);
	for (i = 0, k = 0; i < 81; i++)
		k += (b->container[i].item == pick) ? 1u : 0u;
	g_assert_cmpuint(k, ==, 30);
}

/* the hideout outlives a restart */
static void
test_saved(
	World         *w,
	gconstpointer  data
){
	(void)data;
	commandf(w, "/save");
	stop(w);
	start(w);
	commandf(w, "/hideout");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "12 blocks each way"));
	g_assert_false(bot_chat_contains(w->bot, "you have none"));
}

/* a vehicle carries its driver to an outpost */
static void
test_travel(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint ox = w->x + 60;
	guint truck = 0;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	(void)data;
	/* the outpost, out there */
	commandf(w, "/tp %d %d %d", ox - 2, w->y, w->z);
	BOT_WAIT(b, bot_block(b, ox, w->y - 1, w->z) > 0);
	place(w, "outpost_core", ox, w->y, w->z);
	BOT_WAIT(b, bot_block(b, ox, w->y, w->z) == (gint)block_id(w, "outpost_core"));
	/* back at the core: a truck, its driver, and away */
	commandf(w, "/tp %d.5 %d %d.5", w->x, w->y, w->z + 2);
	commandf(w, "/gamemode survival");
	commandf(w, "/summon truck %d.5 %d %d.5", w->x + 2, w->y, w->z + 3);
	BOT_WAIT(b, bot_count_kind(b, "vehicle") >= 1);
	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
		if (g_strcmp0(v, "vehicle") == 0)
			truck = GPOINTER_TO_UINT(k);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", truck, FALSE));
	bot_pump(b, 500);
	commandf(w, "/hideout travel outpost1");
	BOT_WAIT(b, bot_chat_contains(b, "on your way"));
	WAIT_LONG(b, bot_chat_contains(b, "You drive"), 20);
	WAIT_LONG(b, fabs(b->teleported[0] - ox) < 6.0, 20);
}

/* the shipped mode */
static void
test_mode_file(
	void
){
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftWorldModeTable) t = craft_world_mode_table_new();
	g_autofree gchar *dir = g_build_filename(craft_get_data_dir(), "modes", NULL);
	g_autoptr(CraftWorldModeSettings) s = NULL;

	g_assert_true(craft_world_mode_table_load_dir(t, dir, &error));
	s = craft_world_mode_table_resolve(t, "haul-or-nothing", &error);
	g_assert_no_error(error);
	g_assert_nonnull(s);
	g_assert_cmpstr(s->generator, ==, "city4");
	g_assert_cmpint(s->bases, ==, CRAFT_BASE_RULE_HIDEOUT);
	g_assert_cmpint(s->inventory, ==, CRAFT_INVENTORY_SYSTEM_GRID);
	g_assert_cmpint(s->death, ==, CRAFT_DEATH_RULE_BODY);
	g_assert_false(s->zombies_hordes);
	g_assert_true(g_strv_contains((const gchar *const *)s->factions, "pmc"));
	g_assert_cmpuint(s->spawns->len, >=, 4);
	/* (0.97) where cash is worth something: these, and the train by its
	 * parent; not in a living world, which has factions as well */
	{
		static const struct { const gchar *mode; gboolean scavenging; } trades[] = {
			{ "haul-or-nothing", TRUE }, { "zombie-survival", TRUE }, { "zombie-train", TRUE },
			{ "living-world", FALSE }, { "survival", FALSE },
		};
		guint i;

		for (i = 0; i < G_N_ELEMENTS(trades); i++)
		{
			g_autoptr(CraftWorldModeSettings) m = craft_world_mode_table_resolve(t, trades[i].mode, &error);

			g_assert_no_error(error);
			g_assert_nonnull(m);
			g_assert_cmpint(m->scavenging, ==, trades[i].scavenging);
		}
	}
}

/* (0.97) where people live by scavenging a merchant takes the cash of the
 * dead, and has food and bandages rather than rubies */
static void
test_cash(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 2;
	guint i;
	gboolean beans = FALSE;

	(void)data;
	commandf(w, "/gamemode survival Hero");
	commandf(w, "/give Hero cash 20");
	commandf(w, "/fill %d %d %d %d %d %d trade_stall 513", x, w->y, w->z, x, w->y, w->z);
	BOT_WAIT(b, bot_block(b, x, w->y, w->z) != 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", 8u));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, w->y, w->z));
	BOT_WAIT(b, g_strcmp0(b->container_kind, "trade_stall") == 0);
	for (i = 0; i < 12; i++)
	{
		g_assert_cmpuint(b->container[i].item, !=, craft_item_registry_lookup(w->items, "ruby"));
		beans = beans || b->container[i].item == craft_item_registry_lookup(w->items, "canned_beans");
	}
	g_assert_true(beans);
	/* the first thing it buys: ten cash for two coins */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + 13u, (guint)CRAFT_CLICK_LEFT));
	BOT_WAIT(b, bot_count(b, craft_item_registry_lookup(w->items, "coin")) == 2);
	g_assert_cmpuint(bot_count(b, craft_item_registry_lookup(w->items, "cash")), ==, 10);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/hideout/zones", World, NULL, setup, test_zones, teardown);
	g_test_add("/hideout/safety", World, NULL, setup, test_safety, teardown);
	g_test_add("/hideout/building", World, NULL, setup, test_building, teardown);
	g_test_add("/hideout/way-home", World, NULL, setup, test_way_home, teardown);
	g_test_add("/hideout/stations", World, NULL, setup, test_stations, teardown);
	g_test_add("/hideout/stash", World, NULL, setup, test_stash, teardown);
	g_test_add("/hideout/saved", World, NULL, setup, test_saved, teardown);
	g_test_add("/hideout/cash", World, NULL, setup, test_cash, teardown);
	g_test_add("/hideout/travel", World, NULL, setup, test_travel, teardown);
	g_test_add_func("/hideout/mode-file", test_mode_file);
	return g_test_run();
}
