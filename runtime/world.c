// The game world as the runtime sees it, and the hook that runs runtime code in step with it.
//
// The world tick (main+0xf3c0) runs once a frame on the main thread; the set tick (recomp/patches-upd.txt) calls
// world_tick from it with the tick's object in x0, and world_tick runs the map-jump tour (tour.c) and the multiplayer
// game side (mp_game.c). main+0xe8a178(&world), world = that object + 0x208, returns the world's state block: +0xea
// non-zero on the title and during a load, the word at +0xe8 has its low bits 3 once the world is there. The word at
// main+0x1ba71fc is 0 from the first load until the world is on screen. A story event runs while the play report's
// object (*[main+0x1b4e688], read in main+0x326348) holds its id at +0x1e0. From Lucky7 (lucky7-xc3) runtime/hle/xc2.c
// xc3_world_shown @ 8b596bc (MIT, Copyright (c) 2026 Peiikai, Copyright (c) 2026 XCDE Recomp contributors).
#include <math.h>
#include <string.h>

#include "dispatch.h"
#include "host.h"
#include "input.h"
#include "layout.h"
#include "mp_game.h"
#include "platform/platform.h"
#include "ui_mouse.h"
#include "world.h"

#define PUSH_DIR 0x7a0          // patch page: direction vector written by push_hook (12 bytes)
#define DEFER_ENTITY_HOOK 0xde8
#define CHAIN_RESULT_HOOK 0xe78
#define CHAIN_ORDER_SELECTED_HOOK 0xe70
#define CHAIN_RATING_HOOK 0xe68
#define CHAIN_RATIO_HOOK 0xe60
#define CHAIN_REACTIVATION_HOOK 0xe48
#define CHAIN_PAIR_CLOSE_HOOK 0xe30
#define CHAIN_PAIR_TARGET_HOOK 0xe20
#define CHAIN_PAIR_AVAILABLE_HOOK 0xe18
#define CHAIN_PAIR_ORDER_HOOK 0xe10
#define CHAIN_PAIR_EXIT_HOOK 0xe08
#define CHAIN_TP_HOOK 0xe80
#define CHAIN_GRADE_HOOK 0xe00
#define CHAIN_ORDER_TP_HOOK 0xe58
#define CHAIN_ART_TP_HOOK 0xe50
#define CHAIN_DAMAGE_HOOK 0xe88
#define CHAIN_SCORE_HOOK 0xea0
#define CHAIN_FINISHER_HOOK 0xe40
#define CHAIN_ART_PICK_HOOK 0xe38
#define CHAIN_TIMER_HOOK 0xea8
#define CHAIN_CHECK_HOOK 0xeb0
#define CHAIN_HEIGHT_HOOK 0xeb8
#define CHAIN_ORDERS_HOOK 0xe90
#define CHAIN_INTRO_HOOK 0xe98
#define CHAIN_ADD_HOOK 0xdb0
#define MOTION_READY_HOOK 0xec0
#define COSTUME_MODEL_HOOK 0xf40
#define PUSH_HOOK 0xf48         // and of push_hook (@call:f48)
#define HIT_HOOK 0xf50          // and of hit_hook (@call:f50)
#define REWARD_BEGIN_HOOK 0xf58 // non-holder EXP/CP swap-around (@call:f58 and f60)
#define REWARD_END_HOOK 0xf60
#define HERO_LOCK_HOOK 0xf68    // IsHeroSwapLocked (@call:f68)
#define DROP_ITEM_HOOK 0xf70    // DropItem::pickup (@call:f70)
#define DROP_GOLD_HOOK 0xf78    // Gold orb pickup (@call:f78)
#define DROP_INFO_HOOK 0xf80    // direct ITM_Info drop (@call:f80)
#define ETHER_BASE_HOOK 0xf88   // Base Ether Cylinder (@call:f88)
#define ETHER_FR_HOOK 0xf90     // FR Ether Cylinder (@call:f90)
#define DROP_QUEUE_HOOK 0xdf0
#define DROP_SPAWN_HOOK 0xdf8
#define DROP_BURST_HOOK 0xf98   // enemy-kill & burst drop spawner (@call:f98)
#define DECIDE_ACT_HOOK 0xfa0   // BattleActor::decideAction (@call:fa0)
#define COMMIT_ACT_HOOK 0xdd8
#define LIST_UPD_HOOK   0xfa8   // MenuListBase::update (@call:fa8)
#define SOUND_BONE_HOOK 0xfb0   // SoundComponent::registerBoneSound (@call:fb0)
#define MAP_CAM_HOOK    0xfb8   // MapCameraController::update (@call:fb8)
#define SORT_UPD_HOOK   0xfc0   // MenuCommonSortController::update (@call:fc0)
#define GUIDE_UPD_HOOK  0xfc8   // MenuKeyGuide::update (@call:fc8)
#define ARTS_HUD_HOOK   0xed8
#define CHAIN_HUD_HOOK  0xec8
#define CAM1_MOUSE_HOOK 0xfd0   // Cam1::handleInput field/battle camera (@call:fd0)
#define CAM2_MOUSE_HOOK 0xfd8   // Cam2::handleInput ship camera (@call:fd8)
#define CRAFT_FIND_HOOK 0xee0   // ItemBox::findCrafted (@call:ee0)
#define STATUS_ADD_HOOK 0xee8   // onStatusAdded (@call:ee8)
#define ADD_AGGRO_HOOK  0xef0   // HitManager::addAggro (@call:ef0)
#define FN_HIT 0x1d6398ull
#define FN_MAP_CAM_UPD 0x60d9e8ull
#define FN_CAM1_INPUT  0x24ca5cull
#define FN_CAM2_INPUT  0x254b14ull
#define FN_CAM_INV_X   0x2de8fcull
#define FN_CAM_INV_Y   0x2de87cull
#define FN_GAME_DATA   0x2fa238ull
#define FN_STATUS_ADD  0x1c5514ull
#define FN_ADD_AGGRO   0x20d9b8ull
#define FN_SC_TRIGGER  0x57a53cull    // trigger ZL shortcut / direct menu open (world, hash_u32)
#define FN_SC_FIELD_OK 0xd1e0fcull    // field shortcut safety guard (world, 1, 0, 1) -> bool
#define FN_SC_UNLOCKED 0x5a7020ull    // shortcut story unlock check (&world, row_id) -> bool
#define FN_SC_ALLOWED  0x5a727cull    // shortcut context availability check (&world, row_id) -> bool
#define SC_WORLD_SCR   0xcf0u         // 8B patch-page scratch for &world pointer arg
#define FN_ADD_FR_CYL_W 0x60a53cull
#define FN_DROP_BURST_W 0xbd8640ull
#define FN_DECIDE_ACT_W 0x1bcfdcull
#define SAVE_HOOK 0xf30         // and of save_hook (@call:f30 and f38)
#define TICK_HOOK 0xf00         // patch page offset of world_tick (patches-upd.txt, @call:f00)
#define TUTORIAL_ACTION_HOOK 0xde0
#define CAMERA_INDEX 0x1b48fc8ull
#define WORLD_SHOWN 0x1ba71fcull
#define PLAY_REPORT 0x1b4e688ull

