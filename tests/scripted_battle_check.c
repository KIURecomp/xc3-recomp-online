// Exercise shared HP, field combat authority and late-arriving native enemies.
#include <assert.h>
#include <stdarg.h>
#include "mp_combat.c"

static uint64_t memory[0x6000 / 8];
static int has_actor, adjustments, mirror_updates;
static int actor_alive = 1;
static uint32_t live_handle = 57;
static uint64_t time_ns = 1;
static int lesson_handoff;
static int lock_depth;
static int can_swap, warnings, field_ticks, fade_sets, link_switches;
const char* cfg_get(const char* name) { return NULL; }
void plat_mutex_lock(PlatMutex* mutex) { assert(!lock_depth++); }
void plat_mutex_unlock(PlatMutex* mutex) { assert(--lock_depth == 0); }

static uint64_t address(unsigned offset) { return (uintptr_t)memory + offset; }
static void pointer(unsigned offset, unsigned target) { memory[offset / 8] = address(target); }
static uint32_t* word(unsigned offset) { return (uint32_t*)(uintptr_t)address(offset); }
void* rt_patch_page(void) { return (void*)(uintptr_t)address(0x4000); }
uint64_t plat_now_ns(void) { return time_ns; }
const char *mp_client_name(void) { return "Guest"; }
int mp_tutorial_handoff(uint32_t map) { return lesson_handoff && map == 1; }
int mp_client_tutorial_defeat(const MpEncounter *event, uint16_t *point) { *point = 1005; return event->id == 449; }
void rt_log(const char *format, ...) {}
void mp_client_support(uint32_t map, void (*read_support)(MpPose *)) { assert(!"no tick here is another member's"); }

int plat_mem_read(uint64_t at, void* out, size_t size) {
    if (at == MOD_MAIN_BASE + SYS_ENTITIES) at = address(0x20);
    if (at == MOD_MAIN_BASE + ACTORS) at = address(0x28);
    if (at == MOD_MAIN_BASE + LINKS) at = address(0x50);
    if (at == MOD_MAIN_BASE + 0x1b4c868) at = address(0x60);
    if (at == MOD_MAIN_BASE + BATTLER_TYPE) at = address(0x30);
    if (at == MOD_MAIN_BASE + SYS_EVENTS) at = address(0x38);
    if (at == MOD_MAIN_BASE + SYS_TUTORIAL) at = address(0x40);
    if (at == MOD_MAIN_BASE + ENEMY_AI_VTABLE + 0x18) at = address(0x48);
    if (at < address(0) || at > address(sizeof memory - size)) return 0;
    memcpy(out, (void*)(uintptr_t)at, size);
    return 1;
}

uint64_t rt_call(Cpu* c, uint64_t fn, int count, ...) {
    va_list args;
    va_start(args, count);
    uint64_t first = va_arg(args, uint64_t);
    uint64_t second = count > 1 ? va_arg(args, uint64_t) : 0;
    uint64_t third = count > 2 ? va_arg(args, uint64_t) : 0;
    va_end(args);
    if (fn == MOD_MAIN_BASE + FN_STORY) return 1004;
    if (fn == MOD_MAIN_BASE + FN_LINK_SWAP_OK) {
        assert(first == address(0x2000));
        return can_swap;
    }
    if (fn == MOD_MAIN_BASE + FN_LINK_HOLD_HEAT || fn == MOD_MAIN_BASE + FN_LINK_WARNING_BLOCK) return 0;
    if (fn == MOD_MAIN_BASE + FN_LINK_SET_HEAT) {
        float fraction;
        memcpy(&fraction, &c->v[0], sizeof fraction);
        uint8_t* record = (uint8_t*)(uintptr_t)(first + second * LINK);
        float amount = fraction * 100.0f;
        memcpy(record + LINK_HEAT, &amount, sizeof amount);
        record[LINK_OVERHEAT] = fraction == 1.0f;
        return 0;
    }
    if (fn == MOD_MAIN_BASE + FN_ACTOR_EVENT) {
        assert(first == address(0x2000) && second == 11);
        warnings++;
        return 0;
    }
    if (fn == MOD_MAIN_BASE + FN_ALIVE) return second == live_handle && actor_alive;
    if (fn == MOD_MAIN_BASE + FN_ENTITY) {
        *(uint64_t*)(uintptr_t)first = third == live_handle ? address(0x1800) : 0;
        return 0;
    }
    if (fn == MOD_MAIN_BASE + FN_COMPONENT) return second == address(0x118) ? address(0x1900) : 0;
    if (fn == MOD_MAIN_BASE + FN_ACTOR) return has_actor && second == live_handle ? address(0x2000) : 0;
    if (fn == 1) return address(0x1a00);
    if (fn == 2) return address(0x2200);
    if (fn == 3) {
        assert(first == address(0x1a00) && !third);
        uint32_t* hp = word(0x2200 + HP);
        uint32_t floor = hp[1] < *hp ? hp[1] : *hp;
        int64_t result = (int64_t)*hp + (int32_t)second;
        *hp = result < floor ? floor : result > *word(0x2200 + HP_MAX) ? *word(0x2200 + HP_MAX) : (uint32_t)result;
        adjustments++;
        return 0;
    }
    if (fn == 4) return address(0x2400);
    if (fn == 5) {
        assert(first == address(0x3800));
        *word(0x3830) = (uint32_t)second;
        return 0;
    }
    if (fn == MOD_MAIN_BASE + FN_FADE_SET) {   // FadeComponent: set channel `second`, then tell the entity
        assert(second < MP_FADE_CHANNELS);
        memcpy((void *)(uintptr_t)(first + 0x50 + 4 * second), &c->v[0], 4);
        fade_sets++;
        return 0;
    }
    if (fn == MOD_MAIN_BASE + FN_SWITCH) {   // an Interlink step's control switch (mp_link_switch)
        link_switches++;
        return 0;
    }
    if (fn == MOD_MAIN_BASE + 0x2095f8) {   // a healing field's tick the game runs (mp_game_field_hit)
        field_ticks++;
        return 0;
    }
    assert(fn == MOD_MAIN_BASE + 0x2e5698 && first == address(0x2400));
    *word(0x2400 + HP) = (uint32_t)second;
    mirror_updates++;
    return 0;
}

