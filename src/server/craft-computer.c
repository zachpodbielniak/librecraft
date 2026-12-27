/* craft-computer.c - programmable computers
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A computer is a block entity with a terminal (51 x 19 characters), a
 * folder of its own (computers/<id>/ in the world, under a quota, with
 * the read-only rom/ of the game data mounted inside), an event queue and
 * a sandboxed runtime (CraftComputerVm) running its BIOS.
 *
 * It runs on its region's tick.  Every tick it turns due timers into
 * events and resumes the program with each queued event it waits for,
 * up to a few events a tick.  A program must yield (wait for an event)
 * within the instruction budget, or it is stopped: computers can never
 * hold up the server.  The runtime's state is not saved; a computer that
 * was on boots again when its chunk loads, and its files stay.
 *
 * The host API below is the whole world a program sees.  Runtimes bind
 * it to their language; it is the same for all of them.
 */

#include "craft-server-private.h"

#include <glib/gstdio.h>

/* the region budget's deadline on this thread (craft_computer_set_deadline()) */
static __thread gint64 region_deadline = 0;

#define EVENTS_PER_TICK (32)
#define QUEUE_MAX       (256)
#define TICKS_PER_SEC   (20.0)

/*
 * Fix: CWE-770 / CWE-400 - limits the count-only queue never had:
 * QUEUE_MAX_BYTES caps what queued events may hold (256 events of 64 KiB
 * each, times many computers, was host memory a program could pin),
 * TRANSMITS_PER_TICK caps modem sends (the global queue grew without
 * bound while delivery drains 1024 a tick), TICK_USEC stops a computer
 * from running further events in a tick once it has used its share of the
 * tick, TERM_WRITE_MAX caps the bytes one terminal write looks at, and
 * MAX_DEPTH is deeper than any path (512 bytes) can reach.
 */
#define QUEUE_MAX_BYTES (1 << 20)
#define TRANSMITS_PER_TICK (16)
#define TICK_USEC       (25 * 1000)
#define TERM_WRITE_MAX  (1024)
#define MAX_DEPTH       (300)
#define ENTRY_COST      (512)   /* what a file or directory counts against a quota, besides its bytes */

/*
 * Fix: CWE-362 Race Condition - regions tick in parallel, so two computers
 * in different regions may write the one shared folder at once; each
 * measured the folder, saw room, and both wrote.  Checking and writing in
 * the shared folder happen under this lock (the computers' own folders
 * have one writer, their computer's region thread).
 */
static GMutex shared_lock;

typedef struct
{
	guint   id;
	guint64 due;
} Timer;

struct _CraftComputer
{
	CraftBlockEntity   parent_instance;

	CraftItemRegistry *items;          /* (owned) */
	guint32            id;
	gboolean           on;
	gchar             *world_dir;
	gchar             *rom_dir;
	gchar             *shared_dir;     /* (nullable) the shared folder, when granted */
	gchar             *native_cache;   /* (nullable) where crispy programs are compiled */
	CraftComputerLimits limits;        /* its string fields are not used: see the copies above */
	gint64                shelved_at;
	gsize                 shelved;   /* bytes more, by its owner's disk shelves (0.93) */
	guint64       deferred;            /* ticks its program waited for the region's budget */
	CraftPowerFlow power;              /* what its power supply got last tick */
	gboolean      unpowered;           /* waiting for power (said so on its screen) */
	CraftComputerRuntime runtime;      /* what it runs (saved) */
	gboolean           runtime_set;    /* chosen (or loaded), not just the default */
	gboolean           running;        /* the program paused mid-run and goes on next tick */

	CraftComputerVm   *vm;             /* (owned) (nullable) while running */
	gchar             *filter;         /* (nullable) what the program waits for */
	GQueue            *events;         /* (element-type GVariant) `(sav)` */
	GArray            *timers;         /* (element-type Timer) */
	guint              next_timer;
	guint64            ticks;
	gboolean           halt;           /* the program asked to stop */
	gboolean           reboot;         /* ...and start again */

	gunichar           screen[CRAFT_TERM_HEIGHT][CRAFT_TERM_WIDTH];
	gint               cx;
	gint               cy;
	gboolean           screen_dirty;

	CraftEntityTick   *ctx;            /* (unowned) set during a tick only */
	CraftServer       *net_server;     /* (unowned) the server of the last tick: it outlives its computers */

	GHashTable        *channels;       /* open modem channels */
	GArray            *http_times;     /* (element-type gint64) recent request times, for the rate */
	guint              next_request;
	GHashTable        *sockets;        /* open websocket ids (the http thread holds the connections) */
	gsize              queue_bytes;    /* what the queued events hold */
	guint              transmits;      /* modem sends this tick */
	gboolean           untouched;      /* never on yet: its programs can only be its owner's */

	CraftComputerHost *host;           /* (unowned) (nullable) what carries it: a robot, a pocket computer */

	GHashTable        *net;            /* (nullable) cable network name → block key (gint64), 0.39 */
	guint64            net_tick;       /* its tick when @net was found */
	gint               radio_range;    /* the reach of the best radio next to it (0: none), 0.39 */
	gint               radio_base;     /* a radio of its own (a pocket computer's), 0.39 */
};

static void craft_computer_power_init (CraftPowerDeviceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftComputer, craft_computer, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_computer_power_init))

/* ── power (0.25): a load of data/power.yaml's "computer" ────────────── */

static const CraftPowerSpec *
computer_spec(void)
{
	CraftPowerTable *table = craft_power_table_get_default();

	return (table != NULL) ? craft_power_table_get_spec(table, "computer") : NULL;
}

static guint
computer_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	const CraftPowerSpec *spec = computer_spec();

	(void)dev;
	if (spec == NULL)
		return 0;
	memset(ports, 0, sizeof(CraftPowerPort) * 2);
	ports[0].role = CRAFT_POWER_ROLE_LOAD;
	ports[0].current = spec->current;
	ports[0].min_voltage = spec->min_voltage;
	ports[0].max_voltage = spec->max_voltage;
	ports[0].faces = CRAFT_POWER_FACES_ALL;
	return 1;
}

/* its watts while on, nothing while off */
static gdouble
computer_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	const CraftPowerSpec *spec = computer_spec();

	(void)port;
	(void)dt;
	return (spec != NULL && CRAFT_COMPUTER(dev)->on) ? spec->watts : 0.0;
}

static void
computer_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	(void)port;
	(void)dt;
	CRAFT_COMPUTER(dev)->power = *flow;
}

static void
craft_computer_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = computer_ports;
	iface->want = computer_want;
	iface->settle = computer_settle;
}

/*
 * powered:
 *
 * Whether the computer may run this tick: it got 90 % of its watts, or
 * the server does not ask computers for power, or there is no power table.
 */
static gboolean
powered(
	CraftComputer *self
){
	const CraftPowerSpec *spec = computer_spec();

	/* a carried computer runs on what its host has (a robot's battery) */
	if (self->host != NULL)
		return craft_computer_host_powered(self->host);
	if (!self->limits.needs_power || spec == NULL || spec->watts <= 0.0)
		return TRUE;
	return self->power.given >= spec->watts * 0.9;
}

/* ── hosts ───────────────────────────────────────────────────────────── */

G_DEFINE_INTERFACE(CraftComputerHost, craft_computer_host, G_TYPE_OBJECT)

static void
craft_computer_host_default_init(
	CraftComputerHostInterface *iface
){
	(void)iface;
}

/**
 * craft_computer_host_get_position:
 * @self: a host
 * @x: (out): block x
 * @y: (out): block y
 * @z: (out): block z
 */
void
craft_computer_host_get_position(
	CraftComputerHost *self,
	gint              *x,
	gint              *y,
	gint              *z
){
	g_return_if_fail(CRAFT_IS_COMPUTER_HOST(self));
	CRAFT_COMPUTER_HOST_GET_IFACE(self)->get_position(self, x, y, z);
}

/**
 * craft_computer_host_peripheral:
 * @self: a host
 * @ctx: the tick it runs in
 * @name: a peripheral's name
 *
 * Returns: (transfer none) (nullable): the block entity called @name
 */
CraftBlockEntity *
craft_computer_host_peripheral(
	CraftComputerHost *self,
	CraftEntityTick   *ctx,
	const gchar       *name
){
	CraftComputerHostInterface *iface;

	g_return_val_if_fail(CRAFT_IS_COMPUTER_HOST(self), NULL);
	iface = CRAFT_COMPUTER_HOST_GET_IFACE(self);
	return (iface->peripheral != NULL) ? iface->peripheral(self, ctx, name) : NULL;
}

/**
 * craft_computer_host_peripheral_names:
 * @self: a host
 * @ctx: the tick it runs in
 * @names: (element-type utf8): where to add the names (owned strings)
 */
void
craft_computer_host_peripheral_names(
	CraftComputerHost *self,
	CraftEntityTick   *ctx,
	GPtrArray         *names
){
	CraftComputerHostInterface *iface;

	g_return_if_fail(CRAFT_IS_COMPUTER_HOST(self));
	iface = CRAFT_COMPUTER_HOST_GET_IFACE(self);
	if (iface->peripheral_names != NULL)
		iface->peripheral_names(self, ctx, names);
}

/**
 * craft_computer_host_powered:
 * @self: a host
 *
 * Returns: whether the computer it carries may run (no method: always)
 */
gboolean
craft_computer_host_powered(
	CraftComputerHost *self
){
	CraftComputerHostInterface *iface;

	g_return_val_if_fail(CRAFT_IS_COMPUTER_HOST(self), FALSE);
	iface = CRAFT_COMPUTER_HOST_GET_IFACE(self);
	return (iface->powered != NULL) ? iface->powered(self) : TRUE;
}

/**
 * craft_computer_host_kind:
 * @self: a host
 *
 * Returns: (nullable): what it is ("robot", "pocket"), or %NULL
 */
const gchar *
craft_computer_host_kind(
	CraftComputerHost *self
){
	CraftComputerHostInterface *iface;

	g_return_val_if_fail(CRAFT_IS_COMPUTER_HOST(self), NULL);
	iface = CRAFT_COMPUTER_HOST_GET_IFACE(self);
	return (iface->kind != NULL) ? iface->kind(self) : NULL;
}

/**
 * craft_computer_host_call:
 * @computer: a computer (during its tick)
 * @method: a method of its host's API
 * @args: (nullable): the arguments
 * @error: return location for a #GError
 *
 * What a program's `host.call(method, ...)` does: its host's own API (a
 * robot's moves and digs).  A computer with no host, or a host without
 * the method, fails.
 *
 * Returns: (transfer full) (nullable): the answer
 */
GVariant *
craft_computer_host_call(
	CraftComputer  *computer,
	const gchar    *method,
	GVariant       *args,
	GError        **error
){
	CraftComputerHostInterface *iface;
	gboolean handled = FALSE;
	GVariant *out;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(computer), NULL);
	if (computer->host == NULL || computer->ctx == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "this computer has no host API");
		return NULL;
	}
	iface = CRAFT_COMPUTER_HOST_GET_IFACE(computer->host);
	if (iface->call == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "this computer has no host API");
		return NULL;
	}
	out = iface->call(computer->host, computer->ctx, method, args, &handled, error);
	if (!handled && (error == NULL || *error == NULL))
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no such method");
	return out;
}

/* the screen or state changed: a block tells the windows open on it, a host its own */
static void
notify_changed(
	CraftComputer *self
){
	if (self->host != NULL)
	{
		CraftComputerHostInterface *iface = CRAFT_COMPUTER_HOST_GET_IFACE(self->host);

		if (iface->changed != NULL)
			iface->changed(self->host);
		return;
	}
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
}

/* ── the runtime interface ───────────────────────────────────────────── */

G_DEFINE_INTERFACE(CraftComputerVm, craft_computer_vm, G_TYPE_OBJECT)

static void
craft_computer_vm_default_init(
	CraftComputerVmInterface *iface
){
	(void)iface;
}

/**
 * craft_computer_vm_boot:
 * @self: a runtime
 * @computer: the computer it runs for (its host API)
 * @bios: the BIOS source
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the BIOS loaded
 */
gboolean
craft_computer_vm_boot(
	CraftComputerVm  *self,
	CraftComputer    *computer,
	const gchar      *bios,
	GError          **error
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER_VM(self), FALSE);
	return CRAFT_COMPUTER_VM_GET_IFACE(self)->boot(self, computer, bios, error);
}

/**
 * craft_computer_vm_resume:
 * @self: a booted runtime
 * @event: (nullable): the event `(sav)`, %NULL for the first run
 * @budget: instructions it may run before it must wait again
 * @filter: (out) (transfer full) (optional) (nullable): what it waits for
 * @message: (out) (transfer full) (optional) (nullable): why it failed
 *
 * Returns: whether it waits, ended or failed
 */
