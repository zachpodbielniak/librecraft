/* test-train-rooms.c - the train cars one lives in (0.74)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every car's layout fits its model and its doors meet the next car's; a
 * car spawned on the track gets a room that goes where the train goes; one
 * boards it from the ground, builds in it standing and moving, and walks
 * from car to car; what needs the ground is refused; planters grow; power
 * and water are shared; a stranger is kept out; picking a car up neither
 * loses nor copies what is in it; uncoupling, derailing, a damaged save
 * and a restart keep the rooms with their cars.
 */

#include "librecraft.h"
#include "craft-test-bot.h"
#include "../src/server/craft-railway-private.h"

#include <math.h>
#include <string.h>

typedef struct
{
	gchar             *dir;
	CraftConfig       *config;
	CraftServer       *server;
	LrgVoxelBlockRegistry *reg;
	CraftItemRegistry *items;
	Bot               *bot;
	gint               x;       /* the track runs north and south at x + 3 */
	gint               z;
} World;

#define ITEM(name)  craft_item_registry_lookup(w->items, (name))
#define BLOCK(name) lrg_voxel_block_registry_lookup(w->reg, (name))
#define RAIL(w)     ((w)->server->railway)

#define WAIT_FOR(w, seconds, cond) \
	G_STMT_START { \
		guint _n; \
		for (_n = 0; _n < (guint)((seconds) * 40) && !(cond); _n++) \
			bot_pump((w)->bot, 25); \
		g_assert_true(cond); \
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
	w->reg = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->reg, NULL, NULL);
	start(w);
	w->x = (gint)floor(w->bot->spawn[0]) + 3;
	w->z = (gint)floor(w->bot->spawn[2]);
	BOT_WAIT(w->bot, bot_block(w->bot, w->x, 64, w->z) > 0);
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
}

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

static guint
trains(
	World *w
){
	guint n;

	g_rec_mutex_lock(&RAIL(w)->lock);
	n = g_hash_table_size(RAIL(w)->trains);
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return n;
}

/* how many cars a train has, 0: there is no such train */
static guint
cars(
	World *w,
	guint  id
){
	Train *t;
	guint n;

	g_rec_mutex_lock(&RAIL(w)->lock);
	t = g_hash_table_lookup(RAIL(w)->trains, GUINT_TO_POINTER(id));
	n = (t != NULL) ? t->cars->len : 0;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return n;
}

static void
set_speed(
	World   *w,
	guint    id,
	gdouble  speed
){
	Train *t;

	g_rec_mutex_lock(&RAIL(w)->lock);
	t = g_hash_table_lookup(RAIL(w)->trains, GUINT_TO_POINTER(id));
	g_assert_nonnull(t);
	t->speed = speed;
	t->throttle = (speed > 0.0) ? 0.5 : 0.0;
	t->brake = (speed > 0.0) ? 0.0 : 1.0;
	g_rec_mutex_unlock(&RAIL(w)->lock);
}

/* where a car is now */
static void
car_pose(
	World   *w,
	guint    id,
	guint    car,
	gdouble *pos,
	gdouble *yaw
){
	Train *t;

	g_rec_mutex_lock(&RAIL(w)->lock);
	t = g_hash_table_lookup(RAIL(w)->trains, GUINT_TO_POINTER(id));
	g_assert_nonnull(t);
	craft_train_car_pose(RAIL(w), t, car, pos, yaw);
	g_rec_mutex_unlock(&RAIL(w)->lock);
}

/* the entity that is the room of car @car of train @id, 0: not seen (yet) */
static guint
room_of(
	World *w,
	Bot   *b,
	guint  id,
	guint  car
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	(void)w;
	g_hash_table_iter_init(&iter, b->entity_extra);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		guint t = 0;
		guint c = 0;

		if (g_hash_table_contains(b->entities, k) && g_variant_lookup(v, "car", "(uu)", &t, &c) && t == id && c == car)
			return GPOINTER_TO_UINT(k);
	}
	return 0;
}

static LrgVoxelGrid *
grid_of(
	World *w,
	guint  room
){
	GVariant *extra = g_hash_table_lookup(w->bot->entity_extra, GUINT_TO_POINTER(room));
	g_autoptr(GVariant) g = (extra != NULL) ? g_variant_lookup_value(extra, "grid", G_VARIANT_TYPE_BYTESTRING) : NULL;
	g_autoptr(GBytes) bytes = NULL;

	g_assert_nonnull(g);
	bytes = g_variant_get_data_as_bytes(g);
	return lrg_voxel_grid_new_from_bytes(w->reg, bytes, 1.0f, NULL);
}

static guint16
cell_at(
	World *w,
	guint  room,
	gint   x,
	gint   y,
	gint   z
){
	g_autoptr(LrgVoxelGrid) g = grid_of(w, room);

	return lrg_voxel_grid_get_voxel(g, x, y, z, NULL);
}

static void
systems(
	World   *w,
	guint    room,
	gdouble *battery,
	gdouble *water
){
	GVariant *extra = g_hash_table_lookup(w->bot->entity_extra, GUINT_TO_POINTER(room));
	gboolean gen;
	gboolean climate;

	g_assert_nonnull(extra);
	g_assert_true(g_variant_lookup(extra, "camper", "(ddbb)", battery, water, &gen, &climate));
}

/* the world position of a point of a car's room */
static void
in_car(
	World   *w,
	guint    id,
	guint    car,
	gdouble  x,
	gdouble  y,
	gdouble  z,
	gdouble *out
){
	g_autoptr(LrgVoxelGrid) g = grid_of(w, room_of(w, w->bot, id, car));
	gdouble l[3];
	gdouble pos[3];
	gdouble yaw;

	l[0] = x;
	l[1] = y;
	l[2] = z;
	car_pose(w, id, car, pos, &yaw);
	lrg_voxel_grid_set_pose(g, pos[0], pos[1] - 0.6, pos[2], yaw * G_PI / 180.0);
	lrg_voxel_grid_to_world(g, l, out);
}

/* puts the player's feet in a car */
static void
stand(
	World   *w,
	guint    id,
	guint    car,
	gdouble  x,
	gdouble  z
){
	gdouble p[3];

	in_car(w, id, car, x, 2.05, z, p);
	command(w, "/tp %.3f %.3f %.3f", p[0], p[1], p[2]);
	bot_pump(w->bot, 200);
}

/* the player stays at a point of a moving car, as a client carried by it */
static void
ride_at(
	World   *w,
	Bot     *b,
	guint    id,
	guint    car,
	gdouble  x,
	gdouble  z,
	guint    ms
){
	guint n;

	for (n = 0; n < ms / 50; n++)
	{
		gdouble p[3];

		in_car(w, id, car, x, 2.05, z, p);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", p[0], p[1], p[2], 0.0, 0.0, TRUE));
		bot_pump(b, 50);
		if (b != w->bot)
			bot_pump(w->bot, 5);
	}
}

static void
use(
	Bot      *b,
	guint     room,
	gint      x,
	gint      y,
	gint      z,
	gboolean  sneak
){
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RV_USE, "(uiiib)", room, x, y, z, sneak));
	bot_pump(b, 250);
}

