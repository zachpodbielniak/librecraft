/* craft-guide-server.c - the guided first hours (0.71): each player's way
 * through the world mode's guide
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The guide (data/guides/, docs/gameplay/guide.org) is read when the
 * world starts and never changes. What a player has done is told by
 * craft_guide_event() from the code that does it (making, placing, using,
 * killing ...); once a second craft_guide_session_tick() looks at the
 * step they are at for what no event says: what they carry and wear,
 * where they are, what is researched, a night lived through. Events count
 * for every step, not only the one shown, so a player who runs ahead is
 * not asked to do things twice.
 *
 * Everything here touches one session, on the thread that ticks its
 * region (commands run while the regions rest). A new player is shown the
 * guide; who has played before (a player file without `guide:`) is not,
 * until /guide on. The player's file keeps it (world format 36).
 */

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define RUN_NEAR (32.0)        /* blocks: a machine a `run` step is about has to work this near (0.100) */
#define DONE       (G_MAXUINT)
#define MAX_KEPT   (256)      /* steps a player's file may name */
#define HAMLET      (28)      /* blocks from an old village's middle that are still in it */
#define HAMLET_FAR  (2000.0)  /* how far one is looked for */
#define MEET_LOOKS  (2)       /* and between two for somebody to meet */
#define NEAR_STEP   (12)      /* blocks between two places asked what stands there */
#define NEAR_RINGS  (34)      /* and so many rings of them: some four hundred blocks */
#define NEAR_WIDER  (3)       /* and so many times as far, once all that is nearer was looked through (0.134) */
#define POOL_STEP   (32)      /* the same for a lava pool: squares of so many blocks, */
#define POOL_RINGS  (63)      /* out to two thousand blocks, */
#define SEEP_HIGH   (64)      /* blocks over the sea a seep may be: nobody is sent up a peak for one */
#define SEEP_WORKED (90)      /* ... and at a seep: one block, unless somebody had it already */
#define POOL_WORKED (300)     /* looks at one before it leads on: eight obsidian take a while to dig */
#define POOL_LOOK   (128)     /* and so many squares a look (some 10 ms): most are found within half a minute, the farthest in two or three */
#define NEAR_THERE  (30.0)    /* blocks from where the marker stands that count as being there */
#define NEAR_SEARCHED (75)    /* looks spent there after which it leads on */
#define NEAR_AGAIN  (90)      /* looks before a nearer one is looked for */
#define PLACE_LOOKS (10)      /* looks (seconds) between two searches for a settlement */
#define MAX_PLACES (32)       /* machines of their own a player's file may name (0.115) */
#define PLACE_FAR  (G_GINT64_CONSTANT(100000000)) /* and no farther out than this */
#define OWN_LOOKS  (5)        /* looks between two for one nobody has noted */
#define DUSK       (13000)
#define EVENING   (3000)     /* ticks before it from which a night to live through is what comes next */
#define DAY_TICKS  (24000)

/* ── the guide ───────────────────────────────────────────────────────── */

/**
 * craft_guide_start: (skip)
 * @self: the server, its world mode known
 *
 * Reads the mode's guide. A bad or missing one is a warning: the world
 * runs without.
 */
void
craft_guide_start(
	CraftServer *self
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	g_autoptr(GPtrArray) dirs = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GHashTable) tags = NULL;
	g_autoptr(GError) error = NULL;
	GPtrArray *mods = craft_server_get_mods(self);
	guint i;
	guint k;

	craft_guide_stop(self);
	if (ms == NULL || ms->guide == NULL || g_strcmp0(ms->guide, "none") == 0 ||
	    !craft_config_get_boolean(self->config, "server.guide.enabled"))
		return;
	g_ptr_array_add(dirs, g_build_filename(craft_get_data_dir(), "guides", NULL));
	for (i = 0; mods != NULL && i < mods->len; i++)
		g_ptr_array_add(dirs, g_build_filename(craft_mod_get_directory(g_ptr_array_index(mods, i)), "guides", NULL));
	g_ptr_array_add(dirs, NULL);
	tags = craft_item_tags_load(self->items, NULL, NULL);
	self->guide = craft_guide_load((const gchar *const *)dirs->pdata, ms->guide, tags, &error);
	if (self->guide == NULL)
	{
		g_warning("%s", error->message);
		return;
	}
	/* a name nothing has would leave a step nobody can finish: say so */
	for (i = 0; i < self->guide->steps->len; i++)
	{
		const CraftGuideStep *s = g_ptr_array_index(self->guide->steps, i);

		if (s->goal > CRAFT_GUIDE_GOAL_WEAR)
			continue;
		for (k = 0; s->names[k] != NULL; k++)
			if (craft_item_registry_lookup(self->items, s->names[k]) == CRAFT_ITEM_NONE &&
			    lrg_voxel_block_registry_lookup(self->registry, s->names[k]) == LRG_VOXEL_AIR)
				g_warning("guide %s: %s: nothing is called %s", self->guide->name, s->id, s->names[k]);
	}
}

/**
 * craft_guide_stop: (skip)
 * @self: the server
 */
void
craft_guide_stop(
	CraftServer *self
){
	GHashTableIter iter;
	gpointer v;

	/* Fix: CWE-416: its steps go with it when a mod is reloaded, and
	 * players still pointed at the one they were shown */
	if (self->sessions != NULL)
	{
		g_hash_table_iter_init(&iter, self->sessions);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			CraftSession *s = v;

			s->guide_shown = NULL;
			s->guide_near_step = NULL;
		}
	}
	g_clear_pointer(&self->guide, craft_guide_unref);
}

/* ── how far a player is ─────────────────────────────────────────────── */

static guint
progress_of(
	const CraftSession   *s,
	const CraftGuideStep *step
){
	return s->guide_have != NULL ? GPOINTER_TO_UINT(g_hash_table_lookup(s->guide_have, step->id)) : 0;
}

static void
set_progress(
	CraftSession         *s,
	const CraftGuideStep *step,
	guint                 n
){
	if (s->guide_have == NULL)
		s->guide_have = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	if (n == 0)
		g_hash_table_remove(s->guide_have, step->id);
	else
		g_hash_table_replace(s->guide_have, g_strdup(step->id), GUINT_TO_POINTER(n));
}

/* applies: the world can finish the step (nothing is researched where the
 * tech tree is off; there is nowhere to reach without settlements) */
