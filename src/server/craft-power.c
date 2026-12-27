/* craft-power.c - electricity: the device interface, data/power.yaml and
 * the network solver
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A network is a run of touching conductor blocks of one wire kind and
 * the device ports that touch it (craft-power-grid.c finds them in a
 * region).  craft_power_solve() settles one network for one tick:
 *
 *   1. Voltage: every source and storage port sets one (generators,
 *      panels, batteries, a converter's output).  They must agree within
 *      5 %; a network without one is dead, one whose setters disagree is a
 *      conflict (dead too), one above its wire's insulation is a fault.
 *   2. Each port is checked against it: the wrong current (AC on a DC
 *      port), a voltage under the load's range (it does not run) or over
 *      110 % of it (it burns, when the failure mode says so).
 *   3. Loads say what they want, sources and batteries what they can give.
 *      The line loss is I^2 R with the current the transfer needs and half
 *      the wire's length (the average distance a watt travels).
 *   4. Sources serve the loads and the loss first (each in proportion to
 *      what it offered: they follow the load and burn only that much
 *      fuel), batteries make up a shortfall, and what sources have left
 *      charges the batteries.  When even that is short, every load gets
 *      the same fraction (a brownout).
 *   5. A current over the wire's ampacity: in the forgiving mode the
 *      transfer is held to the ampacity (a brownout); otherwise the report
 *      says so and the grid heats the wire (craft-power-grid.c).
 *
 * Converters (and breakers, switches, meters) join two networks: their
 * input is a load on one and their output a source on the other, with a
 * one-tick store between, so every network is solved on its own and the
 * order never matters.
 */

#include "librecraft.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

/* ── the interface ───────────────────────────────────────────────────── */

/*
 * Fix: CWE-190 / CWE-682 - a device (or a hand-edited save feeding one)
 * must not push infinity or an absurd magnitude into the solver: two
 * offers of 1e308 add up to infinity and the shares become NaN, which
 * then poisons every battery and fuel store on the network.  A watt count
 * above this (a terawatt) is clamped.
 */
#define MAX_WATTS (1e12)

G_DEFINE_INTERFACE(CraftPowerDevice, craft_power_device, G_TYPE_OBJECT)

static void
craft_power_device_default_init(
	CraftPowerDeviceInterface *iface
){
	(void)iface;
}

/**
 * craft_power_device_get_ports:
 * @self: a device
 * @ports: (out caller-allocates) (array fixed-size=2): its ports
 *
 * Returns: how many ports it has (0, 1 or 2)
 */
guint
craft_power_device_get_ports(
	CraftPowerDevice *self,
	CraftPowerPort   *ports
){
	CraftPowerDeviceInterface *iface;

	g_return_val_if_fail(CRAFT_IS_POWER_DEVICE(self), 0);
	g_return_val_if_fail(ports != NULL, 0);
	iface = CRAFT_POWER_DEVICE_GET_IFACE(self);
	return (iface->get_ports != NULL) ? MIN(iface->get_ports(self, ports), 2u) : 0;
}

/**
 * craft_power_device_offer:
 * @self: a device
 * @port: the port
 * @dt: seconds in the tick
 *
 * Returns: watts the port can give this tick
 */
gdouble
craft_power_device_offer(
	CraftPowerDevice *self,
	guint             port,
	gdouble           dt
){
	CraftPowerDeviceInterface *iface;
	gdouble w;

	g_return_val_if_fail(CRAFT_IS_POWER_DEVICE(self), 0.0);
	iface = CRAFT_POWER_DEVICE_GET_IFACE(self);
	w = (iface->offer != NULL) ? iface->offer(self, port, dt) : 0.0;
	return (isfinite(w) && w > 0.0) ? MIN(w, MAX_WATTS) : 0.0;
}

/**
 * craft_power_device_want:
 * @self: a device
 * @port: the port
 * @dt: seconds in the tick
 *
 * Returns: watts the port would take this tick
 */
gdouble
craft_power_device_want(
	CraftPowerDevice *self,
	guint             port,
	gdouble           dt
){
	CraftPowerDeviceInterface *iface;
	gdouble w;

	g_return_val_if_fail(CRAFT_IS_POWER_DEVICE(self), 0.0);
	iface = CRAFT_POWER_DEVICE_GET_IFACE(self);
	w = (iface->want != NULL) ? iface->want(self, port, dt) : 0.0;
	return (isfinite(w) && w > 0.0) ? MIN(w, MAX_WATTS) : 0.0;
}

/**
 * craft_power_device_could:
 * @self: a device
 * @port: a source port of it
 * @dt: seconds per tick
 *
 * What it could give if it were asked, for a load that chooses between its
 * wires (0.97).  An idle breaker or converter offers the little in its
 * store, and an idle substation nothing, whatever stands behind them.
 *
 * Returns: watts; what it offers where the device knows no better
 */
