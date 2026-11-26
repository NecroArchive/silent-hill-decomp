/* Arcade cabinet input diagnostics: what SDL makes of each control.
 *
 * The Java side (InputDiag.java) records what Android reports, device by
 * device. This records the other half, what reaches the game through SDL, and
 * the two differ in ways that decide how the second player can be bound:
 * Android key events from a device SDL does not class as a joystick reach SDL
 * as plain keyboard keys with no device attached, so two sticks that send the
 * same keys would be indistinguishable here while still distinct in Java.
 *
 * Its own file rather than SH_DBG: the cabinet runs without enable_debug_log,
 * and this has to work on the first launch of a fresh install. SilentHillActivity
 * sets SH_INPUT_DIAG when input_diag is on. */

#if defined(__ANDROID__)

#include <SDL.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <android/log.h>

static FILE* s_diag;

static void Diag(const char* fmt, ...)
{
    char    line[512];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    __android_log_print(ANDROID_LOG_INFO, "SHInputSDL", "%s", line);
    if (s_diag)
    {
        fprintf(s_diag, "%8.3f %s\n", SDL_GetTicks() / 1000.0, line);
        fflush(s_diag);
    }
}

static void DescribeJoystick(int index)
{
    char          guid[64];
    const char*   name = SDL_JoystickNameForIndex(index);
    const char*   map;
    SDL_Joystick* js;

    SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(index), guid, sizeof(guid));
    js = SDL_JoystickOpen(index);

    Diag("joystick index=%d instance=%d '%s' vid=%04x pid=%04x guid=%s gamecontroller=%d "
         "buttons=%d axes=%d hats=%d player=%d",
         index, (int)SDL_JoystickGetDeviceInstanceID(index), name ? name : "?",
         (unsigned)SDL_JoystickGetDeviceVendor(index), (unsigned)SDL_JoystickGetDeviceProduct(index),
         guid, SDL_IsGameController(index) ? 1 : 0,
         js ? SDL_JoystickNumButtons(js) : -1, js ? SDL_JoystickNumAxes(js) : -1,
         js ? SDL_JoystickNumHats(js) : -1, SDL_JoystickGetDevicePlayerIndex(index));

    map = SDL_IsGameController(index) ? SDL_GameControllerMappingForDeviceIndex(index) : NULL;
    if (map)
    {
        Diag("  mapping: %s", map);
        SDL_free((void*)map);
    }
    /* Kept open: closing the last reference stops SDL reporting the device's
     * button and axis events, which are the point of this. */
}

static int SDLCALL Watch(void* user, SDL_Event* e)
{
    (void)user;

    switch (e->type)
    {
    case SDL_KEYDOWN:
    case SDL_KEYUP:
        if (e->key.repeat)
            break;
        Diag("KEY %s scancode=%d (%s) sym=%s",
             e->type == SDL_KEYDOWN ? "down" : "up  ",
             (int)e->key.keysym.scancode, SDL_GetScancodeName(e->key.keysym.scancode),
             SDL_GetKeyName(e->key.keysym.sym));
        break;

    case SDL_JOYDEVICEADDED:
        Diag("JOY added");
        DescribeJoystick(e->jdevice.which);
        break;
    case SDL_JOYDEVICEREMOVED:
        Diag("JOY removed instance=%d", (int)e->jdevice.which);
        break;
    case SDL_JOYBUTTONDOWN:
    case SDL_JOYBUTTONUP:
        Diag("JOY instance=%d button %d %s", (int)e->jbutton.which, e->jbutton.button,
             e->type == SDL_JOYBUTTONDOWN ? "down" : "up");
        break;
    case SDL_JOYHATMOTION:
        Diag("JOY instance=%d hat %d = %d", (int)e->jhat.which, e->jhat.hat, e->jhat.value);
        break;
    case SDL_JOYAXISMOTION:
    {
        /* Only crossings of half deflection: an analog stick otherwise writes
         * hundreds of lines a second, and a digital arcade stick jumps
         * straight between the ends anyway. */
        static Sint8 zone[16][8];
        int  inst = e->jaxis.which & 15, ax = e->jaxis.axis & 7;
        Sint8 z = (e->jaxis.value > 16384) ? 1 : (e->jaxis.value < -16384) ? -1 : 0;
        if (zone[inst][ax] != z)
        {
            zone[inst][ax] = z;
            Diag("JOY instance=%d axis %d = %d", (int)e->jaxis.which, e->jaxis.axis, e->jaxis.value);
        }
        break;
    }
    case SDL_CONTROLLERBUTTONDOWN:
    case SDL_CONTROLLERBUTTONUP:
        Diag("PAD instance=%d %s %s", (int)e->cbutton.which,
             SDL_GameControllerGetStringForButton((SDL_GameControllerButton)e->cbutton.button),
             e->type == SDL_CONTROLLERBUTTONDOWN ? "down" : "up");
        break;
    default:
        break;
    }
    return 1;
}

void Pc_InputDiag_Init(void)
{
    const char* on = getenv("SH_INPUT_DIAG");
    int         i;

    if (!on || on[0] != '1')
        return;

    /* main() has already chdir()'d to the data root, next to input_diag.log. */
    s_diag = fopen("input_diag_sdl.log", "w");

    Diag("SDL %d.%d.%d, %d joystick(s) at startup", SDL_MAJOR_VERSION, SDL_MINOR_VERSION,
         SDL_PATCHLEVEL, SDL_NumJoysticks());
    for (i = 0; i < SDL_NumJoysticks(); i++)
        DescribeJoystick(i);

    SDL_AddEventWatch(Watch, NULL);
}

#endif /* __ANDROID__ */
