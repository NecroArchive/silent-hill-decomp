/* Experimental open-world island merging. See pc_openworld.h and
 * pc_port/docs/OpenWorld_Design.md for the model; this file holds the runtime
 * plus the authored cluster data (first cluster: school 1F hall + lobby). */
#include "pc_openworld.h"

#include "bodyprog/map/map.h"
#include "bodyprog/formats/lm.h"
#include "bodyprog/formats/model.h"
#include "bodyprog/view/structs.h"
#include "bodyprog/view/enums.h"
#include "map_registry.h"
#include "pc_config.h"
#include "sh_log.h"

#include <string.h>

extern s_MapTerrain g_Map;
extern e_MapIdx     g_CurrentMapIdx;

#define OWQ8(f)       ((s32)((f) * 256.0f))
#define OW_CELL_Q8    (40 * 256)
#define OW_NAME_ANY   NULL
#define OW_INF        0x7FFFFFFF
#define OW_MAX_ISLANDS 16

/* Axis-aligned box in ORIGINAL world q8. */
typedef struct
{
    s32 minX, maxX, minY, maxY, minZ, maxZ;
} s_OwBox;

/* XZ rectangle in ORIGINAL world q8. */
typedef struct
{
    s32 minX, maxX, minZ, maxZ;
} s_OwRect;

/* Model instance to hide: name (8 chars, NULL = any) + instance translation
 * range in ORIGINAL world q8. Hidden = modelHdr NULLed, which Ipd_ChunkDraw
 * already skips. */
typedef struct
{
    const char* name;
    s32         minX, maxX, minZ, maxZ;
} s_OwHide;

typedef struct
{
    s16             cellX, cellZ;
    s32             offX, offZ;      /* q8; merged = original + off */
    const s_OwRect* scope;           /* walkable interior, ORIGINAL coords */
    int             scopeCount;
    const u8*       wallsOff;        /* collision split lines opened (doors) */
    int             wallsOffCount;
    const s_OwBox*  primCuts;        /* prims wholly inside are removed */
    int             primCutCount;
    const s_OwHide* hides;
    int             hideCount;
} s_OwIsland;

typedef struct
{
    int               mapIdx;
    const s_OwIsland* islands;
    int               islandCount;
    const u8*         events;        /* MAP_EVENTS indices suppressed */
    int               eventCount;
} s_OwCluster;

/* ------------------------------------------------------------------------
 * map1_s00: Midwich 1F. Anchor = the central hall (SC0300, room 13). The
 * lobby (SC0200, room 14) moves so its north door plane (orig z 23.18) meets
 * the hall's south door plane (z 18.41): the door map points 33 (140,18.4)
 * and 38 (100,23.2) sit exactly on those planes, so off = P33 - P38.
 * Geometry/collision figures come from the SC IPDs (scratchpad sc_dump.py).
 * ---------------------------------------------------------------------- */

static const s_OwRect s_m1s00HallScope[] = {
    { OWQ8(130.4f), OWQ8(149.6f), OWQ8(18.4f), OWQ8(21.6f) },  /* main hall */
    { OWQ8(136.8f), OWQ8(143.3f), OWQ8(21.5f), OWQ8(23.2f) },  /* courtyard-door alcove */
    { OWQ8(130.4f), OWQ8(136.8f), OWQ8(16.0f), OWQ8(18.5f) },  /* reception-window annex */
};
/* Split line 40 = the hall's south wall run 137.61..142.41 @ z 18.41 that
 * carries the lobby door. */
static const u8 s_m1s00HallWallsOff[] = { 40 };
static const s_OwBox s_m1s00HallCuts[] = {
    /* Double door leaf quads baked into SC2FT5 (x 138.4..141.6, y 0..-2.4).
     * The transom window model above stays (its verts reach -3.2). */
    { OWQ8(138.3f), OWQ8(141.7f), OWQ8(-2.5f), OWQ8(0.05f), OWQ8(18.2f), OWQ8(18.6f) },
};
static const s_OwHide s_m1s00HallHides[] = {
    { "NU_BACK0", -OW_INF, OW_INF, -OW_INF, OW_INF },          /* painted lobby seen through the door */
    { "NU2_FAR",  -OW_INF, OW_INF, -OW_INF, OW_INF },          /* far-LOD door quad */
    { "BARX11_H", -OW_INF, OW_INF, -OW_INF, OWQ8(19.0f) },     /* lobby-door handle bars only */
};

