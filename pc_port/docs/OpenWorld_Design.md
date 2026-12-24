# Open World Experiment (openworld branch)

Working notes. For an introduction to the method, start with
[`OpenWorld_Guide.md`](OpenWorld_Guide.md).

Status: hall + lobby + courtyard + swinging doors TESTED GOOD (2026-09-08).
Second pass tested: camera, black patches and bleed fixed. Third pass BUILT,
AWAITING TEST: glass mirrored too, north-corridor weather, visible map pickup,
porch steps pulled back to the doors.
Cluster: Midwich Elementary 1F, map1_s00: central hall (SC0300, anchor), lobby
(SC0200, +40 / -4.8), courtyard (SCFFFE, +159.75 / +92.3, dropped 0.6), north
corridor (SC0304, +6.55 / -148.24).

## What the retail data looks like

Every interior map is a packing of self-contained room islands. One IPD chunk
covers one 40u cell (`SCxxzz.IPD`, hex cell coords in the name and in header
bytes 2-3), and the room inside sits near the cell centre with 16-28u of dead
space to the next island. Every door is a `SysState_LoadRoom` event: fade to
black, `Chara_PositionSet` on the destination map point, reload. The two sides
of a door are two map points that lie ON their own room's door plane:

| door | hall side (SC0300) | lobby side (SC0200) |
|---|---|---|
| map point | 33 = (140.0, 18.4), faces +Z | 38 = (100.0, 23.2), faces -Z |
| wall plane (collision) | split line 40, z = 18.41, x 137.61..142.41 | split line 27, z = 23.18, x 98.60..101.47 |
| door leaf quads | baked into `SC2FT5`, x 138.4..141.6 | baked into `NU_BACK2`/`NULL1`, x 98.6..101.5 |
| painted neighbour | `NU_BACK0` + `NU2_FAR` (a fake lobby south of the wall) | north half of `NU_BACK2`, `WWI_HIDE`/`WW22_HID`/`2UU_HIDE`/`XLIGHT_H` at z >= 24 (a fake hall) |

So the exact offset that makes the doorways coincide is simply
`P33 - P38 = (+40.0, -4.8)`. With the lobby moved by that, its west wall
(x 96.8 -> 136.8) lands on the hall's reception-annex east wall (136.79): the
floor plan is consistent.

## Model: ORIGINAL vs MERGED space

- ORIGINAL = the disc's coordinates. Map code, IPD files, and other maps'
  arrival points use it.
- MERGED = original + the island's offset. The player, NPCs, renderer and
  collision live here.

The anchor island (the hall) has offset 0. Everything below is in
`pc_port/src/pc_openworld.c`; every hook is behind `Pc_Openworld_Active()`
(config `openworld = 1` and the current map has a cluster), so the mode off is
byte-for-byte vanilla.

## What moves an island

1. **Geometry.** `Ipd_ChunkDraw` positions every instance and billboard at
   `cellX*40u + instance.t`; the offset is added to that cell origin.
2. **Collision.** The whole block is relative to `collisionData.positionX/Z`
   (q8), so shifting the anchor moves every split line, floor and obstacle
   (`Pc_Openworld_OnChunkReformatted`, run at the end of `IpdHeader_FixOffsets`
   so it re-applies after every reload).
3. **Header data.** `MapRegistry_Load` hands out a fresh DLL header copy each
   load; `Header_Relocate` moves map points (POIs and LoadRoom arrivals only -
   LoadOverlay arrivals are in the destination map's space), camera rects
   (`VC_ROAD_DATA.lim_sw/lim_rd`, q4), NPC spawns and collision triggers whose
   original position falls in a moved island's cell.
4. **Room index.** `mapRoomIdxGet` is wrapped: merged position -> original ->
   the map's own function, so BGM/room logic keep working.
5. **Arrivals from other maps** (`AreaLoad_UpdatePlayerPosition`, only on
   `ProcessFlag_OverlayTransition`) and **hard-coded world-object poses**
   (`WorldGfx_ObjectAdd`) are translated original -> merged on the fly.
6. **Streaming.** Island chunks always draw (`Ipd_CellPositionMatchCheck`),
   are always loaded (`Map_ChunkLoad` tail), measure their distance against
   the MOVED cell box (`Ipd_DistanceToEdgeCalc`, or they would be evicted as
   "outside"), and interiors get 32 resident slots instead of 16.

## Opening the door

Collision here is not walls-as-segments: each split line carries the floor
surface index on each side (255 = none), and the height pass takes the
highest listed floor of the player's 2u subcell plus the "current side"
surface of the nearest lines. A room's outer band (between its inner wall
outline and its outer rectangle) lists the ceiling-height surface, which is
what makes walls solid. Consequences:

- **Islands must be scoped.** After the move, the hall's band (z 15.6..18.4)
  lies inside the lobby. `Pc_Openworld_CollQuerySet` records the segment each
  wall pass is about to test; `Ipd_ActiveChunksCollisionDataGet` drops island
  chunks whose authored interior rectangles (`scope`) contain neither end, and
  `Ipd_CollisionDataGet` answers a point from the island whose interior holds
  it. Scope rectangles are authored per island in original coordinates.
- **Door lines are disabled, not cut.** `func_8006B318` returns false for the
  listed split lines: hall 40; lobby 27 (door run), 7 (ceiling rect north edge,
  z 23.59) and 3 (floor rect north edge, z 23.84). The last two sit inside the
  hall after the move and would read as a 3.4u step / a void when crossed.
  Splitting a line properly would need new split vertices and rebuilt per-cell
  index lists; disabling the whole run is fine because the neighbour's own
  wall still blocks everything outside the doorway.
- **Door leaves and painted neighbours.** Prims whose four vertices fall
  inside an authored box are removed from single-instance models (the prim
  array is compacted in the chunk buffer); multi-instance models (handle bars,
  transoms, backdrop windows) are hidden per instance by NULLing
  `modelHdr`, which `Ipd_ChunkDraw` already skips.
- **The LoadRoom pair** (MAP_EVENTS 39/40) is skipped in `Event_Update`.

## Vertical offsets

Each island's floor is its own datum. The courtyard's porch floor is 0.6u above
its datum (surface 37, h -0.6) while the hall floor is at 0, so the yard drops
by 0.6. The collision anchor has no Y, so `Chunk_ShiftY` patches instance
translations, billboards, surface base heights, split-vertex heights and
obstacle offsets in place after the reformat; camera Y limits shift with the
header data.

## Swinging doors

Doors are real 3D leaf models in the hall chunk (`NU2_FAR` + `SC2FT5` meshes
2/6 for the lobby door, `SC2FT5` meshes 1/3 for the courtyard door, `BARX11_H`
handle bars), split evenly into a left and a right leaf with no full-width
quad, so each leaf can rotate about its own jamb. The neighbour's copy of the
door (`NU2_BACK` mesh 1 + bars in the lobby, the south `GATE_HID` in the yard)
is hidden; the hall's door has both faces and serves both rooms.

Capture (`Doors_CaptureChunk`, at chunk reformat): whole-instance rules hide
the instance and take all its prims; mesh rules degenerate the prims in place
(all four vertex indices equal, dropped by NCLIP) so the material pass keeps
patching their pages, and remember the original indices. Prims go to the leaf
whose side of `centerX` their centre falls on.

Draw (`Pc_Openworld_DoorsDraw`, end of `Ipd_ChunkCheckDraw`): each leaf group
copies its live prims, restores the vertex indices into a temp mesh sharing the
source vertex/normal/lighting arrays, composes swing x instance transform
(`Leaf_Compose`: p' = R(p - H) + H about the hinge, PSX RotMatrixY layout) and
submits through `func_80057090` like `Ipd_ChunkDraw` does.

Swing (`Door_Update`): the player within `depth` (1.6u) of the plane and the
door's X span pushes the door open (95 deg) away from the side they came from;
the side is latched until they leave the zone, then the door closes. First-
order approach, 10/s opening, 4/s closing, on `g_DeltaTime`. Leaves carry no
collision; the doorway lines are already open.

## Second-pass findings (from the first courtyard test)

- **Painted neighbours share models with real geometry.** The hall's
  `NU_BACK0` is the painted lobby AND the reception annex's walls (mesh 4,
  z >= 16). Hiding the model opened black holes; it is now cut per mesh.
- **Exact coplanarity between islands z-fights.** The porch block's side walls
  sat on the alcove's planes and the yard's 1.2u facade straddled the hall's
  zero-thickness wall by 0.17. The yard is nudged +0.05 / +0.2 off door-exact.
