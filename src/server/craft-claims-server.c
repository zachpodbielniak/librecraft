/* craft-claims-server.c - land claims on the server: checks, stakes, /claim, claims.yaml (0.43)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Threads:
 *
 *   - the global tick owns the claims (self->claim_list): every change is
 *     a /claim command run there (a stake used on a region thread queues
 *     one), and it publishes a new immutable CraftClaimSet afterwards;
 *   - region threads read self->claims directly: it is swapped only in the
 *     global phase, when no region is ticking;
 *   - the web portal reads it under claims_lock with a reference of its
 *     own (craft_claims_get), and changes claims by running commands;
 *   - the audit log (denials and changes) is a ring under audit_lock,
 *     also appended to claims-audit.log.
 *
 * A check (craft_claims_allows) asks the claim over a column what the
 * player's role is there and whether it covers the action: building
 * needs member, using containers needs container, managing co-owner.
 * Operators pass when server.claims.ops_bypass is on.  With
 * server.claims.enabled off nothing is protected.
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <glib/gstdio.h>
#include <yaml-glib.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define CLAIMS_YAML       "claims.yaml"
#define AUDIT_LOG         "claims-audit.log"
#define AUDIT_KEEP        (500)
#define AUDIT_MAX_BYTES   (4 * 1024 * 1024)  /* claims-audit.log is rotated past this */
#define MAX_CLAIMS_TOTAL  (65536)
#define CLAIM_REACH       (128)        /* blocks from a player a claim of theirs may start */
#define SYNC_RADIUS       (192)        /* claims sent to a player: this far around them */
#define SYNC_MOVE         (64)         /* resent when the player moved this far */
#define SYNC_MAX          (256)        /* at most this many in one CLAIMS packet */
#define DENY_EVERY_US     (1000000)    /* a player is told (and logged) at most once a second */
#define NAME_MAX_LEN      (48)
#define MESSAGE_MAX_LEN   (120)

/* ── helpers ─────────────────────────────────────────────────────────── */

static void
reply(
	CraftServer  *self,
	CraftSession *to,
	const gchar  *format,
	...
) G_GNUC_PRINTF(3, 4);

static void
reply(
	CraftServer  *self,
	CraftSession *to,
	const gchar  *format,
	...
){
	va_list ap;
	g_autofree gchar *text = NULL;

	va_start(ap, format);
	text = g_strdup_vprintf(format, ap);
	va_end(ap);
	craft_server_reply(self, to, text);
}

/* text a player typed made safe to keep: printable, no quotes, capped */
static gchar *
clean_text(
	const gchar *text,
	gsize        max
){
	GString *out = g_string_new(NULL);
	const gchar *p;

	for (p = text; p != NULL && *p != '\0' && out->len < max; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char_validated(p, -1);

		if (c == (gunichar)-1 || c == (gunichar)-2)
			break;
		if (!g_unichar_isprint(c) || c == '"' || c == '\\' || c == '\n' || c == '\r')
			continue;
		g_string_append_unichar(out, c);
	}
	return g_string_free(out, FALSE);
}

static gint64
cfg_int(
	CraftServer *self,
	const gchar *key
){
	return craft_config_get_int(self->config, key);
}

/* ── the audit log ───────────────────────────────────────────────────── */

/**
 * craft_claims_audit: (skip)
 * @self: the server
 * @format: what happened
 *
 * Any thread: a line in the audit log (in memory for the portal, and
 * appended to claims-audit.log).
 */
void
craft_claims_audit(
	CraftServer *self,
	const gchar *format,
	...
){
	va_list ap;
	g_autofree gchar *text = NULL;
	g_autoptr(GDateTime) now = g_date_time_new_now_utc();
	g_autofree gchar *stamp = g_date_time_format_iso8601(now);
	gchar *line;

	va_start(ap, format);
	text = g_strdup_vprintf(format, ap);
	va_end(ap);
	line = g_strdup_printf("%s  %s", stamp, text);
	g_mutex_lock(&self->audit_lock);
	g_queue_push_tail(&self->audit, line);
	while (g_queue_get_length(&self->audit) > AUDIT_KEEP)
		g_free(g_queue_pop_head(&self->audit));
	if (self->world_dir != NULL)
	{
		g_autofree gchar *path = g_build_filename(self->world_dir, AUDIT_LOG, NULL);
		FILE *f = fopen(path, "a");

		if (f != NULL)
		{
			/* Fix: CWE-770 (unbounded growth) - refusals are logged once a second per
			 * player for as long as they keep trying, so the file is rotated
			 * (one old copy) at AUDIT_MAX_BYTES instead of growing for ever */
			fseek(f, 0, SEEK_END);
			if (ftell(f) > AUDIT_MAX_BYTES)
			{
				g_autofree gchar *old_path = g_strconcat(path, ".1", NULL);

				fclose(f);
				g_rename(path, old_path);
				f = fopen(path, "a");
			}
			if (f != NULL)
			{
				fprintf(f, "%s\n", line);
				fclose(f);
			}
		}
	}
	g_mutex_unlock(&self->audit_lock);
}

/**
 * craft_claims_get_audit: (skip)
 * @self: the server
 *
 * Any thread.
 *
 * Returns: (transfer full): the latest audit lines, newest first
 */
