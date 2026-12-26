/* craft-camper.c - camper interiors (0.60): data/campers.yaml layouts and
 * the moving voxel grids made from them
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A layout is a stack of layers (y up), each a list of rows (z from the
 * front), each a string (x from the left), every character a block from
 * the legend. Building one writes the blocks into a new LrgVoxelGrid and
 * turns the facing blocks: a fitting faces the aisle next to it, a door
 * faces out of the camper. Loading checks every row's length against the
 * layout's size and every legend name against the block registry, so a
 * bad layout is refused when the server starts, not when a camper is
 * placed.
 */

#include "librecraft.h"

#include <string.h>
#include <yaml-glib.h>

#define MAX_EDGE     (LRG_VOXEL_GRID_MAX_EDGE)
#define MAX_LAYOUTS  (64)
#define FACING_SHIFT (8)

typedef struct
{
	gchar   *name;
	guint    size[3];
	guint16 *cells;   /* (owned) block ids, x fastest, then z, then y */
} Layout;

struct _CraftCamperTable
{
	LrgVoxelBlockRegistry *registry;  /* (owned) */
	GPtrArray             *layouts;   /* (element-type Layout) */
};

/* the fixture each block name stands for */
static const struct
{
	const gchar        *block;
	CraftCamperFixture  fixture;
} fixtures[] = {
	{ "camper_bed", CRAFT_CAMPER_FIXTURE_BED },
	{ "camper_cabinet", CRAFT_CAMPER_FIXTURE_STORAGE },
	{ "camper_fridge", CRAFT_CAMPER_FIXTURE_STORAGE },
	{ "camper_stove", CRAFT_CAMPER_FIXTURE_STOVE },
	{ "camper_sink", CRAFT_CAMPER_FIXTURE_SINK },
	{ "camper_workbench", CRAFT_CAMPER_FIXTURE_WORKBENCH },
	{ "camper_panel", CRAFT_CAMPER_FIXTURE_PANEL },
	{ "camper_generator", CRAFT_CAMPER_FIXTURE_GENERATOR },
	{ "camper_battery", CRAFT_CAMPER_FIXTURE_PANEL },
	{ "camper_water_tank", CRAFT_CAMPER_FIXTURE_PANEL },
	{ "camper_climate", CRAFT_CAMPER_FIXTURE_CLIMATE },
	{ "camper_door", CRAFT_CAMPER_FIXTURE_DOOR },
	{ "camper_door_open", CRAFT_CAMPER_FIXTURE_DOOR },
	{ "camper_seat", CRAFT_CAMPER_FIXTURE_SEAT },
	/* railway cars (0.74) */
	{ "car_door", CRAFT_CAMPER_FIXTURE_DOOR },
	{ "car_door_open", CRAFT_CAMPER_FIXTURE_DOOR },
	{ "car_armour_door", CRAFT_CAMPER_FIXTURE_DOOR },
	{ "car_armour_door_open", CRAFT_CAMPER_FIXTURE_DOOR },
	{ "car_battery_bank", CRAFT_CAMPER_FIXTURE_PANEL },
	{ "car_planter", CRAFT_CAMPER_FIXTURE_PLANTER },
};

/* the doors, shut and open */
static const gchar *const doors[][2] = {
	{ "camper_door", "camper_door_open" },
	{ "car_door", "car_door_open" },
	{ "car_armour_door", "car_armour_door_open" },
};

/* what faces out of the camper in a layout, not to the aisle, besides doors */
static const gchar *const outward[] = { "car_wall_steel", "car_wall_red" };

/* the blocks that are the camper itself: never broken, never replaced */
static const gchar *const shell[] = {
	"camper_siding", "camper_stripe", "camper_roof", "camper_floor", "camper_window",
	"camper_wheel", "camper_hitch", "camper_dash",
	"car_wall_wood", "car_wall_boards", "car_wall_armour", "car_slit", "car_wall_red", "car_wall_steel",
	"car_roof", "car_floor", "car_deck", "car_glass", "car_doorway",
};

