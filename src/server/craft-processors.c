/* craft-processors.c - workshop machines that turn inputs into outputs by data/processing.yaml (0.41)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The ammunition industry (docs/gameplay/combat/ammunition.org) runs on a
 * handful of machines that all work the same way, so they are one block
 * entity, CraftProcessor, told what it is by data/processing.yaml:
 *
 *   machines  each block's label, how many input slots it has, what drives
 *             it (nothing, furnace fuel or electricity) and whether it has
 *             a tool slot (a casting pot's bullet mould, which stays)
 *   recipes   a machine, its inputs (items and counts), the tool it needs,
 *             what comes out (and how many), the seconds it takes, the
 *             chance it comes out at all (an ore crusher finding tungsten
 *             in basalt), and `drop`: blocks of open fall below the
 *             machine down to water (a casting pot on a shot tower: shot
 *             is lead dropped from a height into water, and the higher
 *             the drop, the bigger the shot it makes)
 *
 * Its slots are: the inputs, then its fuel slot (fuel machines), then its
 * tool slot (tool machines), then the output.  Inserters and pipes feed
 * the inputs, fuel and tools (each slot takes only what a recipe of its
 * machine uses there) and take from the output.
 *
 * Each tick the machine looks for the first recipe its inputs (and tool,
 * and drop) satisfy and whose output fits, then works at it: a tick of
 * progress a tick unpowered, while fuel burns, or in proportion to the
 * power it got; when the recipe's time is done the inputs are used and
 * the output made.
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

#define MAX_INPUTS  (4)

typedef struct
{
	gchar               *block;
	gchar               *label;
	guint                inputs;
	CraftProcessorPower  power;
	gboolean             clean;  /* works only in a closed room (0.83) */
	gboolean             tool;
} Machine;

typedef struct
{
	const Machine *machine;
	guint16        in[MAX_INPUTS];
	guint          in_count[MAX_INPUTS];
	guint          n_in;
	guint16        tool;
	guint16        out;
	guint          count;
	gdouble        seconds;
	guint          drop;
	gdouble        chance;
	gboolean       carbon;     /* draws carbon dioxide from the air: only on Mars (0.80) */
} Recipe;

/* ── the table ───────────────────────────────────────────────────────── */

struct _CraftProcessingTable
{
	GObject     parent_instance;

	GPtrArray  *machines;   /* (element-type Machine) owned */
	GPtrArray  *recipes;    /* (element-type Recipe) owned */
};

G_DEFINE_FINAL_TYPE(CraftProcessingTable, craft_processing_table, G_TYPE_OBJECT)

static CraftProcessingTable *default_table = NULL;

static void
machine_free(
	gpointer data
){
	Machine *m = data;

	g_free(m->block);
	g_free(m->label);
	g_free(m);
}

static void
craft_processing_table_finalize(
	GObject *object
){
	CraftProcessingTable *self = CRAFT_PROCESSING_TABLE(object);

	g_ptr_array_unref(self->recipes);
	g_ptr_array_unref(self->machines);
	G_OBJECT_CLASS(craft_processing_table_parent_class)->finalize(object);
}

static void
craft_processing_table_class_init(
	CraftProcessingTableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_processing_table_finalize;
}

static void
craft_processing_table_init(
	CraftProcessingTable *self
){
	self->machines = g_ptr_array_new_with_free_func(machine_free);
	self->recipes = g_ptr_array_new_with_free_func(g_free);
}

static const gchar *
scalar(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = yaml_mapping_get_member(m, key);

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(n) : NULL;
}

static gdouble
num(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback,
	gdouble      lo,
	gdouble      hi
){
	const gchar *t = scalar(m, key);
	gchar *end = NULL;
	gdouble v;

	if (t == NULL)
		return fallback;
	v = g_ascii_strtod(t, &end);
	return (end != t && isfinite(v)) ? CLAMP(v, lo, hi) : fallback;
}

