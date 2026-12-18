/* lc-client.h - the game client: window, input, rendering and its connection
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_CLIENT_H
#define LC_CLIENT_H

#if !defined(LIBRECRAFT_CLIENT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft-client.h> can be included directly."
#endif

#include <librecraft.h>

G_BEGIN_DECLS

#define LC_TYPE_CLIENT (lc_client_get_type())
G_DECLARE_FINAL_TYPE(LcClient, lc_client, LC, CLIENT, GObject)

LcClient *
lc_client_new(
	LcConfig *config
);

gboolean
lc_client_start_singleplayer(
	LcClient     *self,
	const gchar  *world_name,
	GError      **error
);

void
lc_client_connect(
	LcClient    *self,
	const gchar *address
);

void
lc_client_queue_command(
	LcClient    *self,
	const gchar *line
);

void
lc_client_set_screenshot(
	LcClient    *self,
	const gchar *path,
	guint        settle_frames
);

void
lc_client_set_view(
	LcClient *self,
	gdouble   yaw,
	gdouble   pitch
);

gint
lc_client_run(
	LcClient *self
);

G_END_DECLS

#endif /* LC_CLIENT_H */
