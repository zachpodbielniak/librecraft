/* craft-computer-vm-tallow.c - tallow computers (the suet VM)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Programs are Tallow, run by libtallow-suet's bytecode VM inside the
 * server.  The sandbox is suet's: no capability granted (no files,
 * network, processes or environment of the server), GIR restricted to
 * nothing, and memory and call-depth limits.  The only way out is the
 * host module `craft` below, whose functions are the computer's host API
 * (craft-computer.c), the same for every runtime.
 *
 * A program runs as a suet task (tallow 0.38): each resume() runs at most
 * the tick's instruction budget and returns RUNNING when it is used up,
 * so a long computation simply spans ticks.  `craft.pull_event()` and
 * `craft.read_line()` suspend the program (tallow_suet_host_yield()); the
 * computer resumes it with the event, which becomes the call's result.
 *
 * `craft.run(path)` runs another program from the computer's files: it
 * gets a TallowSuet of its own (a suet runs one task at a time), its task
 * goes on top of a small stack and is driven until it ends; then the
 * caller goes on with the program's exit status.
 *
 * Everything here runs on the computer's region thread during its tick.
 */

#include "craft-server-private.h"

#include <tallow-suet.h>

#define MAX_NESTING (8)
#define MAX_DEPTH   (2000)
#define READ_LINE_MAX    (256)

/*
 * Fix: CWE-400 / CWE-770 Uncontrolled Resource Consumption - the limits the
 * instruction budget cannot see.  A program's steps are counted, but what
 * a host function does for one step is not, and a nested craft.run() is a
 * whole compile:
 *
 * - SLICE_STEPS / RESUME_USEC: a resume runs the program in short slices
 *   and stops (RUNNING, it goes on next tick) once RESUME_USEC of wall
 *   clock are gone, so a program whose steps are expensive (a string
 *   concatenation of a megabyte, a host call that scrolls the terminal)
 *   cannot hold the region's tick for the whole instruction budget.
 * - PRINT_MAX: print() and the program's output scroll the terminal, which
 *   costs per line; past this many bytes only the tail (what the 51 x 19
 *   screen would show anyway) is written.
 * - SOURCE_MAX / STARTS_PER_RESUME: craft.run() reads, compiles and builds
 *   a VM for another program; a loop of them was a compile per step.
 * - ARG_MAX: text a program hands to craft.call() (parsed as GVariant text)
 *   and craft.queue_event().
 * - SANDBOX_DIR: see start_program().
 */
#define SLICE_STEPS        (256)
#define RESUME_USEC        (10 * 1000)
#define PRINT_MAX          (2048)
#define SOURCE_MAX         (128 * 1024)
#define STARTS_PER_RESUME  (4)
#define ARG_MAX_BYTES      (65536)
#define MIN_FRAME_MEMORY   (65536)
#define SANDBOX_DIR        "<craft>"

/* the host module every program can import */
static const gchar craft_module[] =
	"module craft;\n"
	"\n"
	"/* the terminal (51 x 19; the cursor is 1-based) */\n"
	"extern fn write(text: str) = \"craft_write\";\n"
	"extern fn clear() = \"craft_clear\";\n"
	"extern fn set_cursor(x: i64, y: i64) = \"craft_set_cursor\";\n"
	"extern fn cursor_x() -> i64 = \"craft_cursor_x\";\n"
	"extern fn cursor_y() -> i64 = \"craft_cursor_y\";\n"
	"extern fn scroll(lines: i64) = \"craft_scroll\";\n"
	"\n"
	"/* events: the name first, then the arguments as text; \"\" waits for any */\n"
	"extern fn pull_event(filter: str) -> own [str] = \"craft_pull_event\";\n"
	"extern fn queue_event(name: str, arg: str) ! GError = \"craft_queue_event\";\n"
	"/* a line from the keyboard, edited and echoed by the computer */\n"
	"extern fn read_line() -> own str = \"craft_read_line\";\n"
	"\n"
	"/* files: the computer's own, rom/ (read only), shared/ (when granted) */\n"
	"extern fn read_file(path: str) -> own str ! GError = \"craft_read_file\";\n"
	"extern fn write_file(path: str, text: str, append: bool) -> bool ! GError = \"craft_write_file\";\n"
	"extern fn list(path: str) -> own [str] ! GError = \"craft_list\";\n"
	"extern fn remove(path: str) -> bool ! GError = \"craft_remove\";\n"
	"extern fn make_dir(path: str) -> bool ! GError = \"craft_make_dir\";\n"
	"extern fn exists(path: str) -> bool = \"craft_exists\";\n"
	"extern fn is_dir(path: str) -> bool = \"craft_is_dir\";\n"
	"extern fn free_space(path: str) -> i64 = \"craft_free_space\";\n"
	"\n"
	"/* peripherals: \"side kind\" per entry; arguments and results as GVariant text */\n"
	"extern fn peripherals() -> own [str] = \"craft_peripherals\";\n"
	"extern fn call(side: str, method: str, args: str) -> own str ! GError = \"craft_call\";\n"
	"\n"
	"/* time and power */\n"
	"extern fn start_timer(seconds: f64) -> i64 = \"craft_start_timer\";\n"
	"extern fn clock() -> f64 = \"craft_clock\";\n"
	"extern fn epoch_utc() -> i64 ! GError = \"craft_epoch_utc\";\n"
	"extern fn id() -> i64 = \"craft_id\";\n"
	"extern fn shutdown(reboot: bool) = \"craft_shutdown\";\n"
	"\n"
	"/* modems and the network (http and websocket when the server grants them) */\n"
	"extern fn modem_open(channel: i64, open: bool) -> bool = \"craft_modem_open\";\n"
	"extern fn modem_transmit(channel: i64, reply: i64, message: str) -> bool = \"craft_modem_transmit\";\n"
	"/* the game's own net: net(\"send\", \"gpu3\", \"80\", \"hello\"); see docs/computers/net-api.org */\n"
	"extern fn net(op: str, a: str, b: str, c: str) -> own str ! GError = \"craft_net\";\n"
	"extern fn http_request(url: str) -> i64 ! GError = \"craft_http_request\";\n"
	"extern fn websocket_connect(url: str) -> i64 ! GError = \"craft_websocket_connect\";\n"
	"extern fn websocket_send(socket: i64, text: str) -> bool ! GError = \"craft_websocket_send\";\n"
	"extern fn websocket_close(socket: i64) = \"craft_websocket_close\";\n"
	"\n"
	"/* runs another program from the computer's files; its exit status */\n"
	"extern fn run(path: str) -> i64 ! GError = \"craft_run\";\n"
	"/* the words of a line after the first @n, as typed */\n"
	"extern fn rest(line: str, n: i64) -> own str = \"craft_rest\";\n";

