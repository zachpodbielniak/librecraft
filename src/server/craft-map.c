/* craft-map.c - top-down map tiles of a world, for the web portal
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * How a tile is made:
 *
 *  1. Each chunk column the tile touches is summarised (column_render):
 *     starting a little above the highest block the generator would put
 *     there (or the highest stored chunk, for tall buildings), chunks are
 *     read top down until every one of its 32 x 32 block columns met
 *     something solid.  Water and glass on the way tint the colour.
 *  2. Summaries are cached (an LRU of cache_columns); an edited chunk
 *     drops its column's summary and every tile drawn from it.
 *  3. The tile samples the summaries (nearest block) and is encoded as an
 *     RGBA PNG with zlib.  Tiles are cached too (an LRU of cache_tiles).
 *
 * Staleness: a chunk edited while a summary or tile of it is being made
 * would otherwise be cached with the old content.  Every column that was
 * ever invalidated has a generation number, read before rendering and
 * compared after; in-flight tile jobs covering it are marked stale.
 * Either way the result still answers the request, it is just not kept.
 */

#include "craft-map-private.h"

#include <string.h>
#include <zlib.h>

#define COLUMN_BLOCKS   (CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE)
#define WATER_MAX_DEPTH (24)
/* how far above the generator's surface estimate a column is read */
#define SURFACE_MARGIN  (64)
/*
 * Tiles being drawn or waiting for a worker, at most.  Fix: CWE-770
 * (allocation without limits): every distinct tile asked for added a job
 * (and a queue entry) however many were already waiting, so a visitor
 * walking the whole radius at every zoom queued tens of thousands of
 * renderings.  Past the cap the request is answered at once with no
 * image (a 503; the browser asks again as the map is moved).
 */
#define MAX_JOBS        (512)
/*
 * Columns whose edits are remembered (column_gen); see invalidate_column().
 */
#define MAX_COLUMN_GEN  (65536)

/* ── keys ────────────────────────────────────────────────────────────── */

/*
 * Fix: CWE-190 (integer overflow): -a overflowed for a == G_MININT, which a
 * tile at the far edge of the accepted range reaches.  Done in 64 bits.
 */
static gint
floor_div(
	gint a,
	gint b
){
	gint64 x = a;
	gint64 y = b;

	return (gint)((x >= 0) ? x / y : -((-x + y - 1) / y));
}

static gint64
column_key(
	gint cx,
	gint cz
){
	return (gint64)(((guint64)(guint32)cx << 32) | (guint64)(guint32)cz);
}

static gint64
tile_key(
	gint zoom,
	gint tx,
	gint tz
){
	return (gint64)(((guint64)(guint)zoom << 60) | (((guint64)(guint32)tx & 0x3fffffffu) << 30) |
	                ((guint64)(guint32)tz & 0x3fffffffu));
}

static gint64
chunk_key(
	gint cx,
	gint cy,
	gint cz
){
	CraftChunkPos p;

	p.x = cx;
	p.y = cy;
	p.z = cz;
	return craft_chunk_pos_key(&p);
}

/* ── cached things ───────────────────────────────────────────────────── */

typedef struct
{
	gint64 key;
	guint8 rgba[COLUMN_BLOCKS * 4];
	GList  link;    /* in columns_lru; data is this struct */
} Column;

typedef struct
{
	gint64  key;
	GBytes *png;
	GList   link;   /* in tiles_lru */
} Tile;

typedef struct
{
	GMainContext     *context;
	CraftMapTileFunc  func;
	gpointer          user_data;
	GDestroyNotify    destroy;
	GBytes           *png;      /* set when answered */
} Waiter;

typedef struct
{
	gint64     key;
	gint       zoom;
	gint       tx;
	gint       tz;
	gboolean   stale;     /* a column under it changed while rendering */
	GPtrArray *waiters;   /* (element-type Waiter) */
} Job;

struct _CraftMap
{
	GObject                parent_instance;

	LrgVoxelBlockRegistry *registry;      /* (owned) */
	CraftWorldGenerator   *generator;     /* (owned) */
	gint                   min_y;
	gint                   max_y;
	gint                   sea;
	guint                  n_ids;
	guint8                *colors;        /* n_ids x RGBA */
	guint8                *modes;         /* n_ids LrgVoxelRenderMode */

	CraftMapChunkFunc      source;
	gpointer               source_data;
	GDestroyNotify         source_destroy;

	gint                   limit_x;
	gint                   limit_z;
	gint                   limit_r;       /* 0: no limit */

	GMutex                 lock;
	GHashTable            *live;          /* chunk key -> LrgVoxelChunk (owned copy) */
	GHashTable            *columns;       /* column key -> Column */
	GQueue                 columns_lru;   /* most recent first */
	guint                  cache_columns;
	GHashTable            *column_gen;    /* column key -> generation (guint64 in a pointer box) */
	GHashTable            *tiles;         /* tile key -> Tile */
	GQueue                 tiles_lru;
	guint                  cache_tiles;
	GHashTable            *jobs;          /* tile key -> Job */
	GHashTable            *changes;       /* zoom-0 tile keys changed since craft_map_take_changes() */
	guint64                epoch;

	GThreadPool           *pool;
	gboolean               shut_down;
};

G_DEFINE_FINAL_TYPE(CraftMap, craft_map, G_TYPE_OBJECT)

