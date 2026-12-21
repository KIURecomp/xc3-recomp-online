// Multiplayer party rules, wire messages, relay and client.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "platform/platform.h"

enum { MP_PLAYERS = 7, MP_CHARS = 7, MP_NAME = 24, MP_PORT = 24873, MP_VERSION = 1, MP_GAME_VERSION = 300 };

// ---- characters (mp_party.c). A party plays one of the game's two parties.
enum { MP_MODE_BASE, MP_MODE_FR, MP_MODES };   // Aionios with Noah's party, Future Redeemed with Matthew's
int mp_chars(int mode);                        // party slots: 7 (the six and the hero), 6 in Future Redeemed
const char *mp_char_name(int mode, int c);
int mp_partner(int mode, int c);               // the Ouroboros interlink partner, -1 for none

// ---- party rules (mp_party.c, pure: no locks, threads or I/O; the relay holds the lock). Every character that a
// member's game has in its party belongs to exactly one member, so no character is in a party twice. A member controls
// only their own characters; one with none spectates.
//
// Each character also has a claimant: the member it goes to whenever it is in the party. The share-out at a join or a
// leave and every trade set the claimant to the new holder; the story never does. A character the story takes out of
// the party keeps its claimant, and when the story brings it back it goes to that member again, from whichever game
// reports it first. A character new to the party is claimed by the claimant of its Ouroboros partner, else by the
// member who claims the fewest characters in the party (the leader first). A member can claim a character that no
// member's game has now (mp_party_reserve). While the claimant's own game lacks a character that another member's
// game has, a member whose game has it holds it meanwhile.
//
// The story changes the party on every member's game, one game a moment after another, and a game reports its party
// only between scenes. While a member's game is changing its party (MpMember.settling: in a scene, loading a map, or
// moments after its party or story point changed), what it lacks counts as a report still to come: a character it
// holds stays with it, and a character new to the party that it claims goes to it at once. Once its game has settled,
// a character its game still lacks goes to a member whose game has it and has settled; while every game that has the
// character is still changing its party, its holder keeps it.
//
// A player who asks for characters before joining (MpMember.wants; the tests' XC3_MP_TRADE) gets at the join each one
// in the party that no other member chose, and a claim on each one away, instead of a share of the others.
typedef struct {
    char name[MP_NAME];
    uint8_t has;      // bit c: this player's game has character c in its party now
    uint8_t share;    // how many characters this member should hold; allocation moves characters until they do
    uint8_t busy;     // in a battle: gives no character away until it ends
    int8_t current;   // the character they control, -1 unknown
    uint8_t settling; // the relay's own (not on the wire): its game is changing its party now (mp_settling)
    uint8_t wants;    // the relay's own: bit c, character c asked for before joining; mp_party_new and _join use it
} MpMember;
typedef struct {
    int mode, n;               // members in joining order; member 0 leads
    MpMember m[MP_PLAYERS];
    int8_t owner[MP_CHARS];    // the member holding each character, -1 when no member's game has it
    int8_t claim[MP_CHARS];    // the member each character goes to whenever it is in the party, -1 none; the relay's
                               // own (not on the wire: a roster received has -1 throughout)
    uint8_t chosen;            // bit c: claim[c] came from a trade, a gift or a want, not from the share-out (the
                               // relay's own, like claim)
} MpParty;

void mp_party_new(MpParty *p, int mode, const MpMember *leader);   // the leader holds every character they have
int mp_party_join(MpParty *p, const MpMember *m);   // the new member's index, -1 when full
void mp_party_leave(MpParty *p, int i);             // i's characters go to the members who hold fewest
void mp_party_has(MpParty *p, int i, unsigned has);   // member i's game gained or lost characters: they change hands
void mp_party_settle(MpParty *p);                   // moves characters toward the shares; after `busy` cleared
int mp_party_trade(MpParty *p, int a, int ca, int b, int cb);   // a gives ca to b, b gives cb to a (-1: nothing back);
                                                                // 1 when done
// Member i's game starts or stops changing its party (MpMember.settling). When it stops, a character held or claimed
// through the change that its game still lacks is placed again; when nothing moves, the shares stay as they were.
void mp_party_settling(MpParty *p, int i, int settling);
// Member i claims character c, which no member's game has now: it goes to i whenever the story brings it to the
// party. 1 when done or already i's claim; 0 when c is in the party now (ask its holder) or another member claims it.
int mp_party_reserve(MpParty *p, int i, int c);
// Character c's change of holder or claimant between two rosters of one party (members are matched by name: `before`
// may have others) and why, as a line of the relay's log in `out`: 1 when there is one, 0 when nothing changed.
int mp_party_change(const MpParty *before, const MpParty *after, int c, char *out, size_t cap);
int mp_party_count(const MpParty *p, int i);        // characters member i holds
int mp_party_pick(const MpParty *p, int i, unsigned avoid);   // the character member i should control: their current
                                                              // one unless in avoid (bit c), else one of theirs; -1 none
// The members whose fight may still finish a battle lesson step that member `mine`'s game is on, one bit each. A
// lesson counts the actions of one character, and which one is not known here: each other member who holds a playable
// character may be the one. Bit `mine` alone: nobody else holds one, so the step is this member's to do. 0: nobody.
unsigned mp_lesson_waits(const MpParty *p, int mine);
// Whether a menu lesson step that member `mine`'s player cannot get past may be ended on their game (mp_sync.c,
// menu_lesson_release). `slot` is the party slot of the character the Characters menu is on, -1 when that menu is not
// open. 1 only when another member holds that character: this game shows the holder's build of it and drops what its
// menus change on it, and a step that asks for a change the build already has (the class lesson, 23, on a holder who
// changed the class first) is refused by the screen without a word. Every other menu lesson is the player's own, as in
// the single-player game: cooking (lesson 24) and crafting at a camp, and the steps on a character the player holds.
int mp_menu_lesson_net(const MpParty *p, int mine, int slot);
// Whether a member's game is changing its party now, from its reports (mp_party.c, pure; the relay keeps one for each
// player). A game is changing its party while it plays a story scene (up to MP_SETTLE_SCENE_MS of one scene) or loads a
// map, and for MP_SETTLE_MS after that ends and after its party or story point changes: the other games follow a story
// change within seconds, and a game reports its party only between scenes.
enum { MP_SETTLE_MS = 3000, MP_SETTLE_SCENE_MS = 20000 };
#define MP_SETTLE_LOADING 0xffffffffu
typedef struct {
    uint64_t changed_ns;   // when its party, story point or scene last changed; 0 never
    uint64_t scene_ns;     // when the scene or map load it is in now began; 0 none
    uint32_t scene;        // that scene's event id, MP_SETTLE_LOADING for a map load
    uint16_t story;        // its story point, once a pose gave it (`told` bit 1)
    uint8_t has, told;     // its party, once a state report gave it (`told` bit 0)
} MpSettle;
void mp_settle_has(MpSettle *s, unsigned has, uint64_t now_ns);   // a state report: the characters its game has
// A pose: its map (0: loading one), story point and the story event it plays (0 none).
void mp_settle_pose(MpSettle *s, uint32_t map, uint16_t story, uint32_t event, uint64_t now_ns);
int mp_settling(const MpSettle *s, uint64_t now_ns);   // 1 while its game is changing its party
int mp_party_find(const MpParty *p, const char *name);        // the member's index, -1 when not in the party
int mp_name_cmp(const char *a, const char *b);                // ASCII case-insensitive order
int mp_name_eq(const char *a, const char *b);                 // ASCII case-insensitive equality

