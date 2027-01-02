/* test-train-horde.c - what follows a train one lives on, and what it is fitted with (0.76)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The horde gets closer while the train stands, at the world's own pace or
 * not at all, and falls behind while it runs; it waits for people.  When it
 * is there real zombies come, no more than the cap; a closed car keeps them
 * out until it is broken open; they climb on and are thrown off; steel mends
 * what they did.  Parts change an engine's figures and come off with it, and
 * a hand trolley can always be made.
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
	craft_server_start(w->server, FALSE, &error);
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
	craft_config_set_int(w->config, "server.gameplay.spawn_protection", 0, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	/* (0.77) nor a patrol shooting the player at a stop */
	craft_config_set_boolean(w->config, "server.gameplay.territory", FALSE, NULL);
	craft_config_set_string(w->config, "server.gameplay.inventory", "classic", NULL);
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


/* Hero's train and the car of @kind in it, under the lock */
static Train *
train_of(
	World       *w,
	const gchar *kind,
	TrainCar   **car,
	guint       *index
){
	GHashTableIter iter;
	gpointer v;
	guint i;

	g_hash_table_iter_init(&iter, RAIL(w)->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;

		if (g_strcmp0(t->owner, "Hero") != 0)
			continue;
		for (i = 0; i < t->cars->len; i++)
		{
			TrainCar *c = &g_array_index(t->cars, TrainCar, i);

			if (g_strcmp0(craft_rolling_stock_table_get(RAIL(w)->stock, c->kind)->name, kind) == 0)
			{
				*car = c;
				if (index != NULL)
					*index = i;
				return t;
			}
		}
	}
	return NULL;
}

static void
aboard(
	World *w
){
	gdouble at[3] = { 0.0, 0.0, 0.0 };

	WAIT_FOR(w->bot, 30, trains_of(w, "Hero", NULL, at, NULL) == 1);
	WAIT_FOR(w->bot, 30, away(w, "Hero", at) < 30.0 && session(w, "Hero")->has_spawn);
	bot_pump(w->bot, 500);
}

static gdouble
chase_of(
	World *w
){
	gdouble c;

	g_rec_mutex_lock(&RAIL(w)->lock);
	c = ((TrainBase *)g_ptr_array_index(RAIL(w)->bases, 0))->chase;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return c;
}

static void
set_chase(
	World   *w,
	gdouble  c
){
	g_rec_mutex_lock(&RAIL(w)->lock);
	((TrainBase *)g_ptr_array_index(RAIL(w)->bases, 0))->chase = c;
	g_rec_mutex_unlock(&RAIL(w)->lock);
}

static void
set_hurt(
	World       *w,
	const gchar *kind,
	gdouble      hurt
){
	TrainCar *car = NULL;

	g_rec_mutex_lock(&RAIL(w)->lock);
	g_assert_nonnull(train_of(w, kind, &car, NULL));
	car->hurt = hurt;
	g_rec_mutex_unlock(&RAIL(w)->lock);
}

static gdouble
hurt_of(
	World       *w,
	const gchar *kind
){
	TrainCar *car = NULL;
	gdouble h;

	g_rec_mutex_lock(&RAIL(w)->lock);
	g_assert_nonnull(train_of(w, kind, &car, NULL));
	h = car->hurt;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return h;
}

/* zombies the bot sees, and how many of them stand on a car's roof */
static guint
zombies(
	World *w
){
	GHashTableIter iter;
	gpointer v;
	guint n = 0;

	g_hash_table_iter_init(&iter, w->bot->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (g_str_has_prefix((const gchar *)v, "zombie"))
			n++;
	return n;
}

static void
give(
	World       *w,
	const gchar *item,
	guint        n
){
	g_autofree gchar *line = g_strdup_printf("/give Hero %s %u", item, n);
	guint16 id = craft_item_registry_lookup(w->server->items, item);
	guint i;

	say(w->bot, line);
	BOT_WAIT(w->bot, bot_count(w->bot, id) >= n);
	for (i = 0; i < 9; i++)
		if (w->bot->inv[i].item == id && w->bot->inv[i].count > 0)
		{
			bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
			bot_pump(w->bot, 150);
			return;
		}
	/* (0.119) the first nine have what one begins with: it changes places with
	 * one of them, by clicks, as this is the inventory of 36 slots */
	for (i = 9; i < G_N_ELEMENTS(w->bot->inv); i++)
		if (w->bot->inv[i].item == id && w->bot->inv[i].count > 0)
		{
			bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", i, (guint)CRAFT_CLICK_LEFT));
			bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 4u, (guint)CRAFT_CLICK_LEFT));
			bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", i, (guint)CRAFT_CLICK_LEFT));
			BOT_WAIT(w->bot, w->bot->inv[4].item == id);
			bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", 4u));
			bot_pump(w->bot, 150);
			return;
		}
	g_assert_not_reached();
}

static void
use_car(
	World       *w,
	const gchar *kind,
	guint        how
){
	TrainCar *car = NULL;
	guint index = 0;
	guint id;
	gdouble at[3];
	gdouble yaw;
	g_autofree gchar *line = NULL;

	g_rec_mutex_lock(&RAIL(w)->lock);
	{
		Train *t = train_of(w, kind, &car, &index);

		g_assert_nonnull(t);
		id = t->id;
		craft_train_car_pose(RAIL(w), t, index, at, &yaw);
	}
	g_rec_mutex_unlock(&RAIL(w)->lock);
	line = g_strdup_printf("/tp %.1f %.1f %.1f", at[0], at[1] + 1.5, at[2] + 4.5);
	say(w->bot, line);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, index, how));
	bot_pump(w->bot, 300);
}

