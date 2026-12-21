// Party rules (mp.h): which member holds which character, and how that changes as players join and leave and as the
// story changes the party.
//
// Each member has a share, the number of characters they should hold. A change of members sets the shares, and
// mp_party_settle moves characters until the counts meet them: it never takes the character a member is controlling,
// never takes from a member in a battle (that waits until the battle ends), hands a joining player the character
// they already control when it can, and keeps Ouroboros pairs with one player where it can.
//
// Each character also has a claimant (MpParty.claim), the member it goes to whenever their game has it, even from
// another member's hand. The share-out (a join, a leave, a fairer share) and trades set the claims; the story never
// does: a change of the party's characters (mp_party_has) gives each character to its claimant and sets the shares to
// match, so a player whose characters are away watches and gets them back when they return.
//
// The story changes the party on each game a few seconds apart, and a game reports between scenes only, so for a
// moment each game's report contradicts the others'. A member whose game is changing its party (MpMember.settling)
// is taken to have what it holds or claims until it has settled: its holder keeps a character through the change, a
// character the story brings goes straight to its claimant, and none passes through another member's hand meanwhile.
#include <stdio.h>
#include <string.h>

#include "mp.h"

static const char *const names[MP_MODES][MP_CHARS] = {
    {"Noah", "Mio", "Eunie", "Taion", "Lanz", "Sena", "Hero"},
    {"Matthew", "A", "Nikol", "Glimmer", "Shulk", "Rex"},
};

int mp_chars(int mode) { return mode == MP_MODE_FR ? 6 : 7; }
const char *mp_char_name(int mode, int c) { return mode >= 0 && mode < MP_MODES && c >= 0 && c < mp_chars(mode) ? names[mode][c] : "?"; }

// Noah and Mio, Eunie and Taion, Lanz and Sena; Future Redeemed has no interlink.
int mp_partner(int mode, int c) { return mode == MP_MODE_BASE && c >= 0 && c < 6 ? c ^ 1 : -1; }

static int ascii_lower(unsigned char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }

int mp_name_cmp(const char *a, const char *b) {
    for (; *a && *b; a++, b++) {
        int d = ascii_lower((unsigned char)*a) - ascii_lower((unsigned char)*b);
        if (d) return d;
    }
    return ascii_lower((unsigned char)*a) - ascii_lower((unsigned char)*b);
}

int mp_name_eq(const char *a, const char *b) { return mp_name_cmp(a, b) == 0; }

int mp_party_find(const MpParty *p, const char *name) {
    for (int i = 0; i < p->n; i++)
        if (mp_name_eq(p->m[i].name, name)) return i;
    return -1;
}

int mp_party_count(const MpParty *p, int i) {
    int n = 0;
    for (int c = 0; c < mp_chars(p->mode); c++) n += p->owner[c] == i;
    return n;
}

static unsigned mode_mask(int mode) { return (1u << mp_chars(mode)) - 1; }

// The leader holds and claims every character their game has, and claims (chosen) each one they asked for before.
void mp_party_new(MpParty *p, int mode, const MpMember *leader) {
    memset(p, 0, sizeof *p);
    p->mode = mode, p->n = 1, p->m[0] = *leader;
    p->m[0].has &= (uint8_t)mode_mask(mode);
    p->m[0].wants = 0;
    unsigned wants = leader->wants & mode_mask(mode);
    for (int c = 0; c < MP_CHARS; c++) {
        p->owner[c] = c < mp_chars(mode) && p->m[0].has >> c & 1 ? 0 : -1;
        p->claim[c] = p->owner[c] >= 0 || (wants >> c & 1) ? 0 : -1;
    }
    p->chosen = (uint8_t)wants;
    p->m[0].share = (uint8_t)mp_party_count(p, 0);
}

static int has_char(const MpParty *p, int u, int c) { return u >= 0 && u < p->n && (p->m[u].has >> c & 1); }
static int settling(const MpParty *p, int u) { return u >= 0 && u < p->n && p->m[u].settling; }

// A character held by another member than its claimant while the claimant's game has it: the story brought it back
// to the claimant while the holder was in a battle (mp_party_has), and settling gives it back once that ends.
static int claimed_back(const MpParty *p, int c) {
    int u = p->claim[c];
    return u >= 0 && u != p->owner[c] && has_char(p, u, c);
}

// ---- settling. A party has at most 7 characters and 7 members, so every assignment of the characters that may move
// is tried and the cheapest kept. Avoid making a member spectate. Costs: a member off their share 100 a character, a character changing hands 2, an
// Ouroboros pair held by two members 3, a member holding the character they control -8, a character kept from the
// claimant whose game has it again 20 (more than any choice among moves, less than a share: the shares already count
// it as the claimant's). A pair kept costs less than one more move, so a joiner gets a whole pair where one is free;
// undoing a split someone chose by trade takes two moves, so settling leaves it.
enum { COST_SPECTATE = 1000, COST_SHARE = 100, COST_MOVE = 2, COST_SPLIT = 3, COST_CURRENT = -8, COST_CLAIM = 20 };

typedef struct {
    const MpParty *p;
    int8_t own[MP_CHARS], best[MP_CHARS];
    int count[MP_PLAYERS], moving[MP_CHARS], nmoving, capped, best_cost;
} Search;

static int cost(const Search *s) {
    const MpParty *p = s->p;
    int k = 0;
    for (int u = 0; u < p->n; u++) {
        int d = s->count[u] - p->m[u].share;
        k += COST_SHARE * (d < 0 ? -d : d);
        int playable = s->count[u] - (p->mode == MP_MODE_BASE && s->own[6] == u);
        if (!playable && p->m[u].share && (p->m[u].has & 0x3f)) k += COST_SPECTATE;
        if (p->m[u].current >= 0 && p->m[u].current < mp_chars(p->mode) && s->own[p->m[u].current] == u) k += COST_CURRENT;
    }
    for (int c = 0; c < mp_chars(p->mode); c++) {
        int pc = mp_partner(p->mode, c);
        if (p->owner[c] >= 0 && s->own[c] != p->owner[c]) k += COST_MOVE;
        if (pc > c && s->own[c] >= 0 && s->own[pc] >= 0 && s->own[c] != s->own[pc]) k += COST_SPLIT;
        if (claimed_back(p, c) && s->own[c] != p->claim[c]) k += COST_CLAIM;
    }
    return k;
}

