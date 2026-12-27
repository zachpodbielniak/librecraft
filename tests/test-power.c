/* test-power.c - electricity: data/power.yaml, the devices and the solver
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Devices are the game's own (data/power.yaml), driven through
 * craft_power_solve() without a world: a network is a wire, a length and
 * the device ports on it, solved tick by tick as the server's regions do.
 */

#include <librecraft.h>

#include <glib/gstdio.h>
#include <math.h>
#include <string.h>

#define DT (0.05)

typedef struct
{
	LrgVoxelBlockRegistry *blocks;
	CraftItemRegistry     *items;
	CraftSmeltingTable    *smelting;
	CraftPowerTable       *table;
} Fixture;

static void
setup(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	f->blocks = craft_blocks_load(NULL, NULL);
	f->items = craft_item_registry_load(f->blocks, NULL, NULL);
	f->smelting = craft_smelting_table_load(f->items, NULL, NULL);
	f->table = craft_power_table_get_default();
	g_assert_nonnull(f->table);
}

static void
teardown(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	g_object_unref(f->smelting);
	g_object_unref(f->items);
	g_object_unref(f->blocks);
}

/* a device of data/power.yaml */
static CraftBlockEntity *
unit(
	Fixture     *f,
	const gchar *block
){
	const CraftPowerSpec *spec = craft_power_table_get_spec(f->table, block);

	g_assert_nonnull(spec);
	return craft_power_unit_new(spec, f->items, f->smelting);
}

static const CraftPowerWire *
wire(
	Fixture     *f,
	const gchar *block
){
	const CraftPowerWire *w = craft_power_table_get_wire(f->table, block);

	g_assert_nonnull(w);
	return w;
}

/* solves a network of (device, port) pairs, NULL-terminated, once */
static void
solve(
	const CraftPowerWire *w,
	guint                 length,
	CraftPowerFailures    mode,
	CraftPowerFlow       *flows,
	CraftPowerReport     *report,
	...
) G_GNUC_NULL_TERMINATED;

static void
solve(
	const CraftPowerWire *w,
	guint                 length,
	CraftPowerFailures    mode,
	CraftPowerFlow       *flows,
	CraftPowerReport     *report,
	...
){
	g_autoptr(GArray) nodes = g_array_new(FALSE, FALSE, sizeof(CraftPowerNode));
	va_list args;
	gpointer dev;

	va_start(args, report);
	while ((dev = va_arg(args, gpointer)) != NULL)
	{
		CraftPowerNode n = { NULL, 0, FALSE, 0.0, 0.0 };

		n.device = CRAFT_POWER_DEVICE(dev);
		n.port = va_arg(args, guint);
		g_array_append_val(nodes, n);
	}
	va_end(args);
	craft_power_solve(w, length, (const CraftPowerNode *)(gpointer)nodes->data, nodes->len, DT, mode, 1, flows, report);
}

/* a battery charged by running it on a generous source first */
static void
charge_full(
	CraftBlockEntity *battery
){
	g_autoptr(GVariant) saved = NULL;
	GVariantDict d;
	g_autoptr(GVariant) state = NULL;

	saved = g_variant_ref_sink(craft_block_entity_save(battery));
	g_variant_dict_init(&d, saved);
	g_variant_dict_insert(&d, "charge-j", "d", 1e12);
	state = g_variant_ref_sink(g_variant_dict_end(&d));
	craft_block_entity_load(battery, state);
	g_assert_cmpfloat_with_epsilon(craft_power_unit_get_charge(CRAFT_POWER_UNIT(battery)), 1.0, 1e-9);
}

static void
give(
	Fixture          *f,
	CraftBlockEntity *e,
	guint             slot,
	const gchar      *item,
	guint             count
){
	CraftItemStack st = { craft_item_registry_lookup(f->items, item), (guint16)count, 0, 0 };

	g_assert_cmpuint(st.item, !=, 0);
	craft_inventory_set(craft_block_entity_get_inventory(e), slot, &st);
}

/* ── the table ───────────────────────────────────────────────────────── */

static void
write_tmp(
	const gchar *dir,
	const gchar *name,
	const gchar *text,
	gchar      **out_path
){
	*out_path = g_build_filename(dir, name, NULL);
	g_assert_true(g_file_set_contents(*out_path, text, -1, NULL));
}

/* the game's table, and bad tables refused */
static void
test_table(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *dir = g_dir_make_tmp("craft-power-XXXXXX", NULL);
	static const gchar *const bad[] = {
		"devices:\n  - { kind: lamp }\n",
		"devices:\n  - { block: x, kind: teleporter }\n",
		"devices:\n  - { block: x, kind: lamp, current: plasma }\n",
		"devices:\n  - { block: x, kind: battery }\n",
		"devices:\n  - { block: x, kind: converter, in: { current: dc }, out: { current: ac } }\n",
		"devices:\n  - { block: x, kind: converter, in: { current: dc, voltages: [12, 24] }, out: { current: ac, voltages: [240] } }\n",
		"devices:\n  - { block: x, kind: lamp }\n  - { block: x, kind: lamp }\n",
		"wires:\n  - { block: w, current: any }\n",
		"wires:\n  - { block: w, current: ac }\n  - { block: w, current: dc }\n",
		"[not, a, mapping]\n",
	};
	const CraftPowerWire *cable;
	const CraftPowerSpec *s;
	guint i;
	guint found = 0;

	(void)data;
	/* every wire and device of the game is a block, and the spec reads right */
	for (i = 0; i < craft_power_table_get_n_wires(f->table); i++)
	{
		const CraftPowerWire *w = craft_power_table_get_wire_at(f->table, i);

		g_assert_nonnull(w);
		g_assert_cmpuint(lrg_voxel_block_registry_lookup(f->blocks, w->block), !=, 0);
		found++;
	}
	g_assert_cmpuint(found, >=, 4);
	g_assert_null(craft_power_table_get_wire_at(f->table, 999));
	cable = wire(f, "cable");
	g_assert_cmpint(cable->current, ==, CRAFT_POWER_AC);
	g_assert_cmpfloat(cable->ampacity, ==, 30.0);
	g_assert_null(craft_power_table_get_wire(f->table, "stone"));
	g_assert_null(craft_power_table_get_spec(f->table, "stone"));
	g_assert_null(craft_power_table_get_spec(f->table, NULL));
	s = craft_power_table_get_spec(f->table, "inverter");
	g_assert_cmpint(s->kind, ==, CRAFT_POWER_KIND_CONVERTER);
	g_assert_cmpint(s->in_current, ==, CRAFT_POWER_DC);
	g_assert_cmpint(s->current, ==, CRAFT_POWER_AC);
	g_assert_null(s->in_settings);
	g_assert_cmpfloat(s->min_voltage, ==, 10.0);
	s = craft_power_table_get_spec(f->table, "lithium_battery");
	g_assert_cmpfloat(s->capacity, ==, 5000.0 * 3600.0);
	{
		static const gchar *const devices[] = { "small_generator", "combustion_generator", "gas_turbine", "solar_panel",
			"wind_turbine", "lead_acid_battery", "lithium_battery", "inverter", "rectifier", "transformer", "dc_converter",
			"charge_controller", "breaker", "fuse", "power_switch", "daylight_sensor", "power_meter", "incandescent_lamp",
			"led_lamp", "floodlight", "street_light", "electric_furnace", "water_pump", "computer", "pumpjack", "refinery",
			NULL };

		for (i = 0; devices[i] != NULL; i++)
		{
			g_assert_nonnull(craft_power_table_get_spec(f->table, devices[i]));
			g_assert_cmpuint(lrg_voxel_block_registry_lookup(f->blocks, devices[i]), !=, 0);
		}
	}

	/* broken tables are refused with an error, never half loaded */
	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autofree gchar *path = NULL;
		g_autoptr(GError) error = NULL;
		g_autoptr(CraftPowerTable) t = NULL;

		write_tmp(dir, "bad.yaml", bad[i], &path);
		t = craft_power_table_load(path, &error);
		g_assert_null(t);
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY);
		g_unlink(path);
	}
	g_rmdir(dir);

	/* names */
	{
		CraftPowerFailures m;

		g_assert_true(craft_power_failures_from_string("harsh", &m));
		g_assert_cmpint(m, ==, CRAFT_POWER_FAILURES_HARSH);
		g_assert_true(craft_power_failures_from_string("damage", &m));
		g_assert_true(craft_power_failures_from_string("forgiving", &m));
		g_assert_cmpint(m, ==, CRAFT_POWER_FAILURES_FORGIVING);
		g_assert_false(craft_power_failures_from_string("explode", &m));
		for (i = CRAFT_POWER_FAULT_NONE; i <= CRAFT_POWER_FAULT_BURNT; i++)
			g_assert_cmpstr(craft_power_fault_to_string((CraftPowerFault)i), !=, "?");
	}
}

