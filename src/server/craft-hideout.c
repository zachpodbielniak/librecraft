/* craft-hideout.c - the hideout (0.59): a base nobody attacks, its expansions, outposts and stations
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * docs/gameplay/haul-or-nothing.org has the long version.  In a world mode
 * with `bases: hideout`:
 *
 *   zones      a player's base core makes their hideout: a square reaching
 *              `radius` blocks from it, growing with each expansion block in
 *              it (up to three); outpost cores make smaller ones, a few a
 *              player.  craft_hideout_owner_at() answers whose zone a column
 *              is in.
 *   safety     nobody and nothing attacks a player in a zone: people and
 *              zombies do not pick them as targets (craft-people.c,
 *              craft_entity_tick_find_player), mobs do not walk in
 *              (craft_hideout_keep_out) or spawn there, zombies do not break
 *              its blocks, and only the owner (and whom they trust) builds or
 *              breaks in it (craft_hideout_may_build, with the claims).
 *   stations   blocks that work only in a zone with its generator running:
 *              CraftHideoutStation, one class for all eight (generator,
 *              workbench, medstation, water collector, kitchen, stash, scav
 *              box, intelligence desk), each with levels upgraded by its
 *              window's button with items from the player's pockets.
 *   travel     a core's window lists its owner's other cores; seated in a
 *              vehicle beside it, they travel there with the vehicle, which
 *              pays in fuel.  Done on the global tick (regions resting).
 *
 * The zones live under hideout->lock: regions read them each tick, and
 * placing or breaking a core changes them from a region's thread.
 * hideouts.yaml keeps them; the stations keep their own state as block
 * entities.
 */

#include "craft-server-private.h"
#include "craft-railway-private.h"

#include <math.h>
#include <string.h>

#define MAX_LEVELS     (3)
#define MAX_RECIPES    (16)
#define MAX_TERMS      (6)
#define MAX_TABLES     (4)

/* ========================================================================
 * data/hideout.yaml
 * ======================================================================== */

typedef enum
{
	ST_GENERATOR = 0,
	ST_WORKBENCH,
	ST_MEDSTATION,
	ST_WATER,
	ST_KITCHEN,
	ST_STASH,
	ST_SCAV_BOX,
	ST_INTEL,
	ST_N
} StationKind;

static const gchar *const station_blocks[ST_N] = {
	"hideout_generator", "hideout_workbench", "medstation", "water_collector", "hideout_kitchen", "hideout_stash",
	"scav_box", "intel_desk"
};

typedef struct
{
	guint16  item;
	guint    count;
} Term;

typedef struct
{
	Term     terms[MAX_TERMS];
	guint    n;
} Bag;

typedef struct
{
	guint    level;
	gdouble  seconds;
	Bag      take;
	Bag      give;
} Recipe;

typedef struct
{
	gchar   *label;
	Bag      upgrades[MAX_LEVELS - 1];   /* to level 2, to level 3 */
	gdouble  numbers[MAX_LEVELS];        /* burn, heal, every, slots, seconds, range: by level */
	guint16  fuels[16];
	guint    n_fuels;
	Recipe   recipes[MAX_RECIPES];
	guint    n_recipes;
	gchar  **tables[MAX_LEVELS];
} StationSpec;

/*
 * Hideout:
 *
 * One player's zones: the core, the expansions in it, the outposts.
 */
typedef struct
{
	gchar    *owner;
	gboolean  has_core;
	gint      core[3];
	GArray   *expansions;     /* gint[3] */
	GArray   *outposts;       /* gint[3] */
	GPtrArray *trusted;       /* gchar* */
	guint64   powered_until;  /* level time the generator's fuel runs to */
} Hideout;

struct _CraftHideout
{
	gint         radius[4];
	guint        max_outposts;
	gint         outpost_radius;
	gdouble      fuel_per_block;
	StationSpec  stations[ST_N];
	GMutex       lock;
	GHashTable  *by_owner;    /* owner → Hideout (owned) */
	GPtrArray   *travels;     /* Travel (owned): queued for the global tick */
};

typedef struct
{
	gchar   *player;
	guint    vehicle;
	gint     to[3];
} Travel;

static void
travel_free(
	gpointer data
){
	Travel *t = data;

	g_free(t->player);
	g_free(t);
}

static void
hideout_free(
	gpointer data
){
	Hideout *h = data;

	g_free(h->owner);
	g_array_unref(h->expansions);
	g_array_unref(h->outposts);
	g_ptr_array_unref(h->trusted);
	g_free(h);
}

static Hideout *
hideout_new(
	const gchar *owner
){
	Hideout *h = g_new0(Hideout, 1);

	h->owner = g_strdup(owner);
	h->expansions = g_array_new(FALSE, TRUE, sizeof(gint) * 3);
	h->outposts = g_array_new(FALSE, TRUE, sizeof(gint) * 3);
	h->trusted = g_ptr_array_new_with_free_func(g_free);
	return h;
}

static void
read_bag(
	CraftItemRegistry *items,
	YamlMapping       *m,
	Bag               *out,
	const gchar       *where
){
	guint i;

	out->n = 0;
	for (i = 0; m != NULL && i < yaml_mapping_get_size(m) && out->n < MAX_TERMS; i++)
	{
		YamlNode *v = yaml_mapping_get_value(m, i);
		Term t;

		t.item = craft_item_registry_lookup(items, yaml_mapping_get_key(m, i));
		t.count = (guint)CLAMP(g_ascii_strtoll(v != NULL ? yaml_node_get_string(v) : "1", NULL, 10), 1, 4096);
		if (t.item == CRAFT_ITEM_NONE)
		{
			g_warning("hideout.yaml: %s: no item called %s", where, yaml_mapping_get_key(m, i));
			continue;
		}
		out->terms[out->n++] = t;
	}
}

static void
read_numbers(
	YamlMapping *m,
	const gchar *key,
	gdouble     *out
){
	YamlSequence *s = (m != NULL) ? yaml_mapping_get_sequence_member(m, key) : NULL;
	guint i;

	for (i = 0; s != NULL && i < MAX_LEVELS && i < yaml_sequence_get_length(s); i++)
	{
		gdouble v = g_ascii_strtod(yaml_node_get_string(yaml_sequence_get_element(s, i)), NULL);

		out[i] = isfinite(v) ? CLAMP(v, 0.0, 1e6) : 0.0;
	}
	/* a shorter list: the last level's number for the rest */
	for (; i < MAX_LEVELS; i++)
		out[i] = (i > 0) ? out[i - 1] : 0.0;
}

