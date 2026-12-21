/* craft-peripherals.c - blocks computers use: disk drives, monitors, speakers, radios, network adapters (0.39)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Each of these is a block entity a computer reaches as a peripheral (on
 * one of its six sides, or through a cable network and an adapter: see
 * craft-computer.c) and talks to with peripheral.call().  Their own
 * methods are answered by the `call` class method; anything else falls
 * through to what every peripheral answers (getInfo, getItems, ...).
 *
 *   disk drive  holds one floppy disk.  A blank floppy gets an id the
 *               first time it is in a drive (the id lives in the item
 *               stack's data, so the disk keeps its files when carried):
 *               its files are <world>/disks/<id>/, mounted by computers
 *               next to the drive as /disk (/disk2, ... for more drives).
 *   monitor     a screen.  Monitors of one kind facing the same way that
 *               fill a rectangle (at most 8 x 6) join into one wall; the
 *               wall's lower left block (as you look at it) holds the
 *               picture and answers for all of them.  Walls are found
 *               again every second, so building or breaking one settles
 *               within a second.  The picture goes to the players holding
 *               the chunk in MONITOR packets when it changes (at most ten
 *               times a second) and every five seconds (for players
 *               arriving).  An advanced monitor has 16 colours and sends
 *               `monitor_touch` events when used.
 *   speaker     plays notes and the game's own sounds near it (SOUND).
 *   radio       a transceiver: a computer next to one transmits and hears
 *               as far as its antenna reaches.  Antenna mast blocks
 *               stacked on top of it lengthen the range, and so does
 *               height above sea level; storms shorten it.  A radio relay
 *               repeats what it hears (craft-computer-net.c).
 *   adapter     joins whatever block entities are next to it to a cable
 *               network under a name ("monitor_12_70_-3").
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>
#include <glib/gstdio.h>

/* the way a facing (bits 8-9 of a block state) looks: north, east, south, west */
static const gint facing_dir[4][2] = { { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 } };

/* ── shared helpers ──────────────────────────────────────────────────── */

/*
 * send_near:
 *
 * Sends @packet (consumed) to every player of @region holding the chunk
 * of x, y, z: the ones who could see or hear something there.
 */
static void
send_near(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	CraftPacket     *packet
){
	g_autoptr(CraftPacket) owned = packet;
	CraftChunkPos cp;
	gint64 key;
	guint i;

	craft_chunk_pos_from_block(x, y, z, &cp);
	key = craft_chunk_pos_key(&cp);
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (g_hash_table_contains(s->sent, &key))
			craft_connection_send(s->conn, owned);
	}
}

/* the region of the computer calling (during its tick), or %NULL */
static CraftEntityTick *
caller_tick(
	gpointer computer
){
	return (computer != NULL && CRAFT_IS_COMPUTER(computer)) ? craft_computer_get_tick(CRAFT_COMPUTER(computer)) : NULL;
}

/* one argument of a call: the value itself, or the n-th child of a tuple */
static GVariant *
arg_at(
	GVariant *args,
	gsize     n
){
	GVariant *v;

	if (args == NULL)
		return NULL;
	/* several arguments come as a tuple or an `av` (Lua's), one as itself */
	if (!g_variant_is_of_type(args, G_VARIANT_TYPE_TUPLE) && !g_variant_is_of_type(args, G_VARIANT_TYPE("av")))
		return (n == 0) ? g_variant_ref(args) : NULL;
	if (n >= g_variant_n_children(args))
		return NULL;
	v = g_variant_get_child_value(args, n);
	/* a tuple of variants (what runtimes build) */
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_VARIANT))
	{
		GVariant *inner = g_variant_get_variant(v);

		g_variant_unref(v);
		return inner;
	}
	return v;
}

/* a number argument (any numeric type), or @fallback */
static gdouble
arg_number(
	GVariant *args,
	gsize     n,
	gdouble   fallback
){
	g_autoptr(GVariant) v = arg_at(args, n);

	if (v == NULL)
		return fallback;
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE))
		return g_variant_get_double(v);
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT64))
		return (gdouble)g_variant_get_int64(v);
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32))
		return (gdouble)g_variant_get_int32(v);
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32))
		return (gdouble)g_variant_get_uint32(v);
	return fallback;
}

/* a string argument (owned), or %NULL */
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

/* ── disk drives ─────────────────────────────────────────────────────── */

struct _CraftDiskDrive
{
	CraftBlockEntity   parent_instance;

	CraftItemRegistry *items;     /* (owned) */
	guint16            floppy;    /* the floppy_disk item */
	gchar             *world_dir; /* (owned) (nullable) learnt on its first tick */
};

G_DEFINE_FINAL_TYPE(CraftDiskDrive, craft_disk_drive, CRAFT_TYPE_BLOCK_ENTITY)

/* where a disk's files are, and its label beside them */
static gchar *
disk_dir(
	const gchar *world_dir,
	guint32      id
){
	g_autofree gchar *name = g_strdup_printf("%08x", id);

	return g_build_filename(world_dir, "disks", name, NULL);
}

static gchar *
disk_label_path(
	const gchar *world_dir,
	guint32      id
){
	g_autofree gchar *name = g_strdup_printf("%08x.label", id);

	return g_build_filename(world_dir, "disks", name, NULL);
}

