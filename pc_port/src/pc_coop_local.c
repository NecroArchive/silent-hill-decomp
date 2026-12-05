/* Local same-screen co-op (Arcade1Up branch).
 *
 * Player 2 is a second Harry run by the engine's own player code: each frame,
 * after player 1 has updated, drawn and attacked, player 2's saved state is
 * swapped into the player globals (Pc_PlayerControl_SwapState), along with its
 * inventory and its weapon resources, player 2's pad is swapped into
 * g_Controller0, and the same Player_Update / draw / Player_CombatUpdate
 * sequence runs again. Then everything is swapped back, so the camera, events,
 * doors and pickups only ever see player 1.
 *
 * Whatever is swapped out lives in the s_other* buffers. That is player 2
 * except while player 2 owns the inventory or map screen, when player 2 is
 * live for the whole screen and player 1 waits in the buffers.
 *
 * Each player has their own inventory, started as a copy of player 1's when
 * player 2 joins: pickups go to both, a key item used on the world leaves
 * both, and ammo and healing are spent from the user's own. The weapon
 * animation bank and the held model exist once, so they are swapped too; the
 * weapon sound bank is in SPU memory and is not -- it is whichever weapon was
 * equipped last.
 *
 * A player whose death animation ends while the other is still up comes back
 * beside them a few seconds later; with both down it is game over.
 *
 * One screen for two: the game's own camera is aimed at the point between the
 * players (vc_util.c asks Pc_Coop_CameraSubject), and the projection widens as
 * they spread apart (Pc_Coop_CameraApply). At the widest view a player who
 * would leave the picture keeps running on the spot until the other comes
 * closer. The alternate cameras are off while two players are set, since
 * they steer from player 1's mouse and stick.
 *
 * Player 2 wears a stock body (player2_character, Cybil by default) on its own
 * copy of the bone coords. */
#include "pc_coop_local.h"
#include "pc_arcade_p2.h"
#include <psyq/libgte.h>
#include "game.h"
#include "bodyprog/bodyprog.h"
#include "bodyprog/item_screens.h"
#include "bodyprog/math/math.h"
#include "bodyprog/player.h"
#include "bodyprog/screen/cutscene_border.h"
#include "bodyprog/screen/screen_data.h"
#include "bodyprog/sys/joy.h"
#include "main/fsqueue.h"
#include "maps/characters/harry.h"
#include "pc_config.h"
#include "pc_inventory_guard.h"
#include "pc_playas.h"
#include "control_style.h"
#include "bodyprog/view/vw_system.h"
#include <psyq/libgs.h>
#include "sh_log.h"

#include <stdlib.h>
#include <string.h>

extern size_t Pc_PlayerControl_StateSize(void);
extern void   Pc_PlayerControl_SwapState(u8* other);
extern void   Pc_PlayerControl_CopyState(u8* dst);
extern void   Pc_PlayerControl_LoadState(const u8* src);
extern int    g_DebugThirdPersonCam;
extern int    g_PcFpsCam;

#define COOP_TELEPORT     Q12(20.0f) /* beyond this player 2 is moved beside player 1 */
/* One frame's move of more than this is a warp (a door, a scripted move), not
 * walking: player 2 is brought along, and the screen leash leaves it alone. */
#define COOP_WARP         Q12(2.0f)
#define COOP_BEHIND       Q12(0.8f)
#define COOP_RESPAWN_TIME Q12(4.0f)

/* Weapon-bound animation entries GameFs_WeaponInfoUpdate rewrites. */
#define COOP_WEAPON_ANIM_FIRST 56
#define COOP_WEAPON_ANIM_COUNT 20

/* Widest view, as a share of the game's projection distance: 60% is about
 * 100 degrees across, the most the fixed shots take before they bend. */
#define COOP_ZOOM_MIN      0.60f
/* Share of the half-screen a player may use before the view widens; the leash
 * allows a little more, so the zoom always moves first. */
#define COOP_ZOOM_MARGIN   0.80f
#define COOP_LEASH_MARGIN  0.92f
#define COOP_SCREEN_HALF_W 160.0f
#define COOP_SCREEN_HALF_H 112.0f
#define COOP_DOLLY_MAX     (3.0f * 256.0f) /* furthest pull-back, Q8 */
#define COOP_NEAR_Z        (1.0f * 256.0f) /* nobody nearer the lens than this, Q8 */
/* Players are framed by the waist: the game's own chase shots often crop the
 * feet or head of a lone player, so a whole-body test would zoom out with the
 * players standing together. */
#define COOP_FRAME_LIFT    Q12(-0.9f)

int g_PcCoopP2Pass = 0;

typedef struct
{
    s_InventoryItem items[INV_ITEM_COUNT_MAX];
    u8              equippedWeapon;
    u8              inventorySlotCount;
    q19_12          healthSaturation;
} s_CoopInventory;

typedef struct
{
    void*  p;
    size_t n;
} s_CoopRange;

static int              s_twoPlayers;
static int              s_joined;
static u8*              s_otherState;
static s_CoopInventory  s_otherInv;
static u8*              s_otherWeapon;
static s_CoopRange      s_weaponRanges[10];
static int              s_weaponRangeCount;
static size_t           s_weaponSize;

static s_ControllerData s_p2Cont;
static s_ControllerData s_p1Saved;
static int              s_p1Overridden;   /* g_Controller0 holds something other than player 1's parse */

static int              s_menuOwner;      /* 2 while player 2 is live for an inventory/map screen */
static int              s_menuPending;    /* frames left for player 2's menu press to open a screen */

