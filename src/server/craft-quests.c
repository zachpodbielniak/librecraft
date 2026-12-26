/* craft-quests.c - contracts (0.64): the jobs traders offer, taken,
 * tracked and paid
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Templates are data (data/quests.yaml, docs/gameplay/contracts.org). A
 * trader offers three a day: sneak and use it. The three are drawn by a
 * hash of its stall's place and the day, from the templates whose faction
 * (and whose `needs`) the world mode has, so everyone at that stall sees
 * the same three until the next day. /contract accept N takes one (five at
 * most); /contracts lists them; /contract abandon N drops one.
 *
 *  - fetch: bring the items to the trader who gave it (sneak and use it);
 *  - deliver: a parcel is handed over; bring it to the trader of the other
 *    settlement (the nearest town or village not the giver's);
 *  - clear: kill people of a faction, or zombies, anywhere: counted by the
 *    hits that kill them (craft_quests_on_kill, from the combat code);
 *  - hunt: bring down the leader of the nearest raider compound.
 *
 * Paid in coins (into the pockets, or at the feet) and standing with the
 * job's faction. Contracts live in the player's file (world format 34)
 * and reach their client as QUESTS (protocol 27): title, progress and the
 * place they lead, for the HUD's tracker.
 */

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define OFFERS        (3)
#define MAX_TEMPLATES (128)
#define DAY_TICKS     (24000)
#define MAX_TAKEN     (1024)   /* jobs taken today a player file may hold */
#define KEY_CHARS     "0123456789- _abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
#define HAND_IN_REACH (8.0)    /* blocks from a stall a trader counts as its own */
#define DEST_REACH    (64.0)   /* deliver: a trader this near the settlement's centre is its trader */
#define HUNT_REACH    (128.0)  /* hunt: the leader fell this near the compound */
#define TRADER_REACH  (8.5)    /* blocks a player may stand from a trader to use it (/contract offers looks 8 out) */

typedef struct
{
	gchar   *id;
	gint     kind;
	gchar   *label;
	GArray  *items;    /* (element-type guint16) */
	gchar   *target;
	gchar   *faction;
	gchar   *needs;
	guint    count[2];
	guint    coins[2];
	gint     rep;
	guint    weight;
} Template;

struct _CraftQuests
{
	GPtrArray *templates;   /* (element-type Template) */
};

static void
template_free(
	gpointer data
){
	Template *t = data;

	g_free(t->id);
	g_free(t->label);
	if (t->items != NULL)
		g_array_unref(t->items);
	g_free(t->target);
	g_free(t->faction);
	g_free(t->needs);
	g_free(t);
}

/**
 * craft_contract_free: (skip)
 * @data: (nullable): a contract
 */
void
craft_contract_free(
	gpointer data
){
	CraftContract *c = data;

	if (c == NULL)
		return;
	g_free(c->template_id);
	g_free(c->title);
	g_free(c->target);
	g_free(c->faction);
	g_free(c);
}

static void
say(
	CraftSession *s,
	const gchar  *text
){
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
}

/* ── templates ───────────────────────────────────────────────────────── */

static void
pair(
	YamlMapping *m,
	const gchar *key,
	guint       *out,
	guint        lo,
	guint        hi
){
	YamlSequence *q = yaml_mapping_has_member(m, key) ? yaml_mapping_get_sequence_member(m, key) : NULL;

	out[0] = lo;
	out[1] = lo;
	if (q != NULL && yaml_sequence_get_length(q) == 2)
	{
		out[0] = (guint)CLAMP(yaml_sequence_get_int_element(q, 0), lo, hi);
		out[1] = (guint)CLAMP(yaml_sequence_get_int_element(q, 1), out[0], hi);
	}
}

static gboolean name_ok (const gchar *v);

static gchar *
str(
	YamlMapping *m,
	const gchar *key
){
	const gchar *v = yaml_mapping_has_member(m, key) ? yaml_mapping_get_string_member(m, key) : NULL;

	return (v != NULL && *v != '\0') ? g_strndup(v, 120) : NULL;
}

