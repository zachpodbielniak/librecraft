/* lc-error.c - the librecraft error domain
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "librecraft.h"

G_DEFINE_QUARK(lc-error-quark, lc_error)

G_DEFINE_ENUM_TYPE(LcErrorCode, lc_error_code,
	G_DEFINE_ENUM_VALUE(LC_ERROR_FAILED, "failed"),
	G_DEFINE_ENUM_VALUE(LC_ERROR_CONFIG, "config"),
	G_DEFINE_ENUM_VALUE(LC_ERROR_CONFLICT, "conflict"),
	G_DEFINE_ENUM_VALUE(LC_ERROR_IO, "io"),
	G_DEFINE_ENUM_VALUE(LC_ERROR_INVALID_ARGUMENT, "invalid-argument"),
	G_DEFINE_ENUM_VALUE(LC_ERROR_ADDRESS, "address"),
	G_DEFINE_ENUM_VALUE(LC_ERROR_PROTOCOL, "protocol"),
	G_DEFINE_ENUM_VALUE(LC_ERROR_VERSION_MISMATCH, "version-mismatch"),
	G_DEFINE_ENUM_VALUE(LC_ERROR_CLOSED, "closed"),
	G_DEFINE_ENUM_VALUE(LC_ERROR_REGISTRY, "registry"),
	G_DEFINE_ENUM_VALUE(LC_ERROR_WORLD, "world"),
	G_DEFINE_ENUM_VALUE(LC_ERROR_MOD, "mod"),
	G_DEFINE_ENUM_VALUE(LC_ERROR_DENIED, "denied"))
