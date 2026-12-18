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

#define HOOK_STEP     (1000)
#define MAX_STRING    (1 << 20)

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
	/* growth past the limit fails; Lua raises "not enough memory" */
	if (nsize > osize && self->allocated + (nsize - osize) > self->max_memory)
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
	if (self->used > self->budget)
		luaL_error(L, "too long without yielding");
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
	lua_pop(L, 1);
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
	lua_pushnil(L);
	lua_pushstring(L, message);
	return 2;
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

/* fs */

static int
l_fs_list(
	lua_State *L
){
	const char *path = luaL_checkstring(L, 1);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *real = craft_computer_fs_resolve(host(L), path, FALSE, &error);
	g_autoptr(GDir) dir = NULL;
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	const gchar *name;
	guint i;

	if (real == NULL)
		return fail(L, error->message);
	dir = g_dir_open(real, 0, NULL);
	if (dir == NULL)
		return fail(L, "not a directory");
	while ((name = g_dir_read_name(dir)) != NULL)
		g_ptr_array_add(names, g_strdup(name));
	g_ptr_array_sort_values(names, (GCompareFunc)g_strcmp0);
	/* the root shows rom/ too */
	if (g_strcmp0(path, "") == 0 || g_strcmp0(path, "/") == 0)
		g_ptr_array_add(names, g_strdup("rom"));
	lua_createtable(L, (int)names->len, 0);
	for (i = 0; i < names->len; i++)
	{
		lua_pushstring(L, g_ptr_array_index(names, i));
		lua_rawseti(L, -2, (int)i + 1);
	}
	return 1;
}

static int
l_fs_exists(
	lua_State *L
){
	const char *path = luaL_checkstring(L, 1);
	g_autofree gchar *real = craft_computer_fs_resolve(host(L), path, FALSE, NULL);

	lua_pushboolean(L, real != NULL && g_file_test(real, G_FILE_TEST_EXISTS));
	return 1;
}

static int
l_fs_is_dir(
	lua_State *L
){
	const char *path = luaL_checkstring(L, 1);
	g_autofree gchar *real = craft_computer_fs_resolve(host(L), path, FALSE, NULL);

	lua_pushboolean(L, real != NULL && g_file_test(real, G_FILE_TEST_IS_DIR));
	return 1;
}

static int
l_fs_read(
	lua_State *L
){
	const char *path = luaL_checkstring(L, 1);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *real = craft_computer_fs_resolve(host(L), path, FALSE, &error);
	g_autofree gchar *data = NULL;
	gsize len;

	if (real == NULL)
		return fail(L, error->message);
	if (g_file_test(real, G_FILE_TEST_IS_DIR) || !g_file_get_contents(real, &data, &len, NULL))
		return fail(L, "no such file");
	lua_pushlstring(L, data, len);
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
	CraftComputer *c = host(L);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *real = craft_computer_fs_resolve(c, path, TRUE, &error);
	g_autofree gchar *dir = NULL;
	GStatBuf st;
	gsize old = 0;
	FILE *f;

	if (real == NULL)
		return fail(L, error->message);
	if (g_stat(real, &st) == 0)
	{
		if (S_ISDIR(st.st_mode))
			return fail(L, "is a directory");
		old = (gsize)st.st_size;
	}
	/* the quota: what the file grows by must fit */
	if ((append ? len : (len > old ? len - old : 0)) > craft_computer_fs_free(c))
		return fail(L, "out of space");
	dir = g_path_get_dirname(real);
	if (g_mkdir_with_parents(dir, 0755) != 0)
		return fail(L, "cannot create the directory");
	f = g_fopen(real, append ? "ab" : "wb");
	if (f == NULL)
		return fail(L, "cannot open the file");
	if (len > 0 && fwrite(data, 1, len, f) != len)
	{
		fclose(f);
		return fail(L, "write failed");
	}
	fclose(f);
	lua_pushboolean(L, TRUE);
	return 1;
}

