/*
 * craft-usable.c: what the use key does to blocks, told to the client (0.97)
 *
 * With something in the hand a right click means one of two things: use the
 * block, or use (or set down) what is held.  Only the server knows which
 * blocks answer, so it says so once at login: the blocks to use whatever is
 * held, and the items that are used on blocks.  The client kept a list of
 * its own before, and every machine, door and seed missing from it could
 * not be worked by a player with something in the hand.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "librecraft.h"
#include "craft-server-private.h"

/* what answers without holding anything of its own */
static const gchar *const answer[] = {
	"door", "door_open", "garage_door", "garage_door_open", "reinforced_door", "reinforced_door_open", "airlock_door", "airlock_door_open", "crafting_table", "tnt", "bed", "loot_chest",
	"job_board", "bank_terminal", "base_core", "monitor", "advanced_monitor", "points_lever", "gplstone_lever", "gplstone_button", "gplstone_lever_wall", "gplstone_lever_ceiling", "gplstone_button_wall", "gplstone_button_ceiling", "gplstone_repeater", "gplstone_gate", "gplstone_comparator", "return_capsule", "security_core", "base_log", "berry_bush",
	/* the Colossus's altar wants its effigy; a hidden stop's locks fuel, a weight, a card */
	"colossus_altar", "emergency_generator", "pump_panel", "blast_lever", "card_reader", "shed_lock", "code_dial", "door_crank", "breaker_red",
	"breaker_yellow", "breaker_green", "breaker_blue", "key_cabinet", "turntable_control", "vent_cover",
	/* and its notes: with anything in the hand they said nothing, and the order
	 * of the breakers stayed a riddle (0.97) */
	"wall_note", "code_note",
	/* of a ship what is worked or mended; not its hull, deck and windows, which
	 * one always looks at aboard: nobody could eat, drink or build there (0.97) */
	"ship_helm", "ship_reactor", "ship_bunk", "ship_life_support", "ship_water_recycler", "ship_breach", "ship_fire", NULL
};

/* what has a state on the server and nothing to use: one builds against it */
static const gchar *const passive[] = {
	"incandescent_lamp", "led_lamp", "floodlight", "street_light", "work_light", "table_lamp", "wall_light", "fuse", "daylight_sensor", "powered_rail",
	"conveyor_drive", "catenary_mast", "corium", NULL
};

/* used on any block they are pointed at */
static const gchar *const tools[] = { "wrench", "multimeter", "portal_igniter", "claim_stake", NULL };

/* what feeds the soil */
static const gchar *const feeds[] = { "compost", "manure", "ammonium_nitrate", "lime", NULL };

static void
add_use(
	GVariantBuilder *b,
	CraftServer     *self,
	const gchar     *item,
	GArray          *on
){
	guint16 id = craft_item_registry_lookup(self->items, item);

	if (id != CRAFT_ITEM_NONE)
		g_variant_builder_add(b, "(q@aq)", id,
		                      g_variant_new_fixed_array(G_VARIANT_TYPE_UINT16, on != NULL ? on->data : NULL, on != NULL ? on->len : 0, sizeof(guint16)));
}

/**
 * craft_usable_describe: (skip)
 * @self: the server, its tables loaded
 * @b: WELCOME's dictionary
 *
 * Adds "usable" (aq: the blocks that answer to use whatever is held) and
 * "used-on" (a(qaq): an item and the blocks it is used on; none: any).
 */
void
craft_usable_describe(
	CraftServer     *self,
	GVariantBuilder *b
){
	g_autoptr(GArray) usable = g_array_new(FALSE, FALSE, sizeof(guint16));
	g_autoptr(GArray) soil = g_array_new(FALSE, FALSE, sizeof(guint16));
	g_autoptr(GArray) field = g_array_new(FALSE, FALSE, sizeof(guint16));
	g_autoptr(GArray) poles = g_array_new(FALSE, FALSE, sizeof(guint16));
	GVariantBuilder items;
	guint n = lrg_voxel_block_registry_get_count(self->registry);
	guint i;

	/* 1. the blocks */
	for (i = 1; i < n; i++)
	{
		guint16 id = (guint16)i;
		const gchar *name = lrg_voxel_block_registry_get_name(self->registry, id);
		gboolean yes;

		if (name == NULL)
			continue;
		yes = g_strv_contains(answer, name);
		if (!yes && !g_strv_contains(passive, name))
		{
			g_autoptr(CraftBlockEntity) e = craft_block_entity_new_for_block(name, self->items, self->smelting);

			yes = e != NULL;
		}
		if (yes)
			g_array_append_val(usable, id);
		if (craft_nature_is_grass(self, id) || id == self->nature.dirt)
			g_array_append_val(soil, id);
		if (id == self->nature.farmland)
			g_array_append_val(field, id);
		if (g_strcmp0(name, "utility_pole") == 0)
			g_array_append_val(poles, id);
	}
	g_variant_builder_add(b, "{sv}", "usable", g_variant_new_fixed_array(G_VARIANT_TYPE_UINT16, usable->data, usable->len, sizeof(guint16)));
	/* 2. the items */
	g_variant_builder_init(&items, G_VARIANT_TYPE("a(qaq)"));
	for (i = 0; tools[i] != NULL; i++)
		add_use(&items, self, tools[i], NULL);
	for (i = 0; feeds[i] != NULL; i++)
		add_use(&items, self, feeds[i], field);
	add_use(&items, self, "wire_spool", poles);
	for (i = 1; i < craft_item_registry_get_count(self->items); i++)
	{
		const CraftItemDef *def = craft_item_registry_get(self->items, (guint16)i);
		const CraftCrop *crop = (self->crops != NULL) ? craft_crop_table_for_seed(self->crops, (guint16)i) : NULL;

		if (def != NULL && def->tool == CRAFT_TOOL_HOE)
			add_use(&items, self, def->name, soil);
		else if (def != NULL && crop != NULL)
			add_use(&items, self, def->name, crop->farmland ? field : soil);
	}
	g_variant_builder_add(b, "{sv}", "used-on", g_variant_builder_end(&items));
}