/* what a suspended program waits for */
typedef enum
{
	WAIT_NONE,      /* it computes (or has not started) */
	WAIT_EVENT,     /* craft.pull_event(filter) */
	WAIT_LINE,      /* craft.read_line(): the host edits the line */
	WAIT_PROGRAM    /* craft.run(): the program above it on the stack */
} WaitKind;

typedef struct
{
	TallowSuet     *suet;     /* (owned) */
	TallowSuetTask *task;     /* (owned) (nullable) */
	WaitKind        wait;
	gchar          *filter;   /* (nullable) for WAIT_EVENT */
} Frame;

struct _CraftComputerVmTallow
{
	GObject        parent_instance;

	CraftComputer *computer;   /* (unowned) it owns us */
	gsize          max_memory;
	GPtrArray     *stack;      /* (element-type Frame) the BIOS first */
	GString       *line;       /* what read_line() has so far */
	gint           line_x;     /* where the line started */
	gint           line_y;
	guint          starts;     /* programs craft.run() started in this resume */
};

static void craft_computer_vm_tallow_iface_init (CraftComputerVmInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftComputerVmTallow, craft_computer_vm_tallow, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_COMPUTER_VM, craft_computer_vm_tallow_iface_init))

static void
frame_free(
	gpointer data
){
	Frame *f = data;

	/* a live task is cancelled when its last reference goes */
	g_clear_pointer(&f->task, tallow_suet_task_unref);
	g_clear_object(&f->suet);
	g_free(f->filter);
	g_free(f);
}

static Frame *
top(
	CraftComputerVmTallow *self
){
	return (self->stack->len > 0) ? g_ptr_array_index(self->stack, self->stack->len - 1) : NULL;
}

/* ── terminal output (print, printerr and write of the program) ──────── */

/* the cursor to the start of the next row, scrolling at the bottom */
static void
newline(
	CraftComputer *c
){
	gint x;
	gint y;

	craft_computer_term_get_cursor(c, &x, &y);
	if (y >= CRAFT_TERM_HEIGHT)
	{
		craft_computer_term_scroll(c, 1);
		craft_computer_term_set_cursor(c, 1, CRAFT_TERM_HEIGHT);
	}
	else
	{
		craft_computer_term_set_cursor(c, 1, y + 1);
	}
}

/* writes @text, wrapping at the edge and at newlines */
static void
term_print(
	CraftComputer *c,
	const gchar   *text
){
	const gchar *p = text;

	/*
	 * Fix: CWE-400 - every line of a long text scrolls the screen.  A
	 * program may print a megabyte string again and again within one
	 * budget; only the tail can still be on the screen, so only it is
	 * written (from a character boundary).
	 */
	if (p != NULL && strnlen(p, PRINT_MAX * 4) > PRINT_MAX)
	{
		gsize total = strlen(p);

		p += total - PRINT_MAX;
		while ((*p & 0xc0) == 0x80)
			p++;
	}
	while (p != NULL && *p != '\0')
	{
		const gchar *nl = strchr(p, '\n');
		gsize n = (nl != NULL) ? (gsize)(nl - p) : strlen(p);
		gint x;
		gint y;

		while (n > 0)
		{
			gsize room;
			gsize take;
			g_autofree gchar *chunk = NULL;

			craft_computer_term_get_cursor(c, &x, &y);
			room = (x <= CRAFT_TERM_WIDTH) ? (gsize)(CRAFT_TERM_WIDTH - x + 1) : 0;
			if (room == 0)
			{
				newline(c);
				continue;
			}
			/* whole characters only */
			take = MIN(n, room);
			while (take < n && take > 0 && (p[take] & 0xc0) == 0x80)
				take--;
			chunk = g_strndup(p, take);
			craft_computer_term_write(c, chunk);
			p += take;
			n -= take;
			if (n > 0)
				newline(c);
		}
		if (nl == NULL)
			break;
		newline(c);
		p = nl + 1;
	}
}

static void
on_output(
	TallowSuet  *suet,
	const gchar *text,
	gboolean     is_error,
	gpointer     data
){
	CraftComputerVmTallow *self = data;

	(void)suet;
	(void)is_error;
	if (self->computer != NULL)
		term_print(self->computer, text);
}

/* ── host functions ──────────────────────────────────────────────────── */

#define HOST(self_) (CRAFT_COMPUTER_VM_TALLOW(self_)->computer)

static const gchar *
arg_str(
	const GValue *args,
	guint         n_args,
	guint         i
){
	if (i >= n_args || !G_VALUE_HOLDS_STRING(&args[i]))
		return "";
	return g_value_get_string(&args[i]) != NULL ? g_value_get_string(&args[i]) : "";
}