static const s_OwRect s_m1s00LobbyScope[] = {
    { OWQ8(96.5f), OWQ8(103.5f), OWQ8(16.2f), OWQ8(23.6f) },
};
/* 27 = north wall door run 98.60..101.47 @ z 23.18; 7 = ceiling-band rect
 * north edge @ 23.59; 3 = floor rect north edge @ 23.84. The last two sit in
 * the hall after the move and would read as a step/void when crossed. */
static const u8 s_m1s00LobbyWallsOff[] = { 27, 7, 3 };
static const s_OwBox s_m1s00LobbyCuts[] = {
    /* Door leaf quads (x 98.6..101.47 @ z 23.18). */
    { OWQ8(98.5f), OWQ8(101.6f), OWQ8(-2.5f), OWQ8(0.05f), OWQ8(23.0f), OWQ8(23.4f) },
    /* Painted hall north of the lobby's wall (NU_BACK2's far half). */
    { OWQ8(90.0f), OWQ8(110.0f), OWQ8(-9.0f), OWQ8(1.0f), OWQ8(23.7f), OWQ8(30.0f) },
};
static const s_OwHide s_m1s00LobbyHides[] = {
    { OW_NAME_ANY, -OW_INF, OW_INF, OWQ8(24.0f), OW_INF },     /* backdrop windows, slabs, lights */
    { "BAR_HIDE",  -OW_INF, OW_INF, OWQ8(23.0f), OWQ8(23.5f) }, /* door handle bars */
    { "CYL1_HID",  -OW_INF, OW_INF, OWQ8(23.0f), OWQ8(23.6f) }, /* door bars */
    { "WWI_HIDE",  -OW_INF, OW_INF, OWQ8(23.0f), OWQ8(23.5f) }, /* transom; the hall keeps its own */
};

static const s_OwIsland s_m1s00Islands[] = {
    { 3, 0, 0, 0,
      s_m1s00HallScope, ARRAY_SIZE(s_m1s00HallScope),
      s_m1s00HallWallsOff, ARRAY_SIZE(s_m1s00HallWallsOff),
      s_m1s00HallCuts, ARRAY_SIZE(s_m1s00HallCuts),
      s_m1s00HallHides, ARRAY_SIZE(s_m1s00HallHides) },
    { 2, 0, OWQ8(40.0f), OWQ8(-4.8f),
      s_m1s00LobbyScope, ARRAY_SIZE(s_m1s00LobbyScope),
      s_m1s00LobbyWallsOff, ARRAY_SIZE(s_m1s00LobbyWallsOff),
      s_m1s00LobbyCuts, ARRAY_SIZE(s_m1s00LobbyCuts),
      s_m1s00LobbyHides, ARRAY_SIZE(s_m1s00LobbyHides) },
};
/* MAP_EVENTS 39/40: the LobbyArrows door pair (POI 38 <-> 33). */
static const u8 s_m1s00Events[] = { 39, 40 };

static const s_OwCluster s_clusters[] = {
    { MapIdx_MAP1_S00, s_m1s00Islands, ARRAY_SIZE(s_m1s00Islands), s_m1s00Events, ARRAY_SIZE(s_m1s00Events) },
};

/* ------------------------------------------------------------------------ */

static const s_OwCluster*   s_cluster = NULL;
static s_IpdCollisionData*  s_islandColl[OW_MAX_ISLANDS];
static u8 (*s_origRoomIdxGet)(q19_12 posX, q19_12 posZ) = NULL;

static struct
{
    s32 fromX, fromZ, toX, toZ; /* q8 merged */
    int valid;
} s_query;

int Pc_Openworld_Active(void)
{
    return g_PcConfig.openworld && s_cluster != NULL;
}

