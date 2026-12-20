/* test-network.c - global networks: how power and fluid move along a
 * line, and the devices at their ends
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The flows are pure (craft_net_flow_power(), craft_net_flow_fluid()) and
 * run here on endpoints without a server; the devices are driven as a
 * region's solver drives them.  The graph, unloaded chunks and chunk
 * loaders are test-survival's /survival/transmission and /survival/pipeline.
 */

#include <librecraft.h>

#include <string.h>
#include <yaml-glib.h>

#define DT (0.05)

/* a device of the global networks with its own endpoint */
static CraftBlockEntity *
device(
	const gchar       *block,
	CraftNetEndpoint **out_ep
){
	CraftBlockEntity *e = craft_net_unit_new_for_block(block);
	CraftNetEndpoint *ep = craft_net_endpoint_new();

	g_assert_nonnull(e);
	craft_net_unit_set_endpoint(CRAFT_NET_UNIT(e), ep);
	*out_ep = ep;
	return e;
}

/* one tick of a device on its region's network: asked for its want (or given its offer) */
static CraftPowerFlow
settle(
	CraftBlockEntity *e,
	gdouble           need
){
	CraftPowerDevice *d = CRAFT_POWER_DEVICE(e);
	CraftPowerPort ports[2];
	CraftPowerFlow flow;

	memset(&flow, 0, sizeof(flow));
	flow.voltage = 480.0;
	g_assert_cmpuint(craft_power_device_get_ports(d, ports), ==, 1);
	if (ports[0].role == CRAFT_POWER_ROLE_SOURCE)
	{
		gdouble offer = craft_power_device_offer(d, 0, DT);

		flow.taken = MIN(offer, need);
		flow.asked = need;
	}
	else
		flow.given = craft_power_device_want(d, 0, DT);
	craft_power_device_settle(d, 0, &flow, DT);
	return flow;
}

/* a substation sends what a far one's network asks for, over the line, less its loss; a wrench switches it */
static void
test_transmission(void)
{
	CraftNetEndpoint *a_ep;
	CraftNetEndpoint *b_ep;
	g_autoptr(CraftBlockEntity) a = device("substation", &a_ep);
	g_autoptr(CraftBlockEntity) b = device("substation", &b_ep);
	CraftNetEndpoint *senders[1];
	CraftNetEndpoint *receivers[1];
	CraftNetFlow flow;
	CraftPowerFlow got;
	gchar *msg;
	guint i;
	gdouble moved = 0.0;

	/* A sends, B receives (the default) */
	msg = craft_power_device_configure(CRAFT_POWER_DEVICE(a));
	g_assert_nonnull(strstr(msg, "sending"));
	g_free(msg);
	g_assert_true(craft_net_unit_get_sending(CRAFT_NET_UNIT(a)));
	g_assert_true(craft_net_endpoint_get_sending(a_ep));
	g_assert_false(craft_net_unit_get_sending(CRAFT_NET_UNIT(b)));

	senders[0] = a_ep;
	receivers[0] = b_ep;
	memset(&flow, 0, sizeof(flow));
	flow.senders = senders;
	flow.n_senders = 1;
	flow.receivers = receivers;
	flow.n_receivers = 1;
	flow.length = 1000;
	flow.dt = DT;

	/* B's network wants 50 kW; within a few ticks A takes it from its region and B gives it */
	for (i = 0; i < 6; i++)
	{
		got = settle(b, 50000.0);
		settle(a, 0.0);
		moved = craft_net_flow_power(&flow);
	}
	got = settle(b, 50000.0);
	g_assert_cmpfloat(craft_net_endpoint_get_demand(b_ep), ==, 50000.0);
	g_assert_cmpfloat(moved, >, 49000.0);
	g_assert_cmpfloat(moved, <=, 50000.0 + 1e-6);
	g_assert_cmpfloat(got.taken, >, 49000.0);
	/* the loss: (50 kW / 10 kV)^2 * 0.01 ohm * 500 blocks = 125 W */
	g_assert_cmpfloat(craft_net_endpoint_get_demand(a_ep), >, 50000.0);
	g_assert_cmpfloat(craft_net_endpoint_get_demand(a_ep), <, 50200.0);
	g_assert_cmpfloat(craft_net_endpoint_get_flow(b_ep), ==, moved);

	/* nobody wants anything: nothing moves, the sender asks for nothing */
	for (i = 0; i < 3; i++)
	{
		settle(b, 0.0);
		moved = craft_net_flow_power(&flow);
	}
	g_assert_cmpfloat(craft_net_endpoint_get_demand(a_ep), ==, 0.0);
	g_assert_cmpfloat(craft_power_device_want(CRAFT_POWER_DEVICE(a), 0, DT), ==, 0.0);
	(void)moved;
	craft_net_endpoint_unref(a_ep);
	craft_net_endpoint_unref(b_ep);
}

