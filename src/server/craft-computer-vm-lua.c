/* craft-computer-vm-lua.c - the sandboxed LuaJIT runtime for computers
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One lua_State per computer, built from nothing rather than trimmed
 * down from everything:
 *
 *   - the JIT is off, so the instruction-count hook always fires;
 *   - only base (with coroutine), string, table, math and bit are opened:
 *     no io, os, package, debug, ffi or jit;
 *   - from base, dofile, loadfile, load, print, collectgarbage, gcinfo
 *     and newproxy are removed, loadstring refuses bytecode (LuaJIT does
 *     not verify it), string.dump is removed and string.rep is capped;
 *   - memory is counted by our allocator and refused past the limit
 *     (where LuaJIT cannot take an allocator, by the hook instead);
 *   - the hook stops a program that runs past its budget without
 *     yielding: "too long without yielding".
 *
 * The BIOS runs as a coroutine; it yields to wait for an event (with a
 * filter) and is resumed with the event's name and arguments.  The host
 * API (term, fs, os, peripheral) is C functions with the computer as an
 * upvalue, calling craft-computer.c; they report problems as nil plus a
 * message rather than raising errors after allocating, since a Lua error
 * jumps over C cleanup.
 */

#include "craft-server-private.h"

#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
#include <luajit.h>

#include <glib/gstdio.h>

/*
 * Fix: CWE-400 Uncontrolled Resource Consumption - the hook used to fire
 * every 1000 VM instructions, and the budget was counted in instructions
 * only.  A C builtin (string.rep, upper, reverse, fs.read, ...) costs far
 * more than one instruction and is invisible to the count, so 100000
 * instructions could mean 30000 megabyte-sized memcpy()s and stall the
 * region's tick for many seconds.  A finer step plus a wall-clock
 * deadline checked in the same hook bounds the real time spent.
 */
#define HOOK_STEP     (100)
#define MAX_STRING    (1 << 20)
#define WALL_USEC     (100 * 1000)         /* real time one resume may take */
#define RESERVE_BYTES (16 * 1024)          /* headroom for host-side error results */
#define MAX_EVENT_BYTES (64 * 1024)        /* payload of one os.queueEvent() */
#define MAX_PATTERN_COST (5e7)             /* steps one pattern call may need */

struct _CraftComputerVmLua
{
	GObject        parent_instance;

	lua_State     *L;
	lua_State     *co;          /* the BIOS coroutine (referenced from L's registry) */
	gboolean       started;
	CraftComputer *computer;    /* (unowned): the computer owns this runtime */
	gsize          max_memory;
	gsize          allocated;
	gboolean       counted;     /* our allocator counts memory */
	guint64        budget;
	guint64        used;
	gint64         deadline;    /* monotonic time the current resume must end by */
	gboolean       killed;      /* the budget ran out in this resume: no error may be caught */
	gboolean       reserve;     /* a host function is pushing a small result: allow headroom */
};

static void craft_computer_vm_lua_iface_init (CraftComputerVmInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftComputerVmLua, craft_computer_vm_lua, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_COMPUTER_VM, craft_computer_vm_lua_iface_init))

static gchar vm_key;    /* registry key: the CraftComputerVmLua */

/* ── memory and the hook ─────────────────────────────────────────────── */

static void *
vm_alloc(
	void   *ud,
	void   *ptr,
	size_t  osize,
	size_t  nsize
){
	CraftComputerVmLua *self = ud;
	void *p;

	if (nsize == 0)
	{
		free(ptr);
		self->allocated -= MIN(self->allocated, osize);
		return NULL;
	}
	/*
	 * growth past the limit fails; Lua raises "not enough memory".
	 * Fix: CWE-401 Memory Leak - a host function that holds C resources
	 * and then pushes an error string would longjmp over its cleanup when
	 * that one allocation failed.  While `reserve` is set (only around
	 * such small pushes) a little headroom is granted so they cannot fail.
	 */
	if (nsize > osize &&
	    self->allocated + (nsize - osize) > self->max_memory + (self->reserve ? RESERVE_BYTES : 0))
		return NULL;
	p = realloc(ptr, nsize);
	if (p != NULL)
		self->allocated = self->allocated - MIN(self->allocated, osize) + nsize;
	return p;
}

static CraftComputerVmLua *
vm_of(
	lua_State *L
){
	CraftComputerVmLua *self;

	lua_pushlightuserdata(L, &vm_key);
	lua_rawget(L, LUA_REGISTRYINDEX);
	self = lua_touserdata(L, -1);
	lua_pop(L, 1);
	return self;
}

static void
hook(
	lua_State *L,
	lua_Debug *ar
){
	CraftComputerVmLua *self = vm_of(L);

	(void)ar;
	self->used += HOOK_STEP;
	if (self->used > self->budget || g_get_monotonic_time() > self->deadline)
	{
		/*
		 * Fix: CWE-400 / CWE-835 - pcall() could swallow this error and
		 * keep looping forever (`while true do pcall(function() while
		 * true do end end) end`), hanging the region thread.  `killed`
		 * lets the pcall/xpcall/coroutine.resume wrappers (guard_source)
		 * rethrow instead of returning false.
		 */
		self->killed = TRUE;
		luaL_error(L, "too long without yielding");
	}
	if (!self->counted && (gsize)lua_gc(L, LUA_GCCOUNT, 0) * 1024u > self->max_memory)
		luaL_error(L, "out of memory");
}

/* ── the sandboxed base ──────────────────────────────────────────────── */

/* loadstring(text [, name]): text only; bytecode would bypass every check */
static int
safe_loadstring(
	lua_State *L
){
	size_t len;
	const char *s = luaL_checklstring(L, 1, &len);
	const char *name = luaL_optstring(L, 2, "=(load)");

	if (len > 0 && s[0] == LUA_SIGNATURE[0])
	{
		lua_pushnil(L);
		lua_pushliteral(L, "binary chunks are not allowed");
		return 2;
	}
	if (luaL_loadbuffer(L, s, len, name) != 0)
	{
		lua_pushnil(L);
		lua_insert(L, -2);
		return 2;
	}
	return 1;
}

/**
 * craft_computer_vm_lua_check:
 * @text: a program
 * @name: what to call it in the message
 *
 * Whether a program would compile, without running any of it.
 *
 * Returns: (transfer full) (nullable): what is wrong, %NULL when nothing is
 */
