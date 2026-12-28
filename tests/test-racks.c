/* test-racks.c - racks, what slots into them, their heat and what cools them (0.83)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "librecraft.h"
#include "craft-test-bot.h"
#include "server/craft-server-private.h"
#include "server/craft-economy.h"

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
	/* (a bolt out of the blue burnt the generator of a shelf now and then) */
	craft_config_set_boolean(w->config, "server.weather.lightning", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.computers.need_power", FALSE, NULL);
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

static void
command(
	World       *w,
	const gchar *line
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 150);
}

static guint
carried(
	World   *w,
	guint16  item
){
	guint n = 0;
	guint i;

	for (i = 0; i < 36; i++)
		if (w->bot->inv[i].item == item)
			n += w->bot->inv[i].count;
	return n;
}

static void
place(
	World       *w,
	gint         dx,
	gint         y,
	const gchar *name
){
	guint i;

	/* what is placed must be in the hand */
	for (i = 0; i < 9; i++)
		if (w->bot->inv[i].item == ITEM(name) && w->bot->inv[i].count > 0)
			break;
	g_assert_cmpuint(i, <, 9);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + dx, y, w->z, BLOCK(name)));
	bot_pump(w->bot, 150);
}


static void
commandf(
	World       *w,
	const gchar *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
commandf(
	World       *w,
	const gchar *format,
	...
){
	g_autofree gchar *line = NULL;
	va_list args;

	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	command(w, line);
}

/* takes @name in hand (an operator's gift when there is none) */
static void
hold(
	World       *w,
	const gchar *name
){
	guint i;

	if (carried(w, ITEM(name)) == 0)
	{
		commandf(w, "/give Hero %s 1", name);
		BOT_WAIT(w->bot, carried(w, ITEM(name)) > 0);
	}
	for (i = 0; i < 9; i++)
		if (w->bot->inv[i].item == ITEM(name))
			break;
	g_assert_cmpuint(i, <, 9);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	w->bot->selected = i;
}

static void
rack_use(
	World    *w,
	gint      dx,
	guint     unit,
	gboolean  pull
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_RACK_USE, "(iiiyb)", w->x + dx, 65, w->z, (guchar)unit, pull));
	bot_pump(w->bot, 200);
}

static void
use(
	World *w,
	gint   dx,
	gint   y
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", w->x + dx, y, w->z));
	bot_pump(w->bot, 200);
}

/* whether the open window has a line containing @text */
static gboolean
window_says(
	World       *w,
	const gchar *text
){
	GVariantIter it;
	const gchar *key;
	GVariant *v;

	if (w->bot->container_props == NULL)
		return FALSE;
	g_variant_iter_init(&it, w->bot->container_props);
	while (g_variant_iter_loop(&it, "{&sv}", &key, &v))
		if (strstr(key, text) != NULL)
		{
			g_variant_unref(v);
			return TRUE;
		}
	return FALSE;
}

/* ── the rules, without a world ──────────────────────────────────────── */

typedef struct
{
	LrgVoxelBlockRegistry *blocks;
	CraftItemRegistry     *items;
	CraftComputeTable     *table;
} Rules;

static void
rules_setup(
	Rules         *r,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

	(void)data;
	r->blocks = craft_blocks_load(NULL, NULL);
	r->items = craft_item_registry_load(r->blocks, NULL, NULL);
	r->table = craft_compute_table_load(NULL, r->items, r->blocks, &error);
	g_assert_no_error(error);
	g_assert_nonnull(r->table);
}

static void
rules_teardown(
	Rules         *r,
	gconstpointer  data
){
	(void)data;
	g_object_unref(r->table);
	g_object_unref(r->items);
	g_object_unref(r->blocks);
}

#define RACK(name) craft_compute_table_get_rack(r->table, lrg_voxel_block_registry_lookup(r->blocks, (name)))
#define GEAR(name) craft_item_registry_lookup(r->items, (name))

static void
put(
	CraftItemStack *slots,
	guint           unit,
	guint16         item
){
	slots[unit].item = item;
	slots[unit].count = 1;
}

/* every size of rack, and servers better with every level */
static void
test_table(
	Rules         *r,
	gconstpointer  data
){
	static const gchar *const racks[] = { "rack_wall", "rack_half", "rack_full", "rack_tall", "rack_open", "rack_liquid" };
	gdouble best[2] = { 0.0, 0.0 };
	guint i;
	guint units = 0;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(racks); i++)
	{
		g_assert_nonnull(RACK(racks[i]));
		g_assert_cmpuint(RACK(racks[i])->units, >=, 8);
		/* its servers end below its roof */
		g_assert_cmpfloat(RACK(racks[i])->base + RACK(racks[i])->units * CRAFT_RACK_UNIT_HEIGHT, <, i == 3 ? 3.0 : (i == 0 || i == 1) ? 1.0 : 2.0);
	}
	g_assert_null(RACK("stone"));
	for (i = 0; i < craft_compute_table_get_n_gear(r->table); i++)
	{
		const CraftGearSpec *g = craft_compute_table_get_gear_at(r->table, i);

		units += g->units;
		if (g->kind > CRAFT_RACK_KIND_GPU)
			continue;
		g_assert_cmpfloat(g->kind == CRAFT_RACK_KIND_GPU ? g->gpu : g->cpu, >, best[g->kind]);
		best[g->kind] = (g->kind == CRAFT_RACK_KIND_GPU) ? g->gpu : g->cpu;
		/* better, and more for its electricity */
		g_assert_cmpuint(g->level, >=, 1);
	}
	/* the picture of data/textures/racks.png holds them all */
	g_assert_cmpuint(units * 16, <=, 896);
}

static void
test_fits(
	Rules         *r,
	gconstpointer  data
){
	CraftItemStack slots[CRAFT_RACK_MAX_UNITS];
	const CraftRackSpec *full = RACK("rack_full");
	const gchar *why = NULL;

	(void)data;
	memset(slots, 0, sizeof(slots));
	/* a CPU server and a GPU server share a rack */
	g_assert_true(craft_compute_rack_fits(r->table, full, slots, 0, GEAR("server_gpu_2"), NULL));
	put(slots, 0, GEAR("server_gpu_2"));
	g_assert_true(craft_compute_rack_fits(r->table, full, slots, 4, GEAR("server_cpu_2"), NULL));
	put(slots, 4, GEAR("server_cpu_2"));
	/* not into one another, from above or from below */
	g_assert_false(craft_compute_rack_fits(r->table, full, slots, 3, GEAR("server_cpu_2"), &why));
	g_assert_cmpstr(why, ==, "Something is in the way there.");
	put(slots, 10, GEAR("server_cpu_1"));
	g_assert_false(craft_compute_rack_fits(r->table, full, slots, 7, GEAR("server_gpu_1"), NULL));
	g_assert_true(craft_compute_rack_fits(r->table, full, slots, 6, GEAR("server_gpu_1"), NULL));
	/* what is in the slot itself would come out: a swap */
	g_assert_true(craft_compute_rack_fits(r->table, full, slots, 0, GEAR("server_gpu_3"), NULL));
	/* not out of the top, not what is no gear, not hot ones without pipes */
	g_assert_true(craft_compute_rack_fits(r->table, full, slots, 38, GEAR("server_gpu_2"), NULL));
	g_assert_false(craft_compute_rack_fits(r->table, full, slots, 39, GEAR("server_gpu_2"), NULL));
	g_assert_false(craft_compute_rack_fits(r->table, full, slots, 20, GEAR("stick"), NULL));
	g_assert_false(craft_compute_rack_fits(r->table, full, slots, 20, GEAR("server_gpu_4"), &why));
	g_assert_cmpstr(why, ==, "That server needs a liquid cooled rack.");
	memset(slots, 0, sizeof(slots));
	g_assert_true(craft_compute_rack_fits(r->table, RACK("rack_liquid"), slots, 0, GEAR("server_gpu_5"), NULL));

	/* pointing: the nearest place it fits */
	put(slots, 5, GEAR("server_gpu_2"));
	g_assert_cmpint(craft_compute_rack_at(r->table, full, slots, 8), ==, 5);
	g_assert_cmpint(craft_compute_rack_at(r->table, full, slots, 9), ==, -1);
	g_assert_cmpint(craft_compute_rack_find(r->table, full, slots, 8, GEAR("server_cpu_2")), ==, 9);
	g_assert_cmpint(craft_compute_rack_find(r->table, full, slots, 5, GEAR("server_cpu_2")), ==, 4);
	g_assert_cmpint(craft_compute_rack_find(r->table, full, slots, 41, GEAR("server_gpu_2")), ==, 38);
	g_assert_cmpfloat_with_epsilon(craft_compute_rack_gaps(r->table, full, slots), 38.0 / 42.0, 1e-9);
}

