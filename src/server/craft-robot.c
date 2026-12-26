/* craft-robot.c - robots: mobile computers that move, dig, build and carry (0.40)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A robot is an entity that carries a computer (CraftComputer with the
 * robot as its CraftComputerHost) and does what that computer's programs
 * tell it.  Everything about it is on the grid: it stands in one block,
 * faces north, east, south or west, never falls, and moves a whole block
 * at a time.
 *
 *   kinds      data/robots.yaml (CraftRobotTable): how many modes its
 *              panel has, its cargo and upgrade slots, battery, speeds
 *              and costs.  The worker robot has four modes; another kind
 *              is only a new entry and a model.
 *   inventory  its cargo slots, then its tool, its upgrade slots and its
 *              disk slot (craft_robot_slot_tool() and friends).  It is
 *              also its computer's inventory, so the panel's slots are
 *              the computer window's.
 *   actions    moving, turning and digging take ticks: a program starts
 *              one with host.call("forward") and gets a task number back
 *              at once; when it is done the computer gets
 *              `robot_done` (task, ok, reason).  The BIOS's robot API
 *              waits for it, so robot.forward() returns when the robot
 *              has arrived.  Looking, placing, inventory work and the
 *              like answer at once.  One action at a time.
 *   battery    moving and digging cost watt-hours (the kind's move-wh and
 *              dig-wh); running a program costs its idle watts.  Empty,
 *              the computer stops (its program waits, as an unpowered
 *              computer does) until it is charged at a dock or given a
 *              battery cell (robot.refuel()).
 *   modes      a mode is a button on its panel with a label and a
 *              program (bound by the panel's owner or by a program:
 *              robot.bindMode, robot.setModeLabel).  Selecting a mode
 *              reboots the computer; its shell runs the mode's program.
 *              Labels and bindings are kept in the robot's own files
 *              (.modes), so they survive being picked up.
 *   the panel  using a robot opens its computer's window with the
 *              robot's buttons (one a mode, then start, stop and
 *              reboot), its lines (battery, position, pairing code) and
 *              the computer's screen as its debug terminal.
 *
 * Threads: a robot belongs to the region it stands in, like any entity;
 * its computer runs in the robot's tick on that region's thread.
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>
#include <sys/random.h>

/* the way a facing looks: north, east, south, west */
static const gint facing_dir[4][2] = { { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 } };
static const gchar *const facing_names[4] = { "north", "east", "south", "west" };

/* watt-hours a battery cell puts into a robot */
#define CELL_WH        (50.0)
/* the farthest a scanner looks */
#define SCAN_RADIUS    (8)

/* ── the table of kinds ──────────────────────────────────────────────── */

struct _CraftRobotTable
{
	GObject    parent_instance;

	GPtrArray *specs;   /* (element-type CraftRobotSpec) owned */
};

G_DEFINE_FINAL_TYPE(CraftRobotTable, craft_robot_table, G_TYPE_OBJECT)

static void
spec_free(
	gpointer data
){
	CraftRobotSpec *s = data;

	g_free(s->name);
	g_strfreev(s->labels);
	g_strfreev(s->programs);
	g_free(s);
}

static void
craft_robot_table_finalize(
	GObject *object
){
	g_ptr_array_unref(CRAFT_ROBOT_TABLE(object)->specs);
	G_OBJECT_CLASS(craft_robot_table_parent_class)->finalize(object);
}

static void
craft_robot_table_class_init(
	CraftRobotTableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_robot_table_finalize;
}

static void
craft_robot_table_init(
	CraftRobotTable *self
){
	self->specs = g_ptr_array_new_with_free_func(spec_free);
}

/* a number member, clamped; @fallback when missing or not a number */
static gdouble
num(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback,
	gdouble      lo,
	gdouble      hi
){
	YamlNode *n = yaml_mapping_get_member(m, key);
	const gchar *text;
	gchar *end = NULL;
	gdouble v;

	if (n == NULL || yaml_node_get_node_type(n) != YAML_NODE_SCALAR || (text = yaml_node_get_scalar(n)) == NULL)
		return fallback;
	v = g_ascii_strtod(text, &end);
	if (end == text || !isfinite(v))
		return fallback;
	return CLAMP(v, lo, hi);
}

/* 1 to 32 of a-z, 0-9 and _: what a robot kind's name (and item) may be */
static gboolean
valid_name(
	const gchar *name
){
	gsize i;
	gsize len = (name != NULL) ? strlen(name) : 0;

	if (len == 0 || len > 32)
		return FALSE;
	for (i = 0; i < len; i++)
		if (!g_ascii_islower(name[i]) && !g_ascii_isdigit(name[i]) && name[i] != '_')
			return FALSE;
	return TRUE;
}

/* a list of texts of a robot, at most @most of them; NULL without one */
static gchar **
words(
	YamlMapping *m,
	const gchar *key,
	guint        most
){
	YamlSequence *q = yaml_mapping_has_member(m, key) ? yaml_mapping_get_sequence_member(m, key) : NULL;
	GPtrArray *out;
	guint i;

	if (q == NULL)
		return NULL;
	out = g_ptr_array_new();
	for (i = 0; i < yaml_sequence_get_length(q) && i < most; i++)
	{
		const gchar *t = yaml_sequence_get_string_element(q, i);

		g_ptr_array_add(out, g_strdup(t != NULL && strlen(t) <= 24 ? t : ""));
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/**
 * craft_robot_table_load:
 * @data_dir: (nullable) (type filename): the data directory, or %NULL
 *   for the game's
 * @error: return location for a #GError
 *
 * Reads data/robots.yaml (`robots: [ { name, modes, cargo, ... } ]`; see
 * the file).  Numbers out of range are clamped; a kind without a valid
 * name, or a second of a name, is an error.  A missing file is an empty
 * table.
 *
 * Returns: (transfer full) (nullable): the table
 */
CraftRobotTable *
craft_robot_table_load(
	const gchar  *data_dir,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(data_dir != NULL ? data_dir : craft_get_data_dir(), "robots.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	g_autoptr(CraftRobotTable) self = g_object_new(CRAFT_TYPE_ROBOT_TABLE, NULL);
	YamlNode *root;
	YamlSequence *list;
	guint i;

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return g_steal_pointer(&self);
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	list = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
	       ? yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "robots") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && i < 64; i++)
	{
		YamlNode *n = yaml_sequence_get_element(list, i);
		YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		YamlNode *name_node = (m != NULL) ? yaml_mapping_get_member(m, "name") : NULL;
		const gchar *name = (name_node != NULL && yaml_node_get_node_type(name_node) == YAML_NODE_SCALAR)
		                    ? yaml_node_get_scalar(name_node) : NULL;
		CraftRobotSpec *s;

		if (m == NULL)
			continue;
		if (!valid_name(name) || craft_robot_table_lookup(self, name) != NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY,
			            "%s: robot %u has no name, a name that is not 1-32 of a-z, 0-9 and _, or a name already used",
			            path, i);
			return NULL;
		}
		s = g_new0(CraftRobotSpec, 1);
		s->name = g_strdup(name);
		s->modes = (guint)num(m, "modes", 4, 1, CRAFT_ROBOT_MAX_MODES);
		s->cargo = (guint)num(m, "cargo", 16, 1, 27);
		s->upgrades = (guint)num(m, "upgrades", 2, 0, 4);
		s->battery_wh = num(m, "battery-wh", 200.0, 1.0, 100000.0);
		s->move_ticks = (guint)num(m, "move-ticks", 8, 1, 200);
		s->turn_ticks = (guint)num(m, "turn-ticks", 4, 1, 200);
		s->dig_speed = num(m, "dig-speed", 1.0, 0.05, 20.0);
		s->move_wh = num(m, "move-wh", 0.2, 0.0, 1000.0);
		s->dig_wh = num(m, "dig-wh", 0.5, 0.0, 1000.0);
		s->idle_w = num(m, "idle-w", 10.0, 0.0, 100000.0);
		s->health = num(m, "health", 40.0, 1.0, 100000.0);
		s->labels = words(m, "labels", s->modes);
		s->programs = words(m, "programs", s->modes);
		g_ptr_array_add(self->specs, s);
	}
	return g_steal_pointer(&self);
}

/**
 * craft_robot_table_lookup:
 * @self: a table
 * @name: a kind's name
 *
 * Returns: (transfer none) (nullable): the kind
 */
const CraftRobotSpec *
craft_robot_table_lookup(
	CraftRobotTable *self,
	const gchar     *name
){
	guint i;

	g_return_val_if_fail(CRAFT_IS_ROBOT_TABLE(self), NULL);
	for (i = 0; name != NULL && i < self->specs->len; i++)
	{
		const CraftRobotSpec *s = g_ptr_array_index(self->specs, i);

		if (g_strcmp0(s->name, name) == 0)
			return s;
	}
	return NULL;
}

/* ── the robot ───────────────────────────────────────────────────────── */

typedef struct
{
	const CraftRobotSpec *spec;
	CraftItemRegistry    *items;          /* (owned) */
	CraftComputer        *computer;       /* (owned) its brain; the robot is its host */
	CraftInventory       *inventory;      /* (owned) cargo, tool, upgrades, disk */
	guint64               uid;            /* lasting id: robots.yaml, remote commands */
	gchar                *owner;          /* (owned) (nullable) who put it down */
	gint                  block[3];       /* the block it stands in */
	gint                  facing;         /* 0 north, 1 east, 2 south, 3 west */
	guint64               fire_ready;     /* region tick its gun may fire again (0.41) */
	gdouble               battery;        /* watt-hours */
	guint                 mode;           /* 1..modes; 0: none chosen */
	gchar                *labels[CRAFT_ROBOT_MAX_MODES];   /* (owned) (nullable) */
	gchar                *programs[CRAFT_ROBOT_MAX_MODES]; /* (owned) (nullable) paths in its files */
	gboolean              modes_loaded;   /* .modes was read from its files */
	gboolean              modes_kept;     /* and there is one (0.97) */
	gchar                 pairing[16];    /* ten letters and digits for remote commands */
	guint                 failures;       /* wrong pairing codes in a row */
	gint64                locked_until;   /* monotonic us: radio commands refused until then */
	guint                 selected;       /* the cargo slot place/drop work on, 0-based */

	/* the action in progress */
	CraftRobotAction      action;
	guint                 task;           /* its number, for robot_done */
	guint                 next_task;
	guint                 ticks_left;
	guint                 ticks_total;
	gdouble               from[3];        /* where it was drawn at the start */
	gint                  to[3];          /* the block it moves into or digs */
	gdouble               yaw_from;
	gint                  facing_to;

	gboolean              attached;       /* the server set its computer up (files, limits) */
	gdouble               floor;          /* how high it stands in its block (on a dock's pad) */
	gboolean              window_dirty;   /* its panel should be sent again */
	gboolean              stopped;        /* switched off on its panel */
} CraftRobotPrivate;