static void search(Search *s, int k) {
    if (k == s->nmoving) {
        int c = cost(s);
        if (c < s->best_cost) s->best_cost = c, memcpy(s->best, s->own, sizeof s->own);
        return;
    }
    int ch = s->moving[k];
    for (int u = 0; u < s->p->n; u++) {
        if (!(s->p->m[u].has >> ch & 1) || (s->capped && s->count[u] >= s->p->m[u].share)) continue;
        s->own[ch] = (int8_t)u, s->count[u]++;
        search(s, k + 1);
        s->count[u]--;
    }
}

static int popcount8(unsigned x) { return __builtin_popcount(x & 0xffu); }

static unsigned party_has_mask(const MpParty *p) {
    unsigned mask = 0;
    for (int u = 0; u < p->n; u++) mask |= p->m[u].has;
    return mask & mode_mask(p->mode);
}

static int member_cap(const MpParty *p, int u) { return popcount8(p->m[u].has & mode_mask(p->mode)); }
static int total_chars(const MpParty *p) { return popcount8(party_has_mask(p)); }

// Keeps every member's share within what their save has and sum(share) equal to total_chars(p).
static void balance_shares(MpParty *p) {
    if (!p->n) return;
    int total = total_chars(p), have = 0;
    for (int u = 0; u < p->n; u++) {
        int cap = member_cap(p, u);
        if (p->m[u].share > cap) p->m[u].share = (uint8_t)cap;
        have += p->m[u].share;
    }
    while (have < total) {   // add to fewest who can still hold more; leader wins ties
        int to = -1;
        for (int u = 0; u < p->n; u++)
            if (p->m[u].share < member_cap(p, u) && (to < 0 || p->m[u].share < p->m[to].share)) to = u;
        if (to < 0) break;
        p->m[to].share++, have++;
    }
    while (have > total) {   // take from most; latest joined gives first so leader keeps odd one
        int from = -1;
        for (int u = 0; u < p->n; u++)
            if (p->m[u].share > 0 && (from < 0 || p->m[u].share >= p->m[from].share)) from = u;
        if (from < 0) break;
        p->m[from].share--, have--;
    }
}

// After settling, the claimant of every character in the party is its holder, except where the claimant's game lacks
// the character (the holder only keeps it meanwhile) or the holder's battle keeps it from the claimant for now. So a
// move of the share-out (a join, a leave, a fairer share) carries the claim along, and the story's moves do not.
static void claims_follow(MpParty *p) {
    for (int c = 0; c < mp_chars(p->mode); c++) {
        int o = p->owner[c], u = p->claim[c];
        if (o < 0 || u == o) continue;
        if (u < 0 || u >= p->n || (has_char(p, u, c) && !p->m[o].busy)) {
            p->claim[c] = (int8_t)o;
            p->chosen &= (uint8_t)~(1u << c);   // the share-out's now
        }
    }
}

// Where the claims alone put the characters: every one with its claimant once the claimant's game has it, unless its
// holder is in a battle. Returns 0, changing nothing, when that leaves a share unmet or a character in the party
// unheld: a change of members (or a fairer share) is still to be made, which is the search's work.
static int claims_fit(MpParty *p) {
    int8_t own[MP_CHARS];
    int count[MP_PLAYERS] = {0};
    unsigned mask = party_has_mask(p);
    for (int c = 0; c < MP_CHARS; c++) {
        int o = p->owner[c], back = c < mp_chars(p->mode) && claimed_back(p, c);
        own[c] = (int8_t)(back && !p->m[o].busy ? p->claim[c] : o);
        if (c < mp_chars(p->mode) && (mask >> c & 1) && own[c] < 0) return 0;
        if (own[c] >= 0) count[back ? p->claim[c] : own[c]]++;   // a battle's: counted as the claimant's, as the shares do
    }
    for (int u = 0; u < p->n; u++)
        if (count[u] != p->m[u].share) return 0;
    memcpy(p->owner, own, sizeof own);
    return 1;
}

void mp_party_settle(MpParty *p) {
    if (claims_fit(p)) {   // nothing to share out: no claim moves
        claims_follow(p);
        return;
    }
    Search s = {.p = p, .best_cost = 1 << 30};
    memset(s.own, -1, sizeof s.own);
    memset(s.best, -1, sizeof s.best);
    unsigned mask = party_has_mask(p);
    int off = 0;
    for (int c = 0; c < mp_chars(p->mode); c++) {
        int o = p->owner[c], someone = (int)(mask >> c & 1), back = claimed_back(p, c);
        s.own[c] = (int8_t)o;
        // Stays: in a battle (one its claimant's game has again counts as the claimant's already, so nothing else
        // moves to make up for it), or in hand unless its claimant's game has it again.
        if (o >= 0 && p->m[o].busy) s.count[back ? p->claim[c] : o]++;
        else if (o >= 0 && c == p->m[o].current && !back) s.count[o]++;
        else if (o >= 0 || someone) s.moving[s.nmoving++] = c, off |= o < 0 || back;
    }
    for (int u = 0; u < p->n; u++) off |= mp_party_count(p, u) != p->m[u].share;
    if (off) {   // else every share met and every character held: nothing moves
        for (s.capped = 1; s.capped >= 0 && s.best_cost == 1 << 30; s.capped--) search(&s, 0);   // over a share only
        if (s.best_cost < 1 << 30) memcpy(p->owner, s.best, sizeof p->owner);                     // when nothing else fits
    }
    claims_follow(p);
}

// A joiner who asked for characters before joining (MpMember.wants) claims each one no other member chose (by a trade,
// a gift or a want of theirs) and takes, instead of a fair share, each of those in the party that their game has: its
// holder's share passes to them, and settling hands it over as one move (claims_fit). The ones away stay claimed for
// when the story brings them. So a party the tests form from XC3_MP_TRADE wants is dealt as wanted at once, without a
// share-out that the wants' trades undo a moment later.
int mp_party_join(MpParty *p, const MpMember *m) {
    if (p->n == MP_PLAYERS) return -1;
    int j = p->n++;
    p->m[j] = *m;
    p->m[j].has &= (uint8_t)mode_mask(p->mode);
    p->m[j].share = 0;
    p->m[j].wants = 0;
    unsigned wants = m->wants & mode_mask(p->mode);
    for (int c = 0; c < mp_chars(p->mode); c++) {
        int u = p->claim[c];
        if (!(wants >> c & 1) || ((p->chosen >> c & 1) && u >= 0 && u < j)) continue;   // another member chose it
        p->claim[c] = (int8_t)j;
        p->chosen |= (uint8_t)(1u << c);
    }
    for (int c = 0; c < mp_chars(p->mode); c++)
        if (p->owner[c] < 0 && p->m[j].has >> c & 1) p->m[j].share++;   // a character only the joiner has
    if (wants) {
        for (int c = 0; c < mp_chars(p->mode); c++) {
            int o = p->owner[c];
            if (p->claim[c] == j && o >= 0 && o < j && has_char(p, j, c) && p->m[o].share) p->m[o].share--, p->m[j].share++;
        }
    } else {
        int total = total_chars(p), cap_j = member_cap(p, j);
        int target = total / p->n;
        if (target > cap_j) target = cap_j;
        while (p->m[j].share < target) {   // a fair share: the members holding most give one each in turn
            int d = 0;
            for (int i = 1; i < j; i++)
                if (p->m[i].share >= p->m[d].share) d = i;   // the latest joined first, so the leader keeps any odd one
            if (!p->m[d].share) break;
            p->m[d].share--, p->m[j].share++;
        }
    }
    balance_shares(p);
    mp_party_settle(p);
    return j;
}

