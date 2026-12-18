/* craft-computer-vm-crispy.c - native computers: C compiled by crispy
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Opt-in only (server.computers.crispy_enabled, and for single-player
 * client.computers.crispy_enabled as well).  A native program has the
 * server's full privileges: nothing here is a sandbox.  What this file
 * does guarantee is that the game stays consistent and responsive:
 *
 * - The program runs on a thread of its own (it is native code: it
 *   cannot be paused or counted the way Lua and tallow are).
 * - Every call it makes into the game (craft-native.h) becomes a request
 *   that waits until the computer's region thread, inside resume(), runs
 *   it with the host API and answers.  So the world, the terminal and the
 *   computer are only ever touched by their owning thread, between ticks
 *   of nothing else.
 * - resume() serves requests for a short slice and then returns: WAITING
 *   when the program waits for an event, RUNNING while it computes (it
 *   goes on in its thread; its next request is served next tick).
 * - When the computer stops, the shared state is marked dead: every call
 *   fails and pull_event returns -1, so a well-behaved program returns.
 *   A thread that never calls back is left to run (it cannot be killed);
 *   it no longer reaches the game.
 *
 * Programs are compiled into the cache under a name derived from their
 * source's hash (never the player's file name, which gcc would see on
 * its command line) and loaded with GModule.
 */

#include "craft-server-private.h"

#include <crispy.h>
#include <gmodule.h>
#include <glib/gstdio.h>

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* keep in step with data/computers/crispy/craft-native.h */
#define CRAFT_NATIVE_ABI (1)

#define SLICE_USEC (4 * 1000)   /* how long resume() serves a program per call */

typedef struct CraftNative CraftNative;

struct CraftNative
{
	int    abi;
	void  *ctx;
	void   (*write)            (void *ctx, const char *text);
	void   (*clear)            (void *ctx, int line_only);
	void   (*set_cursor)       (void *ctx, int x, int y);
	void   (*get_cursor)       (void *ctx, int *x, int *y);
	void   (*scroll)           (void *ctx, int lines);
	int    (*pull_event)       (void *ctx, const char *filter, char *name, size_t name_len,
	                            char *args, size_t args_len);
	int    (*queue_event)      (void *ctx, const char *name, const char *arg);
	int    (*read_file)        (void *ctx, const char *path, char **data, size_t *len);
	int    (*write_file)       (void *ctx, const char *path, const char *data, size_t len, int append);
	int    (*list)             (void *ctx, const char *path, char **names);
	int    (*remove)           (void *ctx, const char *path);
	int    (*make_dir)         (void *ctx, const char *path);
	int    (*exists)           (void *ctx, const char *path);
	long   (*free_space)       (void *ctx, const char *path);
	int    (*peripheral_names) (void *ctx, char **names);
	int    (*peripheral_call)  (void *ctx, const char *side, const char *method, const char *args,
	                            char **result);
	unsigned int (*start_timer) (void *ctx, double seconds);
	double (*clock)            (void *ctx);
	unsigned int (*id)         (void *ctx);
	void   (*shutdown)         (void *ctx, int reboot);
	int    (*run)              (void *ctx, const char *path);
	const char *(*last_error)  (void *ctx);
	void   (*release)          (void *memory);
};

typedef int (*NativeMain) (const CraftNative *api);

typedef struct Native Native;

/* a host call: runs on the region thread with the computer at hand */
typedef void (*HostFn) (Native *n, CraftComputer *c, gpointer data);

/*
 * Native:
 *
 * What the program thread and the VM share.  Refcounted: the VM holds
 * one reference, the thread another, so either may go first.  Every
 * field below `lock` is guarded by it.
 */
struct Native
{
	gint           ref;
	GMutex         lock;
	GCond          cond;

	HostFn         req_fn;       /* (nullable) a request waiting for the region thread */
	gpointer       req_data;
	gboolean       answered;
	gboolean       in_flight;    /* a call is between posting its request and returning (one at a time) */
	gboolean       pulling;      /* a thread is inside pull_event (one at a time) */

