// The multiplayer relay (mp.h, docs/multiplayer.md): `xc3.exe --relay` runs no game. It accepts players, keeps the
// parties (mp_party.c) and answers their requests: invite, accept, leave, trade, and each player's state. A listener
// thread, with a reader and a queued writer for each player, and a clock that places again the characters held
// through a member's change of party once that member's game has settled (party_settling).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "mp.h"

enum {
    CLIENTS = 32, PENDING_MAX = 48, OUT_Q = 256, LOOT_MAX = 1024,
    HELLO_TIMEOUT_MS = 5000, RECV_TIMEOUT_MS = 30000, SEND_TIMEOUT_MS = 5000,
    CLIENT_STACK = 256 << 10,
};

typedef struct {
    uint8_t *data;
    size_t n;
    int type;
    uint8_t droppable;
    char tag[MP_NAME];   // droppable motion: the sender's name, so that newer motion replaces it in the queue
} OutMsg;

typedef struct {
    PlatSock s;
    uint64_t hello_by;                // its hello is due by then
    char peer[64], invite[MP_NAME];   // invite: who invited this player last, "" none
    MpMember me;                      // name, has, current, busy, the wants it told while in no party; mode below
    MpSettle settle;                  // whether its game is changing its party now (scenes, loads, story steps)
    uint32_t map;                     // most recent pose, 0 while unloaded
    uint32_t client_bit;
    uint64_t pose_at;
    MpPose pose;                      // latest reliable state and accepted motion, replayed to new arrivals
    MpPendingMotion pending_motion;
    PlatUdpAddress endpoint;
    uint8_t cookie[MP_UDP_COOKIE];
    int udp_offered, udp_ready;
    uint32_t probe, motion_sent, motion_received;
    uint64_t probe_at;
    int mode, party;                  // party: index into parties, -1 none
    uint32_t aoc_mask;
    struct { char from[MP_NAME]; int want, give; } offer;   // the last trade asked of this player; want -1 none
    PlatMutex out_lock;
    PlatCond out_wake;
    PlatThread *writer;
    OutMsg out_q[OUT_Q];
    int out_head, out_n, out_stop;
} Client;

typedef struct LiveLoot {
    struct LiveLoot *next;
    int party;
    uint32_t copies;
    MpLoot drop;
} LiveLoot;

static LiveLoot *live_loot, **loot_tail = &live_loot;
static uint32_t next_loot_key;
static int loot_n;
static PlatMutex lock = PLAT_MUTEX_INIT;
static Client *clients[CLIENTS];   // joined players
static Client *connections[PENDING_MAX];   // includes players still sending their hello
static PlatCond drained = PLAT_COND_INIT;
static MpParty parties[CLIENTS / 2];
static int party_used[CLIENTS / 2], pending;
static char password[MP_NAME];
static PlatSock listen_sock = PLAT_SOCK_NONE;
static PlatSock udp_sock = PLAT_SOCK_NONE;
static PlatThread *accept_thread, *udp_thread, *clock_thread;
static PlatCond clock_wake = PLAT_COND_INIT;
static int relay_stop;
enum { CLOCK_MS = 250 };   // how often the clock looks for members whose games have settled

static Client *by_name(const char *name) {
    for (int i = 0; i < CLIENTS; i++)
        if (clients[i] && mp_name_eq(clients[i]->me.name, name)) return clients[i];
    return NULL;
}

static void writer_main(void *arg) {
    Client *c = arg;
    for (;;) {
        plat_mutex_lock(&c->out_lock);
        while (!c->out_stop && !c->out_n) plat_cond_wait(&c->out_wake, &c->out_lock);
        if (c->out_stop) {
            plat_mutex_unlock(&c->out_lock);
            break;
        }
        OutMsg m = c->out_q[c->out_head];
        c->out_head = (c->out_head + 1) % OUT_Q;
        c->out_n--;
        plat_mutex_unlock(&c->out_lock);
        int ok = mp_send(c->s, m.type, m.data, m.n);
        free(m.data);
        if (!ok) {
            plat_mutex_lock(&c->out_lock);
            c->out_stop = 1;
            plat_mutex_unlock(&c->out_lock);
            plat_tcp_shutdown(c->s);
            break;
        }
    }
}

// A copy of the message joins c's queue; nothing here waits on the network. Loot messages batch, droppable motion
// replaces the same sender's queued motion, and a player whose queue is full has stalled and is disconnected.
static void enqueue(Client *c, int type, const void *body, size_t n, int droppable, const char *tag) {
    plat_mutex_lock(&c->out_lock);
    if (c->out_stop) {
        plat_mutex_unlock(&c->out_lock);
        return;
    }
    if (c->out_n && (type == MP_LOOT_SPAWN || type == MP_LOOT_GONE || type == MP_LOOT_TAKE)) {
        OutMsg *last = &c->out_q[(c->out_head + c->out_n - 1) % OUT_Q];
        if (last->type == type && last->n + n < MP_MSG_MAX) {
            uint8_t *batch = realloc(last->data, last->n + n);
            if (batch) {
                memcpy(batch + last->n, body, n);
                last->data = batch;
                last->n += n;
                plat_mutex_unlock(&c->out_lock);
                return;
            }
        }
    }
    if (droppable && tag && *tag) {
        for (int i = c->out_n - 1; i >= 0; i--) {
            OutMsg *slot = &c->out_q[(c->out_head + i) % OUT_Q];
            if (!slot->droppable) break;
            if (slot->type == type && mp_name_eq(slot->tag, tag)) {
                uint8_t *copy = n ? malloc(n) : NULL;
                if (!n || copy) {
                    if (n) memcpy(copy, body, n);
                    free(slot->data);
                    slot->data = copy;
                    slot->n = n;
                }
                plat_mutex_unlock(&c->out_lock);
                return;
            }
        }
        if (c->out_n >= OUT_Q - 8) {
            plat_mutex_unlock(&c->out_lock);
            return;   // leave headroom for reliable control/party/item messages
        }
    }
    if (c->out_n >= OUT_Q) {
        c->out_stop = 1;
        plat_cond_signal(&c->out_wake);
        plat_mutex_unlock(&c->out_lock);
        plat_tcp_shutdown(c->s);
        return;
    }
    uint8_t *copy = n ? malloc(n) : NULL;
    if (n && !copy) {
        plat_mutex_unlock(&c->out_lock);
        return;
    }
    if (n) memcpy(copy, body, n);
    OutMsg *slot = &c->out_q[(c->out_head + c->out_n) % OUT_Q];
    slot->data = copy, slot->n = n, slot->type = type, slot->droppable = (uint8_t)droppable;
    if (tag) snprintf(slot->tag, sizeof slot->tag, "%s", tag);
    else slot->tag[0] = 0;
    c->out_n++;
    plat_cond_signal(&c->out_wake);
    plat_mutex_unlock(&c->out_lock);
}

