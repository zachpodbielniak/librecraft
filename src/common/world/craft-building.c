/* craft-building.c - buildings drawn block by block, for mods and lrgeditor
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The city generator builds most of its buildings from a recipe: walls of
 * this, a kitchen there (craft-overworld-city.c).  A drawn building
 * (0.81) is the other way: every block of it, written down.  A mod's
 * buildings/NAME.yaml (docs/modding/buildings.org):
 *
 *   name: corner_kiosk
 *   like: convenience      # who works there
 *   zones: [commercial, downtown]
 *   weight: 6
 *   size: [7, 5, 6]        # along the street, up, back from it
 *   door: [3, 0]
 *   legend:
 *     b: bricks
 *     S: { block: snack_shelf, face: left, loot: convenience }
 *   layers:                # from the floor slab up; rows from the street back
 *     - ["bbbbbbb", …]
 *
 * `.` is air (whatever stood there goes), a space leaves what is there.
 *
 * Coordinates are the generator's own building frame: u along the street,
 * v back from it, so that one drawing serves every side of every street.
 * craft_building_capture() reads one out of a world by the same frame, so
 * placing it with the same front gives back exactly the blocks taken.
 */

#include "librecraft.h"
#include "craft-overworld-city-private.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

#define MAX_LEGEND (90)

G_DEFINE_BOXED_TYPE(CraftBuilding, craft_building, craft_building_copy, craft_building_free)

static const gchar *const face_names[] = { "street", "back", "left", "right", NULL };

/* (u, v) steps of each face */
static const gint face_steps[4][2] = { { 0, -1 }, { 0, 1 }, { -1, 0 }, { 1, 0 } };

/**
 * craft_building_copy:
 * @self: a building
 *
 * Returns: (transfer full): a copy
 */
CraftBuilding *
craft_building_copy(
	const CraftBuilding *self
){
	CraftBuilding *c;

	g_return_val_if_fail(self != NULL, NULL);
	c = g_new0(CraftBuilding, 1);
	*c = *self;
	c->name = g_strdup(self->name);
	c->like = g_strdup(self->like);
	c->zones = g_strdupv(self->zones);
	c->cells = g_memdup2(self->cells, sizeof(CraftBuildingCell) * (gsize)(self->size[0] * self->size[1] * self->size[2]));
	return c;
}

/**
 * craft_building_free:
 * @self: (nullable) (transfer full): a building
 */
void
craft_building_free(
	CraftBuilding *self
){
	if (self == NULL)
		return;
	g_free(self->name);
	g_free(self->like);
	g_strfreev(self->zones);
	g_free(self->cells);
	g_free(self);
}

/**
 * craft_building_cell: (skip)
 * @self: a building
 * @u: blocks from its left, seen from the street
 * @y: layers up from its floor slab
 * @v: blocks back from its front
 *
 * Returns: (transfer none) (nullable): the block there; %NULL outside it
 */
CraftBuildingCell *
craft_building_cell(
	const CraftBuilding *self,
	gint                 u,
	gint                 y,
	gint                 v
){
	if (u < 0 || y < 0 || v < 0 || u >= self->size[0] || y >= self->size[1] || v >= self->size[2])
		return NULL;
	return &self->cells[(y * self->size[2] + v) * self->size[0] + u];
}

/* a name for a file, a YAML scalar and a chat line: 1-48 of a-z, 0-9 and _ */
static gboolean
plain_name(
	const gchar *s
){
	gsize i;

	if (s == NULL || *s == '\0' || strlen(s) > 48)
		return FALSE;
	for (i = 0; s[i] != '\0'; i++)
		if (!g_ascii_islower(s[i]) && !g_ascii_isdigit(s[i]) && s[i] != '_')
			return FALSE;
	return TRUE;
}

static gboolean
bad(
	GError      **error,
	const gchar  *path,
	const gchar  *format,
	...
) G_GNUC_PRINTF(3, 4);

static gboolean
bad(
	GError      **error,
	const gchar  *path,
	const gchar  *format,
	...
){
	g_autofree gchar *text = NULL;
	va_list args;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: %s", path, text);
	return FALSE;
}

static const gchar *
text_of(
	YamlMapping *m,
	const gchar *key
){
	return yaml_mapping_has_member(m, key) ? yaml_mapping_get_string_member(m, key) : NULL;
}