/* 1. its pace: none when off, the setting is kept, faster by night, a shot brings it closer */
static void
test_pace(
	World         *w,
	gconstpointer  data
){
	gdouble a;
	gdouble b;
	gdouble at[3] = { 0.0, 0.0, 0.0 };

	(void)data;
	aboard(w);
	say(w->bot, "/time set 6000");
	say(w->bot, "/pursuit");
	g_assert_true(bot_chat_contains(w->bot, "pursuit: normal"));
	set_chase(w, 10.0);
	bot_pump(w->bot, 4000);
	a = chase_of(w);
	g_assert_cmpfloat(a, >, 10.2);
	g_assert_cmpfloat(a, <, 12.0);
	say(w->bot, "/pursuit off");
	bot_pump(w->bot, 1200);
	a = chase_of(w);
	bot_pump(w->bot, 3000);
	g_assert_cmpfloat(chase_of(w), ==, a);
	trains_of(w, "Hero", NULL, at, NULL);
	craft_train_horde_noise(w->server, at, 5000.0);
	bot_pump(w->bot, 1500);
	g_assert_cmpfloat(chase_of(w), ==, a);
	/* the world remembers, and so does the horde */
	set_chase(w, 40.0);
	stop(w);
	start(w);
	aboard(w);
	g_assert_cmpint(craft_train_horde_pursuit(w->server), ==, CRAFT_PURSUIT_OFF);
	g_assert_cmpfloat(fabs(chase_of(w) - 40.0), <, 0.2);
	say(w->bot, "/pursuit hard");
	say(w->bot, "/pursuit sideways");
	g_assert_cmpint(craft_train_horde_pursuit(w->server), ==, CRAFT_PURSUIT_HARD);
	b = chase_of(w);
	craft_train_horde_noise(w->server, at, 1000.0);
	WAIT_FOR(w->bot, 5, chase_of(w) > b + 11.0);
	/* a noise far away is nobody's business */
	at[0] += 2000.0;
	b = chase_of(w);
	craft_train_horde_noise(w->server, at, 5000.0);
	bot_pump(w->bot, 1500);
	/* (heard, it would be at 100; the rest is the time a busy machine takes) */
	g_assert_cmpfloat(chase_of(w), <, b + 20.0);
	say(w->bot, "/pursuit mode");
	g_assert_cmpint(craft_train_horde_pursuit(w->server), ==, CRAFT_PURSUIT_NORMAL);
}

/* 1b. (0.120) what the New World screen chose is what the world is: with the
 * horde off nothing follows and no countdown comes, now and when it is
 * opened again */
static void
test_chosen(
	World         *w,
	gconstpointer  data
){
	g_autoptr(CraftLevelInfo) level = craft_level_info_new();
	g_autoptr(GError) error = NULL;
	guint round;

	(void)data;
	stop(w);
	bot_rm_rf(w->dir);
	g_free(level->name);
	level->name = g_strdup("Chosen");
	g_free(level->mode);
	level->mode = g_strdup("zombie-train");
	g_free(level->generator);
	level->generator = g_strdup("mode");
	level->seed = 55;
	level->game_mode = CRAFT_GAME_MODE_SURVIVAL;
	level->difficulty = CRAFT_DIFFICULTY_HARD;
	level->hardcore = TRUE;
	level->pursuit = CRAFT_PURSUIT_OFF;
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	craft_server_set_new_level(w->server, level);
	craft_server_start(w->server, FALSE, &error);
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->inv_updates > 0);
	for (round = 0; round < 2; round++)
	{
		const CraftLevelInfo *l = w->server->level;

		g_assert_cmpstr(l->name, ==, "Chosen");
		g_assert_cmpstr(l->mode, ==, "zombie-train");
		g_assert_cmpuint(l->seed, ==, 55);
		g_assert_cmpint(l->game_mode, ==, CRAFT_GAME_MODE_SURVIVAL);
		g_assert_cmpint(l->difficulty, ==, CRAFT_DIFFICULTY_HARD);
		g_assert_true(l->hardcore);
		g_assert_cmpint(l->pursuit, ==, CRAFT_PURSUIT_OFF);
		g_assert_cmpint(craft_train_horde_pursuit(w->server), ==, CRAFT_PURSUIT_OFF);
		aboard(w);
		bot_pump(w->bot, 3500);
		g_assert_cmpfloat(chase_of(w), ==, 0.0);
		g_assert_cmpuint(w->bot->hordes, ==, 0);
		stop(w);
		start(w);
	}
}

/* the car whose room somebody stands in, as the server has it; NULL: none */
static gboolean
in_room(
	World       *w,
	const gchar *who
){
	const CraftSession *s = session(w, who);
	gboolean in;

	g_rec_mutex_lock(&RAIL(w)->lock);
	in = s != NULL && s->region != NULL && craft_mobile_grid_aboard(s->region, s->pos) != NULL;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return in;
}

static void
set_rolling(
	World   *w,
	gdouble  speed
){
	TrainCar *car = NULL;
	guint index = 0;
	Train *t;

	g_rec_mutex_lock(&RAIL(w)->lock);
	t = train_of(w, "gasoline_railcar", &car, &index);
	g_assert_nonnull(t);
	t->speed = speed;
	t->moving = 1;
	t->reverser = 1;
	t->throttle = (speed > 0.0) ? 1.0 : 0.0;
	t->brake = 0.0;
	g_rec_mutex_unlock(&RAIL(w)->lock);
}

/* 1c. (0.121) from the cab into the car behind and back, while it runs: what
 * the client still says from its seat does not put one before the engine */
static void
test_through(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gdouble seat[3];
	guint i;

	(void)data;
	aboard(w);
	say(b, "/pursuit off");
	say(b, "/weather clear 100000");
	use_car(w, "gasoline_railcar", 0);
	WAIT_FOR(b, 10, b->train_ride != 0 && b->train_driving);
	set_rolling(w, 14.0);
	bot_pump(b, 400);
	memcpy(seat, session(w, "Hero")->pos, sizeof(seat));
	/* in, and a word from the seat right behind it */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 1u));
	for (i = 0; i < 4; i++)
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", seat[0], seat[1], seat[2], 0.0, 0.0, TRUE));
	WAIT_FOR(b, 10, b->train_ride == 0);
	bot_pump(b, 600);
	g_assert_true(in_room(w, "Hero"));
	g_assert_false(b->dead);
	g_assert_cmpfloat(session(w, "Hero")->health, >, 19.0);
	/* and back to the controls */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 1u));
	WAIT_FOR(b, 10, b->train_ride != 0 && b->train_driving);

	/* out beside it while it rolls: hurt by nothing but what one does oneself */
	set_rolling(w, 8.0);
	bot_pump(b, 200);
	memcpy(seat, session(w, "Hero")->pos, sizeof(seat));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0u));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", seat[0], seat[1], seat[2], 0.0, 0.0, TRUE));
	WAIT_FOR(b, 10, b->train_ride == 0);
	bot_pump(b, 300);
	g_assert_false(bot_chat_contains(b, "died: a train"));
	g_assert_cmpfloat(session(w, "Hero")->health, >, 19.0);
	/* on one's own feet there is nothing to go through */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 1u));
	bot_pump(b, 300);
	g_assert_cmpuint(b->train_ride, ==, 0);
	set_rolling(w, 0.0);
}

/* 1d. (0.121) who leaves the game at the controls of a running train comes back
 * aboard it, not before it: with others there, and when the world was shut */
