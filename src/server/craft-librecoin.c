/* craft-librecoin.c - mining librecoin and the exchange (0.91)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Nothing is really computed: racks say once a second what graphics work
 * they had left over (craft_librecoin_work()), and every hour of the game's
 * day the world's reward is shared out by that, everybody else in the world
 * (data/librecoin.yaml: network) having a share too.  What a player has
 * earned adds up in the pool and goes to their account at the end of the
 * day, in whole librecoin: a line in the ledger a day, not one an hour.
 *
 * The exchange has all the librecoin and coins it needs; its price moves
 * with what players buy and sell (craft-librecoin-rules.c).
 *
 * Threads: one lock.  Racks report on region threads, the hour ends on the
 * global tick, buttons are pressed on region threads.  Under it only the
 * economy's lock is taken.
 *
 * Saved in economy.yaml with the ledger, in one write.
 */
#include "craft-server-private.h"
#include "craft-economy.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

#define BANK         "@bank"
#define MAX_MINERS   (10000u)
#define REACH        (5)          /* blocks to an exchange terminal */
#define MOST_TRADE   (100000)     /* librecoin at once */

typedef struct
{
	gchar    *shown;       /* (owned) the name as written */
	gdouble   work;        /* TF-seconds this hour */
	gdouble   pending;     /* librecoin in the pool */
	gboolean  spare;       /* servers for anything mine too when nothing else needs them */
} Miner;

struct _CraftLibrecoin
{
	GMutex               lock;
	gboolean             on;         /* else only kept: nothing is mined or traded */
	CraftLibrecoinRules  rules;
	GHashTable          *miners;     /* name, lower case → Miner */
	gdouble              moved;      /* bought less sold: the price */
	guint64              hour;       /* paid out so far */
	guint                seconds;    /* of this hour */
	guint                length;     /* seconds of an hour */
};

static void
miner_free(
	gpointer data
){
	Miner *m = data;

	g_free(m->shown);
	g_free(m);
}

/* under the lock; NULL only when the world has too many */
static Miner *
miner_of(
	CraftLibrecoin *l,
	const gchar    *name
){
	g_autofree gchar *key = g_utf8_strdown(name, -1);
	Miner *m = g_hash_table_lookup(l->miners, key);

	if (m == NULL && g_hash_table_size(l->miners) < MAX_MINERS)
	{
		m = g_new0(Miner, 1);
		m->shown = g_strdup(name);
		g_hash_table_insert(l->miners, g_steal_pointer(&key), m);
	}
	return m;
}

/* the same without making one */
static Miner *
miner_find(
	CraftLibrecoin *l,
	const gchar    *name
){
	g_autofree gchar *key = g_utf8_strdown(name, -1);

	return g_hash_table_lookup(l->miners, key);
}

/**
 * craft_librecoin_init: (skip)
 * @self: the server
 *
 * @error: return location for a #GError
 *
 * Reads the rules.  With server.librecoin.enabled off nothing is mined or
 * traded, but what players have in the pool is kept (and saved again).
 *
 * Fix: CWE-404 - it used to be forgotten with the next save.
 *
 * Returns: %FALSE when data/librecoin.yaml makes no sense
 */
gboolean
craft_librecoin_init(
	CraftServer  *self,
	GError      **error
){
	CraftLibrecoin *l = g_new0(CraftLibrecoin, 1);

	if (!craft_librecoin_rules_load(&l->rules, craft_get_data_dir(), error))
	{
		g_free(l);
		return FALSE;
	}
	l->on = craft_config_get_boolean(self->config, "server.librecoin.enabled");
	g_mutex_init(&l->lock);
	l->miners = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, miner_free);
	l->length = (guint)craft_config_get_int(self->config, "server.librecoin.hour_seconds");
	self->librecoin = l;
	return TRUE;
}

/**
 * craft_librecoin_is_on: (skip)
 * @self: the server
 *
 * Returns: whether there is librecoin in this world
 */
gboolean
craft_librecoin_is_on(
	CraftServer *self
){
	return self->librecoin != NULL && self->librecoin->on;
}

/**
 * craft_librecoin_free: (skip)
 * @self: the server, its regions stopped
 */