/* exactly @n whole numbers of a list, each in [@lo, @hi] */
static gboolean
numbers(
	YamlMapping *m,
	const gchar *key,
	gint        *out,
	guint        n,
	gint         lo,
	gint         hi
){
	YamlSequence *s = yaml_mapping_has_member(m, key) ? yaml_mapping_get_sequence_member(m, key) : NULL;
	guint i;

	if (s == NULL || yaml_sequence_get_length(s) != n)
		return FALSE;
	for (i = 0; i < n; i++)
	{
		gint64 v = yaml_sequence_get_int_element(s, i);

		if (v < lo || v > hi)
			return FALSE;
		out[i] = (gint)v;
	}
	return TRUE;
}

/* one legend entry: a block's name, or a mapping with its face, loot and state */
static gboolean
load_legend(
	YamlNode               *n,
	LrgVoxelBlockRegistry  *registry,
	CraftBuildingCell      *out,
	const gchar            *path,
	const gchar            *key,
	GError                **error
){
	YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
	const gchar *block = (m != NULL) ? text_of(m, "block")
	                     : (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_string(n) : NULL;
	const gchar *text;

	memset(out, 0, sizeof *out);
	out->block = (block != NULL) ? lrg_voxel_block_registry_lookup(registry, block) : LRG_VOXEL_AIR;
	if (out->block == LRG_VOXEL_AIR)
		return bad(error, path, "legend %s: no block called %s", key, block != NULL ? block : "(none)");
	if (m == NULL)
		return TRUE;
	text = text_of(m, "face");
	if (text != NULL)
	{
		guint i;

		for (i = 0; face_names[i] != NULL; i++)
			if (g_strcmp0(face_names[i], text) == 0)
				break;
		if (face_names[i] == NULL)
			return bad(error, path, "legend %s: face is street, back, left or right, not %s", key, text);
		out->face = (guint8)i;
	}
	text = text_of(m, "loot");
	if (text != NULL)
	{
		out->state = city_loot_index(text);
		if (out->state == 0)
			return bad(error, path, "legend %s: no loot table called %s", key, text);
	}
	else if (yaml_mapping_has_member(m, "state"))
	{
		gint64 v = yaml_mapping_get_int_member(m, "state");

		if (v < 0 || v > 255)
			return bad(error, path, "legend %s: state is 0 to 255", key);
		out->state = (guint8)v;
	}
	return TRUE;
}

/**
 * craft_building_load:
 * @path: (type filename): a building's file
 * @registry: the blocks
 * @error: return location for a #GError
 *
 * Reads a drawn building.  A block, a face or a loot table there is not,
 * a row of the wrong length or a missing key is an error that says where.
 *
 * Returns: (transfer full) (nullable): the building
 */
CraftBuilding *
craft_building_load(
	const gchar            *path,
	LrgVoxelBlockRegistry  *registry,
	GError                **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(CraftBuilding) self = NULL;
	g_autofree CraftBuildingCell *legend = g_new0(CraftBuildingCell, 256);
	gboolean known[256];
	YamlNode *root;
	YamlMapping *top;
	YamlMapping *lm;
	YamlSequence *seq;
	gint y;
	guint i;

	g_return_val_if_fail(path != NULL && LRG_IS_VOXEL_BLOCK_REGISTRY(registry), NULL);
	if (!yaml_parser_load_from_file(parser, path, error))
	{
		g_prefix_error(error, "%s: ", path);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (top == NULL)
	{
		bad(error, path, "not a mapping");
		return NULL;
	}
	self = g_new0(CraftBuilding, 1);

	/* 1. what and where */
	self->name = g_strdup(text_of(top, "name"));
	if (!plain_name(self->name))
	{
		bad(error, path, "its name must be 1 to 48 of a-z, 0-9 and _");
		return NULL;
	}
	self->like = g_strdup(text_of(top, "like") != NULL ? text_of(top, "like") : "house");
	if (!g_strv_contains(craft_building_get_likes(), self->like))
	{
		bad(error, path, "it cannot be like %s", self->like);
		return NULL;
	}
	{
		g_autoptr(GPtrArray) zones = g_ptr_array_new_with_free_func(g_free);

		seq = yaml_mapping_has_member(top, "zones") ? yaml_mapping_get_sequence_member(top, "zones") : NULL;
		for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq); i++)
		{
			const gchar *z = yaml_sequence_get_string_element(seq, i);

			if (z == NULL || !g_strv_contains(craft_building_get_zones(), z))
			{
				bad(error, path, "there is no zone called %s", z != NULL ? z : "(none)");
				return NULL;
			}
			g_ptr_array_add(zones, g_strdup(z));
		}
		g_ptr_array_add(zones, NULL);
		self->zones = (gchar **)g_ptr_array_steal(zones, NULL);
	}
	self->weight = yaml_mapping_has_member(top, "weight") ? yaml_mapping_get_double_member(top, "weight") : 1.0;
	if (!isfinite(self->weight) || self->weight < 0.0 || self->weight > 1000.0)
	{
		bad(error, path, "weight is 0 to 1000");
		return NULL;
	}
	if (!numbers(top, "size", self->size, 3, 1, CRAFT_BUILDING_MAX_HEIGHT) ||
	    self->size[0] < 5 || self->size[2] < 5 || self->size[1] < 3 ||
	    self->size[0] > CRAFT_BUILDING_MAX_SIDE || self->size[2] > CRAFT_BUILDING_MAX_SIDE)
	{
		bad(error, path, "size is [along the street 5-%d, up 3-%d, back 5-%d]", CRAFT_BUILDING_MAX_SIDE,
		    CRAFT_BUILDING_MAX_HEIGHT, CRAFT_BUILDING_MAX_SIDE);
		return NULL;
	}
	self->floors = yaml_mapping_has_member(top, "floors") ? (gint)CLAMP(yaml_mapping_get_int_member(top, "floors"), 1, 20) : 1;
	self->floor_height = yaml_mapping_has_member(top, "floor_height")
	                     ? (gint)CLAMP(yaml_mapping_get_int_member(top, "floor_height"), 3, 12)
	                     : MAX(3, self->size[1] / self->floors);
	self->door[0] = self->size[0] / 2;
	if (yaml_mapping_has_member(top, "door") &&
	    (!numbers(top, "door", self->door, 2, 0, CRAFT_BUILDING_MAX_SIDE) || self->door[0] >= self->size[0] || self->door[1] >= self->size[2]))
	{
		bad(error, path, "door is [from the left, back from the street], inside the building");
		return NULL;
	}

	/* 2. the legend */
	memset(known, 0, sizeof known);
	known['.'] = TRUE;
	known[' '] = TRUE;
	legend[' '].keep = 1;
	lm = yaml_mapping_has_member(top, "legend") ? yaml_mapping_get_mapping_member(top, "legend") : NULL;
	for (i = 0; lm != NULL && i < yaml_mapping_get_size(lm); i++)
	{
		const gchar *key = yaml_mapping_get_key(lm, i);

		if (key == NULL || strlen(key) != 1 || !g_ascii_isgraph(key[0]) || key[0] == '.')
		{
			bad(error, path, "legend %s: a key is one printed character, not a dot", key != NULL ? key : "?");
			return NULL;
		}
		if (!load_legend(yaml_mapping_get_value(lm, i), registry, &legend[(guchar)key[0]], path, key, error))
			return NULL;
		known[(guchar)key[0]] = TRUE;
	}

	/* 3. the layers */
	self->cells = g_new0(CraftBuildingCell, (gsize)(self->size[0] * self->size[1] * self->size[2]));
	seq = yaml_mapping_has_member(top, "layers") ? yaml_mapping_get_sequence_member(top, "layers") : NULL;
	if (seq == NULL || (gint)yaml_sequence_get_length(seq) != self->size[1])
	{
		bad(error, path, "it needs %d layers", self->size[1]);
		return NULL;
	}
	for (y = 0; y < self->size[1]; y++)
	{
		YamlSequence *rows = yaml_sequence_get_sequence_element(seq, (guint)y);
		gint v;

		if (rows == NULL || (gint)yaml_sequence_get_length(rows) != self->size[2])
		{
			bad(error, path, "layer %d needs %d rows", y, self->size[2]);
			return NULL;
		}
		for (v = 0; v < self->size[2]; v++)
		{
			const gchar *row = yaml_sequence_get_string_element(rows, (guint)v);
			gint u;

			if (row == NULL || (gint)strlen(row) != self->size[0])
			{
				bad(error, path, "layer %d, row %d needs %d characters", y, v, self->size[0]);
				return NULL;
			}
			for (u = 0; u < self->size[0]; u++)
			{
				if (!known[(guchar)row[u]])
				{
					bad(error, path, "layer %d, row %d: the legend has no %c", y, v, g_ascii_isprint(row[u]) ? row[u] : '?');
					return NULL;
				}
				*craft_building_cell(self, u, y, v) = legend[(guchar)row[u]];
			}
		}
	}
	return g_steal_pointer(&self);
}

