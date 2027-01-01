/* test-train-sites.c - engines and cars hidden along the endless line (0.76)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Each hidden stop keeps one engine or car.  It is there when somebody comes,
 * once, broken and nobody's; it does not move or couple until it is mended
 * with a wrench and parts; the last repair makes it the mender's; and none of
 * that is undone, or done twice, by a restart.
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
	craft_config_set_string(w->config, "server.gameplay.inventory", "classic", NULL);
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

/* the first hidden stock on the line past the start */
static gboolean
first_stock(
	World          *w,
	CraftLineStock *st
){
	gint o;

	for (o = 1; o < 200; o++)
		if (craft_world_generator_line_stock(w->server->generator, 0, 0, o, 0, st))
			return TRUE;
	return FALSE;
}

/* the train standing at a hidden stop: a copy of what the tests look at */
typedef struct
{
	guint    id;
	guint    broken;
	gdouble  pos[3];
	gchar    owner[32];
	guint    n;       /* how many stand within 6 blocks */
} Found;

static gboolean
look(
	World                *w,
	const CraftLineStock *st,
	Found                *f
){
	GHashTableIter iter;
	gpointer v;

	memset(f, 0, sizeof *f);
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_hash_table_iter_init(&iter, RAIL(w)->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;
		gdouble pos[3];
		gdouble yaw;

		craft_train_car_pose(RAIL(w), t, 0, pos, &yaw);
		if (fabs(pos[0] - st->x) > 6.0 || fabs(pos[2] - st->z) > 6.0)
			continue;
		f->n++;
		f->id = t->id;
		f->broken = g_array_index(t->cars, TrainCar, 0).broken;
		memcpy(f->pos, pos, sizeof pos);
		g_strlcpy(f->owner, t->owner != NULL ? t->owner : "", sizeof f->owner);
	}
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return f->n > 0;
}

static void
go_to(
	World                *w,
	const CraftLineStock *st
){
	g_autofree gchar *line = g_strdup_printf("/tp %d %d %d", st->x, st->y + 1, st->z + 3);

	/* (after they woke aboard their own train) */
	WAIT_FOR(w->bot, 20, session(w, "Hero") != NULL && session(w, "Hero")->has_spawn);
	bot_pump(w->bot, 300);
	say(w->bot, "/gamemode creative");
	say(w->bot, line);
	g_assert_cmpfloat(fabs(session(w, "Hero")->pos[0] - st->x), <, 8.0);
}

static void
use(
	World *w,
	guint  id,
	guint  how
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, 0u, (guchar)how));
	bot_pump(w->bot, 300);
}

static void
give(
	World       *w,
	const gchar *item,
	guint        n
){
	g_autofree gchar *line = g_strdup_printf("/give Hero %s %u", item, n);

	say(w->bot, line);
	BOT_WAIT(w->bot, bot_count(w->bot, craft_item_registry_lookup(w->server->items, item)) >= n);
}

