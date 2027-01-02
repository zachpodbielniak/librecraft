/* craft-client-hud.c - what is drawn over the world: crosshair, hotbar, chat, overlays
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>

#define WINDOW_CELL (20)   /* a slot in a window, and the gap between two, at scale one */
#define WINDOW_GAP  (2)
#define CHAT_SHOW_US (10 * G_USEC_PER_SEC)

/*
 * gui_scale:
 *
 * client.display.gui_scale, or one picked from the window height.
 */
/**
 * craft_client_gui_scale: (skip)
 * @self: the client
 *
 * Returns: client.display.gui_scale, or one picked from the window
 *   height when it is 0 (auto)
 */
gint
craft_client_gui_scale(
	CraftClient *self
){
	gint s = (gint)craft_config_get_int(self->config, "client.display.gui_scale");

	if (s > 0)
		return s;
	/* (0.97: as the menus have it; 720 lines: 2, 1080: 3) */
	return MAX(1, (self->height + 179) / 360);
}

static gint
gui_scale(
	CraftClient *self
){
	return craft_client_gui_scale(self);
}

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

/**
 * craft_client_add_chat: (skip)
 * @self: the client
 * @text: a line to show
 */
void
craft_client_add_chat(
	CraftClient    *self,
	const gchar *text
){
	CraftChatLine *line = g_new0(CraftChatLine, 1);

	/* (what a player wrote stays as they wrote it) */
	line->text = (text[0] == '<') ? g_strdup(text) : craft_client_pretty(self, text);
	line->when = g_get_monotonic_time();
	if (self->control != NULL)
		craft_control_said(self->control, text);
	g_ptr_array_add(self->chat, line);
	if (self->chat->len > CRAFT_CHAT_LINES)
		g_ptr_array_remove_index(self->chat, 0);
	/* (0.97) one's own death: the death screen says of what */
	{
		g_autofree gchar *player = craft_config_get_string(self->config, "client.player.name");
		g_autofree gchar *mine = g_strdup_printf("%s died", player);

		if (g_str_has_prefix(text, mine))
		{
			const gchar *of = strstr(text, "died: ");

			g_free(self->died_of);
			self->died_of = (of != NULL) ? g_strdup_printf("It was %s.", of + strlen("died: ")) : NULL;
		}
	}
}

/**
 * craft_client_handle_chat_input: (skip)
 * @self: the client
 *
 * While the chat line is open: typed characters, backspace, enter sends,
 * escape cancels.
 */
void
craft_client_handle_chat_input(
	CraftClient *self
){
	gint ch;

	craft_ui_text(self->chat_input->str, TRUE);
	while ((ch = craft_ui_char()) > 0)
	{
		if (self->chat_input->len < 240)
			g_string_append_unichar(self->chat_input, (gunichar)ch);
	}
	if (craft_ui_key_pressed(KEY_BACKSPACE) || IsKeyPressedRepeat(KEY_BACKSPACE))
	{
		if (self->chat_input->len > 0)
		{
			const gchar *last = g_utf8_find_prev_char(self->chat_input->str,
			                                          self->chat_input->str + self->chat_input->len);

			g_string_truncate(self->chat_input, (gsize)(last - self->chat_input->str));
		}
	}
	if (craft_ui_key_pressed(KEY_ENTER))
	{
		if (g_str_has_prefix(self->chat_input->str, "/cutscene"))
			craft_client_cutscene_asked(self);
		if (self->chat_input->len > 0)
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", self->chat_input->str));
		g_string_truncate(self->chat_input, 0);
		self->chat_open = FALSE;
	}
	else if (craft_ui_key_pressed(KEY_ESCAPE))
	{
		g_string_truncate(self->chat_input, 0);
		self->chat_open = FALSE;
	}
}

/*
 * item_color:
 *
 * An item's colour as raylib wants it.
 */
static Color
item_color(
	CraftClient *self,
	guint16      item
){
	const CraftItemDef *def = craft_item_registry_get(self->items, item);

	if (def == NULL)
		return (Color){ 255, 0, 255, 255 };
	return (Color){ def->color[0], def->color[1], def->color[2], 255 };
}

/*
 * draw_icon:
 *
 * An item icon in a cell: blocks as a little cube face (lit top, darker
 * side), tools as a handle and head, other items as a gem.  The count
 * goes in the corner, and a tool's wear as a bar.
 */
static void
draw_icon(
	CraftClient          *self,
	const CraftItemStack *st,
	gint                  x,
	gint                  y,
	gint                  size,
	gint                  scale
){
	const CraftItemDef *def;
	Color c;
	Color dark;
	gint inset = size / 6;
	gint w = size - 2 * inset;

	if (craft_item_stack_is_empty(st))
		return;
	def = craft_item_registry_get(self->items, st->item);
	c = item_color(self, st->item);
	dark = (Color){ (guint8)(c.r * 0.65), (guint8)(c.g * 0.65), (guint8)(c.b * 0.65), 255 };
	/* the painted icon when there is one; the shapes are the fallback */
	if (craft_client_draw_item_art(self, def, x, y, size))
		;
	else if (def == NULL || def->kind == CRAFT_ITEM_KIND_BLOCK)
	{
		DrawRectangle(x + inset, y + inset, w, w / 2, c);
		DrawRectangle(x + inset, y + inset + w / 2, w, w - w / 2, dark);
	}
	else if (def->kind == CRAFT_ITEM_KIND_TOOL)
	{
		DrawLineEx((Vector2){ (gfloat)(x + inset), (gfloat)(y + size - inset) },
		           (Vector2){ (gfloat)(x + size - inset * 2), (gfloat)(y + inset * 2) }, (gfloat)MAX(2, scale * 2),
		           (Color){ 120, 85, 50, 255 });
		DrawRectangle(x + size / 2, y + inset, w / 2, w / 3, c);
	}
	else
	{
		DrawPoly((Vector2){ (gfloat)(x + size / 2), (gfloat)(y + size / 2) }, def->kind == CRAFT_ITEM_KIND_FOOD ? 8 : 5,
		         (gfloat)w / 2.0f, 0.0f, c);
	}
	/* a worn tool's wear, over either picture */
	if (def != NULL && def->durability > 0 && st->damage > 0 &&
	    (def->kind == CRAFT_ITEM_KIND_TOOL || (self->combat != NULL && craft_combat_table_weapon(self->combat, def->id) != NULL)))
	{
		gfloat left = 1.0f - (gfloat)st->damage / (gfloat)def->durability;

		DrawRectangle(x + inset, y + size - inset, w, MAX(1, scale), (Color){ 0, 0, 0, 255 });
		DrawRectangle(x + inset, y + size - inset, (gint)(w * left), MAX(1, scale),
		              (Color){ (guint8)(255 * (1.0f - left)), (guint8)(255 * left), 0, 255 });
	}
	if (st->count > 1)
	{
		const gchar *n = TextFormat("%u", st->count);

		draw_text_shadow(n, x + size - MeasureText(n, 8 * scale) - scale, y + size - 9 * scale, 8 * scale, RAYWHITE);
	}
}

/**
 * craft_client_draw_stack_icon: (skip)
 * @self: the client
 * @st: a stack
 * @x: left
 * @y: top
 * @size: the square's side
 *
 * An item's icon as the inventory draws it (the recipe book uses it).
 */
void
craft_client_draw_stack_icon(
	CraftClient          *self,
	const CraftItemStack *st,
	gint                  x,
	gint                  y,
	gint                  size
){
	draw_icon(self, st, x, y, size, gui_scale(self));
}

static void
draw_hotbar(
	CraftClient *self,
	gint      scale
){
	gint cell = 22 * scale;
	gint gap = 2 * scale;
	gint total = CRAFT_HOTBAR_SIZE * cell + (CRAFT_HOTBAR_SIZE - 1) * gap;
	gint x0 = (self->width - total) / 2;
	gint y0 = self->height - cell - 8 * scale;
	guint i;
	const CraftItemDef *def;

	DrawRectangle(x0 - 3 * scale, y0 - 3 * scale, total + 6 * scale, cell + 6 * scale, (Color){ 0, 0, 0, 110 });
	for (i = 0; i < CRAFT_HOTBAR_SIZE; i++)
	{
		gint x = x0 + (gint)i * (cell + gap);

		DrawRectangle(x, y0, cell, cell, (Color){ 40, 40, 44, 200 });
		draw_icon(self, &self->inv[i], x, y0, cell, scale);
		if (i == self->selected)
			DrawRectangleLinesEx((Rectangle){ (gfloat)(x - scale), (gfloat)(y0 - scale), (gfloat)(cell + 2 * scale),
			                                  (gfloat)(cell + 2 * scale) }, (gfloat)(2 * scale), RAYWHITE);
	}
	/* (0.95) the off hand, left of it, while there is something in it */
	if (craft_client_offhand(self) != NULL)
	{
		gint x = x0 - cell - 10 * scale;

		DrawRectangle(x - 3 * scale, y0 - 3 * scale, cell + 6 * scale, cell + 6 * scale, (Color){ 0, 0, 0, 110 });
		DrawRectangle(x, y0, cell, cell, (Color){ 40, 40, 44, 200 });
		draw_icon(self, &self->armour[CRAFT_ARMOUR_OFFHAND], x, y0, cell, scale);
	}
	/* (at the controls the dashboard and its keys are written there) */
	def = (self->train != 0 || self->vehicle != 0) ? NULL : craft_client_held(self);
	if (def != NULL)
	{
		const gchar *label = craft_client_item_label(self, def->id);
		gint w = MeasureText(label, 10 * scale);

		/* above the bars; above the drops and the warmth line too where the mode has them (0.54) */
		draw_text_shadow(label, (self->width - w) / 2,
		                 y0 - 16 * scale - (self->mode == CRAFT_GAME_MODE_SURVIVAL ? 12 * scale : 0) -
		                 ((self->mode == CRAFT_GAME_MODE_SURVIVAL && (self->needs_flags & 3u) != 0) ? 10 * scale : 0),
		                 10 * scale, RAYWHITE);
	}

	/* a train's dashboard (0.48): its gauges, then the controls */
	{
		g_autofree gchar *dash = craft_client_trains_hud(self);

		if (dash != NULL)
		{
			g_auto(GStrv) lines = g_strsplit(dash, "\n", 4);
			/* (each line more starts it a line higher, 0.127) */
			gint top = 32 + 14 * (gint)g_strv_length(lines);
			guint k;

			for (k = 0; lines[k] != NULL; k++)
			{
				gint w = MeasureText(lines[k], 10 * scale);

				/* (a dark strip, as a vehicle's has: they were lost on gravel) */
				DrawRectangle((self->width - w) / 2 - 4 * scale, y0 - (top - 14 * (gint)k) * scale, w + 8 * scale, 14 * scale, (Color){ 0, 0, 0, 130 });
				draw_text_shadow(lines[k], (self->width - w) / 2, y0 - (top - 2 - 14 * (gint)k) * scale, 10 * scale,
				                 k == 0 ? (Color){ 255, 230, 150, 255 } : (Color){ 220, 220, 220, 255 });
			}
		}
	}

	/* the dashboard of a vehicle ridden, high over the hotbar */
	{
		g_autofree gchar *dash = craft_client_vehicles_hud(self);

		if (dash != NULL)
		{
			gint w = MeasureText(dash, 10 * scale);
			/* (above the oxygen gauge where there is one, 0.79) */
			gint y = y0 - (craft_dimension_airless(craft_dimension_at(self->pos[0], self->pos[2])) ? 62 : 44) * scale;

			/* on a dark strip: pale letters are lost against a bright sky */
			DrawRectangle((self->width - w) / 2 - 4 * scale, y - 2 * scale, w + 8 * scale, 14 * scale, (Color){ 0, 0, 0, 130 });
			draw_text_shadow(dash, (self->width - w) / 2, y, 10 * scale, (Color){ 255, 230, 150, 255 });
		}
	}

	/* the camper stood in (0.60): its battery, water and systems */
	{
		g_autofree gchar *rv = craft_client_rv_hud(self);

		if (rv != NULL)
		{
			gint w = MeasureText(rv, 10 * scale);

			/* over the dashboard's line, wherever that is (0.97) */
			gint y = y0 - ((craft_dimension_airless(craft_dimension_at(self->pos[0], self->pos[2])) ? 62 : 44) + 14) * scale;

			DrawRectangle((self->width - w) / 2 - 4 * scale, y - 2 * scale, w + 8 * scale, 14 * scale, (Color){ 0, 0, 0, 130 });
			draw_text_shadow(rv, (self->width - w) / 2, y, 10 * scale, (Color){ 190, 230, 255, 255 });
		}
	}

	/* health and food above the hotbar in survival */
	if (self->mode == CRAFT_GAME_MODE_SURVIVAL)
	{
		gint bar_y = y0 - 12 * scale;
		gint i2;

		for (i2 = 0; i2 < 10; i2++)
		{
			gint hx = x0 + i2 * 9 * scale;
			gint fx = x0 + total - (i2 + 1) * 9 * scale;
			gdouble h = self->health - i2 * 2.0;
			gdouble f = self->food - i2 * 2.0;

			craft_look_symbol(CRAFT_LOOK_HEART, hx, bar_y, scale, CLAMP(h / 2.0, 0.0, 1.0), (Color){ 222, 40, 48, 255 });
			craft_look_symbol(CRAFT_LOOK_FOOD, fx, bar_y, scale, CLAMP(f / 2.0, 0.0, 1.0), (Color){ 206, 138, 66, 255 });
		}
		/* thirst and warmth (0.54): a row of drops over the food */
		craft_client_needs_hud(self, x0, total, bar_y, scale);
		/* breath, over the food (and the drops), while it is running out or coming back */
		if (self->air < 0.999)
		{
			gint air_y = bar_y - ((self->needs_flags & 1u) ? 20 : 10) * scale;
			gint bubbles = (gint)ceil(self->air * 10.0);

			for (i2 = 0; i2 < bubbles; i2++)
			{
				gint ax = x0 + total - (i2 + 1) * 9 * scale;

				craft_look_symbol(CRAFT_LOOK_BUBBLE, ax, air_y, scale, 1.0, (Color){ 140, 200, 255, 255 });
			}
		}
	}
}

