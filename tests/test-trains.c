/* test-trains.c - railways (0.48): track geometry, laying track and its
 * bed, points, every locomotive's power, running, the buffers, coupling,
 * riding and driving, stations and schedules, signals, overhead lines,
 * derailing, saving
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-test-bot.h"
#include "server/craft-railway-private.h"

#include <math.h>
#include <string.h>

typedef struct
{
	gchar             *dir;
	CraftConfig       *config;
	CraftServer       *server;
	CraftItemRegistry *items;
	LrgVoxelBlockRegistry *blocks;
	Bot               *bot;
	gint               x;
	gint               z;
} World;

/* a flat survival world at 100 ticks a second, its owner Hero joined */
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
	craft_config_set_string(w->config, "server.world.seed", "7", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 4, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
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
	BOT_WAIT(w->bot, bot_block(w->bot, w->x + 1, 64, w->z) > 0);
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
	if (w->bot != NULL)
		bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->blocks);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

#define ITEM(name) craft_item_registry_lookup(w->items, (name))

static void
command(
	World       *w,
	const gchar *format,
	...
) G_GNUC_PRINTF(2, 3);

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

/* the first inventory slot holding @item, -1 when none */
static gint
slot_of(
	Bot     *b,
	guint16  item
){
	guint i;

	for (i = 0; i < 36; i++)
		if (b->inv[i].item == item && b->inv[i].count > 0)
			return (gint)i;
	return -1;
}

/* the railway, read under its lock */
#define RAIL(w) ((w)->server->railway)

static guint
count(
	World      *w,
	GHashTable *(*which)(CraftRailway *)
){
	guint n;

	g_rec_mutex_lock(&RAIL(w)->lock);
	n = g_hash_table_size(which(RAIL(w)));
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return n;
}

static GHashTable *segments_of(CraftRailway *r) { return r->segments; }
static GHashTable *trains_of(CraftRailway *r) { return r->trains; }
static GHashTable *nodes_of(CraftRailway *r) { return r->nodes; }

/* the only (or the lowest-numbered) train */
static guint
first_train(
	World *w
){
	GHashTableIter iter;
	gpointer k;
	guint best = 0;

	g_rec_mutex_lock(&RAIL(w)->lock);
	g_hash_table_iter_init(&iter, RAIL(w)->trains);
	while (g_hash_table_iter_next(&iter, &k, NULL))
		if (best == 0 || GPOINTER_TO_UINT(k) < best)
			best = GPOINTER_TO_UINT(k);
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return best;
}

/* a train's numbers, read under the lock */
typedef struct
{
	gboolean exists;
	gdouble  speed;
	gdouble  front[3];
	guint    cars;
	gboolean derailed;
	gboolean held;
	gint64   at_station;
	gdouble  fuel;      /* its first car's */
	gdouble  power;
} Snap;

static Snap
snap(
	World *w,
	guint  id
){
	Snap s;
	Train *t;

	memset(&s, 0, sizeof(s));
	g_rec_mutex_lock(&RAIL(w)->lock);
	t = g_hash_table_lookup(RAIL(w)->trains, GUINT_TO_POINTER(id));
	if (t != NULL)
	{
		gdouble yaw;

		s.exists = TRUE;
		s.speed = t->speed;
		s.cars = t->cars->len;
		s.derailed = t->derailed;
		s.held = t->held;
		s.at_station = t->at_station;
		s.power = t->power;
		s.fuel = g_array_index(t->cars, TrainCar, 0).fuel;
		craft_train_car_pose(RAIL(w), t, 0, s.front, &yaw);
	}
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return s;
}

/* waits up to @seconds of wall time for @cond */
#define WAIT_FOR(w, seconds, cond) \
	G_STMT_START { \
		guint _n; \
		for (_n = 0; _n < (guint)((seconds) * 40) && !(cond); _n++) \
			bot_pump((w)->bot, 25); \
		g_assert_true(cond); \
	} G_STMT_END

/* waits for the ground at (x, z) to reach the player (the server has it loaded) */
static void
ground(
	World *w,
	gint   x,
	gint   z
){
	BOT_WAIT(w->bot, bot_block(w->bot, x, 64, z) > 0);
}