gchar **
craft_claims_get_audit(
	CraftServer *self
){
	GPtrArray *out = g_ptr_array_new();
	GList *l;

	g_mutex_lock(&self->audit_lock);
	for (l = self->audit.tail; l != NULL; l = l->prev)
		g_ptr_array_add(out, g_strdup(l->data));
	g_mutex_unlock(&self->audit_lock);
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/* ── the published set ───────────────────────────────────────────────── */

/*
 * publish:
 *
 * Global phase: a new immutable set from the claim list; region threads
 * see it from their next tick, the portal from its next read.
 */
static void
publish(
	CraftServer *self
){
	GPtrArray *copy = g_ptr_array_new_with_free_func((GDestroyNotify)craft_claim_free);
	CraftClaimSet *old;
	guint i;
	GHashTableIter iter;
	gpointer v;

	for (i = 0; i < self->claim_list->len; i++)
		g_ptr_array_add(copy, craft_claim_copy(g_ptr_array_index(self->claim_list, i)));
	g_mutex_lock(&self->claims_lock);
	old = self->claims;
	self->claims = craft_claim_set_new(copy);
	g_mutex_unlock(&self->claims_lock);
	if (old != NULL)
		craft_claim_set_unref(old);
	/* every player gets the claims around them again */
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		((CraftSession *)v)->claims_dirty = TRUE;
	self->claims_changed = TRUE;
}

/**
 * craft_claims_get: (skip)
 * @self: the server
 *
 * Any thread (the portal): the current claims.
 *
 * Returns: (transfer full): the set
 */
CraftClaimSet *
craft_claims_get(
	CraftServer *self
){
	CraftClaimSet *set;

	g_mutex_lock(&self->claims_lock);
	set = (self->claims != NULL) ? craft_claim_set_ref(self->claims) : craft_claim_set_new(NULL);
	g_mutex_unlock(&self->claims_lock);
	return set;
}

/* ── checks ──────────────────────────────────────────────────────────── */

/**
 * craft_claims_allows: (skip)
 * @self: the server
 * @player: (nullable): who wants to act (%NULL: nobody's, e.g. a machine)
 * @op: whether they are an operator
 * @x: block X
 * @z: block Z
 * @action: what they want to do
 * @claim: (out) (optional) (transfer none): the claim there, if any
 *
 * Region threads (between global phases) or the global tick.
 *
 * Returns: whether @player may do @action at the column
 */
gboolean
craft_claims_allows(
	CraftServer       *self,
	const gchar       *player,
	gboolean           op,
	gint               x,
	gint               z,
	CraftClaimAction   action,
	const CraftClaim **claim
){
	const CraftClaim *c;
	CraftRentRights lease = CRAFT_RENT_NONE;

	if (claim != NULL)
		*claim = NULL;
	/* (0.78) a rented place is the tenant's alone, whoever's claim it is in
	 * (and in a town, or with claims off, in none) */
	if (action != CRAFT_CLAIM_ACTION_MANAGE && !(op && self->claims_ops_bypass))
		lease = craft_rent_rights(self, player, x, z);
	if (self->claims == NULL || !self->claims_enabled)
		return lease != CRAFT_RENT_NO;
	c = craft_claim_set_at(self->claims, x, z);
	if (claim != NULL)
		*claim = c;
	if (lease != CRAFT_RENT_NONE)
		return lease == CRAFT_RENT_YES;
	if (c == NULL)
		return TRUE;
	if (op && (self->claims_ops_bypass || action == CRAFT_CLAIM_ACTION_MANAGE))
		return TRUE;
	return craft_claim_get_role(c, player) >= craft_claim_action_needs(action);
}

/**
 * craft_claims_flag: (skip)
 * @self: the server
 * @x: block X
 * @z: block Z
 * @flag: a #CraftClaimFlags bit
 *
 * Returns: whether the column allows it (outside claims everything is)
 */
gboolean
craft_claims_flag(
	CraftServer *self,
	gint         x,
	gint         z,
	guint        flag
){
	const CraftClaim *c;

	/* what breaks blocks does not in a rented place (0.78) */
	if ((flag & (CRAFT_CLAIM_FLAG_EXPLOSIONS | CRAFT_CLAIM_FLAG_FIRE | CRAFT_CLAIM_FLAG_STORMS)) != 0 &&
	    craft_rent_area_let(self, x, z, x, z, FALSE))
		return FALSE;
	if (self->claims == NULL || !self->claims_enabled)
		return TRUE;
	c = craft_claim_set_at(self->claims, x, z);
	return c == NULL || (c->flags & flag) != 0;
}

/**
 * craft_claims_area_allows: (skip)
 * @self: the server
 * @x0: one corner of an area
 * @z0: one corner
 * @x1: the other
 * @z1: the other
 * @flag: a #CraftClaimFlags bit
 *
 * Returns: whether every claim touching the area allows @flag (an
 *   explosion's reach)
 */
gboolean
craft_claims_area_allows(
	CraftServer *self,
	gint         x0,
	gint         z0,
	gint         x1,
	gint         z1,
	guint        flag
){
	if ((flag & (CRAFT_CLAIM_FLAG_EXPLOSIONS | CRAFT_CLAIM_FLAG_FIRE | CRAFT_CLAIM_FLAG_STORMS)) != 0 &&
	    craft_rent_area_let(self, x0, z0, x1, z1, FALSE))
		return FALSE;
	if (self->claims == NULL || !self->claims_enabled)
		return TRUE;
	return !craft_claim_set_any_without(self->claims, x0, z0, x1, z1, flag);
}

static const gchar *
action_words(
	CraftClaimAction action
){
	switch (action)
	{
	case CRAFT_CLAIM_ACTION_USE:
		return "use things";
	case CRAFT_CLAIM_ACTION_MANAGE:
		return "manage it";
	case CRAFT_CLAIM_ACTION_BUILD:
	default:
		return "build";
	}
}

/**
 * craft_claims_check: (skip)
 * @self: the server
 * @s: the player
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @action: what they want to do
 *
 * A player's action on their region's thread: refused in someone else's
 * claim, with a message and an audit line (at most one a second).
 *
 * Returns: whether it may go ahead
 */
gboolean
craft_claims_check(
	CraftServer      *self,
	CraftSession     *s,
	gint              x,
	gint              y,
	gint              z,
	CraftClaimAction  action
){
	const CraftClaim *c = NULL;
	gint64 now;

	if (craft_claims_allows(self, s->name, s->op, x, z, action, &c))
		return TRUE;
	now = g_get_monotonic_time();
	if (now - s->claim_denied_us >= DENY_EVERY_US)
	{
		s->claim_denied_us = now;
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
		                                              (craft_rent_rights(self, s->name, x, z) == CRAFT_RENT_NO)
		                                              ? "This place is rented: only its tenant may do that."
		                                              : (c != NULL && c->owner != NULL)
		                                              ? "This land is claimed: you are not trusted here." : "This land is protected."));
		craft_claims_audit(self, "denied %s: %s may not %s at %d %d %d in claim %u (%s)", s->name, s->name,
		                   action_words(action), x, y, z, c != NULL ? c->id : 0, c != NULL ? c->name : "a rented place");
	}
	return FALSE;
}

/**
 * craft_claims_robot_allows: (skip)
 * @self: the server
 * @owner: (nullable): the robot's owner
 * @x: block X
 * @z: block Z
 * @action: what it wants to do
 *
 * A robot acts as its owner; a claim with the robots flag lets anyone's
 * robots work there as members.
 *
 * Returns: whether it may
 */
gboolean
craft_claims_robot_allows(
	CraftServer      *self,
	const gchar      *owner,
	gint              x,
	gint              z,
	CraftClaimAction  action
){
	const CraftClaim *c = NULL;

	if (craft_claims_allows(self, owner, FALSE, x, z, action, &c))
		return TRUE;
	/* a claim open to visitors' robots does not open the places it rents out */
	if (craft_rent_rights(self, owner, x, z) == CRAFT_RENT_NO)
		return FALSE;
	return c != NULL && (c->flags & CRAFT_CLAIM_FLAG_ROBOTS) != 0 && action != CRAFT_CLAIM_ACTION_MANAGE;
}

