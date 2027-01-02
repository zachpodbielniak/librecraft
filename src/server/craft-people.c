/* craft-people.c - people and factions (0.57): who they are, what they carry, what they think of you
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * docs/gameplay/people.org has the long version.  Three parts:
 *
 *   the tables   data/factions.yaml (factions, who fights whom, the
 *                reputation rules, the kinds of people, who lives where)
 *                and data/loadouts.yaml (what they carry), read once at
 *                start (read-only afterwards: any thread reads them).
 *   reputation   each player's standing with each faction, kept in their
 *                session and player file: what decides whether a
 *                faction's people shoot them, leave them be or guard them.
 *   CraftHuman   a person: a mob with a faction, a gun, a melee weapon,
 *                armour and pockets.  It looks for what its faction is
 *                hostile to (players by reputation, people of hostile
 *                factions, monsters), checks it can see it (glass and
 *                leaves are seen through), keeps to its gun's range and
 *                shoots through the combat code (craft_combat_fire), falls
 *                back on its melee weapon, flees when badly hurt, goes to
 *                look at gunfire, loots bodies a stack at a time and holds
 *                its post.  When it dies, all it carried is on its body.
 *   settlements  in a city world, a village's guards and a compound's
 *                garrison and boss are put there when a player comes near
 *                (craft_people_region_tick); a compound whose boss fell
 *                stays empty for reset_days, then comes back with its
 *                lockers restocked.  settlements.yaml keeps when.
 *
 * Threads: a CraftHuman, like every entity, is ticked by its region's
 * thread; reputation is a session's (its region's thread too, or the
 * global tick); the settlement records are shared by every region and
 * live under people->lock.
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define MAX_FACTIONS   (16)
#define MONSTERS       (MAX_FACTIONS)   /* the hostile table's column for every hostile mob */
#define HUMAN_SLOTS    (24)
#define DESPAWN_RANGE  (160.0)
#define SHOULDERS     (0.7)     /* people nearer than this push apart */
#define PUSH          (1.4)     /* blocks a second */
#define LOOK_EVERY     (5)
#define FLEE_TICKS     (80)

/* ========================================================================
 * small helpers
 * ======================================================================== */

/* takes up to @n of @item out of @inv */
static void
take_items(
	CraftInventory *inv,
	guint16         item,
	guint           n
){
	guint i;

	for (i = 0; n > 0 && i < craft_inventory_get_size(inv); i++)
	{
		CraftItemStack st = *craft_inventory_get(inv, i);
		guint k;

		if (craft_item_stack_is_empty(&st) || st.item != item)
			continue;
		k = MIN(n, (guint)st.count);
		st.count = (guint16)(st.count - k);
		n -= k;
		craft_inventory_set(inv, i, st.count > 0 ? &st : NULL);
	}
}

static gboolean
inv_empty(
	CraftInventory *inv
){
	guint i;

	for (i = 0; i < craft_inventory_get_size(inv); i++)
		if (!craft_item_stack_is_empty(craft_inventory_get(inv, i)))
			return FALSE;
	return TRUE;
}

/* a player by name (the global tick: commands) */
static CraftSession *
session_named(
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

/* ========================================================================
 * the tables
 * ======================================================================== */

typedef struct
{
	gchar    *name;
	gchar    *label;
	gboolean  hostile;            /* to players at first */
} PeopleFaction;

typedef struct
{
	guint16  item;
	gint     lo;
	gint     hi;
} PeopleCarry;

typedef struct
{
	gchar   *name;
	guint16  gun;
	guint16  ammo;
	gint     rounds_lo;
	gint     rounds_hi;
	guint16  melee;
	guint16  armour[CRAFT_ARMOUR_N_SLOTS];
	guint    n_armour;
	GArray  *carry;               /* PeopleCarry */
} PeopleLoadout;

typedef struct
{
	gchar    *name;
	gint      faction;
	gchar    *models[4];
	guint     n_models;
	GHashTable *job_models;  /* (nullable) (0.77) a resident's job → model */
	gdouble   health;
	gdouble   speed;
	gdouble   sight;
	gdouble   accuracy;
	gint      loadout[8];
	guint     weight[8];
	guint     n_loadouts;
	gboolean  loots;
	gboolean  guards;
	gboolean  boss;
} PeopleKind;

typedef struct
{
	gint      alive;
	gboolean  has_boss;
} Settlement;

struct _CraftPeople
{
	PeopleFaction  factions[MAX_FACTIONS];
	guint          n_factions;
	gboolean       hostile[MAX_FACTIONS][MAX_FACTIONS + 1];
	GPtrArray     *loadouts;      /* PeopleLoadout (owned) */
	GPtrArray     *kinds;         /* PeopleKind (owned) */
	/* reputation */
	gint           rep_start, rep_min, rep_max, hostile_below, friendly_above;
	gint           rep_kill, rep_kill_ally, rep_hurt, rep_kill_enemy, rep_trade;
	/* settlements */
	gchar        **village_guards;
	gint           village_count;
	gchar        **compound_garrison;
	gchar        **compound_boss;
	gint           compound_count;
	gdouble        reset_days;
	GMutex         lock;
	GHashTable    *settlements;   /* gint64 centre key → Settlement */
	GHashTable    *cleared;       /* gint64 centre key → guint64 level time the boss fell */
};

static void
loadout_free(
	gpointer data
){
	PeopleLoadout *l = data;

	g_free(l->name);
	if (l->carry != NULL)
		g_array_unref(l->carry);
	g_free(l);
}

static void
kind_free(
	gpointer data
){
	PeopleKind *k = data;
	guint i;

	g_free(k->name);
	for (i = 0; i < k->n_models; i++)
		g_free(k->models[i]);
	g_clear_pointer(&k->job_models, g_hash_table_unref);
	g_free(k);
}

static gint
faction_index(
	CraftPeople *self,
	const gchar *name
){
	guint i;

	if (g_strcmp0(name, "monsters") == 0)
		return MONSTERS;
	for (i = 0; i < self->n_factions; i++)
		if (g_strcmp0(self->factions[i].name, name) == 0)
			return (gint)i;
	return -1;
}

static gint
loadout_index(
	CraftPeople *self,
	const gchar *name
){
	guint i;

	for (i = 0; i < self->loadouts->len; i++)
		if (g_strcmp0(((PeopleLoadout *)g_ptr_array_index(self->loadouts, i))->name, name) == 0)
			return (gint)i;
	return -1;
}

static const PeopleKind *
kind_named(
	CraftPeople *self,
	const gchar *name
){
	guint i;

	for (i = 0; self != NULL && i < self->kinds->len; i++)
		if (g_strcmp0(((PeopleKind *)g_ptr_array_index(self->kinds, i))->name, name) == 0)
			return g_ptr_array_index(self->kinds, i);
	return NULL;
}

static gint
int_of(
	YamlMapping *m,
	const gchar *key,
	gint         def
){
	return (m != NULL && yaml_mapping_has_member(m, key)) ? (gint)yaml_mapping_get_int_member(m, key) : def;
}

static gdouble
double_of(
	YamlMapping *m,
	const gchar *key,
	gdouble      def,
	gdouble      lo,
	gdouble      hi
){
	gdouble v = (m != NULL && yaml_mapping_has_member(m, key)) ? yaml_mapping_get_double_member(m, key) : def;

	return isfinite(v) ? CLAMP(v, lo, hi) : def;
}

static gchar **
names_of(
	YamlMapping *m,
	const gchar *key
){
	YamlSequence *seq = (m != NULL) ? yaml_mapping_get_sequence_member(m, key) : NULL;
	GPtrArray *out = g_ptr_array_new();
	guint i;

	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq); i++)
		g_ptr_array_add(out, g_strdup(yaml_sequence_get_string_element(seq, i)));
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/* [lo, hi] of a two-element sequence (or one number) */
static void
range_of(
	YamlNode *n,
	gint     *lo,
	gint     *hi
){
	if (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SEQUENCE &&
	    yaml_sequence_get_length(yaml_node_get_sequence(n)) >= 2)
	{
		*lo = (gint)yaml_sequence_get_int_element(yaml_node_get_sequence(n), 0);
		*hi = (gint)yaml_sequence_get_int_element(yaml_node_get_sequence(n), 1);
	}
	else if (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR)
		*lo = *hi = (gint)g_ascii_strtoll(yaml_node_get_string(n), NULL, 10);
	*lo = CLAMP(*lo, 0, 512);
	*hi = CLAMP(*hi, *lo, 512);
}

static guint16
item_of(
	CraftItemRegistry *items,
	YamlMapping       *m,
	const gchar       *key,
	const gchar       *what
){
	const gchar *name = (m != NULL && yaml_mapping_has_member(m, key)) ? yaml_mapping_get_string_member(m, key) : NULL;
	guint16 id = (name != NULL) ? craft_item_registry_lookup(items, name) : CRAFT_ITEM_NONE;

	if (name != NULL && id == CRAFT_ITEM_NONE)
		g_warning("loadouts.yaml: %s: no item called %s", what, name);
	return id;
}

static CraftEntity *human_factory(const gchar *kind, gpointer user_data);

/* names go into players' files and packets: nothing that needs quoting */
static gboolean
plain_key(
	const gchar *name
){
	gsize i;

	if (name == NULL || *name == '\0' || strlen(name) > 48)
		return FALSE;
	for (i = 0; name[i] != '\0'; i++)
		if (!g_ascii_islower(name[i]) && !g_ascii_isdigit(name[i]) && name[i] != '_')
			return FALSE;
	return TRUE;
}