static void
dig(
	Bot   *b,
	guint  room,
	gint   x,
	gint   y,
	gint   z
){
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RV_DIG, "(uiii)", room, x, y, z));
	bot_pump(b, 250);
}

static void
place(
	World       *w,
	guint        room,
	gint         x,
	gint         y,
	gint         z,
	const gchar *block
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_RV_PLACE, "(uiiiq)", room, x, y, z, BLOCK(block)));
	bot_pump(w->bot, 250);
}

/* gives the player @n of an item and puts it in their hand */
static void
hold(
	World       *w,
	const gchar *name,
	guint        n
){
	Bot *b = w->bot;
	guint i;

	if (bot_count(b, ITEM(name)) == 0)
	{
		command(w, "/give Hero %s %u", name, n);
		BOT_WAIT(b, bot_count(b, ITEM(name)) == n);
	}
	for (i = 0; i < 9; i++)
		if (b->inv[i].item == ITEM(name))
		{
			b->selected = i;
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
			bot_pump(b, 150);
			return;
		}
	g_assert_not_reached();
}

/* a straight of @length to the north and a train on it, its rooms seen */
static guint
line_and_train(
	World       *w,
	gint         length,
	const gchar *kinds
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint id = 0;
	guint i;
	gint at;
	Train *t = NULL;

	command(w, "/tp %d.5 65 %d.5", w->x - 5, w->z);
	for (at = 30; at > -length; at -= 60)
	{
		gint to = MAX(at - 60, -length);

		/* the ground there is loaded (and sent) before the rails go on it */
		if (at < 30)
			command(w, "/tp %d.5 65 %d.5", w->x - 5, w->z + (at + to) / 2);
		BOT_WAIT(w->bot, bot_block(w->bot, w->x, 64, w->z + at) > 0 && bot_block(w->bot, w->x, 64, w->z + to) > 0);
		command(w, "/track lay %d.5 65 %d.5 %d.5 65 %d.5", w->x, w->z + at, w->x, w->z + to);
	}
	command(w, "/tp %d.5 65 %d.5", w->x - 5, w->z - 10);
	command(w, "/train spawn %s", kinds);
	WAIT_FOR(w, 5, trains(w) == 1);
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_hash_table_iter_init(&iter, RAIL(w)->trains);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		id = GPOINTER_TO_UINT(k);
		t = v;
	}
	/* the train points north, whichever way it was set down */
	g_assert_nonnull(t);
	i = t->cars->len;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	g_assert_cmpuint(i, >, 0);
	return id;
}

/* ── the layouts ─────────────────────────────────────────────────────── */

/* each car: as long as its room less the coupler, a door in the middle of
 * both ends (or no end at all), a clear way between them, a lamp to see by */
static void
test_layouts(
	void
){
	static const gchar *const names[] = { "living_car", "workshop_car", "armoured_car", "greenhouse_car",
	                                      "generator_car", "deck_car" };
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, &error);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(reg, NULL, &error);
	g_autoptr(CraftCamperTable) t = craft_camper_table_load(NULL, reg, &error);
	g_autoptr(CraftVehicleTable) vehicles = craft_vehicle_table_load(NULL, &error);
	CraftRollingStockTable *stock = craft_rolling_stock_table_load(NULL, &error);
	guint i;

	g_assert_no_error(error);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		g_autoptr(LrgVoxelGrid) g = craft_camper_table_build(t, names[i]);
		const CraftVehicleSpec *spec = craft_vehicle_table_lookup(vehicles, names[i]);
		gint kind = craft_rolling_stock_table_find(stock, names[i]);
		const CraftRollingStock *rs;
		guint sx;
		guint sy;
		guint sz;
		guint z;

		g_assert_nonnull(g);
		g_assert_nonnull(spec);
		g_assert_cmpint(spec->car_room, !=, CRAFT_CAR_ROOM_NONE);
		g_assert_cmpint(kind, >=, 0);
		rs = craft_rolling_stock_table_get(stock, (guint)kind);
		g_assert_true(rs->room);
		g_assert_cmpfloat(rs->width, ==, 5.0);
		g_assert_true(craft_item_registry_lookup(items, names[i]) != CRAFT_ITEM_NONE);
		lrg_voxel_grid_get_size(g, &sx, &sy, &sz);
		g_assert_cmpuint(sx, ==, 5);
		g_assert_cmpuint(sy, ==, 6);
		/* two coupled cars' ends meet: a gap one steps over without falling */
		g_assert_cmpfloat(fabs(rs->length + craft_rolling_stock_table_get_limits(stock)->coupler - sz), <, 0.7);
		for (z = 0; z < sz; z++)
		{
			guint16 feet = lrg_voxel_grid_get_voxel(g, 2, 2, (gint)z, NULL);
			guint16 head = lrg_voxel_grid_get_voxel(g, 2, 3, (gint)z, NULL);
			gboolean end = z == 0 || z == sz - 1;

			/* the floor, and over it the aisle or the end's door */
			g_assert_cmpuint(lrg_voxel_grid_get_voxel(g, 2, 1, (gint)z, NULL), !=, LRG_VOXEL_AIR);
			if (end && spec->car_room == CRAFT_CAR_ROOM_CLOSED)
			{
				g_assert_true(craft_camper_door_of(reg, feet, NULL, NULL));
				g_assert_true(craft_camper_door_of(reg, head, NULL, NULL));
			}
			else if (!end)
			{
				g_assert_cmpuint(feet, ==, LRG_VOXEL_AIR);
				g_assert_cmpuint(head, ==, LRG_VOXEL_AIR);
			}
		}
	}
	craft_rolling_stock_table_free(stock);
}

/* ── living in one ───────────────────────────────────────────────────── */

/* a car gets a room where it stands, and one gets into it from the ground */
static void
test_board(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	guint room;
	gdouble p[3];
	guint teleports;

	(void)data;
	id = line_and_train(w, 60, "living_car,deck_car");
	WAIT_FOR(w, 5, (room = room_of(w, b, id, 0)) != 0 && room_of(w, b, id, 1) != 0);
	g_assert_cmpuint(cell_at(w, room, 1, 2, 10), ==, BLOCK("camper_stove"));
	/* beside its side door (4, 2, 8), on the grass */
	in_car(w, id, 0, 6.5, 0.6, 8.5, p);
	command(w, "/tp %.2f 65 %.2f", p[0], p[2]);
	teleports = b->teleports;
	use(b, room, 4, 2, 8, FALSE);
	BOT_WAIT(b, b->teleports > teleports);
	BOT_WAIT(b, cell_at(w, room, 4, 2, 8) == BLOCK("car_door_open"));
	in_car(w, id, 0, 3.5, 2.02, 8.5, p);
	g_assert_cmpfloat(fabs(b->teleported[0] - p[0]) + fabs(b->teleported[1] - p[1]) + fabs(b->teleported[2] - p[2]), <, 0.3);
	/* inside, the same door only opens and shuts */
	teleports = b->teleports;
	use(b, room, 4, 2, 8, FALSE);
	BOT_WAIT(b, cell_at(w, room, 4, 2, 8) == BLOCK("car_door"));
	g_assert_cmpuint(b->teleports, ==, teleports);
	/* the deck car: up onto it where one uses its edge */
	in_car(w, id, 1, 6.5, 0.6, 6.5, p);
	command(w, "/tp %.2f 65 %.2f", p[0], p[2]);
	teleports = b->teleports;
	use(b, room_of(w, b, id, 1), 4, 1, 6, FALSE);
	BOT_WAIT(b, b->teleports > teleports);
}