/* lays a straight from (x1, z1) to (x2, z2) on the grass (the rails at y 65) */
static void
lay(
	World *w,
	gint   x1,
	gint   z1,
	gint   x2,
	gint   z2
){
	ground(w, x1, z1);
	ground(w, x2, z2);
	command(w, "/track lay %.1f 65 %.1f %.1f 65 %.1f", x1 + 0.5, z1 + 0.5, x2 + 0.5, z2 + 0.5);
}

/* stands the player at (x, z) and sets a train down on the track nearest */
static guint
spawn(
	World       *w,
	gint         x,
	gint         z,
	const gchar *kinds
){
	guint before = count(w, trains_of);
	GHashTableIter iter;
	gpointer k;
	guint newest = 0;

	command(w, "/tp %.1f 65 %.1f", x + 0.5, z + 0.5);
	command(w, "/train spawn %s", kinds);
	WAIT_FOR(w, 5, count(w, trains_of) > before);
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_hash_table_iter_init(&iter, RAIL(w)->trains);
	while (g_hash_table_iter_next(&iter, &k, NULL))
		newest = MAX(newest, GPOINTER_TO_UINT(k));
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return newest;
}

/* ── geometry ────────────────────────────────────────────────────────── */

static void
test_geometry(void)
{
	CraftRailGeom g;
	gdouble pa[3] = { 0.5, 65.0, 0.5 };
	gdouble h[2] = { 0.0, -1.0 };
	gdouble pb[3] = { 0.5, 65.0, -40.5 };
	gdouble pc[3] = { 30.5, 65.0, -30.0 + 0.5 };
	gdouble p[3];
	gdouble hd[2];
	gdouble d;
	gdouble s;

	/* a straight: its length, its heading, its middle */
	g_assert_true(craft_rail_geom_make(pa, NULL, pb, &g));
	g_assert_false(g.arc);
	g_assert_cmpfloat_with_epsilon(g.length, 41.0, 1e-9);
	g_assert_cmpfloat_with_epsilon(g.ha[1], -1.0, 1e-9);
	craft_rail_geom_at(&g, 20.5, p, hd);
	g_assert_cmpfloat_with_epsilon(p[2], -20.0, 1e-9);

	/* a quarter turn of radius 30: tangent at both ends, the end reached */
	g_assert_true(craft_rail_geom_make(pa, h, pc, &g));
	g_assert_true(g.arc);
	g_assert_cmpfloat_with_epsilon(g.radius, 30.0, 1e-6);
	g_assert_cmpfloat_with_epsilon(fabs(g.turn), G_PI / 2.0, 1e-6);
	g_assert_cmpfloat_with_epsilon(g.length, 30.0 * G_PI / 2.0, 1e-6);
	g_assert_cmpfloat_with_epsilon(g.hb[0], 1.0, 1e-6);
	craft_rail_geom_at(&g, g.length, p, NULL);
	g_assert_cmpfloat_with_epsilon(p[0], pc[0], 1e-6);
	g_assert_cmpfloat_with_epsilon(p[2], pc[2], 1e-6);

	/* the nearest point of the curve to a point beside it */
	craft_rail_geom_at(&g, g.length * 0.3, p, NULL);
	p[0] += 1.0;
	s = craft_rail_geom_project(&g, p, &d);
	g_assert_cmpfloat(fabs(s - g.length * 0.3), <, 1.2);
	g_assert_cmpfloat(d, <=, 1.0 + 1e-6);

	/* behind the heading: no piece; too short: none */
	pb[2] = 10.0;
	g_assert_false(craft_rail_geom_make(pa, h, pb, &g));
	pb[2] = 0.6;
	g_assert_false(craft_rail_geom_make(pa, NULL, pb, &g));

	/* a grade */
	pb[1] = 66.0;
	pb[2] = -24.5;
	g_assert_true(craft_rail_geom_make(pa, NULL, pb, &g));
	g_assert_cmpfloat_with_epsilon(craft_rail_geom_grade(&g), 1.0 / 25.0, 1e-9);
}

