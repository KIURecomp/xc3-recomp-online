// Network threads exchange queued game updates with the relay. The game and menus read a snapshot under lock.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "input_map.h"
#include "mp.h"

enum { MESSAGE_LIMIT = 4096, RETRY_MS = 5000, SEND_TIMEOUT_MS = 5000, RECV_TIMEOUT_MS = 15000, QUEUED_KEYFRAME = -1, QUEUED_ACTION = -2 };
#define POSE_IDLE_NS 250000000ull   // throttle unchanged idle field poses to 4 Hz over LAN/WAN
#define STATE_NS     5000000000ull
#define HELLO_NS     10000000000ull

static PlatMutex lock = PLAT_MUTEX_INIT;
static PlatCond wake = PLAT_COND_INIT;
static MpView view;
static MpClock relay_clock;
static struct { char name[MP_NAME]; MpPendingMotion motion; } pending_peer[MP_SEEN];
static uint64_t note_ns;
static int answer_pending;
typedef struct Message {
    struct Message *next;
    int type;
    size_t size;
    uint8_t data[];
} Message;
typedef struct { Message *first, *last; int count; } MessageQueue;
static MessageQueue outgoing, items, encounters, loot, tutorials;
static int encounter_head, tutorial_pending;
// The lesson reports party members sent while this game was in the party: one entry for each different report of
// a lesson step, with how often it came (count) and how many of those the local lesson has heard in its current
// run (fed). The `tutorials` queue serves a fight the members share and is emptied when that fight or the map
// ends; these stay, so a member who reaches the step later, in its own copy of the encounter, still gets them.
// The oldest entry gives way to a new one. No lesson asks for more than a few equal reports, so the count stops
// at TUTORIAL_REPEATS and a long fight's auto-attacks do not replay by the hundred.
enum { TUTORIAL_KEPT = 256, TUTORIAL_REPEATS = 64 };
static struct { MpTutorialAction action; uint8_t count, fed; } kept[TUTORIAL_KEPT];
static int kept_n, kept_next, tutorial_kept;
// How far each party member's battle lessons came (MP_TUTORIAL_STEP): one entry per member and lesson, with the
// furthest step reported. Kept like the reports above, for a member who reaches the lesson later.
enum { TUTORIAL_PASSED = 64 };
static MpTutorialStep passed[TUTORIAL_PASSED];
static int passed_n, passed_next, tutorial_passed;
// The finished quests each party member last sent (MP_QUESTS), and this game's own as last sent.
static MpQuests quests_of[MP_PLAYERS], quests_sent;
static int quests_of_n;
static uint64_t quests_sent_ns;
// The Info each party member last sent (MP_INFO), and this game's own as last sent, with the party's members then.
static MpInfo info_of[MP_PLAYERS], info_sent;
static int info_of_n;
static uint64_t info_sent_ns;
static char info_sent_to[MP_PLAYERS][MP_NAME];
static uint32_t action_version;
static int dead, rejected, link_atomic;
static int want_online, hosting_local, thread_started, req_gen;
static uint32_t conn_gen;
static PlatSock active_sock = PLAT_SOCK_NONE;
enum { UDP_PROBES = 16 };
static struct {
    PlatSock socket;
    uint8_t cookie[MP_UDP_COOKIE];
    int offered, closed, lossy;
    uint32_t probe, ack, sent, received, prior_sent, prior_received, prior_relay_sent, prior_relay_received;
    struct { uint64_t at; uint32_t serial, sent; } probes[UDP_PROBES];
    uint64_t ack_at, retry_at, activity_at, measured_at, rtt, variation;
} udp;
#define UDP_PROBE_NS 250000000ull
#define UDP_TIMEOUT_NS (4 * UDP_PROBE_NS)
static MpPose pose, queued_pose;
static int pose_staged;
static uint64_t pose_at, state_at;
static int pose_new, pose_dirty, pose_force, pose_motion_sends, mode, has = 0x7f, cur = -1, busy, state_new = 1;
static uint16_t game_ver = MP_GAME_VERSION;
static uint32_t aoc_mask;
static uint8_t builds[MP_BUILDS][MP_BUILD_HDR + MP_BUILD_DATA], builds_new, builds_sent;   // latest (slot, chr_id, rec+craft)
static uint8_t theirs[MP_BUILDS][MP_BUILD_DATA], theirs_chr[MP_BUILDS], theirs_new, theirs_have;
static char host[128], name[MP_NAME], pass[MP_NAME];
static uint16_t port;

static void note(const char *why, size_t n) {
    note_ns = plat_now_ns();
    if (!why || !n) {
        view.note[0] = 0;
        return;
    }
    snprintf(view.note, sizeof view.note, "%.*s", (int)(n < sizeof view.note ? n : sizeof view.note - 1), why);
}

static void push(MessageQueue *q, int type, const void *data, size_t size) {
    Message *m = q->count < MESSAGE_LIMIT ? malloc(sizeof *m + size) : NULL;
    if (!m) {   // the session starts over: the relay sends its state again
        rt_log("mp: reconnecting: %s", q->count == MESSAGE_LIMIT ? "too many pending multiplayer messages" : "out of memory");
        dead = 1;
        if (active_sock != PLAT_SOCK_NONE) plat_tcp_shutdown(active_sock);
        plat_cond_signal(&wake);
        return;
    }
    m->next = NULL, m->type = type, m->size = size;
    if (size) memcpy(m->data, data, size);
    if (q->last) q->last->next = m;
    else q->first = m;
    q->last = m;
    q->count++;
    if (q == &encounters && q->first == m) __atomic_store_n(&encounter_head, type, __ATOMIC_RELEASE);
    if (q == &tutorials) __atomic_store_n(&tutorial_pending, 1, __ATOMIC_RELEASE);
}

static Message *pop(MessageQueue *q) {
    Message *m = q->first;
    if (m) {
        q->first = m->next;
        if (!q->first) q->last = NULL;
        q->count--;
        if (q == &encounters) __atomic_store_n(&encounter_head, q->first ? q->first->type : 0, __ATOMIC_RELEASE);
        if (q == &tutorials && !q->first) __atomic_store_n(&tutorial_pending, 0, __ATOMIC_RELEASE);
    }
    return m;
}

static void clear_queue(MessageQueue *q) {
    while (q->first) free(pop(q));
}

static void clear_kept(void) {
    kept_n = kept_next = 0;
    __atomic_store_n(&tutorial_kept, 0, __ATOMIC_RELEASE);
    passed_n = passed_next = 0;
    __atomic_store_n(&tutorial_passed, 0, __ATOMIC_RELEASE);
}

// A member's lesson only goes forward: a lower step is the same lesson started over after a lost fight, and the
// steps it had passed stay passed. The oldest entry gives way to a new one.
static void keep_step(const MpTutorialStep *step) {
    int i = 0;
    while (i < passed_n && (passed[i].tutorial != step->tutorial || !mp_name_eq(passed[i].from, step->from))) i++;
    if (i == passed_n) {
        i = passed_next;
        passed_next = (passed_next + 1) % TUTORIAL_PASSED;
        if (passed_n < TUTORIAL_PASSED) passed_n++;
        passed[i] = *step;
    }
    else if (step->step > passed[i].step) passed[i].step = step->step;
    __atomic_store_n(&tutorial_passed, 1, __ATOMIC_RELEASE);
}

// The same report of the same lesson step from the same member. The enemy counts by type: a member who fights
// later has its own copy of the encounter, and the map, ordinal and home of the sender's copy say nothing about it.
static int kept_same(const MpTutorialAction *a, const MpTutorialAction *b) {
    return a->tutorial == b->tutorial && a->step == b->step && a->type == b->type && a->slot == b->slot && a->enemy == b->enemy &&
           !memcmp(a->payload, b->payload, sizeof a->payload) && mp_name_eq(a->from, b->from);
}

static int kept_find(const MpTutorialAction *action) {
    for (int i = 0; i < kept_n; i++)
        if (kept_same(&kept[i].action, action)) return i;
    return -1;
}

static void keep_report(const MpTutorialAction *action) {
    int i = kept_find(action);
    if (i < 0) {
        i = kept_next;
        kept_next = (kept_next + 1) % TUTORIAL_KEPT;
        if (kept_n < TUTORIAL_KEPT) kept_n++;
        kept[i].action = *action;
        kept[i].count = kept[i].fed = 0;
    }
    if (kept[i].count < TUTORIAL_REPEATS) kept[i].count++;
    __atomic_store_n(&tutorial_kept, 1, __ATOMIC_RELEASE);
}

static int take_next(MessageQueue *q, void *out) {
    plat_mutex_lock(&lock);
    Message *m = pop(q);
    plat_mutex_unlock(&lock);
    if (!m) return 0;
    int type = m->type;
    memcpy(out, m->data, m->size);
    free(m);
    return type;
}

static void discard_other_maps(uint32_t map) {
    for (int i = view.peers_n - 1; i >= 0; i--) {
        if (view.peers[i].pose.map != map && mp_party_find(&view.party, view.peers[i].name) < 0)
            view.peers[i] = view.peers[--view.peers_n];
    }
}

static MpPendingMotion *pending_motion(const char *who, int create) {
    int available = -1;
    for (int i = 0; i < MP_SEEN; i++) {
        if (pending_peer[i].motion.size && mp_name_eq(pending_peer[i].name, who)) return &pending_peer[i].motion;
        if (!pending_peer[i].motion.size) available = i;
    }
    if (!create || available < 0) return NULL;
    snprintf(pending_peer[available].name, MP_NAME, "%s", who);
    return &pending_peer[available].motion;
}