static void
load_data(
	CraftHideout      *self,
	CraftItemRegistry *items
){
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "hideout.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) error = NULL;
	YamlMapping *top;
	YamlMapping *h;
	YamlMapping *st;
	guint i;

	self->radius[0] = 12; self->radius[1] = 20; self->radius[2] = 28; self->radius[3] = 36;
	self->max_outposts = 3;
	self->outpost_radius = 8;
	self->fuel_per_block = 5.0;
	if (!yaml_parser_load_from_file(parser, path, &error) || yaml_parser_get_root(parser) == NULL ||
	    yaml_node_get_node_type(yaml_parser_get_root(parser)) != YAML_NODE_MAPPING)
	{
		g_warning("%s: %s (the hideout's defaults)", path, error != NULL ? error->message : "not a mapping");
		return;
	}
	top = yaml_node_get_mapping(yaml_parser_get_root(parser));
	h = yaml_mapping_get_mapping_member(top, "hideout");
	if (h != NULL)
	{
		YamlSequence *r = yaml_mapping_get_sequence_member(h, "radius");

		for (i = 0; r != NULL && i < 4 && i < yaml_sequence_get_length(r); i++)
			self->radius[i] = CLAMP((gint)yaml_sequence_get_int_element(r, i), 2, 256);
		if (yaml_mapping_has_member(h, "outposts"))
			self->max_outposts = (guint)CLAMP(yaml_mapping_get_int_member(h, "outposts"), 0, 32);
		if (yaml_mapping_has_member(h, "outpost_radius"))
			self->outpost_radius = CLAMP((gint)yaml_mapping_get_int_member(h, "outpost_radius"), 2, 128);
		if (yaml_mapping_has_member(h, "fuel_per_block"))
		{
			gdouble f = yaml_mapping_get_double_member(h, "fuel_per_block");

			self->fuel_per_block = isfinite(f) ? CLAMP(f, 0.0, 1000.0) : 5.0;
		}
	}
	st = yaml_mapping_get_mapping_member(top, "stations");
	for (i = 0; i < ST_N; i++)
	{
		StationSpec *s = &self->stations[i];
		YamlMapping *m = (st != NULL) ? yaml_mapping_get_mapping_member(st, station_blocks[i]) : NULL;
		YamlSequence *up;
		YamlSequence *seq;
		guint k;

		s->label = g_strdup((m != NULL && yaml_mapping_has_member(m, "label")) ? yaml_mapping_get_string_member(m, "label")
		                                                                         : station_blocks[i]);
		up = (m != NULL) ? yaml_mapping_get_sequence_member(m, "upgrades") : NULL;
		for (k = 0; up != NULL && k < MAX_LEVELS - 1 && k < yaml_sequence_get_length(up); k++)
			read_bag(items, yaml_sequence_get_mapping_element(up, k), &s->upgrades[k], station_blocks[i]);
		read_numbers(m, i == ST_GENERATOR ? "burn" : i == ST_MEDSTATION ? "heal" : i == ST_WATER ? "every"
		                : i == ST_STASH ? "slots" : i == ST_SCAV_BOX ? "seconds" : "range", s->numbers);
		/* a stash has what its window can show, and never less a level up */
		for (k = 0; i == ST_STASH && k < MAX_LEVELS; k++)
			s->numbers[k] = floor(CLAMP(s->numbers[k], (k > 0) ? s->numbers[k - 1] : 9.0, 128.0));
		seq = (m != NULL) ? yaml_mapping_get_sequence_member(m, "fuels") : NULL;
		for (k = 0; seq != NULL && k < yaml_sequence_get_length(seq) && s->n_fuels < G_N_ELEMENTS(s->fuels); k++)
		{
			guint16 id = craft_item_registry_lookup(items, yaml_sequence_get_string_element(seq, k));

			if (id != CRAFT_ITEM_NONE)
				s->fuels[s->n_fuels++] = id;
		}
		seq = (m != NULL) ? yaml_mapping_get_sequence_member(m, "recipes") : NULL;
		for (k = 0; seq != NULL && k < yaml_sequence_get_length(seq) && s->n_recipes < MAX_RECIPES; k++)
		{
			YamlMapping *r = yaml_sequence_get_mapping_element(seq, k);
			Recipe *rc = &s->recipes[s->n_recipes];

			if (r == NULL)
				continue;
			rc->level = (guint)CLAMP(yaml_mapping_has_member(r, "level") ? yaml_mapping_get_int_member(r, "level") : 1, 1, MAX_LEVELS);
			rc->seconds = yaml_mapping_has_member(r, "seconds") ? yaml_mapping_get_double_member(r, "seconds") : 60.0;
			if (!isfinite(rc->seconds))
				rc->seconds = 60.0;
			rc->seconds = CLAMP(rc->seconds, 1.0, 86400.0);
			read_bag(items, yaml_mapping_get_mapping_member(r, "take"), &rc->take, station_blocks[i]);
			read_bag(items, yaml_mapping_get_mapping_member(r, "give"), &rc->give, station_blocks[i]);
			if (rc->take.n > 0 && rc->give.n > 0)
				s->n_recipes++;
		}
		seq = (m != NULL) ? yaml_mapping_get_sequence_member(m, "tables") : NULL;
		for (k = 0; k < MAX_LEVELS; k++)
		{
			YamlNode *n = (seq != NULL && k < yaml_sequence_get_length(seq)) ? yaml_sequence_get_element(seq, k) : NULL;
			GPtrArray *names = g_ptr_array_new();
			guint j;

			for (j = 0; n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SEQUENCE &&
			     j < yaml_sequence_get_length(yaml_node_get_sequence(n)) && j < MAX_TABLES; j++)
				g_ptr_array_add(names, g_strdup(yaml_sequence_get_string_element(yaml_node_get_sequence(n), j)));
			g_ptr_array_add(names, NULL);
			s->tables[k] = (gchar **)g_ptr_array_free(names, FALSE);
		}
	}
}

/**
 * craft_hideout_init: (skip)
 * @self: the server
 */
void
craft_hideout_init(
	CraftServer *self
){
	CraftHideout *h = g_new0(CraftHideout, 1);

	g_mutex_init(&h->lock);
	h->by_owner = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, hideout_free);
	h->travels = g_ptr_array_new_with_free_func(travel_free);
	load_data(h, self->items);
	self->hideout = h;
}

void
craft_hideout_free(
	CraftServer *self
){
	CraftHideout *h = self->hideout;
	guint i;
	guint k;

	if (h == NULL)
		return;
	for (i = 0; i < ST_N; i++)
	{
		g_free(h->stations[i].label);
		for (k = 0; k < MAX_LEVELS; k++)
			g_strfreev(h->stations[i].tables[k]);
	}
	g_hash_table_unref(h->by_owner);
	g_ptr_array_unref(h->travels);
	g_mutex_clear(&h->lock);
	g_free(h);
	self->hideout = NULL;
}

static gboolean
enabled(
	CraftServer *self
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);

	return self->hideout != NULL && ms != NULL && ms->bases == CRAFT_BASE_RULE_HIDEOUT;
}

/* ========================================================================
 * zones
 * ======================================================================== */

/* the core's reach: by the expansions inside it */
static gint
core_radius(
	CraftHideout  *self,
	const Hideout *h
){
	return self->radius[MIN(h->expansions->len, 3u)];
}

/* whose zone (@x, @z) is in, with the lock held; its centre and reach */
static const Hideout *
zone_at(
	CraftHideout *self,
	gint          x,
	gint          z,
	gint         *centre,
	gint         *reach,
	gboolean     *outpost
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->by_owner);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const Hideout *h = v;
		guint i;

		if (h->has_core)
		{
			gint r = core_radius(self, h);

			if (ABS(x - h->core[0]) <= r && ABS(z - h->core[2]) <= r)
			{
				if (centre != NULL)
					memcpy(centre, h->core, sizeof(h->core));
				if (reach != NULL)
					*reach = r;
				if (outpost != NULL)
					*outpost = FALSE;
				return h;
			}
		}
		for (i = 0; i < h->outposts->len; i++)
		{
			const gint *o = (const gint *)(h->outposts->data + i * sizeof(gint) * 3);

			if (ABS(x - o[0]) <= self->outpost_radius && ABS(z - o[2]) <= self->outpost_radius)
			{
				if (centre != NULL)
					memcpy(centre, o, sizeof(gint) * 3);
				if (reach != NULL)
					*reach = self->outpost_radius;
				if (outpost != NULL)
					*outpost = TRUE;
				return h;
			}
		}
	}
	return NULL;
}

/**
 * craft_hideout_owner_at: (skip)
 * @self: the server
 * @x: block X
 * @z: block Z
 *
 * Returns: (transfer full) (nullable): the owner of the hideout or outpost
 *   (@x, @z) is in, %NULL for none (or a mode without hideouts)
 */
gchar *
craft_hideout_owner_at(
	CraftServer *self,
	gint         x,
	gint         z
){
	const Hideout *h;
	gchar *owner = NULL;

	if (!enabled(self))
		return NULL;
	g_mutex_lock(&self->hideout->lock);
	h = zone_at(self->hideout, x, z, NULL, NULL, NULL);
	if (h != NULL)
		owner = g_strdup(h->owner);
	g_mutex_unlock(&self->hideout->lock);
	return owner;
}

/**
 * craft_hideout_in_area: (skip)
 * @self: the server
 * @x: the middle, block X
 * @z: the middle, block Z
 * @half: how far it goes each way
 *
 * Returns: whether any of a hideout or outpost is in the square
 */
gboolean
craft_hideout_in_area(
	CraftServer *self,
	gint         x,
	gint         z,
	gint         half
){
	GHashTableIter iter;
	gpointer v;
	gboolean found = FALSE;

	if (!enabled(self))
		return FALSE;
	g_mutex_lock(&self->hideout->lock);
	g_hash_table_iter_init(&iter, self->hideout->by_owner);
	while (!found && g_hash_table_iter_next(&iter, NULL, &v))
	{
		const Hideout *h = v;
		guint i;

		found = h->has_core && MAX(ABS(x - h->core[0]), ABS(z - h->core[2])) <= half + core_radius(self->hideout, h);
		for (i = 0; i < h->outposts->len && !found; i++)
		{
			const gint *o = (const gint *)(h->outposts->data + i * sizeof(gint) * 3);

			found = MAX(ABS(x - o[0]), ABS(z - o[2])) <= half + self->hideout->outpost_radius;
		}
	}
	g_mutex_unlock(&self->hideout->lock);
	return found;
}