/* every kind in data/rolling-stock.yaml is an item, and has a model */
static void
test_stock_table(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftRollingStockTable) table = craft_rolling_stock_table_load(NULL, &error);
	g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(blocks, NULL, NULL);
	guint i;
	guint locos = 0;

	g_assert_no_error(error);
	g_assert_cmpuint(craft_rolling_stock_table_get_count(table), ==, 22);
	for (i = 0; i < craft_rolling_stock_table_get_count(table); i++)
	{
		const CraftRollingStock *rs = craft_rolling_stock_table_get(table, i);
		g_autofree gchar *model = g_build_filename(craft_get_data_dir(), "models", rs->model, NULL);

		g_assert_cmpuint(craft_item_registry_lookup(items, rs->name), !=, CRAFT_ITEM_NONE);
		g_assert_true(g_file_test(model, G_FILE_TEST_IS_REGULAR));
		/* train sized: three wide, nine to eighteen long (but for the trolley) */
		if (rs->traction != CRAFT_TRACTION_HAND)
		{
			g_assert_cmpfloat(rs->length, >=, 9.0);
			g_assert_cmpfloat(rs->width, >=, 2.8);
		}
		if (rs->traction != CRAFT_TRACTION_NONE)
		{
			locos++;
			g_assert_cmpfloat(rs->power, >, 0.0);
			g_assert_cmpuint(rs->seats, >=, 1);
		}
		/* fuel engines burn a canister's fuel, steam coal */
		if (rs->traction == CRAFT_TRACTION_FUEL || rs->traction == CRAFT_TRACTION_STEAM)
			g_assert_nonnull(rs->fuels[0]);
		if (rs->traction == CRAFT_TRACTION_ELECTRIC || rs->traction == CRAFT_TRACTION_BATTERY)
			g_assert_cmpfloat(rs->draw, >, 0.0);
	}
	g_assert_cmpuint(locos, ==, 10);
	g_assert_cmpfloat(craft_rolling_stock_fuel_value(craft_rolling_stock_table_get(table, 0), "coal"), >, 0.0);
	g_assert_cmpfloat(craft_rolling_stock_fuel_value(craft_rolling_stock_table_get(table, 3), "heavy_oil_canister"), ==, 1000.0);
}

/* ── laying track ────────────────────────────────────────────────────── */

