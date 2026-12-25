/* craft-portal.c - the web portal: live map, players, chat, admin
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Pages are htmx-glib templates (data/web/templates) with fragments built
 * here; the browser side is htmx, its SSE extension and portal.js (the
 * map).  Routes are mounted on the web listener's HtmxServer and run on
 * the network thread, which owns everything in a CraftPortal except what
 * is marked otherwise.
 *
 * Who may do what (CraftPortalRole):
 *
 *  - with server.web.portal.auth.enabled (the default) a visitor signs in
 *    with an account's password or a one-time code a player got in game
 *    (/portal code); signed out they see nothing, or with public_map the
 *    map, players and chat read only;
 *  - with auth off every visitor has anonymous_role (for a private LAN).
 *
 * Sessions are kept here (not htmx-glib's HtmxSession, which makes a
 * session for every request without a cookie and never forgets one):
 * created only by a login, capped at MAX_SESSIONS, expiring after
 * session_hours.  Every POST must come from this site (its Origin or
 * Referer names this host) and, signed in, carry the session's CSRF
 * token (htmx sends it as X-CSRF-Token from <body hx-headers>).
 *
 * Slow work (PBKDF2) runs in GTasks; tiles on the map's workers;
 * commands on the server's global tick.  Each answers a deferred
 * HtmxResponse, which is tracked in `pending` so a shutdown can answer
 * every one before the network loop stops.
 */

#include "craft-portal-private.h"
#include "craft-server-private.h"
#include "craft-web-private.h"

#include <htmx-glib.h>
#include <json-glib/json-glib.h>
#include <stdio.h>
#include <string.h>

#define SESSION_COOKIE   "craft_portal"
#define NAME_COOKIE      "craft_portal_name"
#define MAX_SESSIONS     (4096)
#define MAX_STREAMS      (256)
#define KEEPALIVE_SECS   (15)
#define CHAT_MAX         (256)
#define COMMAND_MAX      (512)
#define CHANGES_MAX      (512)
/* chunks a live stream may have queued unwritten before it is dropped */
#define STREAM_BACKLOG_MAX (512)
/* longest name or command shown in one log line */
#define LOG_NAME_MAX     (32)

/* ── snapshots ───────────────────────────────────────────────────────── */

/**
 * craft_portal_place_free:
 * @place: (transfer full) (nullable): a party's member or marker
 */
void
craft_portal_place_free(
	CraftPortalPlace *place
){
	if (place == NULL)
		return;
	g_free(place->member);
	g_free(place->label);
	g_free(place);
}

/**
 * craft_portal_player_free:
 * @player: (transfer full) (nullable): a player entry
 */
void
craft_portal_player_free(
	CraftPortalPlayer *player
){
	if (player == NULL)
		return;
	g_free(player->name);
	g_free(player);
}

/**
 * craft_portal_power_free:
 * @power: (transfer full) (nullable): a power network entry
 */
void
craft_portal_power_free(
	CraftPortalPower *power
){
	if (power == NULL)
		return;
	g_free(power->label);
	g_free(power->fault);
	g_free(power);
}

/**
 * craft_portal_snapshot_new:
 *
 * Returns: (transfer full): an empty snapshot
 */
CraftPortalSnapshot *
craft_portal_snapshot_new(void)
{
	CraftPortalSnapshot *s = g_new0(CraftPortalSnapshot, 1);

	s->players = g_ptr_array_new_with_free_func((GDestroyNotify)craft_portal_player_free);
	s->power = g_ptr_array_new_with_free_func((GDestroyNotify)craft_portal_power_free);
	s->places = g_ptr_array_new_with_free_func((GDestroyNotify)craft_portal_place_free);
	return s;
}

/**
 * craft_portal_snapshot_free:
 * @snapshot: (transfer full) (nullable): a snapshot
 */
void
craft_portal_snapshot_free(
	CraftPortalSnapshot *snapshot
){
	if (snapshot == NULL)
		return;
	g_ptr_array_unref(snapshot->players);
	g_ptr_array_unref(snapshot->power);
	g_ptr_array_unref(snapshot->places);
	g_free(snapshot->world_name);
	g_free(snapshot->generator);
	g_free(snapshot);
}

/* ── state ───────────────────────────────────────────────────────────── */

typedef struct
{
	gchar           *id;         /* the cookie's value: a secret */
	gchar           *name;
	gchar           *csrf;
	CraftPortalRole  role;       /* for a code login; an account's comes from the accounts */
	gboolean         from_code;  /* signed in with a one-time code */
	gint64           expires;    /* real time, us */
	gint64           last_seen;  /* real time, us */
} PortalSession;

typedef struct
{
	guint64  seq;
	gint64   when;   /* real time, us */
	gchar   *text;
} ChatEntry;

typedef struct
{
	CraftPortal       *portal;  /* (unowned) streams go before the portal */
	HtmxSseConnection *conn;    /* (owned) */
	CraftPortalRole    role;
	gulong             closed_id;
	gchar             *session_id; /* (owned) (nullable) the sign-in it was opened with: a secret */
	SoupServerMessage *msg;        /* (owned) to count what the socket has written */
	gulong             wrote_id;
	guint64            sent;       /* chunks queued */
	guint64            wrote;      /* chunks the socket took */
	gboolean           drop;       /* too slow a reader: closed by the next keepalive */
} Stream;

struct _CraftPortal
{
	GObject               parent_instance;

	/* fixed at creation (any thread) */
	CraftServer          *server;      /* (unowned) owns the portal */
	CraftWeb             *web;         /* (owned) */
	CraftMap             *map;         /* (owned) (nullable) */
	CraftPortalAccounts  *accounts;    /* (owned) */
	HtmxTemplateEngine   *templates;   /* (owned) */
	gchar                *title;
	gboolean              auth;
	CraftPortalRole       anonymous_role;
	gboolean              public_map;
	gboolean              secure_cookies;
	gint64                session_us;
	gboolean              chat_enabled;
	guint                 chat_history;
	gboolean              show_players;
	gint                  map_radius;
	guint                 login_per_minute;

	/* the network thread's */
	HtmxRateLimiter      *login_limiter;
	HtmxRateLimiter      *chat_limiter;
	gint64                limiters_made;  /* monotonic us: they are remade hourly (bounded memory) */
	GHashTable           *sessions;      /* id -> PortalSession */
	GQueue                chat;          /* ChatEntry, oldest first */
	guint64               chat_seq;
	CraftPortalSnapshot  *snapshot;      /* (nullable) the latest */
	gchar                *sent_players[2]; /* last "players" fragments: [0] others, [1] admins */
	gchar                *sent_status[2];
	gchar                *sent_json[2];
	gchar                *sent_claims[2];   /* (0.43) the claims JSON last sent */
	gint64                last_status;     /* monotonic us of the last "status" event */
	GPtrArray            *streams;       /* Stream */
	GHashTable           *pending;       /* HtmxResponse (ref) set: deferred, not answered */
	GSource              *keepalive;
	gboolean              shut;

	/* craft_portal_shutdown() waits for the network thread */
	GMutex                stop_lock;
	GCond                 stop_cond;
	gboolean              stopped;
};

G_DEFINE_FINAL_TYPE(CraftPortal, craft_portal, G_TYPE_OBJECT)

static void
session_free(
	gpointer data
){
	PortalSession *s = data;

	htmx_secret_free(s->id);
	htmx_secret_free(s->csrf);
	g_free(s->name);
	g_free(s);
}

static void
chat_entry_free(
	gpointer data
){
	ChatEntry *e = data;

	g_free(e->text);
	g_free(e);
}

static void
stream_free(
	gpointer data
){
	Stream *st = data;

	if (st->closed_id != 0)
		g_signal_handler_disconnect(st->conn, st->closed_id);
	if (st->wrote_id != 0)
		g_signal_handler_disconnect(st->msg, st->wrote_id);
	if (htmx_sse_connection_is_connected(st->conn))
		htmx_sse_connection_close(st->conn);
	g_object_unref(st->conn);
	g_clear_object(&st->msg);
	htmx_secret_free(st->session_id);
	g_free(st);
}

/* ── small helpers ───────────────────────────────────────────────────── */

static gchar *
esc(
	const gchar *text
){
	return g_markup_escape_text(text != NULL ? text : "", -1);
}

static gint64
now_real(void)
{
	return g_get_real_time();
}

/*
 * log_safe:
 *
 * @text as a fragment of one log line.  Fix: CWE-117 (log injection): a
 * sign-in name or account name comes straight from a form, and a newline,
 * an escape sequence or a forged "web portal: admin signed in" inside it
 * would be written to the server log (and the terminal) as it is.  Only
 * printable ASCII passes, quotes and backslashes included as '?', and
 * at most @max characters.
 */
static gchar *
log_safe(
	const gchar *text,
	guint        max
){
	GString *out = g_string_new(NULL);
	const gchar *p;

	for (p = (text != NULL) ? text : ""; *p != '\0'; p++)
	{
		if (out->len >= max)
		{
			g_string_append(out, "...");
			break;
		}
		if (*p >= 0x20 && *p < 0x7f && *p != '"' && *p != '\\')
			g_string_append_c(out, *p);
		else
			g_string_append_c(out, '?');
	}
	return g_string_free(out, FALSE);
}

/* the network thread's context; NULL before the listener listens */
static GMainContext *
net_context(
	CraftPortal *self
){
	return craft_web_get_context(self->web);
}

static const gchar *
header(
	HtmxRequest *request,
	const gchar *name
){
	SoupServerMessage *msg = htmx_request_get_message(request);

	if (msg == NULL)
		return NULL;
	return soup_message_headers_get_one(soup_server_message_get_request_headers(msg), name);
}

static gboolean
is_htmx(
	HtmxRequest *request
){
	return htmx_request_is_htmx(request);
}

static gchar *
client_address(
	CraftPortal *self,
	HtmxRequest *request
){
	SoupServerMessage *msg = htmx_request_get_message(request);

	return (msg != NULL) ? craft_web_dup_client_address(self->web, msg) : g_strdup("unknown");
}

static gchar *
cookie_value(
	HtmxRequest *request,
	const gchar *name
){
	g_autoptr(GHashTable) cookies = NULL;
	const gchar *raw = header(request, "Cookie");
	const gchar *v;

	if (raw == NULL)
		return NULL;
	cookies = htmx_cookie_parse_request(raw);
	if (cookies == NULL)
		return NULL;
	v = g_hash_table_lookup(cookies, name);
	return (v != NULL) ? g_strdup(v) : NULL;
}

static gchar *
make_cookie(
	CraftPortal *self,
	const gchar *name,
	const gchar *value,
	gint64       max_age,
	gboolean     http_only
){
	HtmxCookie *cookie = htmx_cookie_new(name, value);
	gchar *text;

	htmx_cookie_set_path(cookie, "/");
	htmx_cookie_set_max_age(cookie, max_age);
	htmx_cookie_set_secure(cookie, self->secure_cookies);
	htmx_cookie_set_http_only(cookie, http_only);
	htmx_cookie_set_same_site(cookie, HTMX_COOKIE_SAME_SITE_LAX);
	text = htmx_cookie_to_set_cookie(cookie);
	htmx_cookie_free(cookie);
	return text;
}

static HtmxResponse *
respond_text(
	guint        status,
	const gchar *content_type,
	const gchar *body
){
	HtmxResponse *r = htmx_response_new_with_content(body);

	htmx_response_set_status(r, status);
	htmx_response_set_content_type(r, content_type);
	htmx_response_add_header(r, "Cache-Control", "no-store");
	return r;
}

static HtmxResponse *
respond_html(
	const gchar *body
){
	return respond_text(200, "text/html; charset=utf-8", body);
}

static HtmxResponse *
respond_empty(
	guint status
){
	HtmxResponse *r = htmx_response_new();

	htmx_response_set_status(r, status);
	htmx_response_add_header(r, "Cache-Control", "no-store");
	return r;
}

/* a redirect that works for htmx (HX-Redirect) and plain forms (303) */
static HtmxResponse *
respond_redirect(
	HtmxRequest *request,
	const gchar *url
){
	HtmxResponse *r = htmx_response_new();

	htmx_response_add_header(r, "Cache-Control", "no-store");
	if (request != NULL && is_htmx(request))
	{
		htmx_response_redirect(r, url);
		return r;
	}
	htmx_response_set_status(r, 303);
	htmx_response_add_header(r, "Location", url);
	return r;
}

static gchar *
builder_to_text(
	JsonBuilder *b
){
	g_autoptr(JsonGenerator) gen = json_generator_new();
	g_autoptr(JsonNode) root = json_builder_get_root(b);
	g_autofree gchar *text = NULL;
	GString *safe;
	const gchar *p;

	json_generator_set_root(gen, root);
	text = json_generator_to_data(gen, NULL);
	/* safe inside <script type="application/json"> and an SSE data line */
	safe = g_string_new(NULL);
	for (p = text; *p != '\0'; p++)
	{
		if (*p == '<')
			g_string_append(safe, "\\u003c");
		else if (*p == '\n')
			g_string_append_c(safe, ' ');
		else
			g_string_append_c(safe, *p);
	}
	return g_string_free(safe, FALSE);
}

static void
pending_add(
	CraftPortal  *self,
	HtmxResponse *deferred
){
	g_hash_table_add(self->pending, g_object_ref(deferred));
}

/* answers @deferred unless a shutdown already did; network thread */
static void
pending_complete(
	CraftPortal  *self,
	HtmxResponse *deferred,
	HtmxResponse *answer
){
	if (!g_hash_table_contains(self->pending, deferred))
		return;
	htmx_response_complete(deferred, answer);
	g_hash_table_remove(self->pending, deferred);
}

/* ── sessions and visitors ───────────────────────────────────────────── */

typedef struct
{
	PortalSession   *session;  /* (nullable) borrowed from the table */
	gchar           *name;     /* (nullable) */
	CraftPortalRole  role;
} Visitor;

static void
visitor_clear(
	Visitor *v
){
	g_clear_pointer(&v->name, g_free);
	v->session = NULL;
}

G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(Visitor, visitor_clear)

#define VISITOR_INIT { NULL, NULL, CRAFT_PORTAL_ROLE_NONE }

static void
sessions_purge(
	CraftPortal *self
){
	GHashTableIter iter;
	gpointer v;
	gint64 now = now_real();

	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		if (((PortalSession *)v)->expires <= now)
			g_hash_table_iter_remove(&iter);
	}
}

static PortalSession *
session_create(
	CraftPortal     *self,
	const gchar     *name,
	CraftPortalRole  role,
	gboolean         from_code
){
	PortalSession *s;

	sessions_purge(self);
	/* full: the one idle longest goes */
	while (g_hash_table_size(self->sessions) >= MAX_SESSIONS)
	{
		GHashTableIter iter;
		gpointer k;
		gpointer v;
		gpointer oldest = NULL;
		gint64 seen = G_MAXINT64;

		g_hash_table_iter_init(&iter, self->sessions);
		while (g_hash_table_iter_next(&iter, &k, &v))
		{
			if (((PortalSession *)v)->last_seen < seen)
			{
				seen = ((PortalSession *)v)->last_seen;
				oldest = k;
			}
		}
		if (oldest == NULL)
			break;
		g_hash_table_remove(self->sessions, oldest);
	}
	s = g_new0(PortalSession, 1);
	s->id = htmx_secret_new_hex(32);
	s->csrf = htmx_secret_new_hex(32);
	s->name = g_strdup(name);
	s->role = role;
	s->from_code = from_code;
	s->last_seen = now_real();
	s->expires = s->last_seen + self->session_us;
	g_hash_table_insert(self->sessions, s->id, s);
	return s;
}

/*
 * visitor_get:
 *
 * Who is asking and what they may do.  A session whose account was
 * deleted ends here; an account's role is read afresh every time, so a
 * changed role applies at once.
 */
static void
visitor_get(
	CraftPortal *self,
	HtmxRequest *request,
	Visitor     *v
){
	g_autofree gchar *id = NULL;
	PortalSession *s;

	memset(v, 0, sizeof *v);
	if (!self->auth)
	{
		g_autofree gchar *name = cookie_value(request, NAME_COOKIE);

		v->role = self->anonymous_role;
		if (craft_portal_account_name_valid(name))
			v->name = g_steal_pointer(&name);
		return;
	}
	v->role = self->public_map ? CRAFT_PORTAL_ROLE_VIEWER : CRAFT_PORTAL_ROLE_NONE;
	id = cookie_value(request, SESSION_COOKIE);
	s = (id != NULL) ? g_hash_table_lookup(self->sessions, id) : NULL;
	if (s == NULL)
		return;
	if (s->expires <= now_real())
	{
		g_hash_table_remove(self->sessions, id);
		return;
	}
	if (!s->from_code)
	{
		CraftPortalRole role = craft_portal_accounts_get_role(self->accounts, s->name);

		if (role == CRAFT_PORTAL_ROLE_NONE)
		{
			g_hash_table_remove(self->sessions, id);
			return;
		}
		s->role = role;
	}
	s->last_seen = now_real();
	v->session = s;
	v->name = g_strdup(s->name);
	v->role = s->role;
}

/*
 * same_origin:
 *
 * Whether a state-changing request comes from a page of this site: its
 * Origin (or, lacking one, Referer) must name the host the request was
 * sent to (Host, or X-Forwarded-Host from a trusted proxy).  A request
 * naming neither is not from a browser page and passes: cross-site
 * forgery needs a browser.
 */
