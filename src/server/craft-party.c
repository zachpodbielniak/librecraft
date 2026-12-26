/* craft-party.c - parties (0.72): players who play together
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A party is up to server.party.max_size players. They see each other's
 * place and health and the markers any of them puts down (PARTY, twice a
 * second), talk among themselves (/p) and, unless the leader says so, do
 * not hurt each other. Parties outlive their members' visits and the
 * server (parties.yaml, world format 37). They are not the tech tree's
 * teams (/team), which share research and nothing else.
 *
 * Everything here runs on the global tick: commands, the packets, saving.
 * What region threads need, whether two players are of one party, is
 * CraftSession.party_id and party_fire, which only the global tick
 * writes, while the regions rest (craft_party_friends()).
 */

#include "librecraft.h"
#include "craft-server-private.h"

#include <yaml-glib.h>
#include <math.h>
#include <string.h>

#define PARTIES_YAML   "parties.yaml"
#define MAX_PARTIES    (1024)
#define MAX_MARKERS    (16)
#define MAX_INVITES    (4096)
#define HARD_MAX_SIZE  (32)
#define LABEL_MAX      (24)
#define INVITE_SECONDS (300)
#define SWEEP_EVERY    (200)     /* ... and between two looks for old invitations */
#define TELL_EVERY     (10)      /* global ticks between two PARTYs */

typedef struct
{
	gchar   *label;
	gchar   *by;
	guint    number;             /* 1-16: what /party unmark takes */
	gdouble  pos[3];
} Marker;

typedef struct
{
	guint      id;
	GPtrArray *members;          /* (element-type utf8) names; the first leads */
	GPtrArray *markers;          /* (element-type Marker) */
	gboolean   fire;             /* they can hurt each other */
} Party;

typedef struct
{
	gchar *by;                   /* who asks: their party, or the one it starts */
	gint64 until;
	gboolean ambiguous; /* it took the place of another's */
} Invite;

struct _CraftParties
{
	GPtrArray  *all;             /* (element-type Party) */
	GHashTable *of;              /* lower-case name → Party (not owned) */
	GHashTable *invites;         /* lower-case name → Invite */
	guint       next;
	guint       ticks;
};

static void
marker_free(
	gpointer data
){
	Marker *m = data;

	g_free(m->label);
	g_free(m->by);
	g_free(m);
}

static void
invite_free(
	gpointer data
){
	Invite *in = data;

	g_free(in->by);
	g_free(in);
}

static gboolean
invite_is_over(
	gpointer key,
	gpointer value,
	gpointer user_data
){
	(void)key;
	return ((Invite *)value)->until < *(const gint64 *)user_data;
}

static void
party_free(
	gpointer data
){
	Party *p = data;

	g_ptr_array_unref(p->members);
	g_ptr_array_unref(p->markers);
	g_free(p);
}

/**
 * craft_party_init: (skip)
 * @self: the server
 */
void
craft_party_init(
	CraftServer *self
){
	CraftParties *ps = g_new0(CraftParties, 1);

	ps->all = g_ptr_array_new_with_free_func(party_free);
	ps->of = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	ps->invites = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, invite_free);
	ps->next = 1;
	self->parties = ps;
}

/**
 * craft_party_free: (skip)
 * @self: the server
 */
void
craft_party_free(
	CraftServer *self
){
	CraftParties *ps = self->parties;

	if (ps == NULL)
		return;
	g_hash_table_unref(ps->of);
	g_hash_table_unref(ps->invites);
	g_ptr_array_unref(ps->all);
	g_free(ps);
	self->parties = NULL;
}

/* ── who is in what ──────────────────────────────────────────────────── */

static Party *
party_of(
	CraftParties *ps,
	const gchar  *name
){
	g_autofree gchar *low = g_ascii_strdown(name, -1);

	return g_hash_table_lookup(ps->of, low);
}