static void craft_robot_host_init (CraftComputerHostInterface *iface);

G_DEFINE_TYPE_WITH_CODE(CraftRobot, craft_robot, CRAFT_TYPE_ENTITY,
                        G_ADD_PRIVATE(CraftRobot)
                        G_IMPLEMENT_INTERFACE(CRAFT_TYPE_COMPUTER_HOST, craft_robot_host_init))

#define PRIV(r) ((CraftRobotPrivate *)craft_robot_get_instance_private(r))

static gdouble
facing_yaw(
	gint facing
){
	static const gdouble yaws[4] = { 0.0, -90.0, 180.0, 90.0 };

	return yaws[facing & 3];
}

/* puts the entity where its block is (its feet on the block's floor) */
static void
sync_entity(
	CraftRobot *self
){
	CraftRobotPrivate *p = PRIV(self);

	craft_entity_set_position(CRAFT_ENTITY(self), p->block[0] + 0.5, p->block[1] + p->floor, p->block[2] + 0.5);
	craft_entity_set_yaw(CRAFT_ENTITY(self), facing_yaw(p->facing));
}

/* the block @dir away: 0 front, 1 back, 2 up, 3 down, 4 left, 5 right */
static void
neighbour(
	CraftRobot *self,
	guint       dir,
	gint       *out
){
	CraftRobotPrivate *p = PRIV(self);
	gint f = p->facing;

	memcpy(out, p->block, sizeof(p->block));
	switch (dir)
	{
	case 0:
		out[0] += facing_dir[f][0];
		out[2] += facing_dir[f][1];
		break;
	case 1:
		out[0] -= facing_dir[f][0];
		out[2] -= facing_dir[f][1];
		break;
	case 2:
		out[1] += 1;
		break;
	case 3:
		out[1] -= 1;
		break;
	case 4:
		out[0] += facing_dir[(f + 3) & 3][0];
		out[2] += facing_dir[(f + 3) & 3][1];
		break;
	default:
		out[0] += facing_dir[(f + 1) & 3][0];
		out[2] += facing_dir[(f + 1) & 3][1];
		break;
	}
}

/* ── modes kept in its files ─────────────────────────────────────────── */

static gboolean valid_field (const gchar *text, gsize max);

#define MODES_FILE ".modes"

/* reads labels and bindings from the robot's own .modes file (once its computer has files) */
static void
load_modes(
	CraftRobot *self
){
	CraftRobotPrivate *p = PRIV(self);
	g_autoptr(GBytes) bytes = NULL;
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;
	gsize len;
	const gchar *data;
	guint i;

	/* its files are only known once the server has set its computer up */
	if (p->modes_loaded || !p->attached)
		return;
	p->modes_loaded = TRUE;
	bytes = craft_computer_fs_read(p->computer, MODES_FILE, NULL);
	p->modes_kept = bytes != NULL;
	if (bytes == NULL)
	{
		/* (0.97) nothing bound yet: what its kind comes with */
		for (i = 0; p->spec->labels != NULL && p->spec->labels[i] != NULL; i++)
			if (p->labels[i] == NULL && *p->spec->labels[i] != '\0')
				p->labels[i] = g_strdup(p->spec->labels[i]);
		for (i = 0; p->spec->programs != NULL && p->spec->programs[i] != NULL; i++)
			if (p->programs[i] == NULL && *p->spec->programs[i] != '\0')
				p->programs[i] = g_strdup(p->spec->programs[i]);
		return;
	}
	data = g_bytes_get_data(bytes, &len);
	text = g_strndup(data, MIN(len, (gsize)4096));
	/* one line a mode: "<n>\t<label>\t<program>" */
	lines = g_strsplit(text, "\n", CRAFT_ROBOT_MAX_MODES + 1);
	for (i = 0; lines[i] != NULL; i++)
	{
		g_auto(GStrv) f = g_strsplit(lines[i], "\t", 3);
		guint64 n;

		if (g_strv_length(f) < 3 || !g_ascii_string_to_unsigned(f[0], 10, 1, p->spec->modes, &n, NULL))
			continue;
		/* Fix: CWE-20 - a program may write .modes: only valid one-line text is taken */
		g_free(p->labels[n - 1]);
		g_free(p->programs[n - 1]);
		p->labels[n - 1] = (*f[1] != '\0' && valid_field(f[1], 24)) ? g_strdup(f[1]) : NULL;
		p->programs[n - 1] = (*f[2] != '\0' && valid_field(f[2], 128)) ? g_strdup(f[2]) : NULL;
	}
}

/* writes labels and bindings back to .modes */
static void
save_modes(
	CraftRobot *self
){
	CraftRobotPrivate *p = PRIV(self);
	GString *out;
	guint i;

	if (!p->attached)
		return;
	out = g_string_new(NULL);
	for (i = 0; i < p->spec->modes; i++)
		g_string_append_printf(out, "%u\t%s\t%s\n", i + 1, p->labels[i] != NULL ? p->labels[i] : "",
		                       p->programs[i] != NULL ? p->programs[i] : "");
	p->modes_kept = craft_computer_fs_write(p->computer, MODES_FILE, (const guint8 *)out->str, out->len, FALSE, NULL);
	g_string_free(out, TRUE);
}

/* a label or a program path: one line of printable text, no tabs */
static gboolean
valid_field(
	const gchar *text,
	gsize        max
){
	const gchar *c;

	if (text == NULL || strlen(text) > max || !g_utf8_validate(text, -1, NULL))
		return FALSE;
	for (c = text; *c != '\0'; c++)
		if ((guchar)*c < 32)
			return FALSE;
	return TRUE;
}

/* ── the host: what its computer sees ────────────────────────────────── */

static const gchar *const side_names[6] = { "front", "back", "top", "bottom", "left", "right" };

static void
host_get_position(
	CraftComputerHost *host,
	gint              *x,
	gint              *y,
	gint              *z
){
	CraftRobotPrivate *p = PRIV(CRAFT_ROBOT(host));

	*x = p->block[0];
	*y = p->block[1];
	*z = p->block[2];
}

static CraftBlockEntity *
host_peripheral(
	CraftComputerHost *host,
	CraftEntityTick   *ctx,
	const gchar       *name
){
	guint i;

	for (i = 0; i < 6; i++)
		if (g_strcmp0(name, side_names[i]) == 0)
		{
			gint at[3];

			neighbour(CRAFT_ROBOT(host), i, at);
			return craft_region_block_entity_at(ctx->region, at[0], at[1], at[2]);
		}
	return NULL;
}

static void
host_peripheral_names(
	CraftComputerHost *host,
	CraftEntityTick   *ctx,
	GPtrArray         *names
){
	guint i;

	for (i = 0; i < 6; i++)
		if (host_peripheral(host, ctx, side_names[i]) != NULL)
			g_ptr_array_add(names, g_strdup(side_names[i]));
}

static gboolean
host_powered(
	CraftComputerHost *host
){
	return PRIV(CRAFT_ROBOT(host))->battery > 0.0;
}

static void
host_changed(
	CraftComputerHost *host
){
	PRIV(CRAFT_ROBOT(host))->window_dirty = TRUE;
}

static const gchar *
host_kind(
	CraftComputerHost *host
){
	(void)host;
	return "robot";
}

static void
host_describe(
	CraftComputerHost *host,
	GVariantDict      *props
){
	CraftRobot *self = CRAFT_ROBOT(host);
	CraftRobotPrivate *p = PRIV(self);
	g_autofree gchar *battery = g_strdup_printf("text:battery %.0f / %.0f Wh", p->battery, p->spec->battery_wh);
	g_autofree gchar *where = g_strdup_printf("text:at %d %d %d facing %s", p->block[0], p->block[1], p->block[2],
	                                          facing_names[p->facing & 3]);
	g_autofree gchar *code = g_strdup_printf("text:pairing code %s  id %016" G_GINT64_MODIFIER "x", p->pairing, p->uid);
	guint i;

	load_modes(self);
	g_variant_dict_insert(props, "layout", "s", "robot");
	g_variant_dict_insert(props, "title", "s", "Robot");
	g_variant_dict_insert(props, "modes", "u", p->spec->modes);
	g_variant_dict_insert(props, "mode", "u", p->mode);
	g_variant_dict_insert(props, "slots-cargo", "u", p->spec->cargo);
	g_variant_dict_insert(props, battery, "s", "");
	g_variant_dict_insert(props, where, "s", "");
	g_variant_dict_insert(props, code, "s", "");
	g_variant_dict_insert(props, "bar:battery", "d", p->battery / p->spec->battery_wh);
	/* the mode buttons (the selected one starred), then start, stop, reboot */
	for (i = 0; i < p->spec->modes; i++)
	{
		g_autofree gchar *key = g_strdup_printf("button:%02u:mode%u", i, i + 1);
		g_autofree gchar *label = g_strdup_printf("%s%u %s", p->mode == i + 1 ? "*" : "", i + 1,
		                                          p->labels[i] != NULL ? p->labels[i] : "");

		g_variant_dict_insert(props, key, "s", label);
	}
	g_variant_dict_insert(props, "button:50:start", "s", "Start");
	g_variant_dict_insert(props, "button:51:stop", "s", "Stop");
	g_variant_dict_insert(props, "button:52:reboot", "s", "Reboot");
}

static void
host_action(
	CraftComputerHost *host,
	const gchar       *id,
	const gchar       *arg
){
	CraftRobot *self = CRAFT_ROBOT(host);
	guint64 n;

	(void)arg;
	if (g_str_has_prefix(id, "mode") && g_ascii_string_to_unsigned(id + 4, 10, 1, CRAFT_ROBOT_MAX_MODES, &n, NULL))
		craft_robot_select_mode(self, (guint)n);
	else if (g_strcmp0(id, "start") == 0)
		craft_robot_start(self);
	else if (g_strcmp0(id, "stop") == 0)
		craft_robot_stop(self);
	else if (g_strcmp0(id, "reboot") == 0)
	{
		PRIV(self)->stopped = FALSE;
		craft_computer_shutdown(PRIV(self)->computer, TRUE);
	}
	PRIV(self)->window_dirty = TRUE;
}

static GVariant *
host_call(
	CraftComputerHost *host,
	CraftEntityTick   *ctx,
	const gchar       *method,
	GVariant          *args,
	gboolean          *handled,
	GError           **error
){
	CraftRobot *self = CRAFT_ROBOT(host);
	CraftRobotClass *klass = CRAFT_ROBOT_GET_CLASS(self);
	GVariant *out;

	/* a kind's own methods first (mods), then everyone's */
	if (klass->call != NULL)
	{
		out = klass->call(self, ctx, method, args, handled, error);
		if (*handled)
			return out;
	}
	*handled = TRUE;
	return craft_robot_call(self, ctx, method, args, error);
}