static void
test_lay(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z;
	gint64 key;
	gboolean points = FALSE;
	GHashTableIter iter;
	gpointer v;

	(void)data;
	/* 1. a straight: a bed of ballast three wide, the ground above cleared */
	command(w, "/fill %d 66 %d %d 66 %d dirt", x, z - 20, x, z - 20);
	BOT_WAIT(b, bot_block(b, x, 66, z - 20) == (gint)ITEM("dirt"));
	lay(w, x, z, x, z - 40);
	WAIT_FOR(w, 5, count(w, segments_of) == 1);
	g_assert_cmpuint(count(w, nodes_of), ==, 2);
	BOT_WAIT(b, bot_block(b, x, 64, z - 10) == (gint)ITEM("ballast"));
	g_assert_cmpint(bot_block(b, x - 1, 64, z - 10), ==, ITEM("ballast"));
	g_assert_cmpint(bot_block(b, x + 1, 64, z - 10), ==, ITEM("ballast"));
	g_assert_cmpint(bot_block(b, x + 2, 64, z - 10), ==, ITEM("grass"));
	g_assert_cmpint(bot_block(b, x, 66, z - 20), ==, 0);
	/* the client is told */
	BOT_WAIT(b, b->rail_pieces == 1);

	/* 2. a building in the way refuses it */
	command(w, "/fill %d 66 %d %d 66 %d bricks", x + 20, z - 20, x + 20, z - 20);
	BOT_WAIT(b, bot_block(b, x + 20, 66, z - 20) == (gint)ITEM("bricks"));
	lay(w, x + 20, z, x + 20, z - 40);
	bot_pump(b, 300);
	g_assert_cmpuint(count(w, segments_of), ==, 1);
	g_assert_cmpint(bot_block(b, x + 20, 66, z - 20), ==, ITEM("bricks"));

	/* 3. too tight a curve (radius 8) and too steep a grade are refused */
	lay(w, x, z - 40, x + 8, z - 48);
	command(w, "/track lay %.1f 65 %.1f %.1f 67 %.1f", x + 30.5, z + 0.5, x + 30.5, z - 19.5);
	bot_pump(b, 300);
	g_assert_cmpuint(count(w, segments_of), ==, 1);

	/* 4. a curve of radius 20 carries on from the end of the straight */
	lay(w, x, z - 40, x + 20, z - 60);
	WAIT_FOR(w, 5, count(w, segments_of) == 2);
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_hash_table_iter_init(&iter, RAIL(w)->segments);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (((RailSegment *)v)->geom.arc)
			g_assert_cmpfloat_with_epsilon(((RailSegment *)v)->geom.radius, 20.0, 1e-6);
	g_rec_mutex_unlock(&RAIL(w)->lock);

	/* 5. a second piece from the start, the same way: a set of points */
	lay(w, x, z, x + 12, z - 40);
	WAIT_FOR(w, 5, count(w, segments_of) == 3);
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_hash_table_iter_init(&iter, RAIL(w)->nodes);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (((RailNode *)v)->n[0] == 2 || ((RailNode *)v)->n[1] == 2)
			points = TRUE;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	g_assert_true(points);

	/* 6. a points lever throws them */
	command(w, "/fill %d 65 %d %d 65 %d points_lever", x - 3, z - 2, x - 3, z - 2);
	BOT_WAIT(b, bot_block(b, x - 3, 65, z - 2) == (gint)ITEM("points_lever"));
	g_assert_cmpint(craft_railway_throw_points(w->server, x - 3, 65, z - 2, 1, NULL), ==, 1);
	g_assert_cmpint(craft_railway_throw_points(w->server, x - 3, 65, z - 2, -1, NULL), ==, 0);

	/* 7. joining two track ends that do not line up: two arcs (a biarc) */
	lay(w, x + 40, z, x + 40, z - 30);
	WAIT_FOR(w, 5, count(w, segments_of) == 4);
	command(w, "/track lay %.1f 65 %.1f %.1f 65 %.1f", x + 40.5, z - 29.5, x + 20.5, z - 59.5);
	WAIT_FOR(w, 5, count(w, segments_of) == 6);

	/* 8. the stations and signals beside it are recorded */
	command(w, "/fill %d 65 %d %d 65 %d train_station", x + 3, z - 10, x + 3, z - 10);
	BOT_WAIT(b, bot_block(b, x + 3, 65, z - 10) == (gint)ITEM("train_station"));
	key = craft_block_key(x + 3, 65, z - 10);
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_assert_nonnull(g_hash_table_lookup(RAIL(w)->stations, &key));
	g_assert_cmpuint(((RailStation *)g_hash_table_lookup(RAIL(w)->stations, &key))->seg, !=, 0);
	g_rec_mutex_unlock(&RAIL(w)->lock);
	command(w, "/fill %d 65 %d %d 65 %d air", x + 3, z - 10, x + 3, z - 10);
	BOT_WAIT(b, bot_block(b, x + 3, 65, z - 10) == 0);
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_assert_null(g_hash_table_lookup(RAIL(w)->stations, &key));
	g_rec_mutex_unlock(&RAIL(w)->lock);
}

/* ── running ─────────────────────────────────────────────────────────── */

static void
test_run(
	World         *w,
	gconstpointer  data
){
	gint x = w->x + 3;
	gint z = w->z + 20;
	guint id;
	Snap s0;
	Snap s;

	(void)data;
	lay(w, x, z + 30, x, z - 30);
	lay(w, x, z - 30, x, z - 90);
	lay(w, x, z - 90, x, z - 110);
	WAIT_FOR(w, 5, count(w, segments_of) == 3);

	/* 1. a diesel locomotive, full of diesel, standing */
	id = spawn(w, x, z - 30, "diesel_locomotive");
	s0 = snap(w, id);
	g_assert_true(s0.exists);
	g_assert_cmpfloat(s0.fuel, ==, 16000.0);
	bot_pump(w->bot, 300);
	g_assert_cmpfloat(snap(w, id).speed, ==, 0.0);
	g_assert_cmpfloat(craft_pollution_at(w->server, x, z - 30), ==, 0.0);

	/* 2. full throttle: it pulls away, burning diesel and dirtying the air */
	command(w, "/train go %u", id);
	WAIT_FOR(w, 10, snap(w, id).speed > 4.0);
	s = snap(w, id);
	g_assert_cmpfloat(s.fuel, <, s0.fuel);
	g_assert_cmpfloat(s.front[2], <, s0.front[2] - 1.0);
	g_assert_cmpfloat(fabs(s.front[0] - (x + 0.5)), <, 1e-6);
	g_assert_cmpfloat(craft_pollution_at(w->server, x, (gint)s.front[2]) + craft_pollution_at(w->server, x, z - 30), >, 0.0);
	/* the client sees it */
	BOT_WAIT(w->bot, w->bot->trains_seen == 1);

	/* 3. the end of the track: the protection stops it short of the buffer, on the rails */
	WAIT_FOR(w, 20, snap(w, id).speed == 0.0 && snap(w, id).front[2] < z - 90);
	s = snap(w, id);
	g_assert_false(s.derailed);
	g_assert_cmpfloat(s.front[2], >, z - 110 - 1.0);

	/* 4. the other way */
	command(w, "/train stop %u", id);
	command(w, "/train reverse %u", id);
	command(w, "/train go %u", id);
	WAIT_FOR(w, 10, snap(w, id).front[2] > s.front[2] + 3.0);
}

