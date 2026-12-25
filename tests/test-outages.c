/* test-outages.c - customers who rent compute, and what goes wrong (0.92)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "librecraft.h"
#include "../src/server/craft-server-private.h"
#include "../src/server/craft-economy.h"
#include "craft-test-bot.h"

#include "../src/server/craft-internet.h"
#include "../src/server/craft-rack.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct
{
	gchar                 *dir;
	CraftConfig           *config;
	CraftServer           *server;
	CraftItemRegistry     *items;
	LrgVoxelBlockRegistry *blocks;
	Bot                   *bot;
	gint                   x;
	gint                   z;
} World;

#define BLOCK(name) lrg_voxel_block_registry_lookup(w->blocks, (name))
#define ITEM(name)  craft_item_registry_lookup(w->items, (name))
#define AT(dx, y)   bot_block(w->bot, w->x + (dx), (y), w->z)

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
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	craft_config_set_boolean(w->config, "server.computers.need_power", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.power.enabled", FALSE, NULL);
	/* an hour of one second */
	craft_config_set_int(w->config, "server.compute.lease_hour_seconds", 1, NULL);
	/* a world with raiders in it, as test-people makes one */
	if (data != NULL)
	{
		g_autofree gchar *mods = g_build_filename(w->dir, "mods", NULL);
		g_autofree gchar *modes = g_build_filename(mods, "raidmode", "modes", NULL);
		g_autofree gchar *mod = g_build_filename(mods, "raidmode", "mod.yaml", NULL);
		g_autofree gchar *file = g_build_filename(modes, "raid-test.yaml", NULL);
		const gchar *paths[2] = { mods, NULL };
		const gchar *disabled[] = { NULL };

		g_mkdir_with_parents(modes, 0700);
		g_assert_true(g_file_set_contents(mod, "id: raidmode\nversion: \"1\"\nside: server\napi: 1\n", -1, NULL));
		g_assert_true(g_file_set_contents(file, data, -1, NULL));
		craft_config_set_string(w->config, "server.world.mode", "raid-test", NULL);
		craft_config_set_string_list(w->config, "server.mods.paths", paths, NULL);
		craft_config_set_string_list(w->config, "server.mods.disabled", disabled, NULL);
	}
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
	BOT_WAIT(w->bot, AT(1, 64) > 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->bot->spawn[0], 65.0, w->bot->spawn[2],
	                                         0.0, 0.0, TRUE));
	bot_pump(w->bot, 100);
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


/* the net is simulated apart from the blocks: a machine that says where it is */
#define KEY(dx, dz)  ((guint64)craft_block_key(w->x + (dx), 65, w->z + (dz)))

static void
machine(
	World       *w,
	gint         dx,
	gint         dz,
	const gchar *owner,
	const gchar *name
){
	CraftNetHostReport r;

	memset(&r, 0, sizeof(r));
	r.kind = (g_strcmp0(name, "desk") == 0) ? CRAFT_NET_HOST_COMPUTER : CRAFT_NET_HOST_RACK;
	r.computer = (r.kind == CRAFT_NET_HOST_COMPUTER) ? (guint32)(dx + 1) : 0;
	r.id = KEY(dx, dz);
	r.at[0] = w->x + dx;
	r.at[1] = 65;
	r.at[2] = w->z + dz;
	r.owner = owner;
	r.name = name;
	craft_internet_host(w->server, &r);
}

/* a rack that says it runs @tf for @job, as one would once a second */
static void
rack(
	World        *w,
	gint          dx,
	const gchar  *owner,
	gdouble       tf,
	CraftRackJob  job
){
	CraftRackReport r;
	CraftRackLoads loads;

	machine(w, dx, 0, owner, "rack");
	memset(&r, 0, sizeof(r));
	r.key = (gint64)KEY(dx, 0);
	r.owner = owner;
	r.name = "rack";
	r.gpu[job] = tf;
	r.servers = r.running = 1;
	craft_compute_report(w->server, &r, &loads);
}

/* seconds go by, the racks of @tf TF running */
static void
seconds(
	World   *w,
	guint    n,
	gdouble  tf
){
	guint i;

	for (i = 0; i < n * 2; i++)
	{
		if (tf > 0.0)
			rack(w, 4, "Hero", tf, CRAFT_RACK_JOB_ANY);
		bot_pump(w->bot, 500);
	}
}

