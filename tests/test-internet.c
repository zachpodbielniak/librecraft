/* test-internet.c - the game's own internet: cables, routers, peers, the public net (0.84)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "librecraft.h"
#include "craft-test-bot.h"
#include "server/craft-server-private.h"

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

	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", "flat", NULL);
	if (data != NULL)
		craft_config_set_string(w->config, "server.world.seed", data, NULL);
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

static void
router(
	World       *w,
	gint         dx,
	gint         dz,
	const gchar *owner,
	gboolean     gateway,
	gboolean     powered
){
	craft_internet_router(w->server, (gint64)KEY(dx, dz), owner, gateway ? CRAFT_NET_GATEWAY : CRAFT_NET_ROUTER, powered, FALSE);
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

static void
cut(
	World       *w,
	gint         dx,
	gint         dz,
	const gchar *block
){
	craft_internet_block_changed(w->server, w->x + dx, 65, w->z + dz, BLOCK(block), LRG_VOXEL_AIR);
}

/* the net settles a few ticks after a change */
static void
settle(
	World *w
){
	bot_pump(w->bot, 250);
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

static gchar *
address(
	World  *w,
	guint64 id
){
	g_autoptr(GVariant) info = ask(w, id, "info", NULL, NULL, NULL, NULL);
	gchar *a = NULL;

	g_assert_nonnull(info);
	g_variant_lookup(info, "address", "s", &a);
	return a;
}

/* a cable, two machines: addresses of one network, kept when a third comes */
static void
test_cable(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	g_autofree gchar *again = NULL;
	g_autofree gchar *why = NULL;

	(void)data;
	lay(w, 0, 0, 6, 0, "network_cable");
	lay(w, 0, 0, 0, 0, "rack_full");
	lay(w, 6, 0, 6, 0, "rack_full");
	machine(w, 0, 0, "Hero", "North");
	machine(w, 6, 0, "Hero", "North");
	machine(w, 20, 0, "Hero", "Alone");
	settle(w);
	a = address(w, KEY(0, 0));
	b = address(w, KEY(6, 0));
	g_assert_cmpstr(a, !=, "");
	g_assert_cmpstr(a, !=, b);
	g_assert_cmpint(strncmp(a, b, strrchr(a, '.') - a), ==, 0);
	g_assert_true(reaches(w, KEY(0, 0), KEY(6, 0), NULL));
	/* two of one name: the second got another */
	{
		g_autoptr(GVariant) found = ask(w, KEY(0, 0), "lookup", "north2", NULL, NULL, NULL);

		g_assert_nonnull(found);
	}
	g_assert_false(reaches(w, KEY(0, 0), KEY(20, 0), &why));
	g_assert_nonnull(strstr(why, "not on a network"));
	/* a cut parts them, the address stays; mended, all is as before */
	cut(w, 3, 0, "network_cable");
	settle(w);
	g_assert_false(reaches(w, KEY(0, 0), KEY(6, 0), NULL));
	lay(w, 3, 0, 3, 0, "network_cable");
	settle(w);
	g_assert_true(reaches(w, KEY(0, 0), KEY(6, 0), NULL));
	again = address(w, KEY(0, 0));
	g_assert_cmpstr(a, ==, again);
}

static gint
route_length(
	World *w
){
	g_autoptr(GVariant) way = ask(w, KEY(0, 0), "trace", "east", NULL, NULL, NULL);

	return (way != NULL) ? (gint)g_variant_n_children(way) : -1;
}

/* two buildings and two ways between them: cut one, and it goes around */
static void
test_around(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GVariant) way = NULL;
	g_autofree gchar *why = NULL;
	gdouble quick = 0.0;
	gdouble slow = 0.0;

	(void)data;
	machine(w, 0, 0, "Hero", "west");
	machine(w, 30, 0, "Hero", "east");
	lay(w, 0, 0, 0, 4, "rack_full");
	lay(w, 30, 0, 30, 4, "rack_full");
	/* the short way: gateways at both ends of a fibre along z = 0 */
	router(w, 1, 0, "Hero", TRUE, TRUE);
	router(w, 29, 0, "Hero", TRUE, TRUE);
	lay(w, 1, 0, 1, 0, "network_gateway");
	lay(w, 29, 0, 29, 0, "network_gateway");
	lay(w, 2, 0, 28, 0, "fibre_line");
	/* the long way, over a third building at (15, 4) */
	router(w, 1, 4, "Hero", TRUE, TRUE);
	router(w, 14, 4, "Hero", TRUE, TRUE);
	router(w, 16, 4, "Hero", TRUE, TRUE);
	router(w, 29, 4, "Hero", TRUE, TRUE);
	lay(w, 1, 4, 1, 4, "network_gateway");
	lay(w, 2, 4, 13, 4, "fibre_line");
	lay(w, 14, 4, 14, 4, "network_gateway");
	lay(w, 15, 4, 15, 4, "network_cable");
	lay(w, 16, 4, 16, 4, "network_gateway");
	lay(w, 17, 4, 28, 4, "fibre_line");
	lay(w, 29, 4, 29, 4, "network_gateway");
	settle(w);
	g_assert_true(craft_internet_reaches(w->server, KEY(0, 0), KEY(30, 0), &quick, NULL, NULL));
	way = ask(w, KEY(0, 0), "trace", "east", NULL, NULL, NULL);
	g_assert_cmpuint(g_variant_n_children(way), ==, 3);
	cut(w, 10, 0, "fibre_line");
	settle(w);
	g_assert_true(craft_internet_reaches(w->server, KEY(0, 0), KEY(30, 0), &slow, NULL, NULL));
	g_test_message("%.1f ms, around %.1f ms", quick, slow);
	g_assert_cmpfloat(slow, >, quick);
	/* mended, but its owner would rather have it unused: the other is taken */
	lay(w, 10, 0, 10, 0, "fibre_line");
	settle(w);
	g_assert_cmpint(route_length(w), ==, 3);
	commandf(w, "/tp %d 65 %d", w->x + 1, w->z - 1);
	command(w, "/net rule cost 100");
	g_assert_cmpint(route_length(w), ==, 5);
	command(w, "/net rule cost 0");
	command(w, "/net rule limit 1");
	{
		gdouble mbit = 0.0;

		g_assert_true(craft_internet_reaches(w->server, KEY(0, 0), KEY(30, 0), NULL, &mbit, NULL));
		g_assert_cmpfloat(mbit, ==, 1.0);
	}
	cut(w, 10, 0, "fibre_line");
	/* a gateway without electricity is no way either */
	router(w, 16, 4, "Hero", TRUE, FALSE);
	settle(w);
	g_assert_false(reaches(w, KEY(0, 0), KEY(30, 0), &why));
	g_assert_nonnull(strstr(why, "no route"));
}

