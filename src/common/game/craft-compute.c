/* craft-compute.c - racks, what slots into them, and their heat
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * data/compute.yaml read, and the rules that need no world: whether a
 * server fits where someone points, what is in a height unit, how warm a
 * rack gets.  The server (craft-rack.c) and the client (the ghost of what
 * is about to be slotted in, the rack's window) use the same functions, so
 * they never disagree.
 *
 * A rack's contents are an inventory with a slot for every unit, counted
 * from the bottom: a server of four units is one stack in the slot of its
 * lowest unit, and the three above it stay empty.  Saving, breaking, item
 * pipes and rented rooms then treat a rack like any chest.
 */
#include "librecraft.h"

#include <math.h>
#include <string.h>

struct _CraftComputeTable
{
	GObject    parent_instance;

	GPtrArray *racks;    /* (element-type CraftRackSpec) owned */
	GPtrArray *gear;     /* (element-type CraftGearSpec) owned, in the file's order */
	GPtrArray *coolers;  /* (element-type CraftCoolerSpec) owned */
	GPtrArray *projects; /* (element-type CraftComputeProject) owned */
	GHashTable *gear_of; /* item id → CraftGearSpec (unowned) */
};

G_DEFINE_FINAL_TYPE(CraftComputeTable, craft_compute_table, G_TYPE_OBJECT)

static const gchar *const kind_names[] = { "cpu", "gpu", "storage", "power", "battery", "blank", "switch", "router", "firewall" };
static const gchar *const job_names[] = { "any", "ai", "project", "rent", "host", "mine" };

static void
rack_free(
	gpointer data
){
	CraftRackSpec *r = data;

	g_free(r->label);
	g_free(r);
}

static void
gear_free(
	gpointer data
){
	CraftGearSpec *g = data;

	g_free(g->label);
	g_free(g);
}

static void
cooler_free(
	gpointer data
){
	CraftCoolerSpec *c = data;

	g_free(c->label);
	g_free(c);
}

static void
project_free(
	gpointer data
){
	CraftComputeProject *p = data;

	g_free(p->id);
	g_free(p->label);
	g_free(p->what);
	g_free(p);
}

static void
craft_compute_table_finalize(
	GObject *object
){
	CraftComputeTable *self = CRAFT_COMPUTE_TABLE(object);

	g_clear_pointer(&self->gear_of, g_hash_table_unref);
	g_clear_pointer(&self->racks, g_ptr_array_unref);
	g_clear_pointer(&self->gear, g_ptr_array_unref);
	g_clear_pointer(&self->coolers, g_ptr_array_unref);
	g_clear_pointer(&self->projects, g_ptr_array_unref);
	G_OBJECT_CLASS(craft_compute_table_parent_class)->finalize(object);
}

static void
craft_compute_table_class_init(
	CraftComputeTableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_compute_table_finalize;
}

static void
craft_compute_table_init(
	CraftComputeTable *self
){
	self->racks = g_ptr_array_new_with_free_func(rack_free);
	self->gear = g_ptr_array_new_with_free_func(gear_free);
	self->coolers = g_ptr_array_new_with_free_func(cooler_free);
	self->projects = g_ptr_array_new_with_free_func(project_free);
	self->gear_of = g_hash_table_new(g_direct_hash, g_direct_equal);
}

/* a number of a mapping within [lo, hi]; @fallback when it is not there */
static gboolean
number(
	YamlMapping  *m,
	const gchar  *key,
	gdouble       fallback,
	gdouble       lo,
	gdouble       hi,
	gdouble      *out,
	GError      **error
){
	*out = yaml_mapping_has_member(m, key) ? yaml_mapping_get_double_member(m, key) : fallback;
	if (*out >= lo && *out <= hi)
		return TRUE;
	g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "compute.yaml: %s must be from %g to %g", key, lo, hi);
	return FALSE;
}

static gboolean
flag(
	YamlMapping *m,
	const gchar *key
){
	return yaml_mapping_has_member(m, key) && yaml_mapping_get_boolean_member(m, key);
}