void
craft_librecoin_free(
	CraftServer *self
){
	if (self->librecoin == NULL)
		return;
	g_hash_table_unref(self->librecoin->miners);
	g_mutex_clear(&self->librecoin->lock);
	g_free(self->librecoin);
	self->librecoin = NULL;
}

/**
 * craft_librecoin_work: (skip)
 * @self: the server
 * @owner: whose rack
 * @kept: TF-seconds of servers kept for mining
 * @spare: TF-seconds nothing else needed of servers for anything
 * @any: (out): whether servers for anything are to mine
 *
 * Once a second from every loaded rack, on its region's thread.
 *
 * Returns: whether there is anything to mine at all
 */
gboolean
craft_librecoin_work(
	CraftServer *self,
	const gchar *owner,
	gdouble      kept,
	gdouble      spare,
	gboolean    *any
){
	CraftLibrecoin *l = self->librecoin;
	Miner *m;

	*any = FALSE;
	if (l == NULL || !l->on || owner == NULL)
		return FALSE;
	g_mutex_lock(&l->lock);
	m = miner_of(l, owner);
	if (m != NULL)
	{
		gdouble work = kept + (m->spare ? spare : 0.0);

		if (isfinite(work) && work > 0.0)
			m->work += work;
		*any = m->spare;
	}
	g_mutex_unlock(&l->lock);
	return m != NULL;
}

/**
 * craft_librecoin_day_reward: (skip)
 * @self: the server
 *
 * Returns: librecoin the world pays out in a day now
 */
gdouble
craft_librecoin_day_reward(
	CraftServer *self
){
	CraftLibrecoin *l = self->librecoin;
	gdouble r = 0.0;

	if (l == NULL || !l->on)
		return 0.0;
	g_mutex_lock(&l->lock);
	r = craft_librecoin_rules_reward(&l->rules, l->hour) * l->rules.hours;
	g_mutex_unlock(&l->lock);
	return r;
}

/* the end of an hour; under the lock */
static void
share_out(
	CraftServer    *self,
	CraftLibrecoin *l
){
	gdouble all = craft_librecoin_rules_network(&l->rules, l->hour) * l->length;
	gdouble reward = craft_librecoin_rules_reward(&l->rules, l->hour);
	gboolean day;
	GHashTableIter iter;
	gpointer v;

	l->hour++;
	day = l->hour % l->rules.hours == 0;
	g_hash_table_iter_init(&iter, l->miners);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		all += ((Miner *)v)->work;
	g_hash_table_iter_init(&iter, l->miners);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Miner *m = v;
		gint64 whole;

		if (all > 0.0)
			m->pending += reward * m->work / all;
		if (day && m->work <= 0.0 && m->pending <= 0.0 && !m->spare)
		{
			g_hash_table_iter_remove(&iter);
			continue;
		}
		m->work = 0.0;
		whole = (gint64)floor(m->pending);
		/* (a frozen account's stays in the pool) */
		if (day && whole >= 1 && craft_economy_transfer_in(self, CRAFT_CURRENCY_LIBRECOIN, BANK, m->shown, whole, "mined", NULL))
		{
			CraftSession *s = craft_server_find_session(self, m->shown);

			m->pending -= (gdouble)whole;
			if (s != NULL)
			{
				g_autofree gchar *line = g_strdup_printf("Your racks mined %" G_GINT64_FORMAT " librecoin today.", whole);

				craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
				craft_session_sound(s, "librecoin");
			}
		}
	}
	l->moved = craft_librecoin_rules_settle(&l->rules, l->moved);
}

/**
 * craft_librecoin_tick: (skip)
 * @self: the server (its global tick)
 */
void
craft_librecoin_tick(
	CraftServer *self
){
	CraftLibrecoin *l = self->librecoin;

	if (l == NULL || !l->on || self->ticks % MAX(self->tick_rate, 1u) != 0)
		return;
	g_mutex_lock(&l->lock);
	if (++l->seconds >= l->length)
	{
		l->seconds = 0;
		share_out(self, l);
	}
	g_mutex_unlock(&l->lock);
}