	gboolean       waiting;      /* the program waits in pull_event */
	gchar         *filter;       /* (nullable) for which event */
	GVariant      *event;        /* (nullable) handed to it by resume() */

	gboolean       finished;     /* craft_native_main returned */
	gint           exit_code;
	gchar         *failure;      /* (nullable) why it could not run */
	gboolean       dead;         /* the computer stopped: calls fail */

	/* set once before the thread starts, read-only afterwards */
	gchar         *bios;
	gchar         *cache_dir;
	gchar         *include_dir;
	CraftNative    api;

	/* the program thread's own */
	gchar          last_error[512];
};

struct _CraftComputerVmCrispy
{
	GObject        parent_instance;

	Native        *native;       /* (owned) one reference */
	CraftComputer *computer;     /* (unowned) it owns us */
	GThread       *thread;       /* (nullable) (owned) */
};

static void craft_computer_vm_crispy_iface_init (CraftComputerVmInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftComputerVmCrispy, craft_computer_vm_crispy, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_COMPUTER_VM, craft_computer_vm_crispy_iface_init))

static Native *
native_ref(
	Native *n
){
	g_atomic_int_inc(&n->ref);
	return n;
}

static void
native_unref(
	Native *n
){
	if (!g_atomic_int_dec_and_test(&n->ref))
		return;
	g_mutex_clear(&n->lock);
	g_cond_clear(&n->cond);
	g_clear_pointer(&n->filter, g_free);
	g_clear_pointer(&n->event, g_variant_unref);
	g_free(n->failure);
	g_free(n->bios);
	g_free(n->cache_dir);
	g_free(n->include_dir);
	g_free(n);
}

/* ── the program thread's side ───────────────────────────────────────── */

static void
set_error(
	Native      *n,
	const gchar *message
){
	g_strlcpy(n->last_error, message != NULL ? message : "failed", sizeof(n->last_error));
}

/*
 * call_host:
 *
 * Hands @fn to the region thread and waits for it to run.  Returns
 * %FALSE (with last_error set) when the computer stopped meanwhile.
 */
static gboolean
call_host(
	Native   *n,
	HostFn    fn,
	gpointer  data
){
	g_mutex_lock(&n->lock);
	/*
	 * Fix: CWE-362 Race Condition - the request slot is one.  A program
	 * with threads of its own (it is native code: it may) that called the
	 * game from two of them at once overwrote the other's request, reset
	 * `answered` under it and had the answer to one wake both: a call
	 * returned having done nothing, with its result unset.  Calls now go
	 * through one at a time.
	 */
	while (n->in_flight && !n->dead)
		g_cond_wait(&n->cond, &n->lock);
	if (n->dead)
	{
		g_mutex_unlock(&n->lock);
		set_error(n, "the computer stopped");
		return FALSE;
	}
	n->in_flight = TRUE;
	n->req_fn = fn;
	n->req_data = data;
	n->answered = FALSE;
	g_cond_broadcast(&n->cond);
	while (!n->answered && !n->dead)
		g_cond_wait(&n->cond, &n->lock);
	n->in_flight = FALSE;
	g_cond_broadcast(&n->cond);
	if (!n->answered)
	{
		/* stopped before it ran: make sure the region thread never will */
		n->req_fn = NULL;
		n->req_data = NULL;
		g_mutex_unlock(&n->lock);
		set_error(n, "the computer stopped");
		return FALSE;
	}
	g_mutex_unlock(&n->lock);
	return TRUE;
}

/* a generic request: arguments in, a result and an error out */
typedef struct
{
	const gchar  *s1;
	const gchar  *s2;
	const gchar  *s3;
	const guint8 *bytes;
	gsize         len;
	gint          i1;
	gint          i2;
	gdouble       d;
	/* results */
	gint          ok;
	gint          r1;
	gint          r2;
	gdouble       rd;
	guint         ru;
	gchar        *text;       /* (nullable) (owned) g_malloc */
	GBytes       *data;       /* (nullable) (owned) */
	gchar        *error;      /* (nullable) (owned) */
} Req;