static Party *
party_by_id(
	CraftParties *ps,
	guint         id
){
	guint i;

	for (i = 0; i < ps->all->len; i++)
		if (((Party *)g_ptr_array_index(ps->all, i))->id == id)
			return g_ptr_array_index(ps->all, i);
	return NULL;
}

static CraftSession *
online(
	CraftServer *self,
	const gchar *name
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (g_ascii_strcasecmp(((CraftSession *)v)->name, name) == 0)
			return v;
	return NULL;
}

/* refresh: what the region threads read of @s's party */
static void
refresh(
	CraftServer  *self,
	CraftSession *s
){
	Party *p = party_of(self->parties, s->name);

	s->party_id = (p != NULL) ? p->id : 0;
	s->party_fire = p != NULL && p->fire;
	s->party_dirty = TRUE;
}

static void
refresh_name(
	CraftServer *self,
	const gchar *name
){
	CraftSession *s = online(self, name);

	if (s != NULL)
		refresh(self, s);
}

/* tell: a line to every member online */
static void
tell(
	CraftServer *self,
	Party       *p,
	const gchar *line
){
	guint i;

	for (i = 0; i < p->members->len; i++)
	{
		CraftSession *s = online(self, g_ptr_array_index(p->members, i));

		if (s != NULL)
			craft_server_reply(self, s, line);
	}
}

static Party *
party_new(
	CraftParties *ps
){
	Party *p = g_new0(Party, 1);

	p->id = ps->next++;
	p->members = g_ptr_array_new_with_free_func(g_free);
	p->markers = g_ptr_array_new_with_free_func(marker_free);
	g_ptr_array_add(ps->all, p);
	return p;
}

static void
add_member(
	CraftParties *ps,
	Party        *p,
	const gchar  *name
){
	g_ptr_array_add(p->members, g_strdup(name));
	g_hash_table_insert(ps->of, g_ascii_strdown(name, -1), p);
}

/* remove_member: @name leaves @p; the next in line leads when the leader
 * left. One alone is no party: it ends, and @p with it. */
static void
remove_member(
	CraftServer *self,
	Party       *p,
	const gchar *name
){
	CraftParties *ps = self->parties;
	g_autofree gchar *low = g_ascii_strdown(name, -1);
	gboolean led = FALSE;
	guint i;

	g_hash_table_remove(ps->of, low);
	for (i = 0; i < p->members->len; i++)
		if (g_ascii_strcasecmp(g_ptr_array_index(p->members, i), low) == 0)
		{
			g_ptr_array_remove_index(p->members, i);
			led = i == 0;
			break;
		}
	refresh_name(self, low);
	if (online(self, low) != NULL)
		craft_train_base_party_changed(self, online(self, low), FALSE);
	if (p->members->len == 1)
	{
		g_autofree gchar *last = g_ascii_strdown(g_ptr_array_index(p->members, 0), -1);

		tell(self, p, "The party is over: you are the last of it");
		g_hash_table_remove(ps->of, last);
		g_ptr_array_set_size(p->members, 0);
		refresh_name(self, last);
		/* (told once it is over: they wake on a train of their own) */
		if (led && online(self, last) != NULL)
			craft_train_base_party_changed(self, online(self, last), FALSE);
	}
	/* the leader's train was everyone's: they live on the next one's now */
	for (i = 0; led && i < p->members->len; i++)
		if (online(self, g_ptr_array_index(p->members, i)) != NULL)
			craft_train_base_party_changed(self, online(self, g_ptr_array_index(p->members, i)), FALSE);
	if (p->members->len == 0)
		g_ptr_array_remove(ps->all, p);
}

/**
 * craft_party_id_of: (skip)
 * @self: the server
 * @name: (nullable): a player, here or not
 *
 * For the global tick.
 *
 * Returns: their party's number, 0 for none
 */
guint
craft_party_id_of(
	CraftServer *self,
	const gchar *name
){
	Party *p = (self->parties != NULL && name != NULL) ? party_of(self->parties, name) : NULL;

	return (p != NULL) ? p->id : 0;
}

