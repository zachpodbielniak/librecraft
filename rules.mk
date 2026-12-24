# rules.mk - generic build rules for librecraft
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later

# Every object waits for `deps`: libregnum generates headers (lrg-version.h,
# grl-version.h) that ours include, and a parallel fresh build must not
# race it.
#
# The output tree; compile rules also `mkdir -p` their own directory
# (mkdir -p tolerates concurrent creation), so source directories added
# later need no Makefile change.
OBJ_DIRS := $(sort $(dir $(LIB_OBJECTS) $(CLIENT_LIB_OBJECTS) $(CLIENT_BIN_OBJECTS) \
	$(SERVER_BIN_OBJECTS) $(EDITOR_OBJECTS) $(GENCONFIG_OBJECTS))) \
	$(OUTDIR)/tests $(OUTDIR)/include

$(OBJ_DIRS_STAMP): Makefile config.mk $(BUILD_FLAGS_STAMP)
	@mkdir -p $(OBJ_DIRS)
	@touch $@

# Objects rebuild when the flags change, not only when sources do.
.PHONY: FORCE
FORCE:

$(BUILD_FLAGS_STAMP): FORCE
	@mkdir -p $(OUTDIR)
	@printf '%s\n' "CC=$(CC)" "LIB_CFLAGS=$(LIB_CFLAGS)" "CLIENT_CFLAGS=$(CLIENT_CFLAGS)" \
		"BIN_CFLAGS=$(BIN_CFLAGS)" "CLIENT=$(CLIENT)" "EDITOR_MODULE=$(EDITOR_MODULE)" "AI=$(AI)" > $@.tmp
	@if test -r $@ && cmp -s $@.tmp $@; then rm -f $@.tmp; else mv -f $@.tmp $@; fi

# Library objects: LIBRECRAFT_COMPILATION, never the renderer.
$(OBJDIR)/lib/%.o: src/%.c $(BUILD_FLAGS_STAMP) $(GENERATED_HEADERS) | $(OBJ_DIRS_STAMP) deps
	@echo "  CC      $<"
	@mkdir -p $(@D)
	@$(CC) $(LIB_CFLAGS) -MMD -MP -c $< -o $@

# Client library objects: may use libregnum's rendering.
$(OBJDIR)/client/%.o: src/%.c $(BUILD_FLAGS_STAMP) $(GENERATED_HEADERS) | $(OBJ_DIRS_STAMP) deps
	@echo "  CC      $<"
	@mkdir -p $(@D)
	@$(CC) $(CLIENT_CFLAGS) -MMD -MP -c $< -o $@

# Program objects: public headers only.
$(OBJDIR)/bin/tools/%.o: tools/%.c $(BUILD_FLAGS_STAMP) $(GENERATED_HEADERS) | $(OBJ_DIRS_STAMP) deps
	@echo "  CC      $<"
	@mkdir -p $(@D)
	@$(CC) $(BIN_CFLAGS) -MMD -MP -c $< -o $@

$(OBJDIR)/bin/%.o: clients/%.c $(BUILD_FLAGS_STAMP) $(GENERATED_HEADERS) | $(OBJ_DIRS_STAMP) deps
	@echo "  CC      $<"
	@mkdir -p $(@D)
	@$(CC) $(BIN_CFLAGS) -MMD -MP -c $< -o $@

$(OBJDIR)/editor/%.o: editor/%.c $(BUILD_FLAGS_STAMP) $(GENERATED_HEADERS) | $(OBJ_DIRS_STAMP) deps
	@echo "  CC      $<"
	@mkdir -p $(@D)
	@$(CC) $(CLIENT_CFLAGS) -fPIC -DLRG_GAME_BUILD_MODULE=1 -DLRG_BUILD_EDITOR=1 -DLRG_BUILD_EDITOR_UI=1 $(shell $(PKG_CONFIG) --cflags json-glib-1.0) -MMD -MP -c $< -o $@

# craft-genconfig and its copy of the schema objects must not need the
# generated default config they produce, so they build in their own tree.
$(OBJDIR)/genconfig/%.o: %.c $(BUILD_FLAGS_STAMP) $(GEN_VERSION_H) | $(OBJ_DIRS_STAMP) deps
	@echo "  CC      $< (genconfig)"
	@mkdir -p $(@D)
	@$(CC) $(LIB_CFLAGS) -MMD -MP -c $< -o $@