static MpBattleAction reported;
static int reports, read_result;

void mp_client_commit_action(uint32_t map, int index, int enemy, const MpBattleAction *action, int form) {
    assert(map == 18 && index == 0);
    reported = *action;
    reports++;
}

int mp_client_read_action(const char *owner, uint32_t map, uint32_t baseline, int index, int enemy, uint32_t *seen, MpBattleAction *action, int form) {
    *action = reported;
    return read_result;
}

static void Check_Actions(void) {
    Cpu cpu = {0};
    cpu.x[8] = 77;
    cpu.x[19] = address(0x2000);
    Cpu saved = cpu;
    uint8_t *actor = (uint8_t *)(uintptr_t)cpu.x[19];
    combat.map = 18;
    mp_on = combat.in_party_multi = 1;
    sCombatWorld = address(0);
    mp_combat_actions_open(1);
    mp_party_fight = 1;
    sCombatWorld = 0; // The battle workers have their own TLS.
    combat.slot_h[0][1] = 11;
    combat.slot_h[1][1] = 22;
    combat.slot_h[0][2] = 22;
    assert(slot_of_handle(22) == 1); // A live Ouroboros body takes precedence over a previous driver.
    combat.foe_handles[0] = 33;
    combat.foe_handles_n = 1;
    *word(0x20d0) = 11;
    *word(0x2140) = 22;
    actor[0x3b7] = 1;
    actor[0x3b8] = 3;
    actor[0x3b9] = 7;
    mp_game_action_committed(&cpu);
    assert(reports == 1 && reported.seq == 1 && reported.kind == 1 && reported.slot == 3 && reported.fusion == 7 && reported.target == (MP_ACTION_ALLY | 1));
    read_action(&combat.my_act[0], cpu.x[19], 0, 0);
    assert(combat.my_act[0].seq == 1);
    mp_game_action_committed(&cpu);
    assert(reports == 2 && reported.seq == 2 && !memcmp(&saved, &cpu, sizeof cpu));

    RemoteAction remote = {0};
    observe_action(&remote, reported);
    assert(remote.pending);
    replay_action(cpu.x[19], &remote, 0);
    assert(!remote.pending && *word(0x20d4) == 22 && *word(0x2138) == 3 && *word(0x2134) == 7);
    observe_action(&remote, reported);
    assert(!remote.pending);
    reported.seq++;
    read_result = 1;
    *word(0x20d4) = 0;
    replay_action(cpu.x[19], &remote, 0);
    assert(!remote.pending && remote.action.seq == 3 && *word(0x20d4) == 22);
    read_result = 0;
    actor[0x3b7] = 2;
    mp_game_action_committed(&cpu);
    mp_game_action_committed(&cpu);
    assert(reports == 3 && reported.kind == 2 && reported.seq == 2);
    observe_action(&remote, (MpBattleAction){.kind = 0, .seq = 4});
    observe_action(&remote, (MpBattleAction){.kind = 2, .seq = 4});
    assert(!remote.pending);
    combat.fighting_mates = 1;
    mp_game_action_committed(&cpu);
    assert(reports == 3);

    RemoteAction *viewer = &combat.remote_act[0];
    viewer->handle = 22;
    observe_action(viewer, (MpBattleAction){.seq = 7, .kind = 1, .slot = 3, .fusion = 7, .target = MP_ACTION_ALLY | 1});
    uint16_t *tag = (uint16_t *)(actor + 0x16c);
    *tag = UINT16_MAX;
    assert(replay_actor(cpu.x[19]) && *tag == UINT16_MAX && viewer->pending);
    viewer->handle = 11;
    assert(replay_actor(cpu.x[19]) && *tag == 10003 && viewer->issued);
    *tag = UINT16_MAX;
    replay_actor(cpu.x[19]);
    assert(*tag == 10003 && !viewer->playing);
    *tag = UINT16_MAX;
    read_result = -1;
    replay_actor(cpu.x[19]);
    assert(*tag == UINT16_MAX && !viewer->initialized && !viewer->issued);
    read_result = 0;
    observe_action(viewer, viewer->action);
    replay_actor(cpu.x[19]);
    assert(*tag == 10003 && viewer->issued);
    actor[0x3b7] = 1;
    mp_game_action_committed(&cpu);
    *tag = UINT16_MAX;
    replay_actor(cpu.x[19]);
    assert(viewer->playing && !viewer->issued && *tag == UINT16_MAX);
    observe_action(viewer, (MpBattleAction){.seq = 8, .kind = 1, .slot = 3, .fusion = 7, .target = MP_NO_TARGET});
    replay_actor(cpu.x[19]);
    *tag = UINT16_MAX;
    observe_action(viewer, (MpBattleAction){.seq = 8, .kind = 2});
    replay_actor(cpu.x[19]);
    assert(!viewer->playing && !viewer->issued && *tag == UINT16_MAX);

    combat.last_n = 1;
    combat.last[0] = (Copy){.handle = 33, .ran = 1};
    combat.my_foe_act[0].handle = 33;
    *word(0x20d0) = 33;
    actor[0x3b7] = 0;
    actor[0x3bf] = 2;
    *word(0x2070) = 22;
    mp_game_action_committed(&cpu);
    assert(reports == 4 && reported.kind == 0 && reported.slot == 2 && reported.target == 1);
    *word(0x2070) = 33;
    mp_game_action_committed(&cpu);
    assert(reported.target == MP_ACTION_ALLY);
    combat.last[0].ran = 0;
    mp_game_action_committed(&cpu);
    assert(reports == 5);

    RemoteAction *enemy = remote_foe_act_for(33, 1);
    observe_action(enemy, (MpBattleAction){.seq = 1, .kind = 1, .slot = 3, .target = 0});
    *tag = UINT16_MAX;
    assert(replay_actor(cpu.x[19]) && *tag == 10003 && *word(0x20d4) == 11);
    *tag = UINT16_MAX;
    replay_actor(cpu.x[19]);
    assert(*tag == 10003 && enemy->issued);
    actor[0x3b7] = 1;
    actor[0x3b8] = 3;
    actor[0x3b9] = 16; // Non-party Arts have no transmitted fusion slot.
    mp_game_action_committed(&cpu);
    *tag = UINT16_MAX;
    replay_actor(cpu.x[19]);
    assert(enemy->playing && !enemy->issued && *tag == UINT16_MAX && reports == 5);
    observe_action(enemy, (MpBattleAction){.seq = 2, .kind = 0, .slot = 2, .target = 0});
    replay_actor(cpu.x[19]);
    actor[0x3b7] = 0;
    actor[0x3bf] = 1;
    mp_game_action_committed(&cpu);
    assert(!enemy->playing && enemy->issued);
    actor[0x3bf] = 2;
    mp_game_action_committed(&cpu);
    assert(enemy->playing && !enemy->issued && reports == 5);
    observe_action(enemy, (MpBattleAction){.seq = 3, .kind = 3, .target = MP_NO_TARGET});
    replay_actor(cpu.x[19]);
    assert(*tag == 0x14 && !enemy->issued);
    *tag = UINT16_MAX;
    replay_actor(cpu.x[19]);
    assert(*tag == UINT16_MAX);
    sCombatWorld = 0;
    mp_combat_actions_open(0);
    mp_party_fight = 0;
    combat = (CombatState){0};
}