/* steam: fire and water; nothing moves without them */
static void
test_steam(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z + 20;
	guint id;
	Train *t;

	(void)data;
	lay(w, x, z, x, z - 60);
	WAIT_FOR(w, 5, count(w, segments_of) == 1);
	id = spawn(w, x, z - 25, "steam_locomotive");
	/* an empty firebox */
	g_rec_mutex_lock(&RAIL(w)->lock);
	t = g_hash_table_lookup(RAIL(w)->trains, GUINT_TO_POINTER(id));
	g_array_index(t->cars, TrainCar, 0).fuel = 0.0;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	command(w, "/train go %u", id);
	bot_pump(b, 600);
	g_assert_cmpfloat(snap(w, id).speed, ==, 0.0);

	/* a coal into the firebox (a use with coal in hand), and it goes */
	command(w, "/give Hero coal 4");
	BOT_WAIT(b, slot_of(b, ITEM("coal")) >= 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(b, ITEM("coal"))));
	command(w, "/tp %.1f 65 %.1f", (x + 3) + 0.5, (z - 25) + 0.5);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, 0u, (guchar)0));
	WAIT_FOR(w, 5, snap(w, id).fuel > 0.0);
	g_assert_cmpuint(bot_count(b, ITEM("coal")), ==, 3);
	command(w, "/train go %u", id);
	WAIT_FOR(w, 10, snap(w, id).speed > 1.0);
}

/* coupling, uncoupling, picking up, riding and driving */
static void
test_couple_and_ride(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z + 20;
	guint id;
	guint id2 = 0;
	Snap s;
	GHashTableIter iter;
	gpointer k;

	(void)data;
	lay(w, x, z, x, z - 64);
	lay(w, x, z - 64, x, z - 120);
	if (count(w, segments_of) != 2)
	{
		guint i;

		for (i = 0; i < w->bot->chat->len; i++)
			g_test_message("chat: %s", (const gchar *)g_ptr_array_index(w->bot->chat, i));
	}
	WAIT_FOR(w, 5, count(w, segments_of) == 2);

	/* 1. a locomotive and two boxcars, coupled as they go down */
	id = spawn(w, x, z - 40, "diesel_locomotive,boxcar,boxcar");
	g_assert_cmpuint(count(w, trains_of), ==, 1);
	g_assert_cmpuint(snap(w, id).cars, ==, 3);

	/* 2. sneaking and using the locomotive uncouples what is behind it */
	command(w, "/tp %.1f 65 %.1f", (x + 3) + 0.5, (z - 40) + 0.5);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, 0u, (guchar)1));
	WAIT_FOR(w, 5, count(w, trains_of) == 2);
	g_assert_cmpuint(snap(w, id).cars, ==, 1);
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_hash_table_iter_init(&iter, RAIL(w)->trains);
	while (g_hash_table_iter_next(&iter, &k, NULL))
		if (GPOINTER_TO_UINT(k) != id)
			id2 = GPOINTER_TO_UINT(k);
	g_rec_mutex_unlock(&RAIL(w)->lock);
	g_assert_cmpuint(snap(w, id2).cars, ==, 2);

	/* 3. a hit picks the last car up, back into the owner's hands */
	s = snap(w, id2);
	command(w, "/tp %.1f 65 %.1f", s.front[0] + 3.0, s.front[2] + 14.0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id2, 1u, (guchar)2));
	WAIT_FOR(w, 5, snap(w, id2).cars == 1);
	BOT_WAIT(b, bot_count(b, ITEM("boxcar")) == 1);

	/* 4. the locomotive backs gently into the car: they couple again, and
	 * whoever is aboard hears it (0.97) */
	s = snap(w, id);
	command(w, "/tp %.1f 65 %.1f", s.front[0] + 3.0, s.front[2]);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, 0u, (guchar)0));
	BOT_WAIT(b, b->train_ride == id);
	command(w, "/train reverse %u", id);
	{
		Train *t;

		g_rec_mutex_lock(&RAIL(w)->lock);
		t = g_hash_table_lookup(RAIL(w)->trains, GUINT_TO_POINTER(id));
		t->throttle = 0.15;
		g_rec_mutex_unlock(&RAIL(w)->lock);
	}
	WAIT_FOR(w, 20, count(w, trains_of) == 1);
	g_assert_cmpuint(snap(w, first_train(w)).cars, ==, 2);
	id = first_train(w);
	command(w, "/train stop %u", id);
	BOT_WAIT(b, bot_chat_contains(b, "Coupled: the train is 2 cars long now."));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0u));
	BOT_WAIT(b, b->train_ride == 0);

	/* 5. the owner climbs into the cab and drives */
	s = snap(w, id);
	command(w, "/tp %.1f 65 %.1f", s.front[0] + 3.0, s.front[2]);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, 0u, (guchar)0));
	BOT_WAIT(b, b->train_ride == id && b->train_driving);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_TRAIN_CONTROL, "(uddyb)", id, 1.0, 0.0, (guchar)0, FALSE));
	WAIT_FOR(w, 10, b->train_speed > 2.0);
	/* 6. out: beside it, on foot */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_TRAIN_CONTROL, "(uddyb)", id, 0.0, 1.0, (guchar)0, FALSE));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0u));
	BOT_WAIT(b, b->train_ride == 0);
}