// ---- wire (mp_wire.c). TCP; a message is a u32 length (of type and body), a u8 type and the body, little-endian.
// Strings are a u8 length and the bytes, shorter than MP_NAME.
enum {
    MP_HELLO = 1,   // client: u16 version, u16 game_ver, u32 aoc_mask, u8 mode, u8 has, name, password
    MP_WELCOME,     // relay: 16-byte UDP session cookie, empty when only TCP is available
    MP_REJECT,      // relay: the reason, as text; the relay then closes
    MP_REFUSED,     // relay: why the last request was refused, as text
    MP_ONLINE,      // relay: u8 n, per player: name, u8 mode, u8 in a party. Everyone connected, after every change
    MP_PARTY,       // relay: the sender's party (mp_party_put); u8 0 when not in one
    MP_STATE,       // client: i8 current, u8 busy, u8 has, u32 send time (ms)
    MP_INVITE,      // client: name. The leader (or a player without a party) invites a player without one
    MP_INVITED,     // relay: inviter's name, or "" to withdraw. Client returns the inviter's name to decline
    MP_ACCEPT,      // client: name of who invited
    MP_LEAVE,       // client: empty
    MP_TRADE,       // client: u8 the character asked for, i8 the one given back (-1 none); goes to its holder
    MP_OFFER,       // relay: sender's name ("" to withdraw), u8 asked for, i8 given back. Client returns the offer to decline
    MP_TRADE_OK,    // client: the offer's name, u8, i8, as received: its holder agrees
    MP_POSE,        // client: its pose (mp_pose_put)
    MP_PEER,        // relay: name and pose of another player on the same map or in the same party
    MP_BUILD,       // client: u8 party slot (0..MP_BUILDS-1), u8 chr_id (1..64), PcRecord and crafted accessories (MP_BUILD_DATA);
                    // the relay passes it on to the other members of the sender's party when the sender holds it
    MP_ITEM,        // client -> relay: u8 kind, u16 item_id, u32 count; relay -> party: str sender, u8 kind, u16 id, u32 count
    MP_PING,        // relay: u32 echoed send time, u32 relay time (ms)
    MP_REMATCH, MP_DEFEAT, // reliable encounter events for party members on the same map
    MP_UDP_PROBE, MP_MOTION, MP_PEER_MOTION, // UDP endpoint probe and client/relay motion snapshots
    MP_LOOT_SPAWN, MP_LOOT_TAKE, MP_LOOT_GONE, // resolved enemy drop, first pickup, expired local copy
    MP_TUTORIAL_ACTION, // native battle lesson action from the character's holder, for party members on any map
    MP_TUTORIAL_STEP,   // client: u16 lesson, u16 the furthest step its battle lesson passed (MP_LESSON_ENDED: it ended);
                        // relay: the sender's name and the same, for the other party members on any map
    MP_QUESTS,          // client: the quests its game has finished (mp_quests_put); relay: the sender's name and the
                        // same, for the other party members on any map
    MP_INFO,            // client: the Info items its game owns and the discussions it held (mp_info_put); relay: the
                        // sender's name and the same, for the other party members on any map
};
enum {
    MP_BUILDS = MP_CHARS, MP_BUILD_BYTES = 0x3100,
    MP_CRAFT_SLOTS = 3, MP_CRAFT_BYTES = 32, MP_BUILD_CRAFT = 1 + MP_CRAFT_SLOTS * MP_CRAFT_BYTES,
    MP_BUILD_DATA = MP_BUILD_BYTES + MP_BUILD_CRAFT, MP_BUILD_HDR = 2,
};
enum { MP_ITEM_BAG = 0, MP_ITEM_GOLD = 1, MP_ITEM_FR_CYL = 2 };
typedef struct { char from[MP_NAME]; uint8_t kind; uint16_t item_id; uint32_t count; } MpItem;
typedef struct {
    uint32_t map, key, count;
    float pos[3], launch[11];
    uint16_t item, appearance;
    uint8_t flags;
} MpLoot;
enum { MP_MSG_MAX = 20 * 1024, MP_UDP_LIMIT = 1200, MP_UDP_COOKIE = 16 };

int mp_send(PlatSock s, int type, const void *body, size_t n);    // 1 when sent
int mp_recv(PlatSock s, uint8_t **buf, size_t *cap, size_t *n);   // the next message's type, its body in *buf (grown
                                                                  // as needed); -1 when the connection ended
typedef struct { uint8_t b[MP_MSG_MAX - 1]; size_t n; int bad; } MpOut;    // a body being written; bad once it overflowed
typedef struct { const uint8_t *p, *end; int bad; } MpIn;         // a body being read; bad once it ran short
void mp_put_u8(MpOut *o, int v);
void mp_put_u32(MpOut *o, uint32_t v);
void mp_put_str(MpOut *o, const char *s);
int mp_get_u8(MpIn *in);
uint32_t mp_get_u32(MpIn *in);
int mp_get_i8(MpIn *in);
void mp_get_str(MpIn *in, char out[MP_NAME]);
int mp_get_done(const MpIn *in);   // read exactly to the end, nothing bad
void mp_copy_str(char *dst, size_t cap, const char *src);   // as much of src as fits in cap, cut between UTF-8 characters
void mp_loot_put(MpOut *out, int type, const MpLoot *drop);
int mp_loot_get(MpLoot *drop, int type, MpIn *in);
int mp_client_loot_send(int type, const MpLoot *drop);
int mp_client_loot_take(MpLoot *drop);
typedef struct {
    char from[MP_NAME];
    int kind;
    uint32_t map, id;          // grave placement ID or enemy type
    int16_t level;             // rematch level, -1 for the default
    uint8_t nth;
    float home[3];
} MpEncounter;
void mp_encounter_put(MpOut *o, const MpEncounter *event);
int mp_encounter_get(MpEncounter *event, int kind, MpIn *in);
int mp_client_encounter_head(void);
int mp_client_encounter_take(MpEncounter *event, int defeats_only);
int mp_client_defeat_queued(uint32_t map, uint32_t type, uint8_t nth, const char *from);
typedef struct {
    char from[MP_NAME];
    uint32_t map, enemy;
    uint16_t tutorial, step, story, type;
    uint8_t slot, nth, payload[6];
    float home[3];
} MpTutorialAction;
void mp_tutorial_action_put(MpOut *out, const MpTutorialAction *action);
int mp_tutorial_action_get(MpTutorialAction *action, MpIn *in);
int mp_client_tutorial_pending(void);
int mp_client_tutorial_defeat(const MpEncounter *defeat, uint16_t *point);
int mp_client_tutorial_take(MpTutorialAction *out, uint32_t map, uint16_t story, uint16_t tutorial, uint16_t step,
                            const MpTutorialAction *target, uint16_t accepted_art_step);
// The party's lesson reports stay for the session, for a member who reaches a lesson step after the sender left it.
int mp_client_tutorial_kept(void);                  // lock-free: some are stored
int mp_client_tutorial_kept_take(MpTutorialAction *out, uint16_t tutorial, uint16_t step, uint32_t enemy,
                                 uint16_t accepted_art_step);   // 1 with the next one this run of the lesson has not heard
void mp_client_tutorial_rewind(uint16_t tutorial);  // a new run of the lesson hears them all again
// How far a party member's battle lesson has come: the furthest step it passed, MP_LESSON_ENDED once the lesson ended
// on its own last steps. Each game keeps the furthest step of each member's lessons while it is in the party.
enum { MP_LESSON_ENDED = 0xffff };
typedef struct {
    char from[MP_NAME];
    uint16_t tutorial, step;
} MpTutorialStep;
void mp_tutorial_step_put(MpOut *out, const MpTutorialStep *passed);
int mp_tutorial_step_get(MpTutorialStep *passed, MpIn *in);
void mp_client_tutorial_step(uint16_t tutorial, uint16_t step);   // tells the party, while this game is in one
// 1 when member `from` (NULL: any other member still in the party) passed `step` of lesson `tutorial` or ended it;
// `who` (may be NULL) gets that member's name.
int mp_client_tutorial_passed(uint16_t tutorial, uint16_t step, const char *from, char who[MP_NAME]);
// The quests a game has finished (quest state 2), one bit per quest id from 1 (bit 0 of done[0] is quest 1); n ids.
// Then the quests active on it: each one's current purpose, and `ready` when every task of that purpose is finished
// (the game then plays the purpose's event or moves on). Then the game's lesson flags: the 1-bit game flags from
// MP_LESSON_FLAG_FIRST on, one byte of the flag words per entry (bit k of lessons[i] is flag MP_LESSON_FLAG_FIRST +
// 8i + k): a lesson's "done" flag (20958 + its SYS_Tutorial index) and what the lessons and menus record (mp_sync.c
// lessons_follow). On the wire: u16 n, the bytes of the first n bits, u8 active_n, then u16 quest, u16 purpose and
// u8 ready for each, then u8 count and that many bytes of lessons, then u8 count and that many bytes of doors: the
// 1-bit game flags from MP_DOOR_FLAG_FIRST on, as for the lessons, which are the doors open on that game (a door's flag,
// mp_game.h DOOR_FLAG_FIRST, is set while it stands open).
enum { MP_QUESTS_MAX = 1024, MP_QUESTS_ACTIVE = 40, MP_LESSON_FLAG_FIRST = 20952, MP_LESSON_FLAG_BYTES = 72,
       MP_DOOR_FLAG_FIRST = 10848, MP_DOOR_FLAG_BYTES = 126 };