static gint64
arg_int(
	const GValue *args,
	guint         n_args,
	guint         i
){
	if (i >= n_args)
		return 0;
	if (G_VALUE_HOLDS_INT64(&args[i]))
		return g_value_get_int64(&args[i]);
	if (G_VALUE_HOLDS_INT(&args[i]))
		return g_value_get_int(&args[i]);
	return 0;
}

static gboolean
arg_bool(
	const GValue *args,
	guint         n_args,
	guint         i
){
	return i < n_args && G_VALUE_HOLDS_BOOLEAN(&args[i]) && g_value_get_boolean(&args[i]);
}

static gdouble
arg_double(
	const GValue *args,
	guint         n_args,
	guint         i
){
	if (i >= n_args)
		return 0.0;
	if (G_VALUE_HOLDS_DOUBLE(&args[i]))
		return g_value_get_double(&args[i]);
	if (G_VALUE_HOLDS_INT64(&args[i]))
		return (gdouble)g_value_get_int64(&args[i]);
	return 0.0;
}

static void
set_int(
	GValue *result,
	gint64  v
){
	g_value_init(result, G_TYPE_INT64);
	g_value_set_int64(result, v);
}

static void
set_bool(
	GValue   *result,
	gboolean  v
){
	g_value_init(result, G_TYPE_BOOLEAN);
	g_value_set_boolean(result, v);
}

static void
set_string_take(
	GValue *result,
	gchar  *v
){
	g_value_init(result, G_TYPE_STRING);
	g_value_take_string(result, v);
}

static void
set_strv_take(
	GValue  *result,
	gchar  **v
){
	g_value_init(result, G_TYPE_STRV);
	g_value_take_boxed(result, v);
}

static gchar **
ptr_array_to_strv(
	GPtrArray *names
){
	gchar **v = g_new0(gchar *, names->len + 1);
	guint i;

	for (i = 0; i < names->len; i++)
		v[i] = g_strdup(g_ptr_array_index(names, i));
	return v;
}

/* terminal */

static gboolean
h_write(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	(void)suet; (void)result; (void)error;
	craft_computer_term_write(HOST(data), arg_str(args, n_args, 0));
	return TRUE;
}

static gboolean
h_clear(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	(void)suet; (void)args; (void)n_args; (void)result; (void)error;
	craft_computer_term_clear(HOST(data), FALSE);
	return TRUE;
}

static gboolean
h_set_cursor(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	(void)suet; (void)result; (void)error;
	craft_computer_term_set_cursor(HOST(data), (gint)CLAMP(arg_int(args, n_args, 0), -100000, 100000),
	                               (gint)CLAMP(arg_int(args, n_args, 1), -100000, 100000));
	return TRUE;
}

static gboolean
h_cursor_x(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	gint x;
	gint y;

	(void)suet; (void)args; (void)n_args; (void)error;
	craft_computer_term_get_cursor(HOST(data), &x, &y);
	set_int(result, x);
	return TRUE;
}

static gboolean
h_cursor_y(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	gint x;
	gint y;

	(void)suet; (void)args; (void)n_args; (void)error;
	craft_computer_term_get_cursor(HOST(data), &x, &y);
	set_int(result, y);
	return TRUE;
}

static gboolean
h_scroll(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	(void)suet; (void)result; (void)error;
	craft_computer_term_scroll(HOST(data), (gint)CLAMP(arg_int(args, n_args, 0), -100, 100));
	return TRUE;
}

/* events: the program is suspended; resume() supplies the result */

static gboolean
h_pull_event(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	CraftComputerVmTallow *self = data;
	Frame *f = top(self);
	const gchar *filter = arg_str(args, n_args, 0);

	(void)result;
	if (f == NULL || f->suet != suet || !tallow_suet_host_yield(suet))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "pull_event: only a running program can wait");
		return FALSE;
	}
	f->wait = WAIT_EVENT;
	g_free(f->filter);
	f->filter = (*filter != '\0') ? g_strdup(filter) : NULL;
	return TRUE;
}

static gboolean
h_read_line(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	CraftComputerVmTallow *self = data;
	Frame *f = top(self);

	(void)args; (void)n_args; (void)result;
	if (f == NULL || f->suet != suet || !tallow_suet_host_yield(suet))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "read_line: only a running program can wait");
		return FALSE;
	}
	f->wait = WAIT_LINE;
	g_string_truncate(self->line, 0);
	craft_computer_term_get_cursor(self->computer, &self->line_x, &self->line_y);
	return TRUE;
}

static gboolean
h_queue_event(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	const gchar *name = arg_str(args, n_args, 0);
	const gchar *arg = arg_str(args, n_args, 1);

	(void)suet; (void)result;
	/*
	 * Fix: CWE-20 Improper Input Validation - g_variant_new_parsed("%s")
	 * criticals (and aborts under G_DEBUG=fatal-criticals) on text that is
	 * not UTF-8, and a megabyte-long name was copied into the queue.  The
	 * event is refused as an error the program can handle instead.
	 */
	if (strlen(name) > ARG_MAX_BYTES || strlen(arg) > ARG_MAX_BYTES || !g_utf8_validate(name, -1, NULL) ||
	    !g_utf8_validate(arg, -1, NULL))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "queue_event: invalid or too long event");
		return FALSE;
	}
	craft_computer_queue_event(HOST(data), g_variant_new_parsed("(%s, [<%s>])", name, arg));
	return TRUE;
}

/* files */