/* how many of @item car @car of train @id carries */
static guint
cargo_count(
	World   *w,
	guint    id,
	guint    car,
	guint16  item
){
	Train *t;
	guint n = 0;

	g_rec_mutex_lock(&RAIL(w)->lock);
	t = g_hash_table_lookup(RAIL(w)->trains, GUINT_TO_POINTER(id));
	if (t != NULL && car < t->cars->len && g_array_index(t->cars, TrainCar, car).cargo != NULL)
		n = craft_inventory_count(g_array_index(t->cars, TrainCar, car).cargo, item);
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return n;
}

/* stations, schedules, loading from a chest */
static void
test_schedule(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z + 20;
	guint id;
	gint64 alpha = craft_block_key(x + 3, 65, z - 8);
	gint64 beta = craft_block_key(x + 3, 65, z - 100);
	const gchar *const stops[] = { "Beta:3", "Alpha:3", NULL };
	g_autofree gchar *why = NULL;

	(void)data;
	lay(w, x, z, x, z - 60);
	lay(w, x, z - 60, x, z - 112);
	WAIT_FOR(w, 5, count(w, segments_of) == 2);
	command(w, "/fill %d 65 %d %d 65 %d train_station", x + 3, z - 8, x + 3, z - 8);
	command(w, "/fill %d 65 %d %d 65 %d train_station", x + 3, z - 100, x + 3, z - 100);
	command(w, "/fill %d 65 %d %d 65 %d chest", x + 4, z - 100, x + 4, z - 100);
	BOT_WAIT(b, bot_block(b, x + 4, 65, z - 100) == (gint)ITEM("chest"));
	command(w, "/put %d 65 %d iron_ore 64", x + 4, z - 100);
	command(w, "/tp %.1f 65 %.1f", (x + 4) + 0.5, (z - 8) + 0.5);
	command(w, "/station name Alpha");
	command(w, "/tp %.1f 65 %.1f", (x + 4) + 0.5, (z - 98) + 0.5);
	command(w, "/station name Beta");
	command(w, "/station mode load");
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_assert_nonnull(craft_rail_station_named(RAIL(w), "alpha"));
	g_assert_nonnull(craft_rail_station_named(RAIL(w), "Beta"));
	g_rec_mutex_unlock(&RAIL(w)->lock);

	/* a bad schedule is refused */
	id = spawn(w, x, z - 30, "diesel_locomotive,boxcar");
	{
		const gchar *const bad[] = { "Nowhere", NULL };

		g_assert_false(craft_railway_set_schedule(w->server, id, bad, &why));
		g_assert_nonnull(why);
	}

	/* to Beta, where the chest loads the boxcar, then back to Alpha (the line ends: it turns round) */
	g_assert_true(craft_railway_set_schedule(w->server, id, stops, NULL));
	WAIT_FOR(w, 30, snap(w, id).at_station == beta);
	WAIT_FOR(w, 10, cargo_count(w, id, 1, ITEM("iron_ore")) == 64);
	WAIT_FOR(w, 40, snap(w, id).at_station == alpha);
	(void)beta;
}

