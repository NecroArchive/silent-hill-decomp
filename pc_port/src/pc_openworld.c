/* Experimental open-world island merging. See pc_openworld.h and
 * pc_port/docs/OpenWorld_Design.md for the model; this file holds the runtime
 * plus the authored cluster data (school 1F: hall + lobby + courtyard). */
#include "pc_openworld.h"

#include "bodyprog/map/map.h"
#include "bodyprog/formats/lm.h"
#include "bodyprog/formats/model.h"
#include "bodyprog/math/math.h"
#include "bodyprog/view/structs.h"
#include "bodyprog/view/enums.h"
#include "bodyprog/view/vw_calc.h"
#include "bodyprog/screen/screen_data.h"
#include "map_registry.h"
#include "pc_config.h"
#include "sh_log.h"

#include <string.h>

extern s_MapTerrain g_Map;
extern e_MapIdx     g_CurrentMapIdx;

#define OWQ8(f)        ((s32)((f) * 256.0f))
#define OW_CELL_Q8     (40 * 256)
#define OW_NAME_ANY    NULL
#define OW_INF         0x7FFFFFFF
#define OW_MAX_ISLANDS 16
#define OW_MAX_DOORS   8
#define OW_LEAF_GROUPS 12
#define OW_LEAF_PRIMS  96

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

/* Prims to remove: every prim of `model`/`mesh` (NULL / -1 = any) whose four
 * vertices fall inside `box`. Single-instance models only. */
typedef struct
{
    const char* model;
    s32         mesh;
    s_OwBox     box;
} s_OwCut;

typedef struct
{
    s16             cellX, cellZ;
    s32             offX, offY, offZ; /* q8; merged = original + off */
    const s_OwRect* scope;            /* walkable interior, ORIGINAL coords */
    int             scopeCount;
    const u8*       wallsOff;         /* collision split lines opened (doors) */
    int             wallsOffCount;
    const s_OwCut*  cuts;
    int             cutCount;
    const s_OwHide* hides;
    int             hideCount;
} s_OwIsland;

/* Swinging door leaf source: `mesh` >= 0 takes that mesh's prims inside `box`
 * out of a single-instance model (degenerated in place); `mesh` == -1 takes a
 * whole instance whose vertex bounds lie inside `box` (instance hidden). */
typedef struct
{
    const char* model;
    s32         mesh;
    s_OwBox     box;
} s_OwLeafRule;

/* A double door on a Z plane. Leaves are captured from ONE chunk (`cellX/Z`,
 * the anchor room's door model, which has both faces); the neighbour's own
 * door parts are hidden through its island rules. All coords ORIGINAL q8 of
 * that chunk; the island offset is applied when the chunk loads. */
typedef struct
{
    s16                 cellX, cellZ;
    s32                 planeZ;
    s32                 hingeL, hingeR; /* leaf extents on X */
    s32                 centerX;        /* left/right leaf split */
    s32                 depth;          /* push zone half-depth on Z */
    const s_OwLeafRule* rules;
    int                 ruleCount;
} s_OwDoor;

typedef struct
{
    int               mapIdx;
    const s_OwIsland* islands;
    int               islandCount;
    const u8*         events; /* MAP_EVENTS indices suppressed */
    int               eventCount;
    const s_OwDoor*   doors;
    int               doorCount;
} s_OwCluster;

/* ------------------------------------------------------------------------
 * map1_s00: Midwich 1F. Anchor = the central hall (SC0300, room 13).
 *  - Lobby (SC0200, room 14): its north door plane (z 23.18) meets the hall's
 *    south door plane (18.41); door points 33 (140,18.4) / 38 (100,23.2) sit
 *    on those planes, so off = P33 - P38 = (+40, -4.8).
 *  - Courtyard (SCFFFE): its south door (z -68.9) meets the hall's alcove
 *    north wall (23.2); points 5 (140,23.2) / 3 (-19.7,-68.9) give
 *    (+159.7, +92.1). Its porch floor is 0.6u above its own datum while the
 *    hall floor is that room's datum, so the yard also drops by 0.6.
 * Geometry/collision figures come from the SC IPDs (scratchpad ow_dump2.py).
 * ---------------------------------------------------------------------- */

