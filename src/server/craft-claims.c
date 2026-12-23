/* craft-claims.c - claims and immutable claim sets with a column index (0.43)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A claim is a rectangle of whole columns with an owner, a list of
 * trusted players and their roles, and flags.  Claims are read far more
 * than they change (every dig, place and use asks), so they are kept as a
 * CraftClaimSet: an immutable, refcounted list with an index from 32 x 32
 * column cells to the claims touching them.  An edit builds a new set
 * (craft-claims-server.c); readers keep the one they hold.
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"

#include <string.h>

#define CELL_SHIFT (5)

/* ── one claim ───────────────────────────────────────────────────────── */

/* trust is kept by player name, matched as owners are: case aside */
static guint
name_hash(
	gconstpointer key
){
	g_autofree gchar *low = g_ascii_strdown(key, -1);

	return g_str_hash(low);
}

static gboolean
name_equal(
	gconstpointer a,
	gconstpointer b
){
	return g_ascii_strcasecmp(a, b) == 0;
}

/**
 * craft_claim_new:
 * @id: its number
 * @owner: (nullable): its owner (%NULL: an admin claim)
 * @x0: one corner, block X
 * @z0: one corner, block Z
 * @x1: the other corner, block X
 * @z1: the other corner, block Z
 *
 * Returns: (transfer full): a claim over the columns between the corners,
 *   with no trust, no flags and a name from its owner
 */
CraftClaim *
craft_claim_new(
	guint        id,
	const gchar *owner,
	gint         x0,
	gint         z0,
	gint         x1,
	gint         z1
){
	CraftClaim *self = g_new0(CraftClaim, 1);

	self->id = id;
	self->owner = g_strdup(owner);
	self->x0 = MIN(x0, x1);
	self->x1 = MAX(x0, x1);
	self->z0 = MIN(z0, z1);
	self->z1 = MAX(z0, z1);
	self->name = (owner != NULL) ? g_strdup_printf("%s's claim", owner) : g_strdup_printf("Admin claim %u", id);
	self->trust = g_hash_table_new_full(name_hash, name_equal, g_free, NULL);
	return self;
}

/**
 * craft_claim_copy:
 * @self: a claim
 *
 * Returns: (transfer full): a deep copy
 */
CraftClaim *
craft_claim_copy(
	const CraftClaim *self
){
	CraftClaim *c;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	g_return_val_if_fail(self != NULL, NULL);
	c = g_new0(CraftClaim, 1);
	*c = *self;
	c->name = g_strdup(self->name);
	c->owner = g_strdup(self->owner);
	c->message = g_strdup(self->message);
	c->trust = g_hash_table_new_full(name_hash, name_equal, g_free, NULL);
	g_hash_table_iter_init(&iter, self->trust);
	while (g_hash_table_iter_next(&iter, &k, &v))
		g_hash_table_insert(c->trust, g_strdup(k), v);
	return c;
}

/**
 * craft_claim_free:
 * @self: (nullable): a claim
 */
void
craft_claim_free(
	CraftClaim *self
){
	if (self == NULL)
		return;
	g_free(self->name);
	g_free(self->owner);
	g_free(self->message);
	g_clear_pointer(&self->trust, g_hash_table_unref);
	g_free(self);
}

/**
 * craft_claim_get_role:
 * @self: a claim
 * @player: (nullable): a player's name
 *
 * Returns: what @player is in it (visitor for %NULL)
 */
CraftClaimRole
craft_claim_get_role(
	const CraftClaim *self,
	const gchar      *player
){
	gpointer v;

	g_return_val_if_fail(self != NULL, CRAFT_CLAIM_ROLE_VISITOR);
	if (player == NULL)
		return CRAFT_CLAIM_ROLE_VISITOR;
	if (self->owner != NULL && g_ascii_strcasecmp(self->owner, player) == 0)
		return CRAFT_CLAIM_ROLE_OWNER;
	v = g_hash_table_lookup(self->trust, player);
	return (v != NULL) ? (CraftClaimRole)CLAMP(GPOINTER_TO_UINT(v), CRAFT_CLAIM_ROLE_CONTAINER, CRAFT_CLAIM_ROLE_COOWNER)
	                   : CRAFT_CLAIM_ROLE_VISITOR;
}