/* one contract of a file; %NULL when it is not complete */
static Template *
read_template(
	CraftServer *self,
	YamlMapping *m
){
	g_autofree gchar *kind = str(m, "kind");
	Template *t = g_new0(Template, 1);
	YamlSequence *it;
	guint k;

	t->id = str(m, "id");
	t->label = str(m, "label");
	t->faction = str(m, "faction");
	t->needs = str(m, "needs");
	t->target = str(m, "target");
	t->kind = (g_strcmp0(kind, "fetch") == 0) ? CRAFT_CONTRACT_FETCH
	          : (g_strcmp0(kind, "deliver") == 0) ? CRAFT_CONTRACT_DELIVER
	          : (g_strcmp0(kind, "clear") == 0) ? CRAFT_CONTRACT_CLEAR
	          : (g_strcmp0(kind, "hunt") == 0) ? CRAFT_CONTRACT_HUNT : -1;
	pair(m, "count", t->count, 1, 64);
	pair(m, "coins", t->coins, 0, 1000);
	t->rep = yaml_mapping_has_member(m, "rep") ? (gint)CLAMP(yaml_mapping_get_int_member(m, "rep"), -50, 50) : 0;
	t->weight = yaml_mapping_has_member(m, "weight") ? (guint)CLAMP(yaml_mapping_get_int_member(m, "weight"), 1, 20) : 1;
	t->items = g_array_new(FALSE, FALSE, sizeof(guint16));
	it = yaml_mapping_has_member(m, "items") ? yaml_mapping_get_sequence_member(m, "items") : NULL;
	for (k = 0; it != NULL && k < yaml_sequence_get_length(it); k++)
	{
		const gchar *name = yaml_sequence_get_string_element(it, k);
		guint16 id = (name != NULL) ? craft_item_registry_lookup(self->items, name) : CRAFT_ITEM_NONE;

		if (id != CRAFT_ITEM_NONE)
			g_array_append_val(t->items, id);
	}
	if (t->id == NULL || t->label == NULL || t->kind < 0 ||
	    (t->kind == CRAFT_CONTRACT_FETCH && t->items->len == 0) || (t->kind == CRAFT_CONTRACT_CLEAR && t->target == NULL) ||
	    /* Fix: CWE-116 / CWE-74 — the id, faction and target are written unescaped into the
	     * player's YAML file (craft_quests_save_lines) and craft_quests_load() drops a contract
	     * whose names are not plain words: a template with a quote or a dash in them would
	     * corrupt that file, or silently lose every contract taken from it. Refuse it here */
	    !name_ok(t->id) || (t->faction != NULL && !name_ok(t->faction)) || (t->target != NULL && !name_ok(t->target)))
	{
		template_free(t);
		return NULL;
	}
	return t;
}

/**
 * craft_quests_templates_new: (skip)
 *
 * Returns: (transfer full): an empty list for craft_quests_templates_add()
 */
GPtrArray *
craft_quests_templates_new(void)
{
	return g_ptr_array_new_with_free_func(template_free);
}

/**
 * craft_quests_templates_add: (skip)
 * @self: the server
 * @list: contracts
 * @path: a file of them, the game's or a mod's
 * @strict: an incomplete contract is an error (a mod's), not left out
 * @error: return location for a #GError
 *
 * Adds a file's contracts; one with the id of an earlier one replaces it.
 * With an error nothing was added.
 *
 * Returns: whether the file was right
 */
gboolean
craft_quests_templates_add(
	CraftServer  *self,
	GPtrArray    *list,
	const gchar  *path,
	gboolean      strict,
	GError      **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GPtrArray) fresh = craft_quests_templates_new();
	YamlNode *root;
	YamlSequence *seq;
	guint i;

	if (!yaml_parser_load_from_file(parser, path, error))
	{
		g_prefix_error(error, "%s: ", path);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	seq = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
	      ? yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "contracts") : NULL;
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && i < MAX_TEMPLATES; i++)
	{
		YamlNode *n = yaml_sequence_get_element(seq, i);
		YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		Template *t = (m != NULL) ? read_template(self, m) : NULL;

		if (t != NULL)
			g_ptr_array_add(fresh, t);
		else if (strict)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: contract %u is incomplete", path, i + 1);
			return FALSE;
		}
		else
			g_warning("%s: contract %u is incomplete: left out", path, i + 1);
	}
	while (fresh->len > 0)
	{
		Template *t = g_ptr_array_steal_index(fresh, 0);

		for (i = 0; i < list->len; i++)
			if (g_strcmp0(((Template *)g_ptr_array_index(list, i))->id, t->id) == 0)
			{
				g_ptr_array_remove_index(list, i);
				break;
			}
		if (list->len < MAX_TEMPLATES)
			g_ptr_array_add(list, t);
		else
			template_free(t);
	}
	return TRUE;
}

/**
 * craft_quests_set_templates: (skip)
 * @self: the server
 * @list: (transfer full): the contracts settlements offer from now on
 *
 * Contracts players have taken carry all they need and stay as they are.
 */
void
craft_quests_set_templates(
	CraftServer *self,
	GPtrArray   *list
){
	g_ptr_array_unref(self->quests->templates);
	self->quests->templates = list;
}

/**
 * craft_quests_init: (skip)
 * @self: the server
 *
 * Reads data/quests.yaml (a bad template is left out, with a warning).
 */
void
craft_quests_init(
	CraftServer *self
){
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "quests.yaml", NULL);
	g_autoptr(GError) error = NULL;

	self->quests = g_new0(CraftQuests, 1);
	self->quests->templates = craft_quests_templates_new();
	if (g_file_test(path, G_FILE_TEST_EXISTS) && !craft_quests_templates_add(self, self->quests->templates, path, FALSE, &error))
		g_warning("%s", error->message);
}

/**
 * craft_quests_free: (skip)
 * @self: the server
 */
void
craft_quests_free(
	CraftServer *self
){
	if (self->quests == NULL)
		return;
	g_ptr_array_unref(self->quests->templates);
	g_clear_pointer(&self->quests, g_free);
}

/* ── the world around ────────────────────────────────────────────────── */

/* whether the world mode has any factions at all */
static gboolean
has_factions(
	CraftServer *self
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);

	return ms != NULL && ms->factions != NULL && ms->factions[0] != NULL;
}

/* present: the world mode has @faction (or "zombies", which zombie worlds have) */
static gboolean
present(
	CraftServer *self,
	const gchar *faction
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);

	if (faction == NULL)
		return TRUE;
	if (ms == NULL || ms->factions == NULL)
		return FALSE;
	return g_strv_contains((const gchar *const *)ms->factions, faction);
}

