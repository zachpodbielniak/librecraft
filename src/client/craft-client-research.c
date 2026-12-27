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

#define NODE_W        (168)
#define NODE_H        (30)
#define COLUMN_W      (204)
#define ROW_H         (44)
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

/* a name's letters at zoom 1, the size of every window's */
#define TEXT_SIZE (9)

/*
 * The tree's unit: at zoom 1 a box is as wide as the longest name in it
 * needs (0.97: all eras were squeezed into the window, and the names ran
 * into the next one's); what does not fit is dragged into view, and the
 * wheel zooms.
 */
static gfloat
tree_unit(
	CraftClient *self,
	gint         scale
){
	return (gfloat)self->research_zoom * (gfloat)(self->research_longest + 10 * scale) / NODE_W;
}

/* where the tree begins under the title and the legend */
#define TREE_TOP (62.0f)

/*
 * It opens on what can be researched now: the first such era at the left,
 * with the one before it in view.
 */
static void
place_tree(
	CraftClient *self,
	gint         scale
){
	guint era = G_MAXUINT;
	gfloat whole = craft_research_table_get_n_eras(self->research) * COLUMN_W * tree_unit(self, scale);
	guint i;

	for (i = 0; i < craft_research_table_get_count(self->research); i++)
	{
		const CraftResearchNode *n = craft_research_table_get(self->research, i);

		if (!self->research_done[i] && craft_research_node_available(n, self->research_done))
			era = MIN(era, n->era);
	}
	if (era == G_MAXUINT)
		era = 0;
	self->research_pan[0] = -(gdouble)MAX(era, 1u) * COLUMN_W * tree_unit(self, scale) + COLUMN_W * tree_unit(self, scale);
	/* (and no emptiness at the right) */
	self->research_pan[0] = MIN(0.0, MAX(self->research_pan[0], self->width - 40.0 - whole));
	self->research_pan[1] = 0.0;
}

/* an item's name as players read it: "wheat_seeds" → "wheat seeds" */
static void
append_item(
	GString     *text,
	const gchar *name
){
	gsize from = text->len;
	gsize i;

	g_string_append(text, name != NULL ? name : "?");
	for (i = from; i < text->len; i++)
		if (text->str[i] == '_')
			text->str[i] = ' ';
}

/* where a node is drawn on screen */
static void
node_rect(
	CraftClient             *self,
	const CraftResearchNode *n,
	gint                     scale,
	Rectangle               *r
){
	gfloat z = tree_unit(self, scale);

	r->x = (gfloat)self->research_pan[0] + 24.0f + (gfloat)n->era * COLUMN_W * z;
	r->y = (gfloat)self->research_pan[1] + TREE_TOP * scale + (gfloat)n->column * ROW_H * z;
	r->width = NODE_W * z;
	r->height = NODE_H * z;
}

