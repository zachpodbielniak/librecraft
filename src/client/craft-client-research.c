/* craft-client-research.c - the tech tree screen and research toasts (0.44)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server says what the player (or their team) has researched
 * (RESEARCH).  The tree screen (the research key, K) draws
 * data/research.yaml: an era a column, its nodes stacked in it, a line
 * from each node to those it needs; researched nodes green, the ones
 * that can be researched now gold, the rest grey.  Drag to pan, the wheel
 * zooms, hovering a node shows its samples and what it unlocks.  A node
 * just researched shows a toast.
 */

#define G_LOG_DOMAIN "Librecraft-Client"

#include "librecraft-client.h"
#include "craft-client-private.h"

#include <math.h>
#include <string.h>

#define NODE_W        (150)
#define NODE_H        (34)
#define COLUMN_W      (190)
#define ROW_H         (52)
#define TOAST_SECONDS (4.0)

/**
 * craft_client_research_load: (skip)
 * @self: a client
 *
 * Reads data/research.yaml (after the items).
 */
void
craft_client_research_load(
	CraftClient *self
){
	g_autoptr(GError) error = NULL;

	g_clear_object(&self->research);
	if (self->items == NULL)
		return;
	self->research = craft_research_table_load(NULL, self->items, &error);
	if (self->research == NULL)
		g_message("research tree: %s", error->message);
	g_clear_pointer(&self->research_done, g_free);
	if (self->research != NULL)
		self->research_done = g_new0(guint8, MAX(craft_research_table_get_count(self->research), 1u));
	self->research_zoom = 1.0;
}

/**
 * craft_client_research_packet: (skip)
 * @self: a client
 * @body: a RESEARCH body, `(sass)`
 */
void
craft_client_research_packet(
	CraftClient *self,
	GVariant    *body
){
	g_autoptr(GVariantIter) iter = NULL;
	const gchar *mode;
	const gchar *fresh;
	const gchar *id;

	if (self->research == NULL || self->research_done == NULL)
		return;
	g_variant_get(body, "(&sas&s)", &mode, &iter, &fresh);
	g_free(self->research_mode);
	self->research_mode = g_strdup(mode);
	memset(self->research_done, 0, craft_research_table_get_count(self->research));
	while (g_variant_iter_next(iter, "&s", &id))
	{
		const CraftResearchNode *n = craft_research_table_lookup(self->research, id);

		if (n != NULL)
			self->research_done[n->index] = 1;
	}
	if (fresh[0] != '\0')
	{
		const CraftResearchNode *n = craft_research_table_lookup(self->research, fresh);

		g_free(self->research_toast);
		self->research_toast = g_strdup_printf("Researched: %s", n != NULL ? n->name : fresh);
		self->research_toast_until = GetTime() + TOAST_SECONDS;
	}
}

/**
 * craft_client_research_free: (skip)
 * @self: a client
 */
void
craft_client_research_free(
	CraftClient *self
){
	g_clear_object(&self->research);
	g_clear_pointer(&self->research_done, g_free);
	g_clear_pointer(&self->research_mode, g_free);
	g_clear_pointer(&self->research_toast, g_free);
}

/* where a node is drawn on screen */
static void
node_rect(
	CraftClient             *self,
	const CraftResearchNode *n,
	gint                     scale,
	Rectangle               *r
){
	gfloat z = (gfloat)self->research_zoom * (gfloat)scale * 0.5f;

	r->x = (gfloat)self->research_pan[0] + 40.0f * scale + (gfloat)n->era * COLUMN_W * z;
	r->y = (gfloat)self->research_pan[1] + 70.0f * scale + (gfloat)n->column * ROW_H * z;
	r->width = NODE_W * z;
	r->height = NODE_H * z;
}

/**
 * craft_client_research_draw: (skip)
 * @self: a client
 * @scale: the HUD scale
 *
 * The tree screen (when open) and the research toast.
 */
