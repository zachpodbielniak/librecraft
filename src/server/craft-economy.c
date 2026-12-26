/* craft-economy.c - the player economy (0.50): accounts, the ledger,
 * payments, banking, vending machines, the market
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every player has an account of whole coins.  Coins (the item) go in and
 * out at a bank terminal (/bank deposit, /bank withdraw, standing within
 * five blocks of one); accounts pay each other with /pay, and vending
 * machines sell to buyers from their accounts into their owners'.  Every
 * change is a line in the ledger (economy.yaml): when, from whom, to whom,
 * how much and why; "@bank" is where deposited coins came from and
 * withdrawn ones go.  On loading, the ledger is replayed: the balances are
 * what it says, whatever the file's balances claim (a mismatch is logged).
 *
 * Coins are 64-bit integers, never floats; one payment is at most
 * server.economy.transfer_cap; an account never goes below nothing; an
 * operator may freeze one (/economy freeze NAME): it neither pays nor is
 * paid.
 *
 * Threads: the economy has its own lock.  Commands run on the global tick
 * (the regions resting: a player's inventory is safe to change there);
 * vending machines sell on their region's thread; the portal reads from
 * its own threads.
 */

#include "craft-server-private.h"
#include "craft-economy.h"

#include <math.h>
#include <string.h>

#define MAX_COINS        (G_GINT64_CONSTANT(1000000000000))  /* the most an account holds */
#define MAX_LEDGER       (200000u)
#define LEDGER_LOT       (2000u)    /* the oldest go so many at a time: moving the rest costs */
#define BANK_REACH       (5)
#define VEND_REACH       (5.0)
#define VEND_SLOTS       (9)
#define BANK             "@bank"
#define LIBRE            "#lc"      /* (0.91) after the name: no name has a '#' */
#define HELD             CRAFT_ECONOMY_HELD   /* (0.78) rewards and deposits held for jobs and rent */

typedef struct
{
	gint64  when;       /* unix seconds */
	gchar  *from;
	gchar  *to;
	gint64  amount;
	gchar  *why;
	CraftCurrency currency;   /* (0.91) */
} Entry;

typedef struct
{
	gint    pos[3];
	gchar  *owner;
	gchar  *item;       /* (nullable) what it sells */
	gint64  price;
	guint   stock;
	gint64  seen;
} Listing;

struct _CraftEconomy
{
	GMutex      lock;
	GHashTable *accounts;   /* name key → gint64* balance; librecoin's keys end in LIBRE */
	GHashTable *frozen;     /* name set */
	GPtrArray  *ledger;     /* (element-type Entry) */
	GHashTable *opening;    /* name key → gint64*: balances before the oldest kept line */
	GHashTable *listings;   /* block key → Listing: the vending machines seen */
	gboolean    dirty;
};

static void
entry_free(
	gpointer data
){
	Entry *e = data;

	g_free(e->from);
	g_free(e->to);
	g_free(e->why);
	g_free(e);
}

static void
listing_free(
	gpointer data
){
	Listing *l = data;

	g_free(l->owner);
	g_free(l->item);
	g_free(l);
}

/* an account's name: a player's (3-16 of A-Z, a-z, 0-9, _), the bank or what is held */
static gboolean
valid_account(
	const gchar *name
){
	gsize len = (name != NULL) ? strlen(name) : 0;
	gsize i;

	if (g_strcmp0(name, BANK) == 0 || g_strcmp0(name, HELD) == 0)
		return TRUE;
	if (len < 3 || len > 16)
		return FALSE;
	for (i = 0; i < len; i++)
		if (!g_ascii_isalnum(name[i]) && name[i] != '_')
			return FALSE;
	return TRUE;
}

/* the account's key: names compare without case */
static gchar *
account_key(
	const gchar *name
){
	return g_ascii_strdown(name, -1);
}

/* the key of what an account holds of one currency */
static gchar *
purse_key(
	CraftCurrency  currency,
	const gchar   *name
){
	g_autofree gchar *key = account_key(name);

	return (currency == CRAFT_CURRENCY_LIBRECOIN) ? g_strconcat(key, LIBRE, NULL) : g_steal_pointer(&key);
}

/* back again, from a file: the name, and which currency */
static gchar *
purse_name(
	const gchar   *key,
	CraftCurrency *currency
){
	*currency = (key != NULL && g_str_has_suffix(key, LIBRE)) ? CRAFT_CURRENCY_LIBRECOIN : CRAFT_CURRENCY_COIN;
	if (key == NULL)
		return NULL;
	return (*currency == CRAFT_CURRENCY_LIBRECOIN) ? g_strndup(key, strlen(key) - strlen(LIBRE)) : g_strdup(key);
}

static gint64 *
balance_of(
	CraftEconomy  *e,
	CraftCurrency  currency,
	const gchar   *name
){
	g_autofree gchar *key = purse_key(currency, name);

	return g_hash_table_lookup(e->accounts, key);
}

static gint64 *
balance_make(
	CraftEconomy  *e,
	CraftCurrency  currency,
	const gchar   *name
){
	g_autofree gchar *key = purse_key(currency, name);
	gint64 *b = g_hash_table_lookup(e->accounts, key);

	if (b == NULL)
	{
		b = g_new0(gint64, 1);
		g_hash_table_insert(e->accounts, g_steal_pointer(&key), b);
	}
	return b;
}

/**
 * craft_economy_init: (skip)
 * @self: the server
 */
void
craft_economy_init(
	CraftServer *self
){
	CraftEconomy *e = g_new0(CraftEconomy, 1);

	g_mutex_init(&e->lock);
	e->accounts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	e->frozen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	e->ledger = g_ptr_array_new_with_free_func(entry_free);
	e->opening = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	e->listings = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, listing_free);
	self->economy = e;
}

/**
 * craft_economy_free: (skip)
 * @self: the server
 */
void
craft_economy_free(
	CraftServer *self
){
	CraftEconomy *e = self->economy;

	if (e == NULL)
		return;
	g_hash_table_unref(e->accounts);
	g_hash_table_unref(e->frozen);
	g_ptr_array_unref(e->ledger);
	g_hash_table_unref(e->opening);
	g_hash_table_unref(e->listings);
	g_mutex_clear(&e->lock);
	g_free(e);
	self->economy = NULL;
}

static gint64 *
opening_make(
	CraftEconomy  *e,
	CraftCurrency  currency,
	const gchar   *name
){
	g_autofree gchar *key = purse_key(currency, name);
	gint64 *b = g_hash_table_lookup(e->opening, key);

	if (b == NULL)
	{
		b = g_new0(gint64, 1);
		g_hash_table_insert(e->opening, g_steal_pointer(&key), b);
	}
	return b;
}

/* a ledger line, the balances with it (the lock held; the caller checked it is allowed) */
static void
record(
	CraftEconomy  *e,
	CraftCurrency  currency,
	gint64         when,
	const gchar   *from,
	const gchar   *to,
	gint64         amount,
	const gchar   *why
){
	Entry *en = g_new0(Entry, 1);

	en->when = when;
	en->currency = currency;
	en->from = g_strdup(from);
	en->to = g_strdup(to);
	en->amount = amount;
	en->why = g_utf8_make_valid(why != NULL ? why : "", (gssize)MIN(strlen(why != NULL ? why : ""), 64));
	if (g_strcmp0(from, BANK) != 0)
		*balance_make(e, currency, from) -= amount;
	if (g_strcmp0(to, BANK) != 0)
		*balance_make(e, currency, to) += amount;
	g_ptr_array_add(e->ledger, en);
	/* the oldest lines go past the cap (the balances stay: they hold them) */
	if (e->ledger->len > MAX_LEDGER + LEDGER_LOT)
	{
		guint drop = e->ledger->len - MAX_LEDGER;
		guint k;

		/* what the dropped lines did is folded into the opening balances, so
		 * a replay from them still adds up to the balances */
		for (k = 0; k < drop; k++)
		{
			Entry *old = g_ptr_array_index(e->ledger, k);

			if (g_strcmp0(old->from, BANK) != 0)
				*opening_make(e, old->currency, old->from) -= old->amount;
			if (g_strcmp0(old->to, BANK) != 0)
				*opening_make(e, old->currency, old->to) += old->amount;
		}
		g_ptr_array_remove_range(e->ledger, 0, drop);
	}
	e->dirty = TRUE;
}

