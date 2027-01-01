/* test-computer.c - the computer sandbox and its host API
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>

#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

typedef struct
{
	LrgVoxelBlockRegistry *blocks;
	CraftItemRegistry     *items;
	gchar                 *world;
	CraftComputer         *computer;
} Fixture;

static void
setup(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *rom = g_build_filename(craft_get_data_dir(), "computers", "rom", NULL);
	CraftComputerLimits limits;

	(void)data;
	memset(&limits, 0, sizeof(limits));
	limits.instructions = 100000;
	limits.memory = 1 << 20;
	limits.disk = 16384;
	limits.runtimes = CRAFT_COMPUTER_RUNTIME_LUA;
	limits.default_runtime = CRAFT_COMPUTER_RUNTIME_LUA;
	f->blocks = craft_blocks_load(NULL, NULL);
	f->items = craft_item_registry_load(f->blocks, NULL, NULL);
	f->world = g_dir_make_tmp("craft-computer-XXXXXX", NULL);
	f->computer = CRAFT_COMPUTER(craft_computer_new(f->items));
	craft_computer_configure(f->computer, f->world, rom, &limits);
}

static gboolean
rm_rf(
	const gchar *path
){
	if (g_file_test(path, G_FILE_TEST_IS_DIR) && !g_file_test(path, G_FILE_TEST_IS_SYMLINK))
	{
		g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
		const gchar *name;

		while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
		{
			g_autofree gchar *child = g_build_filename(path, name, NULL);

			rm_rf(child);
		}
		return g_rmdir(path) == 0;
	}
	return g_unlink(path) == 0;
}

static void
teardown(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	g_object_unref(f->computer);
	g_object_unref(f->items);
	g_object_unref(f->blocks);
	rm_rf(f->world);
	g_free(f->world);
}

static void base_limits (CraftComputerLimits *l);

/* boots @source as the BIOS and runs it to its first stop */
static CraftComputerVmStatus
run_bios(
	Fixture      *f,
	const gchar  *source,
	guint64       budget,
	gsize         memory,
	gchar       **message
){
	g_autoptr(CraftComputerVm) vm = craft_computer_vm_lua_new(memory);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *filter = NULL;

	g_assert_true(craft_computer_vm_boot(vm, f->computer, source, &error));
	g_assert_no_error(error);
	return craft_computer_vm_resume(vm, NULL, budget, &filter, message);
}

/* nothing that reaches outside the sandbox exists */
static void
test_sandbox_globals(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *message = NULL;
	const gchar *src =
		"local bad = {}\n"
		"local function no(name, v) if v ~= nil then bad[#bad + 1] = name end end\n"
		"no('io', io) no('debug', debug) no('ffi', ffi) no('jit', jit) no('package', package)\n"
		"no('require', require) no('dofile', dofile) no('loadfile', loadfile) no('load', load)\n"
		"no('collectgarbage', collectgarbage) no('newproxy', newproxy) no('print', print)\n"
		"no('os.execute', os.execute) no('os.exit', os.exit) no('os.getenv', os.getenv) no('os.remove', os.remove)\n"
		"no('string.dump', string.dump)\n"
		"local f, err = loadstring(string.char(27) .. 'LJ\\2')\n"
		"if f ~= nil or not tostring(err):find('binary') then bad[#bad + 1] = 'bytecode' end\n"
		"if not pcall(string.rep, 'x', 10000000) == false then bad[#bad + 1] = 'rep' end\n"
		"if #bad > 0 then error(table.concat(bad, ','), 0) end\n";

	(void)data;
	g_assert_cmpint(run_bios(f, src, 1000000, 1 << 20, &message), ==, CRAFT_COMPUTER_VM_HALTED);
	g_assert_null(message);
}

/* a loop that never yields is stopped; so is one that eats memory */
static void
test_sandbox_limits(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *m1 = NULL;
	g_autofree gchar *m2 = NULL;

	(void)data;
	g_assert_cmpint(run_bios(f, "while true do end", 100000, 1 << 20, &m1), ==, CRAFT_COMPUTER_VM_FAILED);
	g_assert_nonnull(strstr(m1, "too long without yielding"));
	g_assert_cmpint(run_bios(f, "local t = {} for i = 1, 1e7 do t[i] = ('x'):rep(100) .. i end", G_MAXUINT64, 1 << 20, &m2),
	                ==, CRAFT_COMPUTER_VM_FAILED);
	g_assert_true(strstr(m2, "memory") != NULL);
}

/* yielding waits for an event; the event comes back as the results */
static void
test_events(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftComputerVm) vm = craft_computer_vm_lua_new(1 << 20);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *filter = NULL;
	g_autofree gchar *message = NULL;
	const gchar *src = "local e, a, b, c = coroutine.yield('ping')\n"
	                   "if e ~= 'ping' or a ~= 42 or b ~= 'x' or c ~= 7 then error('got ' .. tostring(e) .. tostring(a), 0) end\n";

	(void)data;
	g_assert_true(craft_computer_vm_boot(vm, f->computer, src, &error));
	g_assert_cmpint(craft_computer_vm_resume(vm, NULL, 100000, &filter, NULL), ==, CRAFT_COMPUTER_VM_WAITING);
	g_assert_cmpstr(filter, ==, "ping");
	g_assert_cmpint(craft_computer_vm_resume(vm, g_variant_new_parsed("('ping', [<42.0>, <'x'>, <int64 7>])"), 100000, NULL, &message),
	                ==, CRAFT_COMPUTER_VM_HALTED);
	g_assert_null(message);
}

/* paths stay inside the computer; rom is read only; the quota holds */
static void
test_files(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *inside = craft_computer_fs_resolve(f->computer, "a/b/../c.txt", TRUE, &error);
	g_autofree gchar *rom = NULL;
	g_autofree gchar *msg = NULL;
	g_autofree gchar *expect_root = g_strdup_printf("%08x", craft_computer_get_id(f->computer));
	gchar *escape;

	(void)data;
	g_assert_no_error(error);
	g_assert_nonnull(strstr(inside, expect_root));
	g_assert_true(g_str_has_suffix(inside, "/a/c.txt"));
	escape = craft_computer_fs_resolve(f->computer, "../../etc/passwd", FALSE, &error);
	g_assert_null(escape);
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	g_assert_null(craft_computer_fs_resolve(f->computer, "rom/shell.lua", TRUE, &error));
	g_clear_error(&error);
	rom = craft_computer_fs_resolve(f->computer, "rom/shell.lua", FALSE, &error);
	g_assert_true(g_file_test(rom, G_FILE_TEST_EXISTS));

	/* 16 KiB of disk: a 10 KiB file fits, a second does not */
	g_assert_cmpint(run_bios(f, "assert(fs.write('one', ('x'):rep(10000)))\n"
	                            "local ok, err = fs.write('two', ('y'):rep(10000))\n"
	                            "if ok or err ~= 'out of space' then error('quota: ' .. tostring(err), 0) end\n"
	                            "assert(fs.read('one') == ('x'):rep(10000))\n"
	                            "assert(fs.read('../x') == nil)\n",
	                         1000000, 1 << 20, &msg),
	                ==, CRAFT_COMPUTER_VM_HALTED);
	g_assert_null(msg);
}