static void peer_motion(MpIn *in, uint64_t now) {
    char who[MP_NAME];
    mp_get_str(in, who);
    if (in->bad || !who[0]) return;
    udp.activity_at = now;
    MpIn original = *in;
    MpPeer *peer = NULL;
    for (int i = 0; i < view.peers_n; i++) {
        if (mp_name_eq(view.peers[i].name, who)) {
            peer = &view.peers[i];
            break;
        }
    }
    if (peer && mp_motion_get(&peer->pose, in)) {
        peer->ns = now;
        peer->sample_ns = mp_clock_capture(&relay_clock, &peer->pose, peer->pose.sample_ms, now);
    }
    else {
        MpPendingMotion *pending = pending_motion(who, 1);
        if (pending) mp_motion_defer(pending, peer ? &peer->pose : NULL, original, now);
    }
}

static void peer_seen(const char *who, MpPose *p, uint64_t now) {
    if (p->map && p->map != pose.map && mp_party_find(&view.party, who) < 0) return;
    int i = 0, stale = -1;
    while (i < view.peers_n && !mp_name_eq(view.peers[i].name, who)) {
        if (stale < 0 && now > view.peers[i].ns && now - view.peers[i].ns >= MP_PEER_NS) stale = i;
        i++;
    }
    uint64_t event_at = now;
    if (i < view.peers_n) {
        const MpPose *last = &view.peers[i].pose;
        if (last->event_id == p->event_id) event_at = view.peers[i].event_at;
        if (last->event_id && last->event_id != p->event_id && !last->event_follower &&
            (last->event_held & (1u << B_X)) && mp_party_find(&view.party, who) >= 0) {
            memmove(view.skipped + 1, view.skipped, sizeof view.skipped - sizeof *view.skipped);
            view.skipped[0] = (MpStorySkip){.map = last->map, .event = last->event_id, .started = view.peers[i].event_at, .ns = now};
            snprintf(view.skipped[0].name, MP_NAME, "%s", who);
        }
    }
    if ((p->flags & MP_POSE_BATTLE) || (i < view.peers_n && (view.peers[i].pose.flags & MP_POSE_BATTLE))) __atomic_add_fetch(&action_version, 1, __ATOMIC_RELEASE);
    if (!p->map) {
        if (i < view.peers_n) view.peers[i] = view.peers[--view.peers_n];
        return;
    }
    uint64_t state_ns = mp_clock_capture(&relay_clock, p, p->state_ms, now);
    if (!state_ns) {
        int32_t age_ms = (int32_t)(p->sample_ms - p->state_ms);
        uint64_t age_ns = age_ms > 0 ? (uint64_t)age_ms * 1000000 : 0;
        state_ns = age_ns < now ? now - age_ns : now;
    }
    if (i < view.peers_n && mp_pose_keep_motion(p, &view.peers[i].pose)) now = view.peers[i].ns;
    if (i == MP_SEEN) {
        if (stale < 0) return;
        i = stale;
    } else if (i == view.peers_n) {
        view.peers_n++;
    }
    snprintf(view.peers[i].name, MP_NAME, "%s", who);
    view.peers[i].event_at = event_at;
    view.peers[i].state_ns = state_ns;
    view.peers[i].pose = *p, view.peers[i].ns = now;
    MpPendingMotion *pending = pending_motion(who, 0);
    MpIn motion;
    if (pending && mp_motion_resume(pending, p, &motion) && mp_motion_get(&view.peers[i].pose, &motion))
        view.peers[i].ns = pending->received_ns;
    MpPeer *peer = &view.peers[i];
    peer->sample_ns = mp_clock_capture(&relay_clock, &peer->pose, peer->pose.sample_ms, peer->ns);
}

// One message from the relay into the view; lock held.
static void take(int type, MpIn *in, uint64_t received_ns) {
    char who[MP_NAME];
    MpPose p;
    MpParty party;
    if (type == MP_WELCOME) {
        if (in->p && in->end - in->p == MP_UDP_COOKIE && udp.socket != PLAT_SOCK_NONE) {
            memcpy(udp.cookie, in->p, sizeof udp.cookie);
            udp.offered = 1;
        }
        view.link = MP_LINK_UP, view.note[0] = 0;
        __atomic_store_n(&link_atomic, MP_LINK_UP, __ATOMIC_RELAXED);
        plat_cond_signal(&wake);
    } else if (type == MP_REJECT || type == MP_REFUSED) {
        answer_pending = 0;
        note((const char *)in->p, (size_t)(in->end - in->p));
        rejected |= type == MP_REJECT;
    } else if (type == MP_ONLINE) {
        int n = mp_get_u8(in), count = n < MP_SEEN ? n : MP_SEEN;
        struct { char name[MP_NAME]; uint8_t mode, in_party; } tmp[MP_SEEN];
        for (int i = 0; i < n; i++) {
            char dummy[MP_NAME];
            char *dst = i < MP_SEEN ? tmp[i].name : dummy;
            mp_get_str(in, dst);
            uint8_t m = (uint8_t)mp_get_u8(in), ip = (uint8_t)mp_get_u8(in);
            if (!dst[0]) in->bad = 1;
            if (i < MP_SEEN) tmp[i].mode = m, tmp[i].in_party = ip;
        }
        if (mp_get_done(in)) {
            if (count) memcpy(view.online, tmp, (size_t)count * sizeof *tmp);
            view.online_n = count;
            if (n <= MP_SEEN) {
                for (int i = 0; i < MP_SEEN; i++) {
                    if (!pending_peer[i].motion.size) continue;
                    int live = 0;
                    for (int k = 0; k < count && !live; k++) live = mp_name_eq(pending_peer[i].name, tmp[k].name);
                    if (!live) pending_peer[i].motion.size = 0;
                }
                int kept = 0;
                for (int i = 0; i < view.peers_n; i++) {
                    int live = 0;
                    for (int k = 0; k < count && !live; k++) live = mp_name_eq(view.peers[i].name, tmp[k].name);
                    if (live) view.peers[kept++] = view.peers[i];
                }
                view.peers_n = kept;
                if (*view.invited_by) {
                    int found = 0;
                    for (int k = 0; k < count && !found; k++) found = mp_name_eq(view.invited_by, tmp[k].name);
                    if (!found || view.party.n) view.invited_by[0] = 0;
                }
            } else if (view.party.n) {
                view.invited_by[0] = 0;
            }
        }
    } else if (type == MP_PARTY) {
        if (mp_party_get(&party, in)) {
            for (int k = 0; k < MP_STORY_RING; k++)
                if (view.skipped[k].event && mp_party_find(&party, view.skipped[k].name) < 0) view.skipped[k].event = 0;
            for (int s = 0; s < MP_BUILDS; s++) {
                const char *old_owner = view.party.n && view.party.owner[s] >= 0 ? view.party.m[view.party.owner[s]].name : "";
                const char *new_owner = party.n && party.owner[s] >= 0 ? party.m[party.owner[s]].name : "";
                if (!*new_owner || !mp_name_eq(old_owner, new_owner)) {
                    uint8_t keep = (uint8_t)~(1 << s);
                    theirs_new &= keep, theirs_have &= keep;
                    builds_new &= keep, builds_sent &= keep;
                }
            }
            view.party = party;
            discard_other_maps(pose.map);
            if (party.n) view.invited_by[0] = 0;
            if (!party.n) {
                view.offer_from[0] = 0, theirs_new = theirs_have = 0;
                clear_queue(&encounters);
                clear_queue(&tutorials);
                clear_kept();
            }
            else if (*view.offer_from) {
                int me = mp_party_find(&party, name), from = mp_party_find(&party, view.offer_from);
                if (me < 0 || from < 0 || view.offer_want < 0 || view.offer_want >= mp_chars(party.mode) ||
                    party.owner[view.offer_want] != me || !(party.m[from].has >> view.offer_want & 1) ||
                    (view.offer_give >= 0 && (view.offer_give >= mp_chars(party.mode) ||
                                              party.owner[view.offer_give] != from ||
                                              !(party.m[me].has >> view.offer_give & 1))))
                    view.offer_from[0] = 0;
            }
        }
    } else if (type == MP_INVITED) {
        mp_get_str(in, who);
        if (mp_get_done(in)) {
            snprintf(view.invited_by, MP_NAME, "%s", who);
            answer_pending = 0;
        }
    } else if (type == MP_OFFER) {
        mp_get_str(in, who);
        int want = mp_get_u8(in), give = mp_get_i8(in);
        if (mp_get_done(in) && want < MP_CHARS && give >= -1 && give < MP_CHARS) {
            snprintf(view.offer_from, MP_NAME, "%s", who), view.offer_want = want, view.offer_give = give;
            answer_pending = 0;
        }
    } else if (type == MP_PEER_MOTION) {
        peer_motion(in, received_ns);
    } else if (type == MP_PEER) {
        mp_get_str(in, who);
        if (!in->bad && who[0] && mp_pose_get(&p, in)) peer_seen(who, &p, received_ns);
    } else if (type == MP_BUILD) {
        int slot = mp_get_u8(in), chr_id = mp_get_u8(in);
        if (!in->bad && slot < MP_BUILDS && chr_id > 0 && chr_id <= 64 && in->end - in->p == MP_BUILD_DATA) {
            theirs_chr[slot] = (uint8_t)chr_id;
            memcpy(theirs[slot], in->p, MP_BUILD_DATA);
            theirs_new |= (uint8_t)(1 << slot), theirs_have |= (uint8_t)(1 << slot);
        }
    } else if (type == MP_REMATCH || type == MP_DEFEAT) {
        MpEncounter event = {0};
        mp_get_str(in, event.from);
        if (mp_encounter_get(&event, type, in) && mp_party_find(&view.party, event.from) >= 0)
            push(&encounters, type, &event, sizeof event);
    } else if (type == MP_TUTORIAL_ACTION) {
        MpTutorialAction action = {0};
        mp_get_str(in, action.from);
        int member = mp_party_find(&view.party, action.from);
        if (member >= 0 && mp_tutorial_action_get(&action, in) && view.party.owner[action.slot] == member) {
            // Kept from any map; only a member on the sender's map can be in the sender's fight.
            keep_report(&action);
            if (action.map == pose.map) push(&tutorials, type, &action, sizeof action);
        }
    } else if (type == MP_TUTORIAL_STEP) {
        MpTutorialStep step = {0};
        mp_get_str(in, step.from);
        if (mp_party_find(&view.party, step.from) >= 0 && mp_tutorial_step_get(&step, in)) keep_step(&step);
    } else if (type == MP_QUESTS) {
        static MpQuests got;
        memset(got.from, 0, sizeof got.from);
        mp_get_str(in, got.from);
        if (mp_party_find(&view.party, got.from) >= 0 && mp_quests_get(&got, in)) {
            int i = 0;
            while (i < quests_of_n && !mp_name_eq(quests_of[i].from, got.from)) i++;
            if (i == quests_of_n) {
                // A member who left gives way: names not in the party any more are dropped first.
                int kept = 0;
                for (int k = 0; k < quests_of_n; k++)
                    if (mp_party_find(&view.party, quests_of[k].from) >= 0) quests_of[kept++] = quests_of[k];
                quests_of_n = kept;
                i = quests_of_n < MP_PLAYERS ? quests_of_n++ : MP_PLAYERS - 1;
            }
            quests_of[i] = got;
        }
    } else if (type == MP_INFO) {
        static MpInfo got;
        memset(got.from, 0, sizeof got.from);
        mp_get_str(in, got.from);
        if (mp_party_find(&view.party, got.from) >= 0 && mp_info_get(&got, in)) {
            int i = 0;
            while (i < info_of_n && !mp_name_eq(info_of[i].from, got.from)) i++;
            if (i == info_of_n) {
                // As for the quests: a member who left gives way first.
                int kept = 0;
                for (int k = 0; k < info_of_n; k++)
                    if (mp_party_find(&view.party, info_of[k].from) >= 0) info_of[kept++] = info_of[k];
                info_of_n = kept;
                i = info_of_n < MP_PLAYERS ? info_of_n++ : MP_PLAYERS - 1;
            }
            info_of[i] = got;
        }
    } else if (type == MP_LOOT_SPAWN || type == MP_LOOT_TAKE || type == MP_LOOT_GONE) {
        while (in->p < in->end) {
            MpLoot drop;
            if (!mp_loot_get(&drop, type, in) || !drop.key) break;
            push(&loot, type, &drop, sizeof drop);
        }
    } else if (type == MP_ITEM) {
        MpItem it = {0};
        mp_get_str(in, it.from);
        it.kind = (uint8_t)mp_get_u8(in);
        int lo = mp_get_u8(in), hi = mp_get_u8(in);
        it.item_id = (uint16_t)(lo | hi << 8);
        it.count = mp_get_u32(in);
        if (mp_get_done(in) && it.from[0] && it.kind <= MP_ITEM_FR_CYL && it.count)
            push(&items, type, &it, sizeof it);
    } else if (type == MP_PING) {
        uint32_t sent = mp_get_u32(in), relay = mp_get_u32(in);
        if (mp_get_done(in) && state_at && sent == (uint32_t)(state_at / 1000000))
            mp_clock_sample(&relay_clock, state_at, relay, received_ns);
    }
}