static gboolean
h_read_file(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	g_autoptr(GBytes) bytes = craft_computer_fs_read(HOST(data), arg_str(args, n_args, 0), error);
	gsize len;
	const gchar *p;

	(void)suet;
	if (bytes == NULL)
		return FALSE;
	p = g_bytes_get_data(bytes, &len);
	if (!g_utf8_validate(p, (gssize)len, NULL) || memchr(p, '\0', len) != NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "not a text file");
		return FALSE;
	}
	set_string_take(result, g_strndup(p, len));
	return TRUE;
}

static gboolean
h_write_file(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	const gchar *text = arg_str(args, n_args, 1);

	(void)suet;
	if (!craft_computer_fs_write(HOST(data), arg_str(args, n_args, 0), (const guint8 *)text, strlen(text),
	                             arg_bool(args, n_args, 2), error))
		return FALSE;
	set_bool(result, TRUE);
	return TRUE;
}

static gboolean
h_list(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	g_autoptr(GPtrArray) names = craft_computer_fs_list(HOST(data), arg_str(args, n_args, 0), error);

	(void)suet;
	if (names == NULL)
		return FALSE;
	set_strv_take(result, ptr_array_to_strv(names));
	return TRUE;
}

static gboolean
h_remove(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	(void)suet;
	if (!craft_computer_fs_delete(HOST(data), arg_str(args, n_args, 0), error))
		return FALSE;
	set_bool(result, TRUE);
	return TRUE;
}

static gboolean
h_make_dir(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	(void)suet;
	if (!craft_computer_fs_make_dir(HOST(data), arg_str(args, n_args, 0), error))
		return FALSE;
	set_bool(result, TRUE);
	return TRUE;
}

static gboolean
h_exists(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	(void)suet; (void)error;
	set_bool(result, craft_computer_fs_exists(HOST(data), arg_str(args, n_args, 0)));
	return TRUE;
}

static gboolean
h_is_dir(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	(void)suet; (void)error;
	set_bool(result, craft_computer_fs_is_dir(HOST(data), arg_str(args, n_args, 0)));
	return TRUE;
}

static gboolean
h_free_space(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	(void)suet; (void)error;
	set_int(result, (gint64)craft_computer_fs_free_at(HOST(data), arg_str(args, n_args, 0)));
	return TRUE;
}

/* peripherals */

static gboolean
h_peripherals(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	CraftComputer *c = HOST(data);
	g_autoptr(GPtrArray) sides = craft_computer_peripheral_names(c);
	g_autoptr(GPtrArray) out = g_ptr_array_new_with_free_func(g_free);
	guint i;

	(void)suet; (void)args; (void)n_args; (void)error;
	for (i = 0; sides != NULL && i < sides->len; i++)
	{
		const gchar *side = g_ptr_array_index(sides, i);
		CraftBlockEntity *e = craft_computer_peripheral(c, side);

		g_ptr_array_add(out, g_strdup_printf("%s %s", side, e != NULL ? craft_block_entity_get_kind(e) : "?"));
	}
	set_strv_take(result, ptr_array_to_strv(out));
	return TRUE;
}

static gboolean
h_call(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	const gchar *text = arg_str(args, n_args, 2);
	g_autoptr(GVariant) value = NULL;
	g_autoptr(GVariant) out = NULL;
	GError *local = NULL;

	(void)suet;
	/* Fix: CWE-400 - the text is parsed by GLib on the server: bound what a program may hand it */
	if (strlen(text) > ARG_MAX_BYTES)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "call: arguments too long");
		return FALSE;
	}
	if (*text != '\0')
	{
		value = g_variant_parse(NULL, text, NULL, NULL, error);
		if (value == NULL)
			return FALSE;
	}
	out = craft_computer_peripheral_call(HOST(data), arg_str(args, n_args, 0), arg_str(args, n_args, 1), value, &local);
	if (local != NULL)
	{
		g_propagate_error(error, local);
		return FALSE;
	}
	set_string_take(result, out != NULL ? g_variant_print(out, FALSE) : g_strdup(""));
	return TRUE;
}

/* time and power */

static gboolean
h_start_timer(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	(void)suet; (void)error;
	set_int(result, craft_computer_start_timer(HOST(data), arg_double(args, n_args, 0)));
	return TRUE;
}

static gboolean
h_clock(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	(void)suet; (void)args; (void)n_args; (void)error;
	g_value_init(result, G_TYPE_DOUBLE);
	g_value_set_double(result, craft_computer_get_clock(HOST(data)));
	return TRUE;
}

static gboolean
h_epoch_utc(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	gint64 ms;

	(void)suet; (void)args; (void)n_args;
	if (!craft_computer_real_time(HOST(data), &ms, error))
		return FALSE;
	set_int(result, ms);
	return TRUE;
}

static gboolean
h_id(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	(void)suet; (void)args; (void)n_args; (void)error;
	set_int(result, craft_computer_get_id(HOST(data)));
	return TRUE;
}

static gboolean
h_shutdown(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	(void)suet; (void)result; (void)error;
	craft_computer_shutdown(HOST(data), arg_bool(args, n_args, 0));
	return TRUE;
}

/* modems and the network */

static gboolean
h_modem_open(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	gint64 ch = arg_int(args, n_args, 0);

	(void)suet; (void)error;
	set_bool(result, ch >= 0 && ch <= 65535 && craft_computer_modem_open(HOST(data), (guint)ch, arg_bool(args, n_args, 1)));
	return TRUE;
}

static gboolean
h_modem_transmit(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	gint64 ch = arg_int(args, n_args, 0);
	gint64 reply = arg_int(args, n_args, 1);

	(void)suet; (void)error;
	set_bool(result, ch >= 0 && ch <= 65535 && reply >= 0 && reply <= 65535 &&
	                 craft_computer_modem_transmit(HOST(data), (guint)ch, (guint)reply, arg_str(args, n_args, 2)));
	return TRUE;
}