static int              s_dead[2];        /* [0] player 1, [1] player 2: death animation done */
static q19_12           s_deadTime[2];
static int              s_placeNextPass;  /* put player 2 beside player 1 on its next pass */
static s8               s_lastMapIdx = -1;
static int              s_p2Live;         /* player 2 took its turn this frame and is alive */
static int              s_mirroring;
static u8               s_npcTargetsP2[NPC_COUNT_MAX];

static VECTOR3          s_p1LastPass;     /* player 1 where player 2 last took a turn */
static int              s_p1LastValid;
static VECTOR3          s_p2Pos;          /* player 2 for the camera, from its last turn */
static int              s_frameBoth;      /* the camera frames both players */
static int              s_frameP2;        /* player 1 is down: the camera follows player 2 */
static float            s_zoomH;          /* projection distance in use, 0 = the game's own */
static MATRIX           s_viewMat;        /* this frame's camera, world (Q8) to view */
static int              s_viewValid;
static int              s_zoomApplied;
static float            s_dolly;          /* camera pull-back in use, Q8 */
static int              s_styleForced;
static int              s_savedStyle;

static int              s_p2CharaId = -1;
static int              s_p2RigOk;
static int              s_p2T[18][3];
static unsigned char    s_p2Has[18];
static int              s_p2RootY;

static void Coop_MemSwap(u8* a, u8* b, size_t n)
{
    size_t k;

    for (k = 0; k < n; k++)
    {
        u8 t = a[k];
        a[k] = b[k];
        b[k] = t;
    }
}

static void Coop_InvSwap(void)
{
    s_CoopInventory live;

    memcpy(live.items, g_SavegamePtr->items, sizeof(live.items));
    live.equippedWeapon     = g_SavegamePtr->equippedWeapon;
    live.inventorySlotCount = g_SavegamePtr->inventorySlotCount;
    live.healthSaturation   = g_SavegamePtr->healthSaturation;

    memcpy(g_SavegamePtr->items, s_otherInv.items, sizeof(live.items));
    g_SavegamePtr->equippedWeapon     = s_otherInv.equippedWeapon;
    g_SavegamePtr->inventorySlotCount = s_otherInv.inventorySlotCount;
    g_SavegamePtr->healthSaturation   = s_otherInv.healthSaturation;

    s_otherInv = live;
}

/* Built on first use: HELD_ITEM_LM_BUFFER depends on HERO.ILM's size, known
 * only once the file table is up. The held-model slab runs to the next
 * fixed buffer. */
static void Coop_WeaponRangesInit(void)
{
    int i;

    if (s_weaponRangeCount != 0)
        return;

#define COOP_RANGE(ptr, size) \
    (s_weaponRanges[s_weaponRangeCount].p = (void*)(ptr), s_weaponRanges[s_weaponRangeCount++].n = (size_t)(size))
    COOP_RANGE(FS_BUFFER_12, (u8*)FS_BUFFER_4 - (u8*)FS_BUFFER_12);
    COOP_RANGE(HELD_ITEM_LM_BUFFER, (u8*)MAP_CHARA_LM_BUFFER - (u8*)HELD_ITEM_LM_BUFFER);
    COOP_RANGE(&HARRY_BASE_ANIM_INFOS[COOP_WEAPON_ANIM_FIRST], sizeof(s_AnimInfo) * COOP_WEAPON_ANIM_COUNT);
    COOP_RANGE(&g_Player_EquippedWeaponInfo, sizeof(g_Player_EquippedWeaponInfo));
    COOP_RANGE(&g_Player_LastWeaponSelected, sizeof(g_Player_LastWeaponSelected));
    COOP_RANGE(&D_800AF624, sizeof(D_800AF624));
    COOP_RANGE(&D_800AF626, sizeof(D_800AF626));
    COOP_RANGE(&g_WorldGfxWork.heldItem, sizeof(g_WorldGfxWork.heldItem));
    COOP_RANGE(&g_Inventory_EquippedItem, sizeof(g_Inventory_EquippedItem));
#undef COOP_RANGE

    s_weaponSize = 0;
    for (i = 0; i < s_weaponRangeCount; i++)
        s_weaponSize += s_weaponRanges[i].n;
}

static void Coop_WeaponSwap(void)
{
    u8* buf = s_otherWeapon;
    int i;

    for (i = 0; i < s_weaponRangeCount; i++)
    {
        Coop_MemSwap((u8*)s_weaponRanges[i].p, buf, s_weaponRanges[i].n);
        buf += s_weaponRanges[i].n;
    }
}

static void Coop_WeaponCopyFromLive(void)
{
    u8* buf = s_otherWeapon;
    int i;

    for (i = 0; i < s_weaponRangeCount; i++)
    {
        memcpy(buf, s_weaponRanges[i].p, s_weaponRanges[i].n);
        buf += s_weaponRanges[i].n;
    }
}

/* Live player <-> buffered player, everything that is theirs. */
static void Coop_SwapAll(void)
{
    Pc_PlayerControl_SwapState(s_otherState);
    Coop_InvSwap();
    Coop_WeaponSwap();
}

static const s_PlayerWork* Coop_Other(void)
{
    /* playerWork is the first entry of the player swap list. */
    return (const s_PlayerWork*)s_otherState;
}

static void Coop_PadUpdate(void)
{
    s_p2Cont.analogController.status         = 0;
    s_p2Cont.analogController.received_bytes = 1;
    s_p2Cont.analogController.terminal_type  = PadTerminalType_16Button;
    s_p2Cont.analogController.digitalButtons = Pc_ArcadeP2_PadWord();
    s_p2Cont.analogController.rightX         = 0x80;
    s_p2Cont.analogController.rightY         = 0x80;
    s_p2Cont.analogController.leftX          = 0x80;
    s_p2Cont.analogController.leftY          = 0x80;
    Joy_ControllerDataUpdateN(&s_p2Cont, 1);
}

