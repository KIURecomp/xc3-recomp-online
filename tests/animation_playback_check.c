// Exercise remote field playback through XC3's MotionComponent interface.
#include <assert.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "layout.h"
#include "mp_game.h"

static uint8_t page[4096], component[0x60], controller[0xb0], layer[0xa0], track[0x48], asset[0x28], fsm[16], params[16];
static uint64_t behavior, methods[34], driver_methods[3], layer_ptr = (uintptr_t)layer, now_ns;
static uint32_t state;
static float phase, duration = 2.0f;
static int plays, seeks, releases, missing, looping = 1;

static void set_ptr(void* at, void* target) { memcpy(at, &target, sizeof target); }
static float read_float(const void* at) { float f; memcpy(&f, at, sizeof f); return f; }
static void set_float(void* at, float f) { memcpy(at, &f, sizeof f); }
void* rt_patch_page(void) { return page; }
uint64_t plat_now_ns(void) { return now_ns; }
int plat_mem_read(uint64_t at, void* out, size_t n) {
    if (!at) return 0;
    memcpy(out, (const void*)(uintptr_t)at, n);
    return 1;
}
uint64_t world_rd64(uint64_t at) {
    if (at == MOD_MAIN_BASE + MOTION_TYPE || at == MOD_MAIN_BASE + TRANSFORM_TYPE) return at;
    uint64_t v = 0;
    plat_mem_read(at, &v, sizeof v);
    return v;
}
uint64_t rt_call(Cpu* c, uint64_t fn, int count, ...) {
    va_list args;
    va_start(args, count);
    uint64_t first = va_arg(args, uint64_t);
    uint64_t second = count > 1 ? va_arg(args, uint64_t) : 0;
    va_end(args);
    if (fn == MOD_MAIN_BASE + FN_ENTITY) { set_ptr((void*)(uintptr_t)first, &behavior); return 0; }
    if (fn == MOD_MAIN_BASE + FN_COMPONENT) return second == MOD_MAIN_BASE + MOTION_TYPE ? (uintptr_t)component : (uintptr_t)&behavior;
    if (fn == methods[33]) { assert(second == 2); return (uintptr_t)fsm; }
    assert(first == (uintptr_t)component);
    if (fn == MOD_MAIN_BASE + FN_MOT_HASH) return state;
    if (fn == MOD_MAIN_BASE + FN_MOT_END) set_float(&c->v[0], duration);
    else if (fn == MOD_MAIN_BASE + FN_MOT_LOOP) return looping;
    else if (fn == MOD_MAIN_BASE + FN_MOT_TIME) set_float(&c->v[0], phase);
    else if (fn == MOD_MAIN_BASE + FN_MOT_PLAY) {
        plays++;
        if (missing) return 0;
        memcpy(&state, (void*)(uintptr_t)(second + 0x10), 4);
        phase = read_float((void*)(uintptr_t)(second + 0x28));
        return 1;
    }
    else if (fn == MOD_MAIN_BASE + FN_MOT_SEEK) { seeks++; phase = read_float(&c->v[0]); }
    else if (fn == MOD_MAIN_BASE + FN_MOT_RATE) {
        set_float(layer + 0x90, read_float(&c->v[0]));
        set_float(track + 0x44, read_float(&c->v[0]));
    }
    else if (fn == MOD_MAIN_BASE + FN_MOT_PARAM_SET) { params[13] |= 8; set_float(params + 8, read_float(&c->v[0])); }
    else if (fn == MOD_MAIN_BASE + FN_MOT_PARAM_CLR) { releases++; params[13] &= ~8; }
    else assert(0);
    return 0;
}

static void Apply(Cpu* cpu, MpAnimation* animation, uint32_t hash, unsigned ms, uint16_t time_q, uint32_t span, float offset_ms) {
    now_ns = (uint64_t)ms * 1000000;
    MpSmooth motion = {.clip = hash, .sample_ms = ms, .span_ms = span, .received_ns = now_ns, .offset_ms = offset_ms};
    mp_anim_apply(cpu, 1, 1, hash, time_q, 200, -1, &motion, animation);
}