static gboolean
read_rack(
	CraftComputeTable      *self,
	YamlMapping            *m,
	LrgVoxelBlockRegistry  *blocks,
	GError                **error
){
	CraftRackSpec *r = g_new0(CraftRackSpec, 1);
	const gchar *block = yaml_mapping_get_string_member(m, "block");
	gdouble units;

	g_ptr_array_add(self->racks, r);
	r->label = g_strdup(yaml_mapping_has_member(m, "label") ? yaml_mapping_get_string_member(m, "label") : block);
	r->block = (block != NULL) ? lrg_voxel_block_registry_lookup(blocks, block) : LRG_VOXEL_AIR;
	if (r->block == LRG_VOXEL_AIR)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "compute.yaml: no block \"%s\" for a rack", block != NULL ? block : "");
		return FALSE;
	}
	r->liquid = flag(m, "liquid");
	r->open = flag(m, "open");
	if (!number(m, "units", 42.0, 0.0, CRAFT_RACK_MAX_UNITS, &units, error) ||
	    !number(m, "base", 0.08, 0.0, 1.0, &r->base, error) ||
	    !number(m, "front", 0.0, 0.0, 0.9, &r->front, error) ||
	    !number(m, "cpu", 0.0, 0.0, 1e9, &r->cpu, error) ||
	    !number(m, "gpu", 0.0, 0.0, 1e9, &r->gpu, error) ||
	    !number(m, "watts", 0.0, 0.0, 1e9, &r->watts, error) ||
	    !number(m, "max-watts", 10000.0, 1.0, 1e9, &r->max_watts, error) ||
	    !number(m, "passive", 20.0, 0.0, 1e6, &r->passive, error) ||
	    !number(m, "mass", 20000.0, 1.0, 1e9, &r->mass, error))
		return FALSE;
	r->units = (guint)units;
	return TRUE;
}

static gboolean
read_gear(
	CraftComputeTable  *self,
	YamlMapping        *m,
	CraftItemRegistry  *items,
	GError            **error
){
	CraftGearSpec *g = g_new0(CraftGearSpec, 1);
	const gchar *item = yaml_mapping_get_string_member(m, "item");
	const gchar *kind = yaml_mapping_get_string_member(m, "kind");
	gdouble units;
	gdouble level;
	guint k;

	g_ptr_array_add(self->gear, g);
	g->label = g_strdup(yaml_mapping_has_member(m, "label") ? yaml_mapping_get_string_member(m, "label") : item);
	g->item = (item != NULL) ? craft_item_registry_lookup(items, item) : CRAFT_ITEM_NONE;
	if (g->item == CRAFT_ITEM_NONE)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "compute.yaml: no item \"%s\"", item != NULL ? item : "");
		return FALSE;
	}
	/* a slot holds one thing, and a server's settings are in its stack: two
	 * in a stack would be one server twice */
	if (craft_item_registry_get(items, g->item)->max_stack != 1)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "compute.yaml: %s must have stack: 1 in items.yaml", item);
		return FALSE;
	}
	for (k = 0; k < G_N_ELEMENTS(kind_names) && g_strcmp0(kind_names[k], kind) != 0; k++)
		;
	if (k == G_N_ELEMENTS(kind_names))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT,
		            "compute.yaml: %s: kind must be cpu, gpu, storage, power, battery, blank, switch, router or firewall", item);
		return FALSE;
	}
	g->kind = (CraftRackKind)k;
	g->liquid = flag(m, "liquid");
	if (!number(m, "units", 1.0, 1.0, 16.0, &units, error) ||
	    !number(m, "level", 0.0, 0.0, CRAFT_COMPUTE_MAX_LEVEL, &level, error) ||
	    !number(m, "cpu", 0.0, 0.0, 1e9, &g->cpu, error) ||
	    !number(m, "gpu", 0.0, 0.0, 1e9, &g->gpu, error) ||
	    !number(m, "storage", 0.0, 0.0, 1e9, &g->storage, error) ||
	    !number(m, "watts", 0.0, 0.0, 1e9, &g->watts, error) ||
	    !number(m, "battery", 0.0, 0.0, 1e9, &g->battery, error))
		return FALSE;
	g->units = (guint)units;
	g->level = (guint)level;
	g_hash_table_replace(self->gear_of, GUINT_TO_POINTER((guint)g->item), g);
	return TRUE;
}

