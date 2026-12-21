// Multiplayer story events, tutorials, character builds and save protection (mp_game.h).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "input.h"
#include "input_map.h"
#include "layout.h"
#include "mp_game.h"
#include "platform/platform.h"
#include "world.h"

#define BUILD_OUT_NS    250000000ull    // rate-limit outbound build scans to ~4 Hz unless roster changed
#define BUILD_HELD_NS   500000000ull    // no build tick for this long: a menu or a scene held the game
#define JOIN_TIMEOUT_NS 5000000000ull   // max wait for a peer's event to start in our story before reverting
#define CATCH_UP_NS 3000000000ull       // between attempts to catch up with a party member who went on
#define STEPS_GRACE_NS 20000000000ull   // how long the leader's main-story purpose is ahead before a member's game follows it
#define STEPS_ALL_NS 120000000000ull    // ... and before it follows through every task type (a talk too), not the safe ones only
#define STEPS_NEAR 10                   // story points the leader may be ahead for that without this game having seen it level
#define QUESTS_NS 2000000000ull         // between reads of this game's finished quests (mp_client_quests)
#define BACK_IDLE_NS 6000000000ull      // with no quest left to follow for this long, a game a quest scene moved goes back
#define BACK_FAR_M 200.0f               // farther than this from where it was, or on another map, it travels back
#define JOIN_ASK_NS 500000000ull        // after this long the follower's quest step is finished for it
#define SCENE_ASK_NS 1500000000ull      // after this long a joined scene that no quest or gimmick starts is asked by name
#define SCENE_CATCH_NS 30000000000ull   // a scene asked to catch up with a member is asked again after this long
#define LINK_GAP_NS 1000000000ull       // the field this long after an asked scene ended, its link is asked for (story_link)
#define LINK_HOLD_NS 5000000000ull      // scene_catch_up waits this long after a scene was asked for
#define LINK_WAIT_NS 60000000000ull     // a link not asked for this long after its scene ended is left alone
#define MEMBER_EVENTS 16                // events of party members' games kept (story.member_ev)
#define MEMBER_EVENTS_NS 600000000000ull   // and for how long they count as played
// One press of the skip button for a starter who left the scene: a release of SKIP_GAP_NS, then the button held for the
// rest of SKIP_PULSE_NS. A field event's skip wants a longer hold than a movie's: in run cont64 holds of 1.75 s ended
// ev03110100 in 3.9 s but left fev03105010 (scene 15064) playing for all 20 s of them, and in run cont69 holds of 5 s
// left it playing for 29 s, where an unbroken hold ended it after 5.7 to 7.8 s (runs cont64 and cont69, the starter's
// and the solo player's games).
#define SKIP_PULSE_NS 12000000000ull
#define SKIP_GAP_NS 250000000ull
#define SKIP_FOLLOW_NS 20000000000ull   // a scene still playing after this many presses is the local player's again
#define LEFT_REPORT_NS 20000000000ull   // a followed scene still playing this long after its starter left it unskipped

typedef struct {
    uint8_t ask[0x400];
    uint8_t before[FLAGS_END - FLAGS_1BIT];   // the game's flags when this run of story events began
    uint8_t played, presses, done, with_joined, join_active, join_restore, skipping;
    uint8_t join_asked;            // this join already finished the follower's quest step, or asked for its scene
    uint64_t scene_asked;          // when this join asked the event system for the member's scene (scene_ask)
    char scene_name[64];           // the name it asked for, kept while the request may still read it
    uint8_t skip_over;             // the skip presses for this event are used up: its controls stay the local player's
    uint64_t skip_at;              // since when this game presses the skip button for a starter who left the event
    uint64_t left_at;              // since when the member this game follows is out of the event, which they did not skip
    uint8_t left_told;             // that was reported for this event
    uint32_t together_id;          // the event this game last played together with the member it follows
    uint32_t purpose[2];           // this game's main-story purposes, as quest_main last read them in the field
    uint64_t steps_at;             // since when the leader's purposes differ from this game's at the same story point
    uint64_t behind_at;            // since when the leader's purposes differ from this game's, the leader level or ahead
    uint64_t quests_at;            // the last read of this game's finished quests
    // Where the first scene quests_follow started took this game from, and since when no quest is left to follow.
    uint64_t back_at, back_idle;
    uint32_t back_map;
    float back_pos[3];
    struct { char name[MP_NAME]; uint32_t event; uint16_t level; } seen[MP_SEEN];   // level: the story point this game last shared with them
    uint16_t level_point;          // this game's story point when the levels were last carried
    uint64_t catch_at;             // the last attempt to catch up with a member who went on
    uint64_t catch_scene_at;       // when scene_catch_up last looked at the scene of catch_scene_point
    uint32_t catch_scene_point;    // the story point of the scene scene_catch_up last asked for or left alone
    // The event that the scene this game last asked for links to (scene_request, mp_event_link), asked for in turn
    // once that scene has ended (story_link).
    uint32_t link_after, link_to;  // the asked scene's id and its link's, until the scene ends
    uint64_t link_req_at;          // when the scene was asked for
    uint64_t link_due;             // when it ended, while its link is yet to be asked for (0: none)
    char link_name[64];
    struct { uint32_t id; uint64_t ns; } member_ev[MEMBER_EVENTS];   // events party members' games played lately
    uint8_t member_evs;
    char with[MP_NAME], last[MP_NAME];
    char followed[MP_NAME];   // whose scenes this game followed last, until the two games' results are compared
    uint16_t point, last_point, was_btn, replay_buttons;
    uint16_t ring[MP_STORY_RING];
    float pre_pos[3], pre_yaw;
    uint8_t has_pre;
    float join_pos[3], join_prev_pos[3], join_prev_yaw;
    uint32_t join_map, join_body, last_id, set;
    uint32_t join_event;           // the member's event this game was brought to them for
    uint8_t join_kind;             // its kind under the party rule (MP_EV_*)
    uint32_t join_talk;            // the talk purpose of this game's quest whose scene it is (talk_step), 0 none
    MpTalkSeen talk_seen;          // the talk purposes whose scene this game played with a member or by the catch-up
    uint64_t wait_at, join_at, entered_at, previous_exit;
    struct { uint32_t id; uint64_t ns; } finished[MP_STORY_RING];
    uint8_t finishes;
    // What the game saw while its last event played, logged as it ends (mp_story_share): the buttons of its last
    // frame, whether they were another member's (taken), whom this game followed, and in how many ticks X was held.
    uint16_t end_held;
    uint8_t end_took;
    char end_with[MP_NAME];
    uint32_t end_ticks, end_x_ticks;
    int ticks, tut_fought, tut_asked;
    uint32_t tutorial_handoff_map;
    int tutorial_battle;
    uint16_t lesson_id, lesson_step;   // the lesson run the kept party reports are counted against, 0 for none
    uint16_t shared_id, shared_step;   // the battle lesson whose progress lesson_share tells the party, and its step
    uint8_t shared_tasks;              // a step of it from shared_step on waits for the fight (lesson_tasks_left)
    uint32_t follow_key;               // lesson id << 16 | step: the step lesson_follow watches, and since when
    uint64_t follow_since;
    struct {
        char event[64];                // the event on standby here, "" none
        uint8_t named;                 // a GMK_Event row names it: an event gimmick plays it
        uint8_t said;                  // the log lines already given for it (GIMMICK_SAID_*)
        uint32_t row;                  // the GMK_Event row of this game's gimmick for it, 0 none loaded yet
        uint64_t looked;               // when its gimmick was last looked for
        uint64_t since;                // since when the leader stands at its spot (mp_gimmick_due), 0 not there
        float at[3];                   // where the leader stopped there
        uint64_t asked;               // when this game asked its gimmick to start it, 0 not since the leader came
    } gimmick;
    struct {
        char name[64];                 // the event of the request the gimmick event manager holds, "" none
        uint64_t since;                // since when it is held in a free field (mp_access_gate)
        uint64_t held;                 // since when it is held at all
        uint64_t said;                 // when a press it kept from the access points was last logged
    } gate;
} StoryState;

typedef struct {
    uint8_t got[MP_BUILD_DATA];
    MpParty last;
    int again;
    uint64_t last_out_ns, hero_rebuild_ns;
    char owner_name[MP_BUILDS][MP_NAME];
    MpBuildGate gate;             // since when each slot has the holder it has: a build waits for a settled roster
    uint64_t battle_ns, check_ns; // when this game's battle began (0 outside one) and palettes_check last looked
    uint8_t back[MP_BUILDS];      // the slot came back to this player: its palette is still to be found right
    uint8_t tries[MP_BUILDS];     // palette rebuilds of the slot in this battle
    uint8_t said[MP_BUILDS];      // findings about the slot's palette this battle's log already has (PAL_SAID_*)
    uint64_t empty_ns[MP_BUILDS]; // mp_palette_empty's memory of the slot in this battle
    uint64_t ran_ns;              // when mp_builds_share last ran through
} BuildsState;

static StoryState story;
static BuildsState builds;

static int story_wait_hud;   // 1 while an event waits for party members; the menu thread reads it

static PlatMutex build_lock = PLAT_MUTEX_INIT;
static uint8_t own[MP_BUILDS][MP_BUILD_BYTES], own_chr[MP_BUILDS], swapped;
// The holder's build last written over the record of a character another member holds, and that character's id (0
// none): what the record held before this game's menus could change it (mp_build_edits).
static uint8_t written[MP_BUILDS][MP_BUILD_BYTES], written_chr[MP_BUILDS];
static _Alignas(16) uint8_t peer_craft[MP_BUILDS][MP_CRAFT_SLOTS][MP_CRAFT_BYTES];
static uint8_t peer_craft_mask[MP_BUILDS];
static int own_hero;
static uint64_t build_data;
static int hero_swapped, hero_locked_flag;
// The Hero in this game's party when this file last read or wrote the slot (party_hero_locked), -1 not known yet, and
// the Hero a story command took out of it (check_story_hero_locked), -1 none: that one is not put back while the
// holder's build still names it (mp_builds_share).
static int hero_seen = -1, story_hero_from = -1;
static int saving, rewarding, builds_out, party_out, restore_pending;

int mp_game_story_wait(void) { return __atomic_load_n(&story_wait_hud, __ATOMIC_RELAXED); }

// ---- tutorials

static uint64_t active_lesson(uint64_t g, uint16_t *id, uint16_t *step) {
    uint64_t manager = mp_game_system(g, SYS_TUTORIAL);
    uint64_t lesson = manager ? world_rd64(manager + 0x38) : 0;
    if (!lesson || !plat_mem_read(manager + 0x40, id, sizeof *id) || !plat_mem_read(lesson + 0x58, step, sizeof *step)) return 0;
    return lesson;
}

// A tips card or a message window of this game's lesson is on screen: the lesson's UI (lesson+0x80) has bit 3 of +0xb8
// (the card, tested by the card wait main+0xe5e794 and the lambda main+0xda4600) or bit 0 or 1 of +0xb9 (a message
// window or box, main+0xda46ec and main+0xe5e724). The player closes it with A.
int mp_lesson_ui_open(uint64_t g) {
    uint16_t id = 0, step = 0;
    uint64_t lesson = active_lesson(g, &id, &step), ui = lesson ? world_rd64(lesson + 0x80) : 0;
    uint8_t bits[2] = {0, 0};
    return ui && plat_mem_read(ui + 0xb8, bits, sizeof bits) && ((bits[0] & 8) || (bits[1] & 3));
}

// Match XC3's encounter by enemy type, home and ordinal. A support Art can target an ally.
static void lesson_target(MpTutorialAction *action, const Enemy *enemy) {
    action->enemy = enemy->type;
    action->nth = enemy->nth;
    memcpy(action->home, enemy->home, sizeof action->home);
}

static int lesson_enemy(Cpu *c, uint64_t g, MpTutorialAction *action, uint32_t target) {
    Enemy enemies[ENEMY_MAX];
    int count = mp_enemies(g, enemies, ENEMY_MAX), found = -1;
    for (int i = 0; i < count; i++) {
        const Enemy *e = &enemies[i];
        if (!mp_actor_in_player_battle(mp_battle_actor(c, e->handle))) continue;
        if (found < 0 || e->handle == target) found = i;
        if (e->handle == target) break;
    }
    if (found < 0) return 0;
    lesson_target(action, &enemies[found]);
    return 1;
}

void mp_tutorial_action(Cpu *c) {
    if (!mp_on) return;
    uint32_t type = 0, handle = 0, target = 0;
    uint64_t actor = c->x[19], report = c->x[1];
    if (!report || !plat_mem_read(report + 8, &type, 4) || type < 10000 || type > 10003) return;
    uint64_t battle = world_rd64(world_rd64(MOD_MAIN_BASE + BATTLE));
    uint64_t world = battle ? world_rd64(battle + 8) : 0;
    if (!world || !actor || !plat_mem_read(actor + 0xd0, &handle, 4) || !handle) return;
    Cpu native = *c;
    c = &native;
    uint64_t g = world - 0x208;
    MpTutorialAction action = {.type = (uint16_t)type};
    if (!mp_in_battle_now(g) || !active_lesson(g, &action.tutorial, &action.step) ||
        mp_leader_handle(g) != handle || mp_battle_actor(c, handle) != actor) return;
    MpStatus status;
    mp_client_status(&status);
    int mine = mp_me_in(&status.party), slot = 0;
    if (mine < 0 || status.party.n < 2) return;
    while (slot < MP_CHARS && (status.party.owner[slot] != mine || mp_body_of(g, slot) != handle)) slot++;
    if (slot == MP_CHARS) return;
    uint64_t map = world_rd64(world_rd64(g + 0x1a8) + 0x4c8);
    if (!map || !plat_mem_read(map + 0xb8, &action.map, 4) || !action.map || !plat_mem_read(actor + TARGET, &target, 4) ||
        !lesson_enemy(c, g, &action, target)) return;
    action.slot = (uint8_t)slot;
    action.story = (uint16_t)rt_call(c, MOD_MAIN_BASE + FN_STORY, 1, world);
    static const uint8_t sizes[] = {0, 1, 5, 6};
    if (sizes[type - 10000] && !plat_mem_read(report + 12, action.payload, sizes[type - 10000])) return;
    MpOut out = {0};
    mp_tutorial_action_put(&out, &action);
    mp_client_send(MP_TUTORIAL_ACTION, &out);
}

static uint16_t accepted_art_step(uint64_t lesson, uint16_t step) {
    uint64_t steps = world_rd64(lesson + 0x38), end = world_rd64(lesson + 0x40);
    if (!steps || end <= steps || (end - steps) / 8 > UINT16_MAX || step >= (end - steps) / 8) return step;
    uint64_t objective = world_rd64(steps + 8u * step), methods = world_rd64(objective);
    // This predicate accepts either a full Talent Art gauge or an Art already accepted by the battle system.
    if (!methods || world_rd64(methods + 0x10) != MOD_MAIN_BASE + 0xe5e7d4 || world_rd64(methods + 0x58) != MOD_MAIN_BASE + 0xdb8984) return step;
    uint64_t counter = world_rd64(objective + 0x80);
    for (unsigned i = step + 1; counter && i < (end - steps) / 8; i++) {
        objective = world_rd64(steps + 8u * i);
        methods = world_rd64(objective);
        if (!methods || world_rd64(methods + 0x10) != MOD_MAIN_BASE + 0xe5e7d4) continue;
        if (world_rd64(objective + 0x80) == counter || world_rd64(objective + 0x88) == counter || world_rd64(objective + 0x90) == counter) return (uint16_t)i;
        break;
    }
    return step;
}

int mp_tutorial_handoff(uint32_t map) {
    return map && map == story.tutorial_handoff_map;
}

// Lets the local lesson hear one report of a party member. The native battle never executes the hit a second time.
static void lesson_report(Cpu *c, uint64_t lesson, const MpTutorialAction *action) {
    struct { uint64_t vtable; uint32_t type; uint8_t payload[12]; } report = {
        .vtable = world_rd64(MOD_MAIN_BASE + 0x1b4c9c0) + 0x10, .type = action->type
    };
    memcpy(report.payload, action->payload, sizeof action->payload);
    rt_call(c, world_rd64(world_rd64(lesson) + 0x18), 2, lesson, (uint64_t)(uintptr_t)&report);
}

// A lesson only counts the Arts of one character, and holds the enemy at 10% HP until its steps are done. The
// character's holder reports its actions to the party. A member in the holder's fight hears them from the live
// queue, matched by lesson, step, story point and enemy instance. A member who reaches the step later, alone with
// its own copy of the encounter, hears the kept ones, matched by lesson, step and enemy type. Kept reports replay
// as soon as the local lesson is on their step, without waiting for a live one: each is an action the holder
// really performed on that step, and the client counts every report at most once for a run of the lesson
// whichever way it arrives. The cost: in a fight repeated together with the holder, the member's lesson passes
// such a step on the holder's earlier actions, before the holder repeats them.
static void lesson_receive(Cpu *c, uint64_t g, const MpPose *me, int staged) {
    int battle = (me->flags & MP_POSE_BATTLE) != 0;
    if (!battle && story.tutorial_battle) mp_client_tutorial_take(NULL, 0, 0, 0, 0, NULL, 0);
    story.tutorial_battle = battle;
    if (battle || story.tutorial_handoff_map != me->map) story.tutorial_handoff_map = 0;
    int live = mp_client_tutorial_pending(), kept = mp_client_tutorial_kept();
    if (!live && !kept) return;
    uint16_t id = 0, step = 0;
    uint64_t lesson = active_lesson(g, &id, &step);
    // A lesson that starts, or starts over after a lost fight (its step goes back), hears the kept reports again.
    // Within one run a report is never replayed. A lesson missing during a battle is not taken for its end.
    if (lesson) {
        if (id != story.lesson_id || step < story.lesson_step) mp_client_tutorial_rewind(id);
        story.lesson_id = id;
        story.lesson_step = step;
    }
    else if (!battle) story.lesson_id = 0;
    if (!battle) {
        if (!live) return;
        if (staged || story.played) story.tutorial_handoff_map = me->map;
        if (!lesson && !mp_tutorial_handoff(me->map)) mp_client_tutorial_take(NULL, 0, 0, 0, 0, NULL, 0);
        return;
    }
    if (!lesson) return;
    uint16_t point = (uint16_t)rt_call(c, MOD_MAIN_BASE + FN_STORY, 1, g + 0x208);
    uint16_t accepted = accepted_art_step(lesson, step);
    Enemy enemies[ENEMY_MAX];
    int count = mp_enemies(g, enemies, ENEMY_MAX);
    for (int i = 0; i < count; i++) {
        if (!mp_actor_in_player_battle(mp_battle_actor(c, enemies[i].handle))) continue;
        MpTutorialAction target = {0}, action;
        lesson_target(&target, &enemies[i]);
        while (live && mp_client_tutorial_take(&action, me->map, point, id, step, &target, accepted)) lesson_report(c, lesson, &action);
        while (kept && mp_client_tutorial_kept_take(&action, id, step, target.enemy, accepted)) lesson_report(c, lesson, &action);
    }
}

// ---- following the party through a battle lesson
//
// A battle lesson runs on every member's game, and many of its steps wait for what one character does or for the
// fight: an Art of Mio's; her Arts gauge recharged (lesson 8 step 25 asks whether the leader's Butterfly Blade is
// ready, main+0x19f31c, which on a game whose leader is another member's character it never is); the enemy toppled
// and dazed by orders to Lanz and Eunie (lesson 7); the fight won. On a member's game that does not hold the
// character, the character is the holder's puppet, and the enemy is held at a tenth of its health until the steps are
// done. Each game therefore tells the party the furthest step of its battle lesson that it passed and, once the
// lesson's own last steps ran, that it ended (lesson_share); a step of those kinds that another member passed passes
// here too (lesson_follow).
//
// The lesson's update (main+0xe559a8) calls the current step's update (vtable +0x10). When that returns 1 it calls the
// step's finish (vtable +0x18), adds 1 to the step at lesson+0x58 and goes on to the next step in the same frame.
#define STEP_OBJECTIVE 0xe5e7d4ull   // a task with a panel line: its test (vtable +0x58), then +0x60 ticks the line
#define STEP_CHECK     0xd8320cull   // a check of the lesson's own (a lambda), such as "the enemy is toppled"
#define STEP_FIGHT_END 0xe5e404ull   // waits until the world's state word (+0xe8) has none of its bits (0x40: a fight)
#define LESSON_STEPS_MAX 0x1000

// What a lesson step waits for: the update above that it has, or 0 for a step that is the local player's or passes on
// its own (a tips card, a timer, a panel, a voice line, a menu operation, the approach, the weapon draw) and for the
// lesson's last step, its end. `object` gets the step.
static uint64_t lesson_step(uint64_t lesson, uint32_t step, uint64_t *object) {
    uint64_t steps = world_rd64(lesson + 0x38), end = world_rd64(lesson + 0x40);
    if (!steps || end <= steps || (end - steps) / 8 > LESSON_STEPS_MAX || step + 1 >= (end - steps) / 8) return 0;
    uint64_t at = world_rd64(steps + 8ull * step), methods = at ? world_rd64(at) : 0, update = methods ? world_rd64(methods + 0x10) : 0;
    if (object) *object = at;
    if (update == MOD_MAIN_BASE + STEP_OBJECTIVE || update == MOD_MAIN_BASE + STEP_CHECK || update == MOD_MAIN_BASE + STEP_FIGHT_END)
        return update - MOD_MAIN_BASE;
    return 0;
}

// Whether a step from `step` on waits on the fight; 1 too while the steps cannot be read.
static int lesson_tasks_left(uint64_t lesson, uint32_t step) {
    uint64_t steps = world_rd64(lesson + 0x38), end = world_rd64(lesson + 0x40);
    if (!steps || end <= steps || (end - steps) / 8 > LESSON_STEPS_MAX) return 1;
    for (uint32_t i = step; i < (end - steps) / 8; i++)
        if (lesson_step(lesson, i, NULL)) return 1;
    return 0;
}

// The active lesson unless it is the menu lesson (the manager's menu block holds it, menu_lesson): those are each
// player's own.
static uint64_t battle_lesson(uint64_t g, uint16_t *id, uint16_t *step) {
    uint64_t lesson = active_lesson(g, id, step);
    return lesson && world_rd64(mp_game_system(g, SYS_TUTORIAL) + 0xa8) != lesson ? lesson : 0;
}

// The health floor a battle lesson holds its enemy at: the byte at +4 of the block at main+0x1b8cad8, which the HP
// floor getter (main+0x2063b0) reads while a lesson exists. The lesson's own release step writes 0 there
// (main+0x19f2e8).
static void lesson_floor_lift(void) {
    uint64_t block = world_rd64(MOD_MAIN_BASE + 0x1b8cad8);
    if (block) *(uint8_t *)(uintptr_t)(block + 4) = 0;
}

// Tells the party how far this game's battle lesson came: at each move of its step, the step before the new one. A
// lesson is gone when the manager ends it after its last step (main+0xe634cc) and when a lost fight or lesson_release
// gives it up. In every battle lesson the steps after the last one that waits on the fight include a timer, which
// takes frames, so a lesson last seen past that step ended; one last seen with such a step ahead was given up, and is
// not told as ended.
static void lesson_share(uint64_t g) {
    uint16_t id = 0, step = 0;
    uint64_t lesson = battle_lesson(g, &id, &step);
    if (!lesson || id != story.shared_id) {
        if (story.shared_id && !story.shared_tasks) mp_client_tutorial_step(story.shared_id, MP_LESSON_ENDED);
        story.shared_id = lesson ? id : 0;
        story.shared_step = 0;
        story.shared_tasks = lesson ? (uint8_t)lesson_tasks_left(lesson, 0) : 0;
    }
    if (!lesson || step == story.shared_step) return;
    if (step > story.shared_step) mp_client_tutorial_step(id, (uint16_t)(step - 1));
    story.shared_step = step;   // back too: a lost fight starts the lesson over, and its steps are told again
    story.shared_tasks = (uint8_t)lesson_tasks_left(lesson, step);
}

#define LESSON_FOLLOW_NS (2ull * SEC_NS)   // a step another member passed gets this long to pass here on its own

// A step of this game's battle lesson that waits on the fight, and that another party member's lesson passed or ended
// after, passes here as the lesson passes it: an objective ticks its panel line by its own success method, then the
// step's finish runs and the lesson goes to the next step, whose update the game runs in its next frame. The step
// first gets LESSON_FOLLOW_NS to pass on its own, on the holder's Art reports (lesson_receive) or this player's play.
// The steps members passed stay for the session, like their Art reports: a member who reaches the step later, in its
// own copy of the fight, passes it too. Once no step ahead waits on the fight, the health floor is lifted as
// lesson_release lifts it (the lesson's own release step, which comes before the wait for the fight's end, has
// lifted it already).
static void lesson_follow(Cpu *c, uint64_t g, const MpPose *me) {
    uint16_t id = 0, step = 0;
    uint64_t now = plat_now_ns(), lesson = (me->flags & MP_POSE_BATTLE) ? battle_lesson(g, &id, &step) : 0;
    uint32_t key = lesson ? (uint32_t)id << 16 | step : 0;
    if (key != story.follow_key) {
        story.follow_key = key;
        story.follow_since = now;
        return;
    }
    uint64_t object = 0, kind = lesson ? lesson_step(lesson, step, &object) : 0;
    char who[MP_NAME] = "";
    if (!kind || !object || mp_elapsed_ns(now, story.follow_since) < LESSON_FOLLOW_NS || !mp_client_tutorial_passed(id, step, NULL, who))
        return;
    // A check that waits for this game's tips card or message window to close (lesson 10 steps 72 and 74, the "About
    // Chain Arts" card and "Select Next Order") is this player's: passed for them, it left the card over Bea's Chain
    // Attack in run cont45, and the Chain Attack waited for good.
    if (kind == STEP_CHECK && mp_lesson_ui_open(g)) return;
    // Only an objective's vtable reaches +0x60; the other kinds end at their finish.
    uint64_t methods = world_rd64(object), finish = world_rd64(methods + 0x18);
    uint64_t success = kind == STEP_OBJECTIVE ? world_rd64(methods + 0x60) : 0;
    if (!finish || (kind == STEP_OBJECTIVE && !success)) return;
    if (kind == STEP_OBJECTIVE) rt_call(c, success, 1, object);
    rt_call(c, finish, 1, object);
    uint32_t next = (uint32_t)step + 1;
    memcpy((void *)(uintptr_t)(lesson + 0x58), &next, sizeof next);
    int last = !lesson_tasks_left(lesson, next);
    if (last) lesson_floor_lift();
    rt_log("mp: lesson %u step %u passes here: %s passed it (%s, %.1f s on it here%s)", id, step, who,
           kind == STEP_OBJECTIVE ? "a task" : kind == STEP_CHECK ? "a check of the fight" : "the wait for the fight's end",
           (double)mp_elapsed_ns(now, story.follow_since) / (double)SEC_NS, last ? "; nothing ahead waits on the fight, the health floor is lifted" : "");
}

#define LESSON_RELEASE_NS (20ull * SEC_NS)   // a lesson step nobody can complete for this long is ended

// A battle lesson counts the arts of one character (Noah's in chapter 1, Mio's Butterfly Blade in chapter 2) and holds
// its enemy at a tenth of its health until its steps are done. A party member who does not hold that character
// finishes it only on the reports of the member who does (lesson_receive). Which character a step needs is not known
// here, so the step waits while any other member who holds a playable character (mp_lesson_waits) is in this fight,
// at this story point or behind it. When none is (they are further in the story, on another map, or out of the fight;
// or the story has taken the lesson's character from everyone, as chapter 2 takes Noah) and the step has not moved for
// LESSON_RELEASE_NS, the lesson ends. A member whose own run of this lesson ended (lesson_share told so) does not count
// as in this fight: the battle they are in near this game is another one, and nothing they do passes this step. A
// member who alone holds playable characters is the one to do it, and keeps it. This is the net under lesson_follow,
// for a step no member passed.
// The lesson's own last step sets the byte at lesson+0x79 (main+0xd7cba4); the tutorial manager then marks the lesson
// done, closes its panel and frees the controls (main+0xe634cc). The health floor is lifted with it
// (lesson_floor_lift), as the lesson's own release point does.
static void lesson_release(Cpu *c, uint64_t g, const MpPose *me) {
    static MpView view;
    static uint64_t since, looked;
    static uint32_t key;
    uint16_t id = 0, step = 0;
    uint64_t now = plat_now_ns(), lesson = (me->flags & MP_POSE_BATTLE) ? active_lesson(g, &id, &step) : 0;
    if (!lesson || key != ((uint32_t)id << 16 | step)) {
        key = lesson ? (uint32_t)id << 16 | step : 0;
        since = now;
        return;
    }
    if (mp_elapsed_ns(now, looked) < SEC_NS) return;
    looked = now;
    mp_client_view(&view);
    int mine = mp_me_in(&view.party), fighting = 0;
    unsigned waits = mp_lesson_waits(&view.party, mine), ended = 0;
    uint16_t point = (uint16_t)rt_call(c, MOD_MAIN_BASE + FN_STORY, 1, g + 0x208);
    for (int u = 0; u < view.party.n && !fighting; u++) {
        const MpPose *peer = u != mine && (waits >> u & 1) ? mp_find_party_peer(&view, me->map, me->pos, u) : NULL;
        fighting = peer && peer->story <= point && (peer->flags & MP_POSE_BATTLE);
        if (fighting && mp_client_tutorial_passed(id, MP_LESSON_ENDED, view.party.m[u].name, NULL)) {
            ended |= 1u << u;
            fighting = 0;
        }
    }
    if (mine < 0 || (waits >> mine & 1) || fighting) {
        since = now;
        return;
    }
    if (mp_elapsed_ns(now, since) < LESSON_RELEASE_NS) return;
    lesson_floor_lift();
    *(uint8_t *)(uintptr_t)(lesson + 0x79) = 1;
    since = now;
    char who[MP_PLAYERS * (MP_NAME + 2)] = "", done[MP_PLAYERS * (MP_NAME + 2)] = "";
    for (int u = 0, n = 0, d = 0; u < view.party.n; u++) {
        if (waits >> u & 1) n += snprintf(who + n, sizeof who - (size_t)n, "%s%s", n ? ", " : "", view.party.m[u].name);
        if (ended >> u & 1) d += snprintf(done + d, sizeof done - (size_t)d, "%s%s", d ? ", " : "", view.party.m[u].name);
    }
    rt_log("mp: lesson %u ends at step %u after %u s: it counts one character's actions, and no member who holds one (%s) is in this fight%s%s%s",
           id, step, (unsigned)(LESSON_RELEASE_NS / SEC_NS), *who ? who : "nobody",
           *done ? " (in another battle after this lesson ended for them: " : "", done, *done ? ")" : "");
}

// ---- menu lessons in a party
//
// A menu lesson (main+0xe55fc0) is in the tutorial manager's menu block (manager+0xa0: its lesson at +8) and waits
// for operations the menu screens report (main+0x649918 adds 1 to lesson+0x194 through main+0xe663b0). While it
// runs, the screens take A only on the lesson's entry and the menu does not close: a step that cannot be done keeps
// the player in the menu for good.
static uint64_t menu_lesson(uint64_t g, uint16_t *id, uint16_t *step, uint32_t *done) {
    uint64_t manager = mp_game_system(g, SYS_TUTORIAL), lesson = active_lesson(g, id, step);
    if (!lesson || world_rd64(manager + 0xa8) != lesson || !plat_mem_read(lesson + 0x194, done, sizeof *done)) return 0;
    return lesson;
}

