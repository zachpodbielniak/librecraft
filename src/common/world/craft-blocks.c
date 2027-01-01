/* craft-blocks.c - the game's block registry
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Blocks are libregnum voxel blocks loaded from data/blocks.yaml, so the
 * same registry drives the server, the client's mesher and lrgeditor.
 * Ids are positions in that file.  At login the server sends every name
 * in id order and the client checks its own registry agrees.
 */

#include <math.h>

#include "librecraft.h"

/* the network of blocks.yaml's `connects:` that GPLstone dust runs on */
#define GPLSTONE_NETWORK (1u << 7)

/*
 * join_gplstone:
 *
 * What GPLstone looks like (0.124): each signal of dust, each setting of a
 * gate, what is on and what is off; and what dust reaches for: machines and
 * what they stand on, doors, TNT and points (craft-gplstone.c).
 */
static void
join_gplstone(
	LrgVoxelBlockRegistry *registry
){
	static const struct
	{
		const gchar *name;
		const gchar *look;
		guint        mask;     /* drawn as @look in every state with any of these bits */
		guint        states;
	} looks[] = {
		{ "gplstone_lever", "gplstone_lever_look", 1, 2 },
		{ "gplstone_button", "gplstone_button_look", 1, 2 },
		{ "gplstone_lever_wall", "gplstone_lever_wall_look", 1, 2 },
		{ "gplstone_lever_ceiling", "gplstone_lever_ceiling_look", 1, 2 },
		{ "gplstone_button_wall", "gplstone_button_wall_look", 1, 2 },
		{ "gplstone_button_ceiling", "gplstone_button_ceiling_look", 1, 2 },
		{ "gplstone_piston_head", "gplstone_piston_head_look", 2, 4 },
		{ "gplstone_piston_head_up", "gplstone_piston_head_up_look", 2, 4 },
		{ "gplstone_piston_head_down", "gplstone_piston_head_down_look", 2, 4 },
		{ "gplstone_plate", "gplstone_plate_look", 1, 2 },
		{ "gplstone_port", "gplstone_port_look", 1, 2 },
		{ "gplstone_sensor", "gplstone_sensor_look", 15, 16 },
		{ "gplstone_repeater", "gplstone_repeater_look", 1, 8 },
		{ "gplstone_comparator", "gplstone_comparator_look", 15, 32 }
	};
	static const gchar *const listens[] = {
		"door", "door_open", "reinforced_door", "reinforced_door_open", "airlock_door", "airlock_door_open", "garage_door", "garage_door_open",
		"tnt", "points_lever", "computer", NULL
	};
	static const gchar *const runs[] = { "cable", "dc_wire", "industrial_cable", "hv_line", "item_pipe", NULL };
	guint16 dust = lrg_voxel_block_registry_lookup(registry, "gplstone_dust");
	guint16 gate = lrg_voxel_block_registry_lookup(registry, "gplstone_gate");
	guint n = lrg_voxel_block_registry_get_count(registry);
	guint state;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(looks); i++)
	{
		guint16 id = lrg_voxel_block_registry_lookup(registry, looks[i].name);
		guint16 look = lrg_voxel_block_registry_lookup(registry, looks[i].look);

		for (state = 1; id != 0 && look != 0 && state < looks[i].states; state++)
			if ((state & looks[i].mask) != 0)
				lrg_voxel_block_registry_set_variant(registry, id, (guint16)state, look);
	}
	for (state = 1; dust != 0 && state < 16; state++)
	{
		g_autofree gchar *name = g_strdup_printf("gplstone_dust_look%u", 1u + (state - 1u) / 5u);
		guint16 look = lrg_voxel_block_registry_lookup(registry, name);

		if (look != 0)
			lrg_voxel_block_registry_set_variant(registry, dust, (guint16)state, look);
	}
	for (state = 1; gate != 0 && state < 10; state++)
	{
		g_autofree gchar *name = g_strdup_printf("gplstone_gate_look%u", state);
		guint16 look = lrg_voxel_block_registry_lookup(registry, name);

		if (look != 0)
			lrg_voxel_block_registry_set_variant(registry, gate, (guint16)state, look);
	}
	for (i = 1; i < n; i++)
	{
		const gchar *name = lrg_voxel_block_registry_get_name(registry, (guint16)i);
		guint32 on = lrg_voxel_block_registry_get_connects(registry, (guint16)i);

		/* (machines: what takes current or items; not the wires and pipes to them) */
		if (name != NULL && !g_strv_contains(runs, name) && (on & GPLSTONE_NETWORK) == 0 && ((on & 0x23u) != 0 || g_strv_contains(listens, name)))
			lrg_voxel_block_registry_set_connects(registry, (guint16)i, on | GPLSTONE_NETWORK, FALSE);
	}
}

