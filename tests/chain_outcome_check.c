// Exercise the game callbacks with two independent fighter orders and native score models.
#include <assert.h>
#include <stdarg.h>

#include "mp_combat.c"

static uint32_t order_tp, art_tp;
static uint64_t missing_binding;
static uint64_t actor_registry;
static int qualified, rolls;
static int grade_sends;
static uint32_t hud_reply[3];
static int pick_sends;
static uint8_t *active_chain;
static uint8_t battle_chain_flags[2];
static const uint8_t rating[9] = {0x23, 1, 0x34, 0, 3, 3, 2, 3, 1};

void plat_mutex_lock(PlatMutex *lock) {
    assert(lock == &chain_hud_lock);
}

void plat_mutex_unlock(PlatMutex *lock) {
    assert(lock == &chain_hud_lock);
}

void mp_client_chain_grade(uint32_t session, uint8_t round, uint8_t ordinal, uint32_t score) {
    assert(session == 81 && round == 2 && ordinal == grade_sends + 1 && score == 21u * grade_sends);
    grade_sends++;
}

void mp_client_chain_pick(uint32_t session, uint8_t round, uint8_t ordinal, const MpPick *pick) {
    assert(session == 81 && round == 2 && ordinal == 3 && pick == &ch.made[3 % MP_PICKS]);
    pick_sends++;
}

uint64_t world_rd64(uint64_t address) {
    if (address == MOD_MAIN_BASE + CHAIN || address == (uintptr_t)active_chain) return (uintptr_t)active_chain;
    if (address == MOD_MAIN_BASE + ACTORS) return actor_registry;
    if (address == missing_binding) return 0;
    return address;
}

int plat_mem_read(uint64_t address, void *out, size_t size) {
    if (address == MOD_MAIN_BASE + BATTLE + CHAIN_ON && size == sizeof battle_chain_flags) memcpy(out, battle_chain_flags, size);
    else if (active_chain && address == (uintptr_t)active_chain + CHAIN_PHASE && size == 1) memcpy(out, active_chain + CHAIN_PHASE, size);
    else return 0;
    return 1;
}

void rt_log(const char *format, ...) { (void)format; }

uint64_t rt_call(Cpu *c, uint64_t function, int count, ...) {
    va_list args;
    va_start(args, count);
    uint64_t first = va_arg(args, uint64_t);
    switch (function - MOD_MAIN_BASE) {
    case 0x1b078c:
        memcpy((void *)(uintptr_t)va_arg(args, uint64_t), hud_reply, 10);
        c->x[0] = 1;
        break;
    case FN_CHAIN_ART_BUSY: c->x[0] = 0; break;
    case FN_CHAIN_SCORE: c->x[0] = order_tp; break;
    case FN_CHAIN_GET_ART_TP: c->x[0] = art_tp; break;
    case FN_CHAIN_BODY_INDEX: c->x[0] = va_arg(args, uint64_t) == 37 ? 16 : UINT32_MAX; break;
    case FN_CHAIN_ACTOR_INDEX: c->x[0] = va_arg(args, uint64_t) == 36 ? 17 : UINT32_MAX; break;
    case FN_CHAIN_SET_TP: order_tp = (uint32_t)va_arg(args, uint64_t); break;
    case FN_CHAIN_SET_ART_TP: art_tp = (uint32_t)va_arg(args, uint64_t); break;
    case FN_CHAIN_RATING:
        rolls++;
        va_arg(args, uint64_t);
        if (qualified) memcpy((void *)(uintptr_t)va_arg(args, uint64_t), rating, sizeof rating);
        c->x[0] = qualified;
        break;
    case FN_CHAIN_REACTIVATE: rolls++; break;
    case 0x1ae43c: {
        uint8_t *state = (uint8_t *)(uintptr_t)first;
        if (state[CHAIN_BITS + 2] & 1) {
            mp_game_chain_pair_target(c);
            assert(!c->x[0]);
            mp_game_chain_pair_available(c);
            assert(c->x[0] == 1);
            c->x[0] = first;
            mp_game_chain_pair_order(c);
            assert(c->x[0] == 1);
            c->x[0] = first;
            c->x[1] = 1;
            mp_game_chain_reactivation(c);
            state[CHAIN_PHASE] = CHAIN_REACTIVATED;
            c->x[0] = 0;
        } else {
            state[CHAIN_PHASE] = CHAIN_END;
            c->x[0] = 1;
        }
        break;
    }
    default: assert(0);
    }
    va_end(args);
    return c->x[0];
}

