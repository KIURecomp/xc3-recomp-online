// The battle event hook runs before XC3 enqueues its original report.
#include <assert.h>
#include <stdarg.h>
#include "mp_sync.c"

int mp_on = 1, mp_mode_fr;
static uint8_t world[0x380], directory[0x500], map[0xc0], battle[0x100], manager[0x100], lesson[0x200], actor[0x200];
static uint64_t battle_ptr = (uintptr_t)battle, vtable[4], report_vtable;
static MpParty party;
static Enemy foe = {.handle = 99, .type = 456, .home = {1, 2, 3}};
static MpTutorialAction sent;
static int sends, deliveries, pending, active_foe = 1;
static struct { MpTutorialAction action; int count, fed; } kept;   // what the client keeps of the party's reports
static int rewinds;
static uint8_t floor_block[0x10];                                  // the battle lesson block: +4 the health floor
enum { STEP_SUCCESS_FN = 0x5151, STEP_FINISH_FN = 0x5252 };        // a step's methods, as rt_call sees them
static struct { uint64_t fn, object; } calls[16];                  // the step methods called, in order
static int calls_n, follows_logged, releases_logged;
static uint32_t menu_chr;                                          // the character the Characters menu is on, 0 none
static MpTutorialStep passes[4], shared[16];                       // the party's steps kept here; this game's told
static int passes_n, shared_n;
static MpView view_now;

static void set_pointer(void *p, void *value) { memcpy(p, &value, sizeof value); }
int plat_mem_read(uint64_t p, void *out, size_t n) { if (!p) return 0; memcpy(out, (void *)(uintptr_t)p, n); return 1; }
uint64_t world_rd64(uint64_t p) {
    if (p == MOD_MAIN_BASE + BATTLE) return (uintptr_t)&battle_ptr;
    if (p == MOD_MAIN_BASE + 0x1b4c9c0) return (uintptr_t)&report_vtable;
    if (p == MOD_MAIN_BASE + 0x1b8cad8) return (uintptr_t)floor_block;
    uint64_t value = 0;
    plat_mem_read(p, &value, 8);
    return value;
}
const char *mp_client_name(void) { return "Noah"; }
static uint64_t clock_ns = 1, held;
static const char *logged;   // the last log line's format
uint64_t plat_now_ns(void) { return clock_ns; }
uint64_t input_held(void) { return held; }
void rt_log(const char *format, ...) {
    logged = format;
    follows_logged += strstr(format, "passes here") != NULL;
    releases_logged += strstr(format, "ends at step") != NULL;
}
void mp_client_view(MpView *v) { *v = view_now; }
void mp_client_tutorial_step(uint16_t id, uint16_t step) {
    assert(shared_n < 16);
    shared[shared_n++] = (MpTutorialStep){.tutorial = id, .step = step};
}
int mp_client_tutorial_passed(uint16_t id, uint16_t step, const char *from, char who[MP_NAME]) {
    for (int i = 0; i < passes_n; i++) {
        if (passes[i].tutorial != id || passes[i].step < step || (from && strcmp(from, passes[i].from))) continue;
        if (who) strcpy(who, passes[i].from);
        return 1;
    }
    return 0;
}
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
int mp_client_tutorial_kept(void) { return kept.count != 0; }
void mp_client_tutorial_rewind(uint16_t id) { rewinds++; if (id == kept.action.tutorial) kept.fed = 0; }
int mp_client_tutorial_kept_take(MpTutorialAction *out, uint16_t id, uint16_t step, uint32_t enemy, uint16_t accepted) {
    if (kept.fed >= kept.count || id != kept.action.tutorial || step != kept.action.step || enemy != kept.action.enemy) return 0;
    *out = kept.action;
    kept.fed++;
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
    if (fn == MOD_MAIN_BASE + FN_MENU_CHR) {
        assert(count == 1 && va_arg(args, uint64_t) == (uintptr_t)world + 0x208);
        va_end(args);
        return menu_chr;
    }
    if (fn == STEP_SUCCESS_FN || fn == STEP_FINISH_FN) {
        assert(count == 1 && calls_n < 16);
        calls[calls_n].fn = fn;
        calls[calls_n++].object = va_arg(args, uint64_t);
        va_end(args);
        return 0;
    }
    assert(fn == vtable[3] && va_arg(args, uint64_t) == (uintptr_t)lesson);
    const uint8_t *report = (const uint8_t *)(uintptr_t)va_arg(args, uint64_t);
    assert(world_rd64((uintptr_t)report) == (uintptr_t)&report_vtable + 0x10 && !memcmp(report + 12, sent.payload, sizeof sent.payload));
    va_end(args);
    deliveries++;
    return 0;
}