static void Coop_SwapPad(void)
{
    s_ControllerData t = g_GameWork.controllers[0];

    g_GameWork.controllers[0] = s_p2Cont;
    s_p2Cont                  = t;
}

static void Coop_SaveP1Pad(void)
{
    if (!s_p1Overridden)
    {
        s_p1Saved      = g_GameWork.controllers[0];
        s_p1Overridden = 1;
    }
}

static void Coop_PlaceBeside(const VECTOR3* pos, q3_12 yaw)
{
    s_SubCharacter* pl = &g_SysWork.playerWork.player;

    pl->position.vx = pos->vx - FP_MULTIPLY_PRECISE(COOP_BEHIND, Math_Sin(yaw), Q12_SHIFT);
    pl->position.vy = pos->vy;
    pl->position.vz = pos->vz - FP_MULTIPLY_PRECISE(COOP_BEHIND, Math_Cos(yaw), Q12_SHIFT);
    pl->rotation.vy = yaw;
    g_Player_PrevPosition = pl->position;
}

static void Coop_Leash(const VECTOR3* p1Pos, q3_12 p1Yaw)
{
    s_SubCharacter* p2 = &g_SysWork.playerWork.player;
    q19_12          dx = p2->position.vx - p1Pos->vx;
    q19_12          dz = p2->position.vz - p1Pos->vz;
    q19_12          d  = SquareRoot12(FP_MULTIPLY_PRECISE(dx, dx, Q12_SHIFT) + FP_MULTIPLY_PRECISE(dz, dz, Q12_SHIFT));

    if (d > COOP_TELEPORT || abs(p2->position.vy - p1Pos->vy) > Q12(3.0f))
        Coop_PlaceBeside(p1Pos, p1Yaw);
}

static int Coop_Moved(const VECTOR3* a, const VECTOR3* b, q19_12 by)
{
    return abs(a->vx - b->vx) > by || abs(a->vz - b->vz) > by || abs(a->vy - b->vy) > by;
}

/* ---- the shared screen ----------------------------------------------------
 *
 * All in the game camera's own view space (Q8, through s_viewMat, captured
 * before the pull-back below is added). The view first widens, down to
 * COOP_ZOOM_MIN of the game's projection distance; past that the camera backs
 * away along its line of sight, up to COOP_DOLLY_MAX. The chase shots sit
 * under two metres behind their subject, so with the players spread along the
 * view the nearer one would otherwise end up behind the lens. */

static float Coop_BaseH(void)
{
    return (float)g_GameWork.gsScreenHeight;
}

static void Coop_ViewPoint(const VECTOR3* p, float out[3])
{
    const MATRIX* m  = &s_viewMat;
    float         wx = (float)p->vx / 16.0f;
    float         wy = (float)(p->vy + COOP_FRAME_LIFT) / 16.0f;
    float         wz = (float)p->vz / 16.0f;

    out[0] = (m->m[0][0] * wx + m->m[0][1] * wy + m->m[0][2] * wz) / 4096.0f + (float)m->t[0];
    out[1] = (m->m[1][0] * wx + m->m[1][1] * wy + m->m[1][2] * wz) / 4096.0f + (float)m->t[1];
    out[2] = (m->m[2][0] * wx + m->m[2][1] * wy + m->m[2][2] * wz) / 4096.0f + (float)m->t[2];
}

/* How far the camera must back away for a point to sit inside margin of the
 * screen at projection distance h; <= 0 when it already does. */
static float Coop_PointPull(const float v[3], float h, float margin)
{
    float ax   = v[0] < 0.0f ? -v[0] : v[0];
    float ay   = v[1] < 0.0f ? -v[1] : v[1];
    float pull = COOP_NEAR_Z - v[2];
    float t;

    if ((t = ax * h / (COOP_SCREEN_HALF_W * margin) - v[2]) > pull) pull = t;
    if ((t = ay * h / (COOP_SCREEN_HALF_H * margin) - v[2]) > pull) pull = t;
    return pull;
}

static float Coop_PairPull(const VECTOR3* a, const VECTOR3* b, float h, float margin)
{
    float va[3], vb[3];
    float pa, pb;

    Coop_ViewPoint(a, va);
    Coop_ViewPoint(b, vb);
    pa = Coop_PointPull(va, h, margin);
    pb = Coop_PointPull(vb, h, margin);
    return pa > pb ? pa : pb;
}

/* Largest projection distance that frames both without backing away. */
static float Coop_PairH(const VECTOR3* a, const VECTOR3* b, float margin)
{
    const VECTOR3* pts[2] = { a, b };
    float          h      = 1.0e9f;
    int            i;

    for (i = 0; i < 2; i++)
    {
        float v[3];
        float ax, ay;

        Coop_ViewPoint(pts[i], v);
        if (v[2] < COOP_NEAR_Z)
            return 0.0f;
        ax = v[0] < 0.0f ? -v[0] : v[0];
        ay = v[1] < 0.0f ? -v[1] : v[1];
        if (ax > 0.5f && COOP_SCREEN_HALF_W * margin * v[2] / ax < h)
            h = COOP_SCREEN_HALF_W * margin * v[2] / ax;
        if (ay > 0.5f && COOP_SCREEN_HALF_H * margin * v[2] / ay < h)
            h = COOP_SCREEN_HALF_H * margin * v[2] / ay;
    }
    return h;
}

/* At the widest, furthest view, a step that would carry a player out of the
 * picture is taken back: they run on the spot. Only steps that make the
 * framing worse are refused, so walking back toward the other always works,
 * and a warp is never undone. Player 1 is live here and player 2 is in the
 * buffers. */