static void Check_Picker_Exit(void) {
    Cpu cpu = {0};
    static MpPose chooser;
    uint8_t state[0x400] = {0};
    uint32_t reply[3] = {0};
    ch = (ChainState){.session = 81, .round = 2, .picks = 3, .chose = CHAIN_WHO};
    state[CHAIN_FIGHTER_N] = state[CHAIN_FIGHTER_CHR] = 1;
    state[CHAIN_PHASE] = CHAIN_WHO;
    cpu.x[19] = cpu.x[20] = (uintptr_t)state;
    cpu.x[1] = (uintptr_t)reply;
    hud_reply[0] = 1;
    hud_reply[1] = 2;
    hud_reply[2] = 1;
    mp_game_chain_art_pick(&cpu);
    assert(pick_sends == 1 && ch.made[3].art == 3);

    ch.remote_flow = 1;
    mp_game_chain_art_pick(&cpu);
    assert(cpu.x[0] && !reply[2] && pick_sends == 1);
    sChainArtReply = hud_reply;
    mp_game_chain_art_pick(&cpu);
    assert(cpu.x[0] && reply[2] == 1 && pick_sends == 1);
    sChainArtReply = NULL;
    ch.remote_flow = 0;
    cpu.x[23] = CHAIN_WHO;
    mp_game_chain_pair_exit(&cpu);
    assert(cpu.x[23] == CHAIN_END && pick_sends == 2 && ch.made[3].buttons == (1u << B_PLUS) && !ch.made[3].art);

    chooser.chain_session = 81;
    chooser.round = 2;
    chooser.picks = 3;
    chooser.chain_phase = CHAIN_WHO;
    chooser.pick[3] = ch.made[3];
    assert(chain_pick_for(&chooser, CHAIN_WHO) == &chooser.pick[3]);
    chooser.chain_phase = CHAIN_END;
    assert(!chain_pick_for(&chooser, CHAIN_WHO));
    chooser.picks++;
    assert(chain_pick_for(&chooser, CHAIN_WHO) == &chooser.pick[3]);
    assert(!chain_pick_for(&chooser, CHAIN_ORDER));
    chooser.chain_session++;
    assert(!chain_pick_for(&chooser, CHAIN_WHO));
    assert(mp_pose_in_chain(&chooser));
    chooser.chain_phase = 204;
    assert(!mp_pose_in_chain(&chooser));
    chooser.chain_session = 81;
    chooser.chain_phase = CHAIN_SCORE;
    assert(!chain_pick_for(&chooser, CHAIN_SCORE));
    cpu.x[23] = CHAIN_ORDER_OURO;
    mp_game_chain_pair_exit(&cpu);
    chooser.pick[3] = ch.made[3];
    assert(pick_sends == 3 && chain_pick_for(&chooser, CHAIN_ORDER) == &chooser.pick[3]);
    chooser.round++;
    assert(!chain_pick_for(&chooser, CHAIN_ORDER));
    ch.aborted = 1;
    cpu.x[23] = CHAIN_ORDER;
    mp_game_chain_pair_exit(&cpu);
    assert(cpu.x[23] == CHAIN_END && pick_sends == 3);
    ch = (ChainState){.last = MP_CHARS};
}

static void Check_Order_Actors(void) {
    Cpu cpu = {0};
    uint8_t state[0x400] = {0}, cards[MP_ORDERS] = {0};
    state[CHAIN_FIGHTER_N] = 1;
    state[CHAIN_FIGHTER_CHR] = 36;
    state[CHAIN_FIGHTER_ACTOR] = 15;
    cards[MP_ORDERS - 1] = 3;
    cards[9] = 37;              // registered body outside the local roster
    cards[0x12 + 9] = 136;     // registered form of the local fighter
    cards[0x24 + 9] = 38;      // absent from both
    mp_mode_fr = 1;
    actor_registry = 1;
    chain_load_orders(&cpu, state, cards);
    const uint8_t *rows = state + CHAIN_ORDERS;
    assert(rows[8] == 16 && rows[10] == UINT8_MAX);
    assert(rows[0x12 + 8] == 17 && rows[0x12 + 10] == 0);
    assert(rows[0x24 + 8] == 15 && rows[0x24 + 10] == 0);
    mp_mode_fr = 0;
    actor_registry = 0;
}