static const Machine *
find_machine(
	CraftProcessingTable *self,
	const gchar          *block
){
	guint i;

	for (i = 0; block != NULL && i < self->machines->len; i++)
	{
		const Machine *m = g_ptr_array_index(self->machines, i);

		if (g_strcmp0(m->block, block) == 0)
			return m;
	}
	return NULL;
}

/**
 * craft_processing_table_load:
 * @data_dir: (nullable) (type filename): the data directory, or %NULL
 * @items: the item registry
 * @error: return location for a #GError
 *
 * Reads data/processing.yaml (see the top of the file).  A recipe naming
 * an unknown item or machine is an error.
 *
 * Returns: (transfer full) (nullable): the table
 */
CraftProcessingTable *
craft_processing_table_load(
	const gchar        *data_dir,
	CraftItemRegistry  *items,
	GError            **error
){
	g_autofree gchar *path = g_build_filename(data_dir != NULL ? data_dir : craft_get_data_dir(), "processing.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(CraftProcessingTable) self = g_object_new(CRAFT_TYPE_PROCESSING_TABLE, NULL);
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *list;
	guint i;

	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(items), NULL);
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return g_steal_pointer(&self);
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;

	/* 1. machines */
	list = (top != NULL) ? yaml_mapping_get_sequence_member(top, "machines") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlNode *n = yaml_sequence_get_element(list, i);
		YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		Machine *mc;
		const gchar *power;

		if (m == NULL || scalar(m, "block") == NULL)
			continue;
		mc = g_new0(Machine, 1);
		mc->block = g_strdup(scalar(m, "block"));
		mc->label = g_strdup(scalar(m, "label") != NULL ? scalar(m, "label") : mc->block);
		mc->inputs = (guint)num(m, "inputs", 1, 1, MAX_INPUTS);
		power = scalar(m, "power");
		mc->power = (g_strcmp0(power, "fuel") == 0) ? CRAFT_PROCESSOR_FUEL
		            : (g_strcmp0(power, "electric") == 0) ? CRAFT_PROCESSOR_ELECTRIC : CRAFT_PROCESSOR_UNPOWERED;
		mc->tool = g_strcmp0(scalar(m, "tool"), "true") == 0;
		mc->clean = g_strcmp0(scalar(m, "clean"), "true") == 0;
		g_ptr_array_add(self->machines, mc);
	}

	/* 2. recipes */
	list = (top != NULL) ? yaml_mapping_get_sequence_member(top, "recipes") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlNode *n = yaml_sequence_get_element(list, i);
		YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		YamlMapping *ins = (m != NULL) ? yaml_mapping_get_mapping_member(m, "in") : NULL;
		Recipe *r;
		g_autoptr(GList) keys = NULL;
		GList *k;

		if (m == NULL)
			continue;
		r = g_new0(Recipe, 1);
		r->machine = find_machine(self, scalar(m, "machine"));
		r->out = (scalar(m, "out") != NULL) ? craft_item_registry_lookup(items, scalar(m, "out")) : CRAFT_ITEM_NONE;
		r->tool = (scalar(m, "tool") != NULL) ? craft_item_registry_lookup(items, scalar(m, "tool")) : CRAFT_ITEM_NONE;
		if (r->machine == NULL || r->out == CRAFT_ITEM_NONE || ins == NULL ||
		    (scalar(m, "tool") != NULL && r->tool == CRAFT_ITEM_NONE))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: recipe %u names an unknown machine, item or tool",
			            path, i);
			g_free(r);
			return NULL;
		}
		keys = yaml_mapping_get_members(ins);
		for (k = keys; k != NULL && r->n_in < MIN(r->machine->inputs, MAX_INPUTS); k = k->next)
		{
			guint16 id = craft_item_registry_lookup(items, k->data);

			if (id == CRAFT_ITEM_NONE)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: recipe %u: no item called \"%s\"", path, i,
				            (const gchar *)k->data);
				g_free(r);
				return NULL;
			}
			r->in[r->n_in] = id;
			r->in_count[r->n_in] = (guint)num(ins, k->data, 1, 1, 64);
			r->n_in++;
		}
		r->count = (guint)num(m, "count", 1, 1, 64);
		r->seconds = num(m, "seconds", 5.0, 0.05, 3600.0);
		r->drop = (guint)num(m, "drop", 0, 0, 256);
		r->chance = num(m, "chance", 1.0, 0.0, 1.0);
		r->carbon = g_strcmp0(scalar(m, "air"), "carbon_dioxide") == 0;
		g_ptr_array_add(self->recipes, r);
	}
	return g_steal_pointer(&self);
}

