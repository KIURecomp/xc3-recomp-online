// Multiplayer without the game: the party rules (runtime/mp_party.c), the wire format (mp_wire.c), the relay over
// loopback (mp_relay.c), the game's client (mp_client.c) and the MMO keyboard and mouse mapping
// (input_mmo.c). Built and run by mp_check.py.
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "input_mmo.h"
#include "mp.h"
#include "mp_motion.h"

static int mmo_unbind_all;
const char *cfg_get(const char *name) {
    if (mmo_unbind_all && !strncmp(name, "XC3_MMO_BIND_", 13)) return "none";
    return !strcmp(name, "XC3_MMO_BIND_ART_2") ? " key:u ,  key:bogus  " : NULL;   // spaces around comma + invalid entry
}
static char server[32];   // the client's relay, set by relay()
static int host_flag, host_port;
const char *cfg_value(const char *name) {
    return !strcmp(name, "XC3_MP_NAME") ? "Dana" : !strcmp(name, "XC3_MP_SERVER") ? server :
           !strcmp(name, "XC3_MP_PASSWORD") ? "pw" : "";
}
int cfg_int(const char *name) { return !strcmp(name, "XC3_MP_PORT") ? host_port : 0; }
int cfg_bool(const char *name) { return !strcmp(name, "XC3_MP_HOST") ? host_flag : 0; }
void rt_log(const char *fmt, ...) { (void)fmt; }

static int fails;
#define CHECK(c) ((c) ? (void)0 : (void)(printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c), fails++))

enum { NOAH, MIO, EUNIE, TAION, LANZ, SENA, HERO, ALL = 0x7f };

static MpMember member(const char *name, int has, int current) {
    MpMember m = {.has = (uint8_t)has, .current = (int8_t)current};
    snprintf(m.name, sizeof m.name, "%s", name);
    return m;
}

// The holders of the characters, one letter per member index ('-' none), in roster order.
static const char *holders(const MpParty *p) {
    static char s[MP_CHARS + 1];
    for (int c = 0; c < mp_chars(p->mode); c++) s[c] = p->owner[c] < 0 ? '-' : (char)('A' + p->owner[c]);
    s[mp_chars(p->mode)] = 0;
    return s;
}

static void party(void) {
    MpParty p;
    MpMember alice = member("Alice", ALL, NOAH);
    mp_party_new(&p, MP_MODE_BASE, &alice);
    CHECK(!strcmp(holders(&p), "AAAAAAA") && p.m[0].share == 7);

    // Bob controls Lanz: he keeps him, takes Sena to keep the pair, and the hero to make three; Alice keeps Noah
    MpMember bob = member("Bob", ALL, LANZ);
    CHECK(mp_party_join(&p, &bob) == 1 && !strcmp(holders(&p), "AAAABBB"));
    // Carol controls nobody yet: she gets Eunie and Taion whole, and the hero goes to Alice, rather than splitting a pair
    MpMember carol = member("carol", ALL, -1);
    CHECK(mp_party_join(&p, &carol) == 2 && !strcmp(holders(&p), "AACCBBA"));
    CHECK(p.m[0].share == 3 && p.m[1].share == 2 && p.m[2].share == 2 && mp_party_find(&p, "CAROL") == 2);
    // Dave controls Mio, whom Alice does not control: he gets her
    MpMember dave = member("Dave", ALL, MIO);
    CHECK(mp_party_join(&p, &dave) == 3 && !strcmp(holders(&p), "ADCCBBA"));
    // Carol leaves: her pair stays together, with Alice, and Dave gets the hero for his share
    mp_party_leave(&p, 2);
    CHECK(p.n == 3 && !strcmp(p.m[2].name, "Dave") && !strcmp(holders(&p), "ACAABBC"));
    for (int i = 0; i < p.n; i++) CHECK(mp_party_count(&p, i) == p.m[i].share);

    // a member in a battle gives nothing away until it ends
    mp_party_new(&p, MP_MODE_BASE, &alice);
    mp_party_join(&p, &bob);
    p.m[1].busy = 1;
    mp_party_join(&p, &carol);
    CHECK(!strcmp(holders(&p), "AACCBBB"));
    p.m[1].busy = 0;
    mp_party_settle(&p);
    CHECK(!strcmp(holders(&p), "AACCBBA"));

    // trades: a swap keeps the shares, a gift moves one, and settling undoes neither
    CHECK(mp_party_trade(&p, 0, MIO, 2, TAION) && !strcmp(holders(&p), "ACCABBA"));
    CHECK(mp_party_trade(&p, 2, EUNIE, 1, -1) && p.m[2].share == 1 && p.m[1].share == 3);
    mp_party_settle(&p);
    CHECK(!strcmp(holders(&p), "ACBABBA"));
    CHECK(!mp_party_trade(&p, 0, MIO, 1, -1));     // not Alice's
    CHECK(!mp_party_trade(&p, 0, NOAH, 0, -1));    // to herself
    p.m[1].busy = 1;
    CHECK(!mp_party_trade(&p, 0, NOAH, 1, -1));    // Bob is in a battle
    p.m[1].busy = 0;
    p.m[1].has = ALL & ~(1 << NOAH);
    CHECK(!mp_party_trade(&p, 0, NOAH, 1, -1));    // Bob's save has no Noah

    // what a member controls: their current character, else its partner, else their first
    p.m[1].current = NOAH;
    CHECK(mp_party_pick(&p, 1, 0) == EUNIE);
    p.m[1].current = LANZ;
    CHECK(mp_party_pick(&p, 1, 0) == LANZ && mp_party_pick(&p, 1, 1 << LANZ) == SENA);
    CHECK(mp_party_pick(&p, 1, 1 << LANZ | 1 << SENA) == EUNIE);   // an interlink took Lanz and Sena
    CHECK(mp_party_pick(&p, 2, 1 << MIO) == -1);                    // Carol's only one: she spectates

    // a character only a joiner's save has goes to them; Future Redeemed has six and no pairs, so a seventh spectates
    MpMember early = member("Early", ALL & ~(1 << HERO), NOAH);
    mp_party_new(&p, MP_MODE_BASE, &early);
    CHECK(p.owner[HERO] == -1);
    mp_party_join(&p, &bob);
    CHECK(p.owner[HERO] == 1 && mp_party_count(&p, 1) == 3);
    mp_party_new(&p, MP_MODE_FR, &alice);
    for (int i = 1; i < MP_PLAYERS; i++) {
        MpMember m = member("", ALL, -1);
        snprintf(m.name, sizeof m.name, "P%d", i);
        CHECK(mp_party_join(&p, &m) == i);
    }
    CHECK(mp_party_join(&p, &bob) == -1 && !strcmp(mp_char_name(MP_MODE_FR, 0), "Matthew") && mp_partner(MP_MODE_FR, 0) < 0);
    int spectators = 0;
    for (int i = 0; i < p.n; i++) spectators += mp_party_count(&p, i) == 0;
    CHECK(spectators == 1 && mp_partner(MP_MODE_BASE, MIO) == NOAH && mp_partner(MP_MODE_BASE, HERO) < 0);

    // The base game's Hero is AI-only. Everyone gets a playable character up to six players.
    mp_party_new(&p, MP_MODE_BASE, &alice);
    for (int i = 1; i < MP_PLAYERS; i++) {
        MpMember joiner = member("", ALL, -1);
        snprintf(joiner.name, sizeof joiner.name, "P%d", i);
        mp_party_join(&p, &joiner);
        int playing = 0;
        for (int u = 0; u < p.n; u++) playing += mp_party_pick(&p, u, 0) >= 0;
        CHECK(playing == (p.n < 6 ? p.n : 6));
    }

    // the story takes Lanz and the hero from Bob's game: Alice, who has them, holds them
    mp_party_new(&p, MP_MODE_BASE, &alice);
    mp_party_join(&p, &bob);
    mp_party_has(&p, 1, ALL & ~(1 << LANZ | 1 << HERO));
    CHECK(p.owner[LANZ] == 0 && p.owner[HERO] == 0 && p.m[0].share + p.m[1].share == 7);
    for (int i = 0; i < p.n; i++) CHECK(mp_party_count(&p, i) == p.m[i].share);
    mp_party_has(&p, 0, ALL & ~(1 << HERO));   // and from Alice's too: nobody holds the hero
    CHECK(p.owner[HERO] < 0 && p.m[0].share + p.m[1].share == 6);
    mp_party_has(&p, 1, ALL & ~(1 << LANZ));   // the hero is back in Bob's game alone: Bob holds it
    CHECK(p.owner[HERO] == 1 && p.owner[LANZ] == 0);
    for (int i = 0; i < p.n; i++) CHECK(mp_party_count(&p, i) == p.m[i].share);

    // ASCII-only case folding: non-letters must not collide
    CHECK(mp_name_eq("Alice_1", "alice_1") && mp_name_cmp("alice", "Bob") < 0);
    CHECK(!mp_name_eq("@", "`") && !mp_name_eq("[a]", "{a}") && !mp_name_eq("_", "\x7f"));

    // sole provider leaves: phantom shares must not remain
    MpMember solo_a = member("A", 0x03, NOAH), solo_b = member("B", ALL, LANZ);
    mp_party_new(&p, MP_MODE_BASE, &solo_a);
    mp_party_join(&p, &solo_b);
    mp_party_leave(&p, 1);
    CHECK(p.n == 1 && p.m[0].share == 2 && mp_party_count(&p, 0) == 2);

    // Future Redeemed owner[6] must stay -1 across settles and m[0].has must be masked to 6 bits
    mp_party_new(&p, MP_MODE_FR, &alice);
    CHECK(p.owner[6] == -1 && p.m[0].has == 0x3f);
    mp_party_join(&p, &bob);
    CHECK(p.owner[6] == -1);
    mp_party_leave(&p, 1);
    CHECK(p.owner[6] == -1);

    // mismatched-has fairness: capped share (no phantom shares), and pulling up when has-constrained member unlocks chars
    MpMember rich = member("Rich", ALL, -1), poor = member("Poor", 0x01, -1), third = member("Third", ALL, -1);
    mp_party_new(&p, MP_MODE_BASE, &rich);
    mp_party_join(&p, &poor);   // Rich has 6, Poor capped at 1 (has only NOAH)
    CHECK(p.m[0].share == 6 && p.m[1].share == 1 && mp_party_count(&p, 0) == 6 && mp_party_count(&p, 1) == 1);
    mp_party_join(&p, &third);  // Rich 4, Poor 1, Third 2
    CHECK(p.m[0].share == 4 && p.m[1].share == 1 && p.m[2].share == 2);
    for (int i = 0; i < p.n; i++) CHECK(mp_party_count(&p, i) == p.m[i].share);
    mp_party_has(&p, 1, ALL);   // Poor was has-constrained (1 < 7/3 = 2): share pulls up to 2
    CHECK(p.m[1].share == 2 && p.m[0].share + p.m[1].share + p.m[2].share == 7);
    for (int i = 0; i < p.n; i++) CHECK(mp_party_count(&p, i) == p.m[i].share);

    // losing characters when holding all remaining must never underflow share
    mp_party_new(&p, MP_MODE_BASE, &rich);
    mp_party_join(&p, &poor);
    mp_party_has(&p, 0, 0x01);  // Rich loses 6 characters
    CHECK(p.m[0].share + p.m[1].share == 1 && p.m[0].share <= 1 && p.m[1].share <= 1);
    CHECK(mp_party_pick(&p, -1, 0) == -1 && mp_party_pick(&p, 9, 0) == -1);
    CHECK(!mp_party_trade(&p, 0, NOAH, 1, -2));   // cb < -1 rejected

    // gifting a character held over share (share == 0) must not underflow share or steal from a third member unnecessarily
    mp_party_new(&p, MP_MODE_BASE, &rich);
    mp_party_join(&p, &poor);
    mp_party_join(&p, &third);
    p.m[0].share = 0, p.m[1].share = 5, p.m[2].share = 2;   // Poor already has share >= count: Third keeps share 2
    p.owner[NOAH] = 0;
    CHECK(mp_party_trade(&p, 0, NOAH, 1, -1) && p.m[0].share == 0 && p.m[1].share == 5 && p.m[2].share == 2);
    p.m[0].share = 0, p.m[1].share = 0, p.m[2].share = 7;   // Poor has share 0, needs one from under-share Third
    p.owner[NOAH] = 0;
    CHECK(mp_party_trade(&p, 0, NOAH, 1, -1) && p.m[0].share == 0 && p.m[1].share == 1 && p.m[2].share == 6);
}

static int pose_rejected(const MpPose* pose) {
    MpOut packet = {0};
    MpPose decoded;
    mp_pose_put(&packet, pose);
    MpIn input = {packet.b, packet.b + packet.n, 0};
    return !packet.bad && !mp_pose_get(&decoded, &input);
}

static void wire(void) {
    MpParty p, q;
    MpMember alice = member("Alice", ALL, NOAH), bob = member("Bob", ALL, LANZ);
    mp_party_new(&p, MP_MODE_BASE, &alice);
    mp_party_join(&p, &bob);
    p.m[1].busy = 1;
    MpOut o = {0};
    MpTutorialAction action = {.map = 9, .enemy = 456, .tutorial = 5, .step = 19, .story = 1005, .slot = NOAH, .nth = 2, .home = {1, -2, 3}};
    static const uint8_t widths[] = {0, 1, 5, 6};
    for (unsigned i = 0; i < sizeof widths; i++) {
        action.type = (uint16_t)(10000 + i);
        memset(action.payload, 1, sizeof action.payload);
        mp_tutorial_action_put(&o, &action);
        MpIn packet = {o.b, o.b + o.n, 0};
        MpTutorialAction decoded = {0};
        CHECK(o.n == (size_t)(30 + widths[i]) && mp_tutorial_action_get(&decoded, &packet) && decoded.type == action.type &&
              decoded.map == 9 && decoded.enemy == 456 && decoded.tutorial == 5 && decoded.step == 19 && decoded.story == 1005 &&
              decoded.slot == NOAH && decoded.nth == 2 && decoded.home[1] == -2 && !memcmp(decoded.payload, action.payload, widths[i]));
        packet = (MpIn){o.b, o.b + o.n - 1, 0};
        CHECK(!mp_tutorial_action_get(&decoded, &packet));
        o = (MpOut){0};
    }
    action.type = 10002;
    action.payload[2] = 2;
    mp_tutorial_action_put(&o, &action);
    MpIn invalid_hit = {o.b, o.b + o.n, 0};
    CHECK(!mp_tutorial_action_get(&action, &invalid_hit));
    o = (MpOut){0};
    // A lesson's furthest step passed: u16 lesson, u16 step. No lesson is no report.
    MpTutorialStep step = {.tutorial = 8, .step = MP_LESSON_ENDED}, step_in = {0};
    mp_tutorial_step_put(&o, &step);
    MpIn step_packet = {o.b, o.b + o.n, 0};
    CHECK(o.n == 4 && mp_tutorial_step_get(&step_in, &step_packet) && step_in.tutorial == 8 && step_in.step == MP_LESSON_ENDED);
    step_packet = (MpIn){o.b, o.b + o.n - 1, 0};
    CHECK(!mp_tutorial_step_get(&step_in, &step_packet));   // short
    o = (MpOut){0};
    step.tutorial = 0;
    mp_tutorial_step_put(&o, &step);
    step_packet = (MpIn){o.b, o.b + o.n, 0};
    CHECK(!mp_tutorial_step_get(&step_in, &step_packet));
    o = (MpOut){0};
    mp_party_put(&o, &p);
    MpIn in = {o.b, o.b + o.n, 0};
    CHECK(mp_party_get(&q, &in) && q.n == 2 && q.m[1].busy && q.m[1].current == LANZ && !strcmp(q.m[1].name, "Bob") &&
          !memcmp(q.owner, p.owner, sizeof p.owner));
    in = (MpIn){o.b, o.b + o.n - 1, 0};
    CHECK(!mp_party_get(&q, &in));                 // short
    o.b[o.n - 1] = 5;
    in = (MpIn){o.b, o.b + o.n, 0};
    CHECK(!mp_party_get(&q, &in));                 // a holder who is not a member
    MpOut none = {0};
    mp_party_put(&none, NULL);
    in = (MpIn){none.b, none.b + none.n, 0};
    CHECK(mp_party_get(&q, &in) && q.n == 0);
    // non-NULL empty party (p->n == 0) encodes identically to NULL; invalid p->n sets bad
    MpParty empty_p = {0};
    none = (MpOut){0};
    mp_party_put(&none, &empty_p);
    in = (MpIn){none.b, none.b + none.n, 0};
    CHECK(!none.bad && mp_party_get(&q, &in) && q.n == 0);
    empty_p.n = MP_PLAYERS + 1;
    none = (MpOut){0};
    mp_party_put(&none, &empty_p);
    CHECK(none.bad);
    empty_p.n = -1;
    none = (MpOut){0};
    mp_party_put(&none, &empty_p);
    CHECK(none.bad);
    // empty member name in MP_PARTY rejected
    MpParty empty_name = p;
    empty_name.m[0].name[0] = 0;
    MpOut bad_party = {0};
    mp_party_put(&bad_party, &empty_name);
    in = (MpIn){bad_party.b, bad_party.b + bad_party.n, 0};
    CHECK(!mp_party_get(&q, &in));
    CHECK(!mp_send(PLAT_SOCK_NONE, MP_LEAVE, NULL, 1));
    CHECK(MP_MSG_MAX == 20 * 1024 && !mp_send(PLAT_SOCK_NONE, MP_BUILD, &p, MP_MSG_MAX));
    plat_tcp_shutdown(PLAT_SOCK_NONE);
    char name[MP_NAME];
    uint8_t longname[] = {MP_NAME, 'x'};
    in = (MpIn){longname, longname + sizeof longname, 0};
    mp_get_str(&in, name);
    CHECK(in.bad && !name[0]);
    uint8_t nulname[] = {5, 'A', 'l', 0, 'c', 'e'};   // embedded NUL byte rejected
    in = (MpIn){nulname, nulname + sizeof nulname, 0};
    mp_get_str(&in, name);
    CHECK(in.bad && !name[0]);

    // Compact idle pose must omit chain/healed/event payloads (< 60 B for LAN/WAN efficiency)
    MpPose idle = {.map = 7, .sample_ms = UINT32_MAX, .pos = {1, 2, 3}, .yaw = 0.5f, .chr = NOAH, .mot_hash = 0x12345678u, .mot_time_q = 90, .move_speed_q = 80};
    o = (MpOut){0};
    mp_pose_put(&o, &idle);
    CHECK(!o.bad && o.n < 60);
    in = (MpIn){o.b, o.b + o.n, 0};
    MpPose back;
    CHECK(mp_pose_get(&back, &in) && back.mot_hash == 0x12345678u && back.mot_time_q == 90 && back.move_speed_q == 80 && !back.foes_n);
    CHECK(back.sample_ms == idle.sample_ms);

    MpPose pose = {.map = 7, .pos = {1.5f, -2, 300}, .yaw = 0.25f, .chr = MIO,
                   .flags = MP_POSE_BATTLE | MP_POSE_CHAIN | MP_POSE_PAUSED | MP_POSE_DRAWN, .clock = 21 * 60 + 5,
                   .weather = 5, .region = {201, 135}, .mot_hash = 0xabcdef01u, .mot_time_q = 42, .move_speed_q = 120,
                   .foes_n = 2,
                   .foes = {{.type = 585, .home = {-674, -19, -471}, .pos = {-670, -19, -470}, .yaw = 3,
                             .hp = 2025, .max_hp = 5000, .dealt = 300, .shield_dealt = 120, .runs = 1, .level = 42, .elite = 1,
                             .enraged = 1, .react_applier = 0xff, .calm_q = 0, .mot_hash = 0xfeed1234u, .mot_time_q = 77, .move_speed_q = 96,
                             .action.seq = 5, .action.kind = 1, .action.slot = 3, .action.target = 2, .aggro_target = 1,
                             .aggro = {0, 12500, 0, 4200}, .st_n = 2,
                             .st = {{.row = 46, .applier = 1, .rem_q = 95, .init_q = 100, .param0 = 1850},
                                    {.row = 44, .applier = 0xff, .rem_q = 420, .init_q = 600, .param0 = 0x3e99999au,
                                     .param1 = 0x3f000000u, .param2 = 0x3e99999au}}}},
                   .mates_n = 1,
                   .mates = {{.slot = LANZ, .pos = {4, 5, 6}, .yaw = 1, .hp = 13442, .max_hp = 15001, .mot_hash = 0x55aa1122u,
                              .mot_time_q = 18, .move_speed_q = 65, .mot_flags = 5, .action.seq = 9, .action.kind = 1,
                              .action.slot = 2, .action.fusion = 5, .action.target = 1, .st_n = 2,
                              .st = {{.row = 4, .applier = 2, .rem_q = 0xffffu, .init_q = 0, .param0 = 2400},
                                     {.row = 10, .applier = 2, .rem_q = 135, .init_q = 150, .param0 = 0x3d4ccccdu, .param1 = 3}}}},
                   .healed = {0, 0, 0, 77}, .revive_seq = {0, 2}, .revive_hp = {0, 4200}, .revive_buff = {0, 4},
                   .cleanse_seq = {0, 0, 3},
                   .grants_n = 1,
                   .grants = {{.target = NOAH, .seq = 4,
                               .st = {.row = 13, .applier = 2, .rem_q = 195, .init_q = 200,
                                      .param0 = 0x3f400000u, .param1 = 0x3e800000u, .param2 = 0x3f000000u}}},
                   .fused = 5, .fused_forms = 2, .fused_heat = {237, 18}};
    pose.foes[1] = pose.foes[0], pose.foes[1].type = 586, pose.foes[1].nth = 2, pose.foes[1].react = 8,
    pose.foes[1].react_seq = 4, pose.foes[1].react_ev = 8, pose.foes[1].react_kb = 2, pose.foes[1].react_applier = 3,
    pose.foes[1].react_rem_q = 285, pose.foes[1].react_max_q = 300, pose.foes[1].enraged = 0, pose.foes[1].calm_q = 185,
    pose.foes[1].dispel_seq = 2, pose.foes[1].wake_seq = 1, pose.foes[1].st_n = 1,
    pose.foes[1].st[0] = (MpEffect){.row = 30, .applier = 4, .rem_q = 90, .init_q = 100, .param0 = 4};
    pose.chain_damage = 596518, pose.chain_hit_mask = 3;
    pose.chain_order_tp = 202, pose.chain_art_tp = 74, pose.chain_outcome.ratio = 1305;
    pose.chain_outcome.round = 1, pose.chain_outcome.pick = 4, pose.chain_outcome.status = 2;
    pose.chain_outcome.tp = 225, pose.chain_outcome.gain = 36;
    pose.chain_outcome.data[0] = 35, pose.chain_outcome.data[4] = 3, pose.chain_outcome.data[8] = 2;
    pose.chain_past[0] = pose.chain_outcome;
    pose.chain_past[3] = (MpChainOutcome){.round = 1, .pick = 3, .status = 1, .ratio = 1200, .tp = 180, .gain = 30};
    pose.chain_reactivation.round = 1;
    pose.chain_reactivation.paired = 2, pose.chain_reactivation.group = 1, pose.chain_reactivation.spent = 7;
    pose.chain_finisher_ready = 3;
    pose.chain_roster[0] = 6, pose.chain_roster[1] = 16, pose.chain_roster[2] = 1;
    pose.chain_reactivation.fighter[SENA] = 0x82630083;
    pose.chain_overkill_active = 1, pose.chain_overkill[0] = 427620, pose.chain_overkill[1] = 120000;
    pose.chain_session = 0xd5a44c21, pose.chain_offer = 3;
    pose.gauge = 42.5f, pose.round = 2, pose.picks = 3, pose.chain_phase = 0x36, pose.chain_target = 2, pose.chain_timer = 51, pose.chain_mode = 3, pose.chain_pair[0] = 3, pose.chain_pair[1] = 4, pose.chain_cur[0] = 2, pose.chain_cur[1] = 1;
    pose.pick[2] = (MpPick){0x36, {1, 4}, 0x208, 3};
    pose.orders[0][0] = 7, pose.orders[1][MP_ORDERS - 1] = 3;
    pose.story = 1234, pose.presses = 7, pose.press_ring[6] = 0x400, pose.press_ring[0] = 0x8000;
    pose.event_id = 10005, pose.event_held = 4, pose.event_follower = 1;
    pose.watching = 1;
    pose.purpose[0] = 60, pose.purpose[1] = 779;
    pose.tp[6] = 341, pose.chain_score = 130, pose.chain_scored = 3, pose.chain_checked = 2, pose.chain_ended = 1, pose.chain_used_mask = 0x15, pose.chain_alive_mask = 0x7f, pose.set = 0xfeed;
    strcpy(pose.picker, "Picker");
    snprintf(pose.event, sizeof pose.event, "ev01010100");
    o = (MpOut){0};
    mp_pose_put(&o, &pose);
    memset(&back, 0xaa, sizeof back);   // mp_pose_get must zero unused tail entries
    in = (MpIn){o.b, o.b + o.n, 0};
    CHECK(mp_pose_get(&back, &in) && back.map == 7 && back.pos[0] == 1.5f && back.pos[2] == 300 && back.yaw == 0.25f &&
          back.chr == MIO && back.flags == (MP_POSE_BATTLE | MP_POSE_CHAIN | MP_POSE_PAUSED | MP_POSE_DRAWN) &&
          back.clock == 21 * 60 + 5 && back.weather == 5 && back.region[0] == 201 && back.region[1] == 135 &&
          back.mot_hash == 0xabcdef01u && back.mot_time_q == 42 && back.move_speed_q == 120 &&
          back.foes_n == 2 && back.foes[0].type == 585 && back.foes[0].max_hp == 5000 && back.foes[0].level == 42 &&
          back.foes[0].elite == 1 && back.foes[0].enraged == 1 && !back.foes[0].calm_q && back.foes[0].shield_dealt == 120 &&
          back.foes[0].mot_hash == 0xfeed1234u && back.foes[0].mot_time_q == 77 && back.foes[0].move_speed_q == 96 && back.foes[0].action.seq == 5 &&
          back.foes[0].action.kind == 1 && back.foes[0].action.slot == 3 && back.foes[0].action.target == 2 &&
          back.foes[0].aggro_target == 1 && back.foes[0].aggro[1] == 12500 && back.foes[0].aggro[3] == 4200 &&
          !back.foes[0].aggro[0] &&
          back.foes[0].st_n == 2 && back.foes[0].st[0].row == 46 && back.foes[0].st[0].param0 == 1850 &&
          back.foes[0].st[1].row == 44 && back.foes[0].st[1].param2 == 0x3e99999au &&
          back.foes[0].home[2] == -471 && back.foes[0].pos[0] == -670 && back.foes[0].yaw == 3 && back.foes[0].hp == 2025 &&
          back.foes[0].dealt == 300 && back.foes[0].runs == 1 && back.foes[1].type == 586 && back.foes[1].nth == 2 &&
          back.foes[1].react == 8 && back.foes[1].react_seq == 4 && back.foes[1].react_ev == 8 && back.foes[1].react_kb == 2 &&
          back.foes[1].react_applier == 3 && back.foes[1].react_rem_q == 285 && back.foes[1].react_max_q == 300 &&
          !back.foes[1].enraged && back.foes[1].calm_q == 185 && back.foes[1].dispel_seq == 2 && back.foes[1].wake_seq == 1 &&
          back.foes[1].st_n == 1 && back.foes[1].st[0].row == 30 && back.foes[1].st[0].param0 == 4 && !back.foes[0].react &&
          back.mates_n == 1 && back.mates[0].slot == LANZ && back.mates[0].pos[1] == 5 && back.mates[0].yaw == 1 &&
          back.mates[0].hp == 13442 && back.mates[0].max_hp == 15001 && back.mates[0].mot_hash == 0x55aa1122u && back.mates[0].mot_time_q == 18 &&
          back.mates[0].move_speed_q == 65 && back.mates[0].mot_flags == 5 && back.mates[0].action.seq == 9 &&
          back.mates[0].action.kind == 1 && back.mates[0].action.slot == 2 && back.mates[0].action.fusion == 5 &&
          back.mates[0].action.target == 1 && back.mates[0].st_n == 2 && back.mates[0].st[0].rem_q == 0xffffu &&
          back.mates[0].st[0].param0 == 2400 && back.mates[0].st[1].param1 == 3 &&
          back.healed[3] == 77 && !back.healed[6] && back.revive_seq[1] == 2 && back.revive_hp[1] == 4200 &&
          back.revive_buff[1] == 4 && back.cleanse_seq[2] == 3 && back.grants_n == 1 && back.grants[0].target == NOAH &&
          back.grants[0].seq == 4 && back.grants[0].st.row == 13 && back.grants[0].st.param2 == 0x3f000000u &&
          back.round == 2 && back.picks == 3 && back.chain_phase == 0x36 && back.chain_target == 2 && back.chain_timer == 51 && back.chain_mode == 3 && back.chain_pair[0] == 3 && back.chain_pair[1] == 4 &&
          back.chain_session == pose.chain_session && back.chain_offer == 3 && back.chain_cur[0] == 2 && back.chain_cur[1] == 1 &&
          back.pick[2].menu == 0x36 && back.pick[2].cursor[1] == 4 && back.pick[2].buttons == 0x208 && back.pick[2].art == 3 &&
          back.orders[0][0] == 7 && back.orders[1][MP_ORDERS - 1] == 3 && back.story == 1234 && back.tp[6] == 341 &&
          back.chain_score == 130 && back.chain_scored == 3 && back.chain_checked == 2 && back.chain_ended == 1 &&
          back.chain_used_mask == 0x15 && back.chain_alive_mask == 0x7f &&
          !strcmp(back.picker, "Picker") && back.set == 0xfeed && back.purpose[0] == 60 && back.purpose[1] == 779 && back.presses == 7 && back.press_ring[6] == 0x400 && back.press_ring[0] == 0x8000 &&
          !strcmp(back.event, "ev01010100") && back.fused == 5 && back.fused_forms == 2 && back.gauge == 42.5f && back.foes[2].type == 0 && back.mates[1].slot == 0);
    CHECK(back.fused_heat[0] == 237 && back.fused_heat[1] == 18 && !back.fused_heat[2]);
    CHECK(back.chain_order_tp == 202 && back.chain_art_tp == 74 && back.chain_outcome.ratio == 1305 && back.chain_outcome.round == 1 && back.chain_outcome.pick == 4 &&
          back.chain_outcome.status == 2 && back.chain_outcome.tp == 225 && back.chain_outcome.gain == 36 && !memcmp(back.chain_outcome.data, pose.chain_outcome.data, sizeof back.chain_outcome.data) &&
          back.chain_roster[1] == 16 && back.chain_finisher_ready == 3 && back.chain_reactivation.round == 1 && back.chain_reactivation.fighter[SENA] == 0x82630083 &&
          back.chain_reactivation.paired == 2 && back.chain_reactivation.group == 1 && back.chain_reactivation.spent == 7);
    CHECK(back.chain_past[0].status == 2 && back.chain_past[0].pick == 4 && !memcmp(back.chain_past[0].data, pose.chain_outcome.data, sizeof back.chain_past[0].data) &&
          back.chain_past[3].status == 1 && back.chain_past[3].pick == 3 && back.chain_past[3].tp == 180 && back.chain_past[3].gain == 30 &&
          back.chain_past[3].ratio == 1200 && !back.chain_past[1].status && !back.chain_past[2].status);
    pose.flags &= (uint8_t)~MP_POSE_CHAIN;
    MpOut follower = {0};
    mp_pose_put(&follower, &pose);
    in = (MpIn){follower.b, follower.b + follower.n, 0};
    CHECK(mp_pose_get(&back, &in) && !(back.flags & MP_POSE_CHAIN) && back.chain_timer == 51 && back.chain_phase == 0x36 && back.chain_target == 2 &&
          back.chain_score == 130 && back.chain_scored == 3 && back.tp[6] == 341 && back.chain_used_mask == 0x15 &&
          back.chain_damage == pose.chain_damage && back.chain_hit_mask == 3 && back.chain_overkill_active && back.chain_overkill[0] == 427620 && back.chain_overkill[1] == 120000 &&
          back.chain_session == pose.chain_session && back.chain_offer == 3 &&
          back.chain_checked == 2 && back.chain_ended && back.orders[1][MP_ORDERS - 1] == 3 && back.chain_pair[0] == 3 && back.chain_pair[1] == 4);
    MpPose confirmed = back;
    CHECK(back.event_id == 10005 && back.event_held == 4 && back.event_follower == 1);
    MpPose playing = back;                                       // a member who watched takes a character: sent at once
    playing.watching = 0;
    CHECK(back.watching == 1 && mp_pose_needs_keyframe(&back, &playing));
    confirmed.event_held = 0;
    CHECK(mp_pose_needs_keyframe(&back, &confirmed));
    confirmed = back;
    CHECK(back.chain_order_tp == 202 && back.chain_art_tp == 74 && back.chain_outcome.ratio == 1305 && back.chain_outcome.round == 1 && back.chain_outcome.pick == 4 &&
          back.chain_outcome.status == 2 && back.chain_outcome.data[8] == 2 && back.chain_reactivation.round == 1 && back.chain_reactivation.fighter[SENA] == 0x82630083);
    confirmed.chain_art_tp++;
    CHECK(!back.chain_roster[0] && !back.chain_roster[1]);
    CHECK(mp_pose_needs_keyframe(&back, &confirmed));
    confirmed = back;
    confirmed.chain_outcome.status = 1;
    CHECK(mp_pose_needs_keyframe(&back, &confirmed));
    confirmed = back;
    confirmed.chain_reactivation.fighter[SENA] = 0;
    CHECK(mp_pose_needs_keyframe(&back, &confirmed));
    confirmed = back;
    confirmed.pick[confirmed.picks % MP_PICKS].buttons = 1;
    CHECK(mp_pose_needs_keyframe(&back, &confirmed));
    confirmed = back;
    confirmed.chain_offer--;
    CHECK(mp_pose_needs_keyframe(&back, &confirmed));
    pose.flags |= MP_POSE_CHAIN;
    // Worst-case pose: max foes + max mates (all filled with max 3-param statuses) + max grants + chain + max event fits MpOut.b
    MpPose full = pose;
    MpEffect s3 = {.row = 44, .applier = 2, .rem_q = 600, .init_q = 600, .param0 = 1, .param1 = 2, .param2 = 3};
    full.move_speed_q = mp_motion_speed_pack(35.841f);
    full.foes_n = MP_FOES;
    full.chain_target = MP_FOES;
    for (int i = 0; i < MP_FOES; i++) {
        full.foes[i] = pose.foes[0], full.foes[i].type = (uint32_t)(100 + i), full.foes[i].st_n = MP_NATIVE_STATUS_SLOTS;
        full.foes[i].move_speed_q = mp_motion_speed_pack(25.0f + i);
        for (int slot = 0; slot < MP_CHARS; slot++) full.foes[i].aggro[slot] = 1;
        for (int s = 0; s < MP_NATIVE_STATUS_SLOTS; s++) full.foes[i].st[s] = s3, full.foes[i].st[s].row = (uint8_t)(s + 1);
    }
    full.mates_n = MP_CHARS;
    for (int i = 0; i < MP_CHARS; i++) {
        full.mates[i] = pose.mates[0], full.mates[i].slot = (int8_t)i, full.mates[i].st_n = MP_STATUS_MAX;
        full.mates[i].move_speed_q = UINT16_MAX - i;
        full.revive_seq[i] = 1;
        for (int s = 0; s < MP_STATUS_MAX; s++) full.mates[i].st[s] = s3, full.mates[i].st[s].row = (uint8_t)(s + 1);
    }
    full.grants_n = MP_GRANTS;
    for (int i = 0; i < MP_GRANTS; i++) full.grants[i] = (MpGrant){.target = (uint8_t)(i % MP_CHARS), .seq = (uint8_t)(i + 1), .st = s3};
    memset(full.event, 'e', MP_NAME - 1);
    full.event[MP_NAME - 1] = 0;
    memcpy(full.picker, full.event, MP_NAME);
    MpOut full_out = {0};
    mp_put_str(&full_out, full.event);   // a maximum-length sender name on the relayed pose
    mp_pose_put(&full_out, &full);
    in = (MpIn){full_out.b, full_out.b + full_out.n, 0};
    mp_get_str(&in, name);
    CHECK(!full_out.bad && mp_pose_get(&back, &in) && back.foes_n == MP_FOES && back.mates_n == MP_CHARS &&
          back.foes[MP_FOES - 1].type == 100 + MP_FOES - 1 && back.foes[MP_FOES - 1].st_n == MP_NATIVE_STATUS_SLOTS &&
          back.foes[MP_FOES - 1].st[MP_NATIVE_STATUS_SLOTS - 1].row == MP_NATIVE_STATUS_SLOTS &&
          back.mates[MP_CHARS - 1].slot == MP_CHARS - 1 && back.mates[MP_CHARS - 1].st_n == MP_STATUS_MAX &&
          back.grants_n == MP_GRANTS && back.chain_target == MP_FOES);
    CHECK(!strcmp(name, full.event) && back.move_speed_q == 717 && fabsf(mp_motion_speed_unpack(back.move_speed_q) - 35.841f) < 0.025f);
    for (int i = 0; i < MP_FOES; i++) CHECK(mp_motion_speed_unpack(back.foes[i].move_speed_q) == 25.0f + i);
    for (int i = 0; i < MP_CHARS; i++) CHECK(back.mates[i].move_speed_q == UINT16_MAX - i);
    full = back;
    CHECK(!mp_pose_needs_keyframe(&back, &full));
    back.chain_score++;
    CHECK(mp_pose_needs_keyframe(&back, &full));
    back.chain_score = full.chain_score;
    back.chain_damage++;
    CHECK(mp_pose_needs_keyframe(&back, &full));
    back.chain_damage = full.chain_damage;
    full.foes[MP_FOES - 1].st[MP_NATIVE_STATUS_SLOTS - 1].param0++;
    CHECK(mp_pose_needs_keyframe(&back, &full));
    CHECK(mp_motion_speed_pack(65536.0f) == UINT16_MAX && !mp_motion_speed_pack(-1.0f) && !mp_motion_speed_pack(NAN) && !mp_motion_speed_pack(INFINITY));
    MpOut bad = {0};
    MpPose mut = pose;
    mut.foes_n = MP_FOES + 1;
    mp_pose_put(&bad, &mut);
    CHECK(bad.bad);
    mut = pose, mut.foes[0].st_n = MP_NATIVE_STATUS_SLOTS + 1;
    bad = (MpOut){0}, mp_pose_put(&bad, &mut);
    CHECK(bad.bad);
    mut = pose, mut.foes[0].st[0].row = 0;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.foes[0].st[0].row = MP_STATUS_ROW_MAX + 1;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.foes[0].st_n = 2;
    mut.foes[0].st[1] = mut.foes[0].st[0];
    mut.foes[0].st[1].applier = SENA;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.foes[0].react = 9;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.foes[0].react_applier = MP_CHARS;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.orders[0][MP_ORDERS - 1] = 4;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.chain_checked = mut.picks + 1;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.chain_outcome.status = 3;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.chain_outcome.data[4] = 4;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.chain_past[1] = (MpChainOutcome){.round = 1, .pick = 2, .status = 1};   // filed under another choice
    CHECK(pose_rejected(&mut));
    mut = pose, mut.chain_past[3].status = 3;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.chain_finisher_ready = 4;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.pick[2].art = 4;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.chain_roster[1] = 6;
    CHECK(pose_rejected(&mut));
    mut.chain_roster[1] = 0;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.chain_target = mut.foes_n + 1;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.chain_hit_mask = (uint16_t)(1u << mut.foes_n);
    CHECK(pose_rejected(&mut));
    mut = pose, mut.chain_timer = MP_PICK_SECONDS + 2;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.grants[0].target = MP_CHARS;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.fused = 3;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.fused_forms = 4;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.mates[0].slot = MP_CHARS;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.mates[0].slot = -1;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.mates_n = 2, mut.mates[1] = mut.mates[0]; // UDP indexes the reliable pose's roster
    CHECK(pose_rejected(&mut));
    mut = pose, mut.chr = -1;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.clock = 24 * 60;
    CHECK(pose_rejected(&mut));
    mut = pose, mut.pos[0] = NAN;
    CHECK(pose_rejected(&mut));
    mut = pose;
    bad = (MpOut){0}, mp_pose_put(&bad, &mut), in = (MpIn){bad.b, bad.b + bad.n, 0};
    size_t picker_at = 1;
    while (picker_at + 6 <= bad.n && memcmp(bad.b + picker_at, "Picker", 6)) picker_at++;
    CHECK(picker_at + 6 <= bad.n && bad.b[picker_at - 1] == 6);
    bad.b[picker_at - 1] = MP_NAME;
    CHECK(!bad.bad && !mp_pose_get(&back, &in));
    bad.b[picker_at - 1] = 6, bad.b[picker_at] = 0;
    in = (MpIn){bad.b, bad.b + bad.n, 0};
    CHECK(!bad.bad && !mp_pose_get(&back, &in));
    mut.picker[0] = 0;
    bad = (MpOut){0}, mp_pose_put(&bad, &mut), in = (MpIn){bad.b, bad.b + bad.n, 0};
    CHECK(!bad.bad && mp_pose_get(&back, &in) && !back.picker[0]);
    // The foe count follows the 37-byte pose header.
    o.b[37] = MP_FOES + 1;
    in = (MpIn){o.b, o.b + o.n, 0};
    CHECK(!mp_pose_get(&back, &in));
}