/* the real BIOS boots the shell, which answers typed commands */
static void
test_shell(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *screen = NULL;
	const gchar *typed = "=1+41";
	const gchar *p;
	guint i;

	(void)data;
	craft_computer_turn_on(f->computer);
	for (i = 0; i < 5; i++)
		craft_block_entity_tick(CRAFT_BLOCK_ENTITY(f->computer), NULL);
	screen = craft_computer_get_screen(f->computer);
	g_assert_nonnull(strstr(screen, "librecraft BIOS"));
	g_assert_nonnull(strstr(screen, "Type 'help'"));
	g_clear_pointer(&screen, g_free);

	for (p = typed; *p != '\0'; p++)
	{
		gchar one[2] = { *p, '\0' };

		craft_computer_input(f->computer, "char", one);
	}
	craft_computer_input(f->computer, "key", "enter");
	for (i = 0; i < 5; i++)
		craft_block_entity_tick(CRAFT_BLOCK_ENTITY(f->computer), NULL);
	screen = craft_computer_get_screen(f->computer);
	g_assert_nonnull(strstr(screen, "> =1+41"));
	g_assert_nonnull(strstr(screen, "\n42 "));

	/* what the guide has everyone type first (0.97): two, and nothing after it;
	 * and out of the prompt by either way of writing it */
	{
		static const gchar *const lines[] = { "lua", "print(1 + 1)", "exit()", "nosuch", NULL };
		const gchar *at;
		guint k;

		for (k = 0; lines[k] != NULL; k++)
		{
			craft_computer_input(f->computer, "paste", lines[k]);
			craft_computer_input(f->computer, "key", "enter");
			for (i = 0; i < 5; i++)
				craft_block_entity_tick(CRAFT_BLOCK_ENTITY(f->computer), NULL);
		}
		g_clear_pointer(&screen, g_free);
		screen = craft_computer_get_screen(f->computer);
		at = strstr(screen, "lua> print(1 + 1)");
		g_assert_nonnull(at);
		at = strchr(at, '\n');
		g_assert_nonnull(at);
		g_assert_true(g_str_has_prefix(at, "\n2 "));
		at = strchr(at + 1, '\n');
		g_assert_nonnull(at);
		g_assert_true(g_str_has_prefix(at, "\nlua> exit()"));
		g_assert_nonnull(strstr(at, "No such program: nosuch"));
	}

	/* state survives save and load: id and power */
	{
		g_autoptr(GVariant) saved = g_variant_ref_sink(craft_block_entity_save(CRAFT_BLOCK_ENTITY(f->computer)));
		g_autoptr(CraftBlockEntity) copy = craft_computer_new(f->items);

		craft_block_entity_load(copy, saved);
		g_assert_cmpuint(craft_computer_get_id(CRAFT_COMPUTER(copy)), ==, craft_computer_get_id(f->computer));
		g_assert_true(craft_computer_is_on(CRAFT_COMPUTER(copy)));
	}
}

/*
 * the region budget: once the deadline a region set has passed, a
 * computer's program waits (its events stay queued, the wait is counted)
 * and runs them on the next tick with time to spare
 */
static void
test_region_budget(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	g_autofree gchar *ran = NULL;
	const gchar *typed = "=6*7";
	const gchar *p;
	guint i;

	(void)data;
	craft_computer_turn_on(f->computer);
	for (i = 0; i < 5; i++)
		craft_block_entity_tick(CRAFT_BLOCK_ENTITY(f->computer), NULL);
	for (p = typed; *p != '\0'; p++)
	{
		gchar one[2] = { *p, '\0' };

		craft_computer_input(f->computer, "char", one);
	}
	craft_computer_input(f->computer, "key", "enter");
	before = craft_computer_get_screen(f->computer);

	/* a deadline already past: nothing runs, the wait is counted */
	craft_computer_set_deadline(1);
	for (i = 0; i < 3; i++)
		craft_block_entity_tick(CRAFT_BLOCK_ENTITY(f->computer), NULL);
	after = craft_computer_get_screen(f->computer);
	g_assert_cmpstr(after, ==, before);
	g_assert_cmpuint(craft_computer_get_deferred_ticks(f->computer), ==, 3);

	/* no deadline (or time left): the queued input runs */
	craft_computer_set_deadline(0);
	for (i = 0; i < 5; i++)
		craft_block_entity_tick(CRAFT_BLOCK_ENTITY(f->computer), NULL);
	ran = craft_computer_get_screen(f->computer);
	g_assert_nonnull(strstr(ran, "\n42 "));
	g_assert_cmpuint(craft_computer_get_deferred_ticks(f->computer), ==, 3);

	/* a computer with nothing to run is not counted as waiting */
	craft_computer_set_deadline(1);
	for (i = 0; i < 3; i++)
		craft_block_entity_tick(CRAFT_BLOCK_ENTITY(f->computer), NULL);
	craft_computer_set_deadline(0);
	g_assert_cmpuint(craft_computer_get_deferred_ticks(f->computer), ==, 3);

	/*
	 * Fix: CWE-400 - a computer that is on but not booted yet (or whose
	 * program ended and boots again) waits for the next tick too: booting
	 * runs the program, which went around the budget
	 */
	{
		g_autoptr(CraftComputer) other = CRAFT_COMPUTER(craft_computer_new(f->items));
		g_autofree gchar *rom = g_build_filename(craft_get_data_dir(), "computers", "rom", NULL);
		CraftComputerLimits limits;

		memset(&limits, 0, sizeof(limits));
		limits.instructions = 100000;
		limits.memory = 1 << 20;
		limits.disk = 16384;
		limits.runtimes = CRAFT_COMPUTER_RUNTIME_LUA;
		limits.default_runtime = CRAFT_COMPUTER_RUNTIME_LUA;
		craft_computer_configure(other, f->world, rom, &limits);
		craft_computer_turn_on(other);
		craft_computer_set_deadline(1);
		for (i = 0; i < 3; i++)
			craft_block_entity_tick(CRAFT_BLOCK_ENTITY(other), NULL);
		craft_computer_set_deadline(0);
		g_assert_cmpuint(craft_computer_get_deferred_ticks(other), ==, 3);
	}

	/* a new id (the server's fix for a copied computer) is kept and saved */
	craft_computer_set_id(f->computer, 0x1234abcd);
	g_assert_cmpuint(craft_computer_get_id(f->computer), ==, 0x1234abcd);
}

/*
 * power (0.25): a computer that needs it waits without it (no boot, no
 * program), boots once powered, and its program waits again when the
 * power goes, saying so on its screen
 */
static void
test_needs_power(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *rom = g_build_filename(craft_get_data_dir(), "computers", "rom", NULL);
	g_autofree gchar *dark = NULL;
	g_autofree gchar *lit = NULL;
	g_autofree gchar *lost = NULL;
	CraftComputerLimits limits;
	CraftPowerFlow flow;
	CraftPowerPort ports[2];
	guint i;

	(void)data;
	memset(&limits, 0, sizeof(limits));
	limits.instructions = 100000;
	limits.memory = 1 << 20;
	limits.disk = 16384;
	limits.runtimes = CRAFT_COMPUTER_RUNTIME_LUA;
	limits.default_runtime = CRAFT_COMPUTER_RUNTIME_LUA;
	limits.needs_power = TRUE;
	craft_computer_configure(f->computer, f->world, rom, &limits);

	/* a 100-250 V AC load of 120 W, wanting nothing while off */
	g_assert_cmpuint(craft_power_device_get_ports(CRAFT_POWER_DEVICE(f->computer), ports), ==, 1);
	g_assert_cmpint(ports[0].current, ==, CRAFT_POWER_AC);
	g_assert_cmpfloat(ports[0].min_voltage, ==, 100.0);
	g_assert_cmpfloat(craft_power_device_want(CRAFT_POWER_DEVICE(f->computer), 0, 0.05), ==, 0.0);
	craft_computer_turn_on(f->computer);
	g_assert_cmpfloat(craft_power_device_want(CRAFT_POWER_DEVICE(f->computer), 0, 0.05), ==, 120.0);

	for (i = 0; i < 5; i++)
		craft_block_entity_tick(CRAFT_BLOCK_ENTITY(f->computer), NULL);
	dark = craft_computer_get_screen(f->computer);
	g_assert_null(strstr(dark, "librecraft BIOS"));

	memset(&flow, 0, sizeof(flow));
	flow.given = 120.0;
	flow.voltage = 240.0;
	craft_power_device_settle(CRAFT_POWER_DEVICE(f->computer), 0, &flow, 0.05);
	for (i = 0; i < 5; i++)
		craft_block_entity_tick(CRAFT_BLOCK_ENTITY(f->computer), NULL);
	lit = craft_computer_get_screen(f->computer);
	g_assert_nonnull(strstr(lit, "librecraft BIOS"));

	/* a brownout to half its watts is not enough */
	flow.given = 60.0;
	craft_power_device_settle(CRAFT_POWER_DEVICE(f->computer), 0, &flow, 0.05);
	craft_block_entity_tick(CRAFT_BLOCK_ENTITY(f->computer), NULL);
	lost = craft_computer_get_screen(f->computer);
	g_assert_nonnull(strstr(lost, "power lost"));
}