/* a VLAN keeps apart what is on one cable, until a router joins them */
static void
test_vlan(
	World         *w,
	gconstpointer  data
){
	(void)data;
	lay(w, 0, 0, 5, 0, "network_cable");
	machine(w, 0, 0, "Hero", "a");
	machine(w, 5, 0, "Hero", "b");
	settle(w);
	g_assert_true(reaches(w, KEY(0, 0), KEY(5, 0), NULL));
	g_variant_unref(ask(w, KEY(5, 0), "vlan", "7", NULL, NULL, NULL));
	settle(w);
	g_assert_false(reaches(w, KEY(0, 0), KEY(5, 0), NULL));
	router(w, 3, 1, "Hero", FALSE, TRUE);
	lay(w, 3, 1, 3, 1, "network_router");
	settle(w);
	g_assert_true(reaches(w, KEY(0, 0), KEY(5, 0), NULL));
	g_assert_null(ask(w, KEY(5, 0), "vlan", "64", NULL, NULL, NULL));
}

/* whose they are decides: on one cable, by made-up address, by name */
static void
test_strangers(
	World         *w,
	gconstpointer  data
){
	Bot *ann = bot_join(w->server, "Ann");
	g_autofree gchar *theirs = NULL;
	g_autofree gchar *why = NULL;
	g_autofree gchar *seen = NULL;

	(void)data;
	BOT_WAIT(ann, ann->id != 0);
	lay(w, 0, 0, 5, 0, "network_cable");
	machine(w, 0, 0, "Hero", "vault");
	machine(w, 5, 0, "Ann", "laptop");
	settle(w);
	theirs = address(w, KEY(0, 0));
	g_assert_false(reaches(w, KEY(5, 0), KEY(0, 0), &why));
	g_assert_nonnull(strstr(why, "no peer"));
	g_clear_pointer(&why, g_free);
	g_assert_null(ask(w, KEY(5, 0), "ping", theirs, NULL, NULL, &why));
	g_clear_pointer(&why, g_free);
	/* and is not told which names there are */
	g_assert_null(ask(w, KEY(5, 0), "lookup", "vault.hero", NULL, NULL, &why));
	g_assert_cmpstr(why, ==, "nothing is called vault.hero");
	/* asking alone opens nothing; who asked cannot accept for the other */
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/net peer ask Hero"));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/net peer accept Hero"));
	bot_pump(ann, 300);
	g_assert_false(reaches(w, KEY(5, 0), KEY(0, 0), NULL));
	command(w, "/net peer accept Ann 80");
	settle(w);
	g_assert_true(reaches(w, KEY(5, 0), KEY(0, 0), NULL));
	{
		g_autoptr(GVariant) a = ask(w, KEY(5, 0), "lookup", "vault.hero", NULL, NULL, NULL);

		seen = g_variant_dup_string(a, NULL);
	}
	/* another port than the one let in: refused */
	g_clear_pointer(&why, g_free);
	g_assert_null(ask(w, KEY(5, 0), "send", seen, "81", "hello", &why));
	g_assert_nonnull(strstr(why, "not port 81"));
	g_clear_pointer(&why, g_free);
	g_assert_null(ask(w, KEY(5, 0), "send", seen, "80", "hello", &why));
	g_assert_nonnull(strstr(why, "does not listen"));
	/* either ends it at once */
	command(w, "/net peer end Ann");
	g_assert_false(reaches(w, KEY(5, 0), KEY(0, 0), NULL));
	bot_free(ann);
}