/* nearest: the centre of the nearest settlement of @kinds around (x, z),
 * not the one at (x, z) itself when @other; FALSE when the world has none */
static gboolean
nearest(
	CraftServer *self,
	gdouble      x,
	gdouble      z,
	const gchar *const *kinds,
	gboolean     other,
	gdouble     *out
){
	gint cell = craft_world_generator_city_cell(self->generator);
	gint r;
	gint i;
	gint j;
	gdouble best = G_MAXDOUBLE;
	gint hx = 0;
	gint hz = 0;
	gint hh;
	gint hg;
	gint hp;
	gboolean home;

	if (cell <= 0)
		return FALSE;
	home = craft_world_generator_settlement(self->generator, (gint)floor(x), (gint)floor(z), &hx, &hz, &hh, &hg, &hp) != NULL;
	for (r = 1; r <= 4 && best == G_MAXDOUBLE; r++)
		for (i = -r; i <= r; i++)
			for (j = -r; j <= r; j++)
			{
				gint cx;
				gint cz;
				gint half;
				gint ground;
				gint pitch;
				const gchar *kind = craft_world_generator_settlement(self->generator, (gint)floor(x) + i * cell,
				                                                     (gint)floor(z) + j * cell, &cx, &cz, &half, &ground, &pitch);
				gdouble d;

				if (kind == NULL || !g_strv_contains(kinds, kind) || (other && home && cx == hx && cz == hz))
					continue;
				d = (cx - x) * (cx - x) + (cz - z) * (cz - z);
				if (d < best)
				{
					best = d;
					out[0] = cx + 0.5;
					out[1] = ground;
					out[2] = cz + 0.5;
				}
			}
	return best < G_MAXDOUBLE;
}

/**
 * craft_quests_nearest_place: (skip)
 * @self: the server
 * @x: X
 * @z: Z
 * @kinds: (array zero-terminated=1): settlement kinds (village, town ...)
 * @out: (out) (array fixed-size=3): its centre
 *
 * Returns: whether there is a settlement of one of @kinds around
 */
gboolean
craft_quests_nearest_place(
	CraftServer        *self,
	gdouble             x,
	gdouble             z,
	const gchar *const *kinds,
	gdouble            *out
){
	return nearest(self, x, z, kinds, FALSE, out);
}

/* ── offers ──────────────────────────────────────────────────────────── */

static guint32
mix(
	guint32 h
){
	h ^= h >> 16;
	h *= 0x7feb352du;
	h ^= h >> 15;
	h *= 0x846ca68bu;
	h ^= h >> 16;
	return h;
}

/* fill_title: the label with {count}, {item} and {target} filled in */
static gchar *
fill_title(
	CraftServer   *self,
	const gchar   *label,
	CraftContract *c
){
	GString *t = g_string_new(NULL);
	const gchar *p;

	for (p = label; *p != '\0'; p++)
	{
		if (g_str_has_prefix(p, "{count}"))
		{
			g_string_append_printf(t, "%u", c->need);
			p += 6;
		}
		else if (g_str_has_prefix(p, "{item}"))
		{
			const CraftItemDef *d = craft_item_registry_get(self->items, c->item);

			{
				g_autofree gchar *name = g_strdelimit(g_strdup(d != NULL ? d->name : "?"), "_", ' ');

				g_string_append(t, name);
			}
			p += 5;
		}
		else if (g_str_has_prefix(p, "{target}"))
		{
			if (c->kind == CRAFT_CONTRACT_CLEAR)
				g_string_append(t, c->target);
			else
				g_string_append_printf(t, "%.0f %.0f", c->dest[0], c->dest[2]);
			p += 7;
		}
		else
			g_string_append_c(t, *p);
	}
	return g_string_free(t, FALSE);
}

/* make_offer: a contract from @t for the trader at @at, drawn by @h */
static CraftContract *
make_offer(
	CraftServer    *self,
	const Template *t,
	const gdouble  *at,
	guint32         h
){
	CraftContract *c = g_new0(CraftContract, 1);
	static const gchar *const towns[] = { "metro", "town", "village", NULL };
	static const gchar *const compounds[] = { "compound", NULL };

	c->template_id = g_strdup(t->id);
	c->kind = t->kind;
	c->need = t->count[0] + mix(h ^ 0x11u) % (t->count[1] - t->count[0] + 1);
	c->coins = t->coins[0] + (t->coins[1] - t->coins[0]) * (c->need - t->count[0]) / MAX(t->count[1] - t->count[0], 1u);
	c->rep = t->rep;
	c->faction = g_strdup(t->faction);
	c->target = g_strdup(t->target);
	memcpy(c->giver, at, sizeof(c->giver));
	if (t->kind == CRAFT_CONTRACT_FETCH)
		c->item = g_array_index(t->items, guint16, mix(h ^ 0x22u) % t->items->len);
	if (t->kind == CRAFT_CONTRACT_DELIVER)
		c->has_dest = nearest(self, at[0], at[2], towns, TRUE, c->dest);
	if (t->kind == CRAFT_CONTRACT_HUNT)
		c->has_dest = nearest(self, at[0], at[2], compounds, FALSE, c->dest);
	if ((t->kind == CRAFT_CONTRACT_DELIVER || t->kind == CRAFT_CONTRACT_HUNT) && !c->has_dest)
	{
		craft_contract_free(c);
		return NULL;
	}
	c->title = fill_title(self, t->label, c);
	return c;
}