static void
test_comes_back(
	World         *w,
	gconstpointer  data
){
	TrainCar *car = NULL;
	guint index = 0;
	Bot *mate;

	(void)data;
	aboard(w);
	say(w->bot, "/pursuit off");
	use_car(w, "gasoline_railcar", 0);
	WAIT_FOR(w->bot, 10, w->bot->train_ride != 0 && w->bot->train_driving);
	mate = bot_join(w->server, "Mate");
	WAIT_FOR(mate, 20, mate->id != 0);
	set_rolling(w, 12.0);
	bot_pump(w->bot, 300);
	bot_free(w->bot);
	bot_pump(mate, 1500);
	/* nobody drives it: it is braked */
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_assert_cmpfloat(train_of(w, "gasoline_railcar", &car, &index)->throttle, ==, 0.0);
	g_rec_mutex_unlock(&RAIL(w)->lock);
	w->bot = bot_join(w->server, "Hero");
	WAIT_FOR(w->bot, 20, w->bot->id != 0);
	WAIT_FOR(w->bot, 20, in_room(w, "Hero") || w->bot->train_ride != 0);
	bot_pump(w->bot, 1000);
	g_assert_false(w->bot->dead);
	g_assert_cmpfloat(session(w, "Hero")->health, >, 19.0);
	bot_free(mate);

	/* the world shut and opened again */
	if (w->bot->train_ride == 0)
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 1u));
	WAIT_FOR(w->bot, 10, w->bot->train_ride != 0 && w->bot->train_driving);
	set_rolling(w, 12.0);
	bot_pump(w->bot, 300);
	stop(w);
	start(w);
	WAIT_FOR(w->bot, 20, in_room(w, "Hero") || w->bot->train_ride != 0);
	bot_pump(w->bot, 1500);
	g_assert_false(w->bot->dead);
	g_assert_cmpfloat(session(w, "Hero")->health, >, 19.0);
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_assert_cmpfloat(train_of(w, "gasoline_railcar", &car, &index)->speed, <, 0.5);
	g_rec_mutex_unlock(&RAIL(w)->lock);
}

/* 2. nobody there: it waits; running, it falls behind */
static void
test_waits(
	World         *w,
	gconstpointer  data
){
	gdouble a;
	guint i;

	(void)data;
	aboard(w);
	set_chase(w, 50.0);
	bot_free(w->bot);
	w->bot = NULL;
	g_usleep(1500000);
	a = chase_of(w);
	g_usleep(3000000);
	g_assert_cmpfloat(chase_of(w), ==, a);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->inv_updates > 0);
	aboard(w);
	a = chase_of(w);
	for (i = 0; i < 60; i++)
	{
		TrainCar *car = NULL;

		g_rec_mutex_lock(&RAIL(w)->lock);
		train_of(w, "gasoline_railcar", &car, NULL)->speed = 10.0;
		g_rec_mutex_unlock(&RAIL(w)->lock);
		bot_pump(w->bot, 50);
	}
	g_assert_cmpfloat(chase_of(w), <, a - 1.0);
}

/* 3. it is there: real ones, never more than the cap; the car keeps them out
 * till it is broken open; a wreck does not pull, and steel mends it */
/* nothing has hurt the player since @health, which follows as they heal; if
 * something has, who did it and where they are */
static void
untouched(
	World   *w,
	gdouble *health
){
	const CraftSession *s = session(w, "Hero");
	gdouble at[3] = { 0.0, 0.0, 0.0 };

	if (s->health < *health)
	{
		trains_of(w, "Hero", NULL, at, NULL);
		g_printerr("hurt by %s at %.2f %.2f %.2f; the train is at %.2f %.2f %.2f\n", s->last_hurt_by != NULL ? s->last_hurt_by : "?",
		           s->pos[0], s->pos[1], s->pos[2], at[0], at[1], at[2]);
	}
	g_assert_cmpfloat(s->health, >=, *health);
	*health = s->health;
}

static void
test_arrives(
	World         *w,
	gconstpointer  data
){
	TrainCar *car = NULL;
	gdouble health;
	guint k;

	(void)data;
	aboard(w);
	say(w->bot, "/time set 6000");
	say(w->bot, "/pursuit hard");
	say(w->bot, "/pursuit now");
	WAIT_FOR(w->bot, 10, bot_chat_contains(w->bot, "The horde is here"));
	WAIT_FOR(w->bot, 40, zombies(w) >= 6);
	/* they beat on it, and nobody inside is touched */
	set_hurt(w, "living_car", 0.0);
	health = session(w, "Hero")->health;
	WAIT_FOR(w->bot, 90, hurt_of(w, "living_car") > 1.0 || hurt_of(w, "gasoline_railcar") > 1.0);
	untouched(w, &health);
	/* one wave after another, up to the cap */
	for (k = 0; k < 8; k++)
	{
		g_rec_mutex_lock(&RAIL(w)->lock);
		((TrainBase *)g_ptr_array_index(RAIL(w)->bases, 0))->next_wave = 0;
		g_rec_mutex_unlock(&RAIL(w)->lock);
		set_hurt(w, "living_car", 0.0);
		bot_pump(w->bot, 1200);
	}
	g_assert_cmpuint(zombies(w), <=, 48);
	untouched(w, &health);
	/* broken open: they come in */
	set_hurt(w, "living_car", 99.9);
	WAIT_FOR(w->bot, 40, bot_chat_contains(w->bot, "broken into the Living car"));
	WAIT_FOR(w->bot, 40, session(w, "Hero")->health < health || session(w, "Hero")->dead);
	/* gone from here: thrown off, and left behind */
	for (k = 0; k < 40; k++)
	{
		g_rec_mutex_lock(&RAIL(w)->lock);
		train_of(w, "gasoline_railcar", &car, NULL)->speed = 12.0;
		g_rec_mutex_unlock(&RAIL(w)->lock);
		bot_pump(w->bot, 50);
	}
	set_chase(w, 84.0);
	WAIT_FOR(w->bot, 10, bot_chat_contains(w->bot, "left them behind"));
}

/* (0.123) who was killed by it comes back to an empty track: what hung on the
 * train is gone, and the next wave takes its time.  It killed the same player
 * nine times in a minute and a half */
static void
test_has_its_fill(
	World         *w,
	gconstpointer  data
){
	guint k;

	(void)data;
	craft_config_set_int(w->config, "server.gameplay.spawn_protection", 3, NULL);
	aboard(w);
	say(w->bot, "/time set 6000");
	say(w->bot, "/pursuit hard");
	say(w->bot, "/pursuit now");
	WAIT_FOR(w->bot, 10, bot_chat_contains(w->bot, "The horde is here"));
	WAIT_FOR(w->bot, 40, zombies(w) >= 6);
	/* they are at the cars, and inside */
	set_hurt(w, "living_car", 99.9);
	WAIT_FOR(w->bot, 60, session(w, "Hero")->health < 20.0 || session(w, "Hero")->dead);
	if (!session(w, "Hero")->dead)
		say(w->bot, "/kill");
	WAIT_FOR(w->bot, 10, w->bot->dead);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	WAIT_FOR(w->bot, 10, !w->bot->dead);
	WAIT_FOR(w->bot, 10, bot_chat_contains(w->bot, "had their fill"));
	WAIT_FOR(w->bot, 10, zombies(w) == 0);
	g_assert_cmpfloat(chase_of(w), <, 60.0);
	/* past the protection itself, in a car that is still broken open */
	for (k = 0; k < 20; k++)
	{
		bot_pump(w->bot, 1000);
		g_assert_cmpuint(zombies(w), ==, 0);
		g_assert_false(session(w, "Hero")->dead);
	}
}