static void Check_HP(void) {
    Cpu cpu = {0};
    pointer(0x108, 0x120);
    pointer(0x1900, 0x1b00);
    memory[0x1b80 / 8] = 1;
    pointer(0x1a00, 0x1c00);
    memory[0x1c38 / 8] = 2;
    memory[0x1c28 / 8] = 3;
    pointer(0x2038, 0x2100);
    pointer(0x2100, 0x2300);
    memory[0x2370 / 8] = 4;
    *word(0x2200 + HP) = *word(0x2200 + HP_MAX) = 600;
    *word(0x2200 + HP + 4) = 30;
    has_actor = 1;
    assert(mp_hp_set(&cpu, address(0), 57, 0) == 30 && *word(0x2400 + HP) == 30);
    *word(0x2200 + HP + 4) = 0;
    assert(mp_hp_set(&cpu, address(0), 57, 0) == 0 && *word(0x2400 + HP) == 0);
    assert(mp_hp_set(&cpu, address(0), 57, 0) == 0 && adjustments == 2);
    has_actor = 0;
    assert(mp_hp_set(&cpu, address(0), 57, UINT32_MAX) == 600 && mirror_updates == 2);
}

static void Check_Enemies(void) {
    pointer(0x678, 0x700);
    pointer(0x898, 0x900);
    pointer(0x900, 0xa00);
    unsigned head = 0xa00 + 0x98 + ENEMY_KIND * 0x18;
    unsigned previous = head;
    for (unsigned index = 0; index < 4; index++) {
        unsigned object = 0x2800 + index * 0x300;
        pointer(previous, object + 0x70);
        previous = object + 0x70;
        *word(object + 0x34) = 80 + index;
        *word(object + 0x174) = index < 3 ? 449 : 450;
    }
    pointer(previous, (unsigned)head);
    combat.spawned_n = 2;
    combat.spawned[0] = (SpawnedFoe){.handle = 80, .nth = 0};
    combat.spawned[1] = (SpawnedFoe){.handle = 83, .nth = 2};
    Enemy enemies[4];
    assert(mp_enemies(address(0), enemies, 4) == 3);
    assert(enemies[0].handle == 81 && enemies[0].nth == 0);
    assert(enemies[1].handle == 82 && enemies[1].nth == 1);
    assert(enemies[2].handle == 83 && enemies[2].nth == 2);
    assert(mp_enemies(address(0), enemies, 1) == 1 && enemies[0].handle == 81);
}