static _Thread_local uint32_t sDropBurstMap;

static void costume_model_hook(Cpu *c) {
    const char *name = (const char *)(uintptr_t)c->x[0];
    if (name && !*name) {
        c->x[0] = 0;
    }
}

static void defer_entity_hook(Cpu *c) {
    uint32_t *ids = (uint32_t *)(uintptr_t)(c->x[19] + 0x4a0);
    uint64_t *count = (uint64_t *)(uintptr_t)(c->x[19] + 0x6a0);
    uint32_t id = (uint32_t)c->x[26];
    if (*count >= 128) return;
    for (uint64_t index = 0; index < *count; index++) {
        if (ids[index] == id) return;
    }
    ids[(*count)++] = id;
}

uint64_t world_rd64(uint64_t a) {
    uint64_t v = 0;
    return a && plat_mem_read(a, &v, 8) ? v : 0;
}

const uint8_t *world_state(Cpu *c, uint64_t self) {
    (void)c;
    // Matches main+0xe8a178(&world) safely (returns NULL before the world manager exists on title/boot).
    uint64_t w = world_rd64(self + 0x208);
    uint64_t mgr = w ? world_rd64(w + 0x678) : 0;
    return mgr ? (const uint8_t *)(uintptr_t)(mgr + 0xa8) : NULL;
}

uint32_t world_event(void) {
    uint64_t rep = world_rd64(world_rd64(MOD_MAIN_BASE + PLAY_REPORT));
    uint32_t id = 0;
    return rep && plat_mem_read(rep + 0x1e0, &id, 4) ? id : 0;
}

// The event one of the event system's players is on: a player that runs a chain of events holds one player per event
// and the key of the current one (main+0x3ea5fc).
static uint64_t event_current(uint64_t player) {
    uint64_t root = player;
    for (int up = 0; up < 8; up++) {
        uint64_t parent = world_rd64(root + 0x2e8);
        if (!parent) break;
        root = parent;
    }
    uint64_t count = world_rd64(root + 0x3f0), key = world_rd64(root + 0x3f8);
    for (uint64_t index = 0; index < count && index < 32; index++) {
        uint64_t child = world_rd64(root + 0x2f0 + index * 8);
        if (child && world_rd64(child + 0x10) == key) return child;
    }
    return root;
}

// The queued event a player plays (main+0x3bc4e0 finds it the same way): the player's own pointer when the event has
// clips, else the live entry of the queue (SYS_EVENTS + 0xb48, entries from +0x58 to +0x60) with the player's key.
static uint64_t event_item(uint64_t events, uint64_t player) {
    uint8_t own = 0, dead = 0;
    if (plat_mem_read(player + 0xd0, &own, 1) && own) return world_rd64(player + 0xc8);
    uint64_t key = world_rd64(player + 0x10), at = world_rd64(events + 0xb48 + 0x58), end = world_rd64(events + 0xb48 + 0x60);
    for (int index = 0; at && at < end && index < 64; index++, at += 8) {
        uint64_t item = world_rd64(at), data = item ? world_rd64(item + 0x10) : 0;
        if (data && world_rd64(data + 0x220) == key && plat_mem_read(item + 0x1a, &dead, 1) && !dead) return item;
    }
    return 0;
}