static void
craft_robot_host_init(
	CraftComputerHostInterface *iface
){
	iface->get_position = host_get_position;
	iface->peripheral = host_peripheral;
	iface->peripheral_names = host_peripheral_names;
	iface->powered = host_powered;
	iface->changed = host_changed;
	iface->kind = host_kind;
	iface->describe = host_describe;
	iface->action = host_action;
	iface->call = host_call;
}

/* ── its tick ────────────────────────────────────────────────────────── */

/* tells its program the action ended */
static void
done(
	CraftRobot  *self,
	gboolean     ok,
	const gchar *reason
){
	CraftRobotPrivate *p = PRIV(self);

	craft_computer_queue_event(p->computer, g_variant_new_parsed("('robot_done', [<%u>, <%b>, <%s>])", p->task, ok,
	                                                             reason != NULL ? reason : ""));
	p->action = CRAFT_ROBOT_ACTION_NONE;
	p->window_dirty = TRUE;
}

/* takes @wh from the battery; FALSE (and nothing taken) when it has less */
static gboolean
spend(
	CraftRobot *self,
	gdouble     wh
){
	CraftRobotPrivate *p = PRIV(self);

	/* (0.91) quicker work takes more of it */
	if (craft_robot_has_upgrade(self, "overclock_module"))
		wh *= 1.5;
	if (p->battery < wh)
		return FALSE;
	p->battery -= wh;
	return TRUE;
}

/* how much quicker it moves and digs (0.91) */
static gdouble
haste(
	CraftRobot *self
){
	return craft_robot_has_upgrade(self, "overclock_module") ? 2.0 : 1.0;
}

/* the tool it holds as an item, or %NULL */
static const CraftItemDef *
tool_def(
	CraftRobot *self
){
	CraftRobotPrivate *p = PRIV(self);
	const CraftItemStack *st = craft_inventory_get(p->inventory, craft_robot_slot_tool(self));

	return craft_item_stack_is_empty(st) ? NULL : craft_item_registry_get(p->items, st->item);
}

/* wears the tool by one use; a worn-out tool breaks */
static void
wear_tool(
	CraftRobot *self
){
	CraftRobotPrivate *p = PRIV(self);
	guint slot = craft_robot_slot_tool(self);
	const CraftItemStack *st = craft_inventory_get(p->inventory, slot);
	const CraftItemDef *def;
	CraftItemStack worn;

	if (craft_item_stack_is_empty(st) || (def = craft_item_registry_get(p->items, st->item)) == NULL ||
	    def->durability == 0)
		return;
	worn = *st;
	worn.damage++;
	craft_inventory_set(p->inventory, slot, worn.damage >= def->durability ? NULL : &worn);
}

/* puts @stack in its cargo; what does not fit falls at its feet */
static void
take_in(
	CraftRobot           *self,
	CraftEntityTick      *ctx,
	const CraftItemStack *stack
){
	CraftRobotPrivate *p = PRIV(self);
	CraftItemStack rest = *stack;
	CraftInventory *cargo_only;
	guint i;
	guint left;

	/* the cargo slots only: a temporary inventory over them, written back */
	cargo_only = craft_inventory_new(p->spec->cargo, p->items);
	for (i = 0; i < p->spec->cargo; i++)
		craft_inventory_set(cargo_only, i, craft_inventory_get(p->inventory, i));
	left = craft_inventory_add(cargo_only, stack);
	for (i = 0; i < p->spec->cargo; i++)
		craft_inventory_set(p->inventory, i, craft_inventory_get(cargo_only, i));
	g_object_unref(cargo_only);
	if (left > 0)
	{
		gdouble at[3] = { p->block[0] + 0.5, p->block[1] + 0.5, p->block[2] + 0.5 };

		rest.count = (guint16)left;
		craft_region_spawn_item(ctx->server, ctx->region, at, &rest, NULL);
	}
}

/* breaks the block at @at (drops into the cargo); FALSE when it cannot */
static void
finish_dig(
	CraftRobot      *self,
	CraftEntityTick *ctx,
	const gint      *at
){
	CraftServer *server = ctx->server;
	guint16 old = lrg_voxel_world_get_voxel(ctx->region->world, at[0], at[1], at[2]);
	g_autoptr(GArray) drops = NULL;
	g_autoptr(GArray) edits = NULL;
	CraftBlockEdit e;
	guint32 computer_id;
	guint i;

	if (old == LRG_VOXEL_AIR || craft_fluid_is_fluid(server, old))
	{
		done(self, FALSE, "nothing to dig");
		return;
	}
	if (!craft_claims_robot_allows(server, PRIV(self)->owner, at[0], at[2], CRAFT_CLAIM_ACTION_BUILD))
	{
		done(self, FALSE, "claimed land");
		return;
	}
	/* as a player's dig: a work light is picked up by hand only (it carries
	 * its charge), a computer's item keeps its id, crops and loot chests drop
	 * by their state */
	{
		CraftBlockEntity *be = craft_region_block_entity_at(ctx->region, at[0], at[1], at[2]);
		guint16 state = lrg_voxel_world_get_state(ctx->region->world, at[0], at[1], at[2]);

		if (be != NULL && CRAFT_IS_POWER_UNIT(be) &&
		    craft_power_unit_get_spec(CRAFT_POWER_UNIT(be))->kind == CRAFT_POWER_KIND_WORK_LIGHT)
		{
			done(self, FALSE, "pick that up by hand");
			return;
		}
		if (craft_material_table_break_time(server->materials, old, tool_def(self)) < 0.0)
		{
			done(self, FALSE, "unbreakable");
			return;
		}
		computer_id = (be != NULL && CRAFT_IS_COMPUTER(be)) ? craft_computer_get_id(CRAFT_COMPUTER(be)) : 0;
		drops = craft_material_table_roll_drops(server->materials, old, tool_def(self), g_random_int());
		lrg_voxel_world_set_voxel(ctx->region->world, at[0], at[1], at[2], LRG_VOXEL_AIR);
		if (craft_nature_dig(server, ctx->region, at[0], at[1], at[2], old, state))
			g_array_set_size(drops, 0);
	}
	edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	e.x = at[0];
	e.y = at[1];
	e.z = at[2];
	e.old_id = old;
	e.new_id = LRG_VOXEL_AIR;
	g_array_append_val(edits, e);
	craft_region_apply_edits(server, ctx->region, edits, 0.0);
	for (i = 0; i < drops->len; i++)
	{
		CraftItemStack *drop = &g_array_index(drops, CraftItemStack, i);

		if (computer_id != 0 && drop->item == craft_item_registry_for_block(PRIV(self)->items, old))
			drop->data = computer_id;
		take_in(self, ctx, drop);
	}
	wear_tool(self);
	done(self, TRUE, NULL);
}

static gboolean can_enter (CraftRobot *self, CraftEntityTick *ctx, const gint *at, const gchar **why);

/* a robot acts as its owner in claims (0.43) */
static gboolean
claim_allows(
	CraftRobot       *self,
	CraftEntityTick  *ctx,
	const gint       *at,
	CraftClaimAction  action
){
	return craft_claims_robot_allows(ctx->server, PRIV(self)->owner, at[0], at[2], action);
}

/* inside the world and loaded (what a robot's dig checks) */
static gboolean
in_world(
	CraftEntityTick *ctx,
	const gint      *at
){
	return at[1] >= ctx->server->level->min_y && at[1] <= ctx->server->level->max_y &&
	       lrg_voxel_world_has_chunk(ctx->region->world, at[0] >> CRAFT_CHUNK_SHIFT, at[1] >> CRAFT_CHUNK_SHIFT,
	                                 at[2] >> CRAFT_CHUNK_SHIFT);
}

static void
craft_robot_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CraftRobot *self = CRAFT_ROBOT(entity);
	CraftRobotPrivate *p = PRIV(self);
	guint i;

	/* 0. on a dock's pad it stands 2/16 higher (0.40) */
	{
		guint16 here = lrg_voxel_world_get_voxel(ctx->region->world, p->block[0], p->block[1], p->block[2]);
		gdouble floor_y = (here != LRG_VOXEL_AIR &&
		                   here == lrg_voxel_block_registry_lookup(ctx->server->registry, "robot_dock")) ? 2.0 / 16.0 : 0.0;

		if (floor_y != p->floor)
		{
			p->floor = floor_y;
			if (p->action == CRAFT_ROBOT_ACTION_NONE)
				sync_entity(self);
		}
	}

	/* 1. the action in progress moves on; drawn between its ends */
	if (p->action != CRAFT_ROBOT_ACTION_NONE)
	{
		gdouble t;

		if (p->ticks_left > 0)
			p->ticks_left--;
		t = 1.0 - (gdouble)p->ticks_left / (gdouble)MAX(p->ticks_total, 1u);
		if (p->action == CRAFT_ROBOT_ACTION_MOVE)
			craft_entity_set_position(entity, p->from[0] + (p->to[0] + 0.5 - p->from[0]) * t,
			                          p->from[1] + (p->to[1] - p->from[1]) * t,
			                          p->from[2] + (p->to[2] + 0.5 - p->from[2]) * t);
		else if (p->action == CRAFT_ROBOT_ACTION_TURN)
		{
			gdouble to = facing_yaw(p->facing_to);
			gdouble d = remainder(to - p->yaw_from, 360.0);

			craft_entity_set_yaw(entity, p->yaw_from + d * t);
		}
		if (p->ticks_left == 0)
		{
			if (p->action == CRAFT_ROBOT_ACTION_MOVE)
			{
				const gchar *why = NULL;

				/* something was put in the way meanwhile: it stays where it was */
				if (!can_enter(self, ctx, p->to, &why))
				{
					sync_entity(self);
					done(self, FALSE, why);
				}
				else
				{
					memcpy(p->block, p->to, sizeof(p->block));
					sync_entity(self);
					done(self, TRUE, NULL);
				}
			}
			else if (p->action == CRAFT_ROBOT_ACTION_TURN)
			{
				p->facing = p->facing_to;
				sync_entity(self);
				done(self, TRUE, NULL);
			}
			else
			{
				finish_dig(self, ctx, p->to);
			}
		}
	}

	/* 2. its brain: a running program costs its idle watts */
	if (craft_computer_is_on(p->computer) && !p->stopped)
	{
		p->battery = MAX(0.0, p->battery - p->spec->idle_w * ctx->dt / 3600.0);
		if (g_strcmp0(craft_block_entity_get_owner(CRAFT_BLOCK_ENTITY(p->computer)), p->owner) != 0)
			craft_block_entity_set_owner(CRAFT_BLOCK_ENTITY(p->computer), p->owner);
		craft_computer_tick_hosted(p->computer, ctx);
	}

	/* 3. its panel goes again to whoever has it open */
	if (p->window_dirty)
	{
		p->window_dirty = FALSE;
		for (i = 0; i < ctx->region->sessions->len; i++)
		{
			CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

			if (s->container_open && s->container_vehicle == craft_entity_get_id(entity))
				s->container_dirty = TRUE;
		}
	}
}

