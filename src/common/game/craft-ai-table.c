/* craft-ai-table.c - what compute buys of AI, and the owner's daily limits
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two limits stand side by side.  Inside the game a player's GPU compute
 * decides which model answers and how fast (CraftAiTable, data/ai.yaml).
 * Outside it every answer spends the server owner's own account, so the
 * owner sets what a real day may cost (CraftAiLedger).  However much is
 * built in the game, the second one holds.
 *
 * The ledger takes a request's largest possible size before it starts and
 * gives back what was not used: many requests at once cannot run past the
 * limit together.
 */
#include "librecraft.h"

#include <string.h>

/* ── tiers ───────────────────────────────────────────────────────────── */

struct _CraftAiTable
{
	GObject    parent_instance;

	GPtrArray *tiers;    /* (element-type CraftAiTier) (owned), least first */
};

G_DEFINE_FINAL_TYPE(CraftAiTable, craft_ai_table, G_TYPE_OBJECT)

static const gchar *const tool_names[] = { "read", "code", "operate", "build" };

static void
tier_free(
	gpointer data
){
	CraftAiTier *t = data;

	g_free(t->name);
	g_free(t->provider);
	g_free(t->model);
	g_free(t->effort);
	g_free(t);
}

static void
craft_ai_table_finalize(
	GObject *object
){
	g_ptr_array_unref(CRAFT_AI_TABLE(object)->tiers);
	G_OBJECT_CLASS(craft_ai_table_parent_class)->finalize(object);
}

static void
craft_ai_table_class_init(
	CraftAiTableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_ai_table_finalize;
}

static void
craft_ai_table_init(
	CraftAiTable *self
){
	self->tiers = g_ptr_array_new_with_free_func(tier_free);
}

/* a word that may go onto a command line: letters, digits and . _ : / - ,
 * not beginning like an option */
static gboolean
plain_word(
	const gchar *text
){
	return text != NULL && g_ascii_isalnum(*text) && strlen(text) <= 100 &&
	       strspn(text, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._:/-") == strlen(text);
}

static const gchar *
word_of(
	YamlMapping *m,
	const gchar *key
){
	return yaml_mapping_has_member(m, key) ? yaml_mapping_get_string_member(m, key) : NULL;
}

static gdouble
number_of(
	YamlMapping *m,
	const gchar *key
){
	return yaml_mapping_has_member(m, key) ? yaml_mapping_get_double_member(m, key) : 0.0;
}

/**
 * craft_ai_table_load:
 * @data_dir: the data directory
 * @error: return location for a #GError
 *
 * Reads ai.yaml.
 *
 * Returns: (transfer full) (nullable): the tiers
 */
CraftAiTable *
craft_ai_table_load(
	const gchar  *data_dir,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(data_dir, "ai.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(CraftAiTable) self = g_object_new(CRAFT_TYPE_AI_TABLE, NULL);
	YamlNode *root;
	YamlSequence *list = NULL;
	gdouble last = -1.0;
	guint i;

	if (!yaml_parser_load_from_file(parser, path, error))
		return NULL;
	root = yaml_parser_get_root(parser);
	if (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
		list = yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "tiers");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		CraftAiTier *t;
		const gchar *tools;
		guint k;

		if (m == NULL)
			continue;
		tools = word_of(m, "tools");
		for (k = 0; k < G_N_ELEMENTS(tool_names) && g_strcmp0(tool_names[k], tools) != 0; k++)
			;
		/* Fix: CWE-88 - these words become arguments of a program */
		if (word_of(m, "name") == NULL || k == G_N_ELEMENTS(tool_names) || !plain_word(word_of(m, "provider")) ||
		    !plain_word(word_of(m, "model")) || !plain_word(word_of(m, "effort")) || number_of(m, "gpu") <= last ||
		    number_of(m, "jobs") < 1.0 || number_of(m, "words") < 1.0 || number_of(m, "cost") < 0.0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY,
			            "%s: tier %u needs name, provider, model, effort, tools, jobs and words, and more gpu than the one before", path, i + 1);
			return NULL;
		}
		t = g_new0(CraftAiTier, 1);
		t->name = g_strdup(word_of(m, "name"));
		t->provider = g_strdup(word_of(m, "provider"));
		t->model = g_strdup(word_of(m, "model"));
		t->effort = g_strdup(word_of(m, "effort"));
		t->gpu = last = number_of(m, "gpu");
		t->jobs = (guint)MIN(number_of(m, "jobs"), 64.0);
		t->words = (guint)MIN(number_of(m, "words"), 200000.0);
		t->cost = number_of(m, "cost");
		t->tools = (CraftAiTools)k;
		t->free = yaml_mapping_has_member(m, "free") && yaml_mapping_get_boolean_member(m, "free");
		g_ptr_array_add(self->tiers, t);
	}
	if (self->tiers->len == 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s has no tiers", path);
		return NULL;
	}
	return g_steal_pointer(&self);
}

/**
 * craft_ai_table_get_n_tiers:
 * @self: the tiers
 *
 * Returns: how many there are
 */
