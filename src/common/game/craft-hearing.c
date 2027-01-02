/* craft-hearing.c - how loud things are and what that does to ears (0.94)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * data/hearing.yaml has the numbers and says what they mean.  Nothing here
 * knows a world: a CraftSoundProbe tells whether a block stops sound.  So the
 * server asks its regions, the tests a drawing, and both get the same ears.
 *
 * The steps from a bang to an ear:
 *
 *   1. craft_hearing_table_gun_level()   what the gun makes that way
 *   2. craft_hearing_way()               how the sound gets there
 *   3. craft_hearing_room()              what the walls around it throw back
 *   4. craft_hearing_at_ear()            both together
 *   5. craft_hearing_table_expose()      less what is worn: the dose
 *
 * Tables are read only once loaded: any thread may ask.
 */

#include "librecraft.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

#define ANGLES      (5)      /* 0, 45, 90, 135, 180 degrees */
#define SPREAD_DB   (22.0)   /* for ten times as far: a shock loses a little more than sound */
#define NEAREST     (0.3)    /* metres: no ear is nearer to a muzzle */
#define ROOM_REACH  (24.0)   /* metres walls are looked for */
#define BARE        (0.045)  /* what a wall keeps of the sound that meets it */
#define WAYS        (26.0)   /* that are looked */
#define THROUGH_DB  (45.0)   /* what a block of wall takes */
#define CORNER_DB   (10.0)   /* what the first corner takes */
#define WAY_CELLS   (16384u) /* looked at for one way round */

struct _CraftHearingTable
{
	GObject     parent_instance;

	GHashTable *guns;    /* item -> CraftGunNoise (owned) */
	GHashTable *ears;    /* item -> CraftEarSpec (owned) */
	gdouble     bare[ANGLES];
	gdouble     braked[ANGLES];
	gdouble     suppressor;
	gdouble     charge;
	gdouble     dull;
	gdouble     reference;
	gdouble     threshold;
	gdouble     fade;
	gdouble     ring;
	gdouble     pile;
	gdouble     longest;
};

G_DEFINE_FINAL_TYPE(CraftHearingTable, craft_hearing_table, G_TYPE_OBJECT)

static void
craft_hearing_table_finalize(
	GObject *object
){
	CraftHearingTable *self = CRAFT_HEARING_TABLE(object);

	g_hash_table_unref(self->guns);
	g_hash_table_unref(self->ears);
	G_OBJECT_CLASS(craft_hearing_table_parent_class)->finalize(object);
}

static void
craft_hearing_table_class_init(
	CraftHearingTableClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_hearing_table_finalize;
}

static void
craft_hearing_table_init(
	CraftHearingTable *self
){
	self->guns = g_hash_table_new_full(NULL, NULL, NULL, g_free);
	self->ears = g_hash_table_new_full(NULL, NULL, NULL, g_free);
	self->suppressor = 29.0;
	self->charge = 1.0;
	self->dull = 10.0;
	self->reference = 150.0;
	self->threshold = 5.0;
	self->fade = 25.0;
	self->ring = 9.0;
	self->pile = 0.35;
	self->longest = 120.0;
}

/* ── the file ────────────────────────────────────────────────────────── */

static gdouble
number(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback,
	gdouble      least,
	gdouble      most
){
	gdouble v = (m != NULL && yaml_mapping_has_member(m, key)) ? yaml_mapping_get_double_member(m, key) : fallback;

	return isfinite(v) ? CLAMP(v, least, most) : fallback;
}

static YamlMapping *
part(
	YamlMapping *top,
	const gchar *key
){
	YamlNode *n = yaml_mapping_has_member(top, key) ? yaml_mapping_get_member(top, key) : NULL;

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
}

static YamlSequence *
rows(
	YamlMapping *top,
	const gchar *key
){
	YamlNode *n = yaml_mapping_has_member(top, key) ? yaml_mapping_get_member(top, key) : NULL;

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(n) : NULL;
}

static void
angles(
	YamlMapping *top,
	const gchar *key,
	gdouble     *out
){
	YamlSequence *s = rows(top, key);
	guint i;

	for (i = 0; s != NULL && i < ANGLES && i < yaml_sequence_get_length(s); i++)
	{
		gdouble v = yaml_sequence_get_double_element(s, i);

		out[i] = isfinite(v) ? CLAMP(v, -60.0, 60.0) : 0.0;
	}
}