static int apply_motion(MpPose *pose, const MpOut *out, size_t length) {
    MpIn input = {out->b, out->b + length, 0};
    return mp_motion_get(pose, &input);
}

static void motion_wire(void) {
    MpPose base = {.baseline = 42, .sample_ms = UINT32_MAX - 7, .map = 9, .chr = NOAH,
                   .foes_n = 1, .foes = {{.type = 20, .hp = 88}}, .mates_n = 1, .mates = {{.slot = MIO, .hp = 51}}};
    MpPose next = base;
    next.sample_ms = 9;
    next.pos[0] = 2.5f, next.yaw = 0.75f, next.mot_hash = 23, next.move_speed_q = 451;
    next.mates[0].pos[2] = -3, next.mates[0].mot_time_q = 123;
    next.foes[0].pos[1] = 4, next.foes[0].mot_hash = 204;
    CHECK(!mp_pose_needs_keyframe(&base, &next));
    MpOut movement = {0};
    mp_motion_put(&movement, &next);
    MpPose received = base;
    CHECK(!movement.bad && apply_motion(&received, &movement, movement.n));
    CHECK(received.sample_ms == 9 && received.pos[0] == 2.5f && received.yaw == 0.75f && received.mot_hash == 23 && received.move_speed_q == 451);
    CHECK(received.mates[0].pos[2] == -3 && received.mates[0].mot_time_q == 123 && received.foes[0].pos[1] == 4 && received.foes[0].mot_hash == 204);
    CHECK(received.foes[0].hp == 88 && received.mates[0].hp == 51);
    MpPose saved = received;
    CHECK(!apply_motion(&received, &movement, movement.n) && !memcmp(&saved, &received, sizeof saved));
    next.sample_ms--;
    movement = (MpOut){0};
    mp_motion_put(&movement, &next);
    CHECK(!apply_motion(&received, &movement, movement.n) && !memcmp(&saved, &received, sizeof saved));
    next.sample_ms += 2;
    movement = (MpOut){0};
    mp_motion_put(&movement, &next);
    CHECK(!apply_motion(&received, &movement, movement.n - 1) && !memcmp(&saved, &received, sizeof saved));
    CHECK(!apply_motion(&received, &movement, movement.n + 1) && !memcmp(&saved, &received, sizeof saved));
    received.baseline++;
    saved = received;
    CHECK(!apply_motion(&received, &movement, movement.n) && !memcmp(&saved, &received, sizeof saved));

    next = base, next.pos[0] += 8.01f;
    CHECK(mp_pose_needs_keyframe(&base, &next));
    next = base, next.foes[0].pos[0] += 8.01f;
    CHECK(mp_pose_needs_keyframe(&base, &next));
    next = base, next.map++;
    CHECK(mp_pose_needs_keyframe(&base, &next));
    next = base, next.region[1]++;
    CHECK(mp_pose_needs_keyframe(&base, &next));
    next = base, next.chr = EUNIE;
    CHECK(mp_pose_needs_keyframe(&base, &next));
    next = base, next.foes[0].type++;
    CHECK(mp_pose_needs_keyframe(&base, &next));
    next = base, next.mates[0].slot = EUNIE;
    CHECK(mp_pose_needs_keyframe(&base, &next));
    next = base, next.foes[0].hp--;
    CHECK(mp_pose_needs_keyframe(&base, &next));
    next = base, next.mates[0].action.seq++;
    CHECK(mp_pose_needs_keyframe(&base, &next));
    next = base, next.mates[0].max_hp += 52;   // a level gained in the battle: the other games need the new maximum
    CHECK(mp_pose_needs_keyframe(&base, &next));
    next = base, next.healed[MIO]++;
    CHECK(mp_pose_needs_keyframe(&base, &next));
    next = base, next.flags |= MP_POSE_CHAIN;
    CHECK(mp_pose_needs_keyframe(&base, &next));
    MpPose linked = base;
    linked.fused = 1;
    linked.fused_heat[0] = 228;
    next = linked, next.fused_heat[0] = 229;
    CHECK(!mp_pose_needs_keyframe(&linked, &next));
    next.fused_heat[0] = 230;
    CHECK(mp_pose_needs_keyframe(&linked, &next));
    linked.fused_heat[0] = 254, next.fused_heat[0] = 255;
    CHECK(mp_pose_needs_keyframe(&linked, &next));
    for (int alias = 0; alias < 2; alias++) {
        next = base, next.mates_n = 2, next.sample_ms = 7, next.pos[0] = 4, next.flags |= MP_POSE_DRAWN;
        next.mates[1].slot = SENA, next.mates[1].hp = 37;
        next.mates[alias].mot_flags = 3;
        next.mates[alias].pos[0] = 3;
        movement = (MpOut){0};
        mp_motion_put(&movement, &next);
        size_t distinct = movement.n;
        next.mates[alias].pos[0] = next.pos[0];
        movement = (MpOut){0};
        mp_motion_put(&movement, &next);
        CHECK(!movement.bad && movement.n + 25 == distinct);
        received = next, received.sample_ms--, received.mates[alias].pos[0] = 0, received.mates[alias].mot_flags = 2;
        CHECK(apply_motion(&received, &movement, movement.n) && received.mates[alias].pos[0] == 4 && received.mates[alias].mot_flags == 3 &&
              received.mates[alias].hp == next.mates[alias].hp);
        received.sample_ms--;
        saved = received;
        movement.b[8] = (3 << 3) | 2; // third mate aliases the leader in a two-mate pose
        CHECK(!apply_motion(&received, &movement, movement.n) && !memcmp(&received, &saved, sizeof saved));
    }
    next = base, next.foes_n = MP_FOES, next.mates_n = MP_CHARS;
    movement = (MpOut){0};
    mp_motion_put(&movement, &next);
    CHECK(!movement.bad && 1 + MP_UDP_COOKIE + MP_NAME + movement.n <= MP_UDP_LIMIT);
}

static void motion_clock(void) {
    const uint64_t ms = 1000000;
    uint64_t sent = ((uint64_t)UINT32_MAX - 5) * ms;
    MpClock clock = {0};
    MpPose source = {.sample_ms = 3000, .timed = 1, .relay_offset_ms = 5000};
    CHECK(!mp_clock_capture(&clock, &source, source.sample_ms, sent));
    mp_clock_sample(&clock, sent, 8000, sent + 10 * ms);
    CHECK(mp_clock_capture(&clock, &source, source.sample_ms, sent + 35 * ms) == sent + 5 * ms);
    mp_clock_sample(&clock, sent + 100 * ms, 8100, sent + 210 * ms);   // queued reply must not shift the phase
    CHECK(mp_clock_capture(&clock, &source, source.sample_ms, sent + 220 * ms) == sent + 5 * ms);
    source.sample_ms += 300;
    CHECK(mp_clock_capture(&clock, &source, source.sample_ms, sent + 220 * ms) == sent + 220 * ms);
    source.timed = 0;
    CHECK(!mp_clock_capture(&clock, &source, source.sample_ms, sent + 220 * ms));
    for (int index = 0; index < 8; index++) {
        uint64_t tick = sent + (1000 + 100 * index) * ms;
        mp_clock_sample(&clock, tick, 9000 + 100 * index, tick + 20 * ms);
    }
    source.timed = 1;
    source.sample_ms = 4700;
    CHECK(mp_clock_capture(&clock, &source, source.sample_ms, sent + 1750 * ms) == sent + 1710 * ms);
    source.flags = MP_POSE_BATTLE;
    source.state_ms = 4625;   // the relay has received movement since the last reaction update
    MpOut frame = {0};
    mp_pose_put(&frame, &source);
    MpIn input = {frame.b, frame.b + frame.n};
    MpPose copy;
    CHECK(mp_pose_get(&copy, &input) && copy.timed && copy.relay_offset_ms == source.relay_offset_ms);
    CHECK(copy.state_ms == source.state_ms && mp_clock_capture(&clock, &copy, copy.state_ms, sent + 1750 * ms) == sent + 1635 * ms);
}

static void pending_motion_wire(void) {
    MpPendingMotion pending = {0};
    MpPose current = {.map = 9, .baseline = UINT32_MAX - 1, .sample_ms = UINT32_MAX - 5};
    MpPose next = current;
    next.baseline = 1;
    next.sample_ms = 2;
    next.pos[0] = 4;
    MpOut packet = {0};
    mp_motion_put(&packet, &next);
    MpIn body = {packet.b, packet.b + packet.n, 0}, saved;
    mp_motion_defer(&pending, &current, body, 100);
    CHECK(pending.size == packet.n && !mp_motion_resume(&pending, &current, &saved));
    current.baseline = UINT32_MAX;
    CHECK(!mp_motion_resume(&pending, &current, &saved) && pending.size == packet.n);
    MpOut older = {0};
    next.sample_ms--;
    next.pos[0] = 1;
    mp_motion_put(&older, &next);
    mp_motion_defer(&pending, &current, (MpIn){older.b, older.b + older.n, 0}, 200);
    current.baseline = 1;
    CHECK(mp_motion_resume(&pending, &current, &saved) && mp_motion_get(&current, &saved));
    CHECK(current.pos[0] == 4 && current.sample_ms == 2 && pending.received_ns == 100 && !mp_motion_resume(&pending, &current, &saved));
    mp_motion_defer(&pending, &current, body, 300); // equal baseline is never queued
    CHECK(!pending.size);
    mp_motion_defer(&pending, NULL, (MpIn){packet.b, packet.b + packet.n - 1, 0}, 400);
    CHECK(!pending.size);
    mp_motion_defer(&pending, NULL, body, 500);
    current.baseline = 2;
    CHECK(!mp_motion_resume(&pending, &current, &saved) && !pending.size);

    MpPose full = {.map = 9, .baseline = 2, .sample_ms = UINT32_MAX, .mates_n = 1, .foes_n = 1, .flags = MP_POSE_BATTLE};
    current = full;
    current.sample_ms = 2;
    current.pos[2] = 1;
    current.flags |= MP_POSE_DRAWN;
    current.mates[0].yaw = 2;
    current.mates[0].mot_flags = 1;
    current.foes[0].mot_hash = 3;
    full.mates[0].mot_flags = 4;
    full.mates[0].hp = 20;
    full.foes[0].hp = 21;
    CHECK(mp_pose_keep_motion(&full, &current));
    CHECK(full.sample_ms == 2 && full.pos[2] == 1 && full.flags == (MP_POSE_DRAWN | MP_POSE_BATTLE) &&
          full.mates[0].yaw == 2 && full.mates[0].mot_flags == 5 && full.mates[0].hp == 20 && full.foes[0].mot_hash == 3 && full.foes[0].hp == 21);
    full.sample_ms = 6;
    CHECK(!mp_pose_keep_motion(&full, &current));
    full.sample_ms = 1, full.baseline++;
    CHECK(!mp_pose_keep_motion(&full, &current));
    full.baseline = current.baseline, full.foes[0].type++;
    CHECK(!mp_pose_keep_motion(&full, &current));
}

static void motion(void) {
    MpSmooth slow = {0}, fast = {0};
    float position[3] = {0};
    uint64_t start = 1000000000;
    mp_smooth_step(&slow, position, 3.1f, 1, 1, UINT32_MAX - 20, 0, start, start);
    mp_smooth_step(&slow, position, 0, 9, 1, UINT32_MAX - 30, 0, start + 8000000, start + 8000000);
    CHECK(slow.clip == 1 && slow.sample_ms == UINT32_MAX - 20 && slow.offset_ms == 8 && slow.yaw == 3.1f);
    fast = slow;
    position[0] = 0.2f;
    mp_smooth_step(&fast, position, -3.1f, 1, 1, 12, 0, start + 33000000, start + 33000000);
    CHECK(fast.pos[0] == position[0] && fast.yaw == -3.1f);
    for (int tick = 0; tick <= 5; tick++) {
        mp_smooth_step(&fast, position, -3.1f, 1, 1, 12, 0, start + 33000000 + 2000000 * tick, start + 33000000 + 2000000 * tick);
    }
    mp_smooth_step(&slow, position, -3.1f, 1, 1, 12, 0, start + 33000000, start + 43000000);
    CHECK(fabsf(fast.pos[0] - 0.2f * 43 / 33) < 0.001f && slow.pos[0] == fast.pos[0] && fabsf(slow.yaw) > 3.0f);
    mp_smooth_step(&slow, position, -3.1f, 1, 1, 12, 0, start + 33000000, start + 150000000);
    CHECK(fabsf(slow.pos[0] - 0.4f) < 0.001f);
    mp_smooth_step(&slow, position, -3.1f, 1, 1, 45, 0, start + 66000000, start + 170000000);
    CHECK(slow.pos[0] == position[0]);
    position[0] = 0.1f;
    mp_smooth_step(&fast, position, 0, 1, 1, 28, 0, start + 49000000, start + 49000000);
    CHECK(fast.pos[0] == position[0]);
    mp_smooth_step(&fast, position, 0, 1, 1, 28, 0, start + 49000000, start + 600000000);
    CHECK(fast.pos[0] == position[0] && fast.yaw == 0 && fast.offset_ms == 0);
    position[0] = 50;
    mp_smooth_step(&slow, position, 0, 1, 1, 78, 0, start + 175000000, start + 175000000);
    CHECK(slow.pos[0] == 50 && slow.yaw == 0);

    // Reverse after a burst of uneven arrivals, then resume stable delivery.
    float presented = 0;
    for (uint32_t index = 1; index <= 40; index++) {
        uint64_t arrival = start + 175000000 + (index * 16 + (index % 2 ? 13 : 0)) * 1000000ull;
        position[0] -= 0.1f;
        if (index == 40) position[1] = 0.4f;
        mp_smooth_step(&slow, position, 0, 1, 1, 78 + index * 16, 0, arrival, arrival);
        CHECK(index * 16 + slow.offset_ms >= presented);
        presented = index * 16 + slow.offset_ms;
    }
    CHECK(slow.offset_ms < -16.0f && !slow.pos[1] && fabsf(slow.pos[0] - (position[0] - 0.1f * slow.offset_ms / 16.0f)) < 0.001f);
    for (uint32_t index = 41; index <= 80; index++) {
        uint64_t arrival = start + 175000000 + index * 16000000ull;
        position[0] += 0.1f;
        mp_smooth_step(&slow, position, 0, 1, 1, 78 + index * 16, 0, arrival, arrival);
    }
    CHECK(slow.pos[0] == position[0]);

    // A delayed snapshot cannot replace a newer clip. An ownership/map baseline can restart the sender clock.
    uint32_t latest = slow.sample_ms;
    uint64_t now = slow.received_ns + 4000000;
    mp_smooth_step(&slow, position, 2, 9, 1, latest - 30, 0, now, now);
    CHECK(slow.sample_ms == latest && slow.clip == 1 && slow.yaw == 0);
    position[0] += 0.4f;
    mp_smooth_step(&slow, position, 2, 9, 2, 10, now, now, now + 20000000);
    CHECK(slow.sample_ms == 10 && slow.clip == 9 && !slow.span_ms && slow.offset_ms == 20 && slow.pos[0] == position[0]);

    // At 25 ms one-way latency, a calibrated constant-speed actor is presented at its current time.
    // A new clip, pause in snapshots, or new clock epoch cannot inherit that velocity.
    now += 50000000;
    mp_smooth_step(&slow, position, 2, 9, 3, 40, now, now + 25000000, now + 25000000);
    position[0] += 0.16f;
    mp_smooth_step(&slow, position, 2, 9, 3, 56, now + 16000000, now + 41000000, now + 41000000);
    CHECK(slow.offset_ms == 25 && fabsf(slow.pos[0] - position[0] - 0.25f) < 0.001f);
    mp_smooth_step(&slow, position, 2, 10, 3, 72, now + 32000000, now + 57000000, now + 57000000);
    CHECK(!slow.span_ms && slow.offset_ms == 25 && slow.pos[0] == position[0]);
    position[0] += 0.4f;
    mp_smooth_step(&slow, position, 2, 10, 3, 1000, now + 960000000, now + 985000000, now + 985000000);
    CHECK(!slow.span_ms && slow.offset_ms == 25 && slow.pos[0] == position[0]);
    // Three coherent samples can cover this same latency at 125 Hz. One changed velocity cannot.
    for (unsigned index = 1; index <= 2; index++) {
        position[0] += 0.08f;
        uint64_t capture = now + 960000000 + index * 8000000;
        mp_smooth_step(&slow, position, 2, 10, 3, 1000 + index * 8, capture, capture + 25000000, capture + 25000000);
        CHECK(slow.offset_ms == (index == 1 ? 17 : 25));
    }
    position[0] -= 0.08f;
    mp_smooth_step(&slow, position, 2, 10, 3, 1024, now + 984000000, now + 1009000000, now + 1009000000);
    CHECK(slow.offset_ms <= 17 && fabsf(slow.pos[0] - (position[0] - 0.01f * slow.offset_ms)) < 0.001f);
}

