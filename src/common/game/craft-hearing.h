/* craft-hearing.h - how loud things are and what that does to ears (0.94)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_HEARING_H
#define CRAFT_HEARING_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include <libregnum.h>
#include "craft-item.h"

G_BEGIN_DECLS

/**
 * CraftGunNoise:
 * @item: the gun
 * @level: peak decibels a metre to the side of its muzzle
 * @barrel: metres from its shooter's ear to the muzzle
 * @brake: it is built with a muzzle brake
 */
typedef struct
{
	guint16  item;
	gdouble  level;
	gdouble  barrel;
	gboolean brake;
} CraftGunNoise;

/**
 * CraftEarSpec:
 * @item: what is worn
 * @protects: decibels it takes
 * @electronic: it lets quiet sounds in, louder than they are
 */
typedef struct
{
	guint16  item;
	gdouble  protects;
	gboolean electronic;
} CraftEarSpec;

/**
 * CraftEars:
 * @dose: what the ears had lately
 * @ringing: seconds until they stop ringing
 *
 * The state of one player's ears.  All zero: they are well.
 */
typedef struct
{
	gdouble dose;
	gdouble ringing;
} CraftEars;

/**
 * CraftSoundWay:
 * @length: metres the sound goes
 * @loss: decibels corners and walls take on top of that
 *
 * How a sound gets to an ear.
 */
typedef struct
{
	gdouble length;
	gdouble loss;
} CraftSoundWay;

/**
 * CraftSoundProbe:
 * @x: a block
 * @y: a block
 * @z: a block
 * @user_data: of the asker
 *
 * Returns: whether the block at @x, @y, @z stops sound
 */
typedef gboolean (*CraftSoundProbe) (gint     x,
                                     gint     y,
                                     gint     z,
                                     gpointer user_data);

gboolean
craft_hearing_block_stops(
	LrgVoxelBlockRegistry *registry,
	guint16                id,
	guint16                state
);

#define CRAFT_TYPE_HEARING_TABLE (craft_hearing_table_get_type())
G_DECLARE_FINAL_TYPE(CraftHearingTable, craft_hearing_table, CRAFT, HEARING_TABLE, GObject)

CraftHearingTable *
craft_hearing_table_load(
	const gchar        *data_dir,
	CraftItemRegistry  *items,
	GError            **error
);

const CraftGunNoise *
craft_hearing_table_gun(
	CraftHearingTable *self,
	guint16            item
);

const CraftEarSpec *
craft_hearing_table_ears(
	CraftHearingTable *self,
	guint16            item
);

gdouble
craft_hearing_table_gun_level(
	CraftHearingTable   *self,
	const CraftGunNoise *gun,
	gdouble              angle,
	gboolean             brake,
	gboolean             suppressed
);

gdouble
craft_hearing_table_blast_level(
	CraftHearingTable *self,
	gdouble            power,
	gdouble            distance
);

gdouble
craft_hearing_blast_pressure(
	gdouble power,
	gdouble charge,
	gdouble distance
);

gdouble
craft_hearing_table_blast_charge(
	CraftHearingTable *self
);

void
craft_hearing_room(
	const gdouble   *pos,
	CraftSoundProbe  probe,
	gpointer         user_data,
	gdouble         *out_gain,
	gdouble         *out_radius
);

gdouble
craft_hearing_at_ear(
	gdouble              ahead,
	gdouble              around,
	const CraftSoundWay *way,
	gdouble              room_gain,
	gdouble              room_radius
);

gboolean
craft_hearing_way(
	const gdouble   *from,
	const gdouble   *to,
	gdouble          reach,
	CraftSoundProbe  probe,
	gpointer         user_data,
	CraftSoundWay   *out
);

gboolean
craft_hearing_table_expose(
	CraftHearingTable *self,
	CraftEars         *ears,
	gdouble            level,
	gdouble            scale
);

void
craft_hearing_table_recover(
	CraftHearingTable *self,
	CraftEars         *ears,
	gdouble            seconds
);

gdouble
craft_hearing_ring_strength(
	gdouble ringing
);

gdouble
craft_hearing_ring_muffle(
	gdouble ringing
);

G_END_DECLS

#endif /* CRAFT_HEARING_H */