/* net(op, a, b, c): "" for arguments left out; a text answer as it is, others as GVariant text */
static gboolean
h_net(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	g_autoptr(GVariant) list = NULL;
	g_autoptr(GVariant) out = NULL;
	GVariantBuilder b;
	GError *local = NULL;
	guint i;
	guint last = 0;

	(void)suet;
	for (i = 1; i < 4; i++)
		if (*arg_str(args, n_args, i) != '\0')
			last = i;
	g_variant_builder_init(&b, G_VARIANT_TYPE("av"));
	for (i = 1; i <= last; i++)
		g_variant_builder_add(&b, "v", g_variant_new_string(arg_str(args, n_args, i)));
	list = g_variant_ref_sink(g_variant_builder_end(&b));
	out = craft_computer_net_call(HOST(data), arg_str(args, n_args, 0), list, &local);
	if (local != NULL)
	{
		g_propagate_error(error, local);
		return FALSE;
	}
	set_string_take(result, out == NULL ? g_strdup("") : g_variant_is_of_type(out, G_VARIANT_TYPE_STRING) ? g_variant_dup_string(out, NULL)
	                                                                                                      : g_variant_print(out, FALSE));
	return TRUE;
}

static gboolean
h_http_request(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	guint id = craft_computer_http_get(HOST(data), arg_str(args, n_args, 0), error);

	(void)suet;
	if (id == 0)
		return FALSE;
	set_int(result, id);
	return TRUE;
}

static gboolean
h_websocket_connect(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	guint id = craft_computer_websocket_open(HOST(data), arg_str(args, n_args, 0), error);

	(void)suet;
	if (id == 0)
		return FALSE;
	set_int(result, id);
	return TRUE;
}

static gboolean
h_websocket_send(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	gint64 id = arg_int(args, n_args, 0);
	const gchar *text = arg_str(args, n_args, 1);

	(void)suet;
	if (id <= 0 || id > G_MAXUINT ||
	    !craft_computer_websocket_send(HOST(data), (guint)id, (const guint8 *)text, strlen(text), error))
	{
		if (error != NULL && *error == NULL)
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "bad socket");
		return FALSE;
	}
	set_bool(result, TRUE);
	return TRUE;
}

static gboolean
h_websocket_close(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	gint64 id = arg_int(args, n_args, 0);

	(void)suet; (void)result; (void)error;
	if (id > 0 && id <= G_MAXUINT)
		craft_computer_websocket_close(HOST(data), (guint)id);
	return TRUE;
}

/* the words of @line after the first @n (spaces between words skipped) */
static gboolean
h_rest(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	const gchar *p = arg_str(args, n_args, 0);
	gint64 n = arg_int(args, n_args, 1);
	gint64 i;

	(void)suet; (void)data; (void)error;
	/*
	 * Fix: CWE-834 Excessive Iteration - @n is the program's number: with
	 * 2^62 the loop below spun on the end of the string for years and held
	 * the region's tick (the instruction budget never saw it, this is one
	 * host call).  Nothing is left to skip once the string ends.
	 */
	for (i = 0; i < n && *p != '\0'; i++)
	{
		while (*p == ' ')
			p++;
		while (*p != '\0' && *p != ' ')
			p++;
	}
	while (*p == ' ')
		p++;
	set_string_take(result, g_strdup(p));
	return TRUE;
}

/*
 * h_denied:
 *
 * Stands in for functions of tallow's own standard library that reach the
 * server process itself and ask for no capability.
 *
 * Fix: CWE-749 Exposed Dangerous Method or Function / CWE-400 - the
 * sandbox lets a program call every C function the standard library
 * declares, because the library is trusted.  Two of those need no
 * capability and are not safe in a server: tallow.fuzz's fuzz_alarm()
 * arms SIGALRM in the server process (`import tallow.fuzz;
 * fuzz.fuzz_alarm(1);` killed the whole server a second later), and the
 * prelude's read_stdin() reads the server's standard input (blocking the
 * region's tick until the operator's console says something, and taking
 * what the operator types).  The sandbox_*() calls change the process's
 * confinement state.  A symbol bound to a host function is called instead
 * of the C function, so each is bound to this, which refuses.
 */
static gboolean
h_denied(
	TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data, GError **error
){
	(void)suet; (void)args; (void)n_args; (void)result; (void)data;
	g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_DENIED, "this function is not available to computers");
	return FALSE;
}

static gboolean h_run (TallowSuet *suet, const GValue *args, guint n_args, GValue *result, gpointer data,
                       GError **error);

typedef struct
{
	const gchar        *symbol;
	TallowSuetHostFunc  func;
} Binding;