static void reply(Client *c, int type, const MpOut *o) {
    if (!o->bad) enqueue(c, type, o->b, o->n, 0, NULL);
}

static void refuse(Client *c, const char *why) { enqueue(c, MP_REFUSED, why, strlen(why), 0, NULL); }

static void send_players(void) {
    MpOut o = {0};
    int n = 0;
    for (int i = 0; i < CLIENTS; i++) n += clients[i] != NULL;
    mp_put_u8(&o, n);
    for (int i = 0; i < CLIENTS; i++)
        if (clients[i]) mp_put_str(&o, clients[i]->me.name), mp_put_u8(&o, clients[i]->mode), mp_put_u8(&o, clients[i]->party >= 0);
    for (int i = 0; i < CLIENTS; i++)
        if (clients[i]) reply(clients[i], MP_ONLINE, &o);
}

static void peer_pose(MpOut *o, const Client *from) {
    mp_put_str(o, from->me.name);
    mp_pose_put(o, &from->pose);
}

static void replay_pose(Client *to, const Client *from, uint64_t now) {
    if (from->map && now - from->pose_at < MP_PEER_NS) {
        MpOut o = {0};
        peer_pose(&o, from);
        reply(to, MP_PEER, &o);
    }
}

static void send_party(int k) {
    MpOut o = {0};
    mp_party_put(&o, &parties[k]);
    for (int i = 0; i < parties[k].n; i++) {
        Client *c = by_name(parties[k].m[i].name);
        if (c) reply(c, MP_PARTY, &o);
    }
}

static void send_no_party(Client *c) {
    MpOut o = {0};
    mp_party_put(&o, NULL);
    reply(c, MP_PARTY, &o);
}

// One line in the log for every character whose holder or claimant changed (mp_party_change says why), and the event
// that changed it: the relay is where every change of hands happens, so each is said once, here.
static void roster_said(const MpParty *before, const MpParty *after, const char *event) {
    char line[320];
    if (after->n < 2) return;   // a party of one has ended
    for (int ch = 0; ch < mp_chars(after->mode); ch++)
        if (mp_party_change(before, after, ch, line, sizeof line)) rt_log("mp: party of %s: %s (%s)", after->m[0].name, line, event);
}

// 1 when the members see a different roster: a holder or a share changed (claims and settling are the relay's own).
static int roster_moved(const MpParty *a, const MpParty *b) {
    if (memcmp(a->owner, b->owner, sizeof a->owner)) return 1;
    for (int i = 0; i < a->n; i++)
        if (a->m[i].share != b->m[i].share) return 1;
    return 0;
}

// Which members of party k have games changing their party now (mp_settling, from their reports), set on the roster.
// A member whose game has settled gets the characters held or claimed through the change placed again
// (mp_party_settling): one its game still lacks goes to a member whose game has it. Called before every state report
// and by the clock, so that happens within CLOCK_MS of the settling time running out, also while no game reports.
static void party_settling(int k, uint64_t now) {
    MpParty *p = &parties[k], before = *p;
    char event[200];
    int n = 0;
    for (int i = 0; i < p->n; i++) {
        Client *m = by_name(p->m[i].name);
        int on = m && mp_settling(&m->settle, now);
        if (on == p->m[i].settling) continue;
        mp_party_settling(p, i, on);
        if (n >= 0 && n < (int)sizeof event)
            n += snprintf(event + n, sizeof event - (size_t)n, "%s%s's game %s", n ? ", " : "", p->m[i].name,
                          on ? "is changing its party" : "has settled");
    }
    if (!n) return;
    roster_said(&before, p, event);
    if (roster_moved(&before, p)) send_party(k);
}

// The relay's clock (CLOCK_MS): settling times run out without a message to say so.
static void clock_main(void *arg) {
    (void)arg;
    plat_mutex_lock(&lock);
    while (!__atomic_load_n(&relay_stop, __ATOMIC_ACQUIRE)) {
        plat_cond_wait_ms(&clock_wake, &lock, CLOCK_MS);
        if (__atomic_load_n(&relay_stop, __ATOMIC_ACQUIRE)) break;
        uint64_t now = plat_now_ns();
        for (int k = 0; k < CLIENTS / 2; k++)
            if (party_used[k] && parties[k].n > 1) party_settling(k, now);
    }
    plat_mutex_unlock(&lock);
}

static void clear_invite(Client *c) {
    c->invite[0] = 0;
    MpOut o = {0};
    mp_put_str(&o, "");
    reply(c, MP_INVITED, &o);
}

