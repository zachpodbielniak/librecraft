/* craft-claims.h - land claims: who may build, use and fight where (0.43)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_CLAIMS_H
#define CRAFT_CLAIMS_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CraftClaimRole:
 * @CRAFT_CLAIM_ROLE_VISITOR: anyone else: may walk in, nothing more
 * @CRAFT_CLAIM_ROLE_CONTAINER: may open containers, machines and computers
 * @CRAFT_CLAIM_ROLE_MEMBER: may build, break, farm and use everything
 * @CRAFT_CLAIM_ROLE_COOWNER: a member who may trust others and set flags
 * @CRAFT_CLAIM_ROLE_OWNER: its owner (or an operator in an admin claim)
 *
 * What a player is in a claim; each includes the ones before it.
 */
typedef enum
{
	CRAFT_CLAIM_ROLE_VISITOR,
	CRAFT_CLAIM_ROLE_CONTAINER,
	CRAFT_CLAIM_ROLE_MEMBER,
	CRAFT_CLAIM_ROLE_COOWNER,
	CRAFT_CLAIM_ROLE_OWNER
} CraftClaimRole;

/**
 * CraftClaimFlags:
 * @CRAFT_CLAIM_FLAG_PVP: players may hurt each other in it
 * @CRAFT_CLAIM_FLAG_EXPLOSIONS: explosions break its blocks
 * @CRAFT_CLAIM_FLAG_FIRE: fire spreads in it
 * @CRAFT_CLAIM_FLAG_MONSTERS: monsters spawn in it
 * @CRAFT_CLAIM_FLAG_ROBOTS: visitors' robots may work in it (as a member)
 * @CRAFT_CLAIM_FLAG_STORMS: a storm's wind breaks and its floods spill onto its blocks (0.68)
 *
 * What a claim allows of everyone.
 */
typedef enum /*< flags >*/
{
	CRAFT_CLAIM_FLAG_PVP        = 1 << 0,
	CRAFT_CLAIM_FLAG_EXPLOSIONS = 1 << 1,
	CRAFT_CLAIM_FLAG_FIRE       = 1 << 2,
	CRAFT_CLAIM_FLAG_MONSTERS   = 1 << 3,
	CRAFT_CLAIM_FLAG_ROBOTS     = 1 << 4,
	CRAFT_CLAIM_FLAG_STORMS     = 1 << 5
} CraftClaimFlags;

#define CRAFT_CLAIM_N_FLAGS (6)

/**
 * CraftClaimAction:
 * @CRAFT_CLAIM_ACTION_BUILD: break, place, farm, pour, hurt animals
 * @CRAFT_CLAIM_ACTION_USE: open a container, machine or computer, ride
 * @CRAFT_CLAIM_ACTION_MANAGE: trust, untrust, set flags, rename
 *
 * What someone wants to do in a claim (the role it needs: member,
 * container, co-owner).
 */
typedef enum
{
	CRAFT_CLAIM_ACTION_BUILD,
	CRAFT_CLAIM_ACTION_USE,
	CRAFT_CLAIM_ACTION_MANAGE
} CraftClaimAction;

/**
 * CraftClaim:
 * @id: its number, never reused in a world
 * @name: what it is called
 * @owner: (nullable): its owner's player name; %NULL for an admin claim
 * @x0: its west edge (blocks, inclusive)
 * @z0: its north edge
 * @x1: its east edge
 * @z1: its south edge
 * @flags: #CraftClaimFlags
 * @message: (nullable): what players are told as they walk in
 * @created: world time it was made
 * @trust: (element-type utf8 CraftClaimRole): player name → role
 *
 * One claim: whole columns from the bottom of the world to the top.  In a
 * #CraftClaimSet it is never changed (an edit makes a new set).
 */
typedef struct
{
	guint        id;
	gchar       *name;
	gchar       *owner;
	gint         x0;
	gint         z0;
	gint         x1;
	gint         z1;
	guint        flags;
	gchar       *message;
	guint64      created;
	GHashTable  *trust;
} CraftClaim;

CraftClaim *
craft_claim_new(
	guint        id,
	const gchar *owner,
	gint         x0,
	gint         z0,
	gint         x1,
	gint         z1
);

CraftClaim *
craft_claim_copy(
	const CraftClaim *self
);

void
craft_claim_free(
	CraftClaim *self
);

CraftClaimRole
craft_claim_get_role(
	const CraftClaim *self,
	const gchar      *player
);

gint64
craft_claim_get_area(
	const CraftClaim *self
);

gboolean
craft_claim_contains(
	const CraftClaim *self,
	gint              x,
	gint              z
);

const gchar *
craft_claim_role_to_string(
	CraftClaimRole role
);

gboolean
craft_claim_role_from_string(
	const gchar    *text,
	CraftClaimRole *out
);

const gchar *
craft_claim_flag_to_string(
	guint flag
);

guint
craft_claim_flag_from_string(
	const gchar *text
);

CraftClaimRole
craft_claim_action_needs(
	CraftClaimAction action
);

gboolean
craft_claim_name_is_valid(
	const gchar *player
);

/* ── an immutable set of claims with a spatial index ─────────────────── */

#define CRAFT_TYPE_CLAIM_SET (craft_claim_set_get_type())

typedef struct _CraftClaimSet CraftClaimSet;

GType
craft_claim_set_get_type(void) G_GNUC_CONST;

CraftClaimSet *
craft_claim_set_new(
	GPtrArray *claims
);

CraftClaimSet *
craft_claim_set_ref(
	CraftClaimSet *self
);

void
craft_claim_set_unref(
	CraftClaimSet *self
);

guint
craft_claim_set_get_count(
	CraftClaimSet *self
);

const CraftClaim *
craft_claim_set_get(
	CraftClaimSet *self,
	guint          index
);

const CraftClaim *
craft_claim_set_at(
	CraftClaimSet *self,
	gint           x,
	gint           z
);

const CraftClaim *
craft_claim_set_find(
	CraftClaimSet *self,
	guint          id
);

const CraftClaim *
craft_claim_set_overlaps(
	CraftClaimSet *self,
	gint           x0,
	gint           z0,
	gint           x1,
	gint           z1,
	guint          except
);

gboolean
craft_claim_set_any_without(
	CraftClaimSet *self,
	gint           x0,
	gint           z0,
	gint           x1,
	gint           z1,
	guint          flag
);

gint64
craft_claim_set_area_of(
	CraftClaimSet *self,
	const gchar   *owner,
	guint         *count
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftClaimSet, craft_claim_set_unref)

G_END_DECLS

#endif /* CRAFT_CLAIMS_H */