static void mmo(void) {
    MmoState st = {0};
    MmoEvents ev = {0};
    uint8_t down[KEY_COUNT] = {0};
    int32_t mouse[2] = {0, 0}, sl[2], sr[2];
    down[KEY_W] = down[KEY_A] = 1;   // W+A strafes diagonally left; never turns camera
    CHECK(input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev) == 0 && sl[0] < 0 && sl[1] > 0 && sl[1] < 32767 && sr[0] == 0);
    down[KEY_W] = 0; down[KEY_A] = 0; down[KEY_D] = 1;
    input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev);
    CHECK(sl[0] == 32767 && sl[1] == 0 && sr[0] == 0);
    down[KEY_D] = 0; down[KEY_W] = down[KEY_A] = down[KEY_MOUSE_R] = 1;
    mouse[0] = 9000;
    input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev);
    CHECK(sl[0] < 0 && sl[1] > 0 && sr[0] == 9000);
    memset(down, 0, sizeof down);
    down[KEY_MOUSE_L] = down[KEY_MOUSE_R] = 1;   // both mouse buttons run forward
    input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev);
    CHECK(sl[1] == 32767);
    memset(down, 0, sizeof down);
    down[KEY_R] = 1;
    CHECK(input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev) == 0 && sl[1] == 32767);
    CHECK(input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev) == 0 && sl[1] == 32767);
    down[KEY_R] = 0;
    down[KEY_MOUSE_L] = 1;
    st.camera_heading = 1.5707963f;
    input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev);
    CHECK(sl[0] == -32767 && sl[1] == 0);
    down[KEY_MOUSE_L] = 0;
    down[KEY_MOUSE_R] = 1;
    input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev);
    CHECK(sl[0] == 0 && sl[1] == 32767);
    down[KEY_R] = 1;
    input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev);
    CHECK(sl[0] == 0 && sl[1] == 0);
    down[KEY_R] = 0;
    input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev);
    down[KEY_R] = 1;
    input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev);
    down[KEY_A] = 1;
    input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev);
    CHECK(!st.autorun && sl[0] == -32767 && sl[1] == 0);
    memset(down, 0, sizeof down);
    down[KEY_Q] = 1;   // Q = Interlink (D-Left), E = Talent (A)
    CHECK(input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev) == (1ull << B_LEFT));
    down[KEY_Q] = 0; down[KEY_E] = 1;
    CHECK(input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev) == (1ull << B_A));
    memset(down, 0, sizeof down);
    down[KEY_SPACE] = 1;
    CHECK(input_mmo(&st, down, mouse, MMO_FIELD, 0, 0, sl, sr, &ev) == (1ull << B_B));
    CHECK(input_mmo(&st, down, mouse, MMO_FIELD, 0, 1, sl, sr, &ev) == 0);
    CHECK(input_mmo(&st, down, mouse, MMO_MENU, 0, 0, sl, sr, &ev) == 0);
    down[KEY_SPACE] = 0;
    static const int chain_keys[] = {KEY_1, KEY_U, KEY_3};
    static const int chain_buttons[] = {B_B, B_Y, B_X};
    for (int index = 0; index < 3; index++) {
        down[chain_keys[index]] = 1;
        CHECK(input_mmo(&st, down, mouse, MMO_CHAIN_ARTS, 0, 1, sl, sr, &ev) == (1ull << chain_buttons[index]));
        CHECK(input_mmo(&st, down, mouse, MMO_MENU, 0, 1, sl, sr, &ev) == 0);
        down[chain_keys[index]] = 0;
    }
    down[KEY_C] = down[KEY_G] = down[KEY_2] = down[KEY_4] = 1;
    CHECK(input_mmo(&st, down, mouse, MMO_CHAIN_ARTS, 0, 1, sl, sr, &ev) == 0 && !ev.menu_accept2);
    // Battle arts 1-6 + Shift+1-6 Fusion Arts (mmo_bind_ART_2 moved ART_2 from 2 to U)
    memset(down, 0, sizeof down);
    down[KEY_LSHIFT] = down[KEY_1] = down[KEY_U] = 1;
    CHECK(input_mmo(&st, down, mouse, 0, 0, 1, sl, sr, &ev) == (1ull << B_ZR | 1ull << B_B | 1ull << B_Y));
    memset(down, 0, sizeof down);
    down[KEY_LSHIFT] = 1;
    CHECK(input_mmo(&st, down, mouse, 0, 0, 1, sl, sr, &ev) == 0);
    down[KEY_Z] = 1;
    CHECK(input_mmo(&st, down, mouse, 0, 0, 1, sl, sr, &ev) == (1ull << B_STICK_R));
    CHECK(input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev) == 0);
    memset(down, 0, sizeof down);
    down[KEY_T] = 1;
    CHECK(input_mmo(&st, down, mouse, 0, 0, 1, sl, sr, &ev) == (1ull << B_PLUS));
    CHECK(input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev) == 0);
    memset(down, 0, sizeof down);
    down[KEY_P] = 1;
    CHECK(input_mmo(&st, down, mouse, 1, 0, 0, sl, sr, &ev) == (1ull << B_PLUS));
    CHECK(input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev) == 0);
    down[KEY_P] = 0;
    down[KEY_MOUSE_X1] = 1;
    CHECK(input_mmo(&st, down, mouse, 1, 0, 0, sl, sr, &ev) == (1ull << B_PLUS));
    CHECK(input_mmo(&st, down, mouse, 0, 0, 1, sl, sr, &ev) == 0);
    // Tab / Shift+Tab target cycling
    memset(down, 0, sizeof down);
    down[KEY_TAB] = 1;
    CHECK(input_mmo(&st, down, mouse, 0, 0, 1, sl, sr, &ev) == (1ull << B_R));
    down[KEY_LSHIFT] = 1;
    CHECK(input_mmo(&st, down, mouse, 0, 0, 1, sl, sr, &ev) == (1ull << B_L));
    // CTRL+1..4 Party Tactics (ZL + U/R/D/L)
    memset(down, 0, sizeof down);
    down[KEY_LCTRL] = down[KEY_1] = 1;
    CHECK(input_mmo(&st, down, mouse, 0, 0, 1, sl, sr, &ev) == (1ull << B_ZL | 1ull << B_UP));
    down[KEY_1] = 0; down[KEY_4] = 1;
    CHECK(input_mmo(&st, down, mouse, 0, 0, 1, sl, sr, &ev) == (1ull << B_ZL | 1ull << B_LEFT));
    // Alt+1..6 party switch & direct field shortcuts
    memset(down, 0, sizeof down);
    down[KEY_LALT] = down[KEY_3] = 1;
    CHECK(input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev) == 0 && ev.party_slot == 2);
    memset(down, 0, sizeof down);
    down[KEY_J] = 1;
    CHECK(input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev) == 0 && ev.shortcut_row == 5);
    down[KEY_J] = 0; down[KEY_Y] = 1;
    CHECK(input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev) == 0 && ev.shortcut_row == 18);
    // Menu context: WASD = D-pad, C = Menu Back (B), F = Accept 1 (A), G = Accept 2, PageUp/Down
    memset(down, 0, sizeof down);
    down[KEY_W] = down[KEY_C] = down[KEY_G] = down[KEY_PAGEDOWN] = 1;
    uint64_t mb = input_mmo(&st, down, mouse, 1, 0, 0, sl, sr, &ev);
    CHECK(mb == (1ull << B_UP | 1ull << B_B) && ev.menu_accept2 == 1 && ev.page_dir == -1 && ev.shortcut_row == 0);
    input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev);
    CHECK(!ev.shortcut_row);   // holding C to close Characters must not immediately reopen it
    // Unbinding all MMO actions stays empty
    mmo_unbind_all = 1;
    input_mmo_configure();
    CHECK(input_mmo_map.nkeys == 0 && input_mmo(&st, down, mouse, 0, 0, 0, sl, sr, &ev) == 0);
    mmo_unbind_all = 0;
    input_mmo_configure();
    // MMO remapping helpers (binds_page.cpp)
    MmoMap mm = input_mmo_map;
    uint8_t mk[INPUT_BINDING_MAX];
    char line[128];
    CHECK(input_mmo_prompt(&mm, 1u << B_B, MMO_FIELD, 0, -1, mk) == 1 && mk[0] == KEY_SPACE);
    CHECK(input_mmo_set_key(&mm, MMO_JUMP, 0, KEY_NUM0) == -1);
    CHECK(input_mmo_prompt(&mm, 1u << B_B, MMO_FIELD, 0, -1, mk) == 1 && mk[0] == KEY_NUM0);
    for (int index = 0; index < 3; index++) {
        CHECK(input_mmo_prompt(&mm, 1u << chain_buttons[index], MMO_CHAIN_ARTS, 1, -1, mk) == 1 && mk[0] == chain_keys[index]);
    }
    MmoMap mouse_first = mm;
    input_mmo_set_key(&mouse_first, MMO_ART_2, 0, KEY_MOUSE_L);
    CHECK(input_mmo_prompt(&mouse_first, 1u << B_Y, MMO_CHAIN_ARTS, 1, -1, mk) == 0);
    input_mmo_set_key(&mouse_first, MMO_ART_2, 1, KEY_U);
    CHECK(input_mmo_prompt(&mouse_first, 1u << B_Y, MMO_CHAIN_ARTS, 1, -1, mk) == 1 && mk[0] == KEY_U);
    CHECK(input_menu_key(input_map.keys, input_map.nkeys, B_Y, mk) == 1 && mk[0] == KEY_Y);
    CHECK(input_mmo_prompt(&mm, 1u << B_PLUS, 1, 0, B_Y, mk) == 1 && mk[0] == KEY_P);
    CHECK(input_mmo_prompt(&mm, 1u << B_PLUS, 0, 1, B_Y, mk) == 1 && mk[0] == KEY_T);
    CHECK(input_mmo_prompt(&mm, (1u << B_ZR) | (1u << B_Y), 0, 1, B_Y, mk) == 2 && mk[0] == KEY_LSHIFT && mk[1] == KEY_U);
    CHECK(input_mmo_prompt(&mm, (1u << B_ZL) | (1u << B_LEFT), 0, 1, B_Y, mk) == 2 && mk[0] == KEY_LCTRL && mk[1] == KEY_4);
    CHECK(input_mmo_prompt(&mm, 1u << B_X, 1, 0, B_Y, mk) == 0);
    CHECK(input_mmo_set_key(&mm, MMO_MOVE_UP, 0, KEY_W) == -1);
    CHECK(input_mmo_keys_of(&mm, MMO_MOVE_UP, mk, INPUT_BINDING_MAX) == 2 && mk[0] == KEY_W && mk[1] == KEY_UP);
    CHECK(input_mmo_keys_of(&mm, MMO_ART_2, mk, INPUT_BINDING_MAX) == 1 && mk[0] == KEY_U);
    CHECK(input_mmo_keys_of(&mm, MMO_MENU_PIN, mk, INPUT_BINDING_MAX) == 2 && mk[0] == KEY_P && mk[1] == KEY_MOUSE_X1);
    CHECK(input_mmo_set_key(&mm, MMO_ART_2, 0, KEY_3) == MMO_ART_3);   // takes KEY_3 from ART_3
    input_mmo_line(&mm, MMO_ART_3, line, sizeof line);
    CHECK(!strcmp(line, "none"));
    CHECK(input_mmo_set_key(&mm, MMO_ART_2, 0, KEY_2) == -1);
    input_mmo_line(&mm, MMO_ART_2, line, sizeof line);
    CHECK(!line[0]);   // back to default KEY_2 -> empty line
}

// ---- the relay, with three clients on loopback

static uint8_t *rbuf;
static size_t rcap, rn;

static int send_out(PlatSock s, int type, const MpOut *o) { return mp_send(s, type, o->b, o->n); }

// The next message of this type, skipping the others (the relay sends MP_ONLINE after every change); 0 on none.
static int expect(PlatSock s, int type) {
    for (int t; (t = mp_recv(s, &rbuf, &rcap, &rn)) > 0;)
        if (t == type) return 1;
    return 0;
}

static PlatSock connect_full(uint16_t port, int mode, uint16_t gver, uint32_t aoc, const char *name, const char *pass, int *welcome) {
    PlatSock s = plat_tcp_connect("localhost", port);
    if (s == PLAT_SOCK_NONE) return s;
    plat_tcp_recv_timeout(s, 5000);   // a test that waits for nothing fails instead of hanging
    MpOut o = {0};
    mp_put_u8(&o, MP_VERSION & 0xff), mp_put_u8(&o, MP_VERSION >> 8);
    mp_put_u8(&o, gver & 0xff), mp_put_u8(&o, gver >> 8);
    mp_put_u32(&o, aoc);
    mp_put_u8(&o, mode), mp_put_u8(&o, ALL);
    mp_put_str(&o, name), mp_put_str(&o, pass);
    send_out(s, MP_HELLO, &o);
    int t = mp_recv(s, &rbuf, &rcap, &rn);
    *welcome = t == MP_WELCOME;
    return s;
}

static PlatSock connect_mode(uint16_t port, int mode, const char *name, const char *pass, int *welcome) {
    return connect_full(port, mode, MP_GAME_VERSION, 0, name, pass, welcome);
}

static PlatSock connect_as(uint16_t port, const char *name, const char *pass, int *welcome) {
    return connect_mode(port, MP_MODE_BASE, name, pass, welcome);
}

static void state_ex(PlatSock s, int current, int busy, int has) {
    MpOut o = {0};
    mp_put_u8(&o, current), mp_put_u8(&o, busy), mp_put_u8(&o, has);
    mp_put_u32(&o, (uint32_t)(plat_now_ns() / 1000000));
    send_out(s, MP_STATE, &o);
}

static void state(PlatSock s, int current) { state_ex(s, current, 0, ALL); }

static void trade(PlatSock s, int want, int give) {
    MpOut o = {0};
    mp_put_u8(&o, want), mp_put_u8(&o, give);
    send_out(s, MP_TRADE, &o);
}

static void named(PlatSock s, int type, const char *name) {
    MpOut o = {0};
    mp_put_str(&o, name);
    send_out(s, type, &o);
}

static int received_pose(PlatSock s, const char *sender, MpPose *p) {
    for (int type; (type = mp_recv(s, &rbuf, &rcap, &rn)) > 0;) {
        if (type != MP_PEER && type != MP_PEER_MOTION) continue;
        MpIn in = {rbuf, rbuf + rn, 0};
        char who[MP_NAME];
        mp_get_str(&in, who);
        if (!mp_name_eq(who, sender)) return 0;
        if (type == MP_PEER) return mp_pose_get(p, &in) ? type : 0;
        return mp_motion_get(p, &in) ? type : 0;
    }
    return 0;
}

typedef struct {
    PlatSock tcp, udp;
    uint8_t cookie[MP_UDP_COOKIE];
} DatagramPeer;

static MpOut udp_header(const DatagramPeer *peer, int type) {
    MpOut out = {0};
    mp_put_u8(&out, type);
    memcpy(out.b + out.n, peer->cookie, sizeof peer->cookie);
    out.n += sizeof peer->cookie;
    return out;
}

static DatagramPeer connect_udp(uint16_t port, const char *name) {
    DatagramPeer peer = {.tcp = PLAT_SOCK_NONE, .udp = PLAT_SOCK_NONE};
    int welcome = 0;
    peer.tcp = connect_as(port, name, "pw", &welcome);
    CHECK(welcome && rn == sizeof peer.cookie);
    if (!welcome || rn != sizeof peer.cookie) return peer;
    memcpy(peer.cookie, rbuf, rn);
    peer.udp = plat_udp_peer(peer.tcp);
    CHECK(peer.udp != PLAT_SOCK_NONE);
    if (peer.udp == PLAT_SOCK_NONE) return peer;
    MpOut probe = udp_header(&peer, MP_UDP_PROBE);
    mp_put_u32(&probe, 1);
    CHECK(plat_udp_send(peer.udp, NULL, probe.b, probe.n));
    uint8_t reply[MP_UDP_LIMIT];
    long length = plat_udp_recv(peer.udp, NULL, reply, sizeof reply);
    CHECK(length == (long)probe.n + 12 && !memcmp(reply, probe.b, probe.n));
    uint8_t ready = 1;
    CHECK(mp_send(peer.tcp, MP_UDP_PROBE, &ready, sizeof ready));
    return peer;
}

static MpOut datagram(const DatagramPeer *peer, const MpPose *pose) {
    MpOut out = udp_header(peer, MP_MOTION);
    mp_motion_put(&out, pose);
    return out;
}

static int received_motion(const DatagramPeer *peer, const char *sender, MpPose *pose) {
    uint8_t packet[MP_UDP_LIMIT];
    long length = plat_udp_recv(peer->udp, NULL, packet, sizeof packet);
    if (length <= 1 + MP_UDP_COOKIE || packet[0] != MP_PEER_MOTION || memcmp(packet + 1, peer->cookie, MP_UDP_COOKIE)) return 0;
    MpIn in = {packet + 1 + MP_UDP_COOKIE, packet + length, 0};
    char name[MP_NAME];
    mp_get_str(&in, name);
    return mp_name_eq(name, sender) && mp_motion_get(pose, &in);
}

static void full_pose(PlatSock tcp, const MpPose *pose) {
    MpOut out = {0};
    mp_pose_put(&out, pose);
    CHECK(!out.bad && send_out(tcp, MP_POSE, &out));
}

static void delayed_correction(uint16_t port) {
    DatagramPeer viewer = connect_udp(port, "Delayed");
    if (viewer.udp != PLAT_SOCK_NONE) {
        MpPose pose = {.map = 53, .chr = NOAH, .sample_ms = 100}, received, correction;
        full_pose(viewer.tcp, &pose);
        state(viewer.tcp, MIO);
        CHECK(expect(viewer.tcp, MP_PING));
        CHECK(mp_client_connect("Runner", "localhost", port, "pw", 0));
        for (int index = 0; index < 500 && mp_client_active() != MP_LINK_UP; index++) plat_sleep_ms(2);
        CHECK(mp_client_active() == MP_LINK_UP);
        mp_client_pose(&pose);
        CHECK(received_pose(viewer.tcp, "Runner", &received) && received.map == pose.map);
        uint32_t first = received.sample_ms;
        uint64_t start = plat_now_ns();
        while (plat_now_ns() - start < 450000000ull) {
            plat_sleep_ms(8);
            pose.sample_ms = first + (uint32_t)((plat_now_ns() - start) / 1000000);
            pose.pos[0] += 0.02f;
            mp_client_pose(&pose);
        }
        // Only consume UDP. Ordinary movement must stay applicable beyond the 250 ms reliable correction.
        while (received_motion(&viewer, "Runner", &received)) {}
        CHECK(received.sample_ms > first + 350 && received.pos[0] > 0);
        CHECK(received_pose(viewer.tcp, "Runner", &correction) && correction.baseline == received.baseline && correction.sample_ms < received.sample_ms);
        mp_client_disconnect();
    }
    plat_tcp_close(viewer.udp);
    plat_tcp_close(viewer.tcp);
}

static void datagrams(uint16_t port) {
    DatagramPeer sender = connect_udp(port, "Moving"), viewer = connect_udp(port, "Watching");
    int welcome = 0;
    PlatSock fallback = connect_as(port, "Stream", "pw", &welcome);
    CHECK(welcome);
    if (sender.udp != PLAT_SOCK_NONE && viewer.udp != PLAT_SOCK_NONE && welcome) {
        MpPose pose = {.map = 51, .sample_ms = 100, .baseline = 9, .chr = NOAH}, on_udp, on_tcp;
        full_pose(viewer.tcp, &pose);
        state(viewer.tcp, MIO);
        CHECK(expect(viewer.tcp, MP_PING));
        full_pose(fallback, &pose);
        state(fallback, MIO);
        CHECK(expect(fallback, MP_PING));
        CHECK(received_pose(viewer.tcp, "Stream", &on_udp));
        full_pose(sender.tcp, &pose);
        CHECK(received_pose(viewer.tcp, "Moving", &on_udp) && on_udp.baseline == pose.baseline);
        CHECK(received_pose(fallback, "Moving", &on_tcp) && on_tcp.baseline == pose.baseline);
        pose.sample_ms += 2, pose.pos[0] = 2;
        MpOut current = datagram(&sender, &pose);
        CHECK(plat_udp_send(sender.udp, NULL, current.b, current.n));
        CHECK(received_motion(&viewer, "Moving", &on_udp) && on_udp.pos[0] == 2);
        CHECK(received_pose(fallback, "Moving", &on_tcp) == MP_PEER_MOTION && on_tcp.sample_ms == pose.sample_ms && on_tcp.pos[0] == 2);
        CHECK(plat_udp_send(sender.udp, NULL, current.b, current.n)); // duplicate
        pose.sample_ms--, pose.pos[0] = 1;
        MpOut late = datagram(&sender, &pose);
        CHECK(plat_udp_send(sender.udp, NULL, late.b, late.n)); // old
        pose.sample_ms += 3, pose.pos[0] = 4;
        current = datagram(&sender, &pose);
        CHECK(plat_udp_send(sender.udp, NULL, current.b, current.n)); // sample 103 was lost
        CHECK(received_motion(&viewer, "Moving", &on_udp) && on_udp.pos[0] == 4);
        CHECK(received_pose(fallback, "Moving", &on_tcp) && on_tcp.pos[0] == 4);

        // Motion captured before leaving the zone must not move a re-entering character, even with a newer timestamp.
        pose.sample_ms += 100;
        late = datagram(&sender, &pose);
        pose.map = 0, pose.baseline++;
        full_pose(sender.tcp, &pose);
        CHECK(received_pose(viewer.tcp, "Moving", &on_udp) && !on_udp.map);
        CHECK(received_pose(fallback, "Moving", &on_tcp) && !on_tcp.map);
        pose.map = 51, pose.pos[0] = 30, pose.sample_ms -= 99, pose.baseline++;
        full_pose(sender.tcp, &pose);
        CHECK(received_pose(viewer.tcp, "Moving", &on_udp) && on_udp.pos[0] == 30 && on_udp.baseline == pose.baseline);
        CHECK(received_pose(fallback, "Moving", &on_tcp) && on_tcp.baseline == pose.baseline);
        CHECK(plat_udp_send(sender.udp, NULL, late.b, late.n));
        pose.pos[0]++, pose.sample_ms++;
        current = datagram(&sender, &pose);
        CHECK(plat_udp_send(sender.udp, NULL, current.b, current.n));
        CHECK(received_motion(&viewer, "Moving", &on_udp) && on_udp.pos[0] == 31);
        CHECK(received_pose(fallback, "Moving", &on_tcp) && on_tcp.pos[0] == 31);
        uint8_t blocked = 0;
        CHECK(mp_send(viewer.tcp, MP_UDP_PROBE, &blocked, 1));
        state(viewer.tcp, MIO);
        CHECK(expect(viewer.tcp, MP_PING));
        pose.pos[0]++, pose.sample_ms++;
        current = datagram(&sender, &pose);
        CHECK(plat_udp_send(sender.udp, NULL, current.b, current.n));
        CHECK(received_pose(viewer.tcp, "Moving", &on_udp) == MP_PEER_MOTION && on_udp.pos[0] == 32);
    }
    plat_tcp_close(sender.udp);
    plat_tcp_close(viewer.udp);
    plat_tcp_close(sender.tcp);
    plat_tcp_close(viewer.tcp);
    plat_tcp_close(fallback);
}

static void grant_support(MpPose *p) {
    p->healed[MIO] = 23;
    p->cleanse_seq[MIO] = 4;
}

static int party_msg(PlatSock s, MpParty *p) {
    if (!expect(s, MP_PARTY)) return 0;
    MpIn in = {rbuf, rbuf + rn, 0};
    return mp_party_get(p, &in);
}

// The game's client against the relay, with Alice on a raw connection.
static int view_until(MpView *v, int (*ok)(const MpView *)) {
    for (int i = 0; i < 1000; i++, plat_sleep_ms(10)) {
        mp_client_view(v);
        if (ok(v)) return 1;
    }
    return 0;
}
static int up(const MpView *v) { return v->link == MP_LINK_UP && v->online_n == 3; }
static int invited(const MpView *v) { return !strcmp(v->invited_by, "Alice"); }
static int invite_gone(const MpView *v) { return !v->invited_by[0]; }
static int busy_invite(const MpView *v) { return invited(v) && !strcmp(v->note, "not during a battle"); }
static int partied(const MpView *v) { return v->party.n == 2 && mp_party_find(&v->party, "Dana") == 1; }
static int sees_alice(const MpView *v) { return v->peers_n == 1 && !strcmp(v->peers[0].name, "Alice"); }
static int alice_away(const MpView *v) { return sees_alice(v) && v->peers[0].pose.map == 3; }
static int alice_scoring(const MpView *v) { return sees_alice(v) && v->peers[0].pose.chain_phase == 105; }
static int alice_ready(const MpView *v) { return sees_alice(v) && v->peers[0].pose.chain_finisher_ready == 2; }
static int no_peers(const MpView *v) { return v->peers_n == 0; }
static int noah_is_danas(const MpView *v) { return v->party.n == 2 && v->party.owner[NOAH] == 1; }
static int offer_shown(const MpView *v) { return !strcmp(v->offer_from, "Alice") && v->offer_want == NOAH; }
static int offer_gone(const MpView *v) { return !v->offer_from[0]; }
static int dana_is_fr(const MpView *v) {
    if (v->link != MP_LINK_UP) return 0;
    for (int i = 0; i < v->online_n; i++)
        if (mp_name_eq(v->online[i].name, "Dana")) return v->online[i].mode == MP_MODE_FR;
    return 0;
}
static int build_arrived(const MpView *v) {
    (void)v;
    static uint8_t tmp[MP_BUILD_DATA];
    uint8_t chr = 0;
    return mp_client_build_take(NOAH, "Alice", &chr, tmp) && chr == 1 && tmp[0] == 99 && tmp[MP_BUILD_BYTES] == 0x05;
}
static int hero_build_arrived(const MpView *v) {
    (void)v;
    static uint8_t tmp[MP_BUILD_DATA];
    uint8_t chr = 0;
    return mp_client_build_take(HERO, "Alice", &chr, tmp) && chr == 28 && tmp[0] == 77;
}