gdouble
craft_power_device_could(
	CraftPowerDevice *self,
	guint             port,
	gdouble           dt
){
	CraftPowerDeviceInterface *iface;
	gdouble w;

	g_return_val_if_fail(CRAFT_IS_POWER_DEVICE(self), 0.0);
	iface = CRAFT_POWER_DEVICE_GET_IFACE(self);
	if (iface->could == NULL)
		return craft_power_device_offer(self, port, dt);
	w = iface->could(self, port, dt);
	return (isfinite(w) && w > 0.0) ? MIN(w, MAX_WATTS) : 0.0;
}

/**
 * craft_power_device_settle:
 * @self: a device
 * @port: the port
 * @flow: what the solver settled for it
 * @dt: seconds in the tick
 *
 * Tells a port what it got and gave this tick.
 */
void
craft_power_device_settle(
	CraftPowerDevice     *self,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	CraftPowerDeviceInterface *iface;

	g_return_if_fail(CRAFT_IS_POWER_DEVICE(self));
	g_return_if_fail(flow != NULL);
	iface = CRAFT_POWER_DEVICE_GET_IFACE(self);
	if (iface->settle != NULL)
		iface->settle(self, port, flow, dt);
}

/**
 * craft_power_device_configure:
 * @self: a device
 *
 * A wrench's use: cycles its setting (a voltage, a breaker's rating).
 *
 * Returns: (transfer full) (nullable): a line for the player, %NULL when
 *   it has nothing to set
 */
gchar *
craft_power_device_configure(
	CraftPowerDevice *self
){
	CraftPowerDeviceInterface *iface;

	g_return_val_if_fail(CRAFT_IS_POWER_DEVICE(self), NULL);
	iface = CRAFT_POWER_DEVICE_GET_IFACE(self);
	return (iface->configure != NULL) ? iface->configure(self) : NULL;
}

/**
 * craft_power_device_toggle:
 * @self: a device
 *
 * An empty hand's use: switches a switch, resets a tripped breaker.
 *
 * Returns: (transfer full) (nullable): a line for the player, %NULL when
 *   it has nothing to switch
 */
gchar *
craft_power_device_toggle(
	CraftPowerDevice *self
){
	CraftPowerDeviceInterface *iface;

	g_return_val_if_fail(CRAFT_IS_POWER_DEVICE(self), NULL);
	iface = CRAFT_POWER_DEVICE_GET_IFACE(self);
	return (iface->toggle != NULL) ? iface->toggle(self) : NULL;
}

/**
 * craft_power_fault_to_string:
 * @fault: a fault
 *
 * Returns: (transfer none): what players read for it
 */
const gchar *
craft_power_fault_to_string(
	CraftPowerFault fault
){
	switch (fault)
	{
	case CRAFT_POWER_FAULT_NONE: return "ok";
	case CRAFT_POWER_FAULT_UNCONNECTED: return "not connected";
	case CRAFT_POWER_FAULT_NO_VOLTAGE: return "no power";
	case CRAFT_POWER_FAULT_WRONG_CURRENT: return "wrong current (AC/DC)";
	case CRAFT_POWER_FAULT_UNDERVOLTAGE: return "voltage too low";
	case CRAFT_POWER_FAULT_OVERVOLTAGE: return "voltage too high";
	case CRAFT_POWER_FAULT_CONFLICT: return "sources disagree on voltage";
	case CRAFT_POWER_FAULT_OVERLOAD: return "wire overloaded";
	case CRAFT_POWER_FAULT_INSULATION: return "voltage over the wire's rating";
	case CRAFT_POWER_FAULT_TRIPPED: return "tripped";
	case CRAFT_POWER_FAULT_BURNT: return "burnt out";
	default: return "?";
	}
}

/**
 * craft_power_trouble: (skip)
 * @spec: what the device takes
 * @fault: what is wrong at its port
 * @volts: the voltage there
 *
 * What a player reads in the window of a machine that stands still, and what
 * to do about it (0.97): "Making 4 silicon wafers" was all an unconnected
 * bench had to say.
 *
 * Returns: (transfer full) (nullable): a line, %NULL when nothing is wrong
 */
gchar *
craft_power_trouble(
	const CraftPowerSpec *spec,
	CraftPowerFault       fault,
	gdouble               volts
){
	const gchar *kind = (spec->current == CRAFT_POWER_DC) ? "DC" : "AC";
	g_autofree gchar *watts = (spec->watts >= 1000.0) ? g_strdup_printf("%g kW", spec->watts / 1000.0) : g_strdup_printf("%g W", spec->watts);

	switch (fault)
	{
	case CRAFT_POWER_FAULT_NONE:
		return NULL;
	case CRAFT_POWER_FAULT_UNCONNECTED:
	case CRAFT_POWER_FAULT_NO_VOLTAGE:
		return g_strdup_printf("no power: it takes %s of %s, %.0f to %.0f V, by wire from a generator", watts, kind, spec->min_voltage, spec->max_voltage);
	case CRAFT_POWER_FAULT_UNDERVOLTAGE:
	case CRAFT_POWER_FAULT_OVERVOLTAGE:
		return g_strdup_printf("%s: %.0f V, and it takes %.0f to %.0f; a transformer goes between", craft_power_fault_to_string(fault), volts,
		                       spec->min_voltage, spec->max_voltage);
	case CRAFT_POWER_FAULT_OVERLOAD:
		/* (it works all the same, until then) */
		return g_strdup("the wire carries more than it bears and will melt: thicker wire, or less on it");
	default:
		return g_strdup_printf("no power: %s", craft_power_fault_to_string(fault));
	}
}

