/* craft-ai-build.c - what the AI wants to build, and the player's word on it
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The AI only ever proposes.  A plan is a list of blocks on the player's
 * own claimed land; the player sees it standing there as a ghost and says
 * /ai accept, in person: no program on a computer can say it for them.
 * Then it goes up a few blocks at a time, out of the player's own chests in
 * that claim, and what it removes goes back into them.  /ai undo takes the
 * last one back.
 *
 * Everything is checked twice, when it is proposed and again for each block
 * as it is laid: the world goes on in between.
 *
 * All of it runs on the global tick (tools, commands, craft_ai_build_tick()).
 */
#include "librecraft.h"

#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#ifdef CRAFT_HAVE_AI
#include <json-glib/json-glib.h>

#define BLOCKS_A_TICK  (4)
#define PLAN_LIVES_US  (600 * G_USEC_PER_SEC)   /* a plan nobody answers */
#define PLAN_LOOK_US   (2 * G_USEC_PER_SEC)     /* one that took another's place is looked at so long */

typedef struct
{
	gint    at[3];
	guint16 id;
	guint16 state;
	guint16 was;         /* once it is done: what stood there */
	guint16 was_state;
	gboolean done;
	gboolean gift;       /* laid by a player in creative: nothing was taken or given for it */
} Cell;

typedef enum
{
	PLAN_ASKED,
	PLAN_BUILDING,
	PLAN_BUILT,
	PLAN_UNDOING
} PlanState;

typedef struct
{
	gchar     *title;       /* (owned) */
	GArray    *cells;       /* (element-type Cell) */
	PlanState  state;
	guint      next;        /* the cell to do next */
	guint      left_out;
	gint64     asked;
	gboolean   instead;     /* it took the place of one the player had not answered */
} Plan;

typedef struct _CraftAiBuilds CraftAiBuilds;

struct _CraftAiBuilds
{
	GHashTable *plans;      /* player, lower case → Plan (owned): asked for, or going up */
	GHashTable *built;      /* player, lower case → Plan (owned): the last one built, for undo */
};

static void
plan_free(
	gpointer data
){
	Plan *p = data;

	g_free(p->title);
	g_array_unref(p->cells);
	g_free(p);
}

/**
 * craft_ai_build_free: (skip)
 * @self: the server
 */
void
craft_ai_build_free(
	CraftServer *self
){
	if (self->ai_builds == NULL)
		return;
	g_hash_table_unref(self->ai_builds->plans);
	g_hash_table_unref(self->ai_builds->built);
	g_free(self->ai_builds);
	self->ai_builds = NULL;
}

static void
tell(
	CraftServer *self,
	const gchar *player,
	const gchar *format,
	...
) G_GNUC_PRINTF(3, 4);

static void
tell(
	CraftServer *self,
	const gchar *player,
	const gchar *format,
	...
){
	CraftSession *s = craft_server_find_session(self, player);
	g_autofree gchar *line = NULL;
	va_list args;

	if (s == NULL)
		return;
	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
}

/* the ghost at the player's: the cells still to come, or none */
static void
show(
	CraftServer *self,
	const gchar *player,
	const Plan  *p
){
	CraftSession *s = craft_server_find_session(self, player);
	GVariantBuilder b;
	guint i;

	if (s == NULL)
		return;
	g_variant_builder_init(&b, G_VARIANT_TYPE("a(iiiq)"));
	for (i = (p != NULL && p->state == PLAN_BUILDING) ? p->next : 0; p != NULL && p->state <= PLAN_BUILDING && i < p->cells->len; i++)
	{
		const Cell *c = &g_array_index(p->cells, Cell, i);

		g_variant_builder_add(&b, "(iiiq)", c->at[0], c->at[1], c->at[2], c->id);
	}
	craft_session_send(s, craft_packet_new(CRAFT_PACKET_BUILD_PLAN, g_variant_new("(a(iiiq))", &b)));
}