CraftComputerVmStatus
craft_computer_vm_resume(
	CraftComputerVm  *self,
	GVariant         *event,
	guint64           budget,
	gchar           **filter,
	gchar           **message
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER_VM(self), CRAFT_COMPUTER_VM_FAILED);
	return CRAFT_COMPUTER_VM_GET_IFACE(self)->resume(self, event, budget, filter, message);
}

/* ── lifecycle ───────────────────────────────────────────────────────── */

static void
stop_vm(
	CraftComputer *self
){
	/*
	 * Its websockets: the http thread holds them.  They are closed now,
	 * with the server of the tick that is running or of the last one.
	 *
	 * Fix: CWE-404 Improper Resource Shutdown - outside a tick (a player
	 * rebooting the computer, switching its runtime, its chunk unloading)
	 * there was no server at hand, the computer forgot its sockets, and
	 * the connections stayed open on the http thread until the far end
	 * happened to say something: a quiet one never.  Each boot opened up
	 * to four more and the computer's own limit no longer counted them.
	 */
	if (g_hash_table_size(self->sockets) > 0)
	{
		CraftServer *server = (self->ctx != NULL) ? self->ctx->server : self->net_server;

		if (server != NULL)
			craft_computer_net_websocket_close_all(server, self->id);
	}
	g_hash_table_remove_all(self->sockets);
	/* nor does it listen on the game's own net any more (0.84) */
	{
		CraftServer *server = (self->ctx != NULL) ? self->ctx->server : self->net_server;

		if (server != NULL && self->id != 0)
			craft_internet_stopped(server, CRAFT_NET_COMPUTER_ID(self->id));
	}
	self->running = FALSE;
	g_clear_object(&self->vm);
	g_clear_pointer(&self->filter, g_free);
	g_queue_clear_full(self->events, (GDestroyNotify)g_variant_unref);
	self->queue_bytes = 0;
	g_array_set_size(self->timers, 0);
}

static void
craft_computer_dispose(
	GObject *object
){
	CraftComputer *self = CRAFT_COMPUTER(object);

	stop_vm(self);
	g_clear_object(&self->items);
	G_OBJECT_CLASS(craft_computer_parent_class)->dispose(object);
}

static void
craft_computer_finalize(
	GObject *object
){
	CraftComputer *self = CRAFT_COMPUTER(object);

	g_clear_pointer(&self->net, g_hash_table_unref);

	g_queue_free(self->events);
	g_array_unref(self->timers);
	g_hash_table_unref(self->channels);
	g_array_unref(self->http_times);
	g_hash_table_unref(self->sockets);
	g_free(self->world_dir);
	g_free(self->rom_dir);
	g_free(self->shared_dir);
	g_free(self->native_cache);
	g_free(self->filter);
	G_OBJECT_CLASS(craft_computer_parent_class)->finalize(object);
}

/* writes a whole line of the terminal, for messages from the host */
static void
term_line(
	CraftComputer *self,
	const gchar   *text
){
	if (self->cx > 0)
	{
		self->cx = 0;
		self->cy++;
	}
	if (self->cy >= CRAFT_TERM_HEIGHT)
	{
		craft_computer_term_scroll(self, self->cy - CRAFT_TERM_HEIGHT + 1);
		self->cy = CRAFT_TERM_HEIGHT - 1;
	}
	craft_computer_term_write(self, text);
	self->cx = 0;
	self->cy++;
}

/*
 * run:
 *
 * Resumes the program with @event and handles how it stopped.
 */
static void
run(
	CraftComputer *self,
	GVariant      *event
){
	g_autofree gchar *message = NULL;
	CraftComputerVmStatus status;

	g_clear_pointer(&self->filter, g_free);
	status = craft_computer_vm_resume(self->vm, event, self->limits.instructions, &self->filter, &message);
	if (self->halt)
	{
		/* os.shutdown() or os.reboot(): a reboot boots on the next tick */
		self->halt = FALSE;
		stop_vm(self);
		self->on = self->reboot;
		self->reboot = FALSE;
		notify_changed(self);
		return;
	}
	if (status == CRAFT_COMPUTER_VM_WAITING)
		return;
	if (status == CRAFT_COMPUTER_VM_RUNNING)
	{
		/* paused with its slice used up: it goes on next tick, events wait */
		self->running = TRUE;
		return;
	}
	if (status == CRAFT_COMPUTER_VM_FAILED)
		term_line(self, message != NULL ? message : "the program failed");
	stop_vm(self);
	self->on = FALSE;
	notify_changed(self);
}

/*
 * new_vm:
 *
 * A fresh runtime of the computer's kind and its BIOS (from the game
 * data: data/computers/bios.lua, tallow/bios.tlw, crispy/bios.c), or
 * %NULL with @error when the server does not run that kind.
 */
static CraftComputerVm *
new_vm(
	CraftComputer  *self,
	gchar         **bios,
	GError        **error
){
	g_autofree gchar *data = g_path_get_dirname(self->rom_dir);
	g_autofree gchar *path = NULL;
	g_autoptr(CraftComputerVm) vm = NULL;

	if ((self->limits.runtimes & self->runtime) == 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_DENIED, "this server does not run %s computers",
		            craft_computer_runtime_to_string(self->runtime));
		return NULL;
	}
	switch (self->runtime)
	{
	case CRAFT_COMPUTER_RUNTIME_TALLOW:
		path = g_build_filename(data, "tallow", "bios.tlw", NULL);
		vm = craft_computer_vm_tallow_new(self->limits.memory);
		break;
	case CRAFT_COMPUTER_RUNTIME_CRISPY:
	{
		g_autofree gchar *include = g_build_filename(data, "crispy", NULL);

		path = g_build_filename(data, "crispy", "bios.c", NULL);
		vm = craft_computer_vm_crispy_new(self->native_cache, include);
		break;
	}
	case CRAFT_COMPUTER_RUNTIME_LUA:
	default:
		path = g_build_filename(data, "bios.lua", NULL);
		vm = craft_computer_vm_lua_new(self->limits.memory);
		break;
	}
	if (vm == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "%s computers are not available in this build",
		            craft_computer_runtime_to_string(self->runtime));
		return NULL;
	}
	if (!g_file_get_contents(path, bios, NULL, NULL))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "no BIOS: the game data is incomplete");
		return NULL;
	}
	return g_steal_pointer(&vm);
}

/* the BIOS from the game data, booted in a fresh runtime */
static void
boot(
	CraftComputer *self
){
	g_autofree gchar *bios = NULL;
	g_autoptr(GError) error = NULL;

	craft_computer_term_clear(self, FALSE);
	craft_computer_term_set_cursor(self, 1, 1);
	self->vm = new_vm(self, &bios, &error);
	if (self->vm == NULL)
	{
		term_line(self, error->message);
		self->on = FALSE;
		notify_changed(self);
		return;
	}
	if (!craft_computer_vm_boot(self->vm, self, bios, &error))
	{
		term_line(self, error->message);
		stop_vm(self);
		self->on = FALSE;
		notify_changed(self);
		return;
	}
	run(self, NULL);
}

static void
craft_computer_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftComputer *self = CRAFT_COMPUTER(entity);
	gint64 started = g_get_monotonic_time();
	guint n;
	guint i;

	self->ticks++;
	self->transmits = 0;
	if (ctx != NULL)
		self->net_server = ctx->server;
	if (!self->on)
		return;
	self->ctx = ctx;

	/* once a second: where it is on the game's own net (0.84) */
	if ((self->ticks % 20 == 1 || self->vm == NULL) && ctx != NULL && self->id != 0)
	{
		CraftNetHostReport net;
		const gchar *kind = (self->host != NULL) ? craft_computer_host_kind(self->host) : NULL;

		memset(&net, 0, sizeof(net));
		net.kind = (self->host == NULL) ? CRAFT_NET_HOST_COMPUTER : g_strcmp0(kind, "robot") == 0 ? CRAFT_NET_HOST_ROBOT : CRAFT_NET_HOST_POCKET;
		net.id = CRAFT_NET_COMPUTER_ID(self->id);
		net.computer = self->id;
		net.wireless = self->host != NULL;
		net.owner = craft_block_entity_get_owner(entity);
		net.made = self->untouched;
		self->untouched = FALSE;
		net.name = (kind != NULL) ? kind : "computer";
		craft_computer_get_position(self, &net.at[0], &net.at[1], &net.at[2]);
		craft_internet_host(ctx->server, &net);
	}
	/* now and then: the best radio next to it sets how far it reaches (0.39) */
	if (self->ticks % 20 == 1)
	{
		g_autoptr(GPtrArray) names = craft_computer_peripheral_names(self);
		guint r;

		self->radio_range = self->radio_base;
		for (r = 0; r < names->len; r++)
		{
			CraftBlockEntity *e = craft_computer_peripheral(self, g_ptr_array_index(names, r));

			if (e != NULL && CRAFT_IS_RADIO(e) && !craft_radio_is_relay(CRAFT_RADIO(e)))
				self->radio_range = MAX(self->radio_range, craft_radio_get_range(CRAFT_RADIO(e)));
		}
	}

	/*
	 * Fix: CWE-400 Uncontrolled Resource Consumption - booting runs the
	 * program's first slice, and a program that ends (or crashes) on its own
	 * boots again every tick, so it went around the region's budget (the
	 * check below only covers a program already running).  A boot waits for
	 * the next tick like any other turn.
	 */
	if (self->vm == NULL && region_deadline != 0 && started >= region_deadline)
	{
		self->deferred++;
		self->ctx = NULL;
		return;
	}

	/* without power the program waits (a boot too), and carries on when it is back */
	if (!powered(self))
	{
		if (!self->unpowered)
		{
			self->unpowered = TRUE;
			if (self->vm != NULL)
				term_line(self, "-- power lost: waiting --");
			/* (0.97) one that never had any stood there with an empty screen */
			else
			{
				craft_computer_term_clear(self, FALSE);
				craft_computer_term_set_cursor(self, 1, 1);
				term_line(self, "No power.");
				term_line(self, "Join this computer by AC wire to a generator");
				term_line(self, "that runs (120 W): it starts by itself.");
				term_line(self, "Power does not go through machines: lead the");
				term_line(self, "wire around a rack or a desk, not into it.");
			}
			self->screen_dirty = TRUE;
		}
		self->ctx = NULL;
		if (self->screen_dirty)
		{
			self->screen_dirty = FALSE;
			notify_changed(self);
		}
		return;
	}
	self->unpowered = FALSE;

	/* 1. start (or restart) */
	if (self->vm == NULL)
		boot(self);

	/* 2. due timers become events */
	for (i = 0; self->vm != NULL && i < self->timers->len;)
	{
		Timer *t = &g_array_index(self->timers, Timer, i);

		if (t->due <= self->ticks)
		{
			craft_computer_queue_event(self, g_variant_new_parsed("('timer', [<%u>])", t->id));
			g_array_remove_index(self->timers, i);
		}
		else
		{
			i++;
		}
	}

	/* the region's budget is spent: the program waits for the next tick */
	if (self->vm != NULL && region_deadline != 0 && started >= region_deadline &&
	    (self->running || !g_queue_is_empty(self->events)))
	{
		self->deferred++;
		self->ctx = NULL;
		return;
	}

	/* 3. a program paused mid-run (tallow, crispy) goes on first; events wait while it runs */
	if (self->vm != NULL && self->running)
	{
		self->running = FALSE;
		run(self, NULL);
	}

	/* 4. resume with what it waits for (others are dropped, as the filter asks) */
	for (n = 0; n < EVENTS_PER_TICK && self->vm != NULL && !self->running && !g_queue_is_empty(self->events); n++)
	{
		g_autoptr(GVariant) event = g_queue_pop_head(self->events);
		const gchar *name;

		self->queue_bytes -= MIN(self->queue_bytes, g_variant_get_size(event));
		g_variant_get_child(event, 0, "&s", &name);
		if (self->filter != NULL && g_strcmp0(name, self->filter) != 0 && g_strcmp0(name, "terminate") != 0)
			continue;
		run(self, event);
		/* Fix: CWE-400 - 32 events x the instruction budget is a whole tick; the rest wait for the next */
		if (g_get_monotonic_time() - started > TICK_USEC ||
		    (region_deadline != 0 && g_get_monotonic_time() >= region_deadline))
			break;
	}
	self->ctx = NULL;
	if (self->screen_dirty)
	{
		self->screen_dirty = FALSE;
		notify_changed(self);
	}
}

static void
craft_computer_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftComputer *self = CRAFT_COMPUTER(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_computer_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "id", "u", self->id);
	g_variant_dict_insert(state, "on", "b", self->on);
	g_variant_dict_insert(state, "untouched", "b", self->untouched);
	g_variant_dict_insert(state, "runtime", "s", craft_computer_runtime_to_string(self->runtime));
}