/**
 * craft_party_leader_of: (skip)
 * @self: the server
 * @name: a player
 *
 * For the global tick.
 *
 * Returns: (transfer none) (nullable): who leads their party
 */
const gchar *
craft_party_leader_of(
	CraftServer *self,
	const gchar *name
){
	Party *p = (self->parties != NULL) ? party_of(self->parties, name) : NULL;

	return (p != NULL && p->members->len > 0) ? g_ptr_array_index(p->members, 0) : NULL;
}

/**
 * craft_party_friends: (skip)
 * @a: a player
 * @b: another
 *
 * For region threads.
 *
 * Returns: whether they are of one party that does not fight itself
 */
gboolean
craft_party_friends(
	const CraftSession *a,
	const CraftSession *b
){
	return a->party_id != 0 && a->party_id == b->party_id && !a->party_fire;
}

/**
 * craft_party_player_joined: (skip)
 * @self: the server
 * @s: a player who came in
 */
void
craft_party_player_joined(
	CraftServer  *self,
	CraftSession *s
){
	refresh(self, s);
	/* nothing to tell a player without one: their client starts empty */
	s->party_dirty = s->party_id != 0;
}

/* ── PARTY ───────────────────────────────────────────────────────────── */

static void
send_to(
	CraftServer  *self,
	CraftSession *s,
	Party        *p
){
	GVariantBuilder members;
	GVariantBuilder markers;
	guint i;

	g_variant_builder_init(&members, G_VARIANT_TYPE("a(sdddddb)"));
	g_variant_builder_init(&markers, G_VARIANT_TYPE("a(ussddd)"));
	for (i = 0; p != NULL && i < p->members->len; i++)
	{
		const gchar *name = g_ptr_array_index(p->members, i);
		CraftSession *o = online(self, name);

		if (o == s)
			continue;
		if (o != NULL)
			g_variant_builder_add(&members, "(sdddddb)", o->name, o->pos[0], o->pos[1], o->pos[2], o->dead ? 0.0 : o->health,
			                      o->yaw, TRUE);
		else
			g_variant_builder_add(&members, "(sdddddb)", name, 0.0, 0.0, 0.0, 0.0, 0.0, FALSE);
	}
	for (i = 0; p != NULL && i < p->markers->len; i++)
	{
		Marker *m = g_ptr_array_index(p->markers, i);

		g_variant_builder_add(&markers, "(ussddd)", m->number, m->label, m->by, m->pos[0], m->pos[1], m->pos[2]);
	}
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_PARTY, "(ba(sdddddb)a(ussddd))", p != NULL, &members, &markers));
	s->party_dirty = FALSE;
}

/**
 * craft_party_global_tick: (skip)
 * @self: the server
 *
 * Every half second each player in a party hears of the others; who has
 * just left one hears that once.
 */
void
craft_party_global_tick(
	CraftServer *self
){
	CraftParties *ps = self->parties;
	GHashTableIter iter;
	gpointer v;
	gboolean all;

	if (ps == NULL || self->sessions == NULL)
		return;
	all = ++ps->ticks % TELL_EVERY == 0;
	/* Fix: CWE-770 -- invitations nobody answered go */
	if (ps->ticks % SWEEP_EVERY == 0)
	{
		gint64 now = g_get_monotonic_time();

		g_hash_table_foreach_remove(ps->invites, invite_is_over, &now);
	}
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;

		if (s->party_dirty || (all && s->party_id != 0))
			send_to(self, s, party_by_id(ps, s->party_id));
	}
}

/* ── /party ──────────────────────────────────────────────────────────── */

/* clean_label: @text as a marker's name: printable ASCII, 24 at most */
static gchar *
clean_label(
	const gchar *text
){
	GString *out = g_string_new(NULL);
	const gchar *p;

	for (p = text; *p != '\0' && out->len < LABEL_MAX; p++)
		if (g_ascii_isprint(*p))
			g_string_append_c(out, *p);
	g_strstrip(out->str);
	out->len = strlen(out->str);
	return g_string_free(out, FALSE);
}