static void loot_reply(Client *c, int type, const MpLoot *drop) {
    MpOut out = {0};
    mp_loot_put(&out, type, drop);
    reply(c, type, &out);
}

static void discard_loot(LiveLoot **link) {
    LiveLoot *loot = *link;
    *link = loot->next;
    if (!*link) loot_tail = link;
    free(loot);
    loot_n--;
}

static void loot_membership(Client *c) {
    LiveLoot **link = &live_loot;
    while (*link) {
        LiveLoot *loot = *link;
        int present = (loot->copies & c->client_bit) != 0;
        int eligible = loot->party == c->party && loot->drop.map == c->map;
        if (eligible && !present) {
            loot->copies |= c->client_bit;
            loot_reply(c, MP_LOOT_SPAWN, &loot->drop);
        } else if (!eligible && present) {
            loot->copies &= ~c->client_bit;
            loot_reply(c, MP_LOOT_GONE, &loot->drop);
        }
        if (loot->copies) link = &loot->next;
        else discard_loot(link);
    }
}

static void clear_refs(const char *name) {
    for (int i = 0; i < CLIENTS; i++) {
        if (!clients[i]) continue;
        if (mp_name_eq(clients[i]->invite, name)) clear_invite(clients[i]);
        if (clients[i]->offer.want >= 0 && mp_name_eq(clients[i]->offer.from, name)) clients[i]->offer.want = -1;
    }
}

// c leaves its party; a party left with one player ends.
static void leave_party(Client *c) {
    int k = c->party;
    if (k < 0) return;
    MpParty *p = &parties[k], before = *p;
    char event[64];
    snprintf(event, sizeof event, "%s left", c->me.name);
    mp_party_leave(p, mp_party_find(p, c->me.name));
    roster_said(&before, p, event);
    c->party = -1, c->offer.want = -1;
    loot_membership(c);
    clear_refs(c->me.name);
    if (p->n <= 1) {
        Client *last = p->n == 1 ? by_name(p->m[0].name) : NULL;
        if (last) {
            last->party = -1, last->offer.want = -1;
            loot_membership(last);
            clear_refs(last->me.name);
            send_no_party(last);
        }
        party_used[k] = 0;
    } else {
        send_party(k);
    }
}

static const char *invite(Client *c, const char *name) {
    Client *t = by_name(name);
    if (!t || t == c) return "no such player";
    if (t->mode != c->mode) return "that player is in the other game (Future Redeemed or not)";
    if (t->aoc_mask != c->aoc_mask) return "that player has different add-on packs";
    if (t->party >= 0) return "that player is in a party";
    if (c->party >= 0 && !mp_name_eq(parties[c->party].m[0].name, c->me.name)) return "only the leader invites";
    if (c->party >= 0 && parties[c->party].n == MP_PLAYERS) return "the party is full";
    snprintf(t->invite, sizeof t->invite, "%s", c->me.name);
    MpOut o = {0};
    mp_put_str(&o, c->me.name);
    reply(t, MP_INVITED, &o);
    return NULL;
}

static const char *accept(Client *c, const char *name) {
    Client *from = by_name(name);
    if (!*c->invite || !mp_name_eq(c->invite, name) || !from) return "no invitation from that player";
    if (c->party >= 0) return "leave your party first";
    if (c->me.busy) return "not during a battle";
    int k = from->party;
    if (k >= 0 && (!mp_name_eq(parties[k].m[0].name, from->me.name) || parties[k].n == MP_PLAYERS))
        return "that party has changed; ask for a new invitation";
    int started = k < 0;
    if (started) {   // the inviter had no party: this starts one, with them leading
        for (k = 0; k < CLIENTS / 2 && party_used[k]; k++) {}
        if (k == CLIENTS / 2) return "the relay is full";
        party_used[k] = 1;
        mp_party_new(&parties[k], from->mode, &from->me);
        from->me.wants = 0;   // claimed now
        from->party = k;
        from->invite[0] = 0;
    }
    MpParty before = parties[k];
    for (int ch = 0; started && ch < MP_CHARS; ch++)
        if (before.owner[ch] < 0) before.claim[ch] = -1;   // so the log says the leader's claims on characters away
    char event[64];
    snprintf(event, sizeof event, "%s joined", c->me.name);
    mp_party_join(&parties[k], &c->me);
    c->me.wants = 0;   // claimed now
    roster_said(&before, &parties[k], event);
    c->party = k, c->invite[0] = 0;
    clear_refs(c->me.name);
    if (parties[k].n == MP_PLAYERS) {
        for (int i = 0; i < CLIENTS; i++)
            if (clients[i] && mp_name_eq(clients[i]->invite, from->me.name)) clear_invite(clients[i]);
    }
    send_party(k);
    loot_membership(c);
    uint64_t now = plat_now_ns();
    for (int i = 0; i < parties[k].n; i++) {
        Client *member = by_name(parties[k].m[i].name);
        if (member && member->map != c->map) {
            replay_pose(c, member, now);
            replay_pose(member, c, now);
        }
    }
    send_players();
    return NULL;
}

