/* lc-error.h - the librecraft error domain
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_ERROR_H
#define LC_ERROR_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LC_ERROR:
 *
 * The #GError domain for every recoverable librecraft failure.
 */
#define LC_ERROR (lc_error_quark())

/**
 * LcErrorCode:
 * @LC_ERROR_FAILED: an otherwise unclassified failure
 * @LC_ERROR_CONFIG: a configuration value or file is invalid
 * @LC_ERROR_CONFLICT: a file changed on disk since it was loaded
 * @LC_ERROR_IO: reading or writing a file failed
 * @LC_ERROR_INVALID_ARGUMENT: a caller-supplied value is unacceptable
 * @LC_ERROR_ADDRESS: a server address could not be parsed or resolved
 * @LC_ERROR_PROTOCOL: a peer sent a malformed or unexpected packet
 * @LC_ERROR_VERSION_MISMATCH: client and server speak different versions
 * @LC_ERROR_CLOSED: the connection or object is already shut down
 * @LC_ERROR_REGISTRY: a registry lookup or registration failed
 * @LC_ERROR_WORLD: a world operation failed (bounds, missing chunk, save)
 * @LC_ERROR_MOD: a mod failed to load or is incompatible
 * @LC_ERROR_DENIED: the operation is not permitted (sandbox, permissions)
 *
 * Error codes in the %LC_ERROR domain.
 */
typedef enum
{
	LC_ERROR_FAILED,
	LC_ERROR_CONFIG,
	LC_ERROR_CONFLICT,
	LC_ERROR_IO,
	LC_ERROR_INVALID_ARGUMENT,
	LC_ERROR_ADDRESS,
	LC_ERROR_PROTOCOL,
	LC_ERROR_VERSION_MISMATCH,
	LC_ERROR_CLOSED,
	LC_ERROR_REGISTRY,
	LC_ERROR_WORLD,
	LC_ERROR_MOD,
	LC_ERROR_DENIED
} LcErrorCode;

GQuark
lc_error_quark(void);

GType
lc_error_code_get_type(void) G_GNUC_CONST;
#define LC_TYPE_ERROR_CODE (lc_error_code_get_type())

G_END_DECLS

#endif /* LC_ERROR_H */