static void udp_reader_main(void *arg) {
    PlatSock s = (PlatSock)(intptr_t)arg;
    uint8_t packet[MP_UDP_LIMIT + 1];
    for (;;) {
        long n = plat_udp_recv(s, NULL, packet, sizeof packet);
        uint64_t now = plat_now_ns();
        plat_mutex_lock(&lock);
        if (n < 0 || dead || active_sock == PLAT_SOCK_NONE || udp.socket != s) {
            udp.closed = 1;
            plat_cond_signal(&wake);
            plat_mutex_unlock(&lock);
            break;
        }
        if (udp.offered && n >= 1 + MP_UDP_COOKIE && n <= MP_UDP_LIMIT && !memcmp(packet + 1, udp.cookie, MP_UDP_COOKIE)) {
            MpIn in = {packet + 1 + MP_UDP_COOKIE, packet + n, 0};
            if (packet[0] == MP_UDP_PROBE) {
                uint32_t probe = mp_get_u32(&in), sent = mp_get_u32(&in), received = mp_get_u32(&in), relay = mp_get_u32(&in);
                int slot = probe % UDP_PROBES;
                if (mp_get_done(&in) && udp.probes[slot].serial == probe && (int32_t)(probe - udp.ack) > 0) {
                    uint64_t sample = now - udp.probes[slot].at;
                    mp_clock_sample(&relay_clock, udp.probes[slot].at, relay, now);
                    uint64_t error = udp.rtt > sample ? udp.rtt - sample : sample - udp.rtt;
                    udp.variation = udp.rtt ? (3 * udp.variation + error) / 4 : sample / 2;
                    udp.rtt = udp.rtt ? (7 * udp.rtt + sample) / 8 : sample;
                    if (now - udp.measured_at >= UDP_PROBE_NS) {
                        uint32_t up = udp.probes[slot].sent - udp.prior_sent, down = sent - udp.prior_relay_sent;
                        int loss = (up >= 8 && received - udp.prior_relay_received < up - up / 4) ||
                                   (down >= 8 && udp.received - udp.prior_received < down - down / 4);
                        if (loss && udp.lossy) udp.retry_at = now + 2 * UDP_TIMEOUT_NS;
                        udp.lossy = loss;
                        udp.prior_sent = udp.probes[slot].sent, udp.prior_received = udp.received;
                        udp.prior_relay_sent = sent, udp.prior_relay_received = received;
                        udp.measured_at = now;
                    }
                    udp.ack = probe, udp.ack_at = now;
                    plat_cond_signal(&wake);
                }
            } else if (packet[0] == MP_PEER_MOTION) {
                udp.received++;
                peer_motion(&in, now);
            }
        }
        plat_mutex_unlock(&lock);
    }
}

static void udp_header(MpOut *o, int type) {
    mp_put_u8(o, type);
    memcpy(o->b + o->n, udp.cookie, MP_UDP_COOKIE);
    o->n += MP_UDP_COOKIE;
}

static void reader_main(void *arg) {
    PlatSock s = (PlatSock)(intptr_t)arg;
    uint8_t *buf = NULL;
    size_t cap = 0, n;
    int type;
    while ((type = mp_recv(s, &buf, &cap, &n)) > 0) {
        uint64_t received_ns = plat_now_ns();
        MpIn in = {buf, buf ? buf + n : NULL, 0};
        plat_mutex_lock(&lock);
        if (active_sock != s || rejected) {
            plat_mutex_unlock(&lock);
            break;
        }
        take(type, &in, received_ns);
        int stop = type == MP_REJECT;
        int welcomed = type == MP_WELCOME;
        plat_mutex_unlock(&lock);
        if (welcomed) plat_tcp_recv_timeout(s, RECV_TIMEOUT_MS);
        if (stop) break;
    }
    free(buf);
    plat_mutex_lock(&lock);
    dead = 1;
    plat_cond_signal(&wake);
    plat_mutex_unlock(&lock);
}

static void hello(MpOut *o) {
    mp_put_u8(o, MP_VERSION & 0xff), mp_put_u8(o, MP_VERSION >> 8);
    mp_put_u8(o, game_ver & 0xff), mp_put_u8(o, game_ver >> 8);
    mp_put_u32(o, aoc_mask);
    mp_put_u8(o, mode), mp_put_u8(o, has);
    mp_put_str(o, name), mp_put_str(o, pass);
}

