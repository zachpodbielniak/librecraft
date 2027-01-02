/* craft-client-grid.c - the grid inventory's screen (0.55)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * When the server says the player carries the grid inventory (GRID_STATE),
 * the inventory screen grows a panel on its left in place of the 36
 * slots:
 *
 *   weapons   primary, secondary (guns: three cells long), holster and
 *             melee; the hotbar's keys 1-4
 *   gear      the rig, backpack and secure container worn
 *   toolbar   the keys 5-9 (0.119): click one with a stack to put it there
 *   grids     the pockets, then each worn container's grids; items drawn
 *             over as many cells as they take (turned: on their side);
 *             items bound to the quick slots show their key (5-9)
 *   a case    opened (right-click it) beside the rest
 *
 * The cursor is the screen's, shared with crafting and chests (classic
 * clicks there): click a stack to pick it up (right: half; shift: into
 * the open chest or body), click a cell to put it down (R turns it), keys
 * 5-9 over a stack bind it to the toolbar, U eats, drinks or puts on what
 * the mouse is on.  The server checks everything
 * and sends GRID_STATE and INVENTORY back.
 *
 * Also: where the player's bodies lie (BODIES), pointed at on the HUD,
 * and bodies drawn lying where they fell.
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>

/* where (the server's CRAFT_GRID_AT_* and PUT values) */
enum
{
	AT_NONE,
	AT_WEAPON,
	AT_POCKETS,
	AT_RIG,
	AT_BACKPACK,
	AT_SECURE,
	PUT_GEAR = 10,
	PUT_ARMOUR,
	PUT_CASE,
	PUT_DROP,
	PUT_TOOLBAR
};

#define SLOT_GEAR   (100)

/* text with a drop shadow, as the HUD draws it */
static void
draw_text_shadow(
	const gchar *text,
	gint         x,
	gint         y,
	gint         size,
	Color        color
){
	DrawText(text, x + 2, y + 2, size, (Color){ 0, 0, 0, 160 });
	DrawText(text, x, y, size, color);
}
#define SLOT_CASE   (200)
#define QUICK_FIRST (4)
#define QUICK_END   (9)

/**
 * craft_client_grid_packet: (skip)
 * @self: the client
 * @body: GRID_STATE's body
 *
 * The gear, the placements and an open case's contents.
 */
void
craft_client_grid_packet(
	CraftClient *self,
	GVariant    *body
){
	g_autoptr(GVariant) gear = NULL;
	g_autoptr(GVariant) places = NULL;
	g_autoptr(GVariant) items = NULL;
	GVariantIter iter;
	guint i;
	guint8 where;
	guint8 grid;
	guint8 x;
	guint8 y;
	gboolean rot;
	CraftItemStack st;

	g_variant_get(body, "(@a(qqqu)@a(yyyyb)i@a(qqquyyyb))", &gear, &places, &self->grid_open_case, &items);
	self->grid_on = TRUE;
	memset(self->grid_gear, 0, sizeof(self->grid_gear));
	g_variant_iter_init(&iter, gear);
	for (i = 0; i < G_N_ELEMENTS(self->grid_gear) &&
	     g_variant_iter_next(&iter, "(qqqu)", &self->grid_gear[i].item, &self->grid_gear[i].count, &self->grid_gear[i].damage,
	                         &self->grid_gear[i].data); i++)
		;
	memset(self->grid_place, 0, sizeof(self->grid_place));
	g_variant_iter_init(&iter, places);
	for (i = 0; i < G_N_ELEMENTS(self->grid_place) && g_variant_iter_next(&iter, "(yyyyb)", &where, &grid, &x, &y, &rot); i++)
	{
		self->grid_place[i].where = where;
		self->grid_place[i].grid = grid;
		self->grid_place[i].x = x;
		self->grid_place[i].y = y;
		self->grid_place[i].rotated = rot;
	}
	g_array_set_size(self->grid_case, 0);
	g_variant_iter_init(&iter, items);
	while (g_variant_iter_next(&iter, "(qqquyyyb)", &st.item, &st.count, &st.damage, &st.data, &grid, &x, &y, &rot))
	{
		CraftGridItem it;

		memset(&it, 0, sizeof(it));
		it.stack = st;
		it.size = (self->gear_table != NULL) ? craft_gear_table_size_of(self->gear_table, st.item) : (CraftGridSize){ 1, 1 };
		it.grid = grid;
		it.x = x;
		it.y = y;
		it.rotated = rot;
		g_array_append_val(self->grid_case, it);
	}
}

