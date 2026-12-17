// Adapted from Lucky7 (lucky7-xc3) runtime/hle/xc2.c xc3_tour and xc3_world_shown @ 8b596bc (MIT, Copyright (c) 2026
// Peiikai, Copyright (c) 2026 XCDE Recomp contributors): the Skip Travel request, the world state checks and the
// tour's phases. The event and fight tours are left out.
//
// Map-jump tour, a test tool: XC3_TOUR=<list from tools/tour_list.py> jumps the party to each landmark in turn, as the
// game's Skip Travel does, so a run reaches the field of every region without anyone playing. Per line: the jump, the
// load (XC3_TOUR_WAIT s at least, default 25, then until the world is shown, 3 minutes at most), a capture
// (<XC3_TOUR_OUT>/tour_<jump id>.png, default folder tour), then the right stick held for 8 s while the frame rate of
// that turn is logged ("tour: ... fps while turning"). The first jump waits until XC3_TOUR_START s after the first
// tick (default 60) and for the world with no story event playing: load a save past the opening first (Continue with
// tools/input/load_save.txt). XC3_TOUR_FROM and XC3_TOUR_COUNT pick lines. The game exits after the last line.
//
// The world tick runs tour_tick (world.c). A landmark's Skip Travel builds a request and calls
// main+0xd66b40(world, request), world = the tick's object + 0x208: +0 1, +4 the map, +0x30 the formation's hash
// (SYS_MapJumpList), +0x58 1.0, +0x74 0x204, +0x90 and +0x94 0.5. The request lives on the patch page (+0x800), in
// guest memory. The tour does not jump during a story event: one during the opening's story chain did nothing, and the
// next one crashed the renderer, so the tour starts from a save past it.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "dispatch.h"
#include "gfx.h"
#include "gfx_wsys.h"
#include "host.h"
#include "input.h"
#include "layout.h"
#include "mp_game.h"
#include "nvn_api.h"
#include "platform/platform.h"
#include "world.h"

#define TOUR_REQ 0x800          // patch page: the jump request, 0x180 bytes
#define FN_JUMP 0xd66b40ull     // main offset
#define TOUR_MAX 2048
#define TURN_NS 8000000000ull
#define LOAD_MAX_NS 180000000000ull
#define TURN_RX 24000

static uint32_t ids[TOUR_MAX], maps[TOUR_MAX], hashes[TOUR_MAX], n, idx, end_idx;
static int phase;
static uint64_t t0, f0, wait_ns, start_ns;
static char out_dir[512];

static uint64_t env_u(const char *name, uint64_t def) {
    const char *v = cfg_get(name);
    return v && *v ? strtoull(v, NULL, 10) : def;
}

static uint64_t frames(void) { return __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED); }

static int jumped;   // a tour jump has been made

// On the title, in a load, before the world is drawn, or in a story event. The world-shown word guards the title and
// the first load only: after a tour jump it stays 0 with the field on screen (Colony 9, line 0 from a save), and the
// tour waited there for good.
static int world_busy(const uint8_t *st) { return !world_loaded(st) || (!jumped && !world_shown()) || world_event(); }

static void state_log(const char *what, const uint8_t *st) {
    uint32_t word = 0;
    if (st) memcpy(&word, st + 0xe8, 4);
    rt_log("tour: %s: state %08x %02x, shown %d, event %u", what, word, st ? st[0xea] : 0xff, world_shown(), world_event());
}

void world_jump(Cpu *c, uint64_t self, uint32_t map, uint32_t formation) {
    uint32_t w[0x60] = {0};
    w[0] = 1, w[1] = map, w[0x30 / 4] = formation, w[0x58 / 4] = 0x3f800000, w[0x74 / 4] = 0x204;
    w[0x90 / 4] = w[0x94 / 4] = 0x3f000000;
    uint8_t *req = (uint8_t *)rt_patch_page() + TOUR_REQ;
    memcpy(req, w, sizeof w);
    rt_call(c, MOD_MAIN_BASE + FN_JUMP, 2, self + 0x208, (uint64_t)(uintptr_t)req);
}

