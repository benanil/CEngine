# Wood cutting system

For the gameplay programmer who will add log collecting and polish the feel. It describes what the code does today,
where each piece lives, the numbers that matter, and what is missing. Everything is session only: nothing is saved
with the scene.

## The player's view

1. Equip the axe (key 1) and swing at a tree that has a trunk. Bushes cannot be cut.
2. **Hit 1:** the standing tree is swapped for a cut version. Two of the eight wedge pieces of a thin band around
   shoulder height are knocked out, on the side the axe hit. The cut faces show growth rings.
3. **Hits 2 and 3:** two more pieces each time. After three hits six of eight pieces are gone.
4. **Hit 4:** the rest of the band breaks. The stump stays, the rest of the tree shakes on it for about half a
   second, tips over away from the player, lets go of the stump, falls, lands with a thud and lies there as a trunk.
5. **Hits 5 to 7 (three hits on the lying trunk):** the trunk breaks into 1 to 3 rigid logs, with a burst of leaves.
6. The logs are physics bodies. They roll, collide with the player and bend the grass. Nothing can pick them up yet.

The tool tip is a sweep from last frame to this frame, so fast swings do not skip a target. A hit counts once per
swing, after the swing animation passes `hitDelay` (`Gameplay.c`, 0.30 for the axe).

## Files

| File | What it does |
| --- | --- |
| `Source/Gameplay/Harvest.c` | Swing, hit detection, damage counting, effects and sounds, the rules for every harvest target |
| `Source/Gameplay/Debris.c` | The cut tree, the falling body, the stumps, the logs, rock debris and the grass pushers |
| `Source/AssetManagement/TreeCut.c` | Builds the cut meshes and the log mesh of a tree variant |
| `Source/AssetManagement/TreeGen.c`, `TreeImpostor.c`, `TreeGenInternal.h` | Tree generator, the cut code is built on it |
| `Source/Terrain/TerrainFoliage.c` | Builds the cut meshes in the background, holds them per variant, `Foliage_RemoveInstance` |
| `Include/Terrain.h`, `Include/AssetManager.h` | `FoliageInstance`, `FoliageTreeCut`, `TreeCutInfo`, the `TREE_CUT_*` constants |
| `Assets/Audio/Sounds.txt` | The sound events |

## How a hit travels

`Harvest_Update` (every frame, from `Gameplay_Update`):

1. Sweep a capsule from the previous tool tip to the current one (`Physics_OverlapCapsule`, foliage and terrain).
2. If the axe is in hand and the sweep touches a **lying trunk**, `HitFallenTree` handles it (see below).
3. Otherwise `FindTarget` turns every touched foliage collider into an object:
   `Foliage_FindInstance` for a standing tree or rock, or `Debris_FindCutTree` for a tree that is already being cut.
   The tree's collider belongs to the root entity, so the code first steps from the touched entity to its root.
4. `targetDefs[]` says which tool works on which target, with how much health and what happens on break:

   | Target | Tool | Health | On break |
   | --- | --- | --- | --- |
   | Wood | axe | 4 | `FellTree` |
   | Rock | pickaxe | 3 | `BreakRock` |
   | Terrain | shovel | 1 | `DigTerrain` (needs a down swing) |

   The wrong tool glances off (`GlanceHit`, sound `tool_clank`, no damage).
5. `ApplyDamage` counts hits in a ring of 64 entries keyed by `FoliageInstance.key`. The key comes from where the
   object was placed, so it survives chunk reloads. It also stores the direction of the **first** hit; the tree falls
   that way (`HarvestHit.fallDir`).
6. A hit that does not break: hit particles, a few leaves, and for wood `Debris_BeginCut` on the first hit followed
   by `Debris_CutHit`. The final hit calls `FellTree`.

## A tree being cut

### The meshes (`TreeCut.c`, built in the background)

Every tree variant with a trunk (oak, ash and spruce, three variants each) gets one bundle with the parts in a fixed
order, described by `TreeCutInfo`:

```
stump parts | piece 0 parts | ... | piece 7 parts | upper parts (bark, cap, leaves)
```

* The trunk is clipped at a band `TREE_CUT_BAND` (0.16 m) high, centered `TREE_CUT_HEIGHT` (2.0 m) above the ground,
  or lower on short trees (at most 40 percent of the trunk).
* The band is split into `TREE_CUT_PIECES` (8) wedges around the trunk axis. Each piece has bark and its two flat
  sides.
* The band edges and the cut faces are bumpy (Perlin, `TREE_CUT_ROUGHNESS`, `TREE_CUT_BUMP_SIZE`) so it is not a clean
  saw cut. Stump top and the underside of the upper part show the ring texture `WoodRings.png`.