/* a rack filled at random never holds two things in one place */
static void
test_fill(
	Rules         *r,
	gconstpointer  data
){
	guint round;

	(void)data;
	for (round = 0; round < 200; round++)
	{
		const CraftRackSpec *rack = RACK(round % 2 != 0 ? "rack_tall" : "rack_liquid");
		CraftItemStack slots[CRAFT_RACK_MAX_UNITS];
		guint8 taken[CRAFT_RACK_MAX_UNITS] = { 0 };
		guint tries;
		guint i;
		guint k;

		memset(slots, 0, sizeof(slots));
		for (tries = 0; tries < 60; tries++)
		{
			guint16 item = craft_compute_table_get_gear_at(r->table, (guint)g_test_rand_int_range(0, (gint32)craft_compute_table_get_n_gear(r->table)))->item;
			gint at = craft_compute_rack_find(r->table, rack, slots, (guint)g_test_rand_int_range(0, (gint32)rack->units), item);

			if (at >= 0)
				put(slots, (guint)at, item);
		}
		for (i = 0; i < rack->units; i++)
			for (k = 0; slots[i].count > 0 && k < craft_compute_table_get_gear(r->table, slots[i].item)->units; k++)
			{
				g_assert_cmpuint(i + k, <, rack->units);
				g_assert_cmpuint(taken[i + k], ==, 0);
				taken[i + k] = 1;
			}
	}
}

static void
test_settings(void)
{
	guint job;

	for (job = 0; job < CRAFT_RACK_N_JOBS; job++)
	{
		CraftServerSettings a = { 0, CRAFT_RACK_JOB_ANY, 0, 0, FALSE };
		CraftServerSettings b;
		CraftRackJob back;

		a.serial = CRAFT_SERVER_MAX_SERIAL - job;
		a.job = (CraftRackJob)job;
		a.priority = job % 4;
		a.limit = 3 - job % 4;
		a.off = job % 2 != 0;
		craft_server_settings_unpack(craft_server_settings_pack(&a), &b);
		g_assert_cmpuint(a.serial, ==, b.serial);
		g_assert_cmpint(a.job, ==, b.job);
		g_assert_cmpuint(a.priority, ==, b.priority);
		g_assert_cmpuint(a.limit, ==, b.limit);
		g_assert_cmpint(a.off, ==, b.off);
		g_assert_true(craft_rack_job_from_string(craft_rack_job_to_string((CraftRackJob)job), &back));
		g_assert_cmpint(back, ==, job);
	}
	/* a new server: on, for anything, at full power */
	{
		CraftServerSettings n;

		craft_server_settings_unpack(0, &n);
		g_assert_false(n.off);
		g_assert_cmpuint(n.serial, ==, 0);
		g_assert_cmpuint(n.limit, ==, 0);
	}
}

static gdouble
after(
	const CraftRackSpec *rack,
	gdouble              t,
	gdouble              watts,
	gdouble              cooling,
	gdouble              gaps,
	guint                seconds
){
	while (seconds-- > 0)
		t = craft_compute_heat_step(rack, t, 20.0, watts, cooling, gaps, 1.0);
	return t;
}

static void
test_heat(
	Rules         *r,
	gconstpointer  data
){
	const CraftRackSpec *full = RACK("rack_full");

	(void)data;
	/* a few servers need no cooler, a full rack does within minutes */
	g_assert_cmpfloat(after(full, 20.0, 1500.0, 0.0, 0.5, 3600), <, CRAFT_COMPUTE_HOT);
	g_assert_cmpfloat(after(full, 20.0, 12000.0, 0.0, 0.0, 600), >, CRAFT_COMPUTE_TRIP);
	/* with a cooler it stays cool, and never gets colder than a cool room */
	g_assert_cmpfloat(after(full, 20.0, 12000.0, 16000.0, 0.0, 3600), <, 40.0);
	g_assert_cmpfloat(after(full, 90.0, 0.0, 20000.0, 0.0, 3600), >=, 17.9);
	/* gaps cost cold */
	g_assert_cmpfloat(after(full, 20.0, 12000.0, 11000.0, 1.0, 1800), >, after(full, 20.0, 12000.0, 11000.0, 0.0, 1800) + 5.0);
	/* left alone it comes to the air's warmth and stays there, however long a step */
	g_assert_cmpfloat_with_epsilon(craft_compute_heat_step(full, 80.0, 20.0, 0.0, 0.0, 0.0, 1e6), 20.0, 1e-6);
	g_assert_cmpfloat(craft_compute_throttle(60.0), ==, 1.0);
	g_assert_cmpfloat_with_epsilon(craft_compute_throttle(82.5), 0.625, 1e-9);
	g_assert_cmpfloat(craft_compute_throttle(500.0), ==, 0.25);
}

static void
test_aim(
	Rules         *r,
	gconstpointer  data
){
	const CraftRackSpec *full = RACK("rack_full");
	/* two blocks in front of a rack that faces north (-Z), at eye height, looking south */
	gdouble eye[3] = { 0.5, 1.62, -2.0 };
	gdouble level[3] = { 0.0, 0.0, 1.0 };
	gdouble down[3] = { 0.0, -0.7, 1.0 };
	gdouble away[3] = { 0.0, 0.0, -1.0 };
	gdouble aside[3] = { 0.8, 0.0, 0.6 };
	gdouble west[3] = { 3.0, 1.0, 0.5 };
	gdouble to_west[3] = { -1.0, 0.0, 0.0 };

	(void)data;
	g_assert_cmpint(craft_compute_rack_aim(full, 0, eye, level), ==, (gint)((1.62 - full->base) / CRAFT_RACK_UNIT_HEIGHT));
	g_assert_cmpint(craft_compute_rack_aim(full, 0, eye, down), ==, (gint)((1.62 - 1.4 - full->base) / CRAFT_RACK_UNIT_HEIGHT));
	g_assert_cmpint(craft_compute_rack_aim(full, 0, eye, away), ==, -1);
	g_assert_cmpint(craft_compute_rack_aim(full, 0, eye, aside), ==, -1);
	/* its back shows no servers */
	g_assert_cmpint(craft_compute_rack_aim(full, 2, eye, level), ==, -1);
	/* one that faces east, from the east */
	g_assert_cmpint(craft_compute_rack_aim(full, 1, west, to_west), ==, (gint)((1.0 - full->base) / CRAFT_RACK_UNIT_HEIGHT));
}

/* ── in a world ──────────────────────────────────────────────────────── */

