// MMO-style keyboard and mouse (input_mmo.h).
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "input_mmo.h"

enum { STICK_MAX = 32767, DIAGONAL = 23170 };

static const char *const mmo_names[MMO_ACTION_COUNT] = {
    "MOVE_UP", "MOVE_DOWN", "MOVE_LEFT", "MOVE_RIGHT", "AUTORUN", "JUMP",
    "ART_1", "ART_2", "ART_3", "ART_4", "ART_5", "ART_6",
    "INTERLINK", "TALENT", "TARGET_NEXT", "DASH", "CHAIN_ATTACK",
    "INTERACT", "ATTENTION", "MAP_OVERLAY", "PAUSE", "TOP_MENU",
    "MENU_ACCEPT1", "MENU_ACCEPT2", "MENU_BACK", "MENU_PIN",
    "MENU_PREV_TAB", "MENU_NEXT_TAB", "PAGE_UP", "PAGE_DOWN",
    "SC_QUESTS", "SC_AREA_MAP", "SC_NAV_ROUTE", "SC_CHARACTERS",
    "SC_DRILLS", "SC_TIPS", "SC_OPTIONS", "SC_ITEMS", "SC_SAVE",
};

static const char *const mmo_labels[MMO_ACTION_COUNT] = {
    "Move Forward / Menu Up", "Move Back / Menu Down", "Strafe Left / Menu Left", "Strafe Right / Menu Right", "Toggle Auto Run", "Jump",
    "Battle Art 1 (B) / Shift: Fusion", "Battle Art 2 (Y) / Shift: Fusion", "Battle Art 3 (X) / Shift: Fusion",
    "Battle Art 4 (D-Up) / Shift: Fusion", "Battle Art 5 (D-Right) / Shift: Fusion", "Battle Art 6 (D-Down) / Shift: Fusion",
    "Interlink (D-Left)", "Talent Art (A)", "Cycle Target (R) / Shift: Reverse", "Combat Dash (R3 in Battle)", "Chain Attack (Plus)",
    "Interact / Revive (A)", "Camera Attention (ZR)", "Overlay Map Toggle (R3)", "Pause (Plus)", "Main Menu (X)",
    "Menu Accept (1)", "Menu Accept (2)", "Menu Back", "Menu Plus / Pin Items",
    "Menu Prev Tab / Chara (L)", "Menu Next Tab / Chara (R)", "Menu Page Up", "Menu Page Down",
    "Shortcut: Quests", "Shortcut: Area Map", "Shortcut: Route Guide", "Shortcut: Characters",
    "Shortcut: Training Drills", "Shortcut: Tips", "Shortcut: Options", "Shortcut: Items", "Shortcut: Save",
};

static const Binding defaults[] = {
    {KEY_W, MMO_MOVE_UP}, {KEY_UP, MMO_MOVE_UP},
    {KEY_S, MMO_MOVE_DOWN}, {KEY_DOWN, MMO_MOVE_DOWN},
    {KEY_A, MMO_MOVE_LEFT}, {KEY_LEFT, MMO_MOVE_LEFT},
    {KEY_D, MMO_MOVE_RIGHT}, {KEY_RIGHT, MMO_MOVE_RIGHT},
    {KEY_R, MMO_AUTORUN}, {KEY_SPACE, MMO_JUMP},
    {KEY_1, MMO_ART_1}, {KEY_2, MMO_ART_2}, {KEY_3, MMO_ART_3},
    {KEY_4, MMO_ART_4}, {KEY_5, MMO_ART_5}, {KEY_6, MMO_ART_6},
    {KEY_Q, MMO_INTERLINK}, {KEY_E, MMO_TALENT},
    {KEY_TAB, MMO_TARGET_NEXT}, {KEY_Z, MMO_DASH}, {KEY_T, MMO_CHAIN_ATTACK},
    {KEY_F, MMO_INTERACT}, {KEY_G, MMO_ATTENTION},
    {KEY_M, MMO_MAP_OVERLAY}, {KEY_ESC, MMO_PAUSE}, {KEY_B, MMO_TOP_MENU},
    {KEY_F, MMO_MENU_ACCEPT1}, {KEY_ENTER, MMO_MENU_ACCEPT1},
    {KEY_G, MMO_MENU_ACCEPT2},
    {KEY_C, MMO_MENU_BACK}, {KEY_BACKSPACE, MMO_MENU_BACK},
    {KEY_P, MMO_MENU_PIN}, {KEY_MOUSE_X1, MMO_MENU_PIN},
    {KEY_Q, MMO_MENU_PREV_TAB}, {KEY_E, MMO_MENU_NEXT_TAB},
    {KEY_PAGEUP, MMO_PAGE_UP}, {KEY_PAGEDOWN, MMO_PAGE_DOWN},
    {KEY_J, MMO_SC_QUESTS}, {KEY_O, MMO_SC_AREA_MAP}, {KEY_Y, MMO_SC_NAV_ROUTE},
    {KEY_C, MMO_SC_CHARACTERS}, {KEY_APOSTROPHE, MMO_SC_DRILLS}, {KEY_SEMICOLON, MMO_SC_TIPS},
    {KEY_RBRACKET, MMO_SC_OPTIONS}, {KEY_I, MMO_SC_ITEMS}, {KEY_K, MMO_SC_SAVE},
};