typedef struct {
    char from[MP_NAME];
    uint16_t n;
    uint8_t done[MP_QUESTS_MAX / 8];
    uint8_t active_n;
    struct { uint16_t quest, purpose; uint8_t ready; } active[MP_QUESTS_ACTIVE];
    uint8_t lessons_n;
    uint8_t lessons[MP_LESSON_FLAG_BYTES];
    uint8_t doors_n;
    uint8_t doors[MP_DOOR_FLAG_BYTES];
} MpQuests;
void mp_quests_put(MpOut *out, const MpQuests *quests);
int mp_quests_get(MpQuests *quests, MpIn *in);
static inline int mp_quest_done(const MpQuests *quests, uint32_t quest) {
    return quest && quest <= quests->n && (quests->done[(quest - 1) / 8] >> ((quest - 1) % 8) & 1);
}
// The party's quest pace (mp_party.c, pure; used by mp_sync.c quests_progress). The single-player game has one quest
// log; a party has one per game, and the game furthest along a quest sets the pace for all of them, the leader's
// included. `chain` is this game's way through the quest: its current purpose first, then each NextPurposeA (QST_Purpose
// +8), `n` of them; `looped` when that way came back to a purpose already on it (ahead and behind cannot be told apart
// there: nothing is followed). `ready_here`: every task of this game's current purpose is finished. Each seat is one
// other party game's place in the quest; `counts` says whether it may set the pace (mp_quest_moved). Returns the seat
// to follow, -1 for none: the one whose purpose lies furthest ahead on `chain`, at the same purpose one whose tasks are
// finished (`ready`) before one whose are not, and of equals the first in the list (the caller lists the party in its
// roster order, leader first). A seat at this game's purpose is followed only when it is ready and this game is not; a
// seat behind, or off this game's way, never. So a game only ever moves forward, and of two games that moved at once
// the one behind follows the one ahead and never the reverse.
typedef struct { uint16_t purpose; uint8_t ready, counts; } MpQuestSeat;
int mp_quest_pace(const uint16_t *chain, int n, int looped, int ready_here, const MpQuestSeat *seats, int seats_n);
// Which of a member's quests that member's game moved while in the party, so that its place may set the pace. The
// quests in the member's first report heard in the party (active or done) are the ones it brought; one of those counts
// once its purpose, its tasks' state or its being done differ from that report. A quest the member's game begins later
// counts at once. The leader's game is not tracked: its places always count (the leader's quest log was the party's
// before any member could set the pace). A member who leaves the party starts over (mp_quest_moves_reset).
typedef struct {
    char name[MP_NAME];
    uint8_t known;                              // the first report is in
    uint8_t brought[MP_QUESTS_MAX / 8 + 1];     // brought into the party and not moved since
    uint8_t first_ready[MP_QUESTS_MAX / 8 + 1];
    uint16_t first[MP_QUESTS_MAX + 1];          // the purpose in the first report; 0: done there
} MpQuestMoves;
void mp_quest_moves_reset(MpQuestMoves *m, const char *name);
void mp_quest_moves_see(MpQuestMoves *m, const MpQuests *q);
int mp_quest_moved(const MpQuestMoves *m, uint32_t quest);
// The scene a quest's talk task plays (mp_party.c, pure; used by mp_sync.c talk_scenes and quest_path_finish). A talk
// task names a person (QST_TaskTalk TargetID); the person's talks are entries of the game's talk tables (fld.bdat
// FLD_NpcList, then tables af0efb79 and 7e160e76), each an event with the condition under which it is the person's
// talk. The entry whose condition is a quest condition on the purpose itself, active (FLD_ConditionQuest: the first
// clause names a QST_Purpose row, `is_quest` 0, its state range holding 1), is that purpose's talk; the scenes it and
// the events linked after it play are the talk's scenes. Quest 85 purpose 509: the Armory Pilot's entry for "purpose
// 509 in state 1" is the talk tq001102t, which links to the scene tq001103.
// The condition: its FLD_ConditionList type, then the first clause of its FLD_ConditionQuest row.
typedef struct { uint8_t type, is_quest, min, max; uint16_t flag; } MpTalkCond;
int mp_talk_owned(const MpTalkCond *cond, uint32_t purpose);
// Whether a catch-up that finishes a talk purpose plays the talk's scene: MP_TALK_NONE when the talk plays no scene (a
// dialogue box only) or this game has seen it already (mp_talk_seen), and the purpose is finished as any other;
// MP_TALK_WAIT while the event system cannot take a request, and the purpose is left for a later attempt;
// MP_TALK_ASK to finish the purpose and ask for the scene.
enum { MP_TALK_NONE, MP_TALK_WAIT, MP_TALK_ASK };
int mp_talk_scene_due(int has_scene, int seen, int events_free);
// The talk purposes whose scene this game has played with a party member or been given by the catch-up, so that no
// scene is played twice: the last MP_TALK_SEEN of them.
#define MP_TALK_SEEN 32
typedef struct { uint16_t purpose[MP_TALK_SEEN]; uint8_t next; } MpTalkSeen;
void mp_talk_seen_note(MpTalkSeen *s, uint32_t purpose);
int mp_talk_seen(const MpTalkSeen *s, uint32_t purpose);
// Tells the party this game's finished quests: at once when they changed, else every 30 s while in a party (a member
// who joins later hears them then).
void mp_client_quests(const MpQuests *mine);
int mp_client_quests_of(const char *name, MpQuests *out);   // 1 with the last finished quests member `name` sent
// The party's Info (mp_sync.c, info_share): the Info items a game owns, one bit per item from MP_INFO_FIRST (bit 0 of
// owned[0] is Info 14001; the item box keeps MP_INFO_ITEMS of them), and the discussions at rest spots it has held,
// one bit per FLD_InfoList row from row 0 (a held discussion's 2-bit state is 2). On the wire: u16 n, the bytes of the
// first n bits of owned, u16 m, the bytes of the first m bits of held.
enum { MP_INFO_FIRST = 14001, MP_INFO_ITEMS = 800, MP_INFO_TOPICS = 256 };
typedef struct {
    char from[MP_NAME];
    uint16_t n, m;
    uint8_t owned[MP_INFO_ITEMS / 8];
    uint8_t held[MP_INFO_TOPICS / 8];
} MpInfo;
void mp_info_put(MpOut *out, const MpInfo *info);
int mp_info_get(MpInfo *info, MpIn *in);
static inline int mp_info_owns(const MpInfo *info, uint32_t item) {
    uint32_t i = item - MP_INFO_FIRST;
    return item >= MP_INFO_FIRST && i < info->n && (info->owned[i / 8] >> (i % 8) & 1);
}
static inline int mp_info_held(const MpInfo *info, uint32_t row) {
    return row < info->m && (info->held[row / 8] >> (row % 8) & 1);
}
// Tells the party this game's Info: at once when it changed or the party's members changed (a member who joins hears
// it then), else every 30 s while in a party.
void mp_client_info(const MpInfo *mine);
int mp_client_info_of(const char *name, MpInfo *out);   // 1 with the last Info member `name` sent
void mp_party_put(MpOut *o, const MpParty *p);
int mp_party_get(MpParty *p, MpIn *in);   // 1 when well formed (n = 0: not in a party)