static void Coop_ScreenLeash(const VECTOR3* p2Before)
{
    VECTOR3* p1   = &g_SysWork.playerWork.player.position;
    VECTOR3* p2   = &((s_PlayerWork*)s_otherState)->player.position;
    float    hMin = Coop_BaseH() * COOP_ZOOM_MIN;
    float    over = Coop_PairPull(p1, p2, hMin, COOP_LEASH_MARGIN);

    if (over <= COOP_DOLLY_MAX || !s_viewValid)
        return;

    if (!Coop_Moved(p2, p2Before, COOP_WARP))
    {
        VECTOR3 back = *p2;

        back.vx = p2Before->vx;
        back.vz = p2Before->vz;
        if (Coop_PairPull(p1, &back, hMin, COOP_LEASH_MARGIN) < over)
        {
            *p2  = back;
            over = Coop_PairPull(p1, p2, hMin, COOP_LEASH_MARGIN);
        }
    }
    if (over > COOP_DOLLY_MAX && s_p1LastValid && !Coop_Moved(p1, &s_p1LastPass, COOP_WARP))
    {
        VECTOR3 back = *p1;

        back.vx = s_p1LastPass.vx;
        back.vz = s_p1LastPass.vz;
        if (Coop_PairPull(&back, p2, hMin, COOP_LEASH_MARGIN) < over)
            *p1 = back;
    }
}

int Pc_Coop_CameraSubject(void* posArg, void* headArg)
{
    VECTOR3* pos  = (VECTOR3*)posArg;
    VECTOR3* head = (VECTOR3*)headArg;
    q19_12   dx, dy, dz;

    if (!s_frameBoth && !s_frameP2)
        return 0;
    dx = s_p2Pos.vx - pos->vx;
    dy = s_p2Pos.vy - pos->vy;
    dz = s_p2Pos.vz - pos->vz;
    if (s_frameBoth)
    {
        dx /= 2;
        dy /= 2;
        dz /= 2;
    }
    pos->vx += dx;  pos->vy += dy;  pos->vz += dz;
    head->vx += dx; head->vy += dy; head->vz += dz;
    return 1;
}

void Pc_Coop_CameraApply(void)
{
    extern int g_DebugCamEnabled;
    float      base = Coop_BaseH();
    float      hMin = base * COOP_ZOOM_MIN;
    float      target;
    float      dollyTarget = 0.0f;
    float      step;

    /* GsWSMATRIX is the game camera's only until the frame's other views (the
     * flashlight's, the item screens') are set, so keep this frame's copy. */
    s_viewMat   = GsWSMATRIX;
    s_viewValid = 1;

    /* Only over the game's plain projection and camera: a cutscene's zoom ramp
     * owns geom_screen_dist, the inventory and pickups draw with their own,
     * and the free camera is the user's. */
    if (!s_frameBoth || g_SysWork.sysState != SysState_Gameplay || g_DebugCamEnabled ||
        vcWork.geom_screen_dist != g_GameWork.gsScreenHeight ||
        vwViewPointInfo.vwcoord.super != NULL)
    {
        if (s_zoomApplied)
        {
            SetGeomScreen(vcWork.geom_screen_dist);
            s_zoomApplied = 0;
        }
        if (!s_frameBoth)
        {
            s_zoomH = 0.0f;
            s_dolly = 0.0f;
        }
        return;
    }

    if (s_zoomH <= 0.0f)
        s_zoomH = base;

    target = Coop_PairH(&g_SysWork.playerWork.player.position, &s_p2Pos, COOP_ZOOM_MARGIN);
    if (target > base)
        target = base;
    if (target < hMin)
    {
        target      = hMin;
        dollyTarget = Coop_PairPull(&g_SysWork.playerWork.player.position, &s_p2Pos, hMin, COOP_ZOOM_MARGIN);
        if (dollyTarget > COOP_DOLLY_MAX)
            dollyTarget = COOP_DOLLY_MAX;
        if (dollyTarget < 0.0f)
            dollyTarget = 0.0f;
    }

    /* Out quickly so nobody is clipped, back in gently. */
    step = (float)g_DeltaTime / 4096.0f;
    if (target < s_zoomH)
        s_zoomH = (s_zoomH - target > step * base * 1.5f) ? s_zoomH - step * base * 1.5f : target;
    else
        s_zoomH = (target - s_zoomH > step * base * 0.35f) ? s_zoomH + step * base * 0.35f : target;
    if (dollyTarget > s_dolly)
        s_dolly = (dollyTarget - s_dolly > step * 1024.0f) ? s_dolly + step * 1024.0f : dollyTarget;
    else
        s_dolly = (s_dolly - dollyTarget > step * 256.0f) ? s_dolly - step * 256.0f : dollyTarget;

    SetGeomScreen((s32)(s_zoomH + 0.5f));
    s_zoomApplied = 1;

    /* The camera's coord is in world space (no parent) and its third column is
     * the line of sight, the same as the view matrix's third row. */
    if (s_dolly > 0.5f)
    {
        MATRIX* c = &vwViewPointInfo.vwcoord.coord;

        c->t[0] -= (s32)(s_viewMat.m[2][0] * s_dolly / 4096.0f);
        c->t[1] -= (s32)(s_viewMat.m[2][1] * s_dolly / 4096.0f);
        c->t[2] -= (s32)(s_viewMat.m[2][2] * s_dolly / 4096.0f);
        vwViewPointInfo.vwcoord.flg = false;
        vwSetViewInfo();
    }
}

/* ---- player 2's body ------------------------------------------------------ */

