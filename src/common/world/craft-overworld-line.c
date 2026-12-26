/* craft-overworld-line.c - the endless railway of the `mainline` kind (0.75)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A `mainline` world is a `city2` world with a railway that never ends.
 * This file is the last part of the overworld generator and is active
 * when a city recipe has an OwLine (data/worldgen/mainline.yaml).
 * docs/world/mainline.org has the long version; in short:
 *
 *   rows      every `rows`-th row of cells has a line running east-west.
 *             In each cell it is straight and level for 256 blocks either
 *             side of the cell's middle (that is where the stops are) and
 *             between two cells it is two arcs and one even grade.
 *   heights   a cell's line follows the land at its middle, held to at
 *             most `rise` blocks from one cell to the next: the midway of
 *             the land's upper and lower envelopes, both of which climb no
 *             faster than that.
 *   ends      `length` cells out, a line turns round in a half circle and
 *             comes back as the next one: one railway, without an end.
 *   ground    graded near the bed's height, a tunnel where the land is
 *             well above it, a viaduct where it is well below or water.
 *   stops     a settlement of the row has the line through it, in a gap
 *             between two of its streets, with a station.  Any other cell
 *             gets a site: a small drawing in mainline.yaml (LineOp).
 *   tracks    a site's sidings and spurs leave the line by points.
 *
 * Everything is a pure function of the recipe, the seed and the place.
 * The server lays real track from line_pieces(), the same geometry the
 * beds are drawn from.
 */

#include "craft-overworld-city-private.h"

#include <math.h>
#include <string.h>

#define LINE_STRAIGHT   (256)     /* the line is straight this far either side of a cell's middle */
#define LINE_BLEND      (18)      /* a cutting's or bank's slope */
#define LINE_BED        (3)       /* the bed's half width, the walls beside it included */
#define LINE_CUT        (9)       /* land higher than this over the bed: a tunnel */
#define LINE_FILL       (5)       /* land lower than this under it: a viaduct */
#define LINE_CLEAR      (7)       /* open blocks over the bed */
#define SITE_BLEND      (22)
#define MAX_OPS         (96)
#define MAX_TRACKS      (6)
#define MAX_STOCK       (4)
#define MAX_KINDS       (6)
#define MAX_ZONES       (16)
#define MAX_SITES       (64)
#define SITE_REACH      (190)     /* a site keeps this near the cell's middle */
#define PIECE           (64)

typedef enum
{
	OP_GROUND = 0,     /* the top block of an area */
	OP_FILL,
	OP_ROOM,           /* walls, a floor, a roof */
	OP_BUILDING,       /* one of the city's blueprints */
	OP_SCATTER,
	OP_PUT,            /* one block, or a row of them */
	OP_DOOR,           /* two high */
	OP_MOUND,          /* a hill */
	OP_PILE,           /* a heap */
	OP_CAR,            /* a wrecked road car */
	OP_N
} LineOpKind;

static const gchar *const op_names[OP_N] = {
	"ground", "fill", "room", "building", "scatter", "put", "door", "mound", "pile", "car"
};
static const guint op_numbers[OP_N] = { 4, 6, 6, 4, 5, 3, 3, 4, 5, 3 };

#define MAX_SPOTS (6)
#define MAX_LOCKS (6)

typedef struct
{
	guint8   kind;
	gboolean after;       /* drawn once the tracks are (what blocks them) */
	gint     a[6];
	guint16  block;
	guint16  floor;       /* a room's; a mound's top */
	guint16  roof;
	gint     height;
	gfloat   chance;
	guint8   loot;
	gint     fx, fz;      /* the way it looks */
	gint     step[3];
	gint     n;
	gint     blueprint;
	gint     when;        /* (0.76) only with this one of the site's locks; -1: always */
	gint     spots[MAX_SPOTS][3];  /* (0.76) a put stands at one of these, by the seed */
	guint    n_spots;
	gint     since;       /* (0.97) only on lines from this version of the kind: 2 is mainline2 */
	gint     until;       /* and up to this one */
} LineOp;

/* a track of a site: leaves the line at @from, runs @at beside it, comes back at @to */
typedef struct
{
	gint     from;
	gint     to;
	gint     at;
	gboolean west;        /* joined to the line at its west end */
	gboolean east;
	gboolean blocked;
	gint     gap[2];      /* what is in its way, along the line */
} LineTrack;

/* rolling stock standing on a site's track (craft-train-sites.c puts it there) */
#define MAX_STOCK_KINDS (6)

typedef struct
{
	gint     x;
	gint     at;
	gchar   *kinds[MAX_STOCK_KINDS];   /* (owned) */
	guint    n_kinds;
} LineStock;

typedef struct
{
	gchar     *name;
	gchar     *label;
	gfloat     weight;
	gint       zone[2];
	gint       area[4];
	gboolean   hidden;
	gboolean   station;   /* stands in settlements only */
	gboolean   sea;       /* may stand on made ground out in the water */
	gboolean   blocked;   /* the line itself is */
	gint       gap[2];
	gint       board[3];
	gboolean   has_board;
	LineOp     ops[MAX_OPS];
	guint      n_ops;
	LineTrack  tracks[MAX_TRACKS];
	guint      n_tracks;
	LineStock  stock[MAX_STOCK];
	guint      n_stock;
	gchar     *locks[MAX_LOCKS];   /* (owned) what keeps its stock in: the seed picks one (0.76) */
	guint      n_locks;
	gint       door[6];            /* what goes once it is solved */
	gint       guard[6];           /* what cannot be dug till then */
	gboolean   has_guard;
	guint      power;              /* 1: a generator comes first, 2: and the breakers in order */
} LineSite;

typedef struct
{
	gint    from;         /* cells from the start */
	gdouble loot;
	gdouble danger;
} LineZone;

struct _OwLine
{
	gint      rows;
	gint      length;
	gint      rise;
	gfloat    chance[CITY_N_CLASSES];
	LineSite  sites[MAX_SITES];
	guint     n_sites;
	gint      station;    /* the settlements' site */
	gint      first;      /* the site of the first cell east of the start, -1: any */
	LineZone  zones[MAX_ZONES];
	guint     n_zones;
};

/* ========================================================================
 * the recipe
 * ======================================================================== */

static gint
int_or(
	YamlMapping *m,
	const gchar *key,
	gint         fallback,
	gint         lo,
	gint         hi
){
	return yaml_mapping_has_member(m, key) ? CLAMP((gint)yaml_mapping_get_int_member(m, key), lo, hi) : fallback;
}

static gdouble
double_or(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback,
	gdouble      lo,
	gdouble      hi
){
	gdouble v = yaml_mapping_has_member(m, key) ? yaml_mapping_get_double_member(m, key) : fallback;

	return isfinite(v) ? CLAMP(v, lo, hi) : fallback;
}

static gboolean
bool_or(
	YamlMapping *m,
	const gchar *key,
	gboolean     fallback
){
	return yaml_mapping_has_member(m, key) ? yaml_mapping_get_boolean_member(m, key) : fallback;
}

/* exactly @n whole numbers */
static gboolean
numbers(
	YamlMapping *m,
	const gchar *key,
	gint        *out,
	guint        n
){
	YamlSequence *s = yaml_mapping_has_member(m, key) ? yaml_mapping_get_sequence_member(m, key) : NULL;
	guint i;

	if (s == NULL || yaml_sequence_get_length(s) != n)
		return FALSE;
	for (i = 0; i < n; i++)
		out[i] = CLAMP((gint)yaml_sequence_get_int_element(s, i), -512, 512);
	return TRUE;
}

static void
order(
	gint *a,
	gint *b
){
	if (*a > *b)
	{
		gint t = *a;

		*a = *b;
		*b = t;
	}
}

/* a named block, or FALSE with @error */
static gboolean
block_member(
	OwCity       *city,
	YamlMapping  *m,
	const gchar  *key,
	guint16      *out,
	const gchar  *site,
	GError      **error
){
	const gchar *name;

	if (!yaml_mapping_has_member(m, key))
		return TRUE;
	name = yaml_mapping_get_string_member(m, key);
	if (g_strcmp0(name, "air") == 0)
	{
		*out = LRG_VOXEL_AIR;
		return TRUE;
	}
	*out = (name != NULL) ? lrg_voxel_block_registry_lookup(city->registry, name) : LRG_VOXEL_AIR;
	if (*out != LRG_VOXEL_AIR)
		return TRUE;
	g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "site %s: no block called %s", site, (name != NULL) ? name : "(none)");
	return FALSE;
}