static void
layout_free(
	gpointer data
){
	Layout *l = data;

	g_free(l->name);
	g_free(l->cells);
	g_free(l);
}

/* cell: the index of (x, y, z) in a layout */
static gsize
cell(
	const Layout *l,
	guint         x,
	guint         y,
	guint         z
){
	return ((gsize)y * l->size[2] + z) * l->size[0] + x;
}

/* load_layout:
 * One layout from its mapping, or NULL (with @error) when it is malformed. */
static Layout *
load_layout(
	CraftCamperTable  *self,
	const gchar       *path,
	const gchar       *name,
	YamlMapping       *m,
	GHashTable        *legend,
	GError           **error
){
	Layout *l;
	YamlSequence *size = yaml_mapping_get_sequence_member(m, "size");
	YamlSequence *layers = yaml_mapping_get_sequence_member(m, "layers");
	guint a;
	guint y;

	if (size == NULL || yaml_sequence_get_length(size) != 3 || layers == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: camper %s needs size: [x, y, z] and layers", path, name);
		return NULL;
	}
	l = g_new0(Layout, 1);
	l->name = g_strdup(name);
	for (a = 0; a < 3; a++)
	{
		gint64 v = yaml_sequence_get_int_element(size, a);

		if (v < 1 || v > MAX_EDGE)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: camper %s: each size is 1..%d", path, name, MAX_EDGE);
			layout_free(l);
			return NULL;
		}
		l->size[a] = (guint)v;
	}
	if (yaml_sequence_get_length(layers) != l->size[1])
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: camper %s has %u layers, its size says %u", path, name,
		            yaml_sequence_get_length(layers), l->size[1]);
		layout_free(l);
		return NULL;
	}
	l->cells = g_new0(guint16, (gsize)l->size[0] * l->size[1] * l->size[2]);
	for (y = 0; y < l->size[1]; y++)
	{
		YamlNode *ln = yaml_sequence_get_element(layers, y);
		YamlSequence *rows = (ln != NULL && yaml_node_get_node_type(ln) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(ln) : NULL;
		guint z;

		if (rows == NULL || yaml_sequence_get_length(rows) != l->size[2])
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: camper %s: layer %u needs %u rows", path, name, y,
			            l->size[2]);
			layout_free(l);
			return NULL;
		}
		for (z = 0; z < l->size[2]; z++)
		{
			const gchar *row = yaml_sequence_get_string_element(rows, z);
			guint x;

			if (row == NULL || strlen(row) != l->size[0])
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: camper %s: layer %u row %u needs %u cells", path,
				            name, y, z, l->size[0]);
				layout_free(l);
				return NULL;
			}
			for (x = 0; x < l->size[0]; x++)
			{
				gpointer id;

				if (row[x] == '.')
					continue;
				if (!g_hash_table_lookup_extended(legend, GINT_TO_POINTER((gint)(guchar)row[x]), NULL, &id))
				{
					g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: camper %s: '%c' is not in the legend", path,
					            name, row[x]);
					layout_free(l);
					return NULL;
				}
				l->cells[cell(l, x, y, z)] = (guint16)GPOINTER_TO_UINT(id);
			}
		}
	}
	(void)self;
	return l;
}