/**
 * craft_building_to_yaml:
 * @self: a building
 * @registry: the blocks
 *
 * Returns: (transfer full): the building as craft_building_load() reads it;
 *   the same building always gives the same text
 */
gchar *
craft_building_to_yaml(
	const CraftBuilding    *self,
	LrgVoxelBlockRegistry  *registry
){
	static const gchar keys[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+*=%$^~/<>()_;!?|";
	GString *out = g_string_new(NULL);
	g_autoptr(GString) layers = g_string_new(NULL);
	CraftBuildingCell used[MAX_LEGEND];
	guint n_used = 0;
	gint y;
	guint i;

	g_return_val_if_fail(self != NULL && LRG_IS_VOXEL_BLOCK_REGISTRY(registry), NULL);
	g_string_append_printf(out, "# A drawn building (docs/modding/buildings.org).\nname: %s\nlike: %s\nzones: [", self->name, self->like);
	for (i = 0; self->zones != NULL && self->zones[i] != NULL; i++)
		g_string_append_printf(out, "%s%s", i > 0 ? ", " : "", self->zones[i]);
	{
		gchar weight[G_ASCII_DTOSTR_BUF_SIZE];

		g_ascii_formatd(weight, sizeof weight, "%g", self->weight);
		g_string_append_printf(out, "]\nweight: %s\nsize: [%d, %d, %d]\nfloors: %d\nfloor_height: %d\ndoor: [%d, %d]\n", weight,
		                       self->size[0], self->size[1], self->size[2], self->floors, self->floor_height, self->door[0], self->door[1]);
	}
	/* the layers name the legend as they go: keys in the order things appear */
	for (y = 0; y < self->size[1]; y++)
	{
		gint v;

		g_string_append(layers, "  - [");
		for (v = 0; v < self->size[2]; v++)
		{
			gint u;

			g_string_append(layers, v == 0 ? "\"" : (v % 4 == 0) ? ",\n     \"" : ", \"");
			for (u = 0; u < self->size[0]; u++)
			{
				const CraftBuildingCell *c = craft_building_cell(self, u, y, v);

				if (c->keep)
					g_string_append_c(layers, ' ');
				else if (c->block == LRG_VOXEL_AIR)
					g_string_append_c(layers, '.');
				else
				{
					for (i = 0; i < n_used; i++)
						if (used[i].block == c->block && used[i].face == c->face && used[i].state == c->state)
							break;
					if (i == n_used && n_used < sizeof keys - 1 && n_used < MAX_LEGEND)
						used[n_used++] = *c;
					/* (craft_building_capture() refuses more kinds than there are keys) */
					g_string_append_c(layers, (i < n_used) ? keys[i] : '.');
				}
			}
			g_string_append_c(layers, '"');
		}
		g_string_append(layers, "]\n");
	}
	g_string_append(out, "legend:\n");
	for (i = 0; i < n_used; i++)
	{
		const gchar *name = lrg_voxel_block_registry_get_name(registry, used[i].block);
		gboolean faces = lrg_voxel_block_registry_get_facing(registry, used[i].block, NULL);
		const gchar *const *loot = craft_building_get_loot_tables();
		guint n_loot = g_strv_length((gchar **)loot);
		gboolean holds = city_block_has_loot(registry, used[i].block);

		if (!faces && used[i].state == 0)
			g_string_append_printf(out, "  \"%c\": %s\n", keys[i], name);
		else
		{
			g_string_append_printf(out, "  \"%c\": { block: %s", keys[i], name);
			if (faces)
				g_string_append_printf(out, ", face: %s", face_names[used[i].face & 3u]);
			if (used[i].state != 0 && holds && used[i].state <= n_loot)
				g_string_append_printf(out, ", loot: %s", loot[used[i].state - 1]);
			else if (used[i].state != 0)
				g_string_append_printf(out, ", state: %u", used[i].state);
			g_string_append(out, " }\n");
		}
	}
	g_string_append(out, "layers:\n");
	g_string_append(out, layers->str);
	return g_string_free(out, FALSE);
}

/**
 * craft_building_check:
 * @self: a building
 * @registry: the blocks
 *
 * What would make it a poor building though it loads: no way in, nothing
 * to stand on inside, nobody able to live or work there, nothing to find.
 *
 * Returns: (transfer full) (element-type utf8): a line for each; none is good
 */
GPtrArray *
craft_building_check(
	const CraftBuilding    *self,
	LrgVoxelBlockRegistry  *registry
){
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	guint16 door = lrg_voxel_block_registry_lookup(registry, "door");
	guint16 bed = lrg_voxel_block_registry_lookup(registry, "bed");
	guint16 counter = lrg_voxel_block_registry_lookup(registry, "checkout_counter");
	guint16 desk = lrg_voxel_block_registry_lookup(registry, "office_desk");
	guint beds = 0;
	guint work = 0;
	guint loot = 0;
	guint holes = 0;
	gint n = self->size[0] * self->size[1] * self->size[2];
	gint i;
	gint u;
	gint v;

	g_return_val_if_fail(self != NULL && LRG_IS_VOXEL_BLOCK_REGISTRY(registry), out);
	for (i = 0; i < n; i++)
	{
		const CraftBuildingCell *c = &self->cells[i];

		if (c->keep || c->block == LRG_VOXEL_AIR)
			continue;
		beds += (c->block == bed) ? 1u : 0u;
		work += (c->block == counter || c->block == desk) ? 1u : 0u;
		loot += (c->state != 0 && city_block_has_loot(registry, c->block)) ? 1u : 0u;
	}
	/* 1. the way in: a door, or two blocks of air, where it says */
	for (i = 1; i <= 2; i++)
	{
		const CraftBuildingCell *c = craft_building_cell(self, self->door[0], i, self->door[1]);

		if (c == NULL || c->keep || (c->block != LRG_VOXEL_AIR && c->block != door))
		{
			g_ptr_array_add(out, g_strdup_printf("the door at [%d, %d] is neither a door nor open: nobody gets in",
			                                     self->door[0], self->door[1]));
			break;
		}
	}
	/* 2. a floor under every open cell of the ground floor */
	for (u = 0; u < self->size[0]; u++)
		for (v = 0; v < self->size[2]; v++)
		{
			const CraftBuildingCell *under = craft_building_cell(self, u, 0, v);
			const CraftBuildingCell *c = craft_building_cell(self, u, 1, v);

			holes += (!c->keep && !under->keep && under->block == LRG_VOXEL_AIR) ? 1u : 0u;
		}
	if (holes > 0)
		g_ptr_array_add(out, g_strdup_printf("%u blocks of the floor slab (layer 0) are missing", holes));
	/* 3. somewhere to be, for those it is for */
	if ((g_strcmp0(self->like, "house") == 0 || g_strcmp0(self->like, "apartment") == 0) && beds == 0)
		g_ptr_array_add(out, g_strdup("no bed: whoever lives there sleeps on the floor"));
	else if (work == 0 && (g_strcmp0(self->like, "store") == 0 || g_strcmp0(self->like, "gun_shop") == 0 ||
	                       g_strcmp0(self->like, "office") == 0 || g_strcmp0(self->like, "police") == 0 ||
	                       g_strcmp0(self->like, "hospital") == 0))
		g_ptr_array_add(out, g_strdup("no checkout_counter or office_desk: whoever works there stands about"));
	if (loot == 0)
		g_ptr_array_add(out, g_strdup("no container has a loot table: there is nothing to find"));
	/* 4. where it may stand */
	if (self->zones == NULL || self->zones[0] == NULL)
		g_ptr_array_add(out, g_strdup("no zones: only a site that names it will place it"));
	else if (self->weight <= 0.0)
		g_ptr_array_add(out, g_strdup("weight 0: only a site that names it will place it"));
	return out;
}

/* a box and its front as the generator's building frame */
static gboolean
frame_of(
	const CraftBlockPos  *at,
	const gchar          *front,
	gint                  size_x,
	gint                  size_z,
	Frame                *f,
	GError              **error
){
	memset(f, 0, sizeof *f);
	f->gy = at->y;
	if (g_strcmp0(front, "north") == 0)
		f->dirz = 1;
	else if (g_strcmp0(front, "south") == 0)
		f->dirz = -1;
	else if (g_strcmp0(front, "west") == 0)
		f->dirx = 1;
	else if (g_strcmp0(front, "east") == 0)
		f->dirx = -1;
	else
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "front is north, south, east or west: the side its street is on");
		return FALSE;
	}
	f->x0 = (f->dirx < 0) ? at->x + size_x - 1 : at->x;
	f->z0 = (f->dirz < 0) ? at->z + size_z - 1 : at->z;
	f->w = (f->dirx != 0) ? size_z : size_x;
	f->d = (f->dirx != 0) ? size_x : size_z;
	return TRUE;
}