/* three blocks high: one item, and whole whichever part is broken */
static void
test_three_high(
	World         *w,
	gconstpointer  data
){
	gint part;

	(void)data;
	command(w, "/give Hero rack_tall 1");
	for (part = 0; part < 3; part++)
	{
		g_assert_cmpuint(carried(w, ITEM("rack_tall")), ==, 1);
		place(w, 2, 65, "rack_tall");
		g_assert_cmpuint(AT(2, 65), ==, BLOCK("rack_tall"));
		g_assert_cmpuint(AT(2, 66), ==, BLOCK("rack_tall_mid"));
		g_assert_cmpuint(AT(2, 67), ==, BLOCK("rack_tall_top"));
		g_assert_cmpuint(carried(w, ITEM("rack_tall")), ==, 0);
		command(w, "/give Hero iron_pickaxe 1");
		hold(w, "iron_pickaxe");
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_DIG_START, "(iii)", w->x + 2, 65 + part, w->z));
		bot_pump(w->bot, 2500);
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", w->x + 2, 65 + part, w->z));
		bot_pump(w->bot, 300);
		g_assert_cmpuint(AT(2, 65), ==, LRG_VOXEL_AIR);
		g_assert_cmpuint(AT(2, 66), ==, LRG_VOXEL_AIR);
		g_assert_cmpuint(AT(2, 67), ==, LRG_VOXEL_AIR);
		commandf(w, "/tp %d 65 %d", w->x + 2, w->z);
		BOT_WAIT(w->bot, carried(w, ITEM("rack_tall")) > 0);
		bot_pump(w->bot, 300);
		g_assert_cmpuint(carried(w, ITEM("rack_tall")), ==, 1);
		g_assert_cmpuint(carried(w, ITEM("rack_tall_mid")) + carried(w, ITEM("rack_tall_top")), ==, 0);
		commandf(w, "/tp %d 65 %d", w->x, w->z);
	}
	/* a ceiling two above: refused, nothing spent */
	commandf(w, "/fill %d 67 %d %d 67 %d stone", w->x + 2, w->z, w->x + 2, w->z);
	place(w, 2, 65, "rack_tall");
	g_assert_cmpuint(AT(2, 65), ==, LRG_VOXEL_AIR);
	g_assert_cmpuint(carried(w, ITEM("rack_tall")), ==, 1);
	g_assert_true(bot_chat_contains(w->bot, "three blocks high"));
}

/* by hand: a mixed rack, seen by everyone near, and out again */
static void
test_by_hand(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint32 first;

	(void)data;
	command(w, "/give Hero rack_full 1");
	place(w, 2, 65, "rack_full");
	hold(w, "server_gpu_1");
	rack_use(w, 2, 0, FALSE);
	g_assert_cmpuint(carried(w, ITEM("server_gpu_1")), ==, 0);
	hold(w, "server_cpu_1");
	/* pointed into the GPU server: it goes just above it */
	rack_use(w, 2, 3, FALSE);
	BOT_WAIT(b, b->rack_item[0] == ITEM("server_gpu_1") && b->rack_item[4] == ITEM("server_cpu_1"));
	/* what is no gear, and a server that needs pipes, stay in the hand */
	hold(w, "stick");
	rack_use(w, 2, 20, FALSE);
	g_assert_cmpuint(carried(w, ITEM("stick")), ==, 1);
	hold(w, "server_gpu_4");
	rack_use(w, 2, 20, FALSE);
	g_assert_cmpuint(carried(w, ITEM("server_gpu_4")), ==, 1);
	BOT_WAIT(b, bot_chat_contains(b, "liquid cooled"));
	/* each server has a number of its own by now; it keeps it outside */
	bot_pump(b, 1200);
	rack_use(w, 2, 5, TRUE);
	BOT_WAIT(b, carried(w, ITEM("server_cpu_1")) == 1);
	{
		CraftServerSettings set;
		guint i;

		for (i = 0; i < 36 && b->inv[i].item != ITEM("server_cpu_1"); i++)
			;
		craft_server_settings_unpack(b->inv[i].data, &set);
		g_assert_cmpuint(set.serial, >, 0);
		first = set.serial;
	}
	rack_use(w, 2, 0, TRUE);
	BOT_WAIT(b, carried(w, ITEM("server_gpu_1")) == 1);
	{
		CraftServerSettings set;
		guint i;

		for (i = 0; i < 36 && b->inv[i].item != ITEM("server_gpu_1"); i++)
			;
		craft_server_settings_unpack(b->inv[i].data, &set);
		g_assert_cmpuint(set.serial, >, 0);
		g_assert_cmpuint(set.serial, !=, first);
	}
	/* nothing there: nothing comes */
	rack_use(w, 2, 0, TRUE);
	rack_use(w, 2, 200, TRUE);
	rack_use(w, 9, 0, TRUE);
	g_assert_cmpuint(carried(w, ITEM("server_gpu_1")) + carried(w, ITEM("server_cpu_1")), ==, 2);
}

/* the window obeys the same rules as the hand, and changes settings */
static void
test_window(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint i;
	g_autoptr(GVariant) servers = NULL;

	(void)data;
	command(w, "/give Hero rack_half 1");
	place(w, 2, 65, "rack_half");
	hold(w, "server_gpu_1");
	rack_use(w, 2, 4, FALSE);
	command(w, "/give Hero server_cpu_1 1");
	use(w, 2, 65);
	BOT_WAIT(b, g_strcmp0(b->container_kind, "rack") == 0 && b->container[4].item == ITEM("server_gpu_1"));
	/* pick up the CPU server, and try to push it into the other */
	for (i = 0; i < 36 && b->inv[i].item != ITEM("server_cpu_1"); i++)
		;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", i, (guint)CRAFT_CLICK_LEFT));
	BOT_WAIT(b, b->cursor.item == ITEM("server_cpu_1"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + 6u, (guint)CRAFT_CLICK_LEFT));
	bot_pump(b, 300);
	g_assert_cmpuint(b->cursor.item, ==, ITEM("server_cpu_1"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + 20u, (guint)CRAFT_CLICK_LEFT));
	bot_pump(b, 300);
	g_assert_cmpuint(b->cursor.item, ==, ITEM("server_cpu_1"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 200u + 8u, (guint)CRAFT_CLICK_LEFT));
	BOT_WAIT(b, b->cursor.item == CRAFT_ITEM_NONE && b->container[8].item == ITEM("server_cpu_1"));

	/* its settings, and nonsense */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "server:power", "8"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "server:job", "4"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "server:job", "99999999999999999999"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "server:nothing", "4"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "name", "North one"));
	BOT_WAIT(b, b->container_props != NULL && g_variant_lookup(b->container_props, "title", "&s", NULL));
	bot_pump(b, 600);
	{
		const gchar *title = NULL;
		GVariantIter it;
		guint8 unit;
		guint8 state;
		guint32 serial;
		guint8 job;
		guint8 priority;
		guint8 limit;
		gboolean off;
		gdouble load;
		gdouble watts;
		guint seen = 0;

		g_variant_lookup(b->container_props, "title", "&s", &title);
		g_assert_cmpstr(title, ==, "North one");
		servers = g_variant_lookup_value(b->container_props, "servers", G_VARIANT_TYPE("a(yyuyyybdd)"));
		g_assert_nonnull(servers);
		g_variant_iter_init(&it, servers);
		while (g_variant_iter_next(&it, "(yyuyyybdd)", &unit, &state, &serial, &job, &priority, &limit, &off, &load, &watts))
		{
			if (unit == 8)
				g_assert_true(off);
			if (unit == 4)
				g_assert_cmpuint(job, ==, CRAFT_RACK_JOB_AI);
			seen++;
		}
		g_assert_cmpuint(seen, ==, 2);
	}
}