static void
craft_computer_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftComputer *self = CRAFT_COMPUTER(entity);
	const gchar *runtime = NULL;

	CRAFT_BLOCK_ENTITY_CLASS(craft_computer_parent_class)->load(entity, state);
	g_variant_lookup(state, "id", "u", &self->id);
	g_variant_lookup(state, "on", "b", &self->on);
	/* (one saved before 0.84 says nothing: it may have been anybody's) */
	self->untouched = FALSE;
	g_variant_lookup(state, "untouched", "b", &self->untouched);
	/* computers saved before 0.9 have none: they were all Lua */
	if (g_variant_lookup(state, "runtime", "&s", &runtime))
		self->runtime = craft_computer_runtime_from_string(runtime);
	else
		self->runtime = CRAFT_COMPUTER_RUNTIME_LUA;
	self->runtime_set = TRUE;
}

static void
craft_computer_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftComputer *self = CRAFT_COMPUTER(entity);
	GVariantBuilder lines;
	gint y;

	g_variant_builder_init(&lines, G_VARIANT_TYPE("as"));
	for (y = 0; y < CRAFT_TERM_HEIGHT; y++)
	{
		gchar buf[CRAFT_TERM_WIDTH * 4 + 1];
		gchar *o = buf;
		gint x;

		for (x = 0; x < CRAFT_TERM_WIDTH; x++)
			o += g_unichar_to_utf8(self->screen[y][x], o);
		*o = '\0';
		g_variant_builder_add(&lines, "s", buf);
	}
	g_variant_dict_insert_value(props, "term", g_variant_builder_end(&lines));
	g_variant_dict_insert(props, "cursor", "(ii)", self->cx, self->cy);
	g_variant_dict_insert(props, "on", "b", self->on);
	g_variant_dict_insert(props, "id", "u", self->id);
	g_variant_dict_insert(props, "runtime", "s", craft_computer_runtime_to_string(self->runtime));
	/* a robot's window adds its modes, battery and buttons (0.40) */
	if (self->host != NULL)
	{
		CraftComputerHostInterface *iface = CRAFT_COMPUTER_HOST_GET_IFACE(self->host);

		if (iface->describe != NULL)
			iface->describe(self->host, props);
	}
}

/* a button in a carried computer's window goes to its host (a robot's panel) */
static void
craft_computer_action(
	CraftBlockEntity *entity,
	const gchar      *id,
	const gchar      *arg
){
	CraftComputer *self = CRAFT_COMPUTER(entity);
	CraftComputerHostInterface *iface;

	if (self->host == NULL)
		return;
	iface = CRAFT_COMPUTER_HOST_GET_IFACE(self->host);
	if (iface->action != NULL)
		iface->action(self->host, id, arg);
}

static void
craft_computer_class_init(
	CraftComputerClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = craft_computer_dispose;
	G_OBJECT_CLASS(klass)->finalize = craft_computer_finalize;
	be->kind = "computer";
	be->tick = craft_computer_tick;
	be->save = craft_computer_save;
	be->load = craft_computer_load;
	be->describe = craft_computer_describe;
	be->action = craft_computer_action;
}

static void
craft_computer_init(
	CraftComputer *self
){
	self->events = g_queue_new();
	self->channels = g_hash_table_new(g_direct_hash, g_direct_equal);
	self->http_times = g_array_new(FALSE, FALSE, sizeof(gint64));
	self->next_request = 1;
	self->sockets = g_hash_table_new(g_direct_hash, g_direct_equal);
	self->runtime = CRAFT_COMPUTER_RUNTIME_LUA;
	self->limits.runtimes = CRAFT_COMPUTER_RUNTIME_LUA;
	self->limits.default_runtime = CRAFT_COMPUTER_RUNTIME_LUA;
	self->timers = g_array_new(FALSE, FALSE, sizeof(Timer));
	self->next_timer = 1;
	self->id = g_random_int();
	self->untouched = TRUE;
	self->limits.instructions = 100000;
	self->limits.memory = 1 << 20;
	self->limits.disk = 2 << 20;
	craft_computer_term_clear(self, FALSE);
}

/*
 * push_items:
 * pushItems(toSide, [name], [count]) on the peripheral @from: up to @count
 * (default and at most 64) of the item (any, without a name) out of
 * @from's outputs (a chest's any slot, a machine's output) into what the
 * peripheral on toSide takes, one at a time; what does not fit stays put.
 */
static GVariant *
push_items(
	CraftComputer     *self,
	CraftBlockEntity  *from,
	GVariant          *args,
	GError           **error
){
	const gchar *to_side = NULL;
	const gchar *name = NULL;
	gdouble want = 64.0;
	CraftBlockEntity *to;
	guint16 filter = 0;
	guint32 moved = 0;
	gsize n;

	/* the arguments: a side (a string alone), or av [side, name, count] */
	if (args != NULL && g_variant_is_of_type(args, G_VARIANT_TYPE_STRING))
		to_side = g_variant_get_string(args, NULL);
	else if (args != NULL && g_variant_is_of_type(args, G_VARIANT_TYPE("av")))
	{
		n = g_variant_n_children(args);
		if (n >= 1)
		{
			g_autoptr(GVariant) v = g_variant_get_child_value(args, 0);
			g_autoptr(GVariant) inner = g_variant_get_variant(v);

			if (g_variant_is_of_type(inner, G_VARIANT_TYPE_STRING))
				to_side = g_variant_get_string(inner, NULL);
			to_side = (to_side != NULL) ? g_intern_string(to_side) : NULL;
		}
		if (n >= 2)
		{
			g_autoptr(GVariant) v = g_variant_get_child_value(args, 1);
			g_autoptr(GVariant) inner = g_variant_get_variant(v);

			if (g_variant_is_of_type(inner, G_VARIANT_TYPE_STRING))
				name = g_intern_string(g_variant_get_string(inner, NULL));
		}
		if (n >= 3)
		{
			g_autoptr(GVariant) v = g_variant_get_child_value(args, 2);
			g_autoptr(GVariant) inner = g_variant_get_variant(v);

			if (g_variant_is_of_type(inner, G_VARIANT_TYPE_DOUBLE))
				want = g_variant_get_double(inner);
		}
	}
	if (to_side == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "pushItems takes the side to move to, then an item and a count");
		return NULL;
	}
	to = craft_computer_peripheral(self, to_side);
	if (to == NULL || to == from)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no other inventory on that side");
		return NULL;
	}
	if (name != NULL && name[0] != '\0')
	{
		filter = craft_item_registry_lookup(self->items, name);
		if (filter == CRAFT_ITEM_NONE)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no item called that");
			return NULL;
		}
	}
	if (!isfinite(want) || want < 1.0)
		want = 1.0;
	want = MIN(want, 64.0);

	/* one at a time: taken out, put in; one that will not go in goes back */
	while (moved < (guint32)want)
	{
		CraftItemStack one = { 0, 0, 0, 0 };

		if (!craft_logistics_extract(from, filter, &one))
			break;
		if (!craft_logistics_insert(to, &one, self->items))
		{
			if (!craft_logistics_insert(from, &one, self->items))
				craft_inventory_add(craft_block_entity_get_inventory(from), &one);
			break;
		}
		moved++;
	}
	return g_variant_ref_sink(g_variant_new_uint32(moved));
}

/**
 * craft_computer_peripheral_call:
 * @self: a computer (during its tick)
 * @side: the peripheral's side
 * @method: getInfo, isEnabled, setEnabled, getItems, setFilter,
 *   getPower; and (0.35) countItems, pushItems, getPattern, getCrafting
 * @args: (nullable): the arguments: setEnabled takes a boolean
 * @error: return location for a #GError
 *
 * The peripheral methods for runtimes that pass values as GVariants
 * (tallow, crispy); Lua builds its tables directly.  getInfo gives
 * `a{sv}` (kind, enabled, bars `a{sd}`), isEnabled `b`, getItems
 * `a(su)`, setEnabled nothing.  countItems takes an item name and gives
 * `u`; pushItems takes `av` (the side to move to, then optionally an item
 * name and a count, at most 64) and gives the count moved `u`: the
 * computer passes items between two inventories it touches, out of the
 * first's outputs into what the second takes; getPattern gives an
 * auto-crafter's nine slot patterns `as` ("" for none) and getCrafting
 * `a{sv}` (item, made).
 *
 * Returns: (transfer full) (nullable): the result (%NULL for none, or on
 *   error)
 */
GVariant *
craft_computer_peripheral_call(
	CraftComputer  *self,
	const gchar    *side,
	const gchar    *method,
	GVariant       *args,
	GError        **error
){
	CraftBlockEntity *e;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), NULL);
	e = craft_computer_peripheral(self, side);
	if (e == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no peripheral there");
		return NULL;
	}
	/* 1. the peripheral's own methods (a monitor, a disk drive, a speaker) */
	{
		gboolean handled = FALSE;
		GVariant *own = craft_block_entity_call(e, self, method, args, &handled, error);

		if (handled)
			return own;
	}
	/* 2. what every peripheral answers */
	if (g_strcmp0(method, "getInfo") == 0)
	{
		g_autoptr(GVariant) props = g_variant_ref_sink(craft_block_entity_describe(e));
		GVariantBuilder info;
		GVariantBuilder bars;
		GVariantIter iter;
		const gchar *key;
		GVariant *value;

		g_variant_builder_init(&bars, G_VARIANT_TYPE("a{sd}"));
		g_variant_iter_init(&iter, props);
		while (g_variant_iter_next(&iter, "{&sv}", &key, &value))
		{
			if (g_str_has_prefix(key, "bar:") && g_variant_is_of_type(value, G_VARIANT_TYPE_DOUBLE))
				g_variant_builder_add(&bars, "{sd}", key + 4, g_variant_get_double(value));
			g_variant_unref(value);
		}
		g_variant_builder_init(&info, G_VARIANT_TYPE("a{sv}"));
		g_variant_builder_add(&info, "{sv}", "kind", g_variant_new_string(craft_block_entity_get_kind(e)));
		g_variant_builder_add(&info, "{sv}", "enabled", g_variant_new_boolean(craft_block_entity_get_enabled(e)));
		g_variant_builder_add(&info, "{sv}", "bars", g_variant_builder_end(&bars));
		return g_variant_ref_sink(g_variant_builder_end(&info));
	}
	if (g_strcmp0(method, "isEnabled") == 0)
		return g_variant_ref_sink(g_variant_new_boolean(craft_block_entity_get_enabled(e)));
	if (g_strcmp0(method, "setEnabled") == 0)
	{
		if (args == NULL || !g_variant_is_of_type(args, G_VARIANT_TYPE_BOOLEAN))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "setEnabled takes true or false");
			return NULL;
		}
		craft_block_entity_set_enabled(e, g_variant_get_boolean(args));
		/* a tripped breaker (or a switch) is reset (switched) by it too */
		if (CRAFT_IS_POWER_UNIT(e))
			craft_power_unit_set_on(CRAFT_POWER_UNIT(e), g_variant_get_boolean(args));
		return NULL;
	}
	if (g_strcmp0(method, "setFilter") == 0 && CRAFT_IS_LOGISTIC(e))
	{
		const gchar *item = (args != NULL && g_variant_is_of_type(args, G_VARIANT_TYPE_STRING)) ? g_variant_get_string(args, NULL) : NULL;

		if (args != NULL && item == NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "setFilter takes an item's name, or nothing");
			return NULL;
		}
		if (!craft_logistic_set_filter(CRAFT_LOGISTIC(e), item))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no item called that");
			return NULL;
		}
		return NULL;
	}
	if (g_strcmp0(method, "getPower") == 0 && CRAFT_IS_POWER_UNIT(e))
	{
		CraftPowerUnit *u = CRAFT_POWER_UNIT(e);
		const CraftPowerSpec *spec = craft_power_unit_get_spec(u);
		CraftPowerFlow in;
		CraftPowerFlow out;
		GVariantBuilder info;

		craft_power_unit_get_flow(u, 0, &in);
		craft_power_unit_get_flow(u, 1, &out);
		g_variant_builder_init(&info, G_VARIANT_TYPE("a{sv}"));
		g_variant_builder_add(&info, "{sv}", "device", g_variant_new_string(spec->label));
		g_variant_builder_add(&info, "{sv}", "voltage", g_variant_new_double(in.voltage));
		g_variant_builder_add(&info, "{sv}", "input", g_variant_new_double(in.given));
		g_variant_builder_add(&info, "{sv}", "output", g_variant_new_double(in.taken + out.taken));
		g_variant_builder_add(&info, "{sv}", "rated", g_variant_new_double(spec->watts));
		g_variant_builder_add(&info, "{sv}", "fault",
		                      g_variant_new_string(craft_power_fault_to_string(in.fault != CRAFT_POWER_FAULT_NONE ? in.fault
		                                                                                                         : out.fault)));
		g_variant_builder_add(&info, "{sv}", "charge", g_variant_new_double(craft_power_unit_get_charge(u)));
		g_variant_builder_add(&info, "{sv}", "setting", g_variant_new_double(craft_power_unit_get_setting(u)));
		g_variant_builder_add(&info, "{sv}", "on", g_variant_new_boolean(craft_power_unit_is_on(u)));
		g_variant_builder_add(&info, "{sv}", "kwh", g_variant_new_double(craft_power_unit_get_metered(u) / 1000.0));
		return g_variant_ref_sink(g_variant_builder_end(&info));
	}
	if (g_strcmp0(method, "getItems") == 0)
	{
		CraftInventory *inv = craft_block_entity_get_inventory(e);
		GVariantBuilder items;
		guint i;

		g_variant_builder_init(&items, G_VARIANT_TYPE("a(su)"));
		for (i = 0; inv != NULL && i < craft_inventory_get_size(inv); i++)
		{
			const CraftItemStack *st = craft_inventory_get(inv, i);
			const CraftItemDef *def;

			if (craft_item_stack_is_empty(st))
				continue;
			def = craft_item_registry_get(self->items, st->item);
			g_variant_builder_add(&items, "(su)", def != NULL ? def->name : "?", (guint32)st->count);
		}
		return g_variant_ref_sink(g_variant_builder_end(&items));
	}
	/* 0.35: counting, moving, and an auto-crafter's grid */
	if (g_strcmp0(method, "countItems") == 0)
	{
		CraftInventory *inv = craft_block_entity_get_inventory(e);
		const gchar *name = (args != NULL && g_variant_is_of_type(args, G_VARIANT_TYPE_STRING)) ? g_variant_get_string(args, NULL) : NULL;
		guint16 want = (name != NULL) ? craft_item_registry_lookup(self->items, name) : 0;
		guint32 total = 0;
		guint i;

		if (name != NULL && want == CRAFT_ITEM_NONE)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no item called that");
			return NULL;
		}
		for (i = 0; inv != NULL && i < craft_inventory_get_size(inv); i++)
		{
			const CraftItemStack *st = craft_inventory_get(inv, i);

			if (!craft_item_stack_is_empty(st) && (want == 0 || st->item == want))
				total += st->count;
		}
		return g_variant_ref_sink(g_variant_new_uint32(total));
	}
	if (g_strcmp0(method, "pushItems") == 0)
		return push_items(self, e, args, error);
	if (g_strcmp0(method, "getPattern") == 0 && CRAFT_IS_POWER_UNIT(e) &&
	    craft_power_unit_get_spec(CRAFT_POWER_UNIT(e))->kind == CRAFT_POWER_KIND_CRAFTER)
	{
		GVariantBuilder names;
		guint i;

		g_variant_builder_init(&names, G_VARIANT_TYPE("as"));
		for (i = 0; i < 9; i++)
		{
			const CraftItemDef *def = craft_item_registry_get(self->items, craft_power_unit_get_pattern(CRAFT_POWER_UNIT(e), i));

			g_variant_builder_add(&names, "s", def != NULL ? def->name : "");
		}
		return g_variant_ref_sink(g_variant_builder_end(&names));
	}
	if (g_strcmp0(method, "getCrafting") == 0 && CRAFT_IS_POWER_UNIT(e) &&
	    craft_power_unit_get_spec(CRAFT_POWER_UNIT(e))->kind == CRAFT_POWER_KIND_CRAFTER)
	{
		guint made = 0;
		const CraftItemDef *def = craft_item_registry_get(self->items, craft_power_unit_get_crafting(CRAFT_POWER_UNIT(e), &made));
		GVariantBuilder info;

		g_variant_builder_init(&info, G_VARIANT_TYPE("a{sv}"));
		g_variant_builder_add(&info, "{sv}", "item", g_variant_new_string(def != NULL ? def->name : ""));
		g_variant_builder_add(&info, "{sv}", "made", g_variant_new_uint32(made));
		return g_variant_ref_sink(g_variant_builder_end(&info));
	}
	g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no such method");
	return NULL;
}