/* takes @item, somewhere in the hotbar, in hand */
static void
hold(
	World       *w,
	const gchar *item
){
	guint16 id = craft_item_registry_lookup(w->server->items, item);
	guint i;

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

/* 1. it is there, once, broken; and there are hundreds of places like it */
static void
test_there(
	World         *w,
	gconstpointer  data
){
	CraftLineStock st;
	Found f;
	guint n = 0;
	gint o;

	(void)data;
	for (o = -200; o <= 200; o++)
		if (craft_world_generator_line_stock(w->server->generator, 0, 0, o, 0, &st))
		{
			g_assert_cmpint(craft_rolling_stock_table_find(RAIL(w)->stock, st.kind), >=, 0);
			n++;
		}
	g_assert_cmpuint(n, >, 20);
	g_assert_true(first_stock(w, &st));
	go_to(w, &st);
	WAIT_FOR(w->bot, 40, look(w, &st, &f));
	g_assert_cmpuint(f.n, ==, 1);
	g_assert_cmpuint(f.broken & (RAIL_BROKEN_WHEELS | RAIL_BROKEN_BRAKES | RAIL_BROKEN_COUPLING), ==,
	                 RAIL_BROKEN_WHEELS | RAIL_BROKEN_BRAKES | RAIL_BROKEN_COUPLING);
	g_assert_cmpstr(f.owner, ==, "");
	bot_pump(w->bot, 3000);
	look(w, &st, &f);
	g_assert_cmpuint(f.n, ==, 1);
}

/* 1b. the first one can be mended with what lies by it (0.97): the pallets
 * there hold all of it 8 times in 100, and it is where the guide sends one */
static void
test_first_kit(
	World         *w,
	gconstpointer  data
){
	guint16 box = lrg_voxel_block_registry_lookup(w->server->registry, "toolbox");
	CraftLineStock st;
	Found f;
	guint before;
	guint i;
	gint at[3] = { 0, 0, 0 };
	gint x;
	gint y;
	gint z;
	guint n = 0;
	guint round;

	(void)data;
	g_assert_true(first_stock(w, &st));
	go_to(w, &st);
	WAIT_FOR(w->bot, 40, look(w, &st, &f));
	say(w->bot, "/gamemode survival");
	before = f.broken;
	g_assert_cmpuint(before, !=, 0);
	/* the toolbox beside the car */
	WAIT_FOR(w->bot, 20, bot_block(w->bot, st.x - 4, st.y, st.z + 4) >= 0);
	for (x = st.x - 8; x <= st.x + 8; x++)
		for (y = st.y - 2; y <= st.y + 2; y++)
			for (z = st.z - 6; z <= st.z + 6; z++)
				if (bot_block(w->bot, x, y, z) == (gint)box)
				{
					at[0] = x;
					at[1] = y;
					at[2] = z;
					n++;
				}
	g_assert_cmpuint(n, ==, 1);
	/* (0.124) who loses it is not without the car for good: empty now, and ten
	 * minutes later what the car lacks is in it again */
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", at[0], at[1], at[2]));
	WAIT_FOR(w->bot, 5, g_strcmp0(w->bot->container_kind, "chest") == 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));
	bot_pump(w->bot, 200);
	{
		CraftInventory *inv = craft_block_entity_get_inventory(craft_region_block_entity_at(session(w, "Hero")->region, at[0], at[1], at[2]));

		for (i = 0; i < craft_inventory_get_size(inv); i++)
			craft_inventory_set(inv, i, NULL);
	}
	for (round = 0; round < 2; round++)
	{
		guint full = 0;

		if (round == 1)
		{
			g_mutex_lock(&w->server->level_lock);
			w->server->level->time += 12100;
			g_mutex_unlock(&w->server->level_lock);
		}
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", at[0], at[1], at[2]));
		WAIT_FOR(w->bot, 5, g_strcmp0(w->bot->container_kind, "chest") == 0);
		bot_pump(w->bot, 200);
		for (i = 0; i < 27; i++)
			if (w->bot->container[i].item != 0)
				full++;
		g_assert_cmpuint(full, ==, round == 0 ? 0 : 4);
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));
		bot_pump(w->bot, 200);
	}
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", at[0], at[1], at[2]));
	WAIT_FOR(w->bot, 5, g_strcmp0(w->bot->container_kind, "chest") == 0);
	bot_pump(w->bot, 200);
	/* all of it into the pockets, and nothing else is needed */
	for (i = 0; i < 27; i++)
		if (w->bot->container[i].item != 0)
		{
			bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + i, (guint)CRAFT_CLICK_SHIFT));
			bot_pump(w->bot, 80);
		}
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));
	bot_pump(w->bot, 200);
	/* (and one's own train does not eat the steel for it) */
	g_rec_mutex_lock(&w->server->railway->lock);
	g_assert_true(craft_train_sites_wants(w->server->railway, session(w, "Hero")->pos, "steel_ingot"));
	g_assert_false(craft_train_sites_wants(w->server->railway, session(w, "Hero")->pos, "spark_plug"));
	g_rec_mutex_unlock(&w->server->railway->lock);
	/* (they may land in the backpack: swapped with the first in the hotbar) */
	for (i = 9; i < 36; i++)
		if (w->bot->inv[i].item == craft_item_registry_lookup(w->server->items, "wrench"))
		{
			bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", i, (guint)CRAFT_CLICK_LEFT));
			bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 0u, (guint)CRAFT_CLICK_LEFT));
			bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", i, (guint)CRAFT_CLICK_LEFT));
			bot_pump(w->bot, 200);
			break;
		}
	hold(w, "wrench");
	for (i = 0; i < 3; i++)
		use(w, f.id, 0);
	look(w, &st, &f);
	g_assert_cmpuint(f.broken, ==, 0);
	g_assert_cmpstr(f.owner, ==, "Hero");
}