/**
 * craft_building_capture:
 * @edit: an open world
 * @min: one corner of the box: its lowest layer is the floor slab
 * @max: the other corner
 * @front: `north`, `south`, `east` or `west`: the side its street is on
 * @name: its name
 * @error: return location for a #GError
 *
 * Takes a building out of a world.  Its door is the first door block from
 * the front, or else a doorway in the front wall.  It is a `house` for the suburbs until its other
 * fields say otherwise.
 *
 * Returns: (transfer full) (nullable): the building
 */
CraftBuilding *
craft_building_capture(
	CraftWorldEdit       *edit,
	const CraftBlockPos  *min,
	const CraftBlockPos  *max,
	const gchar          *front,
	const gchar          *name,
	GError              **error
){
	g_autoptr(CraftBuilding) self = NULL;
	LrgVoxelBlockRegistry *registry;
	g_autoptr(GHashTable) kinds = g_hash_table_new(g_direct_hash, g_direct_equal);
	CraftBlockPos lo;
	guint16 door;
	gboolean found = FALSE;
	gint size[3];
	Frame f;
	gint u;
	gint y;
	gint v;

	g_return_val_if_fail(CRAFT_IS_WORLD_EDIT(edit) && min != NULL && max != NULL, NULL);
	registry = craft_world_edit_get_registry(edit);
	if (!plain_name(name))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "a building's name is 1 to 48 of a-z, 0-9 and _");
		return NULL;
	}
	lo.x = MIN(min->x, max->x);
	lo.y = MIN(min->y, max->y);
	lo.z = MIN(min->z, max->z);
	/* (in 64 bits: the corners come from a request) */
	{
		gint64 sx = (gint64)MAX(min->x, max->x) - lo.x + 1;
		gint64 sy = (gint64)MAX(min->y, max->y) - lo.y + 1;
		gint64 sz = (gint64)MAX(min->z, max->z) - lo.z + 1;

		if (sx < 5 || sz < 5 || sy < 3 || sx > CRAFT_BUILDING_MAX_SIDE || sz > CRAFT_BUILDING_MAX_SIDE || sy > CRAFT_BUILDING_MAX_HEIGHT)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT,
			            "a building is 5 to %d blocks along and back, and 3 to %d high", CRAFT_BUILDING_MAX_SIDE, CRAFT_BUILDING_MAX_HEIGHT);
			return NULL;
		}
		size[0] = (gint)sx;
		size[1] = (gint)sy;
		size[2] = (gint)sz;
	}
	if (!frame_of(&lo, front, size[0], size[2], &f, error))
		return NULL;
	self = g_new0(CraftBuilding, 1);
	self->name = g_strdup(name);
	self->like = g_strdup("house");
	self->zones = g_strsplit("suburb", ",", -1);
	self->weight = 4.0;
	self->size[0] = f.w;
	self->size[1] = size[1];
	self->size[2] = f.d;
	self->floors = MAX(1, size[1] / 4);
	self->floor_height = 4;
	self->door[0] = f.w / 2;
	self->cells = g_new0(CraftBuildingCell, (gsize)(f.w * size[1] * f.d));
	door = lrg_voxel_block_registry_lookup(registry, "door");
	for (y = 0; y < size[1]; y++)
		for (v = 0; v < f.d; v++)
			for (u = 0; u < f.w; u++)
			{
				CraftBuildingCell *c = craft_building_cell(self, u, y, v);
				CraftBlockPos p;
				guint16 state = 0;
				guint shift = 0;

				city_at(&f, u, v, &p.x, &p.z);
				p.y = lo.y + y;
				if (!craft_world_edit_get_block(edit, &p, &c->block, &state, error))
					return NULL;
				if (c->block == LRG_VOXEL_AIR)
					continue;
				/* the way it looks, turned from the world's into the building's */
				if (lrg_voxel_block_registry_get_facing(registry, c->block, &shift))
				{
					static const gint world[4][2] = { { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 } };
					guint facing = lrg_voxel_block_registry_facing_of(registry, c->block, state);
					guint k;

					for (k = 0; k < 4; k++)
					{
						gint dx = (f.dirx != 0) ? face_steps[k][1] * f.dirx : face_steps[k][0];
						gint dz = (f.dirx != 0) ? face_steps[k][0] : face_steps[k][1] * f.dirz;

						if (dx == world[facing][0] && dz == world[facing][1])
							c->face = (guint8)k;
					}
					state = lrg_voxel_block_registry_state_with_facing(registry, c->block, state, 0);
				}
				c->state = (guint8)(state & 0xffu);
				if (c->block == door && y == 1 && !found)
				{
					self->door[0] = u;
					self->door[1] = v;
					found = TRUE;
				}
				g_hash_table_add(kinds, GUINT_TO_POINTER(((guint)c->block << 12) | ((guint)c->face << 8) | c->state));
			}
	/* no door: a doorway, two blocks of air in the foremost wall */
	for (v = 0; v < f.d && !found; v++)
	{
		guint built = 0;

		for (u = 0; u < f.w; u++)
			built += (craft_building_cell(self, u, 1, v)->block != LRG_VOXEL_AIR) ? 1u : 0u;
		if (built < 2)
			continue;                       /* a porch, or posts at its corners */
		for (u = 1; u < f.w - 1 && !found; u++)
			if (craft_building_cell(self, u, 1, v)->block == LRG_VOXEL_AIR && craft_building_cell(self, u, 2, v)->block == LRG_VOXEL_AIR)
			{
				self->door[0] = u;
				self->door[1] = v;
				found = TRUE;
			}
		break;
	}
	if (g_hash_table_size(kinds) > 75)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT,
		            "%u kinds of block (each way round counts): a building has 75 at most", g_hash_table_size(kinds));
		return NULL;
	}
	return g_steal_pointer(&self);
}