static gboolean
same_origin(
	CraftPortal *self,
	HtmxRequest *request
){
	SoupServerMessage *msg = htmx_request_get_message(request);
	const gchar *origin = header(request, "Origin");
	const gchar *host = header(request, "Host");
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *want = NULL;
	g_autofree gchar *got = NULL;
	gint port;

	if (origin == NULL || g_strcmp0(origin, "null") == 0)
		origin = header(request, "Referer");
	if (origin == NULL)
		return TRUE;
	if (msg != NULL && craft_web_is_trusted_proxy(self->web, msg) && header(request, "X-Forwarded-Host") != NULL)
	{
		g_auto(GStrv) parts = g_strsplit(header(request, "X-Forwarded-Host"), ",", 2);

		want = g_strstrip(g_strdup(parts[0]));
	}
	else
	{
		want = g_strdup(host);
	}
	if (want == NULL)
		return FALSE;
	uri = g_uri_parse(origin, G_URI_FLAGS_NONE, NULL);
	if (uri == NULL || g_uri_get_host(uri) == NULL)
		return FALSE;
	port = g_uri_get_port(uri);
	if (port == -1 || (port == 80 && g_strcmp0(g_uri_get_scheme(uri), "http") == 0) ||
	    (port == 443 && g_strcmp0(g_uri_get_scheme(uri), "https") == 0))
		got = g_strdup(g_uri_get_host(uri));
	else
		got = g_strdup_printf("%s:%d", g_uri_get_host(uri), port);
	/* Host may carry the default port the Origin leaves out */
	if (g_ascii_strcasecmp(got, want) == 0)
		return TRUE;
	if (strchr(got, ':') == NULL)
	{
		g_autofree gchar *with80 = g_strdup_printf("%s:80", got);
		g_autofree gchar *with443 = g_strdup_printf("%s:443", got);

		return g_ascii_strcasecmp(with80, want) == 0 || g_ascii_strcasecmp(with443, want) == 0;
	}
	return FALSE;
}

/*
 * post_allowed:
 *
 * The checks every POST passes: from this site, and (with a session) with
 * its CSRF token in X-CSRF-Token or the `_csrf` field.  On failure
 * @out_response is the 403.
 */
static gboolean
post_allowed(
	CraftPortal   *self,
	HtmxRequest   *request,
	Visitor       *v,
	HtmxResponse **out_response
){
	const gchar *token;

	*out_response = NULL;
	if (!same_origin(self, request))
	{
		*out_response = respond_text(403, "text/plain; charset=utf-8", "This request did not come from this site.\n");
		return FALSE;
	}
	if (v->session == NULL)
		return TRUE;
	token = header(request, "X-CSRF-Token");
	if (token == NULL)
		token = htmx_request_get_form_value(request, "_csrf");
	if (!htmx_secret_equals(v->session->csrf, token))
	{
		*out_response = respond_text(403, "text/plain; charset=utf-8",
		                             "The page is out of date: reload it and try again.\n");
		return FALSE;
	}
	return TRUE;
}

/* a response for a visitor who may not see a page */
static HtmxResponse *
respond_denied(
	CraftPortal *self,
	HtmxRequest *request,
	Visitor     *v
){
	if (self->auth && v->session == NULL)
		return respond_redirect(request, "/login");
	return respond_text(403, "text/plain; charset=utf-8", "You may not do that.\n");
}

/* land claims (0.43), further down */
static gchar *claims_json (CraftPortal *self);
static gchar *admin_claims_html (CraftPortal *self, const gchar *query);

/* ── rendering ───────────────────────────────────────────────────────── */

static GHashTable *
vars_new(void)
{
	return g_hash_table_new_full(g_str_hash, g_str_equal, NULL, g_free);
}

static gchar *
render(
	CraftPortal *self,
	const gchar *template_name,
	GHashTable  *vars
){
	g_autoptr(GError) error = NULL;
	gchar *out = htmx_template_engine_render(self->templates, template_name, vars, &error);

	if (out == NULL)
	{
		g_warning("web portal: template %s: %s", template_name, error->message);
		return g_strdup("<p>The page could not be drawn (see the server log).</p>");
	}
	return out;
}

static gchar *
nav_html(
	CraftPortal *self,
	Visitor     *v,
	const gchar *here
){
	GString *nav = g_string_new(NULL);

	(void)self;
	if (v->role >= CRAFT_PORTAL_ROLE_VIEWER)
		g_string_append_printf(nav, "<a href=\"/\"%s>Map</a>", g_strcmp0(here, "map") == 0 ? " class=\"here\"" : "");
	if (v->role >= CRAFT_PORTAL_ROLE_PLAYER)
		g_string_append_printf(nav, "<a href=\"/power\"%s>Power</a>", g_strcmp0(here, "power") == 0 ? " class=\"here\"" : "");
	if (v->role >= CRAFT_PORTAL_ROLE_VIEWER)
	{
		g_string_append_printf(nav, "<a href=\"/progress\"%s>Progress</a>", g_strcmp0(here, "progress") == 0 ? " class=\"here\"" : "");
		g_string_append_printf(nav, "<a href=\"/recipes\"%s>Recipes</a>", g_strcmp0(here, "recipes") == 0 ? " class=\"here\"" : "");
		g_string_append_printf(nav, "<a href=\"/pollution\"%s>Air</a>", g_strcmp0(here, "pollution") == 0 ? " class=\"here\"" : "");
		g_string_append_printf(nav, "<a href=\"/trains\"%s>Trains</a>", g_strcmp0(here, "trains") == 0 ? " class=\"here\"" : "");
		g_string_append_printf(nav, "<a href=\"/market\"%s>Market</a>", g_strcmp0(here, "market") == 0 ? " class=\"here\"" : "");
		g_string_append_printf(nav, "<a href=\"/jobs\"%s>Jobs and rent</a>", g_strcmp0(here, "jobs") == 0 ? " class=\"here\"" : "");
	}
	if (v->role >= CRAFT_PORTAL_ROLE_PLAYER && v->name != NULL && (v->session != NULL || v->role >= CRAFT_PORTAL_ROLE_ADMIN))
	{
		g_string_append_printf(nav, "<a href=\"/wallet\"%s>Wallet</a>", g_strcmp0(here, "wallet") == 0 ? " class=\"here\"" : "");
		g_string_append_printf(nav, "<a href=\"/network\"%s>Network</a>", g_strcmp0(here, "network") == 0 ? " class=\"here\"" : "");
	}
	if (v->role >= CRAFT_PORTAL_ROLE_PLAYER && v->session != NULL)
		g_string_append_printf(nav, "<a href=\"/claims\"%s>Claims</a>", g_strcmp0(here, "claims") == 0 ? " class=\"here\"" : "");
	if (v->role >= CRAFT_PORTAL_ROLE_ADMIN)
		g_string_append_printf(nav, "<a href=\"/admin\"%s>Admin</a>",
		                       g_strcmp0(here, "admin") == 0 ? " class=\"here\"" : "");
	if (v->session != NULL)
		g_string_append_printf(nav, "<a href=\"/account\"%s>Account</a>",
		                       g_strcmp0(here, "account") == 0 ? " class=\"here\"" : "");
	return g_string_free(nav, FALSE);
}

static gchar *
who_html(
	CraftPortal *self,
	Visitor     *v
){
	g_autofree gchar *name = esc(v->name);

	if (v->session != NULL)
		return g_strdup_printf("<span class=\"user\">%s <small>%s</small></span>"
		                       "<form method=\"post\" action=\"/logout\" class=\"inline\">"
		                       "<input type=\"hidden\" name=\"_csrf\" value=\"%s\">"
		                       "<button type=\"submit\" class=\"link\">Sign out</button></form>",
		                       name, craft_portal_role_to_string(v->role), v->session->csrf);
	if (self->auth)
		return g_strdup("<a href=\"/login\">Sign in</a>");
	if (v->name != NULL)
		return g_strdup_printf("<span class=\"user\">%s <small>guest</small></span>", name);
	return g_strdup("<span class=\"user\"><small>guest</small></span>");
}

/* a full page: @content in the layout */
static HtmxResponse *
page(
	CraftPortal *self,
	Visitor     *v,
	const gchar *here,
	const gchar *heading,
	const gchar *content
){
	g_autoptr(GHashTable) vars = vars_new();
	g_autofree gchar *html = NULL;

	g_hash_table_insert(vars, (gpointer)"title", g_strdup(self->title));
	g_hash_table_insert(vars, (gpointer)"heading", g_strdup(heading != NULL ? heading : self->title));
	g_hash_table_insert(vars, (gpointer)"csrf", g_strdup(v->session != NULL ? v->session->csrf : ""));
	g_hash_table_insert(vars, (gpointer)"nav", nav_html(self, v, here));
	g_hash_table_insert(vars, (gpointer)"who", who_html(self, v));
	g_hash_table_insert(vars, (gpointer)"version", g_strdup(CRAFT_VERSION_STRING));
	g_hash_table_insert(vars, (gpointer)"content", g_strdup(content));
	html = render(self, "layout.html", vars);
	return respond_html(html);
}

static gchar *
time_of_day(
	guint64 time
){
	guint64 t = time % 24000;
	guint hours = (guint)((t / 1000 + 6) % 24);
	guint minutes = (guint)((t % 1000) * 60 / 1000);

	return g_strdup_printf("Day %" G_GUINT64_FORMAT ", %02u:%02u", time / 24000 + 1, hours, minutes);
}

static gchar *
status_html(
	CraftPortal *self,
	gboolean     admin
){
	CraftPortalSnapshot *s = self->snapshot;
	GString *out = g_string_new("<dl class=\"stats\">");
	g_autofree gchar *tod = NULL;

	if (s == NULL)
	{
		g_string_append(out, "<div><dt>Server</dt><dd>starting</dd></div></dl>");
		return g_string_free(out, FALSE);
	}
	tod = time_of_day(s->time);
	g_string_append_printf(out, "<div><dt>Online</dt><dd>%u / %u</dd></div>", s->players->len, s->max_players);
	g_string_append_printf(out, "<div><dt>Time</dt><dd>%s</dd></div>", tod);
	g_string_append_printf(out, "<div><dt>Difficulty</dt><dd>%s</dd></div>", craft_difficulty_to_string(s->difficulty));
	g_string_append_printf(out, "<div><dt>Tick</dt><dd>%.1f ms</dd></div>", s->tick_ms);
	if (s->paused)
		g_string_append(out, "<div class=\"paused\"><dt>World</dt><dd>paused</dd></div>");
	if (admin)
	{
		g_string_append_printf(out, "<div><dt>Regions</dt><dd>%u</dd></div><div><dt>Chunks</dt><dd>%u</dd></div>",
		                       s->regions, s->chunks);
		g_string_append_printf(out, "<div><dt>Lagged</dt><dd>%" G_GUINT64_FORMAT "</dd></div>", s->lagged_ticks);
	}
	g_string_append(out, "</dl>");
	return g_string_free(out, FALSE);
}

static gchar *
players_html(
	CraftPortal *self,
	gboolean     admin
){
	CraftPortalSnapshot *s = self->snapshot;
	gboolean positions = admin || self->show_players;
	GString *out = g_string_new(NULL);
	guint i;

	if (s == NULL || s->players->len == 0)
	{
		g_string_append(out, "<li class=\"empty\">Nobody is online.</li>");
		return g_string_free(out, FALSE);
	}
	for (i = 0; i < s->players->len; i++)
	{
		CraftPortalPlayer *p = g_ptr_array_index(s->players, i);
		g_autofree gchar *name = esc(p->name);

		g_string_append(out, "<li class=\"player\">");
		if (positions)
			g_string_append_printf(out, "<button type=\"button\" class=\"locate\" data-name=\"%s\" data-x=\"%.1f\" "
			                       "data-z=\"%.1f\" title=\"Show on the map\">%s</button>",
			                       name, p->pos[0], p->pos[2], name);
		else
			g_string_append_printf(out, "<span class=\"name\">%s</span>", name);
		g_string_append_printf(out, " <span class=\"meta\">%s%s%s</span>", craft_game_mode_to_string(p->mode),
		                       p->op ? " · op" : "", p->dead ? " · dead" : (p->sleeping ? " · asleep" : ""));
		if (positions)
			g_string_append_printf(out, "<span class=\"hp\" title=\"health %.0f, food %.0f\">♥ %.0f</span>",
			                       p->health, p->food, p->health);
		if (admin)
			g_string_append_printf(out, " <button type=\"button\" class=\"danger small\" hx-post=\"/admin/kick\" "
			                       "hx-vals='{\"name\":\"%s\"}' hx-confirm=\"Kick %s?\" hx-swap=\"none\">Kick</button>",
			                       name, name);
		g_string_append(out, "</li>");
	}
	return g_string_free(out, FALSE);
}

/* watts as people read them */
static gchar *
watts(
	gdouble w
){
	if (w >= 1.0e6)
		return g_strdup_printf("%.2f MW", w / 1.0e6);
	if (w >= 1.0e3)
		return g_strdup_printf("%.1f kW", w / 1.0e3);
	return g_strdup_printf("%.0f W", w);
}

/* power_html: the power networks as table rows (0.36); positions for
 * administrators, or everyone when the portal shows players */
static gchar *
power_html(
	CraftPortal *self,
	gboolean     admin
){
	CraftPortalSnapshot *s = self->snapshot;
	gboolean positions = admin || self->show_players;
	GString *out = g_string_new(NULL);
	guint i;

	if (s == NULL || s->power->len == 0)
	{
		g_string_append(out, "<tr><td colspan=\"7\" class=\"empty\">No power networks are loaded.</td></tr>");
		return g_string_free(out, FALSE);
	}
	for (i = 0; i < s->power->len; i++)
	{
		CraftPortalPower *p = g_ptr_array_index(s->power, i);
		g_autofree gchar *label = esc(p->label);
		g_autofree gchar *supply = watts(p->supply);
		g_autofree gchar *demand = watts(p->demand);
		g_autofree gchar *loss = watts(p->loss);
		/* nothing to serve with: no source gives this network a voltage */
		gdouble served = (p->voltage <= 0.0) ? 0.0 : (p->demand > 0.0) ? MIN(1.0, p->delivered / p->demand) : 1.0;
		gdouble load = (p->ampacity > 0.0) ? p->current / p->ampacity : 0.0;
		gboolean dark = (p->voltage <= 0.0);
		const gchar *state = (p->overloaded || (p->fault != NULL && !dark)) ? "bad" : (served < 0.999 ? "warn" : "ok");

		g_string_append_printf(out, "<tr class=\"%s\"><td>%s <small>%s</small></td>", state, label, p->dc ? "DC" : "AC");
		g_string_append_printf(out, "<td>%.0f V</td><td>%s</td><td>%s</td>", p->voltage, supply, demand);
		g_string_append_printf(out, "<td><meter min=\"0\" max=\"1\" low=\"0.5\" high=\"0.99\" optimum=\"1\" value=\"%.3f\" "
		                       "title=\"%.0f%% served\"></meter> %.0f%%</td>", served, 100.0 * served, 100.0 * served);
		g_string_append_printf(out, "<td>%.1f A <small>of %.0f A (%.0f%%)</small> · loss %s</td>", p->current, p->ampacity,
		                       100.0 * load, loss);
		g_string_append(out, "<td>");
		if (p->fault != NULL)
		{
			g_autofree gchar *fault = esc(p->fault);

			g_string_append_printf(out, "<span class=\"fault\">%s</span> ", fault);
		}
		else if (p->overloaded)
			g_string_append(out, "<span class=\"fault\">overloaded</span> ");
		g_string_append_printf(out, "%u wire, %u devices", p->conductors, p->devices);
		if (positions)
			g_string_append_printf(out, " <span class=\"where\">at %d %d %d</span>", p->pos[0], p->pos[1], p->pos[2]);
		g_string_append(out, "</td></tr>");
	}
	return g_string_free(out, FALSE);
}

/* power_totals_html: the sums above the table */
static gchar *
power_totals_html(
	CraftPortal *self
){
	CraftPortalSnapshot *s = self->snapshot;
	gdouble supply = 0.0;
	gdouble demand = 0.0;
	gdouble loss = 0.0;
	guint faults = 0;
	guint dark = 0;
	guint i;
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	g_autofree gchar *c = NULL;

	for (i = 0; s != NULL && i < s->power->len; i++)
	{
		CraftPortalPower *p = g_ptr_array_index(s->power, i);

		supply += p->supply;
		demand += p->demand;
		loss += p->loss;
		if (p->voltage <= 0.0)
			dark++;
		else if (p->fault != NULL || p->overloaded)
			faults++;
	}
	a = watts(supply);
	b = watts(demand);
	c = watts(loss);
	return g_strdup_printf("<dl class=\"stats\"><div><dt>Networks</dt><dd>%u</dd></div><div><dt>Generating</dt><dd>%s</dd></div>"
	                       "<div><dt>Wanted</dt><dd>%s</dd></div><div><dt>Lost in wires</dt><dd>%s</dd></div>"
	                       "<div><dt>Faults</dt><dd>%u</dd></div><div><dt>Unpowered</dt><dd>%u</dd></div>"
	                       "<div><dt>Utility poles</dt><dd>%u</dd></div><div><dt>Overhead spans</dt><dd>%u</dd></div></dl>",
	                       s != NULL ? s->power->len : 0, a, b, c, faults, dark, s != NULL ? s->poles : 0,
	                       s != NULL ? s->spans : 0);
}

static gchar *
players_json(
	CraftPortal *self,
	gboolean     admin
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	CraftPortalSnapshot *s = self->snapshot;
	guint i;

	json_builder_begin_array(b);
	if (s != NULL && (admin || self->show_players))
	{
		for (i = 0; i < s->players->len; i++)
		{
			CraftPortalPlayer *p = g_ptr_array_index(s->players, i);

			json_builder_begin_object(b);
			json_builder_set_member_name(b, "name");
			json_builder_add_string_value(b, p->name);
			json_builder_set_member_name(b, "x");
			json_builder_add_double_value(b, p->pos[0]);
			json_builder_set_member_name(b, "y");
			json_builder_add_double_value(b, p->pos[1]);
			json_builder_set_member_name(b, "z");
			json_builder_add_double_value(b, p->pos[2]);
			json_builder_set_member_name(b, "yaw");
			json_builder_add_double_value(b, p->yaw);
			json_builder_set_member_name(b, "health");
			json_builder_add_double_value(b, p->health);
			json_builder_set_member_name(b, "mode");
			json_builder_add_string_value(b, craft_game_mode_to_string(p->mode));
			json_builder_set_member_name(b, "dead");
			json_builder_add_boolean_value(b, p->dead);
			json_builder_end_object(b);
		}
	}
	json_builder_end_array(b);
	return builder_to_text(b);
}