static void
craft_disk_drive_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftDiskDrive *self = CRAFT_DISK_DRIVE(entity);
	CraftInventory *inv = craft_block_entity_get_inventory(entity);
	const CraftItemStack *st;
	CraftItemStack named;
	guint32 id;

	if (self->world_dir == NULL && ctx != NULL && ctx->server->world_dir != NULL)
		self->world_dir = g_strdup(ctx->server->world_dir);
	st = craft_inventory_get(inv, 0);
	if (self->world_dir == NULL || craft_item_stack_is_empty(st) || st->item != self->floppy || st->data != 0)
		return;

	/* a blank floppy: give it an id no disk has yet (its folder does not exist).
	 * Fix: CWE-835 - a full or read-only disk made this loop forever; a few
	 * tries, then the floppy stays blank (and is tried again next tick) */
	{
		guint tries;
		gboolean made = FALSE;

		for (tries = 0, id = 0; tries < 8 && !made; tries++)
		{
			g_autofree gchar *dir = NULL;

			id = g_random_int();
			if (id == 0)
				continue;
			dir = disk_dir(self->world_dir, id);
			made = !g_file_test(dir, G_FILE_TEST_EXISTS) && g_mkdir_with_parents(dir, 0755) == 0;
		}
		if (!made)
		{
			g_warning("disk drive: cannot make a folder for a new floppy in %s", self->world_dir);
			return;
		}
	}
	named = *st;
	named.data = id;
	craft_inventory_set(inv, 0, &named);
	craft_block_entity_changed(entity);
}

static gboolean
craft_disk_drive_accepts(
	CraftBlockEntity *entity,
	guint             slot,
	guint16           item
){
	return slot == 0 && item == CRAFT_DISK_DRIVE(entity)->floppy;
}

static void
craft_disk_drive_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftDiskDrive *self = CRAFT_DISK_DRIVE(entity);
	guint32 id = craft_disk_drive_get_disk_id(self);
	g_autofree gchar *line = NULL;
	g_autofree gchar *label = NULL;

	if (id != 0 && self->world_dir != NULL)
	{
		g_autofree gchar *path = disk_label_path(self->world_dir, id);

		g_file_get_contents(path, &label, NULL, NULL);
	}
	/* a window line is its key: "text:<the line>" */
	if (id != 0)
		line = g_strdup_printf("text:disk %08x%s%s", id, label != NULL ? ": " : "", label != NULL ? label : "");
	g_variant_dict_insert(props, line != NULL ? line : "text:no disk", "s", "");
}

static GVariant *
craft_disk_drive_call(
	CraftBlockEntity *entity,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftDiskDrive *self = CRAFT_DISK_DRIVE(entity);
	guint32 id = craft_disk_drive_get_disk_id(self);

	*handled = TRUE;
	if (g_strcmp0(method, "isDiskPresent") == 0)
		return g_variant_ref_sink(g_variant_new_boolean(id != 0));
	if (g_strcmp0(method, "getDiskId") == 0)
		return (id != 0) ? g_variant_ref_sink(g_variant_new_int64(id)) : NULL;
	if (g_strcmp0(method, "getDiskLabel") == 0 || g_strcmp0(method, "setDiskLabel") == 0)
	{
		g_autofree gchar *path = NULL;

		if (id == 0 || self->world_dir == NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no disk");
			return NULL;
		}
		path = disk_label_path(self->world_dir, id);
		if (g_strcmp0(method, "getDiskLabel") == 0)
		{
			g_autofree gchar *label = NULL;

			if (!g_file_get_contents(path, &label, NULL, NULL))
				return NULL;
			return g_variant_ref_sink(g_variant_new_string(label));
		}
		else
		{
			g_autofree gchar *label = arg_string(args, 0);
			const gchar *c;
			gboolean control = FALSE;

			if (label == NULL || *label == '\0')
			{
				g_remove(path);
				return NULL;
			}
			/* Fix: CWE-20 / CWE-150 - a label is one short line of printable text */
			for (c = label; *c != '\0'; c++)
				control = control || (guchar)*c < 32 || (guchar)*c == 127;
			if (strlen(label) > 32 || !g_utf8_validate(label, -1, NULL) || control)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "a label is one line of up to 32 bytes");
				return NULL;
			}
			if (!g_file_set_contents(path, label, -1, error))
				return NULL;
			craft_block_entity_changed(entity);
			return NULL;
		}
	}
	if (g_strcmp0(method, "ejectDisk") == 0)
	{
		CraftEntityTick *ctx = caller_tick(computer);
		CraftInventory *inv = craft_block_entity_get_inventory(entity);
		CraftItemStack st;
		gint x;
		gint y;
		gint z;

		if (ctx == NULL || craft_item_stack_is_empty(craft_inventory_get(inv, 0)))
			return NULL;
		st = *craft_inventory_get(inv, 0);
		craft_block_entity_get_position(entity, &x, &y, &z);
		craft_region_spawn_item(ctx->server, ctx->region, (gdouble[3]){ x + 0.5, y + 1.1, z + 0.5 }, &st, NULL);
		craft_inventory_set(inv, 0, NULL);
		craft_block_entity_changed(entity);
		return NULL;
	}
	*handled = FALSE;
	return NULL;
}

static void
craft_disk_drive_finalize(
	GObject *object
){
	CraftDiskDrive *self = CRAFT_DISK_DRIVE(object);

	g_clear_object(&self->items);
	g_free(self->world_dir);
	G_OBJECT_CLASS(craft_disk_drive_parent_class)->finalize(object);
}

static void
craft_disk_drive_class_init(
	CraftDiskDriveClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = craft_disk_drive_finalize;
	be->kind = "disk_drive";
	be->tick = craft_disk_drive_tick;
	be->accepts = craft_disk_drive_accepts;
	be->describe = craft_disk_drive_describe;
	be->call = craft_disk_drive_call;
}

static void
craft_disk_drive_init(
	CraftDiskDrive *self
){
	(void)self;
}

/**
 * craft_disk_drive_get_disk_id:
 * @self: a disk drive
 *
 * Returns: the id of the floppy in it, 0 when there is none (or it is
 *   blank and has not been given one yet)
 */