static s_CharaModel* Coop_P2Model(void)
{
    s_CharaModel* m;

    if (s_p2CharaId < 0)
    {
        s_p2CharaId = Pc_PlayAs_CharaIdByName(g_PcConfig.player2Character);
        s_p2RigOk   = s_p2CharaId != Chara_Harry && Pc_PlayAs_RigFor(s_p2CharaId, s_p2T, s_p2Has, &s_p2RootY);
        SH_LOG("[COOP] player 2 body: %s (chara %d, rig %s)", g_PcConfig.player2Character, s_p2CharaId,
               s_p2RigOk ? "ok" : "none");
    }
    if (s_p2CharaId == Chara_Harry)
        return NULL;
    m = g_WorldGfxWork.registeredCharaModels[s_p2CharaId];
    if (m == NULL || m->charaId != s_p2CharaId || !m->isLoaded || m->lmHdr == NULL)
        return NULL;
    return m;
}

/* The body's own joint offsets on player 2's coords, which the state swap
 * keeps apart from player 1's. Anim_BoneUpdate never rewrites a static
 * translation, but Play As re-asserts player 1's every Player_Update. */
static void Coop_P2RigApply(void)
{
    int i;

    for (i = 1; i < 18; i++)
    {
        if (s_p2Has[i])
        {
            g_SysWork.playerBoneCoords[i].coord.t[0] = s_p2T[i][0];
            g_SysWork.playerBoneCoords[i].coord.t[1] = s_p2T[i][1];
            g_SysWork.playerBoneCoords[i].coord.t[2] = s_p2T[i][2];
        }
    }
}

static void Coop_P2Draw(s_CharaModel* body)
{
    s_CharaModel*      harry = g_WorldGfxWork.registeredCharaModels[Chara_Harry];
    unsigned long long hidden;

    if (body == NULL)
    {
        func_8003DA9C(Chara_Harry, g_SysWork.playerBoneCoords, 1, g_SysWork.playerWork.player.timer_C6, 0);
        return;
    }
    /* Drawn through Harry's row so the held weapon, lighting and flashlight
     * handling stay the player's; the body's in-hand props are hidden only
     * for this draw, since a native NPC of the same character may need them. */
    hidden = Pc_PlayAs_HideProps(body, s_p2CharaId);
    g_WorldGfxWork.registeredCharaModels[Chara_Harry] = body;
    func_8003DA9C(Chara_Harry, g_SysWork.playerBoneCoords, 1, g_SysWork.playerWork.player.timer_C6, 0);
    g_WorldGfxWork.registeredCharaModels[Chara_Harry] = harry;
    Pc_PlayAs_RestoreProps(body, hidden);
}

/* 2 players means the game's own camera; whatever was chosen comes back with
 * 1 player. Runs every frame, so a style picked meanwhile is undone at once. */
static void Coop_CameraModeGuard(void)
{
    if (s_twoPlayers)
    {
        if (g_ControlStyle != ControlStyle_Classic)
        {
            if (!s_styleForced)
            {
                s_savedStyle  = g_ControlStyle;
                s_styleForced = 1;
            }
            Pc_ControlStyleForce(ControlStyle_Classic);
        }
    }
    else if (s_styleForced)
    {
        s_styleForced = 0;
        Pc_ControlStyleForce(s_savedStyle);
    }
}

/* idx 0 is player 1, 1 is player 2; only for the player in the buffers. */
static int Coop_OtherUp(int idx)
{
    return !s_dead[idx] && Coop_Other()->player.health > Q12(0.0f);
}

/* The live player comes back standing beside the buffered one: their pose and
 * position, but the live player's own weapon, inventory and weapon bank. */
static void Coop_RespawnBesideOther(void)
{
    VECTOR3         pos    = Coop_Other()->player.position;
    q3_12           yaw    = Coop_Other()->player.rotation.vy;
    s_PlayerCombat  combat = g_SysWork.playerCombat;
    s_SubCharacter* pl     = &g_SysWork.playerWork.player;
    s_PlayerExtra*  ex     = &g_SysWork.playerWork.extra;

    Pc_PlayerControl_LoadState(s_otherState);
    g_SysWork.playerCombat          = combat;
    g_SysWork.playerCombat.isAiming = false;

    Game_PlayerMovementsReset();
    g_Player_IsDead         = false;
    g_Player_DisableDamage  = false;
    g_Player_DisableControl = false;

    ex->state                 = PlayerState_None;
    ex->upperBodyState        = PlayerUpperBodyState_None;
    ex->lowerBodyState        = PlayerLowerBodyState_None;
    ex->model.stateStep       = 0;
    ex->model.controlState    = 0;
    pl->model.stateStep       = 0;
    pl->model.controlState    = 0;
    pl->model.anim.status     = ANIM_STATUS(HarryAnim_Idle, true);
    pl->model.anim.keyframeIdx = 503;
    pl->model.anim.time       = Q12(503);
    pl->model.anim.alpha      = Q12(1.0f);
    ex->model.anim.status     = ANIM_STATUS(HarryAnim_Idle, true);
    ex->model.anim.keyframeIdx = 503;
    ex->model.anim.time       = Q12(503);
    ex->model.anim.alpha      = Q12(1.0f);
    pl->health                = Q12(100.0f);
    pl->attackReceived        = NO_VALUE;
    Chara_DamageClear(pl);

    /* The copied collision box and weapon tables belong to the other weapon. */
    GameFs_WeaponInfoUpdate();
    Coop_PlaceBeside(&pos, yaw);
}

static int Coop_Alloc(void)
{
    Coop_WeaponRangesInit();
    if (s_otherState == NULL)
        s_otherState = (u8*)calloc(1, Pc_PlayerControl_StateSize());
    if (s_otherWeapon == NULL)
        s_otherWeapon = (u8*)calloc(1, s_weaponSize);
    return s_otherState != NULL && s_otherWeapon != NULL;
}