static gchar *
chat_line_html(
	ChatEntry *e
){
	g_autoptr(GDateTime) when = g_date_time_new_from_unix_local(e->when / G_USEC_PER_SEC);
	g_autofree gchar *hhmm = (when != NULL) ? g_date_time_format(when, "%H:%M") : g_strdup("");
	g_autofree gchar *text = esc(e->text);

	return g_strdup_printf("<li data-seq=\"%" G_GUINT64_FORMAT "\"><time>%s</time> %s</li>", e->seq, hhmm, text);
}

static gchar *
chat_history_html(
	CraftPortal *self
){
	GString *out = g_string_new(NULL);
	GList *l;

	for (l = self->chat.head; l != NULL; l = l->next)
	{
		g_autofree gchar *line = chat_line_html(l->data);

		g_string_append(out, line);
	}
	return g_string_free(out, FALSE);
}

static gchar *
map_config_json(
	CraftPortal *self,
	gboolean     admin
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autofree gchar *players = players_json(self, admin);
	CraftPortalSnapshot *s = self->snapshot;
	g_autofree gchar *head = NULL;
	gchar *out;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "tile");
	json_builder_add_int_value(b, CRAFT_MAP_TILE_SIZE);
	json_builder_set_member_name(b, "maxZoom");
	json_builder_add_int_value(b, CRAFT_MAP_MAX_ZOOM);
	json_builder_set_member_name(b, "spawn");
	json_builder_begin_array(b);
	json_builder_add_double_value(b, s != NULL ? s->spawn[0] : 0.0);
	json_builder_add_double_value(b, s != NULL ? s->spawn[2] : 0.0);
	json_builder_end_array(b);
	json_builder_set_member_name(b, "radius");
	json_builder_add_int_value(b, g_atomic_int_get(&self->map_radius));
	json_builder_set_member_name(b, "epoch");
	json_builder_add_int_value(b, (gint64)craft_map_get_epoch(self->map));
	json_builder_set_member_name(b, "showPlayers");
	json_builder_add_boolean_value(b, admin || self->show_players);
	json_builder_end_object(b);
	head = builder_to_text(b);
	/* splice the player list and the claims (0.43) in as members */
	{
		g_autofree gchar *claims = claims_json(self);

		out = g_strdup_printf("%.*s,\"players\":%s,\"claims\":%s}", (gint)(strlen(head) - 1), head, players, claims);
	}
	return out;
}

static gchar *
accounts_html(
	CraftPortal *self,
	Visitor     *v,
	const gchar *message
){
	g_autoptr(GPtrArray) list = craft_portal_accounts_list(self->accounts);
	GString *out = g_string_new(NULL);
	guint i;

	if (message != NULL)
	{
		g_autofree gchar *m = esc(message);

		g_string_append_printf(out, "<p class=\"note\">%s</p>", m);
	}
	g_string_append(out, "<table class=\"accounts\"><thead><tr><th>Name</th><th>Role</th><th></th></tr></thead><tbody>");
	if (list->len == 0)
		g_string_append(out, "<tr><td colspan=\"3\" class=\"empty\">No accounts.</td></tr>");
	for (i = 0; i < list->len; i++)
	{
		CraftPortalAccountInfo *a = g_ptr_array_index(list, i);
		g_autofree gchar *name = esc(a->name);
		static const CraftPortalRole roles[] = { CRAFT_PORTAL_ROLE_VIEWER, CRAFT_PORTAL_ROLE_PLAYER,
		                                         CRAFT_PORTAL_ROLE_ADMIN };
		guint r;

		g_string_append_printf(out, "<tr><td>%s%s</td><td><select name=\"role\" hx-post=\"/admin/accounts/role\" "
		                       "hx-vals='{\"name\":\"%s\"}' hx-target=\"#accounts\" hx-trigger=\"change\">",
		                       name, (v->name != NULL && g_ascii_strcasecmp(v->name, a->name) == 0) ? " (you)" : "",
		                       name);
		for (r = 0; r < G_N_ELEMENTS(roles); r++)
			g_string_append_printf(out, "<option value=\"%s\"%s>%s</option>", craft_portal_role_to_string(roles[r]),
			                       roles[r] == a->role ? " selected" : "", craft_portal_role_to_string(roles[r]));
		g_string_append_printf(out, "</select></td><td><button type=\"button\" class=\"danger small\" "
		                       "hx-post=\"/admin/accounts/delete\" hx-vals='{\"name\":\"%s\"}' hx-target=\"#accounts\" "
		                       "hx-confirm=\"Delete the account %s?\">Delete</button></td></tr>",
		                       name, name);
	}
	g_string_append(out, "</tbody></table>");
	return g_string_free(out, FALSE);
}

/* ── the live stream ─────────────────────────────────────────────────── */

/*
 * sessions_drop_account:
 *
 * Ends every password sign-in of account @name except @keep_id (the
 * session that changed the password).  Fix: CWE-613 (insufficient session
 * expiration): a stolen cookie must not outlive the password change that
 * is meant to lock its holder out.  Sessions made with a one-time code
 * belong to the in-game player, not to the account's password, and stay.
 */
static void
sessions_drop_account(
	CraftPortal *self,
	const gchar *name,
	const gchar *keep_id
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		PortalSession *s = v;

		if (!s->from_code && g_ascii_strcasecmp(s->name, name) == 0 &&
		    (keep_id == NULL || g_strcmp0(s->id, keep_id) != 0))
			g_hash_table_iter_remove(&iter);
	}
}

/*
 * stream_allowed:
 *
 * Whether the sign-in a live stream was opened with still stands, and what
 * it may see now.  Fix: CWE-613 / CWE-285: a stream used to keep the role
 * it was opened with for as long as the tab stayed open, so an
 * administrator who signed out, was demoted, deleted or expired kept
 * receiving the admin feed (every player's position, kick buttons).
 */
static gboolean
stream_allowed(
	CraftPortal *self,
	Stream      *st
){
	PortalSession *s;

	if (st->session_id == NULL)
		return TRUE;
	s = g_hash_table_lookup(self->sessions, st->session_id);
	if (s == NULL)
		return FALSE;
	if (s->expires <= now_real())
	{
		g_hash_table_remove(self->sessions, st->session_id);
		return FALSE;
	}
	if (!s->from_code)
	{
		CraftPortalRole role = craft_portal_accounts_get_role(self->accounts, s->name);

		if (role == CRAFT_PORTAL_ROLE_NONE)
		{
			g_hash_table_remove(self->sessions, st->session_id);
			return FALSE;
		}
		s->role = role;
	}
	st->role = s->role;
	return st->role >= CRAFT_PORTAL_ROLE_VIEWER;
}

/* closes the streams whose sign-in ended, or that stopped reading */
static void
streams_revalidate(
	CraftPortal *self
){
	guint i = 0;

	while (i < self->streams->len)
	{
		Stream *st = g_ptr_array_index(self->streams, i);

		if (st->drop || !htmx_sse_connection_is_connected(st->conn) || !stream_allowed(self, st))
			g_ptr_array_remove_index_fast(self->streams, i);
		else
			i++;
	}
}

/*
 * stream_send / stream_comment:
 *
 * Queue one chunk on a stream.  Fix: CWE-400 / CWE-770: libsoup keeps
 * every appended chunk in memory until the socket takes it, so a client
 * that opens /events and never reads grew the server's memory with every
 * snapshot.  The socket's "wrote-chunk" counts what left; a stream more
 * than STREAM_BACKLOG_MAX chunks behind is dropped by the next keepalive
 * (the browser's EventSource reconnects by itself).
 */
static void
stream_send(
	Stream      *st,
	const gchar *event,
	const gchar *data
){
	if (st->drop || !htmx_sse_connection_is_connected(st->conn))
		return;
	if ((gint64)(st->sent - st->wrote) > STREAM_BACKLOG_MAX)
	{
		st->drop = TRUE;
		return;
	}
	st->sent++;
	htmx_sse_connection_send_event(st->conn, event, data, NULL);
}

static void
stream_comment(
	Stream      *st,
	const gchar *text
){
	if (st->drop || !htmx_sse_connection_is_connected(st->conn))
		return;
	if ((gint64)(st->sent - st->wrote) > STREAM_BACKLOG_MAX)
	{
		st->drop = TRUE;
		return;
	}
	st->sent++;
	htmx_sse_connection_send_comment(st->conn, text);
}

static void
on_stream_wrote(
	SoupServerMessage *msg,
	gpointer           user_data
){
	Stream *st = user_data;

	(void)msg;
	st->wrote++;
}


static void
broadcast(
	CraftPortal *self,
	const gchar *event,
	const gchar *for_others,
	const gchar *for_admins
){
	guint i;

	for (i = 0; i < self->streams->len; i++)
	{
		Stream *st = g_ptr_array_index(self->streams, i);
		const gchar *data = (st->role >= CRAFT_PORTAL_ROLE_ADMIN && for_admins != NULL) ? for_admins : for_others;

		if (data != NULL)
			stream_send(st, event, data);
	}
}

/* sends @fresh as @event unless it is what went out last (in @last) */
static void
broadcast_changed(
	CraftPortal  *self,
	const gchar  *event,
	gchar       **last,
	gchar        *fresh_others,
	gchar        *fresh_admins
){
	gboolean others = g_strcmp0(last[0], fresh_others) != 0;
	gboolean admins = g_strcmp0(last[1], fresh_admins) != 0;
	guint i;

	if (others || admins)
	{
		for (i = 0; i < self->streams->len; i++)
		{
			Stream *st = g_ptr_array_index(self->streams, i);
			gboolean admin = st->role >= CRAFT_PORTAL_ROLE_ADMIN;

			if (admin ? admins : others)
				stream_send(st, event, admin ? fresh_admins : fresh_others);
		}
	}
	g_free(last[0]);
	g_free(last[1]);
	last[0] = fresh_others;
	last[1] = fresh_admins;
}

static void
on_stream_closed(
	HtmxSseConnection *conn,
	gpointer           user_data
){
	CraftPortal *self = user_data;
	guint i;

	for (i = 0; i < self->streams->len; i++)
	{
		Stream *st = g_ptr_array_index(self->streams, i);

		if (st->conn == conn)
		{
			/* the handler is being run: do not disconnect it from inside */
			g_signal_handler_disconnect(st->conn, st->closed_id);
			st->closed_id = 0;
			g_ptr_array_remove_index_fast(self->streams, i);
			return;
		}
	}
}

static gboolean
keepalive_tick(
	gpointer data
){
	CraftPortal *self = data;
	guint i;

	/* sign-ins that ended and readers that stalled go first */
	sessions_purge(self);
	streams_revalidate(self);
	/* proxies close a stream that says nothing for a minute or two */
	for (i = 0; i < self->streams->len; i++)
		stream_comment(g_ptr_array_index(self->streams, i), "keepalive");
	/* the limiters keep a bucket per address: start over hourly */
	if (g_get_monotonic_time() - self->limiters_made > (gint64)G_USEC_PER_SEC * 3600)
	{
		g_object_unref(self->login_limiter);
		g_object_unref(self->chat_limiter);
		self->login_limiter = htmx_rate_limiter_new(MAX(self->login_per_minute, 1u),
		                                            MAX(self->login_per_minute, 1u) / 60.0);
		self->chat_limiter = htmx_rate_limiter_new(5, 0.5);
		self->limiters_made = g_get_monotonic_time();
	}
	return G_SOURCE_CONTINUE;
}

/* ── publishing (from the global tick) ───────────────────────────────── */

static void
send_map_changes(
	CraftPortal *self
){
	g_autoptr(GArray) changes = NULL;
	g_autoptr(JsonBuilder) b = NULL;
	g_autofree gchar *data = NULL;
	guint i;

	if (self->map == NULL || self->streams->len == 0)
		return;
	changes = craft_map_take_changes(self->map);
	if (changes->len == 0)
		return;
	b = json_builder_new();
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "epoch");
	json_builder_add_int_value(b, (gint64)craft_map_get_epoch(self->map));
	if (changes->len / 2 > CHANGES_MAX)
	{
		/* so much changed that reloading every tile is simpler */
		json_builder_set_member_name(b, "all");
		json_builder_add_boolean_value(b, TRUE);
	}
	else
	{
		json_builder_set_member_name(b, "tiles");
		json_builder_begin_array(b);
		for (i = 0; i + 1 < changes->len; i += 2)
		{
			json_builder_begin_array(b);
			json_builder_add_int_value(b, g_array_index(changes, gint, i));
			json_builder_add_int_value(b, g_array_index(changes, gint, i + 1));
			json_builder_end_array(b);
		}
		json_builder_end_array(b);
	}
	json_builder_end_object(b);
	data = builder_to_text(b);
	broadcast(self, "map", data, NULL);
}

static gboolean
publish_on_net(
	gpointer data
){
	CraftPortal *self = CRAFT_PORTAL(g_object_get_data(G_OBJECT(data), "portal"));
	CraftPortalSnapshot *s = g_object_steal_data(G_OBJECT(data), "snapshot");

	if (self == NULL || self->shut)
	{
		craft_portal_snapshot_free(s);
		return G_SOURCE_REMOVE;
	}
	craft_portal_snapshot_free(self->snapshot);
	self->snapshot = s;
	/* the clock and tick time change every snapshot: once a second is plenty */
	if (g_get_monotonic_time() - self->last_status >= G_USEC_PER_SEC)
	{
		self->last_status = g_get_monotonic_time();
		broadcast_changed(self, "status", self->sent_status, status_html(self, FALSE), status_html(self, TRUE));
	}
	broadcast_changed(self, "players", self->sent_players, players_html(self, FALSE), players_html(self, TRUE));
	broadcast_changed(self, "players-json", self->sent_json, players_json(self, FALSE), players_json(self, TRUE));
	send_map_changes(self);
	/* the claims (0.43): the same JSON to everyone who sees the map */
	{
		g_autofree gchar *claims = claims_json(self);

		broadcast_changed(self, "claims", self->sent_claims, g_strdup(claims), g_strdup(claims));
	}
	return G_SOURCE_REMOVE;
}

/**
 * craft_portal_set_map_radius: (skip)
 * @self: the portal
 * @radius: blocks drawn around the spawn (0: everything)
 *
 * Any thread (a satellite in orbit, 0.44): what the map page says it may
 * show.
 */
void
craft_portal_set_map_radius(
	CraftPortal *self,
	gint         radius
){
	g_return_if_fail(CRAFT_IS_PORTAL(self));
	g_atomic_int_set(&self->map_radius, radius);
}

/**
 * craft_portal_publish:
 * @self: the portal
 * @snapshot: (transfer full): the state of the world now
 *
 * Any thread (the server's global tick): hands the network thread a new
 * snapshot; browsers get whatever changed.
 */
void
craft_portal_publish(
	CraftPortal         *self,
	CraftPortalSnapshot *snapshot
){
	GMainContext *ctx;
	GObject *box;

	g_return_if_fail(CRAFT_IS_PORTAL(self));
	g_return_if_fail(snapshot != NULL);
	ctx = net_context(self);
	if (ctx == NULL)
	{
		craft_portal_snapshot_free(snapshot);
		return;
	}
	/* a throwaway object carries both through the invocation */
	box = g_object_new(G_TYPE_OBJECT, NULL);
	g_object_set_data_full(box, "portal", g_object_ref(self), g_object_unref);
	g_object_set_data_full(box, "snapshot", snapshot, (GDestroyNotify)craft_portal_snapshot_free);
	g_main_context_invoke_full(ctx, G_PRIORITY_DEFAULT, publish_on_net, box, g_object_unref);
}

static gboolean
chat_on_net(
	gpointer data
){
	CraftPortal *self = CRAFT_PORTAL(g_object_get_data(G_OBJECT(data), "portal"));
	const gchar *text = g_object_get_data(G_OBJECT(data), "text");
	g_autofree gchar *html = NULL;
	ChatEntry *e;

	if (self == NULL || self->shut || text == NULL)
		return G_SOURCE_REMOVE;
	e = g_new0(ChatEntry, 1);
	e->seq = ++self->chat_seq;
	e->when = now_real();
	e->text = g_strdup(text);
	g_queue_push_tail(&self->chat, e);
	while (self->chat.length > self->chat_history)
		chat_entry_free(g_queue_pop_head(&self->chat));
	html = chat_line_html(e);
	broadcast(self, "chat", html, NULL);
	return G_SOURCE_REMOVE;
}

/**
 * craft_portal_add_chat:
 * @self: the portal
 * @text: a chat line as players saw it
 *
 * Any thread: adds a line to the portal's chat history and streams it.
 */
void
craft_portal_add_chat(
	CraftPortal *self,
	const gchar *text
){
	GMainContext *ctx;
	GObject *box;

	g_return_if_fail(CRAFT_IS_PORTAL(self));
	g_return_if_fail(text != NULL);
	ctx = net_context(self);
	if (ctx == NULL || !self->chat_enabled)
		return;
	box = g_object_new(G_TYPE_OBJECT, NULL);
	g_object_set_data_full(box, "portal", g_object_ref(self), g_object_unref);
	g_object_set_data_full(box, "text", g_strdup(text), g_free);
	g_main_context_invoke_full(ctx, G_PRIORITY_DEFAULT, chat_on_net, box, g_object_unref);
}

