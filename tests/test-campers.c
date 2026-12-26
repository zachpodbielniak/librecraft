/* test-campers.c - campers and the motorhome (0.60)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The layouts (data/campers.yaml) build into grids of their size with their
 * fittings, doors turned out; a camper on a real server tells its clients
 * its interior; the fittings work from inside it (the stove cooks, the
 * sink fills a bottle, the panel starts the generator, which charges the
 * battery on the camper's own fuel, the heater/AC switches); its shell
 * cannot be broken, its fittings come out and go back, only by its owner;
 * a camper's bed is a spawn point that travels with it; it outlives a
 * restart with what was fitted in it; an engine idles on fuel; a siphon
 * hose fills a jerry can from a wreck, which pours into a tank.
 */

#include "librecraft.h"
#include "craft-test-bot.h"

#include <math.h>
#include <string.h>

typedef struct
{
	gchar             *dir;
	CraftConfig       *config;
	CraftServer       *server;
	Bot               *bot;
	LrgVoxelBlockRegistry *reg;
	CraftItemRegistry *items;
	gdouble            base[3];   /* where the camper is summoned */
} World;

#define ITEM(name) craft_item_registry_lookup(w->items, (name))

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
	craft_config_set_int(w->config, "server.performance.view_distance", 3, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	w->reg = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->reg, NULL, NULL);
	start(w);
	/* the camper's floor centre on the ground beside the spawn, facing north */
	w->base[0] = floor(w->bot->spawn[0]) + 8.5;
	w->base[1] = floor(w->bot->spawn[1]);
	w->base[2] = floor(w->bot->spawn[2]) + 0.5;
	while (w->base[1] > 0 && bot_block(w->bot, (gint)floor(w->base[0]), (gint)w->base[1] - 1, (gint)floor(w->base[2])) == 0)
		w->base[1] -= 1.0;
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

/* the camper the bot sees (the first vehicle that says it has a grid) */
static guint
camper_id(
	Bot *b
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	g_hash_table_iter_init(&iter, b->entity_extra);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		g_autoptr(GVariant) g = g_variant_lookup_value(v, "grid", G_VARIANT_TYPE_BYTESTRING);

		if (g != NULL && g_hash_table_contains(b->entities, k))
			return GPOINTER_TO_UINT(k);
	}
	return 0;
}

/* the camper's interior as its clients were last told */
static LrgVoxelGrid *
grid_of(
	World *w,
	guint  id
){
	GVariant *extra = g_hash_table_lookup(w->bot->entity_extra, GUINT_TO_POINTER(id));
	g_autoptr(GVariant) g = (extra != NULL) ? g_variant_lookup_value(extra, "grid", G_VARIANT_TYPE_BYTESTRING) : NULL;
	g_autoptr(GBytes) bytes = NULL;

	g_assert_nonnull(g);
	bytes = g_variant_get_data_as_bytes(g);
	return lrg_voxel_grid_new_from_bytes(w->reg, bytes, 1.0f, NULL);
}

static guint16
cell_at(
	World *w,
	guint  id,
	gint   x,
	gint   y,
	gint   z
){
	g_autoptr(LrgVoxelGrid) g = grid_of(w, id);

	return lrg_voxel_grid_get_voxel(g, x, y, z, NULL);
}

static void
systems(
	World    *w,
	guint     id,
	gdouble  *battery,
	gdouble  *water,
	gboolean *generator,
	gboolean *climate
){
	GVariant *extra = g_hash_table_lookup(w->bot->entity_extra, GUINT_TO_POINTER(id));

	g_assert_nonnull(extra);
	g_assert_true(g_variant_lookup(extra, "camper", "(ddbb)", battery, water, generator, climate));
}

static guint
summon(
	World       *w,
	const gchar *kind
){
	Bot *b = w->bot;

	commandf(w, "/summon %s %.1f %.1f %.1f 0", kind, w->base[0], w->base[1], w->base[2]);
	BOT_WAIT(b, camper_id(b) != 0);
	return camper_id(b);
}

/* stand in the aisle of the travel trailer: grid (2.5, 2, 6.5), the pivot
 * (2.5, 0, 5) at the base */