/* 1c. never a long way without something to find (0.97): the second car was
 * up to 21 cells from the first, a quarter of an hour at full speed */
static void
test_spacing(
	void
){
	static const gchar *const seeds[] = { "librecraft", "4", "6", "7", "99", "777" };
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(seeds); i++)
	{
		g_autoptr(CraftWorldGenerator) gen = craft_world_generator_new(reg, "mainline2", craft_world_seed_from_string(seeds[i]), -256, 511, NULL);
		gint side;

		g_assert_nonnull(gen);
		for (side = -1; side <= 1; side += 2)
		{
			CraftLineStock st;
			gint last = 0;
			guint n = 0;
			gint o;

			for (o = 1; o <= 120; o++)
				if (craft_world_generator_line_stock(gen, 0, 0, side * o, 0, &st))
				{
					g_test_message("%s: %d", seeds[i], side * o);
					g_assert_cmpint(o - last, <=, 10);
					last = o;
					n++;
				}
			/* and still something to look forward to */
			g_assert_cmpint(120 - last, <=, 10);
			g_assert_cmpuint(n, <, 45);
		}
	}
}

/* 2. mended step by step with parts, then the mender's */
static void
test_mended(
	World         *w,
	gconstpointer  data
){
	CraftLineStock st;
	Found f;
	guint before;

	(void)data;
	g_assert_true(first_stock(w, &st));
	go_to(w, &st);
	WAIT_FOR(w->bot, 40, look(w, &st, &f));
	say(w->bot, "/gamemode survival");
	/* neither pocketed nor ridden, and it says what it takes */
	use(w, f.id, 2);
	use(w, f.id, 0);
	g_assert_true(bot_chat_contains(w->bot, "wheels are broken"));
	g_assert_true(look(w, &st, &f));
	before = f.broken;
	g_assert_true(session(w, "Hero") != NULL && session(w, "Hero")->train == 0);
	/* parts without a wrench in hand: nothing */
	give(w, "steel_ingot", 3);
	hold(w, "steel_ingot");
	use(w, f.id, 0);
	look(w, &st, &f);
	g_assert_cmpuint(f.broken, ==, before);
	/* both: one fault at a time, and the parts are used up */
	give(w, "wrench", 1);
	hold(w, "wrench");
	use(w, f.id, 0);
	look(w, &st, &f);
	g_assert_cmpuint(f.broken, ==, before & ~RAIL_BROKEN_WHEELS);
	g_assert_cmpuint(bot_count(w->bot, craft_item_registry_lookup(w->server->items, "steel_ingot")), ==, 1);
	/* a wrench without parts: nothing */
	use(w, f.id, 0);
	g_assert_true(bot_chat_contains(w->bot, "duct tape"));
	look(w, &st, &f);
	g_assert_cmpuint(f.broken, ==, before & ~RAIL_BROKEN_WHEELS);
	/* half mended, a restart keeps it so */
	stop(w);
	start(w);
	WAIT_FOR(w->bot, 40, look(w, &st, &f));
	g_assert_cmpuint(f.n, ==, 1);
	g_assert_cmpuint(f.broken, ==, before & ~RAIL_BROKEN_WHEELS);
	give(w, "duct_tape", 1);
	give(w, "iron_ingot", 2);
	give(w, "spark_plug", 2);
	give(w, "car_battery", 1);
	hold(w, "wrench");
	use(w, f.id, 0);
	use(w, f.id, 0);
	if ((before & RAIL_BROKEN_MOTOR) != 0)
		use(w, f.id, 0);
	look(w, &st, &f);
	g_assert_cmpuint(f.broken, ==, 0);
	g_assert_cmpstr(f.owner, ==, "Hero");
	/* theirs, so it can be taken away; and the stop gives no second one */
	use(w, f.id, 2);
	g_assert_false(look(w, &st, &f));
	bot_pump(w->bot, 2500);
	g_assert_false(look(w, &st, &f));
	stop(w);
	start(w);
	bot_pump(w->bot, 3000);
	g_assert_false(look(w, &st, &f));
}

