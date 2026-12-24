/* craft-camper.h - camper interiors (0.60): the layouts of data/campers.yaml
 * and the moving voxel grids made from them
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A camper (a trailer or the motorhome) has a walk-in interior: a small
 * libregnum LrgVoxelGrid that moves with the vehicle. Its first layout
 * comes from data/campers.yaml; after that it is the vehicle's own (what
 * players fitted inside is saved with it). Shared by the server (which
 * owns the grids) and the tests; the client only ever gets the bytes.
 */

#ifndef CRAFT_CAMPER_H
#define CRAFT_CAMPER_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include <libregnum.h>

G_BEGIN_DECLS

/**
 * CraftCamperFixture:
 * @CRAFT_CAMPER_FIXTURE_NONE: nothing to use (the shell, the floor)
 * @CRAFT_CAMPER_FIXTURE_BED: a spawn point that travels, and sleep
 * @CRAFT_CAMPER_FIXTURE_STORAGE: a cabinet or the fridge: the cargo
 * @CRAFT_CAMPER_FIXTURE_STOVE: cooks what is held
 * @CRAFT_CAMPER_FIXTURE_SINK: water from the tank
 * @CRAFT_CAMPER_FIXTURE_WORKBENCH: a crafting table
 * @CRAFT_CAMPER_FIXTURE_PANEL: battery, water, fuel; the generator
 * @CRAFT_CAMPER_FIXTURE_GENERATOR: starts and stops the generator
 * @CRAFT_CAMPER_FIXTURE_CLIMATE: the heater and AC on or off
 * @CRAFT_CAMPER_FIXTURE_DOOR: opens and shuts (with the cell above)
 * @CRAFT_CAMPER_FIXTURE_SEAT: the motorhome's driver's or passenger's seat
 * @CRAFT_CAMPER_FIXTURE_PLANTER: a seed held is planted in it (0.74)
 *
 * What using a block of a camper's interior does.
 */
typedef enum
{
	CRAFT_CAMPER_FIXTURE_NONE,
	CRAFT_CAMPER_FIXTURE_BED,
	CRAFT_CAMPER_FIXTURE_STORAGE,
	CRAFT_CAMPER_FIXTURE_STOVE,
	CRAFT_CAMPER_FIXTURE_SINK,
	CRAFT_CAMPER_FIXTURE_WORKBENCH,
	CRAFT_CAMPER_FIXTURE_PANEL,
	CRAFT_CAMPER_FIXTURE_GENERATOR,
	CRAFT_CAMPER_FIXTURE_CLIMATE,
	CRAFT_CAMPER_FIXTURE_DOOR,
	CRAFT_CAMPER_FIXTURE_SEAT,
	CRAFT_CAMPER_FIXTURE_PLANTER
} CraftCamperFixture;

typedef struct _CraftCamperTable CraftCamperTable;

gboolean
craft_camper_table_add_dir(
	CraftCamperTable  *self,
	const gchar       *dir,
	GError           **error
);

CraftCamperTable *
craft_camper_table_load(
	const gchar            *data_dir,
	LrgVoxelBlockRegistry  *registry,
	GError                **error
);

void
craft_camper_table_free(
	CraftCamperTable *self
);

guint
craft_camper_table_get_count(
	CraftCamperTable *self
);

gboolean
craft_camper_table_has(
	CraftCamperTable *self,
	const gchar      *name
);

LrgVoxelGrid *
craft_camper_table_build(
	CraftCamperTable *self,
	const gchar      *name
);

CraftCamperFixture
craft_camper_fixture_of(
	LrgVoxelBlockRegistry *registry,
	guint16                id
);

gboolean
craft_camper_door_of(
	LrgVoxelBlockRegistry *registry,
	guint16                id,
	guint16               *out_shut,
	guint16               *out_open
);

gboolean
craft_camper_is_shell(
	LrgVoxelBlockRegistry *registry,
	guint16                id
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftCamperTable, craft_camper_table_free)

G_END_DECLS

#endif /* CRAFT_CAMPER_H */
