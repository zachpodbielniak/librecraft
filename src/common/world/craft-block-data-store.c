/* craft-block-data-store.c - per-chunk block entities and block ticks on disk
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The voxel ids of a chunk live in libregnum's region files; what a few
 * blocks carry beyond their id (a furnace's contents, water that is about
 * to flow) lives here, one file per 4 x 4 chunk-column section:
 *
 *   blockdata/s.<sx>.<sz>.gvariant     a((iii)v)  chunk → CRAFT_BLOCK_DATA_TYPE_STRING
 *
 * Sections are read on first use and kept; flush() writes the changed
 * ones atomically.  Every entry point takes the store's mutex, so loading
 * workers, region threads and the saving thread may call it at once.
 * Chunks with nothing to store are simply absent.
 */

#include "librecraft.h"

#include <glib/gstdio.h>

#define SECTION_SHIFT (2)   /* 4 chunks: the server's sections */

typedef struct
{
	GHashTable *chunks;   /* gint64 chunk key (owned) → GVariant (owned) */
	gboolean    dirty;
} Section;

struct _CraftBlockDataStore
{
	GObject     parent_instance;

	gchar      *directory;
	GMutex      lock;
	GHashTable *sections;  /* gint64 section key (owned) → Section* (owned) */
};

G_DEFINE_FINAL_TYPE(CraftBlockDataStore, craft_block_data_store, G_TYPE_OBJECT)

static void
section_free(
	gpointer data
){
	Section *s = data;

	g_hash_table_unref(s->chunks);
	g_free(s);
}

static void
craft_block_data_store_finalize(
	GObject *object
){
	CraftBlockDataStore *self = CRAFT_BLOCK_DATA_STORE(object);

	g_clear_pointer(&self->sections, g_hash_table_unref);
	g_clear_pointer(&self->directory, g_free);
	g_mutex_clear(&self->lock);
	G_OBJECT_CLASS(craft_block_data_store_parent_class)->finalize(object);
}

static void
craft_block_data_store_class_init(
	CraftBlockDataStoreClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_block_data_store_finalize;
}

static void
craft_block_data_store_init(
	CraftBlockDataStore *self
){
	g_mutex_init(&self->lock);
	self->sections = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, section_free);
}

/**
 * craft_block_data_store_new:
 * @directory: (type filename): the world's blockdata/ directory (created
 *   on the first flush)
 *
 * Returns: (transfer full): a store
 */
CraftBlockDataStore *
craft_block_data_store_new(
	const gchar *directory
){
	CraftBlockDataStore *self;

	g_return_val_if_fail(directory != NULL, NULL);
	self = g_object_new(CRAFT_TYPE_BLOCK_DATA_STORE, NULL);
	self->directory = g_strdup(directory);
	return self;
}

static gint64
section_key(
	gint cx,
	gint cz
){
	return ((gint64)(cx >> SECTION_SHIFT) << 32) | (guint32)(cz >> SECTION_SHIFT);
}

static gchar *
section_path(
	CraftBlockDataStore *self,
	gint64               key
){
	g_autofree gchar *name = g_strdup_printf("s.%d.%d.gvariant", (gint)(key >> 32), (gint)(guint32)key);

	return g_build_filename(self->directory, name, NULL);
}

/*
 * section_get:
 *
 * The section holding chunk (cx, cz), read from disk the first time.
 * Called with the lock held.  A file that does not parse as the expected
 * type is an error rather than silently empty, so a damaged file is not
 * overwritten by the next flush.
 */
static Section *
section_get(
	CraftBlockDataStore  *self,
	gint                  cx,
	gint                  cz,
	GError              **error
){
	gint64 key = section_key(cx, cz);
	Section *s = g_hash_table_lookup(self->sections, &key);
	g_autofree gchar *path = NULL;
	g_autofree gchar *contents = NULL;
	gsize length;
	g_autoptr(GError) local = NULL;

	if (s != NULL)
		return s;
	path = section_path(self, key);
	s = g_new0(Section, 1);
	s->chunks = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, (GDestroyNotify)g_variant_unref);
	if (g_file_get_contents(path, &contents, &length, &local))
	{
		g_autoptr(GBytes) bytes = g_bytes_new_take(g_steal_pointer(&contents), length);
		g_autoptr(GVariant) root = g_variant_ref_sink(g_variant_new_from_bytes(G_VARIANT_TYPE("a((iii)v)"), bytes, FALSE));
		GVariantIter iter;
		gint x;
		gint y;
		gint z;
		GVariant *value;

		if (!g_variant_is_normal_form(root))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: damaged block data", path);
			section_free(s);
			return NULL;
		}
		g_variant_iter_init(&iter, root);
		while (g_variant_iter_next(&iter, "((iii)v)", &x, &y, &z, &value))
		{
			CraftChunkPos p = { x, y, z };
			gint64 *ck = g_new(gint64, 1);

			if (!g_variant_is_of_type(value, G_VARIANT_TYPE(CRAFT_BLOCK_DATA_TYPE_STRING)))
			{
				g_free(ck);
				g_variant_unref(value);
				continue;
			}
			*ck = craft_chunk_pos_key(&p);
			g_hash_table_replace(s->chunks, ck, value);
		}
	}
	else if (!g_error_matches(local, G_FILE_ERROR, G_FILE_ERROR_NOENT))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", path, local->message);
		section_free(s);
		return NULL;
	}
	g_hash_table_insert(self->sections, g_memdup2(&key, sizeof(key)), s);
	return s;
}