/**
 * craft_building_mark_loot:
 * @self: a building
 * @registry: the blocks
 * @u: blocks from its left, or -1: every container
 * @y: layers up from its slab
 * @v: blocks back from its front
 * @table: a loot table, or `none`
 * @error: return location for a #GError
 *
 * Says what a container holds when it is first opened.
 *
 * Returns: whether there is such a table, and a container there
 */
gboolean
craft_building_mark_loot(
	CraftBuilding          *self,
	LrgVoxelBlockRegistry  *registry,
	gint                    u,
	gint                    y,
	gint                    v,
	const gchar            *table,
	GError                **error
){
	guint8 loot = city_loot_index(table);
	gint n = self->size[0] * self->size[1] * self->size[2];
	gint i;

	if (loot == 0 && g_strcmp0(table, "none") != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no loot table called %s", table != NULL ? table : "(none)");
		return FALSE;
	}
	if (u >= 0)
	{
		CraftBuildingCell *c = craft_building_cell(self, u, y, v);

		if (c == NULL || c->keep || !city_block_has_loot(registry, c->block))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no container at [%d, %d, %d]", u, y, v);
			return FALSE;
		}
		c->state = loot;
		return TRUE;
	}
	for (i = 0; i < n; i++)
		if (!self->cells[i].keep && city_block_has_loot(registry, self->cells[i].block))
			self->cells[i].state = loot;
	return TRUE;
}