guint32
craft_disk_drive_get_disk_id(
	CraftDiskDrive *self
){
	const CraftItemStack *st;

	g_return_val_if_fail(CRAFT_IS_DISK_DRIVE(self), 0);
	st = craft_inventory_get(craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self)), 0);
	if (craft_item_stack_is_empty(st) || st->item != self->floppy)
		return 0;
	return st->data;
}

/* ── monitors ────────────────────────────────────────────────────────── */

/* one character of a monitor's picture */
typedef struct
{
	gunichar c;
	guint8   fg;
	guint8   bg;
} Cell;

/* how often (ticks) a monitor looks for its wall again, and resends its picture */
#define WALL_CHECK_TICKS  (20)
#define RESEND_TICKS      (100)
#define SEND_MIN_TICKS    (2)
/* Fix: CWE-400 / CWE-770 - a large wall's picture is up to 60 KB: it goes
 * out less often the larger it is (two ticks a 1000 cells, at least
 * SEND_MIN_TICKS), so an animated wall cannot flood its players */
#define SEND_CELLS_PER_TICK (500u)

struct _CraftMonitor
{
	CraftBlockEntity parent_instance;

	gboolean   color;             /* an advanced monitor: 16 colours and touch */
	guint      check;             /* ticks until it looks for its wall again */
	gint       origin[3];         /* its wall's lower left block */
	gint       width;             /* the wall in blocks (0: not found yet) */
	gint       height;
	gint       facing;
	gboolean   is_origin;         /* it holds the wall's picture */

	/* the picture (the origin's only) */
	GArray    *cells;             /* (element-type Cell) cols x rows, row by row */
	gint       cols;
	gint       rows;
	gint       cx;                /* cursor */
	gint       cy;
	guint8     fg;                /* colours of what is written next */
	guint8     bg;
	gdouble    scale;             /* text scale: 0.5 to 5 */
	gboolean   dirty;             /* changed since it was last sent */
	guint64    sent_at;           /* region tick of the last send */
	guint64    ticks;
};

G_DEFINE_FINAL_TYPE(CraftMonitor, craft_monitor, CRAFT_TYPE_BLOCK_ENTITY)

/* sizes the picture to the wall and the scale (cleared) */
static void
monitor_resize(
	CraftMonitor *self
){
	Cell blank = { ' ', 0, 15 };
	guint i;

	self->cols = MAX(1, (gint)floor(self->width * CRAFT_MONITOR_COLS / self->scale));
	self->rows = MAX(1, (gint)floor(self->height * CRAFT_MONITOR_ROWS / self->scale));
	g_array_set_size(self->cells, (guint)(self->cols * self->rows));
	blank.fg = self->fg;
	blank.bg = self->bg;
	for (i = 0; i < self->cells->len; i++)
		g_array_index(self->cells, Cell, i) = blank;
	self->cx = 0;
	self->cy = 0;
	self->dirty = TRUE;
}

/* the wall's picture as a MONITOR packet (width 0: the wall is gone) */
static CraftPacket *
monitor_packet(
	CraftMonitor *self,
	gboolean      gone
){
	GVariantBuilder cells;
	guint i;

	g_variant_builder_init(&cells, G_VARIANT_TYPE("a(uyy)"));
	if (!gone)
		for (i = 0; i < self->cells->len; i++)
		{
			const Cell *c = &g_array_index(self->cells, Cell, i);

			g_variant_builder_add(&cells, "(uyy)", (guint32)c->c, c->fg, c->bg);
		}
	return craft_packet_new(CRAFT_PACKET_MONITOR,
	                        g_variant_new("(iiiyyyqq@a(uyy))", self->origin[0], self->origin[1], self->origin[2],
	                                      (guint8)self->facing, (guint8)(gone ? 0 : self->width),
	                                      (guint8)(gone ? 0 : self->height), (guint16)(gone ? 0 : self->cols),
	                                      (guint16)(gone ? 0 : self->rows), g_variant_builder_end(&cells)));
}