/**
 * craft_client_bodies_packet: (skip)
 * @self: the client
 * @body: BODIES's body
 */
void
craft_client_bodies_packet(
	CraftClient *self,
	GVariant    *body
){
	g_autoptr(GVariant) list = NULL;
	GVariantIter iter;
	gdouble p[3];

	g_variant_get(body, "(@a(ddd))", &list);
	g_array_set_size(self->body_marks, 0);
	g_variant_iter_init(&iter, list);
	while (g_variant_iter_next(&iter, "(ddd)", &p[0], &p[1], &p[2]))
		if (isfinite(p[0]) && isfinite(p[1]) && isfinite(p[2]) && self->body_marks->len < 64 * 3)
			g_array_append_vals(self->body_marks, p, 3);
}

/* the container a `where` names, from the gear the server says is worn */
static const CraftGearContainer *
container_of(
	CraftClient *self,
	guint        where
){
	if (self->gear_table == NULL)
		return NULL;
	if (where == AT_POCKETS)
		return craft_gear_table_pockets(self->gear_table);
	if (where < AT_RIG || where > AT_SECURE || craft_item_stack_is_empty(&self->grid_gear[where - AT_RIG]))
		return NULL;
	return craft_gear_table_container(self->gear_table, self->grid_gear[where - AT_RIG].item);
}

/* the cells an item covers */
static void
covered(
	CraftGridSize size,
	gboolean      rotated,
	gint         *w,
	gint         *h
){
	*w = rotated ? size.h : size.w;
	*h = rotated ? size.w : size.h;
}

/* an item's icon stretched over its cells (a long gun across three, a tall bottle down two) */
static void
draw_item_over(
	CraftClient          *self,
	const CraftItemStack *st,
	gint                  x,
	gint                  y,
	gint                  w,
	gint                  h,
	gint                  scale
){
	gint side = MIN(w, h);

	craft_input_note_slot(st->item, st->count, x + (w - side) / 2, y + (h - side) / 2, side, -1);
	DrawRectangle(x + scale, y + scale, w - 2 * scale, h - 2 * scale, (Color){ 70, 76, 86, 235 });
	DrawRectangleLines(x + scale, y + scale, w - 2 * scale, h - 2 * scale, (Color){ 150, 160, 175, 255 });
	/* the icon square in the middle, as big as the narrow side */
	craft_client_draw_stack_icon(self, st, x + (w - side) / 2, y + (h - side) / 2, side);
}

/* the result of laying out the panel this frame: what the mouse is over */
typedef struct
{
	gint   take;      /* a GRID_TAKE slot under the mouse, -1 */
	gint   put_where; /* a GRID_PUT where under the mouse, -1 */
	guint  put_grid;
	gint   put_x;
	gint   put_y;
	gint   item_slot; /* an inventory slot of the stack under the mouse (quick binding, opening a case), -1 */
	const CraftItemStack *tip;   /* the stack under the mouse, for its tooltip */
} Hover;