enum { MP_NATIVE_STATUS_SLOTS = 50, MP_STATUS_MAX = 16, MP_GRANTS = 16, MP_STATUS_ROW_MAX = 53 };
// One active BTL_BuffDebuff slot (rows 1..53): exact parameters, remaining/initial duration, and canonical applier slot.
typedef struct {
    uint8_t row;        // 1..53 (BTL_BuffDebuff row_id)
    uint8_t applier;    // canonical party slot 0..6, or 0xff = enemy/none
    uint16_t rem_q;     // remaining_sec * 10 (0xffff = untimed / -1.0f)
    uint16_t init_q;    // initial_dur * 10
    uint32_t param0;    // raw u32/f32 bits (row 30 Target Lock: canonical party slot 0..6 or 0xff)
    uint32_t param1;    // raw u32/f32 bits (rows 9, 10, 13, 44, 52)
    uint32_t param2;    // raw f32 bits (rows 13, 44, 52)
} MpEffect;
typedef struct {
    uint8_t target;     // party slot 0..6 receiving a Buff/HoT granted by this player
    uint8_t seq;        // monotonic sequence per sender (deduplicated on receiver)
    MpEffect st;
} MpGrant;

typedef struct { uint8_t seq, kind, slot, fusion, target; } MpBattleAction;
enum { MP_ACTION_ALLY = 0x80, MP_NO_TARGET = 0xff };

// An enemy of a player's battle: spawn identity, pose, HP, authority, cumulative local damage/shield damage dealt,
// event-sequenced combo reactions (1..8) with exact timers, enrage/calm timers, dispels, and active BTL_BuffDebuff slots.
typedef struct {
    uint32_t type;
    float home[3], pos[3], yaw;
    uint32_t hp, max_hp, dealt, shield_dealt;
    uint8_t runs, nth, level, elite, enraged;
    uint8_t react, react_seq, react_ev, react_kb, react_applier;
    uint16_t react_rem_q, react_max_q, calm_q;
    uint8_t dispel_seq, wake_seq;
    uint32_t mot_hash;
    uint16_t mot_time_q, move_speed_q;
    MpBattleAction action;
    uint8_t aggro_target;
    uint32_t aggro[MP_CHARS];
    uint8_t st_n;
    MpEffect st[MP_NATIVE_STATUS_SLOTS];
} MpFoe;
enum { MP_ORDERS = 0x41, MP_PICKS = 16, MP_STORY_RING = 8 };   // offered orders (+0x9e..+0xde), chain picks, story press ring
enum { MP_CHAIN_PAST = 4 };     // a chain picker's last outcomes a pose carries (MpPose.chain_past)
enum { MP_PICK_SECONDS = 50 };
enum { MP_FOES = 16 };   // at most this many enemies of a battle are sent
// A character of the party that a player holds: party slot, pose, HP and maximum HP as that player's game has them
// (the other games show these, mp_mates_show), motion/incapacitate flags, battle art, statuses.
typedef struct {
    int8_t slot;
    float pos[3], yaw;
    uint32_t hp, max_hp, mot_hash;
    uint16_t mot_time_q, move_speed_q;
    uint8_t mot_flags;   // drawn, downed, Incapacitate, native hit reaction
    MpBattleAction action;
    uint8_t st_n;
    MpEffect st[MP_STATUS_MAX];
} MpMate;
typedef struct {
    uint8_t menu, cursor[2];   // a choice in a chain attack's menu: the menu (the phase), where the cursor was
    uint16_t buttons;          // and the buttons that chose
    uint8_t art;               // accepted native Art slot plus one
} MpPick;
typedef struct {
    uint32_t tp, gain;
    uint16_t ratio;
    uint8_t round, pick, status; // 0 pending, 1 choose another Art, 2 start the order finisher
    uint8_t data[9];             // XC3's qualification result, including rating and reactivation bounds
} MpChainOutcome;
enum { MP_CHAIN_REACTIVATION_FLAGS = 0x1b, MP_CHAIN_FIGHTER_PRESENT = 0x80 };
typedef struct {
    uint8_t round;
    uint8_t paired, group, spent; // paired continuation decision, native pair ID and used-partner mask
    uint32_t fighter[MP_CHARS];  // low 16 bits TP, then one byte each for bonus and presence/flags
} MpChainReactivation;
typedef struct {
    uint32_t map, sample_ms, baseline; // UDP shares the reliable pose's motion epoch
    float pos[3], yaw;
    int8_t chr;
    uint8_t flags;
    uint16_t clock;
    uint8_t weather;
    uint16_t region[2];
    uint32_t mot_hash;
    uint16_t mot_time_q, move_speed_q;
    uint8_t foes_n;
    MpFoe foes[MP_FOES];
    uint8_t mates_n;
    MpMate mates[MP_CHARS];
    uint32_t healed[MP_CHARS];
    uint8_t revive_seq[MP_CHARS];
    uint32_t revive_hp[MP_CHARS];
    uint8_t revive_buff[MP_CHARS];
    uint8_t cleanse_seq[MP_CHARS];
    uint8_t grants_n;
    MpGrant grants[MP_GRANTS];
    uint8_t fused, fused_forms;   // controlling slot of each active pair, and one bit per pair for its second form
    uint8_t fused_heat[3];        // fraction of the pair's native heat limit, 255 at overheat
    float gauge;
    uint8_t round;                  // in a chain attack: the round their game is in
    char picker[MP_NAME];           // the player who controls this round
    uint32_t chain_session;         // starter's ID for this attack, including its result screen
    uint8_t chain_offer;            // round of the latest generated order cards
    uint8_t chain_phase;            // live CHAIN_PHASE (+0x127) for menu-entry & catch-up barriers
    uint8_t chain_pair[2];          // Ouroboros form and normal fighter IDs; zero form reuses the normal fighter
    uint8_t chain_mode;             // native chain start mode (standard or paired order)
    uint8_t chain_roster[MP_CHARS]; // starter's ordered character IDs, zero after the last fighter
    uint8_t chain_timer;            // picker seconds remaining plus one, zero while waiting
    uint8_t chain_target;           // participant's 1-based foe index, zero when absent
    uint8_t chain_cur[2];           // live cursor while picking (order idx or party slot; 0xff none)
    uint8_t orders[2][MP_ORDERS];   // the orders its latest rounds offer: round n's are orders[n % 2]
    uint8_t picks;                  // how many of that round's choices have been made in their game
    MpPick pick[MP_PICKS];          // those choices, when they made them
    uint16_t tp[MP_CHARS];           // fighter TP from the current order's controller
    uint32_t chain_score, chain_damage; // controller's order TP and this client's cumulative damage from its turns
    uint32_t chain_order_tp, chain_art_tp; // visible counters while the controller's Art earns TP
    MpChainOutcome chain_outcome;
    MpChainOutcome chain_past[MP_CHAIN_PAST];   // the outcomes of this game's last choices as picker, by choice % MP_CHAIN_PAST
    MpChainReactivation chain_reactivation;
    uint8_t chain_finisher_ready;   // pick ordinal that reached the native finisher gate
    uint32_t chain_overkill[2];     // damage and target HP used for the native overkill EXP bonus
    uint8_t chain_overkill_active;
    uint16_t chain_hit_mask;            // enemies struck during this order, indexed by foes[]
    uint8_t chain_scored, chain_checked;  // pick ordinals for the score and continuation decision
    uint8_t chain_ended;                 // controller ended the chain on chain_checked
    uint8_t chain_used_mask;        // controller's used fighters, by canonical slot
    uint8_t chain_alive_mask;       // starter's living slots during Chain Attack (syncs Eff 306 RNG)
    uint16_t story;                 // the point their story is at, as it was before any story event playing now
    char event[MP_NAME];            // the story event their game plays, by the game's name for it; "" when none
    uint32_t event_id;              // stable across event queue changes
    uint16_t event_held;            // held dialogue or cutscene controls
    uint8_t event_follower;         // taking story input from a party member
    uint16_t press_ring[MP_STORY_RING];   // recent button presses (oldest..newest indexed by presses % MP_STORY_RING)
    uint8_t presses;                      // total button press count (wraps at 256)
    uint32_t set;   // the last story event they played, over a checksum of the flags its run of scenes changed; 0 during one
    uint8_t watching;               // 1: they hold no playable character and watch `chr`, which its holder moves
    uint32_t purpose[2];            // their main-story quest's purpose and the one it is played through (mp_sync.c, quest_main)
    uint8_t timed;
    uint32_t relay_offset_ms;   // adding this to sample_ms places it on the relay's monotonic clock
    uint32_t state_ms;          // native battle state can precede the latest motion at the relay
} MpPose;