static void
aboard(
	World *w
){
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0], w->base[1] + 2.0, w->base[2] + 1.5);
	bot_pump(w->bot, 300);
}

static void
use(
	World    *w,
	guint     id,
	gint      x,
	gint      y,
	gint      z,
	gboolean  sneak
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_RV_USE, "(uiiib)", id, x, y, z, sneak));
	bot_pump(w->bot, 250);
}

/* puts a stack of @item in the hand (moved to the hotbar's first slot if needed) */
static void
select_item(
	World   *w,
	guint16  item
){
	Bot *b = w->bot;
	guint i;

	for (i = 0; i < 9; i++)
		if (b->inv[i].item == item)
		{
			b->selected = i;
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
			bot_pump(b, 150);
			return;
		}
	g_assert_not_reached();
}

/* ── the layouts ─────────────────────────────────────────────────────── */

static void
test_layouts(
	void
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, &error);
	g_autoptr(CraftCamperTable) t = NULL;
	const gchar *names[] = { "teardrop", "travel_trailer", "fifth_wheel", "motorhome", "sailboat", "barge", "airship", "mars_rover" };
	guint i;

	g_assert_no_error(error);
	t = craft_camper_table_load(NULL, reg, &error);
	g_assert_no_error(error);
	g_assert_nonnull(t);
	/* these seven, the six railway cars of 0.74 (test-train-rooms) and the five sections of the ship to Mars (0.79, test-crossing) */
	g_assert_cmpuint(craft_camper_table_get_count(t), ==, 19);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		g_autoptr(LrgVoxelGrid) g = craft_camper_table_build(t, names[i]);
		guint sx;
		guint sy;
		guint sz;
		guint x;
		guint y;
		guint z;
		guint beds = 0;
		guint doors = 0;

		g_assert_nonnull(g);
		lrg_voxel_grid_get_size(g, &sx, &sy, &sz);
		g_assert_cmpuint(sy, >=, 4);
		for (y = 0; y < sy; y++)
			for (z = 0; z < sz; z++)
				for (x = 0; x < sx; x++)
				{
					guint16 st;
					guint16 id = lrg_voxel_grid_get_voxel(g, (gint)x, (gint)y, (gint)z, &st);
					CraftCamperFixture f = craft_camper_fixture_of(reg, id);

					if (f == CRAFT_CAMPER_FIXTURE_BED)
						beds++;
					/* every door is in the right wall and faces out (east, 1) */
					if (f == CRAFT_CAMPER_FIXTURE_DOOR)
					{
						doors++;
						g_assert_cmpuint(x, ==, sx - 1);
						g_assert_cmpuint(st >> 8, ==, 1);
					}
				}
		g_assert_cmpuint(beds, >, 0);
		g_assert_cmpuint(doors, ==, 2);   /* one door, two cells high */
	}
	g_assert_null(craft_camper_table_build(t, "nothing"));
	g_assert_true(craft_camper_is_shell(reg, lrg_voxel_block_registry_lookup(reg, "camper_siding")));
	g_assert_false(craft_camper_is_shell(reg, lrg_voxel_block_registry_lookup(reg, "camper_stove")));
	g_assert_cmpint(craft_camper_fixture_of(reg, lrg_voxel_block_registry_lookup(reg, "camper_fridge")), ==,
	                CRAFT_CAMPER_FIXTURE_STORAGE);
}

/* a layout with a row of the wrong length is refused with where it is */
static void
test_bad_layout(
	void
){
	g_autofree gchar *dir = bot_tmp_dir();
	g_autofree gchar *path = g_build_filename(dir, "campers.yaml", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftCamperTable) t = NULL;

	g_assert_true(g_file_set_contents(path, "legend:\n  S: camper_siding\ncampers:\n  box:\n    size: [2, 1, 2]\n"
	                                        "    layers:\n      - [\"SS\", \"S\"]\n", -1, NULL));
	t = craft_camper_table_load(dir, reg, &error);
	g_assert_null(t);
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY);
	g_assert_nonnull(strstr(error->message, "row 1"));
	bot_rm_rf(dir);
}