/**
 * craft_building_fill_loot:
 * @self: a building
 * @registry: the blocks
 * @table: a loot table
 * @error: return location for a #GError
 *
 * Gives @table to every container that has none yet.
 *
 * Returns: whether there is such a table
 */
gboolean
craft_building_fill_loot(
	CraftBuilding          *self,
	LrgVoxelBlockRegistry  *registry,
	const gchar            *table,
	GError                **error
){
	guint8 loot = city_loot_index(table);
	gint n;
	gint i;

	g_return_val_if_fail(self != NULL && LRG_IS_VOXEL_BLOCK_REGISTRY(registry), FALSE);
	if (loot == 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no loot table called %s", table != NULL ? table : "(none)");
		return FALSE;
	}
	n = self->size[0] * self->size[1] * self->size[2];
	for (i = 0; i < n; i++)
		if (!self->cells[i].keep && self->cells[i].state == 0 && city_block_has_loot(registry, self->cells[i].block))
			self->cells[i].state = loot;
	return TRUE;
}

/**
 * craft_building_mark_world_loot:
 * @edit: an open world
 * @at: a container
 * @table: a loot table, or `none`
 * @error: return location for a #GError
 *
 * Marks a container in a world, for craft_building_capture() to take along.
 *
 * Returns: 1 when it changed, 0 when it was so, -1 with @error
 */