static const char *ask_trade(Client *c, int want, int give) {
    MpParty *p = c->party >= 0 ? &parties[c->party] : NULL;
    int me = p ? mp_party_find(p, c->me.name) : -1, n = p ? mp_chars(p->mode) : 0;
    if (!p && want >= 0 && want < mp_chars(c->mode) && give == -1) {
        // In no party: a want, which the party this player starts or joins next gives them at once where it can
        // (mp_party_new, mp_party_join). The tests tell their XC3_MP_TRADE wants so before inviting or accepting.
        c->me.wants |= (uint8_t)(1u << want);
        return NULL;
    }
    if (!p || me < 0) return "not in a party";
    if (want >= 0 && want < n && p->owner[want] < 0 && give == -1) {
        // A character no member's game has now: asking for it claims it, so it is this player's whenever the story
        // brings it back (mp_party_reserve). Nobody else is asked; one that another member claims stays theirs.
        static char why[96];
        MpParty before = *p;
        char event[64];
        if (!mp_party_reserve(p, me, want)) {
            int u = p->claim[want];
            if (u >= 0 && u < p->n && u != me)
                snprintf(why, sizeof why, "%s claims %s: ask them for it when it is in the party", p->m[u].name, mp_char_name(p->mode, want));
            else
                snprintf(why, sizeof why, "%s is changing hands: ask again in a moment", mp_char_name(p->mode, want));
            return why;
        }
        snprintf(event, sizeof event, "%s asked for %s", c->me.name, mp_char_name(p->mode, want));
        roster_said(&before, p, event);
        return NULL;
    }
    if (want < 0 || want >= n || p->owner[want] < 0 || p->owner[want] == me || give < -1 || give >= n ||
        (give >= 0 && p->owner[give] != me))
        return "not a trade of characters you and another member hold";
    int holder = p->owner[want];
    if (c->me.busy || p->m[holder].busy) return "not during a battle";
    if (!(p->m[me].has >> want & 1) || (give >= 0 && !(p->m[holder].has >> give & 1)))
        return "that member's save does not have that character";
    Client *t = by_name(p->m[holder].name);
    if (!t) return "that player is not connected";
    snprintf(t->offer.from, sizeof t->offer.from, "%s", c->me.name);
    t->offer.want = want, t->offer.give = give;
    MpOut o = {0};
    mp_put_str(&o, c->me.name), mp_put_u8(&o, want), mp_put_u8(&o, give);
    reply(t, MP_OFFER, &o);
    return NULL;
}

static const char *answer_trade(Client *c, const char *from, int want, int give, int decline) {
    MpParty *p = c->party >= 0 ? &parties[c->party] : NULL;
    if (!p || c->offer.want < 0 || !mp_name_eq(c->offer.from, from) || c->offer.want != want || c->offer.give != give) return "no such trade was asked";
    if (decline) {
        c->offer.want = -1;
        MpOut o = {0};
        mp_put_str(&o, ""), mp_put_u8(&o, 0), mp_put_u8(&o, -1);
        reply(c, MP_OFFER, &o);
        return NULL;
    }
    MpParty before = *p;
    char event[96];
    if (give >= 0) snprintf(event, sizeof event, "%s traded %s to %s for %s", c->me.name, mp_char_name(p->mode, want), from, mp_char_name(p->mode, give));
    else snprintf(event, sizeof event, "%s gave %s to %s", c->me.name, mp_char_name(p->mode, want), from);
    if (!mp_party_trade(p, mp_party_find(p, c->me.name), want, mp_party_find(p, from), give))
        return "the trade no longer fits (a battle, or the characters changed hands)";
    roster_said(&before, p, event);
    c->offer.want = -1;
    send_party(c->party);
    return NULL;
}

static void notify_decline(Client *c, const char *from, const char *what) {
    Client *sender = by_name(from);
    if (sender) {
        char message[96];
        snprintf(message, sizeof message, "%s declined your %s", c->me.name, what);
        refuse(sender, message);
    }
}

static void set_state(Client *c, int current, int busy, int has) {
    has &= (1 << mp_chars(c->mode)) - 1;
    uint64_t now = plat_now_ns();
    mp_settle_has(&c->settle, (unsigned)has, now);
    c->me.current = (int8_t)current, c->me.busy = (uint8_t)busy, c->me.has = (uint8_t)has;
    if (c->party < 0) return;
    party_settling(c->party, now);   // first: a change of party starts this game's settling, and others' may have run out
    MpParty *p = &parties[c->party];
    int i = mp_party_find(p, c->me.name);
    if (i < 0) return;
    MpMember *m = &p->m[i];
    if (m->current == current && m->busy == busy && m->has == has) return;   // keepalive with no change
    MpParty before = *p;
    char event[160];
    int n = snprintf(event, sizeof event, "%s", c->me.name);
    if (m->has != has) {
        n += snprintf(event + n, sizeof event - (size_t)n, "'s game has");
        for (int ch = 0; ch < mp_chars(p->mode) && n < (int)sizeof event; ch++)
            if (has >> ch & 1) n += snprintf(event + n, sizeof event - (size_t)n, " %s", mp_char_name(p->mode, ch));
        if (n < (int)sizeof event) snprintf(event + n, sizeof event - (size_t)n, "%s in its party now", has ? "" : " nobody");
    }
    else snprintf(event + n, sizeof event - (size_t)n, m->busy && !busy ? "'s battle ended" : busy && !m->busy ? "'s battle began" : " controls %s now",
                  current >= 0 ? mp_char_name(p->mode, current) : "nobody");
    m->current = (int8_t)current, m->busy = (uint8_t)busy;
    if (m->has != has) mp_party_has(p, i, (unsigned)has);
    else mp_party_settle(p);   // characters held back by battle or in hand may move now
    roster_said(&before, p, event);
    send_party(c->party);
}

static void relay_motion(Client *from, MpIn *in, uint64_t now);