/* ── a camper on a server ────────────────────────────────────────────── */

/* its clients are told its interior and its systems */
static void
test_interior(
	World         *w,
	gconstpointer  data
){
	guint id;
	g_autoptr(LrgVoxelGrid) g = NULL;
	guint sx;
	guint sz;
	gdouble battery;
	gdouble water;
	gboolean gen;
	gboolean climate;

	(void)data;
	id = summon(w, "travel_trailer");
	g = grid_of(w, id);
	lrg_voxel_grid_get_size(g, &sx, NULL, &sz);
	g_assert_cmpuint(sx, ==, 5);
	g_assert_cmpuint(sz, ==, 10);
	g_assert_cmpuint(lrg_voxel_grid_get_voxel(g, 1, 2, 2, NULL), ==, lrg_voxel_block_registry_lookup(w->reg, "camper_bed"));
	systems(w, id, &battery, &water, &gen, &climate);
	g_assert_cmpfloat(battery, ==, 1500.0);   /* half of 3000 Wh */
	g_assert_cmpfloat(water, ==, 30000.0);    /* a quarter of 120 L */
	g_assert_false(gen);
	g_assert_false(climate);
}

/* the way in from flat ground (0.97): the floor is two blocks up, higher than
 * anyone jumps, so the door takes one up; sneaking only opens or shuts it */
static void
test_way_in(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint16 shut = lrg_voxel_block_registry_lookup(w->reg, "camper_door");
	guint16 open = lrg_voxel_block_registry_lookup(w->reg, "camper_door_open");
	guint id;
	guint before;

	(void)data;
	id = summon(w, "travel_trailer");
	/* on the ground at its right side, before the door (4, 2, 5) */
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0] + 3.2, w->base[1], w->base[2] + 0.5);
	bot_pump(b, 300);
	/* from behind a wall (a garage's) its door is in reach and out of sight: no way in */
	commandf(w, "/fill %d %d %d %d %d %d stone", (gint)floor(w->base[0]) + 4, (gint)floor(w->base[1]), (gint)floor(w->base[2]) - 4,
	         (gint)floor(w->base[0]) + 4, (gint)floor(w->base[1]) + 6, (gint)floor(w->base[2]) + 5);
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0] + 5.8, w->base[1], w->base[2] + 0.5);
	bot_pump(b, 300);
	before = b->teleports;
	use(w, id, 4, 2, 5, FALSE);
	bot_pump(b, 300);
	g_assert_cmpuint(b->teleports, ==, before);
	commandf(w, "/fill %d %d %d %d %d %d air", (gint)floor(w->base[0]) + 4, (gint)floor(w->base[1]), (gint)floor(w->base[2]) - 4,
	         (gint)floor(w->base[0]) + 4, (gint)floor(w->base[1]) + 6, (gint)floor(w->base[2]) + 5);
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0] + 3.2, w->base[1], w->base[2] + 0.5);
	bot_pump(b, 300);
	before = b->teleports;
	/* sneaking: open, shut, and still outside */
	use(w, id, 4, 2, 5, TRUE);
	BOT_WAIT(b, cell_at(w, id, 4, 2, 5) == open);
	use(w, id, 4, 3, 5, TRUE);
	BOT_WAIT(b, cell_at(w, id, 4, 2, 5) == shut);
	g_assert_cmpuint(b->teleports, ==, before);
	/* used: open, and one stands in the aisle behind it, on the floor */
	use(w, id, 4, 3, 5, FALSE);
	BOT_WAIT(b, b->teleports == before + 1);
	g_assert_cmpuint(cell_at(w, id, 4, 2, 5), ==, open);
	g_assert_cmpfloat(fabs(b->teleported[0] - (w->base[0] + 1.0)), <, 0.05);
	g_assert_cmpfloat(fabs(b->teleported[1] - (w->base[1] + 2.0)), <, 0.05);
	/* from within the same door shuts */
	use(w, id, 4, 2, 5, FALSE);
	BOT_WAIT(b, cell_at(w, id, 4, 2, 5) == shut);
	g_assert_cmpuint(b->teleports, ==, before + 1);
}