/* job_key: how an offer is remembered as taken: its day, its stall and its
 * template ("12 100 -48 fetch_food") */
static gchar *
job_key(
	CraftServer         *self,
	const CraftContract *c
){
	return g_strdup_printf("%" G_GUINT64_FORMAT " %d %d %s", craft_server_get_level_time(self) / DAY_TICKS,
	                       (gint)floor(c->giver[0]), (gint)floor(c->giver[2]), c->template_id);
}

/* job_taken: whether @s took @c's job at this stall already today */
static gboolean
job_taken(
	CraftServer         *self,
	const CraftSession  *s,
	const CraftContract *c
){
	g_autofree gchar *key = NULL;

	if (s->jobs_today == NULL)
		return FALSE;
	key = job_key(self, c);
	return g_ptr_array_find_with_equal_func(s->jobs_today, key, g_str_equal, NULL);
}

/* job_take: remembers @c as taken today; other days' are forgotten */
static void
job_take(
	CraftServer         *self,
	CraftSession        *s,
	const CraftContract *c
){
	g_autofree gchar *today = g_strdup_printf("%" G_GUINT64_FORMAT " ", craft_server_get_level_time(self) / DAY_TICKS);
	guint i;

	if (s->jobs_today == NULL)
		s->jobs_today = g_ptr_array_new_with_free_func(g_free);
	for (i = s->jobs_today->len; i > 0; i--)
		if (!g_str_has_prefix(g_ptr_array_index(s->jobs_today, i - 1), today))
			g_ptr_array_remove_index_fast(s->jobs_today, i - 1);
	g_ptr_array_add(s->jobs_today, job_key(self, c));
}

/* offers: the three of the trader at @at today */
static GPtrArray *
offers(
	CraftServer   *self,
	const gdouble *at
){
	GPtrArray *list = g_ptr_array_new_with_free_func(craft_contract_free);
	g_autoptr(GPtrArray) open = g_ptr_array_new();
	guint64 day = craft_server_get_level_time(self) / DAY_TICKS;
	guint32 h = mix((guint32)((gint32)floor(at[0]) * 73856093) ^ (guint32)((gint32)floor(at[2]) * 19349663) ^
	                (guint32)(day * 83492791u) ^ (guint32)self->level->seed);
	guint total = 0;
	guint i;
	guint tries;

	/* what this world can offer at all */
	for (i = 0; self->quests != NULL && i < self->quests->templates->len; i++)
	{
		Template *t = g_ptr_array_index(self->quests->templates, i);

		/* (0.97) one that is nobody's is for worlds without factions, whose
		 * merchants had "nothing for you today" for ever */
		if ((t->faction != NULL ? present(self, t->faction) : !has_factions(self)) && present(self, t->needs))
		{
			g_ptr_array_add(open, t);
			total += t->weight;
		}
	}
	for (tries = 0; total > 0 && list->len < OFFERS && tries < 16; tries++)
	{
		guint pick = mix(h + tries * 0x9e3779b9u) % total;
		Template *t = NULL;
		CraftContract *c;
		guint k;

		for (i = 0; i < open->len; i++)
		{
			Template *u = g_ptr_array_index(open, i);

			if (pick < u->weight)
			{
				t = u;
				break;
			}
			pick -= u->weight;
		}
		/* one of each template a day */
		for (k = 0; t != NULL && k < list->len; k++)
			if (g_strcmp0(((CraftContract *)g_ptr_array_index(list, k))->template_id, t->id) == 0)
				t = NULL;
		if (t == NULL)
			continue;
		c = make_offer(self, t, at, mix(h ^ (tries * 0x632be5abu)));
		if (c != NULL)
			g_ptr_array_add(list, c);
	}
	return list;
}

/* ── progress and pay ────────────────────────────────────────────────── */

static void
pay(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftContract   *c
){
	guint16 coin = craft_item_registry_lookup(self->items, "coin");
	guint left = c->coins;
	g_autofree gchar *line = NULL;

	while (coin != CRAFT_ITEM_NONE && left > 0)
	{
		CraftItemStack st = { coin, (guint16)MIN(left, 64u), 0, 0 };
		guint over;

		left -= st.count;
		over = craft_inventory_add(s->inventory, &st);
		if (over > 0 && region != NULL)
		{
			st.count = (guint16)over;
			craft_region_spawn_item(self, region, s->pos, &st, NULL);
		}
	}
	s->inv_dirty = TRUE;
	if (c->rep != 0)
		craft_people_rep_add(self, s, c->faction, c->rep);
	line = g_strdup_printf("Contract done: %s. Paid %u coins.", c->title, c->coins);
	say(s, line);
	/* 0.66: a jingle for the one paid */
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", "contract_done", s->pos[0],
	                                              s->pos[1] + 1.0, s->pos[2], 1.0));
}

static guint
count_held(
	CraftSession *s,
	guint16       item
){
	guint n = 0;
	guint i;

	for (i = 0; i < craft_inventory_get_size(s->inventory); i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);

		if (st != NULL && st->item == item)
			n += st->count;
	}
	return n;
}