/**
 * craft_computer_new: (skip)
 * @items: the item registry (for peripherals listing items)
 *
 * Returns: (transfer full): a computer, off
 */
CraftBlockEntity *
craft_computer_new(
	CraftItemRegistry *items
){
	CraftComputer *self = g_object_new(CRAFT_TYPE_COMPUTER, NULL);

	self->items = g_object_ref(items);
	return CRAFT_BLOCK_ENTITY(self);
}

/**
 * craft_computer_configure:
 * @self: a computer
 * @world_dir: (type filename): the world (its files go in computers/<id>/)
 * @rom_dir: (type filename): the read-only rom/ (bios.lua is beside it)
 * @limits: what it may use
 *
 * Tells a computer where it lives (the server does when it is created or
 * loaded).
 */
void
craft_computer_configure(
	CraftComputer             *self,
	const gchar               *world_dir,
	const gchar               *rom_dir,
	const CraftComputerLimits *limits
){
	g_return_if_fail(CRAFT_IS_COMPUTER(self));
	g_free(self->world_dir);
	g_free(self->rom_dir);
	self->world_dir = g_strdup(world_dir);
	self->rom_dir = g_strdup(rom_dir);
	if (limits == NULL)
		return;
	self->limits = *limits;
	/* the strings are the server's: keep copies, and never read the limits' pointers later */
	g_clear_pointer(&self->shared_dir, g_free);
	g_clear_pointer(&self->native_cache, g_free);
	if (limits->shared_max > 0 && limits->shared_dir != NULL)
		self->shared_dir = g_strdup(limits->shared_dir);
	self->native_cache = g_strdup(limits->native_cache);
	self->limits.shared_dir = NULL;
	self->limits.native_cache = NULL;
	/* a computer never placed yet (no saved runtime) gets the server's default */
	if (!self->runtime_set)
		self->runtime = (CraftComputerRuntime)limits->default_runtime;
}

/*
 * The region budget: a region's thread sets a deadline before it ticks its
 * block entities, and a computer whose turn comes after it keeps its
 * program waiting until the next tick (timers still fall due, events
 * still queue).  Thread-local, since regions tick in parallel.
 */
/* (declared at the top of the file) */

/**
 * craft_computer_set_deadline:
 * @deadline: g_get_monotonic_time() past which computers ticked on this
 *   thread leave their programs for the next tick; 0 for none
 *
 * Set by a tick region before it ticks its block entities, from
 * server.computers.region_budget_ms, so all the computers of one region
 * together never take more than that of a tick.
 */
void
craft_computer_set_deadline(
	gint64 deadline
){
	region_deadline = deadline;
}

/**
 * craft_computer_get_deferred_ticks:
 * @self: a computer
 *
 * Returns: how many ticks its program waited because its region's budget
 *   was spent before its turn
 */
guint64
craft_computer_get_deferred_ticks(
	CraftComputer *self
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), 0);

	return self->deferred;
}

/**
 * craft_computer_set_id:
 * @self: a computer
 * @id: its new id
 *
 * Gives a computer another id (and so other files): the server does this
 * when a world holds two computers with the same id (a copied build), so
 * they do not share one disk.
 */
void
craft_computer_set_id(
	CraftComputer *self,
	guint32        id
){
	g_return_if_fail(CRAFT_IS_COMPUTER(self));

	/* another id is another disk, which may have files on it */
	if (id != self->id)
		self->untouched = FALSE;
	self->id = id;
}

/**
 * craft_computer_get_id:
 * @self: a computer
 *
 * Returns: its id (its files are computers/<id as 8 hex digits>/)
 */
guint32
craft_computer_get_id(
	CraftComputer *self
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), 0);
	return self->id;
}

/**
 * craft_computer_runtime_to_string:
 * @runtime: one runtime
 *
 * Returns: (transfer none): its name: "lua", "tallow" or "crispy"
 */
const gchar *
craft_computer_runtime_to_string(
	CraftComputerRuntime runtime
){
	switch (runtime)
	{
	case CRAFT_COMPUTER_RUNTIME_TALLOW:
		return "tallow";
	case CRAFT_COMPUTER_RUNTIME_CRISPY:
		return "crispy";
	case CRAFT_COMPUTER_RUNTIME_LUA:
	default:
		return "lua";
	}
}

/**
 * craft_computer_runtime_from_string:
 * @name: "lua", "tallow" or "crispy"
 *
 * Returns: the runtime, or 0 for an unknown name
 */
CraftComputerRuntime
craft_computer_runtime_from_string(
	const gchar *name
){
	if (g_strcmp0(name, "lua") == 0)
		return CRAFT_COMPUTER_RUNTIME_LUA;
	if (g_strcmp0(name, "tallow") == 0)
		return CRAFT_COMPUTER_RUNTIME_TALLOW;
	if (g_strcmp0(name, "crispy") == 0)
		return CRAFT_COMPUTER_RUNTIME_CRISPY;
	return (CraftComputerRuntime)0;
}

/**
 * craft_computer_get_runtime:
 * @self: a computer
 *
 * Returns: the language it runs
 */
CraftComputerRuntime
craft_computer_get_runtime(
	CraftComputer *self
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), CRAFT_COMPUTER_RUNTIME_LUA);
	return self->runtime;
}

/**
 * craft_computer_set_runtime:
 * @self: a computer
 * @runtime: the language it should run
 * @error: return location for a #GError
 *
 * Switches what the computer runs; a running computer stops and boots in
 * the new runtime on its next tick.  Its files stay.
 *
 * Returns: %FALSE with @error when the server does not allow @runtime
 */
gboolean
craft_computer_set_runtime(
	CraftComputer         *self,
	CraftComputerRuntime   runtime,
	GError               **error
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), FALSE);
	if (runtime != CRAFT_COMPUTER_RUNTIME_LUA && runtime != CRAFT_COMPUTER_RUNTIME_TALLOW &&
	    runtime != CRAFT_COMPUTER_RUNTIME_CRISPY)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no such runtime");
		return FALSE;
	}
	if ((self->limits.runtimes & runtime) == 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_DENIED, "this server does not run %s computers",
		            craft_computer_runtime_to_string(runtime));
		return FALSE;
	}
	self->runtime = runtime;
	self->runtime_set = TRUE;
	if (self->vm != NULL)
		stop_vm(self);
	notify_changed(self);
	return TRUE;
}

/**
 * craft_computer_is_on:
 * @self: a computer
 *
 * Returns: whether it runs
 */
gboolean
craft_computer_is_on(
	CraftComputer *self
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), FALSE);
	return self->on;
}

/**
 * craft_computer_turn_on:
 * @self: a computer
 *
 * Boots it on its next tick (if it is off).
 */
void
craft_computer_turn_on(
	CraftComputer *self
){
	g_return_if_fail(CRAFT_IS_COMPUTER(self));
	if (self->on)
		return;
	self->on = TRUE;
	/* (whether there is power shows in its first tick; what was known is old) */
	self->unpowered = FALSE;
	notify_changed(self);
}

/**
 * craft_computer_queue_event:
 * @self: a computer
 * @event: (transfer floating): `(sav)`: the event's name and arguments
 *
 * Queues an event for the program (dropped when the queue is full or the
 * computer is off).
 */
void
craft_computer_queue_event(
	CraftComputer *self,
	GVariant      *event
){
	g_autoptr(GVariant) owned = NULL;

	g_return_if_fail(CRAFT_IS_COMPUTER(self));
	owned = g_variant_ref_sink(event);
	g_return_if_fail(g_variant_is_of_type(owned, G_VARIANT_TYPE("(sav)")));
	if (!self->on || g_queue_get_length(self->events) >= QUEUE_MAX)
		return;
	/* a single event may exceed the cap (a big http body) only into an empty queue */
	if (!g_queue_is_empty(self->events) && self->queue_bytes + g_variant_get_size(owned) > QUEUE_MAX_BYTES)
		return;
	self->queue_bytes += g_variant_get_size(owned);
	g_queue_push_tail(self->events, g_steal_pointer(&owned));
}

/**
 * craft_computer_typed_by: (skip)
 * @self: a computer
 * @server: the server
 * @who: (nullable): the player about to type on it
 *
 * Notes who is at the keyboard, before craft_computer_input().
 *
 * Fix: CWE-441 - also when it is not on the net yet: a computer somebody
 * else was the first to use is not one only its owner has touched.
 */
void
craft_computer_typed_by(
	CraftComputer *self,
	CraftServer   *server,
	const gchar   *who
){
	const gchar *owner;

	g_return_if_fail(CRAFT_IS_COMPUTER(self));
	owner = craft_block_entity_get_owner(CRAFT_BLOCK_ENTITY(self));
	if (owner == NULL || who == NULL || g_ascii_strcasecmp(owner, who) != 0)
		self->untouched = FALSE;
	craft_internet_typed(server, CRAFT_NET_COMPUTER_ID(self->id), who);
}

/**
 * craft_computer_input:
 * @self: a computer
 * @kind: "char" (@value is one character), "key" (a key name), "paste"
 *   (text), "terminate" or "reboot"
 * @value: (nullable): the character, key or text
 *
 * Input from a player at its terminal.
 *
 * Returns: whether it was taken (0.97): without power nobody is there to read
 */