static void
load_loadouts(
	CraftPeople       *self,
	CraftItemRegistry *items,
	YamlMapping       *top
){
	YamlMapping *all = yaml_mapping_get_mapping_member(top, "loadouts");
	guint i;

	for (i = 0; all != NULL && i < yaml_mapping_get_size(all); i++)
	{
		YamlNode *v = yaml_mapping_get_value(all, i);
		YamlMapping *m = (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(v) : NULL;
		PeopleLoadout *l;
		YamlSequence *armour;
		YamlMapping *carry;
		guint k;

		if (m == NULL || !plain_key(yaml_mapping_get_key(all, i)))
			continue;
		if (loadout_index(self, yaml_mapping_get_key(all, i)) >= 0)
			continue;
		l = g_new0(PeopleLoadout, 1);
		l->name = g_strdup(yaml_mapping_get_key(all, i));
		l->gun = item_of(items, m, "gun", l->name);
		l->ammo = item_of(items, m, "ammo", l->name);
		l->melee = item_of(items, m, "melee", l->name);
		range_of(yaml_mapping_get_member(m, "rounds"), &l->rounds_lo, &l->rounds_hi);
		armour = yaml_mapping_get_sequence_member(m, "armour");
		for (k = 0; armour != NULL && k < yaml_sequence_get_length(armour) && l->n_armour < CRAFT_ARMOUR_N_SLOTS; k++)
		{
			guint16 id = craft_item_registry_lookup(items, yaml_sequence_get_string_element(armour, k));

			if (id != CRAFT_ITEM_NONE)
				l->armour[l->n_armour++] = id;
		}
		l->carry = g_array_new(FALSE, TRUE, sizeof(PeopleCarry));
		carry = yaml_mapping_get_mapping_member(m, "carry");
		for (k = 0; carry != NULL && k < yaml_mapping_get_size(carry); k++)
		{
			PeopleCarry c = { 0, 0, 0 };

			c.item = craft_item_registry_lookup(items, yaml_mapping_get_key(carry, k));
			range_of(yaml_mapping_get_value(carry, k), &c.lo, &c.hi);
			if (c.item == CRAFT_ITEM_NONE)
				g_warning("loadouts.yaml: %s: no item called %s", l->name, yaml_mapping_get_key(carry, k));
			else
				g_array_append_val(l->carry, c);
		}
		g_ptr_array_add(self->loadouts, l);
	}
}

/*
 * load_factions:
 *
 * @extra: a mod's file (0.81): its factions, who they fight and its kinds
 * of people join the game's; how reputation works and who lives where stay
 * the game's.
 */
static void
load_factions(
	CraftPeople *self,
	YamlMapping *top,
	gboolean     extra
){
	YamlMapping *f = yaml_mapping_get_mapping_member(top, "factions");
	YamlSequence *pairs = yaml_mapping_get_sequence_member(top, "hostile");
	YamlMapping *rep = yaml_mapping_get_mapping_member(top, "reputation");
	YamlMapping *people = yaml_mapping_get_mapping_member(top, "people");
	YamlMapping *settle = yaml_mapping_get_mapping_member(top, "settlements");
	YamlMapping *v;
	YamlMapping *c;
	guint i;

	/* 1. factions */
	for (i = 0; f != NULL && i < yaml_mapping_get_size(f) && self->n_factions < MAX_FACTIONS; i++)
	{
		YamlNode *n = yaml_mapping_get_value(f, i);
		YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		PeopleFaction *pf;

		if (!plain_key(yaml_mapping_get_key(f, i)))
		{
			g_message("librecraft: factions.yaml: faction %u: a name is 1 to 48 of a-z, 0-9 and _", i + 1);
			continue;
		}
		if (faction_index(self, yaml_mapping_get_key(f, i)) >= 0)
		{
			g_message("librecraft: factions.yaml: there is a faction called %s already", yaml_mapping_get_key(f, i));
			continue;
		}
		pf = &self->factions[self->n_factions++];
		pf->name = g_strdup(yaml_mapping_get_key(f, i));
		pf->label = g_strdup((m != NULL && yaml_mapping_has_member(m, "label")) ? yaml_mapping_get_string_member(m, "label") : pf->name);
		pf->hostile = m == NULL || !yaml_mapping_has_member(m, "attitude") ||
		              g_strcmp0(yaml_mapping_get_string_member(m, "attitude"), "friendly") != 0;
	}
	/* 2. who fights whom, both ways */
	for (i = 0; pairs != NULL && i < yaml_sequence_get_length(pairs); i++)
	{
		YamlSequence *pr = yaml_node_get_sequence(yaml_sequence_get_element(pairs, i));
		gint a;
		gint b;

		if (pr == NULL || yaml_sequence_get_length(pr) < 2)
			continue;
		a = faction_index(self, yaml_sequence_get_string_element(pr, 0));
		b = faction_index(self, yaml_sequence_get_string_element(pr, 1));
		if (a < 0 || b < 0 || (a == MONSTERS && b == MONSTERS))
		{
			g_warning("factions.yaml: hostile pair %u names a faction there is not", i);
			continue;
		}
		if (a == MONSTERS)
		{
			a = b;
			b = MONSTERS;
		}
		self->hostile[a][b] = TRUE;
		if (b != MONSTERS)
			self->hostile[b][a] = TRUE;
	}
	/* 3. reputation */
	if (extra)
		goto kinds;
	self->rep_start = int_of(rep, "start", 0);
	self->rep_min = -100;
	self->rep_max = 100;
	if (rep != NULL)
		range_of(yaml_mapping_get_member(rep, "range"), &self->rep_min, &self->rep_max);
	/* a range of negative numbers: range_of clamps at 0, so read it plainly */
	if (rep != NULL && yaml_mapping_get_sequence_member(rep, "range") != NULL)
	{
		YamlSequence *r = yaml_mapping_get_sequence_member(rep, "range");

		self->rep_min = CLAMP((gint)yaml_sequence_get_int_element(r, 0), -10000, 0);
		self->rep_max = CLAMP((gint)yaml_sequence_get_int_element(r, 1), 0, 10000);
	}
	self->hostile_below = int_of(rep, "hostile_below", -15);
	self->friendly_above = int_of(rep, "friendly_above", 25);
	self->rep_kill = int_of(rep, "kill", -30);
	self->rep_kill_ally = int_of(rep, "kill_ally", -10);
	self->rep_hurt = int_of(rep, "hurt", -4);
	self->rep_kill_enemy = int_of(rep, "kill_enemy", 6);
	self->rep_trade = int_of(rep, "trade", 1);
kinds:
	/* 4. kinds of people */
	for (i = 0; people != NULL && i < yaml_mapping_get_size(people); i++)
	{
		YamlNode *n = yaml_mapping_get_value(people, i);
		YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		YamlSequence *models;
		YamlMapping *lo;
		PeopleKind *k;
		guint j;

		if (m == NULL || !plain_key(yaml_mapping_get_key(people, i)) || kind_named(self, yaml_mapping_get_key(people, i)) != NULL)
			continue;
		if (craft_mob_kind_is_taken(yaml_mapping_get_key(people, i), human_factory))
		{
			g_message("librecraft: factions.yaml: %s is the name of another mob", yaml_mapping_get_key(people, i));
			continue;
		}
		k = g_new0(PeopleKind, 1);
		k->name = g_strdup(yaml_mapping_get_key(people, i));
		k->faction = faction_index(self, yaml_mapping_has_member(m, "faction") ? yaml_mapping_get_string_member(m, "faction") : NULL);
		if (k->faction < 0 || k->faction == MONSTERS)
		{
			g_warning("factions.yaml: %s belongs to no faction there is", k->name);
			kind_free(k);
			continue;
		}
		models = yaml_mapping_get_sequence_member(m, "models");
		for (j = 0; models != NULL && j < yaml_sequence_get_length(models) && k->n_models < G_N_ELEMENTS(k->models); j++)
			k->models[k->n_models++] = g_strdup(yaml_sequence_get_string_element(models, j));
		{
			YamlMapping *jobs = yaml_mapping_get_mapping_member(m, "job_models");

			for (j = 0; jobs != NULL && j < yaml_mapping_get_size(jobs); j++)
			{
				const gchar *job = yaml_mapping_get_key(jobs, j);
				const gchar *model = yaml_mapping_get_string_member(jobs, job);

				if (model == NULL)
					continue;
				if (k->job_models == NULL)
					k->job_models = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
				g_hash_table_insert(k->job_models, g_strdup(job), g_strdup(model));
			}
		}
		k->health = double_of(m, "health", 20.0, 1.0, 1000.0);
		k->speed = double_of(m, "speed", 3.0, 0.5, 12.0);
		k->sight = double_of(m, "sight", 32.0, 4.0, 128.0);
		k->accuracy = double_of(m, "accuracy", 0.6, 0.0, 1.0);
		lo = yaml_mapping_get_mapping_member(m, "loadouts");
		for (j = 0; lo != NULL && j < yaml_mapping_get_size(lo) && k->n_loadouts < G_N_ELEMENTS(k->loadout); j++)
		{
			gint idx = loadout_index(self, yaml_mapping_get_key(lo, j));
			YamlNode *w = yaml_mapping_get_value(lo, j);

			if (idx < 0)
			{
				g_warning("factions.yaml: %s: no loadout called %s", k->name, yaml_mapping_get_key(lo, j));
				continue;
			}
			k->loadout[k->n_loadouts] = idx;
			k->weight[k->n_loadouts++] = (guint)CLAMP(g_ascii_strtoll(w != NULL ? yaml_node_get_string(w) : "1", NULL, 10), 1, 1000);
		}
		k->loots = yaml_mapping_has_member(m, "loots") && yaml_mapping_get_boolean_member(m, "loots");
		k->guards = yaml_mapping_has_member(m, "guards") && yaml_mapping_get_boolean_member(m, "guards");
		k->boss = yaml_mapping_has_member(m, "boss") && yaml_mapping_get_boolean_member(m, "boss");
		g_ptr_array_add(self->kinds, k);
	}
	/* 5. who lives where */
	if (extra)
		return;
	v = (settle != NULL) ? yaml_mapping_get_mapping_member(settle, "village") : NULL;
	c = (settle != NULL) ? yaml_mapping_get_mapping_member(settle, "compound") : NULL;
	self->village_guards = names_of(v, "guards");
	self->village_count = CLAMP(int_of(v, "count", 4), 0, 32);
	self->compound_garrison = names_of(c, "garrison");
	self->compound_boss = names_of(c, "boss");
	self->compound_count = CLAMP(int_of(c, "count", 8), 0, 64);
	self->reset_days = double_of(c, "reset_days", 3.0, 0.0, 365.0);
}

static void
people_free(
	CraftPeople *self
){
	guint i;

	for (i = 0; i < self->n_factions; i++)
	{
		g_free(self->factions[i].name);
		g_free(self->factions[i].label);
	}
	g_clear_pointer(&self->loadouts, g_ptr_array_unref);
	g_clear_pointer(&self->kinds, g_ptr_array_unref);
	g_strfreev(self->village_guards);
	g_strfreev(self->compound_garrison);
	g_strfreev(self->compound_boss);
	g_clear_pointer(&self->settlements, g_hash_table_unref);
	g_clear_pointer(&self->cleared, g_hash_table_unref);
	g_mutex_clear(&self->lock);
	g_free(self);
}

static CraftEntity *
human_factory(
	const gchar *kind,
	gpointer     user_data
){
	(void)user_data;
	return craft_human_new(kind);
}

/**
 * craft_people_init: (skip)
 * @self: the server
 *
 * Reads data/factions.yaml and data/loadouts.yaml (missing files: no
 * people) and registers every kind of person as a mob kind, for spawn
 * tables and /summon.
 */
void
craft_people_init(
	CraftServer *self
){
	g_autofree gchar *fpath = g_build_filename(craft_get_data_dir(), "factions.yaml", NULL);
	g_autofree gchar *lpath = g_build_filename(craft_get_data_dir(), "loadouts.yaml", NULL);
	g_autoptr(YamlParser) fp = yaml_parser_new();
	g_autoptr(YamlParser) lp = yaml_parser_new();
	g_autoptr(GError) error = NULL;
	CraftPeople *p;
	guint i;

	if (!g_file_test(fpath, G_FILE_TEST_EXISTS))
		return;
	if (!yaml_parser_load_from_file(fp, fpath, &error) || yaml_parser_get_root(fp) == NULL ||
	    yaml_node_get_node_type(yaml_parser_get_root(fp)) != YAML_NODE_MAPPING)
	{
		g_warning("%s: %s: no people", fpath, error != NULL ? error->message : "not a mapping");
		return;
	}
	g_clear_error(&error);
	p = g_new0(CraftPeople, 1);
	g_mutex_init(&p->lock);
	p->loadouts = g_ptr_array_new_with_free_func(loadout_free);
	p->kinds = g_ptr_array_new_with_free_func(kind_free);
	p->settlements = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	p->cleared = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	if (g_file_test(lpath, G_FILE_TEST_EXISTS))
	{
		if (yaml_parser_load_from_file(lp, lpath, &error) && yaml_parser_get_root(lp) != NULL &&
		    yaml_node_get_node_type(yaml_parser_get_root(lp)) == YAML_NODE_MAPPING)
			load_loadouts(p, self->items, yaml_node_get_mapping(yaml_parser_get_root(lp)));
		else
			g_warning("%s: %s", lpath, error != NULL ? error->message : "not a mapping");
	}
	load_factions(p, yaml_node_get_mapping(yaml_parser_get_root(fp)), FALSE);
	/* and the mods' (0.81) */
	{
		g_autoptr(GPtrArray) dirs = craft_server_mod_data_dirs(self, NULL);

		for (i = 0; i < dirs->len; i++)
		{
			g_autofree gchar *mf = g_build_filename(g_ptr_array_index(dirs, i), "factions.yaml", NULL);
			g_autofree gchar *ml = g_build_filename(g_ptr_array_index(dirs, i), "loadouts.yaml", NULL);
			g_autoptr(YamlParser) f2 = yaml_parser_new();
			g_autoptr(YamlParser) l2 = yaml_parser_new();

			if (g_file_test(ml, G_FILE_TEST_EXISTS) && yaml_parser_load_from_file(l2, ml, NULL) && yaml_parser_get_root(l2) != NULL &&
			    yaml_node_get_node_type(yaml_parser_get_root(l2)) == YAML_NODE_MAPPING)
				load_loadouts(p, self->items, yaml_node_get_mapping(yaml_parser_get_root(l2)));
			if (g_file_test(mf, G_FILE_TEST_EXISTS) && yaml_parser_load_from_file(f2, mf, NULL) && yaml_parser_get_root(f2) != NULL &&
			    yaml_node_get_node_type(yaml_parser_get_root(f2)) == YAML_NODE_MAPPING)
				load_factions(p, yaml_node_get_mapping(yaml_parser_get_root(f2)), TRUE);
		}
	}
	self->people = p;
	for (i = 0; i < p->kinds->len; i++)
		craft_mob_kind_register(((PeopleKind *)g_ptr_array_index(p->kinds, i))->name, human_factory, NULL);
	g_message("people: %u factions, %u kinds of people, %u loadouts", p->n_factions, p->kinds->len, p->loadouts->len);
}

/**
 * craft_people_check_files: (skip)
 * @self: a server with its items
 * @dir: a mod's directory
 * @problems: (element-type utf8): what is wrong with its factions.yaml and
 *   loadouts.yaml is added here
 */
void
craft_people_check_files(
	CraftServer *self,
	const gchar *dir,
	GPtrArray   *problems
){
	g_autofree gchar *base = g_build_filename(craft_get_data_dir(), "factions.yaml", NULL);
	g_autoptr(YamlParser) bp = yaml_parser_new();
	g_autoptr(GHashTable) factions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	YamlMapping *top[3] = { NULL, NULL, NULL };   /* the game's factions, the mod's, the mod's loadouts */
	g_autoptr(YamlParser) fp = yaml_parser_new();
	g_autoptr(YamlParser) lp = yaml_parser_new();
	YamlParser *parsers[3];
	guint i;
	guint k;

	parsers[0] = bp;
	parsers[1] = fp;
	parsers[2] = lp;
	for (i = 0; i < 3; i++)
	{
		g_autofree gchar *path = (i == 0) ? g_strdup(base) : g_build_filename(dir, i == 1 ? "factions.yaml" : "loadouts.yaml", NULL);
		g_autoptr(GError) error = NULL;
		YamlNode *root;

		if (!g_file_test(path, G_FILE_TEST_EXISTS))
			continue;
		root = yaml_parser_load_from_file(parsers[i], path, &error) ? yaml_parser_get_root(parsers[i]) : NULL;
		if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
			g_ptr_array_add(problems, g_strdup_printf("%s: %s", path, error != NULL ? error->message : "not a mapping"));
		else
			top[i] = yaml_node_get_mapping(root);
	}
	/* 1. each person's faction is one there is */
	for (i = 0; i < 2; i++)
	{
		YamlMapping *f = (top[i] != NULL) ? yaml_mapping_get_mapping_member(top[i], "factions") : NULL;

		for (k = 0; f != NULL && k < yaml_mapping_get_size(f); k++)
		{
			if (!plain_key(yaml_mapping_get_key(f, k)))
				g_ptr_array_add(problems, g_strdup_printf("factions.yaml: faction %u: a name is 1 to 48 of a-z, 0-9 and _", k + 1));
			g_hash_table_add(factions, g_strdup(yaml_mapping_get_key(f, k)));
		}
	}
	if (top[1] != NULL)
	{
		YamlMapping *people = yaml_mapping_get_mapping_member(top[1], "people");

		for (k = 0; people != NULL && k < yaml_mapping_get_size(people); k++)
		{
			const gchar *name = yaml_mapping_get_key(people, k);
			YamlMapping *m = yaml_mapping_get_mapping_member(people, name);
			const gchar *f = (m != NULL && yaml_mapping_has_member(m, "faction")) ? yaml_mapping_get_string_member(m, "faction") : NULL;

			if (!plain_key(name))
				g_ptr_array_add(problems, g_strdup_printf("factions.yaml: person %u: a name is 1 to 48 of a-z, 0-9 and _", k + 1));
			else if (craft_mob_kind_is_taken(name, human_factory))
				g_ptr_array_add(problems, g_strdup_printf("factions.yaml: %s is the name of another mob", name));
			if (f == NULL || !g_hash_table_contains(factions, f))
				g_ptr_array_add(problems, g_strdup_printf("factions.yaml: %s: there is no faction called %s", name, f != NULL ? f : "(none)"));
		}
	}
	/* 2. each thing they carry is one there is */
	if (top[2] != NULL)
	{
		static const gchar *const keys[] = { "gun", "ammo", "melee" };
		YamlMapping *all = yaml_mapping_get_mapping_member(top[2], "loadouts");

		for (k = 0; all != NULL && k < yaml_mapping_get_size(all); k++)
		{
			const gchar *name = yaml_mapping_get_key(all, k);
			YamlMapping *m = yaml_mapping_get_mapping_member(all, name);

			if (!plain_key(name))
				g_ptr_array_add(problems, g_strdup_printf("loadouts.yaml: loadout %u: a name is 1 to 48 of a-z, 0-9 and _", k + 1));

			for (i = 0; m != NULL && i < G_N_ELEMENTS(keys); i++)
			{
				const gchar *item = yaml_mapping_has_member(m, keys[i]) ? yaml_mapping_get_string_member(m, keys[i]) : NULL;

				if (item != NULL && craft_item_registry_lookup(self->items, item) == CRAFT_ITEM_NONE)
					g_ptr_array_add(problems, g_strdup_printf("loadouts.yaml: %s: there is no item called %s", name, item));
			}
		}
	}
}

void
craft_people_free(
	CraftServer *self
){
	if (self->people != NULL)
		people_free(self->people);
	self->people = NULL;
}

/* is faction @f in this world (the mode names it)? */
static gboolean
present(
	CraftServer *self,
	gint         f
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	guint i;

	if (ms == NULL || ms->factions == NULL || f < 0 || f >= (gint)self->people->n_factions)
		return FALSE;
	for (i = 0; ms->factions[i] != NULL; i++)
		if (g_strcmp0(ms->factions[i], self->people->factions[f].name) == 0)
			return TRUE;
	return FALSE;
}

/* ========================================================================
 * reputation
 * ======================================================================== */

/**
 * craft_people_reputation: (skip)
 * @self: the server
 * @s: a player
 * @faction: a faction's name
 *
 * Returns: the player's standing with the faction
 */
gint
craft_people_reputation(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *faction
){
	gpointer v;

	if (self->people == NULL || s->reputation == NULL)
		return 0;
	if (g_hash_table_lookup_extended(s->reputation, faction, NULL, &v))
		return GPOINTER_TO_INT(v);
	return self->people->rep_start;
}

/* the player's standing moves by @delta, within the range; told when the faction turns */
static void
rep_change(
	CraftServer  *self,
	CraftSession *s,
	gint          f,
	gint          delta
){
	CraftPeople *p = self->people;
	const PeopleFaction *pf;
	gint before;
	gint after;
	gboolean was;
	gboolean now;

	if (p == NULL || f < 0 || f >= (gint)p->n_factions || delta == 0)
		return;
	pf = &p->factions[f];
	if (s->reputation == NULL)
		s->reputation = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	before = craft_people_reputation(self, s, pf->name);
	after = CLAMP(before + delta, p->rep_min, p->rep_max);
	g_hash_table_replace(s->reputation, g_strdup(pf->name), GINT_TO_POINTER(after));
	was = pf->hostile ? before < p->friendly_above : before < p->hostile_below;
	now = pf->hostile ? after < p->friendly_above : after < p->hostile_below;
	if (was != now)
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
		                   now ? g_strdup_printf("The %s will shoot you on sight now.", pf->label)
		                       : g_strdup_printf("The %s will leave you be now.", pf->label)));
}

