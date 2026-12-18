/* craft-error.h - the librecraft error domain
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_ERROR_H
#define CRAFT_ERROR_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CRAFT_ERROR:
 *
 * The #GError domain for every recoverable librecraft failure.
 */
#define CRAFT_ERROR (craft_error_quark())

/**
 * CraftErrorCode:
 * @CRAFT_ERROR_FAILED: an otherwise unclassified failure
 * @CRAFT_ERROR_CONFIG: a configuration value or file is invalid
 * @CRAFT_ERROR_CONFLICT: a file changed on disk since it was loaded
 * @CRAFT_ERROR_IO: reading or writing a file failed
 * @CRAFT_ERROR_INVALID_ARGUMENT: a caller-supplied value is unacceptable
 * @CRAFT_ERROR_ADDRESS: a server address could not be parsed or resolved
 * @CRAFT_ERROR_PROTOCOL: a peer sent a malformed or unexpected packet
 * @CRAFT_ERROR_VERSION_MISMATCH: client and server speak different versions
 * @CRAFT_ERROR_CLOSED: the connection or object is already shut down
 * @CRAFT_ERROR_REGISTRY: a registry lookup or registration failed
 * @CRAFT_ERROR_WORLD: a world operation failed (bounds, missing chunk, save)
 * @CRAFT_ERROR_MOD: a mod failed to load or is incompatible
 * @CRAFT_ERROR_DENIED: the operation is not permitted (sandbox, permissions)
 *
 * Error codes in the %CRAFT_ERROR domain.
 */
typedef enum
{
	CRAFT_ERROR_FAILED,
	CRAFT_ERROR_CONFIG,
	CRAFT_ERROR_CONFLICT,
	CRAFT_ERROR_IO,
	CRAFT_ERROR_INVALID_ARGUMENT,
	CRAFT_ERROR_ADDRESS,
	CRAFT_ERROR_PROTOCOL,
	CRAFT_ERROR_VERSION_MISMATCH,
	CRAFT_ERROR_CLOSED,
	CRAFT_ERROR_REGISTRY,
	CRAFT_ERROR_WORLD,
	CRAFT_ERROR_MOD,
	CRAFT_ERROR_DENIED
} CraftErrorCode;

GQuark
craft_error_quark(void);

GType
craft_error_code_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_ERROR_CODE (craft_error_code_get_type())

G_END_DECLS

#endif /* CRAFT_ERROR_H */