static gboolean
applies(
	CraftServer          *self,
	const CraftGuideStep *step
){
	if (step->goal == CRAFT_GUIDE_GOAL_RESEARCH)
		return craft_progression_get_mode(self) != CRAFT_PROGRESSION_OFF;
	if (step->goal == CRAFT_GUIDE_GOAL_REACH)
		return craft_world_generator_city_cell(self->generator) > 0;
	return TRUE;
}

/* sated: a step that asks to eat or drink cannot be done now, for there is no
 * room (0.97: "eat something" was what a full player read for half a day) */
static gboolean
sated(
	CraftServer          *self,
	const CraftSession   *s,
	const CraftGuideStep *step
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	guint i;

	if (step->goal != CRAFT_GUIDE_GOAL_CONSUME)
		return FALSE;
	for (i = 0; step->names[i] != NULL; i++)
	{
		const CraftItemDef *def = craft_item_registry_get(self->items, craft_item_registry_lookup(self->items, step->names[i]));
		gboolean drink = strstr(step->names[i], "water") != NULL || strcmp(step->names[i], "soda") == 0;

		if (def != NULL && def->kind == CRAFT_ITEM_KIND_FOOD && s->food < 18.0)
			return FALSE;
		if (drink && (ms == NULL || !ms->need_water || s->thirst < 18.0))
			return FALSE;
		/* (medicine and the like: always) */
		if (def != NULL && def->kind != CRAFT_ITEM_KIND_FOOD && !drink)
			return FALSE;
	}
	return TRUE;
}

/* not now: a night to live through while it is day, a meal on a full stomach */
static gboolean
put_off(
	CraftServer          *self,
	const CraftSession   *s,
	const CraftGuideStep *step,
	guint64               t
){
	return (step->goal == CRAFT_GUIDE_GOAL_NIGHTS && !s->guide_night && t < DUSK - EVENING) || sated(self, s, step);
}

/* current: the step @s is at: the first not done of the chapter they asked
 * for, else of the guide; NULL when all are.  A night to live through is
 * passed over while it is far off, a meal while there is no room for it
 * (0.97): "see the morning" at midday had one stand about for most of a
 * day */
static const CraftGuideStep *
current(
	CraftServer        *self,
	const CraftSession *s
){
	const CraftGuideStep *first = NULL;
	const CraftGuideStep *later = NULL;
	guint64 t;
	guint far = 0;              /* the last step done before the first that is open, on the way */
	guint i;

	if (self->guide == NULL)
		return NULL;
	t = craft_server_get_level_time(self) % DAY_TICKS;
	for (i = 0; i < self->guide->steps->len; i++)
	{
		const CraftGuideStep *step = g_ptr_array_index(self->guide->steps, i);

		if (step->aside)
			continue;
		/* (one rack opened early does not make them somebody at the end) */
		if (progress_of(s, step) == DONE)
			far = i;
		else if (applies(self, step) && !put_off(self, s, step, t))
			break;
	}
	for (i = 0; i < self->guide->steps->len; i++)
	{
		const CraftGuideStep *step = g_ptr_array_index(self->guide->steps, i);

		if (progress_of(s, step) == DONE || !applies(self, step))
			continue;
		/* (nobody who builds a crew capsule is sent back to build a truck; who is
		 * at the truck stays there, whatever else they get done meanwhile) */
		if (((step->aside && i < far && (s->guide_shown == NULL || g_strcmp0(s->guide_shown->chapter, step->chapter) != 0)) || put_off(self, s, step, t)) &&
		    g_strcmp0(step->chapter, s->guide_chapter) != 0)
		{
			if (later == NULL)
				later = step;
			continue;
		}
		if (s->guide_chapter == NULL || g_strcmp0(step->chapter, s->guide_chapter) == 0)
			return step;
		if (first == NULL)
			first = step;
	}
	return first != NULL ? first : later;
}

/* finish: @step is done; the next one is shown */
static void
finish(
	CraftServer          *self,
	CraftSession         *s,
	const CraftGuideStep *step
){
	/* (what was on their screen: by now a meal or a dawn may have changed what
	 * would be) */
	gboolean shown = s->guide_shown == step || current(self, s) == step;

	set_progress(s, step, DONE);
	if (!shown)
		return;
	s->guide_cheer = TRUE;
	s->guide_dirty = TRUE;
	s->guide_place_age = 0;
	s->guide_has_place = FALSE;
	s->guide_near_ring = 0;
	s->guide_near_cell = 0;
	s->guide_near_for = 0;
	s->guide_been_n = 0;
	s->guide_has_oil = FALSE;
	s->guide_own = NULL;
	s->guide_fetched = NULL;
}

/**
 * craft_guide_event: (skip)
 * @self: the server
 * @s: a player
 * @goal: what they did
 * @name: (nullable): to what: a block, an item or a mob kind
 * @count: how many
 *
 * Counts it for every step it belongs to.
 */
void
craft_guide_event(
	CraftServer    *self,
	CraftSession   *s,
	CraftGuideGoal  goal,
	const gchar    *name,
	guint           count
){
	guint i;

	if (self->guide == NULL || !s->guide_on || name == NULL)
		return;
	for (i = 0; i < self->guide->steps->len; i++)
	{
		const CraftGuideStep *step = g_ptr_array_index(self->guide->steps, i);
		guint have;

		if (step->goal != goal || (have = progress_of(s, step)) == DONE ||
		    !g_strv_contains((const gchar *const *)step->names, name))
			continue;
		have += MIN(count, step->count);
		if (have >= step->count)
			finish(self, s, step);
		else
		{
			set_progress(s, step, have);
			s->guide_dirty |= current(self, s) == step;
		}
	}
}

/**
 * craft_guide_event_item: (skip)
 * @self: the server
 * @s: a player
 * @goal: what they did
 * @item: to which item
 * @count: how many
 */
void
craft_guide_event_item(
	CraftServer    *self,
	CraftSession   *s,
	CraftGuideGoal  goal,
	guint16         item,
	guint           count
){
	const CraftItemDef *def;

	if (self->guide == NULL || !s->guide_on)
		return;
	def = craft_item_registry_get(self->items, item);
	if (def != NULL)
		craft_guide_event(self, s, goal, def->name, count);
}

/* count_in: how many of @step's items @inv holds */
static guint
count_in(
	CraftServer          *self,
	CraftInventory       *inv,
	guint                 slots,
	const CraftGuideStep *step
){
	guint n = 0;
	guint i;

	for (i = 0; inv != NULL && i < slots; i++)
	{
		const CraftItemStack *st = craft_inventory_get(inv, i);
		const CraftItemDef *def;

		if (st == NULL || craft_item_stack_is_empty(st))
			continue;
		def = craft_item_registry_get(self->items, st->item);
		if (def != NULL && g_strv_contains((const gchar *const *)step->names, def->name))
			n += st->count;
	}
	return n;
}