/*
 * hostile_to_player:
 *
 * Whether people of @f go for @s: a hostile faction unless the player has
 * earned their tolerance, a friendly one only once they have lost it.
 */
static gboolean
hostile_to_player(
	CraftServer  *self,
	gint          f,
	CraftSession *s
){
	CraftPeople *p = self->people;
	gint rep;

	if (f < 0 || f >= (gint)p->n_factions)
		return FALSE;
	rep = craft_people_reputation(self, s, p->factions[f].name);
	return p->factions[f].hostile ? rep < p->friendly_above : rep < p->hostile_below;
}

/**
 * craft_people_save_lines: (skip)
 * @s: a player
 * @out: the player file being written
 *
 * The player's standings (0.57): `reputation: { villagers: 12, scavs: -30 }`.
 */
void
craft_people_save_lines(
	CraftSession *s,
	GString      *out
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	gboolean first = TRUE;

	if (s->reputation == NULL || g_hash_table_size(s->reputation) == 0)
		return;
	g_string_append(out, "reputation: {");
	g_hash_table_iter_init(&iter, s->reputation);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		/* faction names come from factions.yaml: plain words */
		g_string_append_printf(out, "%s %s: %d", first ? "" : ",", (const gchar *)k, GPOINTER_TO_INT(v));
		first = FALSE;
	}
	g_string_append(out, " }\n");
}

/**
 * craft_people_load: (skip)
 * @s: a player
 * @m: their player file
 */
void
craft_people_load(
	CraftSession *s,
	YamlMapping  *m
){
	YamlMapping *rep = yaml_mapping_get_mapping_member(m, "reputation");
	guint i;

	for (i = 0; rep != NULL && i < yaml_mapping_get_size(rep) && i < 64; i++)
	{
		const gchar *name = yaml_mapping_get_key(rep, i);
		YamlNode *v = yaml_mapping_get_value(rep, i);

		if (name == NULL || v == NULL || yaml_node_get_node_type(v) != YAML_NODE_SCALAR || strlen(name) > 64)
			continue;
		if (s->reputation == NULL)
			s->reputation = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
		g_hash_table_replace(s->reputation, g_strdup(name),
		                     GINT_TO_POINTER((gint)CLAMP(g_ascii_strtoll(yaml_node_get_string(v), NULL, 10), -10000, 10000)));
	}
}

/**
 * craft_people_command: (skip)
 * @self: the server
 * @from: (nullable): who asks
 * @op: they are an operator
 * @argc: the arguments after /rep
 * @argv: (array length=argc): them
 *
 * /rep: your standing with every faction in this world;
 * /rep set PLAYER FACTION N (operators).
 *
 * Returns: (transfer full): the reply
 */
gchar *
craft_people_command(
	CraftServer   *self,
	CraftSession  *from,
	gboolean       op,
	gint           argc,
	gchar        **argv
){
	CraftPeople *p = self->people;
	GString *out;
	guint i;

	if (p == NULL)
		return g_strdup("rep: there are no people in this world");
	if (argc == 4 && g_strcmp0(argv[0], "set") == 0)
	{
		CraftSession *s = session_named(self, argv[1]);
		gint f = faction_index(p, argv[2]);

		if (!op)
			return g_strdup("rep: only operators may set standings");
		if (s == NULL || f < 0 || f == MONSTERS)
			return g_strdup("rep: no such player or faction");
		rep_change(self, s, f, (gint)g_ascii_strtoll(argv[3], NULL, 10) - craft_people_reputation(self, s, argv[2]));
		return g_strdup_printf("rep: %s stands at %d with the %s", s->name, craft_people_reputation(self, s, argv[2]),
		                       p->factions[f].label);
	}
	if (from == NULL)
		return g_strdup("rep: players only (or /rep set PLAYER FACTION N)");
	out = g_string_new("Your standing:");
	for (i = 0; i < p->n_factions; i++)
	{
		gint rep;

		if (!present(self, (gint)i))
			continue;
		rep = craft_people_reputation(self, from, p->factions[i].name);
		g_string_append_printf(out, " %s %+d (%s);", p->factions[i].label, rep,
		                       hostile_to_player(self, (gint)i, from) ? "hostile" : "peaceful");
	}
	if (out->str[out->len - 1] == ':')
		g_string_append(out, " no factions in this world");
	return g_string_free(out, FALSE);
}

/* ========================================================================
 * CraftHuman
 * ======================================================================== */

typedef enum
{
	MIND_IDLE = 0,
	MIND_FIGHT,
	MIND_FLEE,
	MIND_LOOK,
	MIND_LOOT
} Mind;

struct _CraftHuman
{
	CraftMob        parent_instance;

	gchar          *kind;          /* a people kind (factions.yaml) */
	gboolean        ready;         /* its kind and loadout applied (on its first tick) */
	gint            faction;
	const gchar    *faction_name;  /* (static: the table outlives every person) */
	const gchar    *model;         /* (static) the kind's */
	gdouble         speed;
	gdouble         sight;
	gdouble         accuracy;
	gboolean        loots;
	gboolean        guards;
	gboolean        boss;
	guint16         gun;
	guint16         ammo;
	gint            loaded;        /* rounds in the gun */
	guint16         melee;
	gdouble         armour;        /* points, against every kind of hit */
	CraftInventory *pack;          /* pockets, spare rounds, what it looted, its worn armour */
	Mind            mind;
	guint           target;        /* entity or player id */
	gboolean        target_player;
	gdouble         target_pos[3];
	guint           lost_ticks;    /* ticks since it last saw its target */
	guint64         fire_ready;
	guint64         busy_until;    /* reloading or looting */
	guint64         seen_since;    /* when it got its target into its sights (0.133) */
	guint64         seen_last;     /* and the last tick it had it there */
	guint           seen_who;      /* whom */
	gdouble         seen_at[3];    /* where that one was then */
	gdouble         seen_speed;    /* and how fast they moved, blocks a second */
	guint           volley;        /* shots left before it pauses */
	guint           flee_ticks;
	gdouble         home[3];
	gboolean        has_home;
	gdouble         goal[3];       /* where it walks to (idle, look) */
	guint           goal_ticks;
	guint           last_attacker; /* who hurt it last */
	gint64          settlement;    /* the settlement it belongs to (0: none) */
	gint64          district;      /* (0.77) the district it holds or attacks (0: none) */
	CraftTownLife  *life;          /* (owned) (nullable) a resident's day (0.77, craft-residents.c) */
};

