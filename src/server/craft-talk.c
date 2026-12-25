/* craft-talk.c - townspeople and traders who answer in their own words (0.92)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * /talk WORDS says something to whoever stands next to the player.  With AI
 * on this server and compute of the player's within reach of any computer of
 * theirs, the smallest model answers as that person: it is told who they
 * are, what they are about, what they think of the player and the last few
 * things that were said.  Without, they say what they always did.
 *
 * Fix: CWE-250 - who speaks here has no tools: nothing they say gives, sells
 * or changes anything, whatever a player talks them into.
 *
 * What was said is kept for a few people each player talked to last
 * (talks.yaml): for the next time.
 *
 * Threads: the global tick, all of it.
 */
#include "craft-server-private.h"
#include "craft-ai-private.h"
#include "craft-internet.h"
#include "craft-trade.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

#define HEAR        (6.0)        /* blocks */
#define LINES       (8u)         /* that are remembered */
#define LINE_MOST   (240u)       /* bytes of one */
#define WORDS_MOST  (300u)       /* bytes a player may say at once */
#define TALKS_MOST  (4000u)      /* people and players, in all */

typedef struct
{
	GPtrArray *lines;            /* (element-type utf8) (owned) the oldest first */
	guint64    day;              /* the game day of the last */
} Talk;

struct _CraftTalks
{
	gboolean    dirty;           /* since the last save */
	GHashTable *talks;           /* "player|person" → Talk */
};

/* an answer that is on its way */
typedef struct
{
	gchar *key;
	gchar *speaker;              /* as it is shown */
	gchar *said;                 /* by the player */
	gdouble at[3];
} Answer;

static void
talk_free(
	gpointer data
){
	Talk *t = data;

	g_ptr_array_unref(t->lines);
	g_free(t);
}

static void
answer_free(
	gpointer data
){
	Answer *a = data;

	g_free(a->key);
	g_free(a->speaker);
	g_free(a->said);
	g_free(a);
}

/**
 * craft_talk_init: (skip)
 * @self: the server
 */
void
craft_talk_init(
	CraftServer *self
){
	self->talks = g_new0(CraftTalks, 1);
	self->talks->talks = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, talk_free);
}

/**
 * craft_talk_free: (skip)
 * @self: the server
 */
void
craft_talk_free(
	CraftServer *self
){
	if (self->talks == NULL)
		return;
	g_hash_table_unref(self->talks->talks);
	g_clear_pointer(&self->talks, g_free);
}

/* one line of what anybody said: valid, no line breaks, not too long */
static gchar *
clean(
	const gchar *text,
	gsize        most
){
	g_autofree gchar *valid = g_utf8_make_valid(text, (gssize)MIN(strlen(text), 4096u));
	gchar *c;

	for (c = valid; *c != '\0'; c++)
		if ((guchar)*c < 32)
			*c = ' ';
	g_strstrip(valid);
	if (strlen(valid) > most)
		*g_utf8_find_prev_char(valid, valid + most) = '\0';
	return g_steal_pointer(&valid);
}

/* what is remembered of @key, made when @make; the one not spoken to for
 * longest makes room */
static Talk *
talk_of(
	CraftServer *self,
	const gchar *key,
	gboolean     make
){
	GHashTable *all = self->talks->talks;
	Talk *t = g_hash_table_lookup(all, key);

	if (t != NULL || !make)
		return t;
	if (g_hash_table_size(all) >= TALKS_MOST)
	{
		GHashTableIter iter;
		gpointer k;
		gpointer v;
		const gchar *oldest = NULL;
		guint64 day = G_MAXUINT64;

		g_hash_table_iter_init(&iter, all);
		while (g_hash_table_iter_next(&iter, &k, &v))
			if (oldest == NULL || ((Talk *)v)->day < day)
			{
				oldest = k;
				day = ((Talk *)v)->day;
			}
		g_hash_table_remove(all, oldest);
	}
	t = g_new0(Talk, 1);
	t->lines = g_ptr_array_new_with_free_func(g_free);
	g_hash_table_insert(all, g_strdup(key), t);
	return t;
}

static void
note(
	Talk        *t,
	const gchar *who,
	const gchar *text
){
	g_autofree gchar *line = clean(text, LINE_MOST);

	g_ptr_array_add(t->lines, g_strdup_printf("%s: %s", who, line));
	while (t->lines->len > LINES)
		g_ptr_array_remove_index(t->lines, 0);
}

static void
tell(
	CraftSession *s,
	const gchar  *who,
	const gchar  *text
){
	g_autofree gchar *line = g_strdup_printf("%s: %s", who, text);

	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
}