static const s_OwRect s_m1s00HallScope[] = {
    { OWQ8(130.4f), OWQ8(149.6f), OWQ8(18.4f), OWQ8(21.6f) },  /* main hall */
    { OWQ8(136.8f), OWQ8(143.3f), OWQ8(21.5f), OWQ8(23.2f) },  /* courtyard-door alcove */
    { OWQ8(130.4f), OWQ8(136.8f), OWQ8(16.0f), OWQ8(18.5f) },  /* reception-window annex */
};
/* 40 = south wall run 137.61..142.41 @ z 18.41 (lobby door); 32 = alcove
 * north wall @ 23.17 (courtyard door); 3 / 20 = floor / ceiling rect north
 * edges @ 23.80 / 24.30, which sit in the courtyard porch after the merge. */
static const u8 s_m1s00HallWallsOff[] = { 40, 32, 3, 20 };
static const s_OwHide s_m1s00HallHides[] = {
    { "NU_BACK0", -OW_INF, OW_INF, -OW_INF, OW_INF },          /* painted lobby seen through the door */
};

static const s_OwRect s_m1s00LobbyScope[] = {
    { OWQ8(96.5f), OWQ8(103.5f), OWQ8(16.2f), OWQ8(23.6f) },
};
/* 27 = north wall door run 98.60..101.47 @ z 23.18; 7 = ceiling-band rect
 * north edge @ 23.59; 3 = floor rect north edge @ 23.84. The last two sit in
 * the hall after the move and would read as a step/void when crossed. */
static const u8 s_m1s00LobbyWallsOff[] = { 27, 7, 3 };
static const s_OwCut s_m1s00LobbyCuts[] = {
    /* The lobby's own 3D door leaves (mesh 1 of NU2_BACK); the hall's door
     * serves both sides. Mesh 0 is the frame and stays. */
    { "NU2_BACK", 1, { OWQ8(98.5f), OWQ8(101.7f), OWQ8(-2.5f), OWQ8(0.1f), OWQ8(23.1f), OWQ8(23.5f) } },
    /* Painted hall north of the lobby's wall (NU_BACK2's far half). */
    { OW_NAME_ANY, -1, { OWQ8(90.0f), OWQ8(110.0f), OWQ8(-9.0f), OWQ8(1.0f), OWQ8(23.7f), OWQ8(30.0f) } },
};
static const s_OwHide s_m1s00LobbyHides[] = {
    { OW_NAME_ANY, -OW_INF, OW_INF, OWQ8(24.0f), OW_INF },     /* backdrop windows, slabs, lights */
    { "BAR_HIDE",  -OW_INF, OW_INF, OWQ8(23.0f), OWQ8(23.5f) }, /* door handle bars */
    { "CYL1_HID",  -OW_INF, OW_INF, OWQ8(23.0f), OWQ8(23.6f) }, /* door window bars */
    { "WWI_HIDE",  -OW_INF, OW_INF, OWQ8(23.0f), OWQ8(23.5f) }, /* transom; the hall keeps its own */
};

static const s_OwRect s_m1s00YardScope[] = {
    { OWQ8(-28.7f), OWQ8(-22.9f), OWQ8(-70.5f), OWQ8(-51.9f) }, /* west of the porch */
    { OWQ8(-16.5f), OWQ8(-10.7f), OWQ8(-70.5f), OWQ8(-51.9f) }, /* east of the porch */
    { OWQ8(-22.9f), OWQ8(-16.5f), OWQ8(-68.5f), OWQ8(-51.9f) }, /* in front of the porch */
    { OWQ8(-20.9f), OWQ8(-18.5f), OWQ8(-68.9f), OWQ8(-68.5f) }, /* porch notch to the door plane */
};
/* 12 / 13 = the door plane run -20.9..-18.5 @ z -68.9; 146 = the porch
 * floor's edge on the same plane. */
static const u8 s_m1s00YardWallsOff[] = { 12, 13, 146 };
static const s_OwHide s_m1s00YardHides[] = {
    { "GATE_HID", OWQ8(-21.5f), OWQ8(-18.0f), OWQ8(-69.2f), OWQ8(-68.4f) }, /* south gate leaves; the hall's door serves */
};