G_DEFINE_FINAL_TYPE(CraftHuman, craft_human, CRAFT_TYPE_MOB)

/* sees through: nothing solid in the way but glass, leaves, fences and the like */
static gboolean
can_see(
	CraftEntityTick *ctx,
	const gdouble   *a,
	const gdouble   *b
){
	gdouble d = sqrt((b[0] - a[0]) * (b[0] - a[0]) + (b[1] - a[1]) * (b[1] - a[1]) + (b[2] - a[2]) * (b[2] - a[2]));
	gint steps = MAX(1, (gint)ceil(d / 0.5));
	gint i;

	for (i = 1; i < steps; i++)
	{
		gdouble f = (gdouble)i / steps;
		gint c[3] = { (gint)floor(a[0] + (b[0] - a[0]) * f), (gint)floor(a[1] + (b[1] - a[1]) * f),
		              (gint)floor(a[2] + (b[2] - a[2]) * f) };
		guint16 id = lrg_voxel_world_get_voxel(ctx->region->world, c[0], c[1], c[2]);

		if (id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_collidable(ctx->server->registry, id) &&
		    lrg_voxel_block_registry_get_render_mode(ctx->server->registry, id) == LRG_VOXEL_RENDER_OPAQUE)
			return FALSE;
	}
	return TRUE;
}

/* something stands between two people's chests: a wall, a window, a fence
 * (0.97).  One sees through some of it, and neither walks nor strikes through.
 * With @walking also a sill with something over it: an open window */
static gboolean
walled_off(
	CraftEntityTick *ctx,
	const gdouble   *a,
	const gdouble   *b,
	gboolean         walking
){
	gdouble d = sqrt((b[0] - a[0]) * (b[0] - a[0]) + (b[1] - a[1]) * (b[1] - a[1]) + (b[2] - a[2]) * (b[2] - a[2]));
	gint steps = MAX(1, (gint)ceil(d / 0.3));
	gint i;

	for (i = 1; i < steps; i++)
	{
		gdouble f = (gdouble)i / steps;
		gint x = (gint)floor(a[0] + (b[0] - a[0]) * f);
		gint z = (gint)floor(a[2] + (b[2] - a[2]) * f);
		gdouble y = a[1] + (b[1] - a[1]) * f;
		gboolean solid[3];
		guint k;

		/* the legs, the chest, and over the head of one who climbs */
		for (k = 0; k < 3; k++)
		{
			guint16 id = lrg_voxel_world_get_voxel(ctx->region->world, x, (gint)floor(y + 0.2 + k), z);

			solid[k] = id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_collidable(ctx->server->registry, id);
		}
		if (solid[1] || (walking && solid[0] && solid[2]))
			return TRUE;
	}
	return craft_entity_tick_walled(ctx, a, b);
}

/* the rounds of its gun's calibre it has in its pack */
static guint
spare_rounds(
	CraftHuman *self
){
	return (self->ammo != CRAFT_ITEM_NONE) ? craft_inventory_count(self->pack, self->ammo) : 0;
}

/*
 * apply_kind:
 *
 * On its first tick: its kind's numbers, one of its models, and a
 * loadout by weight (gun loaded, spare rounds, armour and pockets).
 */
static void
apply_kind(
	CraftHuman      *self,
	CraftEntityTick *ctx
){
	CraftServer *server = ctx->server;
	CraftPeople *p = server->people;
	const PeopleKind *k = kind_named(p, self->kind);
	const PeopleLoadout *l = NULL;
	guint32 h = (guint32)craft_entity_get_id(CRAFT_ENTITY(self)) * 2654435761u ^ (guint32)g_random_int();
	guint total = 0;
	guint i;

	self->ready = TRUE;
	self->pack = craft_inventory_new(HUMAN_SLOTS, server->items);
	if (k == NULL)
	{
		craft_entity_remove(CRAFT_ENTITY(self));
		return;
	}
	self->faction = k->faction;
	self->faction_name = p->factions[k->faction].name;
	self->model = (k->n_models > 0) ? k->models[h % k->n_models] : "scav_a";
	if (self->life != NULL)
	{
		/* (0.77) one of a town looks the same each day, and like what they do */
		const CraftTownResident *r = craft_town_life_get_resident(self->life);
		const gchar *model = (k->job_models != NULL) ? g_hash_table_lookup(k->job_models, craft_town_job_to_string(r->job)) : NULL;

		if (model != NULL)
			self->model = model;
		else if (k->n_models > 0)
			self->model = k->models[(r->hash >> 7) % k->n_models];
	}
	self->speed = k->speed;
	self->sight = k->sight;
	self->accuracy = k->accuracy;
	self->loots = k->loots;
	self->guards = k->guards;
	self->boss = k->boss;
	craft_entity_set_health(CRAFT_ENTITY(self), k->health);
	for (i = 0; i < k->n_loadouts; i++)
		total += k->weight[i];
	if (total > 0)
	{
		guint roll = (h >> 3) % total;

		for (i = 0; i < k->n_loadouts && l == NULL; i++)
		{
			if (roll < k->weight[i])
				l = g_ptr_array_index(p->loadouts, k->loadout[i]);
			else
				roll -= k->weight[i];
		}
	}
	if (l != NULL)
	{
		const CraftGunSpec *gun = (server->combat != NULL && l->gun != CRAFT_ITEM_NONE) ? craft_combat_table_gun(server->combat, l->gun) : NULL;
		gint rounds = l->rounds_lo + (gint)(g_random_int() % (guint)(l->rounds_hi - l->rounds_lo + 1));

		self->gun = (gun != NULL && server->firearms) ? l->gun : CRAFT_ITEM_NONE;
		self->ammo = (self->gun != CRAFT_ITEM_NONE) ? l->ammo : CRAFT_ITEM_NONE;
		self->melee = l->melee;
		if (self->gun != CRAFT_ITEM_NONE && self->ammo != CRAFT_ITEM_NONE)
		{
			CraftItemStack st = { 0, 0, 0, 0 };

			self->loaded = MIN(rounds, (gint)gun->magazine);
			st.item = self->ammo;
			st.count = (guint16)MAX(0, rounds - self->loaded);
			if (st.count > 0)
				craft_inventory_add(self->pack, &st);
		}
		/* armour: worn, and on the body when it falls */
		for (i = 0; i < l->n_armour; i++)
		{
			const CraftArmourSpec *a = (server->combat != NULL) ? craft_combat_table_armour(server->combat, l->armour[i]) : NULL;
			CraftItemStack st = { 0, 1, 0, 0 };

			st.item = l->armour[i];
			craft_inventory_add(self->pack, &st);
			if (a != NULL)
				self->armour += (a->protect[CRAFT_DAMAGE_PIERCE] + a->protect[CRAFT_DAMAGE_BLUNT] + a->protect[CRAFT_DAMAGE_SLASH]) / 3.0;
		}
		for (i = 0; i < l->carry->len; i++)
		{
			const PeopleCarry *c = &g_array_index(l->carry, PeopleCarry, i);
			CraftItemStack st = { 0, 0, 0, 0 };

			st.item = c->item;
			st.count = (guint16)(c->lo + (gint)(g_random_int() % (guint)(c->hi - c->lo + 1)));
			if (st.count > 0)
				craft_inventory_add(self->pack, &st);
		}
	}
	if (!self->has_home)
	{
		craft_entity_get_position(CRAFT_ENTITY(self), self->home);
		self->has_home = TRUE;
	}
	/* clients learn its model and what it holds */
	craft_entity_mark_data_changed(CRAFT_ENTITY(self));
}

/* is a player someone this person fights?  By their standing with the
 * faction, and with a town's guard (0.77) by what the town remembers */
static gboolean
foe_player(
	CraftHuman   *self,
	CraftServer  *server,
	CraftSession *s
){
	return hostile_to_player(server, self->faction, s) ||
	       (self->life != NULL && self->guards && craft_town_life_standing(self->life, server, s->name) <= -40);
}

/**
 * craft_human_fights: (skip)
 * @self: a person
 * @server: the server
 * @s: a player
 *
 * Returns: whether they go for @s where they see them (0.89)
 */
gboolean
craft_human_fights(
	CraftHuman   *self,
	CraftServer  *server,
	CraftSession *s
){
	return foe_player(self, server, s);
}

/* is entity @e something this person fights? */
static gboolean
foe_entity(
	CraftHuman  *self,
	CraftServer *server,
	CraftEntity *e
){
	CraftPeople *p = server->people;

	if (e == CRAFT_ENTITY(self) || craft_entity_is_removed(e) || !CRAFT_IS_MOB(e))
		return FALSE;
	if (CRAFT_IS_HUMAN(e))
	{
		CraftHuman *o = CRAFT_HUMAN(e);

		/* (0.77) they fight over a town, not with those who live in it */
		if (o->life != NULL && !o->guards)
			return FALSE;
		return o->ready && o->faction >= 0 && self->faction >= 0 && p->hostile[self->faction][o->faction];
	}
	/* a monster */
	return craft_mob_is_hostile(CRAFT_MOB(e)) && self->faction >= 0 && p->hostile[self->faction][MONSTERS];
}

/* a town's guard with nothing to shoot */
static gboolean
unarmed_guard(
	CraftHuman *self
){
	return self->life != NULL && self->guards && self->loaded <= 0 && spare_rounds(self) == 0;
}

/* the nearest foe it can see (a player by reputation, a person, a monster) */
static gboolean
look_around(
	CraftHuman      *self,
	CraftEntityTick *ctx,
	const gdouble   *pos
){
	CraftServer *server = ctx->server;
	gdouble eye[3] = { pos[0], pos[1] + 1.6, pos[2] };
	gdouble best = self->sight * self->sight;
	gboolean found = FALSE;
	/* (0.97) with nothing to shoot, whoever is behind glass comes after
	 * anybody in the open: farther than all of them */
	gdouble behind = unarmed_guard(self) ? best : 0.0;
	guint i;

	best += behind;
	for (i = 0; i < ctx->region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);
		gdouble at[3] = { s->pos[0], s->pos[1] + 1.5, s->pos[2] };
		gdouble d = (at[0] - eye[0]) * (at[0] - eye[0]) + (at[1] - eye[1]) * (at[1] - eye[1]) + (at[2] - eye[2]) * (at[2] - eye[2]);

		/* (0.91) a stealth suit: seen at half the distance */
		if (s->hidden)
			d *= 4.0;
		if (s->dead || s->kick != NULL || s->mode != CRAFT_GAME_MODE_SURVIVAL || d >= MIN(best, self->sight * self->sight) ||
		    !foe_player(self, server, s) || craft_player_untouchable(server, s) || !can_see(ctx, eye, at))
			continue;
		if (behind > 0.0 && walled_off(ctx, pos, s->pos, TRUE) && (d += behind) >= best)
			continue;
		best = d;
		self->target = s->id;
		self->target_player = TRUE;
		memcpy(self->target_pos, s->pos, sizeof(self->target_pos));
		found = TRUE;
	}
	for (i = 0; i < ctx->region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(ctx->region->entities, i);
		gdouble at[3];
		gdouble d;

		if (!foe_entity(self, server, e))
			continue;
		craft_entity_get_position(e, at);
		at[1] += 1.2;
		d = (at[0] - eye[0]) * (at[0] - eye[0]) + (at[1] - eye[1]) * (at[1] - eye[1]) + (at[2] - eye[2]) * (at[2] - eye[2]);
		if (d >= MIN(best, self->sight * self->sight) || !can_see(ctx, eye, at))
			continue;
		if (behind > 0.0)
		{
			gdouble feet[3] = { at[0], at[1] - 1.2, at[2] };

			if (walled_off(ctx, pos, feet, TRUE) && (d += behind) >= best)
				continue;
		}
		best = d;
		self->target = craft_entity_get_id(e);
		self->target_player = FALSE;
		at[1] -= 1.2;
		memcpy(self->target_pos, at, sizeof(self->target_pos));
		found = TRUE;
	}
	return found;
}

