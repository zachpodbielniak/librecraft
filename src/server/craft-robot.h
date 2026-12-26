/* craft-robot.h - robots: mobile computers that move, dig, build and carry (0.40)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_ROBOT_H
#define CRAFT_ROBOT_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-entity.h"
#include "craft-computer.h"

G_BEGIN_DECLS

/**
 * CRAFT_ROBOT_MAX_MODES:
 *
 * The most modes a robot kind may have (each is a button on its panel).
 */
#define CRAFT_ROBOT_MAX_MODES (8)

/**
 * CRAFT_ROBOT_TOOL_SLOT:
 *
 * A robot's inventory holds its cargo slots first, then (in this order)
 * its tool, its upgrade slots and its disk slot; the tool slot's index is
 * its kind's cargo size (craft_robot_slot_tool()).
 */

/**
 * CraftRobotSpec:
 * @name: the kind's name (its item, and the model clients draw)
 * @modes: how many modes its panel offers (1 to %CRAFT_ROBOT_MAX_MODES)
 * @cargo: inventory slots for what it carries
 * @upgrades: upgrade slots (a scanner, a weapon module, a battery pack)
 * @battery_wh: watt-hours its battery holds
 * @move_ticks: ticks one block of movement takes
 * @turn_ticks: ticks a quarter turn takes
 * @dig_speed: how fast it digs (1: as a player with the same tool)
 * @move_wh: watt-hours a block of movement costs
 * @dig_wh: watt-hours a dug block costs
 * @idle_w: watts its computer draws while it runs a program
 * @health: hit points
 * @labels: (nullable) (array zero-terminated=1): what its modes are called at first (0.97)
 * @programs: (nullable) (array zero-terminated=1): and what they run, "" for nothing
 *
 * A kind of robot, from data/robots.yaml.  The panel, the API and the
 * save all take the mode count from here, so robots with more or fewer
 * modes are only a new entry (and a model).
 */
typedef struct
{
	gchar   *name;
	guint    modes;
	guint    cargo;
	guint    upgrades;
	gdouble  battery_wh;
	guint    move_ticks;
	guint    turn_ticks;
	gdouble  dig_speed;
	gdouble  move_wh;
	gdouble  dig_wh;
	gdouble  idle_w;
	gdouble  health;
	gchar  **labels;
	gchar  **programs;
} CraftRobotSpec;

#define CRAFT_TYPE_ROBOT_TABLE (craft_robot_table_get_type())
G_DECLARE_FINAL_TYPE(CraftRobotTable, craft_robot_table, CRAFT, ROBOT_TABLE, GObject)

CraftRobotTable *
craft_robot_table_load(
	const gchar  *data_dir,
	GError      **error
);

const CraftRobotSpec *
craft_robot_table_lookup(
	CraftRobotTable *self,
	const gchar     *name
);

/**
 * CraftRobotAction:
 * @CRAFT_ROBOT_ACTION_NONE: idle
 * @CRAFT_ROBOT_ACTION_MOVE: moving one block (forward, back, up, down)
 * @CRAFT_ROBOT_ACTION_TURN: turning a quarter
 * @CRAFT_ROBOT_ACTION_DIG: digging a block
 *
 * What a robot is busy with; a program waits for it to finish
 * (the `robot_done` event).
 */
typedef enum
{
	CRAFT_ROBOT_ACTION_NONE,
	CRAFT_ROBOT_ACTION_MOVE,
	CRAFT_ROBOT_ACTION_TURN,
	CRAFT_ROBOT_ACTION_DIG
} CraftRobotAction;

#define CRAFT_TYPE_ROBOT (craft_robot_get_type())
G_DECLARE_DERIVABLE_TYPE(CraftRobot, craft_robot, CRAFT, ROBOT, CraftEntity)

/**
 * CraftRobotClass:
 * @parent_class: the parent class
 * @call: (nullable): the robot's own API beyond the common one, for
 *   kinds a mod adds; leave @handled %FALSE for methods it does not know
 *
 * A robot.  Kinds differ by their #CraftRobotSpec; a subclass may add
 * methods to its API.
 */