/* the first stop from the start with a lock of @kind */
static gboolean
first_lock(
	World         *w,
	const gchar   *kind,
	CraftLineLock *lock
){
	gint o;

	for (o = 1; o < 4000; o++)
	{
		CraftLineStop st;

		if (craft_world_generator_line_stop(w->server->generator, 0, 0, o, &st) &&
		    craft_world_generator_line_lock(w->server->generator, st.x, st.z, lock) && g_strcmp0(lock->kind, kind) == 0)
			return TRUE;
	}
	return FALSE;
}

/* the @n-th block called @name in the ground a stop covers, in the generator's word:
 * what is asked of the world would need it all loaded */
static gboolean
find_block(
	World               *w,
	const CraftLineLock *lock,
	const gchar         *name,
	guint                n,
	gint                *at
){
	guint16 id = lrg_voxel_block_registry_lookup(w->server->registry, name);
	gint cx;
	gint cy;
	gint cz;

	for (cx = (lock->origin[0] - 90) >> CRAFT_CHUNK_SHIFT; cx <= (lock->origin[0] + 180) >> CRAFT_CHUNK_SHIFT; cx++)
		for (cz = lock->origin[2] >> CRAFT_CHUNK_SHIFT; cz <= (lock->origin[2] + 90) >> CRAFT_CHUNK_SHIFT; cz++)
			for (cy = lock->origin[1] >> CRAFT_CHUNK_SHIFT; cy <= (lock->origin[1] + 8) >> CRAFT_CHUNK_SHIFT; cy++)
			{
				g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(w->server->generator), cx, cy, cz);
				gint x;
				gint y;
				gint z;

				for (x = 0; x < CRAFT_CHUNK_SIZE; x++)
					for (y = 0; y < CRAFT_CHUNK_SIZE; y++)
						for (z = 0; z < CRAFT_CHUNK_SIZE; z++)
							if (lrg_voxel_chunk_get(c, x, y, z) == id && n-- == 0)
							{
								at[0] = cx * CRAFT_CHUNK_SIZE + x;
								at[1] = cy * CRAFT_CHUNK_SIZE + y;
								at[2] = cz * CRAFT_CHUNK_SIZE + z;
								return TRUE;
							}
			}
	return FALSE;
}

/* goes to the @n-th block called @name and uses it; in survival, as anyone would */
static void
work(
	World               *w,
	const CraftLineLock *lock,
	const gchar         *name,
	guint                n
){
	g_autofree gchar *line = NULL;
	gint at[3];

	g_assert_true(find_block(w, lock, name, n, at));
	line = g_strdup_printf("/tp %d.5 %d %d.5", at[0], at[1] + 1, at[2]);
	say(w->bot, line);
	WAIT_FOR(w->bot, 40, bot_block(w->bot, at[0], at[1], at[2]) == (gint)lrg_voxel_block_registry_lookup(w->server->registry, name));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", at[0], at[1], at[2]));
	bot_pump(w->bot, 200);
}

static void
arrive(
	World               *w,
	const CraftLineLock *lock
){
	WAIT_FOR(w->bot, 20, session(w, "Hero") != NULL && session(w, "Hero")->has_spawn);
	bot_pump(w->bot, 300);
	say(w->bot, "/heal");
	(void)lock;
}

/* whether the door is gone: nothing solid where it was, and its track is laid */
static gboolean
is_open(
	World               *w,
	const CraftLineLock *lock,
	const CraftLineStock *st
){
	gdouble at[3] = { (lock->door[0] + lock->door[3]) * 0.5, st->y, st->z + 0.5 };
	gboolean ok;

	g_rec_mutex_lock(&RAIL(w)->lock);
	ok = craft_rail_nearest(RAIL(w), at, 2.0, NULL, NULL, NULL);
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return ok;
}

static void
see_door(
	World               *w,
	const CraftLineLock *lock
){
	g_autofree gchar *line = g_strdup_printf("/tp %d %d %d", lock->door[0] - 3, lock->origin[1] + 2, (lock->door[2] + lock->door[5]) / 2);

	say(w->bot, line);
}

static void
stock_of_lock(
	World               *w,
	const CraftLineLock *lock,
	CraftLineStock      *st
){
	g_assert_true(craft_world_generator_line_stock(w->server->generator, lock->origin[0], lock->origin[2], 0, 0, st));
}