/**
 * craft_hearing_table_load:
 * @data_dir: (nullable): where hearing.yaml is; %NULL: the game's data
 * @items: the items it names
 * @error: return location for a #GError
 *
 * Without the file nothing is loud and nothing protects.
 *
 * Returns: (transfer full) (nullable): the table, or %NULL when the file is
 *   broken or names an item there is not
 */
CraftHearingTable *
craft_hearing_table_load(
	const gchar        *data_dir,
	CraftItemRegistry  *items,
	GError            **error
){
	g_autofree gchar *path = g_build_filename(data_dir != NULL ? data_dir : craft_get_data_dir(), "hearing.yaml", NULL);
	g_autoptr(CraftHearingTable) self = g_object_new(CRAFT_TYPE_HEARING_TABLE, NULL);
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	static const gchar *const lists[] = { "guns", "ears" };
	YamlNode *root;
	YamlMapping *top;
	YamlMapping *m;
	guint l;
	guint i;

	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(items), NULL);
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return g_steal_pointer(&self);
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
		return g_steal_pointer(&self);
	top = yaml_node_get_mapping(root);

	/* 1. the numbers */
	m = part(top, "dose");
	self->reference = number(m, "reference", self->reference, 100.0, 200.0);
	self->threshold = number(m, "threshold", self->threshold, 0.001, 1.0e6);
	self->fade = number(m, "fade", self->fade, 0.1, 86400.0);
	self->ring = number(m, "ring", self->ring, 0.0, 86400.0);
	self->pile = number(m, "pile", self->pile, 0.0, 1.0);
	self->longest = number(m, "longest", self->longest, 0.0, 86400.0);
	m = part(top, "blast");
	self->charge = number(m, "charge", self->charge, 0.0, 1000.0);
	self->dull = number(m, "dull", self->dull, 0.0, 60.0);
	self->suppressor = number(top, "suppressor", self->suppressor, 0.0, 60.0);
	angles(top, "bare", self->bare);
	angles(top, "braked", self->braked);

	/* 2. guns, and what is worn */
	for (l = 0; l < G_N_ELEMENTS(lists); l++)
	{
		YamlSequence *s = rows(top, lists[l]);

		for (i = 0; s != NULL && i < yaml_sequence_get_length(s); i++)
		{
			YamlMapping *e = yaml_sequence_get_mapping_element(s, i);
			const gchar *name = (e != NULL) ? yaml_mapping_get_string_member(e, "item") : NULL;
			guint16 item = (name != NULL) ? craft_item_registry_lookup(items, name) : CRAFT_ITEM_NONE;

			if (item == CRAFT_ITEM_NONE)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s: unknown item \"%s\"", path, lists[l],
				            name != NULL ? name : "");
				return NULL;
			}
			if (l == 0)
			{
				CraftGunNoise *g = g_new0(CraftGunNoise, 1);

				g->item = item;
				g->level = number(e, "level", 155.0, 0.0, 200.0);
				g->barrel = number(e, "barrel", 0.8, 0.1, 5.0);
				g->brake = yaml_mapping_has_member(e, "brake") && yaml_mapping_get_boolean_member(e, "brake");
				g_hash_table_replace(self->guns, GUINT_TO_POINTER((guint)item), g);
			}
			else
			{
				CraftEarSpec *w = g_new0(CraftEarSpec, 1);

				w->item = item;
				w->protects = number(e, "protects", 0.0, 0.0, 60.0);
				w->electronic = yaml_mapping_has_member(e, "electronic") && yaml_mapping_get_boolean_member(e, "electronic");
				g_hash_table_replace(self->ears, GUINT_TO_POINTER((guint)item), w);
			}
		}
	}
	return g_steal_pointer(&self);
}

/**
 * craft_hearing_table_gun:
 * @self: a table
 * @item: an item
 *
 * Returns: (transfer none) (nullable): how loud @item shoots, or %NULL when it
 *   makes no bang worth the name
 */
const CraftGunNoise *
craft_hearing_table_gun(
	CraftHearingTable *self,
	guint16            item
){
	g_return_val_if_fail(CRAFT_IS_HEARING_TABLE(self), NULL);
	return g_hash_table_lookup(self->guns, GUINT_TO_POINTER((guint)item));
}