static gboolean
remove_tree(
	const gchar *path,
	guint        depth
){
	if (depth > 32)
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

static int
l_fs_delete(
	lua_State *L
){
	const char *path = luaL_checkstring(L, 1);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *real = craft_computer_fs_resolve(host(L), path, TRUE, &error);
	g_autofree gchar *root = craft_computer_fs_resolve(host(L), "", TRUE, NULL);

	if (real == NULL)
		return fail(L, error->message);
	if (g_strcmp0(real, root) == 0)
		return fail(L, "cannot delete the root");
	if (!g_file_test(real, G_FILE_TEST_EXISTS))
		return fail(L, "no such file");
	lua_pushboolean(L, remove_tree(real, 0));
	return 1;
}

static int
l_fs_make_dir(
	lua_State *L
){
	const char *path = luaL_checkstring(L, 1);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *real = craft_computer_fs_resolve(host(L), path, TRUE, &error);

	if (real == NULL)
		return fail(L, error->message);
	if (craft_computer_fs_free(host(L)) < 512)
		return fail(L, "out of space");
	lua_pushboolean(L, g_mkdir_with_parents(real, 0755) == 0);
	return 1;
}

static int
l_fs_free(
	lua_State *L
){
	lua_pushnumber(L, (lua_Number)craft_computer_fs_free(host(L)));
	return 1;
}

static int
l_fs_is_read_only(
	lua_State *L
){
	const char *path = luaL_checkstring(L, 1);
	g_autofree gchar *real = craft_computer_fs_resolve(host(L), path, TRUE, NULL);

	lua_pushboolean(L, real == NULL);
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

	if (!g_utf8_validate(name, -1, NULL))
		return 0;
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
	guint i;

	lua_createtable(L, (int)names->len, 0);
	for (i = 0; i < names->len; i++)
	{
		lua_pushstring(L, g_ptr_array_index(names, i));
		lua_rawseti(L, -2, (int)i + 1);
	}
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
		push_info(L, e);
		return 1;
	}
	if (g_strcmp0(method, "isEnabled") == 0)
	{
		lua_pushboolean(L, craft_block_entity_get_enabled(e));
		return 1;
	}
	if (g_strcmp0(method, "setEnabled") == 0)
	{
		luaL_checktype(L, 3, LUA_TBOOLEAN);
		craft_block_entity_set_enabled(e, lua_toboolean(L, 3));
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
	return fail(L, "no such method");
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
	add(L, c, "startTimer", l_os_start_timer);
	add(L, c, "queueEvent", l_os_queue_event);
	add(L, c, "shutdown", l_os_shutdown);
	add(L, c, "reboot", l_os_reboot);
	lua_setglobal(L, "os");

	lua_newtable(L);
	add(L, c, "getNames", l_per_names);
	add(L, c, "getType", l_per_type);
	add(L, c, "call", l_per_call);
	lua_setglobal(L, "peripheral");

	lua_newtable(L);
	add(L, c, "open", l_modem_open);
	add(L, c, "close", l_modem_close);
	add(L, c, "isOpen", l_modem_is_open);
	add(L, c, "transmit", l_modem_transmit);
	lua_setglobal(L, "modem");

	lua_newtable(L);
	add(L, c, "request", l_http_request);
	lua_setglobal(L, "http");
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
		const gchar *name;
		GVariantIter iter;
		GVariant *v;

		lua_checkstack(self->co, 40);
		g_variant_get_child(event, 0, "&s", &name);
		lua_pushstring(self->co, name);
		nargs = 1;
		g_variant_iter_init(&iter, args);
		while (nargs < 33 && g_variant_iter_next(&iter, "v", &v))
		{
			if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING))
				lua_pushstring(self->co, g_variant_get_string(v, NULL));
			else if (g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE))
				lua_pushnumber(self->co, g_variant_get_double(v));
			else if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32))
				lua_pushnumber(self->co, g_variant_get_uint32(v));
			else if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32))
				lua_pushnumber(self->co, g_variant_get_int32(v));
			else if (g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN))
				lua_pushboolean(self->co, g_variant_get_boolean(v));
			else if (g_variant_is_of_type(v, G_VARIANT_TYPE_BYTESTRING))
			{
				gsize len;
				gconstpointer bytes = g_variant_get_fixed_array(v, &len, 1);

				lua_pushlstring(self->co, bytes, len);
			}
			else
				lua_pushnil(self->co);
			g_variant_unref(v);
			nargs++;
		}
	}
	self->started = TRUE;
	self->budget = budget;
	self->used = 0;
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
		*message = g_strdup(lua_isstring(self->co, -1) ? lua_tostring(self->co, -1) : "error");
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
