// Host input for nn::hid (runtime/ov_input.c): an SDL3 gamepad (no SDL window needed), the keyboard and the mouse,
// merged into Switch npad button bits and stick axes. Button order follows libnx HidNpadButton (ISC). The key and pad
// bindings are the tables in input_map.c (xc3.ini overrides them). The keyboard and the mouse come from the window
// system's back end (input_wsys.h: input_win.c with Win32, input_sdl.c with SDL), which also owns the cursor capture.
// Keys and their map: docs/controls.md.
// The gamepad also rumbles (input_rumble) and, when it has a gyro and an accelerometer, feeds the six-axis sensor from a
// thread of its own (input_motion_start). Every SDL call on the gamepad is made under `sdl_lock`, and only pad_main reads
// it: SDL_UpdateGamepads reaches hid.dll and dinput8.dll, where one call took up to 156 ms on the test machine, with no
// gamepad connected too. The game's poll reads pad_main's latest snapshot, so a slow device delays input by that long
// and no frame waits for it.
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <SDL3/SDL.h>

#include "cfg.h"
#include "host.h"
#include "input.h"
#include "input_map.h"
#include "input_mmo.h"
#include "input_wsys.h"
#include "mp.h"
#include "mp_game.h"
#include "nvn_api.h"
#include "ui/menu.h"
#include "ui_mouse.h"
#include "vk.h"
#include "platform/platform.h"

enum { STICK_MAX = 32767, STICK_DEAD = 2500, STICK_DIR = 16384, TRIGGER_ON = 16384, RESCAN_MS = 1000 };

static PlatMutex lock = PLAT_MUTEX_INIT;
static int state;                    // 0 not started, 1 running, -1 disabled or SDL failed
static PlatMutex sdl_lock = PLAT_MUTEX_INIT;   // every SDL gamepad call; never taken with `lock` held after start
static PlatMutex snap_lock = PLAT_MUTEX_INIT;  // snap; taken inside `lock`, held for a copy
typedef struct { uint8_t pd[PAD_COUNT]; int16_t axes[4]; int connected; unsigned gen; } PadSnap;
static PadSnap snap;                 // pad_main's latest reading
static PadSnap read_snap;            // under lock: the reading of this poll
static unsigned pad_gen, pad_layout_gen;   // pad_gen counts gamepads opened; the layout is picked again when it moves
static SDL_Gamepad *pad;
static uint64_t next_scan;
static int pad_rumble;               // the open gamepad has rumble motors
static volatile int32_t pad_labels[4];  // ... and the labels of its south, east, west, north buttons (PAD_LABEL_*), any thread
static _Atomic int pad_family;
static int pad_east_a;               // ... and labels its east face button A (logged)
static int pad_layout = -1;          // PAD_LAYOUT_* in effect for the open gamepad, -1 to pick again; live (cfg_version)
static unsigned pad_layout_seen;
static volatile int32_t pad_layout_shown = -1;   // pad_layout for the menu (any thread), -1 without a gamepad
static SDL_JoystickID sensor_pad;    // the gamepad whose sensors the motion thread set up, 0 none
static int sensor_ok;                // ... and it has both sensors, enabled
static int motion_thread;            // 0 not started, 1 running, -1 off (XC3_MOTION=0, no SDL)

// SDL buttons of the gamepad inputs (input_map.h PAD_*), by position; PAD_ZL and PAD_ZR are the triggers (axes).
static const SDL_GamepadButton pad_sdl[PAD_COUNT] = {
    [PAD_SOUTH] = SDL_GAMEPAD_BUTTON_SOUTH, [PAD_EAST] = SDL_GAMEPAD_BUTTON_EAST, [PAD_WEST] = SDL_GAMEPAD_BUTTON_WEST,
    [PAD_NORTH] = SDL_GAMEPAD_BUTTON_NORTH, [PAD_LSTICK] = SDL_GAMEPAD_BUTTON_LEFT_STICK,
    [PAD_RSTICK] = SDL_GAMEPAD_BUTTON_RIGHT_STICK, [PAD_L] = SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,
    [PAD_R] = SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, [PAD_START] = SDL_GAMEPAD_BUTTON_START, [PAD_BACK] = SDL_GAMEPAD_BUTTON_BACK,
    [PAD_DPAD_LEFT] = SDL_GAMEPAD_BUTTON_DPAD_LEFT, [PAD_DPAD_UP] = SDL_GAMEPAD_BUTTON_DPAD_UP,
    [PAD_DPAD_RIGHT] = SDL_GAMEPAD_BUTTON_DPAD_RIGHT, [PAD_DPAD_DOWN] = SDL_GAMEPAD_BUTTON_DPAD_DOWN,
};

// XC3_INPUT_SCRIPT=<file>: lines "<frame> <button> [hold]" or "<frame> LSTICK|RSTICK <x> <y> [hold]", ORed into the real input.
// <frame> and its hold are 60 Hz ticks of game time since the first present (frame_step_ticks: presents at 60 fps), so
// the title menus get the presses at the same game time at any frame limit. A line "@<ms> ..." is timed instead: <ms>
// and its hold are milliseconds of the world clock (frame_step_world_us, game time since the loaded save's first
// frame), so it lands at the same game time at any frame rate and load length. A timed event shorter than a frame is
// applied once. In a script with timed lines (a recording) the untimed ones belong before the world clock: they stop
// when it starts, as the load ends at another tick in each run.
// at, hold: ticks, or microseconds of the world clock when timed.
typedef struct { uint64_t at, hold; int bit, stick, timed; int32_t x, y; int logged; char text[48]; } ScriptEv;
static const struct { const char *name; int bit; } script_buttons[] = {
    {"A", B_A}, {"B", B_B}, {"X", B_X}, {"Y", B_Y}, {"LCLICK", B_STICK_L}, {"RCLICK", B_STICK_R}, {"L", B_L}, {"R", B_R},
    {"ZL", B_ZL}, {"ZR", B_ZR}, {"PLUS", B_PLUS}, {"MINUS", B_MINUS}, {"LEFT", B_LEFT}, {"UP", B_UP}, {"RIGHT", B_RIGHT}, {"DOWN", B_DOWN},
};
static ScriptEv *script_ev;
static int script_n, script_state;   // 0 not loaded, 1 loaded
static int script_mixed;             // the script has timed lines: its untimed ones end where the world clock starts