static gboolean
load_op(
	OwCity       *city,
	YamlMapping  *m,
	LineSite     *site,
	gboolean      after,
	GError      **error
){
	LineOp *op;
	const gchar *text;
	guint i;

	if (site->n_ops >= MAX_OPS)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "site %s: more than %d drawing steps", site->name, MAX_OPS);
		return FALSE;
	}
	op = &site->ops[site->n_ops];
	memset(op, 0, sizeof *op);
	for (i = 0; i < OP_N; i++)
		if (yaml_mapping_has_member(m, op_names[i]))
			break;
	if (i == OP_N || !numbers(m, op_names[i], op->a, op_numbers[i]))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "site %s: step %u is not one of the drawing steps with its numbers",
		            site->name, site->n_ops + 1);
		return FALSE;
	}
	op->kind = (guint8)i;
	op->after = after;
	/* 1. corners in order, whichever way they were written */
	if (i == OP_FILL || i == OP_ROOM)
	{
		order(&op->a[0], &op->a[3]);
		order(&op->a[1], &op->a[4]);
		order(&op->a[2], &op->a[5]);
	}
	else if (i == OP_GROUND || i == OP_BUILDING || i == OP_MOUND)
	{
		order(&op->a[0], &op->a[2]);
		order(&op->a[1], &op->a[3]);
	}
	else if (i == OP_SCATTER || i == OP_PILE)
	{
		order(&op->a[0], &op->a[3]);
		order(&op->a[2], &op->a[4]);
	}
	/* 2. what it is made of */
	op->floor = LRG_VOXEL_AIR;
	op->roof = LRG_VOXEL_AIR;
	if (!block_member(city, m, "block", &op->block, site->name, error) ||
	    !block_member(city, m, "floor", &op->floor, site->name, error) ||
	    !block_member(city, m, "top", &op->floor, site->name, error) ||
	    !block_member(city, m, "roof", &op->roof, site->name, error))
		return FALSE;
	op->height = int_or(m, "height", 4, 1, 40);
	op->chance = (gfloat)double_or(m, "chance", 1.0, 0.0, 1.0);
	op->n = int_or(m, "n", 1, 1, 128);
	op->since = int_or(m, "since", 1, 1, 2);
	op->until = int_or(m, "until", 2, 1, 2);
	/* 2b. only with one of the locks; one of several places (0.76) */
	op->when = -1;
	if (yaml_mapping_has_member(m, "when"))
	{
		text = yaml_mapping_get_string_member(m, "when");
		for (i = 0; i < site->n_locks; i++)
			if (g_strcmp0(site->locks[i], text) == 0)
				op->when = (gint)i;
		if (op->when < 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "site %s: it has no lock called %s", site->name, (text != NULL) ? text : "(none)");
			return FALSE;
		}
	}
	if (op->kind == OP_PUT && yaml_mapping_has_member(m, "spots"))
	{
		YamlSequence *spots = yaml_mapping_get_sequence_member(m, "spots");

		for (i = 0; spots != NULL && i < yaml_sequence_get_length(spots) && op->n_spots < MAX_SPOTS; i++)
		{
			YamlSequence *q = yaml_sequence_get_sequence_element(spots, i);

			if (q == NULL || yaml_sequence_get_length(q) != 3)
				continue;
			op->spots[op->n_spots][0] = CLAMP((gint)yaml_sequence_get_int_element(q, 0), -SITE_REACH, SITE_REACH);
			op->spots[op->n_spots][1] = CLAMP((gint)yaml_sequence_get_int_element(q, 1), -40, 80);
			op->spots[op->n_spots++][2] = CLAMP((gint)yaml_sequence_get_int_element(q, 2), -SITE_REACH, SITE_REACH);
		}
	}
	numbers(m, "step", op->step, 3);
	text = yaml_mapping_has_member(m, "face") ? yaml_mapping_get_string_member(m, "face") : "north";
	op->fx = (g_strcmp0(text, "east") == 0) ? 1 : (g_strcmp0(text, "west") == 0) ? -1 : 0;
	op->fz = (g_strcmp0(text, "south") == 0) ? 1 : (op->fx == 0) ? -1 : 0;
	/* 3. a loot table, a building */
	if (yaml_mapping_has_member(m, "loot"))
	{
		text = yaml_mapping_get_string_member(m, "loot");
		op->loot = city_loot_index(text);
		if (op->loot == 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "site %s: no loot table called %s", site->name, (text != NULL) ? text : "(none)");
			return FALSE;
		}
	}
	if (op->kind == OP_BUILDING)
	{
		text = yaml_mapping_has_member(m, "name") ? yaml_mapping_get_string_member(m, "name") : NULL;
		op->blueprint = -1;
		for (i = 0; i < (city->n_own > 0 ? city->n_own : city->n_bp); i++)
			if (g_strcmp0(city->bp[i].name, text) == 0)
				op->blueprint = (gint)i;
		if (op->blueprint < 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "site %s: no building called %s", site->name, (text != NULL) ? text : "(none)");
			return FALSE;
		}
		/* nobody picks one that fits, as on a city's lots: it must, with a
		 * block to spare on each side */
		{
			const CityBlueprint *bp = &city->bp[op->blueprint];
			gint along = (op->fx != 0) ? op->a[3] - op->a[1] + 1 : op->a[2] - op->a[0] + 1;
			gint back = (op->fx != 0) ? op->a[2] - op->a[0] + 1 : op->a[3] - op->a[1] + 1;

			if (along < bp->min_w + 2 || back < bp->min_d + 2)
			{
				/* a world that is there opens all the same, without it */
				if (city->from_world)
				{
					g_message("librecraft: site %s: %s does not fit there any more: left out", site->name, text);
					return TRUE;
				}
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "site %s: the building %s needs %d blocks along its front and %d back, not %d and %d",
				            site->name, text, bp->min_w + 2, bp->min_d + 2, along, back);
				return FALSE;
			}
		}
	}
	site->n_ops++;
	return TRUE;
}

/* a siding or spur; it must meet the line where two of its pieces do */
static gboolean
load_track(
	YamlMapping  *m,
	LineSite     *site,
	GError      **error
){
	LineTrack *t = &site->tracks[site->n_tracks];
	const gchar *join = yaml_mapping_has_member(m, "join") ? yaml_mapping_get_string_member(m, "join") : "both";
	gint lead;

	memset(t, 0, sizeof *t);
	t->from = int_or(m, "from", -128, -LINE_STRAIGHT, LINE_STRAIGHT);
	t->to = int_or(m, "to", 128, -LINE_STRAIGHT, LINE_STRAIGHT);
	t->at = int_or(m, "at", 8, -48, 64);
	t->west = g_strcmp0(join, "both") == 0 || g_strcmp0(join, "west") == 0;
	t->east = g_strcmp0(join, "both") == 0 || g_strcmp0(join, "east") == 0;
	t->blocked = numbers(m, "gap", t->gap, 2);
	lead = craft_overworld_line_lead(t->at);
	if (site->n_tracks >= MAX_TRACKS - 1 || (!t->west && !t->east) || ABS(t->at) < 6 ||
	    (t->west && t->from % PIECE != 0) || (t->east && t->to % PIECE != 0) ||
	    t->to - t->from < (t->west ? lead : 0) + (t->east ? lead : 0) + 8 ||
	    /* what blocks it is on its straight part, clear of the line */
	    (t->blocked && (t->gap[0] > t->gap[1] || (t->west && t->gap[0] < t->from + lead) || (t->east && t->gap[1] > t->to - lead))))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "site %s: track %u does not fit (it joins at a multiple of %d, needs %d blocks to come over, and may only be blocked past them)",
		            site->name, site->n_tracks + 1, PIECE, lead);
		return FALSE;
	}
	site->n_tracks++;
	return TRUE;
}