guint
craft_ai_table_get_n_tiers(
	CraftAiTable *self
){
	g_return_val_if_fail(CRAFT_IS_AI_TABLE(self), 0);

	return self->tiers->len;
}

/**
 * craft_ai_table_get_tier: (skip)
 * @self: the tiers
 * @index: which, the least first
 *
 * Returns: (transfer none) (nullable): it
 */
const CraftAiTier *
craft_ai_table_get_tier(
	CraftAiTable *self,
	guint         index
){
	g_return_val_if_fail(CRAFT_IS_AI_TABLE(self), NULL);

	return (index < self->tiers->len) ? g_ptr_array_index(self->tiers, index) : NULL;
}

/**
 * craft_ai_table_tier_for: (skip)
 * @self: the tiers
 * @gpu: TF of GPU compute within reach
 *
 * Returns: (transfer none) (nullable): the best tier that buys, %NULL when
 *   it is too little for any
 */
const CraftAiTier *
craft_ai_table_tier_for(
	CraftAiTable *self,
	gdouble       gpu
){
	guint i;

	g_return_val_if_fail(CRAFT_IS_AI_TABLE(self), NULL);

	for (i = self->tiers->len; i > 0; i--)
		if (gpu >= ((const CraftAiTier *)g_ptr_array_index(self->tiers, i - 1))->gpu)
			return g_ptr_array_index(self->tiers, i - 1);
	return NULL;
}

/**
 * craft_ai_tier_seconds: (skip)
 * @tier: a tier
 * @tokens: how long an answer is
 * @gpu: TF working on it
 *
 * Returns: the seconds it takes in the game; 0 where the tier is free
 */
gdouble
craft_ai_tier_seconds(
	const CraftAiTier *tier,
	guint64            tokens,
	gdouble            gpu
){
	g_return_val_if_fail(tier != NULL, 0.0);

	if (tier->free || tier->cost <= 0.0)
		return 0.0;
	return (gdouble)tokens / 1000.0 * tier->cost / MAX(gpu, 0.001);
}

/* ── the ledger ──────────────────────────────────────────────────────── */

typedef struct
{
	guint64 requests;
	guint64 tokens;
} Spent;

struct _CraftAiLedger
{
	GObject     parent_instance;

	gint64      day;
	Spent       all;
	GHashTable *players;    /* lower case name → Spent (owned) */
};

G_DEFINE_FINAL_TYPE(CraftAiLedger, craft_ai_ledger, G_TYPE_OBJECT)

static void
craft_ai_ledger_finalize(
	GObject *object
){
	g_hash_table_unref(CRAFT_AI_LEDGER(object)->players);
	G_OBJECT_CLASS(craft_ai_ledger_parent_class)->finalize(object);
}

static void
craft_ai_ledger_class_init(
	CraftAiLedgerClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_ai_ledger_finalize;
}

