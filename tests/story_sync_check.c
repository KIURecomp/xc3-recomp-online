// Exercise native story input and autosaves while a party is active.
#include <assert.h>
#include <stdarg.h>
#include "mp_sync.c"

int mp_on, mp_mode_fr, mp_party_fight;
static uint64_t clock_ns = 1, held, guest_held;
static uint32_t event_id, point = 1001, theater_type = 97;
static uint8_t theater_registered, theater_playing;
static float local_x;
// game_data reaches the game's table pointers (SYS_DATA + 0x23a000 + 0x1480, one per table id).
static uint8_t page[0x1000], game_data[0x23a000 + 0x1480 + 8 * 0x100];
static const char *local_event;   // the name the game gives the event it plays; NULL: none, the pose says "#id"
// The event queue: items with the standby byte at +0x18 and the over byte at +0x1a. One item, the one that plays, unless
// a check puts an event on standby behind it (queue_len 2; the name of item 1 is standby_event).
static uint8_t event_items[2][0x20];
static uint64_t event_system[(0xb48 + 0x68) / 8], event_queue[2] = {(uintptr_t)event_items[0], (uintptr_t)event_items[1]};
static int queue_len = 1;
static const char *standby_event;
static char last_event[64];   // the event name of the last Tick's pose
static uint8_t *quest_manager;    // a quest manager for Check_Quest_Steps, NULL for a game without one
static const char *logged;   // the last log line's format
static uint32_t local_set;
static MpView view;
static int taken, placements;
// Check_Gimmick_Events: this game's GimmickManager, its event gimmick and what the game's functions answer.
static uint8_t gimmick_manager[0x690], gimmick[0x200], gimmick_requests_block[0xb00];
static uint64_t gimmick_chain[8], links_slot, battle_slot;
static int gimmick_test, gimmick_holds = 1, gimmick_starts;
static uint8_t *tutorial_manager;   // the tutorial system for Check_Quest_Sync's lesson, NULL for none
static const uint64_t gimmick_vtable = 0x5000;

void *rt_patch_page(void) { return page; }
uint64_t plat_now_ns(void) { return ++clock_ns; }
const char *mp_client_name(void) { return "Local"; }
const char *cfg_get(const char *name) { return NULL; }
uint64_t input_held(void) { return held; }
uint64_t input_guest_held(void) { return guest_held; }
void plat_mutex_lock(PlatMutex *lock) {}
void plat_mutex_unlock(PlatMutex *lock) {}
void rt_log(const char *format, ...) { logged = format; }
void kern_fiber_dump(void) {}
// mp_client_quests: what this game last told the party; mp_client_quests_of: the leader's finished quests, once given.
static MpQuests quests_told, quests_of_leader;
static int quests_told_n, quests_of_leader_given;
void mp_client_quests(const MpQuests *mine) { quests_told = *mine, quests_told_n++; }
// mp_game_jump_near: the Skip Travels asked for, and the last one's map.
static int jumps;
static uint32_t jumped_map;
static float jumped_x;
int mp_game_jump_near(Cpu *c, uint64_t g, uint32_t map, const float pos[3]) { return jumps++, jumped_map = map, jumped_x = pos[0], 1; }
int mp_client_quests_of(const char *name, MpQuests *out) {
    if (!quests_of_leader_given || strcmp(name, "Starter")) return 0;
    *out = quests_of_leader;
    return 1;
}
uint32_t world_event(void) { return event_id; }
uint64_t world_rd64(uint64_t at) {
    if (at == MOD_MAIN_BASE + 0x1b64a90) return (uintptr_t)&theater_registered;
    if (at == MOD_MAIN_BASE + 0x1b64a98) return (uintptr_t)&theater_type;
    if (at == MOD_MAIN_BASE + GMK_EVENT_VTABLE) return gimmick_vtable;
    if (at == MOD_MAIN_BASE + LINKS) return (uintptr_t)&links_slot;
    if (at == MOD_MAIN_BASE + BATTLE) return (uintptr_t)&battle_slot;
    assert(local_event || quest_manager || gimmick_test);   // only these tests give the game memory to read
    uint64_t value;
    memcpy(&value, (const void *)(uintptr_t)at, sizeof value);
    return value;
}
uint64_t mp_game_system(uint64_t g, uint64_t slot) {
    if (slot == SYS_QUEST) return (uintptr_t)quest_manager;
    if (slot == SYS_GIMMICKS) return gimmick_test ? (uintptr_t)gimmick_manager : 0;
    if (slot == SYS_TUTORIAL) return (uintptr_t)tutorial_manager;
    return slot == SYS_DATA ? (uintptr_t)game_data : slot == 0x1b517e8;
}
// The event players world_event_players reports: an event gimmick's event on standby for Check_Gimmick_Events.
static WorldEventPlayer players[2];
static int players_n;
int world_event_players(uint64_t self, WorldEventPlayer *out, int max) {
    memcpy(out, players, sizeof *players * (size_t)players_n);
    return players_n;
}
// The world's state block (st[0xe9] bit 0: the state bit main+0x4d97d0 checks) and the access gate's calls of the game.
static uint8_t world_state_block[0x100];
static uint64_t state_hold_object = 1, state_hold_on = 1;
const uint8_t *world_state(Cpu *c, uint64_t self) { return world_state_block; }
uint32_t mp_body_of(uint64_t g, int slot) { return 1; }
// The story point the scene of Check_Catch_Up_Bound sets (evt.bdat), 0 for every other scene.
static uint32_t scene_sets;
uint32_t mp_event_story_set(uint64_t g, const char *event) { return event && !strcmp(event, "sq000106f") ? scene_sets : 0; }
// No scene here links to another, and no event sets a story point between two others (no evt.bdat in this test).
uint32_t mp_event_link(uint64_t g, const char *event, uint32_t *self, char *out, size_t size) { *self = 0; return 0; }
uint32_t mp_event_setting(uint64_t g, uint32_t after, uint32_t upto, char *out, size_t size) { return 0; }
static int spectating;
int mp_game_spectating(void) { return spectating; }
void mp_entity_place(Cpu *c, uint64_t g, uint32_t body, const float pos[3], float yaw, float alpha, int move) { placements++; }

int plat_mem_read(uint64_t at, void *dst, size_t size) {
    if (!at) return 0;
    memcpy(dst, (const void *)(uintptr_t)at, size);
    return 1;
}

uint64_t rt_call(Cpu *c, uint64_t function, int count, ...) {
    if (function == MOD_MAIN_BASE + FN_STORY) return point;
    if (function == MOD_MAIN_BASE + 0xd22464) return theater_playing;
    if (function == MOD_MAIN_BASE + FN_EVENT_NAME) {
        va_list args;
        va_start(args, count);
        uint64_t item = va_arg(args, uint64_t);
        va_end(args);
        return (uintptr_t)(item == (uintptr_t)event_items[1] ? standby_event : local_event);
    }
    if (gimmick_test) {
        va_list args;
        va_start(args, count);
        uint64_t first = count ? va_arg(args, uint64_t) : 0, second = count > 1 ? va_arg(args, uint64_t) : 0;
        va_end(args);
        if (function == MOD_MAIN_BASE + FN_GIMMICK_FIND) return first == (uintptr_t)gimmick_manager && second == 0x966596e4 ? (uintptr_t)gimmick : 0;
        if (function == MOD_MAIN_BASE + FN_GIMMICK_COND) return assert(first == (uintptr_t)gimmick + 0x30), gimmick_holds;
        if (function == MOD_MAIN_BASE + FN_GIMMICK_EVENT) {
            assert(first == (uintptr_t)gimmick);
            gimmick_starts++;
            gimmick_requests_block[0xab0] = 1;   // the gimmick's request waits in its manager
            return 0;
        }
        if (function == MOD_MAIN_BASE + FN_GIMMICK_READY) return assert(first == (uintptr_t)gimmick_requests_block), 1;
        if (function == MOD_MAIN_BASE + FN_EVENT_FREE || function == MOD_MAIN_BASE + FN_FIELD_FREE) return 0;
        // main+0x4adc28: the gimmick of a pending request, while that gimmick lives.
        if (function == MOD_MAIN_BASE + FN_GIMMICK_HELD)
            return assert(first == (uintptr_t)gimmick_requests_block), gimmick_requests_block[0xab0] ? (uintptr_t)gimmick : 0;
        if (function == MOD_MAIN_BASE + FN_STATE_HOLD) return state_hold_object = first, state_hold_on = second, 0;
    }
    assert(function == MOD_MAIN_BASE + FN_EVENTS);
    if (!local_event) return 0;
    event_system[(0xb48 + 0x58) / 8] = (uintptr_t)&event_queue[0];   // one queued event, the one that plays
    event_system[(0xb48 + 0x60) / 8] = (uintptr_t)&event_queue[queue_len];
    return (uintptr_t)event_system;
}