/* one grid: its cells, the items in it, and what the mouse is over */
static void
draw_grid(
	CraftClient   *self,
	guint          where,
	guint          g,
	CraftGridSize  gsize,
	gint           x0,
	gint           y0,
	gint           cell,
	Vector2        mouse,
	Hover         *hv,
	gint           scale
){
	guint i;
	gint cx;
	gint cy;

	/* 1. the empty cells */
	for (cy = 0; cy < gsize.h; cy++)
		for (cx = 0; cx < gsize.w; cx++)
		{
			gint x = x0 + cx * cell;
			gint y = y0 + cy * cell;

			DrawRectangle(x, y, cell, cell, (Color){ 40, 44, 52, 235 });
			DrawRectangleLines(x, y, cell, cell, (Color){ 85, 90, 100, 255 });
			/* for the d-pad: cells with something to put down, else the items */
			if (!craft_item_stack_is_empty(&self->cursor))
				craft_ui_target((Rectangle){ (gfloat)x, (gfloat)y, (gfloat)cell, (gfloat)cell });
			if (mouse.x >= x && mouse.x < x + cell && mouse.y >= y && mouse.y < y + cell)
			{
				hv->put_where = (gint)where;
				hv->put_grid = g;
				hv->put_x = cx;
				hv->put_y = cy;
			}
		}
	/* 2. the items placed in it */
	if (where == PUT_CASE)
	{
		for (i = 0; i < self->grid_case->len; i++)
		{
			CraftGridItem *it = &g_array_index(self->grid_case, CraftGridItem, i);
			gint w;
			gint h;
			gint x;
			gint y;

			if (it->grid != g)
				continue;
			covered(it->size, it->rotated, &w, &h);
			x = x0 + it->x * cell;
			y = y0 + it->y * cell;
			draw_item_over(self, &it->stack, x, y, w * cell, h * cell, scale);
			if (craft_item_stack_is_empty(&self->cursor))
				craft_ui_target((Rectangle){ (gfloat)x, (gfloat)y, (gfloat)(w * cell), (gfloat)(h * cell) });
			if (mouse.x >= x && mouse.x < x + w * cell && mouse.y >= y && mouse.y < y + h * cell)
			{
				hv->take = SLOT_CASE + (gint)i;
				hv->tip = &it->stack;
			}
		}
		return;
	}
	for (i = QUICK_FIRST; i < CRAFT_CLIENT_INV_SLOTS; i++)
	{
		const CraftItemStack *st = &self->inv[i];
		CraftGridSize sz;
		gint w;
		gint h;
		gint x;
		gint y;

		if (craft_item_stack_is_empty(st) || self->grid_place[i].where != where || self->grid_place[i].grid != g)
			continue;
		sz = craft_gear_table_size_of(self->gear_table, st->item);
		covered(sz, self->grid_place[i].rotated, &w, &h);
		x = x0 + self->grid_place[i].x * cell;
		y = y0 + self->grid_place[i].y * cell;
		draw_item_over(self, st, x, y, w * cell, h * cell, scale);
		if (craft_item_stack_is_empty(&self->cursor))
			craft_ui_target((Rectangle){ (gfloat)x, (gfloat)y, (gfloat)(w * cell), (gfloat)(h * cell) });
		/* bound to a quick slot: its key, in the top left corner */
		if (i < QUICK_END)
		{
			DrawRectangle(x + scale, y + scale, 8 * scale, 9 * scale, (Color){ 0, 0, 0, 150 });
			DrawText(TextFormat("%u", i + 1), x + 2 * scale, y + 2 * scale, 8 * scale, (Color){ 255, 220, 120, 255 });
		}
		/* an open case is lit */
		if ((gint)i == self->grid_open_case)
			DrawRectangleLines(x, y, w * cell, h * cell, (Color){ 255, 220, 120, 255 });
		if (mouse.x >= x && mouse.x < x + w * cell && mouse.y >= y && mouse.y < y + h * cell)
		{
			hv->take = (gint)i;
			hv->item_slot = (gint)i;
			hv->tip = st;
		}
	}
}

/* a labelled slot box (weapons, gear): what is in it, and the mouse */
static void
draw_box(
	CraftClient          *self,
	const gchar          *label,
	const CraftItemStack *st,
	gint                  x,
	gint                  y,
	gint                  w,
	gint                  h,
	gint                  take,
	gint                  put_where,
	guint                 put_grid,
	Vector2               mouse,
	Hover                *hv,
	gint                  scale
){
	craft_look_slot(x, y, w, h, scale);
	craft_ui_target((Rectangle){ (gfloat)x, (gfloat)y, (gfloat)w, (gfloat)h });
	if (!craft_item_stack_is_empty(st))
		draw_item_over(self, st, x, y, w, h, scale);
	else
		DrawText(label, x + 3 * scale, y + h / 2 - 4 * scale, 7 * scale, (Color){ 110, 115, 125, 255 });
	if (mouse.x >= x && mouse.x < x + w && mouse.y >= y && mouse.y < y + h)
	{
		hv->take = craft_item_stack_is_empty(st) ? -1 : take;
		hv->put_where = put_where;
		hv->put_grid = put_grid;
		hv->put_x = 0;
		hv->put_y = 0;
		if (!craft_item_stack_is_empty(st))
			hv->tip = st;
		DrawRectangle(x, y, w, h, (Color){ 255, 255, 255, 40 });
	}
}