/**
 * craft_claims_link_allows: (skip)
 * @self: the server
 * @ax: block X of a machine, inserter or computer (the one acting)
 * @az: block Z of it
 * @bx: block X of the inventory it reaches into
 * @bz: block Z of it
 *
 * Region threads: whether a device at A may move items to or from the
 * block at B.  Reaching into land nobody claimed is fine; reaching into a
 * claim needs the device to stand in the same claim (or one with the same
 * owner), so an inserter or a computer set down just outside a border
 * cannot empty a chest inside it.
 *
 * Fix: CWE-284 (improper access control) / CWE-639: logistics and computer
 * peripherals moved items between neighbouring blocks with no claim check,
 * bypassing the container protection of handle_use_block.
 *
 * Returns: whether the transfer may go ahead
 */
gboolean
craft_claims_link_allows(
	CraftServer *self,
	gint         ax,
	gint         az,
	gint         bx,
	gint         bz
){
	const CraftClaim *cb;
	const CraftClaim *ca;

	/* nothing is piped out of (or into) a rented place (0.78) */
	if (self != NULL && !craft_rent_same(self, ax, az, bx, bz))
		return FALSE;
	/* nor of a hideout (0.124) */
	if (self != NULL && !craft_hideout_link_allows(self, ax, az, bx, bz))
		return FALSE;
	if (self == NULL || self->claims == NULL || !self->claims_enabled)
		return TRUE;
	cb = craft_claim_set_at(self->claims, bx, bz);
	if (cb == NULL)
		return TRUE;
	ca = craft_claim_set_at(self->claims, ax, az);
	if (ca == NULL)
		return FALSE;
	if (ca == cb)
		return TRUE;
	return ca->owner != NULL && cb->owner != NULL && g_ascii_strcasecmp(ca->owner, cb->owner) == 0;
}

/* ── budgets ─────────────────────────────────────────────────────────── */

/**
 * craft_claims_budget: (skip)
 * @self: the server
 * @player: a player's name
 * @s: (nullable): their session, for the hours they have played
 *
 * Global tick.
 *
 * Returns: the columns they may hold in all
 */
gint64
craft_claims_budget(
	CraftServer  *self,
	const gchar  *player,
	CraftSession *s
){
	gint64 budget = cfg_int(self, "server.claims.base_area");
	gpointer bonus = g_hash_table_lookup(self->claim_bonus, player);

	if (s != NULL)
		budget += (gint64)(s->played / 3600.0) * cfg_int(self, "server.claims.area_per_hour");
	if (bonus != NULL)
		budget += *(gint64 *)bonus;
	return MIN(budget, cfg_int(self, "server.claims.max_area"));
}

static void
add_bonus(
	CraftServer *self,
	const gchar *player,
	gint64       columns
){
	gint64 *v = g_hash_table_lookup(self->claim_bonus, player);

	if (v == NULL)
	{
		v = g_new0(gint64, 1);
		g_hash_table_insert(self->claim_bonus, g_strdup(player), v);
	}
	*v = CLAMP(*v + columns, 0, (gint64)1000000000);
}

/* ── the stake ───────────────────────────────────────────────────────── */

/**
 * craft_claims_use_stake: (skip)
 * @self: the server
 * @s: the player
 * @x: block X used
 * @z: block Z used
 *
 * Region thread: a claim stake used on a block marks a corner; the second
 * corner queues `/claim create` for the global tick.
 */
void
craft_claims_use_stake(
	CraftServer  *self,
	CraftSession *s,
	gint          x,
	gint          z
){
	if (!s->claim_corner_set)
	{
		s->claim_corner[0] = x;
		s->claim_corner[1] = z;
		s->claim_corner_set = TRUE;
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
		                                              "First corner set: use the stake on the opposite corner."));
		return;
	}
	s->claim_corner_set = FALSE;
	{
		ChatLine *line = g_new0(ChatLine, 1);

		line->session_id = s->id;
		line->text = g_strdup_printf("/claim create %d %d %d %d", s->claim_corner[0], s->claim_corner[1], x, z);
		g_async_queue_push(self->chat, line);
	}
}

/* ── /claim ──────────────────────────────────────────────────────────── */

static CraftClaim *
find_mutable(
	CraftServer *self,
	guint        id
){
	guint i;

	for (i = 0; i < self->claim_list->len; i++)
		if (((CraftClaim *)g_ptr_array_index(self->claim_list, i))->id == id)
			return g_ptr_array_index(self->claim_list, i);
	return NULL;
}

static CraftClaim *
claim_here(
	CraftServer  *self,
	CraftSession *s
){
	guint i;
	gint x;
	gint z;

	if (s == NULL)
		return NULL;
	x = (gint)floor(s->pos[0]);
	z = (gint)floor(s->pos[2]);
	for (i = 0; i < self->claim_list->len; i++)
		if (craft_claim_contains(g_ptr_array_index(self->claim_list, i), x, z))
			return g_ptr_array_index(self->claim_list, i);
	return NULL;
}

static CraftClaimRole
role_of(
	CraftServer  *self,
	const CraftClaim *c,
	const gchar  *who,
	gboolean      op
){
	(void)self;
	if (op)
		return CRAFT_CLAIM_ROLE_OWNER;
	return craft_claim_get_role(c, who);
}

static void
describe(
	CraftServer  *self,
	CraftSession *to,
	const CraftClaim *c
){
	GString *flags = g_string_new(NULL);
	GString *trust = g_string_new(NULL);
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint i;

	for (i = 0; i < CRAFT_CLAIM_N_FLAGS; i++)
		if (c->flags & (1u << i))
			g_string_append_printf(flags, "%s%s", flags->len > 0 ? ", " : "", craft_claim_flag_to_string(1u << i));
	g_hash_table_iter_init(&iter, c->trust);
	while (g_hash_table_iter_next(&iter, &k, &v))
		g_string_append_printf(trust, "%s%s (%s)", trust->len > 0 ? ", " : "", (const gchar *)k,
		                       craft_claim_role_to_string((CraftClaimRole)GPOINTER_TO_UINT(v)));
	reply(self, to, "#%u \"%s\" of %s: %d %d to %d %d (%" G_GINT64_FORMAT " columns); allows: %s; trusted: %s", c->id,
	      c->name, c->owner != NULL ? c->owner : "the server", c->x0, c->z0, c->x1, c->z1, craft_claim_get_area(c),
	      flags->len > 0 ? flags->str : "nothing", trust->len > 0 ? trust->str : "nobody");
	g_string_free(flags, TRUE);
	g_string_free(trust, TRUE);
}

/* parse a block coordinate argument (an integer within the world's border) */
static gboolean
coord(
	const gchar *text,
	gint        *out
){
	gchar *end = NULL;
	gint64 v;

	if (text == NULL)
		return FALSE;
	v = g_ascii_strtoll(text, &end, 10);
	if (end == text || *end != '\0' || v < -30000000 || v > 30000000)
		return FALSE;
	*out = (gint)v;
	return TRUE;
}

