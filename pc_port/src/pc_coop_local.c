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
 * beside them a few seconds later; with both down it is game over. Player 2 is
 * held near player 1 because the one camera follows player 1. */
#include "pc_coop_local.h"
#include "pc_arcade_p2.h"
#include <psyq/libgte.h>
#include "game.h"
#include "bodyprog/bodyprog.h"
#include "bodyprog/item_screens.h"
#include "bodyprog/math/math.h"
#include "bodyprog/player.h"
#include "bodyprog/screen/screen_data.h"
#include "bodyprog/sys/joy.h"
#include "main/fsqueue.h"
#include "maps/characters/harry.h"
#include "pc_config.h"
#include "pc_inventory_guard.h"
#include "sh_log.h"

#include <stdlib.h>
#include <string.h>

extern size_t Pc_PlayerControl_StateSize(void);
extern void   Pc_PlayerControl_SwapState(u8* other);
extern void   Pc_PlayerControl_CopyState(u8* dst);
extern void   Pc_PlayerControl_LoadState(const u8* src);
extern int    g_DebugThirdPersonCam;
extern int    g_PcFpsCam;

#define COOP_SOFT_LEASH   Q12(4.0f)  /* player 2 is held within this of player 1 */
#define COOP_TELEPORT     Q12(8.0f)  /* beyond this (a door, a cut) it is moved beside player 1 */
#define COOP_BEHIND       Q12(0.8f)
#define COOP_RESPAWN_TIME Q12(4.0f)

/* Weapon-bound animation entries GameFs_WeaponInfoUpdate rewrites. */
#define COOP_WEAPON_ANIM_FIRST 56
#define COOP_WEAPON_ANIM_COUNT 20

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

    s_p2Live = 0;
    if (!s_twoPlayers || s_menuOwner != 0 || (g_SysWork.sysFlags & SysFlag_DemoActive))
        return;

    /* Cutscenes, item pickups, doors and menus are player 1's alone, and the
     * scripted code drives "the player" directly, so player 2 sits them out and
     * is brought back beside player 1 afterwards. It also joins only once
     * player 1 is free to move: a copy of a frozen player stays frozen. */
    if (g_SysWork.sysState != SysState_Gameplay || g_Player_DisableControl)
    {
        s_placeNextPass = 1;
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

    Player_Update(&g_SysWork.playerWork.player, FS_BUFFER_0, g_SysWork.playerBoneCoords);
    Coop_Leash(&p1Pos, p1Yaw);

    if (g_SysWork.playerWork.player.model.anim.flags & AnimFlag_Visible)
    {
        int i;

        for (i = 0; i < HarryBone_Count; i++)
            g_SysWork.playerBoneCoords[i].flg = 0;

        func_8003DA9C(Chara_Harry, g_SysWork.playerBoneCoords, 1, g_SysWork.playerWork.player.timer_C6, 0);
        Chara_Flag8Clear(&g_SysWork.playerWork.player);
        Player_CombatUpdate(&g_SysWork.playerWork, g_SysWork.playerBoneCoords);
        func_8008A3AC(&g_SysWork.playerWork.player);
    }

    p2Weapon       = g_SysWork.playerCombat.weaponAttack;
    g_PcCoopP2Pass = 0;
    Coop_SwapPad();
    Coop_SwapAll();
    s_p2Live = !s_dead[1];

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