static const s_OwIsland s_m1s00Islands[] = {
    { 3, 0, 0, 0, 0,
      s_m1s00HallScope, ARRAY_SIZE(s_m1s00HallScope),
      s_m1s00HallWallsOff, ARRAY_SIZE(s_m1s00HallWallsOff),
      NULL, 0,
      s_m1s00HallHides, ARRAY_SIZE(s_m1s00HallHides) },
    { 2, 0, OWQ8(40.0f), 0, OWQ8(-4.8f),
      s_m1s00LobbyScope, ARRAY_SIZE(s_m1s00LobbyScope),
      s_m1s00LobbyWallsOff, ARRAY_SIZE(s_m1s00LobbyWallsOff),
      s_m1s00LobbyCuts, ARRAY_SIZE(s_m1s00LobbyCuts),
      s_m1s00LobbyHides, ARRAY_SIZE(s_m1s00LobbyHides) },
    { -1, -2, OWQ8(159.7f), OWQ8(0.6f), OWQ8(92.1f),
      s_m1s00YardScope, ARRAY_SIZE(s_m1s00YardScope),
      s_m1s00YardWallsOff, ARRAY_SIZE(s_m1s00YardWallsOff),
      NULL, 0,
      s_m1s00YardHides, ARRAY_SIZE(s_m1s00YardHides) },
};
/* MAP_EVENTS 39/40 = LobbyArrows (POI 38 <-> 33); 42/43 = CourtyardBotArrows
 * (POI 5 <-> 3). */
static const u8 s_m1s00Events[] = { 39, 40, 42, 43 };

/* Hall chunk door models. NU2_FAR is the 3D lobby door (both faces), SC2FT5
 * meshes 2/6 its flat face and window panes, meshes 1/3 the courtyard door;
 * BARX11_H are the handle bars (two instances per door). */
static const s_OwLeafRule s_m1s00DoorLobbyRules[] = {
    { "NU2_FAR",  -1, { OWQ8(138.0f), OWQ8(142.0f), OWQ8(-2.6f), OWQ8(0.1f), OWQ8(18.0f), OWQ8(18.7f) } },
    { "SC2FT5",    2, { OWQ8(138.0f), OWQ8(142.0f), OWQ8(-2.6f), OWQ8(0.1f), OWQ8(18.0f), OWQ8(18.7f) } },
    { "SC2FT5",    6, { OWQ8(138.0f), OWQ8(142.0f), OWQ8(-2.6f), OWQ8(0.1f), OWQ8(18.0f), OWQ8(18.7f) } },
    { "BARX11_H", -1, { OWQ8(138.0f), OWQ8(142.0f), OWQ8(-2.6f), OWQ8(0.1f), OWQ8(18.0f), OWQ8(18.7f) } },
};
static const s_OwLeafRule s_m1s00DoorYardRules[] = {
    { "SC2FT5",    1, { OWQ8(138.0f), OWQ8(142.0f), OWQ8(-2.6f), OWQ8(0.1f), OWQ8(23.0f), OWQ8(23.5f) } },
    { "SC2FT5",    3, { OWQ8(138.0f), OWQ8(142.0f), OWQ8(-2.6f), OWQ8(0.1f), OWQ8(23.0f), OWQ8(23.5f) } },
    { "BARX11_H", -1, { OWQ8(138.0f), OWQ8(142.0f), OWQ8(-2.6f), OWQ8(0.1f), OWQ8(23.0f), OWQ8(23.5f) } },
};
static const s_OwDoor s_m1s00Doors[] = {
    { 3, 0, OWQ8(18.41f), OWQ8(138.4f), OWQ8(141.6f), OWQ8(140.0f), OWQ8(1.6f),
      s_m1s00DoorLobbyRules, ARRAY_SIZE(s_m1s00DoorLobbyRules) },
    { 3, 0, OWQ8(23.2f),  OWQ8(138.4f), OWQ8(141.6f), OWQ8(140.0f), OWQ8(1.6f),
      s_m1s00DoorYardRules, ARRAY_SIZE(s_m1s00DoorYardRules) },
};

