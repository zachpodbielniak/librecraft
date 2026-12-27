/* test-mars.c - living on Mars (0.80): the lost bases and landers (pure:
 * the same whichever chunk is made first, whole for every seed), fossils in
 * the lava tubes, the cold nights, fuel and air out of ice and the
 * atmosphere, crops that need air, the rover's cabin, the sentinels and the
 * core that calls them, the recorders, and the first base's record
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-test-bot.h"
#include "server/craft-server-private.h"

#include <math.h>
#include <string.h>

/* ── what people left (no server) ──────────────────────────────────── */

typedef struct
{
	LrgVoxelBlockRegistry *reg;
	CraftWorldGenerator   *gen;
} Land;

static void
land_open(
	Land    *l,
	guint32  seed
){
	g_autoptr(GError) error = NULL;

	l->reg = craft_blocks_load(NULL, &error);
	g_assert_no_error(error);
	l->gen = craft_world_generator_new(l->reg, "flat", seed, -64, 319, &error);
	g_assert_no_error(error);
}

static void
land_close(
	Land *l
){
	g_object_unref(l->gen);
	g_object_unref(l->reg);
}

static LrgVoxelChunk *
chunk_at(
	Land *l,
	gint  x,
	gint  y,
	gint  z
){
	LrgVoxelChunk *c = lrg_voxel_chunk_new();

	LRG_VOXEL_GENERATOR_GET_CLASS(l->gen)->generate_chunk(LRG_VOXEL_GENERATOR(l->gen), x >> 5, y >> 5, z >> 5, c);
	return c;
}

/* the block (and state) at a place of a freshly made chunk */
static guint16
made(
	Land    *l,
	gint     x,
	gint     y,
	gint     z,
	guint16 *state
){
	g_autoptr(LrgVoxelChunk) c = chunk_at(l, x, y, z);

	if (state != NULL)
		*state = lrg_voxel_chunk_get_state(c, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31));
	return lrg_voxel_chunk_get(c, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31));
}

/* counts @id in the box about a site; bit n of @bytes: seen with low byte n */
static guint
count_about(
	Land                *l,
	const CraftMarsSite *site,
	guint16              id,
	guint32             *bytes
){
	guint n = 0;
	gint cx;
	gint cy;
	gint cz;

	for (cx = (site->x - 14) >> 5; cx <= (site->x + 14) >> 5; cx++)
		for (cy = (site->y - 2) >> 5; cy <= (site->y + 8) >> 5; cy++)
			for (cz = (site->z - 14) >> 5; cz <= (site->z + 14) >> 5; cz++)
			{
				g_autoptr(LrgVoxelChunk) c = chunk_at(l, cx * 32, cy * 32, cz * 32);
				guint i;

				for (i = 0; i < 32 * 32 * 32; i++)
					if (lrg_voxel_chunk_get(c, i % 32, (i / 32) % 32, i / 1024) == id)
					{
						n++;
						if (bytes != NULL)
							*bytes |= 1u << (lrg_voxel_chunk_get_state(c, i % 32, (i / 32) % 32, i / 1024) & 0x1f);
					}
			}
	return n;
}

/* every seed's nearest base and lander stand near where ships come down,
 * whole: the core in its socket, six pages, lockers with Mars's loot */