static void
req_set_error(
	Req    *r,
	GError *error
){
	r->ok = -1;
	g_free(r->error);
	r->error = g_strdup(error != NULL ? error->message : "failed");
}

/* finishes a request on the program thread: copies its error, frees it */
static gint
req_end(
	Native *n,
	Req    *r,
	gboolean called
){
	gint ok = called ? r->ok : -1;

	if (called && r->ok != 0)
		set_error(n, r->error);
	g_free(r->error);
	return ok;
}

/* malloc'd copies for the program (it frees them with release()) */
static char *
to_malloc(
	const void *data,
	gsize       len
){
	char *out = malloc(len + 1);

	if (out == NULL)
		return NULL;
	if (len > 0)
		memcpy(out, data, len);
	out[len] = '\0';
	return out;
}

/* terminal */

static void
h_write(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;

	(void)n;
	craft_computer_term_write(c, r->s1);
}

static void
api_write(
	void       *ctx,
	const char *text
){
	Req r = { 0 };

	r.s1 = text;
	call_host(ctx, h_write, &r);
}

static void
h_clear(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;

	(void)n;
	craft_computer_term_clear(c, r->i1 != 0);
}

static void
api_clear(
	void *ctx,
	int   line_only
){
	Req r = { 0 };

	r.i1 = line_only;
	call_host(ctx, h_clear, &r);
}

static void
h_set_cursor(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;

	(void)n;
	craft_computer_term_set_cursor(c, r->i1, r->i2);
}

static void
api_set_cursor(
	void *ctx,
	int   x,
	int   y
){
	Req r = { 0 };

	r.i1 = x;
	r.i2 = y;
	call_host(ctx, h_set_cursor, &r);
}

static void
h_get_cursor(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;

	(void)n;
	craft_computer_term_get_cursor(c, &r->r1, &r->r2);
}

static void
api_get_cursor(
	void *ctx,
	int  *x,
	int  *y
){
	Req r = { 0 };

	r.r1 = 1;
	r.r2 = 1;
	call_host(ctx, h_get_cursor, &r);
	if (x != NULL)
		*x = r.r1;
	if (y != NULL)
		*y = r.r2;
}

static void
h_scroll(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;

	(void)n;
	craft_computer_term_scroll(c, r->i1);
}

static void
api_scroll(
	void *ctx,
	int   lines
){
	Req r = { 0 };

	r.i1 = lines;
	call_host(ctx, h_scroll, &r);
}

/* events */

/* "a\tb\tc": an event's arguments as text, for C programs */
static gchar *
args_text(
	GVariant *event
){
	g_autoptr(GVariant) args = g_variant_get_child_value(event, 1);
	GString *s = g_string_new(NULL);
	gsize i;

	for (i = 0; i < g_variant_n_children(args); i++)
	{
		g_autoptr(GVariant) boxed = g_variant_get_child_value(args, i);
		g_autoptr(GVariant) v = g_variant_get_variant(boxed);

		if (i > 0)
			g_string_append_c(s, '\t');
		if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING))
			g_string_append(s, g_variant_get_string(v, NULL));
		else if (g_variant_is_of_type(v, G_VARIANT_TYPE_BYTESTRING))
		{
			gsize len;
			const gchar *b = g_variant_get_fixed_array(v, &len, 1);

			g_string_append_len(s, b, (gssize)len);
		}
		else
		{
			g_autofree gchar *t = g_variant_print(v, FALSE);

			g_string_append(s, t);
		}
	}
	return g_string_free(s, FALSE);
}

