/* test-zombie-train.c - the zombie train mode (0.76)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A party lives on its train: the first of them founds it at a clear stop,
 * everyone wakes in a bed aboard, strangers get a train and a row of the
 * line of their own, engines and cars cannot be crafted, and all of it is
 * the same after a restart.
 */

#include "librecraft.h"
#include "craft-test-bot.h"
#include "../src/server/craft-server-private.h"
#include "../src/server/craft-railway-private.h"

#include <math.h>
#include <string.h>

typedef struct
{
	gchar       *dir;
	CraftConfig *config;
	CraftServer *server;
	Bot         *bot;
} World;

#define RAIL(w) ((w)->server->railway)
#define WAIT_FOR(bot, seconds, cond) \
	G_STMT_START { \
		gint64 until_ = g_get_monotonic_time() + (gint64)(seconds) * G_USEC_PER_SEC; \
		while (!(cond)) \
		{ \
			if (g_get_monotonic_time() > until_) \
				g_error("%s:%d: not within %d s: %s", __FILE__, __LINE__, (gint)(seconds), #cond); \
			bot_pump(bot, 50); \
		} \
	} G_STMT_END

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
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->inv_updates > 0);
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
setup(
	World         *w,
	gconstpointer  data
){
	(void)data;
	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.mode", "zombie-train", NULL);
	craft_config_set_string(w->config, "server.world.seed", "librecraft", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 4, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	start(w);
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
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

static void
say(
	Bot         *bot,
	const gchar *line
){
	bot_send(bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(bot, 200);
}

/* a train of @owner: how many there are, the cars of the last, where its first car is, its fuel */
static guint
trains_of(
	World       *w,
	const gchar *owner,
	guint       *cars,
	gdouble     *pos,
	gdouble     *fuel
){
	GHashTableIter iter;
	gpointer v;
	guint n = 0;

	g_rec_mutex_lock(&RAIL(w)->lock);
	g_hash_table_iter_init(&iter, RAIL(w)->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;
		gdouble yaw;

		if (g_strcmp0(t->owner, owner) != 0)
			continue;
		n++;
		if (cars != NULL)
			*cars = t->cars->len;
		if (pos != NULL)
			craft_train_car_pose(RAIL(w), t, 0, pos, &yaw);
		if (fuel != NULL)
			*fuel = g_array_index(t->cars, TrainCar, 0).fuel;
	}
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return n;
}

static CraftSession *
session(
	World       *w,
	const gchar *name
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, w->server->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (g_strcmp0(((CraftSession *)v)->name, name) == 0)
			return v;
	return NULL;
}

/* blocks from a player to @at, by the server's word */
static gdouble
away(
	World         *w,
	const gchar   *name,
	const gdouble *at
){
	CraftSession *s = session(w, name);

	return (s != NULL) ? sqrt((s->pos[0] - at[0]) * (s->pos[0] - at[0]) + (s->pos[2] - at[2]) * (s->pos[2] - at[2])) : 1e9;
}

/* whether @who is of the party @owner's train belongs to */
static gboolean
may_drive(
	World       *w,
	const gchar *owner,
	const gchar *who
){
	GHashTableIter iter;
	gpointer v;
	gboolean may = FALSE;

	g_rec_mutex_lock(&RAIL(w)->lock);
	g_hash_table_iter_init(&iter, RAIL(w)->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (g_strcmp0(((Train *)v)->owner, owner) == 0)
			may = ((Train *)v)->party != 0 && ((Train *)v)->party == session(w, who)->party_id;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return may;
}

/* 1. one joins: a railcar and a living car, part of a tank, and they are aboard */
static void
test_founded(
	World         *w,
	gconstpointer  data
){
	guint cars = 0;
	gdouble at[3] = { 0.0, 0.0, 0.0 };
	gdouble fuel = 0.0;

	(void)data;
	WAIT_FOR(w->bot, 30, trains_of(w, "Hero", &cars, at, &fuel) == 1 && cars == 2);
	WAIT_FOR(w->bot, 30, away(w, "Hero", at) < 30.0);
	g_assert_cmpfloat(fuel, >, 1000.0);
	g_assert_cmpfloat(fuel, <, 5000.0);
	/* no second one, however long one waits */
	bot_pump(w->bot, 3000);
	g_assert_cmpuint(trains_of(w, "Hero", NULL, NULL, NULL), ==, 1);
	g_assert_cmpuint(RAIL(w)->bases->len, ==, 1);
}

/* how many of @item lie in the cabinets of the car @s lives in; -1: no such car */
static gint
in_the_car(
	World        *w,
	CraftSession *s,
	const gchar  *item,
	gboolean     *warm
){
	CraftVehicle *v = g_hash_table_lookup(w->server->car_rooms, &s->spawn_vehicle);
	CraftBlockEntity *cargo = (v != NULL) ? craft_vehicle_get_cargo(v) : NULL;
	guint16 id = craft_item_registry_lookup(w->server->items, item);
	gint n = 0;
	guint i;

	if (cargo == NULL)
		return -1;
	*warm = ((CraftCamper *)craft_vehicle_get_camper(v))->climate;
	for (i = 0; i < craft_inventory_get_size(craft_block_entity_get_inventory(cargo)); i++)
	{
		const CraftItemStack *st = craft_inventory_get(craft_block_entity_get_inventory(cargo), i);

		n += (!craft_item_stack_is_empty(st) && st->item == id) ? st->count : 0;
	}
	return n;
}

/* 1b. what one begins with (0.119): a pistol and a bat at hand, with rounds and
 * torches, a heater that runs, and a long gun with eight rounds in the car.
 * Once: who dies has the knife, and who joins the party finds no second one */
static void
test_outfit(
	World         *w,
	gconstpointer  data
){
#define HAS(NAME) bot_count(b, craft_item_registry_lookup(w->server->items, (NAME)))
	Bot *b = w->bot;
	Bot *other;
	gboolean warm = FALSE;
	guint i;

	(void)data;
	WAIT_FOR(b, 30, session(w, "Hero") != NULL && session(w, "Hero")->has_spawn && in_the_car(w, session(w, "Hero"), "lever_rifle", &warm) == 1);
	g_assert_true(warm);
	g_assert_cmpint(in_the_car(w, session(w, "Hero"), "round_44_fmj", &warm), ==, 8);
	g_assert_cmpint(in_the_car(w, session(w, "Hero"), "winter_coat", &warm), ==, 1);
	WAIT_FOR(b, 10, HAS("pistol") == 1 && HAS("round_9mm_fmj") == 20 && HAS("torch") == 6);
	/* the bat in its slot, and nothing at one's feet */
	g_assert_cmpuint(b->inv[3].item, ==, craft_item_registry_lookup(w->server->items, "baseball_bat"));
	g_assert_cmpuint(HAS("pocket_knife"), ==, 1);
	g_assert_false(bot_chat_contains(b, "fell at your feet"));
	/* food, water and torches have a key */
	for (i = 4; i < 9; i++)
		if (b->inv[i].item == craft_item_registry_lookup(w->server->items, "torch"))
			break;
	g_assert_cmpuint(i, <, 9);
	/* somebody else in the party: a kit of their own, and the car as it was */
	other = bot_join(w->server, "Other");
	say(b, "/party invite Other");
	say(other, "/party join");
	WAIT_FOR(other, 20, session(w, "Other")->has_spawn && session(w, "Other")->spawn_vehicle == session(w, "Hero")->spawn_vehicle);
	g_assert_cmpint(in_the_car(w, session(w, "Hero"), "lever_rifle", &warm), ==, 1);
	bot_free(other);
	/* dead and back: what one had lies with the body, and no second pistol */
	say(b, "/kill");
	WAIT_FOR(b, 10, b->dead);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	WAIT_FOR(b, 20, !b->dead && HAS("canned_beans") == 1);
	bot_pump(b, 500);
	g_assert_cmpuint(HAS("pistol"), ==, 0);
	g_assert_cmpuint(HAS("torch"), ==, 0);
#undef HAS
}

/* 2. a stranger has a train on another row; a friend shares the first */
static void
test_party(
	World         *w,
	gconstpointer  data
){
	gdouble a[3] = { 0.0, 0.0, 0.0 };
	gdouble b[3] = { 0.0, 0.0, 0.0 };
	Bot *other;

	(void)data;
	WAIT_FOR(w->bot, 30, trains_of(w, "Hero", NULL, a, NULL) == 1);
	other = bot_join(w->server, "Other");
	WAIT_FOR(other, 30, trains_of(w, "Other", NULL, b, NULL) == 1);
	g_assert_cmpfloat(fabs(a[2] - b[2]), >, 500.0);
	WAIT_FOR(other, 30, away(w, "Other", b) < 30.0);
	/* the other joins: aboard the first train, their bed there, and they may drive it */
	say(w->bot, "/party invite Other");
	say(other, "/party join");
	WAIT_FOR(other, 10, away(w, "Other", a) < 30.0);
	g_assert_true(may_drive(w, "Hero", "Other"));
	g_assert_cmpuint(session(w, "Other")->spawn_vehicle, ==, session(w, "Hero")->spawn_vehicle);
	g_assert_true(memcmp(session(w, "Other")->spawn_cell, session(w, "Hero")->spawn_cell, sizeof(gint) * 3) != 0);
	/* they leave: no longer theirs to drive, their bed is on their own, and they stay where they are */
	say(other, "/party leave");
	WAIT_FOR(other, 10, session(w, "Other")->has_spawn);
	g_assert_cmpuint(session(w, "Other")->spawn_vehicle, !=, session(w, "Hero")->spawn_vehicle);
	g_assert_cmpfloat(away(w, "Other", a), <, 60.0);
	bot_pump(other, 1500);
	g_assert_false(may_drive(w, "Hero", "Other"));
	bot_free(other);
}

/* 3. the same train, base and bed after a restart */
static void
test_restart(
	World         *w,
	gconstpointer  data
){
	gdouble a[3] = { 0.0, 0.0, 0.0 };
	gdouble b[3] = { 0.0, 0.0, 0.0 };
	guint cars = 0;

	(void)data;
	WAIT_FOR(w->bot, 30, trains_of(w, "Hero", NULL, a, NULL) == 1 && away(w, "Hero", a) < 30.0);
	stop(w);
	start(w);
	bot_pump(w->bot, 3000);
	g_assert_cmpuint(trains_of(w, "Hero", &cars, b, NULL), ==, 1);
	g_assert_cmpuint(cars, ==, 2);
	g_assert_cmpfloat(fabs(a[0] - b[0]) + fabs(a[2] - b[2]), <, 1.0);
	g_assert_cmpfloat(away(w, "Hero", b), <, 30.0);
}

/* 4. rolling stock is found, not made; everything else is as it was */
static void
test_found_not_made(
	World         *w,
	gconstpointer  data
){
	guint16 car = craft_item_registry_lookup(w->server->items, "boxcar");
	guint16 engine = craft_item_registry_lookup(w->server->items, "diesel_locomotive");

	(void)data;
	g_assert_cmpuint(car, !=, CRAFT_ITEM_NONE);
	g_assert_false(craft_progression_allows(w->server, "Hero", FALSE, car));
	g_assert_false(craft_progression_allows(w->server, NULL, FALSE, engine));
	g_assert_true(craft_progression_allows(w->server, "Hero", TRUE, car));
	g_assert_true(craft_progression_allows(w->server, "Hero", FALSE, craft_item_registry_lookup(w->server->items, "stick")));
}

/* (0.121) the guide speaks of the horde where one follows, and only there */
static void
test_calm(
	World         *w,
	gconstpointer  data
){
	guint i;

	(void)data;
	for (i = 0; i < 6 && g_strcmp0(w->bot->guide_title, "Fill the tank") != 0; i++)
	{
		guint had = w->bot->guide_packets;

		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/guide skip"));
		WAIT_FOR(w->bot, 10, w->bot->guide_packets > had);
	}
	g_assert_cmpstr(w->bot->guide_title, ==, "Fill the tank");
	g_assert_nonnull(strstr(w->bot->guide_text, "horde"));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/pursuit off"));
	WAIT_FOR(w->bot, 10, strstr(w->bot->guide_text, "horde") == NULL);
	g_assert_cmpstr(w->bot->guide_title, ==, "Fill the tank");
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/pursuit easy"));
	WAIT_FOR(w->bot, 10, strstr(w->bot->guide_text, "horde") != NULL);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/zombie-train/founded", World, NULL, setup, test_founded, teardown);
	g_test_add("/zombie-train/calm", World, NULL, setup, test_calm, teardown);
	g_test_add("/zombie-train/outfit", World, NULL, setup, test_outfit, teardown);
	g_test_add("/zombie-train/party", World, NULL, setup, test_party, teardown);
	g_test_add("/zombie-train/restart", World, NULL, setup, test_restart, teardown);
	g_test_add("/zombie-train/found-not-made", World, NULL, setup, test_found_not_made, teardown);
	return g_test_run();
}
