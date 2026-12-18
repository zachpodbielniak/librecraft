/* craft-server.h - the authoritative game server
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_SERVER_H
#define CRAFT_SERVER_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <gio/gio.h>
#include "../common/config/craft-config.h"
#include "../common/net/craft-connection.h"
#include "../common/world/craft-level-info.h"

G_BEGIN_DECLS

#define CRAFT_TYPE_SERVER (craft_server_get_type())
G_DECLARE_FINAL_TYPE(CraftServer, craft_server, CRAFT, SERVER, GObject)

/**
 * CraftServerStats:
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
} CraftServerStats;

CraftServer *
craft_server_new(
	CraftConfig    *config,
	const gchar *world_dir
);

gboolean
craft_server_start(
	CraftServer  *self,
	gboolean   listen,
	GError   **error
);

void
craft_server_stop(
	CraftServer    *self,
	const gchar *reason
);

gboolean
craft_server_is_running(
	CraftServer *self
);

void
craft_server_add_connection(
	CraftServer     *self,
	CraftConnection *connection
);

void
craft_server_run_command(
	CraftServer    *self,
	const gchar *line
);

guint16
craft_server_get_port(
	CraftServer *self
);

const gchar *
craft_server_get_world_dir(
	CraftServer *self
);

CraftLevelInfo *
craft_server_dup_level(
	CraftServer *self
);

void
craft_server_get_stats(
	CraftServer      *self,
	CraftServerStats *out
);

void
craft_server_set_owner(
	CraftServer    *self,
	const gchar *player_name
);

G_END_DECLS

#endif /* CRAFT_SERVER_H */