static void work (World *w, const CraftLineLock *lock, const gchar *block, guint nth);

/* 2b. the shed's padlock without its key (0.97): a pick opens it one time in
 * three, and snaps the others */
static void
test_pick(
	World         *w,
	gconstpointer  data
){
	guint16 pick = craft_item_registry_lookup(w->server->items, "lockpick");
	CraftLineLock lock;
	CraftLineStock st;
	guint i;
	guint left;

	(void)data;
	g_assert_true(first_lock(w, "key", &lock));
	stock_of_lock(w, &lock, &st);
	arrive(w, &lock);
	see_door(w, &lock);
	give(w, "lockpick", 48);
	for (i = 0; i < 48 && !bot_chat_contains(w->bot, "The pick catches"); i++)
		work(w, &lock, "shed_lock", 0);
	g_assert_true(bot_chat_contains(w->bot, "The pick catches"));
	/* every try but the last took one */
	left = bot_count(w->bot, pick);
	g_assert_cmpuint(left, ==, 48 - (i - 1));
}

/* 3. every kind of lock, with what is at the stop: the test knows nothing a
 * player could not read there */
static void
test_lock(
	World         *w,
	gconstpointer  data
){
	const gchar *kind = data;
	CraftLineLock lock;
	CraftLineStock st;
	guint i;
	guint k;

	g_assert_true(first_lock(w, kind, &lock));
	stock_of_lock(w, &lock, &st);
	arrive(w, &lock);
	see_door(w, &lock);
	bot_pump(w->bot, 3000);
	g_assert_false(is_open(w, &lock, &st));
	/* (0.89) whoever watches cutscenes is told of a blast door, and only of that */
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CUTSCENE_STATE, "(u)", (guint)CRAFT_CUTSCENE_STATE_ON));

	if (g_strcmp0(kind, "key") == 0)
	{
		work(w, &lock, "shed_lock", 0);
		g_assert_true(bot_chat_contains(w->bot, "Locked."));
		work(w, &lock, "key_cabinet", 0);
		work(w, &lock, "key_cabinet", 0);
		g_assert_cmpuint(bot_count(w->bot, craft_item_registry_lookup(w->server->items, "yard_key")), ==, 1);
		work(w, &lock, "shed_lock", 0);
	}
	else if (g_strcmp0(kind, "pumps") == 0)
	{
		work(w, &lock, "pump_panel", 0);
		g_assert_true(bot_chat_contains(w->bot, "dry of fuel"));
		give(w, "coal", 1);
		hold(w, "coal");
		work(w, &lock, "pump_panel", 0);
	}
	else
	{
		if (g_strcmp0(kind, "vent") != 0)
		{
			/* (the kit has an empty one already, 0.97: one more comes back) */
			guint empties = bot_count(w->bot, craft_item_registry_lookup(w->server->items, "canister"));

			give(w, "gasoline_canister", 1);
			hold(w, "gasoline_canister");
			work(w, &lock, "emergency_generator", 0);
			g_assert_cmpuint(bot_count(w->bot, craft_item_registry_lookup(w->server->items, "canister")), ==, empties + 1);
		}
		if (g_strcmp0(kind, "turntable") == 0)
		{
			work(w, &lock, "turntable_control", 0);
			g_assert_true(bot_chat_contains(w->bot, "grinds round"));
			work(w, &lock, "turntable_control", 0);
		}
		else if (g_strcmp0(kind, "vent") == 0)
		{
			work(w, &lock, "vent_cover", 0);
			g_assert_true(bot_chat_contains(w->bot, "comes away"));
			work(w, &lock, "door_crank", 0);
		}
		else
		{
			/* the breakers, in the order the note tells */
			static const gchar *const colours[4] = { "red", "yellow", "green", "blue" };
			const gchar *note = NULL;
			const gchar *at[4];

			work(w, &lock, "wall_note", 0);
			for (i = 0; i < w->bot->chat->len; i++)
				if (strstr(g_ptr_array_index(w->bot->chat, i), "Start-up:") != NULL)
					note = strstr(g_ptr_array_index(w->bot->chat, i), "Start-up:");
			g_assert_nonnull(note);
			for (i = 0; i < 4; i++)
				at[i] = strstr(note, colours[i]);
			for (k = 0; k < 4; k++)
			{
				guint next = 0;

				for (i = 1; i < 4; i++)
					if (at[next] == NULL || (at[i] != NULL && at[i] < at[next]))
						next = i;
				{
					g_autofree gchar *name = g_strdup_printf("breaker_%s", colours[next]);

					work(w, &lock, name, 0);
				}
				at[next] = NULL;
			}
			g_assert_true(bot_chat_contains(w->bot, "The lights by the door come on"));
			if (g_strcmp0(kind, "keycard") == 0)
			{
				work(w, &lock, "card_reader", 0);
				g_assert_true(bot_chat_contains(w->bot, "wants a keycard"));
				work(w, &lock, "key_cabinet", 0);
				work(w, &lock, "card_reader", 0);
			}
			else if (g_strcmp0(kind, "levers") == 0)
			{
				/* alone: one is weighed down */
				give(w, "gravel", 1);
				hold(w, "gravel");
				work(w, &lock, "blast_lever", 0);
				work(w, &lock, "blast_lever", 1);
			}
			else
			{
				static const gchar *const places[4] = { "first", "second", "third", "last" };
				guint digits[4] = { 99, 99, 99, 99 };

				for (k = 0; k < 4; k++)
					work(w, &lock, "code_note", k);
				for (i = 0; i < w->bot->chat->len; i++)
					for (k = 0; k < 4; k++)
					{
						g_autofree gchar *mark = g_strdup_printf("the %s figure is ", places[k]);
						const gchar *p = strstr(g_ptr_array_index(w->bot->chat, i), mark);

						if (p != NULL)
							digits[k] = (guint)(p[strlen(mark)] - '0');
					}
				for (k = 0; k < 4; k++)
				{
					g_assert_cmpuint(digits[k], <, 10);
					for (i = 0; i < digits[k]; i++)
						work(w, &lock, "code_dial", k);
				}
			}
		}
	}
	/* (it is told in a message of its own, which may take a moment) */
	if (lock.guarded)
		BOT_WAIT(w->bot, w->bot->scenes > 0);
	g_assert_cmpuint(w->bot->scenes, ==, lock.guarded ? 1 : 0);
	if (lock.guarded)
	{
		g_assert_cmpstr(w->bot->scene, ==, "blast_door");
		/* the foot of its outer side */
		g_assert_cmpfloat(fabs(w->bot->scene_at[0] - lock.door[0]) + fabs(w->bot->scene_at[1] - lock.door[1]) +
		                  fabs(w->bot->scene_at[2] - (lock.door[2] + lock.door[5] + 1) * 0.5), <, 0.01);
	}
	/* halfway through opening, a restart */
	stop(w);
	start(w);
	bot_pump(w->bot, 500);
	see_door(w, &lock);
	WAIT_FOR(w->bot, 60, is_open(w, &lock, &st));
}

