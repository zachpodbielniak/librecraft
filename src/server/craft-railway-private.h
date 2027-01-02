/* craft-railway-private.h - railways (0.48): the network and its trains,
 * shared by craft-railway.c (track, lineside blocks, saving, commands)
 * and craft-train.c (trains: running, driving, schedules, riders)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Threads: everything here is the railway's, under its one recursive
 * lock.  The global tick moves trains and settles signals; regions read
 * and write under the lock for their players (riding, driving, laying
 * track), their stations (loading) and their masts (power).  Nothing is
 * held across a call into another subsystem that takes its own lock in
 * the other order: the railway's lock is always the inner one.
 */

#ifndef CRAFT_RAILWAY_PRIVATE_H
#define CRAFT_RAILWAY_PRIVATE_H

#include "craft-server-private.h"

G_BEGIN_DECLS

#define RAIL_MAX_NODES     (65536u)
#define RAIL_MAX_SEGMENTS  (65536u)
#define RAIL_MAX_TRAINS    (1024u)
#define RAIL_MAX_CARS      (32u)
#define RAIL_MAX_STOPS     (16u)
#define RAIL_MAX_SEATS     (8u)
#define RAIL_SEND_RANGE    (384.0)
#define CRAFT_RAIL_TELL_RANGE (1024.0)   /* on an endless line, how far around them players know the track */
#define CRAFT_RAIL_TELL_STEP  (128.0)    /* … and how far they go before being told again */

/* one end of a piece of track where it meets a node */
typedef struct
{
	guint  seg;
	guint8 end;          /* 0: the piece's start, 1: its end */
} RailEnd;

/*
 * A node: where pieces of track meet.  It has a heading (dir, x and z),
 * and two sides: side 1 leaves along +dir, side 0 along -dir.  A train
 * arriving through one side leaves through the other.  A side holds up to
 * two pieces: two make a set of points, and `points` says which one is
 * set.  A signal protects leaving through a side.
 */
typedef struct
{
	guint    id;
	gdouble  pos[3];
	gdouble  dir[2];
	RailEnd  ends[2][2];
	guint8   n[2];
	guint8   points[2];
	gint64   signal[2];  /* the protecting signal block's key, 0: none */
	guint8   aspect[2];  /* 0 red, 1 green */
} RailNode;

typedef struct
{
	guint          id;
	guint          node[2];   /* at its start, at its end */
	guint8         side[2];   /* the side of each node it hangs on */
	CraftRailGeom  geom;
	gboolean       electrified;
	gint64         mast;      /* the nearest mast feeding it, 0: none */
	gint64         line;      /* (0.75) the world's own: a piece of the endless line, -1 of a city's; 0: laid by hand */
} RailSegment;

typedef struct
{
	gint64   key;
	gint     pos[3];
	gchar   *name;
	guint    seg;
	gdouble  s;
	guint    mode;           /* RailStationMode */
} RailStation;

typedef enum
{
	RAIL_STATION_NONE,
	RAIL_STATION_LOAD,
	RAIL_STATION_UNLOAD,
	RAIL_STATION_BOTH
} RailStationMode;

typedef struct
{
	gint64   key;
	gint     pos[3];
	gdouble  want;            /* W asked of it by the trains it feeds this tick */
	gdouble  asked;           /* what it asked its network for (the last tick) */
	gdouble  given;           /* what the network gave it */
	gdouble  ratio;           /* given / asked, 1 when nothing was asked */
	guint64  settled;         /* the railway tick it last settled */
} RailMast;

typedef struct
{
	gint64   key;
	gint     pos[3];
	guint8   facing;          /* 0 north, 1 east, 2 south, 3 west */
	guint    node;            /* the node it protects */
	guint8   side;            /* leaving that node by this side */
} RailSignal;

/* a stop in a train's schedule */
typedef struct
{
	gchar *station;
	gint   wait;              /* seconds, or RAIL_WAIT_FULL / RAIL_WAIT_EMPTY */
} RailStop;