/**
 * craft_hearing_table_ears:
 * @self: a table
 * @item: an item somebody wears
 *
 * Returns: (transfer none) (nullable): what @item does for ears, or %NULL
 */
const CraftEarSpec *
craft_hearing_table_ears(
	CraftHearingTable *self,
	guint16            item
){
	g_return_val_if_fail(CRAFT_IS_HEARING_TABLE(self), NULL);
	return g_hash_table_lookup(self->ears, GUINT_TO_POINTER((guint)item));
}

/**
 * craft_hearing_table_blast_charge:
 * @self: a table
 *
 * Returns: kilograms of TNT an explosion of power 4 is worth
 */
gdouble
craft_hearing_table_blast_charge(
	CraftHearingTable *self
){
	g_return_val_if_fail(CRAFT_IS_HEARING_TABLE(self), 0.0);
	return self->charge;
}

/* ── what makes the noise ────────────────────────────────────────────── */

/**
 * craft_hearing_table_gun_level:
 * @self: a table
 * @gun: a gun
 * @angle: degrees off the barrel, 0 straight ahead; below 0: the middle of all
 *   directions, which is what fills a room
 * @brake: a muzzle brake is fitted
 * @suppressed: a suppressor is
 *
 * Nobody has both at the muzzle: a suppressor sits over the brake.
 *
 * Returns: peak decibels a metre from the muzzle
 */
gdouble
craft_hearing_table_gun_level(
	CraftHearingTable   *self,
	const CraftGunNoise *gun,
	gdouble              angle,
	gboolean             brake,
	gboolean             suppressed
){
	const gdouble *at;
	gdouble a;
	guint i;

	g_return_val_if_fail(CRAFT_IS_HEARING_TABLE(self), 0.0);
	g_return_val_if_fail(gun != NULL, 0.0);
	at = ((brake || gun->brake) && !suppressed) ? self->braked : self->bare;
	if (angle < 0.0)
	{
		/* by the part of a ball each has */
		static const gdouble share[ANGLES] = { 0.038, 0.271, 0.382, 0.271, 0.038 };
		gdouble sum = 0.0;

		for (i = 0; i < ANGLES; i++)
			sum += share[i] * pow(10.0, at[i] / 10.0);
		a = 10.0 * log10(MAX(sum, 1.0e-9));
	}
	else
	{
		gdouble f = CLAMP(angle, 0.0, 180.0) / 45.0;

		i = MIN((guint)f, ANGLES - 2u);
		a = at[i] + (at[i + 1] - at[i]) * (f - (gdouble)i);
	}
	return gun->level + a - (suppressed ? self->suppressor : 0.0);
}

/**
 * craft_hearing_blast_pressure:
 * @power: of an explosion, 4 for TNT
 * @charge: kilograms of TNT one of power 4 is worth
 * @distance: metres
 *
 * From published measurements (libregnum's #LrgBlastWave).
 *
 * Returns: the peak pressure in pascal, 0 for none
 */
gdouble
craft_hearing_blast_pressure(
	gdouble power,
	gdouble charge,
	gdouble distance
){
	gdouble mass = charge * pow(MAX(power, 0.0) / 4.0, 3.0);
	LrgBlastWave wave;

	/* (the data begin a little off the charge) */
	if (!isfinite(mass) || mass <= 1.0e-6 || !isfinite(distance))
		return 0.0;
	memset(&wave, 0, sizeof(wave));
	if (!lrg_blast_wave_init(&wave, mass, MAX(distance, 0.3 * cbrt(mass)), LRG_BLAST_BURST_GROUND))
		return 0.0;
	return isfinite(wave.peak) ? MAX(wave.peak, 0.0) : 0.0;
}

/**
 * craft_hearing_table_blast_level:
 * @self: a table
 * @power: of an explosion
 * @distance: metres
 *
 * Returns: what it is worth to ears there, in decibels; 0 for nothing
 */
gdouble
craft_hearing_table_blast_level(
	CraftHearingTable *self,
	gdouble            power,
	gdouble            distance
){
	gdouble peak;

	g_return_val_if_fail(CRAFT_IS_HEARING_TABLE(self), 0.0);
	peak = craft_hearing_blast_pressure(power, self->charge, distance);
	return (peak > 0.001) ? MAX(20.0 * log10(peak / 20.0e-6) - self->dull, 0.0) : 0.0;
}

