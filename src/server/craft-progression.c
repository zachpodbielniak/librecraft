/* craft-progression.c - research, teams, stats and the orbit record (0.44)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The tech tree is data/research.yaml (CraftResearchTable).  A world's
 * progression mode is off (everything can be made), player (each player
 * researches alone) or team (a team shares what any member researches).
 * What a subject (a player, or a team) has researched is a byte per node.
 *
 * Threads: research completes on a region thread (a research desk's
 * tick), crafting checks happen on region threads, commands and saving on
 * the global tick, and the portal reads from the web thread, so all of
 * the state here is under one mutex (progress->lock).  Players hear of a
 * change through RESEARCH packets sent by the global tick
 * (craft_progression_sync) and an announcement in chat.
 *
 * progression.yaml in the world keeps the mode, every subject's research,
 * teams and invitations, the stats the portal's leaderboard shows, and
 * the orbit record.
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <yaml-glib.h>
#include <math.h>
#include <string.h>

#define PROGRESSION_YAML  "progression.yaml"
#define MAX_TEAMS         (1024)
#define MAX_TEAM_SIZE     (64)
#define MAX_SUBJECTS      (65536)
#define MAX_INVITES       (4096)

typedef struct
{
	guint64 mined;
	guint64 placed;
	guint64 kills;
	guint64 crafted;
	guint64 researched;
	guint64 launches;
} Stats;

struct _CraftProgress
{
	GMutex      lock;
	CraftProgressionMode mode;
	GHashTable *done;      /* subject key → guint8[n_nodes] */
	GHashTable *teams;     /* team name → GPtrArray of member names */
	GHashTable *team_of;   /* lower-case player name → team name */
	GHashTable *invites;   /* lower-case player name → team name */
	GHashTable *stats;     /* player name → Stats */
	guint       satellites;
	guint       relays;      /* (0.90) relay satellites: they carry the net between worlds */
	gchar      *first_orbit_by;
	guint64     first_orbit_time;
	gchar      *first_mars_by;    /* (nullable) who first breathed in a room of their own on Mars (0.80) */
	guint64     first_mars_time;
	guint64     rev;       /* bumped on every change players see */
	GHashTable *news;      /* subject key → the node it just researched (for the toast) */
};

static const gchar *const mode_names[] = { "off", "player", "team" };

/* ── helpers ─────────────────────────────────────────────────────────── */

static void
reply(
	CraftServer  *self,
	CraftSession *to,
	const gchar  *format,
	...
) G_GNUC_PRINTF(3, 4);

static void
reply(
	CraftServer  *self,
	CraftSession *to,
	const gchar  *format,
	...
){
	va_list ap;
	g_autofree gchar *text = NULL;

	va_start(ap, format);
	text = g_strdup_vprintf(format, ap);
	va_end(ap);
	craft_server_reply(self, to, text);
}

static void
announce(
	CraftServer *self,
	gchar       *text
){
	ChatLine *line = g_new0(ChatLine, 1);

	line->text = text;
	line->announce = TRUE;
	g_async_queue_push(self->chat, line);
}

static guint
n_nodes(
	CraftServer *self
){
	return (self->research != NULL) ? craft_research_table_get_count(self->research) : 0;
}

/* the key research is kept under: the player's team, or the player (lock held) */
static gchar *
subject_key(
	CraftProgress *p,
	const gchar   *player
){
	g_autofree gchar *low = g_ascii_strdown(player != NULL ? player : "", -1);
	const gchar *team;

	if (p->mode == CRAFT_PROGRESSION_TEAM && (team = g_hash_table_lookup(p->team_of, low)) != NULL)
		return g_strdup_printf("team:%s", team);
	return g_strdup_printf("player:%s", low);
}

/* (lock held) the set for a subject, made when @create */
static guint8 *
done_of(
	CraftServer *self,
	const gchar *key,
	gboolean     create
){
	CraftProgress *p = self->progress;
	guint8 *d = g_hash_table_lookup(p->done, key);

	if (d == NULL && create && g_hash_table_size(p->done) < MAX_SUBJECTS)
	{
		d = g_new0(guint8, MAX(n_nodes(self), 1u));
		g_hash_table_insert(p->done, g_strdup(key), d);
	}
	return d;
}

static Stats *
stats_of(
	CraftProgress *p,
	const gchar   *player
){
	Stats *st = g_hash_table_lookup(p->stats, player);

	if (st == NULL && g_hash_table_size(p->stats) < MAX_SUBJECTS)
	{
		st = g_new0(Stats, 1);
		g_hash_table_insert(p->stats, g_strdup(player), st);
	}
	return st;
}

/* ── questions ───────────────────────────────────────────────────────── */

/**
 * craft_progression_get_mode: (skip)
 * @self: the server
 *
 * Returns: the world's progression mode
 */
CraftProgressionMode
craft_progression_get_mode(
	CraftServer *self
){
	CraftProgressionMode m;

	if (self->progress == NULL)
		return CRAFT_PROGRESSION_OFF;
	g_mutex_lock(&self->progress->lock);
	m = self->progress->mode;
	g_mutex_unlock(&self->progress->lock);
	return m;
}