/* a broken rack leaves everything that was in it */
static void
test_broken(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	command(w, "/give Hero rack_full 1");
	place(w, 2, 65, "rack_full");
	hold(w, "server_gpu_1");
	rack_use(w, 2, 0, FALSE);
	hold(w, "server_cpu_1");
	rack_use(w, 2, 10, FALSE);
	hold(w, "rack_battery");
	rack_use(w, 2, 30, FALSE);
	command(w, "/give Hero iron_pickaxe 1");
	hold(w, "iron_pickaxe");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG_START, "(iii)", w->x + 2, 66, w->z));
	bot_pump(b, 2500);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", w->x + 2, 66, w->z));
	bot_pump(b, 300);
	commandf(w, "/tp %d 65 %d", w->x + 2, w->z);
	BOT_WAIT(b, carried(w, ITEM("rack_full")) == 1 && carried(w, ITEM("server_gpu_1")) == 1 &&
	         carried(w, ITEM("server_cpu_1")) == 1 && carried(w, ITEM("rack_battery")) == 1);
}

/* electricity makes it run, a project keeps it busy, and it computes */
static void
test_running(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	command(w, "/give Hero rack_full 1");
	place(w, 2, 65, "rack_full");
	hold(w, "server_cpu_1");
	rack_use(w, 2, 0, FALSE);
	/* no wire: it cannot */
	BOT_WAIT(b, b->rack_state[0] == CRAFT_SERVER_STATE_TROUBLE);
	commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x + 3, w->z, w->x + 3, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d small_generator", w->x + 4, w->z, w->x + 4, w->z);
	bot_pump(b, 300);
	commandf(w, "/put %d 65 %d gasoline_canister 4", w->x + 4, w->z);
	BOT_WAIT(b, b->rack_state[0] == CRAFT_SERVER_STATE_IDLE);
	command(w, "/compute project materials");
	BOT_WAIT(b, b->rack_state[0] == CRAFT_SERVER_STATE_BUSY);
	g_ptr_array_set_size(b->chat, 0);
	command(w, "/compute");
	BOT_WAIT(b, bot_chat_contains(b, "1 racks, 1 of 1 servers running"));
	/* (0.97) loose ends of cable on its other sides, and on the generator's,
	 * do not switch it off */
	commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x + 2, w->z + 1, w->x + 2, w->z + 1);
	commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x + 4, w->z - 1, w->x + 4, w->z - 1);
	bot_pump(b, 3000);
	g_assert_cmpint(b->rack_state[0], ==, CRAFT_SERVER_STATE_BUSY);
	commandf(w, "/fill %d 65 %d %d 65 %d air", w->x + 2, w->z + 1, w->x + 2, w->z + 1);
	commandf(w, "/fill %d 65 %d %d 65 %d air", w->x + 4, w->z - 1, w->x + 4, w->z - 1);
	/* told to stop, it idles; an unknown project changes nothing */
	command(w, "/compute project cheese");
	BOT_WAIT(b, bot_chat_contains(b, "no project of that name"));
	command(w, "/compute project none");
	BOT_WAIT(b, b->rack_state[0] == CRAFT_SERVER_STATE_IDLE);
	/* the generator gone, so is the light */
	commandf(w, "/fill %d 65 %d %d 65 %d air", w->x + 3, w->z, w->x + 3, w->z);
	BOT_WAIT(b, b->rack_state[0] == CRAFT_SERVER_STATE_TROUBLE);
	g_assert_cmpuint(b->rack_flags & 4u, !=, 0);
}

/* what the multimeter says the wire at (+@dx, 65) is supplied with, in watts */
static guint
supply_at(
	World *w,
	gint   dx
){
	Bot *b = w->bot;
	const gchar *at;

	g_ptr_array_set_size(b->chat, 0);
	use(w, dx, 65);
	BOT_WAIT(b, bot_chat_contains(b, "supply "));
	at = strstr(g_ptr_array_index(b->chat, b->chat->len - 1), "supply ");
	g_assert_nonnull(at);
	return (guint)g_ascii_strtoull(at + strlen("supply "), NULL, 10);
}

/* (0.97) a generator with a run of wire on two sides shares its two kilowatts
 * between them: it gave each of them all of it */
static void
test_two_runs(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint side;
	guint west;
	guint east;

	(void)data;
	commandf(w, "/fill %d 65 %d %d 65 %d small_generator", w->x + 2, w->z, w->x + 2, w->z);
	for (side = -1; side <= 1; side += 2)
	{
		commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x + 2 + side, w->z, w->x + 2 + side, w->z);
		/* three floodlights on each: 1.5 kW */
		commandf(w, "/fill %d 66 %d %d 66 %d floodlight", w->x + 2 + side, w->z, w->x + 2 + side, w->z);
		commandf(w, "/fill %d 65 %d %d 65 %d floodlight", w->x + 2 + side, w->z + 1, w->x + 2 + side, w->z + 1);
		commandf(w, "/fill %d 65 %d %d 65 %d floodlight", w->x + 2 + side, w->z - 1, w->x + 2 + side, w->z - 1);
	}
	commandf(w, "/put %d 65 %d gasoline_canister 4", w->x + 2, w->z);
	bot_pump(b, 2500);
	hold(w, "multimeter");
	west = supply_at(w, 1);
	east = supply_at(w, 3);
	g_test_message("west %u W, east %u W", west, east);
	g_assert_cmpuint(west + east, >, 1500);
	g_assert_cmpuint(west + east, <=, 2005);
}

/* (0.97) a machine between two feeds: it runs on one, and when that is out of
 * fuel on the other, though that stands behind a breaker nothing goes through
 * yet (an idle breaker offers next to nothing) and the first still shows its
 * voltage */
static void
test_two_feeds(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	command(w, "/give Hero rack_full 1");
	place(w, 2, 65, "rack_full");
	hold(w, "server_cpu_1");
	rack_use(w, 2, 0, FALSE);
	/* west: a generator beside its cable */
	commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x + 1, w->z, w->x + 1, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d small_generator", w->x + 1, w->z - 1, w->x + 1, w->z - 1);
	bot_pump(b, 300);
	commandf(w, "/put %d 65 %d gasoline_canister 4", w->x + 1, w->z - 1);
	BOT_WAIT(b, b->rack_state[0] == CRAFT_SERVER_STATE_IDLE);
	/* an empty one in its place: 240 V, and nothing behind it */
	commandf(w, "/fill %d 65 %d %d 65 %d air", w->x + 1, w->z - 1, w->x + 1, w->z - 1);
	commandf(w, "/fill %d 65 %d %d 65 %d small_generator", w->x + 1, w->z - 1, w->x + 1, w->z - 1);
	BOT_WAIT(b, b->rack_state[0] == CRAFT_SERVER_STATE_TROUBLE);
	/* east: a good one, a cable, a breaker, a cable */
	commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x + 3, w->z, w->x + 3, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d breaker west", w->x + 4, w->z, w->x + 4, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x + 5, w->z, w->x + 5, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d small_generator", w->x + 6, w->z, w->x + 6, w->z);
	bot_pump(b, 300);
	commandf(w, "/put %d 65 %d gasoline_canister 4", w->x + 6, w->z);
	BOT_WAIT(b, b->rack_state[0] == CRAFT_SERVER_STATE_IDLE);
	/* and it stays there */
	bot_pump(b, 4000);
	g_assert_cmpint(b->rack_state[0], ==, CRAFT_SERVER_STATE_IDLE);
	/* a converter fed with what it can't take is no feed, whatever it shows: an
	 * inverter with the wire of a generator at its back, in the west */
	commandf(w, "/fill %d 65 %d %d 65 %d air", w->x + 1, w->z - 1, w->x + 1, w->z - 1);
	commandf(w, "/fill %d 65 %d %d 65 %d inverter east", w->x, w->z, w->x, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x - 1, w->z, w->x - 1, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d small_generator", w->x - 1, w->z - 1, w->x - 1, w->z - 1);
	bot_pump(b, 300);
	commandf(w, "/put %d 65 %d gasoline_canister 4", w->x - 1, w->z - 1);
	bot_pump(b, 4000);
	g_assert_cmpint(b->rack_state[0], ==, CRAFT_SERVER_STATE_IDLE);
}