static const Binding bindings[] = {
	{ "craft_write", h_write },
	{ "craft_clear", h_clear },
	{ "craft_set_cursor", h_set_cursor },
	{ "craft_cursor_x", h_cursor_x },
	{ "craft_cursor_y", h_cursor_y },
	{ "craft_scroll", h_scroll },
	{ "craft_pull_event", h_pull_event },
	{ "craft_queue_event", h_queue_event },
	{ "craft_read_line", h_read_line },
	{ "craft_read_file", h_read_file },
	{ "craft_write_file", h_write_file },
	{ "craft_list", h_list },
	{ "craft_remove", h_remove },
	{ "craft_make_dir", h_make_dir },
	{ "craft_exists", h_exists },
	{ "craft_is_dir", h_is_dir },
	{ "craft_free_space", h_free_space },
	{ "craft_peripherals", h_peripherals },
	{ "craft_call", h_call },
	{ "craft_start_timer", h_start_timer },
	{ "craft_clock", h_clock },
	{ "craft_epoch_utc", h_epoch_utc },
	{ "craft_id", h_id },
	{ "craft_shutdown", h_shutdown },
	{ "craft_modem_open", h_modem_open },
	{ "craft_modem_transmit", h_modem_transmit },
	{ "craft_net", h_net },
	{ "craft_http_request", h_http_request },
	{ "craft_websocket_connect", h_websocket_connect },
	{ "craft_websocket_send", h_websocket_send },
	{ "craft_websocket_close", h_websocket_close },
	{ "craft_run", h_run },
	{ "craft_rest", h_rest },
	/* the standard library's calls that reach the server process (see h_denied) */
	{ "tlw_read_stdin", h_denied },
	{ "tlw_fuzz_alarm", h_denied },
	{ "tlw_caps_sandbox_apply", h_denied },
	{ "tlw_caps_sandbox_apply_within", h_denied },
	{ "tlw_caps_sandbox_decline", h_denied }
};

/*
 * frame_memory:
 *
 * The heap a program may use at stack depth @depth (0 is the BIOS).
 *
 * Fix: CWE-770 Allocation of Resources Without Limits - every program a
 * craft.run() started got the computer's whole allowance, so a chain of
 * eight programs (MAX_NESTING) held eight times what the server granted
 * the computer.  The allowances are shares that add up to at most the
 * grant: the BIOS a quarter, the program the shell runs a half, and each
 * program it runs in turn half of the one below it.  (A share is never
 * below MIN_FRAME_MEMORY, or the whole grant when that is smaller, so a
 * tiny grant still boots.)
 */
static gsize
frame_memory(
	CraftComputerVmTallow *self,
	guint                  depth
){
	gsize share;
	gsize lowest = MIN(self->max_memory, (gsize)MIN_FRAME_MEMORY);

	if (depth == 0)
		share = self->max_memory / 4;
	else
		share = self->max_memory >> MIN(depth + 1, (guint)62);
	return MAX(share, lowest);
}

/*
 * new_suet:
 *
 * A sandboxed VM with the craft module and its host functions: no
 * capability granted (the sandbox refuses files, network, processes and
 * the environment of the server), no GIR namespace, our memory and depth
 * limits.  Steps are limited per resume, not overall.
 */
static TallowSuet *
new_suet(
	CraftComputerVmTallow *self,
	guint                  depth
){
	TallowSuet *suet = tallow_suet_new();
	g_autofree gchar *std = g_build_filename(craft_get_data_dir(), "tallow-std", NULL);
	guint i;

	/* an installed game carries tallow's standard library; a build tree uses tallow's own */
	if (g_file_test(std, G_FILE_TEST_IS_DIR))
		tallow_suet_set_std_dir(suet, std);
	tallow_suet_set_sandbox(suet, TRUE);
	tallow_suet_set_restrict_gir(suet, TRUE);
	tallow_suet_set_max_memory(suet, (gint64)frame_memory(self, depth));
	tallow_suet_set_max_depth(suet, MAX_DEPTH);
	tallow_suet_set_max_steps(suet, 0);
	tallow_suet_add_module_source(suet, "craft", craft_module);
	for (i = 0; i < G_N_ELEMENTS(bindings); i++)
		tallow_suet_add_host_function(suet, bindings[i].symbol, bindings[i].func, self, NULL);
	g_signal_connect(suet, "output", G_CALLBACK(on_output), self);
	return suet;
}

/* loads @source into a fresh VM and starts its main(): a new frame */
static Frame *
start_program(
	CraftComputerVmTallow  *self,
	const gchar            *name,
	const gchar            *source,
	GError                **error
){
	Frame *f = g_new0(Frame, 1);
	g_autofree gchar *qualified = NULL;

	f->suet = new_suet(self, self->stack->len);
	/*
	 * Fix: CWE-22 Path Traversal / CWE-200 Information Exposure - the
	 * program's name is also where its relative `import`s are looked up,
	 * and with the player's own file name ("hello.tlw") that was the
	 * server process's working directory: `import secret;` read any
	 * ./secret.tlw of the server's, outside the sandbox, and the compiler's
	 * diagnostics quoted its lines back to the player.  Under a directory
	 * that does not exist there is nothing to import (the standard library
	 * and the craft module are found by other means).
	 */
	qualified = g_strdup_printf(SANDBOX_DIR "/%s", name);
	if (!tallow_suet_load_source(f->suet, qualified, source, error) ||
	    (f->task = tallow_suet_begin_call(f->suet, "main", NULL, 0, error)) == NULL)
	{
		frame_free(f);
		return NULL;
	}
	return f;
}

/* craft.run(path): the program goes on top of the stack; the caller waits */
static gboolean
h_run(
	TallowSuet    *suet,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       data,
	GError       **error
){
	CraftComputerVmTallow *self = data;
	const gchar *path = arg_str(args, n_args, 0);
	Frame *caller = top(self);
	g_autoptr(GBytes) bytes = NULL;
	g_autofree gchar *source = NULL;
	Frame *f;
	gsize len;

	(void)result;
	if (caller == NULL || caller->suet != suet)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "run: no caller");
		return FALSE;
	}
	if (self->stack->len >= MAX_NESTING)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "run: programs nested too deep");
		return FALSE;
	}
	/* Fix: CWE-400 - a compile is far more than one step: a few a resume, of a bounded size */
	if (self->starts >= STARTS_PER_RESUME)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "run: starting programs too fast; wait a moment");
		return FALSE;
	}
	bytes = craft_computer_fs_read(self->computer, path, error);
	if (bytes == NULL)
		return FALSE;
	if (g_bytes_get_size(bytes) > SOURCE_MAX)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: program too large", path);
		return FALSE;
	}
	self->starts++;
	source = g_strndup(g_bytes_get_data(bytes, &len), g_bytes_get_size(bytes));
	if (strlen(source) != len || !g_utf8_validate(source, -1, NULL))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: not a text file", path);
		return FALSE;
	}
	f = start_program(self, path, source, error);
	if (f == NULL)
		return FALSE;
	/* only now: a failure above answers the caller with an error instead */
	if (!tallow_suet_host_yield(suet))
	{
		frame_free(f);
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "run: only a running program can run another");
		return FALSE;
	}
	caller->wait = WAIT_PROGRAM;
	g_ptr_array_add(self->stack, f);
	return TRUE;
}