static int
api_pull_event(
	void       *ctx,
	const char *filter,
	char       *name,
	size_t      name_len,
	char       *args,
	size_t      args_len
){
	Native *n = ctx;
	g_autoptr(GVariant) event = NULL;
	g_autofree gchar *text = NULL;
	const gchar *ename;

	g_mutex_lock(&n->lock);
	/* Fix: CWE-362 - one waiter at a time, like the requests (the filter and the event are single) */
	while (n->pulling && !n->dead)
		g_cond_wait(&n->cond, &n->lock);
	if (n->dead)
	{
		g_mutex_unlock(&n->lock);
		return -1;
	}
	n->pulling = TRUE;
	g_free(n->filter);
	n->filter = g_strdup(filter);
	n->waiting = TRUE;
	g_cond_broadcast(&n->cond);
	while (n->event == NULL && !n->dead)
		g_cond_wait(&n->cond, &n->lock);
	event = g_steal_pointer(&n->event);
	n->waiting = FALSE;
	n->pulling = FALSE;
	g_cond_broadcast(&n->cond);
	g_mutex_unlock(&n->lock);
	if (event == NULL)
		return -1;
	g_variant_get_child(event, 0, "&s", &ename);
	if (name != NULL && name_len > 0)
		g_strlcpy(name, ename, name_len);
	text = args_text(event);
	if (args != NULL && args_len > 0)
		g_strlcpy(args, text, args_len);
	return 0;
}

static void
h_queue_event(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;

	(void)n;
	if (r->s2 != NULL)
		craft_computer_queue_event(c, g_variant_new_parsed("(%s, [<%s>])", r->s1, r->s2));
	else
		craft_computer_queue_event(c, g_variant_new_parsed("(%s, @av [])", r->s1));
}

static int
api_queue_event(
	void       *ctx,
	const char *name,
	const char *arg
){
	Req r = { 0 };

	if (name == NULL || !g_utf8_validate(name, -1, NULL) || (arg != NULL && !g_utf8_validate(arg, -1, NULL)))
	{
		set_error(ctx, "invalid event");
		return -1;
	}
	r.s1 = name;
	r.s2 = arg;
	return call_host(ctx, h_queue_event, &r) ? 0 : -1;
}

/* files */

static void
h_read_file(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;
	g_autoptr(GError) error = NULL;

	(void)n;
	r->data = craft_computer_fs_read(c, r->s1, &error);
	if (r->data == NULL)
		req_set_error(r, error);
}

static int
api_read_file(
	void        *ctx,
	const char  *path,
	char       **data,
	size_t      *len
){
	Req r = { 0 };
	gboolean called;
	gint ok;

	r.s1 = path;
	called = call_host(ctx, h_read_file, &r);
	ok = req_end(ctx, &r, called);
	if (ok == 0 && data != NULL)
	{
		gsize n;
		const void *bytes = g_bytes_get_data(r.data, &n);

		*data = to_malloc(bytes, n);
		if (len != NULL)
			*len = n;
	}
	g_clear_pointer(&r.data, g_bytes_unref);
	return ok;
}

static void
h_write_file(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;
	g_autoptr(GError) error = NULL;

	(void)n;
	if (!craft_computer_fs_write(c, r->s1, r->bytes, r->len, r->i1 != 0, &error))
		req_set_error(r, error);
}

static int
api_write_file(
	void       *ctx,
	const char *path,
	const char *data,
	size_t      len,
	int         append
){
	Req r = { 0 };

	if (data == NULL && len > 0)
	{
		set_error(ctx, "no data");
		return -1;
	}
	r.s1 = path;
	r.bytes = (const guint8 *)data;
	r.len = len;
	r.i1 = append;
	return req_end(ctx, &r, call_host(ctx, h_write_file, &r));
}

static void
h_list(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) names = craft_computer_fs_list(c, r->s1, &error);
	GString *s;
	guint i;

	(void)n;
	if (names == NULL)
	{
		req_set_error(r, error);
		return;
	}
	s = g_string_new(NULL);
	for (i = 0; i < names->len; i++)
	{
		g_string_append(s, g_ptr_array_index(names, i));
		g_string_append_c(s, '\n');
	}
	r->text = g_string_free(s, FALSE);
}

static int
api_list(
	void        *ctx,
	const char  *path,
	char       **names
){
	Req r = { 0 };
	gint ok;

	r.s1 = path;
	ok = req_end(ctx, &r, call_host(ctx, h_list, &r));
	if (ok == 0 && names != NULL)
		*names = to_malloc(r.text, strlen(r.text));
	g_free(r.text);
	return ok;
}

static void
h_remove(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;
	g_autoptr(GError) error = NULL;

	(void)n;
	if (!craft_computer_fs_delete(c, r->s1, &error))
		req_set_error(r, error);
}