/* mark: a marker of @s's, at @pos; the reply */
static gchar *
mark(
	CraftServer   *self,
	CraftSession  *s,
	Party         *p,
	const gdouble *pos,
	const gchar   *label
){
	g_autofree gchar *clean = clean_label(label);
	gboolean used[MAX_MARKERS + 1] = { FALSE };
	g_autofree gchar *line = NULL;
	Marker *m;
	guint n;
	guint i;

	/* Fix: CWE-1284 -- coordinates come from the client: numbers, inside the world */
	if (!isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2]) || pos[1] < self->level->min_y ||
	    pos[1] > self->level->max_y + 1 || !craft_dimension_in_border(self->level->border, pos[0], pos[2]))
		return g_strdup("That is not in the world.");
	/* the oldest makes room */
	if (p->markers->len >= MAX_MARKERS)
		g_ptr_array_remove_index(p->markers, 0);
	for (i = 0; i < p->markers->len; i++)
		used[((Marker *)g_ptr_array_index(p->markers, i))->number] = TRUE;
	for (n = 1; n < MAX_MARKERS && used[n]; n++)
		;
	m = g_new0(Marker, 1);
	m->number = n;
	m->by = g_strdup(s->name);
	m->label = (*clean != '\0') ? g_strdup(clean) : g_strdup_printf("Marker %u", n);
	memcpy(m->pos, pos, sizeof(m->pos));
	g_ptr_array_add(p->markers, m);
	for (i = 0; i < p->members->len; i++)
		refresh_name(self, g_ptr_array_index(p->members, i));
	line = g_strdup_printf("%s marked %s at %.0f %.0f %.0f", s->name, m->label, pos[0], pos[1], pos[2]);
	tell(self, p, line);
	return NULL;
}

static gchar *
describe(
	CraftServer *self,
	Party       *p
){
	GString *out = g_string_new("Party: ");
	guint i;

	for (i = 0; i < p->members->len; i++)
	{
		const gchar *name = g_ptr_array_index(p->members, i);

		g_string_append_printf(out, "%s%s%s%s", i > 0 ? ", " : "", name, i == 0 ? " (leads)" : "",
		                       online(self, name) == NULL ? " (away)" : "");
	}
	g_string_append_printf(out, ". They %s hurt each other.", p->fire ? "can" : "can't");
	for (i = 0; i < p->markers->len; i++)
	{
		Marker *m = g_ptr_array_index(p->markers, i);

		g_string_append_printf(out, "\n %u. %s, %.0f %.0f %.0f (%s)", m->number, m->label, m->pos[0], m->pos[1], m->pos[2], m->by);
	}
	return g_string_free(out, FALSE);
}

/* invite: @s asks @who in */
static gchar *
invite(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *who
){
	CraftParties *ps = self->parties;
	guint max = (guint)craft_config_get_int(self->config, "server.party.max_size");
	Party *p = party_of(ps, s->name);
	CraftSession *o = online(self, who);
	g_autofree gchar *low = NULL;
	g_autofree gchar *line = NULL;
	Invite *in;

	if (o == NULL || o == s)
		return g_strdup("There is no other player of that name here.");
	if (party_of(ps, o->name) != NULL)
		return g_strdup_printf("%s is in a party already.", o->name);
	if (p != NULL && p->members->len >= MIN(max, HARD_MAX_SIZE))
		return g_strdup("The party is full.");
	/* Fix: CWE-770 -- parties and invitations are kept: bound them. A party
	 * begins when somebody joins: asking alone must not use one up */
	if ((p == NULL && ps->all->len >= MAX_PARTIES) || g_hash_table_size(ps->invites) >= MAX_INVITES)
		return g_strdup("There are too many parties.");
	in = g_new0(Invite, 1);
	in->by = g_strdup(s->name);
	in->until = g_get_monotonic_time() + INVITE_SECONDS * G_USEC_PER_SEC;
	low = g_ascii_strdown(o->name, -1);
	/* another's invitation goes: from here on they must say whose they take,
	 * or a stranger asking at the right moment would have them */
	{
		const Invite *was = g_hash_table_lookup(ps->invites, low);

		in->ambiguous = was != NULL && was->until >= g_get_monotonic_time() &&
		                (was->ambiguous || g_ascii_strcasecmp(was->by, in->by) != 0);
	}
	g_hash_table_replace(ps->invites, g_steal_pointer(&low), in);
	line = in->ambiguous ? g_strdup_printf("%s asks you into their party: /party join %s", s->name, s->name)
	                     : g_strdup_printf("%s asks you into their party: /party join", s->name);
	craft_server_reply(self, o, line);
	return g_strdup_printf("You asked %s.", o->name);
}

