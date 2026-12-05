/* Local same-screen co-op (Arcade1Up branch).
 *
 * Player 2 is a second Harry run by the engine's own player code: each frame,
 * after player 1 has updated, drawn and attacked, player 2's saved state is
 * swapped into the player globals (Pc_PlayerControl_SwapState), player 2's pad
 * is swapped into g_Controller0, and the same Player_Update / draw /
 * Player_CombatUpdate sequence runs again. Then everything is swapped back, so
 * the camera, events, doors, pickups and the enemies only ever see player 1.
 *
 * Player 2 joins by pressing Start on its panel during gameplay. It carries
 * player 1's weapon (one anim bank and one held model exist), never runs out
 * of ammo (its reloads would otherwise write into the shared inventory), and
 * on death comes back beside player 1 after a few seconds instead of ending
 * the game. It is held near player 1 because the one camera follows player 1. */
#include "pc_coop_local.h"
#include "pc_arcade_p2.h"
#include <psyq/libgte.h>
#include "game.h"
#include "bodyprog/bodyprog.h"
#include "bodyprog/math/math.h"
#include "bodyprog/player.h"
#include "bodyprog/screen/screen_data.h"
#include "bodyprog/sys/joy.h"
#include "pc_config.h"
#include "sh_log.h"

#include <stdlib.h>

extern size_t Pc_PlayerControl_StateSize(void);
extern void   Pc_PlayerControl_SwapState(u8* other);
extern void   Pc_PlayerControl_CopyState(u8* dst);
extern int    g_DebugThirdPersonCam;
extern int    g_PcFpsCam;

#define COOP_SOFT_LEASH   Q12(4.0f)  /* player 2 is held within this of player 1 */
#define COOP_TELEPORT     Q12(8.0f)  /* beyond this (a door, a cut) it is moved beside player 1 */
#define COOP_BEHIND       Q12(0.8f)
#define COOP_RESPAWN_TIME Q12(4.0f)

int g_PcCoopP2Pass = 0;

static u8*              s_p2State;
static s_ControllerData s_p2Cont;
static int              s_joined;
static int              s_placeNextPass;  /* put player 2 beside player 1 on its next pass */
static int              s_dead;
static q19_12           s_deadTime;
static s8               s_lastMapIdx = -1;
static u16              s_prevStartHeld;
static int              s_p2Live;         /* player 2 took its turn this frame and is alive */
static u8               s_npcTargetsP2[NPC_COUNT_MAX];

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

/* Player 2 starts as a copy of player 1 -- same weapon, same anim state -- and
 * is placed behind it on the first pass. */
static void Coop_SpawnFromPlayer1(void)
{
    Pc_PlayerControl_CopyState(s_p2State);
    s_placeNextPass = 1;
    s_dead          = 0;
    s_deadTime      = 0;
}

static void Coop_PlaceBeside(const VECTOR3* p1Pos, q3_12 p1Yaw)
{
    s_SubCharacter* p2 = &g_SysWork.playerWork.player;

    p2->position.vx = p1Pos->vx - FP_MULTIPLY_PRECISE(COOP_BEHIND, Math_Sin(p1Yaw), Q12_SHIFT);
    p2->position.vy = p1Pos->vy;
    p2->position.vz = p1Pos->vz - FP_MULTIPLY_PRECISE(COOP_BEHIND, Math_Cos(p1Yaw), Q12_SHIFT);
    p2->rotation.vy = p1Yaw;
    g_Player_PrevPosition = p2->position;
}

static void Coop_Leash(const VECTOR3* p1Pos, q3_12 p1Yaw)
{
    s_SubCharacter* p2 = &g_SysWork.playerWork.player;
    q19_12          dx = p2->position.vx - p1Pos->vx;
    q19_12          dz = p2->position.vz - p1Pos->vz;
    q19_12          d  = SquareRoot12(FP_MULTIPLY_PRECISE(dx, dx, Q12_SHIFT) + FP_MULTIPLY_PRECISE(dz, dz, Q12_SHIFT));

    if (d > COOP_TELEPORT || abs(p2->position.vy - p1Pos->vy) > Q12(3.0f))
    {
        Coop_PlaceBeside(p1Pos, p1Yaw);
        return;
    }
    if (d > COOP_SOFT_LEASH)
    {
        p2->position.vx = p1Pos->vx + (q19_12)(((s64)dx * COOP_SOFT_LEASH) / d);
        p2->position.vz = p1Pos->vz + (q19_12)(((s64)dz * COOP_SOFT_LEASH) / d);
    }
}

void Pc_Coop_P2Died(void)
{
    if (!s_dead)
    {
        SH_LOG("[COOP] player 2 died; back in %d s", COOP_RESPAWN_TIME >> Q12_SHIFT);
        s_dead     = 1;
        s_deadTime = 0;
    }
}

int Pc_Coop_Active(void)
{
    return s_joined;
}