/* sets what is broken on a car, as one found on a siding has it */
static void
set_broken(
	World *w,
	guint  id,
	guint  car,
	guint  broken
){
	Train *t;

	g_rec_mutex_lock(&RAIL(w)->lock);
	t = g_hash_table_lookup(RAIL(w)->trains, GUINT_TO_POINTER(id));
	g_assert_nonnull(t);
	g_array_index(t->cars, TrainCar, car).broken = broken;
	g_rec_mutex_unlock(&RAIL(w)->lock);
}

static guint
get_broken(
	World *w,
	guint  id,
	guint  car
){
	Train *t;
	guint broken;

	g_rec_mutex_lock(&RAIL(w)->lock);
	t = g_hash_table_lookup(RAIL(w)->trains, GUINT_TO_POINTER(id));
	g_assert_nonnull(t);
	broken = g_array_index(t->cars, TrainCar, car).broken;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return broken;
}

/* a broken car says what it takes to one who walks up to it, and is mended
 * from the ground (0.97): only one who stood on it had been told */
static void
test_broken_from_below(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	guint deck;
	guint teleports;
	gdouble p[3];

	(void)data;
	id = line_and_train(w, 60, "living_car,deck_car");
	WAIT_FOR(w, 5, room_of(w, b, id, 0) != 0 && (deck = room_of(w, b, id, 1)) != 0);
	command(w, "/gamemode survival");
	set_broken(w, id, 1, RAIL_BROKEN_WHEELS | RAIL_BROKEN_COUPLING);
	in_car(w, id, 1, 6.5, 0.6, 6.5, p);
	command(w, "/tp %.2f 65 %.2f", p[0], p[2]);
	/* 1. without a wrench: told, and up onto it as ever */
	teleports = b->teleports;
	use(b, deck, 4, 1, 6, FALSE);
	BOT_WAIT(b, b->teleports > teleports);
	BOT_WAIT(b, bot_chat_contains(b, "wheels are broken"));
	g_assert_cmpuint(get_broken(w, id, 1), ==, RAIL_BROKEN_WHEELS | RAIL_BROKEN_COUPLING);
	/* 2. with a wrench and the parts: mended from the ground, one part a use */
	command(w, "/give Hero wrench 1");
	command(w, "/give Hero steel_ingot 2");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", 0));
	command(w, "/tp %.2f 65 %.2f", p[0], p[2]);
	BOT_WAIT(b, bot_count(b, ITEM("steel_ingot")) == 2);
	teleports = b->teleports;
	use(b, deck, 4, 1, 6, FALSE);
	BOT_WAIT(b, get_broken(w, id, 1) == RAIL_BROKEN_COUPLING);
	g_assert_cmpuint(b->teleports, ==, teleports);
	/* 3. a whole car says nothing of the kind, wrench or not */
	set_broken(w, id, 1, 0);
	use(b, deck, 4, 1, 6, FALSE);
	BOT_WAIT(b, b->teleports > teleports);
}

/* building in a standing car: what may go in, what may not */
static void
test_building(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	guint room;
	guint deck;

	(void)data;
	id = line_and_train(w, 60, "workshop_car,deck_car");
	WAIT_FOR(w, 5, (room = room_of(w, b, id, 0)) != 0 && (deck = room_of(w, b, id, 1)) != 0);
	stand(w, id, 0, 2.5, 8.5);
	/* its walls and floor are the car */
	dig(b, room, 0, 2, 8);
	BOT_WAIT(b, bot_chat_contains(b, "That is part of the car."));
	/* a block goes in and comes out again */
	hold(w, "oak_planks", 4);
	place(w, room, 1, 2, 8, "oak_planks");
	BOT_WAIT(b, cell_at(w, room, 1, 2, 8) == BLOCK("oak_planks") && bot_count(b, ITEM("oak_planks")) == 3);
	dig(b, room, 1, 2, 8);
	BOT_WAIT(b, cell_at(w, room, 1, 2, 8) == LRG_VOXEL_AIR && bot_count(b, ITEM("oak_planks")) == 4);
	/* not under the floor, nor in a cell that is taken, nor a block not held */
	place(w, room, 2, 0, 8, "oak_planks");
	place(w, room, 0, 2, 8, "oak_planks");
	place(w, room, 1, 2, 7, "stone");
	bot_pump(b, 300);
	g_assert_cmpuint(bot_count(b, ITEM("oak_planks")), ==, 4);
	g_assert_cmpuint(cell_at(w, room, 1, 2, 7), ==, LRG_VOXEL_AIR);
	/* a chest would have nothing in it; a pipe has nothing to join */
	hold(w, "chest", 1);
	place(w, room, 1, 2, 8, "chest");
	BOT_WAIT(b, bot_chat_contains(b, "That only works in the ground"));
	g_assert_cmpuint(bot_count(b, ITEM("chest")), ==, 1);
	g_assert_cmpuint(cell_at(w, room, 1, 2, 8), ==, LRG_VOXEL_AIR);
	/* the deck: up from its floor, its whole width and height */
	stand(w, id, 1, 2.5, 6.5);
	hold(w, "oak_planks", 4);
	place(w, deck, 0, 2, 6, "oak_planks");
	place(w, deck, 4, 5, 6, "oak_planks");
	BOT_WAIT(b, cell_at(w, deck, 0, 2, 6) == BLOCK("oak_planks") && cell_at(w, deck, 4, 5, 6) == BLOCK("oak_planks"));
	place(w, deck, 0, 0, 6, "oak_planks");
	bot_pump(b, 300);
	g_assert_cmpuint(bot_count(b, ITEM("oak_planks")), ==, 2);
	/* a door is one item and two cells */
	hold(w, "car_door", 1);
	place(w, deck, 2, 2, 9, "car_door");
	BOT_WAIT(b, cell_at(w, deck, 2, 2, 9) == BLOCK("car_door") && cell_at(w, deck, 2, 3, 9) == BLOCK("car_door"));
	dig(b, deck, 2, 3, 9);
	BOT_WAIT(b, cell_at(w, deck, 2, 2, 9) == LRG_VOXEL_AIR && bot_count(b, ITEM("car_door")) == 1);
	/* 0.82: so is anything two blocks high, broken by either half, and not
	 * where something is above */
	hold(w, "stop_sign", 1);
	place(w, deck, 2, 2, 9, "stop_sign");
	BOT_WAIT(b, cell_at(w, deck, 2, 2, 9) == BLOCK("stop_sign") && cell_at(w, deck, 2, 3, 9) == BLOCK("stop_sign_top"));
	g_assert_cmpuint(bot_count(b, ITEM("stop_sign")), ==, 0);
	dig(b, deck, 2, 3, 9);
	BOT_WAIT(b, cell_at(w, deck, 2, 2, 9) == LRG_VOXEL_AIR && bot_count(b, ITEM("stop_sign")) == 1);
	g_assert_cmpuint(cell_at(w, deck, 2, 3, 9), ==, LRG_VOXEL_AIR);
	hold(w, "oak_planks", 1);
	place(w, deck, 2, 3, 9, "oak_planks");
	BOT_WAIT(b, cell_at(w, deck, 2, 3, 9) == BLOCK("oak_planks"));
	hold(w, "stop_sign", 1);
	place(w, deck, 2, 2, 9, "stop_sign");
	BOT_WAIT(b, bot_chat_contains(b, "it needs more room above"));
	g_assert_cmpuint(cell_at(w, deck, 2, 2, 9), ==, LRG_VOXEL_AIR);
}