/**
 * craft_economy_balance_in: (skip)
 * @self: the server
 * @currency: of what
 * @name: an account
 *
 * Returns: how many it holds (0 for one never used)
 */
gint64
craft_economy_balance_in(
	CraftServer   *self,
	CraftCurrency  currency,
	const gchar   *name
){
	CraftEconomy *e = self->economy;
	gint64 *b;
	gint64 v;

	if (e == NULL || name == NULL)
		return 0;
	g_mutex_lock(&e->lock);
	b = balance_of(e, currency, name);
	v = (b != NULL) ? *b : 0;
	g_mutex_unlock(&e->lock);
	return v;
}

/**
 * craft_economy_transfer_in: (skip)
 * @self: the server
 * @currency: of what
 * @from: who pays ("@bank" for coins deposited)
 * @to: who is paid ("@bank" for coins withdrawn)
 * @amount: coins, at least one
 * @why: a few words for the ledger
 * @error: (out) (optional) (transfer full): why not, for the player
 *
 * Moves coins between accounts and records it.  Refused: a bad name, an
 * amount under one or over server.economy.transfer_cap (not for the bank),
 * paying oneself, more than the payer has, more than an account may hold,
 * a frozen account.
 *
 * Returns: whether it was done
 */
gboolean
craft_economy_transfer_in(
	CraftServer  *self,
	CraftCurrency currency,
	const gchar  *from,
	const gchar  *to,
	gint64        amount,
	const gchar  *why,
	gchar       **error
){
	CraftEconomy *e = self->economy;
	gint64 cap = craft_config_get_int(self->config, "server.economy.transfer_cap");
	gint64 *fb;
	gint64 *tb;
	g_autofree gchar *fk = NULL;
	g_autofree gchar *tk = NULL;
	/* what is held is not capped either: the cap is on what a job or a rent may ask */
	gboolean bank = (g_strcmp0(from, BANK) == 0 || g_strcmp0(to, BANK) == 0 || g_strcmp0(from, HELD) == 0 ||
	                 g_strcmp0(to, HELD) == 0);

	if (e == NULL || !valid_account(from) || !valid_account(to))
	{
		if (error != NULL)
			*error = g_strdup("There is no such account.");
		return FALSE;
	}
	if (amount < 1 || amount > MAX_COINS || (!bank && cap > 0 && amount > cap))
	{
		if (error != NULL)
			*error = (amount < 1) ? g_strdup("Pay at least one coin.")
			         : g_strdup_printf("At most %" G_GINT64_FORMAT " coins at once.", cap);
		return FALSE;
	}
	fk = account_key(from);
	tk = account_key(to);
	if (g_strcmp0(fk, tk) == 0)
	{
		if (error != NULL)
			*error = g_strdup("You cannot pay yourself.");
		return FALSE;
	}
	g_mutex_lock(&e->lock);
	if (g_hash_table_contains(e->frozen, fk) || g_hash_table_contains(e->frozen, tk))
	{
		g_mutex_unlock(&e->lock);
		if (error != NULL)
			*error = g_strdup("That account is frozen.");
		return FALSE;
	}
	fb = balance_of(e, currency, from);
	tb = balance_of(e, currency, to);
	if (g_strcmp0(from, BANK) != 0 && (fb == NULL || *fb < amount))
	{
		g_mutex_unlock(&e->lock);
		if (error != NULL)
			*error = g_strdup_printf("Not enough %s (%" G_GINT64_FORMAT ").", currency == CRAFT_CURRENCY_LIBRECOIN ? "librecoin" : "coins", fb != NULL ? *fb : 0);
		return FALSE;
	}
	if (g_strcmp0(to, BANK) != 0 && tb != NULL && *tb > MAX_COINS - amount)
	{
		g_mutex_unlock(&e->lock);
		if (error != NULL)
			*error = g_strdup("That account is full.");
		return FALSE;
	}
	record(e, currency, g_get_real_time() / G_USEC_PER_SEC, from, to, amount, why);
	g_mutex_unlock(&e->lock);
	return TRUE;
}

/**
 * craft_economy_balance: (skip)
 * @self: the server
 * @name: an account
 *
 * Returns: its coins (0 for one never used)
 */
gint64
craft_economy_balance(
	CraftServer *self,
	const gchar *name
){
	return craft_economy_balance_in(self, CRAFT_CURRENCY_COIN, name);
}

/**
 * craft_economy_transfer: (skip)
 * @self: the server
 * @from: who pays
 * @to: who is paid
 * @amount: coins
 * @why: a few words for the ledger
 * @error: (out) (optional) (transfer full): why not, for the player
 *
 * craft_economy_transfer_in() with coins.
 *
 * Returns: whether it was done
 */
gboolean
craft_economy_transfer(
	CraftServer  *self,
	const gchar  *from,
	const gchar  *to,
	gint64        amount,
	const gchar  *why,
	gchar       **error
){
	return craft_economy_transfer_in(self, CRAFT_CURRENCY_COIN, from, to, amount, why, error);
}

/* ── saving ──────────────────────────────────────────────────────────── */

static void
quoted(
	GString     *out,
	const gchar *text
){
	const gchar *c;

	g_string_append_c(out, '"');
	for (c = text; c != NULL && *c != '\0'; c++)
	{
		if (*c == '"' || *c == '\\')
			g_string_append_printf(out, "\\%c", *c);
		else if ((guchar)*c < 0x20 || *c == 0x7f)
			g_string_append_printf(out, "\\x%02x", (guint)(guchar)*c);
		else
			g_string_append_c(out, *c);
	}
	g_string_append_c(out, '"');
}

/**
 * craft_economy_save: (skip)
 * @self: the server
 *
 * Writes economy.yaml: the balances (for reading), the frozen accounts and
 * the ledger (the truth).
 */