/**
 * craft_hideout_safe: (skip)
 * @self: the server
 * @pos: (array fixed-size=3): a position
 *
 * Returns: whether it is in a hideout or outpost (nobody attacks there)
 */
gboolean
craft_hideout_safe(
	CraftServer   *self,
	const gdouble *pos
){
	gboolean safe;

	if (!enabled(self))
		return FALSE;
	g_mutex_lock(&self->hideout->lock);
	safe = zone_at(self->hideout, (gint)floor(pos[0]), (gint)floor(pos[2]), NULL, NULL, NULL) != NULL;
	g_mutex_unlock(&self->hideout->lock);
	return safe;
}

/**
 * craft_hideout_keep_out: (skip)
 * @self: the server
 * @pos: (array fixed-size=3): a mob's position
 * @vel: (array fixed-size=3) (inout): its velocity
 * @dt: seconds of the step
 *
 * A mob outside every zone does not walk into one: the horizontal part of
 * its velocity that would carry it in is stopped.
 */
void
craft_hideout_keep_out(
	CraftServer   *self,
	const gdouble *pos,
	gdouble       *vel,
	gdouble        dt
){
	gdouble next[3] = { pos[0] + vel[0] * dt * 3.0, pos[1], pos[2] + vel[2] * dt * 3.0 };

	if (!enabled(self) || craft_hideout_safe(self, pos) || !craft_hideout_safe(self, next))
		return;
	vel[0] = 0.0;
	vel[2] = 0.0;
}

/**
 * craft_hideout_link_allows: (skip)
 * @self: the server
 * @ax: block X of what reaches over
 * @az: block Z of it
 * @bx: block X of what it reaches
 * @bz: block Z of it
 *
 * Fix: CWE-862 (missing authorization): an inserter, a computer or a signal
 * set down just outside a hideout worked what stands inside it (0.124).
 *
 * Returns: whether B lies in no hideout, or A in the same one
 */
gboolean
craft_hideout_link_allows(
	CraftServer *self,
	gint         ax,
	gint         az,
	gint         bx,
	gint         bz
){
	const Hideout *to;
	gboolean ok;

	if (!enabled(self) || (ax == bx && az == bz))
		return TRUE;
	g_mutex_lock(&self->hideout->lock);
	to = zone_at(self->hideout, bx, bz, NULL, NULL, NULL);
	ok = to == NULL || zone_at(self->hideout, ax, az, NULL, NULL, NULL) == to;
	g_mutex_unlock(&self->hideout->lock);
	return ok;
}

/**
 * craft_hideout_may_build: (skip)
 * @self: the server
 * @s: a player
 * @x: block X
 * @z: block Z
 *
 * Returns: whether @s may build or break at (@x, @z): outside every zone,
 *   in their own, trusted in it, or an operator
 */
gboolean
craft_hideout_may_build(
	CraftServer  *self,
	CraftSession *s,
	gint          x,
	gint          z
){
	gboolean ok = craft_hideout_may_use(self, s, x, z);

	/* the player is told with the lock released (craft_session_send never runs under hideout->lock) */
	if (!ok)
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "This is someone else's hideout."));
	return ok;
}

/**
 * craft_hideout_may_use: (skip)
 * @self: the server
 * @s: a player
 * @x: block X
 * @z: block Z
 *
 * Fix: CWE-862 / CWE-639 (missing authorization) — the same test as
 * craft_hideout_may_build() without the chat line: opening a chest, stash,
 * workbench or any other window in someone else's hideout is theirs (and
 * their trusted players') alone; also run each tick on a window that is open.
 *
 * Returns: whether @s may use the blocks at (@x, @z)
 */
gboolean
craft_hideout_may_use(
	CraftServer  *self,
	CraftSession *s,
	gint          x,
	gint          z
){
	const Hideout *h;
	gboolean ok = TRUE;
	guint i;

	if (!enabled(self) || s->op)
		return TRUE;
	g_mutex_lock(&self->hideout->lock);
	h = zone_at(self->hideout, x, z, NULL, NULL, NULL);
	if (h != NULL && g_strcmp0(h->owner, s->name) != 0)
	{
		ok = FALSE;
		for (i = 0; i < h->trusted->len && !ok; i++)
			ok = g_ascii_strcasecmp(g_ptr_array_index(h->trusted, i), s->name) == 0;
	}
	g_mutex_unlock(&self->hideout->lock);
	return ok;
}

/* names a block id */
static gboolean
is_block(
	CraftServer *self,
	guint16      id,
	const gchar *name
){
	return id != LRG_VOXEL_AIR && g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, id), name) == 0;
}

/*
 * others_within:
 *
 * Fix: CWE-400 / CWE-840 (zone griefing) — whether a square of @r blocks each
 * way around (@x, @z) touches a zone of anyone but @me: their core at its
 * full size (it may still grow) or any outpost.  The old test looked at the
 * four corners only, so a base core could swallow another player's outpost
 * or expansion, and an outpost could be dropped on a neighbour's land.
 * The lock is held by the caller.
 */
static gboolean
others_within(
	CraftHideout *self,
	const gchar  *me,
	gint          x,
	gint          z,
	gint          r
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->by_owner);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const Hideout *h = v;
		guint i;

		if (g_strcmp0(h->owner, me) == 0)
			continue;
		if (h->has_core && ABS(x - h->core[0]) <= r + self->radius[3] && ABS(z - h->core[2]) <= r + self->radius[3])
			return TRUE;
		for (i = 0; i < h->outposts->len; i++)
		{
			const gint *o = (const gint *)(h->outposts->data + i * sizeof(gint) * 3);

			if (ABS(x - o[0]) <= r + self->outpost_radius && ABS(z - o[2]) <= r + self->outpost_radius)
				return TRUE;
		}
	}
	return FALSE;
}

/* where (dx, dz) lies: north is -z */
static const gchar *
compass(
	gint dx,
	gint dz
){
	static const gchar *const names[] = { "north", "north-east", "east", "south-east", "south", "south-west", "west", "north-west" };
	gdouble a = atan2((gdouble)dx, (gdouble)-dz) / (G_PI / 4.0);

	return names[((gint)floor(a + 0.5) + 8) % 8];
}

/**
 * craft_hideout_home: (skip)
 * @self: the server
 * @s: a player
 * @at: (out) (array fixed-size=2): the middle of their base core, x and z
 *
 * Where somebody who carries a station is to take it (0.129): it was refused
 * out in the town with no word of where home is.
 *
 * Returns: whether they carry a station, have a hideout and are not in it
 */
gboolean
craft_hideout_home(
	CraftServer  *self,
	CraftSession *s,
	gdouble      *at
){
	gboolean any = FALSE;
	guint i;
	guint k;

	if (!enabled(self))
		return FALSE;
	for (i = 0; !any && i < craft_inventory_get_size(s->inventory); i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);

		for (k = 0; !craft_item_stack_is_empty(st) && k < ST_N; k++)
			any |= is_block(self, st->item, station_blocks[k]);
	}
	if (!any)
		return FALSE;
	g_mutex_lock(&self->hideout->lock);
	{
		const Hideout *mine = g_hash_table_lookup(self->hideout->by_owner, s->name);
		const Hideout *there = zone_at(self->hideout, (gint)floor(s->pos[0]), (gint)floor(s->pos[2]), NULL, NULL, NULL);

		any = mine != NULL && mine->has_core && there != mine;
		if (any)
		{
			at[0] = mine->core[0] + 0.5;
			at[1] = mine->core[2] + 0.5;
		}
	}
	g_mutex_unlock(&self->hideout->lock);
	return any;
}

/**
 * craft_hideout_may_place: (skip)
 * @self: the server
 * @s: a player placing a block
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @id: the block
 *
 * The hideout's own blocks have rules: one base core a player, outside
 * anyone else's zone (and not overlapping one); expansion blocks inside
 * the owner's own hideout, three at most; outpost cores up to the limit,
 * apart from every zone; stations inside the owner's zones.
 *
 * Returns: whether it may go there (and the player is told why not)
 */