/**
 * craft_progression_has: (skip)
 * @self: the server
 * @player: (nullable): a player
 * @node: a node's index
 *
 * Any thread.
 *
 * Returns: whether @player (or their team) has researched @node
 */
gboolean
craft_progression_has(
	CraftServer *self,
	const gchar *player,
	guint        node
){
	g_autofree gchar *key = NULL;
	const guint8 *d;
	gboolean has;

	if (self->progress == NULL || node >= n_nodes(self))
		return FALSE;
	g_mutex_lock(&self->progress->lock);
	key = subject_key(self->progress, player);
	d = done_of(self, key, FALSE);
	has = (d != NULL && d[node]);
	g_mutex_unlock(&self->progress->lock);
	return has;
}

/**
 * craft_progression_allows: (skip)
 * @self: the server
 * @player: (nullable): who makes it (%NULL: nobody known, allowed)
 * @creative: they are in creative (everything is theirs)
 * @item: what would be made
 *
 * Any thread.
 *
 * Returns: whether @item may be made by @player now
 */
gboolean
craft_progression_allows(
	CraftServer *self,
	const gchar *player,
	gboolean     creative,
	guint16      item
){
	const CraftResearchNode *node;
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);

	/* 0.76: where engines and cars are to be found, nobody builds one */
	if (!creative && ms != NULL && !ms->craft_stock && craft_railway_is_stock(self, item))
		return FALSE;
	if (creative || player == NULL || self->research == NULL || item == CRAFT_ITEM_NONE ||
	    craft_progression_get_mode(self) == CRAFT_PROGRESSION_OFF)
		return TRUE;
	node = craft_research_table_unlocked_by(self->research, item);
	return node == NULL || craft_progression_has(self, player, node->index);
}

/**
 * craft_progression_done: (skip)
 * @self: the server
 * @player: a player
 *
 * Any thread.
 *
 * Returns: (transfer full): a copy of what they have researched, a byte a
 *   node (free with g_free)
 */
guint8 *
craft_progression_done(
	CraftServer *self,
	const gchar *player
){
	guint n = MAX(n_nodes(self), 1u);
	guint8 *out = g_new0(guint8, n);
	g_autofree gchar *key = NULL;
	const guint8 *d;

	if (self->progress == NULL)
		return out;
	g_mutex_lock(&self->progress->lock);
	key = subject_key(self->progress, player);
	d = done_of(self, key, FALSE);
	if (d != NULL)
		memcpy(out, d, n_nodes(self));
	g_mutex_unlock(&self->progress->lock);
	return out;
}

/* ── changes ─────────────────────────────────────────────────────────── */

/**
 * craft_progression_complete: (skip)
 * @self: the server
 * @player: who researched it (a desk's owner)
 * @node: the node
 *
 * Any thread (a research desk's region): @node is theirs (and their
 * team's); everyone hears.
 *
 * Returns: whether it was new
 */
gboolean
craft_progression_complete(
	CraftServer *self,
	const gchar *player,
	guint        node
){
	CraftProgress *p = self->progress;
	g_autofree gchar *key = NULL;
	guint8 *d;
	gboolean fresh = FALSE;
	const CraftResearchNode *n = craft_research_table_get(self->research, node);

	if (p == NULL || n == NULL || player == NULL)
		return FALSE;
	g_mutex_lock(&p->lock);
	key = subject_key(p, player);
	d = done_of(self, key, TRUE);
	if (d != NULL && !d[node])
	{
		/* Fix: CWE-116 / CWE-74 -- the stats are written to progression.yaml
		 * unquoted: only a valid player name may become a key */
		Stats *st = craft_claim_name_is_valid(player) ? stats_of(p, player) : NULL;

		d[node] = 1;
		fresh = TRUE;
		if (st != NULL)
			st->researched++;
		g_hash_table_replace(p->news, g_strdup(key), GUINT_TO_POINTER(node + 1));
		p->rev++;
	}
	g_mutex_unlock(&p->lock);
	if (fresh)
		announce(self, g_strdup_printf("%s researched %s.", player, n->name));
	return fresh;
}

/**
 * craft_progression_stat: (skip)
 * @self: the server
 * @player: a player
 * @which: mined, placed, kills, crafted or launches
 * @delta: how many more
 *
 * Any thread: a leaderboard counter.
 */
void
craft_progression_stat(
	CraftServer *self,
	const gchar *player,
	const gchar *which,
	guint        delta
){
	Stats *st;

	if (self->progress == NULL || player == NULL || !craft_claim_name_is_valid(player))
		return;
	g_mutex_lock(&self->progress->lock);
	st = stats_of(self->progress, player);
	if (st != NULL)
	{
		if (g_strcmp0(which, "mined") == 0)
			st->mined += delta;
		else if (g_strcmp0(which, "placed") == 0)
			st->placed += delta;
		else if (g_strcmp0(which, "kills") == 0)
			st->kills += delta;
		else if (g_strcmp0(which, "crafted") == 0)
			st->crafted += delta;
		else if (g_strcmp0(which, "launches") == 0)
			st->launches += delta;
	}
	g_mutex_unlock(&self->progress->lock);
}