/*
 * somebody:
 *
 * The nearest person a `meet` step asks for, among those about (0.97): "go
 * shopping" said when the shops are open and not where one is.
 */
static gboolean
somebody(
	const CraftSession   *s,
	const CraftGuideStep *step,
	gdouble              *at
){
	const gchar *const *names = (const gchar *const *)step->names;
	gdouble best = G_MAXDOUBLE;
	guint i;

	for (i = 0; s->region != NULL && i < s->region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(s->region->entities, i);
		const gchar *job = CRAFT_IS_HUMAN(e) ? craft_human_job(e) : NULL;
		gdouble p[3];
		gdouble d;

		if (craft_entity_is_removed(e) ||
		    !((job != NULL && (g_strv_contains(names, "resident") || g_strv_contains(names, job))) ||
		      (g_str_has_prefix(craft_entity_get_kind(e), "trader_") && g_strv_contains(names, "trader"))))
			continue;
		craft_entity_get_position(e, p);
		d = hypot(p[0] - s->pos[0], p[2] - s->pos[2]);
		if (d < best)
		{
			best = d;
			memcpy(at, p, sizeof(p));
		}
	}
	return best < G_MAXDOUBLE;
}

/*
 * hamlet:
 *
 * The nearest of the old trading villages (a structure, not a settlement of
 * the city grid; 0.97).  A player who walked into one and spoke to its
 * trader was told to go and find a village: to them it is one.
 */
static gboolean
hamlet(
	CraftServer          *self,
	const CraftSession   *s,
	const CraftGuideStep *step,
	gint                  radius,
	gdouble              *at
){
	gint x;
	gint y;
	gint z;

	if (radius <= 0 || !g_strv_contains((const gchar *const *)step->names, "hamlet") ||
	    craft_dimension_at(s->pos[0], s->pos[2]) != CRAFT_DIMENSION_OVERWORLD ||
	    !craft_world_generator_locate(self->generator, "structure", "village", (gint)floor(s->pos[0]), (gint)floor(s->pos[2]), radius, &x, &y, &z) ||
	    hypot(x - s->pos[0], z - s->pos[2]) > radius)
		return FALSE;
	at[0] = x + 0.5;
	at[1] = y;
	at[2] = z + 0.5;
	return TRUE;
}

/* in_settlement: @s stands in a settlement of @step's kinds */
static gboolean
in_settlement(
	CraftServer          *self,
	const CraftSession   *s,
	const CraftGuideStep *step
){
	gint cx;
	gint cz;
	gint half;
	gint ground;
	gint pitch;
	const gchar *kind = craft_world_generator_settlement(self->generator, (gint)floor(s->pos[0]), (gint)floor(s->pos[2]),
	                                                     &cx, &cz, &half, &ground, &pitch);

	gdouble at[3];

	return (kind != NULL && g_strv_contains((const gchar *const *)step->names, kind) &&
	        fabs(s->pos[0] - cx) <= half && fabs(s->pos[2] - cz) <= half) || hamlet(self, s, step, HAMLET, at);
}

/* running: how many of @step's machines work within RUN_NEAR blocks of @s (0.100):
 * a pumpjack away from oil and power was as good as one that pumps */
static guint
running(
	CraftServer          *self,
	CraftSession         *s,
	const CraftGuideStep *step
){
	GHashTableIter iter;
	gpointer v;
	guint n = 0;

	if (s->region == NULL)
		return 0;
	g_hash_table_iter_init(&iter, s->region->block_entities);
	while (n < step->count && g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftBlockEntity *be = v;
		CraftBlockEntityClass *klass = CRAFT_BLOCK_ENTITY_GET_CLASS(be);
		const gchar *what;
		gint x;
		gint y;
		gint z;

		if (klass->block_state == NULL)
			continue;
		craft_block_entity_get_position(be, &x, &y, &z);
		if (fabs(x + 0.5 - s->pos[0]) > RUN_NEAR || fabs(y + 0.5 - s->pos[1]) > RUN_NEAR || fabs(z + 0.5 - s->pos[2]) > RUN_NEAR ||
		    (klass->block_state(be) & CRAFT_MACHINE_STATE_RUNNING) == 0)
			continue;
		/* (by its block: every lamp and generator is of one kind of entity) */
		what = lrg_voxel_block_registry_get_name(self->registry, lrg_voxel_world_get_voxel(s->region->world, x, y, z));
		if (what != NULL && g_strv_contains((const gchar *const *)step->names, what))
			n++;
	}
	return n;
}

/**
 * craft_guide_oil_found: (skip)
 * @self: the server
 * @s: a player whose prospector found oil (their region's thread)
 * @x: where, block X
 * @z: block Z
 *
 * The marker of a step about a running pumpjack leads there (0.100).
 */
void
craft_guide_oil_found(
	CraftServer  *self,
	CraftSession *s,
	gint          x,
	gint          z
){
	const CraftGuideStep *step = (self->guide != NULL && s->guide_on) ? current(self, s) : NULL;

	if (step == NULL || step->goal != CRAFT_GUIDE_GOAL_RUN || !g_strv_contains((const gchar *const *)step->names, "pumpjack"))
		return;
	s->guide_oil[0] = x + 0.5;
	s->guide_oil[1] = z + 0.5;
	s->guide_has_oil = TRUE;
	s->guide_dirty = TRUE;
}

/* back_to: whether some step leads back to a machine called @name: the desk
 * whenever something is researched, and what a step's `back` names */
static gboolean
back_to(
	CraftServer *self,
	const gchar *name
){
	guint i;

	if (self->guide == NULL || name == NULL)
		return FALSE;
	if (strcmp(name, "research_desk") == 0)
		return TRUE;
	for (i = 0; i < self->guide->steps->len; i++)
		if (g_strcmp0(((const CraftGuideStep *)g_ptr_array_index(self->guide->steps, i))->back, name) == 0)
			return TRUE;
	return FALSE;
}