#define LESSON_EQUIP_OPERATION 5   // lessons 17 and 179: menu, Characters, Accessories, the slot, the accessory

// The accessory screen's equip (main+0x5874dc) refused the accessory the player chose from the list; the site is the
// refusal branch of the list's handler (main+0x8630cc), with the screen in x19 and the reason at x29-8. Reason 0 is
// "this accessory is already in this slot of this character": the game then does nothing at all, no sound and no
// message, and does not report the lesson's operation. In a party that is what the equip lesson meets on a game that
// does not hold the character the screen shows (Noah, in "Have Noah equip your new Bronze Temple Guard"): his record
// there is his holder's build (mp_builds_share), and a holder who did the lesson before already wears the accessory
// the member has just bought, under the same item handle. The lesson's aim holds, so the operation is counted as the
// screen would have counted it, and the lesson goes on to its own end.
void mp_lesson_equip_refused(Cpu *c) {
    if (!mp_on) return;
    uint64_t screen = c->x[19];
    uint32_t reason = 1, chr = 0, done = 0;
    uint16_t id = 0, step = 0;
    if (!screen || !plat_mem_read(c->x[29] - 8, &reason, 4) || reason) return;
    uint64_t world = world_rd64(screen + 0x3490);            // the screen's lesson link starts with the world
    uint64_t lesson = world ? menu_lesson(world - 0x208, &id, &step, &done) : 0;
    if (!lesson || done != LESSON_EQUIP_OPERATION - 1) return;
    MpStatus status;
    mp_client_status(&status);
    int mine = mp_me_in(&status.party);
    if (mine < 0 || status.party.n < 2) return;
    plat_mem_read(screen + 0x3428, &chr, 4);                 // the character the screen shows
    int slot = mp_slot_of((int)chr), holder = slot >= 0 ? status.party.owner[slot] : -1;
    done = LESSON_EQUIP_OPERATION;
    memcpy((void *)(uintptr_t)(lesson + 0x194), &done, sizeof done);
    rt_log("mp: lesson %u step %u: character %u already wears the chosen accessory in that slot (the build of %s): counted as the lesson's equip",
           id, step, chr, holder >= 0 && holder != mine ? status.party.m[holder].name : "this player");
}

#define MENU_STUCK_NS (30ull * SEC_NS)
#define MENU_STUCK_PRESSES 12

// The net under mp_lesson_equip_refused, for a menu lesson step that acts on a character another member holds and
// that this game refuses for a reason not known yet (mp_menu_lesson_net): a party member who has pressed A
// MENU_STUCK_PRESSES times over MENU_STUCK_NS while the lesson's step and its count of operations stayed the same is
// not reading, they are locked in. The lesson is then ended as lesson_release ends a battle lesson, by the byte its own
// last step sets (lesson+0x79): the manager marks it done and frees the menu. Any other menu lesson step stays the
// player's, as it is in the single-player game: in run cont41 the net ended the cooking lesson (24, at a camp, with no
// Characters menu open) on four games after twelve presses that only missed the step's entry, and the players lost
// the lesson. A player alone keeps the lesson too.
static void menu_lesson_release(Cpu *c, uint64_t g, int staged) {
    static uint64_t since;
    static uint32_t key, key_done, key_told;
    static int presses, was_down;
    uint16_t id = 0, step = 0;
    uint32_t done = 0;
    uint64_t now = plat_now_ns(), lesson = staged ? menu_lesson(g, &id, &step, &done) : 0;
    int down = (input_held() >> B_A & 1) != 0, pressed = down && !was_down;
    was_down = down;
    if (!lesson || key != ((uint32_t)id << 16 | step) || key_done != done) {
        key = lesson ? (uint32_t)id << 16 | step : 0;
        key_done = done;
        since = now;
        presses = 0;
        return;
    }
    presses += pressed;
    if (presses < MENU_STUCK_PRESSES || mp_elapsed_ns(now, since) < MENU_STUCK_NS) return;
    MpStatus status;
    mp_client_status(&status);
    since = now;
    presses = 0;
    int mine = mp_me_in(&status.party);
    if (mine < 0 || status.party.n < 2) return;
    uint32_t chr = (uint32_t)rt_call(c, MOD_MAIN_BASE + FN_MENU_CHR, 1, g + 0x208);
    int slot = chr ? mp_slot_of((int)chr) : -1;
    if (!mp_menu_lesson_net(&status.party, mine, slot)) {
        if (key_told != key) {
            key_told = key;
            rt_log("mp: menu lesson %u step %u (operation %u): %d presses of A in %u s changed nothing, but the menu is on %s, so the step stays this player's",
                   id, step, done, MENU_STUCK_PRESSES, (unsigned)(MENU_STUCK_NS / SEC_NS),
                   !chr ? "no character" : slot < 0 ? "a character outside the party" : "a character this player holds");
        }
        return;
    }
    *(uint8_t *)(uintptr_t)(lesson + 0x79) = 1;
    rt_log("mp: menu lesson %u ends at step %u after operation %u: %d presses of A in %u s changed nothing on character %u, whom %s holds, so this game cannot do the step",
           id, step, done, MENU_STUCK_PRESSES, (unsigned)(MENU_STUCK_NS / SEC_NS), chr, status.party.m[status.party.owner[slot]].name);
}

// A member with no playable character watches the party and cannot fight. A fight its own game starts with no party
// member in it would never end, and the catch-up with the party only works in the field, so it ends as a party
// member's win would. A fight with a story boss (mp_combat_boss_fight) ends so only when a member's story is past this
// game's, a battle the party is long past; at the party's own story point it is the party's, still to be won or already
// lost by them (their games went back to the landmark after a wipe, and the watched character walked this game back
// into the battle), and this game loses it too (mp_combat_watch_lost): in run cont141 the watcher's game won Ethel and
// Cammuravi alone and took the party's story past a battle they had lost. A field fight is still won here: in run cont143
// the watcher's game had two field enemies of the party's fight at the Castle left in its own battle.
static void spectator_fight(Cpu *c, uint64_t g, const MpPose *me) {
    static MpView view;
    static uint64_t since, looked;
    uint64_t now = plat_now_ns();
    if (!(me->flags & MP_POSE_BATTLE) || !mp_game_spectating()) {
        since = now;
        return;
    }
    if (mp_elapsed_ns(now, looked) < SEC_NS) return;
    looked = now;
    mp_client_view(&view);
    // mp_game_spectating is also true while every character the member plays is down: that fight is theirs to lose.
    int mine = mp_me_in(&view.party), fought = mine < 0 || mp_party_pick(&view.party, mine, 0) >= 0, near = 0;
    for (int m = 0; !fought && m < view.party.n; m++) {
        const MpPose *p = m == mine ? NULL : mp_find_party_peer(&view, me->map, me->pos, m);
        fought = p && (p->flags & MP_POSE_BATTLE);
        near |= p != NULL;
    }
    // A story boss fight with a member near is still theirs to join: in run cont309 the scene before Moebius E ended
    // on Dee's game first, its fight began there while Ann's game still played the scene and her character walked the
    // last 11 m, and Dee's game lost the fight alone and went back to its landmark. A party that lost the fight is back
    // at its landmark, out of range (mp_find_party_peer), or was seen down (mp_combat_party_lost_within below).
    if (!fought && near && mp_combat_boss_fight(c, g) && !mp_combat_party_lost_within(60 * SEC_NS)) fought = 1;
    if (fought) since = now;
    if (mp_elapsed_ns(now, since) < LESSON_RELEASE_NS) return;
    since = now;
    uint32_t ahead = 0;
    for (int k = 0; k < view.peers_n; k++)
        if (mp_party_find(&view.party, view.peers[k].name) >= 0 && view.peers[k].pose.story > ahead) ahead = view.peers[k].pose.story;
    // This game's story point as mp_story_share last read it: the pose comes here before mp_story_share fills its
    // story, which says 0 (run cont143: "past this game's 0" in every watcher's fight).
    uint32_t point = story.point, boss = mp_combat_boss_fight(c, g);
    // A fight the party has just lost is lost here too, field enemies or not: in run cont254 the party wiped at the
    // Erythia relay base, their games went back to the landmark, and Dee's game, with the Hero still standing, counted
    // the five enemies they had lost to as defeated and sent those defeats to every member.
    if (mp_combat_party_lost_within(60 * SEC_NS)) {
        mp_combat_watch_lost();
        rt_log("mp: no party member is in this game's fight and its player only watches; every playable character of "
               "the party was down in it within the last minute, so the party lost it: it is lost here, not won for nobody");
        return;
    }
    if (boss && (!point || ahead <= point)) {
        if (!point) return;   // this game's story point is not read yet: decided once it is
        mp_combat_watch_lost();
        rt_log("mp: no party member is in this game's fight and its player only watches; no member's story is past this "
               "game's (%u, members up to %u), and story boss t%u is in it, so the fight is the party's own: it is lost "
               "here, not won for nobody", point, ahead, boss);
        return;
    }
    int n = mp_combat_defeat_all(c, g);
    if (n && boss)
        rt_log("mp: no party member is in this game's fight and its player only watches: %d enemies count as defeated "
               "(a member's story is at %u, past this game's %u)", n, ahead, point);
    else if (n)
        rt_log("mp: no party member is in this game's fight and its player only watches: %d enemies count as defeated "
               "(no story boss is in it)", n);
}

#define FLAG_WATCH_MAX 64

// A test aid: XC3_FLAG_WATCH lists 1-bit game flags ("21463,21464", or ranges "21129-21522"); each change of one is
// logged with this game's story point, lesson and step, and whether an event is on stage, so that the step or scene
// that writes a flag can be found. The game writes its flags in place (the lesson's own bookkeeping, main+0x307aa8,
// stores into the flag words itself), so there is no single writer to watch.
static void flag_watch(uint64_t g, int staged) {
    static uint32_t flags[FLAG_WATCH_MAX];
    static uint8_t was[FLAG_WATCH_MAX];
    static int n = -1;
    if (n < 0) {
        const char *s = cfg_get("XC3_FLAG_WATCH");
        n = 0;
        while (s && *s && n < FLAG_WATCH_MAX) {
            char *end;
            unsigned long a = strtoul(s, &end, 10), b = a;
            if (end == s) break;
            if (*end == '-') b = strtoul(end + 1, &end, 10);
            for (unsigned long f = a; f <= b && n < FLAG_WATCH_MAX; f++) flags[n] = (uint32_t)f, was[n++] = 0xff;
            s = *end == ',' ? end + 1 : end;
        }
    }
    uint64_t data = n ? mp_game_system(g, SYS_DATA) : 0;
    if (!data) return;
    uint16_t id = 0, step = 0;
    int lesson = 0;
    for (int k = 0; k < n; k++) {
        uint8_t byte = 0;
        if (!plat_mem_read(data + FLAGS_1BIT + flags[k] / 8, &byte, 1)) return;
        uint8_t v = (uint8_t)(byte >> (flags[k] % 8) & 1);
        if (v == was[k]) continue;
        if (!lesson) lesson = active_lesson(g, &id, &step) ? 1 : -1;
        rt_log("mp: flag watch: flag %u %s %u at story %u, %s%u step %u%s", flags[k], was[k] == 0xff ? "is" : "now", v,
               story.point, lesson > 0 ? "lesson " : "no lesson ", lesson > 0 ? id : 0, lesson > 0 ? step : 0,
               staged ? ", an event on stage" : "");
        was[k] = v;
    }
}

void mp_tutorials_tick(Cpu *c, uint64_t g, const MpPose *me, int staged) {
    lesson_receive(c, g, me, staged);
    lesson_share(g);
    menu_lesson_release(c, g, staged);
    if (!staged) {
        lesson_follow(c, g, me);
        lesson_release(c, g, me);
        spectator_fight(c, g, me);
    }
    flag_watch(g, staged);
    // XC3_MP_TUTORIAL=<id> starts that lesson after 600 ticks of battle; <id>f after 600 ticks in the field.
    const char *test = cfg_get("XC3_MP_TUTORIAL");
    int field = test && strchr(test, 'f');
    if (!test || story.tut_asked || staged || !(me->flags & MP_POSE_BATTLE) != field || ++story.tut_fought < 600) return;
    uint64_t arg = (uint64_t)(uintptr_t)rt_patch_page() + ARGS, world = g + 0x208;
    memcpy((void *)(uintptr_t)arg, &world, 8);
    uint64_t manager = rt_call(c, MOD_MAIN_BASE + FN_TUTORIALS, 1, arg);
    if (!manager) return;
    uint32_t id[4] = {(uint32_t)atoi(test)};
    memcpy((void *)(uintptr_t)arg, id, sizeof id);
    rt_call(c, MOD_MAIN_BASE + FN_TUTORIAL, 4, manager, arg, arg + 8, (uint64_t)1);
    story.tut_asked = 1;
    rt_log("mp: asked for tutorial %u", id[0]);
}

// ---- shared story events

static void story_press(uint16_t buttons) {
    if (buttons) story.ring[story.presses++ % MP_STORY_RING] = buttons;
}

// main+d67b00 tests this task type before starting an Event Theater replay.
static int event_theater(Cpu *c, uint64_t g) {
    uint8_t initialized = 0;
    uint32_t type = 0;
    if (!plat_mem_read(world_rd64(MOD_MAIN_BASE + 0x1b64a90), &initialized, 1) || !(initialized & 1)) return 0;
    uint64_t tasks = mp_game_system(g, 0x1b517e8);
    return tasks && plat_mem_read(world_rd64(MOD_MAIN_BASE + 0x1b64a98), &type, sizeof type) &&
           (rt_call(c, MOD_MAIN_BASE + 0xd22464, 3, tasks, (uint64_t)type, (uint64_t)1) & 1);
}

// ---- a follower's main-story step

#define QUEST_STEPS_MAX 8

// A row of the BDAT table the game keeps under this id (main+0x2cbc20, main+0xd132cc), and the table for strings.
static uint64_t quest_row(uint64_t data, uint32_t table, uint32_t id, uint64_t *blob) {
    uint64_t obj = world_rd64(data + 0x23a000 + 0x1480 + 8ull * table), t = obj ? world_rd64(obj + 0x18) : 0;
    uint32_t h[8];   // +0xc rows, +0x10 first id, +0x20 row data, +0x24 row size, +0x28 strings
    if (!t || !plat_mem_read(t + 0xc, h, sizeof h) || id < h[1] || id - h[1] >= h[0]) return 0;
    if (blob) *blob = t;
    return t + h[5] + (uint64_t)(id - h[1]) * h[6];
}

static uint32_t quest_u(uint64_t at, int bytes) {   // rows are packed: fields are unaligned
    uint32_t v = 0;
    return at && plat_mem_read(at, &v, (size_t)bytes) ? v : 0;
}

// The event's file name without folder and extension: the quest code asks for "fev/fev01095005", a pose may say either.
static int quest_same_event(const char *a, const char *b) {
    const char *s;
    if ((s = strrchr(a, '/'))) a = s + 1;
    if ((s = strrchr(b, '/'))) b = s + 1;
    size_t n = strcspn(a, "."), m = strcspn(b, ".");
    return n && n == m && !memcmp(a, b, n);
}

// Quest task types (QST_Task slot +0, the order of the QST_Task* tables): 0 Battle, 1 Talk, 2 Event, 3 Ask, 4 Reach,
// 5 Chase, 6 Request, 7 Collect, 8 Collepedia, 9 Gimmick, 10 Follow, 11 Condition. The sets a catch-up may finish:
// A member's main-story steps: Battle, Event, Reach, Chase, Follow, Condition. A chase (a trail of footprints to walk to
// its end) and a follow (a person to walk behind) are walked by the leader, and a member's character walks behind the
// leader, not along the trail: in run cont126, Ann walked "Follow the trails" (quest 93 purpose 577) and played its
// scene tq002002f, and Bea's and Cal's games stayed at that purpose with the scene unplayed.
#define QUEST_SAFE (1u << 0 | 1u << 2 | 1u << 4 | 1u << 5 | 1u << 10 | 1u << 11)
#define QUEST_ALL 0xfffu                                      // a spectator's main-story steps
// A side quest the leader finished or went on in: every task type. What the leader's game counts is the party's: in run
// cont139 Ann's game handed over quest 125's three Yellowgrove Kelp Mushrooms, and the members' games, which played the
// hand-in talk sq000601f with her, kept the quest open after the story had gone on, as their own count was short; in
// run cont140, with gathering forced and registering not, quest 120 waited on the members' games for items to register
// on Roald's Collectopaedia Card that they never had. A purpose may start a lesson (quest 120's purpose 723 starts
// lesson 19, whose step "register on the card" held the menu open in run cont73): nothing is forced while one is on
// screen (mp_story_share), and the card's own progress stays each player's.
#define QUEST_PARTY QUEST_ALL
static int quest_type_forced(uint32_t types, uint32_t type) { return type < 32 && (types >> type & 1); }

// Whether a purpose has a counted task whose type is not in `types`.
static int quest_purpose_beyond(uint64_t data, uint32_t purpose, uint32_t types) {
    uint64_t row = quest_row(data, TAB_QST_PURPOSE, purpose, NULL);
    uint64_t task = row ? quest_row(data, TAB_QST_TASK, quest_u(row + 6, 2), NULL) : 0;
    for (int k = 0; task && k < 4; k++) {
        uint64_t slot = task + 5 + 11ull * k;
        if (quest_u(slot + 1, 2) && quest_u(slot + 5, 1) && !quest_type_forced(types, quest_u(slot, 1))) return 1;
    }
    return 0;
}

// The row of a table whose id column (+0) holds this hash: the rows are read one by one, and the last row found is kept.
static uint64_t quest_row_hashed(uint64_t data, uint32_t table, uint32_t hash) {
    static uint64_t last_t;
    static uint32_t last_hash, last_id;
    uint64_t obj = world_rd64(data + 0x23a000 + 0x1480 + 8ull * table), t = obj ? world_rd64(obj + 0x18) : 0;
    uint32_t h[8];   // as quest_row reads them
    if (!t || !hash || !plat_mem_read(t + 0xc, h, sizeof h)) return 0;
    if (t == last_t && hash == last_hash) return quest_row(data, table, last_id, NULL);
    for (uint32_t k = 0; k < h[0] && k < 0x10000; k++)
        if (quest_u(t + h[5] + (uint64_t)k * h[6], 4) == hash) {
            last_t = t, last_hash = hash, last_id = h[1] + k;
            return t + h[5] + (uint64_t)k * h[6];
        }
    return 0;
}

// The quest a purpose waits for, 0 for none: a Condition slot (type 11) of its task row whose condition is the state
// of a quest. QST_TaskCondition +4 TargetID is the id hash of a FLD_ConditionList row: +4 ConditionType (3: a quest's
// state) and +5 Condition, a FLD_ConditionQuest row with the quest at +4. Chapter 2's "Complete "Riku and Manana"."
// (quest 2, purpose 46) waits for quest 122 so: its task 65 names condition 501, quest 122 in state 2.
static uint32_t quest_waits_for(uint64_t data, uint64_t purpose_row) {
    uint64_t task = quest_row(data, TAB_QST_TASK, quest_u(purpose_row + 6, 2), NULL);
    for (int k = 0; task && k < 4; k++) {
        uint64_t slot = task + 5 + 11ull * k;
        if (quest_u(slot, 1) != 11) continue;
        uint64_t row = quest_row(data, TAB_QST_TASK_COND, quest_u(slot + 1, 2), NULL);
        uint64_t cond = row ? quest_row_hashed(data, TAB_FLD_COND_LIST, quest_u(row + 4, 4)) : 0;
        uint64_t quest = cond && quest_u(cond + 4, 1) == 3 ? quest_row(data, TAB_FLD_COND_QUEST, quest_u(cond + 5, 2), NULL) : 0;
        if (quest && quest_u(quest + 4, 2)) return quest_u(quest + 4, 2);
    }
    return 0;
}

// Whether NextPurposeA leads from purpose `from` to `to` (not counting `from` itself) within 64 purposes.
static int purpose_leads(uint64_t data, uint32_t from, uint32_t to) {
    for (int k = 0; k < 64 && from && from < 0x7530; k++) {
        uint64_t row = quest_row(data, TAB_QST_PURPOSE, from, NULL);
        from = row ? quest_u(row + 8, 2) : 0;
        if (from == to) return 1;
    }
    return 0;
}

// The active main-story quest whose purposes lead to the one whose CallEventA is `wanted` (NULL: the next one that
// has an event) with no other event on the way: its entry in the quest manager, 0 for none. `path` gets the
// purposes from the quest's current one to that one, `steps` their number.
// `member` (the catch-up of a game whose player only watches, else NULL) is the member's main-story purposes as
// quest_main gives them. The path then also ends before the member's own purpose, and at the quest's end when the member
// is past the quest: their top purpose lies ahead of this game's on its quest, or is another quest's while their story
// is `later`. A watcher's game finishes no step by its own play, and quest 133's last steps (the supply crate, the
// walk to Colony 4) call no event: in run cont64 the watcher's game stayed at the crate's step while the party went on
// five story points. Without the member ahead of this game, nothing is returned.
// A main-story purpose that waits for another quest (quest_waits_for) is played through that quest while it is
// active: the entry and the path are then that quest's. In run cont49 the leader's game equipped the gem of "Riku and
// Manana" (quest 122) in its lesson, on Noah; on the members' games the lesson ended unplayed (menu_lesson_release),
// the purpose "Equip the crafted gem." (736) stayed, and the catch-up walked past it to Chapter 2's next scene.
// The active quests: an unordered_map at +0x58, first node at +0x70; node +0 next, +0x10 quest id, and the
// entry inline at +0x18: +0 quest id (u32), +8 current purpose (u32), +0x10 four task objects.
static uint64_t quest_reach(uint64_t qm, uint64_t data, const char *wanted, const uint32_t *member, int later,
                            uint32_t path[QUEST_STEPS_MAX], int *count) {
    uint64_t entry = 0, strings = 0;
    int steps = 0;
    for (uint64_t node = world_rd64(qm + 0x70), guard = 0; node && !entry && guard < 1024; node = world_rd64(node), guard++) {
        uint64_t e = node + 0x18, quest = quest_row(data, TAB_QST_LIST, quest_u(e, 4), NULL);
        if (!quest || quest_u(quest + 6, 1) != 0) continue;            // QST_List +6 QuestCategory: 0 = main story
        uint32_t p = quest_u(e + 8, 4), top = p;
        uint64_t now_row = quest_row(data, TAB_QST_PURPOSE, p, NULL);
        uint32_t via = now_row ? quest_waits_for(data, now_row) : 0;
        for (uint64_t n = via ? world_rd64(qm + 0x70) : 0, g = 0; n && g < 1024; n = world_rd64(n), g++)
            if (quest_u(n + 0x10, 4) == via) {
                e = n + 0x18;
                p = quest_u(e + 8, 4);
                break;
            }
        int to_member = member && purpose_leads(data, p, member[1]);
        int past = member && member[0] != top &&
                   (purpose_leads(data, top, member[0]) || (later && !purpose_leads(data, member[0], top)));
        if (member && !to_member && !past) break;
        int take = 0;
        for (steps = 0; steps < QUEST_STEPS_MAX; steps++) {
            uint64_t row = quest_row(data, TAB_QST_PURPOSE, p, &strings);
            if (!row) break;
            if (to_member && p == member[1]) {                         // the member's own purpose: the ones before it
                entry = e;
                break;
            }
            path[steps] = p;
            uint32_t name = quest_u(row + 0xa, 4);                      // CallEventA: offset into the string block
            const char *call = name ? (const char *)(uintptr_t)(strings + quest_u(strings + 0x28, 4) + name) : "";
            if (*call) {
                if (!wanted || quest_same_event(call, wanted)) entry = e, take = 1;
                break;                                                  // another event comes first: not ours to skip
            }
            p = quest_u(row + 8, 2);                                    // NextPurposeA; 0x7530 and 0x7531 end the quest
            if (!p || p >= 0x7530) {
                // The end of the quest the main-story purpose waits for is a way on too: once it is done, the main
                // quest's purpose moves on, and the event comes from the purpose after it. In run cont228 quest 5
                // purpose 132 waited for quest 126 ("Castle Access"), whose last purpose (748) is a talk with no event;
                // Ann's game went on through ev05182100 (purpose 133) and the scenes of points 1307 to 1309, while
                // Bea's and Cal's games stayed at 1306 with "no main-story purpose within reach calls it".
                if (past || (via && !member && !wanted)) entry = e, take = 1;
                break;
            }
            if (member && steps + 1 == QUEST_STEPS_MAX) {               // the rest at the next attempt
                entry = e, take = 1;
                break;
            }
        }
        steps += take;
        if (member) break;                                              // the first main-story quest is the one compared
    }
    *count = steps;
    return entry;
}

// This game's main-story position for the pose: out[0] the current purpose of the first active main-story quest, out[1]
// the purpose it is played through (the current purpose of the quest it waits for, quest_waits_for), else out[0].
// Purpose ids are the game's own and unique across quests. Both 0 when no quest manager or main-story quest is found.
static void quest_main(uint64_t qm, uint64_t data, uint32_t out[2]) {
    out[0] = out[1] = 0;
    for (uint64_t node = qm && data ? world_rd64(qm + 0x70) : 0, guard = 0; node && guard < 1024; node = world_rd64(node), guard++) {
        uint64_t e = node + 0x18, quest = quest_row(data, TAB_QST_LIST, quest_u(e, 4), NULL);
        if (!quest || quest_u(quest + 6, 1) != 0) continue;
        out[0] = out[1] = quest_u(e + 8, 4);
        uint64_t row = quest_row(data, TAB_QST_PURPOSE, out[0], NULL);
        uint32_t via = row ? quest_waits_for(data, row) : 0;
        for (uint64_t n = via ? world_rd64(qm + 0x70) : 0, k = 0; n && k < 1024; n = world_rd64(n), k++)
            if (quest_u(n + 0x10, 4) == via) out[1] = quest_u(n + 0x18 + 8, 4);
        return;
    }
}

// Whether any purpose of any quest starts `event` (QST_Purpose CallEventA): such an event plays in a game only when
// that game's own quest reaches the purpose.
static int quest_calls(uint64_t data, const char *event) {
    uint64_t strings = 0, obj = world_rd64(data + 0x23a000 + 0x1480 + 8ull * TAB_QST_PURPOSE), t = obj ? world_rd64(obj + 0x18) : 0;
    uint32_t rows = quest_u(t ? t + 0xc : 0, 4), first = quest_u(t ? t + 0x10 : 0, 4);
    for (uint32_t k = 0; k < rows && k < 0x4000; k++) {
        uint64_t row = quest_row(data, TAB_QST_PURPOSE, first + k, &strings);
        uint32_t name = row ? quest_u(row + 0xa, 4) : 0;
        if (name && quest_same_event(event, (const char *)(uintptr_t)(strings + quest_u(strings + 0x28, 4) + name))) return 1;
    }
    return 0;
}

static const char *quest_why;   // why quest_step_complete last stopped, NULL before any stop

static int quest_path_finish(Cpu *c, uint64_t g, uint64_t events, uint64_t qm, uint64_t data, uint64_t entry,
                             const uint32_t *path, int steps, uint32_t types, const char *event, const char *talk_scene,
                             int *whole);

// A quest's state as the game's conditions read it (main+0x301e90): 0 not begun, 1 active, 2 done; -1 without a row.
static int quest_state(uint64_t data, uint32_t quest) {
    uint64_t row = quest_row(data, TAB_QST_LIST, quest, NULL);
    uint32_t flag = row ? quest_u(row + QST_LIST_FLAG, 2) : 0;
    return flag ? (int)(quest_u(data + FLAGS_2BIT + (flag >> 4) * 4ull, 4) >> ((flag & 15) * 2) & 3) : -1;
}

// Whether every counted task of an active quest's current purpose is finished (none left: the purpose waits for its
// event). Task +0x3c is its branch (0: not counted), +0x40 the index of its flag at data +0x8700 (0xff: finished).
static int quest_entry_ready(uint64_t data, uint64_t entry) {
    for (int k = 0; k < 4; k++) {
        uint64_t t = world_rd64(entry + 0x10 + 8ull * k);
        if (t && quest_u(t + 0x3c, 4) && quest_u(data + 0x8700 + quest_u(t + 0x40, 4), 1) != 0xff) return 0;
    }
    return 1;
}

// This game's finished quests and the purposes of its active ones, for the party (mp_client_quests).
static void quests_read(uint64_t qm, uint64_t data, MpQuests *out) {
    uint64_t obj = world_rd64(data + 0x23a000 + 0x1480 + 8ull * TAB_QST_LIST), t = obj ? world_rd64(obj + 0x18) : 0;
    uint32_t rows = quest_u(t ? t + 0xc : 0, 4), first = quest_u(t ? t + 0x10 : 0, 4);
    memset(out->done, 0, sizeof out->done);
    memset(out->active, 0, sizeof out->active);
    out->n = 0;
    out->active_n = 0;
    if (!rows || !first) return;
    uint32_t last = first + rows - 1;
    out->n = (uint16_t)(last > MP_QUESTS_MAX ? MP_QUESTS_MAX : last);
    for (uint32_t q = first; q <= out->n; q++)
        if (quest_state(data, q) == 2) out->done[(q - 1) / 8] |= (uint8_t)(1u << ((q - 1) % 8));
    for (uint64_t node = world_rd64(qm + 0x70), guard = 0; node && guard < 1024 && out->active_n < MP_QUESTS_ACTIVE;
         node = world_rd64(node), guard++) {
        uint64_t entry = node + 0x18;
        uint32_t quest = quest_u(entry, 4), at = quest_u(entry + 8, 4);
        if (!quest || quest > 0xffff || !at || at > 0xffff || quest_state(data, quest) != 1) continue;
        out->active[out->active_n].quest = (uint16_t)quest;
        out->active[out->active_n].purpose = (uint16_t)at;
        out->active[out->active_n].ready = (uint8_t)quest_entry_ready(data, entry);
        out->active_n++;
    }
    out->lessons_n = plat_mem_read(data + FLAGS_1BIT + MP_LESSON_FLAG_FIRST / 8, out->lessons, sizeof out->lessons)
                     ? (uint8_t)sizeof out->lessons : 0;
    out->doors_n = plat_mem_read(data + FLAGS_1BIT + MP_DOOR_FLAG_FIRST / 8, out->doors, sizeof out->doors)
                   ? (uint8_t)sizeof out->doors : 0;
}

// A door a party member on this map has open is opened on this game too, as the game opens a door at the player's A
// (mp_game.h DOOR_VTABLE): each game keeps its own doors, and the party goes through one door. Run cont165: Dee's
// game, whose player only watches, had its quest's purposes finished for it (doors 1055 and 1056 of the Keves Castle
// hangar are Gimmick tasks of quest 4's purposes 198 and 199), and the doors Ann had opened stood shut there while the
// watched Taion walked through them; in run cont157 the slide door 1057 stood shut on Cal's game across his way while
// Ann's was open. A Gimmick task on the door counts when it opens here, as at the player's A (the game's gimmick watch
// sees the door's state change). A door whose model is not loaded cannot open yet and is tried again later; one this
// game would shut again at once (door_shuts_here) is opened once its player comes within the door's range.
// Whether this game shuts `door` again on its next door update once it is open: the game's own rule for a door that
// shuts behind the party (the update of a level's doors, main+0x46a83c). A door of that kind (+0x177 is 2) that stands
// open is shut when nothing holds the field (world byte +0x622 clear), nobody stands in the door's area (+0x172, the
// count of those who came in less those who left) and the player is farther from it than its range (+0x17c, the
// range squared, from the door table's range in metres). Opened from far it only shuts again: in run cont350 the party
// stood on both sides of Origin's door 77 (map 25, gimmick 24b15d5b, range 30 m), some members' players at the dead end
// 100 m north of it and some back at its south side, and each game opened its copy from another member's and shut it
// again, 39 times on Ann's game and 18 to 45 times on the others.
static int door_shuts_here(uint64_t door, const MpPose *me) {
    uint32_t range_bits = quest_u(door + 0x17c, 4);
    float range2;
    memcpy(&range2, &range_bits, 4);
    uint64_t at = world_rd64(door + 0x10), up = world_rd64(door + 8), field = 0;
    up = up ? world_rd64(up + 8) : 0;
    field = up ? world_rd64(up + 0x10) : 0;   // as main+0x4a9580 finds it for the update
    float pos[3];
    if (quest_u(door + 0x177, 1) != 2 || !(range2 > 0.0f) || quest_u(door + 0x172, 2) || !at || !field ||
        quest_u(field + 0x622, 1) || !plat_mem_read(at, pos, sizeof pos)) return 0;
    return mp_dist2(me->pos, pos) > range2;
}

