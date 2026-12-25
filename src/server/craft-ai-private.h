/* craft-ai-private.h - the AI service, private to the server (0.87)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#pragma once

#include "librecraft.h"

G_BEGIN_DECLS

struct _CraftSession;
struct _JsonObject;

typedef struct _CraftAi CraftAi;

/* a rack within reach, and how much of it the way there lets through */
typedef struct
{
	gint64  key;
	gdouble tf;
} CraftAiRack;

/* who asked, as every tool sees them.  Fix: CWE-441 - @local: the computer
 * may hold somebody else's programs, so its questions act on it alone */
typedef struct
{
	CraftServer  *server;
	const gchar  *player;      /* lower case */
	guint32       computer;
	guint32       job;
	gboolean      local;
	CraftAiTools  level;
} CraftAiAsker;

/* one thing the AI may do in the game; run on the global tick, regions at rest */
typedef struct
{
	const gchar  *name;
	const gchar  *description;
	const gchar  *schema;      /* JSON schema of its arguments */
	CraftAiTools  level;
	gboolean      local;       /* also for a computer that is not trusted */
	gboolean    (*run) (const CraftAiAsker *who,
	                    struct _JsonObject *args,
	                    GString            *out);
} CraftAiTool;

gboolean           craft_ai_init         (CraftServer          *self,
                                          GError              **error);
void               craft_ai_stop         (CraftServer          *self);
void               craft_ai_free         (CraftServer          *self);
void               craft_ai_save         (CraftServer          *self);
gboolean           craft_ai_load         (CraftServer          *self,
                                          GError              **error);
void               craft_ai_global_tick  (CraftServer          *self);
GVariant          *craft_ai_call         (CraftServer          *self,
                                          guint32               computer,
                                          GVariant             *args,
                                          GError              **error);
gdouble            craft_ai_credit       (CraftServer          *self,
                                          gint64                rack,
                                          gdouble               done,
                                          gboolean             *wanted);
void               craft_ai_command      (CraftServer          *self,
                                          struct _CraftSession *from,
                                          gboolean              op,
                                          gint                  argc,
                                          gchar               **argv);
const CraftAiTool *craft_ai_tools        (guint                *n);
GPtrArray         *craft_ai_chests       (CraftServer          *self,
                                          const gchar          *player,
                                          const CraftClaim     *in);

/* building: craft-ai-build.c; all of it on the global tick */
gboolean           craft_ai_build_propose (const CraftAiAsker  *who,
                                           struct _JsonObject  *args,
                                           GString             *out);
gboolean           craft_ai_build_command (CraftServer         *self,
                                           struct _CraftSession *from,
                                           const gchar         *what);
void               craft_ai_build_tick    (CraftServer         *self);
void               craft_ai_build_free    (CraftServer         *self);

G_END_DECLS