static CraftTickRegion *
region_of(
	CraftServer *self,
	const gint  *at
){
	CraftChunkPos c;
	gint64 key;
	CraftTickRegion *r;

	craft_chunk_pos_from_block(at[0], at[1], at[2], &c);
	key = craft_server_section_of_chunk(self, c.x, c.z);
	r = g_hash_table_lookup(self->section_owner, &key);
	return (r != NULL && lrg_voxel_world_has_chunk(r->world, c.x, c.y, c.z)) ? r : NULL;
}

static gboolean
player_stands_in(
	CraftTickRegion *region,
	const gint      *at
){
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (s->mode != CRAFT_GAME_MODE_SPECTATOR && !s->dead &&
		    s->pos[0] + CRAFT_PLAYER_HALF_WIDTH > at[0] && s->pos[0] - CRAFT_PLAYER_HALF_WIDTH < at[0] + 1 &&
		    s->pos[2] + CRAFT_PLAYER_HALF_WIDTH > at[2] && s->pos[2] - CRAFT_PLAYER_HALF_WIDTH < at[2] + 1 &&
		    s->pos[1] + CRAFT_PLAYER_HEIGHT > at[1] && s->pos[1] < at[1] + 1)
			return TRUE;
	}
	return FALSE;
}

/* whether a block of that kind has something of its own in it: also one of a
 * generated house, which has no record until somebody opens it */
static gboolean
holds_something(
	CraftServer *self,
	guint16      id
){
	g_autoptr(CraftBlockEntity) e = NULL;

	if (id == LRG_VOXEL_AIR)
		return FALSE;
	e = craft_block_entity_new_for_block(lrg_voxel_block_registry_get_name(self->registry, id), self->items, self->smelting);
	return e != NULL;
}

/*
 * may_change:
 *
 * Fix: CWE-862 - whether @player may have the AI turn the block at @at into
 * @id: on land they own themself (being trusted on somebody else's is not
 * enough), nothing with something inside, nothing of more than one block,
 * nothing that cannot be dug.
 */
static const gchar *
may_change(
	CraftServer       *self,
	const gchar       *player,
	const gint        *at,
	guint16            id,
	CraftTickRegion  **region
){
	const CraftClaim *claim = NULL;
	CraftSession *s = craft_server_find_session(self, player);
	guint16 old;

	if (at[1] < self->level->min_y || at[1] > self->level->max_y)
		return "it is outside the world";
	if (!craft_claims_allows(self, player, FALSE, at[0], at[2], CRAFT_CLAIM_ACTION_BUILD, &claim) || claim == NULL || claim->owner == NULL ||
	    g_ascii_strcasecmp(claim->owner, player) != 0)
		return "it is not on land the player has claimed";
	*region = region_of(self, at);
	if (*region == NULL)
		return "nobody is near it";
	if (s == NULL)
		return "the player is not here";
	/* (the hideout's and the world mode's own rules) */
	if (!craft_hideout_may_use(self, s, at[0], at[2]) || (id != LRG_VOXEL_AIR && !craft_hideout_may_place(self, s, at[0], at[1], at[2], id)) ||
	    s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
		return "the player could not build there themself";
	old = lrg_voxel_world_get_voxel((*region)->world, at[0], at[1], at[2]);
	if (old == id)
		return NULL;
	/* (the mode is asked about what goes as well as about what comes) */
	if ((old != LRG_VOXEL_AIR && !craft_server_mode_can_build(self, *region, s, at[0], at[1], at[2], old, FALSE)) ||
	    (id != LRG_VOXEL_AIR && !craft_server_mode_can_build(self, *region, s, at[0], at[1], at[2], id, TRUE)))
		return "this world does not let anybody build there";
	/* what gives something else than itself when it is dug by hand would be
	 * lost: a harvest, what is in a chest nobody has opened yet */
	if ((self->crops != NULL && craft_crop_table_for_block(self->crops, old) != NULL) ||
	    g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, old), "loot_chest") == 0 || holds_something(self, old))
		return "a crop, a chest or a machine stands there: that is for the player";
	if (craft_region_block_entity_at(*region, at[0], at[1], at[2]) != NULL)
		return "a machine or chest stands there";
	if (old != LRG_VOXEL_AIR && (craft_material_table_break_time(self->materials, old, NULL) < 0.0 || lrg_voxel_block_registry_is_fluid(self->registry, old)))
		return "what is there cannot be removed";
	if (craft_parts_other_half(self->parts, (*region)->world, at[0], at[1], at[2], old) != 0)
		return "half of something bigger is there";
	return NULL;
}