/* Player 2 starts as a copy of player 1: pose, weapon and inventory. */
static void Coop_Join(void)
{
    if (!Coop_Alloc())
        return;

    Pc_PlayerControl_CopyState(s_otherState);
    memcpy(s_otherInv.items, g_SavegamePtr->items, sizeof(s_otherInv.items));
    s_otherInv.equippedWeapon     = g_SavegamePtr->equippedWeapon;
    s_otherInv.inventorySlotCount = g_SavegamePtr->inventorySlotCount;
    s_otherInv.healthSaturation   = g_SavegamePtr->healthSaturation;
    Coop_WeaponCopyFromLive();

    memset(s_dead, 0, sizeof(s_dead));
    memset(s_deadTime, 0, sizeof(s_deadTime));
    memset(s_npcTargetsP2, 0, sizeof(s_npcTargetsP2));
    s_placeNextPass = 1;
    s_lastMapIdx    = g_SavegamePtr->mapIdx;
    s_p1LastValid   = 0;
    s_frameBoth     = 0;
    s_frameP2       = 0;
    s_joined        = 1;
    SH_LOG("[COOP] player 2 joined");
}

static void Coop_Leave(const char* why)
{
    if (s_menuOwner == 2)
    {
        Coop_SwapAll();
        s_menuOwner = 0;
    }
    s_joined      = 0;
    s_menuPending = 0;
    s_p2Live      = 0;
    s_frameBoth   = 0;
    s_frameP2     = 0;
    memset(s_dead, 0, sizeof(s_dead));
    SH_LOG("[COOP] player 2 left (%s)", why);
}

static void Coop_TakeMenu(void)
{
    Coop_SwapAll();
    s_menuOwner   = 2;
    s_menuPending = 0;
    SH_LOG("[COOP] player 2 has the %s", g_GameWork.gameState == GameState_PaperMapScreen ? "map" : "inventory");
}

static void Coop_ReleaseMenu(void)
{
    /* An item player 2 used on a trigger is acted on by the event system,
     * which reads player 1's record. */
    e_InvItemId used = g_SysWork.playerWork.extra.lastUsedItem;

    g_SysWork.playerWork.extra.lastUsedItem = InvItemId_Unequipped;
    Coop_SwapAll();
    if (used != InvItemId_Unequipped)
        g_SysWork.playerWork.extra.lastUsedItem = used;
    /* The inventory exit showed player 2's weapon hand on the shared model. */
    Gfx_PlayerHeldItemAttach(g_SysWork.playerCombat.weaponAttack);
    s_menuOwner = 0;
    SH_LOG("[COOP] player 2 closed its screen");
}

static int Coop_InGameplay(void)
{
    return g_GameWork.gameState == GameState_InGame && g_SysWork.sysState == SysState_Gameplay;
}

void Pc_Coop_FrameInputPre(void)
{
    Coop_CameraModeGuard();

    /* Restore player 1's own controller before the parse, so its edges are
     * derived from what player 1 actually held last frame. */
    if (s_p1Overridden)
    {
        g_GameWork.controllers[0] = s_p1Saved;
        s_p1Overridden            = 0;
    }
}

void Pc_Coop_FrameInputPost(void)
{
    const s_ControllerConfig* cc = &g_GameWorkPtr->config.controllerConfig;
    s_ControllerData*         c0 = &g_GameWork.controllers[0];

    Coop_PadUpdate();

    if (g_SysWork.sysFlags & SysFlag_DemoActive)
        return;

    if (s_joined)
    {
        if (g_GameWork.gameState == GameState_MainMenu)
            Coop_Leave("title");
        else if (g_SysWork.sysState == SysState_GameOver)
            Coop_Leave("game over");
    }
    if (!s_joined)
        return;

    if (s_menuOwner == 2 && Coop_InGameplay())
        Coop_ReleaseMenu();

    /* Taken over once the screen itself is up: the world still updates on the
     * fade-out frames of SysState_StatusMenu / SysState_MapScreen, and with
     * player 2 live then, the camera and the monsters would follow player 2. */
    if (s_menuPending > 0)
    {
        if (g_GameWork.gameState == GameState_LoadStatusScreen || g_GameWork.gameState == GameState_PaperMapScreen)
            Coop_TakeMenu();
        else if (g_SysWork.sysState != SysState_StatusMenu && g_SysWork.sysState != SysState_MapScreen)
            s_menuPending--;
    }

    if (s_menuOwner == 2)
    {
        Coop_SaveP1Pad();
        *c0 = s_p2Cont;
        return;
    }

    /* Pause and the options screens take either panel. */
    if (g_SysWork.sysState == SysState_GamePaused || g_SysWork.sysState == SysState_OptionsMenu ||
        g_GameWork.gameState == GameState_OptionScreen)
    {
        Coop_SaveP1Pad();
        c0->heldBtnFlags      |= s_p2Cont.heldBtnFlags;
        c0->clickedBtnFlags   |= s_p2Cont.clickedBtnFlags;
        c0->releasedBtnFlags  |= s_p2Cont.releasedBtnFlags;
        c0->pulsedBtnFlags    |= s_p2Cont.pulsedBtnFlags;
        c0->pulsedGuiBtnFlags |= s_p2Cont.pulsedGuiBtnFlags;
        return;
    }

    if (!Coop_InGameplay())
        return;

    /* A player who is down opens nothing; player 1 keeps the inventory and
     * the map when both press on the same frame. */
    if (s_dead[0] && (c0->clickedBtnFlags & (cc->item | cc->map)))
    {
        Coop_SaveP1Pad();
        c0->clickedBtnFlags &= ~(e_ControllerFlags)(cc->item | cc->map);
    }
    if (!s_dead[1] && s_p2Live)
    {
        u16 p2Clicked = (u16)s_p2Cont.clickedBtnFlags;

        if (p2Clicked & (cc->pause | cc->option))
        {
            Coop_SaveP1Pad();
            c0->clickedBtnFlags |= p2Clicked & (cc->pause | cc->option);
        }
        if ((p2Clicked & (cc->item | cc->map)) && !(c0->clickedBtnFlags & (cc->item | cc->map | cc->pause | cc->option)))
        {
            Coop_SaveP1Pad();
            c0->clickedBtnFlags |= p2Clicked & (cc->item | cc->map);
            s_menuPending = 3;
        }
    }
}