/* where its target is now (and whether it is still there and alive) */
static gboolean
target_now(
	CraftHuman      *self,
	CraftEntityTick *ctx
){
	guint i;

	if (self->target_player)
	{
		for (i = 0; i < ctx->region->sessions->len; i++)
		{
			CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

			if (s->id == self->target && !s->dead && s->mode == CRAFT_GAME_MODE_SURVIVAL &&
			    foe_player(self, ctx->server, s) && !craft_player_untouchable(ctx->server, s))
			{
				memcpy(self->target_pos, s->pos, sizeof(self->target_pos));
				return TRUE;
			}
		}
		return FALSE;
	}
	{
		CraftEntity *e = craft_region_find_entity(ctx->region, self->target);

		if (e == NULL || craft_entity_is_removed(e))
			return FALSE;
		craft_entity_get_position(e, self->target_pos);
		return TRUE;
	}
}

/*
 * call_the_guards:
 *
 * A townsperson has seen what guards fight and runs, shouting: a guard of
 * their town comes to where it is (0.97).  They only knew what they saw
 * themselves, and the dead walked about the stalls while both stood a street
 * away.  The nearest one who is free; a second one when it is still there at
 * the next call.  Those on their way elsewhere are not called off: two calls
 * from two ends of a village would have kept them all running between.
 */
static void
call_the_guards(
	CraftHuman      *self,
	CraftEntityTick *ctx,
	const gdouble   *pos
){
	CraftHuman *next = NULL;
	gdouble best = G_MAXDOUBLE;
	guint coming = 0;
	guint i;

	craft_region_sound(ctx->server, ctx->region, "person_shout", pos[0], pos[1] + 1.6, pos[2]);
	for (i = 0; i < ctx->region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(ctx->region->entities, i);
		CraftHuman *o;
		gdouble at[3];
		gdouble d;

		if (!CRAFT_IS_HUMAN(e) || craft_entity_is_removed(e))
			continue;
		o = CRAFT_HUMAN(e);
		if (!o->guards || o->life == NULL || !craft_town_life_same_town(o->life, self->life))
			continue;
		if (craft_town_life_alarmed(o->life, ctx->region))
		{
			/* theirs already: it goes on, and where it is now */
			if (craft_town_life_alarm_near(o->life, self->target_pos))
			{
				craft_town_life_alarm(o->life, ctx->server, ctx->region, self->target_pos);
				coming++;
			}
			continue;
		}
		if (o->mind == MIND_FIGHT || o->mind == MIND_FLEE)
			continue;
		craft_entity_get_position(e, at);
		d = hypot(at[0] - self->target_pos[0], at[2] - self->target_pos[2]);
		if (d < best)
		{
			best = d;
			next = o;
		}
	}
	if (next != NULL && coming < 2)
		craft_town_life_alarm(next->life, ctx->server, ctx->region, self->target_pos);
}

/* walk toward (or, @away, from) a point; stop within @near */
static void
walk(
	CraftHuman    *self,
	const gdouble *pos,
	const gdouble *to,
	gdouble        near,
	gboolean       away,
	gdouble       *vel
){
	gdouble dx = to[0] - pos[0];
	gdouble dz = to[2] - pos[2];
	gdouble d = sqrt(dx * dx + dz * dz);

	if (d < 1e-3 || (!away && d <= near))
	{
		vel[0] = vel[2] = 0.0;
		return;
	}
	if (away)
	{
		dx = -dx;
		dz = -dz;
	}
	vel[0] = dx / d * self->speed;
	vel[2] = dz / d * self->speed;
	craft_entity_set_yaw(CRAFT_ENTITY(self), atan2(-dx, -dz) * 180.0 / G_PI);
}

static void
face(
	CraftHuman    *self,
	const gdouble *pos,
	const gdouble *to
){
	craft_entity_set_yaw(CRAFT_ENTITY(self), atan2(-(to[0] - pos[0]), -(to[2] - pos[2])) * 180.0 / G_PI);
}

/**
 * craft_people_reaction: (skip)
 * @accuracy: how well somebody shoots, 0 to 1
 *
 * How long it takes them from seeing somebody to the first shot (0.133): about
 * a second for a scav, half of one for a soldier.  They fired in the very
 * moment one came round a corner, and nobody can answer that.
 *
 * Returns: seconds
 */
gdouble
craft_people_reaction(
	gdouble accuracy
){
	return 0.35 + 1.25 * (1.0 - CLAMP(accuracy, 0.0, 1.0));
}

/**
 * craft_people_spread: (skip)
 * @accuracy: how well somebody shoots, 0 to 1
 * @seconds: how long they have had their target in sight
 * @speed: how fast that moves, blocks a second
 *
 * How far off their shots go, on top of what the gun itself scatters (0.133):
 * the first ones wide, closer after some seconds, and wider again at somebody
 * who runs.  So cover and running help, as they do against a person.
 *
 * Returns: degrees
 */
gdouble
craft_people_spread(
	gdouble accuracy,
	gdouble seconds,
	gdouble speed
){
	const gdouble skill = CLAMP(accuracy, 0.0, 1.0);
	const gdouble settled = CLAMP(seconds / 3.0, 0.0, 1.0);

	return (1.0 - skill) * 8.0 * (1.8 - 0.8 * settled) + 1.5 * (1.0 - settled) + CLAMP(speed, 0.0, 7.0) * (1.1 - 0.6 * skill);
}

/* keeps count of how long it has had its target in its sights, and how fast that
 * one moves; a target lost for two seconds, or another one, starts anew */
static void
takes_aim(
	CraftHuman *self,
	guint64     now,
	guint       tps
){
	if (self->seen_last == 0 || self->seen_who != self->target || now > self->seen_last + 2u * tps)
	{
		self->seen_since = now;
		self->seen_who = self->target;
		self->seen_speed = 0.0;
		self->volley = 0;
		self->fire_ready = MAX(self->fire_ready, now + (guint64)(craft_people_reaction(self->accuracy) * tps));
	}
	else if (now > self->seen_last)
	{
		gdouble moved = hypot(self->target_pos[0] - self->seen_at[0], self->target_pos[2] - self->seen_at[2]);

		/* (smoothed: positions come a few at a time) */
		self->seen_speed += (MIN(moved * tps / (gdouble)(now - self->seen_last), 12.0) - self->seen_speed) * 0.2;
	}
	self->seen_last = now;
	memcpy(self->seen_at, self->target_pos, sizeof(self->seen_at));
}

/* one shot (or a melee swing) at the target, if it may */
static void
attack(
	CraftHuman      *self,
	CraftEntityTick *ctx,
	const gdouble   *pos,
	gdouble          dist,
	gdouble         *vel
){
	CraftServer *server = ctx->server;
	guint64 now = ctx->region->ticks;
	const CraftGunSpec *gun = (self->gun != CRAFT_ITEM_NONE && server->combat != NULL) ? craft_combat_table_gun(server->combat, self->gun) : NULL;
	const CraftAmmoSpec *ammo = (self->ammo != CRAFT_ITEM_NONE && server->combat != NULL) ? craft_combat_table_ammo(server->combat, self->ammo) : NULL;
	gdouble eye[3] = { pos[0], pos[1] + 1.5, pos[2] };
	gdouble aim[3] = { self->target_pos[0], self->target_pos[1] + (self->target_player ? 1.3 : 1.0), self->target_pos[2] };
	gdouble scale = 0.5;

	switch (craft_entity_tick_get_difficulty(ctx))
	{
	case CRAFT_DIFFICULTY_EASY: scale = 0.33; break;
	case CRAFT_DIFFICULTY_HARD: scale = 0.75; break;
	case CRAFT_DIFFICULTY_PEACEFUL: scale = 0.0; break;
	default: break;
	}

	/* 1. a gun with rounds: keep at range, in sight, and shoot */
	if (gun != NULL && ammo != NULL && (self->loaded > 0 || spare_rounds(self) > 0))
	{
		gdouble want = MIN(self->sight * 0.6, (gun->magazine >= 8 && gun->spread > 1.5) ? 10.0 : 22.0);
		gboolean seen = can_see(ctx, eye, aim);
		const guint tps = MAX(server->tick_rate, 1u);

		if (seen)
			takes_aim(self, now, tps);
		if (!seen || dist > want)
			walk(self, pos, self->target_pos, 2.0, FALSE, vel);
		else if (dist < want * 0.4)
			walk(self, pos, self->target_pos, 0.0, TRUE, vel);
		else
		{
			/* hold, a step to the side now and then */
			guint32 h = (guint32)(now / 30) * 2654435761u ^ craft_entity_get_id(CRAFT_ENTITY(self));
			gdouble side = (h & 1) ? 1.0 : -1.0;
			gdouble dx = aim[0] - eye[0];
			gdouble dz = aim[2] - eye[2];
			gdouble n = MAX(1e-3, sqrt(dx * dx + dz * dz));

			vel[0] = (h & 2) ? -dz / n * side * self->speed * 0.4 : 0.0;
			vel[2] = (h & 2) ? dx / n * side * self->speed * 0.4 : 0.0;
			face(self, pos, aim);
		}
		if (now < self->busy_until || !seen || now < self->fire_ready || dist > self->sight)
			return;
		if (self->loaded <= 0)
		{
			/* reload from the pack */
			gint take = MIN((gint)gun->magazine, (gint)spare_rounds(self));
			take_items(self->pack, self->ammo, (guint)take);
			self->loaded = take;
			self->busy_until = now + MAX(gun->reload_ticks, 20u);
			return;
		}
		{
			gdouble dir[3] = { aim[0] - eye[0], aim[1] - eye[1], aim[2] - eye[2] };
			gdouble n = sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
			gdouble muzzle[3];

			if (n <= 1e-3 || scale <= 0.0)
				return;
			dir[0] /= n;
			dir[1] /= n;
			dir[2] /= n;
			muzzle[0] = eye[0] + dir[0] * 0.7;
			muzzle[1] = eye[1] + dir[1] * 0.7;
			muzzle[2] = eye[2] + dir[2] * 0.7;
			craft_combat_fire(ctx, craft_entity_get_id(CRAFT_ENTITY(self)), FALSE, muzzle, dir, ammo,
			                  gun->spread + craft_people_spread(self->accuracy, (gdouble)(now - self->seen_since) / tps, self->seen_speed),
			                  gun->damage_scale * scale);
			craft_combat_noise(ctx, muzzle, gun->noise);
			/* (0.97) its own shot is no news to it: guards ran to where they stood */
			(void)craft_mob_take_alert(CRAFT_MOB(self), muzzle);
			/* (0.94) and players hear it */
			craft_ears_bang(ctx->server, ctx->region, gun->item, eye, dir);
			self->loaded--;
			/* a burst for automatics, then a breath */
			self->fire_ready = now + MAX(gun->fire_ticks, 2u) + (gun->automatic ? 0u : (guint)(10.0 * (1.0 - self->accuracy)));
			/* (0.133) a few shots, and a moment to look: that is when one answers */
			if (self->volley == 0)
				self->volley = (gun->automatic ? 5u : 3u) + (guint)g_random_int_range(0, 3);
			if (--self->volley == 0)
				self->fire_ready = MAX(self->fire_ready, now + (guint64)((0.6 + 1.2 * (1.0 - self->accuracy)) * tps));
		}
		return;
	}

	/* 2. no gun (or no rounds): close in with the melee weapon */
	walk(self, pos, self->target_pos, 1.2, FALSE, vel);
	if (dist < 1.8 && now >= self->fire_ready && scale > 0.0 && !walled_off(ctx, pos, self->target_pos, FALSE))
	{
		const CraftItemDef *w = (self->melee != CRAFT_ITEM_NONE) ? craft_item_registry_get(server->items, self->melee) : NULL;
		gdouble dmg = ((w != NULL && w->damage > 0.0) ? w->damage : 2.0) * scale * 1.5;

		if (self->target_player)
			craft_entity_tick_hurt_player_typed(ctx, self->target, dmg, CRAFT_DAMAGE_BLUNT, craft_entity_get_id(CRAFT_ENTITY(self)), pos);
		else
		{
			CraftEntity *e = craft_region_find_entity(ctx->region, self->target);

			if (e != NULL)
				craft_entity_hurt(e, ctx, dmg, craft_entity_get_id(CRAFT_ENTITY(self)));
		}
		self->fire_ready = now + 18;
	}
}