static void
craft_robot_describe(
	CraftEntity     *entity,
	GVariantBuilder *extra
){
	CraftRobotPrivate *p = PRIV(CRAFT_ROBOT(entity));

	/* (0.91) which kind: they are not all drawn alike */
	g_variant_builder_add(extra, "{sv}", "model", g_variant_new_string(p->spec->name));
	g_variant_builder_add(extra, "{sv}", "busy", g_variant_new_boolean(p->action != CRAFT_ROBOT_ACTION_NONE));
}

static void
craft_robot_dispose(
	GObject *object
){
	CraftRobotPrivate *p = PRIV(CRAFT_ROBOT(object));

	if (p->computer != NULL)
	{
		craft_computer_set_host(p->computer, NULL);
		g_clear_object(&p->computer);
	}
	g_clear_object(&p->inventory);
	g_clear_object(&p->items);
	G_OBJECT_CLASS(craft_robot_parent_class)->dispose(object);
}

static void
craft_robot_finalize(
	GObject *object
){
	CraftRobotPrivate *p = PRIV(CRAFT_ROBOT(object));
	guint i;

	for (i = 0; i < CRAFT_ROBOT_MAX_MODES; i++)
	{
		g_free(p->labels[i]);
		g_free(p->programs[i]);
	}
	g_free(p->owner);
	G_OBJECT_CLASS(craft_robot_parent_class)->finalize(object);
}

static void
craft_robot_class_init(
	CraftRobotClass *klass
){
	CraftEntityClass *e = CRAFT_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = craft_robot_dispose;
	G_OBJECT_CLASS(klass)->finalize = craft_robot_finalize;
	e->kind = "robot";
	e->tick = craft_robot_tick;
	e->describe = craft_robot_describe;
}

static void
craft_robot_init(
	CraftRobot *self
){
	CraftRobotPrivate *p = PRIV(self);

	/* Fix: CWE-330 / CWE-338 - the pairing code and id came from GLib's
	 * Mersenne Twister, whose state a player can recover from their own
	 * robots: both now come from the kernel's random source */
	{
		static const gchar alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";
		guint8 bytes[18];
		guint i;

		if (getrandom(bytes, sizeof(bytes), 0) != (gssize)sizeof(bytes))
			for (i = 0; i < sizeof(bytes); i++)
				bytes[i] = (guint8)g_random_int();
		for (i = 0; i < 10; i++)
			p->pairing[i] = alphabet[bytes[i] % (sizeof(alphabet) - 1)];
		p->pairing[10] = '\0';
		memcpy(&p->uid, bytes + 10, sizeof(p->uid));
		if (p->uid == 0)
			p->uid = 1;
	}
}

/**
 * craft_robot_new:
 * @spec: its kind
 * @items: the item registry
 *
 * A robot with a full battery and a new computer (no id claimed yet: the
 * server does that when it puts the robot in the world).
 *
 * Returns: (transfer full): the robot
 */
CraftRobot *
craft_robot_new(
	const CraftRobotSpec *spec,
	CraftItemRegistry    *items
){
	CraftRobot *self;
	CraftRobotPrivate *p;

	g_return_val_if_fail(spec != NULL && CRAFT_IS_ITEM_REGISTRY(items), NULL);
	self = g_object_new(CRAFT_TYPE_ROBOT, NULL);
	p = PRIV(self);
	p->spec = spec;
	p->items = g_object_ref(items);
	p->battery = spec->battery_wh;
	p->inventory = craft_inventory_new(spec->cargo + 1 + spec->upgrades + 1, items);
	p->computer = CRAFT_COMPUTER(craft_computer_new(items));
	/* the panel's slots are the computer window's: the robot's inventory */
	craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(p->computer), g_object_ref(p->inventory));
	craft_computer_set_host(p->computer, CRAFT_COMPUTER_HOST(self));
	craft_computer_set_radio_base(p->computer, 128);
	craft_entity_set_size(CRAFT_ENTITY(self), 0.45, 0.95);
	craft_entity_set_health(CRAFT_ENTITY(self), spec->health);
	return self;
}

/**
 * craft_robot_attach:
 * @self: a robot
 * @world_dir: (type filename): the world (its computer's files)
 * @rom_dir: (type filename): the game's rom/
 * @limits: what its computer may use
 *
 * Sets its computer up where the server keeps computers: done when the
 * robot is put into the world (put down or loaded), before its first tick.
 */
void
craft_robot_attach(
	CraftRobot                *self,
	const gchar               *world_dir,
	const gchar               *rom_dir,
	const CraftComputerLimits *limits
){
	CraftRobotPrivate *p;

	g_return_if_fail(CRAFT_IS_ROBOT(self));
	p = PRIV(self);
	craft_computer_configure(p->computer, world_dir, rom_dir, limits);
	p->attached = TRUE;
	p->modes_loaded = FALSE;
	load_modes(self);
}

/* ── accessors ───────────────────────────────────────────────────────── */

/**
 * craft_robot_get_spec:
 * @self: a robot
 *
 * Returns: (transfer none): its kind
 */
const CraftRobotSpec *
craft_robot_get_spec(
	CraftRobot *self
){
	g_return_val_if_fail(CRAFT_IS_ROBOT(self), NULL);
	return PRIV(self)->spec;
}

/**
 * craft_robot_get_computer:
 * @self: a robot
 *
 * Returns: (transfer none): the computer it carries
 */
CraftComputer *
craft_robot_get_computer(
	CraftRobot *self
){
	g_return_val_if_fail(CRAFT_IS_ROBOT(self), NULL);
	return PRIV(self)->computer;
}

/**
 * craft_robot_get_inventory:
 * @self: a robot
 *
 * Returns: (transfer none): its cargo, tool, upgrade and disk slots
 */
CraftInventory *
craft_robot_get_inventory(
	CraftRobot *self
){
	g_return_val_if_fail(CRAFT_IS_ROBOT(self), NULL);
	return PRIV(self)->inventory;
}

/**
 * craft_robot_get_uid:
 * @self: a robot
 *
 * Returns: its lasting id (never 0)
 */
guint64
craft_robot_get_uid(
	CraftRobot *self
){
	g_return_val_if_fail(CRAFT_IS_ROBOT(self), 0);
	return PRIV(self)->uid;
}

/**
 * craft_robot_set_uid:
 * @self: a robot
 * @uid: its lasting id, from a save (0 is ignored)
 */
void
craft_robot_set_uid(
	CraftRobot *self,
	guint64     uid
){
	g_return_if_fail(CRAFT_IS_ROBOT(self));
	if (uid != 0)
		PRIV(self)->uid = uid;
}

/**
 * craft_robot_get_owner:
 * @self: a robot
 *
 * Returns: (transfer none) (nullable): who put it down
 */
const gchar *
craft_robot_get_owner(
	CraftRobot *self
){
	g_return_val_if_fail(CRAFT_IS_ROBOT(self), NULL);
	return PRIV(self)->owner;
}

/**
 * craft_robot_set_owner:
 * @self: a robot
 * @owner: (nullable): a player's name
 */
void
craft_robot_set_owner(
	CraftRobot  *self,
	const gchar *owner
){
	g_return_if_fail(CRAFT_IS_ROBOT(self));
	g_free(PRIV(self)->owner);
	PRIV(self)->owner = g_strdup(owner);
}

/**
 * craft_robot_get_block:
 * @self: a robot
 * @block: (out caller-allocates) (array fixed-size=3): the block it stands in
 */
void
craft_robot_get_block(
	CraftRobot *self,
	gint       *block
){
	g_return_if_fail(CRAFT_IS_ROBOT(self));
	memcpy(block, PRIV(self)->block, sizeof(PRIV(self)->block));
}

/**
 * craft_robot_place:
 * @self: a robot
 * @block: (array fixed-size=3): the block it stands in
 * @facing: 0 north, 1 east, 2 south, 3 west
 *
 * Puts it there at once (put down, loaded from a save).
 */
void
craft_robot_place(
	CraftRobot *self,
	const gint *block,
	gint        facing
){
	g_return_if_fail(CRAFT_IS_ROBOT(self));
	memcpy(PRIV(self)->block, block, sizeof(PRIV(self)->block));
	PRIV(self)->facing = facing & 3;
	sync_entity(self);
}

/**
 * craft_robot_get_facing:
 * @self: a robot
 *
 * Returns: 0 north, 1 east, 2 south, 3 west
 */
gint
craft_robot_get_facing(
	CraftRobot *self
){
	g_return_val_if_fail(CRAFT_IS_ROBOT(self), 0);
	return PRIV(self)->facing;
}

/**
 * craft_robot_get_battery:
 * @self: a robot
 *
 * Returns: the watt-hours in its battery
 */
gdouble
craft_robot_get_battery(
	CraftRobot *self
){
	g_return_val_if_fail(CRAFT_IS_ROBOT(self), 0.0);
	return PRIV(self)->battery;
}

/**
 * craft_robot_set_battery:
 * @self: a robot
 * @wh: watt-hours (clamped to what it holds)
 */
void
craft_robot_set_battery(
	CraftRobot *self,
	gdouble     wh
){
	g_return_if_fail(CRAFT_IS_ROBOT(self));
	PRIV(self)->battery = isfinite(wh) ? CLAMP(wh, 0.0, PRIV(self)->spec->battery_wh) : 0.0;
}

/**
 * craft_robot_charge:
 * @self: a robot
 * @wh: watt-hours offered
 *
 * Returns: the watt-hours it took (no more than it has room for)
 */
gdouble
craft_robot_charge(
	CraftRobot *self,
	gdouble     wh
){
	CraftRobotPrivate *p;
	gdouble took;

	g_return_val_if_fail(CRAFT_IS_ROBOT(self), 0.0);
	p = PRIV(self);
	if (!isfinite(wh) || wh <= 0.0)
		return 0.0;
	took = MIN(wh, p->spec->battery_wh - p->battery);
	p->battery += took;
	if (took > 0.0)
		p->window_dirty = TRUE;
	return took;
}

/**
 * craft_robot_get_mode:
 * @self: a robot
 *
 * Returns: its mode, 1 to its kind's count (0: none chosen)
 */
guint
craft_robot_get_mode(
	CraftRobot *self
){
	g_return_val_if_fail(CRAFT_IS_ROBOT(self), 0);
	return PRIV(self)->mode;
}