static int next_loot(MpLoot *drop) {
    for (int i = 0; i < 500; i++) {
        int type = mp_client_loot_take(drop);
        if (type) return type;
        plat_sleep_ms(2);
    }
    return 0;
}

static int received_loot(PlatSock peer, int type, const uint32_t *keys, int count) {
    int seen = 0;
    while (seen < count) {
        if (!expect(peer, type)) return 0;
        MpIn in = {rbuf, rbuf + rn, 0};
        while (in.p < in.end) {
            MpLoot drop;
            if (seen >= count || !mp_loot_get(&drop, type, &in) || drop.key != keys[seen++]) return 0;
        }
    }
    return 1;
}

static int item_arrived(const MpView *v) {
    (void)v;
    MpItem it;
    return mp_client_item_take(&it) && !strcmp(it.from, "Alice") && it.kind == MP_ITEM_BAG && it.item_id == 2001 && it.count == 3;
}

static int got_story_skips(const MpView *v) {
    return v->skipped[0].event == 10002 && v->skipped[1].event == 10001 &&
           v->skipped[0].map == 17 && !strcmp(v->skipped[0].name, "Alice") &&
           v->skipped[1].started && v->skipped[1].started <= v->skipped[1].ns && v->skipped[0].started == v->skipped[1].ns;
}

static void tutorial_actions(PlatSock peer, const MpParty *party) {
    int alice = mp_party_pick(party, mp_party_find(party, "Alice"), 0);
    int dana = mp_party_pick(party, mp_party_find(party, "Dana"), 0);
    CHECK(alice >= 0 && dana >= 0);
    MpTutorialAction action = {.map = 9, .enemy = 456, .tutorial = 5, .step = 19, .story = 1005, .type = 10002, .slot = (uint8_t)alice, .payload = {6, 0, 1}};
    MpOut out = {0};
    mp_tutorial_action_put(&out, &action);
    mp_client_send(MP_TUTORIAL_ACTION, &out);   // Dana cannot claim Alice's Art
    action.slot = (uint8_t)dana;
    action.map++;
    out.n = 0;
    mp_tutorial_action_put(&out, &action);
    mp_client_send(MP_TUTORIAL_ACTION, &out);
    action.map--;
    out.n = 0;
    mp_tutorial_action_put(&out, &action);
    mp_client_send(MP_TUTORIAL_ACTION, &out);
    CHECK(expect(peer, MP_TUTORIAL_ACTION));
    MpIn in = {rbuf, rbuf + rn, 0};
    MpTutorialAction received = {0};
    mp_get_str(&in, received.from);
    CHECK(mp_tutorial_action_get(&received, &in) && received.map == 9 && received.slot == dana && !strcmp(received.from, "Dana"));
    CHECK(!mp_client_tutorial_kept());   // a game keeps no reports of its own: its lesson heard the actions themselves

    // Two identical hits at step 19 count twice. Step 25 can arrive while the reader is still on 19.
    action.slot = (uint8_t)alice;
    const struct { uint16_t step, tutorial, type; uint8_t art, home; } reports[] = {
        {19, 5, 10002, 6, 12}, {25, 5, 10002, 6}, {18, 5, 10002, 6}, {19, 5, 10002, 6},
        {25, 7, 10002, 6}, {29, 5, 10003, 17}, {29, 5, 10002, 6}, {19, 5, 10002, 6},
    };
    for (unsigned i = 0; i < sizeof reports / sizeof *reports; i++) {
        action.step = reports[i].step;
        action.tutorial = reports[i].tutorial;
        action.type = reports[i].type;
        action.payload[0] = reports[i].art;
        action.home[2] = reports[i].home;
        out.n = 0;
        mp_tutorial_action_put(&out, &action);
        CHECK(send_out(peer, MP_TUTORIAL_ACTION, &out));
    }
    for (int wait = 0; !mp_client_tutorial_pending() && wait < 500; wait++) plat_sleep_ms(2);
    CHECK(mp_client_tutorial_pending() && !mp_client_tutorial_take(&received, 9, 1005, 0, 0, NULL, 0));
    for (int hit = 0; hit < 2; hit++) {
        int got = 0;
        for (int wait = 0; !got && wait < 500; wait++, plat_sleep_ms(2)) got = mp_client_tutorial_take(&received, 9, 1005, 5, 19, &action, 19);
        CHECK(got && received.step == 19 && received.home[2] == 0 && received.payload[2] && !strcmp(received.from, "Alice"));
    }
    CHECK(!mp_client_tutorial_take(&received, 9, 1005, 5, 19, &action, 19));
    MpEncounter defeat = {.from = "Dana", .kind = MP_DEFEAT, .map = 9, .id = 456, .home = {0.3f}};
    uint16_t point = 0;
    CHECK(mp_client_tutorial_defeat(&defeat, &point) && point == 1005);   // Alice's Art, Dana's enemy
    defeat.home[0] = 1.0f;
    CHECK(!mp_client_tutorial_defeat(&defeat, &point));
    defeat.home[0] = 0;
    defeat.nth = 1;
    CHECK(!mp_client_tutorial_defeat(&defeat, &point));
    defeat.nth = 0;
    strcpy(defeat.from, "Outside");
    CHECK(!mp_client_tutorial_defeat(&defeat, &point));
    strcpy(defeat.from, "Dana");
    action.home[2] = 12.3f;
    CHECK(mp_client_tutorial_take(&received, 9, 1005, 5, 19, &action, 29) && received.home[2] == 12);
    CHECK(!mp_client_tutorial_take(&received, 9, 1005, 5, 19, &action, 29));
    action.home[2] = 0;
    CHECK(mp_client_tutorial_take(&received, 9, 1005, 5, 25, &action, 25) && received.step == 25);
    CHECK(!mp_client_tutorial_take(&received, 9, 1005, 5, 25, &action, 28));
    CHECK(mp_client_tutorial_take(&received, 9, 1005, 5, 25, &action, 29) && received.type == 10003 && received.payload[0] == 17);
    CHECK(!mp_client_tutorial_take(&received, 9, 1005, 5, 25, &action, 29));
    CHECK(mp_client_tutorial_take(&received, 9, 1005, 5, 29, &action, 29) && received.type == 10002 && received.payload[0] == 6);
    CHECK(!mp_client_tutorial_take(&received, 9, 1005, 5, 29, &action, 29));
    CHECK(!mp_client_tutorial_take(&received, 9, 1005, 7, 25, &action, 25));
    CHECK(!mp_client_tutorial_take(NULL, 0, 0, 0, 0, NULL, 0) && !mp_client_tutorial_pending());
    CHECK(!mp_client_tutorial_defeat(&defeat, &point));

    // The reports stay after the fight. This run of lesson 5 heard its step 19, 25 and 29 reports from the queue.
    CHECK(mp_client_tutorial_kept() && !mp_client_tutorial_kept_take(&received, 5, 19, 456, 19));
    // A later run of the lesson, in Dana's own copy of the encounter, hears each of them once more.
    mp_client_tutorial_rewind(5);
    CHECK(!mp_client_tutorial_kept_take(&received, 5, 19, 457, 19));   // another enemy type is another encounter
    CHECK(!mp_client_tutorial_kept_take(&received, 5, 17, 456, 17));   // still on a tips card
    for (int hit = 0; hit < 3; hit++)
        CHECK(mp_client_tutorial_kept_take(&received, 5, 19, 456, 19) && received.step == 19 && received.type == 10002 &&
              received.payload[0] == 6 && received.payload[2] && !strcmp(received.from, "Alice"));
    CHECK(!mp_client_tutorial_kept_take(&received, 5, 19, 456, 19));
    CHECK(mp_client_tutorial_kept_take(&received, 5, 25, 456, 29) && received.step == 25 && received.type == 10002);
    CHECK(mp_client_tutorial_kept_take(&received, 5, 25, 456, 29) && received.step == 29 && received.type == 10003 && received.payload[0] == 17);
    CHECK(!mp_client_tutorial_kept_take(&received, 5, 25, 456, 29));
    CHECK(mp_client_tutorial_kept_take(&received, 5, 29, 456, 29) && received.type == 10002);
    CHECK(!mp_client_tutorial_kept_take(&received, 5, 29, 456, 29));   // step 25 already heard the started Art
    // The queue dropped these two for the wrong step and lesson; they were kept all the same.
    CHECK(mp_client_tutorial_kept_take(&received, 5, 18, 456, 18) && received.step == 18 && !mp_client_tutorial_kept_take(&received, 5, 18, 456, 18));
    CHECK(mp_client_tutorial_kept_take(&received, 7, 25, 456, 25) && received.tutorial == 7 && !mp_client_tutorial_kept_take(&received, 7, 25, 456, 25));
    // A report is heard once, from the queue or from the kept set, whichever asks first.
    action.tutorial = 5, action.step = 19, action.type = 10002, action.payload[0] = 6, action.home[2] = 0;
    for (int kept_first = 0; kept_first < 2; kept_first++) {
        out.n = 0;
        mp_tutorial_action_put(&out, &action);
        CHECK(send_out(peer, MP_TUTORIAL_ACTION, &out));
        for (int wait = 0; !mp_client_tutorial_pending() && wait < 500; wait++) plat_sleep_ms(2);
        if (kept_first) {
            CHECK(mp_client_tutorial_kept_take(&received, 5, 19, 456, 19) && !mp_client_tutorial_pending());
            CHECK(!mp_client_tutorial_take(&received, 9, 1005, 5, 19, &action, 19));
        }
        else {
            CHECK(mp_client_tutorial_take(&received, 9, 1005, 5, 19, &action, 19));
            CHECK(!mp_client_tutorial_kept_take(&received, 5, 19, 456, 19));
        }
    }
    // Only the lesson that starts over is rewound.
    mp_client_tutorial_rewind(7);
    CHECK(!mp_client_tutorial_kept_take(&received, 5, 19, 456, 19) && mp_client_tutorial_kept_take(&received, 7, 25, 456, 25));

    // How far each member's battle lesson came. Dana's own steps go to the party and are not kept here.
    mp_client_tutorial_step(5, 24);
    CHECK(expect(peer, MP_TUTORIAL_STEP));
    in = (MpIn){rbuf, rbuf + rn, 0};
    MpTutorialStep step = {0};
    mp_get_str(&in, step.from);
    CHECK(mp_tutorial_step_get(&step, &in) && step.tutorial == 5 && step.step == 24 && !strcmp(step.from, "Dana"));
    CHECK(!mp_client_tutorial_passed(5, 0, NULL, NULL));
    // Alice's lesson 5 passed step 30, then started over and passed 26 (a lost fight): 30 stays. Lesson 7 ended.
    const MpTutorialStep steps[] = {{.tutorial = 5, .step = 24}, {.tutorial = 5, .step = 30}, {.tutorial = 5, .step = 26},
                                    {.tutorial = 7, .step = MP_LESSON_ENDED}};
    for (unsigned i = 0; i < sizeof steps / sizeof *steps; i++) {
        out.n = 0;
        mp_tutorial_step_put(&out, &steps[i]);
        CHECK(send_out(peer, MP_TUTORIAL_STEP, &out));
    }
    int ended = 0;
    for (int wait = 0; !ended && wait < 500; wait++, plat_sleep_ms(2)) ended = mp_client_tutorial_passed(7, MP_LESSON_ENDED, NULL, NULL);
    char who[MP_NAME] = "";
    CHECK(ended && mp_client_tutorial_passed(5, 30, NULL, who) && !strcmp(who, "Alice"));
    CHECK(mp_client_tutorial_passed(5, 25, "Alice", NULL) && !mp_client_tutorial_passed(5, 31, NULL, NULL));
    CHECK(!mp_client_tutorial_passed(5, 25, "Dana", NULL) && !mp_client_tutorial_passed(5, MP_LESSON_ENDED, NULL, NULL));
    CHECK(mp_client_tutorial_passed(7, 3, "Alice", NULL) && !mp_client_tutorial_passed(6, 0, NULL, NULL) && !mp_client_tutorial_passed(0, 0, NULL, NULL));

    // Finished quests: Dana's go to the party with her name; Alice's are kept by name.
    MpQuests mine = {.n = 300, .active_n = 2};
    mine.done[0] = 0x05, mine.done[36] = 0x01;   // quests 1, 3 and 289
    mine.active[0].quest = 125, mine.active[0].purpose = 743, mine.active[0].ready = 1;
    mine.active[1].quest = 120, mine.active[1].purpose = 722;
    mine.lessons_n = MP_LESSON_FLAG_BYTES, mine.lessons[3] = 0x40, mine.lessons[63] = 0x80;   // flags 20982 and 21463
    mine.doors_n = MP_DOOR_FLAG_BYTES, mine.doors[5] = 0x30, mine.doors[125] = 0x01;   // doors 41 and 42 (flags 10892, 10893), 997
    mp_client_quests(&mine);
    CHECK(expect(peer, MP_QUESTS));
    in = (MpIn){rbuf, rbuf + rn, 0};
    MpQuests heard = {0};
    mp_get_str(&in, heard.from);
    CHECK(mp_quests_get(&heard, &in) && heard.n == 300 && !strcmp(heard.from, "Dana"));
    CHECK(heard.active_n == 2 && heard.active[0].quest == 125 && heard.active[0].purpose == 743 && heard.active[0].ready == 1 &&
          heard.active[1].quest == 120 && heard.active[1].purpose == 722 && !heard.active[1].ready);
    CHECK(mp_quest_done(&heard, 1) && !mp_quest_done(&heard, 2) && mp_quest_done(&heard, 3) && mp_quest_done(&heard, 289) &&
          !mp_quest_done(&heard, 290) && !mp_quest_done(&heard, 0) && !mp_quest_done(&heard, 301));
    CHECK(heard.lessons_n == MP_LESSON_FLAG_BYTES && heard.lessons[3] == 0x40 && heard.lessons[63] == 0x80 && !heard.lessons[4]);
    CHECK(heard.doors_n == MP_DOOR_FLAG_BYTES && heard.doors[5] == 0x30 && heard.doors[125] == 0x01 && !heard.doors[4]);
    MpQuests alices = {.n = 120};
    alices.done[14] = 0x80;   // quest 120
    out.n = 0;
    mp_quests_put(&out, &alices);
    CHECK(send_out(peer, MP_QUESTS, &out));
    MpQuests got = {0};
    int have = 0;
    for (int wait = 0; !have && wait < 500; wait++, plat_sleep_ms(2)) have = mp_client_quests_of("Alice", &got);
    CHECK(have && got.n == 120 && mp_quest_done(&got, 120) && !mp_quest_done(&got, 119) && !mp_client_quests_of("Dana", &got));
    out.n = 0;
    mp_put_u8(&out, (MP_QUESTS_MAX + 1) & 0xff), mp_put_u8(&out, (MP_QUESTS_MAX + 1) >> 8);   // more quests than any game has
    in = (MpIn){out.b, out.b + out.n, 0};
    CHECK(!mp_quests_get(&got, &in));
    out.n = 0;
    mp_put_u8(&out, 0), mp_put_u8(&out, 0), mp_put_u8(&out, MP_QUESTS_ACTIVE + 1);   // more active quests than kept
    in = (MpIn){out.b, out.b + out.n, 0};
    CHECK(!mp_quests_get(&got, &in));
    out.n = 0;
    mp_put_u8(&out, 0), mp_put_u8(&out, 0), mp_put_u8(&out, 0), mp_put_u8(&out, MP_LESSON_FLAG_BYTES + 1);   // more lesson bytes than kept
    in = (MpIn){out.b, out.b + out.n, 0};
    CHECK(!mp_quests_get(&got, &in));

    // The party's Info: Dana's goes to the party with her name, at once and not again while nothing changed; Alice's
    // is kept by name.
    MpInfo info = {.n = MP_INFO_ITEMS, .m = 197};
    info.owned[0] = 0x60, info.owned[1] = 0x80;   // Info 14006, 14007 and 14016
    info.owned[99] = 0x80;                        // Info 14800, the box's last
    info.held[3] = 0x02;                          // discussion 25
    mp_client_info(&info);
    CHECK(expect(peer, MP_INFO));
    in = (MpIn){rbuf, rbuf + rn, 0};
    MpInfo heard_info = {0};
    mp_get_str(&in, heard_info.from);
    CHECK(mp_info_get(&heard_info, &in) && !strcmp(heard_info.from, "Dana") && heard_info.n == MP_INFO_ITEMS && heard_info.m == 197);
    CHECK(mp_info_owns(&heard_info, 14006) && mp_info_owns(&heard_info, 14007) && mp_info_owns(&heard_info, 14016) &&
          mp_info_owns(&heard_info, 14800) && !mp_info_owns(&heard_info, 14008) && !mp_info_owns(&heard_info, 14000) &&
          !mp_info_owns(&heard_info, 14801));
    CHECK(mp_info_held(&heard_info, 25) && !mp_info_held(&heard_info, 24) && !mp_info_held(&heard_info, 197));
    mp_client_info(&info);   // unchanged: nothing goes out
    info.owned[2] = 0x01;    // Info 14017 heard
    mp_client_info(&info);
    CHECK(expect(peer, MP_INFO));
    in = (MpIn){rbuf, rbuf + rn, 0};
    mp_get_str(&in, heard_info.from);
    CHECK(mp_info_get(&heard_info, &in) && mp_info_owns(&heard_info, 14017) && mp_info_owns(&heard_info, 14016));
    MpInfo alices_info = {.n = 20, .m = 9};
    alices_info.owned[1] = 0x41, alices_info.owned[2] = 0xff;   // 14009, 14015 and 14017..14020; the bits past n are not hers
    alices_info.held[1] = 0x03;                                 // discussion 8; 9 is past m
    out.n = 0;
    mp_info_put(&out, &alices_info);
    CHECK(send_out(peer, MP_INFO, &out));
    MpInfo got_info = {0};
    have = 0;
    for (int wait = 0; !have && wait < 500; wait++, plat_sleep_ms(2)) have = mp_client_info_of("Alice", &got_info);
    CHECK(have && mp_info_owns(&got_info, 14009) && mp_info_owns(&got_info, 14015) && mp_info_owns(&got_info, 14020) &&
          !mp_info_owns(&got_info, 14021) && !mp_info_owns(&got_info, 14016) && mp_info_held(&got_info, 8) &&
          !mp_info_held(&got_info, 9) && !mp_client_info_of("Dana", &got_info));
    out.n = 0;
    mp_put_u8(&out, (MP_INFO_ITEMS + 1) & 0xff), mp_put_u8(&out, (MP_INFO_ITEMS + 1) >> 8);   // more Info than a box holds
    in = (MpIn){out.b, out.b + out.n, 0};
    CHECK(!mp_info_get(&got_info, &in));
}