/* loot the body it stands by: the best stack it has room for, one at a time */
static gboolean
loot_body(
	CraftHuman      *self,
	CraftEntityTick *ctx,
	const gdouble   *pos,
	gdouble         *vel
){
	CraftServer *server = ctx->server;
	CraftEntity *body = craft_bodies_nearest(ctx->region, pos, 16.0);
	CraftBlockEntity *cargo;
	CraftInventory *inv;
	gdouble at[3];
	gint best = -1;
	gdouble best_v = 0.0;
	guint i;

	/* (0.97) a player's is not stripped while they run back to it */
	if (body == NULL)
		return FALSE;
	craft_entity_get_position(body, at);
	if ((at[0] - pos[0]) * (at[0] - pos[0]) + (at[2] - pos[2]) * (at[2] - pos[2]) > 2.0 * 2.0)
	{
		walk(self, pos, at, 1.5, FALSE, vel);
		return TRUE;
	}
	vel[0] = vel[2] = 0.0;
	if (ctx->region->ticks < self->busy_until)
		return TRUE;
	cargo = craft_body_get_cargo(CRAFT_BODY(body));
	inv = (cargo != NULL) ? craft_block_entity_get_inventory(cargo) : NULL;
	for (i = 0; inv != NULL && i < craft_inventory_get_size(inv); i++)
	{
		const CraftItemStack *st = craft_inventory_get(inv, i);
		gdouble v;

		if (craft_item_stack_is_empty(st))
			continue;
		/* what is worth taking: guns and armour, then rounds, medicine, food */
		v = (server->combat != NULL && craft_combat_table_gun(server->combat, st->item) != NULL) ? 100.0
		    : (server->combat != NULL && craft_combat_table_armour(server->combat, st->item) != NULL) ? 80.0
		    : (server->combat != NULL && craft_combat_table_ammo(server->combat, st->item) != NULL) ? 50.0 + st->count
		    : 10.0 + st->count;
		if (v > best_v)
		{
			best_v = v;
			best = (gint)i;
		}
	}
	if (best < 0)
		return FALSE;
	{
		CraftItemStack st = *craft_inventory_get(inv, (guint)best);
		guint left = craft_inventory_add(self->pack, &st);

		if (left == st.count)
			return FALSE;   /* full */
		st.count = (guint16)left;
		craft_inventory_set(inv, (guint)best, left > 0 ? &st : NULL);
		craft_block_entity_changed(cargo);
		craft_body_picked(CRAFT_BODY(body), craft_server_get_level_time(server));
	}
	self->busy_until = ctx->region->ticks + 30;
	return TRUE;
}

/* the settlement it belongs to loses one */
static void
leave_settlement(
	CraftHuman  *self,
	CraftServer *server
){
	Settlement *st;

	if (self->settlement == 0 || server->people == NULL)
		return;
	g_mutex_lock(&server->people->lock);
	st = g_hash_table_lookup(server->people->settlements, &self->settlement);
	if (st != NULL && st->alive > 0)
		st->alive--;
	g_mutex_unlock(&server->people->lock);
	self->settlement = 0;
}

/* People do not stand inside each other (0.77): those a shoulder's width
 * apart or less are pushed on their way, each from the other.  Two on the
 * very same spot part by their numbers. */
static void
keep_apart(
	CraftEntityTick *ctx,
	CraftEntity     *entity,
	const gdouble   *pos,
	gdouble         *vel
){
	guint me = craft_entity_get_id(entity);
	guint i;

	for (i = 0; i < ctx->region->entities->len; i++)
	{
		CraftEntity *o = g_ptr_array_index(ctx->region->entities, i);
		gdouble at[3];
		gdouble dx;
		gdouble dz;
		gdouble d;

		if (o == entity || !CRAFT_IS_HUMAN(o) || craft_entity_is_removed(o))
			continue;
		craft_entity_get_position(o, at);
		dx = pos[0] - at[0];
		dz = pos[2] - at[2];
		if (fabs(dx) > SHOULDERS || fabs(dz) > SHOULDERS || fabs(pos[1] - at[1]) > 1.5)
			continue;
		d = hypot(dx, dz);
		if (d >= SHOULDERS)
			continue;
		if (d < 0.01)
		{
			gdouble a = (gdouble)(me % 16u) * (G_PI / 8.0);

			dx = cos(a);
			dz = sin(a);
			d = 1.0;
		}
		vel[0] += dx / d * PUSH;
		vel[2] += dz / d * PUSH;
	}
}

static void
craft_human_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CraftHuman *self = CRAFT_HUMAN(entity);
	gdouble pos[3];
	gdouble vel[3];
	gdouble step;
	gdouble heard[3];
	guint64 now = ctx->region->ticks;

	if (ctx->server->people == NULL)
	{
		craft_entity_remove(entity);
		return;
	}
	if (!self->ready)
	{
		apply_kind(self, ctx);
		if (craft_entity_is_removed(entity))
			return;
	}
	craft_train_horde_person(entity, ctx);
	craft_entity_get_position(entity, pos);
	craft_entity_get_velocity(entity, vel);
	/* 1. nobody near: gone (its settlement fills again when someone comes) */
	if ((craft_entity_tick_get_difficulty(ctx) == CRAFT_DIFFICULTY_PEACEFUL && self->life == NULL) ||
	    !craft_entity_tick_anyone_near(ctx, pos, self->life != NULL ? 96.0 : DESPAWN_RANGE))
	{
		leave_settlement(self, ctx->server);
		if (self->district != 0 && self->district != CRAFT_THIEF_DISTRICT)
			craft_territory_lost(ctx->server, ctx->region, self->district, self->faction_name, FALSE, NULL);
		self->district = 0;
		craft_entity_remove(entity);
		return;
	}

	/* 2. what it is doing: a foe in sight first */
	if (self->mind != MIND_FLEE && (now % LOOK_EVERY) == (craft_entity_get_id(entity) % LOOK_EVERY))
	{
		if (look_around(self, ctx, pos))
		{
			/* 0.66: a shout when it first spots a player */
			if (self->mind != MIND_FIGHT && self->target_player)
				craft_region_sound(ctx->server, ctx->region, "person_shout", pos[0], pos[1] + 1.6, pos[2]);
			self->mind = MIND_FIGHT;
			self->lost_ticks = 0;
			/* (0.97) seen through a window by a guard with nothing to shoot:
			 * round by the street and in by the door, not at the wall; and
			 * once on that way, on to the end of it, whatever is seen of a
			 * foe in a house from the garden */
			if (unarmed_guard(self) &&
			    /* (within arm's reach and nothing between: there is no way round to take) */
			    (hypot(self->target_pos[0] - pos[0], self->target_pos[2] - pos[2]) > 2.0 || walled_off(ctx, pos, self->target_pos, FALSE)) &&
			    (walled_off(ctx, pos, self->target_pos, TRUE) ||
			     (craft_town_life_alarmed(self->life, ctx->region) && craft_town_life_other_house(self->life, pos, self->target_pos))))
			{
				self->mind = MIND_IDLE;
				craft_town_life_alarm(self->life, ctx->server, ctx->region, self->target_pos);
			}
			/* (0.77) townspeople run from what guards fight */
			if (self->life != NULL && !self->guards)
			{
				self->mind = MIND_FLEE;
				self->flee_ticks = FLEE_TICKS;
				call_the_guards(self, ctx, pos);
			}
		}
		/* (0.97) a town's guard does not stand at the wall it saw them
		 * through: round by the street, and in by the door */
		else if (self->mind == MIND_FIGHT && self->life != NULL && self->lost_ticks > 6)
		{
			self->mind = MIND_IDLE;
			self->lost_ticks = 0;
			craft_town_life_alarm(self->life, ctx->server, ctx->region, self->target_pos);
		}
		else if (self->mind == MIND_FIGHT && ++self->lost_ticks > 40)
		{
			/* lost it: go to where it was last */
			memcpy(self->goal, self->target_pos, sizeof(self->goal));
			self->goal_ticks = 200;
			self->mind = MIND_LOOK;
		}
	}
	if (self->mind == MIND_FIGHT && !target_now(self, ctx))
		self->mind = MIND_IDLE;
	/* badly hurt: it runs (a boss does not) */
	if (self->mind == MIND_FIGHT && !self->boss && craft_entity_get_health(entity) < 6.0 && self->flee_ticks == 0)
	{
		self->mind = MIND_FLEE;
		self->flee_ticks = FLEE_TICKS;
	}
	/* a gunshot heard: it goes to look */
	if ((self->mind == MIND_IDLE || self->mind == MIND_LOOT) && craft_mob_take_alert(CRAFT_MOB(self), heard) &&
	    (self->life == NULL || self->guards))
	{
		/* (0.97) a town's guard goes there by the streets, not at the houses */
		if (self->life != NULL)
		{
			/* (one who was called goes where they were called to) */
			if (!craft_town_life_alarmed(self->life, ctx->region))
				craft_town_life_alarm(self->life, ctx->server, ctx->region, heard);
		}
		else
		{
			memcpy(self->goal, heard, sizeof(self->goal));
			self->goal_ticks = 240;
			self->mind = MIND_LOOK;
		}
	}

	/* 3. doing it */
	switch (self->mind)
	{
	case MIND_FIGHT:
		{
			gdouble dx = self->target_pos[0] - pos[0];
			gdouble dz = self->target_pos[2] - pos[2];

			attack(self, ctx, pos, sqrt(dx * dx + dz * dz), vel);
		}
		break;
	case MIND_FLEE:
		walk(self, pos, self->target_pos, 0.0, TRUE, vel);
		if (--self->flee_ticks == 0)
		{
			self->mind = MIND_IDLE;
			self->flee_ticks = 0;
		}
		break;
	case MIND_LOOK:
		walk(self, pos, self->goal, 1.5, FALSE, vel);
		if (self->goal_ticks == 0 || --self->goal_ticks == 0 || (vel[0] == 0.0 && vel[2] == 0.0))
			self->mind = MIND_IDLE;
		break;
	case MIND_LOOT:
	case MIND_IDLE:
	default:
		/* a body near: pick it over (scavengers); else wander or hold the post */
		if (self->loots && loot_body(self, ctx, pos, vel))
		{
			self->mind = MIND_LOOT;
			break;
		}
		self->mind = MIND_IDLE;
		/* (0.97) a town's guard gets two magazines again when all is quiet: they
		 * shot what they had, and were left with their fists for good */
		if (unarmed_guard(self) && self->ammo != CRAFT_ITEM_NONE && !craft_town_life_alarmed(self->life, ctx->region) &&
		    (now + craft_entity_get_id(entity)) % (30u * MAX(ctx->server->tick_rate, 1u)) == 0)
		{
			const CraftGunSpec *gun = (self->gun != CRAFT_ITEM_NONE && ctx->server->combat != NULL)
			                          ? craft_combat_table_gun(ctx->server->combat, self->gun) : NULL;
			CraftItemStack st = { 0, 0, 0, 0 };

			st.item = self->ammo;
			st.count = (gun != NULL) ? (guint16)CLAMP(gun->magazine * 2, 2, 60) : 0;
			if (st.count > 0)
				craft_inventory_add(self->pack, &st);
		}
		/* (0.77) a resident goes about their day */
		if (self->life != NULL)
		{
			gdouble was[3];

			memcpy(was, pos, sizeof was);
			if (craft_town_life_tick(self->life, ctx->server, ctx->region, pos, self->goal))
			{
				gdouble pace = craft_town_life_alarmed(self->life, ctx->region) ? 1.0 : 0.6;

				walk(self, pos, self->goal, 0.05, FALSE, vel);
				vel[0] *= pace;
				vel[2] *= pace;
			}
			else
				vel[0] = vel[2] = 0.0;
			if (memcmp(was, pos, sizeof was) != 0)
				craft_entity_set_position(entity, pos[0], pos[1], pos[2]);
			break;
		}
		if (self->goal_ticks == 0)
		{
			guint32 h = (guint32)g_random_int();
			gdouble reach = self->guards ? 8.0 : 24.0;
			gdouble a = (h % 628) / 100.0;
			gdouble r = (h >> 10) % 1000 / 1000.0 * reach;

			self->goal[0] = self->home[0] + cos(a) * r;
			self->goal[1] = self->home[1];
			self->goal[2] = self->home[2] + sin(a) * r;
			/* stand a while at it, or walk on */
			self->goal_ticks = 100 + h % 200;
		}
		self->goal_ticks--;
		walk(self, pos, self->goal, 1.0, FALSE, vel);
		vel[0] *= 0.5;
		vel[2] *= 0.5;
		break;
	}
	keep_apart(ctx, entity, pos, vel);
	/* (0.59) not into a hideout */
	craft_entity_tick_keep_out(ctx, pos, vel);
	craft_entity_set_velocity(entity, vel[0], vel[1], vel[2]);
	/* (0.77) about town nobody climbs a desk that is in the way: up a whole
	 * block only where the way goes up (kerbs and slabs are still a step) */
	step = (self->life != NULL && self->mind == MIND_IDLE && self->goal[1] < pos[1] + 0.2) ? 0.6 : 1.0;
	craft_entity_physics(entity, ctx, 32.0, step);
}

