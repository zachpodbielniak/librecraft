/* test-links.c - the net through the sky and between worlds (0.90)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "librecraft.h"
#include "../src/server/craft-server-private.h"
#include "craft-test-bot.h"

#include <glib/gstdio.h>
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
	craft_config_set_boolean(w->config, "server.network.public_anywhere", TRUE, NULL);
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
	r.kind = CRAFT_NET_HOST_RACK;
	r.id = KEY(dx, dz);
	r.at[0] = w->x + dx;
	r.at[1] = 65;
	r.at[2] = w->z + dz;
	r.owner = owner;
	r.name = name;
	craft_internet_host(w->server, &r);
}

/* blocks from (dx, dz) to (ex, ez) as the net sees them */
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
			craft_internet_block_changed(w->server, w->x + x, 65, w->z + z, LRG_VOXEL_AIR, block != NULL ? BLOCK(block) : LRG_VOXEL_AIR);
}

static gboolean
reaches(
	World  *w,
	guint64 a,
	guint64 b,
	gchar **why
){
	g_autofree gchar *reason = NULL;
	gboolean ok = craft_internet_reaches(w->server, a, b, NULL, NULL, &reason);

	g_test_message("%s", ok ? "yes" : reason);
	if (why != NULL)
		*why = g_steal_pointer(&reason);
	return ok;
}

static GVariant *
ask(
	World       *w,
	guint64      id,
	const gchar *op,
	const gchar *a,
	const gchar *b,
	const gchar *c,
	gchar      **why
){
	g_autoptr(GError) error = NULL;
	GVariantBuilder args;
	GVariant *out;

	g_variant_builder_init(&args, G_VARIANT_TYPE("av"));
	if (a != NULL)
		g_variant_builder_add(&args, "v", g_variant_new_string(a));
	if (b != NULL)
		g_variant_builder_add(&args, "v", g_variant_new_string(b));
	if (c != NULL)
		g_variant_builder_add(&args, "v", g_variant_new_string(c));
	{
		g_autoptr(GVariant) list = g_variant_ref_sink(g_variant_builder_end(&args));

		out = craft_internet_call(w->server, id, op, list, &error);
	}
	if (why != NULL)
		*why = (error != NULL) ? g_strdup(error->message) : NULL;
	return (out != NULL) ? g_variant_ref_sink(out) : NULL;
}


#define MARS (CRAFT_MARS_ORIGIN_Z)
#define MOON (CRAFT_MOON_ORIGIN_X)

/* ── the table ───────────────────────────────────────────────────────── */

static const CraftLinkSpec *
named(
	CraftLinkTable *t,
	const gchar    *name
){
	guint i;

	for (i = 0; i < craft_link_table_get_count(t); i++)
		if (g_strcmp0(craft_link_table_get(t, i)->name, name) == 0)
			return craft_link_table_get(t, i);
	g_assert_not_reached();
	return NULL;
}

/* what has to be up there, what more of it adds, and the sun */
static void
test_table(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftLinkTable) t = craft_link_table_load(g_getenv("LIBRECRAFT_DATADIR"), &error);
	const CraftLinkSpec *sky;
	const CraftLinkSpec *mars;
	const gchar *why = NULL;
	guint day;
	guint dark = 0;

	g_assert_no_error(error);
	sky = named(t, "satellite");
	g_assert_cmpfloat(craft_link_spec_speed(sky, 0, 0, 0, &why), ==, 0.0);
	g_assert_nonnull(strstr(why, "satellite"));
	g_assert_cmpfloat(craft_link_spec_speed(sky, 1, 0, 0, &why), ==, 20.0);
	g_assert_null(why);
	g_assert_cmpfloat(craft_link_spec_speed(sky, 1, 2, 0, NULL), ==, 60.0);
	/* a hundred of them are no better than eight */
	g_assert_cmpfloat(craft_link_spec_speed(sky, 1, 100, 0, NULL), ==, 160.0);
	mars = named(t, "Earth to Mars");
	g_assert_cmpfloat(craft_link_spec_speed(mars, 5, 0, 0, &why), ==, 0.0);
	for (day = 0; day < 24; day++)
	{
		dark += craft_link_spec_speed(mars, 0, 1, day, NULL) == 0.0 ? 1 : 0;
		/* a second one goes around the sun */
		g_assert_cmpfloat(craft_link_spec_speed(mars, 0, 2, day, NULL), ==, 10.0);
	}
	g_assert_cmpuint(dark, ==, 4);
	/* far is slow: a datacenter's whole power does not fit through */
	g_assert_cmpfloat(mars->ms, >=, 1000.0);
}