// The event system's players (main+0x3a4568: SYS_EVENTS + 0xbc0 holds up to 32 holders from +0x10, counted at +0x110,
// and their players from +0x118, counted at +0x218). main+0x331240 queues an event and gives it a holder and a
// player at once; the holder's loop (main+0x33533c) loads the event, then waits in main+0x336f38 for as long as the
// queued event's standby byte (+0x18, set by main+0x34e414) is set, and only then takes the camera and the
// characters and sets its started byte (+0x145, main+0x335770). An event on standby is loaded ahead of its trigger,
// which can be minutes away: the field is still the player's. main+0x3eda44 clears the byte to start the event, and
// main+0x33b14c removes the holder and the player (main+0x33acc4) once the loop has finished.
int world_event_players(uint64_t self, WorldEventPlayer *out, int max) {
    uint64_t events = mp_game_system(self, SYS_EVENTS), list = events ? events + 0xbc0 : 0;
    uint64_t count = list ? world_rd64(list + 0x218) : 0, holders = list ? world_rd64(list + 0x110) : 0;
    int n = 0;
    for (uint64_t index = 0; index < count && index < 32 && n < max; index++) {
        uint64_t top = world_rd64(list + 0x118 + index * 8), player = top ? event_current(top) : 0;
        if (!player) continue;
        WorldEventPlayer *p = &out[n++];
        memset(p, 0, sizeof *p);
        uint64_t item = event_item(events, player);
        if (!plat_mem_read(player + 0x18, p->name, sizeof p->name - 1)) p->name[0] = 0;
        for (char *ch = p->name; *ch; ch++)
            if (*ch < 0x20 || *ch > 0x7e) *ch = '?';
        plat_mem_read(player + 0x198, &p->kind, 4);
        plat_mem_read(top + 0x241, &p->primary, 1);
        if (item) plat_mem_read(item + 0x18, &p->standby, 1);
        for (uint64_t h = 0; h < holders && h < 32; h++) {
            uint64_t holder = world_rd64(list + 0x10 + h * 8);
            if (holder && world_rd64(holder + 0x100) == top) plat_mem_read(holder + 0x145, &p->started, 1);
        }
    }
    return n;
}

int world_staged(uint64_t self, const uint8_t *state) {
    // The opening clears its play report before it releases field controls (main+0xd4c974).
    uint8_t fixed = 0;
    if ((state && (state[0xe9] & 1)) || world_event() || (plat_mem_read(self + 0x1fc, &fixed, 1) && (fixed & 4))) return 1;
    // Event players also run without a report or a fixed camera. One on standby stages nothing yet.
    WorldEventPlayer players[WORLD_EVENT_PLAYERS];
    int count = world_event_players(self, players, WORLD_EVENT_PLAYERS);
    for (int index = 0; index < count; index++)
        if (!players[index].standby) return 1;
    // An interactive lesson can restrict controls while XC3 and its shared battle are still running.
    uint64_t tutorial = world_paused(state) ? mp_game_system(self, SYS_TUTORIAL) : 0;
    return tutorial && world_rd64(tutorial + 0x38);
}

// main+0x2433a8 locates the field camera. Its matrix rows are right, up, backward and position.
int world_camera_xz(uint64_t self, float right[2], float fwd[2]) {
    uint64_t idx_p = world_rd64(MOD_MAIN_BASE + CAMERA_INDEX);
    uint32_t idx = ~0u;
    if (!idx_p || !plat_mem_read(idx_p, &idx, 4) || idx == ~0u) return 0;
    uint64_t tbl = world_rd64(self + 0x238);
    uint64_t comp = tbl ? world_rd64(tbl + idx * 8ull) : 0;
    uint64_t views = comp ? world_rd64(comp + 0xe0) : 0;
    uint64_t cam = views ? world_rd64(views + 0x80) : 0;
    float m[16];
    if (!cam || !plat_mem_read(cam + 0x30, m, sizeof m)) return 0;
    float rx = m[0], rz = m[2], rl = hypotf(rx, rz);
    float fx = -m[8], fz = -m[10], fl = hypotf(fx, fz);
    if (rl < 1e-4f || fl < 1e-4f) return 0;
    right[0] = rx / rl, right[1] = rz / rl;
    fwd[0] = fx / fl, fwd[1] = fz / fl;
    return 1;
}

int world_shown(void) {
    uint32_t shown;
    return plat_mem_read(MOD_MAIN_BASE + WORLD_SHOWN, &shown, sizeof shown) && shown;
}

int world_loaded(const uint8_t *st) {
    uint32_t word = 0;
    if (st) memcpy(&word, st + 0xe8, 4);
    return st && !(st[0xea] & 0x05) && (word & 3) == 3;
}

int world_paused(const uint8_t *st) {
    uint32_t word = 0;
    if (st) memcpy(&word, st + 0xe8, 4);
    return st && (word & 0x02422000u) != 0;
}

int world_fr(const uint8_t *st) { return st && (st[0xeb] & 1) != 0; }

static void world_mmo_shortcuts(Cpu *c, uint64_t self, const uint8_t *state, int field) {
    int sc_row = 0, party_slot = -1, party_cycle = 0;
    input_mmo_world_actions(&sc_row, &party_slot, &party_cycle);
    if (!field || (!sc_row && party_slot < 0 && !party_cycle) || (state[0xe5] & 0x40) || world_staged(self, state)) return;
    if (party_slot >= 0 || party_cycle != 0)
        mp_game_mmo_switch_party(c, self, party_slot, party_cycle);
    if (sc_row <= 0) return;

    // MNU_ShortCut row_id -> hash table (verified from /bdat/mnu.bdat & main+0x57a5ec).
    static const struct { int row; uint32_t hash; } sc_tbl[] = {
        {1, 0x0c6ccaa6u},    // Characters
        {5, 0xa15348eeu},    // Quests
        {6, 0x91b22efeu},    // Items
        {10, 0x30a4f4d8u},   // Area Map
        {11, 0x224f4f87u},   // Save
        {13, 0xcbf6ae21u},   // Tips
        {14, 0xeb257142u},   // Training Drills
        {17, 0xc1400c90u},   // Options
        {18, 0x4f78dfbeu},   // Show Quest Route (Nav toggle)
    };
    uint32_t hash = 0;
    for (size_t i = 0; i < sizeof sc_tbl / sizeof *sc_tbl; i++) {
        if (sc_tbl[i].row == sc_row) { hash = sc_tbl[i].hash; break; }
    }
    if (!hash) return;
    uint64_t world = self + 0x208;
    if (sc_row == 18) {
        rt_call(c, MOD_MAIN_BASE + FN_SC_TRIGGER, 2, world, (uint64_t)hash);
        return;
    }
    if (!(rt_call(c, MOD_MAIN_BASE + FN_SC_FIELD_OK, 4, world, (uint64_t)1, (uint64_t)0, (uint64_t)1) & 1)) return;
    uint8_t *arg = (uint8_t *)rt_patch_page() + SC_WORLD_SCR;
    uint64_t wptr = (uint64_t)(uintptr_t)arg;
    memcpy(arg, &world, 8);
    if (!(rt_call(c, MOD_MAIN_BASE + FN_SC_UNLOCKED, 2, wptr, (uint64_t)sc_row) & 1)) return;
    if (!(rt_call(c, MOD_MAIN_BASE + FN_SC_ALLOWED, 2, wptr, (uint64_t)sc_row) & 1)) return;
    rt_call(c, MOD_MAIN_BASE + FN_SC_TRIGGER, 2, world, (uint64_t)hash);
}