/* 4. over many stops and every lock: what it takes is there */
static void
test_clues(
	World         *w,
	gconstpointer  data
){
	static const struct { const gchar *kind; const gchar *block; guint n; } needs[] = {
		{ "key", "key_cabinet", 1 }, { "key", "shed_lock", 1 }, { "pumps", "pump_panel", 1 },
		{ "turntable", "turntable_control", 1 }, { "turntable", "emergency_generator", 1 },
		{ "keycard", "key_cabinet", 1 }, { "keycard", "card_reader", 1 }, { "keycard", "wall_note", 1 },
		{ "code", "code_note", 4 }, { "code", "code_dial", 4 }, { "code", "wall_note", 1 },
		{ "levers", "blast_lever", 2 }, { "levers", "wall_note", 1 }, { "levers", "breaker_blue", 1 },
		{ "vent", "vent_cover", 2 }, { "vent", "door_crank", 1 }
	};
	g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
	guint stops = 0;
	gint o;
	guint i;

	(void)data;
	for (o = -400; o <= 400 && stops < 40; o++)
	{
		CraftLineStop stop_at;
		CraftLineLock lock;
		gint at[3];

		if (!craft_world_generator_line_stop(w->server->generator, 0, 0, o, &stop_at) ||
		    !craft_world_generator_line_lock(w->server->generator, stop_at.x, stop_at.z, &lock))
			continue;
		stops++;
		g_hash_table_add(seen, (gpointer)lock.kind);
		for (i = 0; i < G_N_ELEMENTS(needs); i++)
			if (g_strcmp0(needs[i].kind, lock.kind) == 0 && !find_block(w, &lock, needs[i].block, needs[i].n - 1, at))
				g_error("stop %d (%s) at %d %d %d has no %s", o, lock.kind, lock.origin[0], lock.origin[1], lock.origin[2], needs[i].block);
	}
	g_assert_cmpuint(stops, ==, 40);
	g_assert_cmpuint(g_hash_table_size(seen), >=, 6);
}

