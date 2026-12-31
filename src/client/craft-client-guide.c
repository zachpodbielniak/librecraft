/* craft-client-guide.c - the guide's panel (0.71)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server sends the step a new player is at as GUIDE
 * (src/server/craft-guide-server.c); it is drawn at the top right: the
 * chapter, what to do, how, and how far they are. In the text
 * `{inventory}`, `{use}` and the like are the player's own key, or their
 * gamepad's button when the pad was used last.
 */

#include "librecraft-client.h"
#include "craft-client-private.h"

#include <math.h>
#include <string.h>

#define CHEER_SECONDS (2.5)

/**
 * craft_client_guide_packet: (skip)
 * @self: a client
 * @body: a GUIDE body
 */
void
craft_client_guide_packet(
	CraftClient *self,
	GVariant    *body
){
	gboolean done;

	g_clear_pointer(&self->guide, g_variant_unref);
	self->guide = g_variant_ref(body);
	g_variant_get_child(body, 7, "b", &done);
	if (done)
		self->guide_cheer = CHEER_SECONDS;
}

/**
 * craft_client_guide_reset: (skip)
 * @self: a client
 */
void
craft_client_guide_reset(
	CraftClient *self
){
	g_clear_pointer(&self->guide, g_variant_unref);
	self->guide_cheer = 0.0;
}

/**
 * craft_client_guide_active: (skip)
 * @self: a client
 *
 * Returns: whether there is a step to show (and to skip)
 */
gboolean
craft_client_guide_active(
	CraftClient *self
){
	guint32 state = 0;

	if (self->guide != NULL)
		g_variant_get_child(self->guide, 6, "u", &state);
	return state == 1;
}

/* the words for the mouse's buttons and the keys whose names shout */
static gchar *
spoken(
	const gchar *name
){
	gchar *out;
	gchar *p;

	if (g_strcmp0(name, "MOUSE_LEFT") == 0)
		return g_strdup("left mouse");
	if (g_strcmp0(name, "MOUSE_RIGHT") == 0)
		return g_strdup("right mouse");
	if (g_strcmp0(name, "MOUSE_MIDDLE") == 0)
		return g_strdup("middle mouse");
	if (strlen(name) < 3)
		return g_strdup(name);
	out = g_ascii_strdown(name, -1);
	for (p = out; *p != '\0'; p++)
		if (*p == '_')
			*p = ' ';
	*out = g_ascii_toupper(*out);
	return out;
}

/**
 * craft_client_guide_text: (skip)
 * @self: a client
 * @text: a step's text
 *
 * Returns: (transfer full): @text with `{action}` replaced by the key or
 *   button bound to it; an unknown name stays as it is
 */
gchar *
craft_client_guide_text(
	CraftClient *self,
	const gchar *text
){
	GString *out = g_string_new(NULL);
	const gchar *p = text;

	while (*p != '\0')
	{
		const gchar *end = (*p == '{') ? strchr(p, '}') : NULL;
		g_autofree gchar *name = NULL;
		gsize start = out->len;
		guint i;

		if (end == NULL)
		{
			g_string_append_c(out, *p++);
			continue;
		}
		name = g_strndup(p + 1, (gsize)(end - p - 1));
		for (i = 0; i < CRAFT_N_KEYS; i++)
			if (g_strcmp0(strrchr(craft_client_key_option((CraftKey)i), '.') + 1, name) == 0)
				break;
		if (i == CRAFT_N_KEYS)
			g_string_append_len(out, p, end - p + 1);
		else
		{
			const gchar *role = (craft_ui_pad_mode() && self->pad != NULL) ? craft_pad_get_role(self->pad, (CraftKey)i) : NULL;
			g_autofree gchar *key = NULL;
			g_autofree gchar *word = NULL;

			if (role != NULL && *role != '\0')
				g_string_append(out, craft_pad_role_label(self->pad, role));
			else
			{
				key = craft_client_key_name(self->keys[i]);
				word = spoken(key != NULL ? key : "NONE");
				g_string_append(out, word);
			}
			/* (0.97) "right mouse" may begin a sentence */
			if (start < out->len && (start == 0 || (start >= 2 && out->str[start - 1] == ' ' && strchr(".!?", out->str[start - 2]) != NULL)))
				out->str[start] = g_ascii_toupper(out->str[start]);
		}
		p = end + 1;
	}
	return g_string_free(out, FALSE);
}

/* wrap: @text in lines no wider than @width */
static GPtrArray *
wrap(
	const gchar *text,
	gint         size,
	gint         width
){
	GPtrArray *lines = g_ptr_array_new_with_free_func(g_free);
	g_auto(GStrv) words = g_strsplit(text, " ", -1);
	g_autoptr(GString) line = g_string_new(NULL);
	guint i;

	for (i = 0; words[i] != NULL; i++)
	{
		g_autofree gchar *more = (line->len > 0) ? g_strconcat(line->str, " ", words[i], NULL) : g_strdup(words[i]);

		if (line->len > 0 && MeasureText(more, size) > width)
		{
			g_ptr_array_add(lines, g_strdup(line->str));
			g_string_assign(line, words[i]);
		}
		else
			g_string_assign(line, more);
	}
	if (line->len > 0)
		g_ptr_array_add(lines, g_strdup(line->str));
	return lines;
}