/**
 * craft_processing_table_set_default:
 * @table: (nullable) (transfer none): the table machines made from now use
 *
 * The server sets this once it has loaded the table (machines are made by
 * name, from any region thread, and read it only).
 */
void
craft_processing_table_set_default(
	CraftProcessingTable *table
){
	if (table != NULL)
		g_object_ref(table);
	g_clear_object(&default_table);
	default_table = table;
}

/**
 * craft_processing_table_get_default:
 *
 * Returns: (transfer none) (nullable): the table machines use
 */
CraftProcessingTable *
craft_processing_table_get_default(void)
{
	return default_table;
}

/**
 * craft_processing_table_has_machine:
 * @self: a table
 * @block: a block's name
 *
 * Returns: whether @block is a workshop machine
 */
gboolean
craft_processing_table_has_machine(
	CraftProcessingTable *self,
	const gchar          *block
){
	g_return_val_if_fail(CRAFT_IS_PROCESSING_TABLE(self), FALSE);
	return find_machine(self, block) != NULL;
}

/**
 * craft_processing_table_recipes_for:
 * @self: a table
 * @output: an item
 *
 * Returns: (transfer container) (element-type utf8): the machines that
 *   make @output (for checks that every round can be made)
 */
GPtrArray *
craft_processing_table_recipes_for(
	CraftProcessingTable *self,
	guint16               output
){
	GPtrArray *out = g_ptr_array_new();
	guint i;

	g_return_val_if_fail(CRAFT_IS_PROCESSING_TABLE(self), out);
	for (i = 0; i < self->recipes->len; i++)
	{
		const Recipe *r = g_ptr_array_index(self->recipes, i);

		if (r->out == output)
			g_ptr_array_add(out, r->machine->block);
	}
	return out;
}

/* ── the machine ─────────────────────────────────────────────────────── */

struct _CraftProcessor
{
	CraftBlockEntity    parent_instance;

	const Machine      *machine;
	CraftProcessingTable *table;   /* (owned) */
	CraftItemRegistry  *items;     /* (owned) */
	CraftSmeltingTable *smelting;  /* (owned) */
	const Recipe       *working;   /* the recipe under way, or %NULL */
	gdouble             progress;  /* ticks of work done on it */
	gdouble             need;      /* ticks it takes */
	guint               burn;      /* fuel ticks left */
	guint               burn_full; /* the last fuel's ticks */
	gint                drop;      /* the fall below to water, as of its last look (-1: none) */
	CraftPowerFlow      power;
	CraftPowerFault     fault;       /* what was wrong with it at the last tick (0.97) */
	gdouble             volts;
	gdouble             share;       /* how much of what it wants it got */
	gboolean            running;
	gboolean              on_mars;   /* seen as it ticks (0.80) */
	gboolean              dusty;     /* it needs a closed room and is in none (0.83) */
	guint                 room_age;
	guint                 lacks;     /* why it has nothing to work on (0.97), LACKS_* */
	gchar                 locked[64]; /* the research its owner has not done for what it would make, or "" */
};

static void craft_processor_power_init (CraftPowerDeviceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftProcessor, craft_processor, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_processor_power_init))

static guint
fuel_slot(
	CraftProcessor *self
){
	return self->machine->inputs;
}

static guint
tool_slot(
	CraftProcessor *self
){
	return self->machine->inputs + (self->machine->power == CRAFT_PROCESSOR_FUEL ? 1 : 0);
}

/**
 * craft_processor_output_slot:
 * @self: a machine
 *
 * Returns: the slot its output goes into (the last)
 */
