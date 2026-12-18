/* craft-server-address.c - parsing "host[:port]" and resolving it (SRV aware)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * An address is `host`, `host:port`, `[ipv6]` or `[ipv6]:port`.  With an
 * explicit port it is used as given.  Without one, and unless the host is
 * a literal IP address, the `_librecraft._tcp.<host>` SRV record is looked
 * up (the way Minecraft does with `_minecraft._tcp`), so a server on a
 * non-default port is reached by its plain name.  The SRV targets are
 * tried in RFC 2782 order (GLib sorts by priority and weight); when there
 * is no record, `host:26565` is used.  A record with the target "." means
 * the service is explicitly not available.
 */

#include "librecraft.h"

#include <string.h>
#include <stdlib.h>

/* ── CraftServerTarget ──────────────────────────────────────────────────── */

G_DEFINE_BOXED_TYPE(CraftServerTarget, craft_server_target, craft_server_target_copy, craft_server_target_free)

/**
 * craft_server_target_new:
 * @host: host name or literal address
 * @port: TCP port
 *
 * Returns: (transfer full): a new target
 */
CraftServerTarget *
craft_server_target_new(
	const gchar *host,
	guint16      port
){
	CraftServerTarget *t;

	g_return_val_if_fail(host != NULL, NULL);
	t = g_new0(CraftServerTarget, 1);
	t->host = g_strdup(host);
	t->port = port;
	return t;
}

/**
 * craft_server_target_copy:
 * @target: a target
 *
 * Returns: (transfer full): a copy
 */
CraftServerTarget *
craft_server_target_copy(
	const CraftServerTarget *target
){
	g_return_val_if_fail(target != NULL, NULL);
	return craft_server_target_new(target->host, target->port);
}

/**
 * craft_server_target_free:
 * @target: (nullable): a target
 */
void
craft_server_target_free(
	CraftServerTarget *target
){
	if (target == NULL)
		return;
	g_free(target->host);
	g_free(target);
}

/* ── parsing ─────────────────────────────────────────────────────────── */

/*
 * parse_port:
 *
 * A decimal port 1..65535 filling all of @text.
 */
static gboolean
parse_port(
	const gchar *text,
	guint16     *out
){
	gchar *end;
	gulong n;

	if (text == NULL || *text == '\0' || !g_ascii_isdigit(*text))
		return FALSE;
	end = NULL;
	n = strtoul(text, &end, 10);
	if (end == NULL || *end != '\0' || n == 0 || n > 65535)
		return FALSE;
	*out = (guint16)n;
	return TRUE;
}

/**
 * craft_server_address_parse:
 * @address: what the player typed
 * @out_host: (out) (transfer full): the host, brackets removed
 * @out_port: (out): the port, or %CRAFT_DEFAULT_PORT when none was given
 * @out_has_port: (out) (optional): whether a port was given
 * @error: return location for a #GError
 *
 * Surrounding whitespace is ignored.  A bare IPv6 literal (several
 * colons, no brackets) is accepted without a port.
 *
 * Returns: %TRUE when @address is well formed
 */