static gboolean
read_cooler(
	CraftComputeTable      *self,
	YamlMapping            *m,
	LrgVoxelBlockRegistry  *blocks,
	GError                **error
){
	CraftCoolerSpec *c = g_new0(CraftCoolerSpec, 1);
	const gchar *block = yaml_mapping_get_string_member(m, "block");

	g_ptr_array_add(self->coolers, c);
	c->label = g_strdup(yaml_mapping_has_member(m, "label") ? yaml_mapping_get_string_member(m, "label") : block);
	c->block = (block != NULL) ? lrg_voxel_block_registry_lookup(blocks, block) : LRG_VOXEL_AIR;
	if (c->block == LRG_VOXEL_AIR)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "compute.yaml: no block \"%s\" for a cooler", block != NULL ? block : "");
		return FALSE;
	}
	c->chills = flag(m, "chills");
	c->rejects = flag(m, "rejects");
	c->airless = flag(m, "airless");
	return number(m, "watts", 1000.0, 1.0, 1e9, &c->watts, error) &&
	       number(m, "draws", 0.0, 0.0, 1e9, &c->draws, error) &&
	       number(m, "water", 0.0, 0.0, 1e6, &c->water, error) &&
	       number(m, "reach", 8.0, 1.0, 64.0, &c->reach, error);
}

static gboolean
read_project(
	CraftComputeTable  *self,
	YamlMapping        *m,
	GError            **error
){
	CraftComputeProject *p = g_new0(CraftComputeProject, 1);

	g_ptr_array_add(self->projects, p);
	p->id = g_strdup(yaml_mapping_get_string_member(m, "id"));
	p->label = g_strdup(yaml_mapping_has_member(m, "label") ? yaml_mapping_get_string_member(m, "label") : p->id);
	p->what = g_strdup(yaml_mapping_has_member(m, "what") ? yaml_mapping_get_string_member(m, "what") : "");
	p->gpu = flag(m, "gpu");
	if (p->id == NULL || craft_compute_table_find_project(self, p->id) != (gint)self->projects->len - 1)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "compute.yaml: every project needs an id of its own");
		return FALSE;
	}
	return number(m, "cost", 10.0, 0.001, 1e12, &p->cost, error) && number(m, "bonus", 0.1, 0.0, 10.0, &p->bonus, error);
}

/**
 * craft_compute_table_load:
 * @data_dir: (nullable): the data directory (%NULL: the game's)
 * @items: the item registry
 * @blocks: the block registry
 * @error: return location for a #GError
 *
 * Reads and checks compute.yaml.
 *
 * Returns: (transfer full) (nullable): the table, or %NULL
 */
CraftComputeTable *
craft_compute_table_load(
	const gchar            *data_dir,
	CraftItemRegistry      *items,
	LrgVoxelBlockRegistry  *blocks,
	GError                **error
){
	g_autoptr(CraftComputeTable) self = NULL;
	g_autofree gchar *path = g_build_filename(data_dir != NULL ? data_dir : craft_get_data_dir(), "compute.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	static const gchar *const lists[] = { "racks", "gear", "coolers", "projects" };
	YamlNode *root;
	YamlMapping *top;
	guint l;
	guint i;

	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(items), NULL);
	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(blocks), NULL);
	if (!yaml_parser_load_from_file(parser, path, error))
		return NULL;
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (top == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: not a mapping", path);
		return NULL;
	}
	self = g_object_new(CRAFT_TYPE_COMPUTE_TABLE, NULL);
	for (l = 0; l < G_N_ELEMENTS(lists); l++)
	{
		YamlSequence *seq = yaml_mapping_get_sequence_member(top, lists[l]);

		for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq); i++)
		{
			YamlMapping *m = yaml_sequence_get_mapping_element(seq, i);
			gboolean ok;

			if (m == NULL)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "compute.yaml: %s must be a list of mappings", lists[l]);
				return NULL;
			}
			ok = (l == 0) ? read_rack(self, m, blocks, error)
			     : (l == 1) ? read_gear(self, m, items, error)
			     : (l == 2) ? read_cooler(self, m, blocks, error) : read_project(self, m, error);
			if (!ok)
				return NULL;
		}
	}
	return g_steal_pointer(&self);
}