/* ── the exchange ────────────────────────────────────────────────────── */

/**
 * craft_librecoin_trade: (skip)
 * @self: the server
 * @name: a player at an exchange terminal
 * @count: librecoin to buy; less than nothing: to sell
 *
 * Any thread, no lock held.
 *
 * Returns: (transfer full): what to tell them
 */
gchar *
craft_librecoin_trade(
	CraftServer *self,
	const gchar *name,
	gint64       count
){
	CraftLibrecoin *l = self->librecoin;
	gboolean buys = count > 0;
	gint64 n = ABS(count);
	gint64 coins;
	gchar *why = NULL;

	if (l == NULL || !l->on)
		return g_strdup("There is no librecoin in this world.");
	if (n < 1 || n > MOST_TRADE)
		return g_strdup_printf("One to %d librecoin at once.", MOST_TRADE);
	g_mutex_lock(&l->lock);
	coins = buys ? craft_librecoin_rules_cost(&l->rules, l->moved, n) : craft_librecoin_rules_worth(&l->rules, l->moved, n);
	if (coins < 1)
	{
		g_mutex_unlock(&l->lock);
		return g_strdup(buys ? "The exchange has not that many now." : "The exchange does not take that many now.");
	}
	/*
	 * What is given first, then what is got; when that fails (an account
	 * that is full) the first is undone.  The price moves only with a trade
	 * that was made.
	 */
	if (!craft_economy_transfer_in(self, buys ? CRAFT_CURRENCY_COIN : CRAFT_CURRENCY_LIBRECOIN, name, BANK, buys ? coins : n, "exchange", &why))
	{
		g_mutex_unlock(&l->lock);
		return why != NULL ? why : g_strdup("The bank refuses.");
	}
	if (!craft_economy_transfer_in(self, buys ? CRAFT_CURRENCY_LIBRECOIN : CRAFT_CURRENCY_COIN, BANK, name, buys ? n : coins, "exchange", &why))
	{
		craft_economy_transfer_in(self, buys ? CRAFT_CURRENCY_COIN : CRAFT_CURRENCY_LIBRECOIN, BANK, name, buys ? coins : n, "exchange undone", NULL);
		g_mutex_unlock(&l->lock);
		return why != NULL ? why : g_strdup("The bank refuses.");
	}
	l->moved += (gdouble)count;
	g_mutex_unlock(&l->lock);
	return g_strdup_printf("%s %" G_GINT64_FORMAT " librecoin for %" G_GINT64_FORMAT " coins. You have %" G_GINT64_FORMAT " librecoin and %"
	                       G_GINT64_FORMAT " coins.", buys ? "Bought" : "Sold", n, coins,
	                       craft_economy_balance_in(self, CRAFT_CURRENCY_LIBRECOIN, name), craft_economy_balance(self, name));
}

/*
 * The exchange's terminal: prices and buttons.  It holds nothing.
 */
struct _CraftExchangeTerminal
{
	CraftBlockEntity parent_instance;
};

G_DEFINE_FINAL_TYPE(CraftExchangeTerminal, craft_exchange_terminal, CRAFT_TYPE_BLOCK_ENTITY)

static const gint amounts[] = { 1, 10, 100, 1000 };

static void
craft_exchange_terminal_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftServer *server = craft_server_get_default();
	CraftLibrecoin *l = (server != NULL) ? server->librecoin : NULL;
	guint i;

	(void)entity;
	g_variant_dict_insert(props, "title", "s", "Librecoin exchange");
	if (l == NULL || !l->on)
	{
		g_variant_dict_insert(props, "text:closed in this world", "s", "");
		return;
	}
	g_mutex_lock(&l->lock);
	{
		g_autofree gchar *rate = g_strdup_printf("text:A librecoin is %.2f coins now", craft_librecoin_rules_rate(&l->rules, l->moved));

		g_variant_dict_insert(props, rate, "s", "");
	}
	for (i = 0; i < G_N_ELEMENTS(amounts); i++)
	{
		gint64 cost = craft_librecoin_rules_cost(&l->rules, l->moved, amounts[i]);
		gint64 worth = craft_librecoin_rules_worth(&l->rules, l->moved, amounts[i]);
		g_autofree gchar *line = g_strdup_printf("text:x%4d   buy %" G_GINT64_FORMAT "   sell %" G_GINT64_FORMAT, amounts[i], cost, worth);
		g_autofree gchar *buy = g_strdup_printf("button:%u:buy%d", i, amounts[i]);
		g_autofree gchar *sell = g_strdup_printf("button:%u:sell%d", i + 4, amounts[i]);
		g_autofree gchar *buys = g_strdup_printf("Buy %d", amounts[i]);
		g_autofree gchar *sells = g_strdup_printf("Sell %d", amounts[i]);

		g_variant_dict_insert(props, line, "s", "");
		g_variant_dict_insert(props, buy, "s", buys);
		g_variant_dict_insert(props, sell, "s", sells);
	}
	g_mutex_unlock(&l->lock);
}