/**
 * craft_progression_orbit: (skip)
 * @self: the server
 * @player: (nullable): whose rocket it was
 *
 * Any thread: a satellite is in orbit; the first is the world's record.
 */
void
craft_progression_orbit(
	CraftServer *self,
	const gchar *player
){
	CraftProgress *p = self->progress;
	gboolean first;

	if (p == NULL)
		return;
	g_mutex_lock(&p->lock);
	p->satellites++;
	first = (p->first_orbit_by == NULL);
	if (first)
	{
		p->first_orbit_by = g_strdup(player != NULL ? player : "someone");
		p->first_orbit_time = self->level->time;
	}
	p->rev++;
	g_mutex_unlock(&p->lock);
	if (player != NULL)
		craft_progression_stat(self, player, "launches", 1);
	announce(self, first ? g_strdup_printf("%s put the world's first satellite in orbit! GPS now works everywhere and radios reach any distance.",
	                                       player != NULL ? player : "Someone")
	                     : g_strdup_printf("%s put a satellite in orbit.", player != NULL ? player : "Someone"));
}

/**
 * craft_progression_relay: (skip)
 * @self: the server
 * @player: (nullable): whose rocket it was
 *
 * Any thread: a relay satellite has reached its place (0.90).
 */
void
craft_progression_relay(
	CraftServer *self,
	const gchar *player
){
	CraftProgress *p = self->progress;
	guint n;

	if (p == NULL)
		return;
	g_mutex_lock(&p->lock);
	n = ++p->relays;
	p->rev++;
	g_mutex_unlock(&p->lock);
	if (player != NULL)
		craft_progression_stat(self, player, "launches", 1);
	announce(self, g_strdup_printf("%s sent up a relay satellite: %u of them carry the net between worlds.", player != NULL ? player : "Someone", n));
}

/**
 * craft_progression_relays: (skip)
 * @self: the server
 *
 * Any thread.
 *
 * Returns: relay satellites in orbit
 */
guint
craft_progression_relays(
	CraftServer *self
){
	guint n;

	if (self->progress == NULL)
		return 0;
	g_mutex_lock(&self->progress->lock);
	n = self->progress->relays;
	g_mutex_unlock(&self->progress->lock);
	return n;
}

/**
 * craft_progression_mars: (skip)
 * @self: the server
 * @player: who breathes in a room on Mars
 *
 * Any thread: the first is the world's record (0.80).
 */
void
craft_progression_mars(
	CraftServer *self,
	const gchar *player
){
	CraftProgress *p = self->progress;
	gboolean first;

	if (p == NULL)
		return;
	g_mutex_lock(&p->lock);
	first = (p->first_mars_by == NULL);
	if (first)
	{
		p->first_mars_by = g_strdup(player);
		p->first_mars_time = self->level->time;
		p->rev++;
	}
	g_mutex_unlock(&p->lock);
	if (first)
		announce(self, g_strdup_printf("%s built the world's first base on Mars!", player));
}

/**
 * craft_progression_mars_record: (skip)
 * @self: the server
 * @time: (out) (optional): the world time it happened
 *
 * Any thread.
 *
 * Returns: (transfer full) (nullable): who built the first base on Mars
 */
gchar *
craft_progression_mars_record(
	CraftServer *self,
	guint64     *time
){
	gchar *who;

	if (self->progress == NULL)
		return NULL;
	g_mutex_lock(&self->progress->lock);
	who = g_strdup(self->progress->first_mars_by);
	if (time != NULL)
		*time = self->progress->first_mars_time;
	g_mutex_unlock(&self->progress->lock);
	return who;
}

/**
 * craft_progression_satellites: (skip)
 * @self: the server
 *
 * Any thread.
 *
 * Returns: satellites in orbit
 */
guint
craft_progression_satellites(
	CraftServer *self
){
	guint n;

	if (self->progress == NULL)
		return 0;
	g_mutex_lock(&self->progress->lock);
	n = self->progress->satellites;
	g_mutex_unlock(&self->progress->lock);
	return n;
}

/**
 * craft_progression_record: (skip)
 * @self: the server
 * @time: (out) (optional): the world time it happened
 *
 * Any thread.
 *
 * Returns: (transfer full) (nullable): who put the first satellite up
 */
gchar *
craft_progression_record(
	CraftServer *self,
	guint64     *time
){
	gchar *who;

	if (self->progress == NULL)
		return NULL;
	g_mutex_lock(&self->progress->lock);
	who = g_strdup(self->progress->first_orbit_by);
	if (time != NULL)
		*time = self->progress->first_orbit_time;
	g_mutex_unlock(&self->progress->lock);
	return who;
}

/**
 * craft_progression_leaderboard: (skip)
 * @self: the server
 *
 * Any thread (the portal).
 *
 * Returns: (transfer full): one line per player: name, then mined,
 *   placed, kills, crafted, researched and launches, tab separated
 */