/*
 * create:
 *
 * A new claim from two corners, for @owner (NULL: an admin claim): the
 * size limits, no overlap, and the owner's count and budget.
 */
static void
create(
	CraftServer  *self,
	CraftSession *from,
	const gchar  *owner,
	gint          x0,
	gint          z0,
	gint          x1,
	gint          z1
){
	gint w = ABS(x1 - x0) + 1;
	gint d = ABS(z1 - z0) + 1;
	gint64 area = (gint64)w * d;
	CraftClaim *c;
	const CraftClaim *other;
	guint count = 0;

	if (!self->claims_enabled)
	{
		reply(self, from, "Claims are turned off on this server.");
		return;
	}
	if (MIN(w, d) < cfg_int(self, "server.claims.min_size") || MAX(w, d) > cfg_int(self, "server.claims.max_side"))
	{
		reply(self, from, "A claim must be at least %" G_GINT64_FORMAT " blocks across and at most %" G_GINT64_FORMAT ".",
		      cfg_int(self, "server.claims.min_size"), cfg_int(self, "server.claims.max_side"));
		return;
	}
	if (self->claim_list->len >= MAX_CLAIMS_TOTAL)
	{
		reply(self, from, "This world has as many claims as it can hold.");
		return;
	}
	/* Fix: CWE-863 - a claim over a ship under way would shut its crew out of
	 * the helm, the reactor and the flames (0.79) */
	if (craft_dimension_at(x0, z0) == CRAFT_DIMENSION_TRANSIT || craft_dimension_at(x1, z1) == CRAFT_DIMENSION_TRANSIT)
	{
		reply(self, from, "Nothing can be claimed in space.");
		return;
	}
	other = craft_claim_set_overlaps(self->claims, x0, z0, x1, z1, 0);
	if (other != NULL)
	{
		reply(self, from, "That overlaps claim #%u (%s).", other->id, other->name);
		return;
	}
	if (craft_rent_area_let(self, x0, z0, x1, z1, TRUE))
	{
		reply(self, from, "Someone rents a place there.");
		return;
	}
	if (owner != NULL)
	{
		gint64 used = craft_claim_set_area_of(self->claims, owner, &count);
		gint64 budget = craft_claims_budget(self, owner, from);

		if (count >= (guint)cfg_int(self, "server.claims.max_claims"))
		{
			reply(self, from, "You own %u claims already, the most allowed.", count);
			return;
		}
		if (used + area > budget)
		{
			reply(self, from, "That is %" G_GINT64_FORMAT " columns; you have %" G_GINT64_FORMAT " of %" G_GINT64_FORMAT " left.",
			      area, MAX((gint64)0, budget - used), budget);
			return;
		}
	}
	c = craft_claim_new(self->claim_next_id++, owner, x0, z0, x1, z1);
	c->created = self->level->time;
	if (craft_config_get_boolean(self->config, "server.claims.default_pvp"))
		c->flags |= CRAFT_CLAIM_FLAG_PVP;
	if (craft_config_get_boolean(self->config, "server.claims.default_explosions"))
		c->flags |= CRAFT_CLAIM_FLAG_EXPLOSIONS;
	if (craft_config_get_boolean(self->config, "server.claims.default_fire"))
		c->flags |= CRAFT_CLAIM_FLAG_FIRE;
	if (craft_config_get_boolean(self->config, "server.claims.default_monsters"))
		c->flags |= CRAFT_CLAIM_FLAG_MONSTERS;
	if (craft_config_get_boolean(self->config, "server.claims.default_storms"))
		c->flags |= CRAFT_CLAIM_FLAG_STORMS;
	g_ptr_array_add(self->claim_list, c);
	publish(self);
	craft_claims_audit(self, "created claim %u \"%s\" (%d %d to %d %d) for %s", c->id, c->name, c->x0, c->z0, c->x1, c->z1,
	                   owner != NULL ? owner : "the server");
	reply(self, from, "Claimed %" G_GINT64_FORMAT " columns as #%u \"%s\".", area, c->id, c->name);
}

/* the console's or an operator's subcommands; FALSE when @sub is not one */
static gboolean
admin_command(
	CraftServer  *self,
	CraftSession *from,
	gint          argc,
	gchar       **argv
){
	const gchar *sub = argv[0];

	if (g_strcmp0(sub, "admin") == 0 && argc == 5)
	{
		gint v[4];
		gint i;

		for (i = 0; i < 4; i++)
			if (!coord(argv[1 + i], &v[i]))
			{
				reply(self, from, "usage: /claim admin <x1> <z1> <x2> <z2>");
				return TRUE;
			}
		create(self, from, NULL, v[0], v[1], v[2], v[3]);
		return TRUE;
	}
	if (g_strcmp0(sub, "delete") == 0 && argc == 2)
	{
		guint id = (guint)g_ascii_strtoull(argv[1][0] == '@' ? argv[1] + 1 : argv[1], NULL, 10);
		CraftClaim *c = find_mutable(self, id);

		if (c == NULL)
		{
			reply(self, from, "No claim #%u.", id);
			return TRUE;
		}
		craft_claims_audit(self, "deleted claim %u \"%s\" of %s", c->id, c->name, c->owner != NULL ? c->owner : "the server");
		g_ptr_array_remove(self->claim_list, c);
		publish(self);
		reply(self, from, "Claim #%u deleted.", id);
		return TRUE;
	}
	if (g_strcmp0(sub, "resize") == 0 && argc == 6)
	{
		guint id = (guint)g_ascii_strtoull(argv[1][0] == '@' ? argv[1] + 1 : argv[1], NULL, 10);
		CraftClaim *c = find_mutable(self, id);
		gint v[4];
		gint i;

		for (i = 0; i < 4; i++)
			if (!coord(argv[2 + i], &v[i]))
				c = NULL;
		if (c == NULL)
		{
			reply(self, from, "usage: /claim resize <@id> <x1> <z1> <x2> <z2>");
			return TRUE;
		}
		if (MAX(ABS(v[2] - v[0]), ABS(v[3] - v[1])) + 1 > cfg_int(self, "server.claims.max_side") ||
		    craft_claim_set_overlaps(self->claims, v[0], v[1], v[2], v[3], id) != NULL)
		{
			reply(self, from, "Claim #%u cannot be that size there (too big, or overlapping).", id);
			return TRUE;
		}
		c->x0 = MIN(v[0], v[2]);
		c->x1 = MAX(v[0], v[2]);
		c->z0 = MIN(v[1], v[3]);
		c->z1 = MAX(v[1], v[3]);
		publish(self);
		craft_claims_audit(self, "resized claim %u to %d %d to %d %d", c->id, c->x0, c->z0, c->x1, c->z1);
		reply(self, from, "Claim #%u resized.", id);
		return TRUE;
	}
	if (g_strcmp0(sub, "bonus") == 0 && argc == 3 && craft_claim_name_is_valid(argv[1]))
	{
		gint64 cols = g_ascii_strtoll(argv[2], NULL, 10);

		add_bonus(self, argv[1], CLAMP(cols, -1000000000, 1000000000));
		craft_claims_audit(self, "bonus area for %s: %+" G_GINT64_FORMAT, argv[1], cols);
		reply(self, from, "%s may now claim %" G_GINT64_FORMAT " columns.", argv[1], craft_claims_budget(self, argv[1], NULL));
		return TRUE;
	}
	return FALSE;
}