static void
column_free(
	gpointer data
){
	g_free(data);
}

static void
tile_free(
	gpointer data
){
	Tile *t = data;

	g_bytes_unref(t->png);
	g_free(t);
}

static void
waiter_free(
	gpointer data
){
	Waiter *w = data;

	if (w->destroy != NULL)
		w->destroy(w->user_data);
	g_clear_pointer(&w->png, g_bytes_unref);
	g_main_context_unref(w->context);
	g_free(w);
}

static void
job_free(
	gpointer data
){
	Job *j = data;

	g_ptr_array_unref(j->waiters);
	g_free(j);
}

/* on the waiter's context */
static gboolean
waiter_dispatch(
	gpointer data
){
	Waiter *w = data;

	w->func(w->png, w->user_data);
	return G_SOURCE_REMOVE;
}

/* sends @png (nullable) to every waiter of @job, which it empties */
static void
answer_waiters(
	GPtrArray *waiters,
	GBytes    *png
){
	guint i;

	for (i = 0; i < waiters->len; i++)
	{
		Waiter *w = g_ptr_array_index(waiters, i);

		w->png = (png != NULL) ? g_bytes_ref(png) : NULL;
		g_main_context_invoke_full(w->context, G_PRIORITY_DEFAULT, waiter_dispatch, w, waiter_free);
	}
	/* the waiters now belong to their sources */
	g_ptr_array_set_free_func(waiters, NULL);
	g_ptr_array_set_size(waiters, 0);
	g_ptr_array_set_free_func(waiters, waiter_free);
}

/* ── colours ─────────────────────────────────────────────────────────── */

static void
load_palette(
	CraftMap *self
){
	guint i;

	self->n_ids = lrg_voxel_block_registry_get_count(self->registry) + 1;
	self->colors = g_new0(guint8, (gsize)self->n_ids * 4);
	self->modes = g_new0(guint8, self->n_ids);
	for (i = 0; i < self->n_ids; i++)
	{
		self->modes[i] = (guint8)lrg_voxel_block_registry_get_render_mode(self->registry, (guint16)i);
		lrg_voxel_block_registry_get_color(self->registry, (guint16)i, self->colors + (gsize)i * 4);
	}
	/* air is never drawn */
	self->modes[0] = LRG_VOXEL_RENDER_INVISIBLE;
}

/* ── chunks ──────────────────────────────────────────────────────────── */

/*
 * fetch_chunk:
 *
 * The newest content of a chunk: the live copy, then storage, then (only
 * for rows at or below @generate_top) the generator.  Any thread.
 *
 * Returns: (transfer full) (nullable): the chunk; %NULL means all air
 */
static LrgVoxelChunk *
fetch_chunk(
	CraftMap *self,
	gint      cx,
	gint      cy,
	gint      cz,
	gint      generate_top
){
	gint64 key = chunk_key(cx, cy, cz);
	LrgVoxelChunk *chunk = NULL;

	g_mutex_lock(&self->lock);
	chunk = g_hash_table_lookup(self->live, &key);
	if (chunk != NULL)
		g_object_ref(chunk);
	g_mutex_unlock(&self->lock);
	if (chunk != NULL)
		return chunk;
	if (self->source != NULL && self->source(self->source_data, cx, cy, cz, &chunk) && chunk != NULL)
		return chunk;
	if (cy > generate_top)
		return NULL;
	return lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(self->generator), cx, cy, cz);
}

/* whether storage or a live copy holds chunk (cx, cy, cz) */
static LrgVoxelChunk *
stored_chunk(
	CraftMap *self,
	gint      cx,
	gint      cy,
	gint      cz
){
	return fetch_chunk(self, cx, cy, cz, G_MININT);
}

/* ── column summaries ────────────────────────────────────────────────── */

static void
mix(
	guint8       *out,
	const guint8 *over,
	gdouble       alpha
){
	guint i;

	for (i = 0; i < 3; i++)
		out[i] = (guint8)CLAMP(out[i] * (1.0 - alpha) + over[i] * alpha, 0.0, 255.0);
}

/*
 * column_render:
 *
 * Summarises chunk column (cx, cz) into @rgba (32 x 32 pixels, row z,
 * column x).  Pixels that meet nothing at all (the void) stay clear.
 */