static void client(uint16_t port, PlatSock a) {
    MpView v;
    MpStatus st;
    // malformed mp_server strings rejected without connecting
    const char *bad_srv[] = {"127.0.0.1: 80", "127.0.0.1:+80", "foo[bar", "[::1", "127.0.0.1:99999"};
    for (size_t i = 0; i < sizeof bad_srv / sizeof *bad_srv; i++) {
        snprintf(server, sizeof server, "%s", bad_srv[i]);
        CHECK(!mp_client_start());
        mp_client_status(&st);
        CHECK(st.link == MP_LINK_REJECTED && st.note[0] != 0);
    }
    // mp_host=1 on a port already taken must fail cleanly with MP_LINK_REJECTED, never silently connect
    host_flag = 1, host_port = port, server[0] = 0;
    CHECK(!mp_client_start());
    mp_client_status(&st);
    CHECK(st.link == MP_LINK_REJECTED && st.note[0] != 0);
    host_flag = 0, host_port = 0;

    snprintf(server, sizeof server, "127.0.0.1:%u", port);
    CHECK(mp_client_start());
    mp_client_state(SENA, 0, ALL);   // concurrent state update while client_main sends MP_HELLO
    CHECK(!strcmp(mp_client_name(), "Dana"));
    CHECK(view_until(&v, up));
    mp_client_status(&st);
    CHECK(st.link == MP_LINK_UP && st.online_n == 3 && !st.party.n && !st.note[0]);
    MpPose lobby = {.map = 17, .chr = SENA};
    MpOut resident = {0};
    mp_pose_put(&resident, &lobby), send_out(a, MP_POSE, &resident);
    mp_client_pose(&lobby);
    CHECK(view_until(&v, sees_alice) && v.peers[0].pose.map == 17);
    lobby.map = 18;
    mp_client_pose(&lobby);
    mp_client_view(&v);
    CHECK(no_peers(&v));
    named(a, MP_INVITE, "Dana");
    CHECK(view_until(&v, invited));
    mp_client_send_name(MP_INVITED, "Alice");
    CHECK(expect(a, MP_REFUSED) && rn == strlen("Dana declined your invitation") && !memcmp(rbuf, "Dana declined your invitation", rn));
    CHECK(view_until(&v, invite_gone));
    named(a, MP_INVITE, "Dana");
    CHECK(view_until(&v, invited));
    mp_client_state(SENA, 1, ALL);
    mp_client_send_name(MP_ACCEPT, "Alice");
    CHECK(view_until(&v, busy_invite));
    mp_client_status(&st);
    CHECK(st.note_ns > 0 && st.note_ns <= plat_now_ns());
    mp_client_state(SENA, 0, ALL);
    mp_client_send_name(MP_ACCEPT, "Alice");
    mp_client_send_name(MP_ACCEPT, "Alice");   // a double click shares the first answer
    CHECK(view_until(&v, partied));
    CHECK(view_until(&v, sees_alice) && v.peers[0].pose.map == 17);
    CHECK(received_pose(a, "Dana", &lobby) && lobby.map == 18);
    lobby = (MpPose){.map = 17, .event = "movie", .event_held = 4};
    for (lobby.event_id = 10001; lobby.event_id <= 10002; lobby.event_id++) {
        resident = (MpOut){0};
        mp_pose_put(&resident, &lobby), send_out(a, MP_POSE, &resident);
    }
    lobby = (MpPose){0};
    resident = (MpOut){0};
    mp_pose_put(&resident, &lobby), send_out(a, MP_POSE, &resident);
    CHECK(view_until(&v, got_story_skips));
    MpPose me = {.map = 9, .pos = {4, 5, 6}, .yaw = 1, .chr = SENA};
    MpOut o = {0};
    mp_pose_put(&o, &me), send_out(a, MP_POSE, &o);   // Alice moves to map 9 first
    mp_client_pose(&me);
    MpPose received;
    CHECK(received_pose(a, "Dana", &received) == MP_PEER && received.map == me.map);
    // Alternate tiny movements and stops. Each must arrive before another game sample is submitted.
    uint64_t started = plat_now_ns(), last_move = started;
    for (int index = 0; index < 12; index++) {
        mp_client_stage_pose(&me);
        if (index % 4 == 0) me.pos[0] += 0.001f;
        if (index % 4 == 2) me.yaw += 0.001f;
        me.sample_ms = 100 + index;
        last_move = plat_now_ns();
        mp_client_finish_pose(&me);
        CHECK(received_pose(a, "Dana", &received) && received.sample_ms == me.sample_ms &&
              received.pos[0] == me.pos[0] && received.yaw == me.yaw);
    }
    CHECK(plat_now_ns() - started < 250000000ull);

    // A pending idle heartbeat can send while the next frame is staged. Its body must remain the finished frame.
    me.sample_ms++;
    mp_client_pose(&me);
    MpPose next = me;
    next.sample_ms++, next.pos[2]++;
    mp_client_stage_pose(&next);
    CHECK(received_pose(a, "Dana", &received) && received.sample_ms == me.sample_ms && received.pos[2] == me.pos[2]);
    CHECK(plat_now_ns() - last_move >= 100000000ull);
    mp_client_finish_pose(NULL);
    CHECK(received_pose(a, "Dana", &received) && received.sample_ms == next.sample_ms && received.pos[2] == next.pos[2]);

    // Damage and support can publish immediately during native simulation. Its final motion must retain both.
    next.foes_n = next.mates_n = 1;
    next.foes[0] = (MpFoe){.type = 42, .hp = 100, .max_hp = 100};
    next.foes[0].st_n = MP_NATIVE_STATUS_SLOTS;
    for (int index = 0; index < MP_NATIVE_STATUS_SLOTS; index++) next.foes[0].st[index] = (MpEffect){.row = (uint8_t)(index + 1), .rem_q = 87};
    next.mates[0] = (MpMate){.slot = SENA, .hp = 61, .mot_flags = 2};
    next.flags = MP_POSE_BATTLE;
    mp_client_stage_pose(&next);
    MpFoe hit = next.foes[0];
    hit.hp = 70, hit.dealt = 30;
    hit.react_seq = 1, hit.react_ev = hit.react = 4, hit.react_applier = SENA, hit.react_rem_q = 720, hit.react_max_q = 900;
    mp_client_foe_hit(next.map, 0, &hit);
    CHECK(received_pose(a, "Dana", &received) && received.sample_ms == next.sample_ms && received.foes[0].hp == 70 && received.foes[0].dealt == 30 &&
          received.foes[0].st_n == MP_NATIVE_STATUS_SLOTS && received.foes[0].st[MP_NATIVE_STATUS_SLOTS - 1].rem_q == 87);
    CHECK(received.foes[0].react == 4 && received.foes[0].react_seq == 1 && received.foes[0].react_applier == SENA && received.foes[0].react_rem_q == 720);
    MpBattleAction ability = {.seq = 31, .kind = 1, .slot = 2, .fusion = 6, .target = MP_ACTION_ALLY | MIO};
    mp_client_commit_action(next.map, SENA, 0, &ability, 0);
    ability.seq++;
    mp_client_commit_action(next.map, SENA, 0, &ability, 0);
    CHECK(received_pose(a, "Dana", &received) && received.mates[0].action.seq == 31 && received.mates[0].action.target == (MP_ACTION_ALLY | MIO));
    CHECK(received_pose(a, "Dana", &received) && !memcmp(&received.mates[0].action, &ability, sizeof ability));
    // A commit can be the first packet for a new Ouroboros form and must invalidate the previous body's motion.
    MpPose linked = received;
    linked.fused = 1u << SENA;
    mp_client_stage_pose(&linked);
    mp_client_commit_action(linked.map, SENA, 0, &ability, 0);
    ability.seq++;
    mp_client_commit_action(linked.map, SENA, 0, &ability, 1);
    CHECK(received_pose(a, "Dana", &received) && received.fused == linked.fused && received.mates[0].action.seq == ability.seq);
    uint32_t prior_form = received.baseline;
    linked.fused_forms = 1u << (SENA / 2);
    mp_client_stage_pose(&linked);
    mp_client_commit_action(linked.map, SENA, 0, &ability, 2);
    CHECK(received_pose(a, "Dana", &received) && received.fused_forms == linked.fused_forms && received.baseline != prior_form);
    mp_client_support(next.map, grant_support);
    CHECK(received_pose(a, "Dana", &received) && received.healed[MIO] == 23 && received.foes[0].hp == 70);
    next.sample_ms++;
    next.pos[1] = 9, next.flags = MP_POSE_DRAWN;
    next.mates[0].mot_hash = 88, next.mates[0].mot_flags = 1, next.mates[0].hp = 0;
    next.foes[0].yaw = 1, next.foes[0].move_speed_q = 7;
    mp_client_finish_pose(&next);
    CHECK(received_pose(a, "Dana", &received) && received.sample_ms == next.sample_ms && received.pos[1] == 9 &&
          received.flags == (MP_POSE_BATTLE | MP_POSE_DRAWN) && received.healed[MIO] == 23 && received.cleanse_seq[MIO] == 4 &&
          received.mates[0].mot_hash == 88 && received.mates[0].mot_flags == 3 && received.mates[0].hp == 61 &&
          received.foes[0].yaw == 1 && received.foes[0].move_speed_q == 7 && received.foes[0].hp == 70 && received.foes[0].dealt == 30);
    // Continue sampling stationary fighters, including the frozen phase on entry into hitstop.
    MpPose stationary = received;
    for (int sample = 0; sample < 3; sample++) {
        started = plat_now_ns();
        stationary.sample_ms += 33;
        if (sample == 1) stationary.mates[0].mot_time_q++;
        mp_client_pose(&stationary);
        CHECK(received_pose(a, "Dana", &received) && received.sample_ms == stationary.sample_ms && received.mates[0].mot_time_q == stationary.mates[0].mot_time_q);
        CHECK(plat_now_ns() - started < 200000000ull);
    }
    // A joining player advertises its native phase without setting the starter's offer flag.
    uint32_t field_baseline = received.baseline;
    stationary.chain_session = 16;
    stationary.chain_phase = 2;
    stationary.sample_ms++;
    mp_client_pose(&stationary);
    CHECK(received_pose(a, "Dana", &received) && received.chain_phase == 2 && received.baseline != field_baseline);
    uint32_t scene_baseline = received.baseline;
    stationary.chain_phase = 204;
    stationary.sample_ms++;
    mp_client_pose(&stationary);
    CHECK(received_pose(a, "Dana", &received) && received.chain_phase == 204 && received.baseline != scene_baseline);
    next.sample_ms = stationary.sample_ms;
    next.chain_session = 17, next.round = 2, next.picks = 0, next.chain_phase = 51;
    mp_client_pose(&next);
    CHECK(received_pose(a, "Dana", &received) && received.chain_session == 17);
    MpPick order = {51, {1, 1}, 1}, old_menu = {151, {1, 1}, 1};
    mp_client_chain_pick(16, 2, 0, &order);
    mp_client_chain_pick(17, 1, 0, &order);
    mp_client_chain_pick(17, 2, 1, &order);
    mp_client_chain_pick(17, 2, 0, &old_menu);
    mp_client_support(next.map, grant_support);
    CHECK(received_pose(a, "Dana", &received) && !received.pick[0].buttons && !received.pick[1].buttons);
    mp_client_chain_pick(17, 2, 0, &order);
    CHECK(received_pose(a, "Dana", &received) && received.chain_phase == 51 && !received.picks &&
          received.pick[0].menu == 51 && received.pick[0].cursor[0] == 1 && received.pick[0].buttons == 1 && received.chain_cur[0] == 1);
    next.chain_phase = 54, next.picks = 1;
    mp_client_pose(&next);
    CHECK(received_pose(a, "Dana", &received) && received.chain_phase == 54);
    MpPick art = {.menu = 54, .cursor = {SENA, 2}, .art = 3};
    mp_client_chain_pick(17, 2, 1, &art);
    CHECK(received_pose(a, "Dana", &received) && received.pick[1].art == 3 && received.pick[1].cursor[0] == SENA);
    MpPose other = me;
    other.chain_session = 17, other.round = 2, other.picks = 2, other.chain_phase = 105;
    full_pose(a, &other);
    CHECK(view_until(&v, alice_scoring));
    strcpy(next.picker, "Alice");
    next.picks = 2, next.chain_phase = 105;
    mp_client_pose(&next);
    CHECK(received_pose(a, "Dana", &received) && !received.chain_scored);
    mp_client_chain_grade(17, 2, 2, 130);
    mp_client_support(next.map, grant_support);
    CHECK(received_pose(a, "Dana", &received) && !received.chain_scored);
    strcpy(next.picker, "dana");
    mp_client_pose(&next);
    CHECK(received_pose(a, "Dana", &received) && mp_name_eq(received.picker, next.picker));
    mp_client_chain_grade(16, 2, 2, 130);
    mp_client_chain_grade(17, 1, 2, 130);
    mp_client_chain_grade(17, 2, 1, 130);
    mp_client_support(next.map, grant_support);
    CHECK(received_pose(a, "Dana", &received) && !received.chain_scored);
    mp_client_chain_grade(17, 2, 2, 130);
    CHECK(received_pose(a, "Dana", &received) && received.chain_scored == 2 && received.chain_score == 130);
    next.picks = 2, next.chain_phase = 107;
    mp_client_pose(&next);
    CHECK(received_pose(a, "Dana", &received) && !received.chain_finisher_ready && received.chain_scored == 2 && received.chain_score == 130);
    CHECK(mp_client_chain_finisher(16, 2, 2) && !mp_client_chain_finisher(17, 2, 2));
    CHECK(received_pose(a, "Dana", &received) && received.chain_finisher_ready == 2);
    other.chain_finisher_ready = 2, other.chain_phase = 107;
    full_pose(a, &other);
    CHECK(view_until(&v, alice_ready) && mp_client_chain_finisher(17, 2, 2));
    next.round = 3, next.picks = 0, next.chain_phase = 51;
    next.chain_outcome = (MpChainOutcome){.round = 2, .pick = 2, .status = 2, .tp = 203, .gain = 65, .ratio = 150, .data = {[4] = 3}};
    next.chain_reactivation.round = 2; // an empty draw is also final
    mp_client_pose(&next);
    CHECK(received_pose(a, "Dana", &received) && received.round == 3 && received.chain_outcome.round == 2 && received.chain_outcome.pick == 2 &&
          received.chain_outcome.tp == 203 && received.chain_outcome.gain == 65 && received.chain_outcome.ratio == 150 && received.chain_reactivation.round == 2);
    mp_client_status(&st);
    CHECK(!st.note[0]);
    me.pos[0] = 4;
    for (int i = 0; i < 10; i++) {   // rapid poses + concurrent views must never drop fresh peers via timestamp underflow
        send_out(a, MP_POSE, &o);
        mp_client_view(&v);
    }
    CHECK(view_until(&v, sees_alice) && v.peers[0].pose.pos[2] == 6);
    MpLoot loot = {.map = 9, .item = 2001, .count = 1, .appearance = 2, .pos = {7, 1, -3}, .launch = {0.5f}};
    CHECK(mp_client_loot_send(MP_LOOT_SPAWN, &loot) && expect(a, MP_LOOT_SPAWN));
    MpIn loot_in = {rbuf, rbuf + rn, 0};
    MpLoot orb;
    CHECK(mp_loot_get(&orb, MP_LOOT_SPAWN, &loot_in) && orb.key && orb.item == 2001 && orb.pos[2] == -3 && orb.launch[0] == 0.5f);
    CHECK(next_loot(&loot) == MP_LOOT_SPAWN && loot.key == orb.key && loot.appearance == 2);
    orb.count = 2; // the native collector rolled one bonus unit
    o = (MpOut){0};
    mp_loot_put(&o, MP_LOOT_TAKE, &orb);
    CHECK(send_out(a, MP_LOOT_TAKE, &o) && expect(a, MP_LOOT_TAKE));
    CHECK(next_loot(&loot) == MP_LOOT_TAKE && loot.key == orb.key && loot.item == orb.item && loot.count == 2);
    CHECK(mp_client_loot_send(MP_LOOT_TAKE, &orb)); // the other copy was picked up in the same frame
    loot = (MpLoot){.map = 9, .flags = 1, .count = 337, .item = 31};
    CHECK(mp_client_loot_send(MP_LOOT_SPAWN, &loot) && next_loot(&loot) == MP_LOOT_SPAWN && loot.key != orb.key);
    CHECK(mp_client_loot_send(MP_LOOT_TAKE, &loot) && next_loot(&loot) == MP_LOOT_TAKE && loot.flags == 1 && loot.count == 337);
    loot = (MpLoot){.map = 9, .count = 1, .item = 2031};
    CHECK(mp_client_loot_send(MP_LOOT_SPAWN, &loot) && next_loot(&orb) == MP_LOOT_SPAWN);
    MpEncounter event = {.kind = MP_REMATCH, .map = 9, .id = 421, .level = -1};
    tutorial_actions(a, &v.party);
    o = (MpOut){0};
    mp_encounter_put(&o, &event);
    send_out(a, MP_REMATCH, &o);
    event = (MpEncounter){.kind = MP_DEFEAT, .map = 9, .id = 88, .nth = 2, .home = {1, -2, 3}};
    o = (MpOut){0};
    mp_encounter_put(&o, &event);
    send_out(a, MP_DEFEAT, &o);
    me.map = 3, o = (MpOut){0}, mp_pose_put(&o, &me), send_out(a, MP_POSE, &o);
    CHECK(view_until(&v, alice_away));   // a party member's pose comes from any map
    // Alice's lesson report from another map is kept for later and stays out of the queue for a shared fight.
    MpTutorialAction elsewhere = {.map = 3, .enemy = 456, .tutorial = 5, .step = 40, .story = 1005, .type = 10000,
                                  .slot = (uint8_t)mp_party_pick(&v.party, mp_party_find(&v.party, "Alice"), 0)};
    MpOut report = {0};
    mp_tutorial_action_put(&report, &elsewhere);
    CHECK(send_out(a, MP_TUTORIAL_ACTION, &report));
    int kept_elsewhere = 0;
    for (int wait = 0; !kept_elsewhere && wait < 500; wait++, plat_sleep_ms(2)) kept_elsewhere = mp_client_tutorial_kept_take(&elsewhere, 5, 40, 456, 40);
    CHECK(kept_elsewhere && elsewhere.map == 3 && !mp_client_tutorial_pending());
    CHECK(expect(a, MP_LOOT_GONE));
    loot_in = (MpIn){rbuf, rbuf + rn, 0};
    CHECK(mp_loot_get(&loot, MP_LOOT_GONE, &loot_in) && loot.key == orb.key);
    MpPose return_to_field = me;
    return_to_field.map = orb.map;
    MpOut return_pose = {0};
    mp_pose_put(&return_pose, &return_to_field);
    CHECK(send_out(a, MP_POSE, &return_pose) && expect(a, MP_LOOT_SPAWN));
    loot_in = (MpIn){rbuf, rbuf + rn, 0};
    CHECK(mp_loot_get(&loot, MP_LOOT_SPAWN, &loot_in) && loot.key == orb.key && loot.item == orb.item);
    CHECK(send_out(a, MP_POSE, &o) && expect(a, MP_LOOT_GONE));
    CHECK(mp_client_loot_send(MP_LOOT_TAKE, &orb) && next_loot(&loot) == MP_LOOT_TAKE && expect(a, MP_LOOT_TAKE));
    loot_in = (MpIn){rbuf, rbuf + rn, 0};
    CHECK(mp_loot_get(&loot, MP_LOOT_TAKE, &loot_in) && loot.key == orb.key && loot.count == 1);
    CHECK(mp_client_encounter_head() == MP_REMATCH && !mp_client_encounter_take(&event, 1));
    CHECK(mp_client_encounter_take(&event, 0) && event.kind == MP_REMATCH && event.level == -1 && event.id == 421 && !strcmp(event.from, "Alice"));
    CHECK(mp_client_encounter_take(&event, 1) && event.kind == MP_DEFEAT && event.home[1] == -2 && event.nth == 2 && event.map == 9 && event.id == 88);
    CHECK(!mp_client_encounter_head() && !mp_client_encounter_take(&event, 0));
    MpOut absent = {0};
    mp_pose_put(&absent, &(MpPose){0});
    send_out(a, MP_POSE, &absent);
    uint64_t unloaded = plat_now_ns();
    CHECK(view_until(&v, no_peers) && plat_now_ns() - unloaded < 1000000000ull);
    send_out(a, MP_POSE, &o);
    CHECK(view_until(&v, alice_away));
    // all-zero first build from Dana must still be transmitted (builds_sent)
    static uint8_t zero_build[MP_BUILD_DATA];
    int dana_slot = -1;
    for (int s = 0; s < MP_BUILDS; s++)
        if (v.party.owner[s] == 1) { dana_slot = s; break; }
    CHECK(dana_slot >= 0);
    mp_client_build(dana_slot, dana_slot + 1, zero_build, 0);
    CHECK(expect(a, MP_BUILD) && rn == MP_BUILD_HDR + MP_BUILD_DATA && rbuf[0] == dana_slot && rbuf[1] == dana_slot + 1 && rbuf[2] == 0);
    // build delivery (Noah + crafted tail + Hero slot 6 with chr_id=28), rearm after load/restore, and cache purge when ownership changes
    static uint8_t build[MP_BUILD_HDR + MP_BUILD_DATA], got[MP_BUILD_DATA];
    uint8_t chr = 0;
    build[0] = NOAH, build[1] = 1, build[2] = 99, build[MP_BUILD_HDR + MP_BUILD_BYTES] = 0x05;
    mp_send(a, MP_BUILD, build, sizeof build);
    CHECK(view_until(&v, build_arrived));
    CHECK(!mp_client_build_take(NOAH, "Alice", &chr, got));
    mp_client_build_rearm();
    CHECK(!mp_client_build_take(NOAH, "Dana", &chr, got));
    CHECK(mp_client_build_take(NOAH, "Alice", &chr, got) && chr == 1 && got[0] == 99 && got[MP_BUILD_BYTES] == 0x05);
    if (v.party.owner[HERO] == 0) {
        build[0] = HERO, build[1] = 28, build[2] = 77;
        mp_send(a, MP_BUILD, build, sizeof build);
        CHECK(view_until(&v, hero_build_arrived));
    }
    // Alice gifts NOAH to Dana: stale cached build for NOAH must be purged so rearm never re-applies Alice's build
    mp_client_send_trade(MP_TRADE, NULL, NOAH, -1);
    CHECK(expect(a, MP_OFFER));
    o = (MpOut){0}, mp_put_str(&o, "Dana"), mp_put_u8(&o, NOAH), mp_put_u8(&o, -1);
    send_out(a, MP_TRADE_OK, &o);
    MpParty gone;
    CHECK(party_msg(a, &gone) && gone.n == 2 && gone.owner[NOAH] == 1);
    CHECK(view_until(&v, noah_is_danas));
    mp_client_build_rearm();
    CHECK(!mp_client_build_take(NOAH, "Alice", &chr, got));
    // Alice offers trade for NOAH, then Alice loses NOAH from has: Dana's pending offer must auto-clear
    trade(a, NOAH, -1);
    CHECK(view_until(&v, offer_shown));
    mp_client_send_trade(MP_OFFER, "Alice", NOAH, -1);
    CHECK(expect(a, MP_REFUSED) && rn == strlen("Dana declined your trade") && !memcmp(rbuf, "Dana declined your trade", rn));
    CHECK(view_until(&v, offer_gone));
    trade(a, NOAH, -1);
    CHECK(view_until(&v, offer_shown));
    state_ex(a, MIO, 0, ALL & ~(1 << NOAH));
    CHECK(party_msg(a, &gone) && gone.n == 2);
    CHECK(view_until(&v, offer_gone));
    state_ex(a, MIO, 0, ALL);
    CHECK(party_msg(a, &gone) && gone.n == 2);
    // item pickup duplication: Alice -> Dana via client queue, and Dana -> Alice via mp_client_send_item
    o = (MpOut){0};
    mp_put_u8(&o, MP_ITEM_BAG), mp_put_u8(&o, 2001 & 0xff), mp_put_u8(&o, 2001 >> 8);
    mp_put_u8(&o, 3), mp_put_u8(&o, 0), mp_put_u8(&o, 0), mp_put_u8(&o, 0);
    send_out(a, MP_ITEM, &o);
    CHECK(view_until(&v, item_arrived));
    // A paused recipient keeps every pickup until gameplay returns.
    for (int batch = 0; batch < 5; batch++) {
        for (int item = 0; item < 16; item++) {
            o.b[1] = (uint8_t)(batch * 16 + item);
            send_out(a, MP_ITEM, &o);
        }
        trade(a, NOAH, -1);
        CHECK(view_until(&v, offer_shown));
        mp_client_send_trade(MP_OFFER, "Alice", NOAH, -1);
        CHECK(expect(a, MP_REFUSED) && view_until(&v, offer_gone));
    }
    MpItem pickup;
    for (int item = 0; item < 80; item++)
        CHECK(mp_client_item_take(&pickup) && pickup.item_id == ((2001 & 0xff00) + item) && pickup.count == 3);
    CHECK(!mp_client_item_take(&pickup));
    mp_client_send_item(MP_ITEM_GOLD, 0, 500);
    CHECK(expect(a, MP_ITEM) && rn == 12 && !memcmp(rbuf + 1, "Dana", 4) && rbuf[5] == MP_ITEM_GOLD &&
          (rbuf[8] | (rbuf[9] << 8)) == 500);
    // A peer entering a field after several battles receives the entire drop list in roll order.
    loot = (MpLoot){.map = 9, .count = 1, .item = 2031};
    uint32_t keys[100];
    for (int i = 0; i < 100; i++) {
        CHECK(mp_client_loot_send(MP_LOOT_SPAWN, &loot) && next_loot(&orb) == MP_LOOT_SPAWN);
        keys[i] = orb.key;
    }
    CHECK(send_out(a, MP_POSE, &return_pose) && received_loot(a, MP_LOOT_SPAWN, keys, 100));
    mp_client_send(MP_LEAVE, NULL);
    CHECK(received_loot(a, MP_LOOT_GONE, keys, 100) && party_msg(a, &gone) && gone.n == 0);
    for (int i = 0; i < 100; i++) CHECK(next_loot(&loot) == MP_LOOT_GONE && loot.key == keys[i]);
    // PEER_NS (8 s) must actually expire silent peers
    CHECK(view_until(&v, no_peers));
    CHECK(!mp_client_loot_send(MP_LOOT_TAKE, &orb));
    CHECK(!mp_client_tutorial_kept());   // the party's lesson reports went with the party
    CHECK(!mp_client_tutorial_passed(7, 0, NULL, NULL));   // and how far their lessons came
    mp_client_tutorial_step(5, 40);      // and out of a party a game's steps go nowhere
    // switching mode reconnects Dana in Future Redeemed
    uint32_t mode_gen = mp_client_gen();
    mp_client_mode(MP_MODE_FR);
    CHECK(view_until(&v, dana_is_fr) && mp_client_gen() != mode_gen);
    // runtime disconnect -> reconnect with a different name and host-stop-host lifecycle
    uint32_t gen0 = mp_client_gen();
    mp_client_disconnect();
    mp_client_status(&st);
    CHECK(st.link == 0 && mp_client_active() == 0 && mp_client_gen() != gen0);
    // bad password gets rejected, then in-game connect with valid password recovers without restart
    CHECK(mp_client_connect("Dana2", server, port, "wrongpw", 0));
    for (int i = 0; i < 300; i++, plat_sleep_ms(10)) {
        mp_client_status(&st);
        if (st.link == MP_LINK_REJECTED) break;
    }
    CHECK(st.link == MP_LINK_REJECTED && st.note[0] != 0);
    CHECK(mp_client_connect("Dana2", server, port, "pw", 0));
    for (int i = 0; i < 300; i++, plat_sleep_ms(10)) {
        mp_client_status(&st);
        if (st.link == MP_LINK_UP) break;
    }
    CHECK(st.link == MP_LINK_UP && !strcmp(mp_client_name(), "Dana2"));
    PlatSock joining = plat_tcp_connect("localhost", port);
    int accepted = 0;
    PlatSock ready = connect_as(port, "Ready", "pw", &accepted);
    CHECK(joining != PLAT_SOCK_NONE && accepted);
    uint32_t before_loss = mp_client_gen();
    mp_relay_stop();
    CHECK(mp_relay_start(port, "pw"));
    CHECK(mp_recv(joining, &rbuf, &rcap, &rn) < 0);
    plat_tcp_close(joining);
    plat_tcp_close(ready);
    for (int i = 0; i < 700; i++, plat_sleep_ms(10)) {
        mp_client_status(&st);
        if (mp_client_gen() != before_loss && st.link == MP_LINK_UP && st.online_n == 1) break;
    }
    CHECK(mp_client_gen() != before_loss && st.link == MP_LINK_UP && st.online_n == 1 && !strcmp(st.name, "Dana2"));
    mp_client_disconnect();
}

// A pose at a story point, in story event `event` (0: none).
static void story_pose(PlatSock s, uint16_t story, uint32_t event) {
    MpPose pose = {.map = 18, .chr = NOAH, .story = story, .event_id = event};
    if (event) snprintf(pose.event, sizeof pose.event, "ev%u", event);
    MpOut o = {0};
    mp_pose_put(&o, &pose);
    send_out(s, MP_POSE, &o);
}

// Every message s sent before this has been handled (its refusal comes after them); other messages are skipped.
static int handled(PlatSock s) {
    named(s, MP_INVITE, "nobody");
    return expect(s, MP_REFUSED);
}

// The relay's side of the end of chapter 2 in the five-game run (build/test/play/cont34) with three games: Amy, Ben and
// Cid play Ann's, Bea's and Cal's parts. Their wants, told before the party forms, deal it at once. The story then
// changes each game's party a moment after another's, between scenes, and no character passes through another
// member's hand: the roster Amy receives after each report is the only one. Ben's game then settles without the
// characters he claims, and the relay's clock hands them to Amy meanwhile.
static void roster_relay_story(uint16_t port) {
    enum { MTS = 1 << MIO | 1 << TAION | 1 << SENA, SIX = 0x3f };
    int ok, all = 1;
    PlatSock amy = connect_as(port, "Amy", "pw", &ok);
    all &= ok;
    PlatSock ben = connect_as(port, "Ben", "pw", &ok);
    all &= ok;
    PlatSock cid = connect_as(port, "Cid", "pw", &ok);
    CHECK(all && ok);
    state_ex(amy, TAION, 0, MTS), state_ex(ben, TAION, 0, MTS), state_ex(cid, TAION, 0, MTS);
    trade(amy, NOAH, -1), trade(amy, MIO, -1);   // the wants, in no party: no answer
    trade(ben, EUNIE, -1), trade(ben, TAION, -1);
    trade(cid, LANZ, -1), trade(cid, SENA, -1);
    CHECK(handled(ben) && handled(cid));
    named(amy, MP_INVITE, "Ben");
    CHECK(expect(ben, MP_INVITED));
    named(ben, MP_ACCEPT, "Amy");
    MpParty p;
    CHECK(party_msg(amy, &p) && !strcmp(holders(&p), "-A-B-A-"));   // Ben gets Taion at once, not a share of Sena
    named(amy, MP_INVITE, "Cid");
    CHECK(expect(cid, MP_INVITED));
    named(cid, MP_ACCEPT, "Amy");
    CHECK(party_msg(amy, &p) && !strcmp(holders(&p), "-A-B-C-"));
    // Every game plays the scene; Amy's ends it first with Noah alone, then Ben's, then Cid's.
    story_pose(amy, 1061, 10042), story_pose(ben, 1061, 10042), story_pose(cid, 1061, 10042);
    CHECK(handled(ben) && handled(cid));
    story_pose(amy, 1062, 0);
    state_ex(amy, NOAH, 0, 1 << NOAH);
    CHECK(party_msg(amy, &p) && !strcmp(holders(&p), "AA-B-C-"));   // Mio held through by Amy
    story_pose(ben, 1062, 0);
    state_ex(ben, NOAH, 0, 1 << NOAH);
    CHECK(party_msg(amy, &p) && !strcmp(holders(&p), "AA-B-C-"));   // Taion held through by Ben
    story_pose(cid, 1062, 0);
    state_ex(cid, NOAH, 0, 1 << NOAH);
    CHECK(party_msg(amy, &p) && !strcmp(holders(&p), "A------"));
    // The next scenes: Amy's game ends them first with all six; Ben's and Cid's still play them.
    story_pose(ben, 1066, 10044), story_pose(cid, 1066, 10044);
    CHECK(handled(ben) && handled(cid));
    story_pose(amy, 1068, 0);
    state_ex(amy, NOAH, 0, SIX);
    CHECK(party_msg(amy, &p) && !strcmp(holders(&p), "AABBCC-"));   // straight to their claimants
    // Ben's game leaves its scene still without Eunie and Taion: once it has settled, Amy holds them meanwhile.
    story_pose(ben, 1066, 0);
    CHECK(handled(ben));
    uint64_t waited = plat_now_ns();
    CHECK(party_msg(amy, &p) && !strcmp(holders(&p), "AAAACC-") && plat_now_ns() - waited >= (MP_SETTLE_MS - 500) * 1000000ull);
    state_ex(ben, TAION, 0, SIX);
    CHECK(party_msg(amy, &p) && !strcmp(holders(&p), "AABBCC-"));
    story_pose(cid, 1068, 0);
    state_ex(cid, LANZ, 0, SIX);
    CHECK(party_msg(amy, &p) && !strcmp(holders(&p), "AABBCC-"));
    plat_tcp_close(amy);
    plat_tcp_close(ben);
    plat_tcp_close(cid);
}

// The relay's side of the run's chapter 2 with two games: Bea asks for Taion while no game has him (her test's
// XC3_MP_TRADE wants), Ann may not take him, and when the story brings Mio and Taion, Ann's game first, Bea gets him.
static void roster_relay(uint16_t port) {
    enum { NE = 1 << NOAH | 1 << EUNIE, MT = 1 << MIO | 1 << TAION };
    int ok;
    PlatSock ann = connect_as(port, "Ann", "pw", &ok), bea = connect_as(port, "Bea", "pw", &ok);
    CHECK(ok);
    state_ex(ann, NOAH, 0, NE), state_ex(bea, EUNIE, 0, NE);
    CHECK(expect(ann, MP_PING) && expect(bea, MP_PING));
    named(ann, MP_INVITE, "Bea");
    CHECK(expect(bea, MP_INVITED));
    named(bea, MP_ACCEPT, "Ann");
    MpParty p;
    CHECK(party_msg(bea, &p) && p.n == 2 && !strcmp(holders(&p), "A-B----") && p.claim[NOAH] == -1);   // claims stay on the relay
    CHECK(party_msg(ann, &p));
    trade(bea, TAION, -1);   // a claim: no answer
    named(bea, MP_INVITE, "nobody");
    CHECK(expect(bea, MP_REFUSED));   // so the claim is made before Ann asks
    trade(ann, TAION, -1);
    CHECK(expect(ann, MP_REFUSED) && rn > 16 && !memcmp(rbuf, "Bea claims Taion", 16));
    trade(ann, TAION, NOAH);   // nothing can be given for him
    CHECK(expect(ann, MP_REFUSED));
    state_ex(ann, MIO, 0, NE | MT);   // Ann holds Taion until Bea's game has him
    CHECK(party_msg(bea, &p) && !strcmp(holders(&p), "AABA---"));
    state_ex(bea, EUNIE, 0, NE | MT);
    CHECK(party_msg(ann, &p) && party_msg(ann, &p) && !strcmp(holders(&p), "AABB---"));
    plat_tcp_close(ann);
    plat_tcp_close(bea);
    roster_relay_story(port);
}