/* two who use the same range: each sees the other under another */
static void
test_same_range(
	World         *w,
	gconstpointer  data
){
	Bot *ann = bot_join(w->server, "Ann");
	g_autofree gchar *own = NULL;
	g_autofree gchar *other = NULL;
	g_autoptr(GVariant) seen = NULL;
	g_autoptr(GVariant) ping = NULL;

	(void)data;
	BOT_WAIT(ann, ann->id != 0);
	command(w, "/net range 10.7.0.0/16");
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/net range 10.7.0.0/16"));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/net peer ask Hero"));
	bot_pump(ann, 300);
	command(w, "/net peer accept Ann");
	lay(w, 0, 0, 5, 0, "network_cable");
	machine(w, 0, 0, "Hero", "one");
	machine(w, 5, 0, "Ann", "two");
	settle(w);
	own = address(w, KEY(0, 0));
	other = address(w, KEY(5, 0));
	g_assert_true(g_str_has_prefix(own, "10.7."));
	g_assert_cmpstr(own, ==, other);
	seen = ask(w, KEY(0, 0), "lookup", "two.ann", NULL, NULL, NULL);
	g_test_message("%s sees the other %s as %s", own, other, g_variant_get_string(seen, NULL));
	g_assert_cmpstr(g_variant_get_string(seen, NULL), !=, own);
	machine(w, 5, 0, "Ann", "two");
	ping = ask(w, KEY(0, 0), "ping", g_variant_get_string(seen, NULL), NULL, NULL, NULL);
	g_assert_nonnull(ping);
	/* no public range, nothing too large */
	command(w, "/net range 8.8.0.0/16");
	command(w, "/net range 10.0.0.0/8");
	settle(w);
	g_free(own);
	own = address(w, KEY(0, 0));
	g_assert_true(g_str_has_prefix(own, "10.7."));
	bot_free(ann);
}

/* a firewall on the way */
static void
test_firewall(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *why = NULL;
	g_autoptr(GVariant) list = NULL;

	(void)data;
	machine(w, 0, 0, "Hero", "in");
	machine(w, 4, 0, "Hero", "out");
	lay(w, 0, 0, 1, 0, "network_cable");
	lay(w, 3, 0, 4, 0, "network_cable");
	router(w, 2, 0, "Hero", FALSE, TRUE);
	lay(w, 2, 0, 2, 0, "network_router");
	settle(w);
	g_assert_true(reaches(w, KEY(0, 0), KEY(4, 0), NULL));
	list = ask(w, KEY(0, 0), "routers", "1", "add", "deny any to any", NULL);
	g_assert_nonnull(list);
	g_assert_false(reaches(w, KEY(0, 0), KEY(4, 0), &why));
	g_assert_nonnull(strstr(why, "firewall at"));
	g_assert_null(ask(w, KEY(0, 0), "routers", "1", "add", "deny everything", NULL));
	g_assert_null(ask(w, KEY(0, 0), "routers", "2", "del", "1", NULL));
	g_assert_null(ask(w, KEY(0, 0), "routers", "1", "del", "9", NULL));
	g_variant_unref(list);
	list = ask(w, KEY(0, 0), "routers", "1", "del", "1", NULL);
	g_assert_nonnull(list);
	g_assert_true(reaches(w, KEY(0, 0), KEY(4, 0), NULL));
}