/* a worn container's grids side by side under a caption; returns the height used */
static gint
draw_container_grids(
	CraftClient *self,
	const gchar *caption,
	guint        where,
	gint         x0,
	gint         y0,
	gint         cell,
	Vector2      mouse,
	Hover       *hv,
	gint         scale
){
	const CraftGearContainer *c = (where == PUT_CASE) ? NULL : container_of(self, where);
	gint x = x0;
	gint tallest = 0;
	guint g;

	if (where == PUT_CASE)
	{
		const CraftItemStack *cs;

		if (self->grid_open_case < 0 || self->grid_open_case >= CRAFT_CLIENT_INV_SLOTS)
			return 0;
		cs = &self->inv[self->grid_open_case];
		c = craft_item_stack_is_empty(cs) ? NULL : craft_gear_table_container(self->gear_table, cs->item);
	}
	if (c == NULL)
		return 0;
	draw_text_shadow(caption, x0, y0, 8 * scale, RAYWHITE);
	y0 += 10 * scale;
	for (g = 0; g < c->n_grids; g++)
	{
		draw_grid(self, where, g, c->grids[g], x, y0, cell, mouse, hv, scale);
		x += c->grids[g].w * cell + 4 * scale;
		tallest = MAX(tallest, c->grids[g].h * cell);
	}
	return 10 * scale + tallest + 6 * scale;
}

/**
 * craft_client_grid_scale: (skip)
 * @self: a client with the grid inventory
 * @cell: (out) (optional): how large its cells are
 *
 * What is worn decides how many rows there are: the largest scale at which
 * all of them fit beside the crafting window (0.97).
 *
 * Returns: the scale of both
 */
gint
craft_client_grid_scale(
	CraftClient *self,
	gint        *cell
){
	static const guint worn[4] = { AT_POCKETS, AT_RIG, AT_BACKPACK, AT_SECURE };
	gint scale = craft_client_gui_scale(self);
	gint across = (self->grid_open_case >= 0) ? 24 : 17;
	gint rows = 7;       /* weapons, gear and the toolbar */
	gint captions = 98;  /* theirs, the top's button and the bottom's line */
	gint size = 0;
	guint i;
	guint g;

	for (i = 0; i < G_N_ELEMENTS(worn); i++)
	{
		const CraftGearContainer *c = container_of(self, worn[i]);
		guint tallest = 0;

		for (g = 0; c != NULL && g < c->n_grids; g++)
			tallest = MAX(tallest, c->grids[g].h);
		rows += (gint)tallest;
		captions += (tallest > 0) ? 16 : 0;
	}
	for (; scale >= 1; scale--)
	{
		size = MIN((self->height - captions * scale) / rows, (self->width - 306 * scale) / across);
		if (size >= 13 * scale || scale == 1)
			break;
	}
	if (cell != NULL)
		*cell = CLAMP(size, 10, 24 * MAX(scale, 1));
	return MAX(scale, 1);
}

/**
 * craft_client_grid_draw: (skip)
 * @self: the client
 * @right: (out): the panel's right edge, where the classic window may start
 *
 * The grid panel, its hover, and its clicks and keys.  Called by the
 * inventory screen when the player carries the grid inventory.
 */