/* whether a block is of the plain kind the AI may lay */
static const gchar *
may_lay(
	CraftServer *self,
	guint16      id
){
	if (craft_item_registry_for_block(self->items, id) == CRAFT_ITEM_NONE || lrg_voxel_block_registry_is_fluid(self->registry, id))
		return "nobody can place that";
	if (craft_parts_upper(self->parts, id) != LRG_VOXEL_AIR || craft_parts_laid(self->parts, id) != id)
		return "only things of one block can be built";
	return holds_something(self, id) ? "machines and chests are for the player to place" : NULL;
}

/* takes one @item out of the player's chests in the claim at @at */
static gboolean
take(
	CraftServer *self,
	const gchar *player,
	const gint  *at,
	guint16      item
){
	g_autoptr(CraftClaimSet) set = craft_claims_get(self);
	const CraftClaim *claim = craft_claim_set_at(set, at[0], at[2]);
	g_autoptr(GPtrArray) chests = (claim != NULL) ? craft_ai_chests(self, player, claim) : NULL;
	guint i;
	guint k;

	for (i = 0; chests != NULL && i < chests->len; i++)
	{
		CraftBlockEntity *e = g_ptr_array_index(chests, i);
		CraftInventory *inv = craft_block_entity_get_inventory(e);

		for (k = 0; k < craft_inventory_get_size(inv); k++)
		{
			CraftItemStack st = *craft_inventory_get(inv, k);

			/* (what carries something in it, a charge or files, is not used up) */
			if (st.count == 0 || st.item != item || st.data != 0 || st.damage != 0)
				continue;
			if (--st.count == 0)
				memset(&st, 0, sizeof(st));
			craft_inventory_set(inv, k, &st);
			craft_block_entity_changed(e);
			return TRUE;
		}
	}
	return FALSE;
}

/* puts something into the player's chests in the claim at @at, else on the ground there */
static void
give(
	CraftServer          *self,
	CraftTickRegion      *region,
	const gchar          *player,
	const gint           *at,
	const CraftItemStack *what
){
	CraftItemStack rest = *what;
	gdouble pos[3];
	g_autoptr(CraftClaimSet) set = craft_claims_get(self);
	const CraftClaim *claim = craft_claim_set_at(set, at[0], at[2]);
	g_autoptr(GPtrArray) chests = (claim != NULL) ? craft_ai_chests(self, player, claim) : NULL;
	guint i;

	for (i = 0; chests != NULL && i < chests->len && rest.count > 0; i++)
	{
		CraftBlockEntity *e = g_ptr_array_index(chests, i);
		guint left = craft_inventory_add(craft_block_entity_get_inventory(e), &rest);

		if (left != rest.count)
			craft_block_entity_changed(e);
		rest.count = (guint16)left;
	}
	if (rest.count == 0)
		return;
	pos[0] = at[0] + 0.5;
	pos[1] = at[1] + 0.3;
	pos[2] = at[2] + 0.5;
	craft_region_spawn_item(self, region, pos, &rest, NULL);
}

/* changes one block for good, and tells everybody it concerns */
static void
change(
	CraftServer     *self,
	CraftTickRegion *region,
	const gint      *at,
	guint16          id,
	guint16          state
){
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	CraftBlockEdit e;

	e.x = at[0];
	e.y = at[1];
	e.z = at[2];
	e.old_id = lrg_voxel_world_get_voxel(region->world, at[0], at[1], at[2]);
	e.new_id = id;
	lrg_voxel_world_set_voxel(region->world, at[0], at[1], at[2], id);
	if (state != 0)
		lrg_voxel_world_set_state(region->world, at[0], at[1], at[2], state);
	g_array_append_val(edits, e);
	craft_region_apply_edits(self, region, edits, 0.0);
	if (state != 0)
		craft_region_broadcast_block_state(region, at[0], at[1], at[2], id, state);
}