/* what a car found along the line needs (0.76, craft-train-sites.c) */
#define RAIL_BROKEN_WHEELS   (1u << 0)
#define RAIL_BROKEN_BRAKES   (1u << 1)
#define RAIL_BROKEN_COUPLING (1u << 2)
#define RAIL_BROKEN_MOTOR    (1u << 3)
#define RAIL_BROKEN_ALL      (0xfu)
#define RAIL_SITE_TOUCH      (24.0)    /* blocks: someone has been at it */

#define RAIL_WAIT_FULL  (-1)
#define RAIL_WAIT_EMPTY (-2)

typedef struct
{
	guint16          kind;     /* its CraftRollingStock number */
	gboolean         flipped;  /* it faces the train's back */
	gdouble          fuel;     /* mB (fuel), seconds of fire (steam), kJ (battery) */
	gchar           *fuel_name;/* (nullable) what the tank or fire holds: "diesel", "coal" */
	gdouble          water;    /* mB (steam) */
	CraftInventory  *cargo;    /* (owned) (nullable) */
	gchar           *fluid;    /* (nullable) what its tank holds */
	gdouble          fluid_mb;
	guint            riders[RAIL_MAX_SEATS]; /* session ids, 0: free */
	guint64         room;       /* a livable car's room, by lasting id; 0: none yet (0.74) */
	guint           broken;     /* RAIL_BROKEN_*: what is to be mended before it moves (0.76) */
	guint32         fit;        /* what it is fitted with, two bits a kind (0.76, craft-train-fit.c) */
	gdouble         hurt;       /* 0 to 100: what the horde has done to it (0.76, craft-train-horde.c) */
} TrainCar;

/* a piece of track a train covers: dir +1 runs start to end going forwards */
typedef struct
{
	guint  seg;
	gint8  dir;
} PathStep;

typedef struct
{
	guint      id;
	gchar     *owner;       /* (nullable) who set it down */
	gint64     site;        /* (0.76) the hidden stop it stands at, still nobody's; 0: none */
	gboolean   touched;     /* (0.76) someone has been at it */
	guint      party;       /* (0.76) its owner's party where trains are bases, 0: none */
	GArray    *cars;        /* (element-type TrainCar) front first */
	GArray    *path;        /* (element-type PathStep) front first */
	gdouble    front_u;     /* blocks along path[0], from where forwards enters it */
	gdouble    speed;       /* blocks a second, never negative */
	gint8      moving;      /* +1 the front leads, -1 the back leads */
	gdouble    throttle;    /* 0..1 */
	gdouble    brake;       /* 0..1 */
	gint8      reverser;    /* +1 forwards, -1 backwards */
	gboolean   horn;
	gboolean   ordered;     /* (0.128) set going by a command: nobody need be on it */
	gdouble    alone;       /* (0.128) seconds since anybody was on it */
	guint8     lights;      /* (0.127) CraftTrainLights that are on */
	gboolean   derailed;
	gboolean   held;        /* a red signal or a buffer holds it: emergency brake */
	gboolean   at_signal;   /* (0.97) it is the signal, not the end of the track */
	gboolean   end_told;    /* (0.97) its riders know what is wrong with the track ahead */
	gdouble    power;       /* 0..1: the line's supply or the battery, last tick */
	/* the schedule (automatic running) */
	GPtrArray *stops;       /* (element-type RailStop) */
	guint      stop;        /* the stop it heads for */
	gboolean   automatic;
	gint64     at_station;  /* the station it stands at, 0: none */
	gdouble    waited;      /* seconds stood there */
	gdouble    to_go;       /* blocks to its stop along the route, < 0: no route */
	gchar     *status;      /* (owned) what it is doing, for riders and the portal */
	guint64    tick;
} Train;