void Pc_Coop_Player2Pass(void)
{
    VECTOR3 p1Pos;
    q3_12   p1Yaw;
    s8      p1WeaponAttack;
    s8      p1WeaponInvIdx;
    u8      p1TotalAmmo;
    int     savedThirdPerson, savedFps, savedControl2d, savedMovementOriginal;
    u16     startHeld;

    s_p2Live = 0;
    if (g_SysWork.sysFlags & SysFlag_DemoActive)
        return;

    if (s_p2State == NULL)
    {
        s_p2State = (u8*)calloc(1, Pc_PlayerControl_StateSize());
        if (s_p2State == NULL)
            return;
    }

    Coop_PadUpdate();

    startHeld = (u16)(~s_p2Cont.analogController.digitalButtons & 0x0008);
    if (!s_joined)
    {
        if (startHeld && !s_prevStartHeld && g_SysWork.sysState == SysState_Gameplay)
        {
            s_joined = 1;
            Coop_SpawnFromPlayer1();
            SH_LOG("[COOP] player 2 joined");
        }
        s_prevStartHeld = startHeld;
        return;
    }
    s_prevStartHeld = startHeld;

    if (g_SavegamePtr->mapIdx != s_lastMapIdx)
    {
        s_lastMapIdx    = g_SavegamePtr->mapIdx;
        s_placeNextPass = 1;
    }

    /* Cutscenes, item pickups, doors and menus are player 1's alone, and the
     * scripted code drives "the player" directly, so player 2 sits them out and
     * is brought back beside player 1 afterwards. */
    if (g_SysWork.sysState != SysState_Gameplay || g_Player_DisableControl)
    {
        s_placeNextPass = 1;
        return;
    }

    if (s_dead)
    {
        s_deadTime += g_DeltaTime;
        if (s_deadTime >= COOP_RESPAWN_TIME)
        {
            Coop_SpawnFromPlayer1();
            SH_LOG("[COOP] player 2 respawned");
        }
    }

    p1Pos          = g_SysWork.playerWork.player.position;
    p1Yaw          = g_SysWork.playerWork.player.rotation.vy;
    p1WeaponAttack = g_SysWork.playerCombat.weaponAttack;
    p1WeaponInvIdx = g_SysWork.playerCombat.weaponInventoryIdx;
    p1TotalAmmo    = g_SysWork.playerCombat.totalWeaponAmmo;

    /* Classic camera controls only: the alternate camera modes steer Harry from
     * the mouse and the camera, both of which belong to player 1. */
    savedThirdPerson      = g_DebugThirdPersonCam;
    savedFps              = g_PcFpsCam;
    savedControl2d        = g_PcConfig.control2d;
    savedMovementOriginal = g_PcConfig.movementOriginal;
    g_DebugThirdPersonCam      = 0;
    g_PcFpsCam                 = 0;
    g_PcConfig.control2d       = 0;
    g_PcConfig.movementOriginal = 1;

    Pc_PlayerControl_SwapState(s_p2State);
    Coop_SwapPad();
    g_PcCoopP2Pass = 1;

    if (s_placeNextPass)
    {
        s_placeNextPass = 0;
        if (!s_dead && g_SysWork.playerWork.player.health <= Q12(0.0f))
            g_SysWork.playerWork.player.health = Q12(100.0f);
        Coop_PlaceBeside(&p1Pos, p1Yaw);
    }

    g_SysWork.playerCombat.weaponAttack       = p1WeaponAttack;
    g_SysWork.playerCombat.weaponInventoryIdx = p1WeaponInvIdx;
    g_SysWork.playerCombat.totalWeaponAmmo    = p1TotalAmmo;
    if (g_SysWork.playerCombat.currentWeaponAmmo == 0)
        g_SysWork.playerCombat.currentWeaponAmmo = 1;

    Player_Update(&g_SysWork.playerWork.player, FS_BUFFER_0, g_SysWork.playerBoneCoords);
    Coop_Leash(&p1Pos, p1Yaw);

    if (g_SysWork.playerWork.player.model.anim.flags & AnimFlag_Visible)
    {
        int i;

        for (i = 0; i < HarryBone_Count; i++)
            g_SysWork.playerBoneCoords[i].flg = 0;

        func_8003DA9C(Chara_Harry, g_SysWork.playerBoneCoords, 1, g_SysWork.playerWork.player.timer_C6, 0);
        Chara_Flag8Clear(&g_SysWork.playerWork.player);
        Player_CombatUpdate(&g_SysWork.playerWork.player, g_SysWork.playerBoneCoords);
        func_8008A3AC(&g_SysWork.playerWork.player);
    }

    g_PcCoopP2Pass = 0;
    Coop_SwapPad();
    Pc_PlayerControl_SwapState(s_p2State);
    s_p2Live = !s_dead;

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
 * flip targets every frame and abandon an attack halfway. */
int Pc_Coop_NpcBegin(int npcIdx)
{
    const s_SubCharacter* npc;
    const s_PlayerWork*   p2;
    s64                   d1, d2;
    int                   wantP2;

    if (!s_p2Live || npcIdx < 0 || npcIdx >= NPC_COUNT_MAX)
    {
        if (npcIdx >= 0 && npcIdx < NPC_COUNT_MAX)
            s_npcTargetsP2[npcIdx] = 0;
        return 0;
    }

    npc = &g_SysWork.npcs[npcIdx];
    p2  = (const s_PlayerWork*)s_p2State;
    d1  = Coop_DistSq(&npc->position, &g_SysWork.playerWork.player.position);
    d2  = Coop_DistSq(&npc->position, &p2->player.position);

    if (p2->player.health <= Q12(0.0f))
        wantP2 = 0;
    else if (g_SysWork.playerWork.player.health <= Q12(0.0f))
        wantP2 = 1;
    else if (s_npcTargetsP2[npcIdx])
        wantP2 = !(d1 * 100 < d2 * 49);
    else
        wantP2 = d2 * 100 < d1 * 49;

    s_npcTargetsP2[npcIdx] = (u8)wantP2;
    if (!wantP2)
        return 0;

    Pc_PlayerControl_SwapState(s_p2State);
    return 1;
}

void Pc_Coop_NpcEnd(int swapped)
{
    if (swapped)
        Pc_PlayerControl_SwapState(s_p2State);
}