/* a router's window: its owner sets it there, a stranger sees no rules and changes none */
static void
test_window(
	World         *w,
	gconstpointer  data
){
	Bot *ann = bot_join(w->server, "Ann");
	guint i;

	(void)data;
	BOT_WAIT(ann, ann->id != 0 && ann->inv_updates > 0);
	command(w, "/give Hero network_router 1");
	BOT_WAIT(w->bot, bot_count(w->bot, ITEM("network_router")) == 1);
	for (i = 0; i < 9 && w->bot->inv[i].item != ITEM("network_router"); i++)
		;
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + 2, 65, w->z, BLOCK("network_router")));
	bot_pump(w->bot, 600);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", w->x + 2, 65, w->z));
	BOT_WAIT(w->bot, g_strcmp0(w->bot->container_kind, "network_router") == 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "web", ""));
	BOT_WAIT(w->bot, g_variant_lookup(w->bot->container_props, "button:11:rule:2", "&s", NULL));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 0.0, 0.0, TRUE));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", w->x + 2, 65, w->z));
	BOT_WAIT(ann, g_strcmp0(ann->container_kind, "network_router") == 0);
	g_assert_false(g_variant_lookup(ann->container_props, "button:10:rule:1", "&s", NULL));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "rule:1", ""));
	BOT_WAIT(ann, bot_chat_contains(ann, "It is not yours."));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "rule:2", ""));
	BOT_WAIT(w->bot, !g_variant_lookup(w->bot->container_props, "button:11:rule:2", "&s", NULL));
	g_assert_true(g_variant_lookup(w->bot->container_props, "button:10:rule:1", "&s", NULL));
	bot_free(ann);
}

/* fixed addresses and names */
static void
test_by_hand(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *a = NULL;
	g_autofree gchar *wish = NULL;

	(void)data;
	lay(w, 0, 0, 3, 0, "network_cable");
	machine(w, 0, 0, "Hero", "a");
	machine(w, 3, 0, "Hero", "b");
	settle(w);
	a = address(w, KEY(0, 0));
	*strrchr(a, '.') = '\0';
	wish = g_strdup_printf("%s.200", a);
	g_variant_unref(ask(w, KEY(0, 0), "address", wish, NULL, NULL, NULL));
	settle(w);
	{
		g_autofree gchar *now = address(w, KEY(0, 0));

		g_assert_cmpstr(now, ==, wish);
	}
	/* taken, not one's own, and no address at all */
	g_assert_null(ask(w, KEY(3, 0), "address", wish, NULL, NULL, NULL));
	g_assert_null(ask(w, KEY(3, 0), "address", "10.250.0.4", NULL, NULL, NULL));
	g_assert_null(ask(w, KEY(3, 0), "address", "10.1", NULL, NULL, NULL));
	g_variant_unref(ask(w, KEY(0, 0), "name", "vault", NULL, NULL, NULL));
	g_assert_null(ask(w, KEY(3, 0), "name", "vault", NULL, NULL, NULL));
	g_assert_null(ask(w, KEY(3, 0), "name", "Not Good", NULL, NULL, NULL));
}

