// MMO-style keyboard and mouse (kbm_style = mmo; docs/controls.md, "MMO controls"). Fixed
// movement: W and S run forward and back, Q and E strafe, A and D turn the camera (strafe while the right mouse button
// is held), a held mouse button turns the camera with the mouse, both held run forward, R toggles autorun. Every other
// key presses Switch buttons from a table of its own (mmo_bind_<BUTTON> lines). No Win32 or SDL here.
#pragma once
#include <stdint.h>

#include "input_map.h"

typedef struct { uint8_t autorun, toggle_held; } MmoState;
typedef struct { Binding keys[INPUT_BINDING_MAX]; int nkeys; } MmoMap;

extern MmoMap input_mmo_map;
void input_mmo_configure(void);   // the defaults, then the XC3_MMO_BIND_<BUTTON> settings
// One poll. down[k]: keys and mouse buttons held; mouse: the mouse's right-stick deflection this poll
// (input_mouse_stick). Returns the Switch buttons (bits 0..15) and sets both sticks (up +y).
uint64_t input_mmo(MmoState *st, const uint8_t down[KEY_COUNT], const int32_t mouse[2], int32_t sl[2], int32_t sr[2]);
// A mouse button is held: the mouse turns the camera.
static inline int input_mmo_look(const uint8_t down[KEY_COUNT]) { return down[KEY_MOUSE_L] || down[KEY_MOUSE_R]; }