gboolean
craft_hideout_may_place(
	CraftServer  *self,
	CraftSession *s,
	gint          x,
	gint          y,
	gint          z,
	guint16       id
){
	CraftHideout *hd = self->hideout;
	const gchar *why = NULL;
	g_autofree gchar *way = NULL;
	gboolean core = is_block(self, id, "base_core");
	gboolean outpost = is_block(self, id, "outpost_core");
	gboolean expansion = is_block(self, id, "hideout_expansion");
	gboolean station = FALSE;
	guint i;

	(void)y;
	for (i = 0; i < ST_N && !station; i++)
		station = is_block(self, id, station_blocks[i]);
	if (!core && !outpost && !expansion && !station)
		return TRUE;
	if (!enabled(self))
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "Hideouts are for worlds with hideout bases."));
		return FALSE;
	}
	g_mutex_lock(&hd->lock);
	{
		Hideout *mine = g_hash_table_lookup(hd->by_owner, s->name);
		gboolean is_mine;
		const Hideout *there = zone_at(hd, x, z, NULL, NULL, NULL);

		is_mine = there != NULL && g_strcmp0(there->owner, s->name) == 0;
		if (core)
		{
			gint r = hd->radius[3];

			if (mine != NULL && mine->has_core)
				why = "You have a hideout already: break its core to move it.";
			/* nobody else's zone within reach, even at full size (all of it, not only its corners) */
			else if (others_within(hd, s->name, x, z, r) || (there != NULL && !is_mine))
				why = "Too close to another hideout.";
		}
		else if (outpost)
		{
			if (mine == NULL || !mine->has_core)
				why = "Set up your hideout first.";
			else if (mine->outposts->len >= hd->max_outposts)
				why = "You have all the outposts you may.";
			else if (there != NULL)
				why = "An outpost goes outside every hideout.";
			/* Fix: CWE-400 — nor may its square reach into anyone else's zone */
			else if (others_within(hd, s->name, x, z, hd->outpost_radius))
				why = "Too close to another hideout.";
		}
		else if (expansion)
		{
			if (!is_mine || mine == NULL || !mine->has_core || ABS(x - mine->core[0]) > core_radius(hd, mine) ||
			    ABS(z - mine->core[2]) > core_radius(hd, mine))
				why = "An expansion goes inside your own hideout.";
			else if (mine->expansions->len >= 3)
				why = "Your hideout is as big as it gets.";
		}
		else if (!is_mine)
		{
			why = "A station works only inside your own hideout or outpost.";
			if (mine != NULL && mine->has_core)
				why = way = g_strdup_printf("A station works only inside your own hideout or outpost. Your hideout is %.0f blocks %s.",
				                            hypot(mine->core[0] - x, mine->core[2] - z), compass(mine->core[0] - x, mine->core[2] - z));
		}
	}
	g_mutex_unlock(&hd->lock);
	if (why != NULL)
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", why));
		return FALSE;
	}
	return TRUE;
}

/**
 * craft_hideout_block_changed: (skip)
 * @self: the server
 * @s: (nullable): the player who changed it
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @old: what was there
 * @id: what is there now
 *
 * A core, an outpost or an expansion placed or broken: the zones follow.
 */
void
craft_hideout_block_changed(
	CraftServer  *self,
	CraftSession *s,
	gint          x,
	gint          y,
	gint          z,
	guint16       old,
	guint16       id
){
	CraftHideout *hd = self->hideout;
	gint at[3] = { x, y, z };
	g_autofree gchar *told = NULL;

	if (!enabled(self))
		return;
	g_mutex_lock(&hd->lock);
	/* 1. one gone: from whoever had it */
	if (is_block(self, old, "base_core") || is_block(self, old, "outpost_core") || is_block(self, old, "hideout_expansion"))
	{
		GHashTableIter iter;
		gpointer v;

		g_hash_table_iter_init(&iter, hd->by_owner);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			Hideout *h = v;
			GArray *lists[2] = { h->expansions, h->outposts };
			guint l;
			guint i;

			if (h->has_core && h->core[0] == x && h->core[1] == y && h->core[2] == z)
				h->has_core = FALSE;
			for (l = 0; l < 2; l++)
				for (i = 0; i < lists[l]->len; i++)
				{
					const gint *p = (const gint *)(lists[l]->data + i * sizeof(gint) * 3);

					if (p[0] == x && p[1] == y && p[2] == z)
					{
						g_array_remove_index(lists[l], i);
						break;
					}
				}
		}
	}
	/* 2. one placed: the placer's */
	if (s != NULL && (is_block(self, id, "base_core") || is_block(self, id, "outpost_core") || is_block(self, id, "hideout_expansion")))
	{
		Hideout *h = g_hash_table_lookup(hd->by_owner, s->name);

		if (h == NULL)
		{
			h = hideout_new(s->name);
			g_hash_table_replace(hd->by_owner, h->owner, h);
		}
		if (is_block(self, id, "base_core"))
		{
			memcpy(h->core, at, sizeof(at));
			h->has_core = TRUE;
			told = g_strdup_printf("Your hideout: %d blocks each way. Nothing attacks you here.", core_radius(hd, h));
		}
		else if (is_block(self, id, "outpost_core"))
		{
			/* Fix: CWE-770 — never more outposts than the limit, whatever path placed the block */
			if (h->outposts->len < hd->max_outposts)
				g_array_append_vals(h->outposts, at, 1);
		}
		else if (h->expansions->len < 3)
		{
			g_array_append_vals(h->expansions, at, 1);
			told = g_strdup_printf("Your hideout grows: %d blocks each way.", core_radius(hd, h));
		}
	}
	g_mutex_unlock(&hd->lock);
	/* Fix: CWE-667 (lock held across I/O) / CWE-401 — the chat line goes out with the lock released,
	 * and the formatted string is freed (craft_packet_new_printf copies it) */
	if (told != NULL)
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", told));
}

/* ========================================================================
 * stations
 * ======================================================================== */

struct _CraftHideoutStation
{
	CraftBlockEntity  parent_instance;

	StationKind       kind;
	guint             level;       /* 1..3 */
	gdouble           progress;    /* seconds: a recipe, a scav run, a bottle */
	gint              recipe;      /* the recipe at work, -1: none */
	gboolean          away;        /* a scav box's scav is out */
	gdouble           burn_left;   /* a generator's seconds of fuel */
	gboolean          powered;     /* (shown) its hideout's generator is running */
};

G_DEFINE_FINAL_TYPE(CraftHideoutStation, craft_hideout_station, CRAFT_TYPE_BLOCK_ENTITY)

/* the zone it stands in, its owner (the lock held by the caller) */
static Hideout *
station_hideout(
	CraftServer      *server,
	CraftBlockEntity *be
){
	gint x;
	gint y;
	gint z;

	craft_block_entity_get_position(be, &x, &y, &z);
	return (Hideout *)zone_at(server->hideout, x, z, NULL, NULL, NULL);
}

static gboolean
inv_is_empty_or(
	CraftInventory *inv
){
	guint i;

	for (i = 0; inv != NULL && i < craft_inventory_get_size(inv); i++)
		if (!craft_item_stack_is_empty(craft_inventory_get(inv, i)))
			return FALSE;
	return TRUE;
}

/* how many of @item an inventory has */
static guint
have(
	CraftInventory *inv,
	guint16         item
){
	return craft_inventory_count(inv, item);
}