static void Tick(uint32_t id, unsigned flags) {
    MpPose local = {.chr = 1, .map = 1, .flags = flags};
    local.pos[0] = local_x;
    uint64_t buttons = 0;
    event_id = id;
    taken = 0;
    mp_story_share(NULL, 0, &view, &local, &taken, &buttons);
    guest_held = taken ? buttons : held;
    local_set = local.set;
    memcpy(last_event, local.event, sizeof last_event);
    if (theater_playing && id) assert(!local.event_id && !local.event[0] && (local.flags & MP_POSE_PAUSED));
    else assert(local.event_id == id && (!id || local.event_held == guest_held));
}

// The scene's starter skipped it and is out of it: this game presses the skip itself, first a release, then a hold.
static void Skip_Tick(uint32_t id) {
    Tick(id, 0);
    assert(taken && !guest_held);
    clock_ns += SKIP_GAP_NS;
    Tick(id, 0);
    assert(taken && guest_held == (1u << B_X));
}

static void Check_Scenes(void) {
    uint16_t skip = 1u << B_X, accept = 1u << B_A;
    view.party.n = 2;
    strcpy(view.party.m[0].name, "Starter");
    strcpy(view.party.m[1].name, "Local");
    view.party.owner[0] = 1;
    view.peers_n = 1;
    strcpy(view.peers[0].name, "Starter");
    MpPose *peer = &view.peers[0].pose;
    peer->map = 1;
    Tick(0, 0);
    // Both trigger the scene naturally. One client still reports the previous scenario point.
    peer->event_id = 10005;
    strcpy(peer->event, "ev01005100");
    peer->event_held = peer->press_ring[0] = skip;
    peer->presses = 1;
    Tick(10005, 0);
    assert(taken && guest_held == skip && !placements);
    Tick(10005, 0);
    assert(taken && guest_held == skip && story.presses == 1);
    peer->event_held = 0;
    Tick(10005, 0);
    assert(taken && !guest_held);
    peer->event_held = peer->press_ring[1] = skip;
    peer->presses = 2;
    Tick(10005, 0);
    peer->event_id = 10010;
    peer->press_ring[0] = accept;
    peer->event_held = 0;
    peer->presses = 1;
    Skip_Tick(10005);
    Tick(10010, 0);
    assert(taken && guest_held == accept);
    Tick(10010, 0);
    assert(taken && !guest_held && story.presses == 1 && story.ring[0] == accept);
    peer->story = point;
    Tick(0, 0);
    assert(taken && mp_game_story_wait());
    Tick(0, MP_POSE_BATTLE);
    assert(!taken && !mp_game_story_wait());
    peer->event_id = 0;
    peer->event[0] = 0;
    Tick(0, 0);
    peer->event_id = 10020;
    strcpy(peer->event, "#10020");
    Tick(0, MP_POSE_PAUSED);
    assert(!taken && !placements);
    peer->story = point + 1;
    Tick(0, 0);
    assert(!taken && !placements);
    peer->event_follower = 1;
    Tick(10020, 0);
    assert(!taken);
    peer->event_follower = 0;
    Tick(10020, 0);
    assert(taken);
    view.party.n = 0;
    Tick(10020, 0);
    assert(!taken && !story.with[0]);
    view.party.n = 2;
    theater_registered = theater_playing = 1;
    peer->story = point;
    Tick(10020, 0);
    assert(!taken && !placements);
    theater_playing = 0;
}

// A follower whose scene changed other game flags than the starter's says so once both are done with it. A starter
// who is past a later scene by then is not compared.
static void Check_Flags(void) {
    static const uint32_t other[] = {0, 1, 0x10001};   // the same flags, other flags, a later scene
    MpPose *peer = &view.peers[0].pose, before = *peer;
    for (int k = 0; k < 3; k++) {
        memset(&story, 0, sizeof story);
        peer->event_id = 10030;
        strcpy(peer->event, "#10030");
        Tick(10030, 0);
        assert(taken && story.with_joined);
        game_data[FLAGS_1BIT + 9] ^= 4;
        Tick(0, 0);
        assert(local_set >> 16 == 10030 && mp_game_story_wait());
        peer->event_id = 0;
        peer->event[0] = 0;
        peer->set = local_set ^ other[k];
        logged = NULL;
        Tick(0, 0);
        assert(!story.with[0] && !logged);
        Tick(0, 0);
        assert(!logged == (k != 1));
    }
    *peer = before;
}

static void Check_Field_Join(void) {
    memset(&story, 0, sizeof story);
    MpPose *peer = &view.peers[0].pose;
    peer->pos[0] = 4.0f;
    for (int attempt = 0; attempt < 4; attempt++) {
        peer->event_id = 10100 + attempt;
        int before = placements;
        held = 0;
        local_x = 0;
        Tick(0, 0);
        assert(placements == before + 1 && !taken);
        local_x = peer->pos[0];
        clock_ns += 500000000;
        Tick(0, 0);
        assert(!taken);
        if (attempt == 1) held = 1u << B_A;
        if (attempt == 2) local_x += 2.0f;
        if (attempt == 3) mp_story_cancel_join();
        clock_ns += JOIN_TIMEOUT_NS;
        Tick(0, 0);
        assert(!taken && placements == before + 1 + (attempt == 0));
    }
}

// A member watching a character someone else holds joins that member's scene only as a spectator.
static void Check_Spectator_Join(void) {
    memset(&story, 0, sizeof story);
    MpPose *peer = &view.peers[0].pose;
    view.party.owner[0] = 0;
    local_x = 0, held = 0;
    peer->event_id = 10200;
    int before = placements;
    Tick(0, 0);
    assert(placements == before);
    spectating = 1;
    Tick(0, 0);
    assert(placements == before + 1 && !taken);
    mp_story_cancel_join();
    spectating = 0;
    view.party.owner[0] = 1;
    peer->event_id = 0;
    clock_ns += JOIN_TIMEOUT_NS;
    Tick(0, 0);
}

