/* craft-control-private.h - what the parts of the control surface share
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_CONTROL_PRIVATE_H
#define CRAFT_CONTROL_PRIVATE_H

#include "craft-client-private.h"

#include <json-glib/json-glib.h>
#include <libregnum.h>

G_BEGIN_DECLS

/* what a job's step says */
typedef enum
{
	CRAFT_JOB_GOES_ON,
	CRAFT_JOB_DONE,
	CRAFT_JOB_FAILED       /* @why says why */
} CraftJobState;

typedef struct _CraftJob CraftJob;

typedef CraftJobState (*CraftJobStep)(CraftControl *self,
                                      CraftJob     *job,
                                      gdouble       dt);

/*
 * CraftWalk:
 *
 * On the way somewhere: the path through the blocks, and what stands in it.
 */
typedef struct
{
	gdouble  goal[3];
	gdouble  within;
	GArray  *path;         /* (nullable) gint triples: the cells still ahead */
	guint    at;
	gdouble  best;         /* the nearest it has been to the cell ahead */
	gdouble  stuck;        /* seconds without getting nearer */
	guint    replans;
	gboolean partial;      /* the path ends short of the goal */
	gboolean level;        /* the goal is a place on the map: its height does not matter */
	gdouble  knock;        /* seconds until a door is tried again */
	gint     top;          /* the highest a way was planned from (once `planned`) */
	gboolean planned;
} CraftWalk;

/*
 * CraftJob:
 *
 * Something that takes more than a frame.  One runs at a time: there is one
 * body.
 */
struct _CraftJob
{
	gchar          *name;
	LrgCommandCall *call;     /* (owned) (nullable): who waits for it */
	CraftJobStep    step;
	gdouble         limit;    /* seconds */
	gdouble         took;
	gchar          *why;      /* (owned) (nullable) */
	JsonObject     *extra;    /* (owned): what the job itself has to say */
	/* what was when it began, for what it changed */
	GHashTable     *had;      /* item id → count */
	guint64         said_from;
	gdouble         health;
	gdouble         health_seen; /* a frame ago */
	gdouble         from[3];
	/* the kinds' own */
	guint           phase;
	gdouble         timer;
	gint            cell[3];
	gint            wanted[3]; /* the cell meant, while another in front of it is dug */
	guint16         block;
	gboolean        any;      /* any block of @what will do */
	gboolean        leaves;   /* a furnace is filled and left to it (0.105) */
	gboolean        empties;  /* or emptied, whatever is done of it */
	gboolean        halves;   /* and gets half a stack of each (0.112) */
	gint            keeps;    /* throws all of it away but so many (0.112) */
	gboolean        vein;     /* and what hangs together with the last one, beyond the count (0.104) */
	gchar          *what;     /* (owned) (nullable) */
	guint           count;
	guint           done;
	guint           rv;       /* @cell is one of this camper's or car's, 0: the world's */
	guint           entity;
	guint           train;     /* a car of a train instead: 0 for none */
	guint           car;
	guint           tries;
	gboolean        tooled;    /* it had a pickaxe when it began */
	gboolean        closer;    /* has to be walked up to, near as it is */
	gboolean        straight;  /* a stair to it from where one stands, not over to it first (0.110) */
	gboolean        gathers;   /* the fight is over: what the dead left is picked up */
	gdouble         hunger;    /* the health lost to an empty stomach since it began */
	guint           sides;     /* how many of its four sides were gone to for a view of it */
	gdouble         number[4];
	gdouble         piece;     /* a furnace: seconds one of what it makes takes (0.112) */
	gint            step_to[3]; /* a tunnel's step under way: onto this cell */
	gdouble         stepping;  /* seconds left for it, 0: none is under way */
	gboolean        sinks;     /* the block under its feet is going (0.103), */
	gint            sink[3];   /* that block */
	guint           lowered;   /* blocks it dug away under its own feet, to get down from a height (0.103) */
	gdouble         was[2];    /* a drive: where it last had got two blocks further (0.121) */
	gdouble         stands;    /* a fight: seconds spent waiting for one that no way leads to */
	gdouble         breaks_at; /* a fight: with this much health or less it is left (0.106) */
	CraftWalk       walk;
	CraftJobStep    then;      /* (nullable): what it was asked for, once the item for it is in the hand */
	guint           then_phase;
	guint           then_tries;
	gboolean        then_midway; /* it had begun, and only fetches a tool */
	CraftJobStep    fetches;     /* (nullable) the step that fetches it */
	gboolean        then_failed; /* a tool could not be fetched: not tried again */
	guint16         block_then;
	gchar          *then_what; /* (owned) (nullable) */
};