// The equip lesson in a party (run cont25: three members in lesson 17 step 38 for ten minutes). The accessory screen
// refuses the accessory with reason 0 when the shown character already wears it in that slot, which is how a member's
// game has the character of a holder who did the lesson before. The refusal counts as the lesson's fifth operation,
// once, for a party member only. Any other menu step that takes presses and never moves ends the lesson when the
// Characters menu is on a character another member holds; every other step stays the player's.
static void Check_Menu_Lessons(void) {
    static uint8_t screen[0x3600];
    uint32_t frame[4] = {0}, *reason = &frame[1], done = 4;
    Cpu c = {0};
    c.x[19] = (uintptr_t)screen;
    c.x[29] = (uintptr_t)&frame[3];                      // the handler keeps the reason at x29-8
    set_pointer(screen + 0x3490, world + 0x208);
    memcpy(screen + 0x3428, (uint32_t[]){1}, 4);         // the screen shows Noah
    set_pointer(manager + 0x38, lesson);
    set_pointer(manager + 0xa8, lesson);                 // the lesson is the manager's menu lesson
    manager[0x40] = 17; lesson[0x58] = 38; lesson[0x79] = 0;
    memcpy(lesson + 0x194, &done, 4);
    party.n = 2;
    strcpy(party.m[0].name, "Ann");
    strcpy(party.m[1].name, "Noah");                     // this game's player, the second member
    party.owner[0] = 0;                                  // Ann holds Noah
    Cpu before = c;
#define DONE() (memcpy(&done, lesson + 0x194, 4), done)
    *reason = 4;                                         // another refusal: the game shows its message, nothing counted
    mp_lesson_equip_refused(&c);
    assert(DONE() == 4);
    *reason = 0;
    party.n = 1;                                         // alone: the game is left as it is
    mp_lesson_equip_refused(&c);
    assert(DONE() == 4);
    party.n = 2;
    set_pointer(manager + 0xa8, NULL);                   // no menu lesson runs
    mp_lesson_equip_refused(&c);
    assert(DONE() == 4);
    set_pointer(manager + 0xa8, lesson);
    done = 3;                                            // the lesson is not at the equip yet
    memcpy(lesson + 0x194, &done, 4);
    mp_lesson_equip_refused(&c);
    assert(DONE() == 3);
    done = 4;
    memcpy(lesson + 0x194, &done, 4);
    logged = NULL;
    mp_lesson_equip_refused(&c);
    assert(DONE() == 5 && logged && !memcmp(&c, &before, sizeof c));
    mp_lesson_equip_refused(&c);                         // a second press on the entry counts nothing more
    assert(DONE() == 5 && !lesson[0x79]);

    // The net: twelve presses of A over 30 seconds on a step that does not move, while the Characters menu is on a
    // character another member holds (Noah, Ann's).
    uint64_t g = (uintptr_t)world, tick = 100000000;
    lesson[0x58] = 24;
    for (int run = 0; run < 6; run++) {
        // 0: a party member who presses; 1: one who reads (no presses); 2: the step moves in between; 3: alone;
        // 4: no Characters menu is open (the cooking lesson, 24, at a camp in run cont41); 5: the menu is on Mio,
        // whom this player holds. Only 0 ends the lesson; 4 and 5 say once that the step stays the player's.
        party.n = run == 3 ? 1 : 2;
        party.owner[1] = 1;                              // this player holds Mio
        menu_chr = run == 4 ? 0 : run == 5 ? 2 : 1;
        lesson[0x79] = 0;
        lesson[0x58]++;
        held = 0;
        menu_lesson_release(&c, g, 1);
        logged = NULL;
        int released = releases_logged, stays = 0;
        for (int k = 0; k < (run >= 4 ? 800 : 400); k++, clock_ns += tick) {   // 4 and 5: two stalls, one line
            held = run != 1 && k % 10 == 0 ? 1u << B_A : 0;
            if (run == 2 && k == 200) lesson[0x58]++;
            const char *was = logged;
            menu_lesson_release(&c, g, 1);
            stays += logged != was && strstr(logged, "stays this player's") != NULL;
            if (run == 0 && k < 290) assert(!lesson[0x79]);   // not before 30 s, however many presses
            if (run == 0 && lesson[0x79]) break;
        }
        assert(lesson[0x79] == (run == 0) && releases_logged - released == (run == 0));
        assert(stays == (run >= 4) && !logged == (run >= 1 && run <= 3));
    }
    // Out of the menu the count starts over, and a battle lesson is never ended here.
    party.n = 2;
    menu_chr = 1;
    lesson[0x79] = 0;
    for (int k = 0; k < 400; k++, clock_ns += tick) {
        held = k % 2 ? 1u << B_A : 0;
        menu_lesson_release(&c, g, k % 100 != 0);        // the menu closes for a tick every 10 s
    }
    set_pointer(manager + 0xa8, NULL);
    for (int k = 0; k < 400; k++, clock_ns += tick) {
        held = k % 2 ? 1u << B_A : 0;
        menu_lesson_release(&c, g, 1);
    }
    assert(!lesson[0x79]);
#undef DONE
}

