#ifndef PC_OPENWORLD_H
#define PC_OPENWORLD_H

/* Experimental open-world island merging (openworld branch only).
 *
 * Retail interior maps are a packing of self-contained room islands, one per
 * 40u cell, with dead space between them; every door is a fade-to-black
 * teleport between islands. This module relocates chosen islands so their
 * doorways coincide in world space, opens the door in both islands' collision
 * and geometry, and rewrites the map header's positional data for the moved
 * rooms, so the player walks straight from one room into the next.
 *
 * Coordinate spaces: ORIGINAL = the disc's per-island coordinates (what map
 * code, IPD files and the other maps' arrival points use). MERGED = original +
 * the island's offset (what the player, NPCs, renderer and collision see).
 * Design notes: pc_port/docs/OpenWorld_Design.md. */

#include "game.h"
#include "bodyprog/bodyprog.h"
#include "bodyprog/map/terrain.h"
#include "bodyprog/formats/ipd.h"

/* Config `openworld = 1` and the current map has an island cluster. */
int Pc_Openworld_Active(void);

/* MapRegistry_Load: pick the cluster for this map and relocate the header's
 * map points / camera rects / spawns / collision triggers of moved islands. */
void Pc_Openworld_OnMapLoad(int mapIdx);

/* IpdHeader_FixOffsets (after a successful reformat): shift the collision
 * anchor, drop door/backdrop prims, hide backdrop instances. */
void Pc_Openworld_OnChunkReformatted(s_IpdHeader* ipdHdr);

int  Pc_Openworld_CellIsIsland(s32 cellX, s32 cellZ);
int  Pc_Openworld_IslandCount(void);
int  Pc_Openworld_IslandCell(int idx, s32* cellX, s32* cellZ);

/* Island offset for a chunk / cell (0,0 when not an island). */
void Pc_Openworld_ChunkOffsetQ8(const s_IpdHeader* ipdHdr, s32* offX, s32* offZ);
void Pc_Openworld_CellOffsetQ12(s32 cellX, s32 cellZ, q19_12* offX, q19_12* offZ);

/* Collision. The query segment is what the wall pass is about to test; island
 * chunks whose authored interior does not contain either end are left out of
 * the active list, so a relocated room's ceiling bands cannot leak into its
 * neighbour. Cleared after each pass; with no query set every chunk passes. */
void Pc_Openworld_CollQuerySet(q19_12 fromX, q19_12 fromZ, q19_12 toX, q19_12 toZ);
void Pc_Openworld_CollQueryClear(void);
int  Pc_Openworld_ChunkCollisionInScope(const s_Chunk* chunk);
/* Ground-height chunk for a merged position. Returns 1 when the point lies in
 * an island's interior (`*out` = that island's collision, or NULL while its
 * chunk is still loading); 0 = not inside any island, use the vanilla lookup. */
int  Pc_Openworld_CollisionDataAt(q19_12 posX, q19_12 posZ, s_IpdCollisionData** out);
/* Split line `wallIdx` of `collData` is a door the cluster opened. */
int  Pc_Openworld_WallDisabled(const s_IpdCollisionData* collData, s32 wallIdx);

/* Map events (door teleports between merged rooms) that must not fire. */
int  Pc_Openworld_EventSuppressed(s32 eventIdx);

/* Game_MapRoomIdxUpdate: the player's room index changed. Applies the weather
 * and paper-map mark a suppressed door transition would have applied. */
void Pc_Openworld_OnRoomChanged(s32 oldRoom, s32 newRoom);

/* Swinging door leaves: advance the swing and submit the leaves. Called once
 * per frame after the world chunks (Ipd_ChunkCheckDraw). */
void Pc_Openworld_DoorsDraw(GsOT* ot, s32 drawArg);

/* ORIGINAL -> MERGED for a point authored in original space (arrival points
 * copied from another map's table, hard-coded world-object poses). */
void Pc_Openworld_RelocateOriginal(q19_12* x, q19_12* z);
/* MERGED -> ORIGINAL (room-index lookups). */
void Pc_Openworld_UnrelocateMerged(q19_12* x, q19_12* z);

#endif
