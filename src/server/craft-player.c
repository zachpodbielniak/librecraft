/* craft-player.c - a player's survival rules, inventory and actions
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Everything here runs on the thread ticking the player's region, so it
 * may touch the region's shard, its entities and its sessions freely.
 * The server is authoritative: clients predict breaking and placing and
 * send what they did; every rule (reach, game mode, break time, what the
 * inventory holds) is checked here, and a refusal sends the truth back.
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define INVULNERABLE_TICKS (10)
#define RESTS_AFTER      (5)      /* seconds without a stir after which hunger slows */
#define SHELTER_WAIT     (60)     /* seconds the protection of a respawn waits for a move */
#define QUIET_AFTER      (60)     /* seconds after it in which nothing hostile appears */
#define QUIET_RANGE      (72.0)   /* blocks round them */
#define CLEAR_RANGE      (48.0)   /* who prowls this near a respawn is sent away */
#define ATTACK_REACH       (4.5)
#define PICKUP_RANGE       (2.0)
#define SLOT_GRID          (36)
#define SLOT_OUTPUT        (45)
#define SLOT_CURSOR        (100)
#define SLOT_CONTAINER     (200)
#define SLOT_ARMOUR        (46)    /* 46..53: head, chest, legs, feet, off hand (0.41), ears, face, back (0.94) */
#define EYE_HEIGHT         (1.62)
#define BUCKET_REACH       (5.0)

/* ── helpers ─────────────────────────────────────────────────────────── */

static const CraftItemDef *
held_def(
	CraftServer  *self,
	CraftSession *s
){
	const CraftItemStack *st = craft_inventory_get(s->inventory, s->selected);

	return craft_item_stack_is_empty(st) ? NULL : craft_item_registry_get(self->items, st->item);
}

static gboolean
in_reach(
	CraftSession *s,
	gdouble       x,
	gdouble       y,
	gdouble       z,
	gdouble       reach
){
	gdouble dx = x - s->pos[0];
	gdouble dy = y - (s->pos[1] + CRAFT_PLAYER_EYE_HEIGHT);
	gdouble dz = z - s->pos[2];

	return dx * dx + dy * dy + dz * dz <= reach * reach;
}

static gboolean
block_loaded(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	CraftChunkPos cp;

	craft_chunk_pos_from_block(x, y, z, &cp);
	return lrg_voxel_world_has_chunk(region->world, cp.x, cp.y, cp.z);
}

static gboolean
overlaps_any_player(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (s->mode == CRAFT_GAME_MODE_SPECTATOR || s->dead)
			continue;
		if (s->pos[0] + CRAFT_PLAYER_HALF_WIDTH > x && s->pos[0] - CRAFT_PLAYER_HALF_WIDTH < x + 1 &&
		    s->pos[2] + CRAFT_PLAYER_HALF_WIDTH > z && s->pos[2] - CRAFT_PLAYER_HALF_WIDTH < z + 1 &&
		    s->pos[1] + CRAFT_PLAYER_HEIGHT > y && s->pos[1] < y + 1)
			return TRUE;
	}
	return FALSE;
}

/* the client predicted a change the server refused: send the real block */
static void
correct_block(
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z
){
	if (block_loaded(region, x, y, z))
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_BLOCK_CHANGE, "(iiiqq)", x, y, z,
		                                              lrg_voxel_world_get_voxel(region->world, x, y, z),
		                                              lrg_voxel_world_get_state(region->world, x, y, z)));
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

/*
 * wear_held:
 *
 * A use of the held tool; it breaks at its durability.
 */
static void
wear_held(
	CraftServer  *self,
	CraftSession *s
){
	const CraftItemDef *def = held_def(self, s);
	CraftItemStack st = { 0, 0, 0, 0 };

	/* only tools and weapons wear by use (a work light's durability is its
	 * charge); a crowbar and a bat are weapons, not tools (0.97) */
	if (s->mode != CRAFT_GAME_MODE_SURVIVAL || def == NULL || def->durability == 0 ||
	    (def->kind != CRAFT_ITEM_KIND_TOOL && (self->combat == NULL || craft_combat_table_weapon(self->combat, def->id) == NULL)))
		return;
	st = *craft_inventory_get(s->inventory, s->selected);
	st.damage++;
	if (st.damage >= def->durability)
		craft_item_stack_clear(&st);
	craft_inventory_set(s->inventory, s->selected, &st);
	s->inv_dirty = TRUE;
}

static void
take_held(
	CraftSession *s,
	guint         n
){
	CraftItemStack st = *craft_inventory_get(s->inventory, s->selected);

	st.count = (guint16)(st.count > n ? st.count - n : 0);
	if (st.count == 0)
		craft_item_stack_clear(&st);
	craft_inventory_set(s->inventory, s->selected, &st);
	s->inv_dirty = TRUE;
}

/**
 * craft_player_take_held: (skip)
 * @self: the server
 * @s: a player (its region's thread)
 * @item: an item's name
 *
 * Uses up one of what the player holds, if it is @item (not in creative).
 *
 * Returns: whether they hold it
 */
gboolean
craft_player_take_held(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *item
){
	const CraftItemStack *st = craft_inventory_get(s->inventory, s->selected);

	if (craft_item_stack_is_empty(st) || st->item != craft_item_registry_lookup(self->items, item))
		return FALSE;
	if (s->mode != CRAFT_GAME_MODE_CREATIVE)
		take_held(s, 1);
	return TRUE;
}

/*
 * give_or_drop:
 *
 * Into the inventory; what does not fit lands at the player's feet.
 */
static void
give_or_drop(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftItemStack  *st
){
	guint left;

	if (craft_item_stack_is_empty(st))
		return;
	left = craft_inventory_add(s->inventory, st);
	if (left > 0)
	{
		CraftItemStack rest = *st;
		gdouble pos[3] = { s->pos[0], s->pos[1] + 1.0, s->pos[2] };

		rest.count = (guint16)left;
		craft_region_spawn_item(self, region, pos, &rest, NULL);
		s->ground_moved = TRUE;
	}
	craft_item_stack_clear(st);
	s->inv_dirty = TRUE;
}

/* over_lava: what falls from this cell falls into lava, a few blocks down at most */
static gboolean
over_lava(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	gint i;

	for (i = 1; i <= 6 && self->fluid.lava != LRG_VOXEL_AIR; i++)
	{
		guint16 id = lrg_voxel_world_get_voxel(region->world, x, y - i, z);

		if (id == self->fluid.lava)
			return TRUE;
		if (id != LRG_VOXEL_AIR)
			return FALSE;
	}
	return FALSE;
}

/* ── crafting ────────────────────────────────────────────────────────── */

static void
grid_stacks(
	CraftSession   *s,
	CraftItemStack *out
){
	guint i;

	for (i = 0; i < s->grid_size * s->grid_size; i++)
		out[i] = *craft_inventory_get(s->grid, i);
}

static void
recompute_output(
	CraftServer  *self,
	CraftSession *s
){
	CraftItemStack grid[9];
	CraftRecipe *r;

	grid_stacks(s, grid);
	r = craft_recipe_book_find(self->recipes, grid, s->grid_size);
	if (r != NULL)
		craft_recipe_get_result(r, &s->output);
	else
		craft_item_stack_clear(&s->output);
	/* not yet researched (0.44): nothing comes out */
	if (!craft_item_stack_is_empty(&s->output) &&
	    !craft_progression_allows(self, s->name, s->mode == CRAFT_GAME_MODE_CREATIVE, s->output.item))
	{
		const CraftResearchNode *n = craft_research_table_unlocked_by(self->research, s->output.item);

		/* (0.97) and why, once for each thing: the grid stayed empty over the right pattern */
		if (n != NULL && s->locked_told != s->output.item)
		{
			g_autofree gchar *what = craft_recipe_humanize(craft_item_registry_get(self->items, s->output.item)->name);
			g_autofree gchar *line = g_strdup_printf("%s has to be researched first: %s, at a research desk.", what, n->name);

			s->locked_told = s->output.item;
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
		}
		craft_item_stack_clear(&s->output);
	}
}

static void
consume_grid(
	CraftSession *s
){
	guint i;

	for (i = 0; i < s->grid_size * s->grid_size; i++)
	{
		CraftItemStack st = *craft_inventory_get(s->grid, i);

		if (craft_item_stack_is_empty(&st))
			continue;
		st.count--;
		if (st.count == 0)
			craft_item_stack_clear(&st);
		craft_inventory_set(s->grid, i, &st);
	}
}

/*
 * take_output:
 *
 * Left click on the output takes one craft into the cursor; shift crafts
 * as many as the grid and the inventory allow.
 */
static void
take_output(
	CraftServer      *self,
	CraftTickRegion  *region,
	CraftSession     *s,
	CraftClickButton  button
){
	guint n;

	if (craft_item_stack_is_empty(&s->output))
		return;
	if (button == CRAFT_CLICK_SHIFT)
	{
		for (n = 0; n < 64 && !craft_item_stack_is_empty(&s->output); n++)
		{
			CraftItemStack made = s->output;

			craft_guide_event_item(self, s, CRAFT_GUIDE_GOAL_CRAFT, made.item, made.count);
			/* into the inventory; what has no room lands at the player's feet */
			give_or_drop(self, region, s, &made);
			consume_grid(s);
			recompute_output(self, s);
			craft_progression_stat(self, s->name, "crafted", made.count);
		}
		return;
	}
	if (!craft_item_stack_is_empty(&s->cursor))
	{
		const CraftItemDef *def = craft_item_registry_get(self->items, s->output.item);

		if (s->cursor.item != s->output.item || def == NULL || s->cursor.count + s->output.count > def->max_stack)
			return;
		s->cursor.count = (guint16)(s->cursor.count + s->output.count);
	}
	else
	{
		s->cursor = s->output;
	}
	craft_progression_stat(self, s->name, "crafted", s->output.count);
	craft_guide_event_item(self, s, CRAFT_GUIDE_GOAL_CRAFT, s->output.item, s->output.count);
	consume_grid(s);
	recompute_output(self, s);
}

/* how many plain stacks of @item (unworn, no stack data) the inventory holds:
 * Fill grid never moves a worn tool or a gun with rounds in it */
static guint
count_plain(
	CraftInventory *inv,
	guint16         item
){
	guint n = 0;
	guint i;

	for (i = 0; i < craft_inventory_get_size(inv); i++)
	{
		const CraftItemStack *st = craft_inventory_get(inv, i);

		if (st->item == item && st->damage == 0 && st->data == 0)
			n += st->count;
	}
	return n;
}

/* takes @count plain @item out of the inventory (the caller counted first) */
static void
take_plain(
	CraftInventory *inv,
	guint16         item,
	guint           count
){
	guint i;

	for (i = 0; i < craft_inventory_get_size(inv) && count > 0; i++)
	{
		CraftItemStack st = *craft_inventory_get(inv, i);
		guint take;

		if (st.item != item || st.damage != 0 || st.data != 0 || st.count == 0)
			continue;
		take = MIN(count, (guint)st.count);
		st.count = (guint16)(st.count - take);
		count -= take;
		if (st.count == 0)
			craft_item_stack_clear(&st);
		craft_inventory_set(inv, i, &st);
	}
}

/**
 * craft_player_fill_grid: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player with its inventory or a crafting table open
 * @cells: (array length=n): item names row by row ("" for empty)
 * @n: how many: the grid's size squared
 * @all: %TRUE to fill as many runs as the inventory allows
 *
 * The recipe book's Fill grid (#CRAFT_PACKET_RECIPE_FILL, 0.45).  The
 * client is not trusted: the cells must make a recipe in the server's
 * book, every item comes out of the player's own inventory (plain stacks
 * only), and nothing moves unless one whole run fits.  What was in the
 * grid goes back to the inventory first.
 *
 * Returns: %TRUE when the grid was filled
 */
gboolean
craft_player_fill_grid(
	CraftServer         *self,
	CraftTickRegion     *region,
	CraftSession        *s,
	const gchar * const *cells,
	guint                n,
	gboolean             all
){
	CraftItemStack trial[9];
	guint16 ids[9];
	guint16 kinds[9];
	guint per[9];
	guint n_kinds = 0;
	guint runs = 64;
	guint i;
	guint k;

	/* 1. the shape: as big as the open grid, items that exist */
	memset(trial, 0, sizeof trial);
	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || n != s->grid_size * s->grid_size || n > 9)
		return FALSE;
	for (i = 0; i < n; i++)
	{
		memset(&trial[i], 0, sizeof trial[i]);
		ids[i] = CRAFT_ITEM_NONE;
		if (cells[i] == NULL || cells[i][0] == '\0')
			continue;
		if (strlen(cells[i]) > 64)
			return FALSE;
		ids[i] = craft_item_registry_lookup(self->items, cells[i]);
		if (ids[i] == CRAFT_ITEM_NONE)
			return FALSE;
		trial[i].item = ids[i];
		trial[i].count = 1;
	}
	/* 2. it must be a recipe (and one the player may craft) */
	if (craft_recipe_book_find(self->recipes, trial, s->grid_size) == NULL)
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "That makes nothing here: try it with one kind of each thing."));
		return FALSE;
	}
	/* 3. what one run takes, by item */
	for (i = 0; i < n; i++)
	{
		if (ids[i] == CRAFT_ITEM_NONE)
			continue;
		for (k = 0; k < n_kinds && kinds[k] != ids[i]; k++)
			;
		if (k == n_kinds)
		{
			kinds[n_kinds] = ids[i];
			per[n_kinds++] = 0;
		}
		per[k]++;
	}
	/* 4. the grid back first, so its items count too */
	for (i = 0; i < 9; i++)
	{
		CraftItemStack st = *craft_inventory_get(s->grid, i);

		if (craft_item_stack_is_empty(&st))
			continue;
		craft_inventory_set(s->grid, i, NULL);
		give_or_drop(self, region, s, &st);
	}
	/* 5. how many runs fit: by what the player has and by stack sizes */
	for (k = 0; k < n_kinds; k++)
	{
		const CraftItemDef *def = craft_item_registry_get(self->items, kinds[k]);

		runs = MIN(runs, count_plain(s->inventory, kinds[k]) / per[k]);
		if (def != NULL)
			runs = MIN(runs, MAX(def->max_stack, 1u));
	}
	if (!all)
		runs = MIN(runs, 1u);
	if (runs == 0)
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
		                                             "You do not have everything for that recipe yet."));
		recompute_output(self, s);
		s->inv_dirty = TRUE;
		return FALSE;
	}
	/* 6. move them */
	for (k = 0; k < n_kinds; k++)
		take_plain(s->inventory, kinds[k], per[k] * runs);
	for (i = 0; i < n; i++)
	{
		CraftItemStack st;

		if (ids[i] == CRAFT_ITEM_NONE)
			continue;
		memset(&st, 0, sizeof st);
		st.item = ids[i];
		st.count = (guint16)runs;
		craft_inventory_set(s->grid, i, &st);
	}
	recompute_output(self, s);
	s->inv_dirty = TRUE;
	return TRUE;
}

/**
 * craft_player_return_grid: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 *
 * Closing the inventory screen: the grid and the cursor go back into the
 * inventory (or to the ground), and the grid is the 2 x 2 again.
 */
void
craft_player_return_grid(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	guint i;

	for (i = 0; i < 9; i++)
	{
		CraftItemStack st = *craft_inventory_get(s->grid, i);

		if (craft_item_stack_is_empty(&st))
			continue;
		craft_inventory_set(s->grid, i, NULL);
		give_or_drop(self, region, s, &st);
	}
	give_or_drop(self, region, s, &s->cursor);
	s->grid_size = 2;
	craft_item_stack_clear(&s->output);
	s->inv_dirty = TRUE;
}

/* ── setup and state ─────────────────────────────────────────────────── */

/**
 * craft_player_init: (skip)
 * @self: the server
 * @s: a new session
 *
 * Gives a player its inventory and crafting grid.
 */
void
craft_player_init(
	CraftServer  *self,
	CraftSession *s
){
	s->inventory = craft_inventory_new(CRAFT_INVENTORY_PLAYER_SIZE, self->items);
	s->grid = craft_inventory_new(9, self->items);
	s->armour = craft_inventory_new(CRAFT_ARMOUR_N_SLOTS, self->items);
	s->grid_size = 2;
	s->fall_peak = s->pos[1];
	s->air = CRAFT_PLAYER_AIR_TICKS;
	/* (0.54) full of water, at a normal temperature (a saved player's come back on loading) */
	craft_needs_reset(self, s);
	/* (0.55) the grid inventory, where the world has it: before the player's file is read */
	s->open_case = -1;
	if (craft_grid_inv_wanted(self))
		craft_grid_inv_enable(self, s);
}

/**
 * craft_player_send_state: (skip)
 * @s: a player
 *
 * Sends the inventory and health when they changed.
 */
void
craft_player_send_state(
	CraftSession *s
){
	if (s->inv_dirty)
	{
		g_autoptr(GVariant) grid = g_variant_ref_sink(craft_inventory_to_variant(s->grid));
		g_autoptr(GVariant) armour = g_variant_ref_sink(craft_inventory_to_variant(s->armour));

		craft_session_send(s, craft_packet_new(CRAFT_PACKET_INVENTORY,
		                                       g_variant_new("(@a(qqqu)@a(qqqu)@(qqqu)@(qqqu)uu@a(qqqu))",
		                                                     craft_inventory_to_variant(s->inventory), grid,
		                                                     craft_item_stack_to_variant(&s->cursor),
		                                                     craft_item_stack_to_variant(&s->output),
		                                                     s->selected, s->grid_size, armour)));
		s->inv_dirty = FALSE;
	}
	if (s->health_dirty)
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_HEALTH, "(ddbd)", s->health, s->food, s->dead,
		                                              (gdouble)s->air / CRAFT_PLAYER_AIR_TICKS));
		s->health_dirty = FALSE;
	}
}

/* ── damage, death, respawn ──────────────────────────────────────────── */

/*
 * clear_ailments:
 *
 * Whatever ails a player ends with their life (0.96): ears that ring, a
 * zombie's infection, radiation, sickness, cold and thirst, fumes, burns,
 * bleeding.  A new one belongs here.
 */
static void
clear_ailments(
	CraftServer  *self,
	CraftSession *s
){
	memset(&s->ears, 0, sizeof(s->ears));
	s->ears_dirty = TRUE;           /* told, so that their client stops it too */
	s->infected = FALSE;
	s->infection_seconds = 0;
	s->rad_dose = 0.0;
	s->rad_told = TRUE;             /* told once more: nothing */
	s->bleed_ticks = 0;
	s->bleed_rate = 0.0;
	s->burn_ticks = 0;
	s->air = CRAFT_PLAYER_AIR_TICKS;
	s->drown_ticks = 0;
	s->thin_air = FALSE;
	s->fume_seconds = 0;
	s->fume_warned = FALSE;
	s->food_ticks = 0;
	s->starve_ticks = 0;
	s->regen_ticks = 0;
	/* thirst, body warmth, wet clothes, sickness */
	craft_needs_reset(self, s);
}

/* ── coming (back) into the world ────────────────────────────────────── */

/**
 * craft_player_shelter: (skip)
 * @self: the server
 * @s: a player who respawned or joined
 * @clear: send away who prowls there
 *
 * Nobody attacks them for `server.gameplay.spawn_protection` seconds, which
 * begin when they move (their world may still be loading), and nothing
 * hostile appears round them for a minute more.
 */