/* a block signal keeps a second train out of an occupied block */
static void
test_signal(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z + 20;
	guint ahead;
	guint behind;
	guint pieces;
	Snap s;

	(void)data;
	lay(w, x, z, x, z - 60);
	lay(w, x, z - 60, x, z - 120);
	WAIT_FOR(w, 5, count(w, segments_of) == 2);
	/* facing south: it controls trains going north (towards -z) */
	command(w, "/fill %d 65 %d %d 65 %d rail_signal south", x + 3, z - 40, x + 3, z - 40);
	BOT_WAIT(b, bot_block(b, x + 3, 65, z - 40) == (gint)ITEM("rail_signal"));
	/* it split the piece it stands by */
	WAIT_FOR(w, 5, count(w, segments_of) == 3);
	pieces = count(w, segments_of);
	BOT_WAIT(b, b->rail_signals == 1 && b->rail_red == 0);

	/* a train standing in the block beyond: red */
	ahead = spawn(w, x, z - 85, "boxcar");
	BOT_WAIT(b, b->rail_red == 1);

	/* a train behind runs up to it and is held short of the signal */
	behind = spawn(w, x, z - 15, "diesel_locomotive");
	command(w, "/train go %u", behind);
	WAIT_FOR(w, 20, snap(w, behind).speed == 0.0 && snap(w, behind).front[2] < z - 25);
	s = snap(w, behind);
	g_assert_cmpfloat(s.front[2], >, z - 40.0);
	g_assert_false(s.derailed);

	/* the block clears: green, and it goes on */
	command(w, "/train remove %u", ahead);
	BOT_WAIT(b, b->rail_red == 0);
	WAIT_FOR(w, 10, snap(w, behind).front[2] < z - 42.0);
	g_assert_cmpuint(count(w, segments_of), ==, pieces);
}

/* an electric locomotive goes only under a live overhead line */
static void
test_electric(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x + 3;
	gint z = w->z + 20;
	guint id;
	guint i;

	(void)data;
	lay(w, x, z, x, z - 60);
	WAIT_FOR(w, 5, count(w, segments_of) == 1);
	id = spawn(w, x, z - 25, "electric_locomotive");
	command(w, "/train go %u", id);
	bot_pump(b, 600);
	g_assert_cmpfloat(snap(w, id).speed, ==, 0.0);

	/* a mast beside the track, fed by a gas turbine through a cable */
	{
		const gchar *const blocks[] = { "gas_turbine", "industrial_cable", "catenary_mast", NULL };
		gint xs[] = { x + 6, x + 5, x + 4 };

		for (i = 0; blocks[i] != NULL; i++)
			command(w, "/fill %d 65 %d %d 65 %d %s", xs[i], z - 25, xs[i], z - 25, blocks[i]);
	}
	command(w, "/put %d 65 %d natural_gas_canister 16", x + 6, z - 25);
	BOT_WAIT(b, bot_block(b, x + 4, 65, z - 25) == (gint)ITEM("catenary_mast"));
	/* the track under it is electrified: the client draws the wire */
	WAIT_FOR(w, 10, snap(w, id).speed > 1.0);
	g_assert_cmpfloat(snap(w, id).power, >, 0.0);
}