static gchar *
join(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *who
){
	CraftParties *ps = self->parties;
	guint max = (guint)craft_config_get_int(self->config, "server.party.max_size");
	g_autofree gchar *low = g_ascii_strdown(s->name, -1);
	g_autofree gchar *line = NULL;
	Invite *in = g_hash_table_lookup(ps->invites, low);
	CraftSession *by;
	Party *p;

	if (party_of(ps, s->name) != NULL)
		return g_strdup("You are in a party. /party leave first.");
	by = (in != NULL) ? online(self, in->by) : NULL;
	p = (in != NULL) ? party_of(ps, in->by) : NULL;
	/* who asked still leads theirs, or is here to start one */
	if (in == NULL || in->until < g_get_monotonic_time() || (p == NULL && by == NULL) ||
	    (p != NULL && g_ascii_strcasecmp(g_ptr_array_index(p->members, 0), in->by) != 0))
	{
		g_hash_table_remove(ps->invites, low);
		return g_strdup("Nobody has asked you.");
	}
	if (who != NULL && g_ascii_strcasecmp(who, in->by) != 0)
		return g_strdup_printf("%s has not asked you, or somebody else has since.", who);
	if (who == NULL && in->ambiguous)
		return g_strdup_printf("More than one has asked you. The last was %s: /party join %s", in->by, in->by);
	if (p != NULL && p->members->len >= MIN(max, HARD_MAX_SIZE))
		return g_strdup("The party is full.");
	if (p == NULL)
	{
		if (ps->all->len >= MAX_PARTIES)
			return g_strdup("There are too many parties.");
		p = party_new(ps);
		add_member(ps, p, by->name);
		refresh(self, by);
	}
	g_hash_table_remove(ps->invites, low);
	add_member(ps, p, s->name);
	refresh(self, s);
	craft_train_base_party_changed(self, s, TRUE);
	line = g_strdup_printf("%s joined the party", s->name);
	tell(self, p, line);
	return NULL;
}

/* place_of: "/party mark" alone is where they stand; three numbers first
 * are a place; the rest is its name */
static gchar *
command_mark(
	CraftServer   *self,
	CraftSession  *s,
	Party         *p,
	gint           argc,
	gchar        **argv
){
	gdouble pos[3];
	g_autofree gchar *label = NULL;
	gint from = 0;
	gint i;

	memcpy(pos, s->pos, sizeof(pos));
	for (i = 0; i < 3 && i < argc; i++)
	{
		gchar *end = NULL;
		gdouble v = g_ascii_strtod(argv[i], &end);

		if (end == argv[i] || *end != '\0')
			break;
		pos[i] = v;
	}
	if (i == 3)
		from = 3;
	else
		memcpy(pos, s->pos, sizeof(pos));
	label = (argc > from) ? g_strjoinv(" ", argv + from) : g_strdup("");
	return mark(self, s, p, pos, label);
}