/* ── the runtime ─────────────────────────────────────────────────────── */

/* the event as text for the program: its name, then its arguments */
static gchar **
event_strv(
	GVariant *event
){
	g_autoptr(GVariant) args = g_variant_get_child_value(event, 1);
	gsize n = g_variant_n_children(args);
	gchar **v = g_new0(gchar *, n + 2);
	gsize i;

	g_variant_get_child(event, 0, "s", &v[0]);
	for (i = 0; i < n; i++)
	{
		g_autoptr(GVariant) boxed = g_variant_get_child_value(args, i);
		g_autoptr(GVariant) a = g_variant_get_variant(boxed);

		if (g_variant_is_of_type(a, G_VARIANT_TYPE_STRING))
			v[i + 1] = g_variant_dup_string(a, NULL);
		else if (g_variant_is_of_type(a, G_VARIANT_TYPE_BYTESTRING))
		{
			gsize len;
			const gchar *b = g_variant_get_fixed_array(a, &len, 1);

			/* bytes (http bodies) as text, invalid sequences replaced */
			v[i + 1] = g_utf8_make_valid(b, (gssize)len);
		}
		else
			v[i + 1] = g_variant_print(a, FALSE);
	}
	return v;
}

/*
 * feed_line:
 *
 * read_line()'s editing: characters and pastes are added and echoed,
 * backspace removes one, Enter finishes.  Returns the finished line, or
 * %NULL while it goes on.
 */
static gchar *
feed_line(
	CraftComputerVmTallow *self,
	GVariant              *event
){
	g_auto(GStrv) e = event_strv(event);
	const gchar *name = e[0];
	const gchar *value = (e[1] != NULL) ? e[1] : "";

	if (g_strcmp0(name, "terminate") == 0)
		return g_strdup("");
	if ((g_strcmp0(name, "char") == 0 || g_strcmp0(name, "paste") == 0) && self->line->len + strlen(value) <= READ_LINE_MAX)
	{
		g_string_append(self->line, value);
		craft_computer_term_write(self->computer, value);
		return NULL;
	}
	if (g_strcmp0(name, "key") == 0 && g_strcmp0(value, "backspace") == 0 && self->line->len > 0)
	{
		const gchar *end = self->line->str + self->line->len;
		const gchar *prev = g_utf8_find_prev_char(self->line->str, end);
		gint x;
		gint y;

		/* Fix: CWE-476 - no previous character (a line that is not UTF-8) must not be subtracted from */
		g_string_truncate(self->line, (prev != NULL) ? (gsize)(prev - self->line->str) : 0);
		craft_computer_term_get_cursor(self->computer, &x, &y);
		if (x > 1)
		{
			craft_computer_term_set_cursor(self->computer, x - 1, y);
			craft_computer_term_write(self->computer, " ");
			craft_computer_term_set_cursor(self->computer, x - 1, y);
		}
		return NULL;
	}
	if (g_strcmp0(name, "key") == 0 && g_strcmp0(value, "enter") == 0)
	{
		newline(self->computer);
		return g_strdup(self->line->str);
	}
	return NULL;
}

static gboolean
vm_boot(
	CraftComputerVm  *vm,
	CraftComputer    *computer,
	const gchar      *bios,
	GError          **error
){
	CraftComputerVmTallow *self = CRAFT_COMPUTER_VM_TALLOW(vm);
	Frame *f;

	g_return_val_if_fail(self->stack->len == 0, FALSE);
	self->computer = computer;
	f = start_program(self, "bios.tlw", bios, error);
	if (f == NULL)
		return FALSE;
	g_ptr_array_add(self->stack, f);
	return TRUE;
}

/*
 * vm_resume:
 *
 * Hands @event to the top program if it waits for it, then runs the top
 * of the stack until it waits, ends, fails or the budget is used.  A
 * program run by another ends into its caller, which goes on in the same
 * resume.
 */