struct _CraftRailway
{
	GHashTable             *restocked;    /* (owned) (nullable) train id → the time its toolbox was last seen to (0.124) */
	GHashTable             *missing_cars; /* (nullable) name → how many: saved cars nothing here is (a mod gone, 0.81) */
	GRecMutex                lock;
	CraftRollingStockTable  *stock;     /* (owned) */
	GHashTable              *nodes;     /* id → RailNode (owned) */
	GHashTable              *segments;  /* id → RailSegment (owned) */
	GHashTable              *stations;  /* key → RailStation (owned) */
	GHashTable              *masts;     /* key → RailMast (owned) */
	GHashTable              *signals;   /* key → RailSignal (owned) */
	GHashTable              *towers;    /* key → key: water towers */
	GHashTable              *levers;    /* key → key: points levers */
	GHashTable              *trains;    /* id → Train (owned) */
	guint                    next_node;
	guint                    next_seg;
	guint                    next_train;
	gboolean                 dirty;     /* the track changed: everyone is told */
	GHashTable              *city_refused;  /* (0.56) gint64 piece keys a city line could not be laid on (this run) */
	/* the endless line (0.75, craft-railway-line.c) */
	GHashTable              *way_left;      /* (owned) (nullable) gint64 piece key → blocks in its way and gaps in its bed when last looked at (0.97) */
	guint64                  way_told;      /* the tick somebody was last told how many are left */
	GHashTable              *line_laid;     /* (owned) (nullable) gint64 piece key → how many pieces of track carry it */
	GHashTable              *line_opened;   /* (owned) (nullable) gint64 piece keys that were blocked and are clear now (saved) */
	guint64       clear_told;  /* (0.97) the tick "the line is clear" was said: a gap may be two pieces */
	GHashTable              *line_stops;    /* (owned) (nullable) the stops whose lineside blocks are on record (this run) */
	GArray                  *touched;       /* (owned) (nullable) (element-type CraftRailGeom) track laid or taken up since everyone was told */
	gboolean                 signals_dirty;
	gboolean                 power_dirty; /* masts or track changed: feeds again */
	guint64                  ticks;
	CraftTrainHorde         *horde;         /* (owned) what follows the trains (0.76, craft-train-horde.c) */
	GHashTable              *found;         /* (owned) (nullable) gint64 keys of hidden stock already set down (0.76, craft-train-sites.c) */
	GHashTable              *sites;         /* (owned) (nullable) hidden stops somebody worked at: SiteState by key (0.76) */
	GPtrArray               *bases;         /* (owned) (nullable) who lives on which train (0.76, craft-train-base.c) */
	guint64                  room_pass;     /* passes of craft_car_rooms_global_tick (0.74) */
};

/* craft-railway.c, for craft-train.c */
RailNode    *craft_rail_node              (CraftRailway   *rail,
                                           guint           id);
RailSegment *craft_rail_segment           (CraftRailway   *rail,
                                           guint           id);
gboolean     craft_rail_next              (CraftRailway   *rail,
                                           guint           seg,
                                           gint8           dir,
                                           gboolean        forwards,
                                           PathStep       *out);
guint        craft_rail_exit_node         (CraftRailway   *rail,
                                           const PathStep *step,
                                           guint8         *side);
void         craft_rail_point_at          (CraftRailway   *rail,
                                           const PathStep *step,
                                           gdouble         u,
                                           gdouble        *pos,
                                           gdouble        *heading);
gboolean     craft_rail_nearest           (CraftRailway   *rail,
                                           const gdouble  *p,
                                           gdouble         within,
                                           guint          *seg,
                                           gdouble        *s,
                                           gdouble        *dist);
RailStation *craft_rail_station_named     (CraftRailway   *rail,
                                           const gchar    *name);
RailMast    *craft_rail_mast_for          (CraftRailway   *rail,
                                           const gdouble  *p);
void         craft_railway_quoted         (GString        *out,
                                           const gchar    *text);
void         craft_rail_tell              (CraftSession   *s,
                                           const gchar    *format,
                                           ...) G_GNUC_PRINTF(2, 3);