// Sends what is due until the connection ends. Lock held, dropped around each send.
static void serve(PlatSock s) {
    static uint8_t big[sizeof builds[0]];   // a build on its way out: the game may change builds[] during the send
    uint64_t started = plat_now_ns();
    uint64_t probed_at = 0, key_at = 0;
    MpPose key = {0};
    uint32_t serial = 0;
    plat_random(&serial, sizeof serial);
    int last_type = 0, reported = -1, uncorrected = 0;
    pose_at = state_at = 0;
    while (!dead && active_sock == s) {
        uint64_t now = plat_now_ns();
        if (view.link != MP_LINK_UP) {
            if (now - started >= HELLO_NS) break;
            uint64_t h_rem = HELLO_NS - (now - started);
            plat_cond_wait_ns(&wake, &lock, h_rem);
            continue;
        }
        if (pose_new && pose_dirty) udp.activity_at = now;
        uint64_t period = UDP_PROBE_NS;
        if (udp.rtt && now - udp.activity_at < UDP_TIMEOUT_NS) {
            uint64_t estimate = 2 * udp.rtt + 4 * udp.variation;
            if (estimate < period) period = estimate < 25000000ull ? 25000000ull : estimate;
        }
        if (udp.offered && !udp.closed && now - probed_at >= period) {
            MpOut probe = {0};
            udp_header(&probe, MP_UDP_PROBE);
            mp_put_u32(&probe, ++udp.probe);
            int index = udp.probe % UDP_PROBES;
            udp.probes[index].serial = udp.probe;
            udp.probes[index].at = now;
            udp.probes[index].sent = udp.sent;
            plat_udp_send(udp.socket, NULL, probe.b, probe.n);
            probed_at = now;
        }
        uint64_t silence = now - udp.ack_at;
        int ready = udp.ack_at && !udp.closed && silence < UDP_TIMEOUT_NS && (silence < 4 * period || udp.probe - udp.ack < 4) && now >= udp.retry_at;
        int type = 0, sent_udp = 0, rotate = 0, slot = builds_new ? __builtin_ctz(builds_new) : 0;
        MpOut o = {0};
        Message *message = NULL;
        const uint8_t *body = o.b;
        const MpPose *full_pose = NULL;
        // Stationary fighters still need phase samples through attacks and hitstop.
        int fighting = (queued_pose.flags & (MP_POSE_BATTLE | MP_POSE_PAUSED)) == MP_POSE_BATTLE && !mp_pose_in_chain(&queued_pose);
        uint64_t refresh = fighting ? 33000000ull : POSE_IDLE_NS;
        int repair = uncorrected && now - key_at >= POSE_IDLE_NS;
        int pose_due = repair || (pose_new && (pose_dirty || !pose_at || now - pose_at >= refresh));
        int full = pose_due && (pose_force || !key_at || now - key_at >= POSE_IDLE_NS || pose_motion_sends == 1 ||
                               (int32_t)(queued_pose.sample_ms - key.sample_ms) <= 0 || mp_pose_needs_keyframe(&key, &queued_pose));
        uint64_t motion_at = pose_at + (udp.lossy ? 16000000ull : ready ? 4000000ull : 0);
        if (pose_due && !full && now < motion_at) pose_due = 0;
        if (ready != reported) {
            type = MP_UDP_PROBE;
            mp_put_u8(&o, ready);
            reported = ready;
        } else if (state_new || !state_at || now - state_at >= STATE_NS) {
            type = MP_STATE, mp_put_u8(&o, cur), mp_put_u8(&o, busy), mp_put_u8(&o, has), state_new = 0, state_at = now;
            mp_put_u32(&o, (uint32_t)(now / 1000000));
        } else if (pose_due && !outgoing.first && (last_type != MP_POSE || !builds_new)) {   // after any queued older pose
            type = MP_POSE;
            if (full) {
                full_pose = &queued_pose;
            } else {
                queued_pose.baseline = key.baseline;
                if (ready) udp_header(&o, MP_MOTION);
                mp_motion_put(&o, &queued_pose);
                if (ready && (o.bad || o.n > MP_UDP_LIMIT || !plat_udp_send(udp.socket, NULL, o.b, o.n))) {
                    udp.retry_at = now + UDP_TIMEOUT_NS;
                    continue;
                }
                if (ready) udp.sent++, sent_udp = 1;
                type = MP_MOTION;
                uncorrected = 1;
            }
            pose_new = 0, pose_dirty = 0, pose_force = 0, pose_at = now;
            if (pose_motion_sends) pose_motion_sends--;
        } else if ((message = pop(&outgoing))) {
            type = message->type;
            if (type == QUEUED_KEYFRAME || type == QUEUED_ACTION) {
                full_pose = (const MpPose*)message->data;
                rotate = type == QUEUED_KEYFRAME;
                type = MP_POSE;
            } else body = message->data;
        } else if (builds_new) {
            type = MP_BUILD, memcpy(big, builds[slot], sizeof big), body = big, builds_new &= (uint8_t)~(1 << slot);
        } else {
            uint64_t due = state_at + STATE_NS;
            if (udp.offered && !udp.closed && probed_at + period < due) due = probed_at + period;
            if (uncorrected && key_at + POSE_IDLE_NS < due) due = key_at + POSE_IDLE_NS;
            uint64_t next_pose = pose_dirty ? motion_at : pose_at + refresh;
            if (pose_new && next_pose < due) due = next_pose;
            if (due > now) plat_cond_wait_ns(&wake, &lock, due - now);
            continue;
        }
        if (full_pose) {
            rotate |= mp_pose_jumped(&key, full_pose) || (int32_t)(full_pose->sample_ms - key.sample_ms) < 0 ||
                      ((key.flags ^ full_pose->flags) & (MP_POSE_BATTLE | MP_POSE_PAUSED)) || mp_pose_in_chain(&key) != mp_pose_in_chain(full_pose) ||
                      key.fused != full_pose->fused || key.fused_forms != full_pose->fused_forms || strcmp(key.event, full_pose->event);
            memcpy(&key, full_pose, sizeof key);
            if ((!key_at || rotate) && !++serial) serial++;
            key.baseline = serial;
            key.timed = relay_clock.count != 0;
            key.relay_offset_ms = relay_clock.offset_ms;
            mp_pose_put(&o, &key);
            key_at = pose_at = now;
            uncorrected = 0;
        }
        if (o.bad) {
            free(message);
            continue;
        }
        last_type = type == MP_MOTION ? MP_POSE : type;
        if (sent_udp) continue;
        plat_mutex_unlock(&lock);
        size_t size = message && body == message->data ? message->size : body == big ? sizeof big : o.n;
        int ok = mp_send(s, type, body, size);
        free(message);
        plat_mutex_lock(&lock);
        if (!ok) break;
    }
}

static void reset_session(int link) {
    if (active_sock != PLAT_SOCK_NONE) {
        plat_tcp_shutdown(active_sock);
        active_sock = PLAT_SOCK_NONE;
    }
    char reason[sizeof view.note];
    memcpy(reason, view.note, sizeof reason);
    memset(&view, 0, sizeof view);
    memset(pending_peer, 0, sizeof pending_peer);
    if (link == MP_LINK_REJECTED) memcpy(view.note, reason, sizeof reason);
    view.link = link;
    answer_pending = 0;
    clear_queue(&outgoing);
    clear_queue(&items);
    clear_queue(&loot);
    clear_queue(&encounters);
    clear_queue(&tutorials);
    // A reconnect keeps the lesson reports: the relay's next MP_PARTY drops them if the party is gone.
    if (!link) clear_kept();
    builds_new = builds_sent = theirs_new = theirs_have = 0;
    pose_new = pose_motion_sends = pose_staged = pose_force = 0;
    pose.map = queued_pose.map = 0;
    pose_dirty = 1;
    __atomic_store_n(&link_atomic, link, __ATOMIC_RELAXED);
    __atomic_add_fetch(&conn_gen, 1, __ATOMIC_RELEASE);
}

static void client_main(void *arg) {
    (void)arg;
    for (;;) {
        char cur_host[128];
        uint16_t cur_port;
        int gen;
        plat_mutex_lock(&lock);
        while (!want_online || rejected) plat_cond_wait(&wake, &lock);
        snprintf(cur_host, sizeof cur_host, "%s", host);
        cur_port = port;
        gen = req_gen;
        plat_mutex_unlock(&lock);

        PlatSock s = plat_tcp_connect(cur_host, cur_port);
        PlatSock datagram = s != PLAT_SOCK_NONE ? plat_udp_peer(s) : PLAT_SOCK_NONE;
        if (s != PLAT_SOCK_NONE) plat_tcp_send_timeout(s, SEND_TIMEOUT_MS);
        plat_mutex_lock(&lock);
        if (!want_online || req_gen != gen) {
            plat_mutex_unlock(&lock);
            if (s != PLAT_SOCK_NONE) plat_tcp_close(s);
            if (datagram != PLAT_SOCK_NONE) plat_tcp_close(datagram);
            continue;
        }
        view.link = MP_LINK_TRYING, dead = 0, state_new = 1;
        __atomic_store_n(&link_atomic, MP_LINK_TRYING, __ATOMIC_RELAXED);
        active_sock = s;
        relay_clock = (MpClock){0};
        memset(&udp, 0, sizeof udp);
        udp.socket = datagram;
        MpOut handshake = {0};
        hello(&handshake);
        plat_mutex_unlock(&lock);
        PlatThread *reader = NULL;
        PlatThread *udp_reader = datagram == PLAT_SOCK_NONE ? NULL : plat_thread_new(udp_reader_main, (void *)(intptr_t)datagram, "mp motion reader");
        if (datagram != PLAT_SOCK_NONE && !udp_reader) {
            plat_tcp_close(datagram);
            datagram = PLAT_SOCK_NONE;
            plat_mutex_lock(&lock);
            udp.socket = PLAT_SOCK_NONE;
            plat_mutex_unlock(&lock);
        }
        if (s != PLAT_SOCK_NONE && !handshake.bad && mp_send(s, MP_HELLO, handshake.b, handshake.n) &&
            (reader = plat_thread_new(reader_main, (void *)(intptr_t)s, "mp reader"))) {
            plat_mutex_lock(&lock);
            serve(s);
            plat_mutex_unlock(&lock);
        } else {
            rt_log("mp: cannot reach the relay at %s:%u", cur_host, cur_port);
        }
        plat_mutex_lock(&lock);
        active_sock = PLAT_SOCK_NONE;
        plat_mutex_unlock(&lock);
        if (s != PLAT_SOCK_NONE) plat_tcp_shutdown(s);
        if (reader) plat_thread_join(reader);
        if (udp_reader) plat_thread_join(udp_reader);
        if (datagram != PLAT_SOCK_NONE) plat_tcp_close(datagram);
        if (s != PLAT_SOCK_NONE) plat_tcp_close(s);
        plat_mutex_lock(&lock);
        if (!want_online || req_gen != gen) {
            plat_mutex_unlock(&lock);
            continue;
        }
        if (view.link == MP_LINK_UP || rejected)
            reset_session(rejected ? MP_LINK_REJECTED : MP_LINK_TRYING);
        if (rejected) {
            rt_log("mp: the relay refused this player: %s", view.note);
            plat_mutex_unlock(&lock);
            continue;
        }
        uint64_t retry_at = plat_now_ns() + (uint64_t)RETRY_MS * 1000000ull;
        while (want_online && req_gen == gen) {
            uint64_t now = plat_now_ns();
            if (now >= retry_at) break;
            plat_cond_wait_ns(&wake, &lock, retry_at - now);
        }
        plat_mutex_unlock(&lock);
    }
}