/**
 * craft_claim_get_area:
 * @self: a claim
 *
 * Returns: how many columns it covers
 */
gint64
craft_claim_get_area(
	const CraftClaim *self
){
	g_return_val_if_fail(self != NULL, 0);
	return ((gint64)self->x1 - self->x0 + 1) * ((gint64)self->z1 - self->z0 + 1);
}

/**
 * craft_claim_contains:
 * @self: a claim
 * @x: block X
 * @z: block Z
 *
 * Returns: whether the column is in it
 */
gboolean
craft_claim_contains(
	const CraftClaim *self,
	gint              x,
	gint              z
){
	g_return_val_if_fail(self != NULL, FALSE);
	return x >= self->x0 && x <= self->x1 && z >= self->z0 && z <= self->z1;
}

static const gchar *const role_names[] = { "visitor", "container", "member", "co-owner", "owner" };
static const gchar *const flag_names[CRAFT_CLAIM_N_FLAGS] = { "pvp", "explosions", "fire", "monsters", "robots", "storms" };

/**
 * craft_claim_role_to_string:
 * @role: a role
 *
 * Returns: (transfer none): its name
 */
const gchar *
craft_claim_role_to_string(
	CraftClaimRole role
){
	return ((guint)role < G_N_ELEMENTS(role_names)) ? role_names[role] : "visitor";
}

/**
 * craft_claim_role_from_string:
 * @text: a role's name (trustable ones: container, member, co-owner)
 * @out: (out): the role
 *
 * Returns: whether @text names a role one may be trusted with
 */
gboolean
craft_claim_role_from_string(
	const gchar    *text,
	CraftClaimRole *out
){
	guint i;

	for (i = CRAFT_CLAIM_ROLE_CONTAINER; i <= CRAFT_CLAIM_ROLE_COOWNER; i++)
		if (g_strcmp0(text, role_names[i]) == 0)
		{
			*out = (CraftClaimRole)i;
			return TRUE;
		}
	if (g_strcmp0(text, "coowner") == 0)
	{
		*out = CRAFT_CLAIM_ROLE_COOWNER;
		return TRUE;
	}
	return FALSE;
}

/**
 * craft_claim_flag_to_string:
 * @flag: one #CraftClaimFlags bit
 *
 * Returns: (transfer none) (nullable): its name
 */
const gchar *
craft_claim_flag_to_string(
	guint flag
){
	guint i;

	for (i = 0; i < CRAFT_CLAIM_N_FLAGS; i++)
		if (flag == (1u << i))
			return flag_names[i];
	return NULL;
}

/**
 * craft_claim_flag_from_string:
 * @text: a flag's name
 *
 * Returns: its bit, 0 when unknown
 */
guint
craft_claim_flag_from_string(
	const gchar *text
){
	guint i;

	for (i = 0; i < CRAFT_CLAIM_N_FLAGS; i++)
		if (g_strcmp0(text, flag_names[i]) == 0)
			return 1u << i;
	return 0;
}

/**
 * craft_claim_action_needs:
 * @action: an action
 *
 * Returns: the least role that may do it
 */
CraftClaimRole
craft_claim_action_needs(
	CraftClaimAction action
){
	switch (action)
	{
	case CRAFT_CLAIM_ACTION_USE:
		return CRAFT_CLAIM_ROLE_CONTAINER;
	case CRAFT_CLAIM_ACTION_MANAGE:
		return CRAFT_CLAIM_ROLE_COOWNER;
	case CRAFT_CLAIM_ACTION_BUILD:
	default:
		return CRAFT_CLAIM_ROLE_MEMBER;
	}
}

/**
 * craft_claim_name_is_valid:
 * @player: (nullable): a player name
 *
 * Returns: whether it is a name a player may have (1-16 letters, digits
 *   and underscores): what claims.yaml and commands accept
 */