gchar *
craft_computer_vm_lua_check(
	const gchar *text,
	const gchar *name
){
	g_autofree gchar *chunk = g_strdup_printf("=%.60s", name);
	gchar *wrong = NULL;
	lua_State *L;

	/* bytecode would go past every check a computer makes */
	if (text[0] == LUA_SIGNATURE[0])
		return g_strdup("that is no text");
	L = luaL_newstate();
	if (L == NULL)
		return g_strdup("no memory");
	if (luaL_loadbuffer(L, text, strlen(text), chunk) != 0)
		wrong = g_strdup(lua_tostring(L, -1) != NULL ? lua_tostring(L, -1) : "it does not compile");
	lua_close(L);
	return wrong;
}

/* string.rep, capped so one call cannot allocate past the memory limit */
static int
safe_rep(
	lua_State *L
){
	size_t len;
	const char *s = luaL_checklstring(L, 1, &len);
	lua_Integer n = luaL_checkinteger(L, 2);
	luaL_Buffer b;
	lua_Integer i;

	if (n <= 0 || len == 0)
	{
		lua_pushliteral(L, "");
		return 1;
	}
	if ((gsize)n > MAX_STRING / len)
		return luaL_error(L, "string.rep: result too long");
	luaL_buffinit(L, &b);
	for (i = 0; i < n; i++)
		luaL_addlstring(&b, s, len);
	luaL_pushresult(&b);
	return 1;
}

/*
 * pattern_cost:
 *
 * Estimates the worst-case steps Lua's backtracking matcher needs for a
 * pattern against a subject of @slen bytes: (start positions) x
 * (subject length ^ quantifiers that something follows).  A quantifier
 * that ends the pattern cannot make a later item fail, so it adds no
 * backtracking; %b counts as one.
 */
static gdouble
pattern_cost(
	const gchar *p,
	gsize        plen,
	gsize        slen,
	gboolean     anchor_ok
){
	gboolean anchored = (anchor_ok && plen > 0 && p[0] == '^');
	gsize i = anchored ? 1 : 0;
	gint open = 0;       /* quantified items so far that nothing has followed yet */
	gint settled = 0;    /* quantified items that something followed */
	gdouble n = (gdouble)slen + 1.0;

	while (i < plen)
	{
		gboolean quantified = FALSE;

		if (p[i] == '(' || p[i] == ')')
		{
			i++;
			continue;
		}
		/* one single-character class (or %b, %f) */
		if (p[i] == '%' && i + 1 < plen)
		{
			if (p[i + 1] == 'b')
			{
				i += 4;
				quantified = TRUE;
			}
			else
			{
				i += 2;
			}
		}
		else if (p[i] == '[')
		{
			i++;
			if (i < plen && p[i] == '^')
				i++;
			do
			{
				if (i >= plen)
					break;
				if (p[i++] == '%' && i < plen)
					i++;
			} while (i < plen && p[i] != ']');
			i++;
		}
		else
		{
			i++;
		}
		/* something follows every quantified item seen before this one */
		settled += open;
		open = 0;
		if (i < plen && (p[i] == '*' || p[i] == '+' || p[i] == '-' || p[i] == '?'))
		{
			quantified = TRUE;
			i++;
		}
		if (quantified)
			open = 1;
	}
	return (anchored ? 1.0 : n) * pow(n, (gdouble)settled);
}

/*
 * string.find/match/gmatch/gsub, refused when the pattern could run for
 * ages.  upvalue 1 is the original function; upvalue 2 says whether '^'
 * anchors (not in gmatch).
 *
 * Fix: CWE-1333 Inefficient Regular Expression Complexity (ReDoS) - the
 * count hook only runs between VM instructions, so one call such as
 * ("a"):rep(500000):find(".-.-.-b") ran for hours inside C with nothing
 * able to stop it, hanging the region thread (and, via the global tick,
 * the server).
 */
static int
guarded_pattern(
	lua_State *L
){
	size_t slen;
	size_t plen;
	const char *s = luaL_checklstring(L, 1, &slen);
	const char *p = luaL_checklstring(L, 2, &plen);
	int top = lua_gettop(L);

	(void)s;
	/* string.find(s, p, init, true) is a plain search: linear */
	if (!(lua_toboolean(L, lua_upvalueindex(3)) && top >= 4 && lua_toboolean(L, 4)) &&
	    pattern_cost(p, plen, slen, lua_toboolean(L, lua_upvalueindex(2))) > MAX_PATTERN_COST)
		return luaL_error(L, "pattern too expensive");
	lua_pushvalue(L, lua_upvalueindex(1));
	lua_insert(L, 1);
	lua_call(L, top, LUA_MULTRET);
	return lua_gettop(L);
}

/* killed(): did the budget run out in this resume? (see the hook) */
static int
l_killed(
	lua_State *L
){
	lua_pushboolean(L, vm_of(L)->killed);
	return 1;
}

/*
 * Lua side of the guard: pcall, xpcall and coroutine.resume hand the error
 * back as usual, except after the budget ran out, when they rethrow it so
 * the program cannot loop on catching "too long without yielding".  Done in
 * Lua (not C) so that a program can still yield across them.
 */
static const gchar guard_source[] =
	"local killed, pcall, xpcall, resume, error = ...\n"
	"local function check(ok, ...)\n"
	"  if not ok and killed() then error((...), 0) end\n"
	"  return ok, ...\n"
	"end\n"
	"_G.pcall = function(...) return check(pcall(...)) end\n"
	"_G.xpcall = function(...) return check(xpcall(...)) end\n"
	"coroutine.resume = function(...) return check(resume(...)) end\n";

/* replaces string.<name> by a guarded_pattern closure */
static void
guard_string_function(
	lua_State  *L,
	const char *name,
	gboolean    anchors,
	gboolean    has_plain
){
	lua_getfield(L, -1, name);
	lua_pushboolean(L, anchors);
	lua_pushboolean(L, has_plain);
	lua_pushcclosure(L, guarded_pattern, 3);
	lua_setfield(L, -2, name);
}

static void
open_lib(
	lua_State     *L,
	lua_CFunction  open,
	const char    *name
){
	lua_pushcfunction(L, open);
	lua_pushstring(L, name);
	lua_call(L, 1, 0);
}

static void
remove_global(
	lua_State  *L,
	const char *name
){
	lua_pushnil(L);
	lua_setglobal(L, name);
}

