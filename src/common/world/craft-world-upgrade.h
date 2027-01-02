/* craft-world-upgrade.h - bringing old worlds up to the current save format
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_WORLD_UPGRADE_H
#define CRAFT_WORLD_UPGRADE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include <yaml-glib.h>

G_BEGIN_DECLS

/**
 * CRAFT_WORLD_FORMAT_VERSION:
 *
 * The save format this build writes.  Every incompatible change to what
 * a world directory holds bumps it and adds one upgrade step from the
 * previous version (src/common/world/craft-world-upgrade-steps.c).
 *
 * 1. librecraft 0.1.0: level.yaml without a `format` key.
 * 2. `format` in level.yaml; players carry health, food and an inventory.
 * 3. blockdata/: block entities (chests, furnaces) and pending block
 *    ticks (flowing fluids), per section of 4 x 4 chunk columns.
 * 4. oil.yaml: what has been pumped from each oil reservoir.
 * 5. computers/<id>/: the files of each computer.
 * 6. region files name their blocks (and remap by name on load); chunks
 *    may hold block states.
 * 7. level.yaml's classic generator is `classic` (was `default`); players
 *    may carry a bed `spawn`; chunks may hold the 0.15 blocks (loot chests
 *    with their loot table in the state, crops with their stage).
 * 8. fluids are simulated (0.20): a water, lava or crude oil cell holds
 *    its amount in its block state, so the old flowing blocks
 *    (water_flow_N, lava_flow_N) become water and lava holding as much as
 *    they used to look; pending block ticks are fluid cells still moving.
 * 9. electricity (0.25): the combustion generator's block entity is a
 *    power unit (kind "power_unit", its burning fuel as "heat-j"); the
 *    pumpjack's and refinery's "energy" is gone; devices may carry
 *    "setting", "on", "fuel", "fuel-mb", "charge-j" and the like.
 * 10. the oil chain of 0.26: oil.yaml may list fracked shale sectors
 *    (`shale:`), and blockdata holds plants (kind "plant": distillation
 *    columns, crackers, chemical plants, fracking rigs, disposal wells).
 * 11. global networks (0.27): networks.yaml holds every pipeline and
 *    high-voltage line block, the devices at their ends and chunk loaders;
 *    hv_line blocks are no longer a region's wire.
 * 12. vehicles (0.30): vehicles.yaml holds every vehicle (where it is, its
 *    fuel, health and cargo by item name).
 * 13. the Deep (0.31): networks.yaml lists the portal blocks among the
 *    power nodes (`portals:`), which join lines between the worlds; the
 *    Deep itself is a band of the same regions.
 * 14. lasting vehicle ids (0.34): vehicles.yaml gives every vehicle a
 *    `uid`, a hitched trailer its tug's (`towed-by`) and a lit light tower
 *    `lights: true`, so hitches and lights survive a restart.
 * 15. overhead wires (0.36): networks.yaml lists utility poles (`poles:`)
 *    and the wire spans strung between them (`spans:`).
 * 16. settlements (0.37): blockdata/ may hold `trade_stall` block entities
 *    (a trader's stock, gluts and clock); new chunks hold villages, fuel
 *    outposts and the Deep's camps.
 * 17. stack data (0.39): item stacks carry a data word (a floppy's,
 *    pocket computer's or computer's id), saved as a fifth number of a
 *    stack (`a(qqqu)` in blockdata, `data:` in players and vehicles); the
 *    world may hold disks/ (floppy disks' files, by id).  Older stacks
 *    (`a(qqq)`, no `data:`) still load, with data 0.
 * 18. robots (0.40): robots.yaml holds every robot (its kind, lasting id,
 *    owner, block, facing, battery, mode, computer id, pairing code and
 *    inventory by item name); a robot's computer keeps its files in
 *    computers/<id>/ like any computer (its modes in .modes there).
 * 19. combat (0.41): players gain armour slots; stacks hold a gun's rounds
 *    and fouling in their data word.
 * 20. farming (0.42): animals.yaml holds bred and leashed animals.
 * 21. claims (0.43): claims.yaml holds land claims, trust and flags.
 * 22. progression (0.44): progression.yaml holds research, teams, stats and
 *    the orbit record; block entities keep their owner.
 * 23. oil spills (0.46): spills.yaml holds oil on the ground: stained
 *    ground and its oil, oil films, watched oil cells and oil waiting to be
 *    poured (one row each: kind, x, y, z, oil, first stained, last worked,
 *    fed by a pool).  New worlds may use the `overworld2` generator (grass
 *    by climate, open oil pools); old worlds keep theirs.
 * 24. pollution (0.47): pollution.yaml holds the air's level per column
 *    (`columns: [cx, cz, level]`) and each player's emissions (`emitted:`).
 * 25. railways (0.48): railways.yaml holds the track (nodes: id, x, y, z,
 *    heading, points; segments: id and the nodes and sides they join, the
 *    geometry rebuilt from them), stations, signals, overhead line masts,
 *    water towers, points levers and trains (their path, cars, fuel,
 *    cargo and schedule).
 * 26. the economy (0.50): economy.yaml holds the accounts' balances (for
 *    reading), frozen accounts and the ledger ([unix time, from, to, coins,
 *    reason]; "@bank" for coins deposited and withdrawn), replayed on load.
 * 27. world modes (0.54): level.yaml names the world's mode (`mode:`,
 *    survival for worlds made before); player files keep thirst and body
 *    temperature (`thirst:`, `body_temp:`).
 * 28. the grid inventory (0.55): containers.yaml holds what is in
 *    containers not worn (by the id in their stack's data word); bodies.yaml
 *    holds bodies with what they keep; grid players' files gain `grid:`
 *    (where each slot sits) and `gear:` (the rig, backpack and secure
 *    container worn).
 * 29. people and factions (0.57): settlements.yaml says which compounds
 *    were cleared and when; player files gain `reputation:` (standing with
 *    each faction).
 * 30. zombie-survival (0.58): player files may say `infected: true` (a
 *    zombie's bite, until antibiotics); a world before had none.
 * 31. haul-or-nothing (0.59): hideouts.yaml keeps each player's hideout
 *    (base core, expansions, outposts, trusted players).
 * 32. campers (0.60): a camper's record in vehicles.yaml keeps its interior
 *    (`grid:`, the moving voxel grid's bytes in base64), `battery:`,
 *    `water:`, `generator:`, `climate:` and `owner:`; a player file may say
 *    `spawn-vehicle:` (a camper's bed: the camper's lasting id and the bed's
 *    cell in its grid). Nothing older has either: nothing to convert.
 * 33. camper locks (0.62): a camper's record may say `locked: true` and
 *    `trusted: [names]`; nothing to convert.
 * 34. contracts (0.64): a player file may hold `contracts:` (the jobs
 *    taken from traders); nothing to convert.
 * 35. jobs once a day (0.68): a player file may hold `jobs-today:` (the
 *    offers taken today), and a claim's flags may name `storms`; nothing to
 *    convert (claims are protected from storms from now on).
 * 36. guides (0.71): a player file may hold `guide:` (whether it is
 *     shown, the chapter followed, the steps done and those under way);
 *     nothing to convert: who has played before is not shown one
 * 37. parties (0.72): `parties.yaml` (who plays together, and their
 *     markers); nothing older has any: nothing to convert
 * 38. airtight rooms (0.73): a life support unit's block data holds `air`
 *     (how full its room is, 0-1); one without starts full: nothing to
 *     convert
 * 39. livable train cars (0.74): a car in railways.yaml may say `room:`,
 *     the lasting id of its interior, which is a record of vehicles.yaml
 *     like a camper's; no older world has such a car: nothing to convert
 * 40. the endless line (0.75): a piece of track in railways.yaml has a sixth
 *     number (which piece of the world's own line it is, -1: a city's, 0:
 *     laid by hand; without one, by hand), and `opened:` lists the pieces
 *     that were blocked and are clear: nothing to convert
 * 41. trains as bases (0.76): railways.yaml lists who lives on which train
 *    (`bases`: who, room, row).
 * 42. living towns (0.77): residents.yaml and territory.yaml; nothing older
 *    has them: nothing to convert
 * 43. jobs and rent (0.78): economy.yaml also holds the board's clock, jobs,
 *    what is owed, storage and the places to rent: nothing to convert
 * 44. ships to Mars (0.79): ships.yaml (each ship, its crossing, landers and
 *    holds, and who is on the way down); Mars and the space between are new
 *    places along Z, outside every older world: nothing to convert
 * 45. living on Mars (0.80): progression.yaml may hold `first-mars` (by,
 *    time): nothing to convert
 * 46. a world's own mods (0.81): mods.yaml says which are on or off in it,
 *    and worldgen/buildings/ and worldgen/sites/ hold the buildings and
 *    places of the mods it was made with, which its generator reads; no
 *    older world has any: nothing to convert
 * 47. racks (0.83): compute.yaml (serial numbers, projects, sites): nothing
 *    to convert
 * 48. the game's own internet (0.84): internet.yaml: nothing to convert
 * 49. AI in computers (0.87): ai.yaml (what it cost today), and a machine in
 *    internet.yaml may say `visited:` (somebody else typed on it): nothing
 *    to convert
 * 50. links and rented compute (0.90): progression.yaml may count `relays:`,
 *    a router in internet.yaml may say `kind:`, and compute.yaml holds
 *    offers and leases: nothing to convert
 * 51. librecoin (0.91): economy.yaml has a second currency, the pool and the
 *    dealers' drops: nothing to convert
 * 52. the extras (0.92): customers in economy.yaml, talks.yaml, servers that
 *    wear: nothing to convert
 * 53. rack units to let (0.93): a rack in blockdata/ may have `bays`, with the
 *    servers of its tenants: nothing to convert
 * 54. ears that ring, and places to wear things on ears, face and back (0.94):
 *    nothing to convert
 * 55. the off hand holds stacks of anything (0.95): `armour` entries of a
 *    player may have `count` and `data`: nothing to convert
 * 56. bodies aboard (0.96): one in bodies.yaml may say `aboard:` and `at:`:
 *    nothing to convert
 * 57. what lies on the ground (0.97): lying.yaml: nothing to convert
 * 58. what a refinery fills canisters with (0.113): `tap` of its block entity:
 *    nothing to convert
 * 59. where a player's own machines stand (0.115): `places` of the `guide` in
 *    their file: nothing to convert
 * 60. which car of a train a player is in (0.121): `aboard` in their file:
 *    nothing to convert
 * 61. a train's `lights`, and what lies in a car or camper (0.127): four more
 *    values in its row of lying.yaml: nothing to convert
 */