* All parts keep the origin of the tree, so the bundle spawns exactly where the standing tree was.
* A second bundle is a unit log cylinder with bumpy ring-textured ends, stretched per log.

`PregenerateTreeCuts` (`TerrainFoliage.c`) starts one background thread after the trees load. Each variant is staged on that
thread and published into the foliage scene from `Foliage_UpdateTreeCuts` (called every frame). Until a variant is
ready `Foliage_GetTreeCut` returns false: hits do no wedge work, and the final hit falls back to
`Debris_Fell` (whole tree, no stump, no logs, dissolves). This only matters in the first seconds after loading.

### `CutTree` records (`Debris.c`)

`Debris_BeginCut` spawns the cut bundle as transient entities in the **foliage scene**, and the caller then removes
the original foliage object (`Foliage_RemoveInstance`, which also remembers the key so chunk rebuilds do not bring
the tree back). A `CutTree` stores a copy of the replaced instance, the cut info, the entity range and a bit mask of
the pieces still in place. Up to `DEBRIS_MAX_CUT_TREES` (8) trees can be half cut; the oldest is felled when a ninth
starts.

* The standing cut tree has a static capsule collider (`SetCutCollider`) from the ground to the band plus
  `CUT_COLLIDER_ABOVE` (1.2 m). It is what the axe hits and what blocks the player. It lives on the first stump
  entity, so `Debris_FindCutTree` matches any entity of the range.
* `Debris_CutHit` converts the hit point into the tree's own space, finds the angle around the trunk and removes the
  closest remaining pieces (`HARVEST_PIECES_PER_HIT`, 2). Removing means shrinking the entities to
  `CUT_HIDDEN_SCALE`, not deleting them: deleting needs a full compaction of the foliage render set.

## The fall (`Debris_FellCut`, `UpdateFalls`)

The upper part becomes a `FallingTree` driven by a Box3D body. This replaced an analytic rod animation.

States (`FallState`):

1. **Standing:** about `DEBRIS_FELL_DELAY` (0.55 s) of small shaking on the stump, `tree_creak` queued.
2. **Hinged:** a kinematic body turning around the pivot (the trunk axis at the upper band edge). Its angle follows a
   rod pivoting at one end: angular acceleration `1.5 g / L sin(angle)`, starting at `FALL_START_ANGLE` with
   `FALL_START_SPEED`. It accelerates slowly at first and then faster, like a real tree. This keeps the base on the
   stump instead of sliding off.
3. **Free:** at `FALL_RELEASE_ANGLE` (0.55 rad) the body becomes dynamic and keeps its swing. It also gets a kick
   backwards `FALL_KICK_BACK` and a random yaw spin `FALL_TWIST`. From here it is ordinary rigid body physics
   against terrain, the stump, other trees, the player and logs.
4. **Lying:** after `FALL_SLEEP_TIME` (1 s) of hardly moving.

The body has a trunk capsule (`FALL_TRUNK_DENSITY`) and a crown sphere at `FALL_CROWN_HEIGHT` of the tree height
(`FALL_CROWN_RADIUS`, density `FALL_CROWN_DENSITY`). The crown ball lets the tree rest partly on its leaves and makes
the trunk end up above the ground. The round end of the capsule starts at the pivot, so it does not sink into the
stump. Entities follow the body every frame while it is awake; a sleeping tree costs nothing.

`DebrisLandFn onLand` fires once, the first time the speed changes by `FALL_LAND_SPEED` while the trunk is tilted
more than `FALL_LAND_TILT`. `LandTree` in `Harvest.c` plays `tree_thud` and `leaves_rustle` and emits dust and
leaves.

A tree that could not be split (meshes not ready) is the same body but with a guessed trunk and no logs: it
dissolves after lying `FALL_REST_TIME` and `FALL_FADE_TIME`.

`DEBRIS_MAX_FALLS` (8) bodies. When all are used the oldest, preferring one that lies, is turned into logs
immediately.

## The lying trunk and the logs

* The lying trunk is not a foliage collider. The axe is tested against it directly: `Debris_FindFallen` checks the
  tool sweep against the trunk segment. `Debris_FindFallen` only reports trunks that lie still.
* `HitFallenTree` counts `HARVEST_FALLEN_HITS` (3) hits under its own damage key
  (`WangHash(treeKey ^ 0xFA11E7) | 1`), plays `axe_chop_tree` and leaves. The last hit calls `Debris_SplitFallen`.
* `Debris_SplitFallen` removes the tree entities and body and calls `SpawnLogs`: up to `DEBRIS_LOGS_PER_TREE` (3)
  logs of about `LOG_LENGTH` (3.5 m), along the trunk axis from the pivot, at most `LOG_MAX_TRUNK` (10 m) of trunk.
  Radius is 65 percent of the trunk radius at that point. Logs get a small sideways and upward velocity so they
  drop out of each other.