static void
column_render(
	CraftMap *self,
	gint      cx,
	gint      cz,
	guint8   *rgba
){
	gint heights[COLUMN_BLOCKS];
	guint8 water[COLUMN_BLOCKS];
	gboolean done[COLUMN_BLOCKS];
	g_autofree guint16 *ids = NULL;
	gint x0 = cx * CRAFT_CHUNK_SIZE;
	gint z0 = cz * CRAFT_CHUNK_SIZE;
	gint top_cy = floor_div(self->max_y, CRAFT_CHUNK_SIZE);
	gint bottom_cy = floor_div(self->min_y, CRAFT_CHUNK_SIZE);
	gint estimate = G_MININT;
	gint generate_top;
	gint start_cy;
	guint remaining = COLUMN_BLOCKS;
	gint cy;
	guint i;
	gint sx;
	gint sz;

	memset(rgba, 0, COLUMN_BLOCKS * 4);
	memset(water, 0, sizeof water);
	memset(done, 0, sizeof done);
	for (i = 0; i < COLUMN_BLOCKS; i++)
		heights[i] = self->min_y;

	/*
	 * Where to start reading.  The generator knows its terrain height
	 * without generating anything; sampled on a 3 x 3 grid it bounds the
	 * column well enough with SURFACE_MARGIN for trees and structures.
	 * The sea counts too: an ocean's floor is far below its surface.
	 */
	for (sz = 0; sz < 3; sz++)
	{
		for (sx = 0; sx < 3; sx++)
		{
			gint h = craft_world_generator_surface_height(self->generator, x0 + sx * 15 + 1, z0 + sz * 15 + 1);

			estimate = MAX(estimate, h);
		}
	}
	if (self->sea != G_MININT)
		estimate = MAX(estimate, self->sea);
	generate_top = MIN(top_cy, floor_div(estimate + SURFACE_MARGIN, CRAFT_CHUNK_SIZE));
	/* a building taller than that is in storage or a live copy */
	start_cy = generate_top;
	for (cy = top_cy; cy > generate_top; cy--)
	{
		LrgVoxelChunk *probe = stored_chunk(self, cx, cy, cz);

		if (probe != NULL)
		{
			gboolean empty = lrg_voxel_chunk_is_empty(probe);

			g_object_unref(probe);
			if (!empty)
			{
				start_cy = cy;
				break;
			}
		}
	}

	ids = g_new(guint16, CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE);
	for (cy = start_cy; cy >= bottom_cy && remaining > 0; cy--)
	{
		g_autoptr(LrgVoxelChunk) chunk = fetch_chunk(self, cx, cy, cz, generate_top);
		gint z;
		gint x;

		if (chunk == NULL || lrg_voxel_chunk_is_empty(chunk))
			continue;
		lrg_voxel_chunk_copy_ids(chunk, ids);
		for (z = 0; z < CRAFT_CHUNK_SIZE; z++)
		{
			for (x = 0; x < CRAFT_CHUNK_SIZE; x++)
			{
				guint p = (guint)(z * CRAFT_CHUNK_SIZE + x);
				gint y;

				if (done[p])
					continue;
				for (y = CRAFT_CHUNK_SIZE - 1; y >= 0; y--)
				{
					guint16 id = ids[x + CRAFT_CHUNK_SIZE * (y + CRAFT_CHUNK_SIZE * z)];
					guint mode;
					const guint8 *c;

					if (id == 0)
						continue;
					if (id >= self->n_ids)
						id = 1;
					mode = self->modes[id];
					c = self->colors + (gsize)id * 4;
					if (mode == LRG_VOXEL_RENDER_INVISIBLE)
						continue;
					if (mode == LRG_VOXEL_RENDER_LIQUID || mode == LRG_VOXEL_RENDER_TRANSPARENT)
					{
						/* the first see-through block gives the tint; depth darkens it */
						if (water[p] == 0)
						{
							memcpy(rgba + p * 4, c, 3);
							rgba[p * 4 + 3] = 255;
							heights[p] = cy * CRAFT_CHUNK_SIZE + y;
						}
						if (++water[p] >= WATER_MAX_DEPTH)
						{
							done[p] = TRUE;
							remaining--;
							break;
						}
						continue;
					}
					if (water[p] > 0)
					{
						guint8 floor_rgb[3];
						guint8 tint[3];

						/* the floor seen through the water */
						memcpy(tint, rgba + p * 4, 3);
						memcpy(floor_rgb, c, 3);
						memcpy(rgba + p * 4, floor_rgb, 3);
						mix(rgba + p * 4, tint, MIN(0.45 + water[p] * 0.04, 0.88));
					}
					else
					{
						memcpy(rgba + p * 4, c, 3);
						heights[p] = cy * CRAFT_CHUNK_SIZE + y;
					}
					rgba[p * 4 + 3] = 255;
					done[p] = TRUE;
					remaining--;
					break;
				}
			}
		}
	}

	/*
	 * Shading: land is lighter where it rises towards the north and
	 * darker where it falls (the look of a relief map); water is darker
	 * the deeper it is.
	 */
	for (i = 0; i < COLUMN_BLOCKS; i++)
	{
		guint z = i / CRAFT_CHUNK_SIZE;
		gdouble factor;
		gint slope;
		guint k;

		if (rgba[i * 4 + 3] == 0)
			continue;
		if (water[i] > 0)
		{
			factor = 1.0 - MIN(water[i], 16) * 0.02;
		}
		else
		{
			slope = (z > 0) ? heights[i] - heights[i - CRAFT_CHUNK_SIZE]
			                : heights[i + CRAFT_CHUNK_SIZE] - heights[i];
			slope = CLAMP(slope, -3, 3);
			factor = 1.0 + slope * 0.07;
		}
		for (k = 0; k < 3; k++)
			rgba[i * 4 + k] = (guint8)CLAMP(rgba[i * 4 + k] * factor, 0.0, 255.0);
	}
}

static guint64
column_generation(
	CraftMap *self,
	gint64    key
){
	guint64 *gen = g_hash_table_lookup(self->column_gen, &key);

	return (gen != NULL) ? *gen : 0;
}