static void Check_Late_Skips(void) {
    memset(&story, 0, sizeof story);
    MpPose *peer = &view.peers[0].pose;
    peer->map = 2;   // starter is already in the next area
    clock_ns += 4;
    view.skipped[0] = (MpStorySkip){.name = "Starter", .event = 12, .map = 1, .started = clock_ns - 1, .ns = clock_ns};
    view.skipped[1] = (MpStorySkip){.name = "Starter", .event = 11, .map = 1, .started = clock_ns - 3, .ns = clock_ns - 2};
    Skip_Tick(11);
    Skip_Tick(12);
    Tick(13, 0);
    assert(!taken);
    Tick(11, 0);   // a later viewing of the same scene belongs to the local player
    assert(!taken);
    strcpy(view.party.m[0].name, "Local");
    strcpy(view.party.m[1].name, "Starter");
    view.skipped[0] = (MpStorySkip){.name = "Starter", .event = 14, .map = 1, .started = clock_ns - 1, .ns = clock_ns};
    Skip_Tick(14);   // the guest finished before the host entered
    Tick(0, 0);
    Tick(15, 0);
    clock_ns++;
    view.skipped[0] = (MpStorySkip){.name = "Starter", .event = 15, .map = 1, .started = clock_ns - 1, .ns = clock_ns};
    Tick(15, 0);   // a simultaneous guest skip cannot override the host
    assert(!taken);
    Tick(0, 0);
    view.skipped[0].ns = ++clock_ns;   // guest's old completion reaches us after the host's scene ended
    Tick(15, 0);
    assert(!taken);
    peer->map = 1;
}

// The starter skips a scene and is out of it while this game still plays it, as when this game started the scene two
// seconds later. The skip reaches this game as separate presses, never as one unbroken hold (which the game does not
// take for a press: the scene played to its end under it). A scene that outlasts the presses is handed back to the
// local player, also while the starter stays near and while the record of their skip is fresh, and is not taken again.
static void Check_Skip_Ends(int recorded) {
    memset(&story, 0, sizeof story);
    memset(view.skipped, 0, sizeof view.skipped);
    MpPose *peer = &view.peers[0].pose, before = *peer;
    uint16_t skip = 1u << B_X;
    strcpy(view.party.m[0].name, "Starter");
    strcpy(view.party.m[1].name, "Local");
    held = 0;
    Tick(0, 0);
    if (!recorded) {
        peer->event_id = 15005;
        strcpy(peer->event, "fev01110010");
        peer->event_held = peer->press_ring[0] = skip;
        peer->presses = 1;
        Tick(15005, 0);
        Tick(15005, 0);
        assert(taken && guest_held == skip && story.skipping);
    }
    // The starter is through: two story points on, in the field, 30 m away.
    peer->event_id = 0;
    peer->event[0] = 0;
    peer->event_held = peer->presses = 0;
    peer->story = point + 2;
    peer->pos[0] = 30.0f;
    if (recorded) view.skipped[0] = (MpStorySkip){.name = "Starter", .event = 15005, .map = 1, .started = clock_ns, .ns = clock_ns + 1};
    clock_ns += 2;
    int presses = 0, releases = 0, was = 1;
    uint64_t began = clock_ns, down = 0, longest = 0;
    for (; clock_ns - began < SKIP_FOLLOW_NS - SKIP_GAP_NS; clock_ns += 50000000) {
        held = 1u << B_A;   // the local player's own button does not reach the game meanwhile
        Tick(15005, 0);
        assert(taken && !(guest_held & ~(uint64_t)skip) && story.with[0]);
        int now = guest_held != 0;
        presses += now && !was;
        releases += !now && was;
        if (now && !was) down = clock_ns;
        if (now && clock_ns - down > longest) longest = clock_ns - down;
        was = now;
    }
    assert(presses >= (int)(SKIP_FOLLOW_NS / SKIP_PULSE_NS) && releases >= presses && longest < SKIP_PULSE_NS);
    clock_ns += 2 * SKIP_GAP_NS;
    logged = NULL;
    for (int k = 0; k < 100; k++, clock_ns += 50000000) {
        Tick(15005, 0);
        assert(!taken && guest_held == (1u << B_A) && !story.with[0] && !story.skipping);
        if (!k) assert(logged);
    }
    Tick(0, 0);
    held = 0;
    assert(!story.skip_over && !story.skip_at);
    *peer = before;
    memset(view.skipped, 0, sizeof view.skipped);
    Tick(0, 0);
}

// A talk (run cont24: sq000102t, the shopkeeper's, with the shop inside it) is each player's own. A member's talk
// moves nobody to it; this game's own talk takes no member's presses, held buttons or skip, also when the member
// began the same talk first, and when it is over this game does not wait for a member who is still in theirs.
static void Check_Talks(void) {
    memset(&story, 0, sizeof story);
    memset(view.skipped, 0, sizeof view.skipped);
    MpPose *peer = &view.peers[0].pose, before = *peer;
    uint16_t skip = 1u << B_X, accept = 1u << B_A;
    static const struct { uint32_t id; const char *name; } talks[] = {{16015, "sq000102t"}, {20019, "tlk111001"}, {21240, "ask000004"}};
    held = 0, local_x = 0;
    Tick(0, 0);
    for (int k = 0; k < 3; k++) {
        peer->story = point;
        peer->pos[0] = 4.0f;
        peer->event_id = talks[k].id;
        strcpy(peer->event, talks[k].name);
        peer->event_held = peer->press_ring[0] = skip;
        peer->presses = 1;
        int placed = placements;
        logged = NULL;
        for (int tick = 0; tick < 3; tick++, clock_ns += 300000000) {
            Tick(0, 0);
            assert(placements == placed && !taken && !story.with[0] && !story.join_active && !logged);
        }
        // The local player uses the Talk prompt too: the member, first in the party and first in the talk, is not
        // followed, and the local player's A reaches the game where the member holds X.
        local_event = talks[k].name;
        held = accept;
        for (int tick = 0; tick < 3; tick++) {
            Tick(talks[k].id, 0);
            assert(!taken && guest_held == accept && !story.with[0]);
        }
        // The member leaves their talk with X held: the record of it skips nothing here.
        peer->event_id = 0;
        peer->event[0] = 0;
        view.skipped[0] = (MpStorySkip){.name = "Starter", .event = talks[k].id, .map = 1, .started = clock_ns - 1, .ns = clock_ns};
        Tick(talks[k].id, 0);
        assert(!taken && guest_held == accept && !story.with[0] && !story.skipping);
        memset(view.skipped, 0, sizeof view.skipped);
        // The member is in the talk again when this game's ends: no wait.
        peer->event_id = talks[k].id;
        strcpy(peer->event, talks[k].name);
        local_event = NULL;
        held = 0;
        Tick(0, 0);
        assert(!taken && !mp_game_story_wait() && placements == placed);
        peer->event_id = 0;
        peer->event[0] = 0;
        Tick(0, 0);
    }
    // A talk the pose has no name for yet (the quest list holds talks and scenes) is not joined until it has one.
    peer->event_id = 16019;
    strcpy(peer->event, "#16019");
    int placed = placements;
    Tick(0, 0);
    assert(placements == placed && !story.with[0]);
    strcpy(peer->event, "sq000106f");
    Tick(0, 0);
    assert(placements == placed + 1 && mp_name_eq(story.with, "Starter"));
    // Brought to the member for that scene, the local player starts a talk instead, or another event: the follow is
    // over at once, and this game does not report itself as taking the member's input.
    for (int other = 0; other < 2; other++) {
        local_event = other ? NULL : "sq000105t";
        Tick(other ? 10410 : 16018, 0);
        assert(!taken && !story.with[0]);
        local_event = NULL;
        Tick(0, 0);
        peer->event_id = 16021 + other;   // the next scene of the member
        Tick(0, 0);
        assert(mp_name_eq(story.with, "Starter"));
    }
    mp_story_cancel_join();
    // After a scene shared with the member, who is still in it, the local player talks to someone.
    peer->event_id = 10420;
    strcpy(peer->event, "ev01042000");
    Tick(10420, 0);
    assert(taken && mp_name_eq(story.with, "Starter"));
    local_event = "tlk111001";
    Tick(20019, 0);
    assert(!taken && !story.with[0]);
    local_event = NULL;
    *peer = before;
    Tick(0, 0);
}