/* 4b. what opens a stop can be walked up to (0.97): the lining of the
 * tunnel stood before the reader, the dials and the levers of every bunker,
 * which these tests, that send packets, never noticed */
#define RX (150)
#define RY (14)
#define RZ (110)

static void
test_within_reach(
	void
){
	static const gchar *const devices[] = {
		"key_cabinet", "shed_lock", "pump_panel", "turntable_control", "emergency_generator", "card_reader", "wall_note",
		"code_note", "code_dial", "blast_lever", "breaker_red", "breaker_yellow", "breaker_green", "breaker_blue", "vent_cover"
	};
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftWorldGenerator) gen = craft_world_generator_new(reg, "mainline2", craft_world_seed_from_string("librecraft"), -256, 511, NULL);
	g_autofree guint16 *box = g_new(guint16, RX * RY * RZ);
	g_autofree guint8 *seen = g_new(guint8, RX * RY * RZ);
	guint stops = 0;
	guint wrong = 0;
	gint o;

#define AT(X, Y, Z) (((Y) * RZ + (Z)) * RX + (X))
	for (o = 1; o < 900 && stops < 25; o++)
	{
		CraftLineStop stop_at;
		CraftLineLock lock;
		g_autoptr(GArray) todo = g_array_new(FALSE, FALSE, sizeof(gint));
		gint x0;
		gint y0;
		gint z0;
		gint cx;
		gint cy;
		gint cz;
		gint i;
		guint k;
		guint next;

		if (!craft_world_generator_line_stop(gen, 0, 0, o, &stop_at) ||
		    !craft_world_generator_line_lock(gen, stop_at.x, stop_at.z, &lock))
			continue;
		stops++;
		x0 = lock.origin[0] - 60;
		y0 = lock.origin[1];
		z0 = lock.origin[2] - 10;
		for (cx = x0 >> CRAFT_CHUNK_SHIFT; cx <= (x0 + RX - 1) >> CRAFT_CHUNK_SHIFT; cx++)
			for (cy = y0 >> CRAFT_CHUNK_SHIFT; cy <= (y0 + RY - 1) >> CRAFT_CHUNK_SHIFT; cy++)
				for (cz = z0 >> CRAFT_CHUNK_SHIFT; cz <= (z0 + RZ - 1) >> CRAFT_CHUNK_SHIFT; cz++)
				{
					g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(gen), cx, cy, cz);
					gint x;
					gint y;
					gint z;

					for (y = 0; y < CRAFT_CHUNK_SIZE; y++)
						for (z = 0; z < CRAFT_CHUNK_SIZE; z++)
							for (x = 0; x < CRAFT_CHUNK_SIZE; x++)
							{
								gint bx = cx * CRAFT_CHUNK_SIZE + x - x0;
								gint by = cy * CRAFT_CHUNK_SIZE + y - y0;
								gint bz = cz * CRAFT_CHUNK_SIZE + z - z0;

								if (bx >= 0 && by >= 0 && bz >= 0 && bx < RX && by < RY && bz < RZ)
									box[AT(bx, by, bz)] = lrg_voxel_chunk_get(c, x, y, z);
							}
				}
		/* from the line itself, through whatever does not stop one, and doors */
		memset(seen, 0, RX * RY * RZ);
		i = AT(60, 2, 10);
		seen[i] = 1;
		g_array_append_val(todo, i);
		for (next = 0; next < todo->len; next++)
		{
			static const gint side[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
			gint a = g_array_index(todo, gint, next);
			gint x = a % RX;
			gint z = a / RX % RZ;
			gint y = a / RX / RZ;

			for (k = 0; k < 6; k++)
			{
				gint nx = x + side[k][0];
				gint ny = y + side[k][1];
				gint nz = z + side[k][2];
				const gchar *name;

				if (nx < 0 || ny < 0 || nz < 0 || nx >= RX || ny >= RY || nz >= RZ || seen[AT(nx, ny, nz)] != 0)
					continue;
				i = AT(nx, ny, nz);
				/* touched, whatever it is; and gone through if one can */
				seen[i] = 1;
				name = (box[i] != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(reg, box[i]) : "";
				if (box[i] == LRG_VOXEL_AIR || !lrg_voxel_block_registry_is_collidable(reg, box[i]) ||
				    (strstr(name, "door") != NULL && strcmp(name, "blast_door") != 0))
					g_array_append_val(todo, i);
			}
		}
		for (i = 0; i < RX * RY * RZ; i++)
			for (k = 0; k < G_N_ELEMENTS(devices); k++)
				if (seen[i] == 0 && box[i] == lrg_voxel_block_registry_lookup(reg, devices[k]))
				{
					g_test_message("stop %d (%s): the %s at %d %d %d is walled in", o, lock.kind, devices[k], x0 + i % RX, y0 + i / RX / RZ,
					               z0 + i / RX % RZ);
					wrong++;
				}
	}
#undef AT
	g_assert_cmpuint(stops, ==, 25);
	g_assert_cmpuint(wrong, ==, 0);
}