static gboolean
column_outside_limit(
	CraftMap *self,
	gint      cx,
	gint      cz
){
	/* Fix: CWE-190: 64-bit sums, a chunk at the edge of the range overflowed 32 */
	gint64 x0 = (gint64)cx * CRAFT_CHUNK_SIZE;
	gint64 z0 = (gint64)cz * CRAFT_CHUNK_SIZE;
	gint64 r = self->limit_r;

	if (self->limit_r <= 0)
		return FALSE;
	return x0 + CRAFT_CHUNK_SIZE <= (gint64)self->limit_x - r || x0 > (gint64)self->limit_x + r ||
	       z0 + CRAFT_CHUNK_SIZE <= (gint64)self->limit_z - r || z0 > (gint64)self->limit_z + r;
}

/*
 * column_get:
 *
 * Copies column (cx, cz)'s summary into @rgba, from the cache or freshly
 * rendered (and then cached unless it changed meanwhile).
 */
static void
column_get(
	CraftMap *self,
	gint      cx,
	gint      cz,
	guint8   *rgba
){
	gint64 key = column_key(cx, cz);
	Column *c;
	guint64 gen;

	if (column_outside_limit(self, cx, cz))
	{
		memset(rgba, 0, COLUMN_BLOCKS * 4);
		return;
	}
	g_mutex_lock(&self->lock);
	c = g_hash_table_lookup(self->columns, &key);
	if (c != NULL)
	{
		memcpy(rgba, c->rgba, sizeof c->rgba);
		g_queue_unlink(&self->columns_lru, &c->link);
		g_queue_push_head_link(&self->columns_lru, &c->link);
		g_mutex_unlock(&self->lock);
		return;
	}
	gen = column_generation(self, key);
	g_mutex_unlock(&self->lock);

	column_render(self, cx, cz, rgba);

	g_mutex_lock(&self->lock);
	if (column_generation(self, key) == gen && !g_hash_table_contains(self->columns, &key) &&
	    self->cache_columns > 0)
	{
		c = g_new0(Column, 1);
		c->key = key;
		memcpy(c->rgba, rgba, sizeof c->rgba);
		c->link.data = c;
		g_hash_table_insert(self->columns, &c->key, c);
		g_queue_push_head_link(&self->columns_lru, &c->link);
		while (self->columns_lru.length > self->cache_columns)
		{
			GList *old = g_queue_pop_tail_link(&self->columns_lru);

			g_hash_table_remove(self->columns, &((Column *)old->data)->key);
		}
	}
	g_mutex_unlock(&self->lock);
}

/* ── tiles ───────────────────────────────────────────────────────────── */

static void
put_be32(
	guint8  *out,
	guint32  v
){
	out[0] = (guint8)(v >> 24);
	out[1] = (guint8)(v >> 16);
	out[2] = (guint8)(v >> 8);
	out[3] = (guint8)v;
}

static void
png_chunk(
	GByteArray   *png,
	const gchar  *type,
	const guint8 *data,
	guint32       len
){
	guint8 head[8];
	guint8 crc_be[4];
	uLong crc;

	put_be32(head, len);
	memcpy(head + 4, type, 4);
	g_byte_array_append(png, head, 8);
	if (len > 0)
		g_byte_array_append(png, data, len);
	crc = crc32(0L, Z_NULL, 0);
	crc = crc32(crc, (const Bytef *)type, 4);
	if (len > 0)
		crc = crc32(crc, data, len);
	put_be32(crc_be, (guint32)crc);
	g_byte_array_append(png, crc_be, 4);
}

/**
 * craft_map_encode_png:
 * @rgba: (array) (element-type guint8): @width x @height RGBA pixels, row by row
 * @width: pixels across
 * @height: pixels down
 *
 * A minimal PNG (one IDAT, filter 0, zlib default level): all the map
 * needs, without an image library on the server.
 *
 * Returns: (transfer full) (nullable): the PNG; %NULL when zlib fails
 */