/* a line from a node to one it needs: down within an era, else an elbow */
static void
draw_link(
	Rectangle a,
	Rectangle b,
	gboolean  same_era,
	gfloat    gap,
	gfloat    thick,
	Color     c
){
	if (same_era)
	{
		gfloat x = b.x + 6.0f * thick;

		DrawLineEx((Vector2){ x, b.y + b.height }, (Vector2){ x, a.y }, thick, c);
		DrawLineEx((Vector2){ x, a.y + a.height / 2 }, (Vector2){ a.x, a.y + a.height / 2 }, thick, c);
		return;
	}
	{
		gfloat mx = a.x - gap / 2.0f;
		gfloat y0 = b.y + b.height / 2;
		gfloat y1 = a.y + a.height / 2;

		DrawLineEx((Vector2){ b.x + b.width, y0 }, (Vector2){ mx, y0 }, thick, c);
		DrawLineEx((Vector2){ mx, y0 }, (Vector2){ mx, y1 }, thick, c);
		DrawLineEx((Vector2){ mx, y1 }, (Vector2){ a.x, y1 }, thick, c);
	}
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
	Vector2 mouse = craft_ui_mouse();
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
	{
		self->research_placed = FALSE;
		return;
	}

	/* the longest name, once a frame: every box and link asks for it */
	self->research_longest = 0;
	for (i = 0; i < craft_research_table_get_count(self->research); i++)
		self->research_longest = MAX(self->research_longest, MeasureText(craft_research_table_get(self->research, i)->name, TEXT_SIZE * scale));

	/* pan and zoom */
	if (craft_ui_down(MOUSE_BUTTON_LEFT))
	{
		Vector2 d = craft_ui_delta();

		self->research_pan[0] += d.x;
		self->research_pan[1] += d.y;
	}
	if (craft_ui_wheel() != 0.0f)
		self->research_zoom = CLAMP(self->research_zoom * (craft_ui_wheel() > 0.0f ? 1.15 : 1.0 / 1.15), 0.4, 3.0);
	if (!self->research_placed)
	{
		self->research_placed = TRUE;
		place_tree(self, scale);
	}

	DrawRectangle(0, 0, self->width, self->height, (Color){ 12, 14, 20, 235 });
	/* era headings */
	for (i = 0; i < craft_research_table_get_n_eras(self->research); i++)
	{
		gfloat z = tree_unit(self, scale);
		gint x = (gint)(self->research_pan[0] + 24.0f + i * COLUMN_W * z);
		g_autofree gchar *name = g_strdup(craft_research_table_get_era(self->research, i));
		gchar *p;

		for (p = name; *p != '\0'; p++)
			if (*p == '_')
				*p = ' ';
		if (name[0] != '\0')
			name[0] = g_ascii_toupper(name[0]);
		DrawText(name, x, (gint)(self->research_pan[1] + (TREE_TOP - 13.0f) * scale), 10 * scale,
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
			draw_link(a, b, r->era == n->era, (COLUMN_W - NODE_W) * tree_unit(self, scale), MAX(1.0f, tree_unit(self, scale) * 1.5f),
			          self->research_done[r->index] ? (Color){ 90, 180, 110, 255 } : (Color){ 80, 84, 96, 255 });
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
		DrawRectangleLinesEx(r, MAX(1.0f, tree_unit(self, scale)), (Color){ 16, 16, 20, 255 });
		/* the name, shrunk to fit its box */
		{
			gint size = (gint)MAX(4.0, TEXT_SIZE * scale * self->research_zoom);

			while (size > 4 && MeasureText(n->name, size) > (gint)(r.width - r.height * 0.4f))
				size--;
			DrawText(n->name, (gint)(r.x + r.height * 0.2f), (gint)(r.y + (r.height - size) / 2), size, (Color){ 240, 240, 240, 255 });
		}
		craft_ui_target(r);
		if (CheckCollisionPointRec(mouse, r))
			hover = n;
	}
	/* the title and the legend, over whatever is dragged under them */
	DrawRectangle(0, 0, self->width, 40 * scale, (Color){ 12, 14, 20, 255 });
	DrawText(TextFormat("Tech tree (%s)   drag to move, wheel to zoom, K or Esc to close",
	                    self->research_mode != NULL ? self->research_mode : "off"),
	         12 * scale, 10 * scale, 10 * scale, (Color){ 230, 230, 230, 255 });
	if (g_strcmp0(self->research_mode, "off") == 0)
		DrawText("Progression is off on this server: everything can be made.", 12 * scale, 26 * scale, 9 * scale,
		         (Color){ 200, 180, 120, 255 });
	else
	{
		gint lx = 12 * scale;
		gint ly = 26 * scale;
		gint sz = 9 * scale;

		DrawRectangle(lx, ly, sz, sz, (Color){ 46, 125, 70, 255 });
		DrawText("researched", lx + sz + 4, ly, sz, (Color){ 200, 200, 200, 255 });
		lx += sz + 12 + MeasureText("researched", sz);
		DrawRectangle(lx, ly, sz, sz, (Color){ 150, 120, 30, 255 });
		DrawText("ready: research it at a desk", lx + sz + 4, ly, sz, (Color){ 200, 200, 200, 255 });
		lx += sz + 12 + MeasureText("ready: research it at a desk", sz);
		DrawRectangle(lx, ly, sz, sz, (Color){ 55, 58, 66, 255 });
		DrawText("needs more first", lx + sz + 4, ly, sz, (Color){ 200, 200, 200, 255 });
	}

	/* what the hovered node takes and gives: two lines in one box */
	if (hover != NULL)
	{
		g_autoptr(GString) need = g_string_new(NULL);
		g_autoptr(GString) gives = g_string_new(NULL);
		gint size = 9 * scale;
		gint w;
		gint x = (gint)mouse.x + 12;
		gint y = (gint)mouse.y + 14;

		g_string_append_printf(need, "%s: %.0f s with ", hover->name, hover->seconds);
		for (k = 0; k < hover->n_samples; k++)
		{
			const CraftItemDef *d = craft_item_registry_get(self->items, hover->samples[k].item);

			g_string_append_printf(need, "%s%u ", k > 0 ? ", " : "", hover->samples[k].count);
			if (hover->samples[k].label != NULL)
				g_string_append(need, hover->samples[k].label);
			else
				append_item(need, d != NULL ? d->name : NULL);
		}
		g_string_append(need, hover->by_hand ? " (twice that without power)" : " and power");
		g_string_append(gives, hover->unlocks->len > 0 ? "unlocks: " : "unlocks nothing: it opens the tree");
		for (k = 0; k < hover->unlocks->len && k < 10; k++)
		{
			const CraftItemDef *d = craft_item_registry_get(self->items, g_array_index(hover->unlocks, guint16, k));

			if (k > 0)
				g_string_append(gives, ", ");
			append_item(gives, d != NULL ? d->name : NULL);
		}
		if (hover->unlocks->len > 10)
			g_string_append_printf(gives, " and %u more", hover->unlocks->len - 10);
		w = MAX(MeasureText(need->str, size), MeasureText(gives->str, size)) + 12;
		/* kept on screen */
		if (x + w > self->width)
			x = MAX(0, self->width - w);
		DrawRectangle(x, y - 4, w, (size + 4) * 2 + 8, (Color){ 0, 0, 0, 225 });
		DrawText(need->str, x + 6, y, size, (Color){ 250, 240, 200, 255 });
		DrawText(gives->str, x + 6, y + size + 4, size, (Color){ 200, 220, 255, 255 });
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

	/* (0.97) an ember is coming down on the player: the ring lies at their own
	 * feet, where nobody looks in a fight */
	if (self->ember_at > 0 && g_get_monotonic_time() - self->ember_at < 200000)
	{
		const gchar *words = self->ember_surge ? "Lava rises under you: get away!" : "An ember falls on you: step aside!";
		gint fs = 12 * scale;
		gint x = (self->width - MeasureText(words, fs)) / 2;
		gint y = self->height / 2 + 24 * scale;

		DrawText(words, x + scale, y + scale, fs, (Color){ 0, 0, 0, 190 });
		DrawText(words, x, y, fs, (Color){ 255, 130, 50, 255 });
	}

	self->boss_bar = FALSE;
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
		self->boss_bar = TRUE;
		return;
	}
}

/**
 * craft_client_draw_rocket_exhaust: (skip)
 * @self: a client
 * @p: the rocket's base in render space
 * @age: seconds since it appeared
 *
 * (0.44) A flickering flame under a climbing rocket and a column of smoke
 * behind it (no particle system: cones and fading spheres).
 */
void
craft_client_draw_rocket_exhaust(
	CraftClient *self,
	Vector3      p,
	gfloat       age
){
	gfloat flick = 0.6f * sinf(age * 41.0f) + 0.3f * sinf(age * 67.0f);
	gint i;

	(void)self;
	BeginBlendMode(BLEND_ALPHA);
	DrawCylinderEx(p, (Vector3){ p.x, p.y - 3.2f - flick, p.z }, 0.55f, 0.05f, 10, (Color){ 240, 120, 30, 200 });
	DrawCylinderEx(p, (Vector3){ p.x, p.y - 1.8f - flick * 0.5f, p.z }, 0.32f, 0.02f, 10, (Color){ 255, 236, 150, 230 });
	/* smoke: bigger and fainter further down */
	for (i = 1; i <= 14; i++)
	{
		gfloat d = 3.0f + (gfloat)i * 2.2f;
		gfloat r = 0.6f + (gfloat)i * 0.22f;
		guint8 a = (guint8)CLAMP(150 - i * 9, 20, 150);
		gfloat wob = 0.3f * sinf(age * 2.0f + (gfloat)i);

		DrawSphereEx((Vector3){ p.x + wob, p.y - d, p.z - wob }, r, 6, 8, (Color){ 200, 200, 200, a });
	}
	EndBlendMode();
}

/**
 * craft_client_draw_lander_flame: (skip)
 * @self: a client
 * @e: a lander
 * @p: its base in render space
 * @age: seconds since it appeared
 *
 * (0.89) The engine a lander comes down on, and the dust it blows about
 * close to the ground.  One's own burns as hard as it is told to; of another
 * the server only says how it moves.
 */
void
craft_client_draw_lander_flame(
	CraftClient       *self,
	CraftClientEntity *e,
	Vector3            p,
	gfloat             age
){
	gfloat flick = 0.18f * sinf(age * 43.0f) + 0.10f * sinf(age * 71.0f);
	gboolean own = e->id == self->vehicle && self->driving;
	gfloat push = own ? self->vlift : 0.7f;
	const gdouble *at = own ? self->vstate.pos : e->pos;
	LrgVoxelRayHit hit;
	gint i;

	if (own ? push < 0.05f : (e->prev[1] == e->pos[1] || g_get_monotonic_time() - e->moved_at > 300000))
		return;
	if (own)
		p = (Vector3){ (gfloat)(at[0] - self->origin[0]), (gfloat)(at[1] - self->origin[1]), (gfloat)(at[2] - self->origin[2]) };
	BeginBlendMode(BLEND_ALPHA);
	/* the nozzle is a block over its feet */
	p.y += 0.7f;
	DrawCylinderEx(p, (Vector3){ p.x, p.y - (2.6f * push + flick), p.z }, 0.42f, 0.05f, 10, (Color){ 240, 130, 40, 190 });
	DrawCylinderEx(p, (Vector3){ p.x, p.y - (1.5f * push + flick * 0.5f), p.z }, 0.24f, 0.02f, 10, (Color){ 255, 240, 180, 230 });
	if (lrg_voxel_world_raycast(self->world, LRG_VOXEL_RAY_COLLIDABLE, at[0], at[1] + 0.2, at[2], 0.0, -1.0, 0.0, 9.0, &hit))
	{
		gfloat near = 1.0f - (gfloat)(hit.distance / 9.0);
		gfloat ground = p.y - 0.5f - (gfloat)hit.distance;

		for (i = 0; i < 18; i++)
		{
			/* each puff runs outwards, thins, and begins again */
			gfloat turn = (gfloat)i * 2.399f;
			gfloat t = fmodf(age * 0.9f + (gfloat)i * 0.37f, 1.0f);
			gfloat out = 1.2f + t * 6.0f;

			DrawSphereEx((Vector3){ p.x + cosf(turn) * out, ground + 0.25f + t * 0.5f, p.z + sinf(turn) * out }, 0.35f + t * 0.9f, 6, 8,
			             (Color){ 196, 128, 88, (guint8)(64.0f * near * (1.0f - t)) });
		}
	}
	EndBlendMode();
}
