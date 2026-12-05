#ifndef PC_COOP_LOCAL_H
#define PC_COOP_LOCAL_H

/* 1 while player 2's update runs with its state swapped into the player
 * globals. Code inside Player_Update that touches world-owned state (map
 * hooks keyed to player 1) checks it. */
extern int g_PcCoopP2Pass;

/* Around the pad parse in MainLoop: Pre before Joy_ReadP1, Post after
 * Joy_ControllerDataUpdate. Post reads player 2's panel and decides what
 * g_Controller0 carries this frame (player 1, the menu owner, or both). */
void Pc_Coop_FrameInputPre(void);
void Pc_Coop_FrameInputPost(void);

/* Runs player 2's update, draw and attacks. Call once per gameplay frame,
 * after player 1's. */
void Pc_Coop_Player2Pass(void);

/* A player's death animation finished. Returns 1 when the other player is
 * still alive -- this one comes back beside them instead of a game over. */
int Pc_Coop_PlayerDied(void);

/* Around one monster's AI update: swaps player 2 in as "the player" when that
 * monster is after player 2, and returns whether it did; hand that to
 * Pc_Coop_NpcEnd. */
int  Pc_Coop_NpcBegin(int npcIdx);
void Pc_Coop_NpcEnd(int swapped);

/* Inventory_AddSpecialItem / Player_ItemRemove: give the other player the
 * same pickup, take the same used key item from them. */
void Pc_Coop_ItemAdded(unsigned char itemId, unsigned char count);
void Pc_Coop_ItemRemoved(unsigned char itemId, unsigned char count);

/* The camera between the players. vc_util.c hands in player 1's position and
 * head (VECTOR3*) and gets back the point to aim the game's camera at; 0 when
 * it should follow player 1 as usual. */
int Pc_Coop_CameraSubject(void* pos, void* head);
/* After the game camera has been set each gameplay frame: widens the
 * projection to keep both players in the picture. */
void Pc_Coop_CameraApply(void);

/* 1 once player 2 has joined. */
int Pc_Coop_Active(void);

/* Title menu's player-count row. */
const char* Pc_Coop_PlayersLabel(void);
void        Pc_Coop_TogglePlayers(void);
int         Pc_Coop_TwoPlayers(void);
/* Player 2's Start this frame (title: switches to 2 players). */
int Pc_Coop_P2StartClicked(void);

#endif
