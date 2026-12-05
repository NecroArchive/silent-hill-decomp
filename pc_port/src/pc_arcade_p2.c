#include "pc_arcade_p2.h"

#include <SDL.h>

/* The Arcade1Up player-2 panel is a software keyboard ("Virtual", injected by
 * the cabinet's input service): the stick and buttons arrive as keypad keys
 * with no device id, so the keys themselves are the only way to tell player 2
 * apart. The same keys on a PC keyboard drive player 2 for testing.
 *
 * The layout mirrors player 1's controller profile (main_pc.c):
 *   top row    KP_7 Action (Cross)  KP_9 Aim (R2)        KP_5 Map (Triangle)
 *   bottom row KP_1 Run (Square)    KP_3 Cancel (Circle) KP_= Inventory (Select)
 *   Start      KP_.
 * Bits are the PSX active-low pad word, the same layout PsyX_Pad_BuildPadWord
 * writes for player 1. */
static const struct { SDL_Scancode sc; unsigned short bit; } s_p2Keys[] = {
    { SDL_SCANCODE_KP_8,      0x0010 }, /* Up */
    { SDL_SCANCODE_KP_2,      0x0040 }, /* Down */
    { SDL_SCANCODE_KP_4,      0x0080 }, /* Left */
    { SDL_SCANCODE_KP_6,      0x0020 }, /* Right */
    { SDL_SCANCODE_KP_7,      0x4000 }, /* Cross */
    { SDL_SCANCODE_KP_9,      0x0200 }, /* R2 */
    { SDL_SCANCODE_KP_5,      0x1000 }, /* Triangle */
    { SDL_SCANCODE_KP_1,      0x8000 }, /* Square */
    { SDL_SCANCODE_KP_3,      0x2000 }, /* Circle */
    { SDL_SCANCODE_KP_EQUALS, 0x0001 }, /* Select */
    { SDL_SCANCODE_KP_PERIOD, 0x0008 }, /* Start */
};

unsigned short Pc_ArcadeP2_PadWord(void)
{
    const Uint8* ks = SDL_GetKeyboardState(NULL);
    unsigned short word = 0xFFFF;
    unsigned i;

    if (ks == NULL)
        return word;
    for (i = 0; i < sizeof(s_p2Keys) / sizeof(s_p2Keys[0]); i++)
        if (ks[s_p2Keys[i].sc])
            word &= (unsigned short)~s_p2Keys[i].bit;
    return word;
}

int Pc_ArcadeP2_IsP2Scancode(int scancode)
{
    unsigned i;

    for (i = 0; i < sizeof(s_p2Keys) / sizeof(s_p2Keys[0]); i++)
        if ((int)s_p2Keys[i].sc == scancode)
            return 1;
    return 0;
}