static int
api_remove(
	void       *ctx,
	const char *path
){
	Req r = { 0 };

	r.s1 = path;
	return req_end(ctx, &r, call_host(ctx, h_remove, &r));
}

static void
h_make_dir(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;
	g_autoptr(GError) error = NULL;

	(void)n;
	if (!craft_computer_fs_make_dir(c, r->s1, &error))
		req_set_error(r, error);
}

static int
api_make_dir(
	void       *ctx,
	const char *path
){
	Req r = { 0 };

	r.s1 = path;
	return req_end(ctx, &r, call_host(ctx, h_make_dir, &r));
}

static void
h_exists(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;

	(void)n;
	r->r1 = craft_computer_fs_is_dir(c, r->s1) ? 2 : craft_computer_fs_exists(c, r->s1) ? 1 : 0;
}

static int
api_exists(
	void       *ctx,
	const char *path
){
	Req r = { 0 };

	r.s1 = path;
	if (!call_host(ctx, h_exists, &r))
		return 0;
	return r.r1;
}

static void
h_free_space(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;

	(void)n;
	r->rd = (gdouble)craft_computer_fs_free_at(c, r->s1 != NULL ? r->s1 : "");
}

static long
api_free_space(
	void       *ctx,
	const char *path
){
	Req r = { 0 };

	r.s1 = path;
	if (!call_host(ctx, h_free_space, &r))
		return -1;
	return (long)r.rd;
}

/* peripherals */

static void
h_peripheral_names(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;
	g_autoptr(GPtrArray) sides = craft_computer_peripheral_names(c);
	GString *s = g_string_new(NULL);
	guint i;

	(void)n;
	for (i = 0; sides != NULL && i < sides->len; i++)
	{
		const gchar *side = g_ptr_array_index(sides, i);
		CraftBlockEntity *e = craft_computer_peripheral(c, side);

		g_string_append_printf(s, "%s %s\n", side, e != NULL ? craft_block_entity_get_kind(e) : "?");
	}
	r->text = g_string_free(s, FALSE);
}

static int
api_peripheral_names(
	void  *ctx,
	char **names
){
	Req r = { 0 };
	gint ok;

	ok = req_end(ctx, &r, call_host(ctx, h_peripheral_names, &r));
	if (ok == 0 && names != NULL)
		*names = to_malloc(r.text, strlen(r.text));
	g_free(r.text);
	return ok;
}

static void
h_peripheral_call(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) args = NULL;
	g_autoptr(GVariant) result = NULL;

	(void)n;
	if (r->s3 != NULL && *r->s3 != '\0')
	{
		args = g_variant_parse(NULL, r->s3, NULL, NULL, &error);
		if (args == NULL)
		{
			req_set_error(r, error);
			return;
		}
	}
	result = craft_computer_peripheral_call(c, r->s1, r->s2, args, &error);
	if (error != NULL)
	{
		req_set_error(r, error);
		return;
	}
	r->text = (result != NULL) ? g_variant_print(result, FALSE) : g_strdup("");
}

static int
api_peripheral_call(
	void        *ctx,
	const char  *side,
	const char  *method,
	const char  *args,
	char       **result
){
	Req r = { 0 };
	gint ok;

	r.s1 = side;
	r.s2 = method;
	r.s3 = args;
	ok = req_end(ctx, &r, call_host(ctx, h_peripheral_call, &r));
	if (ok == 0 && result != NULL)
		*result = to_malloc(r.text, strlen(r.text));
	g_free(r.text);
	return ok;
}

/* time and power */

static void
h_start_timer(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;

	(void)n;
	r->ru = craft_computer_start_timer(c, r->d);
}

static unsigned int
api_start_timer(
	void   *ctx,
	double  seconds
){
	Req r = { 0 };

	r.d = seconds;
	call_host(ctx, h_start_timer, &r);
	return r.ru;
}

static void
h_clock(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;

	(void)n;
	r->rd = craft_computer_get_clock(c);
	r->ru = craft_computer_get_id(c);
}