static void doors_follow(Cpu *c, uint64_t g, const MpView *v, const MpPose *me, const MpQuests *own) {
    static uint8_t refused[MP_DOOR_FLAG_BYTES];   // doors that did not open when asked: said once
    static const char *by[MP_DOOR_FLAG_BYTES * 8];
    uint8_t add[MP_DOOR_FLAG_BYTES] = {0};
    int any = 0;
    for (int i = 0; i < v->peers_n; i++) {
        const MpPeer *p = &v->peers[i];
        static MpQuests them;
        if (p->pose.map != me->map || mp_party_find(&v->party, p->name) < 0 || !mp_client_quests_of(p->name, &them)) continue;
        for (int k = 0; k < them.doors_n && k < own->doors_n; k++) {
            uint8_t more = (uint8_t)(them.doors[k] & ~own->doors[k] & ~add[k]);
            for (int b = 0; b < 8; b++)
                if (more >> b & 1) by[8 * k + b] = p->name;
            add[k] |= more;
            any |= more;
        }
    }
    uint64_t manager = any ? mp_game_system(g, SYS_GIMMICKS) : 0, vt = world_rd64(MOD_MAIN_BASE + DOOR_VTABLE);
    uint64_t levels = manager ? world_rd64(manager + 0x260) : 0;
    for (uint64_t k = 0; k < levels && k < 32; k++) {
        uint64_t level = world_rd64(manager + 0x60 + 8 * k), group = level ? world_rd64(level + 0x240) : 0;
        uint64_t door = group ? world_rd64(group + 0x120) : 0, end = group ? world_rd64(group + 0x128) : 0;
        for (int n = 0; door && door < end && n < 512; door += 0x190, n++) {
            if (!(quest_u(door + 0x20, 1) & 1) || world_rd64(door) != vt + 16) continue;
            uint64_t info = world_rd64(door + 0x18);
            uint32_t index = info ? quest_u(info + 0xa, 2) : 0, flag = DOOR_FLAG_FIRST + index - MP_DOOR_FLAG_FIRST;
            if (!index || flag >= MP_DOOR_FLAG_BYTES * 8 || !(add[flag / 8] >> (flag % 8) & 1)) continue;
            if (quest_u(door + 0x176, 1) || !world_rd64(door + 0x180) || door_shuts_here(door, me)) continue;
            rt_call(c, MOD_MAIN_BASE + FN_DOOR_OPEN, 2, door, (uint64_t)0);
            int open = quest_u(door + 0x176, 1) != 0, said = refused[flag / 8] >> (flag % 8) & 1;
            if (open || !said)
                rt_log("mp: door %u (flag %u) stands open on %s's game on this map: %s", index, DOOR_FLAG_FIRST + index,
                       by[flag], open ? "opened here too" : "asked to open here, and it stays shut");
            if (open) refused[flag / 8] &= (uint8_t)~(1u << (flag % 8));
            else refused[flag / 8] |= (uint8_t)(1u << (flag % 8));
        }
    }
}

#define LESSON_FLAG_FIRST 20959   // the "done" flag of SYS_Tutorial index 1: 20958 + the row's index (+8)
#define LESSON_FLAG_LAST  21522   // the last flag of the game's named flag group 10 (sys.bdat table 8d9a36b7, row 10)

// The lessons the party leader's game has had are had on this member's game too: the leader's flags from
// LESSON_FLAG_FIRST to LESSON_FLAG_LAST that this game lacks are set here. Those are each lesson's "done" flag (20958
// plus its SYS_Tutorial index, which the manager sets as the lesson ends and which keeps it from starting again) and
// the game's named flag groups 6 to 10 (sys.bdat table 8d9a36b7), where the lessons and menus record what they have
// shown and opened. A lesson is each game's own, and a member's game missed many: the catch-up (quest_step_complete)
// completes main-story purposes without the lessons the leader's game ran on the way, and a menu lesson ends on a
// member's game at the first step on a character another member holds (menu_lesson_release). In run cont155 the
// games of Bea, Cal and Dee lacked lessons 18, 20 and 23 ("Setting up Arts", "Change someone's class"), and with them
// flags 21463 and 21464, without which the Characters screen has no Class and Arts commands: their players could
// neither change a class nor set a Master Art at story 1253, two chapters after the leader's game had taught both
// (story 1078). Setting the two flags alone on Bea's game brought both commands. Flags are only ever set here, never
// cleared: what this game had of its own stays. Called between lessons.
static void lessons_follow(uint64_t data, const MpQuests *own, const MpQuests *lead, const char *leader) {
    if (lead->lessons_n < MP_LESSON_FLAG_BYTES || own->lessons_n < MP_LESSON_FLAG_BYTES) return;
    char list[320];
    int n = 0, count = 0;
    list[0] = 0;
    for (int i = 0; i < MP_LESSON_FLAG_BYTES; i++) {
        uint8_t add = (uint8_t)(lead->lessons[i] & ~own->lessons[i]);
        for (int k = 0; k < 8 && add; k++) {
            uint32_t flag = MP_LESSON_FLAG_FIRST + 8u * (uint32_t)i + (uint32_t)k;
            if (!(add >> k & 1)) continue;
            if (flag < LESSON_FLAG_FIRST || flag > LESSON_FLAG_LAST) {
                add &= (uint8_t)~(1u << k);
                continue;
            }
            count++;
            if (n < (int)sizeof list - 8) n += snprintf(list + n, sizeof list - (size_t)n, "%s%u", n ? " " : "", flag);
        }
        if (add) *(uint8_t *)(uintptr_t)(data + FLAGS_1BIT + MP_LESSON_FLAG_FIRST / 8 + (uint64_t)i) |= add;
    }
    if (count)
        rt_log("mp: %s's game has %d lesson flags this game lacks (the lessons the party had there, and what they opened): "
               "set here: %s", leader, count, list);
}

// A quest the party leader's game has finished and this member's game still has active (state 1) is finished here
// too: the party played it together, or the leader did and the party's log is the leader's. The story's own quests
// (category 0, and a quest a main-story purpose of this game waits for) are the catch-up's (quest_step_complete).
// Its purposes are completed from the current one through every task type, a scene at a time: a purpose that calls a
// scene ends where the game plays it, and the next attempt goes on after it. Quests 120 and 121 ("Preparing for
// Battle", "The Hillside Hulk") stayed active on the members' games of every run since the chapter 2 saves: the
// catch-up had finished the main-story steps that waited for them, and the leader's game had played their last
// scenes alone. One quest per call; returns the purposes completed, -1 when a quest is left whose purposes could not
// be completed now (the quest manager busy with its scene), 0 when none is left.
// The party's most advanced game sets the pace (mp.h mp_quest_pace): a quest another party game finished, the leader's
// or a member's whose game finished it in the party (quest_counts), is finished here too, on the leader's game as on a
// member's. `src` lists the other party games in roster order; the first one that finished the quest is named.
typedef struct {
    const char *name;
    const MpQuests *quests;
    const MpQuestMoves *moves;   // NULL for the leader's game, whose places always count
} QuestSource;

static char quests_paced_by[MP_NAME];   // the party game whose quest place this game last followed, for the log

static int quest_counts(const QuestSource *s, uint32_t quest) { return !s->moves || mp_quest_moved(s->moves, quest); }

static int quests_follow(Cpu *c, uint64_t g, uint64_t events, uint64_t qm, uint64_t data, const MpQuests *own,
                         const QuestSource *src, int src_n) {
    uint64_t main_row = quest_row(data, TAB_QST_PURPOSE, story.purpose[1], NULL);
    uint32_t main_via = main_row ? quest_u(main_row + 4, 2) : 0;   // QST_Purpose +4 QuestID
    for (uint64_t node = world_rd64(qm + 0x70), guard = 0; node && guard < 1024; node = world_rd64(node), guard++) {
        uint64_t entry = node + 0x18;
        uint32_t quest = quest_u(entry, 4), at = quest_u(entry + 8, 4);
        uint64_t row = quest_row(data, TAB_QST_LIST, quest, NULL);
        if (!row || quest_u(row + 6, 1) == 0 || quest == main_via) continue;
        if (mp_quest_done(own, quest) || quest_state(data, quest) != 1) continue;
        const char *leader = NULL;
        for (int s = 0; s < src_n && !leader; s++)
            if (mp_quest_done(src[s].quests, quest) && quest_counts(&src[s], quest)) leader = src[s].name;
        if (!leader) continue;
        uint32_t path[QUEST_STEPS_MAX];
        int steps = 0;
        uint64_t strings = 0;
        const char *scene = "";
        for (uint32_t p = at; p && p < 0x7530 && steps < QUEST_STEPS_MAX;) {
            uint64_t prow = quest_row(data, TAB_QST_PURPOSE, p, &strings);
            if (!prow || quest_purpose_beyond(data, p, QUEST_PARTY)) break;
            path[steps++] = p;
            uint32_t name = quest_u(prow + 0xa, 4);
            if (name) {
                scene = (const char *)(uintptr_t)(strings + quest_u(strings + 0x28, 4) + name);
                break;
            }
            p = quest_u(prow + 8, 2);
        }
        if (!steps) {
            static uint32_t said_quest, said_at;
            if (said_quest != quest || said_at != at)
                rt_log("mp: %s finished quest %u; this game has it at purpose %u, whose row could not be read or "
                       "which has a task of a kind not known here: left to this player", leader, quest, at);
            said_quest = quest, said_at = at;
            continue;
        }
        char what[64];
        snprintf(what, sizeof what, "quest %u, which %s finished", quest, leader);
        int whole = 0, done = quest_path_finish(c, g, events, qm, data, entry, path, steps, QUEST_PARTY, what, NULL, &whole);
        if (done) {
            rt_log("mp: %s finished quest %u and this game still had it at purpose %u: %d of its purposes are finished here%s%s",
                   leader, quest, at, done, *scene ? ", up to its scene " : "", scene);
            snprintf(quests_paced_by, sizeof quests_paced_by, "%s", leader);
        }
        return done ? done : -1;
    }
    return 0;
}

#define FN_QUEST_START 0xce271cull   // start a quest (qm, QST_List row): returns at once unless its state is 0
#define QST_LIST_PARENT 0x1b         // QST_List: the quest this one is part of (u16; quest 131's regions are 137..140)

// A quest the leader's game has started and this game never has (state 0) is started here, through the game's own
// start (main+0xce271c: its StartPurpose, the entry at qm +0x70 and the quest's flag), so that quests_progress and
// quests_follow can then take it where the leader's is. Taken: a quest the leader has active, and one the leader has
// finished whose parent quest is active here. Run cont319: the members' games reached quest 131's purpose 770 by the
// catch-up and never had its region quests 137 and 140 begun, which the leader's game had (Zain's Talon done, Low
// Maktha at its battle); their Swaroog Rhana stood with a battle request that never began a battle, no member's game
// joined the leader's fight, and the party lost it three times. The story's own quests (category 0) are the
// catch-up's. One quest per call; returns 1 when one was started.
static int quests_start(Cpu *c, uint64_t qm, uint64_t data, const MpQuests *lead, const char *leader) {
    static uint8_t refused[MP_QUESTS_MAX / 8 + 1];   // quests the start did not begin: tried once
    if (world_rd64(qm + 0x2d0) || world_rd64(qm + 0x1f8) || quest_u(qm + 0x374, 1) || (quest_u(qm + 0x488, 4) & 2)) return 0;
    for (uint32_t q = 1; q <= lead->n && q <= MP_QUESTS_MAX; q++) {
        if (refused[q / 8] >> (q % 8) & 1) continue;
        int active = 0;
        for (int i = 0; i < lead->active_n && !active; i++) active = lead->active[i].quest == q;
        if (!active && !mp_quest_done(lead, q)) continue;
        uint64_t row = quest_row(data, TAB_QST_LIST, q, NULL);
        if (!row || quest_u(row + 6, 1) == 0 || quest_state(data, q) != 0) continue;
        uint32_t parent = quest_u(row + QST_LIST_PARENT, 2);
        if (!active && (!parent || quest_state(data, parent) != 1)) continue;
        rt_call(c, MOD_MAIN_BASE + FN_QUEST_START, 2, qm, (uint64_t)q);
        int now = quest_state(data, q);
        if (now != 1) refused[q / 8] |= (uint8_t)(1u << (q % 8));
        rt_log("mp: %s's game has quest %u %s (part of quest %u) and this game had never begun it: %s", leader, q,
               active ? "active" : "finished", parent, now == 1 ? "begun here" : "the game's start did not begin it");
        return now == 1;
    }
    return 0;
}

// A side quest active on this game and another party game, which that game took past this game's purpose, or whose
// tasks it finished at the same purpose: this game's purposes up to there are finished too (one scene at a time, as
// quests_follow does), through every task type (QUEST_PARTY). The party plays its quests together, and what the
// party's games count is the party's: in run cont139 Ann's game counted quest 125's mushrooms, a field trigger played
// its hand-in talk sq000601f on every game, and on the members' games, whose own count was short, the talk finished
// nothing. The party game furthest along sets the pace, the leader's game following a member's too (mp.h
// mp_quest_pace, with the places of the games in `src`, roster order): in run cont415 Bea's game, 300 m ahead of the
// party, took quest 74 from purpose 448 (scene tq002604f) through 449 (a battle with Keves soldiers, which Bea and
// Cal fought) to 450 (scene tq002605f); Ann's game, the leader's, stayed at 448, the enemies of that battle died there
// as shared defeats that its quest did not count, and Ann fought the battle again once her game reached 449. A
// member's place counts only once that member's game moved the quest in the party (mp_quest_moved). Only forward along
// this game's own NextPurposeA chain: a game behind follows the one ahead and never the reverse, and a purpose this
// game has finished is never finished again. The followed state must read the same twice in a row (QUESTS_NS apart)
// before this game follows it, so its own play gets that long to get there; once one scene of a catch-up is played,
// the rest of the way to the same place follows without that wait, so a battle the other game won is not met here
// between its scenes. A talk on the way that plays a scene ends a step as an event column does, and its scene is
// played here once (quest_path_finish, talk_scenes). One quest per call; returns the purposes completed.
#define QUEST_CHAIN_MAX 64   // purposes looked ahead along NextPurposeA, as purpose_leads does

static int quests_progress(Cpu *c, uint64_t g, uint64_t events, uint64_t qm, uint64_t data, const QuestSource *src, int src_n) {
    static struct { uint16_t quest, purpose, at; uint8_t ready; } held, told, going;
    uint64_t main_row = quest_row(data, TAB_QST_PURPOSE, story.purpose[1], NULL);
    uint32_t main_via = main_row ? quest_u(main_row + 4, 2) : 0;   // QST_Purpose +4 QuestID
    if (src_n > MP_PLAYERS) src_n = MP_PLAYERS;
    for (uint64_t node = world_rd64(qm + 0x70), guard = 0; node && guard < 1024; node = world_rd64(node), guard++) {
        uint64_t entry = node + 0x18;
        uint32_t quest = quest_u(entry, 4), at = quest_u(entry + 8, 4);
        uint64_t row = quest_row(data, TAB_QST_LIST, quest, NULL);
        if (!row || quest_u(row + 6, 1) == 0 || quest == main_via || quest_state(data, quest) != 1) continue;
        int finished = 0;   // quests_follow's
        for (int s = 0; s < src_n && !finished; s++) finished = mp_quest_done(src[s].quests, quest) && quest_counts(&src[s], quest);
        if (finished) continue;
        // This game's way through the quest (QST_Purpose +8, the next purpose), and each party game's place on it.
        uint16_t chain[QUEST_CHAIN_MAX];
        int n = 0, looped = 0;
        for (uint32_t p = at; p && p < 0x7530 && n < QUEST_CHAIN_MAX && !looped;) {
            for (int k = 0; k < n && !looped; k++) looped = chain[k] == p;
            if (looped) break;
            chain[n++] = (uint16_t)p;
            uint64_t prow = quest_row(data, TAB_QST_PURPOSE, p, NULL);
            p = prow ? quest_u(prow + 8, 2) : 0;
        }
        MpQuestSeat seats[MP_PLAYERS];
        int any = 0;
        for (int s = 0; s < src_n; s++) {
            seats[s] = (MpQuestSeat){0};
            for (int i = 0; i < src[s].quests->active_n && i < MP_QUESTS_ACTIVE; i++)
                if (src[s].quests->active[i].quest == quest) {
                    seats[s].purpose = src[s].quests->active[i].purpose;
                    seats[s].ready = src[s].quests->active[i].ready;
                    seats[s].counts = (uint8_t)quest_counts(&src[s], quest);
                    any |= seats[s].counts;
                }
        }
        int pick = any ? mp_quest_pace(chain, n, looped, quest_entry_ready(data, entry), seats, src_n) : -1;
        if (pick < 0) continue;
        uint32_t to = seats[pick].purpose;
        int ready = seats[pick].ready;
        const char *leader = src[pick].name;
        int going_on = going.quest == quest && going.purpose == to && going.ready == ready;
        if (!going_on && (held.quest != quest || held.purpose != to || held.at != at || held.ready != ready)) {
            held.quest = (uint16_t)quest, held.purpose = (uint16_t)to, held.at = (uint16_t)at, held.ready = (uint8_t)ready;
            return 0;
        }
        uint32_t path[QUEST_STEPS_MAX];
        int steps = 0;
        uint64_t strings = 0;
        const char *scene = "";
        for (uint32_t p = at; p && p < 0x7530 && steps < QUEST_STEPS_MAX && (p != to || ready);) {
            uint64_t prow = quest_row(data, TAB_QST_PURPOSE, p, &strings);
            if (!prow) break;
            path[steps++] = p;
            uint32_t name = quest_u(prow + 0xa, 4);
            if (name) {
                scene = (const char *)(uintptr_t)(strings + quest_u(strings + 0x28, 4) + name);
                break;
            }
            if (p == to) break;
            p = quest_u(prow + 8, 2);
        }
        char what[64];
        snprintf(what, sizeof what, "quest %u, which %s went on in", quest, leader);
        int whole = 0, done = steps ? quest_path_finish(c, g, events, qm, data, entry, path, steps, QUEST_PARTY, what, NULL, &whole) : 0;
        if (done) {
            rt_log("mp: %s's game has quest %u at purpose %u%s and this game had it at %u: %d of its purposes are finished "
                   "here%s%s", leader, quest, to, ready ? " with its tasks done" : "", at, done, *scene ? ", up to its scene " : "", scene);
            snprintf(quests_paced_by, sizeof quests_paced_by, "%s", leader);
            going.quest = (uint16_t)quest, going.purpose = (uint16_t)to, going.ready = (uint8_t)ready;
        } else {
            going.quest = 0;
            if (told.quest != quest || told.purpose != to || told.at != at) {
                told.quest = (uint16_t)quest, told.purpose = (uint16_t)to, told.at = (uint16_t)at, told.ready = (uint8_t)ready;
                rt_log("mp: %s's game has quest %u at purpose %u%s and this game at %u, whose purposes could not be finished "
                       "here now", leader, quest, to, ready ? " with its tasks done" : "", at);
            }
        }
        held.quest = 0;
        return done;
    }
    return 0;
}

// The other party games' quest places for quests_follow and quests_progress, in roster order (the leader's first when
// this game is a member's), into quest_src; returns how many. Each member's report is also shown to that member's
// mp_quest_moves_see here, so that the quests it brought into the party count only once it moves them. Eve's game,
// outside the party, is never a source: only party members' reports are kept (mp_client.c), and only the roster's
// names are asked for.
static QuestSource quest_src[MP_PLAYERS];

static int quest_sources(const MpView *v, int mine) {
    static MpQuests quests[MP_PLAYERS];
    static MpQuestMoves moves[MP_PLAYERS];
    for (int k = 0; k < MP_PLAYERS; k++)   // a member who left the party, or who leads it now, starts over
        if (moves[k].name[0] && (mp_party_find(&v->party, moves[k].name) <= 0)) mp_quest_moves_reset(&moves[k], NULL);
    int n = 0;
    for (int i = 0; i < v->party.n && i < MP_PLAYERS; i++) {
        const char *name = v->party.m[i].name;
        if (i == mine || !mp_client_quests_of(name, &quests[n])) continue;
        MpQuestMoves *m = NULL;
        if (i > 0) {
            for (int k = 0; k < MP_PLAYERS && !m; k++)
                if (moves[k].name[0] && mp_name_eq(moves[k].name, name)) m = &moves[k];
            for (int k = 0; k < MP_PLAYERS && !m; k++)
                if (!moves[k].name[0]) mp_quest_moves_reset(m = &moves[k], name);
            if (!m) continue;
            mp_quest_moves_see(m, &quests[n]);
        }
        quest_src[n].name = name;
        quest_src[n].quests = &quests[n];
        quest_src[n].moves = m;
        n++;
    }
    return n;
}

// A side quest a member's game began while in the party, which the leader's game never began, is begun on the leader's
// game (the game's own start, as quests_start), and the members' games then take it from there (quests_start). The
// party has one quest log in the single-player game; here the leader's game is that log, and a start on a member's
// game reached nobody: a discussion at a rest spot (info_share) or a talk on Bea's game began its quest on Bea's game
// alone. Only starts seen after the member's first report in the party count: the quests a game brought into the
// party are its own and stay off the leader's game. The story's own quests (category 0) are the catch-up's. One quest
// per call; returns 1 when one was begun.
static int quests_adopt(Cpu *c, uint64_t qm, uint64_t data, const MpView *v) {
    static struct { char name[MP_NAME]; uint8_t known[MP_QUESTS_MAX / 8 + 1], fresh[MP_QUESTS_MAX / 8 + 1]; } members[MP_PLAYERS];
    static uint8_t refused[MP_QUESTS_MAX / 8 + 1];
    static MpQuests them;
    // A member who left the party starts over when they join again.
    for (int k = 0; k < MP_PLAYERS; k++)
        if (members[k].name[0] && mp_party_find(&v->party, members[k].name) < 0) memset(&members[k], 0, sizeof members[k]);
    int busy = world_rd64(qm + 0x2d0) || world_rd64(qm + 0x1f8) || quest_u(qm + 0x374, 1) || (quest_u(qm + 0x488, 4) & 2);
    for (int i = 1; i < v->party.n; i++) {
        const char *name = v->party.m[i].name;
        if (!mp_client_quests_of(name, &them)) continue;
        int k = 0;
        while (k < MP_PLAYERS && !mp_name_eq(members[k].name, name)) k++;
        int first = k == MP_PLAYERS;
        if (first) {
            for (k = 0; k < MP_PLAYERS && members[k].name[0]; k++) {}
            if (k == MP_PLAYERS) continue;
            mp_copy_str(members[k].name, MP_NAME, name);
        }
        for (int a = 0; a < them.active_n; a++) {
            uint32_t q = them.active[a].quest;
            if (!q || q > MP_QUESTS_MAX) continue;
            if (!(members[k].known[q / 8] >> (q % 8) & 1) && !first) members[k].fresh[q / 8] |= (uint8_t)(1u << (q % 8));
            members[k].known[q / 8] |= (uint8_t)(1u << (q % 8));
        }
        for (uint32_t q = 1; q <= them.n && q <= MP_QUESTS_MAX; q++)
            if (mp_quest_done(&them, q)) members[k].known[q / 8] |= (uint8_t)(1u << (q % 8));
        if (busy) continue;
        for (int a = 0; a < them.active_n; a++) {
            uint32_t q = them.active[a].quest;
            if (!q || q > MP_QUESTS_MAX || !(members[k].fresh[q / 8] >> (q % 8) & 1) || (refused[q / 8] >> (q % 8) & 1)) continue;
            uint64_t row = quest_row(data, TAB_QST_LIST, q, NULL);
            if (!row || quest_u(row + 6, 1) == 0 || quest_state(data, q) != 0) continue;
            rt_call(c, MOD_MAIN_BASE + FN_QUEST_START, 2, qm, (uint64_t)q);
            int now = quest_state(data, q);
            if (now != 1) refused[q / 8] |= (uint8_t)(1u << (q % 8));
            rt_log("mp: %s's game began quest %u (at purpose %u there) in the party and the leader's game had never begun it: %s",
                   name, q, them.active[a].purpose, now == 1 ? "begun here, for the party" : "the game's start did not begin it");
            return now == 1;
        }
    }
    return 0;
}

// ---- the party's Info
// Info items (ITM_Info, ids 14001..14539, item type 4) come to a game three ways, all through the item box's add
// (main+0x2ec1b8; its type 4 branch at main+0x2ec390 refuses an Info that is owned, or whose discussion is already
// complete, main+0x30c170 and info_topic; "owned" is the item's count at box +0x11f74 above 0, main+0x2ecac4, which the
// add and the take keep with the entries), then sets the entry, bumps that count and, when the Info
// completes a discussion, posts that, main+0x2eab2c): a conversation heard at an info spot (main+0x18f4d0, which gives
// it only when it is new and grants it through main+0xbd8118 and the orb code's Info branch, main+0xbd7f7c, the call
// at main+0xbd7f94 being world.c drop_info_hook), a person who tells it (sys.bdat 4da4962c, main+0x442e84, the same
// way), and a script action that adds items without a pop-up (sys.bdat d880c44d, main+0x441d20: 14003 and 14011).
// A discussion uses Info and keeps it: picking one at a rest spot (main+0x722ea8) sets the discussion's 2-bit state
// (FLD_InfoList +0x32, main+0x30834c) to 2, the lists of discussions to offer (main+0x59d444, main+0x8f5a..) skip a
// state 2 one, and neither the camp menu nor the action table takes an Info away (no call of the item box's take,
// main+0x2ec968, is in that code, and d880c44d only adds Info). So the party owns the union of its games' Info: each
// game tells the others what it owns and adds what another member's game owns and it lacks, through the same add
// with the script action's notify mode 0 (no pop-up), and a discussion held on any party game counts as held on all
// (its state 2 is set here too), so the party holds each one once, as the single-player game's one box and one state.
// The conversation code also counts four Info in the 4-bit game flag 32 as it gives them new (main+0x18f4f0: 14016,
// 14167, 14185, 14186, the count Chapter 3's "Gather up info in Colony 30." waits for at 4); an Info added here is new
// to this game, so it counts here as the conversation would have: in run cont94, when every game got every Info by
// another way, the leader's count stood at 1 after seven conversations.
#define TAB_FLD_INFO_LIST 0x108     // FLD_InfoList: +0x32 the 2-bit flag of the discussion's state (main+0x308404)
#define INFO_BOX          0x7188    // the item box's Info entries (main+0x2ead04): 16 bytes each, +0 id, +0xe bit 0 used
#define FN_TOPIC_SET      0x30834cull   // set a discussion's state (world, FLD_InfoList row, &state)
#define FN_FLAG_GET       0x3018b0ull   // a game flag (world, bits, index)
#define FN_FLAG_SET       0x3019c0ull   // set a game flag (world, bits, index, value)
#define INFO_COUNT_FLAG   32        // the 4-bit flag the conversations count Colony 30's Info in

static int info_counted(uint32_t item) { return item == 14016 || item == 14167 || item == 14185 || item == 14186; }

// The discussion (FLD_InfoList row) whose Info lists hold `item`, 0 for none. *need: how many of its Info it needs
// (+0x17, main+0x30bde4), *of: how many it lists (+0x18, ten u16, main+0x2be9f8 and main+0x2bea38). A discussion is
// complete, and the box takes no more of its Info (main+0x30c170), once the game owns `need` of them; every
// discussion needs all it lists but tq001700s (row 9, quest 91), which needs any one of 14015, 14016 and 14017.
static uint32_t info_topic(uint64_t data, uint32_t item, uint32_t *need, uint32_t *of) {
    for (uint32_t row = 1; row < MP_INFO_TOPICS; row++) {
        uint64_t r = quest_row(data, TAB_FLD_INFO_LIST, row, NULL);
        if (!r) continue;
        int hit = 0, n = 0;
        for (int k = 0; k < 10; k++) {
            uint32_t id = quest_u(r + 0x18 + 2u * (uint32_t)k, 2);
            n += id != 0, hit |= id == item;
        }
        if (hit) {
            *need = quest_u(r + 0x17, 1), *of = (uint32_t)n;
            return row;
        }
    }
    return 0;
}

// This game's Info and held discussions; 0 when the item box cannot be read.
static int info_read(Cpu *c, uint64_t world, uint64_t data, MpInfo *out) {
    static uint8_t raw[MP_INFO_ITEMS * 16];
    memset(out->owned, 0, sizeof out->owned);
    memset(out->held, 0, sizeof out->held);
    out->n = out->m = 0;
    uint64_t box = rt_call(c, MOD_MAIN_BASE + FN_ITEM_BOX, 1, world);
    if (!box || !plat_mem_read(box + INFO_BOX, raw, sizeof raw)) return 0;
    for (int i = 0; i < MP_INFO_ITEMS; i++) {
        uint16_t id;
        memcpy(&id, raw + 16 * i, 2);
        uint32_t k = (uint32_t)id - MP_INFO_FIRST;
        if ((raw[16 * i + 0xe] & 1) && id >= MP_INFO_FIRST && k < MP_INFO_ITEMS) out->owned[k / 8] |= (uint8_t)(1u << (k % 8));
    }
    out->n = MP_INFO_ITEMS;
    for (uint32_t row = 1; row < MP_INFO_TOPICS; row++) {
        uint64_t r = quest_row(data, TAB_FLD_INFO_LIST, row, NULL);
        if (!r) continue;
        uint32_t flag = quest_u(r + 0x32, 2);
        if (flag && (quest_u(data + FLAGS_2BIT + (flag >> 4) * 4ull, 4) >> ((flag & 15) * 2) & 3) == 2)
            out->held[row / 8] |= (uint8_t)(1u << (row % 8));
        out->m = (uint16_t)(row + 1);
    }
    return 1;
}