static void
test_sites(void)
{
	guint32 seed;

	for (seed = 1; seed <= 24; seed++)
	{
		Land l;
		CraftMarsSite base;
		CraftMarsSite lander;
		gint core[3];
		guint32 pages = 0;
		guint32 tables = 0;

		land_open(&l, seed);
		g_assert_true(craft_world_generator_mars_site_at(l.gen, CRAFT_MARS_SITE_BASE, 0, CRAFT_MARS_ORIGIN_Z, &base));
		g_assert_true(craft_world_generator_mars_site_at(l.gen, CRAFT_MARS_SITE_LANDER, 0, CRAFT_MARS_ORIGIN_Z, &lander));
		g_assert_cmpfloat(hypot(base.x, base.z - CRAFT_MARS_ORIGIN_Z), <, 470.0);
		g_assert_cmpfloat(hypot(lander.x, lander.z - CRAFT_MARS_ORIGIN_Z), <, 170.0);
		g_test_message("seed %u: base %d %d %d, lander %d %d %d", seed, base.x, base.y, base.z, lander.x, lander.y, lander.z);
		craft_mars_site_core(&base, core);
		g_assert_cmpuint(made(&l, core[0], core[1], core[2], NULL), ==, lrg_voxel_block_registry_lookup(l.reg, "security_core"));
		g_assert_cmpuint(count_about(&l, &base, lrg_voxel_block_registry_lookup(l.reg, "security_core"), NULL), ==, 1);
		g_assert_cmpuint(count_about(&l, &base, lrg_voxel_block_registry_lookup(l.reg, "base_log"), &pages), ==, CRAFT_MARS_BASE_LOGS);
		g_assert_cmphex(pages, ==, 0x7eu);
		g_assert_cmpuint(count_about(&l, &base, lrg_voxel_block_registry_lookup(l.reg, "supply_locker"), &tables), ==, 6);
		g_assert_cmphex(tables, ==, 1u << CRAFT_MARS_LOOT_BASE);
		/* one can walk in: the door, the corridor */
		g_assert_cmpuint(made(&l, base.x - 7, base.y, base.z + 5, NULL), ==, LRG_VOXEL_AIR);
		g_assert_cmpuint(made(&l, base.x, base.y, base.z, NULL), ==, LRG_VOXEL_AIR);
		g_assert_cmpuint(made(&l, base.x, base.y - 1, base.z, NULL), !=, LRG_VOXEL_AIR);
		pages = tables = 0;
		g_assert_cmpuint(count_about(&l, &lander, lrg_voxel_block_registry_lookup(l.reg, "base_log"), &pages), ==, 1);
		g_assert_cmphex(pages, ==, 1u << CRAFT_MARS_LANDER_LOG);
		g_assert_cmpuint(count_about(&l, &lander, lrg_voxel_block_registry_lookup(l.reg, "supply_locker"), &tables), ==, 1);
		g_assert_cmphex(tables, ==, 1u << CRAFT_MARS_LOOT_LANDER);
		land_close(&l);
	}
}

/* sites all over, on both sides of (0, 0): each found again from anywhere in
 * its cell, and its core where it says, whichever chunk that is in */
static void
test_sites_far(void)
{
	Land l;
	guint16 id;
	gint i;

	land_open(&l, 7);
	id = lrg_voxel_block_registry_lookup(l.reg, "security_core");
	for (i = -6; i < 6; i++)
	{
		CraftMarsSite one;
		CraftMarsSite two;
		gint core[3];

		g_assert_true(craft_world_generator_mars_site_at(l.gen, CRAFT_MARS_SITE_BASE, i * 1400 + 700,
		                                                 CRAFT_MARS_ORIGIN_Z - i * 1400 + 700, &one));
		g_assert_true(craft_world_generator_mars_site_at(l.gen, CRAFT_MARS_SITE_BASE, one.x, one.z, &two));
		g_assert_cmpint(one.x, ==, two.x);
		g_assert_cmpint(one.y, ==, two.y);
		g_assert_cmpint(one.z, ==, two.z);
		craft_mars_site_core(&one, core);
		g_assert_cmpuint(made(&l, core[0], core[1], core[2], NULL), ==, id);
	}
	/* never off Mars */
	{
		CraftMarsSite none;

		g_assert_false(craft_world_generator_mars_site_at(l.gen, CRAFT_MARS_SITE_BASE, 0, 0, &none));
	}
	land_close(&l);
}

