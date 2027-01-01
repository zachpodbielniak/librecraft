# librecraft — agent guide

librecraft is a voxel sandbox game (survival/creative, monsters, industry built on oil, programmable computers, mods) written in gnu89 C on GLib/GObject, on top of the libregnum engine. License: AGPL-3.0-or-later. There is no `CLAUDE.md`; this file is the guide for every coding agent.

## Layout

```
src/librecraft.h            umbrella header of liblibrecraft (headless: shared code + server)
src/librecraft-client.h     umbrella header of liblibrecraft-client (rendering, input)
src/craft-version.h.in         version header template (generated into build/<type>/include)
src/common/core/            CraftError, version/license/data dirs (craft-info), value types and enums (craft-types)
src/common/config/          the configuration schema (single source of truth) and CraftConfig
src/common/net/             CraftPacket, CraftConnection (GInterface) + local/socket implementations, SRV-aware addresses,
                            the player's keys (craft-auth: keyring, --generate-key; on libregnum's LrgAuth*)
src/common/world/           block registry, CraftWorldGenerator, level.yaml (CraftLevelInfo), world lock, CraftWorldEdit,
                            backups (.tar.zst) and the format upgrade chain
src/common/mod/             CraftModHost and CraftMod: discovery, sides, crispy compilation, reloading, the shared-mod handshake;
                            installing from a folder or archive (craft-mod-install), a world's choices (craft-world-mods)
src/server/                 CraftServer (global tick), tick regions, sessions, block entities, machines, computers,
                            fluids (craft-fluids.c: one libregnum LrgVoxelFluidSim per region, buckets, BLOCK_STATES),
                            CraftWeb (the web listener on htmx-glib: WebSockets behind an HTTPS proxy, /api/status),
                            the web portal (CraftPortal: live map via CraftMap, chat, admin; CraftPortalAccounts)
src/client/                 CraftClient (window, player, HUD), integrated server hookup
                            craft-control*.c, craft-client-input.c: driving the game from outside (`--control`, librecraftctl, MCP), through
                            the real keys and mouse; craft-brain.c: the game playing itself (docs/control/)
clients/                    librecraft (client) and librecraft-server (dedicated) entry points
editor/                     librecraft-editor.so, the lrgeditor module (bulk world IPC methods, drawing buildings for mods)
tools/                      craft-genconfig (renders config files), librecraft-install-deps.sh,
                            librecraft-distrobox.sh (`make distrobox`),
                            craft-pack-atlas.sh (packs generated tiles/icons into data/textures),
                            craft-derive-textures.py (derives tiles/icons from existing art, free),
                            craft-worldmap.c (`make worldmap`: a biome map of a seed, for tuning),
                            craft-loadtest.c (`make loadtest`: many scripted players and where the ticks' time goes),
                            craft-bake-models.c (`make models`: data/models/src/*.mesh.yaml to .glb and icons),
                            librecraftctl.c (calls a running game's tools, and is their MCP server),
                            craft-newmod.sh (starts a mod; `make check-mod MOD=…` checks one),
                            craft-loop-crossfade.py, craft-glb-texture.py (audio loops, model textures)
data/                       default-config.yaml (generated), blocks.yaml, items.yaml, materials.yaml,
                            tags.yaml (recipe tags), loot.yaml (structure chests), jobs.yaml (what townspeople ask for on job boards),
                            mars.yaml (the lost base's log),
                            recipes/, smelting.yaml,
                            worldgen/overworld.yaml (the overworld generator), worldgen/mainline.yaml (the endless line and its stops), worldgen/*.rvgen (classic, flat),
                            compute.yaml (racks, servers, projects), ai.yaml + ai/ (AI tiers, what it is told), links.yaml (lines between worlds),
                            gplstone.yaml (what listens to signals, docs/gameplay/gplstone.org),
                            hearing.yaml (how loud guns and blasts are, what protects ears), gases.yaml (fumes, coal gas),
                            librecoin.yaml, dealers.yaml, customers.yaml, cutscenes/ (docs/modding/cutscenes.org),
                            models.yaml (which blocks are drawn as models, docs/development/models.org),
                            looks/ (the post chain of each client.graphics.quality level, .rpost), wetness.yaml (how blocks look in the rain),
                            textures/ (atlases), models/ (mob and machine .glb, src/ the text files some are baked from), sounds/, music/,
                            icons, desktop entry, web/ (the portal's templates and static files: htmx)
assets/                     manifest.yaml (provenance of generated art), src/ (the generated pieces)
mods/                       example mods, one for each thing a mod can add; test-mods loads them all
tests/                      GTest suites (hermetic; `make tests`)
docs/                       org-mode documentation, one subdirectory per topic, each with index.org
deps/                       git submodules: libregnum, yaml-glib, crispy, tallow, htmx-glib (the web portal)
```

