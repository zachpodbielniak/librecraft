/* craft-gplstone.h - GPLstone: signals between blocks (0.124)
 *
 * Copyright (C) 2027 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_GPLSTONE_H
#define CRAFT_GPLSTONE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include "server/craft-block-entity.h"

G_BEGIN_DECLS

/**
 * CRAFT_GPLSTONE_MAX:
 *
 * The strongest signal.  Dust loses one with every block it runs.
 */
#define CRAFT_GPLSTONE_MAX (15)

/**
 * CraftGplstoneGate:
 * @CRAFT_GPLSTONE_GATE_NOT: on while nothing at its inputs is
 * @CRAFT_GPLSTONE_GATE_AND: on while every input something is joined to is
 * @CRAFT_GPLSTONE_GATE_OR: on while any input is
 * @CRAFT_GPLSTONE_GATE_XOR: on while an odd number of inputs are
 * @CRAFT_GPLSTONE_GATE_LATCH: switched on by its left input, off by its
 *   right one, and stays as it is in between
 * @CRAFT_GPLSTONE_N_GATES: how many there are
 *
 * What a logic gate does; using one goes on to the next.
 */
typedef enum
{
	CRAFT_GPLSTONE_GATE_NOT,
	CRAFT_GPLSTONE_GATE_AND,
	CRAFT_GPLSTONE_GATE_OR,
	CRAFT_GPLSTONE_GATE_XOR,
	CRAFT_GPLSTONE_GATE_LATCH,
	CRAFT_GPLSTONE_N_GATES
} CraftGplstoneGate;

gboolean
craft_gplstone_gate_output(
	CraftGplstoneGate gate,
	const gint       *inputs,
	gboolean          was
);

guint
craft_gplstone_compare(
	guint    back,
	guint    side,
	gboolean subtract
);

guint
craft_gplstone_fill_level(
	gdouble filled
);

/* the port a computer reads and sets signals with */
#define CRAFT_TYPE_GPLSTONE_PORT (craft_gplstone_port_get_type())
G_DECLARE_FINAL_TYPE(CraftGplstonePort, craft_gplstone_port, CRAFT, GPLSTONE_PORT, CraftBlockEntity)

CraftBlockEntity *
craft_gplstone_port_new(void);

G_END_DECLS

#endif /* CRAFT_GPLSTONE_H */