GPtrArray *
craft_progression_leaderboard(
	CraftServer *self
){
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	if (self->progress == NULL)
		return out;
	g_mutex_lock(&self->progress->lock);
	g_hash_table_iter_init(&iter, self->progress->stats);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		Stats *st = v;

		g_ptr_array_add(out, g_strdup_printf("%s\t%" G_GUINT64_FORMAT "\t%" G_GUINT64_FORMAT "\t%" G_GUINT64_FORMAT "\t%"
		                                     G_GUINT64_FORMAT "\t%" G_GUINT64_FORMAT "\t%" G_GUINT64_FORMAT,
		                                     (const gchar *)k, st->mined, st->placed, st->kills, st->crafted, st->researched,
		                                     st->launches));
	}
	g_mutex_unlock(&self->progress->lock);
	return out;
}

/* ── telling players ─────────────────────────────────────────────────── */

/**
 * craft_progression_sync: (skip)
 * @self: the server
 *
 * Global tick: players whose research changed get it (RESEARCH): the
 * mode, the node ids done, and the one just researched (for a toast).
 */
void
craft_progression_sync(
	CraftServer *self
){
	CraftProgress *p = self->progress;
	GHashTableIter iter;
	gpointer v;
	guint64 rev;

	if (p == NULL)
		return;
	g_mutex_lock(&p->lock);
	rev = p->rev;
	g_mutex_unlock(&p->lock);
	/* a satellite up: the portal's map sees four times as far (at least
	 * 4096 blocks); never everything, which would let a visitor make the
	 * server generate the far ends of the world */
	if (!self->orbit_map && craft_progression_satellites(self) > 0 && self->map != NULL)
	{
		gint radius = (gint)craft_config_get_int(self->config, "server.web.portal.map.radius");

		/* clamped first: a huge configured radius must not overflow */
		radius = (radius <= 0) ? 0 : MAX(MIN(radius, G_MAXINT / 8) * 4, 4096);
		craft_map_set_limit(self->map, (gint)self->level->spawn[0], (gint)self->level->spawn[2], radius);
		if (self->portal != NULL)
			craft_portal_set_map_radius(self->portal, radius);
		self->orbit_map = TRUE;
	}
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;
		g_autofree guint8 *done = NULL;
		g_autofree gchar *key = NULL;
		GVariantBuilder ids;
		const gchar *fresh = "";
		CraftProgressionMode mode;
		guint i;

		if (s->research_rev == rev + 1)
			continue;
		s->research_rev = rev + 1;
		done = craft_progression_done(self, s->name);
		g_variant_builder_init(&ids, G_VARIANT_TYPE("as"));
		for (i = 0; i < n_nodes(self); i++)
			if (done[i])
				g_variant_builder_add(&ids, "s", craft_research_table_get(self->research, i)->id);
		g_mutex_lock(&p->lock);
		mode = p->mode;   /* Fix: CWE-362 -- read the mode under the lock, not after it */
		key = subject_key(p, s->name);
		{
			guint node = GPOINTER_TO_UINT(g_hash_table_lookup(p->news, key));

			if (node > 0 && node <= n_nodes(self) && s->research_seen != node)
			{
				fresh = craft_research_table_get(self->research, node - 1)->id;
				s->research_seen = node;
			}
		}
		g_mutex_unlock(&p->lock);
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_RESEARCH, "(s@ass)", mode_names[mode],
		                                              g_variant_builder_end(&ids), fresh));
	}
}

/* ── /research and /team ─────────────────────────────────────────────── */

static void
list_nodes(
	CraftServer  *self,
	CraftSession *to,
	const gchar  *player
){
	g_autofree guint8 *done = craft_progression_done(self, player);
	GString *have = g_string_new(NULL);
	GString *next = g_string_new(NULL);
	guint i;

	for (i = 0; i < n_nodes(self); i++)
	{
		const CraftResearchNode *n = craft_research_table_get(self->research, i);

		if (done[i])
			g_string_append_printf(have, "%s%s", have->len > 0 ? ", " : "", n->id);
		else if (craft_research_node_available(n, done))
			g_string_append_printf(next, "%s%s", next->len > 0 ? ", " : "", n->id);
	}
	reply(self, to, "researched: %s; available: %s", have->len > 0 ? have->str : "nothing",
	      next->len > 0 ? next->str : "nothing");
	g_string_free(have, TRUE);
	g_string_free(next, TRUE);
}

/*
 * craft_progression_command: (skip)
 *
 * Global tick: /research (list, info <id>, mode, grant, revoke) and /team
 * (create, invite, join, leave, list).
 */