/*
 * draw_fluid_view:
 *
 * With the eyes under a fluid, the view takes on its colour: a light blue
 * veil under water, near darkness in crude oil, a glare in lava.
 */
static void
draw_fluid_view(
	CraftClient *self
){
	guint8 rgba[4];
	guint8 alpha;
	const gchar *name;

	if (self->eye_fluid == LRG_VOXEL_AIR || self->dead)
		return;
	lrg_voxel_block_registry_get_color(self->registry, self->eye_fluid, rgba);
	name = lrg_voxel_block_registry_get_name(self->registry, self->eye_fluid);
	alpha = (g_strcmp0(name, "water") == 0) ? 90 : (g_strcmp0(name, "crude_oil") == 0) ? 235 : 200;
	/* (0.94) a mask: one sees, through a frame */
	if (craft_client_wears(self, "diving_mask"))
	{
		alpha = (guint8)(alpha * 0.32);
		DrawRectangle(0, 0, self->width, self->height, (Color){ rgba[0], rgba[1], rgba[2], alpha });
		DrawRectangleGradientH(0, 0, self->width / 7, self->height, (Color){ 8, 12, 16, 205 }, (Color){ 8, 12, 16, 0 });
		DrawRectangleGradientH(self->width - self->width / 7, 0, self->width / 7, self->height, (Color){ 8, 12, 16, 0 }, (Color){ 8, 12, 16, 205 });
		return;
	}
	DrawRectangle(0, 0, self->width, self->height, (Color){ rgba[0], rgba[1], rgba[2], alpha });
}

/* ── the inventory screen ────────────────────────────────────────────── */

#define SLOT_OUTPUT_ID (45)
#define SLOT_CONTAINER (200)
#define SLOT_ARMOUR    (46)

static gboolean is_robot_window (CraftClient *self);
#define PALETTE_COLS   (9)
#define PALETTE_ROWS   (5)

typedef struct
{
	gint cell;
	gint gap;
	gint x0;
	gint y0;
} Layout;

static gint draw_robot (CraftClient *self, Layout *l, gint top, Vector2 mouse, gint scale);

static void
slot_rect(
	Layout *l,
	guint   slot,
	guint   grid_size,
	gint   *x,
	gint   *y
){
	gint step = l->cell + l->gap;

	if (slot < 9)
	{
		/* the hotbar row, below the three main rows */
		*x = l->x0 + (gint)slot * step;
		*y = l->y0 + 4 * step + l->gap * 3;
	}
	else if (slot < 36)
	{
		*x = l->x0 + (gint)((slot - 9) % 9) * step;
		*y = l->y0 + (gint)(1 + (slot - 9) / 9) * step;
	}
	else if (slot < 45)
	{
		guint c = slot - 36;

		*x = l->x0 + (gint)(c % grid_size) * step;
		*y = l->y0 - (gint)(grid_size - c / grid_size) * step - l->gap * 2;
	}
	else
	{
		*x = l->x0 + (gint)(grid_size + 2) * step;
		*y = l->y0 - (gint)(grid_size + 1) * step / 2 - l->gap * 2;
	}
}

/* one slot cell with its stack; returns whether the mouse is over it */
static gboolean
draw_slot(
	CraftClient          *self,
	const CraftItemStack *st,
	gint                  x,
	gint                  y,
	gint                  cell,
	Vector2               mouse,
	gint                  scale
){
	gboolean over = (mouse.x >= x && mouse.x < x + cell && mouse.y >= y && mouse.y < y + cell);

	craft_ui_target((Rectangle){ (gfloat)x, (gfloat)y, (gfloat)cell, (gfloat)cell });
	/* (one of the open window's is known by where it is kept) */
	craft_input_note_slot(st->item, st->count, x, y, cell,
	                      (st >= self->container && st < self->container + G_N_ELEMENTS(self->container)) ? (gint)(st - self->container) : -1);
	craft_look_slot(x, y, cell, cell, scale);
	draw_icon(self, st, x, y, cell, scale);
	if (over)
		DrawRectangle(x, y, cell, cell, (Color){ 255, 255, 255, 60 });
	return over;
}

/* a window's title from its kind: "combustion_generator" → "Combustion generator" */
static const gchar *
container_title(
	const gchar *kind
){
	static gchar buf[64];
	gsize i;

	g_strlcpy(buf, kind != NULL ? kind : "", sizeof(buf));
	for (i = 0; buf[i] != '\0'; i++)
		if (buf[i] == '_')
			buf[i] = ' ';
	buf[0] = g_ascii_toupper(buf[0]);
	return buf;
}

/* the window's "bar:" and "text:" entries, sorted by label */
static GPtrArray *
machine_lines(
	CraftClient *self
){
	GPtrArray *keys = g_ptr_array_new_with_free_func(g_free);
	GVariantIter iter;
	const gchar *key;

	if (self->container_props == NULL)
		return keys;
	g_variant_iter_init(&iter, self->container_props);
	while (g_variant_iter_next(&iter, "{&sv}", &key, NULL))
		if (g_str_has_prefix(key, "bar:") || g_str_has_prefix(key, "text:"))
			g_ptr_array_add(keys, g_strdup(key));
	g_ptr_array_sort_values(keys, (GCompareFunc)g_strcmp0);
	return keys;
}

/*
 * machine_buttons:
 *
 * The window's buttons (0.39): `button:<n>:<id>` properties whose value
 * is the label, in order of their keys.
 */
static GPtrArray *
machine_buttons(
	CraftClient *self
){
	GPtrArray *keys = g_ptr_array_new_with_free_func(g_free);
	GVariantIter iter;
	const gchar *key;

	if (self->container_props == NULL)
		return keys;
	g_variant_iter_init(&iter, self->container_props);
	while (g_variant_iter_next(&iter, "{&sv}", &key, NULL))
		if (g_str_has_prefix(key, "button:") && strchr(key + 7, ':') != NULL)
			g_ptr_array_add(keys, g_strdup(key));
	g_ptr_array_sort_values(keys, (GCompareFunc)g_strcmp0);
	return keys;
}

/*
 * buttons_per_row:
 *
 * Four, or as few as the longest label takes to fit its button (0.97): the
 * names of what can be researched ran into each other.
 */
static guint
buttons_per_row(
	CraftClient     *self,
	const GPtrArray *buttons
){
	gint longest = 0;
	guint n = 4;
	guint i;

	for (i = 0; i < buttons->len; i++)
	{
		const gchar *label = "";

		g_variant_lookup(self->container_props, g_ptr_array_index((GPtrArray *)buttons, i), "&s", &label);
		/* (no letter is drawn smaller than 10, whatever is asked for) */
		longest = MAX(longest, MeasureText(*label == '*' ? label + 1 : label, 10));
	}
	/* nine slots and their gaps are 196 wide at scale 1 */
	while (n > 1 && 196 / (gint)n - 8 < longest)
		n--;
	return n;
}

/* the open window is an auto-crafter's (its describe() says layout: crafter) */
static gboolean
is_crafter_window(
	CraftClient *self
){
	const gchar *layout = NULL;

	return self->container_props != NULL && g_variant_lookup(self->container_props, "layout", "&s", &layout) &&
	       g_strcmp0(layout, "crafter") == 0;
}

static GPtrArray *broken (const gchar *text,
                          gint         size,
                          gint         wide);

/* a line of a machine's window as one reads it: "sour_crude 0 / 4000" is
 * the name of a fluid, which no item has */
static gchar *
window_line(
	CraftClient *self,
	const gchar *text
){
	gchar *line = craft_client_pretty(self, text);
	gsize i;

	for (i = 1; line[0] != '\0' && line[i] != '\0' && line[i + 1] != '\0'; i++)
		if (line[i] == '_' && g_ascii_isalnum(line[i - 1]) && g_ascii_isalnum(line[i + 1]))
			line[i] = ' ';
	line[0] = g_ascii_toupper(line[0]);
	return line;
}

/* the parts a text line is broken into to stay inside the window (0.97) */
static GPtrArray *
line_parts(
	CraftClient *self,
	const gchar *key
){
	/* ("text:2|what it says": its place among the others, 0.97) */
	const gchar *text = key + strlen("text:");
	g_autofree gchar *line = window_line(self, (g_ascii_isdigit(text[0]) && text[1] == '|') ? text + 2 : text);

	/* (as at the smallest scale, where letters are as wide as they get for
	 * their window: ten pixels is the least the font is drawn at) */
	return broken(line, 10, 9 * (WINDOW_CELL + WINDOW_GAP) - WINDOW_GAP);
}

/* the parts a line of the window is written in: a text's; and a bar's when
 * its words do not fit into it ("Power: not connected (needs 200-500 V AC)"
 * ran out of the window, 0.97); %NULL for a bar that is one */
static GPtrArray *
written_parts(
	CraftClient *self,
	const gchar *key
){
	g_autofree gchar *line = NULL;
	GPtrArray *parts;

	if (g_str_has_prefix(key, "text:"))
		return line_parts(self, key);
	line = window_line(self, key + strlen("bar:"));
	{
		/* as small as a bar's words may get.  How large the window is drawn
		 * is not known here (it depends on its rows, and they on this): an
		 * empty bar, which is what a fault has, is measured for the smallest */
		gdouble value = 0.0;
		gint scale;

		g_variant_lookup(self->container_props, key, "d", &value);
		scale = (value > 0.0) ? MAX(1, craft_client_gui_scale(self)) : 1;
		if (MeasureText(line, 5 * scale) <= (9 * (WINDOW_CELL + WINDOW_GAP) - WINDOW_GAP - 4) * scale)
			return NULL;
	}
	parts = broken(line, 10, 9 * (WINDOW_CELL + WINDOW_GAP) - WINDOW_GAP);
	if (parts->len > 1)
		return parts;
	g_ptr_array_unref(parts);
	return NULL;
}

/* a robot's panel has its screen where the player's gear would be */
static gboolean
robot_layout(
	CraftClient *self
){
	const gchar *layout = NULL;

	return self->container_props != NULL && g_variant_lookup(self->container_props, "layout", "&s", &layout) && g_strcmp0(layout, "robot") == 0;
}

