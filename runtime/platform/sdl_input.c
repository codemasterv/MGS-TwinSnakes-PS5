/* SDL3 gamepad input.
 *
 * Deliberately thin: it reads SDL and hands normalised values to the pure
 * mapping layer in pad/pad.c. All the behaviour worth testing lives there,
 * where it can be tested without a controller plugged in - a test that needs
 * hardware present is a test that does not run.
 *
 * This is the first SDL3 in the tree. It is also the only file that knows
 * SDL exists, on the guest-input side.
 */
#include <stdio.h>
#include <stdlib.h>
#include "../pad/pad.h"
#include "controls.h"

#include <SDL3/SDL.h>
#include <string.h>

typedef struct MgsInput {
    SDL_Gamepad* pads[PAD_MAX_CONTROLLERS];
    int          started;
} MgsInput;

static MgsInput s_input;

int  mgs_input_init(void);
void mgs_input_shutdown(void);
void mgs_input_poll(void);
void mgs_input_read(unsigned port, MgsPadState* out);
unsigned mgs_input_connected_count(void);

int mgs_input_init(void)
{
    if (s_input.started) return 1;
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) return 0;
    s_input.started = 1;
    mgs_input_poll();
    return 1;
}

void mgs_input_shutdown(void)
{
    unsigned i;
    for (i = 0; i < PAD_MAX_CONTROLLERS; ++i) {
        if (s_input.pads[i]) { SDL_CloseGamepad(s_input.pads[i]); s_input.pads[i] = NULL; }
    }
    if (s_input.started) { SDL_QuitSubSystem(SDL_INIT_GAMEPAD); s_input.started = 0; }
}

/* Open whatever is plugged in, in order, into ports 0..3. Hot-plug is handled
 * by re-scanning rather than by listening for events: the guest reads pads
 * once a frame anyway, so a rescan costs nothing measurable and avoids a
 * second source of truth about which port holds what.
 */
void mgs_input_poll(void)
{
    int count = 0;
    SDL_JoystickID* ids;
    unsigned slot = 0;
    unsigned i;

    if (!s_input.started) return;
    SDL_UpdateGamepads();

    ids = SDL_GetGamepads(&count);
    if (!ids) return;

    for (i = 0; i < (unsigned)count && slot < PAD_MAX_CONTROLLERS; ++i, ++slot) {
        if (!s_input.pads[slot])
            s_input.pads[slot] = SDL_OpenGamepad(ids[i]);
    }
    for (; slot < PAD_MAX_CONTROLLERS; ++slot) {
        if (s_input.pads[slot]) { SDL_CloseGamepad(s_input.pads[slot]); s_input.pads[slot] = NULL; }
    }
    SDL_free(ids);
}

static float axis_norm(SDL_Gamepad* pad, SDL_GamepadAxis axis)
{
    /* SDL axes are signed 16-bit. Dividing by 32767 rather than 32768 so a
     * full deflection reaches exactly 1.0 instead of 0.99997, which would
     * otherwise stop the stick one unit short of the SDK's range.
     * The player's dead zone (controls.ini) flattens the centre. */
    float v = (float)SDL_GetGamepadAxis(pad, axis) / 32767.0f;
    float dz = mgs_controls_get()->deadzone;
    if (v > -dz && v < dz) v = 0.0f;
    return v;
}

static float trigger_norm(SDL_Gamepad* pad, SDL_GamepadAxis axis)
{
    /* Triggers report 0..32767 and never go negative. */
    float v = (float)SDL_GetGamepadAxis(pad, axis) / 32767.0f;
    return v < 0.0f ? 0.0f : v;
}