static const s_OwIsland* Island_ForCell(s32 cellX, s32 cellZ)
{
    int i;

    if (s_cluster == NULL)
    {
        return NULL;
    }
    for (i = 0; i < s_cluster->islandCount; i++)
    {
        if (s_cluster->islands[i].cellX == cellX && s_cluster->islands[i].cellZ == cellZ)
        {
            return &s_cluster->islands[i];
        }
    }
    return NULL;
}

static int Island_Idx(const s_OwIsland* island)
{
    return (int)(island - s_cluster->islands);
}

static int Rect_Contains(const s_OwRect* r, s32 x, s32 z, s32 margin)
{
    return x >= r->minX - margin && x <= r->maxX + margin &&
           z >= r->minZ - margin && z <= r->maxZ + margin;
}

/* Point in the island's interior. `merged` selects which space the point is in. */
static int Island_Contains(const s_OwIsland* island, s32 xq8, s32 zq8, s32 margin, int merged)
{
    int i;

    if (merged)
    {
        xq8 -= island->offX;
        zq8 -= island->offZ;
    }
    for (i = 0; i < island->scopeCount; i++)
    {
        if (Rect_Contains(&island->scope[i], xq8, zq8, margin))
        {
            return 1;
        }
    }
    return 0;
}

static const s_OwIsland* Island_ContainingMerged(s32 xq8, s32 zq8, s32 margin)
{
    int i;

    if (s_cluster == NULL)
    {
        return NULL;
    }
    for (i = 0; i < s_cluster->islandCount; i++)
    {
        if (Island_Contains(&s_cluster->islands[i], xq8, zq8, margin, 1))
        {
            return &s_cluster->islands[i];
        }
    }
    return NULL;
}

/* Original-space data is cell-consistent, so membership is by cell. */
static const s_OwIsland* Island_ContainingOriginal(s32 xq8, s32 zq8)
{
    return Island_ForCell(FLOOR_TO_STEP(xq8, OW_CELL_Q8) , FLOOR_TO_STEP(zq8, OW_CELL_Q8));
}

int Pc_Openworld_CellIsIsland(s32 cellX, s32 cellZ)
{
    return Pc_Openworld_Active() && Island_ForCell(cellX, cellZ) != NULL;
}

int Pc_Openworld_IslandCount(void)
{
    return Pc_Openworld_Active() ? s_cluster->islandCount : 0;
}

int Pc_Openworld_IslandCell(int idx, s32* cellX, s32* cellZ)
{
    if (!Pc_Openworld_Active() || idx < 0 || idx >= s_cluster->islandCount)
    {
        return 0;
    }
    *cellX = s_cluster->islands[idx].cellX;
    *cellZ = s_cluster->islands[idx].cellZ;
    return 1;
}

void Pc_Openworld_ChunkOffsetQ8(const s_IpdHeader* ipdHdr, s32* offX, s32* offZ)
{
    const s_OwIsland* island;

    *offX = 0;
    *offZ = 0;
    if (!Pc_Openworld_Active() || ipdHdr == NULL)
    {
        return;
    }
    island = Island_ForCell(ipdHdr->cellX, ipdHdr->cellZ);
    if (island != NULL)
    {
        *offX = island->offX;
        *offZ = island->offZ;
    }
}

void Pc_Openworld_CellOffsetQ12(s32 cellX, s32 cellZ, q19_12* offX, q19_12* offZ)
{
    const s_OwIsland* island;

    *offX = 0;
    *offZ = 0;
    if (!Pc_Openworld_Active())
    {
        return;
    }
    island = Island_ForCell(cellX, cellZ);
    if (island != NULL)
    {
        *offX = island->offX << 4;
        *offZ = island->offZ << 4;
    }
}

void Pc_Openworld_RelocateOriginal(q19_12* x, q19_12* z)
{
    const s_OwIsland* island;

    if (!Pc_Openworld_Active())
    {
        return;
    }
    island = Island_ContainingOriginal(Q12_TO_Q8(*x), Q12_TO_Q8(*z));
    if (island != NULL)
    {
        *x += island->offX << 4;
        *z += island->offZ << 4;
    }
}