/* take: @n of @item out of the inventory (data 0 means any) */
static void
take(
	CraftSession *s,
	guint16       item,
	guint32       data,
	gboolean      match_data,
	guint         n
){
	guint i;

	for (i = 0; i < craft_inventory_get_size(s->inventory) && n > 0; i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);
		CraftItemStack left;
		guint k;

		if (st == NULL || st->item != item || (match_data && st->data != data))
			continue;
		left = *st;
		k = MIN((guint)left.count, n);
		left.count = (guint16)(left.count - k);
		n -= k;
		craft_inventory_set(s->inventory, i, left.count > 0 ? &left : NULL);
	}
	s->inv_dirty = TRUE;
}

static gboolean
has_parcel(
	CraftServer  *self,
	CraftSession *s,
	guint32       token
){
	guint16 parcel = craft_item_registry_lookup(self->items, "parcel");
	guint i;

	for (i = 0; i < craft_inventory_get_size(s->inventory); i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);

		if (st != NULL && st->item == parcel && parcel != CRAFT_ITEM_NONE && st->data == token)
			return TRUE;
	}
	return FALSE;
}

static gdouble
dist2(
	const gdouble *a,
	const gdouble *b
){
	return (a[0] - b[0]) * (a[0] - b[0]) + (a[2] - b[2]) * (a[2] - b[2]);
}

/**
 * craft_quests_trader: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player sneaking and using a trader
 * @trader: the trader
 *
 * Hands in what is due here (fetch at the giver, deliver at the
 * destination), then lists the trader's offers for today.
 *
 * Returns: %TRUE (the use is the contracts')
 */
gboolean
craft_quests_trader(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftEntity     *trader
){
	gdouble at[3];
	gdouble tpos[3];
	gint home[3];
	guint i;
	gboolean handed = FALSE;
	gboolean had = FALSE;

	/* Fix: CWE-862 Missing Authorization / CWE-285 — INTERACT names the trader by
	 * entity id from anywhere in the region, and unlike craft_trade_interact()
	 * this path never looked at who or how far the player is: a contract could be
	 * handed in (a parcel "delivered" without ever travelling) or offers drawn
	 * from across the map, and a dead or spectating player could collect pay.
	 * The player must be alive, playing, and within TRADER_REACH of the trader */
	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
		return TRUE;
	craft_entity_get_position(trader, tpos);
	if (dist2(tpos, s->pos) + (tpos[1] - s->pos[1]) * (tpos[1] - s->pos[1]) > TRADER_REACH * TRADER_REACH)
		return TRUE;
	craft_trader_get_home(CRAFT_TRADER(trader), home);
	at[0] = home[0] + 0.5;
	at[1] = home[1];
	at[2] = home[2] + 0.5;
	/* 1. hand in */
	for (i = 0; s->contracts != NULL && i < s->contracts->len;)
	{
		CraftContract *c = g_ptr_array_index(s->contracts, i);
		gboolean due = FALSE;

		if (c->kind == CRAFT_CONTRACT_FETCH && dist2(c->giver, at) <= HAND_IN_REACH * HAND_IN_REACH &&
		    count_held(s, c->item) >= c->need)
		{
			take(s, c->item, 0, FALSE, c->need);
			due = TRUE;
		}
		else if (c->kind == CRAFT_CONTRACT_DELIVER && dist2(c->dest, at) <= DEST_REACH * DEST_REACH &&
		         has_parcel(self, s, c->token))
		{
			take(s, craft_item_registry_lookup(self->items, "parcel"), c->token, TRUE, 1);
			due = TRUE;
		}
		if (due)
		{
			pay(self, region, s, c);
			g_ptr_array_remove_index(s->contracts, i);
			handed = TRUE;
			s->contracts_dirty = TRUE;
			continue;
		}
		i++;
	}
	/* 2. today's offers */
	g_clear_pointer(&s->contract_offers, g_ptr_array_unref);
	s->contract_offers = offers(self, at);
	memcpy(s->offers_at, at, sizeof(at));
	/* 0.68: each once a day, done or dropped: a quick job is not a coin mill */
	for (i = s->contract_offers->len; i > 0; i--)
		if (job_taken(self, s, g_ptr_array_index(s->contract_offers, i - 1)))
		{
			g_ptr_array_remove_index(s->contract_offers, i - 1);
			had = TRUE;
		}
	if (s->contract_offers->len == 0)
	{
		if (!handed)
			say(s, had ? "\"That was all I had. Come back tomorrow.\"" : "\"Nothing for you today.\"");
		return TRUE;
	}
	{
		CraftChoices *menu = craft_choices_new();

		for (i = 0; i < s->contract_offers->len; i++)
		{
			CraftContract *c = g_ptr_array_index(s->contract_offers, i);
			g_autofree gchar *take_it = g_strdup_printf("/contract accept %u", i + 1);

			craft_choices_add(menu, TRUE, take_it, "%s: %u coins", c->title, c->coins);
		}
		craft_choices_send(menu, s, "Work for today", "\"Work, if you want it.\" Take a job here; come back for the pay.");
	}
	return TRUE;
}

/**
 * craft_quests_on_kill: (skip)
 * @self: the server
 * @s: the player whose hit killed it
 * @victim: what died
 *
 * Counts a kill towards the player's clear and hunt contracts; a contract
 * done that way is paid at once.
 */