/* the best pick there is: what the AI removes comes out whole */
static const CraftItemDef *
pick(
	CraftServer *self
){
	guint16 item = craft_item_registry_lookup(self->items, "iron_pickaxe");

	return (item != CRAFT_ITEM_NONE) ? craft_item_registry_get(self->items, item) : NULL;
}

/* does one cell; why not, or %NULL */
static const gchar *
lay(
	CraftServer *self,
	const gchar *player,
	Cell        *c,
	gboolean     free_of_charge
){
	CraftTickRegion *region = NULL;
	const gchar *why = may_change(self, player, c->at, c->id, &region);
	guint16 old;

	if (why != NULL)
		return why;
	old = lrg_voxel_world_get_voxel(region->world, c->at[0], c->at[1], c->at[2]);
	if (old == c->id)
		return NULL;
	if (c->id != LRG_VOXEL_AIR)
	{
		if (lrg_voxel_block_registry_is_collidable(self->registry, c->id) && player_stands_in(region, c->at))
			return "somebody stands there";
		if (!craft_nature_can_place(self, region, c->at[0], c->at[1], c->at[2], c->id))
			return "it does not hold there";
		if (!free_of_charge && !take(self, player, c->at, craft_item_registry_for_block(self->items, c->id)))
			return "the chests on that land have no more of it";
	}
	c->was = old;
	c->was_state = lrg_voxel_world_get_state(region->world, c->at[0], c->at[1], c->at[2]);
	change(self, region, c->at, c->id, c->state);
	c->done = TRUE;
	/* Fix: CWE-841 - noted, so that building in creative and undoing it in
	 * survival makes no items out of nothing */
	c->gift = free_of_charge;
	if (old != LRG_VOXEL_AIR && !free_of_charge)
	{
		g_autoptr(GArray) drops = craft_material_table_roll_drops(self->materials, old, pick(self), g_random_int());
		guint i;

		for (i = 0; i < drops->len; i++)
			give(self, region, player, c->at, &g_array_index(drops, CraftItemStack, i));
	}
	return NULL;
}

/* takes one cell back; what stood there has to come out of the chests again */
static gboolean
unlay(
	CraftServer *self,
	const gchar *player,
	Cell        *c
){
	CraftTickRegion *region = NULL;
	gboolean free_of_charge = c->gift;
	guint16 item;

	if (!c->done)
		return TRUE;
	c->done = FALSE;
	if (may_change(self, player, c->at, c->was, &region) != NULL ||
	    lrg_voxel_world_get_voxel(region->world, c->at[0], c->at[1], c->at[2]) != c->id)
		return FALSE;
	if (c->was != LRG_VOXEL_AIR)
	{
		item = craft_item_registry_for_block(self->items, c->was);
		if ((lrg_voxel_block_registry_is_collidable(self->registry, c->was) && player_stands_in(region, c->at)) ||
		    (!free_of_charge && (item == CRAFT_ITEM_NONE || !take(self, player, c->at, item))))
			return FALSE;
	}
	change(self, region, c->at, c->was, c->was_state);
	if (c->id != LRG_VOXEL_AIR && !free_of_charge)
	{
		CraftItemStack back;

		memset(&back, 0, sizeof(back));
		back.item = craft_item_registry_for_block(self->items, c->id);
		back.count = 1;
		give(self, region, player, c->at, &back);
	}
	return TRUE;
}

/* ── the AI's side ───────────────────────────────────────────────────── */