int Pc_Coop_PlayerDied(void)
{
    int who = g_PcCoopP2Pass ? 1 : 0;

    if (!s_joined || s_otherState == NULL)
        return 0;
    if (!Coop_OtherUp(1 - who))
        return 0;

    if (!s_dead[who])
    {
        SH_LOG("[COOP] player %d down; back in %d s", who + 1, COOP_RESPAWN_TIME >> Q12_SHIFT);
        s_dead[who]     = 1;
        s_deadTime[who] = 0;
    }
    return 1;
}

int Pc_Coop_Active(void)
{
    return s_joined;
}

const char* Pc_Coop_PlayersLabel(void)
{
    return s_twoPlayers ? "2 PLAYERS" : "1 PLAYER";
}

void Pc_Coop_TogglePlayers(void)
{
    s_twoPlayers = !s_twoPlayers;
    SH_LOG("[COOP] %s", Pc_Coop_PlayersLabel());
}

int Pc_Coop_TwoPlayers(void)
{
    return s_twoPlayers;
}

int Pc_Coop_P2StartClicked(void)
{
    return (s_p2Cont.clickedBtnFlags & ControllerFlag_Start) != 0;
}

void Pc_Coop_ItemAdded(unsigned char itemId, unsigned char count)
{
    s32 slot;

    if (!s_joined || s_mirroring || s_otherState == NULL)
        return;

    s_mirroring = 1;
    Coop_InvSwap();
    slot = Pc_Inventory_AppendSlot(itemId, count);
    if (slot >= 0)
    {
        g_SavegamePtr->items[slot].id_0    = itemId;
        g_SavegamePtr->items[slot].count_1 = count;
    }
    g_SavegamePtr->inventorySlotCount = func_8004F190(g_SavegamePtr);
    Coop_InvSwap();
    s_mirroring = 0;
}

void Pc_Coop_ItemRemoved(unsigned char itemId, unsigned char count)
{
    if (!s_joined || s_mirroring || s_otherState == NULL)
        return;

    s_mirroring = 1;
    Coop_InvSwap();
    Player_ItemRemove(itemId, count);
    Coop_InvSwap();
    s_mirroring = 0;
}