/* load_file: a file's layouts into the table; none without the file */
static gboolean
load_file(
	CraftCamperTable *self,
	const gchar      *data_dir,
	const gchar      *file,
	GError          **error
){
	g_autofree gchar *path = g_build_filename(data_dir != NULL ? data_dir : craft_get_data_dir(), file, NULL);
	LrgVoxelBlockRegistry *registry = self->registry;
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	g_autoptr(GHashTable) legend = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlMapping *lm;
	YamlMapping *cm;
	guint i;

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	lm = (top != NULL) ? yaml_mapping_get_mapping_member(top, "legend") : NULL;
	cm = (top != NULL) ? yaml_mapping_get_mapping_member(top, "campers") : NULL;
	if (lm == NULL || cm == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: needs legend: and campers:", path);
		return FALSE;
	}

	/* the legend: one character, one block the registry knows */
	legend = g_hash_table_new(g_direct_hash, g_direct_equal);
	for (i = 0; i < yaml_mapping_get_size(lm); i++)
	{
		const gchar *key = yaml_mapping_get_key(lm, i);
		const gchar *block = yaml_mapping_get_string_member(lm, key);
		guint16 id = (block != NULL) ? lrg_voxel_block_registry_lookup(registry, block) : LRG_VOXEL_AIR;

		if (key == NULL || strlen(key) != 1 || key[0] == '.' || id == LRG_VOXEL_AIR)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: legend %s: one character for a known block", path,
			            key != NULL ? key : "?");
			return FALSE;
		}
		g_hash_table_insert(legend, GINT_TO_POINTER((gint)(guchar)key[0]), GUINT_TO_POINTER((guint)id));
	}

	/* the layouts */
	for (i = 0; i < yaml_mapping_get_size(cm) && self->layouts->len < MAX_LAYOUTS; i++)
	{
		const gchar *name = yaml_mapping_get_key(cm, i);
		YamlMapping *m = yaml_mapping_get_mapping_member(cm, name);
		Layout *l;

		if (m == NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: camper %s is no mapping", path, name);
			return FALSE;
		}
		l = load_layout(self, path, name, m, legend, error);
		if (l == NULL)
			return FALSE;
		g_ptr_array_add(self->layouts, l);
	}
	return TRUE;
}

/**
 * craft_camper_table_add_dir: (skip)
 * @self: a table
 * @dir: the directory car-rooms.yaml is in (a mod's, 0.81)
 * @error: return location for a #GError
 *
 * Adds a file's car rooms.  A name there already, or any other mistake,
 * is an error, and nothing was added.
 *
 * Returns: whether the file was right, or not there
 */
gboolean
craft_camper_table_add_dir(
	CraftCamperTable  *self,
	const gchar       *dir,
	GError           **error
){
	guint before;
	guint i;

	g_return_val_if_fail(self != NULL && dir != NULL, FALSE);
	before = self->layouts->len;
	if (!load_file(self, dir, "car-rooms.yaml", error))
	{
		g_ptr_array_set_size(self->layouts, (gint)before);
		return FALSE;
	}
	for (i = before; i < self->layouts->len; i++)
	{
		const gchar *name = ((Layout *)g_ptr_array_index(self->layouts, i))->name;
		guint k;

		for (k = 0; k < i; k++)
			if (g_strcmp0(((Layout *)g_ptr_array_index(self->layouts, k))->name, name) == 0)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s/car-rooms.yaml: there is a room called %s already", dir, name);
				g_ptr_array_set_size(self->layouts, (gint)before);
				return FALSE;
			}
	}
	return TRUE;
}

/**
 * craft_camper_table_load: (skip)
 * @data_dir: (nullable): where campers.yaml, car-rooms.yaml and ship.yaml
 *   are (the data directory)
 * @registry: the blocks
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the layouts of campers, of
 *   railway cars and of the ship's sections (none of a file that is not there), or %NULL when one is
 *   malformed
 */
CraftCamperTable *
craft_camper_table_load(
	const gchar            *data_dir,
	LrgVoxelBlockRegistry  *registry,
	GError                **error
){
	g_autoptr(CraftCamperTable) self = NULL;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), NULL);

	self = g_new0(CraftCamperTable, 1);
	self->registry = g_object_ref(registry);
	self->layouts = g_ptr_array_new_with_free_func(layout_free);
	if (!load_file(self, data_dir, "campers.yaml", error) || !load_file(self, data_dir, "car-rooms.yaml", error) ||
	    !load_file(self, data_dir, "ship.yaml", error))
		return NULL;
	return g_steal_pointer(&self);
}