static void
test_bad_files(void)
{
	static const gchar *const bad[] = {
		"links:\n  - { name: a, kind: pigeon, worlds: [overworld], ms: 1, mbit: 1 }\n",
		"links:\n  - { name: a, kind: dish, worlds: [venus], ms: 1, mbit: 1 }\n",
		"links:\n  - { name: a, kind: dish, worlds: [], ms: 1, mbit: 1 }\n",
		"links:\n  - { name: a, kind: dish, worlds: [mars], ms: 1, mbit: 0 }\n",
		"links:\n  - { name: a, kind: dish, worlds: [mars], ms: 1, mbit: 5, blocked: { every: 3, for: 3 } }\n"
	};
	g_autofree gchar *dir = g_dir_make_tmp("craft-links-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "links.yaml", NULL);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autoptr(GError) error = NULL;

		g_assert_true(g_file_set_contents(path, bad[i], -1, NULL));
		g_assert_null(craft_link_table_load(dir, &error));
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY);
	}
	g_unlink(path);
	g_rmdir(dir);
}

/* ── in a world ──────────────────────────────────────────────────────── */

/* a machine on a cable, and what joins it to the sky, all @owner's */
static void
station(
	World              *w,
	gint                dx,
	gint                dz,
	const gchar        *owner,
	const gchar        *name,
	CraftNetRouterKind  kind
){
	lay(w, dx, dz, dx + 1, dz, "network_cable");
	lay(w, dx + 2, dz, dx + 2, dz, kind == CRAFT_NET_DISH ? "deep_space_dish" : "satellite_uplink");
	machine(w, dx, dz, owner, name);
	craft_internet_router(w->server, (gint64)KEY(dx + 2, dz), owner, kind, TRUE, FALSE);
}

/* the lines are looked at once in a hundred ticks */
static void
look(
	World *w
){
	bot_pump(w->bot, 1300);
}

/* anywhere on Earth, once a satellite is up; strangers stay strangers */
static void
test_uplink(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *why = NULL;
	gdouble ms = 0.0;
	gdouble mbit = 0.0;

	(void)data;
	station(w, 0, 0, "Hero", "north", CRAFT_NET_UPLINK);
	station(w, 5000, 0, "Hero", "south", CRAFT_NET_UPLINK);
	station(w, 9000, 0, "Ann", "anns", CRAFT_NET_UPLINK);
	look(w);
	g_assert_false(reaches(w, KEY(0, 0), KEY(5000, 0), &why));
	g_assert_nonnull(strstr(why, "no route"));
	craft_progression_orbit(w->server, "Hero");
	look(w);
	g_assert_true(craft_internet_reaches(w->server, KEY(0, 0), KEY(5000, 0), &ms, &mbit, NULL));
	g_assert_cmpfloat(ms, >=, 300.0);
	g_assert_cmpfloat(ms, <, 400.0);
	g_assert_cmpfloat(mbit, ==, 20.0);
	g_assert_false(reaches(w, KEY(0, 0), KEY(9000, 0), NULL));
	/* what it goes through has its name */
	{
		g_autoptr(GVariant) trace = ask(w, KEY(0, 0), "trace", "south", NULL, NULL, NULL);
		g_autofree gchar *text = (trace != NULL) ? g_variant_print(trace, FALSE) : NULL;

		g_assert_nonnull(text);
		g_assert_nonnull(strstr(text, "'satellite'"));
		g_assert_nonnull(strstr(text, "uplink at"));
	}
	/* the electricity gone at one end, so is the line */
	craft_internet_router(w->server, (gint64)KEY(5002, 0), "Hero", CRAFT_NET_UPLINK, FALSE, FALSE);
	look(w);
	g_assert_false(reaches(w, KEY(0, 0), KEY(5000, 0), NULL));
}