/* up from the driver's seat (0.97): into the aisle, not under the floor */
static void
test_stand_up(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	guint mounts;
	guint teleports;

	(void)data;
	id = summon(w, "motorhome");
	/* the seats look out of the windscreen */
	{
		g_autoptr(LrgVoxelGrid) g = grid_of(w, id);
		guint16 state = 99;

		lrg_voxel_grid_get_voxel(g, 1, 2, 2, &state);
		g_assert_cmpuint(state, ==, 0);
		state = 99;
		lrg_voxel_grid_get_voxel(g, 4, 2, 2, &state);
		g_assert_cmpuint(state, ==, 0);
	}
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0] - 0.5, w->base[1] + 2.0, w->base[2] - 2.5);
	bot_pump(b, 300);
	mounts = b->mounts;
	use(w, id, 1, 2, 2, FALSE);
	BOT_WAIT(b, b->mounts > mounts);
	teleports = b->teleports;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0));
	BOT_WAIT(b, b->teleports > teleports);
	g_assert_cmpfloat(fabs(b->teleported[1] - (w->base[1] + 2.0)), <, 0.05);
	/* the cell beside it: (2, 2, 2), the pivot (3, 0, 6) at the base */
	g_assert_cmpfloat(fabs(b->teleported[0] - (w->base[0] - 0.5)), <, 0.05);
	g_assert_cmpfloat(fabs(b->teleported[2] - (w->base[2] - 3.5)), <, 0.05);
}

/* the stove, the sink, the panel, the generator, the heater/AC */
static void
test_fittings(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	gdouble battery;
	gdouble battery2;
	gdouble water;
	gboolean gen;
	gboolean climate;

	(void)data;
	id = summon(w, "travel_trailer");
	aboard(w);
	/* the stove (1, 2, 5) cooks what is held */
	commandf(w, "/give Hero raw_beef 2");
	BOT_WAIT(b, bot_count(b, ITEM("raw_beef")) == 2);
	select_item(w, ITEM("raw_beef"));
	use(w, id, 1, 2, 5, FALSE);
	BOT_WAIT(b, bot_count(b, ITEM("cooked_beef")) == 1);
	bot_pump(b, 500);
	/* exactly one: nothing else dropped at its feet */
	g_assert_cmpuint(bot_count(b, ITEM("cooked_beef")), ==, 1);
	g_assert_cmpuint(bot_count(b, ITEM("raw_beef")), ==, 1);
	/* the sink (1, 2, 6) fills a bottle from the tank */
	commandf(w, "/give Hero empty_bottle 1");
	BOT_WAIT(b, bot_count(b, ITEM("empty_bottle")) == 1);
	select_item(w, ITEM("empty_bottle"));
	use(w, id, 1, 2, 6, FALSE);
	BOT_WAIT(b, bot_count(b, ITEM("water_bottle")) == 1);
	/* the panel (3, 2, 7) says how it stands */
	use(w, id, 3, 2, 7, FALSE);
	BOT_WAIT(b, bot_chat_contains(b, "Travel trailer: battery 49%"));   /* the stove took 25 Wh */
	/* a wall is the vehicle itself: a canister at it (summoned full) is refused */
	commandf(w, "/give Hero gasoline_canister 1");
	BOT_WAIT(b, bot_count(b, ITEM("gasoline_canister")) == 1);
	select_item(w, ITEM("gasoline_canister"));
	use(w, id, 0, 2, 4, FALSE);
	BOT_WAIT(b, bot_chat_contains(b, "The tank is full."));
	g_assert_cmpuint(bot_count(b, ITEM("gasoline_canister")), ==, 1);
	/* the generator (3, 2, 8) starts on the camper's fuel and charges the battery */
	use(w, id, 3, 2, 8, FALSE);
	BOT_WAIT(b, bot_chat_contains(b, "The generator starts."));
	systems(w, id, &battery, &water, &gen, &climate);
	WAIT_LONG(b, (systems(w, id, &battery2, &water, &gen, &climate), battery2 > battery + 5.0), 45);
	g_assert_true(gen);
	/* the heater/AC (3, 3, 7) */
	use(w, id, 3, 3, 7, FALSE);
	BOT_WAIT(b, bot_chat_contains(b, "The heater/AC hums"));
	WAIT_LONG(b, (systems(w, id, &battery2, &water, &gen, &climate), climate), 10);
}