void Pc_Openworld_UnrelocateMerged(q19_12* x, q19_12* z)
{
    const s_OwIsland* island;

    if (!Pc_Openworld_Active())
    {
        return;
    }
    island = Island_ContainingMerged(Q12_TO_Q8(*x), Q12_TO_Q8(*z), OWQ8(0.1f));
    if (island != NULL)
    {
        *x -= island->offX << 4;
        *z -= island->offZ << 4;
    }
}

static u8 Ow_RoomIdxGet(q19_12 posX, q19_12 posZ)
{
    Pc_Openworld_UnrelocateMerged(&posX, &posZ);
    return s_origRoomIdxGet(posX, posZ);
}

/* ------------------------------------------------------------------------
 * Map load: header data of moved islands
 * ---------------------------------------------------------------------- */

static void RelocatePointQ12(q19_12* x, q19_12* z, const s_OwIsland* island)
{
    *x += island->offX << 4;
    *z += island->offZ << 4;
}

static void Header_Relocate(s_MapOverlayHdr* hdr)
{
    u8                 pointDone[256];
    const s_EventData* ev;
    s32                i;
    s32                moved = 0;

    memset(pointDone, 0, sizeof(pointDone));

    /* Map points, only those this map uses in its own space: POIs of every
     * trigger and LoadRoom arrivals. LoadOverlay arrivals (eventParam) are in
     * the DESTINATION map's space and must not move. */
    for (i = 0, ev = hdr->mapEvents; i < 256 && ev->triggerType != TriggerType_EndOfArray; i++, ev++)
    {
        s32 idxs[2];
        s32 n = 0;
        s32 k;

        if (ev->triggerType != TriggerType_None)
        {
            idxs[n++] = ev->pointOfInterestIdx;
        }
        if (ev->sysState == SysState_LoadRoom)
        {
            idxs[n++] = ev->eventParam;
        }
        for (k = 0; k < n; k++)
        {
            s_MapPoint2d*     pt = &hdr->mapPoints[idxs[k]];
            const s_OwIsland* island;

            if (pointDone[idxs[k]])
            {
                continue;
            }
            pointDone[idxs[k]] = 1;
            island = Island_ContainingOriginal(Q12_TO_Q8(pt->positionX), Q12_TO_Q8(pt->positionZ));
            if (island != NULL && (island->offX | island->offZ) != 0)
            {
                RelocatePointQ12(&pt->positionX, &pt->positionZ, island);
                moved++;
            }
        }
    }

    /* Camera paths: both rects follow the island the switch rect's centre is in. */
    for (i = 0; i < CAMERA_PATH_COUNT_MAX; i++)
    {
        VC_ROAD_DATA*     rd = &hdr->cameraPaths[i];
        const s_OwIsland* island;
        s32               cx, cz;

        if (rd->flags & VC_RD_END_DATA_F)
        {
            break;
        }
        /* q11_4 -> q8 */
        cx = ((s32)rd->lim_sw.min_hx + rd->lim_sw.max_hx) << 3;
        cz = ((s32)rd->lim_sw.min_hz + rd->lim_sw.max_hz) << 3;
        island = Island_ContainingOriginal(cx, cz);
        if (island != NULL && (island->offX | island->offZ) != 0)
        {
            s16 ox = (s16)(island->offX >> 4);
            s16 oz = (s16)(island->offZ >> 4);
            rd->lim_sw.min_hx += ox; rd->lim_sw.max_hx += ox;
            rd->lim_sw.min_hz += oz; rd->lim_sw.max_hz += oz;
            rd->lim_rd.min_hx += ox; rd->lim_rd.max_hx += ox;
            rd->lim_rd.min_hz += oz; rd->lim_rd.max_hz += oz;
            moved++;
        }
    }

    /* NPC spawns. */
    for (i = 0; i < 2 * 16; i++)
    {
        s_SpawnInfo*      sp = &hdr->charaSpawnInfos[i / 16][i % 16];
        const s_OwIsland* island;

        if (sp->flags == 0 && sp->positionX == 0 && sp->positionZ == 0)
        {
            continue;
        }
        island = Island_ContainingOriginal(Q12_TO_Q8(sp->positionX), Q12_TO_Q8(sp->positionZ));
        if (island != NULL && (island->offX | island->offZ) != 0)
        {
            RelocatePointQ12(&sp->positionX, &sp->positionZ, island);
            moved++;
        }
    }

    /* Collision triggers (whole-unit steps). */
    for (i = 0; i < COLLISION_TRIGGER_COUNT_MAX; i++)
    {
        s_CollisionTrigger* tr = &hdr->collisionTriggers[i];
        const s_OwIsland*   island;

        if (tr->isEndOfArray)
        {
            break;
        }
        island = Island_ContainingOriginal(tr->positionX * 256, tr->positionZ * 256);
        if (island != NULL && (island->offX | island->offZ) != 0)
        {
            tr->positionX += (island->offX + 128) >> 8;
            tr->positionZ += (island->offZ + 128) >> 8;
            moved++;
        }
    }

    SH_LOG("[OPENWORLD] map %d: %d islands, %d header records relocated",
           s_cluster->mapIdx, s_cluster->islandCount, moved);
}