// The pose names the event that plays, not one loaded behind it on standby (run cont50: Bea's game played sq000304f
// with sq000305f on standby at the end of the queue, and the pose named sq000305f), nor one that is over.
static void Check_Standby_Event_Name(void) {
    memset(&story, 0, sizeof story);
    local_event = "sq000304f";
    standby_event = "sq000305f";
    queue_len = 2;
    event_items[1][0x18] = 1;
    Tick(16032, 0);
    assert(!strcmp(last_event, "sq000304f"));
    event_items[1][0x18] = 0;   // started: it is the one that plays now
    Tick(16033, 0);
    assert(!strcmp(last_event, "sq000305f"));
    event_items[1][0x1a] = 1;   // over: the one before it names the event
    Tick(16033, 0);
    assert(!strcmp(last_event, "sq000304f"));
    event_items[1][0x1a] = 0;
    queue_len = 1;
    local_event = standby_event = NULL;
    Tick(0, 0);
    memset(&story, 0, sizeof story);
}

// A scene a quest step starts (QST_Purpose CallEventA) is joined only by a game whose main-story quest leads to that
// step. A game that finished the step in an earlier session is at the same story point and stays where it is (run
// cont24: the leader was moved 150 m to members who were steps behind). A scene no quest starts is joined as before.
// Quest 7 (main story): purpose 100 has no event and leads to 101, which starts sq000106f and leads to 102, which
// starts fev01120010. The quest manager's one active quest is this one, busy, so no step is finished in these checks.
// Returns the active entry (u32 words: +0 quest id, +8 current purpose).
static uint32_t *Quest_Setup(void) {
    // Tables as quest_row reads them: +0xc rows, +0x10 first id, +0x20 row data, +0x24 row size, +0x28 strings.
    static uint32_t quests[0x40], purposes[0x80];
    static uint64_t quests_object[4], purposes_object[4], node[8];
    static uint8_t manager[0x500];
    quests[3] = 1, quests[4] = 7, quests[8] = 0x40, quests[9] = 0x10;       // quest 7, QuestCategory 0: main story
    purposes[3] = 3, purposes[4] = 100, purposes[8] = 0x40, purposes[9] = 0x10, purposes[10] = 0x80;
    uint8_t *rows = (uint8_t *)purposes + 0x40;
    char *names = (char *)purposes + 0x80;
    strcpy(names + 1, "sq000106f");
    strcpy(names + 0x10, "fev/fev01120010");
    memcpy(rows + 8, (uint16_t[]){101}, 2);                                 // purpose 100: no event, then 101
    memcpy(rows + 0x10 + 8, (uint16_t[]){102}, 2);                          // purpose 101 starts sq000106f, then 102
    memcpy(rows + 0x10 + 0xa, (uint32_t[]){1}, 4);
    memcpy(rows + 0x20 + 0xa, (uint32_t[]){0x10}, 4);                       // purpose 102 starts fev01120010
    quests_object[3] = (uintptr_t)quests, purposes_object[3] = (uintptr_t)purposes;
    memcpy(game_data + 0x23a000 + 0x1480 + 8 * TAB_QST_LIST, (uint64_t[]){(uintptr_t)quests_object}, 8);
    memcpy(game_data + 0x23a000 + 0x1480 + 8 * TAB_QST_PURPOSE, (uint64_t[]){(uintptr_t)purposes_object}, 8);
    uint32_t *entry = (uint32_t *)&node[3];                                 // the manager's one active quest
    node[2] = entry[0] = 7;
    memcpy(manager + 0x70, (uint64_t[]){(uintptr_t)node}, 8);
    memcpy(manager + 0x2d0, (uint64_t[]){1}, 8);                            // busy: no step is finished in this check
    quest_manager = manager;
    return entry;
}

static void Check_Quest_Steps(void) {
    uint32_t *entry = Quest_Setup();
    MpPose *peer = &view.peers[0].pose, before = *peer;
    static const struct { uint32_t purpose, id; const char *event; int joins; } cases[] = {
        {100, 16019, "sq000106f", 1},       // one purpose without an event away
        {101, 16019, "sq000106f", 1},       // the purpose this game is on
        {102, 16019, "sq000106f", 0},       // this game is past it
        {100, 15020, "fev01120010", 0},     // another scene comes first
        {102, 15020, "fev01120010", 1},     // the name with its folder in the table
        {102, 10400, "ev01990100", 1},      // no quest starts it
    };
    for (unsigned k = 0; k < sizeof cases / sizeof *cases; k++) {
        memset(&story, 0, sizeof story);
        held = 0, local_x = 0;
        entry[2] = cases[k].purpose;
        peer->event_id = 0;
        peer->event[0] = 0;
        Tick(0, 0);
        peer->story = point;
        peer->pos[0] = 4.0f;
        peer->event_id = cases[k].id;
        strcpy(peer->event, cases[k].event);
        int placed = placements;
        logged = NULL;
        Tick(0, 0);
        assert(placements == placed + cases[k].joins && !taken && !!story.with[0] == cases[k].joins && logged);
        logged = NULL;
        Tick(0, 0);   // said once, and not tried again while the member plays it
        assert(placements == placed + cases[k].joins && !logged);
        mp_story_cancel_join();
    }
    quest_manager = NULL;
    memset(&story, 0, sizeof story);
    *peer = before;
    Tick(0, 0);
}