/**
 * craft_power_failures_from_string:
 * @text: forgiving, damage or harsh
 * @out: (out): the mode
 *
 * Returns: whether @text named one
 */
gboolean
craft_power_failures_from_string(
	const gchar        *text,
	CraftPowerFailures *out
){
	g_return_val_if_fail(out != NULL, FALSE);

	if (g_strcmp0(text, "forgiving") == 0)
		*out = CRAFT_POWER_FAILURES_FORGIVING;
	else if (g_strcmp0(text, "damage") == 0)
		*out = CRAFT_POWER_FAILURES_DAMAGE;
	else if (g_strcmp0(text, "harsh") == 0)
		*out = CRAFT_POWER_FAILURES_HARSH;
	else
		return FALSE;
	return TRUE;
}

/* ── the table ───────────────────────────────────────────────────────── */

struct _CraftPowerTable
{
	GObject     parent_instance;

	GArray     *wires;    /* (element-type CraftPowerWire) */
	GPtrArray  *specs;    /* (element-type CraftPowerSpec) owned */
	GHashTable *wire_of;  /* interned block → index + 1 */
	GHashTable *spec_of;  /* interned block → CraftPowerSpec (unowned) */
};

G_DEFINE_FINAL_TYPE(CraftPowerTable, craft_power_table, G_TYPE_OBJECT)

static void
spec_free(
	gpointer data
){
	CraftPowerSpec *s = data;

	g_free(s->label);
	g_clear_pointer(&s->settings, g_array_unref);
	g_clear_pointer(&s->in_settings, g_array_unref);
	g_clear_pointer(&s->fuels, g_ptr_array_unref);
	g_free(s);
}

static void
craft_power_table_finalize(
	GObject *object
){
	CraftPowerTable *self = CRAFT_POWER_TABLE(object);
	guint i;

	for (i = 0; i < self->wires->len; i++)
		g_free(g_array_index(self->wires, CraftPowerWire, i).label);
	g_array_unref(self->wires);
	g_ptr_array_unref(self->specs);
	g_hash_table_unref(self->wire_of);
	g_hash_table_unref(self->spec_of);
	G_OBJECT_CLASS(craft_power_table_parent_class)->finalize(object);
}

static void
craft_power_table_class_init(
	CraftPowerTableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_power_table_finalize;
}

static void
craft_power_table_init(
	CraftPowerTable *self
){
	self->wires = g_array_new(FALSE, TRUE, sizeof(CraftPowerWire));
	self->specs = g_ptr_array_new_with_free_func(spec_free);
	self->wire_of = g_hash_table_new(g_direct_hash, g_direct_equal);
	self->spec_of = g_hash_table_new(g_direct_hash, g_direct_equal);
}

/* a number member (an int or a float scalar), clamped; @fallback without it */
static gdouble
num(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback,
	gdouble      lo,
	gdouble      hi
){
	YamlNode *n;
	const gchar *text;
	gchar *end = NULL;
	gdouble v;

	if (!yaml_mapping_has_member(m, key))
		return fallback;
	n = yaml_mapping_get_member(m, key);
	text = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(n) : NULL;
	if (text == NULL)
		return fallback;
	v = g_ascii_strtod(text, &end);
	if (end == text || !isfinite(v))
		return fallback;
	return CLAMP(v, lo, hi);
}

static gboolean
current_of(
	const gchar       *text,
	CraftPowerCurrent *out
){
	if (g_strcmp0(text, "ac") == 0)
		*out = CRAFT_POWER_AC;
	else if (g_strcmp0(text, "dc") == 0)
		*out = CRAFT_POWER_DC;
	else if (g_strcmp0(text, "any") == 0)
		*out = CRAFT_POWER_ANY;
	else
		return FALSE;
	return TRUE;
}