static gboolean
forget_on_net(
	gpointer data
){
	CraftPortal *self = CRAFT_PORTAL(g_object_get_data(G_OBJECT(data), "portal"));
	const gchar *name = g_object_get_data(G_OBJECT(data), "name");

	if (self == NULL || self->shut || name == NULL)
		return G_SOURCE_REMOVE;
	sessions_drop_account(self, name, NULL);
	streams_revalidate(self);
	return G_SOURCE_REMOVE;
}

/**
 * craft_portal_forget_sessions:
 * @self: the portal
 * @name: an account whose password was just changed from the game or the console
 *
 * Any thread: ends every password sign-in of account @name (and its live
 * streams), so a reset locks out whoever held the old password.  Sign-ins
 * made with a one-time code stay.
 */
void
craft_portal_forget_sessions(
	CraftPortal *self,
	const gchar *name
){
	GMainContext *ctx;
	GObject *box;

	g_return_if_fail(CRAFT_IS_PORTAL(self));
	g_return_if_fail(name != NULL);
	ctx = net_context(self);
	if (ctx == NULL)
		return;
	box = g_object_new(G_TYPE_OBJECT, NULL);
	g_object_set_data_full(box, "portal", g_object_ref(self), g_object_unref);
	g_object_set_data_full(box, "name", g_strdup(name), g_free);
	g_main_context_invoke_full(ctx, G_PRIORITY_DEFAULT, forget_on_net, box, g_object_unref);
}

/* ── slow work in a GTask ────────────────────────────────────────────── */

typedef enum
{
	WORK_LOGIN,
	WORK_SETUP,
	WORK_ACCOUNT_SET,
	WORK_OWN_PASSWORD
} WorkKind;

typedef struct
{
	WorkKind         kind;
	CraftPortal     *portal;     /* (owned) */
	HtmxResponse    *deferred;   /* (owned) */
	gchar           *name;
	gchar           *secret;     /* wiped */
	gchar           *secret2;    /* wiped */
	CraftPortalRole  role;
	gboolean         has_account;
	gchar           *keep_id;    /* (nullable) the actor's own session, kept when a password changes */
	/* results */
	CraftPortalRole  result_role;
	gchar           *result_name;
	gchar           *error;
} Work;

static void
work_free(
	gpointer data
){
	Work *w = data;

	g_object_unref(w->portal);
	g_object_unref(w->deferred);
	g_free(w->name);
	htmx_secret_free(w->secret);
	htmx_secret_free(w->secret2);
	htmx_secret_free(w->keep_id);
	g_free(w->result_name);
	g_free(w->error);
	g_free(w);
}

/* a worker thread: only the accounts (thread safe) are touched */
static void
work_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	Work *w = task_data;
	g_autoptr(GError) error = NULL;

	(void)source;
	(void)cancellable;
	switch (w->kind)
	{
	case WORK_LOGIN:
		w->result_role = craft_portal_accounts_verify(w->portal->accounts, w->name, w->secret, &w->result_name);
		break;
	case WORK_SETUP:
		if (craft_portal_accounts_redeem_setup(w->portal->accounts, w->secret2, w->name, w->secret, &error))
		{
			w->result_role = CRAFT_PORTAL_ROLE_ADMIN;
			w->result_name = g_strdup(w->name);
		}
		else
		{
			w->error = g_strdup(error->message);
		}
		break;
	case WORK_ACCOUNT_SET:
		if (!craft_portal_accounts_set_password(w->portal->accounts, w->name, w->role, w->secret, &error))
			w->error = g_strdup(error->message);
		break;
	case WORK_OWN_PASSWORD:
		/* an account's own password needs the current one first */
		if (w->has_account &&
		    craft_portal_accounts_verify(w->portal->accounts, w->name, w->secret2, NULL) == CRAFT_PORTAL_ROLE_NONE)
		{
			w->error = g_strdup("The current password is not right.");
			break;
		}
		if (!craft_portal_accounts_set_password(w->portal->accounts, w->name, w->has_account ? CRAFT_PORTAL_ROLE_NONE
		                                        : w->role, w->secret, &error))
			w->error = g_strdup(error->message);
		break;
	}
	g_task_return_boolean(task, TRUE);
}

static HtmxResponse *
login_page(
	CraftPortal *self,
	const gchar *error,
	const gchar *name
);

static HtmxResponse *
setup_page(
	CraftPortal *self,
	const gchar *error
);

static gchar *
account_message(
	const gchar *text,
	gboolean     ok
){
	g_autofree gchar *t = esc(text);

	return g_strdup_printf("<p class=\"%s\">%s</p>", ok ? "note" : "error", t);
}

/* back on the network thread: answers the request the work was for */
static void
work_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	CraftPortal *self = CRAFT_PORTAL(source);
	Work *w = g_task_get_task_data(G_TASK(result));
	g_autoptr(HtmxResponse) answer = NULL;

	(void)user_data;
	if (self->shut)
		return;
	switch (w->kind)
	{
	case WORK_LOGIN:
	case WORK_SETUP:
		if (w->result_role == CRAFT_PORTAL_ROLE_NONE)
		{
			if (w->kind == WORK_LOGIN)
			{
				g_autofree gchar *shown = log_safe(w->name, LOG_NAME_MAX);

				g_message("web portal: failed sign-in for \"%s\"", shown);
				answer = login_page(self, "That name and password do not match.", w->name);
			}
			else
			{
				answer = setup_page(self, w->error != NULL ? w->error : "Setup failed.");
			}
			htmx_response_set_status(answer, w->kind == WORK_LOGIN ? 401 : 400);
		}
		else
		{
			PortalSession *s = session_create(self, w->result_name, w->result_role, FALSE);
			g_autofree gchar *cookie = make_cookie(self, SESSION_COOKIE, s->id, self->session_us / G_USEC_PER_SEC, TRUE);

			g_message("web portal: %s signed in (%s)", s->name, craft_portal_role_to_string(w->result_role));
			answer = respond_redirect(NULL, w->kind == WORK_SETUP ? "/admin" : "/");
			htmx_response_append_header(answer, "Set-Cookie", cookie);
		}
		break;
	case WORK_ACCOUNT_SET:
		{
			Visitor v;
			g_autofree gchar *msg = NULL;
			g_autofree gchar *html = NULL;

			memset(&v, 0, sizeof v);
			msg = (w->error != NULL) ? g_strdup(w->error)
			                         : g_strdup_printf("Saved the account %s.", w->name);
			if (w->error == NULL)
			{
				g_autofree gchar *shown = log_safe(w->name, LOG_NAME_MAX);

				g_message("web portal: account %s set (%s)", shown, craft_portal_role_to_string(w->role));
				/* a reset password locks out the sessions the old one made */
				sessions_drop_account(self, w->name, w->keep_id);
				streams_revalidate(self);
			}
			html = accounts_html(self, &v, msg);
			answer = respond_html(html);
		}
		break;
	case WORK_OWN_PASSWORD:
		{
			g_autofree gchar *html = account_message(w->error != NULL ? w->error : "Your password is changed.",
			                                         w->error == NULL);

			if (w->error == NULL)
			{
				sessions_drop_account(self, w->name, w->keep_id);
				streams_revalidate(self);
			}
			answer = respond_html(html);
		}
		break;
	}
	pending_complete(self, w->deferred, answer);
}

/* starts @w (taken) and returns the deferred response it will answer */
static HtmxResponse *
work_start(
	CraftPortal *self,
	Work        *w
){
	g_autoptr(GTask) task = NULL;
	HtmxResponse *deferred = htmx_response_new_deferred();

	w->portal = g_object_ref(self);
	w->deferred = g_object_ref(deferred);
	pending_add(self, deferred);
	/* the callback runs on the thread-default context: the network thread's */
	task = g_task_new(self, NULL, work_done, NULL);
	g_task_set_task_data(task, w, work_free);
	g_task_run_in_thread(task, work_thread);
	return deferred;
}

/* ── commands (to the global tick) ───────────────────────────────────── */

typedef struct
{
	CraftPortal  *portal;    /* (owned) */
	HtmxResponse *deferred;  /* (owned) (nullable): fire and forget without */
	gchar        *output;
	gboolean      ran;
} CommandWait;

static void
command_wait_free(
	gpointer data
){
	CommandWait *c = data;

	g_object_unref(c->portal);
	g_clear_object(&c->deferred);
	g_free(c->output);
	g_free(c);
}

/* on the network thread */
static gboolean
command_answer(
	gpointer data
){
	CommandWait *c = data;
	g_autoptr(HtmxResponse) answer = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *html = NULL;

	if (c->deferred == NULL || c->portal->shut)
		return G_SOURCE_REMOVE;
	out = esc(c->ran ? (c->output != NULL && c->output[0] != '\0' ? c->output : "(no output)")
	                 : "The server stopped before the command ran.");
	html = g_strdup_printf("<pre class=\"console-output\">%s</pre>", out);
	answer = respond_html(html);
	pending_complete(c->portal, c->deferred, answer);
	return G_SOURCE_REMOVE;
}

/* on the server's global tick (or the stopping thread) */
static void
command_done(
	const gchar *output,
	gpointer     user_data
){
	CommandWait *c = user_data;
	GMainContext *ctx = net_context(c->portal);

	c->ran = (output != NULL);
	c->output = g_strdup(output);
	if (ctx == NULL || c->deferred == NULL)
	{
		command_wait_free(c);
		return;
	}
	g_main_context_invoke_full(ctx, G_PRIORITY_DEFAULT, command_answer, c, command_wait_free);
}

/*
 * loggable:
 *
 * @line as it may appear in the server log: the password given to
 * `/portal add NAME ROLE PASSWORD` or `/portal password PASSWORD` is
 * starred out.  Fix: CWE-532 (secret in a log file): the line is split the
 * way the server's own command parser (g_shell_parse_argv) splits it, so
 * doubled spaces, tabs, quotes ("pass word") and a quoted command name
 * cannot slip a password past the mask, which used to blank only the last
 * space-separated word of an exactly spelled command.  A line the parser
 * refuses never runs and is not logged.
 */
static gchar *
loggable(
	const gchar *line
){
	g_auto(GStrv) argv = NULL;
	GString *out;
	const gchar *cmd;
	gint argc = 0;
	gint keep;
	gint i;

	if (!g_shell_parse_argv(line, &argc, &argv, NULL) || argc == 0)
		return g_strdup("(a line the server cannot parse)");
	cmd = (argv[0][0] == '/') ? argv[0] + 1 : argv[0];
	keep = argc;
	if (argc >= 2 && g_ascii_strcasecmp(cmd, "portal") == 0)
	{
		/* the words before the password */
		if (g_ascii_strcasecmp(argv[1], "add") == 0)
			keep = 4;
		else if (g_ascii_strcasecmp(argv[1], "password") == 0)
			keep = 2;
	}
	if (keep >= argc)
		return log_safe(line, COMMAND_MAX);
	out = g_string_new(NULL);
	for (i = 0; i < keep; i++)
	{
		g_autofree gchar *word = log_safe(argv[i], LOG_NAME_MAX);

		g_string_append_printf(out, "%s ", word);
	}
	g_string_append(out, "********");
	return g_string_free(out, FALSE);
}

/* queues @line as a console command; with @deferred the output answers it */
static void
run_command(
	CraftPortal  *self,
	const gchar  *who,
	const gchar  *line,
	HtmxResponse *deferred
){
	CommandWait *c = g_new0(CommandWait, 1);

	c->portal = g_object_ref(self);
	c->deferred = (deferred != NULL) ? g_object_ref(deferred) : NULL;
	if (deferred != NULL)
		pending_add(self, deferred);
	{
		g_autofree gchar *shown = loggable(line);

		g_message("web portal: %s ran %s", who != NULL ? who : "(anonymous)", shown);
	}
	craft_server_queue_portal_command(self->server, line, command_done, c);
}

/* ── routes: pages ───────────────────────────────────────────────────── */

static HtmxResponse *
route_index(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autoptr(GHashTable) vars = vars_new();
	g_autofree gchar *content = NULL;
	gboolean admin;

	(void)params;
	visitor_get(self, request, &v);
	if (self->auth && v.session == NULL && craft_portal_accounts_count(self->accounts) == 0)
		return respond_redirect(request, "/setup");
	if (v.role < CRAFT_PORTAL_ROLE_VIEWER)
		return respond_denied(self, request, &v);
	admin = v.role >= CRAFT_PORTAL_ROLE_ADMIN;

	g_hash_table_insert(vars, (gpointer)"status", status_html(self, admin));
	g_hash_table_insert(vars, (gpointer)"players", players_html(self, admin));
	g_hash_table_insert(vars, (gpointer)"chat", self->chat_enabled ? chat_history_html(self) : g_strdup(""));
	if (!self->chat_enabled)
		g_hash_table_insert(vars, (gpointer)"chat_form", g_strdup("<p class=\"muted\">Chat is off on this portal.</p>"));
	else if (v.role < CRAFT_PORTAL_ROLE_PLAYER)
		g_hash_table_insert(vars, (gpointer)"chat_form", g_strdup(self->auth ? "<p class=\"muted\"><a href=\"/login\">Sign "
		                                                                    "in</a> to chat.</p>" : ""));
	else if (v.session == NULL && v.name == NULL)
		g_hash_table_insert(vars, (gpointer)"chat_form", g_strdup(
			"<form class=\"chat-form\" hx-post=\"/chat\" hx-swap=\"none\">"
			"<input name=\"name\" maxlength=\"16\" placeholder=\"Your name\" required pattern=\"[A-Za-z0-9_]{3,16}\">"
			"<input name=\"text\" maxlength=\"256\" autocomplete=\"off\" placeholder=\"Say something\" required>"
			"<button type=\"submit\">Send</button></form>"));
	else
		g_hash_table_insert(vars, (gpointer)"chat_form", g_strdup(
			"<form class=\"chat-form\" hx-post=\"/chat\" hx-swap=\"none\">"
			"<input name=\"text\" maxlength=\"256\" autocomplete=\"off\" placeholder=\"Say something\" required>"
			"<button type=\"submit\">Send</button></form>"));
	if (self->map != NULL)
	{
		g_autoptr(GHashTable) mv = vars_new();

		g_hash_table_insert(mv, (gpointer)"map_config", map_config_json(self, admin));
		g_hash_table_insert(vars, (gpointer)"map", render(self, "map.html", mv));
	}
	else
	{
		g_hash_table_insert(vars, (gpointer)"map", g_strdup("<p class=\"muted\">The map is off on this server.</p>"));
	}
	content = render(self, "index.html", vars);
	return page(self, &v, "map", NULL, content);
}

static HtmxResponse *
login_page(
	CraftPortal *self,
	const gchar *error,
	const gchar *name
){
	g_autoptr(GHashTable) vars = vars_new();
	g_autofree gchar *content = NULL;
	Visitor v;

	memset(&v, 0, sizeof v);
	g_hash_table_insert(vars, (gpointer)"error", error != NULL ? account_message(error, FALSE) : g_strdup(""));
	g_hash_table_insert(vars, (gpointer)"name", g_strdup(name != NULL ? name : ""));
	content = render(self, "login.html", vars);
	return page(self, &v, "login", "Sign in", content);
}

static HtmxResponse *
setup_page(
	CraftPortal *self,
	const gchar *error
){
	g_autoptr(GHashTable) vars = vars_new();
	g_autofree gchar *content = NULL;
	Visitor v;

	memset(&v, 0, sizeof v);
	g_hash_table_insert(vars, (gpointer)"error", error != NULL ? account_message(error, FALSE) : g_strdup(""));
	content = render(self, "setup.html", vars);
	return page(self, &v, "setup", "Set up the portal", content);
}

static HtmxResponse *
route_login_get(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;

	(void)params;
	visitor_get(self, request, &v);
	if (!self->auth || v.session != NULL)
		return respond_redirect(request, "/");
	if (craft_portal_accounts_count(self->accounts) == 0)
		return respond_redirect(request, "/setup");
	return login_page(self, NULL, NULL);
}

static HtmxResponse *
route_login_post(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autofree gchar *client = client_address(self, request);
	HtmxResponse *denied = NULL;
	const gchar *name = htmx_request_get_form_value(request, "name");
	const gchar *secret = htmx_request_get_form_value(request, "secret");
	const gchar *kind = htmx_request_get_form_value(request, "kind");
	Work *w;

	(void)params;
	visitor_get(self, request, &v);
	if (!self->auth)
		return respond_redirect(request, "/");
	if (!post_allowed(self, request, &v, &denied))
		return denied;
	if (!htmx_rate_limiter_allow(self->login_limiter, client))
	{
		HtmxResponse *r = login_page(self, "Too many attempts: wait a minute and try again.", name);

		htmx_response_set_status(r, 429);
		return r;
	}
	if (g_strcmp0(kind, "code") == 0)
	{
		g_autofree gchar *who = NULL;
		CraftPortalRole role = craft_portal_accounts_redeem_code(self->accounts, name, secret, &who);
		PortalSession *s;
		g_autofree gchar *cookie = NULL;
		HtmxResponse *r;

		if (role == CRAFT_PORTAL_ROLE_NONE)
		{
			g_autofree gchar *shown = log_safe(name, LOG_NAME_MAX);

			g_message("web portal: failed code sign-in for \"%s\" from %s", shown, client);
			r = login_page(self, "That code is not right, or it expired (codes last ten minutes).", name);
			htmx_response_set_status(r, 401);
			return r;
		}
		s = session_create(self, who, role, TRUE);
		cookie = make_cookie(self, SESSION_COOKIE, s->id, self->session_us / G_USEC_PER_SEC, TRUE);
		g_message("web portal: %s signed in with a code from %s (%s)", s->name, client, craft_portal_role_to_string(role));
		r = respond_redirect(NULL, "/");
		htmx_response_append_header(r, "Set-Cookie", cookie);
		return r;
	}
	w = g_new0(Work, 1);
	w->kind = WORK_LOGIN;
	w->name = g_strdup(name);
	w->secret = g_strdup(secret);
	return work_start(self, w);
}