void
craft_client_research_draw(
	CraftClient *self,
	gint         scale
){
	gdouble now = GetTime();
	Vector2 mouse = GetMousePosition();
	const CraftResearchNode *hover = NULL;
	guint i;
	guint k;

	/* the toast, open or not */
	if (self->research_toast != NULL && now < self->research_toast_until)
	{
		gint size = 11 * scale;
		gint w = MeasureText(self->research_toast, size);
		gfloat fade = (gfloat)CLAMP(self->research_toast_until - now, 0.0, 1.0);

		DrawRectangle((self->width - w) / 2 - 10 * scale, 64 * scale, w + 20 * scale, size + 10 * scale,
		              (Color){ 40, 90, 50, (guint8)(210 * fade) });
		DrawText(self->research_toast, (self->width - w) / 2, 69 * scale, size, (Color){ 240, 250, 230, (guint8)(255 * fade) });
	}
	if (!self->research_open || self->research == NULL)
		return;

	/* pan and zoom */
	if (IsMouseButtonDown(MOUSE_BUTTON_LEFT))
	{
		Vector2 d = GetMouseDelta();

		self->research_pan[0] += d.x;
		self->research_pan[1] += d.y;
	}
	if (GetMouseWheelMove() != 0.0f)
		self->research_zoom = CLAMP(self->research_zoom * (GetMouseWheelMove() > 0.0f ? 1.15 : 1.0 / 1.15), 0.4, 3.0);

	DrawRectangle(0, 0, self->width, self->height, (Color){ 12, 14, 20, 235 });
	DrawText(TextFormat("Tech tree (%s)   drag to move, wheel to zoom, K or Esc to close",
	                    self->research_mode != NULL ? self->research_mode : "off"),
	         12 * scale, 10 * scale, 10 * scale, (Color){ 230, 230, 230, 255 });
	if (g_strcmp0(self->research_mode, "off") == 0)
		DrawText("Progression is off on this server: everything can be made.", 12 * scale, 26 * scale, 9 * scale,
		         (Color){ 200, 180, 120, 255 });

	/* era headings */
	for (i = 0; i < craft_research_table_get_n_eras(self->research); i++)
	{
		gfloat z = (gfloat)self->research_zoom * (gfloat)scale * 0.5f;
		gint x = (gint)(self->research_pan[0] + 40.0f * scale + i * COLUMN_W * z);
		g_autofree gchar *name = g_strdup(craft_research_table_get_era(self->research, i));
		gchar *p;

		for (p = name; *p != '\0'; p++)
			if (*p == '_')
				*p = ' ';
		DrawText(name, x, (gint)(self->research_pan[1] + 48.0f * scale), (gint)(9 * scale * self->research_zoom),
		         (Color){ 160, 170, 190, 255 });
	}
	/* links first, under the boxes */
	for (i = 0; i < craft_research_table_get_count(self->research); i++)
	{
		const CraftResearchNode *n = craft_research_table_get(self->research, i);
		Rectangle a;

		node_rect(self, n, scale, &a);
		for (k = 0; k < n->requires->len; k++)
		{
			const CraftResearchNode *r = craft_research_table_get(self->research, g_array_index(n->requires, guint, k));
			Rectangle b;

			node_rect(self, r, scale, &b);
			DrawLineEx((Vector2){ b.x + b.width, b.y + b.height / 2 }, (Vector2){ a.x, a.y + a.height / 2 },
			           (gfloat)MAX(scale, 1), self->research_done[r->index] ? (Color){ 90, 180, 110, 255 } : (Color){ 90, 90, 100, 255 });
		}
	}
	/* the nodes */
	for (i = 0; i < craft_research_table_get_count(self->research); i++)
	{
		const CraftResearchNode *n = craft_research_table_get(self->research, i);
		gboolean done = self->research_done[i] != 0;
		gboolean ready = !done && craft_research_node_available(n, self->research_done);
		Color fill = done ? (Color){ 46, 125, 70, 255 } : ready ? (Color){ 150, 120, 30, 255 } : (Color){ 55, 58, 66, 255 };
		Rectangle r;

		node_rect(self, n, scale, &r);
		DrawRectangleRec(r, fill);
		DrawRectangleLinesEx(r, (gfloat)MAX(scale / 2, 1), (Color){ 20, 20, 24, 255 });
		DrawText(n->name, (gint)(r.x + 4 * self->research_zoom * scale * 0.5), (gint)(r.y + r.height / 3),
		         (gint)MAX(6.0, 8 * scale * self->research_zoom * 0.5), (Color){ 240, 240, 240, 255 });
		if (CheckCollisionPointRec(mouse, r))
			hover = n;
	}
	/* what the hovered node takes and gives */
	if (hover != NULL)
	{
		GString *text = g_string_new(NULL);
		gint y = (gint)mouse.y + 14;
		gint size = 9 * scale;

		g_string_append_printf(text, "%s: %.0f s with", hover->name, hover->seconds);
		for (k = 0; k < hover->n_samples; k++)
		{
			const CraftItemDef *d = craft_item_registry_get(self->items, hover->samples[k].item);

			g_string_append_printf(text, " %u %s", hover->samples[k].count, d != NULL ? d->name : "?");
		}
		DrawRectangle((gint)mouse.x + 10, y - 4, MeasureText(text->str, size) + 12, (size + 4) * 2 + 8, (Color){ 0, 0, 0, 220 });
		DrawText(text->str, (gint)mouse.x + 16, y, size, (Color){ 250, 240, 200, 255 });
		g_string_truncate(text, 0);
		g_string_append(text, "unlocks:");
		for (k = 0; k < hover->unlocks->len && k < 10; k++)
		{
			const CraftItemDef *d = craft_item_registry_get(self->items, g_array_index(hover->unlocks, guint16, k));

			g_string_append_printf(text, " %s", d != NULL ? d->name : "?");
		}
		if (hover->unlocks->len > 10)
			g_string_append_printf(text, " and %u more", hover->unlocks->len - 10);
		DrawText(text->str, (gint)mouse.x + 16, y + size + 4, size, (Color){ 200, 220, 255, 255 });
		g_string_free(text, TRUE);
	}
}

