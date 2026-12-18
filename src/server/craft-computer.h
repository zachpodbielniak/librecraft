/* craft-computer.h - programmable computers and their runtimes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_COMPUTER_H
#define CRAFT_COMPUTER_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-block-entity.h"

G_BEGIN_DECLS

/**
 * CRAFT_TERM_WIDTH:
 *
 * Columns of a computer's terminal.
 */
#define CRAFT_TERM_WIDTH  (51)

/**
 * CRAFT_TERM_HEIGHT:
 *
 * Rows of a computer's terminal.
 */
#define CRAFT_TERM_HEIGHT (19)

/**
 * CraftComputerVmStatus:
 * @CRAFT_COMPUTER_VM_WAITING: the program waits for an event (with an
 *   optional filter: only events of that name wake it)
 * @CRAFT_COMPUTER_VM_HALTED: the program ended (the computer turns off)
 * @CRAFT_COMPUTER_VM_FAILED: the program raised an error, or ran too long
 *   without yielding, or ran out of memory
 *
 * What a runtime reports after running a program until it stops.
 */
typedef enum
{
	CRAFT_COMPUTER_VM_WAITING,
	CRAFT_COMPUTER_VM_HALTED,
	CRAFT_COMPUTER_VM_FAILED
} CraftComputerVmStatus;

typedef struct _CraftComputer CraftComputer;

#define CRAFT_TYPE_COMPUTER_VM (craft_computer_vm_get_type())
G_DECLARE_INTERFACE(CraftComputerVm, craft_computer_vm, CRAFT, COMPUTER_VM, GObject)

/**
 * CraftComputerVmInterface:
 * @parent_iface: the parent interface
 * @boot: loads the BIOS (a program in the runtime's language) for
 *   @computer; the host API binds to it
 * @resume: runs the program with @event (`(sav)`: name and arguments, or
 *   %NULL to start) until it waits again, ends or fails, executing at most
 *   @budget instructions (going past is a failure: "too long without
 *   yielding"); a waiting program's filter goes to @filter
 *
 * A sandboxed language runtime for computers.  Runtimes run only what
 * the host API gives them: no files, network or processes of the server.
 */
struct _CraftComputerVmInterface
{
	GTypeInterface parent_iface;

	gboolean              (*boot)   (CraftComputerVm  *self,
	                                 CraftComputer    *computer,
	                                 const gchar      *bios,
	                                 GError          **error);
	CraftComputerVmStatus (*resume) (CraftComputerVm  *self,
	                                 GVariant         *event,
	                                 guint64           budget,
	                                 gchar           **filter,
	                                 gchar           **message);
};

gboolean
craft_computer_vm_boot(
	CraftComputerVm  *self,
	CraftComputer    *computer,
	const gchar      *bios,
	GError          **error
);

CraftComputerVmStatus
craft_computer_vm_resume(
	CraftComputerVm  *self,
	GVariant         *event,
	guint64           budget,
	gchar           **filter,
	gchar           **message
);

#define CRAFT_TYPE_COMPUTER_VM_LUA (craft_computer_vm_lua_get_type())
G_DECLARE_FINAL_TYPE(CraftComputerVmLua, craft_computer_vm_lua, CRAFT, COMPUTER_VM_LUA, GObject)

CraftComputerVm *
craft_computer_vm_lua_new(
	gsize max_memory
);

/* ── the computer ────────────────────────────────────────────────────── */

#define CRAFT_TYPE_COMPUTER (craft_computer_get_type())
G_DECLARE_FINAL_TYPE(CraftComputer, craft_computer, CRAFT, COMPUTER, CraftBlockEntity)

/**
 * CraftComputerLimits:
 * @instructions: instructions a program may run between two yields
 * @memory: bytes a program may use
 * @disk: bytes of files a computer may keep
 *
 * What the server allows one computer.
 */
typedef struct
{
	guint64 instructions;
	gsize   memory;
	gsize   disk;
} CraftComputerLimits;

void
craft_computer_configure(
	CraftComputer             *self,
	const gchar               *world_dir,
	const gchar               *rom_dir,
	const CraftComputerLimits *limits
);

guint32
craft_computer_get_id(
	CraftComputer *self
);

gboolean
craft_computer_is_on(
	CraftComputer *self
);

void
craft_computer_turn_on(
	CraftComputer *self
);

void
craft_computer_queue_event(
	CraftComputer *self,
	GVariant      *event
);

void
craft_computer_input(
	CraftComputer *self,
	const gchar   *kind,
	const gchar   *value
);

gchar *
craft_computer_get_screen(
	CraftComputer *self
);

/* the host API, called by runtimes on the computer's tick */

void
craft_computer_term_write(
	CraftComputer *self,
	const gchar   *text
);

void
craft_computer_term_clear(
	CraftComputer *self,
	gboolean       line_only
);

void
craft_computer_term_set_cursor(
	CraftComputer *self,
	gint           x,
	gint           y
);

void
craft_computer_term_get_cursor(
	CraftComputer *self,
	gint          *x,
	gint          *y
);

void
craft_computer_term_scroll(
	CraftComputer *self,
	gint           lines
);

gchar *
craft_computer_fs_resolve(
	CraftComputer  *self,
	const gchar    *path,
	gboolean        writing,
	GError        **error
);

gsize
craft_computer_fs_used(
	CraftComputer *self
);

gsize
craft_computer_fs_free(
	CraftComputer *self
);

guint
craft_computer_start_timer(
	CraftComputer *self,
	gdouble        seconds
);

gdouble
craft_computer_get_clock(
	CraftComputer *self
);

void
craft_computer_shutdown(
	CraftComputer *self,
	gboolean       reboot
);

GPtrArray *
craft_computer_peripheral_names(
	CraftComputer *self
);

CraftBlockEntity *
craft_computer_peripheral(
	CraftComputer *self,
	const gchar   *side
);

CraftBlockEntity *
craft_computer_new(
	CraftItemRegistry *items
);

CraftItemRegistry *
craft_computer_get_items(
	CraftComputer *self
);

gboolean
craft_computer_modem_open(
	CraftComputer *self,
	guint          channel,
	gboolean       open
);

gboolean
craft_computer_modem_is_open(
	CraftComputer *self,
	guint          channel
);

gboolean
craft_computer_modem_transmit(
	CraftComputer *self,
	guint          channel,
	guint          reply,
	const gchar   *message
);

guint
craft_computer_http_get(
	CraftComputer  *self,
	const gchar    *url,
	GError        **error
);

G_END_DECLS

#endif /* CRAFT_COMPUTER_H */