static void script_load(void) {
    script_state = 1;
    const char *path = cfg_get("XC3_INPUT_SCRIPT");
    if (!path || !*path) return;
    FILE *f = fopen(path, "r");
    if (!f) { rt_log("input: cannot open XC3_INPUT_SCRIPT %s", path); return; }
    char line[256];
    int cap = 0, ln = 0;
    while (fgets(line, sizeof line, f)) {
        ln++;
        char *h = strchr(line, '#');
        if (h) *h = 0;
        char name[32];
        double at;
        int off = 0, timed = line[0] == '@';
        if (sscanf(line + timed, "%lf %31s%n", &at, name, &off) < 2 || at < 0) continue;
        off += timed;
        double unit = timed ? 1000.0 : 1.0;   // ms to us, or presents
        ScriptEv e = {.at = (uint64_t)(at * unit + 0.5), .hold = timed ? 66667 : 4, .bit = -1, .timed = timed};
        long a, b;
        double c;
        if (!strcmp(name, "LSTICK") || !strcmp(name, "RSTICK")) {
            int n = sscanf(line + off, "%ld %ld %lf", &a, &b, &c);
            if (n < 2) { rt_log("input: script line %d: %s needs x y [hold]", ln, name); continue; }
            e.stick = name[0] == 'L' ? 1 : 2; e.x = (int32_t)a; e.y = (int32_t)b;
            if (n >= 3 && c > 0) e.hold = (uint64_t)(c * unit + 0.5);
            snprintf(e.text, sizeof e.text, "%s %d %d", name, e.x, e.y);
        } else {
            for (size_t i = 0; i < sizeof script_buttons / sizeof *script_buttons; i++)
                if (!strcmp(name, script_buttons[i].name)) e.bit = script_buttons[i].bit;
            if (e.bit < 0) { rt_log("input: script line %d: unknown button %s", ln, name); continue; }
            if (sscanf(line + off, "%lf", &c) == 1 && c > 0) e.hold = (uint64_t)(c * unit + 0.5);
            snprintf(e.text, sizeof e.text, "%s", name);
        }
        if (script_n == cap) {
            cap = cap ? cap * 2 : 32;
            script_ev = realloc(script_ev, (size_t)cap * sizeof *script_ev);
            if (!script_ev) { script_n = 0; fclose(f); return; }
        }
        script_ev[script_n++] = e;
        script_mixed |= timed;
    }
    fclose(f);
    rt_log("input: script %s, %d events", path, script_n);
}

// The map-jump tour's input (tour.c), nav waypoint steerer (mp_game.c), and native UI mouse click pulse (ui_mouse.c).
static uint64_t tour_buttons;
static int32_t tour_rx, tour_lx, tour_ly;
static PlatMutex ui_pulse_lock = PLAT_MUTEX_INIT;
static uint64_t ui_pulse_btn;
static uint64_t ui_pulse_until_ns[64];
static uint64_t ui_hold_btn;
static volatile int32_t last_was_pad;

void input_ui_pulse(uint64_t buttons, int frames) {
    if (!buttons || frames <= 0) return;
    // Hold for frames * 35 ms (at least 1 full 30 Hz XC3 menu tick regardless of 120-240 FPS host polling rate).
    uint64_t until = plat_now_ns() + (uint64_t)frames * 35000000ull;
    plat_mutex_lock(&ui_pulse_lock);
    ui_pulse_btn |= buttons;
    for (; buttons; buttons &= buttons - 1) {
        int button = __builtin_ctzll(buttons);
        if (until > ui_pulse_until_ns[button]) ui_pulse_until_ns[button] = until;
    }
    plat_mutex_unlock(&ui_pulse_lock);
}

void input_ui_hold(uint64_t buttons) {
    plat_mutex_lock(&ui_pulse_lock);
    ui_hold_btn = buttons;
    plat_mutex_unlock(&ui_pulse_lock);
}

int input_last_was_pad(void) { return __atomic_load_n(&last_was_pad, __ATOMIC_RELAXED) != 0; }
void input_mouse_activity(void) { __atomic_store_n(&last_was_pad, 0, __ATOMIC_RELAXED); }

void input_tour(uint64_t buttons, int32_t rx) {
    __atomic_store_n(&tour_buttons, buttons, __ATOMIC_RELAXED);
    __atomic_store_n(&tour_rx, rx, __ATOMIC_RELAXED);
}

void input_tour_stick(int32_t lx, int32_t ly) {
    __atomic_store_n(&tour_lx, lx, __ATOMIC_RELAXED);
    __atomic_store_n(&tour_ly, ly, __ATOMIC_RELAXED);
}

static void script_apply(uint64_t *b, int32_t sl[2], int32_t sr[2]) {
    if (!script_state) script_load();
    if (!script_n) return;
    uint64_t fr = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), tick = frame_step_ticks();
    int64_t w = frame_step_world_us();
    for (int i = 0; i < script_n; i++) {
        ScriptEv *e = &script_ev[i];
        if (e->timed ? w < 0 : script_mixed && w >= 0) continue;
        uint64_t now = e->timed ? (uint64_t)w : tick;
        if (now < e->at || (now >= e->at + e->hold && (e->logged || !e->timed))) continue;
        if (!e->logged) {
            e->logged = 1;
            if (e->timed) rt_log("input: script frame %llu at %.1f ms: %s", (unsigned long long)fr, w / 1000.0, e->text);
            else rt_log("input: script frame %llu tick %llu: %s", (unsigned long long)fr, (unsigned long long)tick, e->text);
        }
        if (e->stick) { int32_t *s = e->stick == 1 ? sl : sr; s[0] = e->x; s[1] = e->y; }
        else *b |= 1ull << e->bit;
    }
}

// XC3_INPUT_RECORD=<file>: writes the merged input as XC3_INPUT_SCRIPT lines, one per button press and per stick
// segment, so a played session replays as a script. A stick segment ends when an axis moves by more than REC_STICK_STEP.
// An event that begins on the world clock is written timed ("@<ms>", hold in ms), one before it in ticks
// (frame_step_ticks). When the world clock starts, held buttons and sticks are cut there and go on as timed events.
enum { REC_STICK_STEP = 2048 };
static FILE *rec;
static int rec_state;                // 0 not opened, 1 recording, -1 off
static uint64_t rec_down[16];        // tick + 1 at which each button went down, 0 while up
static int64_t rec_down_w[16];       // the world clock then, -1 before it started
static uint64_t rec_stick_from[2];   // tick + 1 at which the current non-zero stick segment began
static int64_t rec_stick_w[2];
static int32_t rec_stick[2][2];
static int64_t rec_last_w = -1;      // the world clock at the previous apply