/* 4. steel and a wrench */
static void
test_mended(
	World         *w,
	gconstpointer  data
){
	(void)data;
	aboard(w);
	say(w->bot, "/pursuit off");
	set_hurt(w, "gasoline_railcar", 60.0);
	give(w, "wrench", 1);
	use_car(w, "gasoline_railcar", 0);
	g_assert_true(bot_chat_contains(w->bot, "takes a steel ingot"));
	g_assert_cmpfloat(hurt_of(w, "gasoline_railcar"), ==, 60.0);
	give(w, "steel_ingot", 4);
	give(w, "wrench", 1);
	use_car(w, "gasoline_railcar", 0);
	g_assert_cmpfloat(hurt_of(w, "gasoline_railcar"), ==, 35.0);
	/* kept over a restart */
	stop(w);
	start(w);
	aboard(w);
	g_assert_cmpfloat(hurt_of(w, "gasoline_railcar"), ==, 35.0);
	give(w, "wrench", 1);
	use_car(w, "gasoline_railcar", 0);
	use_car(w, "gasoline_railcar", 0);
	g_assert_cmpfloat(hurt_of(w, "gasoline_railcar"), ==, 0.0);
	g_assert_cmpuint(bot_count(w->bot, craft_item_registry_lookup(w->server->items, "steel_ingot")), ==, 1);
}

/* 5. parts: only with a workshop car, each level dearer, never past three,
 * kept over a restart, and given back when the engine comes off */
static void
test_fitted(
	World         *w,
	gconstpointer  data
){
	TrainCar *car = NULL;
	CraftRollingStock fit;
	const CraftRollingStock *rs;
	guint16 piston = craft_item_registry_lookup(w->server->items, "engine_piston");
	guint k;

	(void)data;
	aboard(w);
	say(w->bot, "/pursuit off");
	give(w, "engine_piston", 7);
	use_car(w, "gasoline_railcar", 0);
	g_assert_true(bot_chat_contains(w->bot, "with a workshop car"));
	g_assert_cmpuint(bot_count(w->bot, piston), ==, 7);
	/* the living car becomes a workshop, for the test */
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_assert_nonnull(train_of(w, "living_car", &car, NULL));
	car->kind = (guint16)craft_rolling_stock_table_find(RAIL(w)->stock, "workshop_car");
	g_rec_mutex_unlock(&RAIL(w)->lock);
	/* an engine's part is not a car's */
	use_car(w, "workshop_car", 0);
	g_assert_true(bot_chat_contains(w->bot, "That goes on an engine"));
	for (k = 0; k < 4; k++)
		use_car(w, "gasoline_railcar", 0);
	g_assert_cmpuint(bot_count(w->bot, piston), ==, 1);
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_assert_nonnull(train_of(w, "gasoline_railcar", &car, NULL));
	g_assert_cmpuint(craft_train_fit_level(car, CRAFT_TRAIN_FIT_POWER), ==, 3);
	g_assert_cmpuint(craft_train_fit_level(car, CRAFT_TRAIN_FIT_PULL), ==, 0);
	rs = craft_rolling_stock_table_get(RAIL(w)->stock, car->kind);
	craft_train_fitted(rs, car, &fit);
	g_assert_cmpfloat(fabs(fit.power - rs->power * 1.6), <, 0.01);
	g_assert_cmpfloat(fit.effort, ==, rs->effort);
	g_rec_mutex_unlock(&RAIL(w)->lock);
	stop(w);
	start(w);
	WAIT_FOR(w->bot, 30, trains_of(w, "Hero", NULL, NULL, NULL) == 1);
	bot_pump(w->bot, 1000);
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_assert_nonnull(train_of(w, "gasoline_railcar", &car, NULL));
	g_assert_cmpuint(craft_train_fit_level(car, CRAFT_TRAIN_FIT_POWER), ==, 3);
	g_rec_mutex_unlock(&RAIL(w)->lock);
	/* off the rails, the six parts come back with it */
	use_car(w, "gasoline_railcar", 2);
	BOT_WAIT(w->bot, bot_count(w->bot, piston) == 7);
}

/* 6. a trolley may be made where no engine may, and goes as far as its driver does */
static void
test_trolley(
	World         *w,
	gconstpointer  data
){
	(void)data;
	aboard(w);
	g_assert_true(craft_progression_allows(w->server, "Hero", FALSE, craft_item_registry_lookup(w->server->items, "hand_trolley")) ||
	              craft_progression_get_mode(w->server) != CRAFT_PROGRESSION_OFF);
	g_assert_false(craft_railway_is_stock(w->server, craft_item_registry_lookup(w->server->items, "hand_trolley")));
	g_assert_true(craft_railway_is_stock(w->server, craft_item_registry_lookup(w->server->items, "armoured_locomotive")));
	g_assert_cmpint(craft_rolling_stock_table_get(RAIL(w)->stock, (guint)craft_rolling_stock_table_find(RAIL(w)->stock, "hand_trolley"))->traction,
	                ==, CRAFT_TRACTION_HAND);
}

/* how many places the party has heard of */
static guint
leads(
	World *w
){
	guint n;

	g_rec_mutex_lock(&RAIL(w)->lock);
	n = ((TrainBase *)g_ptr_array_index(RAIL(w)->bases, 0))->leads->len;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return n;
}

/* 7. word of the next hidden cars: the same at every asking, kept over a
 * restart, gone once the car is; and help for who is stuck */
