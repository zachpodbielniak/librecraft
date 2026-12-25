/* test-let.c - compute let to other players (0.90)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "librecraft.h"
#include "../src/server/craft-server-private.h"
#include "../src/server/craft-economy.h"
#include "craft-test-bot.h"

#include <math.h>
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

	(void)data;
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
	/* an hour of five seconds */
	craft_config_set_int(w->config, "server.compute.lease_hour_seconds", 5, NULL);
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

/* blocks from (dx, dz) to (ex, ez) as the net sees them; NULL takes cable away */
static void
lay(
	World       *w,
	gint         dx,
	gint         dz,
	gint         ex,
	gint         ez,
	const gchar *block
){
	gint x;
	gint z;

	for (x = dx; x <= ex; x++)
		for (z = dz; z <= ez; z++)
			craft_internet_block_changed(w->server, w->x + x, 65, w->z + z, block != NULL ? LRG_VOXEL_AIR : BLOCK("network_cable"),
			                             block != NULL ? BLOCK(block) : LRG_VOXEL_AIR);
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

/* Hero's rack of 100 TF at 4, their computer at 0, Ann's at 2, one cable */
static Bot *
street(
	World *w
){
	Bot *ann;

	lay(w, 0, 0, 4, 0, "network_cable");
	machine(w, 0, 0, "Hero", "desk");
	machine(w, 2, 0, "Ann", "desk");
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	ann = bot_join(w->server, "Ann");
	BOT_WAIT(ann, ann->id != 0);
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Ann", 1000, "granted", NULL));
	bot_pump(w->bot, 400);
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	return ann;
}

/* what is let, to whom, and what it leaves the owner */
static void
test_lease(
	World         *w,
	gconstpointer  data
){
	Bot *ann = street(w);

	(void)data;
	g_assert_cmpfloat(reach(w, 0, "hero"), ==, 100.0);
	g_assert_cmpfloat(reach(w, 2, "ann"), ==, 0.0);
	says(w, ann, "/compute offers", "Nobody lets compute");
	says(w, w->bot, "/compute let 60 5", "Offer 1: 60 TF at 5 coins an hour for 10 TF, for everybody");
	says(w, w->bot, "/compute let 60 0.5", "/compute let TF PRICE");
	says(w, w->bot, "/compute let 60 -5", "/compute let TF PRICE");
	says(w, w->bot, "/compute lease 1 10", "no such offer for you");
	says(w, ann, "/compute offers", "1: Hero, 60 TF, 5 coins an hour for 10 TF");
	says(w, ann, "/compute lease 1 70", "Of that offer 60 TF are left");
	says(w, ann, "/compute lease 1 nan", "Of that offer 60 TF are left");
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	says(w, ann, "/compute lease 1 40", "40 TF of Hero's for 20 coins an hour");
	g_assert_cmpint(craft_economy_balance(w->server, "Ann"), ==, 980);
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	g_assert_cmpfloat(reach(w, 2, "ann"), ==, 40.0);
	g_assert_cmpfloat(reach(w, 0, "hero"), ==, 60.0);
	/* nobody else's, and nobody else's door: only the racks */
	g_assert_cmpfloat(reach(w, 2, "bob"), ==, 0.0);
	g_assert_false(craft_internet_reaches(w->server, KEY(2, 0), KEY(4, 0), NULL, NULL, NULL));
	/* racks kept for the owner's own AI are not let */
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_AI);
	g_assert_cmpfloat(reach(w, 2, "ann"), ==, 0.0);
	bot_free(ann);
}