/* too fast into a tight curve: off the rails, the crude spilt */
static void
test_derail(
	World         *w,
	gconstpointer  data
){
	gint x = w->x + 3;
	gint z = w->z + 20;
	guint id;
	Train *t;

	(void)data;
	lay(w, x, z, x, z - 60);
	lay(w, x, z - 60, x + 12, z - 72);
	WAIT_FOR(w, 5, count(w, segments_of) == 2);
	id = spawn(w, x, z - 30, "diesel_electric_locomotive,tank_car");
	g_rec_mutex_lock(&RAIL(w)->lock);
	t = g_hash_table_lookup(RAIL(w)->trains, GUINT_TO_POINTER(id));
	g_array_index(t->cars, TrainCar, 1).fluid = g_strdup("crude_oil");
	g_array_index(t->cars, TrainCar, 1).fluid_mb = 8000.0;
	/* already flat out (the protection only slows a train driven to a schedule for curves) */
	t->ordered = TRUE;    /* (nobody is on it: it would brake) */
	t->speed = 26.0;
	t->throttle = 1.0;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	WAIT_FOR(w, 10, snap(w, id).derailed);
	g_rec_mutex_lock(&RAIL(w)->lock);
	t = g_hash_table_lookup(RAIL(w)->trains, GUINT_TO_POINTER(id));
	g_assert_cmpfloat(g_array_index(t->cars, TrainCar, 1).fluid_mb, ==, 0.0);
	g_rec_mutex_unlock(&RAIL(w)->lock);
	/* back on with /train rerail */
	command(w, "/train rerail %u", id);
	WAIT_FOR(w, 5, !snap(w, id).derailed);
}

/* railways.yaml: the track, the stations and the trains come back */
static void
test_save(
	World         *w,
	gconstpointer  data
){
	gint x = w->x + 3;
	gint z = w->z + 20;
	g_autofree gchar *path = g_build_filename(w->dir, "railways.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(CraftServer) again = NULL;
	g_autoptr(GError) error = NULL;
	guint id;

	(void)data;
	lay(w, x, z, x, z - 60);
	lay(w, x, z - 60, x + 30, z - 90);
	WAIT_FOR(w, 5, count(w, segments_of) == 2);
	command(w, "/fill %d 65 %d %d 65 %d train_station", x + 3, z - 8, x + 3, z - 8);
	command(w, "/tp %.1f 65 %.1f", (x + 4) + 0.5, (z - 8) + 0.5);
	command(w, "/station name Depot");
	id = spawn(w, x, z - 40, "gas_turbine_locomotive,passenger_coach");
	command(w, "/save");
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "segments:\n  - ["));
	g_assert_nonnull(strstr(text, "name: \"Depot\""));
	g_assert_nonnull(strstr(text, "kind: \"gas_turbine_locomotive\""));

	/* a second server on the same world reads it all back */
	bot_free(w->bot);
	w->bot = NULL;
	craft_server_stop(w->server, NULL);
	again = craft_server_new(w->config, w->dir);
	g_assert_true(craft_server_start(again, FALSE, &error));
	g_assert_no_error(error);
	g_rec_mutex_lock(&again->railway->lock);
	g_assert_cmpuint(g_hash_table_size(again->railway->segments), ==, 2);
	g_assert_nonnull(craft_rail_station_named(again->railway, "Depot"));
	g_assert_nonnull(g_hash_table_lookup(again->railway->trains, GUINT_TO_POINTER(id)));
	g_assert_cmpuint(((Train *)g_hash_table_lookup(again->railway->trains, GUINT_TO_POINTER(id)))->cars->len, ==, 2);
	g_rec_mutex_unlock(&again->railway->lock);
	craft_server_stop(again, NULL);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/trains/geometry", test_geometry);
	g_test_add_func("/trains/stock", test_stock_table);
	g_test_add("/trains/lay", World, NULL, world_setup, test_lay, world_teardown);
	g_test_add("/trains/run", World, NULL, world_setup, test_run, world_teardown);
	g_test_add("/trains/steam", World, NULL, world_setup, test_steam, world_teardown);
	g_test_add("/trains/couple-and-ride", World, NULL, world_setup, test_couple_and_ride, world_teardown);
	g_test_add("/trains/schedule", World, NULL, world_setup, test_schedule, world_teardown);
	g_test_add("/trains/signal", World, NULL, world_setup, test_signal, world_teardown);
	g_test_add("/trains/electric", World, NULL, world_setup, test_electric, world_teardown);
	g_test_add("/trains/derail", World, NULL, world_setup, test_derail, world_teardown);
	g_test_add("/trains/save", World, NULL, world_setup, test_save, world_teardown);
	return g_test_run();
}