/* a sequence member of numbers as a GArray of gdouble (NULL without one) */
static GArray *
numbers(
	YamlMapping *m,
	const gchar *key,
	gdouble      lo,
	gdouble      hi
){
	YamlSequence *seq;
	GArray *out;
	guint i;

	if (!yaml_mapping_has_member(m, key))
		return NULL;
	seq = yaml_mapping_get_sequence_member(m, key);
	if (seq == NULL || yaml_sequence_get_length(seq) == 0)
		return NULL;
	out = g_array_new(FALSE, FALSE, sizeof(gdouble));
	for (i = 0; i < yaml_sequence_get_length(seq) && i < 16; i++)
	{
		YamlNode *n = yaml_sequence_get_element(seq, i);
		const gchar *text = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(n) : NULL;
		gdouble v = (text != NULL) ? g_ascii_strtod(text, NULL) : 0.0;

		if (isfinite(v) && v >= lo && v <= hi)
			g_array_append_val(out, v);
	}
	if (out->len == 0)
		g_clear_pointer(&out, g_array_unref);
	return out;
}

static const struct
{
	const gchar    *name;
	CraftPowerKind  kind;
} kinds[] = {
	{ "generator", CRAFT_POWER_KIND_GENERATOR },
	{ "solar", CRAFT_POWER_KIND_SOLAR },
	{ "wind", CRAFT_POWER_KIND_WIND },
	{ "battery", CRAFT_POWER_KIND_BATTERY },
	{ "converter", CRAFT_POWER_KIND_CONVERTER },
	{ "breaker", CRAFT_POWER_KIND_BREAKER },
	{ "fuse", CRAFT_POWER_KIND_FUSE },
	{ "switch", CRAFT_POWER_KIND_SWITCH },
	{ "daylight", CRAFT_POWER_KIND_DAYLIGHT },
	{ "meter", CRAFT_POWER_KIND_METER },
	{ "lamp", CRAFT_POWER_KIND_LAMP },
	{ "furnace", CRAFT_POWER_KIND_FURNACE },
	{ "pump", CRAFT_POWER_KIND_PUMP },
	{ "machine", CRAFT_POWER_KIND_MACHINE },
	{ "geothermal", CRAFT_POWER_KIND_GEOTHERMAL },
	{ "work_light", CRAFT_POWER_KIND_WORK_LIGHT },
	{ "crafter", CRAFT_POWER_KIND_CRAFTER },
};