static HtmxResponse *
route_logout(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	HtmxResponse *denied = NULL;
	g_autofree gchar *cookie = NULL;
	HtmxResponse *r;

	(void)params;
	visitor_get(self, request, &v);
	if (!post_allowed(self, request, &v, &denied))
		return denied;
	if (v.session != NULL)
	{
		g_hash_table_remove(self->sessions, v.session->id);
		/* its live streams end with it, not at the next keepalive */
		streams_revalidate(self);
	}
	cookie = make_cookie(self, SESSION_COOKIE, "", 0, TRUE);
	r = respond_redirect(request, "/login");
	htmx_response_append_header(r, "Set-Cookie", cookie);
	return r;
}

static HtmxResponse *
route_setup_get(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;

	(void)params;
	if (!self->auth || craft_portal_accounts_count(self->accounts) > 0)
		return respond_redirect(request, "/");
	return setup_page(self, NULL);
}

static HtmxResponse *
route_setup_post(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autofree gchar *client = client_address(self, request);
	HtmxResponse *denied = NULL;
	const gchar *password = htmx_request_get_form_value(request, "password");
	const gchar *again = htmx_request_get_form_value(request, "password2");
	Work *w;

	(void)params;
	visitor_get(self, request, &v);
	if (!self->auth || craft_portal_accounts_count(self->accounts) > 0)
		return respond_redirect(request, "/");
	if (!post_allowed(self, request, &v, &denied))
		return denied;
	if (!htmx_rate_limiter_allow(self->login_limiter, client))
		return setup_page(self, "Too many attempts: wait a minute and try again.");
	if (g_strcmp0(password, again) != 0)
		return setup_page(self, "The two passwords differ.");
	w = g_new0(Work, 1);
	w->kind = WORK_SETUP;
	w->name = g_strdup(htmx_request_get_form_value(request, "name"));
	w->secret = g_strdup(password);
	w->secret2 = g_strdup(htmx_request_get_form_value(request, "code"));
	return work_start(self, w);
}

static HtmxResponse *
route_account_get(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autoptr(GHashTable) vars = vars_new();
	g_autofree gchar *content = NULL;
	gboolean has_account;

	(void)params;
	visitor_get(self, request, &v);
	if (v.session == NULL)
		return respond_denied(self, request, &v);
	has_account = craft_portal_accounts_get_role(self->accounts, v.name) != CRAFT_PORTAL_ROLE_NONE;
	g_hash_table_insert(vars, (gpointer)"name", g_strdup(v.name));
	g_hash_table_insert(vars, (gpointer)"role", g_strdup(craft_portal_role_to_string(v.role)));
	g_hash_table_insert(vars, (gpointer)"current", g_strdup(has_account
		? "<label>Current password <input type=\"password\" name=\"current\" autocomplete=\"current-password\" required></label>"
		: "<p class=\"muted\">You signed in with a code and have no password yet: set one to sign in without a code.</p>"));
	content = render(self, "account.html", vars);
	return page(self, &v, "account", "Your account", content);
}

static HtmxResponse *
route_account_post(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	HtmxResponse *denied = NULL;
	const gchar *password = htmx_request_get_form_value(request, "password");
	const gchar *again = htmx_request_get_form_value(request, "password2");
	Work *w;

	(void)params;
	visitor_get(self, request, &v);
	if (v.session == NULL)
		return respond_denied(self, request, &v);
	if (!post_allowed(self, request, &v, &denied))
		return denied;
	if (g_strcmp0(password, again) != 0)
	{
		g_autofree gchar *html = account_message("The two new passwords differ.", FALSE);

		return respond_html(html);
	}
	w = g_new0(Work, 1);
	w->kind = WORK_OWN_PASSWORD;
	w->name = g_strdup(v.name);
	w->role = v.role;
	w->has_account = craft_portal_accounts_get_role(self->accounts, v.name) != CRAFT_PORTAL_ROLE_NONE;
	w->secret = g_strdup(password);
	w->secret2 = g_strdup(htmx_request_get_form_value(request, "current"));
	w->keep_id = g_strdup(v.session->id);
	return work_start(self, w);
}

/* ── routes: live data ───────────────────────────────────────────────── */

static HtmxResponse *
route_events(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	Stream *st;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_VIEWER)
		return respond_text(403, "text/plain; charset=utf-8", "Sign in first.\n");
	if (self->shut || self->streams->len >= MAX_STREAMS)
		return respond_text(503, "text/plain; charset=utf-8", "Too many open pages; try again later.\n");
	st = g_new0(Stream, 1);
	st->portal = self;
	st->conn = htmx_sse_connection_new(htmx_request_get_message(request));
	st->role = v.role;
	/* the sign-in it belongs to, looked at again on every keepalive */
	st->session_id = (v.session != NULL) ? g_strdup(v.session->id) : NULL;
	st->msg = g_object_ref(htmx_request_get_message(request));
	st->wrote_id = g_signal_connect(st->msg, "wrote-chunk", G_CALLBACK(on_stream_wrote), st);
	st->closed_id = g_signal_connect(st->conn, "closed", G_CALLBACK(on_stream_closed), self);
	g_ptr_array_add(self->streams, st);
	htmx_sse_connection_set_retry(st->conn, 3000);
	stream_comment(st, "hello");
	return htmx_response_new_streaming();
}

static HtmxResponse *
route_api_players(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autofree gchar *json = NULL;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_VIEWER)
		return respond_text(403, "text/plain; charset=utf-8", "Sign in first.\n");
	json = players_json(self, v.role >= CRAFT_PORTAL_ROLE_ADMIN);
	return respond_text(200, "application/json", json);
}

/*
 * route_api_party:
 *
 * The visitor's own party (0.72), for the map: its members online and its
 * markers.
 */
static HtmxResponse *
route_api_party(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autofree gchar *json = NULL;
	GPtrArray *places = (self->snapshot != NULL) ? self->snapshot->places : NULL;
	guint party = 0;
	guint i;

	(void)params;
	visitor_get(self, request, &v);
	/* Fix: CWE-639 - with auth off v.name is a cookie anyone can set: only a signed-in session sees where a party is */
	if (v.role < CRAFT_PORTAL_ROLE_PLAYER || v.name == NULL || v.session == NULL)
		return respond_text(403, "text/plain; charset=utf-8", "Sign in first.\n");
	for (i = 0; places != NULL && i < places->len && party == 0; i++)
	{
		CraftPortalPlace *p = g_ptr_array_index(places, i);

		if (p->member != NULL && g_ascii_strcasecmp(p->member, v.name) == 0)
			party = p->party;
	}
	json_builder_begin_array(b);
	for (i = 0; party != 0 && i < places->len; i++)
	{
		CraftPortalPlace *p = g_ptr_array_index(places, i);

		if (p->party != party || !p->here)
			continue;
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "name");
		json_builder_add_string_value(b, p->member != NULL ? p->member : p->label);
		json_builder_set_member_name(b, "marker");
		json_builder_add_boolean_value(b, p->member == NULL);
		json_builder_set_member_name(b, "x");
		json_builder_add_double_value(b, p->pos[0]);
		json_builder_set_member_name(b, "y");
		json_builder_add_double_value(b, p->pos[1]);
		json_builder_set_member_name(b, "z");
		json_builder_add_double_value(b, p->pos[2]);
		json_builder_end_object(b);
	}
	json_builder_end_array(b);
	json = builder_to_text(b);
	return respond_text(200, "application/json", json);
}

static HtmxResponse *
route_api_map(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autofree gchar *json = NULL;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_VIEWER)
		return respond_text(403, "text/plain; charset=utf-8", "Sign in first.\n");
	if (self->map == NULL)
		return respond_text(404, "text/plain; charset=utf-8", "The map is off.\n");
	json = map_config_json(self, v.role >= CRAFT_PORTAL_ROLE_ADMIN);
	return respond_text(200, "application/json", json);
}

static HtmxResponse *
route_chat_get(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autofree gchar *html = NULL;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_VIEWER)
		return respond_denied(self, request, &v);
	html = self->chat_enabled ? chat_history_html(self) : g_strdup("");
	return respond_html(html);
}

/* @text without control characters, trimmed; NULL when nothing is left */
static gchar *
clean_line(
	const gchar *text,
	glong        max_chars
){
	GString *out;
	const gchar *p;

	if (text == NULL || !g_utf8_validate(text, -1, NULL))
		return NULL;
	out = g_string_new(NULL);
	for (p = text; *p != '\0' && (glong)g_utf8_strlen(out->str, -1) < max_chars; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_iscntrl(c))
			c = ' ';
		g_string_append_unichar(out, c);
	}
	g_strstrip(out->str);
	if (out->str[0] == '\0')
	{
		g_string_free(out, TRUE);
		return NULL;
	}
	return g_string_free(out, FALSE);
}

static HtmxResponse *
route_chat_post(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	HtmxResponse *denied = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *client = client_address(self, request);
	const gchar *name;
	HtmxResponse *r;

	(void)params;
	visitor_get(self, request, &v);
	if (!self->chat_enabled || v.role < CRAFT_PORTAL_ROLE_PLAYER)
		return respond_denied(self, request, &v);
	if (!post_allowed(self, request, &v, &denied))
		return denied;
	name = v.name;
	if (name == NULL)
		name = htmx_request_get_form_value(request, "name");
	if (!craft_portal_account_name_valid(name))
		return respond_text(400, "text/plain; charset=utf-8", "Pick a name: 3 to 16 letters, digits or underscores.\n");
	text = clean_line(htmx_request_get_form_value(request, "text"), CHAT_MAX);
	if (text == NULL)
		return respond_empty(204);
	if (!htmx_rate_limiter_allow(self->chat_limiter, v.session != NULL ? v.session->name : client))
		return respond_text(429, "text/plain; charset=utf-8", "Slow down.\n");
	/* a line starting with / is not a command from here: it is chat */
	craft_server_queue_portal_chat(self->server, name, text);
	r = respond_empty(204);
	if (v.session == NULL && v.name == NULL)
	{
		/* a guest's name is remembered for the next line */
		g_autofree gchar *cookie = make_cookie(self, NAME_COOKIE, name, 60 * 60 * 24 * 365, TRUE);

		htmx_response_append_header(r, "Set-Cookie", cookie);
	}
	return r;
}

/* ── routes: the map ─────────────────────────────────────────────────── */

typedef struct
{
	CraftPortal  *portal;    /* (owned) */
	HtmxResponse *deferred;  /* (owned) */
} TileWait;

static void
tile_wait_free(
	gpointer data
){
	TileWait *t = data;

	g_object_unref(t->portal);
	g_object_unref(t->deferred);
	g_free(t);
}

static HtmxResponse *
respond_png(
	GBytes *png
){
	HtmxResponse *r = htmx_response_new();

	htmx_response_set_bytes(r, png);
	htmx_response_set_content_type(r, "image/png");
	htmx_response_add_header(r, "Cache-Control", "private, max-age=30");
	return r;
}

/* on the network thread */
static void
tile_ready(
	GBytes   *png,
	gpointer  user_data
){
	TileWait *t = user_data;
	g_autoptr(HtmxResponse) answer = NULL;

	if (t->portal->shut)
		return;
	answer = (png != NULL) ? respond_png(png)
	                       : respond_text(503, "text/plain; charset=utf-8", "The map could not draw this tile.\n");
	pending_complete(t->portal, t->deferred, answer);
}

static gboolean
parse_int(
	const gchar *text,
	gint        *out
){
	gint64 v;
	gchar *end;

	if (text == NULL || text[0] == '\0')
		return FALSE;
	v = g_ascii_strtoll(text, &end, 10);
	if (end == text || (*end != '\0' && g_strcmp0(end, ".png") != 0) || v < G_MININT32 || v > G_MAXINT32)
		return FALSE;
	*out = (gint)v;
	return TRUE;
}

static HtmxResponse *
route_tile(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autoptr(GBytes) png = NULL;
	HtmxResponse *deferred;
	TileWait *t;
	gint zoom;
	gint tx;
	gint tz;

	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_VIEWER || self->map == NULL)
		return respond_text(403, "text/plain; charset=utf-8", "Sign in first.\n");
	if (params == NULL || !parse_int(g_hash_table_lookup(params, "z"), &zoom) ||
	    !parse_int(g_hash_table_lookup(params, "x"), &tx) || !parse_int(g_hash_table_lookup(params, "y"), &tz) ||
	    !craft_map_tile_in_limit(self->map, zoom, tx, tz))
		return respond_text(404, "text/plain; charset=utf-8", "No such tile.\n");
	png = craft_map_lookup_tile(self->map, zoom, tx, tz);
	if (png != NULL)
		return respond_png(png);
	if (self->shut)
		return respond_text(503, "text/plain; charset=utf-8", "The server is stopping.\n");
	deferred = htmx_response_new_deferred();
	pending_add(self, deferred);
	t = g_new0(TileWait, 1);
	t->portal = g_object_ref(self);
	t->deferred = g_object_ref(deferred);
	craft_map_request_tile(self->map, zoom, tx, tz, net_context(self), tile_ready, t, tile_wait_free);
	return deferred;
}

/* ── routes: administration ──────────────────────────────────────────── */

static HtmxResponse *
route_admin(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autoptr(GHashTable) vars = vars_new();
	g_autofree gchar *content = NULL;
	CraftPortalSnapshot *s = self->snapshot;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_ADMIN)
		return respond_denied(self, request, &v);
	g_hash_table_insert(vars, (gpointer)"accounts", accounts_html(self, &v, NULL));
	g_hash_table_insert(vars, (gpointer)"claims", admin_claims_html(self, NULL));
	g_hash_table_insert(vars, (gpointer)"status", status_html(self, TRUE));
	g_hash_table_insert(vars, (gpointer)"world", g_strdup(s != NULL && s->world_name != NULL ? s->world_name : ""));
	g_hash_table_insert(vars, (gpointer)"generator", g_strdup(s != NULL && s->generator != NULL ? s->generator : ""));
	g_hash_table_insert(vars, (gpointer)"seed", g_strdup_printf("%u", s != NULL ? s->seed : 0));
	g_hash_table_insert(vars, (gpointer)"border", g_strdup_printf("%d", s != NULL ? s->border : 0));
	g_hash_table_insert(vars, (gpointer)"accounts_file",
	                    g_strdup(craft_portal_accounts_get_path(self->accounts) != NULL
	                             ? craft_portal_accounts_get_path(self->accounts) : "(memory only)"));
	content = render(self, "admin.html", vars);
	return page(self, &v, "admin", "Administration", content);
}

/* /power (0.36): the loaded power networks, for players */
static HtmxResponse *
route_power(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autoptr(GHashTable) vars = vars_new();
	g_autofree gchar *content = NULL;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_PLAYER)
		return respond_denied(self, request, &v);
	g_hash_table_insert(vars, (gpointer)"totals", power_totals_html(self));
	g_hash_table_insert(vars, (gpointer)"rows", power_html(self, v.role >= CRAFT_PORTAL_ROLE_ADMIN));
	if (htmx_request_is_htmx(request))
	{
		g_autofree gchar *frag = render(self, "power-rows.html", vars);

		return respond_html(frag);
	}
	content = render(self, "power.html", vars);
	return page(self, &v, "power", "Power", content);
}

static HtmxResponse *
route_admin_command(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	HtmxResponse *denied = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *full = NULL;
	HtmxResponse *deferred;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_ADMIN)
		return respond_denied(self, request, &v);
	if (!post_allowed(self, request, &v, &denied))
		return denied;
	line = clean_line(htmx_request_get_form_value(request, "command"), COMMAND_MAX);
	if (line == NULL)
		return respond_html("<pre class=\"console-output\">(nothing to run)</pre>");
	full = (line[0] == '/') ? g_strdup(line) : g_strdup_printf("/%s", line);
	deferred = htmx_response_new_deferred();
	run_command(self, v.name, full, deferred);
	return deferred;
}

static HtmxResponse *
route_admin_kick(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	HtmxResponse *denied = NULL;
	const gchar *name = htmx_request_get_form_value(request, "name");
	g_autofree gchar *line = NULL;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_ADMIN)
		return respond_denied(self, request, &v);
	if (!post_allowed(self, request, &v, &denied))
		return denied;
	if (!craft_portal_account_name_valid(name))
		return respond_text(400, "text/plain; charset=utf-8", "No such player.\n");
	line = g_strdup_printf("/kick %s Kicked from the web portal", name);
	run_command(self, v.name, line, NULL);
	return respond_empty(204);
}

static HtmxResponse *
route_admin_account_set(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	HtmxResponse *denied = NULL;
	CraftPortalRole role = craft_portal_role_from_string(htmx_request_get_form_value(request, "role"));
	Work *w;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_ADMIN)
		return respond_denied(self, request, &v);
	if (!post_allowed(self, request, &v, &denied))
		return denied;
	if (role == CRAFT_PORTAL_ROLE_NONE)
	{
		g_autofree gchar *html = accounts_html(self, &v, "Pick a role: viewer, player or admin.");

		return respond_html(html);
	}
	w = g_new0(Work, 1);
	w->kind = WORK_ACCOUNT_SET;
	w->name = g_strdup(htmx_request_get_form_value(request, "name"));
	w->role = role;
	w->secret = g_strdup(htmx_request_get_form_value(request, "password"));
	w->keep_id = (v.session != NULL) ? g_strdup(v.session->id) : NULL;
	return work_start(self, w);
}