// "<tick> <what> <hold>" or "@<ms> <what> <hold ms>": from tick from and world clock from_w to now.
static void rec_line(uint64_t from, int64_t from_w, uint64_t fr, int64_t w, const char *what) {
    if (from_w >= 0 && w >= from_w)
        fprintf(rec, "@%.1f %s %.1f\n", from_w / 1000.0, what, (w > from_w ? w - from_w : 1000) / 1000.0);
    else
        fprintf(rec, "%llu %s %llu\n", (unsigned long long)from, what, (unsigned long long)(fr > from ? fr - from : 1));
}

static void rec_close_stick(int s, uint64_t fr, int64_t w) {
    if (!rec_stick_from[s]) return;
    char what[48];
    snprintf(what, sizeof what, "%s %d %d", s ? "RSTICK" : "LSTICK", rec_stick[s][0], rec_stick[s][1]);
    rec_line(rec_stick_from[s] - 1, rec_stick_w[s], fr, w, what);
    rec_stick_from[s] = 0;
}

static void rec_flush_all(void) {
    if (rec_state != 1) return;
    uint64_t fr = frame_step_ticks() + 1;
    int64_t w = frame_step_world_us();
    for (int i = 0; i < 16; i++)
        if (rec_down[i]) { rec_line(rec_down[i] - 1, rec_down_w[i], fr, w, script_buttons[i].name); rec_down[i] = 0; }
    rec_close_stick(0, fr, w);
    rec_close_stick(1, fr, w);
    fflush(rec);
}

static void rec_apply(uint64_t b, const int32_t sl[2], const int32_t sr[2]) {
    if (!rec_state) {
        const char *path = cfg_get("XC3_INPUT_RECORD");   // no default: not recording when unset
        rec = path && *path ? fopen(path, "w") : NULL;
        rec_state = rec ? 1 : -1;
        if (path && *path && !rec) rt_log("input: cannot open XC3_INPUT_RECORD %s", path);
        if (rec) { fprintf(rec, "# Recorded input (XC3_INPUT_RECORD); frame = 60 Hz ticks of game time, @ms = world clock.\n"); atexit(rec_flush_all);
                   rt_log("input: recording to %s", path); }
    }
    if (rec_state != 1) return;
    uint64_t fr = frame_step_ticks();
    int64_t w = frame_step_world_us();
    int wrote = 0;
    if (w >= 0 && rec_last_w < 0) {   // the world clock starts: what is held goes on as timed events from @0
        for (int i = 0; i < 16; i++)
            if (rec_down[i]) {
                rec_line(rec_down[i] - 1, -1, fr, -1, script_buttons[i].name);
                rec_down[i] = fr + 1, rec_down_w[i] = w;
                wrote = 1;
            }
        for (int s = 0; s < 2; s++)
            if (rec_stick_from[s]) {
                rec_close_stick(s, fr, -1);
                rec_stick_from[s] = fr + 1, rec_stick_w[s] = w;
                wrote = 1;
            }
    }
    rec_last_w = w;
    for (int i = 0; i < 16; i++) {
        int bit = script_buttons[i].bit, down = (b >> bit & 1) != 0;
        if (down && !rec_down[i]) rec_down[i] = fr + 1, rec_down_w[i] = w;
        else if (!down && rec_down[i]) {
            rec_line(rec_down[i] - 1, rec_down_w[i], fr, w, script_buttons[i].name);
            rec_down[i] = 0;
            wrote = 1;
        }
    }
    const int32_t *st[2] = {sl, sr};
    for (int s = 0; s < 2; s++) {
        int moved = abs(st[s][0] - rec_stick[s][0]) > REC_STICK_STEP || abs(st[s][1] - rec_stick[s][1]) > REC_STICK_STEP ||
                    ((st[s][0] || st[s][1]) != (rec_stick[s][0] || rec_stick[s][1]));
        if (!moved) continue;
        if (rec_stick_from[s]) { rec_close_stick(s, fr, w); wrote = 1; }
        rec_stick[s][0] = st[s][0]; rec_stick[s][1] = st[s][1];
        if (st[s][0] || st[s][1]) rec_stick_from[s] = fr + 1, rec_stick_w[s] = w;
    }
    if (wrote) fflush(rec);
}

static _Thread_local float mouse_sens = -1;
static _Thread_local unsigned mouse_sens_seen;

static float mouse_sens_get(void) {
    unsigned ver = cfg_version();
    if (mouse_sens >= 0 && ver == mouse_sens_seen) return mouse_sens;
    mouse_sens_seen = ver;
    double v = cfg_double("XC3_MOUSE_SENS");
    mouse_sens = (float)(v < 0 ? 0 : v > 10 ? 10 : v);
    return mouse_sens;
}


static uint64_t cam_direct_frame;   // last gfx frame where Cam1/Cam2 consumed raw mouse deltas directly
static PlatMutex mmo_ev_lock = PLAT_MUTEX_INIT;
static float cam_zoom_accum, cam_height_accum;
static _Atomic float camera_heading;
static int mmo_sc_pending, mmo_party_slot_pending = -1, mmo_party_cycle_pending;
static int mmo_page_pending, mmo_acc2_pending, mmo_lr_pending;

void input_mouse_cam_take(int32_t *dx, int32_t *dy, float *sens_out) {
    uint64_t fr = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    __atomic_store_n(&cam_direct_frame, fr ? fr : 1, __ATOMIC_RELAXED);
    if (!ikb_captured() || menu_is_open()) {
        *dx = *dy = 0;
        if (sens_out) *sens_out = 0.0f;
        return;
    }
    ikb_mouse_take(dx, dy);
    if (sens_out) *sens_out = mouse_sens_get();
}

void input_cam_wheel_take(float *zoom_out, float *height_out) {
    plat_mutex_lock(&mmo_ev_lock);
    if (zoom_out) *zoom_out = cam_zoom_accum;
    if (height_out) *height_out = cam_height_accum;
    cam_zoom_accum = cam_height_accum = 0.0f;
    plat_mutex_unlock(&mmo_ev_lock);
}

void input_camera_heading(float heading) {
    camera_heading = heading;
}