MmoMap input_mmo_map;
static int configured;

const char *input_mmo_action_name(int action) {
    return action >= 0 && action < MMO_ACTION_COUNT ? mmo_names[action] : NULL;
}

const char *input_mmo_action_label(int action) {
    return action >= 0 && action < MMO_ACTION_COUNT ? mmo_labels[action] : "";
}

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
        else rt_log("input: mmo_bind_%s: ignoring '%s' (expected key:<name>)", mmo_names[action], t);
    }
    if (!any) return;
    memcpy(input_mmo_map.keys, keep, (size_t)n * sizeof *keep);
    input_mmo_map.nkeys = n;
}

void input_mmo_configure(void) {
    configured = 1;
    input_mmo_map.nkeys = (int)(sizeof defaults / sizeof *defaults);
    memcpy(input_mmo_map.keys, defaults, sizeof defaults);
    for (int a = 0; a < MMO_ACTION_COUNT; a++) {
        char var[48];
        snprintf(var, sizeof var, "XC3_MMO_BIND_%s", mmo_names[a]);
        const char *v = cfg_get(var);
        if (v && *v) bind(a, v);
    }
}

int input_mmo_keys_of(const MmoMap *m, int action, uint8_t *out, int max) {
    int n = 0;
    for (int i = 0; i < m->nkeys && n < max; i++)
        if (m->keys[i].action == action) out[n++] = m->keys[i].key;
    return n;
}

static void mmo_keys_put(MmoMap *m, int action, const uint8_t *list, int n) {
    Binding keep[INPUT_BINDING_MAX];
    int c = 0;
    for (int i = 0; i < m->nkeys; i++)
        if (m->keys[i].action != action) keep[c++] = m->keys[i];
    for (int i = 0; i < n && c < INPUT_BINDING_MAX; i++)
        keep[c++] = (Binding){list[i], (uint8_t)action};
    memcpy(m->keys, keep, (size_t)c * sizeof *keep);
    m->nkeys = c;
}

// A key can serve both a field action and a menu action.
static int action_context(int action) {
    if (action <= MMO_MOVE_RIGHT || action == MMO_PAUSE) return 3;
    return action >= MMO_MENU_ACCEPT1 && action <= MMO_PAGE_DOWN ? 2 : 1;
}

int input_mmo_set_key(MmoMap *m, int action, int slot, int key) {
    if (action < 0 || action >= MMO_ACTION_COUNT || slot < 0 || slot > 1) return -1;
    uint8_t list[INPUT_BINDING_MAX];
    int n = input_mmo_keys_of(m, action, list, INPUT_BINDING_MAX), lost = -1;
    if (slot < n && list[slot] == key) return -1;
    int context = action_context(action);
    if (key != KEY_NONE) {
        int c = 0;
        for (int i = 0; i < m->nkeys; i++) {
            if (m->keys[i].key == key && m->keys[i].action != action &&
                (action_context(m->keys[i].action) & context))
                lost = m->keys[i].action;
            else
                m->keys[c++] = m->keys[i];
        }
        m->nkeys = c;
        for (int i = 0; i < n; i++)
            if (list[i] == key) {
                memmove(list + i, list + i + 1, (size_t)(--n - i));
                break;
            }
    }
    if (key == KEY_NONE) {
        if (slot < n) memmove(list + slot, list + slot + 1, (size_t)(--n - slot));
    } else if (slot < n) {
        list[slot] = (uint8_t)key;
    } else if (n < INPUT_BINDING_MAX) {
        list[n++] = (uint8_t)key;
    }
    mmo_keys_put(m, action, list, n);
    return lost;
}

