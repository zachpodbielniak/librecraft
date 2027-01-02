/* craft-grid-inv.c - the grid inventory on the server (0.55)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * In a world mode with `inventory: { system: grid }` (or with
 * server.gameplay.inventory: grid), a player carries their things in
 * grids, as in Tarkov: four pockets, the grids of the rig and backpack
 * they wear and of their secure container; every item takes cells by its
 * size (data/gear.yaml) and may be turned.
 *
 * How it is kept.  The game everywhere else works on the player's slot
 * inventory (s->inventory): giving, taking, the held item, crafting.  So
 * that stays the truth of what a player owns, grown to
 * CRAFT_GRID_PLAYER_SLOTS slots, and each slot has a placement
 * (s->place[]) saying where it sits:
 *
 *   slots 0-3    the weapon slots: primary, secondary, holster (guns and
 *                bows) and melee (melee weapons).  The hotbar's first four.
 *   slots 4-8    quick slots: items in the grids bound to hotbar keys 5-9.
 *   slots 9-     the rest of what is in the grids.
 *
 * and the containers worn are in s->gear (rig, backpack, secure).  After
 * anything changes the inventory (any code, any packet), reconcile puts
 * the slots right: an item with no valid place is found room (pockets,
 * rig, backpack), and one with no room falls at the player's feet; a
 * weapon slot holding what is not a weapon of its kind gives it up to the
 * grids.  So the 111 places that give and take from s->inventory stay
 * correct without knowing grids exist.
 *
 * Containers that are not worn (a backpack on the ground, in a chest, on
 * a body; a case in a grid) keep what is in them in the world's container
 * store: their stack's data word is the store's id.  Wearing one unpacks
 * its store entry into the player's slots; taking it off packs them back.
 * An entry exists in one place at a time (unpacking removes it), so a
 * copied stack (creative) opens empty rather than doubling what is inside.
 *
 * The client moves things with three packets: GRID_TAKE (a slot to the
 * cursor), GRID_PUT (the cursor to a place: a grid cell turned or not, a
 * weapon slot, a gear slot, an armour slot, an open case, or the ground)
 * and GRID_QUICK (bind an item to a quick slot).  Crafting and chests
 * still use the classic clicks with the same cursor.  GRID_STATE tells
 * the client the placements, the gear and an open case.
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>

/* ── the container store (the world's; any region thread, its own lock) ─ */

/**
 * craft_grid_store_init: (skip)
 * @self: the server
 */
void
craft_grid_store_init(
	CraftServer *self
){
	g_mutex_init(&self->grid_store_lock);
	self->grid_store = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)g_array_unref);
	self->grid_store_next = 1;
}

/**
 * craft_grid_store_free: (skip)
 * @self: the server
 */
void
craft_grid_store_free(
	CraftServer *self
){
	g_clear_pointer(&self->grid_store, g_hash_table_unref);
	g_mutex_clear(&self->grid_store_lock);
}

/* takes (removes) a container's contents from the store: a new array the caller owns */
static GArray *
store_take(
	CraftServer *self,
	guint32      id
){
	GArray *items = NULL;

	if (id == 0)
		return g_array_new(FALSE, TRUE, sizeof(CraftGridItem));
	g_mutex_lock(&self->grid_store_lock);
	/* stolen: the store no longer has it (or never had: NULL) */
	g_hash_table_steal_extended(self->grid_store, GUINT_TO_POINTER(id), NULL, (gpointer *)&items);
	g_mutex_unlock(&self->grid_store_lock);
	return (items != NULL) ? items : g_array_new(FALSE, TRUE, sizeof(CraftGridItem));
}

/* puts a container's contents into the store (taking @items); an id for a new one */
static guint32
store_put(
	CraftServer *self,
	guint32      id,
	GArray      *items
){
	g_mutex_lock(&self->grid_store_lock);
	if (id == 0)
	{
		do
			id = self->grid_store_next++;
		while (id == 0 || g_hash_table_contains(self->grid_store, GUINT_TO_POINTER(id)));
	}
	if (items != NULL && items->len > 0)
		g_hash_table_replace(self->grid_store, GUINT_TO_POINTER(id), items);
	else
	{
		g_hash_table_remove(self->grid_store, GUINT_TO_POINTER(id));
		if (items != NULL)
			g_array_unref(items);
	}
	g_mutex_unlock(&self->grid_store_lock);
	return id;
}

/* whether a container's store entry holds anything */
static gboolean
store_has(
	CraftServer *self,
	guint32      id
){
	gboolean has;

	if (id == 0)
		return FALSE;
	g_mutex_lock(&self->grid_store_lock);
	has = g_hash_table_contains(self->grid_store, GUINT_TO_POINTER(id));
	g_mutex_unlock(&self->grid_store_lock);
	return has;
}

/**
 * craft_grid_store_count: (skip)
 * @self: the server
 * @id: a container's store id
 *
 * Returns: how many stacks the container holds (tests, the portal)
 */
guint
craft_grid_store_count(
	CraftServer *self,
	guint32      id
){
	GArray *items;
	guint n;

	g_mutex_lock(&self->grid_store_lock);
	items = (id != 0) ? g_hash_table_lookup(self->grid_store, GUINT_TO_POINTER(id)) : NULL;
	n = (items != NULL) ? items->len : 0;
	g_mutex_unlock(&self->grid_store_lock);
	return n;
}

/* ── the player's side ───────────────────────────────────────────────── */

/* whether the player carries a grid inventory */
static gboolean
grid_on(
	CraftSession *s
){
	return s->grid_on && s->gear != NULL;
}

/* the container a placement's `where` names: pockets or the worn gear's, NULL when not worn */
static const CraftGearContainer *
container_of(
	CraftServer  *self,
	CraftSession *s,
	guint         where
){
	const CraftItemStack *g;

	if (self->gear == NULL)
		return NULL;
	if (where == CRAFT_GRID_AT_POCKETS)
		return craft_gear_table_pockets(self->gear);
	if (where < CRAFT_GRID_AT_RIG || where > CRAFT_GRID_AT_SECURE)
		return NULL;
	g = craft_inventory_get(s->gear, where - CRAFT_GRID_AT_RIG);
	return craft_item_stack_is_empty(g) ? NULL : craft_gear_table_container(self->gear, g->item);
}

/* the items placed in a container's grids, as CraftGridItem (index in the array = order), and their slots */
static guint
placed_in(
	CraftServer   *self,
	CraftSession  *s,
	guint          where,
	CraftGridItem *out,
	guint         *slots,
	guint          max
){
	guint n = 0;
	guint i;

	for (i = CRAFT_GRID_WEAPON_SLOTS; i < craft_inventory_get_size(s->inventory) && n < max; i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);

		if (craft_item_stack_is_empty(st) || s->place[i].where != where)
			continue;
		out[n].stack = *st;
		out[n].size = craft_gear_table_size_of(self->gear, st->item);
		out[n].grid = s->place[i].grid;
		out[n].x = s->place[i].x;
		out[n].y = s->place[i].y;
		out[n].rotated = s->place[i].rotated;
		if (slots != NULL)
			slots[n] = i;
		n++;
	}
	return n;
}

/* whether @item may sit in weapon slot @k: guns and bows in 0-2, tools in 1 as
 * well, melee weapons in 3 */
static gboolean
suits_weapon_slot(
	CraftServer *self,
	guint16      item,
	guint        k
){
	if (self->combat == NULL)
		return FALSE;
	/* (0.122: a pickaxe, an axe, a shovel or a hoe is slung over the back where
	 * the second long gun goes.  It fits no rig, and whoever had a bat or a
	 * crowbar for the zombies could not carry one at all without a backpack) */
	if (k == CRAFT_GRID_WEAPON_BACK && craft_combat_table_gun(self->combat, item) == NULL)
	{
		const CraftItemDef *def = craft_item_registry_get(self->items, item);

		return def != NULL && def->kind == CRAFT_ITEM_KIND_TOOL && def->tool != CRAFT_TOOL_NONE && def->tool != CRAFT_TOOL_SWORD;
	}
	if (k < CRAFT_GRID_WEAPON_MELEE)
		return craft_combat_table_gun(self->combat, item) != NULL;
	return craft_combat_table_weapon(self->combat, item) != NULL;
}

/* a free slot of the player's inventory from 9 on, or -1 */
static gint
free_slot(
	CraftSession *s
){
	guint i;

	for (i = CRAFT_GRID_FIRST_LOOSE; i < craft_inventory_get_size(s->inventory); i++)
		if (craft_item_stack_is_empty(craft_inventory_get(s->inventory, i)))
			return (gint)i;
	return -1;
}

/* space_for: where @st would go in the pockets, rig, then backpack; FALSE without room */
static gboolean
space_for(
	CraftServer          *self,
	CraftSession         *s,
	const CraftItemStack *st,
	CraftGridPlace       *out
){
	static const guint order[] = { CRAFT_GRID_AT_POCKETS, CRAFT_GRID_AT_RIG, CRAFT_GRID_AT_BACKPACK };
	CraftGridSize size = craft_gear_table_size_of(self->gear, st->item);
	const CraftGearContainer *inner = craft_gear_table_container(self->gear, st->item);
	guint k;

	/* a rig or backpack with things in it is worn or carried in the hand, not folded into a grid */
	if (inner != NULL && inner->kind != CRAFT_GEAR_KIND_CASE && store_has(self, st->data))
		return FALSE;
	for (k = 0; k < G_N_ELEMENTS(order); k++)
	{
		const CraftGearContainer *c = container_of(self, s, order[k]);
		CraftGridItem placed[CRAFT_GRID_PLAYER_SLOTS];
		guint n;
		guint g;
		guint x;
		guint y;
		gboolean rot;

		if (c == NULL || !craft_gear_table_accepts(self->gear, c, st->item))
			continue;
		n = placed_in(self, s, order[k], placed, NULL, G_N_ELEMENTS(placed));
		if (craft_grid_find_space(c, placed, n, size, &g, &x, &y, &rot))
		{
			out->where = (guint8)order[k];
			out->grid = (guint8)g;
			out->x = (guint8)x;
			out->y = (guint8)y;
			out->rotated = rot;
			return TRUE;
		}
	}
	return FALSE;
}

/* finds room for slot @i's stack in the pockets, rig, then backpack; FALSE without */
static gboolean
find_room(
	CraftServer  *self,
	CraftSession *s,
	guint         i
){
	return space_for(self, s, craft_inventory_get(s->inventory, i), &s->place[i]);
}

/* one loose stack on its way to a new place */
typedef struct
{
	guint          slot;
	CraftGridSize  size;
	guint16        item;
	CraftGridPlace at;
} Loose;

/* the biggest first, then the longest; what is the same lies together */
static gint
bigger_first(
	gconstpointer a,
	gconstpointer b
){
	const Loose *p = a;
	const Loose *q = b;
	guint ap = (guint)p->size.w * p->size.h;
	guint aq = (guint)q->size.w * q->size.h;

	if (ap != aq)
		return (ap > aq) ? -1 : 1;
	if (MAX(p->size.w, p->size.h) != MAX(q->size.w, q->size.h))
		return (MAX(p->size.w, p->size.h) > MAX(q->size.w, q->size.h)) ? -1 : 1;
	if (p->item != q->item)
		return (p->item < q->item) ? -1 : 1;
	return (p->slot < q->slot) ? -1 : 1;
}