/**
 * craft_camper_table_free: (skip)
 * @self: (nullable): a table
 */
void
craft_camper_table_free(
	CraftCamperTable *self
){
	if (self == NULL)
		return;
	g_clear_object(&self->registry);
	g_clear_pointer(&self->layouts, g_ptr_array_unref);
	g_free(self);
}

/**
 * craft_camper_table_get_count: (skip)
 * @self: a table
 *
 * Returns: how many layouts it has
 */
guint
craft_camper_table_get_count(
	CraftCamperTable *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->layouts->len;
}

static Layout *
find(
	CraftCamperTable *self,
	const gchar      *name
){
	guint i;

	for (i = 0; name != NULL && i < self->layouts->len; i++)
	{
		Layout *l = g_ptr_array_index(self->layouts, i);

		if (g_strcmp0(l->name, name) == 0)
			return l;
	}
	return NULL;
}

/**
 * craft_camper_table_has: (skip)
 * @self: a table
 * @name: a layout's name
 *
 * Returns: whether it has the layout
 */
gboolean
craft_camper_table_has(
	CraftCamperTable *self,
	const gchar      *name
){
	g_return_val_if_fail(self != NULL, FALSE);
	return find(self, name) != NULL;
}

/* facing_toward:
 * The facing (0 north/-Z, 1 east/+X, 2 south/+Z, 3 west/-X) of a cell of
 * @l toward its first horizontal neighbour that is air inside the layout
 * (@outward: outside it), or 0. */
static guint
facing_toward(
	const Layout *l,
	guint         x,
	guint         y,
	guint         z,
	gboolean      outward
){
	static const gint dir[4][2] = { { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 } };
	guint f;

	for (f = 0; f < 4; f++)
	{
		gint nx = (gint)x + dir[f][0];
		gint nz = (gint)z + dir[f][1];
		gboolean inside = nx >= 0 && nz >= 0 && (guint)nx < l->size[0] && (guint)nz < l->size[2];

		if (outward ? !inside : (inside && l->cells[cell(l, (guint)nx, y, (guint)nz)] == LRG_VOXEL_AIR))
			return f;
	}
	return 0;
}

/* at_the_wheel: a seat with a dashboard before it (towards the front, -Z) */
static gboolean
at_the_wheel(
	LrgVoxelBlockRegistry *registry,
	const Layout          *l,
	guint                  x,
	guint                  y,
	guint                  z,
	guint16                id
){
	const gchar *before;

	if (z == 0 || craft_camper_fixture_of(registry, id) != CRAFT_CAMPER_FIXTURE_SEAT)
		return FALSE;
	before = lrg_voxel_block_registry_get_name(registry, l->cells[cell(l, x, y, z - 1)]);
	return before != NULL && g_str_has_suffix(before, "_dash");
}

/* faces_out: a door, or a wall painted on its outside */
static gboolean
faces_out(
	LrgVoxelBlockRegistry *registry,
	guint16                id
){
	const gchar *name = lrg_voxel_block_registry_get_name(registry, id);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(outward); i++)
		if (g_strcmp0(name, outward[i]) == 0)
			return TRUE;
	return craft_camper_door_of(registry, id, NULL, NULL);
}

/**
 * craft_camper_table_build: (skip)
 * @self: a table
 * @name: a layout's name
 *
 * Makes a camper's interior from its layout: a new grid of the layout's
 * size with its blocks, the facing blocks turned (fittings to the aisle,
 * doors out). Its pivot is the centre of its bottom.
 *
 * Returns: (transfer full) (nullable): the grid, or %NULL for an unknown
 *   layout
 */