static double
api_clock(
	void *ctx
){
	Req r = { 0 };

	call_host(ctx, h_clock, &r);
	return r.rd;
}

static unsigned int
api_id(
	void *ctx
){
	Req r = { 0 };

	call_host(ctx, h_clock, &r);
	return r.ru;
}

static void
h_shutdown(
	Native        *n,
	CraftComputer *c,
	gpointer       data
){
	Req *r = data;

	(void)n;
	craft_computer_shutdown(c, r->i1 != 0);
}

static void
api_shutdown(
	void *ctx,
	int   reboot
){
	Req r = { 0 };

	r.i1 = reboot;
	call_host(ctx, h_shutdown, &r);
}

/* programs */

/*
 * cache_is_private:
 *
 * Whether the compile cache is ours alone.  Programs are loaded from it by
 * a name anyone can compute (the hash of the source), so a cache another
 * user could write to is a place to plant code that loads into the server.
 *
 * Fix: CWE-732 Incorrect Permission Assignment for Critical Resource /
 * CWE-379 Creation of Temporary File in Directory with Insecure Permissions
 * - g_mkdir_with_parents() applies 0700 only to directories it makes; an
 * existing cache directory (made by hand, by an older build, on a shared
 * machine) was trusted with whatever mode and owner it had.
 */
static gboolean
cache_is_private(
	const gchar  *dir,
	GError      **error
){
	GStatBuf st;

	if (g_stat(dir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO,
		            "%s is not a private directory of this user (owned by someone else, or writable by others): "
		            "native programs are not loaded from it", dir);
		return FALSE;
	}
	return TRUE;
}

/*
 * compile_source:
 *
 * The shared object for @source: <cache>/<sha256 prefix>.so, compiled
 * from a copy of the source named after its hash.  The copy keeps the
 * player's file name off gcc's command line.
 */
static gchar *
compile_source(
	Native       *n,
	const gchar  *source,
	gsize         len,
	GError      **error
){
	g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
	g_autofree gchar *hash = NULL;
	g_autofree gchar *c_path = NULL;
	g_autofree gchar *so_path = NULL;
	g_autofree gchar *flags = NULL;
	g_autofree gchar *quoted = NULL;
	g_autoptr(CrispyGccCompiler) gcc = NULL;

	quoted = g_shell_quote(n->include_dir);
	flags = g_strdup_printf("-O1 -fPIC -I%s", quoted);
	g_checksum_update(sum, (const guchar *)source, (gssize)len);
	g_checksum_update(sum, (const guchar *)flags, -1);
	g_checksum_update(sum, (const guchar *)CRAFT_VERSION_STRING, -1);
	hash = g_strndup(g_checksum_get_string(sum), 24);
	c_path = g_strdup_printf("%s/%s.c", n->cache_dir, hash);
	so_path = g_strdup_printf("%s/%s.so", n->cache_dir, hash);
	if (g_mkdir_with_parents(n->cache_dir, 0700) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot create %s", n->cache_dir);
		return NULL;
	}
	if (!cache_is_private(n->cache_dir, error))
		return NULL;
	if (g_file_test(so_path, G_FILE_TEST_EXISTS))
		return g_steal_pointer(&so_path);
	if (!g_file_set_contents(c_path, source, (gssize)len, error))
		return NULL;
	gcc = crispy_gcc_compiler_new(error);
	if (gcc == NULL)
		return NULL;
	if (!crispy_compiler_compile_shared(CRISPY_COMPILER(gcc), c_path, so_path, flags, error))
		return NULL;
	return g_steal_pointer(&so_path);
}

/* compiles @source and runs its craft_native_main on this (the program) thread */
static gint
run_source(
	Native       *n,
	const gchar  *source,
	gsize         len,
	GError      **error
){
	g_autofree gchar *so = compile_source(n, source, len, error);
	GModule *module;
	gpointer sym = NULL;
	gint code;

	if (so == NULL)
		return -1;
	module = g_module_open(so, G_MODULE_BIND_LAZY | G_MODULE_BIND_LOCAL);
	if (module == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "%s", g_module_error());
		return -1;
	}
	if (!g_module_symbol(module, "craft_native_main", &sym) || sym == NULL)
	{
		g_module_close(module);
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "the program has no craft_native_main");
		return -1;
	}
	code = ((NativeMain)sym)(&n->api);
	g_module_close(module);
	return code;
}