GBytes *
craft_map_encode_png(
	const guint8 *rgba,
	guint         width,
	guint         height
){
	static const guint8 signature[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
	g_autofree guint8 *raw = NULL;
	g_autofree guint8 *packed = NULL;
	GByteArray *png;
	guint8 ihdr[13];
	gsize stride = (gsize)width * 4;
	gsize raw_len = (stride + 1) * height;
	uLongf packed_len;
	guint y;

	g_return_val_if_fail(rgba != NULL, NULL);
	/* every row starts with its filter type (0: none) */
	raw = g_malloc(raw_len);
	for (y = 0; y < height; y++)
	{
		raw[y * (stride + 1)] = 0;
		memcpy(raw + y * (stride + 1) + 1, rgba + y * stride, stride);
	}
	packed_len = compressBound((uLong)raw_len);
	packed = g_malloc(packed_len);
	if (compress2(packed, &packed_len, raw, (uLong)raw_len, Z_DEFAULT_COMPRESSION) != Z_OK)
		return NULL;

	put_be32(ihdr, width);
	put_be32(ihdr + 4, height);
	ihdr[8] = 8;    /* bits per channel */
	ihdr[9] = 6;    /* RGBA */
	ihdr[10] = 0;   /* deflate */
	ihdr[11] = 0;   /* adaptive filtering */
	ihdr[12] = 0;   /* not interlaced */
	png = g_byte_array_new();
	g_byte_array_append(png, signature, sizeof signature);
	png_chunk(png, "IHDR", ihdr, sizeof ihdr);
	png_chunk(png, "IDAT", packed, (guint32)packed_len);
	png_chunk(png, "IEND", NULL, 0);
	return g_byte_array_free_to_bytes(png);
}

/**
 * craft_map_render_tile:
 * @self: a map
 * @zoom: 0 to %CRAFT_MAP_MAX_ZOOM (2^zoom blocks per pixel)
 * @tx: tile X
 * @tz: tile Z
 *
 * Renders a tile now, on the calling thread (the workers use this; so do
 * tests).  It is not cached here.
 *
 * Returns: (transfer full) (nullable): the PNG
 */
GBytes *
craft_map_render_tile(
	CraftMap *self,
	gint      zoom,
	gint      tx,
	gint      tz
){
	g_autoptr(GHashTable) cols = NULL;
	g_autofree guint8 *pixels = NULL;
	gint scale;
	gint bx0;
	gint bz0;
	gint px;
	gint pz;

	g_return_val_if_fail(CRAFT_IS_MAP(self), NULL);
	g_return_val_if_fail(zoom >= 0 && zoom <= CRAFT_MAP_MAX_ZOOM, NULL);

	scale = 1 << zoom;
	bx0 = tx * CRAFT_MAP_TILE_SIZE * scale;
	bz0 = tz * CRAFT_MAP_TILE_SIZE * scale;
	pixels = g_new0(guint8, CRAFT_MAP_TILE_SIZE * CRAFT_MAP_TILE_SIZE * 4);
	/* the tile's own copies of the column summaries it samples */
	cols = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	for (pz = 0; pz < CRAFT_MAP_TILE_SIZE; pz++)
	{
		for (px = 0; px < CRAFT_MAP_TILE_SIZE; px++)
		{
			/* the block at the pixel's centre */
			gint bx = bx0 + px * scale + scale / 2;
			gint bz = bz0 + pz * scale + scale / 2;
			gint cx = floor_div(bx, CRAFT_CHUNK_SIZE);
			gint cz = floor_div(bz, CRAFT_CHUNK_SIZE);
			gint64 key = column_key(cx, cz);
			guint8 *col = g_hash_table_lookup(cols, &key);
			guint lx = (guint)(bx - cx * CRAFT_CHUNK_SIZE);
			guint lz = (guint)(bz - cz * CRAFT_CHUNK_SIZE);

			if (col == NULL)
			{
				col = g_malloc(COLUMN_BLOCKS * 4);
				column_get(self, cx, cz, col);
				g_hash_table_insert(cols, g_memdup2(&key, sizeof key), col);
			}
			memcpy(pixels + ((gsize)pz * CRAFT_MAP_TILE_SIZE + (gsize)px) * 4,
			       col + (lz * CRAFT_CHUNK_SIZE + lx) * 4, 4);
		}
	}
	return craft_map_encode_png(pixels, CRAFT_MAP_TILE_SIZE, CRAFT_MAP_TILE_SIZE);
}

/* a pool thread: renders the job's tile and answers everyone waiting */
static void
tile_worker(
	gpointer data,
	gpointer user_data
){
	CraftMap *self = user_data;
	gint64 *key = data;
	g_autoptr(GBytes) png = NULL;
	g_autoptr(GPtrArray) waiters = NULL;
	Job *job;
	gint zoom;
	gint tx;
	gint tz;

	g_mutex_lock(&self->lock);
	job = g_hash_table_lookup(self->jobs, key);
	if (job == NULL)
	{
		g_mutex_unlock(&self->lock);
		g_free(key);
		return;
	}
	zoom = job->zoom;
	tx = job->tx;
	tz = job->tz;
	g_mutex_unlock(&self->lock);

	png = craft_map_render_tile(self, zoom, tx, tz);

	g_mutex_lock(&self->lock);
	job = g_hash_table_lookup(self->jobs, key);
	if (job != NULL)
	{
		if (!job->stale && png != NULL && self->cache_tiles > 0)
		{
			Tile *t = g_new0(Tile, 1);

			t->key = job->key;
			t->png = g_bytes_ref(png);
			t->link.data = t;
			if (g_hash_table_contains(self->tiles, &t->key))
			{
				Tile *old = g_hash_table_lookup(self->tiles, &t->key);

				g_queue_unlink(&self->tiles_lru, &old->link);
				g_hash_table_remove(self->tiles, &t->key);
			}
			g_hash_table_insert(self->tiles, &t->key, t);
			g_queue_push_head_link(&self->tiles_lru, &t->link);
			while (self->tiles_lru.length > self->cache_tiles)
			{
				GList *old = g_queue_pop_tail_link(&self->tiles_lru);

				g_hash_table_remove(self->tiles, &((Tile *)old->data)->key);
			}
		}
		waiters = g_ptr_array_ref(job->waiters);
		g_hash_table_remove(self->jobs, key);
	}
	g_mutex_unlock(&self->lock);
	if (waiters != NULL)
		answer_waiters(waiters, png);
	g_free(key);
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
craft_map_finalize(
	GObject *object
){
	CraftMap *self = CRAFT_MAP(object);

	craft_map_shutdown(self);
	if (self->source_destroy != NULL)
		self->source_destroy(self->source_data);
	g_hash_table_unref(self->live);
	g_hash_table_unref(self->columns);
	g_hash_table_unref(self->column_gen);
	g_hash_table_unref(self->tiles);
	g_hash_table_unref(self->jobs);
	g_hash_table_unref(self->changes);
	g_clear_object(&self->registry);
	g_clear_object(&self->generator);
	g_free(self->colors);
	g_free(self->modes);
	g_mutex_clear(&self->lock);
	G_OBJECT_CLASS(craft_map_parent_class)->finalize(object);
}

static void
craft_map_class_init(
	CraftMapClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_map_finalize;
}

static void
craft_map_init(
	CraftMap *self
){
	g_mutex_init(&self->lock);
	self->live = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_object_unref);
	/* Column and Tile keys live in the values */
	self->columns = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, column_free);
	self->column_gen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	self->tiles = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, tile_free);
	self->jobs = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, job_free);
	self->changes = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	g_queue_init(&self->columns_lru);
	g_queue_init(&self->tiles_lru);
	self->sea = G_MININT;
}