void input_mmo_world_actions(int *shortcut_row_out, int *party_slot_out, int *party_cycle_out) {
    plat_mutex_lock(&mmo_ev_lock);
    if (shortcut_row_out) *shortcut_row_out = mmo_sc_pending;
    if (party_slot_out) *party_slot_out = mmo_party_slot_pending;
    if (party_cycle_out) *party_cycle_out = mmo_party_cycle_pending;
    mmo_sc_pending = 0;
    mmo_party_slot_pending = -1;
    mmo_party_cycle_pending = 0;
    plat_mutex_unlock(&mmo_ev_lock);
}

void input_mmo_ui_actions(int *page_dir_out, int *accept2_out, int *menu_lr_out) {
    plat_mutex_lock(&mmo_ev_lock);
    if (page_dir_out) *page_dir_out = mmo_page_pending;
    if (accept2_out) *accept2_out = mmo_acc2_pending;
    if (menu_lr_out) *menu_lr_out = mmo_lr_pending;
    mmo_page_pending = 0;
    mmo_acc2_pending = 0;
    mmo_lr_pending = 0;
    plat_mutex_unlock(&mmo_ev_lock);
}

// The mouse camera as a right-stick sample, held for the whole presented frame. Under `lock`.
static void mouse_camera(int32_t out[2]) {
    static uint64_t frame = ~0ull, t0;
    static int32_t held[2];
    uint64_t now = plat_now_ns();
    uint64_t fr = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    uint64_t dfr = __atomic_load_n(&cam_direct_frame, __ATOMIC_RELAXED);
    int32_t dx, dy;
    if (!ikb_captured()) {
        ikb_mouse_take(&dx, &dy);
        held[0] = held[1] = 0;
        frame = ~0ull;
    } else if (dfr && dfr + 4 >= fr) {
        // Direct Cam1/Cam2 hook is consuming raw mouse deltas uncapped; keep right-stick at 0.
        held[0] = held[1] = 0;
    } else {
        double age = frame == ~0ull ? 0 : (double)(now - t0) / 1e9;
        if (fr != frame) {
            double dt = age < 0.004 ? 0.004 : age > 0.1 ? 0.1 : age;
            ikb_mouse_take(&dx, &dy);
            input_mouse_stick(dx, dy, dt, mouse_sens_get(), held);
            frame = fr;
            t0 = now;
        } else if (age > 0.1) {
            held[0] = held[1] = 0;   // frames stopped: do not hold a deflection
        }
    }
    out[0] = held[0];
    out[1] = held[1];
}

static int32_t axis(int16_t v) {
    int32_t a = v < -STICK_MAX ? -STICK_MAX : v;
    return a > -STICK_DEAD && a < STICK_DEAD ? 0 : a;
}

static int pad_number;   // 0 the first gamepad found, else the n-th connected (1..8)

int input_pad_number(void) {
    static int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (v < 0) {
        int n = cfg_int("XC3_PAD_NUMBER");
        v = n < 0 ? 0 : n > 8 ? 8 : n;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v;
}

// Open the gamepad (the first, or the one pad_number names) when none is open or the open one went away; logs once per
// change.
static void scan_pads(void) {
    if (pad && SDL_GamepadConnected(pad)) return;
    if (pad) {
        SDL_CloseGamepad(pad); pad = NULL; sensor_pad = 0; sensor_ok = 0;
        plat_xchg32(&pad_layout_shown, -1);
        pad_family = PAD_FAMILY_GENERIC;
        for (int i = 0; i < 4; i++) plat_xchg32(&pad_labels[i], PAD_LABEL_NONE);
        rt_log("input: gamepad disconnected");
    }
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n && !pad; i++)
        if (!pad_number || i == pad_number - 1) pad = SDL_OpenGamepad(ids[i]);
    SDL_free(ids);
    if (!pad) {
        static int last_n = -1;
        if (pad_number && n != last_n) {
            last_n = n;
            rt_log("input: pad_number = %d waiting (%d gamepad%s connected)", pad_number, n, n == 1 ? "" : "s");
        }
        return;
    }
    pad_rumble = SDL_GetBooleanProperty(SDL_GetGamepadProperties(pad), SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false);
    pad_east_a = SDL_GetGamepadButtonLabel(pad, SDL_GAMEPAD_BUTTON_EAST) == SDL_GAMEPAD_BUTTON_LABEL_A;
    SDL_GamepadType type = SDL_GetGamepadType(pad);
    if (type >= SDL_GAMEPAD_TYPE_PS3 && type <= SDL_GAMEPAD_TYPE_PS5) pad_family = PAD_FAMILY_PLAYSTATION;
    else if (type >= SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO && type <= SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR) pad_family = PAD_FAMILY_NINTENDO;
    else if (type == SDL_GAMEPAD_TYPE_XBOX360 || type == SDL_GAMEPAD_TYPE_XBOXONE) pad_family = PAD_FAMILY_XBOX;
#if SDL_VERSION_ATLEAST(3, 4, 0)
    else if (type == SDL_GAMEPAD_TYPE_STEAM) pad_family = PAD_FAMILY_STEAM;
#endif
    else pad_family = PAD_FAMILY_GENERIC;
    for (int i = 0; i < 4; i++) {
        SDL_GamepadButtonLabel lb = SDL_GetGamepadButtonLabel(pad, pad_sdl[PAD_SOUTH + i]);
        plat_xchg32(&pad_labels[i], lb == SDL_GAMEPAD_BUTTON_LABEL_A          ? PAD_LABEL_A
                                            : lb == SDL_GAMEPAD_BUTTON_LABEL_B        ? PAD_LABEL_B
                                            : lb == SDL_GAMEPAD_BUTTON_LABEL_X        ? PAD_LABEL_X
                                            : lb == SDL_GAMEPAD_BUTTON_LABEL_Y        ? PAD_LABEL_Y
                                            : lb == SDL_GAMEPAD_BUTTON_LABEL_CROSS    ? PAD_LABEL_CROSS
                                            : lb == SDL_GAMEPAD_BUTTON_LABEL_CIRCLE   ? PAD_LABEL_CIRCLE
                                            : lb == SDL_GAMEPAD_BUTTON_LABEL_SQUARE   ? PAD_LABEL_SQUARE
                                            : lb == SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE ? PAD_LABEL_TRIANGLE
                                                                                      : PAD_LABEL_NONE);
    }
    pad_gen++;
    int motion = SDL_GamepadHasSensor(pad, SDL_SENSOR_GYRO) && SDL_GamepadHasSensor(pad, SDL_SENSOR_ACCEL);
    rt_log("input: gamepad \"%s\" (pad_number = %d of %d, %s, %s, east button %s)", SDL_GetGamepadName(pad),
           pad_number, n, pad_rumble ? "rumble" : "no rumble",
           motion ? "gyro and accelerometer" : "no motion sensors", pad_east_a ? "labelled A" : "not labelled A");
}