static void Check_Picker(void) {
    static MpView view;
    view.party.n = 4;
    strcpy(view.party.m[0].name, "Host");
    strcpy(view.party.m[1].name, "Leaving");
    strcpy(view.party.m[2].name, "Picker");
    strcpy(view.party.m[3].name, "Watcher");
    view.peers_n = 2;
    strcpy(view.peers[0].name, "Host");
    strcpy(view.peers[1].name, "Picker");
    ch.session = view.peers[0].pose.chain_session = view.peers[1].pose.chain_session = 17;
    ch.round = view.peers[0].pose.round = 2;
    strcpy(ch.starter, "Host");
    strcpy(ch.picker, "Picker");
    strcpy(view.peers[0].pose.picker, "Picker");
    const MpPose *chooser = NULL;
    assert(chain_round_picker(&view, NULL, 0, 0, &chooser, 1) == 2 && chooser == &view.peers[1].pose);
    mp_party_leave(&view.party, 1);
    assert(chain_round_picker(&view, NULL, 0, 0, &chooser, 1) == 1 && chooser == &view.peers[1].pose);
    ch.joined = CHAIN_ACTIVE;
    assert(chain_round_picker(&view, &view.peers[0].pose, 0, 2, &chooser, 1) == 1 && chooser == &view.peers[1].pose);
    mp_party_leave(&view.party, 1);
    assert(chain_round_picker(&view, &view.peers[0].pose, 0, 1, &chooser, 1) == 0 && chooser == &view.peers[0].pose);
    ch.joined = CHAIN_NONE;
    chooser = NULL;
    assert(chain_round_picker(&view, NULL, 0, 0, &chooser, 1) == 0 && !chooser && !strcmp(ch.picker, "Host"));
    ch = (ChainState){.last = MP_CHARS};

    // The starter's game picks for a picker whose game left the Chain Attack, or that chose nothing for
    // CHAIN_PICKER_LOST_NS (run cont45: Bea's game waited six minutes on Dee's order).
    static MpView left;
    left.party.n = 2;
    strcpy(left.party.m[0].name, "Host");
    strcpy(left.party.m[1].name, "Picker");
    left.peers_n = 1;
    strcpy(left.peers[0].name, "Picker");
    ch.session = left.peers[0].pose.chain_session = 21;
    ch.round = left.peers[0].pose.round = 3;
    strcpy(ch.picker, "Picker");
    ch.picked_at = 1000;
    chooser = NULL;
    assert(chain_round_picker(&left, NULL, 0, 0, &chooser, 1000 + CHAIN_PICKER_LOST_NS - 1) == 1 && chooser == &left.peers[0].pose);
    chooser = NULL;
    assert(chain_round_picker(&left, NULL, 0, 0, &chooser, 1000 + CHAIN_PICKER_LOST_NS) == 0 && !chooser && !strcmp(ch.picker, "Host"));
    strcpy(ch.picker, "Picker");
    // Past CHAIN_END: the picker's game may only have ended the Chain Attack first (run cont47), so it is given
    // CHAIN_PICKER_LEFT_NS.
    left.peers[0].pose.chain_phase = 204;
    chooser = NULL;
    assert(chain_round_picker(&left, NULL, 0, 0, &chooser, 1001) == 1 && chooser == &left.peers[0].pose);
    chooser = NULL;
    assert(chain_round_picker(&left, NULL, 0, 0, &chooser, 1001 + CHAIN_PICKER_LEFT_NS - 1) == 1 && chooser == &left.peers[0].pose);
    chooser = NULL;
    assert(chain_round_picker(&left, NULL, 0, 0, &chooser, 1001 + CHAIN_PICKER_LEFT_NS) == 0 && !chooser && !strcmp(ch.picker, "Host"));
    ch = (ChainState){.last = MP_CHARS};
}