/* cables end to end by the thousand, and a graph that changes all the time */
static void
test_thousand(
	World         *w,
	gconstpointer  data
){
	gint64 before;
	gint64 worst = 0;
	guint i;

	(void)data;
	for (i = 0; i < 1000; i++)
	{
		machine(w, (gint)(i % 50) * 3, (gint)(i / 50) * 3, "Hero", "node");
		lay(w, (gint)(i % 50) * 3, (gint)(i / 50) * 3, (gint)(i % 50) * 3 + 2, (gint)(i / 50) * 3, "network_cable");
	}
	for (i = 0; i < 20; i++)
		lay(w, 0, (gint)i * 3, 0, (gint)i * 3 + 2, "network_cable");
	settle(w);
	before = g_get_monotonic_time();
	for (i = 0; i < 1000; i++)
		g_assert_true(craft_internet_reaches(w->server, KEY(0, 0), KEY((gint)(i % 50) * 3, (gint)(i / 50) * 3), NULL, NULL, NULL));
	g_test_message("1000 ways: %.2f ms", (g_get_monotonic_time() - before) / 1000.0);
	for (i = 0; i < 20; i++)
	{
		cut(w, 1, 0, "network_cable");
		lay(w, 1, 0, 1, 0, "network_cable");
		before = g_get_monotonic_time();
		/* (the regions may take the lock at the same time: that is what is measured) */
		machine(w, 0, 0, "Hero", "node");
		worst = MAX(worst, g_get_monotonic_time() - before);
		bot_pump(w->bot, 50);
	}
	g_test_message("a report waits %.2f ms at most", worst / 1000.0);
	g_assert_cmpint(worst, <, 100 * 1000);
}

/* everything set by hand outlives the server */
static void
test_restart(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	g_autoptr(GVariant) list = NULL;

	(void)data;
	lay(w, 0, 0, 1, 0, "network_cable");
	lay(w, 3, 0, 4, 0, "network_cable");
	machine(w, 0, 0, "Hero", "one");
	machine(w, 4, 0, "Hero", "two");
	router(w, 2, 0, "Hero", TRUE, TRUE);
	lay(w, 2, 0, 2, 0, "network_gateway");
	settle(w);
	g_variant_unref(ask(w, KEY(0, 0), "name", "vault", NULL, NULL, NULL));
	g_variant_unref(ask(w, KEY(0, 0), "routers", "1", "add", "deny any to any port 99", NULL));
	a = address(w, KEY(0, 0));
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0);
	settle(w);
	/* asleep, but still there */
	g_assert_true(reaches(w, KEY(0, 0), KEY(4, 0), NULL));
	b = address(w, KEY(0, 0));
	g_assert_cmpstr(a, ==, b);
	list = ask(w, KEY(4, 0), "lookup", "vault", NULL, NULL, NULL);
	g_assert_nonnull(list);
	g_variant_unref(list);
	list = ask(w, KEY(4, 0), "routers", NULL, NULL, NULL, NULL);
	{
		g_autofree gchar *text = g_variant_print(list, FALSE);

		g_assert_nonnull(strstr(text, "deny any to any port 99"));
	}
}

/* ── computers ───────────────────────────────────────────────────────── */

/* places a computer of the player's at @dx */
static void
computer(
	World *w,
	Bot   *b,
	gint   dx
){
	commandf(w, "/give %s computer 1", b == w->bot ? "Hero" : "Ann");
	BOT_WAIT(b, bot_count(b, ITEM("computer")) > 0);
	{
		guint i;

		for (i = 0; i < 9 && b->inv[i].item != ITEM("computer"); i++)
			;
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	}
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + dx, 65, w->z, BLOCK("computer")));
	BOT_WAIT(w->bot, AT(dx, 65) == BLOCK("computer"));
}

/* opens the computer at @dx and types @line */
static void
typed(
	World       *w,
	gint         dx,
	const gchar *line
){
	commandf(w, "/use %d 65 %d", w->x + dx, w->z);
	BOT_WAIT(w->bot, g_strcmp0(w->bot->container_kind, "computer") == 0);
	commandf(w, "/type %d 65 %d %s", w->x + dx, w->z, line);
}

static gboolean
shows(
	World       *w,
	const gchar *text
){
	g_autoptr(GVariant) term = (w->bot->container_props != NULL) ? g_variant_lookup_value(w->bot->container_props, "term", G_VARIANT_TYPE("as")) : NULL;
	gsize i;

	for (i = 0; term != NULL && i < g_variant_n_children(term); i++)
	{
		const gchar *line;

		g_variant_get_child(term, i, "&s", &line);
		if (strstr(line, text) != NULL)
			return TRUE;
	}
	return FALSE;
}

/* waits for @text on the open screen; what is there instead is shown when it does not come */
static void
expect(
	World       *w,
	const gchar *text
){
	guint i;

	for (i = 0; i < 400 && !shows(w, text); i++)
		bot_pump(w->bot, 25);
	if (!shows(w, text))
	{
		g_autoptr(GVariant) term = (w->bot->container_props != NULL) ? g_variant_lookup_value(w->bot->container_props, "term", NULL) : NULL;
		g_autofree gchar *all = (term != NULL) ? g_variant_print(term, FALSE) : g_strdup("no window");

		g_printerr("waited for \"%s\": %s\n", text, all);
	}
	g_assert_true(shows(w, text));
}