// A main-story purpose that waits for another quest is played through that quest (mp_sync.c quest_reach): purpose 100
// of quest 7 has a Condition task whose condition is the state of quest 8 (QST_Task -> QST_TaskCondition -> the
// FLD_ConditionList row of that id hash -> FLD_ConditionQuest), and quest 8, active at purpose 103, starts sq000305f.
// A member's sq000305f is joined while quest 8 is active (run cont49: the members' "Riku and Manana", quest 122, held
// the gem purpose that Chapter 2 waits for); with quest 8 not active it is not, as no purpose of quest 7 starts it.
static void Check_Quest_Through_Waited_Quest(void) {
    uint32_t *entry = Quest_Setup();
    static uint32_t purposes[0x80];
    static uint8_t tasks[0x40 + 0x40], conds[0x40 + 12], list[0x40 + 2 * 16], quest_conds[0x40 + 40];
    static uint64_t tasks_object[4], conds_object[4], list_object[4], quest_conds_object[4], node2[8];
    uint64_t *slots = (uint64_t *)(game_data + 0x23a000 + 0x1480);
    uint64_t purposes_before = slots[TAB_QST_PURPOSE];
    // The purposes of Quest_Setup with a fourth, 103 (quest 8), and a task for 100.
    memcpy(purposes, (void *)(uintptr_t)((uint64_t *)(uintptr_t)purposes_before)[3], sizeof purposes);
    purposes[3] = 4;
    uint8_t *rows = (uint8_t *)purposes + 0x40;
    strcpy((char *)purposes + 0x80 + 0x20, "sq000305f");
    memcpy(rows + 6, (uint16_t[]){1}, 2);                                   // purpose 100: task 1
    memcpy(rows + 0x30 + 0xa, (uint32_t[]){0x20}, 4);                       // purpose 103 starts sq000305f
    static uint64_t purposes_object[4];
    purposes_object[3] = (uintptr_t)purposes;
    // Table headers as quest_row reads them (u32 words): [3] rows, [4] first id, [8] row data, [9] row size.
    uint32_t *th = (uint32_t *)tasks;
    th[3] = 1, th[4] = 1, th[8] = 0x40, th[9] = 0x40;
    tasks[0x40 + 5] = 11;                                                   // task 1, slot 0: Condition 1, branch A
    memcpy(tasks + 0x40 + 6, (uint16_t[]){1}, 2);
    tasks[0x40 + 10] = 1;
    th = (uint32_t *)conds;
    th[3] = 1, th[4] = 1, th[8] = 0x40, th[9] = 12;
    memcpy(conds + 0x40 + 4, (uint32_t[]){0x4070e1b4}, 4);                 // TargetID: a condition's id hash
    th = (uint32_t *)list;
    th[3] = 2, th[4] = 500, th[8] = 0x40, th[9] = 16;
    memcpy(list + 0x40, (uint32_t[]){0x11111111}, 4);                      // condition 500: another hash
    memcpy(list + 0x50, (uint32_t[]){0x4070e1b4}, 4);                      // condition 501: a quest's state, row 43
    list[0x50 + 4] = 3;
    memcpy(list + 0x50 + 5, (uint16_t[]){43}, 2);
    th = (uint32_t *)quest_conds;
    th[3] = 1, th[4] = 43, th[8] = 0x40, th[9] = 40;
    memcpy(quest_conds + 0x40 + 4, (uint16_t[]){8}, 2);                    // quest 8
    tasks_object[3] = (uintptr_t)tasks, conds_object[3] = (uintptr_t)conds;
    list_object[3] = (uintptr_t)list, quest_conds_object[3] = (uintptr_t)quest_conds;
    slots[TAB_QST_PURPOSE] = (uintptr_t)purposes_object;
    slots[TAB_QST_TASK] = (uintptr_t)tasks_object;
    slots[TAB_QST_TASK_COND] = (uintptr_t)conds_object;
    slots[TAB_FLD_COND_LIST] = (uintptr_t)list_object;
    slots[TAB_FLD_COND_QUEST] = (uintptr_t)quest_conds_object;
    uint64_t *node = (uint64_t *)entry - 3;                                 // Quest_Setup's node for quest 7
    uint32_t *entry2 = (uint32_t *)&node2[3];
    node2[2] = entry2[0] = 8;
    entry2[2] = 103;
    entry[2] = 100;
    MpPose *peer = &view.peers[0].pose, before = *peer;
    for (int active = 1; active >= 0; active--) {
        node[0] = active ? (uintptr_t)node2 : 0;
        memset(&story, 0, sizeof story);
        held = 0, local_x = 0;
        peer->event_id = 0;
        peer->event[0] = 0;
        Tick(0, 0);
        peer->story = point;
        peer->pos[0] = 4.0f;
        peer->event_id = 16050;
        strcpy(peer->event, "sq000305f");
        int placed = placements;
        logged = NULL;
        Tick(0, 0);
        assert(placements == placed + active && !!story.with[0] == active && logged);
        mp_story_cancel_join();
    }
    node[0] = 0;
    slots[TAB_QST_PURPOSE] = purposes_before;
    slots[TAB_QST_TASK] = slots[TAB_QST_TASK_COND] = slots[TAB_FLD_COND_LIST] = slots[TAB_FLD_COND_QUEST] = 0;
    quest_manager = NULL;
    memset(&story, 0, sizeof story);
    *peer = before;
    Tick(0, 0);
}

// The party's story goes on while this player sits in a menu (run cont25: three members in a menu lesson while the
// leader went from point 1026 to 1027). Nothing is tried while the menu is open; the catch-up starts with the first
// tick in the field, also when the member who went on has left for another map.
// The catch-up never takes this game past the member it follows (run cont39: Bea's game, at point 1076, completed four
// purposes and played ev02078100, which sets 1082, while Ann's game was in the scenes of 1077 to 1081 and had the class
// lesson and the Bodom Grebels battle ahead). Here purpose 100 leads to 101, whose scene sq000106f sets `scene_sets`.
static void Check_Catch_Up_Bound(void) {
    uint32_t *entry = Quest_Setup();
    entry[2] = 100;
    memset(&story, 0, sizeof story);
    MpPose *peer = &view.peers[0].pose, before = *peer;
    held = 0, local_x = 0;
    peer->event_id = 0;
    peer->event[0] = 0;
    peer->map = 1;
    peer->story = point;
    clock_ns += 2 * CATCH_UP_NS;
    Tick(0, 0);                              // level with the member
    // The member is one point ahead; the scene sets the point after that: they have not played it.
    peer->story = point + 1;
    scene_sets = point + 2;
    quest_why = NULL;
    Tick(0, 0);
    assert(story.catch_at && quest_why && strstr(quest_why, "later story point"));
    // Once the member is past it (or at its point), the step goes on (here until the busy quest manager stops it).
    scene_sets = point + 1;
    clock_ns += CATCH_UP_NS;
    Tick(0, 0);
    assert(quest_why && strstr(quest_why, "busy"));
    // A scene no list names (0) bounds nothing.
    scene_sets = 0;
    quest_why = NULL;
    clock_ns += CATCH_UP_NS;
    Tick(0, 0);
    assert(quest_why && strstr(quest_why, "busy"));
    quest_manager = NULL;
    *peer = before;
    memset(&story, 0, sizeof story);
    Tick(0, 0);
}

static void Check_Catch_Up_After_Menu(void) {
    memset(&story, 0, sizeof story);
    MpPose *peer = &view.peers[0].pose, before = *peer;
    held = 0, local_x = 0;
    peer->event_id = 0;
    peer->event[0] = 0;
    peer->story = point;
    clock_ns += 2 * CATCH_UP_NS;
    Tick(0, 0);                              // level with the member
    assert(!story.catch_at);
    peer->story = point + 1;
    peer->map = 2;
    for (int k = 0; k < 50; k++, clock_ns += 100000000) {
        Tick(0, MP_POSE_PAUSED);
        assert(!story.catch_at && !taken);
    }
    Tick(0, 0);
    assert(story.catch_at);
    *peer = before;
    memset(&story, 0, sizeof story);
    Tick(0, 0);
}

// A watcher's game follows the party leader's quest steps (mp_sync.c quest_reach, `member`): in run cont64 it stayed at
// quest 133's supply crate, a step whose scene no purpose starts, while the party went on five story points. The walk
// ends before the member's purpose, at a scene that comes first, and at the quest's end only when the member is past the
// quest; a member behind, or in another quest without a later story, finishes nothing. At the same story point the
// catch-up runs for a watcher alone.
static void Check_Watcher_Catch_Up(void) {
    uint32_t *entry = Quest_Setup();
    uint64_t qm = (uintptr_t)quest_manager, data = (uintptr_t)game_data, obj;
    memcpy(&obj, game_data + 0x23a000 + 0x1480 + 8 * TAB_QST_PURPOSE, 8);
    uint8_t *rows = (uint8_t *)(uintptr_t)((uint64_t *)(uintptr_t)obj)[3] + 0x40;
    uint32_t path[QUEST_STEPS_MAX];
    int steps = 0;
    entry[2] = 100;
    assert(quest_reach(qm, data, NULL, (uint32_t[]){101, 101}, 0, path, &steps) && steps == 1 && path[0] == 100);
    assert(quest_reach(qm, data, NULL, (uint32_t[]){102, 102}, 0, path, &steps) && steps == 2 && path[1] == 101);
    assert(!quest_reach(qm, data, NULL, (uint32_t[]){200, 200}, 0, path, &steps));
    entry[2] = 101;
    assert(!quest_reach(qm, data, NULL, (uint32_t[]){100, 100}, 1, path, &steps));
    entry[2] = 100;
    memcpy(rows + 8, (uint16_t[]){0}, 2);                                   // purpose 100 now ends the quest
    assert(quest_reach(qm, data, NULL, (uint32_t[]){200, 200}, 1, path, &steps) && steps == 1 && path[0] == 100);
    assert(!quest_reach(qm, data, NULL, (uint32_t[]){200, 200}, 0, path, &steps));
    memcpy(rows + 8, (uint16_t[]){101}, 2);

    MpPose *peer = &view.peers[0].pose, before = *peer;
    for (int watch = 0; watch <= 1; watch++) {
        memset(&story, 0, sizeof story);
        spectating = watch;
        held = 0, local_x = 0;
        peer->event_id = 0;
        peer->event[0] = 0;
        peer->map = 1;
        peer->story = point;
        peer->purpose[0] = peer->purpose[1] = 101;
        clock_ns += 2 * CATCH_UP_NS;
        Tick(0, 0);
        quest_why = NULL;
        clock_ns += 2 * CATCH_UP_NS;
        Tick(0, 0);
        assert(story.purpose[1] == 100);
        assert(watch ? story.catch_at && quest_why && strstr(quest_why, "busy") : !story.catch_at);
        if (!watch) {   // a member who plays follows the leader's steps once STEPS_GRACE_NS has passed
            assert(story.steps_at);
            clock_ns += STEPS_GRACE_NS;
            quest_why = NULL;
            Tick(0, 0);
            assert(story.catch_at && quest_why && strstr(quest_why, "busy"));
            peer->purpose[0] = peer->purpose[1] = 100;   // level again: the grace starts over
            clock_ns += 2 * CATCH_UP_NS;
            Tick(0, 0);
            assert(!story.steps_at);
        }
    }
    spectating = 0;
    quest_manager = NULL;
    *peer = before;
    memset(&story, 0, sizeof story);
    Tick(0, 0);
}