void
craft_economy_save(
	CraftServer *self
){
	CraftEconomy *e = self->economy;
	g_autofree gchar *path = NULL;
	g_autoptr(GString) out = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GList) names = NULL;
	GList *l;
	guint i;

	if (e == NULL || self->world_dir == NULL)
		return;
	path = g_build_filename(self->world_dir, "economy.yaml", NULL);
	out = g_string_new("# The economy (0.50): balances (coins), frozen accounts and the ledger (the truth: the balances\n"
	                   "# are replayed from it on loading).  Written by the server.\naccounts:\n");
	g_mutex_lock(&e->lock);
	names = g_list_sort(g_hash_table_get_keys(e->accounts), (GCompareFunc)g_strcmp0);
	for (l = names; l != NULL; l = l->next)
	{
		g_string_append(out, "  ");
		quoted(out, l->data);
		g_string_append_printf(out, ": %" G_GINT64_FORMAT "\n", *(gint64 *)g_hash_table_lookup(e->accounts, l->data));
	}
	g_string_append(out, "opening:\n");
	{
		g_autoptr(GList) op = g_list_sort(g_hash_table_get_keys(e->opening), (GCompareFunc)g_strcmp0);

		for (l = op; l != NULL; l = l->next)
		{
			g_string_append(out, "  ");
			quoted(out, l->data);
			g_string_append_printf(out, ": %" G_GINT64_FORMAT "\n", *(gint64 *)g_hash_table_lookup(e->opening, l->data));
		}
	}
	g_string_append(out, "frozen:\n");
	{
		g_autoptr(GList) fz = g_list_sort(g_hash_table_get_keys(e->frozen), (GCompareFunc)g_strcmp0);

		for (l = fz; l != NULL; l = l->next)
		{
			g_string_append(out, "  - ");
			quoted(out, l->data);
			g_string_append_c(out, '\n');
		}
	}
	g_string_append(out, "ledger:\n");
	for (i = 0; i < e->ledger->len; i++)
	{
		Entry *en = g_ptr_array_index(e->ledger, i);

		g_string_append_printf(out, "  - [%" G_GINT64_FORMAT ", ", en->when);
		quoted(out, en->from);
		g_string_append(out, ", ");
		quoted(out, en->to);
		g_string_append_printf(out, ", %" G_GINT64_FORMAT ", ", en->amount);
		quoted(out, en->why);
		/* (coins have no sixth: as before 0.91) */
		g_string_append(out, en->currency == CRAFT_CURRENCY_LIBRECOIN ? ", lc]\n" : "]\n");
	}
	e->dirty = FALSE;
	g_mutex_unlock(&e->lock);
	/* (0.78) what the held coins are for, in the same write (the board's lock
	 * goes before this one, so not inside it) */
	craft_jobs_save(self, out);
	craft_rent_save(self, out);
	/* (0.90) and what is paid ahead for compute */
	craft_let_save(self, out);
	craft_customers_save(self, out);
	craft_librecoin_save(self, out);
	craft_dealers_save(self, out);
	if (!g_file_set_contents(path, out->str, (gssize)out->len, &error))
		g_message("librecraft: cannot save %s: %s", path, error->message);
}

/**
 * craft_economy_load: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads economy.yaml and replays the ledger: a line with a bad account,
 * an amount under one or absurd, or that would take an account below
 * nothing is dropped; the balances are the replay's (the file's are
 * compared, and a difference logged).
 *
 * Returns: %FALSE only when the file cannot be parsed at all
 */
gboolean
craft_economy_load(
	CraftServer  *self,
	GError      **error
){
	CraftEconomy *e = self->economy;
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	gsize size = 0;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *list;
	YamlMapping *claimed;
	guint i;
	guint dropped = 0;

	if (e == NULL || self->world_dir == NULL)
		return TRUE;
	path = g_build_filename(self->world_dir, "economy.yaml", NULL);
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	if (!g_file_get_contents(path, &text, &size, &local) || size > 256u * 1024u * 1024u)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", path, local != NULL ? local->message : "too large");
		return FALSE;
	}
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_data(parser, text, (gssize)size, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (top == NULL)
		return TRUE;
	g_mutex_lock(&e->lock);
	list = yaml_mapping_get_sequence_member(top, "frozen");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && i < 65536; i++)
	{
		const gchar *name = yaml_sequence_get_string_element(list, i);

		if (valid_account(name) && g_strcmp0(name, BANK) != 0)
			g_hash_table_add(e->frozen, account_key(name));
	}
	/* the opening balances (lines trimmed from the ledger left these) */
	claimed = yaml_mapping_get_mapping_member(top, "opening");
	for (i = 0; claimed != NULL && i < yaml_mapping_get_size(claimed) && i < 1000000; i++)
	{
		CraftCurrency currency;
		g_autofree gchar *name = purse_name(yaml_mapping_get_key(claimed, i), &currency);
		YamlNode *v = yaml_mapping_get_value(claimed, i);
		const gchar *t = (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(v) : NULL;
		gint64 amount = (t != NULL) ? g_ascii_strtoll(t, NULL, 10) : 0;

		if (!valid_account(name) || g_strcmp0(name, BANK) == 0 || amount < 0 || amount > MAX_COINS)
			continue;
		*opening_make(e, currency, name) = amount;
		*balance_make(e, currency, name) = amount;
	}
	list = yaml_mapping_get_sequence_member(top, "ledger");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && i < MAX_LEDGER + LEDGER_LOT; i++)
	{
		YamlSequence *r = yaml_sequence_get_sequence_element(list, i);
		const gchar *from;
		const gchar *to;
		const gchar *why;
		gint64 amount;
		gint64 when;
		gint64 *fb;
		CraftCurrency currency;

		if (r == NULL || yaml_sequence_get_length(r) < 5)
		{
			dropped++;
			continue;
		}
		when = yaml_sequence_get_int_element(r, 0);
		from = yaml_sequence_get_string_element(r, 1);
		to = yaml_sequence_get_string_element(r, 2);
		amount = yaml_sequence_get_int_element(r, 3);
		why = yaml_sequence_get_string_element(r, 4);
		currency = (yaml_sequence_get_length(r) > 5 && g_strcmp0(yaml_sequence_get_string_element(r, 5), "lc") == 0)
		           ? CRAFT_CURRENCY_LIBRECOIN : CRAFT_CURRENCY_COIN;
		fb = (from != NULL && g_strcmp0(from, BANK) != 0) ? balance_of(e, currency, from) : NULL;
		if (!valid_account(from) || !valid_account(to) || g_strcmp0(from, to) == 0 || amount < 1 || amount > MAX_COINS ||
		    (g_strcmp0(from, BANK) != 0 && (fb == NULL || *fb < amount)))
		{
			dropped++;
			continue;
		}
		record(e, currency, when, from, to, amount, why);
	}
	/* the file's balances, compared with the replay */
	claimed = yaml_mapping_get_mapping_member(top, "accounts");
	for (i = 0; claimed != NULL && i < yaml_mapping_get_size(claimed); i++)
	{
		CraftCurrency currency;
		g_autofree gchar *name = purse_name(yaml_mapping_get_key(claimed, i), &currency);
		YamlNode *v = yaml_mapping_get_value(claimed, i);
		const gchar *t = (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(v) : NULL;
		gint64 *b = valid_account(name) ? balance_of(e, currency, name) : NULL;
		gint64 said = (t != NULL) ? g_ascii_strtoll(t, NULL, 10) : 0;

		if ((b != NULL ? *b : 0) != said)
			g_message("librecraft: economy.yaml: %s's balance says %" G_GINT64_FORMAT " but the ledger gives %" G_GINT64_FORMAT
			          "; the ledger stands", name != NULL ? name : "?", said, b != NULL ? *b : 0);
	}
	if (dropped > 0)
		g_message("librecraft: economy.yaml: %u ledger lines did not add up and were dropped", dropped);
	e->dirty = FALSE;
	g_mutex_unlock(&e->lock);
	craft_jobs_load(self, top);
	craft_rent_load(self, top);
	craft_let_load(self, top);
	craft_customers_load(self, top);
	craft_librecoin_load(self, top);
	craft_dealers_load(self, top);
	return TRUE;
}

/* ── coins in hand ───────────────────────────────────────────────────── */

static guint
count_item(
	CraftInventory *inv,
	guint16         item
){
	return craft_inventory_count(inv, item);
}