/**
 * craft_compute_table_get_rack:
 * @self: the table
 * @block: a block id
 *
 * Returns: (transfer none) (nullable): the rack whose lowest cell is @block
 */
const CraftRackSpec *
craft_compute_table_get_rack(
	CraftComputeTable *self,
	guint16            block
){
	guint i;

	g_return_val_if_fail(CRAFT_IS_COMPUTE_TABLE(self), NULL);
	for (i = 0; i < self->racks->len; i++)
		if (((CraftRackSpec *)g_ptr_array_index(self->racks, i))->block == block)
			return g_ptr_array_index(self->racks, i);
	return NULL;
}

/**
 * craft_compute_table_get_gear:
 * @self: the table
 * @item: an item id
 *
 * Returns: (transfer none) (nullable): what @item is in a rack, %NULL when
 *   it does not belong in one
 */
const CraftGearSpec *
craft_compute_table_get_gear(
	CraftComputeTable *self,
	guint16            item
){
	g_return_val_if_fail(CRAFT_IS_COMPUTE_TABLE(self), NULL);
	return (item != CRAFT_ITEM_NONE) ? g_hash_table_lookup(self->gear_of, GUINT_TO_POINTER((guint)item)) : NULL;
}

/**
 * craft_compute_table_get_cooler:
 * @self: the table
 * @block: a block id
 *
 * Returns: (transfer none) (nullable): the cooling machine @block is
 */
const CraftCoolerSpec *
craft_compute_table_get_cooler(
	CraftComputeTable *self,
	guint16            block
){
	guint i;

	g_return_val_if_fail(CRAFT_IS_COMPUTE_TABLE(self), NULL);
	for (i = 0; i < self->coolers->len; i++)
		if (((CraftCoolerSpec *)g_ptr_array_index(self->coolers, i))->block == block)
			return g_ptr_array_index(self->coolers, i);
	return NULL;
}

/**
 * craft_compute_table_get_n_gear:
 * @self: the table
 *
 * Returns: how many kinds of rack gear there are
 */
guint
craft_compute_table_get_n_gear(
	CraftComputeTable *self
){
	g_return_val_if_fail(CRAFT_IS_COMPUTE_TABLE(self), 0);
	return self->gear->len;
}

/**
 * craft_compute_table_get_gear_at:
 * @self: the table
 * @index: which, in the file's order (its picture's place in the servers'
 *   texture, too)
 *
 * Returns: (transfer none) (nullable): the kind of gear
 */
const CraftGearSpec *
craft_compute_table_get_gear_at(
	CraftComputeTable *self,
	guint              index
){
	g_return_val_if_fail(CRAFT_IS_COMPUTE_TABLE(self), NULL);
	return (index < self->gear->len) ? g_ptr_array_index(self->gear, index) : NULL;
}

/**
 * craft_compute_table_get_n_projects:
 * @self: the table
 *
 * Returns: how many compute projects there are
 */
guint
craft_compute_table_get_n_projects(
	CraftComputeTable *self
){
	g_return_val_if_fail(CRAFT_IS_COMPUTE_TABLE(self), 0);
	return self->projects->len;
}

/**
 * craft_compute_table_get_project:
 * @self: the table
 * @index: which
 *
 * Returns: (transfer none) (nullable): the project
 */
const CraftComputeProject *
craft_compute_table_get_project(
	CraftComputeTable *self,
	guint              index
){
	g_return_val_if_fail(CRAFT_IS_COMPUTE_TABLE(self), NULL);
	return (index < self->projects->len) ? g_ptr_array_index(self->projects, index) : NULL;
}