static gboolean
load_site(
	OwCity       *city,
	OwLine       *line,
	YamlMapping  *m,
	GError      **error
){
	LineSite *s = &line->sites[line->n_sites];
	const gchar *name = yaml_mapping_has_member(m, "name") ? yaml_mapping_get_string_member(m, "name") : NULL;
	YamlSequence *seq;
	guint i;
	guint k;

	s->name = g_strdup((name != NULL) ? name : "site");
	line->n_sites++;
	s->label = g_strdup(yaml_mapping_has_member(m, "label") ? yaml_mapping_get_string_member(m, "label") : NULL);
	if (s->label == NULL)
		s->label = g_strdup(s->name);
	s->weight = (gfloat)double_or(m, "weight", 1.0, 0.0, 1000.0);
	s->zone[1] = MAX_ZONES;
	numbers(m, "zones", s->zone, 2);
	s->hidden = bool_or(m, "hidden", FALSE);
	s->station = bool_or(m, "station", FALSE);
	s->sea = bool_or(m, "sea", FALSE);
	s->blocked = numbers(m, "gap", s->gap, 2);
	s->has_board = numbers(m, "board", s->board, 3);
	if (!numbers(m, "area", s->area, 4) || s->area[0] >= s->area[2] || s->area[1] >= s->area[3] ||
	    s->area[0] < -SITE_REACH || s->area[2] > SITE_REACH || s->area[1] < -24 || s->area[3] > 110)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "site %s: `area` must be [x0, z0, x1, z1] within %d blocks along the line and -24 to 110 beside it",
		            s->name, SITE_REACH);
		return FALSE;
	}
	seq = yaml_mapping_has_member(m, "tracks") ? yaml_mapping_get_sequence_member(m, "tracks") : NULL;
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq); i++)
		if (yaml_sequence_get_mapping_element(seq, i) == NULL || !load_track(yaml_sequence_get_mapping_element(seq, i), s, error))
		{
			if (error != NULL && *error == NULL)
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "site %s: a track is not a mapping", s->name);
			return FALSE;
		}
	seq = yaml_mapping_has_member(m, "stock") ? yaml_mapping_get_sequence_member(m, "stock") : NULL;
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && s->n_stock < MAX_STOCK; i++)
	{
		YamlMapping *q = yaml_sequence_get_mapping_element(seq, i);

		if (q == NULL)
			continue;
		s->stock[s->n_stock].x = int_or(q, "x", 0, -LINE_STRAIGHT, LINE_STRAIGHT);
		s->stock[s->n_stock].at = int_or(q, "at", 8, -48, 64);
		{
			YamlSequence *names = yaml_mapping_has_member(q, "kinds") ? yaml_mapping_get_sequence_member(q, "kinds") : NULL;
			LineStock *st = &s->stock[s->n_stock++];
			guint n;

			for (n = 0; names != NULL && n < yaml_sequence_get_length(names) && st->n_kinds < MAX_STOCK_KINDS; n++)
				if (yaml_sequence_get_string_element(names, n) != NULL)
					st->kinds[st->n_kinds++] = g_strdup(yaml_sequence_get_string_element(names, n));
		}
	}
	/* what keeps the stock in (0.76): before the steps, which may name a lock */
	if (yaml_mapping_has_member(m, "lock"))
	{
		YamlMapping *l = yaml_mapping_get_mapping_member(m, "lock");
		YamlSequence *names = (l != NULL && yaml_mapping_has_member(l, "kinds")) ? yaml_mapping_get_sequence_member(l, "kinds") : NULL;

		for (i = 0; names != NULL && i < yaml_sequence_get_length(names) && s->n_locks < MAX_LOCKS; i++)
			if (yaml_sequence_get_string_element(names, i) != NULL)
				s->locks[s->n_locks++] = g_strdup(yaml_sequence_get_string_element(names, i));
		if (s->n_locks == 0 || !numbers(l, "door", s->door, 6))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "site %s: a lock needs its kinds and its door's six numbers", s->name);
			return FALSE;
		}
		order(&s->door[0], &s->door[3]);
		order(&s->door[1], &s->door[4]);
		order(&s->door[2], &s->door[5]);
		s->has_guard = numbers(l, "guard", s->guard, 6);
		order(&s->guard[0], &s->guard[3]);
		order(&s->guard[1], &s->guard[4]);
		order(&s->guard[2], &s->guard[5]);
		s->power = (guint)int_or(l, "power", 0, 0, 2);
	}
	for (k = 0; k < 2; k++)
	{
		const gchar *key = (k == 0) ? "draw" : "after";

		seq = yaml_mapping_has_member(m, key) ? yaml_mapping_get_sequence_member(m, key) : NULL;
		for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq); i++)
		{
			YamlMapping *q = yaml_sequence_get_mapping_element(seq, i);

			if (q == NULL)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "site %s: step %u is not a mapping", s->name, i + 1);
				return FALSE;
			}
			if (!load_op(city, q, s, k == 1, error))
				return FALSE;
		}
	}
	return TRUE;
}

static void
site_clear(
	LineSite *s
){
	guint k;
	guint n;

	g_free(s->name);
	g_free(s->label);
	for (k = 0; k < s->n_locks; k++)
		g_free(s->locks[k]);
	for (k = 0; k < s->n_stock; k++)
		for (n = 0; n < s->stock[k].n_kinds; n++)
			g_free(s->stock[k].kinds[n]);
	memset(s, 0, sizeof *s);
}

/*
 * craft_overworld_line_add_file:
 * @city: a recipe with its line
 * @path: one place along the line, as a `sites:` entry of
 *   data/worldgen/mainline.yaml
 * @error: return location for a #GError
 *
 * Adds a mod's place (0.81).  Before the recipe makes anything.
 *
 * Returns: whether it was added
 */
gboolean
craft_overworld_line_add_file(
	OwCity       *city,
	const gchar  *path,
	GError      **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	OwLine *line = city->line;
	YamlNode *root;
	YamlMapping *m;
	LineSite *s;
	guint i;

	if (line->n_sites >= MAX_SITES)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: there are %d places along the line already", path, MAX_SITES);
		return FALSE;
	}
	if (!yaml_parser_load_from_file(parser, path, error))
	{
		g_prefix_error(error, "%s: ", path);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	m = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (m == NULL || !yaml_mapping_has_member(m, "name"))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: not a place with a name", path);
		return FALSE;
	}
	s = &line->sites[line->n_sites];
	if (!load_site(city, line, m, error))
	{
		g_prefix_error(error, "%s: ", path);
		site_clear(s);
		line->n_sites--;
		return FALSE;
	}
	for (i = 0; i + 1 < line->n_sites; i++)
		if (strcmp(line->sites[i].name, s->name) == 0)
			break;
	if ((i + 1 < line->n_sites && !city->from_world) || s->station)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, s->station ? "%s: %s: the settlements' station is the game's own"
		                                                              : "%s: there is a place called %s already", path, s->name);
		site_clear(s);
		line->n_sites--;
		return FALSE;
	}
	return TRUE;
}

void
craft_overworld_line_free(
	OwLine *line
){
	guint i;

	if (line == NULL)
		return;
	for (i = 0; i < line->n_sites; i++)
		site_clear(&line->sites[i]);
	g_free(line);
}

/*
 * craft_overworld_line_load:
 * @city: the city recipe the line runs through (its blueprints loaded)
 * @path: data/worldgen/mainline.yaml
 * @error: return location for a #GError
 *
 * Gives @city an endless railway.  A site that names a block, a loot
 * table or a building that does not exist is an error, not a gap.
 *
 * Returns: %FALSE with @error when the recipe is broken
 */
gboolean
craft_overworld_line_load(
	OwCity       *city,
	const gchar  *path,
	GError      **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlNode *root;
	YamlMapping *top;
	YamlMapping *m;
	YamlSequence *seq;
	OwLine *line;
	const gchar *first;
	guint i;

	if (!yaml_parser_load_from_file(parser, path, error))
		return FALSE;
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: not a mapping", path);
		return FALSE;
	}
	top = yaml_node_get_mapping(root);
	line = g_new0(OwLine, 1);
	city->line = line;
	line->rows = int_or(top, "rows", 4, 2, 64);
	line->length = int_or(top, "length", 960, 4, 1000);
	line->rise = int_or(top, "rise", 14, 1, 18);
	line->station = -1;
	line->first = -1;

	/* 1. what the cells of a line are, more often than elsewhere */
	m = yaml_mapping_has_member(top, "classes") ? yaml_mapping_get_mapping_member(top, "classes") : NULL;
	if (m != NULL)
	{
		line->chance[CITY_VILLAGE] = (gfloat)double_or(m, "village", 0.2, 0.0, 1.0);
		line->chance[CITY_TOWN] = (gfloat)double_or(m, "town", 0.2, 0.0, 1.0);
		line->chance[CITY_METRO] = (gfloat)double_or(m, "metro", 0.1, 0.0, 1.0);
	}

	/* 2. zones, nearest first */
	seq = yaml_mapping_has_member(top, "zones") ? yaml_mapping_get_sequence_member(top, "zones") : NULL;
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && line->n_zones < MAX_ZONES; i++)
	{
		LineZone *z = &line->zones[line->n_zones];

		m = yaml_sequence_get_mapping_element(seq, i);
		if (m == NULL)
			continue;
		z->from = int_or(m, "from", 0, 0, 100000);
		z->loot = double_or(m, "loot", 1.0, 0.1, 10.0);
		z->danger = double_or(m, "danger", 1.0, 0.0, 10.0);
		if (line->n_zones > 0 && z->from <= line->zones[line->n_zones - 1].from)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: zones must start further and further out", path);
			return FALSE;
		}
		line->n_zones++;
	}

	/* 3. sites */
	seq = yaml_mapping_has_member(top, "sites") ? yaml_mapping_get_sequence_member(top, "sites") : NULL;
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && line->n_sites < MAX_SITES; i++)
	{
		m = yaml_sequence_get_mapping_element(seq, i);
		if (m == NULL)
			continue;
		if (!load_site(city, line, m, error))
			return FALSE;
	}
	first = yaml_mapping_has_member(top, "first") ? yaml_mapping_get_string_member(top, "first") : NULL;
	for (i = 0; i < line->n_sites; i++)
	{
		if (line->sites[i].station && line->station < 0)
			line->station = (gint)i;
		if (first != NULL && strcmp(line->sites[i].name, first) == 0)
			line->first = (gint)i;
	}
	if (line->n_sites == 0 || (first != NULL && line->first < 0))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: no sites, or `first` names none of them", path);
		return FALSE;
	}
	return TRUE;
}

/* ========================================================================
 * where the line is
 * ======================================================================== */

/* how many blocks along the line a siding @at beside it needs to come over */
gint
craft_overworld_line_lead(
	gint at
){
	return (ABS(at) <= 10) ? 48 : (ABS(at) <= 20) ? 80 : 124;
}

/*
 * offset_at:
 *
 * An S of two equal arcs, from heading along the line to heading along it
 * again, @span blocks on and @over to the side: how far over it is @u
 * blocks along.  @s, if wanted, is the distance run by then, @half the
 * length of one arc and @slope the heading there.
 */