static void
test_leads(
	World         *w,
	gconstpointer  data
){
	CraftTrainLead l;
	CraftLineStop place;
	CraftLineStock st;
	gdouble at[3] = { 0.0, 0.0, 0.0 };
	g_autofree gchar *line = NULL;
	guint n;

	(void)data;
	aboard(w);
	trains_of(w, "Hero", NULL, at, NULL);
	/* a board nowhere near a stop, or another block: nothing */
	craft_train_leads_ask(w->server, session(w, "Hero"), "train_station", (gint)at[0], (gint)at[2] + 5000);
	craft_train_leads_ask(w->server, session(w, "Hero"), "chest", (gint)at[0], (gint)at[2]);
	g_assert_cmpuint(leads(w), ==, 0);
	craft_train_leads_ask(w->server, session(w, "Hero"), "train_station", (gint)at[0], (gint)at[2]);
	craft_train_leads_ask(w->server, session(w, "Hero"), "train_station", (gint)at[0], (gint)at[2]);
	WAIT_FOR(w->bot, 5, bot_chat_contains(w->bot, "A clerk's note"));
	g_assert_cmpuint(leads(w), ==, 1);
	craft_train_leads_ask(w->server, session(w, "Hero"), "radio", (gint)at[0], (gint)at[2]);
	g_assert_cmpuint(leads(w), ==, 2);
	g_rec_mutex_lock(&RAIL(w)->lock);
	l = g_array_index(((TrainBase *)g_ptr_array_index(RAIL(w)->bases, 0))->leads, CraftTrainLead, 0);
	g_rec_mutex_unlock(&RAIL(w)->lock);
	g_assert_true(craft_world_generator_line_stop(w->server->generator, l.x, l.z, 0, &place));
	g_assert_true(place.hidden);
	g_assert_cmpint(place.x, ==, l.x);
	stop(w);
	start(w);
	aboard(w);
	g_assert_cmpuint(leads(w), ==, 2);
	/* stuck there for ten minutes */
	line = g_strdup_printf("/tp %d %d %d", place.x, place.y + 40, place.z);
	say(w->bot, "/pursuit off");
	say(w->bot, "/gamemode creative");
	say(w->bot, line);
	WAIT_FOR(w->bot, 20, fabs(session(w, "Hero")->pos[0] - place.x) < 60.0);
	bot_pump(w->bot, 2500);
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_assert_cmpint(((TrainBase *)g_ptr_array_index(RAIL(w)->bases, 0))->hint_x, ==, place.x);
	((TrainBase *)g_ptr_array_index(RAIL(w)->bases, 0))->hint_seconds = 598;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	WAIT_FOR(w->bot, 10, bot_chat_contains(w->bot, "A thought: "));
	/* somebody took it: off the list */
	WAIT_FOR(w->bot, 60, RAIL(w)->found != NULL && g_hash_table_size(RAIL(w)->found) > 0);
	g_rec_mutex_lock(&RAIL(w)->lock);
	for (n = 0; craft_world_generator_line_stock(w->server->generator, place.x, place.z, 0, n, &st); n++)
	{
		gint64 key = craft_block_key(st.x, st.y, st.z);
		GHashTableIter iter;
		gpointer v;

		g_hash_table_iter_init(&iter, RAIL(w)->trains);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			if (((Train *)v)->site == key)
				((Train *)v)->owner = g_strdup("Hero");
	}
	g_rec_mutex_unlock(&RAIL(w)->lock);
	WAIT_FOR(w->bot, 20, leads(w) == 1);
}

/* 8. two stops from start to finish, by the controls a player has: drive to
 * the first hidden siding, clear it, mend the car, throw the points with the
 * lever that stands there, couple, back out, and on to the next stop */

typedef struct
{
	guint    id;
	guint    cars;
	gboolean derailed;
	gdouble  x;           /* its railcar */
	gdouble  z;
	gdouble  speed;
	gdouble  low;         /* the westmost of its cars, and the eastmost */
	gdouble  high;
} Look;

static void
look_at(
	World *w,
	Look  *l
){
	TrainCar *car = NULL;
	guint index = 0;
	Train *t;
	guint i;
	gdouble pos[3];
	gdouble yaw;

	memset(l, 0, sizeof(*l));
	l->low = 1e9;
	l->high = -1e9;
	g_rec_mutex_lock(&RAIL(w)->lock);
	t = train_of(w, "gasoline_railcar", &car, &index);
	g_assert_nonnull(t);
	l->id = t->id;
	l->cars = t->cars->len;
	l->derailed = t->derailed;
	l->speed = t->speed;
	for (i = 0; i < t->cars->len; i++)
	{
		craft_train_car_pose(RAIL(w), t, i, pos, &yaw);
		l->low = MIN(l->low, pos[0]);
		l->high = MAX(l->high, pos[0]);
		if (i == index)
		{
			l->x = pos[0];
			l->z = pos[2];
		}
	}
	g_rec_mutex_unlock(&RAIL(w)->lock);
	g_assert_false(l->derailed);
}

static void
control(
	World   *w,
	gdouble  throttle,
	gdouble  brake,
	gboolean backwards
){
	Look l;

	look_at(w, &l);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_TRAIN_CONTROL, "(uddyb)", l.id, throttle, brake, (guchar)(backwards ? 1 : 0), FALSE));
}

static void
halt(
	World *w
){
	Look l;
	guint k;

	for (k = 0; k < 200; k++)
	{
		control(w, 0.0, 1.0, FALSE);
		bot_pump(w->bot, 100);
		look_at(w, &l);
		if (l.speed < 0.05)
			return;
	}
	g_assert_not_reached();
}

/* gets into the railcar's cab, bare handed */
static void
cab(
	World *w
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", 8u));
	bot_pump(w->bot, 150);
	use_car(w, "gasoline_railcar", 0);
	WAIT_FOR(w->bot, 5, session(w, "Hero")->train_driving);
}

/* drives till the railcar is at @x (within its braking), at most @speed */
static void
drive_to(
	World   *w,
	gdouble  x,
	gdouble  speed
){
	Look l;
	gdouble from;
	gboolean backwards = FALSE;
	guint k;

	look_at(w, &l);
	from = l.x;
	/* which way its forwards is: a nudge tells */
	for (k = 0; k < 40 && fabs(l.x - from) < 0.4; k++)
	{
		control(w, 0.5, 0.0, FALSE);
		bot_pump(w->bot, 100);
		look_at(w, &l);
	}
	g_assert_cmpfloat(fabs(l.x - from), >=, 0.4);
	backwards = (l.x > from) != (x > from);
	halt(w);
	for (k = 0; k < 2400; k++)
	{
		gdouble left;
		gdouble want;

		look_at(w, &l);
		left = (x > from) ? x - l.x : l.x - x;
		if (left < 1.0)
			break;
		/* slower the nearer it is, as a driver would */
		want = CLAMP(sqrt(left), 1.0, speed);
		control(w, l.speed < want ? 1.0 : 0.0, l.speed > want * 1.15 ? 0.6 : 0.0, backwards);
		bot_pump(w->bot, 100);
	}
	halt(w);
}

/* whether the guide's step is done for the player (0.97: driving, fuelling and cars count) */
static gboolean
guide_did(
	World       *w,
	const gchar *step
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, w->server->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftSession *s = v;

		if (g_strcmp0(s->name, "Hero") == 0 && s->guide_have != NULL)
			return GPOINTER_TO_UINT(g_hash_table_lookup(s->guide_have, step)) == G_MAXUINT;
	}
	return FALSE;
}