static gboolean
terminal_on(
	CraftClient *self
){
	gboolean on = FALSE;

	return self->container_props != NULL && g_variant_lookup(self->container_props, "on", "b", &on) && on;
}

/* how many of a machine's slots are its to use: a station's grow with its
 * level (0.97, "slots") */
static guint
machine_slots(
	CraftClient *self
){
	guint n = self->container_size;

	if (self->container_props != NULL)
		g_variant_lookup(self->container_props, "slots", "u", &n);
	return MIN(n, self->container_size);
}

/*
 * turn_pages:
 *
 * "page 1 of 3" under a window's slots, 27 to a page (0.96), turned by the
 * wheel, the shoulder buttons or a click on it.  Leaves the page in
 * container_page and returns its first slot.
 */
static guint
turn_pages(
	CraftClient *self,
	Layout      *l,
	gint         y,
	guint        pages,
	Vector2      mouse,
	gint         scale
){
	if (pages > 1)
	{
		gint step = l->cell + l->gap;
		const gchar *label = TextFormat("page %u of %u", MIN(self->container_page, pages - 1) + 1, pages);
		gint w = MeasureText(label, 8 * scale);
		Rectangle r = { (gfloat)(l->x0 + 9 * step - l->gap - w), (gfloat)y, (gfloat)w, (gfloat)(9 * scale) };
		gfloat wheel = craft_ui_wheel();
		gint turn = (wheel < 0.0f ? 1 : wheel > 0.0f ? -1 : 0) + craft_ui_tab();

		if (craft_ui_pressed(MOUSE_BUTTON_LEFT) && CheckCollisionPointRec(mouse, r))
			self->container_page = (self->container_page + 1) % pages;
		else if (turn > 0)
			self->container_page++;
		else if (turn < 0 && self->container_page > 0)
			self->container_page--;
		draw_text_shadow(label, (gint)r.x, (gint)r.y, 8 * scale, RAYWHITE);
	}
	self->container_page = MIN(self->container_page, MAX(pages, 1u) - 1);
	return self->container_page * 27u;
}

/*
 * machine_rows:
 *
 * How many slot rows a machine window needs: its slots, then a bar every
 * half row.
 */
static gint
machine_rows(
	CraftClient *self
){
	g_autoptr(GPtrArray) lines = machine_lines(self);
	g_autoptr(GPtrArray) buttons = machine_buttons(self);
	guint per_row = buttons_per_row(self, buttons);
	gint button_rows = (gint)((buttons->len + per_row - 1) / per_row);
	guint n = 0;
	guint i;

	for (i = 0; i < lines->len; i++)
	{
		const gchar *key = g_ptr_array_index(lines, i);
		g_autoptr(GPtrArray) parts = written_parts(self, key);

		n += (parts != NULL) ? MAX(parts->len, 1u) : 1u;
	}

	/* an auto-crafter (0.35): a 3 x 3 grid, then its bars */
	if (is_crafter_window(self))
		return 3 + (gint)(n + 1) / 2 + button_rows;
	{
		guint slots = machine_slots(self);

		/* its slots, nine to a row and three rows to a page */
		return MAX(2, (gint)(2u * MIN((slots + 8u) / 9u, 3u) + (slots > 27u ? 1u : 0u) + n + 1) / 2 + button_rows);
	}
}

/*
 * draw_machine_buttons:
 *
 * The window's buttons, up to four to a row from @top; a click sends the
 * button's id (#CRAFT_PACKET_CONTAINER_ACTION).  A button whose label
 * starts with "*" is drawn pressed (the selected mode of a robot), the
 * star left out.
 *
 * Returns: the y below the last row
 */
static gint
draw_machine_buttons(
	CraftClient *self,
	Layout      *l,
	gint         top,
	Vector2      mouse,
	gint         scale
){
	g_autoptr(GPtrArray) buttons = machine_buttons(self);
	gint step = l->cell + l->gap;
	guint per_row = buttons_per_row(self, buttons);
	gint w = (9 * step - l->gap) / (gint)per_row - l->gap;
	gint h = step - l->gap * 2;
	gint y = top;
	guint i;

	for (i = 0; i < buttons->len; i++)
	{
		const gchar *key = g_ptr_array_index(buttons, i);
		const gchar *id = strchr(key + 7, ':') + 1;
		const gchar *label = "";
		gint x = l->x0 + (gint)(i % per_row) * (w + l->gap);
		Rectangle r;
		gboolean on;
		gboolean over;

		if (i > 0 && i % per_row == 0)
			y += step;
		g_variant_lookup(self->container_props, key, "&s", &label);
		on = (*label == '*');
		if (on)
			label++;
		r = (Rectangle){ (gfloat)x, (gfloat)y, (gfloat)w, (gfloat)h };
		over = CheckCollisionPointRec(mouse, r);
		craft_ui_target(r);
		DrawRectangleRec(r, on ? (Color){ 214, 156, 46, 255 } : over ? (Color){ 96, 96, 104, 255 } : (Color){ 70, 70, 74, 255 });
		DrawRectangleLinesEx(r, (gfloat)scale, (Color){ 30, 30, 34, 255 });
		draw_text_shadow(label, x + (w - MeasureText(label, 8 * scale)) / 2, y + (h - 8 * scale) / 2, 8 * scale, RAYWHITE);
		if (over && craft_ui_pressed(MOUSE_BUTTON_LEFT))
		{
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", id, ""));
			craft_client_audio_play(self, CRAFT_SOUND_CLICK, NULL);
		}
	}
	return buttons->len > 0 ? y + step : top;
}

/*
 * draw_machine:
 *
 * A machine's window: its slots in a row, then one labelled bar per
 * "bar:<label>" property (0..1) and one line per "text:<line>".
 *
 * Returns: the hovered container slot (200 + n), or -1
 */
static gint
draw_machine(
	CraftClient *self,
	Layout      *l,
	gint         top,
	Vector2      mouse,
	gint         scale
){
	g_autoptr(GPtrArray) lines = machine_lines(self);
	gint step = l->cell + l->gap;
	gint y = top;
	gint hover = -1;
	guint i;

	if (is_crafter_window(self) && self->container_size >= 10)
	{
		/* an auto-crafter (0.35): the grid, an arrow, the output */
		for (i = 0; i < 9; i++)
			if (draw_slot(self, &self->container[i], l->x0 + (gint)(i % 3) * step, y + (gint)(i / 3) * step, l->cell, mouse,
			              scale))
				hover = SLOT_CONTAINER + (gint)i;
		DrawRectangle(l->x0 + 3 * step + l->gap * 2, y + step + l->cell / 3, 2 * step - l->gap * 4, l->cell / 3,
		              (Color){ 200, 200, 205, 255 });
		if (draw_slot(self, &self->container[9], l->x0 + 5 * step + l->gap, y + step, l->cell, mouse, scale))
			hover = SLOT_CONTAINER + 9;
		y += 3 * step + l->gap;
	}
	else
	{
		/* (0.97) all of them: only nine were ever drawn, and a stash has 81 */
		guint slots = machine_slots(self);
		guint rows = MIN((slots + 8u) / 9u, 3u);
		guint first = turn_pages(self, l, y + (gint)rows * step, (slots + 26u) / 27u, mouse, scale);

		for (i = first; i < MIN(slots, first + 27u); i++)
			if (draw_slot(self, &self->container[i], l->x0 + (gint)((i - first) % 9) * step, y + (gint)((i - first) / 9) * step,
			              l->cell, mouse, scale))
				hover = SLOT_CONTAINER + (gint)i;
		if (slots > 0)
			y += (gint)rows * step + l->gap + (slots > 27u ? step / 2 : 0);
	}
	for (i = 0; i < lines->len; i++, y += step / 2)
	{
		const gchar *key = g_ptr_array_index(lines, i);
		gdouble value = 0.0;
		gint w = 9 * step - l->gap;

		g_variant_lookup(self->container_props, key, "d", &value);
		{
			g_autoptr(GPtrArray) parts = written_parts(self, key);
			guint k;

			for (k = 0; parts != NULL && k < parts->len; k++)
			{
				y += (k > 0) ? step / 2 : 0;
				draw_text_shadow(g_ptr_array_index(parts, k), l->x0, y, 8 * scale, RAYWHITE);
			}
			if (parts != NULL)
				continue;
		}
		DrawRectangle(l->x0, y, w, step / 2 - l->gap, (Color){ 70, 70, 74, 255 });
		DrawRectangle(l->x0, y, (gint)(w * CLAMP(value, 0.0, 1.0)), step / 2 - l->gap, (Color){ 214, 156, 46, 255 });
		{
			g_autofree gchar *line = window_line(self, key + 4);
			gint size = 7 * scale;

			/* (a bar is one line: smaller when it does not fit) */
			while (size > 5 * scale && MeasureText(line, size) > w - 4 * scale)
				size--;
			draw_text_shadow(line, l->x0 + 2 * scale, y + scale + (7 * scale - size) / 2, size, RAYWHITE);
		}
	}
	draw_machine_buttons(self, l, y + l->gap, mouse, scale);
	return hover;
}

/*
 * draw_trader:
 *
 * A trade window (0.37): what the trader sells on the left, what it buys
 * on the right, one offer a row: what you give, an arrow, what you get,
 * and its note (lots left, or whether it is glutted).  Slot 2r and 2r + 1
 * are row r's; the right column's rows are 6 to 11.  A click on either
 * trades once, a shift click up to eight times.
 *
 * Returns: the hovered container slot (200 + n), or -1
 */
static gint
draw_trader(
	CraftClient *self,
	Layout      *l,
	gint         top,
	Vector2      mouse,
	gint         scale
){
	gint step = l->cell + l->gap;
	gint col_w = 9 * step / 2;
	gint hover = -1;
	guint r;

	/* the first row holds the column headings */
	draw_text_shadow("They sell", l->x0, top + step / 3, 7 * scale, RAYWHITE);
	draw_text_shadow("They buy", l->x0 + col_w, top + step / 3, 7 * scale, RAYWHITE);
	top += step;
	for (r = 0; r < 12; r++)
	{
		guint give = 2 * r;
		guint get = give + 1;
		gint x = l->x0 + ((r < 6) ? 0 : col_w);
		gint y = top + (gint)(r % 6) * step;
		g_autofree gchar *key = g_strdup_printf("row:%u", r);
		const gchar *note = NULL;

		if (get >= self->container_size || (self->container[give].item == 0 && self->container[get].item == 0))
			continue;
		if (draw_slot(self, &self->container[give], x, y, l->cell, mouse, scale))
			hover = SLOT_CONTAINER + (gint)give;
		/* the arrow */
		DrawTriangle((Vector2){ (gfloat)(x + step + l->gap), (gfloat)(y + l->cell / 4) },
		             (Vector2){ (gfloat)(x + step + l->gap), (gfloat)(y + 3 * l->cell / 4) },
		             (Vector2){ (gfloat)(x + step + l->cell / 2), (gfloat)(y + l->cell / 2) },
		             (Color){ 90, 90, 90, 255 });
		if (draw_slot(self, &self->container[get], x + step + l->cell / 2 + l->gap, y, l->cell, mouse, scale))
			hover = SLOT_CONTAINER + (gint)get;
		if (self->container_props != NULL && g_variant_lookup(self->container_props, key, "&s", &note))
			draw_text_shadow(note, x + 2 * step + l->cell / 2 + l->gap * 2, y + l->cell / 3, 6 * scale,
			                 g_strcmp0(note, "sold out") == 0 || g_strcmp0(note, "glutted") == 0
			                 ? (Color){ 200, 90, 70, 255 } : RAYWHITE);
	}
	return hover;
}

/**
 * craft_client_use_word: (skip)
 * @self: the client
 * @def: an item
 *
 * Returns: (nullable): what using it out of the inventory does to it
 *   ("eat", "drink", "use", "wear"); %NULL: nothing (0.119)
 */