void Pc_Openworld_OnMapLoad(int mapIdx)
{
    int i;

    s_cluster = NULL;
    memset(s_islandColl, 0, sizeof(s_islandColl));
    s_query.valid = 0;

    if (!g_PcConfig.openworld)
    {
        return;
    }
    for (i = 0; i < (int)ARRAY_SIZE(s_clusters); i++)
    {
        if (s_clusters[i].mapIdx == mapIdx)
        {
            s_cluster = &s_clusters[i];
            break;
        }
    }
    if (s_cluster == NULL)
    {
        return;
    }

    /* MapOverlay_Load closes and reopens the DLL, so this header is normally
     * a fresh copy. Our wrapper already installed means the same image came
     * back: its data is relocated already and must not move twice. */
    if (g_MapOverlayHdr.mapRoomIdxGet == Ow_RoomIdxGet)
    {
        return;
    }

    Header_Relocate(&g_MapOverlayHdr);

    /* Room-index lookups get merged positions; hand the map's own function
     * original ones. */
    s_origRoomIdxGet = g_MapOverlayHdr.mapRoomIdxGet;
    if (s_origRoomIdxGet != NULL)
    {
        g_MapOverlayHdr.mapRoomIdxGet = Ow_RoomIdxGet;
    }
}

/* ------------------------------------------------------------------------
 * Chunk post-reformat edits
 * ---------------------------------------------------------------------- */

static int Name_Matches(const char* rule, const u_Filename* name)
{
    char buf[9];

    if (rule == NULL)
    {
        return 1;
    }
    memset(buf, 0, sizeof(buf));
    memcpy(buf, name, 8);
    return strncmp(buf, rule, 8) == 0;
}

static void Instance_WorldQ8(const s_IpdModelInstance* inst, s32 cellBoundX, s32 cellBoundZ,
                             s32 vx, s32 vy, s32 vz, s32* wx, s32* wy, s32* wz)
{
    const MATRIX* m = &inst->mat;

    *wx = ((m->m[0][0] * vx + m->m[0][1] * vy + m->m[0][2] * vz) >> 12) + m->t[0] + cellBoundX;
    *wy = ((m->m[1][0] * vx + m->m[1][1] * vy + m->m[1][2] * vz) >> 12) + m->t[1];
    *wz = ((m->m[2][0] * vx + m->m[2][1] * vy + m->m[2][2] * vz) >> 12) + m->t[2] + cellBoundZ;
}

static int Box_Contains(const s_OwBox* b, s32 x, s32 y, s32 z)
{
    return x >= b->minX && x <= b->maxX && y >= b->minY && y <= b->maxY && z >= b->minZ && z <= b->maxZ;
}

/* Remove every prim of this (single-instance) model whose vertices all fall
 * inside one cut box. The prim array lives in the chunk buffer, so compacting
 * in place is safe; a reload re-parses the file and this runs again. */