void
craft_quests_on_kill(
	CraftServer  *self,
	CraftSession *s,
	CraftEntity  *victim
){
	const gchar *faction = NULL;
	gboolean zombie;
	gboolean boss = FALSE;
	gdouble pos[3];
	guint i;

	if (s != NULL)
		craft_guide_event(self, s, CRAFT_GUIDE_GOAL_KILL, craft_entity_get_kind(victim), 1);
	if (s == NULL || s->contracts == NULL || s->contracts->len == 0)
		return;
	zombie = g_str_has_prefix(craft_entity_get_kind(victim), "zombie");
	if (CRAFT_IS_HUMAN(victim))
	{
		faction = craft_human_get_faction(CRAFT_HUMAN(victim));
		boss = craft_human_is_boss(CRAFT_HUMAN(victim));
	}
	craft_entity_get_position(victim, pos);
	for (i = 0; i < s->contracts->len;)
	{
		CraftContract *c = g_ptr_array_index(s->contracts, i);
		gboolean counts = FALSE;

		if (c->kind == CRAFT_CONTRACT_CLEAR)
			counts = (zombie && g_strcmp0(c->target, "zombies") == 0) || (faction != NULL && g_strcmp0(c->target, faction) == 0);
		else if (c->kind == CRAFT_CONTRACT_HUNT)
			counts = boss && dist2(pos, c->dest) <= HUNT_REACH * HUNT_REACH;
		if (counts)
		{
			c->have++;
			s->contracts_dirty = TRUE;
			if (c->have >= c->need)
			{
				pay(self, s->region, s, c);
				g_ptr_array_remove_index(s->contracts, i);
				continue;
			}
		}
		i++;
	}
}

/* ── commands ────────────────────────────────────────────────────────── */

/**
 * craft_quests_command: (skip)
 * @self: the server
 * @from: the player
 * @argc: the arguments after /contract (or /contracts)
 * @argv: (array length=argc): them
 *
 * Returns: (transfer full): the reply
 */
gchar *
craft_quests_command(
	CraftServer   *self,
	CraftSession  *from,
	gint           argc,
	gchar        **argv
){
	guint i;

	if (argc >= 2 && g_strcmp0(argv[0], "accept") == 0)
	{
		guint64 n = g_ascii_strtoull(argv[1], NULL, 10);
		CraftContract *c;

		if (from->contract_offers == NULL || n < 1 || n > from->contract_offers->len)
			return g_strdup("contract: sneak and use a trader first, then accept one of its offers");
		/* Fix: CWE-639 — offers are taken where they were made, not from across the map */
		if (dist2(from->pos, from->offers_at) > 16.0 * 16.0)
			return g_strdup("contract: go back to the trader to take it");
		if (from->contracts == NULL)
			from->contracts = g_ptr_array_new_with_free_func(craft_contract_free);
		if (from->contracts->len >= CRAFT_CONTRACT_MAX)
			return g_strdup_printf("contract: you have %u already", CRAFT_CONTRACT_MAX);
		c = g_ptr_array_steal_index(from->contract_offers, (guint)n - 1);
		/* offers listed before midnight, or twice: still once a day */
		if (job_taken(self, from, c))
		{
			craft_contract_free(c);
			return g_strdup("contract: you have had that one today");
		}
		/* the same job twice is one job */
		for (i = 0; i < from->contracts->len; i++)
		{
			CraftContract *o = g_ptr_array_index(from->contracts, i);

			if (g_strcmp0(o->template_id, c->template_id) == 0 && dist2(o->giver, c->giver) < 1.0)
			{
				craft_contract_free(c);
				return g_strdup("contract: you have taken that one");
			}
		}
		if (c->kind == CRAFT_CONTRACT_DELIVER)
		{
			CraftItemStack parcel = { craft_item_registry_lookup(self->items, "parcel"), 1, 0, 0 };

			do
				c->token = g_random_int();
			while (c->token == 0);
			parcel.data = c->token;
			if (parcel.item != CRAFT_ITEM_NONE && craft_inventory_add(from->inventory, &parcel) > 0)
			{
				craft_contract_free(c);
				return g_strdup("contract: your pockets are full: make room for the parcel");
			}
			from->inv_dirty = TRUE;
		}
		g_ptr_array_add(from->contracts, c);
		job_take(self, from, c);
		from->contracts_dirty = TRUE;
		return g_strdup_printf("Taken: %s.", c->title);
	}
	/* the nearest trader's offers (and hand in), as sneaking at it does */
	if (argc >= 1 && g_strcmp0(argv[0], "offers") == 0 && from->region != NULL)
	{
		CraftEntity *best = NULL;
		gdouble best_d = 8.0 * 8.0;

		for (i = 0; i < from->region->entities->len; i++)
		{
			CraftEntity *e = g_ptr_array_index(from->region->entities, i);
			gdouble p[3];
			gdouble d;

			if (!CRAFT_IS_TRADER(e) || craft_entity_is_removed(e) || craft_dealers_is_one(e))
				continue;
			craft_entity_get_position(e, p);
			d = dist2(p, from->pos) + (p[1] - from->pos[1]) * (p[1] - from->pos[1]);
			if (d < best_d)
			{
				best_d = d;
				best = e;
			}
		}
		if (best == NULL)
			return g_strdup("contract: no trader within eight blocks");
		craft_quests_trader(self, from->region, from, best);
		return g_strdup("");
	}
	if (argc >= 2 && g_strcmp0(argv[0], "abandon") == 0)
	{
		guint64 n = g_ascii_strtoull(argv[1], NULL, 10);
		g_autofree gchar *title = NULL;

		if (from->contracts == NULL || n < 1 || n > from->contracts->len)
			return g_strdup("contract: no such contract");
		title = g_strdup(((CraftContract *)g_ptr_array_index(from->contracts, (guint)n - 1))->title);
		g_ptr_array_remove_index(from->contracts, (guint)n - 1);
		from->contracts_dirty = TRUE;
		return g_strdup_printf("Dropped: %s.", title);
	}
	/* the list */
	{
		GString *t;

		/* Fix: CWE-401 Memory Leak — the GString used to be allocated before this
		 * early return, so every /contract (or any unknown subcommand) from a
		 * player with no contracts leaked one: a client could grow the server's
		 * memory at will. Allocate only once there is something to list */
		if (from->contracts == NULL || from->contracts->len == 0)
			return g_strdup("No contracts: sneak and use a trader for work.");
		t = g_string_new(NULL);
		for (i = 0; i < from->contracts->len; i++)
		{
			CraftContract *c = g_ptr_array_index(from->contracts, i);

			g_string_append_printf(t, "%s%u. %s", i ? "  " : "", i + 1, c->title);
			if (c->kind == CRAFT_CONTRACT_CLEAR || c->kind == CRAFT_CONTRACT_HUNT)
				g_string_append_printf(t, " (%u/%u)", c->have, c->need);
		}
		return g_string_free(t, FALSE);
	}
}