# Tests link the shared libraries like any consumer.  Some suites test
# internals, so they get the compilation define and the private headers.
$(OUTDIR)/tests/%: tests/%.c $(LIB_SHARED) $(if $(filter 1,$(CLIENT)),$(CLIENT_LIB_SHARED)) \
		$(BUILD_FLAGS_STAMP) $(GENERATED_HEADERS) | $(OBJ_DIRS_STAMP)
	@echo "  CCLD    $<"
	@mkdir -p $(@D)
	@$(CC) $(BIN_CFLAGS) -DLIBRECRAFT_COMPILATION -Itests -MMD -MP \
		-DCRAFT_TEST_SRCDIR=\"$(PROJECT_ROOT)\" $< -o $@ \
		-Wl,-rpath,'$(abspath $(OUTDIR))' -L$(OUTDIR) \
		$(if $(filter 1,$(CLIENT)),-llibrecraft-client) -llibrecraft $(LIB_LIBS) $(SAN_FLAGS)

.PHONY: clean  ## Remove this build type's output (deps kept)
clean:
	rm -rf $(OUTDIR)

.PHONY: clean-deps  ## Clean the vendored libregnum and htmx-glib builds
clean-deps:
	-$(MAKE) --no-print-directory -C $(LIBREGNUM_DIR) clean >/dev/null 2>&1
	-$(MAKE) --no-print-directory -C $(HTMX_DIR) clean >/dev/null 2>&1

.PHONY: clean-all  ## Remove every build artifact, deps included
clean-all: clean-deps
	rm -rf $(BUILDDIR)

.PHONY: help  ## Show this help
help:
	@echo "librecraft $(VERSION) build system"
	@echo ""
	@echo "Targets:"
	@printf '  %-19s %s\n' install-deps "Install build packages (fedora/debian/arch; refuses on ostree hosts)"
	@printf '  %-19s %s\n' list-deps "Print the build packages for this (or DISTRO=) distribution"
	@awk '/^\.PHONY:/ { line = $$0; desc = ""; i = index(line, "##"); \
		if (i > 0) { desc = substr(line, i + 2); line = substr(line, 1, i - 1); \
		sub(/^[ \t]+/, "", desc); } sub(/^\.PHONY:/, "", line); \
		n = split(line, t, "[ \t]+"); \
		for (j = 1; j <= n; j++) { if (t[j] == "" || t[j] ~ /\$$/ || t[j] == "FORCE" || seen[t[j]]++) continue; \
		if (t[j] == "install-deps" || t[j] == "list-deps") continue; \
		printf "  %-19s %s\n", t[j], (desc == "" ? "(undocumented)" : desc); } }' Makefile rules.mk
	@echo ""
	@echo "Options: DEBUG=1 ASAN=1 UBSAN=1 CLIENT=0|1 EDITOR_MODULE=0|1 AI=0|1 PREFIX=/path"
	@echo "         LOCAL_BINDIR=~/bin LOCAL_DATADIR=~/.local/share LIBREGNUM_DIR=/path DISTRO=fedora|debian|arch"

-include $(shell find $(OUTDIR) -name '*.d' 2>/dev/null)

# compile_commands.json for clangd and other tooling: every source with the
# flags its rule uses.
.PHONY: compile-commands  ## Write compile_commands.json for editors (clangd)
compile-commands:
	@{ echo '['; first=1; \
	for f in $(LIB_SOURCES) $(CLIENT_LIB_SOURCES) $(wildcard clients/*.c editor/*.c tests/*.c tools/*.c); do \
		case "$$f" in src/client/*|editor/*) flags='$(CLIENT_CFLAGS) -DLRG_BUILD_EDITOR=1 -DLRG_BUILD_EDITOR_UI=1';; \
		tests/*|tools/*) flags='$(BIN_CFLAGS) -DLIBRECRAFT_COMPILATION -Itests';; clients/*) flags='$(BIN_CFLAGS)';; \
		*) flags='$(LIB_CFLAGS)';; esac; \
		[ $$first -eq 1 ] || echo ','; first=0; \
		printf '{"directory":"%s","file":"%s","command":"%s %s -c %s"}' "$(PROJECT_ROOT)" "$$f" "$(CC)" \
			"$$(printf '%s' "$$flags" | sed 's/\\/\\\\/g; s/"/\\"/g')" "$$f"; \
	done; echo; echo ']'; } > compile_commands.json
	@echo "compile-commands: compile_commands.json"