/* fossils lie in the walls of lava tubes: beside a hollow, in rock */
static void
test_fossils(void)
{
	Land l;
	guint16 fossil;
	guint n = 0;
	gint cx;
	gint cz;

	land_open(&l, 7);
	fossil = lrg_voxel_block_registry_lookup(l.reg, "mars_fossil");
	for (cx = 0; cx < 20; cx++)
		for (cz = 0; cz < 20; cz++)
		{
			g_autoptr(LrgVoxelChunk) c = chunk_at(&l, cx * 32, 32, CRAFT_MARS_ORIGIN_Z + cz * 32);
			guint x;
			guint y;
			guint z;

			for (z = 1; z < 31; z++)
				for (y = 0; y < 32; y++)
					for (x = 1; x < 31; x++)
						if (lrg_voxel_chunk_get(c, x, y, z) == fossil &&
						    (lrg_voxel_chunk_get(c, x + 1, y, z) == 0 || lrg_voxel_chunk_get(c, x - 1, y, z) == 0 ||
						     lrg_voxel_chunk_get(c, x, y, z + 1) == 0 || lrg_voxel_chunk_get(c, x, y, z - 1) == 0))
							n++;
		}
	g_test_message("%u fossils beside a hollow in 400 chunks", n);
	g_assert_cmpuint(n, >, 4);
	land_close(&l);
}

/* the guide's word for it (0.97): with a prospector there is ice in reach
 * nearly wherever one stands on the plains.  A blind tunnel, which it used to
 * advise, missed it four times in ten over 128 blocks */
static void
test_ice(void)
{
	guint found = 0;
	guint k;
	Land l;
	guint16 ice;

	land_open(&l, 7);
	ice = lrg_voxel_block_registry_lookup(l.reg, "mars_deep_ice");
	{
		g_autoptr(CraftMars) mars = craft_mars_new(l.reg, 7);

		for (k = 0; k < 24; k++)
		{
			gint x0 = (gint)(k % 6) * 160 - 400;
			gint z0 = (gint)(k / 6) * 200 - 300;
			CraftMarsLand land;
			gint y = craft_mars_surface_height(mars, x0, z0, &land);
			gboolean hit = FALSE;
			gint cx;
			gint cy;
			gint cz;

			for (cz = -1; cz <= 1 && !hit; cz++)
				for (cx = -1; cx <= 1 && !hit; cx++)
					for (cy = -1; cy <= 0 && !hit; cy++)
					{
						g_autoptr(LrgVoxelChunk) c = chunk_at(&l, x0 + cx * 32, y + cy * 32, CRAFT_MARS_ORIGIN_Z + z0 + cz * 32);
						guint i;

						for (i = 0; i < 16 * 16 * 16 && !hit; i++)
							hit = lrg_voxel_chunk_get(c, (i & 15) * 2, ((i >> 4) & 15) * 2, (i >> 8) * 2) == ice;
					}
			found += hit ? 1 : 0;
		}
	}
	g_test_message("ice near %u of 24 places", found);
	g_assert_cmpuint(found, >=, 22);
	land_close(&l);
}

/* every kind of land is to be found within a few thousand blocks */
static void
test_lands(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, &error);
	g_autoptr(CraftMars) mars = craft_mars_new(reg, 7);
	guint seen = 0;
	gint r;
	gint i;

	g_assert_no_error(error);
	for (r = 0; r < 7000 && seen != 0x3f; r += 24)
		for (i = 0; i < 64; i++)
		{
			gint x = (gint)(cos(i * G_PI / 32.0) * r);
			gint z = (gint)(sin(i * G_PI / 32.0) * r);
			CraftMarsLand land;
			gint y = craft_mars_surface_height(mars, x, z, &land);

			if (!(seen & (1u << land)))
				g_test_message("%s at %d %d %d", craft_mars_land_to_string(land), x, y, z);
			seen |= 1u << land;
		}
	g_assert_cmphex(seen, ==, 0x3f);
}

/* what only Mars's metal makes: a battery that is one to the power network,
 * four times a lithium one */
static void
test_battery(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftPowerTable) table = craft_power_table_load(NULL, &error);
	const CraftPowerSpec *solid;
	const CraftPowerSpec *lithium;

	g_assert_no_error(error);
	solid = craft_power_table_get_spec(table, "solid_state_battery");
	lithium = craft_power_table_get_spec(table, "lithium_battery");
	g_assert_nonnull(solid);
	g_assert_nonnull(lithium);
	g_assert_cmpint(solid->kind, ==, lithium->kind);
	g_assert_cmpfloat(solid->capacity, ==, lithium->capacity * 4.0);
}

/* ── living there (a server) ───────────────────────────────────────── */

