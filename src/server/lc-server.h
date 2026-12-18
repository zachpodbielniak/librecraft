/* lc-server.h - the authoritative game server
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_SERVER_H
#define LC_SERVER_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <gio/gio.h>
#include "../common/config/lc-config.h"
#include "../common/net/lc-connection.h"
#include "../common/world/lc-level-info.h"

G_BEGIN_DECLS

#define LC_TYPE_SERVER (lc_server_get_type())
G_DECLARE_FINAL_TYPE(LcServer, lc_server, LC, SERVER, GObject)

/**
 * LcServerStats:
 * @ticks: ticks run since start
 * @regions: tick regions at the last tick
 * @chunks: chunks loaded over all regions
 * @players: players online
 * @last_tick_us: duration of the last full tick, microseconds
 * @max_region_us: slowest region in the last tick, microseconds
 *
 * A snapshot for status displays (`/regions`, the debug overlay).
 */
typedef struct
{
	guint64 ticks;
	guint   regions;
	guint   chunks;
	guint   players;
	gint64  last_tick_us;
	gint64  max_region_us;
} LcServerStats;

LcServer *
lc_server_new(
	LcConfig    *config,
	const gchar *world_dir
);

gboolean
lc_server_start(
	LcServer  *self,
	gboolean   listen,
	GError   **error
);

void
lc_server_stop(
	LcServer    *self,
	const gchar *reason
);

gboolean
lc_server_is_running(
	LcServer *self
);

void
lc_server_add_connection(
	LcServer     *self,
	LcConnection *connection
);

void
lc_server_run_command(
	LcServer    *self,
	const gchar *line
);

guint16
lc_server_get_port(
	LcServer *self
);

const gchar *
lc_server_get_world_dir(
	LcServer *self
);

LcLevelInfo *
lc_server_dup_level(
	LcServer *self
);

void
lc_server_get_stats(
	LcServer      *self,
	LcServerStats *out
);

void
lc_server_set_owner(
	LcServer    *self,
	const gchar *player_name
);

G_END_DECLS

#endif /* LC_SERVER_H */