/* at speed, over the borders of tick regions: building in it, walking into
 * the next car, a stove used; the room stays with the car */
static void
test_moving(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	guint room = 0;
	guint next = 0;
	gdouble from[3];
	gdouble to[3];
	gdouble yaw;
	guint n;

	(void)data;
	id = line_and_train(w, 330, "diesel_locomotive,workshop_car,living_car");
	WAIT_FOR(w, 5, room_of(w, b, id, 1) != 0 && room_of(w, b, id, 2) != 0);
	hold(w, "oak_planks", 8);
	command(w, "/give Hero raw_beef 1");
	stand(w, id, 1, 2.5, 8.5);
	car_pose(w, id, 1, from, &yaw);
	set_speed(w, id, 14.0);
	ride_at(w, b, id, 1, 2.5, 8.5, 1500);
	room = room_of(w, b, id, 1);
	g_assert_cmpuint(room, !=, 0);
	/* a wall in a car doing 50 km/h */
	for (n = 0; n < 3; n++)
	{
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RV_PLACE, "(uiiiq)", room, 1, 2, (gint)(7 + n), BLOCK("oak_planks")));
		ride_at(w, b, id, 1, 2.5, 8.5, 300);
	}
	/* back through both doors into the living car, still moving */
	for (n = 0; n <= 6; n++)
		ride_at(w, b, id, 1, 2.5, 8.5 + n * 0.7, 50);
	for (n = 0; n <= 10; n++)
		ride_at(w, b, id, 2, 2.5, 0.4 + n, 50);
	ride_at(w, b, id, 2, 2.5, 10.5, 200);
	next = room_of(w, b, id, 2);
	g_assert_cmpuint(next, !=, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RV_USE, "(uiiib)", next, 1, 2, 11, FALSE));
	ride_at(w, b, id, 2, 2.5, 10.5, 1500);
	set_speed(w, id, 0.0);
	ride_at(w, b, id, 2, 2.5, 10.5, 600);
	car_pose(w, id, 1, to, &yaw);
	/* far enough to have crossed regions and shards (each 128 blocks at most) */
	g_assert_cmpfloat(hypot(to[0] - from[0], to[2] - from[2]), >, 60.0);
	WAIT_FOR(w, 5, (room = room_of(w, b, id, 1)) != 0);
	for (n = 0; n < 3; n++)
		g_assert_cmpuint(cell_at(w, room, 1, 2, (gint)(7 + n)), ==, BLOCK("oak_planks"));
	g_assert_cmpuint(bot_count(b, ITEM("oak_planks")), ==, 5);
	g_assert_false(b->dead);
	/* and it is where its car is */
	{
		gdouble *at = g_hash_table_lookup(b->entity_pos, GUINT_TO_POINTER(room));

		g_assert_nonnull(at);
		g_assert_cmpfloat(hypot(at[0] - to[0], at[2] - to[2]), <, 3.0);
	}
}

/* seeds in a planter grow on the car's water, and are harvested */
static void
test_planters(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	guint room;
	gdouble battery;
	gdouble water;
	gdouble water2;
	CraftVehicle *v = NULL;
	guint16 state = 99;
	guint n;

	(void)data;
	id = line_and_train(w, 60, "greenhouse_car");
	WAIT_FOR(w, 5, (room = room_of(w, b, id, 0)) != 0);
	stand(w, id, 0, 2.5, 3.5);
	/* a planter with nothing fit to plant in hand says what it is */
	use(b, room, 1, 2, 3, FALSE);
	BOT_WAIT(b, bot_chat_contains(b, "A planter"));
	hold(w, "wheat_seeds", 2);
	use(b, room, 1, 2, 3, FALSE);
	BOT_WAIT(b, cell_at(w, room, 1, 3, 3) == BLOCK("wheat_crop"));
	g_assert_cmpuint(bot_count(b, ITEM("wheat_seeds")), ==, 1);
	/* not twice in the same one */
	use(b, room, 1, 2, 3, FALSE);
	bot_pump(b, 200);
	g_assert_cmpuint(bot_count(b, ITEM("wheat_seeds")), ==, 1);
	/* pulled up young it gives its seed back */
	dig(b, room, 1, 3, 3);
	BOT_WAIT(b, bot_count(b, ITEM("wheat_seeds")) == 2);
	use(b, room, 1, 2, 3, FALSE);
	BOT_WAIT(b, cell_at(w, room, 1, 3, 3) == BLOCK("wheat_crop"));
	systems(w, room, &battery, &water);
	/* an hour in a moment: a room of its own, off the server's threads */
	{
		g_autoptr(CraftVehicleTable) t = craft_vehicle_table_load(NULL, NULL);

		v = craft_vehicle_new(craft_vehicle_table_lookup(t, "greenhouse_car"), w->items);
		craft_mobile_grid_attach(w->server, v, "Hero");
		lrg_voxel_grid_set_voxel(((CraftCamper *)craft_vehicle_get_camper(v))->grid, 1, 3, 3, BLOCK("wheat_crop"), 0);
		water2 = ((CraftCamper *)craft_vehicle_get_camper(v))->water;
		for (n = 0; n < 200; n++)
			craft_car_room_grow(w->server, v, 60.0);
		lrg_voxel_grid_get_voxel(((CraftCamper *)craft_vehicle_get_camper(v))->grid, 1, 3, 3, &state);
		g_assert_cmpuint(state, ==, 3);
		g_assert_cmpfloat(((CraftCamper *)craft_vehicle_get_camper(v))->water, ==, water2 - 3 * 50.0);
		/* a dry tank: nothing grows */
		((CraftCamper *)craft_vehicle_get_camper(v))->water = 0.0;
		lrg_voxel_grid_set_voxel(((CraftCamper *)craft_vehicle_get_camper(v))->grid, 1, 3, 3, BLOCK("wheat_crop"), 0);
		for (n = 0; n < 200; n++)
			craft_car_room_grow(w->server, v, 60.0);
		lrg_voxel_grid_get_voxel(((CraftCamper *)craft_vehicle_get_camper(v))->grid, 1, 3, 3, &state);
		g_assert_cmpuint(state, ==, 0);
		g_object_unref(v);
	}
}