/**
 * craft_map_new:
 * @registry: the world's blocks (their colours and render modes)
 * @generator: the world's generator (pure, shared)
 * @min_y: the world's lowest block
 * @max_y: the world's highest block
 * @threads: worker threads rendering tiles (at least 1)
 * @cache_columns: column summaries kept (about 4 KiB each)
 * @cache_tiles: tiles kept (a PNG of some 10 KiB each)
 *
 * Returns: (transfer full): a map with no chunk source yet
 */
CraftMap *
craft_map_new(
	LrgVoxelBlockRegistry *registry,
	CraftWorldGenerator   *generator,
	gint                   min_y,
	gint                   max_y,
	guint                  threads,
	guint                  cache_columns,
	guint                  cache_tiles
){
	CraftMap *self;

	g_return_val_if_fail(LRG_IS_VOXEL_BLOCK_REGISTRY(registry), NULL);
	g_return_val_if_fail(CRAFT_IS_WORLD_GENERATOR(generator), NULL);

	self = g_object_new(CRAFT_TYPE_MAP, NULL);
	self->registry = g_object_ref(registry);
	self->generator = g_object_ref(generator);
	self->min_y = min_y;
	self->max_y = max_y;
	self->sea = craft_world_generator_get_sea_level(generator);
	self->cache_columns = cache_columns;
	self->cache_tiles = cache_tiles;
	load_palette(self);
	self->pool = g_thread_pool_new_full(tile_worker, self, g_free, (gint)MAX(threads, 1u), FALSE, NULL);
	return self;
}

/**
 * craft_map_set_chunk_source:
 * @self: a map
 * @func: (scope notified) (nullable): looks chunks up in storage
 * @user_data: data for @func
 * @destroy: (nullable): frees @user_data with the map
 *
 * Without a source the map draws the generator's world plus live copies.
 * Set it before the first tile is asked for.
 */
void
craft_map_set_chunk_source(
	CraftMap          *self,
	CraftMapChunkFunc  func,
	gpointer           user_data,
	GDestroyNotify     destroy
){
	g_return_if_fail(CRAFT_IS_MAP(self));
	if (self->source_destroy != NULL)
		self->source_destroy(self->source_data);
	self->source = func;
	self->source_data = user_data;
	self->source_destroy = destroy;
}

/**
 * craft_map_set_limit:
 * @self: a map
 * @center_x: block X at the centre of the drawn area
 * @center_z: block Z at the centre
 * @radius: blocks from the centre drawn in each direction; 0 draws everything
 *
 * Columns farther out are left clear and cost nothing, so a visitor
 * cannot make the server generate the far corners of the world.
 */
void
craft_map_set_limit(
	CraftMap *self,
	gint      center_x,
	gint      center_z,
	gint      radius
){
	g_return_if_fail(CRAFT_IS_MAP(self));
	self->limit_x = center_x;
	self->limit_z = center_z;
	self->limit_r = MAX(radius, 0);
}

/**
 * craft_map_tile_in_limit:
 * @self: a map
 * @zoom: a zoom level
 * @tx: tile X
 * @tz: tile Z
 *
 * Returns: whether any of the tile is inside the drawn area (and the
 *   zoom is one the map draws)
 */
gboolean
craft_map_tile_in_limit(
	CraftMap *self,
	gint      zoom,
	gint      tx,
	gint      tz
){
	gint64 span;
	gint64 x0;
	gint64 z0;
	gint64 r;

	g_return_val_if_fail(CRAFT_IS_MAP(self), FALSE);
	if (zoom < 0 || zoom > CRAFT_MAP_MAX_ZOOM)
		return FALSE;
	span = (gint64)CRAFT_MAP_TILE_SIZE << zoom;
	x0 = (gint64)tx * span;
	z0 = (gint64)tz * span;
	/*
	 * Far outside any world: refuse before the arithmetic means anything.
	 * Fix: CWE-190: the whole tile (x0 .. x0 + span - 1) must fit a gint,
	 * the renderer's block coordinates; the old test let x0 == 2^31
	 * through, which overflowed bx0 in craft_map_render_tile().
	 */
	if (x0 < -(G_GINT64_CONSTANT(1) << 31) || x0 + span > (G_GINT64_CONSTANT(1) << 31) ||
	    z0 < -(G_GINT64_CONSTANT(1) << 31) || z0 + span > (G_GINT64_CONSTANT(1) << 31))
		return FALSE;
	if (self->limit_r <= 0)
		return TRUE;
	r = self->limit_r;
	return x0 + span > (gint64)self->limit_x - r && x0 <= (gint64)self->limit_x + r &&
	       z0 + span > (gint64)self->limit_z - r && z0 <= (gint64)self->limit_z + r;
}