static gdouble
offset_at(
	gdouble  span,
	gdouble  over,
	gdouble  u,
	gdouble *s,
	gdouble *half,
	gdouble *slope
){
	gdouble sign = (over < 0.0) ? -1.0 : 1.0;
	gdouble d = fabs(over);
	gdouble turn;
	gdouble r;
	gdouble a;
	gdouble v;

	u = CLAMP(u, 0.0, span);
	if (d < 1e-6)
	{
		if (s != NULL)
			*s = u;
		if (half != NULL)
			*half = span * 0.5;
		if (slope != NULL)
			*slope = 0.0;
		return 0.0;
	}
	turn = 2.0 * atan2(d, span);
	r = span * 0.5 / sin(turn);
	a = asin(MIN(1.0, ((u <= span * 0.5) ? u : span - u) / r));
	v = r * (1.0 - cos(a));
	if (half != NULL)
		*half = r * turn;
	if (s != NULL)
		*s = (u <= span * 0.5) ? r * a : r * (2.0 * turn - a);
	if (slope != NULL)
		*slope = sign * a;
	return sign * ((u <= span * 0.5) ? v : d - v);
}

/* the height of the line in cell @ci: see the head of this file */
static gint
line_height(
	CraftOverworld *ow,
	gint            ci,
	gint            cj
){
	const OwLine *line = ow->city->line;
	gint C = ow->city->cell;
	gint lo = ow->sea + 4;
	gint hi = ow->sea + 44;
	gint end = ow->sea + 12;
	gint reach = (hi - lo) / line->rise + 1;
	gint low = G_MAXINT;
	gint high = G_MININT;
	gint k;
	gint y;
	gint left = line->length - ABS(ci);

	for (k = -reach; k <= reach; k++)
	{
		gint n = CLAMP(craft_overworld_natural_height(ow, (ci + k) * C, cj * C), lo, hi);

		low = MIN(low, n + ABS(k) * line->rise);
		high = MAX(high, n - ABS(k) * line->rise);
	}
	y = ow_floor_div(low + high, 2);
	/* the ends are all at one height: a line turns there and becomes the next */
	return CLAMP(y, end - left * line->rise, end + left * line->rise);
}

gboolean
craft_overworld_line_row(
	const OwCity *city,
	gint          cj
){
	return city->line != NULL && ow_floor_div(cj, city->line->rows) * city->line->rows == cj;
}

guint
craft_overworld_line_zone(
	const OwCity *city,
	gint          ci
){
	const OwLine *line = city->line;
	guint z = 0;
	guint i;

	for (i = 0; line != NULL && i < line->n_zones; i++)
		if (ABS(ci) >= line->zones[i].from)
			z = i;
	return z;
}

/* a place on a street-free strip of a settlement for the line, south of its avenue */
static gint
gap_in(
	const TownPlan *p
){
	gint j;

	for (j = 0; j < p->nz; j++)
		if (p->z[j] == 0)
			return MAX(18, (p->z[j + 1] + p->z[j]) / 2 - 4);
	return 20;
}

/* (0.97) of every so many cells of a mainline2 one hides a car or an engine.
 * By weight alone the second was 1 to 21 cells on, up to a quarter of an hour
 * at full speed; now there is one in each stretch, and a few strays besides */
#define FIND_EVERY  (5)
#define STRAY_FINDS (0.3f)

static gboolean
find_here(
	CraftOverworld *ow,
	const CityCell *cell
){
	gint n = ABS(cell->ci) - 2;   /* past the start and the first find */
	gint stretch = n / FIND_EVERY;

	return ow->city->climbs && n >= 0 && ABS(cell->ci) < ow->city->line->length - 1 &&
	       (guint)(n % FIND_EVERY) == ow_hash(cell->ci < 0 ? -1 - stretch : stretch, 0xf14d, cell->cj, ow->seed ^ 0xf14d0u) % FIND_EVERY;
}

/*
 * craft_overworld_line_cell:
 *
 * Settles a cell of a line's row: its class (before its streets are
 * planned).
 */
void
craft_overworld_line_class(
	CraftOverworld *ow,
	CityCell       *cell
){
	const OwLine *line = ow->city->line;
	gfloat u = ow_unit(cell->hash);
	gfloat acc = 0.0f;
	gint i;

	cell->line = ABS(cell->ci) <= line->length;
	cell->site = -1;
	cell->cls = cell->line ? CITY_RURAL : CITY_WILD;
	if (ABS(cell->ci) >= line->length)
	{
		cell->cls = CITY_WILD;
		return;
	}
	for (i = CITY_METRO; i >= CITY_VILLAGE; i--)
	{
		acc += line->chance[i];
		if (u < acc)
		{
			cell->cls = (CityClass)i;
			break;
		}
	}
	/* a town to start in, and next door the first thing to find */
	if (cell->ci == 0)
		cell->cls = CITY_TOWN;
	else if ((cell->ci == 1 && line->first >= 0) || find_here(ow, cell))
		cell->cls = CITY_RURAL;
}

/*
 * craft_overworld_line_place:
 *
 * Settles where in the cell the line is, and what stands beside it
 * (after its streets are planned: the line finds a gap between them).
 */
void
craft_overworld_line_place(
	CraftOverworld *ow,
	CityCell       *cell
){
	const OwLine *line = ow->city->line;
	guint32 h = ow_hash(cell->ci, 0x11e, cell->cj, ow->seed ^ 0x11e0u);
	gint room = (cell->cls == CITY_RURAL) ? 90 : 30;
	gint natural;
	gboolean sea = FALSE;

	cell->cx = cell->ci * ow->city->cell;
	cell->cz = cell->cj * ow->city->cell;
	if (cell->cls != CITY_WILD && cell->ci != 0)
		cell->cz += (gint)(h % (guint)(2 * room + 1)) - room;
	/* deep water: no town, but a stop on made ground */
	natural = craft_overworld_natural_height(ow, cell->cx, cell->cz);
	if (cell->cls != CITY_WILD && cell->ci != 0 && natural < ow->sea - 4)
	{
		cell->cls = CITY_RURAL;
		cell->plan = NULL;
		sea = TRUE;
	}
	cell->line_y = line_height(ow, cell->ci, cell->cj);
	cell->line_z = cell->cz + ((cell->plan != NULL) ? gap_in(cell->plan) : (cell->cls == CITY_RURAL) ? 56 : 0);
	if (cell->cls == CITY_WILD)
		return;
	if (cell->cls != CITY_RURAL)
	{
		cell->site = line->station;
		return;
	}

	/* a site by weight, among those of this stretch */
	if (cell->ci == 1 && line->first >= 0)
	{
		cell->site = line->first;
		return;
	}
	{
		gint zone = (gint)craft_overworld_line_zone(ow->city, cell->ci);
		gfloat weight[MAX_SITES];
		gfloat total = 0.0f;
		gfloat pick;
		gint find = find_here(ow, cell) ? 1 : 0;
		guint i;

		/* where there is to be something to find, only what hides it; if
		 * nothing of the kind stands here (out at sea), anything */
		for (; find >= 0 && total <= 0.0f; find--)
			for (i = 0; i < line->n_sites; i++)
			{
				const LineSite *site = &line->sites[i];

				weight[i] = 0.0f;
				if (site->station || zone < site->zone[0] || zone > site->zone[1] || (sea && !site->sea) || (find == 1 && !site->hidden))
					continue;
				weight[i] = site->weight * ((ow->city->climbs && site->hidden && find == 0) ? STRAY_FINDS : 1.0f);
				total += weight[i];
			}
		pick = ow_unit(ow_hash(cell->ci, 0x517e, cell->cj, ow->seed ^ 0x517e0u)) * total;
		for (i = 0; i < line->n_sites; i++)
		{
			if (weight[i] <= 0.0f)
				continue;
			cell->site = (gint)i;
			pick -= weight[i];
			if (pick < 0.0f)
				break;
		}
	}
}

/* the two lines that a turn at the end of row @cj joins, and its circle */
static gboolean
turn_at(
	CraftOverworld *ow,
	gint            x,
	gint            cj,
	gdouble        *cz,
	gdouble        *radius,
	gint           *north,
	gint           *y
){
	const OwLine *line = ow->city->line;
	gint C = ow->city->cell;
	gint n = ow_floor_div(cj, line->rows);
	gint end = line->length * C;

	if (ABS(x) < end)
		return FALSE;
	/* eastern turns join rows 0 and 1, 2 and 3; western ones 1 and 2, … */
	if (((n & 1) != 0) == (x > 0))
		n--;
	*north = n * line->rows;
	*cz = ((gdouble)*north + (gdouble)line->rows * 0.5) * C;
	*radius = (gdouble)line->rows * 0.5 * C;
	*y = ow->sea + 12;
	return TRUE;
}

/*
 * line_near:
 *
 * The main line near (@x, @z), if one: @off how far south of its middle
 * the block is, @bed its height there.
 */