gboolean
craft_computer_input(
	CraftComputer *self,
	const gchar   *kind,
	const gchar   *value
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), FALSE);
	if (g_strcmp0(kind, "reboot") == 0)
	{
		craft_computer_shutdown(self, TRUE);
		return TRUE;
	}
	if (!self->on)
	{
		craft_computer_turn_on(self);
		return TRUE;
	}
	/* (0.97) nobody is there to read it: what was typed at a dead screen was
	 * all done at once when the power came */
	if (self->unpowered)
		return FALSE;
	if (g_strcmp0(kind, "terminate") == 0)
		craft_computer_queue_event(self, g_variant_new_parsed("('terminate', @av [])"));
	else if ((g_strcmp0(kind, "char") == 0 || g_strcmp0(kind, "key") == 0 || g_strcmp0(kind, "paste") == 0) &&
	         value != NULL && g_utf8_validate(value, -1, NULL) && strlen(value) <= 4096)
		craft_computer_queue_event(self, g_variant_new_parsed("(%s, [<%s>])", kind, value));
	return TRUE;
}

/**
 * craft_computer_get_screen:
 * @self: a computer
 *
 * Returns: (transfer full): the terminal as text, rows ending in newlines
 *   (trailing spaces kept)
 */
gchar *
craft_computer_get_screen(
	CraftComputer *self
){
	GString *s;
	gint y;
	gint x;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), NULL);
	s = g_string_new(NULL);
	for (y = 0; y < CRAFT_TERM_HEIGHT; y++)
	{
		for (x = 0; x < CRAFT_TERM_WIDTH; x++)
			g_string_append_unichar(s, self->screen[y][x]);
		g_string_append_c(s, '\n');
	}
	return g_string_free(s, FALSE);
}

/* ── the host API: terminal ──────────────────────────────────────────── */

/**
 * craft_computer_term_write:
 * @self: a computer
 * @text: UTF-8 text (control characters show as '?')
 *
 * Writes at the cursor, moving it right; text past the right edge is cut
 * (scrolling and wrapping are the program's business).
 */
void
craft_computer_term_write(
	CraftComputer *self,
	const gchar   *text
){
	g_autofree gchar *cut = NULL;
	const gchar *p;
	const gchar *bad;

	g_return_if_fail(CRAFT_IS_COMPUTER(self));
	if (text == NULL)
		return;
	/*
	 * Fix: CWE-400 - a program may write a megabyte-long string, 30000
	 * times per resume: validating and walking all of it each time was
	 * tens of gigabytes of host-side work the instruction budget never
	 * saw.  Past TERM_WRITE_MAX bytes the text is far off the 51-column
	 * screen anyway, so only the (valid) head is looked at.
	 */
	if (strnlen(text, TERM_WRITE_MAX + 1) > TERM_WRITE_MAX)
	{
		cut = g_strndup(text, TERM_WRITE_MAX);
		text = cut;
		if (!g_utf8_validate(cut, -1, &bad))
			cut[bad - cut] = '\0';
	}
	if (!g_utf8_validate(text, -1, NULL))
		return;
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (self->cx >= 0 && self->cx < CRAFT_TERM_WIDTH && self->cy >= 0 && self->cy < CRAFT_TERM_HEIGHT)
			self->screen[self->cy][self->cx] = g_unichar_iscntrl(c) ? '?' : c;
		if (self->cx < 100000)
			self->cx++;
	}
	self->screen_dirty = TRUE;
}

/**
 * craft_computer_term_clear:
 * @self: a computer
 * @line_only: clear only the cursor's row
 *
 * Blanks the terminal (or a row).  The cursor stays.
 */
void
craft_computer_term_clear(
	CraftComputer *self,
	gboolean       line_only
){
	gint y;
	gint x;

	g_return_if_fail(CRAFT_IS_COMPUTER(self));
	for (y = 0; y < CRAFT_TERM_HEIGHT; y++)
	{
		if (line_only && y != self->cy)
			continue;
		for (x = 0; x < CRAFT_TERM_WIDTH; x++)
			self->screen[y][x] = ' ';
	}
	self->screen_dirty = TRUE;
}

/**
 * craft_computer_term_set_cursor:
 * @self: a computer
 * @x: column, from 1
 * @y: row, from 1
 *
 * Moves the cursor (it may leave the screen: writes there are dropped).
 */
void
craft_computer_term_set_cursor(
	CraftComputer *self,
	gint           x,
	gint           y
){
	g_return_if_fail(CRAFT_IS_COMPUTER(self));
	/* Fix: CWE-190 - clamp before subtracting: x - 1 overflowed (undefined) for INT_MIN */
	self->cx = CLAMP(x, -999, 1001) - 1;
	self->cy = CLAMP(y, -999, 1001) - 1;
	self->screen_dirty = TRUE;
}

/**
 * craft_computer_term_get_cursor:
 * @self: a computer
 * @x: (out): column, from 1
 * @y: (out): row, from 1
 */
void
craft_computer_term_get_cursor(
	CraftComputer *self,
	gint          *x,
	gint          *y
){
	g_return_if_fail(CRAFT_IS_COMPUTER(self));
	*x = self->cx + 1;
	*y = self->cy + 1;
}

/**
 * craft_computer_term_scroll:
 * @self: a computer
 * @lines: rows to move the text up (negative: down)
 */
void
craft_computer_term_scroll(
	CraftComputer *self,
	gint           lines
){
	gunichar copy[CRAFT_TERM_HEIGHT][CRAFT_TERM_WIDTH];
	gint y;
	gint x;

	g_return_if_fail(CRAFT_IS_COMPUTER(self));
	/* Fix: CWE-190 - y + lines overflowed (undefined behaviour) for huge @lines */
	lines = CLAMP(lines, -CRAFT_TERM_HEIGHT, CRAFT_TERM_HEIGHT);
	memcpy(copy, self->screen, sizeof(copy));
	for (y = 0; y < CRAFT_TERM_HEIGHT; y++)
		for (x = 0; x < CRAFT_TERM_WIDTH; x++)
			self->screen[y][x] = (y + lines >= 0 && y + lines < CRAFT_TERM_HEIGHT) ? copy[y + lines][x] : ' ';
	self->screen_dirty = TRUE;
}

/* ── the host API: files ─────────────────────────────────────────────── */

static gchar *
root_dir(
	CraftComputer *self
){
	g_autofree gchar *name = g_strdup_printf("%08x", self->id);

	return g_build_filename(self->world_dir != NULL ? self->world_dir : ".", "computers", name, NULL);
}

/*
 * clean_path:
 *
 * A program's path as its parts: no empty parts or ".", and ".." removed
 * with the part before it (never above the top).  The one place paths are
 * understood, so that what the quota looks at (in_shared()) and what is
 * opened (craft_computer_fs_resolve()) cannot disagree about where a path
 * goes.  Returns %NULL with @error for a path that is invalid or climbs
 * out.
 *
 * Returns: (transfer container) (element-type utf8) (nullable): the parts,
 *   each owned (freed with g_free())
 */
static GPtrArray *
clean_path(
	const gchar  *path,
	GError      **error
){
	g_autoptr(GPtrArray) clean = g_ptr_array_new_with_free_func(g_free);
	g_auto(GStrv) parts = NULL;
	guint i;

	if (path == NULL || strlen(path) > 512 || !g_utf8_validate(path, -1, NULL))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "invalid path");
		return NULL;
	}
	parts = g_strsplit(path, "/", -1);
	for (i = 0; parts[i] != NULL; i++)
	{
		if (*parts[i] == '\0' || g_strcmp0(parts[i], ".") == 0)
			continue;
		if (g_strcmp0(parts[i], "..") == 0)
		{
			if (clean->len == 0)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: outside the computer", path);
				return NULL;
			}
			g_ptr_array_remove_index(clean, clean->len - 1);
			continue;
		}
		if (strchr(parts[i], '\\') != NULL || strchr(parts[i], ':') != NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: invalid name", path);
			return NULL;
		}
		g_ptr_array_add(clean, g_strdup(parts[i]));
	}
	return g_steal_pointer(&clean);
}

/*
 * mounted_disk:
 *
 * The disk a mount name ("disk", "disk2", ...) stands for: the floppies
 * in the disk drives this computer reaches, in the order of their
 * peripheral names (0.39).  Only during the computer's tick (that is when
 * it can see its peripherals); otherwise, or with no such disk, 0.
 */
static guint32
mounted_disk(
	CraftComputer *self,
	const gchar   *mount
){
	g_autoptr(GPtrArray) names = NULL;
	guint64 want;
	guint64 n = 0;
	guint i;

	if (self->ctx == NULL || mount == NULL || !g_str_has_prefix(mount, "disk"))
		return 0;
	if (mount[4] == '\0')
		want = 1;
	else if (!g_ascii_string_to_unsigned(mount + 4, 10, 2, 64, &want, NULL))
		return 0;
	names = craft_computer_peripheral_names(self);
	g_ptr_array_sort_values(names, (GCompareFunc)g_strcmp0);
	for (i = 0; i < names->len; i++)
	{
		CraftBlockEntity *e = craft_computer_peripheral(self, g_ptr_array_index(names, i));
		guint32 id;

		if (e == NULL || !CRAFT_IS_DISK_DRIVE(e) || (id = craft_disk_drive_get_disk_id(CRAFT_DISK_DRIVE(e))) == 0)
			continue;
		if (++n == want)
			return id;
	}
	return 0;
}

/* where a disk's files are kept */
static gchar *
disk_root(
	CraftComputer *self,
	guint32        id
){
	g_autofree gchar *name = g_strdup_printf("%08x", id);

	return g_build_filename(self->world_dir != NULL ? self->world_dir : ".", "disks", name, NULL);
}

/**
 * craft_computer_fs_resolve:
 * @self: a computer
 * @path: a program's path ("/" separated; "rom/..." is the game's
 *   read-only programs)
 * @writing: the program wants to change it
 * @error: return location for a #GError
 *
 * Maps a program's path to a real one inside the computer's folder (or
 * rom/).  ".." never climbs out; writing into rom/ is refused.  The
 * computer's folder is created on first use.
 *
 * Returns: (transfer full) (nullable) (type filename): the real path
 */
gchar *
craft_computer_fs_resolve(
	CraftComputer  *self,
	const gchar    *path,
	gboolean        writing,
	GError        **error
){
	g_autoptr(GPtrArray) clean = NULL;
	g_autofree gchar *root = NULL;
	gboolean rom;
	guint i;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), NULL);
	/* 1. normalise: no empty parts, ".", or ".." above the top */
	clean = clean_path(path, error);
	if (clean == NULL)
		return NULL;

	/* 2. rom/, the shared folder (when the server has one) or the computer's own folder */
	rom = (clean->len > 0 && g_strcmp0(g_ptr_array_index(clean, 0), "rom") == 0);
	if (rom && writing)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: read only", path);
		return NULL;
	}
	if (rom)
	{
		g_ptr_array_remove_index(clean, 0);
		root = g_strdup(self->rom_dir);
	}
	else if (clean->len > 0 && g_strcmp0(g_ptr_array_index(clean, 0), "shared") == 0 && self->shared_dir != NULL)
	{
		g_ptr_array_remove_index(clean, 0);
		root = g_strdup(self->shared_dir);
		if (g_mkdir_with_parents(root, 0755) != 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create the shared folder");
			return NULL;
		}
	}
	else if (clean->len > 0 && mounted_disk(self, g_ptr_array_index(clean, 0)) != 0)
	{
		/* a floppy in a disk drive next to it (0.39) */
		root = disk_root(self, mounted_disk(self, g_ptr_array_index(clean, 0)));
		g_ptr_array_remove_index(clean, 0);
		if (g_mkdir_with_parents(root, 0755) != 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create the disk's folder");
			return NULL;
		}
	}
	else
	{
		root = root_dir(self);
		if (g_mkdir_with_parents(root, 0755) != 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create the computer's folder");
			return NULL;
		}
	}
	/*
	 * Fix: CWE-59 Link Following - nothing a program does can create a
	 * symlink, but one in the folder (a restored backup, a copied world,
	 * an admin's hand) would let every path below it read and write
	 * wherever it points.  Refuse any link on the way, the folder itself
	 * included.  (rom/ is the game's own data and may be a link.)
	 */
	if (!rom)
	{
		g_autofree gchar *walk = g_strdup(root);
		GStatBuf st;

		if (g_lstat(walk, &st) == 0 && S_ISLNK(st.st_mode))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "the computer's folder is a link");
			return NULL;
		}
		for (i = 0; i < clean->len; i++)
		{
			gchar *next = g_build_filename(walk, g_ptr_array_index(clean, i), NULL);

			g_free(walk);
			walk = next;
			if (g_lstat(walk, &st) == 0 && S_ISLNK(st.st_mode))
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: symbolic links are not followed", path);
				return NULL;
			}
		}
	}
	/* the parts are owned by @clean (and root, once inserted) and freed with it */
	g_ptr_array_insert(clean, 0, g_steal_pointer(&root));
	g_ptr_array_add(clean, NULL);
	return g_build_filenamev((gchar **)clean->pdata);
}