void
craft_player_shelter(
	CraftServer  *self,
	CraftSession *s,
	gboolean      clear
){
	guint tps = MAX(self->tick_rate, 1u);
	guint seconds = (guint)CLAMP(craft_config_get_int(self->config, "server.gameplay.spawn_protection"), 0, 300);

	s->shelter_ticks = seconds * tps;
	s->shelter_wait = (seconds > 0) ? SHELTER_WAIT * tps : 0;
	s->quiet_ticks = (seconds > 0) ? QUIET_AFTER * tps : 0;
	s->shelter_clear = clear && seconds > 0;
	s->fell = clear && seconds > 0;
	memcpy(s->shelter_at, s->pos, sizeof(s->shelter_at));
	if (seconds > 0 && clear)
		craft_session_send(s, craft_packet_new(CRAFT_PACKET_CHAT, g_variant_new("(s)",
		                   "You are safe for a moment: nobody can attack you until you attack, or have been on your way for a while.")));
}

/**
 * craft_player_end_shelter: (skip)
 * @s: a player who attacks
 *
 * Who fights can be fought.
 */
void
craft_player_end_shelter(
	CraftSession *s
){
	if (s->shelter_ticks == 0)
		return;
	s->shelter_ticks = 0;
	s->shelter_wait = 0;
	craft_session_send(s, craft_packet_new(CRAFT_PACKET_CHAT, g_variant_new("(s)", "You can be attacked again.")));
}

/**
 * craft_player_untouchable: (skip)
 * @self: the server
 * @s: a living player
 *
 * Returns: whether nobody picks them as a target: they are in a hideout, or
 *   just came into the world
 */
gboolean
craft_player_untouchable(
	CraftServer  *self,
	CraftSession *s
){
	return s->shelter_ticks > 0 || craft_hideout_safe(self, s->pos);
}

/**
 * craft_player_quiet_near: (skip)
 * @region: a region
 * @pos: (array fixed-size=3): where something hostile would appear
 *
 * Returns: whether somebody just back in the world is too near for that
 */
gboolean
craft_player_quiet_near(
	CraftTickRegion *region,
	const gdouble   *pos
){
	guint i;

	for (i = 0; region != NULL && i < region->sessions->len; i++)
	{
		const CraftSession *s = g_ptr_array_index(region->sessions, i);
		gdouble dx = s->pos[0] - pos[0];
		gdouble dz = s->pos[2] - pos[2];

		if (!s->dead && (s->quiet_ticks > 0 || s->shelter_ticks > 0) && dx * dx + dz * dz < QUIET_RANGE * QUIET_RANGE)
			return TRUE;
	}
	return FALSE;
}

/*
 * send_away:
 *
 * Whoever prowls round a respawn goes, so that the one who killed them there
 * does not do it again.  Those who belong there stay (a town's people, a
 * garrison, a patrol, sentinels, a boss), and so does what somebody else
 * nearby is fighting.  (0.123) What hangs on a train goes as well: it stayed,
 * and killed the same player nine times in a minute and a half.
 */
static void
send_away(
	CraftTickRegion *region,
	CraftSession    *s
){
	guint i;
	guint k;

	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gdouble at[3];
		gboolean theirs = FALSE;

		if (!CRAFT_IS_MOB(e) || craft_entity_is_removed(e) || !craft_mob_is_hostile(CRAFT_MOB(e)) ||
		    CRAFT_IS_SENTINEL(e) || CRAFT_IS_CINDER_COLOSSUS(e) || (CRAFT_IS_HUMAN(e) && craft_human_belongs(CRAFT_HUMAN(e))))
			continue;
		craft_entity_get_position(e, at);
		if ((at[0] - s->pos[0]) * (at[0] - s->pos[0]) + (at[2] - s->pos[2]) * (at[2] - s->pos[2]) > CLEAR_RANGE * CLEAR_RANGE)
			continue;
		for (k = 0; k < region->sessions->len && !theirs; k++)
		{
			const CraftSession *o = g_ptr_array_index(region->sessions, k);

			theirs = o != s && !o->dead && o->shelter_ticks == 0 && o->mode == CRAFT_GAME_MODE_SURVIVAL &&
			         (at[0] - o->pos[0]) * (at[0] - o->pos[0]) + (at[2] - o->pos[2]) * (at[2] - o->pos[2]) < 32.0 * 32.0;
		}
		if (!theirs)
			craft_entity_remove(e);
	}
}

/* the protection's clock: it waits for a first step, then runs; quiet follows */
static void
shelter_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	if (s->dead)
		return;
	if (s->shelter_ticks == 0)
	{
		if (s->quiet_ticks > 0)
			s->quiet_ticks--;
		return;
	}
	/* (once a second: their region may only now be the one they came into) */
	if (s->shelter_clear && region->ticks % MAX(self->tick_rate, 1u) == 0)
		send_away(region, s);
	if (s->shelter_wait > 0 && fabs(s->pos[0] - s->shelter_at[0]) < 0.5 && fabs(s->pos[2] - s->shelter_at[2]) < 0.5)
	{
		s->shelter_wait--;
		return;
	}
	s->shelter_wait = 0;
	if (--s->shelter_ticks == 0)
		craft_session_send(s, craft_packet_new(CRAFT_PACKET_CHAT, g_variant_new("(s)", "You can be attacked again.")));
}

/* what killed them, as one would say it; %NULL when nobody knows */
static gchar *
died_of(
	CraftSession *s
){
	static const struct { const gchar *cause; const gchar *words; } known[] = {
		{ "fall", "a fall" }, { "starvation", "hunger" }, { "thirst", "thirst" }, { "cold", "the cold" }, { "heat", "the heat" },
		{ "drowning", "drowning" }, { "suffocation", "no air to breathe" }, { "fumes", "bad air in a closed room" }, { "lava", "lava" }, { "fire", "fire" },
		{ "explosion", "an explosion" }, { "lightning", "lightning" }, { "radiation", "radiation" }, { "infection", "an infected bite" },
		{ "bleeding", "bleeding" }, { "crash", "a crash" }, { "train", "a train" }, { "void", "the void" }
	};
	guint i;

	if ((g_strcmp0(s->last_hurt_by, "mob") == 0 || g_strcmp0(s->last_hurt_by, "weapon") == 0) && s->last_hurt_kind != NULL)
	{
		g_autofree gchar *who = craft_recipe_humanize(s->last_hurt_kind);

		who[0] = g_ascii_tolower(who[0]);
		return g_strdup_printf("%s %s", strchr("aeiou", who[0]) != NULL ? "an" : "a", who);
	}
	for (i = 0; i < G_N_ELEMENTS(known); i++)
		if (g_strcmp0(known[i].cause, s->last_hurt_by) == 0)
			return g_strdup(known[i].words);
	return NULL;
}

/* a thing falls from somebody who died: one that is kept for them (0.97) */
static void
drop_of_dead(
	CraftServer          *self,
	CraftTickRegion      *region,
	const CraftSession   *s,
	const gdouble        *pos,
	const CraftItemStack *stack,
	gdouble               spread,
	gdouble               up
){
	g_autoptr(CraftEntity) e = NULL;

	if (craft_item_stack_is_empty(stack))
		return;
	e = craft_item_entity_new(stack);
	craft_item_entity_set_of_dead(CRAFT_ITEM_ENTITY(e), craft_lying_owner(s->name));
	craft_entity_set_position(e, pos[0], pos[1], pos[2]);
	craft_entity_set_velocity(e, g_random_double_range(-spread, spread), up, g_random_double_range(-spread, spread));
	craft_region_spawn(self, region, e);
}

static void
die(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	guint i;
	gdouble pos[3] = { s->pos[0], s->pos[1] + 1.0, s->pos[2] };

	CraftDeathRule rule;

	s->dead = TRUE;
	s->health = 0.0;
	s->digging = FALSE;
	s->ground_moved = TRUE;
	craft_player_return_grid(self, region, s);
	/* (0.54) the world mode says what happens to what they carried: keep it,
	 * or drop it (a body, from 0.55, until then drops); the server's
	 * keep_inventory keeps it whatever the mode says */
	rule = craft_server_mode_player_died(self, region, s);
	/* (0.55) a body keeps what was lost (with the grid inventory: all but
	 * the secure container's and the melee weapon), to be looted back */
	if (!self->keep_inventory && rule == CRAFT_DEATH_RULE_BODY)
	{
		g_autoptr(GArray) lost = g_array_new(FALSE, TRUE, sizeof(CraftItemStack));

		if (s->grid_on)
			craft_grid_inv_die(self, region, s, lost);
		else
		{
			for (i = 0; i < craft_inventory_get_size(s->inventory); i++)
				if (!craft_item_stack_is_empty(craft_inventory_get(s->inventory, i)))
					g_array_append_val(lost, *craft_inventory_get(s->inventory, i));
			craft_inventory_clear(s->inventory);
			for (i = 0; s->armour != NULL && i < CRAFT_ARMOUR_N_SLOTS; i++)
				if (!craft_item_stack_is_empty(craft_inventory_get(s->armour, i)))
					g_array_append_val(lost, *craft_inventory_get(s->armour, i));
			if (s->armour != NULL)
				craft_inventory_clear(s->armour);
		}
		craft_bodies_create(self, region, s, lost);
	}
	else if (!self->keep_inventory && rule != CRAFT_DEATH_RULE_KEEP)
	{
		gboolean had = s->grid_on;

		/* (0.97) the way back to it is shown, as to a body; with empty hands
		 * there is nothing to go back for, and an older heap stays marked */
		for (i = 0; !had && i < craft_inventory_get_size(s->inventory); i++)
			had = !craft_item_stack_is_empty(craft_inventory_get(s->inventory, i));
		for (i = 0; !had && s->armour != NULL && i < CRAFT_ARMOUR_N_SLOTS; i++)
			had = !craft_item_stack_is_empty(craft_inventory_get(s->armour, i));
		if (had)
		{
			memcpy(s->fell_at, s->pos, sizeof(s->fell_at));
			s->fell_at[1] = craft_bodies_ground_under(self, region, s->pos);
			s->fell_until = craft_server_get_level_time(self) + CRAFT_LYING_DAYS * 24000;
		}
		/* (0.55) a grid player's things fall, the rig and backpack packed with
		 * what is in them; the secure container's and the melee weapon stay */
		if (s->grid_on)
		{
			g_autoptr(GArray) lost = g_array_new(FALSE, TRUE, sizeof(CraftItemStack));
			guint k;

			craft_grid_inv_die(self, region, s, lost);
			for (k = 0; k < lost->len; k++)
				drop_of_dead(self, region, s, pos, &g_array_index(lost, CraftItemStack, k), 1.0, 2.5);
		}
		for (i = 0; !s->grid_on && i < craft_inventory_get_size(s->inventory); i++)
		{
			const CraftItemStack *st = craft_inventory_get(s->inventory, i);

			drop_of_dead(self, region, s, pos, st, 2.0, 4.0);
		}
		if (!s->grid_on)
			craft_inventory_clear(s->inventory);
		/* what was worn falls too (0.41) */
		for (i = 0; s->armour != NULL && i < CRAFT_ARMOUR_N_SLOTS; i++)
		{
			const CraftItemStack *st = craft_inventory_get(s->armour, i);

			drop_of_dead(self, region, s, pos, st, 1.0, 2.5);
		}
		if (s->armour != NULL)
			craft_inventory_clear(s->armour);
	}
	s->reload_ticks = 0;
	clear_ailments(self, s);
	s->shelter_ticks = 0;
	s->inv_dirty = TRUE;
	s->health_dirty = TRUE;
	{
		g_autofree gchar *of = died_of(s);

		announce(self, (of != NULL) ? g_strdup_printf("%s died: %s", s->name, of) : g_strdup_printf("%s died", s->name));
	}
	s->last_hurt_kind = NULL;
	s->last_hurt_by = NULL;
}

/**
 * craft_player_hurt_by: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @amount: damage (half-hearts)
 * @cause: (nullable): what hurt them ("fall", "mob", ...; a static string):
 *   a world mode's player_died hook and the mode-player-died signal see
 *   the last one (0.54)
 */
void
craft_player_hurt_by(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gdouble          amount,
	const gchar     *cause
){
	/* (0.96) just back in the world: nobody's bullet, claw or bomb; a fall or a fire hurts as ever */
	/* (0.97) set down on a mountain top or over an edge: arriving hurts nobody */
	if (s->shelter_wait > 0 && g_strcmp0(cause, "fall") == 0)
		return;
	if (s->shelter_ticks > 0 && (g_strcmp0(cause, "weapon") == 0 || g_strcmp0(cause, "mob") == 0 || g_strcmp0(cause, "explosion") == 0 ||
	                             g_strcmp0(cause, "train") == 0))
		return;
	if (cause != NULL && s->mode == CRAFT_GAME_MODE_SURVIVAL && !s->dead && amount > 0.0 && s->hurt_cooldown == 0)
		s->last_hurt_by = cause;
	craft_player_hurt(self, region, s, amount);
}

/**
 * craft_session_give_item: (skip)
 * @self: the server
 * @region: (nullable): the player's region (its thread), or NULL on the
 *   global tick before they are in one
 * @s: a player
 * @stack: what to give
 *
 * Puts a stack into the player's inventory; what does not fit falls at
 * their feet when they are in a region, else is lost (a full inventory at
 * joining).
 *
 * Returns: how many did not fit
 */
guint
craft_session_give_item(
	CraftServer          *self,
	CraftTickRegion      *region,
	CraftSession         *s,
	const CraftItemStack *stack
){
	guint left;

	if (stack == NULL || craft_item_stack_is_empty(stack))
		return 0;
	left = craft_inventory_add(s->inventory, stack);
	if (left > 0 && region != NULL)
	{
		CraftItemStack rest = *stack;

		rest.count = (guint16)left;
		craft_region_spawn_item(self, region, s->pos, &rest, NULL);
		s->ground_moved = TRUE;
	}
	s->inv_dirty = TRUE;
	return left;
}

/**
 * craft_player_hurt: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @amount: damage (half-hearts)
 *
 * Only survival players take damage, with a short invulnerability after
 * each hit.
 */
void
craft_player_hurt(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gdouble          amount
){
	if (s->mode != CRAFT_GAME_MODE_SURVIVAL || s->dead || amount <= 0.0 || s->hurt_cooldown > 0)
		return;
	/* (0.89) in the capsule of a rocket that climbs already */
	if (s->crew_wait > 0)
		return;
	s->hurt_at = g_get_monotonic_time();
	s->health = MAX(0.0, s->health - amount);
	s->hurt_cooldown = INVULNERABLE_TICKS;
	/* pain wakes a sleeper */
	s->sleeping = FALSE;
	s->health_dirty = TRUE;
	if (s->health <= 0.0)
		die(self, region, s);
}

/* the player's spawn, if it is still one: their bed may be gone, or have moved */
static void
check_spawn(
	CraftServer  *self,
	CraftSession *s
){
	/* 0.60: a camper's bed: wherever the camper is now (when it is in this
	 * region and the bed still in it); else where the bed was last, as a bed */
	if (s->has_spawn && s->spawn_vehicle != 0 && s->region != NULL)
	{
		gdouble at[3];

		/* (a train car is found wherever its train went; another region's camper is not looked for from this thread: the
		 * player wakes where its bed was last) */
		if (craft_mobile_grid_respawn(self, s->region, s, at) || craft_car_room_bed(self, s, at))
			memcpy(s->spawn, at, sizeof(at));
		/* Fix: CWE-835 — where the bed was last is only taken with ground under it
		 * (a camper driven off a cliff, a world edited): else the world's spawn */
		else if (!lrg_voxel_world_has_chunk(s->region->world, (gint)floor(s->spawn[0]) >> CRAFT_CHUNK_SHIFT,
		                                    ((gint)floor(s->spawn[1]) - 1) >> CRAFT_CHUNK_SHIFT,
		                                    (gint)floor(s->spawn[2]) >> CRAFT_CHUNK_SHIFT) ||
		         !lrg_voxel_block_registry_is_collidable(self->registry,
		                                                 lrg_voxel_world_get_voxel(s->region->world, (gint)floor(s->spawn[0]),
		                                                                           (gint)floor(s->spawn[1] - 0.6) - 1,
		                                                                           (gint)floor(s->spawn[2]))))
		{
			s->has_spawn = FALSE;
			s->spawn_vehicle = 0;
		}
	}
	/* 0.79: a bunk of a ship: while the ship is not lost, however far off it is */
	else if (s->has_spawn && craft_dimension_at(s->spawn[0], s->spawn[2]) == CRAFT_DIMENSION_TRANSIT)
		s->has_spawn = craft_ships_bunk(self, s->spawn);
	/* at the player's bed if it still stands, else the world's spawn */
	else if (s->has_spawn && s->region != NULL &&
	    lrg_voxel_world_has_chunk(s->region->world, (gint)floor(s->spawn[0]) >> CRAFT_CHUNK_SHIFT,
	                              ((gint)floor(s->spawn[1]) - 1) >> CRAFT_CHUNK_SHIFT, (gint)floor(s->spawn[2]) >> CRAFT_CHUNK_SHIFT) &&
	    !craft_parts_is_bed(self->parts, lrg_voxel_world_get_voxel(s->region->world, (gint)floor(s->spawn[0]),
	                                                               (gint)floor(s->spawn[1]) - 1, (gint)floor(s->spawn[2]))))
		s->has_spawn = FALSE;
}

/* to the player's spawn, or the world's; the client is not told yet */
static void
put_home(
	CraftServer  *self,
	CraftSession *s
){
	check_spawn(self, s);
	s->pos[0] = s->has_spawn ? s->spawn[0] : self->level->spawn[0];
	s->pos[1] = s->has_spawn ? s->spawn[1] : self->level->spawn[1];
	s->pos[2] = s->has_spawn ? s->spawn[2] : self->level->spawn[2];
	s->placed_ticks = s->has_spawn ? 0 : 10 * MAX(self->tick_rate, 1u);
	s->sleeping = FALSE;
	s->fall_peak = s->pos[1];
	s->airborne = FALSE;
	s->moved = TRUE;
}

/* and told, for one who did not die */
static void
set_down_home(
	CraftServer  *self,
	CraftSession *s
){
	put_home(self, s);
	/* (no more than a moment's peace: nobody is sent away for it) */
	craft_player_shelter(self, s, FALSE);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_TELEPORT, "(ddddd)", s->pos[0], s->pos[1], s->pos[2], s->yaw, s->pitch));
}