static gboolean
line_near(
	CraftOverworld *ow,
	gint            x,
	gint            z,
	gdouble        *off,
	gint           *bed
){
	OwCity *city = ow->city;
	gint C = city->cell;
	gint ci = city_round_div(x, C);
	gint cj = city_round_div(z, C);
	CityCell a;
	CityCell b;
	gdouble dz;
	gdouble s;
	gdouble half;
	gdouble slope;
	gint u;
	gint span = C - 2 * LINE_STRAIGHT;

	/* 1. past the ends: the turns */
	if (ABS(x) >= city->line->length * C)
	{
		gdouble cz;
		gdouble r;
		gint north;
		gdouble dx = ABS(x) - city->line->length * C;

		if (!turn_at(ow, x, cj, &cz, &r, &north, bed))
			return FALSE;
		dz = (gdouble)z - cz;
		s = sqrt(dx * dx + dz * dz) - r;
		*off = (dz >= 0.0) ? s : -s;
		return TRUE;
	}
	if (!craft_overworld_line_row(city, cj))
		return FALSE;
	city_cell_info(ow, ci, cj, &a);
	u = x - a.cx;
	/* 2. straight through a stop */
	if (ABS(u) <= LINE_STRAIGHT)
	{
		*off = (gdouble)(z - a.line_z);
		*bed = a.line_y;
		return TRUE;
	}
	/* 3. two arcs on to the next */
	if (u < 0)
	{
		b = a;
		city_cell_info(ow, ci - 1, cj, &a);
		u = x - a.cx;
	}
	else
		city_cell_info(ow, ci + 1, cj, &b);
	dz = offset_at((gdouble)span, (gdouble)(b.line_z - a.line_z), (gdouble)(u - LINE_STRAIGHT), &s, &half, &slope);
	*off = ((gdouble)(z - a.line_z) - dz) * cos(slope);
	/* the whole block under the rails, as the track layer makes it: the rails'
	 * rise above it is filled with ballast by the client */
	*bed = a.line_y + (gint)floor((gdouble)(b.line_y - a.line_y) * s / (2.0 * half) + 1e-6);
	return TRUE;
}

/* the site of the cell at (@x, @z), with the place in it; NULL when there is none */
static const LineSite *
site_at(
	CraftOverworld *ow,
	gint            x,
	gint            z,
	CityCell       *cell,
	gint           *u,
	gint           *v
){
	OwCity *city = ow->city;
	gint cj = city_round_div(z, city->cell);

	if (!craft_overworld_line_row(city, cj))
		return NULL;
	city_cell_info(ow, city_round_div(x, city->cell), cj, cell);
	if (!cell->line || cell->site < 0)
		return NULL;
	*u = x - cell->cx;
	*v = z - cell->line_z;
	return &city->line->sites[cell->site];
}

/* how far beside the line @t runs @u blocks along; FALSE where it does not */
static gboolean
track_at(
	const LineTrack *t,
	gint             u,
	gdouble         *over,
	gdouble         *slope
){
	gint lead = craft_overworld_line_lead(t->at);

	*slope = 0.0;
	if (u < t->from || u > t->to)
		return FALSE;
	if (t->west && u < t->from + lead)
		*over = offset_at(lead, t->at, u - t->from, NULL, NULL, slope);
	else if (t->east && u > t->to - lead)
		*over = offset_at(lead, t->at, t->to - u, NULL, NULL, slope);
	else
		*over = t->at;
	return TRUE;
}

/* ========================================================================
 * what the rest of the generator asks
 * ======================================================================== */

/* the ground with the line's works: @h is what it would be without them */
gint
craft_overworld_line_height(
	CraftOverworld *ow,
	gint            x,
	gint            z,
	gint            natural,
	gint            h
){
	CityCell cell;
	const LineSite *site;
	gdouble off;
	gint bed;
	gint u;
	gint v;

	/* 1. a cutting or a bank, unless the land is far from the bed's height */
	if (line_near(ow, x, z, &off, &bed) && fabs(off) < LINE_BED + 3 + LINE_BLEND)
	{
		gint d = h - bed;

		if (d <= LINE_CUT && d >= -LINE_FILL && natural >= ow->sea)
		{
			gdouble e = fabs(off) - (LINE_BED + 3);

			h = (e <= 0.0) ? bed : bed + (gint)lround((gdouble)d * city_smooth((gfloat)(e / LINE_BLEND)));
		}
	}
	/* 2. a site's ground is level (a settlement's is already) */
	site = site_at(ow, x, z, &cell, &u, &v);
	if (site != NULL && cell.cls == CITY_RURAL)
	{
		gint ex = MAX(MAX(site->area[0] - u, u - site->area[2]), 0);
		gint ez = MAX(MAX(site->area[1] - v, v - site->area[3]), 0);
		gint e = MAX(ex, ez);

		if (e < SITE_BLEND)
			h = cell.line_y + (gint)lround((gdouble)(h - cell.line_y) * city_smooth((gfloat)e / SITE_BLEND));
	}
	return h;
}

/* whether the line or a site is within @margin of (@x, @z) */
gboolean
craft_overworld_line_claims(
	CraftOverworld *ow,
	gint            x,
	gint            z,
	gint            margin
){
	CityCell cell;
	const LineSite *site;
	gdouble off;
	gint bed;
	gint u;
	gint v;

	if (line_near(ow, x, z, &off, &bed) && fabs(off) <= LINE_BED + 1 + margin)
		return TRUE;
	site = site_at(ow, x, z, &cell, &u, &v);
	return site != NULL && cell.cls == CITY_RURAL && u >= site->area[0] - margin && u <= site->area[2] + margin &&
	       v >= site->area[1] - margin && v <= site->area[3] + margin;
}

/* a lot the line or its station needs: nothing is built on it */
gboolean
craft_overworld_line_takes(
	CraftOverworld *ow,
	const CityCell *cell,
	const CityLot  *lot
){
	const OwLine *line = ow->city->line;
	const LineSite *s;

	if (line == NULL || !cell->line)
		return FALSE;
	s = (cell->site >= 0) ? &line->sites[cell->site] : NULL;
	if (lot->z1 >= cell->line_z - 6 && lot->z0 <= cell->line_z + 6)
		return TRUE;
	return s != NULL && lot->x1 >= cell->cx + s->area[0] - 1 && lot->x0 <= cell->cx + s->area[2] + 1 &&
	       lot->z1 >= cell->line_z + s->area[1] - 1 && lot->z0 <= cell->line_z + s->area[3] + 1;
}

/* the highest a cave may open under the line's works */
void
craft_overworld_line_roofs(
	CraftOverworld *ow,
	gint            x0,
	gint            z0,
	gint16         *roof
){
	gint lx;
	gint lz;

	for (lx = 0; lx < CRAFT_CHUNK_SIZE; lx++)
		for (lz = 0; lz < CRAFT_CHUNK_SIZE; lz++)
		{
			gint16 *r = &roof[lx * CRAFT_CHUNK_SIZE + lz];
			CityCell cell;
			const LineSite *site;
			gdouble off;
			gint bed;
			gint u;
			gint v;

			if (line_near(ow, x0 + lx, z0 + lz, &off, &bed) && fabs(off) <= LINE_BED + 3)
				*r = (gint16)MIN((gint)*r, bed - 6);
			site = site_at(ow, x0 + lx, z0 + lz, &cell, &u, &v);
			if (site != NULL && u >= site->area[0] && u <= site->area[2] && v >= site->area[1] && v <= site->area[3])
				*r = (gint16)MIN((gint)*r, cell.line_y - 10);
		}
}

/* ========================================================================
 * drawing
 * ======================================================================== */

/* one site being drawn into one chunk */
typedef struct
{
	OwChunk        *c;
	OwCity         *city;
	const CityCell *cell;
	const LineSite *site;
	guint32         hash;
	gint            x0, y0, z0;    /* the world's (0, 0, 0) of the site: on its ground, in the line's middle */
} SiteDraw;

/* which of its locks a site has in this cell */
static guint
site_lock(
	const CraftOverworld *ow,
	gint                  ci,
	gint                  cj,
	const LineSite       *site
){
	return (site->n_locks > 1) ? ow_hash(ci, 0x10cc, cj, ow->seed ^ 0x10cc0u) % site->n_locks : 0;
}

static void
site_block(
	const SiteDraw *d,
	const LineOp   *op,
	gint            x,
	gint            y,
	gint            z,
	guint16         id
){
	guint16 state = city_faced(d->city, id, op->fx, op->fz, op->loot);

	if (state != 0)
		ow_set_state(d->c, d->x0 + x, d->y0 + y, d->z0 + z, id, state);
	else
		ow_set(d->c, d->x0 + x, d->y0 + y, d->z0 + z, id);
}

/* clips [*a, *b] (a site's numbers) to the chunk along one axis */
static gboolean
clip(
	gint *a,
	gint *b,
	gint  origin,
	gint  chunk
){
	*a = MAX(*a, chunk - origin);
	*b = MIN(*b, chunk + CRAFT_CHUNK_SIZE - 1 - origin);
	return *a <= *b;
}

