# Walking between rooms without loading: how the open world test works

This is the experiment behind the "Open World Test" build. In Midwich
Elementary's first floor you can walk from the lobby through the central hall,
across the courtyard and into the north corridor, with doors that swing open
and no fade to black. Everything else in the game still uses normal doors.

It is a rough proof of concept covering four rooms and three doorways, not a
finished feature. See "What does not work" before building on it.

- Code: [`pc_port/src/pc_openworld.c`](../src/pc_openworld.c), API in
  [`pc_port/include/pc_openworld.h`](../include/pc_openworld.h)
- Deeper notes and the problems hit along the way:
  [`OpenWorld_Design.md`](OpenWorld_Design.md)
- To see only what it changes: compare the `openworld` branch with commit
  `156cb699e` of `pc-port`

## The short version

The rooms are already in the same map. They are just stored far apart.

A Silent Hill interior is a grid of cells 40 units wide, with one room in the
middle of each cell and empty space around it. A door does not connect two
rooms. It fades to black, moves Harry to a point in another cell, and fades
back in.

So the trick is not joining map files together. It is:

1. Slide one room across the grid until its doorway lands on the other room's
   doorway.
2. Move everything that belongs to that room by the same amount.
3. Turn off the door teleport and the wall behind the door.
4. Hide the fake scenery each room keeps behind its doors.
5. Keep all the joined rooms loaded and drawn at once.

Step 1 is one subtraction. Steps 2 to 5 are the actual work.

## Try it

Build the `openworld` branch as described in the main README, including
`-DSH_BUILD_MAP_DLLS=ON`, set `openworld = 1` in `config.cfg`, and go to the
school. Lines starting with `[OPENWORLD]` in the log show what was moved.

## Step 1: find the offset

Each side of a door has a map point: the place you trigger the door from, and
the place you arrive at. Both lie exactly on their own room's door plane.

In `src/maps/map1_s00/map1_s00_events_data.c` the lobby door is a pair of
`SysState_LoadRoom` events. One is triggered at point 38 and arrives at 33, the
other is the reverse. Their positions are in `map_points.h`:

| | point | x | z |
|---|---|---|---|
| hall side | 33 | 140.0 | 18.4 |
| lobby side | 38 | 100.0 | 23.2 |

The offset for the lobby is the hall's point minus the lobby's point:

    x: 140.0 - 100.0 = +40.0
    z:  18.4 -  23.2 =  -4.8

The hall is the anchor and never moves. Each further room is lined up with one
already placed. The four rooms end up at:

| room | chunk file | offset x | offset y | offset z |
|---|---|---|---|---|
| central hall (anchor) | `SC0300.IPD` | 0 | 0 | 0 |
| lobby | `SC0200.IPD` | +40.0 | 0 | -4.8 |
| courtyard | `SCFFFE.IPD` | +159.75 | +0.6 | +92.3 |
| north corridor | `SC0304.IPD` | +6.55 | 0 | -148.24 |

The courtyard needs a height offset because its porch is 0.6 above its own
zero level. +Y is down. The last two are 0.05 to 0.3 away from the exact
answer on purpose: surfaces that landed on exactly the same plane flickered,
and the porch and the corridor alcove are not the same depth.

This only works because the school's floor plan really does fit together. If
two rooms overlap once their doors line up, this approach cannot join them.

## Step 2: move everything that belongs to the room

Two sets of coordinates now exist. ORIGINAL is what the disc and the map code
use. MERGED is original plus the room's offset, and is where the player,
enemies, camera and collision live. Most bugs came from mixing the two up.

| what moves | how | where |
|---|---|---|
| models | offset added to the cell origin when drawing | `Ipd_ChunkDraw` |
| collision (x, z) | offset added to the block's anchor, since everything in it is relative | `Pc_Openworld_OnChunkReformatted` |
| heights | patched one by one, since the anchor has no height | `Chunk_ShiftY` |
| map points, camera areas, enemy spawns, collision triggers | rewritten once when the map loads | `Header_Relocate` |
| arriving from another map | converted on arrival | `AreaLoad_UpdatePlayerPosition` |
| pickups and props placed by map code | converted when drawn | `WorldGfx_ObjectAdd` |
| "which room am I in" | converted back to original, then the map's own function is asked | `Ow_RoomIdxGet` |