/**
 * craft_map_lookup_tile:
 * @self: a map
 * @zoom: a zoom level
 * @tx: tile X
 * @tz: tile Z
 *
 * Returns: (transfer full) (nullable): the tile when it is cached and
 *   current, %NULL otherwise
 */
GBytes *
craft_map_lookup_tile(
	CraftMap *self,
	gint      zoom,
	gint      tx,
	gint      tz
){
	gint64 key = tile_key(zoom, tx, tz);
	GBytes *png = NULL;
	Tile *t;

	g_return_val_if_fail(CRAFT_IS_MAP(self), NULL);
	g_mutex_lock(&self->lock);
	t = g_hash_table_lookup(self->tiles, &key);
	if (t != NULL)
	{
		png = g_bytes_ref(t->png);
		g_queue_unlink(&self->tiles_lru, &t->link);
		g_queue_push_head_link(&self->tiles_lru, &t->link);
	}
	g_mutex_unlock(&self->lock);
	return png;
}

/**
 * craft_map_request_tile:
 * @self: a map
 * @zoom: a zoom level
 * @tx: tile X
 * @tz: tile Z
 * @context: where @func runs
 * @func: (scope notified): receives the tile
 * @user_data: data for @func
 * @destroy: (nullable): frees @user_data once @func ran (or never will)
 *
 * Renders a tile on a worker and hands it to @func on @context.  Several
 * requests for one tile share one rendering.  After craft_map_shutdown()
 * @func gets %NULL.
 */
void
craft_map_request_tile(
	CraftMap         *self,
	gint              zoom,
	gint              tx,
	gint              tz,
	GMainContext     *context,
	CraftMapTileFunc  func,
	gpointer          user_data,
	GDestroyNotify    destroy
){
	gint64 key = tile_key(zoom, tx, tz);
	g_autoptr(GPtrArray) now = NULL;
	Waiter *w;
	Job *job;
	Tile *t;

	g_return_if_fail(CRAFT_IS_MAP(self));
	g_return_if_fail(context != NULL && func != NULL);

	w = g_new0(Waiter, 1);
	w->context = g_main_context_ref(context);
	w->func = func;
	w->user_data = user_data;
	w->destroy = destroy;

	g_mutex_lock(&self->lock);
	t = g_hash_table_lookup(self->tiles, &key);
	if (self->shut_down || t != NULL)
	{
		g_autoptr(GBytes) png = (t != NULL) ? g_bytes_ref(t->png) : NULL;

		g_mutex_unlock(&self->lock);
		now = g_ptr_array_new_with_free_func(waiter_free);
		g_ptr_array_add(now, w);
		answer_waiters(now, png);
		return;
	}
	job = g_hash_table_lookup(self->jobs, &key);
	if (job == NULL && g_hash_table_size(self->jobs) >= MAX_JOBS)
	{
		/* too many tiles in flight: this one is refused, not queued */
		g_mutex_unlock(&self->lock);
		now = g_ptr_array_new_with_free_func(waiter_free);
		g_ptr_array_add(now, w);
		answer_waiters(now, NULL);
		return;
	}
	if (job == NULL)
	{
		job = g_new0(Job, 1);
		job->key = key;
		job->zoom = zoom;
		job->tx = tx;
		job->tz = tz;
		job->waiters = g_ptr_array_new_with_free_func(waiter_free);
		g_hash_table_insert(self->jobs, &job->key, job);
		g_thread_pool_push(self->pool, g_memdup2(&key, sizeof key), NULL);
	}
	g_ptr_array_add(job->waiters, w);
	g_mutex_unlock(&self->lock);
}

/* under the lock: column (cx, cz) changed */
static void
invalidate_column(
	CraftMap *self,
	gint      cx,
	gint      cz
){
	gint64 key = column_key(cx, cz);
	guint64 *gen;
	gint zoom;

	self->epoch++;
	/*
	 * Fix: CWE-770: column_gen gained an entry for every column ever
	 * edited and never lost one.  A generation only matters between a
	 * render reading it and comparing it, and renders only run as jobs: so
	 * once the table is large and no job is in flight it can start over.
	 */
	if (g_hash_table_size(self->column_gen) >= MAX_COLUMN_GEN && g_hash_table_size(self->jobs) == 0)
		g_hash_table_remove_all(self->column_gen);
	gen = g_hash_table_lookup(self->column_gen, &key);
	if (gen == NULL)
	{
		gen = g_new0(guint64, 1);
		g_hash_table_insert(self->column_gen, g_memdup2(&key, sizeof key), gen);
	}
	*gen = self->epoch;
	if (g_hash_table_contains(self->columns, &key))
	{
		Column *c = g_hash_table_lookup(self->columns, &key);

		g_queue_unlink(&self->columns_lru, &c->link);
		g_hash_table_remove(self->columns, &key);
	}
	for (zoom = 0; zoom <= CRAFT_MAP_MAX_ZOOM; zoom++)
	{
		gint span = CRAFT_MAP_TILE_SIZE << zoom;
		gint tx = floor_div(cx * CRAFT_CHUNK_SIZE, span);
		gint tz = floor_div(cz * CRAFT_CHUNK_SIZE, span);
		gint64 tk = tile_key(zoom, tx, tz);
		Tile *t = g_hash_table_lookup(self->tiles, &tk);
		Job *job = g_hash_table_lookup(self->jobs, &tk);

		if (t != NULL)
		{
			g_queue_unlink(&self->tiles_lru, &t->link);
			g_hash_table_remove(self->tiles, &tk);
		}
		if (job != NULL)
			job->stale = TRUE;
		if (zoom == 0)
		{
			gint64 change = tk;

			g_hash_table_add(self->changes, g_memdup2(&change, sizeof change));
		}
	}
}