static void
draw_op(
	const SiteDraw *d,
	const LineOp   *op,
	guint           number
){
	OwChunk *c = d->c;
	gint x;
	gint y;
	gint z;
	gint x0 = op->a[0];
	gint x1 = op->a[2];
	gint z0 = op->a[1];
	gint z1 = op->a[3];
	guint32 salt = d->hash ^ (number * 0x9e3779b9u);

	switch (op->kind)
	{
	case OP_GROUND:
		if (!clip(&x0, &x1, d->x0, c->x0) || !clip(&z0, &z1, d->z0, c->z0))
			return;
		for (x = x0; x <= x1; x++)
			for (z = z0; z <= z1; z++)
				if (op->chance >= 1.0f || ow_unit(ow_hash(x, 1, z, salt)) < op->chance)
					ow_set(c, d->x0 + x, d->y0, d->z0 + z, op->block);
		return;
	case OP_FILL:
	case OP_ROOM:
		x1 = op->a[3];
		z0 = op->a[2];
		z1 = op->a[5];
		if (!clip(&x0, &x1, d->x0, c->x0) || !clip(&z0, &z1, d->z0, c->z0))
			return;
		for (x = x0; x <= x1; x++)
			for (z = z0; z <= z1; z++)
				for (y = op->a[1]; y <= op->a[4]; y++)
				{
					guint16 id = op->block;

					if (op->chance < 1.0f && ow_unit(ow_hash(x, y, z, salt)) >= op->chance)
						continue;
					if (op->kind == OP_ROOM)
					{
						gboolean wall = x == op->a[0] || x == op->a[3] || z == op->a[2] || z == op->a[5];

						if (y == op->a[1] && !wall)
							id = (op->floor != LRG_VOXEL_AIR) ? op->floor : op->block;
						else if (y == op->a[4])
							id = (op->roof != LRG_VOXEL_AIR) ? op->roof : op->block;
						else if (!wall)
							id = LRG_VOXEL_AIR;
					}
					site_block(d, op, x, y, z, id);
				}
		return;
	case OP_BUILDING:
	{
		CityLot lot = { 0 };

		lot.x0 = d->x0 + x0;
		lot.x1 = d->x0 + x1;
		lot.z0 = d->z0 + z0;
		lot.z1 = d->z0 + z1;
		/* the way into the lot from its street: away from the way it looks */
		lot.dirx = -op->fx;
		lot.dirz = -op->fz;
		lot.zone = ZONE_INDUSTRIAL;
		lot.hash = salt;
		lot.ground = d->y0;
		lot.forced = op->blueprint + 1;
		city_draw_lot(c, &lot);
		return;
	}
	case OP_SCATTER:
		x1 = op->a[3];
		z0 = op->a[2];
		z1 = op->a[4];
		if (!clip(&x0, &x1, d->x0, c->x0) || !clip(&z0, &z1, d->z0, c->z0))
			return;
		for (x = x0; x <= x1; x++)
			for (z = z0; z <= z1; z++)
			{
				LineOp one = *op;
				guint32 h = ow_hash(x, 7, z, salt);

				if (ow_unit(h) >= op->chance)
					continue;
				one.fx = ((h >> 5) & 1u) ? (((h >> 6) & 1u) ? 1 : -1) : 0;
				one.fz = (one.fx != 0) ? 0 : ((h >> 6) & 1u) ? 1 : -1;
				/* on what lies there, not in it */
				if (ow_get(c, d->x0 + x, d->y0 + op->a[1], d->z0 + z) == LRG_VOXEL_AIR)
					site_block(d, &one, x, op->a[1], z, op->block);
			}
		return;
	case OP_PUT:
	case OP_DOOR:
	case OP_CAR:
	{
		gint i;

		/* one of several places: the seed's choice for this cell */
		if (op->n_spots > 0)
		{
			const gint *at = op->spots[ow_hash((gint)number, 0x590f, 0, d->hash) % op->n_spots];

			site_block(d, op, at[0], at[1], at[2], op->block);
			return;
		}
		for (i = 0; i < op->n; i++)
		{
			x = op->a[0] + i * op->step[0];
			y = op->a[1] + i * op->step[1];
			z = op->a[2] + i * op->step[2];
			if (op->kind == OP_CAR)
			{
				city_draw_car(c, d->city, d->x0 + x, d->y0 + y, d->z0 + z, op->fx != 0, ow_hash(x, 3, z, salt));
				continue;
			}
			site_block(d, op, x, y, z, op->block);
			if (op->kind == OP_DOOR)
				site_block(d, op, x, y + 1, z, op->block);
		}
		return;
	}
	case OP_MOUND:
	case OP_PILE:
	{
		gboolean hill = op->kind == OP_MOUND;
		gint from = hill ? 1 : op->a[1];
		gint cx;
		gint cz;
		gdouble rx;
		gdouble rz;

		if (!hill)
		{
			x1 = op->a[3];
			z0 = op->a[2];
			z1 = op->a[4];
		}
		cx = x0 + x1;
		cz = z0 + z1;
		rx = MAX(1.0, (gdouble)(x1 - x0 + 1) * 0.5);
		rz = MAX(1.0, (gdouble)(z1 - z0 + 1) * 0.5);
		if (!clip(&x0, &x1, d->x0, c->x0) || !clip(&z0, &z1, d->z0, c->z0))
			return;
		for (x = x0; x <= x1; x++)
			for (z = z0; z <= z1; z++)
			{
				gdouble ax = fabs((gdouble)x - cx * 0.5) / rx;
				gdouble az = fabs((gdouble)z - cz * 0.5) / rz;
				gdouble r = pow(pow(ax, 4.0) + pow(az, 4.0), 0.25);     /* a rounded square */
				gdouble t = CLAMP((1.0 - r) * (hill ? 2.6 : 1.8), 0.0, 1.0);
				gint top = (gint)floor((gdouble)op->height * t * (hill ? 1.0 : 0.55 + 0.45 * ow_unit(ow_hash(x, 9, z, salt))) +
				                       (hill ? 1.5 * ow_unit(ow_hash(x >> 2, 11, z >> 2, salt)) * t : 0.0));

				for (y = from; y < from + top; y++)
				{
					guint16 id = op->block;

					if (hill && y >= from + top - 1 && op->floor != LRG_VOXEL_AIR)
						id = op->floor;
					else if (hill && y >= from + top - 4)
						id = d->city->dirt;
					if (!hill && op->chance < 1.0f && ow_unit(ow_hash(x, y, z, salt)) >= op->chance)
						continue;
					ow_set(c, d->x0 + x, d->y0 + y, d->z0 + z, id);
				}
			}
		return;
	}
	default:
		return;
	}
}

/*
 * draw_bed:
 *
 * One column of a track's bed: ballast, the space over it, a tunnel's
 * lining or a viaduct.  @off is the distance from its middle, @ground the
 * land there, @on whether the viaduct has a pier here.  With @rooms, what a
 * site has dug out beside the track stays open: the lining went up before
 * the readers, dials and levers of every bunker, and shut its racks in.
 */
static void
draw_bed(
	OwChunk  *c,
	OwCity   *city,
	gint      x,
	gint      z,
	gdouble   off,
	gint      bed,
	gint      ground,
	gboolean  pier,
	gboolean  gap,
	gboolean  rooms
){
	gdouble a = fabs(off);
	gint y;
	gboolean deep = ground > bed + LINE_CUT;
	guint16 here;

	if (bed + LINE_CLEAR + 1 < c->y0 || MIN(ground, bed) - 2 >= c->y0 + CRAFT_CHUNK_SIZE)
		return;
	/* 1. the bed: a road crossing the line on the level keeps its surface */
	here = ow_get(c, x, bed, z);
	if (a <= 2.0 && !gap && here != city->asphalt && here != city->line_yellow_ns && here != city->line_white_ns)
		ow_set(c, x, bed, z, city->ballast);
	/* 2. open over it, lined where that is a tunnel */
	for (y = bed + 1; y <= bed + LINE_CLEAR; y++)
	{
		if (a <= 3.0)
			ow_set(c, x, y, z, LRG_VOXEL_AIR);
		else if (deep && (!rooms || ow_get(c, x, y, z) != LRG_VOXEL_AIR))
			ow_set(c, x, y, z, city->stone_bricks);
	}
	if (deep && a <= 4.0 && (!rooms || ow_get(c, x, bed + LINE_CLEAR + 1, z) != LRG_VOXEL_AIR))
		ow_set(c, x, bed + LINE_CLEAR + 1, z, city->stone_bricks);
	/* 3. over a valley or water: a deck, a parapet, piers */
	if (ground < bed - 1 && a <= 3.0)
	{
		if (!gap)
		{
			ow_set(c, x, bed - 1, z, city->concrete);
			if (a > 2.0)
			{
				ow_set(c, x, bed, z, city->concrete);
				if (city->steel_railing != LRG_VOXEL_AIR && ground < bed - LINE_FILL)
					ow_set(c, x, bed + 1, z, city->steel_railing);
			}
		}
		if (pier)
			for (y = MAX(ground - 2, c->y0); y < bed - 1; y++)
				ow_set(c, x, y, z, city->stone_bricks);
	}
}

/*
 * craft_overworld_line_build:
 * @c: the chunk being made
 *
 * Draws the line's part of it, over whatever else is there.
 */