static void
sandbox(
	lua_State *L
){
	open_lib(L, luaopen_base, "");
	open_lib(L, luaopen_table, LUA_TABLIBNAME);
	open_lib(L, luaopen_string, LUA_STRLIBNAME);
	open_lib(L, luaopen_math, LUA_MATHLIBNAME);
	open_lib(L, luaopen_bit, LUA_BITLIBNAME);

	remove_global(L, "dofile");
	remove_global(L, "loadfile");
	remove_global(L, "load");
	remove_global(L, "print");
	remove_global(L, "collectgarbage");
	remove_global(L, "gcinfo");
	remove_global(L, "newproxy");
	remove_global(L, "module");
	remove_global(L, "require");
	lua_pushcfunction(L, safe_loadstring);
	lua_setglobal(L, "loadstring");

	lua_getglobal(L, "string");
	lua_pushnil(L);
	lua_setfield(L, -2, "dump");
	lua_pushcfunction(L, safe_rep);
	lua_setfield(L, -2, "rep");
	guard_string_function(L, "find", TRUE, TRUE);
	guard_string_function(L, "match", TRUE, FALSE);
	guard_string_function(L, "gmatch", FALSE, FALSE);
	guard_string_function(L, "gsub", TRUE, FALSE);
	lua_pop(L, 1);

	/* the error-catching wrappers: the originals become upvalues only */
	if (luaL_loadbuffer(L, guard_source, sizeof(guard_source) - 1, "=guard") != 0)
		lua_error(L);
	lua_pushcfunction(L, l_killed);
	lua_getglobal(L, "pcall");
	lua_getglobal(L, "xpcall");
	lua_getglobal(L, "coroutine");
	lua_getfield(L, -1, "resume");
	lua_remove(L, -2);
	lua_getglobal(L, "error");
	lua_call(L, 5, 0);
}

/* ── the host API ────────────────────────────────────────────────────── */

static CraftComputer *
host(
	lua_State *L
){
	return lua_touserdata(L, lua_upvalueindex(1));
}

static int
fail(
	lua_State   *L,
	const gchar *message
){
	CraftComputerVmLua *vm = vm_of(L);

	/*
	 * Fix: CWE-401 Memory Leak - most callers still own a g_autofree path
	 * or GError here.  With the Lua heap full, creating the message string
	 * raised "not enough memory", a longjmp over those cleanups, and a
	 * program spamming a failing call leaked the host's memory.  The
	 * reserve makes this small push succeed.
	 */
	vm->reserve = TRUE;
	lua_pushnil(L);
	lua_pushstring(L, message);
	vm->reserve = FALSE;
	return 2;
}

/*
 * protected_push:
 *
 * Runs @f(@ud), which pushes one result onto the Lua stack, under
 * lua_pcall: allocating a large result can raise "not enough memory", and
 * a longjmp over the caller's g_autofree/g_autoptr locals would leak them
 * (CWE-401).  On failure nothing is left on the stack.
 *
 * Returns: whether the result was pushed
 */
static gboolean
protected_push(
	lua_State     *L,
	lua_CFunction  f,
	gpointer       ud
){
	lua_pushcfunction(L, f);
	lua_pushlightuserdata(L, ud);
	if (lua_pcall(L, 1, 1, 0) != 0)
	{
		lua_pop(L, 1);
		return FALSE;
	}
	return TRUE;
}

/* ud: a GPtrArray of names, pushed as a Lua array of strings */
static int
push_names_cb(
	lua_State *L
){
	GPtrArray *names = lua_touserdata(L, 1);
	guint i;

	lua_createtable(L, (int)names->len, 0);
	for (i = 0; i < names->len; i++)
	{
		lua_pushstring(L, g_ptr_array_index(names, i));
		lua_rawseti(L, -2, (int)i + 1);
	}
	return 1;
}

typedef struct
{
	const gchar *data;
	gsize        len;
} Blob;

static int
push_blob_cb(
	lua_State *L
){
	const Blob *b = lua_touserdata(L, 1);

	lua_pushlstring(L, b->data, b->len);
	return 1;
}

/* term */

static int
l_term_write(
	lua_State *L
){
	luaL_checkany(L, 1);
	lua_getglobal(L, "tostring");
	lua_pushvalue(L, 1);
	lua_call(L, 1, 1);
	craft_computer_term_write(host(L), lua_tostring(L, -1));
	return 0;
}

static int
l_term_clear(
	lua_State *L
){
	craft_computer_term_clear(host(L), FALSE);
	return 0;
}

static int
l_term_clear_line(
	lua_State *L
){
	craft_computer_term_clear(host(L), TRUE);
	return 0;
}

static int
l_term_set_cursor(
	lua_State *L
){
	craft_computer_term_set_cursor(host(L), (gint)luaL_checkinteger(L, 1), (gint)luaL_checkinteger(L, 2));
	return 0;
}

static int
l_term_get_cursor(
	lua_State *L
){
	gint x;
	gint y;

	craft_computer_term_get_cursor(host(L), &x, &y);
	lua_pushinteger(L, x);
	lua_pushinteger(L, y);
	return 2;
}

static int
l_term_get_size(
	lua_State *L
){
	lua_pushinteger(L, CRAFT_TERM_WIDTH);
	lua_pushinteger(L, CRAFT_TERM_HEIGHT);
	return 2;
}

static int
l_term_scroll(
	lua_State *L
){
	craft_computer_term_scroll(host(L), (gint)luaL_checkinteger(L, 1));
	return 0;
}

static int
l_noop(
	lua_State *L
){
	(void)L;
	return 0;
}

/* fs: the host does the work (craft-computer.c), the same for every runtime */

static int
l_fs_list(
	lua_State *L
){
	const char *path = luaL_checkstring(L, 1);
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) names = craft_computer_fs_list(host(L), path, &error);

	if (names == NULL)
		return fail(L, error->message);
	if (!protected_push(L, push_names_cb, names))
		return fail(L, "out of memory");
	return 1;
}

static int
l_fs_exists(
	lua_State *L
){
	lua_pushboolean(L, craft_computer_fs_exists(host(L), luaL_checkstring(L, 1)));
	return 1;
}

static int
l_fs_is_dir(
	lua_State *L
){
	lua_pushboolean(L, craft_computer_fs_is_dir(host(L), luaL_checkstring(L, 1)));
	return 1;
}