const gchar *
craft_client_use_word(
	CraftClient        *self,
	const CraftItemDef *def
){
	const CraftArmourSpec *a = (self->combat != NULL) ? craft_combat_table_armour(self->combat, def->id) : NULL;

	if (def->heal > 0.0)
		return "use";
	if (g_str_has_suffix(def->name, "water_bottle") || strcmp(def->name, "soda") == 0 || strcmp(def->name, "milk_bucket") == 0)
		return "drink";
	if (def->kind == CRAFT_ITEM_KIND_FOOD)
		return "eat";
	return (a != NULL && a->slot != CRAFT_ARMOUR_OFFHAND) ? "wear" : NULL;
}

/**
 * craft_client_use_hovered: (skip)
 * @self: the client
 * @slot: the inventory slot the pointer is on
 *
 * The U key or the pad's right stick pressed in: eats, drinks, uses or puts on
 * what lies there, without a way through the hand (0.119).
 */
void
craft_client_use_hovered(
	CraftClient *self,
	guint        slot
){
	const CraftItemDef *def = (slot < CRAFT_CLIENT_INV_SLOTS && !craft_item_stack_is_empty(&self->inv[slot]))
	                          ? craft_item_registry_get(self->items, self->inv[slot].item) : NULL;

	if (def == NULL || craft_client_use_word(self, def) == NULL || craft_ui_has_text() || self->palette_typing)
		return;
	if (!craft_ui_key_pressed(KEY_U) && !craft_ui_nav_pressed(CRAFT_PAD_NAV_USE))
		return;
	craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_INV_USE, "(u)", slot));
	craft_client_audio_play(self, CRAFT_SOUND_CLICK, NULL);
}

/*
 * draw_container:
 *
 * The open chest (3 x 9) or furnace (input over fuel, a flame for the
 * fire left, an arrow for the progress, the output) above the inventory.
 *
 * Returns: the hovered container slot (200 + n), or -1
 */
static gint
draw_container(
	CraftClient *self,
	Layout      *l,
	gint         rows,
	Vector2      mouse,
	gint         scale
){
	gint step = l->cell + l->gap;
	gint top = l->y0 - rows * step - l->gap * 2;
	gint hover = -1;
	guint i;

	if (g_strcmp0(self->container_kind, "trade_stall") == 0)
		return draw_trader(self, l, top, mouse, scale);
	if (is_robot_window(self))
		return draw_robot(self, l, top, mouse, scale);
	/* a rack (0.83): its picture beside the window, its meters in it */
	if (g_strcmp0(self->container_kind, "rack") == 0)
	{
		craft_client_racks_window_panel(self, l->x0, top, 9 * step - l->gap, scale);
		hover = craft_client_racks_window_picture(self, l->x0 - craft_client_racks_window_width(self, scale), scale);
		return (hover >= 0) ? SLOT_CONTAINER + hover : -1;
	}
	if (g_strcmp0(self->container_kind, "chest") != 0 && g_strcmp0(self->container_kind, "furnace") != 0)
		return draw_machine(self, l, top, mouse, scale);
	if (g_strcmp0(self->container_kind, "chest") == 0)
	{
		guint used = 0;
		guint pages;
		guint first;

		/* (0.96) a body holds more than 27 stacks: as many pages as it takes,
		 * turned by the wheel, the shoulder buttons or a click on the number */
		for (i = 0; i < self->container_size; i++)
			if (!craft_item_stack_is_empty(&self->container[i]))
				used = i + 1;
		pages = MAX(1u, (used + 26u) / 27u);
		first = turn_pages(self, l, top + 3 * step, pages, mouse, scale);
		for (i = first; i < MIN(self->container_size, first + 27u); i++)
			if (draw_slot(self, &self->container[i], l->x0 + (gint)((i - first) % 9) * step, top + (gint)((i - first) / 9) * step, l->cell,
			              mouse, scale))
				hover = SLOT_CONTAINER + (gint)i;
		/* (0.97) everything in it at once, as far as there is room */
		if (used > 0)
		{
			/* (0.119: from anywhere in the window with one press) */
			const gchar *key = craft_ui_pad_mode() ? craft_pad_role_label(self->pad, "stick-left-click") : "G";
			gint kw = MeasureText(key, 7 * scale) + 5 * scale;
			gint w = MeasureText("Take all", 8 * scale) + 12 * scale + kw;
			Rectangle r = { (gfloat)(l->x0 + 9 * step - l->gap - w), (gfloat)(top - 15 * scale), (gfloat)w, (gfloat)(12 * scale) };
			gboolean over = CheckCollisionPointRec(mouse, r);

			craft_ui_target(r);
			craft_look_slot((gint)r.x, (gint)r.y, (gint)r.width, (gint)r.height, scale);
			if (over)
				DrawRectangleRec(r, (Color){ 255, 255, 255, 40 });
			DrawText("Take all", (gint)r.x + 6 * scale, (gint)r.y + 2 * scale, 8 * scale, RAYWHITE);
			DrawText(key, (gint)(r.x + r.width) - kw, (gint)r.y + 3 * scale, 7 * scale, (Color){ 255, 220, 120, 255 });
			if ((over && craft_ui_pressed(MOUSE_BUTTON_LEFT)) || craft_ui_nav_pressed(CRAFT_PAD_NAV_TAKE_ALL) ||
			    (craft_ui_key_pressed(KEY_G) && !craft_ui_has_text() && !self->palette_typing))
			{
				for (i = 0; i < self->container_size; i++)
					if (!craft_item_stack_is_empty(&self->container[i]))
						craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", SLOT_CONTAINER + i, (guint)CRAFT_CLICK_SHIFT));
				craft_client_audio_play(self, CRAFT_SOUND_CLICK, NULL);
			}
		}
		return hover;
	}

	/* furnace */
	{
		gint x_in = l->x0 + 2 * step;
		gint x_out = l->x0 + 6 * step;
		gint arrow_x = l->x0 + 3 * step + l->gap * 2;
		gint arrow_w = 2 * step;
		gint flame_h = (gint)(l->cell * CLAMP(self->container_burn, 0.0, 1.0));

		if (self->container_size >= 3)
		{
			if (draw_slot(self, &self->container[0], x_in, top, l->cell, mouse, scale))
				hover = SLOT_CONTAINER + 0;
			if (draw_slot(self, &self->container[1], x_in, top + step, l->cell, mouse, scale))
				hover = SLOT_CONTAINER + 1;
			if (draw_slot(self, &self->container[2], x_out, top + step / 2, l->cell, mouse, scale))
				hover = SLOT_CONTAINER + 2;
		}
		/* the flame between input and fuel, the arrow towards the output */
		DrawRectangle(x_in - step + l->gap, top + l->cell / 2, l->cell / 2, l->cell, (Color){ 60, 60, 60, 200 });
		if (flame_h > 0)
			DrawRectangle(x_in - step + l->gap, top + l->cell / 2 + (l->cell - flame_h), l->cell / 2, flame_h,
			              (Color){ 240, 140, 30, 255 });
		DrawRectangle(arrow_x, top + step / 2 + l->cell / 3, arrow_w, l->cell / 3, (Color){ 90, 90, 90, 255 });
		DrawRectangle(arrow_x, top + step / 2 + l->cell / 3, (gint)(arrow_w * CLAMP(self->container_cook, 0.0, 1.0)),
		              l->cell / 3, (Color){ 250, 250, 250, 255 });
	}
	return hover;
}

/*
 * draw_inventory:
 *
 * The 9 x 4 inventory, the crafting grid (2 x 2, or 3 x 3 at a table)
 * with its output, and in creative a palette of every item.  Clicks go to
 * the server as slot clicks; the server's answer redraws.
 */
/*
 * draw_terminal:
 *
 * A computer's screen: 51 x 19 characters on a fixed grid, the cursor as
 * a block, a frame around, and how to leave.
 */
/*
 * draw_terminal_box:
 *
 * A computer's screen, @size pixels a character high, its top left at
 * x0, y0 (the frame around it outside that), with @footer under it.
 */
static void
draw_terminal_box(
	CraftClient *self,
	gint         x0,
	gint         y0,
	gint         size,
	const gchar *footer
){
	gint scale = gui_scale(self);
	gint cw = (gint)(size * 0.62f) + 1;
	gint ch = size + scale;
	gint w = CRAFT_TERM_WIDTH * cw;
	gint h = CRAFT_TERM_HEIGHT * ch;
	g_autoptr(GVariant) lines = NULL;
	gint cx = 0;
	gint cy = 0;
	gboolean on = FALSE;
	gsize row;

	DrawRectangle(x0 - 8 * scale, y0 - 8 * scale, w + 16 * scale, h + 24 * scale, (Color){ 196, 199, 201, 255 });
	DrawRectangle(x0 - 2 * scale, y0 - 2 * scale, w + 4 * scale, h + 4 * scale, (Color){ 16, 18, 20, 255 });
	if (self->container_props != NULL)
	{
		lines = g_variant_lookup_value(self->container_props, "term", G_VARIANT_TYPE("as"));
		g_variant_lookup(self->container_props, "cursor", "(ii)", &cx, &cy);
		g_variant_lookup(self->container_props, "on", "b", &on);
	}
	for (row = 0; lines != NULL && row < g_variant_n_children(lines); row++)
	{
		const gchar *text;
		const gchar *p;
		gint col = 0;

		g_variant_get_child(lines, row, "&s", &text);
		for (p = text; *p != '\0' && col < CRAFT_TERM_WIDTH; p = g_utf8_next_char(p), col++)
		{
			gchar one[8];
			gint len = g_unichar_to_utf8(g_utf8_get_char(p), one);

			one[len] = '\0';
			if (one[0] != ' ')
				DrawText(one, x0 + col * cw, y0 + (gint)row * ch, size, (Color){ 220, 230, 220, 255 });
		}
	}
	/* the cursor blinks */
	if (on && cx >= 0 && cx < CRAFT_TERM_WIDTH && cy >= 0 && cy < CRAFT_TERM_HEIGHT && ((gint)(GetTime() * 2.0)) % 2 == 0)
		DrawRectangle(x0 + cx * cw, y0 + cy * ch + size - 2 * scale, cw, 2 * scale, (Color){ 220, 230, 220, 255 });
	/* (dark on the bright frame: a shadow would smear it) */
	DrawText(footer != NULL ? footer
	                 : on ? "Esc leaves  Ctrl+T stops a program  Ctrl+R reboots" : "Off: press a key to start  Esc leaves",
	                 x0, y0 + h + 4 * scale, 8 * scale, (Color){ 40, 40, 44, 255 });
}

static void
draw_terminal(
	CraftClient *self
){
	gint scale = gui_scale(self);
	gint size = 9 * scale;
	gint cw = (gint)(size * 0.62f) + 1;
	gint ch = size + scale;
	gint y = (self->height - CRAFT_TERM_HEIGHT * ch) / 2;

	DrawRectangle(0, 0, self->width, self->height, (Color){ 0, 0, 0, 140 });
	/* above the on-screen keyboard when that is open (0.70) */
	if (craft_ui_keyboard_height() > 0)
		y = MAX(10 * scale, MIN(y, self->height - craft_ui_keyboard_height() - CRAFT_TERM_HEIGHT * ch - 28 * scale));
	draw_terminal_box(self, (self->width - CRAFT_TERM_WIDTH * cw) / 2, y, size, NULL);
}

/* the open window is a robot's panel (0.40: a computer window, layout robot) */
static gboolean
is_robot_window(
	CraftClient *self
){
	const gchar *layout = NULL;

	return g_strcmp0(self->container_kind, "computer") == 0 && self->container_props != NULL &&
	       g_variant_lookup(self->container_props, "layout", "&s", &layout) && g_strcmp0(layout, "robot") == 0;
}

/* a robot panel's rows: cargo (rows of 8), its tool/upgrade/disk row, the buttons */
static gint
robot_rows(
	CraftClient *self
){
	g_autoptr(GPtrArray) buttons = machine_buttons(self);
	guint cargo = 16;

	g_variant_lookup(self->container_props, "slots-cargo", "u", &cargo);
	return (gint)((cargo + 7) / 8) + 2 + (gint)((buttons->len + buttons_per_row(self, buttons) - 1) / buttons_per_row(self, buttons));
}