static void
test_two_stops(
	World         *w,
	gconstpointer  data
){
	CraftLineStop a;
	CraftLineStop b;
	CraftLineStock st;
	Look l;
	guint i;
	gint at[3];
	g_autofree gchar *fill = NULL;
	g_autofree gchar *tp = NULL;
	g_autofree gchar *mend = NULL;
	guint found_id = 0;
	gdouble chased;
	gdouble next;

	(void)data;
	aboard(w);
	say(w->bot, "/time set 6000");
	look_at(w, &l);
	g_assert_true(craft_world_generator_line_stop(w->server->generator, 1024, (gint)l.z, 0, &a));
	g_assert_cmpstr(a.site, ==, "overgrown_siding");
	g_assert_true(craft_world_generator_line_stop(w->server->generator, a.x, a.z, 1, &b));
	g_assert_true(craft_world_generator_line_stock(w->server->generator, a.x, a.z, 0, 0, &st));

	/* 1. a full tank, and off; what follows falls behind */
	give(w, "gasoline_canister", 6);
	for (i = 0; i < 6; i++)
		use_car(w, "gasoline_railcar", 0);
	set_chase(w, 70.0);
	cab(w);
	drive_to(w, a.x - 100.0, 18.0);
	g_assert_true(guide_did(w, "fill"));
	g_assert_true(guide_did(w, "drive"));
	look_at(w, &l);
	g_assert_cmpfloat(fabs(l.x - (a.x - 100.0)), <, 25.0);
	/* (the guide's marker leads to the siding: it was driven past, 0.122) */
	say(w->bot, "/guide chapter cars");
	WAIT_FOR(w->bot, 30, w->bot->guide_place);
	g_assert_cmpfloat(fabs(w->bot->guide_at[0] - a.x), <, 2.0);
	chased = chase_of(w);
	g_assert_cmpfloat(chased, <, 35.0);

	/* 2. the siding cut free */
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0u));
	bot_pump(w->bot, 500);
	say(w->bot, "/gamemode creative");
	tp = g_strdup_printf("/tp %d %d %d", a.x + 10, a.y + 9, a.z + 4);
	say(w->bot, tp);
	bot_pump(w->bot, 3000);
	for (i = 0; i < 2; i++)
	{
		g_free(fill);
		fill = g_strdup_printf("/fill %d %d %d %d %d %d air", a.x - 2, a.y + 1, a.z + 8, a.x + 28, a.y + 7, a.z + 12);
		say(w->bot, fill);
	}
	WAIT_FOR(w->bot, 30, bot_chat_contains(w->bot, "The siding is clear"));

	/* 3. the car mended */
	mend = g_strdup_printf("/tp %d %d %d", st.x, st.y + 1, st.z + 3);
	say(w->bot, mend);
	bot_pump(w->bot, 2500);
	/* (the starting kit fills the hotbar: room for the tools) */
	for (i = 0; i < 8; i++)
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CREATIVE_SET, "(uqq)", i, (guint16)0, (guint16)0));
	bot_pump(w->bot, 500);
	say(w->bot, "/gamemode survival");
	give(w, "steel_ingot", 2);
	give(w, "duct_tape", 1);
	give(w, "iron_ingot", 2);
	give(w, "wrench", 1);
	{
		GHashTableIter iter;
		gpointer v;

		g_rec_mutex_lock(&RAIL(w)->lock);
		g_hash_table_iter_init(&iter, RAIL(w)->trains);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			if (((Train *)v)->site != 0)
				found_id = ((Train *)v)->id;
		g_rec_mutex_unlock(&RAIL(w)->lock);
	}
	g_assert_cmpuint(found_id, !=, 0);
	for (i = 0; i < 3; i++)
	{
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", found_id, 0u, (guchar)0));
		bot_pump(w->bot, 400);
	}

	/* (theirs, and not coupled yet: the marker stays with it) */
	WAIT_FOR(w->bot, 30, bot_chat_contains(w->bot, "is yours"));
	WAIT_FOR(w->bot, 30, fabs(w->bot->guide_at[0] - st.x) < 3.0);

	/* 4. the lever by the points */
	at[0] = a.x - 60;
	at[1] = a.y + 1;
	at[2] = a.z - 4;
	g_free(tp);
	tp = g_strdup_printf("/tp %d %d %d", at[0], at[1], at[2] - 1);
	say(w->bot, tp);
	bot_pump(w->bot, 1500);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", at[0], at[1], at[2]));
	for (i = 0; i < 50 && !bot_chat_contains(w->bot, "Points set for the track that turns off"); i++)
		bot_pump(w->bot, 100);
	if (!bot_chat_contains(w->bot, "Points set for the track that turns off"))
		g_error("the lever at %d %d %d did nothing: block %u, at %.1f %.1f %.1f, health %.1f, last said: %s", at[0], at[1], at[2],
		        bot_block(w->bot, at[0], at[1], at[2]), w->bot->teleported[0], w->bot->teleported[1], w->bot->teleported[2], w->bot->health,
		        (w->bot->chat->len > 0) ? (const gchar *)g_ptr_array_index(w->bot->chat, w->bot->chat->len - 1) : "nothing");

	/* 5. in, slowly, till it couples */
	cab(w);
	drive_to(w, st.x - 25.0, 10.0);
	drive_to(w, st.x + 5.0, 2.0);
	look_at(w, &l);
	g_assert_cmpuint(l.cars, ==, 3);

	/* 6. out again, the points back, and on past them to the next stop */
	drive_to(w, a.x - 110.0, 8.0);
	look_at(w, &l);
	g_assert_cmpfloat(l.high, <, a.x - 60.0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0u));
	bot_pump(w->bot, 500);
	say(w->bot, tp);
	bot_pump(w->bot, 1000);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", at[0], at[1], at[2]));
	bot_pump(w->bot, 500);
	cab(w);
	/* (all the way there takes minutes: with -m slow; else well past this one) */
	next = g_test_slow() ? b.x - 110.0 : a.x + 120.0;
	drive_to(w, next, 18.0);
	look_at(w, &l);
	g_assert_cmpfloat(fabs(l.x - next), <, 25.0);
	/* on the main line, not in the siding again */
	g_assert_cmpfloat(craft_world_generator_line_distance(w->server->generator, (gint)floor(l.x), (gint)floor(l.z)), <, 2.0);
	g_assert_cmpuint(l.cars, ==, 3);
}

/* a server without monsters has none of the mode's own either, by night in a
 * town of the dead */
static void
test_quiet(
	World         *w,
	gconstpointer  data
){
	guint k;

	(void)data;
	aboard(w);
	say(w->bot, "/pursuit off");
	say(w->bot, "/time set 18000");
	for (k = 0; k < 40; k++)
	{
		bot_pump(w->bot, 500);
		g_assert_cmpuint(zombies(w), ==, 0);
	}
}

/* lightning on a car: whoever is in it is dry and unhurt */
static void
test_lightning(
	World         *w,
	gconstpointer  data
){
	gdouble health;
	guint k;

	(void)data;
	aboard(w);
	say(w->bot, "/pursuit off");
	health = session(w, "Hero")->health;
	for (k = 0; k < 5; k++)
	{
		say(w->bot, "/lightning");
		bot_pump(w->bot, 1500);
		untouched(w, &health);
	}
}