static void handle_pose(Client *c, const uint8_t *body, size_t n) {
    MpIn in = {body, body ? body + n : NULL, 0};
    MpPose pose;
    MpOut snapshot = {0};
    if (!mp_pose_get(&pose, &in) || n > sizeof snapshot.b - strlen(c->me.name) - 1) return;
    plat_mutex_lock(&lock);
    uint32_t old_map = c->map;
    int changed = old_map != pose.map;
    int merged = mp_pose_keep_motion(&pose, &c->pose);
    MpOut absent = {0};
    if (changed && old_map) {
        static const MpPose unloaded;
        mp_put_str(&absent, c->me.name);
        mp_pose_put(&absent, &unloaded);
    }
    c->map = pose.map;
    if (changed) loot_membership(c);
    c->pose = pose;
    c->pose_at = plat_now_ns();
    mp_settle_pose(&c->settle, pose.map, pose.story, pose.event[0] ? pose.event_id : 0, c->pose_at);
    if (c->map) {
        if (merged) peer_pose(&snapshot, c);
        else {
            mp_put_str(&snapshot, c->me.name);
            memcpy(snapshot.b + snapshot.n, body, n);
            snapshot.n += n;
        }
    }
    for (int i = 0; i < CLIENTS; i++) {
        Client *to = clients[i];
        if (!to || to == c || to->mode != c->mode || to->aoc_mask != c->aoc_mask) continue;
        int party = c->party >= 0 && to->party == c->party;
        if (absent.n && (party ? !c->map : to->map == old_map)) reply(to, MP_PEER, &absent);
        if (c->map && (party || to->map == c->map))
            enqueue(to, MP_PEER, snapshot.b, snapshot.n, 0, NULL);
        if (changed && c->map && to->map == c->map && !party) replay_pose(c, to, c->pose_at);
    }
    MpIn pending;
    if (mp_motion_resume(&c->pending_motion, &pose, &pending)) relay_motion(c, &pending, c->pose_at);
    plat_mutex_unlock(&lock);
}

// UDP carries only replaceable movement for a TCP-established pose. Preserve the same view for TCP-only observers.
static void relay_motion(Client *from, MpIn *in, uint64_t now) {
    const uint8_t *body = in->p;
    size_t n = (size_t)(in->end - body);
    MpIn original = *in;
    if (!from->map || !mp_motion_get(&from->pose, in)) {
        mp_motion_defer(&from->pending_motion, from->pose.baseline ? &from->pose : NULL, original, now);
        return;
    }
    from->pose_at = now;
    MpOut packet = {0};
    mp_put_u8(&packet, MP_PEER_MOTION);
    packet.n += MP_UDP_COOKIE;
    mp_put_str(&packet, from->me.name);
    if (packet.n + n > MP_UDP_LIMIT) return;
    memcpy(packet.b + packet.n, body, n);
    packet.n += n;
    for (int i = 0; i < CLIENTS; i++) {
        Client *to = clients[i];
        if (!to || to == from || to->mode != from->mode || to->aoc_mask != from->aoc_mask ||
            (to->map != from->map && (from->party < 0 || to->party != from->party))) continue;
        if (to->udp_ready && now - to->probe_at < 1000000000ull) {
            memcpy(packet.b + 1, to->cookie, MP_UDP_COOKIE);
            if (plat_udp_send(udp_sock, &to->endpoint, packet.b, packet.n)) {
                to->motion_sent++;
                continue;
            }
        }
        enqueue(to, MP_PEER_MOTION, packet.b + 1 + MP_UDP_COOKIE, packet.n - 1 - MP_UDP_COOKIE, 1, from->me.name);
    }
}

static void udp_main(void *arg) {
    PlatSock s = (PlatSock)(intptr_t)arg;
    uint8_t packet[MP_UDP_LIMIT + 1];
    while (!__atomic_load_n(&relay_stop, __ATOMIC_ACQUIRE)) {
        PlatUdpAddress address;
        long n = plat_udp_recv(s, &address, packet, sizeof packet);
        if (n < 0) break;
        if (n < 1 + MP_UDP_COOKIE || n > MP_UDP_LIMIT) continue;
        plat_mutex_lock(&lock);
        for (int i = 0; i < CLIENTS; i++) {
            Client *c = clients[i];
            if (!c || !c->udp_offered || memcmp(packet + 1, c->cookie, MP_UDP_COOKIE)) continue;
            uint64_t now = plat_now_ns();
            MpIn in = {packet + 1 + MP_UDP_COOKIE, packet + n, 0};
            if (packet[0] == MP_UDP_PROBE) {
                uint32_t probe = mp_get_u32(&in);
                if (!mp_get_done(&in) || (int32_t)(probe - c->probe) <= 0) break;
                if (c->probe_at && !plat_udp_same_address(&address, &c->endpoint) && now - c->probe_at < 1000000000ull) break;
                c->endpoint = address;
                c->probe = probe;
                c->probe_at = now;
                MpOut reply = {0};
                memcpy(reply.b, packet, n);
                reply.n = (size_t)n;
                mp_put_u32(&reply, c->motion_sent);
                mp_put_u32(&reply, c->motion_received);
                mp_put_u32(&reply, (uint32_t)(now / 1000000));
                plat_udp_send(s, &address, reply.b, reply.n);
            } else if (packet[0] == MP_MOTION && c->probe_at && now - c->probe_at < 1000000000ull && plat_udp_same_address(&address, &c->endpoint)) {
                c->motion_received++;
                relay_motion(c, &in, now);
            }
            break;
        }
        plat_mutex_unlock(&lock);
    }
}