// Under lock: the layout of the open gamepad, picked again when a setting or the gamepad changed; logs each change.
static int pad_layout_get(void) {
    unsigned ver = cfg_version();
    if (pad_layout >= 0 && ver == pad_layout_seen && read_snap.gen == pad_layout_gen) return pad_layout;
    pad_layout_seen = ver;
    pad_layout_gen = read_snap.gen;
    int was = pad_layout;
    const char *set = cfg_value("XC3_PAD_LAYOUT");
    pad_layout = input_pad_layout_pick(set);
    if (pad_layout != was)
        rt_log("input: gamepad layout %s (pad_layout = %s)", pad_layout == PAD_LAYOUT_XBOX ? "xbox" : "nintendo", set);
    plat_xchg32(&pad_layout_shown, pad_layout);
    return pad_layout;
}

// The XC3_BIND_* values last applied, one per line; the tables are built again when one changes (the menu's remapping rows write
// them while the game runs). Under lock.
static unsigned binds_seen = ~0u;
static char binds_applied[8192];

static void binds_refresh(void) {
    unsigned v = cfg_version();
    if (v == binds_seen) return;
    binds_seen = v;
    char now[sizeof binds_applied];
    now[0] = 0;
    size_t len = 0;
    for (int a = 0; a < ACTION_COUNT + MMO_ACTION_COUNT; a++) {   // the bind_ lines, then the mmo_bind_ ones
        char var[48];
        if (a < ACTION_COUNT) snprintf(var, sizeof var, "XC3_BIND_%s", input_action_name(a));
        else snprintf(var, sizeof var, "XC3_MMO_BIND_%s", input_mmo_action_name(a - ACTION_COUNT));
        const char *s = cfg_get(var);
        if (len < sizeof now) {
            int w = snprintf(now + len, sizeof now - len, "%s\n", s ? s : "");
            if (w > 0) len += (size_t)w < sizeof now - len ? (size_t)w : sizeof now - len;
        }
    }
    if (!strcmp(now, binds_applied)) return;
    memcpy(binds_applied, now, sizeof now);
    input_map_configure();
    input_mmo_configure();
}

static void pad_sample(PadSnap *s);
static void pad_main(void *arg);

static void start(void) {
    binds_refresh();
    const char *e = cfg_get("XC3_INPUT");
    if (e && !strcmp(e, "none")) { state = -1; rt_log("input: disabled (XC3_INPUT=none)"); return; }
    // pad_number: this game takes that one gamepad, and reads it without the window's focus, so that two games on one
    // machine (docs/multiplayer.md, "Two players on one machine") each have their own.
    pad_number = input_pad_number();
    if (pad_number) SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (!SDL_Init(SDL_INIT_GAMEPAD)) { state = -1; rt_log("input: SDL gamepad init failed (%s), keyboard only", SDL_GetError()); }
    else state = 1;
    if (state == 1) {
        plat_mutex_lock(&sdl_lock);
        scan_pads();
        pad_sample(&snap);
        if (!pad) rt_log("input: no gamepad (keyboard only until one is connected)");
        plat_mutex_unlock(&sdl_lock);
        if (!plat_thread_spawn(pad_main, NULL, "gamepad", 0)) rt_fatal("input: cannot start the gamepad thread");
    }
    if (state == -1) state = 2;   // keyboard only
}

static void stick_bits(uint64_t *b, int32_t x, int32_t y, int first) {
    if (x < -STICK_DIR) *b |= 1ull << (first + 0);
    if (y > STICK_DIR) *b |= 1ull << (first + 1);
    if (x > STICK_DIR) *b |= 1ull << (first + 2);
    if (y < -STICK_DIR) *b |= 1ull << (first + 3);
}

static void pick(int32_t *x, int32_t *y, int32_t kx, int32_t ky) {
    int64_t a = (int64_t)*x * *x + (int64_t)*y * *y, b = (int64_t)kx * kx + (int64_t)ky * ky;
    if (b > a) { *x = kx; *y = ky; }
}

// Under sdl_lock: the gamepad's state now, the gamepad opened first when none is and a rescan is due.
static void pad_sample(PadSnap *s) {
    memset(s, 0, sizeof *s);
    if ((!pad || !SDL_GamepadConnected(pad)) && plat_now_ns() / 1000000u >= next_scan) { next_scan = plat_now_ns() / 1000000u + RESCAN_MS; scan_pads(); }
    SDL_UpdateGamepads();
    s->gen = pad_gen;
    if (!pad || !SDL_GamepadConnected(pad)) return;
    s->connected = 1;
    for (int p = PAD_SOUTH; p < PAD_ZL; p++) s->pd[p] = SDL_GetGamepadButton(pad, pad_sdl[p]);
    s->pd[PAD_ZL] = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > TRIGGER_ON;
    s->pd[PAD_ZR] = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > TRIGGER_ON;
    s->axes[0] = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX);
    s->axes[1] = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY);
    s->axes[2] = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX);
    s->axes[3] = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY);
}

// Under lock, state 1: the open gamepad's inputs by position (pd[PAD_*] != 0 held); 0 without a connected gamepad.
static int pad_physical(uint8_t pd[PAD_COUNT]) {
    plat_mutex_lock(&snap_lock);
    read_snap = snap;
    plat_mutex_unlock(&snap_lock);
    if (read_snap.connected) memcpy(pd, read_snap.pd, PAD_COUNT);
    return read_snap.connected;
}

// Under lock, state 1: the open gamepad's buttons (Switch bits after XC3_PAD_LAYOUT and the XC3_BIND_* lines) and
// sticks; 0 without a connected gamepad.
static int pad_read(uint64_t *b, int32_t sl[2], int32_t sr[2]) {
    uint8_t pd[PAD_COUNT] = {0};
    if (!pad_physical(pd)) return 0;
    *b |= input_map_pad_buttons(pd, pad_layout_get());
    sl[0] = axis(read_snap.axes[0]);
    sl[1] = -axis(read_snap.axes[1]);
    sr[0] = axis(read_snap.axes[2]);
    sr[1] = -axis(read_snap.axes[3]);
    return 1;
}