void mgs_input_read(unsigned port, MgsPadState* out)
{
    SDL_Gamepad* pad;
    uint16_t src = 0u;

    memset(out, 0, sizeof *out);
    out->err = PAD_ERR_NO_CONTROLLER;

    if (port >= PAD_MAX_CONTROLLERS) return;
    pad = s_input.pads[port];
    if (!pad) return;

    /* Which pad button feeds which GameCube button is the player's
     * (controls.ini); the defaults are the layout commented below. L and
     * R have no entry: they ride the analog triggers into pad_map, whose
     * click point sets those bits, as the hardware does it. */
    {
        static const uint16_t s_input_src_bit[MGS_BTN_COUNT] = {
            MGS_SRC_A, MGS_SRC_B, MGS_SRC_X, MGS_SRC_Y,
            0u, 0u,   /* L, R: analog, see above */
            MGS_SRC_Z, MGS_SRC_START,
            MGS_SRC_DUP, MGS_SRC_DDOWN, MGS_SRC_DLEFT, MGS_SRC_DRIGHT,
        };
        const MgsControls* ctl = mgs_controls_get();
        int b;
        for (b = 0; b < MGS_BTN_COUNT; ++b) {
            int pb = ctl->pad[b];
            if (pb >= 0 && s_input_src_bit[b] &&
                SDL_GetGamepadButton(pad, (SDL_GamepadButton)pb))
                src |= s_input_src_bit[b];
        }
        /* L1 is a second Z (first-person view), beside R1, unless the
         * player bound L1 to something else. MGS_L1_Z=0 turns it off. */
        {
            static int l1z = -1;
            if (l1z < 0) {
                const char* e = getenv("MGS_L1_Z");
                int used = 0;
                for (b = 0; b < MGS_BTN_COUNT; ++b)
                    if (ctl->pad[b] == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) used = 1;
                l1z = !(e && *e == '0') && !used;
            }
            if (l1z && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))
                src |= MGS_SRC_Z;
        }
        /* Touch pad held: the d-pad changes controller port (see
         * mgs_input_port_step), so the game does not see it. */
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK))
            src &= (uint16_t)~(MGS_SRC_DUP | MGS_SRC_DDOWN | MGS_SRC_DLEFT | MGS_SRC_DRIGHT);
    }

    mgs_pad_map(out,
                axis_norm(pad, SDL_GAMEPAD_AXIS_LEFTX),
                axis_norm(pad, SDL_GAMEPAD_AXIS_LEFTY),
                axis_norm(pad, SDL_GAMEPAD_AXIS_RIGHTX),
                axis_norm(pad, SDL_GAMEPAD_AXIS_RIGHTY),
                trigger_norm(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER),
                trigger_norm(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER),
                src);
}

/* THE CONTROLLER AS THE SERIAL INTERFACE CARRIES IT (F376): buttons, and
 * the analog axes as raw bytes - sticks centred on 0x80, triggers from 0.
 * The SDK takes the rest position from the controller's ORIGIN reply and
 * clamps the sticks itself (PADClamp), so what goes on the wire is the
 * hardware's range, not the clamped one mgs_pad_map produces: a full tilt
 * of a real stick reads about 100 either side of centre.
 *
 * Packed: buttons in bits 0-15, then main stick x, y, c-stick x, y,
 * trigger l, r a byte each. No controller: neutral, no buttons. */
static uint8_t raw_axis(float v, int invert)
{
    /* A small radial allowance for a stick that does not quite centre;
     * the SDK's own dead zone is larger and applies after. */
    int r;
    if (v > -0.04f && v < 0.04f) v = 0.0f;
    if (invert) v = -v;
    r = 128 + (int)(v * 100.0f + (v < 0.0f ? -0.5f : 0.5f));
    if (r < 0) r = 0;
    if (r > 255) r = 255;
    return (uint8_t)r;
}

static uint8_t raw_trigger(float v)
{
    int r = (int)(v * 255.0f + 0.5f);
    if (r < 0) r = 0;
    if (r > 255) r = 255;
    return (uint8_t)r;
}

/* Buttons the GameCube pad does not have, for the port's own functions:
 * bit 0 touch pad (SDL's Back), bit 1 L3, bit 2 R3. */
unsigned mgs_input_hotkeys(void);
unsigned mgs_input_hotkeys(void)
{
    SDL_Gamepad* pad = s_input.pads[0];
    unsigned v = 0u;
    if (!pad) return 0u;
    if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK))        v |= 1u;
    if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_LEFT_STICK))  v |= 2u;
    if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_RIGHT_STICK)) v |= 4u;
    return v;
}

/* CONTROLLER PORT. Touch pad + d-pad right moves the controller up a port
 * (to 4 at most), touch pad + d-pad left down (to 1), once per press.
 * Returns -1 for no change, else the new port 0..3. Once a field. */
int mgs_input_port_step(unsigned cur);
int mgs_input_port_step(unsigned cur)
{
    static unsigned was;
    SDL_Gamepad* pad = s_input.pads[0];
    unsigned now = 0u, edge;
    if (pad && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK)) {
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT))  now |= 1u;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) now |= 2u;
    }
    edge = now & ~was;
    was = now;
    if (edge) fprintf(stderr, "[pad] touch pad + d-pad %s\n", (edge & 2u) ? "right" : "left");
    if ((edge & 2u) && cur < 3u) return (int)cur + 1;
    if ((edge & 1u) && cur > 0u) return (int)cur - 1;
    return -1;
}