static gdouble
reach(
	World       *w,
	gint         dx,
	const gchar *who
){
	g_autoptr(GArray) racks = g_array_new(FALSE, FALSE, sizeof(CraftAiRack));

	return craft_compute_reach(w->server, KEY(dx, 0), who, racks);
}

static void
says(
	World       *w,
	Bot         *b,
	const gchar *line,
	const gchar *answer
){
	g_ptr_array_set_size(b->chat, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 150);
	{
		guint i;

		for (i = 0; i < 200 && !bot_chat_contains(b, answer); i++)
			bot_pump(b, 25);
		/* what was said instead */
		if (!bot_chat_contains(b, answer))
			for (i = 0; i < b->chat->len; i++)
				g_printerr("%s: %s\n", line, (const gchar *)g_ptr_array_index(b->chat, i));
	}
	g_assert_true(bot_chat_contains(b, answer));
}

/* the number of the first offer or contract listed, 0: none */
static guint
listed(
	Bot *b
){
	guint i;

	for (i = 0; i < b->chat->len; i++)
	{
		const gchar *line = g_ptr_array_index(b->chat, i);
		guint id;

		if (strstr(line, "of the time") != NULL && sscanf(line, "%u:", &id) == 1)
			return id;
	}
	return 0;
}

/* takes the first offer of the day; its number */
static guint
serve(
	World *w
){
	g_autofree gchar *line = NULL;
	guint id;

	rack(w, 4, "Hero", 400.0, CRAFT_RACK_JOB_ANY);
	says(w, w->bot, "/compute customers", "Your record is");
	id = listed(w->bot);
	g_assert_cmpuint(id, !=, 0);
	line = g_strdup_printf("/compute serve %u", id);
	rack(w, 4, "Hero", 400.0, CRAFT_RACK_JOB_ANY);
	says(w, w->bot, line, "Keep the racks running");
	return id;
}

#define COINS craft_economy_balance(w->server, "Hero")

/* a promise kept: paid, the deposit back, more of a name */
static void
test_content(
	World         *w,
	gconstpointer  data
){
	CraftRackReport r;
	CraftRackLoads loads;
	gint64 all;
	guint i;

	(void)data;
	says(w, w->bot, "/compute customers", "Nobody asks today");
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Hero", 5000, "granted", NULL));
	serve(w);
	all = COINS;
	g_assert_cmpint(all, <, 5000);
	g_assert_cmpfloat(craft_customers_out(w->server, "hero"), >, 0.0);
	/* it is neither the owner's nor to be let meanwhile */
	g_assert_cmpfloat(reach(w, 4, "hero"), <, 400.0);
	/* and it is real work: a rack is kept as busy as they need */
	seconds(w, 2, 400.0);
	memset(&r, 0, sizeof(r));
	r.key = (gint64)KEY(4, 0);
	r.owner = "Hero";
	r.name = "rack";
	r.gpu[CRAFT_RACK_JOB_ANY] = 400.0;
	r.servers = r.running = 1;
	craft_compute_report(w->server, &r, &loads);
	g_assert_cmpfloat(loads.gpu[CRAFT_RACK_JOB_ANY], >, 0.0);
	g_assert_cmpfloat(loads.gpu[CRAFT_RACK_JOB_ANY], <, 1.0);
	for (i = 0; i < 45 && !bot_chat_contains(w->bot, "is content"); i++)
		seconds(w, 1, 400.0);
	g_assert_true(bot_chat_contains(w->bot, "is content"));
	bot_pump(w->bot, 200);
	g_assert_cmpint(COINS, >, 5000);
	g_assert_cmpfloat(craft_customers_out(w->server, "hero"), ==, 0.0);
	says(w, w->bot, "/compute contracts", "Your record is 1");
}