/* a page served by one computer, read by another; files and the screen from afar */
static void
test_computers(
	World         *w,
	gconstpointer  data
){
	(void)data;
	computer(w, w->bot, 2);
	computer(w, w->bot, 5);
	bot_pump(w->bot, 1800);
	/* (0.97) both are on the map, and it says that nothing joins them; with a cable
	 * between it says so no more */
	typed(w, 2, "ip");
	expect(w, "address");
	bot_pump(w->bot, 1200);
	typed(w, 5, "netmap");
	expect(w, "no line");
	commandf(w, "/fill %d 65 %d %d 65 %d network_cable", w->x + 3, w->z, w->x + 4, w->z);
	bot_pump(w->bot, 1800);
	typed(w, 5, "clear");
	typed(w, 5, "netmap");
	expect(w, "computer2");
	bot_pump(w->bot, 500);
	g_assert_false(shows(w, "no line"));
	typed(w, 2, "ip name server");
	expect(w, "Done.");
	typed(w, 2, "= fs.write(\"www/index.txt\", \"welcome in\", false)");
	bot_pump(w->bot, 300);
	typed(w, 2, "serve 80 www");
	expect(w, "Serving on port 80 of server");
	typed(w, 5, "ping server");
	expect(w, "answer from server");
	bot_pump(w->bot, 2500);
	typed(w, 5, "browse server");
	expect(w, "welcome in");
	/* not out of the folder */
	typed(w, 5, "browse server ../startup.lua");
	expect(w, "There is no ../startup.lua");
	typed(w, 5, "get server www/index.txt here.txt");
	expect(w, "got here.txt");
	typed(w, 5, "put server here.txt www/two.txt");
	expect(w, "done");
	typed(w, 5, "clear");
	typed(w, 5, "browse server two.txt");
	expect(w, "welcome in");
	typed(w, 5, "traceroute server");
	expect(w, "1 ");
	typed(w, 5, "remote server");
	expect(w, "Serving on port 80");
}

/* the public net: closed until a port is opened, and only that one */
static void
test_public(
	World         *w,
	gconstpointer  data
){
	Bot *ann = bot_join(w->server, "Ann");

	(void)data;
	BOT_WAIT(ann, ann->id != 0 && ann->inv_updates > 0);
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 0.0, 0.0, TRUE));
	computer(w, w->bot, 2);
	computer(w, ann, -2);
	router(w, 3, 0, "Hero", TRUE, TRUE);
	router(w, -3, 0, "Ann", TRUE, TRUE);
	lay(w, 3, 0, 3, 0, "network_gateway");
	lay(w, -3, 0, -3, 0, "network_gateway");
	bot_pump(w->bot, 1800);
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Hero", 100, "granted", NULL));
	/* no coins, no line */
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/net public join annie"));
	BOT_WAIT(ann, bot_chat_contains(ann, "costs 5 coins a day"));
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Ann", 100, "granted", NULL));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/net public join annie"));
	BOT_WAIT(ann, bot_chat_contains(ann, "annie.net"));
	command(w, "/net public join weather");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "weather.net is taken"));
	command(w, "/net public join annie");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "annie.net is taken"));
	command(w, "/net public join hero");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "This gateway is hero.net"));
	g_assert_cmpint(craft_economy_balance(w->server, "Hero"), ==, 95);
	settle(w);
	typed(w, 2, "ip name web");
	expect(w, "Done.");
	typed(w, 2, "= fs.write(\"index.txt\", \"hello world\", false)");
	bot_pump(w->bot, 300);
	typed(w, 2, "serve 8080");
	expect(w, "Serving on port 8080");
	typed(w, -2, "browse hero.net");
	expect(w, "port 80 is closed there");
	command(w, "/net public open 80 web:8080");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Anyone on the public net"));
	typed(w, -2, "browse hero.net");
	expect(w, "hello world");
	/* one's own firewall goes by the public address and the port asked for */
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x - 2.5, 65.0, w->z - 1.5, 0.0, 0.0, TRUE));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/net rule add deny any to 100.64.0.0/10 port 80"));
	bot_pump(ann, 300);
	typed(w, -2, "clear");
	typed(w, -2, "browse hero.net");
	expect(w, "refuses it");
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/net rule del 1"));
	bot_pump(ann, 300);
	/* nothing else of it, and not its screen */
	typed(w, -2, "clear");
	typed(w, -2, "remote hero.net");
	expect(w, "that is no computer");
	typed(w, -2, "browse time.net");
	expect(w, "day 1");
	command(w, "/net public close 80");
	typed(w, -2, "clear");
	typed(w, -2, "browse hero.net");
	expect(w, "port 80 is closed there");
	bot_free(ann);
}

