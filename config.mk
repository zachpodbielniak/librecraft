# config.mk - librecraft build configuration
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Variables and options only; generic rules live in rules.mk and targets in
# Makefile.  Every option can be overridden on the command line, e.g.
#
#   make DEBUG=1 ASAN=1
#   make LIBREGNUM_DIR=/path/to/a/libregnum/worktree

# =============================================================================
# Project
# =============================================================================

PROJECT_ROOT := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))

VERSION_MAJOR := 0
VERSION_MINOR := 113
VERSION_MICRO := 0
VERSION       := $(VERSION_MAJOR).$(VERSION_MINOR).$(VERSION_MICRO)
API_VERSION   := 1.0
SO_VERSION    := 0

# =============================================================================
# Options
# =============================================================================

# 0 = release (-O2), 1 = debug (-g3 -O0)
DEBUG ?= 0
# AddressSanitizer / UndefinedBehaviorSanitizer (need DEBUG=1)
ASAN  ?= 0
UBSAN ?= 0
# 1 builds the client binary (needs libregnum's rendering); 0 is a
# server-only build
CLIENT ?= 1
# 1 builds the lrgeditor module (librecraft-editor.so).  Not named EDITOR:
# that is the user's editor command in most environments and would
# silently override it.
EDITOR_MODULE ?= 1
# AI in the game's computers (docs/computers/ai.org): ai-glib and mcp-glib,
# libregnum's submodules, linked into liblibrecraft.  AI=0 builds without
# either; everything else in the game stays.
AI ?= 1

ifeq ($(DEBUG),1)
BUILD_TYPE := debug
else
BUILD_TYPE := release
endif

BUILDDIR := build
OUTDIR   := $(BUILDDIR)/$(BUILD_TYPE)
OBJDIR   := $(OUTDIR)/obj

# =============================================================================
# Install locations
# =============================================================================

PREFIX       ?= /usr/local
BINDIR       ?= $(PREFIX)/bin
LIBDIR       ?= $(PREFIX)/lib64
INCLUDEDIR   ?= $(PREFIX)/include
DATADIR      ?= $(PREFIX)/share
PKGCONFIGDIR ?= $(LIBDIR)/pkgconfig
SYSCONFDIR   ?= /etc

# install-local: no root, the user's own bin and XDG data directories
LOCAL_BINDIR  ?= $(HOME)/bin
LOCAL_DATADIR ?= $(or $(XDG_DATA_HOME),$(HOME)/.local/share)

# =============================================================================
# Tools
# =============================================================================

CC         ?= gcc
AR         ?= ar
PKG_CONFIG ?= pkg-config
INSTALL    ?= install

# `install -D` with a mode, creating parent directories
INSTALL_FILE = $(INSTALL) -D -m

# =============================================================================
# Vendored dependencies (git submodules under deps/)
# =============================================================================

DEPS_DIR      := $(PROJECT_ROOT)/deps
LIBREGNUM_DIR ?= $(DEPS_DIR)/libregnum
YAMLGLIB_DIR  ?= $(DEPS_DIR)/yaml-glib
CRISPY_DIR    ?= $(DEPS_DIR)/crispy
TALLOW_DIR    ?= $(DEPS_DIR)/tallow
HTMX_DIR      ?= $(DEPS_DIR)/htmx-glib
# graylib (raylib's GObject wrapper) is libregnum's own submodule
GRAYLIB_DIR   ?= $(LIBREGNUM_DIR)/deps/graylib

# Deps are always built release with sanitizers off, except libregnum which
# follows DEBUG so engine code can be stepped through in gdb.
LRG_BUILDDIR := $(LIBREGNUM_DIR)/build/$(BUILD_TYPE)
LRG_LIBDIR   := $(LRG_BUILDDIR)/lib
LRG_SHARED   := $(LRG_LIBDIR)/liblibregnum.so.0.0.0

# Flags forwarded to the libregnum sub-make.  Our yaml-glib and crispy
# replace libregnum's vendored copies so exactly one of each is linked.
# tallow: only libtallow-suet (and the libtallow-rt it links), built in its
# own tree; tallow computers run on it.  Release, like the other deps.
TALLOW_BUILDDIR := $(TALLOW_DIR)/build/release
TALLOW_CFLAGS   := -isystem $(TALLOW_DIR)/src/libtallow-suet -isystem $(TALLOW_DIR)/src/runtime
TALLOW_LIBS     := -L$(TALLOW_BUILDDIR) -ltallow-suet-1.0 -ltallow-rt-1.0 -Wl,-rpath,$(TALLOW_BUILDDIR)