static void
take(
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
has_bag(
	CraftInventory *inv,
	const Bag      *b
){
	guint i;

	for (i = 0; i < b->n; i++)
		if (have(inv, b->terms[i].item) < b->terms[i].count)
			return FALSE;
	return TRUE;
}

static void
take_bag(
	CraftInventory *inv,
	const Bag      *b
){
	guint i;

	for (i = 0; i < b->n; i++)
		take(inv, b->terms[i].item, b->terms[i].count);
}

/* puts @b into @inv; FALSE (and nothing put) when it does not all fit */
static gboolean
give_bag(
	CraftItemRegistry *items,
	CraftInventory    *inv,
	const Bag         *b
){
	g_autoptr(CraftInventory) trial = craft_inventory_new(craft_inventory_get_size(inv), items);
	guint i;

	for (i = 0; i < craft_inventory_get_size(inv); i++)
		craft_inventory_set(trial, i, craft_inventory_get(inv, i));
	for (i = 0; i < b->n; i++)
	{
		CraftItemStack st = { 0, 0, 0, 0 };
		guint left = b->terms[i].count;

		st.item = b->terms[i].item;
		while (left > 0)
		{
			guint n = MIN(left, 64u);

			st.count = (guint16)n;
			if (craft_inventory_add(trial, &st) > 0)
				return FALSE;
			left -= n;
		}
	}
	for (i = 0; i < craft_inventory_get_size(inv); i++)
		craft_inventory_set(inv, i, craft_inventory_get(trial, i));
	return TRUE;
}

static void
craft_hideout_station_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftHideoutStation *self = CRAFT_HIDEOUT_STATION(entity);
	CraftServer *server = ctx->server;
	CraftHideout *hd = server->hideout;
	const StationSpec *spec;
	CraftInventory *inv = craft_block_entity_get_inventory(entity);
	gdouble dt = craft_entity_tick_get_dt(ctx);
	guint64 now = craft_server_get_level_time(server);
	Hideout *h;
	gboolean powered;
	guint lv;

	if (hd == NULL || !enabled(server) || inv == NULL)
		return;
	spec = &hd->stations[self->kind];
	lv = CLAMP(self->level, 1u, (guint)MAX_LEVELS) - 1;
	g_mutex_lock(&hd->lock);
	h = station_hideout(server, entity);
	/* 1. the generator keeps its hideout powered while it burns */
	if (self->kind == ST_GENERATOR && h != NULL)
	{
		if (self->burn_left <= 0.0)
		{
			guint i;

			for (i = 0; i < spec->n_fuels; i++)
				if (have(inv, spec->fuels[i]) > 0)
				{
					take(inv, spec->fuels[i], 1);
					self->burn_left = spec->numbers[lv];
					craft_block_entity_changed(entity);
					break;
				}
		}
		if (self->burn_left > 0.0)
		{
			self->burn_left -= dt;
			h->powered_until = now + 40;
		}
	}
	powered = h != NULL && h->powered_until >= now;
	g_mutex_unlock(&hd->lock);
	if (powered != self->powered)
	{
		self->powered = powered;
		craft_block_entity_changed(entity);
	}
	if (!powered || self->kind == ST_GENERATOR || self->kind == ST_STASH || self->kind == ST_INTEL)
		return;

	/* 2. the rest work while powered */
	switch (self->kind)
	{
	case ST_WORKBENCH:
	case ST_KITCHEN:
		{
			guint i;

			/* Fix: CWE-129 — a recipe number from a saved chunk that this station has no recipe for is dropped
			 * (it would read an empty recipe: no inputs, no wait, an endless free loop) */
			if (self->recipe >= (gint)spec->n_recipes)
				self->recipe = -1;
			if (self->recipe < 0)
			{
				for (i = 0; i < spec->n_recipes; i++)
					if (spec->recipes[i].level <= self->level && has_bag(inv, &spec->recipes[i].take))
					{
						self->recipe = (gint)i;
						self->progress = 0.0;
						break;
					}
				if (self->recipe < 0)
					return;
			}
			self->progress += dt;
			if (self->progress < spec->recipes[self->recipe].seconds)
				return;
			if (has_bag(inv, &spec->recipes[self->recipe].take))
			{
				take_bag(inv, &spec->recipes[self->recipe].take);
				if (!give_bag(server->items, inv, &spec->recipes[self->recipe].give))
				{
					/* no room: the inputs go back and it waits */
					give_bag(server->items, inv, &spec->recipes[self->recipe].take);
					self->progress = spec->recipes[self->recipe].seconds;
					return;
				}
			}
			self->recipe = -1;
			self->progress = 0.0;
			craft_block_entity_changed(entity);
		}
		break;
	case ST_WATER:
		self->progress += dt;
		if (self->progress >= spec->numbers[lv])
		{
			CraftItemStack st = { 0, 1, 0, 0 };

			st.item = craft_item_registry_lookup(server->items, "water_bottle");
			self->progress = 0.0;
			if (st.item != CRAFT_ITEM_NONE && craft_inventory_add(inv, &st) == 0)
				craft_block_entity_changed(entity);
		}
		break;
	case ST_MEDSTATION:
		{
			gint x;
			gint y;
			gint z;
			guint i;

			craft_block_entity_get_position(entity, &x, &y, &z);
			for (i = 0; i < ctx->region->sessions->len; i++)
			{
				CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

				if (s->dead || s->health >= 20.0 || fabs(s->pos[0] - x - 0.5) > 6.0 || fabs(s->pos[2] - z - 0.5) > 6.0 ||
				    fabs(s->pos[1] - y) > 4.0 || g_strcmp0(s->name, craft_block_entity_get_owner(entity)) != 0)
					continue;
				s->health = MIN(20.0, s->health + spec->numbers[lv] * dt);
				s->health_dirty = TRUE;
			}
		}
		break;
	case ST_SCAV_BOX:
		if (!self->away)
			return;
		self->progress += dt;
		if (self->progress >= spec->numbers[lv])
		{
			gchar **tables = spec->tables[lv];
			guint n = (tables != NULL) ? g_strv_length(tables) : 0;
			guint i;

			craft_inventory_clear(inv);
			for (i = 0; n > 0 && i < 3; i++)
				craft_nature_fill_loot(server, inv, tables[g_random_int_range(0, (gint)n)], (guint32)g_random_int());
			self->away = FALSE;
			self->progress = 0.0;
			craft_block_entity_changed(entity);
		}
		break;
	default:
		break;
	}
}

/* bag_words: "1 car battery, 8 copper wire" */
static gchar *
bag_words(
	CraftServer *server,
	const Bag   *b
){
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < b->n; i++)
	{
		const CraftItemDef *d = craft_item_registry_get(server->items, b->terms[i].item);
		g_autofree gchar *name = g_strdelimit(g_strdup(d != NULL ? d->name : "?"), "_", ' ');

		g_string_append_printf(out, "%s%u %s", i > 0 ? ", " : "", b->terms[i].count, name);
	}
	return g_string_free(out, FALSE);
}

/* the compounds within the intelligence desk's range: lines for its window */
static void
intel_lines(
	CraftServer  *server,
	GVariantDict *props,
	gint          x,
	gint          z,
	gdouble       range
){
	gint cell = (server->generator != NULL) ? craft_world_generator_city_cell(server->generator) : 0;
	gint r;
	gint i;
	gint j;
	guint found = 0;

	if (cell <= 0)
	{
		g_variant_dict_insert(props, "text:1|no compounds in this world", "s", "");
		return;
	}
	r = (gint)(range / cell);
	for (i = -r; i <= r && found < 8; i++)
		for (j = -r; j <= r && found < 8; j++)
		{
			gint cx;
			gint cz;
			gint half;
			gint ground;
			gint pitch;
			const gchar *kind = craft_world_generator_settlement(server->generator, x + i * cell, z + j * cell, &cx, &cz, &half,
			                                                     &ground, &pitch);
			g_autofree gchar *line = NULL;

			gdouble away = sqrt((gdouble)(cx - x) * (cx - x) + (gdouble)(cz - z) * (cz - z));

			/* (cells are looked through in a square: the range is a circle) */
			if (g_strcmp0(kind, "compound") != 0 || away > range)
				continue;
			line = g_strdup_printf("text:1|%.0f blocks %s: at %d %d", away, compass(cx - x, cz - z), cx, cz);
			g_variant_dict_insert(props, line, "s", "");
			found++;
		}
	if (found == 0)
	{
		g_autofree gchar *none = g_strdup_printf("text:1|none within %.0f blocks", range);

		g_variant_dict_insert(props, none, "s", "");
	}
}