/* the cars of a train share what is in their batteries and tanks */
static void
test_sharing(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	guint living;
	guint gen;
	gdouble b0;
	gdouble b1;
	gdouble w0;
	gdouble w1;
	CraftVehicleTable *t;
	const CraftVehicleSpec *s0;
	const CraftVehicleSpec *s1;

	(void)data;
	id = line_and_train(w, 60, "living_car,generator_car");
	WAIT_FOR(w, 5, (living = room_of(w, b, id, 0)) != 0 && (gen = room_of(w, b, id, 1)) != 0);
	t = craft_vehicle_table_load(NULL, NULL);
	s0 = craft_vehicle_table_lookup(t, "living_car");
	s1 = craft_vehicle_table_lookup(t, "generator_car");
	/* the generator, started from its panel, fills both alike */
	stand(w, id, 1, 2.5, 6.5);
	use(b, gen, 3, 2, 7, TRUE);
	BOT_WAIT(b, bot_chat_contains(b, "The generator"));
	bot_pump(b, 2500);
	systems(w, living, &b0, &w0);
	systems(w, gen, &b1, &w1);
	g_assert_cmpfloat(fabs(b0 / s0->battery - b1 / s1->battery), <, 0.02);
	g_assert_cmpfloat(fabs(w0 / s0->water - w1 / s1->water), <, 0.02);
	craft_vehicle_table_free(t);
}

/* ── whose it is ─────────────────────────────────────────────────────── */

/* a stranger may walk through a train, not change or empty it; a locked
 * car keeps them out, a trusted friend may do as the owner */
static void
test_strangers(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	Bot *o;
	guint id;
	guint room;
	gdouble p[3];
	guint k;

	(void)data;
	id = line_and_train(w, 60, "living_car");
	WAIT_FOR(w, 5, (room = room_of(w, b, id, 0)) != 0);
	o = bot_join(w->server, "Other");
	BOT_WAIT(o, o->id != 0);
	BOT_WAIT(o, room_of(w, o, id, 0) == room);
	/* Other walks there (moves are taken up to 12 blocks a packet) */
	in_car(w, id, 0, 2.5, 2.05, 10.5, p);
	for (k = 1; k <= 6; k++)
	{
		bot_send(o, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", o->spawn[0] + (p[0] - o->spawn[0]) * k / 6.0,
		                                    o->spawn[1] + (p[1] - o->spawn[1]) * k / 6.0,
		                                    o->spawn[2] + (p[2] - o->spawn[2]) * k / 6.0, 0.0, 0.0, TRUE));
		bot_pump(o, 100);
	}
	dig(o, room, 1, 2, 10);
	BOT_WAIT(o, bot_chat_contains(o, "This car is Hero's."));
	use(o, room, 1, 3, 10, FALSE);                      /* a cabinet */
	bot_pump(o, 300);
	g_assert_null(o->container_kind);
	/* nor by naming the car as a vehicle, which a client of the game never does */
	g_ptr_array_set_size(o->chat, 0);
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", room, TRUE));
	BOT_WAIT(o, bot_chat_contains(o, "This car is Hero's."));
	g_assert_null(o->container_kind);
	/* the car itself is not theirs to take */
	g_ptr_array_set_size(o->chat, 0);
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, 0u, (guchar)2));
	BOT_WAIT(o, bot_chat_contains(o, "That is not your train."));
	/* locked: not even the stove */
	stand(w, id, 0, 2.5, 7.5);
	command(w, "/camper lock");
	BOT_WAIT(b, bot_chat_contains(b, "is locked"));
	g_ptr_array_set_size(o->chat, 0);
	use(o, room, 1, 2, 10, FALSE);
	BOT_WAIT(o, bot_chat_contains(o, "Hero's car is locked."));
	/* nor a seat */
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, 0u, (guchar)0));
	BOT_WAIT(o, bot_chat_contains(o, "That car is locked."));
	/* trusted: the stove comes out */
	command(w, "/camper trust Other");
	dig(o, room, 1, 2, 10);
	BOT_WAIT(o, bot_count(o, ITEM("camper_stove")) == 1);
	bot_pump(b, 200);
	g_assert_cmpuint(cell_at(w, room, 1, 2, 10), ==, LRG_VOXEL_AIR);
	bot_free(o);
}

/* picked up, a car takes nothing with it and leaves nothing twice */
static void
test_pick_up(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	guint room;
	gdouble p[3];

	(void)data;
	id = line_and_train(w, 60, "living_car");
	WAIT_FOR(w, 5, (room = room_of(w, b, id, 0)) != 0);
	stand(w, id, 0, 2.5, 7.5);
	/* not with someone in it */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, 0u, (guchar)2));
	BOT_WAIT(b, bot_chat_contains(b, "Somebody is in it."));
	/* two planks built in, the stove taken out */
	hold(w, "oak_planks", 2);
	place(w, room, 1, 2, 7, "oak_planks");
	place(w, room, 3, 2, 7, "oak_planks");
	BOT_WAIT(b, bot_count(b, ITEM("oak_planks")) == 0);
	stand(w, id, 0, 2.5, 9.5);
	dig(b, room, 1, 2, 10);
	BOT_WAIT(b, bot_count(b, ITEM("camper_stove")) == 1);
	in_car(w, id, 0, 7.5, 0.6, 8.5, p);
	command(w, "/tp %.2f 65 %.2f", p[0], p[2]);
	/* stripped it stays */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, 0u, (guchar)2));
	BOT_WAIT(b, bot_chat_contains(b, "It misses 1 of what it was made with"));
	g_assert_cmpuint(bot_count(b, ITEM("living_car")), ==, 0);
	/* whole again it comes along, the planks beside it, once */
	stand(w, id, 0, 2.5, 9.5);
	hold(w, "camper_stove", 1);
	place(w, room, 1, 2, 10, "camper_stove");
	BOT_WAIT(b, bot_count(b, ITEM("camper_stove")) == 0);
	command(w, "/tp %.2f 65 %.2f", p[0], p[2]);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, 0u, (guchar)2));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, 0u, (guchar)2));
	BOT_WAIT(b, bot_count(b, ITEM("living_car")) == 1);
	bot_pump(b, 500);
	g_assert_cmpuint(bot_count(b, ITEM("living_car")), ==, 1);
	g_assert_cmpuint(bot_count(b, ITEM("oak_planks")), ==, 2);
	g_assert_cmpuint(bot_count(b, ITEM("camper_stove")), ==, 0);
	g_assert_cmpuint(trains(w), ==, 0);
	/* the room is gone with it */
	WAIT_FOR(w, 5, !g_hash_table_contains(b->entities, GUINT_TO_POINTER(room)));
	/* what is in the cabinets has to come out first */
	command(w, "/train spawn living_car");
	WAIT_FOR(w, 5, trains(w) == 1);
}

/* ── what happens to trains ──────────────────────────────────────────── */