static void
take_item(
	CraftInventory *inv,
	guint16         item,
	guint           n
){
	guint i;

	for (i = 0; i < craft_inventory_get_size(inv) && n > 0; i++)
	{
		CraftItemStack st = *craft_inventory_get(inv, i);
		guint take;

		if (craft_item_stack_is_empty(&st) || st.item != item)
			continue;
		take = MIN(n, (guint)st.count);
		st.count = (guint16)(st.count - take);
		n -= take;
		craft_inventory_set(inv, i, st.count > 0 ? &st : NULL);
	}
}

/**
 * craft_economy_charge: (skip)
 * @self: the server
 * @s: who buys something from the world's own people
 * @coin: the coin item
 * @amount: coins, at least one
 * @why: a few words for the ledger
 *
 * Takes the coins a player carries first and the rest from their account
 * (0.97: traders knew only pockets and vending machines only accounts, so
 * a rich player was turned away by one or the other).  Nothing is taken
 * unless all of it can be.
 *
 * Returns: whether it was paid
 */
gboolean
craft_economy_charge(
	CraftServer  *self,
	CraftSession *s,
	guint16       coin,
	guint         amount,
	const gchar  *why
){
	guint cash = MIN(craft_inventory_count(s->inventory, coin), amount);

	if (amount < 1)
		return FALSE;
	/* the account first: it can refuse, a pocket cannot */
	if (amount > cash && !craft_economy_transfer(self, s->name, BANK, (gint64)amount - cash, why, NULL))
		return FALSE;
	if (cash > 0)
	{
		take_item(s->inventory, coin, cash);
		s->inv_dirty = TRUE;
	}
	return TRUE;
}

/* gives @n of @item; what does not fit is dropped at the player's feet */
static void
give_item(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint16          item,
	guint            n
){
	while (n > 0)
	{
		CraftItemStack st = { item, (guint16)MIN(n, 64u), 0, 0 };
		guint left;

		n -= st.count;
		left = craft_inventory_add(s->inventory, &st);
		if (left > 0 && region != NULL)
		{
			st.count = (guint16)left;
			craft_region_spawn_item(self, region, s->pos, &st, NULL);
		}
	}
	s->inv_dirty = TRUE;
}

/* a block named @name within @reach blocks of the player */
static gboolean
near_block(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *name,
	gint          reach,
	gint         *found
){
	guint16 id = lrg_voxel_block_registry_lookup(self->registry, name);
	gint px = (gint)floor(s->pos[0]);
	gint py = (gint)floor(s->pos[1]);
	gint pz = (gint)floor(s->pos[2]);
	gint dx;
	gint dy;
	gint dz;

	if (id == LRG_VOXEL_AIR || s->region == NULL)
		return FALSE;
	for (dy = -2; dy <= 3; dy++)
		for (dz = -reach; dz <= reach; dz++)
			for (dx = -reach; dx <= reach; dx++)
			{
				gint x = px + dx;
				gint y = py + dy;
				gint z = pz + dz;

				if (!lrg_voxel_world_has_chunk(s->region->world, x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT))
					continue;
				if (lrg_voxel_world_get_voxel(s->region->world, x, y, z) == id)
				{
					if (found != NULL)
					{
						found[0] = x;
						found[1] = y;
						found[2] = z;
					}
					return TRUE;
				}
			}
	return FALSE;
}

/**
 * craft_economy_near_block: (skip)
 * @self: the server
 * @s: a player
 * @name: a block
 * @reach: blocks
 *
 * Returns: whether one is that near them
 */
gboolean
craft_economy_near_block(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *name,
	gint          reach
){
	return near_block(self, s, name, reach, NULL);
}

/* ── vending machines ────────────────────────────────────────────────── */

/*
 * A vending machine sells what its owner stocks it with (one kind of
 * item, up to nine stacks) at the owner's price, a coin or more apiece,
 * paid from the buyer's account into the owner's.  Its window shows
 * what it sells and has the buttons to buy; its stock is not a container
 * anyone may open: the owner fills and empties it with /vend.
 */
struct _CraftVendingMachine
{
	CraftBlockEntity  parent_instance;
	CraftInventory   *stock;     /* (owned) */
	gint64            price;
	guint             ticks;
};

G_DEFINE_FINAL_TYPE(CraftVendingMachine, craft_vending_machine, CRAFT_TYPE_BLOCK_ENTITY)

/* what it sells: the first stack's item, and how many in all */
static guint16
vend_item(
	CraftVendingMachine *self,
	guint               *count
){
	guint16 item = CRAFT_ITEM_NONE;
	guint i;

	*count = 0;
	for (i = 0; i < craft_inventory_get_size(self->stock); i++)
	{
		const CraftItemStack *st = craft_inventory_get(self->stock, i);

		if (craft_item_stack_is_empty(st))
			continue;
		if (item == CRAFT_ITEM_NONE)
			item = st->item;
		if (st->item == item)
			*count += st->count;
	}
	return item;
}

static void
craft_vending_machine_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftVendingMachine *self = CRAFT_VENDING_MACHINE(entity);
	CraftServer *server = ctx->server;
	CraftEconomy *e = server->economy;
	gint p[3];
	gint64 key;
	guint count;
	guint16 item;
	const CraftItemDef *def;
	Listing *l;

	if (++self->ticks % 40 != 1 || e == NULL)
		return;
	craft_block_entity_get_position(entity, &p[0], &p[1], &p[2]);
	key = craft_block_key(p[0], p[1], p[2]);
	item = vend_item(self, &count);
	def = (item != CRAFT_ITEM_NONE) ? craft_item_registry_get(server->items, item) : NULL;
	g_mutex_lock(&e->lock);
	l = g_hash_table_lookup(e->listings, &key);
	if (l == NULL)
	{
		l = g_new0(Listing, 1);
		g_hash_table_insert(e->listings, g_memdup2(&key, sizeof(key)), l);
	}
	memcpy(l->pos, p, sizeof(p));
	g_free(l->owner);
	l->owner = g_strdup(craft_block_entity_get_owner(entity));
	g_free(l->item);
	l->item = (def != NULL) ? g_strdup(def->name) : NULL;
	l->price = self->price;
	l->stock = count;
	l->seen = g_get_real_time() / G_USEC_PER_SEC;
	g_mutex_unlock(&e->lock);
}

static void
craft_vending_machine_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftVendingMachine *self = CRAFT_VENDING_MACHINE(entity);
	CraftServer *server = craft_server_get_default();
	guint count;
	guint16 item = vend_item(self, &count);
	const CraftItemDef *def = (server != NULL && item != CRAFT_ITEM_NONE) ? craft_item_registry_get(server->items, item) : NULL;
	const gchar *owner = craft_block_entity_get_owner(entity);
	g_autofree gchar *what = NULL;
	g_autofree gchar *who = g_strdup_printf("text:owner: %s", owner != NULL ? owner : "nobody");

	g_variant_dict_insert(props, "title", "s", "Vending machine");
	g_variant_dict_insert(props, who, "s", "");
	if (def == NULL || self->price < 1)
	{
		g_variant_dict_insert(props, "text:nothing for sale", "s", "");
		return;
	}
	what = g_strdup_printf("text:%u %s at %" G_GINT64_FORMAT " coins each", count, def->name, self->price);
	g_variant_dict_insert(props, what, "s", "");
	g_variant_dict_insert(props, "button:0:buy", "s", "Buy one");
	g_variant_dict_insert(props, "button:1:buy10", "s", "Buy ten");
}

static void
craft_vending_machine_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftVendingMachine *self = CRAFT_VENDING_MACHINE(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_vending_machine_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "price", "x", self->price);
	g_variant_dict_insert_value(state, "stock", craft_inventory_to_variant(self->stock));
}