/**
 * craft_blocks_load:
 * @data_dir: (nullable): the data directory, or %NULL for craft_get_data_dir()
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the registry from `blocks.yaml`
 */
LrgVoxelBlockRegistry *
craft_blocks_load(
	const gchar  *data_dir,
	GError      **error
){
	g_autoptr(LrgVoxelBlockRegistry) registry = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GError) local = NULL;

	path = g_build_filename(data_dir != NULL ? data_dir : craft_get_data_dir(), "blocks.yaml", NULL);
	registry = lrg_voxel_block_registry_new();
	if (!lrg_voxel_block_registry_load_from_file(registry, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return NULL;
	}
	/* facing lives in state bits 8-9 everywhere: the low byte belongs to
	 * block entities (see CRAFT_BLOCK_STATE_OWN_MASK) */
	{
		guint n = lrg_voxel_block_registry_get_count(registry);
		guint id;

		for (id = 1; id < n; id++)
		{
			guint shift = 0;

			if (lrg_voxel_block_registry_get_facing(registry, (guint16)id, &shift) &&
			    shift != CRAFT_BLOCK_STATE_FACING_SHIFT)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY,
				            "%s: block '%s' must use facing-shift: %d (it uses %u)", path,
				            lrg_voxel_block_registry_get_name(registry, (guint16)id),
				            CRAFT_BLOCK_STATE_FACING_SHIFT, shift);
				return NULL;
			}
		}
	}
	/* farmland (0.42) keeps its water, fertility and salt in its state (see
	 * craft-farming.h): every wet state draws as wet farmland, every dry one
	 * salted past use as salted farmland */
	{
		guint16 farmland = lrg_voxel_block_registry_lookup(registry, "farmland");
		guint16 wet = lrg_voxel_block_registry_lookup(registry, "farmland_wet");
		guint16 salted = lrg_voxel_block_registry_lookup(registry, "farmland_salted");
		guint state;

		for (state = 1; farmland != 0 && state < 128; state++)
		{
			if ((state & CRAFT_FARMLAND_WET) != 0 && wet != 0)
				lrg_voxel_block_registry_set_variant(registry, farmland, (guint16)state, wet);
			else if (((state >> 3) & 7u) >= CRAFT_FARMLAND_SALT_DEAD && salted != 0)
				lrg_voxel_block_registry_set_variant(registry, farmland, (guint16)state, salted);
		}
	}
	join_gplstone(registry);
	return g_steal_pointer(&registry);
}

/**
 * craft_blocks_get_names:
 * @registry: a block registry
 *
 * Returns: (transfer full) (array zero-terminated=1): every block name in
 *   id order, starting with id 1 (air is implied)
 */
gchar **
craft_blocks_get_names(
	LrgVoxelBlockRegistry *registry
){
	GPtrArray *out;
	guint n;
	guint id;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), NULL);

	out = g_ptr_array_new();
	n = lrg_voxel_block_registry_get_count(registry);
	for (id = 1; id < n; id++)
		g_ptr_array_add(out, g_strdup(lrg_voxel_block_registry_get_name(registry, (guint16)id)));
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/**
 * craft_blocks_check_names:
 * @registry: our registry
 * @names: (array zero-terminated=1): the peer's block names in id order
 * @error: return location for a #GError
 *
 * Returns: %TRUE when every id means the same block on both sides
 */