// The characters member `holder` plays that its pose reports standing (HP above 0), one bit per party slot. The base
// game's Hero is left out: its holder cannot play it, each game's AI does.
unsigned mp_party_standing(const MpParty *p, int holder, const MpPose *pose);
// The party slots member `holder` holds that mp_party_standing can report: 0 for a member who holds only the base
// game's Hero, whose standing characters always read 0.
unsigned mp_party_counted(const MpParty *p, int holder);

// What a game does with one healing tick of a field (a Healing Ring) on a party character standing in it. The game
// of the member who plays the field's caster certainly has the field, and has the other members' characters where
// their players put them: it alone decides the ticks on them and sends each to the character's holder with the other
// heals (MP_FIELD_SEND; the tick itself is not applied to the local copy). Every other game drops the ticks its own
// copy of that field would give (MP_FIELD_DROP), on its own characters too, so nothing counts twice. A tick on a
// character of this game from a caster of this game, or from one no member plays (each game's own AI), stays the
// game's own (MP_FIELD_KEEP). `target_remote`: another member plays the character and fights here. `source_mine`:
// this game's member plays the caster. `source_remote`: another member plays the caster and fights here.
enum { MP_FIELD_KEEP, MP_FIELD_DROP, MP_FIELD_SEND };
int mp_field_heal(int target_remote, int source_mine, int source_remote);
// How long after a member's field last healed a character that character still counts as standing in the field.
#define MP_FIELD_INSIDE_MS 2500

// ---- the party rule for an event a member plays in the field (mp_party.c, pure). One rule for every event, put in a
// kind by the game's own data and never by one event's name: the event list and file kind tell a talk from a scene
// (mp_sync.c, story_talk), a QST_Purpose whose CallEventA names it makes a quest step, and a GMK_Event row whose
// EventID names it makes a gimmick event (cooperation spots, ...). The kind decides what the other party games do:
//
//   kind        started by                  another party game at the member's story point
//   talk        each player, Talk prompt    nothing: the talk is its player's own (quest talks 16xxx too)
//   quest step  the game's quest            joins when its own quest leads to that step, else stays
//   gimmick     any member at its spot      joins while its own gimmick still waits for the event, else stays
//   scene       the game's story            joins
//
// To join is to be brought to where the member started the event and to play this game's own copy of it there, with
// the starter's presses and skip: the quest code finishes this game's step (quest step), this game's gimmick starts
// it (gimmick, mp_gimmick_due), or the story's own trigger does (scene). Each game's event writes its own flags,
// gimmick states, moved map parts and party places; nothing of that is copied from game to game, because the game
// changes them only as its event's commands say. A member who comes later finds the gimmick still waiting in their
// game and plays the event there. A player outside the party is never moved or started.
enum { MP_EV_UNNAMED, MP_EV_TALK, MP_EV_QUEST_STEP, MP_EV_GIMMICK, MP_EV_SCENE };   // MpFieldEvent.kind
typedef struct {
    uint8_t kind;         // MP_EV_*
    uint8_t same_point;   // the member plays it from this game's story point
    uint8_t ahead;        // quest step: this game's quest leads to it; gimmick: this game's gimmick still waits for it
                          // and no purpose of this game's quests after their current ones names the gimmick
    uint8_t later;        // gimmick: a purpose after one of this game's current ones names it (a quest task on it)
} MpFieldEvent;
enum { MP_EV_OWN, MP_EV_LATER, MP_EV_STAY_POINT, MP_EV_STAY_DONE, MP_EV_JOIN };   // what this game does
int mp_field_event(const MpFieldEvent *e);
// A party game starts its event gimmick itself when its leader stands still at the gimmick's spot (within
// MP_GIMMICK_REACH_M across, MP_GIMMICK_RISE_M up or down, moving no more than MP_GIMMICK_STILL_M) for
// MP_GIMMICK_DWELL_MS, or MP_GIMMICK_JOINED_MS when it was brought there for a member who plays that event. The dwell
// is longer than the two seconds a game that starts the gimmick itself takes (mp_sync.c, gimmick_share), so such a
// game always starts it first. mp_gimmick_due keeps the time and place the leader stopped in *since_ns (0: not at the
// spot) and at, and returns 1 once the leader has stood there long enough.
#define MP_GIMMICK_REACH_M 4.0f
#define MP_GIMMICK_RISE_M 3.0f
#define MP_GIMMICK_STILL_M 1.0f
#define MP_GIMMICK_DWELL_MS 3000
#define MP_GIMMICK_JOINED_MS 200
int mp_gimmick_due(const float spot[3], const float leader[3], int joined, float at[3], uint64_t *since_ns, uint64_t now_ns);
// The access gate of a game in a party. The game hands the player's A at an access point (an ether channel, a
// collection point, a container, a gimmick started with A) to the gimmick only while its gimmick event manager holds
// no request of a gimmick that still exists (mp_sync.c, access_gate). A request is held from a gimmick's start until
// the event it asked for has ended. One held for MP_ACCESS_STALE_MS while the field stays free (`free`: no battle,
// pause or event that loads or plays) waits for an event that is not coming, such as one a battle dropped while it was
// loading. If the player presses A then (`pressed`), the request is let go so the access point answers. *since_ns
// keeps when the free wait began (0: no request held or the field is not free). Returns MP_ACCESS_*.
enum { MP_ACCESS_OPEN, MP_ACCESS_HELD, MP_ACCESS_RELEASE };
#define MP_ACCESS_STALE_MS 8000
int mp_access_gate(int held, int free, int pressed, uint64_t *since_ns, uint64_t now_ns);

// ---- who shows a party character that another member plays (mp_party.c, pure). Each game has the character's body
// in its own party: its AI moves the body until the member who plays the character is near, then the member's pose
// does. MpShow is the hand-over between the two, one per party slot, so the body never jumps: over a short gap the
// body is blended onto the new place, over a long one it fades out where it stands and fades in where it belongs.
enum {
    MP_SHOW_AI,         // the game's own AI moves the body
    MP_SHOW_AI_OUT,     // the member came near: the body stands still where the AI left it and fades out
    MP_SHOW_PEER_IN,    // the body is at the member's place and fades in
    MP_SHOW_PEER,       // the body follows the member's pose
    MP_SHOW_PEER_OUT,   // the member is gone: the body stands still where it was last seen and fades out
    MP_SHOW_AI_IN,      // the body is back with this game's party, the AI moves it, and it fades in
};
// A member who walks about the limit, as players do, made a body fade out and in every second or two with a band of
// 10 m and a wait of 1 s (run cont178: Bea's game faded Noah, Mio, Lanz and Sena between her and Ann or Cal, 124 to
// 166 m away, for minutes): the band is 40 m and a body given back to the AI stays with it for 15 s.
enum { MP_SHOW_FADE_MS = 250, MP_SHOW_DWELL_MS = 15000, MP_SHOW_BLEND_MS = 300 };
#define MP_SHOW_ENTER_M 120.0f   // a member this near is shown ...
#define MP_SHOW_LEAVE_M 160.0f   // ... until they are this far, so a member at the limit does not flicker
#define MP_SHOW_BLEND_M   6.0f   // the AI's body is at most this far from the member's place: blended, no fade
#define MP_SHOW_WALK_M   20.0f   // the body is at most this far from this player when its member goes: the AI walks it back
typedef struct {
    uint8_t state;
    uint64_t since_ns;      // when the state began
    uint64_t released_ns;   // when the body last went back to the AI; a fade to the member waits MP_SHOW_DWELL_MS after it
                            // (a blend over a short gap does not wait)
} MpShow;
int mp_show_near(int was_near, float dist2);   // 1 while a member dist2 (metres squared) away counts as near
// One tick. `wanted`: the member is near and reports this character. `gap`: metres from the body to where the other
// side would have it (in MP_SHOW_AI the member's place, in MP_SHOW_PEER this player). Returns the state now.
int mp_show_step(MpShow *s, int wanted, float gap, uint64_t now_ns);
float mp_show_alpha(const MpShow *s, uint64_t now_ns);   // the body's opacity, 0..1
// A body that only this game's AI may move, whatever a member's pose says: the base game's Hero (its holder cannot
// play it), and every character in the pose of a member who only watches.
int mp_show_ai_only(int mode, int slot, int watching);
// Whether a player only watches, from their pose: they say so (`watching`), or the character they are at (party
// slot `slot`) is not among the characters they report holding. A watcher's place is the watched character's, so
// their pose never places a body and is never drawn as a figure.
int mp_pose_watches(const MpPose *pose, int slot);
// While the member is near but their pose has no place for the character: 1 to keep the body standing where it was
// last seen. Without end for a pause, a lesson card or a battle start; MP_SHOW_SCENE_MS for a story scene of theirs.
enum { MP_SHOW_SCENE_MS = 30000 };
int mp_show_waits(int scene, uint64_t waited_ms);
// Whether a member's pose gives this game the health of the characters that member holds: on the same map and out of
// a story scene of theirs, near or far. Near (mp_show_near), the pose also moves the character. Farther than
// MP_SHOW_LEAVE_M, this game's AI moves it with this game's party, and its HP and maximum stay the holder's. A
// character that fell on its holder's game is down here too, and one standing there does not fall here.
int mp_mate_health_given(uint32_t my_map, const MpPose *pose);
static inline int mp_show_follows(const MpShow *s) { return s->state == MP_SHOW_PEER_IN || s->state == MP_SHOW_PEER; }
static inline int mp_show_fading(const MpShow *s) { return s->state != MP_SHOW_AI && s->state != MP_SHOW_PEER; }