/* whether the block at x, y, z is a monitor of @name facing @facing */
static gboolean
same_monitor(
	LrgVoxelWorld *world,
	guint16        id,
	gint           facing,
	gint           x,
	gint           y,
	gint           z
){
	return lrg_voxel_world_get_voxel(world, x, y, z) == id &&
	       (gint)((lrg_voxel_world_get_state(world, x, y, z) >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3) == facing;
}

/*
 * find_wall:
 *
 * The wall @self belongs to: every monitor of its kind and facing joined
 * to it in its plane (searched in the largest box a wall can be).  When
 * they fill the rectangle around them and it is no larger than a wall
 * may be, that is the wall; otherwise the monitor stands alone.
 */
static void
find_wall(
	CraftMonitor    *self,
	CraftEntityTick *ctx,
	gint            *origin,
	gint            *width,
	gint            *height,
	gint            *facing
){
	LrgVoxelWorld *world = ctx->region->world;
	gint x;
	gint y;
	gint z;
	guint16 id;
	gint f;
	gint right[2];
	gint lo_u = 0;
	gint hi_u = 0;
	gint lo_y = 0;
	gint hi_y = 0;
	guint count = 0;
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	g_autoptr(GArray) todo = g_array_new(FALSE, FALSE, sizeof(gint) * 2);
	gint start[2] = { 0, 0 };

	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &x, &y, &z);
	id = lrg_voxel_world_get_voxel(world, x, y, z);
	f = (gint)((lrg_voxel_world_get_state(world, x, y, z) >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3);
	/* to the right as you face the screen (it looks out along facing_dir[f]) */
	right[0] = facing_dir[f][1];
	right[1] = -facing_dir[f][0];
	*facing = f;

	/* 1. flood the plane in (u, y): u steps along @right from this block */
	g_array_append_val(todo, start);
	g_hash_table_add(seen, g_memdup2(&(gint64){ 0 }, sizeof(gint64)));
	while (todo->len > 0)
	{
		gint *p = &g_array_index(todo, gint, (todo->len - 1) * 2);
		gint u = p[0];
		gint v = p[1];
		static const gint steps[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
		guint k;

		g_array_set_size(todo, todo->len - 1);
		count++;
		lo_u = MIN(lo_u, u);
		hi_u = MAX(hi_u, u);
		lo_y = MIN(lo_y, v);
		hi_y = MAX(hi_y, v);
		for (k = 0; k < 4; k++)
		{
			gint nu = u + steps[k][0];
			gint nv = v + steps[k][1];
			gint64 key = ((gint64)nu << 32) | (guint32)nv;
			gint pair[2] = { nu, nv };

			/* never further than a wall could reach from here */
			if (ABS(nu) >= CRAFT_MONITOR_MAX_WIDTH || ABS(nv) >= CRAFT_MONITOR_MAX_HEIGHT ||
			    g_hash_table_contains(seen, &key))
				continue;
			if (!same_monitor(world, id, f, x + right[0] * nu, y + nv, z + right[1] * nu))
				continue;
			g_hash_table_add(seen, g_memdup2(&key, sizeof(key)));
			g_array_append_val(todo, pair);
		}
	}

	/* 2. a full rectangle small enough is a wall; anything else stands alone */
	if ((guint)((hi_u - lo_u + 1) * (hi_y - lo_y + 1)) == count && hi_u - lo_u + 1 <= CRAFT_MONITOR_MAX_WIDTH &&
	    hi_y - lo_y + 1 <= CRAFT_MONITOR_MAX_HEIGHT)
	{
		origin[0] = x + right[0] * lo_u;
		origin[1] = y + lo_y;
		origin[2] = z + right[1] * lo_u;
		*width = hi_u - lo_u + 1;
		*height = hi_y - lo_y + 1;
		return;
	}
	origin[0] = x;
	origin[1] = y;
	origin[2] = z;
	*width = 1;
	*height = 1;
}

/*
 * check_wall:
 *
 * Finds the wall @self is part of now; when it changed, the old picture
 * is withdrawn and a new origin starts a blank one.
 */
static void
check_wall(
	CraftMonitor    *self,
	CraftEntityTick *ctx
){
	gint x;
	gint y;
	gint z;

	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &x, &y, &z);
	{
		gint origin[3];
		gint width;
		gint height;
		gint facing;
		gboolean was_origin = self->is_origin;

		find_wall(self, ctx, origin, &width, &height, &facing);
		self->check = WALL_CHECK_TICKS;
		if (origin[0] != self->origin[0] || origin[1] != self->origin[1] || origin[2] != self->origin[2] ||
		    width != self->width || height != self->height || facing != self->facing)
		{
			/* the wall it held is gone (or moved): players forget it */
			if (was_origin && self->width > 0)
				send_near(ctx->region, x, y, z, monitor_packet(self, TRUE));
			memcpy(self->origin, origin, sizeof(origin));
			self->width = width;
			self->height = height;
			self->facing = facing;
			self->is_origin = (origin[0] == x && origin[1] == y && origin[2] == z);
			if (self->is_origin)
				monitor_resize(self);
		}
	}
}

static void
craft_monitor_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftMonitor *self = CRAFT_MONITOR(entity);
	gint x;
	gint y;
	gint z;

	self->ticks++;
	craft_block_entity_get_position(entity, &x, &y, &z);

	/* 1. now and then: which wall it is part of */
	if (self->check == 0)
		check_wall(self, ctx);
	else
		self->check--;

	/* 2. the wall's picture goes out when it changed, and now and then for players arriving */
	if (self->is_origin &&
	    ((self->dirty && self->ticks >= self->sent_at + MAX(SEND_MIN_TICKS, self->cells->len / SEND_CELLS_PER_TICK)) ||
	                        self->ticks >= self->sent_at + RESEND_TICKS))
	{
		send_near(ctx->region, x, y, z, monitor_packet(self, FALSE));
		self->dirty = FALSE;
		self->sent_at = self->ticks;
	}
}

/* the monitor holding the wall's picture (itself, or its wall's origin) */
static CraftMonitor *
wall_origin(
	CraftMonitor    *self,
	CraftEntityTick *ctx
){
	CraftBlockEntity *o;

	/* a computer asking before the monitor's first tick: find the wall now */
	if (self->width == 0 && ctx != NULL)
		check_wall(self, ctx);
	if (self->is_origin)
		return self;
	if (ctx == NULL || self->width == 0)
		return NULL;
	o = craft_region_block_entity_at(ctx->region, self->origin[0], self->origin[1], self->origin[2]);
	if (o != NULL && CRAFT_IS_MONITOR(o) && CRAFT_MONITOR(o)->width == 0)
		check_wall(CRAFT_MONITOR(o), ctx);
	return (o != NULL && CRAFT_IS_MONITOR(o) && CRAFT_MONITOR(o)->is_origin) ? CRAFT_MONITOR(o) : NULL;
}

/* writes @text at the cursor, which moves on (no wrapping, as on a terminal) */
static void
monitor_write(
	CraftMonitor *self,
	const gchar  *text
){
	const gchar *p;

	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		/* private-use pixel characters only come from setPixel; controls are dropped */
		if (c < 32 || (c >= CRAFT_MONITOR_SEXTANT_BASE && c < CRAFT_MONITOR_SEXTANT_BASE + 64))
			c = '?';
		if (self->cx >= 0 && self->cx < self->cols && self->cy >= 0 && self->cy < self->rows)
		{
			Cell *cell = &g_array_index(self->cells, Cell, self->cy * self->cols + self->cx);

			cell->c = c;
			cell->fg = self->fg;
			cell->bg = self->bg;
		}
		self->cx++;
	}
	self->dirty = TRUE;
}