void
craft_overworld_line_build(
	OwChunk *c
){
	CraftOverworld *ow = c->ow;
	OwCity *city = ow->city;
	gint version;
	CityCell cell;
	const LineSite *site = NULL;
	SiteDraw d;
	gint lx;
	gint lz;
	gint u;
	gint v;
	guint i;
	guint pass;
	gint n;

	/* the site this chunk may touch: sites keep well inside their cells */
	for (n = 0; n < 4 && site == NULL; n++)
		site = site_at(ow, c->x0 + ((n & 1) ? CRAFT_CHUNK_SIZE - 1 : 0), c->z0 + ((n & 2) ? CRAFT_CHUNK_SIZE - 1 : 0), &cell, &u, &v);
	if (site != NULL &&
	    (c->x0 > cell.cx + site->area[2] + 8 || c->x0 + CRAFT_CHUNK_SIZE < cell.cx + site->area[0] - 8 ||
	     c->z0 > cell.line_z + site->area[3] + 8 || c->z0 + CRAFT_CHUNK_SIZE < cell.line_z + site->area[1] - 8))
	{
		/* its tracks may reach past its ground */
		gboolean near_track = FALSE;

		for (i = 0; i < site->n_tracks; i++)
			near_track |= c->x0 <= cell.cx + site->tracks[i].to + 4 && c->x0 + CRAFT_CHUNK_SIZE >= cell.cx + site->tracks[i].from - 4;
		if (!near_track)
			site = NULL;
	}
	if (site != NULL)
	{
		d.c = c;
		d.city = city;
		d.cell = &cell;
		d.site = site;
		d.hash = ow_hash(cell.ci, 0xd4a3, cell.cj, ow->seed ^ 0xd4a30u);
		d.x0 = cell.cx;
		d.y0 = cell.line_y;
		d.z0 = cell.line_z;
	}

	version = city->climbs ? 2 : 1;
	for (pass = 0; pass < 2; pass++)
	{
		/* 1. what stands beside it, and (the second time) in its way */
		for (i = 0; site != NULL && i < site->n_ops; i++)
			if (site->ops[i].after == (pass == 1) && site->ops[i].since <= version && site->ops[i].until >= version &&
			    (site->ops[i].when < 0 || (guint)site->ops[i].when == site_lock(ow, cell.ci, cell.cj, site)))
				draw_op(&d, &site->ops[i], i);
		if (pass == 1)
			break;
		/* 2. the beds */
		for (lx = 0; lx < CRAFT_CHUNK_SIZE; lx++)
			for (lz = 0; lz < CRAFT_CHUNK_SIZE; lz++)
			{
				gint x = c->x0 + lx;
				gint z = c->z0 + lz;
				gint ground = c->area->height[(lx + OW_MARGIN) * OW_AREA + (lz + OW_MARGIN)];
				gdouble off;
				gint bed;

				if (line_near(ow, x, z, &off, &bed) && fabs(off) <= 4.0)
				{
					gboolean gap = site != NULL && site->blocked && x - cell.cx >= site->gap[0] && x - cell.cx <= site->gap[1] &&
					               ground < bed - 1;

					draw_bed(c, city, x, z, off, bed, ground, ow_floor_div(x + z, 16) * 16 == x + z || ow_floor_div(x + z, 16) * 16 + 1 == x + z, gap, FALSE);
				}
				for (i = 0; site != NULL && i < site->n_tracks; i++)
				{
					gdouble over;
					gdouble slope;
					gint tu = x - cell.cx;

					if (!track_at(&site->tracks[i], tu, &over, &slope))
						continue;
					off = ((gdouble)(z - cell.line_z) - over) * cos(slope);
					if (fabs(off) > 4.0)
						continue;
					/* the hill over a spur counts as land: it gets a tunnel's lining */
					{
						gint top = cell.line_y;
						gint y;

						for (y = cell.line_y + LINE_CLEAR + 1; y < cell.line_y + LINE_CUT + 3; y++)
							if (ow_get(c, x, y, z) != LRG_VOXEL_AIR)
								top = cell.line_y + LINE_CUT + 1;
						/* never over the line it leaves */
						if (fabs((gdouble)(z - cell.line_z)) <= 3.0)
							top = cell.line_y;
						draw_bed(c, city, x, z, off, cell.line_y, top, FALSE, FALSE, city->climbs);
					}
				}
			}
	}

	/* 3. the station block, which the server names */
	if (site != NULL && site->has_board)
	{
		guint16 id = lrg_voxel_block_registry_lookup(city->registry, "train_station");

		if (id != LRG_VOXEL_AIR)
			ow_set_state(c, d.x0 + site->board[0], d.y0 + site->board[1], d.z0 + site->board[2], id, city_faced(city, id, 0, -1, 0));
	}
}

/* what is at (@x, @z), for the map, /locate and tests; NULL when it is not the line's */
gchar *
craft_overworld_line_describe(
	CraftOverworld *ow,
	gint            x,
	gint            z
){
	CityCell cell;
	const LineSite *site;
	gdouble off;
	gint bed;
	gint u = 0;
	gint v = 0;
	guint i;

	site = site_at(ow, x, z, &cell, &u, &v);
	if (line_near(ow, x, z, &off, &bed) && fabs(off) <= 2.5)
		return g_strdup("mainline railway");
	for (i = 0; site != NULL && i < site->n_tracks; i++)
	{
		gdouble over;
		gdouble slope;

		if (track_at(&site->tracks[i], u, &over, &slope) && fabs((gdouble)v - over) <= 2.5)
			return g_strdup("siding railway");
	}
	if (site != NULL && u >= site->area[0] && u <= site->area[2] && v >= site->area[1] && v <= site->area[3])
		return g_strdup_printf("mainline site:%s", site->name);
	return NULL;
}

/* ========================================================================
 * the server's view
 * ======================================================================== */

static void
piece_add(
	GArray        *out,
	gint64         key,
	const gdouble *pa,
	const gdouble *ha,
	const gdouble *pb,
	gboolean       side,
	gboolean       blocked
){
	CraftLinePiece p;

	memset(&p, 0, sizeof p);
	if (!craft_rail_geom_make(pa, ha, pb, &p.geom))
		return;
	p.key = key;
	p.side = side;
	p.blocked = blocked;
	g_array_append_val(out, p);
}

/* a piece's name: the cell, and which of its pieces */
static gint64
piece_key(
	gint  ci,
	gint  cj,
	guint k
){
	return ((gint64)(ci + 32768) << 32) | ((gint64)(cj + 32768) << 12) | (gint64)k;
}

/* the pieces of an S from (@x, @z), as offset_at() has it */
static void
add_s(
	GArray   *out,
	gint      ci,
	gint      cj,
	guint     first,
	gdouble   x,
	gdouble   y0,
	gdouble   y1,
	gdouble   z,
	gdouble   span,
	gdouble   over,
	gboolean  side,
	gdouble   shift       /* where along the S @x is: 0 its start, else run backwards from its end */
){
	gdouble half;
	gdouble run;
	guint each;
	guint i;
	gdouble pa[3];
	gdouble ha[2];
	gdouble turn = 2.0 * atan2(fabs(over), span);
	gdouble r = (fabs(over) < 1e-6) ? 0.0 : span * 0.5 / sin(turn);

	offset_at(span, over, 0.0, NULL, &half, NULL);
	each = (guint)MAX(1, (gint)ceil(half / 62.0));
	for (i = 0; i <= 2 * each; i++)
	{
		gdouble u;
		gdouble v;
		gdouble slope;
		gdouble p[3];

		run = half * (gdouble)i / (gdouble)each;
		if (r <= 0.0)
			u = run;
		else if (i <= each)
			u = r * sin(run / r);
		else
			u = span - r * sin((2.0 * half - run) / r);
		v = offset_at(span, over, u, NULL, NULL, &slope);
		p[0] = x + u;
		p[1] = y0 + (y1 - y0) * run / (2.0 * half);
		p[2] = z + v + shift;
		if (i > 0)
			piece_add(out, piece_key(ci, cj, first + i - 1), pa, ha, p, side, FALSE);
		memcpy(pa, p, sizeof pa);
		ha[0] = cos(slope);
		ha[1] = sin(slope);
	}
}

/*
 * craft_overworld_line_pieces:
 * @ow: the overworld
 * @ci: a cell
 * @cj: … of a line's row
 * @out: (element-type CraftLinePiece): takes them
 *
 * The track of the cell and on to the next one east, the line before its
 * sidings: a set of points is set for what was laid first.
 */
void
craft_overworld_line_pieces(
	CraftOverworld *ow,
	gint            ci,
	gint            cj,
	GArray         *out
){
	const OwLine *line = ow->city->line;
	gint C = ow->city->cell;
	CityCell a;
	CityCell b;
	const LineSite *site;
	guint i;
	gdouble y;
	gdouble z;
	static const gdouble east[2] = { 1.0, 0.0 };

	if (!craft_overworld_line_row(ow->city, cj) || ABS(ci) > line->length)
		return;
	city_cell_info(ow, ci, cj, &a);
	site = (a.site >= 0) ? &line->sites[a.site] : NULL;
	y = a.line_y + 1.0;
	z = a.line_z + 0.5;

	/* 1. straight through the stop; at the ends only the inner half */
	for (i = 0; i < 2 * LINE_STRAIGHT / PIECE; i++)
	{
		gint u0 = -LINE_STRAIGHT + (gint)i * PIECE;
		gdouble pa[3] = { a.cx + u0 + 0.5, y, z };
		gdouble pb[3] = { a.cx + u0 + PIECE + 0.5, y, z };

		if ((ci == line->length && u0 >= 0) || (ci == -line->length && u0 < 0))
			continue;
		piece_add(out, piece_key(ci, cj, i), pa, east, pb, FALSE,
		          site != NULL && site->blocked && site->gap[1] >= u0 && site->gap[0] < u0 + PIECE);
	}
	/* 2. on to the next */
	if (ci < line->length)
	{
		city_cell_info(ow, ci + 1, cj, &b);
		add_s(out, ci, cj, 32, a.cx + LINE_STRAIGHT + 0.5, y, b.line_y + 1.0, z, C - 2 * LINE_STRAIGHT, b.line_z - a.line_z, FALSE, 0.0);
	}
	/* 3. sidings and spurs */
	for (i = 0; site != NULL && i < site->n_tracks; i++)
	{
		const LineTrack *t = &site->tracks[i];
		gint lead = craft_overworld_line_lead(t->at);
		guint key = 1024 + i * 128;
		gint u0 = t->west ? t->from + lead : t->from;
		gint u1 = t->east ? t->to - lead : t->to;
		gint u;
		guint k = 32;

		if (t->west)
			add_s(out, ci, cj, key, a.cx + t->from + 0.5, y, y, z, lead, t->at, TRUE, 0.0);
		for (u = u0; u < u1; u += PIECE)
		{
			gint to = MIN(u + PIECE, u1);
			gdouble pa[3] = { a.cx + u + 0.5, y, z + t->at };
			gdouble pb[3];

			/* no crumbs: the last two share what is left */
			if (u1 - to > 0 && u1 - to < 8)
				to = u + PIECE / 2;
			pb[0] = a.cx + to + 0.5;
			pb[1] = y;
			pb[2] = z + t->at;
			piece_add(out, piece_key(ci, cj, key + k++), pa, east, pb, TRUE,
			          t->blocked && t->gap[1] >= u && t->gap[0] < to);
			u = to - PIECE;
		}
		if (t->east)
			add_s(out, ci, cj, key + 64, a.cx + t->to - lead + 0.5, y, y, z, lead, -t->at, TRUE, t->at);
	}
}