#define CRAFT_WORLD_FORMAT_VERSION (61)

/**
 * CraftWorldUpgradeContext:
 * @world_dir: the world being upgraded
 * @from_version: the format the step reads
 * @to_version: the format the step writes (@from_version + 1)
 *
 * What a step is given.  Steps work on the files directly (they run
 * before anything parses the world with current code), with the helpers
 * below for the YAML files.
 */
typedef struct
{
	const gchar *world_dir;
	guint        from_version;
	guint        to_version;
} CraftWorldUpgradeContext;

/**
 * CraftWorldUpgradeFunc:
 * @ctx: the step's context
 * @user_data: data given with the step
 * @error: return location for a #GError
 *
 * Converts a world from @ctx->from_version to @ctx->to_version in place.
 * A step may assume its input is exactly that version and must leave a
 * complete world of the next version (or fail, and the world is
 * restored from the backup).
 *
 * Returns: %TRUE on success
 */
typedef gboolean (*CraftWorldUpgradeFunc) (CraftWorldUpgradeContext  *ctx,
                                           gpointer                   user_data,
                                           GError                   **error);

#define CRAFT_TYPE_WORLD_UPGRADER (craft_world_upgrader_get_type())
G_DECLARE_FINAL_TYPE(CraftWorldUpgrader, craft_world_upgrader, CRAFT, WORLD_UPGRADER, GObject)