void mp_party_leave(MpParty *p, int i) {
    if (i < 0 || i >= p->n) return;
    for (int c = 0; c < mp_chars(p->mode); c++) {
        if (p->owner[c] == i) p->owner[c] = -1;   // settling hands them out, and their claims with them
        else if (p->owner[c] > i) p->owner[c]--;
        if (p->claim[c] == i) p->claim[c] = -1, p->chosen &= (uint8_t)~(1u << c);   // claimed again when it is back
        else if (p->claim[c] > i) p->claim[c]--;
    }
    memmove(p->m + i, p->m + i + 1, (size_t)(p->n - i - 1) * sizeof *p->m);
    p->n--;
    balance_shares(p);
    mp_party_settle(p);
}

// The member who claims character c when it is new to the party: the claimant of its Ouroboros partner, so that a
// pair stays with one player, else the member who claims the fewest of the characters in the party (`present`), the
// leader first. Who claims it does not depend on which member's game reports it first.
static int first_claimant(const MpParty *p, int c, unsigned present) {
    int pc = mp_partner(p->mode, c);
    if (pc >= 0 && p->claim[pc] >= 0 && p->claim[pc] < p->n) return p->claim[pc];
    int best = -1, fewest = 0;
    for (int u = 0; u < p->n; u++) {
        int k = 0;
        for (int d = 0; d < mp_chars(p->mode); d++) k += d != c && (present >> d & 1) && p->claim[d] == u;
        if (best < 0 || k < fewest) best = u, fewest = k;
    }
    return best;
}

// A member to hold character c meanwhile, among those whose games have it (`steady`: and have settled): the holder of
// its partner, else the member holding fewest (`held`), the leader first. -1 when there is none.
static int meanwhile(const MpParty *p, int c, const int *held, int steady) {
    int pc = mp_partner(p->mode, c), op = pc >= 0 ? p->owner[pc] : -1;
    if (has_char(p, op, c) && (!steady || !settling(p, op))) return op;
    int to = -1;
    for (int u = 0; u < p->n; u++)
        if (has_char(p, u, c) && (!steady || !settling(p, u)) && (to < 0 || held[u] < held[to])) to = u;
    return to;
}

// Where the characters go after members' games gained or lost some (mp_party_has, mp_party_settling). Each character
// in the party goes to its claimant whenever the claimant's game has it, also from another member's hand, and only
// after the holder's battle when they are in one. A character new to the party gets its claimant first
// (first_claimant), so where it goes does not depend on which game reports it first. One whose claimant's game lacks
// it stays with its holder while the holder's game has it or is changing its party (held through a scene: the other
// games' reports follow). One new to the party whose claimant's game is changing its party goes to the claimant at
// once: their report is still to come, and passing it through another member's hand for those seconds would hand
// control and the character's fade over twice. Any other goes to a member whose game has it, holding it meanwhile
// without claiming it (meanwhile): first among the games that have settled; while every game that has it is still
// changing its party, its holder keeps it. One that no member's game has goes to nobody and stays claimed. The shares
// become what each member holds (one a battle keeps from its claimant counted as the claimant's), so settling moves
// nothing else: a story change never moves a claim.
static void place(MpParty *p) {
    int n = mp_chars(p->mode);
    unsigned present = party_has_mask(p);
    for (int c = 0; c < n; c++)   // in index order, so a pair's first character is claimed before its partner
        if ((present >> c & 1) && (p->claim[c] < 0 || p->claim[c] >= p->n)) {
            p->claim[c] = (int8_t)first_claimant(p, c, present);
            p->chosen &= (uint8_t)~(1u << c);
        }
    int8_t was[MP_CHARS];
    memcpy(was, p->owner, sizeof was);
    int held[MP_PLAYERS] = {0}, placing = 0;
    for (int c = 0; c < n; c++) {
        int o = p->owner[c], u = p->claim[c], kept = o >= 0 && o < p->n;
        if (!(present >> c & 1)) p->owner[c] = -1;
        else if (kept && p->m[o].busy && has_char(p, o, c)) {}   // a battle keeps it for now
        else if (has_char(p, u, c)) p->owner[c] = (int8_t)u;
        else if (kept && (has_char(p, o, c) || p->m[o].settling)) {}   // held, or held through its holder's change
        else if (!kept && settling(p, u)) p->owner[c] = (int8_t)u;      // new: its claimant's report is still to come
        else p->owner[c] = -2, placing = 1;                              // placed below
        if (p->owner[c] >= 0) held[p->owner[c]]++;
    }
    for (int c = 0; placing && c < n; c++) {
        if (p->owner[c] != -2) continue;
        int to = meanwhile(p, c, held, 1);
        if (to < 0) to = was[c] >= 0 && was[c] < p->n ? was[c] : meanwhile(p, c, held, 0);
        p->owner[c] = (int8_t)to;   // some member's game has it: it is in the party
        held[to]++;
    }
    for (int u = 0; u < p->n; u++) p->m[u].share = 0;
    for (int c = 0; c < n; c++)
        if (p->owner[c] >= 0) p->m[claimed_back(p, c) ? p->claim[c] : p->owner[c]].share++;
}

// The story adds characters to member i's game or takes them away; the other members' games follow within moments,
// one report at a time (place). The one change of claims is a member whose save lacked characters the others have and
// has more now: they take a fairer share as on joining, and the claims follow that move.
void mp_party_has(MpParty *p, int i, unsigned has) {
    if (i < 0 || i >= p->n) return;
    int old_cap = member_cap(p, i);
    p->m[i].has = (uint8_t)(has & mode_mask(p->mode));
    place(p);
    int total = total_chars(p), fair = total / p->n, new_cap = member_cap(p, i);
    if (old_cap < fair && new_cap > old_cap) {
        int target = new_cap < fair ? new_cap : fair;
        while (p->m[i].share < target) {
            int d = -1;
            for (int u = 0; u < p->n; u++)
                if (u != i && (d < 0 || p->m[u].share >= p->m[d].share)) d = u;
            if (d < 0 || p->m[d].share <= p->m[i].share) break;
            p->m[d].share--, p->m[i].share++;
        }
    }
    mp_party_settle(p);
}