typedef struct
{
	gchar                 *dir;
	CraftConfig           *config;
	CraftServer           *server;
	CraftItemRegistry     *items;
	LrgVoxelBlockRegistry *blocks;
	Bot                   *bot;
} World;

#define ITEM(name) craft_item_registry_lookup(w->items, (name))
#define MARS       (CRAFT_MARS_ORIGIN_Z)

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
	if (w->bot != NULL)
		bot_free(w->bot);
	w->bot = NULL;
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
}

/* @data: "monsters": with the sentinels */
static void
setup(
	World         *w,
	gconstpointer  data
){
	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", "flat", NULL);
	craft_config_set_string(w->config, "server.world.seed", "7", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.gameplay.spawn_protection", 0, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", data != NULL, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	w->blocks = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->blocks, NULL, NULL);
	start(w);
}

static void
teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	if (w->server != NULL)
		stop(w);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->blocks);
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

#define WAIT_FOR(w, seconds, cond) \
	G_STMT_START { \
		guint _n; \
		for (_n = 0; _n < (guint)((seconds) * 40) && !(cond); _n++) \
			bot_pump((w)->bot, 25); \
		g_assert_true(cond); \
	} G_STMT_END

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

static void
go(
	World *w,
	gint   x,
	gint   y,
	gint   z
){
	command(w, "/tp %.1f %d %.1f", x + 0.5, y, z + 0.5);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x + 0.5, (gdouble)y, z + 0.5, 0.0, 0.0, TRUE));
	WAIT_FOR(w, 20, bot_block(w->bot, x, y - 1, z) >= 0);
}

/* a level floor of 24 x 24 on Mars with nothing over it; its Y to stand at */
static gint
pad(
	World *w
){
	gint y = 130;

	go(w, 0, y, MARS);
	command(w, "/fill -12 %d %d 11 %d %d mars_rock", y - 1, MARS - 12, y - 1, MARS + 11);
	command(w, "/tp 0.5 %d %.1f", y, MARS + 0.5);
	WAIT_FOR(w, 20, bot_block(w->bot, 0, y - 1, MARS) == (gint)ITEM("mars_rock"));
	return y;
}

static void
wear(
	World       *w,
	const gchar *suit
){
	Bot *b = w->bot;

	command(w, "/give Hero %s 1", suit);
	BOT_WAIT(b, slot_with(b, ITEM(suit)) >= 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot_with(b, ITEM(suit)), (guint)CRAFT_CLICK_SHIFT));
	BOT_WAIT(b, b->armour[CRAFT_ARMOUR_CHEST].item == ITEM(suit));
	WAIT_FOR(w, 5, b->o2_suit && b->o2_left > 0);
}

/* seconds of supply used in a while of @ms */
static gint
used_in(
	World *w,
	guint  ms
){
	guint before;

	bot_pump(w->bot, 400);
	before = w->bot->o2_left;
	bot_pump(w->bot, ms);
	return (gint)before - (gint)w->bot->o2_left;
}

/* a space suit's supply runs twice as fast on a Martian night; the Mars suit
 * holds twice as much and does not mind */
static void
test_cold(
	World         *w,
	gconstpointer  data
){
	gint day;
	gint night;

	(void)data;
	pad(w);
	wear(w, "space_suit");
	command(w, "/time set 6000");
	day = used_in(w, 3000);
	command(w, "/time set 16000");
	night = used_in(w, 3000);
	g_test_message("by day %d s, by night %d s", day, night);
	g_assert_cmpint(day, >=, 2);
	g_assert_cmpfloat((gdouble)night / day, >, 1.5);
	g_assert_cmpfloat((gdouble)night / day, <, 2.6);
}

static void
test_mars_suit(
	World         *w,
	gconstpointer  data
){
	gint day;
	gint night;

	(void)data;
	pad(w);
	wear(w, "mars_suit");
	g_assert_cmpuint(w->bot->o2_left, >, 1100);
	command(w, "/time set 6000");
	day = used_in(w, 3000);
	command(w, "/time set 16000");
	night = used_in(w, 3000);
	g_assert_cmpint(day, >=, 2);
	g_assert_cmpint(ABS(night - day), <=, day / 3 + 1);
}

