# Makefile - librecraft: a voxel sandbox game (liblibrecraft, the client and the server)
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# `make` builds libregnum and librecraft; `make tests` builds and runs the
# hermetic suite; `make help` lists every target.

ifneq ($(filter install-deps list-deps distrobox,$(MAKECMDGOALS)),)
# install-deps, list-deps and distrobox run before the rest of the build is read: they
# exist precisely for a machine that cannot build yet.
.PHONY: install-deps  ## Install build packages (fedora/debian/arch; refuses on ostree hosts)
install-deps:
	bash tools/librecraft-install-deps.sh install $(DISTRO)
.PHONY: list-deps  ## Print the build packages for this (or DISTRO=) distribution
list-deps:
	bash tools/librecraft-install-deps.sh list $(DISTRO)
.PHONY: distrobox  ## Build in a distrobox (BOX=games, made from IMAGE= if missing: Fedora 45; JOBS=, DISTROBOX_ARGS=)
distrobox:
	@bash tools/librecraft-distrobox.sh $(if $(BOX),--box "$(BOX)") $(if $(IMAGE),--image "$(IMAGE)") $(if $(JOBS),--jobs "$(JOBS)") $(DISTROBOX_ARGS)
else

include config.mk

.DEFAULT_GOAL := all

# =============================================================================
# Sources
# =============================================================================

# The headless library: shared code and the authoritative server.  It never
# calls the renderer, so the dedicated server and server-side mods use it.
LIB_SOURCES := $(sort $(shell find src/common src/server -name '*.c' 2>/dev/null))
LIB_OBJECTS := $(patsubst src/%.c,$(OBJDIR)/lib/%.o,$(LIB_SOURCES))

# The client library: rendering, input, the HUD and the integrated server
# host.  Client-side mods use it.
CLIENT_LIB_SOURCES := $(sort $(shell find src/client -name '*.c' 2>/dev/null))
CLIENT_LIB_OBJECTS := $(patsubst src/%.c,$(OBJDIR)/client/%.o,$(CLIENT_LIB_SOURCES))