/* the rear cars uncoupled with someone in them, and the rails left */
static void
test_uncouple_derail(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	guint rest = 0;
	guint room;
	gdouble p[3];
	GHashTableIter iter;
	gpointer k;
	Train *t;

	(void)data;
	id = line_and_train(w, 60, "diesel_locomotive,workshop_car,living_car");
	WAIT_FOR(w, 5, room_of(w, b, id, 1) != 0 && (room = room_of(w, b, id, 2)) != 0);
	stand(w, id, 2, 2.5, 7.5);
	hold(w, "oak_planks", 2);
	place(w, room, 1, 2, 7, "oak_planks");
	BOT_WAIT(b, cell_at(w, room, 1, 2, 7) == BLOCK("oak_planks"));
	/* behind the workshop car, from the front end of the last one */
	stand(w, id, 2, 2.5, 1.5);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, 1u, (guchar)1));
	WAIT_FOR(w, 5, trains(w) == 2);
	g_assert_cmpuint(cars(w, id), ==, 2);
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_hash_table_iter_init(&iter, RAIL(w)->trains);
	while (g_hash_table_iter_next(&iter, &k, NULL))
		if (GPOINTER_TO_UINT(k) != id)
			rest = GPOINTER_TO_UINT(k);
	g_rec_mutex_unlock(&RAIL(w)->lock);
	/* the same room, now the first car of the other train; still lived in */
	WAIT_FOR(w, 5, room_of(w, b, rest, 0) == room);
	stand(w, rest, 0, 2.5, 7.5);
	g_assert_cmpuint(cell_at(w, room, 1, 2, 7), ==, BLOCK("oak_planks"));
	place(w, room, 3, 2, 7, "oak_planks");
	BOT_WAIT(b, cell_at(w, room, 3, 2, 7) == BLOCK("oak_planks"));
	/* off the rails: the room goes on as it was, and comes back with it */
	g_rec_mutex_lock(&RAIL(w)->lock);
	t = g_hash_table_lookup(RAIL(w)->trains, GUINT_TO_POINTER(rest));
	t->derailed = TRUE;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	bot_pump(b, 500);
	g_assert_false(b->dead);
	in_car(w, rest, 0, 2.5, 2.05, 7.5, p);
	dig(b, room, 3, 2, 7);
	BOT_WAIT(b, cell_at(w, room, 3, 2, 7) == LRG_VOXEL_AIR);
	command(w, "/train rerail %u", rest);
	bot_pump(b, 300);
	g_assert_cmpuint(room_of(w, b, rest, 0), ==, room);
}

/* a restart: what was built and how it stood; a save damaged so that two
 * cars name one room, and a room no car names */
static void
test_saved(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	guint room;
	guint other;
	g_autofree gchar *rpath = g_build_filename(w->dir, "railways.yaml", NULL);
	g_autofree gchar *vpath = g_build_filename(w->dir, "vehicles.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *vtext = NULL;
	gchar *first;
	gchar *second;
	gdouble battery;
	gdouble water;
	gdouble battery2;
	gdouble water2;
	guint i;

	(void)data;
	id = line_and_train(w, 60, "workshop_car,workshop_car");
	WAIT_FOR(w, 5, (room = room_of(w, b, id, 0)) != 0 && room_of(w, b, id, 1) != 0);
	stand(w, id, 0, 2.5, 8.5);
	hold(w, "oak_planks", 2);
	place(w, room, 1, 2, 8, "oak_planks");
	BOT_WAIT(b, cell_at(w, room, 1, 2, 8) == BLOCK("oak_planks"));
	systems(w, room, &battery, &water);
	command(w, "/save");
	stop(w);
	start(w);
	b = w->bot;
	WAIT_FOR(w, 10, (room = room_of(w, b, id, 0)) != 0 && (other = room_of(w, b, id, 1)) != 0);
	g_assert_cmpuint(cell_at(w, room, 1, 2, 8), ==, BLOCK("oak_planks"));
	g_assert_cmpuint(cell_at(w, other, 1, 2, 8), ==, LRG_VOXEL_AIR);
	systems(w, room, &battery2, &water2);
	g_assert_cmpfloat(fabs(battery2 - battery), <, 5.0);
	g_assert_cmpfloat(fabs(water2 - water), <, 5.0);
	stop(w);

	/* the second car's room: the first one's number */
	g_assert_true(g_file_get_contents(rpath, &text, NULL, NULL));
	first = strstr(text, "room: ");
	g_assert_nonnull(first);
	second = strstr(first + 1, "room: ");
	g_assert_nonnull(second);
	{
		GString *s = g_string_new_len(text, second - text);

		g_string_append_len(s, first, strcspn(first, "\n,}"));
		g_string_append(s, second + strcspn(second, "\n,}"));
		g_assert_true(g_file_set_contents(rpath, s->str, -1, NULL));
		g_string_free(s, TRUE);
	}
	start(w);
	b = w->bot;
	WAIT_FOR(w, 10, (room = room_of(w, b, id, 0)) != 0 && (other = room_of(w, b, id, 1)) != 0);
	/* the first has it, the second a new one, and no one the planks twice */
	g_assert_cmpuint(room, !=, other);
	g_assert_cmpuint(cell_at(w, room, 1, 2, 8), ==, BLOCK("oak_planks"));
	g_assert_cmpuint(cell_at(w, other, 1, 2, 8), ==, LRG_VOXEL_AIR);
	bot_pump(b, 300);
	/* the room nobody named is kept, not thrown away with what is in it */
	command(w, "/save");
	stop(w);
	g_assert_true(g_file_get_contents(vpath, &vtext, NULL, NULL));
	for (i = 0, first = vtext; (first = strstr(first, "workshop_car")) != NULL; first++)
		i++;
	g_assert_cmpuint(i, ==, 3);
}

/* trains of two owners touch and stay two: else one of them could take the
 * other's cars off the track with all that is in them */
static void
test_owners(
	World         *w,
	gconstpointer  data
){
	guint id;
	guint rest = 0;
	guint round;
	GHashTableIter iter;
	gpointer k;

	(void)data;
	id = line_and_train(w, 60, "workshop_car,living_car");
	WAIT_FOR(w, 5, room_of(w, w->bot, id, 1) != 0);
	stand(w, id, 1, 2.5, 1.5);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, 0u, (guchar)1));
	WAIT_FOR(w, 5, trains(w) == 2);
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_hash_table_iter_init(&iter, RAIL(w)->trains);
	while (g_hash_table_iter_next(&iter, &k, NULL))
		if (GPOINTER_TO_UINT(k) != id)
			rest = GPOINTER_TO_UINT(k);
	g_rec_mutex_unlock(&RAIL(w)->lock);
	for (round = 0; round < 2; round++)
	{
		Train *t;

		g_rec_mutex_lock(&RAIL(w)->lock);
		t = g_hash_table_lookup(RAIL(w)->trains, GUINT_TO_POINTER(rest));
		g_assert_nonnull(t);
		g_free(t->owner);
		t->owner = g_strdup(round == 0 ? "Other" : "Hero");
		t->moving = 1;
		t->speed = 1.5;
		t->brake = 0.0;
		g_rec_mutex_unlock(&RAIL(w)->lock);
		if (round == 0)
		{
			bot_pump(w->bot, 3000);
			g_assert_cmpuint(trains(w), ==, 2);
		}
		else
			WAIT_FOR(w, 5, trains(w) == 1);
	}
}

/* a bed in a car whose train went on without its sleeper, beyond every
 * region: they wake in it all the same */
