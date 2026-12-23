/* craft-air.h - air in closed rooms on the Moon (0.73), private to the server
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* what a cell is to the air */
typedef enum
{
	CRAFT_AIR_TIGHT,     /* keeps it in */
	CRAFT_AIR_OPEN,      /* lets it by, something tight above */
	CRAFT_AIR_SKY,       /* lets it by, nothing above */
	CRAFT_AIR_UNLOADED
} CraftAirCell;

typedef enum
{
	CRAFT_AIR_STATE_NONE,     /* no room there */
	CRAFT_AIR_STATE_SEALED,
	CRAFT_AIR_STATE_LEAKING,  /* open to the sky */
	CRAFT_AIR_STATE_TOO_BIG,  /* more cells than a room may have */
	CRAFT_AIR_STATE_PARTIAL,  /* some of it is not loaded */
	CRAFT_AIR_STATE_WALLED    /* the machine has no open side */
} CraftAirState;

typedef struct
{
	CraftAirState state;
	guint         volume;      /* cells */
	gdouble       pressure;    /* 0-1 */
	gboolean      leak_known;
	gint          leak[3];
} CraftAirReading;

typedef struct _CraftAirMap CraftAirMap;

typedef CraftAirCell (*CraftAirProbe) (gint     x,
                                       gint     y,
                                       gint     z,
                                       gpointer data);
typedef void         (*CraftAirVent)  (const gint *leak,
                                       gdouble     pressure,
                                       gpointer    data);

CraftAirMap *craft_air_map_new     (guint            max);
void         craft_air_map_free    (CraftAirMap     *self);
void         craft_air_map_changed (CraftAirMap     *self,
                                    gint             x,
                                    gint             y,
                                    gint             z);
void         craft_air_map_clock   (CraftAirMap     *self,
                                    guint64          second);
guint        craft_air_map_changes (CraftAirMap     *self);
void         craft_air_map_settle  (CraftAirMap     *self,
                                    CraftAirProbe    probe,
                                    gpointer         data);
void         craft_air_map_feed    (CraftAirMap     *self,
                                    CraftAirProbe    probe,
                                    gpointer         data,
                                    gint             x,
                                    gint             y,
                                    gint             z,
                                    gdouble          amount,
                                    gboolean         search,
                                    gdouble          first,
                                    CraftAirReading *out);
gboolean     craft_air_map_at      (CraftAirMap     *self,
                                    gint             x,
                                    gint             y,
                                    gint             z,
                                    gdouble          used,
                                    CraftAirReading *out);
void         craft_air_map_breathe (CraftAirMap     *self,
                                    CraftAirProbe    probe,
                                    gpointer         data,
                                    guint64          second,
                                    CraftAirVent     vent);
guint        craft_air_map_count   (CraftAirMap     *self);

G_END_DECLS