// Text entry (swkbd_*.c) and in-game menu (ui/menu.cpp) input blocking: 0 off, 1 open, 2 closed awaiting release.
static volatile int32_t g_block;
static volatile int32_t g_menu;

static _Thread_local int kbm_mmo;
static _Thread_local unsigned kbm_ver = ~0u;

static int kbm_is_mmo(void) {
    unsigned v = cfg_version();
    if (v != kbm_ver) {
        kbm_ver = v;
        kbm_mmo = !strcmp(cfg_value("XC3_KBM_STYLE"), "mmo");
    }
    return kbm_mmo;
}

int input_mmo_active(void) { return kbm_is_mmo(); }

static int mmo_shift;
static int mmo_autorun;

int input_mmo_autorun(void) { return __atomic_load_n(&mmo_autorun, __ATOMIC_RELAXED); }

int input_fusion_modifier(void) {
    if (kbm_is_mmo() && !input_last_was_pad()) return __atomic_load_n(&mmo_shift, __ATOMIC_RELAXED);
    return (input_held() & (1ull << B_ZR)) != 0;
}

static void poll_merged(uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    uint64_t b = 0;
    int shift = 0;
    int32_t sl[2] = {0, 0}, sr[2] = {0, 0};
    plat_mutex_lock(&lock);
    if (!state) start();
    if (state > 0) {
        binds_refresh();
        if (state == 1) {
            uint64_t pb = 0;
            int32_t psl[2] = {0, 0}, psr[2] = {0, 0};
            if (pad_read(&pb, psl, psr)) {
                b |= pb;
                sl[0] = psl[0], sl[1] = psl[1], sr[0] = psr[0], sr[1] = psr[1];
                if (pb || psl[0] || psl[1] || psr[0] || psr[1]) __atomic_store_n(&last_was_pad, 1, __ATOMIC_RELAXED);
            }
        }
        static MmoState mmo;
        static int zoom_frames, zoom_dir;
        static float wheel_remainder;
        int fg = ikb_foreground();
        int m_st = plat_cas32(&g_menu, 0, 0), b_st = plat_cas32(&g_block, 0, 0);
        int ui_open = m_st == 1 || b_st == 1;
        int is_mmo = kbm_is_mmo();
        if (!is_mmo || m_st || b_st) memset(&mmo, 0, sizeof mmo);
        if (!fg || ui_open) zoom_frames = 0;
        if (fg || mmo.autorun) {
            uint8_t down[KEY_COUNT] = {0};
            int menu_context = ui_mouse_menu_open();
            int wmask = fg && menu_context != MMO_CHAIN_ARTS ? ikb_world_mouse_mask() : 0;
            int any_kb = 0;
            for (int k = 1; fg && k < KEY_COUNT; k++) {
                if (k == KEY_MOUSE_L) down[k] = (uint8_t)((wmask & 1) != 0);
                else if (k == KEY_MOUSE_R) down[k] = (uint8_t)((wmask & 2) != 0);
                else {
                    down[k] = ikb_down(k);
                    if (down[k]) any_kb = 1;
                }
            }
            if (any_kb || wmask) __atomic_store_n(&last_was_pad, 0, __ATOMIC_RELAXED);
            shift = is_mmo && !ui_open && (down[KEY_LSHIFT] || down[KEY_RSHIFT]) && !down[KEY_LCTRL] && !down[KEY_RCTRL] && !down[KEY_LALT];
            int32_t k[2] = {0}, kl[2] = {0, 0}, kr[2] = {0, 0};
            if (fg) mouse_camera(k);
            if (is_mmo) {
                if (!ui_open) {
                    MmoEvents mev = {0};
                    mmo.camera_heading = camera_heading;
                    if (sl[0] || sl[1]) mmo.autorun = 0;
                    b |= input_mmo(&mmo, down, k, menu_context, ui_mouse_map_open(),
                                   mp_in_battle_now(0), kl, kr, &mev);
                    if (mev.shortcut_row || mev.party_slot >= 0 || mev.page_dir || mev.menu_accept2 || mev.menu_lr) {
                        plat_mutex_lock(&mmo_ev_lock);
                        if (mev.shortcut_row) mmo_sc_pending = mev.shortcut_row;
                        if (mev.party_slot >= 0) mmo_party_slot_pending = mev.party_slot;
                        if (mev.page_dir) mmo_page_pending += mev.page_dir;
                        if (mev.menu_accept2) mmo_acc2_pending = 1;
                        if (mev.menu_lr) mmo_lr_pending = mev.menu_lr;
                        plat_mutex_unlock(&mmo_ev_lock);
                    }
                }
            } else {
                b |= input_map_buttons(down);
                input_map_stick(down, 0, kl);
                input_map_stick(down, 1, kr);
                pick(&kr[0], &kr[1], k[0], k[1]);
            }
            float wh = fg ? ikb_wheel_take() : 0;
            if (ui_open || (is_mmo && !down[KEY_LALT])) wheel_remainder = 0;
            else {
                wheel_remainder += wh;
                wh = truncf(wheel_remainder);
                wheel_remainder -= wh;
            }
            if (wh && !ui_open) {
                if (is_mmo) {
                    plat_mutex_lock(&mmo_ev_lock);
                    if (down[KEY_LALT]) {
                        mmo_party_cycle_pending -= (int)wh;
                    } else if (down[KEY_LSHIFT] || down[KEY_RSHIFT]) {
                        cam_height_accum += wh;
                    } else {
                        cam_zoom_accum += wh;
                    }
                    plat_mutex_unlock(&mmo_ev_lock);
                } else {
                    zoom_dir = wh > 0 ? 1 : -1;
                    zoom_frames = 6;
                }
            }
            if (!is_mmo && zoom_frames > 0 && !ui_open) {
                zoom_frames--;
                b |= 1ull << B_ZL;
                kr[1] = zoom_dir * STICK_MAX;
            }
            pick(&sl[0], &sl[1], kl[0], kl[1]);
            pick(&sr[0], &sr[1], kr[0], kr[1]);
        }
        __atomic_store_n(&mmo_autorun, mmo.autorun, __ATOMIC_RELAXED);
    }
    script_apply(&b, sl, sr);
    uint64_t tb = __atomic_load_n(&tour_buttons, __ATOMIC_RELAXED);
    int32_t trx = __atomic_load_n(&tour_rx, __ATOMIC_RELAXED);
    int32_t tlx = __atomic_load_n(&tour_lx, __ATOMIC_RELAXED), tly = __atomic_load_n(&tour_ly, __ATOMIC_RELAXED);
    b |= tb;
    if (trx) sr[0] = trx;
    if (tlx || tly) sl[0] = tlx, sl[1] = tly;
    plat_mutex_lock(&ui_pulse_lock);
    if (ui_pulse_btn) {
        uint64_t now = plat_now_ns();
        for (uint64_t pending = ui_pulse_btn; pending; pending &= pending - 1) {
            int button = __builtin_ctzll(pending);
            if (now >= ui_pulse_until_ns[button]) ui_pulse_btn &= ~(1ull << button);
        }
        b |= ui_pulse_btn;
    }
    b |= ui_hold_btn;
    plat_mutex_unlock(&ui_pulse_lock);
    rec_apply(b, sl, sr);
    // Minus and Plus held together (gamepad or keys) open or close the menu and never reach the game
    static int combo_held;
    int32_t st[4] = {sl[0], sl[1], sr[0], sr[1]};
    int toggle = input_menu_gate(&combo_held, menu_is_open(), &b, st);
    static int overlay_held;   // L3+R3 step the performance overlay (F10)
    int overlay = input_overlay_gate(&overlay_held, &b);
    // Block combat pause menu (Minus) during a party battle, after the Minus+Plus menu combo has been checked.
    if (mp_game_in_party_battle()) b &= ~(1ull << B_MINUS);
    sl[0] = st[0], sl[1] = st[1], sr[0] = st[2], sr[1] = st[3];
    __atomic_store_n(&mmo_shift, shift, __ATOMIC_RELAXED);
    plat_mutex_unlock(&lock);
    if (toggle) menu_toggle();
    if (overlay) menu_perf_cycle();
    stick_bits(&b, sl[0], sl[1], B_SL_LEFT);
    stick_bits(&b, sr[0], sr[1], B_SR_LEFT);
    *buttons = b; *lx = sl[0]; *ly = sl[1]; *rx = sr[0]; *ry = sr[1];
}