guint
craft_processor_output_slot(
	CraftProcessor *self
){
	g_return_val_if_fail(CRAFT_IS_PROCESSOR(self), 0);
	return tool_slot(self) + (self->machine->tool ? 1 : 0);
}

/**
 * craft_processor_get_machine:
 * @self: a machine
 *
 * Returns: (transfer none): its block's name
 */
const gchar *
craft_processor_get_machine(
	CraftProcessor *self
){
	g_return_val_if_fail(CRAFT_IS_PROCESSOR(self), NULL);
	return self->machine->block;
}

/* power: a load of power.yaml's spec for its block, while it works */
static const CraftPowerSpec *
power_spec(
	CraftProcessor *self
){
	CraftPowerTable *table = craft_power_table_get_default();

	return (table != NULL && self->machine->power == CRAFT_PROCESSOR_ELECTRIC)
	       ? craft_power_table_get_spec(table, self->machine->block) : NULL;
}

static guint
proc_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	const CraftPowerSpec *spec = power_spec(CRAFT_PROCESSOR(dev));

	if (spec == NULL)
		return 0;
	memset(ports, 0, sizeof(CraftPowerPort) * 2);
	ports[0].role = CRAFT_POWER_ROLE_LOAD;
	ports[0].current = spec->current;
	ports[0].min_voltage = spec->min_voltage;
	ports[0].max_voltage = spec->max_voltage;
	ports[0].faces = CRAFT_POWER_FACES_ALL;
	return 1;
}

static gdouble
proc_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	CraftProcessor *self = CRAFT_PROCESSOR(dev);
	const CraftPowerSpec *spec = power_spec(self);

	(void)port;
	(void)dt;
	return (spec != NULL && self->working != NULL && craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(self)))
	       ? spec->watts : 0.0;
}

static void
proc_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	(void)port;
	(void)dt;
	CRAFT_PROCESSOR(dev)->power = *flow;
}

static void
craft_processor_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = proc_ports;
	iface->want = proc_want;
	iface->settle = proc_settle;
}

/* how far below the machine open space falls to water (-1: it does not) */
static gint
drop_to_water(
	CraftProcessor  *self,
	CraftEntityTick *ctx
){
	LrgVoxelWorld *world = ctx->region->world;
	LrgVoxelBlockRegistry *reg = lrg_voxel_world_get_registry(world);
	gint x;
	gint y;
	gint z;
	gint h;

	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &x, &y, &z);
	for (h = 1; h <= 256; h++)
	{
		guint16 id = lrg_voxel_world_get_voxel(world, x, y - h, z);
		const gchar *name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(reg, id) : NULL;

		/* the shot falls into water at the bottom (water is replaceable: look first) */
		if (g_strcmp0(name, "water") == 0)
			return h - 1;
		if (id == LRG_VOXEL_AIR || craft_blocks_is_replaceable(reg, id))
			continue;
		return -1;
	}
	return -1;
}

/* what keeps a machine from a recipe, the later the nearer it is to working */
enum { LACKS_INPUTS, LACKS_MARS, LACKS_TOOL, LACKS_DROP, LACKS_ROOM, LACKS_NOTHING };

/* what @r still wants to be worked now: its inputs, tool and drop, and room for its output */
static guint
recipe_lacks(
	CraftProcessor *self,
	const Recipe   *r
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	const CraftItemStack *out = craft_inventory_get(inv, craft_processor_output_slot(self));
	const CraftItemDef *def = craft_item_registry_get(self->items, r->out);
	guint i;
	guint s;

	if (r->machine != self->machine)
		return LACKS_INPUTS;
	for (i = 0; i < r->n_in; i++)
	{
		guint have = 0;

		for (s = 0; s < self->machine->inputs; s++)
		{
			const CraftItemStack *st = craft_inventory_get(inv, s);

			if (st->item == r->in[i])
				have += st->count;
		}
		if (have < r->in_count[i])
			return LACKS_INPUTS;
	}
	if (r->carbon && !self->on_mars)
		return LACKS_MARS;
	if (r->tool != CRAFT_ITEM_NONE && craft_inventory_get(inv, tool_slot(self))->item != r->tool)
		return LACKS_TOOL;
	if (r->drop > 0 && self->drop < (gint)r->drop)
		return LACKS_DROP;
	if (craft_item_stack_is_empty(out) ||
	    (out->item == r->out && def != NULL && out->count + r->count <= def->max_stack && out->data == 0))
		return LACKS_NOTHING;
	return LACKS_ROOM;
}