static void
craft_vending_machine_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftVendingMachine *self = CRAFT_VENDING_MACHINE(entity);
	g_autoptr(GVariant) stock = NULL;
	gint64 price = 0;

	CRAFT_BLOCK_ENTITY_CLASS(craft_vending_machine_parent_class)->load(entity, state);
	if (g_variant_lookup(state, "price", "x", &price))
		self->price = CLAMP(price, 0, MAX_COINS);
	stock = g_variant_lookup_value(state, "stock", NULL);
	if (stock != NULL)
		craft_inventory_set_from_variant(self->stock, stock);
}

static void
craft_vending_machine_finalize(
	GObject *object
){
	g_clear_object(&CRAFT_VENDING_MACHINE(object)->stock);
	G_OBJECT_CLASS(craft_vending_machine_parent_class)->finalize(object);
}

static void
craft_vending_machine_class_init(
	CraftVendingMachineClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = craft_vending_machine_finalize;
	be->kind = "vending_machine";
	be->tick = craft_vending_machine_tick;
	be->describe = craft_vending_machine_describe;
	be->save = craft_vending_machine_save;
	be->load = craft_vending_machine_load;
}

static void
craft_vending_machine_init(
	CraftVendingMachine *self
){
	(void)self;
}

/**
 * craft_vending_machine_new: (skip)
 * @items: the item registry
 *
 * Returns: (transfer full): an empty vending machine
 */
CraftBlockEntity *
craft_vending_machine_new(
	CraftItemRegistry *items
){
	CraftVendingMachine *self = g_object_new(CRAFT_TYPE_VENDING_MACHINE, NULL);

	self->stock = craft_inventory_new(VEND_SLOTS, items);
	return CRAFT_BLOCK_ENTITY(self);
}

/**
 * craft_economy_vending_stock: (skip)
 * @entity: a block entity
 *
 * Returns: (transfer none) (nullable): what a vending machine has in stock
 */
CraftInventory *
craft_economy_vending_stock(
	CraftBlockEntity *entity
){
	return CRAFT_IS_VENDING_MACHINE(entity) ? CRAFT_VENDING_MACHINE(entity)->stock : NULL;
}

/**
 * craft_economy_vending_action: (skip)
 * @self: the server
 * @region: the buyer's region
 * @s: the buyer
 * @entity: the machine (its window open)
 * @id: the button
 *
 * Returns: whether it was a vending machine's button (a sale tried)
 */
gboolean
craft_economy_vending_action(
	CraftServer      *self,
	CraftTickRegion  *region,
	CraftSession     *s,
	CraftBlockEntity *entity,
	const gchar      *id
){
	CraftVendingMachine *vm;
	guint want;
	guint count;
	guint16 item;
	const gchar *owner;
	g_autofree gchar *why = NULL;
	g_autofree gchar *line = NULL;

	if (!CRAFT_IS_VENDING_MACHINE(entity))
		return FALSE;
	vm = CRAFT_VENDING_MACHINE(entity);
	want = (g_strcmp0(id, "buy10") == 0) ? 10 : (g_strcmp0(id, "buy") == 0) ? 1 : 0;
	item = vend_item(vm, &count);
	owner = craft_block_entity_get_owner(entity);
	if (want == 0 || item == CRAFT_ITEM_NONE || vm->price < 1 || owner == NULL)
		return TRUE;
	want = MIN(want, count);
	if (want == 0)
		return TRUE;
	if (g_ascii_strcasecmp(owner, s->name) == 0)
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "It is yours: /vend take empties it."));
		return TRUE;
	}
	/* (0.97) what the account lacks and the pockets have goes in first; should
	 * the sale then be refused it is in the account, not lost */
	{
		guint16 coin = craft_item_registry_lookup(self->items, "coin");
		gint64 lacks = vm->price * (gint64)want - craft_economy_balance(self, s->name);

		if (lacks > 0 && (gint64)craft_inventory_count(s->inventory, coin) >= lacks &&
		    craft_economy_transfer(self, BANK, s->name, lacks, "deposit", NULL))
		{
			take_item(s->inventory, coin, (guint)lacks);
			s->inv_dirty = TRUE;
		}
	}
	if (!craft_economy_transfer(self, s->name, owner, vm->price * (gint64)want, "vending", &why))
	{
		/* (it spoke of the account alone: "(0)" to somebody with coins in hand) */
		gint64 all = craft_economy_balance(self, s->name) +
		             (gint64)craft_inventory_count(s->inventory, craft_item_registry_lookup(self->items, "coin"));

		if (why != NULL && all < vm->price * (gint64)want)
		{
			g_free(why);
			why = g_strdup_printf("Not enough coins: that is %" G_GINT64_FORMAT ", and you have %" G_GINT64_FORMAT ".", vm->price * (gint64)want, all);
		}
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", why != NULL ? why : "The sale was refused."));
		return TRUE;
	}
	take_item(vm->stock, item, want);
	give_item(self, region, s, item, want);
	line = g_strdup_printf("Bought %u for %" G_GINT64_FORMAT " coins (%" G_GINT64_FORMAT " left).", want,
	                       vm->price * (gint64)want, craft_economy_balance(self, s->name) +
	                       (gint64)craft_inventory_count(s->inventory, craft_item_registry_lookup(self->items, "coin")));
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	craft_block_entity_changed(entity);
	return TRUE;
}

/**
 * craft_economy_block_changed: (skip)
 * @self: the server
 * @region: the region that broke it
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * A vending machine broken leaves the market, its stock on the ground.
 */
void
craft_economy_block_changed(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	CraftEconomy *e = self->economy;
	gint64 key = craft_block_key(x, y, z);
	CraftBlockEntity *be = (region != NULL) ? craft_region_block_entity_at(region, x, y, z) : NULL;

	/* its stock spills where it stood (it is not its inventory: nobody may
	 * open it, so the block's own drop does not carry it) */
	if (be != NULL && CRAFT_IS_VENDING_MACHINE(be))
	{
		CraftVendingMachine *vm = CRAFT_VENDING_MACHINE(be);
		gdouble at[3] = { x + 0.5, y + 0.5, z + 0.5 };
		guint i;

		for (i = 0; i < craft_inventory_get_size(vm->stock); i++)
		{
			const CraftItemStack *st = craft_inventory_get(vm->stock, i);

			if (!craft_item_stack_is_empty(st))
				craft_region_spawn_item(self, region, at, st, NULL);
		}
		craft_inventory_clear(vm->stock);
	}
	if (e == NULL)
		return;
	g_mutex_lock(&e->lock);
	g_hash_table_remove(e->listings, &key);
	g_mutex_unlock(&e->lock);
}

/* ── commands ────────────────────────────────────────────────────────── */

static void
say(
	CraftServer  *self,
	CraftSession *to,
	const gchar  *format,
	...
) G_GNUC_PRINTF(3, 4);

static void
say(
	CraftServer  *self,
	CraftSession *to,
	const gchar  *format,
	...
){
	va_list args;
	g_autofree gchar *text = NULL;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	craft_server_reply(self, to, text);
}

static gboolean
parse_amount(
	const gchar *text,
	gint64      *out
){
	gint64 v;

	if (text == NULL || !g_ascii_string_to_signed(text, 10, 1, MAX_COINS, &v, NULL))
		return FALSE;
	*out = v;
	return TRUE;
}