/*
 * repack:
 *
 * Lays everything in the pockets, the rig and the backpack out anew, the
 * biggest first (0.97): six free cells here and there are no place for a
 * pickaxe, side by side they are.  @extra is a slot with no place yet that
 * has to go in as well, or -1; @asked is something in no slot at all: then it
 * is only found out whether it would fit, and nothing moves.  The secure
 * container is left as it is: what is in there was chosen.  Nothing changes
 * unless all of it fits.
 *
 * Returns: whether it did
 */
static gboolean
repack(
	CraftServer  *self,
	CraftSession *s,
	gint          extra,
	const CraftItemStack *asked
){
	static const guint order[] = { CRAFT_GRID_AT_BACKPACK, CRAFT_GRID_AT_RIG, CRAFT_GRID_AT_POCKETS };
	Loose all[CRAFT_GRID_PLAYER_SLOTS + 1];
	CraftGridItem placed[G_N_ELEMENTS(order)][CRAFT_GRID_PLAYER_SLOTS + 1];
	guint n_placed[G_N_ELEMENTS(order)] = { 0, 0, 0 };
	guint n = 0;
	guint i;
	guint k;

	for (i = CRAFT_GRID_WEAPON_SLOTS; i < craft_inventory_get_size(s->inventory) && n < CRAFT_GRID_PLAYER_SLOTS; i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);
		guint w = s->place[i].where;

		if (craft_item_stack_is_empty(st) ||
		    ((gint)i != extra && w != CRAFT_GRID_AT_POCKETS && w != CRAFT_GRID_AT_RIG && w != CRAFT_GRID_AT_BACKPACK))
			continue;
		if ((gint)i == extra)
		{
			const CraftGearContainer *inner = craft_gear_table_container(self->gear, st->item);

			/* (as space_for(): a full bag is not folded into a grid) */
			if (inner != NULL && inner->kind != CRAFT_GEAR_KIND_CASE && store_has(self, st->data))
				return FALSE;
		}
		all[n].slot = i;
		all[n].item = st->item;
		all[n].size = craft_gear_table_size_of(self->gear, st->item);
		memset(&all[n].at, 0, sizeof(all[n].at));
		n++;
	}
	if (asked != NULL)
	{
		const CraftGearContainer *inner = craft_gear_table_container(self->gear, asked->item);

		if (inner != NULL && inner->kind != CRAFT_GEAR_KIND_CASE && store_has(self, asked->data))
			return FALSE;
		all[n].slot = G_MAXUINT;
		all[n].item = asked->item;
		all[n].size = craft_gear_table_size_of(self->gear, asked->item);
		memset(&all[n].at, 0, sizeof(all[n].at));
		n++;
	}
	qsort(all, n, sizeof(Loose), bigger_first);
	for (i = 0; i < n; i++)
	{
		gboolean found = FALSE;

		/* small things into the pockets, so that the bags keep their room */
		for (k = 0; k < G_N_ELEMENTS(order) && !found; k++)
		{
			guint o = (all[i].size.w * all[i].size.h == 1) ? (guint)G_N_ELEMENTS(order) - 1 - k : k;
			const CraftGearContainer *c = container_of(self, s, order[o]);
			CraftGridItem *p;
			guint g;
			guint x;
			guint y;
			gboolean rot;

			if (c == NULL || !craft_gear_table_accepts(self->gear, c, all[i].item) ||
			    !craft_grid_find_space(c, placed[o], n_placed[o], all[i].size, &g, &x, &y, &rot))
				continue;
			p = &placed[o][n_placed[o]++];
			p->stack = (all[i].slot == G_MAXUINT) ? *asked : *craft_inventory_get(s->inventory, all[i].slot);
			p->size = all[i].size;
			p->grid = g;
			p->x = x;
			p->y = y;
			p->rotated = rot;
			all[i].at.where = (guint8)order[o];
			all[i].at.grid = (guint8)g;
			all[i].at.x = (guint8)x;
			all[i].at.y = (guint8)y;
			all[i].at.rotated = rot;
			found = TRUE;
		}
		if (!found)
			return FALSE;
	}
	for (i = 0; asked == NULL && i < n; i++)
		s->place[all[i].slot] = all[i].at;
	return TRUE;
}

/*
 * room_if_tidy:
 *
 * Whether @stack would fit once everything has moved up.  Asked for whatever
 * lies about a player, tick after tick: a no is remembered until what they
 * carry, or where, has changed.
 */
static gboolean
room_if_tidy(
	CraftServer          *self,
	CraftSession         *s,
	const CraftItemStack *stack
){
	static const guint where[] = { CRAFT_GRID_AT_BACKPACK, CRAFT_GRID_AT_RIG, CRAFT_GRID_AT_POCKETS };
	const CraftGearContainer *inner = craft_gear_table_container(self->gear, stack->item);
	CraftGridSize size = craft_gear_table_size_of(self->gear, stack->item);
	guint32 sum = 2166136261u;
	guint cells = 0;
	guint used = 0;
	guint i;
	guint g;

	/* a bag with things in it goes into no grid, however tidy; an empty one of
	 * the same kind may, so that is no answer to remember */
	if (inner != NULL && inner->kind != CRAFT_GEAR_KIND_CASE && store_has(self, stack->data))
		return FALSE;
	/* too few free cells in all: no need to lay anything out */
	for (i = 0; i < G_N_ELEMENTS(where); i++)
	{
		const CraftGearContainer *c = container_of(self, s, where[i]);

		for (g = 0; c != NULL && g < c->n_grids; g++)
			cells += (guint)c->grids[g].w * c->grids[g].h;
	}
	for (i = CRAFT_GRID_WEAPON_SLOTS; i < craft_inventory_get_size(s->inventory); i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);
		CraftGridSize one;

		if (craft_item_stack_is_empty(st) || s->place[i].where == CRAFT_GRID_AT_SECURE || s->place[i].where == CRAFT_GRID_AT_NONE)
			continue;
		one = craft_gear_table_size_of(self->gear, st->item);
		used += (guint)one.w * one.h;
	}
	if (used + (guint)size.w * size.h > cells)
		return FALSE;
	for (i = CRAFT_GRID_WEAPON_SLOTS; i < craft_inventory_get_size(s->inventory); i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);

		sum = (sum ^ (craft_item_stack_is_empty(st) ? 0u : st->item)) * 16777619u;
		sum = (sum ^ s->place[i].where) * 16777619u;
	}
	for (i = 0; i < craft_inventory_get_size(s->gear); i++)
		sum = (sum ^ craft_inventory_get(s->gear, i)->item) * 16777619u;
	if (s->tidy_no_sum != sum)
	{
		s->tidy_no_sum = sum;
		s->tidy_no_n = 0;
	}
	for (i = 0; i < MIN(s->tidy_no_n, G_N_ELEMENTS(s->tidy_no)); i++)
		if (s->tidy_no[i] == stack->item)
			return FALSE;
	if (repack(self, s, -1, stack))
		return TRUE;
	s->tidy_no[s->tidy_no_n++ % G_N_ELEMENTS(s->tidy_no)] = stack->item;
	return FALSE;
}

/**
 * craft_grid_inv_tidy: (skip)
 * @self: the server
 * @s: a player
 *
 * GRID_OPEN with CRAFT_GRID_TIDY: half stacks of the same go together, and
 * everything in the pockets, the rig and the backpack moves up (0.97).  The
 * quick slots stay what they are bound to.
 */
void
craft_grid_inv_tidy(
	CraftServer  *self,
	CraftSession *s
){
	guint size;
	guint i;
	guint k;

	if (!grid_on(s))
		return;
	size = craft_inventory_get_size(s->inventory);
	for (i = CRAFT_GRID_WEAPON_SLOTS; i < size; i++)
	{
		CraftItemStack to = *craft_inventory_get(s->inventory, i);
		const CraftItemDef *def = craft_item_stack_is_empty(&to) ? NULL : craft_item_registry_get(self->items, to.item);

		if (def == NULL || s->place[i].where == CRAFT_GRID_AT_SECURE)
			continue;
		for (k = MAX(i + 1, CRAFT_GRID_FIRST_LOOSE); k < size && to.count < def->max_stack; k++)
		{
			CraftItemStack from = *craft_inventory_get(s->inventory, k);
			guint n;

			if (craft_item_stack_is_empty(&from) || from.item != to.item || from.data != to.data || from.damage != to.damage ||
			    s->place[k].where == CRAFT_GRID_AT_SECURE)
				continue;
			n = MIN((guint)from.count, (guint)def->max_stack - to.count);
			to.count = (guint16)(to.count + n);
			from.count = (guint16)(from.count - n);
			craft_inventory_set(s->inventory, i, &to);
			craft_inventory_set(s->inventory, k, (from.count > 0) ? &from : NULL);
			if (from.count == 0)
				memset(&s->place[k], 0, sizeof(s->place[k]));
		}
	}
	(void)repack(self, s, -1, NULL);
	s->inv_dirty = TRUE;
}

/* (further down) */
static gint lesser_tool (CraftServer *self, CraftSession *s, guint16 item);

/**
 * craft_grid_inv_has_room: (skip)
 * @self: the server
 * @s: a player
 * @stack: something lying about
 *
 * Whether picking @stack up would leave any of it with them (0.71).
 * Without asking, what fits nowhere is picked up, falls at their feet and
 * is picked up again, for ever.
 *
 * Returns: %TRUE also for a player with the classic inventory (its slots
 *   decide)
 */
gboolean
craft_grid_inv_has_room(
	CraftServer          *self,
	CraftSession         *s,
	const CraftItemStack *stack
){
	const CraftItemDef *def;
	CraftGridPlace at;
	guint i;

	if (!grid_on(s))
		return TRUE;
	def = craft_item_registry_get(self->items, stack->item);
	for (i = 0; i < craft_inventory_get_size(s->inventory); i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);

		/* onto a stack of the same, or an empty weapon slot it suits */
		if (craft_item_stack_is_empty(st))
		{
			if (i < CRAFT_GRID_WEAPON_SLOTS && suits_weapon_slot(self, stack->item, i))
				return TRUE;
		}
		else if (st->item == stack->item && st->data == stack->data && st->damage == stack->damage && def != NULL &&
		         st->count < def->max_stack)
			return TRUE;
	}
	/* (0.130) or changes places with a lesser one of its kind */
	if (stack->count == 1 && lesser_tool(self, s, stack->item) >= 0)
		return TRUE;
	/* (0.97) or would, with everything moved up: then it is, once it is in */
	return space_for(self, s, stack, &at) || room_if_tidy(self, s, stack);
}

