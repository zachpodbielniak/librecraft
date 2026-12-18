/* craft-client-hud.c - what is drawn over the world: crosshair, hotbar, chat, overlays
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>

#define CHAT_SHOW_US (10 * G_USEC_PER_SEC)

/*
 * gui_scale:
 *
 * client.display.gui_scale, or one picked from the window height.
 */
static gint
gui_scale(
	CraftClient *self
){
	gint s = (gint)craft_config_get_int(self->config, "client.display.gui_scale");

	if (s > 0)
		return s;
	return MAX(1, self->height / 540);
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

	line->text = g_strdup(text);
	line->when = g_get_monotonic_time();
	g_ptr_array_add(self->chat, line);
	if (self->chat->len > CRAFT_CHAT_LINES)
		g_ptr_array_remove_index(self->chat, 0);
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

	while ((ch = GetCharPressed()) > 0)
	{
		if (self->chat_input->len < 240)
			g_string_append_unichar(self->chat_input, (gunichar)ch);
	}
	if (IsKeyPressed(KEY_BACKSPACE) || IsKeyPressedRepeat(KEY_BACKSPACE))
	{
		if (self->chat_input->len > 0)
		{
			const gchar *last = g_utf8_find_prev_char(self->chat_input->str,
			                                          self->chat_input->str + self->chat_input->len);

			g_string_truncate(self->chat_input, (gsize)(last - self->chat_input->str));
		}
	}
	if (IsKeyPressed(KEY_ENTER))
	{
		if (self->chat_input->len > 0)
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", self->chat_input->str));
		g_string_truncate(self->chat_input, 0);
		self->chat_open = FALSE;
	}
	else if (IsKeyPressed(KEY_ESCAPE))
	{
		g_string_truncate(self->chat_input, 0);
		self->chat_open = FALSE;
	}
}

/*
 * block_color:
 *
 * A block's colour as raylib wants it (alpha forced opaque for swatches).
 */
static Color
block_color(
	CraftClient *self,
	guint16   id
){
	guint8 rgba[4];

	lrg_voxel_block_registry_get_color(self->registry, id, rgba);
	return (Color){ rgba[0], rgba[1], rgba[2], 255 };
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
	const gchar *name;

	DrawRectangle(x0 - 3 * scale, y0 - 3 * scale, total + 6 * scale, cell + 6 * scale, (Color){ 0, 0, 0, 110 });
	for (i = 0; i < CRAFT_HOTBAR_SIZE; i++)
	{
		gint x = x0 + (gint)i * (cell + gap);
		guint16 id = self->hotbar[i];

		DrawRectangle(x, y0, cell, cell, (Color){ 40, 40, 44, 200 });
		if (id != LRG_VOXEL_AIR)
		{
			Color c = block_color(self, id);
			Color dark = { (guint8)(c.r * 0.7), (guint8)(c.g * 0.7), (guint8)(c.b * 0.7), 255 };
			gint inset = 4 * scale;

			/* a tiny block: lit top, darker side */
			DrawRectangle(x + inset, y0 + inset, cell - 2 * inset, (cell - 2 * inset) / 2, c);
			DrawRectangle(x + inset, y0 + inset + (cell - 2 * inset) / 2, cell - 2 * inset,
			              (cell - 2 * inset) - (cell - 2 * inset) / 2, dark);
		}
		if (i == self->selected)
			DrawRectangleLinesEx((Rectangle){ (gfloat)(x - scale), (gfloat)(y0 - scale), (gfloat)(cell + 2 * scale),
			                                  (gfloat)(cell + 2 * scale) }, (gfloat)(2 * scale), RAYWHITE);
		DrawText(TextFormat("%u", i + 1), x + 2 * scale, y0 + scale, 8 * scale, (Color){ 230, 230, 230, 180 });
	}
	name = (self->hotbar[self->selected] != LRG_VOXEL_AIR)
	       ? lrg_voxel_block_registry_get_name(self->registry, self->hotbar[self->selected]) : "";
	if (name != NULL && *name != '\0')
	{
		gint w = MeasureText(name, 10 * scale);

		draw_text_shadow(name, (self->width - w) / 2, y0 - 16 * scale, 10 * scale, RAYWHITE);
	}
}