gboolean
craft_claim_name_is_valid(
	const gchar *player
){
	gsize n;
	gsize i;

	if (player == NULL)
		return FALSE;
	n = strlen(player);
	if (n == 0 || n > 16)
		return FALSE;
	for (i = 0; i < n; i++)
		if (!g_ascii_isalnum(player[i]) && player[i] != '_')
			return FALSE;
	return TRUE;
}

/* ── the set ─────────────────────────────────────────────────────────── */

struct _CraftClaimSet
{
	gint        ref_count;
	GPtrArray  *claims;   /* (element-type CraftClaim) owned */
	GHashTable *cells;    /* cell key → GPtrArray of claims (unowned) */
};

G_DEFINE_BOXED_TYPE(CraftClaimSet, craft_claim_set, craft_claim_set_ref, craft_claim_set_unref)

static gint64
cell_key(
	gint cx,
	gint cz
){
	return ((gint64)cx << 32) | (guint32)cz;
}

static void
free_ptr_array(
	gpointer data
){
	g_ptr_array_unref(data);
}

/**
 * craft_claim_set_new:
 * @claims: (transfer full) (element-type CraftClaim): the claims (taken,
 *   with their free function)
 *
 * Returns: (transfer full): an immutable set indexed by column cell
 */
CraftClaimSet *
craft_claim_set_new(
	GPtrArray *claims
){
	CraftClaimSet *self = g_new0(CraftClaimSet, 1);
	guint i;

	self->ref_count = 1;
	self->claims = (claims != NULL) ? claims : g_ptr_array_new_with_free_func((GDestroyNotify)craft_claim_free);
	self->cells = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, free_ptr_array);
	for (i = 0; i < self->claims->len; i++)
	{
		CraftClaim *c = g_ptr_array_index(self->claims, i);
		gint cx;
		gint cz;

		for (cx = c->x0 >> CELL_SHIFT; cx <= c->x1 >> CELL_SHIFT; cx++)
			for (cz = c->z0 >> CELL_SHIFT; cz <= c->z1 >> CELL_SHIFT; cz++)
			{
				gint64 key = cell_key(cx, cz);
				GPtrArray *list = g_hash_table_lookup(self->cells, &key);

				if (list == NULL)
				{
					list = g_ptr_array_new();
					g_hash_table_insert(self->cells, g_memdup2(&key, sizeof(key)), list);
				}
				g_ptr_array_add(list, c);
			}
	}
	return self;
}

/**
 * craft_claim_set_ref:
 * @self: a set
 *
 * Returns: (transfer full): @self
 */