// Tells the party this game's Info and takes the other members' (see above). `take`: this game may add now (no lesson
// on screen). Eve's game, outside the party, hears none of it: only party members' reports are kept (mp_client.c).
static void info_share(Cpu *c, uint64_t g, const MpView *v, uint64_t data, int take) {
    static MpInfo own, them;
    static uint8_t refused[MP_INFO_ITEMS / 8];   // Info this game's box would not take: said once
    static uint8_t had[MP_INFO_ITEMS / 8];
    static int had_read;
    uint64_t world = g + 0x208;
    if (!info_read(c, world, data, &own)) return;
    // No discussion takes Info away (above); one that leaves the box all the same, outside a load, says the rule is wrong.
    char gone[160];
    int gone_n = 0, at = 0;
    for (uint32_t k = 0; had_read && k < MP_INFO_ITEMS; k++)
        if ((had[k / 8] >> (k % 8) & 1) && !mp_info_owns(&own, MP_INFO_FIRST + k)) {
            gone_n++;
            if (at < (int)sizeof gone - 8) at += snprintf(gone + at, sizeof gone - (size_t)at, " %u", MP_INFO_FIRST + k);
        }
    if (gone_n) rt_log("mp: %d Info left this game's box (a save loaded, or the game took them):%s", gone_n, gone);
    memcpy(had, own.owned, sizeof had);
    had_read = 1;
    mp_client_info(&own);
    if (!take) return;
    uint64_t box = 0;
    // How many of the four counted Info any party game owns: the most a refused one may raise the count to.
    static const uint16_t counted[] = {14016, 14167, 14185, 14186};
    uint32_t party_counted = 0;
    for (int j = 0; j < 4; j++) {
        int has = mp_info_owns(&own, counted[j]);
        for (int i = 0; i < v->party.n && !has; i++)
            if (!mp_name_eq(v->party.m[i].name, mp_client_name()) && mp_client_info_of(v->party.m[i].name, &them))
                has = mp_info_owns(&them, counted[j]);
        party_counted += (uint32_t)has;
    }
    for (int i = 0; i < v->party.n; i++) {
        const char *name = v->party.m[i].name;
        if (mp_name_eq(name, mp_client_name()) || !mp_client_info_of(name, &them)) continue;
        for (uint32_t k = 0; k < them.n && k < MP_INFO_ITEMS; k++) {
            uint32_t item = MP_INFO_FIRST + k;
            if (!mp_info_owns(&them, item) || mp_info_owns(&own, item) || (refused[k / 8] >> (k % 8) & 1)) continue;
            if (!box) box = rt_call(c, MOD_MAIN_BASE + FN_ITEM_BOX, 1, world);
            if (!box) return;
            uint64_t entry = rt_call(c, MOD_MAIN_BASE + FN_ADD_ITEM, 5, box, (uint64_t)item, (uint64_t)1, (uint64_t)0, (uint64_t)0);
            if (!entry) {
                refused[k / 8] |= (uint8_t)(1u << (k % 8));
                uint32_t need = 0, of = 0, row = info_topic(data, item, &need, &of);
                rt_log("mp: Info %u heard on %s's game: this game's box does not take it: its discussion %u needs %u of its "
                       "%u Info, and this game has them", item, name, row, need, of);
                // The conversation counts its Info before the box refuses it (main+0x18f4f0 tests only that Info), so a
                // party game that heard it counts it here too, never past the counted Info the party has.
                if (info_counted(item)) {
                    uint32_t was = (uint32_t)rt_call(c, MOD_MAIN_BASE + FN_FLAG_GET, 3, world, (uint64_t)4, (uint64_t)INFO_COUNT_FLAG) & 15;
                    if (was < party_counted) {
                        rt_call(c, MOD_MAIN_BASE + FN_FLAG_SET, 4, world, (uint64_t)4, (uint64_t)INFO_COUNT_FLAG, (uint64_t)(was + 1));
                        rt_log("mp: Info %u is counted all the same, as its conversation counts it: Colony 30's Info count "
                               "(4-bit flag %d) %u -> %u", item, INFO_COUNT_FLAG, was, was + 1);
                    }
                }
                continue;
            }
            own.owned[k / 8] |= (uint8_t)(1u << (k % 8));
            if (info_counted(item)) {
                uint32_t was = (uint32_t)rt_call(c, MOD_MAIN_BASE + FN_FLAG_GET, 3, world, (uint64_t)4, (uint64_t)INFO_COUNT_FLAG);
                uint32_t now = was < 15 ? was + 1 : 15;
                rt_call(c, MOD_MAIN_BASE + FN_FLAG_SET, 4, world, (uint64_t)4, (uint64_t)INFO_COUNT_FLAG, (uint64_t)now);
                rt_log("mp: Info %u heard on %s's game: added here; Colony 30's Info count (4-bit flag %d) %u -> %u", item,
                       name, INFO_COUNT_FLAG, was & 15, now);
            }
            else rt_log("mp: Info %u heard on %s's game: added here", item, name);
        }
        for (uint32_t row = 1; row < them.m && row < MP_INFO_TOPICS; row++) {
            if (!mp_info_held(&them, row) || mp_info_held(&own, row)) continue;
            static uint32_t held_state = 2;
            held_state = 2;
            rt_call(c, MOD_MAIN_BASE + FN_TOPIC_SET, 3, world, (uint64_t)row, (uint64_t)(uintptr_t)&held_state);
            own.held[row / 8] |= (uint8_t)(1u << (row % 8));
            if (own.m <= row) own.m = (uint16_t)(row + 1);
            rt_log("mp: discussion %u (FLD_InfoList) was held on %s's game: held here too, and not offered again", row, name);
        }
    }
}

static int quest_stop(const char *why, const char *event, int done) {
    if (why != quest_why) rt_log("mp: quest step for %s: %s (%d purposes completed)", event, why, done);
    quest_why = why;
    return done;
}

// Completes the purposes of the active main-story quest (or of the quest its purpose waits for, quest_reach) up to and
// including the one whose CallEventA is `event`
// (NULL: the next one that has an event),
// when every purpose before it has no event of its own. The game then starts the event itself at its next quest
// update. Call from the world tick, in the field. Returns the number of purposes completed.
// The purposes are completed whatever their condition: a battle, a place to reach, a scene, or a condition such as a
// game flag. A purpose whose condition is a menu action or a lesson of the holder of a character ("Change Noah's Class
// to Zephyr", quest 2 purpose 41: game flag 305; the class lesson, 23, runs for it) is completed here without it: the
// character's class is its holder's to change, on the holder's game, and this game shows the holder's build anyway
// (mp_builds_share). The flag is not set here, so a later check of it on this game finds it clear. The lesson
// itself is not run here either: what it records and opens (the Class and Arts commands) comes from the leader's
// game afterwards (lessons_follow).
// `member` and `watcher` are for the catch-up of a game whose player only watches (quest_reach): the purposes run up to
// the member's, and every task type is forced, as the watcher's game finishes none by its own play (a supply crate to
// open, a person to talk to). Such a game keeps the party's story and has nothing of its own to miss. A playing
// member's game gets `watcher` too once the leader has been a purpose ahead for STEPS_ALL_NS, at its story point or a
// later one (quest_reach's caller).
// `upto`, when not 0, is the story point of the member this game catches up with (the catch-up, event NULL): the
// purposes are left alone while the scene at the end of the path sets a later point (evt.bdat, mp_event_story_set),
// as the member has not played it yet. In run cont39 Bea's game, at point 1076, completed four purposes (resting at
// the Hillside Ferronis Hulk, Noah's class change, the Bodom Grebels battle) and played ev02078100 (point 1082) while
// Ann's game was in the scenes of points 1077 to 1081 and had the class lesson and that battle still ahead.
static int quest_step_complete(Cpu *c, uint64_t g, uint64_t events, const char *event, uint32_t upto, const uint32_t *member,
                               int watcher) {
    uint64_t qm = mp_game_system(g, SYS_QUEST), data = mp_game_system(g, SYS_DATA);
    const char *wanted = event;
    if (!event) event = "the next scene";
    if (!qm || !data || !*event || *event == '#') return quest_stop("no quest manager or event name", event, 0);

    uint32_t path[QUEST_STEPS_MAX];
    int steps = 0;
    uint64_t entry = quest_reach(qm, data, wanted, member, upto > story.point, path, &steps);
    if (!entry && member) return quest_stop("the member is not ahead of this game's main-story quest", event, 0);
    if (!entry) return quest_stop("no main-story purpose within reach calls it", event, 0);
    if (!steps) return quest_stop("nothing lies before the member's purpose", event, 0);
    if (!wanted) {   // name the scene the path ends in
        uint64_t strings = 0, row = quest_row(data, TAB_QST_PURPOSE, path[steps - 1], &strings);
        uint32_t name = row ? quest_u(row + 0xa, 4) : 0;
        if (name) event = (const char *)(uintptr_t)(strings + quest_u(strings + 0x28, 4) + name);
        else event = "the member's step";
        uint32_t sets = upto ? mp_event_story_set(g, event) : 0;
        if (sets > upto) return quest_stop("its scene sets a later story point than the member's: they have not played it yet", event, 0);
    }
    int whole = 0, done = quest_path_finish(c, g, events, qm, data, entry, path, steps, watcher ? QUEST_ALL : QUEST_SAFE, event,
                                            NULL, &whole);
    if (whole)
        rt_log("mp: completed %d purposes of quest %u (the main story's way) so this game's quest starts %s", done, quest_u(entry, 4), event);
    return done;
}

// ---- the scenes of a quest's talk task (mp.h, mp_talk_owned)
//
// A purpose whose task is a talk plays its scene from the talk, not from the purpose's event column (CallEventA): the
// person the talk task names (QST_TaskTalk TargetID, an FLD_NpcList id hash) has a list of talks (FLD_NpcList +6, a
// row of fld.bdat table af0efb79, whose u16 cells are rows of table 7e160e76), each row a talk held with no condition
// and ten (condition, event) entries. The entry whose condition is "this purpose active" is the purpose's talk, and
// the talk links to its scene (evt.bdat linkID). Quest 85 "A Twist of Fate" purpose 509 is a talk with the Armory Pilot
// (npc 177, gimmick 43d8a080 at Colony Omega): row 289 of af0efb79 names row 710 of 7e160e76, whose entry for
// "purpose 509 in state 1" is the talk tq001102t; it links to the scene tq001103, then tq001104 and tq001105f. A talk
// task's own EventID (an evt.bdat id hash) names its scene directly: purpose 513's talk with Travis plays tq001110f.
// In run cont418 Ann's game played tq001103 after her talk, and every member's game took it for a scene nothing starts
// that sets no story point (scene_ask) and played nothing; their catch-up then finished purpose 509 with no scene.
#define TAB_EVT_LIST_EV   0xc6   // EVT_listEv: +0 the event's id hash; the lists' row ids are the game's event ids
#define TAB_EVT_LIST_FEV  0xc8   // EVT_listFev
#define TAB_EVT_LIST_QST  0xc9   // EVT_listQst
#define TAB_QST_TASK_TALK 0xe0   // QST_TaskTalk: +5 TargetID (FLD_NpcList id hash), +0xd EventID (evt.bdat id hash)
#define TAB_FLD_NPC_LIST  0x100  // FLD_NpcList: +6 the id hash of the person's row of TAB_NPC_TALKS
#define TAB_NPC_TALKS     0x102  // fld.bdat af0efb79: NPC_TALK_SETS u16 rows of TAB_TALK_SETS from +4 (0: none)
#define TAB_TALK_SETS     0x103  // fld.bdat 7e160e76: TALK_ENTRIES entries of 9 bytes from +8: +0 a
                                 // FLD_ConditionList id hash, +5 the talk's event (a string)
#define NPC_TALK_SETS 19
#define TALK_ENTRIES 10
#define TALK_SCENES 4            // scenes kept for one talk purpose
#define TALK_CHAIN 6             // events followed along linkID from the talk
#define TALK_CACHE 256           // purposes whose talk scenes are kept (the tables do not change while the game runs)

static int story_talk(const char *event, uint32_t id);
static void scene_request(Cpu *c, uint64_t g, uint64_t events, const char *event);

typedef struct { uint16_t purpose; uint8_t n; char scene[TALK_SCENES][32]; } TalkScenes;

// The id of the row of table `table` whose id column (+0) holds `hash`, 0 for none. The rows are read in one piece:
// FLD_ConditionList has 14332 of them.
static uint32_t table_hash_id(uint64_t data, uint32_t table, uint32_t hash) {
    uint64_t obj = world_rd64(data + 0x23a000 + 0x1480 + 8ull * table), t = obj ? world_rd64(obj + 0x18) : 0;
    uint32_t h[8], id = 0;   // as quest_row reads them
    if (!hash || !t || !plat_mem_read(t + 0xc, h, sizeof h) || !h[0] || h[0] > 0x10000 || h[6] < 4) return 0;
    size_t size = (size_t)h[0] * h[6];
    uint8_t *rows = malloc(size);
    if (rows && plat_mem_read(t + h[5], rows, size))
        for (uint32_t k = 0; k < h[0] && !id; k++) {
            uint32_t v;
            memcpy(&v, rows + (size_t)k * h[6], 4);
            if (v == hash) id = h[1] + k;
        }
    free(rows);
    return id;
}

// The string in the cell at `cell` of a row of a table whose rows `blob` holds (quest_row's blob), "" for none.
static void table_str(uint64_t blob, uint64_t cell, char *out, size_t size) {
    uint32_t at = quest_u(cell, 4);
    out[0] = 0;
    if (at && size > 1 && plat_mem_read(blob + quest_u(blob + 0x28, 4) + at, out, size - 1)) out[size - 1] = 0;
    else out[0] = 0;
}

// The quest clause of FLD_ConditionList row `hash` (mp.h MpTalkCond): +4 ConditionType, +5 its row in the type's table;
// FLD_ConditionQuest +4 QuestFlag1, +6 1 when that is a quest and 0 when a purpose, +7 and +8 its state range.
static void talk_cond(uint64_t data, uint32_t hash, MpTalkCond *out) {
    memset(out, 0, sizeof *out);
    uint32_t id = table_hash_id(data, TAB_FLD_COND_LIST, hash);
    uint64_t row = id ? quest_row(data, TAB_FLD_COND_LIST, id, NULL) : 0;
    if (!row) return;
    out->type = (uint8_t)quest_u(row + 4, 1);
    uint64_t q = out->type == 3 ? quest_row(data, TAB_FLD_COND_QUEST, quest_u(row + 5, 2), NULL) : 0;
    if (!q) return;
    out->flag = (uint16_t)quest_u(q + 4, 2);
    out->is_quest = (uint8_t)quest_u(q + 6, 1);
    out->min = (uint8_t)quest_u(q + 7, 1);
    out->max = (uint8_t)quest_u(q + 8, 1);
}

// `first` and the events linked after it, added to ts->scene where they are scenes that set no story point: a talk is
// each player's own (story_talk), and a scene that sets a point is shared as the story's (scene_ask, scene_catch_up).
static void talk_chain(uint64_t g, const char *first, TalkScenes *ts) {
    char name[64], next[64];
    snprintf(name, sizeof name, "%s", first);
    for (int k = 0; k < TALK_CHAIN && *name; k++) {
        int had = 0;
        for (int j = 0; j < ts->n; j++) had |= quest_same_event(ts->scene[j], name);
        if (!had && ts->n < TALK_SCENES && !story_talk(name, 0) && !mp_event_story_set(g, name))
            snprintf(ts->scene[ts->n++], sizeof ts->scene[0], "%s", name);
        uint32_t self = 0;
        if (!mp_event_link(g, name, &self, next, sizeof next)) break;
        snprintf(name, sizeof name, "%s", next);
    }
}

// The scenes the talk task of `purpose` plays, in the order they play (none for a purpose with no talk task, a talk
// that only shows lines, or a purpose with an event column of its own, which plays the purpose's scene). Looked up
// once per purpose: the lookup reads several whole tables.
static const TalkScenes *talk_scenes(uint64_t g, uint64_t data, uint32_t purpose) {
    static TalkScenes cache[TALK_CACHE];
    static uint64_t cache_data;
    static unsigned next;
    if (data != cache_data) {
        memset(cache, 0, sizeof cache);
        cache_data = data;
        next = 0;
    }
    for (int k = 0; k < TALK_CACHE; k++)
        if (cache[k].purpose && cache[k].purpose == purpose) return &cache[k];
    TalkScenes *ts = &cache[next++ % TALK_CACHE];
    memset(ts, 0, sizeof *ts);
    ts->purpose = (uint16_t)purpose;
    uint64_t pblob = 0, prow = quest_row(data, TAB_QST_PURPOSE, purpose, &pblob);
    uint64_t task = prow ? quest_row(data, TAB_QST_TASK, quest_u(prow + 6, 2), NULL) : 0;
    char name[64];
    table_str(pblob, prow + 0xa, name, sizeof name);   // CallEventA ("" in most rows, which still have a string)
    if (!task || *name) return ts;
    for (int k = 0; k < 4; k++) {
        uint64_t slot = task + 5 + 11ull * k;   // as quest_path_finish reads them
        if (quest_u(slot, 1) != 1 || !quest_u(slot + 5, 1)) continue;   // a counted Talk task
        uint64_t talk = quest_row(data, TAB_QST_TASK_TALK, quest_u(slot + 1, 2), NULL);
        if (!talk) continue;
        static const uint32_t lists[] = {TAB_EVT_LIST_EV, TAB_EVT_LIST_FEV, TAB_EVT_LIST_QST};
        uint32_t own = quest_u(talk + 0xd, 4);
        for (int l = 0; own && l < 3; l++) {
            uint32_t id = table_hash_id(data, lists[l], own);
            if (id && mp_event_name(g, id, name, sizeof name)) {
                talk_chain(g, name, ts);
                break;
            }
        }
        uint32_t npc = table_hash_id(data, TAB_FLD_NPC_LIST, quest_u(talk + 5, 4));
        uint64_t nrow = npc ? quest_row(data, TAB_FLD_NPC_LIST, npc, NULL) : 0;
        uint32_t talks = nrow ? table_hash_id(data, TAB_NPC_TALKS, quest_u(nrow + 6, 4)) : 0;
        uint64_t trow = talks ? quest_row(data, TAB_NPC_TALKS, talks, NULL) : 0;
        for (int s = 0; trow && s < NPC_TALK_SETS; s++) {
            uint32_t set = quest_u(trow + 4 + 2ull * s, 2);
            uint64_t blob = 0, srow = set ? quest_row(data, TAB_TALK_SETS, set, &blob) : 0;
            for (int e = 0; srow && e < TALK_ENTRIES; e++) {
                uint64_t entry = srow + 8 + 9ull * e;
                uint32_t cond_hash = quest_u(entry, 4);
                if (!cond_hash) continue;
                table_str(blob, entry + 5, name, sizeof name);
                if (!*name) continue;
                MpTalkCond cond;
                talk_cond(data, cond_hash, &cond);
                if (mp_talk_owned(&cond, purpose)) talk_chain(g, name, ts);
            }
        }
    }
    if (ts->n) rt_log("mp: quest purpose %u is a talk that plays the scene %s%s", purpose, ts->scene[0],
                      ts->n > 1 ? " and the scenes linked after it" : "");
    return ts;
}

static int step_scene(Cpu *c, uint64_t g, uint64_t data, uint32_t purpose, char *out, size_t size);

// The purpose of an active quest of this game whose talk plays `event` (talk_scenes), while that purpose is the quest's
// current one here and its talk is not yet had (the talk task's flag is not 0xff); 0 for none. *entry_out (may be
// NULL) gets the quest's entry. A member at another purpose, or whose game does not have the quest, has no such step.
static uint32_t talk_step(uint64_t g, uint64_t qm, uint64_t data, const char *event, uint64_t *entry_out) {
    for (uint64_t node = world_rd64(qm + 0x70), guard = 0; node && guard < 1024; node = world_rd64(node), guard++) {
        uint64_t e = node + 0x18;
        uint32_t p = quest_u(e + 8, 4);
        if (!p || p > 0xffff || quest_state(data, quest_u(e, 4)) != 1) continue;
        const TalkScenes *ts = talk_scenes(g, data, p);
        int plays = 0, open = 0;
        for (int j = 0; j < ts->n; j++) plays |= quest_same_event(ts->scene[j], event);
        for (int k = 0; plays && k < 4; k++) {   // the task objects: +0x30 type, +0x3c branch, +0x40 flag index
            uint64_t t = world_rd64(e + 0x10 + 8ull * k);
            open |= t && quest_u(t + 0x30, 4) == 1 && quest_u(t + 0x3c, 4) && quest_u(data + 0x8700 + quest_u(t + 0x40, 4), 1) != 0xff;
        }
        if (!open) continue;
        if (entry_out) *entry_out = e;
        return p;
    }
    return 0;
}

// Completes the purposes `path` (`steps` of them) of the active quest `entry`, from its current one: every task of a
// purpose is finished through branch A with the game's own quest code, and the game then moves the quest on as after
// the player's own play (the last purpose's CallEventA, when it has one, is queued for the game to play). Only the
// task types in `types` (QUEST_SAFE, QUEST_ALL, QUEST_PARTY) are finished. `*whole` is set when every purpose
// was completed; the return is how many were.
// A talk on the way that plays a scene this game has not seen (talk_scenes, mp_talk_seen), or a Reach or Gimmick task
// whose event gimmick plays one (step_scene), ends the way there, as an event column does: its purpose is finished and
// the scene asked for by name (scene_request, which also has the events linked after it asked for in turn),
// `talk_scene` when given (the scene a member plays now), else the step's own. While the event system is not free for
// it, nothing is finished. A talk that plays no scene is finished as any other task.
static int quest_path_finish(Cpu *c, uint64_t g, uint64_t events, uint64_t qm, uint64_t data, uint64_t entry,
                             const uint32_t *path, int steps, uint32_t types, const char *event, const char *talk_scene,
                             int *whole) {
    static uint8_t list[0x28];      // main+0xce519c: u16 quest ids[16], u64 count at +0x20
    static uint32_t done_value;     // main+0xcef23c reads a u32 through its second argument
    static const uint8_t again[6] = {0, 0, 1, 2, 1, 2};   // main+0x14e0554, the action for a re-checked purpose
    *whole = 0;
    // u64 counts of queued CallEvents (+0x2d0) and undelivered task messages (+0x1f8), the byte "an event the purpose
    // waits for is playing" (+0x374), and bit 1 of the word at +0x488, set while messages are being delivered.
    if (world_rd64(qm + 0x2d0) || world_rd64(qm + 0x1f8) || quest_u(qm + 0x374, 1) || (quest_u(qm + 0x488, 4) & 2))
        return quest_stop("the quest manager is busy", event, 0);

    // The event system takes the request when its queue is empty and no scene this game asked for still has its link
    // to ask (story_link): a talk's scenes play as a chain, and tq001104 takes the player to map 28 before purpose
    // 510's scene there.
    int talk_at = -1, cut = 0;
    char step[64] = "";
    int events_free = events && world_rd64(events + 0xb48 + 0x58) == world_rd64(events + 0xb48 + 0x60) &&
                      !story.link_due && mp_elapsed_ns(plat_now_ns(), story.link_req_at) >= LINK_HOLD_NS;
    for (int i = 0; i < steps && talk_at < 0; i++) {
        const TalkScenes *ts = talk_scenes(g, data, path[i]);
        char here[64] = "";
        if (ts->n) snprintf(here, sizeof here, "%s", ts->scene[0]);
        else step_scene(c, g, data, path[i], here, sizeof here);
        int due = mp_talk_scene_due(*here != 0, mp_talk_seen(&story.talk_seen, path[i]), events_free);
        if (due == MP_TALK_WAIT) return quest_stop("a step on the way plays a scene, and the event system is not free for it", event, 0);
        if (due == MP_TALK_ASK) talk_at = i, snprintf(step, sizeof step, "%s", here);
    }
    if (talk_at >= 0) {
        cut = talk_at + 1 < steps;
        steps = talk_at + 1;
    }
    uint32_t quest_id = quest_u(entry, 4);   // read now: the entry is gone once the quest's last purpose is finished

    // Before touching anything: every purpose on the way must be finishable through branch A by task types that
    // are safe to force. QST_Task +4: 1 = every slot is needed, 2 = any one; slots of 11 bytes from +5:
    // +0 type, +1 id (u16), +5 branch (1 = A, 2 = B, 0 = not counted), +9 flag index (u16).
    for (int i = 0; i < steps; i++) {
        uint64_t row = quest_row(data, TAB_QST_PURPOSE, path[i], NULL);
        uint64_t task = quest_row(data, TAB_QST_TASK, quest_u(row + 6, 2), NULL);
        if (!task) return quest_stop("a purpose has no task row", event, 0);
        int all = quest_u(task + 4, 1) == 1, first = 0, usable = 0;
        for (int k = 0; k < 4; k++) {
            uint64_t slot = task + 5 + 11ull * k;
            uint32_t branch = quest_u(slot + 5, 1);
            if (!quest_u(slot + 1, 2) || !branch) continue;
            if (!first) first = (int)branch;
            if (all && !quest_type_forced(types, quest_u(slot, 1))) return quest_stop("a task on the way is not one to force", event, 0);
            usable |= branch == 1 && quest_type_forced(types, quest_u(slot, 1));
        }
        if (all ? first != 1 : !usable) return quest_stop("a purpose on the way does not end through branch A", event, 0);
    }

    int done = 0;
    for (int i = 0; i < steps; i++) {
        if (quest_u(entry + 8, 4) != path[i]) return quest_stop("the quest did not move to the expected purpose", event, done);
        uint64_t row = quest_row(data, TAB_QST_PURPOSE, path[i], NULL);
        uint64_t task_row = quest_row(data, TAB_QST_TASK, quest_u(row + 6, 2), NULL);
        int all = quest_u(task_row + 4, 1) == 1, forced = 0;
        uint64_t tasks[4];
        // First look, then write: main+0xce4fb4 takes the branch of the first finished task when any one is enough.
        for (int k = 0; k < 4; k++) {
            uint64_t t = tasks[k] = world_rd64(entry + 0x10 + 8ull * k);
            uint32_t branch = t ? quest_u(t + 0x3c, 4) : 0;
            int finished = t && quest_u(data + 0x8700 + quest_u(t + 0x40, 4), 1) == 0xff;
            if (!all && finished && branch && branch != 1) return quest_stop("this game already finished the purpose another way", event, done);
            int can = t && branch && (finished || quest_type_forced(types, quest_u(t + 0x30, 4)));
            if (all && t && branch && !can) return quest_stop("a task of the purpose is not one to force", event, done);
            if (!all && branch == 1 && can) forced = 1;
        }
        if (!all && !forced) return quest_stop("no branch A task of the purpose is one to force", event, done);
        forced = 0;
        for (int k = 0; k < 4; k++) {
            uint64_t t = tasks[k];
            uint32_t branch = t ? quest_u(t + 0x3c, 4) : 0;
            if (!t || !branch || (!all && (branch != 1 || forced))) continue;
            forced = 1;
            if (quest_u(data + 0x8700 + quest_u(t + 0x40, 4), 1) == 0xff) continue;
            if (!quest_type_forced(types, quest_u(t + 0x30, 4))) { forced = 0; continue; }
            done_value = 0xff;
            rt_call(c, MOD_MAIN_BASE + FN_TASK_SET, 2, t, (uint64_t)(uintptr_t)&done_value);
            rt_call(c, MOD_MAIN_BASE + FN_TASK_LOG, 2, t, (uint64_t)0);
        }
        // Once only: with a CallEvent it also puts the event in the manager's queue (+0x2a0).
        uint32_t code = (uint32_t)rt_call(c, MOD_MAIN_BASE + FN_PURPOSE_CHECK, 3, qm, entry, (uint64_t)0) & 0xff;
        if (code < 1 || code > 6) return quest_stop("the game does not take the purpose as finished", event, done);
        memset(list, 0, sizeof list);
        // 1 and 2 flag the purpose, delete its tasks and start the next purpose in the same entry; 3 to 6 delete the
        // tasks and leave the rest to the event (only the last purpose here has one).
        rt_call(c, MOD_MAIN_BASE + FN_PURPOSE_END, 4, qm, (uint64_t)(uintptr_t)list, entry, (uint64_t)code);
        done++;
        // The quests whose new purpose was already finished, as main+0xce1020 handles them after a message.
        uint64_t count = 0;
        for (uint64_t k = 0; memcpy(&count, list + 0x20, 8), k < count && k < 16; k++) {
            uint16_t quest = 0;
            memcpy(&quest, list + 2 * k, 2);
            uint64_t e = 0;
            for (uint64_t node = world_rd64(qm + 0x70), guard = 0; node && guard < 1024; node = world_rd64(node), guard++)
                if (quest_u(node + 0x10, 4) == quest) { e = node + 0x18; break; }
            if (!e) continue;
            uint32_t next = (uint32_t)rt_call(c, MOD_MAIN_BASE + FN_PURPOSE_CHECK, 3, qm, e, (uint64_t)1) & 0xff;
            if (next >= 1 && next <= 6)
                rt_call(c, MOD_MAIN_BASE + FN_PURPOSE_END, 4, qm, (uint64_t)(uintptr_t)list, e, (uint64_t)again[next - 1]);
        }
        if (i == talk_at) {
            const char *scene = talk_scene && *talk_scene ? talk_scene : step;
            scene_request(c, g, events, scene);
            mp_talk_seen_note(&story.talk_seen, path[i]);
            rt_log("mp: purpose %u of quest %u plays the scene %s (its talk's, or its gimmick's), which this game has not "
                   "played: the purpose is finished and this game asks for the scene (%s)", path[i], quest_id, scene, event);
        }
        if (code > 2 && i + 1 < steps) return quest_stop("the purpose waits for its event", event, done);
    }
    *whole = !cut;
    return done;
}

// Whether an event is a talk: a conversation the player starts at a person with the Talk prompt, which can be had
// again and can hold a shop or a choice of its own. 1 for a talk, 0 for a scene, -1 while the pose has no name yet for
// an event of the list that holds both kinds. The game's event lists (evt.bdat) tell them apart by name: the talk
// list (EVT_listTlk, ids from 20001) has "tlk" and "ask" events, and in the quest list (EVT_listQst, ids from
// 16001) a talk ends in "t" (sq000102t, the shopkeeper's) where the event a quest step starts ends in "f"
// (sq000106f). No quest purpose names a talk as its CallEventA and no talk sets a story point: a talk is not a
// step of the story that a game could be moved to, and each player's talk is that player's own.
static int story_talk(const char *event, uint32_t id) {
    const char *s = strrchr(event, '/');
    if (s) event = s + 1;
    size_t n = strcspn(event, ".");
    if (!n || *event == '#') return id >= 20000 ? 1 : id >= 16000 ? -1 : 0;
    return !strncmp(event, "tlk", 3) || !strncmp(event, "ask", 3) || event[n - 1] == 't';
}

// ---- event gimmicks: field scenes a gimmick of the map starts (cooperation spots and others)
//
// An event gimmick (GMK_Event, the class main+0x49e0c0 builds) puts its event on standby when the leader comes
// within 15 m, and asks its manager to start it (main+0x49e488) when the leader enters its trigger area or, for a
// Target 1 gimmick, presses A at it. The manager (GimmickManager + 0x688) starts the event once the field is free
// (main+0x4adcfc). Every gev_gmk_coop_* gimmick stands on a place of shape 1, a point (SYS_GimmickLocation): no
// trigger area is built for it (main+0x4d9e10), so its start comes from outside the gimmick, and in a party it never
// came. Run cont36, story 1073, gev_gmk_coop_ma01a_0170: Eve, alone, had it start two seconds after she reached its
// spot; Ann, Bea and Cal stood within 1.4 m of the spot for twelve minutes, out of battle, and their games kept it on
// standby. A party game therefore starts such a gimmick itself, through the gimmick's own start, when its leader
// stands at the spot (mp_gimmick_due): the gimmick checks its condition and makes the access report as it would.
// Other point gimmicks have a start of their own that does come in a party. The Keves Castle hangar's cargo lift
// (gev_gimmick_ma09a_castle_001, story 1253) is started by Ann's own game as she walks past its spot onto the lift
// (runs cont157 and cont158), and the bridge it makes stays. In run cont159 she walked past 3.9 m from the spot for a
// second, this game started it before hers did, and the event left a wall across the lift (z 968) on her game and on
// Cal's, who joined it: nobody could cross to the castle's elevator. So only a leader who stands still at the spot,
// for longer than a game that starts the gimmick itself takes, has it started here.

