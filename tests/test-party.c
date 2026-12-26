/* test-party.c - parties (0.72)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Asking, joining, leaving, who leads next, putting out, a full party;
 * markers and what is not a place; what each member hears of the others;
 * party chat; friends who cannot hurt each other by hand or by gun, and
 * can when the leader says so; all of it over a restart; a spoilt
 * parties.yaml; parties switched off.
 */

#include "librecraft.h"
#include "craft-test-bot.h"

#include <math.h>
#include <string.h>

#define N_BOTS (4)

typedef struct
{
	gchar             *dir;
	CraftConfig       *config;
	CraftServer       *server;
	Bot               *bots[N_BOTS];
	CraftItemRegistry *items;
	LrgVoxelBlockRegistry *reg;
} World;

static const gchar *const names[N_BOTS] = { "Ann", "Bob", "Cat", "Dan" };

#define ANN (w->bots[0])
#define BOB (w->bots[1])
#define CAT (w->bots[2])
#define DAN (w->bots[3])

static void
pump_all(
	World *w,
	guint  ms
){
	guint i;

	for (i = 0; i < N_BOTS; i++)
		if (w->bots[i] != NULL)
			bot_pump(w->bots[i], ms);
}

/* waits until @cond holds, everyone listening */
#define WAIT(cond) \
	G_STMT_START { \
		guint _n; \
		for (_n = 0; _n < 500 && !(cond); _n++) \
			pump_all(w, 5); \
		g_assert_true(cond); \
	} G_STMT_END

static void
say(
	Bot         *b,
	const gchar *line
){
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
}

/* told: @b says @line and hears @reply (only what comes after counts) */
static void
told(
	World       *w,
	Bot         *b,
	const gchar *line,
	const gchar *reply
){
	guint i;

	g_ptr_array_set_size(b->chat, 0);
	say(b, line);
	for (i = 0; i < 500 && !bot_chat_contains(b, reply); i++)
		pump_all(w, 5);
	if (!bot_chat_contains(b, reply))
		g_error("%s: no \"%s\", but \"%s\"", line, reply, b->chat->len > 0 ? (const gchar *)g_ptr_array_index(b->chat, 0) : "");
}

static guint
n_members(
	Bot *b
){
	return (b->party_in && b->party_members != NULL) ? (guint)g_variant_n_children(b->party_members) : 0;
}

static guint
n_markers(
	Bot *b
){
	return (b->party_in && b->party_markers != NULL) ? (guint)g_variant_n_children(b->party_markers) : 0;
}

/* member: what @b last heard of @name; whether it heard anything */
static gboolean
member(
	Bot         *b,
	const gchar *name,
	gdouble     *pos,
	gdouble     *health,
	gboolean    *here
){
	guint i;

	for (i = 0; i < n_members(b); i++)
	{
		const gchar *who;
		gdouble p[3];
		gdouble hp;
		gboolean on;

		g_variant_get_child(b->party_members, i, "(&sdddddb)", &who, &p[0], &p[1], &p[2], &hp, NULL, &on);
		if (g_strcmp0(who, name) != 0)
			continue;
		if (pos != NULL)
			memcpy(pos, p, sizeof(p));
		if (health != NULL)
			*health = hp;
		if (here != NULL)
			*here = on;
		return TRUE;
	}
	return FALSE;
}

/* here: whether @b was last told that @name is on the server */
static gboolean
here(
	Bot         *b,
	const gchar *name
){
	gboolean on = FALSE;

	return member(b, name, NULL, NULL, &on) && on;
}

static void
start(
	World *w,
	guint  n
){
	g_autoptr(GError) error = NULL;
	guint i;

	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Ann");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	for (i = 0; i < n; i++)
	{
		w->bots[i] = bot_join(w->server, names[i]);
		WAIT(w->bots[i]->id != 0);
	}
	WAIT(bot_block(ANN, (gint)floor(ANN->spawn[0]), 64, (gint)floor(ANN->spawn[2])) > 0);
}

static void
stop(
	World *w
){
	guint i;

	for (i = 0; i < N_BOTS; i++)
		g_clear_pointer(&w->bots[i], bot_free);
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
}

