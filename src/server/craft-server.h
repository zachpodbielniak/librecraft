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
 * @lagged_ticks: region ticks skipped so far because a region was still
 *   running its previous one (it lags; the others do not wait for it)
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
	guint64 lagged_ticks;
} CraftServerStats;

/**
 * CraftTickPhase:
 * @CRAFT_TICK_PHASE_PACKETS: reading and doing what players sent
 * @CRAFT_TICK_PHASE_VIEWS: which chunks each player is sent
 * @CRAFT_TICK_PHASE_ENTITIES: mobs, items, vehicles, projectiles
 * @CRAFT_TICK_PHASE_BLOCKS: machines, fluids, crops, power, spills
 * @CRAFT_TICK_PHASE_WEATHER: weather, fire, lightning
 * @CRAFT_TICK_PHASE_SPAWNING: monsters, animals, people, traders
 * @CRAFT_TICK_PHASE_PLAYERS: the players' own tick
 * @CRAFT_TICK_PHASE_SENDING: telling players of players and entities
 * @CRAFT_TICK_PHASE_GLOBAL_BEGIN: the global tick before the regions
 * @CRAFT_TICK_PHASE_REGIONS: waiting for the regions
 * @CRAFT_TICK_PHASE_GLOBAL_END: the global tick after them
 * @CRAFT_TICK_N_PHASES: how many there are
 *
 * What a tick spends its time on (0.72). The first eight are the
 * regions', added up over all of them; the last three are the global
 * tick's.
 */
typedef enum
{
	CRAFT_TICK_PHASE_PACKETS,
	CRAFT_TICK_PHASE_VIEWS,
	CRAFT_TICK_PHASE_ENTITIES,
	CRAFT_TICK_PHASE_BLOCKS,
	CRAFT_TICK_PHASE_WEATHER,
	CRAFT_TICK_PHASE_SPAWNING,
	CRAFT_TICK_PHASE_PLAYERS,
	CRAFT_TICK_PHASE_SENDING,
	CRAFT_TICK_PHASE_GLOBAL_BEGIN,
	CRAFT_TICK_PHASE_REGIONS,
	CRAFT_TICK_PHASE_GLOBAL_END,
	CRAFT_TICK_N_PHASES
} CraftTickPhase;

/**
 * CRAFT_TICK_FIRST_GLOBAL:
 *
 * The first phase of the global tick.
 */
#define CRAFT_TICK_FIRST_GLOBAL (CRAFT_TICK_PHASE_GLOBAL_BEGIN)

/**
 * CRAFT_TICK_PROFILE_TICKS:
 *
 * The ticks a #CraftTickProfile's percentiles look back on: a minute's.
 */
#define CRAFT_TICK_PROFILE_TICKS (1200)

/**
 * CraftTickProfile:
 * @ticks: ticks measured
 * @mean_ms: how long one takes, of the last #CRAFT_TICK_PROFILE_TICKS
 * @p50_ms: half are shorter than this
 * @p95_ms: 95 in 100 are
 * @p99_ms: 99 in 100 are
 * @max_ms: the longest
 * @phase_ms: each phase's share of a tick, on average over @ticks
 *
 * See craft_server_get_tick_profile().
 */
typedef struct
{
	guint64 ticks;
	gdouble mean_ms;
	gdouble p50_ms;
	gdouble p95_ms;
	gdouble p99_ms;
	gdouble max_ms;
	gdouble phase_ms[CRAFT_TICK_N_PHASES];
} CraftTickProfile;

const gchar *
craft_tick_phase_get_name(
	CraftTickPhase phase
);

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
craft_server_set_paused(
	CraftServer *self,
	gboolean     paused
);

gboolean
craft_server_is_paused(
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

guint16
craft_server_get_web_port(
	CraftServer *self
);

CraftWeb *
craft_server_get_web(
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

/**
 * CraftRegionTickHook:
 * @server: the server
 * @region: the tick region's id
 * @player: (nullable): the name of a player in it, if any
 * @data: the hook's data
 *
 * Called at the start of every region tick, on that region's thread (for
 * tests and profiling: it must not touch the world or the server).
 */
typedef void (*CraftRegionTickHook) (CraftServer *server,
                                     guint        region,
                                     const gchar *player,
                                     gpointer     data);

void
craft_server_set_region_tick_hook(
	CraftServer         *self,
	CraftRegionTickHook  hook,
	gpointer             data
);

void
craft_server_get_stats(
	CraftServer      *self,
	CraftServerStats *out
);

void
craft_server_get_tick_profile(
	CraftServer      *self,
	CraftTickProfile *out
);

void
craft_server_reset_tick_profile(
	CraftServer *self
);

gchar *
craft_server_describe_tick_profile(
	CraftServer *self
);

void
craft_server_set_new_level(
	CraftServer          *self,
	const CraftLevelInfo *level
);

void
craft_server_set_owner(
	CraftServer    *self,
	const gchar *player_name
);

/**
 * CraftCommandFunc:
 * @server: the server
 * @player: (nullable): who typed it (%NULL: the console)
 * @args: (array zero-terminated=1): the words after the command's name
 * @user_data: what was registered with it
 *
 * A chat command added by a mod.  It runs on the server's global tick,
 * when no region is ticking.
 *
 * Returns: (transfer full) (nullable): the reply to the player, or %NULL
 */
typedef gchar *(*CraftCommandFunc) (CraftServer         *server,
                                    const gchar         *player,
                                    const gchar * const *args,
                                    gpointer             user_data);

void
craft_server_add_command(
	CraftServer      *self,
	const gchar      *name,
	const gchar      *help,
	CraftCommandFunc  func,
	gpointer          user_data,
	GDestroyNotify    destroy
);

void
craft_server_broadcast(
	CraftServer *self,
	const gchar *text
);

gboolean
craft_server_play_cutscene(
	CraftServer   *self,
	const gchar   *player,
	const gchar   *name,
	guint          entity,
	const gdouble *at,
	gdouble        yaw
);

GPtrArray *
craft_server_get_mods(
	CraftServer *self
);

CraftMod *
craft_server_check_mod(
	CraftConfig *config,
	const gchar *dir,
	GPtrArray   *problems
);

G_END_DECLS

#endif /* CRAFT_SERVER_H */