/**
 * craft_quests_send: (skip)
 * @self: the server
 * @s: a player whose contracts changed
 *
 * QUESTS: title, progress and the place each leads.
 */
void
craft_quests_send(
	CraftServer  *self,
	CraftSession *s
){
	GVariantBuilder b;
	guint i;

	g_variant_builder_init(&b, G_VARIANT_TYPE("a(ssddb)"));
	for (i = 0; s->contracts != NULL && i < s->contracts->len; i++)
	{
		CraftContract *c = g_ptr_array_index(s->contracts, i);
		g_autofree gchar *progress = NULL;
		const gdouble *to = c->giver;
		gboolean where = TRUE;

		switch (c->kind)
		{
		case CRAFT_CONTRACT_FETCH:
			progress = g_strdup_printf("%u/%u, back to the trader", MIN(count_held(s, c->item), c->need), c->need);
			break;
		case CRAFT_CONTRACT_DELIVER:
			progress = g_strdup(has_parcel(self, s, c->token) ? "carrying the parcel" : "the parcel is lost");
			to = c->dest;
			break;
		case CRAFT_CONTRACT_HUNT:
			progress = g_strdup("at the compound");
			to = c->dest;
			break;
		default:
			progress = g_strdup_printf("%u/%u", c->have, c->need);
			where = FALSE;
			break;
		}
		g_variant_builder_add(&b, "(ssddb)", c->title, progress, to[0], to[2], where);
	}
	/* and the hidden cars their party has heard of (0.76) */
	craft_train_leads_append(self, s, &b);
	/* and what waits for them (0.91) */
	craft_dealers_append(self, s, &b);
	craft_session_send(s, craft_packet_new(CRAFT_PACKET_QUESTS, g_variant_new("(a(ssddb))", &b)));
	s->contracts_dirty = FALSE;
}

/* ── the player's file (world format 34) ─────────────────────────────── */

/**
 * craft_quests_save_lines: (skip)
 * @s: a player
 * @items: the item registry
 * @out: their file's text
 */
void
craft_quests_save_lines(
	CraftSession      *s,
	CraftItemRegistry *items,
	GString           *out
){
	guint i;

	/* 0.68: the jobs taken today (keys of digits, signs, spaces and template names) */
	if (s->jobs_today != NULL && s->jobs_today->len > 0)
	{
		g_string_append(out, "jobs-today:\n");
		for (i = 0; i < s->jobs_today->len; i++)
			g_string_append_printf(out, "  - \"%s\"\n", (const gchar *)g_ptr_array_index(s->jobs_today, i));
	}
	if (s->contracts == NULL || s->contracts->len == 0)
		return;
	g_string_append(out, "contracts:\n");
	for (i = 0; i < s->contracts->len; i++)
	{
		CraftContract *c = g_ptr_array_index(s->contracts, i);
		const CraftItemDef *d = (c->item != CRAFT_ITEM_NONE) ? craft_item_registry_get(items, c->item) : NULL;
		g_autofree gchar *title = g_strescape(c->title, NULL);

		g_string_append_printf(out, "  - { template: \"%s\", title: \"%s\", kind: %d, need: %u, have: %u, coins: %u, rep: %d, "
		                       "faction: \"%s\", giver: [%.1f, %.1f, %.1f], dest: [%.1f, %.1f, %.1f], has_dest: %s, token: %u",
		                       c->template_id, title, c->kind, c->need, c->have, c->coins, c->rep,
		                       c->faction != NULL ? c->faction : "", c->giver[0], c->giver[1], c->giver[2], c->dest[0], c->dest[1],
		                       c->dest[2], c->has_dest ? "true" : "false", c->token);
		if (d != NULL)
			g_string_append_printf(out, ", item: \"%s\"", d->name);
		if (c->target != NULL)
			g_string_append_printf(out, ", target: \"%s\"", c->target);
		g_string_append(out, " }\n");
	}
}