/* own_place: the same, for a name known to be one of those */
static void
own_place(
	CraftSession *s,
	const gchar  *name,
	gint          x,
	gint          y,
	gint          z
){
	CraftBlockPos *at;

	if (s->guide_places == NULL)
		s->guide_places = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	if (g_hash_table_size(s->guide_places) >= MAX_PLACES && !g_hash_table_contains(s->guide_places, name))
		return;
	at = g_new0(CraftBlockPos, 1);
	at->x = x;
	at->y = y;
	at->z = z;
	g_hash_table_replace(s->guide_places, g_strdup(name), at);
}

/**
 * craft_guide_own_place: (skip)
 * @self: the server
 * @s: a player who set a block down or used it (their region's thread)
 * @name: (nullable): the block
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Notes where a machine of theirs stands, when some step of the guide leads
 * back to one of that kind (0.115).  The last one set down or used counts.
 */
void
craft_guide_own_place(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *name,
	gint          x,
	gint          y,
	gint          z
){
	if (back_to(self, name))
		own_place(s, name, x, y, z);
}

/* carries: how many of the items @ids they have on them */
static guint
carries(
	CraftSession  *s,
	const guint16 *ids,
	guint          n_ids
){
	guint n = 0;
	guint i;
	guint k;

	for (i = 0; s->inventory != NULL && i < craft_inventory_get_size(s->inventory); i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);

		for (k = 0; st != NULL && !craft_item_stack_is_empty(st) && k < n_ids; k++)
			if (st->item == ids[k])
			{
				n += st->count;
				break;
			}
	}
	return n;
}

/* all_samples: whether they carry everything the desk wants for @step */
static gboolean
all_samples(
	CraftServer          *self,
	CraftSession         *s,
	const CraftGuideStep *step
){
	g_autofree guint8 *done = craft_progression_done(self, s->name);
	guint i;
	guint k;

	for (i = 0; step->names[i] != NULL; i++)
	{
		const CraftResearchNode *node = craft_research_table_lookup(self->research, step->names[i]);

		if (node == NULL || done[node->index])
			continue;
		for (k = 0; k < node->n_samples; k++)
		{
			const CraftResearchSample *a = &node->samples[k];
			guint has = (a->any != NULL && a->any->len > 0) ? carries(s, (const guint16 *)(gpointer)a->any->data, a->any->len)
			                                                : carries(s, &a->item, 1);

			if (has < a->count)
				return FALSE;
		}
		return node->n_samples > 0;
	}
	return FALSE;
}

/*
 * look_for_own:
 *
 * The marker back to a machine of theirs (0.115): the refinery, while the step
 * wants what is fetched there and they have not had it; and the desk, once they
 * carry all it asks for.  Nothing said where either stood, and who had been
 * down for the sulfur for an hour did not find back to their own fuel.
 */
static void
look_for_own(
	CraftServer          *self,
	CraftSession         *s,
	const CraftGuideStep *step
){
	const gchar *name = NULL;
	const CraftBlockPos *at = NULL;
	const gchar *was = s->guide_own;
	gdouble from[2] = { s->guide_own_at[0], s->guide_own_at[1] };
	gdouble home[2];

	if (step->back != NULL && s->guide_fetched != step)
	{
		guint16 item = craft_item_registry_lookup(self->items, step->back_for);

		if (item != CRAFT_ITEM_NONE && carries(s, &item, 1) >= step->back_count)
			s->guide_fetched = step;
		else
			name = step->back;
	}
	if (name == NULL && step->goal == CRAFT_GUIDE_GOAL_RESEARCH && all_samples(self, s, step))
		name = "research_desk";
	s->guide_own = NULL;
	if (name != NULL && s->region != NULL)
	{
		at = (s->guide_places != NULL) ? g_hash_table_lookup(s->guide_places, name) : NULL;
		if (at != NULL)
		{
			CraftChunkPos cp;
			const gchar *there;

			/* (it was taken away, as far as can be seen from here) */
			craft_chunk_pos_from_block(at->x, at->y, at->z, &cp);
			if (lrg_voxel_world_has_chunk(s->region->world, cp.x, cp.y, cp.z))
			{
				there = lrg_voxel_block_registry_get_name(self->registry, lrg_voxel_world_get_voxel(s->region->world, at->x, at->y, at->z));
				if (g_strcmp0(there, name) != 0)
				{
					g_hash_table_remove(s->guide_places, name);
					at = NULL;
				}
			}
		}
		/* one from before this was noted, or their other one: when it is about */
		else if (s->guide_own_looks++ % OWN_LOOKS == 0)
		{
			GHashTableIter iter;
			gpointer v;

			g_hash_table_iter_init(&iter, s->region->block_entities);
			while (at == NULL && g_hash_table_iter_next(&iter, NULL, &v))
			{
				gint x;
				gint y;
				gint z;

				if (g_strcmp0(craft_block_entity_get_owner(v), s->name) != 0)
					continue;
				craft_block_entity_get_position(v, &x, &y, &z);
				if (g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, lrg_voxel_world_get_voxel(s->region->world, x, y, z)), name) != 0)
					continue;
				own_place(s, name, x, y, z);
				at = (s->guide_places != NULL) ? g_hash_table_lookup(s->guide_places, name) : NULL;
				break;
			}
		}
	}
	if (at != NULL)
	{
		s->guide_own = g_intern_string(name);
		s->guide_own_at[0] = at->x + 0.5;
		s->guide_own_at[1] = at->z + 0.5;
	}
	/* (0.129) home with the station they carry */
	if (at == NULL && step->goal == CRAFT_GUIDE_GOAL_PLACE && craft_hideout_home(self, s, home))
	{
		s->guide_own = "hideout";
		memcpy(s->guide_own_at, home, sizeof(home));
		if (was == NULL || strcmp(was, "hideout") != 0 || from[0] != home[0] || from[1] != home[1])
			s->guide_dirty = TRUE;
		return;
	}
	if (was != s->guide_own || (at != NULL && (from[0] != s->guide_own_at[0] || from[1] != s->guide_own_at[1])))
		s->guide_dirty = TRUE;
}