/* moves slot @from's stack to slot @to (empty), with its placement */
static void
move_slot(
	CraftSession *s,
	guint         from,
	guint         to
){
	CraftItemStack st = *craft_inventory_get(s->inventory, from);

	craft_inventory_set(s->inventory, to, &st);
	craft_inventory_set(s->inventory, from, NULL);
	s->place[to] = s->place[from];
	memset(&s->place[from], 0, sizeof(s->place[from]));
}

/**
 * craft_grid_inv_place_hand: (skip)
 * @self: the server
 * @s: a grid player whose selected slot is empty
 * @stack: what goes into their hand
 *
 * Puts @stack into the selected slot, with a place of its own in the grids
 * (or in the weapon slot, if it is a weapon of that kind).  Nothing changes
 * when there is none.
 *
 * Returns: whether it has a place
 */
gboolean
craft_grid_inv_place_hand(
	CraftServer          *self,
	CraftSession         *s,
	const CraftItemStack *stack
){
	guint slot = s->selected;

	if (craft_item_stack_is_empty(stack))
		return FALSE;
	if (slot < CRAFT_GRID_WEAPON_SLOTS)
	{
		if (!suits_weapon_slot(self, stack->item, slot))
			return FALSE;
		craft_inventory_set(s->inventory, slot, stack);
		s->place[slot].where = CRAFT_GRID_AT_WEAPON;
		return TRUE;
	}
	craft_inventory_set(s->inventory, slot, stack);
	if (find_room(self, s, slot) || repack(self, s, (gint)slot, NULL))
		return TRUE;
	craft_inventory_set(s->inventory, slot, NULL);
	memset(&s->place[slot], 0, sizeof(s->place[slot]));
	return FALSE;
}

/*
 * into_the_hand:
 *
 * What has no room in the grids but would do in the melee slot goes there,
 * when something smaller is in it that has room (0.97): a pickaxe is two by
 * three and fits no rig, and whoever had no backpack could make one after the
 * other and saw each fall at their feet, for a pocket knife.
 *
 * Returns: whether the two changed places
 */
static gboolean
into_the_hand(
	CraftServer  *self,
	CraftSession *s,
	guint         i
){
	CraftItemStack big = *craft_inventory_get(s->inventory, i);
	CraftItemStack small = *craft_inventory_get(s->inventory, CRAFT_GRID_WEAPON_MELEE);
	const CraftItemDef *a = craft_item_registry_get(self->items, big.item);
	const CraftItemDef *b = craft_item_stack_is_empty(&small) ? NULL : craft_item_registry_get(self->items, small.item);
	CraftGridSize as = craft_gear_table_size_of(self->gear, big.item);
	CraftGridSize bs;
	g_autofree gchar *an = NULL;
	g_autofree gchar *bn = NULL;
	g_autofree gchar *line = NULL;

	if (a == NULL || b == NULL || big.count != 1 || !suits_weapon_slot(self, big.item, CRAFT_GRID_WEAPON_MELEE) || suits_weapon_slot(self, big.item, 0))
		return FALSE;
	bs = craft_gear_table_size_of(self->gear, small.item);
	/* (a good weapon stays: it is what one has against the next zombie, and
	 * all that comes back with them when they die) */
	if ((guint)bs.w * bs.h >= (guint)as.w * as.h || b->damage >= a->damage + 2)
		return FALSE;
	craft_inventory_set(s->inventory, CRAFT_GRID_WEAPON_MELEE, &big);
	craft_inventory_set(s->inventory, i, &small);
	if (!find_room(self, s, i) && !repack(self, s, (gint)i, NULL))
	{
		craft_inventory_set(s->inventory, CRAFT_GRID_WEAPON_MELEE, &small);
		craft_inventory_set(s->inventory, i, &big);
		return FALSE;
	}
	s->place[CRAFT_GRID_WEAPON_MELEE].where = CRAFT_GRID_AT_WEAPON;
	an = craft_recipe_humanize(a->name);
	bn = craft_recipe_humanize(b->name);
	line = g_strdup_printf("%s: it fits only where the %s was, which is put away.", an, bn);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	return TRUE;
}

/*
 * over_the_back:
 *
 * A tool that has no room in the grids is slung over the back, when nothing
 * is there (0.122).
 *
 * Returns: whether it was
 */
static gboolean
over_the_back(
	CraftServer  *self,
	CraftSession *s,
	guint         i
){
	const CraftItemStack *st = craft_inventory_get(s->inventory, i);

	if (st->count != 1 || suits_weapon_slot(self, st->item, 0) || !suits_weapon_slot(self, st->item, CRAFT_GRID_WEAPON_BACK) ||
	    !craft_item_stack_is_empty(craft_inventory_get(s->inventory, CRAFT_GRID_WEAPON_BACK)))
		return FALSE;
	move_slot(s, i, CRAFT_GRID_WEAPON_BACK);
	s->place[CRAFT_GRID_WEAPON_BACK].where = CRAFT_GRID_AT_WEAPON;
	return TRUE;
}

/* where the player has a lesser one of the tool @item is, whose place it could
 * take: a wooden pickaxe where a stone one comes.  Over the back before in the
 * grids, and there only where the two are as big as each other; -1 for none */
static gint
lesser_tool(
	CraftServer  *self,
	CraftSession *s,
	guint16       item
){
	const CraftItemDef *now = craft_item_registry_get(self->items, item);
	const CraftGridSize size = craft_gear_table_size_of(self->gear, item);
	guint k;

	if (now == NULL || now->kind != CRAFT_ITEM_KIND_TOOL || now->tool == CRAFT_TOOL_NONE || now->tool == CRAFT_TOOL_SWORD)
		return -1;
	for (k = CRAFT_GRID_WEAPON_BACK; k < craft_inventory_get_size(s->inventory); k++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, k);
		const CraftItemDef *old = craft_item_stack_is_empty(st) ? NULL : craft_item_registry_get(self->items, st->item);
		CraftGridSize was;

		/* (the other weapon slots are for what one fights with) */
		if (old == NULL || (k != CRAFT_GRID_WEAPON_BACK && k < CRAFT_GRID_WEAPON_SLOTS) || s->place[k].where == CRAFT_GRID_AT_NONE ||
		    s->place[k].where == CRAFT_GRID_AT_SECURE || old->kind != CRAFT_ITEM_KIND_TOOL || old->tool != now->tool || now->tier <= old->tier)
			continue;
		was = craft_gear_table_size_of(self->gear, st->item);
		if (k == CRAFT_GRID_WEAPON_BACK ? suits_weapon_slot(self, item, k) : (was.w == size.w && was.h == size.h))
			return (gint)k;
	}
	return -1;
}

/*
 * takes_its_place:
 *
 * A better tool of the same kind that has no room changes places with the
 * lesser one (0.130 over the back, 0.133 in the grids).  After a death, with no
 * backpack, the wooden pickaxe hung there, and every stone one that was made
 * fell to the ground; with a shotgun there it lay in the bag, and they fell as
 * before.  Slot @i holds the lesser one afterwards, which has no place yet.
 *
 * Returns: whether the two changed places
 */
static gboolean
takes_its_place(
	CraftServer  *self,
	CraftSession *s,
	guint         i
){
	CraftItemStack good = *craft_inventory_get(s->inventory, i);
	gint at = (good.count == 1) ? lesser_tool(self, s, good.item) : -1;
	CraftItemStack less;
	g_autofree gchar *an = NULL;
	g_autofree gchar *bn = NULL;
	g_autofree gchar *line = NULL;

	if (at < 0)
		return FALSE;
	less = *craft_inventory_get(s->inventory, (guint)at);
	craft_inventory_set(s->inventory, (guint)at, &good);
	craft_inventory_set(s->inventory, i, &less);
	memset(&s->place[i], 0, sizeof(s->place[i]));
	an = craft_recipe_humanize(craft_item_registry_get(self->items, good.item)->name);
	bn = craft_recipe_humanize(craft_item_registry_get(self->items, less.item)->name);
	line = g_strdup_printf("%s: it takes the place of the %s%s.", an, bn, (at == CRAFT_GRID_WEAPON_BACK) ? " over your back" : "");
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	return TRUE;
}

/* whether @item is of use in the hand: food, drink, medicine, a tool, a
 * light, a bed.  Weapons have slots of their own */
static gboolean
handy(
	CraftServer *self,
	guint16      item
){
	const CraftItemDef *def = craft_item_registry_get(self->items, item);

	if (def == NULL)
		return FALSE;
	return def->kind == CRAFT_ITEM_KIND_FOOD || def->kind == CRAFT_ITEM_KIND_TOOL || def->heal > 0.0 || craft_needs_is_drink(self, item) ||
	       strcmp(def->name, "bed") == 0 || strstr(def->name, "torch") != NULL || strstr(def->name, "lantern") != NULL ||
	       strcmp(def->name, "flashlight") == 0;
}

/*
 * to_the_toolbar:
 *
 * What was just picked up or given and is of use in the hand gets a key
 * (0.119), when one is free or has only some material on it: who had torches
 * and a bed in their pack found no way to get them into their hand.  One kind
 * has one key, and what somebody put there themself and is of use stays.
 */
static void
to_the_toolbar(
	CraftServer  *self,
	CraftSession *s,
	guint         slot
){
	guint16 item = craft_inventory_get(s->inventory, slot)->item;
	gint to = -1;
	guint k;

	if (slot < CRAFT_GRID_FIRST_LOOSE || !handy(self, item))
		return;
	for (k = CRAFT_GRID_WEAPON_SLOTS; k < CRAFT_GRID_FIRST_LOOSE; k++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, k);
		const CraftItemDef *def = craft_item_stack_is_empty(st) ? NULL : craft_item_registry_get(self->items, st->item);

		if (def != NULL && st->item == item)
			return;
		if (to < 0 && (def == NULL || (def->kind == CRAFT_ITEM_KIND_MATERIAL && !handy(self, st->item) && !suits_weapon_slot(self, st->item, 0) &&
		                               !suits_weapon_slot(self, st->item, CRAFT_GRID_WEAPON_MELEE) && k != s->selected)))
			to = (gint)k;
	}
	if (to >= 0)
		craft_grid_inv_quick(self, s, slot, (guint)to);
}

/**
 * craft_grid_inv_reconcile: (skip)
 * @self: the server
 * @region: (nullable): the player's region (its thread); without one,
 *   what has no room stays for the next time
 * @s: a player
 *
 * Puts the player's slots right after anything changed them: empty slots
 * have no place; a weapon slot holds only its kind of weapon; everything
 * else sits somewhere valid in a grid, not over anything else, or is
 * found room, or falls at the player's feet.
 *
 * Returns: whether anything moved
 */