/* (0.97) a feed that is used up before its breaker is no better for standing
 * behind one: the machine takes the wire that has something left */
static void
test_busy_feed(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	command(w, "/give Hero rack_full 1");
	place(w, 2, 65, "rack_full");
	hold(w, "server_cpu_1");
	rack_use(w, 2, 0, FALSE);
	/* east, the side looked at first: two kilowatts, and lamps for more */
	commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x + 3, w->z, w->x + 3, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d breaker west", w->x + 4, w->z, w->x + 4, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x + 5, w->z, w->x + 6, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d small_generator", w->x + 7, w->z, w->x + 7, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d floodlight", w->x + 5, w->z - 1, w->x + 6, w->z - 1);
	commandf(w, "/fill %d 65 %d %d 65 %d floodlight", w->x + 5, w->z + 1, w->x + 6, w->z + 1);
	commandf(w, "/fill %d 66 %d %d 66 %d floodlight", w->x + 5, w->z, w->x + 6, w->z);
	commandf(w, "/put %d 65 %d gasoline_canister 4", w->x + 7, w->z);
	/* west: one with nothing else on it */
	commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x + 1, w->z, w->x + 1, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d small_generator", w->x + 1, w->z - 1, w->x + 1, w->z - 1);
	bot_pump(b, 300);
	commandf(w, "/put %d 65 %d gasoline_canister 4", w->x + 1, w->z - 1);
	bot_pump(b, 4000);
	hold(w, "multimeter");
	g_assert_cmpint(b->rack_state[0], ==, CRAFT_SERVER_STATE_IDLE);
	g_assert_cmpuint(supply_at(w, 1), >, 20);
}

/* (0.97) between two feeds that are as good, each behind a breaker, a heavy
 * machine stays on the one it has: what it takes through the breaker was
 * counted twice, so the other side always looked better, and it went to and
 * fro every second */
static void
test_steady_choice(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint east = 0;
	guint west = 0;
	guint changes = 0;
	gint last = 0;
	guint i;
	gint side;

	(void)data;
	commandf(w, "/fill %d 65 %d %d 65 %d greenhouse_heater", w->x + 2, w->z, w->x + 2, w->z);
	for (side = -1; side <= 1; side += 2)
	{
		commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x + 2 + side, w->z, w->x + 2 + side, w->z);
		commandf(w, "/fill %d 65 %d %d 65 %d breaker %s", w->x + 2 + 2 * side, w->z, w->x + 2 + 2 * side, w->z, side > 0 ? "west" : "east");
		commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x + 2 + 3 * side, w->z, w->x + 2 + 3 * side, w->z);
		commandf(w, "/fill %d 65 %d %d 65 %d small_generator", w->x + 2 + 3 * side, w->z + 1, w->x + 2 + 3 * side, w->z + 1);
	}
	bot_pump(b, 400);
	commandf(w, "/put %d 65 %d gasoline_canister 4", w->x + 5, w->z + 1);
	commandf(w, "/put %d 65 %d gasoline_canister 4", w->x - 1, w->z + 1);
	bot_pump(b, 2500);
	hold(w, "multimeter");
	/* six seconds of looking at both wires beside it */
	for (i = 0; i < 12; i++)
	{
		guint e = supply_at(w, 3);
		guint o = supply_at(w, 1);
		gint now = (e > o) ? 1 : -1;

		g_test_message("east %u W, west %u W", e, o);
		east += e > 1000 ? 1 : 0;
		west += o > 1000 ? 1 : 0;
		changes += (last != 0 && now != last) ? 1 : 0;
		last = now;
		bot_pump(b, 130);
	}
	g_assert_cmpuint(changes, ==, 0);
	g_assert_cmpuint(MAX(east, west), >=, 11);
	g_assert_cmpuint(MIN(east, west), ==, 0);
}

/* too hot: the shutoff opens, and holds until it is cool and reset; without it, it burns */
static void
test_overheat(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	command(w, "/give Hero rack_full 1");
	place(w, 2, 65, "rack_full");
	hold(w, "server_cpu_1");
	rack_use(w, 2, 0, FALSE);
	hold(w, "server_gpu_1");
	rack_use(w, 2, 10, FALSE);
	commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x + 3, w->z, w->x + 3, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d small_generator", w->x + 4, w->z, w->x + 4, w->z);
	bot_pump(b, 300);
	commandf(w, "/put %d 65 %d gasoline_canister 4", w->x + 4, w->z);
	BOT_WAIT(b, b->rack_state[0] == CRAFT_SERVER_STATE_IDLE);
	commandf(w, "/compute heat %d 65 %d 95", w->x + 2, w->z);
	BOT_WAIT(b, (b->rack_flags & 1u) != 0 && b->rack_state[0] == CRAFT_SERVER_STATE_OFF);
	/* (0.97) and its owner is told, once */
	BOT_WAIT(b, bot_chat_contains(b, "its emergency shutoff has opened"));
	use(w, 2, 65);
	BOT_WAIT(b, g_strcmp0(b->container_kind, "rack") == 0);
	/* still hot: no */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "reset", ""));
	bot_pump(b, 500);
	g_assert_cmpuint(b->rack_flags & 1u, ==, 1);
	commandf(w, "/compute heat %d 65 %d 30", w->x + 2, w->z);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "reset", ""));
	BOT_WAIT(b, (b->rack_flags & 1u) == 0 && b->rack_state[0] == CRAFT_SERVER_STATE_IDLE);
	/* bridged and far too hot: servers are lost one by one */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "shutoff", ""));
	bot_pump(b, 200);
	commandf(w, "/compute heat %d 65 %d 1500", w->x + 2, w->z);
	BOT_WAIT(b, b->rack_item[0] == 0);
}

/* a room with walls and a door is a room; one with a hole is not */
static void
test_room(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x;
	gint z = w->z;

	(void)data;
	commandf(w, "/fill %d 65 %d %d 69 %d stone", x - 3, z - 3, x + 5, z + 3);
	commandf(w, "/fill %d 65 %d %d 68 %d air", x - 2, z - 2, x + 4, z + 2);
	commandf(w, "/fill %d 65 %d %d 65 %d door", x - 3, z, x - 3, z);
	/* (0.97: with the wire it needs through the wall, which was a hole in it) */
	commandf(w, "/fill %d 65 %d %d 65 %d industrial_cable", x + 5, z + 1, x + 5, z + 1);
	commandf(w, "/fill %d 66 %d %d 66 %d pipe", x + 5, z + 1, x + 5, z + 1);
	command(w, "/give Hero room_cooler 1");
	place(w, 2, 65, "room_cooler");
	use(w, 2, 65);
	BOT_WAIT(b, g_strcmp0(b->container_kind, "cooler") == 0 && window_says(w, "a closed room of"));
	commandf(w, "/fill %d 69 %d %d 69 %d air", x, z, x, z);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	bot_pump(b, 2600);
	use(w, 2, 65);
	BOT_WAIT(b, window_says(w, "no closed room"));
}