static void world_tick(Cpu *c) {
    uint64_t self = c->x[0];
    tour_tick(c, self);
    mp_game_tick(c, self);
    const uint8_t *st = world_state(c, self);
    int loaded = world_loaded(st);
    int paused = loaded && world_paused(st);
    mp_foes_hud_tick(c, self, st);
    float right[2], forward[2];
    if (loaded && !paused && input_mmo_active() && world_camera_xz(self, right, forward)) {
        input_camera_heading(atan2f(forward[0], -forward[1]));
    }
    world_mmo_shortcuts(c, self, st, loaded && !paused);
    ui_mouse_tick(c, self, loaded, paused);
}

// main+0x2fe510 writes the save from the game data. The set tick calls these as it starts and returns.
static void save_begin_hook(Cpu *c) {
    (void)c;
    mp_game_save(1);
}

static void save_end_hook(Cpu *c) {
    (void)c;
    mp_game_save(0);
}

// The game pushes a character (main+0xb018a0: transform component at x0, direction at x1, speed in v0).
// main+0xb018b4 ran `ldp w11, w10, [x1]` before @call:f48, so redirect x1 to the patch page and refresh w11/w10/v0.
static void push_hook(Cpu *c) {
    const float *dir = mp_game_lead(c->x[0]);
    if (!dir) return;
    uint8_t *dst = (uint8_t *)rt_patch_page() + PUSH_DIR;
    memcpy(dst, dir, 12);
    c->x[1] = (uint64_t)(uintptr_t)dst;
    uint32_t w11 = 0, w10 = 0;
    memcpy(&w11, dir, 4);
    memcpy(&w10, dir + 1, 4);
    c->x[11] = w11;
    c->x[10] = w10;
    float spd = (dir[0] != 0.0f || dir[1] != 0.0f || dir[2] != 0.0f) ? 1.0f : 0.0f;
    c->v[0] = 0;
    memcpy(&c->v[0], &spd, 4);
}

// In place of the game's call of main+0x1d6398, which applies a hit (target actor x0, Hit* x1, HitResult* x2)
// and returns whether it applied: drops filtered multiplayer hits and records verified damage/heals/revives/reactions.
static void hit_hook(Cpu *c) {
    uint64_t target = c->x[0], hit = c->x[1], res = c->x[2];
    if (mp_game_hit(target, hit)) {
        c->x[0] = 0;
        return;
    }
    uint64_t applied = rt_call(c, MOD_MAIN_BASE + FN_HIT, 3, target, hit, res);
    if (applied & 1) mp_game_hit_after(c, target, hit, res);
    c->x[0] = applied;
}

static void reward_begin_hook(Cpu *c) {
    (void)c;
    mp_game_reward(1);
}

static void reward_end_hook(Cpu *c) {
    (void)c;
    mp_game_reward(0);
}

// IsHeroSwapLocked (main+0x310c00) right after it read the story's lock bit: 1 on a game where another member holds
// the Hero slot. The game's Hero availability check main+0x639374 calls it (returning to main+0x6393d8) with the Hero
// it asks about in x22, after it found that Hero unlocked; for the Hero in this game's party the lock stands only as
// mp_game_hero_locked_for says (mp.h, mp_hero_lock_holds). The hook's own frame pointer is IsHeroSwapLocked's, whose
// saved return address names its caller.
#define HERO_AVAILABLE_RET 0x6393d8ull
static void hero_lock_hook(Cpu *c) {
    if (!mp_game_hero_locked()) return;
    uint64_t ret = 0;
    if (c->x[29] && !(c->x[29] & 7)) plat_mem_read(c->x[29] + 8, &ret, 8);
    if (ret == MOD_MAIN_BASE + HERO_AVAILABLE_RET && !mp_game_hero_locked_for((int)(uint32_t)c->x[22])) return;
    c->x[0] = 1;
}

// The game's own item grant at a hooked call, told to the party when `tell`. shared: the item may come from a party
// orb (object, or the orb being created when 0), whose pickup the relay decides instead.
static void item_hook(Cpu *c, int shared, uint64_t object, int tell) {
    uint16_t id = (uint16_t)c->x[1], cnt = (uint16_t)c->x[2];
    if (shared && mp_loot_pick(object, cnt)) {
        c->x[0] = 1;
        return;
    }
    uint64_t res = rt_call(c, MOD_MAIN_BASE + FN_ADD_ITEM, 5, c->x[0], c->x[1], c->x[2], c->x[3], c->x[4]);
    if (tell && res && cnt) mp_game_item_picked(0, id, cnt);
    c->x[0] = res;
}