enum { GIMMICK_SAID_STARTED = 1, GIMMICK_SAID_REFUSED = 2, GIMMICK_SAID_BUSY = 4, GIMMICK_SAID_STUCK = 8 };
#define GIMMICK_STUCK_NS 6000000000ull   // a request this old that started nothing is looked into once
#define GIMMICK_ROWS_MAX 8               // GMK_Event rows of one event looked at (several places can play one event)

typedef struct {
    uint64_t gimmick;   // the gimmick object, 0 when this game has none loaded for the event
    uint32_t row;       // its GMK_Event row id
    uint8_t target;     // GMK_Event Target: 1 = the player presses A at an access point
    uint8_t shape;      // its place's shape: 2 sphere, 3 box, 4 cylinder have a trigger area; others are a point
    uint8_t waits;      // its condition holds: it still waits for its event here
    float spot[3];
} GimmickFound;

// The ids of the GMK_Event rows whose EventID is `event` (at most `max`), and their number. One pass over the table:
// its header is read once, then one read per row for the name.
static int gimmick_rows(uint64_t data, const char *event, uint32_t *ids, int max) {
    uint64_t obj = world_rd64(data + TABLES + 0x1480 + 8ull * TAB_GMK_EVENT), t = obj ? world_rd64(obj + 0x18) : 0;
    uint32_t h[8];   // +0xc rows, +0x10 first id, +0x20 row data, +0x24 row size, +0x28 strings (quest_row)
    int n = 0;
    if (!t || !plat_mem_read(t + 0xc, h, sizeof h)) return 0;
    for (uint32_t k = 0; k < h[0] && k < 0x4000 && n < max; k++) {
        uint32_t name = quest_u(t + h[5] + (uint64_t)k * h[6] + 0xa, 4);
        if (name && quest_same_event(event, (const char *)(uintptr_t)(t + h[7] + name))) ids[n++] = h[1] + k;
    }
    return n;
}

// The gimmick of GMK_Event row `id` that this game has loaded, as the gimmick manager finds it by the row's gimmick
// id; it must be of the event gimmick class and built from that row. 0 when there is none.
static int gimmick_load(Cpu *c, uint64_t g, uint32_t id, GimmickFound *f) {
    uint64_t manager = mp_game_system(g, SYS_GIMMICKS), data = manager ? mp_game_system(g, SYS_DATA) : 0;
    uint64_t row = data ? quest_row(data, TAB_GMK_EVENT, id, NULL) : 0;
    memset(f, 0, sizeof *f);
    uint64_t gimmick = row ? rt_call(c, MOD_MAIN_BASE + FN_GIMMICK_FIND, 2, manager, (uint64_t)quest_u(row, 4)) : 0;
    uint64_t place = gimmick ? world_rd64(gimmick + 0x10) : 0, location = gimmick ? world_rd64(gimmick + 0x18) : 0;
    if (!place || !location || world_rd64(gimmick) != world_rd64(MOD_MAIN_BASE + GMK_EVENT_VTABLE) + 16 ||
        quest_u(gimmick + 0x1a2, 2) != id || !plat_mem_read(place, f->spot, sizeof f->spot)) return 0;
    f->gimmick = gimmick;
    f->row = id;
    f->target = (uint8_t)quest_u(row + 8, 1);
    f->shape = (uint8_t)quest_u(location + 8, 1);
    f->waits = rt_call(c, MOD_MAIN_BASE + FN_GIMMICK_COND, 1, gimmick + 0x30) & 1;
    return 1;
}

// This game's event gimmick for `event`: one whose condition holds is taken first. Returns 1 when a GMK_Event row
// names the event (it is a gimmick event), with f->gimmick 0 when this game has no gimmick of it loaded; `rows` (may be
// NULL) gets the GMK_Event row ids, GIMMICK_ROWS_MAX at most, and `*n_rows` their number.
static int gimmick_find_rows(Cpu *c, uint64_t g, const char *event, GimmickFound *f, uint32_t *rows, int *n_rows) {
    uint64_t data = mp_game_system(g, SYS_GIMMICKS) ? mp_game_system(g, SYS_DATA) : 0;
    uint32_t ids[GIMMICK_ROWS_MAX];
    int n = data && *event && *event != '#' ? gimmick_rows(data, event, ids, GIMMICK_ROWS_MAX) : 0;
    memset(f, 0, sizeof *f);
    for (int k = 0; k < n && !f->waits; k++) {
        GimmickFound here;
        if (gimmick_load(c, g, ids[k], &here)) *f = here;
    }
    if (rows) memcpy(rows, ids, sizeof(uint32_t) * (size_t)n);
    if (n_rows) *n_rows = n;
    return n != 0;
}

static int gimmick_find(Cpu *c, uint64_t g, const char *event, GimmickFound *f) {
    return gimmick_find_rows(c, g, event, f, NULL, NULL);
}

// The field event a Reach or Gimmick task of `purpose` has its gimmick play (GMK_Event EventID), copied to out: the
// scene of a step whose purpose has no event column. Quest 85 purpose 510 "Module Warehouse" is a Reach task on the
// event gimmick defba544 at the Module Warehouse (map 28), which plays tq001106f as the player walks in. In run cont418
// Ann's game played it there; the members' games, left on map 18, had the purpose finished by the catch-up with no
// scene. Only the GMK_Event rows of the map this game is on are loaded (table 0x10 holds that map's), so the scene is
// known once the game is there: a game elsewhere has the step finished without it, as before. Left out: a talk, a
// scene that sets a story point (the story's: scene_catch_up), and a gimmick that no longer waits for its event here
// (this game played it). Returns whether there is such a scene.
#define TAB_QST_TASK_REACH 0xe4   // QST_TaskReach: +4 TargetID, a gimmick id (QST_Task slot type 4)
static int step_scene(Cpu *c, uint64_t g, uint64_t data, uint32_t purpose, char *out, size_t size) {
    uint64_t pblob = 0, prow = quest_row(data, TAB_QST_PURPOSE, purpose, &pblob);
    uint64_t task = prow ? quest_row(data, TAB_QST_TASK, quest_u(prow + 6, 2), NULL) : 0;
    char name[64];
    out[0] = 0;
    table_str(pblob, prow + 0xa, name, sizeof name);
    if (!task || *name) return 0;
    for (int k = 0; k < 4; k++) {
        uint64_t slot = task + 5 + 11ull * k;
        uint32_t type = quest_u(slot, 1);
        if ((type != 4 && type != 9) || !quest_u(slot + 5, 1)) continue;   // a counted Reach or Gimmick task
        uint64_t trow = quest_row(data, type == 4 ? TAB_QST_TASK_REACH : TAB_QST_TASK_GMK, quest_u(slot + 1, 2), NULL);
        uint32_t row = trow ? table_hash_id(data, TAB_GMK_EVENT, quest_u(trow + 4, 4)) : 0;
        uint64_t blob = 0, grow = row ? quest_row(data, TAB_GMK_EVENT, row, &blob) : 0;
        if (!grow) continue;
        table_str(blob, grow + 0xa, name, sizeof name);
        if (!*name || story_talk(name, 0) || mp_event_story_set(g, name)) continue;
        GimmickFound f;
        if (gimmick_load(c, g, row, &f) && !f.waits) continue;
        snprintf(out, size, "%s", name);
        return 1;
    }
    return 0;
}

// Whether a purpose's task row has a counted Gimmick task (slot type 9) on gimmick `id` (QST_TaskGimmick +4).
static int purpose_names_gimmick(uint64_t data, uint64_t purpose_row, uint32_t id) {
    uint64_t task = quest_row(data, TAB_QST_TASK, quest_u(purpose_row + 6, 2), NULL);
    for (int k = 0; task && k < 4; k++) {
        uint64_t slot = task + 5 + 11ull * k;
        if (quest_u(slot, 1) != 9 || !quest_u(slot + 5, 1)) continue;
        uint64_t row = quest_row(data, TAB_QST_TASK_GMK, quest_u(slot + 1, 2), NULL);
        if (row && quest_u(row + 4, 4) == id) return 1;
    }
    return 0;
}

// Whether a purpose after the current one of an active quest of this game (NextPurposeA, 64 at most) has a Gimmick task
// on gimmick `id`, while no current purpose has one: this game has that gimmick's step ahead of it, with other steps
// between. The Keves Castle hangar (story 1253): quest 4's purposes 198 and 199 open the doors 1056 and 1055 (Gimmick
// tasks on the doors), and 200 is the device castle_002 (a Gimmick task on its event gimmick, which moves the hangar's
// bridges). In run cont154 Ann used the device while Bea's and Cal's games were still at 198 with door 1056 shut in
// front of them; both were brought to her and their own gimmicks played gev_gimmick_ma09a_castle_002. Its task did not
// count there (not their current purpose), the gimmick never waits again, and their doors stayed shut: in run cont163
// Bea's game (at 199) had door 1055 beyond its raised bridge, and Cal's (at 200) a device that will not start again.
static int gimmick_task_later(uint64_t qm, uint64_t data, uint32_t id) {
    int later = 0;
    for (uint64_t node = world_rd64(qm + 0x70), guard = 0; node && guard < 1024; node = world_rd64(node), guard++) {
        uint32_t p = quest_u(node + 0x18 + 8, 4);
        uint64_t row = quest_row(data, TAB_QST_PURPOSE, p, NULL);
        if (row && purpose_names_gimmick(data, row, id)) return 0;
        for (int k = 0; row && k < 64 && !later; k++) {
            p = quest_u(row + 8, 2);                                    // NextPurposeA; 0x7530 and 0x7531 end the quest
            row = p && p < 0x7530 ? quest_row(data, TAB_QST_PURPOSE, p, NULL) : 0;
            later = row && purpose_names_gimmick(data, row, id);
        }
    }
    return later;
}

// The kind of the event `event` a party member plays now (mp.h, MpFieldEvent), and whether this game still has it
// ahead. A quest step is ahead when this game's main-story quest leads to the purpose that starts it
// (quest_step_complete can then start it here), and not when this game finished that purpose in an earlier session
// or is several scenes short of it: a story point spans many purposes, so two games at one point can be on either
// side of a scene. A gimmick event is ahead while this game's gimmick for it still waits (its condition holds; the
// event's own commands end that, as flag 1818 ends gev_gmk_coop_ma01a_0170's). Ahead too while the data cannot be
// read; an event the pose has no name for yet waits for its name.
// A scene that a talk plays is a quest step too when the talk is the task of a purpose this game's quest is at, its
// talk not yet had here (talk_step): `*talk_purpose` gets that purpose, and this game, brought to the member,
// finishes it and plays the scene (talk_join). A talk scene of a purpose this game is not at stays a scene
// (scene_ask), so a game that had the talk already, or never had the quest, plays nothing for it.
static MpFieldEvent field_event(Cpu *c, uint64_t g, const char *event, uint32_t id, int same_point,
                                uint32_t *talk_purpose) {
    MpFieldEvent e = {.same_point = (uint8_t)same_point, .ahead = 1};
    *talk_purpose = 0;
    int talk = story_talk(event, id);
    e.kind = talk > 0 ? MP_EV_TALK : talk < 0 ? MP_EV_UNNAMED : MP_EV_SCENE;
    uint64_t qm = mp_game_system(g, SYS_QUEST), data = mp_game_system(g, SYS_DATA);
    if (e.kind != MP_EV_SCENE || !data || !*event || *event == '#') return e;
    if (qm && quest_calls(data, event)) {
        uint32_t path[QUEST_STEPS_MAX];
        int steps = 0;
        e.kind = MP_EV_QUEST_STEP;
        e.ahead = same_point && quest_reach(qm, data, event, NULL, 0, path, &steps) != 0;
        return e;
    }
    GimmickFound f;
    uint32_t rows[GIMMICK_ROWS_MAX];
    int n_rows = 0;
    if (gimmick_find_rows(c, g, event, &f, rows, &n_rows)) {
        e.kind = MP_EV_GIMMICK;
        e.ahead = !f.gimmick || f.waits;   // not loaded here yet: it can still wait, as far as this game can tell
        // A gimmick that a later purpose of this game's quests is about (gimmick_task_later) is that purpose's to
        // start: played now, its task would not count, and the steps before it (a door to open) would be skipped.
        for (int k = 0; qm && k < n_rows && !e.later; k++) {
            uint64_t row = quest_row(data, TAB_GMK_EVENT, rows[k], NULL);
            e.later = row && gimmick_task_later(qm, data, quest_u(row, 4));
        }
        if (e.later) e.ahead = 0;
    }
    if (e.kind == MP_EV_SCENE && qm && (*talk_purpose = talk_step(g, qm, data, event, NULL)) != 0) e.kind = MP_EV_QUEST_STEP;
    return e;
}

// A member plays the scene of a talk whose purpose this game's quest is at (field_event, talk_step), and this game was
// brought to them: it finishes the purpose and asks for that scene, as its own talk would have had it play
// (quest_path_finish). Returns whether the scene was asked for.
static int talk_join(Cpu *c, uint64_t g, uint64_t events, const char *event, const char *member) {
    uint64_t qm = mp_game_system(g, SYS_QUEST), data = mp_game_system(g, SYS_DATA), entry = 0;
    uint32_t p = qm && data ? talk_step(g, qm, data, event, &entry) : 0;
    if (!p || p != story.join_talk) {
        rt_log("mp: %s plays %s, the scene of the talk of purpose %u; this game's quest is no longer at that talk", member,
               event, story.join_talk);
        return 0;
    }
    char what[96];
    uint32_t quest = quest_u(entry, 4);
    snprintf(what, sizeof what, "%s's talk scene %s", member, event);
    int whole = 0, done = quest_path_finish(c, g, events, qm, data, entry, &p, 1, QUEST_PARTY, what, event, &whole);
    if (done)
        rt_log("mp: %s plays %s, the scene of the talk of quest %u purpose %u, which this game's quest is at: the purpose is "
               "finished here and this game plays the scene with them", member, event, quest, p);
    return done && mp_talk_seen(&story.talk_seen, p);
}

// The gimmick event manager a gimmick asks (main+0x4a9580, then +0x688): +0xa00 the request's event name,
// +0xab0 a request is pending, +0xac0 its event was asked of the event system.
static uint64_t gimmick_requests(uint64_t gimmick) {
    uint64_t manager = world_rd64(world_rd64(world_rd64(gimmick + 8) + 8) + 0x10);
    return manager ? world_rd64(manager + 0x688) : 0;
}

// Why a request of this game's gimmick manager started nothing: the three checks main+0x4adcfc makes before it asks
// the event system, and what the last of them reads (main+0x1a08d8: the interlink records main+0x22e2c4 looks at,
// the battle object's +0x4a0 timer).
static void gimmick_stuck(Cpu *c, const char *event, uint64_t requests) {
    uint8_t pending = (uint8_t)quest_u(requests + 0xab0, 1), asked = (uint8_t)quest_u(requests + 0xac0, 1);
    char name[64] = "";
    uint32_t len = quest_u(requests + 0xa80, 4);
    if (len && len < sizeof name) plat_mem_read(requests + 0xa00, name, len);
    if (!pending) {
        rt_log("mp: event gimmick %s: no event started for 6 s and its manager holds no pending request (the gimmick's "
               "condition did not hold, or the request was taken and lost)", event);
        return;
    }
    int ready = (int)(rt_call(c, MOD_MAIN_BASE + FN_GIMMICK_READY, 1, requests) & 1);
    int world = (int)(rt_call(c, MOD_MAIN_BASE + FN_EVENT_FREE, 1, world_rd64(requests)) & 1);
    int field = (int)(rt_call(c, MOD_MAIN_BASE + FN_FIELD_FREE, 0) & 1);
    uint64_t links = world_rd64(world_rd64(MOD_MAIN_BASE + LINKS)), battle = world_rd64(world_rd64(MOD_MAIN_BASE + BATTLE));
    char held[96] = "";
    for (int pair = 0, at = 0; links && pair < 3; pair++) {
        uint64_t r = links + (uint64_t)pair * LINK;
        at += snprintf(held + at, sizeof held - (size_t)at, "%s%u/%u/%u", pair ? " " : "", quest_u(r + 0xe4, 1),
                       quest_u(r + LINK_STEP, 1), quest_u(r + LINK_BODY, 4));
    }
    float timer = 0.0f;
    if (battle) plat_mem_read(battle + 0x4a0, &timer, sizeof timer);
    rt_log("mp: event gimmick %s: its manager holds the request (%s, asked of the event system %u) and starts nothing: "
           "manager free %d, world free %d, no battle, chain or interlink %d (interlinks on/step/body %s, battle timer %.2f)",
           event, name, asked, ready, world, field, held, timer);
}

// A party game starts the event gimmick that waits on standby when its leader stands at the gimmick's spot. Only a
// gimmick without an access point and without a trigger area of its own: the game starts the others itself, at the
// player's A and in their area. A request that starts nothing is looked into once (gimmick_stuck).
static void gimmick_share(Cpu *c, uint64_t g, const MpView *v, const MpPose *me, int field, uint64_t now_ns) {
    WorldEventPlayer players[WORLD_EVENT_PLAYERS];
    int count = mp_me_in(&v->party) >= 0 ? world_event_players(g, players, WORLD_EVENT_PLAYERS) : 0, waiting = -1;
    // A game brought to a member for their event gimmick starts that gimmick only, not the first one waiting there: at
    // Zain's Talon in run cont312, Ann used sq001207f and the games of Bea and Dee, moved to her, started sq001234f,
    // one of fourteen gimmicks on standby within 25 m of it, and played that scene instead.
    char want[64] = "";
    if (story.join_active && *story.with && story.join_kind == MP_EV_GIMMICK && story.join_event)
        mp_event_name(g, story.join_event, want, sizeof want);
    for (int k = 0; k < count; k++) {
        if (!players[k].standby) waiting = -2;   // another event loads or plays: the field is not free
        else if (waiting == -1 && players[k].kind == 3 && (!*want || !strcmp(players[k].name, want))) waiting = k;
    }
    if (waiting < 0) {
        if (waiting == -1) memset(&story.gimmick, 0, sizeof story.gimmick);
        return;
    }
    const char *event = players[waiting].name;
    GimmickFound f;
    if (strcmp(story.gimmick.event, event)) {
        memset(&story.gimmick, 0, sizeof story.gimmick);
        snprintf(story.gimmick.event, sizeof story.gimmick.event, "%s", event);
        story.gimmick.named = (uint8_t)gimmick_find(c, g, event, &f);
        story.gimmick.row = f.gimmick ? f.row : 0;
        story.gimmick.looked = now_ns;
    }
    if (!story.gimmick.named || !field) return;
    if (!story.gimmick.row || !gimmick_load(c, g, story.gimmick.row, &f)) {
        // Not loaded when it went on standby, or unloaded since: looked for again once a second.
        if (mp_elapsed_ns(now_ns, story.gimmick.looked) < SEC_NS) return;
        story.gimmick.looked = now_ns;
        gimmick_find(c, g, event, &f);
        story.gimmick.row = f.gimmick ? f.row : 0;
    }
    if (!f.gimmick || f.target == 1 || (f.shape >= 2 && f.shape <= 4)) return;
    uint64_t requests = gimmick_requests(f.gimmick);
    int joined = story.join_active && *story.with;
    int due = mp_gimmick_due(f.spot, me->pos, joined, story.gimmick.at, &story.gimmick.since, now_ns);
    if (story.gimmick.asked) {
        if (!story.gimmick.since) story.gimmick.asked = 0;   // the leader left the spot: coming back asks again
        else if (!(story.gimmick.said & GIMMICK_SAID_STUCK) && requests && mp_elapsed_ns(now_ns, story.gimmick.asked) >= GIMMICK_STUCK_NS) {
            story.gimmick.said |= GIMMICK_SAID_STUCK;
            gimmick_stuck(c, event, requests);
        }
        return;
    }
    if (!due) return;
    if (!f.waits) {
        if (!(story.gimmick.said & GIMMICK_SAID_REFUSED))
            rt_log("mp: event gimmick %s: the leader stands at its spot and its condition does not hold in this game; it is not started", event);
        story.gimmick.said |= GIMMICK_SAID_REFUSED;
        story.gimmick.asked = now_ns;
        return;
    }
    if (requests && (quest_u(requests + 0xab0, 1) || quest_u(requests + 0xac0, 1))) {
        // The game asked already (its own start, or another gimmick's). Should that request start nothing while the
        // leader stays, why is said once, as for this game's own request.
        if (!(story.gimmick.said & GIMMICK_SAID_BUSY))
            rt_log("mp: event gimmick %s: the leader stands at its spot and the gimmick event manager holds a request "
                   "already; this game waits for it", event);
        story.gimmick.said |= GIMMICK_SAID_BUSY;
        if (!(story.gimmick.said & GIMMICK_SAID_STUCK) && mp_elapsed_ns(now_ns, story.gimmick.since) >= GIMMICK_STUCK_NS) {
            story.gimmick.said |= GIMMICK_SAID_STUCK;
            gimmick_stuck(c, event, requests);
        }
        return;
    }
    story.gimmick.asked = now_ns;
    rt_call(c, MOD_MAIN_BASE + FN_GIMMICK_EVENT, 1, f.gimmick);
    float dx = me->pos[0] - f.spot[0], dz = me->pos[2] - f.spot[2];
    if (joined)
        rt_log("mp: event gimmick %s started by %s: this game was brought to its spot and its own gimmick starts it there", event, story.with);
    else if (!(story.gimmick.said & GIMMICK_SAID_STARTED))
        rt_log("mp: event gimmick %s started by %s: the leader stood still %.1f m from its spot (%.1f, %.1f, %.1f) for %.1f s and "
               "this game asks the gimmick to start it; party members near join it", event, mp_client_name(),
               sqrtf(dx * dx + dz * dz), f.spot[0], f.spot[1], f.spot[2], MP_GIMMICK_DWELL_MS / 1000.0);
    story.gimmick.said |= GIMMICK_SAID_STARTED;
}

// The access gate (mp.h, mp_access_gate). The game hands an A press at an access point to its gimmick through
// main+0x4d97d0, which drops the press while the world state's byte +0xe9 has bit 0 set (the "state bit" of the
// staged log) or while the gimmick event manager holds a request whose gimmick still exists (main+0x4adc28). The
// manager holds a request from a gimmick's start (main+0x4adb9c) until the event it asked for has ended: its listener
// (main+0x4ad6b4) clears the request at that event's end. A request asked of an event that never plays, or never
// ends, keeps every access point of the game shut for as long as the map stays loaded.
// In run cont38 (story 1076, quest 121 purpose 729) A at the ether channel did nothing on Ann's game for fifteen
// minutes, where Eve's game, outside the party, harvested it at the first press. Ann's game had the quest's next
// event, sq000204f, on standby when a battle began there. The event player went from standby to loading and was gone
// with the battle, and it was on standby again after the battle. Eve's game had no battle at the channel. The run has
// no line that says whether Ann's manager held a request then: the lines below are there to tell.
// On each A press in the field of a party game, the gate is checked here. A press the game drops is logged with the
// reason. A request held MP_ACCESS_STALE_MS in a free field is let go as the listener lets one go, without telling its
// gimmick: the manager's flags are cleared and its hold on the world state (+0xac8) ends. The press after that reaches
// the access point.
static void access_gate(Cpu *c, uint64_t g, int party, int field, int pressed, uint64_t now_ns) {
    uint64_t manager = party ? mp_game_system(g, SYS_GIMMICKS) : 0, requests = manager ? world_rd64(manager + 0x688) : 0;
    if (!requests) {
        memset(&story.gate, 0, sizeof story.gate);
        return;
    }
    uint64_t gimmick = rt_call(c, MOD_MAIN_BASE + FN_GIMMICK_HELD, 1, requests);
    char name[64] = "";
    uint32_t len = gimmick ? quest_u(requests + 0xa80, 4) : 0;
    if (len && len < sizeof name) plat_mem_read(requests + 0xa00, name, len);
    if (!gimmick || strcmp(name, story.gate.name)) {
        snprintf(story.gate.name, sizeof story.gate.name, "%s", name);
        story.gate.since = 0;
        story.gate.held = gimmick ? now_ns : 0;
    }
    WorldEventPlayer players[WORLD_EVENT_PLAYERS];
    int count = world_event_players(g, players, WORLD_EVENT_PLAYERS), loading = 0, standby = 0;
    for (int k = 0; k < count; k++) {
        loading |= !players[k].standby;
        standby |= players[k].standby;
    }
    const uint8_t *st = world_state(c, g);
    int state_bit = st && (st[0xe9] & 1);
    int gate = mp_access_gate(gimmick != 0, field && !loading && !state_bit, pressed, &story.gate.since, now_ns);
    uint8_t asked = (uint8_t)quest_u(requests + 0xac0, 1);
    float held_s = story.gate.held ? (float)(mp_elapsed_ns(now_ns, story.gate.held) / 1000000ull) / 1000.0f : 0.0f;
    if (gate == MP_ACCESS_RELEASE) {
        rt_call(c, MOD_MAIN_BASE + FN_STATE_HOLD, 2, requests + 0xac8, (uint64_t)0);
        static const uint8_t zero[3];
        memcpy((void *)(uintptr_t)(requests + 0xab0), zero, 1);   // pending
        memcpy((void *)(uintptr_t)(requests + 0xac0), zero, 3);   // asked of the event system, and its two answers
        rt_log("mp: A was pressed at an access point while the gimmick event manager held the request %s (asked of the "
               "event system %u) for %.1f s, %.1f s of it in a free field with no event loading (an event on standby %d): "
               "the request is let go so the access points answer",
               name[0] ? name : "without an event", asked, held_s, (float)(mp_elapsed_ns(now_ns, story.gate.since) / 1000000ull) / 1000.0f, standby);
        memset(&story.gate, 0, sizeof story.gate);
        return;
    }
    if (!pressed || !field || (!gimmick && !state_bit) || !mp_log_due(&story.gate.said, now_ns, 10000)) return;
    if (state_bit)
        rt_log("mp: A was pressed in the field and no access point gets it: the world state bit is set (an event or a "
               "lock holds the world)");
    else
        rt_log("mp: A was pressed in the field and no access point gets it: the gimmick event manager holds the request %s "
               "(asked of the event system %u) for %.1f s; an event loads or plays %d, one is on standby %d. It is let go "
               "at a press once it has been held %d s in a free field", name[0] ? name : "without an event", asked, held_s,
               loading, standby, MP_ACCESS_STALE_MS / 1000);
}

uint16_t mp_story_point(void) { return story.point; }

void mp_story_cancel_join(void) {
    if (story.join_active) {
        story.join_active = 0;
        story.with[0] = 0;
    }
}

#define QUEUE_HELD_NS (20ull * SEC_NS)   // a queued quest event refused this long is logged with each check
#define QUEUE_SAY_NS  (30ull * SEC_NS)   // and again after this long while it still waits

// Bit 0 of the game state `id` (main+0x6761f8(document, id, 0) reads it from the menu manager's state list).
static int game_state_on(uint64_t g, uint32_t id) {
    uint64_t list = world_rd64(mp_game_system(g, SYS_MENU) + 0x38);
    uint32_t word = 0;
    return list && plat_mem_read(list + 0x10 + 4ull * id, &word, 4) ? (int)(word & 1) : -1;
}

// One of the checks main+0x1a08d8 makes, called as it calls it: the object behind `slot`, then 0 when `args` is 2.
static int screen_check(Cpu *c, uint64_t slot, uint64_t fn, int args) {
    uint64_t obj = world_rd64(world_rd64(MOD_MAIN_BASE + slot));
    return obj ? (int)(rt_call(c, MOD_MAIN_BASE + fn, args, obj, (uint64_t)0) & 1) : -1;
}

// The quest manager plays a queued CallEvent (the deque at +0x2a0, its count at +0x2d0) from main+0xce1604 once three
// checks let it: the world state byte +0xe9 (bits 0, 2, 3), main+0xd6896c (no battle and no menu: game states 0x29,
// 0x0a, 0x27, 0x25 (set at a battle's start by main+0x9c8360) and 0x26, lock bit 11 of the world state, bit 9 of the
// word at +0x88 of system 0x1b517e8, system 0x1b515b8's +0x18 and +0x58c, state +0xea bit 0) and main+0x1a08d8 (no
// screen of the field's own up, the time manager's +0x4a0 not above 0, and main+0xbfff70). While one refuses, the
// manager holds the world with its own hold at +0x4c0 (mask 0x3d) and asks again the next frame. A queued event held
// for QUEUE_HELD_NS is logged with every check, for a game whose story stays behind its party's: in run cont96 the
// watcher's ev03125100 waited 40 minutes, most of it in a battle its game never ended.
static void quest_queue_watch(Cpu *c, uint64_t g, uint64_t now_ns) {
    static uint64_t held_since, said_at;
    uint64_t qm = mp_game_system(g, SYS_QUEST);
    uint8_t on = 0;
    if (!qm || !world_rd64(qm + 0x2d0) || !plat_mem_read(qm + 0x4c0 + 0xc, &on, 1) || !on) {
        held_since = 0;
        return;
    }
    if (!held_since) held_since = now_ns ? now_ns : 1;
    if (mp_elapsed_ns(now_ns, held_since) < QUEUE_HELD_NS || (said_at && mp_elapsed_ns(now_ns, said_at) < QUEUE_SAY_NS)) return;
    said_at = now_ns;
    uint64_t start = world_rd64(qm + 0x2c8), block = world_rd64(world_rd64(qm + 0x2a8) + start / 0x30 * 8);
    char name[0x41] = {0};
    if (block) plat_mem_read(block + start % 0x30 * 0x54 + 4, name, 0x40);
    const uint8_t *st = world_state(c, g);
    uint32_t lock = 0, sys_a = 0;
    int32_t sys_b_count = 0;
    if (st) memcpy(&lock, st + 0xe4, 4);
    uint64_t a = mp_game_system(g, 0x1b517e8ull), b = mp_game_system(g, 0x1b515b8ull);
    if (a) plat_mem_read(a + 0x88, &sys_a, 4);
    if (b) plat_mem_read(b + 0x58c, &sys_b_count, 4);
    uint64_t document = world_rd64(qm + 8), clock_mgr = world_rd64(world_rd64(MOD_MAIN_BASE + 0x1b4c820ull));
    float wait = 0;
    if (clock_mgr) plat_mem_read(clock_mgr + 0x4a0, &wait, 4);
    int whole2 = document ? (int)(rt_call(c, MOD_MAIN_BASE + 0xd6896cull, 1, document) & 1) : -1;
    int whole3 = (int)(rt_call(c, MOD_MAIN_BASE + 0x1a08d8ull, 0) & 1);
    rt_log("mp: quest event %s has waited %u s in the quest manager's queue (%llu queued): world state e9 %02x ea %02x lock %08x; "
           "battle and menu check %d (states 29:%d 0a:%d 27:%d 25:%d 26:%d, system a %08x, system b %llx/%d); "
           "screen check %d (%d %d %d %d %d, time %.2f)", name, (unsigned)(mp_elapsed_ns(now_ns, held_since) / SEC_NS),
           (unsigned long long)world_rd64(qm + 0x2d0), st ? st[0xe9] : 0, st ? st[0xea] : 0, lock, whole2,
           game_state_on(g, 0x29), game_state_on(g, 0x0a), game_state_on(g, 0x27), game_state_on(g, 0x25), game_state_on(g, 0x26),
           sys_a, (unsigned long long)(b ? world_rd64(b + 0x18) : 0), sys_b_count, whole3,
           screen_check(c, 0x1b4c858ull, 0x1a2f98ull, 2), screen_check(c, 0x1b4aa60ull, 0x1aff2cull, 2),
           screen_check(c, 0x1b4c878ull, 0x22e2c4ull, 1), screen_check(c, 0x1b4c860ull, 0x233df4ull, 1),
           screen_check(c, 0x1b4c868ull, 0x223724ull, 1), (double)wait);
}