void
craft_progression_command(
	CraftServer  *self,
	CraftSession *from,
	gboolean      op,
	gboolean      team,
	gint          argc,
	gchar       **argv
){
	CraftProgress *p = self->progress;
	const gchar *sub = (argc > 0) ? argv[0] : "list";
	const gchar *me = (from != NULL) ? from->name : NULL;

	if (p == NULL || self->research == NULL)
		return;

	if (team)
	{
		g_autofree gchar *low = g_ascii_strdown(me != NULL ? me : "", -1);

		if (g_strcmp0(sub, "list") == 0)
		{
			GHashTableIter iter;
			gpointer k;
			gpointer v;
			guint n = 0;

			g_mutex_lock(&p->lock);
			g_hash_table_iter_init(&iter, p->teams);
			while (g_hash_table_iter_next(&iter, &k, &v))
			{
				GPtrArray *m = v;
				GString *names = g_string_new(NULL);
				guint i;

				for (i = 0; i < m->len; i++)
					g_string_append_printf(names, "%s%s", i > 0 ? ", " : "", (const gchar *)g_ptr_array_index(m, i));
				reply(self, from, "team %s: %s", (const gchar *)k, names->str);
				g_string_free(names, TRUE);
				n++;
			}
			g_mutex_unlock(&p->lock);
			if (n == 0)
				reply(self, from, "No teams.");
			return;
		}
		if (from == NULL)
		{
			reply(self, from, "Teams are for players.");
			return;
		}
		/* Fix: CWE-74 -- a member's name is written unquoted to progression.yaml */
		if (!craft_claim_name_is_valid(me))
		{
			reply(self, from, "Teams need a name of 1-16 letters, digits or _.");
			return;
		}
		g_mutex_lock(&p->lock);
		if (g_strcmp0(sub, "create") == 0 && argc == 2)
		{
			if (!craft_claim_name_is_valid(argv[1]))
				reply(self, from, "A team's name is 1-16 letters, digits or _.");
			else if (g_hash_table_contains(p->team_of, low))
				reply(self, from, "Leave your team first.");
			else if (g_hash_table_contains(p->teams, argv[1]) || g_hash_table_size(p->teams) >= MAX_TEAMS)
				reply(self, from, "There is a team called %s already (or too many teams).", argv[1]);
			else
			{
				GPtrArray *m = g_ptr_array_new_with_free_func(g_free);

				g_ptr_array_add(m, g_strdup(me));
				/* a new team starts with nothing, even if a team of that name
				 * was disbanded before: its research went with it */
				{
					g_autofree gchar *key = g_strdup_printf("team:%s", argv[1]);

					g_hash_table_remove(p->done, key);
				}
				g_hash_table_insert(p->teams, g_strdup(argv[1]), m);
				g_hash_table_insert(p->team_of, g_strdup(low), g_strdup(argv[1]));
				p->rev++;
				reply(self, from, "Team %s made: /team invite <player> to add players.", argv[1]);
			}
		}
		else if (g_strcmp0(sub, "invite") == 0 && argc == 2 && craft_claim_name_is_valid(argv[1]))
		{
			const gchar *t = g_hash_table_lookup(p->team_of, low);

			if (t == NULL)
				reply(self, from, "You are not in a team.");
			else if (g_hash_table_size(p->invites) >= MAX_INVITES)
				/* Fix: CWE-770 -- invitations are kept in memory: bound them */
				reply(self, from, "Too many open invitations.");
			else
			{
				g_hash_table_replace(p->invites, g_ascii_strdown(argv[1], -1), g_strdup(t));
				reply(self, from, "%s may now /team join %s.", argv[1], t);
			}
		}
		else if (g_strcmp0(sub, "join") == 0 && argc == 2)
		{
			const gchar *inv = g_hash_table_lookup(p->invites, low);
			GPtrArray *m = g_hash_table_lookup(p->teams, argv[1]);

			if (g_hash_table_contains(p->team_of, low))
				reply(self, from, "Leave your team first.");
			else if (inv == NULL || g_strcmp0(inv, argv[1]) != 0 || m == NULL)
				reply(self, from, "You have not been invited to %s.", argv[1]);
			else if (m->len >= MAX_TEAM_SIZE)
				reply(self, from, "Team %s is full.", argv[1]);
			else
			{
				g_ptr_array_add(m, g_strdup(me));
				g_hash_table_insert(p->team_of, g_strdup(low), g_strdup(argv[1]));
				g_hash_table_remove(p->invites, low);
				p->rev++;
				reply(self, from, "You joined team %s: its research is yours.", argv[1]);
			}
		}
		else if (g_strcmp0(sub, "leave") == 0)
		{
			const gchar *t = g_hash_table_lookup(p->team_of, low);
			GPtrArray *m = (t != NULL) ? g_hash_table_lookup(p->teams, t) : NULL;
			guint i;

			if (m == NULL)
				reply(self, from, "You are not in a team.");
			else
			{
				g_autofree gchar *tname = g_strdup(t);

				for (i = 0; i < m->len; i++)
					if (g_ascii_strcasecmp(g_ptr_array_index(m, i), me) == 0)
					{
						g_ptr_array_remove_index(m, i);
						break;
					}
				g_hash_table_remove(p->team_of, low);
				if (m->len == 0)
				{
					GHashTableIter it;
					gpointer iv;

					/* Fix: CWE-613 -- invitations to a disbanded team must not
					 * outlive it (a new team of that name would honour them) */
					g_hash_table_iter_init(&it, p->invites);
					while (g_hash_table_iter_next(&it, NULL, &iv))
						if (g_strcmp0(iv, tname) == 0)
							g_hash_table_iter_remove(&it);
					g_hash_table_remove(p->teams, tname);
				}
				p->rev++;
				reply(self, from, "You left team %s (what it researched stays its own).", tname);
			}
		}
		else
			reply(self, from, "team: /team create <name> | invite <player> | join <name> | leave | list");
		g_mutex_unlock(&p->lock);
		return;
	}

	/* /research */
	if (g_strcmp0(sub, "list") == 0)
	{
		const gchar *who = (argc == 2 && op && craft_claim_name_is_valid(argv[1])) ? argv[1] : me;

		if (who == NULL)
		{
			reply(self, from, "usage: /research list <player>");
			return;
		}
		list_nodes(self, from, who);
		return;
	}
	if (g_strcmp0(sub, "info") == 0 && argc == 2)
	{
		const CraftResearchNode *n = craft_research_table_lookup(self->research, argv[1]);
		GString *text;
		guint i;

		if (n == NULL)
		{
			reply(self, from, "No node %s.", argv[1]);
			return;
		}
		text = g_string_new(NULL);
		g_string_append_printf(text, "%s (%s, %s): %.0f s with", n->name, n->id, craft_research_table_get_era(self->research, n->era),
		                       n->seconds);
		for (i = 0; i < n->n_samples; i++)
		{
			const CraftItemDef *d = craft_item_registry_get(self->items, n->samples[i].item);

			g_string_append_printf(text, " %u %s", n->samples[i].count,
			                       n->samples[i].label != NULL ? n->samples[i].label : d != NULL ? d->name : "?");
		}
		g_string_append(text, "; unlocks");
		for (i = 0; i < n->unlocks->len; i++)
		{
			const CraftItemDef *d = craft_item_registry_get(self->items, g_array_index(n->unlocks, guint16, i));

			g_string_append_printf(text, "%s %s", i > 0 ? "," : "", d != NULL ? d->name : "?");
		}
		if (n->unlocks->len == 0)
			g_string_append(text, " nothing (it opens the tree)");
		reply(self, from, "%s", text->str);
		g_string_free(text, TRUE);
		return;
	}
	if (!op)
	{
		reply(self, from, "research: /research list | info <node> (operators: mode <off|player|team>, grant <player> <node|all>, revoke <player> <node|all>)");
		return;
	}
	if (g_strcmp0(sub, "mode") == 0 && argc == 2)
	{
		guint i;

		for (i = 0; i < G_N_ELEMENTS(mode_names); i++)
			if (g_strcmp0(argv[1], mode_names[i]) == 0)
			{
				g_mutex_lock(&p->lock);
				p->mode = (CraftProgressionMode)i;
				p->rev++;
				g_mutex_unlock(&p->lock);
				reply(self, from, "Progression is now %s.", mode_names[i]);
				return;
			}
		reply(self, from, "usage: /research mode <off|player|team>");
		return;
	}
	if ((g_strcmp0(sub, "grant") == 0 || g_strcmp0(sub, "revoke") == 0) && argc == 3 && craft_claim_name_is_valid(argv[1]))
	{
		gboolean grant = g_strcmp0(sub, "grant") == 0;
		const CraftResearchNode *n = craft_research_table_lookup(self->research, argv[2]);
		g_autofree gchar *key = NULL;
		guint8 *d;
		guint i;

		if (n == NULL && g_strcmp0(argv[2], "all") != 0)
		{
			reply(self, from, "No node %s.", argv[2]);
			return;
		}
		g_mutex_lock(&p->lock);
		key = subject_key(p, argv[1]);
		d = done_of(self, key, TRUE);
		for (i = 0; d != NULL && i < n_nodes(self); i++)
			if (n == NULL || i == n->index)
				d[i] = grant ? 1 : 0;
		p->rev++;
		g_mutex_unlock(&p->lock);
		reply(self, from, "%s %s %s.", grant ? "Granted" : "Revoked", argv[2], argv[1]);
		return;
	}
	reply(self, from, "usage: /research list | info <node> | mode <off|player|team> | grant|revoke <player> <node|all>");
}