gboolean
craft_grid_inv_reconcile(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	guint size;
	guint i;
	gboolean moved = FALSE;
	CraftGridItem kept[6][CRAFT_GRID_PLAYER_SLOTS];
	guint n_kept[6] = { 0, 0, 0, 0, 0, 0 };

	if (!grid_on(s))
		return FALSE;
	size = craft_inventory_get_size(s->inventory);
	/* 0. what is no weapon out of the weapon slots first (0.119): a handful of
	 * things given at once filled them, and the bat that came with a torch found
	 * the torch in its place and fell at the player's feet */
	for (i = 0; i < CRAFT_GRID_WEAPON_SLOTS; i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);
		gint to;

		if (craft_item_stack_is_empty(st) || suits_weapon_slot(self, st->item, 0) || suits_weapon_slot(self, st->item, CRAFT_GRID_WEAPON_MELEE) ||
		    (to = free_slot(s)) < 0)
			continue;
		memset(&s->place[i], 0, sizeof(s->place[i]));
		move_slot(s, i, (guint)to);
		moved = TRUE;
	}
	/* 1. empty slots have no place; a weapon slot keeps only its weapon */
	for (i = 0; i < size; i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);

		if (craft_item_stack_is_empty(st))
		{
			memset(&s->place[i], 0, sizeof(s->place[i]));
			continue;
		}
		if (i < CRAFT_GRID_WEAPON_SLOTS)
		{
			guint k;

			if (suits_weapon_slot(self, st->item, i))
			{
				s->place[i].where = CRAFT_GRID_AT_WEAPON;
				continue;
			}
			/* a weapon given or picked up into the wrong weapon slot goes to an empty one it suits */
			for (k = 0; k < CRAFT_GRID_WEAPON_SLOTS; k++)
				if (k != i && craft_item_stack_is_empty(craft_inventory_get(s->inventory, k)) && suits_weapon_slot(self, st->item, k))
					break;
			if (k < CRAFT_GRID_WEAPON_SLOTS)
			{
				move_slot(s, i, k);
				s->place[k].where = CRAFT_GRID_AT_WEAPON;
				moved = TRUE;
				continue;
			}
			{
				gint to = free_slot(s);

				if (to >= 0)
				{
					memset(&s->place[i], 0, sizeof(s->place[i]));
					move_slot(s, i, (guint)to);
					moved = TRUE;
				}
			}
		}
	}
	/* 2. the rest: keep a valid place over nothing kept before it; the others are placed after */
	for (i = CRAFT_GRID_WEAPON_SLOTS; i < size; i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);
		const CraftGearContainer *c;
		guint w = s->place[i].where;
		CraftGridSize sz;

		if (craft_item_stack_is_empty(st))
			continue;
		c = (w >= CRAFT_GRID_AT_POCKETS && w <= CRAFT_GRID_AT_SECURE) ? container_of(self, s, w) : NULL;
		sz = craft_gear_table_size_of(self->gear, st->item);
		if (c != NULL && craft_gear_table_accepts(self->gear, c, st->item) &&
		    craft_grid_fits(c, kept[w], n_kept[w], -1, sz, s->place[i].grid, s->place[i].x, s->place[i].y, s->place[i].rotated))
		{
			CraftGridItem *k = &kept[w][n_kept[w]++];

			k->stack = *st;
			k->size = sz;
			k->grid = s->place[i].grid;
			k->x = s->place[i].x;
			k->y = s->place[i].y;
			k->rotated = s->place[i].rotated;
			continue;
		}
		memset(&s->place[i], 0, sizeof(s->place[i]));
	}
	/* 3. what has no place finds room, or falls */
	for (i = CRAFT_GRID_WEAPON_SLOTS; i < size; i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);

		if (craft_item_stack_is_empty(st) || s->place[i].where != CRAFT_GRID_AT_NONE)
			continue;
		moved = TRUE;
		if (!find_room(self, s, i) && !repack(self, s, (gint)i, NULL) && over_the_back(self, s, i))
			continue;
		if (s->place[i].where != CRAFT_GRID_AT_NONE || into_the_hand(self, s, i))
		{
			to_the_toolbar(self, s, i);
			continue;
		}
		/* (the lesser tool may be smaller, or falls in its stead) */
		if (region != NULL && takes_its_place(self, s, i) && (find_room(self, s, i) || repack(self, s, (gint)i, NULL)))
			continue;
		if (region != NULL)
		{
			CraftItemStack drop = *st;
			gdouble at[3] = { s->pos[0], s->pos[1] + 1.0, s->pos[2] };

			craft_inventory_set(s->inventory, i, NULL);
			craft_region_spawn_item(self, region, at, &drop, NULL);
			s->ground_moved = TRUE;
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "No room: it fell at your feet."));
			/* (said once: that it lies there comes later, when they stand on it again) */
			s->full_told = MAX(region->ticks, 1u);
		}
	}
	if (moved)
		s->inv_dirty = TRUE;
	return moved;
}

/* packs the worn container in gear slot @k: its slots' stacks into the store under its id */
static void
pack(
	CraftServer  *self,
	CraftSession *s,
	guint         k
){
	CraftItemStack g = *craft_inventory_get(s->gear, k);
	GArray *items = g_array_new(FALSE, TRUE, sizeof(CraftGridItem));
	guint where = CRAFT_GRID_AT_RIG + k;
	guint i;

	if (craft_item_stack_is_empty(&g))
	{
		g_array_unref(items);
		return;
	}
	for (i = CRAFT_GRID_WEAPON_SLOTS; i < craft_inventory_get_size(s->inventory); i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);
		CraftGridItem it;

		if (craft_item_stack_is_empty(st) || s->place[i].where != where)
			continue;
		memset(&it, 0, sizeof(it));
		it.stack = *st;
		it.size = craft_gear_table_size_of(self->gear, st->item);
		it.grid = s->place[i].grid;
		it.x = s->place[i].x;
		it.y = s->place[i].y;
		it.rotated = s->place[i].rotated;
		g_array_append_val(items, it);
		craft_inventory_set(s->inventory, i, NULL);
		memset(&s->place[i], 0, sizeof(s->place[i]));
	}
	/* an open case inside it closes */
	if (s->open_case >= 0 && craft_item_stack_is_empty(craft_inventory_get(s->inventory, (guint)s->open_case)))
		s->open_case = -1;
	g.data = store_put(self, g.data, items);
	craft_inventory_set(s->gear, k, &g);
}

/* unpacks the container now in gear slot @k: its store entry into free slots; FALSE (and nothing changed) without room */
static gboolean
unpack(
	CraftServer  *self,
	CraftSession *s,
	guint         k
){
	CraftItemStack g = *craft_inventory_get(s->gear, k);
	GArray *items = store_take(self, g.data);
	guint free = 0;
	guint i;

	for (i = CRAFT_GRID_FIRST_LOOSE; i < craft_inventory_get_size(s->inventory); i++)
		if (craft_item_stack_is_empty(craft_inventory_get(s->inventory, i)))
			free++;
	if (free < items->len)
	{
		store_put(self, g.data, items);
		return FALSE;
	}
	for (i = 0; i < items->len; i++)
	{
		CraftGridItem *it = &g_array_index(items, CraftGridItem, i);
		gint to = free_slot(s);

		craft_inventory_set(s->inventory, (guint)to, &it->stack);
		s->place[to].where = (guint8)(CRAFT_GRID_AT_RIG + k);
		s->place[to].grid = it->grid;
		s->place[to].x = it->x;
		s->place[to].y = it->y;
		s->place[to].rotated = it->rotated;
	}
	g_array_unref(items);
	return TRUE;
}

/**
 * craft_grid_inv_enable: (skip)
 * @self: the server
 * @s: a new player, before their file is read
 *
 * Gives a player the grid inventory when the world has one: the slots,
 * the gear and an empty placement for each.
 */
void
craft_grid_inv_enable(
	CraftServer  *self,
	CraftSession *s
){
	g_clear_object(&s->inventory);
	s->inventory = craft_inventory_new(CRAFT_GRID_PLAYER_SLOTS, self->items);
	g_clear_object(&s->gear);
	s->gear = craft_inventory_new(CRAFT_GRID_GEAR_SLOTS, self->items);
	memset(s->place, 0, sizeof(s->place));
	s->open_case = -1;
	s->grid_on = TRUE;
}

/**
 * craft_grid_inv_wanted: (skip)
 * @self: the server
 *
 * Returns: whether this world's players carry the grid inventory:
 *   server.gameplay.inventory grid, or mode and the world mode's is grid
 */
gboolean
craft_grid_inv_wanted(
	CraftServer *self
){
	g_autofree gchar *how = craft_config_get_string(self->config, "server.gameplay.inventory");
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);

	if (self->gear == NULL)
		return FALSE;
	if (g_strcmp0(how, "grid") == 0)
		return TRUE;
	if (g_strcmp0(how, "classic") == 0)
		return FALSE;
	return ms != NULL && ms->inventory == CRAFT_INVENTORY_SYSTEM_GRID;
}

/**
 * craft_grid_inv_give_secure: (skip)
 * @self: the server
 * @s: a player
 *
 * A player without a secure container gets the mode's (first join, or
 * after a world changes modes).  Stale store entries under worn gear's
 * ids are dropped first (see the comment inside).
 */
void
craft_grid_inv_give_secure(
	CraftServer  *self,
	CraftSession *s
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	CraftItemStack st = { 0, 1, 0, 0 };
	guint k;

	/* worn gear holds what is in it in the player's own slots, never in the store:
	 * an entry under a worn container's id is stale (the server stopped after the
	 * player file was written and before containers.yaml was), and is dropped so
	 * its contents are not both worn and waiting to be unpacked again */
	/* Fix: CWE-664 — a crash between the two saves duplicated a worn container's contents */
	for (k = 0; grid_on(s) && k < CRAFT_GRID_GEAR_SLOTS; k++)
	{
		const CraftItemStack *w = craft_inventory_get(s->gear, k);

		if (!craft_item_stack_is_empty(w) && w->data != 0)
			g_array_unref(store_take(self, w->data));
	}

	if (!grid_on(s) || ms == NULL || ms->secure_container == NULL ||
	    !craft_item_stack_is_empty(craft_inventory_get(s->gear, CRAFT_GRID_GEAR_SECURE)))
		return;
	st.item = craft_item_registry_lookup(self->items, ms->secure_container);
	if (st.item == CRAFT_ITEM_NONE || craft_gear_table_container(self->gear, st.item) == NULL ||
	    craft_gear_table_container(self->gear, st.item)->kind != CRAFT_GEAR_KIND_SECURE)
		return;
	craft_inventory_set(s->gear, CRAFT_GRID_GEAR_SECURE, &st);
	s->inv_dirty = TRUE;
}

/**
 * craft_grid_inv_send: (skip)
 * @s: a player with the grid inventory
 * @self: the server
 *
 * GRID_STATE: the gear, where every slot sits, and an open case's
 * contents.
 */