// Asks this game's event system for the scene `event` by name, and notes the event it links to (mp_event_link). The
// game plays a chain of linked events through when it starts the first itself, but stops after a scene asked for so:
// story_link asks for the link once the scene has ended.
static void scene_request(Cpu *c, uint64_t g, uint64_t events, const char *event) {
    snprintf(story.scene_name, sizeof story.scene_name, "%s", event);
    rt_call(c, MOD_MAIN_BASE + FN_ASK_NEW, 1, (uint64_t)(uintptr_t)story.ask);
    rt_call(c, MOD_MAIN_BASE + FN_ASK_NAME, 2, (uint64_t)(uintptr_t)story.ask, (uint64_t)(uintptr_t)story.scene_name);
    rt_call(c, MOD_MAIN_BASE + FN_ASK, 2, events, (uint64_t)(uintptr_t)story.ask);
    story.link_to = mp_event_link(g, event, &story.link_after, story.link_name, sizeof story.link_name);
    if (!story.link_to) story.link_after = 0;
    story.link_req_at = plat_now_ns();
    story.link_due = 0;
}

static void member_event_note(uint32_t id, uint64_t now_ns) {
    for (int i = 0; i < MEMBER_EVENTS; i++)
        if (story.member_ev[i].id == id) {
            story.member_ev[i].ns = now_ns;
            return;
        }
    unsigned slot = story.member_evs++ % MEMBER_EVENTS;
    story.member_ev[slot].id = id;
    story.member_ev[slot].ns = now_ns;
}

static int member_event_played(uint32_t id, uint64_t now_ns) {
    for (int i = 0; i < MEMBER_EVENTS; i++)
        if (story.member_ev[i].id == id && mp_elapsed_ns(now_ns, story.member_ev[i].ns) < MEMBER_EVENTS_NS) return 1;
    return 0;
}

// Asks this game's event system to play a member's scene that nothing here would start: no quest purpose calls it and
// no gimmick starts it (field_event, MP_EV_SCENE), and it moves the story on from this game's point (evt.bdat
// ScenarioFlag, mp_event_story_set), which the member's game and this one share. The camp's Rest starts such a scene:
// ev04060100 at Titan Rock Camp sets point 1193, which purpose 89 "Rest up at the Titan Rock Camp" waits for. In run
// cont121 Ann rested there and played it alone; Bea's and Cal's games were brought to her and started nothing, the
// watcher's game finished purpose 89 later with no scene, and Cal's player rested once Ann's story had gone on. The
// game sets the point from the scene's own script (main+0x4207b8 calls the setter main+0x303618), so a scene asked
// for here moves this game's story as the member's did; a scene that sets no later point, or a scene this game's own
// trigger starts within SCENE_ASK_NS of the join, is left alone. behind: 0 for the scene of a join, 1 for a scene a
// member's game went past (scene_catch_up), 2 for such a scene that a gimmick starts, on a watcher's game. Returns
// whether it asked.
static int scene_ask(Cpu *c, uint64_t g, uint64_t events, const char *event, const char *member, int behind) {
    uint32_t sets = mp_event_story_set(g, event);
    uint64_t first = events ? world_rd64(events + 0xb48 + 0x58) : 0, end = events ? world_rd64(events + 0xb48 + 0x60) : 0;
    if (!events || first != end) {
        rt_log("mp: %s's scene %s starts nothing here and no quest or gimmick starts it; it is not asked for, as the "
               "event system %s", member, event, events ? "has a request queued" : "was not found");
        return 0;
    }
    if (sets <= story.point) {
        rt_log("mp: %s's scene %s starts nothing here and no quest or gimmick starts it; it sets %s, so this game does "
               "not ask for it", member, event, sets ? "no later point of the story" : "no point of the story");
        return 0;
    }
    scene_request(c, g, events, event);
    if (behind == 2)
        rt_log("mp: %s's game went on past the scene %s, which a gimmick starts; this player only watches, and the "
               "watched character walks into no trigger of this game's: the scene sets point %u of the story, after this "
               "game's %u, so this game asks to play it", member, event, sets, story.point);
    else if (behind)
        rt_log("mp: %s's game went on past the scene %s, which no quest purpose calls and no gimmick starts; it sets "
               "point %u of the story, after this game's %u, so this game asks to play it", member, event, sets, story.point);
    else
        rt_log("mp: %s plays the scene %s, which no quest purpose calls and no gimmick starts (a camp's Rest, for one); "
               "it sets point %u of the story, after this game's %u, so this game asks to play it too", member, event, sets, story.point);
    return 1;
}

// A member who went on through scenes that nothing here starts, faster than this game could join them: a camp's
// Rest can play several, a story point each, and in run cont136 Ann's game, skipping them, went from point 1208 to 1212
// in a second while the members' games were still in the first. This game asks for the scene that sets its next
// point (evt.bdat, mp_event_setting), one at a time and never past the member's point, as scene_ask does for a joined
// scene. A scene a quest purpose calls or a gimmick starts is left to them (quest_step_complete, gimmick_share), but a
// watcher's game asks for a gimmick's scene too: the watched character stands wherever its holder's game puts it. In
// run cont138 Dee's game was brought to Ann for ev04180100, whose gimmick loaded the scene, but Taion was put back
// where Bea stood before it began; the game dropped it and Dee's story stayed at point 1213 while the party's went on.
static void scene_catch_up(Cpu *c, uint64_t g, uint64_t events, const char *member, uint32_t upto, uint64_t now_ns) {
    char name[64];
    if (story.link_due || mp_elapsed_ns(now_ns, story.link_req_at) < LINK_HOLD_NS) return;   // story_link goes first
    uint32_t sets = mp_event_setting(g, story.point, upto, name, sizeof name);
    if (!sets || (sets == story.catch_scene_point && mp_elapsed_ns(now_ns, story.catch_scene_at) < SCENE_CATCH_NS)) return;
    int again = sets == story.catch_scene_point;
    story.catch_scene_point = sets;
    story.catch_scene_at = now_ns;
    uint64_t data = mp_game_system(g, SYS_DATA);
    GimmickFound f;
    int quest = data && quest_calls(data, name), gimmick = data && !quest && gimmick_find(c, g, name, &f);
    if (gimmick && mp_game_spectating()) {
        scene_ask(c, g, events, name, member, 2);
        return;
    }
    if (!data || quest || gimmick) {
        if (!again)
            rt_log("mp: %s is at a later point of the story; the scene %s sets this game's next one (%u), and %s starts it here",
                   member, name, sets, !data ? "nothing readable" : quest ? "a quest step" : "a gimmick");
        return;
    }
    scene_ask(c, g, events, name, member, 1);
}

// The event that a scene this game asked for links to, once the scene has ended here and the field is free
// (story.link_due). A camp's Rest plays its scenes as a chain: in run cont137 Ann's Rest at the Sparkling Pool Camp
// played ev04120100, the four scenes linked after it and then the talk sq000600f, which started quest 125 ("Stolen
// Provisions"), the one the main story's purpose 99 waits for. The members' games asked for the scenes one at a time
// (scene_ask, scene_catch_up), never played the talk, and never had the quest. A link is asked for when a party
// member's game played it lately, or, for a scene that sets a story point, when a member's story is at that point:
// an event nobody in the party played is left alone. `ahead`: the furthest story point of the party's members.
static void story_link(Cpu *c, uint64_t g, uint64_t events, uint32_t ahead, uint64_t now_ns) {
    if (mp_elapsed_ns(now_ns, story.link_due) >= LINK_WAIT_NS) {
        rt_log("mp: the scene this game asked for links to %s (event %u), and the field was not free to ask for it in "
               "%u s: left alone", story.link_name, story.link_to, (unsigned)(LINK_WAIT_NS / SEC_NS));
        story.link_due = 0;
        return;
    }
    uint64_t first = events ? world_rd64(events + 0xb48 + 0x58) : 0, end = events ? world_rd64(events + 0xb48 + 0x60) : 0;
    if (!events || first != end || mp_elapsed_ns(now_ns, story.link_due) < LINK_GAP_NS) return;
    char name[64];
    uint32_t id = story.link_to, sets = mp_event_story_set(g, story.link_name);
    snprintf(name, sizeof name, "%s", story.link_name);
    story.link_due = 0;
    const char *no = sets ? (sets <= story.point ? "sets no later point of the story than this game's"
                                                 : sets > ahead ? "sets a point no member's story has reached" : NULL)
                          : member_event_played(id, now_ns) ? NULL : "no party member's game played lately";
    if (no) {
        rt_log("mp: the scene this game asked for links to %s (event %u), which %s: not asked for", name, id, no);
        return;
    }
    scene_request(c, g, events, name);
    rt_log("mp: the scene this game asked for has ended; it links to %s (event %u), which the party's game played after "
           "it, and the game plays a link only in a chain it started itself: this game asks for it", name, id);
}

void mp_story_share(Cpu *c, uint64_t g, const MpView *v, MpPose *me, int *take_on, uint64_t *take_buttons) {
    uint64_t now_ns = plat_now_ns();
    quest_queue_watch(c, g, now_ns);
    const char *test = cfg_get("XC3_MP_EVENT"), *play = ++story.ticks == 900 ? test : NULL;
    uint64_t arg = (uint64_t)(uintptr_t)rt_patch_page() + ARGS, world = g + 0x208;
    memcpy((void *)(uintptr_t)arg, &world, 8);
    uint64_t events = rt_call(c, MOD_MAIN_BASE + FN_EVENTS, 1, arg);
    uint64_t end = events ? world_rd64(events + 0xb48 + 0x60) : 0;
    uint16_t now = (uint16_t)rt_call(c, MOD_MAIN_BASE + FN_STORY, 1, world);
    uint32_t ev_id = world_event();
    if (ev_id && event_theater(c, g)) {
        me->flags |= MP_POSE_PAUSED;
        ev_id = 0;
    }
    int playing = ev_id != 0, mine = mp_me_in(&v->party);
    int field = !playing && !(me->flags & (MP_POSE_BATTLE | MP_POSE_PAUSED));
    int new_event = playing && (!story.played || ev_id != story.last_id);
    uint64_t data = mp_game_system(g, SYS_DATA);
    const uint8_t *flags = data ? (const uint8_t *)(uintptr_t)(data + FLAGS_1BIT) : NULL;
    if (story.played && story.last_id != ev_id) {
        unsigned slot = story.finishes++ % MP_STORY_RING;
        story.finished[slot].id = story.last_id;
        story.finished[slot].ns = now_ns;
        if (story.link_after && story.last_id == story.link_after) {
            story.link_due = now_ns ? now_ns : 1;
            story.link_after = 0;
        }
        // A skip ends more than its event: the game also ends the events chained after it, each in a tenth of a
        // second with nothing held (run cont56: 10077 to 10080 after a skip of 10076, on a game alone). In run cont55
        // the four party games did so while the solo player's game played 10077 for four and a half minutes, as
        // the party's bots had pressed X in the last seconds of 10076.
        rt_log("mp: story event %u ended here after %.1f s; its last frame had %04x held (%s%s%s), X in %u of %u ticks",
               story.last_id, story.entered_at ? (double)mp_elapsed_ns(now_ns, story.entered_at) / 1e9 : 0.0, story.end_held,
               story.end_took ? "taken from the member followed" : "this player's own", *story.end_with ? ": following " : "",
               story.end_with, story.end_x_ticks, story.end_ticks);
    }
    if (flags && playing && !story.played) {
        memcpy(story.before, flags, sizeof story.before);
        story.followed[0] = 0;
        story.set = 0;
    } else if (flags && !playing && story.played) {
        // The last event's id over a checksum of the flag bits the run changed. The other bits are each save's own.
        uint32_t h = 2166136261u;
        for (uint32_t i = 0; i < sizeof story.before; i++)
            if (flags[i] != story.before[i]) h = (h ^ i ^ (uint32_t)(flags[i] ^ story.before[i]) << 24) * 16777619u;
        story.set = story.last_id << 16 | ((h ^ h >> 16) & 0xffff);
    }
    me->set = story.set;
    me->event_id = ev_id;
    if (!playing) quest_main(mp_game_system(g, SYS_QUEST), mp_game_system(g, SYS_DATA), story.purpose);
    memcpy(me->purpose, story.purpose, sizeof me->purpose);
    // The party's finished quests: each game tells the others its own, and a member's game finishes those of the
    // leader's that it still has active (quests_follow), in the field between scenes.
    uint64_t quest_sys = mp_game_system(g, SYS_QUEST);
    if (field && data && quest_sys && mine >= 0 && v->party.n > 1 && !*story.with &&
        mp_elapsed_ns(now_ns, story.quests_at) >= QUESTS_NS) {
        static MpQuests own, lead;
        uint64_t qm = quest_sys;
        story.quests_at = now_ns ? now_ns : 1;
        quests_read(qm, data, &own);
        mp_client_quests(&own);
        doors_follow(c, g, v, me, &own);
        // A lesson on screen goes first, for the quests and for the way back: finishing quest 120 started lesson 19
        // (the Quests menu) on the members' games in run cont73, and the Skip Travel in the middle of it left the
        // lesson waiting for a menu X no longer opened.
        uint16_t lesson_id = 0, lesson_step = 0;
        int in_lesson = active_lesson(g, &lesson_id, &lesson_step) != 0;
        int left = 0;
        // The party's Info is every game's (info_share); a lesson on screen goes first here too.
        info_share(c, g, v, data, !in_lesson);
        // A quest a member's game began goes to the leader's game, and from there to the other members' (quests_start).
        if (!in_lesson && mine == 0 && quests_adopt(c, qm, data, v)) quests_read(qm, data, &own);
        if (!in_lesson && mine > 0 && mp_client_quests_of(v->party.m[0].name, &lead)) {
            lessons_follow(data, &own, &lead, v->party.m[0].name);
            if (quests_start(c, qm, data, &lead, v->party.m[0].name)) quests_read(qm, data, &own);
        }
        // The party's quest pace (quests_follow, quests_progress): every party game, the leader's included, follows
        // the one furthest along a quest both have active. The members' places are told from what they brought into
        // the party (mp_quest_moves_see), every pass, lesson or not.
        int src_n = quest_sources(v, mine);
        if (!in_lesson && src_n) {
            left = quests_follow(c, g, events, qm, data, &own, quest_src, src_n);
            if (!left) left = quests_progress(c, g, events, qm, data, quest_src, src_n);
        }
        // A quest's scene plays where the quest has it, often on another map: Quests 120 and 121 took the members'
        // games from the party on map 19 to map 18 in run cont71. Once no quest is left to follow, a game a scene
        // moved goes back to where it was before the first followed purpose, by Skip Travel to the landmark nearest
        // that place.
        if (left > 0 && !story.back_at) {
            story.back_map = me->map;
            memcpy(story.back_pos, me->pos, sizeof story.back_pos);
        }
        if (left > 0) story.back_at = now_ns ? now_ns : 1, story.back_idle = 0;
        else if (story.back_at && in_lesson) story.back_idle = 0;
        else if (left == 0 && story.back_at && !story.back_idle) story.back_idle = now_ns ? now_ns : 1;
        if (story.back_at && story.back_idle && mp_elapsed_ns(now_ns, story.back_idle) >= BACK_IDLE_NS) {
            // Back to the party: the landmark nearest the leader while the leader is on that map, else the one
            // nearest the place this game left (cont74: the landmarks nearest the places left were 100 to 280 m from
            // Ann, and the members fought their way back through level 20 enemies for ten minutes).
            const MpPose *lp = NULL;
            for (int i = 0; i < v->peers_n; i++)
                if (mp_name_eq(v->peers[i].name, v->party.m[0].name)) lp = &v->peers[i].pose;
            // Whether the scenes moved the game is told by the place it left; where it goes, by the leader.
            int to_leader = lp && lp->map == story.back_map && !lp->event_id;
            const float *to = to_leader ? lp->pos : story.back_pos;
            float d = sqrtf(mp_dist2(me->pos, story.back_pos));
            if (me->map != story.back_map || d > BACK_FAR_M) {
                int went = mp_game_jump_near(c, g, story.back_map, to);
                char where[80];
                if (me->map != story.back_map) snprintf(where, sizeof where, "on map %u, and it was on map %u", me->map, story.back_map);
                else snprintf(where, sizeof where, "%.0f m from where it was", d);
                rt_log("mp: the quests %s finished are finished here too; their scenes left this game %s: %s%s",
                       quests_paced_by[0] ? quests_paced_by : v->party.m[0].name,
                       where, went ? "back by Skip Travel to the landmark nearest " : "no landmark to go back to",
                       went ? (to_leader ? "the leader" : "that place") : "");
            }
            story.back_at = story.back_idle = 0;
        }
    }
    if (!playing) {
        story.point = now;
        if (!(me->flags & MP_POSE_PAUSED)) {
            memcpy(story.pre_pos, me->pos, sizeof story.pre_pos);
            story.pre_yaw = me->yaw;
            story.has_pre = 1;
        }
    } else {
        if ((!story.has_pre && !story.played) || (new_event && story.played)) story.point = now;
        if (story.has_pre) {
            // Other players join at the trigger, even when the cutscene uses an off-map stage.
            memcpy(me->pos, story.pre_pos, 12);
            me->yaw = story.pre_yaw;
        }
    }
    me->story = story.point;

    story.played = (uint8_t)playing;

    // The event's name: the newest queued event that is neither on standby (+0x18) nor over (+0x1a), as world.c
    // world_event_players reads them. An event loaded ahead of its trigger waits at the end of the queue: in run
    // cont50 Bea's game played sq000304f with sq000305f on standby behind it, the pose named sq000305f, and Cal's game,
    // whose quest led there, joined that scene and finished its own gem step for it.
    uint64_t first = events ? world_rd64(events + 0xb48 + 0x58) : 0;
    for (uint64_t at = end, k = 0; playing && first && at > first && k < 64; k++) {
        at -= 8;
        uint64_t item = world_rd64(at);
        uint8_t wait[3] = {1, 0, 1};
        if (!item || !plat_mem_read(item + 0x18, wait, sizeof wait) || wait[0] || wait[2]) continue;
        const char *ev = (const char *)(uintptr_t)rt_call(c, MOD_MAIN_BASE + FN_EVENT_NAME, 1, item);
        if (ev) snprintf(me->event, sizeof me->event, "%s", ev);
        break;
    }
    // A gimmick's own scene can play with no named event in that queue: the party opening quest 133's supply drop
    // (gev_tbox_coop_01, started with A at the crate) went out as "#17665" in run cont63, which the other members take
    // for a name still to come (mp_field_event, MP_EV_LATER), so none of them joined it. The event system's player
    // that plays it has the name (world_event_players).
    if (playing && !me->event[0]) {
        WorldEventPlayer players[WORLD_EVENT_PLAYERS];
        int count = world_event_players(g, players, WORLD_EVENT_PLAYERS);
        for (int k = 0; k < count; k++) {
            if (players[k].primary && !players[k].standby && players[k].name[0]) {
                snprintf(me->event, sizeof me->event, "%s", players[k].name);
                break;
            }
        }
    }
    if (playing && !me->event[0]) {
        if (!new_event && story.last[0]) snprintf(me->event, sizeof me->event, "%s", story.last);
        else snprintf(me->event, sizeof me->event, "#%u", ev_id);
    }
    uint64_t held = input_held();
    uint16_t btn = (uint16_t)(held & 0xffffu);
    if (held & (1ull << B_SL_LEFT)) btn |= (uint16_t)(1u << B_LEFT);
    if (held & (1ull << B_SL_UP)) btn |= (uint16_t)(1u << B_UP);
    if (held & (1ull << B_SL_RIGHT)) btn |= (uint16_t)(1u << B_RIGHT);
    if (held & (1ull << B_SL_DOWN)) btn |= (uint16_t)(1u << B_DOWN);
    uint16_t edge = (uint16_t)(btn & ~story.was_btn);
    story.was_btn = btn;
    if (new_event) {
        story.entered_at = now_ns;
        story.previous_exit = 0;
        for (int k = 0; k < MP_STORY_RING; k++)
            if (story.finished[k].id == ev_id && story.finished[k].ns > story.previous_exit) story.previous_exit = story.finished[k].ns;
        story.last_point = story.point;
        story.last_id = ev_id;
        story.presses = story.done = 0;
        story.replay_buttons = story.skipping = story.skip_over = 0;
        story.skip_at = story.left_at = 0;
        story.left_told = 0;
        memset(story.ring, 0, sizeof story.ring);
    }
    // This game's own talk is the local player's alone: it follows nobody in it, takes nobody's presses or skip, and
    // waits for nobody after it. So is an event this game starts while it was brought to a member for another one:
    // that follow is over (it used to stay, and with it the mark that this game takes its input from the member).
    int talk = playing ? story_talk(me->event, ev_id) : story.last_id ? story_talk(story.last, story.last_id) : 0;
    if (playing && *story.with && (talk > 0 || (new_event && story.join_active && story.join_event != ev_id))) {
        story.with[0] = 0;
        story.with_joined = story.join_active = 0;
        story.replay_buttons = story.skipping = 0;
    }
    if (playing && me->event[0]) {
        snprintf(story.last, sizeof story.last, "%s", me->event);
        story.wait_at = 0;
        story.join_active = 0;
    }
    if (!playing) {
        story.replay_buttons = story.skipping = story.skip_over = 0;
        story.skip_at = 0;
    }

    // Simultaneous local triggers elect the earliest party member still driving their own scene. A member who starts
    // the scene later plays it alone: their presses are for lines this game is past.
    int together = playing && !talk && !*story.with && mp_elapsed_ns(now_ns, story.entered_at) < JOIN_TIMEOUT_NS;
    for (int member = 0; together && member < mine; member++) {
        const MpPose *peer = mp_find_party_peer(v, me->map, me->pos, member);
        if (peer && peer->event_id == ev_id && !peer->event_follower) {
            snprintf(story.with, sizeof story.with, "%s", v->party.m[member].name);
        }
    }

    int wait = 0, with_here = 0, ending = 0, my_slot = mp_slot_of(me->chr);
    if (now != story.level_point) {
        for (int t = 0; t < MP_SEEN; t++)
            if (story.seen[t].level && story.seen[t].level == story.level_point) story.seen[t].level = now;
        story.level_point = now;
    }
    // A starter can finish several movies while a follower is still loading the first one. Not for a talk: X is a
    // button of the shop a talk can open, and a member who leaves their shop with it held has skipped nothing.
    for (int k = 0; playing && !talk && mine >= 0 && !story.skip_over && k < MP_STORY_RING; k++) {
        const MpStorySkip *skip = &v->skipped[k];
        if (skip->event != ev_id || skip->map != me->map || skip->started <= story.previous_exit ||
            mp_elapsed_ns(now_ns, skip->ns) >= 3 * EVENT_WAIT_NS) continue;
        int starter = mp_party_find(&v->party, skip->name);
        if (starter < 0 || (*story.with ? !mp_name_eq(story.with, skip->name) : starter >= mine && skip->ns >= story.entered_at)) continue;
        const MpPose *peer = mp_find_party_peer(v, me->map, me->pos, starter);
        if (peer && peer->event_id == ev_id) continue;
        snprintf(story.with, sizeof story.with, "%s", skip->name);
        with_here = story.with_joined = story.skipping = ending = 1;
        break;
    }
    // A member with no playable character (the holder of the Hero slot alone) watches someone else's: it joins too.
    int can_join = field && mine >= 0 && my_slot >= 0 && (v->party.owner[my_slot] == mine || mp_game_spectating());
    if (!field && !playing) mp_story_cancel_join();
    uint32_t ahead = 0;
    for (int k = 0; mine >= 0 && k < v->peers_n; k++) {
        const MpPose *p = &v->peers[k].pose;
        if (mp_party_find(&v->party, v->peers[k].name) < 0) continue;
        if (p->event_id) member_event_note(p->event_id, now_ns);
        if (p->story > ahead) ahead = p->story;
    }
    if (story.link_due && playing && ev_id == story.link_to) story.link_due = 0;   // the game went on into it itself
    else if (story.link_due && field) story_link(c, g, events, ahead, now_ns);
    for (int t = 0; t < MP_SEEN; t++) {
        if (!story.seen[t].name[0]) continue;
        int live = 0;
        for (int k = 0; k < v->peers_n; k++) live |= mp_name_eq(story.seen[t].name, v->peers[k].name);
        if (!live) story.seen[t].name[0] = 0;
    }
    for (int k = 0; k < v->peers_n; k++) {
        const MpPose *p = &v->peers[k].pose;
        const char *name = v->peers[k].name, *event = p->event;
        // The pose's name is cut to MP_NAME - 1 characters: run cont165 got "gev_gimmick_ma09a_castl" for
        // gev_gimmick_ma09a_castle_002, which names no GMK_Event row, so the device's event was taken for a scene
        // and joined whatever this game's quest said. The full name comes from the event's id (evt.bdat).
        char full[64];
        if (p->event_id && strlen(event) >= MP_NAME - 1 && mp_event_name(g, p->event_id, full, sizeof full) &&
            !strncmp(full, event, strlen(event)))
            event = full;
        int mate = mine >= 0 && p->map == me->map && mp_in_range(me->pos, p->pos) && mp_party_find(&v->party, name) >= 0;
        int idx = -1, free_idx = -1;
        for (int t = 0; t < MP_SEEN; t++) {
            if (story.seen[t].name[0] && mp_name_eq(story.seen[t].name, name)) { idx = t; break; }
            if (!story.seen[t].name[0] && free_idx < 0) free_idx = t;
        }
        if (idx < 0 && free_idx >= 0) {
            idx = free_idx;
            story.seen[idx].event = 0;
            story.seen[idx].level = 0;
        }
        // The party rule (mp.h, MpFieldEvent) decides by the kind of the member's event. A talk moves and holds
        // nobody: whoever wants it uses the Talk prompt of their own game. A scene is joined from the same story point,
        // a quest step or a gimmick event only while this game still has it ahead.
        int peer_talk = p->event_id ? story_talk(event, p->event_id) : 0;
        int starts = can_join && !*story.with && mate && !p->event_follower && p->event_id && p->event_id != story.last_id &&
                     (idx < 0 || story.seen[idx].event != p->event_id);
        // A member who only watches starts nothing for the party: their game's leader is the watched character, which
        // its holder moves, so the watcher's A reaches whatever that character stands at. In run cont63 Dee's game,
        // watching Noah, opened quest 133's supply crate where Ann stood (gev_tbox_coop_01), and Ann's game was moved
        // into Dee's scene. The watcher's own game plays such an event alone.
        if (starts && p->watching) {
            rt_log("mp: %s only watches and plays the story event %s on their own game; nobody joins it", name, event);
            starts = 0;
        }
        MpFieldEvent kind = {0};
        uint32_t talk = 0;
        if (starts) kind = field_event(c, g, event, p->event_id, p->story == story.point, &talk);
        int rule = starts ? mp_field_event(&kind) : MP_EV_OWN;
        if (rule == MP_EV_STAY_POINT) {
            rt_log("mp: %s plays the %s %s from point %u of the story; this game is at %u and does not", name,
                   kind.kind == MP_EV_GIMMICK ? "event gimmick" : "story event", event, p->story, story.point);
        } else if (rule == MP_EV_STAY_DONE && kind.kind == MP_EV_GIMMICK && kind.later) {
            rt_log("mp: event gimmick %s started by %s: this game's quest has steps to play before the one this gimmick is "
                   "about, so this player stays where they are and plays it at that step", event, name);
        } else if (rule == MP_EV_STAY_DONE && kind.kind == MP_EV_GIMMICK) {
            rt_log("mp: event gimmick %s started by %s: this game's gimmick for it does not wait for it (this game played it "
                   "before), so this player stays where they are", event, name);
        } else if (rule == MP_EV_STAY_DONE) {
            rt_log("mp: %s plays the story event %s, which a quest step starts; this game's quest does not lead to that step now "
                   "(it finished the step before, or is not near it yet), so this player stays where they are", name, event);
        } else if (rule == MP_EV_JOIN) {
            story.join_map = me->map;
            story.join_body = mp_body_of(g, my_slot);
            if (!story.join_body) continue;
            memcpy(story.join_prev_pos, me->pos, 12);
            story.join_prev_yaw = me->yaw;
            memcpy(story.join_pos, p->pos, 12);
            story.join_at = now_ns;
            story.join_active = story.join_restore = 1;
            story.join_asked = 0;
            story.scene_asked = 0;
            story.join_event = p->event_id;
            story.join_kind = kind.kind;
            story.join_talk = talk;
            mp_entity_place(c, g, story.join_body, p->pos, p->yaw, 1, 1);
            story.replay_buttons = 0;
            story.with_joined = 0;
            snprintf(story.with, sizeof story.with, "%s", name);
            if (kind.kind == MP_EV_GIMMICK)
                rt_log("mp: event gimmick %s started by %s: this game's gimmick still waits for it; you are moved to %s, "
                       "where this game's gimmick starts it", event, name, name);
            else if (talk)
                rt_log("mp: %s plays %s, the scene of the talk of quest purpose %u, which this game's quest is at; you are moved "
                       "there, where this game has the talk's step finished and plays the scene", name, event, talk);
            else
                rt_log("mp: %s plays the story event %s from this point of the story; you are moved there, where this game's story starts it",
                       name, event);
        }
        // A member this game was level with went on without it: their scene was over before this game could join (a
        // skip takes a second), or this game was busy. The game's quest code finishes this game's step and the game
        // plays the next scene itself, until the two are level again; never a scene that would take it past the
        // member's story point (quest_step_complete, `upto`). Level means this game saw the member on this map
        // at its own story point or an earlier one: a friend who arrives far ahead in the story pulls nobody along.
        // A member who only watches has no story of its own to play: its game follows the party's wherever it is, the
        // party leader's quest steps included, at the same story point too (quest_reach, `member`). A member who plays
        // follows the leader's steps at the same story point after STEPS_GRACE_NS, through the task types safe to
        // force only (a battle, a place, a scene, a condition): in run cont69 Ann rested at the Colony 4 Barracks and
        // announced the departure, and Bea's and Cal's games, which went with her, still asked them to rest there.
        // After STEPS_ALL_NS every task type is forced, a talk too: the step's scene may have played on this game
        // with the leader's, so the step's own talk is gone. In run cont171 Bea's game joined Ann's camp rest
        // (ev05170100, points 1299 to 1302) without its talk to Colony 15's residential guard (quest 5 purpose 130,
        // "Talk to the residential guard, then rest"); at point 1302 the guard no longer answered, and Bea's and
        // Cal's games stayed at that purpose for over an hour. Such a game need not have seen the leader level in this
        // session (run cont177 began with Ann three points ahead), only within STEPS_NEAR points.
        int watcher = mp_game_spectating(), leader = v->party.n && mp_name_eq(v->party.m[0].name, name);
        int steps_differ = leader && p->story == now && p->purpose[1] && me->purpose[1] && p->purpose[1] != me->purpose[1];
        if (leader && !steps_differ) story.steps_at = 0;
        else if (steps_differ && !story.steps_at) story.steps_at = now_ns ? now_ns : 1;
        int steps_on = steps_differ && (watcher || mp_elapsed_ns(now_ns, story.steps_at) >= STEPS_GRACE_NS);
        int behind = leader && p->story >= now && p->purpose[1] && me->purpose[1] && p->purpose[1] != me->purpose[1];
        if (leader && !behind) story.behind_at = 0;
        else if (behind && !story.behind_at) story.behind_at = now_ns ? now_ns : 1;
        int every = behind && mp_elapsed_ns(now_ns, story.behind_at) >= STEPS_ALL_NS;
        if (idx >= 0 && mine >= 0 && mp_party_find(&v->party, name) >= 0 && p->story && p->story <= now && !steps_on) story.seen[idx].level = now;
        else if (idx >= 0 && mine >= 0 && mp_party_find(&v->party, name) >= 0 && can_join && !*story.with &&
                 (p->story > now || steps_on) && (story.seen[idx].level == now || watcher || (every && p->story - now <= STEPS_NEAR)) &&
                 mp_elapsed_ns(now_ns, story.catch_at) >= CATCH_UP_NS) {
            story.catch_at = now_ns;
            const uint32_t *member = (watcher || steps_on) && leader && p->purpose[1] ? p->purpose : NULL;
            int done = quest_step_complete(c, g, events, NULL, p->story, member, (watcher && member) || every);
            if (done && member)
                rt_log("mp: %s leads the party at purpose %u (quest purpose %u) and this game's quest was at %u (%u); this player "
                       "%s, so %d of its purposes are finished here", name, p->purpose[1], p->purpose[0], me->purpose[1],
                       me->purpose[0], watcher ? "only watches" : "goes with the party", done);
            else if (done)
                rt_log("mp: %s went on from point %u of the story without this game; its step is finished so it plays the next scene", name, now);
            else if (p->story > now && !playing && field)
                scene_catch_up(c, g, events, name, p->story, now_ns);
        }
        if (mate && *story.with && mp_name_eq(story.with, name)) {
            with_here = 1;
            if (playing && p->event_id == ev_id) {
                edge = 0;
                story.join_active = 0;
                story.with_joined = 1;
                story.together_id = ev_id;
                story.skipping = (p->event_held & (1u << B_X)) != 0;
                uint64_t held = input_guest_held();
                if (story.replay_buttons && (held & story.replay_buttons) == story.replay_buttons) {
                    story_press(story.replay_buttons);
                    story.replay_buttons = 0;
                }
                if (!story.replay_buttons && story.done != p->presses) {
                    uint8_t diff = (uint8_t)(p->presses - story.done);
                    if (diff > MP_STORY_RING) story.done = (uint8_t)(p->presses - MP_STORY_RING);
                    uint16_t next = p->press_ring[story.done % MP_STORY_RING];
                    if (!(held & next)) {
                        story.replay_buttons = next;
                        story.done++;
                    }
                }
                *take_on = 1;
                *take_buttons = story.replay_buttons | (story.done == p->presses ? p->event_held : 0);
                btn = (uint16_t)*take_buttons;
            } else if (playing && story.skipping) {
                // The starter can finish the hold before this client's next movie frame.
                ending = 1;
            } else if (playing && story.together_id == ev_id && !story.left_told) {
                // The starter's copy of this scene ended without a skip and this game's still plays. In run cont63
                // fev03105010 (scene 15064, 8 s on the starter's game) played 297 s on the two games that followed
                // Ann, and ended two seconds after Ann's game ended the next scene (ev03110100), which she watched to its
                // end; ev02165100 held so in runs cont49 and cont52 (mp_game.c, the event player report). Every guest
                // fiber's call chain is logged once, to show what the scene waits for.
                if (!story.left_at) story.left_at = now_ns;
                else if (mp_elapsed_ns(now_ns, story.left_at) >= LEFT_REPORT_NS) {
                    story.left_told = 1;
                    rt_log("mp: the story event %u still plays here %u s after %s's game ended it unskipped (%s plays event %u); "
                           "the guest fibers follow", ev_id, (unsigned)(LEFT_REPORT_NS / SEC_NS), name, name, p->event_id);
                    kern_fiber_dump();
                }
            } else if (!playing && story.join_active && *event && can_join && mp_body_of(g, my_slot) == story.join_body) {
                // Keep the native Talk prompt available. A blind interact can open an unrelated camp or container.
                if (held || (story.join_at != now_ns && mp_dist2(me->pos, story.join_pos) > 0.25f)) story.join_restore = 0;
                // A gimmick this game asked to start loads its event first: the wait runs from that request.
                with_here = mp_elapsed_ns(now_ns, story.join_at) < JOIN_TIMEOUT_NS ||
                            (story.gimmick.asked && mp_elapsed_ns(now_ns, story.gimmick.asked) < JOIN_TIMEOUT_NS) ||
                            (story.scene_asked && mp_elapsed_ns(now_ns, story.scene_asked) < JOIN_TIMEOUT_NS);
                // The scene belongs to a step of the main story, and this game starts it only when its own copy of the
                // step is finished: it was brought here, so it never walked into its own area or ended its own fight.
                // The game's quest code finishes the step, and then starts the scene itself. A gimmick event is
                // started by this game's gimmick instead (gimmick_share). A talk's scene has no event column to start
                // it: this game has its talk step finished and asks for the scene (talk_join).
                if (!story.join_asked && story.join_kind == MP_EV_SCENE && mp_elapsed_ns(now_ns, story.join_at) >= SCENE_ASK_NS) {
                    story.join_asked = 1;
                    if (scene_ask(c, g, events, event, name, 0)) story.scene_asked = now_ns;
                } else if (!story.join_asked && story.join_kind != MP_EV_GIMMICK && story.join_kind != MP_EV_SCENE &&
                           mp_elapsed_ns(now_ns, story.join_at) >= JOIN_ASK_NS) {
                    story.join_asked = 1;
                    if (story.join_talk) {
                        if (talk_join(c, g, events, event, name)) story.scene_asked = now_ns;
                    } else quest_step_complete(c, g, events, event, 0, NULL, 0);
                }
            } else if (!*event && !playing) {
                with_here = 0;
            } else if (!playing && story.join_active) {
                with_here = 0;
            }
        }
        // The scenes this game followed are over in both games, wherever they left the starter. Both games are back in
        // the field first: a game still staged after the scene sets its story point a moment later (run cont52 logged
        // "local 1090, remote 1091" on each follower at every scene, and all ended at the same point).
        if (story.set && p->set >> 16 == story.set >> 16 && mp_name_eq(story.followed, name) && field && !p->event_id &&
            !(p->flags & MP_POSE_PAUSED)) {
            if (p->story != now) rt_log("mp: story point mismatch with %s: local %u, remote %u", name, now, p->story);
            else if (p->set != story.set) rt_log("mp: story event %u changed other flags here than for %s", story.set >> 16, name);
            story.followed[0] = 0;
        }
        wait |= mate && field && !talk && story.last_id && p->event_id == story.last_id && p->story == story.last_point;
        if (idx >= 0) {
            snprintf(story.seen[idx].name, MP_NAME, "%s", name);
            // unnamed: look again (a watcher's event is not joined whatever its name: logged once). A member's event
            // that began while this game played another one is not looked at then (`starts` wants the field), so it is
            // not marked either: it is looked at once this game is free. In run cont135 Ann's Rest at the Sparkling Pool
            // Camp played ev04120100, then ev04130100 and ev04140100; the members' games, still in their own copy of
            // the first, marked the second as seen, never joined it, and stayed at story point 1208 while Ann's went on.
            story.seen[idx].event = mate && ((playing && p->event_id == ev_id) || can_join) && (peer_talk >= 0 || p->watching)
                                    ? p->event_id : 0;
        }
    }
    // The starter skipped the scene and is out of it; this game still plays it (it started the scene later, or its
    // skip had not finished). A button held without a break from the scene's first frames does not skip it: a movie
    // ran its full two minutes under such a hold, where a player's press and hold ends it in three seconds.
    // So the skip button is pressed again and again, a short release and then a hold, as a player would. A scene that
    // is still playing after SKIP_FOLLOW_NS of that does not end this way: its controls go back to the local player,
    // who can skip it or answer what it waits for, and this event is not taken again.
    if (ending) {
        if (!story.skip_at) {
            story.skip_at = now_ns;
            rt_log("mp: %s skipped the story event %u and is out of it; this game still plays it and presses the skip too", story.with, ev_id);
        }
        uint64_t pressed = mp_elapsed_ns(now_ns, story.skip_at);
        if (pressed < SKIP_FOLLOW_NS) {
            edge = 0;
            *take_on = 1;
            *take_buttons = btn = pressed % SKIP_PULSE_NS < SKIP_GAP_NS ? 0 : 1u << B_X;
        } else {
            rt_log("mp: the story event %u still plays %u s after the skip of %s was pressed here; its controls are this player's again",
                   ev_id, (unsigned)(SKIP_FOLLOW_NS / SEC_NS), story.with);
            story.skip_over = 1;
            with_here = 0;
        }
    } else story.skip_at = 0;
    if (*story.with && !with_here) {
        if (story.join_active && story.join_restore && field && !held && me->map == story.join_map && mp_dist2(me->pos, story.join_pos) <= 0.25f &&
            my_slot >= 0 && mp_body_of(g, my_slot) == story.join_body)
            mp_entity_place(c, g, story.join_body, story.join_prev_pos, story.join_prev_yaw, 1, 1);
        if (story.with_joined) memcpy(story.followed, story.with, MP_NAME);
        story.with[0] = 0;
        story.with_joined = 0;
        story.join_active = 0;
        story.replay_buttons = story.skipping = 0;
    }

    if (wait && !story.wait_at) story.wait_at = now_ns;
    int hud_wait = wait && mp_elapsed_ns(now_ns, story.wait_at) < EVENT_WAIT_NS;
    if (hud_wait) {
        *take_on = 1;
        *take_buttons = 0;
    } else if (!playing) {
        story.last[0] = 0;
        story.last_id = 0;
        story.wait_at = 0;
    }
    __atomic_store_n(&story_wait_hud, hud_wait, __ATOMIC_RELAXED);
    if (playing) {
        uint16_t seen = (uint16_t)input_guest_held();
        if (new_event) story.end_ticks = story.end_x_ticks = 0;
        story.end_held = seen;
        story.end_took = (uint8_t)*take_on;
        memcpy(story.end_with, story.with, MP_NAME);
        story.end_ticks++;
        story.end_x_ticks += (seen >> B_X) & 1;
        story_press(edge);
        me->event_held = btn;
        me->event_follower = *story.with != 0;
    }
    me->presses = story.presses;
    memcpy(me->press_ring, story.ring, sizeof story.ring);
    access_gate(c, g, mine >= 0, field, (edge >> B_A) & 1, now_ns);
    gimmick_share(c, g, v, me, field, now_ns);
    if (!play || !events || playing) return;
    rt_call(c, MOD_MAIN_BASE + FN_ASK_NEW, 1, (uint64_t)(uintptr_t)story.ask);
    rt_call(c, MOD_MAIN_BASE + FN_ASK_NAME, 2, (uint64_t)(uintptr_t)story.ask, (uint64_t)(uintptr_t)play);
    rt_call(c, MOD_MAIN_BASE + FN_ASK, 2, events, (uint64_t)(uintptr_t)story.ask);
    rt_log("mp: plays the story event %s for the test tool, from point %u of the story", play, story.point);
}