static void
draw_chat(
	CraftClient *self,
	gint      scale
){
	gint64 now = g_get_monotonic_time();
	gint size = 9 * scale;
	gint line_h = size + 3 * scale;
	gint y = self->height - 48 * scale;
	gint shown = 0;
	gint i;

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
		DrawRectangle(4 * scale, y, MeasureText(line->text, size) + 6 * scale, line_h, (Color){ 0, 0, 0, (guint8)(alpha / 2) });
		DrawText(line->text, 6 * scale, y + scale, size, (Color){ 255, 255, 255, alpha });
		y -= line_h;
		shown++;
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
	g_string_append_printf(s, "XYZ %.2f / %.2f / %.2f\n", self->pos[0], self->pos[1], self->pos[2]);
	g_string_append_printf(s, "chunk %d %d %d   facing %s (%.0f / %.0f)\n", c.x, c.y, c.z, facing, self->yaw, self->pitch);
	g_string_append_printf(s, "mode %s%s   %s\n", craft_game_mode_to_string(self->mode), self->flying ? " (flying)" : "",
	                       self->integrated != NULL ? "single-player" : (self->address != NULL ? self->address : ""));
	g_string_append_printf(s, "chunks %u  drawn %u  triangles %" G_GUINT64_FORMAT "\n",
	                       lrg_voxel_world_get_chunk_count(self->world), rs.drawn, (guint64)rs.triangles);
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
		GrlVector3 head = { (gfloat)p->pos[0], (gfloat)(p->pos[1] + CRAFT_PLAYER_HEIGHT + 0.5), (gfloat)p->pos[2] };
		GrlVector2 screen;
		gfloat depth;

		if (lrg_camera3d_project_point(self->camera, &head, self->width, self->height, &screen, &depth) && depth < 64.0f)
		{
			gint w = MeasureText(p->name, 10 * scale);

			DrawRectangle((gint)screen.x - w / 2 - 2 * scale, (gint)screen.y - scale, w + 4 * scale, 12 * scale,
			              (Color){ 0, 0, 0, 120 });
			DrawText(p->name, (gint)screen.x - w / 2, (gint)screen.y, 10 * scale, RAYWHITE);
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

	if (self->state != CRAFT_CLIENT_PLAYING)
	{
		const gchar *text = self->status != NULL ? self->status : "";
		gint w = MeasureText(text, 12 * scale);

		ClearBackground((Color){ 24, 26, 32, 255 });
		draw_text_shadow("librecraft", (self->width - MeasureText("librecraft", 30 * scale)) / 2,
		                 self->height / 3, 30 * scale, (Color){ 120, 200, 110, 255 });
		draw_text_shadow(text, (self->width - w) / 2, self->height / 2, 12 * scale, RAYWHITE);
		if (self->state == CRAFT_CLIENT_DISCONNECTED)
			draw_text_shadow("press Escape to quit", (self->width - MeasureText("press Escape to quit", 9 * scale)) / 2,
			                 self->height / 2 + 24 * scale, 9 * scale, (Color){ 200, 200, 200, 255 });
		return;
	}

	draw_name_tags(self, scale);
	/* crosshair */
	DrawRectangle(cx - 7 * scale, cy - scale / 2, 14 * scale, MAX(1, scale), (Color){ 255, 255, 255, 220 });
	DrawRectangle(cx - scale / 2, cy - 7 * scale, MAX(1, scale), 14 * scale, (Color){ 255, 255, 255, 220 });
	draw_hotbar(self, scale);
	draw_chat(self, scale);
	if (self->debug)
		draw_debug(self, scale);
	if (craft_config_get_boolean(self->config, "client.graphics.show_fps") && !self->debug)
		draw_text_shadow(TextFormat("%d fps", GetFPS()), 4 * scale, 4 * scale, 9 * scale, RAYWHITE);
	if (self->paused)
	{
		const gchar *t1 = "Paused";
		const gchar *t2 = "Escape: back to the game    Q: save and quit";

		DrawRectangle(0, 0, self->width, self->height, (Color){ 0, 0, 0, 140 });
		draw_text_shadow(t1, (self->width - MeasureText(t1, 24 * scale)) / 2, self->height / 2 - 30 * scale,
		                 24 * scale, RAYWHITE);
		draw_text_shadow(t2, (self->width - MeasureText(t2, 10 * scale)) / 2, self->height / 2 + 10 * scale,
		                 10 * scale, (Color){ 220, 220, 220, 255 });
	}
}