// Marks the battle actor at 0x2000 as engaged with the player's party or not (mp_actor_in_player_battle: team +0x176,
// engagement flags +0x185 with bit 43 set, +0x18d with bit 8 clear, status holder +0x38, which points at 0x2100).
static void engaged(int on) {
    uint8_t *actor = (uint8_t *)(uintptr_t)address(0x2000);
    uint64_t flags = on ? (1ull << 40 | 1ull << 43 | 0x20000ull) : 0, none = 0;
    actor[0x176] = 1;
    memcpy(actor + 0x185, &flags, sizeof flags);
    memcpy(actor + 0x18d, &none, sizeof none);
}

static void Check_Pending_Defeats(void) {
    Cpu cpu = {0};
    static MpView view;
    has_actor = 1;   // the story enemy is an actor of this game's own battle: a script's floor holds the defeat
    engaged(1);
    MpPose me = {.map = 1, .story = 1004, .flags = MP_POSE_BATTLE};
    MpEncounter event = {.id = 449, .map = 1, .from = "Owner"};
    view.party.n = 1;
    strcpy(view.party.m[0].name, event.from);
    // The reliable defeat arrives before either game's battlefield snapshots match.
    mp_enemy_defeated(&cpu, address(0), &event);
    mp_enemy_defeated(&cpu, address(0), &event);
    assert(combat.pending_n == 1 && !combat.pending[0].handle && !combat.dead_n);
    me.foes_n = 1;
    me.foes[0] = (MpFoe){.type = 449, .max_hp = 600, .hp = 600};
    combat.last[0] = (Copy){.handle = 57, .type = 449, .hp = 600};
    *word(0x2200 + HP_MAX) = 0;
    retry_defeats(&cpu, address(0), &view, &me, time_ns);
    assert(combat.pending_n == 1 && !combat.last[0].defeated);
    *word(0x2200 + HP_MAX) = 600;
    *word(0x2200 + HP + 4) = 30;
    retry_defeats(&cpu, address(0), &view, &me, time_ns);
    assert(combat.pending_n == 1 && combat.pending[0].handle == 57 && me.foes[0].hp == 30 && !combat.last[0].defeated);
    *word(0x2200 + HP + 4) = 0;
    retry_defeats(&cpu, address(0), &view, &me, time_ns);
    assert(!combat.pending_n && combat.last[0].defeated && !me.foes[0].hp && combat.dead_n == 1);

    // When a dead proxy is replaced by the story's real actor, the latter also receives the original defeat.
    combat.spawned[0] = (SpawnedFoe){.handle = 57};
    combat.spawned_n = 1;
    combat.last[0].had_owner = 1;
    strcpy(combat.last[0].owner, event.from);
    combat.last[0].defeated = 0;
    combat.last_n = 1;
    mp_enemy_defeated(&cpu, address(0), &event);
    assert(combat.pending_n == 1 && !combat.pending[0].handle);
    retry_defeats(&cpu, address(0), &view, &me, time_ns);
    assert(combat.pending_n == 1);
    combat.last[0].handle = live_handle = 58;
    combat.last[0].defeated = 0;
    combat.spawned_n = 0;
    *word(0x2200 + HP) = 600;
    retry_defeats(&cpu, address(0), &view, &me, time_ns);
    assert(!combat.pending_n && !*word(0x2200 + HP));

    // A floor belonging to a despawned actor, a new scenario or an accepted rematch cannot kill its replacement.
    *word(0x2200 + HP) = 600;
    *word(0x2200 + HP + 4) = 30;
    combat.last[0].defeated = 0;
    mp_enemy_defeated(&cpu, address(0), &event);
    assert(combat.pending_n == 1 && combat.pending[0].handle == live_handle);
    actor_alive = 0;
    retry_defeats(&cpu, address(0), &view, &me, time_ns);
    assert(!combat.pending_n);
    actor_alive = 1;
    mp_enemy_defeated(&cpu, address(0), &event);
    me.flags = 0;
    me.foes_n = 0;
    retry_defeats(&cpu, address(0), &view, &me, time_ns);
    assert(combat.pending_n == 1);
    *word(0x2200 + HP) = 600;
    retry_defeats(&cpu, address(0), &view, &me, time_ns);
    assert(!combat.pending_n && *word(0x2200 + HP) == 600);
    mp_enemy_defeated(&cpu, address(0), &event);
    me.story++;
    retry_defeats(&cpu, address(0), &view, &me, time_ns);
    assert(!combat.pending_n);
    mp_enemy_defeated(&cpu, address(0), &event);
    mp_rematch_started();
    assert(!combat.pending_n && *word(0x2200 + HP) == 30);
    lesson_handoff = 1;
    *word(0x2200 + HP) = 600;
    mp_enemy_defeated(&cpu, address(0), &event);
    mp_enemy_defeated(&cpu, address(0), &event);
    assert(combat.pending_n == 1 && combat.pending[0].story == 1005 && *word(0x2200 + HP) == 600);
    me.story = 1004;
    retry_defeats(&cpu, address(0), &view, &me, time_ns + 120 * SEC_NS);
    assert(combat.pending_n == 1);
    lesson_handoff = 0;
    me.story = 1005;
    me.flags = MP_POSE_BATTLE;
    me.foes_n = 1;
    retry_defeats(&cpu, address(0), &view, &me, time_ns + 121 * SEC_NS);
    assert(combat.pending_n == 1 && *word(0x2200 + HP) == 30);
    *word(0x2200 + HP + 4) = 0;
    retry_defeats(&cpu, address(0), &view, &me, time_ns + 122 * SEC_NS);
    assert(!combat.pending_n && !*word(0x2200 + HP));

    // A floor of 1 holds an enemy this game's own party is not fighting (a watcher's game, run cont75): the runner's
    // defeat goes through it at once. A floor above 1 is a script's and is waited for (above).
    combat.last[0] = (Copy){.handle = live_handle, .type = 449, .hp = 1, .had_owner = 1};
    strcpy(combat.last[0].owner, event.from);
    combat.last_n = 1;
    *word(0x2200 + HP) = 1;
    *word(0x2200 + HP + 4) = 1;
    mp_enemy_defeated(&cpu, address(0), &event);
    assert(!combat.pending_n && !*word(0x2200 + HP) && combat.last[0].defeated);
    // A floor above 1 on an enemy this game's party is not fighting (one enemy holding another at its floor until a
    // party joins, run cont98) is lowered too: the defeat goes through at once.
    engaged(0);
    combat.last[0] = (Copy){.handle = live_handle, .type = 449, .hp = 2899, .had_owner = 1};
    strcpy(combat.last[0].owner, event.from);
    *word(0x2200 + HP) = 2899;
    *word(0x2200 + HP + 4) = 2899;
    mp_enemy_defeated(&cpu, address(0), &event);
    assert(!combat.pending_n && !*word(0x2200 + HP) && combat.last[0].defeated && *word(0x2200 + HP + 4) == 0);
    *word(0x2200 + HP + 4) = 0;
    live_handle = 57;
    has_actor = 0;
}