void
craft_grid_inv_send(
	CraftServer  *self,
	CraftSession *s
){
	GVariantBuilder places;
	GVariantBuilder case_items;
	guint i;

	if (!grid_on(s))
		return;
	g_variant_builder_init(&places, G_VARIANT_TYPE("a(yyyyb)"));
	for (i = 0; i < craft_inventory_get_size(s->inventory); i++)
		g_variant_builder_add(&places, "(yyyyb)", s->place[i].where, s->place[i].grid, s->place[i].x, s->place[i].y,
		                      s->place[i].rotated);
	g_variant_builder_init(&case_items, G_VARIANT_TYPE("a(qqquyyyb)"));
	if (s->open_case >= 0)
	{
		const CraftItemStack *c = craft_inventory_get(s->inventory, (guint)s->open_case);

		g_mutex_lock(&self->grid_store_lock);
		{
			GArray *items = craft_item_stack_is_empty(c) ? NULL : g_hash_table_lookup(self->grid_store, GUINT_TO_POINTER(c->data));

			for (i = 0; items != NULL && i < items->len; i++)
			{
				CraftGridItem *it = &g_array_index(items, CraftGridItem, i);

				g_variant_builder_add(&case_items, "(qqquyyyb)", it->stack.item, it->stack.count, it->stack.damage, it->stack.data,
				                      it->grid, it->x, it->y, it->rotated);
			}
		}
		g_mutex_unlock(&self->grid_store_lock);
	}
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_GRID_STATE, "(@a(qqqu)@a(yyyyb)i@a(qqquyyyb))",
	                                              craft_inventory_to_variant(s->gear), g_variant_builder_end(&places),
	                                              (gint32)s->open_case, g_variant_builder_end(&case_items)));
}

/* the open case's container and its items (taken out of the store: put them back) */
static GArray *
case_open(
	CraftServer               *self,
	CraftSession              *s,
	const CraftGearContainer **c,
	CraftItemStack            *case_stack
){
	const CraftItemStack *st;

	*c = NULL;
	if (s->open_case < 0 || (guint)s->open_case >= craft_inventory_get_size(s->inventory))
		return NULL;
	st = craft_inventory_get(s->inventory, (guint)s->open_case);
	if (craft_item_stack_is_empty(st))
		return NULL;
	*c = craft_gear_table_container(self->gear, st->item);
	if (*c == NULL || (*c)->kind != CRAFT_GEAR_KIND_CASE)
		return NULL;
	*case_stack = *st;
	return store_take(self, st->data);
}

/* puts the open case's items back, giving the case an id when it has none */
static void
case_close(
	CraftServer    *self,
	CraftSession   *s,
	CraftItemStack *case_stack,
	GArray         *items
){
	guint32 id = store_put(self, case_stack->data, items);

	if (id != case_stack->data)
	{
		case_stack->data = id;
		craft_inventory_set(s->inventory, (guint)s->open_case, case_stack);
	}
}

/**
 * craft_grid_inv_take: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @slot: 0- the inventory's slots, 100-102 the gear, 110-114 the armour,
 *   200- the open case's items
 * @button: left (all), right (half) or shift (into the open container)
 *
 * GRID_TAKE: a stack to the cursor (which must be empty), or with shift
 * into the open chest, body or vehicle.
 */
void
craft_grid_inv_take(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint            slot,
	guint            button
){
	if (!grid_on(s) || s->dead || !craft_item_stack_is_empty(&s->cursor))
		return;
	/* 1. the inventory's slots */
	if (slot < craft_inventory_get_size(s->inventory))
	{
		CraftItemStack st = *craft_inventory_get(s->inventory, slot);

		if (craft_item_stack_is_empty(&st))
			return;
		if (button == CRAFT_CLICK_SHIFT)
		{
			CraftBlockEntity *open = craft_session_container(region, s);
			CraftInventory *inv = (open != NULL) ? craft_block_entity_get_inventory(open) : NULL;
			guint left;

			if (inv == NULL)
				return;
			/* Fix: CWE-863 — craft_inventory_add ignored the container's slot rules (furnace
			 * outputs, trade stalls, locked slots): go through the same insert as the classic
			 * shift-click, which asks craft_block_entity_accepts per slot */
			craft_player_insert_into(self, open, &st);
			left = st.count;
			craft_inventory_set(s->inventory, slot, left > 0 ? &st : NULL);
			/* Fix: CWE-664 — clear the stale placement of an emptied slot, so what lands there
			 * before the next reconcile (or a death the same tick) is not taken for secure-container loot */
			if (left == 0)
				memset(&s->place[slot], 0, sizeof(s->place[slot]));
			if (open != NULL)
				craft_block_entity_changed(open);
			/* 0.62: a vehicle's cargo is in no block, so nothing else tells the
			 * window it changed: send it again (the bread shows in the cargo) */
			s->container_dirty = TRUE;
			/* (0.97) and a body or a car's cargo is saved in another file than they are */
			s->ground_moved |= s->container_vehicle != 0;
		}
		else
		{
			s->cursor = st;
			if (button == CRAFT_CLICK_RIGHT && st.count > 1)
			{
				s->cursor.count = (guint16)((st.count + 1) / 2);
				st.count = (guint16)(st.count - s->cursor.count);
				craft_inventory_set(s->inventory, slot, &st);
			}
			else
			{
				craft_inventory_set(s->inventory, slot, NULL);
				/* Fix: CWE-664 — see the shift move above: no stale placement on an empty slot */
				memset(&s->place[slot], 0, sizeof(s->place[slot]));
			}
		}
		if (s->open_case == (gint)slot && craft_item_stack_is_empty(craft_inventory_get(s->inventory, slot)))
			s->open_case = -1;
	}
	/* 2. worn gear: packed with what is in it */
	else if (slot >= CRAFT_GRID_SLOT_GEAR && slot < CRAFT_GRID_SLOT_GEAR + CRAFT_GRID_GEAR_SLOTS)
	{
		guint k = slot - CRAFT_GRID_SLOT_GEAR;

		if (craft_item_stack_is_empty(craft_inventory_get(s->gear, k)))
			return;
		pack(self, s, k);
		s->cursor = *craft_inventory_get(s->gear, k);
		craft_inventory_set(s->gear, k, NULL);
	}
	/* 3. armour */
	else if (slot >= CRAFT_GRID_SLOT_ARMOUR && slot < CRAFT_GRID_SLOT_ARMOUR + CRAFT_ARMOUR_N_SLOTS)
	{
		guint k = slot - CRAFT_GRID_SLOT_ARMOUR;

		if (craft_item_stack_is_empty(craft_inventory_get(s->armour, k)))
			return;
		s->cursor = *craft_inventory_get(s->armour, k);
		craft_inventory_set(s->armour, k, NULL);
	}
	/* 4. the open case */
	else if (slot >= CRAFT_GRID_SLOT_CASE)
	{
		const CraftGearContainer *c;
		CraftItemStack cs;
		GArray *items = case_open(self, s, &c, &cs);
		guint k = slot - CRAFT_GRID_SLOT_CASE;

		if (items == NULL)
			return;
		if (k < items->len)
		{
			s->cursor = g_array_index(items, CraftGridItem, k).stack;
			g_array_remove_index(items, k);
		}
		case_close(self, s, &cs, items);
	}
	s->inv_dirty = TRUE;
}

/* whether the cursor may go into a grid of @c: accepted, and not a rig or backpack with things in it */
static gboolean
may_go_in(
	CraftServer              *self,
	const CraftGearContainer *c,
	const CraftItemStack     *st
){
	const CraftGearContainer *inner = craft_gear_table_container(self->gear, st->item);

	if (!craft_gear_table_accepts(self->gear, c, st->item))
		return FALSE;
	if (inner != NULL && inner->kind != CRAFT_GEAR_KIND_CASE && store_has(self, st->data))
		return FALSE;
	return TRUE;
}

/* merges the cursor into @st when they stack; TRUE when it did (some or all) */
static gboolean
merge_into(
	CraftServer    *self,
	CraftItemStack *st,
	CraftItemStack *cursor
){
	const CraftItemDef *def = craft_item_registry_get(self->items, st->item);
	guint room;

	if (def == NULL || !craft_item_stack_can_merge(st, cursor) || st->count >= def->max_stack)
		return FALSE;
	room = MIN((guint)(def->max_stack - st->count), (guint)cursor->count);
	st->count = (guint16)(st->count + room);
	cursor->count = (guint16)(cursor->count - room);
	if (cursor->count == 0)
		craft_item_stack_clear(cursor);
	return TRUE;
}

/**
 * craft_grid_inv_put: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @where: a #CraftGridAt (weapon: @grid is the weapon slot 0-3), or
 *   CRAFT_GRID_PUT_GEAR (@grid: 0 rig, 1 backpack, 2 secure),
 *   CRAFT_GRID_PUT_ARMOUR (@grid: the armour slot), CRAFT_GRID_PUT_CASE,
 *   CRAFT_GRID_PUT_DROP, CRAFT_GRID_PUT_TOOLBAR (@grid: the key, from 5)
 * @grid: which grid (or slot)
 * @x: column
 * @y: row
 * @rotated: turned a quarter
 *
 * GRID_PUT: the cursor goes there when it may: into a grid cell where it
 * fits (or onto the same item there, stacking), a weapon slot that suits
 * it, an empty gear slot (worn: what is in it unpacks), an armour slot it
 * is worn in, the open case, or onto the ground.
 */