/* a machine all of whose recipes draw on Mars's air, somewhere else (0.80) */
static gboolean
needs_mars(
	CraftProcessor *self
){
	gboolean any = FALSE;
	guint i;

	if (self->on_mars)
		return FALSE;
	for (i = 0; i < self->table->recipes->len; i++)
	{
		const Recipe *r = g_ptr_array_index(self->table->recipes, i);

		if (r->machine != self->machine)
			continue;
		if (!r->carbon)
			return FALSE;
		any = TRUE;
	}
	return any;
}

/* the recipe it can work: of those that fit, the one with the greatest drop (the biggest shot), else the first;
 * @lacks: (out): what the one nearest to it still wants */
static const Recipe *
find_recipe(
	CraftProcessor *self,
	guint          *lacks
){
	const Recipe *best = NULL;
	guint i;

	*lacks = LACKS_INPUTS;

	for (i = 0; i < self->table->recipes->len; i++)
	{
		const Recipe *r = g_ptr_array_index(self->table->recipes, i);
		guint l = recipe_lacks(self, r);

		*lacks = MAX(*lacks, l);
		if (l == LACKS_NOTHING && (best == NULL || r->drop > best->drop))
			best = r;
	}
	return best;
}

/* uses @r's inputs (a tool stays, worn by one) and makes its output */
static void
finish(
	CraftProcessor *self,
	const Recipe   *r
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	guint out_slot = craft_processor_output_slot(self);
	guint i;
	guint s;

	for (i = 0; i < r->n_in; i++)
	{
		guint left = r->in_count[i];

		for (s = 0; s < self->machine->inputs && left > 0; s++)
		{
			CraftItemStack st = *craft_inventory_get(inv, s);
			guint take;

			if (st.item != r->in[i])
				continue;
			take = MIN(left, (guint)st.count);
			st.count = (guint16)(st.count - take);
			left -= take;
			craft_inventory_set(inv, s, st.count > 0 ? &st : NULL);
		}
	}
	if (r->tool != CRAFT_ITEM_NONE)
	{
		CraftItemStack t = *craft_inventory_get(inv, tool_slot(self));
		const CraftItemDef *td = craft_item_registry_get(self->items, t.item);

		if (td != NULL && td->durability > 0)
		{
			t.damage++;
			craft_inventory_set(inv, tool_slot(self), t.damage >= td->durability ? NULL : &t);
		}
	}
	/* a chance recipe (tungsten from basalt) may come up empty */
	if (r->chance < 1.0 && g_random_double() >= r->chance)
		return;
	{
		CraftItemStack out = *craft_inventory_get(inv, out_slot);

		if (craft_item_stack_is_empty(&out))
		{
			out.item = r->out;
			out.count = 0;
			out.damage = 0;
			out.data = 0;
		}
		out.count = (guint16)(out.count + r->count);
		craft_inventory_set(inv, out_slot, &out);
	}
}