// ---- why a party member's character is drawn translucent (mp_party.c, pure; mp_combat.c, fade_audit). XC3 draws an
// entity at the product of its FadeComponent's six channels (main+0xb0db70; the second counts only with flag bit 2),
// but only hands that product to the model when a channel is set through the game (main+0xbab228 tells the entity,
// which gives the model the product: main+0xb1c24c, main+0xbb0410). A hand-over fade of ours uses MP_FADE_OURS.
enum { MP_FADE_CHANNELS = 6, MP_FADE_OURS = 4, MP_FADE_HELD_MS = 2000, MP_FADE_LOG_MS = 10000 };
enum {
    MP_FADE_SOLID,       // drawn at full opacity
    MP_FADE_HANDOVER,    // a hand-over fade of ours (MpShow) runs: translucent on purpose
    MP_FADE_LEFT,        // our channel was left below 1 outside a hand-over
    MP_FADE_LATCHED,     // the channels say opaque, the model kept an older opacity: the game was not told of a change
    MP_FADE_GAME_ANIM,   // the game fades a channel of its own now
    MP_FADE_GAME_HIDES,  // a channel of the game's is at 0: the game hides the body
    MP_FADE_GAME_HELD,   // a channel of the game's holds a value between 0 and 1 without a fade running
};
float mp_fade_alpha(const float ch[MP_FADE_CHANNELS], uint32_t flags);
// `model`: the opacity the model was last given, negative when unknown. `animating`: one bit per channel the game
// fades now. `handover`: a hand-over of ours fades this body. *channel is the channel to blame, -1 for none.
int mp_fade_why(const float ch[MP_FADE_CHANNELS], uint32_t flags, uint8_t animating, float model, int handover, int *channel);
const char *mp_fade_why_text(int why);
// At most one line per `period_ms` for a subject: 1 when one is due now, which *last_ns then records.
int mp_log_due(uint64_t *last_ns, uint64_t now_ns, uint64_t period_ms);

// ---- who counts as a member of this party, held over a short gap of the roster (mp_party.c, pure). The roster (an
// MP_PARTY message) is empty or without a member for a moment while a map loads, the game starts or the party is sent
// again; a player who was in it MP_MEMBER_HOLD_MS ago still counts as a member, so their figure is never drawn as an
// outsider's (translucent, GHOST) in that gap, nor their enemies as watched ones.
enum { MP_MEMBER_HOLD_MS = 5000 };
typedef struct { char name[MP_PLAYERS][MP_NAME]; uint64_t seen_ns[MP_PLAYERS]; } MpMemberHold;
void mp_member_hold_see(MpMemberHold *h, const MpParty *party, const char *me, uint64_t now_ns);   // once a tick
// 1: `name` is in the roster now; 2: only held (it was within MP_MEMBER_HOLD_MS); 0: not a member.
int mp_member_held(const MpMemberHold *h, const MpParty *party, const char *name, uint64_t now_ns);

// The bodies moved in one frame and who moves each, to prove that no body has two movers (mp_party.c, pure).
enum { MP_CLAIMS = 48 };
typedef struct { int n; uint32_t body[MP_CLAIMS]; char who[MP_CLAIMS][MP_NAME]; } MpClaims;
// `who` moves `body` this frame: NULL when nobody else does, else the name of the one who already moves it.
const char *mp_claim(MpClaims *claims, uint32_t body, const char *who);

// ---- which of a spawn point's enemies an enemy is (mp_party.c, pure; mp_game.c, mp_enemies). Games name an enemy by
// its type, its home (spawn point) and its ordinal ("nth") among the enemies of that type whose homes lie within
// MP_FOE_HOME_M of its own (summed over the three axes, as mp_apart), as a story battle's pair of one type shares one
// spawn point. Every game must give one
// enemy the same ordinal. Counting the enemies listed before it did not do that: once the first of a pair was gone
// from one game's list, that game called the second one 0 while the others still called it 1. A defeat, a hit or a
// copy then named the wrong enemy. In run cont38 (story 1076, two t616) the copy of Ann's enemy came back as a new
// story enemy on Bea's and Cal's games, and they fought it 20 s after Ann's game had won. So an enemy keeps the
// ordinal it was given while it lives (`kept[i]`, -1 for an enemy seen for the first time now). A new enemy takes the
// lowest ordinal that no other enemy of its group holds, which in a fresh list is the count of those before it.
#define MP_FOE_HOME_M 1.0f
typedef struct { uint32_t type; float home[3]; } MpFoeKey;
void mp_foe_ordinals(const MpFoeKey *foes, const int *kept, int n, uint8_t *out);

// ---- which game runs an enemy that several games have in battle (mp_party.c, pure; mp_combat.c, mp_fight_together).
// One game runs the enemy (its HP, its attacks, its defeat) and the others follow it. The game that had the enemy first
// keeps running it, and a game that gets it later follows, whatever the names. A game whose member plays a character
// ranks before one whose member only watches (a member the roster gives no character; a game outside the party ranks
// as one that plays), and then the lower name ranks first. A watcher's game is no fight source for the others (mp_game.c,
// peers_update), so the enemies it runs never reached their battles: in run cont39 (story 1076) two t612 that joined
// Ann's battle late were run by Dee's game, which only watched, and Bea's and Cal's games never fought them. So a game
// whose member plays takes over an enemy a watcher's game runs as soon as it has the enemy in battle.
// `plays`: 1 when the game's member plays a character. <0: `a` ranks first.
int mp_foe_runner_cmp(const char *a, int a_plays, const char *b, int b_plays);
// 1 when this game runs the enemy now, 0 when it follows `runner`'s game (the first-ranked other game that runs it; NULL
// for none). `ran`: this game ran it last tick.
int mp_foe_runs_here(const char *me, int me_plays, int ran, const char *runner, int runner_plays);