static gsize
dir_size(
	const gchar *path,
	guint        depth
){
	g_autoptr(GDir) dir = NULL;
	const gchar *name;
	gsize total = 0;

	/*
	 * Fix: CWE-770 - the walk gave up at depth 32, so files below that
	 * were never counted: a program made a 100-deep directory (a path may
	 * be 512 bytes) and wrote 2 MiB files into it without end.  MAX_DEPTH
	 * is more than 512 bytes of "a/" can reach.
	 */
	if (depth > MAX_DEPTH || (dir = g_dir_open(path, 0, NULL)) == NULL)
		return 0;
	while ((name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *full = g_build_filename(path, name, NULL);
		GStatBuf st;

		if (g_lstat(full, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode))
			total += 512 + dir_size(full, depth + 1);
		else
			total += (gsize)st.st_size + 512;
	}
	return total;
}

/**
 * craft_computer_fs_used:
 * @self: a computer
 *
 * Returns: bytes its files take (each file and folder counts 512 more)
 */
gsize
craft_computer_fs_used(
	CraftComputer *self
){
	g_autofree gchar *root = NULL;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), 0);
	root = root_dir(self);
	return dir_size(root, 0);
}

/**
 * craft_computer_fs_free:
 * @self: a computer
 *
 * Returns: bytes it may still write
 */
gsize
craft_computer_fs_free(
	CraftComputer *self
){
	gsize used;
	gsize most;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), 0);
	used = craft_computer_fs_used(self);
	/* (0.93) disk shelves that run in the owner's racks hold more; what is
	 * there stays when they stop, only nothing more goes in */
	if (self->ctx != NULL && self->limits.shelf > 0 && g_get_monotonic_time() - self->shelved_at >= G_USEC_PER_SEC)
	{
		const gchar *owner = craft_block_entity_get_owner(CRAFT_BLOCK_ENTITY(self));

		/* Fix: CWE-400 - it looks at every rack there is: once a second at most */
		self->shelved_at = g_get_monotonic_time();
		self->shelved = (owner != NULL) ? (gsize)MIN(craft_compute_storage(self->ctx->server, owner) * (gdouble)self->limits.shelf, (gdouble)self->limits.shelf_most) : 0;
	}
	most = self->limits.disk + self->shelved;
	return (used >= most) ? 0 : most - used;
}

/*
 * in_shared:
 *
 * Whether a program's path names something in the shared folder: its
 * first part after the same clean-up fs_resolve does is "shared".
 *
 * Fix: CWE-22 Path Traversal / CWE-770 Allocation of Resources Without
 * Limits - this used to look at the first part of the raw text, so
 * "x/../shared/big" was charged to the computer's own quota (which the
 * shared folder's files never count against) while fs_resolve() opened it
 * in the shared folder: the shared quota (shared_fs.max_size) was no limit
 * at all, and "shared/../x" was charged to the shared quota wrongly.  Both
 * now go through clean_path().
 */
static gboolean
in_shared(
	CraftComputer *self,
	const gchar   *path
){
	g_autoptr(GPtrArray) clean = NULL;

	if (self->shared_dir == NULL || path == NULL)
		return FALSE;
	clean = clean_path(path, NULL);
	return clean != NULL && clean->len > 0 && g_strcmp0(g_ptr_array_index(clean, 0), "shared") == 0;
}

/**
 * craft_computer_fs_free_at:
 * @self: a computer
 * @path: a program's path
 *
 * The space left where @path would be written: the shared folder has its
 * own quota (server.computers.capabilities.shared_fs.max_size), shared by
 * every computer; anything else is the computer's own.
 *
 * Returns: bytes that may still be written there
 */
gsize
craft_computer_fs_free_at(
	CraftComputer *self,
	const gchar   *path
){
	gsize used;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), 0);
	/* a floppy has its own size (0.39) */
	{
		g_autoptr(GPtrArray) clean = clean_path(path, NULL);
		guint32 disk = (clean != NULL && clean->len > 0) ? mounted_disk(self, g_ptr_array_index(clean, 0)) : 0;

		if (disk != 0)
		{
			g_autofree gchar *root = disk_root(self, disk);

			used = dir_size(root, 0);
			return (used >= self->limits.floppy) ? 0 : self->limits.floppy - used;
		}
	}
	if (!in_shared(self, path))
		return craft_computer_fs_free(self);
	used = dir_size(self->shared_dir, 0);
	return (used >= self->limits.shared_max) ? 0 : self->limits.shared_max - used;
}

/**
 * craft_computer_fs_list:
 * @self: a computer
 * @path: a directory
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (element-type utf8) (nullable): the names in
 *   it, sorted; the root also shows rom (and shared, when there is one)
 */
GPtrArray *
craft_computer_fs_list(
	CraftComputer  *self,
	const gchar    *path,
	GError        **error
){
	g_autofree gchar *real = NULL;
	g_autoptr(GDir) dir = NULL;
	g_autoptr(GPtrArray) names = NULL;
	const gchar *name;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), NULL);
	real = craft_computer_fs_resolve(self, path, FALSE, error);
	if (real == NULL)
		return NULL;
	dir = g_dir_open(real, 0, NULL);
	if (dir == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "not a directory");
		return NULL;
	}
	names = g_ptr_array_new_with_free_func(g_free);
	while ((name = g_dir_read_name(dir)) != NULL)
		g_ptr_array_add(names, g_strdup(name));
	g_ptr_array_sort_values(names, (GCompareFunc)g_strcmp0);
	if (g_strcmp0(path, "") == 0 || g_strcmp0(path, "/") == 0)
	{
		guint n;

		g_ptr_array_add(names, g_strdup("rom"));
		if (self->shared_dir != NULL)
			g_ptr_array_add(names, g_strdup("shared"));
		/* the floppies it reaches (0.39) */
		for (n = 1; n <= 64; n++)
		{
			g_autofree gchar *mount = (n == 1) ? g_strdup("disk") : g_strdup_printf("disk%u", n);

			if (mounted_disk(self, mount) == 0)
				break;
			g_ptr_array_add(names, g_steal_pointer(&mount));
		}
	}
	return g_steal_pointer(&names);
}

/**
 * craft_computer_fs_exists:
 * @self: a computer
 * @path: a program's path
 *
 * Returns: whether something is there
 */
gboolean
craft_computer_fs_exists(
	CraftComputer *self,
	const gchar   *path
){
	g_autofree gchar *real = NULL;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), FALSE);
	real = craft_computer_fs_resolve(self, path, FALSE, NULL);
	return real != NULL && g_file_test(real, G_FILE_TEST_EXISTS);
}

/**
 * craft_computer_fs_is_dir:
 * @self: a computer
 * @path: a program's path
 *
 * Returns: whether it is a directory
 */
gboolean
craft_computer_fs_is_dir(
	CraftComputer *self,
	const gchar   *path
){
	g_autofree gchar *real = NULL;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), FALSE);
	real = craft_computer_fs_resolve(self, path, FALSE, NULL);
	return real != NULL && g_file_test(real, G_FILE_TEST_IS_DIR);
}

/**
 * craft_computer_fs_is_read_only:
 * @self: a computer
 * @path: a program's path
 *
 * Returns: whether a program may not write there (rom/, or no such place)
 */
gboolean
craft_computer_fs_is_read_only(
	CraftComputer *self,
	const gchar   *path
){
	g_autofree gchar *real = NULL;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), TRUE);
	real = craft_computer_fs_resolve(self, path, TRUE, NULL);
	return real == NULL;
}

/**
 * craft_computer_fs_read:
 * @self: a computer
 * @path: a file
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the file's bytes
 */
GBytes *
craft_computer_fs_read(
	CraftComputer  *self,
	const gchar    *path,
	GError        **error
){
	g_autofree gchar *real = NULL;
	GStatBuf st;
	gchar *data = NULL;
	gsize len;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), NULL);
	real = craft_computer_fs_resolve(self, path, FALSE, error);
	if (real == NULL)
		return NULL;
	/*
	 * Fix: CWE-770 Allocation of Resources Without Limits - the whole file
	 * was read into the server before any runtime saw how large it was (the
	 * disk quota is up to a gigabyte, and a program may read again and
	 * again).  A file past the memory a computer may use could never be
	 * handled by its program anyway, so it is refused up front.
	 */
	if (g_stat(real, &st) == 0 && (gsize)st.st_size > self->limits.memory && S_ISREG(st.st_mode))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "file too large for memory");
		return NULL;
	}
	if (g_file_test(real, G_FILE_TEST_IS_DIR) || !g_file_get_contents(real, &data, &len, NULL))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "no such file");
		return NULL;
	}
	return g_bytes_new_take(data, len);
}

/*
 * missing_entries:
 *
 * How many entries writing to @real would create: itself and every
 * directory above it that is not there yet (each counts ENTRY_COST).
 */
static guint
missing_entries(
	const gchar *real
){
	g_autofree gchar *probe = g_strdup(real);
	guint missing = 0;

	while (missing <= MAX_DEPTH && !g_file_test(probe, G_FILE_TEST_EXISTS))
	{
		gchar *parent = g_path_get_dirname(probe);
		gboolean top = (g_strcmp0(parent, probe) == 0);

		missing++;
		g_free(probe);
		probe = parent;
		if (top)
			break;
	}
	return missing;
}

/**
 * craft_computer_fs_write:
 * @self: a computer
 * @path: a file (its directories are created)
 * @data: (array length=len): the bytes
 * @len: how many
 * @append: add to the end instead of replacing
 * @error: return location for a #GError
 *
 * Writes a file, if what it grows by fits the quota of where it goes.
 *
 * Returns: %TRUE when written
 */
gboolean
craft_computer_fs_write(
	CraftComputer  *self,
	const gchar    *path,
	const guint8   *data,
	gsize           len,
	gboolean        append,
	GError        **error
){
	g_autofree gchar *real = NULL;
	g_autofree gchar *dir = NULL;
	g_autoptr(GMutexLocker) locker = NULL;
	GStatBuf st;
	gsize old = 0;
	gsize growth;
	FILE *f;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), FALSE);
	g_return_val_if_fail(data != NULL || len == 0, FALSE);
	real = craft_computer_fs_resolve(self, path, TRUE, error);
	if (real == NULL)
		return FALSE;
	/* the shared folder is measured and written by one computer at a time (see shared_lock) */
	if (in_shared(self, path))
		locker = g_mutex_locker_new(&shared_lock);
	if (g_stat(real, &st) == 0)
	{
		if (S_ISDIR(st.st_mode))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "is a directory");
			return FALSE;
		}
		old = (gsize)st.st_size;
	}
	/*
	 * Fix: CWE-770 Allocation of Resources Without Limits - the quota
	 * counts every entry as ENTRY_COST besides its bytes, but a write
	 * checked only the bytes: with no room left a program could still
	 * create empty files (and the directories above them) without end, a
	 * file per call, until the host's inodes were gone.  A new entry is
	 * checked with its cost.
	 */
	growth = (append ? len : (len > old ? len - old : 0));
	if (growth + (gsize)ENTRY_COST * missing_entries(real) > craft_computer_fs_free_at(self, path))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "out of space");
		return FALSE;
	}
	dir = g_path_get_dirname(real);
	if (g_mkdir_with_parents(dir, 0755) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create the directory");
		return FALSE;
	}
	f = g_fopen(real, append ? "ab" : "wb");
	if (f == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot open the file");
		return FALSE;
	}
	if (len > 0 && fwrite(data, 1, len, f) != len)
	{
		fclose(f);
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "write failed");
		return FALSE;
	}
	fclose(f);
	return TRUE;
}

static gboolean
remove_tree(
	const gchar *path,
	guint        depth
){
	/* Fix: CWE-770 - matches the quota walk's depth; a path cannot be deeper */
	if (depth > MAX_DEPTH)
		return FALSE;
	if (g_file_test(path, G_FILE_TEST_IS_DIR) && !g_file_test(path, G_FILE_TEST_IS_SYMLINK))
	{
		g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
		const gchar *name;

		while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
		{
			g_autofree gchar *child = g_build_filename(path, name, NULL);

			remove_tree(child, depth + 1);
		}
		return g_rmdir(path) == 0;
	}
	return g_unlink(path) == 0;
}

/**
 * craft_computer_fs_delete:
 * @self: a computer
 * @path: a file or directory (with everything in it)
 * @error: return location for a #GError
 *
 * Returns: %TRUE when it is gone
 */
