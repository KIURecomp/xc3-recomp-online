// Party rules (mp.h): which member holds which character, and how that changes as players join and leave.
//
// Each member has a share, the number of characters they should hold. A change of members sets the shares, and
// mp_party_settle moves characters until the counts meet them: it never takes the character a member is controlling,
// never takes from a member in a battle (that waits until the battle ends), hands a joining player the character
// they already control when it can, and keeps Ouroboros pairs with one player where it can.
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

void mp_party_new(MpParty *p, int mode, const MpMember *leader) {
    memset(p, 0, sizeof *p);
    p->mode = mode, p->n = 1, p->m[0] = *leader;
    p->m[0].has &= (uint8_t)mode_mask(mode);
    for (int c = 0; c < MP_CHARS; c++) p->owner[c] = c < mp_chars(mode) && p->m[0].has >> c & 1 ? 0 : -1;
    p->m[0].share = (uint8_t)mp_party_count(p, 0);
}

// ---- settling. A party has at most 7 characters and 7 members, so every assignment of the characters that may move
// is tried and the cheapest kept. Avoid making a member spectate. Costs: a member off their share 100 a character, a character changing hands 2, an
// Ouroboros pair held by two members 3, a member holding the character they control -8. A pair kept costs less than
// one more move, so a joiner gets a whole pair where one is free; undoing a split someone chose by trade takes two
// moves, so settling leaves it.
enum { COST_SPECTATE = 1000, COST_SHARE = 100, COST_MOVE = 2, COST_SPLIT = 3, COST_CURRENT = -8 };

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

void mp_party_settle(MpParty *p) {
    Search s = {.p = p, .best_cost = 1 << 30};
    memset(s.own, -1, sizeof s.own);
    memset(s.best, -1, sizeof s.best);
    unsigned mask = party_has_mask(p);
    int off = 0;
    for (int c = 0; c < mp_chars(p->mode); c++) {
        int o = p->owner[c], someone = (int)(mask >> c & 1);
        s.own[c] = (int8_t)o;
        if (o >= 0 && (p->m[o].busy || c == p->m[o].current)) s.count[o]++;   // stays: in a battle, or in hand
        else if (o >= 0 || someone) s.moving[s.nmoving++] = c, off |= o < 0;
    }
    for (int u = 0; u < p->n; u++) off |= mp_party_count(p, u) != p->m[u].share;
    if (!off) return;   // every share met and every character held: nothing moves
    for (s.capped = 1; s.capped >= 0 && s.best_cost == 1 << 30; s.capped--) search(&s, 0);   // over a share only
    if (s.best_cost < 1 << 30) memcpy(p->owner, s.best, sizeof p->owner);                     // when nothing else fits
}

int mp_party_join(MpParty *p, const MpMember *m) {
    if (p->n == MP_PLAYERS) return -1;
    int j = p->n++;
    p->m[j] = *m;
    p->m[j].has &= (uint8_t)mode_mask(p->mode);
    p->m[j].share = 0;
    for (int c = 0; c < mp_chars(p->mode); c++)
        if (p->owner[c] < 0 && p->m[j].has >> c & 1) p->m[j].share++;   // a character only the joiner has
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
    balance_shares(p);
    mp_party_settle(p);
    return j;
}

void mp_party_leave(MpParty *p, int i) {
    if (i < 0 || i >= p->n) return;
    for (int c = 0; c < mp_chars(p->mode); c++)
        if (p->owner[c] == i) p->owner[c] = -1;   // settling hands them out
        else if (p->owner[c] > i) p->owner[c]--;
    memmove(p->m + i, p->m + i + 1, (size_t)(p->n - i - 1) * sizeof *p->m);
    p->n--;
    balance_shares(p);
    mp_party_settle(p);
}

// The story adds a character to member i's game or takes one away. One that i held goes to the member who has it too
// and holds fewest, or to nobody; one new to the party becomes i's.
void mp_party_has(MpParty *p, int i, unsigned has) {
    if (i < 0 || i >= p->n) return;
    int n = mp_chars(p->mode);
    int old_cap = member_cap(p, i);
    has &= mode_mask(p->mode);
    for (int c = 0; c < n; c++) {
        int now = (int)(has >> c & 1), to = -1;
        if (now == (p->m[i].has >> c & 1)) continue;
        for (int u = 0; u < p->n; u++)
            if (u != i && p->m[u].has >> c & 1 && (to < 0 || p->m[u].share < p->m[to].share)) to = u;
        if (now && to < 0) p->m[i].share++;
        if (!now && p->owner[c] == i) {
            p->owner[c] = -1;
            if (p->m[i].share > 0) p->m[i].share--;
            if (to >= 0) p->m[to].share++;
        }
    }
    p->m[i].has = (uint8_t)has;
    balance_shares(p);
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

int mp_party_trade(MpParty *p, int a, int ca, int b, int cb) {
    int n = mp_chars(p->mode);
    if (a < 0 || b < 0 || a >= p->n || b >= p->n || a == b || p->m[a].busy || p->m[b].busy) return 0;
    if (ca < 0 || ca >= n || p->owner[ca] != a || !(p->m[b].has >> ca & 1)) return 0;
    if (cb < -1 || cb >= n || (cb >= 0 && (p->owner[cb] != b || !(p->m[a].has >> cb & 1)))) return 0;
    p->owner[ca] = (int8_t)b;
    if (cb >= 0) p->owner[cb] = (int8_t)a;
    else if (p->m[a].share > 0) p->m[a].share--, p->m[b].share++;   // a gift: shares follow so settling does not undo it
    else if (p->m[b].share < mp_party_count(p, b)) {   // a held ca over share (capped=0): give b a share if needed
        for (int u = 0; u < p->n; u++)
            if (u != b && p->m[u].share > mp_party_count(p, u)) { p->m[u].share--, p->m[b].share++; break; }
    }
    return 1;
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