CraftClaimSet *
craft_claim_set_ref(
	CraftClaimSet *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * craft_claim_set_unref:
 * @self: (transfer full): a set
 */
void
craft_claim_set_unref(
	CraftClaimSet *self
){
	g_return_if_fail(self != NULL);
	if (!g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_hash_table_unref(self->cells);
	g_ptr_array_unref(self->claims);
	g_free(self);
}

/**
 * craft_claim_set_get_count:
 * @self: a set
 *
 * Returns: how many claims it holds
 */
guint
craft_claim_set_get_count(
	CraftClaimSet *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->claims->len;
}

/**
 * craft_claim_set_get:
 * @self: a set
 * @index: 0..count-1
 *
 * Returns: (transfer none) (nullable): a claim, valid while @self is held
 */
const CraftClaim *
craft_claim_set_get(
	CraftClaimSet *self,
	guint          index
){
	g_return_val_if_fail(self != NULL, NULL);
	return (index < self->claims->len) ? g_ptr_array_index(self->claims, index) : NULL;
}

/**
 * craft_claim_set_at:
 * @self: a set
 * @x: block X
 * @z: block Z
 *
 * Returns: (transfer none) (nullable): the claim over that column
 */
const CraftClaim *
craft_claim_set_at(
	CraftClaimSet *self,
	gint           x,
	gint           z
){
	gint64 key = cell_key(x >> CELL_SHIFT, z >> CELL_SHIFT);
	GPtrArray *list;
	guint i;

	g_return_val_if_fail(self != NULL, NULL);
	list = g_hash_table_lookup(self->cells, &key);
	for (i = 0; list != NULL && i < list->len; i++)
		if (craft_claim_contains(g_ptr_array_index(list, i), x, z))
			return g_ptr_array_index(list, i);
	return NULL;
}

/**
 * craft_claim_set_find:
 * @self: a set
 * @id: a claim's number
 *
 * Returns: (transfer none) (nullable): that claim
 */
const CraftClaim *
craft_claim_set_find(
	CraftClaimSet *self,
	guint          id
){
	guint i;

	g_return_val_if_fail(self != NULL, NULL);
	for (i = 0; i < self->claims->len; i++)
		if (((CraftClaim *)g_ptr_array_index(self->claims, i))->id == id)
			return g_ptr_array_index(self->claims, i);
	return NULL;
}

/**
 * craft_claim_set_overlaps:
 * @self: a set
 * @x0: one corner
 * @z0: one corner
 * @x1: the other
 * @z1: the other
 * @except: a claim to leave out (a resize), 0: none
 *
 * Returns: (transfer none) (nullable): a claim overlapping the rectangle
 */
const CraftClaim *
craft_claim_set_overlaps(
	CraftClaimSet *self,
	gint           x0,
	gint           z0,
	gint           x1,
	gint           z1,
	guint          except
){
	gint lx = MIN(x0, x1);
	gint hx = MAX(x0, x1);
	gint lz = MIN(z0, z1);
	gint hz = MAX(z0, z1);
	guint i;

	g_return_val_if_fail(self != NULL, NULL);
	for (i = 0; i < self->claims->len; i++)
	{
		const CraftClaim *c = g_ptr_array_index(self->claims, i);

		if (c->id != except && c->x0 <= hx && c->x1 >= lx && c->z0 <= hz && c->z1 >= lz)
			return c;
	}
	return NULL;
}

/**
 * craft_claim_set_any_without:
 * @self: a set
 * @x0: one corner of an area
 * @z0: one corner
 * @x1: the other
 * @z1: the other
 * @flag: a #CraftClaimFlags bit
 *
 * Returns: whether any claim touching the area does not allow @flag (an
 *   explosion over it breaks nothing)
 */
gboolean
craft_claim_set_any_without(
	CraftClaimSet *self,
	gint           x0,
	gint           z0,
	gint           x1,
	gint           z1,
	guint          flag
){
	gint cx;
	gint cz;
	guint i;

	g_return_val_if_fail(self != NULL, FALSE);
	for (cx = MIN(x0, x1) >> CELL_SHIFT; cx <= MAX(x0, x1) >> CELL_SHIFT; cx++)
		for (cz = MIN(z0, z1) >> CELL_SHIFT; cz <= MAX(z0, z1) >> CELL_SHIFT; cz++)
		{
			gint64 key = cell_key(cx, cz);
			GPtrArray *list = g_hash_table_lookup(self->cells, &key);

			for (i = 0; list != NULL && i < list->len; i++)
			{
				const CraftClaim *c = g_ptr_array_index(list, i);

				if ((c->flags & flag) == 0 && c->x0 <= MAX(x0, x1) && c->x1 >= MIN(x0, x1) &&
				    c->z0 <= MAX(z0, z1) && c->z1 >= MIN(z0, z1))
					return TRUE;
			}
		}
	return FALSE;
}

/**
 * craft_claim_set_area_of:
 * @self: a set
 * @owner: a player name
 * @count: (out) (optional): how many claims they own
 *
 * Returns: the columns @owner has claimed in all
 */
gint64
craft_claim_set_area_of(
	CraftClaimSet *self,
	const gchar   *owner,
	guint         *count
){
	gint64 area = 0;
	guint n = 0;
	guint i;

	g_return_val_if_fail(self != NULL, 0);
	for (i = 0; i < self->claims->len; i++)
	{
		const CraftClaim *c = g_ptr_array_index(self->claims, i);

		if (c->owner != NULL && owner != NULL && g_ascii_strcasecmp(c->owner, owner) == 0)
		{
			area += craft_claim_get_area(c);
			n++;
		}
	}
	if (count != NULL)
		*count = n;
	return area;
}