static void
craft_ai_ledger_init(
	CraftAiLedger *self
){
	self->players = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

/**
 * craft_ai_ledger_new:
 *
 * Returns: (transfer full): an empty ledger; whoever shares one between
 *   threads locks it
 */
CraftAiLedger *
craft_ai_ledger_new(void)
{
	return g_object_new(CRAFT_TYPE_AI_LEDGER, NULL);
}

/* a new day begins at nothing.  A clock set back a day does not: that would
 * hand out the same day twice.  One set back further was wrong before, and
 * waiting for its date would shut everybody out */
static void
turn_to(
	CraftAiLedger *self,
	gint64         day
){
	if (day <= self->day && day >= self->day - 1)
		return;
	self->day = day;
	memset(&self->all, 0, sizeof(self->all));
	g_hash_table_remove_all(self->players);
}

static Spent *
spent_of(
	CraftAiLedger *self,
	const gchar   *player
){
	g_autofree gchar *key = g_utf8_strdown(player, -1);
	Spent *s = g_hash_table_lookup(self->players, key);

	if (s == NULL)
	{
		s = g_new0(Spent, 1);
		g_hash_table_insert(self->players, g_steal_pointer(&key), s);
	}
	return s;
}

static gboolean
within(
	guint64 spent,
	guint64 more,
	guint64 limit
){
	return limit == 0 || (spent <= limit && more <= limit - spent);
}

/**
 * craft_ai_ledger_reserve: (skip)
 * @self: the ledger
 * @limits: what a day may cost
 * @player: who asks
 * @tokens: the most the answer may take
 * @day: the real day, counted from any fixed one
 *
 * Takes a request and its largest size off the day.
 *
 * Returns: whether there was room; if not, nothing is taken
 */
gboolean
craft_ai_ledger_reserve(
	CraftAiLedger       *self,
	const CraftAiLimits *limits,
	const gchar         *player,
	guint64              tokens,
	gint64               day
){
	Spent *s;

	g_return_val_if_fail(CRAFT_IS_AI_LEDGER(self), FALSE);
	g_return_val_if_fail(limits != NULL && player != NULL, FALSE);

	turn_to(self, day);
	s = spent_of(self, player);
	if (!within(self->all.requests, 1, limits->requests) || !within(self->all.tokens, tokens, limits->tokens) ||
	    !within(s->requests, 1, limits->player_requests) || !within(s->tokens, tokens, limits->player_tokens))
		return FALSE;
	self->all.requests++;
	self->all.tokens += tokens;
	s->requests++;
	s->tokens += tokens;
	return TRUE;
}

/**
 * craft_ai_ledger_reserve_more: (skip)
 * @self: the ledger
 * @limits: what a day may cost
 * @player: who asked
 * @tokens: how many more the answer turns out to take
 * @day: the day it was reserved
 *
 * For an answer under way that grows.  One that began before midnight
 * belongs to a day that is over, and counts no more.
 *
 * Returns: whether there was room; if not, nothing is taken
 */
gboolean
craft_ai_ledger_reserve_more(
	CraftAiLedger       *self,
	const CraftAiLimits *limits,
	const gchar         *player,
	guint64              tokens,
	gint64               day
){
	Spent *s;

	g_return_val_if_fail(CRAFT_IS_AI_LEDGER(self), FALSE);
	g_return_val_if_fail(limits != NULL && player != NULL, FALSE);

	if (day != self->day)
		return TRUE;
	s = spent_of(self, player);
	if (!within(self->all.tokens, tokens, limits->tokens) || !within(s->tokens, tokens, limits->player_tokens))
		return FALSE;
	self->all.tokens += tokens;
	s->tokens += tokens;
	return TRUE;
}

/**
 * craft_ai_ledger_settle: (skip)
 * @self: the ledger
 * @player: who asked
 * @reserved: what craft_ai_ledger_reserve() took
 * @used: what it really was; more than @reserved counts in full
 * @day: the day it was taken
 *
 * Puts the real size in the place of the largest.  An answer that ends
 * after midnight changes nothing: its day is over.
 */
void
craft_ai_ledger_settle(
	CraftAiLedger *self,
	const gchar   *player,
	guint64        reserved,
	guint64        used,
	gint64         day
){
	Spent *s;

	g_return_if_fail(CRAFT_IS_AI_LEDGER(self));
	g_return_if_fail(player != NULL);

	if (day != self->day)
		return;
	s = spent_of(self, player);
	self->all.tokens = self->all.tokens - MIN(reserved, self->all.tokens) + used;
	s->tokens = s->tokens - MIN(reserved, s->tokens) + used;
}

/**
 * craft_ai_ledger_get_usage:
 * @self: the ledger
 * @player: (nullable): a player, %NULL for the whole server
 * @day: today
 * @requests: (out): requests so far
 * @tokens: (out): tokens so far, those under way at their largest
 */
void
craft_ai_ledger_get_usage(
	CraftAiLedger *self,
	const gchar   *player,
	gint64         day,
	guint64       *requests,
	guint64       *tokens
){
	const Spent *s;

	g_return_if_fail(CRAFT_IS_AI_LEDGER(self));

	turn_to(self, day);
	s = (player != NULL) ? spent_of(self, player) : &self->all;
	*requests = s->requests;
	*tokens = s->tokens;
}

/**
 * craft_ai_ledger_save:
 * @self: the ledger
 *
 * Returns: (transfer floating): its state, for the world; a restart is no
 *   new day
 */
GVariant *
craft_ai_ledger_save(
	CraftAiLedger *self
){
	GVariantBuilder b;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	g_return_val_if_fail(CRAFT_IS_AI_LEDGER(self), NULL);

	g_variant_builder_init(&b, G_VARIANT_TYPE("a(stt)"));
	g_hash_table_iter_init(&iter, self->players);
	while (g_hash_table_iter_next(&iter, &k, &v))
		g_variant_builder_add(&b, "(stt)", k, ((Spent *)v)->requests, ((Spent *)v)->tokens);
	return g_variant_new("(xtta(stt))", self->day, self->all.requests, self->all.tokens, &b);
}

/**
 * craft_ai_ledger_restore:
 * @self: the ledger
 * @state: what craft_ai_ledger_save() gave
 *
 * Takes a saved state; one of another shape is left alone.
 */
void
craft_ai_ledger_restore(
	CraftAiLedger *self,
	GVariant      *state
){
	g_autoptr(GVariantIter) list = NULL;
	const gchar *name;
	guint64 requests;
	guint64 tokens;

	g_return_if_fail(CRAFT_IS_AI_LEDGER(self));

	if (state == NULL || !g_variant_is_of_type(state, G_VARIANT_TYPE("(xtta(stt))")))
		return;
	g_hash_table_remove_all(self->players);
	g_variant_get(state, "(xtta(stt))", &self->day, &self->all.requests, &self->all.tokens, &list);
	while (g_variant_iter_next(list, "(&stt)", &name, &requests, &tokens))
	{
		Spent *s = spent_of(self, name);

		s->requests = requests;
		s->tokens = tokens;
	}
}