/*
 * draw_robot:
 *
 * A robot's panel (0.40) above the player's inventory: its cargo, then
 * its tool, upgrades and disk (labelled), then its mode buttons (the
 * selected one lit) and start, stop and reboot.  Its screen, the debug
 * terminal, is drawn beside the panel by craft_client_draw_inventory().
 *
 * Returns: the hovered container slot (200 + n), or -1
 */
static gint
draw_robot(
	CraftClient *self,
	Layout      *l,
	gint         top,
	Vector2      mouse,
	gint         scale
){
	gint step = l->cell + l->gap;
	guint cargo = 16;
	guint i;
	gint y;
	gint hover = -1;

	g_variant_lookup(self->container_props, "slots-cargo", "u", &cargo);
	cargo = MIN(cargo, self->container_size);
	for (i = 0; i < cargo; i++)
		if (draw_slot(self, &self->container[i], l->x0 + (gint)(i % 8) * step, top + (gint)(i / 8) * step, l->cell, mouse,
		              scale))
			hover = SLOT_CONTAINER + (gint)i;
	y = top + (gint)((cargo + 7) / 8) * step + l->gap * 2;
	/* the tool, upgrade and disk slots, two columns apart, each with its name beside it */
	for (i = cargo; i < self->container_size && i - cargo < 4; i++)
	{
		gint x = l->x0 + (gint)(i - cargo) * 2 * step;

		if (draw_slot(self, &self->container[i], x, y, l->cell, mouse, scale))
			hover = SLOT_CONTAINER + (gint)i;
		/* named inside while empty: the first is its tool, the last its disk, the rest upgrades */
		if (craft_item_stack_is_empty(&self->container[i]))
			DrawText(i == cargo ? "tool" : i + 1 == self->container_size ? "disk" : "upgr", x + scale, y + l->cell / 3,
			         5 * scale, (Color){ 40, 40, 44, 255 });
	}
	draw_machine_buttons(self, l, y + step + l->gap * 2, mouse, scale);
	return hover;
}

/* how many rows of slots a container's window has over the inventory */
static gint
container_rows(
	CraftClient *self
){
	if (g_strcmp0(self->container_kind, "chest") == 0)
		return 3;
	if (is_robot_window(self))
		return robot_rows(self);
	if (g_strcmp0(self->container_kind, "furnace") == 0)
		return 2;
	if (g_strcmp0(self->container_kind, "trade_stall") == 0)
		return 7;
	return (g_strcmp0(self->container_kind, "rack") == 0) ? 8 : machine_rows(self);
}

/* whether the creative palette shows an item: not the stages of a flowing
 * fluid or an open door, which are blocks but nothing one sets down, and
 * with something searched for only what fits it (0.97) */
static gboolean
palette_has(
	CraftClient *self,
	guint16      id
){
	const CraftItemDef *def = craft_item_registry_get(self->items, id);

	if (def == NULL || strstr(def->name, "_flow_") != NULL || g_str_has_suffix(def->name, "_open") ||
	    g_str_has_prefix(def->name, "wreck_") || (g_str_has_prefix(def->name, "gplstone_") && strstr(def->name, "_look") != NULL) ||
	    (def->block != LRG_VOXEL_AIR && craft_blocks_item_block(self->registry, def->block) != def->block))
		return FALSE;
	return self->palette_query[0] == '\0' ||
	       craft_recipe_search_score(self->palette_query, def->name, craft_client_item_label(self, id)) > 0;
}

static gint
palette_order(
	gconstpointer a,
	gconstpointer b,
	gpointer      data
){
	CraftClient *self = data;
	guint16 x = *(const guint16 *)a;
	guint16 y = *(const guint16 *)b;
	gint sx = craft_recipe_search_score(self->palette_query, craft_item_registry_get(self->items, x)->name, craft_client_item_label(self, x));
	gint sy = craft_recipe_search_score(self->palette_query, craft_item_registry_get(self->items, y)->name, craft_client_item_label(self, y));

	return (sx != sy) ? sy - sx : (gint)x - (gint)y;
}