int input_cursor_allowed(void) {
    const char *in = cfg_get("XC3_INPUT");
    return g_block != 1 && g_menu != 1 && mouse_sens_get() > 0 && !(in && !strcmp(in, "none"));
}

// Multiplayer (mp_game.c): bit 63 is take_on, low bits are take_buttons, updated atomically in one word.
#define TAKE_ON_BIT (1ull << 63)
static uint64_t take_word, held, guest_held;

uint64_t input_held(void) { return __atomic_load_n(&held, __ATOMIC_RELAXED); }

uint64_t input_guest_held(void) { return __atomic_load_n(&guest_held, __ATOMIC_RELAXED); }

void input_take(int on, uint64_t buttons) {
    uint64_t w = on ? (TAKE_ON_BIT | (buttons & ~TAKE_ON_BIT)) : 0;
    __atomic_store_n(&take_word, w, __ATOMIC_RELEASE);
}

void input_block(int on) {
    if (on) input_ui_hold(0);
    plat_xchg32(&g_block, on ? 1 : 2);
    ikb_cursor_update();
}

// The in-game menu (ui/menu.cpp) blocks the game's input the same way: g_menu 0 closed, 1 open, 2 closed, waiting for
// the release. The cursor is released while it is open, for the menu's mouse.
void input_menu(int open) {
    if (open) input_ui_hold(0);
    plat_xchg32(&g_menu, open ? 1 : 2);
    if (!open) ikb_menu_closed();   // the capture before Esc comes back
    ikb_cursor_update();
}

// 1 while flag (g_block, g_menu) blocks the game's input; state 2 ends at the first poll with nothing held.
static int blocked(volatile int32_t *flag, uint64_t buttons) {
    int32_t k = *flag;
    return k && !(k == 2 && !buttons && plat_cas32(flag, 0, 2) == 2);
}

void input_poll(uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    poll_merged(buttons, lx, ly, rx, ry);
    int text = blocked(&g_block, *buttons), menu = blocked(&g_menu, *buttons);
    uint64_t tw = __atomic_load_n(&take_word, __ATOMIC_ACQUIRE);
    int taken = (tw & TAKE_ON_BIT) != 0;
    __atomic_store_n(&held, (text || menu || taken) ? 0 : *buttons, __ATOMIC_RELAXED);
    if (text) *buttons = 0;
    else if (taken) *buttons = tw & ~TAKE_ON_BIT;
    else if (menu) *buttons = 0;
    __atomic_store_n(&guest_held, *buttons, __ATOMIC_RELAXED);
    if (text || menu || taken) {
        *lx = *ly = *rx = *ry = 0;
    }
}

void input_poll_ui(uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    poll_merged(buttons, lx, ly, rx, ry);
}

int input_pad_read(uint64_t *buttons, int32_t *lx, int32_t *ly) {
    uint64_t b = 0;
    int32_t sl[2] = {0, 0}, sr[2] = {0, 0};
    plat_mutex_lock(&lock);
    if (!state) start();
    if (state > 0) binds_refresh();
    int ok = state == 1 && pad_read(&b, sl, sr);
    plat_mutex_unlock(&lock);
    *buttons = b;
    *lx = sl[0];
    *ly = sl[1];
    return ok;
}

uint16_t rumble_motor(float a, float curve, float strength) {
    if (!(a > 0) || !(strength > 0)) return 0;
    float v = powf(a > 1 ? 1 : a, curve) * strength * 65535.0f + 0.5f;
    return v >= 65535.0f ? 65535 : (uint16_t)v;
}

int input_pad_layout(void) {
    return (int)plat_cas32(&pad_layout_shown, 0, 0);
}

int input_pad_south_label(void) {
    plat_mutex_lock(&lock);
    if (!state) start();
    int l = state == 1 ? (int)plat_cas32(&pad_labels[0], 0, 0) : PAD_LABEL_NONE;
    plat_mutex_unlock(&lock);
    return l;
}

int input_pad_label(int pad_id) {
    if (pad_id < PAD_SOUTH || pad_id > PAD_NORTH) return PAD_LABEL_NONE;
    return (int)plat_cas32(&pad_labels[pad_id - PAD_SOUTH], 0, 0);
}

int input_pad_family(void) { return pad_family; }

void input_map_snapshot(InputMap *m) {
    plat_mutex_lock(&lock);
    if (!state) start();
    if (state > 0) binds_refresh();
    *m = input_map;
    plat_mutex_unlock(&lock);
}