gboolean
craft_server_address_parse(
	const gchar  *address,
	gchar       **out_host,
	guint16      *out_port,
	gboolean     *out_has_port,
	GError      **error
){
	g_autofree gchar *text = NULL;
	gchar *host;
	const gchar *port_text;
	guint16 port;
	gboolean has_port;

	g_return_val_if_fail(address != NULL, FALSE);
	g_return_val_if_fail(out_host != NULL && out_port != NULL, FALSE);

	text = g_strstrip(g_strdup(address));
	port_text = NULL;
	if (text[0] == '[')
	{
		gchar *close = strchr(text, ']');

		if (close == NULL || close == text + 1)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_ADDRESS, "\"%s\": unclosed [ in address", address);
			return FALSE;
		}
		*close = '\0';
		host = text + 1;
		if (close[1] == ':')
			port_text = close + 2;
		else if (close[1] != '\0')
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_ADDRESS, "\"%s\": unexpected text after ]", address);
			return FALSE;
		}
	}
	else
	{
		gchar *colon = strchr(text, ':');

		host = text;
		/* exactly one colon separates a port; more is a bare IPv6 literal */
		if (colon != NULL && strchr(colon + 1, ':') == NULL)
		{
			*colon = '\0';
			port_text = colon + 1;
		}
	}

	if (*host == '\0')
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_ADDRESS, "\"%s\": no host", address);
		return FALSE;
	}
	has_port = (port_text != NULL);
	port = CRAFT_DEFAULT_PORT;
	if (has_port && !parse_port(port_text, &port))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_ADDRESS, "\"%s\": bad port \"%s\"", address, port_text);
		return FALSE;
	}
	*out_host = g_strdup(host);
	*out_port = port;
	if (out_has_port != NULL)
		*out_has_port = has_port;
	return TRUE;
}

/* ── resolving ───────────────────────────────────────────────────────── */

typedef struct
{
	gchar   *host;
	guint16  port;
} ResolveData;

static void
resolve_data_free(
	gpointer data
){
	ResolveData *rd = data;

	g_free(rd->host);
	g_free(rd);
}

/*
 * single_target:
 *
 * The one-element result for a host used as given.
 */
static GPtrArray *
single_target(
	const gchar *host,
	guint16      port
){
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)craft_server_target_free);

	g_ptr_array_add(out, craft_server_target_new(host, port));
	return out;
}

static void
on_srv_resolved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	ResolveData *rd = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	GList *targets;
	GList *l;
	GPtrArray *out;

	targets = g_resolver_lookup_service_finish(G_RESOLVER(source), result, &error);
	if (targets == NULL)
	{
		/*
		 * No record (or no DNS answer at all for the SRV name): the host
		 * itself on the default port.  A real resolver failure for the
		 * host shows up when connecting.
		 */
		g_debug("no SRV record for %s (%s); using port %u", rd->host,
		        error != NULL ? error->message : "empty", (guint)rd->port);
		g_task_return_pointer(task, single_target(rd->host, rd->port), (GDestroyNotify)g_ptr_array_unref);
		return;
	}

	out = g_ptr_array_new_with_free_func((GDestroyNotify)craft_server_target_free);
	for (l = targets; l != NULL; l = l->next)
	{
		GSrvTarget *t = l->data;
		const gchar *hostname = g_srv_target_get_hostname(t);

		/* RFC 2782: a lone "." target means "not offered here" */
		if (hostname == NULL || g_strcmp0(hostname, ".") == 0 || *hostname == '\0')
			continue;
		g_ptr_array_add(out, craft_server_target_new(hostname, g_srv_target_get_port(t)));
	}
	g_resolver_free_targets(targets);
	if (out->len == 0)
	{
		g_ptr_array_unref(out);
		g_task_return_new_error(task, CRAFT_ERROR, CRAFT_ERROR_ADDRESS,
		                        "%s says it offers no librecraft server (SRV target \".\")", rd->host);
		return;
	}
	g_task_return_pointer(task, out, (GDestroyNotify)g_ptr_array_unref);
}

/**
 * craft_server_address_resolve_async:
 * @address: what the player typed
 * @use_srv: look up SRV records for addresses without a port
 * @resolver: (nullable): the resolver, or %NULL for the default
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the targets
 * @user_data: data for @callback
 *
 * Turns an address into the ordered list of places to connect to.  Runs
 * in the thread-default main context.
 */