/* a pipeline's capacity grows with pumps and falls with length */
static void
test_capacity(void)
{
	g_assert_cmpuint(craft_net_pipeline_capacity(100, 0), ==, 25);
	g_assert_cmpuint(craft_net_pipeline_capacity(100, 2), ==, 225);
	g_assert_cmpuint(craft_net_pipeline_capacity(2048, 1), ==, 62);   /* 125 * (1024 / 2048) */
	g_assert_cmpuint(craft_net_pipeline_capacity(0, 50), ==, 1000);   /* the cap */
	g_assert_cmpuint(craft_net_pipeline_capacity(1000, 0), ==, 12);
}

/* terminals inject and deliver one fluid at a time; a change of batch loses some to mixing */
static void
test_pipeline(void)
{
	CraftNetEndpoint *in_ep;
	CraftNetEndpoint *in2_ep;
	CraftNetEndpoint *out_ep;
	g_autoptr(CraftBlockEntity) in = device("pipeline_terminal", &in_ep);
	g_autoptr(CraftBlockEntity) in2 = device("pipeline_terminal", &in2_ep);
	g_autoptr(CraftBlockEntity) out = device("pipeline_terminal", &out_ep);
	CraftNetEndpoint *senders[2];
	CraftNetEndpoint *receivers[1];
	const gchar *batch = NULL;
	CraftNetFlow flow;
	guint moved;

	/* a delivering terminal takes nothing from its pipes */
	g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(out), "diesel", 100, FALSE), ==, 0);
	g_free(craft_power_device_configure(CRAFT_POWER_DEVICE(in)));
	g_free(craft_power_device_configure(CRAFT_POWER_DEVICE(in2)));
	g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(in), "diesel", 3000, FALSE), ==, 3000);
	g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(in), "gasoline", 100, FALSE), ==, 0);
	g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(in2), "gasoline", 500, FALSE), ==, 500);

	senders[0] = in_ep;
	senders[1] = in2_ep;
	receivers[0] = out_ep;
	memset(&flow, 0, sizeof(flow));
	flow.senders = senders;
	flow.n_senders = 2;
	flow.receivers = receivers;
	flow.n_receivers = 1;
	flow.length = 300;
	flow.pumps = 1;
	flow.dt = DT;
	flow.batch = &batch;

	/* diesel first (the first sender's), 125 mB a tick */
	moved = craft_net_flow_fluid(&flow, 0.02);
	g_assert_cmpuint(moved, ==, 125);
	g_assert_cmpstr(batch, ==, "diesel");
	g_assert_cmpuint(craft_net_endpoint_get_millibuckets(in_ep), ==, 2875);
	g_assert_cmpstr(craft_net_endpoint_get_fluid(out_ep), ==, "diesel");
	g_assert_cmpuint(craft_net_endpoint_get_millibuckets(out_ep), ==, 125);

	/* the receiver holding diesel takes no gasoline: diesel keeps flowing until the sender is dry */
	while (craft_net_endpoint_get_millibuckets(in_ep) > 0)
		g_assert_cmpuint(craft_net_flow_fluid(&flow, 0.02), >, 0);
	g_assert_cmpuint(craft_net_endpoint_get_millibuckets(out_ep), ==, 3000);
	g_assert_null(craft_net_endpoint_get_fluid(in_ep));

	/* full of diesel: nothing more until it is emptied */
	g_assert_cmpuint(craft_net_flow_fluid(&flow, 0.02), ==, 0);
	{
		/* (as a delivering terminal would push into its pipes) */
		CraftNetEndpoint *drained = craft_net_endpoint_new();

		receivers[0] = drained;
		moved = craft_net_flow_fluid(&flow, 0.02);
		/* gasoline after diesel: 2 % lost at the interface */
		g_assert_cmpuint(moved, ==, (guint)(125 * 0.98));
		g_assert_cmpstr(batch, ==, "gasoline");
		g_assert_cmpuint(craft_net_endpoint_get_millibuckets(in2_ep), ==, 375);
		moved = craft_net_flow_fluid(&flow, 0.02);
		g_assert_cmpuint(moved, ==, 125);
		craft_net_endpoint_unref(drained);
	}
	craft_net_endpoint_unref(in_ep);
	craft_net_endpoint_unref(in2_ep);
	craft_net_endpoint_unref(out_ep);
}

