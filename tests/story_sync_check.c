// Exercise native story input and autosaves while a party is active.
#include <assert.h>
#include "mp_sync.c"

int mp_on, mp_mode_fr, mp_party_fight;
static uint64_t clock_ns = 1, held, guest_held;
static uint32_t event_id, point = 1001, theater_type = 97;
static uint8_t theater_registered, theater_playing;
static float local_x;
static uint8_t page[0x1000], game_data[FLAGS_END];
static const char *logged;   // the last log line's format
static uint32_t local_set;
static MpView view;
static int taken, placements;

void *rt_patch_page(void) { return page; }
uint64_t plat_now_ns(void) { return ++clock_ns; }
const char *mp_client_name(void) { return "Local"; }
const char *cfg_get(const char *name) { return NULL; }
uint64_t input_held(void) { return held; }
uint64_t input_guest_held(void) { return guest_held; }
void plat_mutex_lock(PlatMutex *lock) {}
void plat_mutex_unlock(PlatMutex *lock) {}
void rt_log(const char *format, ...) { logged = format; }
uint32_t world_event(void) { return event_id; }
uint64_t world_rd64(uint64_t at) {
    if (at == MOD_MAIN_BASE + 0x1b64a90) return (uintptr_t)&theater_registered;
    if (at == MOD_MAIN_BASE + 0x1b64a98) return (uintptr_t)&theater_type;
    assert(0);
    return 0;
}
uint64_t mp_game_system(uint64_t g, uint64_t slot) { return slot == SYS_DATA ? (uintptr_t)game_data : slot == 0x1b517e8; }
uint32_t mp_body_of(uint64_t g, int slot) { return 1; }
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
    assert(function == MOD_MAIN_BASE + FN_EVENTS);
    return 0;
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
    assert(presses >= 5 && releases >= presses && longest < SKIP_PULSE_NS);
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

static void Check_Story_Hero(void) {
    static uint64_t data[(PC_PARTY_CNT + 8) / 8];
    build_data = (uintptr_t)data;
    uint16_t *ids = (uint16_t *)(uintptr_t)(build_data + PC_PARTY_IDS);
    *(uint64_t *)(uintptr_t)(build_data + PC_PARTY_CNT) = 2;
    ids[0] = 1;
    ids[1] = mirrored_hero = 29;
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
    Check_Story_Hero();
    puts("story sync checks passed");
    return 0;
}