void mp_party_settling(MpParty *p, int i, int on) {
    if (i < 0 || i >= p->n || p->m[i].settling == (on != 0)) return;
    p->m[i].settling = (uint8_t)(on != 0);
    MpParty t = *p;
    place(&t);
    // Nothing moves (the usual case): the shares stay as the share-out left them, also one a battle still holds back.
    if (!memcmp(t.owner, p->owner, sizeof t.owner)) return;
    *p = t;
    mp_party_settle(p);
}

int mp_party_trade(MpParty *p, int a, int ca, int b, int cb) {
    int n = mp_chars(p->mode);
    if (a < 0 || b < 0 || a >= p->n || b >= p->n || a == b || p->m[a].busy || p->m[b].busy) return 0;
    if (ca < 0 || ca >= n || p->owner[ca] != a || !(p->m[b].has >> ca & 1)) return 0;
    if (cb < -1 || cb >= n || (cb >= 0 && (p->owner[cb] != b || !(p->m[a].has >> cb & 1)))) return 0;
    p->owner[ca] = p->claim[ca] = (int8_t)b;   // the claims go along: what the story takes away comes back to them
    p->chosen |= (uint8_t)(1u << ca);
    if (cb >= 0) p->owner[cb] = p->claim[cb] = (int8_t)a, p->chosen |= (uint8_t)(1u << cb);
    else if (p->m[a].share > 0) p->m[a].share--, p->m[b].share++;   // a gift: shares follow so settling does not undo it
    else if (p->m[b].share < mp_party_count(p, b)) {   // a held ca over share (capped=0): give b a share if needed
        for (int u = 0; u < p->n; u++)
            if (u != b && p->m[u].share > mp_party_count(p, u)) { p->m[u].share--, p->m[b].share++; break; }
    }
    return 1;
}

int mp_party_reserve(MpParty *p, int i, int c) {
    if (i < 0 || i >= p->n || c < 0 || c >= mp_chars(p->mode) || p->owner[c] >= 0 || (party_has_mask(p) >> c & 1)) return 0;
    if (p->claim[c] >= 0 && p->claim[c] < p->n && p->claim[c] != i) return 0;
    p->claim[c] = (int8_t)i;
    p->chosen |= (uint8_t)(1u << c);
    return 1;
}

static const char *holder_of(const MpParty *p, int c) {
    int o = p->owner[c];
    return o >= 0 && o < p->n ? p->m[o].name : "";
}

static const char *claimant_of(const MpParty *p, int c) {
    int u = p->claim[c];
    return u >= 0 && u < p->n ? p->m[u].name : "";
}

int mp_party_change(const MpParty *before, const MpParty *after, int c, char *out, size_t cap) {
    if (c < 0 || c >= mp_chars(after->mode)) return 0;
    const char *was = holder_of(before, c), *now = holder_of(after, c), *claimed = claimant_of(before, c), *claims = claimant_of(after, c);
    int moved = !mp_name_eq(was, now), reclaimed = !mp_name_eq(claimed, claims);
    unsigned in_before = party_has_mask(before) >> c & 1, in_after = party_has_mask(after) >> c & 1;
    int u = after->claim[c], pc = mp_partner(after->mode, c), o = after->owner[c];
    // Held through a change: the holder's game left the character out just now and the holder keeps it (place). Said
    // once, when their game leaves it out, so a character that comes back moments later costs one line, not two moves.
    int through = !moved && !reclaimed && *now && in_after && !has_char(after, o, c) && has_char(before, mp_party_find(before, now), c);
    if (!moved && !reclaimed && !through) return 0;
    const char *late = "; theirs at once: their game is changing its party and reports it in a moment";
    char why[192];
    if (through)
        snprintf(why, sizeof why, "%s's game left it out while changing its party (a scene, a map load or a story step): "
                 "held through the change, as the other games follow", now);
    else if (!in_after && reclaimed && *claims)
        snprintf(why, sizeof why, "%s claims it while no member's game has it: theirs when the story brings it back", claims);
    else if (!in_after && reclaimed)
        snprintf(why, sizeof why, "%s, who claimed it, left the party: it is claimed again when the story brings it back", claimed);
    else if (!in_after)
        snprintf(why, sizeof why, "no member's game has it in its party now%s%s", *claims ? "; it stays claimed by " : "", claims);
    else if (!in_before && reclaimed)
        snprintf(why, sizeof why, "new to the party: %s claims it, as %s%s%s", claims,
                 pc >= 0 && mp_name_eq(claimant_of(after, pc), claims) ? "they claim its partner " : "the member who claims the fewest characters",
                 pc >= 0 && mp_name_eq(claimant_of(after, pc), claims) ? mp_char_name(after->mode, pc) : "",
                 !mp_name_eq(now, claims) ? "; held meanwhile, until their game has it too" : has_char(after, u, c) ? "" : late);
    else if (*claims && mp_name_eq(now, claims) && !has_char(after, u, c))
        snprintf(why, sizeof why, "%s claims it%s", claims, late);
    else if (*claims && !has_char(after, u, c))
        snprintf(why, sizeof why, "%s claims it but their game does not have it now: held meanwhile", claims);
    else if (*claims && !reclaimed && mp_name_eq(now, claims))
        snprintf(why, sizeof why, "back with %s, who claims it", claims);
    else if (*claims && !mp_name_eq(now, claims))
        snprintf(why, sizeof why, "%s claims it and has it again: theirs when %s's battle ends", claims, now);
    else
        snprintf(why, sizeof why, "%s: %s claims it from now on", (after->chosen >> c & 1) ? "a trade, a gift or a want" : "the share-out", claims);
    if (moved)
        snprintf(out, cap, "%s goes from %s to %s: %s", mp_char_name(after->mode, c), *was ? was : "nobody", *now ? now : "nobody", why);
    else
        snprintf(out, cap, "%s stays with %s: %s", mp_char_name(after->mode, c), *now ? now : "nobody", why);
    return 1;
}

// ---- whether a member's game is changing its party (mp.h, MpSettle). The first state report sets the party it
// starts from: the hello's is the game's guess before it read its party, and no change of it.