/* ── progression.yaml ────────────────────────────────────────────────── */

/**
 * craft_progression_save: (skip)
 * @self: the server
 *
 * Global tick.
 */
void
craft_progression_save(
	CraftServer *self
){
	CraftProgress *p = self->progress;
	g_autofree gchar *path = NULL;
	g_autoptr(GString) text = NULL;
	g_autoptr(GError) error = NULL;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint i;

	if (p == NULL || self->world_dir == NULL || self->research == NULL)
		return;
	path = g_build_filename(self->world_dir, PROGRESSION_YAML, NULL);
	text = g_string_new("# Progression (docs/gameplay/progression.org): written by the server.\n");
	g_mutex_lock(&p->lock);
	g_string_append_printf(text, "mode: %s\nsatellites: %u\nrelays: %u\n", mode_names[p->mode], p->satellites, p->relays);
	if (p->first_orbit_by != NULL)
		/* Fix: CWE-74 -- written unquoted: anything but a valid player name is
		 * saved as "someone" so it cannot add keys to progression.yaml */
		g_string_append_printf(text, "first-orbit: { by: %s, time: %" G_GUINT64_FORMAT " }\n",
		                       craft_claim_name_is_valid(p->first_orbit_by) ? p->first_orbit_by : "someone",
		                       p->first_orbit_time);
	if (p->first_mars_by != NULL)
		g_string_append_printf(text, "first-mars: { by: %s, time: %" G_GUINT64_FORMAT " }\n",
		                       craft_claim_name_is_valid(p->first_mars_by) ? p->first_mars_by : "someone",
		                       p->first_mars_time);
	g_string_append(text, "research:\n");
	g_hash_table_iter_init(&iter, p->done);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		const guint8 *d = v;
		gboolean first = TRUE;

		g_string_append_printf(text, "  \"%s\": [", (const gchar *)k);
		for (i = 0; i < n_nodes(self); i++)
			if (d[i])
			{
				g_string_append_printf(text, "%s%s", first ? "" : ", ", craft_research_table_get(self->research, i)->id);
				first = FALSE;
			}
		g_string_append(text, "]\n");
	}
	g_string_append(text, "teams:\n");
	g_hash_table_iter_init(&iter, p->teams);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		GPtrArray *m = v;

		g_string_append_printf(text, "  %s: [", (const gchar *)k);
		for (i = 0; i < m->len; i++)
			g_string_append_printf(text, "%s%s", i > 0 ? ", " : "", (const gchar *)g_ptr_array_index(m, i));
		g_string_append(text, "]\n");
	}
	g_string_append(text, "stats:\n");
	g_hash_table_iter_init(&iter, p->stats);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		Stats *st = v;

		g_string_append_printf(text, "  %s: [%" G_GUINT64_FORMAT ", %" G_GUINT64_FORMAT ", %" G_GUINT64_FORMAT ", %"
		                       G_GUINT64_FORMAT ", %" G_GUINT64_FORMAT ", %" G_GUINT64_FORMAT "]\n", (const gchar *)k,
		                       st->mined, st->placed, st->kills, st->crafted, st->researched, st->launches);
	}
	g_mutex_unlock(&p->lock);
	if (!g_file_set_contents(path, text->str, (gssize)text->len, &error))
		g_warning("saving %s: %s", path, error->message);
}