static HtmxResponse *
route_admin_account_role(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	HtmxResponse *denied = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *html = NULL;
	g_autofree gchar *msg = NULL;
	const gchar *name = htmx_request_get_form_value(request, "name");
	CraftPortalRole role = craft_portal_role_from_string(htmx_request_get_form_value(request, "role"));

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_ADMIN)
		return respond_denied(self, request, &v);
	if (!post_allowed(self, request, &v, &denied))
		return denied;
	if (craft_portal_accounts_set_role(self->accounts, name, role, &error))
	{
		g_autofree gchar *shown = log_safe(name, LOG_NAME_MAX);

		msg = g_strdup_printf("%s is now %s.", name, craft_portal_role_to_string(role));
		g_message("web portal: %s made %s %s", v.name != NULL ? v.name : "?", shown, craft_portal_role_to_string(role));
		/* a demoted account's open streams lose the admin feed now */
		streams_revalidate(self);
	}
	else
	{
		msg = g_strdup(error->message);
	}
	html = accounts_html(self, &v, msg);
	return respond_html(html);
}

static HtmxResponse *
route_admin_account_delete(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	HtmxResponse *denied = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *html = NULL;
	g_autofree gchar *msg = NULL;
	const gchar *name = htmx_request_get_form_value(request, "name");

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_ADMIN)
		return respond_denied(self, request, &v);
	if (!post_allowed(self, request, &v, &denied))
		return denied;
	if (craft_portal_accounts_remove(self->accounts, name, &error))
	{
		g_autofree gchar *shown = log_safe(name, LOG_NAME_MAX);

		msg = g_strdup_printf("Deleted the account %s.", name);
		g_message("web portal: %s deleted the account %s", v.name != NULL ? v.name : "?", shown);
		streams_revalidate(self);
	}
	else
	{
		msg = g_strdup(error->message);
	}
	html = accounts_html(self, &v, msg);
	return respond_html(html);
}

/* ── middleware: headers on every portal response ────────────────────── */

static void
add_security_headers(
	HtmxResponse *response
){
	htmx_response_add_header(response, "X-Content-Type-Options", "nosniff");
	htmx_response_add_header(response, "X-Frame-Options", "DENY");
	htmx_response_add_header(response, "Referrer-Policy", "same-origin");
	htmx_response_add_header(response, "Content-Security-Policy",
	                         "default-src 'self'; img-src 'self' data:; style-src 'self' 'unsafe-inline'; "
	                         "script-src 'self'; connect-src 'self'; frame-ancestors 'none'; base-uri 'self'; "
	                         "form-action 'self'");
}

static void
on_deferred_complete(
	HtmxResponse *deferred,
	HtmxResponse *response,
	gpointer      user_data
){
	(void)deferred;
	(void)user_data;
	add_security_headers(response);
}

static void
headers_middleware(
	HtmxContext        *context,
	HtmxMiddlewareNext  next,
	gpointer            next_data,
	gpointer            user_data
){
	HtmxResponse *response;

	(void)user_data;
	next(context, next_data);
	response = htmx_context_get_response(context);
	if (response == NULL || htmx_response_is_streaming(response))
		return;
	if (htmx_response_is_deferred(response))
		htmx_response_on_complete(response, on_deferred_complete, NULL, NULL);
	else
		add_security_headers(response);
}

/* ── lifetime ────────────────────────────────────────────────────────── */

static void
craft_portal_finalize(
	GObject *object
){
	CraftPortal *self = CRAFT_PORTAL(object);
	guint i;

	g_ptr_array_unref(self->streams);
	g_hash_table_unref(self->pending);
	g_hash_table_unref(self->sessions);
	g_queue_clear_full(&self->chat, chat_entry_free);
	craft_portal_snapshot_free(self->snapshot);
	for (i = 0; i < 2; i++)
	{
		g_free(self->sent_players[i]);
		g_free(self->sent_status[i]);
		g_free(self->sent_json[i]);
		g_free(self->sent_claims[i]);
	}
	g_clear_object(&self->login_limiter);
	g_clear_object(&self->chat_limiter);
	g_clear_object(&self->templates);
	g_clear_object(&self->accounts);
	g_clear_object(&self->map);
	g_clear_object(&self->web);
	g_free(self->title);
	g_mutex_clear(&self->stop_lock);
	g_cond_clear(&self->stop_cond);
	G_OBJECT_CLASS(craft_portal_parent_class)->finalize(object);
}

static void
craft_portal_class_init(
	CraftPortalClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_portal_finalize;
}

static void
craft_portal_init(
	CraftPortal *self
){
	self->sessions = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, session_free);
	self->streams = g_ptr_array_new_with_free_func(stream_free);
	self->pending = g_hash_table_new_full(g_direct_hash, g_direct_equal, g_object_unref, NULL);
	g_queue_init(&self->chat);
	g_mutex_init(&self->stop_lock);
	g_cond_init(&self->stop_cond);
}



/* ── progression (0.44) ──────────────────────────────────────────────── */

static gint
leader_cmp(
	gconstpointer a,
	gconstpointer b
){
	const gchar *la = *(const gchar *const *)a;
	const gchar *lb = *(const gchar *const *)b;
	g_auto(GStrv) fa = g_strsplit(la, "\t", 7);
	g_auto(GStrv) fb = g_strsplit(lb, "\t", 7);
	guint64 ra = (g_strv_length(fa) == 7) ? g_ascii_strtoull(fa[5], NULL, 10) : 0;
	guint64 rb = (g_strv_length(fb) == 7) ? g_ascii_strtoull(fb[5], NULL, 10) : 0;
	guint64 ma = (g_strv_length(fa) == 7) ? g_ascii_strtoull(fa[1], NULL, 10) : 0;
	guint64 mb = (g_strv_length(fb) == 7) ? g_ascii_strtoull(fb[1], NULL, 10) : 0;

	if (ra != rb)
		return (ra > rb) ? -1 : 1;
	return (ma > mb) ? -1 : (ma < mb) ? 1 : 0;
}

/* the progress page: the orbit record, the mode, the leaderboard */
static gchar *
progress_html(
	CraftPortal *self
){
	g_autoptr(GPtrArray) rows = craft_progression_leaderboard(self->server);
	guint64 when = 0;
	g_autofree gchar *first = craft_progression_record(self->server, &when);
	CraftProgressionMode mode = craft_progression_get_mode(self->server);
	static const gchar *const modes[] = { "off: everything can be made", "each player researches alone",
	                                      "teams share their research" };
	GString *out = g_string_new(NULL);
	guint i;

	g_string_append(out, "<section class=\"card\"><h2>The world</h2>");
	if (first != NULL)
	{
		g_autofree gchar *who = esc(first);

		g_string_append_printf(out, "<p class=\"record\">The first satellite reached orbit on day %" G_GUINT64_FORMAT
		                       ", launched by <strong>%s</strong>. Satellites in orbit: %u.</p>",
		                       when / 24000 + 1, who, craft_progression_satellites(self->server));
	}
	else
		g_string_append(out, "<p class=\"muted\">No satellite has reached orbit yet.</p>");
	/* 0.80 */
	{
		guint64 landed = 0;
		g_autofree gchar *settler = craft_progression_mars_record(self->server, &landed);

		if (settler != NULL)
		{
			g_autofree gchar *name = g_markup_escape_text(settler, -1);

			g_string_append_printf(out, "<p class=\"record\">Mars base: the first was built by <strong>%s</strong> on day %" G_GUINT64_FORMAT
			                       ".</p>", name, landed / 24000 + 1);
		}
	}
	g_string_append_printf(out, "<p>Progression: %s (%u nodes in the tech tree).</p></section>",
	                       modes[CLAMP((gint)mode, 0, 2)],
	                       self->server->research != NULL ? craft_research_table_get_count(self->server->research) : 0);
	g_ptr_array_sort(rows, leader_cmp);
	g_string_append(out, "<section class=\"card wide\"><h2>Leaderboard</h2><table class=\"table\"><tr><th>#</th><th>Player</th>"
	                     "<th>Researched</th><th>Mined</th><th>Placed</th><th>Crafted</th><th>Kills</th><th>Launches</th></tr>");
	for (i = 0; i < rows->len && i < 100; i++)
	{
		g_auto(GStrv) f = g_strsplit(g_ptr_array_index(rows, i), "\t", 7);
		g_autofree gchar *name = NULL;

		if (g_strv_length(f) != 7)
			continue;
		name = esc(f[0]);
		g_string_append_printf(out, "<tr><td>%u</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td></tr>",
		                       i + 1, name, f[5], f[1], f[2], f[4], f[3], f[6]);
	}
	g_string_append(out, "</table>");
	if (rows->len == 0)
		g_string_append(out, "<p class=\"muted\">Nobody has done anything yet.</p>");
	g_string_append(out, "</section>");
	return g_string_free(out, FALSE);
}

static HtmxResponse *
route_progress(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autofree gchar *content = NULL;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_VIEWER)
		return respond_denied(self, request, &v);
	{
		g_autofree gchar *body = progress_html(self);

		content = g_strdup_printf("<div class=\"admin\">%s</div>", body);
	}
	return page(self, &v, "progress", "Progress", content);
}

/* ── the air (0.47) ──────────────────────────────────────────────────── */

/* the Air page: the dirtiest places now and who has put the most in the air */
static gchar *
pollution_html(
	CraftPortal *self
){
	g_autoptr(GPtrArray) owners = NULL;
	g_autoptr(GPtrArray) cols = craft_pollution_report(self->server, &owners);
	GString *out = g_string_new(NULL);
	gdouble haze;
	gdouble acid;
	gdouble bad;
	guint i;

	craft_pollution_thresholds(self->server, &haze, &acid, &bad);
	g_string_append_printf(out, "<section class=\"recipes\"><h2>The air</h2>"
	                       "<p>Levels are per 32 &times; 32 column: smog from <strong>%.0f</strong>, acid rain from "
	                       "<strong>%.0f</strong>, bad air from <strong>%.0f</strong>.</p>", haze, acid, bad);
	g_string_append(out, "<h3>Dirtiest places</h3>");
	if (cols->len == 0)
		g_string_append(out, "<p>The air is clean everywhere.</p>");
	else
	{
		g_string_append(out, "<table class=\"table\"><tr><th>Around (x z)</th><th>Level</th><th>What it does</th></tr>");
		for (i = 0; i < cols->len && i < 20; i++)
		{
			g_auto(GStrv) f = g_strsplit(g_ptr_array_index(cols, i), " ", 3);
			gdouble level = (g_strv_length(f) == 3) ? g_ascii_strtod(f[2], NULL) : 0.0;

			if (g_strv_length(f) != 3)
				continue;
			g_string_append_printf(out, "<tr><td>%s %s</td><td>%.0f</td><td>%s</td></tr>", f[0], f[1], level,
			                       level >= bad ? "bad air" : level >= acid ? "acid rain" : level >= haze ? "smog" : "");
		}
		g_string_append(out, "</table>");
	}
	g_string_append(out, "<h3>Who puts the most in the air</h3>");
	if (owners->len == 0)
		g_string_append(out, "<p>Nobody yet.</p>");
	else
	{
		g_string_append(out, "<table class=\"table\"><tr><th>#</th><th>Player</th><th>Units in all</th></tr>");
		for (i = 0; i < owners->len && i < 20; i++)
		{
			g_auto(GStrv) f = g_strsplit(g_ptr_array_index(owners, i), "\t", 2);
			g_autofree gchar *name = NULL;

			if (g_strv_length(f) != 2)
				continue;
			name = esc(f[0]);
			g_string_append_printf(out, "<tr><td>%u</td><td>%s</td><td>%s</td></tr>", i + 1, name, f[1]);
		}
		g_string_append(out, "</table>");
	}
	g_string_append(out, "</section>");
	return g_string_free(out, FALSE);
}

static HtmxResponse *
route_pollution(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autofree gchar *body = NULL;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_VIEWER)
		return respond_denied(self, request, &v);
	body = pollution_html(self);
	return page(self, &v, "pollution", "Air", body);
}

/* ── the economy (0.50) ──────────────────────────────────────────────── */

/* a search word: letters, digits and _ only, at most 32 (anything else: none) */
static const gchar *
market_query(
	const gchar *q
){
	const gchar *c;

	if (q == NULL || strlen(q) > 32)
		return NULL;
	for (c = q; *c != '\0'; c++)
		if (!g_ascii_isalnum(*c) && *c != '_')
			return NULL;
	return q;
}

static HtmxResponse *
route_market(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	const gchar *q;
	g_autofree gchar *rows = NULL;
	g_autofree gchar *qe = NULL;
	g_autofree gchar *body = NULL;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_VIEWER)
		return respond_denied(self, request, &v);
	q = market_query(htmx_request_get_query_param(request, "q"));
	rows = craft_economy_market_html(self->server, q);
	qe = g_markup_escape_text(q != NULL ? q : "", -1);
	body = g_strdup_printf("<section class=\"card\"><h1>Market</h1>\n"
	                       "<form method=\"get\" action=\"/market\"><input name=\"q\" value=\"%s\" placeholder=\"item\">"
	                       "<button>Search</button></form>\n%s</section>", qe, rows);
	return page(self, &v, "market", "Market", body);
}

/* the job board and what is to rent (0.78): seen by whoever sees the market */
static HtmxResponse *
route_jobs(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autofree gchar *jobs = NULL;
	g_autofree gchar *rent = NULL;
	g_autofree gchar *lets = NULL;
	g_autofree gchar *body = NULL;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_VIEWER)
		return respond_denied(self, request, &v);
	/* each under its own lock; everything in them escaped there */
	jobs = craft_jobs_html(self->server);
	rent = craft_rent_html(self->server);
	lets = craft_let_html(self->server);
	body = g_strdup_printf("<section class=\"card\"><h1>Jobs</h1>\n%s</section>"
	                       "<section class=\"card\"><h1>To rent</h1>\n%s</section>"
	                       "<section class=\"card\"><h1>Compute to lease</h1>\n%s</section>", jobs, rent, lets);
	return page(self, &v, "jobs", "Jobs and rent", body);
}

/* one's own machines, routers and gateways (0.84); an admin sees everyone's */
static HtmxResponse *
route_network(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autofree gchar *mine = NULL;
	g_autofree gchar *body = NULL;

	(void)params;
	visitor_get(self, request, &v);
	/* as the wallet: a name in a cookie is no proof of who one is */
	if (v.role < CRAFT_PORTAL_ROLE_PLAYER || v.name == NULL || (v.session == NULL && v.role < CRAFT_PORTAL_ROLE_ADMIN))
		return respond_denied(self, request, &v);
	mine = craft_internet_html(self->server, v.name, v.role >= CRAFT_PORTAL_ROLE_ADMIN);
	body = g_strdup_printf("<section class=\"card\"><h1>Network</h1>\n%s</section>", mine);
	return page(self, &v, "network", "Network", body);
}

static HtmxResponse *
route_wallet(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autofree gchar *mine = NULL;
	g_autofree gchar *all = NULL;
	g_autofree gchar *body = NULL;

	(void)params;
	visitor_get(self, request, &v);
	/* Fix: CWE-639 - with auth off v.name is a client cookie anyone can set: only a signed-in session (or an admin) may read a ledger */
	if (v.role < CRAFT_PORTAL_ROLE_PLAYER || v.name == NULL || (v.session == NULL && v.role < CRAFT_PORTAL_ROLE_ADMIN))
		return respond_denied(self, request, &v);
	mine = craft_economy_account_html(self->server, v.name);
	/* an admin sees every account and the whole ledger too */
	if (v.role >= CRAFT_PORTAL_ROLE_ADMIN)
		all = craft_economy_account_html(self->server, NULL);
	body = g_strdup_printf("<section class=\"card\"><h1>Wallet</h1>\n%s</section>%s%s%s", mine,
	                       all != NULL ? "<section class=\"card\"><h1>Every account</h1>\n" : "", all != NULL ? all : "",
	                       all != NULL ? "</section>" : "");
	return page(self, &v, "wallet", "Wallet", body);
}

/* ── trains (0.48) ───────────────────────────────────────────────────── */

static HtmxResponse *
route_trains(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autofree gchar *rows = NULL;
	g_autofree gchar *body = NULL;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_VIEWER)
		return respond_denied(self, request, &v);
	/* the railway's own lock; everything in it escaped there */
	rows = craft_railway_portal_html(self->server);
	body = g_strdup_printf("<section class=\"card\"><h1>Trains</h1>\n%s</section>", rows);
	return page(self, &v, "trains", "Trains", body);
}

/* ── the recipe book (0.45) ───────────────────────────────────────────── */

#define RECIPES_LIST_MAX (300)

/* a name from a query string: item names only (letters, digits, _ and a
 * leading # for a tag), else NULL */
static const gchar *
recipe_name_param(
	const gchar *s
){
	const gchar *p;

	if (s == NULL || s[0] == '\0' || strlen(s) > 64)
		return NULL;
	for (p = s; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '_' && !(*p == '#' && p == s))
			return NULL;
	return s;
}

/* "<a>2 x Iron ingot</a>, ..." for parts, each a link to its page */
static void
append_parts(
	GString   *out,
	GPtrArray *parts
){
	guint i;

	for (i = 0; i < parts->len; i++)
	{
		const CraftRecipePart *p = g_ptr_array_index(parts, i);
		g_autofree gchar *label = craft_recipe_humanize(p->name);
		g_autofree gchar *l = esc(label);
		g_autofree gchar *href = g_uri_escape_string(p->name, NULL, TRUE);

		g_string_append_printf(out, "%s%u &times; <a href=\"/recipes?item=%s\">%s</a>", i > 0 ? ", " : "", p->count, href, l);
	}
}