static void
craft_processor_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftProcessor *self = CRAFT_PROCESSOR(entity);
	CraftInventory *inv = craft_block_entity_get_inventory(entity);
	gboolean was = self->running;
	/* (whether it asked for the power that came: between two pieces it does not) */
	gboolean asked = self->working != NULL && craft_block_entity_get_enabled(entity);
	gdouble step = 0.0;

	{
		gint x;
		gint y;
		gint z;

		craft_block_entity_get_position(entity, &x, &y, &z);
		self->on_mars = craft_dimension_at((gdouble)x, (gdouble)z) == CRAFT_DIMENSION_MARS;
		/* chips are etched only out of the wind and the dust */
		if (self->machine->clean && self->room_age++ % 100 == 0)
			self->dusty = !craft_cooling_room_closed(ctx->region, x, y, z, NULL);
	}
	/* a shot tower's fall is looked at every second */
	if (self->machine->tool && ctx->region->ticks % 20 == 0)
		self->drop = drop_to_water(self, ctx);

	/* 1. what to work on: the recipe under way, while it still fits */
	if (self->working != NULL && recipe_lacks(self, self->working) != LACKS_NOTHING)
	{
		self->working = NULL;
		self->progress = 0.0;
	}
	if (self->working == NULL)
	{
		guint lacks;
		gchar locked[sizeof(self->locked)] = "";

		self->working = find_recipe(self, &lacks);
		/* only what its owner has researched (0.44) */
		if (self->working != NULL &&
		    !craft_progression_allows(ctx->server, craft_block_entity_get_owner(entity), FALSE, self->working->out))
		{
			const CraftResearchNode *node = (ctx->server->research != NULL)
			                                ? craft_research_table_unlocked_by(ctx->server->research, self->working->out) : NULL;

			/* (its name and not the node: a reload of the mods makes new ones) */
			g_strlcpy(locked, node != NULL ? node->name : "?", sizeof(locked));
			/* (a mod's may be longer, and is not cut in the middle of a letter) */
			{
				const gchar *end;

				if (!g_utf8_validate(locked, -1, &end))
					locked[end - locked] = '\0';
			}
			self->working = NULL;
		}
		/* its window says so when that changes */
		if (lacks != self->lacks || strcmp(locked, self->locked) != 0)
			craft_block_entity_changed(entity);
		self->lacks = lacks;
		g_strlcpy(self->locked, locked, sizeof(self->locked));
		self->progress = 0.0;
		self->need = (self->working != NULL) ? MAX(1.0, self->working->seconds / ctx->dt / (1.0 + craft_compute_bonus(ctx->server, craft_block_entity_get_owner(entity), "materials"))) : 0.0;
	}

	/* 2. the work it does this tick */
	if (self->working != NULL && !self->dusty && craft_block_entity_get_enabled(entity))
	{
		switch (self->machine->power)
		{
		case CRAFT_PROCESSOR_FUEL:
			if (self->burn == 0)
			{
				CraftItemStack f = *craft_inventory_get(inv, fuel_slot(self));
				guint ticks = craft_item_stack_is_empty(&f) ? 0 : craft_smelting_table_get_fuel(self->smelting, f.item);

				if (ticks > 0)
				{
					self->burn = self->burn_full = ticks;
					/* the fuel it lit, into the air (0.47) */
					{
						const CraftItemDef *d = craft_item_registry_get(self->items, f.item);

						if (d != NULL)
							craft_pollution_from_item(entity, ctx, d->name, 1);
					}
					f.count--;
					craft_inventory_set(inv, fuel_slot(self), f.count > 0 ? &f : NULL);
				}
			}
			if (self->burn > 0)
				step = 1.0;
			break;
		case CRAFT_PROCESSOR_ELECTRIC:
			{
				const CraftPowerSpec *spec = power_spec(self);

				step = (spec != NULL && spec->watts > 0.0) ? CLAMP(self->power.given / spec->watts, 0.0, 1.0) : 1.0;
				if (step < 0.05)
					step = 0.0;
				break;
			}
		case CRAFT_PROCESSOR_UNPOWERED:
		default:
			step = 1.0;
			break;
		}
		self->progress += step;
		if (self->progress >= self->need)
		{
			finish(self, self->working);
			self->working = NULL;
			self->progress = 0.0;
		}
	}
	if (self->burn > 0)
		self->burn--;
	if (self->machine->power == CRAFT_PROCESSOR_ELECTRIC)
	{
		const CraftPowerSpec *spec = power_spec(self);
		gdouble share = !asked ? self->share : (spec != NULL && spec->watts > 0.0) ? CLAMP(self->power.given / spec->watts, 0.0, 1.0) : 1.0;

		/* its window says so when that changes */
		if (self->fault != self->power.fault || fabs(share - self->share) > 0.02)
			craft_block_entity_changed(entity);
		self->fault = self->power.fault;
		self->volts = self->power.voltage;
		self->share = share;
	}
	memset(&self->power, 0, sizeof(self->power));
	self->running = (step > 0.0);
	if (self->running != was || self->running)
		craft_block_entity_changed(entity);
}