RailNode    *craft_rail_node_new          (CraftRailway   *rail,
                                           const gdouble  *pos,
                                           const gdouble  *dir);
RailSegment *craft_rail_segment_new       (CraftRailway        *rail,
                                           const CraftRailGeom *geom,
                                           RailNode            *a,
                                           guint8               sa,
                                           RailNode            *b,
                                           guint8               sb);
void         craft_rail_segment_remove    (CraftRailway   *rail,
                                           guint           id);
gboolean     craft_rail_segment_occupied  (CraftRailway   *rail,
                                           guint           seg);
guint8       craft_rail_arrival_side      (const RailNode *n,
                                           const gdouble  *h);
void         craft_rail_anchor_station    (CraftRailway   *rail,
                                           RailStation    *st);
CraftTickRegion *craft_rail_cell_region   (CraftServer     *self,
                                           CraftTickRegion *hint,
                                           gint             x,
                                           gint             y,
                                           gint             z);

/* craft-railway-line.c (0.75) */
gboolean     craft_rail_line_active       (CraftServer    *self);
void         craft_rail_line_tick         (CraftServer    *self,
                                           CraftRailway   *rail);
void         craft_rail_line_clear        (CraftRailway   *rail);
void         craft_rail_line_save         (CraftRailway   *rail,
                                           GString        *out);
void         craft_rail_line_load         (CraftRailway   *rail,
                                           YamlSequence   *opened);
void         craft_rail_line_lay_near     (CraftServer    *self,
                                           CraftRailway   *rail,
                                           gint            x,
                                           gint            z);
/* craft-train-sites.c (0.76) */
void         craft_train_sites_tick       (CraftServer    *self,
                                           CraftRailway   *rail);
void         craft_train_sites_clear      (CraftRailway   *rail);
void         craft_train_sites_load_locks (CraftRailway   *rail,
                                           YamlSequence   *list);
void         craft_train_sites_save       (CraftRailway   *rail,
                                           GString        *out);
void         craft_train_sites_load       (CraftRailway   *rail,
                                           YamlSequence   *list);
gboolean     craft_train_sites_wants      (CraftRailway            *rail,
                                           const gdouble           *pos,
                                           const gchar             *item);
void         craft_train_repair           (CraftServer             *self,
                                           CraftTickRegion         *region,
                                           CraftSession            *s,
                                           Train                   *t,
                                           TrainCar                *car,
                                           const CraftRollingStock *rs,
                                           gboolean                 wrench);
/* a hidden stop a party has heard of (0.76, craft-train-leads.c) */
typedef struct
{
	gint x;
	gint z;
} CraftTrainLead;

/* a party's home on the line (0.76, craft-train-base.c) */
typedef struct
{
	gchar   *who;        /* (owned) the founder, lower case */
	guint64  room;       /* its car's room; 0: not made yet */
	gboolean bare;       /* just founded: what the mode puts into its car is yet to come (0.119) */
	gint     row;        /* its row of the line, from the one through spawn */
	gdouble  chase;      /* 0 to 100: how close the horde is (craft-train-horde.c) */
	gboolean here;       /* it has arrived */
	guint    waves;      /* crowds that came since */
	guint    next_wave;  /* seconds to the next */
	GArray  *leads;      /* (owned) (element-type CraftTrainLead) */
	gboolean leads_new;  /* the party is to be told */
	gint     hint_x;     /* the stop somebody is at, and for how long */
	guint    hint_seconds;
} TrainBase;

TrainBase   *craft_train_base_of          (CraftServer    *self,
                                           CraftRailway   *rail,
                                           CraftSession   *s);
Train       *craft_train_base_train       (CraftRailway   *rail,
                                           TrainBase      *b,
                                           guint          *index);
gboolean     craft_train_sites_rolling    (CraftServer    *self,
                                          CraftRailway   *rail,
                                          gint            x,
                                          gint            z);
gboolean     craft_train_sites_open       (CraftServer    *self,
                                           CraftSession   *s);