static int
api_run(
	void       *ctx,
	const char *path
){
	Native *n = ctx;
	g_autoptr(GError) error = NULL;
	char *source = NULL;
	size_t len = 0;
	gint code;

	if (api_read_file(ctx, path, &source, &len) != 0)
		return -1;
	code = run_source(n, source, len, &error);
	free(source);
	if (error != NULL)
	{
		set_error(n, error->message);
		return -1;
	}
	return code;
}

static const char *
api_last_error(
	void *ctx
){
	return ((Native *)ctx)->last_error;
}

static void
api_release(
	void *memory
){
	free(memory);
}

/* the program thread: compiles the BIOS and runs it */
static gpointer
program_main(
	gpointer data
){
	Native *n = data;
	g_autoptr(GError) error = NULL;
	gint code;

	code = run_source(n, n->bios, strlen(n->bios), &error);
	g_mutex_lock(&n->lock);
	n->finished = TRUE;
	n->exit_code = code;
	if (error != NULL)
		n->failure = g_strdup(error->message);
	g_cond_broadcast(&n->cond);
	g_mutex_unlock(&n->lock);
	native_unref(n);
	return NULL;
}

/* ── the region thread's side ────────────────────────────────────────── */

static gboolean
vm_boot(
	CraftComputerVm  *vm,
	CraftComputer    *computer,
	const gchar      *bios,
	GError          **error
){
	CraftComputerVmCrispy *self = CRAFT_COMPUTER_VM_CRISPY(vm);
	Native *n = self->native;

	g_return_val_if_fail(self->thread == NULL, FALSE);
	if (n->cache_dir == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "no cache directory for native programs");
		return FALSE;
	}
	self->computer = computer;
	n->bios = g_strdup(bios);
	/* the thread compiles the BIOS itself: a compile must not hold up the tick */
	self->thread = g_thread_try_new("craft-native", program_main, native_ref(n), error);
	if (self->thread == NULL)
	{
		native_unref(n);
		return FALSE;
	}
	return TRUE;
}

static CraftComputerVmStatus
vm_resume(
	CraftComputerVm  *vm,
	GVariant         *event,
	guint64           budget,
	gchar           **filter,
	gchar           **message
){
	CraftComputerVmCrispy *self = CRAFT_COMPUTER_VM_CRISPY(vm);
	Native *n = self->native;
	gint64 deadline = g_get_monotonic_time() + SLICE_USEC;
	CraftComputerVmStatus status;

	(void)budget;   /* native code is not counted: the slice is time */
	g_mutex_lock(&n->lock);
	/* 1. the event it waits for */
	if (event != NULL && n->waiting && n->event == NULL)
	{
		n->event = g_variant_ref(event);
		n->waiting = FALSE;
		g_cond_broadcast(&n->cond);
	}

	/* 2. serve its requests until it waits, ends or the slice is over */
	for (;;)
	{
		if (n->req_fn != NULL && !n->answered)
		{
			HostFn fn = n->req_fn;
			gpointer data = n->req_data;

			/* the program thread waits on cond meanwhile: the request stays valid */
			g_mutex_unlock(&n->lock);
			fn(n, self->computer, data);
			g_mutex_lock(&n->lock);
			n->req_fn = NULL;
			n->req_data = NULL;
			n->answered = TRUE;
			g_cond_broadcast(&n->cond);
			/*
			 * Fix: CWE-835 Loop with Unreachable Exit Condition - the slice
			 * was looked at only when the program had no request pending, so
			 * a program that always has one (a tight loop of
			 * api->get_cursor()) was served for ever and resume() never
			 * returned: the region's tick, and with it every player of the
			 * region, hung.  The slice is checked after each request; a
			 * program still going on is RUNNING and its next requests wait
			 * for the next tick.
			 */
			if (g_get_monotonic_time() >= deadline)
			{
				status = CRAFT_COMPUTER_VM_RUNNING;
				break;
			}
			continue;
		}
		if (n->finished)
		{
			status = (n->failure != NULL) ? CRAFT_COMPUTER_VM_FAILED : CRAFT_COMPUTER_VM_HALTED;
			if (message != NULL && n->failure != NULL)
				*message = g_strdup(n->failure);
			break;
		}
		if (n->waiting && n->event == NULL)
		{
			if (filter != NULL)
				*filter = g_strdup(n->filter);
			status = CRAFT_COMPUTER_VM_WAITING;
			break;
		}
		if (!g_cond_wait_until(&n->cond, &n->lock, deadline))
		{
			/* still computing in its thread: go on next tick */
			if (n->req_fn == NULL && !n->finished && !(n->waiting && n->event == NULL))
			{
				status = CRAFT_COMPUTER_VM_RUNNING;
				break;
			}
		}
	}
	g_mutex_unlock(&n->lock);
	return status;
}