static void handle_loot(Client *c, int type, MpIn *in) {
    MpLoot drop;
    if (c->party < 0 || !mp_loot_get(&drop, type, in) || !mp_get_done(in)) return;
    if (type == MP_LOOT_SPAWN) {
        if (drop.key || drop.map != c->map || loot_n >= LOOT_MAX) return;
        LiveLoot *loot = malloc(sizeof *loot);
        if (!loot) {
            plat_tcp_shutdown(c->s);
            return;
        }
        loot_n++;
        if (!++next_loot_key) ++next_loot_key;
        drop.key = next_loot_key;
        *loot = (LiveLoot){.party = c->party, .drop = drop};
        *loot_tail = loot;
        loot_tail = &loot->next;
        for (int i = 0; i < CLIENTS; i++) {
            Client *to = clients[i];
            if (to && to->party == c->party && to->map == drop.map) {
                loot->copies |= to->client_bit;
                loot_reply(to, type, &drop);
            }
        }
        return;
    }
    LiveLoot **link = &live_loot;
    while (*link && (*link)->drop.key != drop.key) link = &(*link)->next;
    LiveLoot *loot = *link;
    if (!loot || !(loot->copies & c->client_bit)) return;
    if (type == MP_LOOT_GONE) {
        loot->copies &= ~c->client_bit;
        if (loot->copies) return;
    } else {
        int gold = loot->drop.flags & 1;
        if (drop.count != loot->drop.count && (gold || drop.count != 2)) return;
        loot->drop.count = drop.count;
        for (int i = 0; i < CLIENTS; i++)
            if (clients[i] && clients[i]->party == c->party) loot_reply(clients[i], MP_LOOT_TAKE, &loot->drop);
    }
    discard_loot(link);
}

static void handle(Client *c, int type, MpIn *in) {
    char name[MP_NAME];
    const char *why = NULL;
    if (type == MP_MOTION) {
        relay_motion(c, in, plat_now_ns());
    } else if (type == MP_UDP_PROBE) {
        int ready = mp_get_u8(in);
        if (mp_get_done(in) && ready <= 1) {
            c->udp_ready = ready && c->probe_at;
        }
    } else if (type == MP_STATE) {
        int cur = mp_get_i8(in), busy = mp_get_u8(in), has = mp_get_u8(in);
        uint32_t sent = mp_get_u32(in);
        if (mp_get_done(in) && cur >= -1 && cur < mp_chars(c->mode) && busy <= 1) {
            MpOut pong = {0};
            mp_put_u32(&pong, sent);
            mp_put_u32(&pong, (uint32_t)(plat_now_ns() / 1000000));
            set_state(c, cur, busy, has);
            reply(c, MP_PING, &pong);
        }
    } else if (type == MP_INVITE || type == MP_ACCEPT) {
        mp_get_str(in, name);
        if (mp_get_done(in)) why = type == MP_INVITE ? invite(c, name) : accept(c, name);
    } else if (type == MP_INVITED) {
        mp_get_str(in, name);
        if (mp_get_done(in) && name[0] && mp_name_eq(name, c->invite)) {
            clear_invite(c);
            notify_decline(c, name, "invitation");
        }
    } else if (type == MP_LEAVE) {
        if (!mp_get_done(in)) return;
        if (c->party < 0) why = "not in a party";
        else if (c->me.busy) why = "not during a battle";
        else leave_party(c), send_no_party(c), send_players();
    } else if (type == MP_TRADE) {
        int want = mp_get_u8(in), give = mp_get_i8(in);
        if (mp_get_done(in)) why = ask_trade(c, want, give);
    } else if (type == MP_TRADE_OK || type == MP_OFFER) {
        mp_get_str(in, name);
        int want = mp_get_u8(in), give = mp_get_i8(in);
        if (mp_get_done(in)) {
            why = answer_trade(c, name, want, give, type == MP_OFFER);
            if (!why && type == MP_OFFER) notify_decline(c, name, "trade");
        }
    } else if (type == MP_BUILD) {
        const MpParty *p = c->party >= 0 ? &parties[c->party] : NULL;
        int slot = mp_get_u8(in), chr_id = mp_get_u8(in);
        if (!p || in->bad || slot >= MP_BUILDS || chr_id <= 0 || chr_id > 64 || in->end - in->p != MP_BUILD_DATA ||
            p->owner[slot] != mp_party_find(p, c->me.name))
            return;
        for (int i = 0; i < p->n; i++) {
            Client *to = by_name(p->m[i].name);
            if (to && to != c) enqueue(to, MP_BUILD, in->p - MP_BUILD_HDR, MP_BUILD_HDR + MP_BUILD_DATA, 0, NULL);
        }
    } else if (type == MP_REMATCH || type == MP_DEFEAT || type == MP_TUTORIAL_ACTION || type == MP_TUTORIAL_STEP ||
               type == MP_QUESTS || type == MP_INFO) {
        if (c->party < 0) return;
        const MpParty *party = &parties[c->party];
        MpOut body = {0};
        mp_put_str(&body, c->me.name);
        // Lesson reports, finished quests and the party's Info also go to members on other maps: they keep them for later.
        int lesson = type == MP_TUTORIAL_ACTION || type == MP_TUTORIAL_STEP || type == MP_QUESTS || type == MP_INFO;
        if (type == MP_QUESTS) {
            static MpQuests quests;
            if (!mp_quests_get(&quests, in)) return;
            mp_quests_put(&body, &quests);
        }
        else if (type == MP_INFO) {
            static MpInfo info;
            if (!mp_info_get(&info, in)) return;
            mp_info_put(&body, &info);
        }
        else if (type == MP_TUTORIAL_STEP) {
            MpTutorialStep passed;
            if (!mp_tutorial_step_get(&passed, in)) return;
            mp_tutorial_step_put(&body, &passed);
        }
        else if (type == MP_TUTORIAL_ACTION) {
            MpTutorialAction action;
            if (!mp_tutorial_action_get(&action, in) || action.map != c->map || party->owner[action.slot] != mp_party_find(party, c->me.name)) return;
            mp_tutorial_action_put(&body, &action);
        }
        else {
            MpEncounter event = {0};
            if (!mp_encounter_get(&event, type, in) || event.map != c->map) return;
            mp_encounter_put(&body, &event);
        }
        for (int index = 0; index < party->n; index++) {
            Client *to = by_name(party->m[index].name);
            if (to && to != c && (lesson || to->map == c->map)) reply(to, type, &body);
        }
    } else if (type == MP_LOOT_SPAWN || type == MP_LOOT_TAKE || type == MP_LOOT_GONE) {
        handle_loot(c, type, in);
    } else if (type == MP_ITEM) {
        const MpParty *p = c->party >= 0 ? &parties[c->party] : NULL;
        int kind = mp_get_u8(in);
        int id_lo = mp_get_u8(in), id_hi = mp_get_u8(in);
        uint32_t cnt = mp_get_u32(in);
        if (!p || !mp_get_done(in) || kind > MP_ITEM_FR_CYL || !cnt) return;
        MpOut o = {0};
        mp_put_str(&o, c->me.name);
        mp_put_u8(&o, kind), mp_put_u8(&o, id_lo), mp_put_u8(&o, id_hi);
        mp_put_u32(&o, cnt);
        for (int i = 0; i < p->n; i++) {
            Client *to = by_name(p->m[i].name);
            if (to && to != c) reply(to, MP_ITEM, &o);
        }
    }
    if (why) refuse(c, why);
}