/* a liquid cooled rack: its chiller needs electricity, and a way out for the heat */
static void
test_chilled(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = w->x;
	gint z = w->z;
	guint i;

	(void)data;
	command(w, "/give Hero rack_liquid 1");
	place(w, 2, 65, "rack_liquid");
	command(w, "/give Hero chiller 1");
	place(w, 3, 65, "chiller");
	commandf(w, "/fill %d 64 %d %d 64 %d industrial_cable", x + 2, z, x + 5, z);
	commandf(w, "/fill %d 65 %d %d 65 %d gas_turbine", x + 5, z, x + 5, z);
	bot_pump(b, 300);
	for (i = 0; i < 4; i++)
		commandf(w, "/put %d 65 %d natural_gas_canister 16", x + 5, z);
	commandf(w, "/compute heat %d 65 %d 70", x + 2, z);
	use(w, 3, 65);
	BOT_WAIT(b, g_strcmp0(b->container_kind, "cooler") == 0);
	if (!window_says(w, "not enough electricity"))
		BOT_WAIT(b, window_says(w, "nowhere to go"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	/* a tower with water beside it: the window has nothing to complain about but water */
	commandf(w, "/fill %d 65 %d %d 65 %d cooling_tower", x + 4, z, x + 4, z);
	bot_pump(b, 800);
	use(w, 4, 65);
	BOT_WAIT(b, g_strcmp0(b->container_kind, "cooler") == 0 && (window_says(w, "no water") || window_says(w, "not enough electricity")));
}

/* a stranger in someone's claim gets nothing out of a rack, and nothing in */
static void
test_stranger(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	Bot *ann;
	guint before;

	(void)data;
	commandf(w, "/claim create %d %d %d %d", w->x - 8, w->z - 8, w->x + 8, w->z + 8);
	command(w, "/give Hero rack_full 1");
	place(w, 2, 65, "rack_full");
	hold(w, "server_gpu_1");
	rack_use(w, 2, 0, FALSE);
	BOT_WAIT(b, b->rack_item[0] == ITEM("server_gpu_1"));
	ann = bot_join(w->server, "Ann");
	BOT_WAIT(ann, ann->id != 0 && ann->inv_updates > 0);
	command(w, "/give Ann server_cpu_1 1");
	BOT_WAIT(ann, bot_count(ann, ITEM("server_cpu_1")) == 1);
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 0.0, 0.0, TRUE));
	bot_pump(ann, 300);
	before = b->rack_packets;
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_RACK_USE, "(iiiyb)", w->x + 2, 65, w->z, (guchar)0, TRUE));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_RACK_USE, "(iiiyb)", w->x + 2, 65, w->z, (guchar)20, FALSE));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", w->x + 2, 65, w->z));
	bot_pump(ann, 800);
	bot_pump(b, 800);
	g_assert_cmpuint(bot_count(ann, ITEM("server_gpu_1")), ==, 0);
	g_assert_cmpuint(bot_count(ann, ITEM("server_cpu_1")), ==, 1);
	g_assert_null(ann->container_kind);
	g_assert_cmpuint(b->rack_packets, >=, before);
	g_assert_cmpuint(b->rack_item[0], ==, ITEM("server_gpu_1"));
	g_assert_cmpuint(b->rack_item[20], ==, 0);
	bot_free(ann);
}

static void
says(
	Bot         *b,
	const gchar *line
){
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(b, 250);
}

/* (0.93) units of a rack in somebody's claim, let to another: her servers are
 * hers alone, the owner may only switch them off, and they come back to her */
static void
test_bays(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	Bot *b = w->bot;
	Bot *ann;
	gint64 paid;

	(void)data;
	commandf(w, "/claim create %d %d %d %d", w->x - 8, w->z - 8, w->x + 8, w->z + 8);
	command(w, "/give Hero rack_full 1");
	place(w, 2, 65, "rack_full");
	hold(w, "server_gpu_1");
	rack_use(w, 2, 0, FALSE);
	BOT_WAIT(b, b->rack_item[0] == ITEM("server_gpu_1"));
	ann = bot_join(w->server, "Ann");
	BOT_WAIT(ann, ann->id != 0 && ann->inv_updates > 0);
	command(w, "/give Ann server_cpu_1 2");
	command(w, "/give Ann rack_battery 1");
	BOT_WAIT(ann, bot_count(ann, ITEM("server_cpu_1")) == 2 && bot_count(ann, ITEM("rack_battery")) == 1);
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Ann", 100, "test", NULL));
	/* both look at the rack: east, a little down */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, -90.0, -20.0, TRUE));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, -90.0, -20.0, TRUE));
	bot_pump(b, 200);
	bot_pump(ann, 200);

	/* 1. nothing to take yet, and only the owner offers; not where something is */
	says(ann, "/bay take");
	says(ann, "/bay offer 11 20 5");
	says(b, "/bay offer 1 20 5");
	says(ann, "/bay take");
	g_assert_cmpint(craft_economy_balance(w->server, "Ann"), ==, 100);
	/* a price that is no number is none */
	says(b, "/bay offer 11 20 abc");
	says(ann, "/bay take");
	g_assert_cmpint(craft_economy_balance(w->server, "Ann"), ==, 100);
	says(b, "/bay offer 11 20 5");
	/* off while nobody has them is nothing the next one pays for */
	says(b, "/bay off");
	/* the owner's own servers do not go there any more */
	hold(w, "server_cpu_1");
	rack_use(w, 2, 12, FALSE);
	bot_pump(b, 300);
	g_assert_cmpuint(b->rack_item[12], ==, 0);

	/* 2. taken and paid; hers go there and nowhere else, wiring does not */
	says(ann, "/bay take");
	g_assert_cmpint(craft_economy_balance(w->server, "Ann"), ==, 95);
	/* held until it is served: the owner has nothing of it yet */
	g_assert_cmpint(craft_economy_balance(w->server, "Hero"), ==, 0);
	{
		guint i;

		for (i = 0; i < 9 && ann->inv[i].item != ITEM("server_cpu_1"); i++)
			;
		bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
		bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_RACK_USE, "(iiiyb)", w->x + 2, 65, w->z, (guchar)12, FALSE));
		bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_RACK_USE, "(iiiyb)", w->x + 2, 65, w->z, (guchar)30, FALSE));
		bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_RACK_USE, "(iiiyb)", w->x + 2, 65, w->z, (guchar)0, TRUE));
		BOT_WAIT(ann, bot_count(ann, ITEM("server_cpu_1")) == 1);
		for (i = 0; i < 9 && ann->inv[i].item != ITEM("rack_battery"); i++)
			;
		bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
		bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_RACK_USE, "(iiiyb)", w->x + 2, 65, w->z, (guchar)15, FALSE));
		bot_pump(ann, 400);
	}
	BOT_WAIT(b, b->rack_item[12] == ITEM("server_cpu_1"));
	g_assert_cmpuint(b->rack_item[30], ==, 0);
	g_assert_cmpuint(b->rack_item[15], ==, 0);
	g_assert_cmpuint(b->rack_item[0], ==, ITEM("server_gpu_1"));
	g_assert_cmpuint(bot_count(ann, ITEM("rack_battery")), ==, 1);
	says(ann, "/bay job mine");

	/* 3. the owner does not get at them: not by hand, not in the window; that opens the door */
	rack_use(w, 2, 12, TRUE);
	use(w, 2, 65);
	BOT_WAIT(b, window_says(w, "bays") && (b->rack_flags & 16u) != 0);
	g_assert_cmpuint(b->container[0].item, ==, ITEM("server_gpu_1"));
	g_assert_cmpuint(b->container[12].item, ==, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "server:job", "12"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "bay:power", "10"));
	bot_pump(b, 400);
	{
		g_autoptr(GVariant) servers = g_variant_lookup_value(b->container_props, "servers", G_VARIANT_TYPE("a(yyuyyybdd)"));
		g_autoptr(GVariant) bays = g_variant_lookup_value(b->container_props, "bays", G_VARIANT_TYPE("a(yyxsb)"));
		const gchar *tenant;
		guint8 from;
		guint8 units;
		gint64 price;
		gboolean off;
		guint i;
		gboolean seen = FALSE;

		g_assert_cmpuint(g_variant_n_children(bays), ==, 1);
		g_variant_get_child(bays, 0, "(yyx&sb)", &from, &units, &price, &tenant, &off);
		g_assert_cmpuint(from, ==, 10);
		g_assert_cmpuint(units, ==, 10);
		g_assert_cmpstr(tenant, ==, "Ann");
		g_assert_true(off);
		for (i = 0; i < g_variant_n_children(servers); i++)
		{
			guint8 unit;
			guint8 state;
			guint8 job;
			guint8 priority;
			guint8 limit;
			guint32 serial;
			gboolean sleeps;
			gdouble load;
			gdouble watts;

			g_variant_get_child(servers, i, "(yyuyyybdd)", &unit, &state, &serial, &job, &priority, &limit, &sleeps, &load, &watts);
			if (unit != 12)
				continue;
			seen = TRUE;
			g_assert_cmpuint(job, ==, CRAFT_RACK_JOB_MINE);
			g_assert_cmpfloat(watts, ==, 0.0);
		}
		g_assert_true(seen);
	}
	g_assert_cmpuint(bot_count(b, ITEM("server_cpu_1")), ==, 1);
	paid = craft_economy_balance(w->server, "Ann");

	/* 4. all of it outlives the server */
	bot_free(ann);
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	b = w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(b, b->rack_item[12] == ITEM("server_cpu_1"));
	g_assert_cmpint(craft_economy_balance(w->server, "Ann"), ==, paid);

	/* 5. the rack is broken: hers wait for her, and are not on the floor */
	command(w, "/give Hero iron_pickaxe 1");
	hold(w, "iron_pickaxe");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG_START, "(iii)", w->x + 2, 66, w->z));
	bot_pump(b, 2500);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", w->x + 2, 66, w->z));
	bot_pump(b, 300);
	commandf(w, "/tp %d 65 %d", w->x + 2, w->z);
	BOT_WAIT(b, carried(w, ITEM("rack_full")) == 1 && carried(w, ITEM("server_gpu_1")) == 1);
	bot_pump(b, 500);
	g_assert_cmpuint(carried(w, ITEM("server_cpu_1")), ==, 1);
	g_assert_cmpuint(craft_storage_count(w->server, "Ann"), ==, 1);
	/* it never ran: all of it back, and nothing for the owner */
	g_assert_cmpint(craft_economy_balance(w->server, "Ann"), ==, 100);
	g_assert_cmpint(craft_economy_balance(w->server, "Hero"), ==, 0);
}