CraftWorldUpgrader *
craft_world_upgrader_new(
	guint base_version
);

CraftWorldUpgrader *
craft_world_upgrader_new_default(void);

void
craft_world_upgrader_add_step(
	CraftWorldUpgrader    *self,
	guint                  from_version,
	const gchar           *description,
	CraftWorldUpgradeFunc  func,
	gpointer               user_data,
	GDestroyNotify         destroy
);

guint
craft_world_upgrader_get_target_version(
	CraftWorldUpgrader *self
);

void
craft_world_upgrader_set_backup_dir(
	CraftWorldUpgrader *self,
	const gchar        *dir
);

gboolean
craft_world_upgrader_upgrade(
	CraftWorldUpgrader  *self,
	const gchar         *world_dir,
	gchar              **out_backup,
	GError             **error
);

guint
craft_world_read_format_version(
	const gchar  *world_dir,
	GError      **error
);

gboolean
craft_world_write_format_version(
	const gchar  *world_dir,
	guint         version,
	GError      **error
);

/**
 * CraftWorldYamlEdit:
 * @root: the document's top-level mapping, to change in place
 * @user_data: data for the edit
 * @error: return location for a #GError
 *
 * An edit of one YAML file of a world (see craft_world_upgrade_edit_yaml()).
 *
 * Returns: %TRUE on success
 */
typedef gboolean (*CraftWorldYamlEdit) (YamlMapping  *root,
                                        gpointer      user_data,
                                        GError      **error);

gboolean
craft_world_upgrade_edit_yaml(
	const gchar         *path,
	CraftWorldYamlEdit   edit,
	gpointer             user_data,
	GError             **error
);

void
craft_world_upgrade_add_default_steps(
	CraftWorldUpgrader *self
);

G_END_DECLS

#endif /* CRAFT_WORLD_UPGRADE_H */