// ---- shared drops and pickups

#define SHARED_LOOT_TAG 0xba771e01u
#define GOLD_MAX 999999999u   // the game's gold cap, in main+0x2fa708

// main+0xbd7e5c takes a resolved orb with a process-local map placement ID.
typedef struct {
    float pos[3], pad, launch[11];
    uint32_t count, placement;
    uint16_t item, appearance;
    uint8_t flags;
} DropSpec;

typedef struct LocalLoot {
    struct LocalLoot *next;
    uint32_t key, handle, map;
    int claimed;
} LocalLoot;

static LocalLoot *field_loot, *creating_loot;
static uint64_t loot_reap_at;

int mp_loot_publish(const void *native, uint32_t map) {
    const DropSpec *spec = native;
    MpLoot drop = {.map = map, .flags = spec->flags, .count = spec->count, .item = spec->item, .appearance = spec->appearance};
    memcpy(drop.pos, spec->pos, sizeof drop.pos);
    memcpy(drop.launch, spec->launch, sizeof drop.launch);
    return mp_client_loot_send(MP_LOOT_SPAWN, &drop);
}

int mp_loot_pick(uint64_t object, uint32_t count) {
    LocalLoot *loot = creating_loot;
    if (object) {
        // Native destruction can finish after a pickup confirmation or party change.
        if ((*(const uint8_t *)(uintptr_t)(object + 0x108) & 4) || *(const uint32_t *)(uintptr_t)(object + 0x100) != SHARED_LOOT_TAG) return 0;
        uint32_t handle = *(const uint32_t *)(uintptr_t)(object + 0x34);
        loot = field_loot;
        while (loot && loot->handle != handle) loot = loot->next;
    }
    if (!loot) return object != 0;
    if (loot->key && !loot->claimed) {
        MpLoot claim = {.key = loot->key, .count = count};
        loot->claimed = mp_client_loot_send(MP_LOOT_TAKE, &claim);
    }
    return 1;
}

static void spawn_loot(Cpu *c, uint64_t world, const MpLoot *drop) {
    DropSpec spec = {.count = drop->count, .placement = SHARED_LOOT_TAG, .item = drop->item, .appearance = drop->appearance, .flags = drop->flags & ~4u};
    memcpy(spec.pos, drop->pos, sizeof spec.pos);
    memcpy(spec.launch, drop->launch, sizeof spec.launch);
    LocalLoot *loot = malloc(sizeof *loot);
    if (!loot) {
        mp_client_loot_send(MP_LOOT_GONE, drop);
        return;
    }
    *loot = (LocalLoot){.next = field_loot, .key = drop->key, .map = drop->map};
    field_loot = creating_loot = loot;
    loot->handle = (uint32_t)rt_call(c, MOD_MAIN_BASE + FN_LOOT_SPAWN, 2, world, (uint64_t)(uintptr_t)&spec);
    creating_loot = NULL;
    if (!loot->handle && !loot->claimed) {
        mp_client_loot_send(MP_LOOT_GONE, drop);
        field_loot = loot->next;
        free(loot);
    }
}

static int remove_loot(Cpu *c, uint64_t g, uint32_t map, LocalLoot **link) {
    LocalLoot *loot = *link;
    int claimed = loot->claimed;
    if (!claimed && c && (!map || map == loot->map) && mp_alive(c, g, loot->handle)) {
        rt_call(c, MOD_MAIN_BASE + FN_REMOVE, 2, g + 0x208, (uint64_t)loot->handle);
        if (map) {
            loot->key = 0;
            return 0;
        }
    }
    *link = loot->next;
    free(loot);
    return claimed;
}

void mp_game_item_picked(uint8_t kind, uint16_t item_id, uint32_t count) {
    if (!mp_on || !count) return;
    mp_client_send_item(kind, item_id, count);
}

void mp_items_tick(Cpu *c, uint64_t g, uint32_t map) {
    MpItem it;
    uint64_t world = g + 0x208;
    MpLoot drop;
    for (;;) {
        int type = mp_client_loot_take(&drop);
        int claimed_here = 0;
        if (type == MP_LOOT_SPAWN) {
            if (drop.map == map) spawn_loot(c, world, &drop);
            continue;
        }
        if (type) {
            LocalLoot **link = &field_loot;
            while (*link && (*link)->key != drop.key) link = &(*link)->next;
            if (*link) claimed_here = remove_loot(c, g, map, link);
            if (type == MP_LOOT_GONE) continue;
            it = (MpItem){.kind = drop.flags & 1 ? MP_ITEM_GOLD : MP_ITEM_BAG, .item_id = drop.item, .count = drop.count};
            memcpy(it.from, "enemy drop", sizeof "enemy drop");
        } else if (!mp_client_item_take(&it)) break;
        // The game reads an item count as 16 bits and adds gold and cylinders in 32: a larger count from a peer would
        // wrap and take them away.
        if (it.count > (it.kind == MP_ITEM_BAG ? UINT16_MAX : GOLD_MAX)) continue;
        if (it.kind == MP_ITEM_BAG) {
            uint64_t box = rt_call(c, MOD_MAIN_BASE + FN_ITEM_BOX, 1, world);
            if (box) {
                rt_call(c, MOD_MAIN_BASE + FN_ADD_ITEM, 5, box, (uint64_t)it.item_id, (uint64_t)it.count, (uint64_t)1, (uint64_t)0);
            }
        } else if (it.kind == MP_ITEM_GOLD) {
            rt_call(c, MOD_MAIN_BASE + FN_ADD_MONEY, 3, world, (uint64_t)it.count, (uint64_t)0);
            if (!claimed_here) rt_call(c, MOD_MAIN_BASE + FN_GOLD_TOAST, 2, world, (uint64_t)it.count);
        } else if (it.kind == MP_ITEM_FR_CYL) {
            rt_call(c, MOD_MAIN_BASE + FN_ADD_FR_CYL, 2, world, (uint64_t)it.count);
        }
    }
    uint64_t now = plat_now_ns();
    if (field_loot && now >= loot_reap_at) {
        loot_reap_at = now + 500000000ull;
        for (LocalLoot **link = &field_loot; *link;) {
            LocalLoot *loot = *link;
            if (loot->map != map || (!loot->claimed && !mp_alive(c, g, loot->handle))) {
                if (loot->key && loot->map == map) {
                    MpLoot gone = {.key = loot->key};
                    mp_client_loot_send(MP_LOOT_GONE, &gone);
                }
                remove_loot(NULL, 0, 0, link);
            } else {
                if (!loot->key) rt_call(c, MOD_MAIN_BASE + FN_REMOVE, 2, world, (uint64_t)loot->handle);
                link = &loot->next;
            }
        }
    }
}

// ---- character builds, Hero slot 6 identity, non-holder XP/CP & save protection

static void build_move(uint8_t *rec, uint64_t data, int in) {
    if (!in) {
        // Never transmit raw heap cache pointers (ClassEntry +0x88, +0x90) across processes.
        for (int k = 0; k < 64; k++) memset(rec + 0x10 + k * 0xc0 + 0x88, 0, 16);
    }
    for (int o = 0; o < MP_BUILD_BYTES; o += 8) {
        if (o == 0x3010) continue;   // stats_obj vtable (MOD_MAIN_BASE)
        uint64_t w;
        memcpy(&w, rec + o, 8);
        if (in) {
            uint64_t off = w & 0xffffffffffffull;
            if (w >> 48 == BUILD_MARK && off < DATA_SIZE) w = data + off;
        } else if (w - data < DATA_SIZE) {
            w = (uint64_t)BUILD_MARK << 48 | (w - data);
        }
        memcpy(rec + o, &w, 8);
    }
}

static int party_roster_changed(const MpParty *a, const MpParty *b) {
    if (a->n != b->n || a->mode != b->mode || memcmp(a->owner, b->owner, sizeof a->owner)) return 1;
    for (int i = 0; i < a->n; i++)
        if (!mp_name_eq(a->m[i].name, b->m[i].name)) return 1;
    return 0;
}

static uint8_t *build_rec_ptr(uint64_t data, int chr_id) {
    if (!data || chr_id <= 0 || chr_id > 64) return NULL;
    return (uint8_t *)(uintptr_t)(data + BUILDS + (uint64_t)(chr_id - 1) * BUILD_STEP);
}

// The character's dirt (MP_BUILD_DIRT) is this game's own: a build changes no model for it.
static int build_look_changed(const uint8_t *a, const uint8_t *b) { return mp_build_look_differs(a, b); }

// Writes a build kept in this game (own[s]) back over a record and keeps the record's dirt, which this game went on
// changing meanwhile (mp.h, MP_BUILD_DIRT).
static void build_put_own(uint8_t *rec, const uint8_t *build) {
    uint8_t dirt = rec[MP_BUILD_DIRT];
    memcpy(rec, build, MP_BUILD_BYTES);
    rec[MP_BUILD_DIRT] = dirt;
}

// Synthetic high serial range (0xf000..0xf01b) maps remote peers' Masha Wave 3 crafted accessories to peer_craft[].
enum { PEER_CRAFT_SERIAL_BASE = 0xf000u };

uint64_t mp_game_find_crafted(uint64_t handle_u48) {
    uint16_t serial = (uint16_t)((handle_u48 >> 16) & 0xffffu);
    if (serial < PEER_CRAFT_SERIAL_BASE || serial >= PEER_CRAFT_SERIAL_BASE + MP_BUILDS * 4u) return 0;
    uint32_t off = (uint32_t)(serial - PEER_CRAFT_SERIAL_BASE);
    uint32_t s = off / 4u, idx = off % 4u;
    if (s >= MP_BUILDS || idx >= MP_CRAFT_SLOTS) return 0;
    uint8_t mask = __atomic_load_n(&peer_craft_mask[s], __ATOMIC_ACQUIRE);
    return (mask & (1u << idx)) ? (uint64_t)(uintptr_t)peer_craft[s][idx] : 0;
}

static size_t active_acc_off(Cpu *c, const uint8_t *rec) {
    uint8_t cls = rec[0x08];
    if (cls && (rt_call(c, MOD_MAIN_BASE + FN_CLASS_DUAL, 1, (uint64_t)cls) & 1)) cls = rec[0x09];
    return cls >= 1 && cls <= 64 ? (size_t)(cls - 1) * 0xc0u + 0x7au : 0;
}

static void craft_pack(Cpu *c, uint64_t g, const uint8_t *rec, uint8_t out[MP_BUILD_CRAFT]) {
    memset(out, 0, MP_BUILD_CRAFT);
    size_t base = active_acc_off(c, rec);
    if (!base || base + MP_CRAFT_SLOTS * 6u > MP_BUILD_BYTES) return;
    uint64_t box = rt_call(c, MOD_MAIN_BASE + FN_ITEM_BOX, 1, g + 0x208);
    if (!box) return;
    uint8_t mask = 0;
    for (int idx = 0; idx < MP_CRAFT_SLOTS; idx++) {
        const uint8_t *h = rec + base + (size_t)idx * 6u;
        if (h[4] != 5) continue;
        uint32_t lo = 0;
        uint16_t hi = 0;
        memcpy(&lo, h, 4);
        memcpy(&hi, h + 4, 2);
        uint64_t h48 = (uint64_t)lo | ((uint64_t)hi << 32);
        uint64_t cd = rt_call(c, MOD_MAIN_BASE + FN_FIND_CRAFTED, 2, box, h48);
        if (cd && plat_mem_read(cd, out + 1 + idx * MP_CRAFT_BYTES, MP_CRAFT_BYTES))
            mask |= (uint8_t)(1u << idx);
    }
    out[0] = mask;
}

static int craft_apply(Cpu *c, int slot, uint8_t *rec, const uint8_t in[MP_BUILD_CRAFT]) {
    int changed = 0;
    uint8_t mask = in[0] & ((1u << MP_CRAFT_SLOTS) - 1u);
    uint8_t prev_mask = __atomic_load_n(&peer_craft_mask[slot], __ATOMIC_RELAXED);
    if (mask != prev_mask || (mask && memcmp(peer_craft[slot], in + 1, MP_CRAFT_SLOTS * MP_CRAFT_BYTES))) {
        memcpy(peer_craft[slot], in + 1, MP_CRAFT_SLOTS * MP_CRAFT_BYTES);
        __atomic_store_n(&peer_craft_mask[slot], mask, __ATOMIC_RELEASE);
        changed = 1;
    }
    if (!mask) return changed;
    size_t base = active_acc_off(c, rec);
    if (!base || base + MP_CRAFT_SLOTS * 6u > MP_BUILD_BYTES) return changed;
    for (int idx = 0; idx < MP_CRAFT_SLOTS; idx++) {
        if (!(mask & (1u << idx))) continue;
        uint16_t syn = (uint16_t)(PEER_CRAFT_SERIAL_BASE + (uint32_t)slot * 4u + (uint32_t)idx);
        memcpy(rec + base + (size_t)idx * 6u + 2u, &syn, 2);
    }
    return changed;
}

static int hero_is_unlocked(uint64_t data, int chr_id) {
    if (!data || chr_id <= 6 || chr_id > 64) return 0;
    uint64_t j = 0, p = 0, g = 0;
    plat_mem_read(data + PC_JOINED_BITS, &j, 8);
    plat_mem_read(data + PC_HERO_BITS, &p, 8);
    plat_mem_read(data + PC_GUEST_BITS, &g, 8);
    return (((j | p | g) >> (chr_id - 1)) & 1ull) != 0;
}

static void build_refresh_model(Cpu *c, uint64_t g, int slot, int chr_id) {
    uint32_t h = mp_member_of(g, slot);
    // FN_PC_MODEL + FN_PC_SWAP apply to PcObject (base PCs 1..6 and FR PCs 36..41), not HeroObject (7..35).
    int is_pc = (chr_id >= 1 && chr_id <= 6) || (chr_id >= 36 && chr_id <= 41);
    if (!h || !is_pc) return;
    uint64_t world = g + 0x208;
    uint64_t obj = rt_call(c, MOD_MAIN_BASE + FN_OBJ, 2, world, (uint64_t)h);
    if (!obj) return;
    uint32_t mh = (uint32_t)rt_call(c, MOD_MAIN_BASE + FN_PC_MODEL, 5, world, (uint64_t)(chr_id == 1 ? 4 : 0),
                                    (uint64_t)chr_id, (uint64_t)0, (uint64_t)1);
    if (mh) {
        rt_call(c, MOD_MAIN_BASE + FN_PC_SWAP, 5, obj, (uint64_t)1, (uint64_t)mh, (uint64_t)1, (uint64_t)0);
        rt_call(c, MOD_MAIN_BASE + FN_MODEL_STATE, 3, world, (uint64_t)mh, (uint64_t)9);
    }
}

// Enqueues XC3's native Party Rebuild Task (main+0x86f124..0x86f2dc) so old Hero teardown, model streaming, HUD
// portraits, and SYS_PARTY registration happen asynchronously without dangling Behavior references.
static void hero_entity_swap(Cpu *c, uint64_t g, uint64_t data, int target_chr) {
    if (!c || !g || !data || mp_mode_fr) return;
    uint8_t *page = (uint8_t *)rt_patch_page();
    uint64_t world = g + 0x208;
    memcpy(page + ARGS, &world, 8);
    uint64_t tsys = rt_call(c, MOD_MAIN_BASE + FN_TASK_SYS, 1, (uint64_t)(uintptr_t)(page + ARGS));
    uint64_t mgr = tsys ? rt_call(c, MOD_MAIN_BASE + FN_TASK_MGR, 1, tsys) : 0;
    if (!mgr) return;
    uint64_t alloc = rt_call(c, MOD_MAIN_BASE + FN_ALLOC, 1, (uint64_t)4);
    uint64_t task = alloc ? rt_call(c, MOD_MAIN_BASE + FN_MEM_ALLOC, 5, (uint64_t)0x6d0, alloc, (uint64_t)0x10,
                                    MOD_MAIN_BASE + STR_TASK_TAG, (uint64_t)0) : 0;
    if (!task) return;
    uint8_t *param = page + REBUILD_PARAM;
    memset(param, 0, 0x1d8);
    uint64_t neg1 = 0xffffffffull;
    memcpy(param + 0x00, &neg1, 8);
    uint64_t vptr = world_rd64(MOD_MAIN_BASE + VEC3_ZERO_PTR);
    uint32_t v3[3] = {0, 0, 0};
    if (vptr) plat_mem_read(vptr, v3, 12);
    for (int k = 0; k < 14; k++) memcpy(param + 0x10 + k * 0x20, v3, 12);
    uint32_t mode8 = 8;
    memcpy(param + 0x1d0, &mode8, 4);
    rt_call(c, MOD_MAIN_BASE + FN_REBUILD_NEW, 2, task, (uint64_t)(uintptr_t)param);
    rt_call(c, MOD_MAIN_BASE + FN_TASK_ATTACH, 2, mgr, task);
    rt_call(c, MOD_MAIN_BASE + FN_TASK_PREP, 1, mgr);
    int32_t pri = 0;
    uint64_t buckets = world_rd64(mgr + 0x50);
    if (!buckets || !plat_mem_read(mgr + 0x70, &pri, 4) || pri < 0) return;
    uint64_t bucket = buckets + ((uint64_t)(int64_t)pri << 5);
    rt_call(c, MOD_MAIN_BASE + FN_LIST_APPEND, 2, task + 8, bucket);
    uint32_t cnt = 0;
    if (plat_mem_read(bucket + 0x10, &cnt, 4)) {
        cnt++;
        memcpy((void *)(uintptr_t)(bucket + 0x10), &cnt, 4);
    }
    uint64_t on_enq = world_rd64(world_rd64(task) + 0x18);
    if (on_enq) rt_call(c, on_enq, 1, task);
    builds.hero_rebuild_ns = plat_now_ns();
    rt_log("mp: mirrored Hero slot 6 entity to chr %d (queued party rebuild)", target_chr);
}

int mp_game_hero_locked(void) { return __atomic_load_n(&hero_locked_flag, __ATOMIC_RELAXED); }

static int party_hero_locked(int target);

// The Hero lock as the game's Hero availability check (main+0x639374) asks it about Hero `chr` (mp.h,
// mp_hero_lock_holds): the Hero in this game's party, the holder's, is available here as in the single-player game.
// The check can run while this thread holds build_lock (a game call made from mp_builds_share), so the lock is only
// tried; when it is busy the Hero lock stands, as it did for every Hero before.
int mp_game_hero_locked_for(int chr) {
    if (!mp_game_hero_locked()) return 0;
    if (!plat_mutex_trylock(&build_lock)) return 1;
    int party = build_data ? party_hero_locked(-1) : -1;
    int holders = (swapped & (1 << 6)) ? own_chr[6] : 0;
    plat_mutex_unlock(&build_lock);
    int holds = mp_hero_lock_holds(chr, party, holders);
    static int said;
    if (!holds && said != chr) {
        said = chr;
        rt_log("mp: the game asks whether Hero chr %d is available: it is the party's Hero, in this game's party, so the "
               "Hero lock (another member holds the Hero) does not make it unavailable here", chr);
    }
    return holds;
}

static void builds_swap_locked(void) {
    if (!build_data || !swapped) return;
    for (int s = 0; s < MP_BUILDS; s++) {
        if (!(swapped >> s & 1)) continue;
        uint8_t *rec = build_rec_ptr(build_data, own_chr[s]), *mine = own[s];
        if (!rec) continue;
        // The save keeps the dirt the character has in this game now, not the dirt it had when the holder's build came.
        for (int o = 0; o < MP_BUILD_BYTES; o++) {
            if (o == MP_BUILD_DIRT) continue;
            uint8_t t = rec[o];
            rec[o] = mine[o];
            mine[o] = t;
        }
    }
}

// Swap only the Hero. Quests and story events can change the rest of the party while a peer holds this slot.
static int party_hero_locked(int target) {
    uint16_t *ids = (uint16_t *)(uintptr_t)(build_data + PC_PARTY_IDS);
    uint64_t *count = (uint64_t *)(uintptr_t)(build_data + PC_PARTY_CNT);
    if (*count > 16) return -1;
    uint64_t index = 0;
    while (index < *count && ids[index] <= 6) index++;
    int previous = index < *count ? ids[index] : 0;
    if (target < 0) return previous;
    hero_seen = target;
    if (target == previous) return previous;
    if (target) {
        if (index == 16) return -1;
        ids[index] = (uint16_t)target;
        if (index == *count) (*count)++;
    }
    else {
        memmove(ids + index, ids + index + 1, (*count - index - 1) * sizeof *ids);
        ids[--(*count)] = 0;
    }
    return previous;
}

