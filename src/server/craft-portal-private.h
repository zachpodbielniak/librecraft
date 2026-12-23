/* craft-portal-private.h - the web portal: live map, players, chat, admin
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * CraftPortal serves the pages under / of the web listener (server.web)
 * with htmx-glib: a live map with every player on it, who is online,
 * the chat (read and write), and for administrators the console, kicks
 * and portal accounts.  Pages update live over one Server-Sent Events
 * stream per browser tab.
 *
 * Threads: the portal's state belongs to the network thread, where its
 * routes run.  The server's global tick hands it snapshots and chat
 * lines with craft_portal_publish() and craft_portal_add_chat(), which
 * marshal to the network thread; nothing here ever touches the world.
 */

#ifndef CRAFT_PORTAL_PRIVATE_H
#define CRAFT_PORTAL_PRIVATE_H

#include "librecraft.h"
#include "craft-map-private.h"
#include "craft-portal-accounts-private.h"

G_BEGIN_DECLS

/**
 * CraftPortalPlayer:
 * @name: the player's name
 * @pos: feet position
 * @yaw: facing, degrees (0 looks towards -Z)
 * @health: hit points (20 is full)
 * @food: hunger (20 is full)
 * @mode: game mode
 * @op: an operator
 * @dead: on the death screen
 * @sleeping: in a bed
 *
 * One player in a #CraftPortalSnapshot.
 */
typedef struct
{
	gchar         *name;
	gdouble        pos[3];
	gdouble        yaw;
	gdouble        health;
	gdouble        food;
	CraftGameMode  mode;
	gboolean       op;
	gboolean       dead;
	gboolean       sleeping;
} CraftPortalPlayer;

/**
 * CraftPortalPlace:
 * @party: which party (never leaves the server)
 * @member: (nullable): the member this is, or %NULL for a marker
 * @label: (nullable): the marker's name
 * @here: a member is online (a marker always is)
 * @pos: where
 *
 * A party's member or marker in a #CraftPortalSnapshot (0.72): shown to
 * that party's signed-in members and nobody else.
 */
typedef struct
{
	guint     party;
	gchar    *member;
	gchar    *label;
	gboolean  here;
	gdouble   pos[3];
} CraftPortalPlace;

void
craft_portal_place_free(
	CraftPortalPlace *place
);

/**
 * CraftPortalPower:
 * @label: the network's wire (what players read)
 * @dc: it carries direct current
 * @voltage: its voltage (0: no source)
 * @supply: watts its sources and batteries gave
 * @demand: watts its loads asked for
 * @delivered: watts its loads and charging batteries got
 * @loss: watts lost in the wire
 * @current: amperes in the wire
 * @ampacity: amperes its weakest wire carries
 * @fault: (nullable): what is wrong with the whole network
 * @overloaded: over its ampacity
 * @conductors: wire blocks
 * @devices: machines, sources and loads on it
 * @pos: one of its wire blocks
 *
 * One local power network in a #CraftPortalSnapshot (0.36).
 */
typedef struct
{
	gchar    *label;
	gboolean  dc;
	gdouble   voltage;
	gdouble   supply;
	gdouble   demand;
	gdouble   delivered;
	gdouble   loss;
	gdouble   current;
	gdouble   ampacity;
	gchar    *fault;
	gboolean  overloaded;
	guint     conductors;
	guint     devices;
	gint      pos[3];
} CraftPortalPower;

void
craft_portal_power_free(
	CraftPortalPower *power
);

void
craft_portal_player_free(
	CraftPortalPlayer *player
);

/**
 * CraftPortalSnapshot:
 * @players: (element-type CraftPortalPlayer): who is online
 * @time: the level's time, ticks (24000 a day, 0 is 06:00)
 * @paused: the world is paused (single player)
 * @max_players: the player limit
 * @regions: tick regions
 * @chunks: loaded chunks
 * @tick_ms: how long the last tick took
 * @lagged_ticks: region ticks skipped because a region lagged
 * @spawn: the world spawn
 * @difficulty: the difficulty
 * @game_mode: the default game mode
 * @world_name: (nullable): the world's name
 * @generator: (nullable): the world generator
 * @seed: the world seed (shown to administrators only)
 * @border: the world border, blocks from 0
 * @power: (element-type CraftPortalPower): the loaded power networks (0.36)
 * @poles: utility poles
 * @spans: overhead wire spans between them
 *
 * What the global tick tells the portal a few times a second.
 */
typedef struct
{
	GPtrArray       *players;
	guint64          time;
	gboolean         paused;
	guint            max_players;
	guint            regions;
	guint            chunks;
	gdouble          tick_ms;
	guint64          lagged_ticks;
	gdouble          spawn[3];
	CraftDifficulty  difficulty;
	CraftGameMode    game_mode;
	gchar           *world_name;
	gchar           *generator;
	guint32          seed;
	gint             border;
	GPtrArray       *power;
	GPtrArray       *places;   /* (element-type CraftPortalPlace) parties (0.72) */
	guint            poles;
	guint            spans;
} CraftPortalSnapshot;

CraftPortalSnapshot *
craft_portal_snapshot_new(void);


void
craft_portal_snapshot_free(
	CraftPortalSnapshot *snapshot
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftPortalSnapshot, craft_portal_snapshot_free)

/**
 * CraftPortalCommandDone:
 * @output: (nullable): what the command answered; %NULL when it never ran
 *   (the server stopped first)
 * @user_data: the data given with the command
 *
 * Called on the server's global tick once a command from the portal ran.
 */
typedef void (*CraftPortalCommandDone) (const gchar *output,
                                        gpointer     user_data);

#define CRAFT_TYPE_PORTAL (craft_portal_get_type())
G_DECLARE_FINAL_TYPE(CraftPortal, craft_portal, CRAFT, PORTAL, GObject)

CraftPortal *
craft_portal_new(
	CraftServer          *server,
	CraftConfig          *config,
	CraftWeb             *web,
	CraftMap             *map,
	CraftPortalAccounts  *accounts,
	GError              **error
);

void
craft_portal_set_map_radius(
	CraftPortal *self,
	gint         radius
);

void
craft_portal_publish(
	CraftPortal         *self,
	CraftPortalSnapshot *snapshot
);

void
craft_portal_add_chat(
	CraftPortal *self,
	const gchar *text
);

void
craft_portal_forget_sessions(
	CraftPortal *self,
	const gchar *name
);

void
craft_portal_start(
	CraftPortal *self
);

void
craft_portal_shutdown(
	CraftPortal *self
);

G_END_DECLS

#endif /* CRAFT_PORTAL_PRIVATE_H */