/* clamps a colour: an ordinary monitor has white (0) and black (15) only */
static guint8
monitor_colour(
	CraftMonitor *self,
	gdouble       value,
	guint8        fallback
){
	gint c;

	if (!isfinite(value))
		return fallback;
	c = CLAMP((gint)value, 0, 15);
	if (!self->color)
		c = (c == 15 || c == 7 || c == 8) ? 15 : 0;
	return (guint8)c;
}

static GVariant *
craft_monitor_call(
	CraftBlockEntity *entity,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftMonitor *self = wall_origin(CRAFT_MONITOR(entity), caller_tick(computer));
	guint i;

	*handled = TRUE;
	if (self == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "the monitor is starting up");
		return NULL;
	}
	if (g_strcmp0(method, "write") == 0)
	{
		g_autofree gchar *text = arg_string(args, 0);

		if (text == NULL)
		{
			g_autoptr(GVariant) v = arg_at(args, 0);

			text = (v != NULL) ? g_variant_print(v, FALSE) : g_strdup("");
		}
		if (!g_utf8_validate(text, -1, NULL))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "not text");
			return NULL;
		}
		monitor_write(self, text);
		return NULL;
	}
	if (g_strcmp0(method, "clear") == 0 || g_strcmp0(method, "clearLine") == 0)
	{
		gboolean line = g_strcmp0(method, "clearLine") == 0;

		for (i = 0; i < self->cells->len; i++)
		{
			Cell *c = &g_array_index(self->cells, Cell, i);

			if (line && (gint)i / self->cols != self->cy)
				continue;
			c->c = ' ';
			c->fg = self->fg;
			c->bg = self->bg;
		}
		self->dirty = TRUE;
		return NULL;
	}
	if (g_strcmp0(method, "setCursorPos") == 0)
	{
		/* 1-based, as programs count; Fix: CWE-681 - NaN never reaches a cast */
		gdouble cx = arg_number(args, 0, 1.0);
		gdouble cy = arg_number(args, 1, 1.0);

		self->cx = (gint)(isfinite(cx) ? CLAMP(cx, -1e6, 1e6) : 1.0) - 1;
		self->cy = (gint)(isfinite(cy) ? CLAMP(cy, -1e6, 1e6) : 1.0) - 1;
		return NULL;
	}
	if (g_strcmp0(method, "getCursorPos") == 0)
		return g_variant_ref_sink(g_variant_new("(xx)", (gint64)self->cx + 1, (gint64)self->cy + 1));
	if (g_strcmp0(method, "getSize") == 0)
		return g_variant_ref_sink(g_variant_new("(xx)", (gint64)self->cols, (gint64)self->rows));
	if (g_strcmp0(method, "isColor") == 0 || g_strcmp0(method, "isColour") == 0)
		return g_variant_ref_sink(g_variant_new_boolean(self->color));
	if (g_strcmp0(method, "setTextColor") == 0 || g_strcmp0(method, "setTextColour") == 0)
	{
		self->fg = monitor_colour(self, arg_number(args, 0, 0.0), self->fg);
		return NULL;
	}
	if (g_strcmp0(method, "setBackgroundColor") == 0 || g_strcmp0(method, "setBackgroundColour") == 0)
	{
		self->bg = monitor_colour(self, arg_number(args, 0, 15.0), self->bg);
		return NULL;
	}
	if (g_strcmp0(method, "setTextScale") == 0)
	{
		gdouble s = arg_number(args, 0, 1.0);

		if (!isfinite(s) || s < 0.5 || s > 5.0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "the scale is 0.5 to 5");
			return NULL;
		}
		self->scale = floor(s * 2.0) / 2.0;
		monitor_resize(self);
		return NULL;
	}
	if (g_strcmp0(method, "getTextScale") == 0)
		return g_variant_ref_sink(g_variant_new_double(self->scale));
	if (g_strcmp0(method, "scroll") == 0)
	{
		gdouble nd = arg_number(args, 0, 1.0);
		gint n = (gint)(isfinite(nd) ? CLAMP(nd, -1000.0, 1000.0) : 0.0);
		g_autoptr(GArray) old = g_array_copy(self->cells);
		gint r;
		gint c;

		for (r = 0; r < self->rows; r++)
			for (c = 0; c < self->cols; c++)
			{
				gint from = r + n;
				Cell *dst = &g_array_index(self->cells, Cell, r * self->cols + c);

				if (from >= 0 && from < self->rows)
					*dst = g_array_index(old, Cell, from * self->cols + c);
				else
					*dst = (Cell){ ' ', self->fg, self->bg };
			}
		self->dirty = TRUE;
		return NULL;
	}
	if (g_strcmp0(method, "getPixelSize") == 0)
		return g_variant_ref_sink(g_variant_new("(xx)", (gint64)self->cols * 2, (gint64)self->rows * 3));
	if (g_strcmp0(method, "setPixel") == 0)
	{
		/* 1-based pixels, 2 x 3 to a character: they light sub-cells in the
		 * character's foreground colour; one character has one colour, so a
		 * newer colour repaints its other lit pixels too */
		gdouble px = arg_number(args, 0, 0.0) - 1.0;
		gdouble py = arg_number(args, 1, 0.0) - 1.0;
		gdouble colour = arg_number(args, 2, 0.0);
		gint x;
		gint y;
		Cell *cell;
		guint bits;
		guint bit;

		if (!isfinite(px) || !isfinite(py) || px < 0 || py < 0 || px >= self->cols * 2 || py >= self->rows * 3)
			return NULL;
		x = (gint)px;
		y = (gint)py;
		cell = &g_array_index(self->cells, Cell, (y / 3) * self->cols + x / 2);
		bits = (cell->c >= CRAFT_MONITOR_SEXTANT_BASE && cell->c < CRAFT_MONITOR_SEXTANT_BASE + 64)
		       ? cell->c - CRAFT_MONITOR_SEXTANT_BASE : 0;
		bit = 1u << ((y % 3) * 2 + (x % 2));
		/* colour -1 (or the background's) clears the pixel */
		if (colour < 0)
			bits &= ~bit;
		else
		{
			bits |= bit;
			cell->fg = monitor_colour(self, colour, cell->fg);
		}
		cell->c = CRAFT_MONITOR_SEXTANT_BASE + bits;
		self->dirty = TRUE;
		return NULL;
	}
	*handled = FALSE;
	return NULL;
}