// ---- character builds while a party forms, and the Arts a build gives (mp_party.c, pure; used by mp_sync.c)
// While members join and trade, a character can change hands several times within a second. A holder's build is
// written over this game's record of the character, and a watcher's game hands the character it controls to its
// holder, only once the holder (or the lack of a character) has stayed the same for MP_BUILD_SETTLE_MS.
enum { MP_BUILD_SETTLE_MS = 1500 };
typedef struct { char holder[MP_CHARS][MP_NAME]; uint64_t since_ns[MP_CHARS]; } MpBuildGate;
// One tick for party slot `slot` on member `me`'s game (-1 outside the party): 1 when another member holds the
// character and has held it for MP_BUILD_SETTLE_MS, so their build may be applied. 0 for a character this member
// holds, one nobody holds, and a holder that just changed.
int mp_build_gate(MpBuildGate *gate, const MpParty *p, int me, int slot, uint64_t now_ns);
// One tick: `none` is 1 while the roster leaves this member no character to play. 1 once that has lasted
// MP_BUILD_SETTLE_MS: the member is a watcher. *since_ns is the caller's, 0 at the start.
int mp_watch_settled(uint64_t *since_ns, int none, uint64_t now_ns);
// The Hero lock. On a base-game party game whose Hero slot another member holds, the runtime answers the game's
// IsHeroSwapLocked (main+0x310c00) with 1 (world.c hero_lock_hook), so this player cannot put another Hero in the
// party: the holder chooses it. The game's check of whether a Hero is available (main+0x639374) asks the same lock,
// and with the lock on it calls every Hero this game has unlocked unavailable, also the one already in the party. A
// discussion that needs the party's Hero (FLD_InfoList's Hero column) then shows "The specified Hero is not available
// for this discussion." (menu.bdat camp messages, row 52; main+0x8f6cbc), as at Colony Gamma's "Request from Teach"
// (row 37, quest 253) on Ann's game in run cont416 with Dee's Teach in the party. Returns 1 when the lock stands for
// Hero `asked` in that check: 0 only for the Hero in this game's party (`party_hero`, chr id, 0 for none) that is also
// the holder's (`holders_hero`, the chr of the holder's build applied here, 0 while none has been applied), which the
// single-player game counts as available with no lock to say otherwise.
int mp_hero_lock_holds(int asked, int party_hero, int holders_hero);
// The Arts the game puts on a character's palette from its PcRecord (main+0x1fd8a0 reads them at the character's
// battle start): of the class in use (u8 at +8, entry of 0xc0 bytes), the Talent Art (u16 at entry +0x28, palette
// slot 15) and six Arts (u16 at entry +0x2c, 4 apart, palette slots 0..5). Writes the ids that are set (not 0 or
// 0xffff) to `arts` and returns their number; 0 for a record without a class.
enum { MP_PALETTE_SLOTS = 16, MP_BUILD_ARTS = 7 };
int mp_build_arts(const uint8_t *rec, uint16_t arts[MP_BUILD_ARTS]);
// The look at the end of a character's record: 14 bytes from +0x30f0 (flags, the outfit at +0x30f4, the class whose
// look is shown at +0x30f6, and more). One byte among them, +0x30fc, is no part of a build: the character's dirt, 0 to
// 100. A component of every party character's entity changes it as the character moves on some grounds, swims or
// stands in the rain, and writes it into the record of the character it belongs to (its update main+0xb9b210, its
// setter main+0xb9b5dc; main+0xb9b148 starts it from the record). Each game runs it for its own copy of every party
// character, also one another member holds, and so does the holder's game: in run cont41 the holders' games sent a new
// build at each change, every other game rebuilt the character's model for it, and each game's own change was taken for
// a menu edit after each of Ann's 69 camp visits ("dropped (the outfit)", 59 times in 40 minutes). A build carries no
// dirt and leaves the record's own (mp_sync.c, mp_builds_share).
enum { MP_BUILD_LOOK = 0x30f0, MP_BUILD_LOOK_BYTES = 0x0e, MP_BUILD_DIRT = 0x30fc };
// Whether two records show a character differently: the class in use (u8 at +8) or the look, its dirt left out.
int mp_build_look_differs(const uint8_t *a, const uint8_t *b);
// What this game changed on the record of a character another member holds: `put` is the build last written over the
// record, `now` the record when a menu or a scene let go of the game. The menus edit such a record like any other (a
// lesson such as 23, the class change, runs on one game and has its player change classes there); mp_builds_share
// writes the holder's build over it again and names what it dropped. Bits: the class in use (u8 at +8), the Arts of
// that class (mp_build_arts), the outfit (the look, MP_BUILD_LOOK, but its dirt), and the rest of the 64 class entries
// (0xc0 bytes each from +0x10: skills, gems, accessories and the class's progress; the entries' heap cache pointers at
// +0x88 and +0x90 are the game's own and left out).
enum { MP_EDIT_CLASS = 1, MP_EDIT_ARTS = 2, MP_EDIT_OUTFIT = 4, MP_EDIT_CLASSES = 8 };
unsigned mp_build_edits(const uint8_t *put, const uint8_t *now);
// The first byte of the look (MP_BUILD_LOOK, its dirt left out) at which two records differ, -1 for none.
int mp_build_look_byte(const uint8_t *a, const uint8_t *b);
// A live palette (the art id of each of its MP_PALETTE_SLOTS slots) against the Arts of the build it was made from.
enum { MP_PALETTE_OK, MP_PALETTE_EMPTY, MP_PALETTE_DIFFERS };
int mp_palette_check(const uint16_t *arts, int n, const uint16_t live[MP_PALETTE_SLOTS]);
// What to do about an empty palette in a battle. The game fills the palette itself when it sets the character up for
// the battle, which is when the character joins the fight and not when the battle begins: until then (`set_up` 0 and
// `drawn` not 1: no weapon out) an empty palette is the normal state and is left alone. One that is still empty
// MP_PALETTE_GRACE_MS after the game set the character up, or after the weapon came out without a set-up (a
// character another member's pose moves), is a gap the game will not close: built from the record by the caller.
// `since_ns` is the slot's own memory between calls, 0 at the start of a battle.
enum { MP_EMPTY_LEAVE, MP_EMPTY_WATCH, MP_EMPTY_BUILD };
#define MP_PALETTE_GRACE_MS 500
int mp_palette_empty(int set_up, int drawn, uint64_t *since_ns, uint64_t now_ns);
// The HP floor of a character another member holds. The game's own HP step never takes a character below the
// floor kept next to its HP (a script's "cannot fall below" value). While a member's pose gives the character's HP
// here, the floor is that HP, so a hit this game's own battle lands on its copy takes nothing off: the holder's
// game alone decides what the character loses and when it falls. mp_hp_hold returns the floor to write, given the
// floor read now and the holder's HP; a floor read that is not the one written last is the game's own (a lesson set
// or lifted it) and is remembered, never lowered, and given back by mp_hp_release (1 with the value to write back
// when the floor is still ours, 0 when there is nothing to undo).
typedef struct {
    int32_t ours, games;
    uint8_t held;
} MpHpHold;
int32_t mp_hp_hold(MpHpHold *h, int32_t floor_read, uint32_t holder_hp);
int mp_hp_release(MpHpHold *h, int32_t floor_read, int32_t *restore);