/* a peer who takes another's range does not take their place in the rules */
static void
test_range_thief(
	World         *w,
	gconstpointer  data
){
	Bot *ann = bot_join(w->server, "Ann");
	Bot *bob = bot_join(w->server, "Bob");
	g_autoptr(GVariant) before = NULL;
	g_autoptr(GVariant) after = NULL;
	g_autoptr(GVariant) thief = NULL;

	(void)data;
	BOT_WAIT(ann, ann->id != 0);
	BOT_WAIT(bob, bob->id != 0);
	/* Bob asks first: he is before Ann in the list */
	bot_send(bob, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/net peer ask Hero"));
	bot_pump(bob, 200);
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/net range 10.40.0.0/16"));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/net peer ask Hero"));
	bot_pump(ann, 200);
	command(w, "/net peer accept Bob");
	command(w, "/net peer accept Ann");
	lay(w, 0, 0, 6, 0, "network_cable");
	machine(w, 0, 0, "Hero", "h");
	machine(w, 3, 0, "Ann", "a");
	machine(w, 6, 0, "Bob", "b");
	settle(w);
	before = ask(w, KEY(0, 0), "lookup", "a.ann", NULL, NULL, NULL);
	g_assert_true(g_str_has_prefix(g_variant_get_string(before, NULL), "10.40."));
	bot_send(bob, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/net range 10.40.0.0/16"));
	bot_pump(bob, 300);
	settle(w);
	after = ask(w, KEY(0, 0), "lookup", "a.ann", NULL, NULL, NULL);
	thief = ask(w, KEY(0, 0), "lookup", "b.bob", NULL, NULL, NULL);
	g_assert_cmpstr(g_variant_get_string(after, NULL), ==, g_variant_get_string(before, NULL));
	g_assert_false(g_str_has_prefix(g_variant_get_string(thief, NULL), "10.40."));
	bot_free(ann);
	bot_free(bob);
}

/* a machine that changes hands takes no name, no open door and no trust along */
static void
test_given_away(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *why = NULL;
	g_autoptr(GVariant) mine = NULL;

	(void)data;
	lay(w, 0, 0, 3, 0, "network_cable");
	machine(w, 0, 0, "Hero", "h");
	machine(w, 3, 0, "Hero", "gift");
	router(w, 1, 1, "Hero", FALSE, TRUE);
	lay(w, 1, 1, 1, 1, "network_router");
	settle(w);
	g_variant_unref(ask(w, KEY(3, 0), "share", "Bob", NULL, NULL, NULL));
	machine(w, 3, 0, "Ann", "gift");
	settle(w);
	g_assert_false(reaches(w, KEY(0, 0), KEY(3, 0), NULL));
	g_assert_null(ask(w, KEY(3, 0), "share", "Bob", NULL, NULL, &why));
	g_assert_nonnull(strstr(why, "/net trust"));
	/* what was the giver's stays theirs */
	mine = ask(w, KEY(0, 0), "routers", NULL, NULL, NULL, NULL);
	g_assert_cmpuint(g_variant_n_children(mine), ==, 1);
	g_clear_pointer(&why, g_free);
	g_assert_null(ask(w, KEY(0, 0), "lookup", "gift", NULL, NULL, &why));
}

/* one program cannot keep the net from the others */
static void
test_call_limit(
	World         *w,
	gconstpointer  data
){
	guint i;
	guint refused = 0;

	(void)data;
	lay(w, 0, 0, 3, 0, "network_cable");
	machine(w, 0, 0, "Hero", "a");
	machine(w, 3, 0, "Hero", "b");
	settle(w);
	for (i = 0; i < 100; i++)
	{
		g_autoptr(GVariant) v = ask(w, KEY(0, 0), "hosts", NULL, NULL, NULL, NULL);

		refused += v == NULL;
	}
	g_assert_cmpuint(refused, >=, 50);
	{
		g_autoptr(GVariant) other = ask(w, KEY(3, 0), "hosts", NULL, NULL, NULL, NULL);

		g_assert_nonnull(other);
	}
}