- **Camera switch rects are per island and can cover the neighbour.** The
  yard's chase path covered the whole yard box, which after the move included
  the hall's alcove, while the hall's path stopped 2u short of it. Cluster
  `camPatches` edit `lim_sw` rects (original q4) before relocation.
- **Weather travels with the door transition.** `SysState_LoadArea_Update`
  sets `g_SysWork.field_2349` from the arrival point's `field_4_5` (0 keep,
  1 none, 2 snow) and the map marks the door's paper-map flag. Walking through
  skipped both, so the yard's snow followed the player inside.
  `Pc_Openworld_OnRoomChanged` (from `Game_MapRoomIdxUpdate`) finds the
  suppressed door whose trigger is in the old room and arrival in the new one,
  sets the flag, and re-runs `enviromentSet` + `particlesUpdate(.., 0)` the way
  `GameBoot_NpcInit` does.
- **Leaves were single-faced** where the hidden neighbour copy used to face the
  other way. `Leaf_Draw` emits a mirrored twin per opaque prim (vertices 0<->1,
  2<->3 with UVs and lighting slots).
- **North corridor depth mismatch.** Its alcove is 1.53 deep, the yard's north
  porch 1.8 to the facade's inner face, so door-exact placement puts the facade
  0.27 inside the corridor. It sits flush with the facade instead; the leaf
  hinges land on the porch notch (138.83 / 141.27 vs 138.85 / 141.25) and a
  0.27 slit shows at the doorway sides.

## Third-pass findings

- **Mirroring only opaque prims was not enough**: the door bodies are mostly
  glass panes (36 of NU2_FAR's 50 prims), so the back still read as empty.
  Every prim gets its twin now; only one winding of a pair passes the backface
  test from any viewpoint, so additive glass does not double.
- **Door points on a shared plane mis-file by island order.** The corridor's
  arrival point sits on the door plane inside the yard's notch scope, so a live
  `mapRoomIdxGet` on it answered the yard and the weather never switched.
  `Header_Relocate` now records each door point's room from its ORIGINAL
  position (`s_pointRoom`) and `Pc_Openworld_OnRoomChanged` uses that.
- **World objects resolve their model by the PLAYER's cell.** `func_8004287C`
  searches the chunk of the position it is given; vanilla passes the player
  (objects were always in the player's room). A moved island's object must be
  looked up by its own original position, or it never resolves (the lobby's
  `MAP_HIDE` school-map pickup was invisible).
- **Nudges cost door-to-step distance.** Per-instance `nudges` slide the two
  `ST_HIDE` step models back toward their doors (-0.2 south, +0.27 north) with
  a 0.02 drop so the porch lip draws over the overlap; the slope collision
  stays put.

## Known gaps / next steps

- Camera rays (`Ray_TraceRun`) are not scoped; the camera may still see the
  hall's band lines while in the lobby. Scope them if the camera misbehaves.
- The paper map / minimap marker uses the merged position (wrong on the map
  for a moved room). Un-relocate for the map screen if it matters.
- Saves made inside a moved room with the mode on load in the void with it off.
- Door frame: the two wall planes are ~0.2u apart with no jamb geometry; a
  thin gap may be visible at the sides of the opening.
- Only the player pushes doors; NPCs walk through closed leaves.
- Monsters do not climb the porch steps (either side). Not collision-scope:
  NPCs use the same `Ipd_CollisionDataGet` / wall pass as Harry and the wall
  rule is the shared `WALL_HEIGHT` 0.5 in `Collision_WallResponse`. Likely
  an NPC-side look-ahead height check treating the 0.67/u slope as a wall;
  not located yet.
- Swing direction confirmed in the first test.
- North corridor: 0.27 slit at the doorway sides (see above); its east/west
  doors (DOOR9_HI at x 123.9 / 143.2) are still teleports.
- Extending: each new room = one `s_OwIsland` (offset from its door pair's map
  points, scope rects from its inner wall outline, the door lines from the
  collision dump, cut boxes/hides from the model list). `pc_port/tools/openworld_dump.py`
  prints all of it per chunk. Rooms
  with hard-coded positions in map code (e.g. `Map_WorldObjectsInit`) are
  covered by the `WorldGfx_ObjectAdd` hook; other hard-coded coordinates in
  event functions are not.