static CraftComputerVmStatus
vm_resume(
	CraftComputerVm  *vm,
	GVariant         *event,
	guint64           budget,
	gchar           **filter,
	gchar           **message
){
	CraftComputerVmTallow *self = CRAFT_COMPUTER_VM_TALLOW(vm);
	Frame *f = top(self);
	guint64 left = MAX(budget, 1);
	gint64 deadline = g_get_monotonic_time() + RESUME_USEC;

	self->starts = 0;
	if (f == NULL || f->task == NULL)
		return CRAFT_COMPUTER_VM_HALTED;

	/* 1. the event: a pulled event, or a key of the line being read */
	if (event != NULL && f->wait == WAIT_EVENT)
	{
		g_auto(GValue) value = G_VALUE_INIT;

		g_value_init(&value, G_TYPE_STRV);
		g_value_take_boxed(&value, event_strv(event));
		tallow_suet_task_set_resume_value(f->task, &value);
		f->wait = WAIT_NONE;
	}
	else if (event != NULL && f->wait == WAIT_LINE)
	{
		g_autofree gchar *line = feed_line(self, event);
		g_auto(GValue) value = G_VALUE_INIT;

		if (line == NULL)
		{
			if (filter != NULL)
				*filter = NULL;
			return CRAFT_COMPUTER_VM_WAITING;
		}
		g_value_init(&value, G_TYPE_STRING);
		g_value_set_string(&value, line);
		tallow_suet_task_set_resume_value(f->task, &value);
		f->wait = WAIT_NONE;
	}
	else if (f->wait != WAIT_NONE)
	{
		/* nothing it waits for (a RUNNING resume while another waits cannot happen) */
		if (filter != NULL)
			*filter = g_strdup(f->wait == WAIT_EVENT ? f->filter : NULL);
		return CRAFT_COMPUTER_VM_WAITING;
	}

	/* 2. run the top until it waits, ends or the budget is gone */
	for (;;)
	{
		g_autoptr(GError) error = NULL;
		gint64 before;
		TallowSuetTaskStatus st;

		f = top(self);
		if (f == NULL || f->task == NULL)
			return CRAFT_COMPUTER_VM_HALTED;
		before = tallow_suet_task_get_steps(f->task);
		/* a short slice: the wall clock is looked at between slices (see SLICE_STEPS) */
		st = tallow_suet_task_resume(f->task, MIN(left, (guint64)SLICE_STEPS), &error);
		left -= MIN(left, (guint64)MAX(tallow_suet_task_get_steps(f->task) - before, 1));
		if (st == TALLOW_SUET_TASK_STATUS_RUNNING)
		{
			if (left == 0 || g_get_monotonic_time() >= deadline)
				return CRAFT_COMPUTER_VM_RUNNING;
			continue;
		}
		if (st == TALLOW_SUET_TASK_STATUS_YIELDED)
		{
			Frame *t = top(self);

			/* craft.run() pushed a program: it starts in this resume */
			if (t != f)
			{
				if (left == 0 || g_get_monotonic_time() >= deadline)
					return CRAFT_COMPUTER_VM_RUNNING;
				continue;
			}
			if (filter != NULL)
				*filter = g_strdup(f->wait == WAIT_EVENT ? f->filter : NULL);
			return CRAFT_COMPUTER_VM_WAITING;
		}
		/* DONE or FAILED: the BIOS ends the computer, a program returns to its caller */
		if (self->stack->len == 1)
		{
			if (st == TALLOW_SUET_TASK_STATUS_FAILED)
			{
				if (message != NULL)
					*message = g_strdup(error != NULL ? error->message : "the BIOS failed");
				return CRAFT_COMPUTER_VM_FAILED;
			}
			return CRAFT_COMPUTER_VM_HALTED;
		}
		{
			g_auto(GValue) code = G_VALUE_INIT;
			Frame *caller;

			if (st == TALLOW_SUET_TASK_STATUS_FAILED)
			{
				term_print(self->computer, error != NULL ? error->message : "the program failed");
				newline(self->computer);
			}
			g_value_init(&code, G_TYPE_INT64);
			g_value_set_int64(&code, st == TALLOW_SUET_TASK_STATUS_FAILED ? 1 : 0);
			g_ptr_array_remove_index(self->stack, self->stack->len - 1);
			caller = top(self);
			if (caller == NULL || caller->task == NULL)
				return CRAFT_COMPUTER_VM_HALTED;
			tallow_suet_task_set_resume_value(caller->task, &code);
			caller->wait = WAIT_NONE;
			if (left == 0 || g_get_monotonic_time() >= deadline)
				return CRAFT_COMPUTER_VM_RUNNING;
		}
	}
}

static void
craft_computer_vm_tallow_iface_init(
	CraftComputerVmInterface *iface
){
	iface->boot = vm_boot;
	iface->resume = vm_resume;
}

static void
craft_computer_vm_tallow_dispose(
	GObject *object
){
	CraftComputerVmTallow *self = CRAFT_COMPUTER_VM_TALLOW(object);

	/* top first: a program's task before its caller's */
	while (self->stack != NULL && self->stack->len > 0)
		g_ptr_array_remove_index(self->stack, self->stack->len - 1);
	G_OBJECT_CLASS(craft_computer_vm_tallow_parent_class)->dispose(object);
}

static void
craft_computer_vm_tallow_finalize(
	GObject *object
){
	CraftComputerVmTallow *self = CRAFT_COMPUTER_VM_TALLOW(object);

	g_ptr_array_unref(self->stack);
	g_string_free(self->line, TRUE);
	G_OBJECT_CLASS(craft_computer_vm_tallow_parent_class)->finalize(object);
}

static void
craft_computer_vm_tallow_class_init(
	CraftComputerVmTallowClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = craft_computer_vm_tallow_dispose;
	G_OBJECT_CLASS(klass)->finalize = craft_computer_vm_tallow_finalize;
}

static void
craft_computer_vm_tallow_init(
	CraftComputerVmTallow *self
){
	self->stack = g_ptr_array_new_with_free_func(frame_free);
	self->line = g_string_new(NULL);
}

/**
 * craft_computer_vm_tallow_new:
 * @max_memory: bytes a program may use (each program run by another gets
 *   the same allowance)
 *
 * Returns: (transfer full): a tallow runtime, not yet booted
 */
CraftComputerVm *
craft_computer_vm_tallow_new(
	gsize max_memory
){
	CraftComputerVmTallow *self = g_object_new(CRAFT_TYPE_COMPUTER_VM_TALLOW, NULL);

	self->max_memory = max_memory;
	return CRAFT_COMPUTER_VM(self);
}