/*
 * craft_claims_command: (skip)
 * @self: the server
 * @from: (nullable): the player (NULL: the console)
 * @op: an operator (or the console)
 * @argc: arguments after "claim"
 * @argv: them
 *
 * Global tick: /claim and its subcommands.  A leading `@<id>` names the
 * claim (else the one the player stands in); `as <player>` (console only:
 * the portal) runs the rest as that player.
 */
void
craft_claims_command(
	CraftServer  *self,
	CraftSession *from,
	gboolean      op,
	gint          argc,
	gchar       **argv
){
	const gchar *who = (from != NULL) ? from->name : NULL;
	CraftClaim *c = NULL;
	const gchar *sub;

	/* 1. who acts: the portal runs a player's own page as them */
	if (from == NULL && argc >= 3 && g_strcmp0(argv[0], "as") == 0)
	{
		if (!craft_claim_name_is_valid(argv[1]))
		{
			reply(self, from, "No such player name.");
			return;
		}
		who = argv[1];
		op = FALSE;
		argc -= 2;
		argv += 2;
	}
	if (argc == 0 || g_strcmp0(argv[0], "help") == 0)
	{
		reply(self, from, "claim: use a claim stake on two corners, or: /claim list | info | budget | buy <columns> | "
		                  "trust <player> [container|member|co-owner] | untrust <player> | flag <pvp|explosions|fire|monsters|robots|storms> <on|off> | "
		                  "rename <name> | message <text|clear> | transfer <player> | abandon | create <x1 z1 x2 z2>; "
		                  "an @<id> before any of them names the claim; operators: admin <x1 z1 x2 z2>, delete <@id>, "
		                  "resize <@id> <x1 z1 x2 z2>, bonus <player> <columns>");
		return;
	}

	/* 2. which claim: #id, else where the player stands */
	/* '@' (not '#': the command line's parser takes '#' for a comment) */
	if (argv[0][0] == '@')
	{
		c = find_mutable(self, (guint)g_ascii_strtoull(argv[0] + 1, NULL, 10));
		if (c == NULL)
		{
			reply(self, from, "No claim %s.", argv[0]);
			return;
		}
		argc--;
		argv++;
		if (argc == 0)
		{
			describe(self, from, c);
			return;
		}
	}
	sub = argv[0];

	/* 3. operators' own */
	if (op && admin_command(self, from, argc, argv))
		return;

	/* 4. things about the player, not one claim */
	if (g_strcmp0(sub, "list") == 0)
	{
		guint i;
		guint n = 0;

		for (i = 0; i < self->claim_list->len; i++)
		{
			const CraftClaim *k = g_ptr_array_index(self->claim_list, i);

			if ((op && from == NULL && who == NULL) || (k->owner != NULL && who != NULL && g_ascii_strcasecmp(k->owner, who) == 0) ||
			    (who != NULL && craft_claim_get_role(k, who) != CRAFT_CLAIM_ROLE_VISITOR))
			{
				describe(self, from, k);
				n++;
			}
		}
		if (n == 0)
			reply(self, from, "No claims.");
		return;
	}
	if (g_strcmp0(sub, "budget") == 0 && who != NULL)
	{
		guint count = 0;
		gint64 used = craft_claim_set_area_of(self->claims, who, &count);

		reply(self, from, "%s holds %u claims, %" G_GINT64_FORMAT " of %" G_GINT64_FORMAT " columns.", who, count, used,
		      craft_claims_budget(self, who, from));
		return;
	}
	if (g_strcmp0(sub, "buy") == 0 && argc == 2 && from != NULL)
	{
		gint64 cols = g_ascii_strtoll(argv[1], NULL, 10);
		gint64 rate = cfg_int(self, "server.claims.coins_per_1000");
		guint16 coin = craft_item_registry_lookup(self->items, "coin");
		gint64 cost;
		guint have = 0;
		guint i;

		if (rate <= 0 || coin == CRAFT_ITEM_NONE || cols <= 0 || cols > 10000000)
		{
			reply(self, from, "Claim area is not for sale here (or that is not a number of columns).");
			return;
		}
		cost = (cols * rate + 999) / 1000;
		for (i = 0; i < craft_inventory_get_size(from->inventory); i++)
			if (craft_inventory_get(from->inventory, i)->item == coin)
				have += craft_inventory_get(from->inventory, i)->count;
		if (have < cost)
		{
			reply(self, from, "%" G_GINT64_FORMAT " columns cost %" G_GINT64_FORMAT " coins; you have %u.", cols, cost, have);
			return;
		}
		/* take the coins (the global phase: no region touches this inventory now) */
		for (i = 0; i < craft_inventory_get_size(from->inventory) && cost > 0; i++)
		{
			CraftItemStack st = *craft_inventory_get(from->inventory, i);
			guint take;

			if (st.item != coin)
				continue;
			take = (guint)MIN((gint64)st.count, cost);
			st.count = (guint16)(st.count - take);
			cost -= take;
			craft_inventory_set(from->inventory, i, st.count > 0 ? &st : NULL);
		}
		from->inv_dirty = TRUE;
		add_bonus(self, from->name, cols);
		craft_claims_audit(self, "%s bought %" G_GINT64_FORMAT " columns", from->name, cols);
		reply(self, from, "You may now claim %" G_GINT64_FORMAT " columns.", craft_claims_budget(self, from->name, from));
		return;
	}
	if (g_strcmp0(sub, "create") == 0 && argc == 5 && from != NULL)
	{
		gint v[4];
		gint i;

		for (i = 0; i < 4; i++)
			if (!coord(argv[1 + i], &v[i]))
			{
				reply(self, from, "usage: /claim create <x1> <z1> <x2> <z2>");
				return;
			}
		/* near the player: no claiming the far side of the world.
		 * Fix: CWE-639 - the old test measured the claim's centre against its own size
		 * (up to ~600 blocks from the player for a big one), so a typed /claim create
		 * could stake land far away (a base site, spawn); the player must now stand
		 * within CLAIM_REACH blocks of the rectangle itself */
		if (fabs(from->pos[0] - CLAMP(from->pos[0], (gdouble)MIN(v[0], v[2]), (gdouble)MAX(v[0], v[2]) + 1.0)) > CLAIM_REACH ||
		    fabs(from->pos[2] - CLAMP(from->pos[2], (gdouble)MIN(v[1], v[3]), (gdouble)MAX(v[1], v[3]) + 1.0)) > CLAIM_REACH)
		{
			reply(self, from, "Stand on the land you claim.");
			return;
		}
		/* an operator's stake after /claim admin makes an admin claim */
		create(self, from, (op && from->claim_admin) ? NULL : from->name, v[0], v[1], v[2], v[3]);
		from->claim_admin = FALSE;
		return;
	}
	if (g_strcmp0(sub, "admin") == 0 && argc == 1 && from != NULL && op)
	{
		from->claim_admin = TRUE;
		reply(self, from, "Your next claim stake corners make an admin claim.");
		return;
	}

	/* 5. one claim's */
	if (c == NULL)
		c = claim_here(self, from);
	if (c == NULL)
	{
		reply(self, from, "You are not in a claim (or name one: /claim @<id> %s).", sub);
		return;
	}
	if (g_strcmp0(sub, "info") == 0)
	{
		describe(self, from, c);
		return;
	}
	if (role_of(self, c, who, op) < CRAFT_CLAIM_ROLE_COOWNER)
	{
		reply(self, from, "Only its owner and co-owners may change claim #%u.", c->id);
		return;
	}
	if (g_strcmp0(sub, "trust") == 0 && (argc == 2 || argc == 3))
	{
		CraftClaimRole role = CRAFT_CLAIM_ROLE_MEMBER;

		if (!craft_claim_name_is_valid(argv[1]) || (argc == 3 && !craft_claim_role_from_string(argv[2], &role)))
		{
			reply(self, from, "usage: /claim trust <player> [container|member|co-owner]");
			return;
		}
		/* only the owner makes co-owners */
		if (role == CRAFT_CLAIM_ROLE_COOWNER && role_of(self, c, who, op) < CRAFT_CLAIM_ROLE_OWNER)
		{
			reply(self, from, "Only the owner names co-owners.");
			return;
		}
		/* Fix: CWE-863 - a co-owner could demote another co-owner (re-trust as member):
		 * only the owner changes a co-owner's role, as untrust already required */
		if (GPOINTER_TO_UINT(g_hash_table_lookup(c->trust, argv[1])) == CRAFT_CLAIM_ROLE_COOWNER &&
		    role_of(self, c, who, op) < CRAFT_CLAIM_ROLE_OWNER)
		{
			reply(self, from, "Only the owner changes a co-owner.");
			return;
		}
		if (g_hash_table_size(c->trust) >= 256 && !g_hash_table_contains(c->trust, argv[1]))
		{
			reply(self, from, "Claim #%u trusts as many players as it can.", c->id);
			return;
		}
		g_hash_table_insert(c->trust, g_strdup(argv[1]), GUINT_TO_POINTER((guint)role));
		publish(self);
		craft_claims_audit(self, "%s trusted %s as %s in claim %u", who != NULL ? who : "the console", argv[1],
		                   craft_claim_role_to_string(role), c->id);
		reply(self, from, "%s is now %s in claim #%u.", argv[1], craft_claim_role_to_string(role), c->id);
		return;
	}
	if (g_strcmp0(sub, "untrust") == 0 && argc == 2)
	{
		gpointer v = g_hash_table_lookup(c->trust, argv[1]);

		if (v != NULL && GPOINTER_TO_UINT(v) == CRAFT_CLAIM_ROLE_COOWNER && role_of(self, c, who, op) < CRAFT_CLAIM_ROLE_OWNER)
		{
			reply(self, from, "Only the owner removes co-owners.");
			return;
		}
		if (!g_hash_table_remove(c->trust, argv[1]))
		{
			reply(self, from, "%s was not trusted in claim #%u.", argv[1], c->id);
			return;
		}
		publish(self);
		craft_claims_audit(self, "%s untrusted %s in claim %u", who != NULL ? who : "the console", argv[1], c->id);
		reply(self, from, "%s is no longer trusted in claim #%u.", argv[1], c->id);
		return;
	}
	if (g_strcmp0(sub, "flag") == 0 && argc == 3)
	{
		guint flag = craft_claim_flag_from_string(argv[1]);
		gboolean on = g_strcmp0(argv[2], "on") == 0 || g_strcmp0(argv[2], "true") == 0;

		if (flag == 0 || (!on && g_strcmp0(argv[2], "off") != 0 && g_strcmp0(argv[2], "false") != 0))
		{
			reply(self, from, "usage: /claim flag <pvp|explosions|fire|monsters|robots|storms> <on|off>");
			return;
		}
		c->flags = on ? (c->flags | flag) : (c->flags & ~flag);
		publish(self);
		craft_claims_audit(self, "%s set %s %s in claim %u", who != NULL ? who : "the console", argv[1], on ? "on" : "off", c->id);
		reply(self, from, "Claim #%u: %s %s.", c->id, argv[1], on ? "on" : "off");
		return;
	}
	if ((g_strcmp0(sub, "rename") == 0 || g_strcmp0(sub, "message") == 0) && argc >= 2)
	{
		g_autofree gchar *joined = g_strjoinv(" ", argv + 1);
		gboolean name = g_strcmp0(sub, "rename") == 0;
		g_autofree gchar *text = clean_text(joined, name ? NAME_MAX_LEN : MESSAGE_MAX_LEN);

		if (name && text[0] == '\0')
		{
			reply(self, from, "A claim needs a name.");
			return;
		}
		if (name)
		{
			g_free(c->name);
			c->name = g_steal_pointer(&text);
		}
		else
		{
			g_free(c->message);
			c->message = (g_strcmp0(text, "clear") == 0 || text[0] == '\0') ? NULL : g_steal_pointer(&text);
		}
		publish(self);
		reply(self, from, "Claim #%u updated.", c->id);
		return;
	}
	/* the owner's alone */
	if (role_of(self, c, who, op) < CRAFT_CLAIM_ROLE_OWNER)
	{
		reply(self, from, "Only the owner may do that to claim #%u.", c->id);
		return;
	}
	if (g_strcmp0(sub, "transfer") == 0 && argc == 2)
	{
		if (!craft_claim_name_is_valid(argv[1]))
		{
			reply(self, from, "No such player name.");
			return;
		}
		/* the recipient's limits hold (no handing claims to another name past them);
		 * an operator or the console may */
		if (!op)
		{
			guint count = 0;
			gint64 used = craft_claim_set_area_of(self->claims, argv[1], &count);

			if (count >= (guint)cfg_int(self, "server.claims.max_claims") ||
			    used + craft_claim_get_area(c) > craft_claims_budget(self, argv[1], NULL))
			{
				reply(self, from, "%s cannot hold another claim that size.", argv[1]);
				return;
			}
		}
		craft_claims_audit(self, "%s gave claim %u to %s", who != NULL ? who : "the console", c->id, argv[1]);
		g_free(c->owner);
		c->owner = g_strdup(argv[1]);
		g_hash_table_remove(c->trust, argv[1]);
		publish(self);
		reply(self, from, "Claim #%u now belongs to %s.", c->id, argv[1]);
		return;
	}
	if (g_strcmp0(sub, "abandon") == 0 && argc == 1)
	{
		guint id = c->id;

		/* (0.78) tenants paid in advance: their days run out first */
		if (!op && craft_rent_claim_let(self, id))
		{
			reply(self, from, "Someone rents a part of claim #%u: /rent end first, and wait until their paid days are over.", id);
			return;
		}
		craft_claims_audit(self, "%s abandoned claim %u", who != NULL ? who : "the console", id);
		g_ptr_array_remove(self->claim_list, c);
		publish(self);
		reply(self, from, "Claim #%u abandoned.", id);
		return;
	}
	reply(self, from, "Unknown /claim command (try /claim help).");
}

