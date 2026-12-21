// The game world as the runtime sees it (world.c) and the code the world tick runs.
#pragma once
#include <stdint.h>

#include "cpu.h"

uint64_t world_rd64(uint64_t a);                       // safe 8-byte guest read (0 on unmapped/NULL)
void world_init(void);                                 // registers the tick hook; before hostfn_seal
const uint8_t *world_state(Cpu *c, uint64_t self);     // the world's state block, NULL before the world exists
int world_loaded(const uint8_t *st);                   // the world is there: not the title, not a load
int world_paused(const uint8_t *st);                   // world is loaded, but paused in menu/tutorial/field pause
int world_fr(const uint8_t *st);                       // 1 in Future Redeemed, 0 in Base game
int world_shown(void);                                 // the field was drawn since the first load
uint32_t world_event(void);                            // the story event playing, 0 none
// One of the event system's players. kind is the event file's own (2: a movie "ev", 3: a field scene "fev" or "...f",
// 4: a talk "tlk" or "...t"). standby: loaded and waiting for its
// trigger. started: its loop has taken the camera and the characters. primary: the one event the system treats as playing.
typedef struct {
    char name[64];
    uint32_t kind;
    uint8_t standby, started, primary;
} WorldEventPlayer;
#define WORLD_EVENT_PLAYERS 8
int world_event_players(uint64_t self, WorldEventPlayer *out, int max);    // fills out, returns how many
int world_staged(uint64_t self, const uint8_t *state);  // a scene or a lesson holds the field; not an event on standby
int world_camera_xz(uint64_t self, float right[2], float fwd[2]);    // 1: unit XZ right and forward camera vectors

// Run by the world tick, once a frame on the main thread; self: the tick's object.
void tour_tick(Cpu *c, uint64_t self);                 // tour.c
void world_jump(Cpu *c, uint64_t self, uint32_t map, uint32_t formation);   // tour.c: Skip Travel to a landmark
void mp_game_init(void);                               // mp_game.c: joins the relay; at boot
void mp_game_tick(Cpu *c, uint64_t self);              // mp_game.c
void mp_game_motion_ready(Cpu *c);
void mp_game_chain_score(Cpu *c);
void mp_game_chain_rating(Cpu *c);
void mp_game_chain_ratio(Cpu *c);
void mp_game_chain_reactivation(Cpu *c);
void mp_game_chain_pair_close(Cpu *c);
void mp_game_chain_pair_exit(Cpu *c);
void mp_game_chain_pair_target(Cpu *c);
void mp_game_chain_pair_available(Cpu *c);
void mp_game_chain_pair_order(Cpu *c);
void mp_game_chain_result(Cpu *c);
void mp_game_chain_tp(Cpu *c);
void mp_game_chain_grade(Cpu *c);
void mp_game_chain_order_tp(Cpu *c);
void mp_game_chain_art_tp(Cpu *c);
void mp_game_chain_damage(Cpu *c);
void mp_game_chain_timer(Cpu *c);
void mp_game_chain_check(Cpu *c);
void mp_game_chain_finisher(Cpu *c);
void mp_game_chain_art_pick(Cpu *c);
void mp_game_chain_height(Cpu *c);
void mp_game_chain_orders(Cpu *c);
void mp_game_chain_order_selected(Cpu *c);
void mp_game_chain_intro(Cpu *c);
void mp_game_chain_add_fighter(Cpu *c);
int mp_game_hit(uint64_t target_actor, uint64_t hit);  // mp_combat.c: 1 when a hit is to be dropped
void mp_game_hit_after(Cpu *c, uint64_t target_actor, uint64_t hit, uint64_t result);   // mp_combat.c: post-applyHit hook
const float *mp_game_lead(uint64_t body);              // mp_combat.c: zero push while another player holds the character, else NULL
void mp_game_save(int begin);                          // mp_sync.c: 1 before saving from game data, 0 after
void mp_game_reward(int begin);                        // mp_sync.c: 1 before EXP/CP/Bonus EXP grant, 0 after
int mp_game_hero_locked(void);                         // mp_sync.c: 1 when another member owns Hero slot 6
int mp_game_hero_locked_for(int chr);                  // mp_sync.c: the same, asked about one Hero (mp_hero_lock_holds)
void mp_game_item_picked(uint8_t kind, uint16_t item_id, uint32_t count);   // mp_sync.c: broadcast world pickup
int mp_game_in_party_battle(void);                     // mp_game.c: 1 when currently in a shared party battle
int mp_game_decide_action(Cpu *c, uint64_t actor);     // mp_combat.c: 1 when remote mate's battle action was driven
uint64_t mp_game_find_crafted(uint64_t handle_u48);    // mp_sync.c: CraftData* for remote peer's crafted accessory, else 0
void mp_game_status_added(uint64_t actor, uint32_t row, uint32_t applier_idx);   // mp_combat.c: post-onStatusAdded hook
int mp_game_add_aggro_drop(uint64_t req_ptr);          // mp_combat.c: 1 to suppress remote-slot aggro broadcast on owner