static gboolean
whole(
	JsonObject  *o,
	const gchar *name,
	gint         least,
	gint         most,
	gint        *out
){
	JsonNode *n = json_object_has_member(o, name) ? json_object_get_member(o, name) : NULL;
	gdouble d;

	if (n == NULL || !JSON_NODE_HOLDS_VALUE(n) || (json_node_get_value_type(n) != G_TYPE_INT64 && json_node_get_value_type(n) != G_TYPE_DOUBLE))
		return FALSE;
	d = json_node_get_double(n);
	if (!isfinite(d) || d < least || d > most)
		return FALSE;
	*out = (gint)floor(d);
	return TRUE;
}

static const gchar *
word(
	JsonObject  *o,
	const gchar *name
){
	JsonNode *n = (o != NULL && json_object_has_member(o, name)) ? json_object_get_member(o, name) : NULL;

	return (n != NULL && JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_STRING) ? json_node_get_string(n) : NULL;
}

/* adds one box of the plan; a reason when it cannot be */
static gchar *
add_box(
	CraftServer *self,
	const gchar *player,
	JsonObject  *box,
	Plan        *p,
	guint        most
){
	static const gchar *const facings[] = { "north", "east", "south", "west" };
	const gchar *name = word(box, "block");
	const gchar *facing = word(box, "facing");
	const gchar *why;
	guint16 id;
	guint16 state = 0;
	gint a[3];
	gint b[3];
	gint x;
	gint y;
	gint z;
	guint k;

	if (box == NULL || name == NULL || !whole(box, "x0", -30000000, 30000000, &a[0]) || !whole(box, "y0", -4096, 4096, &a[1]) ||
	    !whole(box, "z0", -30000000, 30000000, &a[2]) || !whole(box, "x1", -30000000, 30000000, &b[0]) || !whole(box, "y1", -4096, 4096, &b[1]) ||
	    !whole(box, "z1", -30000000, 30000000, &b[2]))
		return g_strdup("a box is x0 y0 z0 x1 y1 z1 (whole numbers) and block");
	id = (g_strcmp0(name, "air") == 0) ? LRG_VOXEL_AIR : lrg_voxel_block_registry_lookup(self->registry, name);
	if (id == LRG_VOXEL_AIR && g_strcmp0(name, "air") != 0)
		return g_strdup_printf("there is no block called %.40s", name);
	why = (id != LRG_VOXEL_AIR) ? may_lay(self, id) : NULL;
	if (why != NULL)
		return g_strdup_printf("%.40s: %s", name, why);
	for (k = 0; facing != NULL && k < 4; k++)
		if (g_strcmp0(facing, facings[k]) == 0)
			state = lrg_voxel_block_registry_state_with_facing(self->registry, id, 0, k);
	for (k = 0; k < 3; k++)
		if (a[k] > b[k])
		{
			gint t = a[k];

			a[k] = b[k];
			b[k] = t;
		}
	/* Fix: CWE-190 / CWE-400 - each side first: a product of three could wrap */
	for (k = 0; k < 3; k++)
		if ((gint64)b[k] - a[k] >= most)
			return g_strdup_printf("a plan has at most %u blocks", most);
	if ((gint64)(b[0] - a[0] + 1) * (b[1] - a[1] + 1) * (b[2] - a[2] + 1) + p->cells->len > most)
		return g_strdup_printf("a plan has at most %u blocks", most);
	/* what is placed goes up from below, what is removed goes from the top */
	for (y = 0; y <= b[1] - a[1]; y++)
		for (z = a[2]; z <= b[2]; z++)
			for (x = a[0]; x <= b[0]; x++)
			{
				CraftTickRegion *region = NULL;
				Cell c;

				memset(&c, 0, sizeof(c));
				c.at[0] = x;
				c.at[1] = (id == LRG_VOXEL_AIR) ? b[1] - y : a[1] + y;
				c.at[2] = z;
				c.id = id;
				c.state = state;
				why = may_change(self, player, c.at, id, &region);
				if (why != NULL)
					return g_strdup_printf("%d %d %d: %s", x, c.at[1], z, why);
				g_array_append_val(p->cells, c);
			}
	return NULL;
}