/**
 * craft_party_command: (skip)
 * @self: the server
 * @s: the player
 * @argc: the arguments after /party
 * @argv: (array length=argc): them
 *
 * Global tick.
 *
 * Returns: (transfer full) (nullable): the reply
 */
gchar *
craft_party_command(
	CraftServer   *self,
	CraftSession  *s,
	gint           argc,
	gchar        **argv
){
	const gchar *what = argc > 0 ? argv[0] : "";
	CraftParties *ps = self->parties;
	Party *p;
	gboolean leads;

	if (!craft_config_get_boolean(self->config, "server.party.enabled"))
		return g_strdup("Parties are off on this server.");
	/* Fix: CWE-74 -- names go into parties.yaml */
	if (!craft_claim_name_is_valid(s->name))
		return g_strdup("Parties need a name of 1-16 letters, digits or _.");
	p = party_of(ps, s->name);
	leads = p != NULL && g_ascii_strcasecmp(g_ptr_array_index(p->members, 0), s->name) == 0;
	if (g_strcmp0(what, "invite") == 0 && argc == 2)
		return (p == NULL || leads) ? invite(self, s, argv[1]) : g_strdup("Only who leads the party asks others in.");
	if (g_strcmp0(what, "join") == 0)
		return join(self, s, argc > 1 ? argv[1] : NULL);
	if (p == NULL)
		return g_strdup("You are in no party. /party invite PLAYER starts one.");
	if (*what == '\0' || g_strcmp0(what, "list") == 0)
		return describe(self, p);
	if (g_strcmp0(what, "leave") == 0)
	{
		g_autofree gchar *line = g_strdup_printf("%s left the party", s->name);

		tell(self, p, line);
		remove_member(self, p, s->name);
		return NULL;
	}
	if (g_strcmp0(what, "mark") == 0)
		return command_mark(self, s, p, argc - 1, argv + 1);
	if (g_strcmp0(what, "unmark") == 0 && argc == 2)
	{
		guint64 n = g_ascii_strtoull(argv[1], NULL, 10);
		gboolean every = g_strcmp0(argv[1], "all") == 0;
		guint before = p->markers->len;
		guint i;

		for (i = p->markers->len; i > 0; i--)
			if (every || ((Marker *)g_ptr_array_index(p->markers, i - 1))->number == n)
				g_ptr_array_remove_index(p->markers, i - 1);
		for (i = 0; i < p->members->len; i++)
			refresh_name(self, g_ptr_array_index(p->members, i));
		return before == p->markers->len ? g_strdup("There is no such marker: /party lists them.") : g_strdup("Gone.");
	}
	if (g_strcmp0(what, "kick") == 0 && argc == 2)
	{
		g_autofree gchar *line = NULL;
		CraftSession *o = online(self, argv[1]);

		if (!leads)
			return g_strdup("Only who leads the party does that.");
		if (party_of(ps, argv[1]) != p || g_ascii_strcasecmp(argv[1], s->name) == 0)
			return g_strdup("Nobody else in the party is called that.");
		/* told first: with two of them @p ends here */
		line = g_strdup_printf("%s is no longer in the party", argv[1]);
		tell(self, p, line);
		remove_member(self, p, argv[1]);
		if (o != NULL)
			craft_server_reply(self, o, "You are no longer in the party.");
		return NULL;
	}
	if (g_strcmp0(what, "fire") == 0 && argc == 2 && (g_strcmp0(argv[1], "on") == 0 || g_strcmp0(argv[1], "off") == 0))
	{
		guint i;

		if (!leads)
			return g_strdup("Only who leads the party does that.");
		p->fire = g_strcmp0(argv[1], "on") == 0;
		for (i = 0; i < p->members->len; i++)
			refresh_name(self, g_ptr_array_index(p->members, i));
		tell(self, p, p->fire ? "The party can hurt each other now" : "The party can't hurt each other now");
		return NULL;
	}
	return g_strdup("usage: /party, /party invite PLAYER, join, leave, mark [X Y Z] [NAME], unmark N|all, kick PLAYER, fire on|off; /p TEXT");
}