/* reads one device; FALSE with @error when it is wrong */
static gboolean
read_spec(
	CraftPowerTable  *self,
	YamlMapping      *m,
	const gchar      *path,
	GError          **error
){
	CraftPowerSpec *s;
	const gchar *block = yaml_mapping_has_member(m, "block") ? yaml_mapping_get_string_member(m, "block") : NULL;
	const gchar *kind = yaml_mapping_has_member(m, "kind") ? yaml_mapping_get_string_member(m, "kind") : NULL;
	const gchar *cur = yaml_mapping_has_member(m, "current") ? yaml_mapping_get_string_member(m, "current") : NULL;
	guint i;
	gboolean found = FALSE;

	if (block == NULL || kind == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: a device needs a block and a kind", path);
		return FALSE;
	}
	if (g_hash_table_contains(self->spec_of, g_intern_string(block)))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s is listed twice", path, block);
		return FALSE;
	}
	s = g_new0(CraftPowerSpec, 1);
	g_ptr_array_add(self->specs, s);
	s->block = g_intern_string(block);
	s->label = g_strdup(yaml_mapping_has_member(m, "label") ? yaml_mapping_get_string_member(m, "label") : block);
	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
	{
		if (g_strcmp0(kind, kinds[i].name) == 0)
		{
			s->kind = kinds[i].kind;
			found = TRUE;
		}
	}
	if (!found)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s: unknown kind %s", path, block, kind);
		return FALSE;
	}
	s->current = CRAFT_POWER_AC;
	if (cur != NULL && !current_of(cur, &s->current))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s: current must be ac, dc or any", path, block);
		return FALSE;
	}
	s->in_current = s->current;
	s->voltage = num(m, "voltage", 0.0, 0.0, 1e6);
	s->min_voltage = num(m, "min", 0.0, 0.0, 1e6);
	s->max_voltage = num(m, "max", 1e6, 0.0, 1e6);
	s->watts = num(m, "watts", 0.0, 0.0, 1e9);
	s->efficiency = num(m, "efficiency", 1.0, 0.01, 1.0);
	s->capacity = num(m, "capacity", 0.0, 0.0, 1e9) * 3600.0;  /* Wh → J */
	s->solid_fuel = yaml_mapping_has_member(m, "solid-fuel") && yaml_mapping_get_boolean_member(m, "solid-fuel");
	s->fuel_item = yaml_mapping_has_member(m, "fuel-item") ? g_strdup(yaml_mapping_get_string_member(m, "fuel-item")) : NULL;
	s->fuel_heat = num(m, "fuel-mj", 1.0, 0.001, 1e6) * 1e6;
	s->rated_wind = num(m, "rated-wind", 12.0, 1.0, 100.0);
	s->cut_in = num(m, "cut-in", 3.0, 0.0, 50.0);
	s->min_tower = (guint)num(m, "min-tower", 0.0, 0.0, 256.0);
	s->rate = (guint)num(m, "rate", 0.0, 0.0, 100000.0);
	if (yaml_mapping_has_member(m, "tower"))
		s->tower = g_intern_string(yaml_mapping_get_string_member(m, "tower"));
	if (yaml_mapping_has_member(m, "blades"))
		s->blades = g_intern_string(yaml_mapping_get_string_member(m, "blades"));
	s->fuels = g_ptr_array_new();
	if (yaml_mapping_has_member(m, "fuels"))
	{
		YamlSequence *seq = yaml_mapping_get_sequence_member(m, "fuels");

		for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq); i++)
		{
			/*
			 * Fix: CWE-476 - a fuel entry that is not a string (a null or a
			 * mapping) came back as %NULL and was stored as a fuel, which
			 * g_strconcat() later cut short at the first %NULL.
			 */
			const gchar *fuel = yaml_sequence_get_string_element(seq, i);

			if (fuel != NULL && fuel[0] != '\0')
				g_ptr_array_add(s->fuels, (gpointer)g_intern_string(fuel));
		}
	}

	/* settings: a battery's voltages, a breaker's amperes, a converter's output */
	s->settings = numbers(m, "voltages", 1.0, 1e6);
	if (s->settings == NULL)
		s->settings = numbers(m, "amps", 0.1, 1e6);
	if (s->kind == CRAFT_POWER_KIND_CONVERTER)
	{
		YamlMapping *in = yaml_mapping_has_member(m, "in") ? yaml_mapping_get_mapping_member(m, "in") : NULL;
		YamlMapping *out = yaml_mapping_has_member(m, "out") ? yaml_mapping_get_mapping_member(m, "out") : NULL;

		if (in == NULL || out == NULL ||
		    !current_of(yaml_mapping_has_member(in, "current") ? yaml_mapping_get_string_member(in, "current") : NULL,
		                &s->in_current) ||
		    !current_of(yaml_mapping_has_member(out, "current") ? yaml_mapping_get_string_member(out, "current") : NULL,
		                &s->current))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s: a converter needs in and out with a current",
			            path, block);
			return FALSE;
		}
		g_clear_pointer(&s->settings, g_array_unref);
		s->settings = numbers(out, "voltages", 1.0, 1e6);
		s->in_settings = numbers(in, "voltages", 1.0, 1e6);
		s->min_voltage = num(in, "min", 0.0, 0.0, 1e6);
		s->max_voltage = num(in, "max", 1e6, 0.0, 1e6);
		s->in_regulate = num(in, "regulate", 0.0, 0.0, 1e6);
		/* an input that follows the output needs one voltage per output setting */
		if (s->settings == NULL || (s->in_settings != NULL && s->in_settings->len != s->settings->len))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY,
			            "%s: %s: out needs voltages, and in's voltages one per setting", path, block);
			return FALSE;
		}
	}
	if ((s->kind == CRAFT_POWER_KIND_BATTERY || s->kind == CRAFT_POWER_KIND_BREAKER ||
	     s->kind == CRAFT_POWER_KIND_FUSE) && s->settings == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s: needs voltages or amps", path, block);
		return FALSE;
	}
	g_hash_table_insert(self->spec_of, (gpointer)s->block, s);
	return TRUE;
}

/**
 * craft_power_table_load:
 * @path: (nullable) (type filename): the file; %NULL for power.yaml in the
 *   data directory
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the table, or %NULL with @error set
 */
CraftPowerTable *
craft_power_table_load(
	const gchar  *path,
	GError      **error
){
	g_autoptr(CraftPowerTable) self = NULL;
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	g_autofree gchar *default_path = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *seq;
	guint i;

	if (path == NULL)
		path = default_path = g_build_filename(craft_get_data_dir(), "power.yaml", NULL);
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: not a mapping", path);
		return NULL;
	}
	top = yaml_node_get_mapping(root);
	self = g_object_new(CRAFT_TYPE_POWER_TABLE, NULL);

	/* 1. wires */
	seq = yaml_mapping_has_member(top, "wires") ? yaml_mapping_get_sequence_member(top, "wires") : NULL;
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq); i++)
	{
		YamlNode *n = yaml_sequence_get_element(seq, i);
		YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		CraftPowerWire w;
		const gchar *block;

		memset(&w, 0, sizeof(w));
		block = (m != NULL && yaml_mapping_has_member(m, "block")) ? yaml_mapping_get_string_member(m, "block") : NULL;
		if (block == NULL || !current_of(yaml_mapping_has_member(m, "current") ? yaml_mapping_get_string_member(m, "current")
		                                                                        : NULL, &w.current) ||
		    w.current == CRAFT_POWER_ANY || g_hash_table_contains(self->wire_of, g_intern_string(block)))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY,
			            "%s: wire %u needs a block (once) and a current of ac or dc", path, i);
			return NULL;
		}
		w.block = g_intern_string(block);
		w.label = g_strdup(yaml_mapping_has_member(m, "label") ? yaml_mapping_get_string_member(m, "label") : block);
		w.max_voltage = num(m, "max-voltage", 300.0, 1.0, 1e6);
		w.ampacity = num(m, "ampacity", 30.0, 0.1, 1e6);
		w.resistance = num(m, "resistance", 0.004, 0.0, 10.0);
		g_array_append_val(self->wires, w);
		g_hash_table_insert(self->wire_of, (gpointer)w.block, GUINT_TO_POINTER(self->wires->len));
	}

	/* 2. devices */
	seq = yaml_mapping_has_member(top, "devices") ? yaml_mapping_get_sequence_member(top, "devices") : NULL;
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq); i++)
	{
		YamlNode *n = yaml_sequence_get_element(seq, i);

		if (n == NULL || yaml_node_get_node_type(n) != YAML_NODE_MAPPING)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: device %u is not a mapping", path, i);
			return NULL;
		}
		if (!read_spec(self, yaml_node_get_mapping(n), path, error))
			return NULL;
	}
	return g_steal_pointer(&self);
}