/* one recipe as a table row */
static void
append_recipe_row(
	GString                *out,
	const CraftRecipeEntry *e
){
	g_autofree gchar *station = esc(e->station_label);
	g_autofree gchar *note = esc(e->note);
	g_autofree gchar *tool = NULL;
	g_autofree gchar *time = e->seconds > 0.0 ? g_strdup_printf("%.1f s", e->seconds) : g_strdup("");

	g_string_append_printf(out, "<tr><td>%s</td><td>", station);
	append_parts(out, e->inputs);
	if (e->tool[0] != '\0')
	{
		g_autofree gchar *t = craft_recipe_humanize(e->tool);

		tool = esc(t);
		g_string_append_printf(out, "%s<em>tool:</em> %s", e->inputs->len > 0 ? "; " : "", tool);
	}
	g_string_append(out, "</td><td>");
	append_parts(out, e->outputs);
	g_string_append_printf(out, "</td><td>%s</td><td>%s</td></tr>", time, note);
}

static gint
name_cmp(
	gconstpointer a,
	gconstpointer b
){
	return g_strcmp0(*(const gchar *const *)a, *(const gchar *const *)b);
}

/* the Recipes page: a search over every name the index knows, and an
 * item's recipes, uses and a crafting plan for one of it */
static gchar *
recipes_html(
	CraftPortal *self,
	const gchar *query,
	const gchar *item
){
	CraftRecipeIndex *idx = craft_server_get_recipe_index(self->server);
	GString *out = g_string_new(NULL);
	g_autofree gchar *q = esc(query != NULL ? query : "");
	g_autoptr(GHashTable) names = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GPtrArray) sorted = g_ptr_array_new();
	GHashTableIter it;
	gpointer key;
	guint i;
	guint k;
	guint shown = 0;

	if (idx == NULL)
	{
		g_string_append(out, "<p>This server has no recipe index.</p>");
		return g_string_free(out, FALSE);
	}
	g_string_append_printf(out, "<form class=\"form row\" action=\"/recipes\" method=\"get\">"
	                       "<input name=\"q\" value=\"%s\" placeholder=\"search every item (9mm, steel, fuel...)\" maxlength=\"48\">"
	                       "<button type=\"submit\">Search</button></form>", q);

	/* the item, when one is asked for */
	if (item != NULL)
	{
		g_autofree gchar *label = craft_recipe_humanize(item);
		g_autofree gchar *l = esc(label);
		GPtrArray *making = craft_recipe_index_making(idx, item);
		GPtrArray *using = craft_recipe_index_using(idx, item);
		const gchar *node = NULL;

		g_string_append_printf(out, "<h2>%s</h2>", l);
		if (craft_recipe_index_locked_by(idx, item, NULL, &node))
		{
			g_autofree gchar *n = esc(node);

			g_string_append_printf(out, "<p class=\"record\">Unlocked by research: <strong>%s</strong></p>", n);
		}
		g_string_append_printf(out, "<h3>How to make it (%u)</h3>", making != NULL ? making->len : 0);
		if (making != NULL)
		{
			g_string_append(out, "<table class=\"table\"><tr><th>At</th><th>Takes</th><th>Makes</th><th>Time</th><th>Note</th></tr>");
			for (i = 0; i < making->len; i++)
				append_recipe_row(out, g_ptr_array_index(making, i));
			g_string_append(out, "</table>");
		}
		/* a plan for one, from nothing */
		{
			g_autoptr(CraftRecipePlan) plan = craft_recipe_index_plan(idx, item, 1, NULL, NULL, NULL);

			if (plan->steps->len > 0)
			{
				g_string_append(out, "<h3>To make one from scratch</h3><p><strong>Gather:</strong> ");
				for (k = 0; k < plan->raw->len; k++)
				{
					const CraftRecipePlanRaw *r = g_ptr_array_index(plan->raw, k);
					g_autofree gchar *rl = craft_recipe_humanize(r->name);
					g_autofree gchar *rle = esc(rl);
					g_autofree gchar *href = g_uri_escape_string(r->name, NULL, TRUE);

					g_string_append_printf(out, "%s%u &times; <a href=\"/recipes?item=%s\">%s</a>", k > 0 ? ", " : "", r->need, href, rle);
				}
				g_string_append(out, "</p><ol>");
				for (k = 0; k < plan->steps->len; k++)
				{
					const CraftRecipePlanStep *s = g_ptr_array_index(plan->steps, k);
					g_autofree gchar *sl = craft_recipe_humanize(s->name);
					g_autofree gchar *sle = esc(sl);
					g_autofree gchar *st = esc(s->entry->station_label);

					g_string_append_printf(out, "<li>%u &times; %s at %s</li>", s->makes, sle, st);
				}
				g_string_append(out, "</ol>");
			}
		}
		g_string_append_printf(out, "<h3>Used in (%u)</h3>", using != NULL ? using->len : 0);
		if (using != NULL)
		{
			g_string_append(out, "<table class=\"table\"><tr><th>At</th><th>Takes</th><th>Makes</th><th>Time</th><th>Note</th></tr>");
			for (i = 0; i < using->len && i < RECIPES_LIST_MAX; i++)
				append_recipe_row(out, g_ptr_array_index(using, i));
			g_string_append(out, "</table>");
		}
	}

	/* the matching names */
	for (i = 0; i < craft_recipe_index_get_count(idx); i++)
	{
		const CraftRecipeEntry *e = craft_recipe_index_get(idx, i);

		for (k = 0; k < e->outputs->len; k++)
			g_hash_table_add(names, ((CraftRecipePart *)g_ptr_array_index(e->outputs, k))->name);
	}
	g_hash_table_iter_init(&it, names);
	while (g_hash_table_iter_next(&it, &key, NULL))
	{
		g_autofree gchar *label = craft_recipe_humanize(key);

		if (craft_recipe_search_score(query, key, label) > (query != NULL && query[0] != '\0' ? 0 : -1))
			g_ptr_array_add(sorted, key);
	}
	g_ptr_array_sort(sorted, name_cmp);
	if (item == NULL || (query != NULL && query[0] != '\0'))
	{
		g_string_append_printf(out, "<h3>%u items</h3><p class=\"names\">", sorted->len);
		for (i = 0; i < sorted->len && shown < RECIPES_LIST_MAX; i++, shown++)
		{
			const gchar *n = g_ptr_array_index(sorted, i);
			g_autofree gchar *label = craft_recipe_humanize(n);
			g_autofree gchar *l = esc(label);
			g_autofree gchar *href = g_uri_escape_string(n, NULL, TRUE);
			g_autofree gchar *qq = g_uri_escape_string(query != NULL ? query : "", NULL, TRUE);

			g_string_append_printf(out, "<a href=\"/recipes?item=%s&amp;q=%s\">%s</a> ", href, qq, l);
		}
		if (sorted->len > RECIPES_LIST_MAX)
			g_string_append_printf(out, "&hellip; and %u more: search to narrow it", sorted->len - RECIPES_LIST_MAX);
		g_string_append(out, "</p>");
	}
	return g_string_free(out, FALSE);
}

static HtmxResponse *
route_recipes(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autofree gchar *content = NULL;
	const gchar *q;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_VIEWER)
		return respond_denied(self, request, &v);
	q = htmx_request_get_query_param(request, "q");
	if (q != NULL && strlen(q) > 48)
		q = NULL;
	{
		g_autofree gchar *body = recipes_html(self, q, recipe_name_param(htmx_request_get_query_param(request, "item")));

		content = g_strdup_printf("<div class=\"recipes\">%s</div>", body);
	}
	return page(self, &v, "recipes", "Recipes", content);
}

/* ── land claims (0.43) ──────────────────────────────────────────────── */

#define CLAIMS_MAP_MAX   (4000)
#define CLAIMS_PAGE_MAX  (500)

/* the claims as JSON for the map: [{id, x0, z0, x1, z1, name, owner}] */
static gchar *
claims_json(
	CraftPortal *self
){
	g_autoptr(CraftClaimSet) set = craft_claims_get(self->server);
	g_autoptr(JsonBuilder) b = json_builder_new();
	guint i;

	json_builder_begin_array(b);
	for (i = 0; i < craft_claim_set_get_count(set) && i < CLAIMS_MAP_MAX; i++)
	{
		const CraftClaim *c = craft_claim_set_get(set, i);

		json_builder_begin_object(b);
		json_builder_set_member_name(b, "id");
		json_builder_add_int_value(b, c->id);
		json_builder_set_member_name(b, "x0");
		json_builder_add_int_value(b, c->x0);
		json_builder_set_member_name(b, "z0");
		json_builder_add_int_value(b, c->z0);
		json_builder_set_member_name(b, "x1");
		json_builder_add_int_value(b, c->x1);
		json_builder_set_member_name(b, "z1");
		json_builder_add_int_value(b, c->z1);
		json_builder_set_member_name(b, "name");
		json_builder_add_string_value(b, c->name);
		json_builder_set_member_name(b, "owner");
		json_builder_add_string_value(b, c->owner != NULL ? c->owner : "");
		json_builder_end_object(b);
	}
	json_builder_end_array(b);
	{
		g_autofree gchar *text = builder_to_text(b);
		GString *safe = g_string_new(NULL);
		const gchar *p;

		/* Fix: CWE-79 (stored XSS) - this JSON is spliced raw into <script id="map-config">
		 * by the map page, and a claim's name is free text a player sets
		 * (/claim rename </script><script>...): '<', '>' and '&' only ever occur
		 * inside JSON strings, so writing them as \u escapes keeps the same data and
		 * lets none of it end the script element */
		for (p = text; *p != '\0'; p++)
		{
			if (*p == '<')
				g_string_append(safe, "\\u003c");
			else if (*p == '>')
				g_string_append(safe, "\\u003e");
			else if (*p == '&')
				g_string_append(safe, "\\u0026");
			else
				g_string_append_c(safe, *p);
		}
		return g_string_free(safe, FALSE);
	}
}

static gchar *
flags_text(
	const CraftClaim *c
){
	GString *out = g_string_new(NULL);
	guint f;

	for (f = 0; f < CRAFT_CLAIM_N_FLAGS; f++)
		if (c->flags & (1u << f))
			g_string_append_printf(out, "%s%s", out->len > 0 ? ", " : "", craft_claim_flag_to_string(1u << f));
	if (out->len == 0)
		g_string_append(out, "none");
	return g_string_free(out, FALSE);
}

/*
 * my_claims_html:
 *
 * A signed-in player's claims (owned, or where they are trusted) with
 * forms for what their role there allows.
 */
static gchar *
my_claims_html(
	CraftPortal *self,
	const gchar *name
){
	g_autoptr(CraftClaimSet) set = craft_claims_get(self->server);
	GString *out = g_string_new(NULL);
	guint i;
	guint n = 0;

	for (i = 0; i < craft_claim_set_get_count(set); i++)
	{
		const CraftClaim *c = craft_claim_set_get(set, i);
		CraftClaimRole role = craft_claim_get_role(c, name);
		g_autofree gchar *cname = esc(c->name);
		g_autofree gchar *owner = esc(c->owner != NULL ? c->owner : "the server");
		g_autofree gchar *flags = flags_text(c);
		g_autofree gchar *msg = esc(c->message != NULL ? c->message : "");
		GHashTableIter iter;
		gpointer k;
		gpointer v;
		guint f;

		if (role == CRAFT_CLAIM_ROLE_VISITOR)
			continue;
		n++;
		g_string_append_printf(out, "<section class=\"card claim\"><h2>#%u %s</h2>"
		                       "<p class=\"muted\">%s's, %d %d to %d %d (%" G_GINT64_FORMAT " columns); you are %s; allows: %s</p>",
		                       c->id, cname, owner, c->x0, c->z0, c->x1, c->z1, craft_claim_get_area(c),
		                       craft_claim_role_to_string(role), flags);
		/* who is trusted, with a remove button for those who manage it */
		g_string_append(out, "<table class=\"table\"><tr><th>Player</th><th>Role</th><th></th></tr>");
		g_hash_table_iter_init(&iter, c->trust);
		while (g_hash_table_iter_next(&iter, &k, &v))
		{
			g_autofree gchar *pn = esc(k);

			g_string_append_printf(out, "<tr><td>%s</td><td>%s</td><td>", pn,
			                       craft_claim_role_to_string((CraftClaimRole)GPOINTER_TO_UINT(v)));
			if (role >= CRAFT_CLAIM_ROLE_COOWNER)
				g_string_append_printf(out, "<button class=\"danger small\" hx-post=\"/claims/act\" hx-target=\"#claims-out\" "
				                       "hx-vals='{\"id\":\"%u\",\"do\":\"untrust\",\"a\":\"%s\"}'>Remove</button>", c->id, pn);
			g_string_append(out, "</td></tr>");
		}
		g_string_append(out, "</table>");
		if (role >= CRAFT_CLAIM_ROLE_COOWNER)
		{
			g_string_append_printf(out, "<form class=\"form row\" hx-post=\"/claims/act\" hx-target=\"#claims-out\">"
			                       "<input type=\"hidden\" name=\"id\" value=\"%u\"><input type=\"hidden\" name=\"do\" value=\"trust\">"
			                       "<input name=\"a\" required maxlength=\"16\" pattern=\"[A-Za-z0-9_]{1,16}\" placeholder=\"player\">"
			                       "<select name=\"b\"><option>container</option><option selected>member</option>%s</select>"
			                       "<button type=\"submit\">Trust</button></form>",
			                       c->id, role == CRAFT_CLAIM_ROLE_OWNER ? "<option>co-owner</option>" : "");
			g_string_append(out, "<p class=\"flags\">");
			for (f = 0; f < CRAFT_CLAIM_N_FLAGS; f++)
			{
				const gchar *fn = craft_claim_flag_to_string(1u << f);
				gboolean on = (c->flags & (1u << f)) != 0;

				g_string_append_printf(out, "<button class=\"small%s\" hx-post=\"/claims/act\" hx-target=\"#claims-out\" "
				                       "hx-vals='{\"id\":\"%u\",\"do\":\"flag\",\"a\":\"%s\",\"b\":\"%s\"}'>%s: %s</button> ",
				                       on ? " on" : "", c->id, fn, on ? "off" : "on", fn, on ? "on" : "off");
			}
			g_string_append(out, "</p>");
			g_string_append_printf(out, "<form class=\"form row\" hx-post=\"/claims/act\" hx-target=\"#claims-out\">"
			                       "<input type=\"hidden\" name=\"id\" value=\"%u\"><input type=\"hidden\" name=\"do\" value=\"rename\">"
			                       "<input name=\"a\" required maxlength=\"48\" value=\"%s\"><button type=\"submit\">Rename</button></form>"
			                       "<form class=\"form row\" hx-post=\"/claims/act\" hx-target=\"#claims-out\">"
			                       "<input type=\"hidden\" name=\"id\" value=\"%u\"><input type=\"hidden\" name=\"do\" value=\"message\">"
			                       "<input name=\"a\" maxlength=\"120\" value=\"%s\" placeholder=\"entry message (clear: none)\">"
			                       "<button type=\"submit\">Set message</button></form>", c->id, cname, c->id, msg);
		}
		if (role == CRAFT_CLAIM_ROLE_OWNER)
			g_string_append_printf(out, "<button class=\"danger\" hx-post=\"/claims/act\" hx-target=\"#claims-out\" "
			                       "hx-confirm=\"Abandon claim #%u for good?\" hx-vals='{\"id\":\"%u\",\"do\":\"abandon\"}'>Abandon</button>",
			                       c->id, c->id);
		g_string_append(out, "</section>");
		if (n >= CLAIMS_PAGE_MAX)
			break;
	}
	if (n == 0)
		g_string_append(out, "<p class=\"muted\">You have no claims yet. Craft a claim stake (a stick and cloth or paper) "
		                      "and use it on two opposite corners of your land.</p>");
	return g_string_free(out, FALSE);
}

/* the admin page's claims table (with a search), budgets and the audit log */
static gchar *
admin_claims_html(
	CraftPortal *self,
	const gchar *query
){
	g_autoptr(CraftClaimSet) set = craft_claims_get(self->server);
	g_auto(GStrv) audit = craft_claims_get_audit(self->server);
	GString *out = g_string_new(NULL);
	g_autofree gchar *q = esc(query != NULL ? query : "");
	guint i;
	guint n = 0;

	g_string_append_printf(out, "<form class=\"form row\" hx-get=\"/admin/claims\" hx-target=\"#claims\">"
	                       "<input name=\"q\" value=\"%s\" placeholder=\"search name or owner\" maxlength=\"48\">"
	                       "<button type=\"submit\">Search</button></form>", q);
	g_string_append(out, "<table class=\"table\"><tr><th>#</th><th>Name</th><th>Owner</th><th>Area</th><th>Columns</th>"
	                      "<th>Allows</th><th>Trusted</th><th>Actions</th></tr>");
	for (i = 0; i < craft_claim_set_get_count(set) && n < CLAIMS_PAGE_MAX; i++)
	{
		const CraftClaim *c = craft_claim_set_get(set, i);
		g_autofree gchar *cname = esc(c->name);
		g_autofree gchar *owner = esc(c->owner != NULL ? c->owner : "(admin)");
		g_autofree gchar *flags = flags_text(c);

		if (query != NULL && query[0] != '\0' &&
		    g_strstr_len(c->name, -1, query) == NULL && (c->owner == NULL || g_ascii_strcasecmp(c->owner, query) != 0))
			continue;
		n++;
		g_string_append_printf(out, "<tr><td>%u</td><td>%s</td><td>%s</td><td>%d %d to %d %d</td><td>%" G_GINT64_FORMAT "</td>"
		                       "<td>%s</td><td>%u</td><td>"
		                       "<form class=\"inline\" hx-post=\"/admin/claims/act\" hx-target=\"#claims-out\">"
		                       "<input type=\"hidden\" name=\"id\" value=\"%u\"><input type=\"hidden\" name=\"do\" value=\"transfer\">"
		                       "<input name=\"a\" required maxlength=\"16\" pattern=\"[A-Za-z0-9_]{1,16}\" placeholder=\"new owner\" size=\"10\">"
		                       "<button class=\"small\" type=\"submit\">Transfer</button></form> "
		                       "<form class=\"inline\" hx-post=\"/admin/claims/act\" hx-target=\"#claims-out\">"
		                       "<input type=\"hidden\" name=\"id\" value=\"%u\"><input type=\"hidden\" name=\"do\" value=\"resize\">"
		                       "<input name=\"a\" required value=\"%d %d %d %d\" pattern=\"-?[0-9]+ -?[0-9]+ -?[0-9]+ -?[0-9]+\" size=\"18\">"
		                       "<button class=\"small\" type=\"submit\">Resize</button></form> "
		                       "<button class=\"danger small\" hx-post=\"/admin/claims/act\" hx-target=\"#claims-out\" "
		                       "hx-confirm=\"Delete claim #%u?\" hx-vals='{\"id\":\"%u\",\"do\":\"delete\"}'>Delete</button></td></tr>",
		                       c->id, cname, owner, c->x0, c->z0, c->x1, c->z1, craft_claim_get_area(c), flags,
		                       g_hash_table_size(c->trust), c->id, c->id, c->x0, c->z0, c->x1, c->z1, c->id, c->id);
	}
	g_string_append(out, "</table>");
	if (n == 0)
		g_string_append(out, "<p class=\"muted\">No claims.</p>");
	g_string_append(out, "<h3>Claim budgets</h3><form class=\"form row\" hx-post=\"/admin/claims/act\" hx-target=\"#claims-out\">"
	                      "<input type=\"hidden\" name=\"do\" value=\"bonus\">"
	                      "<input name=\"a\" required maxlength=\"16\" pattern=\"[A-Za-z0-9_]{1,16}\" placeholder=\"player\">"
	                      "<input name=\"b\" required pattern=\"-?[0-9]{1,9}\" placeholder=\"columns (+ or -)\">"
	                      "<button type=\"submit\">Grant area</button></form>");
	g_string_append(out, "<h3>Audit log</h3><pre class=\"console-output\">");
	for (i = 0; audit != NULL && audit[i] != NULL && i < 100; i++)
	{
		g_autofree gchar *line = esc(audit[i]);

		g_string_append_printf(out, "%s\n", line);
	}
	g_string_append(out, "</pre>");
	return g_string_free(out, FALSE);
}

