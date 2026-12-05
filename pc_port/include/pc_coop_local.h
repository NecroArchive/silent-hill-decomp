#ifndef PC_COOP_LOCAL_H
#define PC_COOP_LOCAL_H

/* 1 while player 2's update runs with its state swapped into the player
 * globals. Code inside Player_Update that touches shared, world-owned state
 * (game over, the inventory, map hooks) checks it. */
extern int g_PcCoopP2Pass;

/* Runs player 2's update, draw and attacks. Call once per gameplay frame,
 * after player 1's. */
void Pc_Coop_Player2Pass(void);

/* Player 2's death animation finished: bring it back instead of a game over. */
void Pc_Coop_P2Died(void);

/* Around one monster's AI update: swaps player 2 in as "the player" when that
 * monster is after player 2, and returns whether it did; hand that to
 * Pc_Coop_NpcEnd. */
int  Pc_Coop_NpcBegin(int npcIdx);
void Pc_Coop_NpcEnd(int swapped);

/* 1 once player 2 has joined. */
int Pc_Coop_Active(void);

#endif
