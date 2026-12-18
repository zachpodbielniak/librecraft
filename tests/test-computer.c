/* test-computer.c - the computer sandbox and its host API
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>

#include <glib/gstdio.h>
#include <string.h>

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
	CraftComputerLimits limits = { 100000, 1 << 20, 16384 };

	(void)data;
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
	const gchar *src = "local e, a, b = coroutine.yield('ping')\n"
	                   "if e ~= 'ping' or a ~= 42 or b ~= 'x' then error('got ' .. tostring(e) .. tostring(a), 0) end\n";

	(void)data;
	g_assert_true(craft_computer_vm_boot(vm, f->computer, src, &error));
	g_assert_cmpint(craft_computer_vm_resume(vm, NULL, 100000, &filter, NULL), ==, CRAFT_COMPUTER_VM_WAITING);
	g_assert_cmpstr(filter, ==, "ping");
	g_assert_cmpint(craft_computer_vm_resume(vm, g_variant_new_parsed("('ping', [<42.0>, <'x'>])"), 100000, NULL, &message),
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

	/* state survives save and load: id and power */
	{
		g_autoptr(GVariant) saved = g_variant_ref_sink(craft_block_entity_save(CRAFT_BLOCK_ENTITY(f->computer)));
		g_autoptr(CraftBlockEntity) copy = craft_computer_new(f->items);

		craft_block_entity_load(copy, saved);
		g_assert_cmpuint(craft_computer_get_id(CRAFT_COMPUTER(copy)), ==, craft_computer_get_id(f->computer));
		g_assert_true(craft_computer_is_on(CRAFT_COMPUTER(copy)));
	}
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
	return g_test_run();
}
