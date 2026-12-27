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
 * @CRAFT_COMPUTER_VM_RUNNING: the program used its share of this tick and
 *   wants to go on: it is resumed with no event on the next tick (runtimes
 *   that can pause anywhere: tallow, crispy)
 *
 * What a runtime reports after running a program until it stops.
 */
typedef enum
{
	CRAFT_COMPUTER_VM_WAITING,
	CRAFT_COMPUTER_VM_HALTED,
	CRAFT_COMPUTER_VM_FAILED,
	CRAFT_COMPUTER_VM_RUNNING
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
 *   %NULL to start, or to go on after %CRAFT_COMPUTER_VM_RUNNING) until it
 *   waits again, ends or fails, executing at most @budget instructions; a
 *   runtime that can pause returns %CRAFT_COMPUTER_VM_RUNNING when the
 *   budget is used up, one that cannot fails ("too long without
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

gchar *
craft_computer_vm_lua_check(
	const gchar *text,
	const gchar *name
);

#define CRAFT_TYPE_COMPUTER_VM_TALLOW (craft_computer_vm_tallow_get_type())
G_DECLARE_FINAL_TYPE(CraftComputerVmTallow, craft_computer_vm_tallow, CRAFT, COMPUTER_VM_TALLOW, GObject)

CraftComputerVm *
craft_computer_vm_tallow_new(
	gsize max_memory
);

#define CRAFT_TYPE_COMPUTER_VM_CRISPY (craft_computer_vm_crispy_get_type())
G_DECLARE_FINAL_TYPE(CraftComputerVmCrispy, craft_computer_vm_crispy, CRAFT, COMPUTER_VM_CRISPY, GObject)

CraftComputerVm *
craft_computer_vm_crispy_new(
	const gchar *cache_dir,
	const gchar *include_dir
);

/* ── hosts: what a computer lives in ─────────────────────────────────── */

#define CRAFT_TYPE_COMPUTER_HOST (craft_computer_host_get_type())
G_DECLARE_INTERFACE(CraftComputerHost, craft_computer_host, CRAFT, COMPUTER_HOST, GObject)

/**
 * CraftComputerHostInterface:
 * @g_iface: the parent interface
 * @get_position: where the computer is now (the block a robot stands in,
 *   the player carrying a pocket computer)
 * @peripheral: the block entity a program reaches by @name ("front",
 *   "left" for a robot; %NULL: none); called during the computer's tick
 * @peripheral_names: (nullable): adds the names it has peripherals on to
 *   @names (owned strings)
 * @powered: whether the computer may run now (a robot's battery, a
 *   pocket computer's charge)
 * @changed: (nullable): the screen or state changed (whoever looks at it
 *   is told)
 * @describe: (nullable): adds the host's own lines and buttons to the
 *   computer's window (a robot's modes, battery and position)
 * @action: (nullable): a button of that window was pressed
 * @kind: (nullable): what the host is ("robot", "pocket"), for programs
 * @call: (nullable): the host's own API (`host.call(method, ...)` in a
 *   program: a robot's moves); leave @handled %FALSE for what it does not
 *   know
 *
 * A computer placed as a block is its own host.  A computer carried by
 * something else (a robot, a pocket computer in a player's inventory) is
 * given a host with craft_computer_set_host(): the host answers where it
 * is and what is next to it, and the computer keeps running the same
 * programs, files and modem.
 */
struct _CraftComputerHostInterface
{
	GTypeInterface g_iface;

	void              (*get_position)     (CraftComputerHost *self,
	                                       gint              *x,
	                                       gint              *y,
	                                       gint              *z);
	CraftBlockEntity *(*peripheral)       (CraftComputerHost *self,
	                                       CraftEntityTick   *ctx,
	                                       const gchar       *name);
	void              (*peripheral_names) (CraftComputerHost *self,
	                                       CraftEntityTick   *ctx,
	                                       GPtrArray         *names);
	gboolean          (*powered)          (CraftComputerHost *self);
	void              (*changed)          (CraftComputerHost *self);
	void              (*describe)         (CraftComputerHost *self,
	                                       GVariantDict      *props);
	void              (*action)           (CraftComputerHost *self,
	                                       const gchar       *id,
	                                       const gchar       *arg);
	GVariant         *(*call)             (CraftComputerHost *self,
	                                       CraftEntityTick   *ctx,
	                                       const gchar       *method,
	                                       GVariant          *args,
	                                       gboolean          *handled,
	                                       GError           **error);
	const gchar      *(*kind)             (CraftComputerHost *self);
};

void
craft_computer_host_get_position(
	CraftComputerHost *self,
	gint              *x,
	gint              *y,
	gint              *z
);

CraftBlockEntity *
craft_computer_host_peripheral(
	CraftComputerHost *self,
	CraftEntityTick   *ctx,
	const gchar       *name
);

void
craft_computer_host_peripheral_names(
	CraftComputerHost *self,
	CraftEntityTick   *ctx,
	GPtrArray         *names
);

gboolean
craft_computer_host_powered(
	CraftComputerHost *self
);

const gchar *
craft_computer_host_kind(
	CraftComputerHost *self
);

GVariant *
craft_computer_host_call(
	CraftComputer  *computer,
	const gchar    *method,
	GVariant       *args,
	GError        **error
);

/* ── the computer ────────────────────────────────────────────────────── */

#define CRAFT_TYPE_COMPUTER (craft_computer_get_type())
G_DECLARE_FINAL_TYPE(CraftComputer, craft_computer, CRAFT, COMPUTER, CraftBlockEntity)

/**
 * CraftComputerLimits:
 * @instructions: instructions a program may run between two yields (one
 *   tick's slice for runtimes that can pause)
 * @memory: bytes a program may use
 * @disk: bytes of files a computer may keep
 * @runtimes: the runtimes the server allows, a #CraftComputerRuntime mask
 * @default_runtime: the runtime a new computer gets
 * @real_time_clock: programs may read the real date and time
 * @shared_max: bytes the shared folder (/shared) may hold; 0: no shared
 *   folder
 * @shared_dir: (nullable) (type filename): the shared folder, inside the
 *   world (the server owns the string, for as long as it runs)
 * @native_cache: (nullable) (type filename): where crispy runtimes put
 *   compiled programs
 * @needs_power: a computer runs only while powered (server.computers.need_power)
 * @floppy: bytes of files a floppy disk holds (0.39)
 *
 * What the server allows one computer.
 */
typedef struct
{
	guint64      instructions;
	gsize        memory;
	gsize        disk;
	gsize        shelf;       /* more of them for each GB on disk shelves their owner has running (0.93) */
	gsize        shelf_most;  /* and no more than so many */
	guint        runtimes;
	guint        default_runtime;
	gboolean     real_time_clock;
	gsize        shared_max;
	const gchar *shared_dir;
	const gchar *native_cache;
	gboolean     needs_power;
	gsize        floppy;
} CraftComputerLimits;

/**
 * CraftComputerRuntime:
 * @CRAFT_COMPUTER_RUNTIME_LUA: sandboxed Lua (LuaJIT, the JIT off)
 * @CRAFT_COMPUTER_RUNTIME_TALLOW: sandboxed tallow (the suet VM)
 * @CRAFT_COMPUTER_RUNTIME_CRISPY: native C compiled by crispy: no
 *   sandbox, opt-in only
 *
 * The languages a computer can run; also flags, for what a server allows.
 */
typedef enum
{
	CRAFT_COMPUTER_RUNTIME_LUA    = 1 << 0,
	CRAFT_COMPUTER_RUNTIME_TALLOW = 1 << 1,
	CRAFT_COMPUTER_RUNTIME_CRISPY = 1 << 2
} CraftComputerRuntime;

const gchar *
craft_computer_runtime_to_string(
	CraftComputerRuntime runtime
);

CraftComputerRuntime
craft_computer_runtime_from_string(
	const gchar *name
);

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

void
craft_computer_set_id(
	CraftComputer *self,
	guint32        id
);

void
craft_computer_set_deadline(
	gint64 deadline
);

guint64
craft_computer_get_deferred_ticks(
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

gboolean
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

gsize
craft_computer_fs_free_at(
	CraftComputer *self,
	const gchar   *path
);

GPtrArray *
craft_computer_fs_list(
	CraftComputer  *self,
	const gchar    *path,
	GError        **error
);

gboolean
craft_computer_fs_exists(
	CraftComputer *self,
	const gchar   *path
);

gboolean
craft_computer_fs_is_dir(
	CraftComputer *self,
	const gchar   *path
);

gboolean
craft_computer_fs_is_read_only(
	CraftComputer *self,
	const gchar   *path
);

GBytes *
craft_computer_fs_read(
	CraftComputer  *self,
	const gchar    *path,
	GError        **error
);

gboolean
craft_computer_fs_write(
	CraftComputer  *self,
	const gchar    *path,
	const guint8   *data,
	gsize           len,
	gboolean        append,
	GError        **error
);

gboolean
craft_computer_fs_delete(
	CraftComputer  *self,
	const gchar    *path,
	GError        **error
);

gboolean
craft_computer_fs_make_dir(
	CraftComputer  *self,
	const gchar    *path,
	GError        **error
);

gboolean
craft_computer_real_time(
	CraftComputer  *self,
	gint64         *unix_ms,
	GError        **error
);

CraftComputerRuntime
craft_computer_get_runtime(
	CraftComputer *self
);

gboolean
craft_computer_set_runtime(
	CraftComputer         *self,
	CraftComputerRuntime   runtime,
	GError               **error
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

GVariant *
craft_computer_peripheral_call(
	CraftComputer  *self,
	const gchar    *side,
	const gchar    *method,
	GVariant       *args,
	GError        **error
);

CraftBlockEntity *
craft_computer_new(
	CraftItemRegistry *items
);

CraftItemRegistry *
craft_computer_get_items(
	CraftComputer *self
);

void
craft_computer_set_host(
	CraftComputer     *self,
	CraftComputerHost *host
);

CraftComputerHost *
craft_computer_get_host(
	CraftComputer *self
);

void
craft_computer_get_position(
	CraftComputer *self,
	gint          *x,
	gint          *y,
	gint          *z
);

GVariant *
craft_computer_net_call(
	CraftComputer  *self,
	const gchar    *op,
	GVariant       *args,
	GError        **error
);

gboolean
craft_computer_robot_send(
	CraftComputer  *self,
	const gchar    *robot,
	const gchar    *code,
	const gchar    *command,
	GVariant       *args,
	GError        **error
);

void
craft_computer_set_radio_base(
	CraftComputer *self,
	gint           range
);

gint
craft_computer_get_radio_range(
	CraftComputer *self
);

CraftEntityTick *
craft_computer_get_tick(
	CraftComputer *self
);

void
craft_computer_tick_hosted(
	CraftComputer   *self,
	CraftEntityTick *ctx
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

guint
craft_computer_websocket_open(
	CraftComputer  *self,
	const gchar    *url,
	GError        **error
);

gboolean
craft_computer_websocket_send(
	CraftComputer  *self,
	guint           id,
	const guint8   *data,
	gsize           len,
	GError        **error
);

void
craft_computer_websocket_close(
	CraftComputer *self,
	guint          id
);

gboolean
craft_computer_websocket_is_open(
	CraftComputer *self,
	guint          id
);

G_END_DECLS

#endif /* CRAFT_COMPUTER_H */