/**
 * craft_ai_build_propose: (skip)
 * @who: who asked
 * @args: title and boxes
 * @out: what to tell the AI
 *
 * The AI's tool propose_build: keeps the plan and shows it to the player.
 *
 * Returns: whether it was taken
 */
gboolean
craft_ai_build_propose(
	const CraftAiAsker *who,
	struct _JsonObject *args,
	GString            *out
){
	CraftServer *self = who->server;
	guint most = (guint)craft_config_get_int(self->config, "server.ai.build_blocks");
	const gchar *title = word(args, "title");
	JsonNode *list = (args != NULL && json_object_has_member(args, "boxes")) ? json_object_get_member(args, "boxes") : NULL;
	CraftSession *s = craft_server_find_session(self, who->player);
	g_autoptr(GHashTable) needs = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_autoptr(GString) missing = g_string_new(NULL);
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	Plan *p;
	Plan *old;
	guint gone = 0;
	guint i;

	if (most == 0 || s == NULL || title == NULL || list == NULL || !JSON_NODE_HOLDS_ARRAY(list) || json_array_get_length(json_node_get_array(list)) == 0 ||
	    json_array_get_length(json_node_get_array(list)) > 256)
	{
		g_string_append(out, most == 0 ? "building is switched off on this server" : s == NULL ? "the player is not here" : "title, and 1 to 256 boxes?");
		return FALSE;
	}
	if (self->ai_builds == NULL)
	{
		self->ai_builds = g_new0(CraftAiBuilds, 1);
		self->ai_builds->plans = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, plan_free);
		self->ai_builds->built = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, plan_free);
	}
	old = g_hash_table_lookup(self->ai_builds->plans, who->player);
	if ((old != NULL && old->state == PLAN_BUILDING) ||
	    ((p = g_hash_table_lookup(self->ai_builds->built, who->player)) != NULL && p->state == PLAN_UNDOING))
	{
		g_string_append(out, "the last plan is still going up");
		return FALSE;
	}
	p = g_new0(Plan, 1);
	p->cells = g_array_new(FALSE, FALSE, sizeof(Cell));
	p->title = g_utf8_make_valid(title, (gssize)MIN(strlen(title), 60u));
	g_strdelimit(p->title, "\n\r\t", ' ');
	p->asked = g_get_monotonic_time();
	p->instead = old != NULL;
	for (i = 0; i < json_array_get_length(json_node_get_array(list)); i++)
	{
		JsonNode *n = json_array_get_element(json_node_get_array(list), i);
		g_autofree gchar *why = add_box(self, who->player, JSON_NODE_HOLDS_OBJECT(n) ? json_node_get_object(n) : NULL, p, most);

		if (why != NULL)
		{
			g_string_append_printf(out, "box %u: %s. Nothing was planned.", i + 1, why);
			plan_free(p);
			return FALSE;
		}
	}
	/* what it takes, and whether the chests have it */
	for (i = 0; i < p->cells->len; i++)
	{
		guint16 id = g_array_index(p->cells, Cell, i).id;

		gone += (id == LRG_VOXEL_AIR) ? 1 : 0;
		if (id != LRG_VOXEL_AIR)
			g_hash_table_replace(needs, GUINT_TO_POINTER((guint)id), GUINT_TO_POINTER(GPOINTER_TO_UINT(g_hash_table_lookup(needs, GUINT_TO_POINTER((guint)id))) + 1));
	}
	{
		g_autoptr(CraftClaimSet) set = craft_claims_get(self);
		const gint *at = g_array_index(p->cells, Cell, 0).at;
		const CraftClaim *claim = craft_claim_set_at(set, at[0], at[2]);
		g_autoptr(GPtrArray) chests = craft_ai_chests(self, who->player, claim);

		g_hash_table_iter_init(&iter, needs);
		while (s->mode != CRAFT_GAME_MODE_CREATIVE && g_hash_table_iter_next(&iter, &k, &v))
		{
			guint16 item = craft_item_registry_for_block(self->items, (guint16)GPOINTER_TO_UINT(k));
			guint have = 0;

			for (i = 0; i < chests->len; i++)
				have += craft_inventory_count(craft_block_entity_get_inventory(g_ptr_array_index(chests, i)), item);
			if (have < GPOINTER_TO_UINT(v))
				g_string_append_printf(missing, "%s%u %s", missing->len > 0 ? ", " : "", GPOINTER_TO_UINT(v) - have, craft_item_registry_get(self->items, item)->name);
		}
	}
	g_hash_table_replace(self->ai_builds->plans, g_strdup(who->player), p);
	show(self, who->player, p);
	tell(self, who->player, "The AI would like to build \"%s\": %u blocks to place and %u to remove, shown where they are (from %d %d %d). /ai accept or /ai reject.%s%s",
	     p->title, p->cells->len - gone, gone, g_array_index(p->cells, Cell, 0).at[0], g_array_index(p->cells, Cell, 0).at[1], g_array_index(p->cells, Cell, 0).at[2],
	     missing->len > 0 ? " Your chests there still lack: " : "", missing->str);
	g_string_append_printf(out, "planned: %u blocks. The player sees it and has to say /ai accept. ", p->cells->len);
	if (missing->len > 0)
		g_string_append_printf(out, "Their chests on that land still lack: %s.", missing->str);
	return TRUE;
}

