/* craft-peripherals.h - blocks computers use: disk drives, monitors, speakers, radios, network adapters
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_PERIPHERALS_H
#define CRAFT_PERIPHERALS_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-block-entity.h"

G_BEGIN_DECLS

/**
 * CRAFT_MONITOR_COLS:
 *
 * Text columns one monitor block shows at text scale 1.
 */
#define CRAFT_MONITOR_COLS (8)

/**
 * CRAFT_MONITOR_ROWS:
 *
 * Text rows one monitor block shows at text scale 1.
 */
#define CRAFT_MONITOR_ROWS (5)

/**
 * CRAFT_MONITOR_MAX_WIDTH:
 *
 * The widest monitor wall, in blocks.
 */
#define CRAFT_MONITOR_MAX_WIDTH (8)

/**
 * CRAFT_MONITOR_MAX_HEIGHT:
 *
 * The tallest monitor wall, in blocks.
 */
#define CRAFT_MONITOR_MAX_HEIGHT (6)

/**
 * CRAFT_MONITOR_SEXTANT_BASE:
 *
 * The first of the 2 x 3 "pixel" characters a monitor draws as blocks of
 * colour (setPixel): bit n (0..5, left to right then top to bottom) of
 * `character - CRAFT_MONITOR_SEXTANT_BASE` lights that sub-cell in the
 * foreground colour.  Private-use code points, never typed text.
 */
#define CRAFT_MONITOR_SEXTANT_BASE (0xF0000)

/* ── disk drives ─────────────────────────────────────────────────────── */

#define CRAFT_TYPE_DISK_DRIVE (craft_disk_drive_get_type())
G_DECLARE_FINAL_TYPE(CraftDiskDrive, craft_disk_drive, CRAFT, DISK_DRIVE, CraftBlockEntity)

guint32
craft_disk_drive_get_disk_id(
	CraftDiskDrive *self
);

/* ── monitors ────────────────────────────────────────────────────────── */

#define CRAFT_TYPE_MONITOR (craft_monitor_get_type())
G_DECLARE_FINAL_TYPE(CraftMonitor, craft_monitor, CRAFT, MONITOR, CraftBlockEntity)

gboolean
craft_monitor_is_color(
	CraftMonitor *self
);

void
craft_monitor_get_wall(
	CraftMonitor *self,
	gint         *origin,
	gint         *width,
	gint         *height
);

/* ── speakers ────────────────────────────────────────────────────────── */

#define CRAFT_TYPE_SPEAKER (craft_speaker_get_type())
G_DECLARE_FINAL_TYPE(CraftSpeaker, craft_speaker, CRAFT, SPEAKER, CraftBlockEntity)

/* ── radios ──────────────────────────────────────────────────────────── */

#define CRAFT_TYPE_RADIO (craft_radio_get_type())
G_DECLARE_FINAL_TYPE(CraftRadio, craft_radio, CRAFT, RADIO, CraftBlockEntity)

gint
craft_radio_get_range(
	CraftRadio *self
);

gboolean
craft_radio_is_relay(
	CraftRadio *self
);

/* ── network adapters ────────────────────────────────────────────────── */

#define CRAFT_TYPE_NETWORK_ADAPTER (craft_network_adapter_get_type())
G_DECLARE_FINAL_TYPE(CraftNetworkAdapter, craft_network_adapter, CRAFT, NETWORK_ADAPTER, CraftBlockEntity)

const gchar *
craft_network_adapter_get_name(
	CraftNetworkAdapter *self
);

/* ── the factory ─────────────────────────────────────────────────────── */

CraftBlockEntity *
craft_peripheral_new_for_block(
	const gchar       *block,
	CraftItemRegistry *items
);

G_END_DECLS

#endif /* CRAFT_PERIPHERALS_H */