/* ── telling clients ─────────────────────────────────────────────────── */

/**
 * craft_claims_sync: (skip)
 * @self: the server
 *
 * Global tick: players whose claims changed or who moved far get the
 * claims around them (CLAIMS).
 */
void
craft_claims_sync(
	CraftServer *self
){
	GHashTableIter iter;
	gpointer v;

	if (self->claims == NULL)
		return;
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;
		GVariantBuilder b;
		guint i;
		guint n = 0;

		if (!s->claims_dirty && fabs(s->pos[0] - s->claims_center[0]) < SYNC_MOVE &&
		    fabs(s->pos[2] - s->claims_center[1]) < SYNC_MOVE)
			continue;
		s->claims_dirty = FALSE;
		s->claims_center[0] = s->pos[0];
		s->claims_center[1] = s->pos[2];
		g_variant_builder_init(&b, G_VARIANT_TYPE("a(uiiiisssu)"));
		for (i = 0; i < craft_claim_set_get_count(self->claims) && n < SYNC_MAX; i++)
		{
			const CraftClaim *c = craft_claim_set_get(self->claims, i);

			if (!self->claims_enabled || c->x1 < s->pos[0] - SYNC_RADIUS || c->x0 > s->pos[0] + SYNC_RADIUS ||
			    c->z1 < s->pos[2] - SYNC_RADIUS || c->z0 > s->pos[2] + SYNC_RADIUS)
				continue;
			g_variant_builder_add(&b, "(uiiiisssu)", c->id, c->x0, c->z0, c->x1, c->z1, c->name,
			                      c->owner != NULL ? c->owner : "", c->message != NULL ? c->message : "",
			                      (guint)craft_claim_get_role(c, s->name));
			n++;
		}
		craft_session_send(s, craft_packet_new(CRAFT_PACKET_CLAIMS, g_variant_new("(a(uiiiisssu))", &b)));
	}
}