/* the shell stays; fittings come out and go back, the owner's only */
static void
test_building(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	Bot *o;
	guint id;
	guint16 stove = lrg_voxel_block_registry_lookup(w->reg, "camper_stove");

	(void)data;
	id = summon(w, "travel_trailer");
	aboard(w);
	/* a wall: refused */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RV_DIG, "(uiii)", id, 0, 2, 4));
	BOT_WAIT(b, bot_chat_contains(b, "That is part of the camper."));
	/* the stove comes out into the pocket */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RV_DIG, "(uiii)", id, 1, 2, 5));
	WAIT_LONG(b, cell_at(w, id, 1, 2, 5) == LRG_VOXEL_AIR, 10);
	BOT_WAIT(b, bot_count(b, ITEM("camper_stove")) == 1);
	/* and goes back */
	select_item(w, ITEM("camper_stove"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RV_PLACE, "(uiiiq)", id, 1, 2, 5, stove));
	WAIT_LONG(b, cell_at(w, id, 1, 2, 5) == stove, 10);
	g_assert_cmpuint(bot_count(b, ITEM("camper_stove")), ==, 0);
	/* out of reach: nothing happens */
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0] + 20.0, w->base[1], w->base[2]);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RV_DIG, "(uiii)", id, 1, 2, 5));
	bot_pump(b, 500);
	g_assert_cmpuint(cell_at(w, id, 1, 2, 5), ==, stove);
	/* someone else: refused */
	o = bot_join(w->server, "Other");
	BOT_WAIT(o, o->id != 0);
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/gamemode creative"));
	bot_pump(o, 300);
	/* it walks in (moves are taken up to 12 blocks a packet) */
	{
		gdouble from[3] = { o->spawn[0], o->spawn[1], o->spawn[2] };
		gdouble to[3] = { w->base[0], w->base[1] + 2.0, w->base[2] + 1.5 };
		guint k;

		for (k = 1; k <= 4; k++)
		{
			bot_send(o, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", from[0] + (to[0] - from[0]) * k / 4.0,
			                                    from[1] + (to[1] - from[1]) * k / 4.0, from[2] + (to[2] - from[2]) * k / 4.0,
			                                    0.0, 0.0, TRUE));
			bot_pump(o, 100);
		}
	}
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_RV_DIG, "(uiii)", id, 1, 2, 5));
	BOT_WAIT(o, bot_chat_contains(o, "This camper is Hero's."));
	bot_pump(b, 300);
	g_assert_cmpuint(cell_at(w, id, 1, 2, 5), ==, stove);
	bot_free(o);
}

/* a camper's bed: the spawn point goes where the camper goes */
static void
test_bed_travels(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	gdouble *p;
	gdouble moved[3];

	(void)data;
	id = summon(w, "motorhome");
	/* the motorhome's aisle: grid (2.5, 2, 7.5), its pivot (3, 0, 6) */
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0] - 0.5, w->base[1] + 2.0, w->base[2] + 1.5);
	bot_pump(b, 300);
	use(w, id, 2, 2, 9, FALSE);
	BOT_WAIT(b, bot_chat_contains(b, "travels with the camper"));
	/* off it goes on its own, and stops */
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0] + 6.0, w->base[1], w->base[2]);
	commandf(w, "/autodrive motorhome 1");
	BOT_WAIT(b, bot_chat_contains(b, "The motorhome drives itself."));
	WAIT_LONG(b, (p = g_hash_table_lookup(b->entity_pos, GUINT_TO_POINTER(id))) != NULL && p[2] < w->base[2] - 12.0, 30);
	commandf(w, "/autodrive motorhome off");
	bot_pump(b, 1500);
	p = g_hash_table_lookup(b->entity_pos, GUINT_TO_POINTER(id));
	memcpy(moved, p, sizeof(moved));
	/* dead: back on its bed, where it is now */
	commandf(w, "/kill");
	BOT_WAIT(b, b->dead);
	b->teleports = 0;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	BOT_WAIT(b, !b->dead && b->teleports > 0);
	g_assert_cmpfloat(fabs(b->teleported[2] - (moved[2] + 3.5)), <, 3.0);
	g_assert_cmpfloat(fabs(b->teleported[0] - moved[0]), <, 3.0);
}