static s32 Model_CutPrims(s_ModelHeader* model, const s_IpdModelInstance* inst,
                          s32 cellBoundX, s32 cellBoundZ, const s_OwIsland* island)
{
    s32 removed = 0;
    s32 mi;

    for (mi = 0; mi < model->meshCount; mi++)
    {
        s_MeshHeader* mesh = &model->meshHdrs[mi];
        s32           p    = 0;

        while (p < mesh->primitiveCount)
        {
            s_Primitive* prim = &mesh->primitives[p];
            s32          c;
            int          cut = 0;

            for (c = 0; c < island->primCutCount && !cut; c++)
            {
                const s_OwBox* box = &island->primCuts[c];
                s32            v;
                int            inside = 1;

                for (v = 0; v < 4 && inside; v++)
                {
                    s32 vi = prim->field_C[v];
                    s32 wx, wy, wz;

                    if (vi >= mesh->vertexCount)
                    {
                        inside = 0;
                        break;
                    }
                    Instance_WorldQ8(inst, cellBoundX, cellBoundZ,
                                     mesh->verticesXy[vi].vx, mesh->verticesXy[vi].vy, mesh->verticesZ[vi],
                                     &wx, &wy, &wz);
                    inside = Box_Contains(box, wx, wy, wz);
                }
                cut = inside;
            }

            if (cut)
            {
                memmove(prim, prim + 1, (mesh->primitiveCount - p - 1) * sizeof(s_Primitive));
                mesh->primitiveCount--;
                removed++;
            }
            else
            {
                p++;
            }
        }
    }
    return removed;
}

void Pc_Openworld_OnChunkReformatted(s_IpdHeader* ipdHdr)
{
    const s_OwIsland* island;
    s32               cellBoundX, cellBoundZ;
    s32               hidden = 0, cut = 0;
    s32               b, k;

    if (!Pc_Openworld_Active() || ipdHdr == NULL)
    {
        return;
    }

    /* A buffer reused for another cell must stop answering for its old island. */
    for (k = 0; k < s_cluster->islandCount; k++)
    {
        if (s_islandColl[k] == &ipdHdr->collisionData)
        {
            s_islandColl[k] = NULL;
        }
    }

    island = Island_ForCell(ipdHdr->cellX, ipdHdr->cellZ);
    if (island == NULL)
    {
        return;
    }
    s_islandColl[Island_Idx(island)] = &ipdHdr->collisionData;

    /* Collision is anchored at positionX/Z (q8); everything else in it is
     * relative, so the anchor alone moves the whole room's collision. */
    ipdHdr->collisionData.positionX += island->offX;
    ipdHdr->collisionData.positionZ += island->offZ;

    cellBoundX = ipdHdr->cellX * OW_CELL_Q8;
    cellBoundZ = ipdHdr->cellZ * OW_CELL_Q8;

    /* Instance hides. */
    for (b = 0; b < ipdHdr->modelBufferCount; b++)
    {
        s_IpdModelBuffer*   buf = &ipdHdr->modelBuffers[b];
        s_IpdModelInstance* inst;

        for (inst = buf->modelInstances; inst < &buf->modelInstances[buf->modelInstanceCount]; inst++)
        {
            s32 tx, tz;

            if (inst->modelHdr == NULL)
            {
                continue;
            }
            tx = inst->mat.t[0] + cellBoundX;
            tz = inst->mat.t[2] + cellBoundZ;
            for (k = 0; k < island->hideCount; k++)
            {
                const s_OwHide* h = &island->hides[k];

                if (tx >= h->minX && tx <= h->maxX && tz >= h->minZ && tz <= h->maxZ &&
                    Name_Matches(h->name, &inst->modelHdr->name))
                {
                    inst->modelHdr = NULL;
                    hidden++;
                    break;
                }
            }
        }
    }

    /* Prim cuts: models shared by several instances cannot be cut (one mesh,
     * many placements), so only single-instance models qualify. */
    if (island->primCutCount > 0)
    {
        for (b = 0; b < ipdHdr->modelBufferCount; b++)
        {
            s_IpdModelBuffer*   buf = &ipdHdr->modelBuffers[b];
            s_IpdModelInstance* inst;

            for (inst = buf->modelInstances; inst < &buf->modelInstances[buf->modelInstanceCount]; inst++)
            {
                s32 b2, uses = 0;

                if (inst->modelHdr == NULL)
                {
                    continue;
                }
                for (b2 = 0; b2 < ipdHdr->modelBufferCount && uses < 2; b2++)
                {
                    s_IpdModelBuffer*   buf2 = &ipdHdr->modelBuffers[b2];
                    s_IpdModelInstance* i2;

                    for (i2 = buf2->modelInstances; i2 < &buf2->modelInstances[buf2->modelInstanceCount]; i2++)
                    {
                        if (i2->modelHdr == inst->modelHdr)
                        {
                            uses++;
                        }
                    }
                }
                if (uses == 1)
                {
                    cut += Model_CutPrims(inst->modelHdr, inst, cellBoundX, cellBoundZ, island);
                }
            }
        }
    }

    SH_LOG("[OPENWORLD] chunk (%d,%d) relocated by (%d,%d) q8: %d instances hidden, %d prims cut",
           (int)ipdHdr->cellX, (int)ipdHdr->cellZ, (int)island->offX, (int)island->offZ, (int)hidden, (int)cut);
}