# htmx-glib: the web portal's router, sessions, CSRF and templates, linked
# statically into liblibrecraft (release, like the other deps).
HTMX_BUILDDIR := $(HTMX_DIR)/build/release
HTMX_CFLAGS   := -isystem $(HTMX_DIR)/src -isystem $(HTMX_BUILDDIR)
HTMX_LIBS     := $(HTMX_BUILDDIR)/libhtmx-glib-1.0.a

# (libregnum itself is built without them: only its submodules are used)
AIGLIB_DIR    ?= $(LIBREGNUM_DIR)/deps/ai-glib
MCPGLIB_DIR   ?= $(LIBREGNUM_DIR)/deps/mcp-glib
ifeq ($(AI),1)
AI_CFLAGS := -DCRAFT_HAVE_AI=1 -isystem $(AIGLIB_DIR)/src -isystem $(AIGLIB_DIR)/build/release -isystem $(MCPGLIB_DIR)/src
AI_LIBS   := $(AIGLIB_DIR)/build/release/libai-glib-1.0.a $(MCPGLIB_DIR)/build/libmcp-glib-1.0.a
endif

LRG_MAKE_FLAGS := DEBUG=$(DEBUG) STEAM=0 CAD=0 MCP=0 AI=0 \
	BUILD_GIR=0 BUILD_EXAMPLES=0 BUILD_TESTS=0 \
	GRAYLIB_DIR=$(GRAYLIB_DIR) YAMLGLIB_DIR=$(YAMLGLIB_DIR) CRISPY_DIR=$(CRISPY_DIR)

# =============================================================================
# pkg-config dependencies
# =============================================================================

DEPS_REQUIRED := glib-2.0 gobject-2.0 gio-2.0 gio-unix-2.0 gmodule-2.0 \
	json-glib-1.0 yaml-0.1 libdex-1 zlib luajit libarchive libsoup-3.0 \
	libffi girepository-2.0

ifeq ($(AI),1)
DEPS_REQUIRED += libxml-2.0 gstreamer-1.0 gstreamer-app-1.0
endif

probe = $(shell $(PKG_CONFIG) --exists $(1) 2>/dev/null && echo 1 || echo 0)

ifneq ($(filter-out help list-deps install-deps clean clean-all clean-deps,$(or $(MAKECMDGOALS),all)),)
$(foreach d,$(DEPS_REQUIRED),$(if $(filter 1,$(call probe,$(d))),,$(error Missing dependency: $(d) (run `make list-deps` for the package names))))
endif

DEP_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(DEPS_REQUIRED) 2>/dev/null)
DEP_LIBS   := $(shell $(PKG_CONFIG) --libs $(DEPS_REQUIRED) 2>/dev/null)

# libregnum guards optional scripting backends in <libregnum.h> with
# LRG_HAS_* defines; mirror its probes so we see the same headers.
HAS_GI     := $(call probe,girepository-2.0)
HAS_CRISPY := $(if $(wildcard $(CRISPY_DIR)/src/crispy.h),1,0)

LRG_FEATURE_CFLAGS := -DLRG_HAS_LUAJIT=1
LRG_FEATURE_LIBS   :=
ifeq ($(HAS_CRISPY),1)
LRG_FEATURE_CFLAGS += -DLRG_HAS_CRISPY=1
endif
ifeq ($(HAS_GI),1)
LRG_FEATURE_CFLAGS += -DLRG_HAS_GI=1 $(shell $(PKG_CONFIG) --cflags girepository-2.0)
LRG_FEATURE_LIBS   += $(shell $(PKG_CONFIG) --libs girepository-2.0)
endif

# =============================================================================
# Compiler flags
# =============================================================================

CSTD := -std=gnu89

# Zero warnings: every warning is an error.  Never add -Wno-* to silence one.
WARN_CFLAGS := -Wall -Wextra -Werror
WARN_CFLAGS += -Wformat=2 -Wformat-security
WARN_CFLAGS += -Wnull-dereference
WARN_CFLAGS += -Wstrict-prototypes -Wmissing-prototypes
WARN_CFLAGS += -Wold-style-definition
WARN_CFLAGS += -Wdeclaration-after-statement

ifeq ($(DEBUG),1)
OPT_CFLAGS := -g3 -O0 -DCRAFT_DEBUG=1
else
OPT_CFLAGS := -O2 -g -DNDEBUG
endif