/* what was fitted in it, and its systems, outlive a restart */
static void
test_saved(
	World         *w,
	gconstpointer  data
){
	guint id;
	gdouble battery;
	gdouble water;
	gboolean gen;
	gboolean climate;

	(void)data;
	id = summon(w, "travel_trailer");
	aboard(w);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_RV_DIG, "(uiii)", id, 1, 2, 5));
	WAIT_LONG(w->bot, cell_at(w, id, 1, 2, 5) == LRG_VOXEL_AIR, 10);
	use(w, id, 3, 3, 7, FALSE);   /* the heater/AC on */
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "The heater/AC hums"));
	commandf(w, "/save");
	stop(w);
	start(w);
	BOT_WAIT(w->bot, (id = camper_id(w->bot)) != 0);
	g_assert_cmpuint(cell_at(w, id, 1, 2, 5), ==, LRG_VOXEL_AIR);
	g_assert_cmpuint(cell_at(w, id, 1, 2, 6), ==, lrg_voxel_block_registry_lookup(w->reg, "camper_sink"));
	systems(w, id, &battery, &water, &gen, &climate);
	g_assert_true(climate);
	g_assert_cmpfloat(water, ==, 30000.0);
}

/* an engine burns fuel while its driver sits in it, standing still */
static void
test_idle(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gdouble fuel = 0.0;
	gdouble later = 0.0;

	(void)data;
	commandf(w, "/summon truck %.1f %.1f %.1f 0", w->base[0], w->base[1], w->base[2]);
	BOT_WAIT(b, bot_count_kind(b, "vehicle") >= 1);
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0] + 2.0, w->base[1], w->base[2]);
	commandf(w, "/ride truck 0");
	BOT_WAIT(b, b->vfuel > 0.0);
	fuel = b->vfuel;
	/* 0.4 mB a second: two seconds leave the tank lighter */
	WAIT_LONG(b, (later = b->vfuel) < fuel - 0.5, 20);
	g_assert_cmpfloat(later, <, fuel);
}

/* a siphon hose fills a jerry can from a wreck; the can pours into a tank */
static void
test_siphon(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = (gint)floor(w->base[0]);
	gint y = (gint)w->base[1];
	gint z = (gint)floor(w->base[2]) - 2;
	guint32 got = 0;

	(void)data;
	/* a row of wreck bodies, one of them with something in its tank */
	commandf(w, "/fill %d %d %d %d %d %d car_body_red", x - 6, y, z, x + 6, y, z);
	commandf(w, "/give Hero jerry_can 1");
	commandf(w, "/give Hero siphon_hose 1");
	BOT_WAIT(b, bot_count(b, ITEM("siphon_hose")) == 1);
	select_item(w, ITEM("siphon_hose"));
	{
		gint k;

		for (k = -6; k <= 6 && got == 0; k++)
		{
			guint j;

			/* stand south of it, look north and down at it */
			commandf(w, "/tp %d.5 %d %d.5", x + k, y, z + 2);
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + k + 0.5, (gdouble)y, z + 2.5, 0.0, -35.0, TRUE));
			bot_pump(b, 150);
			bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
			bot_pump(b, 250);
			for (j = 0; j < 36; j++)
				if (b->inv[j].item == ITEM("jerry_can"))
					got = b->inv[j].data & 0xffffffu;
		}
	}
	g_assert_cmpuint(got, >, 0);
	g_assert_true(bot_chat_contains(b, "You siphon"));
	/* the same wreck again: dry */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
	BOT_WAIT(b, bot_chat_contains(b, "dry"));
}