/**
 * craft_power_table_get_default:
 *
 * The game's own table (data/power.yaml), loaded once for the process;
 * %NULL (with a warning, once) when it cannot be read.
 *
 * Returns: (transfer none) (nullable): the table
 */
CraftPowerTable *
craft_power_table_get_default(void)
{
	static gsize once = 0;
	static CraftPowerTable *table = NULL;

	if (g_once_init_enter(&once))
	{
		g_autoptr(GError) error = NULL;

		table = craft_power_table_load(NULL, &error);
		if (table == NULL)
			g_message("power: %s (electricity is off)", error->message);
		g_once_init_leave(&once, 1);
	}
	return table;
}

/**
 * craft_power_table_get_wire:
 * @self: a table
 * @block: a block name
 *
 * Returns: (transfer none) (nullable): the wire @block is, or %NULL
 */
const CraftPowerWire *
craft_power_table_get_wire(
	CraftPowerTable *self,
	const gchar     *block
){
	guint i;

	g_return_val_if_fail(CRAFT_IS_POWER_TABLE(self), NULL);
	if (block == NULL)
		return NULL;
	i = GPOINTER_TO_UINT(g_hash_table_lookup(self->wire_of, g_intern_string(block)));
	return (i > 0) ? &g_array_index(self->wires, CraftPowerWire, i - 1) : NULL;
}

/**
 * craft_power_table_get_spec:
 * @self: a table
 * @block: a block name
 *
 * Returns: (transfer none) (nullable): the device @block is, or %NULL
 */
const CraftPowerSpec *
craft_power_table_get_spec(
	CraftPowerTable *self,
	const gchar     *block
){
	g_return_val_if_fail(CRAFT_IS_POWER_TABLE(self), NULL);
	if (block == NULL)
		return NULL;
	return g_hash_table_lookup(self->spec_of, g_intern_string(block));
}

/**
 * craft_power_table_get_n_wires:
 * @self: a table
 *
 * Returns: how many wire kinds there are
 */
guint
craft_power_table_get_n_wires(
	CraftPowerTable *self
){
	g_return_val_if_fail(CRAFT_IS_POWER_TABLE(self), 0);
	return self->wires->len;
}

/**
 * craft_power_table_get_wire_at:
 * @self: a table
 * @index: below craft_power_table_get_n_wires()
 *
 * Returns: (transfer none) (nullable): that wire
 */
const CraftPowerWire *
craft_power_table_get_wire_at(
	CraftPowerTable *self,
	guint            index
){
	g_return_val_if_fail(CRAFT_IS_POWER_TABLE(self), NULL);
	return (index < self->wires->len) ? &g_array_index(self->wires, CraftPowerWire, index) : NULL;
}

/* ── the solver ──────────────────────────────────────────────────────── */

/* the setters must agree within this much */
#define VOLTAGE_AGREE   (0.05)
/* a load runs down to 90 % of its lowest voltage, and burns above 110 % of its highest */
#define UNDER_MARGIN    (0.90)
#define OVER_MARGIN     (1.10)

typedef struct
{
	CraftPowerPort port;
	gboolean       ok;
	gdouble        offer;
	gdouble        want;
	CraftPowerFlow flow;
} Slot;

/**
 * craft_power_solve:
 * @wire: the network's wire
 * @length: its conductor blocks
 * @nodes: (array length=n_nodes): the device ports on it
 * @n_nodes: how many
 * @dt: seconds in the tick
 * @failures: what miswiring does
 * @network: an id for the network (handed to the ports)
 * @flows: (out caller-allocates) (array length=n_nodes) (nullable): what
 *   each port settled, in @nodes' order
 * @report: (out caller-allocates): the network's totals
 *
 * Settles one network for one tick (see the top of this file) and tells
 * every port what it got and gave.  Pure apart from the devices it calls:
 * tests drive it with devices and no world.
 */