void
craft_client_draw_inventory(
	CraftClient *self
){
	/* the rows over the inventory, and what is under it (creative: every item) */
	gint tops = (self->container_kind != NULL) ? container_rows(self) : (gint)self->grid_size;
	gint under = (self->mode == CRAFT_GAME_MODE_CREATIVE) ? 254 : self->grid_on ? 6 : 122;
	gint scale = self->grid_on ? craft_client_grid_scale(self, NULL) : craft_client_window_scale(self, 340, (tops + 1) * 22 + 16 + under);
	Layout l;
	Vector2 mouse = craft_ui_mouse();
	gint hover = -1;
	gint step;
	guint gs = self->grid_size;
	guint slot;
	gboolean creative = (self->mode == CRAFT_GAME_MODE_CREATIVE);

	if (g_strcmp0(self->container_kind, "computer") == 0 && !is_robot_window(self))
	{
		draw_terminal(self);
		return;
	}
	l.cell = WINDOW_CELL * scale;
	l.gap = WINDOW_GAP * scale;
	step = l.cell + l.gap;
	l.x0 = (self->width - 9 * step) / 2;
	/* (0.55) the grid inventory's panel on the left; the window beside it */
	if (self->grid_on && self->gear_table != NULL)
	{
		gint right = 0;

		DrawRectangle(0, 0, self->width, self->height, (Color){ 0, 0, 0, 120 });
		craft_client_grid_draw(self, &right);
		l.x0 = MAX(l.x0, right + 68 * scale);
	}
	if (g_strcmp0(self->container_kind, "rack") == 0)
		l.x0 = MIN(l.x0 + craft_client_racks_window_width(self, scale) / 2 + 20 * scale, self->width - 9 * step - 10 * scale);
	/* (0.97) in the middle of the screen, whatever it holds */
	l.y0 = MAX(0, (self->height - ((tops + 1) * 22 + 6 + under) * scale) / 2) + ((tops + 1) * 22 + 6) * scale;
	/* a robot's panel (0.40): its screen on the left, the panel on the right */
	if (is_robot_window(self))
	{
		/* the screen as large as fits beside the panel (at most a computer's size) */
		gint room = self->width - (9 * step + 12 * scale) - 48 * scale;
		gint size = CLAMP((gint)((gdouble)room / CRAFT_TERM_WIDTH / 0.62) - 1, 6 * scale, 9 * scale);
		gint tw = CRAFT_TERM_WIDTH * ((gint)(size * 0.62f) + 1);
		gint th = CRAFT_TERM_HEIGHT * (size + scale);
		gint total = tw + 16 * scale + 9 * step + 12 * scale;
		gint left = MAX(8 * scale, (self->width - total) / 2);
		gint ty = MAX(8 * scale, (self->height - th) / 2 - 30 * scale);
		gint line = 0;
		GVariantIter iter;
		const gchar *key;

		DrawRectangle(0, 0, self->width, self->height, (Color){ 0, 0, 0, 120 });
		draw_terminal_box(self, left + 8 * scale, ty, size, terminal_on(self) ? "Esc leaves   type to use its shell" : "Off: press a mode, Start or a key   Esc leaves");
		/* its status lines (battery, position, pairing code) under its screen, one a line */
		g_variant_iter_init(&iter, self->container_props);
		while (g_variant_iter_next(&iter, "{&sv}", &key, NULL))
			if (g_str_has_prefix(key, "text:"))
				draw_text_shadow(key + 5, left + 8 * scale, ty + th + 20 * scale + (line++) * 10 * scale, 8 * scale, RAYWHITE);
		l.x0 = left + tw + 24 * scale;
	}

	/* (the grid's panel has darkened what is behind it already) */
	if (!self->grid_on)
		DrawRectangle(0, 0, self->width, self->height, (Color){ 0, 0, 0, 120 });
	if (self->container_kind != NULL)
	{
		/* a chest or furnace window takes the crafting grid's place */
		gint rows = tops;
		const gchar *named = NULL;   /* a machine names itself (its window's "title", 0.35), else the kind */

		craft_look_panel(l.x0 - 6 * scale, l.y0 - (rows + 1) * step - 6 * scale, 9 * step + 12 * scale,
		                 (rows + (self->grid_on ? 1 : 6)) * step + 12 * scale, scale);
		if (self->container_props != NULL)
			g_variant_lookup(self->container_props, "title", "&s", &named);
		draw_text_shadow(named != NULL ? named : container_title(self->container_kind), l.x0,
		                 l.y0 - (rows + 1) * step, 10 * scale, (Color){ 255, 240, 190, 255 });
		hover = draw_container(self, &l, rows, mouse, scale);
	}
	else
	{
		craft_look_panel(l.x0 - 6 * scale, l.y0 - (gint)(gs + 1) * step - 6 * scale, 9 * step + 12 * scale,
		                 (gint)(gs + (self->grid_on ? 1 : 6)) * step + 12 * scale, scale);
		draw_text_shadow(gs == 3 ? "Crafting" : "Inventory", l.x0, l.y0 - (gint)(gs + 1) * step, 10 * scale,
		                 (Color){ 255, 240, 190, 255 });
	}

	for (slot = 0; slot <= SLOT_OUTPUT_ID; slot++)
	{
		gint x;
		gint y;
		const CraftItemStack *st;

		/* (0.55) a grid player's slots are in the panel */
		if (self->grid_on && slot < 36)
			continue;

		if (slot >= 36 && self->container_kind != NULL)
			break;
		if (slot >= 36 + gs * gs && slot < SLOT_OUTPUT_ID)
			continue;
		slot_rect(&l, slot, gs, &x, &y);
		if (slot < 9)
		{
			self->hotbar_at[slot][0] = x + l.cell / 2;
			self->hotbar_at[slot][1] = y + l.cell / 2;
		}
		st = (slot < 36) ? &self->inv[slot] : (slot < SLOT_OUTPUT_ID) ? &self->grid[slot - 36] : &self->output;
		if (draw_slot(self, st, x, y, l.cell, mouse, scale))
			hover = (gint)slot;
	}
	/* what the player wears (0.41): its own small panel left of the
	 * inventory, head to feet then the off hand (anything), top to bottom
	 * beside the main rows and the hotbar; slots 46..50.  An empty slot
	 * shows what goes there, faintly, and says so under the mouse. */
	if (robot_layout(self) == FALSE)
	{
		/* (0.94) ears, mask and back beside them, in a column of their own */
		static const gchar *const hints[CRAFT_ARMOUR_N_SLOTS] = { "iron_helmet", "iron_chestplate", "iron_leggings", "iron_boots", "torch",
		                                                          "ear_muffs", "gas_mask", "scuba_tank" };
		static const gchar *const says[CRAFT_ARMOUR_N_SLOTS] = { "Head", "Chest", "Legs", "Feet", "Off hand: anything", "Ears", "Mask", "Back" };
		gint pw = 2 * step - l.gap + 12 * scale;
		gint px = l.x0 - 6 * scale - pw - 4 * scale;
		/* (beside the window itself where the main rows are in the grid's panel) */
		gint top = self->grid_on ? l.y0 - (tops + 1) * step + 10 * scale : l.y0;
		gint py = top - 6 * scale;
		guint a;

		craft_look_panel(px, py - 10 * scale, pw, 5 * step + 3 * l.gap + 12 * scale + 10 * scale, scale);
		draw_text_shadow("Wear", px + 6 * scale, py - 6 * scale, 8 * scale, (Color){ 255, 240, 190, 255 });
		for (a = 0; a < CRAFT_ARMOUR_N_SLOTS; a++)
		{
			gint x = px + 6 * scale + (a <= CRAFT_ARMOUR_OFFHAND ? step : 0);
			gint y = top + (gint)(a <= CRAFT_ARMOUR_OFFHAND ? a : a - CRAFT_ARMOUR_EARS) * step + (a == CRAFT_ARMOUR_OFFHAND ? l.gap * 3 : 0);

			if (draw_slot(self, &self->armour[a], x, y, l.cell, mouse, scale))
			{
				hover = SLOT_ARMOUR + (gint)a;
				if (craft_item_stack_is_empty(&self->armour[a]) && craft_item_stack_is_empty(&self->cursor))
					craft_client_tooltip(self, &self->armour[a], says[a]);
			}
			if (craft_item_stack_is_empty(&self->armour[a]))
				craft_look_ghost(self, hints[a], x, y, l.cell);
		}
	}
	/* the arrow to the output */
	if (self->container_kind == NULL)
	{
		gint ax;
		gint ay;

		slot_rect(&l, SLOT_OUTPUT_ID, gs, &ax, &ay);
		DrawRectangle(ax - step + l.gap, ay + l.cell / 2 - scale, 8 * scale, 3 * scale, (Color){ 165, 172, 186, 255 });
		DrawTriangle((Vector2){ (gfloat)(ax - step + l.gap + 8 * scale), (gfloat)(ay + l.cell / 2 - 5 * scale) },
		             (Vector2){ (gfloat)(ax - step + l.gap + 8 * scale), (gfloat)(ay + l.cell / 2 + 6 * scale) },
		             (Vector2){ (gfloat)(ax - step + l.gap + 14 * scale), (gfloat)(ay + l.cell / 2) + scale * 0.5f },
		             (Color){ 165, 172, 186, 255 });
	}

	/* creative: every item, a page at a time */
	if (creative)
	{
		g_autoptr(GArray) shown = g_array_new(FALSE, FALSE, sizeof(guint16));
		guint n;
		guint per = PALETTE_COLS * PALETTE_ROWS;
		guint pages;
		gint py0 = l.y0 + 6 * step;
		guint i;

		/* (the top of a fridge or half a bed is no item of its own) */
		for (i = 1; i < craft_item_registry_get_count(self->items); i++)
		{
			guint16 id = (guint16)i;

			if ((self->parts == NULL || craft_parts_whole(self->parts, id) == id) && palette_has(self, id))
				g_array_append_val(shown, id);
		}
		/* what was searched for, the best first */
		if (self->palette_query[0] != '\0')
			g_array_sort_with_data(shown, palette_order, self);
		n = shown->len;
		pages = (n + per - 1) / per;
		if (craft_ui_key_pressed(KEY_PAGE_DOWN) || craft_ui_wheel() < 0.0f || craft_ui_tab() > 0)
			self->palette_page = (self->palette_page + 1) % MAX(pages, 1u);
		if (craft_ui_key_pressed(KEY_PAGE_UP) || craft_ui_wheel() > 0.0f || craft_ui_tab() < 0)
			self->palette_page = (self->palette_page + MAX(pages, 1u) - 1) % MAX(pages, 1u);
		craft_look_panel(l.x0 - 6 * scale, py0 - 4 * scale, 9 * step + 12 * scale, PALETTE_ROWS * step + 16 * scale, scale);
		for (i = 0; i < per; i++)
		{
			guint at = self->palette_page * per + i;
			guint16 item;
			CraftItemStack st = { 0, 0, 0, 0 };
			gint x = l.x0 + (gint)(i % PALETTE_COLS) * step;
			gint y = py0 + (gint)(i / PALETTE_COLS) * step;

			if (at >= n)
				break;
			item = g_array_index(shown, guint16, at);
			st.item = item;
			st.count = 1;
			st.damage = 0;
			if (draw_slot(self, &st, x, y, l.cell, mouse, scale))
			{
				craft_client_tooltip(self, &st, NULL);
				/* a full stack onto the cursor */
				if (craft_ui_pressed(MOUSE_BUTTON_LEFT))
					craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CREATIVE_SET, "(uqq)", 100, item,
					                                                craft_item_registry_get(self->items, item)->max_stack));
			}
		}
		draw_text_shadow(TextFormat("page %u / %u", self->palette_page + 1, MAX(pages, 1u)), l.x0,
		                 py0 + PALETTE_ROWS * step + 2 * scale, 8 * scale, RAYWHITE);
		/* the search field, at the right of that line */
		{
			gint fw = 5 * step - l.gap;
			gint fx = l.x0 + 9 * step - l.gap - fw;
			gint fy = py0 + PALETTE_ROWS * step;
			gboolean on = mouse.x >= fx && mouse.x < fx + fw && mouse.y >= fy && mouse.y < fy + 11 * scale;

			if (craft_ui_pressed(MOUSE_BUTTON_LEFT))
			{
				self->palette_typing = on;
				while (on && craft_ui_char() > 0)
					;
			}
			DrawRectangle(fx, fy, fw, 11 * scale, (Color){ 20, 22, 28, 255 });
			DrawRectangleLines(fx, fy, fw, 11 * scale, (self->palette_typing || on) ? RAYWHITE : (Color){ 90, 96, 110, 255 });
			if (self->palette_query[0] != '\0' || self->palette_typing)
				DrawText(TextFormat("%s%s", self->palette_query, self->palette_typing && (gint)(GetTime() * 2.0) % 2 == 0 ? "_" : ""),
				         fx + 3 * scale, fy + 2 * scale, 8 * scale, RAYWHITE);
			else
				DrawText("Search", fx + 3 * scale, fy + 2 * scale, 8 * scale, (Color){ 130, 136, 150, 255 });
		}
	}

	/* clicks on slots */
	if (hover >= 0)
	{
		const CraftItemStack *st = (hover >= SLOT_CONTAINER) ? &self->container[hover - SLOT_CONTAINER]
		                           : (hover >= SLOT_ARMOUR && hover < SLOT_ARMOUR + CRAFT_ARMOUR_N_SLOTS) ? &self->armour[hover - SLOT_ARMOUR]
		                           : (hover < 36) ? &self->inv[hover]
		                           : (hover < SLOT_OUTPUT_ID) ? &self->grid[hover - 36] : &self->output;
		guint button = craft_ui_shift() ? CRAFT_CLICK_SHIFT : CRAFT_CLICK_LEFT;

		if (craft_ui_pressed(MOUSE_BUTTON_LEFT))
		{
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)hover, button));
			craft_client_audio_play(self, CRAFT_SOUND_CLICK, NULL);
		}
		else if (craft_ui_pressed(MOUSE_BUTTON_RIGHT))
		{
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)hover, CRAFT_CLICK_RIGHT));
			craft_client_audio_play(self, CRAFT_SOUND_CLICK, NULL);
		}
		/* (0.112) the drop key throws it out from here too: one, with Ctrl the stack */
		else if (hover < 36 && !self->grid_on && !self->palette_typing && !craft_item_stack_is_empty(st) && craft_client_key_pressed(self, CRAFT_KEY_DROP))
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)hover,
			                                                IsKeyDown(KEY_LEFT_CONTROL) ? (guint)CRAFT_CLICK_THROW_ALL : (guint)CRAFT_CLICK_THROW));
		if (!craft_item_stack_is_empty(st) && craft_item_stack_is_empty(&self->cursor))
		{
			const CraftItemDef *def = craft_item_registry_get(self->items, st->item);
			const gchar *use = (hover < 36 && !self->grid_on && def != NULL) ? craft_client_use_word(self, def) : NULL;

			craft_client_tooltip(self, st, (use != NULL)
			                     ? TextFormat("%s: %s", craft_ui_pad_mode() ? craft_pad_role_label(self->pad, "stick-right-click") : "U", use) : NULL);
			if (use != NULL)
				craft_client_use_hovered(self, (guint)hover);
		}
	}
	/* in creative, dropping the cursor outside the panel deletes it (not over the grid panel, 0.55) */
	else if (creative && craft_ui_pressed(MOUSE_BUTTON_LEFT) && !craft_item_stack_is_empty(&self->cursor) &&
	         !(self->grid_on && mouse.x < l.x0 - 30 * scale))
	{
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CREATIVE_SET, "(uqq)", 100, 0, 0));
	}
	/* elsewhere a click beside the window throws it to the ground (0.112): all of
	 * it, with the right button one.  Well clear of what the player wears; and not
	 * from the windows that have a picture or a screen beside them */
	else if (!creative && !self->grid_on && !craft_item_stack_is_empty(&self->cursor) &&
	         g_strcmp0(self->container_kind, "rack") != 0 && !is_robot_window(self) &&
	         (mouse.x < l.x0 - 2 * step - 30 * scale || mouse.x > l.x0 + 9 * step + 12 * scale || mouse.y < l.y0 - (tops + 1) * step - 12 * scale ||
	          mouse.y > l.y0 + 5 * step + 12 * scale) &&
	         (craft_ui_pressed(MOUSE_BUTTON_LEFT) || craft_ui_pressed(MOUSE_BUTTON_RIGHT)))
	{
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 100u,
		                                                craft_ui_pressed(MOUSE_BUTTON_LEFT) ? (guint)CRAFT_CLICK_THROW_ALL : (guint)CRAFT_CLICK_THROW));
	}
	/* the stack on the cursor follows the mouse (the grid panel draws its own, by its size) */
	if (!self->grid_on)
		draw_icon(self, &self->cursor, (gint)mouse.x - l.cell / 2, (gint)mouse.y - l.cell / 2, l.cell, scale);
	craft_client_tooltip_draw(self, scale);
}

/* ── entities ────────────────────────────────────────────────────────── */

/*
 * draw_entities:
 *
 * A bobbing item cube, a flashing TNT block, and the mobs with their
 * models (craft_client_draw_mob), or as boxes facing where they walk when
 * a model is missing.
 * Positions are interpolated over a server tick.
 */