/**
 * craft_robot_keeps_modes: (skip)
 * @self: a robot, attached
 *
 * Whether its modes are written down in its files.  One saved in a mode
 * nobody bound anything to, before there were ready-made programs (0.97),
 * has no such file: it must not start to dig because it now has one.
 *
 * Returns: whether they are
 */
gboolean
craft_robot_keeps_modes(
	CraftRobot *self
){
	g_return_val_if_fail(CRAFT_IS_ROBOT(self), FALSE);
	load_modes(self);
	return PRIV(self)->modes_kept;
}

/**
 * craft_robot_select_mode:
 * @self: a robot
 * @mode: 1 to its kind's mode count
 *
 * Chooses a mode: the computer reboots and its shell runs the mode's
 * program.
 *
 * Returns: %FALSE for a mode it does not have
 */
gboolean
craft_robot_select_mode(
	CraftRobot *self,
	guint       mode
){
	CraftRobotPrivate *p;

	g_return_val_if_fail(CRAFT_IS_ROBOT(self), FALSE);
	p = PRIV(self);
	if (mode < 1 || mode > p->spec->modes)
		return FALSE;
	p->mode = mode;
	p->stopped = FALSE;
	/* what it is told to do it keeps (0.97: see craft_robot_keeps_modes()) */
	load_modes(self);
	if (!p->modes_kept)
		save_modes(self);
	/* what it was doing stops with the program that asked for it */
	p->action = CRAFT_ROBOT_ACTION_NONE;
	sync_entity(self);
	if (craft_computer_is_on(p->computer))
		craft_computer_shutdown(p->computer, TRUE);
	else
		craft_computer_turn_on(p->computer);
	p->window_dirty = TRUE;
	return TRUE;
}

/**
 * craft_robot_get_mode_label:
 * @self: a robot
 * @mode: 1 to its kind's mode count
 *
 * Returns: (transfer none) (nullable): the mode's label
 */
const gchar *
craft_robot_get_mode_label(
	CraftRobot *self,
	guint       mode
){
	g_return_val_if_fail(CRAFT_IS_ROBOT(self), NULL);
	if (mode < 1 || mode > PRIV(self)->spec->modes)
		return NULL;
	load_modes(self);
	return PRIV(self)->labels[mode - 1];
}

/**
 * craft_robot_set_mode_label:
 * @self: a robot
 * @mode: 1 to its kind's mode count
 * @label: (nullable): up to 24 bytes of one line
 */
void
craft_robot_set_mode_label(
	CraftRobot  *self,
	guint        mode,
	const gchar *label
){
	CraftRobotPrivate *p;

	g_return_if_fail(CRAFT_IS_ROBOT(self));
	p = PRIV(self);
	if (mode < 1 || mode > p->spec->modes || (label != NULL && !valid_field(label, 24)))
		return;
	load_modes(self);
	g_free(p->labels[mode - 1]);
	p->labels[mode - 1] = (label != NULL && *label != '\0') ? g_strdup(label) : NULL;
	save_modes(self);
	p->window_dirty = TRUE;
}

/**
 * craft_robot_get_mode_program:
 * @self: a robot
 * @mode: 1 to its kind's mode count
 *
 * Returns: (transfer none) (nullable): the program bound to the mode (a
 *   path in its files)
 */
const gchar *
craft_robot_get_mode_program(
	CraftRobot *self,
	guint       mode
){
	g_return_val_if_fail(CRAFT_IS_ROBOT(self), NULL);
	if (mode < 1 || mode > PRIV(self)->spec->modes)
		return NULL;
	load_modes(self);
	return PRIV(self)->programs[mode - 1];
}

/**
 * craft_robot_set_mode_program:
 * @self: a robot
 * @mode: 1 to its kind's mode count
 * @path: (nullable): a program in its files (up to 128 bytes)
 */
void
craft_robot_set_mode_program(
	CraftRobot  *self,
	guint        mode,
	const gchar *path
){
	CraftRobotPrivate *p;

	g_return_if_fail(CRAFT_IS_ROBOT(self));
	p = PRIV(self);
	if (mode < 1 || mode > p->spec->modes || (path != NULL && !valid_field(path, 128)))
		return;
	load_modes(self);
	g_free(p->programs[mode - 1]);
	p->programs[mode - 1] = (path != NULL && *path != '\0') ? g_strdup(path) : NULL;
	save_modes(self);
	p->window_dirty = TRUE;
}

/**
 * craft_robot_get_pairing:
 * @self: a robot
 *
 * Returns: (transfer none): the ten letters and digits remote commands must give
 */
const gchar *
craft_robot_get_pairing(
	CraftRobot *self
){
	g_return_val_if_fail(CRAFT_IS_ROBOT(self), NULL);
	return PRIV(self)->pairing;
}

/**
 * craft_robot_set_pairing:
 * @self: a robot
 * @code: 6 to 15 letters and digits (anything else is ignored)
 */
void
craft_robot_set_pairing(
	CraftRobot  *self,
	const gchar *code
){
	gsize i;
	gsize len;

	g_return_if_fail(CRAFT_IS_ROBOT(self));
	len = (code != NULL) ? strlen(code) : 0;
	if (len < 6 || len >= sizeof(PRIV(self)->pairing))
		return;
	for (i = 0; i < len; i++)
		if (!g_ascii_isalnum(code[i]))
			return;
	memcpy(PRIV(self)->pairing, code, len + 1);
}

/**
 * craft_robot_check_pairing:
 * @self: a robot
 * @code: a code a radio command gave
 *
 * Fix: CWE-307 - five wrong codes in a row lock the robot's radio for a
 * minute, doubling each further miss (up to an hour); a right code
 * clears the count.  Global tick only.
 *
 * Returns: whether @code is its code and it is not locked
 */
gboolean
craft_robot_check_pairing(
	CraftRobot  *self,
	const gchar *code
){
	CraftRobotPrivate *p;
	gint64 now = g_get_monotonic_time();

	g_return_val_if_fail(CRAFT_IS_ROBOT(self), FALSE);
	p = PRIV(self);
	if (now < p->locked_until)
		return FALSE;
	if (code != NULL && strcmp(code, p->pairing) == 0)
	{
		p->failures = 0;
		return TRUE;
	}
	p->failures++;
	if (p->failures >= 5)
		p->locked_until = now + MIN(G_GINT64_CONSTANT(3600000000), G_GINT64_CONSTANT(60000000) << MIN(p->failures - 5, 6u));
	return FALSE;
}

/**
 * craft_robot_slot_tool:
 * @self: a robot
 *
 * Returns: the inventory slot of its tool
 */
guint
craft_robot_slot_tool(
	CraftRobot *self
){
	g_return_val_if_fail(CRAFT_IS_ROBOT(self), 0);
	return PRIV(self)->spec->cargo;
}

/**
 * craft_robot_slot_upgrade:
 * @self: a robot
 * @n: 0 to its kind's upgrade count - 1
 *
 * Returns: the inventory slot of upgrade @n
 */
guint
craft_robot_slot_upgrade(
	CraftRobot *self,
	guint       n
){
	g_return_val_if_fail(CRAFT_IS_ROBOT(self), 0);
	return PRIV(self)->spec->cargo + 1 + n;
}

/**
 * craft_robot_slot_disk:
 * @self: a robot
 *
 * Returns: the inventory slot of its floppy disk
 */
guint
craft_robot_slot_disk(
	CraftRobot *self
){
	g_return_val_if_fail(CRAFT_IS_ROBOT(self), 0);
	return PRIV(self)->spec->cargo + 1 + PRIV(self)->spec->upgrades;
}

/**
 * craft_robot_has_upgrade:
 * @self: a robot
 * @item: an upgrade's item name ("scanner_module")
 *
 * Returns: whether one of its upgrade slots holds it
 */
gboolean
craft_robot_has_upgrade(
	CraftRobot  *self,
	const gchar *item
){
	CraftRobotPrivate *p;
	guint16 id;
	guint i;

	g_return_val_if_fail(CRAFT_IS_ROBOT(self), FALSE);
	p = PRIV(self);
	id = craft_item_registry_lookup(p->items, item);
	for (i = 0; id != CRAFT_ITEM_NONE && i < p->spec->upgrades; i++)
		if (craft_inventory_get(p->inventory, craft_robot_slot_upgrade(self, i))->item == id)
			return TRUE;
	return FALSE;
}

/**
 * craft_robot_start:
 * @self: a robot
 *
 * Switches its computer on (it runs its mode's program).
 */
void
craft_robot_start(
	CraftRobot *self
){
	g_return_if_fail(CRAFT_IS_ROBOT(self));
	PRIV(self)->stopped = FALSE;
	craft_computer_turn_on(PRIV(self)->computer);
	PRIV(self)->window_dirty = TRUE;
}

/**
 * craft_robot_stop:
 * @self: a robot
 *
 * Switches its computer off and drops what it was doing (it stays where
 * it is: a move stops at its last whole block).
 */
void
craft_robot_stop(
	CraftRobot *self
){
	CraftRobotPrivate *p;

	g_return_if_fail(CRAFT_IS_ROBOT(self));
	p = PRIV(self);
	p->stopped = TRUE;
	p->action = CRAFT_ROBOT_ACTION_NONE;
	sync_entity(self);
	craft_computer_shutdown(p->computer, FALSE);
	p->window_dirty = TRUE;
}

/**
 * craft_robot_moving_to:
 * @self: a robot
 * @block: (array fixed-size=3): a block
 *
 * Returns: whether it is moving into @block
 */
gboolean
craft_robot_moving_to(
	CraftRobot *self,
	const gint *block
){
	CraftRobotPrivate *p;

	g_return_val_if_fail(CRAFT_IS_ROBOT(self), FALSE);
	p = PRIV(self);
	return p->action == CRAFT_ROBOT_ACTION_MOVE && p->to[0] == block[0] && p->to[1] == block[1] && p->to[2] == block[2];
}

/**
 * craft_robot_is_busy:
 * @self: a robot
 *
 * Returns: whether an action (a move, a turn, a dig) is under way
 */
gboolean
craft_robot_is_busy(
	CraftRobot *self
){
	g_return_val_if_fail(CRAFT_IS_ROBOT(self), FALSE);
	return PRIV(self)->action != CRAFT_ROBOT_ACTION_NONE;
}

/* ── the API ─────────────────────────────────────────────────────────── */

/* one argument: the value itself, or the n-th of a tuple or an `av` */
static GVariant *
arg_at(
	GVariant *args,
	gsize     n
){
	GVariant *v;

	if (args == NULL)
		return NULL;
	if (!g_variant_is_of_type(args, G_VARIANT_TYPE_TUPLE) && !g_variant_is_of_type(args, G_VARIANT_TYPE("av")))
		return (n == 0) ? g_variant_ref(args) : NULL;
	if (n >= g_variant_n_children(args))
		return NULL;
	v = g_variant_get_child_value(args, n);
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_VARIANT))
	{
		GVariant *inner = g_variant_get_variant(v);

		g_variant_unref(v);
		return inner;
	}
	return v;
}