/* a promise broken costs the deposit, and never more */
static void
test_broken(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;
	gint64 left;
	guint id;

	(void)data;
	/* one who has not even the deposit */
	rack(w, 4, "Hero", 400.0, CRAFT_RACK_JOB_ANY);
	says(w, w->bot, "/compute customers", "Your record is 0");
	line = g_strdup_printf("/compute serve %u", listed(w->bot));
	rack(w, 4, "Hero", 400.0, CRAFT_RACK_JOB_ANY);
	says(w, w->bot, line, "Not enough");
	says(w, w->bot, "/compute serve 999", "Nobody asks for that today");
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Hero", 5000, "granted", NULL));
	rack(w, 4, "Hero", 400.0, CRAFT_RACK_JOB_ANY);
	says(w, w->bot, line, "Keep the racks running");
	left = COINS;
	/* a restart in the middle: it goes on */
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0);
	says(w, w->bot, "/compute contracts", "hours over");
	/* no racks at all */
	for (id = 0; id < 45 && !bot_chat_contains(w->bot, "is gone"); id++)
		bot_pump(w->bot, 1000);
	g_assert_true(bot_chat_contains(w->bot, "is gone"));
	bot_pump(w->bot, 200);
	g_assert_cmpint(COINS, ==, left);
	says(w, w->bot, "/compute contracts", "Your record is -2");
	/* giving up is breaking it */
	{
		g_autofree gchar *giveup = NULL;

		id = serve(w);
		left = COINS;
		giveup = g_strdup_printf("/compute giveup %u", id);
		says(w, w->bot, giveup, "is gone");
		says(w, w->bot, giveup, "You have no such contract");
		g_assert_cmpint(COINS, ==, left);
	}
}

/* the hotter the sooner; a setting that is off is off */
static void
test_wear(
	World         *w,
	gconstpointer  data
){
	guint cool = 0;
	guint hot = 0;
	guint idle = 0;
	guint i;

	(void)data;
	for (i = 0; i < 4000; i++)
	{
		cool += craft_outages_wear(w->server, 1.0, 45.0, 150.0);
		hot += craft_outages_wear(w->server, 1.0, 57.0, 150.0);
		idle += craft_outages_wear(w->server, 0.0, 45.0, 150.0);
	}
	g_assert_cmpfloat_with_epsilon(cool / 4000.0, 1.0, 0.1);
	g_assert_cmpfloat_with_epsilon(hot / 4000.0, 2.0, 0.1);
	g_assert_cmpfloat_with_epsilon(idle / 4000.0, 0.25, 0.1);
}

/* firewalls hold; without enough of them the racks stand still for a while */
static void
test_break_in(
	World         *w,
	gconstpointer  data
){
	CraftNetHostReport r;
	CraftSession *s = craft_server_find_session(w->server, "Hero");

	(void)data;
	memset(&r, 0, sizeof(r));
	r.kind = CRAFT_NET_HOST_RACK;
	r.id = KEY(4, 0);
	r.at[0] = w->x + 4;
	r.at[1] = 65;
	r.at[2] = w->z;
	r.owner = "Hero";
	r.name = "rack";
	r.firewall = 2;
	craft_internet_block_changed(w->server, w->x + 4, 65, w->z, LRG_VOXEL_AIR, BLOCK("network_cable"));
	craft_internet_host(w->server, &r);
	bot_pump(w->bot, 400);
	craft_internet_host(w->server, &r);
	g_assert_cmpuint(craft_internet_firewalls(w->server, "hero"), ==, 2);
	g_assert_cmpuint(craft_internet_firewalls(w->server, "ann"), ==, 0);
	g_assert_false(craft_internet_is_public(w->server, "hero"));
	g_assert_false(craft_outages_break_in(w->server, s, 2));
	g_assert_false(craft_outages_locked(w->server, "Hero"));
	g_assert_true(craft_outages_break_in(w->server, s, 3));
	g_assert_true(craft_outages_locked(w->server, "Hero"));
	g_assert_false(craft_outages_locked(w->server, "Ann"));
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Somebody broke into your network"));
	/* three hours of a second */
	bot_pump(w->bot, 3400);
	g_assert_false(craft_outages_locked(w->server, "Hero"));
}

/* a rack of three servers at 3; @unit's worn as said */
static CraftBlockEntity *
real_rack(
	World *w,
	guint  worn
){
	CraftBlockEntity *be;
	CraftItemStack st;
	guint i;

	for (i = 0; i < 4; i++)
	{
		g_autofree gchar *line = (i == 0) ? g_strdup_printf("/fill %d 65 %d %d 65 %d rack_full 256", w->x + 3, w->z, w->x + 3, w->z)
		                         : (i == 1) ? g_strdup_printf("/put %d 65 %d server_cpu_1 1 0", w->x + 3, w->z)
		                         : (i == 2) ? g_strdup_printf("/put %d 65 %d server_gpu_2 1 4", w->x + 3, w->z)
		                                    : g_strdup_printf("/put %d 65 %d server_gpu_1 1 10", w->x + 3, w->z);

		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
		bot_pump(w->bot, 200);
	}
	be = craft_region_block_entity_at(craft_server_find_session(w->server, "Hero")->region, w->x + 3, 65, w->z);
	g_assert_nonnull(be);
	g_assert_true(CRAFT_IS_RACK(be));
	st = *craft_inventory_get(craft_block_entity_get_inventory(be), 4);
	g_assert_cmpuint(st.item, ==, ITEM("server_gpu_2"));
	st.damage = (guint16)worn;
	craft_inventory_set(craft_block_entity_get_inventory(be), 4, &st);
	return be;
}