/* the hook's error cannot be caught: pcall/coroutine.resume rethrow it once the budget is gone */
static void
test_uncatchable_budget(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *m1 = NULL;
	g_autofree gchar *m2 = NULL;
	g_autofree gchar *m3 = NULL;

	(void)data;
	/* without the guard each of these loops forever, the hook's error caught every time */
	g_assert_cmpint(run_bios(f, "while true do pcall(function() while true do end end) end", 100000, 1 << 20, &m1),
	                ==, CRAFT_COMPUTER_VM_FAILED);
	g_assert_nonnull(strstr(m1, "too long without yielding"));
	g_assert_cmpint(run_bios(f, "while true do xpcall(function() while true do end end, function(e) return e end) end",
	                         100000, 1 << 20, &m2),
	                ==, CRAFT_COMPUTER_VM_FAILED);
	g_assert_cmpint(run_bios(f, "local co = coroutine.create(function() while true do end end)\n"
	                            "while true do coroutine.resume(co); co = coroutine.create(function() while true do end end) end",
	                         100000, 1 << 20, &m3),
	                ==, CRAFT_COMPUTER_VM_FAILED);
	/* ordinary errors are still caught, and a yield still crosses pcall */
	g_assert_cmpint(run_bios(f, "local ok, e = pcall(error, 'x', 0) assert(not ok and e == 'x')\n"
	                            "assert(select(2, pcall(function() return coroutine.yield('w') end)) == nil or true)\n",
	                         100000, 1 << 20, NULL),
	                ==, CRAFT_COMPUTER_VM_WAITING);
}

/* work done inside C builtins is bounded by wall-clock time, not only instructions */
static void
test_wall_clock(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *message = NULL;
	gint64 start = g_get_monotonic_time();

	(void)data;
	g_assert_cmpint(run_bios(f, "local s = ('x'):rep(300000)\nwhile true do s:upper() end", G_MAXUINT64, 4 << 20, &message),
	                ==, CRAFT_COMPUTER_VM_FAILED);
	g_assert_nonnull(strstr(message, "too long without yielding"));
	g_assert_cmpint(g_get_monotonic_time() - start, <, 3 * G_USEC_PER_SEC);
}

/* a pattern that would backtrack for hours is refused; ordinary ones work */
static void
test_pattern_cost(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *message = NULL;
	gint64 start = g_get_monotonic_time();

	(void)data;
	g_assert_cmpint(run_bios(f,
	                         "local s = ('a'):rep(200000)\n"
	                         "assert(not pcall(string.find, s, '.-.-.-b'))\n"
	                         "assert(not pcall(string.match, s, '^(.-)%s*$'))\n"
	                         "assert(not pcall(string.gsub, s, 'a-b', ''))\n"
	                         "assert(not pcall(string.gmatch, s, '.-.-b'))\n"
	                         "assert(not pcall(s.find, s, '.-.-.-b'))\n"
	                         "assert(s:find('aaa', 1, true) == 1)\n"
	                         "assert(('hello world'):find('wor') == 7)\n"
	                         "assert(('  trim me  '):match('^%s*(.-)%s*$') == 'trim me')\n"
	                         "assert(('a,b,c'):gsub(',', ';') == 'a;b;c')\n"
	                         "local n = 0 for w in ('one two three'):gmatch('%a+') do n = n + 1 end assert(n == 3)\n",
	                         G_MAXUINT64, 1 << 20, &message),
	                ==, CRAFT_COMPUTER_VM_HALTED);
	g_assert_null(message);
	g_assert_cmpint(g_get_monotonic_time() - start, <, 3 * G_USEC_PER_SEC);
}

/* an event cannot carry more than the cap, however it is spread over arguments */
static void
test_event_size(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *message = NULL;

	(void)data;
	g_assert_cmpint(run_bios(f,
	                         "local big = ('x'):rep(30000)\n"
	                         "assert(not pcall(os.queueEvent, 'x', big, big, big))\n"
	                         "assert(pcall(os.queueEvent, 'x', big))\n",
	                         1000000, 4 << 20, &message),
	                ==, CRAFT_COMPUTER_VM_HALTED);
	g_assert_null(message);
}

/* a full Lua heap must fail the computer, not abort the server, when an event arrives */
static void
test_event_at_full_heap(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftComputerVm) vm = craft_computer_vm_lua_new(256 * 1024);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *message = NULL;
	g_autofree gchar *big = g_strnfill(60000, 'y');
	g_autoptr(GVariantBuilder) args = g_variant_builder_new(G_VARIANT_TYPE("av"));
	const gchar *src =
		"local keep = {}\n"
		"while pcall(function() keep[#keep + 1] = ('x'):rep(2000) .. #keep end) do end\n"
		"coroutine.yield('ping')\n";

	(void)data;
	g_assert_true(craft_computer_vm_boot(vm, f->computer, src, &error));
	g_assert_cmpint(craft_computer_vm_resume(vm, NULL, G_MAXUINT64, NULL, NULL), ==, CRAFT_COMPUTER_VM_WAITING);
	g_variant_builder_add(args, "v", g_variant_new_string(big));
	g_assert_cmpint(craft_computer_vm_resume(vm, g_variant_new("(sav)", "ping", args), 100000, NULL, &message),
	                ==, CRAFT_COMPUTER_VM_FAILED);
	g_assert_nonnull(strstr(message, "memory"));
}

/* reading a file bigger than the heap reports an error (and frees the buffer) */
static void
test_read_bigger_than_heap(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *rom = g_build_filename(craft_get_data_dir(), "computers", "rom", NULL);
	CraftComputerLimits limits;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *real = NULL;
	g_autofree gchar *blob = g_strnfill(700000, 'z');
	g_autofree gchar *message = NULL;

	(void)data;
	base_limits(&limits);
	limits.memory = 1 << 20;
	limits.disk = 4 << 20;
	craft_computer_configure(f->computer, f->world, rom, &limits);
	real = craft_computer_fs_resolve(f->computer, "big", TRUE, &error);
	g_assert_no_error(error);
	g_assert_true(g_file_set_contents(real, blob, 700000, NULL));
	g_assert_cmpint(run_bios(f,
	                         "local n = 0\n"
	                         "for i = 1, 20 do\n"
	                         "  local d, err = fs.read('big')\n"
	                         "  if d == nil and err == 'file too large for memory' then n = n + 1 end\n"
	                         "end\n"
	                         "assert(n == 20, n)\n",
	                         G_MAXUINT64, 256 * 1024, &message),
	                ==, CRAFT_COMPUTER_VM_HALTED);
	g_assert_null(message);
}

/* files nested deeper than the old depth cap still count against the quota */
static void
test_quota_deep_directories(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *rom = g_build_filename(craft_get_data_dir(), "computers", "rom", NULL);
	CraftComputerLimits limits;
	g_autofree gchar *message = NULL;

	(void)data;
	base_limits(&limits);
	limits.memory = 4 << 20;
	limits.disk = 1 << 20;
	craft_computer_configure(f->computer, f->world, rom, &limits);
	g_assert_cmpint(run_bios(f,
	                         "local dir = ('d/'):rep(40)\n"
	                         "assert(fs.makeDir(dir))\n"
	                         "assert(fs.write(dir .. 'one', ('x'):rep(600000)))\n"
	                         "local ok, err = fs.write(dir .. 'two', ('y'):rep(600000))\n"
	                         "if ok or err ~= 'out of space' then error('deep files are not counted: ' .. tostring(err), 0) end\n",
	                         G_MAXUINT64, 4 << 20, &message),
	                ==, CRAFT_COMPUTER_VM_HALTED);
	g_assert_null(message);
	g_assert_cmpuint(craft_computer_fs_free(f->computer), <, 1u << 20);
}

/* a symlink in the computer's folder is never followed */
static void
test_symlink_refused(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *root = craft_computer_fs_resolve(f->computer, "", FALSE, &error);
	g_autofree gchar *link = NULL;
	g_autofree gchar *outside = g_dir_make_tmp("craft-outside-XXXXXX", NULL);
	g_autofree gchar *path = NULL;

	(void)data;
	g_assert_no_error(error);
	link = g_build_filename(root, "link", NULL);
	g_assert_cmpint(symlink(outside, link), ==, 0);
	path = craft_computer_fs_resolve(f->computer, "link/secret", TRUE, &error);
	g_assert_null(path);
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	g_assert_null(craft_computer_fs_resolve(f->computer, "link", FALSE, &error));
	g_clear_error(&error);
	g_assert_nonnull((path = craft_computer_fs_resolve(f->computer, "plain/file", TRUE, &error)));
	g_rmdir(outside);
}