static void
craft_monitor_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftMonitor *self = CRAFT_MONITOR(entity);
	g_autofree gchar *size = g_strdup_printf("text:wall %d x %d blocks", self->width, self->height);

	g_variant_dict_insert(props, size, "s", "");
}

static void
craft_monitor_finalize(
	GObject *object
){
	CraftMonitor *self = CRAFT_MONITOR(object);

	g_array_unref(self->cells);
	G_OBJECT_CLASS(craft_monitor_parent_class)->finalize(object);
}

static void
craft_monitor_class_init(
	CraftMonitorClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = craft_monitor_finalize;
	be->kind = "monitor";
	be->tick = craft_monitor_tick;
	be->call = craft_monitor_call;
	be->describe = craft_monitor_describe;
}

static void
craft_monitor_init(
	CraftMonitor *self
){
	self->cells = g_array_new(FALSE, TRUE, sizeof(Cell));
	self->scale = 1.0;
	self->fg = 0;
	self->bg = 15;
}

/**
 * craft_monitor_is_color:
 * @self: a monitor
 *
 * Returns: whether it is an advanced monitor (16 colours, touch)
 */
gboolean
craft_monitor_is_color(
	CraftMonitor *self
){
	g_return_val_if_fail(CRAFT_IS_MONITOR(self), FALSE);
	return self->color;
}

/**
 * craft_monitor_get_wall:
 * @self: a monitor
 * @origin: (out caller-allocates) (array fixed-size=3): its wall's lower
 *   left block
 * @width: (out): the wall's width in blocks (0: not found yet)
 * @height: (out): its height
 */
void
craft_monitor_get_wall(
	CraftMonitor *self,
	gint         *origin,
	gint         *width,
	gint         *height
){
	g_return_if_fail(CRAFT_IS_MONITOR(self));
	memcpy(origin, self->origin, sizeof(self->origin));
	*width = self->width;
	*height = self->height;
}

/**
 * craft_monitor_touch: (skip)
 * @self: a monitor a player used
 * @region: its region
 * @eye: the player's eye
 * @dir: where the player looks (a unit vector)
 *
 * An advanced monitor turns the point looked at into a character cell
 * and tells every computer next to its wall: `monitor_touch` with the
 * computer's side, the column and the row (1-based).
 *
 * Returns: whether it was an advanced monitor's screen that was touched
 */
gboolean
craft_monitor_touch(
	CraftMonitor    *self,
	CraftTickRegion *region,
	const gdouble   *eye,
	const gdouble   *dir
){
	CraftEntityTick ctx = { NULL, region, 0.0 };
	CraftMonitor *o = wall_origin(self, &ctx);
	gdouble normal[3];
	gdouble plane[3];
	gdouble denom;
	gdouble t;
	gdouble hit[3];
	gdouble u;
	gdouble v;
	gint right[2];
	gint col;
	gint row;
	gint i;
	gint j;
	static const gchar *const side_names[6] = { "east", "west", "top", "bottom", "south", "north" };
	static const gint side_dirs[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };

	if (!self->color || o == NULL)
		return FALSE;

	/* 1. where the look ray meets the wall's screen face */
	normal[0] = facing_dir[o->facing][0];
	normal[1] = 0.0;
	normal[2] = facing_dir[o->facing][1];
	plane[0] = o->origin[0] + 0.5 + normal[0] * 0.5;
	plane[1] = 0.0;
	plane[2] = o->origin[2] + 0.5 + normal[2] * 0.5;
	denom = dir[0] * normal[0] + dir[2] * normal[2];
	if (denom > -1e-6)
		return TRUE;
	t = ((plane[0] - eye[0]) * normal[0] + (plane[2] - eye[2]) * normal[2]) / denom;
	if (t < 0.0 || t > 8.0)
		return TRUE;
	hit[0] = eye[0] + dir[0] * t;
	hit[1] = eye[1] + dir[1] * t;
	hit[2] = eye[2] + dir[2] * t;

	/* 2. into the wall's columns and rows: u to the right, v down from the top */
	right[0] = facing_dir[o->facing][1];
	right[1] = -facing_dir[o->facing][0];
	{
		/* the left edge of the origin block, as you face the screen */
		gdouble left_x = o->origin[0] + 0.5 - right[0] * 0.5;
		gdouble left_z = o->origin[2] + 0.5 - right[1] * 0.5;

		u = ((hit[0] - left_x) * right[0] + (hit[2] - left_z) * right[1]) / o->width;
	}
	v = 1.0 - (hit[1] - o->origin[1]) / o->height;
	if (u < 0.0 || u >= 1.0 || v < 0.0 || v >= 1.0)
		return TRUE;
	col = (gint)(u * o->cols) + 1;
	row = (gint)(v * o->rows) + 1;

	/* 3. every computer touching the wall hears it */
	for (i = 0; i < o->width; i++)
		for (j = 0; j < o->height; j++)
		{
			gint bx = o->origin[0] + right[0] * i;
			gint by = o->origin[1] + j;
			gint bz = o->origin[2] + right[1] * i;
			guint k;

			for (k = 0; k < 6; k++)
			{
				CraftBlockEntity *e = craft_region_block_entity_at(region, bx + side_dirs[k][0], by + side_dirs[k][1],
				                                                   bz + side_dirs[k][2]);

				/* the side of the computer the monitor is on is the opposite of k */
				if (e != NULL && CRAFT_IS_COMPUTER(e))
					craft_computer_queue_event(CRAFT_COMPUTER(e),
					                           g_variant_new_parsed("('monitor_touch', [<%s>, <%x>, <%x>])",
					                                                side_names[k ^ 1], (gint64)col, (gint64)row));
			}
		}
	return TRUE;
}