// A battle lesson laid out as lesson 8 ("Try using Agnus Arts!", run cont33): 17 counts Butterfly Blade hits, 25 asks
// whether the leader's Butterfly Blade is recharged, 30 waits for the fight's end, 35 is the end; the rest are cards,
// timers and panels. 19 and 21 are checks of the fight like lesson 7's "Lanz topples the enemy" and "Eunie dazes it".
enum { LESSON_STEPS = 36 };
static uint64_t step_list[LESSON_STEPS], step_objects[LESSON_STEPS][4];
static uint64_t vt_objective[13], vt_check[4], vt_fight_end[4], vt_own[4], vt_end[4];

static void lesson_8(void) {
    vt_objective[2] = MOD_MAIN_BASE + 0xe5e7d4, vt_objective[3] = STEP_FINISH_FN, vt_objective[12] = STEP_SUCCESS_FN;
    vt_check[2] = MOD_MAIN_BASE + 0xd8320c, vt_check[3] = STEP_FINISH_FN;
    vt_fight_end[2] = MOD_MAIN_BASE + 0xe5e404, vt_fight_end[3] = STEP_FINISH_FN;
    vt_own[2] = MOD_MAIN_BASE + 0xe5e3ac, vt_own[3] = STEP_FINISH_FN;          // a timer
    vt_end[2] = MOD_MAIN_BASE + 0xd7cba4, vt_end[3] = MOD_MAIN_BASE + 0xd7cbcc;
    for (int i = 0; i < LESSON_STEPS; i++) {
        uint64_t *vt = i == 17 || i == 25 ? vt_objective : i == 19 || i == 21 ? vt_check : i == 30 ? vt_fight_end :
                       i == LESSON_STEPS - 1 ? vt_end : vt_own;
        step_objects[i][0] = (uintptr_t)vt;
        step_list[i] = (uintptr_t)step_objects[i];
    }
    set_pointer(lesson + 0x38, step_list);
    set_pointer(lesson + 0x40, step_list + LESSON_STEPS);
    set_pointer(manager + 0x38, lesson);
    set_pointer(manager + 0xa8, NULL);
    manager[0x40] = 8;
}

static void set_step(uint32_t step) { memcpy(lesson + 0x58, &step, 4); }
static uint32_t lesson_at(void) { uint32_t step; memcpy(&step, lesson + 0x58, 4); return step; }

static void follow_for(Cpu *c, const MpPose *me, uint64_t ms) {
    for (uint64_t t = 0; t < ms; t += 100, clock_ns += 100000000) lesson_follow(c, (uintptr_t)world, me);
}