static void Check_Suspend(void) {
    Cpu cpu = {0};
    uint32_t hit[32] = {0};
    hit[0x20 / 4] = 70;
    hit[0x24 / 4] = 71;
    combat.slot_h[0][0] = 70;
    combat.slot_h[1][0] = 71;
    mp_on = combat.in_party_multi = combat.mate_of[0] = 1;
    sCombatWorld = address(0);
    mp_combat_actions_open(1);
    sCombatWorld = 0;
    assert(!mp_game_hit(0, (uintptr_t)hit));
    combat.fighting_mates = 1;
    assert(mp_game_hit(0, (uintptr_t)hit));
    combat.foe_hit_n = combat.remote_foe_act_n = combat.watch_n = 1;
    mp_combat_actions_open(0);
    mp_combat_suspend(&cpu, address(0));
    assert(!combat.mate_of[0] && !combat.fighting_mates && !combat.in_party_multi);
    assert(!combat.foe_hit_n && !combat.remote_foe_act_n && !combat.watch_n && !mp_game_hit(0, (uintptr_t)hit));
}

// Another player's figure (mp_game.c, avatar_place) is an actor of its own and takes no part in a battle here, on any
// game, in a party or not: a hit by it or on it, and a healing field's tick that names it, never run.
static void Check_Figures(void) {
    Cpu cpu = {0};
    uint32_t hit[32] = {0}, eve = 90, none = 0;
    const char names[1][MP_NAME] = {"Eve"};
    mp_on = 1;
    combat.in_party_multi = 0;   // Eve's own game, or any game outside a party
    combat.watch_n = 0;
    sCombatWorld = address(0);
    mp_combat_actions_open(1);
    hit[0x20 / 4] = eve;
    hit[0x24 / 4] = 91;
    assert(!mp_game_hit(0, (uintptr_t)hit));   // not a figure yet: the game's own rules
    mp_figures_set(&eve, names, 1);
    assert(mp_game_hit(0, (uintptr_t)hit));    // a hit by Eve's figure
    hit[0x20 / 4] = 91;
    hit[0x24 / 4] = eve;
    hit[0x5a / 4] = 1u << 16;                  // a heal, the kind named once in the log
    assert(mp_game_hit(0, (uintptr_t)hit));    // a heal on it
    hit[0x24 / 4] = 92;
    assert(!mp_game_hit(0, (uintptr_t)hit));   // neither is a figure
    // A healing field's tick on the figure, or from it, is dropped; on anyone else it runs as the game has it.
    pointer(0x5000, 0x5100);
    pointer(0x5008, 0x5200);
    *word(0x5100 + 0xd0) = 93;
    *word(0x5200 + 0xd0) = eve;
    *word(0x5000 + 0x1c) = 40;
    *((uint8_t *)(uintptr_t)address(0x5000 + 0x2d)) = 1;
    cpu.x[1] = address(0x5000);
    field_ticks = 0;
    mp_game_field_hit(&cpu);
    assert(!field_ticks);
    *word(0x5200 + 0xd0) = 94;
    *word(0x5100 + 0xd0) = eve;
    mp_game_field_hit(&cpu);
    assert(!field_ticks);
    *word(0x5100 + 0xd0) = 93;
    mp_game_field_hit(&cpu);
    assert(field_ticks == 1);
    mp_figures_set(&none, names, 0);           // Eve is out of sight: her figure is gone
    *word(0x5200 + 0xd0) = eve;
    mp_game_field_hit(&cpu);
    assert(field_ticks == 2);
    hit[0x24 / 4] = eve;
    assert(!mp_game_hit(0, (uintptr_t)hit));
    mp_combat_actions_open(0);
    sCombatWorld = 0;
    memset(memory + 0x5000 / 8, 0, 0x300);
}

