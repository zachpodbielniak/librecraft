/* craft-mainline.h - the endless railway of `mainline` worlds, as the server sees it
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_MAINLINE_H
#define CRAFT_MAINLINE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CraftLinePiece:
 * @key: names the piece, the same in every run of a world
 * @geom: where it runs
 * @side: whether it belongs to a siding or spur, not the main line
 * @blocked: whether something is in its way, or its bed is broken, when
 *   the world is new
 *
 * A piece of track the generator made a bed for.
 */
typedef struct
{
	gint64        key;
	CraftRailGeom geom;
	gboolean      side;
	gboolean      blocked;
} CraftLinePiece;

/**
 * CraftLineStop:
 * @site: (transfer none): what stands there ("station", "fuel_depot", ...)
 * @name: the stop's name
 * @x: its middle
 * @y: the height of its ground
 * @z: the main line's middle there
 * @zone: how dangerous and rich it is, from 0
 * @hidden: whether it hides a car or an engine
 * @board: the station block's place (all 0: it has none)
 *
 * A stop on the line.
 */
typedef struct
{
	const gchar *site;
	gchar        name[33];
	gint         x;
	gint         y;
	gint         z;
	guint        zone;
	gboolean     hidden;
	gint         board[3];
} CraftLineStop;

/**
 * CraftLineStock:
 * @kind: (transfer none): the rolling stock's name
 * @x: block X of its middle
 * @y: block Y of the rails
 * @z: block Z of its track
 *
 * An engine or a car hidden at a stop of the endless line (0.76).
 */
typedef struct
{
	const gchar *kind;
	gint         x;
	gint         y;
	gint         z;
} CraftLineStock;

/**
 * CraftLineLock:
 * @kind: (transfer none): what has to be solved (`key`, `code`, ...)
 * @origin: the block the site's own numbers count from
 * @door: the corners of what goes once it is solved
 * @guard: the corners of what cannot be dug until then
 * @guarded: whether there is a @guard
 * @power: 1 when a generator comes first, 2 when breakers do as well
 * @secret: the seed's number for codes and orders
 *
 * What keeps the rolling stock in at a hidden stop (0.76).
 */
typedef struct
{
	const gchar *kind;
	gint         origin[3];
	gint         door[6];
	gint         guard[6];
	gboolean     guarded;
	guint        power;
	guint32      secret;
} CraftLineLock;

gboolean
craft_world_generator_has_mainline(
	CraftWorldGenerator *self
);

GArray *
craft_world_generator_line_pieces(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	gint                 reach
);

gboolean
craft_world_generator_line_stop(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	gint                 offset,
	CraftLineStop       *out
);

gboolean
craft_world_generator_line_lock(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	CraftLineLock       *out
);

gboolean
craft_world_generator_line_stock(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	gint                 offset,
	guint                n,
	CraftLineStock      *out
);

gint
craft_world_generator_line_spacing(
	CraftWorldGenerator *self
);

gdouble
craft_world_generator_line_distance(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z
);

guint
craft_world_generator_zone_at(
	CraftWorldGenerator *self,
	gint                 x,
	gint                 z,
	gdouble             *loot,
	gdouble             *danger
);

G_END_DECLS

#endif /* CRAFT_MAINLINE_H */