static gboolean
craft_processor_accepts(
	CraftBlockEntity *entity,
	guint             slot,
	guint16           item
){
	CraftProcessor *self = CRAFT_PROCESSOR(entity);
	guint i;
	guint k;

	if (slot == craft_processor_output_slot(self))
		return FALSE;
	if (self->machine->power == CRAFT_PROCESSOR_FUEL && slot == fuel_slot(self))
		return craft_smelting_table_get_fuel(self->smelting, item) > 0;
	for (i = 0; i < self->table->recipes->len; i++)
	{
		const Recipe *r = g_ptr_array_index(self->table->recipes, i);

		if (r->machine != self->machine)
			continue;
		if (self->machine->tool && slot == tool_slot(self))
		{
			if (r->tool == item)
				return TRUE;
			continue;
		}
		for (k = 0; k < r->n_in; k++)
			if (r->in[k] == item)
				return TRUE;
	}
	return FALSE;
}

static void
craft_processor_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftProcessor *self = CRAFT_PROCESSOR(entity);
	g_autofree gchar *line = NULL;

	g_variant_dict_insert(props, "title", "s", self->machine->label);
	g_variant_dict_insert(props, "bar:work", "d", self->need > 0.0 ? CLAMP(self->progress / self->need, 0.0, 1.0) : 0.0);
	if (self->machine->power == CRAFT_PROCESSOR_FUEL)
		g_variant_dict_insert(props, "bar:fuel", "d", self->burn_full > 0 ? (gdouble)self->burn / self->burn_full : 0.0);
	if (self->working != NULL)
	{
		const CraftItemDef *def = craft_item_registry_get(self->items, self->working->out);

		line = g_strdup_printf("text:making %u %s", self->working->count, def != NULL ? def->name : "?");
	}
	else if (self->dusty)
		line = g_strdup("text:idle: it needs a clean, closed room: this one is open somewhere, or too large");
	else if (self->locked[0] != '\0')
		line = g_strdup_printf("text:idle: its owner has not researched %s", self->locked);
	else if (needs_mars(self) || self->lacks == LACKS_MARS)
		line = g_strdup("text:idle: it takes carbon dioxide from the air of Mars");
	else
		/* ("put in what a recipe needs" was all it said, with the lead in it and no mould) */
		line = g_strdup(self->lacks == LACKS_TOOL ? "text:idle: it needs the mould or die for it in its tool slot"
		                : self->lacks == LACKS_DROP ? "text:idle: shot needs a longer fall into water below it"
		                : self->lacks == LACKS_ROOM ? "text:idle: take out what it made"
		                : "text:idle: put in what a recipe needs");
	g_variant_dict_insert(props, line, "s", "");
	/* why nothing moves, or not as fast as it might */
	if (!craft_block_entity_get_enabled(entity))
		g_variant_dict_insert(props, "text:switched off by a computer", "s", "");
	else if (self->machine->power == CRAFT_PROCESSOR_FUEL)
	{
		/* (0.97) it said what it was making, and made nothing.  (What it burns
		 * is lit when the last is out, so an empty slot is no fuel only then) */
		if (self->working != NULL && self->burn == 0 &&
		    craft_item_stack_is_empty(craft_inventory_get(craft_block_entity_get_inventory(entity), fuel_slot(self))))
			g_variant_dict_insert(props, "text:no fuel: it burns coal, charcoal or wood", "s", "");
	}
	else if (self->machine->power == CRAFT_PROCESSOR_ELECTRIC && power_spec(self) != NULL)
	{
		const CraftPowerSpec *spec = power_spec(self);
		g_autofree gchar *what = craft_power_trouble(spec, (self->fault == CRAFT_POWER_FAULT_NONE && self->working != NULL && self->share < 0.05)
		                                                   ? CRAFT_POWER_FAULT_NO_VOLTAGE : self->fault, self->volts);
		g_autofree gchar *said = (what != NULL) ? g_strdup_printf("text:%s", what)
		                         : (self->working != NULL && self->share < 0.95) ? g_strdup_printf("text:slow: it gets %.0f %% of the power it wants", 100.0 * self->share) : NULL;

		if (said != NULL)
			g_variant_dict_insert(props, said, "s", "");
	}
	if (self->dusty && self->working != NULL)
		g_variant_dict_insert(props, "text:it stands still: it needs a clean, closed room: this one is open somewhere, or too large", "s", "");
	if (self->machine->tool && self->drop >= 0)
	{
		g_autofree gchar *drop = g_strdup_printf("text:drop to water: %d blocks", self->drop);

		g_variant_dict_insert(props, drop, "s", "");
	}
}