void input_mmo_snapshot(MmoMap *m) {
    plat_mutex_lock(&lock);
    if (!state) start();
    if (state > 0) binds_refresh();
    *m = input_mmo_map;
    plat_mutex_unlock(&lock);
}

int input_capture(int reset, int *id) {
    static uint8_t prev_k[KEY_COUNT], prev_p[PAD_COUNT];
    static int prev_esc;
    uint8_t k[KEY_COUNT] = {0}, p[PAD_COUNT] = {0};
    int fg = ikb_foreground();
    for (int i = 1; i < KEY_COUNT; i++) k[i] = fg && ikb_down(i);
    int esc = fg && ikb_escape();
    plat_mutex_lock(&lock);
    if (!state) start();
    if (state == 1) pad_physical(p);
    plat_mutex_unlock(&lock);
    int got = INPUT_CAPTURE_NONE;
    if (!reset) {
        if (esc && !prev_esc) got = INPUT_CAPTURE_CANCEL;
        for (int i = 1; i < KEY_COUNT && !got; i++)
            if (k[i] && !prev_k[i]) got = INPUT_CAPTURE_KEY, *id = i;
        for (int i = 1; i < PAD_COUNT && !got; i++)
            if (p[i] && !prev_p[i]) got = INPUT_CAPTURE_PAD, *id = i;
    }
    memcpy(prev_k, k, sizeof k);
    memcpy(prev_p, p, sizeof p);
    prev_esc = esc;
    return got;
}

int input_rumble_triggers_enabled(void) {
    return cfg_bool("XC3_RUMBLE_TRIGGERS");
}

int input_rumble(uint16_t low, uint16_t high, uint32_t ms) {
    int ok = 0;
    static int triggers = -1;
    static unsigned seen;
    if (triggers < 0 || seen != cfg_version()) seen = cfg_version(), triggers = input_rumble_triggers_enabled();
    plat_mutex_lock(&sdl_lock);
    if (state == 1 && pad && pad_rumble) {
        ok = SDL_RumbleGamepad(pad, low, high, ms);
        if (triggers) SDL_RumbleGamepadTriggers(pad, high, high, ms);   // unsupported pads return false: ignored
    }
    plat_mutex_unlock(&sdl_lock);
    return ok;
}

// SDL gamepad sensor axes (SDL_sensor.h, a gamepad held in front of you): x to the right, y up out of the face (lying
// flat face up, +y points at the ceiling), z toward the player (out of the bottom edge). The accelerometer reads the
// push against gravity in m/s^2 (lying flat: y = +9.81); the gyro reads rad/s, counter-clockwise positive (right hand).
// Switch six-axis axes (nn::hid, as MacNativeGames' GCMotion feed and its Pro Controller HID path use them): x to the
// right, y toward the top edge (away from the player), z out of the face; acceleration as gravity reads (lying flat:
// z = -1 G). So Switch x = SDL x, Switch y = -SDL z, Switch z = SDL y: a rotation (right-handed to right-handed), so the
// gyro keeps its sense, while the acceleration is also negated (push -> gravity) and scaled to G.
void input_motion_axes(const float a[3], const float g[3], double acc[3], double gyro[3]) {
    acc[0] = -a[0] / SDL_STANDARD_GRAVITY;
    acc[1] = a[2] / SDL_STANDARD_GRAVITY;
    acc[2] = -a[1] / SDL_STANDARD_GRAVITY;
    gyro[0] = g[0];
    gyro[1] = -g[2];
    gyro[2] = g[1];
}

// Under sdl_lock: (re)enable the sensors when the open gamepad changed; 1 if it has both and they are on.
static int sensors_ready(void) {
    SDL_JoystickID id = SDL_GetGamepadID(pad);
    if (id == sensor_pad) return sensor_ok;
    sensor_pad = id;
    // Nothing drains the SDL event queue: no event per sample (the data still updates, SDL_SendJoystickSensor)
    SDL_SetEventEnabled(SDL_EVENT_GAMEPAD_SENSOR_UPDATE, false);
    sensor_ok =SDL_GamepadHasSensor(pad, SDL_SENSOR_GYRO) && SDL_GamepadHasSensor(pad, SDL_SENSOR_ACCEL) &&
                SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_GYRO, true) &&
                SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_ACCEL, true);
    if (sensor_ok) rt_log("input: motion sensors on (gyro %.0f Hz, accelerometer %.0f Hz)",
                          (double)SDL_GetGamepadSensorDataRate(pad, SDL_SENSOR_GYRO),
                          (double)SDL_GetGamepadSensorDataRate(pad, SDL_SENSOR_ACCEL));
    else rt_log("input: \"%s\" has no gyro and accelerometer: the six-axis sensor reads a controller at rest",
                SDL_GetGamepadName(pad));
    return sensor_ok;
}

int input_motion_enabled(void) {
    static int on = -1;
    static unsigned seen;
    unsigned v = cfg_version();
    if (on < 0 || v != seen) {
        seen = v;
        on = cfg_bool("XC3_MOTION");
    }
    return on;
}

// 250 Hz: the gamepads update (reports read, rumble expiry), the snapshot the game reads is published and the newest
// gyro and accelerometer sample goes into the fusion. Without a gamepad with sensors, or with motion off (XC3_MOTION=0,
// live), nothing is fed and the six-axis sensor reads at rest.
static void pad_main(void *arg) {
    (void)arg;
    for (;;) {
        plat_wait_ns(4000000);
        float a[3], g[3];
        int have = 0;
        PadSnap s;
        plat_mutex_lock(&sdl_lock);
        pad_sample(&s);
        if (s.connected)
            have = sensors_ready() && SDL_GetGamepadSensorData(pad, SDL_SENSOR_ACCEL, a, 3) &&
                   SDL_GetGamepadSensorData(pad, SDL_SENSOR_GYRO, g, 3);
        plat_mutex_unlock(&sdl_lock);
        plat_mutex_lock(&snap_lock);
        snap = s;
        plat_mutex_unlock(&snap_lock);
        if (!have || !input_motion_enabled()) continue;
        double acc[3], gyro[3];
        input_motion_axes(a, g, acc, gyro);
        motion_feed(motion_global(), acc, gyro, kern_now_ns());
    }
}

void input_motion_start(void) {
    plat_mutex_lock(&lock);
    if (!state) start();
    if (!motion_thread) {
        if (!input_motion_enabled()) rt_log("input: motion off (XC3_MOTION=0); it can be turned on while the game runs");
        motion_thread = 1;
    }
    plat_mutex_unlock(&lock);
}
