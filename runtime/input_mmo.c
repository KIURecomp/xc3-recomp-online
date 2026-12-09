// MMO-style keyboard and mouse (input_mmo.h).
#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "input_mmo.h"

enum { STICK_MAX = 32767, DIAGONAL = 23170, TURN = 24000 };   // A and D turn the camera at three quarters

// Switch buttons by key, in the spirit of an MMO action bar: 1-6 and the modifiers for the arts, F to interact.
static const Binding defaults[] = {
    {KEY_1, B_Y}, {KEY_2, B_X}, {KEY_3, B_B}, {KEY_4, B_A}, {KEY_5, B_L}, {KEY_6, B_R},
    {KEY_LSHIFT, B_ZL}, {KEY_LCTRL, B_ZR}, {KEY_TAB, B_R}, {KEY_SPACE, B_B}, {KEY_F, B_A},
    {KEY_UP, B_UP}, {KEY_DOWN, B_DOWN}, {KEY_LEFT, B_LEFT}, {KEY_RIGHT, B_RIGHT},
    {KEY_Z, B_STICK_L}, {KEY_V, B_STICK_R}, {KEY_MOUSE_M, B_STICK_R},
    {KEY_I, B_PLUS}, {KEY_C, B_PLUS}, {KEY_ENTER, B_PLUS}, {KEY_M, B_MINUS},
};

MmoMap input_mmo_map;
static int configured;

// "key:<name>, ..." | "key:default" | "none" for action: replaces its keys. Invalid entries are logged and skipped.
static void bind(int action, const char *list) {
    Binding keep[INPUT_BINDING_MAX];
    int n = 0, any = 0;
    for (int i = 0; i < input_mmo_map.nkeys; i++)
        if (input_mmo_map.keys[i].action != action) keep[n++] = input_mmo_map.keys[i];
    char buf[256];
    snprintf(buf, sizeof buf, "%s", list);
    for (char *save = NULL, *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        while (*t == ' ' || *t == '\t' || *t == '\r' || *t == '\n') t++;
        char *e = t + strlen(t);
        while (e > t && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
        if (!*t) continue;
        int k = !strncasecmp(t, "key:", 4) ? input_key_id(t + 4) : KEY_NONE;
        if (!strcasecmp(t, "none")) any = 1;
        else if (!strcasecmp(t, "key:default")) {
            for (size_t d = 0; d < sizeof defaults / sizeof *defaults && n < INPUT_BINDING_MAX; d++)
                if (defaults[d].action == action) keep[n++] = defaults[d];
            any = 1;
        } else if (k && n < INPUT_BINDING_MAX) keep[n++] = (Binding){(uint8_t)k, (uint8_t)action}, any = 1;
        else rt_log("input: mmo_bind_%s: ignoring '%s' (expected key:<name>)", input_action_name(action), t);
    }
    if (!any) return;
    memcpy(input_mmo_map.keys, keep, sizeof keep);
    input_mmo_map.nkeys = n;
}

void input_mmo_configure(void) {
    configured = 1;
    input_mmo_map.nkeys = (int)(sizeof defaults / sizeof *defaults);
    memcpy(input_mmo_map.keys, defaults, sizeof defaults);
    for (int a = 0; a < B_SL_LEFT; a++) {
        char var[40];
        snprintf(var, sizeof var, "XC3_MMO_BIND_%s", input_action_name(a));
        const char *v = cfg_get(var);
        if (v && *v) bind(a, v);
    }
}

static void stick(int32_t out[2], int x, int y) {
    int32_t m = x && y ? DIAGONAL : STICK_MAX;
    out[0] = x * m, out[1] = y * m;
}

uint64_t input_mmo(MmoState *st, const uint8_t down[KEY_COUNT], const int32_t mouse[2], int32_t sl[2], int32_t sr[2]) {
    if (!configured) input_mmo_configure();
    int both = down[KEY_MOUSE_L] && down[KEY_MOUSE_R], strafe_ad = down[KEY_MOUSE_R];
    if (down[KEY_R] && !st->toggle_held) st->autorun ^= 1;
    st->toggle_held = down[KEY_R];
    if (down[KEY_W] || down[KEY_S]) st->autorun = 0;   // a run key takes over from autorun
    int fwd = (down[KEY_W] || both || st->autorun) - down[KEY_S];
    int side = (down[KEY_E] || (strafe_ad && down[KEY_D])) - (down[KEY_Q] || (strafe_ad && down[KEY_A]));
    stick(sl, side, fwd);
    sr[0] = sr[1] = 0;
    if (!strafe_ad) sr[0] = (down[KEY_D] - down[KEY_A]) * TURN;
    if (input_mmo_look(down) && (int64_t)mouse[0] * mouse[0] + (int64_t)mouse[1] * mouse[1] >
                                    (int64_t)sr[0] * sr[0] + (int64_t)sr[1] * sr[1])
        sr[0] = mouse[0], sr[1] = mouse[1];
    uint64_t b = 0;
    for (int i = 0; i < input_mmo_map.nkeys; i++)
        if (down[input_mmo_map.keys[i].key]) b |= 1ull << input_mmo_map.keys[i].action;
    return b;
}