/* ── claims.yaml ─────────────────────────────────────────────────────── */

static void
write_quoted(
	GString     *out,
	const gchar *text
){
	g_autofree gchar *clean = clean_text(text, 256);

	g_string_append_printf(out, "\"%s\"", clean);
}

/**
 * craft_claims_save: (skip)
 * @self: the server
 *
 * Global tick: writes claims.yaml.
 */
void
craft_claims_save(
	CraftServer *self
){
	g_autofree gchar *path = NULL;
	g_autoptr(GString) text = NULL;
	g_autoptr(GError) error = NULL;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint i;
	guint f;

	if (self->world_dir == NULL || self->claim_list == NULL)
		return;
	path = g_build_filename(self->world_dir, CLAIMS_YAML, NULL);
	text = g_string_new("# Land claims (docs/gameplay/claims.org): written by the server.\n");
	g_string_append_printf(text, "next-id: %u\nclaims:\n", self->claim_next_id);
	for (i = 0; i < self->claim_list->len; i++)
	{
		const CraftClaim *c = g_ptr_array_index(self->claim_list, i);
		gboolean first = TRUE;

		g_string_append_printf(text, "  - id: %u\n    name: ", c->id);
		write_quoted(text, c->name);
		g_string_append_printf(text, "\n    owner: %s\n    area: [%d, %d, %d, %d]\n    created: %" G_GUINT64_FORMAT "\n    flags: [",
		                       c->owner != NULL ? c->owner : "~", c->x0, c->z0, c->x1, c->z1, c->created);
		for (f = 0; f < CRAFT_CLAIM_N_FLAGS; f++)
			if (c->flags & (1u << f))
			{
				g_string_append_printf(text, "%s%s", first ? "" : ", ", craft_claim_flag_to_string(1u << f));
				first = FALSE;
			}
		g_string_append(text, "]\n");
		if (c->message != NULL)
		{
			g_string_append(text, "    message: ");
			write_quoted(text, c->message);
			g_string_append_c(text, '\n');
		}
		g_string_append(text, "    trust:");
		if (g_hash_table_size(c->trust) == 0)
			g_string_append(text, " {}\n");
		else
		{
			g_string_append_c(text, '\n');
			g_hash_table_iter_init(&iter, c->trust);
			while (g_hash_table_iter_next(&iter, &k, &v))
				g_string_append_printf(text, "      %s: %s\n", (const gchar *)k,
				                       craft_claim_role_to_string((CraftClaimRole)GPOINTER_TO_UINT(v)));
		}
	}
	g_string_append(text, "bonus:");
	if (g_hash_table_size(self->claim_bonus) == 0)
		g_string_append(text, " {}\n");
	else
	{
		g_string_append_c(text, '\n');
		g_hash_table_iter_init(&iter, self->claim_bonus);
		while (g_hash_table_iter_next(&iter, &k, &v))
			g_string_append_printf(text, "  %s: %" G_GINT64_FORMAT "\n", (const gchar *)k, *(gint64 *)v);
	}
	if (!g_file_set_contents(path, text->str, (gssize)text->len, &error))
		g_warning("saving %s: %s", path, error->message);
}

static const gchar *
scalar(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = (m != NULL) ? yaml_mapping_get_member(m, key) : NULL;

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_string(n) : NULL;
}

static gboolean
seq_coord(
	YamlSequence *seq,
	guint         i,
	gint         *out
){
	YamlNode *n = (i < yaml_sequence_get_length(seq)) ? yaml_sequence_get_element(seq, i) : NULL;

	return n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR && coord(yaml_node_get_string(n), out);
}