gboolean
craft_blocks_check_names(
	LrgVoxelBlockRegistry  *registry,
	const gchar * const    *names,
	GError                **error
){
	g_auto(GStrv) ours = NULL;
	guint i;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), FALSE);
	g_return_val_if_fail(names != NULL, FALSE);

	ours = craft_blocks_get_names(registry);
	for (i = 0; names[i] != NULL || ours[i] != NULL; i++)
	{
		if (g_strcmp0(names[i], ours[i]) != 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY,
			            "block %u is \"%s\" on the server but \"%s\" here (different game data or mods)",
			            i + 1, names[i] != NULL ? names[i] : "(none)", ours[i] != NULL ? ours[i] : "(none)");
			return FALSE;
		}
	}
	return TRUE;
}

/**
 * craft_blocks_untint_textured:
 * @registry: a block registry
 *
 * Sets the colour of every block with at least one atlas tile to white,
 * keeping its alpha.  The voxel mesher multiplies a face's tile with the
 * block colour; the colours in `blocks.yaml` are the untextured look (and
 * the item and particle colours), so a renderer that has the atlas calls
 * this once to draw the tiles as painted.
 *
 * Call it only on a registry no other thread reads (the client's own copy,
 * the editor's), after the item registry took its colours from it.
 */
void
craft_blocks_untint_textured(
	LrgVoxelBlockRegistry *registry
){
	guint n;
	guint id;

	g_return_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry));

	n = lrg_voxel_block_registry_get_count(registry);
	for (id = 1; id < n; id++)
	{
		guint8 rgba[4];
		guint face;
		gboolean textured = FALSE;

		for (face = 0; face < 6 && !textured; face++)
			textured = lrg_voxel_block_registry_get_tile(registry, (guint16)id, (LrgVoxelFace)face)
			           != LRG_VOXEL_BLOCK_NO_TILE;
		if (!textured)
			continue;
		lrg_voxel_block_registry_get_color(registry, (guint16)id, rgba);
		lrg_voxel_block_registry_set_color(registry, (guint16)id, 255, 255, 255, rgba[3]);
	}
}

/**
 * craft_blocks_placed_state:
 * @registry: the block registry
 * @id: the block being placed
 * @yaw_degrees: the placing player's yaw (0 looks towards -Z, increasing
 *   turns left, as the client's camera)
 *
 * The state a freshly placed block starts with: a facing block faces the
 * player who placed it (its front looks back along their view), every
 * other block gets 0. The client predicts with it and the server
 * decides with it, so both agree.
 *
 * Returns: the initial block state
 */
guint16
craft_blocks_placed_state(
	LrgVoxelBlockRegistry *registry,
	guint16                id,
	gdouble                yaw_degrees
){
	gdouble yaw;
	guint facing;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), 0);

	if (!lrg_voxel_block_registry_get_facing(registry, id, NULL))
		return 0;
	/* the view looks along (-sin yaw, -cos yaw); the front looks back */
	yaw = yaw_degrees * G_PI / 180.0;
	facing = lrg_voxel_facing_toward(sin(yaw), cos(yaw));
	return lrg_voxel_block_registry_state_with_facing(registry, id, 0, facing);
}

/**
 * craft_blocks_hangs:
 * @registry: the block registry
 * @id: a block
 *
 * Returns: whether it may be fixed to a wall or a ceiling (0.126): then the
 *   client says what it is set against
 */
gboolean
craft_blocks_hangs(
	LrgVoxelBlockRegistry *registry,
	guint16                id
){
	const gchar *name;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), FALSE);
	name = lrg_voxel_block_registry_get_name(registry, id);
	return g_strcmp0(name, "gplstone_lever") == 0 || g_strcmp0(name, "gplstone_button") == 0;
}