/* ── the player's side ───────────────────────────────────────────────── */

/* a plan is over: the player's last one built, in the place of the one before */
static void
finish(
	CraftServer *self,
	const gchar *player
){
	gpointer key = NULL;
	gpointer p = NULL;

	if (!g_hash_table_steal_extended(self->ai_builds->plans, player, &key, &p))
		return;
	((Plan *)p)->state = PLAN_BUILT;
	g_hash_table_replace(self->ai_builds->built, key, p);
	show(self, player, NULL);
}

/**
 * craft_ai_build_command: (skip)
 * @self: the server
 * @from: (nullable): who said it
 * @what: accept, reject or undo
 *
 * Returns: whether that was a word about building
 */
gboolean
craft_ai_build_command(
	CraftServer  *self,
	CraftSession *from,
	const gchar  *what
){
	gboolean accept = g_strcmp0(what, "accept") == 0;
	gboolean undo = g_strcmp0(what, "undo") == 0;
	g_autofree gchar *who = NULL;
	const Plan *last;
	Plan *p;

	if (from == NULL || (!accept && !undo && g_strcmp0(what, "reject") != 0))
		return FALSE;
	who = g_utf8_strdown(from->name, -1);
	p = (self->ai_builds != NULL) ? g_hash_table_lookup(self->ai_builds->plans, who) : NULL;
	if (undo)
	{
		/* one still going up stops there, and is the last one built */
		if (p != NULL && p->state == PLAN_BUILDING)
			finish(self, who);
		p = (self->ai_builds != NULL) ? g_hash_table_lookup(self->ai_builds->built, who) : NULL;
		if (p == NULL || p->state == PLAN_UNDOING)
			tell(self, who, "There is nothing to take back.");
		else
		{
			p->state = PLAN_UNDOING;
			p->next = p->cells->len;
			p->left_out = 0;
			show(self, who, NULL);
			tell(self, who, "Taking \"%s\" back.", p->title);
		}
	}
	else if (p == NULL || p->state != PLAN_ASKED)
		tell(self, who, "The AI has no plan for you to look at.");
	/* Fix: CWE-367 - the word was meant for the plan the player looked at */
	else if (accept && p->instead && g_get_monotonic_time() - p->asked < PLAN_LOOK_US)
		tell(self, who, "The AI has just changed its plan: look at \"%s\" first, then say it again.", p->title);
	else if (accept && self->ai_builds != NULL && (last = g_hash_table_lookup(self->ai_builds->built, who)) != NULL && last->state == PLAN_UNDOING)
		tell(self, who, "\"%s\" is still being taken back: wait for that.", last->title);
	else if (accept)
	{
		p->state = PLAN_BUILDING;
		p->next = 0;
		tell(self, who, "Building \"%s\". /ai undo takes it back.", p->title);
	}
	else
	{
		show(self, who, NULL);
		g_hash_table_remove(self->ai_builds->plans, who);
		tell(self, who, "The plan is gone.");
	}
	return TRUE;
}