/* a pump station and a chunk loader run only on their watts; a valve opens and closes by hand */
static void
test_devices(void)
{
	CraftNetEndpoint *pump_ep;
	CraftNetEndpoint *valve_ep;
	CraftNetEndpoint *loader_ep;
	g_autoptr(CraftBlockEntity) pump = device("pump_station", &pump_ep);
	g_autoptr(CraftBlockEntity) valve = device("pipeline_valve", &valve_ep);
	g_autoptr(CraftBlockEntity) loader = device("chunk_loader", &loader_ep);
	CraftPowerFlow f;
	gchar *msg;

	g_assert_null(craft_net_unit_new_for_block("stone"));
	g_assert_cmpint(craft_net_unit_get_kind(CRAFT_NET_UNIT(pump)), ==, CRAFT_NET_UNIT_PUMP_STATION);
	settle(pump, 0.0);
	settle(loader, 0.0);
	g_assert_true(craft_net_endpoint_get_running(pump_ep));
	g_assert_true(craft_net_endpoint_get_running(loader_ep));
	/* half its watts: not running */
	memset(&f, 0, sizeof(f));
	f.given = craft_power_device_want(CRAFT_POWER_DEVICE(pump), 0, DT) * 0.5;
	craft_power_device_settle(CRAFT_POWER_DEVICE(pump), 0, &f, DT);
	g_assert_false(craft_net_endpoint_get_running(pump_ep));

	/* a valve is open until switched, and takes no power */
	g_assert_true(craft_net_endpoint_get_running(valve_ep));
	msg = craft_power_device_toggle(CRAFT_POWER_DEVICE(valve));
	g_assert_nonnull(strstr(msg, "closed"));
	g_free(msg);
	g_assert_false(craft_net_endpoint_get_running(valve_ep));
	g_assert_null(craft_power_device_configure(CRAFT_POWER_DEVICE(valve)));
	g_assert_null(craft_power_device_toggle(CRAFT_POWER_DEVICE(pump)));
	craft_net_endpoint_set_flow(valve_ep, 77.0);
	g_assert_cmpfloat(craft_net_endpoint_get_flow(valve_ep), ==, 77.0);

	/* its state survives a save */
	{
		g_autoptr(GVariant) saved = g_variant_ref_sink(craft_block_entity_save(valve));
		g_autoptr(CraftBlockEntity) copy = craft_net_unit_new_for_block("pipeline_valve");
		CraftNetEndpoint *ep = craft_net_endpoint_new();

		craft_block_entity_load(copy, saved);
		craft_net_unit_set_endpoint(CRAFT_NET_UNIT(copy), ep);
		g_assert_false(craft_net_endpoint_get_running(ep));
		g_assert_true(craft_net_unit_get_endpoint(CRAFT_NET_UNIT(copy)) == ep);
		craft_net_endpoint_unref(ep);
	}
	craft_net_endpoint_unref(pump_ep);
	craft_net_endpoint_unref(valve_ep);
	craft_net_endpoint_unref(loader_ep);
}

