/* craft-client-models.h - drawing many copies of a model
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_CLIENT_MODELS_H
#define CRAFT_CLIENT_MODELS_H

#if !defined(LIBRECRAFT_CLIENT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft-client.h> can be included directly."
#endif

#include "craft-client.h"

G_BEGIN_DECLS

/**
 * CraftClientModelInstance: (skip)
 * @pos: the world position of the model's origin: the middle of its base
 * @yaw: degrees, counter-clockwise seen from above; at 0 the front looks to
 *   -Z.  A block of facing F (0 north, 1 east, 2 south, 3 west) has -90 * F
 * @scale: 1 for the size data/models.yaml gives it
 * @nod: degrees it leans about its own X axis, before the yaw
 * @tint: red, green, blue the model's colours are multiplied with, 0..255
 *   (craft_client_models_light() fills it with the light of a place); the
 *   fourth is not used
 * @glow: red, green, blue the glowing parts of the model shine in, whatever
 *   the light; all 0 switches them off.  A part glows when its model says so
 *   (`glow:` in a .mesh.yaml); models without such parts ignore it.  The
 *   fourth is how far beyond white they shine, 0 not at all: a lamp that
 *   lights a street has 255 and gets a halo, where the picture has any
 *
 * One copy of a model for one frame.  Start from
 * craft_client_model_instance_init().
 */
typedef struct
{
	gdouble pos[3];
	gfloat  yaw;
	gfloat  scale;
	gfloat  nod;
	guint8  tint[4];
	guint8  glow[4];
} CraftClientModelInstance;

/**
 * CraftClientModelStats: (skip)
 * @added: copies asked for in the last frame
 * @too_far: of those, the ones past their model's range
 * @simple: of those, the ones in their simpler form
 * @drawn: copies in view of the last colour pass
 * @draw_calls: draw calls of that pass
 * @triangles: triangles of that pass
 *
 * What the last frame's models were, for tests and the debug screen.
 */
typedef struct
{
	guint   added;
	guint   too_far;
	guint   simple;
	guint   drawn;
	guint   draw_calls;
	guint64 triangles;
} CraftClientModelStats;

void
craft_client_model_instance_init(
	CraftClientModelInstance *instance,
	gdouble                   x,
	gdouble                   y,
	gdouble                   z
);

guint
craft_client_models_lookup(
	CraftClient *self,
	const gchar *name
);

gboolean
craft_client_models_get_size(
	CraftClient *self,
	guint        model,
	gfloat      *size
);

void
craft_client_models_light(
	CraftClient *self,
	gdouble      x,
	gdouble      y,
	gdouble      z,
	guint8      *tint
);

void
craft_client_models_add(
	CraftClient                    *self,
	guint                           model,
	const CraftClientModelInstance *instance
);

void
craft_client_models_get_stats(
	CraftClient           *self,
	CraftClientModelStats *stats
);

G_END_DECLS

#endif /* CRAFT_CLIENT_MODELS_H */
