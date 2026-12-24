/* craft-world-mods.h - which mods a world switches off or on (mods.yaml)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_WORLD_MODS_H
#define CRAFT_WORLD_MODS_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CraftWorldModChoice:
 * @CRAFT_WORLD_MOD_DEFAULT: as the configuration has it
 * @CRAFT_WORLD_MOD_ON: on in this world, whatever the configuration says
 * @CRAFT_WORLD_MOD_OFF: off in this world
 *
 * What a world says about a mod.
 */
typedef enum
{
	CRAFT_WORLD_MOD_DEFAULT,
	CRAFT_WORLD_MOD_ON,
	CRAFT_WORLD_MOD_OFF
} CraftWorldModChoice;

/**
 * CraftWorldMods:
 * @on: (element-type utf8): ids switched on
 * @off: (element-type utf8): ids switched off
 * @drop_missing_cars: open the world though a train in it has a car no mod
 *   here adds: the car is lost
 *
 * A world's `mods.yaml`.
 */
typedef struct _CraftWorldMods
{
	GHashTable *on;
	GHashTable *off;
	gboolean    drop_missing_cars;
} CraftWorldMods;

GType
craft_world_mods_get_type(void) G_GNUC_CONST;

#define CRAFT_TYPE_WORLD_MODS (craft_world_mods_get_type())

CraftWorldMods *
craft_world_mods_copy(
	const CraftWorldMods *self
);

void
craft_world_mods_free(
	CraftWorldMods *self
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftWorldMods, craft_world_mods_free)

CraftWorldMods *
craft_world_mods_load(
	const gchar *world_dir
);

gboolean
craft_world_mods_save(
	const CraftWorldMods  *self,
	const gchar           *world_dir,
	GError               **error
);

CraftWorldModChoice
craft_world_mods_get(
	const CraftWorldMods *self,
	const gchar          *id
);

void
craft_world_mods_set(
	CraftWorldMods      *self,
	const gchar         *id,
	CraftWorldModChoice  choice
);

gchar **
craft_world_mods_dup_disabled(
	const CraftWorldMods *self,
	const gchar * const  *configured
);

GHashTable *
craft_world_mods_dup_cars(
	CraftMod *mod
);

gchar *
craft_world_mods_dup_need(
	const gchar *world_dir,
	CraftMod    *mod
);

G_END_DECLS

#endif /* CRAFT_WORLD_MODS_H */