/**
 * craft_block_data_store_load_chunk:
 * @self: a store
 * @cx: chunk X
 * @cy: chunk Y
 * @cz: chunk Z
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the chunk's data
 *   (%CRAFT_BLOCK_DATA_TYPE_STRING), or %NULL when it has none (@error
 *   unset) or its section file cannot be read (@error set)
 */
GVariant *
craft_block_data_store_load_chunk(
	CraftBlockDataStore  *self,
	gint                  cx,
	gint                  cy,
	gint                  cz,
	GError              **error
){
	g_autoptr(GMutexLocker) locker = NULL;
	CraftChunkPos p = { cx, cy, cz };
	gint64 key = craft_chunk_pos_key(&p);
	Section *s;
	GVariant *v;

	g_return_val_if_fail(CRAFT_IS_BLOCK_DATA_STORE(self), NULL);
	locker = g_mutex_locker_new(&self->lock);
	s = section_get(self, cx, cz, error);
	if (s == NULL)
		return NULL;
	v = g_hash_table_lookup(s->chunks, &key);
	return (v != NULL) ? g_variant_ref(v) : NULL;
}

/**
 * craft_block_data_store_save_chunk:
 * @self: a store
 * @cx: chunk X
 * @cy: chunk Y
 * @cz: chunk Z
 * @data: (transfer full) (nullable): the chunk's data
 *   (%CRAFT_BLOCK_DATA_TYPE_STRING; a floating reference is sunk), or
 *   %NULL when it has none
 *
 * Records a chunk's data for the next flush.  A section that cannot be
 * read is left alone (and logged): its file is not overwritten.
 */
void
craft_block_data_store_save_chunk(
	CraftBlockDataStore *self,
	gint                 cx,
	gint                 cy,
	gint                 cz,
	GVariant            *data
){
	g_autoptr(GMutexLocker) locker = NULL;
	g_autoptr(GVariant) owned = NULL;
	g_autoptr(GError) error = NULL;
	CraftChunkPos p = { cx, cy, cz };
	gint64 key = craft_chunk_pos_key(&p);
	Section *s;
	gboolean empty;

	g_return_if_fail(CRAFT_IS_BLOCK_DATA_STORE(self));
	if (data != NULL)
	{
		g_autoptr(GVariant) a = NULL;
		g_autoptr(GVariant) b = NULL;

		owned = g_variant_take_ref(data);
		g_return_if_fail(g_variant_is_of_type(owned, G_VARIANT_TYPE(CRAFT_BLOCK_DATA_TYPE_STRING)));
		a = g_variant_get_child_value(owned, 0);
		b = g_variant_get_child_value(owned, 1);
		empty = (g_variant_n_children(a) == 0 && g_variant_n_children(b) == 0);
	}
	else
	{
		empty = TRUE;
	}

	locker = g_mutex_locker_new(&self->lock);
	s = section_get(self, cx, cz, &error);
	if (s == NULL)
	{
		g_warning("block data of chunk %d,%d,%d not saved: %s", cx, cy, cz, error->message);
		return;
	}
	if (empty)
	{
		if (g_hash_table_remove(s->chunks, &key))
			s->dirty = TRUE;
		return;
	}
	g_hash_table_replace(s->chunks, g_memdup2(&key, sizeof(key)), g_steal_pointer(&owned));
	s->dirty = TRUE;
}

/**
 * craft_block_data_store_flush:
 * @self: a store
 * @error: return location for a #GError
 *
 * Writes every changed section (atomically: a crash leaves the old or the
 * new file).  An emptied section's file is removed.
 *
 * Returns: %TRUE on success
 */
gboolean
craft_block_data_store_flush(
	CraftBlockDataStore  *self,
	GError              **error
){
	g_autoptr(GMutexLocker) locker = NULL;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	g_return_val_if_fail(CRAFT_IS_BLOCK_DATA_STORE(self), FALSE);
	locker = g_mutex_locker_new(&self->lock);
	if (g_mkdir_with_parents(self->directory, 0755) != 0)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", self->directory, g_strerror(errno));
		return FALSE;
	}
	g_hash_table_iter_init(&iter, self->sections);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		Section *s = v;
		g_autofree gchar *path = NULL;
		g_autoptr(GError) local = NULL;

		if (!s->dirty)
			continue;
		path = section_path(self, *(gint64 *)k);
		if (g_hash_table_size(s->chunks) == 0)
		{
			if (g_unlink(path) != 0 && errno != ENOENT)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", path, g_strerror(errno));
				return FALSE;
			}
		}
		else
		{
			GVariantBuilder b;
			GHashTableIter ci;
			gpointer ck;
			gpointer cv;
			g_autoptr(GVariant) root = NULL;

			g_variant_builder_init(&b, G_VARIANT_TYPE("a((iii)v)"));
			g_hash_table_iter_init(&ci, s->chunks);
			while (g_hash_table_iter_next(&ci, &ck, &cv))
			{
				CraftChunkPos p;

				craft_chunk_pos_from_key(*(gint64 *)ck, &p);
				g_variant_builder_add(&b, "((iii)v)", p.x, p.y, p.z, (GVariant *)cv);
			}
			root = g_variant_ref_sink(g_variant_builder_end(&b));
			if (!g_file_set_contents(path, g_variant_get_data(root), (gssize)g_variant_get_size(root), &local))
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", path, local->message);
				return FALSE;
			}
		}
		s->dirty = FALSE;
	}
	return TRUE;
}