static int
l_fs_read(
	lua_State *L
){
	const char *path = luaL_checkstring(L, 1);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes = craft_computer_fs_read(host(L), path, &error);
	Blob blob;
	gsize len;

	if (bytes == NULL)
		return fail(L, error->message);
	/*
	 * Fix: CWE-401 Memory Leak - a file bigger than the Lua heap made
	 * lua_pushlstring() raise "not enough memory" and longjmp over the
	 * g_autoptr buffer; a loop of pcall(fs.read, big) leaked the host's
	 * memory at the speed of the program.
	 */
	blob.data = (const gchar *)g_bytes_get_data(bytes, &len);
	blob.len = len;
	if (!protected_push(L, push_blob_cb, &blob))
		return fail(L, "file too large for memory");
	return 1;
}

static int
l_fs_write(
	lua_State *L
){
	size_t len;
	const char *path = luaL_checkstring(L, 1);
	const char *data = luaL_checklstring(L, 2, &len);
	gboolean append = lua_toboolean(L, 3);
	g_autoptr(GError) error = NULL;

	if (!craft_computer_fs_write(host(L), path, (const guint8 *)data, len, append, &error))
		return fail(L, error->message);
	lua_pushboolean(L, TRUE);
	return 1;
}

static int
l_fs_delete(
	lua_State *L
){
	g_autoptr(GError) error = NULL;

	if (!craft_computer_fs_delete(host(L), luaL_checkstring(L, 1), &error))
		return fail(L, error->message);
	lua_pushboolean(L, TRUE);
	return 1;
}

static int
l_fs_make_dir(
	lua_State *L
){
	g_autoptr(GError) error = NULL;

	if (!craft_computer_fs_make_dir(host(L), luaL_checkstring(L, 1), &error))
		return fail(L, error->message);
	lua_pushboolean(L, TRUE);
	return 1;
}

static int
l_fs_free(
	lua_State *L
){
	const char *path = luaL_optstring(L, 1, "");

	lua_pushnumber(L, (lua_Number)craft_computer_fs_free_at(host(L), path));
	return 1;
}

static int
l_fs_is_read_only(
	lua_State *L
){
	lua_pushboolean(L, craft_computer_fs_is_read_only(host(L), luaL_checkstring(L, 1)));
	return 1;
}

/* os */

static int
l_os_id(
	lua_State *L
){
	lua_pushnumber(L, (lua_Number)craft_computer_get_id(host(L)));
	return 1;
}

/* os.satellite() (0.44): with a satellite in orbit, where this computer
 * is (x, y, z); else nil */
static int
l_os_satellite(
	lua_State *L
){
	CraftServer *server = craft_server_get_default();
	gint x;
	gint y;
	gint z;

	if (server == NULL || craft_progression_satellites(server) == 0)
	{
		lua_pushnil(L);
		return 1;
	}
	craft_computer_get_position(host(L), &x, &y, &z);
	lua_pushnumber(L, x);
	lua_pushnumber(L, y);
	lua_pushnumber(L, z);
	return 3;
}

static int
l_os_clock(
	lua_State *L
){
	lua_pushnumber(L, craft_computer_get_clock(host(L)));
	return 1;
}

static int
l_os_start_timer(
	lua_State *L
){
	lua_pushinteger(L, (lua_Integer)craft_computer_start_timer(host(L), luaL_checknumber(L, 1)));
	return 1;
}

/* a Lua value as a GVariant event argument (strings, numbers, booleans) */
static GVariant *
to_variant(
	lua_State *L,
	int        i
){
	switch (lua_type(L, i))
	{
	case LUA_TNUMBER: return g_variant_new_double(lua_tonumber(L, i));
	case LUA_TBOOLEAN: return g_variant_new_boolean(lua_toboolean(L, i));
	case LUA_TSTRING: return g_variant_new_string(g_utf8_validate(lua_tostring(L, i), -1, NULL) ? lua_tostring(L, i) : "?");
	default: return g_variant_new_string("");
	}
}

static int
l_os_queue_event(
	lua_State *L
){
	const char *name = luaL_checkstring(L, 1);
	GVariantBuilder args;
	int n = lua_gettop(L);
	int i;
	gsize total;

	if (!g_utf8_validate(name, -1, NULL))
		return 0;
	/*
	 * Fix: CWE-770 Allocation of Resources Without Limits - one string
	 * could be passed as all 32 arguments (and 256 such events queued), so
	 * a 1 MiB Lua heap pinned gigabytes of host memory in GVariants.  The
	 * payload of an event is capped, like a modem message.
	 */
	for (i = 2, total = strlen(name); i <= n && i < 34; i++)
		if (lua_type(L, i) == LUA_TSTRING)
			total += lua_objlen(L, i);
	if (total > MAX_EVENT_BYTES)
		return luaL_error(L, "event too large");
	g_variant_builder_init(&args, G_VARIANT_TYPE("av"));
	for (i = 2; i <= n && i < 34; i++)
		g_variant_builder_add(&args, "v", to_variant(L, i));
	craft_computer_queue_event(host(L), g_variant_new("(sav)", name, &args));
	return 0;
}

static int
l_os_shutdown(
	lua_State *L
){
	craft_computer_shutdown(host(L), FALSE);
	return 0;
}

static int
l_os_reboot(
	lua_State *L
){
	craft_computer_shutdown(host(L), TRUE);
	return 0;
}

/* peripheral */

static int
l_per_names(
	lua_State *L
){
	g_autoptr(GPtrArray) names = craft_computer_peripheral_names(host(L));

	/* Fix: CWE-401 - see protected_push(): `names` must not be leaked by a memory error */
	if (!protected_push(L, push_names_cb, names))
		return fail(L, "out of memory");
	return 1;
}

static int
l_per_type(
	lua_State *L
){
	CraftBlockEntity *e = craft_computer_peripheral(host(L), luaL_checkstring(L, 1));

	if (e == NULL)
		return 0;
	lua_pushstring(L, craft_block_entity_get_kind(e));
	return 1;
}

/* getInfo: kind, enabled, and every bar of its window as label = fraction */
static void
push_info(
	lua_State        *L,
	CraftBlockEntity *e
){
	g_autoptr(GVariant) props = g_variant_ref_sink(craft_block_entity_describe(e));
	GVariantIter iter;
	const gchar *key;
	GVariant *value;

	lua_newtable(L);
	lua_pushstring(L, craft_block_entity_get_kind(e));
	lua_setfield(L, -2, "kind");
	lua_pushboolean(L, craft_block_entity_get_enabled(e));
	lua_setfield(L, -2, "enabled");
	lua_newtable(L);
	g_variant_iter_init(&iter, props);
	while (g_variant_iter_next(&iter, "{&sv}", &key, &value))
	{
		if (g_str_has_prefix(key, "bar:") && g_variant_is_of_type(value, G_VARIANT_TYPE_DOUBLE))
		{
			lua_pushnumber(L, g_variant_get_double(value));
			lua_setfield(L, -2, key + 4);
		}
		g_variant_unref(value);
	}
	lua_setfield(L, -2, "bars");
}