void
craft_server_address_resolve_async(
	const gchar         *address,
	gboolean             use_srv,
	GResolver           *resolver,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GResolver) res = NULL;
	gchar *host = NULL;
	guint16 port;
	gboolean has_port;
	ResolveData *rd;

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, craft_server_address_resolve_async);
	if (!craft_server_address_parse(address, &host, &port, &has_port, &error))
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}

	/* an explicit port, a literal IP, or SRV turned off: use it as given */
	if (has_port || !use_srv || g_hostname_is_ip_address(host))
	{
		g_task_return_pointer(task, single_target(host, port), (GDestroyNotify)g_ptr_array_unref);
		g_free(host);
		return;
	}

	rd = g_new0(ResolveData, 1);
	rd->host = host;
	rd->port = port;
	g_task_set_task_data(task, rd, resolve_data_free);
	res = (resolver != NULL) ? g_object_ref(resolver) : g_resolver_get_default();
	g_resolver_lookup_service_async(res, CRAFT_SRV_SERVICE, "tcp", host, cancellable,
	                                on_srv_resolved, g_steal_pointer(&task));
}

/**
 * craft_server_address_resolve_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (element-type CraftServerTarget) (nullable): the
 *   targets in the order to try them
 */
GPtrArray *
craft_server_address_resolve_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── connecting ──────────────────────────────────────────────────────── */

typedef struct
{
	GSocketClient *client;
	GPtrArray     *targets;   /* element-type CraftServerTarget */
	guint          next;
	GError        *last_error;
} ConnectData;

static void
connect_data_free(
	gpointer data
){
	ConnectData *cd = data;

	g_clear_object(&cd->client);
	g_clear_pointer(&cd->targets, g_ptr_array_unref);
	g_clear_error(&cd->last_error);
	g_free(cd);
}

static void try_next_target(GTask *task);

static void
on_connected(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	ConnectData *cd = g_task_get_task_data(task);
	GSocketConnection *conn;
	GError *error = NULL;

	conn = g_socket_client_connect_to_host_finish(G_SOCKET_CLIENT(source), result, &error);
	if (conn != NULL)
	{
		g_task_return_pointer(task, conn, g_object_unref);
		return;
	}
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		g_task_return_error(task, error);
		return;
	}
	g_clear_error(&cd->last_error);
	cd->last_error = error;
	try_next_target(g_steal_pointer(&task));
}

/*
 * try_next_target:
 *
 * Connects to the next target in order; reports the last failure when
 * every target failed.  Takes ownership of @task.
 */
static void
try_next_target(
	GTask *task
){
	ConnectData *cd = g_task_get_task_data(task);
	CraftServerTarget *t;

	if (cd->next >= cd->targets->len)
	{
		g_task_return_new_error(task, CRAFT_ERROR, CRAFT_ERROR_ADDRESS, "could not connect: %s",
		                        cd->last_error != NULL ? cd->last_error->message : "no address");
		g_object_unref(task);
		return;
	}
	t = g_ptr_array_index(cd->targets, cd->next++);
	g_socket_client_connect_to_host_async(cd->client, t->host, t->port, g_task_get_cancellable(task),
	                                      on_connected, task);
}

static void
on_resolved_for_connect(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	ConnectData *cd = g_task_get_task_data(task);
	GError *error = NULL;

	(void)source;
	cd->targets = craft_server_address_resolve_finish(result, &error);
	if (cd->targets == NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	try_next_target(task);
}

/**
 * craft_server_address_connect_async:
 * @address: what the player typed
 * @use_srv: look up SRV records for addresses without a port
 * @timeout_seconds: per-attempt connect timeout; 0 for the system's
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the connection
 * @user_data: data for @callback
 *
 * Resolves @address and connects to the first target that answers.
 */
void
craft_server_address_connect_async(
	const gchar         *address,
	gboolean             use_srv,
	guint                timeout_seconds,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	ConnectData *cd;

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, craft_server_address_connect_async);
	cd = g_new0(ConnectData, 1);
	cd->client = g_socket_client_new();
	g_socket_client_set_timeout(cd->client, timeout_seconds);
	g_task_set_task_data(task, cd, connect_data_free);
	craft_server_address_resolve_async(address, use_srv, NULL, cancellable, on_resolved_for_connect, task);
}

/**
 * craft_server_address_connect_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the connection
 */
GSocketConnection *
craft_server_address_connect_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}