static gdouble
arg_number(
	GVariant *args,
	gsize     n,
	gdouble   fallback
){
	g_autoptr(GVariant) v = arg_at(args, n);
	gdouble d;

	if (v == NULL)
		return fallback;
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE))
		d = g_variant_get_double(v);
	else if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT64))
		d = (gdouble)g_variant_get_int64(v);
	else if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32))
		d = (gdouble)g_variant_get_int32(v);
	else
		return fallback;
	return isfinite(d) ? d : fallback;
}

static gchar *
arg_string(
	GVariant *args,
	gsize     n
){
	g_autoptr(GVariant) v = arg_at(args, n);

	if (v == NULL || !g_variant_is_of_type(v, G_VARIANT_TYPE_STRING))
		return NULL;
	return g_variant_dup_string(v, NULL);
}

static GVariant *
ok_task(
	CraftRobotPrivate *p
){
	return g_variant_ref_sink(g_variant_new_int64(p->task));
}

/* whether the robot may stand in @at: loaded, in the world, nothing solid, no other robot */
static gboolean
can_enter(
	CraftRobot      *self,
	CraftEntityTick *ctx,
	const gint      *at,
	const gchar    **why
){
	CraftServer *server = ctx->server;
	guint16 id;
	guint i;

	if (at[1] < server->level->min_y || at[1] > server->level->max_y)
	{
		*why = "out of the world";
		return FALSE;
	}
	if (!lrg_voxel_world_has_chunk(ctx->region->world, at[0] >> CRAFT_CHUNK_SHIFT, at[1] >> CRAFT_CHUNK_SHIFT,
	                               at[2] >> CRAFT_CHUNK_SHIFT))
	{
		*why = "not loaded";
		return FALSE;
	}
	id = lrg_voxel_world_get_voxel(ctx->region->world, at[0], at[1], at[2]);
	/* a robot dock is a pad a robot drives onto (0.40) */
	if (id != LRG_VOXEL_AIR && !craft_fluid_is_fluid(server, id) && !craft_blocks_is_replaceable(server->registry, id) &&
	    id != lrg_voxel_block_registry_lookup(server->registry, "robot_dock"))
	{
		*why = "blocked";
		return FALSE;
	}
	for (i = 0; i < ctx->region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(ctx->region->entities, i);

		if (CRAFT_IS_ROBOT(e) && CRAFT_ROBOT(e) != self && !craft_entity_is_removed(e))
		{
			CraftRobotPrivate *o = PRIV(CRAFT_ROBOT(e));

			if ((o->block[0] == at[0] && o->block[1] == at[1] && o->block[2] == at[2]) ||
			    (o->action == CRAFT_ROBOT_ACTION_MOVE && o->to[0] == at[0] && o->to[1] == at[1] && o->to[2] == at[2]))
			{
				*why = "another robot is there";
				return FALSE;
			}
		}
	}
	for (i = 0; i < ctx->region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

		if (fabs(s->pos[0] - (at[0] + 0.5)) < 0.8 && fabs(s->pos[2] - (at[2] + 0.5)) < 0.8 &&
		    s->pos[1] > at[1] - 1.8 && s->pos[1] < at[1] + 1.0)
		{
			*why = "a player is in the way";
			return FALSE;
		}
	}
	return TRUE;
}

/* the direction a method names: forward/back/up/down (move), dig/digUp/digDown, ... */
static guint
dir_of(
	const gchar *suffix
){
	if (g_strcmp0(suffix, "Up") == 0)
		return 2;
	if (g_strcmp0(suffix, "Down") == 0)
		return 3;
	return 0;
}

/* the entity standing in block @at (mobs and robots; not this robot) */
static CraftEntity *
entity_at(
	CraftRobot      *self,
	CraftEntityTick *ctx,
	const gint      *at
){
	guint i;

	for (i = 0; i < ctx->region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(ctx->region->entities, i);
		gdouble pos[3];

		if (CRAFT_ENTITY(self) == e || craft_entity_is_removed(e) || CRAFT_IS_ITEM_ENTITY(e))
			continue;
		craft_entity_get_position(e, pos);
		if ((gint)floor(pos[0]) == at[0] && (gint)floor(pos[2]) == at[2] && pos[1] > at[1] - 1.5 && pos[1] < at[1] + 1.0)
			return e;
	}
	return NULL;
}

/* a stack as a program sees it */
static GVariant *
stack_info(
	CraftRobotPrivate    *p,
	const CraftItemStack *st
){
	const CraftItemDef *def;
	GVariantBuilder b;

	if (craft_item_stack_is_empty(st) || (def = craft_item_registry_get(p->items, st->item)) == NULL)
		return NULL;
	g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&b, "{sv}", "name", g_variant_new_string(def->name));
	g_variant_builder_add(&b, "{sv}", "count", g_variant_new_int64(st->count));
	g_variant_builder_add(&b, "{sv}", "damage", g_variant_new_int64(st->damage));
	return g_variant_ref_sink(g_variant_builder_end(&b));
}

/**
 * craft_robot_call:
 * @self: a robot
 * @ctx: the tick of its region (its computer's)
 * @method: a method of the robot API (see docs/computers/robots.org)
 * @args: (nullable): its arguments
 * @error: return location for a #GError
 *
 * The robot API every kind has.  Moving, turning and digging start an
 * action and answer its task number (`robot_done` follows); the rest
 * answer at once.
 *
 * Returns: (transfer full) (nullable): the answer
 */
