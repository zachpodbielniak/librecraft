/* craft-client-choices.c - a window of things to choose from (0.97)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server sends one as MENU: a trader's jobs, a bank terminal, one's own
 * vending machine.  Each row is a button that says the command anybody could
 * type, so the server checks it as it checks that; and the window needs to
 * know nothing of what it is about.
 *
 * It is open while board_open is, as the job board is: whatever the player
 * cannot do behind that window they cannot behind this one.
 */

#include "librecraft-client.h"
#include "craft-client-private.h"

#include <string.h>

#define MAX_ROWS (12u)

/**
 * craft_client_choices_packet: (skip)
 * @self: a client
 * @body: a MENU
 *
 * Opens it, or replaces what is open.  One without rows closes it.
 */
void
craft_client_choices_packet(
	CraftClient *self,
	GVariant    *body
){
	g_autoptr(GVariant) rows = g_variant_get_child_value(body, 2);

	craft_client_choices_close(self);
	if (g_variant_n_children(rows) == 0 || self->dead || self->inventory_open)
		return;
	self->choices = g_variant_ref(body);
	self->board_open = TRUE;
	g_clear_pointer(&self->board_said, g_free);
	while (craft_ui_char() > 0)
		;
}

/**
 * craft_client_choices_close: (skip)
 * @self: a client
 */
void
craft_client_choices_close(
	CraftClient *self
){
	if (self->choices == NULL)
		return;
	g_clear_pointer(&self->choices, g_variant_unref);
	self->board_open = FALSE;
}

/* says a row's command.  Only a command: a server may not put words into a
 * player's mouth */
static void
choose(
	CraftClient *self,
	guint        row
){
	g_autoptr(GVariant) rows = g_variant_get_child_value(self->choices, 2);
	const gchar *line;
	gboolean may;
	g_autofree gchar *say = NULL;

	if (row >= MIN(g_variant_n_children(rows), MAX_ROWS))
		return;
	g_variant_get_child(rows, row, "(&s&sb)", NULL, &line, &may);
	if (!may)
		return;
	say = g_strdup(line);
	craft_client_choices_close(self);
	if (say[0] == '/')
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", say));
}

/**
 * craft_client_choices_input: (skip)
 * @self: a client with one open
 *
 * Escape or the inventory key closes it; the keys 1 to 9 choose.
 */
void
craft_client_choices_input(
	CraftClient *self
){
	guint i;

	if (self->dead || craft_ui_key_pressed(KEY_ESCAPE) || craft_client_key_pressed(self, CRAFT_KEY_INVENTORY))
	{
		craft_client_choices_close(self);
		return;
	}
	for (i = 0; i < 9 && self->choices != NULL; i++)
		if (craft_ui_key_pressed(KEY_ONE + (gint)i))
		{
			/* (the key is spent: it closed the menu and then chose a slot, and
			 * "put in what you hold" found an empty hand) */
			self->digit_spent = TRUE;
			choose(self, i);
		}
}

/**
 * craft_client_choices_draw: (skip)
 * @self: a client with one open
 * @scale: the windows' scale
 */
void
craft_client_choices_draw(
	CraftClient *self,
	gint         scale
){
	g_autoptr(GVariant) rows = g_variant_get_child_value(self->choices, 2);
	guint n = (guint)MIN(g_variant_n_children(rows), MAX_ROWS);
	const gchar *title;
	const gchar *words;
	Vector2 mouse = craft_ui_mouse();
	gint fs = 8 * scale;
	gint w = 200 * scale;
	gint row = 17 * scale;
	gint lines;
	gint h;
	gint x;
	gint y;
	guint i;
	gint chosen = -1;

	g_variant_get_child(self->choices, 0, "&s", &title);
	g_variant_get_child(self->choices, 1, "&s", &words);
	/* 1. as wide as its longest row, as high as it has rows */
	for (i = 0; i < n; i++)
	{
		const gchar *label;

		g_variant_get_child(rows, i, "(&s&sb)", &label, NULL, NULL);
		w = MAX(w, MeasureText(label, fs) + 34 * scale);
	}
	w = MIN(w, self->width - 8 * scale);
	lines = (words[0] != '\0') ? craft_look_wrapped(NULL, words, 0, 0, w - 16 * scale, fs, RAYWHITE) : 0;
	h = 26 * scale + lines + (lines > 0 ? 5 * scale : 0) + (gint)n * row + 8 * scale;
	x = (self->width - w) / 2;
	y = MAX((self->height - h) / 2 - 10 * scale, 4 * scale);
	craft_look_panel(x, y, w, h, scale);
	DrawText(title, x + 8 * scale, y + 7 * scale, 10 * scale, (Color){ 255, 226, 150, 255 });
	y += 23 * scale;
	if (lines > 0)
		y += craft_look_wrapped(self, words, x + 8 * scale, y, w - 16 * scale, fs, (Color){ 215, 218, 226, 255 }) + 5 * scale;
	/* 2. the rows: a button each, with the key that chooses it */
	for (i = 0; i < n; i++, y += row)
	{
		const gchar *label;
		gboolean may;
		gint bx = x + 8 * scale;
		gint bw = w - 16 * scale;
		gint bh = row - 3 * scale;
		gboolean over;

		g_variant_get_child(rows, i, "(&s&sb)", &label, NULL, &may);
		craft_ui_target((Rectangle){ (gfloat)bx, (gfloat)y, (gfloat)bw, (gfloat)bh });
		over = may && mouse.x >= bx && mouse.x < bx + bw && mouse.y >= y && mouse.y < y + bh;
		DrawRectangle(bx, y, bw, bh, over ? (Color){ 74, 92, 128, 255 } : (Color){ 46, 50, 60, 255 });
		DrawRectangleLines(bx, y, bw, bh, over ? RAYWHITE : (Color){ 82, 88, 102, 255 });
		if (i < 9)
			DrawText(TextFormat("%u", i + 1), bx + 4 * scale, y + (bh - fs) / 2, fs, (Color){ 150, 156, 170, 255 });
		DrawText(label, bx + 14 * scale, y + (bh - fs) / 2, fs, may ? RAYWHITE : (Color){ 120, 124, 134, 255 });
		if (over && craft_ui_pressed(MOUSE_BUTTON_LEFT))
			chosen = (gint)i;
	}
	if (chosen >= 0)
		choose(self, (guint)chosen);
}