/* ── speakers ────────────────────────────────────────────────────────── */

#define NOTES_PER_TICK (8)

struct _CraftSpeaker
{
	CraftBlockEntity parent_instance;

	guint64 tick;     /* the region tick of the last note */
	guint   notes;    /* notes played in that tick */
};

G_DEFINE_FINAL_TYPE(CraftSpeaker, craft_speaker, CRAFT_TYPE_BLOCK_ENTITY)

static const gchar *const instruments[] = {
	"harp", "bass", "bell", "chime", "flute", "guitar", "xylophone", "drum", "snare", "hat", NULL
};

/* a sound name a program may play: a file of the game's sounds */
static gboolean
sound_exists(
	const gchar *name
){
	const gchar *p;
	g_autofree gchar *file = NULL;
	g_autofree gchar *path = NULL;

	/* Fix: CWE-22 - only plain names: no paths into or out of the folder */
	if (name == NULL || *name == '\0' || strlen(name) > 48)
		return FALSE;
	for (p = name; *p != '\0'; p++)
		if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '_')
			return FALSE;
	file = g_strconcat(name, ".ogg", NULL);
	path = g_build_filename(craft_get_data_dir(), "sounds", file, NULL);
	return g_file_test(path, G_FILE_TEST_IS_REGULAR);
}

static GVariant *
craft_speaker_call(
	CraftBlockEntity *entity,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftSpeaker *self = CRAFT_SPEAKER(entity);
	CraftEntityTick *ctx = caller_tick(computer);
	g_autofree gchar *name = NULL;
	g_autofree gchar *sound = NULL;
	gdouble pitch;
	gint x;
	gint y;
	gint z;

	*handled = TRUE;
	if (g_strcmp0(method, "playNote") != 0 && g_strcmp0(method, "playSound") != 0)
	{
		*handled = FALSE;
		return NULL;
	}
	if (ctx == NULL)
		return g_variant_ref_sink(g_variant_new_boolean(FALSE));
	/* a few notes a tick (chords), no more */
	if (self->tick != ctx->region->ticks)
	{
		self->tick = ctx->region->ticks;
		self->notes = 0;
	}
	if (self->notes >= NOTES_PER_TICK)
		return g_variant_ref_sink(g_variant_new_boolean(FALSE));
	name = arg_string(args, 0);
	if (g_strcmp0(method, "playNote") == 0)
	{
		/* playNote(instrument, volume, pitch 0..24: two octaves of semitones, 12 as recorded) */
		gdouble note = arg_number(args, 2, 12.0);
		guint i;

		for (i = 0; instruments[i] != NULL && g_strcmp0(instruments[i], name) != 0; i++)
			;
		if (instruments[i] == NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no such instrument");
			return NULL;
		}
		if (!isfinite(note))
			note = 12.0;
		pitch = pow(2.0, (CLAMP(note, 0.0, 24.0) - 12.0) / 12.0);
		sound = g_strconcat("note_", name, NULL);
	}
	else
	{
		if (!sound_exists(name))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no such sound");
			return NULL;
		}
		pitch = CLAMP(arg_number(args, 2, 1.0), 0.5, 2.0);
		if (!isfinite(pitch))
			pitch = 1.0;
		sound = g_strdup(name);
	}
	self->notes++;
	craft_block_entity_get_position(entity, &x, &y, &z);
	send_near(ctx->region, x, y, z,
	          craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", sound, x + 0.5, y + 0.5, z + 0.5, pitch));
	return g_variant_ref_sink(g_variant_new_boolean(TRUE));
}

static void
craft_speaker_class_init(
	CraftSpeakerClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	be->kind = "speaker";
	be->call = craft_speaker_call;
}

static void
craft_speaker_init(
	CraftSpeaker *self
){
	(void)self;
}

/* ── radios ──────────────────────────────────────────────────────────── */

#define RADIO_CHECK_TICKS (40)
#define RADIO_MAX_MASTS   (32)

struct _CraftRadio
{
	CraftBlockEntity parent_instance;

	gboolean relay;
	gint     masts;    /* antenna masts stacked on it */
	gint     range;    /* blocks, as of its last check */
	guint    check;
};

G_DEFINE_FINAL_TYPE(CraftRadio, craft_radio, CRAFT_TYPE_BLOCK_ENTITY)

static void
craft_radio_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftRadio *self = CRAFT_RADIO(entity);
	CraftServer *server = ctx->server;
	LrgVoxelWorld *world = ctx->region->world;
	guint16 mast;
	CraftWeather weather;
	gdouble range;
	gint x;
	gint y;
	gint z;
	gint top;

	if (self->check > 0)
	{
		self->check--;
		return;
	}
	self->check = RADIO_CHECK_TICKS;
	craft_block_entity_get_position(entity, &x, &y, &z);

	/* 1. the antenna: masts straight up from the radio */
	mast = lrg_voxel_block_registry_lookup(server->registry, "antenna_mast");
	for (self->masts = 0; self->masts < RADIO_MAX_MASTS && mast != 0 &&
	     lrg_voxel_world_get_voxel(world, x, y + 1 + self->masts, z) == mast; self->masts++)
		;
	top = y + self->masts;

	/* 2. range: the base, each mast, and height above sea level; weather takes some */
	range = server->modem_range + server->radio_mast_range * self->masts + MAX(0, top - 64) * 2.0;
	craft_server_weather_at(server, x, z, &weather);
	if (weather.kind == CRAFT_WEATHER_STORM)
		range *= 0.5;
	else if (weather.kind == CRAFT_WEATHER_RAIN || weather.kind == CRAFT_WEATHER_SNOW)
		range *= 0.85;
	self->range = (gint)MIN(range, (gdouble)server->radio_max_range);
}