/* ── the solver ──────────────────────────────────────────────────────── */

/* a battery lights LED lamps over DC wire, and drains by what they draw plus its loss */
static void
test_battery_lights_lamps(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) bat = unit(f, "lead_acid_battery");
	g_autoptr(CraftBlockEntity) a = unit(f, "led_lamp");
	g_autoptr(CraftBlockEntity) b = unit(f, "led_lamp");
	CraftPowerFlow flows[3];
	CraftPowerReport r;
	gdouble before;
	gdouble cap = craft_power_table_get_spec(f->table, "lead_acid_battery")->capacity;

	(void)data;
	charge_full(bat);
	before = craft_power_unit_get_charge(CRAFT_POWER_UNIT(bat));
	solve(wire(f, "dc_wire"), 10, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, bat, 0u, a, 0u, b, 0u, NULL);
	g_assert_cmpfloat(r.voltage, ==, 48.0);   /* the battery's first setting */
	g_assert_cmpint(r.fault, ==, CRAFT_POWER_FAULT_NONE);
	g_assert_cmpfloat_with_epsilon(flows[1].given, 12.0, 1e-9);
	g_assert_cmpfloat_with_epsilon(flows[2].given, 12.0, 1e-9);
	g_assert_cmpfloat(r.loss, >, 0.0);
	g_assert_cmpfloat_with_epsilon(flows[0].taken, 24.0 + r.loss, 1e-9);
	/* drained by what it gave over the tick, divided by the square root of the round trip */
	g_assert_cmpfloat_with_epsilon((before - craft_power_unit_get_charge(CRAFT_POWER_UNIT(bat))) * cap,
	                               flows[0].taken * DT / sqrt(0.8), 1e-6);
	/* the lamps are lit (state bit 0) */
	g_assert_cmpuint(CRAFT_BLOCK_ENTITY_GET_CLASS(a)->block_state(a) & CRAFT_MACHINE_STATE_RUNNING, ==,
	                 CRAFT_MACHINE_STATE_RUNNING);

	/* an empty battery lights nothing */
	{
		g_autoptr(CraftBlockEntity) empty = unit(f, "lead_acid_battery");

		solve(wire(f, "dc_wire"), 10, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, empty, 0u, a, 0u, NULL);
		g_assert_cmpfloat(flows[1].given, ==, 0.0);
		g_assert_cmpuint(CRAFT_BLOCK_ENTITY_GET_CLASS(a)->block_state(a), ==, 0);
	}
}

/* too little supply: every load gets the same share (a brownout) */
static void
test_brownout(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) gen = unit(f, "small_generator");
	g_autoptr(GPtrArray) lamps = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GArray) nodes = g_array_new(FALSE, FALSE, sizeof(CraftPowerNode));
	CraftPowerFlow flows[11];
	CraftPowerReport r;
	CraftPowerNode n = { NULL, 0, FALSE, 0.0, 0.0 };
	guint i;

	(void)data;
	g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(gen), g_intern_static_string("gasoline"), 1000, FALSE),
	                 ==, 1000);
	n.device = CRAFT_POWER_DEVICE(gen);
	n.port = 0;
	g_array_append_val(nodes, n);
	for (i = 0; i < 10; i++)
	{
		CraftBlockEntity *l = unit(f, "floodlight");

		g_ptr_array_add(lamps, l);
		n.device = CRAFT_POWER_DEVICE(l);
		g_array_append_val(nodes, n);
	}
	/* 2 kW for 10 x 400 W = 4 kW (and a little loss): each gets just under half */
	craft_power_solve(wire(f, "cable"), 1, (const CraftPowerNode *)(gpointer)nodes->data, nodes->len, DT,
	                  CRAFT_POWER_FAILURES_DAMAGE, 7, flows, &r);
	g_assert_cmpfloat(r.voltage, ==, 240.0);
	g_assert_cmpfloat_with_epsilon(flows[0].taken, 2000.0, 1e-6);
	g_assert_cmpfloat(flows[1].given, <, 200.0);
	g_assert_cmpfloat(flows[1].given, >, 190.0);
	g_assert_cmpfloat_with_epsilon(flows[1].given, flows[10].given, 1e-9);
	g_assert_cmpuint(flows[5].network, ==, 7);
	/* below half its watts a lamp is dark */
	g_assert_cmpuint(CRAFT_BLOCK_ENTITY_GET_CLASS(g_ptr_array_index(lamps, 0))->block_state(g_ptr_array_index(lamps, 0)), ==, 0);
}