gint64
craft_building_mark_world_loot(
	CraftWorldEdit       *edit,
	const CraftBlockPos  *at,
	const gchar          *table,
	GError              **error
){
	guint8 loot = city_loot_index(table);
	guint16 id = 0;
	guint16 state = 0;

	g_return_val_if_fail(CRAFT_IS_WORLD_EDIT(edit) && at != NULL, -1);
	if (loot == 0 && g_strcmp0(table, "none") != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no loot table called %s", table != NULL ? table : "(none)");
		return -1;
	}
	if (!craft_world_edit_get_block(edit, at, &id, &state, error))
		return -1;
	if (!city_block_has_loot(craft_world_edit_get_registry(edit), id))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no container at %d %d %d", at->x, at->y, at->z);
		return -1;
	}
	return craft_world_edit_set_block(edit, at, id, (guint16)((state & 0xff00u) | loot), error);
}

/**
 * craft_building_place:
 * @self: a building
 * @edit: an open world
 * @at: its lowest north-west corner: the slab goes at this height
 * @front: `north`, `south`, `east` or `west`: the side its street is on
 * @error: return location for a #GError
 *
 * Puts a building into a saved world, as the generator would.
 *
 * Returns: how many blocks changed, or -1 with @error
 */
gint64
craft_building_place(
	const CraftBuilding  *self,
	CraftWorldEdit       *edit,
	const CraftBlockPos  *at,
	const gchar          *front,
	GError              **error
){
	LrgVoxelBlockRegistry *registry;
	gboolean turned = g_strcmp0(front, "east") == 0 || g_strcmp0(front, "west") == 0;
	gint64 changed = 0;
	Frame f;
	gint u;
	gint y;
	gint v;

	g_return_val_if_fail(self != NULL && CRAFT_IS_WORLD_EDIT(edit) && at != NULL, -1);
	registry = craft_world_edit_get_registry(edit);
	if (!frame_of(at, front, turned ? self->size[2] : self->size[0], turned ? self->size[0] : self->size[2], &f, error))
		return -1;
	for (y = 0; y < self->size[1]; y++)
		for (v = 0; v < self->size[2]; v++)
			for (u = 0; u < self->size[0]; u++)
			{
				const CraftBuildingCell *c = craft_building_cell(self, u, y, v);
				CraftBlockPos p;
				guint16 state = c->state;
				gint r;

				if (c->keep)
					continue;
				city_at(&f, u, v, &p.x, &p.z);
				p.y = at->y + y;
				if (lrg_voxel_block_registry_get_facing(registry, c->block, NULL))
				{
					const gint *s = face_steps[c->face & 3u];
					gint dx = (f.dirx != 0) ? s[1] * f.dirx : s[0];
					gint dz = (f.dirx != 0) ? s[0] : s[1] * f.dirz;

					state = lrg_voxel_block_registry_state_with_facing(registry, c->block, state,
					                                                  lrg_voxel_facing_toward((gdouble)dx, (gdouble)dz));
				}
				r = craft_world_edit_set_block(edit, &p, c->block, state, error);
				if (r < 0)
					return -1;
				changed += r;
			}
	return changed;
}