/* bandits round a shut car: neither their shots nor their clubs reach who is
 * in it; broken open, they do */
static void
test_shots(
	World         *w,
	gconstpointer  data
){
	gdouble health;
	guint k;

	(void)data;
	aboard(w);
	say(w->bot, "/time set 6000");
	say(w->bot, "/pursuit off");
	health = session(w, "Hero")->health;
	for (k = 0; k < 6; k++)
	{
		const CraftSession *s = session(w, "Hero");
		g_autofree gchar *line = NULL;

		/* on both sides: at arm's length, and to shoot from */
		line = g_strdup_printf("/summon bandit %.2f %.2f %.2f", s->pos[0] + (gint)(k % 3) - 1.0, s->pos[1] - 1.0,
		                       s->pos[2] + ((k % 2) ? 1.0 : -1.0) * (k < 3 ? 4.5 : 9.0));
		say(w->bot, line);
	}
	for (k = 0; k < 30; k++)
	{
		set_hurt(w, "living_car", 0.0);
		set_hurt(w, "gasoline_railcar", 0.0);
		bot_pump(w->bot, 500);
		untouched(w, &health);
	}
	/* they were trying: with the car broken open it is another matter */
	set_hurt(w, "living_car", 100.0);
	set_hurt(w, "gasoline_railcar", 100.0);
	WAIT_FOR(w->bot, 40, session(w, "Hero")->health < health || session(w, "Hero")->dead);
}

/* a crowd at the coupling, within reach of two cars at once: it is kept out
 * of both */
static void
test_coupling(
	World         *w,
	gconstpointer  data
){
	gdouble health;
	guint k;

	(void)data;
	aboard(w);
	say(w->bot, "/time set 6000");
	say(w->bot, "/pursuit off");
	health = session(w, "Hero")->health;
	for (k = 0; k < 24; k++)
	{
		g_autofree gchar *line = NULL;
		TrainCar *car = NULL;
		Train *t;
		gdouble a[3];
		gdouble b[3];
		gdouble at[3];
		gdouble yaw;
		guint i;

		g_rec_mutex_lock(&RAIL(w)->lock);
		t = train_of(w, "living_car", &car, NULL);
		craft_train_car_pose(RAIL(w), t, 0, a, &yaw);
		craft_train_car_pose(RAIL(w), t, 1, b, &yaw);
		g_rec_mutex_unlock(&RAIL(w)->lock);
		/* between the two middles, along the train and on both sides of it */
		for (i = 0; i < 3; i++)
			at[i] = a[i] + (b[i] - a[i]) * (0.3 + 0.1 * (k % 5));
		at[2] += (k % 2) ? 4.0 : -4.0;
		line = g_strdup_printf("/summon zombie %.2f %.2f %.2f", at[0], at[1], at[2]);
		say(w->bot, line);
	}
	for (k = 0; k < 24; k++)
	{
		set_hurt(w, "living_car", 0.0);
		set_hurt(w, "gasoline_railcar", 0.0);
		bot_pump(w->bot, 500);
		untouched(w, &health);
	}
}

/* who left the game at the controls is found there again (0.97), not on the
 * track under the train */
static void
test_seat_kept(
	World         *w,
	gconstpointer  data
){
	(void)data;
	WAIT_FOR(w->bot, 20, session(w, "Hero") != NULL && session(w, "Hero")->has_spawn);
	bot_pump(w->bot, 500);
	cab(w);
	stop(w);
	start(w);
	WAIT_FOR(w->bot, 10, session(w, "Hero") != NULL && session(w, "Hero")->train != 0);
	g_assert_true(session(w, "Hero")->train_driving);
	/* who died in it is not put back into it when they wake */
	say(w->bot, "/kill");
	WAIT_FOR(w->bot, 5, session(w, "Hero")->dead);
	stop(w);
	start(w);
	WAIT_FOR(w->bot, 10, session(w, "Hero") != NULL && session(w, "Hero")->dead);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0));
	WAIT_FOR(w->bot, 5, !session(w, "Hero")->dead);
	bot_pump(w->bot, 1500);
	g_assert_cmpuint(session(w, "Hero")->train, ==, 0);
	cab(w);
	/* who got out stays out */
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0));
	WAIT_FOR(w->bot, 5, session(w, "Hero")->train == 0);
	bot_pump(w->bot, 4000);
	g_assert_cmpuint(session(w, "Hero")->train, ==, 0);
	stop(w);
	start(w);
	bot_pump(w->bot, 4000);
	g_assert_cmpuint(session(w, "Hero")->train, ==, 0);
}

/* into the living car, as one gets out of its cab into it */
static void
get_in(
	World *w
){
	TrainCar *car = NULL;
	guint64 uid;

	g_rec_mutex_lock(&RAIL(w)->lock);
	g_assert_nonnull(train_of(w, "living_car", &car, NULL));
	uid = car->room;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	if (!in_room(w, "Hero"))
	{
		use_car(w, "gasoline_railcar", 0);
		WAIT_FOR(w->bot, 10, session(w, "Hero")->train != 0);
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 1));
	}
	WAIT_FOR(w->bot, 20, in_room(w, "Hero"));
	g_assert_cmpuint(uid, !=, 0);
}

/* (0.127) what is dropped in a car lies on its floor, goes where it goes and
 * comes back with the world; it fell through onto the track */