/**
 * craft_hearing_block_stops:
 * @registry: the blocks
 * @id: a block
 * @state: its state
 *
 * A full block does, and one that shuts its cell: a pane, a closed door, a
 * slab laid flat.  Sound goes past fences, tables, plants and open doors.
 *
 * Returns: whether @id stops sound
 */
gboolean
craft_hearing_block_stops(
	LrgVoxelBlockRegistry *registry,
	guint16                id,
	guint16                state
){
	LrgVoxelBox boxes[16];
	guint n;
	guint i;

	if (id == LRG_VOXEL_AIR || registry == NULL || !lrg_voxel_block_registry_is_collidable(registry, id))
		return FALSE;
	n = lrg_voxel_block_registry_boxes_of(registry, id, state, TRUE, boxes);
	if (n == 0)
		return TRUE;
	for (i = 0; i < n; i++)
	{
		guint wide = 0;
		guint k;

		for (k = 0; k < 3; k++)
			wide += (boxes[i].max[k] - boxes[i].min[k] > 0.92f) ? 1 : 0;
		if (wide >= 2)
			return TRUE;
	}
	return FALSE;
}

/* ── how it gets there ───────────────────────────────────────────────── */

/* how far one gets from @pos along @dir, at most @most; @hit: a block is there */
static gdouble
cast(
	const gdouble   *pos,
	const gdouble   *dir,
	gdouble          most,
	CraftSoundProbe  probe,
	gpointer         user_data,
	gboolean        *hit
){
	gint cell[3];
	gint step[3];
	gdouble next[3];
	gdouble per[3];
	gdouble t = 0.0;
	guint k;

	*hit = FALSE;
	for (k = 0; k < 3; k++)
	{
		cell[k] = (gint)floor(pos[k]);
		step[k] = (dir[k] < 0.0) ? -1 : 1;
		per[k] = (fabs(dir[k]) > 1.0e-9) ? 1.0 / fabs(dir[k]) : G_MAXDOUBLE;
		next[k] = (per[k] == G_MAXDOUBLE) ? G_MAXDOUBLE
		          : ((dir[k] < 0.0) ? pos[k] - (gdouble)cell[k] : (gdouble)cell[k] + 1.0 - pos[k]) * per[k];
	}
	/* (the block one is in does not count: a head may stick in a slab) */
	while (TRUE)
	{
		k = (next[0] < next[1]) ? ((next[0] < next[2]) ? 0u : 2u) : ((next[1] < next[2]) ? 1u : 2u);
		t = next[k];
		if (t >= most)
			return most;
		next[k] += per[k];
		cell[k] += step[k];
		if (probe(cell[0], cell[1], cell[2], user_data))
		{
			*hit = TRUE;
			return t;
		}
	}
}

/**
 * craft_hearing_room:
 * @pos: (array fixed-size=3): where the noise is
 * @probe: (scope call): what is a wall
 * @user_data: for @probe
 * @out_gain: (out): decibels the walls add to what the noise makes a metre off
 *   on average; far below zero in the open
 * @out_radius: (out): how far that goes, metres
 *
 * Looks 26 ways.  The sound that is thrown back is as strong as the walls are
 * near, bare and closed (16 pi over what they take).  A way that meets nothing
 * is a hole in the wall, as large as that way's part of the wall is: a doorway
 * lets a little out, and the more ways are open the less of a room it is.
 */
void
craft_hearing_room(
	const gdouble   *pos,
	CraftSoundProbe  probe,
	gpointer         user_data,
	gdouble         *out_gain,
	gdouble         *out_radius
){
	gdouble square = 0.0;   /* of the distances to walls, added up */
	gdouble area;
	gdouble takes;
	guint walls = 0;
	gint x;
	gint y;
	gint z;

	for (y = -1; y <= 1; y++)
		for (z = -1; z <= 1; z++)
			for (x = -1; x <= 1; x++)
			{
				gdouble len = sqrt((gdouble)(x * x + y * y + z * z));
				gdouble dir[3];
				gdouble d;
				gboolean hit;

				if (len < 0.5)
					continue;
				dir[0] = x / len;
				dir[1] = y / len;
				dir[2] = z / len;
				d = MAX(cast(pos, dir, ROOM_REACH, probe, user_data, &hit), 0.5);
				if (!hit)
					continue;
				square += d * d;
				walls++;
			}
	if (walls == 0)
	{
		*out_gain = -120.0;
		*out_radius = ROOM_REACH;
		return;
	}
	/* (each way has a 26th of the ball around it) */
	area = 4.0 * G_PI * square / walls;
	takes = area * (BARE * walls + (WAYS - walls)) / WAYS;
	*out_gain = 10.0 * log10(16.0 * G_PI / MAX(takes, 1.0)) + 60.0 * log10((gdouble)walls / WAYS);
	*out_radius = sqrt(area / (4.0 * G_PI));
}