/* look: how far @s is with @step now, for the goals no event tells of */
static guint
look(
	CraftServer          *self,
	CraftSession         *s,
	const CraftGuideStep *step
){
	guint n = 0;
	guint i;

	switch (step->goal)
	{
	case CRAFT_GUIDE_GOAL_HAVE:
	case CRAFT_GUIDE_GOAL_WEAR:
		/* what is worn is carried too */
		if (step->goal == CRAFT_GUIDE_GOAL_HAVE)
			n = count_in(self, s->inventory, craft_inventory_get_size(s->inventory), step);
		n += count_in(self, s->armour, CRAFT_ARMOUR_N_SLOTS, step);
		if (s->gear != NULL)
			n += count_in(self, s->gear, craft_inventory_get_size(s->gear), step);
		return n;
	case CRAFT_GUIDE_GOAL_SECURE:
		for (i = 0; s->grid_on && i < CRAFT_GRID_PLAYER_SLOTS && i < craft_inventory_get_size(s->inventory); i++)
			if (!craft_item_stack_is_empty(craft_inventory_get(s->inventory, i)) && s->place[i].where == CRAFT_GRID_AT_SECURE)
				n++;
		return n;
	case CRAFT_GUIDE_GOAL_RESEARCH:
		{
			g_autofree guint8 *done = craft_progression_done(self, s->name);

			for (i = 0; step->names[i] != NULL; i++)
			{
				const CraftResearchNode *node = craft_research_table_lookup(self->research, step->names[i]);

				if (node != NULL && done[node->index])
					n++;
			}
			return n;
		}
	case CRAFT_GUIDE_GOAL_REACH:
		return in_settlement(self, s, step) ? step->count : 0;
	case CRAFT_GUIDE_GOAL_CARS:
		return craft_railway_longest(self, s);
	case CRAFT_GUIDE_GOAL_RUN:
		return running(self, s, step);
	default:
		return progress_of(s, step);
	}
}

/* what they drive now, NULL for nothing: a passenger drives nothing */
static const gchar *
drives(
	const CraftSession *s
){
	guint i;

	if (s->train != 0 && s->train_driving)
		return "train";
	for (i = 0; s->vehicle != 0 && s->seat == 0 && s->region != NULL && i < s->region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(s->region->entities, i);

		if (craft_entity_get_id(e) == s->vehicle && CRAFT_IS_VEHICLE(e))
			return craft_vehicle_get_spec(CRAFT_VEHICLE(e))->name;
	}
	return NULL;
}

/* one ring of look_for_building()'s, the @ring-th: whether what @step wants is on it */
static gboolean
look_along(
	CraftServer          *self,
	CraftSession         *s,
	const CraftGuideStep *step,
	gint                  ring
){
	const gboolean pool = craft_guide_near_is_far(step->near[0]);
	const gboolean seep = strcmp(step->near[0], "oil_seep") == 0;
	const gint pace = pool ? POOL_STEP : NEAR_STEP;
	const gint end = MAX(1, ring * 8);
	gint k = pool ? (gint)s->guide_near_cell : 0;
	gint last = pool ? MIN(end, k + POOL_LOOK) : end;

	/* (a pool's ring goes over several looks) */
	s->guide_near_cell = (guint)(last % end);
	for (; k < last; k++)
	{
		/* round the square, beginning in a corner */
		gint side = (ring > 0) ? k / (ring * 2) : 0;
		gint along = (ring > 0) ? k % (ring * 2) - ring : 0;
		gint dx = (side == 0) ? along : (side == 1) ? ring : (side == 2) ? -along : -ring;
		gint dz = (side == 0) ? -ring : (side == 1) ? along : (side == 2) ? ring : -along;
		gint x = s->guide_near_from[0] + dx * pace;
		gint z = s->guide_near_from[1] + dz * pace;
		g_autofree gchar *what = pool ? NULL : craft_world_generator_city_at(self->generator, x, z);
		const gchar *kind = seep ? (craft_world_generator_oil_seep_in(self->generator, x, z, POOL_STEP, &x, &z) ? ":oil_seep" : NULL)
		                    : pool ? (craft_world_generator_lava_pool_in(self->generator, x, z, POOL_STEP, &x, &z) ? ":lava_pool" : NULL)
		                    : (what != NULL && strstr(what, " lot:") != NULL) ? strrchr(what, ':') : NULL;
		gboolean been = FALSE;
		guint i;

		if (kind == NULL || !g_strv_contains((const gchar *const *)step->near, kind + 1))
			continue;
		if (seep && craft_world_generator_surface_height(self->generator, x, z) > craft_world_generator_get_sea_level(self->generator) + SEEP_HIGH)
			continue;
		for (i = 0; i < MIN(s->guide_been_n, G_N_ELEMENTS(s->guide_been)); i++)
			/* (the clinic two doors on is another matter) */
			been |= s->guide_been_kind[i] == g_str_hash(kind + 1) &&
			        hypot(s->guide_been[i][0] - x, s->guide_been[i][1] - z) < NEAR_THERE * 1.5;
		if (been)
			continue;
		if (!s->guide_has_place || s->guide_place[0] != x + 0.5 || s->guide_place[2] != z + 0.5)
			s->guide_dirty = TRUE;
		/* (another building: the time spent at the last does not count here) */
		if (s->guide_near_kind != g_str_hash(kind + 1) || hypot(s->guide_place[0] - x, s->guide_place[2] - z) > NEAR_THERE * 1.5)
			s->guide_near_for = 0;
		s->guide_near_kind = g_str_hash(kind + 1);
		s->guide_place[0] = x + 0.5;
		s->guide_place[1] = s->pos[1];
		s->guide_place[2] = z + 0.5;
		s->guide_has_place = TRUE;
		s->guide_place_age = 0;
		s->guide_near_ring = 0;
		s->guide_near_cell = 0;
		return TRUE;
	}
	return FALSE;
}

/*
 * look_for_building:
 *
 * The marker of a step with `near` (0.97): the nearest gas station, say.  The
 * generator is asked what stands here and there, a ring further out with
 * every look, so that no look costs much; when one is found the marker stays
 * there for a while, and then the search begins anew round the player.  A lava
 * pool is looked for in the same way, further out: the obsidian and the magma
 * the Deep takes are there, in patches of volcanic country of some tens of
 * blocks that nothing pointed to, and many of those have no pool.  So is an
 * oil seep (0.99): one black block, and one cell of 128 blocks in six has it.
 */