/* A short buzz per port number, so the player knows where it went. */
void mgs_input_port_buzz(unsigned port);
void mgs_input_port_buzz(unsigned port)
{
    SDL_Gamepad* pad = s_input.pads[0];
    if (pad && !SDL_RumbleGamepad(pad, 0x6000, 0x6000, 90u + 110u * port))
        fprintf(stderr, "[rumble] the controller refused: %s\n", SDL_GetError());
}

/* The game's rumble motor, once a field. MGS_RUMBLE=0..100 sets the
 * strength in percent (default 75; 0 turns it off). Held for 100 ms past
 * each field it is on, so a dropped field does not stutter it. */
void mgs_input_rumble(int on);
void mgs_input_rumble(int on)
{
    static int init, pct = 75, was;
    SDL_Gamepad* pad = s_input.pads[0];
    if (!init) {
        const char* e = getenv("MGS_RUMBLE");
        init = 1;
        if (e && *e) pct = atoi(e);
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
    }
    if (!pad || !pct) return;
    if (on) {
        Uint16 lo = (Uint16)(65535 * pct / 100), hi = (Uint16)(45000 * pct / 100);
        bool ok = SDL_RumbleGamepad(pad, lo, hi, 100u);
        static unsigned said;
        if (!was && said < 20u) {
            ++said;
            fprintf(stderr, "[rumble] the game started the motor%s%s\n",
                    ok ? "" : "; the controller refused: ", ok ? "" : SDL_GetError());
        }
    } else if (was) {
        SDL_RumbleGamepad(pad, 0, 0, 0u);
    }
    was = on;
}

uint64_t mgs_input_gc_raw(unsigned port);
uint64_t mgs_input_gc_raw(unsigned port)
{
    MgsPadState st;
    SDL_Gamepad* pad;
    uint64_t v;
    if (port >= PAD_MAX_CONTROLLERS || !(pad = s_input.pads[port]))
        return (uint64_t)0x80u << 16 | (uint64_t)0x80u << 24 |
               (uint64_t)0x80u << 32 | (uint64_t)0x80u << 40;
    mgs_input_read(port, &st);          /* buttons, trigger clicks */
    v  = st.button;
    v |= (uint64_t)raw_axis(axis_norm(pad, SDL_GAMEPAD_AXIS_LEFTX), 0) << 16;
    {   /* MGS_INVERT_Y: left, right, both (or 1) or 0 - flips up and down
         * on that stick (the right stick is the GameCube C-stick). */
        static int init, inv_l, inv_r, inv_fp;
        if (!init) {
            const char* e = getenv("MGS_INVERT_Y");
            init = 1;
            if (e && *e && strcmp(e, "0") != 0) {
                inv_l = !strcmp(e, "left") || !strcmp(e, "both") || !strcmp(e, "1");
                inv_r = !strcmp(e, "right") || !strcmp(e, "both") || !strcmp(e, "1");
                inv_fp = !strcmp(e, "fp") || !strcmp(e, "firstperson");
                if (inv_fp)
                    fprintf(stderr, "[pad] invert Y: left stick while first-person (Z, R1/L1) is held\n");
                else
                    fprintf(stderr, "[pad] invert Y: left stick %s, right stick %s\n",
                            inv_l ? "on" : "off", inv_r ? "on" : "off");
            }
        }
        /* fp: the game's first-person view in its "Hold Down" mode is on
         * exactly while Z is held, so the left stick flips then only. */
        if (inv_fp) inv_l = (st.button & 0x0010u) != 0;
        v |= (uint64_t)raw_axis(axis_norm(pad, SDL_GAMEPAD_AXIS_LEFTY), !inv_l) << 24;
        v |= (uint64_t)raw_axis(axis_norm(pad, SDL_GAMEPAD_AXIS_RIGHTX), 0) << 32;
        v |= (uint64_t)raw_axis(axis_norm(pad, SDL_GAMEPAD_AXIS_RIGHTY), !inv_r) << 40;
    }
    v |= (uint64_t)raw_trigger(trigger_norm(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER)) << 48;
    v |= (uint64_t)raw_trigger(trigger_norm(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) << 56;
    return v;
}

/* The first controller's name, for the start-up line. */
const char* mgs_input_name(unsigned port);
const char* mgs_input_name(unsigned port)
{
    return (port < PAD_MAX_CONTROLLERS && s_input.pads[port])
         ? SDL_GetGamepadName(s_input.pads[port]) : NULL;
}

unsigned mgs_input_connected_count(void)
{
    unsigned i, n = 0;
    for (i = 0; i < PAD_MAX_CONTROLLERS; ++i) if (s_input.pads[i]) ++n;
    return n;
}