typedef struct
{
	gint16 at[3];
	guint16 steps;
} Cell;

/**
 * craft_hearing_way:
 * @from: (array fixed-size=3): where the noise is
 * @to: (array fixed-size=3): the ear
 * @reach: metres beyond which no way round is looked for
 * @probe: (scope call): what is a wall
 * @user_data: for @probe
 * @out: (out caller-allocates): the way
 *
 * Straight, else the shortest way round through open blocks, else through the
 * wall: whichever loses least.
 *
 * Returns: whether they see each other
 */
gboolean
craft_hearing_way(
	const gdouble   *from,
	const gdouble   *to,
	gdouble          reach,
	CraftSoundProbe  probe,
	gpointer         user_data,
	CraftSoundWay   *out
){
	static const gint sides[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
	gdouble d[3];
	gdouble direct;
	gboolean hit = FALSE;
	gint base[3];
	gint goal[3];
	gint half;
	gint edge;
	guint k;

	for (k = 0; k < 3; k++)
		d[k] = to[k] - from[k];
	direct = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
	out->length = direct;
	out->loss = 0.0;
	if (!isfinite(direct) || direct < 1.0e-6)
	{
		out->length = 0.0;
		return TRUE;
	}
	for (k = 0; k < 3; k++)
		d[k] /= direct;
	(void)cast(from, d, direct, probe, user_data, &hit);
	if (!hit)
		return TRUE;
	out->loss = THROUGH_DB;
	if (direct > reach)
		return FALSE;

	/* the way round: breadth first in a box around both */
	for (k = 0; k < 3; k++)
	{
		base[k] = (gint)floor(from[k]);
		goal[k] = (gint)floor(to[k]) - base[k];
	}
	half = (gint)CLAMP(ceil(reach), 1.0, 24.0);
	edge = 2 * half + 1;
	if (ABS(goal[0]) <= half && ABS(goal[1]) <= half && ABS(goal[2]) <= half)
	{
		g_autofree guint8 *seen = g_new0(guint8, (gsize)edge * (gsize)edge * (gsize)edge);
		g_autoptr(GArray) queue = g_array_sized_new(FALSE, FALSE, sizeof(Cell), 512);
		Cell start = { { 0, 0, 0 }, 0 };
		guint head;

#define AT(x, y, z) (((gsize)((y) + half) * (gsize)edge + (gsize)((z) + half)) * (gsize)edge + (gsize)((x) + half))
		seen[AT(0, 0, 0)] = 1;
		g_array_append_val(queue, start);
		for (head = 0; head < queue->len && queue->len < WAY_CELLS; head++)
		{
			Cell c = g_array_index(queue, Cell, head);

			if (c.at[0] == goal[0] && c.at[1] == goal[1] && c.at[2] == goal[2])
			{
				/* (steps go along the axes: a way of its own bends less) */
				gdouble length = MAX(direct, 0.8 * (gdouble)c.steps);
				gdouble loss = CORNER_DB + 20.0 * log10(length / direct);

				if (loss + SPREAD_DB * log10(length / direct) < THROUGH_DB)
				{
					out->length = length;
					out->loss = loss;
				}
				break;
			}
			if ((gint)c.steps >= 3 * half)
				continue;
			for (k = 0; k < 6; k++)
			{
				Cell n;
				gint x = c.at[0] + sides[k][0];
				gint y = c.at[1] + sides[k][1];
				gint z = c.at[2] + sides[k][2];

				if (ABS(x) > half || ABS(y) > half || ABS(z) > half || seen[AT(x, y, z)])
					continue;
				seen[AT(x, y, z)] = 1;
				/* (a head in a block still hears) */
				if (!(x == goal[0] && y == goal[1] && z == goal[2]) &&
				    probe(base[0] + x, base[1] + y, base[2] + z, user_data))
					continue;
				n.at[0] = (gint16)x;
				n.at[1] = (gint16)y;
				n.at[2] = (gint16)z;
				n.steps = (guint16)(c.steps + 1u);
				g_array_append_val(queue, n);
			}
		}
#undef AT
	}
	return FALSE;
}

/**
 * craft_hearing_at_ear:
 * @ahead: decibels it makes a metre off towards the ear
 * @around: the same, the middle of all directions
 * @way: how it gets there
 * @room_gain: what the walls around the noise add (craft_hearing_room())
 * @room_radius: how far that goes
 *
 * Returns: the decibels at the ear
 */
gdouble
craft_hearing_at_ear(
	gdouble              ahead,
	gdouble              around,
	const CraftSoundWay *way,
	gdouble              room_gain,
	gdouble              room_radius
){
	gdouble straight = ahead - SPREAD_DB * log10(MAX(way->length, NEAREST)) - way->loss;
	gdouble back = around + room_gain - way->loss;
	gdouble far = way->length / MAX(1.5 * room_radius, 1.0);

	/* the room is as loud everywhere in it, and fades beyond */
	if (far > 1.0)
		back -= SPREAD_DB * log10(far);
	return 10.0 * log10(pow(10.0, straight / 10.0) + pow(10.0, back / 10.0));
}

/* ── what it does to ears ────────────────────────────────────────────── */

/**
 * craft_hearing_table_expose:
 * @self: a table
 * @ears: (inout): somebody's ears
 * @level: decibels that reach them, less what is worn
 * @scale: how much the world makes of it (server.gameplay.tinnitus), 0: nothing
 *
 * Returns: whether they ring longer than before
 */
gboolean
craft_hearing_table_expose(
	CraftHearingTable *self,
	CraftEars         *ears,
	gdouble            level,
	gdouble            scale
){
	gdouble dose;
	gdouble rings;
	gdouble own;
	gdouble had;

	g_return_val_if_fail(CRAFT_IS_HEARING_TABLE(self), FALSE);
	g_return_val_if_fail(ears != NULL, FALSE);
	if (!isfinite(level) || !isfinite(scale) || scale <= 0.0)
		return FALSE;
	dose = pow(10.0, (MIN(level, 220.0) - self->reference) / 10.0);
	ears->dose = MIN(ears->dose + dose, 1.0e9);
	if (ears->dose <= self->threshold)
		return FALSE;
	/* what all of it lately is worth, or what still rings, whichever is longer;
	 * and a part of what this one is worth by itself on top */
	rings = self->ring * pow(log2(ears->dose / self->threshold), 1.5) * scale;
	own = self->ring * pow(log2(1.0 + dose / self->threshold), 1.5) * scale;
	had = ears->ringing;
	ears->ringing = MIN(MAX(had, rings) + (had > 0.0 ? self->pile * own : 0.0), self->longest);
	return ears->ringing > had + 0.01;
}

/**
 * craft_hearing_table_recover:
 * @self: a table
 * @ears: (inout): somebody's ears
 * @seconds: that went by
 */
void
craft_hearing_table_recover(
	CraftHearingTable *self,
	CraftEars         *ears,
	gdouble            seconds
){
	g_return_if_fail(CRAFT_IS_HEARING_TABLE(self));
	g_return_if_fail(ears != NULL);
	if (!isfinite(seconds) || seconds <= 0.0)
		return;
	ears->dose *= pow(0.5, seconds / self->fade);
	if (ears->dose < 1.0e-4)
		ears->dose = 0.0;
	/* (also what was saved when they rang for half an hour, 0.127) */
	ears->ringing = CLAMP(ears->ringing - seconds, 0.0, self->longest);
}

/**
 * craft_hearing_ring_strength:
 * @ringing: seconds until ears stop ringing
 *
 * How loud they ring: it wanes slowly, and goes out softly.
 *
 * Returns: 0 to 1
 */
gdouble
craft_hearing_ring_strength(
	gdouble ringing
){
	return (isfinite(ringing) && ringing > 0.0) ? 1.0 - exp(-ringing / 32.0) : 0.0;
}

/**
 * craft_hearing_ring_muffle:
 * @ringing: seconds until ears stop ringing
 *
 * Returns: decibels everything else is duller meanwhile, up to 34
 */
gdouble
craft_hearing_ring_muffle(
	gdouble ringing
){
	return (isfinite(ringing) && ringing > 0.0) ? 34.0 * (1.0 - exp(-ringing / 56.0)) : 0.0;
}