// The party's finished quests (mp_sync.c quests_read, quests_follow): this game tells the party the quests it has
// finished (state 2 at the quest's FlagPrt among the 2-bit game flags), and a member's game finishes a quest the
// leader's game has finished and it still has active, never a main-story one (the catch-up's). Quest 7 (main story,
// FlagPrt 4) and quest 8 (category 1, FlagPrt 5) are active; quest 8 is at purpose 101, which starts sq000106f. The
// manager is busy, so an attempt stops there and says so.
static void Check_Quest_Sync(void) {
    uint32_t *entry = Quest_Setup();
    static uint8_t list[0x40 + 2 * 0x20];
    static uint64_t list_object[4], node2[8];
    uint64_t *slots = (uint64_t *)(game_data + 0x23a000 + 0x1480), *node = (uint64_t *)entry - 3;
    uint64_t list_before = slots[TAB_QST_LIST];
    memcpy(list + 0xc, (uint32_t[]){2, 7}, 8);                                // rows 7 and 8
    memcpy(list + 0x20, (uint32_t[]){0x40, 0x20}, 8);                         // row data, row size
    list[0x40 + 6] = 0, list[0x60 + 6] = 1;                                   // QuestCategory
    memcpy(list + 0x40 + QST_LIST_FLAG, (uint16_t[]){4}, 2);
    memcpy(list + 0x60 + QST_LIST_FLAG, (uint16_t[]){5}, 2);
    list_object[3] = (uintptr_t)list;
    slots[TAB_QST_LIST] = (uintptr_t)list_object;
    uint32_t *entry2 = (uint32_t *)&node2[3];
    node2[2] = entry2[0] = 8, entry2[2] = 101;
    node[0] = (uintptr_t)node2;
    entry[2] = 100;
    uint32_t *states = (uint32_t *)(game_data + FLAGS_2BIT);
    static const struct { uint32_t states; uint8_t leader_done; int given, tried; } cases[] = {
        {1u << 8 | 1u << 10, 0, 0, 0},          // the leader's quests not heard yet
        {1u << 8 | 1u << 10, 1u << 7, 1, 1},    // the leader finished quest 8, active here: it is finished here
        {1u << 8 | 1u << 10, 1u << 6, 1, 0},    // the leader finished quest 7 only: the story's, not this
        {1u << 8 | 2u << 10, 1u << 7, 1, 0},    // finished here as well
    };
    for (unsigned k = 0; k < sizeof cases / sizeof *cases; k++) {
        memset(&story, 0, sizeof story);
        states[0] = cases[k].states;
        quests_of_leader = (MpQuests){.n = 8, .done = {cases[k].leader_done}};
        quests_of_leader_given = cases[k].given;
        int told = quests_told_n;
        quest_why = NULL;
        clock_ns += 2 * QUESTS_NS;
        Tick(0, 0);
        assert(quests_told_n == told + 1 && quests_told.n == 8);
        assert(mp_quest_done(&quests_told, 8) == (cases[k].states >> 10 == 2) && !mp_quest_done(&quests_told, 7));
        assert(cases[k].tried ? quest_why && strstr(quest_why, "busy") : !quest_why);
        assert(!jumps && !story.back_at);   // nothing was finished: nothing to go back from
    }
    // A side quest's purpose is finished as the leader's game finished it whatever its task (QUEST_PARTY): a task on
    // the player's own items (QST_Task type 7, Collect) is tried as the others are (quest 125's hand-in in run cont139,
    // quest 120's card in run cont140). A task of a type not known here (12 and up) is left to the player: no attempt,
    // and the quest is not one left to follow.
    {
        static uint8_t tasks[0x40 + 0x40];
        static uint64_t tasks_object[4];
        uint64_t purposes_obj = slots[TAB_QST_PURPOSE], tasks_before = slots[TAB_QST_TASK];
        uint8_t *prows = (uint8_t *)(uintptr_t)((uint64_t *)(uintptr_t)purposes_obj)[3] + 0x40;
        uint32_t *th = (uint32_t *)tasks;
        th[3] = 1, th[4] = 1, th[8] = 0x40, th[9] = 0x40;
        tasks[0x40 + 5] = 7;                                                  // task 1, slot 0: Collect 1, branch A
        memcpy(tasks + 0x40 + 6, (uint16_t[]){1}, 2);
        tasks[0x40 + 10] = 1;
        tasks_object[3] = (uintptr_t)tasks;
        slots[TAB_QST_TASK] = (uintptr_t)tasks_object;
        memcpy(prows + 0x10 + 6, (uint16_t[]){1}, 2);                         // purpose 101: task 1
        for (int unknown = 0; unknown < 2; unknown++) {
            tasks[0x40 + 5] = unknown ? 12 : 7;
            memset(&story, 0, sizeof story);
            states[0] = 1u << 8 | 1u << 10;
            quests_of_leader = (MpQuests){.n = 8, .done = {1u << 7}};
            quests_of_leader_given = 1;
            quest_why = NULL, logged = NULL;
            clock_ns += 2 * QUESTS_NS;
            Tick(0, 0);
            if (unknown) assert(!quest_why && logged && strstr(logged, "left to this player") && !story.back_at);
            else assert(quest_why && strstr(quest_why, "busy") && !(logged && strstr(logged, "left to this player")));
        }
        memcpy(prows + 0x10 + 6, (uint16_t[]){0}, 2);
        slots[TAB_QST_TASK] = tasks_before;
    }
    // A followed quest's scene took this game to map 1 from map 4 (as the scenes of quests 120 and 121 took the
    // members' games from map 19 to 18 in run cont71). While a quest is left to follow it stays; once none is,
    // and BACK_IDLE_NS has passed, it goes back by Skip Travel. Back on that map near the place, it stays.
    MpPose *leader_pose = &view.peers[0].pose, leader_before = *leader_pose;
    for (int far = 2; far >= 0; far--) {   // 2: the leader stands on map 4, 900 m on: the jump goes to the leader
        memset(&story, 0, sizeof story);
        leader_pose->map = far == 2 ? 4 : 1, leader_pose->pos[0] = 900.0f, leader_pose->event_id = 0;
        story.back_at = 1, story.back_map = far ? 4 : 1;
        story.back_pos[0] = far ? 0.0f : 10.0f;
        states[0] = 1u << 8 | 1u << 10;
        quests_of_leader = (MpQuests){.n = 8, .done = {1u << 7}};   // quest 8 is left: the busy attempt keeps it waiting
        quests_of_leader_given = 1;
        for (int t = 0; t < 4; t++) clock_ns += 2 * QUESTS_NS, Tick(0, 0);
        assert(!jumps && story.back_at && !story.back_idle);
        states[0] = 1u << 8 | 2u << 10;                              // quest 8 finished here: none is left
        clock_ns += 2 * QUESTS_NS;
        Tick(0, 0);
        assert(!jumps && story.back_idle);
        if (far) {   // a lesson comes up (+0x38 the lesson, +0x40 its id): the travel waits until it is over
            static uint8_t manager[0x80], lesson[0x80];
            memcpy(manager + 0x38, (uint64_t[]){(uintptr_t)lesson}, 8);
            manager[0x40] = 19;
            tutorial_manager = manager;
            for (int t = 0; t < 4; t++) clock_ns += BACK_IDLE_NS, Tick(0, 0);
            assert(!jumps && !story.back_idle);
            tutorial_manager = NULL;
            clock_ns += 2 * QUESTS_NS;
            Tick(0, 0);
            assert(!jumps && story.back_idle);
        }
        clock_ns += BACK_IDLE_NS;
        Tick(0, 0);
        assert(far ? jumps == 1 && jumped_map == 4 && jumped_x == (far == 2 ? 900.0f : 0.0f) : !jumps);
        assert(!story.back_at && !story.back_idle);
        jumps = 0;
    }
    *leader_pose = leader_before;
    quests_of_leader_given = 0;
    states[0] = 0;
    node[0] = 0;
    slots[TAB_QST_LIST] = list_before;
    quest_manager = NULL;
    memset(&story, 0, sizeof story);
    Tick(0, 0);
}

