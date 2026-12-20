// Code patch sets (recomp/patches.py, gen.py --patches). The generator lifts both the original and the replacement
// instructions of every patched site, and rt_patch_on[set] picks one when the site runs, so a set is switched at start
// without touching code, and also while the game runs (rt_patch_switch: the frame-limit setting of the menu). The sets,
// their environment switches and defaults, and the patch page come from the generated patches.h; without it (C
// generated without --patches) there are no sets and every site runs the original.
//
// The patch page is the first 4 KiB page after main's image, inside the module window memory.c reserved: replacement
// code reaches it with one adrp, as MacNativeGames' data page after main (games/totk/runtime/game_patches.c).
// Offset map:
//   0x000..0x00b  frame_rate.c: 30 Hz menu step ratio (f32), real-time step (f32), frame rate (i32)
//   0x00c..0x00f  effects: elapsed 30 Hz frames from the simulation clock
//   0x050..0x06b  resolution.c: resbuf sizes (+0x50), scene scale (+0x58), UI canvas (+0x60), UI fit inv (+0x68)
//   0x070..0x07f  frame_rate.c: frame-step object ptr (+0x70), event-player ptr (+0x78)
//   0x7a0..0x7ab  world.c: push_hook dir (12 B)
//   0x7c0..0x7ef  mp_game.c / mp_sync.c: scratch args (+0x7c0, 32 B), entity out (+0x7e0, 16 B)
//   0x7f8..0x7ff  world.c: world_state world pointer (+0x7f8, 8 B)
//   0x800..0x97f  tour.c: Skip Travel request (+0x800, 0x180 B)
//   0xed0, 0xed8, 0xef8  follower damage, Arts palette, Named Grave confirmation
//   0xf08  mp_game.c: model swap ends the motion states first
//   0xf18  mp_combat.c: battle state change, refused for a palette entry outside the Arts table
//   0xda0  mp_combat.c: a game over started outside the battle's defeat check (a field area, a battle's script), said
//   0xd98, 0xd90  mp_combat.c: a game-over jump's request and the states it goes to, said
//   0xd88, 0xd80  mp_combat.c: a game over's way (game-over handler or the story checkpoint's reload), said
//   0xda8  mp_combat.c: an action event's palette entry, replaced when the Arts table does not hold it
//   0xf28, 0xe28  mp_combat.c: the battle's defeat check and the story battle's retry point, in a party
//   0xdc8, 0xdc0  mp_combat.c: a field's healing tick on a battle actor, decided on the caster's game, and the
//                 battle tutorial's "inside the healing circle" bit
//   0xdb0  mp_combat.c: a Chain Attack fighter is added only while the seven rows have room
//   0xdb8  mp_sync.c: the accessory screen refused an equip (the equip lesson in a party)
//   0xf00..0xf50  host hook addresses: world_tick (+0xf00), orbs (+0xf10), modfiles (+0xf20),
//                 save begin/end (+0xf30/+0xf38), push (+0xf48), hit (+0xf50)
//   0xfe0, 0xff0  ov_zstd.c: host zstd hooks (HOST_USING_DDICT, HOST_MULTIFRAME)
//   0xfe8  mp_combat.c: an Interlink step's control switch, only for this game's own pair (mp_link_switch)
// Probe modes never call rt_patches_init: every set stays off.
#include "cfg.h"
#include "platform/platform.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"

#if __has_include("patches.h")
#include "patches.h"
#endif
#ifndef RT_PATCH_COUNT
#define RT_PATCH_COUNT 0
#endif

uint8_t rt_patch_on[RT_PATCH_COUNT > 0 ? RT_PATCH_COUNT : 1];   // read by the generated C at every patched site

#if RT_PATCH_COUNT
static const struct { const char *name, *env; int on; } sets[] = {
#define X(i, n, e, d) {#n, e, d},
    RT_PATCH_SETS(X)
#undef X
};
static void *page;
#endif

void rt_patches_init(void) {
#if RT_PATCH_COUNT
    if (!plat_mem_commit(RT_PATCH_PAGE, 0x1000))
        rt_fatal("patches: cannot commit the patch page at %#llx", RT_PATCH_PAGE);
    page = (void *)(uintptr_t)RT_PATCH_PAGE;
    char list[512];
    size_t n = 0;
    list[0] = 0;
    for (int i = 0; i < RT_PATCH_COUNT; i++) {
        const char *e = cfg_get(sets[i].env);
        // a set with a row in the settings table takes its default from there; the generated default serves the rest
        rt_patch_on[i] = (uint8_t)(cfg_meta(sets[i].env) ? cfg_bool(sets[i].env) : e && *e ? strcmp(e, "0") != 0 : sets[i].on);
        n += (size_t)snprintf(list + n, sizeof list - n, "%s%s %s", i ? ", " : "", sets[i].name,
                              rt_patch_on[i] ? "on" : "off");
        if (n >= sizeof list) n = sizeof list - 1;
    }
    rt_log("patches: %s (page %#llx)", list, RT_PATCH_PAGE);
#endif
}

int rt_patch_set(const char *name) {
#if RT_PATCH_COUNT
    for (int i = 0; i < RT_PATCH_COUNT; i++)
        if (!strcmp(sets[i].name, name)) return i;
#endif
    (void)name;
    return -1;
}

int rt_patch_enabled(int set) { return set >= 0 && set < RT_PATCH_COUNT && rt_patch_on[set]; }

void rt_patch_disable(int set) {
    if (set >= 0 && set < RT_PATCH_COUNT) rt_patch_on[set] = 0;
}

void rt_patch_switch(int set, int on) {
    if (set >= 0 && set < RT_PATCH_COUNT) __atomic_store_n(&rt_patch_on[set], (uint8_t)(on != 0), __ATOMIC_RELAXED);
}

void *rt_patch_page(void) {
#if RT_PATCH_COUNT
    return page;
#else
    return NULL;
#endif
}