static void Check_Tally(void) {
    Cpu cpu = {0};
    uint32_t widget[0x138 / 4] = {0};
    cpu.x[0] = cpu.x[19] = (uintptr_t)widget;
    for (uint32_t score = 0; score <= 210; score += 21) {
        uint32_t art = score % 43;
        widget[0x134 / 4] = art;
        widget[0x130 / 4] = score;
        uint64_t pick = (UINT64_C(2) << 40) | ((uint64_t)(grade_sends + 1) << 32);
        sChainDisplayTp = CHAIN_TP_LOCAL | CHAIN_TP_CUE | pick | 81;
        cpu.x[8] = 3;
        mp_game_chain_grade(&cpu);
        assert(cpu.x[8] == 3);
        cpu.x[21] = score;
        cpu.x[20] = 1;
        mp_game_chain_order_tp(&cpu);
        mp_game_chain_tp(&cpu);
        assert(sChainGradeTp == (CHAIN_TP_READY | pick | score));

        sChainPeerTally = sChainTally;
        sChainDisplayTp = CHAIN_TP_REMOTE | CHAIN_TP_CUE | pick;
        cpu.x[20] = cpu.x[21] = widget[0x130 / 4] = widget[0x134 / 4] = 999;
        mp_game_chain_order_tp(&cpu);
        mp_game_chain_art_tp(&cpu);
        assert(cpu.x[21] == score && cpu.x[20] == art);
        cpu.x[20] = 1;
        mp_game_chain_tp(&cpu);
        assert(cpu.x[20] == 0 && widget[0x130 / 4] == 999);
        sChainDisplayTp |= sChainGradeTp;
        missing_binding = cpu.x[0] + 0x1b8;
        mp_game_chain_grade(&cpu);
        assert(cpu.x[8] == 3);
        missing_binding = 0;
        mp_game_chain_grade(&cpu);
        assert(cpu.x[8] == 4);
        cpu.x[20] = 1;
        mp_game_chain_tp(&cpu);
        assert(cpu.x[20] == 1 && widget[0x130 / 4] == score);
        sChainDisplayTp &= ~CHAIN_TP_CUE;
        mp_game_chain_grade(&cpu);
        assert(cpu.x[8] == 7);
    }
    sChainDisplayTp = 0;
    mp_game_chain_tp(&cpu);
    sChainDisplayTp = CHAIN_TP_LOCAL;
    mp_game_chain_tp(&cpu);
    assert(grade_sends == 11);
    sChainDisplayTp = 0;
}