/* the answer is there, or none will be */
static void
answered(
	CraftServer *self,
	const gchar *player,
	const gchar *text,
	gpointer     data
){
	Answer *a = data;
	CraftSession *s = craft_server_find_session(self, player);
	g_autofree gchar *line = (text != NULL) ? clean(text, 400) : NULL;
	Talk *t;

	if (s == NULL)
		return;
	/* (whoever has walked off does not hear it) */
	if (hypot(s->pos[0] - a->at[0], s->pos[2] - a->at[2]) > 2.0 * HEAR)
		return;
	if (line == NULL || *line == '\0')
	{
		tell(s, a->speaker, "Hm. I lost my thread.");
		return;
	}
	tell(s, a->speaker, line);
	t = talk_of(self, a->key, TRUE);
	t->day = craft_server_get_level_time(self) / 24000;
	self->talks->dirty = TRUE;
	note(t, "The player", a->said);
	note(t, "You", line);
}

/* who @e is: their name as shown, a key for the memory and what the model is told; FALSE: nobody to talk to */
static gboolean
person(
	CraftServer   *self,
	CraftSession  *s,
	CraftEntity   *e,
	gchar        **shown,
	gchar        **key,
	GString       *who
){
	CraftTownLife *life = CRAFT_IS_HUMAN(e) ? craft_human_get_life(CRAFT_HUMAN(e)) : NULL;
	g_autofree gchar *player = g_utf8_strdown(s->name, -1);

	if (life != NULL)
	{
		static const gchar *const doings[] = { "asleep, and were woken", "at work", "eating", "shopping", "out on the square", "at home" };
		const CraftTownResident *r = craft_town_life_get_resident(life);
		CraftTownDoing doing = craft_town_life_get_doing(life, NULL);
		gint score = craft_town_life_standing(life, self, s->name);
		const gchar *what = (doing == CRAFT_TOWN_DOING_SLEEP) ? doings[0] : (doing == CRAFT_TOWN_DOING_WORK) ? doings[1]
		                    : (doing == CRAFT_TOWN_DOING_EAT) ? doings[2] : (doing == CRAFT_TOWN_DOING_SHOP) ? doings[3]
		                    : (doing == CRAFT_TOWN_DOING_SQUARE) ? doings[4] : doings[5];

		*shown = g_strdup_printf("%s %s", r->first, r->last);
		*key = g_strdup_printf("%s|%s %s", player, r->first, r->last);
		g_string_append_printf(who, "You are %s %s, %s in a small town. ", r->first, r->last,
		                       r->job != CRAFT_TOWN_JOB_NONE ? craft_town_job_to_string(r->job) : "somebody without a trade");
		g_string_append_printf(who, "By nature you are %s. Just now you are %s. ",
		                       r->temper > 75 ? "short-tempered" : r->temper > 40 ? "plain-spoken" : "easy-going", what);
		g_string_append(who, score <= -40 ? "This player wronged you or your neighbours: you want them gone. "
		                     : score <= -12 ? "You have heard bad things about this player and are wary. "
		                     : score >= 25 ? "This player is a friend of the town and of yours. " : "You hardly know this player. ");
		return TRUE;
	}
	if (CRAFT_IS_TRADER(e))
	{
		const gchar *kind = craft_entity_get_kind(e);
		gboolean dealer = craft_dealers_is_one(e);
		const gchar *is = dealer ? "a dealer in rare things who takes only librecoin and gives no name"
		                  : (g_strcmp0(kind, "trader_fuel") == 0) ? "a fuel buyer at a market stall"
		                  : (g_strcmp0(kind, "trader_deep") == 0) ? "a dealer who came up from the Deep, a hot place far below"
		                                                         : "a merchant at a market stall";

		*shown = g_strdup(dealer ? "The dealer" : "The trader");
		*key = g_strdup_printf("%s|%s", player, dealer ? "dealer" : kind);
		g_string_append_printf(who, "You are %s. ", is);
		/* (a dealer's stock is their own, not the stall's list) */
		if (!dealer)
		{
			g_autofree gchar *goods = craft_trade_goods(self, CRAFT_TRADER(e));

			if (goods != NULL)
				g_string_append(who, goods);
		}
		return TRUE;
	}
	return FALSE;
}

/**
 * craft_talk_command: (skip)
 * @self: the server (its global tick: the regions rest)
 * @s: a player
 * @words: what they say
 */