/* an hour's money: to the owner for what was there, back for what was not */
static void
test_money(
	World         *w,
	gconstpointer  data
){
	Bot *ann = street(w);
	gint64 hero;
	gint64 all;

	(void)data;
	all = craft_economy_balance(w->server, "Ann") + craft_economy_balance(w->server, "Hero");
	says(w, w->bot, "/compute let 100 10", "Offer 1");
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	says(w, ann, "/compute lease 1 100", "for 100 coins an hour");
	g_assert_cmpint(craft_economy_balance(w->server, "Ann"), ==, 900);
	seconds(w, 7, 100.0);
	hero = craft_economy_balance(w->server, "Hero");
	/* (the seconds of a loaded machine may slip by one) */
	g_assert_cmpint(hero, >=, 60);
	g_assert_cmpint(hero + craft_economy_balance(w->server, "Ann"), ==, all - 100);
	/* the racks go dark: what is not served is not paid */
	seconds(w, 14, 0.0);
	g_assert_cmpint(craft_economy_balance(w->server, "Hero"), <=, hero + 100);
	hero = craft_economy_balance(w->server, "Hero");
	seconds(w, 6, 0.0);
	g_assert_cmpint(craft_economy_balance(w->server, "Hero"), ==, hero);
	/* the renter leaves: the hour paid ahead comes back, and not a coin is lost */
	says(w, ann, "/compute leases", "Ann from hero");
	says(w, ann, "/compute end 2", "The lease is over");
	bot_pump(w->bot, 300);
	g_assert_cmpint(craft_economy_balance(w->server, "Hero") + craft_economy_balance(w->server, "Ann"), ==, all);
	says(w, ann, "/compute end 2", "no such lease");
	bot_free(ann);
}

/* who cannot pay the next hour has no lease; a withdrawn offer ends with the hour */
static void
test_broke(
	World         *w,
	gconstpointer  data
){
	Bot *ann = street(w);

	(void)data;
	g_assert_true(craft_economy_transfer(w->server, "Ann", "@bank", 890, "taxes", NULL));
	says(w, w->bot, "/compute let 100 20", "Offer 1");
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	says(w, ann, "/compute lease 1 100", "The first hour costs 200 coins");
	g_assert_cmpint(craft_economy_balance(w->server, "Ann"), ==, 110);
	says(w, ann, "/compute lease 1 50", "for 100 coins an hour");
	g_ptr_array_set_size(ann->chat, 0);
	seconds(w, 8, 100.0);
	BOT_WAIT(ann, bot_chat_contains(ann, "You cannot pay for hero's compute any longer"));
	g_assert_cmpint(craft_economy_balance(w->server, "Ann"), >=, 0);
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	g_assert_cmpfloat(reach(w, 2, "ann"), ==, 0.0);
	/* shared for nothing, with one player */
	says(w, w->bot, "/compute share 30 Ann", "30 TF for nothing");
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	says(w, ann, "/compute lease 3 30", "for 0 coins an hour");
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	g_assert_cmpfloat(reach(w, 2, "ann"), ==, 30.0);
	says(w, ann, "/compute unlet 3", "You have no such offer");
	says(w, w->bot, "/compute unlet 3", "leases of it end with this hour");
	seconds(w, 8, 100.0);
	g_assert_cmpfloat(reach(w, 2, "ann"), ==, 0.0);
	bot_free(ann);
}

/* a restart in the middle of an hour: the lease and what is held go on */
static void
test_restart(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	Bot *ann = street(w);
	gint64 all = craft_economy_balance(w->server, "Ann") + craft_economy_balance(w->server, "Hero");

	(void)data;
	says(w, w->bot, "/compute let 100 10 Ann", "for Ann");
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	says(w, ann, "/compute lease 1 100", "for 100 coins an hour");
	bot_free(ann);
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0);
	ann = bot_join(w->server, "Ann");
	BOT_WAIT(ann, ann->id != 0);
	says(w, ann, "/compute leases", "Ann from hero, 100 TF, 100 coins an hour");
	says(w, ann, "/compute end 2", "The lease is over");
	bot_pump(w->bot, 300);
	g_assert_cmpint(craft_economy_balance(w->server, "Hero") + craft_economy_balance(w->server, "Ann"), ==, all);
	{
		g_autofree gchar *page = craft_let_html(w->server);

		/* what is for Ann alone is nobody else's business */
		g_assert_nonnull(strstr(page, "Nobody lets compute now"));
	}
	bot_free(ann);
}

/* what the review found: a name that means a party, racks nobody gets to,
 * more than there is, and a coin for an hour that was begun */