int main(void) {
    Cpu cpu = {0};
    MpAnimation a = {.drawn = -1};
    set_ptr(component + 0x58, controller);
    set_ptr(controller + 0x60, params);
    set_ptr(controller + 0xa0, &layer_ptr);
    set_ptr(controller + 0xa8, &layer_ptr + 1);
    set_ptr(layer + 0x10, track);
    set_ptr(track + 0x28, asset);
    set_ptr(&behavior, methods);
    methods[33] = 1;
    set_ptr(fsm, driver_methods);
    driver_methods[2] = MOD_MAIN_BASE + 0xb4e8a0;
    fsm[8] = 1;
    set_float(layer + 0x90, 1.0f);
    set_float(track + 0x44, 1.0f);
    Apply(&cpu, &a, 10, 100, 75, 0, 0);
    assert(plays == 1 && !seeks && phase == 1.25f && !fsm[8] && (params[13] & 8));
    Apply(&cpu, &a, 10, 200, 81, 100, -25);
    assert(!seeks && read_float(layer + 0x90) > 1.0f && read_float(layer + 0x90) <= 1.10f);
    phase = 0.5f;
    Apply(&cpu, &a, 10, 300, 87, 100, 0);
    assert(seeks == 1 && fabsf(phase - 1.45f) < 0.0001f);
    phase = 1.98333f;
    Apply(&cpu, &a, 10, 900, 119, 0, 0);
    Apply(&cpu, &a, 10, 933, 1, 33, -16);
    assert(plays == 1 && seeks == 1);
    phase = 1.0f;
    Apply(&cpu, &a, 10, 1933, 60, 0, 0);
    Apply(&cpu, &a, 10, 1950, 0, 17, 0);
    assert(seeks == 2 && plays == 1 && phase == 0.0f);
    mp_anim_release(&cpu, 1, 1, &a);
    assert(fsm[8] && !(params[13] & 8) && releases == 1 && read_float(layer + 0x90) == 1.0f);
    // The game already owns this override and disabled the FSM for its own reasons.
    params[13] = 8;
    set_float(params + 8, 7.0f);
    fsm[8] = 0;
    missing = 1;
    Apply(&cpu, &a, 20, 2000, 20, 0, 0);
    Apply(&cpu, &a, 20, 2060, 23, 60, 0);
    assert(plays == 2 && a.failed && !fsm[8] && read_float(params + 8) == 7.0f);
    missing = 0;
    Apply(&cpu, &a, 20, 2260, 31, 200, 0);
    assert(plays == 3 && !a.failed && state == 20);
    mp_anim_release(&cpu, 1, 1, &a);
    assert(!fsm[8] && (params[13] & 8) && releases == 1 && read_float(params + 8) == 7.0f);
    params[13] = 0;
    fsm[8] = 1;
    Apply(&cpu, &a, 20, 2400, 32, 0, 0);
    set_float(params + 8, 9.0f);   // A scripted override replaces the remote speed during playback.
    mp_anim_release(&cpu, 1, 1, &a);
    assert(fsm[8] && (params[13] & 8) && releases == 1 && read_float(params + 8) == 9.0f);

    MpSmooth motion = {.clip = state, .received_ns = now_ns};
    int prior_seeks = seeks, prior_plays = plays;
    phase = 0.5f;
    mp_anim_follow_combat(&cpu, 1, 1, state, 48, MP_ANIM_ART, &motion, &a);
    assert(a.native_mode && read_float(layer + 0x90) == 1.10f && fsm[8] && read_float(params + 8) == 9.0f);
    phase = 1.0f;
    mp_anim_follow_combat(&cpu, 1, 1, state, 48, MP_ANIM_ART, &motion, &a);
    assert(read_float(layer + 0x90) == 1.0f && phase == 1.0f);
    phase = 0.1f;
    mp_anim_follow_combat(&cpu, 1, 1, state, 48, MP_ANIM_ART, &motion, &a);
    now_ns += 200000000;
    mp_anim_follow_combat(&cpu, 1, 1, state, 48, MP_ANIM_ART, &motion, &a);
    assert(!a.controller && read_float(layer + 0x90) == 1.0f && seeks == prior_seeks && plays == prior_plays);
    params[13] = 0;
    Apply(&cpu, &a, state, 2850, 6, 0, 0);
    assert(!fsm[8]);
    motion.clip = state + 1;
    motion.received_ns = now_ns;
    mp_anim_follow_combat(&cpu, 1, 1, motion.clip, 48, 200, &motion, &a);
    assert(fsm[8] && (params[13] & 8) && a.native_mode && phase == 0.1f && seeks == prior_seeks && plays == prior_plays);
    mp_anim_release(&cpu, 1, 1, &a);
    assert(fsm[8] && !(params[13] & 8));
    Apply(&cpu, &a, state, 3000, 6, 0, 0);
    for (int index = 1; index <= 5; index++) {
        phase = 0.1f + index * 0.2f;
        Apply(&cpu, &a, state, 3000 + index * 100, 6 + index * 12, 100, 0);
    }
    assert(fabsf(read_float(layer + 0x90) - 2.0f) < 0.001f);
    mp_anim_release(&cpu, 1, 1, &a);
    assert(read_float(layer + 0x90) == 1.0f);
    puts("animation playback checks passed");
}