// Parses "host", "host:port" or "[ipv6]:port" into host[] and *port_out; 0 on malformed input.
static int parse_server(const char *server, char out[128], uint16_t *port_out) {
    const char *port_s = NULL;
    size_t hlen = strlen(server);
    if (server[0] == '[') {
        const char *rb = strchr(server, ']');
        if (!rb || rb == server + 1 || (rb[1] && rb[1] != ':')) return 0;
        server++, hlen = (size_t)(rb - server);
        if (rb[1] == ':') port_s = rb + 2;
    } else if (strchr(server, '[') || strchr(server, ']')) {
        return 0;
    } else {
        const char *colon = strchr(server, ':');
        if (colon && !strchr(colon + 1, ':')) hlen = (size_t)(colon - server), port_s = colon + 1;
    }
    if (!hlen || hlen >= 128) return 0;
    memcpy(out, server, hlen), out[hlen] = 0;
    if (port_s) {
        if (*port_s < '0' || *port_s > '9') return 0;
        char *end = NULL;
        long p = strtol(port_s, &end, 10);
        if (!end || *end || p < 1 || p > 65535) return 0;
        *port_out = (uint16_t)p;
    }
    return 1;
}

void mp_client_set_game(uint16_t ver, uint32_t aoc) {
    plat_mutex_lock(&lock);
    game_ver = ver ? ver : MP_GAME_VERSION;
    aoc_mask = aoc;
    plat_mutex_unlock(&lock);
}

uint32_t mp_client_gen(void) { return __atomic_load_n(&conn_gen, __ATOMIC_ACQUIRE); }

int mp_client_active(void) { return __atomic_load_n(&link_atomic, __ATOMIC_RELAXED); }

const char *mp_client_name(void) {
    static _Thread_local char snapshot[MP_NAME];
    plat_mutex_lock(&lock);
    memcpy(snapshot, name, sizeof snapshot);
    plat_mutex_unlock(&lock);
    return snapshot;
}

static void trim_copy(char *dst, size_t cap, const char *src) {
    if (!src) src = "";
    while (*src == ' ' || *src == '\t') src++;
    mp_copy_str(dst, cap, src);
    size_t n = strlen(dst);
    while (n && (dst[n - 1] == ' ' || dst[n - 1] == '\t')) dst[--n] = 0;
}

void mp_client_disconnect(void) {
    int stop_relay = 0;
    plat_mutex_lock(&lock);
    want_online = 0;
    rejected = 0;
    req_gen++;
    reset_session(0);
    stop_relay = hosting_local;
    hosting_local = 0;
    plat_cond_signal(&wake);
    plat_mutex_unlock(&lock);
    if (stop_relay) mp_relay_stop();
}

// Shows why a connection attempt did not start. Returns 0, the result of mp_client_connect.
static int connect_failed(const char *msg) {
    plat_mutex_lock(&lock);
    view.link = MP_LINK_REJECTED;
    __atomic_store_n(&link_atomic, MP_LINK_REJECTED, __ATOMIC_RELAXED);
    note(msg, strlen(msg));
    plat_mutex_unlock(&lock);
    return 0;
}

int mp_client_connect(const char *new_name, const char *new_server, uint16_t new_port, const char *new_pass, int new_host) {
    char clean_name[MP_NAME], clean_pass[MP_NAME], clean_srv[128], parsed_host[128], msg[96];
    trim_copy(clean_name, sizeof clean_name, new_name);
    mp_copy_str(clean_pass, sizeof clean_pass, new_pass ? new_pass : "");
    trim_copy(clean_srv, sizeof clean_srv, new_server);
    uint16_t target_port = new_port ? new_port : MP_PORT;

    mp_client_disconnect();
    if (!clean_name[0]) return connect_failed("enter a player name");
    if (new_host) {
        if (!mp_relay_start(target_port, clean_pass)) {
            snprintf(msg, sizeof msg, "cannot host: TCP port %u is taken", target_port);
            rt_log("mp: %s", msg);
            return connect_failed(msg);
        }
        snprintf(parsed_host, sizeof parsed_host, "localhost");
    } else if (!clean_srv[0] || !parse_server(clean_srv, parsed_host, &target_port)) {
        snprintf(msg, sizeof msg, "invalid mp_server '%s'", clean_srv);
        rt_log("mp: %s", msg);
        return connect_failed(msg);
    }

    plat_mutex_lock(&lock);
    snprintf(name, sizeof name, "%s", clean_name);
    snprintf(pass, sizeof pass, "%s", clean_pass);
    snprintf(host, sizeof host, "%s", parsed_host);
    port = target_port;
    hosting_local = new_host != 0;
    want_online = 1;
    rejected = 0;
    req_gen++;
    view.link = MP_LINK_TRYING;
    view.note[0] = 0;
    __atomic_store_n(&link_atomic, MP_LINK_TRYING, __ATOMIC_RELAXED);
    int ok = thread_started;
    if (!ok) ok = thread_started = plat_thread_spawn(client_main, NULL, "mp client", 0);
    if (!ok) {
        want_online = 0;
        view.link = 0;
        __atomic_store_n(&link_atomic, 0, __ATOMIC_RELAXED);
        hosting_local = 0;
    } else {
        plat_cond_signal(&wake);
    }
    plat_mutex_unlock(&lock);
    if (!ok && new_host) mp_relay_stop();
    if (ok) rt_log("mp: %s joins the relay at %s:%u%s", clean_name, parsed_host, target_port, new_host ? " (hosted here)" : "");
    return ok;
}

void mp_client_mode(int new_mode) {
    if (new_mode < 0 || new_mode >= MP_MODES) return;
    plat_mutex_lock(&lock);
    if (new_mode != mode) {
        mode = new_mode;
        if (want_online && !rejected) {
            reset_session(MP_LINK_TRYING);
            req_gen++;
        }
        plat_cond_signal(&wake);
    }
    plat_mutex_unlock(&lock);
}

int mp_client_start(void) {
    const char *n = cfg_value("XC3_MP_NAME"), *s = cfg_value("XC3_MP_SERVER"), *p = cfg_value("XC3_MP_PASSWORD");
    int raw_port = cfg_int("XC3_MP_PORT");
    uint16_t use_port = raw_port > 0 && raw_port <= 65535 ? (uint16_t)raw_port : MP_PORT;
    int hosting = cfg_bool("XC3_MP_HOST");
    if (!*n || (!*s && !hosting)) return 0;
    return mp_client_connect(n, s, use_port, p, hosting);
}

void mp_client_status(MpStatus *s) {
    plat_mutex_lock(&lock);
    s->link = view.link;
    s->mode = mode;
    s->busy = busy;
    memcpy(s->name, name, sizeof s->name);
    memcpy(s->note, view.note, sizeof s->note);
    s->note_ns = note_ns;
    s->online_n = view.online_n;
    if (view.online_n) memcpy(s->online, view.online, (size_t)view.online_n * sizeof *s->online);
    s->party = view.party;
    memcpy(s->invited_by, view.invited_by, sizeof s->invited_by);
    memcpy(s->offer_from, view.offer_from, sizeof s->offer_from);
    s->offer_want = view.offer_want, s->offer_give = view.offer_give;
    plat_mutex_unlock(&lock);
}

void mp_client_view(MpView *v) {
    plat_mutex_lock(&lock);
    memcpy(v, &view, offsetof(MpView, peers));
    uint64_t now = plat_now_ns();
    v->peers_n = 0;
    for (int i = 0; i < view.peers_n; i++) {
        const MpPeer *peer = &view.peers[i];
        if (now <= peer->ns || now - peer->ns < MP_PEER_NS) v->peers[v->peers_n++] = *peer;
    }
    plat_mutex_unlock(&lock);
}