# Floating point must not be contracted: worldgen is shared with
# libregnum's deterministic generator and must agree across x86-64/aarch64.
OPT_CFLAGS += -ffp-contract=off

SAN_FLAGS :=
ifeq ($(DEBUG),1)
ifeq ($(ASAN),1)
SAN_FLAGS += -fsanitize=address -fno-omit-frame-pointer
endif
ifeq ($(UBSAN),1)
SAN_FLAGS += -fsanitize=undefined
endif
endif

# Engine headers come in with -isystem: their diagnostics are libregnum's
# to fix upstream, not ours to suppress.
LRG_CFLAGS := -isystem $(LIBREGNUM_DIR)/src \
	-isystem $(LRG_BUILDDIR)/include \
	-isystem $(GRAYLIB_DIR)/src \
	-isystem $(GRAYLIB_DIR)/deps/raylib/src \
	-isystem $(YAMLGLIB_DIR)/src \
	-isystem $(CRISPY_DIR)/src

DEFINE_CFLAGS := -D_GNU_SOURCE \
	-DG_LOG_USE_STRUCTURED \
	-DCRAFT_DATADIR=\"$(DATADIR)/librecraft\" \
	-DCRAFT_SYSCONFDIR=\"$(SYSCONFDIR)\" \
	-DCRAFT_SOURCE_DATADIR=\"$(PROJECT_ROOT)/data\"

CFLAGS_INC := -I$(PROJECT_ROOT)/src -I$(PROJECT_ROOT)/src/client -I$(PROJECT_ROOT)/$(OUTDIR)/include

BASE_CFLAGS := $(CSTD) $(WARN_CFLAGS) $(OPT_CFLAGS) $(SAN_FLAGS) \
	$(DEFINE_CFLAGS) $(CFLAGS_INC) $(LRG_CFLAGS) $(TALLOW_CFLAGS) $(HTMX_CFLAGS) $(AI_CFLAGS) $(LRG_FEATURE_CFLAGS) $(DEP_CFLAGS)

LIB_CFLAGS    := $(BASE_CFLAGS) -fPIC -DLIBRECRAFT_COMPILATION -DG_LOG_DOMAIN=\"Librecraft\"
CLIENT_CFLAGS := $(BASE_CFLAGS) -fPIC -DLIBRECRAFT_COMPILATION -DG_LOG_DOMAIN=\"Librecraft-Client\"
BIN_CFLAGS    := $(BASE_CFLAGS) -DG_LOG_DOMAIN=\"Librecraft\"

# libregnum is linked shared so runtime-compiled crispy mods resolve engine
# symbols (lrg_*, grl_*) from the one copy the game uses.
LRG_LIBS := -L$(LRG_LIBDIR) -llibregnum -Wl,-rpath,$(LRG_LIBDIR)

LIB_LIBS := $(HTMX_LIBS) $(AI_LIBS) $(LRG_LIBS) $(TALLOW_LIBS) $(LRG_FEATURE_LIBS) $(DEP_LIBS) -lm

# Executables export their symbols so crispy mods can call back into the host.
EXE_LDFLAGS := $(SAN_FLAGS) -Wl,--export-dynamic

# =============================================================================
# Outputs
# =============================================================================

LIB_NAME         := liblibrecraft
LIB_SHARED       := $(OUTDIR)/$(LIB_NAME).so.$(VERSION)
LIB_SONAME       := $(LIB_NAME).so.$(SO_VERSION)
LIB_DEVLINK      := $(LIB_NAME).so
LIB_STATIC       := $(OUTDIR)/$(LIB_NAME).a

CLIENT_LIB_NAME    := liblibrecraft-client
CLIENT_LIB_SHARED  := $(OUTDIR)/$(CLIENT_LIB_NAME).so.$(VERSION)
CLIENT_LIB_SONAME  := $(CLIENT_LIB_NAME).so.$(SO_VERSION)
CLIENT_LIB_DEVLINK := $(CLIENT_LIB_NAME).so

CLIENT_BIN  := $(OUTDIR)/librecraft
SERVER_BIN  := $(OUTDIR)/librecraft-server
EDITOR_MOD  := $(OUTDIR)/librecraft-editor.so
GENCONFIG   := $(OUTDIR)/craft-genconfig
PC_FILE     := $(OUTDIR)/librecraft-$(API_VERSION).pc

OBJ_DIRS_STAMP    := $(OUTDIR)/.dirs
BUILD_FLAGS_STAMP := $(OUTDIR)/.flags