// Story 1073, the boulders of gev_gmk_coop_ma01a_0170 (run cont36): the event gimmick stands on a point, has no
// trigger area, and no party game started it while its players stood at its spot for twelve minutes. A party game
// asks the gimmick to start it once its leader has stood at the spot for a second; a member's game near is brought
// there and its own gimmick starts the same event; a game that played it already stays; outside a party, and for a
// gimmick the game starts itself (an area, an access point), nothing is asked.
static void Gimmick_Wait(void) {   // the event goes on standby afresh (the leader came within 15 m of the gimmick)
    players_n = 0;
    Tick(0, 0);
    players_n = 1;
    players[0].standby = 1;
    players[0].started = 0;
    memset(gimmick_requests_block, 0, sizeof gimmick_requests_block);
    gimmick_starts = 0;
}

static void Check_Gimmick_Events(void) {
    // GMK_Event as quest_row reads it: +0xc rows, +0x10 first id, +0x20 row data, +0x24 row size, +0x28 strings.
    static uint8_t table[0x100], location[0x10];
    static uint64_t table_object[4];
    static float spot[3] = {5.0f, 0.0f, 0.0f};
    memcpy(table + 0xc, (uint32_t[]){2, 152}, 8);
    memcpy(table + 0x20, (uint32_t[]){0x40, 0x18, 0xa0}, 12);
    strcpy((char *)table + 0xa0 + 1, "gev_other");
    strcpy((char *)table + 0xa0 + 0x10, "gev_gmk_coop_ma01a_0170");
    memcpy(table + 0x40, (uint32_t[]){0x12345678}, 4);
    memcpy(table + 0x40 + 0xa, (uint32_t[]){1}, 4);
    memcpy(table + 0x58, (uint32_t[]){0x966596e4}, 4);                      // row 153: the gimmick's id
    memcpy(table + 0x58 + 0xa, (uint32_t[]){0x10}, 4);
    table_object[3] = (uintptr_t)table;
    memcpy(game_data + 0x23a000 + 0x1480 + 8 * TAB_GMK_EVENT, (uint64_t[]){(uintptr_t)table_object}, 8);
    // The gimmick: its class, the way to its manager (main+0x4a9580, +0x688), its place and its row.
    memcpy(gimmick, (uint64_t[]){gimmick_vtable + 16, (uintptr_t)gimmick_chain, (uintptr_t)spot, (uintptr_t)location}, 32);
    gimmick_chain[1] = (uintptr_t)&gimmick_chain[2];
    gimmick_chain[4] = (uintptr_t)gimmick_manager;
    memcpy(gimmick_manager + 0x688, (uint64_t[]){(uintptr_t)gimmick_requests_block}, 8);
    memcpy(gimmick + 0x1a2, (uint16_t[]){153}, 2);
    location[8] = 1;                                                         // a point
    gimmick_test = 1;

    MpPose *peer = &view.peers[0].pose, before = *peer;
    memset(&story, 0, sizeof story);
    peer->event_id = 0;
    peer->event[0] = 0;
    peer->story = point;
    peer->pos[0] = 60.0f;
    strcpy(players[0].name, "gev_gmk_coop_ma01a_0170");
    players[0].kind = 3;
    held = 0;
    Gimmick_Wait();
    local_x = 20.0f;   // in its 15 m ring, not at the spot
    for (int k = 0; k < 5; k++, clock_ns += 1000000000) Tick(0, 0);
    assert(!gimmick_starts);
    // Walking past the spot asks nothing; standing still there for the dwell does.
    for (int k = 0; k < 8; k++, clock_ns += 500000000) {
        local_x = 8.0f - 1.5f * (float)k;
        Tick(0, 0);
    }
    assert(!gimmick_starts);
    local_x = 5.3f;
    Tick(0, 0);
    clock_ns += (MP_GIMMICK_DWELL_MS - 100) * 1000000ull;
    Tick(0, 0);
    assert(!gimmick_starts);
    clock_ns += 200000000;
    logged = NULL;
    Tick(0, 0);
    assert(gimmick_starts == 1 && logged && strstr(logged, "started by"));
    for (int k = 0; k < 4; k++, clock_ns += 1000000000) Tick(0, 0);
    assert(gimmick_starts == 1);   // asked once while the leader stays
    // The request still waits in the manager after six seconds: why is said once.
    clock_ns += GIMMICK_STUCK_NS;
    logged = NULL;
    Tick(0, 0);
    assert(logged && strstr(logged, "starts nothing"));
    logged = NULL;
    Tick(0, 0);
    assert(!logged && gimmick_starts == 1);
    // The leader walks off and comes back: asked again.
    local_x = 20.0f;
    Tick(0, 0);
    local_x = 5.0f;
    memset(gimmick_requests_block, 0, sizeof gimmick_requests_block);
    Tick(0, 0);
    clock_ns += (MP_GIMMICK_DWELL_MS + 100) * 1000000ull;
    Tick(0, 0);
    assert(gimmick_starts == 2);
    // The event plays, then is over: the field is not free meanwhile.
    players[0].standby = 0;
    players[0].started = 1;
    for (int k = 0; k < 3; k++, clock_ns += 1000000000) Tick(17571, 0);
    assert(gimmick_starts == 2);

    // This game played it before: its gimmick's condition no longer holds, and nothing is asked.
    gimmick_holds = 0;
    Gimmick_Wait();
    local_x = 5.0f;
    logged = NULL;
    for (int k = 0; k < 8; k++, clock_ns += 600000000) Tick(0, 0);
    assert(!gimmick_starts && logged && strstr(logged, "does not hold"));
    gimmick_holds = 1;
    // A gimmick with a trigger area, or one the player presses A at, is the game's own to start.
    for (int kind = 0; kind < 2; kind++) {
        location[8] = kind ? 1 : 3;
        table[0x58 + 8] = (uint8_t)kind;
        Gimmick_Wait();
        for (int k = 0; k < 4; k++, clock_ns += 600000000) Tick(0, 0);
        assert(!gimmick_starts);
    }
    location[8] = 1;
    table[0x58 + 8] = 0;
    // The game asked its manager already and the request starts nothing: not asked again, and why is said once.
    Gimmick_Wait();
    gimmick_requests_block[0xab0] = 1;
    local_x = 5.0f;
    int busy = 0, stuck = 0;
    for (int k = 0; k < 16; k++, clock_ns += 500000000) {
        logged = NULL;
        Tick(0, 0);
        busy += logged && strstr(logged, "holds a request already") != NULL;
        stuck += logged && strstr(logged, "starts nothing") != NULL;
    }
    assert(!gimmick_starts && busy == 1 && stuck == 1);
    // Outside a party nothing is asked: the solo player's gimmicks are their game's own.
    strcpy(view.party.m[1].name, "Other");
    Gimmick_Wait();
    for (int k = 0; k < 4; k++, clock_ns += 600000000) Tick(0, 0);
    assert(!gimmick_starts);
    strcpy(view.party.m[1].name, "Local");

    // The member plays it at the spot: this game, 25 m off at the same story point, is brought there, and its own
    // gimmick starts the same event 0.2 s later; then it takes the member's presses.
    memset(&story, 0, sizeof story);
    Gimmick_Wait();
    local_x = 30.0f;
    peer->event_id = 17571;
    strcpy(peer->event, "gev_gmk_coop_ma01a_0170");
    peer->pos[0] = 5.0f;
    int placed = placements;
    logged = NULL;
    Tick(0, 0);
    assert(placements == placed + 1 && mp_name_eq(story.with, "Starter") && logged && strstr(logged, "started by") &&
           !gimmick_starts);
    local_x = 5.0f;   // where mp_entity_place put the leader
    Tick(0, 0);
    clock_ns += 250000000;
    Tick(0, 0);
    assert(gimmick_starts == 1 && mp_name_eq(story.with, "Starter"));
    clock_ns += 4900000000ull;   // the event still loads: the join holds past its own five seconds
    Tick(0, 0);
    assert(mp_name_eq(story.with, "Starter"));
    players[0].standby = 0;
    players[0].started = 1;
    Tick(17571, 0);
    assert(taken && mp_name_eq(story.with, "Starter"));

    // Another game played it before: it stays where it is.
    memset(&story, 0, sizeof story);
    gimmick_holds = 0;
    peer->event_id = 0;
    Gimmick_Wait();
    peer->event_id = 17571;
    local_x = 30.0f;
    placed = placements;
    logged = NULL;
    Tick(0, 0);
    assert(placements == placed && !story.with[0] && logged && strstr(logged, "does not wait"));
    gimmick_holds = 1;

    players_n = 0;
    gimmick_test = 0;
    *peer = before;
    memset(&story, 0, sizeof story);
    Tick(0, 0);
}