// A Skip Travel asked from outside the game by a test tool (the xc3-play bots, for a landmark their player has
// discovered): it writes the landmark's formation hash (SYS_MapJumpList FormationID) to tour_jump_formation, then its
// map to tour_jump_map. The first world tick after the world has been loaded, with no event, battle (state bit 0x40;
// the game's own Skip Travel is refused in a battle too), menu or field pause and its time running, for CALM_NS makes
// the jump and clears tour_jump_map.
static volatile uint32_t tour_jump_formation, tour_jump_map;
static uint64_t asked;      // when the waiting request was first seen held (0: said already)
static uint32_t said_for;   // its map + 1, 0 after a jump
static uint64_t calm_since; // since when the world has been free for the jump (0: not free)
// The world stays free this long before the jump is made: the end of a battle clears state bit 0x40 before its own
// transition is over. Run cont249: Eve's bot asked for Skip Travel a second after her battle ended, the jump was made
// on the first tick without the bit, and her game's world stood still from then on (the field drawn, its clock stopped).
#define CALM_NS 3000000000ull
// State word bits of a menu, a tutorial or a field pause (xc3-play team.py world_word), and of a battle.
#define HOLD_BITS (0x02422000u | 0x40u)
// The time manager's pointer (through its GOT slot) and its world time scale: 0 while something holds the world. A
// battle's end holds it for some seconds with none of HOLD_BITS set; in run cont250 a jump made 3 s into such a hold
// left Eve's field frozen as well.
#define TIME_MANAGER_GOT 0x1b4c820ull   // main offset
#define TIME_SCALE 0x4cc

// The world's time scale, or -1 when it cannot be read.
static float time_scale(void) {
    uint64_t manager = world_rd64(world_rd64(MOD_MAIN_BASE + TIME_MANAGER_GOT));
    float scale = -1.0f;
    if (!manager || !plat_mem_read(manager + TIME_SCALE, &scale, sizeof scale)) return -1.0f;
    return scale;
}

// An outside jump whose load has not finished this long logs the world state and every guest thread's wait once. Run
// cont252: Eve's game, asked to jump within map 22 from inside the Erythia relay base, held state word 0008000b (a map
// loading, bit 0x80000 that world_loaded does not test) with its clock stopped for minutes while it went on presenting
// frames.
#define JUMP_LOAD_DUMP_NS (30 * 1000000000ull)
static uint64_t jumped_at;   // when the last outside jump was made (0: its load finished or was reported)

static void outside_jump(Cpu *c, uint64_t self) {
    if (jumped_at) {
        const uint8_t *js = world_state(c, self);
        uint64_t t = plat_now_ns();
        uint32_t jw = 0;
        if (js) memcpy(&jw, js + 0xe8, 4);
        if (world_loaded(js) && !(jw & 0x80000u) && time_scale() != 0.0f && t - jumped_at > 2000000000ull) {
            rt_log("tour: the outside jump's load finished after %llu s", (unsigned long long)((t - jumped_at) / 1000000000ull));
            jumped_at = 0;
        } else if (t - jumped_at > JUMP_LOAD_DUMP_NS) {
            rt_log("tour: the outside jump's load has not finished after %llu s: every thread's wait follows",
                   (unsigned long long)((t - jumped_at) / 1000000000ull));
            if (js) state_log("jump load", js);
            kern_hang_dump();
            jumped_at = 0;
        }
    }
    uint32_t map = tour_jump_map;
    if (!map) return;
    const uint8_t *st = world_state(c, self);
    uint32_t word = 0;
    if (st) memcpy(&word, st + 0xe8, 4);
    // Not world_busy: its world-shown word stays 0 after a jump or a game-over's reload as well as before the first
    // load (run cont215: after the party's defeats, every jump Ann's bot asked for waited "busy", state word 3,
    // shown 0, no event). The bot asks only from the field.
    int busy = !world_loaded(st) || world_event();
    uint64_t now = plat_now_ns();
    // The battle manager's own flag as well: it stays on after state bit 0x40 has cleared while the enemies the battle
    // listed are still out. Runs cont252 and cont253: Eve's and Ann's jumps were made 24 s after the bit cleared with
    // the flag still on, and each game stood at state word 0008000b with its clock stopped from then on.
    int held = time_scale() == 0.0f || mp_in_battle_now(0);
    if (busy || (word & HOLD_BITS) || held) calm_since = 0;
    else if (!calm_since) calm_since = now ? now : 1;
    if (busy || (word & HOLD_BITS) || held || now - calm_since < CALM_NS) {
        // says once per request, after 5 s, what holds it (run cont211: a bot's jump waited 20 s and was given up
        // with no word of why)
        if (said_for != map + 1) said_for = map + 1, asked = now;
        else if (asked && now - asked > 5000000000ull) {
            asked = 0;
            rt_log("tour: Skip Travel to map %u from outside waits: %s (state word %08x)", map,
                   busy ? "the world is loading or in an event" : (word & 0x40) ? "a battle" :
                   (word & HOLD_BITS) ? "a menu, a tutorial or a field pause" :
                   held ? "the world's time, held at 0, or the battle manager" : "the world to stay free for 3 s", word);
            if (st) state_log("Skip Travel waits", st);
        }
        return;
    }
    uint32_t formation = tour_jump_formation;
    tour_jump_map = 0;
    said_for = 0;
    rt_log("tour: Skip Travel to map %u, landmark formation %08x, asked from outside the game", map, formation);
    world_jump(c, self, map, formation);
    jumped_at = now ? now : 1;
}

