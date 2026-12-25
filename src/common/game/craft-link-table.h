/* craft-link-table.h - lines through the sky and between worlds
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

#define CRAFT_LINKS_MAX (32)

/**
 * CraftLinkSpec:
 *
 * One line of data/links.yaml.
 */
typedef struct
{
	gchar   *name;
	gboolean dish;          /* else an uplink */
	guint    worlds;        /* a bit for each #CraftDimension */
	gdouble  ms;
	gdouble  mbit;
	guint    satellites;
	guint    relays;
	gdouble  share;
	guint    every;         /* game days, 0: the sun is never in the way */
	guint    lasts;
	guint    around;
} CraftLinkSpec;

#define CRAFT_TYPE_LINK_TABLE (craft_link_table_get_type())
G_DECLARE_FINAL_TYPE(CraftLinkTable, craft_link_table, CRAFT, LINK_TABLE, GObject)

CraftLinkTable *
craft_link_table_load(
	const gchar  *data_dir,
	GError      **error
);

guint
craft_link_table_get_count(
	CraftLinkTable *self
);

const CraftLinkSpec *
craft_link_table_get(
	CraftLinkTable *self,
	guint           index
);

gdouble
craft_link_spec_speed(
	const CraftLinkSpec  *link,
	guint                 satellites,
	guint                 relays,
	guint64               day,
	const gchar         **why
);

G_END_DECLS