void
craft_grid_inv_put(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint            where,
	guint            grid,
	gint             x,
	gint             y,
	gboolean         rotated
){
	CraftItemStack *cur = &s->cursor;

	if (!grid_on(s) || s->dead || craft_item_stack_is_empty(cur))
		return;
	/* 1. a weapon slot */
	if (where == CRAFT_GRID_AT_WEAPON)
	{
		if (grid < CRAFT_GRID_WEAPON_SLOTS && craft_item_stack_is_empty(craft_inventory_get(s->inventory, grid)) &&
		    suits_weapon_slot(self, cur->item, grid))
		{
			craft_inventory_set(s->inventory, grid, cur);
			s->place[grid].where = CRAFT_GRID_AT_WEAPON;
			craft_item_stack_clear(cur);
		}
	}
	/* 2. a grid cell */
	else if (where >= CRAFT_GRID_AT_POCKETS && where <= CRAFT_GRID_AT_SECURE)
	{
		const CraftGearContainer *c = container_of(self, s, where);
		CraftGridItem placed[CRAFT_GRID_PLAYER_SLOTS];
		guint slots[CRAFT_GRID_PLAYER_SLOTS];
		guint n;
		gint over;

		if (c == NULL || !may_go_in(self, c, cur))
			goto done;
		n = placed_in(self, s, where, placed, slots, G_N_ELEMENTS(placed));
		over = craft_grid_item_at(placed, n, grid, x, y);
		/* onto the same item: stacked */
		if (over >= 0)
		{
			CraftItemStack st = *craft_inventory_get(s->inventory, slots[over]);

			if (merge_into(self, &st, cur))
				craft_inventory_set(s->inventory, slots[over], &st);
			goto done;
		}
		if (craft_grid_fits(c, placed, n, -1, craft_gear_table_size_of(self->gear, cur->item), grid, x, y, rotated))
		{
			gint to = free_slot(s);

			if (to < 0)
				goto done;
			craft_inventory_set(s->inventory, (guint)to, cur);
			s->place[to].where = (guint8)where;
			s->place[to].grid = (guint8)grid;
			s->place[to].x = (guint8)x;
			s->place[to].y = (guint8)y;
			s->place[to].rotated = rotated;
			craft_item_stack_clear(cur);
		}
	}
	/* 3. gear: worn, and what is in it comes out into its grids */
	else if (where == CRAFT_GRID_PUT_GEAR && grid < CRAFT_GRID_GEAR_SLOTS)
	{
		const CraftGearContainer *c = craft_gear_table_container(self->gear, cur->item);
		static const CraftGearKind kinds[] = { CRAFT_GEAR_KIND_RIG, CRAFT_GEAR_KIND_BACKPACK, CRAFT_GEAR_KIND_SECURE };

		if (c == NULL || c->kind != kinds[grid] || cur->count != 1 || !craft_item_stack_is_empty(craft_inventory_get(s->gear, grid)))
			goto done;
		craft_inventory_set(s->gear, grid, cur);
		if (!unpack(self, s, grid))
		{
			craft_inventory_set(s->gear, grid, NULL);
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "No room in your hands for what is in it."));
			goto done;
		}
		craft_item_stack_clear(cur);
	}
	/* 4. armour, where it is worn */
	else if (where == CRAFT_GRID_PUT_ARMOUR && grid < CRAFT_ARMOUR_N_SLOTS)
	{
		const CraftArmourSpec *a = (self->combat != NULL) ? craft_combat_table_armour(self->combat, cur->item) : NULL;

		/* (0.95) the off hand takes anything */
		if ((grid == CRAFT_ARMOUR_OFFHAND || (a != NULL && (guint)a->slot == grid && cur->count == 1)) &&
		    craft_item_stack_is_empty(craft_inventory_get(s->armour, grid)))
		{
			craft_inventory_set(s->armour, grid, cur);
			craft_item_stack_clear(cur);
		}
	}
	/* 5. the open case */
	else if (where == CRAFT_GRID_PUT_CASE)
	{
		const CraftGearContainer *c;
		CraftItemStack cs;
		GArray *items = case_open(self, s, &c, &cs);

		if (items == NULL)
			goto done;
		if (may_go_in(self, c, cur))
		{
			gint over = craft_grid_item_at((const CraftGridItem *)(gpointer)items->data, items->len, grid, x, y);

			if (over >= 0)
				merge_into(self, &g_array_index(items, CraftGridItem, over).stack, cur);
			else if (craft_grid_fits(c, (const CraftGridItem *)(gpointer)items->data, items->len, -1,
			                         craft_gear_table_size_of(self->gear, cur->item), grid, x, y, rotated))
			{
				CraftGridItem it;

				memset(&it, 0, sizeof(it));
				it.stack = *cur;
				it.size = craft_gear_table_size_of(self->gear, cur->item);
				it.grid = (guint8)grid;
				it.x = (guint8)x;
				it.y = (guint8)y;
				it.rotated = rotated;
				g_array_append_val(items, it);
				craft_item_stack_clear(cur);
			}
		}
		case_close(self, s, &cs, items);
	}
	/* 6. the ground */
	else if (where == CRAFT_GRID_PUT_TOOLBAR && grid < CRAFT_GRID_FIRST_LOOSE - CRAFT_GRID_WEAPON_SLOTS)
	{
		/* 7. a key of the toolbar (0.119): it lies somewhere in the grids as
		 * anything does, and what had the key before stays where it lies */
		const guint key = CRAFT_GRID_WEAPON_SLOTS + grid;
		CraftItemStack had = *craft_inventory_get(s->inventory, key);
		CraftGridPlace at;
		gint to = free_slot(s);

		if (!craft_item_stack_is_empty(&had) && had.item == cur->item && merge_into(self, &had, cur))
		{
			craft_inventory_set(s->inventory, key, &had);
			goto done;
		}
		if (to < 0 || !space_for(self, s, cur, &at))
		{
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "No room in your pockets or bags for it."));
			goto done;
		}
		if (!craft_item_stack_is_empty(craft_inventory_get(s->inventory, key)))
			move_slot(s, key, (guint)to);
		craft_inventory_set(s->inventory, key, cur);
		s->place[key] = at;
		if (s->open_case == (gint)key)
			s->open_case = to;
		craft_item_stack_clear(cur);
	}
	else if (where == CRAFT_GRID_PUT_DROP)
	{
		gdouble at[3] = { s->pos[0], s->pos[1] + 1.4, s->pos[2] };
		gdouble yaw = s->yaw * G_PI / 180.0;
		gdouble vel[3] = { -sin(yaw) * 4.0, 2.0, -cos(yaw) * 4.0 };

		craft_player_throw(self, region, s, at, cur, vel);
		craft_item_stack_clear(cur);
	}
done:
	s->inv_dirty = TRUE;
}

/**
 * craft_grid_inv_quick: (skip)
 * @self: the server
 * @s: a player
 * @slot: an inventory slot of an item in a grid
 * @quick: a quick slot, 4-8 (hotbar keys 5-9)
 *
 * GRID_QUICK: binds the item to the quick slot: the two slots swap, each
 * keeping where it sits.  A quick slot to itself takes the key off it (0.119).
 */
void
craft_grid_inv_quick(
	CraftServer  *self,
	CraftSession *s,
	guint         slot,
	guint         quick
){
	CraftItemStack a;
	CraftItemStack b;
	CraftGridPlace p;

	(void)self;
	if (!grid_on(s) || quick < CRAFT_GRID_WEAPON_SLOTS || quick >= CRAFT_GRID_FIRST_LOOSE ||
	    slot < CRAFT_GRID_WEAPON_SLOTS || slot >= craft_inventory_get_size(s->inventory))
		return;
	if (slot == quick)
	{
		gint to = free_slot(s);

		if (to < 0 || craft_item_stack_is_empty(craft_inventory_get(s->inventory, quick)))
			return;
		move_slot(s, quick, (guint)to);
		if (s->open_case == (gint)quick)
			s->open_case = to;
		s->inv_dirty = TRUE;
		return;
	}
	a = *craft_inventory_get(s->inventory, slot);
	b = *craft_inventory_get(s->inventory, quick);
	if (craft_item_stack_is_empty(&a))
		return;
	craft_inventory_set(s->inventory, quick, &a);
	craft_inventory_set(s->inventory, slot, craft_item_stack_is_empty(&b) ? NULL : &b);
	p = s->place[quick];
	s->place[quick] = s->place[slot];
	s->place[slot] = p;
	if (s->open_case == (gint)slot)
		s->open_case = (gint)quick;
	else if (s->open_case == (gint)quick)
		s->open_case = (gint)slot;
	s->inv_dirty = TRUE;
}

/**
 * craft_grid_inv_open_case: (skip)
 * @self: the server
 * @s: a player
 * @slot: the inventory slot of a case in their grids, or -1 to close
 *
 * GRID_OPEN: shows a case's grid beside the player's.
 */
void
craft_grid_inv_open_case(
	CraftServer  *self,
	CraftSession *s,
	gint          slot
){
	const CraftGearContainer *c;

	if (!grid_on(s))
		return;
	s->open_case = -1;
	if (slot >= (gint)CRAFT_GRID_WEAPON_SLOTS && slot < (gint)craft_inventory_get_size(s->inventory) &&
	    !craft_item_stack_is_empty(craft_inventory_get(s->inventory, (guint)slot)) &&
	    (c = craft_gear_table_container(self->gear, craft_inventory_get(s->inventory, (guint)slot)->item)) != NULL &&
	    c->kind == CRAFT_GEAR_KIND_CASE)
		s->open_case = slot;
	s->inv_dirty = TRUE;
}

/**
 * craft_grid_inv_swap_melee: (skip)
 * @self: the server
 * @s: a player
 * @inv: an open container's
 * @slot: one of its slots
 *
 * A melee weapon that hits harder than the one the player has changes
 * places with it (0.97).  A crowbar fits into no pocket, and the respawn
 * kit's pocket knife lay where it would have gone: one stood before a shelf
 * of them and got none.
 *
 * Returns: whether they changed places
 */
gboolean
craft_grid_inv_swap_melee(
	CraftServer    *self,
	CraftSession   *s,
	CraftInventory *inv,
	guint           slot
){
	CraftItemStack found = *craft_inventory_get(inv, slot);
	CraftItemStack had;
	const CraftItemDef *better;
	const CraftItemDef *worse;
	g_autofree gchar *line = NULL;
	g_autofree gchar *new_name = NULL;
	g_autofree gchar *old_name = NULL;

	if (!grid_on(s) || craft_item_stack_is_empty(&found) || found.count != 1 || !suits_weapon_slot(self, found.item, CRAFT_GRID_WEAPON_MELEE) ||
	    suits_weapon_slot(self, found.item, 0))
		return FALSE;
	had = *craft_inventory_get(s->inventory, CRAFT_GRID_WEAPON_MELEE);
	better = craft_item_registry_get(self->items, found.item);
	worse = craft_item_stack_is_empty(&had) ? NULL : craft_item_registry_get(self->items, had.item);
	if (better == NULL || (worse != NULL && better->damage <= worse->damage))
		return FALSE;
	craft_inventory_set(s->inventory, CRAFT_GRID_WEAPON_MELEE, &found);
	s->place[CRAFT_GRID_WEAPON_MELEE].where = CRAFT_GRID_AT_WEAPON;
	craft_inventory_set(inv, slot, (worse != NULL) ? &had : NULL);
	s->inv_dirty = TRUE;
	new_name = craft_recipe_humanize(better->name);
	old_name = (worse != NULL) ? craft_recipe_humanize(worse->name) : NULL;
	line = (worse != NULL) ? g_strdup_printf("%s taken, %s left in its place.", new_name, old_name) : g_strdup_printf("%s taken.", new_name);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	return TRUE;
}

/**
 * craft_grid_inv_lay_out: (skip)
 * @self: the server
 * @s: who opened it
 * @inv: what a body has on it
 *
 * What is in a rig or backpack on a body is laid out beside it, when the
 * player wears one already and could not put this one on (0.97): who comes
 * back from the dead wears the respawn kit's rig, and all they had lost was
 * in the other one, where they neither saw nor got it.  What does not find
 * room stays inside.
 *
 * Returns: whether anything was laid out
 */
gboolean
craft_grid_inv_lay_out(
	CraftServer    *self,
	CraftSession   *s,
	CraftInventory *inv
){
	gboolean any = FALSE;
	guint i;

	for (i = 0; self->gear != NULL && i < craft_inventory_get_size(inv); i++)
	{
		CraftItemStack st = *craft_inventory_get(inv, i);
		const CraftGearContainer *c = craft_item_stack_is_empty(&st) ? NULL : craft_gear_table_container(self->gear, st.item);
		GArray *items;
		guint k;
		guint to = 0;

		if (c == NULL || st.data == 0 || (c->kind != CRAFT_GEAR_KIND_RIG && c->kind != CRAFT_GEAR_KIND_BACKPACK))
			continue;
		k = (c->kind == CRAFT_GEAR_KIND_RIG) ? CRAFT_GRID_GEAR_RIG : CRAFT_GRID_GEAR_BACKPACK;
		if (grid_on(s) && craft_item_stack_is_empty(craft_inventory_get(s->gear, k)))
			continue;
		items = store_take(self, st.data);
		while (items->len > 0)
		{
			while (to < craft_inventory_get_size(inv) && !craft_item_stack_is_empty(craft_inventory_get(inv, to)))
				to++;
			if (to == craft_inventory_get_size(inv))
				break;
			craft_inventory_set(inv, to, &g_array_index(items, CraftGridItem, 0).stack);
			g_array_remove_index(items, 0);
			any = TRUE;
		}
		/* (an empty list leaves no entry behind) */
		store_put(self, st.data, items);
	}
	return any;
}