// Our opacity channel is set through the game's setter, which tells the entity: XC3 gives its model the opacity only
// then. Written straight into the channel, a hand-over fade was drawn only when a fade of the game's ran by chance, and
// the model kept the half-way opacity of that moment.
static void Check_Fade(void) {
    Cpu cpu = {0};
    const unsigned e = 0x5400, comp = 0x5480;
    pointer(e + 0x20, 0x5440);
    pointer(e + 0x28, 0x5450);
    pointer(0x5440, comp);
    memory[comp / 8] = MOD_MAIN_BASE + FADE_VTABLE;
    const float solid[MP_FADE_CHANNELS] = {1, 1, 1, 1, 1, 1};
    memcpy((void *)(uintptr_t)address(comp + 0x50), solid, sizeof solid);
    fade_sets = 0;
    mp_entity_fade(&cpu, address(e), 0.5f);
    float ours = 0;
    memcpy(&ours, (void *)(uintptr_t)address(comp + 0x50 + 4 * MP_FADE_OURS), 4);
    assert(fade_sets == 1 && ours == 0.5f);
    mp_entity_fade(&cpu, address(e), 0.5f);    // the value it has: nothing to tell
    assert(fade_sets == 1);
    *(uint8_t *)(uintptr_t)address(comp + 0x78 + 0x14 * 2) = 1;   // a fade of the game's runs on channel 2
    MpFadeRead f;
    assert(mp_entity_fade_read(&cpu, address(e), &f) && f.ch[MP_FADE_OURS] == 0.5f && f.ch[0] == 1.0f && f.animating == 1 << 2 && f.model < 0);
    int channel = -1;
    assert(mp_fade_why(f.ch, f.flags, f.animating, f.model, 0, &channel) == MP_FADE_LEFT && channel == MP_FADE_OURS);
    mp_entity_fade_set(&cpu, address(e), MP_FADE_OURS, 1.0f);    // fade_audit's fix
    assert(fade_sets == 2 && mp_entity_fade_read(&cpu, address(e), &f) && mp_fade_alpha(f.ch, f.flags) == 1.0f);
    mp_entity_fade_set(&cpu, address(e), MP_FADE_OURS, 1.0f);    // told again though unchanged: a latched model's fix
    assert(fade_sets == 3);
    assert(!mp_entity_fade_read(&cpu, address(0x5500), &f) && f.model < 0);   // no fade component
    memset(memory + 0x5400 / 8, 0, 0x200);
}