static void relay(void) {
    uint16_t port = 41000;
    while (port < 41100 && !mp_relay_start(port, "pw")) port++;
    CHECK(port < 41100);
    datagrams(port);
    delayed_correction(port);
    int ok;
    PlatSock a = connect_as(port, "Alice", "pw", &ok);
    CHECK(ok);
    PlatSock x = connect_as(port, "ALICE", "pw", &ok);
    CHECK(!ok);   // the name is taken
    plat_tcp_close(x);
    x = connect_as(port, "Eve", "guess", &ok);
    CHECK(!ok);   // wrong password
    plat_tcp_close(x);
    // control characters and leading/trailing spaces rejected in player names
    const char *bad_names[] = {" Alice", "Alice ", "A\tB", "A\x7f"};
    for (size_t i = 0; i < sizeof bad_names / sizeof *bad_names; i++) {
        x = connect_as(port, bad_names[i], "pw", &ok);
        CHECK(!ok);
        plat_tcp_close(x);
    }
    x = connect_full(port, MP_MODE_BASE, 221, 0, "OldVer", "pw", &ok);
    CHECK(!ok);   // non-3.0.0 game version rejected
    plat_tcp_close(x);
    PlatSock dlc = connect_full(port, MP_MODE_BASE, MP_GAME_VERSION, 0xf, "DlcUser", "pw", &ok);
    CHECK(ok);
    named(a, MP_INVITE, "DlcUser");
    CHECK(expect(a, MP_REFUSED));   // mismatched add-on packs refused
    plat_tcp_close(dlc);
    CHECK(expect(a, MP_ONLINE));
    PlatSock b = connect_as(port, "Bob", "pw", &ok), c = connect_as(port, "Carol", "pw", &ok);
    state(a, NOAH), state(b, LANZ);
    CHECK(expect(a, MP_PING) && rn == 8);
    CHECK(expect(b, MP_PING) && rn == 8);

    named(a, MP_INVITE, "bob");
    CHECK(expect(b, MP_INVITED) && rn == 6 && !memcmp(rbuf + 1, "Alice", 5));
    named(b, MP_ACCEPT, "Alice");
    MpParty p;
    CHECK(party_msg(b, &p) && p.n == 2 && !strcmp(holders(&p), "AAAABBB"));
    CHECK(party_msg(a, &p) && p.n == 2);
    named(b, MP_INVITE, "Carol");
    CHECK(expect(b, MP_REFUSED));   // only the leader invites

    trade(b, MIO, SENA);   // Bob asks Alice for Mio, for Sena
    CHECK(expect(a, MP_OFFER));
    MpOut o = {0};
    mp_put_str(&o, "Carol"), mp_put_u8(&o, MIO), mp_put_u8(&o, SENA);
    send_out(a, MP_TRADE_OK, &o);
    CHECK(expect(a, MP_REFUSED));   // nobody named Carol asked
    // trade refused immediately when either party is in a battle
    state_ex(a, NOAH, 1, ALL);
    CHECK(party_msg(b, &p) && p.m[0].busy == 1);
    trade(b, MIO, SENA);
    CHECK(expect(b, MP_REFUSED));
    state_ex(a, NOAH, 0, ALL);
    CHECK(party_msg(b, &p) && p.m[0].busy == 0);
    trade(b, MIO, SENA);
    CHECK(expect(a, MP_OFFER));
    o = (MpOut){0};
    mp_put_str(&o, "Bob"), mp_put_u8(&o, MIO), mp_put_u8(&o, SENA);
    send_out(a, MP_TRADE_OK, &o);
    CHECK(party_msg(a, &p) && !strcmp(holders(&p), "ABAABAB"));
    static uint8_t build[MP_BUILD_HDR + MP_BUILD_DATA];   // a member's build of a character they hold goes to the others; of another's, nowhere
    build[0] = MIO, build[1] = 2, build[2] = 41, mp_send(a, MP_BUILD, build, sizeof build);
    build[0] = NOAH, build[1] = 1, build[2] = 42, mp_send(a, MP_BUILD, build, sizeof build);
    CHECK(expect(b, MP_BUILD) && rn == sizeof build && rbuf[0] == NOAH && rbuf[1] == 1 && rbuf[2] == 42);
    build[0] = HERO, build[1] = 28, build[2] = 55, mp_send(b, MP_BUILD, build, sizeof build);
    CHECK(expect(a, MP_BUILD) && rn == sizeof build && rbuf[0] == HERO && rbuf[1] == 28 && rbuf[2] == 55);
    // WAN HOL isolation: stalled peer on same map never blocks active party peers' poses or item broadcasts
    PlatSock stalled = connect_as(port, "LagPeer", "pw", &ok);
    CHECK(ok);
    MpPose sp = {.map = 5, .pos = {1, 2, 3}, .chr = NOAH};
    o = (MpOut){0}, mp_pose_put(&o, &sp);
    send_out(stalled, MP_POSE, &o);
    send_out(a, MP_POSE, &o);
    send_out(b, MP_POSE, &o);
    uint64_t hol_t0 = plat_now_ns();
    for (int k = 0; k < 80; k++) {
        sp.pos[0] = (float)k;
        o = (MpOut){0}, mp_pose_put(&o, &sp);
        send_out(a, MP_POSE, &o);
    }
    o = (MpOut){0};
    mp_put_u8(&o, MP_ITEM_FR_CYL), mp_put_u8(&o, 0), mp_put_u8(&o, 0), mp_put_u8(&o, 2), mp_put_u8(&o, 0), mp_put_u8(&o, 0), mp_put_u8(&o, 0);
    send_out(a, MP_ITEM, &o);
    CHECK(expect(b, MP_ITEM) && (plat_now_ns() - hol_t0) < 1000000000ull);
    plat_tcp_close(stalled);
    named(a, MP_INVITE, "Carol");
    CHECK(expect(c, MP_INVITED));
    named(c, MP_ACCEPT, "Alice");
    CHECK(party_msg(c, &p) && p.n == 3);
    CHECK(party_msg(a, &p) && p.n == 3);

    plat_tcp_close(b);   // Bob drops: his characters go to the others at once
    CHECK(party_msg(a, &p) && p.n == 2 && p.owner[MIO] >= 0 && p.owner[LANZ] >= 0 && mp_party_find(&p, "Bob") < 0);
    mp_send(c, MP_LEAVE, NULL, 0);
    CHECK(party_msg(a, &p) && p.n == 0);   // a party of one ends

    // stale outgoing invite cleared when inviter joins another party (non-leader) or when 2-player party ends
    PlatSock d = connect_as(port, "Temp", "pw", &ok);
    CHECK(ok);
    named(d, MP_INVITE, "Carol");
    CHECK(expect(c, MP_INVITED));
    named(a, MP_INVITE, "Temp");
    CHECK(expect(d, MP_INVITED));
    named(d, MP_ACCEPT, "Alice");
    CHECK(party_msg(d, &p) && p.n == 2);
    CHECK(party_msg(a, &p) && p.n == 2);
    CHECK(expect(c, MP_INVITED) && rn == 1 && !rbuf[0]);
    named(c, MP_ACCEPT, "Temp");
    CHECK(expect(c, MP_REFUSED));
    // malformed MP_LEAVE with extra trailing byte must be ignored
    uint8_t junk = 1;
    mp_send(d, MP_LEAVE, &junk, 1);
    // leader Alice invites Carol, then Temp leaves (2-player party dissolves): Alice's stale invite cleared
    named(a, MP_INVITE, "Carol");
    CHECK(expect(c, MP_INVITED));
    mp_send(d, MP_LEAVE, NULL, 0);
    CHECK(party_msg(a, &p) && p.n == 0);
    CHECK(expect(c, MP_INVITED) && rn == 1 && !rbuf[0]);
    named(c, MP_ACCEPT, "Alice");
    CHECK(expect(c, MP_REFUSED));
    plat_tcp_close(d);
    CHECK(expect(c, MP_ONLINE));

    // stale invite cleared when inviter disconnects (prevents name-reuse hijack)
    d = connect_as(port, "Temp", "pw", &ok);
    CHECK(ok);
    named(d, MP_INVITE, "Carol");
    CHECK(expect(c, MP_INVITED));
    plat_tcp_close(d);
    CHECK(expect(c, MP_ONLINE));   // wait until relay processes Temp's disconnect
    d = connect_as(port, "Temp", "pw", &ok);
    CHECK(ok);
    named(c, MP_ACCEPT, "Temp");
    CHECK(expect(c, MP_REFUSED));
    plat_tcp_close(d);
    CHECK(expect(c, MP_ONLINE));

    // pose with map == 0 updates stored map so player stops receiving poses from old map
    MpPose here = {.map = 7, .pos = {1, 2, 3}, .chr = NOAH};   // poses go to the same mode & map only
    MpOut carol_pose = {0};
    mp_pose_put(&carol_pose, &here), send_out(c, MP_POSE, &carol_pose);
    named(c, MP_INVITE, "nobody");
    CHECK(expect(c, MP_REFUSED));
    PlatSock fr = connect_mode(port, MP_MODE_FR, "Matthew", "pw", &ok);
    CHECK(ok);
    o = (MpOut){0}, mp_pose_put(&o, &here), send_out(fr, MP_POSE, &o);   // FR pose on same map 7 must not reach Base client c
    here.map = 8, o = (MpOut){0}, mp_pose_put(&o, &here), send_out(a, MP_POSE, &o);
    named(a, MP_INVITE, "nobody");
    CHECK(expect(a, MP_REFUSED));
    here.map = 7, o = (MpOut){0}, mp_pose_put(&o, &here), send_out(a, MP_POSE, &o);
    // Alice must see stationary Carol on entry, before Carol publishes another sample.
    named(a, MP_INVITE, "nobody");
    int snapshot = 0, type;
    while ((type = mp_recv(a, &rbuf, &rcap, &rn)) > 0 && type != MP_REFUSED) {
        if (type == MP_PEER && rn == 6 + carol_pose.n && rbuf[0] == 5 && !memcmp(rbuf + 1, "Carol", 5) &&
            !memcmp(rbuf + 6, carol_pose.b, carol_pose.n)) snapshot = 1;
    }
    CHECK(type == MP_REFUSED && snapshot);
    CHECK(expect(c, MP_PEER) && rbuf[0] == 5 && !memcmp(rbuf + 1, "Alice", 5) && rbuf[6] == 7);
    here.map = 8, o = (MpOut){0}, mp_pose_put(&o, &here), send_out(a, MP_POSE, &o);
    CHECK(expect(c, MP_PEER) && rbuf[0] == 5 && !memcmp(rbuf + 1, "Alice", 5) && rbuf[6] == 0);
    plat_tcp_close(fr);
    CHECK(expect(c, MP_ONLINE));
    // leave map 7 (map == 0): sync c's reader thread before a sends pose so test never races on lock order
    MpPose zero_map = {.map = 0};
    o = (MpOut){0}, mp_pose_put(&o, &zero_map), send_out(c, MP_POSE, &o);
    named(c, MP_INVITE, "nobody");
    CHECK(expect(c, MP_REFUSED));
    here.map = 7, o = (MpOut){0}, mp_pose_put(&o, &here), send_out(a, MP_POSE, &o);
    named(a, MP_INVITE, "Carol");   // sent after the pose: if pose reached c it would arrive before MP_INVITED
    CHECK(mp_recv(c, &rbuf, &rcap, &rn) == MP_INVITED);

    client(port, a);
    plat_tcp_close(a);
    plat_tcp_close(c);
    roster_relay(port);
    mp_relay_stop();
}

// A party battle goes on for a member who is down while another member's character stands (mp_party_standing).
static void standing(void) {
    MpParty p;
    MpMember ann = member("Ann", 1 << NOAH | 1 << EUNIE | 1 << LANZ | 1 << HERO, NOAH);
    mp_party_new(&p, MP_MODE_BASE, &ann);
    memset(p.owner, -1, sizeof p.owner);
    p.n = 3;
    p.m[1] = member("Bea", 0, EUNIE), p.m[2] = member("Dee", 0, -1);
    p.owner[NOAH] = 0, p.owner[EUNIE] = 1, p.owner[HERO] = 2;
    MpPose bea = {.mates_n = 1, .mates = {{.slot = EUNIE, .hp = 228}}};
    CHECK(mp_party_standing(&p, 1, &bea) == 1u << EUNIE);
    bea.mates[0].hp = 0;                                         // down
    CHECK(mp_party_standing(&p, 1, &bea) == 0);
    bea.mates[0] = (MpMate){.slot = NOAH, .hp = 300};            // a character she does not hold
    CHECK(mp_party_standing(&p, 1, &bea) == 0);
    bea.mates[0] = (MpMate){.slot = MP_CHARS, .hp = 300};        // no such slot
    CHECK(mp_party_standing(&p, 1, &bea) == 0 && mp_party_standing(&p, -1, &bea) == 0 && mp_party_standing(&p, 3, &bea) == 0);
    MpPose dee = {.mates_n = 1, .mates = {{.slot = HERO, .hp = 500}}};
    CHECK(mp_party_standing(&p, 2, &dee) == 0);                  // the base game's Hero fights by itself
    MpPose ann_pose = {.mates_n = 2, .mates = {{.slot = NOAH, .hp = 0}, {.slot = LANZ, .hp = 1}}};
    p.owner[LANZ] = 0;
    CHECK(mp_party_standing(&p, 0, &ann_pose) == 1u << LANZ);
}

// The game of the member who plays a healing field's caster decides its ticks on the other members' characters and
// sends them; no other game counts them (mp_field_heal): Bea's Eunie lays a Healing Ring, Ann's Noah stands in it.
static void field_heal(void) {
    CHECK(mp_field_heal(1, 1, 0) == MP_FIELD_SEND);   // Bea's game: the tick on her copy of Noah goes to Ann
    CHECK(mp_field_heal(0, 0, 1) == MP_FIELD_DROP);   // Ann's game: her copy of the ring, if it has one, does not heal Noah again
    CHECK(mp_field_heal(1, 0, 1) == MP_FIELD_DROP);   // Cal's game: neither character is his
    CHECK(mp_field_heal(0, 1, 0) == MP_FIELD_KEEP);   // Bea's game: her own Eunie in her own ring, as in the single-player game
    CHECK(mp_field_heal(0, 0, 0) == MP_FIELD_KEEP);   // a caster no member plays heals this game's character here
    CHECK(mp_field_heal(1, 0, 0) == MP_FIELD_DROP);   // and another member's character on that member's game
}

// The party rule for an event a member plays in the field (MpFieldEvent), as Bea's game takes Ann's events.
static void field_events(void) {
    // Talks are each player's own: the shopkeeper's (sq000102t, a quest talk), a tlk, at any story point.
    CHECK(mp_field_event(&(MpFieldEvent){MP_EV_TALK, 1, 1}) == MP_EV_OWN);
    CHECK(mp_field_event(&(MpFieldEvent){MP_EV_TALK, 0, 0}) == MP_EV_OWN);
    CHECK(mp_field_event(&(MpFieldEvent){MP_EV_UNNAMED, 1, 1}) == MP_EV_LATER);   // "#16019": talk or scene, not yet known
    // Story 1073: Ann plays gev_gmk_coop_ma01a_0170 at the boulders. Bea's game, at 1073 with its gimmick still
    // waiting (flag 1818 clear), joins; a game that played it already, or that is at another point, stays.
    CHECK(mp_field_event(&(MpFieldEvent){MP_EV_GIMMICK, 1, 1}) == MP_EV_JOIN);
    CHECK(mp_field_event(&(MpFieldEvent){MP_EV_GIMMICK, 1, 0}) == MP_EV_STAY_DONE);
    CHECK(mp_field_event(&(MpFieldEvent){MP_EV_GIMMICK, 0, 1}) == MP_EV_STAY_POINT);
    // Story 1253: Ann uses the hangar's device castle_002 (quest 4 purpose 200); Bea's game, at 198 with door 1056
    // still to open, has the device's step later on its quest (field_event: ahead 0, later 1) and stays.
    CHECK(mp_field_event(&(MpFieldEvent){MP_EV_GIMMICK, 1, 0, 1}) == MP_EV_STAY_DONE);
    // A quest step's scene: joined only by a game whose quest leads to it (cont24); any other scene: joined.
    CHECK(mp_field_event(&(MpFieldEvent){MP_EV_QUEST_STEP, 1, 1}) == MP_EV_JOIN);
    CHECK(mp_field_event(&(MpFieldEvent){MP_EV_QUEST_STEP, 1, 0}) == MP_EV_STAY_DONE);
    CHECK(mp_field_event(&(MpFieldEvent){MP_EV_QUEST_STEP, 0, 1}) == MP_EV_STAY_POINT);
    CHECK(mp_field_event(&(MpFieldEvent){MP_EV_SCENE, 1, 0}) == MP_EV_JOIN);
    CHECK(mp_field_event(&(MpFieldEvent){MP_EV_SCENE, 0, 1}) == MP_EV_STAY_POINT);

    // The spot of gev_gmk_coop_ma01a_0170. Ann stood 0.3 m from it for 12 minutes in run cont36 and nothing started.
    const float spot[3] = {-1115.1f, -8.3f, 1081.9f};
    const uint64_t ms = 1000000ull, t0 = 7000 * ms;
    uint64_t since = 0;
    float at[3] = {0};
    CHECK(!mp_gimmick_due(spot, (float[3]){-1100.0f, -8.3f, 1081.9f}, 0, at, &since, t0) && !since);   // 15 m off
    CHECK(!mp_gimmick_due(spot, (float[3]){-1115.4f, -8.3f, 1081.9f}, 0, at, &since, t0) && since == t0);
    CHECK(!mp_gimmick_due(spot, (float[3]){-1115.4f, -8.3f, 1081.9f}, 0, at, &since, t0 + 2900 * ms));
    CHECK(mp_gimmick_due(spot, (float[3]){-1115.6f, -8.3f, 1082.0f}, 0, at, &since, t0 + 3000 * ms));   // a step is still
    // Eve's game started it from 3.3 m; a ledge 5 m above or below is not the spot.
    since = 0;
    CHECK(!mp_gimmick_due(spot, (float[3]){-1118.4f, -8.3f, 1081.7f}, 0, at, &since, t0) && since == t0);
    CHECK(!mp_gimmick_due(spot, (float[3]){-1115.1f, -3.3f, 1081.9f}, 0, at, &since, t0 + 2000 * ms) && !since);
    // Leaving the spot starts the count again; a game brought there for a member's event waits only a moment.
    CHECK(!mp_gimmick_due(spot, spot, 1, at, &since, t0 + 3000 * ms) && since == t0 + 3000 * ms);
    CHECK(mp_gimmick_due(spot, spot, 1, at, &since, t0 + 3200 * ms));
    // Run cont159: Ann walked past the cargo lift's spot (100.5, 46.9, 980.5) at 3.9 m and the count reached its end
    // before her own game started the gimmick. Walking on within the reach starts the count again at each metre.
    const float lift[3] = {100.5f, 46.9f, 980.5f};
    since = 0;
    for (int k = 0; k <= 7; k++)
        CHECK(!mp_gimmick_due(lift, (float[3]){97.0f + k, 46.0f, 983.0f - 0.5f * k}, 0, at, &since, t0 + (uint64_t)k * 400 * ms));
    CHECK(since == t0 + 2800 * ms);

    // The access gate. Run cont38: Ann pressed A at the ether channel of quest 121 for fifteen minutes and nothing
    // answered. A manager that holds no request passes every press.
    since = 0;
    CHECK(mp_access_gate(0, 1, 1, &since, t0) == MP_ACCESS_OPEN && !since);
    // A request held through a battle (the field not free) is the game's own wait, however long, and is kept.
    CHECK(mp_access_gate(1, 0, 1, &since, t0) == MP_ACCESS_HELD && !since);
    CHECK(mp_access_gate(1, 0, 1, &since, t0 + 60000 * ms) == MP_ACCESS_HELD && !since);
    // After the battle the field is free: the count starts, and a press before MP_ACCESS_STALE_MS keeps the request.
    CHECK(mp_access_gate(1, 1, 0, &since, t0 + 61000 * ms) == MP_ACCESS_HELD && since == t0 + 61000 * ms);
    CHECK(mp_access_gate(1, 1, 1, &since, t0 + 68000 * ms) == MP_ACCESS_HELD);
    // Stale, but nobody presses: kept. The first press after that lets it go.
    CHECK(mp_access_gate(1, 1, 0, &since, t0 + 75000 * ms) == MP_ACCESS_HELD);
    CHECK(mp_access_gate(1, 1, 1, &since, t0 + 75100 * ms) == MP_ACCESS_RELEASE);
    // An event that loads in between (the field not free) starts the count again.
    since = 0;
    CHECK(mp_access_gate(1, 1, 0, &since, t0) == MP_ACCESS_HELD);
    CHECK(mp_access_gate(1, 0, 1, &since, t0 + 7000 * ms) == MP_ACCESS_HELD && !since);
    CHECK(mp_access_gate(1, 1, 1, &since, t0 + 9000 * ms) == MP_ACCESS_HELD && since == t0 + 9000 * ms);
    CHECK(mp_access_gate(1, 1, 1, &since, t0 + 17000 * ms) == MP_ACCESS_RELEASE);
}

// Which of a spawn point's enemies an enemy is (mp_foe_ordinals). Story 1076, run cont38: the battle's two t616
// share one spawn point. Every game numbers them 0 and 1 in the order its list has them.
static void foe_ordinals(void) {
    const MpFoeKey t616 = {616, {-950.0f, -100.0f, 1820.0f}}, t610 = {610, {-930.0f, -112.0f, 1850.0f}};
    MpFoeKey pair[3] = {t616, t616, t610};
    int fresh[3] = {-1, -1, -1};
    uint8_t nth[3] = {9, 9, 9};
    mp_foe_ordinals(pair, fresh, 3, nth);
    CHECK(nth[0] == 0 && nth[1] == 1 && nth[2] == 0);
    // Cal's game won against the first: on Ann's game it is gone from the list. The second keeps 1, as on Bea's and
    // Cal's games, whose lists may still hold the first. Counting gave it 0 here and 1 there.
    MpFoeKey alone[2] = {t616, t610};
    int kept[2] = {1, 0};
    mp_foe_ordinals(alone, kept, 2, nth);
    CHECK(nth[0] == 1 && nth[1] == 0);
    // A home 0.6 m off (summed over the axes) is the same spawn point; another type is never in the group.
    MpFoeKey near[3] = {t616, {616, {-950.3f, -100.2f, 1820.1f}}, {610, {-950.0f, -100.0f, 1820.0f}}};
    int some[3] = {-1, -1, -1};
    mp_foe_ordinals(near, some, 3, nth);
    CHECK(nth[0] == 0 && nth[1] == 1 && nth[2] == 0);
    // A new enemy at that spawn point while the second still lives takes the lowest free ordinal, 0.
    MpFoeKey wave[2] = {t616, t616};
    int second_lives[2] = {1, -1};
    mp_foe_ordinals(wave, second_lives, 2, nth);
    CHECK(nth[0] == 1 && nth[1] == 0);
    // Two that claim one ordinal (a handle the game gave out again): the first keeps it, the second is numbered anew.
    int clash[2] = {0, 0};
    mp_foe_ordinals(wave, clash, 2, nth);
    CHECK(nth[0] == 0 && nth[1] == 1);
}

// Which game runs an enemy several games have in battle (mp_foe_runs_here). Run cont39, story 1076: two t612 joined
// Ann's battle late while Dee's game, whose member only watches, ran them; Bea's and Cal's games never fought them.
static void foe_runner(void) {
    // Nobody else runs it: this game does.
    CHECK(mp_foe_runs_here("Bea", 1, 0, NULL, 1));
    // Among players the game that had it first keeps it, whatever the names; a later one follows.
    CHECK(!mp_foe_runs_here("Ann", 1, 0, "Bea", 1));
    CHECK(mp_foe_runs_here("Ann", 1, 1, "Bea", 1));
    CHECK(!mp_foe_runs_here("Bea", 1, 1, "Ann", 1));
    // Ann's game takes the t612 over from Dee's at once, and Dee's game follows Ann's from then on.
    CHECK(mp_foe_runs_here("Ann", 1, 0, "Dee", 0));
    CHECK(!mp_foe_runs_here("Dee", 0, 1, "Ann", 1));
    // Also when the watcher's name comes first.
    CHECK(mp_foe_runs_here("Bea", 1, 0, "Aaron", 0));
    CHECK(!mp_foe_runs_here("Aaron", 0, 1, "Bea", 1));
    // Two watchers' games: the names decide, as between players.
    CHECK(!mp_foe_runs_here("Dee", 0, 0, "Cid", 0) && mp_foe_runs_here("Cid", 0, 1, "Dee", 0));
    // Ranking: a player before a watcher, then the lower name.
    CHECK(mp_foe_runner_cmp("Zed", 1, "Ann", 0) < 0 && mp_foe_runner_cmp("Ann", 0, "Zed", 1) > 0);
    CHECK(mp_foe_runner_cmp("Ann", 1, "Bea", 1) < 0 && mp_foe_runner_cmp("bea", 0, "Bea", 0) == 0);
}

// The hand-over of a party character's body between this game's AI and the member who plays it (MpShow). Ann's game
// has Eunie, whom Bea plays.
static void show(void) {
    const uint64_t ms = 1000000ull, t0 = 5000 * ms;
    // A member at the limit of sight: shown from 120 m, kept to 160 m.
    CHECK(!mp_show_near(0, 121.0f * 121.0f) && mp_show_near(0, 120.0f * 120.0f));
    CHECK(mp_show_near(1, 159.0f * 159.0f) && mp_show_near(1, 160.0f * 160.0f) && !mp_show_near(1, 161.0f * 161.0f));
    int near = 0, changes = 0;
    for (int i = 0; i < 200; i++) {                              // Bea walks back and forth across 140 m, 15 m each way
        int next = mp_show_near(near, (i & 1 ? 155.0f : 125.0f) * (i & 1 ? 155.0f : 125.0f));
        changes += next != near, near = next;
    }
    CHECK(changes == 0);

    // Bea comes near while Ann's Eunie stands 80 m from hers: the AI's body fades out where it is, then fades in at
    // Bea's; it never slides between the two.
    MpShow s = {0};
    CHECK(mp_show_alpha(&s, t0) == 1.0f && !mp_show_follows(&s));
    CHECK(mp_show_step(&s, 0, 80, t0) == MP_SHOW_AI);
    CHECK(mp_show_step(&s, 1, 80, t0) == MP_SHOW_AI_OUT && mp_show_alpha(&s, t0) == 1.0f && !mp_show_follows(&s));
    CHECK(mp_show_step(&s, 1, 80, t0 + 125 * ms) == MP_SHOW_AI_OUT && mp_show_alpha(&s, t0 + 125 * ms) == 0.5f);
    CHECK(mp_show_step(&s, 1, 0, t0 + 250 * ms) == MP_SHOW_PEER_IN && mp_show_alpha(&s, t0 + 250 * ms) == 0.0f && mp_show_follows(&s));
    CHECK(mp_show_step(&s, 1, 0, t0 + 375 * ms) == MP_SHOW_PEER_IN && mp_show_alpha(&s, t0 + 375 * ms) == 0.5f);
    CHECK(mp_show_step(&s, 1, 0, t0 + 500 * ms) == MP_SHOW_PEER && mp_show_alpha(&s, t0 + 500 * ms) == 1.0f);
    CHECK(mp_show_step(&s, 1, 100, t0 + 9000 * ms) == MP_SHOW_PEER);   // following: the gap to Ann means nothing

    // Bea leaves sight 150 m away: the body fades out where she was last seen and in with Ann's party.
    uint64_t t1 = t0 + 10000 * ms;
    CHECK(mp_show_step(&s, 0, 150, t1) == MP_SHOW_PEER_OUT && mp_show_alpha(&s, t1) == 1.0f && !mp_show_follows(&s));
    CHECK(mp_show_step(&s, 0, 150, t1 + 100 * ms) == MP_SHOW_PEER_OUT);
    CHECK(mp_show_step(&s, 0, 150, t1 + 250 * ms) == MP_SHOW_AI_IN && mp_show_alpha(&s, t1 + 250 * ms) == 0.0f);
    CHECK(mp_show_step(&s, 0, 2, t1 + 500 * ms) == MP_SHOW_AI && mp_show_alpha(&s, t1 + 500 * ms) == 1.0f);

    // She is back at once, far from the body: the fade waits out the 15 s dwell, so the character cannot blink.
    CHECK(mp_show_step(&s, 1, 80, t1 + 600 * ms) == MP_SHOW_AI);
    CHECK(mp_show_step(&s, 1, 80, t1 + 15249 * ms) == MP_SHOW_AI);
    CHECK(mp_show_step(&s, 1, 80, t1 + 15251 * ms) == MP_SHOW_AI_OUT);
    // Gone again during the fade out: the body is still the AI's and fades back in where it stands.
    CHECK(mp_show_step(&s, 0, 80, t1 + 15300 * ms) == MP_SHOW_AI_OUT);
    CHECK(mp_show_step(&s, 0, 80, t1 + 15501 * ms) == MP_SHOW_AI_IN);
    CHECK(mp_show_step(&s, 0, 80, t1 + 15751 * ms) == MP_SHOW_AI);

    // Side by side (a scene or a battle ended): a gap within 6 m is blended, with no fade and no wait.
    uint64_t t2 = t1 + 15800 * ms;
    CHECK(mp_show_step(&s, 1, 6, t2) == MP_SHOW_PEER && mp_show_alpha(&s, t2) == 1.0f && mp_show_follows(&s));
    // Her pose stops 12 m from Ann (she opened a scene): the AI takes the body where it stands and walks it back.
    CHECK(mp_show_step(&s, 0, 12, t2 + 100 * ms) == MP_SHOW_AI && mp_show_alpha(&s, t2 + 100 * ms) == 1.0f);
    CHECK(mp_show_step(&s, 1, 3, t2 + 116 * ms) == MP_SHOW_PEER);       // and back, blended: nothing to see

    // She leaves while her character still fades in: it fades out from the opacity it has, not from full.
    MpShow in = {.state = MP_SHOW_PEER_IN, .since_ns = t0};
    CHECK(mp_show_step(&in, 0, 90, t0 + 100 * ms) == MP_SHOW_PEER_OUT);
    float a = mp_show_alpha(&in, t0 + 100 * ms);
    CHECK(a > 0.39f && a < 0.41f);
    CHECK(mp_show_step(&in, 1, 0, t0 + 200 * ms) == MP_SHOW_PEER_IN && mp_show_alpha(&in, t0 + 200 * ms) == 0.0f);   // back: in at her place

    // Whatever comes in, the opacity stays within 0..1 and one tick moves at most one state on.
    MpShow any = {0};
    for (uint64_t i = 0, t = t0; i < 4000; i++, t += 16 * ms) {
        int before = any.state, wanted = (int)((i / 7 + i / 31) & 1), now = mp_show_step(&any, wanted, (float)(i % 200), t);
        float alpha = mp_show_alpha(&any, t);
        CHECK(now == any.state && now >= MP_SHOW_AI && now <= MP_SHOW_AI_IN && alpha >= 0.0f && alpha <= 1.0f);
        CHECK(now == before || alpha == 0.0f || alpha == 1.0f || (before == MP_SHOW_PEER_IN && now == MP_SHOW_PEER_OUT));   // no jump in opacity
    }

    // Dee holds only the Hero and watches Cal's Lanz: her pose is at Lanz and reports the Hero. No body follows it,
    // on any game, and no game draws her; the Hero is its game's AI's whoever holds it.
    MpPose dee = {.chr = LANZ + 1, .mates_n = 1, .mates = {{.slot = HERO}}};
    CHECK(mp_pose_watches(&dee, LANZ) && mp_show_ai_only(MP_MODE_BASE, HERO, 1) && mp_show_ai_only(MP_MODE_BASE, LANZ, 1));
    MpPose cal = {.chr = LANZ + 1, .mates_n = 2, .mates = {{.slot = LANZ}, {.slot = SENA}}};
    CHECK(!mp_pose_watches(&cal, LANZ) && !mp_show_ai_only(MP_MODE_BASE, LANZ, 0) && mp_show_ai_only(MP_MODE_BASE, HERO, 0));
    CHECK(!mp_show_ai_only(MP_MODE_FR, 5, 0) && mp_show_ai_only(MP_MODE_FR, 5, 1));
    MpPose eve = {.chr = NOAH + 1};                              // outside a party: reports nobody, controls Noah
    CHECK(!mp_pose_watches(&eve, NOAH));
    eve.watching = 1;                                            // a watcher with no character at all says so
    CHECK(mp_pose_watches(&eve, NOAH));
    // Bea is near but her pose has no place for Eunie: the body waits where it is through a pause, a lesson card
    // or a battle start however long, and through a story scene of hers for 30 s.
    CHECK(mp_show_waits(0, 0) && mp_show_waits(0, 3600000) && mp_show_waits(1, 29999) && !mp_show_waits(1, 30000));
    // Run cont38: Ann, 156 m from Bea on map 18, has Noah down. Her pose gives Noah's health to Bea's game near or far,
    // so Bea's game does not have him fighting at full HP; not from another map, and not while Ann plays a scene.
    MpPose ann = {.map = 18};
    CHECK(mp_mate_health_given(18, &ann) && !mp_mate_health_given(19, &ann));
    snprintf(ann.event, sizeof ann.event, "%s", "sq000204f");
    CHECK(!mp_mate_health_given(18, &ann));

    // One mover a body and frame: Bea moves Eunie's body, Ann her own Noah; Dee, who watches Lanz, must not also
    // move the body Cal moves.
    MpClaims claims = {0};
    CHECK(!mp_claim(&claims, 0x48, "Bea") && !mp_claim(&claims, 0x48, "bea") && !mp_claim(&claims, 0x41, "Ann"));
    CHECK(!mp_claim(&claims, 0x4a, "Cal"));
    const char *other = mp_claim(&claims, 0x4a, "Dee");
    CHECK(other && !strcmp(other, "Cal") && claims.n == 3);
    CHECK(!mp_claim(&claims, 0, "Dee"));                         // no body
    claims.n = 0;                                                // the next frame
    CHECK(!mp_claim(&claims, 0x4a, "Dee"));
}