/* what goes into networks.yaml (a player's name, a fluid's name) reads back as it was, whatever it holds */
static void
test_yaml_quote(void)
{
	const gchar *const samples[] = {
		"Zach", "", "a\"b\\c", "evil\n  - { at: [0, 0, 0], kind: chunk_loader }", "caf\xc3\xa9", "tab\there", "x\x07y", "\x7f", NULL
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(samples); i++)
	{
		g_autofree gchar *quoted = craft_net_yaml_quote(samples[i]);
		g_autofree gchar *doc = g_strdup_printf("owner: %s\nnext: 1\n", quoted);
		g_autoptr(YamlParser) parser = yaml_parser_new();
		g_autoptr(GError) error = NULL;
		YamlMapping *m;

		g_assert_true(yaml_parser_load_from_data(parser, doc, -1, &error));
		g_assert_no_error(error);
		m = yaml_node_get_mapping(yaml_parser_get_root(parser));
		g_assert_nonnull(m);
		/* nothing escaped the scalar: still one owner and one other key */
		g_assert_cmpuint(yaml_mapping_get_size(m), ==, 2);
		g_assert_cmpstr(yaml_mapping_get_string_member(m, "owner"), ==, samples[i] != NULL ? samples[i] : "");
	}
	{
		/* invalid UTF-8 is replaced, not written raw */
		g_autofree gchar *quoted = craft_net_yaml_quote("bad\xff\xfe");
		g_autofree gchar *doc = g_strdup_printf("owner: %s\n", quoted);
		g_autoptr(YamlParser) parser = yaml_parser_new();

		g_assert_true(yaml_parser_load_from_data(parser, doc, -1, NULL));
	}
}

/* edge cases of the flows: no senders, no receivers, many senders, nothing blows up */
static void
test_flow_edges(void)
{
	CraftNetEndpoint *eps[64];
	CraftBlockEntity *devs[64];
	CraftNetEndpoint *one[1];
	CraftNetFlow flow;
	guint i;

	memset(&flow, 0, sizeof(flow));
	flow.dt = DT;
	flow.length = 10;
	g_assert_cmpfloat(craft_net_flow_power(&flow), ==, 0.0);
	g_assert_cmpuint(craft_net_flow_fluid(&flow, 0.02), ==, 0);
	/* a zero or NaN dt falls back to a tick */
	flow.dt = 0.0;
	g_assert_cmpfloat(craft_net_flow_power(&flow), ==, 0.0);
	/* receivers and nobody to send */
	one[0] = craft_net_endpoint_new();
	flow.receivers = one;
	flow.n_receivers = 1;
	g_assert_cmpfloat(craft_net_flow_power(&flow), ==, 0.0);
	g_assert_cmpuint(craft_net_flow_fluid(&flow, 0.02), ==, 0);
	flow.receivers = NULL;
	flow.n_receivers = 0;
	craft_net_endpoint_unref(one[0]);

	/* many full senders into one empty receiver: bounded by the line and the receiver's room, never wrapped */
	for (i = 0; i < G_N_ELEMENTS(eps); i++)
	{
		g_autofree gchar *none = NULL;

		devs[i] = device("pipeline_terminal", &eps[i]);
		none = craft_power_device_configure(CRAFT_POWER_DEVICE(devs[i]));
		g_assert_cmpuint(craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(devs[i]), "diesel", 4000, FALSE), ==, 4000);
	}
	one[0] = craft_net_endpoint_new();
	flow.dt = DT;
	flow.senders = eps;
	flow.n_senders = G_N_ELEMENTS(eps);
	flow.receivers = one;
	flow.n_receivers = 1;
	flow.pumps = 100;
	g_assert_cmpuint(craft_net_flow_fluid(&flow, 0.02), ==, 1000);
	g_assert_cmpuint(craft_net_endpoint_get_millibuckets(one[0]), ==, 1000);
	for (i = 0; i < 10; i++)
		craft_net_flow_fluid(&flow, 0.02);
	g_assert_cmpuint(craft_net_endpoint_get_millibuckets(one[0]), ==, 4000);
	g_assert_cmpuint(craft_net_flow_fluid(&flow, 0.02), ==, 0);
	craft_net_endpoint_unref(one[0]);
	for (i = 0; i < G_N_ELEMENTS(eps); i++)
	{
		craft_net_endpoint_unref(eps[i]);
		g_object_unref(devs[i]);
	}
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/network/transmission", test_transmission);
	g_test_add_func("/network/capacity", test_capacity);
	g_test_add_func("/network/pipeline", test_pipeline);
	g_test_add_func("/network/devices", test_devices);
	g_test_add_func("/network/yaml-quote", test_yaml_quote);
	g_test_add_func("/network/flow-edges", test_flow_edges);
	return g_test_run();
}
