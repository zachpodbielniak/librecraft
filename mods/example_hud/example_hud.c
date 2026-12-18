/* example_hud.c - an example client mod
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Draws a small banner with the time in the top right corner through
 * CraftClient::draw-hud, using raylib on the client's main thread.
 */

#include <librecraft-client.h>
#include <raylib.h>
#include <gmodule.h>

static void
on_draw_hud(
	GObject *client,
	gint     width,
	gint     height,
	gint     scale,
	gpointer user_data
){
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autofree gchar *text = g_date_time_format(now, "example_hud  %H:%M:%S");
	gint size = 9 * scale;
	gint w = MeasureText(text, size);

	(void)client;
	(void)height;
	(void)user_data;
	DrawRectangle(width - w - 12 * scale, 4 * scale, w + 8 * scale, size + 6 * scale, (Color){ 0, 0, 0, 120 });
	DrawText(text, width - w - 8 * scale, 7 * scale, size, (Color){ 255, 214, 90, 255 });
}

G_MODULE_EXPORT gboolean
craft_mod_init(
	CraftMod  *mod,
	GError   **error
){
	(void)error;
	g_signal_connect(craft_mod_get_host(mod), "draw-hud", G_CALLBACK(on_draw_hud), NULL);
	return TRUE;
}

G_MODULE_EXPORT void
craft_mod_shutdown(
	CraftMod *mod
){
	g_signal_handlers_disconnect_by_func(craft_mod_get_host(mod), G_CALLBACK(on_draw_hud), NULL);
}