static void
craft_hideout_station_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftHideoutStation *self = CRAFT_HIDEOUT_STATION(entity);
	CraftServer *server = craft_server_get_default();
	const StationSpec *spec = (server != NULL && server->hideout != NULL) ? &server->hideout->stations[self->kind] : NULL;
	guint lv;
	g_autofree gchar *title = NULL;
	g_autofree gchar *state = NULL;

	if (spec == NULL)
		return;
	lv = CLAMP(self->level, 1u, (guint)MAX_LEVELS) - 1;
	title = g_strdup_printf("%s (level %u)", spec->label, self->level);
	g_variant_dict_insert(props, "title", "s", title);
	/* how it is, then what it does, then the next level */
	state = g_strdup_printf("text:0|%s", self->kind == ST_GENERATOR ? (self->burn_left > 0.0 ? "it runs, and burns the fuel in it" : "it stands still: put fuel in it")
	                                   : (self->kind == ST_STASH ? "a safe place for your things"
	                                   : self->kind == ST_INTEL ? "compounds with the best loot, and a boss each"
	                                   : (self->powered ? "it has power" : "no power: fuel the hideout's generator")));
	g_variant_dict_insert(props, state, "s", "");
	switch (self->kind)
	{
	case ST_STASH:
		{
			/* what its level opens; and whatever lies beyond that from before
			 * (0.97) stays in sight, to be taken out */
			CraftInventory *inv = craft_block_entity_get_inventory(entity);
			guint open = (guint)spec->numbers[lv];
			guint i;
			g_autofree gchar *line = NULL;

			line = (self->level < MAX_LEVELS)
			       ? g_strdup_printf("text:1|%u slots; %.0f at level %u", open, spec->numbers[lv + 1], self->level + 1)
			       : g_strdup_printf("text:1|%u slots", open);
			g_variant_dict_insert(props, line, "s", "");
			for (i = open; i < craft_inventory_get_size(inv); i++)
				if (!craft_item_stack_is_empty(craft_inventory_get(inv, i)))
					open = i + 1;
			g_variant_dict_insert(props, "slots", "u", open);
		}
		break;
	case ST_WORKBENCH:
	case ST_KITCHEN:
		if (self->recipe >= 0)
			g_variant_dict_insert(props, "bar:working", "d", CLAMP(self->progress / spec->recipes[self->recipe].seconds, 0.0, 1.0));
		/* (0.97) what it makes of what: it was for the player to guess */
		{
			guint i;

			for (i = 0; i < spec->n_recipes; i++)
			{
				const Recipe *r = &spec->recipes[i];
				g_autofree gchar *gives = NULL;
				g_autofree gchar *takes = NULL;
				g_autofree gchar *line = NULL;

				if (r->level > self->level)
					continue;
				gives = bag_words(server, &r->give);
				takes = bag_words(server, &r->take);
				line = g_strdup_printf("text:2|%s: %s", gives, takes);
				g_variant_dict_insert(props, line, "s", "");
			}
		}
		break;
	case ST_GENERATOR:
		{
			g_autoptr(GString) line = g_string_new("text:1|burns ");
			guint i;

			for (i = 0; i < spec->n_fuels; i++)
			{
				const CraftItemDef *d = craft_item_registry_get(server->items, spec->fuels[i]);
				g_autofree gchar *name = g_strdelimit(g_strdup(d != NULL ? d->name : "?"), "_", ' ');

				g_string_append_printf(line, "%s%s", i == 0 ? "" : i + 1 == spec->n_fuels ? " or " : ", ", name);
			}
			g_string_append_printf(line, ": one lasts %.0f minutes", spec->numbers[lv] / 60.0);
			g_variant_dict_insert(props, line->str, "s", "");
			if (self->burn_left > 0.0)
				g_variant_dict_insert(props, "bar:left of the last one", "d", CLAMP(self->burn_left / MAX(1.0, spec->numbers[lv]), 0.0, 1.0));
		}
		break;
	case ST_MEDSTATION:
		{
			g_autofree gchar *line = g_strdup_printf("text:1|heals you within six blocks: a heart in %.0f seconds", 2.0 / MAX(0.01, spec->numbers[lv]));

			g_variant_dict_insert(props, line, "s", "");
		}
		break;
	case ST_WATER:
		{
			g_autofree gchar *line = g_strdup_printf("text:1|a bottle of water every %.0f minutes", spec->numbers[lv] / 60.0);

			g_variant_dict_insert(props, line, "s", "");
		}
		g_variant_dict_insert(props, "bar:next bottle", "d", CLAMP(self->progress / MAX(1.0, spec->numbers[lv]), 0.0, 1.0));
		break;
	case ST_SCAV_BOX:
		{
			g_autofree gchar *line = g_strdup_printf("text:1|put something in for the scav's trouble and send them out: back in %.0f minutes with loot",
			                                         spec->numbers[lv] / 60.0);

			g_variant_dict_insert(props, line, "s", "");
		}
		if (self->away)
			g_variant_dict_insert(props, "bar:the scav is out", "d", CLAMP(self->progress / MAX(1.0, spec->numbers[lv]), 0.0, 1.0));
		else
			g_variant_dict_insert(props, "button:0:send", "s", "Send a scav out");
		break;
	case ST_INTEL:
		{
			gint x;
			gint y;
			gint z;

			craft_block_entity_get_position(entity, &x, &y, &z);
			intel_lines(server, props, x, z, spec->numbers[lv]);
		}
		break;
	default:
		break;
	}
	/* the next level's price */
	if (self->level < MAX_LEVELS)
	{
		const Bag *b = &spec->upgrades[self->level - 1];
		g_autofree gchar *what = bag_words(server, b);
		g_autofree gchar *need = g_strdup_printf("text:5|level %u needs %s", self->level + 1, what);

		g_variant_dict_insert(props, need, "s", "");
		g_variant_dict_insert(props, "button:9:upgrade", "s", "Upgrade");
	}
}

/* a stash's slots open level by level */
static gboolean
craft_hideout_station_accepts(
	CraftBlockEntity *entity,
	guint             slot,
	guint16           item
){
	CraftHideoutStation *self = CRAFT_HIDEOUT_STATION(entity);
	CraftServer *server = craft_server_get_default();

	(void)item;
	return self->kind != ST_STASH || server == NULL || server->hideout == NULL ||
	       slot < (guint)server->hideout->stations[ST_STASH].numbers[CLAMP(self->level, 1u, (guint)MAX_LEVELS) - 1];
}

static void
craft_hideout_station_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftHideoutStation *self = CRAFT_HIDEOUT_STATION(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_hideout_station_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "level", "u", self->level);
	g_variant_dict_insert(state, "progress", "d", self->progress);
	g_variant_dict_insert(state, "recipe", "i", self->recipe);
	g_variant_dict_insert(state, "away", "b", self->away);
	g_variant_dict_insert(state, "burn", "d", self->burn_left);
}

static void
craft_hideout_station_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftHideoutStation *self = CRAFT_HIDEOUT_STATION(entity);
	GVariantDict d;

	CRAFT_BLOCK_ENTITY_CLASS(craft_hideout_station_parent_class)->load(entity, state);
	g_variant_dict_init(&d, state);
	g_variant_dict_lookup(&d, "level", "u", &self->level);
	g_variant_dict_lookup(&d, "progress", "d", &self->progress);
	g_variant_dict_lookup(&d, "recipe", "i", &self->recipe);
	g_variant_dict_lookup(&d, "away", "b", &self->away);
	g_variant_dict_lookup(&d, "burn", "d", &self->burn_left);
	g_variant_dict_clear(&d);
	/* Fix: CWE-1284 — values from a saved (or hand-edited) chunk kept in range */
	self->level = CLAMP(self->level, 1u, (guint)MAX_LEVELS);
	if (!isfinite(self->progress) || self->progress < 0.0)
		self->progress = 0.0;
	if (!isfinite(self->burn_left) || self->burn_left < 0.0)
		self->burn_left = 0.0;
	if (self->recipe < -1 || self->recipe >= MAX_RECIPES)
		self->recipe = -1;
}

static void
craft_hideout_station_class_init(
	CraftHideoutStationClass *klass
){
	CraftBlockEntityClass *b = CRAFT_BLOCK_ENTITY_CLASS(klass);

	b->kind = "hideout_station";
	b->tick = craft_hideout_station_tick;
	b->describe = craft_hideout_station_describe;
	b->accepts = craft_hideout_station_accepts;
	b->save = craft_hideout_station_save;
	b->load = craft_hideout_station_load;
}

static void
craft_hideout_station_init(
	CraftHideoutStation *self
){
	self->level = 1;
	self->recipe = -1;
}

/**
 * craft_hideout_station_new: (skip)
 * @block: a block's name
 * @items: the item registry
 *
 * Returns: (transfer full) (nullable): the station for the block, %NULL
 *   when it is not one
 */
CraftBlockEntity *
craft_hideout_station_new(
	const gchar       *block,
	CraftItemRegistry *items
){
	CraftHideoutStation *self;
	CraftServer *server = craft_server_get_default();
	guint slots = 9;
	guint i;

	for (i = 0; i < ST_N; i++)
		if (g_strcmp0(block, station_blocks[i]) == 0)
			break;
	if (i == ST_N)
		return NULL;
	self = g_object_new(CRAFT_TYPE_HIDEOUT_STATION, NULL);
	self->kind = (StationKind)i;
	if (self->kind == ST_STASH && server != NULL && server->hideout != NULL)
		slots = (guint)CLAMP(server->hideout->stations[ST_STASH].numbers[MAX_LEVELS - 1], 9.0, 128.0);
	craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(self), craft_inventory_new(slots, items));
	return CRAFT_BLOCK_ENTITY(self);
}