static void
respawn(
	CraftServer  *self,
	CraftSession *s
){
	if (!s->dead)
		return;
	s->dead = FALSE;
	/* (they are not to be put back in the seat they died in) */
	s->joined_ticks = 0;
	s->health = 20.0;
	s->food = 20.0;
	s->saturation = 5.0;
	{
		gdouble died[3] = { s->pos[0], s->pos[1], s->pos[2] };
		gdouble aboard[3];

		put_home(self, s);
		/* (their own bunk if it is on that ship, or a bed of theirs on Mars; a bunk
		 * on another ship is not where they are needed) */
		if (craft_ships_wake(self, s->name, died, aboard) &&
		    !(craft_dimension_at(died[0], died[2]) == CRAFT_DIMENSION_MARS &&
		      craft_dimension_at(s->pos[0], s->pos[2]) == CRAFT_DIMENSION_MARS) &&
		    !(craft_dimension_at(s->pos[0], s->pos[2]) == CRAFT_DIMENSION_TRANSIT &&
		      fabs(s->pos[0] - aboard[0]) < 64.0 && fabs(s->pos[2] - aboard[2]) < 128.0))
		{
			memcpy(s->pos, aboard, sizeof(aboard));
			s->fall_peak = s->pos[1];
		}
	}
	/* (again: a corpse hears the shots that go on over it) */
	clear_ailments(self, s);
	s->moved = TRUE;
	/* (0.128) in a bed on wheels: they go along until their client is there */
	craft_car_room_wake(self, s);
	craft_player_shelter(self, s, TRUE);
	if (self->level->hardcore)
	{
		s->mode = CRAFT_GAME_MODE_SPECTATOR;
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_GAME_MODE, "(s)", "spectator"));
	}
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_TELEPORT, "(ddddd)", s->pos[0], s->pos[1], s->pos[2],
	                                              s->yaw, s->pitch));
	s->health_dirty = TRUE;
	/* (0.54) the mode's respawn kit */
	craft_server_mode_player_respawned(self, s->region, s);
}

/**
 * craft_player_in_fluid: (skip)
 * @s: a player
 * @out: (out caller-allocates): what the player's body is in
 *
 * Returns: whether any of the player's body is in a fluid
 */
gboolean
craft_player_in_fluid(
	CraftSession        *s,
	LrgVoxelFluidSample *out
){
	gdouble lo[3] = { s->pos[0] - CRAFT_PLAYER_HALF_WIDTH, s->pos[1], s->pos[2] - CRAFT_PLAYER_HALF_WIDTH };
	gdouble hi[3] = { s->pos[0] + CRAFT_PLAYER_HALF_WIDTH, s->pos[1] + CRAFT_PLAYER_HEIGHT,
	                  s->pos[2] + CRAFT_PLAYER_HALF_WIDTH };

	if (s->region == NULL)
	{
		memset(out, 0, sizeof(*out));
		return FALSE;
	}
	return lrg_voxel_fluid_sample_box(s->region->world, lo, hi, out);
}

/*
 * fluid_effects:
 *
 * A survival player's breath and burns, once a tick.  Breath runs out over
 * CRAFT_PLAYER_AIR_TICKS with the eyes under water or crude oil, then
 * drowning hurts 2 a second; it comes back five times as fast in the air.
 * Lava hurts 4 twice a second and sets the player burning for three
 * seconds after (1 a second).
 */
static void
fluid_effects(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	LrgVoxelFluidSample wet;
	guint16 at_eye = lrg_voxel_fluid_at_point(region->world, s->pos[0], s->pos[1] + CRAFT_PLAYER_EYE_HEIGHT,
	                                          s->pos[2], NULL);
	guint tps = MAX(self->tick_rate, 1u);
	guint before = s->air;
	gboolean own;

	memset(&wet, 0, sizeof(wet));

	/* breath: under water or oil, or where the air is too thin (0.94); a tank or
	 * a snorkel helps */
	own = craft_diving_tick(self, region, s, at_eye != LRG_VOXEL_AIR && at_eye != self->fluid.lava);
	if (((at_eye != LRG_VOXEL_AIR && at_eye != self->fluid.lava) || s->thin_air) && !own)
	{
		if (s->air > 0)
			s->air--;
		else if (++s->drown_ticks >= tps)
		{
			s->drown_ticks = 0;
			craft_player_hurt_by(self, region, s, 2.0, at_eye != LRG_VOXEL_AIR ? "drowning" : "suffocation");
		}
	}
	else
	{
		s->drown_ticks = 0;
		s->air = MIN(s->air + 5, (guint)CRAFT_PLAYER_AIR_TICKS);
	}
	/* the client shows breath in steps: tell it each second and when full */
	if (s->air != before && (s->air % tps == 0 || s->air == CRAFT_PLAYER_AIR_TICKS))
		s->health_dirty = TRUE;

	/* lava burns, and keeps burning a while after */
	if (craft_player_in_fluid(s, &wet) && wet.fluid == self->fluid.lava)
	{
		s->burn_ticks = 3 * tps;
		if (region->ticks % MAX(tps / 2, 1u) == 0)
			craft_player_hurt_by(self, region, s, 4.0, "lava");
	}
	else if (s->burn_ticks > 0)
	{
		/* water puts it out */
		if (wet.fluid == self->fluid.water && wet.volume > 0.0)
			s->burn_ticks = 0;
		else if (--s->burn_ticks % tps == 0)
			craft_player_hurt_by(self, region, s, 1.0, "fire");
	}
}

/**
 * craft_player_moved: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player whose move was accepted
 *
 * Fall damage: the height fallen beyond three blocks, on landing.  Fluid
 * at least a third of a block deep breaks a fall: a player in it starts
 * falling afresh.
 */
void
craft_player_moved(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	LrgVoxelFluidSample wet;

	memset(&wet, 0, sizeof(wet));
	/* fluid breaks a fall only when it is deep enough to land in (a fifth
	 * of the body: about a third of a block), not a film or a trickle */
	if (s->mode != CRAFT_GAME_MODE_SURVIVAL || s->dead || (craft_player_in_fluid(s, &wet) && wet.fraction >= 0.2))
	{
		s->fall_peak = s->pos[1];
		s->airborne = FALSE;
		return;
	}
	if (!s->on_ground)
	{
		if (!s->airborne)
			s->fall_peak = s->pos[1];
		s->airborne = TRUE;
		s->fall_peak = MAX(s->fall_peak, s->pos[1]);
		return;
	}
	if (s->airborne)
	{
		/* (0.52) a fall hurts by the speed it lands at: on the Moon a sixth's worth */
		gdouble fell = (s->fall_peak - s->pos[1]) * craft_dimension_gravity(craft_dimension_at(s->pos[0], s->pos[2]));

		s->airborne = FALSE;
		/* (0.91) powered armour lands on its own legs: twenty blocks more */
		if (craft_session_wears(self, s, "powered_armour"))
			fell -= 20.0;
		if (fell > 3.5)
			craft_player_hurt_by(self, region, s, floor(fell - 3.0), "fall");
	}
	s->fall_peak = s->pos[1];
}

/* ── actions ─────────────────────────────────────────────────────────── */

static void
handle_dig(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z
){
	guint16 old;
	const CraftItemDef *tool = held_def(self, s);
	g_autoptr(GArray) edits = NULL;
	CraftBlockEdit e;
	guint32 computer_id = 0;  /* a computer broken here (0.39) */

	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || !in_reach(s, x + 0.5, y + 0.5, z + 0.5, CRAFT_REACH + 1.5) ||
	    !block_loaded(region, x, y, z) || y < self->level->min_y || y > self->level->max_y)
		goto refuse;
	old = lrg_voxel_world_get_voxel(region->world, x, y, z);
	if (old == LRG_VOXEL_AIR)
		goto refuse;
	/* someone else's claim (0.43), someone else's hideout (0.59) */
	if (!craft_claims_check(self, s, x, y, z, CRAFT_CLAIM_ACTION_BUILD) || !craft_hideout_may_build(self, s, x, z))
		goto refuse;
	/* the world mode (0.54) */
	if (!craft_server_mode_can_build(self, region, s, x, y, z, old, FALSE))
		goto refuse;
	if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
	{
		gdouble need = craft_material_table_break_time(self->materials, old, tool);
		guint need_ticks;

		if (need < 0.0)
			goto refuse;
		/*
		 * A dig takes game ticks, counted for this player by its region
		 * (craft_player_tick): a paused world does not mine, and a
		 * lagging region mines as slowly as it runs.  The client times
		 * the dig by its own clock and may finish before the server has
		 * ticked enough (lag, jitter).  That finish is not refused but
		 * held: the block breaks on the tick the count catches up, so lag
		 * never undoes a dig and a client finishing early gains nothing.
		 * One tick of slack covers the start and the finish arriving in
		 * different phases of a tick.
		 */
		need_ticks = (guint)ceil(need * self->tick_rate);
		if (need > 0.0 && (!s->digging || s->dig[0] != x || s->dig[1] != y || s->dig[2] != z))
			goto refuse;
		if (need > 0.0 && s->dig_ticks + 1 < need_ticks)
		{
			s->dig_done = TRUE;
			return;
		}
	}
	s->digging = FALSE;
	s->dig_done = FALSE;
	/* a work light (0.33) is picked up, not broken: into the inventory with
	 * the charge it holds (as its durability), or at the player's feet */
	if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
	{
		CraftBlockEntity *be = craft_region_block_entity_at(region, x, y, z);

		if (be != NULL && CRAFT_IS_POWER_UNIT(be) &&
		    craft_power_unit_get_spec(CRAFT_POWER_UNIT(be))->kind == CRAFT_POWER_KIND_WORK_LIGHT)
		{
			CraftItemStack carry = { 0, 0, 0, 0 };
			const CraftItemDef *def;

			memset(&carry, 0, sizeof(carry));
			carry.item = craft_item_registry_for_block(self->items, old);
			carry.count = 1;
			def = craft_item_registry_get(self->items, carry.item);
			if (def != NULL && def->durability > 0)
				carry.damage = (guint16)lrint((1.0 - craft_power_unit_get_charge(CRAFT_POWER_UNIT(be))) * def->durability);
			lrg_voxel_world_set_voxel(region->world, x, y, z, LRG_VOXEL_AIR);
			/* Fix: CWE-682 — craft_inventory_add() returns what did not fit: a
			 * carried block that did fit was dropped too (a duplicate) */
			if (carry.item != CRAFT_ITEM_NONE && craft_inventory_add(s->inventory, &carry) > 0)
			{
				gdouble pos[3] = { x + 0.5, y + 0.3, z + 0.5 };

				craft_region_spawn_item(self, region, pos, &carry, NULL);
			}
			s->inv_dirty = TRUE;
			goto edited;
		}
	}
	{
		CraftBlockEntity *be = craft_region_block_entity_at(region, x, y, z);

		if (be != NULL && CRAFT_IS_COMPUTER(be))
			computer_id = craft_computer_get_id(CRAFT_COMPUTER(be));
	}
	{
		guint16 state = lrg_voxel_world_get_state(region->world, x, y, z);

		lrg_voxel_world_set_voxel(region->world, x, y, z, LRG_VOXEL_AIR);
		/* crops and loot chests drop by their state, in every mode but creative */
		if (s->mode == CRAFT_GAME_MODE_SURVIVAL && craft_nature_dig(self, region, x, y, z, old, state))
		{
			wear_held(self, s);
			goto edited;
		}
	}
	if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
	{
		g_autoptr(GArray) drops = craft_material_table_roll_drops(self->materials, old, tool, g_random_int());
		gdouble pos[3] = { x + 0.5, y + 0.3, z + 0.5 };
		guint i;

		for (i = 0; i < drops->len; i++)
		{
			gdouble vel[3] = { g_random_double_range(-1.0, 1.0), 3.0, g_random_double_range(-1.0, 1.0) };
			CraftItemStack *drop = &g_array_index(drops, CraftItemStack, i);

			/* a computer keeps its id in its item, and so its files (0.39) */
			if (computer_id != 0 && drop->item == craft_item_registry_for_block(self->items, old))
				drop->data = computer_id;
			/* (0.97) the crust of a lava pool is dug for its obsidian, and every
			 * piece fell into what is left of the lava, where nobody gets it: it
			 * is caught instead */
			if (over_lava(self, region, x, y, z))
				give_or_drop(self, region, s, drop);
			else
				craft_region_spawn_item(self, region, pos, drop, vel);
		}
		wear_held(self, s);
	}
edited:
	/* the leaderboard (0.44) */
	craft_progression_stat(self, s->name, "mined", 1);
	craft_guide_event(self, s, CRAFT_GUIDE_GOAL_BREAK, lrg_voxel_block_registry_get_name(self->registry, old), 1);
	/* the world mode (0.54) */
	craft_server_mode_block_broken(self, region, s, x, y, z, old);
	edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	e.x = x;
	e.y = y;
	e.z = z;
	e.old_id = old;
	e.new_id = LRG_VOXEL_AIR;
	g_array_append_val(edits, e);
	craft_region_apply_edits(self, region, edits, 0.0);
	/* a coal seam's gas (0.94) */
	craft_gases_dug(self, region, x, y, z, old, s);
	return;

refuse:
	s->digging = FALSE;
	s->dig_done = FALSE;
	correct_block(region, s, x, y, z);
}

static void
handle_place(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z,
	guint16          id
){
	guint16 old;
	g_autoptr(GArray) edits = NULL;
	CraftBlockEdit e;
	gdouble carried = -1.0;   /* a carried device's charge, 0..1; -1: none or full (creative) */
	guint32 placed_data = 0;  /* the stack's data: a computer's id (0.39) */
	guint16 laid = craft_parts_laid(self->parts, id);   /* the block for this cell: a bed's foot */
	guint against = (s->against > 0) ? s->against - 1u : CRAFT_BLOCKS_AGAINST_NOTHING;
	guint16 laid_state = 0;

	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || id == LRG_VOXEL_AIR ||
	    id >= lrg_voxel_block_registry_get_count(self->registry) ||
	    !in_reach(s, x + 0.5, y + 0.5, z + 0.5, CRAFT_REACH + 1.5) || !block_loaded(region, x, y, z) ||
	    y < self->level->min_y || y > self->level->max_y)
		goto refuse;
	/* someone else's claim (0.43), someone else's hideout (0.59) */
	if (!craft_claims_check(self, s, x, y, z, CRAFT_CLAIM_ACTION_BUILD) || !craft_hideout_may_build(self, s, x, z) ||
	    !craft_hideout_may_place(self, s, x, y, z, id))
		goto refuse;
	/* the world mode (0.54) */
	if (!craft_server_mode_can_build(self, region, s, x, y, z, id, TRUE))
		goto refuse;
	/* survival places what the hand holds */
	if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, s->selected);
		const CraftItemDef *def;

		if (craft_item_stack_is_empty(st) || craft_item_registry_for_block(self->items, id) != st->item)
			goto refuse;
		placed_data = st->data;
		/* a carried work light (0.33) keeps its charge: its wear is how
		 * much it has used of its durability */
		def = craft_item_registry_get(self->items, st->item);
		if (def != NULL && def->kind != CRAFT_ITEM_KIND_TOOL && def->durability > 0)
			carried = 1.0 - (gdouble)MIN(st->damage, def->durability) / (gdouble)def->durability;
	}
	old = lrg_voxel_world_get_voxel(region->world, x, y, z);
	if (!craft_blocks_is_replaceable(self->registry, old))
		goto refuse;
	if (lrg_voxel_block_registry_is_collidable(self->registry, id) && overlaps_any_player(region, x, y, z))
		goto refuse;
	/* plants need ground */
	if (!craft_nature_can_place(self, region, x, y, z, id))
		goto refuse;
	/* a fridge or a door is two high: room for all of it, or none */
	if (craft_parts_upper(self->parts, id) != LRG_VOXEL_AIR && craft_parts_whole(self->parts, id) == id)
	{
		guint high = craft_parts_height(self->parts, id);
		gboolean free_above = craft_parts_has_room(self, region, x, y, z, id);
		guint up;

		for (up = 1; up < high; up++)
			free_above = free_above && (!lrg_voxel_block_registry_is_collidable(self->registry, craft_parts_upper(self->parts, id)) ||
			                            !overlaps_any_player(region, x, y + (gint)up, z));
		if (!free_above)
		{
			g_autofree gchar *line = g_strdup_printf("That is %s blocks high: it needs more room above.", high > 2 ? "three" : "two");

			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
			goto refuse;
		}
		for (up = 1; up < high; up++)
			if (!craft_claims_check(self, s, x, y + (gint)up, z, CRAFT_CLAIM_ACTION_BUILD) ||
			    !craft_server_mode_can_build(self, region, s, x, y + (gint)up, z, id, TRUE))
				goto refuse;
	}
	/* a bed is two long: its head behind the foot, as the placer looks */
	else if (laid != id)
	{
		gint dx;
		gint dz;

		craft_parts_head_of(self->parts, laid, craft_blocks_placed_state(self->registry, laid, s->yaw), &dx, &dz);
		if (!block_loaded(region, x + dx, y, z + dz) || overlaps_any_player(region, x + dx, y, z + dz) ||
		    !craft_blocks_is_replaceable(self->registry, lrg_voxel_world_get_voxel(region->world, x + dx, y, z + dz)))
		{
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "A bed is two blocks long: it needs more room behind."));
			goto refuse;
		}
		if (!craft_claims_check(self, s, x + dx, y, z + dz, CRAFT_CLAIM_ACTION_BUILD) ||
		    !craft_hideout_may_build(self, s, x + dx, z + dz) ||
		    !craft_server_mode_can_build(self, region, s, x + dx, y, z + dz, id, TRUE))
			goto refuse;
	}
	/* (0.120) a wrecked car (creative) is four long and two wide, its front
	 * to whoever places it; a part of one alone is no block */
	else if (craft_wreck_is_part(&self->wreck, id))
		goto refuse;
	else if (craft_wreck_is_look(&self->wreck, id))
	{
		guint16 lies = craft_blocks_placed_state(self->registry, id, s->yaw);
		CraftWreckCell cells[CRAFT_WRECK_CELLS];
		guint i;

		craft_wreck_lay(&self->wreck, id, lies >> CRAFT_BLOCK_STATE_FACING_SHIFT, 0, cells);
		for (i = 1; i < CRAFT_WRECK_CELLS; i++)
			if (overlaps_any_player(region, x + cells[i].dx, y + cells[i].dy, z + cells[i].dz))
				break;
		if (i < CRAFT_WRECK_CELLS || !craft_wrecks_has_room(self, region, x, y, z, id, lies))
		{
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
			                                              "A car is four blocks long and two wide: it needs more room behind."));
			goto refuse;
		}
		for (i = 1; i < CRAFT_WRECK_CELLS; i++)
			if (!craft_claims_check(self, s, x + cells[i].dx, y + cells[i].dy, z + cells[i].dz, CRAFT_CLAIM_ACTION_BUILD) ||
			    !craft_hideout_may_build(self, s, x + cells[i].dx, z + cells[i].dz) ||
			    !craft_server_mode_can_build(self, region, s, x + cells[i].dx, y + cells[i].dy, z + cells[i].dz, id, TRUE))
				goto refuse;
	}
	/* half a bed alone is no block anyone may place */
	else if (craft_parts_is_bed(self->parts, id))
		goto refuse;
	/* the top half alone is no block anyone may place */
	else if (craft_parts_lower(self->parts, id) != LRG_VOXEL_AIR ||
	         g_str_has_suffix(lrg_voxel_block_registry_get_name(self->registry, id), "_upper"))
		goto refuse;
	/* Fix: CWE-770 the global networks are capped: no more pipeline, line or device blocks once full */
	if (!craft_net_has_room(self, lrg_voxel_block_registry_get_name(self->registry, id)))
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
		                                              "The server's pipelines and transmission lines are full."));
		goto refuse;
	}
	/* a player may own only so many chunk loaders (operators any number) */
	if (g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, id), "chunk_loader") == 0 && !s->op &&
	    craft_net_owner_loaders(self, s->name) >= (guint)craft_config_get_int(self->config, "server.gameplay.chunk_loaders_per_player"))
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
		                                              "You have as many chunk loaders as this server allows."));
		goto refuse;
	}
	/* and so many site controllers (0.83) */
	if (g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, id), "site_controller") == 0 && !s->op &&
	    craft_compute_owner_sites(self, s->name) >= (guint)craft_config_get_int(self->config, "server.compute.sites_per_player"))
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "You run as many datacenters as this server allows."));
		goto refuse;
	}
	/* (0.126) a lever on a wall, a piston that points up: another block, when
	 * there is a wall indeed */
	{
		static const gint side[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };

		if (against < 6 && (!block_loaded(region, x + side[against][0], y + side[against][1], z + side[against][2]) ||
		                    !lrg_voxel_block_registry_is_collidable(self->registry,
		                                                            lrg_voxel_world_get_voxel(region->world, x + side[against][0], y + side[against][1], z + side[against][2]))))
			against = CRAFT_BLOCKS_AGAINST_NOTHING;
		if (laid == id)
			laid = craft_blocks_laid_as(self->registry, id, against, s->yaw, s->pitch, &laid_state);
	}
	lrg_voxel_world_set_voxel(region->world, x, y, z, laid);
	/* a facing block (furnace, chest, machines) faces whoever placed it;
	 * the edit broadcast below carries the state */
	{
		guint16 state = (laid_state != 0) ? laid_state : craft_blocks_placed_state(self->registry, laid, s->yaw);

		if (state != 0)
			lrg_voxel_world_set_state(region->world, x, y, z, state);
	}
	if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
		take_held(s, 1);
	edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	e.x = x;
	e.y = y;
	e.z = z;
	e.old_id = old;
	e.new_id = laid;
	g_array_append_val(edits, e);
	/* the global network learns who owns a chunk loader */
	craft_net_set_placer(s->name);
	craft_region_apply_edits(self, region, edits, 0.0);
	craft_net_set_placer(NULL);
	craft_parts_stand(self, region, x, y, z);
	craft_wrecks_stand(self, region, x, y, z);
	/* the device made for it takes the charge it was carried with */
	if (carried >= 0.0)
	{
		CraftBlockEntity *be = craft_region_ensure_block_entity(self, region, x, y, z);

		if (be != NULL && CRAFT_IS_POWER_UNIT(be))
			craft_power_unit_set_charge(CRAFT_POWER_UNIT(be), carried);
	}
	/* a robot dock serves its placer's robots (0.40) */
	{
		CraftBlockEntity *be = craft_region_block_entity_at(region, x, y, z);

		if (be != NULL && CRAFT_IS_ROBOT_DOCK(be))
			craft_robot_dock_set_owner(CRAFT_ROBOT_DOCK(be), s->name);
		/* whose it is (0.44): research desks, machines making only what is researched */
		if (be == NULL)
			be = craft_region_ensure_block_entity(self, region, x, y, z);
		if (be != NULL)
			craft_block_entity_set_owner(be, s->name);
		/* counted at once, not when it first ticks (0.84) */
		if (be != NULL && CRAFT_IS_SITE_CONTROLLER(be))
			craft_compute_site_placed(self, craft_block_key(x, y, z), s->name, s->op);
	}
	craft_progression_stat(self, s->name, "placed", 1);
	craft_guide_event(self, s, CRAFT_GUIDE_GOAL_PLACE, lrg_voxel_block_registry_get_name(self->registry, id), 1);
	craft_guide_own_place(self, s, lrg_voxel_block_registry_get_name(self->registry, id), x, y, z);
	/* a base core, an outpost core or an expansion: the placer's zones (0.59) */
	craft_hideout_block_changed(self, s, x, y, z, old, id);
	/* a computer picked up with its id gets it (and its files) back (0.39) */
	if (placed_data != 0)
	{
		CraftBlockEntity *be = craft_region_block_entity_at(region, x, y, z);

		if (be != NULL && CRAFT_IS_COMPUTER(be))
			craft_region_adopt_computer_id(self, region, CRAFT_COMPUTER(be), placed_data);
	}
	return;