void
craft_client_draw_entities(
	CraftClient *self
){
	GHashTableIter iter;
	gpointer v;
	gint64 now = g_get_monotonic_time();

	g_hash_table_iter_init(&iter, self->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftClientEntity *e = v;
		gdouble f = MIN(1.0, (now - e->moved_at) / 50000.0);
		/* render space: relative to the frame's origin (see draw_world) */
		gdouble w[3];
		Vector3 p;
		gfloat age = (gfloat)((now - e->born) / 1e6);
		gfloat yaw = (gfloat)(e->yaw * G_PI / 180.0);
		Vector3 fwd = { -sinf(yaw), 0.0f, -cosf(yaw) };
		gdouble wakes = 0.0;
		/* boxes draw unlit: shade them by the voxel light and the hour */
		gfloat lf = craft_client_light_at(self, e->pos[0], e->pos[1] + 0.5, e->pos[2], TRUE);

		craft_client_entity_place(self, e, f, w);
		p = (Vector3){ (gfloat)(w[0] - self->origin[0]), (gfloat)(w[1] - self->origin[1]), (gfloat)(w[2] - self->origin[2]) };
		if (g_strcmp0(e->kind, "projectile") == 0)
		{
			gdouble at[3] = { p.x + self->origin[0], p.y + self->origin[1], p.z + self->origin[2] };

			craft_client_draw_projectile(self, e, at);
		}
		else if (g_strcmp0(e->kind, "item") == 0)
		{
			const CraftItemDef *def = craft_item_registry_get(self->items, e->item);
			gdouble at[3] = { p.x + self->origin[0], p.y + 0.27 + 0.08 * sinf(age * 3.0f) + self->origin[1], p.z + self->origin[2] };

			/* (0.97) as it looks in a hand, turning; a cube of its colour only for one unknown */
			if (def != NULL)
				craft_client_hands_draw_item(self, def, at, fmodf(age * 60.0f, 360.0f), 0.42f);
			else
				craft_client_draw_cube(self, (Vector3){ p.x, (gfloat)(at[1] - self->origin[1]), p.z }, 0.25f, 0.25f, 0.25f, item_color(self, e->item), lf);
		}
		else if (g_strcmp0(e->kind, "tnt") == 0)
		{
			Vector3 c = { p.x, p.y + 0.5f, p.z };
			gboolean flash = ((gint)(age * 4.0f)) % 2 == 1;

			craft_client_draw_cube(self, c, 0.98f, 0.98f, 0.98f, flash ? (Color){ 250, 250, 250, 255 } : (Color){ 200, 64, 46, 255 }, lf);
		}
		else if (craft_client_draw_vehicle(self, e, p))
		{
			/* a vehicle: its model, or a box its size; a lander's engine (0.89) */
			if (craft_client_vehicle_spec(self, e) != NULL && craft_client_vehicle_spec(self, e)->mode == CRAFT_VEHICLE_LANDER)
				craft_client_draw_lander_flame(self, e, p, age);
		}
		else if (g_strcmp0(e->kind, "rocket") == 0)
		{
			/* (0.44) its model and its flame and smoke */
			craft_client_draw_mob(self, e, p);
			craft_client_draw_rocket_exhaust(self, p, age);
		}
		/* (0.89) the Colossus rises out of the ground it was called from */
		else if (e->extra != NULL && g_variant_lookup(e->extra, "wakes", "d", &wakes) && (wakes -= age) > 0.0)
		{
			/* a moment of nothing, then up, and still before it moves */
			gdouble up = CLAMP((4.0 - wakes) / 3.0, 0.0, 1.0);

			p.y -= (gfloat)(5.4 * (1.0 - up * up * (3.0 - 2.0 * up)));
			craft_client_draw_mob(self, e, p);
		}
		else if (craft_client_draw_mob(self, e, p))
		{
			/* drawn with its model; a leash (0.42) runs from its neck to the
			 * player holding it or the post it is tied to */
			guint who = 0;
			gint post[3];
			gboolean anchored = FALSE;
			Vector3 to = { 0.0f, 0.0f, 0.0f };

			if (e->extra != NULL && g_variant_lookup(e->extra, "leash-player", "u", &who))
			{
				CraftClientEntity *pe = g_hash_table_lookup(self->entities, GUINT_TO_POINTER(who));
				const gdouble *at = (who == self->player_id) ? self->pos : (pe != NULL) ? pe->pos : NULL;

				if (at != NULL)
				{
					to = (Vector3){ (gfloat)(at[0] - self->origin[0]), (gfloat)(at[1] + 1.0 - self->origin[1]),
					                (gfloat)(at[2] - self->origin[2]) };
					anchored = TRUE;
				}
			}
			else if (e->extra != NULL && g_variant_lookup(e->extra, "leash-post", "(iii)", &post[0], &post[1], &post[2]))
			{
				to = (Vector3){ (gfloat)(post[0] + 0.5 - self->origin[0]), (gfloat)(post[1] + 0.8 - self->origin[1]),
				                (gfloat)(post[2] + 0.5 - self->origin[2]) };
				anchored = TRUE;
			}
			/* (0.97) what a person fights with: the server always said */
			if (e->extra != NULL && g_strcmp0(e->kind, "human") == 0)
			{
				guint16 held[2] = { CRAFT_ITEM_NONE, CRAFT_ITEM_NONE };
				gdouble at[3] = { p.x + self->origin[0], p.y + self->origin[1], p.z + self->origin[2] };

				if (g_variant_lookup(e->extra, "held", "q", &held[0]))
					craft_client_hands_draw_player(self, at, e->yaw, held);
			}
			if (anchored)
				DrawLine3D((Vector3){ p.x, p.y + 0.7f, p.z }, to, craft_client_shade((Color){ 139, 90, 43, 255 }, lf));
		}
		else if (g_strcmp0(e->kind, "body") == 0 && craft_client_draw_lying(self, e, p))
			;
		else if (g_strcmp0(e->kind, "body") == 0)
		{
			/* (0.55) a body: a player lying where they fell, along the way they faced */
			gdouble byaw = 0.0;
			gfloat dx;
			gfloat dz;

			if (e->extra != NULL)
				g_variant_lookup(e->extra, "yaw", "d", &byaw);
			dx = -sinf((gfloat)(byaw * G_PI / 180.0));
			dz = -cosf((gfloat)(byaw * G_PI / 180.0));
			craft_client_draw_cube(self, (Vector3){ p.x - dx * 0.35f, p.y + 0.15f, p.z - dz * 0.35f }, fabsf(dx) > 0.7f ? 0.8f : 0.5f, 0.28f,
			         fabsf(dx) > 0.7f ? 0.5f : 0.8f, (Color){ 50, 60, 110, 255 }, lf);
			craft_client_draw_cube(self, (Vector3){ p.x + dx * 0.4f, p.y + 0.18f, p.z + dz * 0.4f }, fabsf(dx) > 0.7f ? 0.7f : 0.6f, 0.32f,
			         fabsf(dx) > 0.7f ? 0.6f : 0.7f, (Color){ 60, 110, 190, 255 }, lf);
			craft_client_draw_cube(self, (Vector3){ p.x + dx * 0.95f, p.y + 0.22f, p.z + dz * 0.95f }, 0.42f, 0.42f, 0.42f,
			         (Color){ 205, 165, 130, 255 }, lf);
		}
		else if (g_strcmp0(e->kind, "zombie") == 0)
		{
			Vector3 legs = { p.x, p.y + 0.4f, p.z };
			Vector3 body = { p.x, p.y + 1.1f, p.z };
			Vector3 head = { p.x + fwd.x * 0.05f, p.y + 1.7f, p.z + fwd.z * 0.05f };
			Vector3 arms = { p.x + fwd.x * 0.35f, p.y + 1.3f, p.z + fwd.z * 0.35f };

			craft_client_draw_cube(self, legs, 0.5f, 0.8f, 0.3f, (Color){ 50, 60, 120, 255 }, lf);
			craft_client_draw_cube(self, body, 0.55f, 0.65f, 0.32f, (Color){ 60, 140, 140, 255 }, lf);
			craft_client_draw_cube(self, head, 0.5f, 0.5f, 0.5f, (Color){ 90, 150, 70, 255 }, lf);
			craft_client_draw_cube(self, arms, 0.6f, 0.2f, 0.25f, (Color){ 90, 150, 70, 255 }, lf);
		}
		else if (g_strcmp0(e->kind, "spider") == 0)
		{
			Vector3 body = { p.x, p.y + 0.45f, p.z };
			Vector3 head = { p.x + fwd.x * 0.6f, p.y + 0.5f, p.z + fwd.z * 0.6f };
			gint leg;

			craft_client_draw_cube(self, body, 0.9f, 0.5f, 0.9f, (Color){ 40, 34, 30, 255 }, lf);
			craft_client_draw_cube(self, head, 0.5f, 0.45f, 0.5f, (Color){ 55, 45, 40, 255 }, lf);
			for (leg = -1; leg <= 1; leg += 2)
				craft_client_draw_cube(self, (Vector3){ p.x, p.y + 0.35f, p.z }, leg < 0 ? 1.6f : 0.2f, 0.1f, leg < 0 ? 0.2f : 1.6f,
				         (Color){ 25, 20, 18, 255 }, 1.0f);
		}
		else if (g_strcmp0(e->kind, "cow") == 0)
		{
			Vector3 body = { p.x, p.y + 0.9f, p.z };
			Vector3 head = { p.x + fwd.x * 0.65f, p.y + 1.15f, p.z + fwd.z * 0.65f };

			craft_client_draw_cube(self, body, fabsf(fwd.x) > 0.7f ? 1.2f : 0.7f, 0.7f, fabsf(fwd.x) > 0.7f ? 0.7f : 1.2f, (Color){ 90, 62, 40, 255 }, lf);
			craft_client_draw_cube(self, (Vector3){ body.x, body.y + 0.2f, body.z }, 0.4f, 0.3f, 0.4f, (Color){ 235, 235, 230, 255 }, lf);
			craft_client_draw_cube(self, head, 0.45f, 0.45f, 0.45f, (Color){ 70, 48, 32, 255 }, lf);
			craft_client_draw_cube(self, (Vector3){ p.x, p.y + 0.3f, p.z }, 0.6f, 0.6f, 0.6f, (Color){ 70, 48, 32, 255 }, lf);
		}
	}
}

/* a line of the chat broken between words so that no part is wider than @wide */
static GPtrArray *
broken(
	const gchar *text,
	gint         size,
	gint         wide
){
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	g_auto(GStrv) words = g_strsplit(text, " ", -1);
	GString *line = g_string_new(NULL);
	guint i;

	for (i = 0; words[i] != NULL; i++)
	{
		gsize was = line->len;

		if (line->len > 0)
			g_string_append_c(line, ' ');
		g_string_append(line, words[i]);
		if (was > 0 && MeasureText(line->str, size) > wide)
		{
			g_string_truncate(line, was);
			g_ptr_array_add(out, g_strdup(line->str));
			g_string_assign(line, words[i]);
		}
	}
	g_ptr_array_add(out, g_string_free(line, FALSE));
	return out;
}

static void
draw_chat(
	CraftClient *self,
	gint      scale
){
	gint64 now = g_get_monotonic_time();
	gint size = 9 * scale;
	gint line_h = size + 3 * scale;
	/* (0.97) over the bars and the name of what is held, not through them */
	gint y = self->height - (self->chat_open ? 48 : 74) * scale;
	gint wide = MAX(120 * scale, self->width * 3 / 5);
	gint shown = 0;
	gint i;

	/* and over a vehicle's dashboard: "TOO FAST" was written behind the last
	 * message.  Where one needs a suit the armour line is up there too */
	if (!self->chat_open && (self->vehicle != 0 || self->train != 0 || craft_client_rv_indoors(self)))
		y -= 18 * scale;
	else if (!self->chat_open && self->o2_shown && craft_dimension_airless(craft_dimension_at(self->pos[0], self->pos[2])))
		y -= 16 * scale;
	/* above the on-screen keyboard when that is open (0.70) */
	if (craft_ui_keyboard_height() > 0)
		y = MIN(y, self->height - craft_ui_keyboard_height() - 28 * scale);
	if (self->chat_open)
	{
		g_autofree gchar *prompt = g_strdup_printf("> %s_", self->chat_input->str);

		DrawRectangle(4 * scale, y, self->width - 8 * scale, line_h, (Color){ 0, 0, 0, 150 });
		DrawText(prompt, 6 * scale, y + scale, size, RAYWHITE);
	}
	y -= line_h;
	for (i = (gint)self->chat->len - 1; i >= 0 && shown < 12; i--)
	{
		CraftChatLine *line = g_ptr_array_index(self->chat, i);
		guint8 alpha;

		if (!self->chat_open && now - line->when > CHAT_SHOW_US)
			break;
		alpha = self->chat_open ? 255 : (guint8)CLAMP(255 - (now - line->when - (CHAT_SHOW_US - G_USEC_PER_SEC))
		                                                    * 255 / G_USEC_PER_SEC, 0, 255);
		{
			g_autoptr(GPtrArray) parts = broken(line->text, size, wide);
			guint k;

			for (k = parts->len; k > 0 && shown < 12; k--)
			{
				const gchar *part = g_ptr_array_index(parts, k - 1);

				DrawRectangle(4 * scale, y, MeasureText(part, size) + 6 * scale, line_h, (Color){ 0, 0, 0, (guint8)(alpha / 2) });
				DrawText(part, 6 * scale, y + scale, size, (Color){ 255, 255, 255, alpha });
				y -= line_h;
				shown++;
			}
		}
	}
}

