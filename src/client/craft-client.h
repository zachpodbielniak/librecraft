/* craft-client.h - the game client: window, input, rendering and its connection
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_CLIENT_H
#define CRAFT_CLIENT_H

#if !defined(LIBRECRAFT_CLIENT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft-client.h> can be included directly."
#endif

#include <librecraft.h>

G_BEGIN_DECLS

#define CRAFT_TYPE_CLIENT (craft_client_get_type())
G_DECLARE_FINAL_TYPE(CraftClient, craft_client, CRAFT, CLIENT, GObject)

CraftClient *
craft_client_new(
	CraftConfig *config
);

gboolean
craft_client_start_singleplayer(
	CraftClient     *self,
	const gchar  *world_name,
	GError      **error
);

void
craft_client_show_menu(
	CraftClient *self
);

gboolean
craft_client_open_menu(
	CraftClient *self,
	const gchar *screen
);

void
craft_client_set_paused(
	CraftClient *self,
	gboolean     paused
);

void
craft_client_connect(
	CraftClient    *self,
	const gchar *address
);

void
craft_client_queue_command(
	CraftClient    *self,
	const gchar *line
);

void
craft_client_set_screenshot_sequence(
	CraftClient *self,
	guint        count,
	guint        step
);

void
craft_client_set_screenshot(
	CraftClient    *self,
	const gchar *path,
	guint        settle_frames
);

void
craft_client_set_view(
	CraftClient *self,
	gdouble   yaw,
	gdouble   pitch
);

void
craft_client_set_wetness(
	CraftClient *self,
	gdouble   wetness,
	gdouble   puddles
);

void
craft_client_set_drive(
	CraftClient *self,
	gdouble      throttle,
	gdouble      steer
);

void
craft_client_set_drive_lift(
	CraftClient *self,
	gdouble      lift
);

void
craft_client_set_photo(
	CraftClient *self,
	const gchar *script
);

gboolean
craft_client_set_cutscene(
	CraftClient *self,
	const gchar *script
);

void
craft_client_set_inventory_open(
	CraftClient *self,
	gboolean     open
);

void
craft_client_set_research_open(
	CraftClient *self,
	gboolean     open
);

void
craft_client_show_recipes(
	CraftClient         *self,
	const gchar         *item,
	const gchar         *query,
	const gchar * const *track
);

void
craft_client_set_pad_script(
	CraftClient *self,
	const gchar *script
);

gboolean
craft_client_serve_control(
	CraftClient  *self,
	const gchar  *name,
	GError      **error
);

void
craft_client_set_audio_enabled(
	CraftClient *self,
	gboolean     enabled
);

void
craft_client_set_debug_visible(
	CraftClient *self,
	gboolean     visible
);

gint
craft_client_run(
	CraftClient *self
);

G_END_DECLS

#endif /* CRAFT_CLIENT_H */