/*
 * push_variant:
 *
 * A peripheral's answer as Lua: booleans, numbers, strings, and
 * dictionaries (a{sv}, a{sd}) as tables, nested to a few levels; anything
 * else is nil.
 */
static void
push_variant(
	lua_State *L,
	GVariant  *v,
	guint      depth
){
	/*
	 * Fix: CWE-674 / CWE-770 - depth is bounded, and so is the Lua stack: a
	 * nested answer needs two slots a level, and lua_checkstack() refuses
	 * (instead of overflowing the C stack of the VM) when there is no room.
	 */
	if (v == NULL || depth > 4 || !lua_checkstack(L, 4))
	{
		lua_pushnil(L);
		return;
	}
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_VARIANT))
	{
		g_autoptr(GVariant) inner = g_variant_get_variant(v);

		push_variant(L, inner, depth + 1);
	}
	else if (g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN))
		lua_pushboolean(L, g_variant_get_boolean(v));
	else if (g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE))
		lua_pushnumber(L, g_variant_get_double(v));
	else if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32))
		lua_pushnumber(L, g_variant_get_uint32(v));
	else if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32))
		lua_pushnumber(L, g_variant_get_int32(v));
	else if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT64))
		lua_pushnumber(L, (lua_Number)g_variant_get_int64(v));
	else if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING))
		lua_pushstring(L, g_variant_get_string(v, NULL));
	else if (g_variant_is_of_type(v, G_VARIANT_TYPE("a{s*}")))
	{
		GVariantIter iter;
		const gchar *key;
		GVariant *value;

		guint n = 0;

		lua_newtable(L);
		g_variant_iter_init(&iter, v);
		/*
		 * Fix: CWE-770 - a table is at most this many entries: the caller's
		 * reserve (RESERVE_BYTES) must cover everything built here, since a
		 * memory error would longjmp over the GVariant held in the loop.
		 */
		while (n++ < 64 && g_variant_iter_next(&iter, "{&s@*}", &key, &value))
		{
			push_variant(L, value, depth + 1);
			lua_setfield(L, -2, key);
			g_variant_unref(value);
		}
	}
	else if (g_variant_is_of_type(v, G_VARIANT_TYPE_ARRAY) || g_variant_is_of_type(v, G_VARIANT_TYPE_TUPLE))
	{
		/* a list (0.35: getPattern's names) as a table from 1, 64 at most */
		gsize n = MIN(g_variant_n_children(v), (gsize)64);
		gsize i;

		lua_newtable(L);
		for (i = 0; i < n; i++)
		{
			g_autoptr(GVariant) child = g_variant_get_child_value(v, i);

			push_variant(L, child, depth + 1);
			lua_rawseti(L, -2, (int)i + 1);
		}
	}
	else
		lua_pushnil(L);
}

/*
 * call_args:
 *
 * The Lua arguments from index @first on as one GVariant: nothing, a
 * string or a number alone, or several (0.35: pushItems("right", "coal",
 * 16)) as an `av` of strings, numbers and booleans (at most six).
 * Returns %FALSE (and a message pushed) for text that is not UTF-8.
 */
static gboolean
call_args(
	lua_State  *L,
	gint        first,
	GVariant  **out
){
	*out = NULL;
	if (lua_gettop(L) > first)
	{
		GVariantBuilder list;
		gint k;
		gint top = MIN(lua_gettop(L), first + 5);

		g_variant_builder_init(&list, G_VARIANT_TYPE("av"));
		for (k = first; k <= top; k++)
		{
			if (lua_type(L, k) == LUA_TSTRING)
			{
				const char *text = lua_tostring(L, k);

				if (!g_utf8_validate(text, -1, NULL))
				{
					g_variant_builder_clear(&list);
					return FALSE;
				}
				g_variant_builder_add(&list, "v", g_variant_new_string(text));
			}
			else if (lua_type(L, k) == LUA_TNUMBER)
				g_variant_builder_add(&list, "v", g_variant_new_double(lua_tonumber(L, k)));
			else if (lua_type(L, k) == LUA_TBOOLEAN)
				g_variant_builder_add(&list, "v", g_variant_new_boolean(lua_toboolean(L, k)));
			else
				g_variant_builder_add(&list, "v", g_variant_new_string(""));
		}
		*out = g_variant_ref_sink(g_variant_builder_end(&list));
	}
	/* a string or number argument alone passes on (setFilter("coal")); a
	 * string that is not UTF-8 is refused before it becomes a GVariant */
	else if (lua_type(L, first) == LUA_TSTRING)
	{
		const char *text = lua_tostring(L, first);

		if (!g_utf8_validate(text, -1, NULL))
			return FALSE;
		*out = g_variant_ref_sink(g_variant_new_string(text));
	}
	else if (lua_type(L, first) == LUA_TNUMBER)
		*out = g_variant_ref_sink(g_variant_new_double(lua_tonumber(L, first)));
	else if (lua_type(L, first) == LUA_TBOOLEAN)
		*out = g_variant_ref_sink(g_variant_new_boolean(lua_toboolean(L, first)));
	return TRUE;
}

/*
 * push_results:
 *
 * An answer as Lua: nothing for none, a tuple as several results (0.39:
 * local w, h = mon.getSize()), anything else as one value.
 */
static int
push_results(
	lua_State *L,
	GVariant  *result
){
	CraftComputerVmLua *vm = vm_of(L);

	if (result == NULL)
		return 0;
	vm->reserve = TRUE;
	if (g_variant_is_of_type(result, G_VARIANT_TYPE_TUPLE) && g_variant_n_children(result) <= 8)
	{
		gsize n = g_variant_n_children(result);
		gsize k;

		for (k = 0; k < n; k++)
		{
			g_autoptr(GVariant) child = g_variant_get_child_value(result, k);

			push_variant(L, child, 0);
		}
		vm->reserve = FALSE;
		return (int)n;
	}
	push_variant(L, result, 0);
	vm->reserve = FALSE;
	return 1;
}