/* who hurt it: a player (by id), or another entity */
static CraftSession *
player_of(
	CraftEntityTick *ctx,
	guint            id
){
	guint i;

	for (i = 0; id != 0 && i < ctx->region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

		if (s->id == id)
			return s;
	}
	return NULL;
}

static void
craft_human_hurt(
	CraftEntity     *entity,
	CraftEntityTick *ctx,
	gdouble          amount,
	guint            attacker
){
	CraftHuman *self = CRAFT_HUMAN(entity);
	CraftSession *s = player_of(ctx, attacker);
	gdouble at[3];

	if (!self->ready)
		apply_kind(self, ctx);
	/* 0.66: a grunt */
	craft_entity_get_position(entity, at);
	craft_region_sound(ctx->server, ctx->region, "person_hurt", at[0], at[1] + 1.5, at[2]);
	/* its armour takes a share */
	amount *= 20.0 / (20.0 + MAX(0.0, self->armour));
	self->last_attacker = attacker;
	/* a player who hurts one of a faction loses standing with it */
	if (s != NULL && ctx->server->people != NULL)
		rep_change(ctx->server, s, self->faction, ctx->server->people->rep_hurt);
	if (s != NULL && self->life != NULL)
		craft_town_life_deed(self->life, ctx->server, s->name, CRAFT_TOWN_DEED_ASSAULT);
	/* it turns on whoever did it (a friendly faction once they are hostile) */
	if (attacker != 0 && (s == NULL || foe_player(self, ctx->server, s)) && self->mind != MIND_FLEE)
	{
		self->target = attacker;
		self->target_player = s != NULL;
		if (target_now(self, ctx))
		{
			self->mind = MIND_FIGHT;
			self->lost_ticks = 0;
		}
		if (self->life != NULL && !self->guards)
		{
			self->mind = MIND_FLEE;
			self->flee_ticks = FLEE_TICKS;
		}
	}
	CRAFT_ENTITY_CLASS(craft_human_parent_class)->hurt(entity, ctx, amount, attacker);
}

static void
craft_human_die(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CraftHuman *self = CRAFT_HUMAN(entity);
	CraftServer *server = ctx->server;
	CraftPeople *p = server->people;
	CraftSession *killer = player_of(ctx, self->last_attacker);
	g_autoptr(GArray) items = g_array_new(FALSE, TRUE, sizeof(CraftItemStack));
	gdouble pos[3];
	guint i;

	craft_entity_get_position(entity, pos);
	/* 1. its body: the gun (with the rounds in it put back as rounds), the melee weapon, the pack */
	if (self->gun != CRAFT_ITEM_NONE)
	{
		CraftItemStack st = { 0, 1, 0, 0 };

		st.item = self->gun;
		g_array_append_val(items, st);
		if (self->loaded > 0 && self->ammo != CRAFT_ITEM_NONE)
		{
			st.item = self->ammo;
			st.count = (guint16)self->loaded;
			g_array_append_val(items, st);
		}
	}
	if (self->melee != CRAFT_ITEM_NONE)
	{
		CraftItemStack st = { 0, 1, 0, 0 };

		st.item = self->melee;
		g_array_append_val(items, st);
	}
	for (i = 0; self->pack != NULL && i < craft_inventory_get_size(self->pack); i++)
		if (!craft_item_stack_is_empty(craft_inventory_get(self->pack, i)))
			g_array_append_val(items, *craft_inventory_get(self->pack, i));
	if (p != NULL && self->faction >= 0)
		craft_bodies_create_at(server, ctx->region, p->factions[self->faction].label, self->model, pos, craft_entity_get_yaw(entity), items);

	/* 2. standing: a killer loses it with the faction and its friends, gains it with its enemies */
	if (killer != NULL && p != NULL && self->faction >= 0)
	{
		guint f;

		rep_change(server, killer, self->faction, p->rep_kill);
		for (f = 0; f < p->n_factions; f++)
		{
			if ((gint)f == self->faction || !present(server, (gint)f))
				continue;
			if (p->hostile[f][self->faction])
				rep_change(server, killer, (gint)f, p->rep_kill_enemy);
			else if (!p->factions[f].hostile && !p->factions[self->faction].hostile)
				rep_change(server, killer, (gint)f, p->rep_kill_ally);
		}
	}

	/* (0.64) the killer's contracts */
	if (killer != NULL)
		craft_quests_on_kill(server, killer, entity);
	/* 3. a compound's boss: the compound is cleared until it resets */
	if (self->boss && self->settlement != 0 && p != NULL)
	{
		guint64 t = craft_server_get_level_time(server);

		g_mutex_lock(&p->lock);
		g_hash_table_replace(p->cleared, g_memdup2(&self->settlement, sizeof(gint64)), g_memdup2(&t, sizeof(t)));
		g_mutex_unlock(&p->lock);
		if (killer != NULL)
			craft_session_send(killer, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
			                   "The compound's leader is down. Its garrison will not be back for days."));
	}
	leave_settlement(self, server);
	/* (0.77) its ground, and whoever lives there and saw one of their enemies fall */
	if (self->district != 0 && self->district != CRAFT_THIEF_DISTRICT)
		craft_territory_lost(server, ctx->region, self->district, self->faction_name, TRUE, killer);
	self->district = 0;
	if (killer != NULL && self->life == NULL && p != NULL && self->faction >= 0 && p->factions[self->faction].hostile)
		craft_residents_helped(server, ctx->region, killer, pos);
	if (self->life != NULL)
		craft_town_life_died(self->life, server, killer != NULL ? killer->name : NULL);
}

/**
 * craft_human_job: (skip)
 * @entity: somebody
 *
 * Returns: (transfer none) (nullable): what they do in their town, %NULL for
 *   one who lives in none
 */
const gchar *
craft_human_job(
	CraftEntity *entity
){
	CraftHuman *self;

	g_return_val_if_fail(CRAFT_IS_HUMAN(entity), NULL);
	self = CRAFT_HUMAN(entity);
	return (self->life != NULL) ? craft_town_job_to_string(craft_town_life_get_resident(self->life)->job) : NULL;
}

static void
craft_human_describe(
	CraftEntity     *entity,
	GVariantBuilder *extra
){
	CraftHuman *self = CRAFT_HUMAN(entity);

	g_variant_builder_add(extra, "{sv}", "model", g_variant_new_string(self->model != NULL ? self->model : "scav_a"));
	if (self->life != NULL)
	{
		const CraftTownResident *r = craft_town_life_get_resident(self->life);
		g_autofree gchar *name = g_strdup_printf("%s %s", r->first, r->last);

		g_variant_builder_add(extra, "{sv}", "name", g_variant_new_string(name));
		g_variant_builder_add(extra, "{sv}", "job", g_variant_new_string(craft_town_job_to_string(r->job)));
	}
	g_variant_builder_add(extra, "{sv}", "people", g_variant_new_string(self->kind != NULL ? self->kind : ""));
	if (self->gun != CRAFT_ITEM_NONE)
		g_variant_builder_add(extra, "{sv}", "held", g_variant_new_uint16(self->gun));
	else if (self->melee != CRAFT_ITEM_NONE)
		g_variant_builder_add(extra, "{sv}", "held", g_variant_new_uint16(self->melee));
}

static void
craft_human_finalize(
	GObject *object
){
	CraftHuman *self = CRAFT_HUMAN(object);

	g_free(self->kind);
	g_clear_pointer(&self->life, craft_town_life_free);
	g_clear_object(&self->pack);
	G_OBJECT_CLASS(craft_human_parent_class)->finalize(object);
}

static void
craft_human_class_init(
	CraftHumanClass *klass
){
	CraftEntityClass *e = CRAFT_ENTITY_CLASS(klass);
	CraftMobClass *m = CRAFT_MOB_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = craft_human_finalize;
	e->kind = "human";
	e->tick = craft_human_tick;
	e->hurt = craft_human_hurt;
	e->die = craft_human_die;
	e->describe = craft_human_describe;
	/* hostile: it hears gunfire, counts against the spawn cap and despawns
	 * like a monster; who it fights is its faction's business */
	m->hostile = TRUE;
	m->speed = 3.0;
	m->sight = 32.0;
	m->max_health = 20.0;
}

static void
craft_human_init(
	CraftHuman *self
){
	self->faction = -1;
	/* half a width, so they fit through a door (0.77: it was 0.6, and they did not) */
	craft_entity_set_size(CRAFT_ENTITY(self), 0.3, 1.8);
}

/**
 * craft_human_new:
 * @kind: a kind of person (data/factions.yaml `people:`)
 *
 * Returns: (transfer full): a person; their faction, model and loadout
 *   are given on their first tick
 */
CraftEntity *
craft_human_new(
	const gchar *kind
){
	CraftHuman *self = g_object_new(CRAFT_TYPE_HUMAN, NULL);

	self->kind = g_strdup(kind);
	craft_entity_set_health(CRAFT_ENTITY(self), 20.0);
	return CRAFT_ENTITY(self);
}

/**
 * craft_human_get_people_kind:
 * @self: a person
 *
 * Returns: (transfer none): their kind
 */
const gchar *
craft_human_get_people_kind(
	CraftHuman *self
){
	g_return_val_if_fail(CRAFT_IS_HUMAN(self), NULL);
	return self->kind;
}

/**
 * craft_human_get_faction:
 * @self: a person
 *
 * Returns: (transfer none) (nullable): their faction's name, %NULL until
 *   their first tick
 */
const gchar *
craft_human_get_faction(
	CraftHuman *self
){
	g_return_val_if_fail(CRAFT_IS_HUMAN(self), NULL);
	return self->faction_name;
}

/* ========================================================================
 * settlements
 * ======================================================================== */

/* the first kind of @list whose faction this world has */
static const gchar *
first_present(
	CraftServer *self,
	gchar      **list
){
	guint i;

	for (i = 0; list != NULL && list[i] != NULL; i++)
	{
		const PeopleKind *k = kind_named(self->people, list[i]);

		if (k != NULL && present(self, k->faction))
			return k->name;
	}
	return NULL;
}

/**
 * craft_people_present_kind: (skip)
 * @self: the server
 * @kind: a kind of people
 *
 * Returns: whether this world has them
 */
gboolean
craft_people_present_kind(
	CraftServer *self,
	const gchar *kind
){
	const PeopleKind *k = (self->people != NULL) ? kind_named(self->people, kind) : NULL;

	return k != NULL && present(self, k->faction);
}

/**
 * craft_human_carry: (skip)
 * @self: a person
 * @what: something
 *
 * Returns: whether there was room for all of it in their pack: it is on
 *   their body when they die
 */
gboolean
craft_human_carry(
	CraftHuman           *self,
	const CraftItemStack *what
){
	return self->pack != NULL && craft_inventory_add(self->pack, what) == 0;
}

/* lockers and racks back to full: a compound's fixtures, restocked when it resets */
static void
restock(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             cx,
	gint             cz,
	gint             reach
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, region->block_entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftBlockEntity *be = v;
		gint x;
		gint y;
		gint z;
		CraftInventory *inv = craft_block_entity_get_inventory(be);
		const gchar *name;

		craft_block_entity_get_position(be, &x, &y, &z);
		if (inv == NULL || ABS(x - cx) > reach || ABS(z - cz) > reach)
			continue;
		name = lrg_voxel_block_registry_get_name(self->registry, lrg_voxel_world_get_voxel(region->world, x, y, z));
		/* Fix: CWE-840 - not what anybody can make of planks and sticks: a
		 * hundred pallets set down here would come back full of guns */
		if (!craft_block_entity_is_storage(name) || g_strcmp0(name, "pallet") == 0 || g_strcmp0(name, "barrel") == 0 ||
		    g_strcmp0(name, "toolbox") == 0 || !inv_empty(inv))
			continue;
		craft_nature_fill_loot(self, inv, "military", (guint32)g_random_int());
		craft_block_entity_changed(be);
	}
}