static gboolean
name_ok(
	const gchar *v
){
	const gchar *p;

	if (v == NULL || strlen(v) > 64)
		return FALSE;
	for (p = v; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '_')
			return FALSE;
	return TRUE;
}

static gboolean
triple(
	YamlMapping *m,
	const gchar *key,
	gdouble     *out
){
	YamlSequence *q = yaml_mapping_has_member(m, key) ? yaml_mapping_get_sequence_member(m, key) : NULL;
	guint a;

	if (q == NULL || yaml_sequence_get_length(q) != 3)
		return FALSE;
	for (a = 0; a < 3; a++)
	{
		out[a] = yaml_sequence_get_double_element(q, a);
		if (!isfinite(out[a]) || fabs(out[a]) > 2.0e6)
			return FALSE;
	}
	return TRUE;
}

/**
 * craft_quests_load: (skip)
 * @items: the item registry
 * @s: a player being loaded
 * @m: their file
 *
 * Takes their contracts back (a malformed one is left out).
 */
void
craft_quests_load(
	CraftItemRegistry *items,
	CraftSession      *s,
	YamlMapping       *m
){
	YamlSequence *list = yaml_mapping_has_member(m, "contracts") ? yaml_mapping_get_sequence_member(m, "contracts") : NULL;
	YamlSequence *taken = yaml_mapping_has_member(m, "jobs-today") ? yaml_mapping_get_sequence_member(m, "jobs-today") : NULL;
	guint i;

	for (i = 0; taken != NULL && i < yaml_sequence_get_length(taken) && i < MAX_TAKEN; i++)
	{
		YamlNode *n = yaml_sequence_get_element(taken, i);
		const gchar *key = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_string(n) : NULL;

		if (key == NULL || strlen(key) > 128 || strspn(key, KEY_CHARS) != strlen(key))
			continue;
		if (s->jobs_today == NULL)
			s->jobs_today = g_ptr_array_new_with_free_func(g_free);
		g_ptr_array_add(s->jobs_today, g_strdup(key));
	}
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlNode *n = yaml_sequence_get_element(list, i);
		YamlMapping *c = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		CraftContract *k;
		const gchar *tmpl;
		const gchar *title;
		const gchar *faction;

		if (c == NULL)
			continue;
		tmpl = yaml_mapping_has_member(c, "template") ? yaml_mapping_get_string_member(c, "template") : NULL;
		title = yaml_mapping_has_member(c, "title") ? yaml_mapping_get_string_member(c, "title") : NULL;
		faction = yaml_mapping_has_member(c, "faction") ? yaml_mapping_get_string_member(c, "faction") : NULL;
		/* Fix: CWE-20 — a hand-edited file: names that could be names, sane numbers */
		if (!name_ok(tmpl) || title == NULL || strlen(title) > 200 || (faction != NULL && *faction != '\0' && !name_ok(faction)))
			continue;
		k = g_new0(CraftContract, 1);
		k->template_id = g_strdup(tmpl);
		k->title = g_strdup(title);
		k->kind = yaml_mapping_has_member(c, "kind") ? (gint)CLAMP(yaml_mapping_get_int_member(c, "kind"), 0, 3) : 0;
		k->need = yaml_mapping_has_member(c, "need") ? (guint)CLAMP(yaml_mapping_get_int_member(c, "need"), 1, 64) : 1;
		k->have = yaml_mapping_has_member(c, "have") ? (guint)CLAMP(yaml_mapping_get_int_member(c, "have"), 0, 64) : 0;
		k->coins = yaml_mapping_has_member(c, "coins") ? (guint)CLAMP(yaml_mapping_get_int_member(c, "coins"), 0, 1000) : 0;
		k->rep = yaml_mapping_has_member(c, "rep") ? (gint)CLAMP(yaml_mapping_get_int_member(c, "rep"), -50, 50) : 0;
		k->faction = (faction != NULL && *faction != '\0') ? g_strdup(faction) : NULL;
		k->has_dest = yaml_mapping_has_member(c, "has_dest") && yaml_mapping_get_boolean_member(c, "has_dest");
		k->token = yaml_mapping_has_member(c, "token") ? (guint32)CLAMP(yaml_mapping_get_int_member(c, "token"), 0, G_MAXUINT32) : 0;
		if (yaml_mapping_has_member(c, "item"))
			k->item = craft_item_registry_lookup(items, yaml_mapping_get_string_member(c, "item"));
		if (yaml_mapping_has_member(c, "target") && name_ok(yaml_mapping_get_string_member(c, "target")))
			k->target = g_strdup(yaml_mapping_get_string_member(c, "target"));
		if (!triple(c, "giver", k->giver) || !triple(c, "dest", k->dest) ||
		    (k->kind == CRAFT_CONTRACT_FETCH && k->item == CRAFT_ITEM_NONE) || (k->kind == CRAFT_CONTRACT_CLEAR && k->target == NULL))
		{
			craft_contract_free(k);
			continue;
		}
		if (s->contracts == NULL)
			s->contracts = g_ptr_array_new_with_free_func(craft_contract_free);
		if (s->contracts->len < CRAFT_CONTRACT_MAX)
			g_ptr_array_add(s->contracts, k);
		else
			craft_contract_free(k);
	}
	s->contracts_dirty = TRUE;
}