/* solar panels follow the voltage a charge controller holds, within their range, in the sun only */
static void
test_solar_follows(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) panel = unit(f, "solar_panel");
	g_autoptr(CraftBlockEntity) ctl = unit(f, "charge_controller");
	g_autoptr(CraftBlockEntity) bat = unit(f, "lead_acid_battery");
	CraftPowerEnvironment half = { 0.5, 0.0, FALSE, FALSE };
	CraftPowerFlow flows[2];
	CraftPowerReport r;

	(void)data;
	craft_power_unit_set_environment(CRAFT_POWER_UNIT(panel), &half, 0, TRUE);
	/* alone: nothing sets a voltage */
	solve(wire(f, "dc_wire"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, panel, 0u, NULL);
	g_assert_cmpint(r.fault, ==, CRAFT_POWER_FAULT_NO_VOLTAGE);
	/* into a controller's input (held at 48 V) charging a battery: 400 W in half sun is 200 W */
	{
		g_autoptr(CraftBlockEntity) store = unit(f, "lead_acid_battery");
		CraftPowerFlow out[2];
		guint i;

		for (i = 0; i < 10; i++)
		{
			solve(wire(f, "dc_wire"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, panel, 0u, ctl, 0u, NULL);
			solve(wire(f, "dc_wire"), 1, CRAFT_POWER_FAILURES_DAMAGE, out, &r, ctl, 1u, store, 0u, NULL);
		}
		solve(wire(f, "dc_wire"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, panel, 0u, ctl, 0u, NULL);
		g_assert_cmpfloat(r.voltage, ==, 48.0);
		g_assert_cmpfloat_with_epsilon(flows[0].taken, 200.0, 1e-6);
		g_assert_cmpfloat_with_epsilon(flows[1].given, 200.0, 1.0);
	}
	/* with nothing to charge it takes (almost) nothing */
	{
		g_autoptr(CraftBlockEntity) idle = unit(f, "charge_controller");
		guint i;

		for (i = 0; i < 5; i++)
			solve(wire(f, "dc_wire"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, panel, 0u, idle, 0u, NULL);
		g_assert_cmpfloat(flows[0].taken, <, 10.0);
	}
	/* a 12 V battery (its third setting) holds the wire below the panel's 20 V: it gives nothing */
	g_free(craft_power_device_configure(CRAFT_POWER_DEVICE(bat)));
	g_free(craft_power_device_configure(CRAFT_POWER_DEVICE(bat)));
	solve(wire(f, "dc_wire"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, panel, 0u, bat, 0u, NULL);
	g_assert_cmpfloat(r.voltage, ==, 12.0);
	g_assert_cmpint(flows[0].fault, ==, CRAFT_POWER_FAULT_UNDERVOLTAGE);
	g_assert_cmpfloat(flows[0].taken, ==, 0.0);
	/* shaded: nothing */
	craft_power_unit_set_environment(CRAFT_POWER_UNIT(panel), &half, 0, FALSE);
	solve(wire(f, "dc_wire"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, panel, 0u, ctl, 0u, NULL);
	g_assert_cmpfloat(flows[0].taken, ==, 0.0);
}

/* the wrong current, too low or too high a voltage, setters that disagree, the insulation */
static void
test_faults(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) gen = unit(f, "combustion_generator");
	g_autoptr(CraftBlockEntity) bulb = unit(f, "incandescent_lamp");     /* AC 100-250 V */
	g_autoptr(CraftBlockEntity) flood = unit(f, "floodlight");           /* AC 200-250 V */
	g_autoptr(CraftBlockEntity) b12 = unit(f, "lead_acid_battery");
	g_autoptr(CraftBlockEntity) b24 = unit(f, "lead_acid_battery");
	CraftPowerWire thin;
	CraftPowerFlow flows[3];
	CraftPowerReport r;

	(void)data;
	g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(gen), g_intern_static_string("diesel"), 1000, FALSE),
	                 ==, 1000);

	/* AC lamps on DC wire: the wrong current */
	charge_full(b12);
	solve(wire(f, "dc_wire"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, b12, 0u, bulb, 0u, NULL);
	g_assert_cmpint(flows[1].fault, ==, CRAFT_POWER_FAULT_WRONG_CURRENT);
	g_assert_cmpfloat(flows[1].given, ==, 0.0);

	/* a bulb on the generator's 240 V, as the guide has it, shines (0.97; it burnt before) */
	solve(wire(f, "cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, gen, 0u, bulb, 0u, flood, 0u, NULL);
	g_assert_cmpint(flows[1].fault, ==, CRAFT_POWER_FAULT_NONE);
	g_assert_cmpint(flows[2].fault, ==, CRAFT_POWER_FAULT_NONE);
	g_assert_cmpfloat_with_epsilon(flows[2].given, 400.0, 1e-9);

	/* a gas turbine's 480 V is over 110 % of what it takes: it burns (the grid destroys it) */
	{
		g_autoptr(CraftBlockEntity) turbine = unit(f, "gas_turbine");

		g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(turbine), g_intern_static_string("natural_gas"), 1000, FALSE), ==, 1000);
		solve(wire(f, "industrial_cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, turbine, 0u, bulb, 0u, NULL);
		g_assert_cmpint(flows[1].fault, ==, CRAFT_POWER_FAULT_OVERVOLTAGE);
	}

	/* a 240 V floodlight on 120 V (an inverter's second setting): too low, it does not run */
	{
		g_autoptr(CraftBlockEntity) inv = unit(f, "inverter");
		gchar *msg = craft_power_device_configure(CRAFT_POWER_DEVICE(inv));

		g_assert_nonnull(strstr(msg, "120 V"));
		g_free(msg);
		g_assert_cmpfloat(craft_power_unit_get_setting(CRAFT_POWER_UNIT(inv)), ==, 120.0);
		solve(wire(f, "cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, inv, 1u, flood, 0u, NULL);
		g_assert_cmpint(flows[1].fault, ==, CRAFT_POWER_FAULT_UNDERVOLTAGE);
	}

	/* two batteries at 48 and 24 V on one wire: a conflict, nothing runs */
	charge_full(b24);
	g_free(craft_power_device_configure(CRAFT_POWER_DEVICE(b24)));
	g_assert_cmpfloat(craft_power_unit_get_setting(CRAFT_POWER_UNIT(b24)), ==, 24.0);
	solve(wire(f, "dc_wire"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, b12, 0u, b24, 0u, NULL);
	g_assert_cmpint(r.fault, ==, CRAFT_POWER_FAULT_CONFLICT);
	g_assert_cmpfloat(r.voltage, ==, 0.0);

	/* 240 V on wire rated for 60: the insulation fails */
	thin = *wire(f, "cable");
	thin.max_voltage = 60.0;
	solve(&thin, 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, gen, 0u, flood, 0u, NULL);
	g_assert_cmpint(r.fault, ==, CRAFT_POWER_FAULT_INSULATION);
	g_assert_cmpfloat(flows[1].given, ==, 0.0);

	/* no source at all */
	solve(wire(f, "cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, flood, 0u, NULL);
	g_assert_cmpint(r.fault, ==, CRAFT_POWER_FAULT_NO_VOLTAGE);
	g_assert_cmpint(flows[0].fault, ==, CRAFT_POWER_FAULT_NO_VOLTAGE);
}

/* more current than the wire takes: held to it when forgiving, reported otherwise; losses grow with length */
static void
test_overload_and_loss(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) gen = unit(f, "combustion_generator");
	g_autoptr(GPtrArray) lights = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GArray) nodes = g_array_new(FALSE, FALSE, sizeof(CraftPowerNode));
	g_autofree CraftPowerFlow *flows = g_new0(CraftPowerFlow, 32);
	CraftPowerWire w = *wire(f, "cable");
	CraftPowerReport r;
	CraftPowerReport near;
	CraftPowerReport far;
	CraftPowerNode n = { NULL, 0, FALSE, 0.0, 0.0 };
	guint i;

	(void)data;
	g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(gen), g_intern_static_string("diesel"), 4000, FALSE),
	                 ==, 4000);
	n.device = CRAFT_POWER_DEVICE(gen);
	n.port = 0;
	g_array_append_val(nodes, n);
	for (i = 0; i < 20; i++)
	{
		CraftBlockEntity *l = unit(f, "floodlight");

		g_ptr_array_add(lights, l);
		n.device = CRAFT_POWER_DEVICE(l);
		g_array_append_val(nodes, n);
	}
	/* 20 x 400 W = 8 kW at 240 V is 33 A on 30 A wire */
	craft_power_solve(&w, 4, (const CraftPowerNode *)(gpointer)nodes->data, nodes->len, DT, CRAFT_POWER_FAILURES_DAMAGE,
	                  1, flows, &r);
	g_assert_true(r.overloaded);
	g_assert_cmpint(r.fault, ==, CRAFT_POWER_FAULT_OVERLOAD);
	g_assert_cmpfloat(r.current, >, 30.0);
	g_assert_cmpfloat_with_epsilon(flows[1].given, 400.0, 1e-6);
	craft_power_solve(&w, 4, (const CraftPowerNode *)(gpointer)nodes->data, nodes->len, DT,
	                  CRAFT_POWER_FAILURES_FORGIVING, 1, flows, &r);
	g_assert_false(r.overloaded);
	g_assert_cmpfloat(r.current, <=, 30.0 + 1e-6);
	g_assert_cmpfloat(flows[1].given, <, 400.0);

	/* the same load over a longer wire loses more */
	g_ptr_array_set_size(lights, 2);
	g_array_set_size(nodes, 3);
	craft_power_solve(&w, 2, (const CraftPowerNode *)(gpointer)nodes->data, nodes->len, DT, CRAFT_POWER_FAILURES_DAMAGE,
	                  1, flows, &near);
	craft_power_solve(&w, 200, (const CraftPowerNode *)(gpointer)nodes->data, nodes->len, DT,
	                  CRAFT_POWER_FAILURES_DAMAGE, 1, flows, &far);
	g_assert_cmpfloat(far.loss, >, near.loss * 50.0);
	/* I^2 R with half the length: (800/240)^2 * 0.004 * 100 */
	g_assert_cmpfloat_with_epsilon(far.loss, pow(800.0 / 240.0, 2.0) * 0.004 * 100.0, 1e-6);
}

/* a generator burns fuel only as it is loaded, and charges a battery with what is left */
static void
test_generator_fuel_and_charging(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) gen = unit(f, "combustion_generator");
	g_autoptr(CraftBlockEntity) bat = unit(f, "lithium_battery");
	g_autoptr(CraftBlockEntity) small = unit(f, "small_generator");
	CraftPowerFlow flows[2];
	CraftPowerReport r;
	g_autoptr(GVariant) saved = NULL;
	guint mb;
	guint i;

	(void)data;
	/* nothing to burn: nothing to give */
	solve(wire(f, "cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, gen, 0u, NULL);
	g_assert_cmpfloat(flows[0].taken, ==, 0.0);

	/* a fuel it does not burn is refused, one it does is taken */
	g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(gen), g_intern_static_string("gasoline"), 100, FALSE), ==, 0);
	g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(small), g_intern_static_string("diesel"), 100, FALSE), ==, 0);
	g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(gen), g_intern_static_string("diesel"), 9999, TRUE), ==, 4000);
	g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(gen), g_intern_static_string("diesel"), 1000, FALSE), ==, 1000);

	/* a battery (DC) won't sit on a 240 V AC wire */
	solve(wire(f, "cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, gen, 0u, bat, 0u, NULL);
	g_assert_cmpint(flows[1].fault, ==, CRAFT_POWER_FAULT_WRONG_CURRENT);

	/* 20 ticks at 1 kW (a 1 kW lamp load): 20 kJ electric at 32 % is 62.5 kJ of diesel, about 1.6 mL */
	{
		g_autoptr(GPtrArray) lamps = g_ptr_array_new_with_free_func(g_object_unref);
		g_autoptr(GArray) nodes = g_array_new(FALSE, FALSE, sizeof(CraftPowerNode));
		CraftPowerNode n = { CRAFT_POWER_DEVICE(gen), 0, FALSE, 0.0, 0.0 };
		g_autofree CraftPowerFlow *fl = g_new0(CraftPowerFlow, 4);

		g_array_append_val(nodes, n);
		for (i = 0; i < 2; i++)
		{
			CraftBlockEntity *l = unit(f, "floodlight");

			g_ptr_array_add(lamps, l);
			n.device = CRAFT_POWER_DEVICE(l);
			g_array_append_val(nodes, n);
		}
		for (i = 0; i < 20; i++)
			craft_power_solve(wire(f, "cable"), 1, (const CraftPowerNode *)(gpointer)nodes->data, nodes->len, DT,
			                  CRAFT_POWER_FAILURES_DAMAGE, 1, fl, &r);
		saved = g_variant_ref_sink(craft_block_entity_save(gen));
		g_assert_true(g_variant_lookup(saved, "fuel-mb", "u", &mb));
		g_assert_cmpuint(mb, >=, 997);
		g_assert_cmpuint(mb, <=, 999);
		g_assert_cmpuint(CRAFT_BLOCK_ENTITY_GET_CLASS(gen)->block_state(gen) & CRAFT_MACHINE_STATE_RUNNING, !=, 0);
	}

	/* solid fuel in slot 0 burns when the tank is dry (coal) */
	{
		g_autoptr(CraftBlockEntity) coal_gen = unit(f, "combustion_generator");
		g_autoptr(CraftBlockEntity) lamp = unit(f, "floodlight");
		/* (0.97) coal is a solid fuel; a canister of what it does not run on is
		 * none: gasoline was burned whole, can and all */
		g_assert_true(craft_block_entity_accepts(coal_gen, 0, craft_item_registry_lookup(f->items, "coal")));
		g_assert_true(craft_block_entity_accepts(coal_gen, 0, craft_item_registry_lookup(f->items, "diesel_canister")));
		g_assert_false(craft_block_entity_accepts(coal_gen, 0, craft_item_registry_lookup(f->items, "gasoline_canister")));
		g_assert_false(craft_block_entity_accepts(coal_gen, 0, craft_item_registry_lookup(f->items, "helium3_cell")));

		give(f, coal_gen, 0, "coal", 2);
		g_assert_true(craft_block_entity_accepts(coal_gen, 0, craft_item_registry_lookup(f->items, "coal")));
		g_assert_false(craft_block_entity_accepts(coal_gen, 0, craft_item_registry_lookup(f->items, "dirt")));
		solve(wire(f, "cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, coal_gen, 0u, lamp, 0u, NULL);
		g_assert_cmpfloat_with_epsilon(flows[1].given, 400.0, 1e-9);
		g_assert_cmpuint(craft_inventory_get(craft_block_entity_get_inventory(coal_gen), 0)->count, ==, 1);
	}

	/* the fusion reactor takes helium-3 cells, burns them, and nothing else
	 * (0.97: for a day it was refused its only fuel) */
	{
		g_autoptr(CraftBlockEntity) sun = unit(f, "fusion_reactor");
		g_autoptr(CraftBlockEntity) load = unit(f, "arc_furnace");
		const CraftPowerSpec *spec = craft_power_table_get_spec(craft_power_table_get_default(), "fusion_reactor");

		g_assert_nonnull(spec);
		/* as much in a cell as when it burned by the smelting table */
		g_assert_cmpfloat_with_epsilon(spec->fuel_heat, 12e9, 1.0);
		give(f, sun, 0, "helium3_cell", 2);
		g_assert_true(craft_block_entity_accepts(sun, 0, craft_item_registry_lookup(f->items, "helium3_cell")));
		g_assert_false(craft_block_entity_accepts(sun, 0, craft_item_registry_lookup(f->items, "coal")));
		solve(wire(f, "industrial_cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, sun, 0u, load, 0u, NULL);
		g_assert_cmpfloat(flows[1].given, >, 30000.0);
		g_assert_cmpuint(craft_inventory_get(craft_block_entity_get_inventory(sun), 0)->count, ==, 1);
		g_assert_cmpfloat(craft_power_device_offer(CRAFT_POWER_DEVICE(sun), 0, 0.05), >, 1e6);
		/* unloaded and loaded again it has all that is left of the cell it lit:
		 * eleven twelfths of it were cut off */
		{
			g_autoptr(GVariant) was = g_variant_ref_sink(craft_block_entity_save(sun));
			g_autoptr(CraftBlockEntity) back = unit(f, "fusion_reactor");
			g_autoptr(GVariant) now = NULL;
			gdouble a = 0.0;
			gdouble b = 0.0;

			craft_block_entity_load(back, was);
			now = g_variant_ref_sink(craft_block_entity_save(back));
			g_assert_true(g_variant_lookup(was, "heat-j", "d", &a));
			g_assert_true(g_variant_lookup(now, "heat-j", "d", &b));
			g_assert_cmpfloat(a, >, 1.1e10);
			g_assert_cmpfloat_with_epsilon(a, b, 1.0);
		}
	}

	/* a canister in slot 0 empties into the tank, the can to slot 1 */
	{
		g_autoptr(CraftBlockEntity) can_gen = unit(f, "small_generator");
		const CraftItemStack *out;

		give(f, can_gen, 0, "gasoline_canister", 1);
		craft_block_entity_tick(can_gen, NULL);
		saved = (g_variant_unref(saved), g_variant_ref_sink(craft_block_entity_save(can_gen)));
		g_assert_true(g_variant_lookup(saved, "fuel-mb", "u", &mb));
		g_assert_cmpuint(mb, ==, 1000);
		out = craft_inventory_get(craft_block_entity_get_inventory(can_gen), 1);
		g_assert_cmpuint(out->item, ==, craft_item_registry_lookup(f->items, "canister"));
		g_assert_true(craft_item_stack_is_empty(craft_inventory_get(craft_block_entity_get_inventory(can_gen), 0)));
	}
}

/* an inverter takes DC from a battery and gives AC a tick later, less its loss */
static void
test_inverter(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) bat = unit(f, "lithium_battery");
	g_autoptr(CraftBlockEntity) inv = unit(f, "inverter");
	g_autoptr(CraftBlockEntity) lamp = unit(f, "floodlight");
	CraftPowerFlow dc[2];
	CraftPowerFlow ac[2];
	CraftPowerReport r;
	guint i;

	(void)data;
	charge_full(bat);
	/* the battery at 48 V (its first setting); the inverter takes 10-60 V DC */
	g_assert_cmpfloat(craft_power_unit_get_setting(CRAFT_POWER_UNIT(bat)), ==, 48.0);
	g_assert_cmpfloat(craft_power_unit_get_setting(CRAFT_POWER_UNIT(inv)), ==, 240.0);

	for (i = 0; i < 4; i++)
	{
		solve(wire(f, "dc_wire"), 1, CRAFT_POWER_FAILURES_DAMAGE, dc, &r, bat, 0u, inv, 0u, NULL);
		solve(wire(f, "cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, ac, &r, inv, 1u, lamp, 0u, NULL);
	}
	g_assert_cmpfloat(r.voltage, ==, 240.0);
	g_assert_cmpint(ac[1].fault, ==, CRAFT_POWER_FAULT_NONE);
	g_assert_cmpfloat_with_epsilon(ac[1].given, 400.0, 1e-6);
	/* once steady it takes from DC what it gives on AC over its efficiency */
	g_assert_cmpfloat_with_epsilon(dc[1].given * 0.93, ac[0].taken, 1.0);

	/* its input side is DC only: on an AC wire it does nothing */
	{
		g_autoptr(CraftBlockEntity) gen = unit(f, "combustion_generator");

		g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(gen), g_intern_static_string("diesel"), 100, FALSE), ==, 100);
		solve(wire(f, "cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, dc, &r, gen, 0u, inv, 0u, NULL);
		g_assert_cmpint(dc[1].fault, ==, CRAFT_POWER_FAULT_WRONG_CURRENT);
	}
}

/* a big converter on a small load stores only about a tick of that load: cut its input and the load goes dark at once */
static void
test_store_follows_draw(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) bat = unit(f, "lead_acid_battery");
	g_autoptr(CraftBlockEntity) ctl = unit(f, "charge_controller");
	g_autoptr(CraftBlockEntity) lamp = unit(f, "led_lamp");
	g_autoptr(CraftBlockEntity) empty = unit(f, "lead_acid_battery");
	CraftPowerFlow in[2];
	CraftPowerFlow out[2];
	CraftPowerReport r;
	guint i;

	(void)data;
	charge_full(bat);
	/* a battery feeding the controller's input (48 V both), an LED lamp on its output */
	for (i = 0; i < 10; i++)
	{
		solve(wire(f, "dc_wire"), 1, CRAFT_POWER_FAILURES_DAMAGE, in, &r, bat, 0u, ctl, 0u, NULL);
		solve(wire(f, "dc_wire"), 1, CRAFT_POWER_FAILURES_DAMAGE, out, &r, ctl, 1u, lamp, 0u, NULL);
	}
	g_assert_cmpfloat_with_epsilon(out[1].given, 12.0, 1e-6);
	/* the input gone (an empty battery): within a few ticks the lamp is dark */
	for (i = 0; i < 4; i++)
	{
		solve(wire(f, "dc_wire"), 1, CRAFT_POWER_FAILURES_DAMAGE, in, &r, empty, 0u, ctl, 0u, NULL);
		solve(wire(f, "dc_wire"), 1, CRAFT_POWER_FAILURES_DAMAGE, out, &r, ctl, 1u, lamp, 0u, NULL);
	}
	g_assert_cmpfloat(out[1].given, <, 6.0);
}

/* a breaker trips after a second of being asked too much, and resets; a fuse blows for good; a switch */
static void
test_protection(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) gen = unit(f, "combustion_generator");
	g_autoptr(CraftBlockEntity) brk = unit(f, "breaker");
	g_autoptr(CraftBlockEntity) fuse = unit(f, "fuse");
	g_autoptr(CraftBlockEntity) sw = unit(f, "power_switch");
	g_autoptr(GPtrArray) lamps = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GArray) out = g_array_new(FALSE, FALSE, sizeof(CraftPowerNode));
	g_autofree CraftPowerFlow *fl = g_new0(CraftPowerFlow, 16);
	CraftPowerFlow in[2];
	CraftPowerReport r;
	CraftPowerNode n = { CRAFT_POWER_DEVICE(brk), 1, FALSE, 0.0, 0.0 };
	gchar *msg;
	guint i;

	(void)data;
	g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(gen), g_intern_static_string("diesel"), 4000, FALSE),
	                 ==, 4000);
	/* rate it 15 A (the fifth setting) */
	for (i = 0; i < 4; i++)
	{
		msg = craft_power_device_configure(CRAFT_POWER_DEVICE(brk));
		g_free(msg);
	}
	g_assert_cmpfloat(craft_power_unit_get_setting(CRAFT_POWER_UNIT(brk)), ==, 15.0);
	g_array_append_val(out, n);
	for (i = 0; i < 10; i++)
	{
		CraftBlockEntity *l = unit(f, "floodlight");

		g_ptr_array_add(lamps, l);
		n.device = CRAFT_POWER_DEVICE(l);
		n.port = 0;
		g_array_append_val(out, n);
	}
	/* 10 x 400 W = 4 kW is 16.7 A at 240 V */
	g_assert_true(craft_power_unit_is_on(CRAFT_POWER_UNIT(brk)));
	for (i = 0; i < 30 && craft_power_unit_is_on(CRAFT_POWER_UNIT(brk)); i++)
	{
		solve(wire(f, "cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, in, &r, gen, 0u, brk, 0u, NULL);
		craft_power_solve(wire(f, "cable"), 1, (const CraftPowerNode *)(gpointer)out->data, out->len, DT,
		                  CRAFT_POWER_FAILURES_DAMAGE, 2, fl, &r);
	}
	g_assert_false(craft_power_unit_is_on(CRAFT_POWER_UNIT(brk)));
	g_assert_cmpuint(i, >=, 19);   /* a second of it, not at once */
	/* tripped: it passes nothing */
	solve(wire(f, "cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, in, &r, gen, 0u, brk, 0u, NULL);
	craft_power_solve(wire(f, "cable"), 1, (const CraftPowerNode *)(gpointer)out->data, out->len, DT,
	                  CRAFT_POWER_FAILURES_DAMAGE, 2, fl, &r);
	g_assert_cmpfloat(fl[1].given, ==, 0.0);
	/* reset by hand */
	msg = craft_power_device_toggle(CRAFT_POWER_DEVICE(brk));
	g_assert_nonnull(strstr(msg, "on"));
	g_free(msg);
	g_assert_true(craft_power_unit_is_on(CRAFT_POWER_UNIT(brk)));

	/* a 10 A fuse (its third setting) blows at once, and stays blown */
	g_free(craft_power_device_configure(CRAFT_POWER_DEVICE(fuse)));
	g_free(craft_power_device_configure(CRAFT_POWER_DEVICE(fuse)));
	g_assert_cmpfloat(craft_power_unit_get_setting(CRAFT_POWER_UNIT(fuse)), ==, 10.0);
	g_array_index(out, CraftPowerNode, 0).device = CRAFT_POWER_DEVICE(fuse);
	for (i = 0; i < 3; i++)
	{
		solve(wire(f, "cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, in, &r, gen, 0u, fuse, 0u, NULL);
		craft_power_solve(wire(f, "cable"), 1, (const CraftPowerNode *)(gpointer)out->data, out->len, DT,
		                  CRAFT_POWER_FAILURES_DAMAGE, 2, fl, &r);
	}
	g_assert_false(craft_power_unit_is_on(CRAFT_POWER_UNIT(fuse)));
	msg = craft_power_device_toggle(CRAFT_POWER_DEVICE(fuse));
	g_assert_nonnull(strstr(msg, "blown"));
	g_free(msg);
	g_assert_false(craft_power_unit_is_on(CRAFT_POWER_UNIT(fuse)));

	/* a switch passes while on, and a computer may switch it */
	g_array_set_size(out, 2);
	g_array_index(out, CraftPowerNode, 0).device = CRAFT_POWER_DEVICE(sw);
	for (i = 0; i < 3; i++)
	{
		solve(wire(f, "cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, in, &r, gen, 0u, sw, 0u, NULL);
		craft_power_solve(wire(f, "cable"), 1, (const CraftPowerNode *)(gpointer)out->data, out->len, DT,
		                  CRAFT_POWER_FAILURES_DAMAGE, 2, fl, &r);
	}
	g_assert_cmpfloat_with_epsilon(fl[1].given, 400.0, 1e-6);
	craft_power_unit_set_on(CRAFT_POWER_UNIT(sw), FALSE);
	for (i = 0; i < 2; i++)
	{
		solve(wire(f, "cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, in, &r, gen, 0u, sw, 0u, NULL);
		craft_power_solve(wire(f, "cable"), 1, (const CraftPowerNode *)(gpointer)out->data, out->len, DT,
		                  CRAFT_POWER_FAILURES_DAMAGE, 2, fl, &r);
	}
	g_assert_cmpfloat(fl[1].given, ==, 0.0);
	msg = craft_power_device_toggle(CRAFT_POWER_DEVICE(sw));
	g_assert_nonnull(strstr(msg, "on"));
	g_free(msg);
	/* nothing to set on a switch with the wrench, or to toggle on a lamp */
	g_assert_null(craft_power_device_configure(CRAFT_POWER_DEVICE(sw)));
	g_assert_null(craft_power_device_toggle(CRAFT_POWER_DEVICE(g_ptr_array_index(lamps, 0))));
}

/* a geothermal generator gives its 8 kW only on a vent, with no fuel (0.31) */
static void
test_geothermal(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) gen = unit(f, "geothermal_generator");
	CraftPowerEnvironment off_vent = { 0.0, 0.0, TRUE, FALSE };
	CraftPowerEnvironment on_vent = { 0.0, 0.0, TRUE, TRUE };
	CraftPowerPort ports[8];

	(void)data;
	craft_power_unit_set_environment(CRAFT_POWER_UNIT(gen), &off_vent, 64, FALSE);
	g_assert_cmpfloat(craft_power_device_offer(CRAFT_POWER_DEVICE(gen), 0, DT), ==, 0.0);
	craft_power_unit_set_environment(CRAFT_POWER_UNIT(gen), &on_vent, 64, FALSE);
	g_assert_cmpfloat(craft_power_device_offer(CRAFT_POWER_DEVICE(gen), 0, DT), ==, 8000.0);
	g_assert_cmpuint(craft_power_device_get_ports(CRAFT_POWER_DEVICE(gen), ports), >=, 1);
	g_assert_cmpfloat(ports[0].voltage, ==, 480.0);
}

/* a wind turbine needs its tower and three blades, and grows with the wind; a meter counts */
static void
test_wind_daylight_meter(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) wind = unit(f, "wind_turbine");
	g_autoptr(CraftBlockEntity) day = unit(f, "daylight_sensor");
	g_autoptr(CraftBlockEntity) meter = unit(f, "power_meter");
	CraftPowerEnvironment calm = { 1.0, 2.0, FALSE, FALSE };
	CraftPowerEnvironment breeze = { 1.0, 7.0, FALSE, FALSE };
	CraftPowerEnvironment gale = { 1.0, 14.0, TRUE, FALSE };
	CraftPowerEnvironment storm = { 1.0, 30.0, TRUE, FALSE };
	gdouble a;
	gdouble b;

	(void)data;
	craft_power_unit_set_environment(CRAFT_POWER_UNIT(wind), &breeze, 12, TRUE);
	g_assert_cmpfloat(craft_power_device_offer(CRAFT_POWER_DEVICE(wind), 0, DT), ==, 0.0);   /* no blades */
	give(f, wind, 0, "turbine_blade", 3);
	g_assert_true(craft_block_entity_accepts(wind, 1, craft_item_registry_lookup(f->items, "turbine_blade")));
	g_assert_false(craft_block_entity_accepts(wind, 1, craft_item_registry_lookup(f->items, "coal")));
	a = craft_power_device_offer(CRAFT_POWER_DEVICE(wind), 0, DT);
	g_assert_cmpfloat(a, >, 0.0);
	craft_power_unit_set_environment(CRAFT_POWER_UNIT(wind), &breeze, 4, TRUE);
	g_assert_cmpfloat(craft_power_device_offer(CRAFT_POWER_DEVICE(wind), 0, DT), ==, 0.0);   /* tower too short */
	craft_power_unit_set_environment(CRAFT_POWER_UNIT(wind), &breeze, 40, TRUE);
	b = craft_power_device_offer(CRAFT_POWER_DEVICE(wind), 0, DT);
	g_assert_cmpfloat(b, >, a);                                                              /* higher is windier */
	craft_power_unit_set_environment(CRAFT_POWER_UNIT(wind), &calm, 12, TRUE);
	g_assert_cmpfloat(craft_power_device_offer(CRAFT_POWER_DEVICE(wind), 0, DT), ==, 0.0);   /* below cut-in */
	craft_power_unit_set_environment(CRAFT_POWER_UNIT(wind), &gale, 12, TRUE);
	g_assert_cmpfloat(craft_power_device_offer(CRAFT_POWER_DEVICE(wind), 0, DT), ==, 6000.0);
	craft_power_unit_set_environment(CRAFT_POWER_UNIT(wind), &storm, 12, TRUE);
	g_assert_cmpfloat(craft_power_device_offer(CRAFT_POWER_DEVICE(wind), 0, DT), ==, 0.0);   /* storm stop */

	/* a daylight switch closes at night */
	craft_power_unit_set_environment(CRAFT_POWER_UNIT(day), &breeze, 0, TRUE);
	g_assert_false(craft_power_unit_is_on(CRAFT_POWER_UNIT(day)));
	craft_power_unit_set_environment(CRAFT_POWER_UNIT(day), &gale, 0, TRUE);
	g_assert_true(craft_power_unit_is_on(CRAFT_POWER_UNIT(day)));

	/* a meter counts the watt-hours it passes */
	{
		g_autoptr(CraftBlockEntity) gen = unit(f, "combustion_generator");
		g_autoptr(CraftBlockEntity) lamp = unit(f, "floodlight");
		CraftPowerFlow fl[2];
		CraftPowerReport r;
		guint i;

		g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(gen), g_intern_static_string("diesel"), 4000, FALSE), ==, 4000);
		for (i = 0; i < 72; i++)
		{
			solve(wire(f, "cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, fl, &r, gen, 0u, meter, 0u, NULL);
			solve(wire(f, "cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, fl, &r, meter, 1u, lamp, 0u, NULL);
		}
		/* 400 W for 71 ticks of 50 ms (the first fills its store) is about 0.39 Wh */
		g_assert_cmpfloat(craft_power_unit_get_metered(CRAFT_POWER_UNIT(meter)), >, 0.38);
		g_assert_cmpfloat(craft_power_unit_get_metered(CRAFT_POWER_UNIT(meter)), <, 0.41);
	}
}

/* a device keeps its state through a save, and bad numbers from disk are cleaned */
static void
test_save_load(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) bat = unit(f, "lead_acid_battery");
	g_autoptr(CraftBlockEntity) copy = unit(f, "lead_acid_battery");
	g_autoptr(CraftBlockEntity) gen = unit(f, "combustion_generator");
	g_autoptr(GVariant) saved = NULL;
	g_autoptr(GVariant) evil = NULL;
	GVariantDict d;
	guint mb = 0;

	(void)data;
	charge_full(bat);
	g_free(craft_power_device_configure(CRAFT_POWER_DEVICE(bat)));
	saved = g_variant_ref_sink(craft_block_entity_save(bat));
	craft_block_entity_load(copy, saved);
	g_assert_cmpfloat(craft_power_unit_get_setting(CRAFT_POWER_UNIT(copy)), ==, 24.0);
	g_assert_cmpfloat_with_epsilon(craft_power_unit_get_charge(CRAFT_POWER_UNIT(copy)), 1.0, 1e-9);

	g_variant_dict_init(&d, NULL);
	g_variant_dict_insert(&d, "setting", "u", 99u);
	g_variant_dict_insert(&d, "charge-j", "d", -5.0);
	g_variant_dict_insert(&d, "fuel", "s", "lava");
	g_variant_dict_insert(&d, "fuel-mb", "u", 1000000u);
	g_variant_dict_insert(&d, "heat-j", "d", NAN);
	evil = g_variant_ref_sink(g_variant_dict_end(&d));
	craft_block_entity_load(copy, evil);
	g_assert_cmpfloat(craft_power_unit_get_charge(CRAFT_POWER_UNIT(copy)), ==, 0.0);
	g_assert_cmpfloat(craft_power_unit_get_setting(CRAFT_POWER_UNIT(copy)), ==, 48.0);   /* 99 % 3 = 0 */
	craft_block_entity_load(gen, evil);
	g_clear_pointer(&saved, g_variant_unref);
	saved = g_variant_ref_sink(craft_block_entity_save(gen));
	g_assert_true(g_variant_lookup(saved, "fuel-mb", "u", &mb));
	g_assert_cmpuint(mb, ==, 0);   /* lava is no fuel of its */

	/* the window shows what it does */
	{
		g_autoptr(GVariant) props = g_variant_ref_sink(craft_block_entity_describe(bat));
		g_autofree gchar *text = g_variant_print(props, FALSE);

		g_assert_nonnull(strstr(text, "Wh at 24 V"));
	}
}


/* what no wire touches says so, and what it wants instead: a lamp is fed, a
 * generator feeds, a breaker sits between, a turbine stands on its tower; a
 * work light has its own battery and wants nothing (0.97) */
static void
test_says_how_to_wire(
	Fixture       *f,
	gconstpointer  data
){
	static const struct { const gchar *block; const gchar *says; } devices[] = {
		{ "combustion_generator", "from it to what it is to feed" },
		{ "solar_panel", "from it to what it is to feed" },
		{ "lead_acid_battery", "from it to what it is to feed" },
		{ "incandescent_lamp", "to it from a generator or a battery" },
		{ "breaker", "at its back and one at its front" },
		{ "wind_turbine", "Stand it on its tower" },
		{ "work_light", NULL },
	};
	guint i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(devices); i++)
	{
		g_autoptr(CraftBlockEntity) e = unit(f, devices[i].block);
		g_autoptr(GVariant) props = NULL;
		g_autofree gchar *text = NULL;
		CraftPowerFlow none;

		memset(&none, 0, sizeof(none));
		none.fault = CRAFT_POWER_FAULT_UNCONNECTED;
		craft_power_device_settle(CRAFT_POWER_DEVICE(e), 0, &none, 0.05);
		props = g_variant_ref_sink(craft_block_entity_describe(e));
		text = g_variant_print(props, FALSE);
		if (devices[i].says != NULL)
		{
			g_assert_nonnull(strstr(text, "Fault: not connected"));
			g_assert_nonnull(strstr(text, devices[i].says));
		}
		else
			g_assert_null(strstr(text, "wire"));
	}
}

/* what a machine that stands still says of its power (0.97) */
static void
test_trouble(
	Fixture       *f,
	gconstpointer  data
){
	const CraftPowerSpec *bench = craft_power_table_get_spec(f->table, "machining_bench");
	const CraftPowerSpec *etcher = craft_power_table_get_spec(f->table, "chip_etcher");
	g_autofree gchar *fine = craft_power_trouble(bench, CRAFT_POWER_FAULT_NONE, 240.0);
	g_autofree gchar *alone = craft_power_trouble(bench, CRAFT_POWER_FAULT_UNCONNECTED, 0.0);
	g_autofree gchar *weak = craft_power_trouble(etcher, CRAFT_POWER_FAULT_UNDERVOLTAGE, 240.0);
	g_autofree gchar *burnt = craft_power_trouble(bench, CRAFT_POWER_FAULT_BURNT, 240.0);
	g_autofree gchar *full = craft_power_trouble(bench, CRAFT_POWER_FAULT_OVERLOAD, 240.0);

	(void)data;
	g_assert_null(fine);
	g_assert_cmpstr(alone, ==, "no power: it takes 1.5 kW of AC, 200 to 250 V, by wire from a generator");
	g_assert_cmpstr(weak, ==, "voltage too low: 240 V, and it takes 440 to 520; a transformer goes between");
	g_assert_cmpstr(burnt, ==, "no power: burnt out");
	/* (it still works: nobody is told that it does not) */
	g_assert_null(strstr(full, "no power"));
}

/* ── hostile devices, saves and tables ───────────────────────────────── */

typedef struct _HostileDevice
{
	GObject parent_instance;
	gdouble voltage;
	gdouble offer;
	CraftPowerFlow flow;
} HostileDevice;

typedef struct
{
	GObjectClass parent_class;
} HostileDeviceClass;

static void hostile_device_iface_init (CraftPowerDeviceInterface *iface);

static GType hostile_device_get_type (void);
G_DEFINE_TYPE_WITH_CODE(HostileDevice, hostile_device, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, hostile_device_iface_init))

static void hostile_device_class_init (HostileDeviceClass *klass) { (void)klass; }
static void hostile_device_init (HostileDevice *self) { (void)self; }

static guint
hostile_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	HostileDevice *self = (HostileDevice *)dev;

	memset(ports, 0, sizeof(CraftPowerPort) * 2);
	ports[0].role = CRAFT_POWER_ROLE_SOURCE;
	ports[0].current = CRAFT_POWER_AC;
	ports[0].voltage = self->voltage;
	ports[0].min_voltage = 0.0;
	ports[0].max_voltage = 1e9;
	ports[0].faces = CRAFT_POWER_FACES_ALL;
	return 1;
}

static gdouble
hostile_offer(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	(void)port;
	(void)dt;
	return ((HostileDevice *)dev)->offer;
}

static void
hostile_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	(void)port;
	(void)dt;
	((HostileDevice *)dev)->flow = *flow;
}

static void
hostile_device_iface_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = hostile_ports;
	iface->offer = hostile_offer;
	iface->settle = hostile_settle;
}

/*
 * a device that reports a NaN voltage and offers infinity or 1e308 W must
 * not turn the network's numbers into NaN: the lamp still gets what the
 * real generator gives, and everything the solver reports is finite
 */
static void
test_hostile_device(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) gen = unit(f, "combustion_generator");
	g_autoptr(CraftBlockEntity) lamp = unit(f, "floodlight");
	HostileDevice *nan_dev = g_object_new(hostile_device_get_type(), NULL);
	HostileDevice *big_a = g_object_new(hostile_device_get_type(), NULL);
	HostileDevice *big_b = g_object_new(hostile_device_get_type(), NULL);
	CraftPowerFlow flows[5];
	CraftPowerReport r;
	guint i;

	(void)data;
	nan_dev->voltage = NAN;
	nan_dev->offer = INFINITY;
	big_a->voltage = 0.0;
	big_a->offer = 1e308;
	big_b->voltage = 0.0;
	big_b->offer = 1e308;
	g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(gen), g_intern_static_string("diesel"), 1000, FALSE), ==, 1000);

	solve(wire(f, "cable"), 3, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, gen, 0u, lamp, 0u, nan_dev, 0u, big_a, 0u, big_b, 0u,
	      NULL);
	g_assert_true(isfinite(r.voltage));
	g_assert_true(isfinite(r.supply));
	g_assert_true(isfinite(r.delivered));
	g_assert_true(isfinite(r.loss));
	g_assert_true(isfinite(r.current));
	g_assert_cmpfloat(r.voltage, ==, 240.0);
	for (i = 0; i < 5; i++)
	{
		g_assert_true(isfinite(flows[i].given));
		g_assert_true(isfinite(flows[i].taken));
		g_assert_true(isfinite(flows[i].asked));
	}
	g_assert_cmpfloat_with_epsilon(flows[1].given, 400.0, 1e-6);

	/* a NaN step does not become the arithmetic of a battery either */
	{
		g_autoptr(CraftBlockEntity) bat = unit(f, "lead_acid_battery");
		g_autoptr(CraftBlockEntity) dc_lamp = unit(f, "led_lamp");

		craft_power_solve(wire(f, "dc_wire"), 1, (const CraftPowerNode []){ { CRAFT_POWER_DEVICE(bat), 0, FALSE, 0.0, 0.0 },
		                  { CRAFT_POWER_DEVICE(dc_lamp), 0, FALSE, 0.0, 0.0 } }, 2, NAN, CRAFT_POWER_FAILURES_DAMAGE, 1, flows, &r);
		g_assert_true(isfinite(craft_power_unit_get_charge(CRAFT_POWER_UNIT(bat))));
	}

	g_object_unref(nan_dev);
	g_object_unref(big_a);
	g_object_unref(big_b);
}

/*
 * the electric furnace checks its output slot again when it finishes: an
 * input swapped (or an output loaded from a save) since the power was
 * solved does not get its output overwritten, and a stack never passes 64
 */
static void
test_furnace_output(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) gen = unit(f, "combustion_generator");
	g_autoptr(CraftBlockEntity) furnace = unit(f, "electric_furnace");
	g_autoptr(GVariant) saved = NULL;
	g_autoptr(GVariant) state = NULL;
	CraftInventory *inv = craft_block_entity_get_inventory(furnace);
	CraftPowerFlow flows[2];
	CraftPowerReport r;
	GVariantDict d;
	guint16 iron = craft_item_registry_lookup(f->items, "iron_ingot");
	guint16 glass = craft_item_registry_lookup(f->items, "glass");

	(void)data;
	g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(gen), g_intern_static_string("diesel"), 1000, FALSE), ==, 1000);
	/* nearly done, so one more tick finishes it */
	saved = g_variant_ref_sink(craft_block_entity_save(furnace));
	g_variant_dict_init(&d, saved);
	g_variant_dict_insert(&d, "progress", "d", 0.999);
	state = g_variant_ref_sink(g_variant_dict_end(&d));
	craft_block_entity_load(furnace, state);

	/* the power is solved with an empty output slot... */
	give(f, furnace, 0, "sand", 2);
	solve(wire(f, "cable"), 1, CRAFT_POWER_FAILURES_DAMAGE, flows, &r, gen, 0u, furnace, 0u, NULL);
	g_assert_cmpfloat(flows[1].given, >, 0.0);
	/* ... then something else stands in it (a save, a swapped input) */
	give(f, furnace, 1, "iron_ingot", 5);
	craft_block_entity_tick(furnace, NULL);
	g_assert_cmpuint(craft_inventory_get(inv, 1)->item, ==, iron);
	g_assert_cmpuint(craft_inventory_get(inv, 1)->count, ==, 5);
	g_assert_cmpuint(craft_inventory_get(inv, 0)->count, ==, 2);

	/* a full stack of the result is not grown past 64 (or wrapped) either */
	give(f, furnace, 1, "glass", 64);
	craft_block_entity_tick(furnace, NULL);
	g_assert_cmpuint(craft_inventory_get(inv, 1)->item, ==, glass);
	g_assert_cmpuint(craft_inventory_get(inv, 1)->count, ==, 64);
	g_assert_cmpuint(craft_inventory_get(inv, 0)->count, ==, 2);

	/* and with room it does finish */
	give(f, furnace, 1, "glass", 10);
	craft_block_entity_tick(furnace, NULL);
	g_assert_cmpuint(craft_inventory_get(inv, 1)->count, ==, 11);
	g_assert_cmpuint(craft_inventory_get(inv, 0)->count, ==, 1);
}

