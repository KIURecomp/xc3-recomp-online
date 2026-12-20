// Multiplayer combat and battle actor callbacks.
#include <math.h>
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
#include "prompts.h"
#include "ui_mouse.h"
#include "world.h"

#define CHAIN_FACE_MASK ((1u << B_A) | (1u << B_B) | (1u << B_X) | (1u << B_Y))
#define CHAIN_ART_MASK  ((1u << B_X) | (1u << B_Y) | (1u << B_B))
#define CHAIN_BARRIER_NS (5 * SEC_NS)
#define CHAIN_GAUGE_REST_NS (10 * SEC_NS)   // after a Chain Attack, members' gauges are not taken for this long
#define CHAIN_STALL_NS (60 * SEC_NS)   // the longest a choice waits for a game that does not catch up
#define CHAIN_STALL_SURE_NS (8 * SEC_NS)   // the same once the picker's pose shows the wait cannot end (mp_chain_share)
// A remote picker's choice comes within CHAIN_STALL_NS + PICK_AUTO_NS of the menu, which opens after the previous Art
// has played: past this since the last choice, its game has stopped taking part (chain_round_picker).
#define CHAIN_PICKER_LOST_NS (CHAIN_STALL_NS + PICK_AUTO_NS + 30 * SEC_NS)
#define CHAIN_PICKER_LEFT_NS (5 * SEC_NS)
#define CHAIN_ABORT_STUCK_NS (20 * SEC_NS)   // an aborted Chain Attack standing in one phase this long is closed (mp_chain_share)
#define CHAIN_STARTER_ENDED_NS (10 * SEC_NS) // a starter's game past CHAIN_END this long is gone for a joined game (mp_chain_share)
// Any Chain Attack standing at one round, choice and phase this long is closed: longer than the longest wait for a remote
// picker (CHAIN_PICKER_LOST_NS) and for a joined game (CHAIN_STALL_NS).
#define CHAIN_STUCK_NS (150 * SEC_NS)
#define CHAIN_TP_REMOTE (UINT64_C(1) << 63)
#define CHAIN_TP_READY (UINT64_C(1) << 62)
#define CHAIN_TP_CUE (UINT64_C(1) << 61)
#define CHAIN_TP_LOCAL (UINT64_C(1) << 60)

enum { CHAIN_NONE = 0, CHAIN_PENDING = 1, CHAIN_ACTIVE = 2 };

// Hit flags at Hit+0x5a (56-bit little-endian bitfield verified in main+0x1d6398 / main+0x2095f8).
#define HF_HEAL      (1ull << 0)
#define HF_REVIVE    (1ull << 1)
#define HF_OFFENSIVE (1ull << 8)
#define HF_DOT       (1ull << 16)
#define HF_DISPEL    (1ull << 18)
#define HF_SMASH     (1ull << 34)
#define MP_MATE_INCAP 4u
#define MP_MATE_REACTION 8u

typedef struct {
    uint32_t handle, direct_dealt, shield_dealt;
    uint8_t runs, remote_smash, was_sleeping;
    uint8_t react_seq, react_ev, react_kb, react_applier;
    uint8_t dispel_seq, wake_seq;
    uint64_t react_at_ns;
} FoeHit;

typedef struct {
    uint32_t handle, type, hp, dealt, shield_dealt, owner_hp;
    float home[3];
    int ran, had_owner;
    char owner[MP_NAME];
    uint8_t defeated, both_said;   // both_said: another game also runs this enemy, logged once (mp_fight_together)
    uint8_t defeat_wait_said;      // its runner's defeat waits in the queue during a Chain Attack, logged once
    uint8_t nth, owner_react_init, owner_react_seq, last_combo;
    uint64_t last_combo_ns, chain_grace_ns, local_status_rows, reaction_sample_ns, both_since_ns;
    uint64_t local_st_grace[MP_STATUS_ROW_MAX + 1];
    uint64_t own_sum, sums_ns;     // damage this game's characters dealt while it ran the enemy, and the last report of it
    uint32_t sums_hp;              // the HP at that report
    uint64_t low_since_ns;         // since when this follower's copy stands far under its runner's HP (mp_fight_together)
} Copy;

typedef struct {
    char name[MP_NAME];
    uint32_t handle;
    MpFoe foe;
    uint8_t seen, gap_said;
    uint64_t last_seen_ns, gap_since_ns;   // a member's copy far below this game's HP since (mp_fight_together)
    uint64_t sum;                          // the member's damage this game took off while it ran the enemy
} Taken;

typedef struct { uint32_t handle, type, max_hp; float home[3]; uint8_t nth, level, ready, seen; uint64_t spawn_ns; } SpawnedFoe;
typedef struct { uint32_t type; float home[3]; uint8_t nth; uint64_t at_ns; uint32_t handle; int ran; } DeadFoe;
typedef struct { MpEncounter event; uint32_t handle, remaining; uint16_t story; uint64_t received; uint8_t handoff, entered; } PendingDefeat;
typedef struct { uint32_t handle; MpBattleAction action; } MyFoeAct;
typedef struct {
    uint32_t handle, version;
    uint8_t initialized, pending, member, index, issued, playing;
    uint8_t issued_seq;
    MpBattleAction action;
    int8_t form;
} RemoteAction;
typedef struct { char name[MP_NAME]; uint32_t baseline, foes[MP_FOES]; } ActionSource;
// join_said: the enemy's joining of this game's battle was logged (mp_foes_show).
typedef struct { uint32_t handle; MpSmooth sm; MpAnimation animation; uint64_t idle_actor; uint8_t seen, join_said; char owner[MP_NAME]; } FoeSmooth;
typedef struct { MpGrant g; uint64_t at_ns; } OutGrant;
typedef struct { uint8_t n, valid; MpEffect st[MP_STATUS_MAX]; } MateSnap;
typedef struct {
    char name[MP_NAME];
    uint32_t healed[MP_CHARS];
    uint8_t revive_seq[MP_CHARS], cleanse_seq[MP_CHARS], grant_last_seq;
} SupportSeen;

typedef struct {
    uint8_t in_party_multi, fighting_mates;
    uint8_t held;                      // the party slots this game's member plays (mp_mates_read)
    uint64_t field_inside[MP_CHARS];   // when a member's heal last reached this game's character (mp_heals_take)
    uint8_t mates_up;                  // characters other members play in this game's battle and report standing
    uint8_t hero_ai;                   // the party is Noah's: the Hero (slot 6) is each game's own AI (mp_show_ai_only)
    uint64_t mates_up_ns;              // when mp_mates_show last found one
    unsigned mine_up;                  // this player's own characters its pose reports standing (mp_mates_show)
    uint64_t mine_up_ns;               // when mp_mates_show last found one
    char joint_why[MP_SEEN][64];       // for each member mp_mates_show last saw: why their fight counts or not here
    int joint_n;                       //   (for the log of a defeat the party's fight did not hold, mp_game_defeat_check)
    uint64_t defeat_due_ns;            // when mp_game_defeat_check last let a due defeat through (mp_game_retry_point)
    uint64_t over_jump_ns;             // when a game-over jump last started here (mp_game_retry_point, mp_game_over_request)
    uint64_t party_down_ns;            // since when every playable character is down in this game's battle (mp_mates_show)
    uint64_t party_down_seen_ns;       //   and when that was last read
    uint64_t watch_lost_ns;            // when a watcher's fight was found lost (mp_combat_watch_lost)
    uint64_t mates_down_ns;            // when this game, in a battle with a member's game in it, last saw none of their characters standing
    uint32_t slot_h[MP_CHARS][3];      // [0] human, [1] active body, [2] recent un-interlinked Ouroboros
    uint64_t slot_old_until[MP_CHARS];
    int16_t slot_actor_idx[MP_CHARS];
    MpSmooth mate_sm[MP_CHARS];
    uint8_t mate_of[MP_CHARS];
    char mate_holder[MP_CHARS][MP_NAME];
    MpAnimation mate_animation[MP_CHARS];
    uint32_t mate_handle[MP_CHARS], mate_body[MP_CHARS];
    uint32_t muted_body[MP_CHARS];
    MateSnap mate_snap[MP_CHARS];
    uint64_t mate_grant_grace[MP_CHARS][MP_STATUS_ROW_MAX + 1];
    MpBattleAction my_act[MP_CHARS];
    RemoteAction remote_act[MP_CHARS], remote_foe_act[MP_FOES];
    ActionSource action_source[MP_PLAYERS];
    MyFoeAct my_foe_act[MP_FOES];
    int remote_foe_act_n;
    FoeSmooth foe_sm[MP_FOES * 2];
    struct { uint64_t comp; uint32_t body; } led[MP_CHARS];
    MpShow show[MP_CHARS];             // the hand-over of each slot's body between this game's AI and its member
    uint32_t show_body[MP_CHARS];      // the body that hand-over holds or fades, 0 when the AI has it at full opacity
    float hold_pos[MP_CHARS][3], hold_yaw[MP_CHARS];   // where a body stands still while it fades out
    float blend_from[MP_CHARS][3], blend_off[MP_CHARS][3];   // a short hand-over: where the AI had the body, and what
    uint8_t blend_pending[MP_CHARS];                         // is left of the way to the member's place
    uint64_t blend_ns[MP_CHARS];
    uint8_t mate_drawn[MP_CHARS];      // a followed body's weapon as its member's pose has it: 1 sheathed, 2 drawn, 0 not followed
    uint64_t drawn_ns[MP_CHARS];       // when mirror_drawn last set it
    MpHpHold hp_hold[MP_CHARS];        // the HP floor of each character whose health a member's pose gives (mp_mate_vitals_set)
    uint32_t hp_held[MP_CHARS];        // and the party handle it was written to
    uint64_t far_ns[MP_CHARS];         // when an out-of-range member's pose last gave the character's health (mates_far_health)
    uint8_t far_down[MP_CHARS];        // and whether that health was 0
    uint8_t far_kept[MP_CHARS];        // a character kept down in this game's battle though its far holder's game stands it
    // The proof that the holder's health is written every frame: per character and battle, the frames written and
    // those in which this game's battle copy was below / above the holder's HP or had another maximum just before.
    struct { uint32_t frames, low, high, max, gap; uint8_t said, fights; } hp_seen[MP_CHARS];
    uint64_t wait_ns[MP_CHARS];        // since when a followed body stands waiting for its member's pose (mp_show_waits)
    uint64_t fade_said_ns[MP_CHARS];   // fade_audit: when a slot's body was last logged as drawn translucent
    uint64_t fade_held_ns[MP_CHARS];   // and since when a channel of the game's holds it part-faded
    uint32_t healed[MP_CHARS], revive_hp[MP_CHARS], revive_fix_hp[MP_CHARS];
    uint8_t revive_seq[MP_CHARS], revive_buff[MP_CHARS], revive_fix_ticks[MP_CHARS], cleanse_seq[MP_CHARS], grant_seq;
    uint8_t in_status_mirror;
    OutGrant out_grants[MP_GRANTS];
    int out_grants_n;
    SupportSeen support_seen[MP_SEEN];
    FoeHit foe_hit[MP_FOES * 2];
    int foe_hit_n;
    uint32_t foe_handles[MP_FOES];
    int foe_handles_n;
    Enemy held_foes[ENEMY_MAX];
    uint32_t held_n;
    uint32_t watch_handle[ENEMY_MAX];
    uint64_t watch_actor[ENEMY_MAX];
    uint32_t watch_n;
    Copy last[MP_FOES];
    int last_n;
    uint32_t map;
    uint8_t was_chain;
    Taken taken[ENEMY_MAX];
    int taken_n;
    SpawnedFoe spawned[MP_FOES];
    int spawned_n;
    uint64_t join_why_ns;   // when mp_foes_show last said why an enemy of a member's battle did not join here
    DeadFoe dead[MP_FOES * 2];
    int dead_n;
    PendingDefeat pending[MP_FOES * 2];
    int pending_n;
    struct { uint64_t st; uint8_t row; uint64_t until_ns; } ail_cd[64];
    int ail_cd_next;
} CombatState;

typedef struct {
    uint8_t joined, chained, round, was, picks, chose, chose_mine, last, tested, aborted;
    uint8_t rev_sync_round, scored, checked, ended, wait_finish, offer, remote_flow, order_confirmed, order_selected;
    uint32_t session, finished_session;
    uint32_t score, art_gain;
    uint16_t held_face, auto_face, replay_buttons;
    uint8_t replay_cursor, replay_down;
    int fought;
    uint64_t pending_at, shown_at, barrier_at, replay_at, finisher_at, roster_at;
    uint64_t picked_at;   // the round's start or its last choice on this game: chain_round_picker's limit for a remote picker
    uint64_t left_at;     // when the remote picker's game was first seen past CHAIN_END this round (chain_round_picker)
    uint64_t behind_at;   // since when this joined game is behind the starter's and stands still (round, choice, phase)
    uint64_t starter_end_at;  // since when the starter's pose shows its Chain Attack at or past CHAIN_END (mp_chain_share)
    uint32_t behind_key;  // this game's round << 16 | choices << 8 | phase then
    uint8_t behind_said;  // the state was logged after 10 s of it
    uint64_t stuck_at;    // since when an aborted Chain Attack has stood in its phase (stuck_phase)
    uint8_t stuck_phase, stuck_said, stuck_aborted;
    uint32_t stuck_key;   // round << 16 | choices << 8 | phase when stuck_at was set
    uint8_t art_busy;     // the native answer of phase 105's poll, before the wait for the picker's outcome (mp_game_chain_score)
    uint8_t finisher_ready;
    uint8_t roster_set;
    char starter[MP_NAME], picker[MP_NAME];
    MpPick made[MP_PICKS];
    uint8_t offers[2][MP_ORDERS];
    uint8_t pair[2];
    uint8_t terminal[offsetof(MpPose, story) - offsetof(MpPose, round)];
} ChainState;

typedef struct {
    uint32_t session, local_damage, other_damage;
    MpChainOutcome outcome, received;
    MpChainOutcome past[MP_CHAIN_PAST];   // this game's last outcomes as picker, by choice (MpPose.chain_past)
    MpChainReactivation reactivation, received_reactivation;
    uint8_t pair_waiting, pair_replay, pair_closed;
    uint32_t hit[MP_FOES], hp[MP_FOES];
    int hit_count;
    uint16_t hp_mask;
    uint8_t wait_result;
    int controller; // 1 local, -1 remote, 0 outside shared playback
    uint8_t received_from; // where received was taken: 1 the picker's latest outcome, 2 its past ones (chain_trace)
    struct { char name[MP_NAME]; uint32_t damage; } peers[MP_PLAYERS];
} ChainResult;

typedef struct {
    int active, seconds, mine;
    char picker[MP_NAME];
} ChainHud;

static CombatState combat = {
    .slot_actor_idx = {-1, -1, -1, -1, -1, -1, -1},
};
static _Thread_local uint64_t sCombatWorld;
static uint8_t sLinkHolder[3]; // initiating half (1/2) for the duration of each Interlink
static uint8_t sLinkSwitchSaid;  // pairs whose skipped control switch was logged during their current Interlink
static uint16_t sMirroredHeat[3]; // last authoritative level plus one
static PlatMutex action_lock = PLAT_MUTEX_INIT;
static uint64_t callback_world;

static void release_links(void) {
    for (int pair = 0; pair < 3; pair++) {
        __atomic_store_n(&sLinkHolder[pair], 0, __ATOMIC_RELEASE);
        __atomic_store_n(&sMirroredHeat[pair], 0, __ATOMIC_RELEASE);
    }
}

// The game thread rebuilds actor handles at frame start. Worker callbacks may use them until its next update.
void mp_combat_actions_open(int open) {
    plat_mutex_lock(&action_lock);
    callback_world = open ? sCombatWorld : 0;
    plat_mutex_unlock(&action_lock);
}
static ChainState ch = {.last = MP_CHARS};
static ChainResult chain_result;
// One line per Chain Attack choice on every game (chain_trace_step): the phases the choice went through, this game's
// part in it, and the outcome it scored with. In run cont171 a member's game stood in round 1's score phase for an
// outcome the picker's pose never carried, and two games went back to the fighter menu after the round's last choice;
// the stall lines (mp_chain_share) could not say which choice numbering, role or outcome each game had used.
static struct {
    uint32_t key, session;      // round << 8 | choice of the line being gathered (0: none), and its Chain Attack
    char path[112];             // the phases, '>'-separated
    uint8_t last_phase, full;
    int8_t ctl_lo, ctl_hi;      // chain_result.controller seen during the choice
    int8_t rated;               // mp_game_chain_rating's answer (-1: not called)
    int8_t checked;             // mp_game_chain_check: -1 not called, else resolved << 1 | ended
    uint8_t scored_from;        // mp_game_chain_score: 0 not past its poll, 1/2 the picker's latest/past outcome, 3 native
    MpChainOutcome scored;      // the outcome a joined game scored this choice with
    char picker[MP_NAME];
} ctr;

static void chain_trace_flush(void) {
    if (!ctr.key) return;
    static const char *from[] = {"not scored", "the picker's latest outcome", "the picker's past outcomes", "its own score"};
    const MpChainOutcome *o = &chain_result.outcome;
    int mine = o->status && ((uint32_t)o->round << 8 | o->pick) == ctr.key;
    rt_log("mp: chain trace: round %u choice %u: phases %s%s; picker %s, role %d..%d; scored with %s (round %u choice %u "
           "status %u TP %u); rating %d; done check %d; outcome sent: %s%u/%u status %u TP %u",
           ctr.key >> 8, ctr.key & 0xff, ctr.path, ctr.full ? ">..." : "", ctr.picker[0] ? ctr.picker : "-", ctr.ctl_lo,
           ctr.ctl_hi, from[ctr.scored_from < 4 ? ctr.scored_from : 0], ctr.scored.round, ctr.scored.pick,
           ctr.scored.status, ctr.scored.tp, ctr.rated, ctr.checked, mine ? "" : "none, last ", o->round, o->pick,
           o->status, o->tp);
    ctr.key = 0;
}

static void chain_trace_step(uint8_t phase) {
    uint32_t key = (uint32_t)ch.round << 8 | ch.picks;
    if (key != ctr.key || ch.session != ctr.session) {
        chain_trace_flush();
        memset(&ctr, 0, sizeof ctr);
        ctr.key = key ? key : 0x10000;      // round 0 (the intro) still gets a line
        ctr.session = ch.session;
        ctr.ctl_lo = ctr.ctl_hi = (int8_t)chain_result.controller;
        ctr.rated = ctr.checked = -1;
    }
    if (chain_result.controller < ctr.ctl_lo) ctr.ctl_lo = (int8_t)chain_result.controller;
    if (chain_result.controller > ctr.ctl_hi) ctr.ctl_hi = (int8_t)chain_result.controller;
    snprintf(ctr.picker, sizeof ctr.picker, "%s", ch.picker);
    if (phase != ctr.last_phase || !ctr.path[0]) {
        size_t n = strlen(ctr.path);
        if (n + 5 < sizeof ctr.path) snprintf(ctr.path + n, sizeof ctr.path - n, "%s%u", n ? ">" : "", phase);
        else ctr.full = 1;
        ctr.last_phase = phase;
    }
}
static _Thread_local const uint32_t *sChainArtReply;
// HUD commands carry the round/pick above a local session ID or a remote grade's TP.
static uint64_t sChainDisplayTp, sChainGradeTp;
static uint16_t sChainShownGrade;
static uint64_t sChainTally, sChainPeerTally; // order TP and Art TP from the same HUD update
static PlatMutex chain_hud_lock = PLAT_MUTEX_INIT;
static ChainHud chain_hud;
static PlatMutex foe_hud_lock = PLAT_MUTEX_INIT;
static MpFoeHud foe_hud[MP_FOES];
static int foe_hud_n;
static uint32_t foe_target_req;
int mp_in_chain_now;
static int in_chain_now(void) { return __atomic_load_n(&mp_in_chain_now, __ATOMIC_RELAXED); }

static int status_read_list(uint64_t st, MpEffect *out, int max, int only_local, uint8_t cat_mask);
static uint16_t quantize_sec(float sec);
static uint64_t react_block(Cpu *c, uint64_t st);
static void send_defeat(uint32_t map, uint32_t type, uint8_t nth, const float home[3]);

int mp_game_foes_hud(MpFoeHud out[MP_FOES]) {
    plat_mutex_lock(&foe_hud_lock);
    int n = mp_game_foes_hud_count();
    if (n) memcpy(out, foe_hud, (size_t)n * sizeof *foe_hud);
    plat_mutex_unlock(&foe_hud_lock);
    return n;
}

int mp_game_foes_hud_count(void) { return __atomic_load_n(&foe_hud_n, __ATOMIC_RELAXED); }

void mp_game_target_request(uint32_t handle) { __atomic_store_n(&foe_target_req, handle, __ATOMIC_RELEASE); }

// Authoritative XC3 engaged-in-player-battle check (BattleActorManager::hasAnyEngagedEnemy, main+0x1f32f8):
// excludes idle field mobs and wild enemy-vs-enemy skirmish mobs (bit 43 = isEngagedWithPlayerParty).
int mp_actor_in_player_battle(uint64_t actor) {
    if (!actor) return 0;
    uint8_t team = 0;
    uint64_t f0 = 0, f1 = 0;
    if (!plat_mem_read(actor + 0x176, &team, 1) || !team) return 0;
    if (!plat_mem_read(actor + 0x185, &f0, 8) || !plat_mem_read(actor + 0x18d, &f1, 8)) return 0;
    if ((f0 & (1ull << 14)) || !(f0 & (1ull << 40)) || !(f0 & 0x10020000ull) || !(f0 & (1ull << 43)) || (f1 & (1ull << 8)))
        return 0;
    return world_rd64(actor + 0x38) != 0;
}

static void hud_effect(MpFoeHud *foe, int icon, uint16_t remaining) {
    foe->effects[foe->effect_count].icon = (uint8_t)icon;
    foe->effects[foe->effect_count++].remaining = remaining;
}

static int is_enemy_holder(uint64_t st) { return world_rd64(st) == MOD_MAIN_BASE + ENEMY_ST_VTABLE; }

// An enemy's enrage bit and the seconds of calm it has left. A character's status holder has neither.
static int enrage_read(uint64_t st, float *calm) {
    uint8_t eb = 0;
    *calm = 0.0f;
    if (!is_enemy_holder(st)) return 0;
    plat_mem_read(st + 0x1c80, &eb, 1);
    plat_mem_read(st + 0x1c1c, calm, 4);
    return (eb & 0x04) != 0;
}

// An enemy's HP (0 when unreadable); its maximum HP, level and elite flag are stored where they can be read.
static uint32_t foe_vitals(Cpu *c, uint64_t g, uint32_t handle, uint32_t *max_hp, uint8_t *level, uint8_t *elite) {
    uint64_t side = mp_side_of(c, g, handle);
    uint32_t hp = 0, lv = 0;
    uint8_t el = 0;
    if (!side) return 0;
    if (plat_mem_read(side + 0xcc, &el, 1)) *elite = el & 1;
    uint64_t fst = rt_call(c, world_rd64(world_rd64(side) + 0x38), 1, side);
    if (!fst) return 0;
    plat_mem_read(fst + HP, &hp, 4);
    plat_mem_read(fst + HP_MAX, max_hp, 4);
    if (plat_mem_read(fst + 0x08, &lv, 4)) *level = (uint8_t)(lv < 255 ? lv : 255);
    return hp;
}

// Gives an enemy this game follows another game for that game's level and maximum HP (the HP itself follows).
static void foe_level_set(Cpu *c, uint64_t g, uint32_t handle, uint8_t level, uint32_t max_hp, MpFoe *f, uint32_t type,
                          uint8_t nth, const char *runner) {
    // Once for each enemy and level: should the level not take, the next frames do not set it again and again.
    static struct { uint32_t handle; uint8_t level; } done[32];
    static unsigned done_n;
    for (unsigned k = 0; k < 32; k++)
        if (done[k].handle == handle && done[k].level == level) return;
    done[done_n++ % 32] = (__typeof__(done[0])){handle, level};
    uint64_t side = mp_side_of(c, g, handle);
    if (!side) return;
    uint8_t was_level = f->level;
    uint32_t was_max = f->max_hp;
    if (level != f->level) rt_call(c, MOD_MAIN_BASE + FN_SET_LEVEL, 2, side, (uint64_t)level);
    uint64_t st = rt_call(c, world_rd64(world_rd64(side) + 0x38), 1, side);
    if (st) memcpy((void *)(uintptr_t)(st + HP_MAX), &max_hp, 4);
    // FN_SET_LEVEL works the stats out again; the HP read now is what the follow below goes on from (it takes the
    // lower of this and the runner's, and writes it when it differs from this).
    uint32_t hp = 0;
    if (st && plat_mem_read(st + HP, &hp, 4)) f->hp = hp;
    f->level = level;
    f->max_hp = max_hp;
    rt_log("mp: enemy %u/%u has level %u and %u HP at most on %s's game, which runs it (this game had level %u and %u): set here",
           type, nth, level, max_hp, runner, was_level, was_max);
}

void mp_foes_hud_tick(Cpu *c, uint64_t g, const uint8_t *state) {
    uint32_t req = __atomic_exchange_n(&foe_target_req, 0, __ATOMIC_ACQ_REL);
    int battle = world_loaded(state) && mp_in_battle_now(g) && !mp_in_chain() && !world_staged(g, state);
    if (!battle) {
        __atomic_store_n(&foe_hud_n, 0, __ATOMIC_RELAXED);
        return;
    }
    if (req && mp_alive(c, g, req) && mp_battle_actor(c, req))
        rt_call(c, MOD_MAIN_BASE + FN_TARGET_SET, 2, g + 0x208, (uint64_t)req);

    uint32_t cur_tgt = 0;
    uint32_t lead_h = mp_leader_handle(g);
    if (lead_h) {
        uint64_t pside = mp_side_of(c, g, lead_h);
        if (pside) plat_mem_read(pside + 0x10, &cur_tgt, 4);
        if (!cur_tgt) {
            uint64_t pa = mp_battle_actor(c, lead_h);
            if (pa) plat_mem_read(pa + TARGET, &cur_tgt, 4);
        }
    }

    Enemy e[ENEMY_MAX];
    int en = mp_enemies(g, e, ENEMY_MAX);
    uint64_t data = mp_game_system(g, SYS_DATA);
    MpFoeHud raw[MP_FOES];
    int rn = 0;
    for (int i = 0; i < en && rn < MP_FOES; i++) {
        uint64_t actor = mp_battle_actor(c, e[i].handle);
        if (!mp_actor_in_player_battle(actor)) continue;
        uint32_t max_hp = 0;
        uint8_t level = 0, elite = 0;
        uint32_t hp = foe_vitals(c, g, e[i].handle, &max_hp, &level, &elite);
        if (!hp) continue;
        MpFoeHud *h = &raw[rn++];
        memset(h, 0, sizeof *h);
        h->handle = e[i].handle;
        h->hp = hp;
        h->max_hp = max_hp > hp ? max_hp : hp;
        h->level = level;
        h->elite = elite;
        h->is_target = (uint8_t)(e[i].handle == cur_tgt);
        uint8_t r_full = 0, r_combo = 0;
        plat_mem_read(actor + 0x1e5, &r_full, 1);
        uint64_t st = world_rd64(actor + 0x38);
        if (st) {
            static const uint8_t reaction_icons[] = {STATUS_KNOCKBACK, STATUS_BLOWDOWN, STATUS_BREAK, STATUS_TOPPLE, STATUS_LAUNCH, STATUS_SMASH, STATUS_DAZE, STATUS_BURST};
            uint64_t rb = react_block(c, st);
            plat_mem_read(rb, &r_combo, 1);
            int combo = r_combo >= 1 && r_combo <= 6;
            int reaction = combo ? r_combo + 2 : r_full;
            if (reaction >= 1 && reaction <= 8) {
                float remaining = -1.0f;
                if (combo) plat_mem_read(rb + 0x0c, &remaining, sizeof remaining);
                hud_effect(h, reaction_icons[reaction - 1], remaining > 0.0f ? quantize_sec(remaining / 30.0f) : UINT16_MAX);
            }
            float calm;
            h->enraged = (uint8_t)(enrage_read(st, &calm) && !(calm > 0.0f));
            if (h->enraged) hud_effect(h, STATUS_ENRAGE, UINT16_MAX);
            else if (calm > 0.0f) hud_effect(h, STATUS_CALM, quantize_sec(calm));
            MpEffect effects[ST_SLOT_MAX];
            int count = status_read_list(st, effects, ST_SLOT_MAX, 0, 0);
            for (int index = 0; index < count; index++) {
                int icon = mp_buff_icon(data, effects[index].row);
                hud_effect(h, icon >= 0 && icon < STATUS_BREAK ? icon : STATUS_UNKNOWN, effects[index].rem_q);
            }
        }
        mp_foe_name(g, e[i].type, h->name);
    }

    // Compact surviving rows in their previous order, then append newly engaged enemies.
    plat_mutex_lock(&foe_hud_lock);
    int previous = mp_game_foes_hud_count(), count = 0;
    for (int index = 0; index < previous; index++) {
        for (int jndex = 0; jndex < rn; jndex++) {
            if (raw[jndex].handle == foe_hud[index].handle) {
                foe_hud[count++] = raw[jndex];
                raw[jndex].handle = 0;
                break;
            }
        }
    }
    for (int index = 0; index < rn; index++) {
        if (raw[index].handle) foe_hud[count++] = raw[index];
    }
    __atomic_store_n(&foe_hud_n, count, __ATOMIC_RELAXED);
    plat_mutex_unlock(&foe_hud_lock);
}

static void chain_hud_set(int active, int seconds, int mine, const char *picker) {
    plat_mutex_lock(&chain_hud_lock);
    chain_hud.active = active;
    chain_hud.seconds = seconds;
    chain_hud.mine = mine;
    snprintf(chain_hud.picker, sizeof chain_hud.picker, "%s", picker ? picker : "");
    plat_mutex_unlock(&chain_hud_lock);
}

int mp_game_chain_hud(int *seconds_out, int *my_turn_out, char picker[MP_NAME]) {
    plat_mutex_lock(&chain_hud_lock);
    int active = chain_hud.active;
    if (seconds_out) *seconds_out = chain_hud.seconds;
    if (my_turn_out) *my_turn_out = chain_hud.mine;
    if (picker) memcpy(picker, chain_hud.picker, MP_NAME);
    plat_mutex_unlock(&chain_hud_lock);
    return active;
}

void mp_combat_clear_transient(void) {
    sCombatWorld = 0;
    chain_result.hp_mask = 0;
    if (!ch.session || ch.aborted) {
        chain_result.controller = 0;
        __atomic_store_n(&sChainDisplayTp, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&mp_in_chain_now, 0, __ATOMIC_RELAXED);
    }
    memset(combat.led, 0, sizeof combat.led);
    chain_hud_set(0, 0, 0, "");
}

static void mute_collision(Cpu *c, uint64_t g, int slot, uint32_t body) {
    uint32_t old = combat.muted_body[slot];
    if (old && old != body) {
        uint64_t physics = mp_component(c, mp_entity(c, g, old), PHYS_TYPE);
        if (physics) rt_call(c, world_rd64(world_rd64(physics) + 0x18), 2, physics, (uint64_t)1);
        combat.muted_body[slot] = 0;
    }
    if (body) {
        uint64_t physics = mp_component(c, mp_entity(c, g, body), PHYS_TYPE);
        uint8_t enabled = 0;
        if (physics && plat_mem_read(physics + 0x30, &enabled, 1) && (enabled & 1)) {
            rt_call(c, world_rd64(world_rd64(physics) + 0x18), 2, physics, (uint64_t)0);
            combat.muted_body[slot] = body;
        }
    }
}

static void release_mate(Cpu *c, uint64_t g, int slot) {
    mute_collision(c, g, slot, 0);
    mp_anim_release(c, g, combat.mate_body[slot], &combat.mate_animation[slot]);
}

static void forget_mate(Cpu *c, uint64_t g, int slot) {
    if (combat.mate_of[slot]) release_mate(c, g, slot);
    combat.mate_animation[slot] = (MpAnimation){.drawn = -1};
    memset(&combat.remote_act[slot], 0, sizeof combat.remote_act[slot]);
    memset(&combat.mate_snap[slot], 0, sizeof combat.mate_snap[slot]);
}

// Ends a slot's hand-over at once: the body is the AI's again, where it stands and at full opacity. For a story scene,
// a pause or the end of the session, which use the party's bodies themselves and must not find one half faded.
static void show_end(Cpu *c, uint64_t g, int slot) {
    uint32_t body = combat.show_body[slot];
    if (body && mp_alive(c, g, body)) mp_entity_fade(c, mp_entity(c, g, body), 1);
    combat.show[slot] = (MpShow){0};
    combat.show_body[slot] = 0;
    combat.blend_pending[slot] = 0;
    combat.blend_ns[slot] = 0;
    combat.wait_ns[slot] = 0;
}

void mp_mates_release(Cpu *c, uint64_t g) {
    combat.fighting_mates = 0;
    combat.mates_up = 0;
    for (int slot = 0; slot < MP_CHARS; slot++) {
        if (combat.mate_of[slot]) {
            release_mate(c, g, slot);
            combat.mate_of[slot] = 0;
        }
        combat.led[slot].comp = 0;
        show_end(c, g, slot);
        // No pose gives this character's health while nothing is shown (a scene, a suspended battle): the HP floor
        // is the game's own again (mp_mate_vitals_set).
        if (combat.hp_held[slot]) mp_mate_vitals_release(c, g, combat.hp_held[slot], &combat.hp_hold[slot]);
        combat.hp_held[slot] = 0;
    }
}

int mp_mate_follows(int slot) { return slot >= 0 && slot < MP_CHARS && mp_show_follows(&combat.show[slot]); }

// ---- one mover a body. Every code path that places a body names its mover first; a second mover in the same frame
// is refused and logged once a slot, so a run's log proves that no character is pulled between two places.
static MpClaims body_claims;
static uint8_t claim_logged;

void mp_body_claims_reset(void) { body_claims.n = 0; }

static int slot_of_handle(uint32_t h);

int mp_body_claim(uint32_t body, const char *who) {
    const char *other = mp_claim(&body_claims, body, who);
    if (!other) return 1;
    int slot = slot_of_handle(body);
    unsigned bit = 1u << (slot < 0 ? 7 : slot);
    if (!(claim_logged & bit)) {
        claim_logged |= (uint8_t)bit;
        rt_log("mp: character slot %d driven by %s and %s", slot, other, who);
    }
    return 0;
}

// Where this player has just walked, newest first and 1.5 m apart: ground a character can stand on. A body that comes
// back to this game's party from far away (show_return) is put on it, behind the player.
static struct { uint32_t map; int n; float at[8][3]; } trail;

static void trail_step(const MpPose *me) {
    if (trail.map != me->map || (trail.n && mp_dist2(trail.at[0], me->pos) > 30.0f * 30.0f)) trail.n = 0;
    trail.map = me->map;
    if (trail.n && mp_dist2(trail.at[0], me->pos) < 1.5f * 1.5f) return;
    memmove(trail.at + 1, trail.at, sizeof trail.at - sizeof trail.at[0]);
    memcpy(trail.at[0], me->pos, sizeof trail.at[0]);
    if (trail.n < 8) trail.n++;
}

// Puts the body of a slot back with this game's party, for its AI to take: on the trail behind the player, each slot
// on a point of its own. The AI then walks it to its place in the formation.
static void show_return(Cpu *c, uint64_t g, int slot, uint32_t body, const MpPose *me, float alpha) {
    const float *spot = trail.n > 1 ? trail.at[1 + slot % (trail.n - 1)] : me->pos;
    mp_entity_place(c, g, body, spot, me->yaw, alpha, 1);
}

// An enemy AI's footstep part (vtable main+0x1b06918, object pointer +0x10). Its contact callback (main+0xb63f90,
// reached through main+0xb650cc) appends a 32-byte step {rumble row 9, place} to the vector at +0x48..+0x50 at every
// foot contact; its update (main+0xb63004), which the AI's update (main+0xb2d868) runs on the parts listed at AI
// +0x2b0 (count +0x2f0, at most 8), asks the rumble queue (main+0xd6fd04) once for each step within its reach of the
// controlled character and empties the vector. That queue holds 32 requests (+0x50..+0x150, the count at +0x150) and
// the world's update drains it once a frame (main+0xd6f944), without a bound check on the way in.
#define FOOTSTEP_VTABLE 0x1b06928ull
#define AI_PARTS 0x2b0
#define AI_PARTS_N 0x2f0

// Drops the steps an AI's footstep parts hold. A muted AI is not updated (the entity's update main+0x42528 skips a
// part whose +0x30 bit 0 is clear), but the animation this runtime plays on the enemy still sets its feet down, so the
// steps pile up for as long as it stays muted; the first update after the unmute flushed them all into the 32-entry
// queue at once. Run cont403: Dee's game, which only watches, held enemy 747 of Ann's battle muted 15 m from its
// player, unmuted it when it joined the battle, and the 33rd request overwrote the queue's count, so the next one was
// written far past the queue (access violation in main+0xd6fd04).
static void drop_footsteps(uint64_t ai) {
    uint64_t n = world_rd64(ai + AI_PARTS_N);
    for (uint64_t index = 0; index < n && index < 8; index++) {
        uint64_t part = world_rd64(ai + AI_PARTS + index * 8);
        uint64_t begin = part && world_rd64(part) == MOD_MAIN_BASE + FOOTSTEP_VTABLE ? world_rd64(part + 0x48) : 0;
        if (begin) memcpy((void *)(uintptr_t)(part + 0x50), &begin, sizeof begin);
    }
}

static void mute_enemy_ai(Cpu *c, uint64_t g, Enemy *enemy, int mute) {
    if (!mute && !enemy->ai_muted) return;
    uint64_t ai = mp_entity_part(mp_entity(c, g, enemy->handle), ENEMY_AI_VTABLE);
    uint8_t flags = 0;
    // While muted and once more before the unmute, so the AI wakes with no steps from its muted time.
    if (ai) drop_footsteps(ai);
    if (ai && plat_mem_read(ai + 0x30, &flags, 1) && (flags & 1) == mute) {
        rt_call(c, world_rd64(world_rd64(ai) + 0x18), 2, ai, (uint64_t)!mute);
        enemy->ai_muted = (uint8_t)mute;
    }
    if (!mute) enemy->ai_muted = 0;
}

void mp_combat_suspend(Cpu *c, uint64_t g) {
    sCombatWorld = 0;
    // Native cutscenes can retain the same Interlink and its initiating player.
    for (int pair = 0; pair < 3; pair++) __atomic_store_n(&sMirroredHeat[pair], 0, __ATOMIC_RELEASE);
    combat.in_party_multi = 0;
    __atomic_store_n(&combat.watch_n, 0, __ATOMIC_RELEASE);
    mp_mates_release(c, g);
    for (uint32_t index = 0; index < combat.held_n; index++) {
        uint32_t handle = combat.held_foes[index].handle;
        mp_entity_fade(c, mp_entity(c, g, handle), 1);
        mute_enemy_ai(c, g, &combat.held_foes[index], 0);
    }
    for (int index = 0; index < MP_FOES * 2; index++) {
        FoeSmooth* foe = &combat.foe_sm[index];
        if (foe->handle) {
            mp_anim_release(c, g, foe->handle, &foe->animation);
            *foe = (FoeSmooth){0};
        }
    }
    combat.held_n = 0;
    combat.last_n = 0;
    mp_foes_clear();
}

void mp_combat_reset(Cpu *c, uint64_t g) {
    if (c && g) {
        mp_combat_suspend(c, g);
        for (int i = 0; i < combat.spawned_n; i++)
            if (mp_alive(c, g, combat.spawned[i].handle))
                rt_call(c, MOD_MAIN_BASE + FN_REMOVE, 2, g + 0x208, (uint64_t)combat.spawned[i].handle);
    }
    release_links();
    memset(&combat, 0, sizeof combat);
    for (int s = 0; s < MP_CHARS; s++) combat.slot_actor_idx[s] = -1;

    memset(&ch, 0, sizeof ch);
    ch.last = MP_CHARS;
    chain_result = (ChainResult){0};
    mp_combat_clear_transient();
}

int mp_mate_is_remote(int slot) { return slot >= 0 && slot < MP_CHARS && combat.mate_of[slot]; }

static int remote_fighter(int slot) {
    return slot >= 0 && slot < MP_CHARS && (combat.fighting_mates & (1u << slot));
}

// ---- party handle authority, hit filtering, and status/reaction helpers

static int slot_of_handle(uint32_t h) {
    if (!h) return -1;
    for (int s = 0; s < MP_CHARS; s++)
        if (h == combat.slot_h[s][1]) return s;
    for (int s = 0; s < MP_CHARS; s++)
        if (h == combat.slot_h[s][0]) return s;
    // Catch a newly spawned Ouroboros body before the next handle refresh.
    uint64_t links = __atomic_load_n(&mp_mode_fr, __ATOMIC_ACQUIRE) ? 0 : world_rd64(world_rd64(MOD_MAIN_BASE + LINKS));
    if (links) {
        for (int p = 0; p < 3; p++) {
            uint64_t at = links + (uint64_t)p * LINK;
            uint32_t bh = 0;
            if (plat_mem_read(at + LINK_BODY, &bh, 4) && bh == h) {
                int owner = mp_fused(p, &at);
                if (owner >= 0) return owner;
            }
        }
    }
    for (int s = 0; s < MP_CHARS; s++)
        if (h == combat.slot_h[s][2]) return s;
    return -1;
}

static uint8_t slot_of_actor_idx(int idx) {
    if (idx < 0 || idx > 0xbd) return 0xff;
    for (int s = 0; s < MP_CHARS; s++)
        if (combat.slot_actor_idx[s] == idx) return (uint8_t)s;
    return 0xff;
}

// Event sequence numbers skip 0, which a receiver reads as no event.
static void bump_seq(uint8_t *seq) { if (!++*seq) *seq = 1; }

// A game function takes its first float argument in v0.
static void float_arg(Cpu *c, float value) { c->v[0] = 0; memcpy(&c->v[0], &value, 4); }

static FoeHit *foe_hit_find(uint32_t handle) {
    if (!handle) return NULL;
    for (int i = 0; i < combat.foe_hit_n; i++)
        if (combat.foe_hit[i].handle == handle) return &combat.foe_hit[i];
    return NULL;
}

void mp_follower_damage(Cpu *c) {
    int32_t delta = (int32_t)c->x[1];
    if (!mp_on || delta >= 0 || in_chain_now()) return;
    // main+0x1d69cc keeps the verified HitResult at sp+0x40. Its +0x10 is HP before this hit.
    uint64_t result = *(uint64_t *)(uintptr_t)(c->sp + 0x40);
    uint32_t hp = *(uint32_t *)(uintptr_t)(result + 0x10);
    if (!hp || hp > 0u - (uint32_t)delta) return;
    plat_mutex_lock(&action_lock);
    if ((callback_world || sCombatWorld) && combat.in_party_multi) {
        FoeHit *foe = foe_hit_find(*(uint32_t *)(uintptr_t)(c->x[2] + 0xd0));
        if (foe && !foe->runs) c->x[1] = 1u - hp;
    }
    plat_mutex_unlock(&action_lock);
}

static FoeHit *foe_hit_get(uint32_t handle) {
    FoeHit *fh = foe_hit_find(handle);
    if (fh) return fh;
    if (combat.foe_hit_n >= MP_FOES * 2) return NULL;
    fh = &combat.foe_hit[combat.foe_hit_n++];
    memset(fh, 0, sizeof *fh);
    fh->handle = handle;
    fh->runs = 1;
    fh->react_applier = 0xff;
    return fh;
}

// Keep hits mapped to the same slot across interlink transitions.
void mp_party_handles_refresh(Cpu *c, uint64_t g, const MpView *v) {
    sCombatWorld = 0;
    uint64_t now_ns = plat_now_ns();
    int me_idx = mp_me_in(&v->party);
    combat.in_party_multi = (uint8_t)(me_idx >= 0 && v->party.n > 1);
    for (int s = 0; s < MP_CHARS; s++) {
        uint32_t h = mp_member_of(g, s);
        uint32_t body = h ? mp_body_of(g, s) : 0;
        uint32_t prev_body = combat.slot_h[s][1];
        if (prev_body && prev_body != body && prev_body != h) {
            combat.slot_h[s][2] = prev_body;
            combat.slot_old_until[s] = now_ns + 10 * SEC_NS;
        } else if (combat.slot_h[s][2] && now_ns >= combat.slot_old_until[s]) {
            combat.slot_h[s][2] = 0;
        }
        combat.slot_h[s][0] = h;
        combat.slot_h[s][1] = body;
        int16_t aidx = -1;
        uint64_t actor = body ? mp_battle_actor(c, body) : 0;
        if (actor && plat_mem_read(actor + ACTOR_IDX, &aidx, 2) && aidx >= 0 && aidx <= 0xbd)
            combat.slot_actor_idx[s] = aidx;
        else
            combat.slot_actor_idx[s] = -1;
    }
}

// push_hook (world.c): a zero push for a character that another member holds, so the local AI cannot move it off the
// pose its holder sends. NULL keeps the game's own push.
const float *mp_game_lead(uint64_t body) {
    static const float stopped[3];
    if (!mp_on || !body || in_chain_now()) return NULL;
    for (int s = 0; s < MP_CHARS; s++)
        if (combat.led[s].comp == body) return stopped;
    return NULL;
}

// ---- the figures of players shown as actors of their own (mp_game.c, avatar_place): a place, a pose and a clip,
// nothing else. The game gives a figure no battle actor (its battler is of the base class), so no hit, heal, buff or
// healing field should ever name one; should the game still do so, filter_hit and mp_game_field_hit drop it here, on
// any game, in a party or not, and say so once per player and kind.
enum { FIGURE_HIT, FIGURE_HEAL, FIGURE_SUPPORT, FIGURE_FIELD, FIGURE_KINDS };
static const char *const figure_kinds[FIGURE_KINDS] = {"a hit", "a heal", "a revival, buff or cleanse", "a healing field's tick"};
static struct { uint32_t handle; char name[MP_NAME]; } figures[MP_SEEN];
static uint32_t figures_n;
static struct { char name[MP_NAME]; uint8_t said; } figure_said[MP_SEEN];

// The game thread publishes the figures each tick; the battle's worker threads read them (figure_of).
void mp_figures_set(const uint32_t *handles, const char (*names)[MP_NAME], int n) {
    if (n > MP_SEEN) n = MP_SEEN;
    for (int i = 0; i < n; i++) {
        snprintf(figures[i].name, MP_NAME, "%s", names[i]);
        __atomic_store_n(&figures[i].handle, handles[i], __ATOMIC_RELEASE);
    }
    __atomic_store_n(&figures_n, (uint32_t)n, __ATOMIC_RELEASE);
}

static const char *figure_of(uint32_t handle) {
    uint32_t n = __atomic_load_n(&figures_n, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; handle && i < n; i++)
        if (__atomic_load_n(&figures[i].handle, __ATOMIC_ACQUIRE) == handle) return figures[i].name;
    return NULL;
}

static void figure_dropped(const char *who, int kind, int takes) {
    int at = -1;
    for (int i = 0; i < MP_SEEN && at < 0; i++)
        if (figure_said[i].name[0] && mp_name_eq(figure_said[i].name, who)) at = i;
    for (int i = 0; i < MP_SEEN && at < 0; i++)
        if (!figure_said[i].name[0]) snprintf(figure_said[at = i].name, MP_NAME, "%s", who);
    uint8_t bit = (uint8_t)(1u << kind);
    if (at < 0 || (__atomic_fetch_or(&figure_said[at].said, bit, __ATOMIC_RELAXED) & bit)) return;
    rt_log("mp: %s's figure %s %s here: dropped (a figure is an actor of its own and takes no part in this game's battles)",
           who, takes ? "would take" : "would give", figure_kinds[kind]);
}

// hit_hook (world.c, main+0x209064): enforces single-owner combat authority across party members, enemies, DoTs, Smash,
// and enemy self-damage so every character, DoT, and reaction applies once regardless of party size.
static int filter_hit(uint64_t target_actor, uint64_t hit) {
    uint32_t by = *(uint32_t *)(uintptr_t)(hit + 0x20);
    uint32_t tgt = *(uint32_t *)(uintptr_t)(hit + 0x24);
    if (!tgt && target_actor) tgt = *(uint32_t *)(uintptr_t)(target_actor + 0xd0);

    uint64_t hf = 0;
    memcpy(&hf, (const void *)(uintptr_t)(hit + 0x5a), 7);
    const char *figure_by = figure_of(by), *figure_tgt = figure_of(tgt);
    if (figure_by || figure_tgt) {
        int kind = (hf & HF_HEAL) ? FIGURE_HEAL : (hf & (HF_REVIVE | HF_DISPEL)) ? FIGURE_SUPPORT : FIGURE_HIT;
        figure_dropped(figure_tgt ? figure_tgt : figure_by, kind, figure_tgt != NULL);
        return 1;
    }

    uint32_t wn = __atomic_load_n(&combat.watch_n, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < wn; i++)
        if ((target_actor && target_actor == combat.watch_actor[i]) || (by && by == combat.watch_handle[i])) return 1;

    if (in_chain_now() || !combat.in_party_multi) return 0;
    int by_slot = by ? slot_of_handle(by) : -1;
    int tgt_slot = tgt ? slot_of_handle(tgt) : -1;
    int by_remote = remote_fighter(by_slot);
    int by_local = by_slot >= 0 && !by_remote;

    if (tgt_slot >= 0) {
        if (remote_fighter(tgt_slot)) {
            if (by_local && ((hf & (HF_HEAL | HF_REVIVE | HF_DISPEL)) || !(hf & HF_OFFENSIVE))) return 0;
            if (!by && (hf & HF_REVIVE)) return 0;
            return 1;
        }
        return by_remote ? 1 : 0;
    }

    // Target is an enemy.
    FoeHit *fh = foe_hit_find(tgt);
    if (fh && !fh->runs) {
        // Non-owner enemy: DoTs tick only on owner; remote mates, enemy self-damage/fall/heal and orphaned by==0 drop.
        // The Hero fights on every game (each game's own AI): its hits count on the game that runs the enemy alone.
        if (by_remote || (hf & HF_DOT) || !by || by == tgt || (by_slot == 6 && combat.hero_ai)) return 1;
        if ((hf & HF_SMASH) && !by_local) return 1;
        return 0;
    }
    // Local-owned enemy: allow DoT ticks (1x authoritative on owner, even when inflicted by a remote ally),
    // but drop all other hits from remote-held party members and any orphaned remote Smash.
    if (hf & HF_DOT) return 0;
    if (by_remote) return 1;
    if (!by && (hf & HF_SMASH) && fh && fh->remote_smash) return 1;
    return 0;
}

int mp_game_hit(uint64_t target_actor, uint64_t hit) {
    if (!mp_on || !hit) return 0;
    plat_mutex_lock(&action_lock);
    int drop = (callback_world || sCombatWorld) && filter_hit(target_actor, hit);
    plat_mutex_unlock(&action_lock);
    return drop;
}

static int status_has_row(uint64_t st, int row);

static void copy_reaction(MpFoe *foe, const FoeHit *hit) {
    foe->react_seq = hit->react_seq;
    foe->react_ev = hit->react_ev;
    foe->react_kb = hit->react_kb;
    foe->react_applier = hit->react_applier;
}

static void publish_foe_hit(Cpu *c, uint64_t actor, uint32_t handle, const FoeHit *pending, int lethal) {
    int index = 0;
    while (index < combat.last_n && combat.last[index].handle != handle) index++;
    if (index == combat.last_n && (!lethal || !pending || !pending->runs)) return;
    // Read the same stats as the native hit calculation (main+0x1d9530).
    uint64_t status = world_rd64(actor + 0x38);
    uint64_t get_stats = status ? world_rd64(world_rd64(status) + 0x70) : 0;
    uint64_t stats = get_stats ? rt_call(c, get_stats, 1, status) : 0;
    uint32_t hp;
    if (!stats || !plat_mem_read(stats + HP, &hp, sizeof hp)) return;
    if (index == combat.last_n) {
        // A single hit can finish the fight before the first battle snapshot.
        uint64_t world = sCombatWorld ? sCombatWorld : callback_world;
        if (hp || !world) return;
        Enemy enemies[ENEMY_MAX];
        int count = mp_enemies(world, enemies, ENEMY_MAX);
        for (int k = 0; k < count; k++) {
            if (enemies[k].handle == handle) {
                send_defeat(combat.map, enemies[k].type, enemies[k].nth, enemies[k].home);
                break;
            }
        }
        return;
    }
    Copy *copy = &combat.last[index];
    if (copy->ran && copy->hp && !hp) {
        send_defeat(combat.map, copy->type, copy->nth, copy->home);
        copy->hp = 0;
    }
    MpFoe hit = {.type = copy->type, .nth = copy->nth, .runs = (uint8_t)copy->ran, .hp = hp};
    if (!copy->ran) {
        hit.dealt = copy->dealt + (pending ? pending->direct_dealt : 0);
        hit.shield_dealt = copy->shield_dealt + (pending ? pending->shield_dealt : 0);
    }
    if (pending && pending->react_seq) {
        copy_reaction(&hit, pending);
        uint64_t block = react_block(c, status);
        if (*(uint8_t *)(uintptr_t)block + 2 == pending->react_ev) {
            hit.react = pending->react_ev;
            hit.react_rem_q = quantize_sec(*(float *)(uintptr_t)(block + 0xc));
            hit.react_max_q = quantize_sec(*(float *)(uintptr_t)(block + 0x10));
        }
    }
    memcpy(hit.home, copy->home, sizeof hit.home);
    mp_client_foe_hit(combat.map, index, &hit);
}

static uint8_t chain_fwd_mask;   // party slots whose holders' games do not play this Chain Attack's round

// hit_hook post-callback: records exact post-mitigation HP/shield damage, heals, revives, cleanses, and reactions.
static void capture_hit(Cpu *c, uint64_t target_actor, uint64_t hit, uint64_t result) {
    if (!mp_on || !hit || !result || !combat.in_party_multi) return;
    if (in_chain_now()) {
        // A Chain Attack's orders and Arts play on each game that plays the round, and each such game heals its own
        // characters there: nothing is sent. A member's game that does not play it (it waits in an intro phase, or
        // left the chain) heals nothing, and its HP, written onto every game's copy, takes back the heal the picker's
        // game made. Run cont380: at phase 153 Ann's game healed all six fighters to full (source none), Bea's game
        // stood in phase 150 for the whole Chain Attack, and Bea's Taion stayed at 2450/3322 on every game through three
        // Chain Attacks. So the game of this round's picker sends its heals and revives of the characters whose
        // holders do not play the round (chain_fwd_mask, set in mp_chain_share) as it does outside a chain.
        uint64_t hf = 0;
        memcpy(&hf, (const void *)(uintptr_t)(hit + 0x5a), 7);
        uint32_t tgt = *(uint32_t *)(uintptr_t)(hit + 0x24), by = *(uint32_t *)(uintptr_t)(hit + 0x20);
        if (!tgt && target_actor) tgt = *(uint32_t *)(uintptr_t)(target_actor + 0xd0);
        int tgt_slot = tgt ? slot_of_handle(tgt) : -1;
        if (tgt_slot < 0 || !(hf & (HF_HEAL | HF_REVIVE))) return;
        uint32_t delta = *(uint32_t *)(uintptr_t)(result + 0x00);
        int send = chain_result.controller > 0 && remote_fighter(tgt_slot) &&
                   (__atomic_load_n(&chain_fwd_mask, __ATOMIC_RELAXED) & (1u << tgt_slot)) && ((hf & HF_REVIVE) || delta);
        if (send) {
            if (hf & HF_REVIVE) {
                bump_seq(&combat.revive_seq[tgt_slot]);
                combat.revive_hp[tgt_slot] = delta > 0 ? delta : 1;
                combat.revive_buff[tgt_slot] = 0;
            } else {
                combat.healed[tgt_slot] += delta;
            }
            mp_client_support(combat.map, mp_support_read);
        }
        static uint64_t said_ns;
        static int said_n;
        uint64_t now = plat_now_ns();
        if (mp_elapsed_ns(now, said_ns) > 20 * SEC_NS) said_n = 0;
        if (said_n < 24) {
            said_n++, said_ns = now;
            uint8_t *state = (uint8_t *)(uintptr_t)world_rd64(world_rd64(MOD_MAIN_BASE + CHAIN));
            rt_log("mp: chain: %s of %u on s%d (%s) by s%d, phase %u, HP before %u", (hf & HF_REVIVE) ? "revive" : "heal",
                   delta, tgt_slot, !remote_fighter(tgt_slot) ? "held here" : send ? "sent to its holder, whose game does not play the round"
                   : "another game holds it", by ? slot_of_handle(by) : -1, state ? state[CHAIN_PHASE] : 0,
                   *(uint32_t *)(uintptr_t)(result + 0x10));
        }
        return;
    }
    uint32_t by = *(uint32_t *)(uintptr_t)(hit + 0x20);
    uint32_t tgt = *(uint32_t *)(uintptr_t)(hit + 0x24);
    if (!tgt && target_actor) tgt = *(uint32_t *)(uintptr_t)(target_actor + 0xd0);
    if (!tgt) return;

    uint64_t hf = 0;
    memcpy(&hf, (const void *)(uintptr_t)(hit + 0x5a), 7);
    uint32_t delta = *(uint32_t *)(uintptr_t)(result + 0x00);
    uint32_t sh_abs = *(uint32_t *)(uintptr_t)(result + 0x04);
    uint8_t r_id = *(uint8_t *)(uintptr_t)(result + 0x14);
    uint8_t r_res = *(uint8_t *)(uintptr_t)(result + 0x15);

    int by_slot = by ? slot_of_handle(by) : -1;
    int tgt_slot = slot_of_handle(tgt);
    int by_local = by_slot >= 0 && !remote_fighter(by_slot);

    if (tgt_slot >= 0) {
        if (!remote_fighter(tgt_slot)) return;
        int revive = (hf & HF_REVIVE) && (by_local || !by);
        int heal = (hf & HF_HEAL) && by_local && delta;
        int cleanse = (hf & HF_DISPEL) && by_local;
        if (!revive && !heal && !cleanse) return;
        if (revive) {
            bump_seq(&combat.revive_seq[tgt_slot]);
            combat.revive_hp[tgt_slot] = delta > 0 ? delta : 1;
            uint64_t tst = target_actor ? world_rd64(target_actor + 0x38) : 0;
            // Prayer Necklace (Eff 241) grants Armor Veil (row 4) via FN_REVIVE w2; carry it to target's holder.
            combat.revive_buff[tgt_slot] = (tst && status_has_row(tst, 4)) ? 4 : 0;
        } else if (heal) {
            combat.healed[tgt_slot] += delta;
        }
        if (cleanse) bump_seq(&combat.cleanse_seq[tgt_slot]);
        mp_client_support(combat.map, mp_support_read);
        return;
    }

    if (!by_local) {
        if (delta || sh_abs) publish_foe_hit(c, target_actor, tgt, foe_hit_find(tgt), 0);
        return;
    }
    FoeHit *fh = foe_hit_get(tgt);
    if (!fh) return;
    if (!(hf & (HF_HEAL | HF_DOT))) {
        if (delta > 0) {
            fh->direct_dealt += delta;
            if (fh->was_sleeping) {
                // Only wake owner if Sleep (row 26) actually ended here (preserves Divining / Four Sea Hairgrips Eff 185/186).
                uint64_t tst = target_actor ? world_rd64(target_actor + 0x38) : 0;
                if (!tst || !status_has_row(tst, 26)) {
                    bump_seq(&fh->wake_seq);
                    fh->was_sleeping = 0;
                }
            }
        }
        if (sh_abs > 0) fh->shield_dealt += sh_abs;
    }
    if (hf & HF_DISPEL) bump_seq(&fh->dispel_seq);
    int reaction = r_id >= 1 && r_id <= 8 && !r_res;
    if (reaction) {
        bump_seq(&fh->react_seq);
        fh->react_ev = r_id;
        fh->react_kb = *(uint8_t *)(uintptr_t)(hit + 0x4a);
        fh->react_applier = (uint8_t)by_slot;
        fh->react_at_ns = plat_now_ns();
        if (r_id == 6) fh->remote_smash = 0;
    }
    if (delta || sh_abs || reaction) {
        uint32_t hp_before = *(uint32_t *)(uintptr_t)(result + 0x10);
        publish_foe_hit(c, target_actor, tgt, fh, !(hf & HF_HEAL) && hp_before && delta >= hp_before);
    }
}

void mp_game_hit_after(Cpu *c, uint64_t actor, uint64_t hit, uint64_t result) {
    if (!mp_on) return;
    plat_mutex_lock(&action_lock);
    if (sCombatWorld || callback_world) capture_hit(c, actor, hit, result);
    plat_mutex_unlock(&action_lock);
}

// Replaces the field manager's call of the hit request (main+0x2095f8; patches-upd.txt, main+0x227630) in the update
// it runs for every battle actor (main+0x22733c, from the actor's update main+0x1b9d44). That update sets one bit per
// kind of field the actor stands in (actor +0x6d8; bit 13 is the Healing Ring's) and, on a field's tick, requests a
// hit on the actor: for kinds 13 and 20 a heal (request +0x2d bit 0, the hit's heal flag) with the field's caster
// (request +0) as its source, the actor (request +8) as its target and the amount the field carries (request +0x1c,
// which main+0x2095f8 scales by the caster's and the target's healing bonuses). A field is laid by its caster's Art,
// so the game of the member who plays the caster always has it; another game has it only when the Art replayed there
// (inject_action), and in one test run a member's game had no Healing Ring at all while the other three ticked it.
// So the caster's game is the one that decides (mp_field_heal, mp.h): for a character another member plays it adds
// the field's amount to the heals it sends that member (combat.healed, mp_support_read; mp_heals_take applies it
// there) and does not run the hit on its copy, whose health is the holder's anyway. Every other game drops the
// ticks of its own copy of the field. Before this the hit ran on the caster's copy and was to be counted after it
// (capture_hit), and lesson 13 ("Fully recover your HP") never ended in a party whose Eunie another member played:
// no heal reached Noah's holder.
void mp_game_field_hit(Cpu *c) {
    uint64_t manager = c->x[0], request = c->x[1], source = 0, target = 0;
    uint8_t flags = 0;
    uint32_t amount = 0;
    int rule = MP_FIELD_KEEP, slot = -1, sent = 0;
    if (mp_on && request && plat_mem_read(request, &source, 8) && plat_mem_read(request + 8, &target, 8) && target) {
        uint32_t source_handle = 0, target_handle = 0;
        plat_mem_read(target + 0xd0, &target_handle, 4);
        if (source) plat_mem_read(source + 0xd0, &source_handle, 4);
        const char *figure_by = figure_of(source_handle), *figure_tgt = figure_of(target_handle);
        if (figure_by || figure_tgt) {
            figure_dropped(figure_tgt ? figure_tgt : figure_by, FIGURE_FIELD, figure_tgt != NULL);
            return;
        }
    }
    if (mp_on && request && plat_mem_read(request, &source, 8) && plat_mem_read(request + 8, &target, 8) && target &&
        plat_mem_read(request + 0x2d, &flags, 1) && (flags & 1) && plat_mem_read(request + 0x1c, &amount, 4)) {
        uint32_t source_handle = 0, target_handle = 0;
        plat_mem_read(target + 0xd0, &target_handle, 4);
        if (source) plat_mem_read(source + 0xd0, &source_handle, 4);
        plat_mutex_lock(&action_lock);
        if ((callback_world || sCombatWorld) && combat.in_party_multi && !in_chain_now() && (slot = slot_of_handle(target_handle)) >= 0) {
            int by = source_handle ? slot_of_handle(source_handle) : -1;
            rule = mp_field_heal(remote_fighter(slot), by >= 0 && (combat.held >> by & 1), remote_fighter(by));
            if (rule == MP_FIELD_SEND && amount && amount < 0x80000000u) {
                combat.healed[slot] += amount;
                sent = 1;
            }
        }
        plat_mutex_unlock(&action_lock);
    }
    if (rule != MP_FIELD_KEEP) {
        static uint32_t sends, drops;
        static uint64_t logged;
        uint32_t count = __atomic_add_fetch(rule == MP_FIELD_SEND ? &sends : &drops, 1, __ATOMIC_RELAXED);
        uint64_t now = plat_now_ns(), last = __atomic_load_n(&logged, __ATOMIC_RELAXED);
        if ((count == 1 || mp_elapsed_ns(now, last) >= 10 * SEC_NS) && __atomic_compare_exchange_n(&logged, &last, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            rt_log("mp: healing field: tick of %u on slot %d %s (so far %u ticks sent to other members' characters, %u of other games' fields dropped here)",
                   amount, slot, rule == MP_FIELD_SEND ? "is sent to its holder: the field is this member's" : "is dropped here: the caster's game sends it",
                   __atomic_load_n(&sends, __ATOMIC_RELAXED), __atomic_load_n(&drops, __ATOMIC_RELAXED));
        if (sent && sCombatWorld) mp_client_support(combat.map, mp_support_read);
        return;
    }
    if (slot >= 0 && !(combat.held >> slot & 1)) {
        // A character this member does not play, healed by this game itself: no member's pose holds it in this fight.
        static uint64_t logged;
        uint64_t now = plat_now_ns();
        if (mp_elapsed_ns(now, logged) >= 10 * SEC_NS) {
            rt_log("mp: healing field: tick of %u on slot %d runs here: no member's pose holds that character in this fight", amount, slot);
            logged = now;
        }
    }
    rt_call(c, MOD_MAIN_BASE + 0x2095f8, 2, manager, request);
}

// Replaces the battle tutorial's read of the controlled character's Healing Ring bit (main+0x1e3858 with bit 13;
// patches-upd.txt, main+0x19ee2c) in its tick (main+0x19ed30), which copies it to the lesson flag "inside the healing
// circle" (lesson 13's first objective holds while it is set for half a second). The bit comes from this game's
// copy of the field (mp_game_field_hit), which a game may lack. The character also counts as inside while a
// member's field heals it: the caster's game found it standing there (mp_heals_take, field_inside).
void mp_game_field_bit(Cpu *c) {
    uint64_t actor = c->x[0], bit = c->x[1];
    uint64_t inside = rt_call(c, MOD_MAIN_BASE + 0x1e3858, 2, actor, bit) & 1;
    uint32_t handle = 0;
    if (mp_on && !inside && bit == 13 && actor && plat_mem_read(actor + 0xd0, &handle, 4)) {
        plat_mutex_lock(&action_lock);
        int slot = combat.in_party_multi ? slot_of_handle(handle) : -1;
        uint64_t at = slot >= 0 ? combat.field_inside[slot] : 0;
        plat_mutex_unlock(&action_lock);
        if (at && mp_elapsed_ns(plat_now_ns(), at) < MP_FIELD_INSIDE_MS * UINT64_C(1000000)) {
            static uint64_t logged;
            if (mp_elapsed_ns(plat_now_ns(), logged) >= 10 * SEC_NS) {
                rt_log("mp: healing field: slot %d counts as inside a member's healing field (its heals arrive; this game has no such field around it)", slot);
                logged = plat_now_ns();
            }
            inside = 1;
        }
    }
    c->x[0] = inside;
}

static uint8_t action_target(uint32_t handle, int enemy) {
    if (!handle) return MP_NO_TARGET;
    for (int index = 0; index < combat.foe_handles_n; index++) {
        if (combat.foe_handles[index] == handle) return (uint8_t)(index | (enemy ? MP_ACTION_ALLY : 0));
    }
    int slot = slot_of_handle(handle);
    return slot < 0 ? MP_NO_TARGET : (uint8_t)(slot | (enemy ? 0 : MP_ACTION_ALLY));
}

static void read_action(MpBattleAction *state, uint64_t actor, int enemy, int committed) {
    MpBattleAction action = {.seq = state->seq, .kind = 2, .slot = 0x10, .fusion = 0x10, .target = MP_NO_TARGET};
    if (actor) {
        uint8_t *data = (uint8_t *)(uintptr_t)actor;
        uint8_t kind = data[0x3b7];
        if (enemy && *(uint16_t *)(data + 0x16c) == 0x14) kind = 3;
        if (kind < 2 || (enemy && kind == 3)) {
            action.kind = kind;
            action.slot = kind == 0 ? data[0x3bf] : kind == 1 ? data[0x3b8] : 0;
            if (kind == 1 && !enemy) action.fusion = data[0x3b9];
            action.target = action_target(*(uint32_t *)(data + 0x70), enemy);
            if (kind == 1 && action.target == MP_NO_TARGET) action.target = action_target(*(uint32_t *)(data + 0x140), enemy);
            if (action.target == MP_NO_TARGET) action.target = action_target(*(uint32_t *)(data + 0xd4), enemy);
            if (committed || kind != state->kind || action.slot != state->slot || action.fusion != state->fusion) action.seq++;
        }
    }
    *state = action;
}

static RemoteAction *remote_foe_act_for(uint32_t handle, int create) {
    for (int i = 0; i < combat.remote_foe_act_n; i++)
        if (combat.remote_foe_act[i].handle == handle) return &combat.remote_foe_act[i];
    if (!create || combat.remote_foe_act_n >= MP_FOES) return NULL;
    RemoteAction *a = &combat.remote_foe_act[combat.remote_foe_act_n++];
    memset(a, 0, sizeof *a);
    a->handle = handle;
    return a;
}

static void confirm_action(RemoteAction *remote, const uint8_t *data, int enemy) {
    uint8_t kind = data[0x3b7];
    remote->playing = remote->issued && remote->issued_seq == remote->action.seq && kind == remote->action.kind &&
        ((kind == 0 && data[0x3bf] == remote->action.slot) ||
         (kind == 1 && data[0x3b8] == remote->action.slot && (enemy || data[0x3b9] == remote->action.fusion)));
    if (remote->playing) remote->issued = 0;
}

static void capture_action(Cpu *c) {
    uint64_t actor = c->x[19];
    uint32_t handle = *(uint32_t *)(uintptr_t)(actor + 0xd0);
    int slot = slot_of_handle(handle);
    if (slot >= 0) {
        if (handle != combat.slot_h[slot][1]) return;
        if (remote_fighter(slot)) {
            RemoteAction *remote = &combat.remote_act[slot];
            if (handle != remote->handle || (remote->form >= 0 && remote->form != mp_link_form(slot))) return;
            confirm_action(remote, (const uint8_t *)(uintptr_t)actor, 0);
            return;
        }
        if (combat.mate_of[slot]) return;   // another member's character: whatever this game started with it is not sent
        if (combat.my_act[slot].kind == 2 && *(uint8_t *)(uintptr_t)(actor + 0x3b7) == 2) return;
        read_action(&combat.my_act[slot], actor, 0, 1);
        mp_client_commit_action(combat.map, slot, 0, &combat.my_act[slot], mp_link_form(slot));
        return;
    }
    RemoteAction *remote = remote_foe_act_for(handle, 0);
    if (remote) {
        confirm_action(remote, (const uint8_t *)(uintptr_t)actor, 1);
        return;
    }
    for (int index = 0; index < combat.last_n; index++) {
        MyFoeAct *foe = &combat.my_foe_act[index];
        if (combat.last[index].ran && combat.last[index].handle == handle && foe->handle == handle) {
            if (foe->action.kind >= 2 && *(uint8_t *)(uintptr_t)(actor + 0x3b7) == 2) return;
            read_action(&foe->action, actor, 1, 1);
            mp_client_commit_action(combat.map, index, 1, &foe->action, 0);
            break;
        }
    }
}

void mp_game_action_committed(Cpu *c) {
    if (!mp_on) return;
    plat_mutex_lock(&action_lock);
    if (callback_world && combat.in_party_multi && __atomic_load_n(&mp_party_fight, __ATOMIC_RELAXED) && !in_chain_now()) capture_action(c);
    plat_mutex_unlock(&action_lock);
}

static void observe_action(RemoteAction *remote, MpBattleAction action) {
    // An idle or interrupted actor can retire its move before this game's next battle update.
    if (action.kind != 0 && action.kind != 1 && action.kind != 3) remote->pending = 0;
    else if (!remote->initialized || remote->action.seq != action.seq) remote->pending = 1;
    if (remote->action.seq != action.seq || action.kind == 2) remote->playing = remote->issued = 0;
    remote->initialized = 1;
    remote->action = action;
}

// Whether the battle states can enter a palette entry (0x30 bytes: art id u16 at +0x22, art kind u8 at +0x24). They
// look its record up as the game's main+0x193a98 does, without a bounds check: record index = first[kind] + id -
// base[kind], with the two u16 pairs at +0x95d20 and +0x95d24 of the Arts table object (the global at
// main+0x1b4c818) and records of 0x84 bytes from its +8 up to the second array at +0x6ad54. An empty slot (id 0, kind
// 2, as the game's dummy entry at main+0x1b8ca10) or any other kind above 1 reads those pairs past their end and
// lands outside the table. The game's own request (main+0x1bddf4) only refuses id 0, and nothing checks an entry
// when a played motion starts the state.
static int palette_entry_ok(uint64_t entry, uint16_t *art_out, uint8_t *kind_out) {
    uint16_t art = 0, first = 0, base = 0;
    uint8_t kind = 0xff;
    int read = entry && plat_mem_read(entry + 0x22, &art, 2) && plat_mem_read(entry + 0x24, &kind, 1);
    if (art_out) *art_out = art;
    if (kind_out) *kind_out = kind;
    if (!read || !art || kind > 1) return 0;
    uint64_t table = world_rd64(world_rd64(MOD_MAIN_BASE + ARTS_TABLE));
    if (!table || !plat_mem_read(table + 0x95d20 + kind * 2u, &first, 2) || !plat_mem_read(table + 0x95d24 + kind * 2u, &base, 2)) return 0;
    int32_t index = (int32_t)first + art - base;
    return index >= 0 && index < ARTS_RECORDS;
}

// Replaces the call of the battle actor's state change (main+0x1c91d4; patches-upd.txt, main+0x1c9010) in its
// motion update (main+0x1c8b44), which starts the state the tags of the motion now playing name: 3 the auto-attack
// (main+0x1c9ccc, palette step at actor+0x128), 4 an Art (main+0x1c9f3c, palette slot at actor+0x138). Both states
// read the palette entry's Arts record at once. A motion reaches here without the request that would have refused
// it: a peer's attack motion replicated on a body whose local palette has no such art, or one still playing when a
// peer's build replaced the palette. With an entry the table does not hold the actor keeps the state it has; the
// motion plays on and the next motion's tags decide again.
void mp_game_attack_state(Cpu *c) {
    uint64_t actor = c->x[0], status = actor ? world_rd64(actor + 0x38) : 0;
    uint8_t state = (uint8_t)c->x[2];
    if (status && (state == 3 || state == 4)) {
        int32_t slot = -1;
        plat_mem_read(actor + (state == 3 ? 0x128 : 0x138), &slot, 4);
        int limit = state == 3 ? 3 : 16;
        uint16_t art = 0;
        uint8_t kind = 0xff;
        // main+0x195114: the three auto-attack steps start the palette, the Arts follow at +0x90.
        uint64_t entry = slot >= 0 && slot < limit ? status + 0xa8 + (state == 4 ? 0x90 : 0) + (uint64_t)slot * 0x30 : 0;
        if (!palette_entry_ok(entry, &art, &kind)) {
            static uint64_t logged_actor, logged_ns;
            static uint32_t logged_what;
            uint32_t what = (uint32_t)state << 24 | (uint32_t)(slot & 0xff) << 16 | art;
            uint64_t now = plat_now_ns();
            if (actor != logged_actor || what != logged_what || mp_elapsed_ns(now, logged_ns) >= 5 * SEC_NS) {
                uint32_t handle = 0;
                plat_mem_read(actor + 0xd0, &handle, 4);
                rt_log("battle: actor %#x stays out of the %s state: palette slot %d holds art %u of kind %u, which the Arts table does not have",
                       handle, state == 3 ? "auto-attack" : "Art", slot, art, kind);
                logged_actor = actor, logged_what = what, logged_ns = now;
            }
            return;
        }
    }
    rt_call(c, MOD_MAIN_BASE + 0x1c91d4, 4, c->x[0], c->x[1], c->x[2], c->x[3]);
}

// The palette entry for an actor's action event (main+0x195114: x0 the palette at status+0xa8, w1 the kind, w2 the
// slot), read twice by main+0x1cfc2c before the Arts record lookup main+0x1941f0, which has no range check. A slot
// that holds no Art on this game (a Chain Attack Art of a fighter whose palette here lacks it, or a kind past the two
// the table has, for which the game hands back a static default entry) would read a record before the table: run
// cont285 crashed on two member games at index -3309. Such an event plays this actor's first Art the table holds,
// or its first auto-attack step; the Art's effect on the enemy comes from the picker's game in a party Chain Attack.
void mp_game_action_entry(Cpu *c) {
    uint64_t palette = c->x[0];
    uint32_t kind = (uint32_t)c->x[1], slot = (uint32_t)c->x[2];
    uint64_t entry = rt_call(c, MOD_MAIN_BASE + 0x195114, 3, palette, (uint64_t)kind, (uint64_t)slot);
    uint16_t art = 0;
    uint8_t art_kind = 0xff;
    if (!palette || palette_entry_ok(entry, &art, &art_kind)) {
        c->x[0] = entry;
        return;
    }
    uint64_t stand_in = 0;
    for (int i = 0; i < 16 && !stand_in; i++)
        if (palette_entry_ok(palette + 0x90 + (uint64_t)i * 0x30, NULL, NULL)) stand_in = palette + 0x90 + (uint64_t)i * 0x30;
    for (int i = 0; i < 3 && !stand_in; i++)
        if (palette_entry_ok(palette + (uint64_t)i * 0x30, NULL, NULL)) stand_in = palette + (uint64_t)i * 0x30;
    static uint64_t logged_ns;
    static uint32_t logged_what;
    uint64_t now = plat_now_ns();
    uint32_t what = kind << 24 | (slot & 0xff) << 16 | art;
    if (what != logged_what || mp_elapsed_ns(now, logged_ns) >= 5 * SEC_NS) {
        rt_log("battle: an action event names palette kind %u slot %u (art %u of kind %u), which the Arts table does not have here; "
               "%s (palette %#llx, chain attack %s)", kind, slot, art, art_kind,
               stand_in ? "the actor's first Art the table holds plays instead" : "nothing in this palette is in the table: the entry stays",
               (unsigned long long)palette, mp_in_chain() ? "on" : "off");
        logged_what = what, logged_ns = now;
    }
    c->x[0] = stand_in ? stand_in : entry;
}

// Fills a BattleActor's request fields with an Art and its fusion, an auto-attack or an enemy's Enrage Roar.
static void inject_action(uint64_t actor, uint8_t kind, uint8_t aslot, uint8_t fus, uint32_t tgt, int is_enemy) {
    if (!tgt) plat_mem_read(actor + 0xd4, &tgt, 4);
    if (tgt) {
        memcpy((void *)(uintptr_t)(actor + 0xd4), &tgt, 4);
        memcpy((void *)(uintptr_t)(actor + 0x140), &tgt, 4);
    }
    if (kind == 1 && aslot < 16) {
        uint32_t s32 = aslot, f32 = (!is_enemy && fus < 16) ? fus : 0x10;
        float zero = 0.0f;
        uint8_t fl = 0;
        plat_mem_read(actor + 0x189, &fl, 1);
        uint16_t aid = (!is_enemy && aslot == 0xe && !(fl & 0x20)) ? 0x1du : (uint16_t)(0x2710u + aslot);
        memcpy((void *)(uintptr_t)(actor + 0x138), &s32, 4);
        memcpy((void *)(uintptr_t)(actor + 0x134), &f32, 4);
        memcpy((void *)(uintptr_t)(actor + 0x13c), &zero, 4);
        memcpy((void *)(uintptr_t)(actor + 0x16c), &aid, 2);
    } else if (kind == 0) {
        uint64_t status = world_rd64(actor + 0x38);
        aslot %= 3;   // the auto-attack has three steps; a peer's byte goes no further into the game's table
        uint64_t entry = status ? status + 0xa8 + aslot * 0x30 : 0; // main+0x1951d4
        // A peer's step this character has no art for is dropped here, before the request: the auto-attack state
        // (main+0x1c9ccc) would read outside the Arts table (palette_entry_ok; mp_game_attack_state guards the state).
        if (!palette_entry_ok(entry, NULL, NULL)) return;
        uint8_t aid8 = 0;
        uint16_t aid = (entry && plat_mem_read(entry + 0x2c, &aid8, 1) && aid8) ? aid8 : (uint16_t)(0xb + aslot);
        uint32_t idx32 = aslot;
        memcpy((void *)(uintptr_t)(actor + 0x128), &idx32, 4);
        memcpy((void *)(uintptr_t)(actor + 0x16c), &aid, 2);
    } else if (kind == 3 && is_enemy) {
        uint16_t aid = 0x14u;   // Enemy Enrage Roar
        memcpy((void *)(uintptr_t)(actor + 0x16c), &aid, 2);
    }
}

void mp_combat_take_defeats(Cpu *c, uint64_t g) {
    if (!g || g != sCombatWorld || !combat.in_party_multi || mp_client_encounter_head() != MP_DEFEAT ||
        in_chain_now() || mp_in_chain()) return;
    MpEncounter event;
    while (mp_client_encounter_take(&event, 1)) {
        if (event.map == combat.map) mp_enemy_defeated(c, g, &event);
    }
}

static void replay_action(uint64_t actor, RemoteAction *remote, int enemy) {
    ActionSource *source = &combat.action_source[remote->member];
    MpBattleAction action;
    int form = enemy || remote->form < 0 ? remote->form : mp_link_form(remote->index);
    if (form != remote->form) return;
    int changed = mp_client_read_action(source->name, combat.map, source->baseline, remote->index, enemy, &remote->version, &action, form);
    if (changed < 0 && (remote->pending || remote->issued)) {
        remote->initialized = remote->pending = remote->issued = 0;
    }
    if (changed > 0) observe_action(remote, action);
    // XC3 clears refused requests (0xffff). Retry a still-active owner move until native acceptance or cancellation.
    int retry = remote->issued && !remote->playing && remote->issued_seq == remote->action.seq && *(uint16_t *)(uintptr_t)(actor + 0x16c) == UINT16_MAX;
    if (!remote->pending && !retry) return;
    action = remote->action;
    int index = action.target & ~MP_ACTION_ALLY;
    uint32_t target = 0;
    if (action.target != MP_NO_TARGET) {
        if (!!(action.target & MP_ACTION_ALLY) == enemy) {
            if (index < MP_FOES) target = source->foes[index];
        } else if (index < MP_CHARS) target = combat.slot_h[index][1];
        if (!target) return;
    }
    remote->pending = 0;
    remote->issued = action.kind < 2; // Enrage is a one-shot request outside the Art/auto commit path.
    remote->issued_seq = action.seq;
    inject_action(actor, action.kind, action.slot, action.fusion, target, enemy);
}

static int replay_actor(uint64_t actor) {
    uint32_t h = 0;
    if (!plat_mem_read(actor + 0xd0, &h, 4) || !h) return 0;
    int s = slot_of_handle(h);
    if (remote_fighter(s)) {
        if (combat.remote_act[s].handle == h && h == combat.slot_h[s][1]) replay_action(actor, &combat.remote_act[s], 0);
        return 1;
    }
    // A body that follows its member's pose while that member is not in this game's battle: its player decides what
    // it does, and they do nothing here. This game's AI gets no decision for it, so it neither attacks nor uses Arts.
    if (s >= 0 && combat.mate_of[s] && combat.led[s].comp) return 1;
    RemoteAction *foe = remote_foe_act_for(h, 0);
    if (foe) replay_action(actor, foe, 1);
    return foe != NULL;
}

// A character another member plays leaves this game's battle with it. A battle actor is in a battle while its flag word
// (actor +0x185) has bit 17. Once the battle is over this game's own characters get bit 10 after their decision
// (decideAction, main+0x1bcfdc, through main+0x1e5cc4), and the actor update main+0x1bf0f8 turns bits 17 and 10 into
// the battle state reset main+0x1bf60c, which also clears bit 43 (engaged with the party). For a followed body the
// decision runs as well, reaches the state check main+0x1dc748 (the actor's state at +0x1e0) and bit 10 never comes (run
// bt7: Noah on Bea's game). The body then stayed in the battle, its bit 17 kept actors +0x66e32 set (the battle update
// main+0x1eef8c ORs it over the party), and the main menu gate (main+0x1a09d8) refused X on both games after party
// fights, often for minutes (runs party2, poll1). So once this game is out of its battle a followed body gets bit 10, as
// every actor does from main+0x1bf0f8 while a battle ends (battle +0x549), and the game resets it.
static void leave_battle_after(uint64_t actor) {
    static uint8_t said;
    uint32_t h = 0;
    uint8_t f0 = 0, f2 = 0;
    if (mp_in_battle_now(0) || !plat_mem_read(actor + 0xd0, &h, 4)) return;
    int s = slot_of_handle(h);
    if (s < 0 || !combat.mate_of[s] || !plat_mem_read(actor + 0x186, &f0, 1) || !plat_mem_read(actor + 0x187, &f2, 1)) return;
    if (!(f0 & 0x40) || !(f2 & 0x02) || (f0 & 0x04)) {   // bit 14 (a character), bit 17 (in a battle), bit 10
        if (!(f2 & 0x02)) said &= (uint8_t)~(1u << s);
        return;
    }
    __atomic_fetch_or((uint8_t *)(uintptr_t)(actor + 0x186), (uint8_t)0x04, __ATOMIC_RELAXED);
    if (!(said & (1u << s))) {
        said |= (uint8_t)(1u << s);
        rt_log("mp: %s, whom another member plays, leaves this game's battle with it", mp_char_name(mp_mode_fr ? MP_MODE_FR : MP_MODE_BASE, s));
    }
}

// decide_action_hook (world.c, main+0x1bcba8): silences autonomous AI on remote-held party members and non-owner
// enemies, injecting the owner's exact Art, Fusion Art, Talent Art, Auto-Attack, or Enemy Enrage Roar into BattleActor.
// Returns 1 for such an actor, which skips the game's own decision.
int mp_game_decide_action(Cpu *c, uint64_t actor) {
    if (!mp_on || !actor || in_chain_now()) return 0;
    mp_combat_take_defeats(c, sCombatWorld);
    leave_battle_after(actor);
    plat_mutex_lock(&action_lock);
    int replayed = callback_world && combat.in_party_multi && __atomic_load_n(&mp_party_fight, __ATOMIC_RELAXED) && replay_actor(actor);
    plat_mutex_unlock(&action_lock);
    return replayed;
}

// ---- BTL_BuffDebuff slot & reaction block helpers (XC3 3.0.0 BattleStatusHolder)

static uint64_t react_block(Cpu *c, uint64_t st) {
    if (!st) return 0;
    uint64_t vt = world_rd64(st);
    uint64_t rb = vt ? rt_call(c, world_rd64(vt + 0x590), 1, st) : 0;
    return rb ? rb : st + REACT;
}

static int react_can_transition(int cur, int next) {
    if (next == 1 || next == 2) return 1;
    switch (next) {
        case 3: return cur == 0 || cur == 1 || cur == 2 || cur == 6 || cur == 8;   // Break
        case 4: return cur == 3;                                                    // Topple
        case 5: case 7: return cur == 4;                                            // Launch or Daze
        case 6: return cur == 5;                                                    // Smash
        case 8: return cur == 7;                                                    // Burst
        default: return 0;
    }
}

static uint64_t status_slot_find(uint64_t st, int row) {
    uint64_t cnt = 0;
    if (!st || row < 1 || row > MP_STATUS_ROW_MAX || !plat_mem_read(st + ST_COUNT, &cnt, 8)) return 0;
    if (cnt > ST_SLOT_MAX) cnt = ST_SLOT_MAX;
    for (uint64_t i = 0; i < cnt; i++) {
        uint64_t addr = st + ST_SLOTS + i * ST_SLOT_SIZE;
        uint64_t hdr = 0;
        if (plat_mem_read(addr, &hdr, 8) && (int)(hdr & 0x3ffu) == row) return addr;
    }
    return 0;
}

static int status_has_row(uint64_t st, int row) { return status_slot_find(st, row) != 0; }

static uint16_t quantize_sec(float sec) {
    if (!isfinite(sec) || sec < 0.0f) return 0xffffu;
    float q = sec * 10.0f + 0.5f;
    if (q < 1.0f) return 1;
    return q >= 65534.0f ? 65534u : (uint16_t)q;
}

// Tenths of a second left on a timer, 0 when it is not running.
static uint16_t quantize_timer(float sec) { return isfinite(sec) && sec > 0.0f ? quantize_sec(sec) : 0; }

static int status_read_list(uint64_t st, MpEffect *out, int max, int only_local, uint8_t cat_mask) {
    uint64_t cnt = 0;
    if (!st || max <= 0 || !plat_mem_read(st + ST_COUNT, &cnt, 8)) return 0;
    if (cnt > ST_SLOT_MAX) cnt = ST_SLOT_MAX;
    int n = 0;
    for (uint64_t i = 0; i < cnt && n < max; i++) {
        uint64_t addr = st + ST_SLOTS + i * ST_SLOT_SIZE;
        struct {
            uint32_t header, flags, param0, param1, param2, reserved[2];
            float initial, remaining;
        } slot;
        if (!plat_mem_read(addr, &slot, sizeof slot)) continue;
        int row = (int)(slot.header & 0x3ffu);
        int cat = (int)((slot.header >> 10) & 0xfu);
        int aidx = (int)((slot.header >> 18) & 0xffu);
        if (row < 1 || row > MP_STATUS_ROW_MAX) continue;
        if (cat_mask && !((cat_mask >> cat) & 1)) continue;
        uint8_t app = slot_of_actor_idx(aidx);
        if (only_local && (app >= MP_CHARS || remote_fighter(app))) continue;

        if ((row == 4 || row == 18) && (!slot.param0 || slot.remaining == 0.0f)) continue;   // depleted Armor Veil awaiting removal
        if (row == 5 || row == 15 || row == 16) {
            uint8_t stk = 0;
            uint64_t off = row == 5 ? ST_ANCHOR : row == 15 ? ST_DECOY : ST_BARRIER;
            if (plat_mem_read(st + off, &stk, 1)) slot.param0 = stk;
            if (!slot.param0) continue;
        } else if (row == 30) {
            slot.param0 = slot_of_actor_idx((int)slot.param0);   // canonicalize Target Lock taunter to party slot 0..6 (or 0xff)
        }
        MpEffect *dst = &out[n++];
        dst->row = (uint8_t)row;
        dst->applier = app;
        dst->rem_q = quantize_sec(slot.remaining);
        dst->init_q = quantize_timer(slot.initial);
        dst->param0 = slot.param0;
        dst->param1 = slot.param1;
        dst->param2 = slot.param2;
    }
    return n;
}

static int ail_cd_ready(uint64_t st, uint8_t row, uint64_t now_ns) {
    for (int i = 0; i < 64; i++)
        if (combat.ail_cd[i].st == st && combat.ail_cd[i].row == row)
            return now_ns >= combat.ail_cd[i].until_ns;
    return 1;
}

static void ail_cd_set(uint64_t st, uint8_t row, uint64_t until_ns) {
    for (int i = 0; i < 64; i++)
        if (combat.ail_cd[i].st == st && combat.ail_cd[i].row == row) {
            combat.ail_cd[i].until_ns = until_ns;
            return;
        }
    int slot = combat.ail_cd_next++ & 63;
    combat.ail_cd[slot].st = st;
    combat.ail_cd[slot].row = row;
    combat.ail_cd[slot].until_ns = until_ns;
}

static void status_apply_one(Cpu *c, uint64_t st, uint64_t target_actor, const MpEffect *s, int force_exact, int is_local_target) {
    if (!st || s->row < 1 || s->row > MP_STATUS_ROW_MAX) return;
    uint32_t p0_local = s->param0;
    if (s->row == 30) {
        if (s->param0 >= MP_CHARS || combat.slot_actor_idx[s->param0] < 0) return;
        p0_local = (uint32_t)combat.slot_actor_idx[s->param0];
    }
    int app_idx = (s->applier < MP_CHARS && combat.slot_actor_idx[s->applier] >= 0) ? combat.slot_actor_idx[s->applier] : 0xbe;
    if (is_local_target && (s->row == 49 || s->row == 50) && target_actor) {
        // HoT on a local character: assign self as applier so Regenerate ticks pass mp_game_hit (1x on holder).
        int16_t self_idx = -1;
        if (plat_mem_read(target_actor + ACTOR_IDX, &self_idx, 2) && self_idx >= 0 && self_idx <= 0xbd) app_idx = self_idx;
    }

    uint64_t slot = status_slot_find(st, s->row);
    int is_buff_row = (s->row >= 1 && s->row <= 18) || (s->row >= 45 && s->row <= 48);
    int call_ail = !slot || (is_local_target && !force_exact && is_buff_row);
    int added = 0;
    if (call_ail) {
        uint64_t now_ns = plat_now_ns();
        if (!ail_cd_ready(st, s->row, now_ns)) {
            if (!slot) return;
        } else {
            float v0 = 1.0f, v1 = 0.0f;
            float rem_s = s->rem_q > 0 ? (float)s->rem_q * 0.1f : 0.1f;
            float v2 = s->rem_q == 0xffffu ? 1.0f : (100000.0f + rem_s);
            c->v[0] = c->v[1] = c->v[2] = 0;
            if (s->row == 30) memcpy(&c->v[0], &p0_local, 4);
            else memcpy(&c->v[0], &v0, 4);
            memcpy(&c->v[1], &v1, 4);
            memcpy(&c->v[2], &v2, 4);
            rt_call(c, MOD_MAIN_BASE + FN_AIL, 4, st, (uint64_t)s->row, (uint64_t)(uint32_t)app_idx, (uint64_t)0);
            slot = status_slot_find(st, s->row);
            if (!slot || is_local_target) ail_cd_set(st, s->row, now_ns + (slot ? 50000000ull : SEC_NS));
            if (!slot) return;
            added = 1;
        }
    }

    uint64_t hdr = 0;
    uint32_t cur_p0 = 0, cur_p1 = 0;
    float cur_rem = -1.0f, cur_max = 0.0f;
    plat_mem_read(slot, &hdr, 8);
    plat_mem_read(slot + 0x08, &cur_p0, 4);
    plat_mem_read(slot + 0x0c, &cur_p1, 4);
    plat_mem_read(slot + 0x18, &cur_max, 4);
    plat_mem_read(slot + 0x20, &cur_rem, 4);
    float want_rem = s->rem_q == 0xffffu ? -1.0f : (float)s->rem_q * 0.1f;

    int do_write = added || force_exact;
    if (!do_write && !is_local_target) {
        // Native reapplication (main+0x1fa594) compares duration, then potency except for Target Lock and DoTs.
        if (want_rem < cur_rem && s->rem_q != quantize_sec(cur_rem)) return;
        if (s->row == 30 || (s->row >= 45 && s->row <= 48)) {
            do_write = 1;
        }
        else if ((hdr >> 14) & 1) {
            do_write = p0_local >= cur_p0;
        }
        else {
            float old_value, new_value;
            memcpy(&old_value, &cur_p0, sizeof old_value);
            memcpy(&new_value, &p0_local, sizeof new_value);
            do_write = new_value >= old_value;
        }
    }
    else if (!do_write) {
        if (s->rem_q == 0xffffu) {
            if ((hdr >> 14) & 1) {
                if (p0_local > cur_p0) do_write = 1;
            } else {
                float cf = 0, nf = 0;
                memcpy(&cf, &cur_p0, 4);
                memcpy(&nf, &p0_local, 4);
                if (isfinite(nf) && (!isfinite(cf) || nf > cf)) do_write = 1;
            }
        } else if (s->row >= 45 && s->row <= 48) {
            if (p0_local > cur_p0 || (p0_local == cur_p0 && want_rem > cur_rem + 0.25f)) do_write = 1;
        } else if (s->row == 5 || s->row == 15 || s->row == 16) {
            if (p0_local > cur_p0 || want_rem > cur_rem + 0.25f) {
                if (cur_p0 > p0_local) p0_local = cur_p0;
                if (cur_rem > want_rem) want_rem = cur_rem;
                do_write = 1;
            }
        } else if (s->row == 10) {
            if (s->param1 > cur_p1 || want_rem > cur_rem + 0.25f) do_write = 1;
        } else if (s->row == 30) {
            if (want_rem > cur_rem + 0.25f || (p0_local != cur_p0 && want_rem >= cur_rem - 0.5f)) do_write = 1;
        } else if (want_rem > cur_rem + 0.25f) {
            do_write = 1;
        }
    }
    if (!do_write) return;

    memcpy((void *)(uintptr_t)(slot + 0x08), &p0_local, 4);
    memcpy((void *)(uintptr_t)(slot + 0x0c), &s->param1, 4);
    memcpy((void *)(uintptr_t)(slot + 0x10), &s->param2, 4);
    if (s->row == 5 || s->row == 15 || s->row == 16) {
        uint8_t stk = (uint8_t)(p0_local > 255 ? 255 : p0_local);
        uint64_t off = s->row == 5 ? ST_ANCHOR : s->row == 15 ? ST_DECOY : ST_BARRIER;
        memcpy((void *)(uintptr_t)(st + off), &stk, 1);
    }
    uint64_t new_hdr = (hdr & ~(0xffull << 18)) | (((uint64_t)(uint8_t)app_idx) << 18);
    memcpy((void *)(uintptr_t)slot, &new_hdr, 8);
    if (s->rem_q == 0xffffu) {
        float inf = -1.0f;
        memcpy((void *)(uintptr_t)(slot + 0x20), &inf, 4);
    } else {
        float init_s = s->init_q > 0 ? (float)s->init_q * 0.1f : want_rem;
        if (init_s < want_rem) init_s = want_rem;
        if (cur_max < init_s) memcpy((void *)(uintptr_t)(slot + 0x18), &init_s, 4);
        memcpy((void *)(uintptr_t)(slot + 0x1c), &init_s, 4);
        if (added || !force_exact || fabsf(cur_rem - want_rem) > 0.35f)
            memcpy((void *)(uintptr_t)(slot + 0x20), &want_rem, 4);
    }
}

static void status_mirror(Cpu *c, uint64_t st, uint64_t target_actor, const MpEffect *want, int want_n,
                          const uint64_t *grace_until, uint64_t now_ns) {
    if (!st) return;
    uint64_t want_mask = 0;
    for (int i = 0; i < want_n; i++) {
        if (want[i].row >= 1 && want[i].row <= MP_STATUS_ROW_MAX) want_mask |= 1ull << want[i].row;
    }
    // Free obsolete slots before adding replacements to a full native holder.
    uint64_t cnt = 0;
    if (!plat_mem_read(st + ST_COUNT, &cnt, 8)) return;
    if (cnt > ST_SLOT_MAX) cnt = ST_SLOT_MAX;
    uint8_t to_rem[ST_SLOT_MAX];
    int rn = 0, spare = ST_SLOT_MAX - want_n;
    for (uint64_t i = 0; i < cnt; i++) {
        uint64_t hdr = 0;
        if (!plat_mem_read(st + ST_SLOTS + i * ST_SLOT_SIZE, &hdr, 8)) continue;
        int row = (int)(hdr & 0x3ffu);
        if (row < 1 || row > MP_STATUS_ROW_MAX) continue;
        if ((want_mask >> row) & 1) continue;
        if (spare > 0 && now_ns < grace_until[row]) {
            spare--;
            continue;
        }
        to_rem[rn++] = (uint8_t)row;
    }
    combat.in_status_mirror = 1;
    for (int i = 0; i < rn; i++)
        rt_call(c, MOD_MAIN_BASE + FN_AIL_REMOVE, 4, st, (uint64_t)to_rem[i], (uint64_t)0, (uint64_t)1);
    for (int i = 0; i < want_n; i++) status_apply_one(c, st, target_actor, &want[i], 1, 0);
    combat.in_status_mirror = 0;
}

static void grant_push(int target_slot, const MpEffect *s, uint64_t now_ns) {
    if (target_slot < 0 || target_slot >= MP_CHARS) return;
    bump_seq(&combat.grant_seq);
    if (combat.out_grants_n >= MP_GRANTS) {
        memmove(&combat.out_grants[0], &combat.out_grants[1], (size_t)(MP_GRANTS - 1) * sizeof *combat.out_grants);
        combat.out_grants_n = MP_GRANTS - 1;
    }
    combat.out_grants[combat.out_grants_n++] = (OutGrant){
        .g = {.target = (uint8_t)target_slot, .seq = combat.grant_seq, .st = *s},
        .at_ns = now_ns,
    };
}

// onStatusAdded post-hook (main+0x1c5514): immediately forward equal- or shorter-duration local buff refreshes onto
// remote-held party mates so Activity/Healing Amulet (Eff 183) fires on their holder.
void mp_game_status_added(uint64_t actor, uint32_t row, uint32_t applier_idx) {
    if (!mp_on || !actor || !combat.in_party_multi || combat.in_status_mirror || in_chain_now()) return;
    if (!((row >= 1 && row <= 18) || (row >= 45 && row <= 48))) return;
    uint32_t h = 0;
    if (!plat_mem_read(actor + 0xd0, &h, 4) || !h) return;
    int ts = slot_of_handle(h);
    uint8_t as = slot_of_actor_idx((int)applier_idx);
    if (!remote_fighter(ts) || as >= MP_CHARS || remote_fighter(as) || as == (uint8_t)ts) return;
    uint64_t st = world_rd64(actor + 0x38);
    if (!st) return;
    MpEffect list[MP_STATUS_MAX];
    int n = status_read_list(st, list, MP_STATUS_MAX, 0, 9);
    uint64_t now_ns = plat_now_ns();
    for (int i = 0; i < n; i++) {
        if (list[i].row == (uint8_t)row) {
            list[i].applier = as;
            plat_mutex_lock(&action_lock);   // the game's workers report statuses: one grant at a time
            grant_push(ts, &list[i], now_ns);
            combat.mate_grant_grace[ts][row] = now_ns + SEC_NS;
            plat_mutex_unlock(&action_lock);
            if (sCombatWorld) mp_client_support(combat.map, mp_support_read);
            break;
        }
    }
}

// HitManager::addAggro hook (main+0x20d9b8): suppress local periodic aggro broadcasts (e.g. Eff 82 Feather) for
// remote-owned characters so enemy owners use their holder's exact synced aggro without oscillation.
int mp_game_add_aggro_drop(uint64_t req_ptr) {
    if (!mp_on || !req_ptr || !combat.in_party_multi || in_chain_now()) return 0;
    uint8_t src_idx = 0xff;
    if (!plat_mem_read(req_ptr + 4, &src_idx, 1)) return 0;
    uint8_t s = slot_of_actor_idx((int)src_idx);
    return remote_fighter(s);
}

// An enemy's aggro entry for one actor holds four kinds at +0x04..+0x10 (main+0x205af0 adds to kind 0..3), and the
// target choice compares their sum (main+0x206044). Kind 3 is the one main+0x205650 sets alone for the actors on a
// battle-wide list, and main+0x205af0 adds it without testing bit 31 of the source actor's +0x120. Reading and
// writing only kinds 0..2 left kind 3 out of every member's report and kept the runner's own kind 3 on another game's
// characters: a likely part of run cont378, where the party's Z∞ targeted Taion in 44 % of the samples and Eve's solo
// Z∞ the healers in about 1 %.
static float aggro_read_slot(uint64_t st, int actor_idx) {
    if (!st || actor_idx < 0 || actor_idx >= 0xbe) return 0.0f;
    uint64_t ent = world_rd64(st + ST_AGGRO_TBL + (uint64_t)actor_idx * 8ull);
    float b[4] = {0, 0, 0, 0};
    if (!ent || !plat_mem_read(ent + 0x04, b, 16)) return 0.0f;
    float sum = b[0] + b[1] + b[2] + b[3];
    return isfinite(sum) && sum > 0.0f ? sum : 0.0f;
}

static void aggro_write_slot(Cpu *c, uint64_t st, int actor_idx, float want) {
    if (!st || actor_idx < 0 || actor_idx >= 0xbe || !isfinite(want) || want < 0.0f) return;
    uint64_t ent = world_rd64(st + ST_AGGRO_TBL + (uint64_t)actor_idx * 8ull);
    if (ent) {
        float b[4] = {want, 0.0f, 0.0f, 0.0f};
        memcpy((void *)(uintptr_t)(ent + 0x04), b, 16);
    } else if (want > 1.0f) {
        uint64_t vt = world_rd64(st);
        uint64_t fn = vt ? world_rd64(vt + 0x398) : 0;
        if (fn) {
            float_arg(c, want);
            rt_call(c, fn, 3, st, (uint64_t)(uint32_t)actor_idx, (uint64_t)0);
        }
    }
}

// ---- party mates, support (heals/revives/cleanses/buff grants) and party statuses

static int match_foes(const MpPose *local, const MpPose *peer, int8_t matches[MP_FOES]);

void mp_mates_read(Cpu *c, uint64_t g, const MpParty *party, MpPose *me) {
    int i = mp_me_in(party);
    int fights = (me->flags & MP_POSE_BATTLE) != 0;
    uint8_t held = 0;
    for (int s = 0; i >= 0 && s < mp_chars(party->mode); s++) held |= (uint8_t)((party->owner[s] == i) << s);
    combat.held = held;
    for (int s = 0; i >= 0 && s < mp_chars(party->mode); s++) {
        uint32_t h = party->owner[s] == i ? mp_member_of(g, s) : 0;
        uint32_t body = h ? mp_body_of(g, s) : 0;
        MpMate *m = &me->mates[me->mates_n];
        if (!body || !mp_read_pos_yaw(c, g, body, m->pos, &m->yaw)) continue;
        m->slot = (int8_t)s;
        m->hp = mp_hp_get(c, g, h);
        uint64_t stats = mp_stats(c, g, h);
        if (!stats || !plat_mem_read(stats + HP_MAX, &m->max_hp, 4)) m->max_hp = 0;
        int drawn = 0;
        mp_anim_read(c, g, body, &m->mot_hash, &m->mot_time_q, &m->move_speed_q, &drawn);
        m->mot_flags = (uint8_t)((drawn ? 1 : 0) | (m->hp == 0 ? 2 : 0));
        uint64_t actor = fights ? mp_battle_actor(c, body) : 0;
        if (actor) {
            uint8_t flags = 0;
            if (plat_mem_read(actor + 0x189, &flags, 1) && (flags & 2)) m->mot_flags |= MP_MATE_INCAP;
            if (*(uint8_t *)(uintptr_t)(actor + 0x1e5)) m->mot_flags |= MP_MATE_REACTION;
            uint64_t status = world_rd64(actor + 0x38);
            if (status) m->st_n = (uint8_t)status_read_list(status, m->st, MP_STATUS_MAX, 0, 0);
        }
        MpBattleAction *action = &combat.my_act[s];
        read_action(action, actor, 0, 0);
        m->action = *action;
        me->mates_n++;
    }
}

void mp_heals_take(Cpu *c, uint64_t g, const MpView *v, const MpPose *me) {
    int i = mp_me_in(&v->party);
    uint64_t now_ns = plat_now_ns();
    int fights = (me->flags & MP_POSE_BATTLE) != 0;
    for (int t = 0; t < MP_SEEN; t++) {
        if (!combat.support_seen[t].name[0]) continue;
        int live = 0;
        for (int k = 0; i >= 0 && k < v->peers_n; k++) {
            const MpPose *p = &v->peers[k].pose;
            live |= p->map == me->map && mp_in_range(me->pos, p->pos) &&
                    mp_party_find(&v->party, v->peers[k].name) >= 0 &&
                    mp_name_eq(combat.support_seen[t].name, v->peers[k].name);
        }
        if (!live) memset(&combat.support_seen[t], 0, sizeof combat.support_seen[t]);
    }
    // Once a queued revival resolves, the character has the reviver's HP after Eff 85 (not a second Eff 85 on top).
    for (int s = 0; s < MP_CHARS; s++) {
        if (!combat.revive_fix_ticks[s]) continue;
        uint32_t h = mp_member_of(g, s), hp = 0, max = 0;
        uint64_t stats = h ? mp_stats(c, g, h) : 0;
        if (stats) plat_mem_read(stats + HP, &hp, 4), plat_mem_read(stats + HP_MAX, &max, 4);
        if (!hp || !max) {
            combat.revive_fix_ticks[s]--;
            continue;
        }
        uint32_t want = combat.revive_fix_hp[s] < max ? combat.revive_fix_hp[s] : max;
        if (want && hp > want) memcpy((void *)(uintptr_t)(stats + HP), &want, 4);
        combat.revive_fix_ticks[s] = 0;
    }
    for (int k = 0; i >= 0 && k < v->peers_n; k++) {
        const MpPose *p = &v->peers[k].pose;
        const char *name = v->peers[k].name;
        if (p->map != me->map || !mp_in_range(me->pos, p->pos) || mp_party_find(&v->party, name) < 0) continue;
        int idx = -1, free_idx = -1;
        for (int t = 0; t < MP_SEEN; t++) {
            if (combat.support_seen[t].name[0] && mp_name_eq(combat.support_seen[t].name, name)) { idx = t; break; }
            if (!combat.support_seen[t].name[0] && free_idx < 0) free_idx = t;
        }
        int known = idx >= 0;
        if (idx < 0) idx = free_idx;
        if (idx < 0) continue;
        SupportSeen *seen = &combat.support_seen[idx];
        if (!known) memset(seen, 0, sizeof *seen);
        snprintf(seen->name, MP_NAME, "%s", name);

        for (int s = 0; s < MP_CHARS; s++) {
            uint32_t d = p->healed[s] - seen->healed[s];
            seen->healed[s] = p->healed[s];
            int new_rev = known && p->revive_seq[s] && p->revive_seq[s] != seen->revive_seq[s];
            seen->revive_seq[s] = p->revive_seq[s];
            int new_cln = known && p->cleanse_seq[s] && p->cleanse_seq[s] != seen->cleanse_seq[s];
            seen->cleanse_seq[s] = p->cleanse_seq[s];
            if (v->party.owner[s] != i) continue;

            uint32_t h = mp_member_of(g, s);
            uint32_t body = h ? mp_body_of(g, s) : 0;
            uint64_t actor = body ? mp_battle_actor(c, body) : 0;
            uint64_t st = actor ? world_rd64(actor + 0x38) : 0;
            uint64_t stats = h ? mp_stats(c, g, h) : 0;
            uint32_t hp = 0, max = 0;
            if (stats) {
                plat_mem_read(stats + HP, &hp, 4);
                plat_mem_read(stats + HP_MAX, &max, 4);
            }
            if (new_rev && fights && actor && hp == 0) {
                float ratio = max > 0 ? (float)p->revive_hp[s] / (float)max : 0.5f;
                if (!isfinite(ratio) || ratio < 0.1f) ratio = 0.1f;
                if (ratio > 1.0f) ratio = 1.0f;
                float_arg(c, ratio);
                rt_call(c, MOD_MAIN_BASE + FN_REVIVE, 3, actor, (uint64_t)0, (uint64_t)p->revive_buff[s]);
                combat.revive_fix_hp[s] = p->revive_hp[s];
                combat.revive_fix_ticks[s] = 15;
            }
            // A heal that arrives while the character fights is also the sign that it stands in the member's
            // healing field, the one heal a game sends tick after tick (mp_game_field_hit, mp_game_field_bit).
            if (known && d && d < 0x80000000u && fights) combat.field_inside[s] = now_ns | 1;
            // mp_hp_set raises the party's health and the battle actor's copy of it, which the battle and the lessons read.
            if (known && d && d < 0x80000000u && stats && hp > 0 && hp < max && !(st && status_has_row(st, 28)))
                mp_mate_hp_set(c, g, h, d < max - hp ? hp + d : max);
            if (new_cln && fights && st) {
                rt_call(c, MOD_MAIN_BASE + FN_AIL_CLEAR, 3, st, (uint64_t)6, (uint64_t)1);
            }
        }
        // Apply Buff/HoT grants cast by this peer onto our locally-owned characters (arts, field rings, Resonant Flag).
        if (!known || !fights) {
            seen->grant_last_seq = p->grants_n ? p->grants[p->grants_n - 1].seq : 0;
        }
        else {
            int first = 0;
            for (int j = 0; j < p->grants_n; j++) {
                if (p->grants[j].seq == seen->grant_last_seq) first = j + 1;
            }
            for (int j = first; j < p->grants_n; j++) {
                const MpGrant *gr = &p->grants[j];
                if (gr->target < MP_CHARS && v->party.owner[gr->target] == i) {
                    uint32_t body = mp_body_of(g, gr->target);
                    uint64_t actor = body ? mp_battle_actor(c, body) : 0;
                    uint64_t st = actor ? world_rd64(actor + 0x38) : 0;
                    uint8_t incap = 0;
                    if (st && plat_mem_read(st + ST_INCAP_OFF, &incap, 1) && (incap & 0x40)) {
                        if (combat.revive_fix_ticks[gr->target]) break;   // its revival is queued: the grant waits for it
                        st = 0;                                            // down: this grant lapses, later ones go on
                    }
                    if (st) status_apply_one(c, st, actor, &gr->st, 0, 1);
                }
                seen->grant_last_seq = gr->seq;
            }
        }
    }
}

static void place_mate_motion(Cpu *c, uint64_t g, uint32_t body, const MpPeer *peer, const MpMate *mate, uint64_t now_ns, int move, float alpha) {
    MpSmooth *sm = &combat.mate_sm[mate->slot];
    if (!move) {
        sm->target_ns = 0;
        combat.blend_pending[mate->slot] = 0;   // a chain attack stages the bodies itself: nothing to blend from
        combat.blend_ns[mate->slot] = 0;
        return;
    }
    mp_smooth_step(sm, mate->pos, mate->yaw, mate->mot_hash, peer->pose.baseline, peer->pose.sample_ms, peer->sample_ns, peer->ns, now_ns);
    // A short hand-over from the AI (MP_SHOW_AI to MP_SHOW_PEER): the body starts where the AI had it and the
    // difference to the member's place shrinks to nothing over MP_SHOW_BLEND_MS, so it glides there.
    int slot = mate->slot;
    float at[3] = {sm->pos[0], sm->pos[1], sm->pos[2]};
    if (combat.blend_pending[slot]) {
        for (int k = 0; k < 3; k++) combat.blend_off[slot][k] = combat.blend_from[slot][k] - sm->pos[k];
        combat.blend_pending[slot] = 0;
        combat.blend_ns[slot] = now_ns | 1;
    }
    if (combat.blend_ns[slot]) {
        float left = 1.0f - (float)mp_elapsed_ns(now_ns, combat.blend_ns[slot]) / (MP_SHOW_BLEND_MS * 1e6f);
        if (left <= 0.0f) combat.blend_ns[slot] = 0;
        else for (int k = 0; k < 3; k++) at[k] += combat.blend_off[slot][k] * left;
    }
    mp_entity_place(c, g, body, at, sm->yaw, alpha, 1);
}

static int newer_motion(const MpSmooth *sm, const MpPeer *peer) {
    return sm->target_ns && (peer->pose.baseline != sm->baseline || (int32_t)(peer->pose.sample_ms - sm->sample_ms) > 0);
}

// A followed body has its weapon drawn or sheathed as its member's pose says, in a battle and out of one, whatever
// this game's battle start or AI made of it: the side's flag (side +0x18, bit 4, what mp_anim_read sends) is compared
// every tick and set with the game's own setter when it differs, at most four times a second.
static void mirror_drawn(Cpu *c, uint64_t g, int slot, uint32_t body, int drawn) {
    uint64_t side = mp_side_of(c, g, body), now_ns = plat_now_ns();
    uint32_t flags = 0;
    combat.mate_drawn[slot] = (uint8_t)(1 + (drawn != 0));
    if (!side || !plat_mem_read(side + 0x18, &flags, 4) || ((flags & 0x10) != 0) == (drawn != 0)) return;
    if (combat.drawn_ns[slot] && mp_elapsed_ns(now_ns, combat.drawn_ns[slot]) < SEC_NS / 4) return;
    uint64_t beh = mp_component(c, mp_entity(c, g, body), TRANSFORM_TYPE);
    if (!beh) return;
    if (!combat.drawn_ns[slot] || mp_elapsed_ns(now_ns, combat.drawn_ns[slot]) > 5 * SEC_NS)
        rt_log("mp: %s's weapon is %s here as its player has it (this game had it %s)", mp_char_name(mp_mode_fr ? MP_MODE_FR : MP_MODE_BASE, slot),
               drawn ? "drawn" : "sheathed", drawn ? "sheathed" : "drawn");
    combat.drawn_ns[slot] = now_ns | 1;
    rt_call(c, MOD_MAIN_BASE + FN_DRAWN_SET, 2, beh, (uint64_t)(drawn != 0));
    rt_call(c, MOD_MAIN_BASE + FN_WEAPON_ATTACH, 2, beh, (uint64_t)1);
}

// The weapon state of the character in `slot` as the member who plays it reports it: 1 drawn, 0 sheathed, -1 when
// no member's pose moves that body here. A watcher's own pose sends this for the watched character.
int mp_mate_drawn(int slot) { return slot >= 0 && slot < MP_CHARS && combat.mate_drawn[slot] ? combat.mate_drawn[slot] - 1 : -1; }

static void animate_mate(Cpu *c, uint64_t g, uint32_t body, const MpMate *mate, int play, int fights) {
    int slot = mate->slot;
    MpAnimation *animation = &combat.mate_animation[slot];
    uint64_t object = rt_call(c, MOD_MAIN_BASE + FN_OBJ, 2, g + 0x208, (uint64_t)body);
    uint32_t state = 0;
    if (object && plat_mem_read(object + 0xb8, &state, sizeof state) && state == 5) {
        mp_anim_release(c, g, body, animation);
        return;
    }
    if (play && fights) {
        uint64_t actor = mp_battle_actor(c, body);
        plat_mutex_lock(&action_lock);
        RemoteAction remote = combat.remote_act[slot];
        plat_mutex_unlock(&action_lock);
        int reacting = actor && *(uint8_t *)(uintptr_t)(actor + 0x1e5);
        if (actor && !reacting && !(mate->mot_flags & (2 | MP_MATE_INCAP | MP_MATE_REACTION)) && remote.playing &&
            remote.issued_seq == mate->action.seq && mate->action.kind == remote.action.kind) {
            mp_anim_follow_combat(c, g, body, mate->mot_hash, mate->mot_time_q, MP_ANIM_ART, &combat.mate_sm[slot], animation);
            return;
        }
        play = actor && !reacting && *(uint8_t *)(uintptr_t)(actor + 0x3b7) == 2 && (mate->action.kind == 2 || (mate->mot_flags & MP_MATE_REACTION)) && !remote.pending;
        if (play) {
            mp_anim_follow_combat(c, g, body, mate->mot_hash, mate->mot_time_q, mate->move_speed_q, &combat.mate_sm[slot], animation);
            return;
        }
    }
    if (play) {
        mp_anim_apply(c, g, body, mate->mot_hash, mate->mot_time_q, mate->move_speed_q, mate->mot_flags & 1, &combat.mate_sm[slot], animation);
    }
    else if (animation->hash) {
        mp_anim_release(c, g, body, animation);
    }
}

static void apply_foe_motion(Cpu *c, uint64_t g, const MpPeer *peer, const MpPose *me, uint64_t now_ns);

void mp_mates_motion_apply(Cpu *c, uint64_t g, const MpView *view, const MpPose *me) {
    if (!combat.in_party_multi || sCombatWorld != g || me->map != combat.map) return;
    uint64_t now_ns = plat_now_ns();
    int field = !(me->flags & MP_POSE_BATTLE) && !mp_in_battle_now(g);
    for (int index = 0; index < view->peers_n; index++) {
        const MpPeer *peer = &view->peers[index];
        const MpPose *p = &peer->pose;
        if (p->map != me->map || p->event[0] || (p->flags & MP_POSE_PAUSED) || mp_pose_in_chain(p) || !mp_in_range(me->pos, p->pos)) continue;
        int holder = mp_party_find(&view->party, peer->name);
        if (holder < 0) continue;
        for (int jndex = 0; jndex < p->mates_n; jndex++) {
            const MpMate *mate = &p->mates[jndex];
            int slot = mate->slot;
            if (slot < 0 || slot >= MP_CHARS || !combat.led[slot].comp || !combat.mate_of[slot] || !newer_motion(&combat.mate_sm[slot], peer)) continue;
            if (view->party.owner[slot] != holder || !mp_name_eq(combat.mate_holder[slot], peer->name)) continue;
            if (view->party.mode == MP_MODE_BASE && !mp_link_pose_matches(slot, p)) continue;
            uint32_t body = mp_body_of(g, slot);
            if (!body || body != combat.led[slot].body || mp_component(c, mp_entity(c, g, body), TRANSFORM_TYPE) != combat.led[slot].comp) continue;
            place_mate_motion(c, g, body, peer, mate, now_ns, 1, -1);
            if (field && !(p->flags & MP_POSE_BATTLE)) animate_mate(c, g, body, mate, 1, 0);
            if ((me->flags & p->flags & MP_POSE_BATTLE) && remote_fighter(slot)) animate_mate(c, g, body, mate, 1, 1);
        }
        if ((me->flags & MP_POSE_BATTLE) && (p->flags & MP_POSE_BATTLE) && p->foes_n) apply_foe_motion(c, g, peer, me, now_ns);
    }
}

// Why no member's pose holds slot `s` of this game's party any more. While the member who plays a character is on
// this map and near (mp_show_near), the body stays at their place: in the field, in a battle only one of the two
// games is in, through their pause or lesson card (mp_mates_show, the waiting bodies). These are all the reasons
// left for the body to go back to this game's AI; mp_mates_release adds this game's own scenes and pauses.
static const char *gone_why(const MpView *v, const MpPose *me, int s) {
    int i = mp_me_in(&v->party), o = i >= 0 ? v->party.owner[s] : -1;
    if (i < 0) return "this player is in no party";
    if (o < 0) return "no member holds it";
    if (o == i) return "this player holds it now";
    for (int k = 0; k < v->peers_n; k++) {
        const MpPose *p = &v->peers[k].pose;
        if (!mp_name_eq(v->peers[k].name, v->party.m[o].name)) continue;
        if (p->map != me->map) return "its player is on another map";
        if (!mp_in_range(me->pos, p->pos)) return "its player is out of range";
        if (p->event[0]) return "its player is in a story scene for over 30 s";
        if (mp_pose_watches(p, mp_slot_of(p->chr))) return "its player only watches now";
        return "the game replaced its body";
    }
    return "its player is not on this map or offline";
}

// Counts what mp_mate_vitals_set found before its write and says it twice a battle: at the first frame in which this
// game's values were not the holder's, and as a sum when the battle ends. A sum with as many differing frames as
// frames means the game writes its own values back every frame; a few mean hits or poses between two frames.
static void vitals_seen(int mode, int slot, const char *holder, const MpMate *m, const MpVitalsWas *was, int fights) {
    __typeof__(combat.hp_seen[0]) *s = &combat.hp_seen[slot];
    const char *who = mp_char_name(mode, slot);
    if (s->fights && !fights && s->frames)
        rt_log("mp: health: %s (held by %s) in that battle: written in %u frames; before the write this game's battle copy was lower in %u, "
               "higher in %u (largest gap %u HP) and had another maximum in %u", who, holder, s->frames, s->low, s->high, s->gap, s->max);
    if (s->fights != (fights != 0)) memset(s, 0, sizeof *s);
    s->fights = fights != 0;
    if (!fights || !was->read) return;
    uint32_t hp = was->copy ? was->copy_hp : was->hp, max = was->copy ? was->copy_max : was->max;
    uint32_t gap = hp > m->hp ? hp - m->hp : m->hp - hp;
    s->frames++;
    s->low += hp < m->hp;
    s->high += hp > m->hp;
    s->max += m->max_hp && max != m->max_hp;
    if (gap > s->gap) s->gap = gap;
    if (!s->said && (gap || (m->max_hp && max != m->max_hp))) {
        s->said = 1;
        rt_log("mp: health: %s had %u of %u HP here (the party's stats %u of %u, %s) and %u of %u on the game of %s, in frame %u of this battle: "
               "the holder's written", who, hp, max, was->hp, was->max, was->copy ? "the battle copy read" : "no battle copy", m->hp, m->max_hp, holder, s->frames);
    }
}

static const char *show_state_name(int state) {
    static const char *const names[] = {"the AI's", "the AI's, fading out", "the member's, fading in", "the member's",
                                        "the member's, fading out", "the AI's, fading in"};
    return state >= 0 && state < (int)(sizeof names / sizeof *names) ? names[state] : "?";
}

// Another member's character is drawn at full opacity on this game, outside a hand-over fade (MpShow) of its body.
// Each tick every slot another member holds is checked (mp_fade_why) and what is wrong is put right where it is ours to
// put right: our channel left below 1 goes back to 1; a model that kept an older opacity is given the current one; a
// channel of the game's that holds the body of a member's pose part-faded, with no fade running, for
// MP_FADE_HELD_MS goes back to 1, as the member's own game decides whether the character shows. A fade the game runs and
// a body the game hides (0) stay the game's. At most one line per slot every MP_FADE_LOG_MS says who is drawn
// translucent, why and what was done. `skip`: slots this tick leaves to the game (a hidden Interlink half, a chain attack's stage).
static void fade_audit(Cpu *c, uint64_t g, const MpView *v, int me_idx, uint8_t skip) {
    if (me_idx < 0 || v->party.n < 2) return;
    uint64_t now_ns = plat_now_ns();
    for (int s = 0; s < mp_chars(v->party.mode); s++) {
        int holder = v->party.owner[s];
        uint32_t body = holder >= 0 && holder < v->party.n && holder != me_idx && !(skip >> s & 1) ? mp_body_of(g, s) : 0;
        uint64_t e = body && mp_alive(c, g, body) ? mp_entity(c, g, body) : 0;
        MpFadeRead f;
        if (!e || !mp_entity_fade_read(c, e, &f)) {
            combat.fade_held_ns[s] = 0;
            continue;
        }
        const MpShow *show = &combat.show[s];
        int ours = combat.show_body[s] == body, channel = -1;
        int why = mp_fade_why(f.ch, f.flags, f.animating, f.model, ours && mp_show_fading(show), &channel);
        // A model or a game channel that stays part-faded with no fade running is put right once that has lasted
        // MP_FADE_HELD_MS, so a writer of the game's that this audit does not know of is never fought every frame.
        int held = why == MP_FADE_LATCHED || (why == MP_FADE_GAME_HELD && ours && show->state == MP_SHOW_PEER && channel >= 0);
        if (!held) combat.fade_held_ns[s] = 0;
        else if (!combat.fade_held_ns[s]) combat.fade_held_ns[s] = now_ns | 1;
        // A body the game hides (Interlink, a member it keeps out of the field) is not drawn translucent: no line.
        if (why == MP_FADE_SOLID || why == MP_FADE_HANDOVER || why == MP_FADE_GAME_HIDES) continue;
        if (held && mp_elapsed_ns(now_ns, combat.fade_held_ns[s]) < MP_FADE_HELD_MS * 1000000ull) continue;
        const char *done = "left to the game";
        if (why == MP_FADE_LEFT) {
            mp_entity_fade_set(c, e, MP_FADE_OURS, 1.0f);
            done = "our channel set back to 1";
        }
        else if (why == MP_FADE_LATCHED) {
            mp_entity_fade_set(c, e, MP_FADE_OURS, f.ch[MP_FADE_OURS]);
            done = "the game told again, which gives the model the opacity the channels have";
        }
        else if (held) {
            mp_entity_fade_set(c, e, channel, 1.0f);
            done = "that channel set back to 1: the member's game decides whether the character shows";
        }
        if (held) combat.fade_held_ns[s] = 0;
        if (!mp_log_due(&combat.fade_said_ns[s], now_ns, MP_FADE_LOG_MS)) continue;
        float drawn = f.model >= 0.0f ? f.model : mp_fade_alpha(f.ch, f.flags);
        char at[16] = "";
        if (channel >= 0) snprintf(at, sizeof at, " (channel %d)", channel);
        rt_log("mp: %s (slot %d, %s's) is drawn at %.2f opacity here: %s%s; channels %.2f %.2f %.2f %.2f %.2f %.2f, "
               "model %.2f, flags %#x, fading %#x, body %s; %s",
               mp_char_name(v->party.mode, s), s, v->party.m[holder].name, drawn, mp_fade_why_text(why), at, f.ch[0], f.ch[1],
               f.ch[2], f.ch[3], f.ch[4], f.ch[5], f.model, f.flags, f.animating, ours ? show_state_name(show->state) : "the AI's", done);
    }
}

// The HP to write for a member's character on this game: the holder's, except that a game in no battle fells nobody.
// A character with 0 HP outside a battle lies down with the knock-out glow, and only a battle's end or a revive in a
// battle stands it up again; writing the holder's HP back once it is revived there raises the number and not the body.
// The watcher's game, which was in none of the party's fights, kept Lanz and Noah down with the glow after their
// holders' games had revived them (reported from run cont182, "Lanz fell on the game of Cal, 299 m away: down here
// too"). Out of battle such a character keeps this game's HP, or 1 if it has none.
static uint32_t mate_hp_here(Cpu *c, uint64_t g, uint32_t h, uint32_t hp, int fights) {
    if (hp || fights) return hp;
    uint32_t mine = mp_hp_get(c, g, h);
    return mine ? mine : 1;
}

// The health of the characters a member holds whose pose is out of range (farther than MP_SHOW_LEAVE_M on this map).
// mp_mates_show used to skip such a pose: the hold on each character ended and the body went back to this game's AI
// with whatever HP this game had. In run cont38, Ann's Noah fell on her game 156 m from Bea, and Bea's game had Noah
// fighting next to Bea at 886 of 886 HP while Bea's bot walked off to revive the Noah of Ann's pose. The holder's
// health is now written as for a near member (HP, maximum and the HP floor, mp_mate_vitals_set), so the character is
// down here while it is down on the holder's game. Only the body stays this game's: its AI moves it, and nothing of the
// pose places or fades it. A revive needs the holder's game: mp_heals_take takes a member's revive only in range.
static void mates_far_health(Cpu *c, uint64_t g, const MpView *v, const MpPose *me, const MpPose *p, const char *peer_name,
                             int holder, int spectating, int my_slot, int fights, uint8_t vitals[MP_CHARS]) {
    uint64_t now_ns = plat_now_ns();
    float far = sqrtf(mp_dist2(me->pos, p->pos));
    for (int j = 0; j < p->mates_n; j++) {
        const MpMate *m = &p->mates[j];
        if (m->slot >= MP_CHARS || v->party.owner[m->slot] != holder || (!spectating && m->slot == my_slot)) continue;
        uint32_t h = mp_member_of(g, m->slot);
        if (!h) continue;
        if (combat.hp_held[m->slot] && combat.hp_held[m->slot] != h) mp_mate_vitals_release(c, g, combat.hp_held[m->slot], &combat.hp_hold[m->slot]);
        // A character down in this game's battle stays down here while the battle lasts, even when its holder's game,
        // out of range, stands it up again: that game is no longer in this battle (its own game over put the member
        // back at a landmark, or a revive in a fight of its own), and a character standing far away would hold this
        // battle that the party lost. In run cont145 the whole party fell at (-835, -48, 555); Cal's game had its game
        // over first, and Ann's and Bea's games, given Lanz and Sena at full HP from 790 m away, stood in the battle
        // with every character of theirs down and no game over.
        uint32_t hp = mate_hp_here(c, g, h, m->hp, fights);
        if (fights && hp && !mp_hp_get(c, g, h)) {
            if (!combat.far_kept[m->slot])
                rt_log("mp: %s stands again on the game of %s, %.0f m away and out of this battle: down here until it ends",
                       mp_char_name(v->party.mode, m->slot), peer_name, far);
            combat.far_kept[m->slot] = 1;
            hp = 0;
        } else {
            combat.far_kept[m->slot] = 0;
        }
        MpVitalsWas was;
        mp_mate_vitals_set(c, g, h, hp, m->max_hp, &combat.hp_hold[m->slot], &was);
        vitals_seen(v->party.mode, m->slot, peer_name, m, &was, fights);
        combat.hp_held[m->slot] = h;
        vitals[m->slot] = 1;
        const char *who = mp_char_name(v->party.mode, m->slot);
        int fresh = !combat.far_ns[m->slot] || mp_elapsed_ns(now_ns, combat.far_ns[m->slot]) >= SEC_NS;
        if (fresh)
            rt_log("mp: %s's member %s is %.0f m away, out of range: this game's AI moves the character, with %u of %u HP as on "
                   "%s's game (this game had %u)", who, peer_name, far, m->hp, m->max_hp, peer_name, was.hp);
        else if (!m->hp && !combat.far_down[m->slot])
            rt_log("mp: %s fell on the game of %s, %.0f m away: %s", who, peer_name, far,
                   hp ? "this game is in no battle, so it stands here" : "down here too");
        else if (m->hp && combat.far_down[m->slot] && hp)
            rt_log("mp: %s stands again on the game of %s (%u of %u HP), %.0f m away: here too", who, peer_name, m->hp, m->max_hp, far);
        combat.far_ns[m->slot] = now_ns | 1;
        combat.far_down[m->slot] = m->hp == 0;
    }
}

// A member back at its landmark after a lost fight (mp_mates_show): per party index, its place at the last tick, when its
// characters were last seen all down in this game's battle, and when its place then jumped away.
#define LOST_HOLDERS 8
#define LOST_JUMP_M 20.0f                  // metres the place moves in one tick that is a jump, not a walk
#define LOST_DOWN_NS (20ull * SEC_NS)       // how soon after being seen down the jump must come
#define LOST_AWAY_NS (60ull * SEC_NS)       // how long the member counts as out of this battle after it
static struct { float pos[3]; uint32_t map; uint64_t down_ns, back_ns; } lost_back[LOST_HOLDERS];

void mp_mates_show(Cpu *c, uint64_t g, const MpView *v, MpPose *me, int watch) {
    uint8_t now[MP_CHARS] = {0}, skip = 0;
    uint8_t fighting_mates = 0, mates_up = 0;
    unsigned joint_members = 0;   // the party members whose games are in this game's battle
    char next_holder[MP_CHARS][MP_NAME] = {0};
    int i = mp_me_in(&v->party);
    uint64_t now_ns = plat_now_ns();
    // A roster that leaves this player no character makes them a watcher only once it has lasted (mp_watch_settled):
    // while a party forms, the character this player controls is not handed to a holder who has it for a moment.
    static uint64_t no_character_ns;
    int none = mp_watch_settled(&no_character_ns, i >= 0 && mp_party_pick(&v->party, i, 0) < 0, now_ns);
    int spectating = i >= 0 && (watch || none);
    int fights = (me->flags & MP_POSE_BATTLE) != 0, chain = mp_in_chain(), my_slot = mp_slot_of(me->chr);
    uint8_t stepped[MP_CHARS] = {0}, vitals[MP_CHARS] = {0};
    memset(combat.mate_drawn, 0, sizeof combat.mate_drawn);
    trail_step(me);
    combat.joint_n = 0;
    for (int k = 0; k < v->peers_n; k++) {
        const MpPose *p = &v->peers[k].pose;
        const char *peer_name = v->peers[k].name;
        int holder = mp_party_find(&v->party, peer_name);
        char *why = combat.joint_n < MP_SEEN ? combat.joint_why[combat.joint_n++] : NULL;
        if (holder < 0 || p->map != me->map) {
            if (why) snprintf(why, sizeof combat.joint_why[0], "%s: %s", peer_name, holder < 0 ? "not in the party" : "on another map");
            continue;
        }
        if (!mp_in_range(me->pos, p->pos)) {
            if (why) snprintf(why, sizeof combat.joint_why[0], "%s: out of range, %.0f m", peer_name, sqrtf(mp_dist2(me->pos, p->pos)));
            // Out of range the member's pose moves nothing here, and this game's AI walks the characters they hold with
            // this party. Their health stays the holder's (mp_mate_health_given): a character down on its holder's
            // game is down here too, not a fighter at full HP that this game's healers go to revive.
            if (mp_mate_health_given(me->map, p)) mates_far_health(c, g, v, me, p, peer_name, holder, spectating, my_slot, fights, vitals);
            continue;
        }
        int8_t matches[MP_FOES];
        // `joint`: both games are in the same battle, so the member's game decides what their characters do in it.
        // In a battle only one of the two is in, the member's characters are still shown at the member's place
        // (their place, clip and health), but they take no part in this game's battle rules.
        int scene = p->event[0] != 0;
        int joint = fights && !scene && (p->flags & (MP_POSE_BATTLE | MP_POSE_PAUSED)) == MP_POSE_BATTLE && match_foes(me, p, matches);
        // A member whose characters were all down in this battle and whose place then jumped away has lost it: its game
        // went back to its landmark (mp_game_retry_point), where they stand again. For LOST_AWAY_NS they count as out of
        // this battle, so that this game's own defeat follows (PARTY_DOWN_NS) when its characters are down too. In run
        // cont344 Cal's game lost first, went back 46 m and was in the fight again with Lanz and Sena up, and Ann's and
        // Bea's games, every character of theirs down, counted them as fighting on: only Dee's Hero fought, for minutes.
        if (holder < LOST_HOLDERS) {
            uint64_t t = plat_now_ns();
            if (lost_back[holder].down_ns && mp_elapsed_ns(t, lost_back[holder].down_ns) < LOST_DOWN_NS &&
                lost_back[holder].map == p->map && mp_dist2(lost_back[holder].pos, p->pos) > LOST_JUMP_M * LOST_JUMP_M) {
                lost_back[holder].back_ns = t;
                lost_back[holder].down_ns = 0;
                rt_log("mp: %s's characters were all down in this battle and their place jumped %.0f m: back at the landmark "
                       "after the defeat, out of this battle for %.0f s", peer_name, sqrtf(mp_dist2(lost_back[holder].pos, p->pos)),
                       LOST_AWAY_NS / 1e9);
            }
            memcpy(lost_back[holder].pos, p->pos, sizeof lost_back[holder].pos);
            lost_back[holder].map = p->map;
            if (joint && lost_back[holder].back_ns && mp_elapsed_ns(t, lost_back[holder].back_ns) < LOST_AWAY_NS) {
                joint = 0;
                if (why) {
                    snprintf(why, sizeof combat.joint_why[0], "%s: back at the landmark after the defeat", peer_name);
                    why = NULL;
                }
            }
            // Only a member holding a character whose health its pose counts can have them all down: a member who
            // holds only the Hero always reads 0 standing. In run cont378 Dee, holding only the Hero, was marked all
            // down in every tick of the battle against Z, and the move to the next scene after Z's defeat logged
            // "Dee's characters were all down ... out of this battle for 60 s" on Cal's game.
            if (joint && mp_party_counted(&v->party, holder) && !mp_party_standing(&v->party, holder, p)) lost_back[holder].down_ns = t;
        }
        int watches = mp_pose_watches(p, mp_slot_of(p->chr));
        if (joint) mates_up |= (uint8_t)mp_party_standing(&v->party, holder, p);
        // a member paused in its battle here (a menu) is still in it, with its characters
        if (joint || (fights && !scene && (p->flags & MP_POSE_BATTLE) && (p->flags & MP_POSE_PAUSED))) joint_members |= 1u << holder;
        if (why) {
            if (joint) snprintf(why, sizeof combat.joint_why[0], "%s: in this battle, standing %#x", peer_name, mp_party_standing(&v->party, holder, p));
            else snprintf(why, sizeof combat.joint_why[0], "%s: %s", peer_name, scene ? "in a scene" : !fights ? "this game is in no battle"
                          : !(p->flags & MP_POSE_BATTLE) ? "in no battle" : (p->flags & MP_POSE_PAUSED) ? "paused" : "fights other enemies");
        }
        for (int j = 0; j < (scene ? 0 : p->mates_n); j++) {
            const MpMate *m = &p->mates[j];
            if (v->party.owner[m->slot] != holder || (!spectating && m->slot == my_slot)) continue;
            uint32_t h = mp_member_of(g, m->slot);
            if (!h) continue;
            // The member's game alone decides the health of the characters it holds, whatever this game shows of
            // them: also while the body is still this game's AI's (the hand-over below), hidden or only waiting.
            if (combat.hp_held[m->slot] && combat.hp_held[m->slot] != h) mp_mate_vitals_release(c, g, combat.hp_held[m->slot], &combat.hp_hold[m->slot]);
            MpVitalsWas was;
            mp_mate_vitals_set(c, g, h, mate_hp_here(c, g, h, m->hp, fights), m->max_hp, &combat.hp_hold[m->slot], &was);
            vitals_seen(v->party.mode, m->slot, peer_name, m, &was, fights);
            combat.hp_held[m->slot] = h;
            vitals[m->slot] = 1;
            uint32_t body = mp_body_of(g, m->slot);
            // The Hero and a watcher's characters stay this game's AI's: the pose gives their health, statuses and
            // battle actions as before, and never a place, a clip or a fade.
            int ai_only = mp_show_ai_only(v->party.mode, m->slot, watches);
            int shown = MP_SHOW_PEER;
            float alpha = 1.0f;
            if (ai_only) {
                if (combat.show[m->slot].state != MP_SHOW_AI || combat.show_body[m->slot]) show_end(c, g, m->slot);
            }
            else {
            // The hand-over (MpShow): the member's pose takes the body only once the member is near enough, and
            // only through a blend or a fade. Until then, and while the body fades out for the way back, the slot
            // is not this member's here (`now` stays 0) and the loop below finishes its fade.
            MpShow *show = &combat.show[m->slot];
            if (stepped[m->slot]) continue;
            if (!mp_show_near(show->state == MP_SHOW_AI_OUT || mp_show_follows(show), mp_dist2(me->pos, p->pos))) continue;
            if (combat.show_body[m->slot] && combat.show_body[m->slot] != body) show_end(c, g, m->slot);
            float ai_pos[3] = {0}, ai_yaw = 0;
            int before = show->state;
            int placed = before == MP_SHOW_AI && mp_read_pos_yaw(c, g, body, ai_pos, &ai_yaw);
            float gap = placed ? sqrtf(mp_dist2(ai_pos, m->pos)) : 0.0f;
            shown = mp_show_step(show, 1, gap, now_ns);
            stepped[m->slot] = 1;
            combat.wait_ns[m->slot] = 0;
            if (shown != MP_SHOW_AI_OUT && !mp_show_follows(show)) continue;
            if (!mp_body_claim(body, peer_name)) continue;
            if (before == MP_SHOW_AI) {
                const char *who = mp_char_name(v->party.mode, m->slot);
                memcpy(combat.hold_pos[m->slot], ai_pos, sizeof ai_pos);
                combat.hold_yaw[m->slot] = ai_yaw;
                memcpy(combat.blend_from[m->slot], ai_pos, sizeof ai_pos);
                combat.blend_pending[m->slot] = shown == MP_SHOW_PEER && placed;
                if (shown == MP_SHOW_PEER) rt_log("mp: %s follows %s from here (%.1f m away, blended)", who, peer_name, gap);
                else rt_log("mp: %s fades out here and in at %s, %.0f m away", who, peer_name, gap);
            }
            combat.show_body[m->slot] = body;
            alpha = mp_show_alpha(show, now_ns);
            }
            int hidden = v->party.mode == MP_MODE_BASE && !mp_link_pose_matches(m->slot, p);
            if (hidden || chain || mp_pose_in_chain(p)) skip |= (uint8_t)(1u << m->slot);
            int same_holder = combat.mate_of[m->slot] && combat.mate_handle[m->slot] == h && combat.mate_body[m->slot] == body && mp_name_eq(combat.mate_holder[m->slot], peer_name);
            if (!same_holder) {
                forget_mate(c, g, m->slot);
                memset(&combat.mate_sm[m->slot], 0, sizeof combat.mate_sm[m->slot]);
                memset(combat.mate_grant_grace[m->slot], 0, sizeof combat.mate_grant_grace[m->slot]);
            }
            mute_collision(c, g, m->slot, !ai_only && !hidden && !(joint && (p->flags & MP_POSE_BATTLE)) ? body : 0);
            if (!hidden) {
                int peer_paused = (p->flags & MP_POSE_PAUSED) != 0;
                uint64_t comp = mp_component(c, mp_entity(c, g, body), TRANSFORM_TYPE);
                // Always zero local AI stick-push via push_hook (both field and battle) so local follower/battle AI
                // never fights our velocity-smoothed remote pose.
                combat.led[m->slot].comp = ai_only ? 0 : comp;
                combat.led[m->slot].body = body;
                int staged = chain || mp_pose_in_chain(p);
                if (ai_only) combat.mate_sm[m->slot].target_ns = 0;
                else if (shown == MP_SHOW_AI_OUT) {
                    // Still the AI's body: it stands where the AI left it (the push is off above) and fades out. The
                    // member's pose places it from MP_SHOW_PEER_IN on; the smoothing starts there, at that place.
                    combat.mate_sm[m->slot].target_ns = 0;
                    if (!staged) mp_entity_place(c, g, body, combat.hold_pos[m->slot], combat.hold_yaw[m->slot], alpha, 1);
                }
                else place_mate_motion(c, g, body, &v->peers[k], m, now_ns, !staged, alpha);
                if (staged && !ai_only) mp_entity_fade(c, mp_entity(c, g, body), alpha);
                if (!ai_only && !staged && mp_show_follows(&combat.show[m->slot])) mirror_drawn(c, g, m->slot, body, m->mot_flags & 1);
                // Field encounters wait on the native party AI even while another player drives this body.
                animate_mate(c, g, body, m, !ai_only && shown != MP_SHOW_AI_OUT && !peer_paused && !staged, joint || (p->flags & MP_POSE_BATTLE));
                if (joint && !staged) {
                    RemoteAction *remote = &combat.remote_act[m->slot];
                    int8_t form = v->party.mode == MP_MODE_BASE ? (int8_t)mp_pose_form(m->slot, p) : -1;
                    if (remote->form != form) *remote = (RemoteAction){0};
                    remote->form = form;
                    remote->handle = body;
                    remote->index = (uint8_t)m->slot;
                    remote->member = (uint8_t)holder;
                    observe_action(remote, m->action);
                }
                // Detect local Buff/HoT grants (including Resonant Flag & field rings), then mirror holder statuses.
                if (joint && !chain) {
                    uint64_t actor = mp_battle_actor(c, body);
                    uint64_t st = actor ? world_rd64(actor + 0x38) : 0;
                    if (st) {
                        if (combat.mate_snap[m->slot].valid) {
                            MpEffect cur_bh[MP_STATUS_MAX];
                            int cur_n = status_read_list(st, cur_bh, MP_STATUS_MAX, 0, 9 /*Buff|HoT*/);
                            const MateSnap *snap = &combat.mate_snap[m->slot];
                            for (int a = 0; a < cur_n; a++) {
                                // Ignore self-applied buffs & system/Interlink Invincible on remote bodies.
                                if (cur_bh[a].applier == (uint8_t)m->slot) continue;
                                if ((cur_bh[a].row == 12 || cur_bh[a].row == 19) && cur_bh[a].applier == 0xff) continue;
                                const MpEffect *prev = NULL;
                                for (int b = 0; b < snap->n; b++)
                                    if (snap->st[b].row == cur_bh[a].row) { prev = &snap->st[b]; break; }
                                int is_new = !prev ||
                                    (cur_bh[a].rem_q != 0xffffu && prev->rem_q != 0xffffu && cur_bh[a].rem_q > prev->rem_q + 5) ||
                                    ((cur_bh[a].row == 4 || cur_bh[a].row == 18 || cur_bh[a].row == 5 ||
                                      cur_bh[a].row == 15 || cur_bh[a].row == 16) && cur_bh[a].param0 > prev->param0) ||
                                    (cur_bh[a].row == 10 && cur_bh[a].param1 > prev->param1);
                                if (is_new) {
                                    grant_push(m->slot, &cur_bh[a], now_ns);
                                    combat.mate_grant_grace[m->slot][cur_bh[a].row] = now_ns + SEC_NS;
                                }
                            }
                        }
                        uint8_t fl89 = 0;
                        if (plat_mem_read(actor + 0x189, &fl89, 1)) {
                            uint8_t want_fl = (uint8_t)((fl89 & ~2u) | ((m->mot_flags & MP_MATE_INCAP) ? 2u : 0u));
                            if (want_fl != fl89) memcpy((void *)(uintptr_t)(actor + 0x189), &want_fl, 1);
                        }
                        status_mirror(c, st, actor, m->st, m->st_n, combat.mate_grant_grace[m->slot], now_ns);
                        combat.mate_snap[m->slot].n =
                            (uint8_t)status_read_list(st, combat.mate_snap[m->slot].st, MP_STATUS_MAX, 0, 9);
                        combat.mate_snap[m->slot].valid = 1;
                    }
                }
            } else {
                combat.remote_act[m->slot] = (RemoteAction){0};
                combat.led[m->slot].comp = 0;
                combat.mate_sm[m->slot].target_ns = 0;
                mp_anim_release(c, g, body, &combat.mate_animation[m->slot]);
                mp_entity_fade(c, mp_entity(c, g, body), 1);   // the game hides this body itself; no fade of ours stays on it
            }
            combat.mate_handle[m->slot] = h;
            combat.mate_body[m->slot] = body;
            now[m->slot] = 1;
            // The Hero is each game's own AI (mp_show_ai_only), so its holder's game decides nothing for it here: in run
            // cont288 the Hero waited for Dee's game, where it never drew its weapon, and dealt no damage on any game.
            if (joint && !(v->party.mode == MP_MODE_BASE && m->slot == 6)) fighting_mates |= (uint8_t)(1u << m->slot);
            snprintf(next_holder[m->slot], MP_NAME, "%s", peer_name);
        }
        // The waiting bodies: the member is near, but this pose has no place for a character that follows them (a
        // pause, a lesson card or a story scene of theirs sends none). The body stands where it was last seen, at
        // full opacity, with this game's AI kept off it (led), until the pose has it again. Only a story scene
        // ends the wait, after MP_SHOW_SCENE_MS: the body then goes back to this game's AI (the loop below).
        for (int s = 0; s < mp_chars(v->party.mode); s++) {
            MpShow *show = &combat.show[s];
            uint32_t body = combat.show_body[s];
            if (stepped[s] || now[s] || v->party.owner[s] != holder || !mp_show_follows(show)) continue;
            if (!body || body != mp_body_of(g, s) || !mp_show_near(1, mp_dist2(me->pos, p->pos))) continue;
            if (!combat.wait_ns[s]) combat.wait_ns[s] = now_ns | 1;
            if (!mp_show_waits(scene, mp_elapsed_ns(now_ns, combat.wait_ns[s]) / 1000000) || !mp_body_claim(body, peer_name)) continue;
            mp_show_step(show, 1, 0, now_ns);
            stepped[s] = now[s] = 1;
            combat.mate_sm[s].target_ns = 0;
            mp_anim_release(c, g, body, &combat.mate_animation[s]);
            mp_entity_fade(c, mp_entity(c, g, body), mp_show_alpha(show, now_ns));
            snprintf(next_holder[s], MP_NAME, "%s", peer_name);
        }
    }
    // A character no member's pose gave health to this tick has this game's own HP floor again.
    for (int s = 0; s < MP_CHARS; s++) {
        if (vitals[s] || !combat.hp_held[s]) continue;
        mp_mate_vitals_release(c, g, combat.hp_held[s], &combat.hp_hold[s]);
        combat.hp_held[s] = 0;
    }
    // The slots no member's pose holds this tick: the AI's, or on their way back to it.
    for (int s = 0; s < MP_CHARS; s++) {
        if (now[s]) continue;
        MpShow *show = &combat.show[s];
        uint32_t body = combat.show_body[s];
        int before = show->state;
        if (combat.mate_of[s]) forget_mate(c, g, s);
        if (body && (body != mp_body_of(g, s) || !mp_alive(c, g, body))) {   // the game replaced the body meanwhile
            show_end(c, g, s);
            body = 0;
        }
        if (!body) {
            // A slot that waits for its fade (MP_SHOW_AI, stepped above) keeps that state; any other has no body to
            // finish a hand-over on.
            if (before != MP_SHOW_AI) show_end(c, g, s);
            combat.led[s].comp = 0;
            continue;
        }
        float at[3] = {0}, yaw = 0;
        int placed = mp_read_pos_yaw(c, g, body, at, &yaw);
        float gap = placed ? sqrtf(mp_dist2(at, me->pos)) : 0.0f;
        int shown = stepped[s] ? before : mp_show_step(show, 0, gap, now_ns);
        float alpha = mp_show_alpha(show, now_ns);
        const char *who = mp_char_name(v->party.mode, s);
        if (shown == MP_SHOW_PEER_OUT && (placed || before == MP_SHOW_PEER_OUT) && mp_body_claim(body, "its fade")) {
            // Stands still where its member was last seen (led keeps the AI's push off) and fades out.
            if (before != MP_SHOW_PEER_OUT) {
                memcpy(combat.hold_pos[s], at, sizeof at);
                combat.hold_yaw[s] = yaw;
                rt_log("mp: %s's member is gone (%s): fades out %.0f m away and in with this party", who, gone_why(v, me, s), gap);
            }
            mp_entity_place(c, g, body, combat.hold_pos[s], combat.hold_yaw[s], alpha, 1);
            continue;
        }
        combat.led[s].comp = 0;
        combat.blend_pending[s] = 0;
        combat.blend_ns[s] = 0;
        if (shown == MP_SHOW_AI_IN && before == MP_SHOW_PEER_OUT) show_return(c, g, s, body, me, alpha);
        else if (shown == MP_SHOW_AI_IN || shown == MP_SHOW_AI_OUT) mp_entity_fade(c, mp_entity(c, g, body), alpha);
        else if (shown == MP_SHOW_AI) {
            if (before == MP_SHOW_PEER) rt_log("mp: %s's member is gone (%s): the local character walks back from %.1f m", who, gone_why(v, me, s), gap);
            mp_entity_fade(c, mp_entity(c, g, body), 1);
            combat.show_body[s] = 0;
        }
        else show_end(c, g, s);   // a hand-over that could not go on (no place read, a second mover): the AI's again
    }
    if (!chain) fade_audit(c, g, v, i, skip);
    memcpy(combat.mate_of, now, sizeof now);
    combat.fighting_mates = fighting_mates;
    combat.hero_ai = v->party.mode == MP_MODE_BASE;
    combat.mates_up = mates_up;
    if (mates_up) combat.mates_up_ns = now_ns;
    // Down only with a member's game in this battle and none of its characters standing: a watcher fighting alone sees no
    // member here at all, which is no defeat (run cont284: Dee's game lost a field fight the party had won).
    else if (fights && joint_members) combat.mates_down_ns = now_ns;
    combat.mine_up = i >= 0 && !spectating && fights ? mp_party_standing(&v->party, i, me) : 0;
    if (combat.mine_up) combat.mine_up_ns = now_ns;
    // The party is down when every character in this battle is: this player's own and those of the members whose games
    // are in it. A member out of range or in no battle here has characters this game's AI only walks, at the holder's
    // health, and they fight nothing here. In run cont148 Bea's Eunie and Taion were down for 18 minutes against t1662,
    // whose HP stood still, while Noah, Mio, Lanz and Sena stood at their holders' health 200 m away: no game over came.
    unsigned away = 0;
    for (int s = 0; s < MP_CHARS; s++) {
        int o = v->party.owner[s];
        if (o >= 0 && o != i && !(joint_members >> o & 1)) away |= 1u << s;
    }
    if (fights && mp_game_party_down(c, g, v->party.mode, away)) {
        if (!combat.party_down_ns) combat.party_down_ns = now_ns;
        combat.party_down_seen_ns = now_ns;
    } else {
        combat.party_down_ns = 0;
    }
    memcpy(combat.mate_holder, next_holder, sizeof next_holder);
}

// Whether another member still has a character standing in this game's battle. mp_mates_show finds them every world
// tick; a count older than a second (the world stopped ticking, the party is gone) no longer holds.
static int party_fights_on(void) {
    return mp_on && combat.in_party_multi && combat.mates_up && mp_elapsed_ns(plat_now_ns(), combat.mates_up_ns) < SEC_NS;
}

// Replaces the call of the battle system's defeat check (main+0x19d9c8; patches-upd.txt, main+0x19d87c) in its update
// (main+0x19d81c). The check returns 1 while a defeat is due and the update then counts its timer (system +0x58) down
// to the game over (main+0xd65ae8 with kind 1). It is due at once when nobody of the party stands (main+0x1f3260),
// and also while the controlled character is down and battle feature 13 is locked (main+0x19a4d4; it is at story
// point 1013, and is taken to be switching characters): after 1 s without another fighter, 1.5 s without a healer,
// 10 s (system +0x5c) otherwise. With that second rule a member whose character fell had a game over of its own, 10 s later, in the
// middle of the party's fight. While another member's character stands in this fight a due defeat is answered with
// no (the update then keeps its timer off), so the member stays in the battle, down, until a healer's player revives
// the character, the party wins or the last of them falls: every game then sees the whole party down (the holders'
// health is mirrored, mp_mates_show) and has its game over.
// A party whose playable characters are all down, with the hero alone standing, has lost too after PARTY_DOWN_NS: the
// game's check counts the hero as standing, and nobody plays a hero. In run cont123 every character of the party was
// down for more than 15 minutes against the Natural Selection enemy (level 32): on each game the hero fought alone and
// revived nobody, and the enemy's health went apart from game to game (60663 on Cal's, 77793 on Ann's), each game's
// hero hitting its own copy. Every game reads the same characters down (the holders' health is mirrored), so each
// has its game over at about the same time.
// The update counts the defeat down only from a timer the check itself sets (system +0x58, -1 while none runs: the
// update writes -1 after every "not due"), so a defeat due here also starts it, at PARTY_DOWN_TIMER seconds.
#define PARTY_DOWN_NS (8ull * SEC_NS)
#define PARTY_DOWN_TIMER 1.0f
// How long a watcher's fight found lost (mp_combat_watch_lost) keeps the defeat check due: longer than the
// PARTY_DOWN_TIMER count the check starts, so the defeat goes through.
#define WATCH_LOST_NS (5ull * SEC_NS)

// A watcher's game in a fight that no party member is in, at the party's own story point (mp_sync.c spectator_fight),
// loses it as the party's games lose theirs: the defeat check lets a defeat through for WATCH_LOST_NS, and the game-over
// jump takes it back to its landmark (mp_game_retry_point). Counting the enemies defeated there instead finished a
// story battle the party had lost: in run cont141, after the party's second wipe against Ethel and Cammuravi, Dee's game
// entered their battle on its own, counted both defeated, and the party's games followed its story past the battle.
void mp_combat_watch_lost(void) { combat.watch_lost_ns = plat_now_ns(); }

// Whether this game, in a battle, saw every playable character of the party down within the last `within` ns: a
// fight the party left then was lost by them, not won (mp_sync.c spectator_fight).
int mp_combat_party_lost_within(uint64_t within) {
    return combat.mates_down_ns && mp_elapsed_ns(plat_now_ns(), combat.mates_down_ns) < within;
}

// The FLD_EnemyData id of a story boss (mp_foe_category 1) in this game's own battle, or 0 when it has none.
uint32_t mp_combat_boss_fight(Cpu *c, uint64_t g) {
    Enemy enemies[ENEMY_MAX];
    int count = mp_enemies(g, enemies, ENEMY_MAX);
    for (int i = 0; i < count; i++)
        if (mp_actor_in_player_battle(mp_battle_actor(c, enemies[i].handle)) && mp_foe_category(g, enemies[i].type) == 1) return enemies[i].type;
    return 0;
}

static int watch_lost(uint64_t now) {
    return combat.watch_lost_ns && mp_elapsed_ns(now, combat.watch_lost_ns) < WATCH_LOST_NS;
}

void mp_game_defeat_check(Cpu *c) {
    uint64_t sys = c->x[0];
    if (!(rt_call(c, MOD_MAIN_BASE + 0x19d9c8, 2, c->x[0], c->x[1]) & 1)) {
        uint64_t now = plat_now_ns();
        int watch = mp_on && combat.in_party_multi && mp_game_spectating() && watch_lost(now);
        if (!watch && (!mp_on || !combat.in_party_multi || !combat.party_down_ns || party_fights_on() ||
                       mp_elapsed_ns(now, combat.party_down_seen_ns) >= SEC_NS || mp_elapsed_ns(now, combat.party_down_ns) < PARTY_DOWN_NS))
            return;
        static uint64_t said;
        if (mp_elapsed_ns(now, said) >= 30 * SEC_NS) {
            said = now;
            if (watch)
                rt_log("mp: this player only watches and no party member is in this game's fight, which is at the party's own "
                       "story point: the battle is lost here");
            else
                rt_log("mp: every playable character of the party has been down for %.0f s and only a hero stands: the battle "
                       "is lost here", mp_elapsed_ns(now, combat.party_down_ns) / 1e9);
        }
        combat.defeat_due_ns = now;
        float timer = 0;
        if (plat_mem_read(sys + 0x58, &timer, 4) && timer < 0) {
            timer = PARTY_DOWN_TIMER;
            memcpy((void *)(uintptr_t)(sys + 0x58), &timer, 4);
        }
        c->x[0] = 1;
        return;
    }
    // A watcher plays no character: its game has no defeat of its own while any playable character of the party stands.
    // In run cont125 Dee's game, watching Taion, had a game over each time the watch put it back in a battle where
    // Taion was down (the controlled character down: main+0x19a4d4), five in two minutes, while the other games still
    // fought on. The whole party down (PARTY_DOWN_NS) still ends its battle as everywhere.
    if (mp_on && combat.in_party_multi && mp_game_spectating()) {
        uint64_t now = plat_now_ns();
        int lost = watch_lost(now) || (combat.party_down_ns && mp_elapsed_ns(now, combat.party_down_seen_ns) < SEC_NS &&
                                       mp_elapsed_ns(now, combat.party_down_ns) >= PARTY_DOWN_NS);
        if (!lost) {
            static uint64_t said;
            if (mp_elapsed_ns(now, said) >= 30 * SEC_NS) {
                said = now;
                rt_log("mp: this player only watches: the game's defeat check is due here, and the party has a character "
                       "standing, so this game has no game over of its own");
            }
            c->x[0] = 0;
            return;
        }
        combat.defeat_due_ns = now;
        return;
    }
    // A defeat while this player's own characters stand is the game's check reading a battle they are not in yet. In
    // run cont348 the pack of Ann's battle joined Bea's game 22 m from her (mp: "it joins this game's battle"), and 5 s
    // later her game went back to its landmark with Eunie and Taion at full HP while the party fought on.
    if (mp_on && combat.in_party_multi && combat.mine_up && mp_elapsed_ns(plat_now_ns(), combat.mine_up_ns) < SEC_NS) {
        static uint64_t said;
        uint64_t now = plat_now_ns();
        if (mp_elapsed_ns(now, said) >= 30 * SEC_NS) {
            said = now;
            rt_log("mp: the game's defeat check is due while this player's own characters stand (slots %#x): no game over",
                   combat.mine_up);
        }
        c->x[0] = 0;
        return;
    }
    if (!party_fights_on()) {
        // A defeat in a party that nothing holds: said with what each member's fight was at the last world tick. In
        // run cont118 one member's game went back to its landmark 6 s after its controlled character fell, while the
        // other three fought on, and nothing in the logs said why the party's fight no longer held it.
        static uint64_t said;
        uint64_t now = plat_now_ns();
        combat.defeat_due_ns = now;
        if (mp_on && combat.in_party_multi && mp_elapsed_ns(now, said) >= 2 * SEC_NS) {
            said = now;
            char members[MP_SEEN * 68] = "";
            for (int k = 0; k < combat.joint_n; k++)
                snprintf(members + strlen(members), sizeof members - strlen(members), "%s%s", k ? "; " : "", combat.joint_why[k]);
            rt_log("mp: the game's defeat check is due and the party's fight does not hold it: members' characters standing %#x, "
                   "last seen %.1f s ago; members: %s", combat.mates_up,
                   combat.mates_up_ns ? mp_elapsed_ns(now, combat.mates_up_ns) / 1e9 : -1.0, members[0] ? members : "none seen");
        }
        return;
    }
    static uint64_t logged;
    uint64_t now = plat_now_ns();
    if (mp_elapsed_ns(now, logged) >= 30 * SEC_NS) {
        rt_log("mp: no game over for the character that is down: the party fights on (members' characters standing: slots %#x)", combat.mates_up);
        logged = now;
    }
    c->x[0] = 0;
}

// Runs after the two reads of the story battle's retry point (a MapJump row, u16 at +0xd8 of the game-over jump's
// owner; patches-upd.txt, main+0xd28138 and main+0xd28320, value in w8) in the jump a game over starts
// (main+0xd280ec). With a retry point the jump opens the Game Over menu (main+0xd283bc) and waits for the player:
// Retry jumps to that row and plays the battle's opening again (main+0xd28bc8), anything else goes to the last
// landmark. Members who answered differently, or at different times, had the story's battle started over in one game
// while the others stood at the landmark or still looked at the menu. In a party the retry point reads as none: every
// member's game goes back to its landmark, as after any other lost battle, and the battle starts again when the party
// walks back to it.
void mp_game_retry_point(Cpu *c) {
    if (!mp_on || !combat.in_party_multi) return;
    uint64_t now = plat_now_ns();
    combat.over_jump_ns = now;
    // Every jump back to the landmark in a party is said, with how long ago the battle's defeat check last let a
    // defeat through: a jump with no defeat due just before it comes from elsewhere (in run cont118, a member's game
    // jumped seconds after its characters fell off a ledge in the party's fight).
    static uint64_t jump_said;
    if (mp_elapsed_ns(now, jump_said) >= 5 * SEC_NS) {
        jump_said = now;
        double due = combat.defeat_due_ns ? mp_elapsed_ns(now, combat.defeat_due_ns) / 1e9 : -1.0;
        rt_log("mp: the game-over jump starts here (retry point %u); the defeat check last let a defeat through %s%.1f s ago; "
               "members' characters standing %#x, last seen %.1f s ago", (unsigned)(c->x[8] & 0xffff), due < 0 ? "never, " : "",
               due < 0 ? 0.0 : due, combat.mates_up, combat.mates_up_ns ? mp_elapsed_ns(now, combat.mates_up_ns) / 1e9 : -1.0);
    }
    if (!(c->x[8] & 0xffff)) return;
    static uint64_t logged;
    if (mp_elapsed_ns(now, logged) >= 5 * SEC_NS) {
        rt_log("mp: the party lost a story battle (retry point %u): back to the landmark with the party, without the Game Over menu", (unsigned)(c->x[8] & 0xffff));
        logged = now;
    }
    c->x[8] = 0;
}

// Replaces the two other calls that start a game over (main+0xd65ae8, which posts the request with its kind in w1):
// kind 3 from main+0xd4e2e8, when the controlled character touches one of the areas the field tests every tick
// (main+0xd4e040; another party character there is only put back, main+0xd22104), and kinds 5 and 6 from
// main+0x198ef0, which a battle's script flags start (battle +0x544 and +0x546, set through main+0x1a0c18). The
// battle's own defeat (kind 1, mp_game_defeat_check) is the third. The jump that follows reads the retry point only
// for kinds 1 and 6 (main+0xd28110), so a kind 3 or 5 jump says nothing in mp_game_retry_point. In run cont366 Ann's
// game went back to its landmark in the party's fight with Mio standing at 1 HP, and nothing in its log said why:
// Bea's and Cal's games, whose characters were all down, then saw Ann out of range, not in their battle, and lost
// it 8 s later (PARTY_DOWN_NS), while Ann's had no defeat. The request still goes through: a character in such an
// area cannot be kept there. In a party it is said, with the fight it ends.
void mp_game_over_request(Cpu *c) {
    if (mp_on && combat.in_party_multi) {
        static uint64_t said;
        uint64_t now = plat_now_ns();
        combat.over_jump_ns = now;
        if (mp_elapsed_ns(now, said) >= 5 * SEC_NS) {
            said = now;
            rt_log("mp: a game over of kind %u starts here outside the battle's defeat check (main+%#llx): this "
                   "player's characters standing %#x, last seen %.1f s ago; members' characters standing %#x, last "
                   "seen %.1f s ago; the game-over jump goes back to the landmark", (unsigned)c->x[1],
                   (unsigned long long)(c->x[30] - 4 - MOD_MAIN_BASE), combat.mine_up,
                   combat.mine_up_ns ? mp_elapsed_ns(now, combat.mine_up_ns) / 1e9 : -1.0, combat.mates_up,
                   combat.mates_up_ns ? mp_elapsed_ns(now, combat.mates_up_ns) / 1e9 : -1.0);
        }
    }
    rt_call(c, MOD_MAIN_BASE + 0xd65ae8, 2, c->x[0], c->x[1]);
}

// The game-over jump, said from its request to the state it goes to. Every game over (the battle's defeat, a field
// area, a battle's script) posts a message that main+0xd5dba0 handles: it builds the jump request on its stack (mode 2
// at +0, the target map at +4, the kind at +0x54, flags at +0x74), with the target taken from the save's last landmark
// (main+0x30b63c into its frame's -0x30) when that landmark is inside the landmark table's range (main+0x2c1f48 and
// main+0x2c1f54 on the table main+0x2cbc20 gives for 0xf0), and makes the jump object with main+0xd2569c (request +0
// to object +0x70, +0x54 to +0xc4, +0x74 to +0xe4). The jump's first state (main+0xd280ec) goes to the Game Over menu
// (main+0xd283bc; for kind 6 it takes the retry point at once, main+0xd28bc8) when the mode is 2, the kind 1 or 6 and
// the retry point set, else to main+0xd285ec, which goes to the map-load state (main+0xd26590, which every jump that
// loads a map ends in, Skip Travel and a save's load too) when the mode is 3, 4 or 6, the target is 0, +0xe4 bit 7 is
// set or the target is not the current map, and back to the landmark (main+0xd29194) otherwise; mode 5 can go to
// main+0xd28d2c. Both store the next state at object +0x58 (main+0xd28174 and main+0xd287a4), which the hooks below
// see. A game over can also skip this jump and reload the story checkpoint (mp_game_over_dispatch). In run cont371
// three games of a wiped party read map 0 for over a minute while the fourth went back to its landmark; in cont373
// the same loss showed that those three had reloaded the checkpoint.
static struct {
    uint64_t obj;          // the last game-over jump object, 0 none
    uint64_t ns;           // when it was made
    uint64_t title_ns;     // when a game over went to the title scene to reload the story checkpoint, 0 not
    uint32_t map;          // the map this game was on then
    int compared;          // the members' places were said after it
} over_jump;

static const char *jump_state_name(uint64_t fn) {
    switch (fn - MOD_MAIN_BASE) {
    case 0xd283bc: return "the Game Over menu (main+0xd283bc)";
    case 0xd285ec: return "the jump's landmark-or-map-load choice (main+0xd285ec)";
    case 0xd26590: return "the map-load state (main+0xd26590)";
    case 0xd28d2c: return "the mode-5 state (main+0xd28d2c)";
    case 0xd29194: return "the jump back to the landmark (main+0xd29194)";
    }
    return NULL;
}

// Replaces the bl to main+0xd2569c in main+0xd5dba0 (x0: the new object, x1: the request on the caller's stack).
void mp_game_over_jump(Cpu *c) {
    uint64_t req = c->x[1], fp = c->x[29];
    uint32_t mode = *(uint32_t *)(uintptr_t)req, target = *(uint32_t *)(uintptr_t)(req + 4);
    uint32_t kind = *(uint32_t *)(uintptr_t)(req + 0x54), req_flags = *(uint32_t *)(uintptr_t)(req + 0x74);
    uint16_t landmark = *(uint16_t *)(uintptr_t)(fp - 0x30);
    uint64_t game = *(uint64_t *)(uintptr_t)(fp + 0x18), obj = c->x[0];
    c->x[0] = rt_call(c, MOD_MAIN_BASE + 0xd2569c, 2, obj, req);
    int32_t lo = 0, hi = -1;
    uint64_t table = rt_call(c, MOD_MAIN_BASE + 0x2cbc20, 2, rt_call(c, MOD_MAIN_BASE + 0x2fa56c, 1, game), (uint64_t)0xf0);
    uint64_t range = table ? world_rd64(table + 0x18) : 0;
    if (range) {
        uint32_t n = 0;
        plat_mem_read(range + 0x10, &lo, 4);
        plat_mem_read(range + 0xc, &n, 4);
        hi = lo + (int32_t)n - 1;
    }
    uint32_t map = 0;
    uint64_t now_map = rt_call(c, MOD_MAIN_BASE + 0xe8a178, 1, fp + 0x18);
    if (now_map) plat_mem_read(now_map + 0x10, &map, 4);
    uint32_t flags = 0, flags2 = 0;
    uint16_t retry = 0;
    plat_mem_read(obj + 0xe4, &flags, 4);
    plat_mem_read(obj + 0x154, &flags2, 4);
    uint64_t story = world_rd64(obj + 0x18);
    if (story) plat_mem_read(story + 0x80 + 0x58, &retry, 2);
    uint64_t now = plat_now_ns();
    over_jump.obj = obj;
    over_jump.ns = now;
    over_jump.title_ns = 0;
    over_jump.map = map;
    over_jump.compared = 0;
    int menu = mode == 2 && (kind == 1 || kind == 6) && retry;
    int title = (mode < 7 && ((1u << mode) & 0x58)) || !target || (flags & 0x80) || target != map;
    rt_log("mp: a game-over jump is asked (kind %u, mode %u, target map %u, flags %#x/%#x, request flags %#x): retry point "
           "%u; the save's last landmark %u is %s the landmark table's range %d..%d; this game is on map %u; it should go "
           "%s", kind, mode, target, flags, flags2, req_flags, retry, landmark,
           (int32_t)landmark >= lo && (int32_t)landmark <= hi ? "inside" : "outside", lo, hi, map,
           menu ? (kind == 6 ? "to the Game Over menu, which takes the retry point at once" : "to the Game Over menu")
                : title ? (mode == 5 ? "to the map load, unless mode 5's own target is this map" : "to the map load")
                : "back to the landmark");
    if (mp_on && combat.in_party_multi)
        rt_log("mp: the game-over jump's party: this player's characters standing %#x, last seen %.1f s ago; members' "
               "characters standing %#x, last seen %.1f s ago", combat.mine_up,
               combat.mine_up_ns ? mp_elapsed_ns(now, combat.mine_up_ns) / 1e9 : -1.0, combat.mates_up,
               combat.mates_up_ns ? mp_elapsed_ns(now, combat.mates_up_ns) / 1e9 : -1.0);
}

// Runs after the store of the next state, stp x8, xzr, [x19, #0x58], at main+0xd28174 (the jump's first state) and
// main+0xd287a4 (its landmark-or-map-load choice); x19 is the jump object, x8 the state's code. It only reads. Other
// jumps (Skip Travel, a story jump, a save's load) use the same states and are not said.
void mp_game_over_next(Cpu *c) {
    uint64_t obj = c->x[19], next = c->x[8];
    const char *name = jump_state_name(next);
    if (obj != over_jump.obj || !over_jump.obj) return;
    uint32_t mode = 0, target = 0, kind = 0, flags = 0, flags2 = 0;
    plat_mem_read(obj + 0x70, &mode, 4);
    plat_mem_read(obj + 0x74, &target, 4);
    plat_mem_read(obj + 0xc4, &kind, 4);
    plat_mem_read(obj + 0xe4, &flags, 4);
    plat_mem_read(obj + 0x154, &flags2, 4);
    char unknown[32];
    if (!name) {
        snprintf(unknown, sizeof unknown, "main+%#llx", (unsigned long long)(next - MOD_MAIN_BASE));
        name = unknown;
    }
    rt_log("mp: the game-over jump goes to %s (main+%#llx; kind %u, mode %u, target map %u, flags %#x/%#x)", name,
           (unsigned long long)(c->x[30] - 4 - MOD_MAIN_BASE), kind, mode, target, flags, flags2);
}

// After a game over went to the title scene to reload the story checkpoint in a party, the members' places once it has
// settled (mp_game.c, a game that reads no map): a member whose game still sends a place on a map went elsewhere.
void mp_game_over_follow(void) {
    if (!over_jump.title_ns || over_jump.compared || !mp_on) return;
    uint64_t now = plat_now_ns();
    if (mp_elapsed_ns(now, over_jump.title_ns) < 10 * SEC_NS) return;
    over_jump.compared = 1;
    static MpView v;
    mp_client_view(&v);
    if (v.party.n < 2) return;
    char line[512];
    int len = 0, elsewhere = 0, me = mp_me_in(&v.party);
    for (int i = 0; i < v.party.n && len < (int)sizeof line - 1; i++) {
        const char *who = v.party.m[i].name;
        if (i == me) continue;
        const MpPeer *p = NULL;
        for (int k = 0; k < v.peers_n; k++)
            if (mp_name_eq(v.peers[k].name, who)) p = &v.peers[k];
        if (p && p->pose.map && mp_elapsed_ns(now, p->ns) < MP_PEER_NS) {
            elsewhere = 1;
            len += snprintf(line + len, sizeof line - len, "; %s%s is on map %u (place %.0f %.0f %.0f)", who,
                            i == 0 ? " (the leader)" : "", p->pose.map, p->pose.pos[0], p->pose.pos[1], p->pose.pos[2]);
        } else {
            len += snprintf(line + len, sizeof line - len, "; %s%s sends no place", who, i == 0 ? " (the leader)" : "");
        }
    }
    rt_log("mp: this game went to the title scene to reload the story checkpoint %.0f s ago from map %u%s%s",
           mp_elapsed_ns(now, over_jump.title_ns) / 1e9,
           over_jump.map, elsewhere ? ", while other games of the party are on a map" : "", line);
}

// The story checkpoint. A field event's script command (main+0x42198c through main+0xd66ce4) takes a copy of the whole
// save in memory (main+0xd155c8, kept at the story component's +0x80 +0x60; the component is the one main+0xe8a264
// finds) when the event is the one main+0xd66ce4 names (main+0x14bd88e, fev07330010: the walk up to the final
// battles). Every game over posts the message that main+0xd19ce4 dispatches. With that copy held, and game state
// +0xe8 bit 24 clear (main+0xd65cfc), the dispatcher skips the game-over handler (main+0xd5daf4, main+0xd5dba0) and
// starts the checkpoint's reload (main+0xd668f8). That reload goes through the title scene (map 51, main+0xd359e4),
// where the player presses a button, and loads the copy (a mode 3 jump to its map, main+0xd2569c), so the party is
// back before the battle. Without the copy, the game over goes back to the landmark. In run cont373 Ann's, Bea's and
// Dee's games had played fev07330010 and lost to Z∞ this way. Cal's game was in a battle when Ann's played it
// (mp_game.c battle_end_for_scene) and caught up past it, so it held no copy, went back to its landmark and fought
// on alone.
#define CHECKPOINT_EVENT 0x14bd88eull      // main: the event name main+0xd66ce4 compares (strcmp at main+0xd66d0c)
#define STORY_COMPONENT 0x1b517e8ull       // GOT slot: the story component's index (main+0xe8a264)
#define CHECKPOINT_SETTLE_NS (3ull * SEC_NS)
#define CHECKPOINT_NAME() ((const char *)(uintptr_t)(MOD_MAIN_BASE + CHECKPOINT_EVENT))
static uint32_t checkpoint_map;            // this game's map at its last party tick (mp_checkpoint_follow)
static void checkpoint_reload_note(uint64_t g);

static uint64_t checkpoint_sub(uint64_t g) {
    uint64_t comp = mp_game_system(g, STORY_COMPONENT);
    return comp ? comp + 0x80 : 0;
}

// Replaces the bl to main+0xd68b20 (a checkpoint copy is held) at main+0xd19d1c, in the game-over branch of the
// message dispatch: x0 is the game's holder, x20 the message (its kind at +0xc). It says which way this game over goes.
void mp_game_over_dispatch(Cpu *c) {
    uint64_t holder = c->x[0];
    uint32_t kind = *(uint32_t *)(uintptr_t)(c->x[20] + 0xc);
    uint64_t held = rt_call(c, MOD_MAIN_BASE + 0xd68b20, 1, holder) & 1;
    uint64_t bit24 = held ? rt_call(c, MOD_MAIN_BASE + 0xd65cfc, 1, holder) & 1 : 0;
    c->x[0] = held;
    uint64_t now = plat_now_ns();
    if (held && !bit24) {
        uint64_t game = holder ? world_rd64(holder) : 0;
        if (game) checkpoint_reload_note(game);
        over_jump.title_ns = now;
        over_jump.compared = 0;
        over_jump.map = checkpoint_map;
    }
    rt_log("mp: a game over of kind %u: this game %s the story checkpoint (%s); it %s", kind, held ? "holds" : "does not hold",
           CHECKPOINT_NAME(), held && !bit24 ? "goes to the title scene and reloads the checkpoint (main+0xd668f8)"
           : held ? "has game state +0xe8 bit 24 set, so the game-over handler takes it (main+0xd5daf4)"
           : "goes to the game-over handler (main+0xd5daf4), which goes back to the landmark or to the Game Over menu");
}

// Replaces the bl to main+0xd668f8 (the checkpoint's reload) at main+0xd1ddd8 (the step that restores the checkpoint's
// flags, made by a quest's action at main+0x442f58) and main+0xd26574 (the end of a jump whose +0x155 bit 2 is set).
void mp_checkpoint_reload(Cpu *c) {
    uint64_t game = c->x[0] ? world_rd64(c->x[0]) : 0;
    if (game) checkpoint_reload_note(game);
    rt_log("mp: this game goes to the title scene to reload the story checkpoint (main+%#llx)",
           (unsigned long long)(c->x[30] - 4 - MOD_MAIN_BASE));
    rt_call(c, MOD_MAIN_BASE + 0xd668f8, 1, c->x[0]);
}

// In a party, a member's game playing the checkpoint event while this game does not play it: once this game is out
// of battle and plays no event, it takes the copy as the event's script command would have. A game that holds one
// already, from the event or from earlier, is left as it is. The copy holds the place this game stands at when it is
// taken, not the event's: in run cont374 Cal's game took it late, away from the event, and its reload put Cal 580 m
// from the party, which reloaded at the event's place, and into a field fight there. So the member's place while its
// game played the event is kept, and after a reload of a copy taken here this game goes by Skip Travel to the
// landmark nearest that place when it stands farther than TAG_RANGE from it on that map.
#define CHECKPOINT_PLACE_WAIT_NS (3ull * SEC_NS)       // the reloaded map read this long before the move
#define CHECKPOINT_PLACE_GIVE_UP_NS (120ull * SEC_NS)  // no move after a reload this long ago
static struct {
    uint64_t copy;          // the copy this game took late (its address at the story component +0x80 +0x60), 0 none
    float place[3];         // where the member's game played the event
    uint32_t place_map;
    char member[MP_NAME];
    uint64_t reload_ns;     // when a reload of that copy started, 0 none pending
    uint64_t map_ns;        // since when this game has read the place's map after it
    int waiting_said;
} late;

// Called when this game reloads the checkpoint (mp_game_over_dispatch, mp_checkpoint_reload): a copy taken late here
// is followed by the move to the event's place.
static void checkpoint_reload_note(uint64_t g) {
    uint64_t sub = checkpoint_sub(g), copy = sub ? world_rd64(sub + 0x60) : 0;
    if (!late.copy || copy != late.copy) return;
    late.copy = 0;
    late.reload_ns = plat_now_ns();
    late.map_ns = 0;
    late.waiting_said = 0;
    rt_log("mp: the checkpoint this game reloads was taken here late, away from %s's place for the event (map %u, "
           "%.0f %.0f %.0f): once reloaded, this game goes there", late.member, late.place_map, late.place[0],
           late.place[1], late.place[2]);
}

static void checkpoint_place(Cpu *c, uint64_t g, const MpPose *me, uint64_t now_ns) {
    if (!late.reload_ns) return;
    if (mp_elapsed_ns(now_ns, late.reload_ns) > CHECKPOINT_PLACE_GIVE_UP_NS) {
        rt_log("mp: no move to the event's place %.0f s after the checkpoint's reload: this game stays where it is",
               mp_elapsed_ns(now_ns, late.reload_ns) / 1e9);
        late.reload_ns = 0;
        return;
    }
    if (me->map != late.place_map) {
        late.map_ns = 0;
        return;
    }
    if (!late.map_ns) late.map_ns = now_ns;
    if (mp_elapsed_ns(now_ns, late.map_ns) < CHECKPOINT_PLACE_WAIT_NS || world_event()) return;
    float far = sqrtf(mp_dist2(me->pos, late.place));
    if (far <= TAG_RANGE) {
        rt_log("mp: after the checkpoint's reload this game stands %.0f m from %s's place for the event: no move", far, late.member);
        late.reload_ns = 0;
        return;
    }
    if (me->flags & MP_POSE_BATTLE) {
        if (!late.waiting_said)
            rt_log("mp: after the checkpoint's reload this game stands %.0f m from %s's place for the event, in a battle: "
                   "the move waits for its end", far, late.member);
        late.waiting_said = 1;
        return;
    }
    late.reload_ns = 0;
    int moved = mp_game_jump_near(c, g, late.place_map, late.place);
    rt_log("mp: after the checkpoint's reload this game stands %.0f m from %s's place for the event (map %u, %.0f %.0f "
           "%.0f): %s", far, late.member, late.place_map, late.place[0], late.place[1], late.place[2],
           moved ? "Skip Travel to the landmark nearest it" : "the map has no landmark to go to, so it stays");
}

void mp_checkpoint_follow(Cpu *c, uint64_t g, const MpView *v, const MpPose *me, uint64_t now_ns) {
    static int due;
    static uint64_t seen_ns;
    if (me->map) checkpoint_map = me->map;
    checkpoint_place(c, g, me, now_ns);
    if (v->party.n < 2 || mp_me_in(&v->party) < 0) {
        due = 0;
        return;
    }
    const char *name = CHECKPOINT_NAME();
    uint64_t sub = checkpoint_sub(g);
    if (!sub || !name[0]) return;
    int here = !strcmp(me->event, name);
    if (here) late.copy = 0;   // the event's own command takes the copy here, at the event's place
    for (int k = 0; k < v->peers_n && !here; k++) {
        const MpPose *p = &v->peers[k].pose;
        if (mp_party_find(&v->party, v->peers[k].name) < 0 || strcmp(p->event, name)) continue;
        if (!due) {
            due = 1;
            snprintf(late.member, sizeof late.member, "%s", v->peers[k].name);
        }
        if (mp_name_eq(v->peers[k].name, late.member) && p->map) {
            memcpy(late.place, p->pos, sizeof late.place);
            late.place_map = p->map;
        }
        seen_ns = now_ns;
    }
    if (here || world_rd64(sub + 0x60)) {
        due = 0;
        return;
    }
    if (!due || (me->flags & MP_POSE_BATTLE) || world_event() || mp_elapsed_ns(now_ns, seen_ns) < CHECKPOINT_SETTLE_NS) return;
    due = 0;
    rt_call(c, MOD_MAIN_BASE + 0xd155c8, 1, sub);
    late.copy = late.place_map ? world_rd64(sub + 0x60) : 0;
    rt_log("mp: %s's game played %s, which takes the story checkpoint, and this game did not: it takes the checkpoint "
           "now (%s), so a game over before the final battles reloads it here too; the copy holds this game's place, "
           "%.0f m from %s's for the event, which a reload of it goes to", late.member, name,
           late.copy ? "held" : "not taken", late.place_map ? sqrtf(mp_dist2(me->pos, late.place)) : -1.0f, late.member);
}

// When the defeat check last let a defeat through and when a game-over jump last started, 0 for never (mp_game.c, a
// game that reads no map).
void mp_combat_defeat_times(uint64_t *due_ns, uint64_t *jump_ns) {
    *due_ns = combat.defeat_due_ns;
    *jump_ns = combat.over_jump_ns;
}

void mp_support_read(MpPose *me) {
    uint64_t now_ns = plat_now_ns();
    memcpy(me->healed, combat.healed, sizeof combat.healed);
    memcpy(me->revive_seq, combat.revive_seq, sizeof combat.revive_seq);
    memcpy(me->revive_hp, combat.revive_hp, sizeof combat.revive_hp);
    memcpy(me->revive_buff, combat.revive_buff, sizeof combat.revive_buff);
    memcpy(me->cleanse_seq, combat.cleanse_seq, sizeof combat.cleanse_seq);
    int gn = 0;
    for (int k = 0; k < combat.out_grants_n; k++) {
        if (mp_elapsed_ns(now_ns, combat.out_grants[k].at_ns) < 1500000000ull) {
            combat.out_grants[gn] = combat.out_grants[k];
            me->grants[gn] = combat.out_grants[k].g;
            gn++;
        }
    }
    combat.out_grants_n = gn;
    me->grants_n = (uint8_t)gn;
}

// ---- interlinks and chain attacks

int mp_fused(int pair, uint64_t* at) {
    *at = 0;
    if (__atomic_load_n(&mp_mode_fr, __ATOMIC_ACQUIRE) || (unsigned)pair >= 3) return -1;
    uint64_t links = world_rd64(world_rd64(MOD_MAIN_BASE + LINKS));
    if (links) *at = links + pair * LINK;
    uint32_t body = 0;
    if (!*at || !plat_mem_read(*at + LINK_BODY, &body, sizeof body) || !body) return -1;
    int half = __atomic_load_n(&sLinkHolder[pair], __ATOMIC_ACQUIRE);
    if (!half) half = *(uint8_t*)(uintptr_t)(*at + LINK_LEAD);
    return half == 1 || half == 2 ? pair * 2 + half - 1 : -1;
}

int mp_link_form(int slot) {
    if ((unsigned)slot >= 6) return 0;
    uint64_t at;
    int holder = mp_fused(slot / 2, &at);
    if (!at) return 0;
    const uint8_t* record = (const uint8_t*)(uintptr_t)at;
    if (record[LINK_STEP] || (holder >= 0 && holder != slot)) return -1;
    return holder < 0 ? 0 : record[LINK_FORM];
}

int mp_link_pose_matches(int slot, const MpPose* pose) {
    int form = mp_link_form(slot);
    return form >= 0 && form == mp_pose_form(slot, pose);
}

static void mirror_link_form(Cpu* c, uint8_t* record, int form) {
    if (record[LINK_STEP] || record[LINK_FORM] == form) return;
    uint32_t body;
    memcpy(&body, record + LINK_BODY, sizeof body);
    uint64_t actor = mp_battle_actor(c, body);
    if (actor && (rt_call(c, MOD_MAIN_BASE + FN_LINK_SWAP_OK, 1, actor) & 1)) {
        // Same request as the native form switch (main+22cbd0); XC3 keeps the heat and replaces the body.
        record[LINK_LEAD] = (uint8_t)form;
        record[LINK_STEP] = LINK_SWAP;
        record[LINK_HOW] = 0;
    }
}

static uint8_t link_heat(const uint8_t* record) {
    float current, maximum;
    memcpy(&current, record + LINK_HEAT, sizeof current);
    memcpy(&maximum, record + LINK_HEAT + 4, sizeof maximum);
    if (!(maximum > 0.0f) || !(current > 0.0f)) return 0;
    if (record[LINK_OVERHEAT] && record[LINK_STEP] >= 100 && current >= maximum) return 255;
    return (uint8_t)fminf(254.0f, floorf(255.0f * fminf(current / maximum, 1.0f) + 0.5f));
}

void mp_link_release_check(Cpu* c) {
    uint64_t pair = c->x[22];
    if (pair < 3 && __atomic_load_n(&sMirroredHeat[pair], __ATOMIC_ACQUIRE)) c->x[8] = 1;
}

// The battle control switches of the Interlink steps (main+0x22b0c4, with the pair's record in x19), at main+0x22bb08,
// +0x22bedc and +0x22c47c, each taken when an actor of the pair has bit 16 of its flag word (+0x185), which every party
// character has: to the fused body, and back to a character of the pair. The one at +0x22bedc runs every frame of the
// release at a battle's end (run cont79: about 70 frames). In the single-player game only the player Interlinks, so a
// switch never takes control from another character. A member's Interlink mirrored here (mp_links_share) is not this
// game's player's, and the switch handed this game control of that member's characters: in run cont77 Ann's game
// controlled Cal's Lanz for 5 to 8 s, at a fight's end and through a scene, until own_characters switched back; in
// cont78 Bea's game lost control so six times. So a switch runs only while this game controls one of the pair's
// characters or their fused body: its own Interlink, or the pair a watcher watches. Said once a pair's Interlink.
static int link_switch_kept(uint64_t record, int mine, int* pair_out) {
    uint64_t links = world_rd64(world_rd64(MOD_MAIN_BASE + LINKS));
    int pair = links && record >= links && (record - links) % LINK == 0 ? (int)((record - links) / LINK) : -1;
    *pair_out = pair;
    return mp_on && !__atomic_load_n(&mp_mode_fr, __ATOMIC_ACQUIRE) && pair >= 0 && pair < 3 && mine >= 0 && mine / 2 != pair;
}

void mp_link_switch(Cpu* c) {
    int pair, mine = mp_game_controlled_slot();
    if (link_switch_kept(c->x[19], mine, &pair)) {
        if (!(__atomic_fetch_or(&sLinkSwitchSaid, (uint8_t)(1u << pair), __ATOMIC_ACQ_REL) & (1u << pair)))
            rt_log("mp: the Interlink of %s and %s is not this player's: its control switch (main+%#llx) is skipped here and "
                   "control stays with %s", mp_char_name(MP_MODE_BASE, 2 * pair), mp_char_name(MP_MODE_BASE, 2 * pair + 1),
                   (unsigned long long)(c->x[30] - 4 - MOD_MAIN_BASE), mp_char_name(MP_MODE_BASE, mine));
        return;
    }
    rt_call(c, MOD_MAIN_BASE + FN_SWITCH, 4, c->x[0], c->x[1], c->x[2], c->x[3]);
}

static void mirror_link_heat(Cpu* c, uint64_t links, int pair, uint8_t* record, uint8_t heat) {
    float fraction = heat / 255.0f;
    if (heat < 255) rt_call(c, MOD_MAIN_BASE + FN_LINK_HOLD_HEAT, 2, links, (uint64_t)pair);
    if (heat != link_heat(record)) {
        memcpy(&c->v[0], &fraction, sizeof fraction);
        rt_call(c, MOD_MAIN_BASE + FN_LINK_SET_HEAT, 2, links, (uint64_t)pair);
    }
    // XC3 emits actor event 11 on the rising 90% crossing (main+22adbc), subject to the battle event manager.
    uint16_t previous = __atomic_exchange_n(&sMirroredHeat[pair], (uint16_t)(heat + 1), __ATOMIC_ACQ_REL);
    if (previous && previous <= 230 && heat >= 230 && heat < 255) {
        uint64_t events = world_rd64(world_rd64(MOD_MAIN_BASE + 0x1b4c868));
        uint32_t body, bits;
        memcpy(&body, record + LINK_BODY, sizeof body);
        memcpy(&bits, &fraction, sizeof bits);
        uint64_t actor = mp_battle_actor(c, body);
        if (actor && events && !(rt_call(c, MOD_MAIN_BASE + FN_LINK_WARNING_BLOCK, 1, events) & 1)) {
            rt_call(c, MOD_MAIN_BASE + FN_ACTOR_EVENT, 4, actor, (uint64_t)11, (uint64_t)bits, (uint64_t)0);
        }
    }
    if (heat == 255 && record[LINK_STEP] < 100) {
        record[LINK_STEP] = LINK_END;
        memset(record + LINK_TIME, 0, sizeof(float));
    }
}

void mp_links_share(Cpu* c, uint64_t g, const MpView* v, MpPose* me) {
    int self = mp_me_in(&v->party);
    if (self < 0 || v->party.mode != MP_MODE_BASE || __atomic_load_n(&mp_mode_fr, __ATOMIC_ACQUIRE)) {
        release_links();
        return;
    }
    uint64_t links = world_rd64(world_rd64(MOD_MAIN_BASE + LINKS));
    if (!links) return;
    const char* test = cfg_get("XC3_MP_LINK");
    int test_slot = test ? atoi(test) : -1;
    int battle = (me->flags & MP_POSE_BATTLE) && !mp_in_chain() && !me->event[0];
    for (int pair = 0; pair < 3; pair++) {
        uint8_t* record = (uint8_t*)(uintptr_t)(links + pair * LINK);
        int half = __atomic_load_n(&sLinkHolder[pair], __ATOMIC_ACQUIRE);
        if (!record[LINK_STEP] && !record[LINK_FORM]) {
            half = 0;
            __atomic_fetch_and(&sLinkSwitchSaid, (uint8_t)~(1u << pair), __ATOMIC_ACQ_REL);   // mp_link_switch logs the next one
        }
        else if (!half && record[LINK_LEAD] - 1u < 2) half = record[LINK_LEAD];
        int first = 2 * pair, holder = half ? first + half - 1 : -1;
        int want = holder >= 0 && v->party.owner[holder] == self ? holder : -1;
        const MpPose* source = NULL;
        int released = 0;
        if (battle && want < 0 && test_slot >= first && test_slot < first + 2 && v->party.owner[test_slot] == self) {
            want = test_slot;
        }
        for (int slot = first; battle && slot < first + 2; slot++) {
            int owner = v->party.owner[slot];
            if (owner < 0 || owner == self) continue;
            const MpPose* peer = mp_find_party_peer(v, me->map, me->pos, owner);
            if (!peer || (peer->flags & MP_POSE_PAUSED) || mp_pose_in_chain(peer) || peer->event[0]) continue;
            if (slot == holder && !(peer->fused & (1 << slot))) released = 1;
            if (!(peer->flags & MP_POSE_BATTLE) || !(peer->fused & (1 << slot)) || (want >= 0 && want <= slot)) continue;
            int8_t matches[MP_FOES];
            if (me->foes_n && peer->foes_n && !match_foes(me, peer, matches)) continue;
            want = slot;
            source = peer;
        }
        if (battle && want >= 0 && holder < 0 && !record[LINK_STEP] && (!source || source->fused_heat[pair] < 255)) {
            uint64_t actor = mp_battle_actor(c, mp_member_of(g, want));
            if (actor && rt_call(c, MOD_MAIN_BASE + FN_LINK_OK, 6, links, (uint64_t)pair, actor, (uint64_t)0, (uint64_t)0, (uint64_t)1)) {
                record[LINK_LEAD] = (uint8_t)(1 + (want & 1));
                record[LINK_CHR] = (uint8_t)(want + 1);
                record[LINK_HOW] = 0;
                record[LINK_STEP] = 1;
                holder = want;
            }
        }
        else if (source && holder >= 0) {
            holder = want; // The lower initiating slot wins simultaneous split-pair requests.
            if (record[LINK_FORM]) {
                mirror_link_heat(c, links, pair, record, source->fused_heat[pair]);
                mirror_link_form(c, record, 1 + ((source->fused_forms >> pair) & 1));
            }
        }
        else if (released && want < 0 && record[LINK_FORM] && record[LINK_STEP] < 100) {
            record[LINK_STEP] = LINK_END;
            memset(record + LINK_TIME, 0, sizeof(float));
        }
        __atomic_store_n(&sLinkHolder[pair], holder < 0 ? 0 : 1 + (holder & 1), __ATOMIC_RELEASE);
        if (!source || !record[LINK_FORM]) __atomic_store_n(&sMirroredHeat[pair], 0, __ATOMIC_RELEASE);
        uint8_t heat = link_heat(record);
        if (holder >= 0 && v->party.owner[holder] == self && (record[LINK_STEP] < 100 || (record[LINK_FORM] && heat == 255))) {
            me->fused |= (uint8_t)(1 << holder);
            if (record[LINK_LEAD] == 2) me->fused_forms |= (uint8_t)(1 << pair);
            me->fused_heat[pair] = heat;
        }
    }
}

static int chain_fighter_slot(const uint8_t *state, int fidx) {
    uint8_t n = state[CHAIN_FIGHTER_N];
    if (n > MP_CHARS) n = MP_CHARS;
    if (fidx < 0 || fidx >= n) return -1;
    return mp_slot_of((int)state[CHAIN_FIGHTER_CHR + fidx * CHAIN_FIGHTER]);
}

// A substitute fighter can have an empty slot on both Art palettes (main+0x1b0aa4).
static uint32_t chain_replay_art(Cpu *c, const uint8_t *state, int fighter, const MpPick *pick) {
    uint32_t preferred = pick->art - 1u;
    uint64_t registry = world_rd64(world_rd64(MOD_MAIN_BASE + ACTORS));
    uint64_t actor = registry ? rt_call(c, MOD_MAIN_BASE + FN_CHAIN_FIGHTER, 2, registry, (uint64_t)state[CHAIN_FIGHTER_ACTOR + fighter * CHAIN_FIGHTER]) : 0;
    uint64_t status = actor ? world_rd64(actor + 0x38) : 0;
    for (uint32_t i = 0; status && i < 3; i++) {
        uint32_t art = (preferred + i) % 3;
        uint64_t row = status + 0x15a + art * 0x30;
        if (*(uint16_t *)(uintptr_t)row || *(uint16_t *)(uintptr_t)(row + 3 * 0x30)) return art;
    }
    return preferred;
}

static int chain_find_fighter(const uint8_t *state, int party_slot) {
    if (party_slot < 0 || party_slot >= MP_CHARS) return -1;
    uint8_t n = state[CHAIN_FIGHTER_N];
    if (n > MP_CHARS) n = MP_CHARS;
    for (int i = 0; i < n; i++)
        if (mp_slot_of((int)state[CHAIN_FIGHTER_CHR + i * CHAIN_FIGHTER]) == party_slot) return i;
    return -1;
}

static uint32_t chain_actor_index(Cpu *c, uint64_t actors, uint8_t character, int form) {
    if (!actors || !character) return 0xbe;
    if (form) return (uint32_t)rt_call(c, MOD_MAIN_BASE + FN_CHAIN_ACTOR_INDEX, 2, actors, (uint64_t)character);
    return (uint32_t)rt_call(c, MOD_MAIN_BASE + FN_CHAIN_BODY_INDEX, 3, actors, (uint64_t)character, (uint64_t)1);
}

static void chain_pair_share(Cpu *c, uint8_t *state, uint8_t ids[2], int apply) {
    uint8_t *pair = state + CHAIN_PAIR;
    uint64_t actors = world_rd64(world_rd64(MOD_MAIN_BASE + ACTORS));
    if (!actors) return;
    if (!apply) {
        memset(ids, 0, 2);
        for (int member = 0; member < 2; member++) {
            if (pair[member] >= 0xbe || (!member && pair[0] == pair[1])) continue;
            uint64_t actor = rt_call(c, MOD_MAIN_BASE + FN_CHAIN_FIGHTER, 2, actors, (uint64_t)pair[member]);
            uint32_t character = actor ? *(uint32_t *)(uintptr_t)(actor + 0xd8) : 0;
            if (character <= UINT8_MAX) ids[member] = (uint8_t)character;
        }
        return;
    }
    // The normal body can still be registered while its fighter is away from the chain roster.
    int fighter = chain_find_fighter(state, mp_slot_of(ids[1]));
    uint32_t body = fighter >= 0 ? state[CHAIN_FIGHTER_ACTOR + fighter * CHAIN_FIGHTER] : chain_actor_index(c, actors, ids[1], 0);
    if (body >= 0xbe) return;
    pair[1] = (uint8_t)body;
    uint32_t form = chain_actor_index(c, actors, ids[0], 1);
    pair[0] = form < 0xbe ? (uint8_t)form : pair[1];
}

static void chain_load_orders(Cpu *c, uint8_t *state, const uint8_t *orders) {
    uint8_t *rows = state + CHAIN_ORDERS;
    memcpy(rows, orders, 3 * 0x12);
    rows[MP_ORDERS - 1] = orders[MP_ORDERS - 1];
    // Each offered order carries the character ID as well as the starter's process-local battle actor index.
    for (int index = 0; index < rows[MP_ORDERS - 1] && index < 3; index++) {
        uint8_t *row = rows + index * 0x12;
        if (row[8] == 0xbe) continue; // Paired orders resolve their actors from CHAIN_PAIR.
        int character = row[9] >= 100 ? row[9] - 100 : row[9];
        int fighter = chain_find_fighter(state, mp_slot_of(character));
        uint32_t actor = fighter < 0 ? 0xbe : state[CHAIN_FIGHTER_ACTOR + fighter * CHAIN_FIGHTER];
        if (fighter < 0 || row[9] >= 100) {
            uint64_t actors = world_rd64(world_rd64(MOD_MAIN_BASE + ACTORS));
            uint32_t registered = chain_actor_index(c, actors, (uint8_t)character, row[9] >= 100);
            if (registered < 0xbe) actor = registered;
            if (actor >= 0xbe && state[CHAIN_FIGHTER_N]) {
                fighter = 0;
                actor = state[CHAIN_FIGHTER_ACTOR];
            }
        }
        row[8] = (uint8_t)actor;
        if (row[10] < MP_CHARS && !(row[17] & 0x18)) row[10] = fighter >= 0 ? (uint8_t)fighter : UINT8_MAX;
    }
    state[CHAIN_BITS + 3] &= (uint8_t)~0x40;
}

static void chain_share_orders(Cpu *c, uint8_t *state) {
    if (!ch.session || ch.aborted) return;
    uint8_t round = (uint8_t)(ch.round + 1);
    uint8_t *cards = ch.offers[round % 2];
    if (ch.remote_flow && ch.offer == round) {
        chain_load_orders(c, state, cards);
        chain_pair_share(c, state, ch.pair, 1);
    } else if (!ch.remote_flow) {
        memcpy(cards, state + CHAIN_ORDERS, 3 * 0x12);
        cards[MP_ORDERS - 1] = state[CHAIN_ORDERS + MP_ORDERS - 1];
        chain_pair_share(c, state, ch.pair, 0);
        ch.offer = round;
    }
}

void mp_game_chain_orders(Cpu *c) {
    uint8_t *state = (uint8_t *)(uintptr_t)c->x[0];
    rt_call(c, MOD_MAIN_BASE + 0x1a9570, 1, c->x[0]);
    chain_share_orders(c, state);
}

// Native enrollment can exclude a healthy fighter whose local BattleActor entered combat a tick later.
static void chain_match_roster(Cpu *c, uint64_t g, uint8_t *state, const uint8_t roster[MP_CHARS]) {
    uint8_t saved[MP_CHARS][CHAIN_FIGHTER];
    uint8_t *rows = state + CHAIN_FIGHTER_BASE, *count = state + CHAIN_FIGHTER_N;
    int n = *count;
    ch.roster_set = 1;
    if (n > MP_CHARS || !roster[0]) return;
    uint64_t now = plat_now_ns();
    if (!ch.roster_at) ch.roster_at = now;
    memcpy(saved, rows, n * CHAIN_FIGHTER);
    *count = 0;
    for (int i = 0; i < MP_CHARS && roster[i]; i++) {
        int slot = mp_slot_of(roster[i]), match = -1;
        if (slot < 0 || chain_find_fighter(state, slot) >= 0) continue;
        for (int j = 0; j < n; j++) {
            int character = saved[j][CHAIN_FIGHTER_CHR - CHAIN_FIGHTER_BASE];
            if (mp_slot_of(character) == slot) {
                match = j;
                break;
            }
        }
        if (match >= 0) {
            memcpy(rows + *count * CHAIN_FIGHTER, saved[match], CHAIN_FIGHTER);
            ++*count;
        } else {
            uint32_t handle = mp_member_of(g, slot);
            uint64_t actor = mp_battle_actor(c, handle);
            if (actor && (*(uint32_t *)(uintptr_t)(actor + 0xd8) == roster[i] || slot == 6)) {
                rt_call(c, MOD_MAIN_BASE + 0x1af080, 2, (uint64_t)(uintptr_t)state, actor);
            }
            else if (!actor && mp_slot_chr(g, slot) && mp_elapsed_ns(now, ch.roster_at) < SEC_NS) ch.roster_set = 0;
        }
    }
    if (!*count) {
        memcpy(rows, saved, n * CHAIN_FIGHTER);
        *count = (uint8_t)n;
    }
}

// main+0x1af080 adds a fighter to the Chain Attack: it writes row n (CHAIN_FIGHTER_BASE + n * CHAIN_FIGHTER) and
// counts it, with no bound, and the state has seven rows, the count right after them (CHAIN_FIGHTER_N). Its callers
// are the start check's list builder (main+0x1aec58, which adds every battle-ready party actor, called from
// main+0x1a8c08) and two joins (main+0x1adb1c, main+0x1adb94). On a member's game the builder finds a second actor
// for a character (run cont47: characters 1 2 3 4 5 6 1, and Mio's second next), and eight fighters wrote the count
// with a row: the start check, which lists them in seven stack entries, overran its stack (runs cont45 and cont46,
// Bea's and Cal's games, as a Chain Attack started). A character already in the rows is not added again, nor is any
// fighter once the rows are full; each case is logged once a Chain Attack.
void mp_game_chain_add_fighter(Cpu *c) {
    uint8_t *state = (uint8_t *)(uintptr_t)c->x[0];
    uint64_t actor = c->x[1];
    uint32_t character = actor ? *(uint32_t *)(uintptr_t)(actor + 0xd8) : 0;
    int n = state ? state[CHAIN_FIGHTER_N] : 0, twice = 0;
    for (int i = 0; i < n && i < MP_CHARS; i++)
        if (character && state[CHAIN_FIGHTER_CHR + i * CHAIN_FIGHTER] == character) twice = 1;
    if (state && (twice || n >= MP_CHARS)) {
        static uint32_t logged[2];
        if (logged[twice] != ch.session + 1u) {
            logged[twice] = ch.session + 1u;
            char rows[64] = "";
            for (int i = 0, at = 0; i < n && i < MP_CHARS && at < (int)sizeof rows - 8; i++)
                at += snprintf(rows + at, sizeof rows - at, "%s%u", i ? " " : "", state[CHAIN_FIGHTER_CHR + i * CHAIN_FIGHTER]);
            rt_log("mp: chain attack: character %u is not added: %s (characters %s)", character,
                   twice ? "a second actor of a fighter" : "the game has room for seven fighters", rows);
        }
        return;
    }
    rt_call(c, MOD_MAIN_BASE + 0x1af080, 2, c->x[0], actor);
}

void mp_game_chain_intro(Cpu *c) {
    uint64_t ready = rt_call(c, MOD_MAIN_BASE + 0x1a8c08, 1, c->x[0]);
    c->x[0] = ch.joined == CHAIN_ACTIVE && !ch.aborted && (!ch.offer || !ch.roster_set) ? 0 : ready;
}

// The fighter HUD replies with character ID, Art index, confirm and cancel at main+0x1b09f0.
void mp_game_chain_art_pick(Cpu *c) {
    uint32_t *reply = (uint32_t *)(uintptr_t)c->x[1];
    if (sChainArtReply) {
        memcpy(reply, sChainArtReply, 10);
        c->x[0] = 1;
        return;
    }
    c->x[0] = rt_call(c, MOD_MAIN_BASE + 0x1b078c, 2, c->x[0], c->x[1]);
    if (!(c->x[0] & 1) || !ch.session || ch.aborted) return;
    if (ch.remote_flow) {
        // Consume local HUD input, but only an accepted picker reply may start an Art on this game.
        memset((uint8_t *)reply + 8, 0, 2);
        return;
    }
    if (ch.chose != CHAIN_WHO || !((uint8_t *)reply)[8] || reply[1] >= 3) return;
    const uint8_t *state = (const uint8_t *)(uintptr_t)c->x[20];
    int slot = mp_slot_of((int)reply[0]);
    int fighter = chain_find_fighter(state, slot);
    if (fighter < 0) {
        fighter = state[CHAIN_CURSOR];
        slot = chain_fighter_slot(state, fighter);
    }
    if (slot < 0 || state[CHAIN_PHASE] != CHAIN_WHO) return;
    MpPick *pick = &ch.made[ch.picks % MP_PICKS];
    pick->menu = CHAIN_WHO;
    pick->cursor[0] = (uint8_t)slot;
    pick->cursor[1] = (uint8_t)fighter;
    pick->art = (uint8_t)(reply[1] + 1);
    ch.last = (uint8_t)slot;
    mp_client_chain_pick(ch.session, ch.round, ch.picks, pick);
}

// Out-of-range dispatch entries keep the current native phase for another tick.
void mp_game_chain_finisher(Cpu *c) {
    uint32_t phase = (uint32_t)c->x[23];
    if (!chain_result.controller || ch.aborted || !ch.picks || (phase != 107 && phase != 153 && phase != 180)) return;
    const uint8_t *state = (const uint8_t *)(uintptr_t)c->x[19];
    if (phase == 107) {
        Cpu call = *c;
        if (!(state[CHAIN_BITS + 1] & 1) || !(rt_call(&call, MOD_MAIN_BASE + 0x245848, 1, c->x[27]) & 1)) {
            c->x[8] = UINT32_MAX;
            return;
        }
    }
    uint64_t now = plat_now_ns();
    if (ch.finisher_ready != ch.picks) {
        ch.finisher_ready = ch.picks;
        ch.finisher_at = now;
    }
    if (!mp_client_chain_finisher(ch.session, ch.round, ch.picks) && mp_elapsed_ns(now, ch.finisher_at) < CHAIN_BARRIER_NS) c->x[8] = UINT32_MAX;
}

void mp_game_chain_order_selected(Cpu *c) {
    if (!ch.session || ch.remote_flow || ch.aborted) return;
    uint64_t widget = world_rd64(c->x[19] + 0x1870);
    uint32_t index;
    if (widget && plat_mem_read(widget + 0x160, &index, sizeof index) && index < 3) {
        ch.order_selected = (uint8_t)(index + 1);
        if (ch.chose == CHAIN_ORDER || ch.chose == CHAIN_ORDER_OURO) {
            MpPick *pick = &ch.made[ch.picks % MP_PICKS];
            *pick = (MpPick){ch.chose, {(uint8_t)index, (uint8_t)index}, 1u << B_A};
            mp_client_chain_pick(ch.session, ch.round, ch.picks, pick);
        }
    }
}

static uint64_t chain_step_dir(int cur, int want, int count) {
    if (count <= 1 || cur == want) return 0;
    int fwd = (want - cur + count) % count;
    int bwd = (cur - want + count) % count;
    return 1ull << (fwd <= bwd ? B_RIGHT : B_LEFT);
}

static int chain_target_index(const MpPose *local, const MpPose *other) {
    if (!other->chain_target || other->chain_target > other->foes_n) return -1;
    int8_t matches[MP_FOES];
    match_foes(local, other, matches);
    for (int index = 0; index < local->foes_n; index++) {
        if (matches[index] + 1 == other->chain_target) return index;
    }
    return -1;
}

static uint32_t chain_target_handle(uint64_t g, const MpPose *local, const MpPose *starter) {
    if (!starter->chain_target || starter->chain_target > starter->foes_n) return 0;
    const MpFoe *foe = &starter->foes[starter->chain_target - 1];
    if (!foe->hp) return 0;
    int index = chain_target_index(local, starter);
    if (index >= 0 && index < combat.foe_handles_n) return combat.foe_handles[index];
    // A nearby party can target a field enemy before it has engaged this game's fighters.
    Enemy enemies[ENEMY_MAX];
    int count = mp_enemies(g, enemies, ENEMY_MAX);
    for (int i = 0; i < count; i++) {
        if (enemies[i].type == foe->type && enemies[i].nth == foe->nth && mp_apart(enemies[i].home, foe->home) < 1) return enemies[i].handle;
    }
    return 0;
}

static const MpPose *chain_member(const MpView *view, uint32_t map, int member) {
    if (member < 0 || member >= view->party.n) return NULL;
    for (int i = 0; i < view->peers_n; i++) {
        const MpPeer *peer = &view->peers[i];
        if (peer->pose.chain_session == ch.session && peer->pose.map == map && mp_name_eq(peer->name, view->party.m[member].name)) return &peer->pose;
    }
    return NULL;
}

static int chain_round_picker(const MpView *view, const MpPose *starter, uint32_t map, int local, const MpPose **chooser, uint64_t now) {
    if (ch.joined != CHAIN_NONE && (!starter || starter->round < ch.round)) return -2;
    if (starter && starter->round == ch.round) memcpy(ch.picker, starter->picker, sizeof ch.picker);
    int member = mp_party_find(&view->party, ch.picker);
    if (starter && member < 0 && ch.picker[0]) member = mp_party_find(&view->party, ch.starter);
    if (member != local) *chooser = chain_member(view, map, member);
    // A picker's own game chooses for it after PICK_AUTO_NS, once every game has caught up or CHAIN_STALL_NS has passed.
    // A picker whose game has left the Chain Attack (its phase at or past CHAIN_END for CHAIN_PICKER_LEFT_NS) or that
    // has made no choice for longer than CHAIN_PICKER_LOST_NS never will: the starter's game picks the rest of the
    // round, and the joined games take that from its pose. Run cont45: Cal's game closed, Lanz went to Dee, Dee's game
    // left the Chain Attack, and Bea's game waited on Dee's round-3 order for over six minutes. The grace is for the
    // Chain Attack's own end, which the picker's game can reach a moment before this one (run cont47, Cal's last order).
    int left = *chooser && (*chooser)->chain_phase >= CHAIN_END;
    if (!left) ch.left_at = 0;
    else if (!ch.left_at) ch.left_at = now ? now : 1;
    if (ch.joined == CHAIN_NONE && ch.round && member != local && *chooser &&
        ((left && mp_elapsed_ns(now, ch.left_at) >= CHAIN_PICKER_LEFT_NS) ||
         (ch.picked_at && mp_elapsed_ns(now, ch.picked_at) >= CHAIN_PICKER_LOST_NS))) {
        rt_log("mp: chain attack: %s has %s in round %u: this game picks the rest of the round", ch.picker,
               left ? "left the Chain Attack" : "made no choice for 140 s", ch.round);
        *chooser = NULL;
    }
    if (ch.joined == CHAIN_NONE && ch.round && member != local && !*chooser) {
        member = local;
        if (local >= 0) memcpy(ch.picker, view->party.m[local].name, sizeof ch.picker);
    }
    return member;
}

static const MpPick *chain_pick_for(const MpPose *chooser, int phase) {
    if (!chooser || chooser->chain_session != ch.session || chooser->round != ch.round ||
        chooser->picks < ch.picks || chooser->picks - ch.picks >= MP_PICKS) return NULL;
    const MpPick *pick = &chooser->pick[ch.picks % MP_PICKS];
    int order = phase == CHAIN_ORDER || phase == CHAIN_ORDER_OURO;
    if (pick->menu != phase && !(order && (pick->menu == CHAIN_ORDER || pick->menu == CHAIN_ORDER_OURO))) return NULL;
    if (chooser->picks != ch.picks) return pick;
    return chooser->chain_phase == phase && (pick->buttons == (1u << B_PLUS) || (order ? pick->buttons : pick->art)) ? pick : NULL;
}

// Every party character's HP over a Chain Attack on this game: all of it when the chain starts, when it reaches its end
// phases (CHAIN_END..204) and CHAIN_END_AFTER_NS after it, and the characters whose HP changed at each phase change in
// between. The HP is the battle actor's, the one the HP bar shows; a character with no battle actor reads its party
// entity's.
#define CHAIN_END_AFTER_NS (3 * SEC_NS)
static struct {
    uint32_t session;
    uint32_t hp[MP_CHARS], max[MP_CHARS];   // as last logged
    uint8_t phase, ended;
    uint64_t left_ns;
} chp;

static int chain_hp_read(Cpu *c, uint64_t g, int s, uint32_t *hp, uint32_t *max) {
    uint32_t h = mp_member_of(g, s);
    if (!h) return 0;
    uint64_t actor = mp_battle_actor(c, h);
    uint64_t st = actor ? world_rd64(actor + 0x38) : 0;
    uint64_t get_stats = st ? world_rd64(world_rd64(st) + 0x70) : 0;
    uint64_t stats = get_stats ? rt_call(c, get_stats, 1, st) : 0;
    if (!stats) stats = mp_stats(c, g, h);
    return stats && plat_mem_read(stats + HP, hp, 4) && plat_mem_read(stats + HP_MAX, max, 4) && *max;
}

// all: every character, else only those whose HP changed since the last line.
static void chain_hp_line(Cpu *c, uint64_t g, const MpView *v, const char *what, int all) {
    char text[640];
    size_t n = 0;
    text[0] = 0;
    for (int s = 0; s < MP_CHARS && n + 48 < sizeof text; s++) {
        uint32_t hp = 0, max = 0;
        if (!chain_hp_read(c, g, s, &hp, &max)) continue;
        if (!all && hp == chp.hp[s] && max == chp.max[s]) continue;
        chp.hp[s] = hp, chp.max[s] = max;
        int o = v->party.owner[s];
        n += (size_t)snprintf(text + n, sizeof text - n, "%ss%d %s %u/%u", n ? ", " : "", s,
                              o >= 0 && o < v->party.n ? v->party.m[o].name : "-", hp, max);
    }
    if (all || n) rt_log("mp: chain HP: %s: %s", what, n ? text : "no party character");
}

// Once a frame from mp_chain_share. state is this game's chain state while it has one, else NULL.
static void chain_hp_watch(Cpu *c, uint64_t g, const MpView *v, const uint8_t *state, uint64_t now) {
    uint8_t phase = state ? state[CHAIN_PHASE] : 0;
    char what[96];
    if (state && ch.session && ch.session != chp.session && phase >= 1 && phase < CHAIN_END) {
        memset(&chp, 0, sizeof chp);
        chp.session = ch.session;
        chp.phase = phase;
        snprintf(what, sizeof what, "start (phase %u)", phase);
        chain_hp_line(c, g, v, what, 1);
        return;
    }
    if (!chp.session) return;
    if (state && phase != chp.phase) {
        int end = phase >= CHAIN_END && phase <= 204 && !chp.ended;
        if (end) chp.ended = 1;
        snprintf(what, sizeof what, "%s phase %u>%u", end ? "end," : "", chp.phase, phase);
        chain_hp_line(c, g, v, what, end);
        chp.phase = phase;
    }
    if (!state && !chp.left_ns) chp.left_ns = now;
    if (chp.left_ns && mp_elapsed_ns(now, chp.left_ns) >= CHAIN_END_AFTER_NS) {
        snprintf(what, sizeof what, "%us after the end", (unsigned)(CHAIN_END_AFTER_NS / SEC_NS));
        chain_hp_line(c, g, v, what, 1);
        chp.session = 0;
    }
}

// chain_fwd_mask: the characters of members whose games are in this Chain Attack's session but do not play its rounds
// (phases 0..52 and 150..152 are the intro and its waits, CHAIN_END and later its end), or are in no chain at all.
static void chain_fwd_update(const MpView *v, const MpPose *me, int own) {
    uint8_t mask = 0;
    int idx = mp_me_in(&v->party);
    for (int s = 0; own && idx >= 0 && s < MP_CHARS; s++) {
        int o = v->party.owner[s];
        if (o < 0 || o == idx || o >= v->party.n) continue;
        const MpPose *p = NULL;
        for (int k = 0; k < v->peers_n; k++)
            if (mp_name_eq(v->peers[k].name, v->party.m[o].name)) p = &v->peers[k].pose;
        if (!p || p->map != me->map) continue;
        uint8_t ph = p->chain_session == me->chain_session ? p->chain_phase : 0;
        int plays = (ph >= 53 && ph <= 55) || (ph >= 100 && ph < 150) || (ph >= 153 && ph < CHAIN_END);
        if (!plays) mask |= (uint8_t)(1u << s);
    }
    static uint8_t said;
    if (mask != said && own && chain_result.controller > 0)
        rt_log("mp: chain: the games holding party slots %#x do not play this round: this game sends its heals and "
               "revives of them", mask);
    if (own && chain_result.controller > 0) said = mask;
    __atomic_store_n(&chain_fwd_mask, mask, __ATOMIC_RELAXED);
}

// Phase 201 posts its damage total once. Wait for the last hit from the order's controller.
void mp_game_chain_result(Cpu *c) {
    if (chain_result.controller < 0 && chain_result.wait_result && c->x[0] && *(uint8_t *)(uintptr_t)(c->x[0] + CHAIN_PHASE) == CHAIN_END) c->x[0] = 0;
}

// XC3 draws both counters each HUD tick, then commits the order score separately.
void mp_game_chain_order_tp(Cpu *c) {
    uint64_t tally;
    if (__atomic_load_n(&sChainDisplayTp, __ATOMIC_ACQUIRE) & CHAIN_TP_REMOTE) {
        tally = __atomic_load_n(&sChainPeerTally, __ATOMIC_RELAXED);
        c->x[21] = (uint32_t)tally;
    }
    else {
        uint32_t art;
        memcpy(&art, (const void *)(uintptr_t)(c->x[19] + 0x134), sizeof art);
        tally = ((uint64_t)art << 32) | (uint32_t)c->x[21];
    }
    __atomic_store_n(&sChainTally, tally, __ATOMIC_RELAXED);
}

void mp_game_chain_art_tp(Cpu *c) {
    if (__atomic_load_n(&sChainDisplayTp, __ATOMIC_ACQUIRE) & CHAIN_TP_REMOTE) {
        c->x[20] = __atomic_load_n(&sChainTally, __ATOMIC_RELAXED) >> 32;
    }
}

void mp_game_chain_grade(Cpu *c) {
    uint64_t tp = __atomic_load_n(&sChainDisplayTp, __ATOMIC_ACQUIRE);
    if (!(tp & CHAIN_TP_REMOTE) || !(tp & CHAIN_TP_READY)) return;
    uint16_t pick = (uint16_t)(tp >> 32);
    if (__atomic_load_n(&sChainShownGrade, __ATOMIC_RELAXED) == pick) {
        if (c->x[8] == 4) c->x[8] = 7; // XC3's continuation after the grade.
    }
    else if ((tp & CHAIN_TP_CUE) && world_rd64(c->x[0]) && world_rd64(c->x[0] + 0x1b8)) {
        c->x[8] = 4; // The widget can be rendering a different local bonus when the controller grades.
    }
}

void mp_game_chain_tp(Cpu *c) {
    uint64_t tp = __atomic_load_n(&sChainDisplayTp, __ATOMIC_ACQUIRE);
    if (!tp || !c->x[20]) return;
    uint32_t *total = (uint32_t *)(uintptr_t)(c->x[19] + 0x130);
    if (!(tp & CHAIN_TP_REMOTE)) {
        if (!(tp & CHAIN_TP_CUE)) return;
        uint16_t pick = (uint16_t)(tp >> 32);
        __atomic_store_n(&sChainGradeTp, CHAIN_TP_READY | ((uint64_t)pick << 32) | *total, __ATOMIC_RELEASE);
        mp_client_chain_grade((uint32_t)tp, (uint8_t)(tp >> 40), (uint8_t)(tp >> 32), *total);
    }
    else if (tp & CHAIN_TP_READY) {
        *total = (uint32_t)tp;
        __atomic_store_n(&sChainShownGrade, (uint16_t)(tp >> 32), __ATOMIC_RELAXED);
    }
    else {
        // XC3 retries this stage until x20 is nonzero, before it writes the model and plays the grade.
        c->x[20] = 0;
    }
}

// main+0x1b0264 accepts a native hit, including overkill. Each picker contributes only its own turns.
void mp_game_chain_damage(Cpu *c) {
    if (!chain_result.controller) return;
    if (chain_result.controller > 0) {
        chain_result.local_damage += (uint32_t)c->x[1];
        uint32_t handle;
        memcpy(&handle, (const void *)(uintptr_t)(c->x[19] + 0xd0), sizeof handle); // target actor at main+0x1d8d50
        int index = 0;
        while (index < chain_result.hit_count && chain_result.hit[index] != handle) index++;
        if (index == chain_result.hit_count && index < MP_FOES) chain_result.hit[chain_result.hit_count++] = handle;
    }
    uint32_t total = chain_result.local_damage + chain_result.other_damage;
    memcpy((void *)(uintptr_t)(c->x[0] + CHAIN_DAMAGE), &total, sizeof total);
}

static void chain_damage_share(uint8_t *state, const MpView *v, MpPose *me) {
    uint32_t total = 0;
    for (int index = 0; index < v->peers_n; index++) {
        const MpPeer *peer = &v->peers[index];
        if (peer->pose.chain_session != me->chain_session || !peer->pose.chain_damage ||
            peer->pose.map != me->map || mp_party_find(&v->party, peer->name) < 0) continue;
        for (int slot = 0; slot < MP_PLAYERS; slot++) {
            if (chain_result.peers[slot].name[0] && !mp_name_eq(chain_result.peers[slot].name, peer->name)) continue;
            if (!chain_result.peers[slot].name[0]) snprintf(chain_result.peers[slot].name, MP_NAME, "%s", peer->name);
            chain_result.peers[slot].damage = peer->pose.chain_damage;
            break;
        }
    }
    for (int slot = 0; slot < MP_PLAYERS; slot++) total += chain_result.peers[slot].damage;
    chain_result.other_damage = total;
    me->chain_damage = chain_result.local_damage;
    total += me->chain_damage;
    memcpy(state + CHAIN_DAMAGE, &total, sizeof total);
}

static void chain_hp_share(MpPose *me, const MpPose *source, int overkill) {
    int8_t matches[MP_FOES];
    if (source) match_foes(me, source, matches);
    for (int index = 0; index < me->foes_n; index++) {
        if (source) {
            int remote = matches[index];
            if (remote < 0 || !(source->chain_hit_mask & (1u << remote))) continue;
            // A Chain Attack never heals an enemy: the picker's HP is taken only when it is not above this game's. The
            // picker's copy can be stale and higher. In run cont377 Dee's copy of Z stood at 1230660, where the boss's
            // scripted floor (stats +0x18) had held it, while Ann's game, which ran Z, had it at 907168. When Dee picked
            // in a Chain Attack, his 1230660 went to every game, twice.
            uint32_t theirs = source->foes[remote].hp, mine = me->foes[index].hp;
            if (theirs > mine) {
                static uint64_t said_ns;
                if (mp_log_due(&said_ns, plat_now_ns(), 5000))
                    rt_log("mp: enemy %u/%u: the Chain Attack's picker reports %u HP, above this game's %u: this game's is kept",
                           me->foes[index].type, me->foes[index].nth, theirs, mine);
                theirs = mine;
            }
            chain_result.hp[index] = theirs;
            // XC3 starts overkill on the lethal hit. Let the local Art perform that transition.
            if (!chain_result.hp[index] && !overkill && index + 1 == me->chain_target && me->foes[index].hp) chain_result.hp[index] = 1;
        } else {
            int hit = index + 1 == me->chain_target;
            for (int slot = 0; !hit && slot < chain_result.hit_count; slot++) hit = combat.foe_handles[index] == chain_result.hit[slot];
            if (!hit) continue;
            me->chain_hit_mask |= (uint16_t)(1u << index);
            chain_result.hp[index] = me->foes[index].hp;
        }
        chain_result.hp_mask |= (uint16_t)(1u << index);
    }
}

static int chain_has_outcome(const MpChainOutcome *outcome) {
    return outcome->status && outcome->round == ch.round && outcome->pick == ch.picks;
}

void mp_game_chain_rating(Cpu *c) {
    uint64_t chain = c->x[0], order = c->x[1], result = c->x[2];
    if (chain_result.controller < 0 && !ch.aborted) {
        const MpChainOutcome *outcome = &chain_result.received;
        if (outcome->status == 2) {
            memcpy((void *)(uintptr_t)result, outcome->data, sizeof outcome->data);
        }
        c->x[0] = outcome->status == 2;
        ctr.rated = (int8_t)c->x[0];
        return;
    }
    uint64_t qualified = rt_call(c, MOD_MAIN_BASE + FN_CHAIN_RATING, 3, chain, order, result);
    ctr.rated = (int8_t)(qualified & 1);
    if (chain_result.controller > 0) {
        MpChainOutcome *outcome = &chain_result.outcome;
        *outcome = (MpChainOutcome){.round = ch.round, .pick = ch.picks, .status = 1 + (qualified & 1)};
        if (qualified & 1) {
            memcpy(outcome->data, (const void *)(uintptr_t)result, sizeof outcome->data);
        }
    }
}

void mp_game_chain_ratio(Cpu *c) {
    uint8_t *ratio = (uint8_t *)(uintptr_t)(c->x[19] + CHAIN_RATIO);
    if (chain_result.controller > 0) {
        MpChainOutcome *outcome = &chain_result.outcome;
        // An order that is already complete skips the rating call.
        if (!chain_has_outcome(outcome)) {
            *outcome = (MpChainOutcome){.round = ch.round, .pick = ch.picks, .status = 1};
        }
        memcpy(&outcome->ratio, ratio, sizeof outcome->ratio);
        outcome->tp = ch.score;
        outcome->gain = ch.art_gain;
    } else if (chain_result.controller < 0 && !ch.aborted && chain_has_outcome(&chain_result.received)) {
        memcpy(ratio, &chain_result.received.ratio, sizeof chain_result.received.ratio);
    }
}

void mp_game_chain_reactivation(Cpu *c) {
    uint8_t *state = (uint8_t *)(uintptr_t)c->x[0];
    uint64_t forced = c->x[1] & 1;
    int controller = ch.aborted || (forced && chain_result.controller < 0 && !chain_result.pair_replay) ? 0 : chain_result.controller;
    if (controller < 0 && chain_result.received_reactivation.round != ch.round) {
        c->x[0] = CHAIN_REACTIVATE;
        return;
    }
    if (controller >= 0) {
        rt_call(c, MOD_MAIN_BASE + FN_CHAIN_REACTIVATE, 2, c->x[0], forced);
    }
    if (controller > 0) {
        chain_result.reactivation = (MpChainReactivation){.round = ch.round};
        if (forced) {
            chain_result.reactivation.paired = 2;
            chain_result.reactivation.group = state[CHAIN_PAIR + 2];
            chain_result.reactivation.spent = state[CHAIN_PAIR + 3];
            chain_share_orders(c, state);
        }
    } else if (controller < 0) {
        // The native roll consumes the order's extra revives except for its guaranteed hero effect.
        uint16_t effect;
        memcpy(&effect, state + 0x9a, sizeof effect);
        if (forced || effect == 0x17e) state[CHAIN_BITS + 2] &= (uint8_t)~0x80;
        else state[0x363] = 0;
        memset(state + 0x11c, MP_CHARS, MP_CHARS);
    }
    for (int index = 0; controller && index < state[CHAIN_FIGHTER_N] && index < MP_CHARS; index++) {
        int slot = chain_fighter_slot(state, index);
        if (slot < 0) continue;
        uint8_t *fighter = state + index * CHAIN_FIGHTER;
        uint16_t tp;
        if (controller > 0) {
            memcpy(&tp, fighter + CHAIN_TP, sizeof tp);
            uint32_t flags = MP_CHAIN_FIGHTER_PRESENT | (fighter[CHAIN_FLAGS] & MP_CHAIN_REACTIVATION_FLAGS);
            chain_result.reactivation.fighter[slot] = tp | ((uint32_t)fighter[CHAIN_TP_BONUS] << 16) | (flags << 24);
        } else {
            uint32_t result = chain_result.received_reactivation.fighter[slot];
            if (result) {
                tp = (uint16_t)result;
                memcpy(fighter + CHAIN_TP, &tp, sizeof tp);
                fighter[CHAIN_TP_BONUS] = (uint8_t)(result >> 16);
            } else {
                result = (uint32_t)CHAIN_USED_BIT << 24;
            }
            fighter[CHAIN_FLAGS] = (uint8_t)((fighter[CHAIN_FLAGS] & ~MP_CHAIN_REACTIVATION_FLAGS) | ((result >> 24) & MP_CHAIN_REACTIVATION_FLAGS));
        }
    }
    c->x[0] = CHAIN_FINISH;
}

void mp_game_chain_pair_target(Cpu *c) {
    c->x[0] = chain_result.pair_replay ? 0 : rt_call(c, MOD_MAIN_BASE + FN_CHAIN_DONE, 3, c->x[0], c->x[1], c->x[2]);
}

void mp_game_chain_pair_available(Cpu *c) {
    c->x[0] = chain_result.pair_replay ? 1 : rt_call(c, MOD_MAIN_BASE + 0x19a4d4, 2, c->x[0], c->x[1]);
}

void mp_game_chain_pair_order(Cpu *c) {
    if (!chain_result.pair_replay) {
        c->x[0] = rt_call(c, MOD_MAIN_BASE + 0x1a99f4, 3, c->x[0], c->x[1], c->x[2]);
        return;
    }
    uint8_t *state = (uint8_t *)(uintptr_t)c->x[0];
    chain_share_orders(c, state);
    state[CHAIN_PAIR + 2] = chain_result.received_reactivation.group;
    state[CHAIN_PAIR + 3] = chain_result.received_reactivation.spent;
    c->x[0] = 1;
}

static int chain_close_pair(Cpu *c, uint8_t *state) {
    const MpChainReactivation *result = &chain_result.received_reactivation;
    if (chain_result.controller < 0 && !ch.aborted) {
        if (result->round != ch.round || !result->paired || (result->paired == 2 && ch.offer <= ch.round)) {
            chain_result.pair_waiting = 1;
            return 0;
        }
        state[CHAIN_BITS + 2] = (uint8_t)((state[CHAIN_BITS + 2] & ~1) | (result->paired == 2));
        chain_result.pair_replay = 1;
    }
    int ended = rt_call(c, MOD_MAIN_BASE + 0x1ae43c, 1, (uint64_t)(uintptr_t)state) & 1;
    chain_result.pair_replay = chain_result.pair_waiting = 0;
    chain_result.pair_closed = ch.round;
    if (ended && chain_result.controller > 0) {
        chain_result.reactivation = (MpChainReactivation){.round = ch.round, .paired = 1};
    }
    return ended;
}

void mp_game_chain_pair_close(Cpu *c) {
    uint8_t *state = (uint8_t *)(uintptr_t)world_rd64(world_rd64(MOD_MAIN_BASE + CHAIN));
    uint8_t phase = state ? state[CHAIN_PHASE] : 0;
    int shared = chain_result.controller && !ch.aborted;
    int closed = phase == CHAIN_REACTIVATED || phase == CHAIN_REACTIVATED + 1 || phase == CHAIN_END;
    if (shared && closed && chain_result.pair_closed == ch.round) {
        c->x[0] = phase == CHAIN_END;
    } else if (shared && (phase == CHAIN_PAIR_END || phase == CHAIN_PAIR_END - 1)) {
        c->x[0] = chain_close_pair(c, state);
    } else {
        c->x[0] = state ? rt_call(c, MOD_MAIN_BASE + 0x1ae43c, 1, (uint64_t)(uintptr_t)state) : 1;
    }
}

// XC3 closes the chooser HUD before this common exit, including a native early end at either picker.
#define FN_ACTOR_DOWN 0x1b6a10ull   // (actor, 0): the actor is down or cannot act
static void chain_check_line(Cpu *c, const uint8_t *state, char *out, size_t size);

void mp_game_chain_pair_exit(Cpu *c) {
    uint8_t *state = (uint8_t *)(uintptr_t)c->x[19];
    uint32_t from = (uint32_t)c->x[23];
    c->x[23] = CHAIN_END;
    if ((from == CHAIN_OFFER || from == CHAIN_OFFER_OURO) && ch.joined == CHAIN_ACTIVE && !ch.aborted) {
        char line[320];
        chain_check_line(c, state, line, sizeof line);
        rt_log("mp: chain attack: the round start check (phase %u) ends the Chain Attack on this game while following %s's: %s",
               from, ch.starter, line);
    }
    if (ch.session && !ch.remote_flow && !ch.aborted && (from == CHAIN_WHO || from == CHAIN_ORDER || from == CHAIN_ORDER_OURO)) {
        MpPick *pick = &ch.made[ch.picks % MP_PICKS];
        *pick = (MpPick){.menu = (uint8_t)from, .cursor = {0xff, 0xff}, .buttons = 1u << B_PLUS};
        mp_client_chain_pick(ch.session, ch.round, ch.picks, pick);
    }
    if (from != CHAIN_PAIR_END || !chain_result.controller || ch.aborted) return;
    if (state[CHAIN_PHASE] == CHAIN_REACTIVATED) {
        c->x[23] = CHAIN_REACTIVATED;
        c->x[22] = 1;
    } else if (state[CHAIN_PHASE] == CHAIN_PAIR_END) {
        if (chain_result.controller > 0) {
            chain_result.reactivation = (MpChainReactivation){.round = ch.round, .paired = 1};
            chain_result.pair_closed = ch.round;
        } else {
            chain_result.pair_waiting = 1;
            c->x[23] = CHAIN_PAIR_END;
            c->x[22] = 1;
        }
    }
}

// Native phase 105 polls the Art animation before evaluating order TP.
void mp_game_chain_score(Cpu *c) {
    uint64_t busy = rt_call(c, MOD_MAIN_BASE + FN_CHAIN_ART_BUSY, 3, c->x[0], c->x[1], c->x[2]);
    ch.art_busy = (uint8_t)(busy & 1);
    if (!(busy & 1) && chain_result.controller >= 0 && !ctr.scored_from) ctr.scored_from = 3;
    if (!(busy & 1) && chain_result.controller > 0) {
        uint64_t battle = world_rd64(world_rd64(MOD_MAIN_BASE + BATTLE));
        ch.score = (uint32_t)rt_call(c, MOD_MAIN_BASE + FN_CHAIN_SCORE, 1, c->x[19]);
        ch.art_gain = (uint32_t)rt_call(c, MOD_MAIN_BASE + FN_CHAIN_GET_ART_TP, 1, world_rd64(battle + 8));
    }
    if (!(busy & 1) && chain_result.controller < 0 && !ch.aborted) {
        if (!chain_has_outcome(&chain_result.received)) {
            busy = 1;
        } else {
            uint64_t battle = world_rd64(world_rd64(MOD_MAIN_BASE + BATTLE));
            if (!ctr.scored_from) ctr.scored = chain_result.received, ctr.scored_from = chain_result.received_from;
            ch.score = chain_result.received.tp;
            ch.scored = ch.picks;
            rt_call(c, MOD_MAIN_BASE + FN_CHAIN_SET_TP, 2, world_rd64(battle + 8), (uint64_t)ch.score);
            rt_call(c, MOD_MAIN_BASE + FN_CHAIN_SET_ART_TP, 2, world_rd64(battle + 8), (uint64_t)chain_result.received.gain);
        }
    }
    c->x[0] = busy;
}

// Keep the native post-Art timer running until every game finishes and the controller rolls the next order.
void mp_game_chain_timer(Cpu *c) {
    uint8_t *state = (uint8_t *)(uintptr_t)c->x[19];
    int regular_finish = state[CHAIN_PHASE] == CHAIN_FINISH && state[CHAIN_ORDER_CUR] < 3 && !(state[CHAIN_ORDERS + state[CHAIN_ORDER_CUR] * 0x12 + 17] & 0x18);
    if (!ch.wait_finish && (!ch.remote_flow || ch.aborted || (ch.checked == ch.picks && (!regular_finish || ch.ended || ch.offer > ch.round)))) return;
    float remaining, delta;
    memcpy(&remaining, &c->v[0], sizeof remaining);
    memcpy(&delta, &c->v[8], sizeof delta);
    if (remaining <= delta) {
        remaining = delta + 0.0001f;
        memcpy(&c->v[0], &remaining, sizeof remaining);
    }
}

void mp_game_chain_height(Cpu *c) {
    if (ch.joined == CHAIN_ACTIVE && !ch.aborted && c->x[19] == world_rd64(world_rd64(MOD_MAIN_BASE + CHAIN))) {
        // The starter validates this target's height. Local launch animations may place it above a fighter.
        memcpy(&c->v[0], (const void *)(uintptr_t)(c->x[22] + 0x84), sizeof(float));
    }
}

// The fighter (state row 0's actor) and the target a Chain Attack's start check (FN_CHAIN_DONE) reads, for the log:
// flag bytes +0x185..+0x18a of each actor (the check needs the fighter's +0x187 bit 1 and the target's +0x18a bit 0,
// main+0x1a9d08 and main+0x1a5f28) and whether main+0x1b6a10 calls each down, then each row's used bit (+0x172 bit 0;
// the check ends the Chain Attack when every row has it).
static void chain_check_line(Cpu *c, const uint8_t *state, char *out, size_t size) {
    uint64_t actors = world_rd64(world_rd64(MOD_MAIN_BASE + ACTORS));
    uint64_t fighter = actors ? rt_call(c, MOD_MAIN_BASE + FN_CHAIN_FIGHTER, 2, actors, (uint64_t)state[CHAIN_FIGHTER_ACTOR]) : 0;
    uint32_t target_handle;
    memcpy(&target_handle, state, sizeof target_handle);
    uint64_t target = actors && target_handle ? rt_call(c, MOD_MAIN_BASE + 0x1f25ac, 2, actors, (uint64_t)target_handle) : 0;
    uint8_t ff[6] = {0}, tf[6] = {0};
    if (fighter) memcpy(ff, (const void *)(uintptr_t)(fighter + 0x185), 6);
    if (target) memcpy(tf, (const void *)(uintptr_t)(target + 0x185), 6);
    int fdown = fighter ? (int)(rt_call(c, MOD_MAIN_BASE + FN_ACTOR_DOWN, 2, fighter, (uint64_t)0) & 1) : -1;
    int tdown = target ? (int)(rt_call(c, MOD_MAIN_BASE + FN_ACTOR_DOWN, 2, target, (uint64_t)0) & 1) : -1;
    unsigned used = 0;
    for (int i = 0; i < state[CHAIN_FIGHTER_N] && i < MP_CHARS; i++)
        if (state[CHAIN_FLAGS + i * CHAIN_FIGHTER] & CHAIN_USED_BIT) used |= 1u << i;
    snprintf(out, size, "fighter character %u actor %u (%s) flags %02x %02x %02x %02x %02x %02x down %d; target %#x (%s) flags "
             "%02x %02x %02x %02x %02x %02x down %d; %u rows, used %#x", state[CHAIN_FIGHTER_CHR], state[CHAIN_FIGHTER_ACTOR],
             fighter ? "found" : "none", ff[0], ff[1], ff[2], ff[3], ff[4], ff[5], fdown, target_handle, target ? "found" : "none",
             tf[0], tf[1], tf[2], tf[3], tf[4], tf[5], tdown, state[CHAIN_FIGHTER_N], used);
}

// FN_CHAIN_DONE at a round's end (phases 111/112, main+0x1a4f34) and at a round's start (phases 50/150, main+0x1a4dcc
// and main+0x1a5f34): a game that follows another's Chain Attack takes that game's answer. Its own copy of the target
// and of the starter's fighters can fail the check while the starter's pass it: in run cont380 Bea's game went from
// phase 150 straight to the end in all three one-round Chain Attacks Ann started on Z∞ (trace "150>201"), so it played
// none of their Arts and orders and none of their heals reached Bea's characters, while Ann's game played the round.
void mp_game_chain_check(Cpu *c) {
    int resolved = ch.remote_flow && !ch.aborted && ch.checked == ch.picks;
    uint64_t ended = rt_call(c, MOD_MAIN_BASE + FN_CHAIN_DONE, 3, c->x[0], c->x[1], c->x[2]);
    if (resolved) {
        if ((ended & 1) && !ch.ended) {
            static uint64_t said_ns;
            if (mp_log_due(&said_ns, plat_now_ns(), 5000)) {
                char line[320];
                const uint8_t *state = (const uint8_t *)(uintptr_t)c->x[0];
                chain_check_line(c, state, line, sizeof line);
                rt_log("mp: chain attack: phase %u: this game's own check would end the Chain Attack, %s's goes on, so it "
                       "goes on here: %s", state[CHAIN_PHASE], ch.picker[0] ? ch.picker : ch.starter, line);
            }
        }
        ended = ch.ended;
    } else {
        ch.checked = ch.picks;
        ch.ended = (uint8_t)(ended & 1);
    }
    c->x[0] = ended;
    ctr.checked = (int8_t)(resolved << 1 | (ended & 1));
}

void mp_chain_share(Cpu *c, uint64_t g, const MpView *v, MpPose *me, int *take_on, uint64_t *take_buttons) {
    const char *test = cfg_get("XC3_MP_CHAIN");
    const char *my_name = mp_client_name();
    uint64_t now = plat_now_ns();
    uint64_t battle = world_rd64(world_rd64(MOD_MAIN_BASE + BATTLE));
    uint64_t chain = world_rd64(world_rd64(MOD_MAIN_BASE + CHAIN));
    int own = chain && mp_in_chain();
    uint32_t own_target = 0;
    if (own) {
        plat_mem_read(chain, &own_target, sizeof own_target);
        for (int index = 0; index < me->foes_n && index < combat.foe_handles_n; index++) {
            if (combat.foe_handles[index] == own_target) me->chain_target = (uint8_t)(index + 1);
        }
    }
    __atomic_store_n(&mp_in_chain_now, own, __ATOMIC_RELAXED);

    int theirs = 0;
    uint32_t offered = 0;
    float most = 0;
    const MpPose *best_starter = NULL;
    const char *best_starter_name = NULL;
    for (int i = 0; i < v->peers_n; i++) {
        const MpPose *p = &v->peers[i].pose;
        if (mp_party_find(&v->party, v->peers[i].name) < 0 || p->map != me->map) continue;
        int current = ch.joined != CHAIN_NONE && p->chain_session == ch.session && mp_name_eq(ch.starter, v->peers[i].name);
        if (!current && !mp_in_range(me->pos, p->pos)) continue;
        if (p->gauge > most) most = p->gauge;
        uint32_t target = 0;
        if (!current) {
            if (!(p->flags & MP_POSE_CHAIN) || (p->flags & MP_POSE_PAUSED) || p->event[0] || !p->chain_session || p->chain_session == ch.finished_session) continue;
            if (ch.joined != CHAIN_NONE && (!own || mp_name_cmp(v->peers[i].name, ch.starter) >= 0)) continue;
            if (world_event() || mp_elapsed_ns(now, v->peers[i].ns) >= SEC_NS || p->round > 1 || p->chain_phase < 2 || p->chain_phase >= CHAIN_END) continue;
            target = chain_target_handle(g, me, p);
            if (!target || (own && target != own_target)) continue;
        }
        theirs = 1;
        if (!best_starter_name || mp_name_cmp(v->peers[i].name, best_starter_name) < 0) {
            best_starter = p;
            best_starter_name = v->peers[i].name;
            offered = target;
        }
    }

    if (ch.joined == CHAIN_PENDING) {
        if (own) ch.joined = CHAIN_ACTIVE;
        else if (!theirs || mp_elapsed_ns(now, ch.pending_at) > 5 * SEC_NS) ch.joined = CHAIN_NONE;
    } else if (ch.joined == CHAIN_ACTIVE && !own) {
        ch.joined = CHAIN_NONE;
    }

    // Simultaneous chain starters tie-break by lowest case-insensitive name.
    if (own && ch.joined == CHAIN_NONE && best_starter_name && mp_name_cmp(best_starter_name, my_name) < 0)
        ch.joined = CHAIN_ACTIVE;
    const MpPose *starter = ch.joined == CHAIN_ACTIVE ? best_starter : NULL;
    if (starter) ch.session = starter->chain_session;
    else if (own && !ch.session) ch.session = (uint32_t)now | 1;
    if (starter && !mp_name_eq(ch.starter, best_starter_name)) snprintf(ch.starter, sizeof ch.starter, "%s", best_starter_name);
    chain_hp_watch(c, g, v, own ? (const uint8_t *)(uintptr_t)chain : NULL, now);
    if (!own) __atomic_store_n(&chain_fwd_mask, 0, __ATOMIC_RELAXED);

    int active = own || theirs;
    int fights = battle && (me->flags & MP_POSE_BATTLE);
    if (battle) {
        float *gauge = (float *)(uintptr_t)(battle + GAUGE);
        // A member's gauge is taken only CHAIN_GAUGE_REST_NS after this game's last Chain Attack: the games leave it
        // frames apart, and one still showing its full gauge filled this game's again at once. Run cont287: the party
        // started a Chain Attack 11 s after the last one ended, three in four minutes, and Moebius Y lost no HP to them.
        static uint64_t chain_left_ns;
        if (ch.chained && !active) *gauge = 0, chain_left_ns = now;
        else if (fights && !active && most > *gauge && (!chain_left_ns || mp_elapsed_ns(now, chain_left_ns) >= CHAIN_GAUGE_REST_NS)) *gauge = most;
        if (best_starter && ((offered && !own) || (starter && *(uint8_t *)(uintptr_t)(chain + CHAIN_PHASE) == CHAIN_FINISH))) {
            // Native order generation checks the remaining gauge before offering another round.
            *gauge = best_starter->gauge;
        }
        me->gauge = fights && mp_finite_f(*gauge) && *gauge >= 0 ? *gauge : 0;
    }
    ch.chained = (uint8_t)active;
    ch.fought = (me->flags & MP_POSE_BATTLE) ? ch.fought + 1 : 0;

    if (own) {
        uint8_t *state = (uint8_t *)(uintptr_t)chain, *phase = state + CHAIN_PHASE;
        me->chain_session = ch.session;
        if (starter && *phase == 2 && !ch.roster_set && (state[CHAIN_BITS + 3] & 4)) {
            chain_match_roster(c, g, state, starter->chain_roster);
        }
        int idx = mp_me_in(&v->party);
        int is_offer = *phase == CHAIN_OFFER || *phase == CHAIN_OFFER_OURO;
        int is_order = *phase == CHAIN_ORDER || *phase == CHAIN_ORDER_OURO;
        int offering = is_offer || is_order;
        int choosing = is_order || *phase == CHAIN_WHO;
        if (ch.joined == CHAIN_NONE) {
            // XC3 validates the target and fighters during the intro, then sets bit 26 at main+0x1a9170.
            if ((*phase > 2 && *phase < CHAIN_END) || (*phase == 2 && (state[CHAIN_BITS + 3] & 4))) {
                me->flags |= MP_POSE_CHAIN;
                me->chain_mode = state[CHAIN_MODE];
                for (int i = 0; i < state[CHAIN_FIGHTER_N] && i < MP_CHARS; i++) me->chain_roster[i] = state[CHAIN_FIGHTER_CHR + i * CHAIN_FIGHTER];
            }
        }
        if (offering && !ch.was) {
            ch.round++;
            ch.score = ch.art_gain = 0;
            __atomic_store_n(&sChainGradeTp, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&sChainShownGrade, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&sChainTally, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&sChainPeerTally, 0, __ATOMIC_RELAXED);
            chain_result.hit_count = 0;
            ch.picks = ch.scored = ch.checked = ch.ended = ch.finisher_ready = 0;
            ch.chose = 0;
            ch.chose_mine = 0;
            ch.barrier_at = 0;
            ch.picked_at = now;
            int owner = ch.last < MP_CHARS ? v->party.owner[ch.last] : -1;
            const MpPose *owner_peer = chain_member(v, me->map, owner);
            const char *picker = ch.joined == CHAIN_NONE ? my_name : ch.starter;
            if (owner_peer && owner_peer->chain_phase < CHAIN_END) picker = v->party.m[owner].name;
            snprintf(ch.picker, sizeof ch.picker, "%s", picker);
        }
        if (*phase == CHAIN_ATTACKED && !ch.remote_flow) {
            int ls = chain_fighter_slot(state, state[CHAIN_CURSOR]);
            if (ls >= 0) ch.last = (uint8_t)ls;
        }
        ch.was = (uint8_t)offering;

        const MpPose *chooser = NULL;
        int who = chain_round_picker(v, starter, me->map, idx, &chooser, now);
        const MpPose *flow = ch.round ? chooser : starter;
        ch.remote_flow = ch.round ? who != idx : starter != NULL;
        if (flow && flow->chain_offer > ch.offer) {
            memcpy(ch.offers, flow->orders, sizeof ch.offers);
            memcpy(ch.pair, flow->chain_pair, sizeof ch.pair);
            ch.offer = flow->chain_offer;
        }
        if (flow && flow->round == ch.round && flow->chain_checked <= ch.picks) {
            ch.checked = flow->chain_checked;
            ch.ended = flow->chain_ended;
        } else if (flow && flow->round > ch.round && *phase == CHAIN_FINISH) {
            ch.checked = ch.picks;
            ch.ended = 0;
        }

        uint8_t fighter_n = state[CHAIN_FIGHTER_N];
        if (fighter_n > MP_CHARS) fighter_n = MP_CHARS;
        uint8_t ord_n = state[CHAIN_ORDERS + MP_ORDERS - 1];
        uint8_t ord_lim = ord_n <= 3 ? ord_n : 0;
        int order_cursor = is_order ? ui_mouse_chain_order_cursor() : -1;
        uint8_t cur_pos = is_order ? (order_cursor >= 0 ? (uint8_t)order_cursor : state[CHAIN_ORDER_CUR]) : state[CHAIN_CURSOR];
        int cur_slot = is_order ? (int)cur_pos : chain_fighter_slot(state, cur_pos);
        if (!is_order) ch.order_selected = 0;
        else if (ch.order_selected) {
            cur_pos = ch.order_selected - 1;
            cur_slot = cur_pos;
        }
        uint8_t cur_key = (choosing && cur_slot >= 0) ? (uint8_t)cur_slot : 0xff;

        uint16_t face = (uint16_t)(input_held() & CHAIN_FACE_MASK);
        uint16_t fresh = (uint16_t)(face & ~ch.held_face);
        uint8_t cur_menu = choosing ? *phase : 0;
        int menu_new = cur_menu != ch.chose;
        if (menu_new) ch.order_confirmed = 0;
        if (ch.chose && menu_new) {
            if (ch.chose == CHAIN_WHO) {
                __atomic_fetch_and(&sChainTally, UINT32_MAX, __ATOMIC_RELAXED);
                __atomic_fetch_and(&sChainPeerTally, UINT32_MAX, __ATOMIC_RELAXED);
            }
            if (ch.chose_mine && ch.made[ch.picks % MP_PICKS].buttons != (1u << B_PLUS)) {
                MpPick *fin = &ch.made[ch.picks % MP_PICKS];
                int was_who = ch.chose == CHAIN_WHO;
                uint16_t mask = was_who ? CHAIN_ART_MASK : CHAIN_FACE_MASK;
                if (fresh & mask) fin->buttons = (uint16_t)(fresh & mask);
                else if (ch.auto_face & mask) fin->buttons = (uint16_t)(ch.auto_face & mask);
                else if (!(fin->buttons & mask)) fin->buttons = (uint16_t)(1u << (was_who ? B_X : B_A));
            }
            if (ch.picks < 255) ch.picks++;
            ch.picked_at = now;
            ch.chose_mine = 0;
            ch.auto_face = 0;
            ch.barrier_at = 0;
        }
        if (menu_new) ch.held_face = face;
        else ch.held_face &= face;
        fresh = (uint16_t)(face & ~ch.held_face);
        MpPick *mine = &ch.made[ch.picks % MP_PICKS];
        if (cur_menu && menu_new) *mine = (MpPick){0};
        if (choosing && who == idx && cur_key != 0xff) {
            mine->menu = *phase;
            mine->cursor[0] = cur_key;
            mine->cursor[1] = cur_pos;
            uint16_t mask = *phase == CHAIN_WHO ? CHAIN_ART_MASK : CHAIN_FACE_MASK;
            if (is_order) mine->buttons = ch.order_selected ? (1u << B_A) : 0;
            else if (fresh & mask) mine->buttons = (uint16_t)(fresh & mask);
            ch.chose_mine = 1;
        }
        ch.chose = cur_menu;
        const MpPose *score_source = chooser && chooser->round == ch.round ? chooser : NULL;
        int committed = score_source && chain_has_outcome(&score_source->chain_outcome);
        if (score_source && ((choosing && menu_new) || (*phase == CHAIN_SCORE && committed && !chain_has_outcome(&chain_result.received))) &&
            score_source->chain_target && score_source->chain_target <= score_source->foes_n) {
            // Reconcile between Arts. Native hit reactions can leave a flying target at a different height.
            const MpFoe *target = &score_source->foes[score_source->chain_target - 1];
            uint32_t handle = 0;
            int8_t matches[MP_FOES];
            match_foes(me, score_source, matches);
            memcpy(&handle, state, sizeof handle);
            for (int index = 0; index < me->foes_n && index < combat.foe_handles_n; index++) {
                if (combat.foe_handles[index] == handle && matches[index] + 1 == score_source->chain_target && mp_dist2(target->pos, me->foes[index].pos) > 1.0f) {
                    mp_entity_place(c, g, handle, target->pos, target->yaw, -1, 1);
                    break;
                }
            }
        }

        me->round = ch.round;
        me->picks = ch.picks;
        me->chain_phase = *phase;
        me->chain_finisher_ready = ch.finisher_ready;
        me->chain_cur[0] = cur_key;
        me->chain_cur[1] = choosing ? cur_pos : 0xff;
        if (chain_result.session != me->chain_session) chain_result = (ChainResult){.session = me->chain_session};
        if (chooser && chain_has_outcome(&chooser->chain_outcome)) chain_result.received = chooser->chain_outcome, chain_result.received_from = 1;
        // The picker's pose carries its last outcomes too: a game still in the score phase of an earlier choice takes
        // its own from there. With only the latest outcome on the pose, a member's game that reached that phase after
        // the picker's had moved to the next choice waited for an outcome that never came: in run cont142 Bea's and
        // Cal's games stood at round 1 choice 2 (phase 105) while Ann's was at choice 3, every Chain Attack against
        // Ethel and Cammuravi took over three minutes, each of Ann's choices waiting out CHAIN_STALL_NS, and the
        // members' games left them.
        for (int k = 0; chooser && !chain_has_outcome(&chain_result.received) && k < MP_CHAIN_PAST; k++)
            if (chain_has_outcome(&chooser->chain_past[k])) chain_result.received = chooser->chain_past[k], chain_result.received_from = 2;
        if (chooser && chooser->chain_reactivation.round == ch.round) chain_result.received_reactivation = chooser->chain_reactivation;
        // A choice the picker's game took to the next one without scoring (its fighter made no Art there: phases
        // 101 > 112) still gets an outcome, the score as it stands, for the games that played an Art for it and wait
        // in the score phase. Run cont205: Ann's choice 2 went 55 > 101 > 112, Bea's game played it to phase 105,
        // waited 8 s for an outcome Ann's never sent, and left the Chain Attack.
        if (chain_result.controller > 0 && !ch.aborted && ch.picks && *phase == CHAIN_NEXT && !chain_has_outcome(&chain_result.outcome)) {
            chain_result.outcome = (MpChainOutcome){.round = ch.round, .pick = ch.picks, .status = 1, .tp = ch.score};
            memcpy(&chain_result.outcome.ratio, state + CHAIN_RATIO, sizeof chain_result.outcome.ratio);
        }
        me->chain_outcome = chain_result.outcome;
        if (chain_result.outcome.status) chain_result.past[chain_result.outcome.pick % MP_CHAIN_PAST] = chain_result.outcome;
        memcpy(me->chain_past, chain_result.past, sizeof me->chain_past);
        me->chain_reactivation = chain_result.reactivation;
        int shared = me->chain_session && ch.round && idx >= 0 && v->party.n > 1 && !ch.aborted;
        chain_result.controller = shared && who >= 0 ? (who == idx ? 1 : -1) : 0;
        chain_trace_step(*phase);
        chain_fwd_update(v, me, own);
        if (chain_result.pair_waiting && (*phase == CHAIN_PAIR_END || *phase == CHAIN_PAIR_END - 1)) {
            chain_close_pair(c, state);
            me->chain_phase = *phase;
        }
        chain_result.wait_result = score_source && score_source->chain_phase < CHAIN_END;
        chain_result.hp_mask = 0;
        if (shared) {
            chain_damage_share(state, v, me);
            int overkill = !!(state[CHAIN_BITS] & CHAIN_OVERKILL_BIT);
            if (!overkill && committed && score_source->chain_overkill_active && score_source->picks == ch.picks &&
                ch.picks && *phase >= CHAIN_SCORE && *phase < CHAIN_END) {
                // A replayed Art may miss. Once its score settles, run XC3's lethal-hit transition with its default attacker.
                rt_call(c, MOD_MAIN_BASE + FN_CHAIN_OVERKILL, 3, chain, (uint64_t)0, (uint64_t)0);
                overkill = !!(state[CHAIN_BITS] & CHAIN_OVERKILL_BIT);
            }
            if (chain_result.controller > 0 || score_source) chain_hp_share(me, score_source, overkill || *phase >= CHAIN_END);
            if (chain_result.controller > 0) {
                me->chain_overkill_active = (uint8_t)overkill;
                memcpy(me->chain_overkill, state + CHAIN_OVERKILL, sizeof me->chain_overkill);
            } else if (score_source && (overkill || *phase >= CHAIN_END)) {
                if (*phase >= CHAIN_END) state[CHAIN_BITS] = (uint8_t)((state[CHAIN_BITS] & ~CHAIN_OVERKILL_BIT) | (score_source->chain_overkill_active * CHAIN_OVERKILL_BIT));
                memcpy(state + CHAIN_OVERKILL, score_source->chain_overkill, sizeof score_source->chain_overkill);
            }
        }
        int same_pick = score_source && score_source->picks == ch.picks;
        uint16_t pick_tag = ((uint16_t)ch.round << 8) | ch.picks;
        if (who == idx) {
            uint64_t grade = __atomic_load_n(&sChainGradeTp, __ATOMIC_ACQUIRE);
            if (ch.picks && (grade & CHAIN_TP_READY) && (uint16_t)(grade >> 32) == pick_tag) {
                ch.score = (uint32_t)grade;
                ch.scored = ch.picks;
            }
            else if (chain_has_outcome(&chain_result.outcome)) {
                ch.score = chain_result.outcome.tp;
                ch.scored = ch.picks;
            }
            me->chain_score = ch.score;
            me->chain_scored = ch.scored;
        } else if (same_pick || (score_source && score_source->chain_scored == ch.picks)) {
            ch.score = score_source->chain_score;
            ch.scored = score_source->chain_scored;
        }
        if (chain_result.controller > 0) {
            uint64_t tally = __atomic_load_n(&sChainTally, __ATOMIC_RELAXED);
            me->chain_order_tp = (uint32_t)tally;
            me->chain_art_tp = (uint32_t)(tally >> 32);
        }
        else if (same_pick) {
            __atomic_store_n(&sChainPeerTally, ((uint64_t)score_source->chain_art_tp << 32) | score_source->chain_order_tp, __ATOMIC_RELAXED);
        }
        else if (*phase == CHAIN_SCORE && chain_has_outcome(&chain_result.received)) {
            const MpChainOutcome *outcome = &chain_result.received;
            __atomic_store_n(&sChainPeerTally, ((uint64_t)outcome->gain << 32) | outcome->tp, __ATOMIC_RELAXED);
        }
        uint64_t grade = chain_result.controller > 0 ? CHAIN_TP_LOCAL | ((uint64_t)pick_tag << 32) | ch.session : 0;
        if (chain_result.controller < 0) {
            grade = CHAIN_TP_REMOTE | ((uint64_t)pick_tag << 32);
            if (chain_has_outcome(&chain_result.received)) grade |= CHAIN_TP_READY | chain_result.received.tp;
            else if (ch.scored == ch.picks) grade |= CHAIN_TP_READY | ch.score;
        }
        if (grade && ch.picks && ((*phase >= CHAIN_SCORE && *phase <= CHAIN_NEXT) || *phase == 153 || *phase == 154 || (*phase >= 180 && *phase <= 183))) {
            grade |= CHAIN_TP_CUE;
        }
        __atomic_store_n(&sChainDisplayTp, grade, __ATOMIC_RELEASE);
        me->chain_offer = ch.offer;
        me->chain_checked = ch.checked;
        me->chain_ended = ch.ended;
        memcpy(me->picker, ch.picker, sizeof me->picker);
        // A game that left the shared Chain Attack gets no more picks from the others: its own player picks (and its
        // bot presses) until the native Chain Attack ends. Run cont204: Cal's game left at round 1 choice 4 (phase 56,
        // waiting for a fighter), its pose still named Bea as the picker, and its Chain Attack stood for twelve minutes
        // while its copy of t2492, which it ran, kept 13922 HP that the other games had already taken.
        if (ch.aborted) snprintf(me->picker, sizeof me->picker, "%s", mp_client_name());
        memcpy(me->orders, ch.offers, sizeof ch.offers);
        if (!starter && ch.joined == CHAIN_ACTIVE) {
            ch.aborted = 1;
            ch.ended = 1;
            ch.checked = ch.picks;
        }
        // A starter whose game has ended its Chain Attack is gone as well, though its pose keeps the session and its last
        // round and choice (the end of mp_chain_share writes phase 204 and the terminal record). Run cont248: Cal's game
        // started a Chain Attack and ended it at round 1 choice 5; Ann's and Bea's games, joined at the same round and
        // choice, were not behind it and waited sixteen minutes in phase 54 for Cal's next pick. The grace lets the
        // natural end, which the starter's game reaches a moment first, play out here.
        if (starter && ch.joined == CHAIN_ACTIVE && starter->chain_phase >= CHAIN_END && *phase < CHAIN_END) {
            if (!ch.starter_end_at) ch.starter_end_at = now ? now : 1;
            else if (mp_elapsed_ns(now, ch.starter_end_at) >= CHAIN_STARTER_ENDED_NS && !ch.aborted) {
                rt_log("mp: chain attack: %s's game ended its Chain Attack (phase %u) %u s ago and this one stands at round %u "
                       "choice %u (phase %u): this game leaves the Chain Attack", ch.starter, starter->chain_phase,
                       (unsigned)(CHAIN_STARTER_ENDED_NS / SEC_NS), ch.round, ch.picks, *phase);
                ch.aborted = 1;
                ch.ended = 1;
                ch.checked = ch.picks;
            }
        } else {
            ch.starter_end_at = 0;
        }
        // A joined game that stands still (the same round, choice and phase) for CHAIN_STALL_NS while the starter's has
        // gone past it does not catch up: the starter's pose carries only its latest choices and scores, so the one
        // this game waits for never comes. In run cont67 Bea's game stayed at round 1's first choice (phase 105, all
        // seven fighters free) for 11 minutes while the starter's went to round 3, and each of the starter's choices
        // waited CHAIN_STALL_NS for her game. It leaves the Chain Attack as for a starter who is gone; aborted, it no
        // longer waits for a shared choice or score.
        uint32_t behind_key = (uint32_t)ch.round << 16 | (uint32_t)ch.picks << 8 | *phase;
        if (starter && ch.joined == CHAIN_ACTIVE && (starter->round > ch.round || (starter->round == ch.round && starter->picks > ch.picks))) {
            if (!ch.behind_at || ch.behind_key != behind_key) ch.behind_at = now ? now : 1, ch.behind_key = behind_key, ch.behind_said = 0;
            if (mp_elapsed_ns(now, ch.behind_at) >= 10 * SEC_NS && !ch.behind_said) {
                // What this game waits for: the starter's record of this choice, which chain_pick_for takes only when
                // its menu is this game's phase; in the score phase (105, mp_game_chain_score), the picker's outcome
                // of this choice, which counts only while the picker's pose carries this round and choice (run cont105:
                // Bea's game stood in phase 105 for 60 s, and this line did not say which outcome it had).
                const MpPick *pk = &starter->pick[ch.picks % MP_PICKS];
                const MpChainOutcome *po = chooser ? &chooser->chain_outcome : NULL, *got = &chain_result.received;
                ch.behind_said = 1;
                rt_log("mp: chain attack: this game has stood at round %u choice %u (phase %u, picker %s, choosing %d) for 10 s; "
                       "%s's game is at round %u choice %u (phase %u); its record of choice %u: menu %u cursor %u buttons %#x art %u; "
                       "the picker's outcome: %s round %u choice %u status %u; received here: round %u choice %u status %u; Art busy %d",
                       ch.round, ch.picks, *phase, ch.picker, choosing, ch.starter, starter->round, starter->picks,
                       starter->chain_phase, ch.picks, pk->menu, pk->cursor[0], pk->buttons, pk->art,
                       po ? "" : "(no picker's pose)", po ? po->round : 0, po ? po->pick : 0, po ? po->status : 0,
                       got->round, got->pick, got->status, ch.art_busy);
            }
            // The wait cannot end when the picker's game is in a later round while this one stands in a menu or the
            // score phase of this round (the picker makes no more choices here, and chain_pick_for takes a record only
            // of this round), or when this one waits in the score phase for an outcome the picker's pose has passed:
            // its past outcomes hold later choices of this round but not this one. Run cont171: games waited the full
            // CHAIN_STALL_NS each time, and the picker's game waited for them (wait_finish), a minute per choice.
            int waits = choosing || *phase == CHAIN_SCORE;
            int past_mine = 0, past_later = 0;
            for (int k = 0; chooser && k < MP_CHAIN_PAST; k++) {
                const MpChainOutcome *q = &chooser->chain_past[k];
                if (!q->status || q->round != ch.round) continue;
                if (q->pick == ch.picks) past_mine = 1;
                else if (q->pick > ch.picks) past_later = 1;
            }
            int sure = waits && ((chooser && chooser->round > ch.round) ||
                                 (*phase == CHAIN_SCORE && !chain_has_outcome(&chain_result.received) && past_later && !past_mine));
            uint64_t limit = sure ? CHAIN_STALL_SURE_NS : CHAIN_STALL_NS;
            if (mp_elapsed_ns(now, ch.behind_at) >= limit) {
                if (!ch.aborted)
                    rt_log("mp: chain attack: %s's game is at round %u choice %u and this one has stood at round %u choice %u "
                           "(phase %u) for %u s%s: this game leaves the Chain Attack", ch.starter, starter->round, starter->picks,
                           ch.round, ch.picks, *phase, (unsigned)(limit / SEC_NS),
                           sure ? ", and the picker's game has gone past what it waits for" : "");
                ch.aborted = 1;
                ch.ended = 1;
                ch.checked = ch.picks;
            }
        } else {
            ch.behind_at = 0;
        }
        // Every menu an aborted Chain Attack reaches closes. XC3 must finish the intro or current Art before aborting.
        if (ch.aborted && choosing) state[CHAIN_BITS + 2] |= 0x10;
        // An aborted Chain Attack that stands in one phase for CHAIN_ABORT_STUCK_NS goes to CHAIN_END, the native end.
        // Run cont222: Cal's game left the shared Chain Attack at round 1 choice 6 in phase 56, which has no entry in the
        // native phase dispatch (main+0x1a4d94: the default keeps the phase) and is no menu, so the exit bit above never
        // came; it stood there for fifteen minutes, and its copy of t2492, which it ran, held every game's battle open.
        // Phase 201 written by hand into that game ended its Chain Attack (201, 203, then 0) within two seconds.
        // Any Chain Attack that stands at one round, choice and phase for CHAIN_STUCK_NS goes there too. Run cont251:
        // Cal's game started a Chain Attack of its own on t3391, which Ann's game ran and defeated during it; Cal's copy
        // followed to 0 HP, the defeat waited for the Chain Attack's end (mp_combat_take_defeats), and the Chain Attack
        // stood in phase 54 (who fights next, no menu shown) at round 1 choice 5 for fourteen minutes.
        uint32_t stuck_key = (uint32_t)ch.round << 16 | (uint32_t)ch.picks << 8 | *phase;
        uint64_t stuck_limit = ch.aborted ? CHAIN_ABORT_STUCK_NS : CHAIN_STUCK_NS;
        if (ch.stuck_phase != *phase || ch.stuck_key != stuck_key || ch.stuck_aborted != ch.aborted) {
            ch.stuck_phase = *phase;
            ch.stuck_key = stuck_key;
            ch.stuck_aborted = ch.aborted;
            ch.stuck_at = now ? now : 1;
            ch.stuck_said = 0;
        } else if (*phase < CHAIN_END && mp_elapsed_ns(now, ch.stuck_at) >= stuck_limit) {
            if (!ch.stuck_said) {
                ch.stuck_said = 1;
                if (ch.aborted)
                    rt_log("mp: chain attack: this game left the shared Chain Attack and has stood in phase %u for %u s: ending it",
                           *phase, (unsigned)(stuck_limit / SEC_NS));
                else
                    rt_log("mp: chain attack: this game's Chain Attack has stood at round %u choice %u (phase %u, picker %s) for "
                           "%u s: ending it", ch.round, ch.picks, *phase, ch.picker, (unsigned)(stuck_limit / SEC_NS));
            }
            *phase = CHAIN_END;
        }
        // The active picker owns native TP and fighter reactivation rolls for this order.
        uint8_t used_mask = (1u << MP_CHARS) - 1, alive_mask = 0;
        int settled = (*phase == CHAIN_NEXT || *phase == CHAIN_FINISH) && same_pick && committed;
        for (int s = 0; s < MP_CHARS; s++) {
            uint32_t h = mp_member_of(g, s);
            if (h && mp_hp_get(c, g, h) > 0) alive_mask |= (uint8_t)(1u << s);
        }
        memcpy(me->chain_pair, ch.pair, sizeof ch.pair);
        for (int i = 0; i < fighter_n; i++) {
            int ps = chain_fighter_slot(state, i);
            if (ps < 0 || ps >= MP_CHARS) continue;
            if (!(state[CHAIN_FLAGS + i * CHAIN_FIGHTER] & CHAIN_USED_BIT)) used_mask &= (uint8_t)~(1u << ps);
            uint16_t *tp = (uint16_t *)(state + CHAIN_TP + i * CHAIN_FIGHTER);
            if (who == idx) {
                me->tp[ps] = tp[0];
            } else if (settled || (choosing && same_pick && score_source->chain_phase == *phase)) {
                // Copy a settled score from the same decision, after both games applied their native bonuses.
                tp[0] = score_source->tp[ps];
                if (score_source->chain_phase == *phase) {
                    uint8_t *flags = &state[CHAIN_FLAGS + i * CHAIN_FIGHTER];
                    *flags = (uint8_t)((*flags & ~CHAIN_USED_BIT) | ((score_source->chain_used_mask >> ps) & 1));
                }
            }
        }
        if (who == idx) me->chain_used_mask = used_mask;
        if (ch.joined == CHAIN_NONE) {
            me->chain_alive_mask = alive_mask;
        } else if (starter && ch.round && starter->round == ch.round && (is_offer || choosing) &&
                   ch.rev_sync_round != ch.round) {
            ch.rev_sync_round = ch.round;
            for (int s = 0; s < MP_CHARS; s++) {
                if (!((starter->chain_alive_mask >> s) & 1) || ((alive_mask >> s) & 1)) continue;
                uint32_t h = mp_member_of(g, s);
                uint64_t actor = h ? mp_battle_actor(c, h) : 0;
                if (actor) {
                    float_arg(c, 0.5f);
                    rt_call(c, MOD_MAIN_BASE + FN_REVIVE, 3, actor, (uint64_t)0, (uint64_t)0);
                }
            }
        }
        // Let every enrolled game play the previous Art before accepting the next choice.
        int waiting_party = 0;
        ch.wait_finish = 0;
        if ((choosing || *phase == CHAIN_FINISH) && who == idx && v->party.n > 1) {
            if (!ch.barrier_at) ch.barrier_at = now;
            for (int i = 0; i < v->peers_n; i++) {
                const MpPose *pp = &v->peers[i].pose;
                if (mp_party_find(&v->party, v->peers[i].name) < 0 || pp->map != me->map) continue;
                if (pp->chain_phase >= CHAIN_END) continue;
                if (pp->chain_phase ? pp->chain_session != ch.session : !mp_in_range(me->pos, pp->pos)) continue;
                if (*phase == CHAIN_FINISH) {
                    if (pp->chain_phase && pp->round == ch.round && pp->chain_phase < CHAIN_FINISH) ch.wait_finish = 1;
                } else if (!pp->chain_phase) {
                    if (ch.round == 1 && !ch.picks && (pp->flags & MP_POSE_BATTLE) && mp_elapsed_ns(now, ch.barrier_at) < CHAIN_BARRIER_NS && me->chain_target &&
                        (chain_target_index(pp, me) >= 0 || mp_dist2(pp->pos, me->foes[me->chain_target - 1].pos) < JOIN_FIGHT_RANGE * JOIN_FIGHT_RANGE))
                        waiting_party = 1;
                } else if (pp->round < ch.round || (pp->round == ch.round && (pp->picks < ch.picks || (pp->picks == ch.picks && pp->chain_phase != *phase)))) {
                    waiting_party = 1;
                }
            }
            if (mp_elapsed_ns(now, ch.barrier_at) >= CHAIN_STALL_NS) waiting_party = ch.wait_finish = 0;
        }

        const MpPick *next = NULL;
        int next_idx = -1;
        const MpPick *cand = choosing ? chain_pick_for(chooser, *phase) : NULL;
        if (cand && cand->buttons == (1u << B_PLUS)) {
            // Both native pickers close their HUD and enter the result when this exit bit is set.
            state[CHAIN_BITS + 2] |= 0x10;
        }
        else if (cand) {
            int target_i = is_order ? (int)cand->cursor[0] : chain_find_fighter(state, (int)cand->cursor[0]);
            int lim = is_order ? (int)ord_lim : (int)fighter_n;
            if (target_i < 0 && !is_order && cand->art && cand->cursor[0] < MP_CHARS && fighter_n) {
                // Saves with a different party can lack the selected fighter's actor entirely.
                target_i = 0;
                while (target_i + 1 < fighter_n && (state[CHAIN_FLAGS + target_i * CHAIN_FIGHTER] & CHAIN_USED_BIT)) target_i++;
            }
            if (target_i >= 0 && target_i < lim) {
                if (!is_order) state[CHAIN_FLAGS + target_i * CHAIN_FIGHTER] &= (uint8_t)~CHAIN_USED_BIT;
                next = cand;
                next_idx = target_i;
            }
        }

        if (!choosing || waiting_party) ch.shown_at = 0;
        else if (menu_new || !ch.shown_at) ch.shown_at = now;
        uint64_t shown_ns = choosing && !waiting_party && ch.shown_at ? mp_elapsed_ns(now, ch.shown_at) : 0;
        int follows = choosing && who != idx;
        int late = choosing && who == idx && idx >= 0 && shown_ns >= PICK_AUTO_NS;
        int free = *phase != CHAIN_WHO ||
                   (cur_pos < fighter_n && (state[CHAIN_FLAGS + cur_pos * CHAIN_FIGHTER] & CHAIN_USED_BIT) == 0);
        uint64_t phase_slot = shown_ns / 66000000ull;

        uint64_t press = 0;
        if (waiting_party) {
            press = 0;
        } else if (late) {
            if (!free) {
                press = 1ull << B_RIGHT;
            } else if (*phase == CHAIN_WHO) {
                static const int art_cycle[3] = {B_X, B_Y, B_B};   // B_A does nothing in phase 0x36
                press = 1ull << art_cycle[(phase_slot / 4) % 3];
            } else {
                press = 1ull << B_A;
            }
        } else if (next) {
            if (is_order) {
                if (!ch.order_confirmed) ch.order_confirmed = (uint8_t)ui_mouse_chain_order(c, next_idx, 1);
            } else if (next->art) {
                uint64_t channel = world_rd64(chain + 0x20);
                uint64_t callback = channel ? world_rd64(channel + 0x38) : 0;
                if (callback && world_rd64(callback + 8) == chain) {
                    uint32_t reply[3] = {state[CHAIN_FIGHTER_CHR + next_idx * CHAIN_FIGHTER], chain_replay_art(c, state, next_idx, next), 1};
                    sChainArtReply = reply;
                    rt_call(c, MOD_MAIN_BASE + 0x1b09c4, 1, callback);
                    sChainArtReply = NULL;
                    ch.last = next->cursor[0];
                }
            } else if (cur_pos == next_idx) {
                uint16_t mask = *phase == CHAIN_WHO ? CHAIN_ART_MASK : CHAIN_FACE_MASK;
                uint16_t btn = (uint16_t)(next->buttons & mask);
                press = btn ? (uint64_t)btn : (1ull << (*phase == CHAIN_WHO ? B_X : B_A));
            } else {
                press = chain_step_dir(cur_pos, next_idx, is_order ? ord_lim : fighter_n);
            }
        } else if (follows && chooser && chooser->round == ch.round && chooser->chain_cur[0] != 0xff &&
                   (chooser->chain_phase == *phase ||
                    (is_order && (chooser->chain_phase == CHAIN_ORDER || chooser->chain_phase == CHAIN_ORDER_OURO)))) {
            // Live remote cursor visualization: mirror picker's Order / Character highlight in real time before commit.
            int lim = is_order ? (int)ord_lim : (int)fighter_n;
            int live_idx = is_order ? (int)chooser->chain_cur[0] : chain_find_fighter(state, (int)chooser->chain_cur[0]);
            int live_free = is_order || (live_idx >= 0 && live_idx < lim &&
                                         (state[CHAIN_FLAGS + live_idx * CHAIN_FIGHTER] & CHAIN_USED_BIT) == 0);
            if (live_idx >= 0 && live_idx < lim && live_free && live_idx != cur_pos) {
                if (is_order) ui_mouse_chain_order(c, live_idx, 0);
                else press = chain_step_dir(cur_pos, live_idx, lim);
            }
        }

        if (late && (press & CHAIN_FACE_MASK)) ch.auto_face = (uint16_t)(press & CHAIN_FACE_MASK);
        if (menu_new || ch.replay_cursor != cur_pos || ch.replay_buttons != press) {
            ch.replay_at = 0;
            ch.replay_down = 0;
        }
        ch.replay_cursor = cur_pos;
        ch.replay_buttons = (uint16_t)press;
        // The runtime plays this game's Chain Attack menus while another member picks or every game catches up, except
        // while a lesson's tips card or message window is up: its A is the player's (run cont45: Bea's game showed the
        // "About Chain Arts" card with her input taken, and her Chain Attack never went on).
        if ((waiting_party || late || follows) && !mp_lesson_ui_open(g)) {
            *take_on = 1;
            uint64_t held = input_guest_held();
            if (press && ch.replay_down && (held & press) == press) {
                ch.replay_down = 0;
                ch.replay_at = now;
            }
            if (press && !(held & press) && (!late || !ch.replay_at || mp_elapsed_ns(now, ch.replay_at) >= 66000000ull)) ch.replay_down = 1;
            *take_buttons = ch.replay_down ? press : 0;
        }
        const char *picker_name = who >= 0 && who < v->party.n ? v->party.m[who].name : "";
        int show_pick = choosing && !(is_order && (ch.order_selected || ch.order_confirmed));
        if (show_pick && who == idx && idx >= 0 && !waiting_party)
            me->chain_timer = shown_ns < PICK_AUTO_NS ? 1 + (uint8_t)((PICK_AUTO_NS - shown_ns + SEC_NS - 1) / SEC_NS) : 1;
        int timer = me->chain_timer;
        if (follows && chooser && chooser->round == ch.round && chooser->picks == ch.picks && chooser->chain_phase == *phase) timer = chooser->chain_timer;
        chain_hud_set(show_pick && v->party.n > 1, timer - 1, !timer ? -1 : (who == idx), picker_name);
        memcpy(me->pick, ch.made, sizeof ch.made);
        memcpy(ch.terminal, (const uint8_t *)me + offsetof(MpPose, round), sizeof ch.terminal);
    } else {
        chain_trace_flush();
        if (ch.session && ch.joined != CHAIN_PENDING) {
            ch.finished_session = ch.session;
            ch.session = 0;
        }
        for (int i = 0; !ch.session && ch.finished_session && i < v->peers_n; i++) {
            const MpPose *peer = &v->peers[i].pose;
            if (peer->chain_session != ch.finished_session || !peer->chain_phase || peer->chain_phase >= 204) continue;
            memcpy((uint8_t *)me + offsetof(MpPose, round), ch.terminal, sizeof ch.terminal);
            me->chain_phase = 204;
            me->chain_target = 0;
            me->chain_hit_mask = 0;
            break;
        }
        ch.offer = ch.remote_flow = 0;
        ch.picker[0] = 0;
        ch.round = ch.was = ch.picks = ch.chose = ch.chose_mine = ch.aborted = ch.rev_sync_round = 0;
        chain_result.hp_mask = 0;
        chain_result.controller = 0;
        __atomic_store_n(&sChainDisplayTp, 0, __ATOMIC_RELAXED);
        ch.scored = ch.checked = ch.wait_finish = ch.ended = ch.finisher_ready = 0;
        ch.roster_set = 0;
        ch.roster_at = 0;
        ch.held_face = ch.auto_face = 0;
        ch.last = MP_CHARS;
        ch.shown_at = ch.barrier_at = ch.replay_at = ch.picked_at = ch.left_at = ch.behind_at = ch.starter_end_at = 0;
        ch.behind_said = 0;
        chain_hud_set(0, 0, 0, "");
    }

    int slot = mp_slot_of(me->chr);
    int want = !own && ch.joined == CHAIN_NONE && (me->flags & MP_POSE_BATTLE) && chain && slot >= 0 &&
               (offered || (test && !ch.tested && ch.fought > atoi(test)));
    uint32_t handle = want ? mp_body_of(g, slot) : 0;
    uint64_t actor = handle ? mp_battle_actor(c, handle) : 0;
    uint32_t target = 0;
    if (actor && theirs) {
        if (offered && mp_alive(c, g, offered) && mp_battle_actor(c, offered)) target = offered;
    }
    else if (actor) {
        plat_mem_read(actor + TARGET, &target, 4);
        if (!target || !mp_alive(c, g, target) || !mp_battle_actor(c, target)) {
            target = 0;
            for (int k = 0; k < combat.foe_handles_n; k++) {
                uint32_t fh = combat.foe_handles[k];
                if (fh && mp_alive(c, g, fh) && mp_battle_actor(c, fh)) { target = fh; break; }
            }
        }
    }
    uint64_t mode = theirs && best_starter ? best_starter->chain_mode : 0;
    if (target && (rt_call(c, MOD_MAIN_BASE + FN_CHAIN, 3, chain, (uint64_t)target, mode) & 1)) {
        if (theirs) {
            ch.session = best_starter->chain_session;
            ch.joined = CHAIN_PENDING;
            snprintf(ch.starter, sizeof ch.starter, "%s", best_starter_name);
            ch.pending_at = now;
        } else {
            ch.tested = 1;
        }
        rt_log("mp: starts a chain attack%s (target %#x)", theirs ? " with the party's" : "", target);
    }
}

// ---- enemies and shared party fights

static int same_foe(const MpFoe *a, const MpFoe *b) {
    return a->type == b->type && a->nth == b->nth && mp_apart(a->home, b->home) < 1;
}

// Fallback matcher for Unique Monster gravestone rematches where 0x4a98f0 raycast offsets EnemyObj+0x190 by >= 1 m.
static int same_foe_loose(const MpFoe *a, const MpFoe *b) {
    if (a->type != b->type || a->nth != b->nth) return 0;
    return mp_apart(a->home, b->home) < 12.0f || mp_dist2(a->pos, b->pos) < 15.0f * 15.0f;
}

// Reserve exact spawns before matching gravestone rematches whose home moved.
static int match_foes(const MpPose *local, const MpPose *peer, int8_t matches[MP_FOES]) {
    uint8_t used[MP_FOES] = {0};
    int count = 0;
    memset(matches, -1, MP_FOES);
    for (int loose = 0; loose <= 1; loose++) {
        for (int index = 0; index < local->foes_n; index++) {
            if (matches[index] >= 0) continue;
            const MpFoe *foe = &local->foes[index];
            float nearest = INFINITY;
            for (int jndex = 0; jndex < peer->foes_n; jndex++) {
                const MpFoe *other = &peer->foes[jndex];
                if (used[jndex] || !(loose ? same_foe_loose(foe, other) : same_foe(foe, other))) continue;
                float distance = mp_apart(foe->home, other->home);
                if (distance < nearest) {
                    matches[index] = (int8_t)jndex;
                    nearest = distance;
                }
            }
            if (matches[index] >= 0) {
                used[(int)matches[index]] = 1;
                count++;
            }
        }
    }
    return count;
}

typedef struct {
    Enemy e;
    float pos[3], yaw, d2;
    uint64_t actor;
} FoeCand;

static int cmp_foe_near(const void *a, const void *b) {
    const FoeCand *x = a, *y = b;
    return x->d2 < y->d2 ? -1 : x->d2 > y->d2 ? 1 : 0;
}

static int cmp_foe_handle(const void *a, const void *b) {
    const FoeCand *x = a, *y = b;
    return x->e.handle < y->e.handle ? -1 : x->e.handle > y->e.handle;
}

static int is_spawned_unready(uint32_t handle) {
    for (int i = 0; i < combat.spawned_n; i++)
        if (combat.spawned[i].handle == handle && !combat.spawned[i].ready) return 1;
    return 0;
}

int mp_foe_proxy_ordinal(uint32_t handle) {
    for (int index = 0; index < combat.spawned_n; index++) {
        if (combat.spawned[index].handle == handle) return combat.spawned[index].nth;
    }
    return -1;
}

static FoeSmooth *foe_smooth_for(uint32_t handle, int create) {
    FoeSmooth *free_slot = NULL;
    for (int i = 0; i < MP_FOES * 2; i++) {
        if (combat.foe_sm[i].handle == handle) return &combat.foe_sm[i];
        if (!combat.foe_sm[i].handle && !free_slot) free_slot = &combat.foe_sm[i];
    }
    if (free_slot && create) {
        memset(free_slot, 0, sizeof *free_slot);
        free_slot->handle = handle;
        free_slot->animation.drawn = -1;
    }
    return create ? free_slot : NULL;
}

int mp_foes_read(Cpu *c, uint64_t g, const float at[3], MpFoe *out) {
    Enemy e[ENEMY_MAX];
    FoeCand cand[ENEMY_MAX];
    MyFoeAct actions[MP_FOES] = {0};
    uint64_t chain = ch.session || mp_in_chain() ? world_rd64(world_rd64(MOD_MAIN_BASE + CHAIN)) : 0;
    uint32_t target = chain ? *(uint32_t *)(uintptr_t)chain : 0;
    int count = mp_enemies(g, e, ENEMY_MAX), cn = 0;
    for (int i = 0; i < count; i++) {
        float pos[3], yaw = 0;
        uint64_t actor = mp_battle_actor(c, e[i].handle);
        int chain_target = e[i].handle == target;
        if (!actor || (!chain_target && !mp_actor_in_player_battle(actor)) || !mp_read_pos_yaw(c, g, e[i].handle, pos, &yaw)) continue;
        float d2 = chain_target ? -1.0f : mp_dist2(pos, at);
        if (d2 > TAG_RANGE * TAG_RANGE) continue;
        cand[cn++] = (FoeCand){e[i], {pos[0], pos[1], pos[2]}, yaw, d2, actor};
    }
    if (cn > MP_FOES) qsort(cand, (size_t)cn, sizeof *cand, cmp_foe_near);   // more than a pose holds: the nearest
    int n = cn < MP_FOES ? cn : MP_FOES;
    // In an order that holds while the same enemies fight: a new order is a new roster to the receivers (mp_wire.c
    // same_roster), which costs a keyframe and restarts their smoothing.
    qsort(cand, (size_t)n, sizeof *cand, cmp_foe_handle);
    int previous_count = combat.foe_handles_n;
    combat.foe_handles_n = n;
    for (int index = 0; index < n; index++) combat.foe_handles[index] = cand[index].e.handle;
    for (int i = 0; i < n; i++) {
        MpFoe *f = &out[i];
        memset(f, 0, sizeof *f);
        memcpy(f->pos, cand[i].pos, 12);
        memcpy(f->home, cand[i].e.home, 12);
        f->type = cand[i].e.type;
        f->yaw = cand[i].yaw;
        f->hp = foe_vitals(c, g, cand[i].e.handle, &f->max_hp, &f->level, &f->elite);
        f->nth = cand[i].e.nth;
        f->react_applier = 0xff;
        uint64_t actor = cand[i].actor;
        uint64_t st = world_rd64(actor + 0x38);
        uint8_t r_full = 0, r_combo = 0;
        plat_mem_read(actor + 0x1e5, &r_full, 1);
        if (st) {
            uint64_t rb = react_block(c, st);
            float r_rem = 0.0f, r_max = 0.0f, calm;
            plat_mem_read(rb, &r_combo, 1);
            plat_mem_read(rb + 0x0c, &r_rem, 4);
            plat_mem_read(rb + 0x10, &r_max, 4);
            if (r_combo >= 1 && r_combo <= 6)
                f->react_rem_q = quantize_timer(r_rem), f->react_max_q = quantize_timer(r_max);
            f->st_n = (uint8_t)status_read_list(st, f->st, ST_SLOT_MAX, 0, 0);
            f->enraged = (uint8_t)enrage_read(st, &calm);
            f->calm_q = quantize_timer(calm);
        }
        // Unified BTL_Reaction 1..8 (1=KB, 2=Blowdown, 3=Break..8=Burst), preferring live combo +2.
        f->react = (r_combo >= 1 && r_combo <= 6) ? (uint8_t)(r_combo + 2)
                 : (r_full >= 1 && r_full <= 8) ? r_full : 0;
        FoeHit *fh = foe_hit_find(cand[i].e.handle);
        if (fh) {
            copy_reaction(f, fh);
            f->dispel_seq = fh->dispel_seq;
            f->wake_seq = fh->wake_seq;
        }
        mp_anim_read(c, g, cand[i].e.handle, &f->mot_hash, &f->mot_time_q, &f->move_speed_q, NULL);
        f->aggro_target = 0xff;
        uint32_t agg_tgt_h = 0;
        if (plat_mem_read(actor + TARGET, &agg_tgt_h, 4) && agg_tgt_h) {
            int ts = slot_of_handle(agg_tgt_h);
            if (ts >= 0 && ts < MP_CHARS) f->aggro_target = (uint8_t)ts;
        }
        if (st && is_enemy_holder(st)) {
            for (int s = 0; s < MP_CHARS; s++) {
                if (remote_fighter(s) || combat.slot_actor_idx[s] < 0) continue;
                float ag = aggro_read_slot(st, combat.slot_actor_idx[s]);
                f->aggro[s] = ag > 0.0f ? (uint32_t)(ag > 1e8f ? 1e8f : ag + 0.5f) : 0u;
            }
        }
        MyFoeAct *fa = &actions[i];
        *fa = (MyFoeAct){.handle = cand[i].e.handle, .action.kind = 2};
        for (int index = 0; index < previous_count; index++) {
            if (combat.my_foe_act[index].handle == fa->handle) {
                *fa = combat.my_foe_act[index];
                break;
            }
        }
        read_action(&fa->action, actor, 1, 0);
        f->action = fa->action;
    }
    memcpy(combat.my_foe_act, actions, (size_t)n * sizeof *actions);
    return n;
}

int mp_foes_motion(Cpu *c, uint64_t g, MpPose *pose) {
    if (!pose->foes_n) return 1;
    if (sCombatWorld != g || pose->map != combat.map || pose->foes_n != combat.foe_handles_n || pose->foes_n != combat.last_n) return 0;
    for (int index = 0; index < pose->foes_n; index++) {
        MpFoe *foe = &pose->foes[index];
        const Copy *copy = &combat.last[index];
        uint32_t handle = combat.foe_handles[index];
        if (copy->handle != handle || copy->type != foe->type || copy->nth != foe->nth || memcmp(copy->home, foe->home, sizeof foe->home)) return 0;
        if (!mp_alive(c, g, handle) || !mp_read_pos_yaw(c, g, handle, foe->pos, &foe->yaw)) return 0;
        mp_anim_read(c, g, handle, &foe->mot_hash, &foe->mot_time_q, &foe->move_speed_q, NULL);
    }
    return 1;
}

void mp_foes_clear(void) {
    combat.foe_handles_n = 0;
    combat.remote_foe_act_n = 0;
    combat.foe_hit_n = 0;
}

static int in_my_foes(uint32_t handle, int foes_n) {
    int limit = foes_n < combat.foe_handles_n ? foes_n : combat.foe_handles_n;
    for (int i = 0; i < limit; i++)
        if (combat.foe_handles[i] == handle) return 1;
    return 0;
}

uint32_t mp_loot_map(void) {
    return mp_on && combat.in_party_multi ? combat.map : 0;
}

int mp_loot_remote(uint32_t handle) {
    if (!handle || !mp_loot_map()) return 0;
    for (int i = 0; i < combat.last_n; i++)
        if (combat.last[i].handle == handle) return combat.last[i].defeated || !combat.last[i].ran;
    for (int i = 0; i < combat.dead_n; i++)
        if (combat.dead[i].handle == handle) return !combat.dead[i].ran;
    for (unsigned i = 0; i < combat.watch_n; i++)
        if (combat.watch_handle[i] == handle) return 1;
    return 0;
}

static void dead_mark(const MpFoe *f, uint32_t handle, int ran, uint64_t now) {
    for (int i = 0; i < combat.dead_n; i++) {
        if (combat.dead[i].type == f->type && combat.dead[i].nth == f->nth && mp_apart(combat.dead[i].home, f->home) < 12.0f) {
            combat.dead[i].at_ns = now;
            if (handle) {
                combat.dead[i].handle = handle;
                combat.dead[i].ran = ran;
            }
            return;
        }
    }
    int slot = combat.dead_n < MP_FOES * 2 ? combat.dead_n++ : 0;
    if (combat.dead_n == MP_FOES * 2 && slot == 0) {
        for (int i = 1; i < combat.dead_n; i++)
            if (combat.dead[i].at_ns < combat.dead[slot].at_ns) slot = i;
    }
    combat.dead[slot] = (DeadFoe){f->type, {f->home[0], f->home[1], f->home[2]}, f->nth, now, handle, ran};
}

static int dead_recent(const MpFoe *f, uint64_t now) {
    for (int i = 0; i < combat.dead_n; i++) {
        if (combat.dead[i].type == f->type && combat.dead[i].nth == f->nth &&
            mp_apart(combat.dead[i].home, f->home) < 12.0f) {
            uint64_t age = mp_elapsed_ns(now, combat.dead[i].at_ns);
            // Allow immediate rematch resurrection (e.g. Unique Monster gravestone) once >3s passed & foe is at ~full HP.
            if (age >= 3 * SEC_NS && f->hp > 0 && f->max_hp > 0 && (uint64_t)f->hp * 10 >= (uint64_t)f->max_hp * 9) {
                combat.dead[i] = combat.dead[--combat.dead_n];
                return 0;
            }
            if (age < 60 * SEC_NS) return 1;
        }
    }
    return 0;
}

static void sync_spawned_stats(Cpu *c, uint64_t g, SpawnedFoe *sp, uint32_t cur_hp, uint64_t now_ns) {
    uint64_t obj = rt_call(c, MOD_MAIN_BASE + FN_OBJ, 2, g + 0x208, (uint64_t)sp->handle);
    if (!obj || sp->ready) return;
    uint32_t state = 0, loading = 0;
    plat_mem_read(obj + 0xb8, &state, 4);
    plat_mem_read(obj + 0x40, &loading, 4);
    uint64_t side = mp_side_of(c, g, sp->handle);
    uint64_t e = mp_entity(c, g, sp->handle);
    if (state != 2 || loading != 0 || !side || !e) return;
    // Wait for XC3's motion/resource readiness byte (+0x12c != 4, as main+0xbc7854 / 0x4775b4 checks) before enabling.
    if (mp_elapsed_ns(now_ns, sp->spawn_ns) < 3 * SEC_NS) {
        uint64_t mr = mp_component(c, e, MOTION_RDY_TYPE);
        uint8_t rdy = 0;
        if (mr && plat_mem_read(mr + 0x12c, &rdy, 1) && rdy == 4) return;
    }
    // EnemyObj load completion (main+0xbc7854) leaves raw FN_SPAWN_ENEMY spawns hidden and
    // disabled until the spawner activates AI, meshes, physics and entity (main+0x2667e8 / 0x476dc8).
    uint64_t ai = mp_component(c, e, ENEMY_AI_TYPE);
    if (ai) {
        uint64_t vt = world_rd64(ai);
        rt_call(c, world_rd64(vt + 0x18), 2, ai, (uint64_t)1);
        rt_call(c, world_rd64(vt + 0x88), 2, ai, (uint64_t)1);
        uint64_t beh = rt_call(c, world_rd64(vt + 0x108), 2, ai, (uint64_t)1);
        if (beh) {
            uint64_t b288 = 0, b290 = 0;
            if (plat_mem_read(beh + 0x288, &b288, 8)) {
                b288 |= (1ull << 42);
                memcpy((void *)(uintptr_t)(beh + 0x288), &b288, 8);
            }
            if (plat_mem_read(beh + 0x290, &b290, 8)) {
                b290 |= (1ull << 42);
                memcpy((void *)(uintptr_t)(beh + 0x290), &b290, 8);
            }
            rt_call(c, MOD_MAIN_BASE + FN_BEH_ENABLE, 2, beh, (uint64_t)1);
        }
        rt_call(c, MOD_MAIN_BASE + FN_AI_INIT, 1, ai);
        rt_call(c, MOD_MAIN_BASE + FN_AI_READY, 1, ai);
    }
    uint64_t mesh = mp_component(c, e, MESH_TYPE);
    if (mesh) {
        uint64_t beg = world_rd64(mesh + 0x48), end = world_rd64(mesh + 0x50);
        for (uint64_t p = beg; beg && p + 8 <= end && p < beg + 32; p += 8) {
            uint64_t m = world_rd64(p);
            if (m) rt_call(c, MOD_MAIN_BASE + FN_MESH_SHOW, 2, m, (uint64_t)1);
        }
    }
    uint64_t phys = mp_component(c, e, PHYS_TYPE);
    if (phys) rt_call(c, world_rd64(world_rd64(phys) + 0x18), 2, phys, (uint64_t)1);
    if (sp->level > 0) rt_call(c, MOD_MAIN_BASE + FN_SET_LEVEL, 2, side, (uint64_t)sp->level);
    uint64_t st = rt_call(c, world_rd64(world_rd64(side) + 0x38), 1, side);
    if (st && sp->max_hp > 0) {
        memcpy((void *)(uintptr_t)(st + HP_MAX), &sp->max_hp, 4);
        memcpy((void *)(uintptr_t)(st + HP), &cur_hp, 4);
    }
    rt_call(c, MOD_MAIN_BASE + FN_ENTITY_ACTIVE, 2, e, (uint64_t)1);
    sp->ready = 1;
}

static uint32_t spawn_story_foe(Cpu *c, uint64_t g, const MpFoe *f) {
    uint8_t *spec = (uint8_t *)rt_patch_page() + SPAWN_SPEC;
    memset(spec, 0, 0xc0);
    uint32_t type = f->type, box_shape = 1;
    uint8_t elite_b = f->elite & 1;
    float scale = 1.0f, ext[3] = {30.0f, 0.0f, 30.0f};
    uint64_t alloc = rt_call(c, MOD_MAIN_BASE + FN_ALLOC, 1, (uint64_t)4);
    memcpy(spec + 0x00, &type, 4);
    memcpy(spec + 0x04, &scale, 4);
    memcpy(spec + 0x20, f->pos, 12);       // initial world position
    memcpy(spec + 0x30, &f->yaw, 4);       // initial yaw
    memcpy(spec + 0x40, ext, 12);          // territory half-extents (AI+0xb60)
    memcpy(spec + 0x50, &box_shape, 4);    // box territory
    memcpy(spec + 0x70, &alloc, 8);        // empty patrol route allocator
    // spec+0x9c stays 0 = Hostile Enemy faction (1 is FN_SPAWN_NPC friendly/ally faction).
    memcpy(spec + 0xb3, &elite_b, 1);      // elite variant flag
    uint32_t h = (uint32_t)rt_call(c, MOD_MAIN_BASE + FN_SPAWN_ENEMY, 2, g + 0x208, (uint64_t)(uintptr_t)spec);
    if (h) {
        // Align obj+0x190 (home) with owner's f->home so mp_enemies() matches same_foe() on both games.
        uint64_t obj = rt_call(c, MOD_MAIN_BASE + FN_OBJ, 2, g + 0x208, (uint64_t)h);
        if (obj) memcpy((void *)(uintptr_t)(obj + 0x190), f->home, 12);
        rt_log("mp: spawned story enemy type %u lv %u max_hp %u for party battle (entity %#x)",
               f->type, f->level, f->max_hp, h);
    }
    return h;
}

static int foe_action_read(Cpu *c, uint64_t actor, uint8_t *action, uint8_t *reaction, uint8_t *combo) {
    if (!actor) return 0;
    int got_action = plat_mem_read(actor + 0x3b7, action, 1);
    int got_reaction = plat_mem_read(actor + 0x1e5, reaction, 1);
    uint64_t status = world_rd64(actor + 0x38);
    return status && plat_mem_read(react_block(c, status), combo, 1) && got_action && got_reaction;
}

// Asks the game to put the enemy into this game's battle against the character it targets on the member's game.
// 1 when asked.
#define STALE_REQUEST_NS (5 * SEC_NS)   // a pending battle request older than this is cleared (join_foe)
// Why join_foe last refused, for the log of a join that does not happen (mp_foes_show).
static const char *join_refused;

static int join_foe(Cpu *c, uint64_t g, uint32_t handle, const MpFoe *foe) {
    uint64_t side = mp_side_of(c, g, handle);
    uint8_t flags = 0;
    join_refused = "the enemy has no side";
    if (!side || !plat_mem_read(side + 0x18, &flags, 1)) return 0;
    // Bit 3 is the side's pending battle request (FN_BATTLE_ENTRY sets it with 1 and clears it with 0; the enemy's
    // own aggro code raises it too and does nothing while it is up). One that has stood STALE_REQUEST_NS without a
    // battle beginning here is cleared, and the join asks again: run cont319, Swaroog Rhana kept the bit on the members'
    // games through the leader's whole fight and no member's game joined it.
    static uint32_t stale_handle;
    static uint64_t stale_ns;
    uint64_t now_ns = plat_now_ns();
    if (flags & 8) {
        if (stale_handle != handle) stale_handle = handle, stale_ns = now_ns;
        join_refused = "the enemy's battle request is pending here";
        if (mp_elapsed_ns(now_ns, stale_ns) < STALE_REQUEST_NS) return 0;
        rt_call(c, MOD_MAIN_BASE + FN_BATTLE_ENTRY, 3, g + 0x208, (uint64_t)handle, (uint64_t)0);
        flags = 0;
        rt_log("mp: enemy %u/%u: its battle request stood %.0f s here without a battle: cleared, joining again",
               foe->type, foe->nth, (double)mp_elapsed_ns(now_ns, stale_ns) / SEC_NS);
        stale_ns = now_ns;
        if (!plat_mem_read(side + 0x18, &flags, 1) || (flags & 8)) return 0;
    } else if (stale_handle == handle) {
        stale_handle = 0;
    }
    join_refused = "the enemy has no HP here";
    if (!mp_hp_get(c, g, handle)) return 0;
    uint32_t target = foe->aggro_target < MP_CHARS ? mp_body_of(g, foe->aggro_target) : mp_leader_handle(g);
    join_refused = "its target has no body or no HP here";
    if (!target || !mp_hp_get(c, g, target)) return 0;
    join_refused = NULL;
    // BattleActor reads the side's target at main+0x1b41b8 before consuming its native battle request.
    memcpy((void *)(uintptr_t)(side + 0x10), &target, sizeof target);
    rt_call(c, MOD_MAIN_BASE + FN_BATTLE_ENTRY, 3, g + 0x208, (uint64_t)handle, (uint64_t)1);
    return 1;
}

static void apply_foe_motion(Cpu *c, uint64_t g, const MpPeer *peer, const MpPose *me, uint64_t now_ns) {
    for (int index = 0; index < combat.last_n && index < me->foes_n; index++) {
        const Copy *copy = &combat.last[index];
        if (!copy->had_owner || copy->defeated || !copy->hp || !mp_name_eq(copy->owner, peer->name)) continue;
        FoeSmooth *fsm = foe_smooth_for(copy->handle, 0);
        if (!fsm || !fsm->idle_actor || !newer_motion(&fsm->sm, peer)) continue;
        for (int jndex = 0; jndex < peer->pose.foes_n; jndex++) {
            const MpFoe *foe = &peer->pose.foes[jndex];
            if (!foe->runs || !foe->hp || foe->action.kind != 2 || foe->react || !same_foe(&me->foes[index], foe)) continue;
            uint64_t actor = mp_battle_actor(c, copy->handle);
            uint8_t action, reaction, combo;
            if (actor == fsm->idle_actor && foe_action_read(c, actor, &action, &reaction, &combo) && action == 2 && !reaction && !combo) {
                mp_smooth_step(&fsm->sm, foe->pos, foe->yaw, foe->mot_hash, peer->pose.baseline, peer->pose.sample_ms, peer->sample_ns, peer->ns, now_ns);
                mp_entity_place(c, g, copy->handle, fsm->sm.pos, fsm->sm.yaw, -1, 1);
            }
            break;
        }
    }
}

// Is this enemy one mp_foes_show placed on the last tick (a member's or a watched one)?
static int held_foe(uint32_t handle) {
    for (uint32_t i = 0; handle && i < combat.held_n; i++)
        if (combat.held_foes[i].handle == handle) return 1;
    return 0;
}

// Metres: an enemy of a battle outside the party is watched from beyond this distance (mp_foes_show).
#define WATCH_FROM (JOIN_FIGHT_RANGE + 10.0f)
// Milliseconds between two logs of an enemy of a member's battle that does not join this game's (mp_foes_show).
#define JOIN_WHY_MS 15000

void mp_foes_show(Cpu *c, uint64_t g, const MpPeer *const *fights, const int *ally, int n, const MpPose *me) {
    Enemy e[ENEMY_MAX], now[ENEMY_MAX];
    uint32_t now_n = 0, wn = 0;
    int count = n ? mp_enemies(g, e, ENEMY_MAX) : 0;
    int chain = mp_in_chain(), spectating = mp_game_spectating();
    uint64_t now_ns = plat_now_ns();

    for (int i = 0; i < combat.spawned_n; i++) combat.spawned[i].seen = 0;
    for (int i = 0; i < MP_FOES * 2; i++) combat.foe_sm[i].seen = 0;
    __atomic_store_n(&combat.watch_n, 0, __ATOMIC_RELEASE);
    // Three passes. First the enemies a party member's game runs. Then the other enemies of a member's battle, which
    // that game follows another game for: the game that runs them may be no fight source here (a member who only
    // watches, mp_game.c peers_update), and every enemy of the battle joins the battles of the members within
    // JOIN_FIGHT_RANGE, also one that linked in or aggroed late (run cont39: two t612 of Ann's battle, run by Dee's
    // game, never reached Bea's and Cal's). Those are offered only while not in this game's battle, so that two games
    // that follow one enemy do not move it after each other. Last the enemies of non-members, watched only. An enemy an
    // earlier pass placed is not placed again.
    for (int pass = 0; pass < 3; pass++) {
        for (int i = 0; i < n; i++) {
            int is_ally = ally[i] != 0;
            if ((pass < 2) != is_ally) continue;
            int8_t matches[MP_FOES];
            int shared = match_foes(me, &fights[i]->pose, matches);
            for (int j = 0; j < fights[i]->pose.foes_n && now_n < ENEMY_MAX; j++) {
                const MpFoe *f = &fights[i]->pose.foes[j];
                if (!f->hp || (pass == 1 ? f->runs : !f->runs)) continue;
                int local = 0;
                while (local < me->foes_n && matches[local] != j) local++;
                if (local < me->foes_n && (!is_ally || me->foes[local].runs || pass == 1)) continue;
                int best = -1;
                for (int k = 0; k < count && best < 0; k++) {
                    if (local < me->foes_n) {
                        if (e[k].handle == combat.foe_handles[local]) best = k;
                    }
                    else if (e[k].type == f->type && e[k].nth == f->nth && mp_apart(e[k].home, f->home) < 1) best = k;
                }
                if (best < 0) {
                    // Fallback match for Unique Monster gravestone rematches whose raycast home shifted slightly.
                    float best_d2 = 15.0f * 15.0f;
                    for (int k = 0; k < count; k++) {
                        if (e[k].type != f->type || e[k].nth != f->nth || in_my_foes(e[k].handle, me->foes_n)) continue;
                        float ep[3];
                        if (mp_apart(e[k].home, f->home) < 12.0f) { best = k; break; }
                        if (mp_read_pos_yaw(c, g, e[k].handle, ep, NULL)) {
                            float d2 = mp_dist2(ep, f->pos);
                            if (d2 < best_d2) best_d2 = d2, best = k;
                        }
                    }
                }
                Enemy matched;
                if (best >= 0) {
                    matched = e[best];
                    int sp_unready = 0;
                    for (int s = 0; s < combat.spawned_n; s++)
                        if (combat.spawned[s].handle == matched.handle) {
                            combat.spawned[s].seen = 1;
                            if (!combat.spawned[s].ready) {
                                sync_spawned_stats(c, g, &combat.spawned[s], f->hp, now_ns);
                                if (!combat.spawned[s].ready) sp_unready = 1;
                            }
                        }
                    if (sp_unready) continue;
                } else if (is_ally && f->runs && f->type > 0 && f->type < 0x10000 && !dead_recent(f, now_ns) &&
                           mp_dist2(me->pos, f->pos) <= FOE_RANGE * FOE_RANGE) {
                    // Only the game that runs an enemy says it still lives. A game that follows another for it can
                    // list it after its runner has defeated it: in run cont67 Ann defeated enemy 988 while Bea's game
                    // was held in a Chain Attack for 11 minutes, her list kept the enemy at full HP, and the other
                    // games spawned it again eleven times (dead_recent takes a full-HP enemy for a rematch).
                    SpawnedFoe *spawn = NULL;
                    for (int s = 0; s < combat.spawned_n; s++) {
                        SpawnedFoe *candidate = &combat.spawned[s];
                        if (candidate->type == f->type && candidate->nth == f->nth && mp_apart(candidate->home, f->home) < 1 &&
                            (!candidate->handle || mp_alive(c, g, candidate->handle))) {
                            spawn = candidate;
                            break;
                        }
                    }
                    if (!spawn) {
                        if (combat.spawned_n >= MP_FOES) continue;
                        spawn = &combat.spawned[combat.spawned_n++];
                        *spawn = (SpawnedFoe){
                            0, f->type, f->max_hp, {f->home[0], f->home[1], f->home[2]}, f->nth, f->level, 0, 1, now_ns
                        };
                    }
                    spawn->seen = 1;
                    if (!spawn->handle) {
                        // Give this enemy's native spawner a chance to create it.
                        if (mp_elapsed_ns(now_ns, spawn->spawn_ns) < 500000000ull) continue;
                        spawn->handle = spawn_story_foe(c, g, f);
                        spawn->spawn_ns = now_ns;
                        if (!spawn->handle) continue;
                    }
                    if (!spawn->ready) {
                        sync_spawned_stats(c, g, spawn, f->hp, now_ns);
                        if (!spawn->ready) continue;
                    }
                    matched = (Enemy){spawn->handle, f->type, {f->home[0], f->home[1], f->home[2]}, f->nth, 0};
                    mp_hp_set(c, g, matched.handle, f->hp);
                } else {
                    if (is_ally && mp_dist2(me->pos, f->pos) <= JOIN_FIGHT_RANGE * JOIN_FIGHT_RANGE &&
                        mp_log_due(&combat.join_why_ns, now_ns, JOIN_WHY_MS))
                        rt_log("mp: enemy %u/%u of %s's battle, %.0f m from this player, does not join this game's battle: "
                               "no enemy here matches it and it is not spawned (%s)", f->type, f->nth, fights[i]->name,
                               sqrtf(mp_dist2(me->pos, f->pos)), !f->runs ? "their game does not run it" :
                               dead_recent(f, now_ns) ? "it was defeated here a moment ago" : "out of reach or not a story enemy");
                    continue;
                }
                // A battle of a player outside this game's party is watched only from afar. Within JOIN_FIGHT_RANGE of
                // this player the enemy is this game's own, AI and all, for its player may fight it: in runs cont53
                // and cont54 the solo player fought Consul K by the party, every party game muted and moved its own
                // Consul K to her fight, and the story battle due after ev02200100 did not begin on the party's games
                // (lesson 11 step 3 waits for it) for 32 minutes in cont53 and 50 seconds in cont54, until her fight
                // let go of him. An enemy watched now is let go at JOIN_FIGHT_RANGE and taken again only beyond
                // WATCH_FROM, so it does not go back and forth (the release below puts it at home) for a player who
                // stands at that distance.
                if (!is_ally) {
                    float at[3], lim = held_foe(matched.handle) ? JOIN_FIGHT_RANGE : WATCH_FROM;
                    if (mp_dist2(me->pos, f->pos) <= lim * lim ||
                        (mp_read_pos_yaw(c, g, matched.handle, at, NULL) && mp_dist2(me->pos, at) <= lim * lim)) continue;
                }
                int dup = 0;
                for (uint32_t k = 0; k < now_n; k++) dup |= now[k].handle == matched.handle;
                if (dup) continue;
                for (uint32_t index = 0; index < combat.held_n; index++) {
                    if (combat.held_foes[index].handle == matched.handle) {
                        matched.ai_muted = combat.held_foes[index].ai_muted;
                        break;
                    }
                }
                FoeSmooth *fsm = foe_smooth_for(matched.handle, 1);
                int staged = chain || mp_pose_in_chain(&fights[i]->pose);
                float pos_out[3] = {f->pos[0], f->pos[1], f->pos[2]};
                float yaw_out = f->yaw;
                if (fsm) {
                    if (!mp_name_eq(fsm->owner, fights[i]->name)) {
                        if (*fsm->owner) mp_anim_release(c, g, matched.handle, &fsm->animation);
                        snprintf(fsm->owner, sizeof fsm->owner, "%s", fights[i]->name);
                        fsm->sm.target_ns = 0;
                    }
                    fsm->seen = 1;
                    fsm->idle_actor = 0;
                    if (staged) fsm->sm.target_ns = 0;
                    else {
                        mp_smooth_step(&fsm->sm, f->pos, f->yaw, f->mot_hash, fights[i]->pose.baseline, fights[i]->pose.sample_ms, fights[i]->sample_ns, fights[i]->ns, now_ns);
                        memcpy(pos_out, fsm->sm.pos, sizeof pos_out);
                        yaw_out = fsm->sm.yaw;
                    }
                }
                // A player with no character in the party only watches. Its game joins the battle of the member whose
                // character it watches (that member's pose is at the watched character, mp_game.c own_characters), so
                // the watcher sees the fight as the party does: the battle, its HUD, the enemies' health, knock-outs
                // and revives. Shown outside a battle of its own, the fight was out of step there and a fallen
                // character kept its knock-out glow (reported from run cont182). The other members' battles are only
                // shown: in run cont96, when the watcher's game joined every member's fight, their next fights joined
                // before the last defeated enemies had gone, and its battle lasted over half an hour, its clock
                // stopped and its queued quest scene held (quest_queue_watch).
                int viewed = !spectating || (fights[i]->pose.chr == me->chr && !fights[i]->pose.watching);
                int engage = is_ally && viewed && (shared || mp_dist2(me->pos, f->pos) <= JOIN_FIGHT_RANGE * JOIN_FIGHT_RANGE);
                uint8_t local_ak = 2, local_rf = 0, local_rc = 0;
                uint64_t actor = mp_battle_actor(c, matched.handle);
                int read_action = foe_action_read(c, actor, &local_ak, &local_rf, &local_rc);
                int any_react = f->react > 0 || local_rf > 0 || local_rc > 0;
                int phys_react = (f->react == 1 || f->react == 2 || f->react == 5 || f->react == 6 || f->react == 8 ||
                                  local_rf == 1 || local_rf == 2 || local_rf == 5 || local_rf == 6 || local_rf == 8 ||
                                  local_rc == 3 || local_rc == 4 || local_rc == 6);
                if (!chain) {
                    if (!staged && !phys_react) mp_entity_place(c, g, matched.handle, pos_out, yaw_out, is_ally ? 1 : GHOST, 1);
                    else mp_entity_fade(c, mp_entity(c, g, matched.handle), is_ally ? 1 : GHOST);
                    mute_enemy_ai(c, g, &matched, !engage);
                    // Run cont318: Ann's game fought Swaroog Rhana (enemy 562) 15 m from Bea, and Bea's game, which
                    // had the enemy standing there, never joined and logged nothing: the party lost. Which of these
                    // tests held the join is now said once every JOIN_WHY_MS.
                    const char *why = NULL;
                    if (engage && local == me->foes_n) {
                        if (me->flags & MP_POSE_PAUSED) why = "this game is paused";
                        else if (world_event()) why = "a story event plays here";
                        else if ((fights[i]->pose.flags & (MP_POSE_BATTLE | MP_POSE_PAUSED)) != MP_POSE_BATTLE) why = "their pose shows no battle or a pause";
                        else if (fights[i]->pose.event[0]) why = "their pose names an event";
                        else if (mp_elapsed_ns(now_ns, fights[i]->ns) >= SEC_NS) why = "their pose is over 1 s old";
                        else if (!join_foe(c, g, matched.handle, f)) why = join_refused;
                        if (why && mp_log_due(&combat.join_why_ns, now_ns, JOIN_WHY_MS))
                            rt_log("mp: enemy %u/%u of %s's battle, %.0f m from this player, does not join this game's battle: %s",
                                   f->type, f->nth, fights[i]->name, sqrtf(mp_dist2(me->pos, f->pos)), why);
                    }
                    if (engage && local == me->foes_n && !why && fsm && !fsm->join_said) {
                        fsm->join_said = 1;
                        rt_log("mp: enemy %u/%u of %s's battle (%s), %.0f m from this player: it joins this game's battle",
                               f->type, f->nth, fights[i]->name,
                               f->runs ? "their game runs it" : "their game follows another game for it",
                               sqrtf(mp_dist2(me->pos, f->pos)));
                    }
                }
                // Mirror idle/walk/turn animation continuously when enemy is not mid-attack or in any reaction.
                if (fsm) {
                    int busy_act = staged || f->action.kind <= 1 || f->action.kind == 3 || local_ak <= 1 || any_react;
                    if (!busy_act && read_action && is_ally && local < combat.last_n && combat.last[local].handle == matched.handle &&
                        combat.last[local].had_owner && mp_name_eq(combat.last[local].owner, fights[i]->name)) fsm->idle_actor = actor;
                    if (!busy_act && f->mot_hash) {
                        if (engage) mp_anim_follow_combat(c, g, matched.handle, f->mot_hash, f->mot_time_q, f->move_speed_q, &fsm->sm, &fsm->animation);
                        else mp_anim_apply(c, g, matched.handle, f->mot_hash, f->mot_time_q, f->move_speed_q, -1, &fsm->sm, &fsm->animation);
                    } else if (fsm->animation.hash) {
                        mp_anim_release(c, g, matched.handle, &fsm->animation);
                    }
                }
                if (!engage && wn < ENEMY_MAX) {
                    combat.watch_handle[wn] = matched.handle;
                    combat.watch_actor[wn] = mp_battle_actor(c, matched.handle);
                    wn++;
                }
                now[now_n++] = matched;
            }
        }
    }
    __atomic_store_n(&combat.watch_n, wn, __ATOMIC_RELEASE);

    for (int i = 0; i < MP_FOES * 2; i++) {
        if (combat.foe_sm[i].handle && !combat.foe_sm[i].seen) {
            if (combat.foe_sm[i].animation.hash && mp_alive(c, g, combat.foe_sm[i].handle))
                mp_anim_release(c, g, combat.foe_sm[i].handle, &combat.foe_sm[i].animation);
            memset(&combat.foe_sm[i], 0, sizeof combat.foe_sm[i]);
        }
    }

    int kept_sp = 0;
    for (int s = 0; s < combat.spawned_n; s++) {
        uint32_t h = combat.spawned[s].handle;
        if (!combat.spawned[s].seen && !in_my_foes(h, me->foes_n)) {
            if (mp_alive(c, g, h)) rt_call(c, MOD_MAIN_BASE + FN_REMOVE, 2, g + 0x208, (uint64_t)h);
        } else if (!h || mp_alive(c, g, h)) {
            combat.spawned[kept_sp++] = combat.spawned[s];
        }
    }
    combat.spawned_n = kept_sp;

    for (uint32_t i = 0; i < combat.held_n; i++) {
        uint32_t k = 0;
        while (k < now_n && now[k].handle != combat.held_foes[i].handle) k++;
        if (k < now_n || !mp_alive(c, g, combat.held_foes[i].handle)) continue;
        // Never teleport an enemy we are actively fighting back to home (e.g. owner-drop promotion).
        if (!in_my_foes(combat.held_foes[i].handle, me->foes_n) && mp_hp_get(c, g, combat.held_foes[i].handle))
            mp_entity_place(c, g, combat.held_foes[i].handle, combat.held_foes[i].home, 0, 1, 1);
        else
            mp_entity_fade(c, mp_entity(c, g, combat.held_foes[i].handle), 1);
        mute_enemy_ai(c, g, &combat.held_foes[i], 0);
    }
    if (now_n) memcpy(combat.held_foes, now, now_n * sizeof *now);
    combat.held_n = now_n;
}

static Taken *taken_for(const char *name, uint32_t handle, const MpFoe *copy, uint64_t now_ns) {
    Taken *t = NULL;
    for (int i = 0; i < combat.taken_n; i++) {
        if (combat.taken[i].handle == handle && mp_name_eq(combat.taken[i].name, name)) {
            t = &combat.taken[i];
            break;
        }
    }
    if (!t) {
        if (combat.taken_n >= ENEMY_MAX) return NULL;
        t = &combat.taken[combat.taken_n++];
        memset(t, 0, sizeof *t);
        snprintf(t->name, MP_NAME, "%s", name);
        t->handle = handle;
        t->foe = *copy;
        t->foe.dealt = t->foe.shield_dealt = 0;
        t->foe.st_n = 0;
    }
    t->seen = 1;
    t->last_seen_ns = now_ns;
    return t;
}

// The reaction holder subtracts 30 * delta seconds at main+0x1f89d8. The wire carries tenths of a native frame.
static uint16_t remaining_reaction(uint16_t remaining, uint64_t sample_ns, uint64_t now_ns) {
    double elapsed = sample_ns ? (double)mp_elapsed_ns(now_ns, sample_ns) * 3e-7 : 0;
    return elapsed >= remaining ? 0 : (uint16_t)(remaining - (uint16_t)elapsed);
}

static void apply_synced_reaction(Cpu *c, uint64_t g, uint64_t actor, uint64_t st, FoeHit *fh, const MpFoe *f,
                                  int ev, uint8_t kb, uint8_t applier_slot, uint16_t rem_q, uint16_t max_q, uint16_t calm_q) {
    uint32_t app_h = applier_slot < MP_CHARS ? mp_body_of(g, applier_slot) : 0;
    uint64_t app_actor = app_h ? mp_battle_actor(c, app_h) : 0;
    float dir[4] = {-sinf(f->yaw), 0.0f, -cosf(f->yaw), 0.0f};
    if (app_actor) {
        float ap[3], tp[3];
        if (plat_mem_read(app_actor + 0x80, ap, 12) && plat_mem_read(actor + 0x40, tp, 12)) {
            float dx = tp[0] - ap[0], dz = tp[2] - ap[2], len = hypotf(dx, dz);
            if (len > 0.01f && isfinite(len)) dir[0] = dx / len, dir[2] = dz / len;
        }
    }
    uint8_t *scratch = (uint8_t *)rt_patch_page() + ARGS;
    memcpy(scratch, dir, sizeof dir);
    // Pass real remote attacker actor (so Smash kind=0x0c/0x0d hits carry remote by and get dropped in mp_game_hit)
    // and exec_id = 0 (never actor_idx, which would collide with art_exec_mgr entries).
    rt_call(c, MOD_MAIN_BASE + FN_ACTOR_REACT, 8,
            actor, (uint64_t)ev, (uint64_t)(kb ? kb : 1), app_actor,
            (uint64_t)(uintptr_t)scratch, (uint64_t)0, (uint64_t)0, (uint64_t)0);
    if (ev == 6 && fh) fh->remote_smash = 1;
    if (ev >= 3 && ev <= 8) {
        uint64_t rb = react_block(c, st);
        if (rem_q > 0) {
            float rf = (float)rem_q * 0.1f;
            float mf = max_q > 0 ? (float)max_q * 0.1f : rf;
            if (mf < rf) mf = rf;
            memcpy((void *)(uintptr_t)(rb + 0x0c), &rf, 4);
            memcpy((void *)(uintptr_t)(rb + 0x10), &mf, 4);
        }
        rt_call(c, MOD_MAIN_BASE + FN_REACT_POPUP, 6, actor, (uint64_t)ev, (uint64_t)0, (uint64_t)app_h, (uint64_t)0, (uint64_t)0);
        if (ev == 8 && calm_q > 0 && is_enemy_holder(st)) {
            float cur_c = 0.0f, want_c = (float)calm_q * 0.1f;
            plat_mem_read(st + 0x1c1c, &cur_c, 4);
            if (want_c > cur_c) memcpy((void *)(uintptr_t)(st + 0x1c1c), &want_c, 4);
        }
    }
}

static uint32_t encounter_enemy(const Enemy *enemies, int count, const MpEncounter *event, float distance) {
    uint32_t handle = 0;
    for (int index = 0; index < count; index++) {
        const Enemy *enemy = &enemies[index];
        if (enemy->type != event->id || enemy->nth != event->nth) continue;
        float d = mp_apart(enemy->home, event->home);
        if (d < distance) {
            distance = d;
            handle = enemy->handle;
        }
    }
    return handle;
}

// Defeats an enemy as a party member's game did. The game's own HP step (main+0x2e56ac) never takes HP below the
// floor at stats +0x18. A floor above 1 on an enemy in this game's own battle is a script's (a story enemy held at a
// threshold until its scene), and the defeat waits for the script to lift it (retry_defeats). Any other floor is not
// one this game's party fights toward, and the runner's game is past it, so it is lowered for the step that defeats
// the enemy:
// - A floor of 1 holds an enemy that this game's own party is not fighting. On a watcher's game every character stands
//   on its holder's game, and in run cont75 enemies 1254, 1255 and 1258 stayed at 1 HP there for minutes after Ann's
//   game had defeated them, until the game left them behind.
// - Enemies that fight each other ("Who will you assist?") hold each other's HP at a floor above 1 until a party
//   joins. In run cont98 Bea's game kept Tableland Tirkin 1165 at its floor of 2899 HP after Ann's game had defeated
//   it, and her game never joined that fight; in run cont100 the watcher Dee's game kept enemies 1115 and 1117 of
//   Dies Arch at 2049 HP after Ann's.
// floor_out: the floor read, for the log.
static int apply_defeat(Cpu *c, uint64_t g, uint32_t handle, uint32_t *remaining, int32_t *floor_out) {
    uint64_t stats = mp_stats(c, g, handle);
    uint32_t hp, max_hp;
    int32_t floor = 0;
    if (!stats || !plat_mem_read(stats + HP_MAX, &max_hp, sizeof max_hp) || !max_hp || !plat_mem_read(stats + HP, &hp, sizeof hp)) return 0;
    int has_floor = plat_mem_read(stats + HP + 4, &floor, sizeof floor);
    if (hp && (!has_floor || (int64_t)hp > floor)) {
        mp_hp_set(c, g, handle, 0);
        if (!plat_mem_read(stats + HP, &hp, sizeof hp)) return 0;
    }
    if (hp && has_floor && floor >= 0 && (floor <= 1 || !mp_actor_in_player_battle(mp_battle_actor(c, handle)))) {
        int32_t none = 0;
        memcpy((void *)(uintptr_t)(stats + HP + 4), &none, sizeof none);
        mp_hp_set(c, g, handle, 0);
        if (!plat_mem_read(stats + HP, &hp, sizeof hp)) return 0;
        if (hp) memcpy((void *)(uintptr_t)(stats + HP + 4), &floor, sizeof floor);   // still standing: the floor is the game's again
    }
    if (floor_out) *floor_out = floor;
    *remaining = hp;
    return 1;
}

void mp_rematch_started(void) {
    combat.pending_n = 0;
}

static void queue_defeat(PendingDefeat pending) {
    const MpEncounter *event = &pending.event;
    for (int index = 0; index < combat.pending_n; index++) {
        const MpEncounter *queued = &combat.pending[index].event;
        if (queued->map == event->map && queued->id == event->id && queued->nth == event->nth && mp_apart(queued->home, event->home) < 1) return;
    }
    if (combat.pending_n < MP_FOES * 2) combat.pending[combat.pending_n++] = pending;
}

// Defeats every enemy of this game's own battle, as a party member's defeat would. For a game whose player cannot
// fight (mp_sync.c spectator_fight). Returns how many it defeated.
int mp_combat_defeat_all(Cpu *c, uint64_t g) {
    Enemy enemies[ENEMY_MAX];
    int count = mp_enemies(g, enemies, ENEMY_MAX), done = 0;
    for (int i = 0; i < count; i++) {
        uint32_t remaining = 0;
        if (!mp_actor_in_player_battle(mp_battle_actor(c, enemies[i].handle))) continue;
        if (apply_defeat(c, g, enemies[i].handle, &remaining, NULL) && !remaining) done++;
    }
    return done;
}

void mp_enemy_defeated(Cpu *c, uint64_t g, const MpEncounter *event) {
    uint16_t point = 0;
    if (mp_tutorial_handoff(event->map) && mp_client_tutorial_defeat(event, &point)) {
        queue_defeat((PendingDefeat){.event = *event, .story = point, .handoff = 1});
        return;
    }
    Copy *nearest = NULL;
    float distance = 12.0f;
    for (int index = 0; index < combat.last_n; index++) {
        Copy *copy = &combat.last[index];
        if (copy->type != event->id || copy->nth != event->nth) continue;
        float d = mp_apart(copy->home, event->home);
        if (d < distance) {
            nearest = copy;
            distance = d;
        }
    }
    uint32_t handle;
    if (nearest) {
        if (nearest->defeated) return;
        // A copy this game took over from the sender's game (its owner name stays that game's after the takeover in
        // mp_fight_together) takes the sender's defeat: it comes after the pose that no longer showed the enemy.
        // Run cont251: Bea's game took 2684/0 over from Cal's at 2041 HP and refused Cal's defeat a moment later as
        // "runs itself"; in run cont250 such an enemy, 3777/0 at 26406 HP, held Cal in a fight of his own for minutes.
        int was_theirs = !nearest->had_owner && nearest->owner[0] && mp_name_eq(nearest->owner, event->from);
        if (!was_theirs && (nearest->had_owner ? !mp_name_eq(nearest->owner, event->from) : mp_name_cmp(mp_client_name(), event->from) < 0)) {
            rt_log("mp: %s defeated enemy %u/%u, which this game %s: the defeat is not taken here (%u HP left)", event->from,
                   event->id, event->nth, nearest->had_owner ? "follows from another game" : "runs itself", nearest->hp);
            if (nearest->had_owner) rt_log("mp: enemy %u/%u is run here by %s's game", event->id, event->nth, nearest->owner);
            return;
        }
        handle = nearest->handle;
    }
    else {
        handle = encounter_enemy(combat.held_foes, (int)combat.held_n, event, distance);
        // A copy of the same enemy farther than 12 m from the home the defeat names: said, as the defeat then waits in
        // the queue (mp_fight_together takes it when the runner stops showing the enemy).
        for (int index = 0; index < combat.last_n; index++) {
            const Copy *copy = &combat.last[index];
            if (copy->type != event->id || copy->nth != event->nth) continue;
            rt_log("mp: %s defeated enemy %u/%u, whose copy here stands %.1f m from the home the defeat names: queued", event->from,
                   event->id, event->nth, mp_apart(copy->home, event->home));
            break;
        }
    }
    if (!handle || mp_foe_proxy_ordinal(handle) >= 0) {
        // A native spawn or a one-hit defeat can precede the next battle snapshot.
        Enemy enemies[ENEMY_MAX];
        int count = mp_enemies(g, enemies, ENEMY_MAX);
        uint32_t native = encounter_enemy(enemies, count, event, 1.0f);
        if (native) handle = native;
    }
    uint64_t now = plat_now_ns();
    int proxy = handle && mp_foe_proxy_ordinal(handle) >= 0;
    uint32_t remaining = 0;
    int32_t floor = 0;
    if (handle && apply_defeat(c, g, handle, &remaining, &floor) && !remaining) {
        if (nearest && nearest->handle == handle) {
            nearest->defeated = 1;
            nearest->hp = 0;
        }
        MpFoe dead = {.type = event->id, .nth = event->nth};
        memcpy(dead.home, event->home, sizeof dead.home);
        dead_mark(&dead, handle, 0, now);
        rt_log("mp: %s defeated enemy %u/%u", event->from, event->id, event->nth);
        if (!proxy) return;
    }
    point = (uint16_t)rt_call(c, MOD_MAIN_BASE + FN_STORY, 1, g + 0x208);
    // A defeat with no enemy here is the common case (an enemy this game's battle never had) and is not logged.
    if (handle && !proxy)
        rt_log("mp: %s defeated enemy %u/%u; its HP floor here (%d) keeps it alive with %u HP: kept until the floor is lifted",
               event->from, event->id, event->nth, floor, remaining);
    queue_defeat((PendingDefeat){.event = *event, .handle = proxy ? 0 : handle, .remaining = remaining, .story = point, .received = now});
}

static void retry_defeats(Cpu *c, uint64_t g, const MpView *v, MpPose *me, uint64_t now) {
    int kept = 0;
    for (int index = 0; index < combat.pending_n; index++) {
        PendingDefeat p = combat.pending[index];
        if (p.event.map != me->map || mp_party_find(&v->party, p.event.from) < 0) continue;
        if (p.handoff && !(me->flags & MP_POSE_BATTLE)) {
            if (!p.entered && mp_tutorial_handoff(me->map)) combat.pending[kept++] = p;
            continue;
        }
        if (p.story != me->story) continue;
        if (p.handoff && !p.entered) {
            p.entered = 1;
            p.received = now;
        }
        if (p.handle ? !mp_alive(c, g, p.handle) : mp_elapsed_ns(now, p.received) >= 60 * SEC_NS) continue;
        // An enemy that recovers after disengaging has reset the fight.
        if (!(me->flags & MP_POSE_BATTLE) && p.handle && p.remaining && mp_hp_get(c, g, p.handle) > p.remaining) continue;
        int done = 0;
        for (int foe = 0; foe < me->foes_n; foe++) {
            Copy *copy = &combat.last[foe];
            if (copy->type != p.event.id || copy->nth != p.event.nth || mp_foe_proxy_ordinal(copy->handle) >= 0) continue;
            if (p.handle ? p.handle != copy->handle : mp_apart(copy->home, p.event.home) >= 1) continue;
            // Wait for XC3 to lift this actor's scripted HP floor. A replacement starts its own phase.
            p.handle = copy->handle;
            if (apply_defeat(c, g, p.handle, &me->foes[foe].hp, NULL)) {
                p.remaining = copy->hp = me->foes[foe].hp;
                if (!copy->hp) {
                    copy->defeated = 1;
                    dead_mark(&me->foes[foe], p.handle, 0, now);
                    done = 1;
                }
            }
            break;
        }
        if (!done) combat.pending[kept++] = p;
    }
    combat.pending_n = kept;
}

// Defeats this game's battle reached during a Chain Attack, sent when the chain ends (send_defeat, flushed by
// defeats_after_chain). An enemy's HP reaches 0 in the chain's round that empties it, but XC3 ends the enemy only
// after the chain's last round. The watcher's game, which is in no battle, took the defeat at once: in run cont355,
// Ann's game sent the defeat of the boss 531/0 in round 4 of a chain that went on for about 90 s more, and Dee's game
// counted the boss beaten and played the following story scene (ev07270100) 90 s before the party's games.
static struct {
    MpEncounter event[MP_FOES];
    int n;
} defeat_wait;

static void defeat_out(const MpEncounter *event) {
    MpOut out = {0};
    mp_encounter_put(&out, event);
    mp_client_send(MP_DEFEAT, &out);
    rt_log("mp: shared defeat of enemy %u/%u", event->id, event->nth);
}

static void send_defeat(uint32_t map, uint32_t type, uint8_t nth, const float home[3]) {
    MpEncounter event = {.kind = MP_DEFEAT, .map = map, .id = type, .nth = nth};
    memcpy(event.home, home, sizeof event.home);
    if (!in_chain_now()) {
        defeat_out(&event);
        return;
    }
    for (int i = 0; i < defeat_wait.n; i++)
        if (defeat_wait.event[i].id == type && defeat_wait.event[i].nth == nth && defeat_wait.event[i].map == map) return;
    if (defeat_wait.n == MP_FOES) {
        defeat_out(&event);
        return;
    }
    defeat_wait.event[defeat_wait.n++] = event;
    rt_log("mp: enemy %u/%u is at 0 HP in a Chain Attack: its defeat is shared when the chain ends", type, nth);
}

// Sends the defeats send_defeat held back once the Chain Attack is over (called each frame by mp_fight_together).
static void defeats_after_chain(void) {
    if (!defeat_wait.n || in_chain_now()) return;
    for (int i = 0; i < defeat_wait.n; i++) defeat_out(&defeat_wait.event[i]);
    defeat_wait.n = 0;
}

// How long a follower's copy of an enemy may stand far under the HP of the game that runs it before it takes that HP
// (mp_fight_together): longer than this game's own hits take to reach the runner and come back in its pose.
#define FOLLOW_LOW_NS (3ull * SEC_NS)

void mp_fight_together(Cpu *c, uint64_t g, const MpView *v, MpPose *me) {
    const char *name = mp_client_name();
    Copy now[MP_FOES];
    defeats_after_chain();
    int chain_now = mp_in_chain();
    uint64_t now_ns = plat_now_ns();
    uint8_t seen_remote_foe[MP_FOES] = {0};

    for (int k = 0; k < combat.last_n; k++) {
        Copy *previous = &combat.last[k];
        uint64_t stats = mp_stats(c, g, previous->handle);
        uint32_t hp;
        if (stats && plat_mem_read(stats + HP, &hp, sizeof hp) && !hp) {
            int index = 0;
            while (index < me->foes_n && combat.foe_handles[index] != previous->handle) index++;
            if ((chain_result.hp_mask & (1u << index)) && chain_result.hp[index]) continue;
            if (previous->ran && previous->hp && combat.in_party_multi) send_defeat(me->map, previous->type, previous->nth, previous->home);
            previous->hp = 0;
            MpFoe df = {.type = previous->type, .nth = previous->nth};
            memcpy(df.home, previous->home, 12);
            dead_mark(&df, previous->handle, previous->ran && !previous->defeated, now_ns);
        }
    }
    for (int i = 0; i < combat.taken_n; i++) combat.taken[i].seen = 0;

    int8_t matches[MP_SEEN][MP_FOES], members[MP_SEEN], plays[MP_SEEN];
    // Whether a game's member plays a character or only watches decides which game runs an enemy (mp_foe_runs_here).
    int mine = mp_party_find(&v->party, name);
    int me_plays = mine < 0 || mp_party_pick(&v->party, mine, 0) >= 0;
    for (int k = 0; k < v->peers_n; k++) {
        const MpPeer *peer = &v->peers[k];
        members[k] = (int8_t)mp_party_find(&v->party, peer->name);
        plays[k] = (int8_t)(members[k] < 0 || mp_party_pick(&v->party, members[k], 0) >= 0);
        if (peer->pose.map != me->map || peer->pose.event[0] || (peer->pose.flags & MP_POSE_PAUSED) || !mp_in_range(me->pos, peer->pose.pos)) members[k] = -1;
        if (members[k] >= 0) {
            match_foes(me, &peer->pose, matches[k]);
            ActionSource *source = &combat.action_source[members[k]];
            snprintf(source->name, sizeof source->name, "%s", peer->name);
            source->baseline = peer->pose.baseline;
            memset(source->foes, 0, sizeof source->foes);
            for (int index = 0; index < me->foes_n; index++) {
                if (matches[k][index] >= 0) source->foes[(int)matches[k][index]] = combat.foe_handles[index];
            }
        }
    }
    for (int i = 0; i < me->foes_n; i++) {
        MpFoe *f = &me->foes[i];
        const MpFoe *runs = NULL;
        const char *runs_name = NULL;
        int runs_peer = -1;
        uint32_t dealt = 0, shield_dealt = 0;
        int peer_dispel = 0, peer_wake = 0;
        Copy x = {
            .handle = combat.foe_handles[i], .type = f->type, .hp = f->hp,
            .home = {f->home[0], f->home[1], f->home[2]}, .nth = f->nth
        };
        for (int k = 0; k < combat.last_n; k++)
            if (combat.last[k].handle == x.handle) x = combat.last[k];
        uint32_t previous_hp = x.hp;
        if (chain_now || combat.was_chain) x.chain_grace_ns = now_ns + 1500000000ull;

        FoeHit *fh = foe_hit_get(x.handle);
        const MpFoe *peer_foes[MP_SEEN];
        Taken *peer_taken[MP_SEEN];
        int peer_member[MP_SEEN];
        uint64_t peer_state_ns[MP_SEEN];
        int peer_n = 0;
        for (int k = 0; k < v->peers_n; k++) {
            if (members[k] < 0 || matches[k][i] < 0) continue;
            const MpFoe *t = &v->peers[k].pose.foes[(int)matches[k][i]];
            if (t->runs) {
                if (!runs || mp_foe_runner_cmp(v->peers[k].name, plays[k], runs_name, plays[runs_peer]) < 0) {
                    runs = t;
                    runs_name = v->peers[k].name;
                    runs_peer = k;
                }
            } else {
                Taken *tk = taken_for(v->peers[k].name, x.handle, t, now_ns);
                if (tk && peer_n < MP_SEEN) {
                    peer_foes[peer_n] = t;
                    peer_taken[peer_n] = tk;
                    peer_member[peer_n] = members[k];
                    peer_state_ns[peer_n] = v->peers[k].state_ns;
                    peer_n++;
                }
            }
        }

        int runner_plays = runs ? plays[runs_peer] : 1;
        int follow_now = !mp_foe_runs_here(name, me_plays, x.ran, runs_name, runner_plays);
        // An enemy whose runner no longer shows it and whose defeat by that runner waits in the queue (mp_enemy_defeated
        // found no copy within 12 m of the home the defeat names) is defeated here, not run. Run cont250: Ann's game
        // defeated 3777/0 and sent the defeat; Cal's game logged nothing of it, took the enemy over at 26406 of 126539
        // HP, and fought it alone while the party waited for him.
        if (!runs && x.had_owner && !x.defeated && f->hp) {
            for (int q = 0; q < combat.pending_n; q++) {
                const PendingDefeat *pd = &combat.pending[q];
                if (pd->event.map != me->map || pd->event.id != x.type || pd->event.nth != x.nth || !mp_name_eq(pd->event.from, x.owner)) continue;
                uint32_t left = 0;
                if (apply_defeat(c, g, x.handle, &left, NULL) && !left) {
                    rt_log("mp: enemy %u/%u: %s's game ran it, no longer shows it, and sent its defeat (home %.1f m from this "
                           "game's copy): defeated here", x.type, x.nth, x.owner, mp_apart(pd->event.home, x.home));
                    x.defeated = 1;
                    x.hp = f->hp = 0;
                    dead_mark(f, x.handle, 0, now_ns);
                    combat.pending[q] = combat.pending[--combat.pending_n];
                }
                break;
            }
        }
        // The same while that defeat still waits in the encounter queue, which mp_combat_take_defeats does not read during
        // this game's Chain Attack: the copy keeps following its runner, untouched, until the chain ends and the defeat is
        // taken. Run cont357: Cal's game was in a chain when Ann's game defeated the boss 531/0 outside one; it took the
        // boss over at 101421 HP and fought it alone for 40 s while the party's games played the next story scene.
        if (!runs && x.had_owner && !x.defeated && f->hp && mp_client_defeat_queued(me->map, x.type, x.nth, x.owner)) {
            if (!x.defeat_wait_said) {
                x.defeat_wait_said = 1;
                rt_log("mp: enemy %u/%u: %s's game ran it, no longer shows it, and its defeat waits in the queue until this "
                       "game's Chain Attack ends: not taken over", x.type, x.nth, x.owner);
            }
            if (fh) fh->runs = 0;
            for (int p = 0; p < peer_n; p++) peer_taken[p]->foe = *peer_foes[p];
            now[i] = x;
            continue;
        }
        // At 0 HP the enemy is already dying here (run cont78: a respawned 971/1 that Cal's game had defeated).
        if (!runs && x.had_owner && !x.defeated && f->hp)
            rt_log("mp: enemy %u/%u: %s's game ran it and no longer shows it (defeated there, left behind, or out of range): "
                   "this game runs it from now on, at %u of %u HP", x.type, x.nth, x.owner, f->hp, f->max_hp);
        if (runs && !follow_now && !x.ran && !runner_plays)
            rt_log("mp: enemy %u/%u: %s's game ran it, and %s only watches; this game's member plays, so this game runs it "
                   "from now on and the battles of the members near see it", x.type, x.nth, runs_name, runs_name);
        // Each game counts only the hits of the games that follow it: two runners never see each other's damage. The
        // game ranked second gives way a frame later; a pair that stays is logged once, and its end with its length.
        if (!follow_now && runs) {
            if (!x.both_since_ns) x.both_since_ns = now_ns;
            if (!x.both_said && mp_elapsed_ns(now_ns, x.both_since_ns) > 3 * SEC_NS) {
                x.both_said = 1;
                rt_log("mp: enemy %u/%u: %s's game has run it as well as this one for 3 s, at %u of %u HP there and %u "
                       "here: neither counts the other's hits", x.type, x.nth, runs_name, runs->hp, runs->max_hp, f->hp);
            }
        } else if (x.both_since_ns) {
            if (x.both_said)
                rt_log("mp: enemy %u/%u: run by two games for %.0f s; now %s", x.type, x.nth,
                       mp_elapsed_ns(now_ns, x.both_since_ns) / 1e9, follow_now ? "this game follows" : "this game alone runs it");
            x.both_since_ns = 0;
            x.both_said = 0;
        }
        if (!follow_now) {
            // Owner: accumulate verified peer dealt/shield_dealt/dispel/wake deltas.
            for (int p = 0; p < peer_n; p++) {
                const MpFoe *t = peer_foes[p];
                Taken *tk = peer_taken[p];
                // The previous owner's HP already includes these followers' contributions.
                if (x.had_owner) tk->foe = *t;
                uint32_t d = t->dealt - (t->dealt < tk->foe.dealt ? 0 : tk->foe.dealt);
                uint32_t sd = t->shield_dealt - (t->shield_dealt < tk->foe.shield_dealt ? 0 : tk->foe.shield_dealt);
                dealt += d;
                shield_dealt += sd;
                if (!chain_now && !combat.was_chain) tk->sum += d;
                // A member's copy that stays a tenth of the maximum or more below this game's HP while its damage
                // stops coming: its hits are lost on the way. Run cont202: Cal's copy of 2487/0 went from 17019 to 0
                // in a minute while Bea's game, which ran it, stayed at 15920; it came back at full strength on Cal's.
                if (f->max_hp && t->hp + f->max_hp / 10 < f->hp && !d) {
                    if (!tk->gap_since_ns) tk->gap_since_ns = now_ns;
                    if (!tk->gap_said && mp_elapsed_ns(now_ns, tk->gap_since_ns) > 5 * SEC_NS) {
                        tk->gap_said = 1;
                        rt_log("mp: enemy %u/%u: %s's copy has %u of %u HP and this game, which runs it, %u; no damage "
                               "from it for 5 s (its count %u, taken %u, its copy runs %u)", x.type, x.nth, tk->name,
                               t->hp, f->max_hp, f->hp, t->dealt, tk->foe.dealt, t->runs);
                    }
                } else {
                    tk->gap_since_ns = 0;
                }
                peer_dispel |= t->dispel_seq && t->dispel_seq != tk->foe.dispel_seq;
                peer_wake |= t->wake_seq && t->wake_seq != tk->foe.wake_seq;
            }
            if (fh && !chain_now && !combat.was_chain) x.own_sum += fh->direct_dealt;
            // Once a minute for an enemy of 100000 HP or more: whose damage this game took off, and how far the HP
            // fell. Run cont286: the party fought Moebius Y (1881700 HP) for 35 minutes, the solo game for 13.
            if (f->max_hp >= 100000 && mp_elapsed_ns(now_ns, x.sums_ns) >= 60 * SEC_NS) {
                if (x.sums_ns) {
                    char who[256];
                    int w = snprintf(who, sizeof who, "this game's characters %llu", (unsigned long long)x.own_sum);
                    for (int p = 0; p < peer_n && w < (int)sizeof who; p++)
                        w += snprintf(who + w, sizeof who - (size_t)w, ", %s %llu", peer_taken[p]->name, (unsigned long long)peer_taken[p]->sum);
                    rt_log("mp: enemy %u/%u, run here: damage in the last %.0f s outside Chain Attacks: %s; its HP went from %u to %u of %u",
                           x.type, x.nth, mp_elapsed_ns(now_ns, x.sums_ns) / 1e9, who, x.sums_hp, f->hp, f->max_hp);
                }
                x.own_sum = 0;
                for (int p = 0; p < peer_n; p++) peer_taken[p]->sum = 0;
                x.sums_ns = now_ns;
                x.sums_hp = f->hp;
            }
            if (fh) fh->direct_dealt = fh->shield_dealt = 0, fh->runs = 1;
            int in_chain_grace = chain_now || combat.was_chain;
            x.hp = in_chain_grace ? f->hp : (f->hp > dealt ? f->hp - dealt : 0);
            x.dealt = 0;
            x.shield_dealt = 0;
            x.ran = 1;
            x.had_owner = 0;
            x.owner_react_init = 0;
            x.reaction_sample_ns = 0;
            x.local_status_rows = 0;
        } else {
            if (fh) {
                x.dealt += fh->direct_dealt;
                x.shield_dealt += fh->shield_dealt;
                fh->direct_dealt = fh->shield_dealt = 0;
                fh->runs = 0;
            }
            // The level and maximum HP are the running game's: each game rolls a field enemy's level within its
            // placement's range when it spawns it, so one enemy can be of two levels and two maxima on two games, and
            // the HP the runner sends filled its bar to another fraction here. In run cont187 t2492 was L46 with 113220
            // HP on Ann's and Bea's games and L45 with 107227 on Cal's and Dee's.
            if (runs->level && runs->max_hp && (runs->level != f->level || runs->max_hp != f->max_hp))
                foe_level_set(c, g, x.handle, runs->level, runs->max_hp, f, x.type, x.nth, runs_name);
            if (!f->hp && runs->hp && !x.defeated && x.hp)
                rt_log("mp: enemy %u/%u: at 0 HP here while %s's game, which runs it, has %u of %u (sent here: %u dealt)",
                       x.type, x.nth, runs_name, runs->hp, runs->max_hp, x.dealt);
            int in_chain_grace = chain_now || (x.chain_grace_ns && now_ns < x.chain_grace_ns);
            if (in_chain_grace) {
                x.hp = runs->hp;
            } else {
                if (x.had_owner && runs->hp > x.owner_hp) x.hp = runs->hp;   // reflect owner heals / resets
                else x.hp = f->hp < runs->hp ? f->hp : runs->hp;
                // The lower of the two hides only this game's hits on their way to the runner. A copy that stays a
                // tenth of the maximum or more under the runner's HP for FOLLOW_LOW_NS went apart from it (each game
                // keeps its own copy through a game over, a runner that changed, a hit the runner never counted), and
                // would keep the lower HP for good: it takes the runner's. In run cont349 the copies of 2526/0 on Bea's
                // and Cal's games stood at 46485 of 56700 while Ann's game ran it at 53435; Cal's then reached its
                // floor of 1 HP (mp_follower_damage), where every hit of his counts nothing, and the runner had 3265
                // of his damage in all.
                uint32_t top = runs->max_hp ? runs->max_hp : f->max_hp;
                if (top && x.hp + top / 10 < runs->hp) {
                    if (!x.low_since_ns) x.low_since_ns = now_ns;
                    else if (mp_elapsed_ns(now_ns, x.low_since_ns) >= FOLLOW_LOW_NS) {
                        static uint64_t said_ns;
                        if (mp_log_due(&said_ns, now_ns, 10000))
                            rt_log("mp: enemy %u/%u: this game's copy has stood at %u HP for %.0f s while %s's game, which "
                                   "runs it, has %u of %u: the runner's HP is taken", x.type, x.nth, x.hp,
                                   mp_elapsed_ns(now_ns, x.low_since_ns) / 1e9, runs_name, runs->hp, top);
                        x.hp = runs->hp;
                        x.low_since_ns = 0;
                    }
                } else {
                    x.low_since_ns = 0;
                }
                if (runs->hp > 0 && x.hp == 0) x.hp = 1;                     // never kill before owner does
            }
            x.owner_hp = runs->hp;
            if (!x.had_owner || !mp_name_eq(x.owner, runs_name)) x.owner_react_init = 0, x.reaction_sample_ns = 0;   // each owner counts its own
            x.had_owner = 1;
            snprintf(x.owner, sizeof x.owner, "%s", runs_name);
            x.ran = 0;
            f->dealt = x.dealt;
            f->shield_dealt = x.shield_dealt;
            // Drive this non-owner enemy's attacks from the owner via decide_action_hook.
            RemoteAction *rfa = remote_foe_act_for(x.handle, 1);
            if (rfa) {
                int ridx = (int)(rfa - combat.remote_foe_act);
                seen_remote_foe[ridx] = 1;
                if (rfa->member != members[runs_peer]) *rfa = (RemoteAction){.handle = x.handle};
                rfa->member = (uint8_t)members[runs_peer];
                rfa->index = (uint8_t)matches[runs_peer][i];
                observe_action(rfa, runs->action);
            }
        }
        f->runs = (uint8_t)x.ran;
        if (chain_result.hp_mask & (1u << i)) x.hp = chain_result.hp[i];
        // Between pickers the encounter owner's snapshot can already contain the lethal hit.
        else if (me->chain_session && i + 1 == me->chain_target && me->chain_phase < CHAIN_END) x.hp = f->hp;
        if (x.defeated) x.hp = 0;
        // Any write that raises the HP of an enemy this game runs is said with its source.
        if (x.ran && x.hp > f->hp && f->hp) {
            static uint64_t raise_said_ns;
            if (mp_log_due(&raise_said_ns, now_ns, 2000))
                rt_log("mp: enemy %u/%u, run here: its HP is set up from %u to %u of %u (%s)", x.type, x.nth, f->hp, x.hp,
                       f->max_hp, (chain_result.hp_mask & (1u << i)) ? "the Chain Attack's result" :
                       me->chain_session && i + 1 == me->chain_target ? "the Chain Attack's target" : "a member's copy");
        }
        if (x.hp != f->hp) {
            uint32_t want = x.hp;
            f->hp = x.hp = mp_hp_set(c, g, x.handle, x.hp);
            // The side's damage step (main+0x2e56ac) stops at the boss's scripted floor (stats +0x18), which only the
            // game that runs the enemy may hold: a copy here kept 1230660 of Z's HP for minutes in run cont377 while
            // the runner's went below it. A copy is given the value directly (main+0x2e5698, side and actor copy).
            if (!x.ran && x.hp > want && want) {
                uint64_t st = mp_stats(c, g, x.handle), actor = mp_battle_actor(c, x.handle);
                uint64_t status = actor ? world_rd64(actor + 0x38) : 0;
                uint64_t mirror = status ? rt_call(c, world_rd64(world_rd64(status) + 0x70), 1, status) : 0;
                if (st) rt_call(c, MOD_MAIN_BASE + 0x2e5698, 2, st, (uint64_t)want);
                if (mirror && mirror != st) rt_call(c, MOD_MAIN_BASE + 0x2e5698, 2, mirror, (uint64_t)want);
                static uint64_t floor_said_ns;
                if (mp_log_due(&floor_said_ns, now_ns, 10000))
                    rt_log("mp: enemy %u/%u: this game's copy stopped at %u HP, its scripted floor, above the runner's %u: "
                           "the runner's is written", x.type, x.nth, x.hp, want);
                f->hp = x.hp = mp_hp_get(c, g, x.handle);
            }
        }
        if (x.ran && previous_hp && !x.hp && combat.in_party_multi) send_defeat(me->map, x.type, x.nth, x.home);
        if (x.hp == 0) dead_mark(f, x.handle, x.ran && !x.defeated, now_ns);

        uint64_t actor = is_spawned_unready(x.handle) ? 0 : mp_battle_actor(c, x.handle);
        uint64_t st = actor ? world_rd64(actor + 0x38) : 0;
        if (st) {
            // The owner combines each party member's aggro and chooses the target.
            if (is_enemy_holder(st)) {
                if (f->runs) {
                    // Every 10 s per enemy, before the members' totals are written: this game's own characters' four
                    // raw kinds (the runner's game adds them itself and never writes them), and for another member's
                    // character the total here and the total its holder reports (want). A character that is down has
                    // no entry, so it reads 0.
                    static struct { uint32_t handle; uint64_t ns; } aggro_said[8];
                    int said_at = -1;
                    for (int k = 0; k < 8 && said_at < 0; k++)
                        if (aggro_said[k].handle == x.handle) said_at = k;
                    for (int k = 0; k < 8 && said_at < 0; k++)
                        if (!aggro_said[k].handle || mp_elapsed_ns(now_ns, aggro_said[k].ns) > 60 * SEC_NS) said_at = k;
                    if (combat.in_party_multi && said_at >= 0 && (aggro_said[said_at].handle != x.handle ||
                        mp_elapsed_ns(now_ns, aggro_said[said_at].ns) >= 10 * SEC_NS)) {
                        aggro_said[said_at].handle = x.handle;
                        aggro_said[said_at].ns = now_ns;
                        char text[600];
                        size_t n = 0;
                        text[0] = 0;
                        for (int s = 0; s < MP_CHARS && n + 64 < sizeof text; s++) {
                            int idx = combat.slot_actor_idx[s];
                            if (idx < 0) continue;
                            if (!remote_fighter(s)) {
                                float kind[4] = {0, 0, 0, 0};
                                uint64_t ent = world_rd64(st + ST_AGGRO_TBL + (uint64_t)idx * 8ull);
                                if (ent) plat_mem_read(ent + 0x04, kind, 16);
                                n += (size_t)snprintf(text + n, sizeof text - n, "%ss%d %.0f/%.0f/%.0f/%.0f%s", n ? ", " : "", s,
                                                      kind[0], kind[1], kind[2], kind[3], ent ? "" : " (no entry)");
                                continue;
                            }
                            uint32_t want = 0;
                            int reported = 0;
                            for (int p = 0; p < peer_n; p++)
                                if (v->party.owner[s] == peer_member[p]) want = peer_foes[p]->aggro[s], reported = 1;
                            n += (size_t)snprintf(text + n, sizeof text - n, "%ss%d* %.0f want %s%u", n ? ", " : "", s,
                                                  aggro_read_slot(st, idx), reported ? "" : "none ", want);
                        }
                        uint32_t th = 0;
                        plat_mem_read(actor + TARGET, &th, 4);
                        rt_log("mp: enemy %u/%u: aggro before this frame's write (own: kinds 0/1/2/3; *: another game's "
                               "character) %s; targets s%d", x.type, x.nth, n ? text : "none", th ? slot_of_handle(th) : -1);
                    }
                    for (int p = 0; p < peer_n; p++) {
                        const MpFoe *t = peer_foes[p];
                        for (int s = 0; s < MP_CHARS; s++) {
                            if (v->party.owner[s] != peer_member[p] || combat.slot_actor_idx[s] < 0) continue;
                            float want = (float)t->aggro[s];
                            float cur = aggro_read_slot(st, combat.slot_actor_idx[s]);
                            if (fabsf(want - cur) > 1.0f || (want == 0.0f && cur > 0.0f))
                                aggro_write_slot(c, st, combat.slot_actor_idx[s], want);
                        }
                    }
                } else if (runs && runs->aggro_target < MP_CHARS) {
                    uint32_t th = mp_body_of(g, runs->aggro_target);
                    if (th) memcpy((void *)(uintptr_t)(actor + TARGET), &th, 4);
                    int16_t tidx = combat.slot_actor_idx[runs->aggro_target];
                    if (tidx >= 0) memcpy((void *)(uintptr_t)(st + ST_AGGRO_LEAD), &tidx, 2);
                }
            }

            // Set enrage before Burst so XC3 applies the calm timer.
            if (!f->runs && runs && is_enemy_holder(st)) {
                if (runs->enraged != f->enraged) {
                    rt_call(c, MOD_MAIN_BASE + FN_ENRAGE_SET, 3, st, (uint64_t)(runs->enraged != 0), (uint64_t)0);
                }
                float cur_c = 0.0f, want_c = (float)runs->calm_q * 0.1f;
                plat_mem_read(st + 0x1c1c, &cur_c, 4);
                if (fabsf(cur_c - want_c) > 0.35f || (!runs->calm_q && cur_c > 0.0f))
                    memcpy((void *)(uintptr_t)(st + 0x1c1c), &want_c, 4);
            }

            if (f->react >= 3 && f->react <= 8) {
                x.last_combo = f->react;
                x.last_combo_ns = now_ns;
            }
            if (f->runs) {
                int cur_r = f->react;
                for (int p = 0; p < peer_n; p++) {
                    const MpFoe *t = peer_foes[p];
                    Taken *tk = peer_taken[p];
                    if (!t->react_seq || t->react_seq == tk->foe.react_seq) continue;
                    int ev = t->react_ev;
                    if (ev < 1 || ev > 8) continue;
                    int ok = 0;
                    if (ev == 1 || ev == 2) {
                        uint8_t rf = 0;
                        plat_mem_read(actor + 0x1e5, &rf, 1);
                        ok = rf <= 2 && (cur_r == 0 || cur_r == 3);
                    } else {
                        ok = react_can_transition(cur_r, ev) ||
                             (cur_r == 0 && x.last_combo_ns && mp_elapsed_ns(now_ns, x.last_combo_ns) < SEC_NS &&
                              react_can_transition(x.last_combo, ev));
                    }
                    uint16_t remaining = remaining_reaction(t->react_rem_q, peer_state_ns[p], now_ns);
                    if (!ok || (t->react_max_q && !remaining)) continue;
                    apply_synced_reaction(c, g, actor, st, fh, f, ev, t->react_kb, t->react_applier,
                                          remaining, t->react_max_q, t->calm_q);
                    if (ev >= 3) {
                        cur_r = ev, x.last_combo = (uint8_t)ev, x.last_combo_ns = now_ns;
                        uint64_t rb = react_block(c, st);
                        float r_rem = 0.0f, r_max = 0.0f;
                        if (plat_mem_read(rb + 0x0c, &r_rem, 4) && plat_mem_read(rb + 0x10, &r_max, 4))
                            f->react_rem_q = quantize_timer(r_rem), f->react_max_q = quantize_timer(r_max);
                    }
                    if (fh) {
                        bump_seq(&fh->react_seq);
                        fh->react_ev = (uint8_t)ev;
                        fh->react_kb = t->react_kb;
                        fh->react_applier = t->react_applier;
                        copy_reaction(f, fh);
                    }
                    f->react = (uint8_t)cur_r;
                }
            } else if (runs) {
                int in_local_grace = fh && fh->react_at_ns && mp_elapsed_ns(now_ns, fh->react_at_ns) < SEC_NS;
                uint64_t sample_ns = v->peers[runs_peer].state_ns;
                uint16_t remaining = remaining_reaction(runs->react_rem_q, sample_ns, now_ns);
                if (!x.owner_react_init) {
                    x.owner_react_init = 1;
                    x.owner_react_seq = runs->react_seq;
                } else if (runs->react_seq && runs->react_seq != x.owner_react_seq) {
                    x.owner_react_seq = runs->react_seq;
                    int ev = runs->react_ev;
                    int self_echo = runs->react_applier < MP_CHARS && !remote_fighter(runs->react_applier) &&
                                    fh && fh->react_ev == ev && fh->react_at_ns &&
                                    mp_elapsed_ns(now_ns, fh->react_at_ns) < 1500000000ull;
                    if (ev >= 1 && ev <= 8 && !self_echo && (!runs->react_max_q || remaining)) {
                        apply_synced_reaction(c, g, actor, st, fh, f, ev, runs->react_kb, runs->react_applier,
                                              remaining, runs->react_max_q, runs->calm_q);
                        if (ev >= 3) f->react = (uint8_t)ev;
                    }
                }
                // Keep ongoing combo timer synced from owner (prevents early expiry blocking remote continuation).
                if (!in_local_grace && sample_ns != x.reaction_sample_ns) {
                    x.reaction_sample_ns = sample_ns;
                    if (runs->react >= 3 && runs->react <= 8) {
                        if (f->react == runs->react && runs->react_rem_q > 0) {
                            uint64_t rb = react_block(c, st);
                            float cur_rem = 0.0f, want_rem = (float)remaining * 0.1f;
                            float want_max = runs->react_max_q > 0 ? (float)runs->react_max_q * 0.1f : want_rem;
                            if (want_max < want_rem) want_max = want_rem;
                            plat_mem_read(rb + 0x0c, &cur_rem, 4);
                            if (fabsf(cur_rem - want_rem) > 1.0f) {
                                memcpy((void *)(uintptr_t)(rb + 0x0c), &want_rem, 4);
                                memcpy((void *)(uintptr_t)(rb + 0x10), &want_max, 4);
                            }
                        } else if (f->react == 0 && runs->react != 6 && runs->react != 8 && remaining > 0) {
                            apply_synced_reaction(c, g, actor, st, fh, f, runs->react, 1, runs->react_applier,
                                                  remaining, runs->react_max_q, runs->calm_q);
                            f->react = runs->react;
                        }
                    } else if (runs->react == 0 && f->react >= 3) {
                        uint64_t vt = world_rd64(st);
                        if (vt) rt_call(c, world_rd64(vt + 0x200), 1, st);
                        uint8_t z = 0;
                        uint32_t d4 = 0;
                        memcpy((void *)(uintptr_t)(actor + 0x1e5), &z, 1);
                        if (plat_mem_read(actor + 0x1d4, &d4, 4)) {
                            d4 &= ~0xff0u;
                            memcpy((void *)(uintptr_t)(actor + 0x1d4), &d4, 4);
                        }
                        f->react = 0;
                    }
                }
            }

            if (f->runs) {
                if (shield_dealt > 0) rt_call(c, MOD_MAIN_BASE + FN_SHIELD_ABSORB, 2, st, (uint64_t)shield_dealt);
                if (peer_dispel) rt_call(c, MOD_MAIN_BASE + FN_AIL_CLEAR, 3, st, (uint64_t)9, (uint64_t)1);
                if (peer_wake && status_has_row(st, 26))
                    rt_call(c, MOD_MAIN_BASE + FN_AIL_REMOVE, 4, st, (uint64_t)26, (uint64_t)0, (uint64_t)1);
                // Merge genuinely new/refreshed statuses inflicted by non-owner peers.
                for (int p = 0; p < peer_n; p++) {
                    const MpFoe *t = peer_foes[p];
                    Taken *tk = peer_taken[p];
                    for (int s = 0; s < t->st_n; s++) {
                        const MpEffect *ns = &t->st[s];
                        const MpEffect *prev = NULL;
                        for (int q = 0; q < tk->foe.st_n; q++)
                            if (tk->foe.st[q].row == ns->row) { prev = &tk->foe.st[q]; break; }
                        int is_new = !prev || ns->applier != prev->applier || ns->init_q != prev->init_q || ns->rem_q > prev->rem_q ||
                            ns->param0 != prev->param0 || ns->param1 != prev->param1 || ns->param2 != prev->param2;
                        if (is_new) status_apply_one(c, st, actor, ns, 0, 0);
                    }
                }
                // Re-read authoritative owner status slots for broadcast.
                f->st_n = (uint8_t)status_read_list(st, f->st, ST_SLOT_MAX, 0, 0);
            } else if (runs) {
                // Non-owner: capture locally-applied statuses to forward to owner, then mirror owner's authoritative slots.
                MpEffect local_only[ST_SLOT_MAX];
                int ln = status_read_list(st, local_only, ST_SLOT_MAX, 1, 0);
                uint64_t local_rows = 0;
                for (int s = 0; s < ln; s++) local_rows |= 1ull << local_only[s].row;
                for (int row = 1; row <= MP_STATUS_ROW_MAX; row++) {
                    uint64_t bit = 1ull << row;
                    if (!(local_rows & bit)) x.local_st_grace[row] = 0;
                    else if (!(x.local_status_rows & bit)) x.local_st_grace[row] = now_ns + SEC_NS;
                }
                x.local_status_rows = local_rows;
                for (int s = 0; s < runs->st_n; s++) x.local_st_grace[runs->st[s].row] = 0;
                status_mirror(c, st, actor, runs->st, runs->st_n, x.local_st_grace, now_ns);
                f->st_n = (uint8_t)ln;
                if (ln) memcpy(f->st, local_only, (size_t)ln * sizeof *local_only);
            }
            if (fh) fh->was_sleeping = (uint8_t)status_has_row(st, 26);
        }
        for (int p = 0; p < peer_n; p++) peer_taken[p]->foe = *peer_foes[p];
        now[i] = x;
    }

    int kept_rfa = 0;
    for (int i = 0; i < combat.remote_foe_act_n; i++)
        if (seen_remote_foe[i]) combat.remote_foe_act[kept_rfa++] = combat.remote_foe_act[i];
    combat.remote_foe_act_n = kept_rfa;

    int kept = 0;
    for (int i = 0; i < combat.taken_n; i++)
        if (combat.taken[i].seen || mp_elapsed_ns(now_ns, combat.taken[i].last_seen_ns) < 5 * SEC_NS)
            combat.taken[kept++] = combat.taken[i];
    combat.taken_n = kept;

    int kept_fh = 0;
    for (int i = 0; i < combat.foe_hit_n; i++)
        if (in_my_foes(combat.foe_hit[i].handle, me->foes_n)) combat.foe_hit[kept_fh++] = combat.foe_hit[i];
    combat.foe_hit_n = kept_fh;
    combat.was_chain = (uint8_t)chain_now;

    if (me->foes_n) memcpy(combat.last, now, (size_t)me->foes_n * sizeof *now);
    combat.last_n = me->foes_n;
    if (combat.pending_n && !chain_now) retry_defeats(c, g, v, me, now_ns);
    // A defeat waits out this game's Chain Attack; its time limit counts from the Chain Attack's end, or a defeat that
    // came early in a long Chain Attack would lapse unapplied (retry_defeats).
    for (int i = 0; chain_now && i < combat.pending_n; i++) combat.pending[i].received = now_ns;
    sCombatWorld = g;
    combat.map = me->map;
}