/*
 * city_draw_building: (skip)
 *
 * This chunk's part of a drawn building standing in @f.  Footings go down
 * under its slab, as under every other building.
 */
void
city_draw_building(
	const Frame         *f,
	const CraftBuilding *b
){
	gint u;
	gint y;
	gint v;

	for (v = 0; v < b->size[2]; v++)
		for (u = 0; u < b->size[0]; u++)
		{
			gint x;
			gint z;

			city_at(f, u, v, &x, &z);
			if (x < f->c->x0 || x >= f->c->x0 + CRAFT_CHUNK_SIZE || z < f->c->z0 || z >= f->c->z0 + CRAFT_CHUNK_SIZE)
				continue;
			if (!craft_building_cell(b, u, 0, v)->keep)
			{
				ow_set(f->c, x, f->gy - 1, z, f->city->dirt);
				ow_set(f->c, x, f->gy - 2, z, f->city->dirt);
			}
			for (y = 0; y < b->size[1]; y++)
			{
				const CraftBuildingCell *c = craft_building_cell(b, u, y, v);

				if (c->keep)
					continue;
				if (c->block == LRG_VOXEL_AIR)
					ow_set(f->c, x, f->gy + y, z, LRG_VOXEL_AIR);
				else
					city_fixture(f, u, f->gy + y, v, c->block, face_steps[c->face & 3u][0], face_steps[c->face & 3u][1], c->state);
			}
		}
}