/* a peripheral's method (@side: the peripheral's name) through the shared call */
static int
shared_call(
	lua_State   *L,
	gint         first,
	const gchar *side,
	const gchar *method
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) arg = NULL;
	g_autoptr(GVariant) result = NULL;

	if (!call_args(L, first, &arg))
		return fail(L, "not text");
	result = craft_computer_peripheral_call(host(L), side, method, arg, &error);
	if (error != NULL)
		return fail(L, error->message);
	return push_results(L, result);
}

/* host.kind(): what carries this computer ("robot", "pocket"), or nil (0.40) */
static int
l_host_kind(
	lua_State *L
){
	CraftComputerHost *h = craft_computer_get_host(host(L));
	const gchar *kind = (h != NULL) ? craft_computer_host_kind(h) : NULL;

	if (kind == NULL)
		return 0;
	lua_pushstring(L, kind);
	return 1;
}

/* robots.send(id, code, command, ...): a radio command to a robot (0.40) */
static int
l_robots_send(
	lua_State *L
){
	const char *id = luaL_checkstring(L, 1);
	const char *code = luaL_checkstring(L, 2);
	const char *command = luaL_checkstring(L, 3);
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) arg = NULL;

	if (!call_args(L, 4, &arg))
		return fail(L, "not text");
	if (!craft_computer_robot_send(host(L), id, code, command, arg, &error))
		return fail(L, error->message);
	lua_pushboolean(L, TRUE);
	return 1;
}

/* host.call(method, ...): the host's own API (a robot's moves, 0.40) */
static int
l_host_call(
	lua_State *L
){
	const char *method = luaL_checkstring(L, 1);
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) arg = NULL;
	g_autoptr(GVariant) result = NULL;

	if (!call_args(L, 2, &arg))
		return fail(L, "not text");
	result = craft_computer_host_call(host(L), method, arg, &error);
	if (error != NULL)
		return fail(L, error->message);
	return push_results(L, result);
}

/* net.call(op, ...): the game's own net (0.84); the BIOS makes the net table's functions of it */
static int
l_net_call(
	lua_State *L
){
	const char *op = luaL_checkstring(L, 1);
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) arg = NULL;
	g_autoptr(GVariant) result = NULL;

	if (!call_args(L, 2, &arg))
		return fail(L, "not text");
	result = craft_computer_net_call(host(L), op, arg, &error);
	if (error != NULL)
		return fail(L, error->message);
	return push_results(L, result);
}

static int
l_per_call(
	lua_State *L
){
	CraftComputer *c = host(L);
	const char *side = luaL_checkstring(L, 1);
	const char *method = luaL_checkstring(L, 2);
	CraftBlockEntity *e = craft_computer_peripheral(c, side);

	if (e == NULL)
		return fail(L, "no peripheral there");
	if (g_strcmp0(method, "getInfo") == 0)
	{
		CraftComputerVmLua *vm = vm_of(L);

		/*
		 * Fix: CWE-401 - push_info() holds a GVariant while it builds
		 * tables; the reserve keeps those small allocations from raising
		 * a memory error (and leaking the GVariant) at a full heap.
		 */
		vm->reserve = TRUE;
		push_info(L, e);
		vm->reserve = FALSE;
		return 1;
	}
	if (g_strcmp0(method, "isEnabled") == 0)
	{
		lua_pushboolean(L, craft_block_entity_get_enabled(e));
		return 1;
	}
	if (g_strcmp0(method, "setEnabled") == 0)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(GVariant) none = NULL;
		g_autoptr(GVariant) arg = NULL;

		luaL_checktype(L, 3, LUA_TBOOLEAN);
		arg = g_variant_ref_sink(g_variant_new_boolean(lua_toboolean(L, 3)));
		/* the shared call: it also switches power devices (0.25) */
		none = craft_computer_peripheral_call(c, side, method, arg, &error);
		if (error != NULL)
			return fail(L, error->message);
		return 0;
	}
	if (g_strcmp0(method, "getItems") == 0)
	{
		CraftInventory *inv = craft_block_entity_get_inventory(e);
		guint i;

		lua_newtable(L);
		for (i = 0; inv != NULL && i < craft_inventory_get_size(inv); i++)
		{
			const CraftItemStack *st = craft_inventory_get(inv, i);
			const CraftItemDef *def;

			if (craft_item_stack_is_empty(st))
				continue;
			def = craft_item_registry_get(craft_computer_get_items(c), st->item);
			lua_newtable(L);
			lua_pushstring(L, def != NULL ? def->name : "?");
			lua_setfield(L, -2, "name");
			lua_pushinteger(L, st->count);
			lua_setfield(L, -2, "count");
			lua_rawseti(L, -2, (int)i + 1);
		}
		return 1;
	}
	/* everything else (getPower, setFilter...) through the shared call; its answer as Lua */
	return shared_call(L, 3, side, method);
}

/* modem */

static int
l_modem_open(
	lua_State *L
){
	lua_pushboolean(L, craft_computer_modem_open(host(L), (guint)luaL_checkinteger(L, 1), TRUE));
	return 1;
}

static int
l_modem_close(
	lua_State *L
){
	craft_computer_modem_open(host(L), (guint)luaL_checkinteger(L, 1), FALSE);
	return 0;
}

static int
l_modem_is_open(
	lua_State *L
){
	lua_pushboolean(L, craft_computer_modem_is_open(host(L), (guint)luaL_checkinteger(L, 1)));
	return 1;
}

static int
l_modem_transmit(
	lua_State *L
){
	lua_Integer ch = luaL_checkinteger(L, 1);
	lua_Integer reply = luaL_checkinteger(L, 2);
	const char *msg = luaL_checkstring(L, 3);

	if (ch < 0 || reply < 0)
		return fail(L, "bad channel");
	if (!craft_computer_modem_transmit(host(L), (guint)ch, (guint)reply, msg))
		return fail(L, "cannot send that");
	lua_pushboolean(L, TRUE);
	return 1;
}