/* Earth and Mars: a dish at both ends and a relay between; slow and late */
static void
test_mars(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	gdouble ms = 0.0;
	gdouble mbit = 0.0;

	(void)data;
	station(w, 0, 0, "Hero", "earth", CRAFT_NET_DISH);
	station(w, 0, MARS, "Hero", "mars", CRAFT_NET_DISH);
	station(w, MOON, 0, "Hero", "moon", CRAFT_NET_DISH);
	look(w);
	/* the Moon is near enough without */
	g_assert_true(craft_internet_reaches(w->server, KEY(0, 0), KEY(MOON, 0), &ms, &mbit, NULL));
	g_assert_cmpfloat(mbit, ==, 40.0);
	g_assert_false(reaches(w, KEY(0, 0), KEY(0, MARS), NULL));
	craft_progression_relay(w->server, "Hero");
	look(w);
	g_assert_true(craft_internet_reaches(w->server, KEY(0, 0), KEY(0, MARS), &ms, &mbit, NULL));
	g_assert_cmpfloat(ms, >=, 3500.0);
	g_assert_cmpfloat(mbit, ==, 5.0);
	/* a firewall on the dish is one like any other */
	craft_progression_relay(w->server, "Hero");
	look(w);
	g_assert_true(craft_internet_reaches(w->server, KEY(0, 0), KEY(0, MARS), &ms, &mbit, NULL));
	g_assert_cmpfloat(mbit, ==, 10.0);

	/* the net and what is in orbit are there again after a restart */
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0);
	g_assert_cmpuint(craft_progression_relays(w->server), ==, 2);
	look(w);
	g_assert_true(craft_internet_reaches(w->server, KEY(0, 0), KEY(0, MARS), &ms, &mbit, NULL));
	g_assert_cmpfloat(mbit, ==, 10.0);
}

/* the blocks themselves: under a roof it hears nothing, and says so */
static void
test_roof(
	World         *w,
	gconstpointer  data
){
	gint k;
	gboolean said = FALSE;

	(void)data;
	craft_config_set_boolean(w->config, "server.power.enabled", FALSE, NULL);
	commandf(w, "/fill %d 65 %d %d 65 %d satellite_uplink", w->x + 2, w->z, w->x + 2, w->z);
	commandf(w, "/fill %d 70 %d %d 70 %d stone", w->x + 2, w->z, w->x + 2, w->z);
	commandf(w, "/use %d 65 %d", w->x + 2, w->z);
	for (k = 0; k < 100 && !said; k++)
	{
		GVariantIter it;
		const gchar *key;
		GVariant *v;

		bot_pump(w->bot, 50);
		if (w->bot->container_props == NULL)
			continue;
		g_variant_iter_init(&it, w->bot->container_props);
		while (g_variant_iter_next(&it, "{&sv}", &key, &v))
		{
			said = said || strstr(key, "it needs the open sky") != NULL;
			g_variant_unref(v);
		}
	}
	if (!said)
	{
		g_autofree gchar *all = (w->bot->container_props != NULL) ? g_variant_print(w->bot->container_props, FALSE) : g_strdup("no window");

		g_printerr("the window: %s\n", all);
	}
	g_assert_true(said);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
#define ADD(name, func) g_test_add("/links/" name, World, NULL, world_setup, func, world_teardown)
	g_test_add_func("/links/table", test_table);
	g_test_add_func("/links/bad-files", test_bad_files);
	ADD("uplink", test_uplink);
	ADD("mars", test_mars);
	ADD("roof", test_roof);
	return g_test_run();
}