static const gchar *
scalar(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = (m != NULL) ? yaml_mapping_get_member(m, key) : NULL;

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_string(n) : NULL;
}

static guint64
number(
	const gchar *text
){
	return (text != NULL) ? g_ascii_strtoull(text, NULL, 10) : 0;
}

/* a research key: "player:<name>" or "team:<name>" with a valid name */
static gboolean
key_is_valid(
	const gchar *key
){
	if (g_str_has_prefix(key, "player:"))
		return craft_claim_name_is_valid(key + 7);
	if (g_str_has_prefix(key, "team:"))
		return craft_claim_name_is_valid(key + 5);
	return FALSE;
}

/**
 * craft_progression_load: (skip)
 * @self: the server
 * @fresh: the world was made just now (its mode comes from the config)
 * @error: return location for a #GError
 *
 * Reads progression.yaml (input: unknown nodes, bad names and teams are
 * left out).  A world with none takes server.progression.mode when new,
 * and is off when made before 0.44 (the upgrade writes `mode: off`).
 *
 * Returns: %FALSE when the file exists but cannot be read
 */
gboolean
craft_progression_load(
	CraftServer  *self,
	gboolean      fresh,
	GError      **error
){
	CraftProgress *p = self->progress;
	g_autofree gchar *path = g_build_filename(self->world_dir, PROGRESSION_YAML, NULL);
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlMapping *map;
	guint i;

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
	{
		g_autofree gchar *mode = craft_config_get_string(self->config, "server.progression.mode");

		p->mode = CRAFT_PROGRESSION_OFF;
		for (i = 0; fresh && i < G_N_ELEMENTS(mode_names); i++)
			if (g_strcmp0(mode, mode_names[i]) == 0)
				p->mode = (CraftProgressionMode)i;
		/* (0.54) a world mode without research makes a new world without it */
		if (craft_server_mode_settings(self) != NULL && !craft_server_mode_settings(self)->research)
			p->mode = CRAFT_PROGRESSION_OFF;
		return TRUE;
	}
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	p->mode = CRAFT_PROGRESSION_OFF;
	for (i = 0; i < G_N_ELEMENTS(mode_names); i++)
		if (g_strcmp0(scalar(top, "mode"), mode_names[i]) == 0)
			p->mode = (CraftProgressionMode)i;
	p->satellites = (guint)MIN(number(scalar(top, "satellites")), (guint64)1000000);
	p->relays = (guint)MIN(number(scalar(top, "relays")), (guint64)1000000);
	map = (top != NULL) ? yaml_mapping_get_mapping_member(top, "first-orbit") : NULL;
	if (map != NULL && craft_claim_name_is_valid(scalar(map, "by")))
	{
		p->first_orbit_by = g_strdup(scalar(map, "by"));
		p->first_orbit_time = number(scalar(map, "time"));
	}
	map = (top != NULL) ? yaml_mapping_get_mapping_member(top, "first-mars") : NULL;
	if (map != NULL && craft_claim_name_is_valid(scalar(map, "by")))
	{
		p->first_mars_by = g_strdup(scalar(map, "by"));
		p->first_mars_time = number(scalar(map, "time"));
	}
	/* research by subject */
	map = (top != NULL) ? yaml_mapping_get_mapping_member(top, "research") : NULL;
	if (map != NULL)
	{
		g_autoptr(GList) keys = yaml_mapping_get_members(map);
		GList *l;

		for (l = keys; l != NULL; l = l->next)
		{
			YamlSequence *ids = yaml_mapping_get_sequence_member(map, l->data);
			guint8 *d;
			guint k;

			if (ids == NULL || !key_is_valid(l->data))
				continue;
			d = done_of(self, l->data, TRUE);
			for (k = 0; d != NULL && k < yaml_sequence_get_length(ids); k++)
			{
				YamlNode *n = yaml_sequence_get_element(ids, k);
				const CraftResearchNode *node = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR)
				                                ? craft_research_table_lookup(self->research, yaml_node_get_string(n)) : NULL;

				if (node != NULL)
					d[node->index] = 1;
			}
		}
	}
	/* teams */
	map = (top != NULL) ? yaml_mapping_get_mapping_member(top, "teams") : NULL;
	if (map != NULL)
	{
		g_autoptr(GList) keys = yaml_mapping_get_members(map);
		GList *l;

		for (l = keys; l != NULL && g_hash_table_size(p->teams) < MAX_TEAMS; l = l->next)
		{
			YamlSequence *names = yaml_mapping_get_sequence_member(map, l->data);
			GPtrArray *m;
			guint k;

			if (names == NULL || !craft_claim_name_is_valid(l->data) || g_hash_table_contains(p->teams, l->data))
				continue;
			m = g_ptr_array_new_with_free_func(g_free);
			for (k = 0; k < yaml_sequence_get_length(names) && m->len < MAX_TEAM_SIZE; k++)
			{
				YamlNode *n = yaml_sequence_get_element(names, k);
				const gchar *name = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_string(n) : NULL;
				g_autofree gchar *low = NULL;

				if (!craft_claim_name_is_valid(name))
					continue;
				low = g_ascii_strdown(name, -1);
				/* a player is in one team */
				if (g_hash_table_contains(p->team_of, low))
					continue;
				g_ptr_array_add(m, g_strdup(name));
				g_hash_table_insert(p->team_of, g_steal_pointer(&low), g_strdup(l->data));
			}
			if (m->len == 0)
				g_ptr_array_unref(m);
			else
				g_hash_table_insert(p->teams, g_strdup(l->data), m);
		}
	}
	/* stats */
	map = (top != NULL) ? yaml_mapping_get_mapping_member(top, "stats") : NULL;
	if (map != NULL)
	{
		g_autoptr(GList) keys = yaml_mapping_get_members(map);
		GList *l;

		for (l = keys; l != NULL; l = l->next)
		{
			YamlSequence *row = yaml_mapping_get_sequence_member(map, l->data);
			guint64 v[6] = { 0 };
			Stats *st;
			guint k;

			if (row == NULL || !craft_claim_name_is_valid(l->data))
				continue;
			for (k = 0; k < 6 && k < yaml_sequence_get_length(row); k++)
			{
				YamlNode *n = yaml_sequence_get_element(row, k);

				v[k] = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? number(yaml_node_get_string(n)) : 0;
			}
			st = stats_of(p, l->data);
			if (st == NULL)
				break;
			st->mined = v[0];
			st->placed = v[1];
			st->kills = v[2];
			st->crafted = v[3];
			st->researched = v[4];
			st->launches = v[5];
		}
	}
	return TRUE;
}

