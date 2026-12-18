/* lc-server-private.h - the server's internals shared by its source files
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Ownership and threads (docs/architecture/threading.org):
 *
 *   - The *global tick* thread owns LcServer's fields, the session table,
 *     the region list and the section map.  It runs between region ticks
 *     only: while it works no region ticks.
 *   - During the parallel phase each LcTickRegion is ticked by exactly one
 *     pool thread, which owns that region's world shard, its sessions and
 *     their per-session state.  Regions never touch each other.
 *   - Worker threads (chunk load/generate, region-file writes) see only
 *     chunk objects nobody else holds, the generator (pure) and the region
 *     store (internally locked); they report through `loaded` (an async
 *     queue) and `pending` (a mutex-guarded set).
 *   - Connections are thread safe by contract.
 */

#ifndef LC_SERVER_PRIVATE_H
#define LC_SERVER_PRIVATE_H

#include "librecraft.h"

G_BEGIN_DECLS

typedef struct _LcSession    LcSession;
typedef struct _LcTickRegion LcTickRegion;

/*
 * LcSession:
 *
 * One player in the world.  Created by the global tick when a HELLO is
 * accepted, then owned by its region's thread during region ticks.
 */
struct _LcSession
{
	guint          id;
	LcConnection  *conn;          /* (owned) */
	gchar         *name;          /* (owned) */
	LcGameMode     mode;
	gboolean       op;

	gdouble        pos[3];        /* feet */
	gdouble        yaw;
	gdouble        pitch;
	gboolean       on_ground;
	gboolean       moved;         /* since the last broadcast */

	GHashTable    *sent;          /* chunk key set the client holds */
	GArray        *wanted;        /* (element-type gint64) chunk keys in view, nearest first */
	LcChunkPos     wanted_center; /* the chunk @wanted was computed around */
	gboolean       wanted_valid;
	GHashTable    *visible;       /* session id set the client was told about */

	gint64         rate_window;   /* start of the current second (monotonic us) */
	guint          rate_count;    /* packets in it */
	gint64         last_heard;    /* monotonic us of the last packet */

	gchar         *kick;          /* (nullable) set by a region: drop with this reason */
	LcTickRegion  *region;        /* (unowned) the region that ticks this player */
};

/*
 * LcTickRegion:
 *
 * A connected group of sections ticked together on one thread.  Its world
 * shard holds exactly the loaded chunks of its sections.
 */
struct _LcTickRegion
{
	guint          id;
	LrgVoxelWorld *world;         /* (owned) the shard */
	GHashTable    *sections;      /* section key set */
	GPtrArray     *sessions;      /* (element-type LcSession) unowned */
	gboolean       claimed;       /* scratch for regrouping */
	gint64         tick_us;       /* duration of its last tick */
	guint          chunk_sends;   /* sends this tick (budget) */
};

/*
 * ChunkResult:
 *
 * A worker's answer to a chunk request: a chunk nobody else holds yet.
 */
typedef struct
{
	gint64         key;
	LrgVoxelChunk *chunk;         /* (owned) */
	gboolean       from_disk;     /* loaded (modified once) rather than generated */
} ChunkResult;

/*
 * ChatLine:
 *
 * Chat and commands cross regions through the global tick.
 */
typedef struct
{
	guint  session_id;           /* 0: the console */
	gchar *text;
} ChatLine;

struct _LcServer
{
	GObject                 parent_instance;

	/* fixed after start (any thread may read) */
	LcConfig               *config;       /* (owned) */
	gchar                  *world_dir;    /* (owned) */
	LrgVoxelBlockRegistry  *registry;     /* (owned) shared read-only by every shard */
	LcWorldGenerator       *generator;    /* (owned) pure, thread safe */
	LrgVoxelRegionStore    *store;        /* (owned) internally locked */
	gint                    section_size; /* chunks */
	gint                    merge_radius; /* sections */
	gint                    view_h;       /* chunks */
	gint                    view_v;       /* chunks */
	guint                   chunk_sends_per_tick;
	gint64                  unload_delay_us;
	guint                   tick_rate;
	guint                   max_players;
	gsize                   compress_threshold;
	guint                   max_packets_per_second;
	gint64                  timeout_us;
	gboolean                single_threaded;
	gboolean                profile;
	guint16                 port;
	gchar                  *owner;        /* (nullable) single-player owner, always an operator */

	/* owned by the global tick thread */
	LcLevelInfo            *level;        /* (owned) guarded by level_lock for readers */
	GMutex                  level_lock;
	GPtrArray              *regions;      /* (element-type LcTickRegion) owned */
	GHashTable             *section_owner;/* section key → LcTickRegion */
	GHashTable             *section_seen; /* section key → monotonic us last wanted */
	GHashTable             *sessions;     /* id → LcSession, owned */
	GPtrArray              *handshakes;   /* (element-type LcConnection) awaiting HELLO */
	GHashTable             *handshake_started; /* LcConnection → monotonic us */
	guint                   next_session_id;
	guint                   next_region_id;
	gint64                  last_autosave;
	guint64                 ticks;
	gint                    lock_fd;

	/* cross-thread */
	GAsyncQueue            *incoming;     /* (element-type LcConnection) new connections */
	GAsyncQueue            *loaded;       /* (element-type ChunkResult) */
	GAsyncQueue            *chat;         /* (element-type ChatLine) */
	GMutex                  pending_lock;
	GHashTable             *pending;      /* chunk key set requested from workers */
	GThreadPool            *tick_pool;
	GThreadPool            *gen_pool;
	GThreadPool            *io_pool;
	GMutex                  barrier_lock;
	GCond                   barrier_cond;
	guint                   barrier_left;
	GMutex                  stats_lock;
	LcServerStats           stats;

	GThread                *tick_thread;
	gint                    running;      /* atomic */
	gchar                  *stop_reason;

	GMainContext           *net_context;
	GMainLoop              *net_loop;
	GThread                *net_thread;
	GSocketService         *service;
};

/* sections and keys */
gint64       lc_server_section_key        (gint            sx,
                                           gint            sz);
void         lc_server_section_unpack     (gint64          key,
                                           gint           *sx,
                                           gint           *sz);
gint64       lc_server_section_of_chunk   (LcServer       *self,
                                           gint            cx,
                                           gint            cz);

/* sessions (lc-session.c) */
LcSession   *lc_session_new               (guint           id,
                                           LcConnection   *conn,
                                           const gchar    *name);
void         lc_session_free              (LcSession      *session);
void         lc_session_send              (LcSession      *session,
                                           LcPacket       *packet);
gboolean     lc_session_load              (LcSession      *session,
                                           const gchar    *world_dir);
void         lc_session_save              (LcSession      *session,
                                           const gchar    *world_dir);

/* region ticks (lc-tick-region.c) */
LcTickRegion *lc_tick_region_new          (guint                  id,
                                           LrgVoxelBlockRegistry *registry);
void         lc_tick_region_free          (LcTickRegion   *region);
void         lc_tick_region_tick          (LcServer       *self,
                                           LcTickRegion   *region);
void         lc_server_request_chunk      (LcServer       *self,
                                           gint64          key);

G_END_DECLS

#endif /* LC_SERVER_PRIVATE_H */
