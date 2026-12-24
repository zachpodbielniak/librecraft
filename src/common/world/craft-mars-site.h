/* craft-mars-site.h - what people left on Mars: lost bases and landers (0.80)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_MARS_SITE_H
#define CRAFT_MARS_SITE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include <libregnum.h>

#include "craft-mars.h"

G_BEGIN_DECLS

/* the numbers of its loot tables: loot_names in src/server/craft-nature.c */
#define CRAFT_MARS_LOOT_BASE    (28)
#define CRAFT_MARS_LOOT_LANDER  (29)

/* the pages of the base's story; a lander's has one of its own after them */
#define CRAFT_MARS_BASE_LOGS    (6)
#define CRAFT_MARS_LANDER_LOG   (7)

/**
 * CraftMarsSiteKind:
 * @CRAFT_MARS_SITE_BASE: a lost base: a hall, a corridor and a laboratory,
 *   and the security core that keeps its machines on guard
 * @CRAFT_MARS_SITE_LANDER: the wreck of an old lander
 *
 * What stands at a place on Mars.
 */
typedef enum
{
	CRAFT_MARS_SITE_BASE,
	CRAFT_MARS_SITE_LANDER
} CraftMarsSiteKind;

/**
 * CraftMarsSite:
 * @kind: what it is
 * @x: its middle, from Mars's origin
 * @y: the height people walk at there
 * @z: its middle, from Mars's origin
 * @seed: what its details are drawn from
 *
 * A place on Mars where people have been.
 */
typedef struct
{
	CraftMarsSiteKind kind;
	gint              x;
	gint              y;
	gint              z;
	guint32           seed;
} CraftMarsSite;

typedef struct _CraftMarsSites CraftMarsSites;

CraftMarsSites *
craft_mars_sites_new(
	LrgVoxelBlockRegistry *registry
);

void
craft_mars_sites_free(
	CraftMarsSites *self
);

gboolean
craft_mars_site_at(
	CraftMars         *mars,
	guint32            seed,
	CraftMarsSiteKind  kind,
	gint               x,
	gint               z,
	CraftMarsSite     *out_site
);

void
craft_mars_site_core(
	const CraftMarsSite *site,
	gint                *out_pos
);

void
craft_mars_sites_generate(
	CraftMarsSites *self,
	CraftMars      *mars,
	guint32         seed,
	gint            x0,
	gint            y0,
	gint            z0,
	LrgVoxelChunk  *chunk
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftMarsSites, craft_mars_sites_free)

G_END_DECLS

#endif /* CRAFT_MARS_SITE_H */