static int valid_name(const char *s) {
    size_t n = strlen(s);
    if (!n || (unsigned char)s[0] <= ' ' || (unsigned char)s[n - 1] <= ' ') return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < 0x20 || (unsigned char)s[i] == 0x7f) return 0;
    return 1;
}

// MP_HELLO into c; "" when it may join, else the reason.
static const char *hello(Client *c, const uint8_t *b, size_t n) {
    MpIn in = {b, b ? b + n : NULL, 0};
    char pass[MP_NAME];
    int version = mp_get_u8(&in);
    version |= mp_get_u8(&in) << 8;
    int gver = mp_get_u8(&in);
    gver |= mp_get_u8(&in) << 8;
    c->aoc_mask = mp_get_u32(&in);
    c->mode = mp_get_u8(&in);
    c->me.has = (uint8_t)mp_get_u8(&in);
    mp_get_str(&in, c->me.name);
    mp_get_str(&in, pass);
    if (!mp_get_done(&in)) return "not an XC3 multiplayer client";
    if (version != MP_VERSION) return "Multiplayer versions differ. Update all clients and the relay to the same build.";
    if (gver != MP_GAME_VERSION) return "this relay requires XC3 3.0.0";
    if (strcmp(pass, password)) return "wrong password";
    if (c->mode >= MP_MODES) return "unknown game mode";
    if (!c->me.name[0]) return "no name";
    if (!valid_name(c->me.name)) return "invalid name";
    c->me.has &= (uint8_t)((1 << mp_chars(c->mode)) - 1);
    if (by_name(c->me.name)) return "that name is taken";
    for (int i = 0; i < CLIENTS; i++)
        if (!clients[i]) {
            clients[i] = c;
            c->client_bit = 1u << i;
            return "";
        }
    return "the relay is full";
}

static void client_main(void *arg) {
    Client *c = arg;
    uint8_t *buf = NULL;
    size_t cap = 0, n;
    int type = mp_recv(c->s, &buf, &cap, &n);
    c->party = -1, c->me.current = -1, c->offer.want = -1;
    plat_mutex_lock(&lock);
    const char *why = type == MP_HELLO ? hello(c, buf, n) : "not an XC3 multiplayer client";
    if (!*why) {
        c->writer = plat_thread_new_ex(writer_main, c, "mp writer", CLIENT_STACK);
        if (!c->writer) {
            for (int i = 0; i < CLIENTS; i++)
                if (clients[i] == c) clients[i] = NULL;
            why = "the relay could not start a writer";
        } else {
            rt_log("mp: %s joined from %s", c->me.name, c->peer);
            c->udp_offered = udp_thread && plat_random(c->cookie, sizeof c->cookie);
            enqueue(c, MP_WELCOME, c->cookie, c->udp_offered ? sizeof c->cookie : 0, 0, NULL);
            send_players();
        }
    }
    plat_mutex_unlock(&lock);
    if (*why) {
        rt_log("mp: refused %s: %s", c->peer, why);
        if (type > 0) mp_send(c->s, MP_REJECT, why, strlen(why));
    } else {
        plat_tcp_recv_timeout(c->s, RECV_TIMEOUT_MS);   // clients send their state every 5 s at least
    }
    while (!*why && (type = mp_recv(c->s, &buf, &cap, &n)) > 0) {
        if (type == MP_POSE) {
            handle_pose(c, buf, n);
            continue;
        }
        MpIn in = {buf, buf ? buf + n : NULL, 0};
        plat_mutex_lock(&lock);
        handle(c, type, &in);
        plat_mutex_unlock(&lock);
    }
    plat_mutex_lock(&lock);
    if (!*why) {
        rt_log("mp: %s left", c->me.name);
        leave_party(c);   // even in a battle: its characters go to the others at once
        clear_refs(c->me.name);
        for (int i = 0; i < CLIENTS; i++)
            if (clients[i] == c) clients[i] = NULL;
        send_players();
    }
    plat_mutex_unlock(&lock);
    plat_tcp_shutdown(c->s);
    if (c->writer) {
        plat_mutex_lock(&c->out_lock);
        c->out_stop = 1;
        plat_cond_signal(&c->out_wake);
        plat_mutex_unlock(&c->out_lock);
        plat_thread_join(c->writer);
        while (c->out_n > 0) {
            free(c->out_q[c->out_head].data);
            c->out_head = (c->out_head + 1) % OUT_Q;
            c->out_n--;
        }
    }
    plat_mutex_lock(&lock);
    plat_tcp_close(c->s);
    for (int i = 0; i < pending; i++) {
        if (connections[i] == c) {
            connections[i] = connections[--pending];
            break;
        }
    }
    if (!pending) plat_cond_signal(&drained);
    plat_mutex_unlock(&lock);
    free(buf);
    free(c);
}

