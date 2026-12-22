/* craft-research.h - the tech tree from data/research.yaml (0.44)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_RESEARCH_H
#define CRAFT_RESEARCH_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-item.h"

G_BEGIN_DECLS

#define CRAFT_RESEARCH_MAX_SAMPLES (4)

/**
 * CraftResearchSample:
 * @item: an item the desk consumes
 * @count: how many
 */
typedef struct
{
	guint16 item;
	guint16 count;
} CraftResearchSample;

/**
 * CraftResearchNode:
 * @index: its position in the table
 * @id: its short name
 * @name: what players see
 * @era: its era's index (data/research.yaml `eras`)
 * @column: its order within the era (for drawing the tree)
 * @requires: (element-type guint): indices of the nodes it needs first
 * @samples: what the desk consumes
 * @n_samples: how many lines of @samples
 * @seconds: analysis time with power
 * @unlocks: (element-type guint16): item ids it lets one make
 *
 * One node of the tech tree.
 */
typedef struct
{
	guint                index;
	gchar               *id;
	gchar               *name;
	guint                era;
	guint                column;
	GArray              *requires;
	CraftResearchSample  samples[CRAFT_RESEARCH_MAX_SAMPLES];
	guint                n_samples;
	gdouble              seconds;
	GArray              *unlocks;
} CraftResearchNode;

#define CRAFT_TYPE_RESEARCH_TABLE (craft_research_table_get_type())
G_DECLARE_FINAL_TYPE(CraftResearchTable, craft_research_table, CRAFT, RESEARCH_TABLE, GObject)

CraftResearchTable *
craft_research_table_load(
	const gchar        *data_dir,
	CraftItemRegistry  *items,
	GError            **error
);

guint
craft_research_table_get_count(
	CraftResearchTable *self
);

const CraftResearchNode *
craft_research_table_get(
	CraftResearchTable *self,
	guint               index
);

const CraftResearchNode *
craft_research_table_lookup(
	CraftResearchTable *self,
	const gchar        *id
);

const CraftResearchNode *
craft_research_table_unlocked_by(
	CraftResearchTable *self,
	guint16             item
);

guint
craft_research_table_get_n_eras(
	CraftResearchTable *self
);

const gchar *
craft_research_table_get_era(
	CraftResearchTable *self,
	guint               era
);

gboolean
craft_research_node_available(
	const CraftResearchNode *node,
	const guint8            *done
);

G_END_DECLS

#endif /* CRAFT_RESEARCH_H */