void tour_tick(Cpu *c, uint64_t self) {
    outside_jump(c, self);
    if (!n) return;
    uint64_t now = plat_now_ns(), frame = frames();
    if (phase == 0) {
        if (now - t0 < start_ns) return;
        phase = 1;
    }
    if (phase == 1) {
        if (idx >= end_idx) {
            input_tour(0, 0);
            rt_log("tour: done, %u jumps", end_idx);
            n = 0;
            gfx_window_closed();   // saves the pipeline cache and the profile, then exits
            return;
        }
        const uint8_t *st = world_state(c, self);
        static uint64_t waited;
        if (world_busy(st)) {
            if (now - waited >= 30000000000ull) waited = now, state_log("waiting to jump", st);
            return;
        }
        rt_log("tour: line %u, jump %u to map %u at frame %llu", idx, ids[idx], maps[idx], (unsigned long long)frame);
        world_jump(c, self, maps[idx], hashes[idx]);
        jumped = 1;
        t0 = now, phase = 2;
    } else if (phase == 2) {
        const uint8_t *st = world_state(c, self);
        int busy = world_busy(st);
        if (now - t0 < wait_ns || (busy && now - t0 < LOAD_MAX_NS)) return;
        if (busy) state_log("still busy after 3 minutes", st);
        rt_log("tour: line %u, loaded after %llu s%s", idx, (unsigned long long)((now - t0) / 1000000000ull),
               busy ? " (still busy at the limit)" : "");
        char path[600];
        snprintf(path, sizeof path, "%s/tour_%u.png", out_dir, ids[idx]);
        gfx_shot_request(path);
        vk_dump_tour_shot();
        input_tour(0, TURN_RX);
        t0 = now, f0 = frame, phase = 3;
    } else if (phase == 3) {
        if (now - t0 < TURN_NS) return;
        input_tour(0, 0);
        rt_log("tour: line %u, jump %u: %.1f fps while turning", idx, ids[idx],
               (double)(frame - f0) * 1e9 / (double)(now - t0));
        idx++, phase = 1;
    }
}

void tour_init(void) {
    const char *list = cfg_get("XC3_TOUR");
    if (!list || !*list || !strcmp(list, "0") || !rt_patch_enabled(rt_patch_set("tick"))) return;
    FILE *f = fopen(list, "r");
    if (!f) {
        rt_log("tour: cannot open %s", list);
        return;
    }
    while (n < TOUR_MAX && fscanf(f, "%u %u %x", &ids[n], &maps[n], &hashes[n]) == 3) n++;
    fclose(f);
    if (!n) {
        rt_log("tour: %s has no lines", list);
        return;
    }
    uint64_t from = env_u("XC3_TOUR_FROM", 0);
    uint64_t count = cfg_get("XC3_TOUR_COUNT") ? env_u("XC3_TOUR_COUNT", n) : n;
    if (from >= n || !count) {
        rt_log("tour: empty range from %llu count %llu (%u destinations)", (unsigned long long)from,
               (unsigned long long)count, n);
        n = 0;
        return;
    }
    idx = (uint32_t)from;
    end_idx = from + count > n ? n : (uint32_t)(from + count);
    wait_ns = env_u("XC3_TOUR_WAIT", 25) * 1000000000ull;
    start_ns = env_u("XC3_TOUR_START", 60) * 1000000000ull;
    const char *o = cfg_get("XC3_TOUR_OUT");
    snprintf(out_dir, sizeof out_dir, "%s", o && *o ? o : "tour");
    plat_file_mkdir_p(out_dir);
    t0 = plat_now_ns();
    rt_log("tour: %u destinations from %s, lines %u..%u, captures in %s", n, list, idx, end_idx - 1, out_dir);
}