static void accept_main(void *arg) {
    PlatSock ls = (PlatSock)(intptr_t)arg;
    while (!__atomic_load_n(&relay_stop, __ATOMIC_ACQUIRE)) {
        char peer[64] = "";
        PlatSock s = plat_tcp_accept(ls, peer, sizeof peer);
        if (s == PLAT_SOCK_NONE) {
            if (__atomic_load_n(&relay_stop, __ATOMIC_ACQUIRE)) break;
            plat_sleep_ms(100);
            continue;
        }
        Client *c = calloc(1, sizeof *c);
        if (c) {
            c->s = s;
            plat_mutex_init(&c->out_lock);
            plat_cond_init(&c->out_wake);
            snprintf(c->peer, sizeof c->peer, "%s", peer);
            plat_tcp_recv_timeout(s, HELLO_TIMEOUT_MS);   // until its hello; longer once it has joined
            plat_tcp_send_timeout(s, SEND_TIMEOUT_MS);
            c->hello_by = plat_now_ns() + HELLO_TIMEOUT_MS * 1000000ull;
            plat_mutex_lock(&lock);
            for (int i = 0; i < pending; i++)   // the timeout is per read: a hello trickling in must not keep a place
                if (!connections[i]->writer && c->hello_by - HELLO_TIMEOUT_MS * 1000000ull > connections[i]->hello_by) plat_tcp_shutdown(connections[i]->s);
            int started = !__atomic_load_n(&relay_stop, __ATOMIC_ACQUIRE) && pending < PENDING_MAX && plat_thread_spawn(client_main, c, "mp client", CLIENT_STACK);
            if (started) connections[pending++] = c;
            plat_mutex_unlock(&lock);
            if (started) continue;
            free(c);
        }
        plat_tcp_close(s);
    }
}

int mp_relay_start(uint16_t port, const char *pass) {
    plat_mutex_lock(&lock);
    if (accept_thread) {
        plat_mutex_unlock(&lock);
        return 0;
    }
    mp_copy_str(password, sizeof password, pass ? pass : "");
    PlatSock ls = plat_tcp_listen(port);
    if (ls == PLAT_SOCK_NONE) {
        plat_mutex_unlock(&lock);
        return 0;
    }
    __atomic_store_n(&relay_stop, 0, __ATOMIC_RELEASE);
    PlatThread *th = plat_thread_new(accept_main, (void *)(intptr_t)ls, "mp accept");
    if (!th) {
        plat_tcp_close(ls);
        plat_mutex_unlock(&lock);
        return 0;
    }
    listen_sock = ls;
    accept_thread = th;
    udp_sock = plat_udp_listen(port);
    if (udp_sock != PLAT_SOCK_NONE) {
        udp_thread = plat_thread_new(udp_main, (void *)(intptr_t)udp_sock, "mp relay motion");
        if (!udp_thread) plat_tcp_close(udp_sock), udp_sock = PLAT_SOCK_NONE;
    }
    // Without the clock a settled game's characters are placed again at the next state report (every 5 s at most).
    clock_thread = plat_thread_new(clock_main, NULL, "mp relay clock");
    plat_mutex_unlock(&lock);
    return 1;
}

void mp_relay_stop(void) {
    plat_mutex_lock(&lock);
    if (!accept_thread || __atomic_exchange_n(&relay_stop, 1, __ATOMIC_ACQ_REL)) {
        plat_mutex_unlock(&lock);
        return;
    }
    PlatSock ls = listen_sock;
    PlatThread *th = accept_thread, *clock = clock_thread;
    listen_sock = PLAT_SOCK_NONE;
    clock_thread = NULL;
    for (int i = 0; i < pending; i++) plat_tcp_shutdown(connections[i]->s);
    plat_cond_broadcast(&clock_wake);   // relay_stop is set under the lock: the clock sees it on waking
    plat_mutex_unlock(&lock);
    if (clock) plat_thread_join(clock);
    // A thread entering accept just after cancellation still needs to be woken before the handle is closed.
    do {
        plat_tcp_shutdown(ls);
    } while (!plat_thread_join_ns(th, 100000000));
    plat_tcp_close(ls);
    if (udp_thread) plat_thread_join(udp_thread);
    plat_mutex_lock(&lock);
    while (pending) plat_cond_wait(&drained, &lock);
    accept_thread = NULL;
    udp_thread = NULL;
    if (udp_sock != PLAT_SOCK_NONE) plat_tcp_close(udp_sock), udp_sock = PLAT_SOCK_NONE;
    plat_mutex_unlock(&lock);
}

int mp_relay_main(void) {
    int port = cfg_int("XC3_MP_PORT");
    if (port <= 0 || port > 65535) port = MP_PORT;
    if (!mp_relay_start((uint16_t)port, cfg_value("XC3_MP_PASSWORD"))) {
        rt_log("mp: cannot listen on TCP port %d", port);
        return 1;
    }
    rt_log("mp: relay on %s port %d%s", udp_thread ? "TCP and UDP" : "TCP only", port, *cfg_value("XC3_MP_PASSWORD") ? ", with a password" : "");
    for (;;) plat_sleep_ms(60000);
}