/* the vending machine the player stands by and owns (or an operator) */
static CraftVendingMachine *
own_machine(
	CraftServer  *self,
	CraftSession *s,
	gboolean      op
){
	gint p[3];
	CraftBlockEntity *be;
	const gchar *owner;

	if (!near_block(self, s, "vending_machine", (gint)VEND_REACH, p))
		return NULL;
	be = craft_region_block_entity_at(s->region, p[0], p[1], p[2]);
	if (be == NULL || !CRAFT_IS_VENDING_MACHINE(be))
		return NULL;
	owner = craft_block_entity_get_owner(be);
	if (!op && (owner == NULL || g_ascii_strcasecmp(owner, s->name) != 0))
		return NULL;
	return CRAFT_VENDING_MACHINE(be);
}

/**
 * craft_economy_bank_menu: (skip)
 * @self: the server
 * @s: a player at a bank terminal
 *
 * The terminal's window (0.97): using one did nothing, and nothing said that
 * one had to type.
 */
void
craft_economy_bank_menu(
	CraftServer  *self,
	CraftSession *s
){
	static const guint sums[] = { 10, 50, 200 };
	CraftChoices *c = craft_choices_new();
	guint have = count_item(s->inventory, craft_item_registry_lookup(self->items, "coin"));
	gint64 account = craft_economy_balance(self, s->name);
	g_autofree gchar *words = g_strdup_printf("Your account: %" G_GINT64_FORMAT " coins. You carry %u.", account, have);
	guint i;

	craft_choices_add(c, have > 0, "/bank deposit menu", "Put in all you carry (%u)", have);
	for (i = 0; i < G_N_ELEMENTS(sums); i++)
	{
		g_autofree gchar *line = g_strdup_printf("/bank withdraw %u menu", sums[i]);

		craft_choices_add(c, account >= sums[i], line, "Take out %u", sums[i]);
	}
	{
		gint64 all = CLAMP(account, 0, 36 * 64);
		g_autofree gchar *line = g_strdup_printf("/bank withdraw %" G_GINT64_FORMAT " menu", MAX(all, 1));

		craft_choices_add(c, all > 0, line, all < account ? "Take out as much as you can carry (%" G_GINT64_FORMAT ")" : "Take out all (%" G_GINT64_FORMAT ")", all);
	}
	craft_choices_send(c, s, "Bank terminal", words);
}

/* one's own vending machine: what it sells, for how much */
static void
vend_menu(
	CraftServer         *self,
	CraftSession        *s,
	CraftVendingMachine *vm
){
	CraftChoices *c = craft_choices_new();
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def;
	guint count;
	guint16 item = vend_item(vm, &count);
	gint64 prices[4];
	g_autofree gchar *sells = NULL;
	g_autofree gchar *words = NULL;
	guint i;

	def = (item != CRAFT_ITEM_NONE) ? craft_item_registry_get(self->items, item) : NULL;
	sells = (def != NULL) ? craft_recipe_humanize(def->name) : NULL;
	words = (sells != NULL) ? g_strdup_printf("Yours. It sells %s, %u in stock, for %" G_GINT64_FORMAT " coins each.", sells, count, vm->price)
	        : (vm->price > 0) ? g_strdup_printf("Yours, and empty. The price is %" G_GINT64_FORMAT " coins each.", vm->price)
	                          : g_strdup("Yours, and empty. Put something in, and say what one costs.");
	def = (held != NULL && !craft_item_stack_is_empty(held)) ? craft_item_registry_get(self->items, held->item) : NULL;
	if (def != NULL)
	{
		g_autofree gchar *name = craft_recipe_humanize(def->name);

		craft_choices_add(c, item == CRAFT_ITEM_NONE || item == held->item, "/vend stock menu", "Put in what you hold (%u %s)", held->count, name);
	}
	else
		craft_choices_add(c, FALSE, "/vend stock menu", "Put in what you hold (nothing)");
	prices[0] = (vm->price > 0) ? MAX(vm->price - 1, 1) : 1;
	prices[1] = (vm->price > 0) ? vm->price + 1 : 5;
	prices[2] = (vm->price > 0) ? vm->price + 10 : 10;
	prices[3] = (vm->price > 0) ? MAX(vm->price / 2, 1) : 25;
	for (i = 0; i < G_N_ELEMENTS(prices); i++)
	{
		guint k;

		/* (each once, and not the one it has: "Ask 1 each" stood there three times) */
		for (k = 0; k < i && prices[k] != prices[i]; k++)
			;
		if (k < i || prices[i] == vm->price)
			continue;
		{
			g_autofree gchar *line = g_strdup_printf("/vend price %" G_GINT64_FORMAT " menu", prices[i]);

			craft_choices_add(c, TRUE, line, "Ask %" G_GINT64_FORMAT " each", prices[i]);
		}
	}
	craft_choices_add(c, item != CRAFT_ITEM_NONE, "/vend take menu", "Take everything out");
	craft_choices_send(c, s, "Your vending machine", words);
}

/**
 * craft_economy_vending_own: (skip)
 * @self: the server
 * @s: a player using a vending machine
 * @entity: (nullable): what stands there
 *
 * Returns: whether it is theirs: its owner gets a window to run it with (0.97)
 */
gboolean
craft_economy_vending_own(
	CraftServer      *self,
	CraftSession     *s,
	CraftBlockEntity *entity
){
	const gchar *owner;

	if (entity == NULL || !CRAFT_IS_VENDING_MACHINE(entity))
		return FALSE;
	owner = craft_block_entity_get_owner(entity);
	if (owner == NULL || g_ascii_strcasecmp(owner, s->name) != 0)
		return FALSE;
	vend_menu(self, s, CRAFT_VENDING_MACHINE(entity));
	return TRUE;
}

/**
 * craft_economy_command: (skip)
 * @self: the server
 * @from: (nullable): the player
 * @op: whether they are an operator
 * @cmd: "pay", "balance", "bank", "vend" or "economy"
 * @argc: the arguments after it
 * @argv: (array length=argc): them
 *
 * The global tick (the regions resting).
 */