/* os.epoch: "ingame" (game seconds x 1000, always) or "utc" (the real_time_clock capability) */
static int
l_os_epoch(
	lua_State *L
){
	const char *kind = luaL_optstring(L, 1, "ingame");
	g_autoptr(GError) error = NULL;
	gint64 ms;

	if (g_strcmp0(kind, "ingame") == 0)
	{
		lua_pushnumber(L, floor(craft_computer_get_clock(host(L)) * 1000.0));
		return 1;
	}
	if (g_strcmp0(kind, "utc") != 0)
		return fail(L, "epoch kind is \"ingame\" or \"utc\"");
	if (!craft_computer_real_time(host(L), &ms, &error))
		return fail(L, error->message);
	lua_pushnumber(L, (lua_Number)ms);
	return 1;
}

/* websocket */

static int
l_ws_connect(
	lua_State *L
){
	g_autoptr(GError) error = NULL;
	guint id = craft_computer_websocket_open(host(L), luaL_checkstring(L, 1), &error);

	if (id == 0)
		return fail(L, error->message);
	lua_pushinteger(L, (lua_Integer)id);
	return 1;
}

static int
l_ws_send(
	lua_State *L
){
	size_t len;
	lua_Integer id = luaL_checkinteger(L, 1);
	const char *data = luaL_checklstring(L, 2, &len);
	g_autoptr(GError) error = NULL;

	if (id <= 0 || id > G_MAXUINT)
		return fail(L, "bad socket");
	if (!craft_computer_websocket_send(host(L), (guint)id, (const guint8 *)data, len, &error))
		return fail(L, error->message);
	lua_pushboolean(L, TRUE);
	return 1;
}

static int
l_ws_close(
	lua_State *L
){
	lua_Integer id = luaL_checkinteger(L, 1);

	if (id > 0 && id <= G_MAXUINT)
		craft_computer_websocket_close(host(L), (guint)id);
	return 0;
}

/* http */

static int
l_http_request(
	lua_State *L
){
	const char *url = luaL_checkstring(L, 1);
	g_autoptr(GError) error = NULL;
	guint id = craft_computer_http_get(host(L), url, &error);

	if (id == 0)
		return fail(L, error->message);
	lua_pushinteger(L, (lua_Integer)id);
	return 1;
}

static void
add(
	lua_State     *L,
	CraftComputer *c,
	const char    *name,
	lua_CFunction  f
){
	lua_pushlightuserdata(L, c);
	lua_pushcclosure(L, f, 1);
	lua_setfield(L, -2, name);
}

static void
bind_host(
	lua_State     *L,
	CraftComputer *c
){
	lua_newtable(L);
	add(L, c, "write", l_term_write);
	add(L, c, "clear", l_term_clear);
	add(L, c, "clearLine", l_term_clear_line);
	add(L, c, "setCursorPos", l_term_set_cursor);
	add(L, c, "getCursorPos", l_term_get_cursor);
	add(L, c, "getSize", l_term_get_size);
	add(L, c, "scroll", l_term_scroll);
	add(L, c, "setCursorBlink", l_noop);
	lua_setglobal(L, "term");

	lua_newtable(L);
	add(L, c, "list", l_fs_list);
	add(L, c, "exists", l_fs_exists);
	add(L, c, "isDir", l_fs_is_dir);
	add(L, c, "read", l_fs_read);
	add(L, c, "write", l_fs_write);
	add(L, c, "delete", l_fs_delete);
	add(L, c, "makeDir", l_fs_make_dir);
	add(L, c, "getFreeSpace", l_fs_free);
	add(L, c, "isReadOnly", l_fs_is_read_only);
	lua_setglobal(L, "fs");

	lua_newtable(L);
	add(L, c, "getComputerID", l_os_id);
	add(L, c, "clock", l_os_clock);
	add(L, c, "satellite", l_os_satellite);
	add(L, c, "startTimer", l_os_start_timer);
	add(L, c, "queueEvent", l_os_queue_event);
	add(L, c, "shutdown", l_os_shutdown);
	add(L, c, "reboot", l_os_reboot);
	add(L, c, "epoch", l_os_epoch);
	lua_setglobal(L, "os");

	lua_newtable(L);
	add(L, c, "getNames", l_per_names);
	add(L, c, "getType", l_per_type);
	add(L, c, "call", l_per_call);
	lua_setglobal(L, "peripheral");

	lua_newtable(L);
	add(L, c, "kind", l_host_kind);
	add(L, c, "call", l_host_call);
	lua_setglobal(L, "host");

	lua_newtable(L);
	add(L, c, "send", l_robots_send);
	lua_setglobal(L, "robots");

	lua_newtable(L);
	add(L, c, "open", l_modem_open);
	add(L, c, "close", l_modem_close);
	add(L, c, "isOpen", l_modem_is_open);
	add(L, c, "transmit", l_modem_transmit);
	lua_setglobal(L, "modem");

	lua_newtable(L);
	add(L, c, "call", l_net_call);
	lua_setglobal(L, "net");

	lua_newtable(L);
	add(L, c, "request", l_http_request);
	lua_setglobal(L, "http");

	lua_newtable(L);
	add(L, c, "connect", l_ws_connect);
	add(L, c, "send", l_ws_send);
	add(L, c, "close", l_ws_close);
	lua_setglobal(L, "websocket");
}

/* ── the runtime ─────────────────────────────────────────────────────── */

static gboolean
vm_boot(
	CraftComputerVm  *vm,
	CraftComputer    *computer,
	const gchar      *bios,
	GError          **error
){
	CraftComputerVmLua *self = CRAFT_COMPUTER_VM_LUA(vm);

	g_return_val_if_fail(self->L == NULL, FALSE);
	self->computer = computer;

	/* our allocator when LuaJIT takes one, the hook's count otherwise */
	self->L = lua_newstate(vm_alloc, self);
	self->counted = (self->L != NULL);
	if (self->L == NULL)
		self->L = luaL_newstate();
	if (self->L == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "cannot create a Lua state");
		return FALSE;
	}
	luaJIT_setmode(self->L, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_OFF);
	lua_pushlightuserdata(self->L, &vm_key);
	lua_pushlightuserdata(self->L, self);
	lua_rawset(self->L, LUA_REGISTRYINDEX);

	sandbox(self->L);
	bind_host(self->L, computer);

	if (luaL_loadbuffer(self->L, bios, strlen(bios), "=bios") != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "BIOS: %s", lua_tostring(self->L, -1));
		return FALSE;
	}
	self->co = lua_newthread(self->L);
	luaL_ref(self->L, LUA_REGISTRYINDEX);          /* keeps the thread */
	lua_xmove(self->L, self->co, 1);               /* the BIOS function onto it */
	lua_sethook(self->co, hook, LUA_MASKCOUNT, HOOK_STEP);
	lua_sethook(self->L, hook, LUA_MASKCOUNT, HOOK_STEP);
	return TRUE;
}