void input_mmo_line(const MmoMap *m, int action, char *out, size_t n) {
    uint8_t k[INPUT_BINDING_MAX], dk[INPUT_BINDING_MAX];
    int nk = input_mmo_keys_of(m, action, k, INPUT_BINDING_MAX), nd = 0;
    for (size_t i = 0; i < sizeof defaults / sizeof *defaults && nd < INPUT_BINDING_MAX; i++)
        if (defaults[i].action == action) dk[nd++] = defaults[i].key;
    if (!n) return;
    out[0] = 0;
    if (input_bindings_match(k, nk, dk, nd)) return;
    if (!nk) {
        snprintf(out, n, "none");
        return;
    }
    size_t len = 0;
    for (int i = 0; i < nk && len < n; i++)
        len += (size_t)snprintf(out + len, n - len, "%skey:%s", len ? ", " : "", input_key_name(k[i]));
}

static int act_down(const uint8_t down[KEY_COUNT], int action) {
    for (int i = 0; i < input_mmo_map.nkeys; i++)
        if (input_mmo_map.keys[i].action == action && down[input_mmo_map.keys[i].key]) return 1;
    return 0;
}

static void stick(int32_t out[2], int x, int y) {
    int32_t m = x && y ? DIAGONAL : STICK_MAX;
    out[0] = x * m, out[1] = y * m;
}

static const int art_bits[6] = {B_B, B_Y, B_X, B_UP, B_RIGHT, B_DOWN};
static const int tactic_bits[4] = {B_UP, B_RIGHT, B_DOWN, B_LEFT};

int input_mmo_prompt(const MmoMap *map, uint16_t buttons, int menu, int battle, int secondary, uint8_t keys[2]) {
    int action = -1, modifier = KEY_NONE;
    if (menu == MMO_CHAIN_ARTS) {
        for (int index = 0; index < 3; index++) {
            if (buttons == (1u << art_bits[index])) return input_menu_key(map->keys, map->nkeys, MMO_ART_1 + index, keys);
        }
    }
    if (menu) {
        switch (buttons) {
        case 1 << B_A: action = MMO_MENU_ACCEPT1; break;
        case 1 << B_B: action = MMO_MENU_BACK; break;
        case 1 << B_L: action = MMO_MENU_PREV_TAB; break;
        case 1 << B_R: action = MMO_MENU_NEXT_TAB; break;
        case 1 << B_PLUS: action = MMO_MENU_PIN; break;
        case 1 << B_UP: action = MMO_MOVE_UP; break;
        case 1 << B_DOWN: action = MMO_MOVE_DOWN; break;
        case 1 << B_LEFT: action = MMO_MOVE_LEFT; break;
        case 1 << B_RIGHT: action = MMO_MOVE_RIGHT; break;
        default: if (secondary >= 0 && buttons == (1u << secondary)) action = MMO_MENU_ACCEPT2;
        }
    }
    else {
        switch (buttons) {
        case 1 << B_A: action = battle ? MMO_TALENT : MMO_INTERACT; break;
        case 1 << B_B: if (!battle) action = MMO_JUMP; break;
        case 1 << B_X: if (!battle) action = MMO_TOP_MENU; break;
        case 1 << B_PLUS: action = battle ? MMO_CHAIN_ATTACK : MMO_PAUSE; break;
        case 1 << B_STICK_R: action = battle ? MMO_DASH : MMO_MAP_OVERLAY; break;
        case 1 << B_LEFT: action = MMO_INTERLINK; break;
        case 1 << B_ZR: action = MMO_ATTENTION; break;
        case 1 << B_R: action = MMO_TARGET_NEXT; break;
        case 1 << B_L: action = MMO_TARGET_NEXT; modifier = KEY_LSHIFT; break;
        }
        for (int index = 0; index < 6 && action < 0; index++) {
            if ((buttons & ~(1u << B_ZR)) == (1u << art_bits[index])) {
                action = MMO_ART_1 + index;
                if (buttons & (1u << B_ZR)) modifier = KEY_LSHIFT;
            }
        }
        for (int index = 0; index < 4; index++) {
            if (buttons == ((1u << B_ZL) | (1u << tactic_bits[index]))) {
                keys[0] = KEY_LCTRL;
                keys[1] = (uint8_t)(KEY_1 + index);
                return 2;
            }
        }
    }
    if (modifier) keys[0] = (uint8_t)modifier;
    return input_mmo_keys_of(map, action, keys + !!modifier, 1) ? 1 + !!modifier : 0;
}