/**
 * craft_map_update_chunk:
 * @self: a map
 * @cx: chunk X
 * @cy: chunk Y
 * @cz: chunk Z
 * @copy: (transfer full): a copy of the chunk as it is now
 *
 * Hands in the content of a loaded chunk that changed since it was
 * stored; it is drawn until craft_map_forget_chunk() says a save caught
 * up.  The server calls this from its global tick.
 */
void
craft_map_update_chunk(
	CraftMap      *self,
	gint           cx,
	gint           cy,
	gint           cz,
	LrgVoxelChunk *copy
){
	gint64 key = chunk_key(cx, cy, cz);

	g_return_if_fail(CRAFT_IS_MAP(self));
	g_return_if_fail(LRG_IS_VOXEL_CHUNK(copy));
	g_mutex_lock(&self->lock);
	g_hash_table_replace(self->live, g_memdup2(&key, sizeof key), copy);
	invalidate_column(self, cx, cz);
	g_mutex_unlock(&self->lock);
}

/**
 * craft_map_forget_chunk:
 * @self: a map
 * @cx: chunk X
 * @cy: chunk Y
 * @cz: chunk Z
 *
 * A save of the chunk was queued: storage holds the newest content now,
 * so the live copy (if any) goes and its column is drawn again.
 */
void
craft_map_forget_chunk(
	CraftMap *self,
	gint      cx,
	gint      cy,
	gint      cz
){
	gint64 key = chunk_key(cx, cy, cz);

	g_return_if_fail(CRAFT_IS_MAP(self));
	g_mutex_lock(&self->lock);
	g_hash_table_remove(self->live, &key);
	invalidate_column(self, cx, cz);
	g_mutex_unlock(&self->lock);
}

/**
 * craft_map_take_changes:
 * @self: a map
 *
 * The zoom-0 tiles that changed since the last call (the portal tells
 * browsers to reload them, and the zoomed-out tiles above them).
 *
 * Returns: (transfer full) (element-type gint): pairs of tile X and Z
 */
GArray *
craft_map_take_changes(
	CraftMap *self
){
	GArray *out;
	GHashTableIter iter;
	gpointer k;

	g_return_val_if_fail(CRAFT_IS_MAP(self), NULL);
	out = g_array_new(FALSE, FALSE, sizeof(gint));
	g_mutex_lock(&self->lock);
	g_hash_table_iter_init(&iter, self->changes);
	while (g_hash_table_iter_next(&iter, &k, NULL))
	{
		guint64 key = (guint64)*(gint64 *)k;
		/* sign-extend the 30-bit fields back */
		gint tx = (gint)((gint32)((guint32)((key >> 30) & 0x3fffffffu) << 2) >> 2);
		gint tz = (gint)((gint32)((guint32)(key & 0x3fffffffu) << 2) >> 2);

		g_array_append_val(out, tx);
		g_array_append_val(out, tz);
	}
	g_hash_table_remove_all(self->changes);
	g_mutex_unlock(&self->lock);
	return out;
}

/**
 * craft_map_get_epoch:
 * @self: a map
 *
 * Returns: a number that grows whenever any part of the map changes
 */
guint64
craft_map_get_epoch(
	CraftMap *self
){
	guint64 epoch;

	g_return_val_if_fail(CRAFT_IS_MAP(self), 0);
	g_mutex_lock(&self->lock);
	epoch = self->epoch;
	g_mutex_unlock(&self->lock);
	return epoch;
}

/**
 * craft_map_shutdown:
 * @self: a map
 *
 * Stops the workers: tiles being rendered finish, queued ones are not
 * rendered, and everyone still waiting gets %NULL.  Call it while the
 * waiters' contexts still run (before the web listener stops).
 */
void
craft_map_shutdown(
	CraftMap *self
){
	g_autoptr(GPtrArray) left = NULL;
	GHashTableIter iter;
	gpointer v;
	guint i;

	g_return_if_fail(CRAFT_IS_MAP(self));
	g_mutex_lock(&self->lock);
	if (self->shut_down)
	{
		g_mutex_unlock(&self->lock);
		return;
	}
	self->shut_down = TRUE;
	g_mutex_unlock(&self->lock);

	/* queued keys are freed unrendered; running renders finish */
	g_thread_pool_free(self->pool, TRUE, TRUE);
	self->pool = NULL;

	left = g_ptr_array_new_with_free_func((GDestroyNotify)g_ptr_array_unref);
	g_mutex_lock(&self->lock);
	g_hash_table_iter_init(&iter, self->jobs);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		g_ptr_array_add(left, g_ptr_array_ref(((Job *)v)->waiters));
	g_hash_table_remove_all(self->jobs);
	g_mutex_unlock(&self->lock);
	for (i = 0; i < left->len; i++)
		answer_waiters(g_ptr_array_index(left, i), NULL);
}