static void
craft_radio_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftRadio *self = CRAFT_RADIO(entity);
	g_autofree gchar *line = g_strdup_printf("text:range %d blocks, %d mast%s", self->range, self->masts,
	                                         self->masts == 1 ? "" : "s");

	g_variant_dict_insert(props, line, "s", "");
}

static GVariant *
craft_radio_call(
	CraftBlockEntity *entity,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftRadio *self = CRAFT_RADIO(entity);

	(void)computer;
	(void)args;
	(void)error;
	*handled = TRUE;
	if (g_strcmp0(method, "getRange") == 0)
		return g_variant_ref_sink(g_variant_new_int64(self->range));
	if (g_strcmp0(method, "getMasts") == 0)
		return g_variant_ref_sink(g_variant_new_int64(self->masts));
	*handled = FALSE;
	return NULL;
}

static void
craft_radio_class_init(
	CraftRadioClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	be->kind = "radio";
	be->tick = craft_radio_tick;
	be->describe = craft_radio_describe;
	be->call = craft_radio_call;
}

static void
craft_radio_init(
	CraftRadio *self
){
	self->range = 64;
}

/**
 * craft_radio_get_range:
 * @self: a radio
 *
 * Returns: how far it reaches, in blocks (as of its last check)
 */
gint
craft_radio_get_range(
	CraftRadio *self
){
	g_return_val_if_fail(CRAFT_IS_RADIO(self), 0);
	return self->range;
}

/**
 * craft_radio_is_relay:
 * @self: a radio
 *
 * Returns: whether it is a relay (it repeats what it hears)
 */
gboolean
craft_radio_is_relay(
	CraftRadio *self
){
	g_return_val_if_fail(CRAFT_IS_RADIO(self), FALSE);
	return self->relay;
}

/* ── network adapters ────────────────────────────────────────────────── */

struct _CraftNetworkAdapter
{
	CraftBlockEntity parent_instance;

	gchar *name;   /* (owned) "adapter_<x>_<y>_<z>" */
};

G_DEFINE_FINAL_TYPE(CraftNetworkAdapter, craft_network_adapter, CRAFT_TYPE_BLOCK_ENTITY)

static void
craft_network_adapter_finalize(
	GObject *object
){
	g_free(CRAFT_NETWORK_ADAPTER(object)->name);
	G_OBJECT_CLASS(craft_network_adapter_parent_class)->finalize(object);
}

static void
craft_network_adapter_class_init(
	CraftNetworkAdapterClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_network_adapter_finalize;
	CRAFT_BLOCK_ENTITY_CLASS(klass)->kind = "network_adapter";
}

static void
craft_network_adapter_init(
	CraftNetworkAdapter *self
){
	(void)self;
}

/**
 * craft_network_adapter_get_name:
 * @self: an adapter
 *
 * Returns: (transfer none): the name its position gives the peripherals
 *   it joins ("_<x>_<y>_<z>", after each one's kind)
 */
const gchar *
craft_network_adapter_get_name(
	CraftNetworkAdapter *self
){
	gint x;
	gint y;
	gint z;

	g_return_val_if_fail(CRAFT_IS_NETWORK_ADAPTER(self), NULL);
	if (self->name == NULL)
	{
		craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &x, &y, &z);
		self->name = g_strdup_printf("_%d_%d_%d", x, y, z);
	}
	return self->name;
}

/* ── the factory ─────────────────────────────────────────────────────── */

/**
 * craft_peripheral_new_for_block:
 * @block: a block's name
 * @items: the item registry
 *
 * Returns: (transfer full) (nullable): the block entity of a peripheral
 *   block, or %NULL when @block is not one
 */
CraftBlockEntity *
craft_peripheral_new_for_block(
	const gchar       *block,
	CraftItemRegistry *items
){
	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(items), NULL);
	if (g_strcmp0(block, "disk_drive") == 0)
	{
		CraftDiskDrive *d = g_object_new(CRAFT_TYPE_DISK_DRIVE, NULL);

		d->items = g_object_ref(items);
		d->floppy = craft_item_registry_lookup(items, "floppy_disk");
		craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(d), craft_inventory_new(1, items));
		return CRAFT_BLOCK_ENTITY(d);
	}
	if (g_strcmp0(block, "monitor") == 0 || g_strcmp0(block, "advanced_monitor") == 0)
	{
		CraftMonitor *m = g_object_new(CRAFT_TYPE_MONITOR, NULL);

		m->color = (g_strcmp0(block, "advanced_monitor") == 0);
		return CRAFT_BLOCK_ENTITY(m);
	}
	if (g_strcmp0(block, "speaker") == 0)
		return g_object_new(CRAFT_TYPE_SPEAKER, NULL);
	if (g_strcmp0(block, "radio") == 0 || g_strcmp0(block, "radio_relay") == 0)
	{
		CraftRadio *r = g_object_new(CRAFT_TYPE_RADIO, NULL);

		r->relay = (g_strcmp0(block, "radio_relay") == 0);
		return CRAFT_BLOCK_ENTITY(r);
	}
	if (g_strcmp0(block, "network_adapter") == 0)
		return g_object_new(CRAFT_TYPE_NETWORK_ADAPTER, NULL);
	if (g_strcmp0(block, "robot_dock") == 0)
		return craft_robot_dock_new();
	return NULL;
}
