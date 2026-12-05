#ifndef PC_ARCADE_P2_H
#define PC_ARCADE_P2_H

#ifdef __cplusplus
extern "C" {
#endif

/* Player 2's pad as a PSX active-low button word (0xFFFF = nothing held). */
unsigned short Pc_ArcadeP2_PadWord(void);

/* 1 when the scancode belongs to the player-2 panel. */
int Pc_ArcadeP2_IsP2Scancode(int scancode);

#ifdef __cplusplus
}
#endif

#endif