refuse:
	correct_block(region, s, x, y, z);
	/* the client foresaw the top half too */
	{
		gint up;

		for (up = 1; up < (gint)craft_parts_height(self->parts, id) && y + up <= self->level->max_y; up++)
			correct_block(region, s, x, y + up, z);
	}
	if (laid != id)
	{
		gint dx;
		gint dz;

		craft_parts_head_of(self->parts, laid, craft_blocks_placed_state(self->registry, laid, s->yaw), &dx, &dz);
		correct_block(region, s, x + dx, y, z + dz);
	}
	s->inv_dirty = TRUE;
}

static void
handle_use_block(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z
){
	guint16 id;
	const gchar *name;
	const CraftItemDef *held = held_def(self, s);

	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || !block_loaded(region, x, y, z) ||
	    !in_reach(s, x + 0.5, y + 0.5, z + 0.5, CRAFT_REACH + 1.5))
		return;
	/* used by its top half: what it holds is in the lower one */
	y = craft_parts_main_y(self, region, x, y, z);
	/* (0.120) a wrecked car's boot, by any cell at its back */
	craft_wrecks_main(self, region, &x, &y, &z);
	/* the Cinder Colossus's altar (0.44) */
	if (craft_endgame_use_altar(self, region, s, x, y, z))
		return;
	/* a claim stake (0.43) marks a corner wherever it is used */
	if (held != NULL && g_strcmp0(held->name, "claim_stake") == 0)
	{
		craft_claims_use_stake(self, s, x, z);
		return;
	}
	/* a launch pad by any of its nine */
	craft_launch_pad_middle(self, region, &x, y, &z);
	/* in someone else's claim: a block with a window (a container, a
	 * machine, a computer) needs the container role, anything else (farming,
	 * beds, doors, wiring) a member's */
	/* (0.78) a shop's machine and a job board are for everyone */
	name = lrg_voxel_block_registry_get_name(self->registry, lrg_voxel_world_get_voxel(region->world, x, y, z));
	if (g_strcmp0(name, "job_board") == 0)
	{
		s->board_open = TRUE;
		return;
	}
	if (g_strcmp0(name, "vending_machine") != 0 && g_strcmp0(name, "exchange_terminal") != 0 &&
	    !craft_claims_check(self, s, x, y, z,
	                        craft_region_block_entity_at(region, x, y, z) != NULL ? CRAFT_CLAIM_ACTION_USE : CRAFT_CLAIM_ACTION_BUILD))
		return;
	craft_guide_event(self, s, CRAFT_GUIDE_GOAL_USE,
	                  lrg_voxel_block_registry_get_name(self->registry,
	                                                    craft_parts_whole(self->parts, lrg_voxel_world_get_voxel(region->world, x, y, z))), 1);
	/* (theirs, or one they may use: a party's) */
	craft_guide_own_place(self, s, name, x, y, z);
	/* what they open in a place they rent is theirs when the lease ends */
	if (craft_region_block_entity_at(region, x, y, z) != NULL)
		craft_rent_note_box(self, x, y, z);
	/* farming, beds and loot chests first (a loot chest becomes a chest) */
	if (craft_nature_use_block(self, region, s, x, y, z, held))
		return;
	id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	name = lrg_voxel_block_registry_get_name(self->registry, id);
	/* the toolbox by a hidden car is never empty for good (0.124) */
	if (g_strcmp0(name, "toolbox") == 0)
		craft_train_sites_restock(self, region, s, x, y, z);

	/* a portal igniter on a portal frame */
	if (craft_portals_ignite(self, region, s, x, y, z))
		return;

	/* a fence post ties the animals leashed to this player (0.42) */
	if (craft_animals_tie(self, region, s, x, y, z) > 0)
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "Tied to the post."));
		return;
	}

	/* a wire spool on utility poles (0.36): the first pole, then the second
	 * strings a span between them (a spool a span in survival) */
	if (held != NULL && g_strcmp0(held->name, "wire_spool") == 0 && g_strcmp0(name, "utility_pole") == 0)
	{
		gint here[3] = { x, y, z };
		const gchar *why = NULL;

		if (!s->wire_started || (s->wire_from[0] == x && s->wire_from[1] == y && s->wire_from[2] == z))
		{
			memcpy(s->wire_from, here, sizeof(here));
			s->wire_started = TRUE;
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
			                                              "Wire from this pole: now use a pole within 16 blocks."));
			return;
		}
		s->wire_started = FALSE;
		if (!craft_net_add_span(self, s->wire_from, here, &why))
		{
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", why));
			return;
		}
		if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
		{
			take_held(s, 1);
			s->inv_dirty = TRUE;
		}
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "Wired."));
		return;
	}

	/* a monitor (0.39): an advanced one's screen tells its computers where it was
	 * touched; neither has a window */
	if (g_strcmp0(name, "monitor") == 0 || g_strcmp0(name, "advanced_monitor") == 0)
	{
		CraftBlockEntity *m = craft_region_ensure_block_entity(self, region, x, y, z);
		gdouble yaw = s->yaw * G_PI / 180.0;
		gdouble pitch = s->pitch * G_PI / 180.0;
		gdouble eye[3] = { s->pos[0], s->pos[1] + EYE_HEIGHT, s->pos[2] };
		gdouble dir[3] = { -sin(yaw) * cos(pitch), sin(pitch), -cos(yaw) * cos(pitch) };

		if (m != NULL && CRAFT_IS_MONITOR(m))
			craft_monitor_touch(CRAFT_MONITOR(m), region, eye, dir);
		return;
	}

	/* (0.97) the core tells what it guards */
	if (g_strcmp0(name, "base_core") == 0)
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
		                                              "A hideout's core: nothing attacks or appears around it. A hideout expansion beside it makes that larger."));
		return;
	}
	/* (0.97) a bank terminal, and one's own vending machine */
	if (g_strcmp0(name, "bank_terminal") == 0)
	{
		craft_economy_bank_menu(self, s);
		return;
	}
	if (g_strcmp0(name, "vending_machine") == 0 && craft_economy_vending_own(self, s, craft_region_block_entity_at(region, x, y, z)))
		return;
	/* a lever, a button, a gate to set (0.124) */
	if (craft_gplstone_use(self, region, s, x, y, z))
		return;
	/* a points lever (0.48) */
	if (craft_railway_use_block(self, region, s, name, x, y, z))
		return;
	/* the return capsule on the Moon (0.52) */
	if (craft_space_use_block(self, region, s, name))
		return;
	/* a page of the lost base's log (0.80) */
	if (craft_mars_base_use_block(self, region, s, name, x, y, z))
		return;
	/* the ship to Mars (0.79) */
	if (craft_ships_use_block(self, region, s, name, x, y, z))
		return;
	/* a canister or a jerry can is filled at a fuel pump, a tank or a refinery (0.97) */
	if ((g_strcmp0(name, "fuel_pump") == 0 || g_strcmp0(name, "tank") == 0 || g_strcmp0(name, "refinery") == 0) && craft_vehicles_fill_can(self, region, s, x, y, z))
		return;
	/* a fuel pump fills the player's vehicle (or one near the pump) when it can */
	if (g_strcmp0(name, "fuel_pump") == 0 && held == NULL && craft_vehicles_use_pump(self, region, s, x, y, z))
		return;

	/* electricity: a multimeter reads a network, a wrench sets a device,
	 * an empty hand flips a switch or resets a breaker */
	if (craft_power_is_power_block(self, id))
	{
		g_autofree gchar *line = NULL;
		CraftBlockEntity *pbe = NULL;

		if (held != NULL && g_strcmp0(held->name, "multimeter") == 0)
		{
			line = craft_power_describe_at(self, region, x, y, z);
			if (line == NULL)
				line = g_strdup("Not on a network: no wire touches it here.");
		}
		else
		{
			pbe = craft_region_ensure_block_entity(self, region, x, y, z);
			if (pbe != NULL && CRAFT_IS_POWER_DEVICE(pbe))
			{
				if (held != NULL && g_strcmp0(held->name, "wrench") == 0)
				{
					line = craft_power_device_configure(CRAFT_POWER_DEVICE(pbe));
					if (line == NULL)
						line = g_strdup("Nothing to set on this.");
				}
				/* (0.97) a switch flips and a breaker resets whatever one holds */
				else if (held == NULL || g_strcmp0(name, "power_switch") == 0 || g_strcmp0(name, "breaker") == 0)
					line = craft_power_device_toggle(CRAFT_POWER_DEVICE(pbe));
			}
		}
		if (line != NULL)
		{
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
			return;
		}
	}

	if (g_strcmp0(name, "crafting_table") == 0)
	{
		craft_player_return_grid(self, region, s);
		s->grid_size = 3;
		s->inv_dirty = TRUE;
	}
	else if (g_strcmp0(name, "tnt") == 0 &&
	         (s->mode == CRAFT_GAME_MODE_CREATIVE || (held != NULL && g_strcmp0(held->name, "flint_and_steel") == 0)))
	{
		g_autoptr(CraftEntity) tnt = craft_primed_tnt_new(80);
		g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
		CraftBlockEdit e = { x, y, z, id, LRG_VOXEL_AIR };

		lrg_voxel_world_set_voxel(region->world, x, y, z, LRG_VOXEL_AIR);
		g_array_append_val(edits, e);
		craft_region_apply_edits(self, region, edits, 0.0);
		craft_entity_set_position(tnt, x + 0.5, y, z + 0.5);
		craft_entity_set_velocity(tnt, 0.0, 2.0, 0.0);
		craft_region_spawn(self, region, tnt);
		wear_held(self, s);
	}
	else if (g_strcmp0(name, "computer") == 0 && !self->computers_enabled)
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "Computers are turned off on this server."));
	}
	else if (craft_region_ensure_block_entity(self, region, x, y, z) != NULL)
	{
		craft_player_open_block(self, region, s, x, y, z);
	}
}

/**
 * craft_player_open_block: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @x: block X of a block with an entity (made here when it has none yet)
 * @y: block Y
 * @z: block Z
 *
 * Opens a block's window: a chest, furnace, machine, computer or trade
 * stall.  Reach is the caller's to check.
 */
void
craft_player_open_block(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z
){
	CraftBlockEntity *be = craft_region_ensure_block_entity(self, region, x, y, z);

	if (be == NULL)
		return;
	/* Fix: CWE-862 / CWE-639 — a window in someone else's hideout (a stash, workbench, scav box, chest) is not
	 * for a stranger to open: the owner and whom they trust only */
	if (!craft_hideout_may_build(self, s, x, z))
		return;
	/* a computer starts when someone sits down at it */
	if (CRAFT_IS_COMPUTER(be))
		craft_computer_turn_on(CRAFT_COMPUTER(be));
	/* its window replaces the crafting grid */
	craft_player_return_grid(self, region, s);
	s->container_open = TRUE;
	s->container_vehicle = 0;
	s->container[0] = x;
	s->container[1] = y;
	s->container[2] = z;
	craft_player_send_container(self, region, s);
}

/**
 * craft_player_use_block: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Uses a block as a right click would (the `/use` command; reach is
 * checked by the caller, not here).
 */
void
craft_player_use_block(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z
){
	gdouble keep[3] = { s->pos[0], s->pos[1], s->pos[2] };

	/* handle_use_block checks reach from the player: stand next to the block for it */
	s->pos[0] = x + 0.5;
	s->pos[1] = y;
	s->pos[2] = z + 0.5;
	handle_use_block(self, region, s, x, y, z);
	s->pos[0] = keep[0];
	s->pos[1] = keep[1];
	s->pos[2] = keep[2];
}

/**
 * craft_player_send_container: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player with a container window open
 *
 * Sends the open container's slots and progress.
 */
void
craft_player_send_container(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftBlockEntity *be;
	CraftInventory *inv;

	(void)self;
	s->container_dirty = FALSE;
	be = craft_session_container(region, s);
	if (be == NULL)
		return;
	/* a trade stall (0.37): its offers are its slots, worked out now */
	if (CRAFT_IS_TRADE_STALL(be))
	{
		craft_trade_prepare(self, region, CRAFT_TRADE_STALL(be));
		craft_session_send(s, craft_packet_new(CRAFT_PACKET_CONTAINER,
		                                       g_variant_new("(s@a(qqqu)@a{sv})", craft_block_entity_get_kind(be),
		                                                     craft_trade_stall_slots(CRAFT_TRADE_STALL(be)),
		                                                     craft_block_entity_describe(be))));
		return;
	}
	/* a router (0.84): its rules and peers are for its owner's eyes */
	if (CRAFT_IS_NET_DEVICE(be))
	{
		gint at[3];

		craft_block_entity_get_position(be, &at[0], &at[1], &at[2]);
		craft_session_send(s, craft_packet_new(CRAFT_PACKET_CONTAINER,
		                                       g_variant_new("(s@a(qqqu)@a{sv})", craft_block_entity_get_kind(be),
		                                                     g_variant_new_array(G_VARIANT_TYPE(CRAFT_ITEM_STACK_VARIANT), NULL, 0),
		                                                     craft_internet_window(self, craft_block_key(at[0], at[1], at[2]), s->name, s->op))));
		return;
	}
	inv = craft_block_entity_get_inventory(be);
	/* (0.96) a body says whose it was */
	if (s->container_vehicle != 0 && be == craft_bodies_container(region, s->container_vehicle))
	{
		CraftBody *body = CRAFT_BODY(craft_region_find_entity(region, s->container_vehicle));
		const gchar *owner = craft_body_get_owner(body);
		g_autofree gchar *title = (g_strcmp0(owner, s->name) == 0) ? g_strdup("Your body")
		                          : g_strdup_printf("%s (dead)", (owner != NULL && *owner != '\0') ? owner : "Somebody");
		GVariantDict props;

		g_variant_dict_init(&props, NULL);
		g_variant_dict_insert(&props, "title", "s", title);
		craft_session_send(s, craft_packet_new(CRAFT_PACKET_CONTAINER,
		                                       g_variant_new("(s@a(qqqu)@a{sv})", craft_block_entity_get_kind(be),
		                                                     craft_inventory_to_variant(inv), g_variant_dict_end(&props))));
		return;
	}
	/* a vehicle's load is that vehicle's */
	if (s->container_vehicle != 0 && inv != NULL)
	{
		CraftEntity *e = craft_region_find_entity(region, s->container_vehicle);
		g_autofree gchar *title = (e != NULL && CRAFT_IS_VEHICLE(e)) ? g_strdup_printf("%s: cargo", craft_vehicle_get_spec(CRAFT_VEHICLE(e))->label) : NULL;
		GVariantDict props;

		if (title != NULL)
		{
			g_variant_dict_init(&props, NULL);
			g_variant_dict_insert(&props, "title", "s", title);
			craft_session_send(s, craft_packet_new(CRAFT_PACKET_CONTAINER,
			                                       g_variant_new("(s@a(qqqu)@a{sv})", craft_block_entity_get_kind(be),
			                                                     craft_inventory_to_variant(inv), g_variant_dict_end(&props))));
			return;
		}
	}
	/* (0.97) a locker, a fridge or a shelf is called what it is, not a chest */
	if (s->container_vehicle == 0 && inv != NULL && g_strcmp0(craft_block_entity_get_kind(be), "chest") == 0)
	{
		guint16 id = lrg_voxel_world_get_voxel(region->world, s->container[0], s->container[1], s->container[2]);
		g_autofree gchar *title = craft_recipe_humanize(lrg_voxel_block_registry_get_name(self->registry, id));
		GVariantDict props;

		g_variant_dict_init(&props, NULL);
		g_variant_dict_insert(&props, "title", "s", *title != '\0' ? title : "Chest");
		craft_session_send(s, craft_packet_new(CRAFT_PACKET_CONTAINER,
		                                       g_variant_new("(s@a(qqqu)@a{sv})", craft_block_entity_get_kind(be),
		                                                     craft_inventory_to_variant(inv), g_variant_dict_end(&props))));
		return;
	}
	craft_session_send(s, craft_packet_new(CRAFT_PACKET_CONTAINER,
	                                       g_variant_new("(s@a(qqqu)@a{sv})", craft_block_entity_get_kind(be),
	                                                     inv != NULL ? craft_inventory_to_variant(inv)
	                                                                 : g_variant_new_array(G_VARIANT_TYPE(CRAFT_ITEM_STACK_VARIANT), NULL, 0),
	                                                     craft_block_entity_describe(be))));
}