void mp_settle_has(MpSettle *s, unsigned has, uint64_t now_ns) {
    if ((s->told & 1) && s->has != (uint8_t)has) s->changed_ns = now_ns | 1;
    s->has = (uint8_t)has, s->told |= 1;
}

void mp_settle_pose(MpSettle *s, uint32_t map, uint16_t story, uint32_t event, uint64_t now_ns) {
    if (map) {   // a pose without a map (a load) has no story point
        if ((s->told & 2) && s->story != story) s->changed_ns = now_ns | 1;
        s->story = story, s->told |= 2;
    }
    uint32_t scene = !map ? MP_SETTLE_LOADING : event;
    if (scene == s->scene) return;
    if (s->scene) s->changed_ns = now_ns | 1;   // one ended: its game reports what it changed in a moment
    s->scene = scene;
    s->scene_ns = scene ? now_ns | 1 : 0;
}

int mp_settling(const MpSettle *s, uint64_t now_ns) {
    if (s->scene && now_ns < s->scene_ns + MP_SETTLE_SCENE_MS * 1000000ull) return 1;
    return s->changed_ns && now_ns < s->changed_ns + MP_SETTLE_MS * 1000000ull;
}

int mp_party_pick(const MpParty *p, int i, unsigned avoid) {
    if (i < 0 || i >= p->n) return -1;
    int n = mp_chars(p->mode), cur = p->m[i].current, pc = mp_partner(p->mode, cur);
    if (p->mode == MP_MODE_BASE) avoid |= 1u << 6;   // the Hero always uses native AI
    if (cur >= 0 && cur < n && p->owner[cur] == i && !(avoid >> cur & 1)) return cur;
    if (pc >= 0 && pc < n && p->owner[pc] == i && !(avoid >> pc & 1)) return pc;
    for (int c = 0; c < n; c++)
        if (p->owner[c] == i && !(avoid >> c & 1)) return c;
    return -1;
}

unsigned mp_lesson_waits(const MpParty *p, int mine) {
    if (mine < 0 || mine >= p->n) return 0;
    unsigned others = 0;
    for (int u = 0; u < p->n; u++)
        if (u != mine && mp_party_pick(p, u, 0) >= 0) others |= 1u << u;
    return others ? others : mp_party_pick(p, mine, 0) >= 0 ? 1u << mine : 0;
}

int mp_menu_lesson_net(const MpParty *p, int mine, int slot) {
    if (mine < 0 || mine >= p->n || p->n < 2 || slot < 0 || slot >= mp_chars(p->mode)) return 0;
    return p->owner[slot] >= 0 && p->owner[slot] != mine;
}

unsigned mp_party_standing(const MpParty *p, int holder, const MpPose *pose) {
    unsigned up = 0;
    if (holder < 0 || holder >= p->n) return 0;
    for (int j = 0; j < pose->mates_n; j++) {
        const MpMate *m = &pose->mates[j];
        if (m->slot < 0 || m->slot >= mp_chars(p->mode) || p->owner[m->slot] != holder) continue;
        if (p->mode == MP_MODE_BASE && m->slot == 6) continue;
        if (m->hp) up |= 1u << m->slot;
    }
    return up;
}

unsigned mp_party_counted(const MpParty *p, int holder) {
    unsigned held = 0;
    if (holder < 0 || holder >= p->n) return 0;
    for (int s = 0; s < mp_chars(p->mode); s++) {
        if (p->owner[s] != holder || (p->mode == MP_MODE_BASE && s == 6)) continue;
        held |= 1u << s;
    }
    return held;
}

int mp_field_heal(int target_remote, int source_mine, int source_remote) {
    if (target_remote) return source_mine ? MP_FIELD_SEND : MP_FIELD_DROP;
    return source_remote ? MP_FIELD_DROP : MP_FIELD_KEEP;
}

// ---- an event a member plays in the field (mp.h, MpFieldEvent)

int mp_field_event(const MpFieldEvent *e) {
    if (e->kind == MP_EV_TALK) return MP_EV_OWN;
    if (e->kind == MP_EV_UNNAMED) return MP_EV_LATER;   // a quest-list id names a talk or a scene: wait for the name
    if (!e->same_point) return MP_EV_STAY_POINT;
    if ((e->kind == MP_EV_QUEST_STEP || e->kind == MP_EV_GIMMICK) && !e->ahead) return MP_EV_STAY_DONE;
    return MP_EV_JOIN;
}

int mp_gimmick_due(const float spot[3], const float leader[3], int joined, float at[3], uint64_t *since_ns, uint64_t now_ns) {
    float dx = leader[0] - spot[0], dz = leader[2] - spot[2], dy = leader[1] - spot[1];
    if (dx * dx + dz * dz > MP_GIMMICK_REACH_M * MP_GIMMICK_REACH_M || dy > MP_GIMMICK_RISE_M || dy < -MP_GIMMICK_RISE_M) {
        *since_ns = 0;
        return 0;
    }
    // A leader walking past is not standing at the spot: the count starts again wherever they stop.
    float mx = leader[0] - at[0], mz = leader[2] - at[2];
    if (*since_ns && mx * mx + mz * mz > MP_GIMMICK_STILL_M * MP_GIMMICK_STILL_M) *since_ns = 0;
    if (!*since_ns) {
        *since_ns = now_ns ? now_ns : 1;
        memcpy(at, leader, 3 * sizeof *at);
    }
    uint64_t wait = (joined ? MP_GIMMICK_JOINED_MS : MP_GIMMICK_DWELL_MS) * 1000000ull;
    return now_ns >= *since_ns && now_ns - *since_ns >= wait;
}

int mp_access_gate(int held, int free, int pressed, uint64_t *since_ns, uint64_t now_ns) {
    if (!held || !free) {
        // A request held through a battle or an event that plays is the game's normal wait: the count starts again.
        *since_ns = 0;
        return held ? MP_ACCESS_HELD : MP_ACCESS_OPEN;
    }
    if (!*since_ns) *since_ns = now_ns ? now_ns : 1;
    int stale = now_ns >= *since_ns && now_ns - *since_ns >= MP_ACCESS_STALE_MS * 1000000ull;
    return stale && pressed ? MP_ACCESS_RELEASE : MP_ACCESS_HELD;
}

// ---- who shows a party character that another member plays (mp.h, MpShow)

int mp_show_near(int was_near, float dist2) {
    float limit = was_near ? MP_SHOW_LEAVE_M : MP_SHOW_ENTER_M;
    return dist2 <= limit * limit;
}