/**
 * craft_hideout_action: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player who pressed a button
 * @be: the open block entity
 * @id: the button
 *
 * A station's Upgrade (the price from the player's pockets), a scav box's
 * Send, a core's Travel.
 *
 * Returns: whether it was a hideout button
 */
gboolean
craft_hideout_action(
	CraftServer      *self,
	CraftTickRegion  *region,
	CraftSession     *s,
	CraftBlockEntity *be,
	const gchar      *id
){
	CraftHideoutStation *st;
	const StationSpec *spec;

	(void)region;
	if (!CRAFT_IS_HIDEOUT_STATION(be) || self->hideout == NULL)
		return FALSE;
	st = CRAFT_HIDEOUT_STATION(be);
	spec = &self->hideout->stations[st->kind];
	if (g_strcmp0(craft_block_entity_get_owner(be), s->name) != 0 && !s->op)
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "That is someone else's station."));
		return TRUE;
	}
	if (g_strcmp0(id, "upgrade") == 0 && st->level < MAX_LEVELS)
	{
		const Bag *b = &spec->upgrades[st->level - 1];
		g_autofree gchar *told = NULL;

		/* Fix: CWE-840 — a level with no price in hideout.yaml (or whose items are all unknown) is not for free */
		if (b->n == 0)
		{
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "This cannot be upgraded."));
			return TRUE;
		}
		if (!has_bag(s->inventory, b))
		{
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "You do not have what the upgrade needs."));
			return TRUE;
		}
		take_bag(s->inventory, b);
		s->inv_dirty = TRUE;
		st->level++;
		told = g_strdup_printf("%s: level %u.", spec->label, st->level);   /* Fix: CWE-401 — was leaked */
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", told));
		craft_block_entity_changed(be);
		return TRUE;
	}
	if (g_strcmp0(id, "send") == 0 && st->kind == ST_SCAV_BOX && !st->away)
	{
		if (inv_is_empty_or(craft_block_entity_get_inventory(be)))
		{
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "Put something in for the scav to trade."));
			return TRUE;
		}
		craft_inventory_clear(craft_block_entity_get_inventory(be));
		st->away = TRUE;
		st->progress = 0.0;
		craft_block_entity_changed(be);
		return TRUE;
	}
	return TRUE;
}

/* ========================================================================
 * travel
 * ======================================================================== */

/**
 * craft_hideout_travel_lines: (skip)
 * @self: the server
 * @s: a player at one of their cores
 * @x: the core's X
 * @z: the core's Z
 *
 * Returns: (transfer full): what /hideout travel says: their other cores
 */
gchar *
craft_hideout_travel_lines(
	CraftServer  *self,
	CraftSession *s,
	gint          x,
	gint          z
){
	GString *out = g_string_new("");
	const Hideout *h;
	guint i;

	g_mutex_lock(&self->hideout->lock);
	h = g_hash_table_lookup(self->hideout->by_owner, s->name);
	if (h != NULL && h->has_core && (h->core[0] != x || h->core[2] != z))
		g_string_append_printf(out, " hideout (%d %d)", h->core[0], h->core[2]);
	for (i = 0; h != NULL && i < h->outposts->len; i++)
	{
		const gint *o = (const gint *)(h->outposts->data + i * sizeof(gint) * 3);

		if (o[0] != x || o[2] != z)
			g_string_append_printf(out, " outpost%u (%d %d)", i + 1, o[0], o[2]);
	}
	g_mutex_unlock(&self->hideout->lock);
	return g_string_free(out, FALSE);
}

/**
 * craft_hideout_command: (skip)
 * @self: the server
 * @from: (nullable): who asks
 * @argc: the arguments after /hideout
 * @argv: (array length=argc): them
 *
 * /hideout: where your hideout and outposts are, and how big;
 * /hideout trust|untrust NAME; /hideout travel hideout|outpostN (seated in a
 * vehicle within 8 blocks of one of your cores).  The global tick.
 *
 * Returns: (transfer full): the reply
 */
gchar *
craft_hideout_command(
	CraftServer   *self,
	CraftSession  *from,
	gint           argc,
	gchar        **argv
){
	CraftHideout *hd = self->hideout;
	Hideout *h;
	gchar *reply = NULL;

	if (!enabled(self) || from == NULL)
		return g_strdup("hideout: this world has no hideouts");
	g_mutex_lock(&hd->lock);
	h = g_hash_table_lookup(hd->by_owner, from->name);
	if (argc == 0)
	{
		if (h == NULL || !h->has_core)
			reply = g_strdup("hideout: you have none: place a base core");
		else
			reply = g_strdup_printf("hideout: at %d %d %d, %d blocks each way (%u expansions), %u of %u outposts, %s",
			                        h->core[0], h->core[1], h->core[2], core_radius(hd, h), h->expansions->len, h->outposts->len,
			                        hd->max_outposts, h->powered_until >= craft_server_get_level_time(self) ? "powered" : "no power");
	}
	else if (argc == 2 && (g_strcmp0(argv[0], "trust") == 0 || g_strcmp0(argv[0], "untrust") == 0) && h != NULL)
	{
		guint i;

		gboolean trusting = g_strcmp0(argv[0], "trust") == 0;

		for (i = 0; i < h->trusted->len; i++)
			if (g_ascii_strcasecmp(g_ptr_array_index(h->trusted, i), argv[1]) == 0)
				g_ptr_array_remove_index(h->trusted, i--);
		/* Fix: CWE-1284 — only a valid player name is trusted (never an empty or odd string), and the
		 * reply says so when the list is full instead of claiming it worked */
		if (trusting && (!craft_claim_name_is_valid(argv[1]) || h->trusted->len >= 32))
			reply = g_strdup("hideout: that is not a player name, or you trust as many as you may");
		else
		{
			if (trusting)
				g_ptr_array_add(h->trusted, g_strdup(argv[1]));
			reply = g_strdup_printf("hideout: %s %s", argv[1], trusting ? "may build here" : "may not build here");
		}
	}
	else if (argc == 2 && g_strcmp0(argv[0], "travel") == 0 && h != NULL)
	{
		gint to[3];
		gboolean found = FALSE;
		gint here[3];
		gint reach = 0;
		const Hideout *at = zone_at(hd, (gint)floor(from->pos[0]), (gint)floor(from->pos[2]), here, &reach, NULL);

		if (g_strcmp0(argv[1], "hideout") == 0 && h->has_core)
		{
			memcpy(to, h->core, sizeof(to));
			found = TRUE;
		}
		else if (g_str_has_prefix(argv[1], "outpost"))
		{
			guint64 n = g_ascii_strtoull(argv[1] + 7, NULL, 10);

			if (n >= 1 && n <= h->outposts->len)
			{
				memcpy(to, h->outposts->data + (n - 1) * sizeof(gint) * 3, sizeof(to));
				found = TRUE;
			}
		}
		if (!found)
			reply = g_strdup("hideout: travel hideout | outpost1..");
		else if (at != h || fabs(from->pos[0] - here[0]) > 8.0 || fabs(from->pos[2] - here[2]) > 8.0)
			reply = g_strdup("hideout: travel from beside one of your cores");
		else if (from->vehicle == 0 || from->seat != 0)
			reply = g_strdup("hideout: you travel by vehicle: drive one up to the core");
		else
		{
			Travel *t = g_new0(Travel, 1);

			t->player = g_strdup(from->name);
			t->vehicle = from->vehicle;
			memcpy(t->to, to, sizeof(to));
			g_ptr_array_add(hd->travels, t);
			reply = g_strdup_printf("hideout: on your way to %d %d", to[0], to[2]);
		}
	}
	else
		reply = g_strdup("hideout: /hideout, /hideout trust|untrust NAME, /hideout travel hideout|outpostN");
	g_mutex_unlock(&hd->lock);
	return reply;
}

/**
 * craft_hideout_global_tick: (skip)
 * @self: the server
 *
 * Travels queued by /hideout travel: the vehicle (its fuel paying for the
 * distance) and its driver, moved beside the core; the regions follow (the
 * global tick, regions resting).
 */