/* an hour of a rack that runs is paid ahead; who cannot pay is out */
static void
test_bays_unpaid(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	Bot *ann;
	guint i;

	(void)data;
	craft_config_set_int(w->config, "server.compute.lease_hour_seconds", 1, NULL);
	command(w, "/give Hero rack_full 1");
	place(w, 2, 65, "rack_full");
	ann = bot_join(w->server, "Ann");
	BOT_WAIT(ann, ann->id != 0 && ann->inv_updates > 0);
	command(w, "/give Ann server_cpu_1 1");
	BOT_WAIT(ann, bot_count(ann, ITEM("server_cpu_1")) == 1);
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Ann", 12, "test", NULL));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, -90.0, -20.0, TRUE));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, -90.0, -20.0, TRUE));
	bot_pump(b, 200);
	bot_pump(ann, 200);
	says(b, "/bay offer 1 10 5");
	says(ann, "/bay take");
	for (i = 0; i < 9 && ann->inv[i].item != ITEM("server_cpu_1"); i++)
		;
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_RACK_USE, "(iiiyb)", w->x + 2, 65, w->z, (guchar)0, FALSE));
	BOT_WAIT(b, b->rack_item[0] == ITEM("server_cpu_1"));
	/* without electricity no time passes for her */
	bot_pump(b, 4000);
	g_assert_cmpint(craft_economy_balance(w->server, "Ann"), ==, 7);
	/* with it, three hours of a second each cost more than she has */
	commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x + 3, w->z, w->x + 3, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d small_generator", w->x + 4, w->z, w->x + 4, w->z);
	bot_pump(b, 300);
	commandf(w, "/put %d 65 %d gasoline_canister 4", w->x + 4, w->z);
	BOT_WAIT(b, craft_storage_count(w->server, "Ann") == 1);
	g_assert_cmpint(craft_economy_balance(w->server, "Ann"), ==, 2);
	g_assert_cmpint(craft_economy_balance(w->server, "Hero"), ==, 10);
	BOT_WAIT(b, b->rack_item[0] == 0);
	bot_free(ann);
}

/* what got into one place twice falls out, and nothing is lost */
static void
test_overlap(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;

	(void)data;
	command(w, "/give Hero rack_full 1");
	place(w, 2, 65, "rack_full");
	commandf(w, "/put %d 65 %d server_gpu_1 1 0", w->x + 2, w->z);
	commandf(w, "/put %d 65 %d server_cpu_1 1 2", w->x + 2, w->z);
	commandf(w, "/put %d 65 %d server_gpu_5 1 30", w->x + 2, w->z);
	commandf(w, "/put %d 65 %d stick 5 20", w->x + 2, w->z);
	commandf(w, "/tp %d 67 %d", w->x + 2, w->z);
	BOT_WAIT(b, carried(w, ITEM("server_cpu_1")) == 1 && carried(w, ITEM("server_gpu_5")) == 1 && carried(w, ITEM("stick")) == 5);
	BOT_WAIT(b, b->rack_item[0] == ITEM("server_gpu_1") && b->rack_item[2] == 0 && b->rack_item[20] == 0 && b->rack_item[30] == 0);
}

/* the free space a computer of Hero's says it has */
static gint64
free_space(
	World *w
){
	Bot *b = w->bot;
	const gchar *at;
	g_autofree gchar *text = NULL;

	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_COMPUTER_INPUT, "(ss)", "paste", "= 'free=' .. fs.getFreeSpace('/')"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_COMPUTER_INPUT, "(ss)", "key", "enter"));
	bot_pump(b, 600);
	{
		g_autoptr(GVariant) term = (b->container_props != NULL) ? g_variant_lookup_value(b->container_props, "term", G_VARIANT_TYPE("as")) : NULL;
		g_autoptr(GString) all = g_string_new(NULL);
		gsize i;

		for (i = 0; term != NULL && i < g_variant_n_children(term); i++)
		{
			const gchar *line;

			g_variant_get_child(term, i, "&s", &line);
			g_string_append(all, line);
			g_string_append_c(all, '\n');
		}
		text = g_string_free(g_steal_pointer(&all), FALSE);
	}
	g_test_message("%s", text);
	at = g_strrstr(text, "free=");
	return (at != NULL && g_ascii_isdigit(at[5])) ? g_ascii_strtoll(at + 5, NULL, 10) : -1;
}