void
craft_economy_command(
	CraftServer   *self,
	CraftSession  *from,
	gboolean       op,
	const gchar   *cmd,
	gint           argc,
	gchar        **argv
){
	CraftEconomy *e = self->economy;
	guint16 coin = craft_item_registry_lookup(self->items, "coin");
	gint64 amount;
	g_autofree gchar *why = NULL;

	if (e == NULL)
		return;
	if (g_strcmp0(cmd, "balance") == 0)
	{
		const gchar *who = (argc >= 1 && op) ? argv[0] : (from != NULL ? from->name : NULL);

		if (who == NULL)
			say(self, from, "balance: whose?");
		else
			say(self, from, "%s has %" G_GINT64_FORMAT " coins", who, craft_economy_balance(self, who));
	}
	else if (g_strcmp0(cmd, "pay") == 0)
	{
		if (from == NULL || argc != 2 || !parse_amount(argv[1], &amount))
			say(self, from, "pay: /pay PLAYER COINS");
		/* Fix: CWE-840 Business Logic - "@bank" is a valid account name: /pay @bank would burn coins past the cap and spam the ledger */
		else if (argv[0][0] == '@')
			say(self, from, "pay: pay a player; /bank withdraw takes coins out");
		else if (!craft_economy_transfer(self, from->name, argv[0], amount, "pay", &why))
			say(self, from, "pay: %s", why);
		else
		{
			GHashTableIter iter;
			gpointer v;

			say(self, from, "Paid %s %" G_GINT64_FORMAT " coins (%" G_GINT64_FORMAT " left).", argv[0], amount,
			    craft_economy_balance(self, from->name));
			/* the payee, if here, is told */
			g_hash_table_iter_init(&iter, self->sessions);
			while (g_hash_table_iter_next(&iter, NULL, &v))
				if (g_ascii_strcasecmp(((CraftSession *)v)->name, argv[0]) == 0)
					say(self, v, "%s paid you %" G_GINT64_FORMAT " coins.", from->name, amount);
		}
	}
	else if (g_strcmp0(cmd, "bank") == 0)
	{
		const gchar *sub = (argc > 0) ? argv[0] : "";
		/* (0.97) from the terminal's window, which then shows how things stand */
		gboolean menu = argc > 1 && g_strcmp0(argv[argc - 1], "menu") == 0;

		argc -= menu ? 1 : 0;

		if (from == NULL)
			say(self, from, "bank: players only");
		else if (!near_block(self, from, "bank_terminal", BANK_REACH, NULL))
			say(self, from, "bank: stand within five blocks of a bank terminal");
		else if (g_strcmp0(sub, "deposit") == 0)
		{
			guint have = count_item(from->inventory, coin);
			gint64 n = have;

			if (argc >= 2 && !parse_amount(argv[1], &n))
				n = 0;
			n = MIN(n, (gint64)have);
			if (n < 1)
				say(self, from, "bank: you hold no coins");
			else if (!craft_economy_transfer(self, BANK, from->name, n, "deposit", &why))
				say(self, from, "bank: %s", why);
			else
			{
				take_item(from->inventory, coin, (guint)n);
				from->inv_dirty = TRUE;
				from->board_moved = TRUE;
				say(self, from, "Deposited %" G_GINT64_FORMAT " coins: %" G_GINT64_FORMAT " in your account.", n,
				    craft_economy_balance(self, from->name));
			}
		}
		else if (g_strcmp0(sub, "withdraw") == 0 && argc >= 2 && parse_amount(argv[1], &amount) && from->region == NULL)
			/* Fix: CWE-682 - without a region give_item() drops nothing, so the debited coins would vanish */
			say(self, from, "bank: try again in a moment");
		else if (g_strcmp0(sub, "withdraw") == 0 && argc >= 2 && parse_amount(argv[1], &amount))
		{
			amount = MIN(amount, (gint64)(36 * 64));
			if (!craft_economy_transfer(self, from->name, BANK, amount, "withdraw", &why))
				say(self, from, "bank: %s", why);
			else
			{
				give_item(self, from->region, from, coin, (guint)amount);
				from->board_moved = TRUE;
				say(self, from, "Withdrew %" G_GINT64_FORMAT " coins: %" G_GINT64_FORMAT " left in your account.", amount,
				    craft_economy_balance(self, from->name));
			}
		}
		else
			say(self, from, "bank: deposit [COINS], withdraw COINS (your account: %" G_GINT64_FORMAT ")",
			    craft_economy_balance(self, from->name));
		if (menu && from != NULL && near_block(self, from, "bank_terminal", BANK_REACH, NULL))
			craft_economy_bank_menu(self, from);
	}
	else if (g_strcmp0(cmd, "vend") == 0)
	{
		const gchar *sub = (argc > 0) ? argv[0] : "";
		CraftVendingMachine *vm = (from != NULL) ? own_machine(self, from, op) : NULL;
		gboolean menu = argc > 1 && g_strcmp0(argv[argc - 1], "menu") == 0;

		argc -= menu ? 1 : 0;
		if (vm == NULL)
			say(self, from, "vend: stand within five blocks of your vending machine");
		else if (g_strcmp0(sub, "price") == 0 && argc >= 2 && parse_amount(argv[1], &amount))
		{
			vm->price = amount;
			craft_block_entity_changed(CRAFT_BLOCK_ENTITY(vm));
			say(self, from, "vend: %" G_GINT64_FORMAT " coins each", amount);
		}
		else if (g_strcmp0(sub, "stock") == 0)
		{
			CraftItemStack held = *craft_inventory_get(from->inventory, from->selected);
			guint have;
			guint16 sells = vend_item(vm, &have);
			guint left;

			if (craft_item_stack_is_empty(&held))
				say(self, from, "vend: hold what it should sell");
			/* Fix: CWE-840 - stock is sold and taken back as plain stacks: a worn or stateful stack would come out
			 * new (a tool repair, or its state lost), so only plain stacks go in */
			else if (held.damage != 0 || held.data != 0)
				say(self, from, "vend: it only sells plain items (not worn or filled ones)");
			else if (sells != CRAFT_ITEM_NONE && sells != held.item)
				say(self, from, "vend: it sells one kind of thing; /vend take first");
			else
			{
				left = craft_inventory_add(vm->stock, &held);
				held.count = (guint16)left;
				craft_inventory_set(from->inventory, from->selected, left > 0 ? &held : NULL);
				from->inv_dirty = TRUE;
				craft_block_entity_changed(CRAFT_BLOCK_ENTITY(vm));
				vend_item(vm, &have);
				say(self, from, "vend: %u in stock", have);
			}
		}
		else if (g_strcmp0(sub, "take") == 0 && from->region == NULL)
			say(self, from, "vend: try again in a moment"); /* Fix: CWE-682 - give_item() would lose the stock */
		else if (g_strcmp0(sub, "take") == 0)
		{
			guint i;

			for (i = 0; i < craft_inventory_get_size(vm->stock); i++)
			{
				CraftItemStack st = *craft_inventory_get(vm->stock, i);

				if (craft_item_stack_is_empty(&st))
					continue;
				craft_inventory_set(vm->stock, i, NULL);
				give_item(self, from->region, from, st.item, st.count);
			}
			craft_block_entity_changed(CRAFT_BLOCK_ENTITY(vm));
			say(self, from, "vend: emptied");
		}
		else
			say(self, from, "vend: price COINS, stock (what you hold), take");
		if (menu && vm != NULL)
			vend_menu(self, from, vm);
	}
	else if (g_strcmp0(cmd, "economy") == 0)
	{
		const gchar *sub = (argc > 0) ? argv[0] : "";

		if (!op)
			say(self, from, "economy: operators only");
		else if ((g_strcmp0(sub, "freeze") == 0 || g_strcmp0(sub, "thaw") == 0) && argc >= 2 && valid_account(argv[1]) &&
		         argv[1][0] != '@')
		{
			g_mutex_lock(&e->lock);
			if (g_strcmp0(sub, "freeze") == 0)
				g_hash_table_add(e->frozen, account_key(argv[1]));
			else
			{
				g_autofree gchar *k = account_key(argv[1]);

				g_hash_table_remove(e->frozen, k);
			}
			e->dirty = TRUE;
			g_mutex_unlock(&e->lock);
			say(self, from, "economy: %s %s", argv[1], g_strcmp0(sub, "freeze") == 0 ? "frozen" : "thawed");
		}
		else if (g_strcmp0(sub, "grant") == 0 && argc >= 3 && argv[1][0] != '@' && parse_amount(argv[2], &amount))
		{
			if (!craft_economy_transfer(self, BANK, argv[1], amount, "granted", &why))
				say(self, from, "economy: %s", why);
			else
				say(self, from, "economy: granted %s %" G_GINT64_FORMAT " coins", argv[1], amount);
		}
		else
			say(self, from, "economy: freeze NAME, thaw NAME, grant NAME COINS");
	}
}

/* ── the portal ──────────────────────────────────────────────────────── */

static gchar *
esc(
	const gchar *t
){
	return g_markup_escape_text(t != NULL ? t : "", -1);
}