static guint16
craft_processor_block_state(
	CraftBlockEntity *entity
){
	return CRAFT_PROCESSOR(entity)->running ? 1 : 0;
}

static void
craft_processor_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftProcessor *self = CRAFT_PROCESSOR(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_processor_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "burn", "u", self->burn);
	g_variant_dict_insert(state, "burn-full", "u", self->burn_full);
}

static void
craft_processor_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftProcessor *self = CRAFT_PROCESSOR(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_processor_parent_class)->load(entity, state);
	g_variant_lookup(state, "burn", "u", &self->burn);
	g_variant_lookup(state, "burn-full", "u", &self->burn_full);
	self->burn = MIN(self->burn, 1000000u);
	self->burn_full = MAX(self->burn_full, self->burn);
}

static void
craft_processor_finalize(
	GObject *object
){
	CraftProcessor *self = CRAFT_PROCESSOR(object);

	g_clear_object(&self->table);
	g_clear_object(&self->items);
	g_clear_object(&self->smelting);
	G_OBJECT_CLASS(craft_processor_parent_class)->finalize(object);
}

static void
craft_processor_class_init(
	CraftProcessorClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = craft_processor_finalize;
	be->kind = "processor";
	be->tick = craft_processor_tick;
	be->accepts = craft_processor_accepts;
	be->describe = craft_processor_describe;
	be->block_state = craft_processor_block_state;
	be->save = craft_processor_save;
	be->load = craft_processor_load;
}

static void
craft_processor_init(
	CraftProcessor *self
){
	self->drop = -1;
	self->share = 1.0;
}

/**
 * craft_processor_new_for_block:
 * @block: a block's name
 * @items: the item registry
 * @smelting: the smelting table (its fuels)
 *
 * Returns: (transfer full) (nullable): the machine of a workshop block
 *   (data/processing.yaml), or %NULL when @block is not one
 */
CraftBlockEntity *
craft_processor_new_for_block(
	const gchar        *block,
	CraftItemRegistry  *items,
	CraftSmeltingTable *smelting
){
	CraftProcessingTable *table = craft_processing_table_get_default();
	const Machine *m = (table != NULL) ? find_machine(table, block) : NULL;
	CraftProcessor *self;
	guint slots;

	if (m == NULL || !CRAFT_IS_SMELTING_TABLE(smelting))
		return NULL;
	self = g_object_new(CRAFT_TYPE_PROCESSOR, NULL);
	self->machine = m;
	self->table = g_object_ref(table);
	self->items = g_object_ref(items);
	self->smelting = g_object_ref(smelting);
	slots = m->inputs + (m->power == CRAFT_PROCESSOR_FUEL ? 1 : 0) + (m->tool ? 1 : 0) + 1;
	craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(self), craft_inventory_new(slots, items));
	return CRAFT_BLOCK_ENTITY(self);
}