// Ann's game draws Bea's Eunie: never translucent outside a hand-over fade, and why when it is (mp_fade_why). In the
// five-game run Eunie stayed translucent on Ann's game while Lanz was opaque.
static void fade(void) {
    const float solid[MP_FADE_CHANNELS] = {1, 1, 1, 1, 1, 1};
    int channel = 0;
    CHECK(mp_fade_alpha(solid, 0) == 1.0f && mp_fade_why(solid, 0, 0, 1.0f, 0, &channel) == MP_FADE_SOLID && channel == -1);
    CHECK(mp_fade_why(solid, 0, 0, -1.0f, 0, &channel) == MP_FADE_SOLID);       // a model of another class: the channels tell
    // Channel 1 counts only with flag bit 2 (main+0xb0db70).
    float second[MP_FADE_CHANNELS] = {1, 0, 1, 1, 1, 1};
    CHECK(mp_fade_alpha(second, 0) == 1.0f && mp_fade_alpha(second, 4) == 0.0f);
    // Our hand-over fade (channel 4) half-way: translucent on purpose while it runs ...
    float half[MP_FADE_CHANNELS] = {1, 1, 1, 1, 0.5f, 1};
    CHECK(mp_fade_alpha(half, 0) == 0.5f && mp_fade_why(half, 0, 0, 0.5f, 1, &channel) == MP_FADE_HANDOVER && channel == MP_FADE_OURS);
    // ... and a fault of ours once no hand-over runs: the audit sets the channel back to 1.
    CHECK(mp_fade_why(half, 0, 0, 0.5f, 0, &channel) == MP_FADE_LEFT && channel == MP_FADE_OURS);
    // The run's case: all channels at 1 again, written without telling the game, and the model kept the half-way
    // opacity of a moment a fade of the game's handed it over.
    CHECK(mp_fade_why(solid, 0, 0, 0.45f, 0, &channel) == MP_FADE_LATCHED && channel == -1);
    // The game's own fades and hides stay the game's; a part-faded game channel with no fade running is named.
    float game[MP_FADE_CHANNELS] = {1, 1, 0.6f, 1, 1, 1};
    CHECK(mp_fade_why(game, 0, 1 << 2, 0.6f, 0, &channel) == MP_FADE_GAME_ANIM && channel == 2);
    CHECK(mp_fade_why(game, 0, 0, 0.6f, 0, &channel) == MP_FADE_GAME_HELD && channel == 2);
    CHECK(mp_fade_why(game, 0, 0, -1.0f, 0, &channel) == MP_FADE_GAME_HELD && channel == 2);
    game[3] = 0;
    CHECK(mp_fade_why(game, 0, 0, 0.0f, 0, &channel) == MP_FADE_GAME_HIDES && channel == 3);
    // A model given 1 is drawn opaque whatever the channels say this moment (the next notice gives it the product).
    CHECK(mp_fade_why(half, 0, 0, 1.0f, 0, &channel) == MP_FADE_SOLID);
    for (int why = MP_FADE_SOLID; why <= MP_FADE_GAME_HELD; why++) CHECK(strcmp(mp_fade_why_text(why), "?") != 0);

    // One line a subject every 10 s.
    const uint64_t ms = 1000000;
    uint64_t said = 0, t = 7000 * ms;
    CHECK(mp_log_due(&said, t, MP_FADE_LOG_MS) && !mp_log_due(&said, t + 9999 * ms, MP_FADE_LOG_MS));
    CHECK(mp_log_due(&said, t + 10000 * ms, MP_FADE_LOG_MS) && !mp_log_due(&said, t + 10001 * ms, MP_FADE_LOG_MS));

    // Ann's game: the roster has Ann, Bea, Cal and Dee; Eve plays alone. A map load sends an empty roster for a
    // moment: Bea stays a member for MP_MEMBER_HOLD_MS (her figure is never an outsider's translucent one), Eve never is.
    MpParty p;
    MpMember ann = member("Ann", ALL, NOAH), bea = member("Bea", ALL, EUNIE), cal = member("Cal", ALL, LANZ), dee = member("Dee", 1 << HERO, LANZ);
    mp_party_new(&p, MP_MODE_BASE, &ann);
    mp_party_join(&p, &bea), mp_party_join(&p, &cal), mp_party_join(&p, &dee);
    MpMemberHold hold = {0};
    mp_member_hold_see(&hold, &p, "Ann", t);
    CHECK(mp_member_held(&hold, &p, "Bea", t) == 1 && mp_member_held(&hold, &p, "dee", t) == 1 && !mp_member_held(&hold, &p, "Eve", t));
    MpParty none = {.mode = MP_MODE_BASE};
    mp_member_hold_see(&hold, &none, "Ann", t + 100 * ms);       // an empty roster records nobody
    CHECK(mp_member_held(&hold, &none, "Bea", t + 100 * ms) == 2 && mp_member_held(&hold, &none, "Cal", t + 4999 * ms) == 2);
    CHECK(!mp_member_held(&hold, &none, "Bea", t + MP_MEMBER_HOLD_MS * ms) && !mp_member_held(&hold, &none, "Eve", t + 100 * ms));
    mp_member_hold_see(&hold, &p, "Ann", t + 6000 * ms);         // the roster is back
    CHECK(mp_member_held(&hold, &p, "Bea", t + 6000 * ms) == 1);
    // A roster this player is not in is no party of theirs: Eve's game holds nobody from it.
    MpMemberHold eve = {0};
    mp_member_hold_see(&eve, &p, "Eve", t);
    CHECK(!mp_member_held(&eve, &none, "Ann", t + ms));
    // More players than seats over time: the oldest seat is reused, the members just seen stay held.
    for (int i = 0; i < 3 * MP_PLAYERS; i++) {
        MpParty q;
        char name[MP_NAME];
        snprintf(name, sizeof name, "P%d", i);
        MpMember m = member(name, ALL, NOAH);
        mp_party_new(&q, MP_MODE_BASE, &ann);
        mp_party_join(&q, &m);
        mp_member_hold_see(&hold, &q, "Ann", t + (7000 + (uint64_t)i) * ms);
    }
    CHECK(mp_member_held(&hold, &none, "P20", t + 7100 * ms) == 2 && mp_member_held(&hold, &none, "Ann", t + 7100 * ms) == 2);
}

// A party that forms in steps, as in the five-game run: Ann (Noah) and Bea (Eunie), then Dee, whose game is at Lanz,
// then Cal, whose game is at Lanz too. Lanz passes through Ann's, Dee's and Cal's hands within a second or two.
static void builds(void) {
    const uint64_t ms = 1000000, settle = MP_BUILD_SETTLE_MS * ms;
    int early = 1 << NOAH | 1 << EUNIE | 1 << LANZ | 1 << HERO;
    MpMember ann = member("Ann", early, NOAH), bea = member("Bea", early, EUNIE), dee = member("Dee", early, LANZ), cal = member("Cal", early, LANZ);
    MpParty p;
    mp_party_new(&p, MP_MODE_BASE, &ann);
    CHECK(mp_party_join(&p, &bea) == 1 && p.owner[LANZ] == 0 && p.owner[EUNIE] == 1);
    // The share-out gives a third member the character their game is at: Dee plays Lanz until Cal comes.
    CHECK(mp_party_join(&p, &dee) == 2 && p.owner[LANZ] == 2 && mp_party_pick(&p, 2, 0) == LANZ);
    // Cal joins: Lanz is in Dee's hand, so Cal gets what is left and has no character to play for the moment.
    CHECK(mp_party_join(&p, &cal) == 3 && p.owner[LANZ] == 2 && mp_party_pick(&p, 3, 0) == -1);

    // Cal's game, from its first roster on. Noah's and Eunie's holders stay: their builds apply after the wait.
    // Lanz is Dee's for 400 ms: Dee's build is never written over Cal's record.
    MpBuildGate gate = {0};
    uint64_t t = 5000 * ms, watch = 0;
    CHECK(!mp_build_gate(&gate, &p, 3, LANZ, t) && !mp_build_gate(&gate, &p, 3, NOAH, t) && !mp_build_gate(&gate, &p, 3, EUNIE, t) &&
          !mp_build_gate(&gate, &p, 3, HERO, t));
    CHECK(!mp_watch_settled(&watch, mp_party_pick(&p, 3, 0) < 0, t));
    t += 400 * ms;
    CHECK(!mp_build_gate(&gate, &p, 3, LANZ, t) && !mp_watch_settled(&watch, 1, t));
    // Dee gives Lanz to Cal and keeps the Hero (the run's two trades): Cal plays Lanz, Dee watches.
    CHECK(mp_party_trade(&p, 2, LANZ, 3, HERO) && p.owner[LANZ] == 3 && p.owner[HERO] == 2);
    CHECK(mp_party_pick(&p, 3, 0) == LANZ && mp_party_pick(&p, 2, 0) == -1);
    CHECK(!mp_build_gate(&gate, &p, 3, LANZ, t) && !mp_watch_settled(&watch, mp_party_pick(&p, 3, 0) < 0, t) && !watch);
    t += settle;
    CHECK(!mp_build_gate(&gate, &p, 3, LANZ, t));                // Cal's own character: never another's build
    CHECK(mp_build_gate(&gate, &p, 3, NOAH, t) && mp_build_gate(&gate, &p, 3, EUNIE, t));
    CHECK(!mp_build_gate(&gate, &p, 3, HERO, t));                // the Hero went to Dee at the trade: its wait began there
    CHECK(mp_build_gate(&gate, &p, 3, HERO, t + settle));
    CHECK(!mp_build_gate(&gate, &p, 3, MIO, t) && !mp_build_gate(&gate, &p, -1, NOAH, t) && !mp_build_gate(&gate, &p, 3, -1, t) &&
          !mp_build_gate(&gate, &p, 3, MP_CHARS, t));            // nobody's, outside the party, no such slot
    CHECK(!mp_build_gate(&gate, &p, 3, NOAH, t + ms));           // ... and that look from outside reset Noah's wait

    // Bea's game: Lanz is Ann's, then Dee's, then Cal's. Each holder waits its own time; a holder who stays is applied.
    MpBuildGate bea_gate = {0};
    MpParty q;
    mp_party_new(&q, MP_MODE_BASE, &ann);
    mp_party_join(&q, &bea);
    t = 1000 * ms;
    CHECK(!mp_build_gate(&bea_gate, &q, 1, NOAH, t));
    CHECK(!mp_build_gate(&bea_gate, &q, 1, LANZ, t) && mp_build_gate(&bea_gate, &q, 1, LANZ, t + settle));
    mp_party_join(&q, &dee);
    t += settle + 100 * ms;
    CHECK(!mp_build_gate(&bea_gate, &q, 1, LANZ, t) && !mp_build_gate(&bea_gate, &q, 1, LANZ, t + settle - ms));
    mp_party_join(&q, &cal);
    CHECK(mp_party_trade(&q, 2, LANZ, 3, HERO));
    t += 500 * ms;
    CHECK(!mp_build_gate(&bea_gate, &q, 1, LANZ, t) && !strcmp(bea_gate.holder[LANZ], "Cal"));
    CHECK(mp_build_gate(&bea_gate, &q, 1, LANZ, t + settle) && mp_build_gate(&bea_gate, &q, 1, NOAH, t));

    // Dee's game: no character after the trade, a watcher once that has lasted.
    uint64_t dee_watch = 0;
    CHECK(!mp_watch_settled(&dee_watch, 1, t) && !mp_watch_settled(&dee_watch, 1, t + settle - ms) && mp_watch_settled(&dee_watch, 1, t + settle + ms));
    CHECK(!mp_watch_settled(&dee_watch, 0, t + settle + ms) && !dee_watch && !mp_watch_settled(&dee_watch, 1, t + settle + 2 * ms));

    // The Hero lock on Ann's game, Dee holding the Hero slot with Teach (chr 19), as in run cont416: a discussion
    // that needs Teach finds him available; any other Hero stays locked, so Ann cannot swap one in.
    CHECK(!mp_hero_lock_holds(19, 19, 19));                      // Teach is Dee's Hero and in Ann's party
    CHECK(!mp_hero_lock_holds(19, 19, 0));                       // Dee's build not applied yet: Teach is in the party
    CHECK(mp_hero_lock_holds(22, 19, 19));                       // Ashera, not in the party: the holder chooses
    CHECK(mp_hero_lock_holds(19, 22, 19));                       // Ann's own Ashera until Dee's Teach is put in
    CHECK(mp_hero_lock_holds(19, 19, 22));                       // Dee picked Ashera: Teach is on his way out
    CHECK(mp_hero_lock_holds(19, 0, 0) && mp_hero_lock_holds(19, -1, 0) && mp_hero_lock_holds(1, 1, 0));

    // The Arts of a record: Lanz as Heavy Guard (class 5) with three Arts and the Talent Art, as at the start of
    // the story; the entries of the classes he does not use do not count.
    static uint8_t rec[MP_BUILD_BYTES];
    uint16_t arts[MP_BUILD_ARTS] = {0}, live[MP_PALETTE_SLOTS] = {0};
    CHECK(mp_build_arts(rec, arts) == 0);                        // no class
    rec[8] = 65;
    CHECK(mp_build_arts(rec, arts) == 0);
    rec[8] = 5;
    uint8_t *entry = rec + 4 * 0xc0;
    memcpy(entry + 0x28, (uint16_t[]){54}, 2);                   // Talent Art
    memcpy(entry + 0x2c, (uint16_t[]){44}, 2);
    memcpy(entry + 0x30, (uint16_t[]){45}, 2);
    memcpy(entry + 0x34, (uint16_t[]){46}, 2);
    memcpy(entry + 0x38, (uint16_t[]){0xffff}, 2);               // an empty slot
    memcpy(rec + 0x2c, (uint16_t[]){7}, 2);                      // class 1's Art
    CHECK(mp_build_arts(rec, arts) == 4 && arts[0] == 54 && arts[1] == 44 && arts[2] == 45 && arts[3] == 46);
    // The palette the game builds from it: Arts in slots 0..2, the Talent Art in slot 15.
    CHECK(mp_palette_check(arts, 4, live) == MP_PALETTE_EMPTY);  // never set up for the battle: Cal's Lanz in the run
    live[0] = 44, live[1] = 45, live[2] = 46, live[15] = 54;
    CHECK(mp_palette_check(arts, 4, live) == MP_PALETTE_OK);
    live[3] = 99;                                                // an Art more than the record has is the game's business
    CHECK(mp_palette_check(arts, 4, live) == MP_PALETTE_OK);
    live[1] = 61;                                                // another member's build is still on it
    CHECK(mp_palette_check(arts, 4, live) == MP_PALETTE_DIFFERS);
    memset(live, 0, sizeof live);
    CHECK(mp_palette_check(arts, 0, live) == MP_PALETTE_OK);     // a record without Arts asks for none
    rec[8] = 64;                                                 // the last class entry stays inside the record
    CHECK(mp_build_arts(rec, arts) == 0);
    // What a menu changed on a character another member holds (mp_build_edits): Lanz, Cal's, as the class lesson on
    // Ann's game leaves him. The build Ann's game last wrote is Cal's: Heavy Guard with the Arts above.
    static uint8_t written[MP_BUILD_BYTES], now[MP_BUILD_BYTES];
    rec[8] = 5;
    memcpy(written, rec, sizeof written);
    memcpy(now, rec, sizeof now);
    CHECK(mp_build_edits(written, now) == 0);
    memset(now + 0x10 + 3 * 0xc0 + 0x88, 0x5a, 16);              // the game's heap cache pointers of a class entry
    CHECK(mp_build_edits(written, now) == 0);
    now[8] = 1;                                                  // the lesson made him a Swordfighter: other Arts too
    CHECK(mp_build_edits(written, now) == (MP_EDIT_CLASS | MP_EDIT_ARTS));
    now[8] = 5;
    memcpy(now + 4 * 0xc0 + 0x30, (uint16_t[]){47}, 2);          // one Art of his class swapped
    CHECK(mp_build_edits(written, now) == MP_EDIT_ARTS);
    memcpy(now + 4 * 0xc0 + 0x30, (uint16_t[]){45}, 2);
    now[0x10 + 6 * 0xc0 + 0x60] ^= 1;                            // a skill or gem of another class's entry
    now[0x30f0] ^= 1;                                            // and the outfit
    CHECK(mp_build_edits(written, now) == (MP_EDIT_CLASSES | MP_EDIT_OUTFIT));
    now[0x10 + 6 * 0xc0 + 0x60] ^= 1, now[0x30f0] ^= 1;
    CHECK(mp_build_edits(written, now) == 0);
    // The character's dirt (MP_BUILD_DIRT) changes on every game as the party swims or stands in the rain; Ann's
    // game took that for a menu edit 59 times in run cont41. It is no edit and no other look.
    now[MP_BUILD_DIRT] = 37;
    CHECK(mp_build_edits(written, now) == 0 && !mp_build_look_differs(written, now) && mp_build_look_byte(written, now) == -1);
    now[0x30f4] ^= 2;                                            // another outfit
    CHECK(mp_build_edits(written, now) == MP_EDIT_OUTFIT && mp_build_look_differs(written, now) &&
          mp_build_look_byte(written, now) == 0x30f4);
    now[0x30f4] ^= 2;
    now[0x30fd] ^= 1;                                            // the look's last byte, past the dirt
    CHECK(mp_build_edits(written, now) == MP_EDIT_OUTFIT && mp_build_look_byte(written, now) == 0x30fd);
    now[0x30fd] ^= 1;
    now[8] = 1;                                                  // another class shows another look
    CHECK(mp_build_look_differs(written, now) && mp_build_look_byte(written, now) == -1);
    now[8] = 5;
    // An empty palette a second into a battle an enemy began (Ann's game, all four characters): nobody has a weapon
    // out and the game has set nobody up yet, so it is left to the game, for as long as that lasts.
    uint64_t empty = 0, grace = MP_PALETTE_GRACE_MS * ms;
    CHECK(mp_palette_empty(0, 0, &empty, t) == MP_EMPTY_LEAVE && mp_palette_empty(0, -1, &empty, t + 60000 * ms) == MP_EMPTY_LEAVE && !empty);
    // The game set the character up and the palette is still empty at the next look: built from the record.
    CHECK(mp_palette_empty(1, 0, &empty, t) == MP_EMPTY_WATCH && mp_palette_empty(1, 0, &empty, t + grace - ms) == MP_EMPTY_WATCH);
    CHECK(mp_palette_empty(1, 0, &empty, t + grace + ms) == MP_EMPTY_BUILD);
    // The HP floor of a character another member holds (Lanz, Cal's, on Bea's game: the pose said 753, the copy 455).
    // The floor is the holder's HP, so the game's own step (HP + delta, never below min(HP, floor)) takes nothing
    // off for a hit that lands here, and follows the holder down and to a knock-out.
    MpHpHold hold = {0};
    int32_t restore = -1;
    CHECK(mp_hp_hold(&hold, 0, 753) == 753 && mp_hp_hold(&hold, 753, 753) == 753 && mp_hp_hold(&hold, 753, 455) == 455);
    CHECK(mp_hp_hold(&hold, 455, 0) == 0 && mp_hp_hold(&hold, 0, 300) == 300);
    CHECK(mp_hp_release(&hold, 300, &restore) && restore == 0 && !hold.held && !mp_hp_release(&hold, 0, &restore));
    // A lesson's own floor on this game (1) is kept under the hold, seen again when the lesson changes it (to 200,
    // then lifted) and given back at the end; a floor the game wrote meanwhile is not written over at the release.
    CHECK(mp_hp_hold(&hold, 1, 500) == 500 && mp_hp_hold(&hold, 500, 0) == 1 && mp_hp_hold(&hold, 200, 150) == 200);
    CHECK(mp_hp_hold(&hold, 200, 150) == 200 && mp_hp_hold(&hold, 0, 150) == 150 && mp_hp_hold(&hold, 150, 90) == 90);
    CHECK(mp_hp_hold(&hold, 7, 90) == 90 && mp_hp_release(&hold, 90, &restore) && restore == 7);
    CHECK(mp_hp_hold(&hold, 0, 90) == 90 && !mp_hp_release(&hold, 40, &restore) && restore == 7 && !hold.held);
    CHECK(mp_hp_hold(&hold, 0, UINT32_MAX) == INT32_MAX);
    // Cal's Lanz in Dee's game: the member's pose has the weapon out, the game never set the character up.
    empty = 0;
    CHECK(mp_palette_empty(0, 1, &empty, t) == MP_EMPTY_WATCH && mp_palette_empty(0, 1, &empty, t + 1000 * ms) == MP_EMPTY_BUILD);
    // The weapon goes away again before the second look: the wait starts over.
    empty = 0;
    CHECK(mp_palette_empty(0, 1, &empty, t) == MP_EMPTY_WATCH && mp_palette_empty(0, 0, &empty, t + 1000 * ms) == MP_EMPTY_LEAVE);
    CHECK(mp_palette_empty(0, 1, &empty, t + 2000 * ms) == MP_EMPTY_WATCH);
}

// Every character the party has is held by exactly one member whose game has it, and the shares are what they hold.
static int roster_sound(const MpParty *p) {
    unsigned in = 0;
    for (int u = 0; u < p->n; u++) in |= p->m[u].has;
    for (int c = 0; c < mp_chars(p->mode); c++) {
        int o = p->owner[c];
        if ((in >> c & 1) != (o >= 0) || (o >= 0 && !(p->m[o].has >> c & 1))) return 0;
    }
    for (int u = 0; u < p->n; u++)
        if (!p->m[u].busy && mp_party_count(p, u) != p->m[u].share) return 0;
    return 1;
}

// Each member's game reports `has` in turn, in `order`, as the story changes the party on every game a moment apart.
static int story_moves(MpParty *p, const int order[4], unsigned has) {
    int sound = 1;
    for (int k = 0; k < 4; k++) mp_party_has(p, order[k], has), sound &= roster_sound(p);
    return sound;
}