// Bea's and Cal's games hold Taion and Sena; Mio is Ann's. Their lesson 8 sat at step 25 for 18 minutes: the
// recharge it asks about is of their leader's Butterfly Blade, which Taion and Sena do not have.
static void Check_Lesson_Follow(void) {
    lesson_8();
    memset(&story, 0, sizeof story);
    passes_n = calls_n = follows_logged = 0;
    floor_block[4] = 10;
    Cpu c = {0};
    MpPose me = {.map = 18, .flags = MP_POSE_BATTLE};
    set_step(25);
    follow_for(&c, &me, 10000);
    assert(lesson_at() == 25 && !calls_n && !follows_logged);   // no member passed it: lesson_release's case
    // Ann's game passed 25. The Art count step 17 first gets 2 s to pass on her Art reports.
    passes[passes_n++] = (MpTutorialStep){.from = "Ann", .tutorial = 8, .step = 25};
    set_step(17);
    follow_for(&c, &me, 1500);
    assert(lesson_at() == 17 && !calls_n);
    follow_for(&c, &me, 1000);
    // As the lesson passes it: the objective's success ticks its panel line, then its finish, then the next step.
    assert(lesson_at() == 18 && calls_n == 2 && follows_logged == 1);
    assert(calls[0].fn == STEP_SUCCESS_FN && calls[1].fn == STEP_FINISH_FN && calls[0].object == step_list[17] && calls[1].object == step_list[17]);
    follow_for(&c, &me, 10000);
    assert(lesson_at() == 18 && calls_n == 2);                  // a tips card is the player's own to close
    set_step(19);                                               // the topple and daze checks: no panel line of their own
    follow_for(&c, &me, 2500);
    set_step(21);
    follow_for(&c, &me, 2500);
    assert(lesson_at() == 22 && calls_n == 4 && calls[2].fn == STEP_FINISH_FN && calls[2].object == step_list[19] &&
           calls[3].object == step_list[21] && follows_logged == 3);
    set_step(25);                                               // the recharge
    follow_for(&c, &me, 2500);
    assert(lesson_at() == 26 && calls_n == 6 && calls[4].fn == STEP_SUCCESS_FN && calls[4].object == step_list[25]);
    assert(floor_block[4] == 10);                               // the fight's end is still ahead: the lesson lifts it itself
    set_step(30);                                               // Ann's lesson passed 25 only
    follow_for(&c, &me, 10000);
    assert(lesson_at() == 30 && calls_n == 6);
    passes[0].step = MP_LESSON_ENDED;                           // then it ended
    follow_for(&c, &me, 2500);
    assert(lesson_at() == 31 && calls_n == 7 && calls[6].fn == STEP_FINISH_FN && calls[6].object == step_list[30]);
    assert(floor_block[4] == 0 && follows_logged == 5);         // nothing ahead waits on the fight
    // A member who reaches the step later still passes it; not out of a fight, in a menu lesson or another lesson.
    set_step(25);
    me.flags = 0;
    follow_for(&c, &me, 5000);
    me.flags = MP_POSE_BATTLE;
    set_pointer(manager + 0xa8, lesson);
    follow_for(&c, &me, 5000);
    set_pointer(manager + 0xa8, NULL);
    manager[0x40] = 9;
    follow_for(&c, &me, 5000);
    assert(lesson_at() == 25 && calls_n == 7);
    manager[0x40] = 8;
    follow_for(&c, &me, 2500);
    assert(lesson_at() == 26 && calls_n == 9 && follows_logged == 6);
}

// What this game tells the party of its own lesson 8 (the holder's side).
static void Check_Lesson_Share(void) {
    lesson_8();
    memset(&story, 0, sizeof story);
    shared_n = 0;
    uint64_t g = (uintptr_t)world;
    set_step(0);
    lesson_share(g);
    assert(!shared_n);
    set_step(3);
    lesson_share(g);
    lesson_share(g);
    set_step(26);                                               // 25 passed in this frame, and 18 to 24
    lesson_share(g);
    assert(shared_n == 2 && shared[0].tutorial == 8 && shared[0].step == 2 && shared[1].step == 25);
    set_step(2);                                                // a lost fight starts the lesson over
    lesson_share(g);
    set_step(9);
    lesson_share(g);
    assert(shared_n == 3 && shared[2].step == 8);
    set_pointer(manager + 0x38, NULL);                          // given up with the fight's steps ahead: no end
    lesson_share(g);
    assert(shared_n == 3);
    set_pointer(manager + 0x38, lesson);
    set_step(32);
    lesson_share(g);
    set_step(34);
    lesson_share(g);
    set_pointer(manager + 0x38, NULL);                          // gone on its last timers: it ended
    lesson_share(g);
    lesson_share(g);
    assert(shared_n == 6 && shared[3].step == 31 && shared[4].step == 33 && shared[5].tutorial == 8 && shared[5].step == MP_LESSON_ENDED);
    lesson_8();
    set_pointer(manager + 0xa8, lesson);                        // a menu lesson is each player's own
    set_step(5);
    lesson_share(g);
    set_pointer(manager + 0x38, NULL);
    lesson_share(g);
    assert(shared_n == 6);
}