static void
draw_debug(
	CraftClient *self,
	gint      scale
){
	LrgVoxelRendererStats rs;
	CraftChunkPos c;
	GString *s = g_string_new(NULL);
	const gchar *facing;
	gdouble yaw = self->yaw;
	gint size = 9 * scale;
	gchar **lines;
	guint i;

	lrg_voxel_renderer_get_stats(self->renderer, &rs);
	craft_chunk_pos_from_block((gint)floor(self->pos[0]), (gint)floor(self->pos[1]), (gint)floor(self->pos[2]), &c);
	facing = (yaw < 45 || yaw >= 315) ? "north (-Z)" : (yaw < 135) ? "west (-X)" : (yaw < 225) ? "south (+Z)" : "east (+X)";
	g_string_append_printf(s, "librecraft %s  %d fps\n", craft_get_version(), GetFPS());
	if (craft_dimension_at(self->pos[0], self->pos[2]) == CRAFT_DIMENSION_DEEP)
		g_string_append_printf(s, "XYZ %.2f / %.2f / %.2f  (the Deep; world X %.2f)\n", craft_dimension_local_x(self->pos[0], self->pos[2]),
		                       self->pos[1], self->pos[2], self->pos[0]);
	else
		g_string_append_printf(s, "XYZ %.2f / %.2f / %.2f\n", self->pos[0], self->pos[1], self->pos[2]);
	g_string_append_printf(s, "chunk %d %d %d   facing %s (%.0f / %.0f)\n", c.x, c.y, c.z, facing, self->yaw, self->pitch);
	g_string_append_printf(s, "mode %s%s   %s\n", craft_game_mode_to_string(self->mode), self->flying ? " (flying)" : "",
	                       self->integrated != NULL ? "single-player" : (self->address != NULL ? self->address : ""));
	g_string_append_printf(s, "chunks %u  drawn %u  triangles %" G_GUINT64_FORMAT " of %" G_GUINT64_FORMAT "  %s\n",
	                       lrg_voxel_world_get_chunk_count(self->world), rs.drawn,
	                       lrg_voxel_renderer_get_drawn_triangles(self->renderer), (guint64)rs.triangles,
	                       lrg_voxel_renderer_get_texture_array(self->renderer) ? "texture array" : "atlas");
	{
		g_autofree gchar *audio = craft_client_audio_describe(self);
		g_autofree gchar *splash = craft_client_splash_describe(self);
		g_autofree gchar *weather = craft_client_weather_describe(self);
		g_autofree gchar *prof = craft_client_profile_line(self);
		g_autofree gchar *picture = craft_client_picture_describe(self);

		g_string_append_printf(s, "%s\n%s\n%s\n%s\n%s\n", audio, splash, weather, picture, prof);
	}
	/* beams (0.33): spot lights this frame, and point lights in the set */
	g_string_append_printf(s, "beams %u   lights %u\n", self->spot_ids != NULL ? self->spot_ids->len : 0u,
	                       self->lights != NULL ? lrg_light_set_get_point_light_count(self->lights) : 0u);
	g_string_append_printf(s, "day %" G_GUINT64_FORMAT "  time %02d:%02d   players %u\n", self->world_time / 24000,
	                       (gint)fmod(self->world_time / 1000.0 + 6.0, 24.0),
	                       (gint)fmod(self->world_time * 0.06, 60.0), g_hash_table_size(self->players) + 1);
	if (self->integrated != NULL)
	{
		CraftServerStats st;

		craft_server_get_stats(self->integrated, &st);
		g_string_append_printf(s, "server: %u tick regions  %u chunks  tick %.2f ms\n", st.regions, st.chunks,
		                       st.last_tick_us / 1000.0);
	}
	if (self->has_target)
		g_string_append_printf(s, "looking at %s (%d %d %d)\n",
		                       lrg_voxel_block_registry_get_name(self->registry, self->target.id),
		                       self->target.x, self->target.y, self->target.z);

	lines = g_strsplit(s->str, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
	{
		if (*lines[i] == '\0')
			continue;
		DrawRectangle(2 * scale, 2 * scale + (gint)i * (size + 2 * scale), MeasureText(lines[i], size) + 4 * scale,
		              size + 2 * scale, (Color){ 0, 0, 0, 130 });
		DrawText(lines[i], 4 * scale, 3 * scale + (gint)i * (size + 2 * scale), size, RAYWHITE);
	}
	g_strfreev(lines);
	g_string_free(s, TRUE);
}

/* who of a town the player looks at (0.77): their name, and what they do */
static void
draw_resident_tag(
	CraftClient *self,
	gint         scale
){
	CraftClientEntity *e = (self->looking_at != 0) ? g_hash_table_lookup(self->entities, GUINT_TO_POINTER(self->looking_at)) : NULL;
	const gchar *name = NULL;
	const gchar *job = NULL;
	gint cx = self->width / 2;
	gint y = self->height / 2 + 12 * scale;
	gint w;

	/* (not behind a window: it ran into what is written there) */
	if (e == NULL || self->container_kind != NULL || e->extra == NULL || g_strcmp0(e->kind, "human") != 0 || !g_variant_lookup(e->extra, "name", "&s", &name))
		return;
	if (!g_variant_lookup(e->extra, "job", "&s", &job) || g_strcmp0(job, "none") == 0)
		job = NULL;
	w = MeasureText(name, 10 * scale);
	DrawRectangle(cx - w / 2 - 3 * scale, y - 2 * scale, w + 6 * scale, 13 * scale, (Color){ 0, 0, 0, 130 });
	DrawText(name, cx - w / 2, y, 10 * scale, RAYWHITE);
	if (job != NULL)
	{
		w = MeasureText(job, 10 * scale);
		DrawRectangle(cx - w / 2 - 3 * scale, y + 11 * scale, w + 6 * scale, 12 * scale, (Color){ 0, 0, 0, 130 });
		DrawText(job, cx - w / 2, y + 12 * scale, 10 * scale, (Color){ 255, 214, 130, 255 });
	}
}

/* whether a wall stands between the eye and somebody: their head and middle */
static gboolean
hidden(
	CraftClient   *self,
	const gdouble *pos
){
	gdouble eye[3];
	gdouble look[3];
	guint i;

	craft_client_eye(self, eye, look);
	for (i = 0; i < 2; i++)
	{
		gdouble d[3] = { pos[0] - eye[0], pos[1] + (i == 0 ? 1.6 : 0.9) - eye[1], pos[2] - eye[2] };
		gdouble n = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
		LrgVoxelRayHit hit;

		if (n < 1.0)
			return FALSE;
		d[0] /= n;
		d[1] /= n;
		d[2] /= n;
		/* (somebody seated is lower: the ray stops short of the seat's back) */
		if (!lrg_voxel_world_raycast(self->world, LRG_VOXEL_RAY_COLLIDABLE, eye[0], eye[1], eye[2], d[0], d[1], d[2], n, &hit) &&
		    !craft_client_rv_hides(self, eye, d, n - 0.6))
			return FALSE;
	}
	return TRUE;
}

static void
draw_name_tags(
	CraftClient *self,
	gint      scale
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->players);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftRemotePlayer *p = v;
		/* render space: relative to the frame's origin (0.72: it was not, and
		 * tags went astray away from the world's middle) */
		GrlVector3 head = { (gfloat)(p->pos[0] - self->origin[0]), (gfloat)(p->pos[1] + CRAFT_PLAYER_HEIGHT + (p->seated ? -0.35 : 0.35) - self->origin[1]),
		                    (gfloat)(p->pos[2] - self->origin[2]) };
		GrlVector2 screen;
		gfloat depth;

		/* (0.97) one's party is seen through walls; anybody else was as well */
		if (!craft_client_party_has(self, p->name) && hidden(self, p->pos))
			continue;
		if (lrg_camera3d_project_point(self->camera, &head, self->width, self->height, &screen, &depth) && depth < 64.0f)
		{
			gint w = MeasureText(p->name, 10 * scale);

			DrawRectangle((gint)screen.x - w / 2 - 2 * scale, (gint)screen.y - scale, w + 4 * scale, 12 * scale,
			              (Color){ 0, 0, 0, 120 });
			DrawText(p->name, (gint)screen.x - w / 2, (gint)screen.y, 10 * scale,
			         craft_client_party_has(self, p->name) ? (Color){ 130, 220, 255, 255 } : RAYWHITE);
		}
	}
}

/**
 * craft_client_draw_hud: (skip)
 * @self: the client
 *
 * Draws the interface over the 3D view (between the end of the 3D mode
 * and the end of drawing).
 */
void
craft_client_draw_hud(
	CraftClient *self
){
	gint scale = gui_scale(self);
	gint cx = self->width / 2;
	gint cy = self->height / 2;

	/* out of a world the menu draws everything (craft-client-menu.c) */
	if (self->state != CRAFT_CLIENT_PLAYING)
		return;

	/* (0.88) a picture has nothing over it but photo mode's own bar */
	if (self->photo != NULL)
	{
		if (craft_client_cutscene_playing(self))
			craft_client_cutscene_draw(self, scale);
		else
			craft_client_photo_draw_panel(self, scale);
		return;
	}
	draw_fluid_view(self);
	draw_name_tags(self, scale);
	draw_resident_tag(self, scale);
	/* crosshair (nothing is aimed at from behind a train) */
	if (!craft_client_chase_active(self))
	{
		DrawRectangle(cx - 7 * scale, cy - scale / 2, 14 * scale, MAX(1, scale), (Color){ 255, 255, 255, 220 });
		DrawRectangle(cx - scale / 2, cy - 7 * scale, MAX(1, scale), 14 * scale, (Color){ 255, 255, 255, 220 });
	}
	/* (0.97) while one digs at what this tool gets nothing out of: said before it is gone */
	if (self->digging && self->has_target && self->mode == CRAFT_GAME_MODE_SURVIVAL && !self->inventory_open &&
	    !craft_material_table_harvests(self->materials, self->target.id, craft_client_held(self)))
	{
		const CraftItemDef *least = craft_material_table_needs(self->materials, self->target.id, self->items);

		if (least != NULL)
		{
			g_autofree gchar *what = g_ascii_strdown(craft_client_item_label(self, least->id), -1);
			g_autofree gchar *line = g_strdup_printf("Needs %s %s or better", strchr("aeiou", what[0]) != NULL ? "an" : "a", what);

			draw_text_shadow(line, cx - MeasureText(line, 10 * scale) / 2, cy + 14 * scale, 10 * scale, (Color){ 255, 200, 120, 255 });
		}
	}
	draw_hotbar(self, scale);
	/* the held gun's rounds, a bow's draw, armour, a scope (0.41) */
	craft_client_combat_hud(self, scale);
	/* walking into a claim (0.43) */
	craft_client_claims_hud(self, scale);
	/* the air (0.47) */
	craft_client_smog_hud(self, scale);
	craft_client_radiation_hud(self, scale);
	craft_client_ears_hud(self, scale);
	craft_client_air_hud(self, scale);
	craft_client_oxygen_hud(self, scale);
	craft_client_ship_hud(self, scale);
	/* what one points at in a rack (0.83) */
	{
		g_autofree gchar *hint = self->inventory_open ? NULL : craft_client_racks_hint(self);

		if (hint != NULL)
			draw_text_shadow(hint, cx + 12 * scale, cy + 8 * scale, 8 * scale, RAYWHITE);
	}
	craft_client_horde_hud(self, scale);
	/* (0.55) where the player's body lies */
	craft_client_bodies_hud(self, scale);
	/* (0.64) the contracts taken */
	craft_client_quests_hud(self, scale);
	/* (0.72) the party, under them */
	craft_client_party_hud(self, scale);
	/* (0.71) the guide's step */
	craft_client_guide_hud(self, scale);
	draw_chat(self, scale);
	if (self->debug)
		draw_debug(self, scale);
	if (craft_config_get_boolean(self->config, "client.graphics.show_fps") && !self->debug)
		draw_text_shadow(TextFormat("%d fps", GetFPS()), 4 * scale, 4 * scale, 9 * scale, RAYWHITE);
	craft_client_emit_draw_hud(self, scale);
	/* the book covers the inventory: its clicks are the book's */
	if (self->inventory_open && !self->book_open)
		craft_client_draw_inventory(self);
	/* a boss's health (0.44) */
	craft_client_boss_bar(self, scale);
	/* the tech tree and research toasts (0.44) */
	craft_client_research_draw(self, scale);
	craft_client_board_draw(self, scale);
	/* the recipe book, the tracker's sidebar and its toasts (0.45) */
	craft_client_recipes_draw(self, scale);
	if (self->shake > 0.0)
		DrawRectangle(0, 0, self->width, self->height, (Color){ 255, 240, 200, (guint8)(self->shake / 0.35 * 120) });
	if (self->dead)
	{
		const gchar *t1 = "You died";
		const gchar *t2 = craft_ui_pad_mode() ? TextFormat("press %s to respawn", craft_pad_role_label(self->pad, "face-south"))
		                                      : "press R to respawn";

		DrawRectangle(0, 0, self->width, self->height, (Color){ 120, 0, 0, 120 });
		draw_text_shadow(t1, (self->width - MeasureText(t1, 30 * scale)) / 2, self->height / 2 - 40 * scale, 30 * scale,
		                 RAYWHITE);
		/* (0.97) of what, as the server told everyone */
		if (self->died_of != NULL)
			draw_text_shadow(self->died_of, (self->width - MeasureText(self->died_of, 12 * scale)) / 2, self->height / 2 - 8 * scale, 12 * scale,
			                 (Color){ 255, 200, 190, 255 });
		draw_text_shadow(t2, (self->width - MeasureText(t2, 10 * scale)) / 2, self->height / 2 + 12 * scale, 10 * scale,
		                 RAYWHITE);
	}
}