static gint
by_item(
	gconstpointer a,
	gconstpointer b
){
	const Listing *x = *(const Listing *const *)a;
	const Listing *y = *(const Listing *const *)b;
	gint c = g_strcmp0(x->item, y->item);

	return (c != 0) ? c : (x->price > y->price) - (x->price < y->price);
}

/**
 * craft_economy_market_text: (skip)
 * @self: the server
 *
 * What the public net's market.net answers.
 *
 * Returns: (transfer full): what vending machines sell, a line each, the
 *   first forty by name
 */
gchar *
craft_economy_market_text(
	CraftServer *self
){
	CraftEconomy *e = self->economy;
	GString *out = g_string_new(NULL);
	g_autoptr(GPtrArray) rows = g_ptr_array_new();
	GHashTableIter iter;
	gpointer v;
	guint i;

	if (e == NULL)
		return g_string_free(out, FALSE);
	g_mutex_lock(&e->lock);
	g_hash_table_iter_init(&iter, e->listings);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (((Listing *)v)->item != NULL && ((Listing *)v)->stock > 0 && ((Listing *)v)->price > 0)
			g_ptr_array_add(rows, v);
	g_ptr_array_sort(rows, by_item);
	for (i = 0; i < rows->len && i < 40; i++)
	{
		const Listing *l = g_ptr_array_index(rows, i);

		g_string_append_printf(out, "%s: %" G_GINT64_FORMAT " coins, %u left, %s at %d %d %d\n", l->item, l->price, l->stock, l->owner,
		                       l->pos[0], l->pos[1], l->pos[2]);
	}
	g_mutex_unlock(&e->lock);
	if (rows->len == 0)
		g_string_append(out, "nothing is for sale\n");
	return g_string_free(out, FALSE);
}

/**
 * craft_economy_market_html: (skip)
 * @self: the server
 * @query: (nullable): only items whose name holds this
 *
 * Returns: (transfer full): the market: every vending machine with stock,
 *   by item and price (escaped), with each item's going price (its median)
 */
gchar *
craft_economy_market_html(
	CraftServer *self,
	const gchar *query
){
	CraftEconomy *e = self->economy;
	GString *out = g_string_new("<h2>For sale</h2>\n");
	g_autoptr(GPtrArray) rows = g_ptr_array_new();
	GHashTableIter iter;
	gpointer v;
	guint i;

	if (e == NULL)
		return g_string_free(out, FALSE);
	g_mutex_lock(&e->lock);
	g_hash_table_iter_init(&iter, e->listings);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Listing *l = v;

		if (l->item == NULL || l->stock == 0 || l->price < 1)
			continue;
		if (query != NULL && *query != '\0' && strstr(l->item, query) == NULL)
			continue;
		g_ptr_array_add(rows, l);
	}
	g_ptr_array_sort(rows, by_item);
	if (rows->len == 0)
		g_string_append(out, "<p>Nothing is for sale.</p>\n");
	else
		g_string_append(out, "<table class=\"table\"><tr><th>Item</th><th>Price</th><th>Stock</th><th>Seller</th><th>Where</th></tr>\n");
	for (i = 0; i < rows->len; i++)
	{
		Listing *l = g_ptr_array_index(rows, i);
		g_autofree gchar *item = esc(l->item);
		g_autofree gchar *owner = esc(l->owner);

		g_string_append_printf(out, "<tr><td>%s</td><td>%" G_GINT64_FORMAT "</td><td>%u</td><td>%s</td><td>%d %d %d</td></tr>\n",
		                       item, l->price, l->stock, owner, l->pos[0], l->pos[1], l->pos[2]);
	}
	if (rows->len > 0)
		g_string_append(out, "</table>\n");
	g_mutex_unlock(&e->lock);
	return g_string_free(out, FALSE);
}

/**
 * craft_economy_account_html: (skip)
 * @self: the server
 * @name: (nullable): whose account (NULL: an admin's view of the whole ledger)
 *
 * Returns: (transfer full): the balance and the last 50 ledger lines that
 *   touch the account, newest first (escaped); with no name, every
 *   account's balance and the last 100 lines
 */
gchar *
craft_economy_account_html(
	CraftServer *self,
	const gchar *name
){
	CraftEconomy *e = self->economy;
	GString *out = g_string_new(NULL);
	g_autofree gchar *key = (name != NULL) ? account_key(name) : NULL;
	guint shown = 0;
	guint i;

	if (e == NULL)
		return g_string_free(out, FALSE);
	g_mutex_lock(&e->lock);
	if (name != NULL)
	{
		gint64 *b = balance_of(e, CRAFT_CURRENCY_COIN, name);
		gint64 *lc = balance_of(e, CRAFT_CURRENCY_LIBRECOIN, name);
		g_autofree gchar *n = esc(name);

		g_string_append_printf(out, "<h2>%s</h2>\n<p class=\"balance\">%" G_GINT64_FORMAT " coins%s</p>\n", n, b != NULL ? *b : 0,
		                       g_hash_table_contains(e->frozen, key) ? " (frozen)" : "");
		if (lc != NULL && *lc != 0)
			g_string_append_printf(out, "<p class=\"balance\">%" G_GINT64_FORMAT " librecoin</p>\n", *lc);
	}
	else
	{
		g_autoptr(GList) names = g_list_sort(g_hash_table_get_keys(e->accounts), (GCompareFunc)g_strcmp0);
		GList *l;

		g_string_append(out, "<h2>Accounts</h2>\n<table class=\"table\"><tr><th>Account</th><th>Holds</th></tr>\n");
		for (l = names; l != NULL; l = l->next)
		{
			CraftCurrency currency;
			g_autofree gchar *whose = purse_name(l->data, &currency);
			g_autofree gchar *n = esc(whose);

			g_string_append_printf(out, "<tr><td>%s%s</td><td>%" G_GINT64_FORMAT "%s</td></tr>\n", n,
			                       g_hash_table_contains(e->frozen, whose) ? " (frozen)" : "",
			                       *(gint64 *)g_hash_table_lookup(e->accounts, l->data),
			                       currency == CRAFT_CURRENCY_LIBRECOIN ? " librecoin" : "");
		}
		g_string_append(out, "</table>\n");
	}
	g_string_append(out, "<h2>Ledger</h2>\n<table class=\"table\"><tr><th>When</th><th>From</th><th>To</th><th>Amount</th><th>For</th></tr>\n");
	for (i = e->ledger->len; i-- > 0 && shown < (name != NULL ? 50u : 100u);)
	{
		Entry *en = g_ptr_array_index(e->ledger, i);
		g_autoptr(GDateTime) t = NULL;
		g_autofree gchar *when = NULL;
		g_autofree gchar *f = NULL;
		g_autofree gchar *to = NULL;
		g_autofree gchar *why = NULL;

		if (name != NULL && g_ascii_strcasecmp(en->from, name) != 0 && g_ascii_strcasecmp(en->to, name) != 0)
			continue;
		t = g_date_time_new_from_unix_utc(en->when);
		when = (t != NULL) ? g_date_time_format(t, "%Y-%m-%d %H:%M") : g_strdup("?");
		f = esc(en->from);
		to = esc(en->to);
		why = esc(en->why);
		g_string_append_printf(out, "<tr><td>%s</td><td>%s</td><td>%s</td><td>%" G_GINT64_FORMAT "%s</td><td>%s</td></tr>\n",
		                       when, f, to, en->amount, en->currency == CRAFT_CURRENCY_LIBRECOIN ? " librecoin" : "", why);
		shown++;
	}
	g_string_append(out, "</table>\n");
	g_mutex_unlock(&e->lock);
	return g_string_free(out, FALSE);
}