static void
test_tricks(
	World         *w,
	gconstpointer  data
){
	Bot *ann = street(w);
	Bot *party;
	gint64 before;

	(void)data;
	says(w, w->bot, "/compute let 500 1", "You have 100 TF running that others may use");
	/* somebody who calls themself so is not one */
	party = bot_join(w->server, "party");
	BOT_WAIT(party, party->id != 0);
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	says(w, w->bot, "/compute share 30 party", "30 TF for nothing");
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	says(w, party, "/compute lease 1 10", "no such offer for you");
	bot_free(party);
	/* no way to the racks, no lease */
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	says(w, w->bot, "/compute let 40 1", "Offer 2");
	lay(w, 3, 0, 3, 0, NULL);
	bot_pump(w->bot, 1500);
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	says(w, ann, "/compute lease 2 10", "No computer of yours reaches that much of Hero's racks");
	lay(w, 3, 0, 3, 0, "network_cable");
	bot_pump(w->bot, 1500);
	/* a small rack on the cable does not sell a big one that is not */
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	rack(w, 8, "Hero", 900.0, CRAFT_RACK_JOB_ANY);
	says(w, w->bot, "/compute let 500 1 Ann", "Offer 3");
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	rack(w, 8, "Hero", 900.0, CRAFT_RACK_JOB_ANY);
	says(w, ann, "/compute lease 3 500", "No computer of yours reaches that much of Hero's racks");
	/* one coin an hour: ended after a second or two it is still a coin */
	before = craft_economy_balance(w->server, "Hero");
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	says(w, ann, "/compute lease 2 10", "for 1 coins an hour");
	seconds(w, 2, 100.0);
	says(w, ann, "/compute end 4", "The lease is over");
	bot_pump(w->bot, 300);
	g_assert_cmpint(craft_economy_balance(w->server, "Hero"), ==, before + 1);
	/* (0.91) and in librecoin */
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	says(w, w->bot, "/compute let 20 5lc", "20 TF at 5 librecoin an hour");
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	says(w, ann, "/compute lease 5 20", "Not enough librecoin");
	g_assert_true(craft_economy_transfer_in(w->server, CRAFT_CURRENCY_LIBRECOIN, "@bank", "Ann", 30, "granted", NULL));
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	says(w, ann, "/compute lease 5 20", "for 10 librecoin an hour");
	g_assert_cmpint(craft_economy_balance_in(w->server, CRAFT_CURRENCY_LIBRECOIN, "Ann"), ==, 20);
	seconds(w, 2, 100.0);
	says(w, ann, "/compute end 6", "The lease is over");
	bot_pump(w->bot, 300);
	g_assert_cmpint(craft_economy_balance_in(w->server, CRAFT_CURRENCY_LIBRECOIN, "Ann") +
	                craft_economy_balance_in(w->server, CRAFT_CURRENCY_LIBRECOIN, "Hero"), ==, 30);
	g_assert_cmpint(craft_economy_balance_in(w->server, CRAFT_CURRENCY_LIBRECOIN, "Hero"), >, 0);
	bot_free(ann);
}

/* the cable is cut: the renter does not pay for what they cannot reach */
static void
test_cut(
	World         *w,
	gconstpointer  data
){
	Bot *ann = street(w);
	gint64 hero;

	(void)data;
	says(w, w->bot, "/compute let 100 10", "Offer 1");
	rack(w, 4, "Hero", 100.0, CRAFT_RACK_JOB_ANY);
	says(w, ann, "/compute lease 1 100", "for 100 coins an hour");
	lay(w, 3, 0, 3, 0, NULL);
	/* the hour it was cut in, and one more */
	seconds(w, 12, 100.0);
	/* what is not paid for is not had either */
	g_assert_cmpfloat(reach(w, 2, "ann"), ==, 0.0);
	hero = craft_economy_balance(w->server, "Hero");
	seconds(w, 8, 100.0);
	g_assert_cmpint(craft_economy_balance(w->server, "Hero"), ==, hero);
	/* and it is not kept from others for ever */
	says(w, ann, "/compute leases", "You lease nothing");
	g_assert_cmpint(craft_economy_balance(w->server, "Hero") + craft_economy_balance(w->server, "Ann"), ==, 1000);
	bot_free(ann);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
#define ADD(name, func) g_test_add("/let/" name, World, NULL, world_setup, func, world_teardown)
	ADD("lease", test_lease);
	ADD("money", test_money);
	ADD("broke", test_broke);
	ADD("restart", test_restart);
	ADD("tricks", test_tricks);
	ADD("cut", test_cut);
	return g_test_run();
}