/* a fuel that is no string in power.yaml is not a fuel */
static void
test_table_bad_fuel(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *dir = g_dir_make_tmp("craft-power-XXXXXX", NULL);
	g_autofree gchar *path = NULL;
	g_autoptr(CraftPowerTable) table = NULL;
	g_autoptr(GError) error = NULL;
	const CraftPowerSpec *spec;

	(void)f;
	(void)data;
	g_assert_nonnull(dir);
	write_tmp(dir, "power.yaml",
	          "wires:\n  - { block: cable, current: ac }\n"
	          "devices:\n  - { block: small_generator, kind: generator, current: ac, voltage: 240, watts: 2000,\n"
	          "      fuels: [gasoline, { a: b }, \"\"] }\n", &path);
	table = craft_power_table_load(path, &error);
	g_assert_no_error(error);
	g_assert_nonnull(table);
	spec = craft_power_table_get_spec(table, "small_generator");
	g_assert_nonnull(spec);
	g_assert_cmpuint(spec->fuels->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(spec->fuels, 0), ==, "gasoline");
	g_remove(path);
	g_rmdir(dir);
}

/* a hand-edited legacy "burn" of 4 billion ticks is a bounded amount of heat, not a bottomless tank */
static void
test_legacy_burn_bounded(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) gen = unit(f, "combustion_generator");
	g_autoptr(GVariant) state = NULL;
	g_autoptr(GVariant) saved = NULL;
	GVariantDict d;
	gdouble heat = -1.0;

	(void)data;
	g_variant_dict_init(&d, NULL);
	g_variant_dict_insert(&d, "burn", "u", 4000000000u);
	state = g_variant_ref_sink(g_variant_dict_end(&d));
	craft_block_entity_load(gen, state);
	saved = g_variant_ref_sink(craft_block_entity_save(gen));
	g_assert_true(g_variant_lookup(saved, "heat-j", "d", &heat));
	g_assert_true(isfinite(heat));
	g_assert_cmpfloat(heat, <=, 1e9);
	g_assert_cmpfloat(heat, >, 0.0);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/power/table", Fixture, NULL, setup, test_table, teardown);
	g_test_add("/power/battery-lights-lamps", Fixture, NULL, setup, test_battery_lights_lamps, teardown);
	g_test_add("/power/brownout", Fixture, NULL, setup, test_brownout, teardown);
	g_test_add("/power/solar-follows", Fixture, NULL, setup, test_solar_follows, teardown);
	g_test_add("/power/faults", Fixture, NULL, setup, test_faults, teardown);
	g_test_add("/power/overload-and-loss", Fixture, NULL, setup, test_overload_and_loss, teardown);
	g_test_add("/power/generator-fuel-and-charging", Fixture, NULL, setup, test_generator_fuel_and_charging, teardown);
	g_test_add("/power/inverter", Fixture, NULL, setup, test_inverter, teardown);
	g_test_add("/power/protection", Fixture, NULL, setup, test_protection, teardown);
	g_test_add("/power/store-follows-draw", Fixture, NULL, setup, test_store_follows_draw, teardown);
	g_test_add("/power/wind-daylight-meter", Fixture, NULL, setup, test_wind_daylight_meter, teardown);
	g_test_add("/power/geothermal", Fixture, NULL, setup, test_geothermal, teardown);
	g_test_add("/power/save-load", Fixture, NULL, setup, test_save_load, teardown);
	g_test_add("/power/says-how-to-wire", Fixture, NULL, setup, test_says_how_to_wire, teardown);
	g_test_add("/power/trouble", Fixture, NULL, setup, test_trouble, teardown);
	g_test_add("/power/hostile-device", Fixture, NULL, setup, test_hostile_device, teardown);
	g_test_add("/power/furnace-output", Fixture, NULL, setup, test_furnace_output, teardown);
	g_test_add("/power/legacy-burn-bounded", Fixture, NULL, setup, test_legacy_burn_bounded, teardown);
	g_test_add("/power/table-bad-fuel", Fixture, NULL, setup, test_table_bad_fuel, teardown);
	return g_test_run();
}