/* everything about a rack outlives the server */
static void
test_restart(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	guint32 word = 0;

	(void)data;
	command(w, "/give Hero rack_full 1");
	place(w, 2, 65, "rack_full");
	hold(w, "server_gpu_1");
	rack_use(w, 2, 7, FALSE);
	use(w, 2, 65);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "server:priority", "7"));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "name", "Attic \"2\""));
	command(w, "/compute project research");
	BOT_WAIT(w->bot, w->bot->container[7].data != 0 && (w->bot->container[7].data >> 10) != 0);
	bot_pump(w->bot, 400);
	word = w->bot->container[7].data;
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, AT(2, 65) == BLOCK("rack_full"));
	bot_pump(w->bot, 500);
	use(w, 2, 65);
	BOT_WAIT(w->bot, w->bot->container[7].item == ITEM("server_gpu_1"));
	g_assert_cmpuint(w->bot->container[7].data, ==, word);
	{
		const gchar *title = NULL;

		g_variant_lookup(w->bot->container_props, "title", "&s", &title);
		g_assert_cmpstr(title, ==, "Attic \"2\"");
	}
	/* the next server gets a new number */
	hold(w, "server_cpu_1");
	rack_use(w, 2, 20, FALSE);
	BOT_WAIT(w->bot, (w->bot->container[20].data >> 10) > (word >> 10));
}

/* (0.93) disk shelves that run make room for their owner's computers' files */
static void
test_shelves(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint64 before = -1;
	gint64 after = -1;
	guint i;

	(void)data;
	command(w, "/give Hero rack_full 1");
	place(w, 2, 65, "rack_full");
	hold(w, "server_storage_1");
	rack_use(w, 2, 0, FALSE);
	BOT_WAIT(b, b->rack_item[0] == ITEM("server_storage_1"));
	command(w, "/give Hero computer 1");
	place(w, -2, 65, "computer");
	use(w, -2, 65);
	BOT_WAIT(b, g_strcmp0(b->container_kind, "computer") == 0);
	bot_pump(b, 1500);
	for (i = 0; i < 20 && before < 0; i++)
		before = free_space(w);
	g_assert_cmpint(before, >, 0);
	commandf(w, "/fill %d 65 %d %d 65 %d cable", w->x + 3, w->z, w->x + 3, w->z);
	commandf(w, "/fill %d 65 %d %d 65 %d small_generator", w->x + 4, w->z, w->x + 4, w->z);
	bot_pump(b, 300);
	commandf(w, "/put %d 65 %d gasoline_canister 4", w->x + 4, w->z);
	BOT_WAIT(b, b->rack_state[0] == CRAFT_SERVER_STATE_IDLE || b->rack_state[0] == CRAFT_SERVER_STATE_BUSY);
	/* 20 GB at 64 KiB each */
	for (i = 0; i < 20 && after <= before; i++)
		after = free_space(w);
	g_assert_cmpint(after - before, >, 19 * 65536);
	g_assert_cmpint(after - before, <=, 20 * 65536);
}

/* puts Ann beside Hero, a site controller in her hand, and has her place it at
 * each of @from..@to in one go */
static Bot *
ann_places(
	World *w,
	gint   from,
	gint   to
){
	Bot *ann = bot_join(w->server, "Ann");
	guint i;
	gint dx;

	BOT_WAIT(ann, ann->id != 0 && ann->inv_updates > 0);
	if (bot_count(ann, ITEM("site_controller")) == 0)
		command(w, "/give Ann site_controller 5");
	BOT_WAIT(ann, bot_count(ann, ITEM("site_controller")) > 0);
	for (i = 0; i < 9 && ann->inv[i].item != ITEM("site_controller"); i++)
		;
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 0.0, 0.0, TRUE));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	for (dx = from; dx <= to; dx++)
		bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + dx, 65, w->z, BLOCK("site_controller")));
	bot_pump(ann, 600);
	bot_pump(w->bot, 600);
	return ann;
}

/* of four placed in one go two stand; they are remembered over a restart, so
 * no more can be placed then, and the server wakes them */
static void
test_awake(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_build_filename(w->dir, "compute.yaml", NULL);
	g_autofree gchar *text = NULL;

	(void)data;
	bot_free(ann_places(w, 1, 4));
	g_assert_cmpuint((AT(1, 65) == BLOCK("site_controller")) + (AT(2, 65) == BLOCK("site_controller")) +
	                 (AT(3, 65) == BLOCK("site_controller")) + (AT(4, 65) == BLOCK("site_controller")), ==, 2);
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "owner: \"ann\""));
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, AT(2, 65) == BLOCK("site_controller"));
	bot_free(ann_places(w, 5, 5));
	g_assert_cmpuint(AT(5, 65), ==, LRG_VOXEL_AIR);
}

/* what a player may keep awake is limited */
static void
test_sites(
	World         *w,
	gconstpointer  data
){
	(void)data;
	craft_config_set_int(w->config, "server.compute.sites_per_player", 1, NULL);
	command(w, "/give Hero site_controller 3");
	command(w, "/deop Hero");
	place(w, 2, 65, "site_controller");
	g_assert_cmpuint(AT(2, 66), ==, BLOCK("site_controller_top"));
	bot_pump(w->bot, 1200);
	use(w, 2, 65);
	BOT_WAIT(w->bot, g_strcmp0(w->bot->container_kind, "site_controller") == 0 && window_says(w, "project:materials"));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/racks/two-feeds", World, NULL, world_setup, test_two_feeds, world_teardown);
	g_test_add("/racks/busy-feed", World, NULL, world_setup, test_busy_feed, world_teardown);
	g_test_add("/racks/steady-choice", World, NULL, world_setup, test_steady_choice, world_teardown);
	g_test_add("/racks/two-runs", World, NULL, world_setup, test_two_runs, world_teardown);
	g_test_add("/racks/table", Rules, NULL, rules_setup, test_table, rules_teardown);
	g_test_add("/racks/fits", Rules, NULL, rules_setup, test_fits, rules_teardown);
	g_test_add("/racks/fill", Rules, NULL, rules_setup, test_fill, rules_teardown);
	g_test_add_func("/racks/settings", test_settings);
	g_test_add("/racks/heat", Rules, NULL, rules_setup, test_heat, rules_teardown);
	g_test_add("/racks/aim", Rules, NULL, rules_setup, test_aim, rules_teardown);
	g_test_add("/racks/three-high", World, NULL, world_setup, test_three_high, world_teardown);
	g_test_add("/racks/by-hand", World, NULL, world_setup, test_by_hand, world_teardown);
	g_test_add("/racks/window", World, NULL, world_setup, test_window, world_teardown);
	g_test_add("/racks/broken", World, NULL, world_setup, test_broken, world_teardown);
	g_test_add("/racks/running", World, NULL, world_setup, test_running, world_teardown);
	g_test_add("/racks/overheat", World, NULL, world_setup, test_overheat, world_teardown);
	g_test_add("/racks/room", World, NULL, world_setup, test_room, world_teardown);
	g_test_add("/racks/chilled", World, NULL, world_setup, test_chilled, world_teardown);
	g_test_add("/racks/stranger", World, NULL, world_setup, test_stranger, world_teardown);
	g_test_add("/racks/bays", World, NULL, world_setup, test_bays, world_teardown);
	g_test_add("/racks/bays-unpaid", World, NULL, world_setup, test_bays_unpaid, world_teardown);
	g_test_add("/racks/shelves", World, NULL, world_setup, test_shelves, world_teardown);
	g_test_add("/racks/overlap", World, NULL, world_setup, test_overlap, world_teardown);
	g_test_add("/racks/restart", World, NULL, world_setup, test_restart, world_teardown);
	g_test_add("/racks/sites", World, NULL, world_setup, test_sites, world_teardown);
	g_test_add("/racks/awake", World, NULL, world_setup, test_awake, world_teardown);
	return g_test_run();
}