/**
 * craft_party_say: (skip)
 * @self: the server
 * @s: a player
 * @text: what they say to their party
 *
 * Global tick.
 *
 * Returns: whether they are in one
 */
gboolean
craft_party_say(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *text
){
	Party *p = party_of(self->parties, s->name);
	g_autofree gchar *line = NULL;

	if (p == NULL)
		return FALSE;
	line = g_strdup_printf("[party] <%s> %s", s->name, text);
	tell(self, p, line);
	return TRUE;
}

/* ── parties.yaml (world format 37) ──────────────────────────────────── */

/**
 * craft_party_save: (skip)
 * @self: the server
 */
void
craft_party_save(
	CraftServer *self
){
	g_autofree gchar *path = NULL;
	g_autoptr(GString) out = NULL;
	g_autoptr(GError) error = NULL;
	guint i;
	guint k;

	if (self->world_dir == NULL || self->parties == NULL)
		return;
	path = g_build_filename(self->world_dir, PARTIES_YAML, NULL);
	out = g_string_new("# Parties (0.72): who plays together, the leader first, and their markers; written by the server.\nparties:\n");
	for (i = 0; i < self->parties->all->len; i++)
	{
		Party *p = g_ptr_array_index(self->parties->all, i);

		g_string_append_printf(out, "  - fire: %s\n    members: [", p->fire ? "true" : "false");
		for (k = 0; k < p->members->len; k++)
			g_string_append_printf(out, "%s\"%s\"", k > 0 ? ", " : "", (const gchar *)g_ptr_array_index(p->members, k));
		g_string_append(out, "]\n    markers:\n");
		for (k = 0; k < p->markers->len; k++)
		{
			Marker *m = g_ptr_array_index(p->markers, k);
			g_autofree gchar *label = g_strescape(m->label, NULL);
			gchar at[3][G_ASCII_DTOSTR_BUF_SIZE];
			guint c;

			for (c = 0; c < 3; c++)
				g_ascii_formatd(at[c], sizeof(at[c]), "%.1f", m->pos[c]);
			g_string_append_printf(out, "      - { number: %u, label: \"%s\", by: \"%s\", pos: [%s, %s, %s] }\n", m->number, label,
			                       m->by, at[0], at[1], at[2]);
		}
		if (p->markers->len == 0)
			g_string_append(out, "      []\n");
	}
	if (self->parties->all->len == 0)
		g_string_append(out, "  []\n");
	if (!g_file_set_contents_full(path, out->str, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0644, &error))
		g_warning("could not save " PARTIES_YAML ": %s", error->message);
}

static YamlSequence *
list_in(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = (m != NULL && yaml_mapping_has_member(m, key)) ? yaml_mapping_get_member(m, key) : NULL;

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(n) : NULL;
}

static YamlMapping *
entry(
	YamlSequence *q,
	guint         i
){
	YamlNode *n = yaml_sequence_get_element(q, i);

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
}

/**
 * craft_party_load: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads parties.yaml. A damaged entry is left out; a player named twice
 * is in the first party only.
 *
 * Returns: whether the file, if there is one, is YAML
 */