static void
look_for_building(
	CraftServer          *self,
	CraftSession         *s,
	const CraftGuideStep *step
){
	const gboolean pool = craft_guide_near_is_far(step->near[0]);
	const gint pace = pool ? POOL_STEP : NEAR_STEP;
	const guint rings = pool ? POOL_RINGS : NEAR_RINGS * (1u + s->guide_near_wide);
	const guint worked = (strcmp(step->near[0], "oil_seep") == 0) ? SEEP_WORKED : pool ? POOL_WORKED : NEAR_SEARCHED;

	/* another step with buildings of its own begins afresh; a meal or a night in
	 * between does not make this one begin again */
	if (s->guide_near_step != step)
	{
		s->guide_near_step = step;
		s->guide_near_cell = 0;
		s->guide_has_place = FALSE;
		s->guide_near_ring = 0;
		s->guide_near_cell = 0;
		s->guide_near_for = 0;
		s->guide_near_wide = 0;
		s->guide_been_n = 0;
	}
	/* (the other worlds have no towns, and no way leads there from them) */
	if (craft_dimension_at(s->pos[0], s->pos[2]) != CRAFT_DIMENSION_OVERWORLD)
	{
		s->guide_dirty |= s->guide_has_place;
		s->guide_has_place = FALSE;
		return;
	}
	/* been there for a while, and the step still waits: it was not to be had
	 * there, so on to the next */
	if (s->guide_has_place && hypot(s->guide_place[0] - s->pos[0], s->guide_place[2] - s->pos[2]) < NEAR_THERE &&
	    ++s->guide_near_for >= worked)
	{
		guint slot = s->guide_been_n++ % G_N_ELEMENTS(s->guide_been);

		s->guide_been[slot][0] = (gint)floor(s->guide_place[0]);
		s->guide_been[slot][1] = (gint)floor(s->guide_place[2]);
		s->guide_been_kind[slot] = s->guide_near_kind;
		s->guide_has_place = FALSE;
		s->guide_near_for = 0;
		s->guide_near_ring = 0;
		s->guide_near_cell = 0;
		s->guide_dirty = TRUE;
	}
	if (s->guide_has_place && ++s->guide_place_age < NEAR_AGAIN)
		return;
	if (s->guide_near_ring > rings)
	{
		/* none about: again when they are somewhere else */
		if (hypot(s->pos[0] - s->guide_near_from[0], s->pos[2] - s->guide_near_from[1]) < pace * 8)
			return;
		s->guide_near_ring = 0;
		s->guide_near_cell = 0;
	}
	/* (all there are have been looked at: from the first again, for what was
	 * missed or has come back.  In a town it led nowhere any more, 0.122) */
	else if (s->guide_near_ring == rings && s->guide_been_n > 0 && !s->guide_has_place)
	{
		/* (0.134) further out before that: it led round and round between two
		 * garages that had been emptied, for an hour and a half, and the next
		 * warehouse stood six hundred blocks away */
		if (!pool && s->guide_near_wide + 1u < NEAR_WIDER)
			s->guide_near_wide++;
		else
		{
			s->guide_near_wide = 0;
			s->guide_been_n = 0;
		}
		s->guide_near_ring = 0;
		s->guide_near_cell = 0;
	}
	if (s->guide_near_ring == 0 && s->guide_near_cell == 0)
	{
		s->guide_near_from[0] = (gint)floor(s->pos[0]);
		s->guide_near_from[1] = (gint)floor(s->pos[2]);
	}
	/* (the next ring once this one is through) */
	if (!look_along(self, s, step, (gint)s->guide_near_ring) && s->guide_near_cell == 0)
		s->guide_near_ring++;
}

/**
 * craft_guide_session_tick: (skip)
 * @self: the server
 * @s: a player
 *
 * Every tick; once a second it looks.
 */
void
craft_guide_session_tick(
	CraftServer  *self,
	CraftSession *s
){
	const CraftGuideStep *step;
	guint64 t;
	guint n;
	guint i;

	if (self->guide == NULL || !s->guide_on || ++s->guide_ticks < self->tick_rate)
		return;
	s->guide_ticks = 0;
	/* blocks driven since the last look, however they wind */
	{
		const gchar *in = s->dead ? NULL : drives(s);
		gdouble went = hypot(s->pos[0] - s->guide_was[0], s->pos[2] - s->guide_was[1]);

		/* (farther in a second than anything drives: they were put elsewhere) */
		if (in != NULL && s->guide_drove && went >= 1.0 && went < 100.0)
			craft_guide_event(self, s, CRAFT_GUIDE_GOAL_DRIVE, in, (guint)went);
		if (in == NULL || !s->guide_drove || went >= 1.0)
		{
			s->guide_was[0] = s->pos[0];
			s->guide_was[1] = s->pos[2];
		}
		s->guide_drove = in != NULL;
	}
	/* a night lived through: at dusk it begins, dying ends it, at dawn it counts */
	t = craft_server_get_level_time(self) % DAY_TICKS;
	if (s->dead)
	{
		s->guide_night = FALSE;
		return;
	}
	if (t >= DUSK)
		s->guide_night = TRUE;
	else if (s->guide_night)
	{
		for (i = 0; i < self->guide->steps->len; i++)
		{
			step = g_ptr_array_index(self->guide->steps, i);
			n = progress_of(s, step);
			if (step->goal != CRAFT_GUIDE_GOAL_NIGHTS || n == DONE)
				continue;
			if (n + 1 >= step->count)
				finish(self, s, step);
			else
				set_progress(s, step, n + 1);
			s->guide_dirty = TRUE;
		}
		/* (last: until here the night is the step that is shown) */
		s->guide_night = FALSE;
	}
	step = current(self, s);
	/* (the evening comes, or the day: another one is next, with nothing done) */
	if (step != s->guide_shown)
	{
		s->guide_shown = step;
		s->guide_own = NULL;
		s->guide_dirty = TRUE;
	}
	if (step == NULL)
		return;
	n = look(self, s, step);
	if (n >= step->count)
	{
		finish(self, s, step);
		return;
	}
	/* less than before counts as well: what was put away is not carried */
	if (n != progress_of(s, step))
	{
		set_progress(s, step, n);
		s->guide_dirty = TRUE;
	}
	/* where the one to meet is: they walk about as well */
	if (step->goal == CRAFT_GUIDE_GOAL_MEET && s->guide_place_age++ % MEET_LOOKS == 0)
	{
		gdouble was[2] = { s->guide_place[0], s->guide_place[2] };
		gboolean had = s->guide_has_place;

		s->guide_has_place = somebody(s, step, s->guide_place);
		if (had != s->guide_has_place || (s->guide_has_place && hypot(was[0] - s->guide_place[0], was[1] - s->guide_place[2]) > 2.0))
			s->guide_dirty = TRUE;
	}
	/* where a building of that kind is */
	if (step->near != NULL)
		look_for_building(self, s, step);
	/* or a machine of their own */
	else if (step->back != NULL || step->goal == CRAFT_GUIDE_GOAL_RESEARCH || step->goal == CRAFT_GUIDE_GOAL_PLACE)
		look_for_own(self, s, step);
	/* where the next car stands (0.122): it was driven past, with nothing to see
	 * of it from the cab but trees */
	if (step->goal == CRAFT_GUIDE_GOAL_CARS && s->guide_place_age++ % PLACE_LOOKS == 0)
	{
		gdouble was[2] = { s->guide_place[0], s->guide_place[2] };
		gboolean had = s->guide_has_place;

		s->guide_has_place = craft_train_leads_place(self, s, s->guide_place);
		if (had != s->guide_has_place || was[0] != s->guide_place[0] || was[1] != s->guide_place[2])
			s->guide_dirty = TRUE;
	}
	/* where a settlement is: again every few looks, as they walk */
	if (step->goal == CRAFT_GUIDE_GOAL_REACH && s->guide_place_age++ % PLACE_LOOKS == 0)
	{
		gdouble was[2] = { s->guide_place[0], s->guide_place[2] };
		gboolean had = s->guide_has_place;

		s->guide_has_place = craft_quests_nearest_place(self, s->pos[0], s->pos[2], (const gchar *const *)step->names,
		                                                s->guide_place);
		/* the marker leads to whichever is nearer */
		{
			gdouble at[3];
			gdouble far = s->guide_has_place ? hypot(s->guide_place[0] - s->pos[0], s->guide_place[2] - s->pos[2]) : HAMLET_FAR;

			if (hamlet(self, s, step, (gint)MIN(far, HAMLET_FAR), at))
			{
				memcpy(s->guide_place, at, sizeof(at));
				s->guide_has_place = TRUE;
			}
		}
		if (had != s->guide_has_place || was[0] != s->guide_place[0] || was[1] != s->guide_place[2])
			s->guide_dirty = TRUE;
	}
}