/* ------------------------------------------------------------------------
 * Collision
 * ---------------------------------------------------------------------- */

void Pc_Openworld_CollQuerySet(q19_12 fromX, q19_12 fromZ, q19_12 toX, q19_12 toZ)
{
    s_query.fromX = Q12_TO_Q8(fromX);
    s_query.fromZ = Q12_TO_Q8(fromZ);
    s_query.toX   = Q12_TO_Q8(toX);
    s_query.toZ   = Q12_TO_Q8(toZ);
    s_query.valid = 1;
}

void Pc_Openworld_CollQueryClear(void)
{
    s_query.valid = 0;
}

int Pc_Openworld_ChunkCollisionInScope(const s_Chunk* chunk)
{
    const s_OwIsland* island;
    const s32         margin = OWQ8(0.3f);

    if (!Pc_Openworld_Active())
    {
        return 1;
    }
    island = Island_ForCell(chunk->cellX, chunk->cellZ);
    if (island == NULL || !s_query.valid)
    {
        return 1;
    }
    return Island_Contains(island, s_query.fromX, s_query.fromZ, margin, 1) ||
           Island_Contains(island, s_query.toX, s_query.toZ, margin, 1);
}

int Pc_Openworld_CollisionDataAt(q19_12 posX, q19_12 posZ, s_IpdCollisionData** out)
{
    const s_OwIsland* island;
    s_Chunk*          chunk;

    *out = NULL;
    if (!Pc_Openworld_Active())
    {
        return 0;
    }
    island = Island_ContainingMerged(Q12_TO_Q8(posX), Q12_TO_Q8(posZ), OWQ8(0.1f));
    if (island == NULL)
    {
        return 0;
    }
    for (chunk = g_Map.activeChunks; chunk < &g_Map.activeChunks[g_Map.activeChunkCount]; chunk++)
    {
        if (chunk->cellX == island->cellX && chunk->cellZ == island->cellZ &&
            Map_ChunkLoadStateGet(chunk->queueIdx) >= ChunkLoadState_Loaded &&
            chunk->ipdHdr != NULL && chunk->ipdHdr->isLoaded)
        {
            *out = &chunk->ipdHdr->collisionData;
            break;
        }
    }
    return 1;
}

int Pc_Openworld_WallDisabled(const s_IpdCollisionData* collData, s32 wallIdx)
{
    int i, k;

    if (!Pc_Openworld_Active())
    {
        return 0;
    }
    for (i = 0; i < s_cluster->islandCount; i++)
    {
        if (s_islandColl[i] != collData)
        {
            continue;
        }
        for (k = 0; k < s_cluster->islands[i].wallsOffCount; k++)
        {
            if (s_cluster->islands[i].wallsOff[k] == wallIdx)
            {
                return 1;
            }
        }
        return 0;
    }
    return 0;
}

int Pc_Openworld_EventSuppressed(s32 eventIdx)
{
    int k;

    if (!Pc_Openworld_Active())
    {
        return 0;
    }
    for (k = 0; k < s_cluster->eventCount; k++)
    {
        if (s_cluster->events[k] == eventIdx)
        {
            return 1;
        }
    }
    return 0;
}