void mp_client_send(int type, const MpOut *body) {
    plat_mutex_lock(&lock);
    int answer = type == MP_ACCEPT || type == MP_INVITED || type == MP_TRADE_OK || type == MP_OFFER;
    if (view.link == MP_LINK_UP && (!answer || !answer_pending) && (type != MP_ITEM || view.party.n) && (!body || !body->bad)) {
        if (answer) {
            answer_pending = 1;
            view.note[0] = 0;
        }
        push(&outgoing, type, body ? body->b : NULL, body ? body->n : 0);
        plat_cond_signal(&wake);
    }
    plat_mutex_unlock(&lock);
}

void mp_client_send_name(int type, const char *who) {
    MpOut o = {0};
    mp_put_str(&o, who);
    mp_client_send(type, &o);
}

void mp_client_send_trade(int type, const char *from, int want, int give) {
    MpOut o = {0};
    if (from) mp_put_str(&o, from);
    mp_put_u8(&o, want), mp_put_u8(&o, give);
    mp_client_send(type, &o);
}

void mp_client_send_item(uint8_t kind, uint16_t item_id, uint32_t count) {
    if (!count || kind > MP_ITEM_FR_CYL) return;
    MpOut o = {0};
    mp_put_u8(&o, kind), mp_put_u8(&o, item_id & 0xff), mp_put_u8(&o, item_id >> 8);
    mp_put_u32(&o, count);
    mp_client_send(MP_ITEM, &o);
}

int mp_client_item_take(MpItem *out) {
    return take_next(&items, out) != 0;
}

int mp_client_loot_send(int type, const MpLoot *drop) {
    MpOut out = {0};
    mp_loot_put(&out, type, drop);
    plat_mutex_lock(&lock);
    int active = view.link == MP_LINK_UP && view.party.n > 1 && !dead;
    if (active) {
        push(&outgoing, type, out.b, out.n);
        active = !dead;
        plat_cond_signal(&wake);
    }
    plat_mutex_unlock(&lock);
    return active;
}

int mp_client_loot_take(MpLoot *drop) {
    return take_next(&loot, drop);
}

void mp_client_dismiss_note(void) {
    plat_mutex_lock(&lock);
    view.note[0] = 0;
    plat_mutex_unlock(&lock);
}

int mp_client_encounter_head(void) {
    return __atomic_load_n(&encounter_head, __ATOMIC_ACQUIRE);
}

int mp_client_tutorial_pending(void) {
    return __atomic_load_n(&tutorial_pending, __ATOMIC_ACQUIRE);
}

static int tutorial_owner(const MpTutorialAction *action) {
    int owner = view.party.owner[action->slot];
    return owner >= 0 && owner < view.party.n && mp_name_eq(view.party.m[owner].name, action->from);
}

static int tutorial_enemy(const MpTutorialAction *action, uint32_t type, uint8_t nth, const float home[3]) {
    return type == action->enemy && nth == action->nth &&
           fabsf(home[0] - action->home[0]) + fabsf(home[1] - action->home[1]) + fabsf(home[2] - action->home[2]) < 1.0f;
}

int mp_client_tutorial_defeat(const MpEncounter *defeat, uint16_t *point) {
    if (!defeat || defeat->kind != MP_DEFEAT || !mp_client_tutorial_pending()) return 0;
    int found = 0;
    plat_mutex_lock(&lock);
    if (pose.map == defeat->map && mp_party_find(&view.party, defeat->from) >= 0) {
        for (Message *message = tutorials.first; message; message = message->next) {
            const MpTutorialAction *action = (const MpTutorialAction *)message->data;
            if (action->map != defeat->map || !tutorial_owner(action) || !tutorial_enemy(action, defeat->id, defeat->nth, defeat->home)) continue;
            if (point) *point = action->story;
            found = 1;
            break;
        }
    }
    plat_mutex_unlock(&lock);
    return found;
}

int mp_client_tutorial_take(MpTutorialAction *out, uint32_t map, uint16_t story, uint16_t tutorial, uint16_t step,
                            const MpTutorialAction *target, uint16_t accepted_art_step) {
    if (!mp_client_tutorial_pending() || (map && !tutorial)) return 0;
    int ready = 0;
    plat_mutex_lock(&lock);
    Message *previous = NULL;
    for (Message *message = tutorials.first, *next; message; message = next) {
        next = message->next;
        const MpTutorialAction *action = (const MpTutorialAction *)message->data;
        int same = action->map == map && action->story == story && action->tutorial == tutorial && tutorial_owner(action);
        int matches = target && tutorial_enemy(action, target->enemy, target->nth, target->home);
        int eligible = action->step == step || (action->type == 10003 && action->step == accepted_art_step && accepted_art_step > step);
        if (same && action->step >= step && (!matches || !eligible)) {
            previous = message;
            continue;
        }
        if (previous) previous->next = next;
        else tutorials.first = next;
        if (!next) tutorials.last = previous;
        tutorials.count--;
        ready = same && matches && eligible && out;
        if (ready) {
            *out = *action;
            // The local lesson hears this one now, so its kept copy is not replayed.
            int i = kept_find(action);
            if (i >= 0 && kept[i].fed < kept[i].count) kept[i].fed++;
        }
        free(message);
        if (ready) break;
    }
    __atomic_store_n(&tutorial_pending, tutorials.first != NULL, __ATOMIC_RELEASE);
    plat_mutex_unlock(&lock);
    return ready;
}

int mp_client_tutorial_kept(void) {
    return __atomic_load_n(&tutorial_kept, __ATOMIC_ACQUIRE);
}

void mp_client_tutorial_rewind(uint16_t tutorial) {
    if (!mp_client_tutorial_kept()) return;
    plat_mutex_lock(&lock);
    for (int i = 0; i < kept_n; i++)
        if (kept[i].action.tutorial == tutorial) kept[i].fed = 0;
    plat_mutex_unlock(&lock);
}

void mp_client_tutorial_step(uint16_t tutorial, uint16_t step) {
    MpOut out = {0};
    mp_tutorial_step_put(&out, &(MpTutorialStep){.tutorial = tutorial, .step = step});
    plat_mutex_lock(&lock);
    if (tutorial && view.link == MP_LINK_UP && view.party.n > 1 && !dead) {
        push(&outgoing, MP_TUTORIAL_STEP, out.b, out.n);
        plat_cond_signal(&wake);
    }
    plat_mutex_unlock(&lock);
}

void mp_client_quests(const MpQuests *mine) {
    uint64_t now = plat_now_ns();
    plat_mutex_lock(&lock);
    int changed = mine->n != quests_sent.n || memcmp(mine->done, quests_sent.done, sizeof mine->done) ||
                  mine->active_n != quests_sent.active_n || memcmp(mine->active, quests_sent.active, sizeof mine->active) ||
                  mine->lessons_n != quests_sent.lessons_n || memcmp(mine->lessons, quests_sent.lessons, sizeof mine->lessons) ||
                  mine->doors_n != quests_sent.doors_n || memcmp(mine->doors, quests_sent.doors, sizeof mine->doors);
    if (view.link == MP_LINK_UP && view.party.n > 1 && !dead && mine->n &&
        (changed || !quests_sent_ns || now - quests_sent_ns >= 30 * 1000000000ull)) {
        MpOut out = {0};
        mp_quests_put(&out, mine);
        push(&outgoing, MP_QUESTS, out.b, out.n);
        plat_cond_signal(&wake);
        quests_sent = *mine;
        quests_sent_ns = now ? now : 1;
    }
    plat_mutex_unlock(&lock);
}

void mp_client_info(const MpInfo *mine) {
    uint64_t now = plat_now_ns();
    plat_mutex_lock(&lock);
    int changed = mine->n != info_sent.n || mine->m != info_sent.m || memcmp(mine->owned, info_sent.owned, sizeof mine->owned) ||
                  memcmp(mine->held, info_sent.held, sizeof mine->held);
    // A member who joined has heard nothing of this game's Info yet.
    for (int i = 0; i < MP_PLAYERS; i++) {
        const char *now_in = i < view.party.n ? view.party.m[i].name : "";
        if (!mp_name_eq(now_in, info_sent_to[i]) && (now_in[0] || info_sent_to[i][0])) changed = 1;
    }
    if (view.link == MP_LINK_UP && view.party.n > 1 && !dead && mine->n &&
        (changed || !info_sent_ns || now - info_sent_ns >= 30 * 1000000000ull)) {
        MpOut out = {0};
        mp_info_put(&out, mine);
        push(&outgoing, MP_INFO, out.b, out.n);
        plat_cond_signal(&wake);
        info_sent = *mine;
        info_sent_ns = now ? now : 1;
        for (int i = 0; i < MP_PLAYERS; i++)
            mp_copy_str(info_sent_to[i], MP_NAME, i < view.party.n ? view.party.m[i].name : "");
    }
    plat_mutex_unlock(&lock);
}

int mp_client_info_of(const char *name, MpInfo *out) {
    int found = 0;
    plat_mutex_lock(&lock);
    for (int i = 0; i < info_of_n && !found; i++)
        if (mp_name_eq(info_of[i].from, name) && mp_party_find(&view.party, name) >= 0) *out = info_of[i], found = 1;
    plat_mutex_unlock(&lock);
    return found;
}

int mp_client_quests_of(const char *name, MpQuests *out) {
    int found = 0;
    plat_mutex_lock(&lock);
    for (int i = 0; i < quests_of_n && !found; i++)
        if (mp_name_eq(quests_of[i].from, name) && mp_party_find(&view.party, name) >= 0) *out = quests_of[i], found = 1;
    plat_mutex_unlock(&lock);
    return found;
}

