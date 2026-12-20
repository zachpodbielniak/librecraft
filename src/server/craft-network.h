/* craft-network.h - global networks: pipelines, transmission lines,
 * chunk loaders
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_NETWORK_H
#define CRAFT_NETWORK_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-block-entity.h"

G_BEGIN_DECLS

/**
 * CRAFT_TRANSMISSION_VOLTS:
 *
 * The voltage of every transmission line (high-voltage line blocks).
 */
#define CRAFT_TRANSMISSION_VOLTS (10000.0)

/**
 * CraftNetKind:
 * @CRAFT_NET_POWER: a transmission line (hv_line blocks)
 * @CRAFT_NET_PIPE: a pipeline (pipeline, valve, pump station and flow
 *   meter blocks)
 *
 * The two kinds of global network.
 */
typedef enum
{
	CRAFT_NET_POWER,
	CRAFT_NET_PIPE
} CraftNetKind;

/**
 * CraftNetEndpoint:
 *
 * Where a device in a region meets a global network: a substation's
 * energy, a pipeline terminal's fluid, a pump station's "running".  The
 * region's device writes it during its tick and the global tick moves
 * what it holds between endpoints between region ticks; a mutex inside
 * guards it.  Refcounted (craft_net_endpoint_ref()).
 */
typedef struct _CraftNetEndpoint CraftNetEndpoint;

GType
craft_net_endpoint_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_NET_ENDPOINT (craft_net_endpoint_get_type())

CraftNetEndpoint *
craft_net_endpoint_new(void);

CraftNetEndpoint *
craft_net_endpoint_ref(
	CraftNetEndpoint *self
);

void
craft_net_endpoint_unref(
	CraftNetEndpoint *self
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftNetEndpoint, craft_net_endpoint_unref)

/**
 * CraftNetUnitKind:
 * @CRAFT_NET_UNIT_SUBSTATION: joins a region's 480 V AC network to a
 *   transmission line, sending or receiving (a wrench switches)
 * @CRAFT_NET_UNIT_TERMINAL: joins a region's pipes to a pipeline,
 *   injecting or delivering (a wrench switches)
 * @CRAFT_NET_UNIT_PUMP_STATION: a pipeline block with a pump: while
 *   powered it drives the pipeline's flow
 * @CRAFT_NET_UNIT_VALVE: a pipeline block that passes only while open
 * @CRAFT_NET_UNIT_FLOW_METER: a pipeline block that reads the line's flow
 * @CRAFT_NET_UNIT_CHUNK_LOADER: keeps the chunks around it ticking while
 *   powered
 *
 * What a #CraftNetUnit is.
 */
typedef enum
{
	CRAFT_NET_UNIT_SUBSTATION,
	CRAFT_NET_UNIT_TERMINAL,
	CRAFT_NET_UNIT_PUMP_STATION,
	CRAFT_NET_UNIT_VALVE,
	CRAFT_NET_UNIT_FLOW_METER,
	CRAFT_NET_UNIT_CHUNK_LOADER
} CraftNetUnitKind;

#define CRAFT_TYPE_NET_UNIT (craft_net_unit_get_type())
G_DECLARE_FINAL_TYPE(CraftNetUnit, craft_net_unit, CRAFT, NET_UNIT, CraftBlockEntity)

CraftBlockEntity *
craft_net_unit_new_for_block(
	const gchar       *block
);

CraftNetUnitKind
craft_net_unit_get_kind(
	CraftNetUnit *self
);

gboolean
craft_net_unit_get_sending(
	CraftNetUnit *self
);

void
craft_net_unit_set_endpoint(
	CraftNetUnit     *self,
	CraftNetEndpoint *endpoint
);

CraftNetEndpoint *
craft_net_unit_get_endpoint(
	CraftNetUnit *self
);

/* the endpoint's fields, for the global solver and tests */

gdouble
craft_net_endpoint_get_joules(
	CraftNetEndpoint *self
);

gdouble
craft_net_endpoint_get_demand(
	CraftNetEndpoint *self
);

const gchar *
craft_net_endpoint_get_fluid(
	CraftNetEndpoint *self
);

guint
craft_net_endpoint_get_millibuckets(
	CraftNetEndpoint *self
);

gboolean
craft_net_endpoint_get_sending(
	CraftNetEndpoint *self
);

void
craft_net_endpoint_set_flow(
	CraftNetEndpoint *self,
	gdouble           flow
);

CraftNetEndpoint *
craft_entity_tick_net_endpoint(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z
);

gboolean
craft_net_endpoint_get_running(
	CraftNetEndpoint *self
);

gdouble
craft_net_endpoint_get_flow(
	CraftNetEndpoint *self
);

/**
 * CraftNetFlow:
 * @senders: (array length=n_senders): the sending endpoints (substations
 *   that send, terminals that inject)
 * @n_senders: how many
 * @receivers: (array length=n_receivers): the receiving ones
 * @n_receivers: how many
 * @length: the network's blocks
 * @pumps: running pump stations on a pipeline
 * @dt: seconds in a tick
 * @batch: (inout) (nullable): the fluid the pipeline carried last tick;
 *   a change loses some to mixing at the interface
 *
 * One global network for craft_net_flow_power() or
 * craft_net_flow_fluid(): pure (tests drive them without a server).
 */
typedef struct
{
	CraftNetEndpoint **senders;
	guint              n_senders;
	CraftNetEndpoint **receivers;
	guint              n_receivers;
	guint              length;
	guint              pumps;
	gdouble            dt;
	const gchar      **batch;
} CraftNetFlow;

gdouble
craft_net_flow_power(
	const CraftNetFlow *flow
);

guint
craft_net_flow_fluid(
	const CraftNetFlow *flow,
	gdouble             transmix
);

gchar *
craft_net_yaml_quote(
	const gchar *text
);

guint
craft_net_pipeline_capacity(
	guint length,
	guint pumps
);

G_END_DECLS

#endif /* CRAFT_NETWORK_H */