static void
test_bed_far(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	guint room;
	gint cell[3] = { -1, -1, -1 };
	gdouble p[3];
	gdouble yaw;
	gint x;
	gint y;
	gint z;

	(void)data;
	id = line_and_train(w, 60, "living_car");
	WAIT_FOR(w, 5, (room = room_of(w, b, id, 0)) != 0);
	{
		g_autoptr(LrgVoxelGrid) g = grid_of(w, room);
		guint sx;
		guint sy;
		guint sz;

		lrg_voxel_grid_get_size(g, &sx, &sy, &sz);
		for (y = 0; y < (gint)sy; y++)
			for (z = 0; z < (gint)sz; z++)
				for (x = 0; x < (gint)sx; x++)
					if (cell[0] < 0 && lrg_voxel_grid_get_voxel(g, x, y, z, NULL) == BLOCK("camper_bed"))
					{
						cell[0] = x;
						cell[1] = y;
						cell[2] = z;
					}
	}
	g_assert_cmpint(cell[0], >=, 0);
	stand(w, id, 0, 2.5, cell[2] + 0.5);
	use(b, room, cell[0], cell[1], cell[2], FALSE);
	BOT_WAIT(b, bot_chat_contains(b, "travels with the car"));
	command(w, "/tp %d.5 66 %d.5", w->x + 600, w->z);
	BOT_WAIT(b, !g_hash_table_contains(b->entities, GUINT_TO_POINTER(room)));
	g_rec_mutex_lock(&RAIL(w)->lock);
	((Train *)g_hash_table_lookup(RAIL(w)->trains, GUINT_TO_POINTER(id)))->moving = 1;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	set_speed(w, id, 6.0);
	bot_pump(b, 1500);
	set_speed(w, id, 0.0);
	bot_pump(b, 500);
	command(w, "/kill");
	BOT_WAIT(b, b->dead);
	b->teleports = 0;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	BOT_WAIT(b, !b->dead && b->teleports > 0);
	car_pose(w, id, 0, p, &yaw);
	g_assert_cmpfloat(fabs(b->teleported[0] - p[0]), <, 3.0);
	g_assert_cmpfloat(fabs(b->teleported[2] - p[2]), <, 7.0);
	g_assert_cmpfloat(b->teleported[1], >, p[1]);
}

/* (0.128) out of the cab of a running train, or dead: it stops by itself, and
 * does not when a command set it going */
static void
test_left_alone(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	Train *t;
	guint id;
	gdouble p[3];
	gdouble yaw;
	guint i;

	(void)data;
	id = line_and_train(w, 330, "diesel_locomotive,living_car");
	g_rec_mutex_lock(&RAIL(w)->lock);
	t = g_hash_table_lookup(RAIL(w)->trains, GUINT_TO_POINTER(id));
	g_free(t->owner);
	t->owner = g_strdup("Hero");
	g_rec_mutex_unlock(&RAIL(w)->lock);

	/* 1. stepping out brakes it, 2. dying in the cab does */
	for (i = 0; i < 2; i++)
	{
		car_pose(w, id, 0, p, &yaw);
		command(w, "/tp %.2f 65 %.2f", p[0] + 3.0, p[2]);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, 0u, (guchar)0));
		BOT_WAIT(b, b->train_ride == id && b->train_driving);
		set_speed(w, id, 9.0);
		bot_pump(b, 300);
		if (i == 0)
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0u));
		else
			command(w, "/kill");
		WAIT_FOR(w, 15, (bot_pump(b, 20), t->speed <= 0.0));
		g_assert_cmpfloat(t->brake, ==, 1.0);
		g_assert_cmpfloat(t->throttle, ==, 0.0);
	}
	BOT_WAIT(b, b->dead);

	/* 3. a command's train needs nobody */
	command(w, "/train go %u", id);
	bot_pump(b, 6000);
	g_assert_cmpfloat(t->throttle, ==, 1.0);
	command(w, "/train stop %u", id);
}

/* (0.128) whose bed is in a running car wakes in it, not on the track before
 * the next one; and a train hurts nobody who just came back */
static void
test_woken_running(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	CraftSession *s = NULL;
	GHashTableIter iter;
	gpointer v;
	guint id;
	guint room;
	gint cell[3] = { -1, -1, -1 };
	gdouble p[3];
	gdouble yaw;
	gdouble bed = 0.0;
	guint i;

	(void)data;
	id = line_and_train(w, 330, "living_car,living_car");
	WAIT_FOR(w, 5, (room = room_of(w, b, id, 0)) != 0);
	{
		g_autoptr(LrgVoxelGrid) g = grid_of(w, room);
		guint sx;
		guint sy;
		guint sz;
		guint x;
		guint y;
		guint z;

		lrg_voxel_grid_get_size(g, &sx, &sy, &sz);
		for (y = 0; y < sy; y++)
			for (z = 0; z < sz; z++)
				for (x = 0; x < sx; x++)
					if (cell[0] < 0 && lrg_voxel_grid_get_voxel(g, x, y, z, NULL) == BLOCK("camper_bed"))
					{
						cell[0] = (gint)x;
						cell[1] = (gint)y;
						cell[2] = (gint)z;
					}
	}
	g_assert_cmpint(cell[0], >=, 0);
	stand(w, id, 0, 2.5, cell[2] + 0.5);
	use(b, room, cell[0], cell[1], cell[2], FALSE);
	BOT_WAIT(b, bot_chat_contains(b, "travels with the car"));
	command(w, "/gamemode survival");
	command(w, "/kill");
	BOT_WAIT(b, b->dead);
	g_rec_mutex_lock(&RAIL(w)->lock);
	((Train *)g_hash_table_lookup(RAIL(w)->trains, GUINT_TO_POINTER(id)))->ordered = TRUE;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	set_speed(w, id, 8.0);
	b->teleports = 0;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	BOT_WAIT(b, !b->dead && b->teleports > 0);
	g_hash_table_iter_init(&iter, w->server->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		s = v;
	g_assert_nonnull(s);
	/* (its client says nothing yet: they go along, and stay by the bed) */
	for (i = 0; i < 16; i++)
	{
		gdouble off;

		bot_pump(b, 100);
		if (i < 2)
			continue;
		car_pose(w, id, 0, p, &yaw);
		off = hypot(s->pos[0] - p[0], s->pos[2] - p[2]);
		if (i == 2)
			bed = off;
		g_assert_cmpfloat(fabs(off - bed), <, 1.5);
		g_assert_cmpfloat(s->pos[1], >, p[1] + 0.9);
	}
	g_assert_cmpfloat(b->health, ==, 20.0);

	/* on the track before it, just back: put aside, not hurt */
	set_speed(w, id, 0.0);
	bot_pump(b, 300);
	car_pose(w, id, 0, p, &yaw);
	s->shelter_ticks = 400;
	command(w, "/tp %.2f 65 %.2f", p[0], p[2] - 9.0);
	s->shelter_ticks = 400;
	set_speed(w, id, 5.0);
	WAIT_FOR(w, 10, (bot_pump(b, 20), s->struck_ticks > 0));
	bot_pump(b, 200);
	g_assert_cmpfloat(b->health, ==, 20.0);
}

/* two doors, one on the other, are two when the car is picked up */
static void
test_doors(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	guint room;
	gdouble p[3];

	(void)data;
	id = line_and_train(w, 60, "deck_car");
	WAIT_FOR(w, 5, (room = room_of(w, b, id, 0)) != 0);
	stand(w, id, 0, 2.5, 6.5);
	hold(w, "car_door", 2);
	place(w, room, 1, 2, 8, "car_door");
	place(w, room, 1, 4, 8, "car_door");
	BOT_WAIT(b, bot_count(b, ITEM("car_door")) == 0);
	/* and a sign's upper half is no item of its own */
	hold(w, "stop_sign", 1);
	place(w, room, 3, 2, 8, "stop_sign");
	BOT_WAIT(b, cell_at(w, room, 3, 3, 8) == BLOCK("stop_sign_top"));
	in_car(w, id, 0, 7.5, 0.6, 8.5, p);
	command(w, "/tp %.2f 65 %.2f", p[0], p[2]);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, 0u, (guchar)2));
	BOT_WAIT(b, bot_count(b, ITEM("deck_car")) == 1);
	g_assert_cmpuint(bot_count(b, ITEM("car_door")), ==, 2);
	g_assert_cmpuint(bot_count(b, ITEM("stop_sign")), ==, 1);
	g_assert_cmpuint(bot_count(b, ITEM("stop_sign_top")), ==, 0);
}