/*
 * craft_player_insert_into: (skip)
 *
 * Moves as much of @st as the container takes into it: onto stacks of
 * the same item first, then into empty slots, only slots that accept it.
 * @st keeps what did not fit.  (Shared with the grid inventory's shift
 * moves, which must obey the same slot rules.)
 */
void
craft_player_insert_into(
	CraftServer      *self,
	CraftBlockEntity *be,
	CraftItemStack   *st
){
	CraftInventory *inv = craft_block_entity_get_inventory(be);
	const CraftItemDef *def = craft_item_registry_get(self->items, st->item);
	guint limit = (def != NULL) ? def->max_stack : 64;
	guint pass;
	guint i;

	for (pass = 0; pass < 2 && st->count > 0; pass++)
	{
		for (i = 0; i < craft_inventory_get_size(inv) && st->count > 0; i++)
		{
			CraftItemStack slot = *craft_inventory_get(inv, i);
			guint room;

			if (!craft_block_entity_accepts(be, i, st->item))
				continue;
			if (pass == 0 && (craft_item_stack_is_empty(&slot) || !craft_item_stack_can_merge(&slot, st)))
				continue;
			if (pass == 1 && !craft_item_stack_is_empty(&slot))
				continue;
			if (pass == 1)
			{
				slot = *st;
				slot.count = 0;
			}
			room = limit - MIN(limit, slot.count);
			room = MIN(room, st->count);
			if (room == 0)
				continue;
			slot.count = (guint16)(slot.count + room);
			st->count = (guint16)(st->count - room);
			craft_inventory_set(inv, i, &slot);
		}
	}
	if (st->count == 0)
		craft_item_stack_clear(st);
}

static gint armour_slot_of (CraftServer *self, const CraftItemStack *st);

/*
 * container_click:
 *
 * A click on a slot of the open container.  A slot that does not take
 * the cursor's item (a furnace's output, a non-fuel on the fuel slot)
 * still lets matching items be picked up onto the cursor.  Shift moves
 * the stack into the player's inventory.
 */
static void
container_click(
	CraftServer      *self,
	CraftTickRegion  *region,
	CraftSession     *s,
	guint             slot,
	CraftClickButton  button
){
	CraftBlockEntity *be = craft_session_container(region, s);
	CraftInventory *inv = (be != NULL) ? craft_block_entity_get_inventory(be) : NULL;
	CraftItemStack st = { 0, 0, 0, 0 };

	/* a trade stall (0.37): a click trades */
	if (be != NULL && CRAFT_IS_TRADE_STALL(be))
	{
		craft_trade_click(self, region, s, CRAFT_TRADE_STALL(be), slot, button == CRAFT_CLICK_SHIFT);
		return;
	}
	if (inv == NULL || slot >= craft_inventory_get_size(inv))
		return;
	st = *craft_inventory_get(inv, slot);
	/* (0.97) a body and who loots it are in two files */
	if (s->container_vehicle != 0)
		s->ground_moved = TRUE;
	/* (0.77) out of a townsman's cupboard: someone may be looking */
	if (s->container_vehicle == 0 && !craft_item_stack_is_empty(&st) && (button == CRAFT_CLICK_SHIFT || craft_item_stack_is_empty(&s->cursor)))
		craft_residents_took(self, region, s, s->container[0], s->container[1], s->container[2]);
	if (button == CRAFT_CLICK_SHIFT)
	{
		guint left;

		if (craft_item_stack_is_empty(&st))
			return;
		/* (0.97) a bag goes on the back that has none: it is the room for the rest */
		if (st.count == 1 && craft_grid_inv_put_on_stack(self, s, &st))
		{
			craft_inventory_set(inv, slot, NULL);
			s->container_dirty = TRUE;
			return;
		}
		/* what a grid player can wear goes on when nothing is worn there (0.97
		 * for want of room only; 0.119 in any case: a hat lay in the pocket) */
		if (s->grid_on)
		{
			gint where = armour_slot_of(self, &st);

			if (where >= 0 && where != CRAFT_ARMOUR_OFFHAND && st.count == 1 &&
			    craft_item_stack_is_empty(craft_inventory_get(s->armour, (guint)where)))
			{
				craft_inventory_set(s->armour, (guint)where, &st);
				craft_inventory_set(inv, slot, NULL);
				s->inv_dirty = TRUE;
				s->container_dirty = TRUE;
				return;
			}
		}
		/* (0.97) what there is no room for stays where it is: it used to fall at
		 * their feet */
		if (!craft_grid_inv_has_room(self, s, &st))
		{
			/* (and a better weapon than the one at hand is swapped for it) */
			if ((s->container_vehicle != 0 || g_strcmp0(craft_block_entity_get_kind(be), "chest") == 0) &&
			    craft_grid_inv_swap_melee(self, s, inv, slot))
			{
				s->container_dirty = TRUE;
				return;
			}
			/* (0.128) what stays is told by name, all of it at once: "the rest"
			 * was the battery somebody looked for in five hundred boxes */
			if (s->left_n < G_N_ELEMENTS(s->left_items))
				s->left_items[s->left_n] = st.item;
			s->left_n++;
			return;
		}
		left = craft_inventory_add(s->inventory, &st);
		/* (each of several has its place before the next one looks for one) */
		if (s->grid_on)
			craft_grid_inv_reconcile(self, region, s);
		st.count = (guint16)left;
		if (left == 0)
			craft_item_stack_clear(&st);
		craft_inventory_set(inv, slot, &st);
	}
	else if (craft_item_stack_is_empty(&s->cursor) || craft_block_entity_accepts(be, slot, s->cursor.item))
	{
		craft_inventory_click(inv, slot, button, &s->cursor);
	}
	else if (!craft_item_stack_is_empty(&st) && craft_item_stack_can_merge(&st, &s->cursor))
	{
		const CraftItemDef *def = craft_item_registry_get(self->items, st.item);
		guint limit = (def != NULL) ? def->max_stack : 64;
		guint moved = MIN((guint)st.count, limit - MIN(limit, (guint)s->cursor.count));

		s->cursor.count = (guint16)(s->cursor.count + moved);
		st.count = (guint16)(st.count - moved);
		if (st.count == 0)
			craft_item_stack_clear(&st);
		craft_inventory_set(inv, slot, &st);
	}
	s->container_dirty = TRUE;
}

/* ── the prospector ──────────────────────────────────────────────────── */

#define PROSPECT_RANGE (96)
#define PROSPECT_NEAR  (56)      /* blocks around in which it finds what lies in the ground of other worlds */
#define PROSPECT_DEEP  (40)      /* and downwards */
#define PROSPECT_MOON  (20)      /* the same on the Moon, where it all lies in the ground's top layers */

/* which way (@dx, @dz) is, in words */
static gchar *
compass_words(
	gint dx,
	gint dz
){
	const gchar *ns = (dz < -abs(dx) / 2) ? "north" : (dz > abs(dx) / 2) ? "south" : "";
	const gchar *ew = (dx > abs(dz) / 2) ? "east" : (dx < -abs(dz) / 2) ? "west" : "";

	return g_strdup_printf("%s%s%s", ns, (*ns != '\0' && *ew != '\0') ? "-" : "", ew);
}

/*
 * prospect_ground:
 *
 * Where oil never was (0.97) the prospector looks for what one needs there:
 * the nearest block of one of @names in the ground around, among the loaded
 * chunks of this region, down to @deep.  With a @step of two every second block
 * is looked at, which no pocket of many blocks slips through; what lies in one
 * layer or alone (the Moon's) needs one.  @name is what players read.
 */
static void
prospect_ground(
	CraftServer        *self,
	CraftTickRegion    *region,
	CraftSession       *s,
	const gchar        *name,
	const gchar *const *names,
	gint                deep,
	gint                step
){
	guint16 ids[4] = { 0 };
	gint at[3] = { (gint)floor(s->pos[0]), (gint)floor(s->pos[1]), (gint)floor(s->pos[2]) };
	gint low[3];
	gint high[3];
	gint best[3] = { 0, 0, 0 };
	gint nearest = PROSPECT_NEAR * PROSPECT_NEAR + 1;
	g_autofree gchar *line = NULL;
	guint n = 0;
	guint i;
	gint cx;
	gint cy;
	gint cz;

	for (i = 0; names[i] != NULL && n < G_N_ELEMENTS(ids); i++)
	{
		guint16 id = lrg_voxel_block_registry_lookup(self->registry, names[i]);

		if (id != LRG_VOXEL_AIR)
			ids[n++] = id;
	}
	low[0] = at[0] - PROSPECT_NEAR;
	high[0] = at[0] + PROSPECT_NEAR;
	low[1] = MAX(at[1] - deep, self->level->min_y);
	high[1] = at[1] + 2;
	low[2] = at[2] - PROSPECT_NEAR;
	high[2] = at[2] + PROSPECT_NEAR;
	for (cz = low[2] >> CRAFT_CHUNK_SHIFT; cz <= high[2] >> CRAFT_CHUNK_SHIFT; cz++)
		for (cx = low[0] >> CRAFT_CHUNK_SHIFT; cx <= high[0] >> CRAFT_CHUNK_SHIFT; cx++)
			for (cy = low[1] >> CRAFT_CHUNK_SHIFT; cy <= high[1] >> CRAFT_CHUNK_SHIFT; cy++)
			{
				LrgVoxelChunk *chunk = lrg_voxel_world_get_chunk(region->world, cx, cy, cz);
				gint x;
				gint y;
				gint z;

				if (chunk == NULL)
					continue;
				for (z = 0; z < CRAFT_CHUNK_SIZE; z += step)
					for (y = 0; y < CRAFT_CHUNK_SIZE; y += step)
					{
						gint dy = cy * CRAFT_CHUNK_SIZE + y - at[1];
						gint dz = cz * CRAFT_CHUNK_SIZE + z - at[2];

						/* (a whole row at a time is left out) */
						if (dy > 2 || dy < -deep || dy * dy + dz * dz >= nearest)
							continue;
						for (x = 0; x < CRAFT_CHUNK_SIZE; x += step)
						{
							gint dx = cx * CRAFT_CHUNK_SIZE + x - at[0];
							gint d = dx * dx + dy * dy + dz * dz;
							guint16 id;

							if (d >= nearest)
								continue;
							id = lrg_voxel_chunk_get(chunk, (guint)x, (guint)y, (guint)z);
							for (i = 0; i < n; i++)
								if (id == ids[i])
								{
									nearest = d;
									best[0] = dx;
									best[1] = dy;
									best[2] = dz;
								}
						}
					}
			}
	if (nearest > PROSPECT_NEAR * PROSPECT_NEAR)
		line = g_strdup_printf("No %s within %d blocks. Walk on and try again.", name, PROSPECT_NEAR);
	else
	{
		gint away = (gint)sqrt((gdouble)best[0] * best[0] + (gdouble)best[2] * best[2]);
		g_autofree gchar *way = compass_words(best[0], best[2]);
		g_autofree gchar *down = (best[1] < -1) ? g_strdup_printf("%d blocks down", -best[1]) : g_strdup("at your level");
		g_autofree gchar *side = (away < 2) ? g_strdup("right below you") : g_strdup_printf("%d blocks %s", away, way);
		g_autofree gchar *what = g_strdup(name);

		what[0] = g_ascii_toupper(what[0]);
		line = g_strdup_printf("%s %s, %s.", what, side, down);
	}
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
}

/* the prospector in a world without oil: what it finds there */
static void
prospect_elsewhere(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftDimension   where
){
	static const gchar *const mars_ice[] = { "mars_ice", "mars_deep_ice", NULL };
	static const gchar *const moon_ice[] = { "lunar_ice", NULL };
	static const gchar *const helium[] = { "helium3_regolith", NULL };

	if (where == CRAFT_DIMENSION_MARS)
		prospect_ground(self, region, s, "ice", mars_ice, PROSPECT_DEEP, 2);
	else if (where == CRAFT_DIMENSION_MOON)
	{
		prospect_ground(self, region, s, "ice", moon_ice, PROSPECT_MOON, 1);
		prospect_ground(self, region, s, "helium-3", helium, PROSPECT_MOON, 1);
	}
	else
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "There is no oil in this world."));
}

/*
 * use_prospector:
 *
 * Reports the nearest oil reservoir within PROSPECT_RANGE blocks: its
 * direction and distance, depth, grade, size and how much is left; and,
 * since 0.26, whether the ground below is a shale play (tight oil and gas
 * that only a fracking rig gets out).  In other worlds: prospect_elsewhere().
 *
 * Returns: whether the held item was a prospector
 */
static gboolean
use_prospector(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	const CraftItemDef *def = held_def(self, s);
	CraftOilReservoir r;
	gint x = (gint)floor(s->pos[0]);
	gint z = (gint)floor(s->pos[2]);
	/* a geology survey (0.83) sees further */
	gint range = (gint)(PROSPECT_RANGE * (1.0 + craft_compute_bonus(self, s->name, "geology")));
	g_autofree gchar *line = NULL;

	if (def == NULL || g_strcmp0(def->name, "prospector") != 0 || s->dead)
		return FALSE;
	if (craft_dimension_at(s->pos[0], s->pos[2]) != CRAFT_DIMENSION_OVERWORLD)
	{
		/* Fix: CWE-400 - a look through the ground is some hundred thousand blocks:
		 * once a second for each player, however fast they click */
		if (region->ticks >= s->prospect_tick || s->prospect_tick > region->ticks + self->tick_rate)
		{
			s->prospect_tick = region->ticks + self->tick_rate;
			prospect_elsewhere(self, region, s, craft_dimension_at(s->pos[0], s->pos[2]));
		}
		return TRUE;
	}
	if (craft_oil_reservoir_under(self->level->seed, x, z, self->level->min_y, &r))
	{
		line = g_strdup_printf("Oil right below: %s crude, %d blocks down, about %" G_GUINT64_FORMAT " buckets.",
		                       craft_oil_grade_to_string(r.grade), (gint)floor(s->pos[1]) - r.center[1], r.volume / 1000);
		craft_guide_oil_found(self, s, r.center[0], r.center[2]);
	}
	else if (craft_oil_reservoir_nearest(self->level->seed, x, z, range, self->level->min_y, &r))
	{
		gint dx = r.center[0] - x;
		gint dz = r.center[2] - z;
		g_autofree gchar *way = compass_words(dx, dz);

		craft_guide_oil_found(self, s, r.center[0], r.center[2]);
		line = g_strdup_printf("Oil %d blocks %s: %s crude, %d blocks down, about %" G_GUINT64_FORMAT " buckets.",
		                       (gint)sqrt((gdouble)dx * dx + (gdouble)dz * dz), way, craft_oil_grade_to_string(r.grade), (gint)floor(s->pos[1]) - r.center[1], r.volume / 1000);
	}
	else
	{
		line = g_strdup_printf("No oil within %d blocks.", range);
	}
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	{
		CraftShalePlay play;

		if (craft_shale_play_under(self->level->seed, x, z, self->level->min_y, &play))
		{
			g_autofree gchar *shale = g_strdup_printf("Shale below: a %d-block layer %d blocks down, about %.0f mB of oil "
			                                          "and %.0f mB of gas per block of rock; it needs a fracking rig.",
			                                          play.thickness, (gint)floor(s->pos[1]) - play.center[1],
			                                          play.richness, play.richness * play.gas_ratio);

			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", shale));
		}
	}
	return TRUE;
}

/* ── buckets ─────────────────────────────────────────────────────────── */

/*
 * use_bucket:
 *
 * An empty bucket scoops 1000 mB of the first fluid along the player's
 * view (from the cell hit and, when it holds less, the cells of that
 * fluid around it); a full one pours 1000 mB into the cell before the
 * first solid block (or into fluid of its kind there).  The server traces
 * the view itself: the client's ray passes through fluids, which do not
 * collide.  Nothing is used up when there is not enough to scoop or
 * nowhere to pour.
 *
 * Returns: whether the held item was a bucket (the use is consumed)
 */