/**
 * craft_progression_init: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Loads data/research.yaml and makes the empty state.
 *
 * Returns: whether the tree loaded
 */
gboolean
craft_progression_init(
	CraftServer  *self,
	GError      **error
){
	CraftProgress *p = g_new0(CraftProgress, 1);

	self->research = craft_research_table_load(NULL, self->items, error);
	if (self->research == NULL)
	{
		g_free(p);
		return FALSE;
	}
	g_mutex_init(&p->lock);
	p->done = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	p->teams = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
	p->team_of = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	p->invites = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	p->stats = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	p->news = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->progress = p;
	return TRUE;
}

/**
 * craft_progression_clear: (skip)
 * @self: the server
 */
void
craft_progression_clear(
	CraftServer *self
){
	CraftProgress *p = self->progress;

	if (p == NULL)
		return;
	self->progress = NULL;
	g_hash_table_unref(p->done);
	g_hash_table_unref(p->teams);
	g_hash_table_unref(p->team_of);
	g_hash_table_unref(p->invites);
	g_hash_table_unref(p->stats);
	g_hash_table_unref(p->news);
	g_free(p->first_orbit_by);
	g_free(p->first_mars_by);
	g_mutex_clear(&p->lock);
	g_free(p);
	g_clear_object(&self->research);
}