/* the prospector on Mars: it finds ice, and the oil map has none to promise */
static void
test_prospector(
	World         *w,
	gconstpointer  data
){
	CraftOilReservoir r;
	CraftShalePlay play;
	gint y;

	(void)data;
	y = pad(w);
	g_assert_false(craft_oil_reservoir_nearest(w->server->level->seed, 4, CRAFT_MARS_ORIGIN_Z + 4, 600, -64, &r));
	g_assert_false(craft_oil_reservoir_nearest(w->server->level->seed, CRAFT_MOON_ORIGIN_X, 0, 600, -64, &r));
	g_assert_false(craft_oil_reservoir_nearest(w->server->level->seed, CRAFT_DEEP_ORIGIN_X, 0, 600, -64, &r));
	g_assert_false(craft_shale_play_under(w->server->level->seed, 4, CRAFT_MARS_ORIGIN_Z + 4, -64, &play));
	g_assert_true(craft_oil_reservoir_nearest(w->server->level->seed, 0, 0, 600, -64, &r));
	command(w, "/fill %d %d %d %d %d %d mars_deep_ice", 10, y - 7, (gint)CRAFT_MARS_ORIGIN_Z + 4, 13, y - 5, (gint)CRAFT_MARS_ORIGIN_Z + 7);
	command(w, "/give Hero prospector 1");
	BOT_WAIT(w->bot, slot_with(w->bot, ITEM("prospector")) >= 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_with(w->bot, ITEM("prospector"))));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
	WAIT_FOR(w, 10, bot_chat_contains(w->bot, "Ice ") && bot_chat_contains(w->bot, "blocks down."));
	g_assert_false(bot_chat_contains(w->bot, "Oil "));
}

/* a combustion generator, and a machine beside it with what it works on */
static void
machine_at(
	World       *w,
	const gchar *block,
	gint         x,
	gint         y,
	gint         z,
	const gchar *a,
	const gchar *b
){
	command(w, "/fill %d %d %d %d %d %d combustion_generator", x, y, z, x, y, z);
	command(w, "/fill %d %d %d %d %d %d cable", x, y - 1, z, x + 2, y - 1, z);
	command(w, "/fill %d %d %d %d %d %d %s", x + 2, y, z, x + 2, y, z, block);
	WAIT_FOR(w, 10, bot_block(w->bot, x + 2, y, z) == (gint)ITEM(block));
	command(w, "/put %d %d %d diesel_canister 16", x, y, z);
	command(w, "/put %d %d %d %s 0", x + 2, y, z, a);
	command(w, "/put %d %d %d %s 1", x + 2, y, z, b);
}

/* how many of @item a machine holds */
static guint
holds(
	World   *w,
	gint     x,
	gint     y,
	gint     z,
	guint16  item
){
	Bot *b = w->bot;
	guint n = 0;
	guint i;

	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, y, z));
	bot_pump(b, 250);
	for (i = 0; i < G_N_ELEMENTS(b->container); i++)
		if (b->container[i].item == item)
			n += b->container[i].count;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));
	bot_pump(b, 60);
	return n;
}

/* methane out of ice and Mars's air, and nowhere but on Mars */
static void
test_fuel(
	World         *w,
	gconstpointer  data
){
	gint y;
	gint home;
	gint i;
	guint got = 0;

	(void)data;
	y = pad(w);
	command(w, "/gamemode creative");
	go(w, 0, y, MARS);
	machine_at(w, "sabatier_reactor", 2, y, MARS + 2, "mars_ice 16", "canister 8");
	for (i = 0; i < 60 && got == 0; i++)
	{
		bot_pump(w->bot, 500);
		got = holds(w, 4, y, MARS + 2, ITEM("natural_gas_canister"));
	}
	g_assert_cmpuint(got, >, 0);
	/* the same at home: there is no such air */
	home = (gint)floor(w->bot->spawn[1]);
	go(w, 0, home, 0);
	machine_at(w, "sabatier_reactor", 2, home, 2, "mars_ice 16", "canister 8");
	bot_pump(w->bot, 8000);
	g_assert_cmpuint(holds(w, 4, home, 2, ITEM("natural_gas_canister")), ==, 0);
	g_assert_cmpuint(holds(w, 4, home, 2, ITEM("mars_ice")), ==, 16);
}