/* extreme numbers from a program cannot overflow the terminal's arithmetic */
static void
test_terminal_extremes(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *message = NULL;

	(void)data;
	craft_computer_term_set_cursor(f->computer, G_MININT, G_MAXINT);
	craft_computer_term_scroll(f->computer, G_MININT);
	craft_computer_term_scroll(f->computer, G_MAXINT);
	g_assert_cmpint(run_bios(f,
	                         "term.setCursorPos(-2147483648, 2147483647) term.scroll(2147483647)\n"
	                         "term.setCursorPos(1, 1) term.write(('x'):rep(1000000))\n"
	                         "assert(os.startTimer(0/0) > 0)\n",
	                         1000000, 4 << 20, &message),
	                ==, CRAFT_COMPUTER_VM_HALTED);
	g_assert_null(message);
}

/* a second computer in the same world, with @limits */
static CraftComputer *
another(
	Fixture                   *f,
	const CraftComputerLimits *limits
){
	g_autofree gchar *rom = g_build_filename(craft_get_data_dir(), "computers", "rom", NULL);
	CraftComputer *c = CRAFT_COMPUTER(craft_computer_new(f->items));

	craft_computer_configure(c, f->world, rom, limits);
	return c;
}

static void
base_limits(
	CraftComputerLimits *l
){
	memset(l, 0, sizeof(*l));
	l->instructions = 100000;
	l->memory = 1 << 20;
	l->disk = 16384;
	l->runtimes = CRAFT_COMPUTER_RUNTIME_LUA;
	l->default_runtime = CRAFT_COMPUTER_RUNTIME_LUA;
}

/* /shared: one folder every computer sees, under its own quota; absent unless granted */
static void
test_shared_folder(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *shared = g_build_filename(f->world, "computers-shared", NULL);
	g_autoptr(CraftComputer) a = NULL;
	g_autoptr(CraftComputer) b = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) got = NULL;
	g_autoptr(GPtrArray) root = NULL;
	g_autofree guint8 *big = g_malloc0(8192);
	CraftComputerLimits l;

	(void)data;
	/* not granted: "shared" is just a name in the computer's own folder */
	root = craft_computer_fs_list(f->computer, "", &error);
	g_assert_no_error(error);
	g_assert_false(g_ptr_array_find_with_equal_func(root, "shared", g_str_equal, NULL));
	g_assert_true(craft_computer_fs_write(f->computer, "shared/x", (const guint8 *)"own", 3, FALSE, &error));
	g_assert_false(g_file_test(shared, G_FILE_TEST_EXISTS));
	g_clear_pointer(&root, g_ptr_array_unref);

	/* granted: two computers share it */
	base_limits(&l);
	l.shared_dir = shared;
	l.shared_max = 4096;
	a = another(f, &l);
	b = another(f, &l);
	g_assert_true(craft_computer_fs_write(a, "shared/prices.txt", (const guint8 *)"oil 7", 5, FALSE, &error));
	g_assert_no_error(error);
	got = craft_computer_fs_read(b, "/shared/prices.txt", &error);
	g_assert_no_error(error);
	g_assert_cmpmem(g_bytes_get_data(got, NULL), g_bytes_get_size(got), "oil 7", 5);
	root = craft_computer_fs_list(b, "/", &error);
	g_assert_true(g_ptr_array_find_with_equal_func(root, "shared", g_str_equal, NULL));
	/* the shared quota is the shared folder's, not the computer's */
	g_assert_false(craft_computer_fs_write(a, "shared/big", big, 8192, FALSE, &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_IO);
	g_clear_error(&error);
	/* the root itself cannot be deleted, and ".." does not climb out of it */
	g_assert_false(craft_computer_fs_delete(a, "shared", &error));
	g_clear_error(&error);
	g_assert_null(craft_computer_fs_read(a, "shared/../../level.yaml", &error));
	g_clear_error(&error);
}