/**
 * craft_compute_table_find_project:
 * @self: the table
 * @id: (nullable): a project's id
 *
 * Returns: its index, -1 when there is none
 */
gint
craft_compute_table_find_project(
	CraftComputeTable *self,
	const gchar       *id
){
	guint i;

	g_return_val_if_fail(CRAFT_IS_COMPUTE_TABLE(self), -1);
	for (i = 0; id != NULL && i < self->projects->len; i++)
		if (g_strcmp0(((CraftComputeProject *)g_ptr_array_index(self->projects, i))->id, id) == 0)
			return (gint)i;
	return -1;
}

/**
 * craft_compute_project_cost: (skip)
 * @project: a project
 * @level: how often it has been done
 *
 * Returns: the TF-hours of doing it once more
 */
gdouble
craft_compute_project_cost(
	const CraftComputeProject *project,
	guint                      level
){
	g_return_val_if_fail(project != NULL, 0.0);
	return project->cost * pow(4.0, MIN(level, (guint)CRAFT_COMPUTE_PROJECT_LEVELS));
}

/**
 * craft_compute_rack_aim: (skip)
 * @rack: the rack
 * @facing: which way it faces: 0 north (-Z), then clockwise
 * @eye: (array fixed-size=3): where someone looks from, from the corner of
 *   the rack's lowest block
 * @dir: (array fixed-size=3): which way they look
 *
 * Returns: the unit they point at on its front, -1 when they do not (they
 *   look at its side, or past it)
 */
gint
craft_compute_rack_aim(
	const CraftRackSpec *rack,
	gint                 facing,
	const gdouble       *eye,
	const gdouble       *dir
){
	gint axis = (facing & 1) != 0 ? 0 : 2;                     /* the front's axis: X for east and west */
	gboolean high = facing == 1 || facing == 2;                /* it looks towards +X or +Z */
	gdouble plane = high ? 1.0 - rack->front : rack->front;
	gdouble t;
	gdouble across;
	gdouble y;

	g_return_val_if_fail(rack != NULL && eye != NULL && dir != NULL, -1);
	/* only from in front, looking towards it */
	if (rack->units == 0 || fabs(dir[axis]) < 1e-6 || (high ? eye[axis] <= plane || dir[axis] > 0.0 : eye[axis] >= plane || dir[axis] < 0.0))
		return -1;
	t = (plane - eye[axis]) / dir[axis];
	across = eye[2 - axis] + dir[2 - axis] * t;
	y = (eye[1] + dir[1] * t - rack->base) / CRAFT_RACK_UNIT_HEIGHT;
	if (across < 0.0 || across > 1.0 || y < 0.0 || y >= rack->units)
		return -1;
	return (gint)y;
}

/**
 * craft_compute_rack_at: (skip)
 * @self: the table
 * @rack: the rack
 * @slots: its @rack.units slots
 * @unit: a unit, 0 the lowest
 *
 * Returns: the slot (lowest unit) of what covers @unit, -1 when nothing does
 */
gint
craft_compute_rack_at(
	CraftComputeTable    *self,
	const CraftRackSpec  *rack,
	const CraftItemStack *slots,
	guint                 unit
){
	guint i;

	g_return_val_if_fail(rack != NULL && slots != NULL, -1);
	for (i = 0; i <= unit && i < rack->units; i++)
	{
		const CraftGearSpec *g = (slots[i].count > 0) ? craft_compute_table_get_gear(self, slots[i].item) : NULL;

		if (g != NULL && i + g->units > unit)
			return (gint)i;
	}
	return -1;
}

/**
 * craft_compute_rack_fits: (skip)
 * @self: the table
 * @rack: the rack
 * @slots: its @rack.units slots
 * @unit: the lowest unit it would take, 0 the bottom
 * @item: what is to go in
 * @why: (out) (optional): why it does not, for the player
 *
 * What is in slot @unit itself does not count: it is what would be swapped
 * out for @item.
 *
 * Returns: whether @item can go in at @unit
 */