struct _CraftRobotClass
{
	CraftEntityClass parent_class;

	GVariant *(*call) (CraftRobot      *self,
	                   CraftEntityTick *ctx,
	                   const gchar     *method,
	                   GVariant        *args,
	                   gboolean        *handled,
	                   GError         **error);

	/*< private >*/
	gpointer _reserved[7];
};

CraftRobot *
craft_robot_new(
	const CraftRobotSpec *spec,
	CraftItemRegistry    *items
);

void
craft_robot_attach(
	CraftRobot                *self,
	const gchar               *world_dir,
	const gchar               *rom_dir,
	const CraftComputerLimits *limits
);

const CraftRobotSpec *
craft_robot_get_spec(
	CraftRobot *self
);

CraftComputer *
craft_robot_get_computer(
	CraftRobot *self
);

CraftInventory *
craft_robot_get_inventory(
	CraftRobot *self
);

guint64
craft_robot_get_uid(
	CraftRobot *self
);

void
craft_robot_set_uid(
	CraftRobot *self,
	guint64     uid
);

const gchar *
craft_robot_get_owner(
	CraftRobot *self
);

void
craft_robot_set_owner(
	CraftRobot  *self,
	const gchar *owner
);

void
craft_robot_get_block(
	CraftRobot *self,
	gint       *block
);

void
craft_robot_place(
	CraftRobot *self,
	const gint *block,
	gint        facing
);

gint
craft_robot_get_facing(
	CraftRobot *self
);

gdouble
craft_robot_get_battery(
	CraftRobot *self
);

void
craft_robot_set_battery(
	CraftRobot *self,
	gdouble     wh
);

gdouble
craft_robot_charge(
	CraftRobot *self,
	gdouble     wh
);

guint
craft_robot_get_mode(
	CraftRobot *self
);

gboolean
craft_robot_keeps_modes(
	CraftRobot *self
);

gboolean
craft_robot_select_mode(
	CraftRobot *self,
	guint       mode
);

const gchar *
craft_robot_get_mode_label(
	CraftRobot *self,
	guint       mode
);

void
craft_robot_set_mode_label(
	CraftRobot  *self,
	guint        mode,
	const gchar *label
);

const gchar *
craft_robot_get_mode_program(
	CraftRobot *self,
	guint       mode
);

void
craft_robot_set_mode_program(
	CraftRobot  *self,
	guint        mode,
	const gchar *path
);

gboolean
craft_robot_check_pairing(
	CraftRobot  *self,
	const gchar *code
);

const gchar *
craft_robot_get_pairing(
	CraftRobot *self
);

void
craft_robot_set_pairing(
	CraftRobot  *self,
	const gchar *code
);

guint
craft_robot_slot_tool(
	CraftRobot *self
);

guint
craft_robot_slot_upgrade(
	CraftRobot *self,
	guint       n
);

guint
craft_robot_slot_disk(
	CraftRobot *self
);

gboolean
craft_robot_has_upgrade(
	CraftRobot  *self,
	const gchar *item
);

GVariant *
craft_robot_call(
	CraftRobot      *self,
	CraftEntityTick *ctx,
	const gchar     *method,
	GVariant        *args,
	GError         **error
);

void
craft_robot_start(
	CraftRobot *self
);

void
craft_robot_stop(
	CraftRobot *self
);

gboolean
craft_robot_moving_to(
	CraftRobot *self,
	const gint *block
);

gboolean
craft_robot_is_busy(
	CraftRobot *self
);

/* ── robot docks ─────────────────────────────────────────────────────── */

#define CRAFT_TYPE_ROBOT_DOCK (craft_robot_dock_get_type())
G_DECLARE_FINAL_TYPE(CraftRobotDock, craft_robot_dock, CRAFT, ROBOT_DOCK, CraftBlockEntity)

CraftBlockEntity *
craft_robot_dock_new(void);

void
craft_robot_dock_set_owner(
	CraftRobotDock *self,
	const gchar    *owner
);

G_END_DECLS

#endif /* CRAFT_ROBOT_H */