static void
craft_exchange_terminal_class_init(
	CraftExchangeTerminalClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	be->kind = "exchange";
	be->describe = craft_exchange_terminal_describe;
}

static void
craft_exchange_terminal_init(
	CraftExchangeTerminal *self
){
	(void)self;
}

/**
 * craft_exchange_terminal_new: (skip)
 *
 * Returns: (transfer full): an exchange terminal's entity
 */
CraftBlockEntity *
craft_exchange_terminal_new(void)
{
	return g_object_new(CRAFT_TYPE_EXCHANGE_TERMINAL, NULL);
}

/**
 * craft_librecoin_is_exchange: (skip)
 * @entity: (nullable): a block's entity
 *
 * Returns: whether it is an exchange terminal: open to everybody
 */
gboolean
craft_librecoin_is_exchange(
	CraftBlockEntity *entity
){
	return entity != NULL && CRAFT_IS_EXCHANGE_TERMINAL(entity);
}

/**
 * craft_librecoin_window_action: (skip)
 * @self: the server
 * @s: who pressed it
 * @entity: what their window shows
 * @id: the button
 *
 * On the player's region thread.
 *
 * Returns: whether it was an exchange terminal's
 */
gboolean
craft_librecoin_window_action(
	CraftServer      *self,
	CraftSession     *s,
	CraftBlockEntity *entity,
	const gchar      *id
){
	g_autofree gchar *line = NULL;
	gint sign = g_str_has_prefix(id, "buy") ? 1 : g_str_has_prefix(id, "sell") ? -1 : 0;
	guint i;

	if (!CRAFT_IS_EXCHANGE_TERMINAL(entity))
		return FALSE;
	for (i = 0; sign != 0 && i < G_N_ELEMENTS(amounts); i++)
	{
		g_autofree gchar *n = g_strdup_printf("%d", amounts[i]);

		if (g_strcmp0(id + (sign > 0 ? 3 : 4), n) != 0)
			continue;
		/* Fix: CWE-770 - at a hand's pace: every trade is lines in the ledger */
		if (g_get_monotonic_time() - s->traded_at < G_USEC_PER_SEC / 4)
			break;
		s->traded_at = g_get_monotonic_time();
		line = craft_librecoin_trade(self, s->name, (gint64)sign * amounts[i]);
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
		craft_session_sound(s, "exchange");
		s->container_dirty = TRUE;
		break;
	}
	return TRUE;
}

/* ── /librecoin ──────────────────────────────────────────────────────── */

static void say (CraftSession *to, const gchar *format, ...) G_GNUC_PRINTF(2, 3);