gboolean
craft_compute_rack_fits(
	CraftComputeTable    *self,
	const CraftRackSpec  *rack,
	const CraftItemStack *slots,
	guint                 unit,
	guint16               item,
	const gchar         **why
){
	const CraftGearSpec *g = craft_compute_table_get_gear(self, item);
	const gchar *reason = NULL;
	guint i;

	g_return_val_if_fail(rack != NULL && slots != NULL, FALSE);
	if (g == NULL)
		reason = "That does not go in a rack.";
	else if (g->liquid && !rack->liquid)
		reason = "That server needs a liquid cooled rack.";
	else if (unit + g->units > rack->units)
		reason = "It does not fit there.";
	else
		for (i = 0; i < g->units && reason == NULL; i++)
		{
			gint at = craft_compute_rack_at(self, rack, slots, unit + i);

			if (at >= 0 && (guint)at != unit)
				reason = "Something is in the way there.";
		}
	if (why != NULL)
		*why = reason;
	return reason == NULL;
}

/**
 * craft_compute_gear_runs: (skip)
 * @gear: (nullable): something that slots into a rack
 *
 * Returns: whether it is a machine one switches on and off: a server or
 *   network gear, not a strip, battery or panel
 */
gboolean
craft_compute_gear_runs(
	const CraftGearSpec *gear
){
	return gear != NULL && gear->kind != CRAFT_RACK_KIND_POWER && gear->kind != CRAFT_RACK_KIND_BATTERY &&
	       gear->kind != CRAFT_RACK_KIND_BLANK;
}

/**
 * craft_compute_rack_find: (skip)
 * @self: the table
 * @rack: the rack
 * @slots: its @rack.units slots
 * @near_unit: the unit pointed at
 * @item: what is to go in
 *
 * Returns: the free place nearest to @near_unit where @item goes in (the
 *   lower of two as near), -1 when there is none
 */
gint
craft_compute_rack_find(
	CraftComputeTable    *self,
	const CraftRackSpec  *rack,
	const CraftItemStack *slots,
	guint                 near_unit,
	guint16               item
){
	const CraftGearSpec *g = craft_compute_table_get_gear(self, item);
	gint best = -1;
	guint best_off = G_MAXUINT;
	guint i;

	g_return_val_if_fail(rack != NULL && slots != NULL, -1);
	if (g == NULL)
		return -1;
	for (i = 0; i + g->units <= rack->units; i++)
	{
		/* it stands on the unit pointed at when it can */
		guint off = (near_unit < i) ? i - near_unit : near_unit - i;

		if (off < best_off && slots[i].count == 0 && craft_compute_rack_fits(self, rack, slots, i, item, NULL))
		{
			best = (gint)i;
			best_off = off;
		}
	}
	return best;
}

/**
 * craft_compute_rack_gaps: (skip)
 * @self: the table
 * @rack: the rack
 * @slots: its @rack.units slots
 *
 * Returns: the part of the rack nothing covers, 0 to 1: warm air runs back
 *   through the gaps
 */
gdouble
craft_compute_rack_gaps(
	CraftComputeTable    *self,
	const CraftRackSpec  *rack,
	const CraftItemStack *slots
){
	guint filled = 0;
	guint i;

	g_return_val_if_fail(rack != NULL && slots != NULL, 0.0);
	for (i = 0; i < rack->units; i++)
	{
		const CraftGearSpec *g = (slots[i].count > 0) ? craft_compute_table_get_gear(self, slots[i].item) : NULL;

		if (g != NULL)
			filled += g->units;
	}
	return 1.0 - (gdouble)MIN(filled, rack->units) / (gdouble)rack->units;
}

/**
 * craft_server_settings_pack: (skip)
 * @settings: a server's settings
 *
 * Returns: them as the data word of its stack
 */