/**
 * craft_blocks_laid_as:
 * @registry: the block registry
 * @id: the block that is set down
 * @against: which side of its cell it was set against: 0 east, 1 west, 2
 *   above, 3 below, 4 south, 5 north, or %CRAFT_BLOCKS_AGAINST_NOTHING
 * @yaw_degrees: where who sets it down looks
 * @pitch_degrees: and how far up (positive) or down
 * @state: (inout): its state, as craft_blocks_placed_state() gives it
 *
 * Some blocks are others on a wall than on the floor, or pointing up (0.126):
 * levers, buttons and pistons.  The client foresees with this and the server
 * decides with it.
 *
 * Returns: what is laid, @id itself for most
 */
guint16
craft_blocks_laid_as(
	LrgVoxelBlockRegistry *registry,
	guint16                id,
	guint                  against,
	gdouble                yaw_degrees,
	gdouble                pitch_degrees,
	guint16               *state
){
	static const gint out_of[6][2] = { { -1, 0 }, { 1, 0 }, { 0, 0 }, { 0, 0 }, { 0, -1 }, { 0, 1 } };
	const gchar *name;
	const gchar *suffix = NULL;
	g_autofree gchar *other = NULL;
	guint16 laid;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), id);
	g_return_val_if_fail(state != NULL, id);
	name = lrg_voxel_block_registry_get_name(registry, id);
	if (craft_blocks_hangs(registry, id))
		suffix = (against == 2) ? "_ceiling" : (against < 6 && against != 3) ? "_wall" : NULL;
	/* (its face to who sets it down, as with everything that looks one way) */
	else if (g_strcmp0(name, "gplstone_piston") == 0 || g_strcmp0(name, "gplstone_sticky_piston") == 0)
		suffix = (pitch_degrees < -50.0) ? "_up" : (pitch_degrees > 50.0) ? "_down" : NULL;
	if (suffix == NULL)
		return id;
	other = g_strconcat(name, suffix, NULL);
	laid = lrg_voxel_block_registry_lookup(registry, other);
	if (laid == LRG_VOXEL_AIR)
		return id;
	*state = craft_blocks_placed_state(registry, laid, yaw_degrees);
	if (against < 6 && (out_of[against][0] != 0 || out_of[against][1] != 0) && craft_blocks_hangs(registry, id))
		*state = lrg_voxel_block_registry_state_with_facing(registry, laid, 0, lrg_voxel_facing_toward(out_of[against][0], out_of[against][1]));
	return laid;
}

/**
 * craft_blocks_item_block:
 * @registry: the block registry
 * @id: a block
 *
 * Returns: the block somebody carries who picks this one: the lever for one
 *   on a wall, the piston for its head; @id itself for most
 */
guint16
craft_blocks_item_block(
	LrgVoxelBlockRegistry *registry,
	guint16                id
){
	static const gchar *const plain[] = { "gplstone_lever", "gplstone_button", "gplstone_sticky_piston", "gplstone_piston", NULL };
	const gchar *name;
	guint i;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), id);
	name = lrg_voxel_block_registry_get_name(registry, id);
	for (i = 0; name != NULL && plain[i] != NULL; i++)
		if (g_str_has_prefix(name, plain[i]))
			return lrg_voxel_block_registry_lookup(registry, plain[i]);
	return id;
}

/**
 * craft_blocks_is_replaceable:
 * @registry: the block registry
 * @id: a block id
 *
 * Whether placing a block may simply replace @id: air, fluids, and low
 * plants (tall grass, ferns, dead bushes).  The client aims a placement
 * at such a block itself instead of beside it, and the server agrees.
 *
 * Returns: %TRUE when @id gives way to a placed block
 */
gboolean
craft_blocks_is_replaceable(
	LrgVoxelBlockRegistry *registry,
	guint16                id
){
	const gchar *name;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), FALSE);
	if (id == LRG_VOXEL_AIR || lrg_voxel_block_registry_get_render_mode(registry, id) == LRG_VOXEL_RENDER_LIQUID)
		return TRUE;
	name = lrg_voxel_block_registry_get_name(registry, id);
	return g_strcmp0(name, "tall_grass") == 0 || g_strcmp0(name, "fern") == 0 || g_strcmp0(name, "dead_bush") == 0;
}
