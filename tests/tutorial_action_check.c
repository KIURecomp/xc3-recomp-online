// The battle event hook runs before XC3 enqueues its original report.
#include <assert.h>
#include <stdarg.h>
#include "mp_sync.c"

int mp_on = 1, mp_mode_fr;
static uint8_t world[0x380], directory[0x500], map[0xc0], battle[0x100], manager[0x100], lesson[0xc0], actor[0x200];
static uint64_t battle_ptr = (uintptr_t)battle, vtable[4], report_vtable;
static MpParty party;
static Enemy foe = {.handle = 99, .type = 456, .home = {1, 2, 3}};
static MpTutorialAction sent;
static int sends, deliveries, pending, active_foe = 1;

static void set_pointer(void *p, void *value) { memcpy(p, &value, sizeof value); }
int plat_mem_read(uint64_t p, void *out, size_t n) { if (!p) return 0; memcpy(out, (void *)(uintptr_t)p, n); return 1; }
uint64_t world_rd64(uint64_t p) {
    if (p == MOD_MAIN_BASE + BATTLE) return (uintptr_t)&battle_ptr;
    if (p == MOD_MAIN_BASE + 0x1b4c9c0) return (uintptr_t)&report_vtable;
    uint64_t value = 0;
    plat_mem_read(p, &value, 8);
    return value;
}
const char *mp_client_name(void) { return "Noah"; }
void mp_client_status(MpStatus *s) { s->party = party; }
uint64_t mp_game_system(uint64_t g, uint64_t slot) { assert(g == (uintptr_t)world && slot == SYS_TUTORIAL); return (uintptr_t)manager; }
int mp_in_battle_now(uint64_t g) { return 1; }
uint32_t mp_leader_handle(uint64_t g) { return 6; }
uint64_t mp_battle_actor(Cpu *c, uint32_t h) { return h == 6 ? (uintptr_t)actor : h == foe.handle ? active_foe : 0; }
uint32_t mp_body_of(uint64_t g, int slot) { return slot == 0 ? 6 : 0; }
int mp_enemies(uint64_t g, Enemy *out, int capacity) { *out = foe; return 1; }
int mp_actor_in_player_battle(uint64_t a) { return a != 0; }
int mp_client_tutorial_pending(void) { return pending; }
int mp_client_tutorial_take(MpTutorialAction *out, uint32_t zone, uint16_t point, uint16_t id, uint16_t step, const MpTutorialAction *target, uint16_t accepted) {
    if (!zone) { pending = 0; return 0; }
    if (!pending || !target || zone != sent.map || point != sent.story || id != sent.tutorial || step != sent.step || target->enemy != sent.enemy) return 0;
    *out = sent;
    pending = 0;
    return 1;
}
void mp_client_send(int type, const MpOut *out) {
    MpIn in = {out->b, out->b + out->n};
    assert(type == MP_TUTORIAL_ACTION && mp_tutorial_action_get(&sent, &in));
    sends++;
}
uint64_t rt_call(Cpu *c, uint64_t fn, int count, ...) {
    c->x[0] = c->x[1] = c->x[30] = c->nzcv = c->v[0] = 0;
    if (fn == MOD_MAIN_BASE + FN_STORY) return 1005;
    va_list args;
    va_start(args, count);
    assert(fn == vtable[3] && va_arg(args, uint64_t) == (uintptr_t)lesson);
    const uint8_t *report = (const uint8_t *)(uintptr_t)va_arg(args, uint64_t);
    assert(world_rd64((uintptr_t)report) == (uintptr_t)&report_vtable + 0x10 && !memcmp(report + 12, sent.payload, sizeof sent.payload));
    va_end(args);
    deliveries++;
    return 0;
}

int main(void) {
    set_pointer(world + 0x1a8, directory);
    set_pointer(directory + 0x4c8, map);
    set_pointer(battle + 8, world + 0x208);
    set_pointer(manager + 0x38, lesson);
    set_pointer(lesson, vtable);
    map[0xb8] = 18; manager[0x40] = 5; lesson[0x58] = 19; actor[0xd0] = 6; actor[TARGET] = foe.handle;
    vtable[3] = 123;
    party.n = 2;
    strcpy(party.m[0].name, "Noah");
    uint32_t report[6] = {0, 0, 10002, 6 | 1u << 16};
    Cpu c;
    memset(&c, 0xa5, sizeof c);
    c.x[19] = (uintptr_t)actor; c.x[1] = (uintptr_t)report;
    Cpu original = c;
    mp_tutorial_action(&c);
    assert(!memcmp(&c, &original, sizeof c) && sends == 1 && sent.enemy == foe.type && sent.slot == 0 && sent.step == 19 && sent.payload[2] == 1);
    report[2] = 14;     // menu notifications are local
    mp_tutorial_action(&c);
    report[2] = 10003; party.owner[0] = 1;
    mp_tutorial_action(&c);
    assert(sends == 1 && !memcmp(&c, &original, sizeof c));
    MpPose me = {.map = 18, .flags = MP_POSE_PAUSED};
    pending = 1;
    set_pointer(manager + 0x38, NULL);
    lesson_receive(&c, (uintptr_t)world, &me, 1);
    me.flags = 0;
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    assert(pending && mp_tutorial_handoff(18) && !deliveries);
    me.flags = MP_POSE_BATTLE; active_foe = 0;
    set_pointer(manager + 0x38, lesson);
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    assert(pending && !deliveries);
    active_foe = 1;
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    assert(!pending && deliveries == 1 && sends == 1);
    me.flags = 0;
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    pending = 1;
    lesson_receive(&c, (uintptr_t)world, &me, 1);
    foe.type++;
    me.flags = MP_POSE_BATTLE;
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    me.flags = 0;
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    assert(!pending && deliveries == 1 && !mp_tutorial_handoff(18));
    uint8_t waiting[0x98] = {0}, using_art[0x98] = {0};
    uint64_t wait_methods[12] = {0}, art_methods[12] = {0};
    uint64_t steps[] = {(uintptr_t)waiting, 0, (uintptr_t)using_art};
    wait_methods[2] = MOD_MAIN_BASE + 0xe5e7d4; wait_methods[11] = MOD_MAIN_BASE + 0xdb8984;
    art_methods[2] = MOD_MAIN_BASE + 0xe5e7d4;
    set_pointer(lesson + 0x38, steps); set_pointer(lesson + 0x40, steps + 3);
    set_pointer(waiting, wait_methods); set_pointer(using_art, art_methods);
    set_pointer(waiting + 0x80, lesson + 0x98);
    assert(accepted_art_step((uintptr_t)lesson, 0) == 0);
    set_pointer(using_art + 0x88, lesson + 0x98);
    assert(accepted_art_step((uintptr_t)lesson, 0) == 2);
    puts("tutorial action hook checks passed");
}
