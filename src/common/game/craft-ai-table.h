/* craft-ai-table.h - what compute buys of AI, and the owner's daily limits
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#pragma once

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CraftAiTools:
 * @CRAFT_AI_TOOLS_READ: look: files, machines, recipes, documentation
 * @CRAFT_AI_TOOLS_CODE: write and run programs
 * @CRAFT_AI_TOOLS_OPERATE: switch machines, start robots
 * @CRAFT_AI_TOOLS_BUILD: place and remove blocks in the player's own claims
 *
 * What an answer may do; each includes those before it.
 */
typedef enum
{
	CRAFT_AI_TOOLS_READ,
	CRAFT_AI_TOOLS_CODE,
	CRAFT_AI_TOOLS_OPERATE,
	CRAFT_AI_TOOLS_BUILD
} CraftAiTools;

/**
 * CraftAiTier:
 *
 * What a player's free GPU compute buys (data/ai.yaml).
 */
typedef struct
{
	gchar        *name;
	gdouble       gpu;       /* TF it takes */
	gchar        *provider;
	gchar        *model;
	gchar        *effort;
	guint         jobs;
	guint         words;
	gdouble       cost;      /* TF-seconds for 1000 tokens */
	CraftAiTools  tools;
	gboolean      free;      /* no limit inside the game */
} CraftAiTier;

#define CRAFT_TYPE_AI_TABLE (craft_ai_table_get_type())
G_DECLARE_FINAL_TYPE(CraftAiTable, craft_ai_table, CRAFT, AI_TABLE, GObject)

CraftAiTable *
craft_ai_table_load(
	const gchar  *data_dir,
	GError      **error
);

guint
craft_ai_table_get_n_tiers(
	CraftAiTable *self
);

const CraftAiTier *
craft_ai_table_get_tier(
	CraftAiTable *self,
	guint         index
);

const CraftAiTier *
craft_ai_table_tier_for(
	CraftAiTable *self,
	gdouble       gpu
);

gdouble
craft_ai_tier_seconds(
	const CraftAiTier *tier,
	guint64            tokens,
	gdouble            gpu
);

/**
 * CraftAiLimits:
 * @requests: requests a day for the whole server, 0: no limit
 * @tokens: tokens a day for the whole server, 0: no limit
 * @player_requests: requests a day for one player, 0: no limit
 * @player_tokens: tokens a day for one player, 0: no limit
 *
 * What the server's owner lets the game really spend.
 */
typedef struct
{
	guint64 requests;
	guint64 tokens;
	guint64 player_requests;
	guint64 player_tokens;
} CraftAiLimits;

#define CRAFT_TYPE_AI_LEDGER (craft_ai_ledger_get_type())
G_DECLARE_FINAL_TYPE(CraftAiLedger, craft_ai_ledger, CRAFT, AI_LEDGER, GObject)

CraftAiLedger *
craft_ai_ledger_new(void);

gboolean
craft_ai_ledger_reserve(
	CraftAiLedger       *self,
	const CraftAiLimits *limits,
	const gchar         *player,
	guint64              tokens,
	gint64               day
);

gboolean
craft_ai_ledger_reserve_more(
	CraftAiLedger       *self,
	const CraftAiLimits *limits,
	const gchar         *player,
	guint64              tokens,
	gint64               day
);

void
craft_ai_ledger_settle(
	CraftAiLedger *self,
	const gchar   *player,
	guint64        reserved,
	guint64        used,
	gint64         day
);

void
craft_ai_ledger_get_usage(
	CraftAiLedger *self,
	const gchar   *player,
	gint64         day,
	guint64       *requests,
	guint64       *tokens
);

GVariant *
craft_ai_ledger_save(
	CraftAiLedger *self
);

void
craft_ai_ledger_restore(
	CraftAiLedger *self,
	GVariant      *state
);

G_END_DECLS