static void
say(
	CraftSession *to,
	const gchar  *format,
	...
){
	g_autofree gchar *line = NULL;
	va_list args;

	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	if (to != NULL)
		craft_session_send(to, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	else
		g_message("%s", line);
}

static gboolean
whole(
	const gchar *text,
	gint64      *out
){
	return g_ascii_string_to_signed(text, 10, 1, G_GINT64_CONSTANT(1000000000000), out, NULL);
}

/**
 * craft_librecoin_command: (skip)
 * @self: the server
 * @from: (nullable): who asks, %NULL for the console
 * @op: whether they are an operator
 * @argc: words after /librecoin
 * @argv: them
 *
 * /librecoin, mine on|off, send PLAYER N, buy N, sell N; for operators
 * grant PLAYER N.  The global tick (the regions resting).
 */
void
craft_librecoin_command(
	CraftServer   *self,
	CraftSession  *from,
	gboolean       op,
	gint           argc,
	gchar        **argv
){
	CraftLibrecoin *l = self->librecoin;
	const gchar *sub = (argc > 0) ? argv[0] : "";
	g_autofree gchar *why = NULL;
	gint64 n = 0;

	if (l == NULL || !l->on)
		say(from, "There is no librecoin in this world.");
	else if (g_strcmp0(sub, "grant") == 0 && op && argc == 3 && argv[1][0] != '@' && whole(argv[2], &n))
	{
		if (craft_economy_transfer_in(self, CRAFT_CURRENCY_LIBRECOIN, BANK, argv[1], n, "granted", &why))
			say(from, "Granted %s %" G_GINT64_FORMAT " librecoin.", argv[1], n);
		else
			say(from, "%s", why);
	}
	else if (from == NULL)
		say(from, "librecoin: grant PLAYER N");
	else if (argc == 0)
	{
		gdouble mine = 0.0;
		gdouble pending = 0.0;
		gdouble all = 0.0;
		gboolean spare = FALSE;
		gdouble days;
		GHashTableIter iter;
		gpointer v;

		g_mutex_lock(&l->lock);
		{
			const Miner *m = miner_find(l, from->name);

			mine = (m != NULL) ? m->work / MAX(l->seconds, 1u) : 0.0;
			pending = (m != NULL) ? m->pending : 0.0;
			spare = m != NULL && m->spare;
		}
		g_hash_table_iter_init(&iter, l->miners);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			all += ((Miner *)v)->work / MAX(l->seconds, 1u);
		all += craft_librecoin_rules_network(&l->rules, l->hour);
		days = l->rules.halving - fmod((gdouble)l->hour / l->rules.hours, l->rules.halving);
		say(from, "You have %" G_GINT64_FORMAT " librecoin, and %.2f in the pool until the day's end.",
		    craft_economy_balance_in(self, CRAFT_CURRENCY_LIBRECOIN, from->name), pending);
		say(from, "Mining: %.0f TF of yours, %.0f TF in all: %.1f of the %.0f a day. The reward halves in %.0f days.", mine, all,
		    all > 0.0 ? craft_librecoin_rules_reward(&l->rules, l->hour) * l->rules.hours * mine / all : 0.0,
		    craft_librecoin_rules_reward(&l->rules, l->hour) * l->rules.hours, ceil(days));
		say(from, "One is %.2f coins now. Servers for anything %s (/librecoin mine on or off).",
		    craft_librecoin_rules_rate(&l->rules, l->moved), spare ? "mine when nothing needs them" : "do not mine");
		g_mutex_unlock(&l->lock);
	}
	else if (g_strcmp0(sub, "dealers") == 0 && argc == 1)
		craft_dealers_tell(self, from);
	else if (g_strcmp0(sub, "mine") == 0 && argc == 2 && (g_strcmp0(argv[1], "on") == 0 || g_strcmp0(argv[1], "off") == 0))
	{
		gboolean on = g_strcmp0(argv[1], "on") == 0;
		Miner *m;

		g_mutex_lock(&l->lock);
		m = on ? miner_of(l, from->name) : miner_find(l, from->name);
		if (m != NULL)
			m->spare = on;
		g_mutex_unlock(&l->lock);
		say(from, on ? "Servers for anything mine when nothing else needs them. They run at full power then."
		             : "Only servers kept for mining mine.");
	}
	/* Fix: CWE-840 - "@held" and "@bank" are accounts too, but nobody's to pay */
	else if (g_strcmp0(sub, "send") == 0 && argc == 3 && argv[1][0] != '@' && whole(argv[2], &n))
	{
		CraftSession *to = craft_server_find_session(self, argv[1]);

		if (!craft_economy_transfer_in(self, CRAFT_CURRENCY_LIBRECOIN, from->name, argv[1], n, "sent", &why))
			say(from, "%s", why);
		else
		{
			say(from, "Sent %s %" G_GINT64_FORMAT " librecoin.", argv[1], n);
			if (to != NULL)
				say(to, "%s sent you %" G_GINT64_FORMAT " librecoin.", from->name, n);
		}
	}
	else if ((g_strcmp0(sub, "buy") == 0 || g_strcmp0(sub, "sell") == 0) && argc == 2 && whole(argv[1], &n))
	{
		if (!craft_economy_near_block(self, from, "exchange_terminal", REACH))
			say(from, "Stand within five blocks of an exchange terminal.");
		else
		{
			g_autofree gchar *line = craft_librecoin_trade(self, from->name, *sub == 'b' ? n : -n);

			say(from, "%s", line);
		}
	}
	else
		say(from, "/librecoin, mine on|off, dealers, send PLAYER N, buy N, sell N%s", op ? ", grant PLAYER N" : "");
}

/* ── economy.yaml ────────────────────────────────────────────────────── */

/**
 * craft_librecoin_save: (skip)
 * @self: the server
 * @out: economy.yaml so far
 */
void
craft_librecoin_save(
	CraftServer *self,
	GString     *out
){
	CraftLibrecoin *l = self->librecoin;
	g_autoptr(GList) names = NULL;
	GList *k;
	gchar number[G_ASCII_DTOSTR_BUF_SIZE];

	if (l == NULL)
		return;
	g_mutex_lock(&l->lock);
	g_string_append_printf(out, "librecoin:\n  hour: %" G_GUINT64_FORMAT "\n  moved: %s\n  miners:\n", l->hour,
	                       g_ascii_formatd(number, sizeof(number), "%.6f", l->moved));
	names = g_list_sort(g_hash_table_get_keys(l->miners), (GCompareFunc)g_strcmp0);
	for (k = names; k != NULL; k = k->next)
	{
		const Miner *m = g_hash_table_lookup(l->miners, k->data);

		/* (names are letters, digits and _) */
		if (m->pending > 0.0 || m->spare)
			g_string_append_printf(out, "    - { player: \"%s\", pending: %s, spare: %s }\n", m->shown,
			                       g_ascii_formatd(number, sizeof(number), "%.6f", m->pending), m->spare ? "true" : "false");
	}
	g_mutex_unlock(&l->lock);
}

/**
 * craft_librecoin_load: (skip)
 * @self: the server
 * @top: economy.yaml
 */
void
craft_librecoin_load(
	CraftServer *self,
	YamlMapping *top
){
	CraftLibrecoin *l = self->librecoin;
	YamlMapping *m = yaml_mapping_has_member(top, "librecoin") ? yaml_mapping_get_mapping_member(top, "librecoin") : NULL;
	YamlSequence *list;
	gdouble d;
	guint i;

	if (l == NULL || m == NULL)
		return;
	g_mutex_lock(&l->lock);
	l->hour = (guint64)CLAMP(yaml_mapping_get_int_member(m, "hour"), 0, G_GINT64_CONSTANT(1000000000));
	d = yaml_mapping_has_member(m, "moved") ? yaml_mapping_get_double_member(m, "moved") : 0.0;
	l->moved = isfinite(d) ? CLAMP(d, -1e12, 1e12) : 0.0;
	list = yaml_mapping_has_member(m, "miners") ? yaml_mapping_get_sequence_member(m, "miners") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *e = yaml_sequence_get_mapping_element(list, i);
		const gchar *name = (e != NULL && yaml_mapping_has_member(e, "player")) ? yaml_mapping_get_string_member(e, "player") : NULL;
		Miner *who = (name != NULL && craft_claim_name_is_valid(name)) ? miner_of(l, name) : NULL;

		if (who == NULL)
			continue;
		d = yaml_mapping_has_member(e, "pending") ? yaml_mapping_get_double_member(e, "pending") : 0.0;
		who->pending = isfinite(d) ? CLAMP(d, 0.0, 1e9) : 0.0;
		who->spare = yaml_mapping_has_member(e, "spare") && yaml_mapping_get_boolean_member(e, "spare");
	}
	g_mutex_unlock(&l->lock);
}