gint
craft_overworld_line_rows(
	const OwCity *city
){
	return city->line->rows;
}

/*
 * craft_overworld_line_turns:
 *
 * The pieces of the turns at the ends that come within @reach of (@x, @z).
 */
void
craft_overworld_line_turns(
	CraftOverworld *ow,
	gint            x,
	gint            z,
	gint            reach,
	gint            rows,
	GArray         *out
){
	const OwLine *line = ow->city->line;
	gint C = ow->city->cell;
	gint end = line->length * C;
	gint sx = (x >= 0) ? 1 : -1;
	gdouble r = rows * 0.5 * C;
	guint steps = (guint)ceil(G_PI * r / 62.0);
	gint n;

	if (ABS(x) + reach < end || ABS(x) - reach > end + (gint)r + 1)
		return;
	for (n = ow_floor_div(z - reach, rows * C) - 1; n <= ow_floor_div(z + reach, rows * C) + 1; n++)
	{
		gdouble y = ow->sea + 13.0;
		gdouble z0 = (gdouble)n * rows * C + 0.5;
		gdouble pa[3];
		gdouble ha[2];
		guint i;

		/* eastern turns join rows 0 and 1, 2 and 3; western ones 1 and 2, … */
		if (((n & 1) == 0) != (sx > 0))
			continue;
		pa[0] = sx * end + 0.5;
		pa[1] = y;
		pa[2] = z0;
		ha[0] = sx;
		ha[1] = 0.0;
		for (i = 1; i <= steps; i++)
		{
			gdouble t = G_PI * (gdouble)i / (gdouble)steps;
			gdouble p[3];

			p[0] = sx * end + 0.5 + sx * r * sin(t);
			p[1] = y;
			p[2] = z0 + r * (1.0 - cos(t));
			piece_add(out, piece_key(sx * line->length, n * rows, 256 + i), pa, ha, p, FALSE, FALSE);
			memcpy(pa, p, sizeof pa);
			ha[0] = sx * cos(t);
			ha[1] = sin(t);
		}
	}
}

/* a stop's name: two halves by hash, and for a few a third word */
static void
name_of(
	const CityCell *cell,
	const LineSite *site,
	gchar          *out,
	gsize           size
){
	static const gchar *const heads[] = {
		"Ash", "Black", "Bright", "Cedar", "Clay", "Cold", "Copper", "Crow", "Dun", "East", "Elm", "Fair", "Fox", "Glen", "Gold", "Grey",
		"Hart", "Haw", "High", "Iron", "Kings", "Lang", "Mar", "Mill", "North", "Oak", "Red", "Rock", "Salt", "Stone", "Thorn", "West"
	};
	static const gchar *const tails[] = {
		"bridge", "brook", "bury", "by", "dale", "field", "ford", "gate", "ham", "haven", "hill", "hurst", "ley", "mont", "mouth", "port",
		"ridge", "shaw", "side", "stead", "ton", "vale", "view", "water", "well", "wick", "wood", "worth"
	};
	static const gchar *const lasts[] = { "Junction", "Halt", "Crossing", "Central", "Cross", "Road" };
	guint32 h = ow_hash(cell->ci, 0x4a3e, cell->cj, cell->hash);

	if (site->station)
		g_snprintf(out, size, "%s%s%s%s", heads[h % G_N_ELEMENTS(heads)], tails[(h >> 8) % G_N_ELEMENTS(tails)],
		           ((h >> 16) % 3u == 0) ? " " : "", ((h >> 16) % 3u == 0) ? lasts[(h >> 20) % G_N_ELEMENTS(lasts)] : "");
	else
		g_snprintf(out, size, "%s%s %s", heads[h % G_N_ELEMENTS(heads)], tails[(h >> 8) % G_N_ELEMENTS(tails)], site->label);
}

/*
 * craft_overworld_line_stop:
 *
 * The stop of cell (@ci, @cj).
 *
 * Returns: %FALSE when it has none
 */
gboolean
craft_overworld_line_stop(
	CraftOverworld *ow,
	gint            ci,
	gint            cj,
	CraftLineStop  *out
){
	CityCell cell;
	const LineSite *site;

	memset(out, 0, sizeof *out);
	if (!craft_overworld_line_row(ow->city, cj))
		return FALSE;
	city_cell_info(ow, ci, cj, &cell);
	if (!cell.line || cell.site < 0)
		return FALSE;
	site = &ow->city->line->sites[cell.site];
	out->site = site->name;
	name_of(&cell, site, out->name, sizeof out->name);
	out->x = cell.cx;
	out->y = cell.line_y;
	out->z = cell.line_z;
	out->zone = craft_overworld_line_zone(ow->city, ci);
	out->hidden = site->hidden;
	if (site->has_board)
	{
		out->board[0] = cell.cx + site->board[0];
		out->board[1] = cell.line_y + site->board[1];
		out->board[2] = cell.line_z + site->board[2];
	}
	return TRUE;
}

/*
 * craft_overworld_line_lock:
 *
 * What keeps the stock in at cell (@ci, @cj), in blocks of the world.
 *
 * Returns: %FALSE when nothing does
 */
gboolean
craft_overworld_line_lock(
	CraftOverworld *ow,
	gint            ci,
	gint            cj,
	CraftLineLock  *out
){
	CityCell cell;
	const LineSite *site;
	guint i;

	memset(out, 0, sizeof *out);
	if (!craft_overworld_line_row(ow->city, cj))
		return FALSE;
	city_cell_info(ow, ci, cj, &cell);
	if (!cell.line || cell.site < 0 || ow->city->line->sites[cell.site].n_locks == 0)
		return FALSE;
	site = &ow->city->line->sites[cell.site];
	out->kind = site->locks[site_lock(ow, ci, cj, site)];
	out->origin[0] = cell.cx;
	out->origin[1] = cell.line_y;
	out->origin[2] = cell.line_z;
	for (i = 0; i < 6; i++)
	{
		out->door[i] = site->door[i] + out->origin[i % 3];
		out->guard[i] = site->guard[i] + out->origin[i % 3];
	}
	out->guarded = site->has_guard;
	out->power = site->power;
	out->secret = ow_hash(ci, 0x5ec2, cj, ow->seed ^ 0x5ec20u);
	return TRUE;
}

/*
 * craft_overworld_line_stock:
 *
 * The @n-th piece of rolling stock hidden in cell (@ci, @cj); the seed picks
 * which of the site's kinds it is.
 *
 * Returns: %FALSE past the last
 */
gboolean
craft_overworld_line_stock(
	CraftOverworld *ow,
	gint            ci,
	gint            cj,
	guint           n,
	CraftLineStock *out
){
	CityCell cell;
	const LineSite *site;
	const LineStock *st;

	memset(out, 0, sizeof *out);
	if (!craft_overworld_line_row(ow->city, cj))
		return FALSE;
	city_cell_info(ow, ci, cj, &cell);
	if (!cell.line || cell.site < 0)
		return FALSE;
	site = &ow->city->line->sites[cell.site];
	if (n >= site->n_stock || site->stock[n].n_kinds == 0)
		return FALSE;
	st = &site->stock[n];
	out->kind = st->kinds[ow_hash(ci, 0x570c + (gint)n, cj, ow->seed ^ 0x570c0u) % st->n_kinds];
	out->x = cell.cx + st->x;
	out->y = cell.line_y;
	out->z = cell.line_z + st->at;
	return TRUE;
}

gdouble
craft_overworld_line_distance(
	CraftOverworld *ow,
	gint            x,
	gint            z
){
	gdouble off;
	gint bed;

	return line_near(ow, x, z, &off, &bed) ? fabs(off) : G_MAXDOUBLE;
}

void
craft_overworld_line_zone_values(
	CraftOverworld *ow,
	gint            ci,
	guint          *zone,
	gdouble        *loot,
	gdouble        *danger
){
	const OwLine *line = ow->city->line;

	*zone = craft_overworld_line_zone(ow->city, ci);
	*loot = (line->n_zones > 0) ? line->zones[*zone].loot : 1.0;
	*danger = (line->n_zones > 0) ? line->zones[*zone].danger : 1.0;
}