guint32
craft_server_settings_pack(
	const CraftServerSettings *settings
){
	g_return_val_if_fail(settings != NULL, 0);
	return ((settings->serial & CRAFT_SERVER_MAX_SERIAL) << 10) | (((guint32)settings->job & 7u) << 7) |
	       ((settings->priority & 3u) << 5) | ((settings->limit & 3u) << 3) | (settings->off ? 1u : 0u);
}

/**
 * craft_server_settings_unpack: (skip)
 * @data: the data word of a server's stack
 * @settings: (out caller-allocates): what it says
 */
void
craft_server_settings_unpack(
	guint32              data,
	CraftServerSettings *settings
){
	g_return_if_fail(settings != NULL);
	settings->serial = data >> 10;
	settings->job = (CraftRackJob)((data >> 7) & 7u);
	if (settings->job >= CRAFT_RACK_N_JOBS)
		settings->job = CRAFT_RACK_JOB_ANY;
	settings->priority = (data >> 5) & 3u;
	settings->limit = (data >> 3) & 3u;
	settings->off = (data & 1u) != 0;
}

/**
 * craft_rack_job_to_string: (skip)
 * @job: a job
 *
 * Returns: (transfer none): its name in commands and files
 */
const gchar *
craft_rack_job_to_string(
	CraftRackJob job
){
	return ((guint)job < G_N_ELEMENTS(job_names)) ? job_names[job] : "any";
}

/**
 * craft_rack_job_from_string: (skip)
 * @text: (nullable): a name
 * @job: (out): the job
 *
 * Returns: whether there is a job of that name
 */
gboolean
craft_rack_job_from_string(
	const gchar  *text,
	CraftRackJob *job
){
	guint i;

	g_return_val_if_fail(job != NULL, FALSE);
	for (i = 0; i < G_N_ELEMENTS(job_names); i++)
		if (g_strcmp0(job_names[i], text) == 0)
		{
			*job = (CraftRackJob)i;
			return TRUE;
		}
	return FALSE;
}

/**
 * craft_compute_heat_step: (skip)
 * @rack: the rack
 * @temperature: how warm it is, degrees Celsius
 * @ambient: the air around it
 * @watts: what its servers draw: all of it becomes heat
 * @cooling: watts the coolers offer it
 * @gaps: the part of it nothing covers (craft_compute_rack_gaps())
 * @dt: seconds
 *
 * Coolers bring a rack down to 18 degrees at most, and do a quarter less
 * when it is all gaps.
 *
 * Returns: how warm it is @dt later
 */
gdouble
craft_compute_heat_step(
	const CraftRackSpec *rack,
	gdouble              temperature,
	gdouble              ambient,
	gdouble              watts,
	gdouble              cooling,
	gdouble              gaps,
	gdouble              dt
){
	gdouble joules;
	gdouble lost;
	gdouble next;

	g_return_val_if_fail(rack != NULL, temperature);
	/* what it gives off by itself; never past the air's own warmth */
	lost = rack->passive * (temperature - ambient) * dt;
	if (fabs(lost) > fabs(temperature - ambient) * rack->mass)
		lost = (temperature - ambient) * rack->mass;
	joules = watts * dt - lost;
	next = temperature + joules / rack->mass;
	/* coolers: no colder than a cool room */
	if (cooling > 0.0 && next > 18.0)
		next = MAX(18.0, next - cooling * (1.0 - 0.25 * CLAMP(gaps, 0.0, 1.0)) * dt / rack->mass);
	return CLAMP(next, -150.0, 2000.0);
}

/**
 * craft_compute_throttle: (skip)
 * @temperature: a rack's temperature, degrees Celsius
 *
 * Returns: how fast its servers run: 1 up to %CRAFT_COMPUTE_HOT, down to a
 *   quarter at %CRAFT_COMPUTE_TRIP
 */
gdouble
craft_compute_throttle(
	gdouble temperature
){
	if (temperature <= CRAFT_COMPUTE_HOT)
		return 1.0;
	return MAX(0.25, 1.0 - 0.75 * (temperature - CRAFT_COMPUTE_HOT) / (CRAFT_COMPUTE_TRIP - CRAFT_COMPUTE_HOT));
}