/* whether the player could not build now themself */
static gboolean
away(
	const CraftSession *s
){
	return s == NULL || s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR;
}

/**
 * craft_ai_build_tick: (skip)
 * @self: the server (its global tick)
 *
 * A few blocks of every plan under way.
 */
void
craft_ai_build_tick(
	CraftServer *self
){
	g_autoptr(GPtrArray) over = NULL;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint i;

	if (self->ai_builds == NULL)
		return;
	over = g_ptr_array_new_with_free_func(g_free);
	/* 1. what goes up */
	g_hash_table_iter_init(&iter, self->ai_builds->plans);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		CraftSession *s = craft_server_find_session(self, k);
		Plan *p = v;

		if (p->state == PLAN_ASKED && g_get_monotonic_time() - p->asked > PLAN_LIVES_US)
		{
			show(self, k, NULL);
			g_hash_table_iter_remove(&iter);
			continue;
		}
		/* it waits for a player who left, is dead or only looks on */
		if (away(s))
			continue;
		for (i = 0; i < BLOCKS_A_TICK && p->state == PLAN_BUILDING; i++)
		{
			const gchar *why;

			if (p->next >= p->cells->len)
			{
				p->state = PLAN_BUILT;
				tell(self, k, "\"%s\" is done.", p->title);
				if (p->left_out > 0)
					tell(self, k, "%u blocks were left out: something was in the way.", p->left_out);
				break;
			}
			/* and for somebody to be near it */
			if (region_of(self, g_array_index(p->cells, Cell, p->next).at) == NULL)
				break;
			why = lay(self, k, &g_array_index(p->cells, Cell, p->next), s->mode == CRAFT_GAME_MODE_CREATIVE);
			if (why != NULL && g_str_has_prefix(why, "the chests"))
			{
				/* no use going on without it */
				p->state = PLAN_BUILT;
				tell(self, k, "\"%s\" stopped at block %u of %u: %s. /ai undo takes it back.", p->title, p->next + 1, p->cells->len, why);
				break;
			}
			p->left_out += (why != NULL) ? 1 : 0;
			p->next++;
			if (p->next % 32 == 0)
				show(self, k, p);
		}
		if (p->state == PLAN_BUILT)
			g_ptr_array_add(over, g_strdup(k));
	}
	for (i = 0; i < over->len; i++)
		finish(self, g_ptr_array_index(over, i));

	/* 2. what is taken back */
	g_hash_table_iter_init(&iter, self->ai_builds->built);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		CraftSession *s = craft_server_find_session(self, k);
		Plan *p = v;

		if (away(s))
			continue;
		for (i = 0; i < BLOCKS_A_TICK && p->state == PLAN_UNDOING; i++)
		{
			if (p->next == 0)
			{
				if (p->left_out > 0)
					tell(self, k, "It is gone, but for %u blocks that could not be put back.", p->left_out);
				else
					tell(self, k, "It is gone, and all is as it was.");
				/* (what waits for an answer is shown again) */
				show(self, k, g_hash_table_lookup(self->ai_builds->plans, k));
				g_hash_table_iter_remove(&iter);
				break;
			}
			if (region_of(self, g_array_index(p->cells, Cell, p->next - 1).at) == NULL)
				break;
			p->next--;
			if (!unlay(self, k, &g_array_index(p->cells, Cell, p->next)))
				p->left_out++;
		}
	}
}

#else /* no AI: nothing is ever proposed */

void
craft_ai_build_free(
	CraftServer *self
){
	(void)self;
}

gboolean
craft_ai_build_command(
	CraftServer  *self,
	CraftSession *from,
	const gchar  *what
){
	(void)self;
	(void)from;
	(void)what;
	return FALSE;
}

void
craft_ai_build_tick(
	CraftServer *self
){
	(void)self;
}
#endif