void
craft_client_grid_draw(
	CraftClient *self,
	gint        *right
){
	static const gchar *const weapon_names[4] = { "Primary", "Secondary", "Holster", "Melee" };
	static const gchar *const gear_names[3] = { "Rig", "Backpack", "Secure" };
	gint cell = 0;
	gint scale = craft_client_grid_scale(self, &cell);
	gint x0 = 10 * scale;
	gint y = 30 * scale;   /* under the recipe book's button */
	gint panel_w = (self->grid_open_case >= 0 ? 24 : 17) * cell;
	Vector2 mouse = craft_ui_mouse();
	Hover hv;
	guint i;

	memset(&hv, 0, sizeof(hv));
	hv.take = -1;
	hv.put_where = -1;
	hv.item_slot = -1;
	craft_look_panel(x0 - 6 * scale, y - 6 * scale, panel_w + 12 * scale, self->height - y, scale);

	/* 1. weapons: long slots for guns, short for the holster and melee */
	draw_text_shadow("Weapons (keys 1-4)", x0, y, 8 * scale, RAYWHITE);
	y += 10 * scale;
	{
		gint x = x0;

		for (i = 0; i < 4; i++)
		{
			gint w = (i < 2 ? 5 : 3) * cell;

			draw_box(self, weapon_names[i], &self->inv[i], x, y, w, 2 * cell, (gint)i, AT_WEAPON, i, mouse, &hv, scale);
			x += w + 4 * scale;
		}
	}
	y += 2 * cell + 8 * scale;

	/* 2. gear */
	draw_text_shadow("Worn", x0, y, 8 * scale, RAYWHITE);
	y += 10 * scale;
	for (i = 0; i < 3; i++)
		draw_box(self, gear_names[i], &self->grid_gear[i], x0 + (gint)i * (4 * cell + 4 * scale), y, 4 * cell, 3 * cell,
		         SLOT_GEAR + (gint)i, PUT_GEAR, i, mouse, &hv, scale);
	y += 3 * cell + 8 * scale;

	/* 2b. the toolbar (0.119): what lies in the grids and has a key.  Nothing
	 * showed it before, and torches and a bed stayed in the pack */
	draw_text_shadow("Toolbar (keys 5-9): put here what you want in your hand", x0, y, 8 * scale, RAYWHITE);
	y += 10 * scale;
	for (i = 0; i < 5; i++)
	{
		gint w = 3 * cell;
		gint x = x0 + (gint)i * (w + 4 * scale);
		gint h = 2 * cell;

		draw_box(self, "", &self->inv[QUICK_FIRST + i], x, y, w, h, (gint)(QUICK_FIRST + i), PUT_TOOLBAR, i, mouse, &hv, scale);
		if (mouse.x >= x && mouse.x < x + w && mouse.y >= y && mouse.y < y + h && !craft_item_stack_is_empty(&self->inv[QUICK_FIRST + i]))
			hv.item_slot = (gint)(QUICK_FIRST + i);
		DrawRectangle(x + scale, y + scale, 8 * scale, 9 * scale, (Color){ 0, 0, 0, 150 });
		DrawText(TextFormat("%u", i + QUICK_FIRST + 1), x + 2 * scale, y + 2 * scale, 8 * scale, (Color){ 255, 220, 120, 255 });
	}
	y += 2 * cell + 8 * scale;

	/* 3. the grids: pockets, rig, backpack, secure, an open case */
	y += draw_container_grids(self, "Pockets", AT_POCKETS, x0, y, cell, mouse, &hv, scale);
	y += draw_container_grids(self, "Rig", AT_RIG, x0, y, cell, mouse, &hv, scale);
	y += draw_container_grids(self, "Backpack", AT_BACKPACK, x0, y, cell, mouse, &hv, scale);
	y += draw_container_grids(self, "Secure container (kept when you die)", AT_SECURE, x0, y, cell, mouse, &hv, scale);
	if (self->grid_open_case >= 0)
		draw_container_grids(self, "Open case (right-click it to close)", PUT_CASE, x0 + 17 * cell, 30 * scale + 5 * cell + 36 * scale,
		                     cell, mouse, &hv, scale);
	/* (two lines: one ran out of the panel, into the hotbar) */
	if (craft_ui_pad_mode())
	{
		draw_text_shadow(TextFormat("%s: eat, drink, wear   %s: on the toolbar, or off it", craft_pad_role_label(self->pad, "stick-right-click"),
		                            craft_pad_role_label(self->pad, "trigger-right")),
		                 x0, self->height - 24 * scale, 7 * scale, (Color){ 180, 185, 195, 255 });
		draw_text_shadow(TextFormat("%s: turn   %s: half, or open a case", craft_pad_role_label(self->pad, "trigger-left"),
		                            craft_pad_role_label(self->pad, "face-west")),
		                 x0, self->height - 15 * scale, 7 * scale, (Color){ 180, 185, 195, 255 });
	}
	else
	{
		draw_text_shadow("click: take / put   right: half   R: turn   T: tidy up", x0, self->height - 24 * scale, 7 * scale, (Color){ 180, 185, 195, 255 });
		draw_text_shadow("U: eat, drink, wear   5-9: on the toolbar   right-click a case: open", x0, self->height - 15 * scale, 7 * scale, (Color){ 180, 185, 195, 255 });
	}
	*right = x0 + panel_w + 10 * scale;

	/* 4. the stack under the mouse: its name and size */
	if (hv.tip != NULL && craft_item_stack_is_empty(&self->cursor))
	{
		const CraftItemDef *def = craft_item_registry_get(self->items, hv.tip->item);
		CraftGridSize sz = craft_gear_table_size_of(self->gear_table, hv.tip->item);

		if (def != NULL)
		{
			const gchar *use = craft_client_use_word(self, def);

			if (use != NULL && hv.take >= 0 && hv.take < (gint)CRAFT_CLIENT_INV_SLOTS)
				craft_client_tooltip(self, hv.tip, TextFormat("%u x %u cells   %s: %s", sz.w, sz.h,
				                                              craft_ui_pad_mode() ? craft_pad_role_label(self->pad, "stick-right-click") : "U", use));
			else
				craft_client_tooltip(self, hv.tip, TextFormat("%u x %u cells", sz.w, sz.h));
		}
	}

	/* 5. keys and clicks */
	if (craft_ui_key_pressed(KEY_R) || craft_ui_nav_pressed(CRAFT_PAD_NAV_TURN))
		self->grid_rot = !self->grid_rot;
	/* (not while a stack hangs on the cursor: it might lose its place) */
	if (craft_ui_key_pressed(KEY_T) && craft_item_stack_is_empty(&self->cursor) && !craft_ui_has_text() &&
	    !IsKeyDown(KEY_LEFT_CONTROL) && !IsKeyDown(KEY_RIGHT_CONTROL))
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_GRID_OPEN, "(i)", CRAFT_GRID_TIDY));
	/* eaten, drunk or put on where it lies (0.119) */
	if (hv.tip != NULL && hv.take >= 0 && hv.take < (gint)CRAFT_CLIENT_INV_SLOTS && craft_item_stack_is_empty(&self->cursor))
		craft_client_use_hovered(self, (guint)hv.take);
	/* a stack on the cursor goes to the key pressed */
	if (!craft_item_stack_is_empty(&self->cursor))
	{
		gint k;

		for (k = 0; k < 5; k++)
			if (craft_ui_key_pressed(KEY_FIVE + k) && !craft_ui_has_text())
				craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_GRID_PUT, "(uuiib)", (guint)PUT_TOOLBAR, (guint)k, 0, 0, FALSE));
	}
	else if (hv.item_slot >= (gint)QUICK_FIRST)
	{
		gint k;

		for (k = 0; k < 5; k++)
			if (craft_ui_key_pressed(KEY_FIVE + k))
				craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_GRID_QUICK, "(uu)", (guint)hv.item_slot, (guint)(QUICK_FIRST + k)));
		/* (and off it again, 0.119) */
		if (craft_ui_nav_pressed(CRAFT_PAD_NAV_QUICK) && hv.item_slot < (gint)QUICK_END)
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_GRID_QUICK, "(uu)", (guint)hv.item_slot, (guint)hv.item_slot));
		/* (0.70) a pad's right trigger: the first free quick slot, else the first */
		if (craft_ui_nav_pressed(CRAFT_PAD_NAV_QUICK) && hv.item_slot >= (gint)QUICK_END)
		{
			for (k = 0; k < 5 && !craft_item_stack_is_empty(&self->inv[QUICK_FIRST + k]); k++)
				;
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_GRID_QUICK, "(uu)", (guint)hv.item_slot, (guint)(QUICK_FIRST + (k < 5 ? k : 0))));
		}
	}
	if (craft_item_stack_is_empty(&self->cursor))
	{
		if (hv.take >= 0 && (craft_ui_pressed(MOUSE_BUTTON_LEFT) || craft_ui_pressed(MOUSE_BUTTON_RIGHT)))
		{
			gboolean shift = craft_ui_shift();
			const CraftGearContainer *c = (hv.item_slot >= 0) ? craft_gear_table_container(self->gear_table, self->inv[hv.item_slot].item) : NULL;

			/* right-click on a case opens it (or closes it) */
			if (craft_ui_pressed(MOUSE_BUTTON_RIGHT) && c != NULL && c->kind == CRAFT_GEAR_KIND_CASE)
				craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_GRID_OPEN, "(i)",
				                                                self->grid_open_case == hv.item_slot ? -1 : hv.item_slot));
			else
				craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_GRID_TAKE, "(uu)", (guint)hv.take,
				                                                shift ? (guint)CRAFT_CLICK_SHIFT
				                                                : craft_ui_pressed(MOUSE_BUTTON_RIGHT) ? (guint)CRAFT_CLICK_RIGHT
				                                                : (guint)CRAFT_CLICK_LEFT));
		}
	}
	else if (hv.put_where >= 0 && craft_ui_pressed(MOUSE_BUTTON_LEFT))
	{
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_GRID_PUT, "(uuiib)", (guint)hv.put_where, hv.put_grid,
		                                                (gint32)hv.put_x, (gint32)hv.put_y, self->grid_rot));
	}
	/* the cursor's stack drawn over its cells, turned as it will go down */
	if (!craft_item_stack_is_empty(&self->cursor))
	{
		CraftGridSize sz = craft_gear_table_size_of(self->gear_table, self->cursor.item);
		gint w;
		gint h;

		covered(sz, self->grid_rot, &w, &h);
		draw_item_over(self, &self->cursor, (gint)mouse.x - cell / 2, (gint)mouse.y - cell / 2, w * cell, h * cell, scale);
	}
}

