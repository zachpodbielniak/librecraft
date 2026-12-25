/* craft-client-photo.h - photo mode's internals, shared by its source files
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *   craft-client-photo.c        the camera, where it may go, the controls and
 *                               their panel, entering and leaving
 *   craft-client-photo-shot.c   the lens and the look, pictures of any size,
 *                               writing them
 *   craft-client-photo-trace.c  the ray traced picture
 *
 * Private: the client's own files and its tests.  Everything here is the
 * main thread's; the two kinds of worker threads (a file being written, a
 * picture being traced) have only what was handed to them.
 */

#ifndef CRAFT_CLIENT_PHOTO_H
#define CRAFT_CLIENT_PHOTO_H

#include "craft-client-private.h"

G_BEGIN_DECLS

/* half the width of the camera: what it keeps from a wall */
#define CRAFT_PHOTO_RADIUS (0.15)
/* how much more a lens blurs than one in a world where a block is a metre:
 * true to scale nobody would see it */
#define CRAFT_PHOTO_BLUR (16.0f)

/* the controls, from the top of the panel down */
typedef enum
{
	CRAFT_PHOTO_ROW_TAKE,
	CRAFT_PHOTO_ROW_SIZE,
	CRAFT_PHOTO_ROW_ZOOM,
	CRAFT_PHOTO_ROW_ROLL,
	CRAFT_PHOTO_ROW_LENS,
	CRAFT_PHOTO_ROW_FOCUS,
	CRAFT_PHOTO_ROW_HOUR,
	CRAFT_PHOTO_ROW_LOOK,
	CRAFT_PHOTO_ROW_EXPOSURE,
	CRAFT_PHOTO_ROW_LINES,
	CRAFT_PHOTO_ROW_PLAYER,
	CRAFT_PHOTO_ROW_WORLD,
	CRAFT_PHOTO_ROW_TRACE,
	CRAFT_PHOTO_ROW_RESET,
	CRAFT_PHOTO_ROW_LEAVE,
	CRAFT_PHOTO_N_ROWS
} CraftPhotoRow;

struct _CraftClientPhoto
{
	/* the camera */
	gdouble           pos[3];
	gdouble           yaw;          /* degrees, as the player's */
	gdouble           pitch;
	gdouble           roll;
	gdouble           fov;          /* degrees from top to bottom of the picture */
	gdouble           speed;        /* blocks a second */
	gdouble           anchor[3];    /* the player's eye last frame: the camera rides along */

	/* the picture */
	gfloat            aperture;     /* f-number; 0: everything sharp */
	gdouble           focus;        /* blocks */
	gboolean          focus_auto;   /* on what is in the middle */
	gdouble           hour;         /* of the sky; below 0: the world's */
	LrgPhotoGrid      lines;
	LrgPhotoLook     *look;         /* (owned) */
	gboolean          show_player;
	gboolean          freeze;       /* stop the world, where it can be */

	/* the controls */
	gboolean          panel;
	gboolean          pointer;      /* the mouse is on the panel, not turning the camera */
	guint             row;
	gchar            *notice;       /* (owned) (nullable) what became of the last picture */
	gdouble           notice_until; /* GetTime() */
	gdouble           flash;        /* seconds of the shutter's blink left */
	gdouble           held;         /* seconds an arrow key has been down */
	gboolean          fresh;        /* opened this frame: its key is still down */
	gboolean          directed;     /* a cutscene has the camera: no panel, no controls (0.89) */

	/* what must not change under it */
	gdouble           health;
	guint             vehicle;
	guint             train;
	CraftDimension    where;

	/* the chain (craft-client-photo-shot.c) */
	LrgPostProcessor *post;         /* (owned) (nullable) */
	LrgDepthOfField  *dof;          /* (borrowed from post) */
	LrgColorGrade    *grade;        /* (borrowed from post) */
	LrgFxaa          *smooth;       /* (borrowed from post) */
	LrgBloom         *bloom;        /* (borrowed from post) (nullable) */
	guint             bloom_steps;
	Shader            finish;       /* vignette and grain in the window; id 0: none */
	gboolean          finish_tried;
	guint             fbo;          /* the target with a depth that can be read, for the lens */
	guint             fbo_color;
	guint             fbo_depth;
	gint              fbo_size[2];
	gfloat            projection[16]; /* of the whole picture */
	gdouble           part[4];      /* left, right, bottom, top of what is drawn now, of the whole's -1 .. 1 */
	gboolean          wanted;       /* a picture is taken with the next frame */
	gchar            *wanted_file;  /* (owned) (nullable) where to; NULL: the usual folder */
	guint             taken;        /* a texture waiting to be read; 0: none */
	gint              taken_size[2];
	guint             taken_age;    /* frames */
	gchar            *taken_file;   /* (owned) (nullable) */
	LrgPhotoLook     *taken_finish; /* (owned) (nullable) the look at that moment */
	gint              most;         /* the largest side a target may have; 0: ask the card (tests) */
	guint             tiles;        /* parts the last picture was drawn in (tests) */
};

/* craft-client-photo.c */
void     craft_client_photo_say          (CraftClient     *self,
                                          const gchar     *text);
void     craft_client_photo_aspect       (CraftClient     *self,
                                          gint            *width,
                                          gint            *height);
void     craft_client_photo_frame        (CraftClient     *self,
                                          gint            *x,
                                          gint            *y,
                                          gint            *width,
                                          gint            *height);
gboolean craft_client_photo_allows       (CraftClient     *self,
                                          const gdouble   *eye,
                                          const gdouble   *pos);
void     craft_client_photo_move         (CraftClient     *self,
                                          const gdouble   *motion);
void     craft_client_photo_change       (CraftClient     *self,
                                          CraftPhotoRow    row,
                                          gint             by);
void     craft_client_photo_activate     (CraftClient     *self,
                                          CraftPhotoRow    row);

/* craft-client-photo-shot.c */
void     craft_client_photo_take         (CraftClient     *self,
                                          const gchar     *file);
void     craft_client_photo_configure    (CraftClient     *self);
void     craft_client_photo_release      (CraftClient     *self);
void     craft_client_photo_write        (CraftClient     *self,
                                          guint8          *rgba,
                                          gint             width,
                                          gint             height,
                                          gboolean         upside_down,
                                          LrgPhotoLook    *finish,
                                          const gchar     *file);
void     craft_client_photo_files_poll   (CraftClient     *self);
LrgPhotoLook *craft_client_photo_copy_look (LrgPhotoLook *look,
                                          gboolean         whole);

/* craft-client-photo-trace.c */
void     craft_client_trace_start        (CraftClient     *self,
                                          const gchar     *file);
void     craft_client_trace_collect      (CraftClient     *self);
void     craft_client_trace_poll         (CraftClient     *self);
gdouble  craft_client_trace_progress     (CraftClient     *self);

G_END_DECLS

#endif /* CRAFT_CLIENT_PHOTO_H */