static void
craft_computer_vm_crispy_iface_init(
	CraftComputerVmInterface *iface
){
	iface->boot = vm_boot;
	iface->resume = vm_resume;
}

static void
craft_computer_vm_crispy_finalize(
	GObject *object
){
	CraftComputerVmCrispy *self = CRAFT_COMPUTER_VM_CRISPY(object);
	Native *n = self->native;

	/* the computer stopped: wake the program, fail its calls, and let it go */
	g_mutex_lock(&n->lock);
	n->dead = TRUE;
	g_cond_broadcast(&n->cond);
	g_mutex_unlock(&n->lock);
	g_clear_pointer(&self->thread, g_thread_unref);
	native_unref(n);
	G_OBJECT_CLASS(craft_computer_vm_crispy_parent_class)->finalize(object);
}

static void
craft_computer_vm_crispy_class_init(
	CraftComputerVmCrispyClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_computer_vm_crispy_finalize;
}

static void
craft_computer_vm_crispy_init(
	CraftComputerVmCrispy *self
){
	Native *n = g_new0(Native, 1);

	n->ref = 1;
	g_mutex_init(&n->lock);
	g_cond_init(&n->cond);
	n->api.abi = CRAFT_NATIVE_ABI;
	n->api.ctx = n;
	n->api.write = api_write;
	n->api.clear = api_clear;
	n->api.set_cursor = api_set_cursor;
	n->api.get_cursor = api_get_cursor;
	n->api.scroll = api_scroll;
	n->api.pull_event = api_pull_event;
	n->api.queue_event = api_queue_event;
	n->api.read_file = api_read_file;
	n->api.write_file = api_write_file;
	n->api.list = api_list;
	n->api.remove = api_remove;
	n->api.make_dir = api_make_dir;
	n->api.exists = api_exists;
	n->api.free_space = api_free_space;
	n->api.peripheral_names = api_peripheral_names;
	n->api.peripheral_call = api_peripheral_call;
	n->api.start_timer = api_start_timer;
	n->api.clock = api_clock;
	n->api.id = api_id;
	n->api.shutdown = api_shutdown;
	n->api.run = api_run;
	n->api.last_error = api_last_error;
	n->api.release = api_release;
	self->native = n;
}

/**
 * craft_computer_vm_crispy_new:
 * @cache_dir: (type filename): where compiled programs go
 * @include_dir: (type filename): where craft-native.h is
 *
 * A native runtime.  Only for servers that enabled crispy computers:
 * its programs run with the server's full privileges.
 *
 * Returns: (transfer full): the runtime, not yet booted
 */
CraftComputerVm *
craft_computer_vm_crispy_new(
	const gchar *cache_dir,
	const gchar *include_dir
){
	CraftComputerVmCrispy *self = g_object_new(CRAFT_TYPE_COMPUTER_VM_CRISPY, NULL);

	self->native->cache_dir = g_strdup(cache_dir);
	self->native->include_dir = g_strdup(include_dir);
	return CRAFT_COMPUTER_VM(self);
}