static inline int mp_pose_form(int slot, const MpPose *pose) {
    if ((unsigned)slot >= 6) return 0;
    int pair = pose->fused & (3u << (slot & ~1));
    return !pair ? 0 : pair == (1 << slot) ? 1 + ((pose->fused_forms >> (slot / 2)) & 1) : -1;
}
enum {
    MP_POSE_BATTLE = 1, MP_POSE_CHAIN = 2, MP_POSE_CLOCK = 4, MP_POSE_PAUSED = 8,
    MP_POSE_HAS_HEALED = 16, MP_POSE_HAS_CHAIN = 32, MP_POSE_HAS_EVENT = 64, MP_POSE_DRAWN = 128,
};
// Only the starter advertises a join offer. Joined players also publish their live native phase.
static inline int mp_pose_in_chain(const MpPose *pose) {
    return (pose->flags & MP_POSE_CHAIN) || (pose->chain_session && pose->chain_phase && pose->chain_phase < 204);
}
void mp_pose_put(MpOut *o, const MpPose *p);
int mp_pose_get(MpPose *p, MpIn *in);   // 1 when well formed; reads the rest of the body
int mp_pose_jumped(const MpPose *before, const MpPose *after);
int mp_pose_needs_keyframe(const MpPose *baseline, const MpPose *sample);
int mp_pose_keep_motion(MpPose *full, const MpPose *current); // a delayed TCP pose still supplies all reliable state
void mp_motion_put(MpOut *o, const MpPose *p);
int mp_motion_get(MpPose *p, MpIn *in); // overlay newer motion from the same reliable baseline
typedef struct {
    struct { uint64_t rtt_ns; uint32_t offset_ms; } samples[8];
    uint32_t offset_ms;
    uint8_t next, count;
} MpClock;
void mp_clock_sample(MpClock *clock, uint64_t sent_ns, uint32_t relay_ms, uint64_t received_ns);
uint64_t mp_clock_capture(const MpClock *clock, const MpPose *pose, uint32_t sample_ms, uint64_t received_ns);
enum { MP_MOTION_MAX = 35 + 25 * MP_CHARS + 24 * MP_FOES };
typedef struct { uint8_t bytes[MP_MOTION_MAX]; uint16_t size; uint32_t baseline, sample_ms; uint64_t received_ns; } MpPendingMotion;
void mp_motion_defer(MpPendingMotion *pending, const MpPose *current, MpIn in, uint64_t received_ns);
int mp_motion_resume(MpPendingMotion *pending, const MpPose *full, MpIn *in);

// ---- client (mp_client.c): the game's connection to the relay. Callers on any thread never wait on the network.
enum { MP_LINK_TRYING = 1, MP_LINK_UP, MP_LINK_REJECTED };   // MpView.link / MpStatus.link; 0 multiplayer off
#define MP_PEER_NS 8000000000ull
enum { MP_SEEN = 32 };                                       // at most this many online players and peers are shown
typedef struct { char name[MP_NAME]; MpPose pose; uint64_t ns, sample_ns, event_at, state_ns; } MpPeer;
typedef struct { char name[MP_NAME]; uint32_t map, event; uint64_t started, ns; } MpStorySkip;
typedef struct {
    int link, mode, busy;
    char name[MP_NAME];
    char note[96];                                        // the relay's last refusal or rejection, "" none
    uint64_t note_ns;
    int online_n;
    struct { char name[MP_NAME]; uint8_t mode, in_party; } online[MP_SEEN];
    MpParty party;                                        // n = 0: not in one
    char invited_by[MP_NAME];                             // "" none
    char offer_from[MP_NAME];                             // a trade asked of this player, "" none
    int offer_want, offer_give;
} MpStatus;
typedef struct {
    int link;
    char note[96];                                        // the relay's last refusal or rejection, "" none
    int online_n;
    struct { char name[MP_NAME]; uint8_t mode, in_party; } online[MP_SEEN];
    MpParty party;                                        // n = 0: not in one
    char invited_by[MP_NAME];                             // "" none
    char offer_from[MP_NAME];                             // a trade asked of this player, "" none
    int offer_want, offer_give;
    MpStorySkip skipped[MP_STORY_RING];                    // completed party skips, including across map loads
    int peers_n;                                          // players on this map, by their last pose
    MpPeer peers[MP_SEEN];
} MpView;
void mp_client_set_game(uint16_t game_ver, uint32_t aoc_mask);   // before mp_client_start (defaults: 300, 0)
int mp_client_start(void);                   // from the mp_* settings; 0 when multiplayer is off
int mp_client_connect(const char *name, const char *server, uint16_t port, const char *password, int host);
void mp_client_disconnect(void);
uint32_t mp_client_gen(void);                // increments on every connect/disconnect
int mp_client_active(void);                  // fast lock-free check: MP_LINK_* when active, 0 when off
const char *mp_client_name(void);            // this player's name as sent to the relay (at most MP_NAME - 1 bytes)
void mp_client_mode(int mode);               // MP_MODE_BASE or MP_MODE_FR; reconnects when changed
void mp_client_status(MpStatus *s);          // lightweight view for the menu and HUD (no peers[])
void mp_client_view(MpView *v);
void mp_client_send(int type, const MpOut *body);   // MP_INVITE, MP_ACCEPT, MP_LEAVE, MP_TRADE, MP_TRADE_OK (body may be NULL)
void mp_client_send_name(int type, const char *who);
void mp_client_send_trade(int type, const char *from, int want, int give);   // from NULL for MP_TRADE
void mp_client_send_item(uint8_t kind, uint16_t item_id, uint32_t count);    // duplicates a pickup to party members
int mp_client_item_take(MpItem *out);                                        // 1 with next received party pickup
void mp_client_dismiss_note(void);
void mp_client_pose(const MpPose *p);        // publish changes immediately; idle poses every 250 ms
void mp_client_chain_pick(uint32_t session, uint8_t round, uint8_t ordinal, const MpPick *pick);
void mp_client_chain_grade(uint32_t session, uint8_t round, uint8_t ordinal, uint32_t score);
int mp_client_chain_finisher(uint32_t session, uint8_t round, uint8_t ordinal);
void mp_client_commit_action(uint32_t map, int index, int enemy, const MpBattleAction *action, int form);
int mp_client_read_action(const char *owner, uint32_t map, uint32_t baseline, int index, int enemy, uint32_t *seen, MpBattleAction *action, int form);
void mp_client_stage_pose(const MpPose *p);             // combat hooks update this frame while the game simulates it
void mp_client_finish_pose(const MpPose *motion);       // publish final transforms; NULL keeps the staged motion
void mp_client_foe_hit(uint32_t map, int index, const MpFoe *hit);
void mp_client_support(uint32_t map, void (*read_support)(MpPose *));
void mp_client_build(int slot, int chr_id, const uint8_t *rec, int again);   // this player's record of a character they hold
int mp_client_build_take(int slot, const char *owner, uint8_t *chr_id, uint8_t *rec);
void mp_client_build_rearm(void);                               // re-delivers cached member builds (after a load/restore)
void mp_client_state(int current, int in_battle, int has);   // has: bit per character this game's party has now

// ---- game side (mp_game.c, mp_combat.c, mp_sync.c): UI bridge & combat/input state.
enum { MP_SW_OTHER, MP_SW_INTERLINK, MP_SW_DOWN };          // MpSwitch.reason
typedef struct { int mode, reason; int8_t was, now; char holder[MP_NAME]; } MpSwitch;   // characters as party slots
int mp_game_switched(MpSwitch *out);          // 1 while the notice of the last auto-switch shows
int mp_game_last_swap(MpSwitch *out);         // 1 when the last reassignment swap is still available in the Online tab
int mp_game_can_follow(char name[MP_NAME]);   // 1: this player can follow the party's leader, named, to their map
void mp_game_follow(void);                    // follows them there at the next tick
void mp_game_watch(void);                     // a member watching cycles to the next character
int mp_game_spectating(void);                 // 1 when this player currently holds no playable character (watching)
int mp_game_in_party_battle(void);            // 1 while in a party battle (suppresses combat pause & background focus loss)
int mp_game_chain_hud(int *seconds_out, int *my_turn_out, char picker[MP_NAME]);   // 1 while choosing in a party chain attack
int mp_game_story_wait(void);                                 // 1 while waiting for party members in an event
typedef struct {
    uint32_t handle, hp, max_hp;
    uint8_t level, enraged, elite, is_target, effect_count;
    struct { uint8_t icon; uint16_t remaining; } effects[MP_NATIVE_STATUS_SLOTS + 2]; // native slots, one reaction and rage/calm
    char name[64];
} MpFoeHud;
int mp_game_foes_hud(MpFoeHud out[MP_FOES]);       // active combat enemies for the clickable target list (solo & MP)
int mp_game_foes_hud_count(void);                  // fast lock-free count
void mp_game_target_request(uint32_t handle);      // queues native combat target switch on main thread

// ---- relay (mp_relay.c)
int mp_relay_start(uint16_t port, const char *password);   // listens and serves on threads of its own; 0 on failure
void mp_relay_stop(void);                                   // stops the embedded relay and disconnects its clients
int mp_relay_main(void);                                    // --relay: mp_port, mp_password; runs until killed