/* a locked camper is its owner's and the trusted's: the door, the beds, the
 * cabinets, its walls (no towing it off); /camper says how it stands */
static void
test_locks(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	Bot *o;
	guint id;

	(void)data;
	id = summon(w, "travel_trailer");
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0] + 3.0, w->base[1], w->base[2]);
	commandf(w, "/camper lock");
	BOT_WAIT(b, bot_chat_contains(b, "is locked: only you and those you trust get in"));
	commandf(w, "/camper");
	BOT_WAIT(b, bot_chat_contains(b, "Travel trailer: Hero's, locked"));
	o = bot_join(w->server, "Other");
	BOT_WAIT(o, o->id != 0);
	/* Other walks up to its door (moves are taken up to 12 blocks a packet) */
	{
		gdouble to[3] = { w->base[0] + 3.0, w->base[1], w->base[2] + 0.5 };
		guint k;

		for (k = 1; k <= 4; k++)
		{
			bot_send(o, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", o->spawn[0] + (to[0] - o->spawn[0]) * k / 4.0,
			                                    o->spawn[1] + (to[1] - o->spawn[1]) * k / 4.0,
			                                    o->spawn[2] + (to[2] - o->spawn[2]) * k / 4.0, 0.0, 0.0, TRUE));
			bot_pump(o, 100);
		}
	}
	/* the door (4, 2, 5), and its wall */
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_RV_USE, "(uiiib)", id, 4, 2, 5, FALSE));
	BOT_WAIT(o, bot_chat_contains(o, "Hero's camper is locked."));
	g_ptr_array_set_size(o->chat, 0);
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_RV_USE, "(uiiib)", id, 4, 2, 4, TRUE));
	BOT_WAIT(o, bot_chat_contains(o, "Hero's camper is locked."));
	/* and by name, not through its walls */
	g_ptr_array_set_size(o->chat, 0);
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, TRUE));
	BOT_WAIT(o, bot_chat_contains(o, "That camper is locked."));
	g_assert_null(o->container_kind);
	/* trusted: the door opens for Other */
	commandf(w, "/camper trust Other");
	BOT_WAIT(b, bot_chat_contains(b, "Other may use your camper as you do."));
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_RV_USE, "(uiiib)", id, 4, 2, 5, FALSE));
	bot_pump(b, 400);
	WAIT_LONG(b, cell_at(w, id, 4, 2, 5) == lrg_voxel_block_registry_lookup(w->reg, "camper_door_open"), 10);
	/* Other may not lock or trust: that is the owner's */
	bot_send(o, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/camper unlock"));
	BOT_WAIT(o, bot_chat_contains(o, "camper: it is Hero's"));
	bot_free(o);
	/* saved: still locked, still trusting Other */
	commandf(w, "/save");
	stop(w);
	start(w);
	BOT_WAIT(w->bot, camper_id(w->bot) != 0);
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0] + 3.0, w->base[1], w->base[2]);
	commandf(w, "/camper");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "locked; trusted: Other"));
}

/* how many of @item the open container holds */
static guint
cargo_count(
	Bot     *b,
	guint16  item
){
	guint n = 0;
	guint i;

	for (i = 0; i < 27; i++)
		if (b->container[i].item == item)
			n += b->container[i].count;
	return n;
}

/* the grid inventory: a camper's cargo opens beside the grids and takes a
 * stack with a shift-click */