LrgVoxelGrid *
craft_camper_table_build(
	CraftCamperTable *self,
	const gchar      *name
){
	Layout *l;
	LrgVoxelGrid *grid;
	LrgVoxelWorld *w;
	guint x;
	guint y;
	guint z;

	g_return_val_if_fail(self != NULL, NULL);

	l = find(self, name);
	if (l == NULL)
		return NULL;
	grid = lrg_voxel_grid_new(self->registry, l->size[0], l->size[1], l->size[2], 1.0f);
	if (grid == NULL)
		return NULL;
	w = lrg_voxel_grid_get_world(grid);
	lrg_voxel_world_begin_batch(w);
	for (y = 0; y < l->size[1]; y++)
		for (z = 0; z < l->size[2]; z++)
			for (x = 0; x < l->size[0]; x++)
			{
				guint16 id = l->cells[cell(l, x, y, z)];
				guint16 state = 0;

				if (id == LRG_VOXEL_AIR)
					continue;
				/* (0.97) a seat at the wheel faces the way it drives, not the aisle */
				if (at_the_wheel(self->registry, l, x, y, z, id))
					state = 0;
				else if (lrg_voxel_block_registry_facing_of(self->registry, id, (guint16)(1u << FACING_SHIFT)) != 0)
					state = (guint16)(facing_toward(l, x, y, z, faces_out(self->registry, id)) << FACING_SHIFT);
				lrg_voxel_grid_set_voxel(grid, (gint)x, (gint)y, (gint)z, id, state);
			}
	lrg_voxel_world_end_batch(w);
	return grid;
}

/**
 * craft_camper_fixture_of: (skip)
 * @registry: the blocks
 * @id: a block
 *
 * Returns: what using it inside a camper does
 */
CraftCamperFixture
craft_camper_fixture_of(
	LrgVoxelBlockRegistry *registry,
	guint16                id
){
	const gchar *name;
	guint i;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), CRAFT_CAMPER_FIXTURE_NONE);

	name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(registry, id) : NULL;
	for (i = 0; name != NULL && i < G_N_ELEMENTS(fixtures); i++)
		if (g_strcmp0(fixtures[i].block, name) == 0)
			return fixtures[i].fixture;
	return CRAFT_CAMPER_FIXTURE_NONE;
}

/**
 * craft_camper_door_of: (skip)
 * @registry: the blocks
 * @id: a block
 * @out_shut: (out) (optional): that door shut
 * @out_open: (out) (optional): that door open
 *
 * Returns: whether the block is a camper's or a railway car's door
 */
gboolean
craft_camper_door_of(
	LrgVoxelBlockRegistry *registry,
	guint16                id,
	guint16               *out_shut,
	guint16               *out_open
){
	const gchar *name;
	guint i;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), FALSE);

	name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(registry, id) : NULL;
	for (i = 0; name != NULL && i < G_N_ELEMENTS(doors); i++)
	{
		if (g_strcmp0(name, doors[i][0]) != 0 && g_strcmp0(name, doors[i][1]) != 0)
			continue;
		if (out_shut != NULL)
			*out_shut = lrg_voxel_block_registry_lookup(registry, doors[i][0]);
		if (out_open != NULL)
			*out_open = lrg_voxel_block_registry_lookup(registry, doors[i][1]);
		return TRUE;
	}
	return FALSE;
}

/**
 * craft_camper_is_shell: (skip)
 * @registry: the blocks
 * @id: a block
 *
 * Returns: whether it is part of the camper itself (its walls, floor,
 *   roof, windows, wheels): never broken nor replaced from inside
 */
gboolean
craft_camper_is_shell(
	LrgVoxelBlockRegistry *registry,
	guint16                id
){
	const gchar *name;
	guint i;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), FALSE);

	name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(registry, id) : NULL;
	for (i = 0; name != NULL && i < G_N_ELEMENTS(shell); i++)
		if (g_strcmp0(shell[i], name) == 0)
			return TRUE;
	return FALSE;
}