static void drop_item_hook(Cpu *c) { item_hook(c, 1, c->x[19], 1); }
// An Info item the game grants directly (the item grant at main+0xbd7e5c, its Info branch: a conversation heard, a
// person who tells it) is not sent as a pickup. The game counts some of them in a game flag as it grants them (the
// 4-bit flag 32 that Chapter 3's "Gather up info in Colony 30." waits for at 4), and only when the Info is new to it:
// in run cont94 each of the party's four games got every Info any of them had heard as a pickup, and the leader's
// count stood at 1 after seven conversations, while the solo player's game, hearing the same ones alone, reached 4.
// The party's Info goes from item box to item box instead, with that count (mp_sync.c, info_share). An Info orb of
// the party's loot still goes through the relay.
static void drop_info_hook(Cpu *c) { item_hook(c, 1, 0, 0); }
static void ether_base_hook(Cpu *c) { item_hook(c, 0, 0, 1); }

static void drop_gold_hook(Cpu *c) {
    uint32_t amount = (uint32_t)c->x[1];
    if (mp_loot_pick(c->x[20], amount)) return;
    rt_call(c, MOD_MAIN_BASE + FN_ADD_MONEY, 3, c->x[0], c->x[1], c->x[2]);
    if (amount) mp_game_item_picked(1, 0, amount);
}

static void ether_fr_hook(Cpu *c) {
    uint32_t cnt = (uint32_t)c->x[1];
    rt_call(c, MOD_MAIN_BASE + FN_ADD_FR_CYL_W, 2, c->x[0], c->x[1]);
    if ((int32_t)cnt > 0) mp_game_item_picked(2, 0, cnt);
}

static void drop_queue_hook(Cpu *c) {
    uint32_t handle = *(uint32_t *)(uintptr_t)(c->x[24] + 0xd0);
    c->x[0] = mp_loot_remote(handle) ? 0 : rt_call(c, MOD_MAIN_BASE + 0x20da40, 2, c->x[0], c->x[1]);
}

static void drop_burst_hook(Cpu *c) {
    uint32_t previous = sDropBurstMap;
    sDropBurstMap = mp_loot_map();
    c->x[0] = rt_call(c, MOD_MAIN_BASE + FN_DROP_BURST_W, 2, c->x[0], c->x[1]);
    sDropBurstMap = previous;
}

static void drop_spawn_hook(Cpu *c) {
    if (sDropBurstMap && mp_loot_publish((const void *)(uintptr_t)c->x[1], sDropBurstMap)) c->x[0] = 0;
    else c->x[0] = rt_call(c, MOD_MAIN_BASE + FN_LOOT_SPAWN, 2, c->x[0], c->x[1]);
}

static void decide_action_hook(Cpu *c) {
    uint64_t actor = c->x[0], context = c->x[1];
    if (!mp_game_decide_action(c, actor))
        rt_call(c, MOD_MAIN_BASE + FN_DECIDE_ACT_W, 2, actor, context);
}

// The three menu hooks run at the head of an update: the mouse code calls the game on a copy of the registers.
static void list_update_hook(Cpu *c) {
    Cpu call = *c;
    ui_mouse_list_seen(&call, c->x[0]);
}

static void map_cam_hook(Cpu *c) {
    uint64_t cam = c->x[0], dt_ctx = c->x[1], ctrl = c->x[19];
    uint32_t moved = (uint32_t)c->x[2];
    ui_mouse_map_update(c, ctrl, cam, &moved);
    rt_call(c, MOD_MAIN_BASE + FN_MAP_CAM_UPD, 3, cam, dt_ctx, (uint64_t)moved);
}

static void sort_update_hook(Cpu *c) {
    Cpu call = *c;
    ui_mouse_sort_seen(&call, c->x[19]);
}

static void guide_update_hook(Cpu *c) {
    Cpu call = *c;
    ui_mouse_guide_seen(&call, c->x[20]);
}