/**
 * craft_client_guide_hud: (skip)
 * @self: a client
 * @scale: the HUD's scale
 *
 * The panel; what else sits at the right starts under
 * CraftClient.guide_bottom.
 */
void
craft_client_guide_hud(
	CraftClient *self,
	gint         scale
){
	const gchar *chapter;
	const gchar *title;
	const gchar *text;
	const gchar *progress;
	guint32 number;
	guint32 of;
	guint32 state;
	gboolean done;
	gboolean where;
	gdouble px;
	gdouble pz;
	const gchar *own;
	g_autofree gchar *whose = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	g_autoptr(GPtrArray) heads = NULL;
	g_autofree gchar *told = NULL;
	g_autofree gchar *head = NULL;
	g_autofree gchar *way = NULL;
	gint big = 12 * scale;
	gint fs = 10 * scale;
	gint pad = 5 * scale;
	gint w = MIN(230 * scale, self->width * 2 / 5);
	gint h;
	gint x;
	gint y = 6 * scale;
	guint i;

	self->guide_bottom = 0;
	if (self->guide_cheer > 0.0)
		self->guide_cheer -= GetFrameTime();
	if (self->guide == NULL || self->dead || self->inventory_open || self->book_open || self->research_open || self->board_open ||
	    !craft_config_get_boolean(self->config, "client.guide.show"))
		return;
	g_variant_get(self->guide, "(&s&s&s&suuubddb&s)", &chapter, &title, &text, &progress, &number, &of, &state, &done, &px, &pz, &where, &own);
	if (state == 0 || (state == 2 && self->guide_cheer <= 0.0))
		return;
	if (state == 2)
	{
		chapter = "Guide";
		title = "That is all of it";
		text = "You know your way about now. /guide lists the chapters, should you want one again.";
	}
	told = craft_client_guide_text(self, text);
	lines = wrap(told, fs, w - 2 * pad);
	heads = wrap(title, big, w - 2 * pad);
	head = (number > 0) ? g_strdup_printf("%s  %u/%u", chapter, number, of) : g_strdup(chapter);
	/* (not from another world: the worlds are bands of one map, 0.97) */
	if (where && isfinite(px) && isfinite(pz) && craft_dimension_at(px, pz) == craft_dimension_at(self->pos[0], self->pos[2]))
	{
		gdouble dx = px - self->pos[0];
		gdouble dz = pz - self->pos[2];

		/* (and how many there are yet: a step may lead somewhere and count, 0.97) */
		/* (0.115) and that it is a machine of theirs it leads back to */
		whose = (*own != '\0') ? g_strdup_printf("Your %s   ", own) : g_strdup("");
		g_strdelimit(whose, "_", ' ');
		way = g_strdup_printf("%s%s%s%.0f m %s", progress, *progress != '\0' ? "   " : "", whose, sqrt(dx * dx + dz * dz),
		                      craft_client_bearing(self, dx, dz));
	}
	h = 2 * pad + fs + 3 * scale + (gint)heads->len * (big + 2 * scale) + (gint)lines->len * (fs + 2 * scale) +
	    ((*progress != '\0' || way != NULL) ? fs + 3 * scale : 0);
	x = self->width - w - 6 * scale;
	DrawRectangle(x, y, w, h, (Color){ 10, 14, 20, 190 });
	/* a step just done: the edge flashes green */
	DrawRectangle(x, y, 2 * scale, h, self->guide_cheer > 0.0 ? (Color){ 110, 230, 130, 255 } : (Color){ 120, 190, 255, 255 });
	self->guide_bottom = y + h + 4 * scale;
	y += pad;
	x += pad;
	DrawText(self->guide_cheer > 0.0 && state == 1 ? "Done! Next:" : head, x, y, fs,
	         self->guide_cheer > 0.0 ? (Color){ 150, 240, 165, 255 } : (Color){ 150, 195, 240, 255 });
	y += fs + 3 * scale;
	for (i = 0; i < heads->len; i++, y += big + 2 * scale)
		DrawText(g_ptr_array_index(heads, i), x, y, big, (Color){ 255, 235, 170, 255 });
	for (i = 0; i < lines->len; i++, y += fs + 2 * scale)
		DrawText(g_ptr_array_index(lines, i), x, y, fs, (Color){ 225, 228, 236, 255 });
	if (*progress != '\0' || way != NULL)
		DrawText(way != NULL ? way : progress, x, y + scale, fs, (Color){ 255, 220, 120, 255 });
}