/**
 * craft_guide_send: (skip)
 * @self: the server
 * @s: a player whose step changed
 *
 * GUIDE: the step to show, or that there is none.
 */
void
craft_guide_send(
	CraftServer  *self,
	CraftSession *s
){
	const CraftGuideStep *step = s->guide_on ? current(self, s) : NULL;
	g_autofree gchar *progress = NULL;
	guint state = (step != NULL) ? 1 : (s->guide_on && self->guide != NULL) ? 2 : 0;
	gboolean where = step != NULL && (step->goal == CRAFT_GUIDE_GOAL_REACH || step->goal == CRAFT_GUIDE_GOAL_MEET ||
	                                   step->goal == CRAFT_GUIDE_GOAL_CARS || step->near != NULL) &&
	                 s->guide_has_place;
	/* (what was looked up for the step before is not for this one) */
	gboolean own = step != NULL && step == s->guide_shown && s->guide_own != NULL && (step->back != NULL || step->goal == CRAFT_GUIDE_GOAL_RESEARCH || step->goal == CRAFT_GUIDE_GOAL_PLACE);
	gboolean oil = step != NULL && step->goal == CRAFT_GUIDE_GOAL_RUN && s->guide_has_oil && g_strv_contains((const gchar *const *)step->names, "pumpjack");

	const gchar *text = (step == NULL) ? "" : (step->calm != NULL && craft_train_horde_pursuit(self) == CRAFT_PURSUIT_OFF) ? step->calm : step->text;

	s->guide_dirty = FALSE;
	progress = (step != NULL && step->count > 1) ? g_strdup_printf("%u/%u", MIN(progress_of(s, step), step->count), step->count)
	                                             : g_strdup("");
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_GUIDE, "(ssssuuubddbs)",
	                                              step != NULL ? step->chapter_title : "", step != NULL ? step->title : "",
	                                              text, progress, step != NULL ? step->number : 0,
	                                              step != NULL ? step->chapter_steps : 0, state, s->guide_cheer,
	                                              own ? s->guide_own_at[0] : oil ? s->guide_oil[0] : where ? s->guide_place[0] : 0.0,
	                                              own ? s->guide_own_at[1] : oil ? s->guide_oil[1] : where ? s->guide_place[2] : 0.0,
	                                              where || oil || own, own ? s->guide_own : ""));
	s->guide_cheer = FALSE;
	/* told that it is over, once */
	if (state == 2)
		s->guide_on = FALSE;
}

/**
 * craft_guide_player_joined: (skip)
 * @self: the server
 * @s: a player
 * @first_time: they have never been here
 */
void
craft_guide_player_joined(
	CraftServer  *self,
	CraftSession *s,
	gboolean      first_time
){
	if (self->guide == NULL)
		return;
	if (first_time && !s->guide_known)
		s->guide_on = TRUE;
	s->guide_known = TRUE;
	s->guide_dirty = s->guide_on;
}

/* ── /guide ──────────────────────────────────────────────────────────── */

/* chapters: a line of the guide's chapters and how far @s is in each */
static gchar *
chapters(
	CraftServer        *self,
	const CraftSession *s
){
	GString *out = g_string_new("Chapters:");
	guint i;
	guint k;

	for (i = 0; i < self->guide->steps->len; i++)
	{
		const CraftGuideStep *step = g_ptr_array_index(self->guide->steps, i);
		guint done = 0;
		guint of = 0;

		if (step->number != 1)
			continue;
		for (k = i; k < self->guide->steps->len; k++)
		{
			const CraftGuideStep *o = g_ptr_array_index(self->guide->steps, k);

			if (g_strcmp0(o->chapter, step->chapter) != 0)
				break;
			if (!applies(self, o))
				continue;
			of++;
			done += progress_of(s, o) == DONE;
		}
		g_string_append_printf(out, "%s %s (%u/%u)", i > 0 ? "," : "", step->chapter, done, of);
	}
	return g_string_free(out, FALSE);
}

/**
 * craft_guide_command: (skip)
 * @self: the server
 * @s: the player
 * @argc: the arguments after /guide
 * @argv: (array length=argc): them
 *
 * Returns: (transfer full): the reply
 */