// Direct 1:1 mouse yaw/pitch, wheel zoom, and Shift+wheel height into XC3's Cam1 (field/battle) and Cam2 (ship)
// right after handleInput and before autoFollow, smoothing, and wall-collision raycasts.
static void cam_apply_mouse(Cpu *c, uint64_t cam, int is_ship) {
    int32_t dx = 0, dy = 0;
    float sens = 0.0f, zoom_w = 0.0f, height_w = 0.0f;
    input_mouse_cam_take(&dx, &dy, &sens);
    input_cam_wheel_take(&zoom_w, &height_w);
    int have_look = (dx || dy) && sens > 0.0f;
    int have_wheel = !is_ship && (zoom_w != 0.0f || height_w != 0.0f);
    if (!have_look && !have_wheel) return;
    // cam + 0x54c0 / 0x5378 stores fw::Document* (pointer to World*), NOT World* directly (main+0xe8a178).
    uint64_t world = world_rd64(cam + (is_ship ? 0x5378ull : 0x54c0ull));
    uint64_t app = world ? world_rd64(world) : 0;
    uint64_t mgr = app ? world_rd64(app + 0x678) : 0;
    uint8_t ws_e4 = 0;
    if (!mgr || !plat_mem_read(mgr + 0xa8 + 0xe4, &ws_e4, 1) || (ws_e4 & 0x02)) return;

    if (have_wheel) {
        uint64_t gd = rt_call(c, MOD_MAIN_BASE + FN_GAME_DATA, 1, world);
        if (zoom_w != 0.0f) {
            float dist = 0.0f, lo = 0.0f, hi = 0.0f;
            if (plat_mem_read(cam + 0x26c, &dist, 4) && plat_mem_read(cam + 0xd0, &lo, 4) &&
                plat_mem_read(cam + 0xd4, &hi, 4) && hi > lo) {
                dist -= zoom_w * 1.15f;
                if (dist < lo) dist = lo;
                if (dist > hi) dist = hi;
                memcpy((void *)(uintptr_t)(cam + 0x268), &dist, 4);
                memcpy((void *)(uintptr_t)(cam + 0x26c), &dist, 4);
                // Cam1::handleInput also saves the active camera preset's distance.
                int32_t preset = -1;
                uint8_t bank = 0;
                if (plat_mem_read(cam + 0x2a4, &preset, 4) && (uint32_t)preset < 4 && plat_mem_read(cam + 0x2ae, &bank, 1) && bank < 2) {
                    memcpy((void *)(uintptr_t)(cam + 0x54c8 + bank * 16 + preset * 4), &dist, 4);
                }
                if (gd) memcpy((void *)(uintptr_t)(gd + 0x6d4), &dist, 4);
            }
        }
        if (height_w != 0.0f) {
            float hval = 0.0f, hmin = -1.0f;
            if (plat_mem_read(cam + 0x278, &hval, 4) && plat_mem_read(cam + 0xe0, &hmin, 4)) {
                if (hmin > 0.0f) hmin = -hmin;
                hval += height_w * 0.16f;
                if (hval < hmin) hval = hmin;
                if (hval > 0.0f) hval = 0.0f;
                memcpy((void *)(uintptr_t)(cam + 0x278), &hval, 4);
                if (gd) memcpy((void *)(uintptr_t)(gd + 0x6d8), &hval, 4);
            }
        }
    }
    if (!have_look) return;
    float reset_timer = 0.0f;
    uint8_t reset_active = 0, btn_bits = 0, zl_locked = 0;
    plat_mem_read(cam + (is_ship ? 0x1d4ull : 0x294ull), &reset_timer, 4);
    plat_mem_read(cam + (is_ship ? 0x201ull : 0x2e1ull), &reset_active, 1);
    plat_mem_read(cam + (is_ship ? 0x148ull : 0x1b8ull), &btn_bits, 1);
    if (!is_ship) plat_mem_read(cam + 0x54b8 + 0x4a, &zl_locked, 1);
    if (reset_timer > 0.0f || reset_active || ((btn_bits & 0x0c) && !zl_locked)) return;

    int inv_x = (rt_call(c, MOD_MAIN_BASE + FN_CAM_INV_X, 1, world) & 0xffff) == 1;
    int inv_y = (rt_call(c, MOD_MAIN_BASE + FN_CAM_INV_Y, 1, world) & 0xffff) == 1;
    const float rad_per_cnt = 0.0030f * sens;
    const float deg2rad = 3.14159265f / 180.0f;
    const float two_pi = 6.28318530f;
    float dyaw = (float)dx * rad_per_cnt * (inv_x ? 1.0f : -1.0f);
    float dpitch = (float)dy * rad_per_cnt * (inv_y ? -1.0f : 1.0f);

    uint64_t off_yaw = is_ship ? 0x1a0ull : 0x250ull;
    uint64_t off_pitch = is_ship ? 0x1a8ull : 0x258ull;
    uint64_t off_lo = is_ship ? 0xe8ull : 0xecull;
    uint64_t off_hi = is_ship ? 0xe4ull : 0xe8ull;
    uint64_t off_man = is_ship ? 0x200ull : 0x2e0ull;

    float yaw = 0.0f, pitch = 0.0f, pitch_base = 0.0f, lo_deg = 60.0f, hi_deg = 60.0f;
    if (!plat_mem_read(cam + off_yaw, &yaw, 4) || !plat_mem_read(cam + off_pitch, &pitch, 4) ||
        !plat_mem_read(cam + off_pitch + 8, &pitch_base, 4) ||
        !plat_mem_read(cam + off_lo, &lo_deg, 4) || !plat_mem_read(cam + off_hi, &hi_deg, 4))
        return;

    if (is_ship) {
        uint8_t bounded = 0;
        if (plat_mem_read(cam + 0x12c, &bounded, 1) && bounded) {
            float y_off = 0.0f, y_lo = 0.0f, y_hi = 0.0f;
            if (plat_mem_read(cam + 0x5380, &y_off, 4) && plat_mem_read(cam + 0x130, &y_lo, 4) &&
                plat_mem_read(cam + 0x134, &y_hi, 4)) {
                float ny = y_off + dyaw;
                float lo = -y_lo * deg2rad, hi = y_hi * deg2rad;
                if (ny < lo) ny = lo;
                if (ny > hi) ny = hi;
                dyaw = ny - y_off;
                memcpy((void *)(uintptr_t)(cam + 0x5380), &ny, 4);
            }
        }
    }

    yaw += dyaw;
    while (yaw > two_pi) yaw -= two_pi;
    while (yaw < -two_pi) yaw += two_pi;

    float min_p = -lo_deg * deg2rad - pitch_base;
    float max_p = hi_deg * deg2rad - pitch_base;
    pitch += dpitch;
    if (pitch < min_p) pitch = min_p;
    if (pitch > max_p) pitch = max_p;

    uint8_t one = 1;
    memcpy((void *)(uintptr_t)(cam + off_yaw), &yaw, 4);
    memcpy((void *)(uintptr_t)(cam + off_yaw + 4), &yaw, 4);
    memcpy((void *)(uintptr_t)(cam + off_pitch), &pitch, 4);
    memcpy((void *)(uintptr_t)(cam + off_pitch + 4), &pitch, 4);
    memcpy((void *)(uintptr_t)(cam + off_man), &one, 1);

    uint64_t gd = rt_call(c, MOD_MAIN_BASE + FN_GAME_DATA, 1, world);
    if (gd) {
        uint64_t gd_off = is_ship ? 0x6f0ull : 0x6dcull;
        memcpy((void *)(uintptr_t)(gd + gd_off), &yaw, 4);
        memcpy((void *)(uintptr_t)(gd + gd_off + 4), &pitch, 4);
        memcpy((void *)(uintptr_t)(gd + gd_off + 8), &one, 1);
    }
}