gboolean
craft_computer_fs_delete(
	CraftComputer  *self,
	const gchar    *path,
	GError        **error
){
	g_autofree gchar *real = NULL;
	g_autofree gchar *root = NULL;
	g_autofree gchar *shared = NULL;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), FALSE);
	real = craft_computer_fs_resolve(self, path, TRUE, error);
	if (real == NULL)
		return FALSE;
	root = craft_computer_fs_resolve(self, "", TRUE, NULL);
	shared = (self->shared_dir != NULL) ? craft_computer_fs_resolve(self, "shared", TRUE, NULL) : NULL;
	if (g_strcmp0(real, root) == 0 || g_strcmp0(real, shared) == 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "cannot delete a root");
		return FALSE;
	}
	if (!g_file_test(real, G_FILE_TEST_EXISTS))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "no such file");
		return FALSE;
	}
	if (!remove_tree(real, 0))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot delete it");
		return FALSE;
	}
	return TRUE;
}

/**
 * craft_computer_fs_make_dir:
 * @self: a computer
 * @path: a directory (its parents are made too)
 * @error: return location for a #GError
 *
 * Returns: %TRUE when it exists afterwards
 */
gboolean
craft_computer_fs_make_dir(
	CraftComputer  *self,
	const gchar    *path,
	GError        **error
){
	g_autofree gchar *real = NULL;
	g_autoptr(GMutexLocker) locker = NULL;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), FALSE);
	real = craft_computer_fs_resolve(self, path, TRUE, error);
	if (real == NULL)
		return FALSE;
	if (in_shared(self, path))
		locker = g_mutex_locker_new(&shared_lock);
	/* Fix: CWE-770 - every directory this makes (the parents too) counts, not just one */
	if (craft_computer_fs_free_at(self, path) < (gsize)ENTRY_COST * missing_entries(real))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "out of space");
		return FALSE;
	}
	if (g_mkdir_with_parents(real, 0755) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create the directory");
		return FALSE;
	}
	return TRUE;
}

/* ── the host API: time and power ────────────────────────────────────── */

/**
 * craft_computer_real_time:
 * @self: a computer
 * @unix_ms: (out): milliseconds since 1970-01-01 UTC
 * @error: return location for a #GError
 *
 * The real time, when the server grants the real_time_clock capability
 * (programs otherwise know only game time: a server need not tell
 * players' programs where in the world it is).
 *
 * Returns: %TRUE with @unix_ms set, %FALSE with @error when not granted
 */
gboolean
craft_computer_real_time(
	CraftComputer  *self,
	gint64         *unix_ms,
	GError        **error
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), FALSE);
	g_return_val_if_fail(unix_ms != NULL, FALSE);
	if (!self->limits.real_time_clock)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_DENIED, "the real time clock is not enabled on this server");
		return FALSE;
	}
	*unix_ms = g_get_real_time() / 1000;
	return TRUE;
}

/**
 * craft_computer_start_timer:
 * @self: a computer
 * @seconds: delay (at least one tick)
 *
 * Returns: the timer's id; a `timer` event with it arrives after @seconds
 */
guint
craft_computer_start_timer(
	CraftComputer *self,
	gdouble        seconds
){
	Timer t;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), 0);
	/* Fix: CWE-681 - NaN made the (guint64) conversion below undefined */
	if (isnan(seconds))
		seconds = 0.0;
	t.id = self->next_timer++;
	t.due = self->ticks + (guint64)MAX(1.0, ceil(CLAMP(seconds, 0.0, 86400.0) * TICKS_PER_SEC));
	if (self->timers->len < QUEUE_MAX)
		g_array_append_val(self->timers, t);
	return t.id;
}

/**
 * craft_computer_get_clock:
 * @self: a computer
 *
 * Returns: seconds since its chunk loaded (game time, 20 ticks a second)
 */
gdouble
craft_computer_get_clock(
	CraftComputer *self
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), 0.0);
	return self->ticks / TICKS_PER_SEC;
}

/**
 * craft_computer_shutdown:
 * @self: a computer
 * @reboot: start again on the next tick
 *
 * Stops the program after the current event (its files stay).
 */
void
craft_computer_shutdown(
	CraftComputer *self,
	gboolean       reboot
){
	g_return_if_fail(CRAFT_IS_COMPUTER(self));
	if (self->ctx != NULL)
	{
		/* asked by the program itself: stop once it returns to the host */
		self->halt = TRUE;
		self->reboot = reboot;
		return;
	}
	stop_vm(self);
	self->on = reboot;
	notify_changed(self);
}

/* ── the host API: peripherals ───────────────────────────────────────── */

static const gchar *const side_names[6] = { "east", "west", "top", "bottom", "south", "north" };
static const gint side_dirs[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };

/* how often (ticks) a computer looks at its cable network again, and how far it walks */
#define NET_CHECK_TICKS (20)
#define NET_MAX_BLOCKS  (1024)

/*
 * network:
 *
 * The peripherals a computer reaches through network cables (0.39): from
 * a cable or adapter next to it, along cables, to every adapter, and the
 * block entities next to each adapter (not cables, adapters or
 * computers).  Each is named by its kind and its adapter's position
 * ("monitor_12_70_-3").  Found again every NET_CHECK_TICKS, within the
 * computer's own region (its shard is all it can see).
 */
static GHashTable *
network(
	CraftComputer *self
){
	LrgVoxelWorld *world;
	LrgVoxelBlockRegistry *reg;
	guint16 cable;
	guint16 adapter;
	g_autoptr(GHashTable) seen = NULL;
	g_autoptr(GArray) todo = NULL;
	gint x;
	gint y;
	gint z;
	guint i;

	if (self->ctx == NULL)
		return self->net;
	if (self->net != NULL && self->ticks < self->net_tick + NET_CHECK_TICKS)
		return self->net;
	g_clear_pointer(&self->net, g_hash_table_unref);
	self->net = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->net_tick = self->ticks;
	world = self->ctx->region->world;
	reg = lrg_voxel_world_get_registry(world);
	cable = lrg_voxel_block_registry_lookup(reg, "network_cable");
	adapter = lrg_voxel_block_registry_lookup(reg, "network_adapter");
	if (cable == 0 || adapter == 0)
		return self->net;

	/* 1. walk the cables from the computer's sides */
	seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	todo = g_array_new(FALSE, FALSE, sizeof(gint) * 3);
	craft_computer_get_position(self, &x, &y, &z);
	g_hash_table_add(seen, g_memdup2(&(gint64){ craft_block_key(x, y, z) }, sizeof(gint64)));
	g_array_append_val(todo, ((gint[3]){ x, y, z }));
	while (todo->len > 0 && g_hash_table_size(seen) < NET_MAX_BLOCKS)
	{
		gint p[3];

		memcpy(p, &g_array_index(todo, gint, (todo->len - 1) * 3), sizeof(p));
		g_array_set_size(todo, todo->len - 1);
		for (i = 0; i < 6; i++)
		{
			gint n[3] = { p[0] + side_dirs[i][0], p[1] + side_dirs[i][1], p[2] + side_dirs[i][2] };
			gint64 key = craft_block_key(n[0], n[1], n[2]);
			guint16 id;

			if (g_hash_table_contains(seen, &key))
				continue;
			id = lrg_voxel_world_get_voxel(world, n[0], n[1], n[2]);
			if (id != cable && id != adapter)
				continue;
			g_hash_table_add(seen, g_memdup2(&key, sizeof(key)));
			g_array_append_val(todo, n);

			/* 2. an adapter: what is next to it joins under its name */
			if (id == adapter)
			{
				CraftBlockEntity *a = craft_region_block_entity_at(self->ctx->region, n[0], n[1], n[2]);
				guint k;

				if (a == NULL || !CRAFT_IS_NETWORK_ADAPTER(a))
					continue;
				for (k = 0; k < 6; k++)
				{
					gint q[3] = { n[0] + side_dirs[k][0], n[1] + side_dirs[k][1], n[2] + side_dirs[k][2] };
					CraftBlockEntity *e = craft_region_block_entity_at(self->ctx->region, q[0], q[1], q[2]);
					g_autofree gchar *name = NULL;
					gint64 at;

					if (e == NULL || CRAFT_IS_NETWORK_ADAPTER(e) || CRAFT_IS_COMPUTER(e))
						continue;
					name = g_strconcat(craft_block_entity_get_kind(e),
					                   craft_network_adapter_get_name(CRAFT_NETWORK_ADAPTER(a)), NULL);
					/* two of a kind at one adapter: the second by its side */
					if (g_hash_table_contains(self->net, name))
					{
						gchar *other = g_strconcat(name, "_", side_names[k], NULL);

						g_free(name);
						name = other;
					}
					at = craft_block_key(q[0], q[1], q[2]);
					g_hash_table_insert(self->net, g_steal_pointer(&name), g_memdup2(&at, sizeof(at)));
				}
			}
		}
	}
	return self->net;
}

/**
 * craft_computer_peripheral:
 * @self: a computer (during its tick)
 * @side: "north", "south", "east", "west", "top" or "bottom"
 *
 * Returns: (transfer none) (nullable): the block entity on that side
 */
CraftBlockEntity *
craft_computer_peripheral(
	CraftComputer *self,
	const gchar   *side
){
	gint x;
	gint y;
	gint z;
	guint i;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), NULL);
	if (self->ctx == NULL || side == NULL)
		return NULL;
	/* a carried computer reaches what its host reaches ("front" of a robot) */
	if (self->host != NULL)
		return craft_computer_host_peripheral(self->host, self->ctx, side);
	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &x, &y, &z);
	for (i = 0; i < 6; i++)
		if (g_strcmp0(side, side_names[i]) == 0)
		{
			/* Fix: CWE-284 - a computer outside a claim must not drive a chest or
			 * machine inside it (pushItems, setEnabled, setFilter ...) */
			if (!craft_claims_link_allows(self->ctx->server, x, z, x + side_dirs[i][0], z + side_dirs[i][2]))
				return NULL;
			return craft_region_block_entity_at(self->ctx->region, x + side_dirs[i][0], y + side_dirs[i][1],
			                                    z + side_dirs[i][2]);
		}
	/* a name on its cable network (0.39) */
	{
		GHashTable *net = network(self);
		const gint64 *at = (net != NULL) ? g_hash_table_lookup(net, side) : NULL;
		gint bx;
		gint by;
		gint bz;

		if (at == NULL)
			return NULL;
		craft_block_key_to_pos(*at, &bx, &by, &bz);
		/* Fix: CWE-284 - nor over a cable network into a claim it does not stand in */
		if (!craft_claims_link_allows(self->ctx->server, x, z, bx, bz))
			return NULL;
		return craft_region_block_entity_at(self->ctx->region, bx, by, bz);
	}
}

/**
 * craft_computer_peripheral_names:
 * @self: a computer (during its tick)
 *
 * Returns: (transfer full) (element-type utf8): the names it has a
 *   peripheral on (sides, or its host's names)
 */
GPtrArray *
craft_computer_peripheral_names(
	CraftComputer *self
){
	GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
	guint i;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), names);
	if (self->host != NULL)
	{
		if (self->ctx != NULL)
			craft_computer_host_peripheral_names(self->host, self->ctx, names);
		return names;
	}
	for (i = 0; i < 6; i++)
		if (craft_computer_peripheral(self, side_names[i]) != NULL)
			g_ptr_array_add(names, g_strdup(side_names[i]));
	/* and its cable network's, sorted (0.39) */
	{
		GHashTable *net = network(self);
		g_autoptr(GPtrArray) more = g_ptr_array_new_with_free_func(g_free);
		GHashTableIter iter;
		gpointer k;

		if (net != NULL)
		{
			g_hash_table_iter_init(&iter, net);
			while (g_hash_table_iter_next(&iter, &k, NULL))
				g_ptr_array_add(more, g_strdup(k));
		}
		g_ptr_array_sort_values(more, (GCompareFunc)g_strcmp0);
		for (i = 0; i < more->len; i++)
			g_ptr_array_add(names, g_strdup(g_ptr_array_index(more, i)));
	}
	return names;
}

/**
 * craft_computer_get_items: (skip)
 * @self: a computer
 *
 * Returns: (transfer none): the item registry
 */
CraftItemRegistry *
craft_computer_get_items(
	CraftComputer *self
){
	return self->items;
}

/**
 * craft_computer_set_host:
 * @self: a computer
 * @host: (nullable) (transfer none): what carries it, or %NULL for a
 *   computer placed as a block
 *
 * The host must outlive its computer or clear itself first.
 */
void
craft_computer_set_host(
	CraftComputer     *self,
	CraftComputerHost *host
){
	g_return_if_fail(CRAFT_IS_COMPUTER(self));
	g_return_if_fail(host == NULL || CRAFT_IS_COMPUTER_HOST(host));
	self->host = host;
}

/**
 * craft_computer_get_host:
 * @self: a computer
 *
 * Returns: (transfer none) (nullable): what carries it
 */