static gboolean
use_bucket(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	const CraftItemDef *def = held_def(self, s);
	guint16 pour;
	gdouble yaw = s->yaw * G_PI / 180.0;
	gdouble pitch = s->pitch * G_PI / 180.0;
	gdouble eye[3] = { s->pos[0], s->pos[1] + EYE_HEIGHT, s->pos[2] };
	gdouble dir[3] = { -sin(yaw) * cos(pitch), sin(pitch), -cos(yaw) * cos(pitch) };
	gint prev[3] = { G_MININT, 0, 0 };
	gdouble t;

	if (def == NULL || s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
		return FALSE;
	if (g_strcmp0(def->name, "water_bucket") == 0)
		pour = self->fluid.water;
	else if (g_strcmp0(def->name, "lava_bucket") == 0)
		pour = self->fluid.lava;
	else if (g_strcmp0(def->name, "oil_bucket") == 0)
		pour = self->fluid.oil;
	else if (g_strcmp0(def->name, "bucket") == 0)
		pour = LRG_VOXEL_AIR;
	else
		return FALSE;

	for (t = 0.0; t <= BUCKET_REACH; t += 0.05)
	{
		gint c[3] = { (gint)floor(eye[0] + dir[0] * t), (gint)floor(eye[1] + dir[1] * t), (gint)floor(eye[2] + dir[2] * t) };
		guint16 id;
		gboolean fluid;

		if (c[0] == prev[0] && c[1] == prev[1] && c[2] == prev[2])
			continue;
		if (!block_loaded(region, c[0], c[1], c[2]) || c[1] < self->level->min_y || c[1] > self->level->max_y)
			break;
		id = lrg_voxel_world_get_voxel(region->world, c[0], c[1], c[2]);
		fluid = craft_fluid_is_fluid(self, id);
		/* a bucket in someone else's claim (0.43): neither poured nor scooped */
		if ((fluid || id != LRG_VOXEL_AIR) && !craft_claims_check(self, s, c[0], c[1], c[2], CRAFT_CLAIM_ACTION_BUILD))
			return TRUE;

		/* a box block that holds fluid (0.36: a fence post in a pond): an
		 * empty bucket scoops the fluid beside it, a full one pours into its
		 * cell; the block stays either way */
		if (!fluid && id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_fluid_passable(self->registry, id))
		{
			guint16 lid = LRG_VOXEL_AIR;
			guint16 lstate = 0;

			if (pour == LRG_VOXEL_AIR && lrg_voxel_world_get_fluid(region->world, c[0], c[1], c[2], &lid, &lstate) &&
			    lid != LRG_VOXEL_AIR)
			{
				id = lid;
				fluid = TRUE;
			}
			else if (pour != LRG_VOXEL_AIR && craft_fluids_pour(self, region, c[0], c[1], c[2], pour, LRG_VOXEL_FLUID_FULL))
			{
				if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
				{
					CraftItemStack empty = { craft_item_registry_lookup(self->items, "bucket"), 1, 0, 0 };

					take_held(s, 1);
					give_or_drop(self, region, s, &empty);
				}
				return TRUE;
			}
		}

		if (pour == LRG_VOXEL_AIR && fluid)
		{
			/* scoop: a full bucket of this fluid, if there is that much */
			const gchar *name = (id == self->fluid.oil) ? "oil" : lrg_voxel_block_registry_get_name(self->registry, id);
			g_autofree gchar *full = g_strdup_printf("%s_bucket", name);
			CraftItemStack filled = { craft_item_registry_lookup(self->items, full), 1, 0, 0 };

			if (filled.item == CRAFT_ITEM_NONE)
				return TRUE;
			if (craft_fluids_take(self, region, c[0], c[1], c[2], id, LRG_VOXEL_FLUID_FULL) == 0)
			{
				craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
				                                              "Not enough here to fill a bucket."));
				return TRUE;
			}
			if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
			{
				take_held(s, 1);
				give_or_drop(self, region, s, &filled);
			}
			return TRUE;
		}
		/* a rain barrel gives a bucket of water or takes one */
		if (id != LRG_VOXEL_AIR && id == self->weather.rain_barrel && (pour == LRG_VOXEL_AIR || pour == self->fluid.water))
		{
			if (craft_weather_use_barrel(self, region, c[0], c[1], c[2], pour != LRG_VOXEL_AIR) &&
			    s->mode == CRAFT_GAME_MODE_SURVIVAL)
			{
				CraftItemStack other = { craft_item_registry_lookup(self->items, pour != LRG_VOXEL_AIR ? "bucket" : "water_bucket"),
				                         1, 0, 0 };

				take_held(s, 1);
				give_or_drop(self, region, s, &other);
			}
			return TRUE;
		}
		/* (0.97: onto another fluid too.  The look went on through a lava pool to its
		 * bed, where water cannot be poured, so a bucket of water emptied over
		 * lava did nothing, and that is how obsidian is made) */
		if ((id != LRG_VOXEL_AIR && !fluid && lrg_voxel_block_registry_is_collidable(self->registry, id)) ||
		    (fluid && pour != LRG_VOXEL_AIR && id != pour && prev[0] != G_MININT))
		{
			/* pour: into the cell before the block.
			 * Fix: CWE-863 - the claim check above looked at the block hit, not at the air cell
			 * the fluid goes into: standing outside and aiming at a block on the border poured
			 * lava or water into the neighbouring claim, so ask about that cell too */
			if (pour != LRG_VOXEL_AIR && prev[0] != G_MININT &&
			    !craft_claims_check(self, s, prev[0], prev[1], prev[2], CRAFT_CLAIM_ACTION_BUILD))
				return TRUE;
			if (pour != LRG_VOXEL_AIR && prev[0] != G_MININT &&
			    craft_fluids_pour(self, region, prev[0], prev[1], prev[2], pour, LRG_VOXEL_FLUID_FULL) &&
			    s->mode == CRAFT_GAME_MODE_SURVIVAL)
			{
				CraftItemStack empty = { craft_item_registry_lookup(self->items, "bucket"), 1, 0, 0 };

				take_held(s, 1);
				give_or_drop(self, region, s, &empty);
			}
			return TRUE;
		}
		prev[0] = c[0];
		prev[1] = c[1];
		prev[2] = c[2];
	}
	return TRUE;
}

static void
handle_attack(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint            id
){
	CraftEntity *target;
	gdouble reach = MAX(ATTACK_REACH, craft_combat_reach(self, s));
	guint i;

	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
		return;
	craft_player_end_shelter(s);
	target = craft_region_find_entity(region, id);
	if (target != NULL)
	{
		gdouble pos[3];
		gdouble hw;
		gdouble h;

		craft_entity_get_position(target, pos);
		craft_entity_get_size(target, &hw, &h);
		if (!in_reach(s, pos[0], pos[1] + h / 2.0, pos[2], reach) || CRAFT_IS_ITEM_ENTITY(target))
			return;
		/* 0.62: a camper is broken by its owner and those they trust only */
		if (CRAFT_IS_VEHICLE(target) && !craft_mobile_grid_may_touch(CRAFT_VEHICLE(target), s))
			return;
		/* in someone else's claim (0.43) only monsters may be fought */
		if (!(CRAFT_IS_MOB(target) && craft_mob_is_hostile(CRAFT_MOB(target))) &&
		    !craft_claims_check(self, s, (gint)floor(pos[0]), (gint)floor(pos[1]), (gint)floor(pos[2]), CRAFT_CLAIM_ACTION_BUILD))
			return;
		/* the weapon's class, the swing's charge, its ability (0.41) */
		craft_combat_melee(self, region, s, target, NULL);
		/* a kill for the leaderboard (0.44) */
		if (CRAFT_IS_MOB(target) && (craft_entity_is_removed(target) || craft_entity_get_health(target) <= 0.0))
			craft_progression_stat(self, s->name, "kills", 1);
		/* knock it back, away from the player */
		{
			gdouble dx = pos[0] - s->pos[0];
			gdouble dz = pos[2] - s->pos[2];
			gdouble d = MAX(sqrt(dx * dx + dz * dz), 0.01);

			craft_entity_set_velocity(target, dx / d * 6.0, 5.0, dz / d * 6.0);
			if (CRAFT_IS_MOB(target))
				craft_mob_stagger(CRAFT_MOB(target), 8);
		}
		wear_held(self, s);
		return;
	}
	if (!self->pvp)
		return;
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *o = g_ptr_array_index(region->sessions, i);

		if (o->id == id && o != s && in_reach(s, o->pos[0], o->pos[1] + 0.9, o->pos[2], reach))
		{
			/* a claim may forbid fighting (0.43): where either stands */
			if (!craft_claims_flag(self, (gint)floor(o->pos[0]), (gint)floor(o->pos[2]), CRAFT_CLAIM_FLAG_PVP) ||
			    !craft_claims_flag(self, (gint)floor(s->pos[0]), (gint)floor(s->pos[2]), CRAFT_CLAIM_FLAG_PVP))
				return;
			/* nor friends each other (0.72) */
			if (craft_party_friends(s, o))
				return;
			craft_combat_melee(self, region, s, NULL, o);
			wear_held(self, s);
			return;
		}
	}
}

/**
 * craft_player_throw: (skip)
 * @self: the server
 * @region: the player's region
 * @s: who throws it away
 * @pos: from where
 * @stack: what
 * @vel: how
 *
 * Something thrown away on purpose: its thrower does not get it back before
 * they have stepped away from it (0.97).
 */
void
craft_player_throw(
	CraftServer          *self,
	CraftTickRegion      *region,
	CraftSession         *s,
	const gdouble        *pos,
	const CraftItemStack *stack,
	const gdouble        *vel
){
	g_autoptr(CraftEntity) e = NULL;

	if (craft_item_stack_is_empty(stack))
		return;
	e = craft_item_entity_new(stack);
	craft_item_entity_set_thrown_by(CRAFT_ITEM_ENTITY(e), s->id);
	craft_entity_set_position(e, pos[0], pos[1], pos[2]);
	craft_entity_set_velocity(e, vel[0], vel[1], vel[2]);
	craft_region_spawn(self, region, e);
	s->ground_moved = TRUE;
}

static void
handle_drop(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gboolean         all
){
	CraftItemStack st = *craft_inventory_get(s->inventory, s->selected);
	gdouble yaw = s->yaw * G_PI / 180.0;
	gdouble pitch = s->pitch * G_PI / 180.0;
	gdouble pos[3] = { s->pos[0], s->pos[1] + CRAFT_PLAYER_EYE_HEIGHT - 0.3, s->pos[2] };
	gdouble vel[3] = { -sin(yaw) * cos(pitch) * 6.0, sin(pitch) * 6.0 + 2.0, -cos(yaw) * cos(pitch) * 6.0 };

	if (s->dead || craft_item_stack_is_empty(&st))
		return;
	if (!all)
		st.count = 1;
	take_held(s, st.count);
	craft_player_throw(self, region, s, pos, &st, vel);
}

/*
 * throw_from:
 *
 * The drop key over a slot of the open inventory, or a click outside its
 * window with something on the cursor (0.112).  Only what is the player's own:
 * out of a chest it goes through the bag, where claims and rent are asked.
 */
static void
throw_from(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint            slot,
	gboolean         all
){
	CraftItemStack st = (slot == SLOT_CURSOR) ? s->cursor : *craft_inventory_get(s->inventory, slot);
	CraftItemStack left = st;
	gdouble yaw = s->yaw * G_PI / 180.0;
	gdouble pos[3] = { s->pos[0], s->pos[1] + CRAFT_PLAYER_EYE_HEIGHT - 0.3, s->pos[2] };
	gdouble vel[3] = { -sin(yaw) * 6.0, 2.0, -cos(yaw) * 6.0 };

	if (craft_item_stack_is_empty(&st))
		return;
	if (!all)
		st.count = 1;
	left.count = (guint16)(left.count - st.count);
	if (slot == SLOT_CURSOR && left.count == 0)
		craft_item_stack_clear(&s->cursor);
	else if (slot == SLOT_CURSOR)
		s->cursor = left;
	else
		craft_inventory_set(s->inventory, slot, (left.count == 0) ? NULL : &left);
	s->ground_moved = TRUE;
	craft_player_throw(self, region, s, pos, &st, vel);
}

/* the armour slot a stack is worn in, or -1 */
static gint
armour_slot_of(
	CraftServer          *self,
	const CraftItemStack *st
){
	const CraftArmourSpec *a = (craft_item_stack_is_empty(st) || self->combat == NULL)
	                           ? NULL : craft_combat_table_armour(self->combat, st->item);

	return (a != NULL) ? (gint)a->slot : -1;
}

/*
 * armour_click:
 *
 * A click on an armour slot (0.41): the cursor's stack goes in when it is
 * worn there (a shield in the off hand), and what was there comes out.
 */
static void
armour_click(
	CraftServer      *self,
	CraftTickRegion  *region,
	CraftSession     *s,
	guint             slot,
	CraftClickButton  button
){
	CraftItemStack worn = *craft_inventory_get(s->armour, slot);

	if (button == CRAFT_CLICK_SHIFT)
	{
		if (!craft_item_stack_is_empty(&worn))
		{
			/* (0.119) with no room for it a coat stays on: it fell into the snow */
			if (s->grid_on && !craft_grid_inv_has_room(self, s, &worn))
			{
				craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "No room to take that off."));
				return;
			}
			craft_inventory_set(s->armour, slot, NULL);
			give_or_drop(self, region, s, &worn);
		}
		return;
	}
	/* (0.95) the off hand takes anything, and whole stacks */
	if (slot == CRAFT_ARMOUR_OFFHAND)
	{
		craft_inventory_click(s->armour, slot, button, &s->cursor);
		return;
	}
	if (!craft_item_stack_is_empty(&s->cursor) && armour_slot_of(self, &s->cursor) != (gint)slot)
		return;
	/* one piece a slot */
	if (s->cursor.count > 1)
		return;
	craft_inventory_set(s->armour, slot, craft_item_stack_is_empty(&s->cursor) ? NULL : &s->cursor);
	s->cursor = worn;
	if (craft_item_stack_is_empty(&s->cursor))
		craft_item_stack_clear(&s->cursor);
}

/* shift on armour in the inventory: on, into its empty slot */
static gboolean
equip(
	CraftServer  *self,
	CraftSession *s,
	guint         slot
){
	CraftItemStack st = *craft_inventory_get(s->inventory, slot);
	gint where = armour_slot_of(self, &st);

	if (where < 0 || !craft_item_stack_is_empty(craft_inventory_get(s->armour, (guint)where)) || st.count != 1)
		return FALSE;
	craft_inventory_set(s->armour, (guint)where, &st);
	craft_inventory_set(s->inventory, slot, NULL);
	return TRUE;
}

/* the use key with something to wear in the hand (0.97): on it goes; what was
 * worn there comes into the hand for it.  Not in a grid inventory, where the
 * other piece may need more room than the hand's has.  Returns whether it was
 * something to wear */
static gboolean
put_on_held(
	CraftServer  *self,
	CraftSession *s
){
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);

	if (s->dead || held == NULL || craft_item_stack_is_empty(held) || armour_slot_of(self, held) < 0 ||
	    armour_slot_of(self, held) == CRAFT_ARMOUR_OFFHAND)
		return FALSE;
	if (!equip(self, s, s->selected))
	{
		guint where = (guint)armour_slot_of(self, held);
		CraftItemStack on = *held;
		CraftItemStack off = *craft_inventory_get(s->armour, where);

		if (s->grid_on || on.count != 1)
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "You wear something there already."));
		else
		{
			craft_inventory_set(s->armour, where, &on);
			craft_inventory_set(s->inventory, s->selected, craft_item_stack_is_empty(&off) ? NULL : &off);
		}
	}
	s->inv_dirty = TRUE;
	return TRUE;
}

static void
handle_click(
	CraftServer      *self,
	CraftTickRegion  *region,
	CraftSession     *s,
	guint             slot,
	CraftClickButton  button
){
	if (s->dead || button > CRAFT_CLICK_THROW_ALL)
		return;
	/* (0.55) a grid player's slots move by GRID_TAKE and GRID_PUT only */
	if (s->grid_on && slot < CRAFT_INVENTORY_PLAYER_SIZE)
		return;
	if (button == CRAFT_CLICK_THROW || button == CRAFT_CLICK_THROW_ALL)
	{
		if (!s->grid_on && (slot < CRAFT_INVENTORY_PLAYER_SIZE || slot == SLOT_CURSOR))
			throw_from(self, region, s, slot, button == CRAFT_CLICK_THROW_ALL);
		s->inv_dirty = TRUE;
		return;
	}
	if (slot >= SLOT_CONTAINER)
	{
		container_click(self, region, s, slot - SLOT_CONTAINER, button);
	}
	else if (slot < CRAFT_INVENTORY_PLAYER_SIZE && button == CRAFT_CLICK_SHIFT && craft_session_container(region, s) != NULL)
	{
		/* shift with a container open moves the stack into it */
		CraftItemStack st = *craft_inventory_get(s->inventory, slot);

		if (!craft_item_stack_is_empty(&st))
		{
			guint had = st.count;

			craft_player_insert_into(self, craft_session_container(region, s), &st);
			/* (0.97) a click that did nothing looked like one that was not heard */
			if (st.count == had && region->ticks >= s->no_room_said)
			{
				s->no_room_said = region->ticks + 40;
				craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "There is no place for that in there."));
			}
			craft_inventory_set(s->inventory, slot, craft_item_stack_is_empty(&st) ? NULL : &st);
			s->ground_moved |= s->container_vehicle != 0;
		}
	}
	else if (slot < CRAFT_INVENTORY_PLAYER_SIZE && button == CRAFT_CLICK_SHIFT && equip(self, s, slot))
	{
		/* shift on a piece of armour puts it on (0.41) */
	}
	else if (slot < CRAFT_INVENTORY_PLAYER_SIZE)
	{
		craft_inventory_click(s->inventory, slot, button, &s->cursor);
	}
	else if (slot >= SLOT_GRID && slot < SLOT_GRID + s->grid_size * s->grid_size)
	{
		guint cell = slot - SLOT_GRID;

		if (button == CRAFT_CLICK_SHIFT)
		{
			CraftItemStack st = *craft_inventory_get(s->grid, cell);

			craft_inventory_set(s->grid, cell, NULL);
			give_or_drop(self, region, s, &st);
		}
		else
		{
			craft_inventory_click(s->grid, cell, button, &s->cursor);
		}
		recompute_output(self, s);
	}
	else if (slot == SLOT_OUTPUT)
	{
		take_output(self, region, s, button);
	}
	else if (slot >= SLOT_ARMOUR && slot < SLOT_ARMOUR + CRAFT_ARMOUR_N_SLOTS)
	{
		armour_click(self, region, s, slot - SLOT_ARMOUR, button);
	}
	s->inv_dirty = TRUE;
}

/* the stacks in the two hands change places, and nothing else */
static void
exchange_hands(
	CraftSession *s
){
	CraftItemStack main_hand = *craft_inventory_get(s->inventory, s->selected);
	CraftItemStack off_hand = *craft_inventory_get(s->armour, CRAFT_ARMOUR_OFFHAND);

	craft_inventory_set(s->inventory, s->selected, craft_item_stack_is_empty(&off_hand) ? NULL : &off_hand);
	craft_inventory_set(s->armour, CRAFT_ARMOUR_OFFHAND, craft_item_stack_is_empty(&main_hand) ? NULL : &main_hand);
	s->inv_dirty = TRUE;
}

/**
 * craft_player_swap_hands: (skip)
 * @self: the server
 * @s: a player
 *
 * The swap key (0.95): what is in the hand goes into the off hand, and what
 * was there comes into the hand.  With the grid inventory it has to fit
 * somewhere; when it does not, nothing moves.
 *
 * Returns: whether anything changed hands
 */
gboolean
craft_player_swap_hands(
	CraftServer  *self,
	CraftSession *s
){
	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || s->inventory == NULL || s->armour == NULL)
		return FALSE;
	if (craft_item_stack_is_empty(craft_inventory_get(s->inventory, s->selected)) &&
	    craft_item_stack_is_empty(craft_inventory_get(s->armour, CRAFT_ARMOUR_OFFHAND)))
		return FALSE;
	if (s->grid_on)
	{
		CraftItemStack main_hand = *craft_inventory_get(s->inventory, s->selected);
		CraftItemStack off_hand = *craft_inventory_get(s->armour, CRAFT_ARMOUR_OFFHAND);
		gboolean room;

		/* an open case in the hand is shut first */
		if (s->open_case == (gint)s->selected)
			s->open_case = -1;
		craft_inventory_set(s->inventory, s->selected, NULL);
		memset(&s->place[s->selected], 0, sizeof(s->place[s->selected]));
		room = craft_item_stack_is_empty(&off_hand) || craft_grid_inv_place_hand(self, s, &off_hand);
		if (!room)
		{
			craft_grid_inv_place_hand(self, s, &main_hand);
			if (craft_item_stack_is_empty(craft_inventory_get(s->inventory, s->selected)))
				craft_inventory_set(s->inventory, s->selected, craft_item_stack_is_empty(&main_hand) ? NULL : &main_hand);
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "No room for what is in your off hand."));
			return FALSE;
		}
		craft_inventory_set(s->armour, CRAFT_ARMOUR_OFFHAND, craft_item_stack_is_empty(&main_hand) ? NULL : &main_hand);
		s->inv_dirty = TRUE;
	}
	else
		exchange_hands(s);
	s->digging = FALSE;
	return TRUE;
}

/*
 * handle_offhand:
 *
 * A block placed, or food and medicine used, with the off hand (0.95): the
 * stacks change places, the hand's own code runs, and they change back, so
 * every rule of the hand (claims, reach, what is used up) holds for the
 * other.  Nothing else is used that way: guns, tools, computers and vehicles
 * remember the slot they were used from.
 */