// Ann finished lesson 8 and came back to fight Bea's copy of the enemy (cont33): she is in this fight, but nothing she
// does passes Bea's step any more.
static void Check_Lesson_Release(void) {
    lesson_8();
    memset(&party, 0, sizeof party);
    memset(party.owner, -1, sizeof party.owner);
    party.n = 2;
    strcpy(party.m[0].name, "Ann");
    strcpy(party.m[1].name, "Noah");                            // this game's player
    party.m[0].current = party.m[1].current = -1;
    party.owner[1] = 0;                                         // Mio
    party.owner[3] = 1;                                         // Taion
    memset(&view_now, 0, sizeof view_now);
    view_now.party = party;
    view_now.peers_n = 1;
    strcpy(view_now.peers[0].name, "Ann");
    view_now.peers[0].pose = (MpPose){.map = 18, .story = 1005, .flags = MP_POSE_BATTLE};
    MpPose me = {.map = 18, .flags = MP_POSE_BATTLE};
    Cpu c = {0};
    passes_n = releases_logged = 0;
    floor_block[4] = 10;
    lesson[0x79] = 0;
    set_step(25);
    for (int k = 0; k < 400; k++, clock_ns += 100000000) lesson_release(&c, (uintptr_t)world, &me);
    assert(!lesson[0x79] && floor_block[4] == 10);              // Ann's lesson may still pass the step
    passes[passes_n++] = (MpTutorialStep){.from = "Ann", .tutorial = 8, .step = 30};
    for (int k = 0; k < 400; k++, clock_ns += 100000000) lesson_release(&c, (uintptr_t)world, &me);
    assert(!lesson[0x79]);                                      // passed further, not ended: still hers to report
    passes[0].step = MP_LESSON_ENDED;
    for (int k = 0; k < 190; k++, clock_ns += 100000000) lesson_release(&c, (uintptr_t)world, &me);
    assert(!lesson[0x79]);
    for (int k = 0; k < 30; k++, clock_ns += 100000000) lesson_release(&c, (uintptr_t)world, &me);
    assert(lesson[0x79] == 1 && floor_block[4] == 0 && releases_logged == 1);
    lesson[0x79] = 0;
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

    // The holder finished the lesson and went on. Its two step 19 reports are kept, from its own enemy on its map;
    // nothing is queued. This game reaches the lesson later with its own copy of the encounter.
    kept.action = sent;
    kept.action.map = 7; kept.action.nth = 3; kept.action.home[0] = 50;
    kept.count = 2;
    memset(&story, 0, sizeof story);
    rewinds = 0;
    me.flags = MP_POSE_BATTLE;
    lesson[0x58] = 17;
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    assert(deliveries == 1 && rewinds == 1);   // the lesson's run begins; another enemy type hears nothing
    foe.type = 456;
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    assert(deliveries == 1);                   // tips cards before the step: the reports wait
    lesson[0x58] = 19;
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    assert(deliveries == 3 && kept.fed == 2 && rewinds == 1 && !pending);   // each report once
    kept.count = 3;                            // one more arrives while this game is on the step
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    assert(deliveries == 4);
    lesson[0x58] = 20;
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    set_pointer(manager + 0x38, NULL);         // an unreadable lesson during the battle is not a new run
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    set_pointer(manager + 0x38, lesson);
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    assert(deliveries == 4 && rewinds == 1);
    lesson[0x58] = 2;                          // the fight was lost and the lesson starts over
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    assert(deliveries == 4 && rewinds == 2 && !kept.fed);
    lesson[0x58] = 19;
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    assert(deliveries == 7 && rewinds == 2);
    me.flags = 0;                              // the lesson ended with its battle; its next run hears them again
    set_pointer(manager + 0x38, NULL);
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    assert(!mp_tutorial_handoff(18));
    me.flags = MP_POSE_BATTLE;
    set_pointer(manager + 0x38, lesson);
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    lesson_receive(&c, (uintptr_t)world, &me, 0);
    assert(deliveries == 10 && rewinds == 3 && sends == 1);
    me.flags = 0;
    lesson_receive(&c, (uintptr_t)world, &me, 0);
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
    Check_Menu_Lessons();
    Check_Lesson_Follow();
    Check_Lesson_Share();
    Check_Lesson_Release();
    puts("tutorial action hook checks passed");
}