static const s_OwCluster s_clusters[] = {
    { MapIdx_MAP1_S00,
      s_m1s00Islands, ARRAY_SIZE(s_m1s00Islands),
      s_m1s00Events, ARRAY_SIZE(s_m1s00Events),
      s_m1s00Doors, ARRAY_SIZE(s_m1s00Doors) },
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

/* Swinging door runtime. */
typedef struct
{
    s_Primitive* src;
    u8           vi[4];
} s_OwLeafPrim;

typedef struct
{
    const s_IpdHeader* owner; /* chunk buffer the prims live in */
    s_ModelHeader*     model;
    s_MeshHeader*      mesh;
    MATRIX             inst;  /* model -> merged world, q8 translation */
    int                primCount;
    s_OwLeafPrim       prims[OW_LEAF_PRIMS];
} s_OwLeafGroup;

typedef struct
{
    s32           hingeX;  /* merged q8 */
    int           dirSign; /* +1: leaf extends toward +X from its hinge */
    int           groupCount;
    s_OwLeafGroup groups[OW_LEAF_GROUPS];
} s_OwLeaf;

typedef struct
{
    const s_OwDoor* def;
    s32             planeZ, x0, x1; /* merged q8 */
    s32             angle;          /* Q12 angle; > 0 opens toward +Z */
    int             pushing;
    int             pushSign;
    s_OwLeaf        leaves[2];      /* 0 = left (min X), 1 = right */
} s_OwDoorState;

static s_OwDoorState s_doors[OW_MAX_DOORS];
static int           s_doorCount = 0;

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
    return Island_ForCell(FLOOR_TO_STEP(xq8, OW_CELL_Q8), FLOOR_TO_STEP(zq8, OW_CELL_Q8));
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
        if (island != NULL && (island->offX | island->offY | island->offZ) != 0)
        {
            s16 ox = (s16)(island->offX >> 4);
            s16 oz = (s16)(island->offZ >> 4);
            s32 oy = island->offY >> 4;
            rd->lim_sw.min_hx += ox; rd->lim_sw.max_hx += ox;
            rd->lim_sw.min_hz += oz; rd->lim_sw.max_hz += oz;
            rd->lim_rd.min_hx += ox; rd->lim_rd.max_hx += ox;
            rd->lim_rd.min_hz += oz; rd->lim_rd.max_hz += oz;
            rd->lim_rd_max_hy += oy;
            rd->lim_rd_min_hy += oy;
            rd->ofs_watch_hy  += oy;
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

static void Doors_Reset(void)
{
    int d;

    memset(s_doors, 0, sizeof(s_doors));
    s_doorCount = 0;
    if (s_cluster == NULL)
    {
        return;
    }
    for (d = 0; d < s_cluster->doorCount && d < OW_MAX_DOORS; d++)
    {
        const s_OwDoor*   def    = &s_cluster->doors[d];
        const s_OwIsland* island = Island_ForCell(def->cellX, def->cellZ);
        s32               offX   = island ? island->offX : 0;
        s32               offZ   = island ? island->offZ : 0;
        s_OwDoorState*    st     = &s_doors[s_doorCount++];

        st->def               = def;
        st->planeZ            = def->planeZ + offZ;
        st->x0                = def->hingeL + offX;
        st->x1                = def->hingeR + offX;
        st->leaves[0].hingeX  = def->hingeL + offX;
        st->leaves[0].dirSign = 1;
        st->leaves[1].hingeX  = def->hingeR + offX;
        st->leaves[1].dirSign = -1;
    }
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
    Doors_Reset();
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

/* All four vertices of `prim` inside `box`; also returns the prim's X centre. */
static int Prim_InBox(const s_MeshHeader* mesh, const s_Primitive* prim, const s_IpdModelInstance* inst,
                      s32 cellBoundX, s32 cellBoundZ, const s_OwBox* box, s32* centerX)
{
    s32 v, sum = 0;

    for (v = 0; v < 4; v++)
    {
        s32 vi = prim->field_C[v];
        s32 wx, wy, wz;

        if (vi >= mesh->vertexCount)
        {
            return 0;
        }
        Instance_WorldQ8(inst, cellBoundX, cellBoundZ,
                         mesh->verticesXy[vi].vx, mesh->verticesXy[vi].vy, mesh->verticesZ[vi],
                         &wx, &wy, &wz);
        if (!Box_Contains(box, wx, wy, wz))
        {
            return 0;
        }
        sum += wx;
    }
    *centerX = sum / 4;
    return 1;
}

static int Instance_InBox(const s_IpdModelInstance* inst, s32 cellBoundX, s32 cellBoundZ, const s_OwBox* box)
{
    const s_ModelHeader* model = inst->modelHdr;
    s32                  mi, v;

    for (mi = 0; mi < model->meshCount; mi++)
    {
        const s_MeshHeader* mesh = &model->meshHdrs[mi];

        for (v = 0; v < mesh->vertexCount; v++)
        {
            s32 wx, wy, wz;

            Instance_WorldQ8(inst, cellBoundX, cellBoundZ,
                             mesh->verticesXy[v].vx, mesh->verticesXy[v].vy, mesh->verticesZ[v],
                             &wx, &wy, &wz);
            if (!Box_Contains(box, wx, wy, wz))
            {
                return 0;
            }
        }
    }
    return 1;
}

static s32 Chunk_InstanceUses(const s_IpdHeader* ipdHdr, const s_ModelHeader* model)
{
    s32 b, uses = 0;

    for (b = 0; b < ipdHdr->modelBufferCount; b++)
    {
        const s_IpdModelBuffer*   buf = &ipdHdr->modelBuffers[b];
        const s_IpdModelInstance* i2;

        for (i2 = buf->modelInstances; i2 < &buf->modelInstances[buf->modelInstanceCount]; i2++)
        {
            if (i2->modelHdr == model)
            {
                uses++;
            }
        }
    }
    return uses;
}

/* Remove every prim of this (single-instance) model whose vertices all fall
 * inside a matching cut box. The prim array lives in the chunk buffer, so
 * compacting in place is safe; a reload re-parses the file and this runs again. */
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
            s32          c, cx;
            int          cut = 0;

            for (c = 0; c < island->cutCount && !cut; c++)
            {
                const s_OwCut* rule = &island->cuts[c];

                if (!Name_Matches(rule->model, &model->name) || (rule->mesh >= 0 && rule->mesh != mi))
                {
                    continue;
                }
                cut = Prim_InBox(mesh, prim, inst, cellBoundX, cellBoundZ, &rule->box, &cx);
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

/* Every height in the chunk is absolute (the anchor only carries X/Z), so a
 * vertical move patches instance translations, billboards and the collision
 * block's heights in place. */
static void Chunk_ShiftY(s_IpdHeader* ipdHdr, s32 offY)
{
    s_IpdCollisionData* cd = &ipdHdr->collisionData;
    s32                 b, i;

    for (b = 0; b < ipdHdr->modelBufferCount; b++)
    {
        s_IpdModelBuffer*   buf = &ipdHdr->modelBuffers[b];
        s_IpdModelInstance* inst;

        for (inst = buf->modelInstances; inst < &buf->modelInstances[buf->modelInstanceCount]; inst++)
        {
            inst->mat.t[1] += offY;
        }
        for (i = 0; i < buf->field_1 && buf->field_10 != NULL; i++)
        {
            buf->field_10[i].vy = (s16)(buf->field_10[i].vy + offY);
        }
    }

    if (cd->subcellRanges == NULL)
    {
        return;
    }
    for (i = 0; i < (s32)cd->surfaceCount && cd->surfaces != NULL; i++)
    {
        cd->surfaces[i].baseGroundHeight = (q7_8)(cd->surfaces[i].baseGroundHeight + offY);
    }
    for (i = 0; i < (s32)cd->splitVertexCount && cd->splitVertices != NULL; i++)
    {
        cd->splitVertices[i].vy = (s16)(cd->splitVertices[i].vy + offY);
    }
    for (i = 0; i < (s32)cd->field_8_24 && cd->ptr_18 != NULL; i++)
    {
        cd->ptr_18[i].offset.vy = (s16)(cd->ptr_18[i].offset.vy + offY);
    }
}

static void Leaf_AddPrim(s_OwDoorState* st, int leafIdx, const s_IpdHeader* owner, s_ModelHeader* model,
                         s_MeshHeader* mesh, const MATRIX* inst, s_Primitive* prim)
{
    s_OwLeaf*      leaf  = &st->leaves[leafIdx];
    s_OwLeafGroup* group = NULL;
    int            g;

    for (g = 0; g < leaf->groupCount; g++)
    {
        if (leaf->groups[g].mesh == mesh && leaf->groups[g].owner == owner)
        {
            group = &leaf->groups[g];
            break;
        }
    }
    if (group == NULL)
    {
        if (leaf->groupCount >= OW_LEAF_GROUPS)
        {
            return;
        }
        group            = &leaf->groups[leaf->groupCount++];
        group->owner     = owner;
        group->model     = model;
        group->mesh      = mesh;
        group->inst      = *inst;
        group->primCount = 0;
    }
    if (group->primCount >= OW_LEAF_PRIMS)
    {
        return;
    }
    group->prims[group->primCount].src = prim;
    memcpy(group->prims[group->primCount].vi, prim->field_C, 4);
    group->primCount++;
}

static void Doors_ForgetChunk(const s_IpdHeader* ipdHdr)
{
    int d, l, g;

    for (d = 0; d < s_doorCount; d++)
    {
        for (l = 0; l < 2; l++)
        {
            s_OwLeaf* leaf = &s_doors[d].leaves[l];
            int       kept = 0;

            for (g = 0; g < leaf->groupCount; g++)
            {
                if (leaf->groups[g].owner != ipdHdr)
                {
                    if (kept != g)
                    {
                        leaf->groups[kept] = leaf->groups[g];
                    }
                    kept++;
                }
            }
            leaf->groupCount = kept;
        }
    }
}

/* Take this chunk's door models out of the static draw and into the leaves.
 * Whole-instance rules hide the instance (the model may be shared with other
 * doors); mesh rules degenerate the prims in place, which the drawer's NCLIP
 * test drops, while the material pass still patches their pages. Leaf draws
 * copy the live prim and restore the vertex indices. */
static void Doors_CaptureChunk(s_IpdHeader* ipdHdr, const s_OwIsland* island)
{
    s32 cellBoundX = ipdHdr->cellX * OW_CELL_Q8;
    s32 cellBoundZ = ipdHdr->cellZ * OW_CELL_Q8;
    int d, r, b;

    for (d = 0; d < s_doorCount; d++)
    {
        s_OwDoorState*  st  = &s_doors[d];
        const s_OwDoor* def = st->def;
        s32             captured = 0;

        if (def->cellX != ipdHdr->cellX || def->cellZ != ipdHdr->cellZ)
        {
            continue;
        }

        for (r = 0; r < def->ruleCount; r++)
        {
            const s_OwLeafRule* rule = &def->rules[r];

            for (b = 0; b < ipdHdr->modelBufferCount; b++)
            {
                s_IpdModelBuffer*   buf = &ipdHdr->modelBuffers[b];
                s_IpdModelInstance* inst;

                for (inst = buf->modelInstances; inst < &buf->modelInstances[buf->modelInstanceCount]; inst++)
                {
                    s_ModelHeader* model = inst->modelHdr;
                    MATRIX         world;
                    s32            mi;

                    if (model == NULL || !Name_Matches(rule->model, &model->name))
                    {
                        continue;
                    }
                    world       = inst->mat;
                    world.t[0] += cellBoundX + island->offX;
                    world.t[2] += cellBoundZ + island->offZ;

                    if (rule->mesh < 0)
                    {
                        if (!Instance_InBox(inst, cellBoundX, cellBoundZ, &rule->box))
                        {
                            continue;
                        }
                        for (mi = 0; mi < model->meshCount; mi++)
                        {
                            s_MeshHeader* mesh = &model->meshHdrs[mi];
                            s32           p;

                            for (p = 0; p < mesh->primitiveCount; p++)
                            {
                                s_Primitive* prim = &mesh->primitives[p];
                                s32          cx, v, sum = 0;

                                for (v = 0; v < 4; v++)
                                {
                                    s32 vi = prim->field_C[v];
                                    s32 wx, wy, wz;
                                    if (vi >= mesh->vertexCount) { vi = 0; }
                                    Instance_WorldQ8(inst, cellBoundX, cellBoundZ,
                                                     mesh->verticesXy[vi].vx, mesh->verticesXy[vi].vy, mesh->verticesZ[vi],
                                                     &wx, &wy, &wz);
                                    sum += wx;
                                }
                                cx = sum / 4;
                                Leaf_AddPrim(st, cx < def->centerX ? 0 : 1, ipdHdr, model, mesh, &world, prim);
                                captured++;
                            }
                        }
                        inst->modelHdr = NULL;
                    }
                    else
                    {
                        s_MeshHeader* mesh;
                        s32           p;

                        if (rule->mesh >= model->meshCount)
                        {
                            continue;
                        }
                        if (Chunk_InstanceUses(ipdHdr, model) != 1)
                        {
                            SH_LOG("[OPENWORLD] door rule %s mesh %d: model has several instances, skipped",
                                   rule->model, (int)rule->mesh);
                            continue;
                        }
                        mesh = &model->meshHdrs[rule->mesh];
                        for (p = 0; p < mesh->primitiveCount; p++)
                        {
                            s_Primitive* prim = &mesh->primitives[p];
                            s32          cx;

                            if (!Prim_InBox(mesh, prim, inst, cellBoundX, cellBoundZ, &rule->box, &cx))
                            {
                                continue;
                            }
                            Leaf_AddPrim(st, cx < def->centerX ? 0 : 1, ipdHdr, model, mesh, &world, prim);
                            prim->field_C[1] = prim->field_C[0];
                            prim->field_C[2] = prim->field_C[0];
                            prim->field_C[3] = prim->field_C[0];
                            captured++;
                        }
                    }
                }
            }
        }
        SH_LOG("[OPENWORLD] door %d: %d prims captured (%d/%d groups)",
               d, (int)captured, s_doors[d].leaves[0].groupCount, s_doors[d].leaves[1].groupCount);
    }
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

    /* A buffer reused for another cell must stop answering for its old island
     * and its old door leaves. */
    for (k = 0; k < s_cluster->islandCount; k++)
    {
        if (s_islandColl[k] == &ipdHdr->collisionData)
        {
            s_islandColl[k] = NULL;
        }
    }
    Doors_ForgetChunk(ipdHdr);

    island = Island_ForCell(ipdHdr->cellX, ipdHdr->cellZ);
    if (island == NULL)
    {
        return;
    }
    s_islandColl[Island_Idx(island)] = &ipdHdr->collisionData;

    /* Collision is anchored at positionX/Z (q8); everything else in it is
     * relative, so the anchor alone moves the whole room's collision on XZ. */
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
    if (island->cutCount > 0)
    {
        for (b = 0; b < ipdHdr->modelBufferCount; b++)
        {
            s_IpdModelBuffer*   buf = &ipdHdr->modelBuffers[b];
            s_IpdModelInstance* inst;

            for (inst = buf->modelInstances; inst < &buf->modelInstances[buf->modelInstanceCount]; inst++)
            {
                if (inst->modelHdr != NULL && Chunk_InstanceUses(ipdHdr, inst->modelHdr) == 1)
                {
                    cut += Model_CutPrims(inst->modelHdr, inst, cellBoundX, cellBoundZ, island);
                }
            }
        }
    }

    /* Door leaves are captured in original coordinates, then the vertical
     * move lands on the instance translations they copied. */
    Doors_CaptureChunk(ipdHdr, island);
    if (island->offY != 0)
    {
        int d, l, g;

        Chunk_ShiftY(ipdHdr, island->offY);
        for (d = 0; d < s_doorCount; d++)
        {
            for (l = 0; l < 2; l++)
            {
                for (g = 0; g < s_doors[d].leaves[l].groupCount; g++)
                {
                    if (s_doors[d].leaves[l].groups[g].owner == ipdHdr)
                    {
                        s_doors[d].leaves[l].groups[g].inst.t[1] += island->offY;
                    }
                }
            }
        }
    }

    SH_LOG("[OPENWORLD] chunk (%d,%d) relocated by (%d,%d,%d) q8: %d instances hidden, %d prims cut",
           (int)ipdHdr->cellX, (int)ipdHdr->cellZ, (int)island->offX, (int)island->offY, (int)island->offZ,
           (int)hidden, (int)cut);
}

/* ------------------------------------------------------------------------
 * Swinging doors: pushed open by whoever walks into the doorway, close on
 * their own once the doorway is clear. The leaves have no collision of their
 * own (the doorway's split lines are open); they open fast enough to be out
 * of the way by the time the player reaches the plane.
 * ---------------------------------------------------------------------- */

static void Door_Update(s_OwDoorState* st)
{
    const VECTOR3* p    = &g_SysWork.playerWork.player.position;
    s32            px   = Q12_TO_Q8(p->vx);
    s32            pz   = Q12_TO_Q8(p->vz);
    s32            dz   = pz - st->planeZ;
    s32            target;
    s32            dt   = g_DeltaTime;
    s32            k;
    int            near = (dz > -st->def->depth && dz < st->def->depth &&
                           px > st->x0 - OWQ8(0.5f) && px < st->x1 + OWQ8(0.5f));

    if (near)
    {
        if (!st->pushing)
        {
            st->pushing  = 1;
            st->pushSign = (dz < 0) ? 1 : -1; /* away from the pusher */
        }
        target = st->pushSign * Q12_ANGLE(95.0f);
    }
    else
    {
        st->pushing = 0;
        target      = 0;
    }

    if (dt > Q12(0.1f))
    {
        dt = Q12(0.1f);
    }
    /* Opening 10/s, closing 4/s: first-order approach. */
    k = FP_MULTIPLY(dt, near ? Q12(10.0f) : Q12(4.0f), Q12_SHIFT);
    if (k > Q12(1.0f))
    {
        k = Q12(1.0f);
    }
    st->angle += FP_MULTIPLY(target - st->angle, k, Q12_SHIFT);
    if (!near && st->angle > -8 && st->angle < 8)
    {
        st->angle = 0;
    }
}

/* Compose the leaf's swing about its hinge with the group's instance
 * transform: p' = R (p - H) + H with R = rotation about Y (PSX RotMatrixY
 * layout [[c,0,s],[0,1,0],[-s,0,c]]). */
static void Leaf_Compose(MATRIX* out, const MATRIX* inst, s32 hingeX, s32 hingeZ, s32 angle)
{
    s32 c = Math_Cos(angle);
    s32 s = Math_Sin(angle);
    s32 j;
    s32 dx = inst->t[0] - hingeX;
    s32 dz = inst->t[2] - hingeZ;

    for (j = 0; j < 3; j++)
    {
        out->m[0][j] = (s16)((c * inst->m[0][j] + s * inst->m[2][j]) >> 12);
        out->m[1][j] = inst->m[1][j];
        out->m[2][j] = (s16)((-s * inst->m[0][j] + c * inst->m[2][j]) >> 12);
    }
    out->t[0] = ((c * dx + s * dz) >> 12) + hingeX;
    out->t[1] = inst->t[1];
    out->t[2] = ((-s * dx + c * dz) >> 12) + hingeZ;
}

static void Leaf_Draw(s_OwDoorState* st, s_OwLeaf* leaf, GsOT* ot, s32 drawArg)
{
    /* Leaf-local offset d along +X from the hinge lands at z' = -sin(phi) d,
     * so a leaf extending toward +X needs a negative angle to swing toward
     * +Z; a leaf extending toward -X needs the opposite. */
    s32 phi = -st->angle * leaf->dirSign;
    int g;

    for (g = 0; g < leaf->groupCount; g++)
    {
        s_OwLeafGroup* group = &leaf->groups[g];
        s_ModelHeader  model;
        s_MeshHeader   mesh;
        s_Primitive    prims[OW_LEAF_PRIMS];
        s_ModelInfo    modelInfo;
        GsCOORDINATE2  coord;
        MATRIX         worldMat, viewMat;
        int            p;

        if (group->primCount == 0 || group->model == NULL)
        {
            continue;
        }
        for (p = 0; p < group->primCount; p++)
        {
            prims[p] = *group->prims[p].src;
            memcpy(prims[p].field_C, group->prims[p].vi, 4);
        }
        mesh                = *group->mesh;
        mesh.primitives     = prims;
        mesh.primitiveCount = (u8)group->primCount;
        model               = *group->model;
        model.meshCount     = 1;
        model.meshHdrs      = &mesh;

        modelInfo.field_0  = 0;
        modelInfo.coord    = &coord;
        modelInfo.modelHdr = &model;
        modelInfo.modelIdx = 0;
        coord.flg   = true;
        coord.super = NULL;
        Leaf_Compose(&coord.workm, &group->inst, leaf->hingeX, st->planeZ, phi);
        Vw_CoordToWorldAndViewMatrices(&coord, &worldMat, &viewMat);
        func_80057090(&modelInfo, ot, drawArg, &viewMat, &worldMat, 0);
    }
}

void Pc_Openworld_DoorsDraw(GsOT* ot, s32 drawArg)
{
    int d;

    if (!Pc_Openworld_Active())
    {
        return;
    }
    for (d = 0; d < s_doorCount; d++)
    {
        Door_Update(&s_doors[d]);
        Leaf_Draw(&s_doors[d], &s_doors[d].leaves[0], ot, drawArg);
        Leaf_Draw(&s_doors[d], &s_doors[d].leaves[1], ot, drawArg);
    }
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