void Pc_Coop_Player2Pass(void)
{
    VECTOR3 p1Pos;
    q3_12   p1Yaw;
    s8      p1Weapon;
    s8      p2Weapon;
    int     savedThirdPerson, savedFps, savedControl2d, savedMovementOriginal;
    VECTOR3 p2Before;
    s_CharaModel* body;
    int     rig;
    u8      rootYSaved = 0;

    s_p2Live = 0;
    if (!s_twoPlayers || s_menuOwner != 0 || (g_SysWork.sysFlags & SysFlag_DemoActive))
    {
        s_frameBoth = 0;
        s_frameP2   = 0;
        return;
    }

    /* Cutscenes, item pickups, doors and menus are player 1's alone, and the
     * scripted code drives "the player" directly, so player 2 sits them out.
     * It is brought back beside player 1 only if player 1 was moved meanwhile
     * (a door, a scripted walk). It also joins only once player 1 is free to
     * move: a copy of a frozen player stays frozen. The camera keeps framing
     * both through a pickup or a message, but not through a cutscene, where
     * player 2 is not drawn. */
    if (g_SysWork.sysState != SysState_Gameplay || g_Player_DisableControl)
    {
        if ((g_SysWork.sysFlags & SysFlag_CutsceneActive) ||
            g_SysWork.cutsceneBorderState != CutsceneBorderState_None)
        {
            s_frameBoth = 0;
            s_frameP2   = 0;
        }
        return;
    }

    if (!s_joined)
    {
        Coop_Join();
        if (!s_joined)
            return;
    }

    if (g_SavegamePtr->mapIdx != s_lastMapIdx)
    {
        s_lastMapIdx    = g_SavegamePtr->mapIdx;
        s_placeNextPass = 1;
    }

    if (s_dead[0])
    {
        s_deadTime[0] += g_DeltaTime;
        if (s_deadTime[0] >= COOP_RESPAWN_TIME && Coop_OtherUp(1))
        {
            Coop_RespawnBesideOther();
            s_dead[0] = 0;
            SH_LOG("[COOP] player 1 back");
        }
    }

    p1Pos    = g_SysWork.playerWork.player.position;
    p1Yaw    = g_SysWork.playerWork.player.rotation.vy;
    p1Weapon = g_SysWork.playerCombat.weaponAttack;

    if (s_p1LastValid && Coop_Moved(&p1Pos, &s_p1LastPass, COOP_WARP))
    {
        s_placeNextPass = 1;
        s_p1LastValid   = 0; /* nothing to take player 1 back to this frame */
    }

    /* Classic camera controls only: the alternate camera modes steer Harry from
     * the mouse and the camera, both of which belong to player 1. */
    savedThirdPerson      = g_DebugThirdPersonCam;
    savedFps              = g_PcFpsCam;
    savedControl2d        = g_PcConfig.control2d;
    savedMovementOriginal = g_PcConfig.movementOriginal;
    g_DebugThirdPersonCam       = 0;
    g_PcFpsCam                  = 0;
    g_PcConfig.control2d        = 0;
    g_PcConfig.movementOriginal = 1;

    Coop_SwapAll();
    Coop_SwapPad();
    g_PcCoopP2Pass = 1;

    if (s_dead[1])
    {
        s_deadTime[1] += g_DeltaTime;
        if (s_deadTime[1] >= COOP_RESPAWN_TIME && Coop_OtherUp(0))
        {
            Coop_RespawnBesideOther();
            s_dead[1] = 0;
            SH_LOG("[COOP] player 2 back");
        }
    }

    if (s_placeNextPass)
    {
        s_placeNextPass = 0;
        if (!s_dead[1] && g_SysWork.playerWork.player.health <= Q12(0.0f))
            g_SysWork.playerWork.player.health = Q12(100.0f);
        Coop_PlaceBeside(&p1Pos, p1Yaw);
    }

    /* The hand meshes for the weapon grip are switched on the one Harry model. */
    p2Weapon = g_SysWork.playerCombat.weaponAttack;
    if (p2Weapon != p1Weapon)
        Gfx_PlayerHeldItemAttach((u8)p2Weapon);

    p2Before = g_SysWork.playerWork.player.position;
    body     = Coop_P2Model();
    rig      = body != NULL && s_p2RigOk;

    /* HB_BASE's rootYOffset seats the feet; the engine applies it inside the
     * pose update, so the body's value holds only for this one. */
    if (rig)
    {
        rootYSaved = ((u8*)FS_BUFFER_0)[0x13];
        ((u8*)FS_BUFFER_0)[0x13] = (u8)s_p2RootY;
    }
    Player_Update(&g_SysWork.playerWork.player, FS_BUFFER_0, g_SysWork.playerBoneCoords);
    if (rig)
    {
        ((u8*)FS_BUFFER_0)[0x13] = rootYSaved;
        Coop_P2RigApply();
    }
    if (!s_dead[0] && !s_dead[1] && g_SysWork.playerWork.player.health > Q12(0.0f))
        Coop_Leash(&p1Pos, p1Yaw);

    if (g_SysWork.playerWork.player.model.anim.flags & AnimFlag_Visible)
    {
        int i;

        for (i = 0; i < HarryBone_Count; i++)
            g_SysWork.playerBoneCoords[i].flg = 0;

        Coop_P2Draw(body);
        Chara_Flag8Clear(&g_SysWork.playerWork.player);
        Player_CombatUpdate(&g_SysWork.playerWork, g_SysWork.playerBoneCoords);
        func_8008A3AC(&g_SysWork.playerWork.player);
    }

    p2Weapon       = g_SysWork.playerCombat.weaponAttack;
    g_PcCoopP2Pass = 0;
    Coop_SwapPad();
    Coop_SwapAll();
    s_p2Live = !s_dead[1];

    /* A player who is down is left out of the framing: the other may roam
     * until the respawn brings them back together. */
    s_frameBoth = s_p2Live && !s_dead[0] && g_SysWork.playerWork.player.health > Q12(0.0f);
    s_frameP2   = s_p2Live && !s_frameBoth && Coop_Other()->player.health > Q12(0.0f);
    if (s_frameBoth)
        Coop_ScreenLeash(&p2Before);
    s_p1LastPass  = g_SysWork.playerWork.player.position;
    s_p1LastValid = 1;
    s_p2Pos       = Coop_Other()->player.position;

    if (p2Weapon != g_SysWork.playerCombat.weaponAttack)
        Gfx_PlayerHeldItemAttach((u8)g_SysWork.playerCombat.weaponAttack);

    g_DebugThirdPersonCam       = savedThirdPerson;
    g_PcFpsCam                  = savedFps;
    g_PcConfig.control2d        = savedControl2d;
    g_PcConfig.movementOriginal = savedMovementOriginal;

    /* Player 1's bones are back; their cached world matrices were computed for
     * player 2's pose. */
    {
        int i;

        for (i = 0; i < HarryBone_Count; i++)
            g_SysWork.playerBoneCoords[i].flg = 0;
    }
}

static s64 Coop_DistSq(const VECTOR3* a, const VECTOR3* b)
{
    s64 dx = a->vx - b->vx;
    s64 dz = a->vz - b->vz;

    return dx * dx + dz * dz;
}

/* Each monster keeps the player it is after until the other one is clearly
 * nearer (under 0.7x the distance), so one standing between the two does not
 * flip targets every frame and abandon an attack halfway. A player who is
 * down is never chosen while the other is up. */
int Pc_Coop_NpcBegin(int npcIdx)
{
    const s_SubCharacter* npc;
    const s_PlayerWork*   p2;
    s64                   d1, d2;
    int                   wantP2;
    int                   p1Down, p2Down;

    if (npcIdx < 0 || npcIdx >= NPC_COUNT_MAX)
        return 0;
    if (!s_p2Live || s_menuOwner != 0)
    {
        s_npcTargetsP2[npcIdx] = 0;
        return 0;
    }

    npc    = &g_SysWork.npcs[npcIdx];
    p2     = Coop_Other();
    d1     = Coop_DistSq(&npc->position, &g_SysWork.playerWork.player.position);
    d2     = Coop_DistSq(&npc->position, &p2->player.position);
    p1Down = s_dead[0] || g_SysWork.playerWork.player.health <= Q12(0.0f);
    p2Down = s_dead[1] || p2->player.health <= Q12(0.0f);

    if (p2Down)
        wantP2 = 0;
    else if (p1Down)
        wantP2 = 1;
    else if (s_npcTargetsP2[npcIdx])
        wantP2 = !(d1 * 100 < d2 * 49);
    else
        wantP2 = d2 * 100 < d1 * 49;

    s_npcTargetsP2[npcIdx] = (u8)wantP2;
    if (!wantP2)
        return 0;

    Pc_PlayerControl_SwapState(s_otherState);
    return 1;
}

void Pc_Coop_NpcEnd(int swapped)
{
    if (swapped)
        Pc_PlayerControl_SwapState(s_otherState);
}