/* nothing grows out in the open on Mars, or on the Moon */
static void
test_crops(
	World         *w,
	gconstpointer  data
){
	gint y;

	(void)data;
	y = pad(w);
	g_assert_false(craft_space_room_has_air(w->server, 3, y, MARS + 3));
	command(w, "/fill 3 %d %d 3 %d %d farmland", y - 1, MARS + 3, y - 1, MARS + 3);
	command(w, "/fill 3 %d %d 3 %d %d wheat", y, MARS + 3, y, MARS + 3);
	bot_pump(w->bot, 300);
	g_assert_cmpfloat(craft_farming_growth(w->server, NULL, 3, y, MARS + 3, NULL), ==, 0.0);
	g_assert_cmpfloat(craft_farming_growth(w->server, NULL, CRAFT_MOON_ORIGIN_X, 80, 0, NULL), ==, 0.0);
}

/* ── the rover ─────────────────────────────────────────────────────── */

static guint
rover_id(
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

/* air inside with the door shut, none with it open, none on the roof; the
 * sun fills its battery and a night of keeping air drains it */
static void
test_rover(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint y;
	guint id;
	gdouble before;

	(void)data;
	y = pad(w);
	command(w, "/time set 6000");
	command(w, "/summon mars_rover 0.5 %d %.1f 0", y, MARS + 0.5);
	BOT_WAIT(b, rover_id(b) != 0);
	id = rover_id(b);
	/* 1. in the aisle: grid (2.5, 2, 5.5), the pivot (2.5, 0, 4.5) at the base */
	command(w, "/tp 0.5 %d %.1f", y + 2, MARS + 1.5);
	WAIT_FOR(w, 10, b->o2_air && !b->o2_suit);
	/* 2. the door, at (4, 2, 3), opened and shut */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RV_USE, "(uiiib)", id, 4, 2, 3, FALSE));
	WAIT_FOR(w, 10, !b->o2_air);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RV_USE, "(uiiib)", id, 4, 2, 3, FALSE));
	WAIT_FOR(w, 10, b->o2_air);
	/* 3. ten minutes of noon, of a dust storm and of night (stepped here: live,
	 * its clients are told every quarter of a percent) */
	{
		const CraftVehicleSpec *spec = craft_vehicle_table_lookup(w->server->vehicle_table, "mars_rover");
		static const gchar *const when[] = { "/time set 6000", "/weather dust_storm 600", "/time set 16000" };
		gdouble gained[3];
		gdouble at[3] = { 0.5, y, MARS + 40.5 };
		guint i;

		command(w, "/weather clear 600");
		for (i = 0; i < 3; i++)
		{
			g_autoptr(CraftVehicle) v = craft_vehicle_new(spec, NULL);
			CraftCamper *c;

			command(w, "%s", when[i]);
			craft_entity_set_position(CRAFT_ENTITY(v), at[0], at[1], at[2]);
			craft_mobile_grid_attach(w->server, v, "Hero");
			c = craft_vehicle_get_camper(v);
			before = c->battery;
			craft_mobile_grid_systems(w->server, NULL, v, 600.0);
			gained[i] = c->battery - before;
			g_assert_true(craft_mobile_grid_has_air(w->server, v));
			/* flat: the air is gone */
			c->battery = 0.0;
			g_assert_false(craft_mobile_grid_has_air(w->server, v));
		}
		g_test_message("in ten minutes: noon %.0f Wh, storm %.0f Wh, night %.0f Wh", gained[0], gained[1], gained[2]);
		g_assert_cmpfloat(gained[0], >, 0.0);
		g_assert_cmpfloat(gained[1], <, 0.0);
		g_assert_cmpfloat(gained[2], <, gained[1] + 1e-9);
	}
	/* 4. outside it is Mars */
	command(w, "/tp 6.5 %d %.1f", y, MARS + 0.5);
	WAIT_FOR(w, 10, !b->o2_air);
}

/* ── the lost base ─────────────────────────────────────────────────── */