## Build and test

- `make` builds libregnum (with our yaml-glib and crispy), tallow's libtallow-suet (`make -C deps/tallow suet`) and everything here. `make tests` builds and runs the suite. `make help` lists every target.
- Never `make -j clean all`: run `make clean` then `make`.
- Zero warnings, always (`-Wall -Wextra -Werror` and more in `config.mk`). Fix warnings in the code; never add `-Wno-*`.
- `make list-deps` prints the build packages; `make install-deps` refuses on ostree/bootc hosts (Immutablue): packages go into the image build. `make distrobox [BOX=games] [IMAGE=…]` builds a copy of the sources in a distrobox (`tools/librecraft-distrobox.sh`).
- To see a change as a player does: start a game with `--control NAME --no-audio` on the private display and drive it with `librecraftctl -s NAME` (docs/control/index.org). Server tests send packets themselves and never notice what the client does not send.
- Screenshots and anything opening a window go through `deps/libregnum/build-aux/xrun.sh` (a private Xvfb), never the user's session.
- Options: `DEBUG=1`, `ASAN=1`, `UBSAN=1`, `CLIENT=0` (server-only), `EDITOR_MODULE=0`. The editor option is deliberately not called `EDITOR` (that is the user's editor command in the environment).

## Code style

- C: `-std=gnu89`, GCC only. Declarations at block start. Tabs for indentation (4 columns). `/* */` comments only.
- Names: `lowercase_snake_case` functions and variables, `PascalCase` types, `UPPER_SNAKE_CASE` macros. Prefix `craft_` / `Craft` / `CRAFT_`.
- Function definitions use the user's layout: return type on its own line, one parameter per line, `){` on the line after the last parameter.
- Every public function has a GTK-Doc/GObject Introspection comment with ownership annotations. Every new file starts with a description comment and `SPDX-License-Identifier: AGPL-3.0-or-later`.
- Use `g_autoptr`, `g_autofree`, `g_steal_pointer`, `g_clear_*`. Every cast names its type.
- Public headers are only included through `librecraft.h` / `librecraft-client.h` (`LIBRECRAFT_INSIDE` / `LIBRECRAFT_COMPILATION` guards).
- Recoverable failures are `GError` in the `CRAFT_ERROR` domain; `g_return_*` guards are for programming errors only.
- Comments explain *why*: ownership, threads, decisions, failure behaviour. Complex functions are broken into commented steps.

## Choosing a GObject contract

| Need | Use |
|------|-----|
| Concrete object with state/signals, not meant to be subclassed | final type (`G_DECLARE_FINAL_TYPE`): CraftServer, CraftClient, CraftConfig, CraftWorldEdit |
| An extension point mods specialise | derivable/abstract type (CraftBlock, CraftItem, CraftEntity planned in M2) or a libregnum base (CraftWorldGenerator derives LrgVoxelGenerator) |
| Behaviour shared by unrelated types | GInterface with public wrappers: CraftConnection |
| Immutable value passed across threads or signals | boxed type: CraftPacket (refcounted), CraftBlockPos, CraftChunkPos, CraftLevelInfo, CraftServerTarget, CraftConfigOption |
| Meaningful observable events | signals: `CraftConfig::changed::<key>`, `CraftServer::player-joined/left/stopped`, `CraftConnection::closed` |

## Threading rules (read docs/architecture/threading.org)

- The server's global tick thread owns CraftServer's fields, sessions, regions and the section map. Region ticks run in parallel on the tick pool; each region's world shard, sessions and per-session state belong to the one thread ticking it. Never touch another region's shard.
- Data crosses threads only as immutable boxed values (packets, chunk results, chat lines) through async queues, or through the documented thread-safe objects (CraftConnection, LrgVoxelRegionStore, the pending-chunk set under its mutex).
- Look at a packet before pushing it to a queue: once pushed, the receiver may free it.
- libregnum worlds/chunks are single-owner. Moving a chunk between shards is insert + remove (keep the modified flag).
- The client is single-threaded except its connection; raylib calls only on the main thread.

## Configuration

- Add an option as one row in `src/common/config/craft-config-schema.c`, then run `make config-files` (regenerates `data/default-config.yaml` and `docs/configuration/options.org`). `test-config-schema` fails until you do.
- Never write a setting by rewriting YAML text: use `craft_config_set_*` and `craft_config_save[_async]` so comments survive and conflicts are detected.

## World data

- `data/blocks.yaml`: only append blocks (ids are positions; saves store ids). The server sends names at login and clients refuse a mismatch. A block and an item may not share a name (every block is also an item).
- What the use key does with something in the hand comes from the server (`src/server/craft-usable.c`): a block with a block entity is there by itself, one handled in `handle_use_block()` by name has to be added to its list.
- Not every block is a full cube. A block should take the shape of the thing it is: lamps, posts, floodlights, tables, rails, fences, shelves and most decorations are `shape: boxes` (a few boxes in 1/16ths, which also set where it collides and let light through), plants are `shape: cross`, and machines that need more draw a model (`data/models/`). Use a full cube only for things that really fill the cell (terrain, building materials, crates). Anything you can carry and set down again (work lights) is a block whose item keeps its state when picked up; anything that moves on its own or is towed is a vehicle, not a block.
- Things are as big as they are: what is taller than a metre gets a second block, `NAME` + `NAME_top` (the pair is found by name; `src/common/world/craft-parts.c`), a bed is `bed_foot` + `bed_head`. Generators only place the lower one. Pipes and cables have `connects:` and `reaches: true`, machines on their networks `connects:`. A former cube that players may have built into a Moon wall belongs in `data/tags.yaml: airtight`. See docs/gameplay/big-blocks.org.
- World generation (`src/common/world/craft-overworld*.c`) must stay pure: every random choice is a hash of a position and the seed, never `g_random_*`; noise comes from `craft_noise_fbm*()`, never the engine's `lrg_noise_fbm*()` (its values may change); and decorations crossing chunk borders are drawn by every chunk they touch. Retune `data/worldgen/overworld.yaml` and check with `make worldmap`. A change that alters already generated terrain for existing worlds needs a new generator kind, not an edit (old worlds keep their kind). What only looks wrong is put right when a chunk is loaded: upper halves in `craft-parts.c`, street cars and containers in `src/server/craft-wrecks.c`.
- A world directory: `level.yaml`, `regions/` (libregnum region files), `blockdata/` (block entities and block ticks), `oil.yaml` (reservoir depletion), `computers/<id>/` (computer files), `players/`, `world.rvworld` + `world.rlevel` + `editor/` (for lrgeditor), `session.lock` (one server or editor at a time).

## Save format changes

Any change to what a world directory holds bumps `CRAFT_WORLD_FORMAT_VERSION` and adds one converter from the previous format in `src/common/world/craft-world-upgrade-steps.c`, plus a fixture in `tests/test-upgrade.c`. Old worlds are backed up as `.tar.zst` and converted step by step on open; never break loading of an older format. See docs/architecture/save-format.org.

## Upstream work

Changes needed in libregnum or tallow are made in those repositories on feature branches (in their own `trees/` worktrees), with tests and docs, merged there, and then the submodule pointer is bumped here. See docs/development/upstream.org for the list.

## Workflow

- Conventional Commits (`feat(server): ...`, `fix(net): ...`). Commit only when asked.
- **Every version gets a git tag, and the tag is pushed with it.** A version is a change of `VERSION_MAJOR/MINOR/MICRO` in `config.mk` that reaches `master`. Once its commit is on `master` and its checks have passed:
  1. `git tag -a vX.Y.Z -m "librecraft X.Y.Z" -m "<the commit's subject>" <commit>`: annotated, always `v` and three numbers, on the commit that sets the version.
  2. `git push origin master`, then `git push origin refs/tags/vX.Y.Z`; `git ls-remote --tags origin` shows it.
  A tag that is pushed is never moved, deleted or forced: a mistake is the next version. No version is finished without its tag; when one is missing, add it.
- Feature and bugfix work happens in git worktrees under `./trees/`.
- Documentation (org-mode, `docs/`) changes in the same change as the code.
- Generated assets (PixelLab, Meshy) cost credits: quote the cost and get confirmation before generating; record provenance in `assets/manifest.yaml`.