uint64_t input_mmo(MmoState *st, const uint8_t down[KEY_COUNT], const int32_t mouse[2],
                   int menu_open, int map_open, int in_battle,
                   int32_t sl[2], int32_t sr[2], MmoEvents *ev_out) {
    if (!configured) input_mmo_configure();
    MmoEvents ev = {.shortcut_row = 0, .party_slot = -1, .page_dir = 0, .menu_accept2 = 0, .menu_lr = 0};
    uint64_t b = 0;
    sl[0] = sl[1] = sr[0] = sr[1] = 0;

    int shift = down[KEY_LSHIFT] || down[KEY_RSHIFT];
    int ctrl = down[KEY_LCTRL] || down[KEY_RCTRL];
    int alt = down[KEY_LALT];
    int mu = act_down(down, MMO_MOVE_UP), md = act_down(down, MMO_MOVE_DOWN);
    int ml = act_down(down, MMO_MOVE_LEFT), mr = act_down(down, MMO_MOVE_RIGHT);

    int both = down[KEY_MOUSE_L] && down[KEY_MOUSE_R];
    int movement = mu | (md << 1) | (ml << 2) | (mr << 3) | (both << 4);
    int toggle = !ctrl && !alt && act_down(down, MMO_AUTORUN);
    if (menu_open || in_battle || (st->autorun && (movement & ~st->prev_move))) {
        st->autorun = 0;
    }
    else if (toggle && !st->prev_autorun) {
        st->autorun ^= 1;
        st->run_heading = st->camera_heading + atan2f((float)(mr - ml), (float)((mu || both) - md));
    }
    st->prev_autorun = (uint8_t)toggle;
    st->prev_move = (uint8_t)movement;

    static const int shortcut_rows[] = {5, 10, 18, 1, 14, 13, 17, 6, 11};
    for (int index = 0; index < 9; index++) {
        int held = !ctrl && !alt && !shift && act_down(down, MMO_SC_QUESTS + index);
        if (!menu_open && held && !st->prev_sc[index] && !ev.shortcut_row) ev.shortcut_row = shortcut_rows[index];
        st->prev_sc[index] = (uint8_t)held;
    }
    for (int index = 0; index < 7; index++) {
        int held = alt && down[KEY_1 + index];
        if (!menu_open && held && !st->prev_alt_num[index]) ev.party_slot = index;
        st->prev_alt_num[index] = (uint8_t)held;
    }

    if (menu_open) {
        if (menu_open == MMO_CHAIN_ARTS && !ctrl && !alt) {
            for (int index = 0; index < 3; index++) {
                if (act_down(down, MMO_ART_1 + index)) {
                    if (ev_out) *ev_out = ev;
                    return 1ull << art_bits[index];
                }
            }
        }
        if (map_open) {
            stick(sl, mr - ml, mu - md);
        } else {
            if (mu) b |= 1ull << B_UP;
            if (md) b |= 1ull << B_DOWN;
            if (ml) b |= 1ull << B_LEFT;
            if (mr) b |= 1ull << B_RIGHT;
        }
        if (act_down(down, MMO_MENU_ACCEPT1)) b |= 1ull << B_A;
        if (menu_open != MMO_CHAIN_ARTS && act_down(down, MMO_MENU_BACK)) b |= 1ull << B_B;
        int acc2 = menu_open != MMO_CHAIN_ARTS && act_down(down, MMO_MENU_ACCEPT2);
        if (acc2 && !st->prev_acc2) ev.menu_accept2 = 1;
        st->prev_acc2 = (uint8_t)acc2;

        int pt = act_down(down, MMO_MENU_PREV_TAB);
        int nt = act_down(down, MMO_MENU_NEXT_TAB);
        if (pt) b |= 1ull << B_L;
        if (nt) b |= 1ull << B_R;
        if ((pt || ml) && !st->prev_menu_lr[0]) ev.menu_lr = -1;
        if ((nt || mr) && !st->prev_menu_lr[1]) ev.menu_lr = 1;
        st->prev_menu_lr[0] = (uint8_t)(pt || ml);
        st->prev_menu_lr[1] = (uint8_t)(nt || mr);

        int pu = act_down(down, MMO_PAGE_UP);
        int pd = act_down(down, MMO_PAGE_DOWN);
        if (pu && !st->prev_pg_up) ev.page_dir = 1;
        else if (pd && !st->prev_pg_dn) ev.page_dir = -1;
        st->prev_pg_up = (uint8_t)pu;
        st->prev_pg_dn = (uint8_t)pd;

        if (act_down(down, MMO_MENU_PIN) || act_down(down, MMO_PAUSE)) b |= 1ull << B_PLUS;
        if (ev_out) *ev_out = ev;
        return b;
    }

    st->prev_pg_up = st->prev_pg_dn = st->prev_acc2 = 0;
    st->prev_menu_lr[0] = st->prev_menu_lr[1] = 0;

    stick(sl, mr - ml, (mu || both) - md);
    if (st->autorun) {
        if (down[KEY_MOUSE_R]) st->run_heading = st->camera_heading;
        float angle = st->run_heading - st->camera_heading;
        sl[0] = (int32_t)lroundf(sinf(angle) * STICK_MAX);
        sl[1] = (int32_t)lroundf(cosf(angle) * STICK_MAX);
    }
    if (input_mmo_look(down)) sr[0] = mouse[0], sr[1] = mouse[1];

    // CTRL + 1..4: Party Tactics (ZL + D-Up/Right/Down/Left: Focus Target, Fusion First, Follow Leader, Any Combo).
    if (ctrl && !alt) {
        for (int i = 0; i < 4; i++) {
            if (down[KEY_1 + i]) {
                b |= (1ull << B_ZL) | (1ull << tactic_bits[i]);
            }
        }
    }

    // Battle Arts 1..6 (and Shift + 1..6 = Fusion Art with ZR).
    if (!ctrl && !alt) {
        for (int i = 0; i < 6; i++) {
            if (act_down(down, MMO_ART_1 + i)) {
                b |= 1ull << art_bits[i];
                if (shift) b |= 1ull << B_ZR;
            }
        }
    }

    // Target cycle: Tab = R (forward), Shift+Tab = L (reverse).
    if (!ctrl && !alt && act_down(down, MMO_TARGET_NEXT)) {
        if (shift) {
            b |= 1ull << B_L;
        } else {
            b |= 1ull << B_R;
        }
    }

    if (!ctrl && !alt) {
        if (!in_battle && act_down(down, MMO_JUMP)) b |= 1ull << B_B;
        if (act_down(down, MMO_INTERLINK)) b |= 1ull << B_LEFT;
        if (act_down(down, MMO_TALENT)) b |= 1ull << B_A;
        if (act_down(down, MMO_INTERACT)) b |= 1ull << B_A;
        if (act_down(down, MMO_ATTENTION)) b |= 1ull << B_ZR;
        if (act_down(down, MMO_MAP_OVERLAY)) b |= 1ull << B_STICK_R;
        if (act_down(down, MMO_PAUSE)) b |= 1ull << B_PLUS;
        if (act_down(down, MMO_TOP_MENU)) b |= 1ull << B_X;
        if (in_battle && act_down(down, MMO_DASH)) b |= 1ull << B_STICK_R;
        if (in_battle && act_down(down, MMO_CHAIN_ATTACK)) b |= 1ull << B_PLUS;
    }

    if (ev_out) *ev_out = ev;
    return b;
}