/* a claim id from a form (digits only) */
static gboolean
form_id(
	HtmxRequest *request,
	guint       *out
){
	const gchar *id = htmx_request_get_form_value(request, "id");
	gchar *end = NULL;
	guint64 v;

	if (id == NULL || id[0] == '\0')
		return FALSE;
	v = g_ascii_strtoull(id, &end, 10);
	if (*end != '\0' || v == 0 || v > G_MAXUINT32)
		return FALSE;
	*out = (guint)v;
	return TRUE;
}

/*
 * claim_line:
 *
 * The /claim command a claims form asks for, built from checked pieces
 * only (names by the player-name rule, roles and flags from fixed lists,
 * free text shell-quoted), or %NULL.  @admin allows the operators' ones.
 */
static gchar *
claim_line(
	HtmxRequest *request,
	gboolean     admin,
	const gchar *as
){
	const gchar *what = htmx_request_get_form_value(request, "do");
	const gchar *a = htmx_request_get_form_value(request, "a");
	const gchar *b = htmx_request_get_form_value(request, "b");
	g_autofree gchar *who = (as != NULL) ? g_strdup_printf("as %s ", as) : g_strdup("");
	CraftClaimRole role;
	guint id = 0;

	if (g_strcmp0(what, "bonus") == 0 && admin)
	{
		gchar *end = NULL;
		gint64 cols = (b != NULL) ? g_ascii_strtoll(b, &end, 10) : 0;

		if (!craft_claim_name_is_valid(a) || b == NULL || *end != '\0' || cols < -1000000000 || cols > 1000000000)
			return NULL;
		return g_strdup_printf("/claim bonus %s %" G_GINT64_FORMAT, a, cols);
	}
	if (!form_id(request, &id))
		return NULL;
	if (g_strcmp0(what, "delete") == 0 && admin)
		return g_strdup_printf("/claim delete @%u", id);
	if (g_strcmp0(what, "resize") == 0 && admin)
	{
		gint v[4];

		if (a == NULL || sscanf(a, "%d %d %d %d", &v[0], &v[1], &v[2], &v[3]) != 4)
			return NULL;
		return g_strdup_printf("/claim resize @%u %d %d %d %d", id, v[0], v[1], v[2], v[3]);
	}
	if (g_strcmp0(what, "transfer") == 0 && craft_claim_name_is_valid(a))
		return g_strdup_printf("/claim %s@%u transfer %s", who, id, a);
	if (g_strcmp0(what, "abandon") == 0)
		return g_strdup_printf("/claim %s@%u abandon", who, id);
	if (g_strcmp0(what, "untrust") == 0 && craft_claim_name_is_valid(a))
		return g_strdup_printf("/claim %s@%u untrust %s", who, id, a);
	if (g_strcmp0(what, "trust") == 0 && craft_claim_name_is_valid(a) && craft_claim_role_from_string(b, &role))
		return g_strdup_printf("/claim %s@%u trust %s %s", who, id, a, craft_claim_role_to_string(role));
	if (g_strcmp0(what, "flag") == 0 && craft_claim_flag_from_string(a) != 0 &&
	    (g_strcmp0(b, "on") == 0 || g_strcmp0(b, "off") == 0))
		return g_strdup_printf("/claim %s@%u flag %s %s", who, id, a, b);
	if ((g_strcmp0(what, "rename") == 0 || g_strcmp0(what, "message") == 0) && a != NULL)
	{
		g_autofree gchar *text = clean_line(a, 120);
		g_autofree gchar *quoted = NULL;

		if (text == NULL)
			text = g_strdup("clear");
		quoted = g_shell_quote(text);
		return g_strdup_printf("/claim %s@%u %s %s", who, id, what, quoted);
	}
	return NULL;
}

static HtmxResponse *
route_claims(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autofree gchar *list = NULL;
	g_autofree gchar *content = NULL;

	(void)params;
	visitor_get(self, request, &v);
	/* a signed-in player only: a guest's name is a cookie anyone can set */
	if (v.role < CRAFT_PORTAL_ROLE_PLAYER || v.session == NULL || !craft_claim_name_is_valid(v.name))
		return respond_denied(self, request, &v);
	list = my_claims_html(self, v.name);
	if (htmx_request_is_htmx(request))
		return respond_html(list);
	/* the list reloads once an action's answer has landed in #claims-out */
	content = g_strdup_printf("<div id=\"claims-out\" class=\"console-out\"></div>"
	                          "<div id=\"claims-list\" hx-get=\"/claims\" hx-trigger=\"htmx:afterSettle from:#claims-out delay:300ms\">"
	                          "%s</div>", list);
	return page(self, &v, "claims", "My claims", content);
}

static HtmxResponse *
route_claims_act(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	HtmxResponse *denied = NULL;
	g_autofree gchar *line = NULL;
	HtmxResponse *deferred;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_PLAYER || v.session == NULL || !craft_claim_name_is_valid(v.name))
		return respond_denied(self, request, &v);
	if (!post_allowed(self, request, &v, &denied))
		return denied;
	/* run as the signed-in player: the server checks their role in the claim */
	line = claim_line(request, FALSE, v.name);
	if (line == NULL)
		return respond_html("<pre class=\"console-output\">That is not something a claim form sends.</pre>");
	deferred = htmx_response_new_deferred();
	run_command(self, v.name, line, deferred);
	return deferred;
}

static HtmxResponse *
route_admin_claims(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	g_autofree gchar *html = NULL;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_ADMIN)
		return respond_denied(self, request, &v);
	html = admin_claims_html(self, htmx_request_get_query_param(request, "q"));
	return respond_html(html);
}

static HtmxResponse *
route_admin_claims_act(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	CraftPortal *self = user_data;
	g_auto(Visitor) v = VISITOR_INIT;
	HtmxResponse *denied = NULL;
	g_autofree gchar *line = NULL;
	HtmxResponse *deferred;

	(void)params;
	visitor_get(self, request, &v);
	if (v.role < CRAFT_PORTAL_ROLE_ADMIN)
		return respond_denied(self, request, &v);
	if (!post_allowed(self, request, &v, &denied))
		return denied;
	line = claim_line(request, TRUE, NULL);
	if (line == NULL)
		return respond_html("<pre class=\"console-output\">That is not something a claim form sends.</pre>");
	deferred = htmx_response_new_deferred();
	run_command(self, v.name, line, deferred);
	return deferred;
}

/**
 * craft_portal_new:
 * @server: the server (it owns the portal)
 * @config: its configuration (server.web.portal)
 * @web: the web listener, not listening yet
 * @map: (nullable): the map, or %NULL when it is off
 * @accounts: the portal accounts
 * @error: return location for a #GError
 *
 * Mounts the portal's routes on @web.  Fails when the portal's files
 * (data/web) are missing.
 *
 * Returns: (transfer full) (nullable): the portal
 */
CraftPortal *
craft_portal_new(
	CraftServer          *server,
	CraftConfig          *config,
	CraftWeb             *web,
	CraftMap             *map,
	CraftPortalAccounts  *accounts,
	GError              **error
){
	g_autoptr(CraftPortal) self = NULL;
	g_autofree gchar *templates = g_build_filename(craft_get_data_dir(), "web", "templates", NULL);
	g_autofree gchar *statics = g_build_filename(craft_get_data_dir(), "web", "static", NULL);
	g_autofree gchar *layout = g_build_filename(templates, "layout.html", NULL);
	g_autofree gchar *role = NULL;
	g_autofree gchar *title = NULL;
	HtmxServer *htmx;
	HtmxRouter *router;

	g_return_val_if_fail(CRAFT_IS_SERVER(server), NULL);
	g_return_val_if_fail(CRAFT_IS_WEB(web), NULL);
	g_return_val_if_fail(CRAFT_IS_PORTAL_ACCOUNTS(accounts), NULL);

	if (!g_file_test(layout, G_FILE_TEST_IS_REGULAR))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "the web portal's files are missing (no %s)", layout);
		return NULL;
	}
	self = g_object_new(CRAFT_TYPE_PORTAL, NULL);
	self->server = server;
	self->web = g_object_ref(web);
	self->map = (map != NULL) ? g_object_ref(map) : NULL;
	self->accounts = g_object_ref(accounts);

	title = craft_config_get_string(config, "server.web.portal.title");
	self->title = (title != NULL && title[0] != '\0') ? g_strdup(title)
	                                                  : craft_config_get_string(config, "server.motd");
	self->auth = craft_config_get_boolean(config, "server.web.portal.auth.enabled");
	role = craft_config_get_string(config, "server.web.portal.auth.anonymous_role");
	self->anonymous_role = craft_portal_role_from_string(role);
	if (self->anonymous_role == CRAFT_PORTAL_ROLE_NONE)
		self->anonymous_role = CRAFT_PORTAL_ROLE_VIEWER;
	self->public_map = craft_config_get_boolean(config, "server.web.portal.auth.public_map");
	self->secure_cookies = craft_config_get_boolean(config, "server.web.portal.auth.secure_cookies");
	self->session_us = craft_config_get_int(config, "server.web.portal.auth.session_hours") * 3600 * (gint64)G_USEC_PER_SEC;
	self->login_per_minute = (guint)craft_config_get_int(config, "server.web.portal.auth.login_attempts_per_minute");
	self->chat_enabled = craft_config_get_boolean(config, "server.web.portal.chat.enabled");
	self->chat_history = (guint)craft_config_get_int(config, "server.web.portal.chat.history");
	self->show_players = craft_config_get_boolean(config, "server.web.portal.map.show_players");
	self->map_radius = (gint)craft_config_get_int(config, "server.web.portal.map.radius");

	/* a burst of login_per_minute, refilled over the minute */
	self->login_limiter = htmx_rate_limiter_new(MAX(self->login_per_minute, 1u), MAX(self->login_per_minute, 1u) / 60.0);
	self->chat_limiter = htmx_rate_limiter_new(5, 0.5);
	self->limiters_made = g_get_monotonic_time();

	self->templates = htmx_template_engine_new();
	htmx_template_engine_add_path(self->templates, templates);

	htmx = craft_web_get_htmx_server(web);
	htmx_server_use(htmx, headers_middleware, NULL, NULL);
	router = htmx_server_get_router(htmx);
	htmx_router_get(router, "/", route_index, self);
	htmx_router_get(router, "/login", route_login_get, self);
	htmx_router_post(router, "/login", route_login_post, self);
	htmx_router_post(router, "/logout", route_logout, self);
	htmx_router_get(router, "/setup", route_setup_get, self);
	htmx_router_post(router, "/setup", route_setup_post, self);
	htmx_router_get(router, "/account", route_account_get, self);
	htmx_router_post(router, "/account", route_account_post, self);
	htmx_router_get(router, "/events", route_events, self);
	htmx_router_get(router, "/api/players", route_api_players, self);
	htmx_router_get(router, "/api/map", route_api_map, self);
	htmx_router_get(router, "/api/party", route_api_party, self);
	htmx_router_get(router, "/chat", route_chat_get, self);
	htmx_router_post(router, "/chat", route_chat_post, self);
	htmx_router_get(router, "/map/tile/:z/:x/:y", route_tile, self);
	htmx_router_get(router, "/admin", route_admin, self);
	htmx_router_get(router, "/power", route_power, self);
	/* the leaderboard and the orbit record (0.44) */
	htmx_router_get(router, "/progress", route_progress, self);
	htmx_router_get(router, "/recipes", route_recipes, self);
	htmx_router_get(router, "/pollution", route_pollution, self);
	htmx_router_get(router, "/trains", route_trains, self);
	htmx_router_get(router, "/market", route_market, self);
	htmx_router_get(router, "/jobs", route_jobs, self);
	htmx_router_get(router, "/wallet", route_wallet, self);
	htmx_router_get(router, "/network", route_network, self);
	/* land claims (0.43) */
	htmx_router_get(router, "/claims", route_claims, self);
	htmx_router_post(router, "/claims/act", route_claims_act, self);
	htmx_router_get(router, "/admin/claims", route_admin_claims, self);
	htmx_router_post(router, "/admin/claims/act", route_admin_claims_act, self);
	htmx_router_post(router, "/admin/command", route_admin_command, self);
	htmx_router_post(router, "/admin/kick", route_admin_kick, self);
	htmx_router_post(router, "/admin/accounts", route_admin_account_set, self);
	htmx_router_post(router, "/admin/accounts/role", route_admin_account_role, self);
	htmx_router_post(router, "/admin/accounts/delete", route_admin_account_delete, self);
	htmx_router_serve_static(router, "/static", statics);
	return g_steal_pointer(&self);
}

/* starts the keepalive once the network thread runs: called from the server
 * right after the listener starts (any thread) */
static gboolean
start_on_net(
	gpointer data
){
	CraftPortal *self = data;

	if (self->shut || self->keepalive != NULL)
		return G_SOURCE_REMOVE;
	self->keepalive = g_timeout_source_new_seconds(KEEPALIVE_SECS);
	g_source_set_callback(self->keepalive, keepalive_tick, self, NULL);
	g_source_attach(self->keepalive, g_main_context_get_thread_default());
	return G_SOURCE_REMOVE;
}

/* on the network thread: closes every stream and answers every request
 * still waiting, then wakes craft_portal_shutdown() */
static gboolean
shutdown_on_net(
	gpointer data
){
	CraftPortal *self = data;
	g_autoptr(HtmxResponse) gone = respond_text(503, "text/plain; charset=utf-8", "The server is stopping.\n");
	GHashTableIter iter;
	gpointer k;

	self->shut = TRUE;
	if (self->keepalive != NULL)
	{
		g_source_destroy(self->keepalive);
		g_clear_pointer(&self->keepalive, g_source_unref);
	}
	g_ptr_array_set_size(self->streams, 0);
	g_hash_table_iter_init(&iter, self->pending);
	while (g_hash_table_iter_next(&iter, &k, NULL))
	{
		htmx_response_complete(HTMX_RESPONSE(k), gone);
		g_hash_table_iter_remove(&iter);
	}
	g_mutex_lock(&self->stop_lock);
	self->stopped = TRUE;
	g_cond_broadcast(&self->stop_cond);
	g_mutex_unlock(&self->stop_lock);
	return G_SOURCE_REMOVE;
}

/**
 * craft_portal_start: (skip)
 * @self: the portal
 *
 * Starts the portal's timers on the network thread (the server calls it
 * once the listener runs).
 */
void
craft_portal_start(
	CraftPortal *self
){
	GMainContext *ctx;

	g_return_if_fail(CRAFT_IS_PORTAL(self));
	ctx = net_context(self);
	if (ctx != NULL)
		g_main_context_invoke_full(ctx, G_PRIORITY_DEFAULT, start_on_net, g_object_ref(self), g_object_unref);
}

/**
 * craft_portal_shutdown:
 * @self: the portal
 *
 * Before the web listener stops (from any thread but the network one,
 * while its loop still runs): stops the map's workers, closes every live
 * stream and answers every request still waiting with 503.  Waits up to
 * two seconds for the network thread.
 */
void
craft_portal_shutdown(
	CraftPortal *self
){
	GMainContext *ctx;
	gint64 until;

	g_return_if_fail(CRAFT_IS_PORTAL(self));
	if (self->map != NULL)
		craft_map_shutdown(self->map);
	ctx = net_context(self);
	if (ctx == NULL)
	{
		self->shut = TRUE;
		return;
	}
	g_main_context_invoke_full(ctx, G_PRIORITY_DEFAULT, shutdown_on_net, g_object_ref(self), g_object_unref);
	until = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
	g_mutex_lock(&self->stop_lock);
	while (!self->stopped)
	{
		if (!g_cond_wait_until(&self->stop_cond, &self->stop_lock, until))
			break;
	}
	g_mutex_unlock(&self->stop_lock);
}