gchar *
craft_guide_command(
	CraftServer   *self,
	CraftSession  *s,
	gint           argc,
	gchar        **argv
){
	const gchar *what = argc > 0 ? argv[0] : "";
	const CraftGuideStep *step;
	guint i;

	if (self->guide == NULL)
		return g_strdup("This world has no guide.");
	if (g_strcmp0(what, "off") == 0)
	{
		s->guide_on = FALSE;
		s->guide_dirty = TRUE;
		return g_strdup("The guide is off. /guide on brings it back where you left it.");
	}
	if (g_strcmp0(what, "restart") == 0)
	{
		g_clear_pointer(&s->guide_have, g_hash_table_unref);
		g_clear_pointer(&s->guide_chapter, g_free);
	}
	else if (g_strcmp0(what, "chapter") == 0 && argc == 2)
	{
		gboolean found = FALSE;

		for (i = 0; i < self->guide->steps->len && !found; i++)
			found = g_strcmp0(((CraftGuideStep *)g_ptr_array_index(self->guide->steps, i))->chapter, argv[1]) == 0;
		if (!found)
			return chapters(self, s);
		g_free(s->guide_chapter);
		s->guide_chapter = g_strdup(argv[1]);
	}
	else if (g_strcmp0(what, "skip") == 0 && s->guide_on)
	{
		step = current(self, s);
		if (step != NULL)
			finish(self, s, step);
		s->guide_cheer = FALSE;
	}
	else if (g_strcmp0(what, "") == 0 || g_strcmp0(what, "list") == 0)
		return chapters(self, s);
	else if (g_strcmp0(what, "on") != 0 && g_strcmp0(what, "skip") != 0)
		return g_strdup("usage: /guide, /guide on, off, skip, restart, or chapter NAME");
	/* shown from here */
	s->guide_on = TRUE;
	s->guide_dirty = TRUE;
	s->guide_place_age = 0;
	s->guide_has_place = FALSE;
	s->guide_near_ring = 0;
	s->guide_near_cell = 0;
	s->guide_near_for = 0;
	s->guide_been_n = 0;
	step = current(self, s);
	return step != NULL ? g_strdup_printf("Guide: %s", step->title) : g_strdup("You have done everything in the guide.");
}

/* ── the player's file (world format 36) ─────────────────────────────── */

/**
 * craft_guide_save_lines: (skip)
 * @s: a player
 * @out: their file's text
 */
void
craft_guide_save_lines(
	CraftSession *s,
	GString      *out
){
	GHashTableIter iter;
	gpointer id;
	gpointer n;

	if (!s->guide_known)
		return;
	g_string_append_printf(out, "guide:\n  on: %s\n", s->guide_on ? "true" : "false");
	/* every name was checked when the guide or this file was read */
	if (s->guide_chapter != NULL)
		g_string_append_printf(out, "  chapter: \"%s\"\n", s->guide_chapter);
	/* where their own machines stand (0.115, world format 59) */
	if (s->guide_places != NULL && g_hash_table_size(s->guide_places) > 0)
	{
		g_string_append(out, "  places:\n");
		g_hash_table_iter_init(&iter, s->guide_places);
		while (g_hash_table_iter_next(&iter, &id, &n))
		{
			const CraftBlockPos *at = n;

			g_string_append_printf(out, "    \"%s\": [%d, %d, %d]\n", (const gchar *)id, at->x, at->y, at->z);
		}
	}
	if (s->guide_have == NULL || g_hash_table_size(s->guide_have) == 0)
		return;
	g_string_append(out, "  steps:\n");
	g_hash_table_iter_init(&iter, s->guide_have);
	while (g_hash_table_iter_next(&iter, &id, &n))
	{
		if (GPOINTER_TO_UINT(n) == DONE)
			g_string_append_printf(out, "    \"%s\": -1\n", (const gchar *)id);
		else
			g_string_append_printf(out, "    \"%s\": %u\n", (const gchar *)id, GPOINTER_TO_UINT(n));
	}
}

/**
 * craft_guide_read: (skip)
 * @s: a player being loaded
 * @m: their file
 *
 * Takes back what craft_guide_save_lines() wrote; anything that could not
 * be a step is left out.
 */
void
craft_guide_read(
	CraftSession *s,
	YamlMapping  *m
){
	YamlNode *n = yaml_mapping_has_member(m, "guide") ? yaml_mapping_get_member(m, "guide") : NULL;
	YamlMapping *g = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
	YamlMapping *steps;
	YamlMapping *places;
	guint i;

	if (g == NULL)
		return;
	s->guide_known = TRUE;
	s->guide_on = yaml_mapping_has_member(g, "on") && yaml_mapping_get_boolean_member(g, "on");
	if (yaml_mapping_has_member(g, "chapter") && craft_guide_name_is_valid(yaml_mapping_get_string_member(g, "chapter")))
	{
		g_free(s->guide_chapter);
		s->guide_chapter = g_strdup(yaml_mapping_get_string_member(g, "chapter"));
	}
	n = yaml_mapping_has_member(g, "places") ? yaml_mapping_get_member(g, "places") : NULL;
	places = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
	for (i = 0; places != NULL && i < yaml_mapping_get_size(places) && i < MAX_PLACES; i++)
	{
		const gchar *id = yaml_mapping_get_key(places, i);
		YamlNode *v = yaml_mapping_get_member(places, id);
		YamlSequence *q = (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(v) : NULL;
		gint64 at[3];
		guint k;

		if (q == NULL || yaml_sequence_get_length(q) != 3 || !craft_guide_name_is_valid(id))
			continue;
		for (k = 0; k < 3; k++)
			at[k] = yaml_sequence_get_int_element(q, k);
		/* (Fix: CWE-190: an edited file's numbers are not cut down to a gint) */
		if (ABS(at[0]) <= PLACE_FAR && ABS(at[1]) <= PLACE_FAR && ABS(at[2]) <= PLACE_FAR)
			own_place(s, id, (gint)at[0], (gint)at[1], (gint)at[2]);
	}
	n = yaml_mapping_has_member(g, "steps") ? yaml_mapping_get_member(g, "steps") : NULL;
	steps = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
	for (i = 0; steps != NULL && i < yaml_mapping_get_size(steps) && i < MAX_KEPT; i++)
	{
		const gchar *id = yaml_mapping_get_key(steps, i);
		gint64 have = craft_guide_name_is_valid(id) ? yaml_mapping_get_int_member(steps, id) : 0;

		if (have == 0 || have < -1 || have > 9999)
			continue;
		if (s->guide_have == NULL)
			s->guide_have = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
		g_hash_table_replace(s->guide_have, g_strdup(id), GUINT_TO_POINTER(have < 0 ? DONE : (guint)have));
	}
}

/**
 * craft_guide_session_clear: (skip)
 * @s: a player going away
 */
void
craft_guide_session_clear(
	CraftSession *s
){
	g_clear_pointer(&s->guide_have, g_hash_table_unref);
	g_clear_pointer(&s->guide_places, g_hash_table_unref);
	g_clear_pointer(&s->guide_chapter, g_free);
}
