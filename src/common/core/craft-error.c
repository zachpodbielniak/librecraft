/* craft-error.c - the librecraft error domain
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "librecraft.h"

G_DEFINE_QUARK(craft-error-quark, craft_error)

G_DEFINE_ENUM_TYPE(CraftErrorCode, craft_error_code,
	G_DEFINE_ENUM_VALUE(CRAFT_ERROR_FAILED, "failed"),
	G_DEFINE_ENUM_VALUE(CRAFT_ERROR_CONFIG, "config"),
	G_DEFINE_ENUM_VALUE(CRAFT_ERROR_CONFLICT, "conflict"),
	G_DEFINE_ENUM_VALUE(CRAFT_ERROR_IO, "io"),
	G_DEFINE_ENUM_VALUE(CRAFT_ERROR_INVALID_ARGUMENT, "invalid-argument"),
	G_DEFINE_ENUM_VALUE(CRAFT_ERROR_ADDRESS, "address"),
	G_DEFINE_ENUM_VALUE(CRAFT_ERROR_PROTOCOL, "protocol"),
	G_DEFINE_ENUM_VALUE(CRAFT_ERROR_VERSION_MISMATCH, "version-mismatch"),
	G_DEFINE_ENUM_VALUE(CRAFT_ERROR_CLOSED, "closed"),
	G_DEFINE_ENUM_VALUE(CRAFT_ERROR_REGISTRY, "registry"),
	G_DEFINE_ENUM_VALUE(CRAFT_ERROR_WORLD, "world"),
	G_DEFINE_ENUM_VALUE(CRAFT_ERROR_MOD, "mod"),
	G_DEFINE_ENUM_VALUE(CRAFT_ERROR_DENIED, "denied"))