/*
 * populate:
 *
 * Puts a settlement's people in it: on its streets, a few blocks apart.
 */
static guint
populate(
	CraftServer     *self,
	CraftTickRegion *region,
	gint64           key,
	const gchar     *kind,
	const gchar     *boss,
	gint             count,
	gint             cx,
	gint             cz,
	gint             half,
	gint             pitch,
	gint             ground
){
	guint n = 0;
	gint i;

	for (i = 0; i < count + (boss != NULL ? 1 : 0); i++)
	{
		guint32 h = (guint32)g_random_int();
		gint lines = MAX(1, half / MAX(pitch, 1));
		gint line = (gint)(h % (guint)(2 * lines + 1)) - lines;
		gint along = (gint)((h >> 8) % (guint)(2 * half + 1)) - half;
		gboolean ns = (h >> 20) & 1;
		gint x = ns ? cx + line * pitch + 2 : cx + along;
		gint z = ns ? cz + along : cz + line * pitch + 2;
		gint tries;
		g_autoptr(CraftEntity) e = NULL;

		/* city2's streets (0.67) bend and are not evenly spaced: look for one,
		 * where the ground is loaded: somebody just arriving has only part of the
		 * place, and it was left with half its people */
		for (tries = 0; tries < 64; tries++)
		{
			g_autofree gchar *what = craft_world_generator_city_at(self->generator, x, z);

			if (what != NULL && g_str_has_suffix(what, " street") &&
			    lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, (ground + 1) >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT))
				break;
			x = cx + g_random_int_range(-half, half + 1);
			z = cz + g_random_int_range(-half, half + 1);
		}
		/* the boss stays in the middle */
		if (i == count && boss != NULL)
		{
			x = cx + 3;
			z = cz + 3;
		}
		if (!lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, (ground + 1) >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT))
			continue;
		e = craft_human_new(i == count ? boss : kind);
		CRAFT_HUMAN(e)->settlement = key;
		CRAFT_HUMAN(e)->home[0] = x + 0.5;
		CRAFT_HUMAN(e)->home[1] = ground + 1.0;
		CRAFT_HUMAN(e)->home[2] = z + 0.5;
		CRAFT_HUMAN(e)->has_home = TRUE;
		craft_entity_set_position(e, x + 0.5, ground + 1.0, z + 0.5);
		craft_region_spawn(self, region, e);
		n++;
	}
	return n;
}

/**
 * craft_people_region_tick: (skip)
 * @self: the server
 * @region: a region (its thread)
 *
 * Every five seconds: a village or compound a player comes within 96
 * blocks of gets its people, if it has none yet (and a cleared compound
 * only once it has reset, its lockers restocked).
 */
void
craft_people_region_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	CraftPeople *p = self->people;
	guint i;

	/* called once a second (with the region's spawning): every fifth time */
	if (p == NULL || self->generator == NULL || (region->ticks / MAX(1u, (guint)self->tick_rate)) % 5 != 0 ||
	    craft_world_generator_city_cell(self->generator) == 0)
		return;
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		gint cx;
		gint cz;
		gint half;
		gint ground;
		gint pitch;
		const gchar *cls;
		const gchar *kind = NULL;
		const gchar *boss = NULL;
		gint count = 0;
		gint64 key;
		gboolean have;
		gboolean reset = FALSE;

		if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
			continue;
		cls = craft_world_generator_settlement(self->generator, (gint)floor(s->pos[0]), (gint)floor(s->pos[2]), &cx, &cz, &half,
		                                       &ground, &pitch);
		if (cls == NULL || half <= 0 || MAX(fabs(s->pos[0] - cx), fabs(s->pos[2] - cz)) > half + 96)
			continue;
		/* (0.77) a living town has guards of its own */
		if (craft_residents_peopled(self, cls))
			continue;
		if (g_strcmp0(cls, "village") == 0)
		{
			kind = first_present(self, p->village_guards);
			count = p->village_count;
		}
		else if (g_strcmp0(cls, "compound") == 0)
		{
			kind = first_present(self, p->compound_garrison);
			boss = first_present(self, p->compound_boss);
			count = p->compound_count;
		}
		if (kind == NULL || count <= 0)
			continue;
		key = ((gint64)cx << 32) ^ (gint64)(guint32)cz;
		g_mutex_lock(&p->lock);
		have = g_hash_table_contains(p->settlements, &key);
		if (!have && boss != NULL)
		{
			guint64 *cleared = g_hash_table_lookup(p->cleared, &key);

			/* cleared: empty until it resets */
			if (cleared != NULL && craft_server_get_level_time(self) < *cleared + (guint64)(p->reset_days * 24000.0))
				have = TRUE;
			else if (cleared != NULL)
			{
				g_hash_table_remove(p->cleared, &key);
				reset = TRUE;
			}
		}
		g_mutex_unlock(&p->lock);
		if (have)
			continue;
		{
			guint n = populate(self, region, key, kind, boss, count, cx, cz, half, pitch, ground);
			Settlement *st;

			if (n == 0)
				continue;
			st = g_new0(Settlement, 1);
			st->alive = (gint)n;
			st->has_boss = boss != NULL;
			g_mutex_lock(&p->lock);
			g_hash_table_replace(p->settlements, g_memdup2(&key, sizeof key), st);
			g_mutex_unlock(&p->lock);
			if (reset)
				restock(self, region, cx, cz, half + 8);
			g_message("people: %u %s at the %s at %d %d", n, kind, cls, cx, cz);
		}
	}
	/* settlements whose people are all gone (despawned, or killed once nobody is near) fill again later */
	g_mutex_lock(&p->lock);
	{
		GHashTableIter iter;
		gpointer v;

		g_hash_table_iter_init(&iter, p->settlements);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			if (((Settlement *)v)->alive <= 0)
				g_hash_table_iter_remove(&iter);
	}
	g_mutex_unlock(&p->lock);
}

/**
 * craft_people_save: (skip)
 * @self: the server
 * @dir: the world directory
 *
 * settlements.yaml (0.57): when each cleared compound's leader fell.
 */
void
craft_people_save(
	CraftServer *self,
	const gchar *dir
){
	g_autofree gchar *path = g_build_filename(dir, "settlements.yaml", NULL);
	g_autoptr(GString) out = g_string_new("# librecraft settlements: compounds cleared, and when (level time)\ncleared:\n");
	g_autoptr(GError) error = NULL;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint n = 0;

	if (self->people != NULL)
	{
		g_mutex_lock(&self->people->lock);
		g_hash_table_iter_init(&iter, self->people->cleared);
		while (g_hash_table_iter_next(&iter, &k, &v))
		{
			gint64 key = *(gint64 *)k;

			g_string_append_printf(out, "  - { x: %d, z: %d, at: %" G_GUINT64_FORMAT " }\n", (gint)(key >> 32), (gint)(guint32)key,
			                       *(guint64 *)v);
			n++;
		}
		g_mutex_unlock(&self->people->lock);
	}
	if (n == 0)
		g_string_append(out, "  []\n");
	if (!g_file_set_contents_full(path, out->str, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0644, &error))
		g_warning("could not save %s: %s", path, error->message);
}

/**
 * craft_people_load_settlements: (skip)
 * @self: the server
 * @dir: the world directory
 */
void
craft_people_load_settlements(
	CraftServer *self,
	const gchar *dir
){
	g_autofree gchar *path = g_build_filename(dir, "settlements.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlNode *root;
	YamlSequence *seq;
	guint i;

	if (self->people == NULL || !g_file_test(path, G_FILE_TEST_EXISTS) || !yaml_parser_load_from_file(parser, path, NULL))
		return;
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
		return;
	seq = yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "cleared");
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && i < 65536; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(seq, i);
		gint64 key;
		guint64 at;

		if (m == NULL)
			continue;
		key = ((gint64)(gint)CLAMP(yaml_mapping_get_int_member(m, "x"), G_MININT32, G_MAXINT32) << 32) ^
		      (gint64)(guint32)(gint)CLAMP(yaml_mapping_get_int_member(m, "z"), G_MININT32, G_MAXINT32);
		at = (guint64)MAX(0, yaml_mapping_get_int_member(m, "at"));
		g_hash_table_replace(self->people->cleared, g_memdup2(&key, sizeof key), g_memdup2(&at, sizeof at));
	}
}

/**
 * craft_people_rep_add: (skip)
 * @self: the server
 * @s: a player
 * @faction: a faction's name
 * @delta: the change in standing
 *
 * Moves a player's standing with a faction (a contract paid, 0.64).
 */
void
craft_people_rep_add(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *faction,
	gint          delta
){
	CraftPeople *p = self->people;
	guint f;

	for (f = 0; p != NULL && faction != NULL && f < p->n_factions; f++)
		if (g_strcmp0(p->factions[f].name, faction) == 0)
		{
			rep_change(self, s, (gint)f, delta);
			return;
		}
}

/**
 * craft_human_set_district: (skip)
 * @self: a person, new
 * @district: the district they hold or attack
 * @post: (array fixed-size=3): where they are to be
 */
void
craft_human_set_district(
	CraftHuman    *self,
	gint64         district,
	const gdouble *post
){
	self->district = district;
	memcpy(self->home, post, sizeof self->home);
	self->has_home = TRUE;
}

/**
 * craft_human_belongs: (skip)
 * @self: a person
 *
 * Returns: whether they are of the place (0.96): who lives there, a garrison
 *   and its leader, who holds or attacks a district.  Else they prowl
 */
gboolean
craft_human_belongs(
	CraftHuman *self
){
	return self->life != NULL || self->settlement != 0 || self->district != 0 || self->boss;
}

/**
 * craft_human_get_district: (skip)
 * @self: a person
 *
 * Returns: the district they hold or attack, 0 for none
 */
gint64
craft_human_get_district(
	CraftHuman *self
){
	return self->district;
}

/**
 * craft_people_faction_label: (skip)
 * @self: the server
 * @faction: (nullable): a faction's name
 *
 * Returns: (transfer none): what it is called
 */
const gchar *
craft_people_faction_label(
	CraftServer *self,
	const gchar *faction
){
	gint f = (self->people != NULL && faction != NULL) ? faction_index(self->people, faction) : -1;

	return (f >= 0 && f < (gint)self->people->n_factions) ? self->people->factions[f].label : "nobody";
}

/**
 * craft_human_sees: (skip)
 * @self: a person
 * @server: the server
 * @region: their region (its thread)
 * @feet: (array fixed-size=3): where someone stands
 *
 * Returns: whether nothing solid is between them
 */
gboolean
craft_human_sees(
	CraftHuman      *self,
	CraftServer     *server,
	CraftTickRegion *region,
	const gdouble   *feet
){
	CraftEntityTick ctx;
	gdouble a[3];
	gdouble b[3];

	memset(&ctx, 0, sizeof ctx);
	ctx.server = server;
	ctx.region = region;
	craft_entity_get_position(CRAFT_ENTITY(self), a);
	memcpy(b, feet, sizeof b);
	a[1] += 1.6;
	b[1] += 1.5;
	return can_see(&ctx, a, b);
}

/**
 * craft_human_set_life: (skip)
 * @self: a person just made
 * @life: (transfer full): the resident they are
 *
 * Makes them one of a town's (0.77): idle, they go about their day.
 */
void
craft_human_set_life(
	CraftHuman    *self,
	CraftTownLife *life
){
	g_return_if_fail(CRAFT_IS_HUMAN(self) && self->life == NULL);
	self->life = life;
}

/**
 * craft_human_get_life: (skip)
 * @self: a person
 *
 * Returns: (transfer none) (nullable): the resident they are, %NULL for
 *   anyone else
 */
CraftTownLife *
craft_human_get_life(
	CraftHuman *self
){
	return self->life;
}

/**
 * craft_human_is_boss: (skip)
 * @self: a person
 *
 * Returns: whether it leads a compound
 */
gboolean
craft_human_is_boss(
	CraftHuman *self
){
	g_return_val_if_fail(CRAFT_IS_HUMAN(self), FALSE);
	return self->boss;
}