int mp_show_step(MpShow *s, int wanted, float gap, uint64_t now_ns) {
    const uint64_t fade = MP_SHOW_FADE_MS * 1000000ull, dwell = MP_SHOW_DWELL_MS * 1000000ull;
    uint64_t age = now_ns > s->since_ns ? now_ns - s->since_ns : 0, since = now_ns;
    int next = s->state;
    switch (s->state) {
    case MP_SHOW_AI:
        // A short gap is blended, which shows nothing, so it never waits. A fade does: without the wait a member
        // whose pose comes and goes would make the character blink.
        if (wanted && gap <= MP_SHOW_BLEND_M) next = MP_SHOW_PEER;
        else if (wanted && (!s->released_ns || now_ns - s->released_ns >= dwell)) next = MP_SHOW_AI_OUT;
        break;
    case MP_SHOW_AI_OUT:
        if (age >= fade) next = wanted ? MP_SHOW_PEER_IN : MP_SHOW_AI_IN;
        break;
    case MP_SHOW_PEER_IN:
        if (!wanted) next = MP_SHOW_PEER_OUT, since = now_ns - (fade - (age < fade ? age : fade));   // from the opacity it has
        else if (age >= fade) next = MP_SHOW_PEER;
        break;
    case MP_SHOW_PEER:
        if (!wanted) next = gap <= MP_SHOW_WALK_M ? MP_SHOW_AI : MP_SHOW_PEER_OUT;
        break;
    case MP_SHOW_PEER_OUT:
        if (age >= fade) next = wanted ? MP_SHOW_PEER_IN : MP_SHOW_AI_IN;
        break;
    case MP_SHOW_AI_IN:
        if (age >= fade) next = MP_SHOW_AI;
        break;
    default:
        next = MP_SHOW_AI;
    }
    if (next == s->state) return next;
    if ((next == MP_SHOW_AI && s->state == MP_SHOW_PEER) || next == MP_SHOW_AI_IN) s->released_ns = now_ns | 1;
    s->state = (uint8_t)next;
    s->since_ns = since;
    return next;
}

float mp_show_alpha(const MpShow *s, uint64_t now_ns) {
    float t = now_ns > s->since_ns ? (float)(now_ns - s->since_ns) / (MP_SHOW_FADE_MS * 1e6f) : 0.0f;
    if (t > 1.0f) t = 1.0f;
    if (s->state == MP_SHOW_AI_OUT || s->state == MP_SHOW_PEER_OUT) return 1.0f - t;
    if (s->state == MP_SHOW_PEER_IN || s->state == MP_SHOW_AI_IN) return t;
    return 1.0f;
}

int mp_show_ai_only(int mode, int slot, int watching) { return watching || (mode == MP_MODE_BASE && slot == 6); }

int mp_pose_watches(const MpPose *pose, int slot) {
    if (pose->watching) return 1;
    if (!pose->mates_n || slot < 0) return 0;   // no report (outside a party, or in a scene): only their word counts
    for (int j = 0; j < pose->mates_n; j++)
        if (pose->mates[j].slot == slot) return 0;
    return 1;
}

int mp_show_waits(int scene, uint64_t waited_ms) { return !scene || waited_ms < MP_SHOW_SCENE_MS; }

int mp_mate_health_given(uint32_t my_map, const MpPose *pose) { return pose->map == my_map && !pose->event[0]; }

// ---- why a party member's character is drawn translucent (mp.h)

float mp_fade_alpha(const float ch[MP_FADE_CHANNELS], uint32_t flags) {
    float alpha = ch[0];
    for (int i = 1; i < MP_FADE_CHANNELS; i++)
        if (i != 1 || (flags & 4)) alpha *= ch[i];
    return alpha;
}

int mp_fade_why(const float ch[MP_FADE_CHANNELS], uint32_t flags, uint8_t animating, float model, int handover, int *channel) {
    const float solid = 0.995f, hidden = 0.005f;
    float alpha = mp_fade_alpha(ch, flags), drawn = model >= 0.0f ? model : alpha;
    *channel = -1;
    if (drawn >= solid) return MP_FADE_SOLID;
    if (handover) return *channel = MP_FADE_OURS, MP_FADE_HANDOVER;
    if (ch[MP_FADE_OURS] < solid) return *channel = MP_FADE_OURS, MP_FADE_LEFT;
    for (int i = 0; i < MP_FADE_CHANNELS; i++)
        if (animating >> i & 1) return *channel = i, MP_FADE_GAME_ANIM;
    if (alpha >= solid) return MP_FADE_LATCHED;
    for (int i = 0; i < MP_FADE_CHANNELS; i++)
        if ((i != 1 || (flags & 4)) && ch[i] <= hidden) return *channel = i, MP_FADE_GAME_HIDES;
    for (int i = 0; i < MP_FADE_CHANNELS; i++)
        if ((i != 1 || (flags & 4)) && ch[i] < solid) return *channel = i, MP_FADE_GAME_HELD;
    return MP_FADE_GAME_HELD;
}

const char *mp_fade_why_text(int why) {
    switch (why) {
    case MP_FADE_SOLID: return "opaque";
    case MP_FADE_HANDOVER: return "its hand-over fade";
    case MP_FADE_LEFT: return "a hand-over fade of ours was left on it outside a hand-over";
    case MP_FADE_LATCHED: return "its model kept an opacity the game was not told had changed";
    case MP_FADE_GAME_ANIM: return "the game fades it now";
    case MP_FADE_GAME_HIDES: return "the game hides it";
    case MP_FADE_GAME_HELD: return "the game holds it part-faded with no fade running";
    }
    return "?";
}

int mp_log_due(uint64_t *last_ns, uint64_t now_ns, uint64_t period_ms) {
    if (*last_ns && now_ns >= *last_ns && now_ns - *last_ns < period_ms * 1000000ull) return 0;
    *last_ns = now_ns ? now_ns : 1;
    return 1;
}

// ---- who counts as a member of this party, held over a short gap of the roster (mp.h)

void mp_member_hold_see(MpMemberHold *h, const MpParty *party, const char *me, uint64_t now_ns) {
    if (!me || !*me || mp_party_find(party, me) < 0) return;   // a roster without this player is no party of theirs
    for (int i = 0; i < party->n; i++) {
        int at = -1, oldest = 0;
        for (int k = 0; k < MP_PLAYERS && at < 0; k++)
            if (h->name[k][0] && mp_name_eq(h->name[k], party->m[i].name)) at = k;
        for (int k = 1; k < MP_PLAYERS && at < 0; k++)
            if (h->seen_ns[k] < h->seen_ns[oldest]) oldest = k;
        if (at < 0) {
            at = oldest;
            strncpy(h->name[at], party->m[i].name, MP_NAME - 1);
            h->name[at][MP_NAME - 1] = 0;
        }
        h->seen_ns[at] = now_ns ? now_ns : 1;
    }
}