GVariant *
craft_robot_call(
	CraftRobot      *self,
	CraftEntityTick *ctx,
	const gchar     *method,
	GVariant        *args,
	GError         **error
){
	CraftRobotPrivate *p;
	CraftServer *server;
	LrgVoxelWorld *world;

	g_return_val_if_fail(CRAFT_IS_ROBOT(self), NULL);
	g_return_val_if_fail(ctx != NULL && method != NULL, NULL);
	p = PRIV(self);
	server = ctx->server;
	world = ctx->region->world;
	load_modes(self);

	/* 1. actions that take ticks: one at a time */
	if (g_strcmp0(method, "forward") == 0 || g_strcmp0(method, "back") == 0 || g_strcmp0(method, "up") == 0 ||
	    g_strcmp0(method, "down") == 0 || g_strcmp0(method, "turnLeft") == 0 || g_strcmp0(method, "turnRight") == 0 ||
	    g_str_has_prefix(method, "dig"))
	{
		gint at[3];
		const gchar *why = NULL;

		if (p->action != CRAFT_ROBOT_ACTION_NONE)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "busy");
			return NULL;
		}
		p->task = ++p->next_task;
		if (g_strcmp0(method, "turnLeft") == 0 || g_strcmp0(method, "turnRight") == 0)
		{
			p->action = CRAFT_ROBOT_ACTION_TURN;
			p->facing_to = (p->facing + (g_strcmp0(method, "turnLeft") == 0 ? 3 : 1)) & 3;
			p->yaw_from = facing_yaw(p->facing);
			p->ticks_total = p->ticks_left = p->spec->turn_ticks;
			return ok_task(p);
		}
		if (g_str_has_prefix(method, "dig"))
		{
			guint16 id;
			gdouble seconds;

			neighbour(self, dir_of(method + 3), at);
			id = lrg_voxel_world_get_voxel(world, at[0], at[1], at[2]);
			if (id == LRG_VOXEL_AIR || craft_fluid_is_fluid(server, id))
			{
				p->task--;
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "nothing to dig");
				return NULL;
			}
			seconds = craft_material_table_break_time(server->materials, id, tool_def(self));
			if (seconds < 0.0)
			{
				p->task--;
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "unbreakable");
				return NULL;
			}
			if (!spend(self, p->spec->dig_wh))
			{
				p->task--;
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "battery empty");
				return NULL;
			}
			p->action = CRAFT_ROBOT_ACTION_DIG;
			memcpy(p->to, at, sizeof(at));
			p->ticks_total = p->ticks_left =
				MAX(1u, (guint)ceil(seconds / p->spec->dig_speed * server->tick_rate / haste(self)));
			return ok_task(p);
		}
		/* a move */
		neighbour(self, g_strcmp0(method, "forward") == 0 ? 0 : g_strcmp0(method, "back") == 0 ? 1
		                : g_strcmp0(method, "up") == 0 ? 2 : 3, at);
		if (!can_enter(self, ctx, at, &why))
		{
			p->task--;
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s", why);
			return NULL;
		}
		if (!spend(self, p->spec->move_wh))
		{
			p->task--;
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "battery empty");
			return NULL;
		}
		p->action = CRAFT_ROBOT_ACTION_MOVE;
		memcpy(p->to, at, sizeof(at));
		craft_entity_get_position(CRAFT_ENTITY(self), p->from);
		p->ticks_total = p->ticks_left = MAX(1u, (guint)(p->spec->move_ticks / haste(self)));
		return ok_task(p);
	}

	/* 2. looking around */
	if (g_str_has_prefix(method, "detect") || g_str_has_prefix(method, "inspect"))
	{
		gboolean detect = g_str_has_prefix(method, "detect");
		gint at[3];
		guint16 id;
		GVariantBuilder b;

		neighbour(self, dir_of(method + (detect ? 6 : 7)), at);
		id = lrg_voxel_world_get_voxel(world, at[0], at[1], at[2]);
		if (detect)
			return g_variant_ref_sink(g_variant_new_boolean(id != LRG_VOXEL_AIR && !craft_fluid_is_fluid(server, id)));
		if (id == LRG_VOXEL_AIR)
			return NULL;
		g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
		g_variant_builder_add(&b, "{sv}", "name",
		                      g_variant_new_string(lrg_voxel_block_registry_get_name(server->registry, id)));
		g_variant_builder_add(&b, "{sv}", "state",
		                      g_variant_new_int64(lrg_voxel_world_get_state(world, at[0], at[1], at[2])));
		return g_variant_ref_sink(g_variant_builder_end(&b));
	}

	/* 3. placing what the selected slot holds */
	if (g_str_has_prefix(method, "place"))
	{
		gint at[3];
		const CraftItemStack *st = craft_inventory_get(p->inventory, p->selected);
		const CraftItemDef *def = craft_item_stack_is_empty(st) ? NULL : craft_item_registry_get(p->items, st->item);
		guint16 old;
		const gchar *why = NULL;
		g_autoptr(GArray) edits = NULL;
		CraftBlockEdit e;
		CraftItemStack less;

		neighbour(self, dir_of(method + 5), at);
		if (def == NULL || def->block == LRG_VOXEL_AIR)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "nothing to place");
			return NULL;
		}
		/* Fix: CWE-770 - a player's limits apply: no chunk loaders (they are
		 * counted per player), nothing past the global networks' cap, and
		 * nothing that carries a charge in its item (a work light) */
		if (g_strcmp0(lrg_voxel_block_registry_get_name(server->registry, def->block), "chunk_loader") == 0 ||
		    g_strcmp0(lrg_voxel_block_registry_get_name(server->registry, def->block), "site_controller") == 0 ||
		    !craft_net_has_room(server, lrg_voxel_block_registry_get_name(server->registry, def->block)) ||
		    (def->durability > 0 && def->kind != CRAFT_ITEM_KIND_TOOL))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "a robot cannot place that");
			return NULL;
		}
		old = lrg_voxel_world_get_voxel(world, at[0], at[1], at[2]);
		if (!claim_allows(self, ctx, at, CRAFT_CLAIM_ACTION_BUILD))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "claimed land");
			return NULL;
		}
		if (!can_enter(self, ctx, at, &why) || entity_at(self, ctx, at) != NULL ||
		    !craft_nature_can_place(server, ctx->region, at[0], at[1], at[2], def->block))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s", why != NULL ? why : "cannot place there");
			return NULL;
		}
		lrg_voxel_world_set_voxel(world, at[0], at[1], at[2], def->block);
		{
			guint16 state = craft_blocks_placed_state(server->registry, def->block, facing_yaw(p->facing) + 180.0);

			if (state != 0)
				lrg_voxel_world_set_state(world, at[0], at[1], at[2], state);
		}
		edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
		e.x = at[0];
		e.y = at[1];
		e.z = at[2];
		e.old_id = old;
		e.new_id = def->block;
		g_array_append_val(edits, e);
		craft_region_apply_edits(server, ctx->region, edits, 0.0);
		/* what a robot sets down is its owner's (0.84) */
		{
			CraftBlockEntity *be = craft_region_ensure_block_entity(server, ctx->region, at[0], at[1], at[2]);

			if (be != NULL && PRIV(self)->owner != NULL)
				craft_block_entity_set_owner(be, PRIV(self)->owner);
		}
		/* a computer placed from an item with its id gets its files back */
		if (st->data != 0)
		{
			CraftBlockEntity *be = craft_region_block_entity_at(ctx->region, at[0], at[1], at[2]);

			if (be != NULL && CRAFT_IS_COMPUTER(be))
				craft_region_adopt_computer_id(server, ctx->region, CRAFT_COMPUTER(be), st->data);
		}
		less = *st;
		less.count--;
		craft_inventory_set(p->inventory, p->selected, less.count > 0 ? &less : NULL);
		return g_variant_ref_sink(g_variant_new_boolean(TRUE));
	}

	/*
	 * 3b. farming (0.42): till(Down) with a hoe as its tool; plant(Down)
	 * the selected seed into the cell in front (or below); harvest(Down) a
	 * ripe crop into its cargo (a bush is picked).  Each costs as much
	 * battery as a dig.
	 */
	if (g_str_has_prefix(method, "till") || g_str_has_prefix(method, "plant") || g_str_has_prefix(method, "harvest"))
	{
		gint at[3];
		gboolean ok = FALSE;
		const gchar *why = NULL;

		if (g_str_has_prefix(method, "till"))
		{
			const CraftItemDef *tool = tool_def(self);

			neighbour(self, dir_of(method + 4), at);
			if (tool == NULL || tool->tool != CRAFT_TOOL_HOE)
				why = "no hoe equipped";
			else if (!in_world(ctx, at) || !claim_allows(self, ctx, at, CRAFT_CLAIM_ACTION_BUILD))
				why = "not allowed here";
			else if (!spend(self, p->spec->dig_wh))
				why = "battery empty";
			/* hovering over a crop row: the cell is air, its ground is under it */
			else if (!(ok = craft_farming_till(server, ctx->region, at[0], at[1], at[2])) &&
			         !(ok = craft_farming_till(server, ctx->region, at[0], at[1] - 1, at[2])))
				why = "nothing to till";
			if (ok)
				wear_tool(self);
		}
		else if (g_str_has_prefix(method, "plant"))
		{
			const CraftItemStack *st = craft_inventory_get(p->inventory, p->selected);
			const CraftCrop *crop = (server->crops != NULL && !craft_item_stack_is_empty(st))
			                        ? craft_crop_table_for_seed(server->crops, st->item) : NULL;

			neighbour(self, dir_of(method + 5), at);
			if (crop == NULL)
				why = "no seed selected";
			else if (!in_world(ctx, at) || !claim_allows(self, ctx, at, CRAFT_CLAIM_ACTION_BUILD))
				why = "not allowed here";
			else if (!spend(self, p->spec->dig_wh))
				why = "battery empty";
			else if (!(ok = craft_farming_plant(server, ctx->region, at[0], at[1], at[2], crop)))
				why = "cannot plant there";
			if (ok)
			{
				CraftItemStack less = *st;

				less.count--;
				craft_inventory_set(p->inventory, p->selected, less.count > 0 ? &less : NULL);
			}
		}
		else
		{
			g_autoptr(GArray) got = g_array_new(FALSE, FALSE, sizeof(CraftItemStack));
			guint i;

			neighbour(self, dir_of(method + 7), at);
			if (!in_world(ctx, at) || !claim_allows(self, ctx, at, CRAFT_CLAIM_ACTION_BUILD))
				why = "not allowed here";
			else if (!spend(self, p->spec->dig_wh))
				why = "battery empty";
			else if (!(ok = craft_farming_harvest(server, ctx->region, at[0], at[1], at[2], got)))
				why = "nothing ripe";
			for (i = 0; i < got->len; i++)
				take_in(self, ctx, &g_array_index(got, CraftItemStack, i));
		}
		return ok ? g_variant_ref_sink(g_variant_new_boolean(TRUE))
		          : g_variant_ref_sink(g_variant_new("(bs)", FALSE, why != NULL ? why : "cannot"));
	}

	/* 4. items: in and out of the block (or ground) in front, above or below */
	if (g_str_has_prefix(method, "drop") || g_str_has_prefix(method, "suck"))
	{
		gboolean drop = g_str_has_prefix(method, "drop");
		gint at[3];
		CraftBlockEntity *be;
		gdouble want = arg_number(args, 0, 64.0);
		guint count = (guint)CLAMP(want, 1.0, 64.0);
		guint moved = 0;

		neighbour(self, dir_of(method + 4), at);
		be = craft_region_block_entity_at(ctx->region, at[0], at[1], at[2]);
		/* a container in someone else's claim (0.43) */
		if (be != NULL && !claim_allows(self, ctx, at, CRAFT_CLAIM_ACTION_USE))
			return g_variant_ref_sink(g_variant_new_int64(0));
		if (drop)
		{
			const CraftItemStack *st = craft_inventory_get(p->inventory, p->selected);
			CraftItemStack left;

			if (craft_item_stack_is_empty(st))
				return g_variant_ref_sink(g_variant_new_int64(0));
			left = *st;
			if (be != NULL && craft_block_entity_get_inventory(be) != NULL)
			{
				CraftItemStack one = *st;

				one.count = 1;
				while (moved < count && left.count > 0 && craft_logistics_insert(be, &one, p->items))
				{
					moved++;
					left.count--;
				}
			}
			else
			{
				gdouble pos[3] = { at[0] + 0.5, at[1] + 0.3, at[2] + 0.5 };
				CraftItemStack out = *st;

				out.count = (guint16)MIN((guint)st->count, count);
				craft_region_spawn_item(server, ctx->region, pos, &out, NULL);
				moved = out.count;
				left.count = (guint16)(left.count - out.count);
			}
			craft_inventory_set(p->inventory, p->selected, left.count > 0 ? &left : NULL);
			return g_variant_ref_sink(g_variant_new_int64(moved));
		}
		/* suck: from an inventory there, else items lying in that block */
		if (be != NULL && craft_block_entity_get_inventory(be) != NULL)
		{
			CraftItemStack got;

			while (moved < count && craft_logistics_extract(be, 0, &got))
			{
				take_in(self, ctx, &got);
				moved += got.count;
			}
			return g_variant_ref_sink(g_variant_new_int64(moved));
		}
		{
			guint i;

			for (i = 0; i < ctx->region->entities->len && moved < count; i++)
			{
				CraftEntity *e = g_ptr_array_index(ctx->region->entities, i);
				gdouble pos[3];

				if (!CRAFT_IS_ITEM_ENTITY(e) || craft_entity_is_removed(e))
					continue;
				craft_entity_get_position(e, pos);
				if ((gint)floor(pos[0]) != at[0] || (gint)floor(pos[1]) != at[1] || (gint)floor(pos[2]) != at[2])
					continue;
				take_in(self, ctx, craft_item_entity_get_stack(CRAFT_ITEM_ENTITY(e)));
				moved += craft_item_entity_get_stack(CRAFT_ITEM_ENTITY(e))->count;
				craft_entity_remove(e);
			}
		}
		return g_variant_ref_sink(g_variant_new_int64(moved));
	}

	/* 5. the inventory */
	if (g_strcmp0(method, "select") == 0)
	{
		gdouble slot = arg_number(args, 0, 0.0);

		if (slot < 1.0 || slot > p->spec->cargo)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "a slot is 1 to %u", p->spec->cargo);
			return NULL;
		}
		p->selected = (guint)slot - 1;
		return g_variant_ref_sink(g_variant_new_boolean(TRUE));
	}
	if (g_strcmp0(method, "getSelectedSlot") == 0)
		return g_variant_ref_sink(g_variant_new_int64(p->selected + 1));
	if (g_strcmp0(method, "getItemCount") == 0 || g_strcmp0(method, "getItemDetail") == 0)
	{
		gdouble slot = arg_number(args, 0, p->selected + 1.0);
		const CraftItemStack *st;

		if (slot < 1.0 || slot > p->spec->cargo)
			return NULL;
		st = craft_inventory_get(p->inventory, (guint)slot - 1);
		if (g_strcmp0(method, "getItemCount") == 0)
			return g_variant_ref_sink(g_variant_new_int64(craft_item_stack_is_empty(st) ? 0 : st->count));
		return stack_info(p, st);
	}
	if (g_strcmp0(method, "equip") == 0)
	{
		/* the selected slot and the tool slot swap */
		CraftItemStack a = *craft_inventory_get(p->inventory, p->selected);
		CraftItemStack t = *craft_inventory_get(p->inventory, craft_robot_slot_tool(self));

		craft_inventory_set(p->inventory, p->selected, &t);
		craft_inventory_set(p->inventory, craft_robot_slot_tool(self), &a);
		return g_variant_ref_sink(g_variant_new_boolean(TRUE));
	}
	if (g_strcmp0(method, "getToolDetail") == 0)
		return stack_info(p, craft_inventory_get(p->inventory, craft_robot_slot_tool(self)));

	/* 6. fighting: what stands in front takes the tool's damage */
	if (g_strcmp0(method, "attack") == 0)
	{
		gint at[3];
		CraftEntity *target;
		const CraftItemDef *tool = tool_def(self);

		neighbour(self, 0, at);
		target = entity_at(self, ctx, at);
		/* only monsters in someone else's claim (0.43) */
		if (target != NULL && !(CRAFT_IS_MOB(target) && craft_mob_is_hostile(CRAFT_MOB(target))) &&
		    !claim_allows(self, ctx, at, CRAFT_CLAIM_ACTION_BUILD))
			return g_variant_ref_sink(g_variant_new_boolean(FALSE));
		if (target == NULL || CRAFT_IS_ROBOT(target) || !spend(self, p->spec->dig_wh))
			return g_variant_ref_sink(g_variant_new_boolean(FALSE));
		{
			gdouble hurt = (tool != NULL && tool->damage > 0.0) ? tool->damage : 1.0;

			/* (0.97) the weapon module: twice as hard, and never less than six */
			if (craft_robot_has_upgrade(self, "weapon_module"))
				hurt = MAX(6.0, hurt * 2.0);
			craft_entity_hurt(target, ctx, hurt, craft_entity_get_id(CRAFT_ENTITY(self)));
		}
		wear_tool(self);
		return g_variant_ref_sink(g_variant_new_boolean(TRUE));
	}

	/*
	 * 6b. a gun as its tool (0.41): fire(pitch) shoots the way it faces,
	 * tilted by pitch degrees, one round of the gun's calibre from its
	 * cargo, at the gun's own rate.  Returns true, or false and why.
	 */
	if (g_strcmp0(method, "fire") == 0)
	{
		const CraftItemStack *tool = craft_inventory_get(p->inventory, craft_robot_slot_tool(self));
		const CraftGunSpec *gun = (ctx->server->combat != NULL && !craft_item_stack_is_empty(tool))
		                          ? craft_combat_table_gun(ctx->server->combat, tool->item) : NULL;
		gdouble pitch = 0.0;
		gdouble pos[3];
		gdouble dir[3];
		gint at[3];
		guint i;

		if (gun == NULL || gun->magazine == 0)
			return g_variant_ref_sink(g_variant_new("(bs)", FALSE, "no gun equipped"));
		if (!ctx->server->firearms && g_strcmp0(gun->calibre, "bolt") != 0)
			return g_variant_ref_sink(g_variant_new("(bs)", FALSE, "firearms are off"));
		if (ctx->region->ticks < p->fire_ready)
			return g_variant_ref_sink(g_variant_new("(bs)", FALSE, "not ready"));
		if (args != NULL && g_variant_is_of_type(args, G_VARIANT_TYPE_DOUBLE))
			pitch = g_variant_get_double(args);
		else if (args != NULL && g_variant_is_of_type(args, G_VARIANT_TYPE_INT64))
			pitch = (gdouble)g_variant_get_int64(args);
		if (!isfinite(pitch))
			pitch = 0.0;
		pitch = CLAMP(pitch, -60.0, 60.0) * G_PI / 180.0;
		for (i = 0; i < craft_inventory_get_size(p->inventory); i++)
		{
			CraftItemStack st = *craft_inventory_get(p->inventory, i);
			const CraftAmmoSpec *ammo = craft_item_stack_is_empty(&st) ? NULL
			                            : craft_combat_table_ammo(ctx->server->combat, st.item);

			if (ammo == NULL || g_strcmp0(ammo->calibre, gun->calibre) != 0)
				continue;
			if (!spend(self, p->spec->dig_wh))
				return g_variant_ref_sink(g_variant_new("(bs)", FALSE, "battery flat"));
			craft_entity_get_position(CRAFT_ENTITY(self), pos);
			neighbour(self, 0, at);
			dir[0] = (at[0] + 0.5 - pos[0]) * cos(pitch);
			dir[1] = sin(pitch);
			dir[2] = (at[2] + 0.5 - pos[2]) * cos(pitch);
			{
				gdouble n = sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);

				if (n <= 0.0)
					return g_variant_ref_sink(g_variant_new("(bs)", FALSE, "nowhere to aim"));
				dir[0] /= n;
				dir[1] /= n;
				dir[2] /= n;
			}
			pos[1] += 0.7;
			pos[0] += dir[0] * 0.6;
			pos[2] += dir[2] * 0.6;
			st.count--;
			craft_inventory_set(p->inventory, i, st.count > 0 ? &st : NULL);
			craft_combat_fire(ctx, craft_entity_get_id(CRAFT_ENTITY(self)), FALSE, pos, dir, ammo,
			                  gun->spread, gun->damage_scale);
			craft_combat_noise(ctx, pos, gun->noise);
			craft_train_horde_noise(ctx->server, pos, gun->noise);
			craft_ears_bang(ctx->server, ctx->region, gun->item, pos, dir);
			p->fire_ready = ctx->region->ticks + gun->fire_ticks;
			wear_tool(self);
			return g_variant_ref_sink(g_variant_new("(bs)", TRUE, ""));
		}
		return g_variant_ref_sink(g_variant_new("(bs)", FALSE, "no rounds"));
	}

	/* 7. itself */
	if (g_strcmp0(method, "getBattery") == 0)
		return g_variant_ref_sink(g_variant_new("(dd)", p->battery, p->spec->battery_wh));
	if (g_strcmp0(method, "refuel") == 0)
	{
		/* battery cells from the selected slot, CELL_WH each, as many as fit */
		const CraftItemStack *st = craft_inventory_get(p->inventory, p->selected);
		guint16 cell = craft_item_registry_lookup(p->items, "battery_cell");
		CraftItemStack less;
		guint used = 0;

		if (craft_item_stack_is_empty(st) || st->item != cell)
			return g_variant_ref_sink(g_variant_new_int64(0));
		less = *st;
		while (less.count > 0 && p->battery + CELL_WH <= p->spec->battery_wh + CELL_WH * 0.5)
		{
			p->battery = MIN(p->spec->battery_wh, p->battery + CELL_WH);
			less.count--;
			used++;
		}
		craft_inventory_set(p->inventory, p->selected, less.count > 0 ? &less : NULL);
		p->window_dirty = TRUE;
		return g_variant_ref_sink(g_variant_new_int64(used));
	}
	if (g_strcmp0(method, "getPosition") == 0)
		return g_variant_ref_sink(g_variant_new("(xxx)", (gint64)p->block[0], (gint64)p->block[1], (gint64)p->block[2]));
	if (g_strcmp0(method, "getFacing") == 0)
		return g_variant_ref_sink(g_variant_new_string(facing_names[p->facing & 3]));
	if (g_strcmp0(method, "getMode") == 0)
		return g_variant_ref_sink(g_variant_new_int64(p->mode));
	if (g_strcmp0(method, "getModeCount") == 0)
		return g_variant_ref_sink(g_variant_new_int64(p->spec->modes));
	if (g_strcmp0(method, "getModeProgram") == 0 || g_strcmp0(method, "getModeLabel") == 0)
	{
		gdouble n = arg_number(args, 0, p->mode);
		const gchar *s = (n < 1.0 || n > p->spec->modes) ? NULL
		                 : (g_strcmp0(method, "getModeProgram") == 0) ? p->programs[(guint)n - 1] : p->labels[(guint)n - 1];

		return (s != NULL) ? g_variant_ref_sink(g_variant_new_string(s)) : NULL;
	}
	if (g_strcmp0(method, "setModeLabel") == 0 || g_strcmp0(method, "bindMode") == 0)
	{
		gdouble n = arg_number(args, 0, 0.0);
		g_autofree gchar *text = arg_string(args, 1);

		if (n < 1.0 || n > p->spec->modes)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "a mode is 1 to %u", p->spec->modes);
			return NULL;
		}
		if (text != NULL && !valid_field(text, g_strcmp0(method, "bindMode") == 0 ? 128 : 24))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "too long, or not one line");
			return NULL;
		}
		if (g_strcmp0(method, "bindMode") == 0)
			craft_robot_set_mode_program(self, (guint)n, text);
		else
			craft_robot_set_mode_label(self, (guint)n, text);
		return g_variant_ref_sink(g_variant_new_boolean(TRUE));
	}
	if (g_strcmp0(method, "getPairingCode") == 0)
		return g_variant_ref_sink(g_variant_new_string(p->pairing));
	if (g_strcmp0(method, "getId") == 0)
	{
		g_autofree gchar *hex = g_strdup_printf("%016" G_GINT64_MODIFIER "x", p->uid);

		return g_variant_ref_sink(g_variant_new_string(hex));
	}

	/* 8. a scanner upgrade: ores around it, as offsets from the robot */
	if (g_strcmp0(method, "scan") == 0)
	{
		gint r = (gint)CLAMP(arg_number(args, 0, 4.0), 1.0, (gdouble)SCAN_RADIUS);
		GVariantBuilder b;
		gint dx;
		gint dy;
		gint dz;
		guint found = 0;

		if (!craft_robot_has_upgrade(self, "scanner_module"))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no scanner module");
			return NULL;
		}
		/* a wide scan costs: a watt-hour a block of radius */
		if (!spend(self, (gdouble)r))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "battery empty");
			return NULL;
		}
		g_variant_builder_init(&b, G_VARIANT_TYPE("aa{sv}"));
		for (dx = -r; dx <= r; dx++)
			for (dy = -r; dy <= r; dy++)
				for (dz = -r; dz <= r && found < 256; dz++)
				{
					guint16 id = lrg_voxel_world_get_voxel(world, p->block[0] + dx, p->block[1] + dy, p->block[2] + dz);
					const gchar *name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(server->registry, id) : NULL;
					GVariantBuilder one;

					if (name == NULL || !g_str_has_suffix(name, "_ore"))
						continue;
					g_variant_builder_init(&one, G_VARIANT_TYPE("a{sv}"));
					g_variant_builder_add(&one, "{sv}", "name", g_variant_new_string(name));
					g_variant_builder_add(&one, "{sv}", "x", g_variant_new_int64(dx));
					g_variant_builder_add(&one, "{sv}", "y", g_variant_new_int64(dy));
					g_variant_builder_add(&one, "{sv}", "z", g_variant_new_int64(dz));
					g_variant_builder_add_value(&b, g_variant_builder_end(&one));
					found++;
				}
		return g_variant_ref_sink(g_variant_builder_end(&b));
	}

	g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no such method");
	return NULL;
}