static void
test_dropped_aboard(
	World         *w,
	gconstpointer  data
){
	TrainCar *car = NULL;
	guint16 thing = CRAFT_ITEM_NONE;
	gdouble feet[3] = { 0.0, 0.0, 0.0 };

	(void)data;
	aboard(w);
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_assert_nonnull(train_of(w, "living_car", &car, NULL));
	g_rec_mutex_unlock(&RAIL(w)->lock);
	get_in(w);
	memcpy(feet, session(w, "Hero")->pos, sizeof feet);
	/* 1. thrown down where they stand, with the drop key */
	{
		guint i;

		for (i = 0; i < 9 && w->bot->inv[i].item == CRAFT_ITEM_NONE; i++)
			;
		g_assert_cmpuint(i, <, 9);
		thing = w->bot->inv[i].item;
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	}
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_DROP, "(b)", TRUE));
	WAIT_FOR(w->bot, 5, bot_count(w->bot, thing) == 0);
	{
		guint64 uid = 0;
		gdouble at[3];
		CraftEntity *found = NULL;
		gint64 until = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
		g_autofree gchar *path = g_build_filename(w->dir, "lying.yaml", NULL);
		g_autofree gchar *saved = NULL;
		g_autofree gchar *row = NULL;

		while (found == NULL && g_get_monotonic_time() < until)
		{
			CraftSession *s = session(w, "Hero");
			guint i;

			bot_pump(w->bot, 200);
			for (i = 0; s != NULL && s->region != NULL && i < s->region->entities->len; i++)
			{
				CraftEntity *e = g_ptr_array_index(s->region->entities, i);

				if (CRAFT_IS_ITEM_ENTITY(e) && craft_item_entity_get_stack(CRAFT_ITEM_ENTITY(e))->item == thing)
					found = e;
			}
		}
		g_assert_nonnull(found);
		bot_pump(w->bot, 1500);
		craft_item_entity_aboard(CRAFT_ITEM_ENTITY(found), &uid, at);
		g_assert_cmpuint(uid, !=, 0);
		craft_entity_get_position(found, at);
		/* on the floor they stand on, not under it */
		g_assert_cmpfloat(fabs(at[1] - feet[1]), <, 0.3);
		g_assert_nonnull(craft_car_room_find(session(w, "Hero")->region, uid));
		/* 2. the world knows in which car it lies; who wakes up beside it has it again */
		stop(w);
		g_assert_true(g_file_get_contents(path, &saved, NULL, NULL));
		row = g_strdup_printf("\"%" G_GUINT64_FORMAT "\", ", uid);
		g_assert_nonnull(strstr(saved, row));
		start(w);
		WAIT_FOR(w->bot, 30, bot_count(w->bot, thing) > 0);
	}
}

/* (0.127) the same at full speed: what a client says is late, and the car has
 * gone on since */
static void
test_dropped_running(
	World         *w,
	gconstpointer  data
){
	guint thing = CRAFT_ITEM_NONE;
	guint i;
	guint lies = 0;

	(void)data;
	aboard(w);
	say(w->bot, "/pursuit off");
	get_in(w);
	set_rolling(w, 14.0);
	bot_pump(w->bot, 700);
	g_assert_true(in_room(w, "Hero"));
	for (i = 0; i < 9 && w->bot->inv[i].item == CRAFT_ITEM_NONE; i++)
		;
	g_assert_cmpuint(i, <, 9);
	thing = w->bot->inv[i].item;
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_DROP, "(b)", TRUE));
	bot_pump(w->bot, 1500);
	{
		CraftSession *s = session(w, "Hero");

		for (i = 0; i < s->region->entities->len; i++)
		{
			CraftEntity *e = g_ptr_array_index(s->region->entities, i);
			guint64 uid = 0;
			gdouble at[3];

			if (!CRAFT_IS_ITEM_ENTITY(e) || craft_item_entity_get_stack(CRAFT_ITEM_ENTITY(e))->item != thing)
				continue;
			craft_item_entity_aboard(CRAFT_ITEM_ENTITY(e), &uid, at);
			g_assert_cmpuint(uid, !=, 0);
			lies++;
		}
	}
	/* in the car, or in their bags again when the car carried them over it */
	g_assert_true(lies == 1 || bot_count(w->bot, thing) > 0);
}

/* (0.127) the driver switches the lights, and who stands in a car; they are kept;
 * nobody else does */
static void
test_lights(
	World         *w,
	gconstpointer  data
){
	guint id;
	Bot *other;
	TrainCar *car = NULL;
	Train *t;

	(void)data;
	aboard(w);
	g_rec_mutex_lock(&RAIL(w)->lock);
	t = train_of(w, "living_car", &car, NULL);
	g_assert_nonnull(t);
	id = t->id;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	/* it stands there lit */
	WAIT_FOR(w->bot, 10, w->bot->train_lights == (CRAFT_TRAIN_LIGHTS_HEAD | CRAFT_TRAIN_LIGHTS_INSIDE));
	get_in(w);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_TRAIN_LIGHTS, "(uy)", id, (guchar)255));
	WAIT_FOR(w->bot, 10, w->bot->train_lights == CRAFT_TRAIN_LIGHTS_ALL);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_TRAIN_LIGHTS, "(uy)", id, (guchar)CRAFT_TRAIN_LIGHTS_LEFT));
	WAIT_FOR(w->bot, 10, w->bot->train_lights == CRAFT_TRAIN_LIGHTS_LEFT);
	/* a train that is not there, and a stranger beside it */
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_TRAIN_LIGHTS, "(uy)", id + 1000u, (guchar)0));
	other = bot_join(w->server, "Eve");
	BOT_WAIT(other, other->id != 0);
	bot_send(other, craft_packet_new_printf(CRAFT_PACKET_TRAIN_LIGHTS, "(uy)", id, (guchar)0));
	bot_pump(other, 800);
	bot_pump(w->bot, 800);
	g_assert_cmpuint(w->bot->train_lights, ==, CRAFT_TRAIN_LIGHTS_LEFT);
	bot_free(other);
	stop(w);
	start(w);
	WAIT_FOR(w->bot, 30, w->bot->train_lights == CRAFT_TRAIN_LIGHTS_LEFT);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/train-horde/seat-kept", World, NULL, setup, test_seat_kept, teardown);
	g_test_add("/train-horde/dropped-aboard", World, NULL, setup, test_dropped_aboard, teardown);
	g_test_add("/train-horde/dropped-running", World, NULL, setup, test_dropped_running, teardown);
	g_test_add("/train-horde/lights", World, NULL, setup, test_lights, teardown);
	g_test_add("/train-horde/pace", World, NULL, setup, test_pace, teardown);
	g_test_add("/train-horde/through", World, NULL, setup, test_through, teardown);
	g_test_add("/train-horde/comes-back", World, NULL, setup, test_comes_back, teardown);
	g_test_add("/train-horde/chosen", World, NULL, setup, test_chosen, teardown);
	g_test_add("/train-horde/waits", World, NULL, setup, test_waits, teardown);
	g_test_add("/train-horde/arrives", World, NULL, setup, test_arrives, teardown);
	g_test_add("/train-horde/has-its-fill", World, NULL, setup, test_has_its_fill, teardown);
	g_test_add("/train-horde/mended", World, NULL, setup, test_mended, teardown);
	g_test_add("/train-horde/fitted", World, NULL, setup, test_fitted, teardown);
	g_test_add("/train-horde/trolley", World, NULL, setup, test_trolley, teardown);
	g_test_add("/train-horde/leads", World, NULL, setup, test_leads, teardown);
	g_test_add("/train-horde/two-stops", World, NULL, setup, test_two_stops, teardown);
	g_test_add("/train-horde/quiet", World, NULL, setup, test_quiet, teardown);
	g_test_add("/train-horde/lightning", World, NULL, setup, test_lightning, teardown);
	g_test_add("/train-horde/shots", World, NULL, setup, test_shots, teardown);
	g_test_add("/train-horde/coupling", World, NULL, setup, test_coupling, teardown);
	return g_test_run();
}