CLIENT_BIN_OBJECTS := $(OBJDIR)/bin/librecraft.o
SERVER_BIN_OBJECTS := $(OBJDIR)/bin/librecraft-server.o
WORLDMAP_OBJECTS   := $(OBJDIR)/bin/tools/craft-worldmap.o
WORLDMAP           := $(OUTDIR)/craft-worldmap
CTL_OBJECTS        := $(OBJDIR)/bin/tools/librecraftctl.o
CTL_BIN            := $(OUTDIR)/librecraftctl
LOADTEST_OBJECTS   := $(OBJDIR)/bin/tools/craft-loadtest.o
LOADTEST           := $(OUTDIR)/craft-loadtest
BAKEMODELS_OBJECTS := $(OBJDIR)/bin/tools/craft-bake-models.o
BAKEMODELS         := $(OUTDIR)/craft-bake-models
EDITOR_SOURCES     := $(sort $(wildcard editor/*.c))
EDITOR_OBJECTS     := $(patsubst editor/%.c,$(OBJDIR)/editor/%.o,$(EDITOR_SOURCES))

# craft-genconfig links only what the schema needs: never the embedded default
# it regenerates.
GENCONFIG_OBJECTS := $(OBJDIR)/genconfig/tools/craft-genconfig.o \
	$(OBJDIR)/genconfig/src/common/config/craft-config-schema.o \
	$(OBJDIR)/genconfig/src/common/core/craft-error.o \
	$(OBJDIR)/genconfig/src/common/core/craft-info.o

TEST_SOURCES := $(sort $(wildcard tests/test-*.c))
TEST_BINS    := $(patsubst tests/%.c,$(OUTDIR)/tests/%,$(TEST_SOURCES))
# client tests (0.34) render scenes in a window: they run under the private
# X server of libregnum's build-aux/xrun.sh, never the user's display
ifeq ($(CLIENT),1)
CLIENT_TEST_SOURCES := $(sort $(wildcard tests/client/test-*.c))
CLIENT_TEST_BINS    := $(patsubst tests/%.c,$(OUTDIR)/tests/%,$(CLIENT_TEST_SOURCES))
endif
XRUN := $(LIBREGNUM_DIR)/build-aux/xrun.sh

GEN_VERSION_H := $(OUTDIR)/include/craft-version.h
GEN_CONFIG_H  := $(OUTDIR)/include/craft-default-config.h
GEN_MODFLAGS_H := $(OUTDIR)/include/craft-mod-flags.h
GENERATED_HEADERS := $(GEN_VERSION_H) $(GEN_CONFIG_H) $(GEN_MODFLAGS_H)

# What runtime-compiled mods are built with: our headers, the engine's and
# the dependencies', without our warning policy (a mod's warnings are its own).
MOD_CFLAGS := $(CSTD) -fPIC -O2 -g -D_GNU_SOURCE $(CFLAGS_INC) $(LRG_CFLAGS) $(LRG_FEATURE_CFLAGS) $(DEP_CFLAGS)

PUBLIC_HEADERS := src/librecraft.h $(sort $(shell find src/common src/server -name '*.h' ! -name '*-private.h' 2>/dev/null))
CLIENT_PUBLIC_HEADERS := $(sort $(shell find src/client -name '*.h' ! -name '*-private.h' 2>/dev/null))

BINS := $(SERVER_BIN) $(CTL_BIN)
ifeq ($(CLIENT),1)
BINS += $(CLIENT_BIN)
endif
ifeq ($(EDITOR_MODULE),1)
ifeq ($(CLIENT),1)
BINS += $(EDITOR_MOD)
endif
endif

# =============================================================================
# Targets
# =============================================================================

.PHONY: all  ## Build libregnum, the libraries, the client, the server and the editor module
all: deps lib $(BINS)

# libregnum decides its own incrementality; command-line variables must not
# leak through MAKEFLAGS into its vendored sub-makes, LRG_MAKE_FLAGS passes
# what it needs.
.PHONY: deps  ## Build the vendored libregnum (with our yaml-glib and crispy), tallow's libtallow-suet and htmx-glib
deps: MAKEOVERRIDES :=
deps:
	@test -f $(GRAYLIB_DIR)/Makefile || \
		{ echo "graylib missing: run 'git submodule update --init --recursive'"; exit 1; }
	@echo "  MAKE    libregnum"
	@$(MAKE) --no-print-directory -C $(LIBREGNUM_DIR) $(LRG_MAKE_FLAGS) deps >/dev/null
	@$(MAKE) --no-print-directory -C $(LIBREGNUM_DIR) $(LRG_MAKE_FLAGS) lib >/dev/null
	@test -f $(TALLOW_DIR)/Makefile || \
		{ echo "tallow missing: run 'git submodule update --init deps/tallow'"; exit 1; }
	@echo "  MAKE    tallow (libtallow-suet)"
	@$(MAKE) --no-print-directory -C $(TALLOW_DIR) suet >/dev/null
	@test -f $(HTMX_DIR)/Makefile || \
		{ echo "htmx-glib missing: run 'git submodule update --init deps/htmx-glib'"; exit 1; }
	@echo "  MAKE    htmx-glib (static)"
	@$(MAKE) --no-print-directory -C $(HTMX_DIR) DEBUG=0 ASAN=0 UBSAN=0 static >/dev/null
ifeq ($(AI),1)
	@test -f $(AIGLIB_DIR)/deps/mcp-glib/Makefile || \
		{ echo "ai-glib missing: run 'git submodule update --init --recursive', or build with AI=0"; exit 1; }
	@echo "  MAKE    mcp-glib and ai-glib (static)"
	@$(MAKE) --no-print-directory -C $(MCPGLIB_DIR) DEBUG=0 build/libmcp-glib-1.0.a >/dev/null
	@$(MAKE) --no-print-directory -C $(AIGLIB_DIR) DEBUG=0 static >/dev/null
endif

.PHONY: lib  ## Build liblibrecraft (and liblibrecraft-client with CLIENT=1)
lib: $(GENERATED_HEADERS) $(LIB_SHARED) $(PC_FILE) $(if $(filter 1,$(CLIENT)),$(CLIENT_LIB_SHARED))

.PHONY: client  ## Build the game client (librecraft)
client: deps lib $(CLIENT_BIN)

.PHONY: server  ## Build the dedicated server (librecraft-server)
server: deps lib $(SERVER_BIN)

.PHONY: worldmap  ## Build craft-worldmap, which renders a biome map of a seed (tuning tool)
worldmap: deps lib $(WORLDMAP)

.PHONY: loadtest  ## Build craft-loadtest and run it (LOAD_ARGS="-p 50 -t 30"): tick times with many players
loadtest: deps lib $(LOADTEST)
	$(LOADTEST) $(LOAD_ARGS)

.PHONY: models  ## Bake data/models/src/*.mesh.yaml into data/models (only after changing one; the results are committed)
models: deps lib $(BAKEMODELS)
	@LIBRECRAFT_DATADIR=$(PROJECT_ROOT)/data $(BAKEMODELS)

.PHONY: check-mod  ## Check a mod without playing: make check-mod MOD=mods/my_mod
check-mod: server
	@test -n "$(MOD)" || { echo "usage: make check-mod MOD=mods/my_mod"; exit 1; }
	@LIBRECRAFT_DATADIR=$(PROJECT_ROOT)/data $(SERVER_BIN) --check-mod "$(MOD)"

.PHONY: editor-module  ## Build the lrgeditor module (librecraft-editor.so)
editor-module: deps lib $(EDITOR_MOD)

.PHONY: lrgeditor  ## Build libregnum's lrgeditor, which opens librecraft worlds with the module
lrgeditor: MAKEOVERRIDES :=
lrgeditor: deps
	@$(MAKE) --no-print-directory -C $(LIBREGNUM_DIR) $(LRG_MAKE_FLAGS) lrgeditor

# ── generated headers ───────────────────────────────────────────────────────

$(GEN_VERSION_H): src/craft-version.h.in config.mk | $(OBJ_DIRS_STAMP)
	@sed -e 's/@VERSION_MAJOR@/$(VERSION_MAJOR)/' -e 's/@VERSION_MINOR@/$(VERSION_MINOR)/' \
		-e 's/@VERSION_MICRO@/$(VERSION_MICRO)/' -e 's/@VERSION@/$(VERSION)/' $< > $@

$(GEN_MODFLAGS_H): config.mk Makefile | $(OBJ_DIRS_STAMP)
	@echo '/* generated by the Makefile; do not edit */' > $@
	@printf '#define CRAFT_MOD_CFLAGS "%s"\n' '$(subst ",\",$(MOD_CFLAGS))' >> $@

# The default config is embedded as a C string: every line quoted, with
# backslashes and double quotes escaped.
$(GEN_CONFIG_H): data/default-config.yaml | $(OBJ_DIRS_STAMP)
	@echo '/* generated from data/default-config.yaml; do not edit */' > $@
	@echo 'static const gchar craft_default_config_yaml[] =' >> $@
	@sed 's/\\/\\\\/g; s/"/\\"/g; s/^/"/; s/$$/\\n"/' $< >> $@
	@echo ';' >> $@

# A fresh checkout always has the file; this only bootstraps a deleted one.
data/default-config.yaml: | $(GENCONFIG)
	$(GENCONFIG) --yaml $@

$(GENCONFIG): $(GENCONFIG_OBJECTS)
	$(CC) $(EXE_LDFLAGS) -o $@ $^ $(DEP_LIBS)

.PHONY: config-files  ## Regenerate data/default-config.yaml and docs/configuration/options.org from the schema
config-files: $(GENCONFIG)
	$(GENCONFIG) --yaml data/default-config.yaml --org docs/configuration/options.org

# ── libraries ───────────────────────────────────────────────────────────────

$(LIB_SHARED): $(LIB_OBJECTS)
	$(CC) -shared -Wl,-soname,$(LIB_SONAME) $(SAN_FLAGS) -o $@ $^ $(LIB_LIBS)
	@ln -sf $(notdir $@) $(OUTDIR)/$(LIB_SONAME)
	@ln -sf $(LIB_SONAME) $(OUTDIR)/$(LIB_DEVLINK)

$(CLIENT_LIB_SHARED): $(CLIENT_LIB_OBJECTS) $(LIB_SHARED)
	$(CC) -shared -Wl,-soname,$(CLIENT_LIB_SONAME) $(SAN_FLAGS) -o $@ $(CLIENT_LIB_OBJECTS) \
		-L$(OUTDIR) -llibrecraft $(LIB_LIBS)
	@ln -sf $(notdir $@) $(OUTDIR)/$(CLIENT_LIB_SONAME)
	@ln -sf $(CLIENT_LIB_SONAME) $(OUTDIR)/$(CLIENT_LIB_DEVLINK)

$(PC_FILE): librecraft.pc.in config.mk | $(OBJ_DIRS_STAMP)
	@sed -e 's|@PREFIX@|$(PREFIX)|' -e 's|@LIBDIR@|$(LIBDIR)|' -e 's|@INCLUDEDIR@|$(INCLUDEDIR)|' \
		-e 's|@VERSION@|$(VERSION)|' -e 's|@API_VERSION@|$(API_VERSION)|' $< > $@

# ── programs ────────────────────────────────────────────────────────────────

# Runtime search path: next to the binary (the build tree, install-local's
# private lib directory), then a system install's LIBDIR and its private
# librecraft directory (which holds liblibregnum).  libregnum's absolute
# build-tree rpath (LRG_LIBS) comes last, for uninstalled dev runs.
RPATH_ORIGIN := $$ORIGIN
RPATH_FLAGS := -Wl,-rpath,'$(RPATH_ORIGIN)' -Wl,-rpath,'$(RPATH_ORIGIN)/../lib64' \
	-Wl,-rpath,'$(RPATH_ORIGIN)/../lib64/librecraft' -Wl,-rpath,'$(RPATH_ORIGIN)/../lib/librecraft'

$(SERVER_BIN): $(SERVER_BIN_OBJECTS) $(LIB_SHARED)
	$(CC) $(EXE_LDFLAGS) -o $@ $(SERVER_BIN_OBJECTS) $(RPATH_FLAGS) \
		-L$(OUTDIR) -llibrecraft $(LIB_LIBS)

$(WORLDMAP): $(WORLDMAP_OBJECTS) $(LIB_SHARED)
	$(CC) $(EXE_LDFLAGS) -o $@ $(WORLDMAP_OBJECTS) $(RPATH_FLAGS) \
		-L$(OUTDIR) -llibrecraft $(LIB_LIBS)

$(CTL_BIN): $(CTL_OBJECTS) $(LIB_SHARED)
	$(CC) $(EXE_LDFLAGS) -o $@ $(CTL_OBJECTS) $(RPATH_FLAGS) \
		-L$(OUTDIR) -llibrecraft $(LIB_LIBS)

$(LOADTEST): $(LOADTEST_OBJECTS) $(LIB_SHARED)
	$(CC) $(EXE_LDFLAGS) -o $@ $(LOADTEST_OBJECTS) $(RPATH_FLAGS) \
		-L$(OUTDIR) -llibrecraft $(LIB_LIBS)

$(BAKEMODELS): $(BAKEMODELS_OBJECTS) $(LIB_SHARED)
	$(CC) $(EXE_LDFLAGS) -o $@ $(BAKEMODELS_OBJECTS) $(RPATH_FLAGS) \
		-L$(OUTDIR) -llibrecraft $(LIB_LIBS)

$(CLIENT_BIN): $(CLIENT_BIN_OBJECTS) $(CLIENT_LIB_SHARED) $(LIB_SHARED)
	$(CC) $(EXE_LDFLAGS) -o $@ $(CLIENT_BIN_OBJECTS) $(RPATH_FLAGS) \
		-L$(OUTDIR) -llibrecraft-client -llibrecraft $(LIB_LIBS)

$(EDITOR_MOD): $(EDITOR_OBJECTS) $(CLIENT_LIB_SHARED) $(LIB_SHARED)
	$(CC) -shared $(SAN_FLAGS) -o $@ $(EDITOR_OBJECTS) -Wl,-rpath,'$(abspath $(OUTDIR))' \
		-L$(OUTDIR) -llibrecraft-client -llibrecraft $(LIB_LIBS)

# ── tests ───────────────────────────────────────────────────────────────────

.PHONY: tests  ## Build and run the hermetic test suite
tests: deps lib $(TEST_BINS) $(CLIENT_TEST_BINS)
	@failed=0; for t in $(TEST_BINS); do \
		echo "  TEST    $$(basename $$t)"; \
		LIBRECRAFT_DATADIR=$(PROJECT_ROOT)/data CRAFT_TEST_SOURCE_DIR=$(PROJECT_ROOT) LIBRECRAFT_CONFIG=/nonexistent/config.yaml XDG_DATA_HOME=$(abspath $(OUTDIR))/tests/data-home \
			G_DEBUG=fatal-criticals $$t -q || failed=1; \
	done; \
	for t in $(CLIENT_TEST_BINS); do \
		echo "  TEST    $$(basename $$t) (client, private X server)"; \
		LIBRECRAFT_DATADIR=$(PROJECT_ROOT)/data CRAFT_TEST_SOURCE_DIR=$(PROJECT_ROOT) LIBRECRAFT_CONFIG=/nonexistent/config.yaml XDG_DATA_HOME=$(abspath $(OUTDIR))/tests/data-home \
			SDL_AUDIODRIVER=dummy ALSOFT_DRIVERS=null $(XRUN) $$t -q || failed=1; \
	done; \
	if [ $$failed -ne 0 ]; then echo "tests: FAILED"; exit 1; fi; echo "tests: all passed"

.PHONY: test  ## Alias of tests
test: tests

# ── install ─────────────────────────────────────────────────────────────────

# The desktop entry with @BIN@ replaced by the absolute path of the
# installed client; a path holding a character Exec= would need escaped is
# refused rather than half-escaped.
define craft_desktop_file
	@bin=$(1); case "$$bin" in *[\"\`\$$\\%]*) echo "refusing desktop file for $$bin" >&2; exit 1;; esac; \
	mkdir -p "$$(dirname $(2))"; \
	sed "s|@BIN@|$$bin|" data/org.librecraft.Librecraft.desktop.in > $(2).tmp && mv -f $(2).tmp $(2)
endef

# Refresh the hicolor icon cache under $(1) after adding or removing an icon.
define craft_icon_cache
	-@dir="$(1)/icons/hicolor"; [ -d "$$dir" ] || exit 0; touch "$$dir"; \
	if [ -f "$$dir/icon-theme.cache" ]; then \
		for t in gtk4-update-icon-cache gtk-update-icon-cache; do \
			command -v $$t >/dev/null 2>&1 && { $$t -q -f -t "$$dir" || true; break; }; \
		done; \
	fi
endef

# What install-local puts under LOCAL_DATADIR/librecraft (one list so
# uninstall-local removes exactly that).
LOCAL_GAME_DIR := $(LOCAL_DATADIR)/librecraft
LOCAL_LIBDIR   := $(LOCAL_GAME_DIR)/lib

.PHONY: install-local  ## Install for this user only: LOCAL_BINDIR (~/bin) and LOCAL_DATADIR (~/.local/share)
install-local: all
	install -d "$(LOCAL_BINDIR)" "$(LOCAL_LIBDIR)"
	install -m 0755 $(LIB_SHARED) "$(LOCAL_LIBDIR)/"
	ln -sf $(notdir $(LIB_SHARED)) "$(LOCAL_LIBDIR)/$(LIB_SONAME)"
	install -m 0755 $(LRG_SHARED) "$(LOCAL_LIBDIR)/liblibregnum.so.0"
	install -m 0755 $(TALLOW_BUILDDIR)/libtallow-suet-1.0.so "$(LOCAL_LIBDIR)/libtallow-suet-1.0.so.0"
	install -m 0755 $(TALLOW_BUILDDIR)/libtallow-rt-1.0.so "$(LOCAL_LIBDIR)/libtallow-rt-1.0.so.0"
	@# tallow computers compile against tallow's standard library
	cd $(TALLOW_DIR)/std && find . -type f -exec $(INSTALL_FILE) 0644 {} "$(LOCAL_GAME_DIR)/tallow-std/{}" \;
ifeq ($(CLIENT),1)
	install -m 0755 $(CLIENT_LIB_SHARED) "$(LOCAL_LIBDIR)/"
	ln -sf $(notdir $(CLIENT_LIB_SHARED)) "$(LOCAL_LIBDIR)/$(CLIENT_LIB_SONAME)"
endif
	@# binaries live beside the libraries (their rpath is $$ORIGIN); bin gets wrappers
	install -m 0755 $(SERVER_BIN) "$(LOCAL_LIBDIR)/librecraft-server"
	$(call craft_wrapper,$(LOCAL_LIBDIR)/librecraft-server,$(LOCAL_BINDIR)/librecraft-server,$(LOCAL_GAME_DIR))
	install -m 0755 $(CTL_BIN) "$(LOCAL_LIBDIR)/librecraftctl"
	$(call craft_wrapper,$(LOCAL_LIBDIR)/librecraftctl,$(LOCAL_BINDIR)/librecraftctl,$(LOCAL_GAME_DIR))
ifeq ($(CLIENT),1)
	install -m 0755 $(CLIENT_BIN) "$(LOCAL_LIBDIR)/librecraft"
	$(call craft_wrapper,$(LOCAL_LIBDIR)/librecraft,$(LOCAL_BINDIR)/librecraft,$(LOCAL_GAME_DIR))
ifeq ($(EDITOR_MODULE),1)
	install -m 0755 $(EDITOR_MOD) "$(LOCAL_LIBDIR)/librecraft-editor.so"
	$(call craft_editor_wrapper,$(LOCAL_LIBDIR)/librecraft-editor.so,$(LOCAL_BINDIR)/lrgeditor-librecraft,$(LOCAL_GAME_DIR))
endif
endif
	cd data && find . -type f ! -name '*.in' -exec $(INSTALL_FILE) 0644 {} "$(LOCAL_GAME_DIR)/{}" \;
ifeq ($(CLIENT),1)
	$(call craft_desktop_file,"$$(CDPATH= cd -- "$(LOCAL_BINDIR)" && pwd -P)/librecraft",$(LOCAL_DATADIR)/applications/org.librecraft.Librecraft.desktop)
	$(INSTALL_FILE) 0644 data/icons/librecraft-256.png "$(LOCAL_DATADIR)/icons/hicolor/256x256/apps/org.librecraft.Librecraft.png"
	$(call craft_icon_cache,$(LOCAL_DATADIR))
	-@command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database -q "$(LOCAL_DATADIR)/applications" || true
endif
	@echo "install-local: $(LOCAL_BINDIR)/librecraft, $(LOCAL_BINDIR)/librecraft-server, data in $(LOCAL_GAME_DIR)"

.PHONY: install-mods-local  ## Install the example mods to ~/.local/share/librecraft/mods (on; the Mods screen or server.mods.disabled switch them off)
install-mods-local:
	@if [ -d mods ]; then cd mods && find . -type f -exec $(INSTALL_FILE) 0644 {} "$(LOCAL_GAME_DIR)/mods/{}" \; ; fi
	@echo "install-mods-local: example mods are in $(LOCAL_GAME_DIR)/mods"

.PHONY: uninstall-local  ## Remove what install-local put in LOCAL_BINDIR and LOCAL_DATADIR
uninstall-local:
	rm -f "$(LOCAL_BINDIR)/librecraft" "$(LOCAL_BINDIR)/librecraft-server" "$(LOCAL_BINDIR)/librecraftctl" "$(LOCAL_BINDIR)/lrgeditor-librecraft" \
		"$(LOCAL_DATADIR)/applications/org.librecraft.Librecraft.desktop" \
		"$(LOCAL_DATADIR)/icons/hicolor/256x256/apps/org.librecraft.Librecraft.png"
	@# the game directory minus saves and mods, which are the user's own
	@if [ -d "$(LOCAL_GAME_DIR)" ]; then \
		find "$(LOCAL_GAME_DIR)" -mindepth 1 -maxdepth 1 ! -name saves ! -name mods -exec rm -rf {} + ; \
		rmdir "$(LOCAL_GAME_DIR)" 2>/dev/null || true; fi
	$(call craft_icon_cache,$(LOCAL_DATADIR))
	-@command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database -q "$(LOCAL_DATADIR)/applications" || true

# A wrapper script in bin that runs the real binary with the data directory
# it was installed with.  $(1) binary, $(2) wrapper, $(3) data directory.
define craft_wrapper
	@printf '%s\n' '#!/usr/bin/env bash' '# installed by librecraft make install-local' \
		'export LIBRECRAFT_DATADIR="$${LIBRECRAFT_DATADIR:-$(3)}"' 'exec "$(1)" "$$@"' > "$(2)"
	@chmod 0755 "$(2)"
endef

# lrgeditor with the librecraft module; lrgeditor must be on PATH (make
# lrgeditor builds it in deps/libregnum).
define craft_editor_wrapper
	@printf '%s\n' '#!/usr/bin/env bash' '# installed by librecraft make install-local' \
		'export LIBRECRAFT_DATADIR="$${LIBRECRAFT_DATADIR:-$(3)}"' \
		'exec "$${LRGEDITOR:-lrgeditor}" --module "$(1)" "$$@"' > "$(2)"
	@chmod 0755 "$(2)"
endef

.PHONY: install  ## Install binaries, libraries, headers, .pc and data under PREFIX (DESTDIR honoured)
install: all
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(LIBDIR) $(DESTDIR)$(PKGCONFIGDIR) \
		$(DESTDIR)$(INCLUDEDIR)/librecraft-$(API_VERSION) $(DESTDIR)$(DATADIR)/librecraft
	install -m 0755 $(SERVER_BIN) $(CTL_BIN) $(DESTDIR)$(BINDIR)/
	install -m 0755 $(LIB_SHARED) $(DESTDIR)$(LIBDIR)/
	ln -sf $(notdir $(LIB_SHARED)) $(DESTDIR)$(LIBDIR)/$(LIB_SONAME)
	ln -sf $(LIB_SONAME) $(DESTDIR)$(LIBDIR)/$(LIB_DEVLINK)
	$(INSTALL_FILE) 0755 $(LRG_SHARED) $(DESTDIR)$(LIBDIR)/librecraft/liblibregnum.so.0
	$(INSTALL_FILE) 0755 $(TALLOW_BUILDDIR)/libtallow-suet-1.0.so $(DESTDIR)$(LIBDIR)/librecraft/libtallow-suet-1.0.so.0
	$(INSTALL_FILE) 0755 $(TALLOW_BUILDDIR)/libtallow-rt-1.0.so $(DESTDIR)$(LIBDIR)/librecraft/libtallow-rt-1.0.so.0
	cd $(TALLOW_DIR)/std && find . -type f -exec $(INSTALL_FILE) 0644 {} $(DESTDIR)$(DATADIR)/librecraft/tallow-std/{} \;
ifeq ($(CLIENT),1)
	install -m 0755 $(CLIENT_BIN) $(DESTDIR)$(BINDIR)/
	install -m 0755 $(CLIENT_LIB_SHARED) $(DESTDIR)$(LIBDIR)/
	ln -sf $(notdir $(CLIENT_LIB_SHARED)) $(DESTDIR)$(LIBDIR)/$(CLIENT_LIB_SONAME)
	ln -sf $(CLIENT_LIB_SONAME) $(DESTDIR)$(LIBDIR)/$(CLIENT_LIB_DEVLINK)
ifeq ($(EDITOR_MODULE),1)
	install -m 0755 $(EDITOR_MOD) $(DESTDIR)$(LIBDIR)/librecraft/librecraft-editor.so
endif
	$(call craft_desktop_file,$(BINDIR)/librecraft,$(DESTDIR)$(DATADIR)/applications/org.librecraft.Librecraft.desktop)
	$(INSTALL_FILE) 0644 data/icons/librecraft-256.png $(DESTDIR)$(DATADIR)/icons/hicolor/256x256/apps/org.librecraft.Librecraft.png
endif
	install -m 0644 $(PC_FILE) $(DESTDIR)$(PKGCONFIGDIR)/
	cd src && for h in $(patsubst src/%,%,$(PUBLIC_HEADERS) $(CLIENT_PUBLIC_HEADERS)); do \
		$(INSTALL_FILE) 0644 $$h $(DESTDIR)$(INCLUDEDIR)/librecraft-$(API_VERSION)/$$h; done
	install -m 0644 $(GEN_VERSION_H) $(DESTDIR)$(INCLUDEDIR)/librecraft-$(API_VERSION)/
	cd data && find . -type f ! -name '*.in' -exec $(INSTALL_FILE) 0644 {} $(DESTDIR)$(DATADIR)/librecraft/{} \;

.PHONY: uninstall  ## Remove what install put under PREFIX
uninstall:
	rm -f $(DESTDIR)$(BINDIR)/librecraft $(DESTDIR)$(BINDIR)/librecraft-server $(DESTDIR)$(BINDIR)/librecraftctl \
		$(DESTDIR)$(LIBDIR)/$(LIB_NAME).so* $(DESTDIR)$(LIBDIR)/$(CLIENT_LIB_NAME).so* \
		$(DESTDIR)$(PKGCONFIGDIR)/$(notdir $(PC_FILE)) \
		$(DESTDIR)$(DATADIR)/applications/org.librecraft.Librecraft.desktop \
		$(DESTDIR)$(DATADIR)/icons/hicolor/256x256/apps/org.librecraft.Librecraft.png
	rm -rf $(DESTDIR)$(INCLUDEDIR)/librecraft-$(API_VERSION) $(DESTDIR)$(DATADIR)/librecraft \
		$(DESTDIR)$(LIBDIR)/librecraft
	$(call craft_icon_cache,$(DESTDIR)$(DATADIR))

include rules.mk

endif