/* worn out it does nothing; a circuit board mends it by half */
static void
test_mend(
	World         *w,
	gconstpointer  data
){
	CraftBlockEntity *be = real_rack(w, 1000);
	CraftInventory *inv = craft_block_entity_get_inventory(be);

	(void)data;
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", w->x + 3, 65, w->z));
	BOT_WAIT(w->bot, g_strcmp0(w->bot->container_kind, "rack") == 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "server:mend", "4"));
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "takes a circuit board"));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/give Hero circuit_board 3"));
	BOT_WAIT(w->bot, bot_count(w->bot, ITEM("circuit_board")) == 3);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "server:mend", "4"));
	BOT_WAIT(w->bot, bot_count(w->bot, ITEM("circuit_board")) == 2);
	g_assert_cmpuint(craft_inventory_get(inv, 4)->damage, ==, 500);
	/* what is not worn, not there or not a unit takes none */
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "server:mend", "0"));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "server:mend", "20"));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "server:mend", "4000000000"));
	bot_pump(w->bot, 300);
	g_assert_cmpuint(bot_count(w->bot, ITEM("circuit_board")), ==, 2);
}

/* an extinguisher in time saves the rack */
static void
test_fire(
	World         *w,
	gconstpointer  data
){
	CraftBlockEntity *be = real_rack(w, 0);
	g_autofree gchar *heat = g_strdup_printf("/compute heat %d 65 %d 140", w->x + 3, w->z);
	guint i;

	(void)data;
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/give Hero fire_extinguisher 1"));
	BOT_WAIT(w->bot, bot_count(w->bot, ITEM("fire_extinguisher")) == 1);
	for (i = 0; i < 9 && w->bot->inv[i].item != ITEM("fire_extinguisher"); i++)
		;
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	/* towards +X, a little down */
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, -90.0, -10.0, TRUE));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", heat));
	bot_pump(w->bot, 400);
	g_assert_cmpfloat(craft_rack_get_temperature(CRAFT_RACK(be)), >, 100.0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "It is out"));
	g_assert_cmpfloat(craft_rack_get_temperature(CRAFT_RACK(be)), <=, 60.0);
	BOT_WAIT(w->bot, w->bot->inv[i].damage == 1);
	g_assert_cmpuint(craft_inventory_get(craft_block_entity_get_inventory(be), 4)->count, ==, 1);
}

/* raiders come for the best of it, and drop it when they are stopped */
static void
test_thieves(
	World         *w,
	gconstpointer  data
){
	CraftBlockEntity *be = real_rack(w, 0);
	CraftInventory *inv = craft_block_entity_get_inventory(be);
	CraftTickRegion *region = craft_server_find_session(w->server, "Hero")->region;
	g_autofree gchar *own = g_strdup_printf("/own %d 65 %d", w->x + 3, w->z);
	guint i;

	(void)data;
	says(w, w->bot, own, "");
	/* they leave alone who is not playing: the one who watches is in creative */
	says(w, w->bot, "/gamemode creative", "");
	bot_pump(w->bot, 300);
	g_assert_cmpuint(craft_outages_rob(w->server, region, be, 2), >, 0);
	for (i = 0; i < 240 && craft_inventory_get(inv, 4)->count > 0; i++)
		bot_pump(w->bot, 250);
	g_assert_cmpuint(craft_inventory_get(inv, 4)->count, ==, 0);
	/* the best went first */
	g_assert_cmpuint(craft_inventory_get(inv, 10)->count, ==, 1);
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "stealing servers out of your rack"));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
#define ADD(name, func, mode) g_test_add("/outages/" name, World, mode, world_setup, func, world_teardown)
	ADD("content", test_content, NULL);
	ADD("broken", test_broken, NULL);
	ADD("wear", test_wear, NULL);
	ADD("break-in", test_break_in, NULL);
	ADD("mend", test_mend, NULL);
	ADD("fire", test_fire, NULL);
	ADD("thieves", test_thieves,
	    "extends: survival\nlabel: Raid test\ndescription: raiders\nworld: { generator: flat }\nfactions: [raiders]\nsystems: { monsters: false }\n");
	return g_test_run();
}