/* packets with cells and rooms that are not there, or far away */
static void
test_bad_packets(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	guint room;
	g_autoptr(LrgVoxelGrid) before = NULL;
	g_autoptr(LrgVoxelGrid) after = NULL;
	g_autoptr(GBytes) b0 = NULL;
	g_autoptr(GBytes) b1 = NULL;
	static const gint cells[][3] = { { -1, 2, 2 }, { 5, 2, 2 }, { 2, 6, 2 }, { 2, 2, 13 }, { G_MININT, 0, 0 },
	                                 { G_MAXINT, G_MAXINT, G_MAXINT } };
	guint i;

	(void)data;
	id = line_and_train(w, 60, "workshop_car");
	WAIT_FOR(w, 5, (room = room_of(w, b, id, 0)) != 0);
	stand(w, id, 0, 2.5, 8.5);
	hold(w, "oak_planks", 2);
	before = grid_of(w, room);
	for (i = 0; i < G_N_ELEMENTS(cells); i++)
	{
		dig(b, room, cells[i][0], cells[i][1], cells[i][2]);
		place(w, room, cells[i][0], cells[i][1], cells[i][2], "oak_planks");
		use(b, room, cells[i][0], cells[i][1], cells[i][2], FALSE);
	}
	dig(b, room + 1000, 1, 2, 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id, 77u, (guchar)2));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", id + 9, 0u, (guchar)2));
	/* from out of reach */
	command(w, "/tp %d.5 65 %d.5", w->x - 20, w->z - 10);
	dig(b, room, 1, 2, 1);
	bot_pump(b, 400);
	after = grid_of(w, room);
	b0 = lrg_voxel_grid_to_bytes(before);
	b1 = lrg_voxel_grid_to_bytes(after);
	g_assert_true(g_bytes_equal(b0, b1));
	g_assert_cmpuint(bot_count(b, ITEM("oak_planks")), ==, 2);
	g_assert_cmpuint(cars(w, id), ==, 1);
}

/* 0.81: a car a mod adds is as livable as the game's own: its room is
 * there with the systems the mod gave it, keeps what is built in it over a
 * restart, and nobody carries the car off (it has no item) */
static void
test_mod_car(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *mods = g_build_filename(g_getenv("CRAFT_TEST_SOURCE_DIR") != NULL ? g_getenv("CRAFT_TEST_SOURCE_DIR") : ".",
	                                          "mods", NULL);
	const gchar *paths[] = { mods, NULL };
	const gchar *off[] = { "example_command", "example_mode_class", NULL };   /* nothing to compile */
	const CraftVehicleSpec *spec;
	guint id;
	guint room = 0;
	gdouble battery = -1.0;
	gdouble water = -1.0;

	(void)data;
	stop(w);
	craft_config_set_string_list(w->config, "server.mods.paths", paths, NULL);
	craft_config_set_string_list(w->config, "server.mods.disabled", off, NULL);
	craft_config_set_boolean(w->config, "server.mods.require_matching_client_mods", FALSE, NULL);
	start(w);
	spec = craft_vehicle_table_lookup(w->server->vehicle_table, "example_bunk_car");
	g_assert_nonnull(spec);
	g_assert_cmpstr(spec->label, ==, "Bunk car");
	g_assert_cmpint(spec->car_room, ==, CRAFT_CAR_ROOM_CLOSED);
	g_assert_true(spec->climate);

	id = line_and_train(w, 60, "example_bunk_car");
	WAIT_FOR(w, 5, (room = room_of(w, w->bot, id, 0)) != 0);
	systems(w, room, &battery, &water);
	g_assert_cmpfloat(battery, >, 0.0);
	g_assert_cmpfloat(water, ==, spec->water * 0.25);
	g_assert_cmpuint(cell_at(w, room, 1, 2, 1), ==, BLOCK("camper_bed"));
	stand(w, id, 0, 2.5, 6.5);

	stop(w);
	start(w);
	WAIT_FOR(w, 5, trains(w) == 1);
	WAIT_FOR(w, 5, (room = room_of(w, w->bot, id, 0)) != 0);
	g_assert_cmpuint(cell_at(w, room, 1, 2, 1), ==, BLOCK("camper_bed"));
	/* once: the saved one, not another beside it */
	g_assert_cmpuint(g_hash_table_size(w->server->car_rooms), ==, 1);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/train-rooms/layouts", test_layouts);
	g_test_add("/train-rooms/board", World, NULL, setup, test_board, teardown);
	g_test_add("/train-rooms/broken-from-below", World, NULL, setup, test_broken_from_below, teardown);
	g_test_add("/train-rooms/building", World, NULL, setup, test_building, teardown);
	g_test_add("/train-rooms/moving", World, NULL, setup, test_moving, teardown);
	g_test_add("/train-rooms/planters", World, NULL, setup, test_planters, teardown);
	g_test_add("/train-rooms/sharing", World, NULL, setup, test_sharing, teardown);
	g_test_add("/train-rooms/strangers", World, NULL, setup, test_strangers, teardown);
	g_test_add("/train-rooms/pick-up", World, NULL, setup, test_pick_up, teardown);
	g_test_add("/train-rooms/uncouple-derail", World, NULL, setup, test_uncouple_derail, teardown);
	g_test_add("/train-rooms/saved", World, NULL, setup, test_saved, teardown);
	g_test_add("/train-rooms/owners", World, NULL, setup, test_owners, teardown);
	g_test_add("/train-rooms/bed-far", World, NULL, setup, test_bed_far, teardown);
	g_test_add("/train-rooms/left-alone", World, NULL, setup, test_left_alone, teardown);
	g_test_add("/train-rooms/woken-running", World, NULL, setup, test_woken_running, teardown);
	g_test_add("/train-rooms/doors", World, NULL, setup, test_doors, teardown);
	g_test_add("/train-rooms/mod-car", World, NULL, setup, test_mod_car, teardown);
	g_test_add("/train-rooms/bad-packets", World, NULL, setup, test_bad_packets, teardown);
	return g_test_run();
}