static void
test_grid_cargo(
	World         *w,
	gconstpointer  data
){
	Bot *b;
	guint id;
	gint slot = -1;
	guint i;
	guint16 bread = ITEM("bread");

	(void)data;
	stop(w);
	craft_config_set_string(w->config, "server.gameplay.inventory", "grid", NULL);
	start(w);
	b = w->bot;
	id = summon(w, "travel_trailer");
	aboard(w);
	commandf(w, "/give Hero bread 5");
	BOT_WAIT(b, bot_count(b, bread) == 5);
	/* a cabinet (1, 3, 5) */
	use(w, id, 1, 3, 5, FALSE);
	BOT_WAIT(b, b->container_kind != NULL);
	for (i = 0; i < G_N_ELEMENTS(b->inv); i++)
		if (b->inv[i].item == bread)
			slot = (gint)i;
	g_assert_cmpint(slot, >=, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_GRID_TAKE, "(uu)", (guint)slot, (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, bot_count(b, bread) == 0);
	WAIT_LONG(b, cargo_count(b, bread) == 5, 5);
}


/* the airship on a server: its driver climbs at its lift (moves taken),
 * not faster (refused), and it hovers when they get up */
static void
test_airship_flight(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint id;
	guint mounts;
	gdouble *p;
	gdouble x;
	gdouble y;
	gdouble z;
	guint k;

	(void)data;
	commandf(w, "/gamemode creative");
	commandf(w, "/summon airship %.1f %.1f %.1f 0", w->base[0], w->base[1], w->base[2]);
	BOT_WAIT(b, (id = camper_id(b)) != 0);
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0] + 3.0, w->base[1], w->base[2]);
	commandf(w, "/ride airship 0");
	BOT_WAIT(b, b->mount_id == id);
	x = w->base[0];
	y = w->base[1];
	z = w->base[2];
	/* up a block every 0.25 s (4 a second, under its lift of 5): taken */
	for (k = 0; k < 12; k++)
	{
		bot_pump(b, 250);
		y += 1.0;
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", id, x, y, z, 0.0, 0.0));
	}
	bot_pump(b, 500);
	WAIT_LONG(b, (p = g_hash_table_lookup(b->entity_pos, GUINT_TO_POINTER(id))) != NULL && p[1] > w->base[1] + 10.0, 10);
	/* ten blocks at once: refused (the server puts it back) */
	mounts = b->mounts;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", id, x, y + 10.0, z, 0.0, 0.0));
	BOT_WAIT(b, b->mounts > mounts);
	/* the driver gets up: it hovers where it is */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0));
	BOT_WAIT(b, b->mount_id == 0);
	bot_pump(b, 2000);
	p = g_hash_table_lookup(b->entity_pos, GUINT_TO_POINTER(id));
	g_assert_cmpfloat(p[1], >, w->base[1] + 10.0);
}

/* the driver who left the game sits at the wheel again (0.97) */
static void
test_seat_kept(
	World         *w,
	gconstpointer  data
){
	guint id;
	guint mounts;

	(void)data;
	id = summon(w, "motorhome");
	commandf(w, "/tp %.2f %.2f %.2f", w->base[0] - 0.5, w->base[1] + 2.0, w->base[2] - 2.5);
	bot_pump(w->bot, 300);
	mounts = w->bot->mounts;
	use(w, id, 1, 2, 2, FALSE);
	BOT_WAIT(w->bot, w->bot->mounts > mounts);
	stop(w);
	start(w);
	BOT_WAIT(w->bot, w->bot->mounts > 0);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/campers/layouts", test_layouts);
	g_test_add_func("/campers/bad-layout", test_bad_layout);
	g_test_add("/campers/interior", World, NULL, setup, test_interior, teardown);
	g_test_add("/campers/way-in", World, NULL, setup, test_way_in, teardown);
	g_test_add("/campers/stand-up", World, NULL, setup, test_stand_up, teardown);
	g_test_add("/campers/fittings", World, NULL, setup, test_fittings, teardown);
	g_test_add("/campers/building", World, NULL, setup, test_building, teardown);
	g_test_add("/campers/bed-travels", World, NULL, setup, test_bed_travels, teardown);
	g_test_add("/campers/saved", World, NULL, setup, test_saved, teardown);
	g_test_add("/campers/seat-kept", World, NULL, setup, test_seat_kept, teardown);
	g_test_add("/campers/idle", World, NULL, setup, test_idle, teardown);
	g_test_add("/campers/siphon", World, NULL, setup, test_siphon, teardown);
	g_test_add("/campers/locks", World, NULL, setup, test_locks, teardown);
	g_test_add("/campers/grid-cargo", World, NULL, setup, test_grid_cargo, teardown);
	g_test_add("/campers/airship-flight", World, NULL, setup, test_airship_flight, teardown);
	return g_test_run();
}