CraftComputerHost *
craft_computer_get_host(
	CraftComputer *self
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), NULL);
	return self->host;
}

/**
 * craft_computer_get_position:
 * @self: a computer
 * @x: (out): block x
 * @y: (out): block y
 * @z: (out): block z
 *
 * Where it is: its block, or where its host is.
 */
void
craft_computer_get_position(
	CraftComputer *self,
	gint          *x,
	gint          *y,
	gint          *z
){
	g_return_if_fail(CRAFT_IS_COMPUTER(self));
	if (self->host != NULL)
		craft_computer_host_get_position(self->host, x, y, z);
	else
		craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), x, y, z);
}

/**
 * craft_computer_set_radio_base:
 * @self: a computer
 * @range: blocks its own radio reaches (0: none)
 *
 * A computer with a radio built in (a pocket computer) reaches at least
 * this far, with or without a radio next to it.
 */
void
craft_computer_set_radio_base(
	CraftComputer *self,
	gint           range
){
	g_return_if_fail(CRAFT_IS_COMPUTER(self));
	self->radio_base = MAX(0, range);
	self->radio_range = MAX(self->radio_range, self->radio_base);
}

/**
 * craft_computer_get_radio_range:
 * @self: a computer
 *
 * Returns: how far the best radio next to it reaches (0: none), as of
 *   its last look (every second while it is on)
 */
gint
craft_computer_get_radio_range(
	CraftComputer *self
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), 0);
	return self->radio_range;
}

/**
 * craft_computer_get_tick: (skip)
 * @self: a computer
 *
 * Returns: (transfer none) (nullable): the tick it is running in (set
 *   only during its tick: a peripheral it calls finds its region here)
 */
CraftEntityTick *
craft_computer_get_tick(
	CraftComputer *self
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), NULL);
	return self->ctx;
}

/**
 * craft_computer_tick_hosted:
 * @self: a computer with a host
 * @ctx: the tick of the region its host is in
 *
 * Runs one tick of a carried computer (a placed one is ticked as a
 * block entity).
 */
void
craft_computer_tick_hosted(
	CraftComputer   *self,
	CraftEntityTick *ctx
){
	g_return_if_fail(CRAFT_IS_COMPUTER(self));
	craft_block_entity_tick(CRAFT_BLOCK_ENTITY(self), ctx);
}

/**
 * craft_computer_net_call: (skip)
 * @self: a computer (during its tick)
 * @op: what (see craft_internet_call())
 * @args: (nullable): its arguments
 * @error: return location for a #GError
 *
 * What a program asks of the game's own net (0.84).
 *
 * Returns: (transfer full) (nullable): the answer
 */
GVariant *
craft_computer_net_call(
	CraftComputer  *self,
	const gchar    *op,
	GVariant       *args,
	GError        **error
){
	GVariant *out;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), NULL);
	if (self->ctx == NULL || self->id == 0 || op == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "not now");
		return NULL;
	}
	/* (0.87) the ai table of every runtime comes this way too */
	out = (g_strcmp0(op, "ai") == 0) ? craft_ai_call(self->ctx->server, self->id, args, error)
	                                 : craft_internet_call(self->ctx->server, CRAFT_NET_COMPUTER_ID(self->id), op, args, error);
	return (out != NULL) ? g_variant_ref_sink(out) : NULL;
}

/**
 * craft_computer_robot_send:
 * @self: a computer (during its tick)
 * @robot: the robot's id, 16 hex digits
 * @code: its six-digit pairing code
 * @command: deploy, bindMode, setMode, start, stop or getTerminal
 * @args: (nullable): the command's arguments
 * @error: return location for a #GError
 *
 * Sends a robot a command over the radio (0.40); the answer comes as a
 * `robot_reply` event.  Counts as a modem send.
 *
 * Returns: whether it was sent
 */
gboolean
craft_computer_robot_send(
	CraftComputer  *self,
	const gchar    *robot,
	const gchar    *code,
	const gchar    *command,
	GVariant       *args,
	GError        **error
){
	static const gchar *const allowed[] = { "deploy", "bindMode", "setMode", "start", "stop", "getTerminal", NULL };
	guint64 uid;
	gint pos[3];
	guint i;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), FALSE);
	if (self->ctx == NULL || self->transmits >= TRANSMITS_PER_TICK)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "cannot send now");
		return FALSE;
	}
	if (robot == NULL || strlen(robot) != 16 || !g_ascii_string_to_unsigned(robot, 16, 1, G_MAXUINT64, &uid, NULL) ||
	    code == NULL || strlen(code) < 6 || strlen(code) > 15)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "a robot id is 16 hex digits, its code 6 to 15 characters");
		return FALSE;
	}
	for (i = 0; allowed[i] != NULL && g_strcmp0(allowed[i], command) != 0; i++)
		;
	/* Fix: CWE-400 - a deploy carries a program: 64 KiB at most over the radio */
	if (allowed[i] == NULL || (args != NULL && g_variant_get_size(args) > 64 * 1024))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no such command, or too large");
		return FALSE;
	}
	self->transmits++;
	craft_computer_get_position(self, &pos[0], &pos[1], &pos[2]);
	craft_computer_net_robot(self->ctx->server, self->id, pos, self->radio_range, uid, code, command, args);
	return TRUE;
}

/* ── the host API: modems and http ───────────────────────────────────── */

#define MAX_CHANNELS (128)

/**
 * craft_computer_modem_open:
 * @self: a computer
 * @channel: a channel (0..65535)
 * @open: listen on it or stop
 *
 * Returns: %FALSE when too many channels are open already
 */
gboolean
craft_computer_modem_open(
	CraftComputer *self,
	guint          channel,
	gboolean       open
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), FALSE);
	if (!open)
	{
		g_hash_table_remove(self->channels, GUINT_TO_POINTER(channel + 1));
		return TRUE;
	}
	if (g_hash_table_size(self->channels) >= MAX_CHANNELS || channel > 65535)
		return FALSE;
	g_hash_table_add(self->channels, GUINT_TO_POINTER(channel + 1));
	return TRUE;
}

/**
 * craft_computer_modem_is_open:
 * @self: a computer
 * @channel: a channel
 *
 * Returns: whether it listens on @channel
 */
gboolean
craft_computer_modem_is_open(
	CraftComputer *self,
	guint          channel
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), FALSE);
	return self->on && g_hash_table_contains(self->channels, GUINT_TO_POINTER(channel + 1));
}

/**
 * craft_computer_modem_transmit:
 * @self: a computer (during its tick)
 * @channel: the channel
 * @reply: the channel answers should use
 * @message: the message (UTF-8, at most 64 KiB)
 *
 * Sends to every computer in range listening on @channel; delivery is at
 * the end of the server tick.
 *
 * Returns: %FALSE when the message is invalid
 */
gboolean
craft_computer_modem_transmit(
	CraftComputer *self,
	guint          channel,
	guint          reply,
	const gchar   *message
){
	gint pos[3];

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), FALSE);
	if (self->ctx == NULL || message == NULL || strlen(message) > 65536 || !g_utf8_validate(message, -1, NULL) ||
	    channel > 65535 || reply > 65535 || self->transmits >= TRANSMITS_PER_TICK)
		return FALSE;
	self->transmits++;
	craft_computer_get_position(self, &pos[0], &pos[1], &pos[2]);
	craft_computer_net_transmit(self->ctx->server, self->id, pos, self->radio_range, channel, reply, message);
	return TRUE;
}

/**
 * craft_computer_http_get:
 * @self: a computer (during its tick)
 * @url: an http or https URL
 * @error: return location for a #GError
 *
 * Starts a GET request, if the server's http capability allows it.
 *
 * Returns: the request's id (its answer is an `http_success` or
 *   `http_failure` event carrying it), or 0 with @error set
 */
guint
craft_computer_http_get(
	CraftComputer  *self,
	const gchar    *url,
	GError        **error
){
	CraftServer *server;
	gint64 now = g_get_monotonic_time();
	gint64 limit;
	guint id;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), 0);
	if (self->ctx == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "no server");
		return 0;
	}
	server = self->ctx->server;
	/* the rate: requests in the last minute */
	while (self->http_times->len > 0 && now - g_array_index(self->http_times, gint64, 0) > 60 * G_USEC_PER_SEC)
		g_array_remove_index(self->http_times, 0);
	limit = craft_config_get_int(server->config, "server.computers.capabilities.http.requests_per_minute");
	if ((gint64)self->http_times->len >= limit)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "too many requests; wait a little");
		return 0;
	}
	id = self->next_request++;
	if (!craft_computer_net_http_get(server, self->id, id, url, error))
		return 0;
	g_array_append_val(self->http_times, now);
	return id;
}

/* ── the host API: websockets ────────────────────────────────────────── */

#define SOCKETS_MAX (4)

/**
 * craft_computer_websocket_open:
 * @self: a computer (during its tick)
 * @url: a ws or wss URL
 * @error: return location for a #GError
 *
 * Starts connecting, if the server grants the websocket capability (read
 * live, like http's, so an operator can turn it off at any time).  The
 * host allow-list, private-range refusal and request rate of http apply.
 * A computer has at most four sockets open.
 *
 * Returns: the socket's id (`websocket_success` or `websocket_failure`
 *   follows with it; then `websocket_message` and `websocket_closed`),
 *   or 0 with @error set
 */
guint
craft_computer_websocket_open(
	CraftComputer  *self,
	const gchar    *url,
	GError        **error
){
	CraftServer *server;
	gint64 now = g_get_monotonic_time();
	gint64 limit;
	guint id;

	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), 0);
	if (self->ctx == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "no server");
		return 0;
	}
	if (g_hash_table_size(self->sockets) >= SOCKETS_MAX)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "too many open websockets");
		return 0;
	}
	server = self->ctx->server;
	/* the same rate as http: connections in the last minute */
	while (self->http_times->len > 0 && now - g_array_index(self->http_times, gint64, 0) > 60 * G_USEC_PER_SEC)
		g_array_remove_index(self->http_times, 0);
	limit = craft_config_get_int(server->config, "server.computers.capabilities.http.requests_per_minute");
	if ((gint64)self->http_times->len >= limit)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "too many requests; wait a little");
		return 0;
	}
	id = self->next_request++;
	if (!craft_computer_net_websocket_open(server, self->id, id, url, error))
		return 0;
	g_array_append_val(self->http_times, now);
	g_hash_table_add(self->sockets, GUINT_TO_POINTER(id));
	return id;
}

/**
 * craft_computer_websocket_send:
 * @self: a computer (during its tick)
 * @id: an open socket
 * @data: (array length=len): the message (sent as text when it is valid
 *   UTF-8, as binary otherwise)
 * @len: its length (at most http.max_response_bytes)
 * @error: return location for a #GError
 *
 * Returns: %TRUE when queued for sending
 */
gboolean
craft_computer_websocket_send(
	CraftComputer  *self,
	guint           id,
	const guint8   *data,
	gsize           len,
	GError        **error
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), FALSE);
	if (self->ctx == NULL || !g_hash_table_contains(self->sockets, GUINT_TO_POINTER(id)))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CLOSED, "no such websocket");
		return FALSE;
	}
	if (self->transmits >= TRANSMITS_PER_TICK)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "too many messages this tick");
		return FALSE;
	}
	self->transmits++;
	return craft_computer_net_websocket_send(self->ctx->server, self->id, id, data, len, error);
}

/**
 * craft_computer_websocket_close:
 * @self: a computer (during its tick)
 * @id: a socket
 *
 * Closes it; no more events come for it.
 */
void
craft_computer_websocket_close(
	CraftComputer *self,
	guint          id
){
	g_return_if_fail(CRAFT_IS_COMPUTER(self));
	if (!g_hash_table_remove(self->sockets, GUINT_TO_POINTER(id)) || self->ctx == NULL)
		return;
	craft_computer_net_websocket_close(self->ctx->server, self->id, id);
}

/**
 * craft_computer_websocket_is_open:
 * @self: a computer
 * @id: a socket id
 *
 * The server asks this before it hands the computer a websocket event:
 * a socket the computer closed (or forgot when it stopped) is closed on
 * the http thread instead.
 *
 * Returns: whether the computer still has that socket
 */
gboolean
craft_computer_websocket_is_open(
	CraftComputer *self,
	guint          id
){
	g_return_val_if_fail(CRAFT_IS_COMPUTER(self), FALSE);
	return self->on && self->vm != NULL && g_hash_table_contains(self->sockets, GUINT_TO_POINTER(id));
}

/**
 * craft_computer_websocket_forget: (skip)
 * @self: a computer
 * @id: a socket the http thread closed
 *
 * Drops a socket the far end (or the network) closed.
 */
void
craft_computer_websocket_forget(
	CraftComputer *self,
	guint          id
){
	g_return_if_fail(CRAFT_IS_COMPUTER(self));
	g_hash_table_remove(self->sockets, GUINT_TO_POINTER(id));
}