int main(void) {
    Check_Picker_Exit();
    Check_Tally();
    Check_Order_Actors();
    Check_Picker();
    Cpu cpu = {0};
    uint8_t owner[0x400] = {0}, follower[0x400] = {0};
    uint16_t ratio = 2307;
    memcpy(owner + CHAIN_RATIO, &ratio, sizeof ratio);
    ch.round = 2;
    for (int path = 0; path < 3; path++) {
        ++ch.picks;
        qualified = path == 1;
        chain_result.controller = 1;
        cpu.x[19] = (uintptr_t)owner;
        order_tp = 74 + path * 100;
        art_tp = 42 + path;
        mp_game_chain_score(&cpu);
        if (path != 2) {
            cpu.x[0] = cpu.x[19];
            cpu.x[2] = cpu.x[0] + 0xd4;
            mp_game_chain_rating(&cpu);
        }
        mp_game_chain_ratio(&cpu);
        assert(chain_result.outcome.status == 1 + qualified && chain_result.outcome.ratio == ratio);
        assert(chain_result.outcome.tp == order_tp && chain_result.outcome.gain == art_tp);
        chain_result.controller = -1;
        ch.session = 17;
        mp_combat_clear_transient();
        assert(chain_result.controller == -1 && chain_result.outcome.pick == ch.picks);
        cpu.x[19] = (uintptr_t)follower;
        order_tp = art_tp = 0;
        mp_game_chain_score(&cpu);
        assert(cpu.x[0] == 1 && order_tp == 0);
        chain_result.received = chain_result.outcome;
        mp_game_chain_score(&cpu);
        assert(cpu.x[0] == 0 && order_tp == 74 + path * 100 && art_tp == 42 + path);
        int before = rolls;
        cpu.x[0] = cpu.x[19];
        cpu.x[2] = cpu.x[0] + 0xd4;
        mp_game_chain_rating(&cpu);
        assert(cpu.x[0] == (uint64_t)qualified && (!qualified || !memcmp(follower + 0xd4, rating, sizeof rating)));
        mp_game_chain_ratio(&cpu);
        assert(!memcmp(owner + CHAIN_RATIO, follower + CHAIN_RATIO, sizeof ratio) && rolls == before);
    }
    owner[CHAIN_FIGHTER_N] = 3;
    follower[CHAIN_FIGHTER_N] = 4;
    follower[CHAIN_FIGHTER_CHR + 3 * CHAIN_FIGHTER] = 4;
    follower[CHAIN_TP + 3 * CHAIN_FIGHTER] = 56;
    for (int index = 0; index < 3; index++) {
        uint8_t *left = owner + index * CHAIN_FIGHTER, *right = follower + (2 - index) * CHAIN_FIGHTER;
        left[CHAIN_FIGHTER_CHR] = right[CHAIN_FIGHTER_CHR] = (uint8_t)(index + 1);
        left[CHAIN_FLAGS] = (const uint8_t[]){0x0a, 1, 0x12}[index];
        right[CHAIN_FLAGS] = 0xc5;
        left[CHAIN_TP] = (uint8_t)(40 + index);
        left[CHAIN_TP_BONUS] = (uint8_t)(index - 1);
    }
    cpu.x[0] = (uintptr_t)follower;
    mp_game_chain_reactivation(&cpu);
    assert(cpu.x[0] == CHAIN_REACTIVATE && follower[CHAIN_FLAGS] == 0xc5);
    chain_result.controller = 1;
    cpu.x[0] = (uintptr_t)owner;
    mp_game_chain_reactivation(&cpu);
    assert(cpu.x[0] == CHAIN_FINISH);
    chain_result.received_reactivation = chain_result.reactivation;
    chain_result.controller = -1;
    cpu.x[0] = (uintptr_t)follower;
    int before = rolls;
    mp_game_chain_reactivation(&cpu);
    assert(cpu.x[0] == CHAIN_FINISH && before == rolls);
    assert(follower[CHAIN_FLAGS + 3 * CHAIN_FIGHTER] == CHAIN_USED_BIT && follower[CHAIN_TP + 3 * CHAIN_FIGHTER] == 56);
    for (int index = 0; index < 3; index++) {
        const uint8_t *left = owner + index * CHAIN_FIGHTER, *right = follower + (2 - index) * CHAIN_FIGHTER;
        assert(right[CHAIN_FLAGS] == (0xc4 | left[CHAIN_FLAGS]));
        assert(right[CHAIN_TP] == left[CHAIN_TP] && right[CHAIN_TP_BONUS] == left[CHAIN_TP_BONUS]);
    }
    // Follower eligibility and card generation disagree. The native callback must wait, then use the committed order.
    active_chain = follower;
    battle_chain_flags[1] = 1;
    assert(mp_in_chain());
    battle_chain_flags[1] = 0;
    follower[CHAIN_PHASE] = CHAIN_PAIR_END;
    assert(!mp_in_chain());
    mp_in_chain_now = 1;
    assert(mp_in_chain());
    follower[CHAIN_PHASE] = 0;
    assert(!mp_in_chain());
    mp_in_chain_now = 0;
    ch.session = 1;
    ch.remote_flow = 1;
    follower[CHAIN_PHASE] = CHAIN_PAIR_END;
    cpu.x[19] = (uintptr_t)follower;
    cpu.x[23] = CHAIN_PAIR_END;
    mp_game_chain_pair_exit(&cpu);
    assert(cpu.x[23] == CHAIN_PAIR_END && chain_result.pair_waiting);
    mp_game_chain_pair_close(&cpu);
    assert(!cpu.x[0] && follower[CHAIN_PHASE] == CHAIN_PAIR_END);
    chain_result.received_reactivation.paired = 2;
    chain_result.received_reactivation.group = 2;
    chain_result.received_reactivation.spent = 6;
    ch.offer = ch.round + 1;
    ch.offers[ch.offer % 2][MP_ORDERS - 1] = 1;
    ch.offers[ch.offer % 2][0] = 33;
    ch.offers[ch.offer % 2][8] = 0xbe;
    mp_game_chain_pair_close(&cpu);
    assert(!cpu.x[0] && follower[CHAIN_PHASE] == CHAIN_REACTIVATED && !chain_result.pair_waiting);
    assert(follower[CHAIN_ORDERS] == 33 && follower[CHAIN_PAIR + 2] == 2 && follower[CHAIN_PAIR + 3] == 6);
    mp_game_chain_pair_exit(&cpu);
    assert(cpu.x[23] == CHAIN_REACTIVATED);
    mp_game_chain_pair_close(&cpu);
    assert(!cpu.x[0] && before == rolls);
    ch.round++;
    follower[CHAIN_PHASE] = CHAIN_PAIR_END;
    chain_result.received_reactivation = (MpChainReactivation){.round = ch.round, .paired = 1};
    mp_game_chain_pair_close(&cpu);
    assert(cpu.x[0] == 1 && follower[CHAIN_PHASE] == CHAIN_END);
    puts("chain_outcome_check: rating, ratio, TP, reactivation and paired continuation passed");
    return 0;
}