/**
 * craft_grid_inv_spare_rig: (skip)
 * @self: the server
 * @s: who opened their own body
 * @inv: what is on it
 *
 * An empty rig just like the one they wear is no use to them, and has no
 * room anywhere (0.122).  It goes: with nothing but that left the body lay
 * where it was for days, over the toolbox its owner had died at, and every
 * use opened the body instead.
 *
 * Returns: whether one went
 */
gboolean
craft_grid_inv_spare_rig(
	CraftServer    *self,
	CraftSession   *s,
	CraftInventory *inv
){
	const CraftItemStack *worn = grid_on(s) ? craft_inventory_get(s->gear, CRAFT_GRID_GEAR_RIG) : NULL;
	gboolean any = FALSE;
	guint i;

	if (self->gear == NULL || worn == NULL || craft_item_stack_is_empty(worn))
		return FALSE;
	for (i = 0; i < craft_inventory_get_size(inv); i++)
	{
		const CraftItemStack *st = craft_inventory_get(inv, i);

		if (craft_item_stack_is_empty(st) || st->item != worn->item || store_has(self, st->data))
			continue;
		craft_inventory_set(inv, i, NULL);
		any = TRUE;
	}
	return any;
}

/**
 * craft_grid_inv_die: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player, just died
 * @keep: (out caller-allocates): the stacks to leave on the body
 *   (appended), the secure container and the melee weapon stay
 *
 * Empties what is lost: every slot but the melee weapon and what is in
 * the secure container, the rig and backpack (packed, with what is in
 * them) and the armour, into @keep.
 */
void
craft_grid_inv_die(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	GArray          *keep
){
	guint i;

	(void)region;
	if (!grid_on(s))
		return;
	/* 1. the rig and backpack, packed with what is in them */
	for (i = CRAFT_GRID_GEAR_RIG; i <= CRAFT_GRID_GEAR_BACKPACK; i++)
	{
		if (craft_item_stack_is_empty(craft_inventory_get(s->gear, i)))
			continue;
		pack(self, s, i);
		g_array_append_val(keep, *craft_inventory_get(s->gear, i));
		craft_inventory_set(s->gear, i, NULL);
	}
	/* 2. everything carried but the melee weapon and the secure container's */
	for (i = 0; i < craft_inventory_get_size(s->inventory); i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);

		if (craft_item_stack_is_empty(st) || i == CRAFT_GRID_WEAPON_MELEE || s->place[i].where == CRAFT_GRID_AT_SECURE)
			continue;
		g_array_append_val(keep, *st);
		craft_inventory_set(s->inventory, i, NULL);
		memset(&s->place[i], 0, sizeof(s->place[i]));
	}
	/* 3. armour */
	for (i = 0; s->armour != NULL && i < CRAFT_ARMOUR_N_SLOTS; i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->armour, i);

		if (craft_item_stack_is_empty(st))
			continue;
		g_array_append_val(keep, *st);
		craft_inventory_set(s->armour, i, NULL);
	}
	craft_item_stack_clear(&s->cursor);
	s->open_case = -1;
	s->inv_dirty = TRUE;
}

/* ── saving ──────────────────────────────────────────────────────────── */

/**
 * craft_grid_inv_save_lines: (skip)
 * @items: the item registry
 * @s: a player
 * @out: the player file being written
 *
 * The placements and gear as YAML (`grid:` and `gear:`).
 */
void
craft_grid_inv_save_lines(
	CraftItemRegistry *items,
	CraftSession      *s,
	GString           *out
){
	guint i;

	if (!grid_on(s))
		return;
	g_string_append(out, "grid:\n");
	for (i = 0; i < craft_inventory_get_size(s->inventory); i++)
		if (s->place[i].where != CRAFT_GRID_AT_NONE)
			g_string_append_printf(out, "  - [%u, %u, %u, %u, %u, %u]\n", i, s->place[i].where, s->place[i].grid, s->place[i].x,
			                       s->place[i].y, s->place[i].rotated ? 1u : 0u);
	g_string_append(out, "gear:\n");
	for (i = 0; i < CRAFT_GRID_GEAR_SLOTS; i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->gear, i);
		const CraftItemDef *def = craft_item_stack_is_empty(st) ? NULL : craft_item_registry_get(items, st->item);

		if (def != NULL)
			g_string_append_printf(out, "  - { slot: %u, item: %s, damage: %u, data: %u }\n", i, def->name, st->damage, st->data);
	}
	if (g_str_has_suffix(out->str, "gear:\n"))
		g_string_append(out, "  []\n");
}

/**
 * craft_grid_inv_load: (skip)
 * @items: the item registry
 * @s: a player whose inventory was just read
 * @m: their file's mapping
 *
 * Reads `grid:` and `gear:` back; reconcile checks them on the first tick.
 */
void
craft_grid_inv_load(
	CraftItemRegistry *items,
	CraftSession      *s,
	YamlMapping       *m
){
	YamlSequence *grid;
	YamlSequence *gear;
	guint i;

	if (!grid_on(s) || m == NULL)
		return;
	grid = yaml_mapping_get_sequence_member(m, "grid");
	for (i = 0; grid != NULL && i < yaml_sequence_get_length(grid); i++)
	{
		YamlSequence *row = yaml_sequence_get_sequence_element(grid, i);
		gint64 slot;

		if (row == NULL || yaml_sequence_get_length(row) != 6)
			continue;
		slot = yaml_sequence_get_int_element(row, 0);
		if (slot < 0 || slot >= CRAFT_GRID_PLAYER_SLOTS)
			continue;
		s->place[slot].where = (guint8)CLAMP(yaml_sequence_get_int_element(row, 1), 0, CRAFT_GRID_AT_SECURE);
		s->place[slot].grid = (guint8)CLAMP(yaml_sequence_get_int_element(row, 2), 0, CRAFT_GRID_MAX_GRIDS - 1);
		s->place[slot].x = (guint8)CLAMP(yaml_sequence_get_int_element(row, 3), 0, CRAFT_GRID_MAX_SIDE - 1);
		s->place[slot].y = (guint8)CLAMP(yaml_sequence_get_int_element(row, 4), 0, CRAFT_GRID_MAX_SIDE - 1);
		s->place[slot].rotated = yaml_sequence_get_int_element(row, 5) != 0;
	}
	gear = yaml_mapping_get_sequence_member(m, "gear");
	for (i = 0; gear != NULL && i < yaml_sequence_get_length(gear); i++)
	{
		YamlMapping *e = yaml_sequence_get_mapping_element(gear, i);
		CraftItemStack st = { 0, 1, 0, 0 };
		gint64 slot;

		if (e == NULL || !yaml_mapping_has_member(e, "item"))
			continue;
		slot = yaml_mapping_get_int_member(e, "slot");
		st.item = craft_item_registry_lookup(items, yaml_mapping_get_string_member(e, "item"));
		if (slot < 0 || slot >= CRAFT_GRID_GEAR_SLOTS || st.item == CRAFT_ITEM_NONE)
			continue;
		st.damage = (guint16)CLAMP(yaml_mapping_get_int_member(e, "damage"), 0, G_MAXUINT16);
		st.data = (guint32)CLAMP(yaml_mapping_get_int_member(e, "data"), 0, G_MAXUINT32);
		craft_inventory_set(s->gear, (guint)slot, &st);
	}
}

/* the store: containers.yaml (format 28): one entry an id, its items by name */

/**
 * craft_grid_store_save: (skip)
 * @self: the server
 *
 * Writes containers.yaml (the global tick, with the regions idle).
 */
void
craft_grid_store_save(
	CraftServer *self
){
	g_autofree gchar *path = g_build_filename(self->world_dir, "containers.yaml", NULL);
	g_autoptr(GString) out = g_string_new("# what is in containers not worn (backpacks, rigs, cases, secure containers), by id (0.55)\n");
	g_autoptr(GError) error = NULL;
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	g_mutex_lock(&self->grid_store_lock);
	g_string_append_printf(out, "next: %u\ncontainers:\n", self->grid_store_next);
	g_hash_table_iter_init(&iter, self->grid_store);
	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		GArray *items = value;
		guint i;

		g_string_append_printf(out, "  - id: %u\n    items:\n", GPOINTER_TO_UINT(key));
		for (i = 0; i < items->len; i++)
		{
			CraftGridItem *it = &g_array_index(items, CraftGridItem, i);
			const CraftItemDef *def = craft_item_registry_get(self->items, it->stack.item);

			if (def != NULL)
				g_string_append_printf(out, "      - [%s, %u, %u, %u, %u, %u, %u, %u]\n", def->name, it->stack.count, it->stack.damage,
				                       it->stack.data, it->grid, it->x, it->y, it->rotated ? 1u : 0u);
		}
		if (items->len == 0)
			g_string_append(out, "      []\n");
	}
	g_mutex_unlock(&self->grid_store_lock);
	if (out->str[out->len - 1] == ':')
		g_string_append(out, " []\n");
	if (!g_file_set_contents_full(path, out->str, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0644, &error))
		g_warning("could not save containers.yaml: %s", error->message);
}

/**
 * craft_grid_store_load: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads containers.yaml (missing: an empty store).  An unknown item is
 * left out with a warning, a damaged row skipped.
 *
 * Returns: whether the file (if any) could be read
 */