int mp_client_tutorial_passed(uint16_t tutorial, uint16_t step, const char *from, char who[MP_NAME]) {
    if (!tutorial || !__atomic_load_n(&tutorial_passed, __ATOMIC_ACQUIRE)) return 0;
    int found = 0;
    plat_mutex_lock(&lock);
    for (int i = 0; i < passed_n && !found; i++) {
        const MpTutorialStep *p = &passed[i];
        // The sender must still be in the party; the relay never sends a game its own steps.
        found = p->tutorial == tutorial && p->step >= step && (!from || mp_name_eq(from, p->from)) &&
                mp_party_find(&view.party, p->from) >= 0 && !mp_name_eq(p->from, name);
        if (found && who) snprintf(who, MP_NAME, "%s", p->from);
    }
    plat_mutex_unlock(&lock);
    return found;
}

int mp_client_tutorial_kept_take(MpTutorialAction *out, uint16_t tutorial, uint16_t step, uint32_t enemy, uint16_t accepted_art_step) {
    if (!mp_client_tutorial_kept() || !tutorial) return 0;
    int found = 0;
    plat_mutex_lock(&lock);
    int me = mp_party_find(&view.party, name);
    // From the oldest entry on, so reports of one step replay in the order their kinds first came.
    for (int n = 0; n < kept_n && !found; n++) {
        int i = kept_n < TUTORIAL_KEPT ? n : (kept_next + n) % TUTORIAL_KEPT;
        const MpTutorialAction *action = &kept[i].action;
        // The step rule is the live one (mp_client_tutorial_take).
        int eligible = action->step == step || (action->type == 10003 && action->step == accepted_art_step && accepted_art_step > step);
        if (kept[i].fed >= kept[i].count || action->tutorial != tutorial || action->enemy != enemy || !eligible) continue;
        // The sender must still be in the party. Whoever holds the character now performs its Arts in its own lesson.
        if (me < 0 || mp_party_find(&view.party, action->from) < 0 || view.party.owner[action->slot] == me) continue;
        kept[i].fed++;
        *out = *action;
        found = 1;
        // A copy still queued for the sender's fight would count the same report again.
        for (Message *message = tutorials.first, *previous = NULL; message; previous = message, message = message->next) {
            if (!kept_same((const MpTutorialAction *)message->data, action)) continue;
            if (previous) previous->next = message->next;
            else tutorials.first = message->next;
            if (!message->next) tutorials.last = previous;
            tutorials.count--;
            free(message);
            break;
        }
        __atomic_store_n(&tutorial_pending, tutorials.first != NULL, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&lock);
    return found;
}

// Whether a defeat of enemy type/nth on map that the member from sent waits in the encounter queue, not taken yet
// (mp_combat_take_defeats takes none during a Chain Attack).
int mp_client_defeat_queued(uint32_t map, uint32_t type, uint8_t nth, const char *from) {
    int found = 0;
    plat_mutex_lock(&lock);
    for (const Message *m = encounters.first; m && !found; m = m->next) {
        if (m->type != MP_DEFEAT || m->size < sizeof(MpEncounter)) continue;
        MpEncounter e;
        memcpy(&e, m->data, sizeof e);
        found = e.map == map && e.id == type && e.nth == nth && mp_name_eq(e.from, from);
    }
    plat_mutex_unlock(&lock);
    return found;
}

int mp_client_encounter_take(MpEncounter *event, int defeats_only) {
    int head = mp_client_encounter_head();
    if (!head || (defeats_only && head != MP_DEFEAT)) return 0;
    int found = 0;
    plat_mutex_lock(&lock);
    while (encounters.first && (!defeats_only || encounters.first->type == MP_DEFEAT)) {
        Message *message = pop(&encounters);
        memcpy(event, message->data, sizeof *event);
        free(message);
        if (mp_party_find(&view.party, event->from) >= 0) {
            found = 1;
            break;
        }
    }
    plat_mutex_unlock(&lock);
    return found;
}

static int pose_moved(const MpPose *a, const MpPose *b) {
    if (memcmp(a->pos, b->pos, sizeof a->pos) || a->yaw != b->yaw || a->mates_n != b->mates_n || a->foes_n != b->foes_n) return 1;
    for (int i = 0; i < a->mates_n; i++) {
        const MpMate *ma = &a->mates[i], *mb = &b->mates[i];
        if (memcmp(ma->pos, mb->pos, sizeof ma->pos) || ma->yaw != mb->yaw) return 1;
    }
    for (int i = 0; i < a->foes_n; i++) {
        const MpFoe *fa = &a->foes[i], *fb = &b->foes[i];
        if (memcmp(fa->pos, fb->pos, sizeof fa->pos) || fa->yaw != fb->yaw) return 1;
    }
    return 0;
}

static int pose_changed(const MpPose *a, const MpPose *b) {
    if (a->flags != b->flags || a->mot_hash != b->mot_hash || a->move_speed_q != b->move_speed_q ||
        (int16_t)(a->mot_time_q - b->mot_time_q) < 0) return 1;
    for (int i = 0; i < a->mates_n; i++) {
        const MpMate *ma = &a->mates[i], *mb = &b->mates[i];
        if (ma->mot_hash != mb->mot_hash || ma->mot_flags != mb->mot_flags || ma->move_speed_q != mb->move_speed_q ||
            (int16_t)(ma->mot_time_q - mb->mot_time_q) < 0) return 1;
    }
    for (int i = 0; i < a->foes_n; i++) {
        const MpFoe *fa = &a->foes[i], *fb = &b->foes[i];
        if (fa->mot_hash != fb->mot_hash || fa->move_speed_q != fb->move_speed_q || (int16_t)(fa->mot_time_q - fb->mot_time_q) < 0) return 1;
    }
    return 0;
}

static void store_pose(const MpPose *p) {
    uint32_t score = pose.chain_score;
    int graded = pose.picks && pose.chain_scored == pose.picks && p->chain_scored != p->picks && mp_name_eq(p->picker, pose.picker) &&
                 p->picks == pose.picks && p->round == pose.round && p->chain_session == pose.chain_session && p->map == pose.map;
    if (p->map != pose.map) {
        discard_other_maps(p->map);
        clear_queue(&tutorials);
    }
    pose = *p;
    if (graded) {
        pose.chain_score = score;
        pose.chain_scored = pose.picks;
    }
    if (!pose.sample_ms) pose.sample_ms = (uint32_t)(plat_now_ns() / 1000000);
    pose.state_ms = pose.sample_ms;
}

static void publish_pose(int urgent) {
    if (mp_pose_jumped(&queued_pose, &pose) || memcmp(queued_pose.region, pose.region, sizeof pose.region) ||
        queued_pose.event_id != pose.event_id || queued_pose.event_held != pose.event_held) {
        // Preserve teleports, region transitions and cutscene inputs between socket sends.
        push(&outgoing, QUEUED_KEYFRAME, &pose, sizeof pose);
        queued_pose = pose;
        pose_new = pose_dirty = pose_force = pose_motion_sends = 0;
        plat_cond_signal(&wake);
        return;
    }
    // Even when samples coalesce, the receiver needs both the last move and the first stop.
    if (pose_moved(&pose, &queued_pose)) pose_motion_sends = 2;
    else if (pose_motion_sends) pose_force = 1;
    pose_force |= urgent || mp_pose_needs_keyframe(&queued_pose, &pose);
    int dirty = pose_force || pose_motion_sends || pose_changed(&pose, &queued_pose);
    if (!pose_new || (dirty && !pose_dirty)) plat_cond_signal(&wake);
    queued_pose = pose;
    pose_dirty |= dirty;
    pose_new = 1;
}

static int valid_counts(const MpPose *p) {
    return p->mates_n <= MP_CHARS && p->foes_n <= MP_FOES && p->grants_n <= MP_GRANTS;
}

void mp_client_pose(const MpPose *p) {
    if (!valid_counts(p)) return;
    plat_mutex_lock(&lock);
    pose_staged = 0;
    if (view.link == MP_LINK_UP) {   // a pose queued while offline would be sent as the next session's first
        store_pose(p);
        publish_pose(0);
    }
    plat_mutex_unlock(&lock);
}

void mp_client_stage_pose(const MpPose *p) {
    plat_mutex_lock(&lock);
    pose_staged = view.link == MP_LINK_UP && valid_counts(p);
    if (pose_staged) store_pose(p);
    plat_mutex_unlock(&lock);
}

static MpBattleAction *battle_action(MpPose *p, int member, int index, int enemy) {
    if (member < 0 || p->event[0] || mp_pose_in_chain(p) || (p->flags & (MP_POSE_BATTLE | MP_POSE_PAUSED)) != MP_POSE_BATTLE) return NULL;
    if (enemy) return (unsigned)index < p->foes_n && p->foes[index].runs ? &p->foes[index].action : NULL;
    if ((unsigned)index >= MP_CHARS || view.party.owner[index] != member) return NULL;
    for (int i = 0; i < p->mates_n; i++) {
        if (p->mates[i].slot == index) return &p->mates[i].action;
    }
    return NULL;
}

void mp_client_commit_action(uint32_t map, int index, int enemy, const MpBattleAction *action, int form) {
    plat_mutex_lock(&lock);
    if (view.link == MP_LINK_UP && view.party.n > 1 && map == pose.map) {
        MpBattleAction *current = battle_action(&pose, mp_party_find(&view.party, name), index, enemy);
        if (current && (enemy || view.party.mode != MP_MODE_BASE || (form >= 0 && mp_pose_form(index, &pose) == form))) {
            *current = *action;
            push(&outgoing, QUEUED_ACTION, &pose, sizeof pose);
            queued_pose = pose;
            pose_new = pose_dirty = pose_force = 0;
            plat_cond_signal(&wake);
        }
    }
    plat_mutex_unlock(&lock);
}

int mp_client_read_action(const char *owner, uint32_t map, uint32_t baseline, int index, int enemy, uint32_t *seen, MpBattleAction *action, int form) {
    uint32_t version = __atomic_load_n(&action_version, __ATOMIC_ACQUIRE);
    if (version == *seen) return 0;
    *seen = version;
    int result = -1;
    plat_mutex_lock(&lock);
    for (int i = 0; i < view.peers_n; i++) {
        MpPeer *peer = &view.peers[i];
        if (!mp_name_eq(peer->name, owner)) continue;
        if (peer->pose.map == map && peer->pose.baseline == baseline) {
            MpBattleAction *current = battle_action(&peer->pose, mp_party_find(&view.party, owner), index, enemy);
            if (current && (enemy || view.party.mode != MP_MODE_BASE || (form >= 0 && mp_pose_form(index, &peer->pose) == form))) {
                *action = *current;
                result = 1;
            }
        }
        break;
    }
    plat_mutex_unlock(&lock);
    return result;
}

void mp_client_chain_pick(uint32_t session, uint8_t round, uint8_t ordinal, const MpPick *pick) {
    plat_mutex_lock(&lock);
    if (view.link == MP_LINK_UP && pose.chain_session == session && pose.round == round && pose.picks == ordinal && pose.chain_phase == pick->menu) {
        pose.pick[ordinal % MP_PICKS] = *pick;
        memcpy(pose.chain_cur, pick->cursor, sizeof pose.chain_cur);
        publish_pose(1);
    }
    plat_mutex_unlock(&lock);
}

void mp_client_chain_grade(uint32_t session, uint8_t round, uint8_t ordinal, uint32_t score) {
    plat_mutex_lock(&lock);
    int mine = view.party.n > 1 && mp_name_eq(pose.picker, name) && mp_party_find(&view.party, name) >= 0;
    if (mine && session && ordinal && view.link == MP_LINK_UP && pose.chain_session == session && pose.round == round && pose.picks == ordinal && pose.chain_scored != ordinal) {
        pose.chain_scored = ordinal;
        pose.chain_score = score;
        publish_pose(1);
    }
    plat_mutex_unlock(&lock);
}

int mp_client_chain_finisher(uint32_t session, uint8_t round, uint8_t ordinal) {
    int ready = 1;
    plat_mutex_lock(&lock);
    if (view.link == MP_LINK_UP && pose.chain_session == session && pose.round == round && pose.picks == ordinal) {
        if (pose.chain_finisher_ready != ordinal) {
            pose.chain_finisher_ready = ordinal;
            publish_pose(1);
        }
        uint64_t now = plat_now_ns();
        for (int index = 0; index < view.peers_n; index++) {
            const MpPeer *peer = &view.peers[index];
            const MpPose *p = &peer->pose;
            if (p->chain_session == session && p->map == pose.map && p->round == round && p->picks <= ordinal && p->chain_phase && p->chain_phase < 201 &&
                p->chain_finisher_ready != ordinal && (now <= peer->ns || now - peer->ns < MP_PEER_NS) && mp_party_find(&view.party, peer->name) >= 0) {
                ready = 0;
                break;
            }
        }
    }
    plat_mutex_unlock(&lock);
    return ready;
}

void mp_client_finish_pose(const MpPose *motion) {
    plat_mutex_lock(&lock);
    if (pose_staged) {
        if (motion && motion->map == pose.map && motion->chr == pose.chr && motion->mates_n == pose.mates_n && motion->foes_n == pose.foes_n) {
            pose.sample_ms = motion->sample_ms ? motion->sample_ms : (uint32_t)(plat_now_ns() / 1000000);
            memcpy(pose.pos, motion->pos, sizeof pose.pos);
            pose.yaw = motion->yaw;
            pose.mot_hash = motion->mot_hash, pose.mot_time_q = motion->mot_time_q, pose.move_speed_q = motion->move_speed_q;
            pose.flags = (pose.flags & ~MP_POSE_DRAWN) | (motion->flags & MP_POSE_DRAWN);
            for (int i = 0; i < pose.mates_n; i++) {
                MpMate *m = &pose.mates[i];
                const MpMate *src = &motion->mates[i];
                if (m->slot != src->slot) continue;
                memcpy(m->pos, src->pos, sizeof m->pos);
                m->yaw = src->yaw;
                m->mot_hash = src->mot_hash, m->mot_time_q = src->mot_time_q, m->move_speed_q = src->move_speed_q;
                m->mot_flags = (m->mot_flags & ~1u) | (src->mot_flags & 1u);
            }
            for (int i = 0; i < pose.foes_n; i++) {
                MpFoe *f = &pose.foes[i];
                const MpFoe *src = &motion->foes[i];
                if (f->type != src->type || f->nth != src->nth || memcmp(f->home, src->home, sizeof f->home)) continue;
                memcpy(f->pos, src->pos, sizeof f->pos);
                f->yaw = src->yaw;
                f->mot_hash = src->mot_hash, f->mot_time_q = src->mot_time_q, f->move_speed_q = src->move_speed_q;
            }
        }
        pose_staged = 0;
        publish_pose(0);
    }
    plat_mutex_unlock(&lock);
}

void mp_client_foe_hit(uint32_t map, int index, const MpFoe *hit) {
    plat_mutex_lock(&lock);
    if (view.link == MP_LINK_UP && map && pose.map == map && index >= 0 && index < pose.foes_n) {
        MpFoe *foe = &pose.foes[index];
        if (foe->type == hit->type && foe->nth == hit->nth && foe->runs == hit->runs && !memcmp(foe->home, hit->home, sizeof foe->home) &&
            (foe->hp != hit->hp || foe->dealt != hit->dealt || foe->shield_dealt != hit->shield_dealt || (hit->react_seq && foe->react_seq != hit->react_seq))) {
            foe->hp = hit->hp;
            foe->dealt = hit->dealt;
            foe->shield_dealt = hit->shield_dealt;
            if (hit->react_seq && foe->react_seq != hit->react_seq) {
                foe->react_seq = hit->react_seq;
                foe->react_ev = hit->react_ev;
                foe->react_kb = hit->react_kb;
                foe->react_applier = hit->react_applier;
                if (hit->react) {
                    foe->react = hit->react;
                    foe->react_rem_q = hit->react_rem_q;
                    foe->react_max_q = hit->react_max_q;
                }
            }
            publish_pose(1);
        }
    }
    plat_mutex_unlock(&lock);
}

void mp_client_support(uint32_t map, void (*read_support)(MpPose *)) {
    plat_mutex_lock(&lock);
    if (view.link == MP_LINK_UP && map && pose.map == map) {
        read_support(&pose);
        publish_pose(1);
    }
    plat_mutex_unlock(&lock);
}

void mp_client_build(int slot, int chr_id, const uint8_t *rec, int again) {
    if (slot < 0 || slot >= MP_BUILDS || chr_id <= 0 || chr_id > 64) return;
    plat_mutex_lock(&lock);
    uint8_t bit = (uint8_t)(1 << slot);
    int holder = view.party.n ? view.party.owner[slot] : -1;
    if (view.link == MP_LINK_UP && holder >= 0 && mp_name_eq(view.party.m[holder].name, name) &&
        (again || !(builds_sent & bit) || builds[slot][1] != (uint8_t)chr_id ||
         memcmp(builds[slot] + MP_BUILD_HDR, rec, MP_BUILD_DATA))) {
        builds[slot][0] = (uint8_t)slot;
        builds[slot][1] = (uint8_t)chr_id;
        memcpy(builds[slot] + MP_BUILD_HDR, rec, MP_BUILD_DATA);
        builds_new |= bit, builds_sent |= bit;
        plat_cond_signal(&wake);
    }
    plat_mutex_unlock(&lock);
}

int mp_client_build_take(int slot, const char *owner, uint8_t *chr_id, uint8_t *rec) {
    if (slot < 0 || slot >= MP_BUILDS) return 0;
    plat_mutex_lock(&lock);
    int holder = view.party.n ? view.party.owner[slot] : -1;
    int got = (theirs_new >> slot & 1) && holder >= 0 && mp_name_eq(view.party.m[holder].name, owner);
    if (got) {
        if (chr_id) *chr_id = theirs_chr[slot];
        memcpy(rec, theirs[slot], MP_BUILD_DATA);
        theirs_new &= (uint8_t)~(1 << slot);
    }
    plat_mutex_unlock(&lock);
    return got;
}

void mp_client_build_rearm(void) {
    plat_mutex_lock(&lock);
    theirs_new |= theirs_have;
    plat_mutex_unlock(&lock);
}

void mp_client_state(int current, int in_battle, int now_has) {
    plat_mutex_lock(&lock);
    if (current != cur || in_battle != busy || now_has != has)
        cur = current, busy = in_battle, has = now_has, state_new = 1, plat_cond_signal(&wake);
    plat_mutex_unlock(&lock);
}