int mp_member_held(const MpMemberHold *h, const MpParty *party, const char *name, uint64_t now_ns) {
    if (mp_party_find(party, name) >= 0) return 1;
    for (int k = 0; k < MP_PLAYERS; k++)
        if (h->seen_ns[k] && mp_name_eq(h->name[k], name))
            return now_ns >= h->seen_ns[k] && now_ns - h->seen_ns[k] < MP_MEMBER_HOLD_MS * 1000000ull ? 2 : 0;
    return 0;
}

const char *mp_claim(MpClaims *claims, uint32_t body, const char *who) {
    if (!body) return NULL;
    for (int i = 0; i < claims->n; i++)
        if (claims->body[i] == body) return mp_name_eq(claims->who[i], who) ? NULL : claims->who[i];
    if (claims->n == MP_CLAIMS) return NULL;
    claims->body[claims->n] = body;
    strncpy(claims->who[claims->n], who, MP_NAME - 1);
    claims->who[claims->n++][MP_NAME - 1] = 0;
    return NULL;
}

// ---- which of a spawn point's enemies an enemy is (mp.h)

static int foe_group(const MpFoeKey *a, const MpFoeKey *b) {   // same type, homes MP_FOE_HOME_M apart at most (mp_apart)
    float d = 0.0f;
    for (int k = 0; k < 3; k++) d += a->home[k] > b->home[k] ? a->home[k] - b->home[k] : b->home[k] - a->home[k];
    return a->type == b->type && d < MP_FOE_HOME_M;
}

void mp_foe_ordinals(const MpFoeKey *foes, const int *kept, int n, uint8_t *out) {
    uint8_t given[256] = {0};   // the caller's lists hold at most ENEMY_MAX (128) enemies
    if (n > 256) n = 256;
    // First the enemies that keep their ordinal. Two that claim one ordinal in one group (the game reused a handle)
    // cannot both keep it: the first in the list does, the second is numbered as a new one.
    for (int i = 0; i < n; i++) {
        if (kept[i] < 0 || kept[i] > 255) continue;
        int taken = 0;
        for (int j = 0; j < i && !taken; j++) taken = given[j] && out[j] == kept[i] && foe_group(&foes[i], &foes[j]);
        if (taken) continue;
        out[i] = (uint8_t)kept[i];
        given[i] = 1;
    }
    for (int i = 0; i < n; i++) {
        if (given[i]) continue;
        uint8_t nth = 0;
        for (int again = 1; again && nth < 255;) {
            again = 0;
            for (int j = 0; j < n; j++)
                if (j != i && given[j] && out[j] == nth && foe_group(&foes[i], &foes[j])) {
                    nth++;
                    again = 1;
                    break;
                }
        }
        out[i] = nth;
        given[i] = 1;
    }
}

// ---- which game runs an enemy (mp.h)

int mp_foe_runner_cmp(const char *a, int a_plays, const char *b, int b_plays) {
    if (!a_plays != !b_plays) return a_plays ? -1 : 1;
    return mp_name_cmp(a, b);
}

int mp_foe_runs_here(const char *me, int me_plays, int ran, const char *runner, int runner_plays) {
    if (!runner) return 1;
    if (mp_foe_runner_cmp(me, me_plays, runner, runner_plays) >= 0) return 0;
    // Ranked first: keep running an enemy this game ran, take one over from a watcher's game, and follow the game that
    // had it first otherwise (its HP holds what everyone dealt so far).
    return ran || (me_plays && !runner_plays);
}

// ---- the party's quest pace (mp.h)

int mp_quest_pace(const uint16_t *chain, int n, int looped, int ready_here, const MpQuestSeat *seats, int seats_n) {
    if (looped || n <= 0) return -1;
    int best = -1, best_rank = 0;
    for (int i = 0; i < seats_n; i++) {
        if (!seats[i].counts || !seats[i].purpose) continue;
        int d = 0;
        while (d < n && chain[d] != seats[i].purpose) d++;
        if (d == n || (d == 0 && (!seats[i].ready || ready_here))) continue;
        int rank = 2 * d + (seats[i].ready != 0);   // > 0 here: a step on, or this purpose's tasks done
        if (rank > best_rank) best = i, best_rank = rank;
    }
    return best;
}

static int quest_bit(const uint8_t *bits, uint32_t q) { return bits[q / 8] >> (q % 8) & 1; }

void mp_quest_moves_reset(MpQuestMoves *m, const char *name) {
    memset(m, 0, sizeof *m);
    if (name) strncpy(m->name, name, MP_NAME - 1);
}

void mp_quest_moves_see(MpQuestMoves *m, const MpQuests *q) {
    if (!m->known) {
        for (uint32_t k = 1; k <= q->n && k <= MP_QUESTS_MAX; k++)
            if (mp_quest_done(q, k)) m->brought[k / 8] |= (uint8_t)(1u << (k % 8)), m->first[k] = 0;
        for (int a = 0; a < q->active_n && a < MP_QUESTS_ACTIVE; a++) {
            uint32_t k = q->active[a].quest;
            if (!k || k > MP_QUESTS_MAX) continue;
            m->brought[k / 8] |= (uint8_t)(1u << (k % 8));
            m->first[k] = q->active[a].purpose;
            if (q->active[a].ready) m->first_ready[k / 8] |= (uint8_t)(1u << (k % 8));
        }
        m->known = 1;
        return;
    }
    for (int a = 0; a < q->active_n && a < MP_QUESTS_ACTIVE; a++) {
        uint32_t k = q->active[a].quest;
        if (!k || k > MP_QUESTS_MAX || !quest_bit(m->brought, k)) continue;
        if (m->first[k] != q->active[a].purpose || quest_bit(m->first_ready, k) != !!q->active[a].ready)
            m->brought[k / 8] &= (uint8_t)~(1u << (k % 8));
    }
    for (uint32_t k = 1; k <= q->n && k <= MP_QUESTS_MAX; k++)
        if (quest_bit(m->brought, k) && m->first[k] && mp_quest_done(q, k)) m->brought[k / 8] &= (uint8_t)~(1u << (k % 8));
    // A quest out of both lists (past the MP_QUESTS_ACTIVE kept on the wire) is read as unchanged.
}

int mp_quest_moved(const MpQuestMoves *m, uint32_t quest) {
    return m->known && quest && quest <= MP_QUESTS_MAX && !quest_bit(m->brought, quest);
}

// ---- the scene of a quest's talk task (mp.h)