// One A press: down for a tick, then up.
static void Press_A(unsigned flags) {
    held = 1u << B_A;
    Tick(0, flags);
    held = 0;
    Tick(0, flags);
}

// Story 1076, quest 121 purpose 729 (run cont38): A at the ether channel did nothing on Ann's game for fifteen
// minutes. A press the game keeps from the access points is logged with the request its gimmick event manager holds;
// a request held 8 s in a free field is let go at the next press, which then reaches the access point.
static void Check_Access_Gate(void) {
    memcpy(gimmick_manager + 0x688, (uint64_t[]){(uintptr_t)gimmick_requests_block}, 8);
    gimmick_test = 1;
    memset(&story, 0, sizeof story);
    memset(gimmick_requests_block, 0, sizeof gimmick_requests_block);
    players_n = 1;
    players[0].standby = 1;
    players[0].started = 0;
    players[0].kind = 3;
    strcpy(players[0].name, "sq000204f");
    local_x = 50.0f;
    // No request: a press is the access point's, and nothing is said.
    logged = NULL;
    Press_A(0);
    assert(!logged);
    // The manager holds sq000204f, asked of the event system, and the event is on standby.
    gimmick_requests_block[0xab0] = 1;
    gimmick_requests_block[0xac0] = 1;
    strcpy((char *)gimmick_requests_block + 0xa00, "sq000204f");
    memcpy(gimmick_requests_block + 0xa80, (uint32_t[]){9}, 4);
    Tick(0, 0);
    logged = NULL;
    held = 1u << B_A;
    Tick(0, 0);
    assert(logged && strstr(logged, "no access point gets it") && gimmick_requests_block[0xab0]);
    held = 0;
    Tick(0, 0);
    // Through a battle the request is the game's own wait, and stays however long the battle lasts.
    for (int k = 0; k < 20; k++, clock_ns += 1000000000) Tick(0, MP_POSE_BATTLE);
    Press_A(MP_POSE_BATTLE);
    assert(gimmick_requests_block[0xab0]);
    // Back in the field: kept for 8 s, then let go at the next press as the game's listener lets one go.
    for (int k = 0; k < 7; k++, clock_ns += 1000000000) Tick(0, 0);
    Press_A(0);
    assert(gimmick_requests_block[0xab0] && gimmick_requests_block[0xac0]);
    clock_ns += 2000000000;
    Tick(0, 0);
    logged = NULL;
    state_hold_on = 1;
    held = 1u << B_A;
    Tick(0, 0);
    assert(!gimmick_requests_block[0xab0] && !gimmick_requests_block[0xac0] && logged && strstr(logged, "is let go"));
    held = 0;
    Tick(0, 0);
    assert(state_hold_object == (uintptr_t)gimmick_requests_block + 0xac8 && !state_hold_on);
    // An event that loads meanwhile is no stale request: kept.
    gimmick_requests_block[0xab0] = 1;
    players[0].standby = 0;
    for (int k = 0; k < 12; k++, clock_ns += 1000000000) Tick(0, 0);
    Press_A(0);
    assert(gimmick_requests_block[0xab0]);
    // Outside a party the game's gate is its own.
    players[0].standby = 1;
    strcpy(view.party.m[1].name, "Other");
    for (int k = 0; k < 12; k++, clock_ns += 1000000000) Tick(0, 0);
    Press_A(0);
    assert(gimmick_requests_block[0xab0]);
    strcpy(view.party.m[1].name, "Local");

    players_n = 0;
    gimmick_test = 0;
    memset(gimmick_requests_block, 0, sizeof gimmick_requests_block);
    memset(&story, 0, sizeof story);
    Tick(0, 0);
}

static void Check_Story_Hero(void) {
    static uint64_t data[(PC_PARTY_CNT + 8) / 8];
    build_data = (uintptr_t)data;
    uint16_t *ids = (uint16_t *)(uintptr_t)(build_data + PC_PARTY_IDS);
    *(uint64_t *)(uintptr_t)(build_data + PC_PARTY_CNT) = 2;
    ids[0] = 1;
    ids[1] = hero_seen = 29;   // the holder's Hero, last written here by mp_builds_share
    own_hero = 16;
    hero_swapped = 1;
    mp_game_save(1);
    assert(ids[1] == 16);
    mp_game_save(0);
    assert(ids[1] == 29);
    ids[1] = 21;
    mp_game_save(1);
    assert(ids[1] == 21 && !hero_swapped);
    mp_game_save(0);
    assert(ids[1] == 21);
}

int main(void) {
    Check_Scenes();
    Check_Flags();
    Check_Field_Join();
    Check_Spectator_Join();
    Check_Late_Skips();
    Check_Skip_Ends(0);
    Check_Skip_Ends(1);
    Check_Talks();
    Check_Standby_Event_Name();
    Check_Quest_Steps();
    Check_Quest_Through_Waited_Quest();
    Check_Catch_Up_Bound();
    Check_Catch_Up_After_Menu();
    Check_Watcher_Catch_Up();
    Check_Quest_Sync();
    Check_Gimmick_Events();
    Check_Access_Gate();
    Check_Story_Hero();
    puts("story sync checks passed");
    return 0;
}