static void cam1_mouse_hook(Cpu *c) {
    uint64_t cam = c->x[0], a1 = c->x[1], a2 = c->x[2];
    rt_call(c, MOD_MAIN_BASE + FN_CAM1_INPUT, 3, cam, a1, a2);
    cam_apply_mouse(c, cam, 0);
}

static void cam2_mouse_hook(Cpu *c) {
    uint64_t cam = c->x[0], a1 = c->x[1], a2 = c->x[2];
    rt_call(c, MOD_MAIN_BASE + FN_CAM2_INPUT, 3, cam, a1, a2);
    cam_apply_mouse(c, cam, 1);
}

static void crafted_find_hook(Cpu *c) {
    uint64_t box = c->x[0], h48 = c->x[1];
    uint64_t peer = mp_game_find_crafted(h48);
    c->x[0] = peer ? peer : rt_call(c, MOD_MAIN_BASE + FN_FIND_CRAFTED, 2, box, h48);
}

static void status_added_hook(Cpu *c) {
    uint64_t actor = c->x[0];
    uint32_t row = (uint32_t)c->x[1], app = (uint32_t)c->x[2], a3 = (uint32_t)c->x[3];
    rt_call(c, MOD_MAIN_BASE + FN_STATUS_ADD, 4, actor, (uint64_t)row, (uint64_t)app, (uint64_t)a3);
    mp_game_status_added(actor, row, app);
}

static void add_aggro_hook(Cpu *c) {
    uint64_t hm = c->x[0], req = c->x[1];
    if (mp_game_add_aggro_drop(req)) return;
    rt_call(c, MOD_MAIN_BASE + FN_ADD_AGGRO, 2, hm, req);
}

// Replacement for SoundComponent::registerBoneSound (main+0xbbf40c): fixes XC3's inverted strcmp check
// (main+0xbbf4f0 cbz after strcmp skipped matching bones and allocated a new 0x840-byte slot every time)
// and caps both the 64 outer bone slots and 64 sub-entries so +0x216d0 (unordered_map allocator id) cannot overflow.
static void sound_bone_sub_add(uint64_t entry, uint64_t obj_id, const float pos[3]) {
    static uint64_t full_sub;
    uint64_t sc = 0;
    if (!plat_mem_read(entry + 0x830, &sc, 8)) return;
    if (sc >= 64) {
        uint64_t k = __atomic_add_fetch(&full_sub, 1, __ATOMIC_RELAXED);
        if (k <= 4 || !(k & (k - 1))) rt_log("sound: bone sub-slot list full (64), dropped tracking (%llu times)", (unsigned long long)k);
        return;
    }
    uint64_t sub = entry + 0x30 + sc * 0x20ull;
    memcpy((void *)(uintptr_t)(sub + 0x00), &obj_id, 8);
    memcpy((void *)(uintptr_t)(sub + 0x10), pos, 12);
    sc++;
    memcpy((void *)(uintptr_t)(entry + 0x830), &sc, 8);
}

static void sound_bone_add_hook(Cpu *c) {
    static uint64_t full_outer;
    uint64_t self = c->x[0], bone = c->x[2], pos_ptr = c->x[3], obj_id = c->x[4];
    uint32_t kind = (uint32_t)c->x[1];
    float pos[3] = {0, 0, 0};
    uint64_t outer_cnt = 0;
    if (!self || !pos_ptr || !plat_mem_read(pos_ptr, pos, 12) || !plat_mem_read(self + 0x216a0, &outer_cnt, 8)) return;
    if (outer_cnt > 64) outer_cnt = 64;

    char bname[32] = {0};
    uint32_t blen = 0;
    if (!bone && kind != 3) kind = 0;
    int named = kind != 0 && kind != 3;
    if (named) {
        while (blen < sizeof bname - 1 && plat_mem_read(bone + blen, bname + blen, 1) && bname[blen]) blen++;
    }
    for (uint64_t index = 0; index < outer_cnt; index++) {
        uint64_t entry = self + 0x6a0 + index * 0x840ull;
        uint32_t entry_kind, length;
        char name[sizeof bname];
        if (!plat_mem_read(entry, &entry_kind, 4) || entry_kind != kind) continue;
        if (named && (!plat_mem_read(entry + 0x24, &length, 4) || length != blen ||
                      !plat_mem_read(entry + 0x04, name, blen + 1) || memcmp(name, bname, blen + 1))) continue;
        sound_bone_sub_add(entry, obj_id, pos);
        return;
    }
    if (outer_cnt >= 64) {
        uint64_t k = __atomic_add_fetch(&full_outer, 1, __ATOMIC_RELAXED);
        if (k <= 4 || !(k & (k - 1))) rt_log("sound: bone slot table full (64), dropped entry (%llu times)", (unsigned long long)k);
        return;
    }
    uint64_t dst = self + 0x6a0 + outer_cnt * 0x840ull;
    uint64_t one = 1;
    memcpy((void *)(uintptr_t)(dst + 0x00), &kind, 4);
    memcpy((void *)(uintptr_t)(dst + 0x04), bname, sizeof bname);
    memcpy((void *)(uintptr_t)(dst + 0x24), &blen, 4);
    memcpy((void *)(uintptr_t)(dst + 0x30), &obj_id, 8);
    memcpy((void *)(uintptr_t)(dst + 0x40), pos, 12);
    memcpy((void *)(uintptr_t)(dst + 0x830), &one, 8);
    outer_cnt++;
    memcpy((void *)(uintptr_t)(self + 0x216a0), &outer_cnt, 8);
}