int mp_talk_owned(const MpTalkCond *cond, uint32_t purpose) {
    // FLD_ConditionList type 3 is a quest condition; the game's quest states are 0 not begun, 1 active, 2 and 3 done.
    return cond->type == 3 && !cond->is_quest && purpose && cond->flag == purpose && cond->min <= 1 && cond->max >= 1;
}

int mp_talk_scene_due(int has_scene, int seen, int events_free) {
    if (!has_scene || seen) return MP_TALK_NONE;
    return events_free ? MP_TALK_ASK : MP_TALK_WAIT;
}

void mp_talk_seen_note(MpTalkSeen *s, uint32_t purpose) {
    if (!purpose || purpose > 0xffff || mp_talk_seen(s, purpose)) return;
    s->purpose[s->next++ % MP_TALK_SEEN] = (uint16_t)purpose;
}

int mp_talk_seen(const MpTalkSeen *s, uint32_t purpose) {
    for (int k = 0; purpose && k < MP_TALK_SEEN; k++)
        if (s->purpose[k] == purpose) return 1;
    return 0;
}

// ---- character builds while a party forms (mp.h)

int mp_build_gate(MpBuildGate *gate, const MpParty *p, int me, int slot, uint64_t now_ns) {
    if (slot < 0 || slot >= MP_CHARS) return 0;
    int holder = me >= 0 && me < p->n && slot < mp_chars(p->mode) ? p->owner[slot] : -1;
    const char *name = holder >= 0 && holder < p->n && holder != me ? p->m[holder].name : "";
    if (!mp_name_eq(gate->holder[slot], name)) {
        strncpy(gate->holder[slot], name, MP_NAME - 1);
        gate->holder[slot][MP_NAME - 1] = 0;
        gate->since_ns[slot] = now_ns;
    }
    return *name && now_ns > gate->since_ns[slot] && now_ns - gate->since_ns[slot] >= MP_BUILD_SETTLE_MS * 1000000ull;
}

int mp_watch_settled(uint64_t *since_ns, int none, uint64_t now_ns) {
    if (!none) {
        *since_ns = 0;
        return 0;
    }
    if (!*since_ns) *since_ns = now_ns | 1;
    return now_ns > *since_ns && now_ns - *since_ns >= MP_BUILD_SETTLE_MS * 1000000ull;
}

int mp_hero_lock_holds(int asked, int party_hero, int holders_hero) {
    return !(asked > 6 && asked == party_hero && (!holders_hero || holders_hero == asked));
}

int mp_build_arts(const uint8_t *rec, uint16_t arts[MP_BUILD_ARTS]) {
    int cls = rec[8], n = 0;
    if (cls < 1 || cls > 64) return 0;
    const uint8_t *entry = rec + (size_t)(cls - 1) * 0xc0;
    for (int k = 0; k < MP_BUILD_ARTS; k++) {
        uint16_t id;
        memcpy(&id, entry + (k ? 0x2c + 4 * (k - 1) : 0x28), sizeof id);
        if (id && id != 0xffff) arts[n++] = id;
    }
    return n;
}

int mp_build_look_byte(const uint8_t *a, const uint8_t *b) {
    for (int o = MP_BUILD_LOOK; o < MP_BUILD_LOOK + MP_BUILD_LOOK_BYTES; o++)
        if (o != MP_BUILD_DIRT && a[o] != b[o]) return o;
    return -1;
}

int mp_build_look_differs(const uint8_t *a, const uint8_t *b) {
    return a[8] != b[8] || mp_build_look_byte(a, b) >= 0;
}

unsigned mp_build_edits(const uint8_t *put, const uint8_t *now) {
    unsigned edits = 0;
    uint16_t a[MP_BUILD_ARTS] = {0}, b[MP_BUILD_ARTS] = {0};
    int an = mp_build_arts(put, a), bn = mp_build_arts(now, b);
    if (put[8] != now[8]) edits |= MP_EDIT_CLASS;
    if (an != bn || memcmp(a, b, sizeof a)) edits |= MP_EDIT_ARTS;
    if (mp_build_look_byte(put, now) >= 0) edits |= MP_EDIT_OUTFIT;
    // The Arts of the class in use, as mp_build_arts reads them: +0x28 to +0x44 from (class - 1) * 0xc0.
    int cls = now[8];
    size_t arts_at = cls >= 1 && cls <= 64 ? (size_t)(cls - 1) * 0xc0 + 0x28 : 0;
    for (size_t o = 0x10; o < 0x3010 && !(edits & MP_EDIT_CLASSES); o++) {
        size_t in_entry = (o - 0x10) % 0xc0;
        if (in_entry >= 0x88 && in_entry < 0x98) continue;
        if (arts_at && o >= arts_at && o < arts_at + 0x1c) continue;
        if (put[o] != now[o]) edits |= MP_EDIT_CLASSES;
    }
    return edits;
}

int mp_palette_check(const uint16_t *arts, int n, const uint16_t live[MP_PALETTE_SLOTS]) {
    int set = 0, missing = 0;
    for (int s = 0; s < MP_PALETTE_SLOTS; s++) set += live[s] != 0;
    for (int k = 0; k < n; k++) {
        int found = 0;
        for (int s = 0; s < MP_PALETTE_SLOTS; s++) found |= live[s] == arts[k];
        missing += !found;
    }
    return n && !set ? MP_PALETTE_EMPTY : missing ? MP_PALETTE_DIFFERS : MP_PALETTE_OK;
}

int mp_palette_empty(int set_up, int drawn, uint64_t *since_ns, uint64_t now_ns) {
    if (!set_up && drawn != 1) {
        *since_ns = 0;
        return MP_EMPTY_LEAVE;
    }
    if (!*since_ns) *since_ns = now_ns | 1;
    return now_ns > *since_ns && now_ns - *since_ns >= MP_PALETTE_GRACE_MS * 1000000ull ? MP_EMPTY_BUILD : MP_EMPTY_WATCH;
}

int32_t mp_hp_hold(MpHpHold *h, int32_t floor_read, uint32_t holder_hp) {
    if (!h->held || floor_read != h->ours) h->games = floor_read;
    int32_t hp = holder_hp > INT32_MAX ? INT32_MAX : (int32_t)holder_hp;
    h->held = 1;
    h->ours = hp > h->games ? hp : h->games;
    return h->ours;
}

int mp_hp_release(MpHpHold *h, int32_t floor_read, int32_t *restore) {
    int ours = h->held && floor_read == h->ours && h->games != h->ours;
    if (ours) *restore = h->games;
    memset(h, 0, sizeof *h);
    return ours;
}