static void Check_Staging(void) {
    uint8_t state[0xec] = {0};
    pointer(0x38, 0x120);
    pointer(0x40, 0x128);
    *word(0x120) = 1;
    *word(0x128) = 2;
    pointer(0x678, 0x1000);
    pointer(0x1198, 0x1200);
    pointer(0x1208, 0x3000);
    pointer(0x1210, 0x3200);
    state[0xe9] = 1;
    assert(world_staged(address(0), state));
    state[0xe9] = 0;
    *word(0x1fc) = 4;
    assert(world_staged(address(0), state));
    *word(0x1fc) = 0;
    // One event player: it stages the world, except while its queued event is on standby ahead of its trigger.
    WorldEventPlayer players[WORLD_EVENT_PLAYERS];
    memory[(0x3000 + 0xbc0 + 0x218) / 8] = 1;
    pointer(0x3000 + 0xbc0 + 0x118, 0x5000);
    memcpy((char *)(uintptr_t)address(0x5018), "fev01013100", 12);
    *word(0x5198) = 2;
    assert(world_staged(address(0), state));
    assert(world_event_players(address(0), players, WORLD_EVENT_PLAYERS) == 1 && !strcmp(players[0].name, "fev01013100"));
    assert(players[0].kind == 2 && !players[0].standby && !players[0].started);
    *(uint8_t *)(uintptr_t)address(0x50d0) = 1;
    pointer(0x50c8, 0x5800);
    *(uint8_t *)(uintptr_t)address(0x5818) = 1;
    assert(!world_staged(address(0), state));
    assert(world_event_players(address(0), players, WORLD_EVENT_PLAYERS) == 1 && players[0].standby);
    *(uint8_t *)(uintptr_t)address(0x5818) = 0;
    assert(world_staged(address(0), state));
    // The holder's started byte is reported; an event without clips finds its queued event by key.
    memory[(0x3000 + 0xbc0 + 0x110) / 8] = 1;
    pointer(0x3000 + 0xbc0 + 0x10, 0x5400);
    pointer(0x5500, 0x5000);
    *(uint8_t *)(uintptr_t)address(0x5545) = 1;
    assert(world_event_players(address(0), players, WORLD_EVENT_PLAYERS) == 1 && players[0].started);
    *(uint8_t *)(uintptr_t)address(0x50d0) = 0;
    memory[0x5010 / 8] = 77;
    pointer(0x3000 + 0xb48 + 0x58, 0x5900);
    pointer(0x3000 + 0xb48 + 0x60, 0x5908);
    pointer(0x5900, 0x5800);
    pointer(0x5810, 0x5a00);
    memory[(0x5a00 + 0x220) / 8] = 77;
    *(uint8_t *)(uintptr_t)address(0x5818) = 1;
    assert(!world_staged(address(0), state));
    *(uint8_t *)(uintptr_t)address(0x581a) = 1;
    assert(world_staged(address(0), state));
    memory[(0x3000 + 0xbc0 + 0x218) / 8] = memory[(0x3000 + 0xbc0 + 0x110) / 8] = 0;
    assert(!world_staged(address(0), state));
    state[0xe9] = 0x20;
    assert(!world_staged(address(0), state));
    pointer(0x3238, 0x3240);
    assert(world_staged(address(0), state));
    state[0xe9] = 0;
    assert(!world_staged(address(0), state));
    state[0xe5] = 0x40;
    assert(!world_staged(address(0), state));
    memory[0x3238 / 8] = 0;
    assert(!world_staged(address(0), state));
}

static void Check_Enemy_AI(void) {
    Cpu cpu = {0};
    Enemy enemy = {.handle = 57};
    pointer(0x1820, 0x3600);
    pointer(0x1828, 0x3610);
    pointer(0x3600, 0x3800);
    memory[0x3800 / 8] = MOD_MAIN_BASE + ENEMY_AI_VTABLE;
    memory[0x48 / 8] = 5;
    for (uint32_t initial = 0; initial <= 1; initial++) {
        *word(0x3830) = initial;
        mute_enemy_ai(&cpu, address(0), &enemy, 1);
        assert(!*word(0x3830) && enemy.ai_muted == initial);
        mute_enemy_ai(&cpu, address(0), &enemy, 1);
        mute_enemy_ai(&cpu, address(0), &enemy, 0);
        assert(*word(0x3830) == initial && !enemy.ai_muted);
    }
}