* A log is a `DebrisLog`: a Box3D capsule body plus one entity of the log bundle (stretched unit cylinder). Material
  numbers: density 900, friction 1, no bounce, rolling resistance 0.15, damping 0.5 and 2. Category
  `PhysBit_Debris`, collides with terrain, surfaces, foliage, debris and the player.
* Up to `DEBRIS_MAX_LOGS` (64). When full, the oldest log of the **same mesh** is moved to the new spot (no entity is
  removed). If no log of that mesh exists, the oldest one is removed, which compacts the render set once.
* Impact sound `log_hit` when the speed changes by `LOG_HIT_SPEED`, at most every `LOG_HIT_COOLDOWN`.
* Stumps (`gStumps`, 64) keep their entities and a short collider forever; the oldest is removed when more are needed.

## Grass and foliage bending

`Debris_GetPushers` fills the 8 grass pusher slots. The player takes the first, the rest go to the closest rock
pieces, logs and fallen trunks (`LOG_PUSH_RADIUS`, `FALL_PUSH_RADIUS`). Logs keep bending grass as long as they
exist. Mesh foliage (bushes, trees) still only bends around the player.

## Sounds (`Assets/Audio/Sounds.txt`)

`axe_chop_tree` (every hit on wood), `tree_snap` (cut through, trunk split), `tree_creak` (while it shakes),
`tree_thud` and `leaves_rustle` (landing), `log_hit` (log impact), `tool_swing`, `tool_clank` (wrong tool).
They are placeholders made of the Kenney clips; replace the `clip` lines.

## Limits to know

| What | Limit |
| --- | --- |
| Trees being cut at once | 8 |
| Falling or lying trunks | 8 |
| Stumps | 64 |
| Logs | 64 |
| Damage records (all targets) | 64, oldest forgotten |
| Grass pushers | 8 |

## Adding collecting

There is no inventory and nothing identifies a log. A sensible start:

* **Identity:** add an item type to `DebrisLog` (it only has the body, entity range, bundle and last velocity) and
  keep the tree variant or species there so the item can differ per species. `DebrisLog.bundle` is the mesh, which
  already identifies the variant, but a real item id is cleaner.
* **Picking up:** `gLogs` is private to `Debris.c`. Add a lookup like `Debris_FindLog(from, to, radius, &index)`
  (the tool/crosshair test is the same as `Debris_FindFallen`), and a `Debris_TakeLog(index)` that destroys the
  body and hides the entity. **Do not remove the entity range:** removal compacts the whole foliage render set, and a
  taken log can instead be parked like the hidden wedge pieces or, better, reused by the next spawned log (the
  recycling code in `SpawnLog` shows how). Free the slot (`active = false`) after the body is destroyed.
* **Prompts:** a crosshair or proximity test against the closest log is enough, logs are capsules with a known axis
  and length (the entity scale is radius, length, radius).
* **Dropping and carrying:** spawn through `SpawnLog` (it needs a bundle index; `Foliage_GetTreeCut` gives the log
  bundle of a variant). A carried log could be a kinematic body attached to the hand socket.
* **Torch and campfire:** fuel is a natural first use. `Placeables.c` already places campfires.

## Polish list

* **Hinge feel:** release angle, kick back and twist are constants at the top of `Debris.c`. A heavier tree could
  release later. The crown ball size changes where the tree rests.
* **Falling tree vs. other trees:** the body collides with the standing foliage colliders, but branches and leaves
  have no shapes, only the crown sphere. Sweeping trees through others looks fine on the first hit; a tree falling
  into another could knock leaves off (particles on contact).
* **Cut visuals:** there are no wood chips flying from the band when pieces are knocked out, only the generic hit
  particles. Knocked out pieces could become small physics debris (the rock system, `Debris_Spawn`, can do this).
* **Stump:** it is a capsule collider, the pieces and cap stay in the render set forever.
* **Sounds:** replace the placeholder clips, add a creak while the hinge turns, scrape sounds for the trunk sliding.
* **Trunk shake on hits:** a lying trunk does not react to axe hits except for particles. A small impulse on the body
  would help.
* **Lying tree cleanup:** a lying tree stays until it is split or recycled. Consider despawning it far from the player.
* **Persistence:** broken trees stay broken only for the session (`gFoliage.broken`), logs are lost on reload.
* **Debris of other objects:** rocks use the same debris rules (`DEBRIS_MAX_BURSTS`, fade after `DEBRIS_SOLID_TIME`);
  they do not leave anything to collect either.
* **Visual confirmation:** none of the above was checked in play by the person who wrote it; expect to tune the
  constants.