void
craft_talk_command(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *words
){
	g_autofree gchar *said = clean(words != NULL ? words : "", WORDS_MOST);
	g_autofree gchar *shown = NULL;
	g_autofree gchar *key = NULL;
	g_autofree gchar *why = NULL;
	g_autoptr(GString) prompt = NULL;
	CraftEntity *best = NULL;
	gdouble best_d = HEAR;
	gdouble at[3] = { 0.0, 0.0, 0.0 };
	guint64 hour = (craft_server_get_level_time(self) % 24000 / 1000 + 6) % 24;
	const Talk *t;
	Answer *a;
	guint i;

	/* Fix: CWE-770 - it looks at racks, leases and lines: not many times a second */
	if (s->region == NULL || s->dead || g_get_monotonic_time() - s->talked_at < G_USEC_PER_SEC)
		return;
	s->talked_at = g_get_monotonic_time();
	if (*said == '\0')
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/talk WORDS, to whoever stands next to you"));
		return;
	}
	for (i = 0; i < s->region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(s->region->entities, i);
		gdouble p[3];
		gdouble d;

		if (craft_entity_is_removed(e) || !((CRAFT_IS_HUMAN(e) && craft_human_get_life(CRAFT_HUMAN(e)) != NULL) || CRAFT_IS_TRADER(e)))
			continue;
		craft_entity_get_position(e, p);
		d = sqrt((p[0] - s->pos[0]) * (p[0] - s->pos[0]) + (p[1] - s->pos[1]) * (p[1] - s->pos[1]) + (p[2] - s->pos[2]) * (p[2] - s->pos[2]));
		if (d < best_d)
		{
			best_d = d;
			best = e;
			memcpy(at, p, sizeof(at));
		}
	}
	prompt = g_string_new(NULL);
	if (best == NULL || !person(self, s, best, &shown, &key, prompt))
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "Nobody near you listens."));
		return;
	}
	tell(s, "You", said);
	g_string_append_printf(prompt, "It is about %" G_GUINT64_FORMAT " o'clock.\n", hour);
	t = talk_of(self, key, FALSE);
	if (t != NULL && t->lines->len > 0)
	{
		g_string_append(prompt, "What was said between you before:\n");
		for (i = 0; i < t->lines->len; i++)
			g_string_append_printf(prompt, "%s\n", (const gchar *)g_ptr_array_index(t->lines, i));
	}
	g_string_append_printf(prompt, "Now the player says: %s\nAnswer as yourself.", said);
	a = g_new0(Answer, 1);
	a->key = g_strdup(key);
	a->speaker = g_strdup(shown);
	a->said = g_strdup(said);
	memcpy(a->at, at, sizeof(at));
	if (craft_ai_speak(self, s->name, prompt->str, answered, a, answer_free, &why))
		return;
	/* nobody to think it up: what they always say */
	if (CRAFT_IS_HUMAN(best))
		craft_residents_interact(self, s->region, s, best, TRUE);
	else
		tell(s, shown, "Are you buying?");
}

/* ── talks.yaml ──────────────────────────────────────────────────────── */

/**
 * craft_talk_save: (skip)
 * @self: the server
 */
void
craft_talk_save(
	CraftServer *self
){
	g_autofree gchar *path = NULL;
	g_autoptr(GString) out = NULL;
	g_autoptr(GError) error = NULL;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint i;

	if (self->talks == NULL || self->world_dir == NULL || !self->talks->dirty)
		return;
	path = g_build_filename(self->world_dir, "talks.yaml", NULL);
	out = g_string_new("# What was said between players and the people they met (0.92).  Written by the server.\ntalks:\n");
	g_hash_table_iter_init(&iter, self->talks->talks);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		const Talk *t = v;
		g_autofree gchar *key = craft_net_yaml_quote(k);

		g_string_append_printf(out, "  - who: %s\n    day: %" G_GUINT64_FORMAT "\n    lines:\n", key, t->day);
		for (i = 0; i < t->lines->len; i++)
		{
			g_autofree gchar *line = craft_net_yaml_quote(g_ptr_array_index(t->lines, i));

			g_string_append_printf(out, "      - %s\n", line);
		}
	}
	if (!g_file_set_contents_full(path, out->str, (gssize)out->len, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error))
		g_message("librecraft: cannot save %s: %s", path, error->message);
	else
		self->talks->dirty = FALSE;
}

/**
 * craft_talk_load: (skip)
 * @self: the server
 *
 * A file that cannot be read is no reason not to open a world: people have
 * forgotten, then.
 */
void
craft_talk_load(
	CraftServer *self
){
	g_autofree gchar *path = NULL;
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) error = NULL;
	YamlNode *root;
	YamlSequence *list;
	guint i;
	guint k;

	if (self->talks == NULL || self->world_dir == NULL)
		return;
	path = g_build_filename(self->world_dir, "talks.yaml", NULL);
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, &error))
	{
		g_message("librecraft: %s: %s", path, error->message);
		return;
	}
	root = yaml_parser_get_root(parser);
	list = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "talks") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && i < TALKS_MOST; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		const gchar *who = (m != NULL && yaml_mapping_has_member(m, "who")) ? yaml_mapping_get_string_member(m, "who") : NULL;
		YamlSequence *lines = (m != NULL && yaml_mapping_has_member(m, "lines")) ? yaml_mapping_get_sequence_member(m, "lines") : NULL;
		Talk *t;

		if (who == NULL || strlen(who) > 120 || strchr(who, '|') == NULL)
			continue;
		t = talk_of(self, who, TRUE);
		t->day = yaml_mapping_has_member(m, "day") ? (guint64)MAX(yaml_mapping_get_int_member(m, "day"), 0) : 0;
		for (k = 0; lines != NULL && k < yaml_sequence_get_length(lines) && k < LINES; k++)
		{
			const gchar *line = yaml_sequence_get_string_element(lines, k);

			if (line != NULL)
				g_ptr_array_add(t->lines, clean(line, LINE_MOST + 32));
		}
	}
}