// Chapter 2 of the five-game run (story points 1056 to 1061; build/test/play/cont32). Ann, Cal, Bea and Dee formed
// the party while only Noah, Eunie and Lanz were in it, Ann playing Noah, Bea Eunie and Cal Lanz, Dee the guest's
// slot. The story then put Mio, Taion and Sena in their place, one game a moment after another: all three went to Ann,
// whose game said so first, and Bea and Cal watched. Ann claims Mio, Bea Taion and Cal Sena with their partners, so
// they get them in any order of reports, the claims hold while the characters are away, and the Hero is Dee's.
static void roster(void) {
    enum { NEL = 1 << NOAH | 1 << EUNIE | 1 << LANZ, MTS = 1 << MIO | 1 << TAION | 1 << SENA, SIX = NEL | MTS };
    enum { ANN, CAL, BEA, DEE };   // joining order: holders() letters A, B, C, D
    static const int orders[][4] = {{ANN, CAL, BEA, DEE}, {DEE, BEA, CAL, ANN}, {BEA, ANN, DEE, CAL}, {CAL, DEE, ANN, BEA}};
    MpMember ann = member("Ann", NEL, NOAH), cal = member("Cal", NEL, LANZ), bea = member("Bea", NEL, EUNIE), dee = member("Dee", NEL, -1);
    for (size_t k = 0; k < sizeof orders / sizeof *orders; k++) {
        const int *order = orders[k];
        MpParty p;
        mp_party_new(&p, MP_MODE_BASE, &ann);
        mp_party_join(&p, &cal), mp_party_join(&p, &bea), mp_party_join(&p, &dee);
        CHECK(!strcmp(holders(&p), "A-C-B--") && mp_party_pick(&p, DEE, 0) == -1 && roster_sound(&p));
        // Ann's game plays Mio in the scene that brings her (the leader of every game there), as in the run.
        p.m[ANN].current = MIO;
        CHECK(story_moves(&p, order, MTS) && !strcmp(holders(&p), "-A-C-B-"));
        CHECK(mp_party_pick(&p, BEA, 0) == TAION && mp_party_pick(&p, CAL, 0) == SENA && mp_party_pick(&p, DEE, 0) == -1);
        // Noah, Eunie and Lanz come back: their claimants have them again, and the pairs are whole.
        CHECK(story_moves(&p, order, SIX) && !strcmp(holders(&p), "AACCBB-"));
        // The guest comes: the member who claims the fewest characters, Dee, holds it and still watches.
        CHECK(story_moves(&p, order, SIX | 1 << HERO) && !strcmp(holders(&p), "AACCBBD") && mp_party_pick(&p, DEE, 0) == -1);
        // A split: Noah and Mio are away for a while. Ann holds nothing and watches; nobody takes her claims.
        CHECK(story_moves(&p, order, (SIX | 1 << HERO) & ~(1 << NOAH | 1 << MIO)) && !strcmp(holders(&p), "--CCBBD"));
        CHECK(mp_party_pick(&p, ANN, 0) == -1 && p.claim[NOAH] == ANN && p.claim[MIO] == ANN);
        // The guest goes and the two come back: Ann has them again; Dee watches with nothing.
        CHECK(story_moves(&p, order, SIX) && !strcmp(holders(&p), "AACCBB-") && p.claim[HERO] == DEE);
    }

    // The claimant gets a character back from another member's hand: Ann's game reports first and holds Taion
    // meanwhile, and she controls Taion when Bea's game has it too.
    MpParty p;
    mp_party_new(&p, MP_MODE_BASE, &ann);
    mp_party_join(&p, &cal), mp_party_join(&p, &bea), mp_party_join(&p, &dee);
    mp_party_has(&p, ANN, MTS);
    CHECK(p.owner[TAION] == ANN && p.claim[TAION] == BEA && p.owner[SENA] == ANN && p.claim[SENA] == CAL);
    p.m[ANN].current = TAION;
    mp_party_has(&p, BEA, MTS);
    CHECK(p.owner[TAION] == BEA && p.claim[TAION] == BEA && roster_sound(&p));
    // A holder in a battle keeps it until the battle ends; the shares count it as the claimant's already, so nothing
    // else goes to Cal meanwhile.
    p.m[ANN].current = SENA, p.m[ANN].busy = 1;
    mp_party_has(&p, CAL, MTS);
    CHECK(p.owner[SENA] == ANN && p.claim[SENA] == CAL && mp_party_count(&p, CAL) == 0 && p.m[CAL].share == 1);
    mp_party_has(&p, DEE, MTS);
    mp_party_settle(&p);   // a state change while the battle goes on
    CHECK(p.owner[SENA] == ANN && p.claim[SENA] == CAL && mp_party_count(&p, CAL) == 0);
    p.m[ANN].busy = 0;
    mp_party_settle(&p);   // the battle ends
    CHECK(!strcmp(holders(&p), "-A-C-B-") && roster_sound(&p));

    // The end of a battle gives back only what a claimant's game has again: Dee, who holds just the AI-only Hero,
    // keeps watching rather than taking a character another member claims (no share-out runs).
    mp_party_new(&p, MP_MODE_BASE, &ann);
    mp_party_join(&p, &cal), mp_party_join(&p, &bea), mp_party_join(&p, &dee);
    CHECK(story_moves(&p, orders[0], SIX | 1 << HERO) && !strcmp(holders(&p), "AACCBBD"));
    p.owner[TAION] = ANN, p.m[ANN].busy = 1;   // Ann held Taion while Bea's game lacked him, and is in a battle
    mp_party_settle(&p);
    CHECK(!strcmp(holders(&p), "AACABBD") && p.claim[TAION] == BEA);
    p.m[ANN].busy = 0;
    mp_party_settle(&p);
    CHECK(!strcmp(holders(&p), "AACCBBD") && p.claim[TAION] == BEA && p.claim[HERO] == DEE && roster_sound(&p));
    CHECK(mp_party_pick(&p, DEE, 0) == -1);

    // Who a battle lesson waits for (mp_sync.c lesson_release). In chapter 2's stretch nobody holds Noah, and a lesson
    // step that only Mio's holder can do waits for every member who holds a playable character, not for Noah's holder.
    mp_party_new(&p, MP_MODE_BASE, &ann);
    mp_party_join(&p, &cal), mp_party_join(&p, &bea), mp_party_join(&p, &dee);
    CHECK(story_moves(&p, orders[0], MTS) && !strcmp(holders(&p), "-A-C-B-"));
    CHECK(mp_lesson_waits(&p, BEA) == (1u << ANN | 1u << CAL) && mp_lesson_waits(&p, CAL) == (1u << ANN | 1u << BEA));
    CHECK(mp_lesson_waits(&p, DEE) == (1u << ANN | 1u << CAL | 1u << BEA) && mp_lesson_waits(&p, -1) == 0 && mp_lesson_waits(&p, 4) == 0);
    // The Hero is nobody's to play: Dee, who holds only the Hero, is waited for by nobody.
    CHECK(story_moves(&p, orders[0], MTS | 1 << HERO) && p.owner[HERO] == DEE && !(mp_lesson_waits(&p, BEA) >> DEE & 1));
    // The only member who holds a playable character does the step: theirs alone, and the watchers wait for them.
    MpMember solo = member("Solo", MTS, MIO), guest = member("Guest", MTS, -1);
    mp_party_new(&p, MP_MODE_BASE, &solo);
    mp_party_join(&p, &guest);
    mp_party_has(&p, 1, 0);   // the guest's game has none of them now
    CHECK(!strcmp(holders(&p), "-A-A-A-") && mp_lesson_waits(&p, 0) == 1u && mp_lesson_waits(&p, 1) == 1u);
    mp_party_has(&p, 0, 0);
    CHECK(mp_lesson_waits(&p, 0) == 0 && mp_lesson_waits(&p, 1) == 0);   // nobody can: the step ends
    CHECK(!mp_menu_lesson_net(&p, 0, MIO));   // a player alone keeps every menu lesson

    // Which menu lesson step a member's game may end when its player cannot get past it (mp_sync.c
    // menu_lesson_release): only one on a character another member holds. In run cont41 the cooking lesson (24) at a
    // camp, where no Characters menu is open, was ended on four games; it is every player's own, as is a step on a
    // character the player holds (lesson 23 on Noah, Ann's).
    mp_party_new(&p, MP_MODE_BASE, &ann);
    mp_party_join(&p, &cal), mp_party_join(&p, &bea), mp_party_join(&p, &dee);
    CHECK(story_moves(&p, orders[0], SIX | 1 << HERO) && !strcmp(holders(&p), "AACCBBD"));
    CHECK(!mp_menu_lesson_net(&p, ANN, -1) && !mp_menu_lesson_net(&p, BEA, -1) && !mp_menu_lesson_net(&p, DEE, -1));
    CHECK(!mp_menu_lesson_net(&p, ANN, NOAH) && mp_menu_lesson_net(&p, BEA, NOAH) && mp_menu_lesson_net(&p, DEE, NOAH));
    CHECK(!mp_menu_lesson_net(&p, BEA, TAION) && mp_menu_lesson_net(&p, ANN, LANZ) && mp_menu_lesson_net(&p, CAL, EUNIE));
    p.owner[LANZ] = -1;   // no member's game has him: no build of another member is on him
    CHECK(!mp_menu_lesson_net(&p, ANN, LANZ));
    CHECK(!mp_menu_lesson_net(&p, -1, NOAH) && !mp_menu_lesson_net(&p, 4, NOAH) && !mp_menu_lesson_net(&p, ANN, 7));

    // A standing want: Dee asks for Sena while no game has her; she is Dee's when she comes, and not Cal's.
    mp_party_new(&p, MP_MODE_BASE, &ann);
    mp_party_join(&p, &cal), mp_party_join(&p, &bea), mp_party_join(&p, &dee);
    CHECK(mp_party_reserve(&p, DEE, SENA) && mp_party_reserve(&p, DEE, SENA) && p.claim[SENA] == DEE);
    CHECK(!mp_party_reserve(&p, CAL, SENA));         // Dee claims her
    CHECK(!mp_party_reserve(&p, DEE, NOAH));         // in the party: ask Ann
    CHECK(!mp_party_reserve(&p, DEE, -1) && !mp_party_reserve(&p, DEE, MP_CHARS) && !mp_party_reserve(&p, 4, MIO));
    CHECK(story_moves(&p, orders[1], MTS) && !strcmp(holders(&p), "-A-C-D-") && mp_party_pick(&p, DEE, 0) == SENA);
    // A trade carries the claim: Dee gives Sena to Cal, who gets her back after the next time she is away.
    CHECK(mp_party_trade(&p, DEE, SENA, CAL, -1) && p.claim[SENA] == CAL);
    CHECK(story_moves(&p, orders[0], 0) && !strcmp(holders(&p), "-------"));
    CHECK(story_moves(&p, orders[2], MTS) && !strcmp(holders(&p), "-A-C-B-"));
    // A member who leaves takes their claims along: Cal's Sena, away now, is claimed again when she comes back, with
    // her partner Lanz, whom the share-out gave Dee.
    CHECK(story_moves(&p, orders[0], NEL) && !strcmp(holders(&p), "A-C-B--"));
    mp_party_leave(&p, CAL);
    CHECK(p.n == 3 && p.claim[SENA] == -1 && p.owner[LANZ] >= 0 && p.claim[LANZ] == p.owner[LANZ] && roster_sound(&p));
    int lanz = p.owner[LANZ];
    static const int three[4] = {0, 1, 2, 2};
    CHECK(story_moves(&p, three, NEL | MTS) && p.owner[SENA] == lanz && p.claim[SENA] == lanz);

    // Why each change, for the relay's log.
    char line[256];
    MpParty before;
    mp_party_new(&p, MP_MODE_BASE, &ann);
    mp_party_join(&p, &cal), mp_party_join(&p, &bea), mp_party_join(&p, &dee);
    before = p;
    mp_party_has(&p, ANN, MTS);
    CHECK(mp_party_change(&before, &p, MIO, line, sizeof line) && strstr(line, "Mio goes from nobody to Ann") && strstr(line, "partner Noah"));
    CHECK(mp_party_change(&before, &p, TAION, line, sizeof line) && strstr(line, "Bea claims it") && strstr(line, "meanwhile"));
    CHECK(mp_party_change(&before, &p, NOAH, line, sizeof line) && strstr(line, "Noah goes from Ann to "));
    CHECK(!mp_party_change(&before, &p, EUNIE, line, sizeof line) && !mp_party_change(&before, &p, HERO, line, sizeof line));
    before = p;
    mp_party_has(&p, BEA, MTS);
    CHECK(mp_party_change(&before, &p, TAION, line, sizeof line) && strstr(line, "Taion goes from Ann to Bea: back with Bea, who claims it"));

    // The end of chapter 2 in the five-game run (build/test/play/cont34; story 1061 to 1068, scenes 10042 to 10045
    // skipped). Ann, Bea, Dee and Cal joined in that order with their XC3_MP_TRADE wants told first: Ann Noah and Mio,
    // Bea Eunie and Taion, Cal Lanz and Sena, Dee (the guest) the Hero, while only Mio, Taion and Sena were in the
    // party and every game's leader was Taion. Each join deals the wants at once: no share-out hands Taion to Dee, who
    // controls him, for a trade to give him back.
    enum { ANN4, BEA4, DEE4, CAL4 };   // holders() letters A, B, C, D
    enum { NTS = 1 << NOAH | 1 << TAION | 1 << SENA };
    MpMember ann4 = member("Ann", MTS, TAION), bea4 = member("Bea", MTS, TAION), dee4 = member("Dee", MTS, TAION), cal4 = member("Cal", MTS, TAION);
    ann4.wants = 1 << NOAH | 1 << MIO, bea4.wants = 1 << EUNIE | 1 << TAION, dee4.wants = 1 << HERO, cal4.wants = 1 << LANZ | 1 << SENA;
    mp_party_new(&p, MP_MODE_BASE, &ann4);
    CHECK(p.claim[NOAH] == ANN4 && p.chosen == (1 << NOAH | 1 << MIO) && !p.m[0].wants);
    before = p;
    CHECK(mp_party_join(&p, &bea4) == BEA4 && !strcmp(holders(&p), "-A-B-A-") && p.claim[EUNIE] == BEA4);
    CHECK(mp_party_change(&before, &p, TAION, line, sizeof line) && strstr(line, "Taion goes from Ann to Bea: a trade, a gift or a want"));
    CHECK(mp_party_join(&p, &dee4) == DEE4 && !strcmp(holders(&p), "-A-B-A-") && p.m[DEE4].share == 0 && p.claim[HERO] == DEE4);
    CHECK(mp_party_join(&p, &cal4) == CAL4 && !strcmp(holders(&p), "-A-B-D-") && p.claim[LANZ] == CAL4 && roster_sound(&p));
    MpParty dealt = p;
    // A joiner's want of a character another member chose stays a want: Eve gets no Taion, and no fair share either.
    MpMember eve = member("Eve", MTS, TAION);
    eve.wants = 1 << TAION;
    CHECK(mp_party_join(&p, &eve) == 4 && !strcmp(holders(&p), "-A-B-D-") && p.claim[TAION] == BEA4 && p.m[4].share == 0);
    p = dealt;

    // The story then changes every game's party a few seconds apart: each game reports between the scenes, Mio, Taion
    // and Sena left first, and for a moment each game had Noah alone. All four games are in the scenes (settling).
    for (int i = 0; i < p.n; i++) mp_party_settling(&p, i, 1);
    CHECK(!strcmp(holders(&p), "-A-B-D-"));
    before = p;
    mp_party_has(&p, ANN4, NTS);   // Ann's game first: Mio left out. Ann holds him through it, nobody else.
    CHECK(!strcmp(holders(&p), "AA-B-D-"));
    CHECK(mp_party_change(&before, &p, MIO, line, sizeof line) && strstr(line, "Mio stays with Ann") && strstr(line, "held through"));
    mp_party_settling(&p, ANN4, 0);   // Ann's game settles while the others still play the scene with Mio: still Ann's
    CHECK(!strcmp(holders(&p), "AA-B-D-"));
    mp_party_has(&p, DEE4, NTS);
    mp_party_has(&p, BEA4, 1 << NOAH);   // Bea's game: Noah alone. Taion stays with Bea.
    mp_party_has(&p, ANN4, 1 << NOAH);
    mp_party_has(&p, DEE4, 1 << NOAH);
    CHECK(!strcmp(holders(&p), "AA-B-D-"));
    mp_party_has(&p, CAL4, NTS);         // no game has Mio now
    CHECK(!strcmp(holders(&p), "A--B-D-"));
    mp_party_has(&p, CAL4, 1 << NOAH);
    CHECK(!strcmp(holders(&p), "A------") && roster_sound(&p) && mp_party_pick(&p, BEA4, 0) == -1);   // Bea watches
    // Ann's game ends the scenes first with all six: Eunie and Taion go straight to Bea, Lanz and Sena to Cal, whose
    // games still play the scenes, rather than to Ann until their reports come.
    mp_party_settling(&p, ANN4, 1);
    before = p;
    mp_party_has(&p, ANN4, SIX);
    CHECK(!strcmp(holders(&p), "AABBDD-"));
    CHECK(mp_party_change(&before, &p, TAION, line, sizeof line) && strstr(line, "Taion goes from nobody to Bea") && strstr(line, "theirs at once"));
    mp_party_has(&p, CAL4, SIX), mp_party_has(&p, BEA4, SIX), mp_party_has(&p, DEE4, SIX);
    for (int i = 0; i < p.n; i++) mp_party_settling(&p, i, 0);
    CHECK(!strcmp(holders(&p), "AABBDD-") && roster_sound(&p) && p.claim[HERO] == DEE4);

    // A claimant whose game does not follow: Bea's game plays a scene of its own while the story brings Eunie and Taion
    // to the others. They are hers at once, and when her game settles without them a member whose game has them and
    // has settled holds them meanwhile; a later scene of hers takes nothing back; her game's report gives them back.
    p = dealt;
    for (int i = 0; i < p.n; i++) mp_party_has(&p, i, 1 << NOAH);
    CHECK(!strcmp(holders(&p), "A------"));
    mp_party_settling(&p, BEA4, 1);
    mp_party_has(&p, ANN4, SIX);   // Cal's game has settled: Lanz and Sena are Ann's meanwhile, as before
    CHECK(!strcmp(holders(&p), "AABBAA-"));
    before = p;
    mp_party_settling(&p, BEA4, 0);
    CHECK(!strcmp(holders(&p), "AAAAAA-") && p.claim[TAION] == BEA4 && roster_sound(&p));
    CHECK(mp_party_change(&before, &p, TAION, line, sizeof line) && strstr(line, "Taion goes from Bea to Ann") && strstr(line, "held meanwhile"));
    mp_party_settling(&p, BEA4, 1);
    CHECK(!strcmp(holders(&p), "AAAAAA-"));
    mp_party_has(&p, BEA4, SIX);
    CHECK(!strcmp(holders(&p), "AABBAA-") && roster_sound(&p));

    // A holder whose game left a character out keeps it only while every game that has it is still changing its
    // party: Dee's game has settled with Mio, so Mio goes to Dee once Ann's game has settled without him.
    p = dealt;
    mp_party_settling(&p, ANN4, 1);
    mp_party_has(&p, ANN4, NTS);
    CHECK(!strcmp(holders(&p), "AA-B-D-"));
    mp_party_settling(&p, ANN4, 0);
    CHECK(!strcmp(holders(&p), "AC-B-D-") && p.claim[MIO] == ANN4 && roster_sound(&p));

    // When a game counts as changing its party (MpSettle), from its reports.
    MpSettle s = {0};
    const uint64_t t0 = 1000000000ull, ms = 1000000ull;
    mp_settle_has(&s, MTS, t0);   // the first report is where it starts, not a change
    mp_settle_pose(&s, 18, 1061, 0, t0);
    CHECK(!mp_settling(&s, t0));
    mp_settle_pose(&s, 18, 1061, 10042, t0 + 100 * ms);   // a scene: up to 20 s of it
    CHECK(mp_settling(&s, t0 + 100 * ms) && mp_settling(&s, t0 + 20000 * ms) && !mp_settling(&s, t0 + 20200 * ms));
    mp_settle_pose(&s, 18, 1062, 0, t0 + 2000 * ms);   // it ends, at the next story point: 3 s more
    CHECK(mp_settling(&s, t0 + 4900 * ms) && !mp_settling(&s, t0 + 5100 * ms));
    mp_settle_has(&s, 1 << NOAH, t0 + 6000 * ms);   // a change of its party: 3 s
    CHECK(mp_settling(&s, t0 + 8900 * ms) && !mp_settling(&s, t0 + 9100 * ms));
    mp_settle_has(&s, 1 << NOAH, t0 + 10000 * ms);   // the same party again
    mp_settle_pose(&s, 18, 1062, 0, t0 + 10000 * ms);
    CHECK(!mp_settling(&s, t0 + 10000 * ms));
    mp_settle_pose(&s, 0, 0, 0, t0 + 11000 * ms);   // a map load, which has no story point
    CHECK(mp_settling(&s, t0 + 15000 * ms));
    mp_settle_pose(&s, 19, 1062, 0, t0 + 16000 * ms);
    CHECK(mp_settling(&s, t0 + 18900 * ms) && !mp_settling(&s, t0 + 19100 * ms));
}

// The party's quest pace (mp_quest_pace, mp_quest_moves_see): the party game furthest along a quest sets the pace, the
// leader's game following a member's too. Run cont415: quest 74 goes 448 (scene tq002604f), 449 (a battle), 450 (scene
// tq002605f); Bea's game took it to 450 while Ann's, the leader's, stayed at 448 and fought the battle again later.
static void quest_pace(void) {
    const uint16_t chain[] = {448, 449, 450, 451};
    MpQuestSeat seats[3] = {{449, 0, 1}, {450, 0, 1}, {448, 0, 1}};
    // Ann at 448: Bea (450) is ahead of Cal (449) and is followed.
    CHECK(mp_quest_pace(chain, 4, 0, 0, seats, 3) == 1);
    // A seat that does not count yet (a member's place brought into the party) is passed over.
    seats[1].counts = 0;
    CHECK(mp_quest_pace(chain, 4, 0, 0, seats, 3) == 0);
    seats[1].counts = 1;
    // At the same purpose, finished tasks are ahead of unfinished ones; of equals, the first listed (roster order).
    MpQuestSeat same[3] = {{449, 0, 1}, {449, 1, 1}, {449, 1, 1}};
    CHECK(mp_quest_pace(chain, 4, 0, 0, same, 3) == 1);
    MpQuestSeat tie[2] = {{450, 1, 1}, {450, 1, 1}};
    CHECK(mp_quest_pace(chain, 4, 0, 0, tie, 2) == 0);
    // At this game's purpose: followed only when its tasks are done there and not here.
    MpQuestSeat here[1] = {{448, 1, 1}};
    CHECK(mp_quest_pace(chain, 4, 0, 0, here, 1) == 0);
    CHECK(mp_quest_pace(chain, 4, 0, 1, here, 1) == -1);
    here[0].ready = 0;
    CHECK(mp_quest_pace(chain, 4, 0, 0, here, 1) == -1);
    // Only forward: games behind this one, or off its way, are never followed. So of two games that moved at once,
    // only the one behind follows: Ann at 449 does not follow Bea at 448, Bea follows Ann.
    MpQuestSeat behind[2] = {{447, 1, 1}, {900, 1, 1}};
    CHECK(mp_quest_pace(chain + 1, 3, 0, 0, behind, 2) == -1);
    MpQuestSeat ann[1] = {{449, 0, 1}}, bea[1] = {{448, 1, 1}};
    CHECK(mp_quest_pace(chain, 4, 0, 0, ann, 1) == 0 && mp_quest_pace(chain + 1, 3, 0, 0, bea, 1) == -1);
    // A way that comes back on itself cannot tell ahead from behind: nothing is followed. Nor with no way, or no seat.
    CHECK(mp_quest_pace(chain, 4, 1, 0, seats, 3) == -1 && mp_quest_pace(chain, 0, 0, 0, seats, 3) == -1);
    MpQuestSeat none[1] = {{0, 1, 1}};
    CHECK(mp_quest_pace(chain, 4, 0, 0, none, 1) == -1 && mp_quest_pace(chain, 4, 0, 0, seats, 0) == -1);

    // What a member brought into the party does not count until the member's game moves it there.
    static MpQuestMoves m;
    static MpQuests q;
    mp_quest_moves_reset(&m, "Bea");
    CHECK(!strcmp(m.name, "Bea") && !mp_quest_moved(&m, 74));   // no report yet: nothing counts
    q = (MpQuests){.n = 100, .active_n = 2, .active = {{74, 448, 0}, {80, 500, 0}}};
    q.done[(10 - 1) / 8] |= 1u << ((10 - 1) % 8);                // quest 10 done before the party
    mp_quest_moves_see(&m, &q);
    CHECK(!mp_quest_moved(&m, 74) && !mp_quest_moved(&m, 80) && !mp_quest_moved(&m, 10));
    CHECK(mp_quest_moved(&m, 90));                                // not brought: counts once begun in the party
    mp_quest_moves_see(&m, &q);                                   // the same report: still not moved
    CHECK(!mp_quest_moved(&m, 74));
    q.active[0].ready = 1;                                        // quest 74's tasks done at 448: moved
    mp_quest_moves_see(&m, &q);
    CHECK(mp_quest_moved(&m, 74) && !mp_quest_moved(&m, 80));
    q.active[0].ready = 0;                                        // and it stays counted
    mp_quest_moves_see(&m, &q);
    CHECK(mp_quest_moved(&m, 74));
    q.active_n = 1;                                               // quest 80 off the report: read as unchanged
    mp_quest_moves_see(&m, &q);
    CHECK(!mp_quest_moved(&m, 80));
    q.done[(80 - 1) / 8] |= 1u << ((80 - 1) % 8);                 // quest 80 finished in the party: moved
    mp_quest_moves_see(&m, &q);
    CHECK(mp_quest_moved(&m, 80) && !mp_quest_moved(&m, 10) && !mp_quest_moved(&m, 0) && !mp_quest_moved(&m, 5000));
    mp_quest_moves_reset(&m, NULL);                               // left the party: starts over
    CHECK(!m.name[0] && !mp_quest_moved(&m, 74));
}

// The scene of a quest's talk task (mp_talk_owned, mp_talk_scene_due, mp_talk_seen). Run cont418, quest 85 "A Twist of
// Fate": purpose 509 is a talk with the Armory Pilot, whose talk entry for "purpose 509 in state 1" is tq001102t, which
// links to the scene tq001103. Ann's game played it; the members' games played nothing, and their catch-up finished
// purpose 509 without the scene.
static void talk_scene(void) {
    // The Armory Pilot's entry (FLD_ConditionList row 9975: a quest condition on purpose 509, state 1) is purpose 509's.
    MpTalkCond pilot = {3, 0, 1, 1, 509};
    CHECK(mp_talk_owned(&pilot, 509) && !mp_talk_owned(&pilot, 510) && !mp_talk_owned(&pilot, 0));
    // Travis's entries: tq001114t for purpose 510 is not purpose 513's; one on quest 85 done (a quest, states 2..3) is
    // nobody's talk step; nor is one on a story range or a game flag (condition types 2 and 5).
    MpTalkCond other = {3, 0, 1, 1, 510}, done = {3, 1, 2, 3, 85}, story_range = {2, 0, 0, 0, 0}, flag = {5, 0, 0, 0, 0};
    CHECK(!mp_talk_owned(&other, 513) && !mp_talk_owned(&done, 85) && !mp_talk_owned(&story_range, 513) &&
          !mp_talk_owned(&flag, 513));
    // A purpose in a state range that leaves out "active" is not the talk of that purpose now.
    MpTalkCond after = {3, 0, 2, 2, 745};
    CHECK(!mp_talk_owned(&after, 745));

    // The catch-up: a talk with a scene not seen here asks for it once the event system is free, and waits before;
    // a talk with no scene (a dialogue box) or one whose scene this game played is finished as any other task.
    CHECK(mp_talk_scene_due(1, 0, 1) == MP_TALK_ASK && mp_talk_scene_due(1, 0, 0) == MP_TALK_WAIT);
    CHECK(mp_talk_scene_due(0, 0, 0) == MP_TALK_NONE && mp_talk_scene_due(0, 0, 1) == MP_TALK_NONE);
    CHECK(mp_talk_scene_due(1, 1, 0) == MP_TALK_NONE && mp_talk_scene_due(1, 1, 1) == MP_TALK_NONE);

    // Bea's game joins Ann's tq001103 and notes purpose 509; its catch-up then plays the scene no second time.
    static MpTalkSeen seen;
    CHECK(!mp_talk_seen(&seen, 509) && !mp_talk_seen(&seen, 0));
    mp_talk_seen_note(&seen, 509);
    mp_talk_seen_note(&seen, 509);   // once only: noted twice, it takes one place
    CHECK(mp_talk_seen(&seen, 509) && !mp_talk_seen(&seen, 513) && seen.next == 1);
    CHECK(mp_talk_scene_due(1, mp_talk_seen(&seen, 509), 1) == MP_TALK_NONE);
    CHECK(mp_talk_scene_due(1, mp_talk_seen(&seen, 513), 1) == MP_TALK_ASK);
    mp_talk_seen_note(&seen, 0);     // no purpose: nothing noted
    CHECK(seen.next == 1);
    // The oldest is let go once MP_TALK_SEEN more were noted.
    for (uint32_t p = 1000; p < 1000 + MP_TALK_SEEN; p++) mp_talk_seen_note(&seen, p);
    CHECK(!mp_talk_seen(&seen, 509) && mp_talk_seen(&seen, 1000) && mp_talk_seen(&seen, 1000 + MP_TALK_SEEN - 1));
}

int main(void) {
    party();
    quest_pace();
    talk_scene();
    builds();
    roster();
    standing();
    field_heal();
    field_events();
    foe_ordinals();
    foe_runner();
    show();
    fade();
    wire();
    motion_wire();
    pending_motion_wire();
    motion_clock();
    motion();
    mmo();
    relay();
    printf(fails ? "mp_check: %d failed\n" : "mp_check: ok\n", fails);
    return fails != 0;
}