void
craft_power_solve(
	const CraftPowerWire *wire,
	guint                 length,
	const CraftPowerNode *nodes,
	guint                 n_nodes,
	gdouble               dt,
	CraftPowerFailures    failures,
	guint                 network,
	CraftPowerFlow       *flows,
	CraftPowerReport     *report
){
	g_autofree Slot *slots = NULL;
	CraftPowerFault net_fault = CRAFT_POWER_FAULT_NONE;
	gdouble v = 0.0;
	gdouble sum_src = 0.0;
	gdouble sum_bat = 0.0;
	gdouble sum_load = 0.0;
	gdouble sum_charge = 0.0;
	gdouble transfer;
	gdouble loss = 0.0;
	gdouble need;
	gdouble limit;
	gdouble from_src;
	gdouble from_bat;
	gdouble charge;
	gdouble ratio;
	gboolean have_v = FALSE;
	guint i;

	g_return_if_fail(wire != NULL);
	g_return_if_fail(report != NULL);
	g_return_if_fail(nodes != NULL || n_nodes == 0);
	memset(report, 0, sizeof(*report));
	/* Fix: CWE-369 / CWE-682 - a NaN or infinite dt passed "dt <= 0" and became every store's arithmetic */
	if (!(dt > 0.0) || !isfinite(dt))
		dt = 0.05;
	slots = g_new0(Slot, MAX(n_nodes, 1u));

	/* 1. the voltage the sources and batteries set */
	for (i = 0; i < n_nodes; i++)
	{
		CraftPowerPort ports[2];
		guint n = craft_power_device_get_ports(nodes[i].device, ports);

		memset(&slots[i].port, 0, sizeof(CraftPowerPort));
		if (nodes[i].port < n)
			slots[i].port = ports[nodes[i].port];
		/*
		 * Fix: CWE-1339 / CWE-20 - a port voltage of NaN is neither <= 0 nor
		 * a number the 5 % agreement test can reject, so it became the
		 * network's voltage and every share after it NaN.  Anything not
		 * finite, or negative, is a port that sets nothing (and a limit
		 * that is not finite is no limit).
		 */
		if (!isfinite(slots[i].port.voltage) || slots[i].port.voltage < 0.0)
			slots[i].port.voltage = 0.0;
		if (!isfinite(slots[i].port.min_voltage) || slots[i].port.min_voltage < 0.0)
			slots[i].port.min_voltage = 0.0;
		if (!isfinite(slots[i].port.max_voltage) || slots[i].port.max_voltage < 0.0)
			slots[i].port.max_voltage = 1e9;
		slots[i].ok = (nodes[i].port < n);
		slots[i].flow.network = network;
		slots[i].flow.current = wire->current;
		/* setters: sources and batteries, and a load that regulates (an MPPT input) */
		if (!slots[i].ok || slots[i].port.voltage <= 0.0 ||
		    (slots[i].port.current != CRAFT_POWER_ANY && slots[i].port.current != wire->current))
			continue;
		if (!have_v)
		{
			v = slots[i].port.voltage;
			have_v = TRUE;
		}
		else if (fabs(slots[i].port.voltage - v) > VOLTAGE_AGREE * MAX(v, slots[i].port.voltage))
			net_fault = CRAFT_POWER_FAULT_CONFLICT;
	}
	if (!have_v)
		net_fault = CRAFT_POWER_FAULT_NO_VOLTAGE;
	else if (net_fault == CRAFT_POWER_FAULT_NONE && v > wire->max_voltage * 1.0001)
		net_fault = CRAFT_POWER_FAULT_INSULATION;
	if (net_fault != CRAFT_POWER_FAULT_NONE)
		v = (net_fault == CRAFT_POWER_FAULT_INSULATION) ? v : 0.0;

	/* 2. each port against it, and what it offers or wants */
	for (i = 0; i < n_nodes; i++)
	{
		Slot *s = &slots[i];

		s->flow.voltage = v;
		if (!s->ok)
		{
			s->flow.fault = CRAFT_POWER_FAULT_UNCONNECTED;
			continue;
		}
		if (s->port.current != CRAFT_POWER_ANY && s->port.current != wire->current)
			s->flow.fault = CRAFT_POWER_FAULT_WRONG_CURRENT;
		else if (net_fault != CRAFT_POWER_FAULT_NONE)
			s->flow.fault = net_fault;
		else if (s->port.role == CRAFT_POWER_ROLE_LOAD && v < s->port.min_voltage * UNDER_MARGIN)
			s->flow.fault = CRAFT_POWER_FAULT_UNDERVOLTAGE;
		else if (s->port.role == CRAFT_POWER_ROLE_LOAD && v > s->port.max_voltage * OVER_MARGIN)
			s->flow.fault = CRAFT_POWER_FAULT_OVERVOLTAGE;
		/* a following source (a panel, a turbine) gives only within its range; it never burns */
		else if (s->port.role == CRAFT_POWER_ROLE_SOURCE && s->port.voltage <= 0.0 &&
		         (v < s->port.min_voltage || v > s->port.max_voltage))
			s->flow.fault = (v < s->port.min_voltage) ? CRAFT_POWER_FAULT_UNDERVOLTAGE : CRAFT_POWER_FAULT_CONFLICT;
		if (s->flow.fault != CRAFT_POWER_FAULT_NONE)
		{
			s->ok = FALSE;
			continue;
		}
		switch (s->port.role)
		{
		case CRAFT_POWER_ROLE_SOURCE:
			s->offer = craft_power_device_offer(nodes[i].device, nodes[i].port, dt);
			/* (a token of a shared one that has given all it had: so that it hears
			 * what this network wants as well, and can order it from its line) */
			if (nodes[i].shared && s->offer > 0.0)
				s->offer = MAX(0.001, s->offer - nodes[i].used);
			sum_src += s->offer;
			break;
		case CRAFT_POWER_ROLE_STORAGE:
			s->offer = craft_power_device_offer(nodes[i].device, nodes[i].port, dt);
			/* (a token of a shared one that has given all it had: so that it hears
			 * what this network wants as well, and can order it from its line) */
			if (nodes[i].shared && s->offer > 0.0)
				s->offer = MAX(0.001, s->offer - nodes[i].used);
			s->want = MAX(0.0, craft_power_device_want(nodes[i].device, nodes[i].port, dt) - nodes[i].got);
			sum_bat += s->offer;
			sum_charge += s->want;
			break;
		case CRAFT_POWER_ROLE_LOAD:
		default:
			s->want = craft_power_device_want(nodes[i].device, nodes[i].port, dt);
			sum_load += s->want;
			break;
		}
	}

	/* 3. the line loss of carrying the loads' power, and the wire's limit */
	transfer = MIN(sum_load, sum_src + sum_bat);
	if (v > 0.0 && transfer > 0.0)
	{
		gdouble amps = transfer / v;

		loss = MIN(amps * amps * wire->resistance * (gdouble)length * 0.5, transfer * 0.5);
	}
	need = sum_load + loss;
	limit = G_MAXDOUBLE;
	if (v > 0.0 && failures == CRAFT_POWER_FAILURES_FORGIVING)
		limit = wire->ampacity * v;

	/* 4. sources first, batteries for a shortfall, leftovers charge batteries */
	from_src = MIN(sum_src, MIN(need, limit));
	from_bat = MIN(sum_bat, MIN(need, limit) - from_src);
	charge = MIN(sum_src - from_src, sum_charge);
	charge = MIN(charge, MAX(0.0, limit - from_src - from_bat));
	ratio = (need > 0.0) ? (from_src + from_bat) / need : 1.0;
	ratio = CLAMP(ratio, 0.0, 1.0);

	for (i = 0; i < n_nodes; i++)
	{
		Slot *s = &slots[i];

		if (!s->ok)
			continue;
		switch (s->port.role)
		{
		case CRAFT_POWER_ROLE_SOURCE:
			s->flow.taken = (sum_src > 0.0) ? s->offer * ((from_src + charge) / sum_src) : 0.0;
			s->flow.asked = (sum_src > 0.0) ? (need + sum_charge) * (s->offer / sum_src) : 0.0;
			break;
		case CRAFT_POWER_ROLE_STORAGE:
			s->flow.taken = (sum_bat > 0.0) ? s->offer * (from_bat / sum_bat) : 0.0;
			s->flow.given = (sum_charge > 0.0) ? s->want * (charge / sum_charge) : 0.0;
			break;
		case CRAFT_POWER_ROLE_LOAD:
		default:
			s->flow.given = s->want * ratio;
			break;
		}
	}

	/* 5. the report, and the overload the grid deals with */
	report->voltage = v;
	report->supply = from_src + from_bat + charge;
	report->demand = sum_load;
	report->delivered = sum_load * ratio + charge;
	report->loss = loss * ratio;
	report->current = (v > 0.0) ? (report->supply / v) : 0.0;
	report->fault = net_fault;
	report->overloaded = (v > 0.0 && report->current > wire->ampacity * 1.0001);
	if (report->overloaded && net_fault == CRAFT_POWER_FAULT_NONE)
		report->fault = CRAFT_POWER_FAULT_OVERLOAD;

	for (i = 0; i < n_nodes; i++)
	{
		if (report->overloaded && slots[i].flow.fault == CRAFT_POWER_FAULT_NONE)
			slots[i].flow.fault = CRAFT_POWER_FAULT_OVERLOAD;
		if (flows != NULL)
			flows[i] = slots[i].flow;
		/* an overload still delivers (the wire is heating, not cut) */
		if (!nodes[i].shared)
			craft_power_device_settle(nodes[i].device, nodes[i].port, &slots[i].flow, dt);
	}
}