/* the real time only with the capability; game time always */
static void
test_real_time_clock(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftComputer) c = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *message = NULL;
	CraftComputerLimits l;
	gint64 ms = 0;

	(void)data;
	g_assert_false(craft_computer_real_time(f->computer, &ms, &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_cmpint(run_bios(f, "local t, err = os.epoch('utc') assert(t == nil and err:find('not enabled'))\n"
	                            "assert(os.epoch('ingame') == 0)", 100000, 1 << 20, &message),
	                ==, CRAFT_COMPUTER_VM_HALTED);
	g_assert_null(message);

	base_limits(&l);
	l.real_time_clock = TRUE;
	c = another(f, &l);
	g_assert_true(craft_computer_real_time(c, &ms, &error));
	g_assert_no_error(error);
	g_assert_cmpint(llabs(ms - g_get_real_time() / 1000), <, 5000);
}

/* a computer runs only what the server allows; the choice is saved */
static void
test_runtime_choice(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftComputer) c = NULL;
	g_autoptr(CraftComputer) back = NULL;
	g_autoptr(GVariant) state = NULL;
	CraftComputerLimits l;

	(void)data;
	g_assert_cmpint(craft_computer_get_runtime(f->computer), ==, CRAFT_COMPUTER_RUNTIME_LUA);
	g_assert_false(craft_computer_set_runtime(f->computer, CRAFT_COMPUTER_RUNTIME_CRISPY, &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_false(craft_computer_set_runtime(f->computer, (CraftComputerRuntime)0, &error));
	g_clear_error(&error);

	/* a server with a different default: new computers get it, loaded ones keep theirs */
	base_limits(&l);
	l.runtimes = CRAFT_COMPUTER_RUNTIME_LUA | CRAFT_COMPUTER_RUNTIME_TALLOW;
	l.default_runtime = CRAFT_COMPUTER_RUNTIME_TALLOW;
	c = another(f, &l);
	g_assert_cmpint(craft_computer_get_runtime(c), ==, CRAFT_COMPUTER_RUNTIME_TALLOW);
	g_assert_true(craft_computer_set_runtime(c, CRAFT_COMPUTER_RUNTIME_LUA, &error));
	g_assert_no_error(error);
	state = g_variant_ref_sink(craft_block_entity_save(CRAFT_BLOCK_ENTITY(c)));
	back = CRAFT_COMPUTER(craft_computer_new(f->items));
	craft_block_entity_load(CRAFT_BLOCK_ENTITY(back), state);
	craft_computer_configure(back, f->world, NULL, &l);
	g_assert_cmpint(craft_computer_get_runtime(back), ==, CRAFT_COMPUTER_RUNTIME_LUA);
	g_assert_cmpstr(craft_computer_runtime_to_string(CRAFT_COMPUTER_RUNTIME_CRISPY), ==, "crispy");
	g_assert_cmpint(craft_computer_runtime_from_string("tallow"), ==, CRAFT_COMPUTER_RUNTIME_TALLOW);
}

/* resumes @vm (with @event first) until it stops being RUNNING, for at most @seconds */
static CraftComputerVmStatus
resume_until_settled(
	CraftComputerVm  *vm,
	GVariant         *event,
	gdouble           seconds,
	gchar           **filter,
	gchar           **message
){
	gint64 end = g_get_monotonic_time() + (gint64)(seconds * G_USEC_PER_SEC);
	CraftComputerVmStatus st;

	st = craft_computer_vm_resume(vm, event, 100000, filter, message);
	while (st == CRAFT_COMPUTER_VM_RUNNING && g_get_monotonic_time() < end)
		st = craft_computer_vm_resume(vm, NULL, 100000, filter, message);
	return st;
}

static const gchar native_program[] =
	"#include <craft-native.h>\n"
	"int craft_native_main(const CraftNative *api) {\n"
	"  char name[32]; char args[64]; char *list = 0;\n"
	"  api->write(api->ctx, \"native hello\");\n"
	"  if (api->write_file(api->ctx, \"made-by-c.txt\", \"ok\", 2, 0) != 0) return 3;\n"
	"  if (api->list(api->ctx, \"\", &list) != 0) return 4;\n"
	"  api->release(list);\n"
	"  if (api->pull_event(api->ctx, \"go\", name, sizeof name, args, sizeof args) != 0) return 2;\n"
	"  api->set_cursor(api->ctx, 1, 2);\n"
	"  api->write(api->ctx, args);\n"
	"  return 0;\n"
	"}\n";

/* a native program: compiled by crispy, served through the host, waits for events */
static void
test_native(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *cache = g_build_filename(f->world, "native-cache", NULL);
	g_autofree gchar *include = g_build_filename(craft_get_data_dir(), "computers", "crispy", NULL);
	g_autoptr(CraftComputerVm) vm = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *filter = NULL;
	g_autofree gchar *message = NULL;
	g_autofree gchar *screen = NULL;
	g_autofree gchar *made = NULL;
	g_autoptr(GVariant) go = g_variant_ref_sink(g_variant_new_parsed("('go', [<'from the host'>])"));

	(void)data;
	if (g_find_program_in_path("gcc") == NULL)
	{
		g_test_skip("no gcc");
		return;
	}
	vm = craft_computer_vm_crispy_new(cache, include);
	g_assert_true(craft_computer_vm_boot(vm, f->computer, native_program, &error));
	g_assert_no_error(error);
	/* compiling runs on the program's thread: resume reports RUNNING meanwhile */
	g_assert_cmpint(resume_until_settled(vm, NULL, 60.0, &filter, &message), ==, CRAFT_COMPUTER_VM_WAITING);
	g_assert_null(message);
	g_assert_cmpstr(filter, ==, "go");
	screen = craft_computer_get_screen(f->computer);
	g_assert_nonnull(strstr(screen, "native hello"));
	made = g_build_filename(f->world, "computers", NULL);
	g_assert_true(craft_computer_fs_exists(f->computer, "made-by-c.txt"));

	g_clear_pointer(&filter, g_free);
	g_assert_cmpint(resume_until_settled(vm, go, 10.0, &filter, &message), ==, CRAFT_COMPUTER_VM_HALTED);
	g_clear_pointer(&screen, g_free);
	screen = craft_computer_get_screen(f->computer);
	g_assert_nonnull(strstr(screen, "from the host"));
}

/* a native program that fails to compile fails the computer, with gcc's message */
static void
test_native_compile_error(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *cache = g_build_filename(f->world, "native-cache", NULL);
	g_autofree gchar *include = g_build_filename(craft_get_data_dir(), "computers", "crispy", NULL);
	g_autoptr(CraftComputerVm) vm = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *message = NULL;

	(void)data;
	if (g_find_program_in_path("gcc") == NULL)
	{
		g_test_skip("no gcc");
		return;
	}
	vm = craft_computer_vm_crispy_new(cache, include);
	g_assert_true(craft_computer_vm_boot(vm, f->computer, "this is not C;", &error));
	g_assert_cmpint(resume_until_settled(vm, NULL, 60.0, NULL, &message), ==, CRAFT_COMPUTER_VM_FAILED);
	g_assert_nonnull(strstr(message, "Compilation failed"));
}

/* stopping a waiting native computer wakes the program, which returns */
static void
test_native_stop(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *cache = g_build_filename(f->world, "native-cache", NULL);
	g_autofree gchar *include = g_build_filename(craft_get_data_dir(), "computers", "crispy", NULL);
	g_autofree gchar *flag = g_build_filename(f->world, "stopped", NULL);
	g_autofree gchar *source = NULL;
	CraftComputerVm *vm;
	g_autoptr(GError) error = NULL;
	gint i;

	(void)data;
	if (g_find_program_in_path("gcc") == NULL)
	{
		g_test_skip("no gcc");
		return;
	}
	/* the program leaves a mark on the real disk when pull_event says the computer stopped */
	source = g_strdup_printf("#include <craft-native.h>\n#include <stdio.h>\n"
	                         "int craft_native_main(const CraftNative *api) {\n"
	                         "  char n[16]; char a[16]; FILE *f;\n"
	                         "  while (api->pull_event(api->ctx, \"never\", n, sizeof n, a, sizeof a) == 0) {}\n"
	                         "  f = fopen(\"%s\", \"w\"); if (f) fclose(f);\n"
	                         "  return 0;\n"
	                         "}\n", flag);
	vm = craft_computer_vm_crispy_new(cache, include);
	g_assert_true(craft_computer_vm_boot(vm, f->computer, source, &error));
	g_assert_cmpint(resume_until_settled(vm, NULL, 60.0, NULL, NULL), ==, CRAFT_COMPUTER_VM_WAITING);
	g_object_unref(vm);
	for (i = 0; i < 200 && !g_file_test(flag, G_FILE_TEST_EXISTS); i++)
		g_usleep(10 * 1000);
	g_assert_true(g_file_test(flag, G_FILE_TEST_EXISTS));
}

/* a native program that calls the game without pause is served for a slice, not for ever */
static void
test_native_busy_program(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *cache = g_build_filename(f->world, "native-cache", NULL);
	g_autofree gchar *include = g_build_filename(craft_get_data_dir(), "computers", "crispy", NULL);
	g_autoptr(CraftComputerVm) vm = NULL;
	g_autoptr(GError) error = NULL;
	CraftComputerVmStatus st;
	gint64 start;
	gint64 took;
	const gchar *source =
		"#include <craft-native.h>\n"
		"int craft_native_main(const CraftNative *api) {\n"
		"  int i; int x; int y;\n"
		"  for (i = 0; i < 3000000; i++) api->get_cursor(api->ctx, &x, &y);\n"
		"  return 0;\n"
		"}\n";

	(void)data;
	if (g_find_program_in_path("gcc") == NULL)
	{
		g_test_skip("no gcc");
		return;
	}
	vm = craft_computer_vm_crispy_new(cache, include);
	g_assert_true(craft_computer_vm_boot(vm, f->computer, source, &error));
	/* every resume (the compile runs on the program's thread first) returns within its slice */
	{
		gint64 end = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
		gint64 longest = 0;

		do
		{
			start = g_get_monotonic_time();
			st = craft_computer_vm_resume(vm, NULL, 100000, NULL, NULL);
			took = g_get_monotonic_time() - start;
			longest = MAX(longest, took);
		} while (st == CRAFT_COMPUTER_VM_RUNNING && g_get_monotonic_time() < end);
		g_assert_cmpint(longest, <, G_USEC_PER_SEC / 2);
	}
	/* stopping it fails its calls at once: the loop ends */
}

/* a native program's own threads may all call the game: each call is answered, none is lost */
static void
test_native_threads(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *cache = g_build_filename(f->world, "native-cache", NULL);
	g_autofree gchar *include = g_build_filename(craft_get_data_dir(), "computers", "crispy", NULL);
	g_autoptr(CraftComputerVm) vm = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *screen = NULL;
	g_autofree gchar *message = NULL;
	CraftComputerVmStatus st;
	const gchar *source =
		"#include <craft-native.h>\n"
		"#include <pthread.h>\n"
		"#include <stdio.h>\n"
		"static const CraftNative *g_api;\n"
		"static int zeros[4];\n"
		"static void *worker(void *arg) {\n"
		"  int me = (int)(long)arg; int i;\n"
		"  for (i = 0; i < 1500; i++) if (g_api->start_timer(g_api->ctx, 1.0) == 0) zeros[me]++;\n"
		"  return 0;\n"
		"}\n"
		"int craft_native_main(const CraftNative *api) {\n"
		"  pthread_t t[4]; int i; char buf[64];\n"
		"  g_api = api;\n"
		"  for (i = 0; i < 4; i++) pthread_create(&t[i], 0, worker, (void *)(long)i);\n"
		"  for (i = 0; i < 4; i++) pthread_join(t[i], 0);\n"
		"  snprintf(buf, sizeof buf, \"zeros=%d\", zeros[0] + zeros[1] + zeros[2] + zeros[3]);\n"
		"  api->write(api->ctx, buf);\n"
		"  return 0;\n"
		"}\n";
	gint64 end = g_get_monotonic_time() + 120 * G_USEC_PER_SEC;

	(void)data;
	if (g_find_program_in_path("gcc") == NULL)
	{
		g_test_skip("no gcc");
		return;
	}
	vm = craft_computer_vm_crispy_new(cache, include);
	g_assert_true(craft_computer_vm_boot(vm, f->computer, source, &error));
	st = craft_computer_vm_resume(vm, NULL, 100000, NULL, &message);
	while (st == CRAFT_COMPUTER_VM_RUNNING && g_get_monotonic_time() < end)
		st = craft_computer_vm_resume(vm, NULL, 100000, NULL, &message);
	g_assert_null(message);
	g_assert_cmpint(st, ==, CRAFT_COMPUTER_VM_HALTED);
	screen = craft_computer_get_screen(f->computer);
	g_assert_nonnull(strstr(screen, "zeros=0"));
}

/* programs are not loaded from a compile cache that other users may write to */
static void
test_native_cache_private(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *cache = g_build_filename(f->world, "native-cache", NULL);
	g_autofree gchar *include = g_build_filename(craft_get_data_dir(), "computers", "crispy", NULL);
	g_autoptr(CraftComputerVm) vm = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *message = NULL;

	(void)data;
	if (g_find_program_in_path("gcc") == NULL)
	{
		g_test_skip("no gcc");
		return;
	}
	g_assert_cmpint(g_mkdir_with_parents(cache, 0700), ==, 0);
	g_assert_cmpint(g_chmod(cache, 0777), ==, 0);
	vm = craft_computer_vm_crispy_new(cache, include);
	g_assert_true(craft_computer_vm_boot(vm, f->computer, "int craft_native_main(const void *a) { return 0; }\n", &error));
	g_assert_cmpint(resume_until_settled(vm, NULL, 60.0, NULL, &message), ==, CRAFT_COMPUTER_VM_FAILED);
	g_assert_nonnull(strstr(message, "not a private directory"));
}

/* the shared quota applies however the path to the shared folder is spelled */
static void
test_shared_quota_paths(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *shared = g_build_filename(f->world, "computers-shared", NULL);
	g_autofree gchar *real = NULL;
	g_autoptr(CraftComputer) a = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree guint8 *big = g_malloc0(8192);
	CraftComputerLimits l;

	(void)data;
	base_limits(&l);
	l.disk = 1 << 20;
	l.shared_dir = shared;
	l.shared_max = 4096;
	a = another(f, &l);
	/* through a detour: the computer's own quota has room, the shared one has not */
	g_assert_false(craft_computer_fs_write(a, "detour/../shared/big", big, 8192, FALSE, &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_IO);
	g_clear_error(&error);
	g_assert_false(craft_computer_fs_write(a, "rom/../shared/big", big, 8192, FALSE, &error));
	g_clear_error(&error);
	g_assert_false(craft_computer_fs_write(a, "./shared//big", big, 8192, FALSE, &error));
	g_clear_error(&error);
	real = g_build_filename(shared, "big", NULL);
	g_assert_false(g_file_test(real, G_FILE_TEST_EXISTS));
	g_assert_cmpuint(craft_computer_fs_free_at(a, "x/../shared/y"), ==, craft_computer_fs_free_at(a, "shared/y"));
	g_assert_cmpuint(craft_computer_fs_free_at(a, "shared/../y"), ==, craft_computer_fs_free(a));
}

/* a full quota refuses new (empty) files and directories too */
static void
test_quota_entries(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autofree guint8 *fill = g_malloc0(16384 - 512);

	(void)data;
	/* limits.disk is 16384: this file takes all of it (its bytes and its 512) */
	g_assert_true(craft_computer_fs_write(f->computer, "full", fill, 16384 - 512, FALSE, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(craft_computer_fs_free(f->computer), ==, 0);
	g_assert_false(craft_computer_fs_write(f->computer, "empty-1", (const guint8 *)"", 0, FALSE, &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_IO);
	g_clear_error(&error);
	g_assert_false(craft_computer_fs_write(f->computer, "d1/d2/d3/empty", (const guint8 *)"", 0, FALSE, &error));
	g_clear_error(&error);
	g_assert_false(craft_computer_fs_make_dir(f->computer, "d1/d2/d3", &error));
	g_clear_error(&error);
	g_assert_false(craft_computer_fs_exists(f->computer, "empty-1"));
	g_assert_false(craft_computer_fs_exists(f->computer, "d1"));
	/* an existing file may still be rewritten in place */
	g_assert_true(craft_computer_fs_write(f->computer, "full", fill, 100, FALSE, &error));
	g_assert_no_error(error);
}

/* a file bigger than the computer's memory is not read into the server */
static void
test_read_size_cap(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *rom = g_build_filename(craft_get_data_dir(), "computers", "rom", NULL);
	g_autofree gchar *blob = g_strnfill(100000, 'z');
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes = NULL;
	CraftComputerLimits limits;

	(void)data;
	base_limits(&limits);
	limits.memory = 65536;
	limits.disk = 4 << 20;
	craft_computer_configure(f->computer, f->world, rom, &limits);
	g_assert_true(craft_computer_fs_write(f->computer, "big", (const guint8 *)blob, 100000, FALSE, &error));
	bytes = craft_computer_fs_read(f->computer, "big", &error);
	g_assert_null(bytes);
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_IO);
	g_assert_nonnull(strstr(error->message, "too large"));
	g_clear_error(&error);
	g_assert_true(craft_computer_fs_write(f->computer, "small", (const guint8 *)blob, 60000, FALSE, &error));
	bytes = craft_computer_fs_read(f->computer, "small", &error);
	g_assert_nonnull(bytes);
}

static const gchar tallow_program[] =
	"import craft;\n"
	"\n"
	"fn main() {\n"
	"\tcraft.write(\"tallow hi\");\n"
	"\tlet e = craft.pull_event(\"go\");\n"
	"\tcraft.set_cursor(1, 2);\n"
	"\tcraft.write(e[1]);\n"
	"\tvar i = 0;\n"
	"\tvar acc = 0;\n"
	"\twhile i < 200000 {\n"
	"\t\tacc = (acc + i) % 1000;\n"
	"\t\ti += 1;\n"
	"\t}\n"
	"\tcraft.set_cursor(1, 3);\n"
	"\tprint(\"done ${acc}\");\n"
	"}\n";

/* a tallow program: waits for an event, then computes across many slices */
static void
test_tallow(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftComputerVm) vm = craft_computer_vm_tallow_new(1 << 22);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *filter = NULL;
	g_autofree gchar *message = NULL;
	g_autofree gchar *screen = NULL;
	g_autoptr(GVariant) go = g_variant_ref_sink(g_variant_new_parsed("('go', [<'from the host'>])"));
	CraftComputerVmStatus st;
	guint slices = 0;

	(void)data;
	g_assert_true(craft_computer_vm_boot(vm, f->computer, tallow_program, &error));
	g_assert_no_error(error);
	g_assert_cmpint(craft_computer_vm_resume(vm, NULL, 10000, &filter, &message), ==, CRAFT_COMPUTER_VM_WAITING);
	g_assert_cmpstr(filter, ==, "go");
	/* the loop is far more than one budget: it pauses and goes on */
	st = craft_computer_vm_resume(vm, go, 10000, NULL, &message);
	while (st == CRAFT_COMPUTER_VM_RUNNING && slices < 10000)
	{
		slices++;
		st = craft_computer_vm_resume(vm, NULL, 10000, NULL, &message);
	}
	g_assert_null(message);
	g_assert_cmpint(st, ==, CRAFT_COMPUTER_VM_HALTED);
	g_assert_cmpuint(slices, >, 10);
	screen = craft_computer_get_screen(f->computer);
	g_assert_nonnull(strstr(screen, "tallow hi"));
	g_assert_nonnull(strstr(screen, "from the host"));
	g_assert_nonnull(strstr(screen, "done "));
}

/* the sandbox: the server's files are not the program's */
static void
test_tallow_sandbox(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftComputerVm) vm = craft_computer_vm_tallow_new(1 << 22);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *message = NULL;
	g_autofree gchar *screen = NULL;
	const gchar *src =
		"import craft;\n"
		"\n"
		"fn main() {\n"
		"\tmatch read_file(\"/etc/hostname\") {\n"
		"\t\tok s => craft.write(\"LEAKED\"),\n"
		"\t\terr e => craft.write(\"refused\"),\n"
		"\t}\n"
		"}\n";
	CraftComputerVmStatus st;

	(void)data;
	g_assert_true(craft_computer_vm_boot(vm, f->computer, src, &error));
	g_assert_no_error(error);
	st = craft_computer_vm_resume(vm, NULL, 1000000, NULL, &message);
	screen = craft_computer_get_screen(f->computer);
	g_assert_null(strstr(screen, "LEAKED"));
	/* refused as an error value, or the run ended by the sandbox: never read */
	g_assert_true(strstr(screen, "refused") != NULL || st == CRAFT_COMPUTER_VM_FAILED);
}

/* types a line into a waiting computer */
static CraftComputerVmStatus
type_into(
	CraftComputerVm *vm,
	const gchar     *line
){
	g_autoptr(GVariant) paste = g_variant_ref_sink(g_variant_new_parsed("('paste', [<%s>])", line));
	g_autoptr(GVariant) enter = g_variant_ref_sink(g_variant_new_parsed("('key', [<'enter'>])"));
	CraftComputerVmStatus st;
	guint n = 0;

	craft_computer_vm_resume(vm, paste, 100000, NULL, NULL);
	st = craft_computer_vm_resume(vm, enter, 100000, NULL, NULL);
	while (st == CRAFT_COMPUTER_VM_RUNNING && n++ < 1000)
		st = craft_computer_vm_resume(vm, NULL, 100000, NULL, NULL);
	return st;
}

/* the tallow BIOS: a shell; programs it runs from the computer's files */
static void
test_tallow_shell(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "computers", "tallow", "bios.tlw", NULL);
	g_autofree gchar *bios = NULL;
	g_autoptr(CraftComputerVm) vm = craft_computer_vm_tallow_new(1 << 22);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *message = NULL;
	g_autofree gchar *screen = NULL;
	const gchar *prog = "import craft;\nfn main() {\n\tprint(\"hello from a program\");\n}\n";
	CraftComputerVmStatus st;
	guint n = 0;

	(void)data;
	g_assert_true(g_file_get_contents(path, &bios, NULL, NULL));
	g_assert_true(craft_computer_vm_boot(vm, f->computer, bios, &error));
	g_assert_no_error(error);
	st = craft_computer_vm_resume(vm, NULL, 100000, NULL, &message);
	while (st == CRAFT_COMPUTER_VM_RUNNING && n++ < 1000)
		st = craft_computer_vm_resume(vm, NULL, 100000, NULL, &message);
	g_assert_null(message);
	g_assert_cmpint(st, ==, CRAFT_COMPUTER_VM_WAITING);
	g_assert_true(craft_computer_fs_write(f->computer, "hello.tlw", (const guint8 *)prog, strlen(prog), FALSE, &error));
	g_assert_cmpint(type_into(vm, "write note.txt oil at 40"), ==, CRAFT_COMPUTER_VM_WAITING);
	g_assert_cmpint(type_into(vm, "cat note.txt"), ==, CRAFT_COMPUTER_VM_WAITING);
	g_assert_cmpint(type_into(vm, "run hello.tlw"), ==, CRAFT_COMPUTER_VM_WAITING);
	g_assert_cmpint(type_into(vm, "ls"), ==, CRAFT_COMPUTER_VM_WAITING);
	screen = craft_computer_get_screen(f->computer);
	g_assert_nonnull(strstr(screen, "librecraft tallow shell"));
	g_assert_nonnull(strstr(screen, "oil at 40"));
	g_assert_nonnull(strstr(screen, "hello from a program"));
	g_assert_nonnull(strstr(screen, "note.txt"));
	g_assert_cmpint(type_into(vm, "shutdown"), ==, CRAFT_COMPUTER_VM_HALTED);
}


/*
 * runs a tallow program as the BIOS until it settles (waits, ends or fails),
 * for at most @slices resumes of @budget; returns the status
 */
static CraftComputerVmStatus
run_tallow(
	Fixture      *f,
	const gchar  *source,
	guint64       budget,
	gsize         memory,
	guint         slices,
	gchar       **message
){
	g_autoptr(CraftComputerVm) vm = craft_computer_vm_tallow_new(memory);
	g_autoptr(GError) error = NULL;
	CraftComputerVmStatus st;
	guint n = 0;

	g_assert_true(craft_computer_vm_boot(vm, f->computer, source, &error));
	g_assert_no_error(error);
	st = craft_computer_vm_resume(vm, NULL, budget, NULL, message);
	while (st == CRAFT_COMPUTER_VM_RUNNING && n++ < slices)
		st = craft_computer_vm_resume(vm, NULL, budget, NULL, message);
	return st;
}

/* the screen's text, for assertions */
static gchar *
screen_of(
	Fixture *f
){
	return craft_computer_get_screen(f->computer);
}

/* a program's `import` finds nothing in the server's working directory */
static void
test_tallow_import_sandbox(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *before = g_get_current_dir();
	g_autofree gchar *module = g_build_filename(f->world, "secret.tlw", NULL);
	g_autoptr(CraftComputerVm) vm = craft_computer_vm_tallow_new(1 << 22);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *message = NULL;
	g_autofree gchar *screen = NULL;
	CraftComputerVmStatus st = CRAFT_COMPUTER_VM_FAILED;

	(void)data;
	/* a module of the server's own, in the directory the server runs in */
	g_assert_true(g_file_set_contents(module, "module secret;\nfn token() -> i64 { return 4242; }\n", -1, NULL));
	g_assert_cmpint(g_chdir(f->world), ==, 0);
	if (craft_computer_vm_boot(vm, f->computer,
	                           "import craft;\nimport secret;\nfn main() {\n\tcraft.write(\"leaked ${secret.token()}\");\n}\n",
	                           &error))
		st = craft_computer_vm_resume(vm, NULL, 100000, NULL, &message);
	g_assert_cmpint(g_chdir(before), ==, 0);
	screen = screen_of(f);
	g_assert_null(strstr(screen, "leaked"));
	/* it did not run: the import did not resolve */
	g_assert_true(error != NULL || st == CRAFT_COMPUTER_VM_FAILED);
}

/* craft.rest() with an absurd count ends at once (it once spun for years) */
static void
test_tallow_rest_bounded(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *message = NULL;
	g_autofree gchar *screen = NULL;
	gint64 start = g_get_monotonic_time();
	CraftComputerVmStatus st;

	(void)data;
	st = run_tallow(f, "import craft;\nfn main() {\n\tcraft.write(\"[${craft.rest(\"a b c\", 4611686018427387904)}]\");\n"
	                   "\tcraft.write(craft.rest(\"a b c\", 1));\n}\n", 100000, 1 << 22, 100, &message);
	screen = screen_of(f);
	g_assert_cmpint(st, ==, CRAFT_COMPUTER_VM_HALTED);
	g_assert_cmpint(g_get_monotonic_time() - start, <, 5 * G_USEC_PER_SEC);
	g_assert_nonnull(strstr(screen, "[]"));
	g_assert_nonnull(strstr(screen, "b c"));
}

/* programs run by programs share the computer's memory grant, they do not each get all of it */
static void
test_tallow_nested_memory(
	Fixture       *f,
	gconstpointer  data
){
	const gchar *child =
		"import craft;\n"
		"fn main() {\n"
		"\tvar s: own str = \"x\";\n"
		"\tvar i = 0;\n"
		"\twhile i < 19 {\n"
		"\t\ts = \"${s}${s}\";\n"
		"\t\ti += 1;\n"
		"\t}\n"
		"\tcraft.write(\"child ran\");\n"
		"}\n";
	const gchar *parent =
		"import craft;\n"
		"fn main() {\n"
		"\tmatch craft.run(\"child.tlw\") {\n"
		"\t\tok code => craft.write(\"code=${code}\"),\n"
		"\t\terr e => craft.write(\"err\"),\n"
		"\t}\n"
		"}\n";
	g_autofree gchar *message = NULL;
	g_autofree gchar *screen = NULL;
	g_autoptr(GError) error = NULL;

	(void)data;
	g_assert_true(craft_computer_fs_write(f->computer, "child.tlw", (const guint8 *)child, strlen(child), FALSE, &error));
	g_assert_no_error(error);
	/* a 1 MiB grant: the program the BIOS runs gets half of it, and 512 KiB of string is more */
	g_assert_cmpint(run_tallow(f, parent, 100000, 1 << 20, 100, &message), !=, CRAFT_COMPUTER_VM_FAILED);
	screen = screen_of(f);
	g_assert_null(strstr(screen, "child ran"));
	g_assert_nonnull(strstr(screen, "code=1"));
	g_assert_nonnull(strstr(screen, "memory"));
}

/* a resume ends after its slice of wall clock even when the instruction budget is huge */
static void
test_tallow_resume_wall_clock(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftComputerVm) vm = craft_computer_vm_tallow_new(1 << 22);
	g_autoptr(GError) error = NULL;
	const gchar *src =
		"import craft;\n"
		"fn main() {\n"
		"\tvar s: own str = \"x\";\n"
		"\tvar i = 0;\n"
		"\twhile i < 18 {\n"
		"\t\ts = \"${s}${s}\";\n"
		"\t\ti += 1;\n"
		"\t}\n"
		"\twhile true {\n"
		"\t\ti += 1;\n"
		"\t}\n"
		"}\n";
	gint64 start;
	gint64 took;

	(void)data;
	g_assert_true(craft_computer_vm_boot(vm, f->computer, src, &error));
	start = g_get_monotonic_time();
	g_assert_cmpint(craft_computer_vm_resume(vm, NULL, 1000000000, NULL, NULL), ==, CRAFT_COMPUTER_VM_RUNNING);
	took = g_get_monotonic_time() - start;
	/* a megabyte copied per step: a hundred million steps would be minutes */
	g_assert_cmpint(took, <, G_USEC_PER_SEC / 4);
}

/* printing a huge text writes only what the screen could still show */
static void
test_tallow_print_bounded(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *message = NULL;
	g_autofree gchar *screen = NULL;
	gint64 start = g_get_monotonic_time();
	const gchar *src =
		"import craft;\n"
		"fn main() {\n"
		"\tvar s: own str = \"\\n\";\n"
		"\tvar i = 0;\n"
		"\twhile i < 17 {\n"
		"\t\ts = \"${s}${s}\";\n"
		"\t\ti += 1;\n"
		"\t}\n"
		"\ti = 0;\n"
		"\twhile i < 600 {\n"
		"\t\tprint(s);\n"
		"\t\ti += 1;\n"
		"\t}\n"
		"\tprint(\"TAIL\");\n"
		"}\n";
	CraftComputerVmStatus st;

	(void)data;
	st = run_tallow(f, src, 1000000, 1 << 22, 100000, &message);
	screen = screen_of(f);
	g_assert_cmpint(st, ==, CRAFT_COMPUTER_VM_HALTED);
	g_assert_nonnull(strstr(screen, "TAIL"));
	/* 600 prints of 131072 lines each: only the tail of each is written, and the screen shows the last */
	g_assert_cmpint(g_get_monotonic_time() - start, <, 10 * G_USEC_PER_SEC);
}

/* queue_event refuses what is too long, as an error value the program may handle */
static void
test_tallow_queue_event_bounded(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *message = NULL;
	g_autofree gchar *screen = NULL;
	const gchar *src =
		"import craft;\n"
		"fn main() {\n"
		"\tvar s: own str = \"x\";\n"
		"\tvar i = 0;\n"
		"\twhile i < 17 {\n"
		"\t\ts = \"${s}${s}\";\n"
		"\t\ti += 1;\n"
		"\t}\n"
		"\tmatch craft.queue_event(s, \"b\") {\n"
		"\t\tok _ => craft.write(\"queued\"),\n"
		"\t\terr e => craft.write(\"refused\"),\n"
		"\t}\n"
		"}\n";

	(void)data;
	g_assert_cmpint(run_tallow(f, src, 1000000, 1 << 22, 100, &message), !=, CRAFT_COMPUTER_VM_FAILED);
	screen = screen_of(f);
	g_assert_nonnull(strstr(screen, "refused"));
}

/* the standard library's calls that reach the server process are not there for programs */
static void
test_tallow_std_denied(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *message = NULL;
	g_autofree gchar *screen = NULL;
	CraftComputerVmStatus st;
	gint64 start = g_get_monotonic_time();

	(void)data;
	/* it armed SIGALRM in the server process: a second later the process was gone */
	st = run_tallow(f, "import craft;\nimport tallow.fuzz;\nfn main() {\n\tfuzz.fuzz_alarm(1);\n\tcraft.write(\"armed\");\n}\n",
	                100000, 1 << 22, 100, &message);
	screen = screen_of(f);
	g_assert_cmpint(st, ==, CRAFT_COMPUTER_VM_FAILED);
	g_assert_null(strstr(screen, "armed"));
	g_clear_pointer(&message, g_free);
	g_clear_pointer(&screen, g_free);

	/* it read the server's stdin, and held the tick until that had something to say */
	craft_computer_term_clear(f->computer, FALSE);
	craft_computer_term_set_cursor(f->computer, 1, 1);
	st = run_tallow(f, "import craft;\nfn main() {\n\tmatch read_stdin() {\n\t\tok s => craft.write(\"read stdin\"),\n"
	                   "\t\terr e => craft.write(\"no stdin\"),\n\t}\n}\n", 100000, 1 << 22, 100, &message);
	screen = screen_of(f);
	g_assert_cmpint(st, !=, CRAFT_COMPUTER_VM_FAILED);
	g_assert_null(strstr(screen, "read stdin"));
	g_assert_nonnull(strstr(screen, "no stdin"));
	g_assert_cmpint(g_get_monotonic_time() - start, <, 5 * G_USEC_PER_SEC);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/computer/sandbox-globals", Fixture, NULL, setup, test_sandbox_globals, teardown);
	g_test_add("/computer/sandbox-limits", Fixture, NULL, setup, test_sandbox_limits, teardown);
	g_test_add("/computer/events", Fixture, NULL, setup, test_events, teardown);
	g_test_add("/computer/files", Fixture, NULL, setup, test_files, teardown);
	g_test_add("/computer/shell", Fixture, NULL, setup, test_shell, teardown);
	g_test_add("/computer/uncatchable-budget", Fixture, NULL, setup, test_uncatchable_budget, teardown);
	g_test_add("/computer/wall-clock", Fixture, NULL, setup, test_wall_clock, teardown);
	g_test_add("/computer/pattern-cost", Fixture, NULL, setup, test_pattern_cost, teardown);
	g_test_add("/computer/event-size", Fixture, NULL, setup, test_event_size, teardown);
	g_test_add("/computer/event-at-full-heap", Fixture, NULL, setup, test_event_at_full_heap, teardown);
	g_test_add("/computer/read-bigger-than-heap", Fixture, NULL, setup, test_read_bigger_than_heap, teardown);
	g_test_add("/computer/quota-deep-directories", Fixture, NULL, setup, test_quota_deep_directories, teardown);
	g_test_add("/computer/symlink-refused", Fixture, NULL, setup, test_symlink_refused, teardown);
	g_test_add("/computer/terminal-extremes", Fixture, NULL, setup, test_terminal_extremes, teardown);
	g_test_add("/computer/shared-folder", Fixture, NULL, setup, test_shared_folder, teardown);
	g_test_add("/computer/real-time-clock", Fixture, NULL, setup, test_real_time_clock, teardown);
	g_test_add("/computer/runtime-choice", Fixture, NULL, setup, test_runtime_choice, teardown);
	g_test_add("/computer/native", Fixture, NULL, setup, test_native, teardown);
	g_test_add("/computer/native-compile-error", Fixture, NULL, setup, test_native_compile_error, teardown);
	g_test_add("/computer/native-stop", Fixture, NULL, setup, test_native_stop, teardown);
	g_test_add("/computer/native-busy-program", Fixture, NULL, setup, test_native_busy_program, teardown);
	g_test_add("/computer/native-threads", Fixture, NULL, setup, test_native_threads, teardown);
	g_test_add("/computer/native-cache-private", Fixture, NULL, setup, test_native_cache_private, teardown);
	g_test_add("/computer/shared-quota-paths", Fixture, NULL, setup, test_shared_quota_paths, teardown);
	g_test_add("/computer/quota-entries", Fixture, NULL, setup, test_quota_entries, teardown);
	g_test_add("/computer/read-size-cap", Fixture, NULL, setup, test_read_size_cap, teardown);
	g_test_add("/computer/tallow-std-denied", Fixture, NULL, setup, test_tallow_std_denied, teardown);
	g_test_add("/computer/tallow", Fixture, NULL, setup, test_tallow, teardown);
	g_test_add("/computer/tallow-sandbox", Fixture, NULL, setup, test_tallow_sandbox, teardown);
	g_test_add("/computer/tallow-import-sandbox", Fixture, NULL, setup, test_tallow_import_sandbox, teardown);
	g_test_add("/computer/tallow-rest-bounded", Fixture, NULL, setup, test_tallow_rest_bounded, teardown);
	g_test_add("/computer/tallow-nested-memory", Fixture, NULL, setup, test_tallow_nested_memory, teardown);
	g_test_add("/computer/tallow-resume-wall-clock", Fixture, NULL, setup, test_tallow_resume_wall_clock, teardown);
	g_test_add("/computer/tallow-print-bounded", Fixture, NULL, setup, test_tallow_print_bounded, teardown);
	g_test_add("/computer/tallow-queue-event-bounded", Fixture, NULL, setup, test_tallow_queue_event_bounded, teardown);
	g_test_add("/computer/tallow-shell", Fixture, NULL, setup, test_tallow_shell, teardown);
	g_test_add("/computer/region-budget", Fixture, NULL, setup, test_region_budget, teardown);
	g_test_add("/computer/needs-power", Fixture, NULL, setup, test_needs_power, teardown);
	return g_test_run();
}