The last row is what keeps music and room logic working without touching them.

## Step 3: open the doorway

**The teleport.** The door's two events are skipped in `Event_Update`.

**The wall.** Collision walls are numbered line segments. The ones across the
doorway are ignored by the wall test (`func_8006B318`). Disabling the whole
segment is fine, because the other room's own wall still blocks either side of
the opening.

**The hidden trap.** Every room has a border just outside its walls whose floor
is at ceiling height. That border is what makes its walls solid. Once two rooms
touch, one room's border sits inside the other and acts as an invisible wall.
So each room has hand-written rectangles describing its walkable area, and its
collision is only used when you are inside them. If you get invisible walls or
steps after moving a room, look here first.

## Step 4: hide the fake scenery

Rooms have a painted or simplified copy of the next room behind each door, for
the moment you see through it. With the real room there, the copy has to go:

- `hides` drops a whole placed model, by name and area.
- `cuts` removes only the polygons inside a box, for models that mix fake
  scenery with real walls. It only works on a model placed once in the chunk,
  because copies share the same polygons.

**Swinging doors** are optional. The doors here are real 3D models, so their
polygons are taken out of the room, split into a left and right leaf, and drawn
rotated about the hinge while Harry is near. Each polygon is drawn twice with
opposite facing, because the originals only had one side.

## Step 5: keep it loaded, and replace what the fade did

The joined rooms are always loaded and drawn, and distance checks use their
moved position. Otherwise the game unloads the room you are standing in.

The door transition also did some quiet jobs: setting the weather for the new
room and marking the door on the paper map. `Pc_Openworld_OnRoomChanged` does
both when you cross a doorway. Without it, the courtyard's snow follows you
inside.

## Adding another room

`pc_port/tools/openworld_dump.py` prints what you need from a chunk. It needs
Python and an extracted disc; the chunks are the `.IPD` files in `BG`. The file
name holds the cell in hex: `SC0300` is cell (3, 0), `SCFFFE` is (-1, -2).

    # offset from the two door points: here x z, there x z
    python openworld_dump.py --offset 140.0 18.4 100.0 23.2

    # walls and models around the door
    python openworld_dump.py SC0300.IPD --near 140 18.4 1.5

1. Find the door's two `SysState_LoadRoom` events and their map points.
2. Work out the offset.
3. Add an `s_OwIsland` to the cluster with the cell, the offset, and walkable
   rectangles taken from the room's inner walls.
4. List the wall numbers across the doorway in `wallsOff`, for both rooms.
   Include any border lines the dump shows just beyond the door.
5. Add the two event numbers to the cluster's `events` list. The number is the
   event's position in `MAP_EVENTS`, counting from 0.
6. Walk through it, then add `hides` and `cuts` for whatever is in the way.
7. If the camera jumps near the door, trim the camera areas with `camPatches`.

All of these tables use original coordinates. Another map needs its own entry
in `s_clusters`.

## Doing this outside this port

The method carries over to any engine that reads the original map data. The
parts to reproduce are the offset from the door points, the original/merged
split, the walkable rectangles, and hiding the backdrops. In your own engine
you can edit the geometry and collision directly instead of patching them as
they load, which removes much of the code here.

It does not join separate maps. A `SysState_LoadOverlay` door loads a different
map with its own code and events, and only one can be loaded at a time. Joining
those would be a much bigger job.

## What does not work

- Only the four rooms above are joined.
- Enemies do not climb the courtyard's porch steps, and they walk through
  closed doors. Only the player pushes doors open.
- A save made inside a moved room loads outside the map if `openworld` is later
  turned off.
- The map screen marks the wrong position in a moved room.
- Camera collision ignores the walkable rectangles, so it can catch on the
  neighbouring room's border.
- Small gaps show at the sides of some doorways.
- Coordinates written directly into a map's event code are not converted.