static void
setup(
	World         *w,
	gconstpointer  data
){
	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", "flat", NULL);
	craft_config_set_string(w->config, "server.world.seed", "5", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.gameplay.spawn_protection", 0, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_int(w->config, "server.party.max_size", 3, NULL);
	craft_config_set_boolean(w->config, "server.party.enabled", g_strcmp0(data, "off") != 0, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	w->reg = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->reg, NULL, NULL);
	if (g_strcmp0(data, "spoilt") != 0)
		start(w, N_BOTS);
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
	g_object_unref(w->reg);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

/* pair: Ann leads, Bob is in */
static void
pair(
	World *w
){
	told(w, ANN, "/party invite Bob", "You asked Bob.");
	WAIT(bot_chat_contains(BOB, "Ann asks you into their party"));
	told(w, BOB, "/party join", "Bob joined the party");
	WAIT(n_members(ANN) == 1 && n_members(BOB) == 1);
}

/* ── who is in ───────────────────────────────────────────────────────── */

static void
test_members(
	World         *w,
	gconstpointer  data
){
	(void)data;
	/* nobody is in one, and nobody has asked */
	told(w, ANN, "/party", "You are in no party");
	told(w, ANN, "/party mark", "You are in no party");
	told(w, BOB, "/party join", "Nobody has asked you");
	told(w, ANN, "/p hello", "in no party");
	told(w, ANN, "/party invite Ann", "no other player of that name");
	told(w, ANN, "/party invite Nobody", "no other player of that name");
	g_assert_cmpuint(ANN->party_packets, ==, 0);

	pair(w);
	told(w, BOB, "/party", "Ann (leads), Bob");
	told(w, BOB, "/party join", "You are in a party");
	/* an invitation is good once */
	told(w, BOB, "/party leave", "Bob left the party");
	WAIT(!BOB->party_in && n_members(ANN) == 0);
	told(w, BOB, "/party join", "Nobody has asked you");

	/* only the leader asks, puts out and allows fighting */
	pair(w);
	told(w, BOB, "/party invite Cat", "Only who leads");
	told(w, BOB, "/party kick Ann", "Only who leads");
	told(w, BOB, "/party fire on", "Only who leads");
	told(w, ANN, "/party kick Ann", "Nobody else in the party");
	told(w, ANN, "/party kick Cat", "Nobody else in the party");
	told(w, CAT, "/party invite Bob", "is in a party already");

	/* full at three, also for who was asked while there was room */
	told(w, ANN, "/party invite Cat", "You asked Cat.");
	told(w, ANN, "/party invite Dan", "You asked Dan.");
	told(w, CAT, "/party join", "Cat joined");
	told(w, DAN, "/party join", "The party is full");
	told(w, ANN, "/party invite Dan", "The party is full");

	/* the leader leaves: the next in line leads */
	told(w, ANN, "/party leave", "Ann left the party");
	WAIT(!ANN->party_in && n_members(BOB) == 1);
	told(w, CAT, "/party", "Bob (leads), Cat");
	told(w, BOB, "/party kick cat", "is no longer in the party");
	WAIT(bot_chat_contains(CAT, "You are no longer in the party") && !CAT->party_in);

	/* one alone is no party */
	WAIT(!BOB->party_in);
	told(w, BOB, "/party", "You are in no party");
	/* asking starts none; two who ask each other end up in one */
	told(w, BOB, "/party invite Dan", "You asked Dan.");
	told(w, BOB, "/party", "You are in no party");
	told(w, DAN, "/party invite Bob", "You asked Bob.");
	told(w, BOB, "/party join", "Bob joined the party");
	told(w, DAN, "/party", "Dan (leads), Bob");
	told(w, DAN, "/party join", "You are in a party");
	told(w, DAN, "/party leave", "Dan left the party");
	WAIT(bot_chat_contains(BOB, "The party is over"));
	/* Regression (0.74): a stranger who asks just after a friend is not joined unseen */
	told(w, ANN, "/party invite Bob", "You asked Bob.");
	told(w, CAT, "/party invite Bob", "You asked Bob.");
	told(w, BOB, "/party join", "More than one has asked you");
	told(w, BOB, "/party join Ann", "has not asked you, or somebody else has since");
	told(w, BOB, "/party", "You are in no party");
	told(w, ANN, "/party invite Bob", "You asked Bob.");
	told(w, BOB, "/party join ann", "Bob joined the party");
	told(w, BOB, "/party leave", "Bob left the party");
	/* who asked and now follows another cannot let anybody in */
	told(w, BOB, "/party invite Dan", "You asked Dan.");
	pair(w);
	told(w, DAN, "/party join", "Nobody has asked you");
	told(w, BOB, "/party leave", "Bob left the party");
	/* nor who has gone */
	told(w, CAT, "/party invite Dan", "You asked Dan.");
	g_clear_pointer(&w->bots[2], bot_free);
	pump_all(w, 100);
	told(w, DAN, "/party join", "Nobody has asked you");
	told(w, BOB, "/party what", "You are in no party");
	pair(w);
	told(w, BOB, "/party what", "usage: /party");
	told(w, BOB, "/party kick", "usage: /party");
}

/* what they hear of each other: place, health, coming and going, chat */
static void
test_heard(
	World         *w,
	gconstpointer  data
){
	gdouble pos[3];
	gdouble health = 0.0;
	gdouble x = ANN->spawn[0] + 6.0;
	guint before;

	(void)data;
	pair(w);
	bot_send(BOB, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x, 65.0, BOB->spawn[2], 0.0, 0.0, TRUE));
	WAIT(member(ANN, "Bob", pos, &health, NULL) && fabs(pos[0] - x) < 0.5);
	g_assert_cmpfloat(health, ==, 20.0);
	g_assert_false(member(ANN, "Ann", NULL, NULL, NULL));

	/* chat stays inside */
	g_ptr_array_set_size(CAT->chat, 0);
	told(w, ANN, "/p over here", "[party] <Ann> over here");
	WAIT(bot_chat_contains(BOB, "[party] <Ann> over here"));
	told(w, ANN, "/p don't go in # yet", "<Ann> don't go in # yet");
	/* a line is one line: nobody's words can be made up in it */
	told(w, CAT, "hi\n[party] <Bob> come", "<Cat> hi [party] <Bob> come");
	told(w, CAT, "/party", "You are in no party");
	g_assert_false(bot_chat_contains(CAT, "over here"));
	g_assert_cmpuint(CAT->party_packets, ==, 0);

	/* away, and back without a word: a party outlives a visit */
	g_clear_pointer(&w->bots[1], bot_free);
	WAIT(n_members(ANN) == 1 && !here(ANN, "Bob"));
	told(w, ANN, "/party", "Bob (away)");
	w->bots[1] = bot_join(w->server, "Bob");
	WAIT(BOB->party_in && here(ANN, "Bob") && here(BOB, "Ann"));

	/* twice a second, not at every tick */
	before = ANN->party_packets;
	pump_all(w, 500);
	g_assert_cmpuint(ANN->party_packets - before, <=, 8);
}

/* ── markers ─────────────────────────────────────────────────────────── */

static void
test_markers(
	World         *w,
	gconstpointer  data
){
	static const gchar *const nowhere[] = { "/party mark nan 65 0", "/party mark 0 65 inf", "/party mark 1e300 65 0",
	                                        "/party mark 0 100000 0", "/party mark 0 -100000 0", "/party mark 0 65 1e12" };
	const gchar *label;
	const gchar *by;
	guint number;
	gdouble at[3];
	guint i;

	(void)data;
	pair(w);
	told(w, BOB, "/party mark 10 70 -20.5 Oil well", "Bob marked Oil well at 10 70");
	WAIT(n_markers(ANN) == 1 && n_markers(BOB) == 1);
	g_variant_get_child(ANN->party_markers, 0, "(u&s&sddd)", &number, &label, &by, &at[0], &at[1], &at[2]);
	g_assert_cmpuint(number, ==, 1);
	g_assert_cmpstr(label, ==, "Oil well");
	g_assert_cmpstr(by, ==, "Bob");
	g_assert_cmpfloat(at[2], ==, -20.5);

	/* without numbers: where they stand; two numbers are a name */
	told(w, ANN, "/party mark", "Ann marked Marker 2");
	told(w, ANN, "/party mark 7 8", "marked 7 8 at");
	WAIT(n_markers(ANN) == 3);

	/* what is not in the world is refused */
	for (i = 0; i < G_N_ELEMENTS(nowhere); i++)
		told(w, ANN, nowhere[i], "That is not in the world");
	g_assert_cmpuint(n_markers(ANN), ==, 3);

	/* a number is free again when its marker goes */
	told(w, ANN, "/party unmark 9", "no such marker");
	told(w, ANN, "/party unmark 1", "Gone.");
	told(w, ANN, "/party mark 1 65 1", "marked Marker 1");
	told(w, ANN, "/party unmark all", "Gone.");
	WAIT(n_markers(BOB) == 0);

	/* names are cut and cleaned; quotes and all survive the file (test_restart) */
	told(w, ANN, "/party mark 1 65 1 a\tname\xc3\xa9 that is far too long to be shown", "marked");
	WAIT(n_markers(BOB) == 1);
	g_variant_get_child(BOB->party_markers, 0, "(u&s&sddd)", NULL, &label, NULL, NULL, NULL, NULL);
	g_assert_cmpuint(strlen(label), <=, 24);
	g_assert_true(g_str_is_ascii(label));

	/* sixteen; then the oldest makes room */
	for (i = 0; i < 17; i++)
	{
		g_autofree gchar *line = g_strdup_printf("/party mark %u 65 0 m%u", i, i);
		g_autofree gchar *reply = g_strdup_printf("marked m%u at", i);

		told(w, ANN, line, reply);
	}
	WAIT(n_markers(BOB) == 16);
	g_variant_get_child(BOB->party_markers, 0, "(u&s&sddd)", NULL, &label, NULL, NULL, NULL, NULL);
	g_assert_cmpstr(label, ==, "m1");
}

/* ── friends ─────────────────────────────────────────────────────────── */

/* face: Ann stands three blocks south of Bob and looks at him */
static void
face(
	World *w
){
	gdouble x = ANN->spawn[0];
	gdouble z = ANN->spawn[2];

	bot_send(BOB, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x, 65.0, z - 1.5, 0.0, 0.0, TRUE));
	bot_send(ANN, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", x, 65.0, z + 1.5, 0.0, -10.0, TRUE));
	pump_all(w, 60);
}

static void
hit(
	World *w
){
	guint i;

	for (i = 0; i < 4; i++)
	{
		face(w);
		bot_send(ANN, craft_packet_new_printf(CRAFT_PACKET_ATTACK, "(u)", BOB->id));
		pump_all(w, 60);
	}
}

static void
shoot(
	World   *w,
	gdouble  pitch
){
	guint i;

	for (i = 0; i < 4; i++)
	{
		face(w);
		bot_send(ANN, craft_packet_new_printf(CRAFT_PACKET_SHOOT, "(ddd)", 0.0, pitch, 1.0));
		pump_all(w, 100);
	}
}

static void
test_friends(
	World         *w,
	gconstpointer  data
){
	guint16 pistol = craft_item_registry_lookup(w->items, "pistol");
	guint i;

	(void)data;
	g_assert_cmpuint(pistol, !=, CRAFT_ITEM_NONE);
	say(ANN, "/give Ann round_9mm_fmj 30");
	say(ANN, "/give Ann pistol 1");
	WAIT(bot_count(ANN, pistol) == 1);
	for (i = 0; i < 9 && ANN->inv[i].item != pistol; i++)
		;
	g_assert_cmpuint(i, <, 9);
	bot_send(ANN, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	bot_send(ANN, craft_packet_new_printf(CRAFT_PACKET_RELOAD, "()"));
	WAIT(craft_gun_data_count(ANN->inv[i].data) > 0);

	/* the other two out of the line of fire */
	bot_send(CAT, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", CAT->spawn[0] + 8.0, 65.0, CAT->spawn[2], 0.0, 0.0, TRUE));
	bot_send(DAN, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", DAN->spawn[0] - 8.0, 65.0, DAN->spawn[2], 0.0, 0.0, TRUE));

	/* friends: neither fists nor bullets */
	pair(w);
	shoot(w, -10.0);
	g_assert_cmpuint(craft_gun_data_count(ANN->inv[i].data), <, 15);
	g_assert_cmpfloat(BOB->health, ==, 20.0);
	/* the last slot is empty: fists */
	bot_send(ANN, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", 8u));
	hit(w);
	g_assert_cmpfloat(BOB->health, ==, 20.0);

	/* the leader lets them fight */
	told(w, ANN, "/party fire on", "can hurt each other now");
	hit(w);
	WAIT(BOB->health < 20.0);
	told(w, ANN, "/party fire off", "can't hurt each other now");

	/* nor does what bursts beside them: an explosive arrow at Bob's feet */
	{
		guint16 bow = craft_item_registry_lookup(w->items, "longbow");
		gdouble was;
		guint k;

		say(ANN, "/give Ann longbow 1");
		say(ANN, "/give Ann explosive_arrow 8");
		WAIT(bot_count(ANN, bow) == 1);
		for (k = 0; k < 9 && ANN->inv[k].item != bow; k++)
			;
		g_assert_cmpuint(k, <, 9);
		bot_send(ANN, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", k));
		pump_all(w, 60);
		was = BOB->health;
		BOB->explosions = 0;
		shoot(w, -40.0);
		WAIT(BOB->explosions > 0);
		pump_all(w, 60);
		g_assert_cmpfloat(BOB->health, >=, was);
		/* whoever shot it is not spared */
		g_assert_cmpfloat(ANN->health, <, 20.0);
	}

	/* no longer of one party: bullets hurt */
	told(w, BOB, "/party leave", "Bob left the party");
	{
		gdouble was = BOB->health;

		bot_send(ANN, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
		pump_all(w, 60);
		shoot(w, -10.0);
		WAIT(BOB->health < was || BOB->dead);
	}
}

/* ── the file ────────────────────────────────────────────────────────── */

static void
test_restart(
	World         *w,
	gconstpointer  data
){
	const gchar *label;
	gdouble at[3];

	(void)data;
	pair(w);
	told(w, ANN, "/party fire on", "can hurt");
	told(w, BOB, "/party mark 10 70 -20.5 \"say \\\"hi\\\": \\\\o/ #1\"", "Bob marked");
	stop(w);
	start(w, 2);
	WAIT(n_members(ANN) == 1 && n_markers(BOB) == 1);
	g_variant_get_child(BOB->party_markers, 0, "(u&s&sddd)", NULL, &label, NULL, &at[0], &at[1], &at[2]);
	g_assert_cmpstr(label, ==, "say \"hi\": \\o/ #1");
	g_assert_cmpfloat(at[0], ==, 10.0);
	g_assert_cmpfloat(at[2], ==, -20.5);
	told(w, BOB, "/party", "They can hurt each other");
	told(w, BOB, "/party", "Ann (leads), Bob");
	/* and none left: an empty file loads as well */
	told(w, ANN, "/party leave", "Ann left");
	told(w, BOB, "/party", "You are in no party");
	stop(w);
	start(w, 1);
	told(w, ANN, "/party", "You are in no party");
}

/* a file someone spoilt: what is right in it is kept */
static void
test_spoilt(
	World         *w,
	gconstpointer  data
){
	static const gchar text[] =
		"parties:\n"
		"  - nonsense\n"
		"  - { fire: 7, members: nobody }\n"
		"  - { members: [] }\n"
		"  - { members: [\"../../etc\", \"a b\", \"\"] }\n"
		"  - fire: false\n"
		"    members: [\"Ann\", \"Bob\", \"ann\"]\n"
		"    markers:\n"
		"      - { number: 3, label: \"Good\", by: \"Ann\", pos: [1, 65, 2] }\n"
		"      - { number: 3, label: \"Again\", by: \"Ann\", pos: [1, 65, 2] }\n"
		"      - { number: 0, label: \"Zero\", by: \"Ann\", pos: [1, 65, 2] }\n"
		"      - { number: 999, label: \"Big\", by: \"Ann\", pos: [1, 65, 2] }\n"
		"      - { number: 4, label: \"Short\", by: \"Ann\", pos: [1, 65] }\n"
		"      - { number: 5, label: \"Far\", by: \"Ann\", pos: [1.0e300, 65, 2] }\n"
		"      - { number: 6, by: \"Ann\", pos: [1, 65, 2] }\n"
		"      - 12\n"
		"  - { members: [\"Bob\", \"Cat\"] }\n";
	g_autofree gchar *path = g_build_filename(w->dir, "parties.yaml", NULL);
	const gchar *label;

	(void)data;
	/* a world to put it in */
	start(w, 1);
	stop(w);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	start(w, 3);
	WAIT(n_members(ANN) == 1 && n_markers(ANN) == 1);
	g_variant_get_child(ANN->party_markers, 0, "(u&s&sddd)", NULL, &label, NULL, NULL, NULL, NULL);
	g_assert_cmpstr(label, ==, "Good");
	told(w, BOB, "/party", "Ann (leads), Bob");
	/* Bob is in the first only, and Cat alone is no party */
	told(w, CAT, "/party", "You are in no party");
}

static void
test_off(
	World         *w,
	gconstpointer  data
){
	(void)data;
	told(w, ANN, "/party invite Bob", "Parties are off");
	told(w, ANN, "/p hello", "in no party");
	g_assert_cmpuint(ANN->party_packets, ==, 0);
}

/* ── the tick's times ────────────────────────────────────────────────── */

static void
test_tick_command(
	World         *w,
	gconstpointer  data
){
	(void)data;
	told(w, ANN, "/tick", "ms on average");
	told(w, ANN, "/tick reset", "Measuring from now on");
	told(w, BOB, "/tick", "perator");
}

/* (0.97) what only two notice: who rides sits, facing as the seat does; who
 * is in bed waits for the rest; and an operator can send one to another */
static void
test_together(
	World         *w,
	gconstpointer  data
){
	guint i;

	(void)data;
	told(w, ANN, "/tp Bob 20 65 20", "Bob is at 20 65 20");
	told(w, ANN, "/tp Bob Nobody", "no such player");
	told(w, ANN, "/tp Bob Ann", "Bob is at");

	/* the dead are not seen standing over what they left (0.97) */
	pump_all(w, 300);
	{
		guint gone = ANN->mates_gone;

		told(w, ANN, "/kill Nobody", "no such player");
		told(w, ANN, "/kill Bob", "killed Bob");
		g_assert_cmpfloat(ANN->health, >, 0.0);
		WAIT(ANN->mates_gone == gone + 1);
		bot_send(BOB, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
		WAIT(BOB->health > 0.0);
		/* and is seen again */
		told(w, ANN, "/tp Bob Ann", "Bob is at");
		ANN->mate_id = 0;
		bot_send(BOB, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", ANN->spawn[0] + 1.0, 65.0, ANN->spawn[2], 0.0, 0.0, TRUE));
		WAIT(ANN->mate_id == BOB->id);
	}

	/* Cat and Dan leave: the night is for two */
	g_clear_pointer(&w->bots[2], bot_free);
	g_clear_pointer(&w->bots[3], bot_free);
	pump_all(w, 300);

	say(ANN, "/summon atv");
	pump_all(w, 400);
	say(ANN, "/ride atv");
	WAIT(ANN->mount_id != 0);
	for (i = 0; i < 5; i++)
		bot_send(ANN, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", ANN->mount_id, ANN->mount_pos[0], ANN->mount_pos[1],
		                                      ANN->mount_pos[2] - 0.2 * (gdouble)(i + 1), 0.0, 0.0));
	WAIT(BOB->mate_id == ANN->id && BOB->mate_seated);
	bot_send(ANN, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0u));
	WAIT(!BOB->mate_seated);

	{
		gint x = (gint)floor(BOB->spawn[0]);
		gint z = (gint)floor(BOB->spawn[2]);
		g_autofree gchar *bed = g_strdup_printf("/fill %d 65 %d %d 65 %d bed", x + 1, z + 1, x + 1, z + 1);
		g_autofree gchar *go = g_strdup_printf("/tp Bob %d 65 %d", x, z);

		say(ANN, bed);
		say(ANN, go);
		say(ANN, "/time set 15000");
		pump_all(w, 400);
		bot_send(BOB, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x + 1, 65, z + 1));
		WAIT(bot_chat_contains(ANN, "Bob is in bed (1 of 2)."));
		g_assert_false(bot_chat_contains(BOB, "Good morning"));
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/party/members", World, NULL, setup, test_members, teardown);
	g_test_add("/party/heard", World, NULL, setup, test_heard, teardown);
	g_test_add("/party/markers", World, NULL, setup, test_markers, teardown);
	g_test_add("/party/friends", World, NULL, setup, test_friends, teardown);
	g_test_add("/party/together", World, NULL, setup, test_together, teardown);
	g_test_add("/party/restart", World, NULL, setup, test_restart, teardown);
	g_test_add("/party/spoilt", World, "spoilt", setup, test_spoilt, teardown);
	g_test_add("/party/off", World, "off", setup, test_off, teardown);
	g_test_add("/party/tick-command", World, NULL, setup, test_tick_command, teardown);
	return g_test_run();
}