/**
 * craft_client_boss_bar: (skip)
 * @self: a client
 * @scale: the HUD scale
 *
 * (0.44) A boss within 96 blocks: its name and health across the top.
 */
void
craft_client_boss_bar(
	CraftClient *self,
	gint         scale
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftClientEntity *e = v;
		const gchar *name = NULL;
		gdouble hp = 1.0;
		gdouble dx;
		gdouble dz;
		gint w;
		gint x;
		gint y;

		if (e->extra == NULL || !g_variant_lookup(e->extra, "boss", "&s", &name))
			continue;
		dx = e->pos[0] - self->pos[0];
		dz = e->pos[2] - self->pos[2];
		if (dx * dx + dz * dz > 96.0 * 96.0)
			continue;
		g_variant_lookup(e->extra, "hp", "d", &hp);
		hp = isfinite(hp) ? CLAMP(hp, 0.0, 1.0) : 0.0;
		w = MIN(self->width - 40 * scale, 220 * scale);
		x = (self->width - w) / 2;
		y = 22 * scale;
		DrawText(name, (self->width - MeasureText(name, 10 * scale)) / 2, y - 12 * scale, 10 * scale, (Color){ 255, 200, 160, 255 });
		DrawRectangle(x, y, w, 6 * scale, (Color){ 40, 10, 8, 220 });
		DrawRectangle(x, y, (gint)(w * hp), 6 * scale, (Color){ 230, 90, 30, 255 });
		DrawRectangleLines(x, y, w, 6 * scale, (Color){ 0, 0, 0, 255 });
		return;
	}
}