struct _CraftControl
{
	CraftClient        *client;    /* (unowned) */
	LrgCommandRegistry *registry;
	LrgControlServer   *server;
	CraftJob           *job;       /* (owned) (nullable) */
	GPtrArray          *said;      /* (element-type utf8): the chat, newest last */
	guint64             said_n;    /* how many lines ever */
	gchar              *shot;      /* (owned) (nullable): a picture to take when this frame is drawn */
	LrgCommandCall     *shot_call;
	gboolean            blind;     /* the world is not drawn, but for a picture */
	guint               looks;     /* frames it is drawn before the picture is taken */
	guint               wheel;     /* frames the wheel's turn still has */
	guint64             frames;
	struct _CraftBrain *brain;     /* (owned) (nullable): plays by itself (craft-brain.c) */
};

/* the kinds of creatures that attack, as patterns; %NULL ends it (craft-brain.c) */
extern const gchar *const craft_control_foes[];

gboolean    craft_control_is_foe       (const CraftClientEntity *e);
gboolean    craft_control_sees         (CraftClient             *c,
                                        const CraftClientEntity *e);

/* craft-control-sense.c */
JsonObject *craft_control_state        (CraftControl  *self,
                                        gdouble        radius);
JsonObject *craft_control_screen       (CraftControl  *self);
const gchar *craft_control_window_kind (CraftClient   *c);
gboolean    craft_control_only_rubble  (const gchar   *line,
                                        const gchar   *wanted);
gint        craft_control_count        (CraftControl  *self,
                                        const gchar   *item);
JsonArray  *craft_control_find         (CraftControl  *self,
                                        const gchar   *what,
                                        gint           radius,
                                        guint          most);
JsonObject *craft_control_recipes      (CraftControl  *self,
                                        const gchar   *item);
gboolean    craft_control_nearest      (CraftControl  *self,
                                        const gchar   *what,
                                        gint           radius,
                                        gboolean       open,
                                        gint          *cell);
/* craft-control-acts.c */
void        craft_control_look_at      (CraftClient   *c,
                                        const gdouble *at);
void        craft_control_action       (CraftClient   *c,
                                        CraftKey       key,
                                        gdouble        seconds);
CraftJobState craft_control_walk       (CraftControl  *self,
                                        CraftWalk     *w,
                                        gdouble        dt,
                                        gchar        **why);
void        craft_control_walk_to      (CraftWalk     *w,
                                        gdouble        x,
                                        gdouble        y,
                                        gdouble        z,
                                        gdouble        within);
void        craft_control_walk_clear   (CraftWalk     *w);
gboolean    craft_control_walk_plan    (CraftControl  *self,
                                        CraftWalk     *w);
CraftJobState craft_control_step_walk  (CraftControl  *self,
                                        CraftJob      *job,
                                        gdouble        dt);
gboolean    craft_control_free_spot    (CraftClient   *c,
                                        guint          nth,
                                        gint          *cell);
gboolean    craft_control_room_for     (CraftClient   *c,
                                        guint16        id,
                                        guint         *nth,
                                        gint          *cell);
void        craft_control_add_acts     (CraftControl  *self);
gboolean    craft_control_drop_ahead   (CraftClient   *c,
                                        const gdouble *goal);
gboolean    craft_control_may_sink     (CraftClient   *c,
                                        gint          *on);
gboolean    craft_brain_shut_in        (CraftClient   *c);
gboolean    craft_control_keeps        (CraftClient   *c,
                                        guint16        id);
gdouble     craft_control_open_road    (CraftClient   *c,
                                        const gdouble *from,
                                        gdouble        yaw,
                                        gdouble        most);
gboolean    craft_control_dry_way      (CraftClient   *c,
                                        const gint    *to);
guint       craft_control_best_stair   (CraftClient   *c);
gboolean    craft_control_dry_above    (CraftClient   *c,
                                        gint           x,
                                        gint           y,
                                        gint           z);
gboolean    craft_control_pillars      (CraftClient   *c);
gboolean    craft_control_hemmed       (CraftClient   *c);
gboolean    craft_control_opens        (CraftClient   *c,
                                        gint           x,
                                        gint           y,
                                        gint           z);
/* craft-brain.c */
typedef struct _CraftBrain CraftBrain;
CraftBrain *craft_brain_new            (CraftControl  *control);
void        craft_brain_free           (CraftBrain    *b);
void        craft_brain_frame          (CraftBrain    *b);
void        craft_brain_set_judge      (CraftBrain    *b,
                                        CraftJudge    *judge);
gboolean    craft_brain_deep_down      (CraftClient   *c);
gboolean    craft_brain_sound_ground   (CraftClient   *c,
                                        gint           x,
                                        gint           y,
                                        gint           z);
/* craft-control.c */
CraftJob   *craft_control_begin        (CraftControl   *self,
                                        const gchar    *name,
                                        LrgCommandCall *call,
                                        CraftJobStep    step,
                                        gdouble         limit);
void        craft_control_drop         (CraftControl   *self,
                                        const gchar    *why);
LrgCommand *craft_control_tool         (CraftControl    *self,
                                        const gchar     *name,
                                        const gchar     *description,
                                        LrgCommandFlags  flags,
                                        LrgCommandHandler func);
gboolean    craft_control_playing      (CraftControl   *self,
                                        LrgCommandCall *call);

G_END_DECLS

#endif /* CRAFT_CONTROL_PRIVATE_H */