static gboolean
handle_offhand(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftPacket     *packet
){
	const CraftItemStack *st = craft_inventory_get(s->armour, CRAFT_ARMOUR_OFFHAND);
	const CraftItemDef *def = craft_item_stack_is_empty(st) ? NULL : craft_item_registry_get(self->items, st->item);
	guint selected = s->selected;
	gboolean handled;

	if (def == NULL || s->dead)
		return TRUE;
	if ((craft_packet_get_packet_type(packet) == CRAFT_PACKET_PLACE)
	    ? def->kind != CRAFT_ITEM_KIND_BLOCK : (def->kind != CRAFT_ITEM_KIND_FOOD && def->heal <= 0.0))
		return TRUE;
	exchange_hands(s);
	handled = craft_player_handle(self, region, s, packet);
	/* (nothing handled here selects another slot; whoever died dropped both) */
	if (s->selected == selected)
		exchange_hands(s);
	return handled;
}

/*
 * use_from_inventory:
 *
 * Food, a drink, medicine or armour used where it lies in the inventory
 * (0.119): for a moment that slot is the hand, and the hand's own code runs,
 * so every rule of it holds.  Nothing else is used that way, as with the off
 * hand.
 */
static void
use_from_inventory(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint            slot
){
	const CraftItemStack *st;
	const CraftItemDef *def;
	const guint held = s->selected;
	guint16 item;
	guint count;
	g_autoptr(CraftPacket) use = NULL;

	/* Fix: CWE-129 — the slot is the client's word */
	if (s->dead || s->inventory == NULL || slot >= craft_inventory_get_size(s->inventory))
		return;
	st = craft_inventory_get(s->inventory, slot);
	def = craft_item_stack_is_empty(st) ? NULL : craft_item_registry_get(self->items, st->item);
	if (def == NULL || (def->kind != CRAFT_ITEM_KIND_FOOD && def->heal <= 0.0 && !craft_needs_is_drink(self, st->item) &&
	                    (self->combat == NULL || craft_combat_table_armour(self->combat, st->item) == NULL)))
		return;
	item = st->item;
	count = st->count;
	use = craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u);
	s->selected = slot;
	craft_player_handle(self, region, s, use);
	s->selected = held;
	/* (a key that does nothing says why) */
	st = craft_inventory_get(s->inventory, slot);
	if (!s->dead && st->item == item && st->count == count && (def->kind == CRAFT_ITEM_KIND_FOOD || def->heal > 0.0 || craft_needs_is_drink(self, item)))
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
		                                              (def->heal > 0.0) ? "You are not hurt."
		                                              : craft_needs_is_drink(self, item) ? "You are not thirsty."
		                                              : "You are not hungry."));
	s->inv_dirty = TRUE;
}

/**
 * craft_player_handle: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @packet: a packet it sent
 *
 * Returns: %TRUE when the packet was a player action handled here
 */
gboolean
craft_player_handle(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftPacket     *packet
){
	GVariant *body = craft_packet_get_body(packet);
	gint x;
	gint y;
	gint z;
	guint u;
	guint v;

	/* (0.89) in the capsule of a rocket on its way up nobody digs or trades:
	 * whoever wants to do something is flown off at once */
	if (s->crew_wait > 0 && craft_packet_get_packet_type(packet) != CRAFT_PACKET_CUTSCENE_STATE &&
	    craft_packet_get_packet_type(packet) != CRAFT_PACKET_CLOSE_WINDOW && craft_packet_get_packet_type(packet) != CRAFT_PACKET_VIEW_DISTANCE)
	{
		craft_space_crew_go(self, s);
		return TRUE;
	}
	if (s->use_offhand)
	{
		s->use_offhand = FALSE;
		if (craft_packet_get_packet_type(packet) == CRAFT_PACKET_PLACE || craft_packet_get_packet_type(packet) == CRAFT_PACKET_USE_ITEM)
			return handle_offhand(self, region, s, packet);
	}
	switch (craft_packet_get_packet_type(packet))
	{
	case CRAFT_PACKET_AGAINST:
		{
			guchar side;

			g_variant_get(body, "(y)", &side);
			s->against = (side < 6) ? side + 1u : 0u;
		}
		return TRUE;
	case CRAFT_PACKET_USE_OFFHAND:
		s->use_offhand = s->armour != NULL && s->inventory != NULL;
		return TRUE;
	case CRAFT_PACKET_SWAP_HANDS:
		craft_player_swap_hands(self, s);
		return TRUE;
	case CRAFT_PACKET_CUTSCENE_STATE:
		g_variant_get(body, "(u)", &u);
		craft_cutscenes_state(self, s, u);
		return TRUE;
	case CRAFT_PACKET_DIG_START:
		g_variant_get(body, "(iii)", &x, &y, &z);
		y = craft_parts_main_y(self, region, x, y, z);
		s->digging = TRUE;
		s->dig[0] = x;
		s->dig[1] = y;
		s->dig[2] = z;
		s->dig_ticks = 0;
		s->dig_done = FALSE;
		return TRUE;
	case CRAFT_PACKET_DIG:
		{
			gint main_y;

			g_variant_get(body, "(iii)", &x, &y, &z);
			/* the top of a fridge is the fridge */
			main_y = craft_parts_main_y(self, region, x, y, z);
			handle_dig(self, region, s, x, main_y, z);
			if (main_y != y)
				correct_block(region, s, x, y, z);
		}
		return TRUE;
	case CRAFT_PACKET_PLACE:
		{
			guint16 id;

			g_variant_get(body, "(iiiq)", &x, &y, &z, &id);
			handle_place(self, region, s, x, y, z, id);
			s->against = 0;
			return TRUE;
		}
	case CRAFT_PACKET_USE_BLOCK:
		g_variant_get(body, "(iii)", &x, &y, &z);
		handle_use_block(self, region, s, x, y, z);
		return TRUE;
	case CRAFT_PACKET_RACK_USE:
		{
			guint8 unit;
			gboolean pull;

			g_variant_get(body, "(iiiyb)", &x, &y, &z, &unit, &pull);
			if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || !block_loaded(region, x, y, z) ||
			    !in_reach(s, x + 0.5, y + 0.5, z + 0.5, CRAFT_REACH + 2.5))
				return TRUE;
			y = craft_parts_main_y(self, region, x, y, z);
			/* someone else's: only who may open their containers */
			/* Fix: CWE-862 - nor in somebody else's hideout, as with its window */
			/* (0.93) a tenant reaches the units they rent, whoever's land it is */
			{
				CraftBlockEntity *rack = craft_region_block_entity_at(region, x, y, z);

				if (rack != NULL && CRAFT_IS_RACK(rack) && craft_rack_is_tenant(CRAFT_RACK(rack), s->name, unit))
				{
					craft_rack_use(self, region, s, x, y, z, unit, pull);
					return TRUE;
				}
			}
			if (craft_claims_check(self, s, x, y, z, CRAFT_CLAIM_ACTION_USE) && craft_hideout_may_build(self, s, x, z))
			{
				craft_rent_note_box(self, x, y, z);
				craft_rack_use(self, region, s, x, y, z, unit, pull);
			}
			return TRUE;
		}
	case CRAFT_PACKET_USE_ITEM:
		{
			const CraftItemDef *def = held_def(self, s);
			guint flags = 0;

			/* (0.48) bit 0: the player was sneaking */
			g_variant_get(body, "(u)", &flags);
			s->use_sneak = (flags & 1u) != 0;
			if (craft_railway_use_item(self, region, s) || craft_vehicles_use_item(self, region, s) || craft_robots_use_item(self, region, s) ||
			    use_bucket(self, region, s) || use_prospector(self, region, s) || craft_spills_use_item(self, region, s) ||
			    craft_outages_use_item(self, region, s))
				return TRUE;
			/* a cleaning kit cleans the guns in the hotbar (0.41) */
			if (def != NULL && g_strcmp0(def->name, "cleaning_kit") == 0 && craft_combat_clean(self, s))
			{
				CraftItemStack kit = *craft_inventory_get(s->inventory, s->selected);

				/* a kit has so many cleanings in it */
				kit.damage++;
				craft_inventory_set(s->inventory, s->selected, (def->durability > 0 && kit.damage >= def->durability) ? NULL : &kit);
				craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "Guns cleaned."));
				return TRUE;
			}
			if (put_on_held(self, s))
				return TRUE;
			/* a pocket computer opens its screen (0.39) */
			if (def != NULL && g_strcmp0(def->name, "pocket_computer") == 0)
			{
				craft_pocket_use(self, region, s);
				return TRUE;
			}
			/* a drink, or an empty bottle at water (0.54) */
			if (craft_needs_drink(self, region, s))
				return TRUE;
			/* medicine (0.56): restores health, used up; not at full health
			 * (antibiotics also cure a zombie's infection, 0.58) */
			if (!s->dead && def != NULL && def->heal > 0.0)
			{
				gboolean cured = g_strcmp0(def->name, "antibiotics") == 0 && craft_zombies_cure(s);

				if (cured && s->health >= 20.0)
				{
					take_held(s, 1);
					s->inv_dirty = TRUE;
				}
				if (s->health < 20.0)
				{
					s->health = MIN(20.0, s->health + def->heal);
					take_held(s, 1);
					s->health_dirty = TRUE;
					s->inv_dirty = TRUE;
				}
				return TRUE;
			}
			if (!s->dead && def != NULL && def->kind == CRAFT_ITEM_KIND_FOOD && s->food < 20.0)
			{
				s->food = MIN(20.0, s->food + def->food);
				s->saturation = MIN(s->food, s->saturation + def->saturation);
				/* (0.108) the guide says to cook it and not what that is worth:
				 * who eats it raw is told so, once */
				if (!s->raw_told && craft_item_registry_cooked(self->items, def) != NULL)
				{
					const CraftItemDef *done = craft_item_registry_cooked(self->items, def);
					g_autofree gchar *raw = craft_recipe_humanize(def->name);
					g_autofree gchar *line = g_strdup_printf("%s feeds %g. Cooked in a furnace it feeds %g, and you stay full for longer.",
					                                         raw, (gdouble)def->food, (gdouble)done->food);

					s->raw_told = TRUE;
					craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
				}
				/* a bowl or a bucket comes back (0.42) */
				if (g_str_has_suffix(def->name, "_stew") || g_strcmp0(def->name, "milk_bucket") == 0)
				{
					CraftItemStack back = { 0, 1, 0, 0 };

					back.item = craft_item_registry_lookup(self->items, g_strcmp0(def->name, "milk_bucket") == 0 ? "bucket" : "bowl");
					take_held(s, 1);
					if (back.item != CRAFT_ITEM_NONE && craft_inventory_add(s->inventory, &back) > 0)
						craft_region_spawn_item(self, region, s->pos, &back, NULL);
					s->health_dirty = TRUE;
					s->inv_dirty = TRUE;
					return TRUE;
				}
				take_held(s, 1);
				s->health_dirty = TRUE;
			}
			return TRUE;
		}
	case CRAFT_PACKET_INV_USE:
		g_variant_get(body, "(u)", &u);
		use_from_inventory(self, region, s, u);
		return TRUE;
	case CRAFT_PACKET_INV_CLICK:
		g_variant_get(body, "(uu)", &u, &v);
		handle_click(self, region, s, u, (CraftClickButton)v);
		return TRUE;
	case CRAFT_PACKET_VIEW_DISTANCE:
		/* the client draws no further: send (and keep) no more than that,
		 * nor more than the server allows; at least 2 chunks across, 1 up */
		g_variant_get(body, "(uu)", &u, &v);
		s->view_h = CLAMP((gint)MIN(u, 64u), 2, self->view_h);
		s->view_v = CLAMP((gint)MIN(v, 64u), 1, self->view_v);
		s->wanted_valid = FALSE;
		return TRUE;
	case CRAFT_PACKET_COMPUTER_INPUT:
		{
			const gchar *kind;
			const gchar *value;
			CraftBlockEntity *be = craft_session_container(region, s);

			g_variant_get(body, "(&s&s)", &kind, &value);
			if (be != NULL && CRAFT_IS_COMPUTER(be) && !s->dead)
			{
				craft_computer_typed_by(CRAFT_COMPUTER(be), self, s->name);
				craft_computer_input(CRAFT_COMPUTER(be), kind, value);
			}
			return TRUE;
		}
	case CRAFT_PACKET_RECIPE_FILL:
		{
			/* the recipe book's Fill grid (0.45): checked by craft_player_fill_grid */
			g_autofree const gchar **cells = NULL;
			gboolean all;
			gsize n;

			g_variant_get(body, "(^a&sb)", &cells, &all);
			n = cells != NULL ? g_strv_length((gchar **)cells) : 0;
			if (n <= 9)
				craft_player_fill_grid(self, region, s, cells, (guint)n, all);
			return TRUE;
		}
	case CRAFT_PACKET_CONTAINER_ACTION:
		{
			const gchar *id;
			const gchar *arg;
			CraftBlockEntity *be = craft_session_container(region, s);

			g_variant_get(body, "(&s&s)", &id, &arg);
			/* Fix: CWE-20 - ids and arguments are short words; anything else is not from a button */
			if (s->dead || strlen(id) > 64 || strlen(arg) > 256 || !g_utf8_validate(arg, -1, NULL))
				return TRUE;
			/* a vending machine's buttons sell to this player (0.50) */
			if (be != NULL && craft_economy_vending_action(self, region, s, be, id))
				;
			/* (0.92) a worn server */
			else if (be != NULL && craft_outages_mend(self, s, be, id, arg))
				;
			/* (0.91) and an exchange's */
			else if (be != NULL && craft_librecoin_window_action(self, s, be, id))
				;
			/* (0.59) a hideout station's Upgrade and Send */
			else if (be != NULL && craft_hideout_action(self, region, s, be, id))
				;
			/* (0.79) the helm of a ship in orbit */
			else if (be != NULL && craft_ships_helm_action(self, region, s, be, id))
				;
			/* (0.84) a router's settings */
			else if (be != NULL && CRAFT_IS_NET_DEVICE(be))
			{
				gint at[3];

				craft_block_entity_get_position(be, &at[0], &at[1], &at[2]);
				craft_internet_window_action(self, s, craft_block_key(at[0], at[1], at[2]), id);
			}
			/* Fix: CWE-862 - what an owner's racks work on is for them to say */
			else if (be != NULL && CRAFT_IS_SITE_CONTROLLER(be) && !s->op && craft_block_entity_get_owner(be) != NULL &&
			         g_ascii_strcasecmp(craft_block_entity_get_owner(be), s->name) != 0)
				craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "That is for its owner to change."));
			else if (be != NULL)
			{
				/* (0.89) whose launch it is: a cutscene is theirs */
				if (CRAFT_IS_LAUNCH_PAD(be))
					craft_launch_pad_set_by(CRAFT_LAUNCH_PAD(be), s->name);
				craft_block_entity_action(be, id, arg);
			}
			else if (s->container_open && s->container_vehicle != 0)
			{
				/* an entity's window (a robot's panel): the entity in this region with that id */
				guint ei;

				for (ei = 0; ei < region->entities->len; ei++)
				{
					CraftEntity *e = g_ptr_array_index(region->entities, ei);

					if (craft_entity_get_id(e) == s->container_vehicle)
					{
						craft_entity_action(e, s, id, arg);
						break;
					}
				}
			}
			return TRUE;
		}
	case CRAFT_PACKET_INTERACT:
		{
			gboolean sneak;

			g_variant_get(body, "(ub)", &u, &sneak);
			/* a trader (0.37): its stall's window; else a vehicle */
			{
				guint ei;
				gboolean done = FALSE;

				for (ei = 0; ei < region->entities->len && !done; ei++)
				{
					CraftEntity *e = g_ptr_array_index(region->entities, ei);

					/* (0.77) one of a town: served or spoken to */
					if (craft_entity_get_id(e) == u && (done = craft_residents_interact(self, region, s, e, sneak)))
						break;
					/* (0.91) one who takes librecoin */
					if (craft_entity_get_id(e) == u && (done = craft_dealers_interact(self, region, s, e)))
						break;
					/* (0.64) sneaking at a trader: its contracts, and what is due */
					if (craft_entity_get_id(e) == u && CRAFT_IS_TRADER(e) &&
					    (done = sneak ? craft_quests_trader(self, region, s, e) : craft_trade_interact(self, region, s, e)))
						craft_guide_event(self, s, CRAFT_GUIDE_GOAL_MEET, "trader", 1);
				}
				/* in someone else's claim (0.43): animals are a member's to touch,
				 * vehicles a container user's; traders and robots decide for themselves */
				if (!done)
				{
					CraftEntity *e = craft_region_find_entity(region, u);
					gdouble at[3];

					if (e != NULL && (CRAFT_IS_ANIMAL(e) || CRAFT_IS_VEHICLE(e)))
					{
						craft_entity_get_position(e, at);
						if (!craft_claims_check(self, s, (gint)floor(at[0]), (gint)floor(at[1]), (gint)floor(at[2]),
						                        CRAFT_IS_ANIMAL(e) ? CRAFT_CLAIM_ACTION_BUILD : CRAFT_CLAIM_ACTION_USE))
							done = TRUE;
					}
				}
				/* a farm animal (0.42): fed, leashed, sheared, milked */
				if (!done)
					done = craft_animals_interact(self, region, s, u);
				/* a robot (0.40): its panel, or picked up */
				if (!done)
					done = craft_robots_interact(self, region, s, u, sneak);
				/* a body (0.55): its box, for anyone to loot */
				if (!done)
					done = craft_bodies_interact(self, region, s, u);
				if (!done)
					craft_vehicles_interact(self, region, s, u, sneak);
			}
			return TRUE;
		}
	/* 0.60: inside a camper (craft-mobile-grid.c) */
	case CRAFT_PACKET_RV_DIG:
	case CRAFT_PACKET_RV_PLACE:
	case CRAFT_PACKET_RV_USE:
		return craft_mobile_grid_handle(self, region, s, craft_packet_get_packet_type(packet), body);
	case CRAFT_PACKET_VEHICLE_MOVE:
		craft_vehicles_move(self, region, s, body);
		return TRUE;
	case CRAFT_PACKET_DISMOUNT:
		/* (0.121) 1: not out, but through the train */
		g_variant_get(body, "(u)", &u);
		if (u == 1)
		{
			craft_railway_through(self, region, s);
			return TRUE;
		}
		if (!craft_railway_dismount(self, region, s) && craft_vehicles_may_leave(region, s))
			craft_vehicles_dismount(self, region, s);
		return TRUE;
	case CRAFT_PACKET_TRAIN_CONTROL:
	case CRAFT_PACKET_TRAIN_LIGHTS:
	case CRAFT_PACKET_TRAIN_USE:
		return craft_railway_handle(self, region, s, packet);
	case CRAFT_PACKET_GRID_TAKE:
		{
			guint slot;
			guint button;

			g_variant_get(body, "(uu)", &slot, &button);
			craft_grid_inv_take(self, region, s, slot, button);
			return TRUE;
		}
	case CRAFT_PACKET_GRID_PUT:
		{
			guint where;
			guint grid;
			gint x;
			gint y;
			gboolean rot;

			g_variant_get(body, "(uuiib)", &where, &grid, &x, &y, &rot);
			/* Fix: CWE-20 — cells are small numbers; anything else is not from the screen */
			if (x < 0 || y < 0 || x >= CRAFT_GRID_MAX_SIDE || y >= CRAFT_GRID_MAX_SIDE || grid >= CRAFT_GRID_MAX_GRIDS)
				return TRUE;
			craft_grid_inv_put(self, region, s, where, grid, x, y, rot);
			return TRUE;
		}
	case CRAFT_PACKET_GRID_QUICK:
		{
			guint slot;
			guint quick;

			g_variant_get(body, "(uu)", &slot, &quick);
			craft_grid_inv_quick(self, s, slot, quick);
			return TRUE;
		}
	case CRAFT_PACKET_GRID_OPEN:
		{
			gint slot;

			g_variant_get(body, "(i)", &slot);
			if (slot == CRAFT_GRID_TIDY)
				craft_grid_inv_tidy(self, s);
			else
				craft_grid_inv_open_case(self, s, slot);
			return TRUE;
		}
	case CRAFT_PACKET_CLOSE_WINDOW:
		s->container_open = FALSE;
		s->container_vehicle = 0;
		craft_player_return_grid(self, region, s);
		return TRUE;
	case CRAFT_PACKET_CREATIVE_SET:
		{
			guint16 item;
			guint16 count;
			const CraftItemDef *def;
			CraftItemStack st = { 0, 0, 0, 0 };

			g_variant_get(body, "(uqq)", &u, &item, &count);
			def = craft_item_registry_get(self->items, item);
			if (s->mode != CRAFT_GAME_MODE_CREATIVE || (item != CRAFT_ITEM_NONE && def == NULL))
				return TRUE;
			st.item = item;
			st.count = (guint16)((def != NULL) ? MIN(count, def->max_stack) : 0);
			st.damage = 0;
			if (u < CRAFT_INVENTORY_PLAYER_SIZE)
				craft_inventory_set(s->inventory, u, &st);
			else if (u == SLOT_CURSOR && craft_item_stack_is_empty(&st))
				craft_item_stack_clear(&s->cursor);
			else if (u == SLOT_CURSOR)
				s->cursor = st;
			s->inv_dirty = TRUE;
			return TRUE;
		}
	case CRAFT_PACKET_SELECT_SLOT:
		g_variant_get(body, "(u)", &u);
		if (u < CRAFT_INVENTORY_HOTBAR)
			s->selected = u;
		s->digging = FALSE;
		return TRUE;
	case CRAFT_PACKET_DROP:
		{
			gboolean all;

			g_variant_get(body, "(b)", &all);
			s->ground_moved = TRUE;
			handle_drop(self, region, s, all);
			return TRUE;
		}
	case CRAFT_PACKET_ATTACK:
		g_variant_get(body, "(u)", &u);
		handle_attack(self, region, s, u);
		return TRUE;
	case CRAFT_PACKET_SHOOT:
		{
			gdouble yaw;
			gdouble pitch;
			gdouble draw;

			g_variant_get(body, "(ddd)", &yaw, &pitch, &draw);
			craft_combat_shoot(self, region, s, yaw, pitch, draw);
			return TRUE;
		}
	case CRAFT_PACKET_RELOAD:
		craft_combat_reload(self, region, s);
		return TRUE;
	case CRAFT_PACKET_RESPAWN:
		respawn(self, s);
		return TRUE;
	default:
		return FALSE;
	}
}