void
craft_hideout_global_tick(
	CraftServer *self
){
	CraftHideout *hd = self->hideout;
	g_autoptr(GPtrArray) todo = NULL;
	guint i;

	if (hd == NULL)
		return;
	g_mutex_lock(&hd->lock);
	if (hd->travels->len == 0)
	{
		g_mutex_unlock(&hd->lock);
		return;
	}
	todo = g_steal_pointer(&hd->travels);
	hd->travels = g_ptr_array_new_with_free_func(travel_free);
	g_mutex_unlock(&hd->lock);
	for (i = 0; i < todo->len; i++)
	{
		Travel *t = g_ptr_array_index(todo, i);
		CraftSession *s = NULL;
		CraftEntity *v = NULL;
		GHashTableIter iter;
		gpointer value;

		g_hash_table_iter_init(&iter, self->sessions);
		while (g_hash_table_iter_next(&iter, NULL, &value))
			if (g_strcmp0(((CraftSession *)value)->name, t->player) == 0)
				s = value;
		/* Fix: CWE-367 (TOCTOU between queueing and doing) — still the driver, and the core still theirs */
		if (s == NULL || s->vehicle != t->vehicle || s->seat != 0 || s->region == NULL || s->dead)
			continue;
		{
			gchar *owner = craft_hideout_owner_at(self, t->to[0], t->to[2]);
			gboolean mine = g_strcmp0(owner, t->player) == 0;

			g_free(owner);
			if (!mine)
				continue;
		}
		v = craft_region_find_entity(s->region, t->vehicle);
		if (v == NULL || !CRAFT_IS_VEHICLE(v))
			continue;
		{
			CraftVehicleState st;
			g_autofree gchar *told = NULL;
			gdouble d = sqrt((s->pos[0] - t->to[0]) * (s->pos[0] - t->to[0]) + (s->pos[2] - t->to[2]) * (s->pos[2] - t->to[2]));
			gdouble cost = d * hd->fuel_per_block;
			gint y = craft_world_generator_surface_height(self->generator, t->to[0] + 3, t->to[2]) + 1;

			craft_vehicle_get_state(CRAFT_VEHICLE(v), &st);
			if (st.fuel < cost)
			{
				/* Fix: CWE-401 — the formatted line was leaked */
				told = g_strdup_printf("Not enough fuel for %.0f blocks.", d);
				craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", told));
				continue;
			}
			st.fuel -= cost;
			st.pos[0] = t->to[0] + 3.5;
			st.pos[1] = y;
			st.pos[2] = t->to[2] + 0.5;
			st.speed = 0.0;
			st.vy = 0.0;
			craft_vehicle_set_state(CRAFT_VEHICLE(v), &st);
			craft_entity_set_position(v, st.pos[0], st.pos[1], st.pos[2]);
			/* the driver comes with it, on foot beside it */
			craft_vehicles_dismount(self, s->region, s);
			craft_server_teleport(s, t->to[0] + 1.5, y, t->to[2] + 1.5);
			told = g_strdup_printf("You drive %.0f blocks.", d);
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", told));
		}
	}
}

/* ========================================================================
 * saving
 * ======================================================================== */

static void
point(
	GString     *out,
	const gchar *indent,
	const gint  *p
){
	g_string_append_printf(out, "%s- [%d, %d, %d]\n", indent, p[0], p[1], p[2]);
}

/**
 * craft_hideout_save: (skip)
 * @self: the server
 * @dir: the world directory
 *
 * hideouts.yaml (0.59): every player's core, expansions, outposts and
 * trusted players.
 */
void
craft_hideout_save(
	CraftServer *self,
	const gchar *dir
){
	g_autofree gchar *path = g_build_filename(dir, "hideouts.yaml", NULL);
	g_autoptr(GString) out = g_string_new("# librecraft hideouts: each player's base core, expansions, outposts\nhideouts:\n");
	g_autoptr(GError) error = NULL;
	GHashTableIter iter;
	gpointer v;
	guint n = 0;

	if (self->hideout == NULL)
		return;
	g_mutex_lock(&self->hideout->lock);
	g_hash_table_iter_init(&iter, self->hideout->by_owner);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const Hideout *h = v;
		guint i;

		g_string_append(out, "  - owner: ");
		craft_railway_quoted(out, h->owner);
		g_string_append(out, "\n");
		if (h->has_core)
			g_string_append_printf(out, "    core: [%d, %d, %d]\n", h->core[0], h->core[1], h->core[2]);
		g_string_append(out, "    expansions:\n");
		for (i = 0; i < h->expansions->len; i++)
			point(out, "      ", (const gint *)(h->expansions->data + i * sizeof(gint) * 3));
		g_string_append(out, "    outposts:\n");
		for (i = 0; i < h->outposts->len; i++)
			point(out, "      ", (const gint *)(h->outposts->data + i * sizeof(gint) * 3));
		g_string_append(out, "    trusted: [");
		for (i = 0; i < h->trusted->len; i++)
		{
			if (i > 0)
				g_string_append(out, ", ");
			craft_railway_quoted(out, g_ptr_array_index(h->trusted, i));
		}
		g_string_append(out, "]\n");
		n++;
	}
	g_mutex_unlock(&self->hideout->lock);
	if (n == 0)
		g_string_append(out, "  []\n");
	if (!g_file_set_contents_full(path, out->str, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0644, &error))
		g_warning("could not save %s: %s", path, error->message);
}

static gboolean
read_point(
	YamlNode *n,
	gint     *out
){
	YamlSequence *s;
	guint i;

	if (n == NULL || yaml_node_get_node_type(n) != YAML_NODE_SEQUENCE)
		return FALSE;
	s = yaml_node_get_sequence(n);
	if (yaml_sequence_get_length(s) != 3)
		return FALSE;
	for (i = 0; i < 3; i++)
		out[i] = (gint)CLAMP(yaml_sequence_get_int_element(s, i), -1048576, 1048576);
	return TRUE;
}

/**
 * craft_hideout_load: (skip)
 * @self: the server
 * @dir: the world directory
 */
void
craft_hideout_load(
	CraftServer *self,
	const gchar *dir
){
	g_autofree gchar *path = g_build_filename(dir, "hideouts.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlNode *root;
	YamlSequence *seq;
	guint i;

	if (self->hideout == NULL || !g_file_test(path, G_FILE_TEST_EXISTS) || !yaml_parser_load_from_file(parser, path, NULL))
		return;
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
		return;
	seq = yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "hideouts");
	g_mutex_lock(&self->hideout->lock);
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && i < 4096; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(seq, i);
		const gchar *owner = (m != NULL && yaml_mapping_has_member(m, "owner")) ? yaml_mapping_get_string_member(m, "owner") : NULL;
		Hideout *h;
		YamlSequence *list;
		guint k;
		gint p[3];

		if (owner == NULL || !craft_claim_name_is_valid(owner) || g_hash_table_contains(self->hideout->by_owner, owner))
			continue;
		h = hideout_new(owner);
		h->has_core = read_point(yaml_mapping_get_member(m, "core"), h->core);
		list = yaml_mapping_get_sequence_member(m, "expansions");
		for (k = 0; list != NULL && k < yaml_sequence_get_length(list) && h->expansions->len < 3; k++)
			if (read_point(yaml_sequence_get_element(list, k), p))
				g_array_append_vals(h->expansions, p, 1);
		list = yaml_mapping_get_sequence_member(m, "outposts");
		for (k = 0; list != NULL && k < yaml_sequence_get_length(list) && h->outposts->len < self->hideout->max_outposts; k++)
			if (read_point(yaml_sequence_get_element(list, k), p))
				g_array_append_vals(h->outposts, p, 1);
		list = yaml_mapping_get_sequence_member(m, "trusted");
		for (k = 0; list != NULL && k < yaml_sequence_get_length(list) && k < 32; k++)
		{
			const gchar *name = yaml_sequence_get_string_element(list, k);

			/* Fix: CWE-476 / CWE-863 — a hand-edited entry that is not a string must not become a NULL name
			 * (g_ascii_strcasecmp(NULL, ..) returns 0: "equal": it would trust everybody); only valid names */
			if (name != NULL && craft_claim_name_is_valid(name))
				g_ptr_array_add(h->trusted, g_strdup(name));
		}
		g_hash_table_replace(self->hideout->by_owner, h->owner, h);
	}
	g_mutex_unlock(&self->hideout->lock);
}