typedef struct
{
	lua_State *co;          /* where the arguments end up */
	const gchar *name;
	GPtrArray *args;        /* (element-type GVariant) unwrapped arguments */
	int        count;       /* values pushed onto @co */
} EventPush;

/*
 * Runs on the main thread under lua_cpcall: the values are built there and
 * moved to the BIOS coroutine.
 *
 * Fix: CWE-248 Uncaught Exception / CWE-400 - the host used to call
 * lua_pushstring() and friends directly on the suspended coroutine.  A
 * program that fills its heap and then yields made the next push raise
 * "not enough memory" outside any protected call, which in LuaJIT calls the
 * panic handler: abort() of the whole server.  Here an allocation failure
 * is a plain error return and only that computer is stopped.
 */
static int
push_event_cb(
	lua_State *L
){
	EventPush *ep = lua_touserdata(L, 1);
	guint i;

	if (!lua_checkstack(L, 40) || !lua_checkstack(ep->co, 40))
		return luaL_error(L, "not enough memory");
	lua_pushstring(L, ep->name);
	ep->count = 1;
	for (i = 0; i < ep->args->len && ep->count < 33; i++)
	{
		GVariant *v = g_ptr_array_index(ep->args, i);

		if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING))
			lua_pushstring(L, g_variant_get_string(v, NULL));
		else if (g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE))
			lua_pushnumber(L, g_variant_get_double(v));
		else if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32))
			lua_pushnumber(L, g_variant_get_uint32(v));
		else if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32))
			lua_pushnumber(L, g_variant_get_int32(v));
		/* (0.124: where a screen was touched came as nothing at all) */
		else if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT64))
			lua_pushnumber(L, (lua_Number)g_variant_get_int64(v));
		else if (g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN))
			lua_pushboolean(L, g_variant_get_boolean(v));
		else if (g_variant_is_of_type(v, G_VARIANT_TYPE_BYTESTRING))
		{
			gsize len;
			gconstpointer bytes = g_variant_get_fixed_array(v, &len, 1);

			lua_pushlstring(L, bytes, len);
		}
		else
			lua_pushnil(L);
		ep->count++;
	}
	lua_xmove(L, ep->co, ep->count);
	return 0;
}

static CraftComputerVmStatus
vm_resume(
	CraftComputerVm  *vm,
	GVariant         *event,
	guint64           budget,
	gchar           **filter,
	gchar           **message
){
	CraftComputerVmLua *self = CRAFT_COMPUTER_VM_LUA(vm);
	int nargs = 0;
	int status;

	if (filter != NULL)
		*filter = NULL;
	if (message != NULL)
		*message = NULL;
	g_return_val_if_fail(self->co != NULL, CRAFT_COMPUTER_VM_FAILED);

	/* the event's name and arguments become the results of the yield */
	if (self->started && event != NULL)
	{
		g_autoptr(GVariant) args = g_variant_get_child_value(event, 1);
		g_autoptr(GPtrArray) unwrapped = g_ptr_array_new_with_free_func((GDestroyNotify)g_variant_unref);
		EventPush ep;
		GVariantIter iter;
		GVariant *v;

		g_variant_iter_init(&iter, args);
		while (unwrapped->len < 32 && g_variant_iter_next(&iter, "v", &v))
			g_ptr_array_add(unwrapped, v);
		ep.co = self->co;
		g_variant_get_child(event, 0, "&s", &ep.name);
		ep.args = unwrapped;
		ep.count = 0;
		if (lua_cpcall(self->L, push_event_cb, &ep) != 0)
		{
			if (message != NULL)
				*message = g_strdup("not enough memory");
			return CRAFT_COMPUTER_VM_FAILED;
		}
		nargs = ep.count;
	}
	self->started = TRUE;
	self->budget = budget;
	self->used = 0;
	self->killed = FALSE;
	self->deadline = g_get_monotonic_time() + WALL_USEC;
	status = lua_resume(self->co, nargs);

	if (status == LUA_YIELD)
	{
		if (filter != NULL && lua_gettop(self->co) >= 1 && lua_type(self->co, 1) == LUA_TSTRING)
			*filter = g_strdup(lua_tostring(self->co, 1));
		lua_settop(self->co, 0);
		return CRAFT_COMPUTER_VM_WAITING;
	}
	if (status == 0)
		return CRAFT_COMPUTER_VM_HALTED;
	if (message != NULL)
	{
		/*
		 * Fix: CWE-248 - lua_tostring() on a number allocates (it converts
		 * in place), and this runs outside any protected call; only strings
		 * are read, numbers are formatted by us.
		 */
		if (lua_type(self->co, -1) == LUA_TSTRING)
			*message = g_strdup(lua_tostring(self->co, -1));
		else if (lua_type(self->co, -1) == LUA_TNUMBER)
			*message = g_strdup_printf("%g", (gdouble)lua_tonumber(self->co, -1));
		else
			*message = g_strdup("error");
	}
	return CRAFT_COMPUTER_VM_FAILED;
}

static void
craft_computer_vm_lua_iface_init(
	CraftComputerVmInterface *iface
){
	iface->boot = vm_boot;
	iface->resume = vm_resume;
}

static void
craft_computer_vm_lua_finalize(
	GObject *object
){
	CraftComputerVmLua *self = CRAFT_COMPUTER_VM_LUA(object);

	if (self->L != NULL)
		lua_close(self->L);
	G_OBJECT_CLASS(craft_computer_vm_lua_parent_class)->finalize(object);
}

static void
craft_computer_vm_lua_class_init(
	CraftComputerVmLuaClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_computer_vm_lua_finalize;
}

static void
craft_computer_vm_lua_init(
	CraftComputerVmLua *self
){
	self->max_memory = 1 << 20;
}

/**
 * craft_computer_vm_lua_new:
 * @max_memory: bytes the program may use
 *
 * Returns: (transfer full): a Lua runtime, not booted
 */
CraftComputerVm *
craft_computer_vm_lua_new(
	gsize max_memory
){
	CraftComputerVmLua *self = g_object_new(CRAFT_TYPE_COMPUTER_VM_LUA, NULL);

	self->max_memory = MAX(max_memory, (gsize)(256 * 1024));
	return CRAFT_COMPUTER_VM(self);
}