gboolean
craft_party_load(
	CraftServer  *self,
	GError      **error
){
	CraftParties *ps = self->parties;
	g_autofree gchar *path = g_build_filename(self->world_dir, PARTIES_YAML, NULL);
	g_autoptr(YamlParser) parser = NULL;
	YamlNode *root;
	YamlSequence *list;
	guint i;
	guint k;

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, error))
		return FALSE;
	root = yaml_parser_get_root(parser);
	list = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ?
	       list_in(yaml_node_get_mapping(root), "parties") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && ps->all->len < MAX_PARTIES; i++)
	{
		YamlMapping *e = entry(list, i);
		YamlSequence *names = list_in(e, "members");
		YamlSequence *marks = list_in(e, "markers");
		gboolean used[MAX_MARKERS + 1] = { FALSE };
		Party *p;

		if (names == NULL)
			continue;
		p = party_new(ps);
		p->fire = yaml_mapping_has_member(e, "fire") && yaml_mapping_get_boolean_member(e, "fire");
		for (k = 0; k < yaml_sequence_get_length(names) && p->members->len < HARD_MAX_SIZE; k++)
		{
			const gchar *name = yaml_sequence_get_string_element(names, k);

			if (craft_claim_name_is_valid(name) && party_of(ps, name) == NULL)
				add_member(ps, p, name);
		}
		for (k = 0; marks != NULL && k < yaml_sequence_get_length(marks) && p->markers->len < MAX_MARKERS; k++)
		{
			YamlMapping *me = entry(marks, k);
			YamlSequence *pos = list_in(me, "pos");
			const gchar *label = (me != NULL && yaml_mapping_has_member(me, "label")) ? yaml_mapping_get_string_member(me, "label") : NULL;
			const gchar *by = (me != NULL && yaml_mapping_has_member(me, "by")) ? yaml_mapping_get_string_member(me, "by") : NULL;
			gint64 number = (me != NULL && yaml_mapping_has_member(me, "number")) ? yaml_mapping_get_int_member(me, "number") : 0;
			gdouble at[3];
			Marker *m;
			guint c;

			if (pos == NULL || yaml_sequence_get_length(pos) != 3 || label == NULL || !craft_claim_name_is_valid(by) ||
			    number < 1 || number > MAX_MARKERS || used[number])
				continue;
			for (c = 0; c < 3; c++)
				at[c] = yaml_sequence_get_double_element(pos, c);
			if (!isfinite(at[0]) || !isfinite(at[1]) || !isfinite(at[2]) ||
			    !craft_dimension_in_border(self->level->border, at[0], at[2]))
				continue;
			used[number] = TRUE;
			m = g_new0(Marker, 1);
			m->number = (guint)number;
			m->label = clean_label(label);
			m->by = g_strdup(by);
			memcpy(m->pos, at, sizeof(at));
			g_ptr_array_add(p->markers, m);
		}
		/* one alone is no party */
		if (p->members->len < 2)
		{
			if (p->members->len == 1)
			{
				g_autofree gchar *low = g_ascii_strdown(g_ptr_array_index(p->members, 0), -1);

				g_hash_table_remove(ps->of, low);
			}
			g_ptr_array_remove(ps->all, p);
		}
	}
	return TRUE;
}

/**
 * craft_party_places: (skip)
 * @self: the server
 *
 * For the portal's map: every party's members and markers. Global tick.
 *
 * Returns: (transfer full) (element-type CraftPortalPlace): them
 */
GPtrArray *
craft_party_places(
	CraftServer *self
){
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)craft_portal_place_free);
	guint i;
	guint k;

	for (i = 0; self->parties != NULL && i < self->parties->all->len; i++)
	{
		Party *p = g_ptr_array_index(self->parties->all, i);

		for (k = 0; k < p->members->len; k++)
		{
			CraftSession *o = online(self, g_ptr_array_index(p->members, k));
			CraftPortalPlace *pl = g_new0(CraftPortalPlace, 1);

			pl->party = p->id;
			pl->member = g_strdup(g_ptr_array_index(p->members, k));
			pl->here = o != NULL;
			if (o != NULL)
				memcpy(pl->pos, o->pos, sizeof(pl->pos));
			g_ptr_array_add(out, pl);
		}
		for (k = 0; k < p->markers->len; k++)
		{
			Marker *m = g_ptr_array_index(p->markers, k);
			CraftPortalPlace *pl = g_new0(CraftPortalPlace, 1);

			pl->party = p->id;
			pl->label = g_strdup(m->label);
			pl->here = TRUE;
			memcpy(pl->pos, m->pos, sizeof(pl->pos));
			g_ptr_array_add(out, pl);
		}
	}
	return out;
}