// A story command can replace or remove the Hero, the mirrored one or this game's own, also right before an autosave:
// the slot then holds another Hero than this file last read or wrote there. The story's Hero stays: the holder's game
// reaches the same command and sends the new Hero with its build, or the holder picks another one. Putting the old
// Hero back queues a party rebuild (hero_entity_swap) under the story's feet. In runs cont127, cont130 and cont131 the
// scene at the Colony Tau entrance (tq002005f, story 1206) put Juniper (chr 21) where Riku (chr 8, the Hero Dee holds)
// was, and the runtime put Riku back as the battle of the next purpose (quest 93 purpose 581, an Annon Rhinon) began:
// on every party game that battle ended within 4 s with the enemy gone and the purpose never done (cont127, cont130),
// or the game crashed in main+0xc15cfc after a second rebuild back to Juniper (cont131, Ann's and Bea's games).
static void check_story_hero_locked(void) {
    if (party_out || !build_data) return;
    int current = party_hero_locked(-1), was = hero_seen;
    if (current < 0) return;
    hero_seen = current;
    if (was < 0 || current == was) return;
    hero_swapped = 0;
    story_hero_from = was;
    char put[16] = "nobody";
    if (current) snprintf(put, sizeof put, "chr %d", current);
    rt_log("mp: a story command put %s in this game's Hero slot, where chr %d was: the story's Hero stays until its "
           "holder's build names another", put, was);
}

int mp_own_party_has(uint64_t data, int slots) {
    plat_mutex_lock(&build_lock);
    if (data == build_data) check_story_hero_locked();
    if (hero_swapped && data == build_data) {
        int hero = party_out ? party_hero_locked(-1) : own_hero;
        if (hero >= 0) slots = (slots & ~(1 << 6)) | ((hero != 0) << 6);
    }
    plat_mutex_unlock(&build_lock);
    return slots;
}

static void party_ids_swap_locked(void) {
    int previous = party_hero_locked(own_hero);
    if (previous >= 0) own_hero = previous;
}

static void sync_scope_locked(void) {
    check_story_hero_locked();
    int want_builds = (saving > 0 || rewarding > 0) && swapped != 0;
    int unlocked_hero = rewarding && hero_swapped && hero_is_unlocked(build_data, party_out ? own_hero : party_hero_locked(-1));
    // During save: always restore local party IDs. During reward: keep holder's Hero in slot 6 only if unlocked here.
    int want_party = hero_swapped && (saving > 0 || (rewarding > 0 && !unlocked_hero));
    if (want_builds != builds_out) {
        builds_swap_locked();
        builds_out = want_builds;
    }
    if (want_party != party_out) {
        party_ids_swap_locked();
        party_out = want_party;
    }
}

// ---- a character's live palette against its build
//
// The palette (status holder +0xa8: three auto-attack steps, then 16 Art slots from +0x90, 0x30 bytes each with the
// art id u16 at +0x22) is not part of the PcRecord. The holder's method at vtable +0x570 (main+0x1fd8a0 for a
// character, FN_PALETTE_BUILD) clears it and fills it from the record: the game calls it after rebuildEnhances when
// the character is set up for a battle (main+0x1f77bc, which also sets bit 0 of the holder's byte at +0x14e5) and in
// the holder's update (main+0x1ffba0). A build written into the record changes nothing on a palette that was built
// before, and a character the game never set up for the battle has an empty one whatever its record holds.
enum { PAL_SAID_EMPTY = 1, PAL_SAID_DIFFERS = 2, PAL_SAID_GAVE_UP = 4, PAL_SAID_LEFT = 8 };

static int palette_read(uint64_t st, uint16_t live[MP_PALETTE_SLOTS], int *autos) {
    *autos = 0;
    for (int k = 0; k < MP_PALETTE_SLOTS; k++) {
        live[k] = 0;
        if (!plat_mem_read(st + 0xa8 + 0x90 + (uint64_t)k * 0x30 + 0x22, &live[k], 2)) return 0;
    }
    for (int k = 0; k < 3; k++) {
        uint16_t id = 0;
        if (plat_mem_read(st + 0xa8 + (uint64_t)k * 0x30 + 0x22, &id, 2) && id) (*autos)++;
    }
    return 1;
}

static int palette_arts(const uint16_t live[MP_PALETTE_SLOTS]) {
    int n = 0;
    for (int k = 0; k < MP_PALETTE_SLOTS; k++) n += live[k] != 0;
    return n;
}

// How many of the build's Arts the palette holds. The palette can hold more Arts than the build has: the game adds
// some of its own (mp_palette_check), so palette_arts is not a count out of the build's.
static int palette_has(const uint16_t live[MP_PALETTE_SLOTS], const uint16_t *arts, int n) {
    int found = 0;
    for (int k = 0; k < n; k++)
        for (int s = 0; s < MP_PALETTE_SLOTS; s++)
            if (live[s] == arts[k]) { found++; break; }
    return found;
}

// The status holder of the character in `slot`, 0 while it is fused: the Ouroboros has a holder and Arts of its own.
static uint64_t palette_holder(Cpu *c, uint64_t g, int slot) {
    uint32_t h = mp_member_of(g, slot);
    return h && mp_body_of(g, slot) == h ? mp_statuses(c, h) : 0;
}

// Builds the palette again from the record, as the game's battle set-up does. 0 for a holder of another kind.
static int palette_rebuild(Cpu *c, uint64_t st) {
    if (!st || world_rd64(world_rd64(st) + 0x570) != MOD_MAIN_BASE + FN_PALETTE_BUILD) return 0;
    rt_call(c, MOD_MAIN_BASE + FN_REBUILD_ENH, 2, st, (uint64_t)1);
    rt_call(c, MOD_MAIN_BASE + FN_PALETTE_BUILD, 1, st);
    return 1;
}

static int same_arts(const uint8_t *a, const uint8_t *b) {
    uint16_t x[MP_BUILD_ARTS] = {0}, y[MP_BUILD_ARTS] = {0};
    return mp_build_arts(a, x) == mp_build_arts(b, y) && !memcmp(x, y, sizeof x);
}

// Once a second in a battle, from its second second on: the palette of every party character against the Arts of
// its record (this player's own build for a character this player holds, the holder's for another member's). An
// empty palette is left to the game while the game has not set the character up for the battle and its weapon is
// not out (mp_palette_empty): a second into a battle that an enemy began, nobody has drawn yet and every palette of
// a fresh status holder is empty, and the game fills each when its character joins the fight. One that stays empty
// after that is built again, at most three times a battle; so is one that differs on a character that just came
// back to this player (`back`). Any other difference is only logged: the game leaves Arts off a palette for reasons
// of its own. `arts`/`arts_n` are the records' Arts, read under build_lock by the caller.
static void palettes_check(Cpu *c, uint64_t g, const MpView *v, int i, const MpPose *me, uint64_t now,
                           uint16_t arts[MP_BUILDS][MP_BUILD_ARTS], const int arts_n[MP_BUILDS], const int chr[MP_BUILDS]) {
    if (!(me->flags & MP_POSE_BATTLE)) {
        builds.battle_ns = 0;
        memset(builds.tries, 0, sizeof builds.tries);
        memset(builds.said, 0, sizeof builds.said);
        memset(builds.empty_ns, 0, sizeof builds.empty_ns);
        return;
    }
    if (!builds.battle_ns) builds.battle_ns = now | 1;
    if (i < 0 || mp_elapsed_ns(now, builds.battle_ns) < SEC_NS || mp_elapsed_ns(now, builds.check_ns) < SEC_NS) return;
    builds.check_ns = now;
    int lead = mp_slot_of(me->chr);
    for (int s = 0; s < mp_chars(v->party.mode); s++) {
        int holder = v->party.owner[s], mine = holder == i;
        uint64_t st = holder >= 0 && arts_n[s] >= 0 ? palette_holder(c, g, s) : 0;
        uint16_t live[MP_PALETTE_SLOTS];
        int autos = 0;
        if (!st || !palette_read(st, live, &autos)) continue;
        // Another member's build is in the record only once it was applied (the roster settled and it arrived).
        if (!mine && !mp_name_eq(builds.owner_name[s], v->party.m[holder].name)) continue;
        int state = mp_palette_check(arts[s], arts_n[s], live);
        const char *who = mp_char_name(v->party.mode, s), *whose = mine ? "this player" : v->party.m[holder].name;
        int seconds = (int)(mp_elapsed_ns(now, builds.battle_ns) / SEC_NS), had = palette_arts(live);
        if (state == MP_PALETTE_OK) {
            if (builds.back[s]) rt_log("mp: %s (chr %d) is this player's again: its palette has the %d arts of the own build", who, chr[s], arts_n[s]);
            if (builds.said[s] & PAL_SAID_LEFT)
                rt_log("mp: %s (chr %d): the game built the palette itself by %d s into this battle (%d arts of the build of %s)", who, chr[s], seconds, arts_n[s], whose);
            builds.said[s] &= (uint8_t)~PAL_SAID_LEFT;
            builds.back[s] = 0;
            builds.empty_ns[s] = 0;
            continue;
        }
        uint8_t set_up = 0;
        plat_mem_read(st + ST_INCAP_OFF, &set_up, 1);
        int drawn = s == lead ? (me->flags & MP_POSE_DRAWN) != 0 : mp_mate_drawn(s);
        int rebuild = mine && builds.back[s];
        if (state == MP_PALETTE_EMPTY && !rebuild) {
            int due = mp_palette_empty(set_up & 1, drawn, &builds.empty_ns[s], now);
            if (due == MP_EMPTY_LEAVE && !(builds.said[s] & PAL_SAID_LEFT)) {
                rt_log("mp: %s (chr %d) has an empty palette %d s into this battle, before the game set it up for the battle and with no weapon out: left to the game",
                       who, chr[s], seconds);
                builds.said[s] |= PAL_SAID_LEFT;
            }
            if (due != MP_EMPTY_BUILD) continue;
            rebuild = 1;
        }
        if (!rebuild) {
            if (!(builds.said[s] & PAL_SAID_DIFFERS))
                rt_log("mp: %s (chr %d) has %d arts on its palette and %d in the build of %s: left as it is", who, chr[s], had, arts_n[s], whose);
            builds.said[s] |= PAL_SAID_DIFFERS;
            continue;
        }
        if (builds.tries[s] >= 3) {
            if (!(builds.said[s] & PAL_SAID_GAVE_UP))
                rt_log("mp: %s (chr %d) still has %d of the %d arts of the build of %s after 3 rebuilds: left as it is", who, chr[s], had, arts_n[s], whose);
            builds.said[s] |= PAL_SAID_GAVE_UP;
            continue;
        }
        if (!palette_rebuild(c, st)) continue;
        builds.tries[s]++;
        int now_autos = 0, read = palette_read(st, live, &now_autos);
        builds.said[s] &= (uint8_t)~PAL_SAID_LEFT;
        rt_log("mp: %s (chr %d) had %s palette %d s into this battle (%d arts, %d auto-attack steps; set up for the battle by the game: %s, weapon %s): "
               "rebuilt from the build of %s, now %d of its %d arts among %d on the palette, and %d auto-attack steps (rebuild %d)",
               who, chr[s], state == MP_PALETTE_EMPTY ? "an empty" : "another build's", seconds, had, autos, set_up & 1 ? "yes" : "no",
               drawn == 1 ? "out" : drawn ? "state unknown" : "not out", whose,
               read ? palette_has(live, arts[s], arts_n[s]) : -1, arts_n[s], read ? palette_arts(live) : -1, now_autos, builds.tries[s]);
    }
}

// Logs what this game's menus changed on the record of a character `holder` holds (mp_build_edits against `written`,
// the build last written over it), now that `theirs`, the holder's build, goes over it again.
static void builds_edits_dropped(const char *who, const char *holder, const uint8_t *written_rec, const uint8_t *rec,
                                 const uint8_t *theirs) {
    unsigned edits = mp_build_edits(written_rec, rec);
    if (!edits) return;   // the record is as this game wrote it: the holder's build itself changed
    char what[256];
    int n = 0;
    if (edits & MP_EDIT_CLASS)
        n += snprintf(what + n, sizeof what - n, "the class (%u here, %u in %s's build) with its Arts", rec[8], theirs[8], holder);
    else if (edits & MP_EDIT_ARTS)
        n += snprintf(what + n, sizeof what - n, "the Arts");
    if (edits & MP_EDIT_OUTFIT) {
        int o = mp_build_look_byte(written_rec, rec);
        n += snprintf(what + n, sizeof what - n, "%sthe outfit (byte +0x%x: %u here, %u in %s's build)", n ? ", " : "", o,
                      rec[o], theirs[o], holder);
    }
    if (edits & MP_EDIT_CLASSES)
        snprintf(what + n, sizeof what - n, "%sskills, gems or accessories of a class", n ? ", " : "");
    rt_log("mp: %s (%s's): what this game changed in a menu or a scene is dropped (%s): %s's build is shown again",
           who, holder, what, holder);
}

// PcRecord fields of a character's progress: level (u32) and experience (u32), and the game's own routine that adds
// experience (and the class points of the same reward) to one character and takes it up through its levels:
// main+0x312b04(document, request), the request {u32 chr_id, u32 exp, u32 class points, ..., +0x80 u64 0, +0x88 u8 0},
// as main+0x874594 gives the party a reward. Battle rewards go into each game's own records only (world.c
// reward_begin_hook): another member's game never adds to the build of a character this player holds.
#define REC_LEVEL 0x3018
#define REC_EXP   0x301c
#define FN_ADD_EXP 0x312b04ull

// A player with no playable character (the guest, whose Hero the base game lets nobody control) watches, and its
// game joins no battle of the party's (mp_combat.c mp_foes_show), so the characters it holds gain little there: in
// run cont96 the party's Valdi stayed at level 22 while the others reached 24 (in the solo game alongside them he kept
// within 700 experience of Noah). Such a game gives each character it holds the experience the leader's first
// character gained, read from the leader's build here (it comes after each battle), less what the character gained
// meanwhile from this game's own rewards: an enemy that comes for the watched body fights this game too, and its
// defeat rewards the characters here (in run cont98 Valdi got 177 from a fight that gave Noah 145, as the game gives
// a character below the enemy's level more). The new level then reaches every game with this player's build.
static void watcher_exp_follow(Cpu *c, uint64_t g, const MpView *v, int i, uint64_t data, const int *local_chr) {
    static struct { int chr; char holder[MP_NAME]; uint32_t exp; } ref;
    static struct { int chr; uint32_t exp, own; } held[MP_BUILDS];   // own: this game's rewards not yet set against the leader's
    static uint8_t request[0x90] __attribute__((aligned(8)));
    int s = -1;
    for (int k = 0; i > 0 && k < MP_BUILDS && s < 0; k++)
        if (v->party.owner[k] == 0 && (swapped & (1 << k)) && local_chr[k] > 0) s = k;
    const uint8_t *rec = s >= 0 && mp_game_spectating() ? build_rec_ptr(data, local_chr[s]) : NULL;
    if (!rec) {
        ref.chr = 0;
        memset(held, 0, sizeof held);
        return;
    }
    // What this game's own rewards gave the characters this player holds since the last look.
    for (int k = 0; k < MP_BUILDS; k++) {
        const uint8_t *own_rec = v->party.owner[k] == i ? build_rec_ptr(data, local_chr[k]) : NULL;
        uint32_t now_exp = 0;
        if (own_rec) memcpy(&now_exp, own_rec + REC_EXP, 4);
        if (!own_rec || held[k].chr != local_chr[k] || now_exp < held[k].exp) {
            held[k].chr = own_rec ? local_chr[k] : 0;
            held[k].exp = now_exp;
            held[k].own = 0;
            continue;
        }
        held[k].own += now_exp - held[k].exp;
        held[k].exp = now_exp;
    }
    uint32_t exp;
    memcpy(&exp, rec + REC_EXP, 4);
    if (ref.chr != local_chr[s] || !mp_name_eq(ref.holder, v->party.m[0].name) || exp < ref.exp) {
        ref.chr = local_chr[s];
        snprintf(ref.holder, sizeof ref.holder, "%s", v->party.m[0].name);
        ref.exp = exp;
        return;
    }
    if (exp == ref.exp) return;
    uint32_t gained = exp - ref.exp;
    ref.exp = exp;
    uint64_t qm = mp_game_system(g, SYS_QUEST), document = qm ? world_rd64(qm + 8) : 0;
    if (!document) return;
    for (int k = 0; k < MP_BUILDS; k++) {
        uint8_t *own_rec = held[k].chr ? build_rec_ptr(data, held[k].chr) : NULL;
        if (!own_rec) continue;
        uint32_t own = held[k].own < gained ? held[k].own : gained, add = gained - own;
        held[k].own -= own;
        uint32_t level = 0, before = held[k].exp, after = before;
        if (add) {
            memset(request, 0, sizeof request);
            uint32_t chr = (uint32_t)held[k].chr;
            memcpy(request, &chr, 4);
            memcpy(request + 4, &add, 4);
            rt_call(c, MOD_MAIN_BASE + FN_ADD_EXP, 2, document, (uint64_t)(uintptr_t)request);
            memcpy(&after, own_rec + REC_EXP, 4);
            held[k].exp = after;
        }
        memcpy(&level, own_rec + REC_LEVEL, 4);
        rt_log("mp: this player only watches: %s gained %u experience on %s's game, so %s (chr %d), whom this player "
               "holds, gains it too: %u from this game's own rewards, %u added (%u to %u), level %u",
               mp_char_name(v->party.mode, s), gained, v->party.m[0].name, mp_char_name(v->party.mode, k), held[k].chr, own,
               add, before, after, level);
    }
}

void mp_builds_share(Cpu *c, uint64_t g, const MpView *v, const MpPose *me) {
    int i = v->party.mode == (mp_mode_fr ? MP_MODE_FR : MP_MODE_BASE) ? mp_me_in(&v->party) : -1;
    int hero_lock = v->party.n > 0 && v->party.mode == MP_MODE_BASE && i >= 0 && v->party.owner[6] >= 0 &&
                    v->party.owner[6] != i;
    __atomic_store_n(&hero_locked_flag, hero_lock, __ATOMIC_RELAXED);
    builds.again |= party_roster_changed(&builds.last, &v->party);
    builds.last = v->party;
    if (i < 0 && !swapped && !hero_swapped) {
        builds.battle_ns = 0;
        return;
    }
    uint64_t data = mp_game_system(g, SYS_DATA);
    // The menus edit the records directly, also the record of a character another member holds, which carries that
    // member's build here. Such an edit is not this player's to make: when the menu closes, every holder's build is
    // taken from the client again and written over it (mp_client_build_rearm), so no game shows a member's character
    // with gear its holder did not choose. This player's edits to their own characters go out as their build.
    // mp_game_tick does not come here while a menu or a scene holds the game: a gap between two runs is one of those.
    if (!data || (me->flags & MP_POSE_PAUSED) || mp_in_chain()) return;
    uint64_t ran = plat_now_ns();
    int held = i >= 0 && builds.ran_ns && mp_elapsed_ns(ran, builds.ran_ns) >= BUILD_HELD_NS;
    if (held) mp_client_build_rearm();
    builds.ran_ns = ran;
    int in_battle = (me->flags & MP_POSE_BATTLE) != 0;

    int local_chr[MP_BUILDS];
    for (int s = 0; s < MP_BUILDS; s++) local_chr[s] = mp_slot_chr(g, s);
    uint8_t refresh_chr[MP_BUILDS] = {0};
    uint8_t rebuild_enh[MP_BUILDS] = {0};
    uint8_t rebuild_pal[MP_BUILDS] = {0};   // a build with other Arts went into the record during a battle
    uint8_t returned[MP_BUILDS] = {0};      // the character (its id) came back to this player with its own build
    uint16_t arts[MP_BUILDS][MP_BUILD_ARTS];
    int arts_n[MP_BUILDS];                  // the Arts of each slot's record after this tick, -1 without a record
    int want_hero_entity = -1;   // -1 no change, 0 remove, >6 spawn this Hero

    uint64_t now = plat_now_ns();
    int send_due = builds.again || !builds.last_out_ns || mp_elapsed_ns(now, builds.last_out_ns) >= BUILD_OUT_NS;
    plat_mutex_lock(&build_lock);
    if (saving || rewarding || restore_pending) {
        plat_mutex_unlock(&build_lock);
        return;
    }
    if (build_data && build_data != data) {
        swapped = 0;
        hero_swapped = 0;
        hero_seen = story_hero_from = -1;
        builds_out = party_out = 0;
        memset(own_chr, 0, sizeof own_chr);
        memset(peer_craft_mask, 0, sizeof peer_craft_mask);
        memset(builds.owner_name, 0, sizeof builds.owner_name);
        memset(written_chr, 0, sizeof written_chr);
    }
    build_data = data;
    check_story_hero_locked();
    // IsHeroSwapLocked (main+310c00) reads this story flag relative to the party record.
    int story_hero_locked = (*(const uint8_t *)(uintptr_t)(data + PC_PARTY_IDS + 0xc58bc) & 4) != 0;
    for (int s = 0; s < MP_BUILDS; s++) {
        int holder = i < 0 ? -1 : v->party.owner[s], bit = 1 << s;
        const char *holder_name = holder >= 0 && holder != i ? v->party.m[holder].name : "";
        // While a party forms a character can pass through several hands within a second. A holder's build goes
        // into the record only once that holder has stayed (mp_build_gate); the way back below never waits.
        int settled = mp_build_gate(&builds.gate, &v->party, i, s, now);
        // If ownership moved away (to us, unowned, or Peer A -> Peer B), restore own[s] first.
        if ((swapped & bit) && (!*holder_name || !mp_name_eq(builds.owner_name[s], holder_name))) {
            uint8_t *old_rec = build_rec_ptr(data, own_chr[s]);
            if (old_rec) {
                if (!in_battle && build_look_changed(old_rec, own[s]) && own_chr[s] == local_chr[s])
                    refresh_chr[s] = own_chr[s];
                if (in_battle && !same_arts(old_rec, own[s])) rebuild_pal[s] = 1;
                build_put_own(old_rec, own[s]);
                if (in_battle) rebuild_enh[s] = 1;
                if (holder == i) returned[s] = own_chr[s];
            }
            swapped &= (uint8_t)~bit;
            own_chr[s] = 0;
            written_chr[s] = 0;
            __atomic_store_n(&peer_craft_mask[s], 0, __ATOMIC_RELEASE);
            builds.owner_name[s][0] = 0;
        }
        if (s == 6 && hero_swapped && (!*holder_name || story_hero_locked) && !in_battle) {
            int previous = party_hero_locked(own_hero);
            if (previous >= 0) {
                if (previous != own_hero) want_hero_entity = own_hero;
                local_chr[6] = own_hero;
                hero_swapped = 0;
            }
        }
        if (holder < 0) continue;
        if (holder == i) {
            uint8_t *rec = build_rec_ptr(data, local_chr[s]);
            if (send_due && rec && !in_battle) {
                memcpy(builds.got, rec, MP_BUILD_BYTES);
                craft_pack(c, g, rec, builds.got + MP_BUILD_BYTES);
                build_move(builds.got, data, 0);
                builds.got[MP_BUILD_DIRT] = 0;   // each game's own (mp.h): a change of it alone sends nothing
                mp_client_build(s, local_chr[s], builds.got, builds.again);
            }
        } else {
            uint8_t peer_chr = 0;
            if (!settled) continue;   // the build stays with the client until the holder has
            if (!mp_client_build_take(s, holder_name, &peer_chr, builds.got) || mp_slot_of(peer_chr) != s) continue;
            uint8_t *rec = build_rec_ptr(data, peer_chr);
            if (!rec) continue;
            if ((swapped & bit) && own_chr[s] != peer_chr) {
                uint8_t *prev = build_rec_ptr(data, own_chr[s]);
                if (prev) build_put_own(prev, own[s]);
                swapped &= (uint8_t)~bit;
                own_chr[s] = 0;
            }
            if (!(swapped & bit)) {
                memcpy(own[s], rec, MP_BUILD_BYTES);
                own_chr[s] = peer_chr;
                swapped |= (uint8_t)bit;
            }
            if (!mp_name_eq(builds.owner_name[s], holder_name)) {
                snprintf(builds.owner_name[s], MP_NAME, "%s", holder_name);
                rt_log("mp: %s (chr %u) has %s's build", mp_char_name(v->party.mode, s), peer_chr, holder_name);
            }
            build_move(builds.got, data, 1);
            int craft_chg = craft_apply(c, s, builds.got, builds.got + MP_BUILD_BYTES);
            // Preserve local stats_obj vtable at +0x3010 and the character's dirt in this game (mp.h, MP_BUILD_DIRT);
            // copy the rest of the holder's PcRecord.
            memcpy(builds.got + 0x3010, rec + 0x3010, 8);
            builds.got[MP_BUILD_DIRT] = rec[MP_BUILD_DIRT];
            int rec_chg = memcmp(rec, builds.got, MP_BUILD_BYTES) != 0;
            // The first run after a menu or a scene: what this game changed on the record since the holder's build
            // was last written (a menu, or a lesson that ended the menu) goes now, the class with its Arts, skills
            // and gems included. Said once per menu, for each character it touched.
            if (held && rec_chg && written_chr[s] == peer_chr)
                builds_edits_dropped(mp_char_name(v->party.mode, s), holder_name, written[s], rec, builds.got);
            if (rec_chg) {
                int look = build_look_changed(rec, builds.got);
                if (in_battle && !same_arts(rec, builds.got)) rebuild_pal[s] = 1;
                memcpy(rec, builds.got, MP_BUILD_BYTES);
                if (!in_battle && look && local_chr[s] == peer_chr) refresh_chr[s] = peer_chr;
            }
            memcpy(written[s], rec, MP_BUILD_BYTES);
            written_chr[s] = peer_chr;
            if (in_battle && (rec_chg || craft_chg)) rebuild_enh[s] = 1;
        }
    }
    // The holder's Hero a story command took out (check_story_hero_locked) comes back only once the holder's build
    // names another: the holder's game has passed the same command, or the holder picked a Hero.
    if (story_hero_from >= 0 && (swapped & (1 << 6)) && own_chr[6] != story_hero_from) story_hero_from = -1;
    if (hero_lock && !story_hero_locked && story_hero_from < 0 && (swapped & (1 << 6)) && !in_battle &&
        (!builds.hero_rebuild_ns || mp_elapsed_ns(now, builds.hero_rebuild_ns) >= 1500000000ull)) {
        int target = own_chr[6], previous = party_hero_locked(target);
        if (previous >= 0 && previous != target) {
            if (!hero_swapped) own_hero = previous;
            hero_swapped = 1;
            want_hero_entity = target;
        }
    }
    for (int s = 0; s < MP_BUILDS; s++) {
        const uint8_t *rec = build_rec_ptr(data, local_chr[s]);
        arts_n[s] = rec ? mp_build_arts(rec, arts[s]) : -1;
    }
    plat_mutex_unlock(&build_lock);
    if (want_hero_entity >= 0) hero_entity_swap(c, g, data, want_hero_entity);
    for (int s = 0; s < MP_BUILDS; s++) {
        if (refresh_chr[s]) build_refresh_model(c, g, s, refresh_chr[s]);
        if (rebuild_enh[s]) {
            uint64_t st = mp_statuses(c, mp_body_of(g, s));
            if (st) rt_call(c, MOD_MAIN_BASE + FN_REBUILD_ENH, 2, st, (uint64_t)1);
        }
        // The palette is the game's own copy of the record's Arts (palettes_check): in a battle it is built again
        // for a build with other Arts and for every character that comes back to this player. Outside a battle
        // the game builds it from the record when it sets the character up for the next one.
        const char *who = mp_char_name(v->party.mode, s);
        uint64_t st = in_battle && (rebuild_pal[s] || returned[s]) ? palette_holder(c, g, s) : 0;
        uint16_t live[MP_PALETTE_SLOTS] = {0};
        int autos = 0, rebuilt = st && palette_rebuild(c, st) && palette_read(st, live, &autos);
        if (returned[s]) {
            builds.back[s] = 1;   // palettes_check looks again a second into the battle, and a second after this
            builds.check_ns = now;
            if (rebuilt) rt_log("mp: %s (chr %d) is this player's again: own build restored, palette rebuilt (%d arts)", who, returned[s], palette_arts(live));
            else rt_log("mp: %s (chr %d) is this player's again: own build restored (%d arts), palette %s", who, returned[s], arts_n[s] < 0 ? 0 : arts_n[s],
                        in_battle ? "not rebuilt (no status holder of its own now)" : "built from it when the next battle starts");
        }
        else if (rebuilt) rt_log("mp: %s (chr %d) has other Arts in its build now: palette rebuilt in this battle (%d arts)", who, local_chr[s], palette_arts(live));
    }
    palettes_check(c, g, v, i, me, now, arts, arts_n, local_chr);
    if (!in_battle) watcher_exp_follow(c, g, v, i, data, local_chr);
    if (send_due && !in_battle) {
        builds.last_out_ns = now;
        builds.again = 0;
    }
}

static void build_scope(int *depth, int begin) {
    plat_mutex_lock(&build_lock);
    if (begin) (*depth)++;
    else if (*depth > 0) (*depth)--;
    if (saving || rewarding || !restore_pending)
        sync_scope_locked();
    plat_mutex_unlock(&build_lock);
}

void mp_game_save(int begin) {
    build_scope(&saving, begin);
}

void mp_game_reward(int begin) {
    build_scope(&rewarding, begin);
}

void mp_builds_restore(Cpu *c, uint64_t g, int force) {
    if (!force && !__atomic_load_n(&restore_pending, __ATOMIC_ACQUIRE)) return;
    int rearm = 0, restore_hero_ent = -1;
    uint64_t data = g ? mp_game_system(g, SYS_DATA) : 0;
    plat_mutex_lock(&build_lock);
    if (data == build_data) check_story_hero_locked();
    if (swapped || hero_swapped) {
        if (data && data == build_data && (saving || rewarding)) {
            __atomic_store_n(&restore_pending, 1, __ATOMIC_RELEASE);
        } else {
            if (data && data == build_data) {
                if (!builds_out) builds_swap_locked();
                if (hero_swapped) {
                    if (party_out) restore_hero_ent = party_hero_locked(-1);
                    else if (party_hero_locked(own_hero) >= 0) restore_hero_ent = own_hero;
                }
            }
            swapped = 0;
            hero_swapped = 0;
            story_hero_from = -1;
            builds_out = party_out = 0;
            memset(own_chr, 0, sizeof own_chr);
            memset(peer_craft_mask, 0, sizeof peer_craft_mask);
            __atomic_store_n(&restore_pending, 0, __ATOMIC_RELEASE);
            rearm = 1;
        }
    }
    // A world left or loaded again starts with its own Hero, which nothing here has read yet.
    if (force) hero_seen = story_hero_from = -1;
    plat_mutex_unlock(&build_lock);
    if (c && g && data && restore_hero_ent >= 0) hero_entity_swap(c, g, data, restore_hero_ent);
    if (rearm) mp_client_build_rearm();
}

void mp_sync_reset(Cpu *c, uint64_t g) {
    mp_client_tutorial_take(NULL, 0, 0, 0, 0, NULL, 0);
    while (field_loot) remove_loot(c, g, 0, &field_loot);
    __atomic_store_n(&hero_locked_flag, 0, __ATOMIC_RELAXED);
    mp_builds_restore(c, g, 1);
    __atomic_store_n(&story_wait_hud, 0, __ATOMIC_RELAXED);
    memset(&story, 0, sizeof story);
    memset(&builds, 0, sizeof builds);
}