gboolean
craft_grid_store_load(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(self->world_dir, "containers.yaml", NULL);
	g_autoptr(YamlParser) parser = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *list;
	guint i;

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, error))
		return FALSE;
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (top == NULL)
		return TRUE;
	self->grid_store_next = (guint32)CLAMP(yaml_mapping_get_int_member(top, "next"), 1, G_MAXUINT32);
	list = yaml_mapping_get_sequence_member(top, "containers");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *e = yaml_sequence_get_mapping_element(list, i);
		YamlSequence *rows = (e != NULL) ? yaml_mapping_get_sequence_member(e, "items") : NULL;
		GArray *items = g_array_new(FALSE, TRUE, sizeof(CraftGridItem));
		gint64 id = (e != NULL) ? yaml_mapping_get_int_member(e, "id") : 0;
		guint r;

		for (r = 0; rows != NULL && r < yaml_sequence_get_length(rows) && r < CRAFT_GRID_MAX_SIDE * CRAFT_GRID_MAX_SIDE * CRAFT_GRID_MAX_GRIDS; r++)
		{
			YamlSequence *row = yaml_sequence_get_sequence_element(rows, r);
			CraftGridItem it;

			if (row == NULL || yaml_sequence_get_length(row) != 8)
				continue;
			memset(&it, 0, sizeof(it));
			it.stack.item = craft_item_registry_lookup(self->items, yaml_sequence_get_string_element(row, 0));
			if (it.stack.item == CRAFT_ITEM_NONE)
			{
				g_warning("containers.yaml: container %" G_GINT64_FORMAT ": no item %s", id, yaml_sequence_get_string_element(row, 0));
				continue;
			}
			/* Fix: CWE-1284 — a hand-edited count above the item's max_stack would be a bigger
			 * stack than any merge allows (and rows per container are bounded below) */
			it.stack.count = (guint16)CLAMP(yaml_sequence_get_int_element(row, 1), 1, MAX(1, (gint)craft_item_registry_get(self->items, it.stack.item)->max_stack));
			it.stack.damage = (guint16)CLAMP(yaml_sequence_get_int_element(row, 2), 0, G_MAXUINT16);
			it.stack.data = (guint32)CLAMP(yaml_sequence_get_int_element(row, 3), 0, G_MAXUINT32);
			it.size = craft_gear_table_size_of(self->gear, it.stack.item);
			it.grid = (guint8)CLAMP(yaml_sequence_get_int_element(row, 4), 0, CRAFT_GRID_MAX_GRIDS - 1);
			it.x = (guint8)CLAMP(yaml_sequence_get_int_element(row, 5), 0, CRAFT_GRID_MAX_SIDE - 1);
			it.y = (guint8)CLAMP(yaml_sequence_get_int_element(row, 6), 0, CRAFT_GRID_MAX_SIDE - 1);
			it.rotated = yaml_sequence_get_int_element(row, 7) != 0;
			g_array_append_val(items, it);
		}
		if (id > 0 && id <= G_MAXUINT32 && items->len > 0)
			g_hash_table_replace(self->grid_store, GUINT_TO_POINTER((guint32)id), items);
		else
			g_array_unref(items);
	}
	return TRUE;
}

/**
 * craft_grid_inv_put_on_stack: (skip)
 * @self: the server
 * @s: a player
 * @stack: a rig or backpack, with what it is worn from and what is in it
 *
 * Puts a rig or backpack on a grid player who wears none.
 *
 * Returns: whether it was put on; %FALSE for anything else, or with the
 *   place taken
 */
gboolean
craft_grid_inv_put_on_stack(
	CraftServer          *self,
	CraftSession         *s,
	const CraftItemStack *stack
){
	const CraftGearContainer *c = grid_on(s) ? craft_gear_table_container(self->gear, stack->item) : NULL;
	guint k;

	if (c == NULL || (c->kind != CRAFT_GEAR_KIND_RIG && c->kind != CRAFT_GEAR_KIND_BACKPACK))
		return FALSE;
	k = (c->kind == CRAFT_GEAR_KIND_RIG) ? CRAFT_GRID_GEAR_RIG : CRAFT_GRID_GEAR_BACKPACK;
	if (!craft_item_stack_is_empty(craft_inventory_get(s->gear, k)))
		return FALSE;
	craft_inventory_set(s->gear, k, stack);
	/* what is in it comes with it, as when it is put on by hand; it stayed
	 * in the store, unseen, and was gone when the bag was packed again */
	if (!unpack(self, s, k))
	{
		craft_inventory_set(s->gear, k, NULL);
		return FALSE;
	}
	s->inv_dirty = TRUE;
	return TRUE;
}

/**
 * craft_grid_inv_needs: (skip)
 * @self: the server
 * @s: a player
 * @item: a thing there was no room for
 *
 * What to say about its size (0.128): a battery that takes two squares by two
 * goes into none of a chest rig's pouches, however empty they are, and "no
 * room" alone had people empty them for it.
 *
 * Returns: (transfer full) (nullable): a few words, %NULL when there is
 *   nothing to say
 */
gchar *
craft_grid_inv_needs(
	CraftServer  *self,
	CraftSession *s,
	guint16       item
){
	static const guint where[] = { CRAFT_GRID_AT_POCKETS, CRAFT_GRID_AT_RIG, CRAFT_GRID_AT_BACKPACK };
	CraftGridSize size;
	gboolean fits = FALSE;
	guint k;
	guint g;

	if (!grid_on(s) || self->gear == NULL)
		return NULL;
	size = craft_gear_table_size_of(self->gear, item);
	if (size.w * size.h <= 1)
		return NULL;
	for (k = 0; k < G_N_ELEMENTS(where); k++)
	{
		const CraftGearContainer *c = container_of(self, s, where[k]);

		for (g = 0; c != NULL && g < c->n_grids; g++)
			fits |= (c->grids[g].w >= size.w && c->grids[g].h >= size.h) || (c->grids[g].w >= size.h && c->grids[g].h >= size.w);
	}
	return g_strdup_printf(fits ? "%ux%u" : "%ux%u, for a bigger bag", (guint)size.w, (guint)size.h);
}

/**
 * craft_grid_inv_dress: (skip)
 * @self: the server
 * @s: a player
 * @stack: a thing from the ground there is no room for
 *
 * Puts on clothes, armour or ear protection where nothing is worn (0.127):
 * with full bags a coat stayed on the floor while its wearer froze.  Never
 * into the off hand, which is a hand.
 *
 * Returns: whether it was put on
 */
gboolean
craft_grid_inv_dress(
	CraftServer          *self,
	CraftSession         *s,
	const CraftItemStack *stack
){
	const CraftArmourSpec *a = (self->combat != NULL) ? craft_combat_table_armour(self->combat, stack->item) : NULL;

	if (a == NULL || s->armour == NULL || stack->count != 1 || (guint)a->slot >= CRAFT_ARMOUR_N_SLOTS || a->slot == CRAFT_ARMOUR_OFFHAND ||
	    !craft_item_stack_is_empty(craft_inventory_get(s->armour, (guint)a->slot)))
		return FALSE;
	craft_inventory_set(s->armour, (guint)a->slot, stack);
	s->inv_dirty = TRUE;
	return TRUE;
}

/**
 * craft_grid_inv_put_on: (skip)
 * @self: the server
 * @s: a player
 * @item: an item
 *
 * Puts a fresh rig or backpack on a grid player who wears none (a mode's
 * starting kit, 0.68).
 *
 * Returns: whether it was put on; %FALSE for anything else, or with the
 *   place taken: give it as an item
 */
gboolean
craft_grid_inv_put_on(
	CraftServer  *self,
	CraftSession *s,
	guint16       item
){
	CraftItemStack st = { item, 1, 0, 0 };

	return craft_grid_inv_put_on_stack(self, s, &st);
}

/**
 * craft_grid_inv_wear: (skip)
 * @self: the server
 * @s: a grid player (the global tick: commands run with the regions idle)
 * @name: an item's name
 *
 * /wear ITEM (operators): puts a fresh one straight on: a rig, backpack or
 * secure container into its gear slot, a gun into the first free weapon
 * slot (pistols and revolvers the holster), a melee weapon into melee,
 * armour where it is worn.  What was there is given back (or falls).
 *
 * Returns: (transfer full): what happened, for the reply
 */
gchar *
craft_grid_inv_wear(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *name
){
	CraftItemStack st = { 0, 1, 0, 0 };
	const CraftGearContainer *c;
	const CraftArmourSpec *a;

	/* (0.94) without the grid: what has a place in the armour */
	if (!grid_on(s))
	{
		CraftItemStack old;

		st.item = craft_item_registry_lookup(self->items, name);
		a = (st.item != CRAFT_ITEM_NONE && self->combat != NULL) ? craft_combat_table_armour(self->combat, st.item) : NULL;
		if (a == NULL || s->armour == NULL)
			return g_strdup_printf("wear: %s is not worn", name);
		old = *craft_inventory_get(s->armour, (guint)a->slot);
		/* (nothing falls here: what does not fit into the inventory stays on) */
		if (!craft_item_stack_is_empty(&old) && craft_session_give_item(self, NULL, s, &old) > 0)
			return g_strdup("wear: no room for what you have on");
		craft_inventory_set(s->armour, (guint)a->slot, &st);
		s->inv_dirty = TRUE;
		return g_strdup_printf("%s put on %s", name, s->name);
	}
	st.item = craft_item_registry_lookup(self->items, name);
	if (st.item == CRAFT_ITEM_NONE)
		return g_strdup_printf("wear: no item called %s", name);
	c = craft_gear_table_container(self->gear, st.item);
	a = (self->combat != NULL) ? craft_combat_table_armour(self->combat, st.item) : NULL;
	if (c != NULL && c->kind != CRAFT_GEAR_KIND_CASE)
	{
		guint k = (c->kind == CRAFT_GEAR_KIND_RIG) ? CRAFT_GRID_GEAR_RIG : (c->kind == CRAFT_GEAR_KIND_BACKPACK) ? CRAFT_GRID_GEAR_BACKPACK
		          : CRAFT_GRID_GEAR_SECURE;

		if (!craft_item_stack_is_empty(craft_inventory_get(s->gear, k)))
		{
			pack(self, s, k);
			craft_session_give_item(self, NULL, s, craft_inventory_get(s->gear, k));
		}
		craft_inventory_set(s->gear, k, &st);
	}
	else if (self->combat != NULL && craft_combat_table_gun(self->combat, st.item) != NULL)
	{
		guint k = (g_strcmp0(name, "pistol") == 0 || g_strcmp0(name, "revolver") == 0 || g_str_has_suffix(name, "_pistol")) ? 2
		          : craft_item_stack_is_empty(craft_inventory_get(s->inventory, 0)) ? 0 : 1;
		CraftItemStack old = *craft_inventory_get(s->inventory, k);

		craft_inventory_set(s->inventory, k, &st);
		s->place[k].where = CRAFT_GRID_AT_WEAPON;
		if (!craft_item_stack_is_empty(&old))
			craft_session_give_item(self, NULL, s, &old);
	}
	else if (self->combat != NULL && craft_combat_table_weapon(self->combat, st.item) != NULL)
	{
		CraftItemStack old = *craft_inventory_get(s->inventory, CRAFT_GRID_WEAPON_MELEE);

		craft_inventory_set(s->inventory, CRAFT_GRID_WEAPON_MELEE, &st);
		s->place[CRAFT_GRID_WEAPON_MELEE].where = CRAFT_GRID_AT_WEAPON;
		if (!craft_item_stack_is_empty(&old))
			craft_session_give_item(self, NULL, s, &old);
	}
	else if (a != NULL && (guint)a->slot < CRAFT_ARMOUR_N_SLOTS)
	{
		CraftItemStack old = *craft_inventory_get(s->armour, (guint)a->slot);

		craft_inventory_set(s->armour, (guint)a->slot, &st);
		if (!craft_item_stack_is_empty(&old))
			craft_session_give_item(self, NULL, s, &old);
	}
	else
		return g_strdup_printf("wear: %s is not worn (gear, weapons and armour are)", name);
	s->inv_dirty = TRUE;
	return g_strdup_printf("%s put on %s", name, s->name);
}