/* a machine gone in the moment its address was taken leaves nothing behind */
static void
test_range_twice(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *at = NULL;
	guint i;

	(void)data;
	lay(w, 0, 0, 3, 0, "network_cable");
	machine(w, 0, 0, "Hero", "h");
	machine(w, 3, 0, "Hero", "gone");
	settle(w);
	at = address(w, KEY(3, 0));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/net range 10.1.0.0/16"));
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/net range 10.1.0.0/16"));
	cut(w, 3, 0, "network_cable");
	for (i = 0; i < 20; i++)
	{
		g_autofree gchar *why = NULL;
		g_autoptr(GVariant) way = NULL;

		way = ask(w, KEY(0, 0), "trace", at, NULL, NULL, &why);
		g_assert_null(way);
		bot_pump(w->bot, 60);
	}
}

/* a computer nobody remembers may only take what comes, until its owner says so */
static void
test_unknown_computer(
	World         *w,
	gconstpointer  data
){
	static const gchar *const ops[] = { "hosts", "routers", "name", "send", "remote", "share", "lookup", "ping" };
	CraftNetHostReport r;
	g_autoptr(GVariant) ok = NULL;
	guint i;

	(void)data;
	lay(w, 0, 0, 3, 0, "network_cable");
	machine(w, 0, 0, "Hero", "h");
	memset(&r, 0, sizeof(r));
	r.kind = CRAFT_NET_HOST_COMPUTER;
	r.id = CRAFT_NET_COMPUTER_ID(77);
	r.computer = 77;
	r.at[0] = w->x + 3;
	r.at[1] = 65;
	r.at[2] = w->z;
	r.owner = "Hero";
	r.name = "computer";
	craft_internet_host(w->server, &r);
	settle(w);
	for (i = 0; i < G_N_ELEMENTS(ops); i++)
	{
		g_autofree gchar *why = NULL;
		g_autoptr(GVariant) v = ask(w, r.id, ops[i], "h", "80", "x", &why);

		g_test_message("%s", ops[i]);
		g_assert_null(v);
		g_assert_nonnull(strstr(why, "/net trust"));
	}
	g_variant_unref(ask(w, r.id, "listen", "80", NULL, NULL, NULL));
	command(w, "/net trust computer");
	bot_pump(w->bot, 200);
	ok = ask(w, r.id, "lookup", "h", NULL, NULL, NULL);
	g_assert_nonnull(ok);
}

/* a program that sends without end is told to wait, and the server lives on */
static void
test_flood(
	World         *w,
	gconstpointer  data
){
	(void)data;
	computer(w, w->bot, 2);
	computer(w, w->bot, 3);
	bot_pump(w->bot, 1800);
	typed(w, 3, "ip name sink");
	expect(w, "Done.");
	typed(w, 3, "= net.listen(9)");
	bot_pump(w->bot, 300);
	typed(w, 2, "= (function() for i = 1, 5000 do local ok, e = net.send(\"sink\", 9, \"x\") if not ok then return i, e end end end)()");
	expect(w, "too many messages");
	typed(w, 2, "= net.send(\"sink\", 9, string.rep(\"x\", 32769))");
	expect(w, "at most 32 KiB");
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
#define ADD(name, func) g_test_add("/internet/" name, World, NULL, world_setup, func, world_teardown)
	ADD("cable", test_cable);
	ADD("around", test_around);
	ADD("vlan", test_vlan);
	ADD("strangers", test_strangers);
	ADD("same-range", test_same_range);
	ADD("firewall", test_firewall);
	ADD("by-hand", test_by_hand);
	ADD("window", test_window);
	ADD("thousand", test_thousand);
	ADD("restart", test_restart);
	ADD("computers", test_computers);
	ADD("public", test_public);
	/* in this world a dealer stands where the computer goes: it is the computer that opens */
	g_test_add("/internet/public-dealer", World, "2650481428", world_setup, test_public, world_teardown);
	ADD("flood", test_flood);
	ADD("range-thief", test_range_thief);
	ADD("given-away", test_given_away);
	ADD("call-limit", test_call_limit);
	ADD("range-twice", test_range_twice);
	ADD("unknown-computer", test_unknown_computer);
	return g_test_run();
}