static guint
sentinels(
	Bot *b
){
	GHashTableIter iter;
	gpointer v;
	guint n = 0;

	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (g_strcmp0(v, "sentinel") == 0)
			n++;
	return n;
}

/* its guards come while the core stands; without it no more do, after a
 * restart as well.  Its lockers hold something, its recorders talk. */
static void
test_base(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	CraftMarsSite site;
	gint core[3];
	guint full = 0;
	guint i;

	(void)data;
	command(w, "/gamemode creative");
	g_assert_true(craft_world_generator_mars_site_at(w->server->generator, CRAFT_MARS_SITE_BASE, 0, MARS, &site));
	craft_mars_site_core(&site, core);
	go(w, site.x, site.y, site.z);
	/* 1. three of them, and no more */
	WAIT_FOR(w, 20, sentinels(b) >= 3);
	bot_pump(b, 6000);
	g_assert_cmpuint(sentinels(b), ==, 3);
	/* 2. a page and the core: words, no window */
	go(w, site.x - 8, site.y, site.z - 3);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", site.x - 8, site.y, site.z - 4));
	BOT_WAIT(b, bot_chat_contains(b, "Harbour"));
	/* 3. a locker */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", site.x - 6, site.y, site.z - 4));
	bot_pump(b, 500);
	for (i = 0; i < G_N_ELEMENTS(b->container); i++)
		full += b->container[i].count > 0;
	g_assert_cmpuint(full, >, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));
	/* 4. a recorder somebody set down has nothing to say */
	go(w, site.x, site.y, site.z);
	command(w, "/fill %d %d %d %d %d %d base_log", site.x, site.y, site.z + 1, site.x, site.y, site.z + 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", site.x, site.y, site.z + 1));
	BOT_WAIT(b, bot_chat_contains(b, "The recorder is blank."));
	/* 5. the core out: the ones there are the last */
	command(w, "/fill %d %d %d %d %d %d air", core[0], core[1], core[2], core[0], core[1], core[2]);
	BOT_WAIT(b, bot_block(b, core[0], core[1], core[2]) == LRG_VOXEL_AIR);
	stop(w);
	start(w);
	b = w->bot;
	go(w, site.x, site.y, site.z);
	bot_pump(b, 3000);
	i = sentinels(b);
	bot_pump(b, 8000);
	g_assert_cmpuint(sentinels(b), <=, i);
	g_assert_cmpuint(sentinels(b), <, 4);
}

/* the first to breathe in a room of their own is remembered, once */
static void
test_record(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *none = craft_progression_mars_record(w->server, NULL);
	g_autofree gchar *who = NULL;
	g_autofree gchar *again = NULL;
	guint64 when = 0;

	(void)data;
	g_assert_null(none);
	command(w, "/time set 30000");
	craft_progression_mars(w->server, "Hero");
	craft_progression_mars(w->server, "Other");
	who = craft_progression_mars_record(w->server, &when);
	g_assert_cmpstr(who, ==, "Hero");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "first base on Mars"));
	stop(w);
	start(w);
	again = craft_progression_mars_record(w->server, NULL);
	g_assert_cmpstr(again, ==, "Hero");
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/mars/sites", test_sites);
	g_test_add_func("/mars/sites-far", test_sites_far);
	g_test_add_func("/mars/fossils", test_fossils);
	g_test_add_func("/mars/ice", test_ice);
	g_test_add_func("/mars/lands", test_lands);
	g_test_add_func("/mars/battery", test_battery);
	g_test_add("/mars/cold", World, NULL, setup, test_cold, teardown);
	g_test_add("/mars/suit", World, NULL, setup, test_mars_suit, teardown);
	g_test_add("/mars/prospector", World, NULL, setup, test_prospector, teardown);
	g_test_add("/mars/fuel", World, NULL, setup, test_fuel, teardown);
	g_test_add("/mars/crops", World, NULL, setup, test_crops, teardown);
	g_test_add("/mars/rover", World, NULL, setup, test_rover, teardown);
	g_test_add("/mars/base", World, "monsters", setup, test_base, teardown);
	g_test_add("/mars/record", World, NULL, setup, test_record, teardown);
	return g_test_run();
}