/**
 * craft_claims_load: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads claims.yaml.  The file is input: a claim with a bad owner name, a
 * bad area, too big, or overlapping one read before is dropped; names and
 * messages are cleaned; unknown roles and flags are left out.
 *
 * Returns: %FALSE when it exists but cannot be read
 */
gboolean
craft_claims_load(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(self->world_dir, CLAIMS_YAML, NULL);
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *list;
	YamlMapping *bonus;
	guint i;
	gint64 max_side = cfg_int(self, "server.claims.max_side");

	if (g_file_test(path, G_FILE_TEST_EXISTS))
	{
		parser = yaml_parser_new();
		if (!yaml_parser_load_from_file(parser, path, &local))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: %s", path, local->message);
			return FALSE;
		}
		root = yaml_parser_get_root(parser);
		top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
		list = (top != NULL) ? yaml_mapping_get_sequence_member(top, "claims") : NULL;
		if (scalar(top, "next-id") != NULL)
			self->claim_next_id = (guint)CLAMP(g_ascii_strtoull(scalar(top, "next-id"), NULL, 10), 1, G_MAXUINT32 - 1);
		for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && self->claim_list->len < MAX_CLAIMS_TOTAL; i++)
		{
			YamlNode *n = yaml_sequence_get_element(list, i);
			YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
			YamlSequence *area = (m != NULL) ? yaml_mapping_get_sequence_member(m, "area") : NULL;
			YamlSequence *flags = (m != NULL) ? yaml_mapping_get_sequence_member(m, "flags") : NULL;
			YamlMapping *trust = (m != NULL) ? yaml_mapping_get_mapping_member(m, "trust") : NULL;
			const gchar *owner = scalar(m, "owner");
			gint v[4];
			guint64 id;
			CraftClaim *c;
			guint k;
			guint j;

			if (m == NULL || area == NULL || yaml_sequence_get_length(area) != 4)
				continue;
			if (owner != NULL && (g_strcmp0(owner, "~") == 0 || owner[0] == '\0'))
				owner = NULL;
			if (owner != NULL && !craft_claim_name_is_valid(owner))
				continue;
			for (k = 0; k < 4; k++)
				if (!seq_coord(area, k, &v[k]))
					break;
			if (k < 4 || MAX(ABS(v[2] - v[0]), ABS(v[3] - v[1])) + 1 > max_side)
				continue;
			id = (scalar(m, "id") != NULL) ? g_ascii_strtoull(scalar(m, "id"), NULL, 10) : 0;
			if (id == 0 || id >= G_MAXUINT32 || find_mutable(self, (guint)id) != NULL)
				continue;
			c = craft_claim_new((guint)id, owner, v[0], v[1], v[2], v[3]);
			/* overlapping one read before: the later one goes */
			{
				gboolean overlap = FALSE;

				for (j = 0; j < self->claim_list->len && !overlap; j++)
				{
					const CraftClaim *o = g_ptr_array_index(self->claim_list, j);

					overlap = o->x0 <= c->x1 && o->x1 >= c->x0 && o->z0 <= c->z1 && o->z1 >= c->z0;
				}
				if (overlap)
				{
					craft_claim_free(c);
					continue;
				}
			}
			if (scalar(m, "name") != NULL)
			{
				g_free(c->name);
				c->name = clean_text(scalar(m, "name"), NAME_MAX_LEN);
			}
			if (scalar(m, "message") != NULL)
				c->message = clean_text(scalar(m, "message"), MESSAGE_MAX_LEN);
			if (scalar(m, "created") != NULL)
				c->created = g_ascii_strtoull(scalar(m, "created"), NULL, 10);
			for (k = 0; flags != NULL && k < yaml_sequence_get_length(flags); k++)
			{
				YamlNode *fn = yaml_sequence_get_element(flags, k);

				if (fn != NULL && yaml_node_get_node_type(fn) == YAML_NODE_SCALAR)
					c->flags |= craft_claim_flag_from_string(yaml_node_get_string(fn));
			}
			if (trust != NULL)
			{
				g_autoptr(GList) names = yaml_mapping_get_members(trust);
				GList *l;

				for (l = names; l != NULL && g_hash_table_size(c->trust) < 256; l = l->next)
				{
					CraftClaimRole role;
					const gchar *rn = scalar(trust, l->data);

					if (craft_claim_name_is_valid(l->data) && craft_claim_role_from_string(rn, &role) &&
					    (c->owner == NULL || g_ascii_strcasecmp(c->owner, l->data) != 0))
						g_hash_table_insert(c->trust, g_strdup(l->data), GUINT_TO_POINTER((guint)role));
				}
			}
			self->claim_next_id = MAX(self->claim_next_id, c->id + 1);
			g_ptr_array_add(self->claim_list, c);
		}
		bonus = (top != NULL) ? yaml_mapping_get_mapping_member(top, "bonus") : NULL;
		if (bonus != NULL)
		{
			g_autoptr(GList) names = yaml_mapping_get_members(bonus);
			GList *l;

			for (l = names; l != NULL; l = l->next)
				if (craft_claim_name_is_valid(l->data) && scalar(bonus, l->data) != NULL)
					add_bonus(self, l->data, g_ascii_strtoll(scalar(bonus, l->data), NULL, 10));
		}
	}
	publish(self);
	return TRUE;
}

/**
 * craft_claims_init: (skip)
 * @self: the server
 */
void
craft_claims_init(
	CraftServer *self
){
	self->claim_list = g_ptr_array_new_with_free_func((GDestroyNotify)craft_claim_free);
	self->claim_bonus = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->claim_next_id = 1;
	g_mutex_init(&self->claims_lock);
	g_mutex_init(&self->audit_lock);
	g_queue_init(&self->audit);
	self->claims_enabled = craft_config_get_boolean(self->config, "server.claims.enabled");
	self->claims_ops_bypass = craft_config_get_boolean(self->config, "server.claims.ops_bypass");
	self->claims = craft_claim_set_new(NULL);
}

/**
 * craft_claims_clear: (skip)
 * @self: the server
 */
void
craft_claims_clear(
	CraftServer *self
){
	if (self->claim_list == NULL)
		return;
	g_clear_pointer(&self->claim_list, g_ptr_array_unref);
	g_clear_pointer(&self->claim_bonus, g_hash_table_unref);
	g_mutex_lock(&self->claims_lock);
	g_clear_pointer(&self->claims, craft_claim_set_unref);
	g_mutex_unlock(&self->claims_lock);
	/* the locks stay initialised: the portal may still read (an empty set) */
	g_mutex_lock(&self->audit_lock);
	g_queue_clear_full(&self->audit, g_free);
	g_mutex_unlock(&self->audit_lock);
}