/**
 * craft_client_bodies_hud: (skip)
 * @self: the client
 * @scale: the HUD's scale
 *
 * Where the nearest of the player's bodies, or of what they dropped when
 * they died (0.97), lies: how far and which way.
 */
void
craft_client_bodies_hud(
	CraftClient *self,
	gint         scale
){
	gdouble best = G_MAXDOUBLE;
	gdouble dx = 0.0;
	gdouble dz = 0.0;
	gdouble dy = 0.0;
	guint i;
	gdouble yaw;
	gdouble ang;
	const gchar *dir;
	const gchar *line;

	if (self->body_marks == NULL || self->body_marks->len == 0 || self->dead)
		return;
	for (i = 0; i < self->body_marks->len / 3; i++)
	{
		gdouble *p = &g_array_index(self->body_marks, gdouble, i * 3);
		gdouble ddx = p[0] - self->pos[0];
		gdouble ddz = p[2] - self->pos[2];
		gdouble d = sqrt(ddx * ddx + ddz * ddz);

		/* (0.97) "1600025 m to your right": the worlds are bands of one map */
		if (craft_dimension_at(p[0], p[2]) != craft_dimension_at(self->pos[0], self->pos[2]))
			continue;
		if (d < best)
		{
			best = d;
			dx = ddx;
			dz = ddz;
			dy = p[1] - self->pos[1];
		}
	}
	if (best == G_MAXDOUBLE)
	{
		line = "What you lost lies in another world";
		draw_text_shadow(line, (self->width - MeasureText(line, 9 * scale)) / 2, (self->boss_bar ? 34 : 26) * scale, 9 * scale, (Color){ 255, 200, 150, 255 });
		return;
	}
	/* the bearing against where the player faces: yaw 0 looks to -z */
	yaw = self->yaw * G_PI / 180.0;
	ang = atan2(-dx, -dz) - yaw;
	while (ang > G_PI)
		ang -= 2.0 * G_PI;
	while (ang < -G_PI)
		ang += 2.0 * G_PI;
	dir = (fabs(ang) < G_PI / 8) ? "ahead" : (fabs(ang) > 7 * G_PI / 8) ? "behind" : (ang > 0) ? "to your left" : "to your right";
	/* (0.97) "1 m ahead", at the foot of a cliff with the pack on top of it */
	if (fabs(dy) > 3.5)
		line = TextFormat("What you lost: %.0f m %s, %.0f m %s", best, dir, fabs(dy), (dy > 0.0) ? "up" : "down");
	else
		line = TextFormat("What you lost: %.0f m %s", best, dir);
	draw_text_shadow(line, (self->width - MeasureText(line, 9 * scale)) / 2, (self->boss_bar ? 34 : 26) * scale, 9 * scale, (Color){ 255, 200, 150, 255 });
}

/**
 * craft_client_grid_reset: (skip)
 * @self: the client
 *
 * A new connection: no grid inventory until the server says so.
 */
void
craft_client_grid_reset(
	CraftClient *self
){
	self->weapon_pick = TRUE;
	self->grid_on = FALSE;
	self->grid_open_case = -1;
	self->grid_rot = FALSE;
	memset(self->grid_gear, 0, sizeof(self->grid_gear));
	memset(self->grid_place, 0, sizeof(self->grid_place));
	if (self->grid_case != NULL)
		g_array_set_size(self->grid_case, 0);
	if (self->body_marks != NULL)
		g_array_set_size(self->body_marks, 0);
}