/* ── the per-tick rules ──────────────────────────────────────────────── */

/* (0.127) no room for it, but a place to wear it; whether it was put on */
static gboolean
dress(
	CraftServer     *self,
	CraftSession    *s,
	CraftItemEntity *item
){
	const CraftItemDef *def = craft_item_registry_get(self->items, craft_item_entity_get_stack(item)->item);
	g_autofree gchar *name = NULL;
	g_autofree gchar *line = NULL;

	if (def == NULL || !craft_grid_inv_dress(self, s, craft_item_entity_get_stack(item)))
		return FALSE;
	craft_item_entity_set_count(item, 0);
	s->ground_moved = TRUE;
	name = craft_recipe_humanize(def->name);
	line = g_strdup_printf("Put on: %s", name);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	return TRUE;
}

/*
 * pick_up:
 *
 * Dropped items close to a living player go into its inventory.
 */
static void
pick_up(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	const CraftItemDef *stays = NULL;
	guint i;

	if (s->mode == CRAFT_GAME_MODE_SPECTATOR)
		return;
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		CraftItemEntity *item;
		gdouble pos[3];
		gdouble dx;
		gdouble dy;
		gdouble dz;
		guint left;

		if (!CRAFT_IS_ITEM_ENTITY(e) || !craft_item_entity_can_pick_up(CRAFT_ITEM_ENTITY(e)))
			continue;
		item = CRAFT_ITEM_ENTITY(e);
		craft_entity_get_position(e, pos);
		dx = pos[0] - s->pos[0];
		dy = pos[1] - (s->pos[1] + 0.5);
		dz = pos[2] - s->pos[2];
		if (dx * dx + dy * dy + dz * dz > PICKUP_RANGE * PICKUP_RANGE)
		{
			/* (stepped back from what they threw away: now it is as any other) */
			if (craft_item_entity_get_thrown_by(item) == s->id)
				craft_item_entity_set_thrown_by(item, 0);
			continue;
		}
		if (craft_item_entity_get_thrown_by(item) == s->id)
			continue;
		/* (0.97) a bag from the ground goes on the back that has none */
		if (craft_item_entity_get_stack(item)->count == 1 && craft_grid_inv_put_on_stack(self, s, craft_item_entity_get_stack(item)))
		{
			craft_item_entity_set_count(item, 0);
			s->ground_moved = TRUE;
			continue;
		}
		/* (0.71) what fits in no grid stays where it lies */
		if (!craft_grid_inv_has_room(self, s, craft_item_entity_get_stack(item)))
		{
			if (dress(self, s, item))
				continue;
			stays = craft_item_registry_get(self->items, craft_item_entity_get_stack(item)->item);
			continue;
		}
		left = craft_inventory_add(s->inventory, craft_item_entity_get_stack(item));
		if (left != craft_item_entity_get_stack(item)->count)
		{
			craft_item_entity_set_count(item, left);
			s->inv_dirty = TRUE;
			s->ground_moved = TRUE;
		}
		else if (!dress(self, s, item))
			stays = craft_item_registry_get(self->items, craft_item_entity_get_stack(item)->item);
	}
	/* (0.97) why it stays there is said, now and then: it looked broken */
	if (stays != NULL && (s->full_told == 0 || region->ticks - s->full_told > 15u * MAX(self->tick_rate, 1u)))
	{
		g_autofree gchar *name = craft_recipe_humanize(stays->name);
		g_autofree gchar *needs = craft_grid_inv_needs(self, s, craft_item_registry_lookup(self->items, stays->name));
		g_autofree gchar *line = (needs != NULL) ? g_strdup_printf("No room for: %s (%s)", name, needs) : g_strdup_printf("No room for: %s", name);

		s->full_told = MAX(region->ticks, 1u);
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	}
}

/* (0.128) names what /Take all/ had to leave, once all its clicks are in */
static void
tell_left(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	g_autoptr(GString) line = NULL;
	guint named = 0;
	guint i;
	guint k;

	if (s->left_n == 0)
		return;
	if (region->ticks >= s->no_room_said)
	{
		line = g_string_new("No room for: ");
		for (i = 0; i < MIN(s->left_n, G_N_ELEMENTS(s->left_items)); i++)
		{
			const CraftItemDef *def = craft_item_registry_get(self->items, s->left_items[i]);
			g_autofree gchar *name = NULL;
			g_autofree gchar *needs = NULL;

			for (k = 0; k < i && s->left_items[k] != s->left_items[i]; k++)
				;
			if (def == NULL || k < i)
				continue;
			name = craft_recipe_humanize(def->name);
			needs = craft_grid_inv_needs(self, s, s->left_items[i]);
			g_string_append_printf(line, "%s%s", (named > 0) ? ", " : "", name);
			if (needs != NULL)
				g_string_append_printf(line, " (%s)", needs);
			named++;
		}
		if (s->left_n > G_N_ELEMENTS(s->left_items))
			g_string_append_printf(line, " and %u more", s->left_n - (guint)G_N_ELEMENTS(s->left_items));
		if (named > 0)
		{
			s->no_room_said = region->ticks + 40;
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line->str));
		}
	}
	s->left_n = 0;
}

/**
 * craft_player_hunger_counts:
 * @still_ticks: how long a player has not stirred
 * @tps: ticks a second
 *
 * Who rests uses a third of the food (0.98): after five seconds without a
 * step or a dig only every third tick counts.
 *
 * Returns: whether this tick counts towards hunger
 */
gboolean
craft_player_hunger_counts(
	guint still_ticks,
	guint tps
){
	return still_ticks < RESTS_AFTER * tps || still_ticks % 3u == 0;
}

/* 0: nothing one collides with, 1: something, 2: leaves (not logs: somebody's
 * floor may be of those) */
static guint
kind_of_cell(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	const gchar *name = lrg_voxel_block_registry_get_name(self->registry, id);

	if (name != NULL && g_str_has_suffix(name, "_leaves"))
		return 2;
	return lrg_voxel_block_registry_is_collidable(self->registry, id) ? 1 : 0;
}

/* where one lands in a column from a height, and whether that is in a tree;
 * FALSE when it is not known, or no place to stand */
static gboolean
lands_at(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             from,
	gint             z,
	gint            *feet,
	gboolean        *in_tree
){
	static const gint side[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
	gint y;
	guint i;

	for (y = from; y > from - 24; y--)
	{
		/* (all that is looked at has to be there: air is what is not loaded, too) */
		if (!lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT))
			return FALSE;
		if (lrg_voxel_fluid_at_point(region->world, x + 0.5, y + 0.5, z + 0.5, NULL) != LRG_VOXEL_AIR)
			return FALSE;
		if (kind_of_cell(self, region, x, y, z) != 0)
			break;
	}
	if (y <= from - 24)
		return FALSE;
	*feet = y + 1;
	*in_tree = kind_of_cell(self, region, x, y, z) == 2;
	for (i = 0; i < G_N_ELEMENTS(side) && !*in_tree; i++)
		*in_tree = kind_of_cell(self, region, x + side[i][0], y + 1, z + side[i][1]) == 2 ||
		           kind_of_cell(self, region, x + side[i][0], y + 2, z + side[i][1]) == 2;
	return TRUE;
}

/*
 * out_of_a_tree:
 *
 * Who is put down at the world's spawn is put on the height of the land, and
 * the generator's height knows no trees: some woke in a crown, walled in by
 * its leaves (0.106).  Once the blocks about them are there, they are set down
 * on the nearest open ground.  Nobody with a bed is moved, nor one who has
 * walked off by themselves.
 */
#define OUT_OF_A_TREE (12)

static void
out_of_a_tree(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	gint x = (gint)floor(s->pos[0]);
	gint y = (gint)floor(s->pos[1]);
	gint z = (gint)floor(s->pos[2]);
	gint feet = 0;
	gint best = G_MAXINT;
	gint to[3] = { 0, 0, 0 };
	gint dx;
	gint dz;
	gboolean tree = FALSE;

	if (s->placed_ticks == 0)
		return;
	s->placed_ticks--;
	if (s->dead || s->vehicle != 0 || s->train != 0 || s->mode == CRAFT_GAME_MODE_SPECTATOR)
	{
		s->placed_ticks = 0;
		return;
	}
	/* (four times a second: it is a few hundred columns) */
	if (s->placed_ticks % MAX(self->tick_rate / 4u, 1u) != 0 || !lands_at(self, region, x, y + 1, z, &feet, &tree))
		return;
	if (!tree)
	{
		s->placed_ticks = 0;
		return;
	}
	for (dx = -OUT_OF_A_TREE; dx <= OUT_OF_A_TREE; dx++)
		for (dz = -OUT_OF_A_TREE; dz <= OUT_OF_A_TREE; dz++)
		{
			gint d = dx * dx + dz * dz;

			/* (from over the crowns: under one is no open ground) */
			if (d >= best || !lands_at(self, region, x + dx, y + 12, z + dz, &feet, &tree) || tree || ABS(feet - y) > 8)
				continue;
			best = d;
			to[0] = x + dx;
			to[1] = feet;
			to[2] = z + dz;
		}
	/* (none yet: more of it may still be loading) */
	if (best == G_MAXINT)
		return;
	s->placed_ticks = 0;
	s->pos[0] = to[0] + 0.5;
	s->pos[1] = to[1];
	s->pos[2] = to[2] + 0.5;
	s->fall_peak = s->pos[1];
	s->airborne = FALSE;
	s->moved = TRUE;
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_TELEPORT, "(ddddd)", s->pos[0], s->pos[1], s->pos[2], s->yaw, s->pitch));
}

/**
 * craft_player_tick: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 *
 * Hunger, regeneration, starving and the void, by difficulty; picking up
 * items; then the inventory and health go to the client if they changed.
 */
void
craft_player_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftDifficulty d = self->level->difficulty;
	guint tps = self->tick_rate;

	if (s->hurt_cooldown > 0)
		s->hurt_cooldown--;
	shelter_tick(self, region, s);
	tell_left(self, region, s);
	craft_car_room_hold(region, s);
	out_of_a_tree(self, region, s);
	/* a rider: out when the vehicle is gone or they died, seated otherwise */
	craft_vehicles_session_tick(self, region, s);
	/* trains (0.48): a rider in their seat, the trains near them, a train's way */
	craft_railway_session_tick(self, region, s);
	/* radiation (0.49): the dose, sickness, the Geiger counter */
	craft_nuclear_session_tick(self, region, s);
	if ((region->ticks + s->id) % MAX(self->tick_rate, 1u) == 0)
		s->hidden = craft_session_wears(self, s, "stealth_suit");
	/* the Moon (0.52): air, the suit's oxygen */
	craft_space_session_tick(self, region, s);
	/* thirst and warmth, where the world mode has them (0.54) */
	craft_needs_session_tick(self, region, s);
	/* a zombie's infection (0.58) */
	craft_zombies_session_tick(self, region, s);
	/* a pocket computer runs while its player carries it (0.39) */
	craft_pocket_session_tick(self, region, s);
	/* reloads and bleeding (0.41) */
	craft_combat_session_tick(self, region, s);
	craft_ears_session_tick(self, region, s);
	craft_gases_session_tick(self, region, s);
	/* the guide (0.71): what they carry, where they are, the night over */
	craft_guide_session_tick(self, s);
	/* standing in a portal, or arriving through one */
	craft_portals_session_tick(self, region, s);
	/* (0.89) */
	craft_cutscenes_session_tick(self, region, s);
	/* the dig's clock; a finish the client sent early lands when it is due */
	if (s->digging)
	{
		s->dig_ticks++;
		if (s->dig_done)
			handle_dig(self, region, s, s->dig[0], s->dig[1], s->dig[2]);
	}
	/* Fix: CWE-863 / CWE-367 (incorrect authorization, check-then-use): a block's window was
	 * checked for a claim only when opened, so one opened before the claim existed, or
	 * before the player was untrusted, kept working through INV_CLICK, CONTAINER_ACTION and
	 * COMPUTER_INPUT: close it once the claim says no (entity windows follow their entity) */
	if (s->container_open && s->container_vehicle == 0 &&
	    ((!craft_claims_allows(self, s->name, s->op, s->container[0], s->container[2], CRAFT_CLAIM_ACTION_USE, NULL) &&
	      craft_economy_vending_stock(craft_region_block_entity_at(region, s->container[0], s->container[1], s->container[2])) == NULL &&
	      !craft_librecoin_is_exchange(craft_region_block_entity_at(region, s->container[0], s->container[1], s->container[2]))) ||
	     /* Fix: CWE-863 / CWE-367 — the same for a hideout: untrusted, or its zone changed, closes the window */
	     !craft_hideout_may_use(self, s, s->container[0], s->container[2])))
	{
		s->container_open = FALSE;
		craft_player_return_grid(self, region, s);
	}
	/* below the world (0.97) nobody is by their own fault, and nobody gets out: the
	 * client waits for ground that is not there, and such a world could not
	 * even be opened again.  Home, with all they have */
	if (!s->dead && s->mode != CRAFT_GAME_MODE_SPECTATOR && s->vehicle == 0 && s->train == 0 && s->pos[1] < self->level->min_y)
	{
		g_message("%s fell out of the world at %.0f %.0f", s->name, s->pos[0], s->pos[2]);
		set_down_home(self, s);
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "You fell out of the world, and are set down at home."));
		return;
	}
	/* time played (0.43: claim budgets), one tick's worth */
	s->played += 1.0 / MAX(self->tick_rate, 1u);
	if (!s->dead)
	{
		pick_up(self, region, s);
		if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
		{
			/* hunger: a point every 40 s (easy 60 s, hard 30 s), none on peaceful */
			guint hunger = (d == CRAFT_DIFFICULTY_EASY) ? 60 : (d == CRAFT_DIFFICULTY_HARD) ? 30 : 40;

			/* who rests uses a third of it (0.98: a night sat out in a shelter
			 * cost thirteen points of food, as much as nine minutes of digging) */
			if (s->digging || fabs(s->pos[0] - s->still_at[0]) + fabs(s->pos[1] - s->still_at[1]) + fabs(s->pos[2] - s->still_at[2]) > 0.05)
			{
				s->still_ticks = 0;
				memcpy(s->still_at, s->pos, sizeof(s->still_at));
			}
			else if (s->still_ticks < G_MAXUINT)
				s->still_ticks++;
			if (d != CRAFT_DIFFICULTY_PEACEFUL && craft_player_hunger_counts(s->still_ticks, tps) &&
			    ++s->food_ticks >= hunger * tps)
			{
				s->food_ticks = 0;
				/* a good meal's saturation goes first (0.42) */
				if (s->saturation >= 1.0)
					s->saturation -= 1.0;
				else
				{
					s->saturation = 0.0;
					s->food = MAX(0.0, s->food - 1.0);
				}
				s->health_dirty = TRUE;
			}
			/* regeneration: every 4 s when well fed, every second on peaceful */
			/* bad air (0.47) halves it */
			if (s->health < 20.0 && (s->food >= 18.0 || d == CRAFT_DIFFICULTY_PEACEFUL) &&
			    ++s->regen_ticks >= (d == CRAFT_DIFFICULTY_PEACEFUL ? 1 : 4) * tps *
			                         (craft_pollution_bad_air(self, (gint)floor(s->pos[0]), (gint)floor(s->pos[2])) ? 2 : 1))
			{
				s->regen_ticks = 0;
				s->health = MIN(20.0, s->health + 1.0);
				s->health_dirty = TRUE;
			}
			/* starving: easy stops at 10, normal at 1, hard kills */
			if (s->food <= 0.0 && ++s->starve_ticks >= 4 * tps)
			{
				gdouble floor_hp = (d == CRAFT_DIFFICULTY_EASY) ? 10.0 : (d == CRAFT_DIFFICULTY_HARD) ? 0.0 : 1.0;

				s->starve_ticks = 0;
				if (s->health > floor_hp)
					craft_player_hurt_by(self, region, s, 1.0, "starvation");
			}
			fluid_effects(self, region, s);
		}
	}
	/* (0.55) the grid inventory put right after anything changed it, and told */
	if (s->grid_on && s->inv_dirty)
	{
		craft_grid_inv_reconcile(self, region, s);
		craft_grid_inv_send(self, s);
	}
	craft_player_send_state(s);
}