static void Check_Link_Forms(void) {
    static MpView view;
    Cpu cpu = {0};
    MpPose me = {.map = 1, .flags = MP_POSE_BATTLE};
    pointer(0x50, 0x58);
    pointer(0x58, 0x5000);
    pointer(0x60, 0x68);
    pointer(0x68, 0x70);
    pointer(0x108, 0x120);
    uint8_t* record = (uint8_t*)(uintptr_t)address(0x5000);
    float maximum = 100.0f;
    memcpy(record + LINK_HEAT + 4, &maximum, sizeof maximum);
    has_actor = 1;
    *word(0x5000 + LINK_BODY) = live_handle;
    view.party.n = 2;
    view.peers_n = 1;
    strcpy(view.party.m[0].name, "Guest");
    strcpy(view.party.m[1].name, "Holder");
    strcpy(view.peers[0].name, "Holder");
    view.party.owner[0] = 1;
    view.party.owner[1] = 0;
    MpPose* peer = &view.peers[0].pose;
    peer->map = 1;
    peer->flags = MP_POSE_BATTLE;
    peer->fused = 1;
    // Two players start together. Guest owns the second half. The first half wins without unlinking.
    record[LINK_FORM] = record[LINK_LEAD] = 2;
    mp_links_share(&cpu, address(0), &view, &me);
    assert(!me.fused && !record[LINK_STEP] && !mp_link_pose_matches(0, peer));
    cpu.x[8] = cpu.x[22] = 0;
    mp_link_release_check(&cpu);
    assert(cpu.x[8] == 1);
    cpu.x[22] = 1;
    cpu.x[8] = 0;
    mp_link_release_check(&cpu);
    assert(!cpu.x[8]);
    cpu.x[8] = 1;
    mp_link_release_check(&cpu);
    assert(cpu.x[8] == 1);
    can_swap = 1;
    mp_links_share(&cpu, address(0), &view, &me);
    assert(record[LINK_STEP] == LINK_SWAP && record[LINK_LEAD] == 1 && mp_link_form(0) < 0);
    record[LINK_STEP] = LINK_SWAP + 1;
    mp_links_share(&cpu, address(0), &view, &me);
    assert(record[LINK_STEP] == LINK_SWAP + 1);
    record[LINK_STEP] = 0;
    record[LINK_FORM] = 1;
    assert(mp_link_pose_matches(0, peer) && mp_link_form(1) < 0);
    peer->fused_forms = 1;
    mp_links_share(&cpu, address(0), &view, &me);
    assert(record[LINK_LEAD] == 2 && record[LINK_STEP] == LINK_SWAP);
    record[LINK_FORM] = 2;
    record[LINK_STEP] = 0;
    uint64_t at;
    assert(mp_fused(0, &at) == 0 && mp_link_pose_matches(0, peer) && mp_link_form(1) < 0);
    mp_mode_fr = 1;
    assert(mp_fused(0, &at) < 0 && !at && mp_link_form(0) == 0 && slot_of_handle(live_handle) < 0);
    mp_mode_fr = 0;
    peer->fused_heat[0] = 230;
    mp_links_share(&cpu, address(0), &view, &me);
    mp_links_share(&cpu, address(0), &view, &me);
    assert(warnings == 1 && link_heat(record) == 230);
    peer->fused_heat[0] = 220;
    mp_links_share(&cpu, address(0), &view, &me);
    peer->fused_heat[0] = 254;
    mp_links_share(&cpu, address(0), &view, &me);
    assert(warnings == 2 && !record[LINK_OVERHEAT] && !record[LINK_STEP]);
    record[LINK_STEP] = 101; // Native forced release wins while the holder is still linked.
    mp_links_share(&cpu, address(0), &view, &me);
    assert(record[LINK_STEP] == 101);
    record[LINK_STEP] = 0;
    peer->fused_heat[0] = 255;
    mp_links_share(&cpu, address(0), &view, &me);
    assert(record[LINK_OVERHEAT] && record[LINK_STEP] == LINK_END && link_heat(record) == 255);
    record[LINK_STEP] = record[LINK_OVERHEAT] = 0;
    peer->fused = peer->fused_forms = 0;
    combat.mate_of[0] = 1;
    view.peers_n = 0;
    mp_links_share(&cpu, address(0), &view, &me);
    assert(!record[LINK_STEP]);
    view.peers_n = 1;
    peer->flags |= MP_POSE_PAUSED;
    mp_links_share(&cpu, address(0), &view, &me);
    assert(!record[LINK_STEP]);
    cpu.x[8] = cpu.x[22] = 0;
    mp_link_release_check(&cpu);
    assert(!cpu.x[8]);
    peer->flags &= ~MP_POSE_PAUSED;
    mp_links_share(&cpu, address(0), &view, &me);
    assert(record[LINK_STEP] == LINK_END && !me.fused);
    // An Interlink step's control switch: only for the pair whose character this game controls (run cont77: Cal's
    // Interlink mirrored on Ann's game handed it Lanz). Pair 0's record is at 0x5000, pair 2's two records on.
    int pair, was_on = mp_on;
    mp_on = 1;
    assert(!link_switch_kept(address(0x5000), 0, &pair) && pair == 0);   // its own pair (or the watched one)
    assert(!link_switch_kept(address(0x5000), 1, &pair));
    assert(link_switch_kept(address(0x5000 + 2 * LINK), 0, &pair) && pair == 2);   // Noah's player, Lanz's Interlink
    assert(!link_switch_kept(address(0x5000 + 2 * LINK), 4, &pair));   // Lanz's own player
    assert(!link_switch_kept(address(0x5000 + 2 * LINK), -1, &pair));   // no pose yet: the game's switch
    assert(!link_switch_kept(address(0x5000 + 8), 0, &pair) && pair < 0);   // not a pair's record
    mp_mode_fr = 1;
    assert(!link_switch_kept(address(0x5000 + 2 * LINK), 0, &pair));
    mp_mode_fr = 0;
    mp_on = 0;
    assert(!link_switch_kept(address(0x5000 + 2 * LINK), 0, &pair));
    cpu.x[19] = address(0x5000 + 2 * LINK);
    mp_link_switch(&cpu);   // multiplayer off: the game's own switch runs
    assert(link_switches == 1);
    cpu.x[19] = 0;
    mp_on = was_on;
    memset(record, 0, LINK);
    mp_links_share(&cpu, address(0), &view, &me);
    assert(mp_fused(0, &at) < 0 && mp_link_pose_matches(1, peer));
}

int main(void) {
    pointer(0x20, 0x100);
    pointer(0x28, 0x108);
    pointer(0x30, 0x118);
    assert(remaining_reaction(900, SEC_NS, 2 * SEC_NS) == 600);
    assert(remaining_reaction(1, SEC_NS, SEC_NS + 3000000) == 1);
    assert(!remaining_reaction(1, SEC_NS, SEC_NS + 4000000));
    assert(!remaining_reaction(600, SEC_NS, 10 * SEC_NS));
    assert(remaining_reaction(900, 0, SEC_NS) == 900);
    Check_Actions();
    Check_HP();
    Check_Pending_Defeats();
    Check_Enemies();
    Check_Suspend();
    Check_Figures();
    Check_Fade();
    Check_Staging();
    Check_Enemy_AI();
    Check_Link_Forms();
    puts("scripted_battle_check: native HP dispatch, encounter identities and field combat authority passed");
    return 0;
}