/* 5. a bunker can't be dug or built into while it is shut, and explosives take three goes */
static void
test_guarded(
	World         *w,
	gconstpointer  data
){
	CraftLineLock lock;
	CraftTickRegion *r;
	gdouble boom[3];
	guint i;

	(void)data;
	g_assert_true(first_lock(w, "code", &lock));
	arrive(w, &lock);
	see_door(w, &lock);
	bot_pump(w->bot, 3000);
	g_assert_true(craft_train_sites_guards(w->server, lock.door[0], lock.door[1], lock.door[2]));
	g_assert_true(craft_train_sites_guards(w->server, lock.guard[0], lock.guard[1], lock.guard[2]));
	g_assert_false(craft_train_sites_guards(w->server, lock.guard[0] - 1, lock.guard[1], lock.guard[2]));
	boom[0] = lock.door[0] - 1.0;
	boom[1] = lock.door[1] + 1.0;
	boom[2] = lock.door[2] + 1.0;
	for (i = 0; i < 3; i++)
	{
		g_assert_true(craft_train_sites_guards(w->server, lock.door[0], lock.door[1], lock.door[2]));
		g_rec_mutex_lock(&RAIL(w)->lock);
		r = craft_rail_cell_region(w->server, NULL, lock.door[0], lock.door[1], lock.door[2]);
		g_assert_nonnull(r);
		craft_train_sites_exploded(w->server, r, boom, 4.0);
		g_rec_mutex_unlock(&RAIL(w)->lock);
	}
	g_assert_false(craft_train_sites_guards(w->server, lock.door[0], lock.door[1], lock.door[2]));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/train-sites/there", World, NULL, setup, test_there, teardown);
	g_test_add_func("/train-sites/spacing", test_spacing);
	g_test_add("/train-sites/first-kit", World, NULL, setup, test_first_kit, teardown);
	g_test_add("/train-sites/mended", World, NULL, setup, test_mended, teardown);
	g_test_add("/train-sites/clues", World, NULL, setup, test_clues, teardown);
	g_test_add_func("/train-sites/within-reach", test_within_reach);
	g_test_add("/train-sites/guarded", World, NULL, setup, test_guarded, teardown);
	g_test_add("/train-sites/pick", World, NULL, setup, test_pick, teardown);
	g_test_add("/train-sites/key", World, "key", setup, test_lock, teardown);
	g_test_add("/train-sites/pumps", World, "pumps", setup, test_lock, teardown);
	g_test_add("/train-sites/turntable", World, "turntable", setup, test_lock, teardown);
	g_test_add("/train-sites/keycard", World, "keycard", setup, test_lock, teardown);
	g_test_add("/train-sites/code", World, "code", setup, test_lock, teardown);
	g_test_add("/train-sites/levers", World, "levers", setup, test_lock, teardown);
	g_test_add("/train-sites/vent", World, "vent", setup, test_lock, teardown);
	return g_test_run();
}