void world_init(void) {
    uint8_t *page = rt_patch_page();
    if (rt_patch_enabled(rt_patch_set("costume"))) {
        rt_register_host((uint64_t)(uintptr_t)page + COSTUME_MODEL_HOOK, costume_model_hook);
    }
    if (rt_patch_enabled(rt_patch_set("soundbone")))
        rt_register_host((uint64_t)(uintptr_t)page + SOUND_BONE_HOOK, sound_bone_add_hook);
    if (!rt_patch_enabled(rt_patch_set("tick"))) return;
    rt_register_host((uint64_t)(uintptr_t)page + TICK_HOOK, world_tick);
    rt_register_host((uint64_t)(uintptr_t)page + TUTORIAL_ACTION_HOOK, mp_tutorial_action);
    rt_register_host((uint64_t)(uintptr_t)page + DEFER_ENTITY_HOOK, defer_entity_hook);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_SCORE_HOOK, mp_game_chain_score);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_FINISHER_HOOK, mp_game_chain_finisher);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_ART_PICK_HOOK, mp_game_chain_art_pick);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_RATING_HOOK, mp_game_chain_rating);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_RATIO_HOOK, mp_game_chain_ratio);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_REACTIVATION_HOOK, mp_game_chain_reactivation);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_PAIR_CLOSE_HOOK, mp_game_chain_pair_close);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_PAIR_TARGET_HOOK, mp_game_chain_pair_target);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_PAIR_AVAILABLE_HOOK, mp_game_chain_pair_available);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_PAIR_ORDER_HOOK, mp_game_chain_pair_order);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_PAIR_EXIT_HOOK, mp_game_chain_pair_exit);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_RESULT_HOOK, mp_game_chain_result);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_TP_HOOK, mp_game_chain_tp);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_GRADE_HOOK, mp_game_chain_grade);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_ORDER_TP_HOOK, mp_game_chain_order_tp);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_ART_TP_HOOK, mp_game_chain_art_tp);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_DAMAGE_HOOK, mp_game_chain_damage);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_TIMER_HOOK, mp_game_chain_timer);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_CHECK_HOOK, mp_game_chain_check);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_HEIGHT_HOOK, mp_game_chain_height);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_ORDERS_HOOK, mp_game_chain_orders);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_ORDER_SELECTED_HOOK, mp_game_chain_order_selected);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_INTRO_HOOK, mp_game_chain_intro);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_ADD_HOOK, mp_game_chain_add_fighter);
    rt_register_host((uint64_t)(uintptr_t)page + MOTION_READY_HOOK, mp_game_motion_ready);
    rt_register_host((uint64_t)(uintptr_t)page + SAVE_HOOK, save_begin_hook);
    rt_register_host((uint64_t)(uintptr_t)page + SAVE_HOOK + 8, save_end_hook);
    rt_register_host((uint64_t)(uintptr_t)page + PUSH_HOOK, push_hook);
    rt_register_host((uint64_t)(uintptr_t)page + HIT_HOOK, hit_hook);
    rt_register_host((uint64_t)(uintptr_t)page + REWARD_BEGIN_HOOK, reward_begin_hook);
    rt_register_host((uint64_t)(uintptr_t)page + REWARD_END_HOOK, reward_end_hook);
    rt_register_host((uint64_t)(uintptr_t)page + HERO_LOCK_HOOK, hero_lock_hook);
    rt_register_host((uint64_t)(uintptr_t)page + DROP_ITEM_HOOK, drop_item_hook);
    rt_register_host((uint64_t)(uintptr_t)page + DROP_GOLD_HOOK, drop_gold_hook);
    rt_register_host((uint64_t)(uintptr_t)page + DROP_INFO_HOOK, drop_info_hook);
    rt_register_host((uint64_t)(uintptr_t)page + ETHER_BASE_HOOK, ether_base_hook);
    rt_register_host((uint64_t)(uintptr_t)page + ETHER_FR_HOOK, ether_fr_hook);
    rt_register_host((uint64_t)(uintptr_t)page + DROP_BURST_HOOK, drop_burst_hook);
    rt_register_host((uint64_t)(uintptr_t)page + DROP_QUEUE_HOOK, drop_queue_hook);
    rt_register_host((uint64_t)(uintptr_t)page + DROP_SPAWN_HOOK, drop_spawn_hook);
    rt_register_host((uint64_t)(uintptr_t)page + DECIDE_ACT_HOOK, decide_action_hook);
    rt_register_host((uint64_t)(uintptr_t)page + COMMIT_ACT_HOOK, mp_game_action_committed);
    rt_register_host((uint64_t)(uintptr_t)page + LIST_UPD_HOOK, list_update_hook);
    rt_register_host((uint64_t)(uintptr_t)page + MAP_CAM_HOOK, map_cam_hook);
    rt_register_host((uint64_t)(uintptr_t)page + SORT_UPD_HOOK, sort_update_hook);
    rt_register_host((uint64_t)(uintptr_t)page + GUIDE_UPD_HOOK, guide_update_hook);
    rt_register_host((uint64_t)(uintptr_t)page + ARTS_HUD_HOOK, ui_mouse_arts_seen);
    rt_register_host((uint64_t)(uintptr_t)page + CHAIN_HUD_HOOK, ui_mouse_chain_seen);
    rt_register_host((uint64_t)(uintptr_t)page + CAM1_MOUSE_HOOK, cam1_mouse_hook);
    rt_register_host((uint64_t)(uintptr_t)page + CAM2_MOUSE_HOOK, cam2_mouse_hook);
    rt_register_host((uint64_t)(uintptr_t)page + CRAFT_FIND_HOOK, crafted_find_hook);
    rt_register_host((uint64_t)(uintptr_t)page + STATUS_ADD_HOOK, status_added_hook);
    rt_register_host((uint64_t)(uintptr_t)page + ADD_AGGRO_HOOK, add_aggro_hook);
}