/* craft-train-leads.c (0.76) */
GArray      *craft_train_leads_new        (void);
void         craft_train_leads_second     (CraftServer    *self,
                                           CraftRailway   *rail,
                                           TrainBase      *b);
/* craft-train-horde.c (0.76) */
CraftTrainHorde *craft_train_horde_new    (void);
void         craft_train_horde_free       (CraftTrainHorde *h);
void         craft_train_horde_mend       (CraftServer             *self,
                                           CraftTickRegion         *region,
                                           CraftSession            *s,
                                           TrainCar                *car,
                                           const CraftRollingStock *rs);
/* craft-train-fit.c (0.76) */
gboolean     craft_train_fit_set          (TrainCar       *car,
                                           const gchar    *part,
                                           guint           level);
guint        craft_train_fit_level        (const TrainCar *car,
                                           guint           fit);
void         craft_train_fitted           (const CraftRollingStock *rs,
                                           const TrainCar          *car,
                                           CraftRollingStock       *out);
gchar       *craft_train_fit_describe     (const TrainCar *car);
gboolean     craft_train_fit_part         (CraftServer        *self,
                                           CraftTickRegion    *region,
                                           CraftSession       *s,
                                           Train              *t,
                                           guint               index,
                                           const CraftItemDef *def);
void         craft_train_fit_strip        (CraftServer     *self,
                                           CraftTickRegion *region,
                                           CraftSession    *s,
                                           TrainCar        *car);
/* craft-train-base.c (0.76) */
gboolean     craft_train_base_active      (CraftServer    *self);
void         craft_train_base_clear       (CraftRailway   *rail);
void         craft_train_base_save        (CraftRailway   *rail,
                                           GString        *out);
void         craft_train_base_load        (CraftRailway   *rail,
                                           YamlSequence   *list);
gchar       *craft_rail_line_advice       (CraftServer    *self,
                                           CraftRailway   *rail,
                                           const gdouble  *pos);
gchar       *craft_rail_line_blocked      (CraftServer    *self,
                                           CraftRailway   *rail,
                                           const gdouble  *pos);
void         craft_rail_touched           (CraftRailway        *rail,
                                           const CraftRailGeom *geom);
gboolean     craft_rail_geom_within       (const CraftRailGeom *geom,
                                           const gdouble       *at,
                                           gdouble              range);

/* craft-car-room.c (0.74) */

/* craft-train.c, for craft-railway.c */
void         craft_train_free             (gpointer        data);
Train       *craft_train_place            (CraftServer    *self,
                                           CraftRailway   *rail,
                                           guint16         kind,
                                           guint           seg,
                                           gdouble         s,
                                           gint8           facing,
                                           const gchar    *owner,
                                           gboolean        creative,
                                           gchar         **why);
void         craft_train_car_clear        (TrainCar       *car);
gdouble      craft_train_length           (CraftRailway   *rail,
                                           Train          *t);
void         craft_train_car_pose         (CraftRailway   *rail,
                                           Train          *t,
                                           guint           index,
                                           gdouble        *pos,
                                           gdouble        *yaw);
gboolean     craft_train_on_segment       (Train          *t,
                                           guint           seg);
void         craft_train_save             (CraftServer    *self,
                                           CraftRailway   *rail,
                                           Train          *t,
                                           GString        *out);
Train       *craft_train_load             (CraftServer    *self,
                                           CraftRailway   *rail,
                                           YamlMapping    *m);
gchar       *craft_train_describe         (CraftServer    *self,
                                           CraftRailway   *rail,
                                           Train          *t);
void         craft_train_tick_all         (CraftServer    *self,
                                           CraftRailway   *rail);
gboolean     craft_railway_behind         (CraftServer    *self,
                                           Train          *t,
                                           gdouble         gap,
                                           guint          *seg,
                                           gdouble        *s,
                                           gint8          *facing);

G_END_DECLS

#endif /* CRAFT_RAILWAY_PRIVATE_H */
