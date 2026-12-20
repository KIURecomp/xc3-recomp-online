// Internal shared definitions for the multiplayer game side (mp_game.c, mp_combat.c, mp_sync.c).
// Addresses are XC3 3.0.0 main offsets (recomp/patches-upd.txt holds the hook sites).
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "cfg.h"
#include "cpu.h"
#include "mp.h"
#include "mp_motion.h"

#define TAG_RANGE        MP_SHOW_LEAVE_M   // metres: farther players get no stand-in, name tag or combat sync
#define FOE_RANGE         50.0f   // metres: spawn missing party enemies within this range
#define JOIN_FIGHT_RANGE  35.0f   // metres: out-of-combat party members only join ally fights within leash range
#define LURE_RANGE   150.0f   // metres: enemies XC3_MP_LURE pulls in
#define GHOST        0.5f     // watched enemy opacity
#define WEATHER_HOLD 60.0f    // seconds: push back a party member's own weather roll
#define CLOCK_SLACK  2        // minutes: ignore clock drift within this threshold

#define SEC_NS       1000000000ull
#define FOLLOW_WAIT  (30 * SEC_NS)   // cooldown after Skip Travel
#define WIPE_WAIT    (20 * SEC_NS)   // after a party wipe before following leader
#define SWITCH_WAIT  (2 * SEC_NS)    // cooldown between identical character-switch retries
#define NOTICE_NS    (6 * SEC_NS)    // how long a character-switch notice stays on screen
#define PICK_AUTO_NS (MP_PICK_SECONDS * SEC_NS)
#define EVENT_WAIT_NS (60 * SEC_NS)  // max wait for party members still in a shared story event

// XC3 3.0.0 main offsets: systems, functions, component types and vtables.
#define SYS_PARTY        0x1b51838ull   // GOT slot int -> party (+0x40 - 8: count +0xaf0, cur +0x54, records +0x70 step 0xc0)
#define SYS_DATA         0x1b4e508ull   // GOT slot int -> game data (party ids +0xf328, flags +0x1708..+0xf320, tables +0x23a000)
#define SYS_ENTITIES     0x1b51840ull   // GOT slot int -> entity manager (kind lists at +0x98 + kind*0x18)
#define SYS_MENU         0x1b51868ull   // GOT slot int -> MenuManager (+0x48 -> MenuResourceMgr)
#define SYS_EVENTS       0x1b4fbc0ull
#define SYS_TUTORIAL     0x1b51890ull
#define FN_LAY_LOAD      0x64e9d0ull    // MenuResourceMgr::load(mgr, layout_id) -> x8=LayResource*
#define FN_LAY_CLONE     0xe784f8ull    // LayResource::clone(res) -> x8=ml::LayObj*
#define FN_LAY_RES_REL   0xe78534ull    // LayResource::release(res)
#define FN_PART_INIT     0x616014ull    // MenuLayoutPartRef::init(out, obj, part_id, path)
#define FN_PART_CHILD    0x6161d0ull    // MenuLayoutPartRef::find(parent, path) -> x8=MenuLayoutPartRef
#define FN_PART_VIS      0x6164c8ull    // MenuLayoutPartRef::setVisible(ref, vis)
#define FN_PART_CVIS     0x616514ull    // MenuLayoutPartRef::setChildVisible(ref, path, vis)
#define FN_PART_TEXT     0x616670ull    // MenuLayoutPartRef::setTextUtf8(ref, path, utf8)
#define FN_PART_RECT     0x6163b8ull    // find a named layout rectangle
#define FN_GET_PART      0x616458ull    // resolve a MenuLayoutPartRef to its LayParts
#define FN_PART_SCALE    0x10177a0ull   // LayParts scale on the active layout bank
#define FN_RECT_TEXT     0xe6fc80ull    // rectangle's native text object
#define FN_TEXT_WIDTH    0xe72e10ull    // laid-out line width at its current font size
#define FN_PART_ANIM     0x616b70ull    // MenuLayoutPartRef::playAnim(ref, name)
#define FN_PART_POS      0x617574ull    // MenuLayoutPartRef::setPos(ref, v0=x, v1=y)
#define FN_HEAD_POSITION 0x18b8e0ull    // world, entity handle, vec3 out; resolves the animated J_head joint
#define FN_WORLD_PROJ    0x2433a8ull    // project world vec3 -> 1280x720 canvas vec3 (out, world, pos)
#define FN_REBUILD_ENH   0x1f7938ull    // BattleStatusHolder::rebuildEnhances(st, force)
#define FN_PALETTE_BUILD 0x1fd8a0ull    // a character's status holder (st): clears its palette and fills it from the PcRecord; vtable +0x570
#define FN_FIND_CRAFTED  0x2ec8d0ull    // ItemBox::findCrafted(box, handle_u48) -> CraftData*
#define FN_CLASS_DUAL    0x2f52ccull    // 1 when class_id uses PcRecord+0x09 secondary class slot
#define FN_LEAD          0xd64438ull    // switch controlled character on field (world, handle)
#define FN_CONTROLLED    0xbfa414ull    // handle of the character FN_LEAD switches away from (world): the field's own, not the party's lead
#define FN_SWITCH        0x19a514ull    // switch controlled character in battle (battle, handle, 0, 0)
#define FN_ENTITY        0xbd3cccull    // resolve handle -> entity (&out, world, handle)
#define FN_COMPONENT     0x4232cull     // get component by type (entity, type)
#define FN_SPAWN         0xbd78bcull    // spawn bare model entity (world, &{row, scale, 0, 0})
#define FN_SPAWN_ENEMY   0xbd72ecull    // spawn FLD_EnemyData entity/enemy (world, spec)
#define FN_ALLOC         0x3d1acull     // heap allocator getter (tag=4)
#define FN_OBJ           0xbfa1c4ull    // resolve entity handle -> object (world, handle)
#define FN_PC_MODEL      0xd09d74ull    // build PC/Hero visual model (world, flag, chr_id, 0, 1)
#define FN_PC_SWAP       0xbcf3fcull    // swap PC/Hero visual model (obj, 1, model_h, 1, 0)
#define FN_MODEL_STATE   0xd6496cull    // finalize swapped model state (world, model_h, 9)
#define FN_MEM_ALLOC     0x3d250ull     // heap allocate (size, alloc, align, tag_str, 0)
#define FN_TASK_SYS      0xe8a264ull    // field task system getter (&world)
#define FN_TASK_MGR      0xd22104ull    // party task manager getter (task_sys)
#define FN_REBUILD_NEW   0xd1f0c8ull    // construct Party Rebuild Task (task, &param)
#define FN_TASK_ATTACH   0xd32af0ull    // attach task to manager (mgr, task)
#define FN_TASK_PREP     0xd32b20ull    // prepare manager bucket (mgr)
#define FN_LIST_APPEND   0xe94278ull    // append intrusive node to bucket (task+8, bucket)
#define VEC3_ZERO_PTR    0x1b490f8ull   // GOT pointer to default Vec3(0,0,0) for RebuildParam
#define STR_TASK_TAG     0x14c7b36ull   // allocator tag string for Party Rebuild Task
#define FN_SET_LEVEL     0xbb8b4cull    // deterministically set enemy level & recompute stats (side, level)
#define FN_ENTITY_ACTIVE 0x46bf0ull     // activate spawned entity components (entity, on)
#define FN_MESH_SHOW     0x1cc40ull     // toggle model mesh visibility (mesh, visible)
#define FN_BEH_ENABLE    0xb44248ull    // enable/disable character behavior transform (beh, on)
#define FN_AI_INIT       0xb297ccull    // initialize EnemyAI battle side bindings (ai)
#define FN_AI_READY      0xb2c608ull    // enter EnemyAI active field state (ai)
#define FN_LOOT_SPAWN    0xbd7e5cull    // spawn one resolved item or gold orb (world, spec)
#define FN_ITEM_BOX      0x2fb844ull    // ItemBox getter (world)
#define FN_ADD_ITEM      0x2ec1b8ull    // add item to ItemBox (box, id, count, notify_mode, is_alt)
#define FN_ADD_MONEY     0x2fa708ull    // add gold to SYS_DATA (world, amount, reason)
#define FN_GOLD_TOAST    0x52fd08ull    // show right-side gold pickup toast (world, amount)
#define FN_ADD_FR_CYL    0x308af4ull    // add FR ether cylinders (world, count)
#define FN_MOT_HASH      0xb07650ull    // active layer state Murmur3_32 hash (motion_comp, layer)
#define FN_MOT_TIME      0xb07964ull    // active layer playback time in v0 (motion_comp, layer)
#define FN_MOT_SEEK      0xb0793cull    // seek layer playback time (motion_comp, layer, v0=time)
#define FN_MOT_END       0xb079e4ull    // upper time bound of the active single clip, zero for blend graphs
#define FN_MOT_LOOP      0xb077e4ull    // clip uses either looping flag in its active state
#define FN_MOT_RATE      0xb07a58ull    // set layer playback multiplier, including the outgoing blend
#define FN_MOT_PLAY      0xb075f8ull    // play state by PlayReq hash (motion_comp, &PlayReq, layer)
#define FN_MOT_PARAM_GET 0xb08690ull    // read AnmParam float (motion_comp, idx, &out)
#define FN_MOT_PARAM_SET 0xb086c8ull    // override AnmParam float (motion_comp, idx, v0=val)
#define FN_MOT_PARAM_CLR 0xb086d8ull    // clear AnmParam override (motion_comp, idx)
#define FN_DRAWN_SET     0xb73764ull    // set weapon drawn/sheathed battle stance (beh, drawn)
#define FN_WEAPON_ATTACH 0xb7351cull    // attach/refresh weapon visual for stance (beh, 1)
#define STR_C_DEFAULT    0x14c506eull   // "C_Default" string for PlayReq+0x00
#define FN_ALIVE         0xbf9f48ull    // entity handle still exists (world, handle)
#define FN_REMOVE        0xbda8e4ull    // destroy entity (world, handle)
#define FN_ACTOR         0x1f25acull    // battle actor for handle (actors, handle)
#define FN_LINK_OK       0x22d680ull    // interlink check (links, pair, actor, 0, 0, skip_input_checks)
#define FN_LINK_SWAP_OK  0x1ea368ull    // can the current Ouroboros body change form?
#define FN_LINK_SET_HEAT 0x22d1d4ull    // set normalized heat; max sets the native overheat state
#define FN_LINK_HOLD_HEAT 0x22dae8ull   // suspend local heat gain for four updates
#define FN_LINK_WARNING_BLOCK 0x223700ull // native battle event gate for the 90% heat warning
#define FN_ACTOR_EVENT   0x1b74e8ull
#define FN_CHAIN_ART_BUSY 0x2161c8ull
#define FN_CHAIN_FIGHTER 0x1eed58ull
#define FN_CHAIN_ACTOR_INDEX 0x1f3748ull
#define FN_CHAIN_BODY_INDEX 0x1f28c0ull
#define FN_CHAIN_SCORE   0x1b0460ull
#define FN_CHAIN_RATING  0x1accecull
#define FN_CHAIN_REACTIVATE 0x1add0cull
#define FN_CHAIN_OVERKILL 0x1b02a8ull
#define FN_CHAIN_SET_TP  0x51269cull
#define FN_CHAIN_GET_ART_TP 0x512900ull
#define FN_CHAIN_SET_ART_TP 0x512830ull
#define FN_CHAIN_DONE    0x1a9d08ull
#define FN_CHAIN         0x1aff8cull    // start chain attack (chain, target_handle, mode)
#define FN_AIL           0x1f9bc4ull    // apply timed status (v0..v2, status_holder, row, actor_idx, art)
#define FN_TUTORIALS     0xe8a57cull    // tutorial manager getter (&world)
#define FN_TUTORIAL      0xe6321cull    // show tutorial (manager, &id, &0, force)
// The character the open Characters menu is on (world), 0 when no such menu is open: it finds the menu manager's
// screen of that kind (main+0x547c7c) and reads its character (main+0xa03074). The character screens, the accessory
// screen among them (main+0x8619b8), take their character from it when they open.
#define FN_MENU_CHR      0x547bccull
#define FN_EVENTS        0xe8a3ccull    // event system getter (&world; queue at +0xb48: first +0x58, end +0x60)
#define FN_EVENT_NAME    0x34e28cull    // event name string (queued_event)
#define SYS_QUEST        0x1b51878ull   // GOT slot int -> quest manager (getter main+0xe8a45c)
#define FN_TASK_SET      0xcef23cull    // set a quest task's progress (task, &u32 value); 0xff = done
#define FN_TASK_LOG      0xcef340ull    // show the task's progress in the quest log (task, 0)
#define FN_PURPOSE_CHECK 0xce4fb4ull    // are the purpose's tasks done? (qm, entry, 0) -> 0 no, 1..6 yes; queues CallEvent
#define FN_PURPOSE_END   0xce519cull    // act on that result (qm, list, entry, code): flag the purpose, start the next
#define TAB_QST_LIST     0xdc           // ids of the BDAT tables the game keeps under SYS_DATA + 0x23a000
#define TAB_QST_PURPOSE  0xdd
#define TAB_QST_TASK     0xde
#define TAB_QST_TASK_GMK 0xe9          // QST_TaskGimmick: +4 the gimmick id (QST_Task slot type 9 names a row)
#define TAB_QST_TASK_COND 0xeb          // QST_TaskCondition (the table ids are places in the list of table names at main+0x14d2954)
#define TAB_FLD_COND_LIST 0x9b          // FLD_ConditionList
#define TAB_FLD_COND_QUEST 0x9d         // FLD_ConditionQuest
#define FN_ASK_NEW       0x3a5514ull    // init event request (ask[0x400])
#define FN_ASK_NAME      0x3a57a8ull    // set event request name (ask, name)
#define FN_ASK           0x3a47d0ull    // submit event request (events, ask)
#define FN_STORY         0x3037a8ull    // current scenario_flag (world)
#define SYS_GIMMICKS     0x1b51810ull   // GOT slot int -> GimmickManager (main+0xe8a3a8; its gimmick event manager at +0x688)
#define TAB_GMK_EVENT    0x10           // GMK_Event: +0 gimmick id, +6 Condition, +8 Target, +0xa EventID (main+0x49e0c0)
#define GMK_EVENT_VTABLE 0x1b52060ull   // GOT slot: the event gimmick class's vtable; an object points 16 bytes in
#define FN_GIMMICK_FIND  0x4baa24ull    // gimmick by its id (manager, id), as rematched graves are found
#define FN_GIMMICK_COND  0x4da1f4ull    // a gimmick's condition holder (gimmick + 0x30) holds now
#define FN_GIMMICK_EVENT 0x49e488ull    // an event gimmick starts its event: condition, access report, request to its manager
#define FN_GIMMICK_READY 0x4ae114ull    // the gimmick event manager may start a request: no other event, lesson or lock
#define FN_EVENT_FREE    0xd6896cull    // the world takes a field event now (world): no menu, lock or held state
#define FN_FIELD_FREE    0x1a08d8ull    // no battle, chain attack or interlink holds the field ()
#define FN_GIMMICK_HELD  0x4adc28ull    // the gimmick of the request the gimmick event manager holds, 0 for none (manager)
#define FN_STATE_HOLD    0x44d650ull    // sets or ends a hold on a world state bit (hold object, on): manager +0xac8
// Doors (the 'DOOR' gimmicks of a map's level file, main+0x469d6c): the GimmickManager keeps each loaded level at
// +0x60 + 8k (the u64 count at +0x260); a level's door group is at +0x240, and the group keeps its doors themselves,
// 0x190 bytes each, from +0x120 to +0x128 (main+0x46a414). A door: +0x20 bit 0 once set up, +0x18 its INFO record of
// the level file (+0xa its door flag index, 1 to 1000), +0x176 open (1) or shut (0), +0x180 its map object (0 while its
// model is not loaded: it cannot open then). Opening sets 1-bit game flag DOOR_FLAG_FIRST + the index (main+0x303cfc).
#define DOOR_VTABLE      0x1b51bb0ull   // GOT slot: the door class's vtable; a door points 16 bytes in
#define FN_DOOR_OPEN     0x468b44ull    // opens a door (door, bit 0 instant): its animation, its flag, its A prompt off
#define DOOR_FLAG_FIRST  10851          // + a door's flag index: its flag, in the FLAGS_1BIT numbering
#define FN_WEATHER       0x4510a4ull    // transition weather (weather_sys, &row)
#define FN_TARGET_SET    0xe8a5e8ull    // switch active combat target (world, target_handle)
#define FN_BATTLE_ENTRY  0xe68728ull    // request battle on the actor's native side (world, handle, on)
#define FN_ACTOR_REACT   0x1b38bcull    // BattleActor::applyReaction (actor, react 1..8, kb_lv, attacker, dir, exec_id, attr, force)
#define FN_REACT_POPUP   0x1db23cull    // show floating reaction text popup (actor, react 1..8, resisted, attacker_h, bucket, 0)
#define FN_REVIVE        0x1d2290ull    // native revive (target_actor, 0, 0, v0=hp_ratio)
#define FN_AIL_REMOVE    0x1f9224ull    // remove BTL_BuffDebuff row (status_holder, row_id 1..53, is_expire, notify_actor)
#define FN_AIL_CLEAR     0x1fb454ull    // dispel/cleanse categories (status_holder, cat_mask 6=debuff|dot 9=buff|hot, respect_nodispel)
#define FN_SHIELD_ABSORB 0x1fd3acull    // Armor Veil damage absorption (status_holder, dmg)
#define FN_ENRAGE_SET    0x206c18ull    // toggle enemy enrage (enemy_status, enable, rage_row)
#define ENEMY_ST_VTABLE  0x1aa8648ull   // enemy BattleStatusHolder vtable (enrage +0x1c7f bit 10, calm +0x1c1c)
#define MOTION_RDY_TYPE  0x1b4b760ull   // resource/motion readiness component (+0x12c != 4 before activating enemy)
#define TRANSFORM_TYPE   0x1b49da0ull   // component type: behavior/transform (virtual +0x108 -> pos +0x130, quat +0x140)
#define NODE_TYPE        0x1b492d8ull   // component type: scene node (+0x38 -> pos +0x40, quat +0x50, mat4 +0x60)
#define PHYS_TYPE        0x1b492e8ull   // component type: collision/physics (virtual +0x18 enables)
#define MESH_TYPE        0x1b495a8ull   // component type: model renderer (+0x48..+0x50 mesh pointer array)
#define BATTLER_TYPE     0x1b49e50ull   // component type: battler (v+0x80 -> side, v+0x38 -> stats: hp +0x14, max +0x98)
#define ENEMY_AI_TYPE    0x1b49e60ull   // component type: EnemyAI (v+0x18/v+0x88 enable, v+0x108 -> behavior)
#define MOTION_TYPE      0x1b4ac68ull   // component type: MotionComponent (ml::AnmController wrapper)
#define FADE_VTABLE      0x1b03240ull   // fade component: six opacity channels at +0x50, flags +0xe0 (mp.h, MP_FADE_*)
#define FN_FADE_SET      0xb0db60ull    // FadeComponent: channel w1 = s0, then tells its entity (main+0xbab228)
#define MODEL_TYPE       0x1b492d0ull   // component type: model (v+0x90 gives it the entity's opacity)
#define MODEL_ALPHA_SET  0xbb0410ull    // that v+0x90 of the model class: keeps the opacity at +0x58
#define ENEMY_AI_VTABLE  0x1b04590ull   // enemy AI state machine (base set-enabled at v+0x18)
#define PC_BEHAVIOR_VTABLE   0x1b05bb0ull   // a playable character's behaviour (motion state stack at +0x5f8)
#define HERO_BEHAVIOR_VTABLE 0x1b061b8ull   // the same for the class derived from it (the Hero)
#define SYS_TIME         0x1b4cb20ull   // main+0xe8a1b0, u16 hour and minute at +0x34
#define SYS_WEATHER      0x1b517f8ull   // main+0xe8a1d4, row +0xf58, easing +0x150, roll timer +0x178
#define LINKS            0x1b4c878ull   // interlinks array (3 pairs, stride 0xf0)
#define ACTORS           0x1b4c848ull   // active battle actors table
#define ARTS_TABLE       0x1b4c818ull   // Arts table object: records of 0x84 bytes from +8, id ranges at +0x95d20
#define ARTS_RECORDS     ((0x6ad54 - 8) / 0x84)   // records that fit before the table's second array
#define BATTLE           0x1b4c820ull   // battle object (gauge +0x4d4, in_chain +0x554)
#define CHAIN            0x1b4aa60ull   // chain attack object (phase +0x127, orders +0x9e, order_cur +0xdf, cursor +0x361)

enum {
    ENEMY_KIND = 5, ENEMY_MAX = 128, MODEL_TABLE = 0x5a, TABLES = 0x23a000, TABLES_MAX = 2048,
    FLAGS_1BIT = 0x1708, FLAG_VISITED = 17656, FLAGS_END = 0xf320,
    FLAGS_2BIT = 0x3700,   // the 2-bit game flags: a quest's state (0 not begun, 1 active, 2 done) at its QST_List FlagPrt
    QST_LIST_FLAG = 0x13,  // QST_List +0x13 FlagPrt (u16, unaligned), read by main+0x2c0df8
    ARGS = 0x7c0, ENTITY_OUT = 0x7e0, PLAY_REQ = 0x800, SPAWN_SPEC = 0xa00, REBUILD_PARAM = 0xb00,   // patch page scratch buffers
    NP_SCR_RES = 0xd00, NP_SCR_OBJ = 0xd10, NP_SCR_REF = 0xd20, NP_SCR_POS = 0xd40, NP_SCR_STR = 0xd60,
    HP = 0x14, HP_MAX = 0x98, REACT = 0x478, ACTOR_IDX = 0x164,
    ST_SLOTS = 0xb10, ST_SLOT_SIZE = 0x28, ST_SLOT_MAX = MP_NATIVE_STATUS_SLOTS, ST_COUNT = 0x12e0,
    ST_ANCHOR = 0x1470, ST_DECOY = 0x1471, ST_BARRIER = 0x1472,
    ST_INCAP_OFF = 0x14e5, ST_AGGRO_TBL = 0x14f0, ST_AGGRO_LEAD = 0x1ae4,
    LINK = 0xf0, LINK_BODY = 0x20, LINK_HEAT = 0x24, LINK_TIME = 0x34, LINK_CHR = 0xd5, LINK_STEP = 0xd7,
    LINK_FORM = 0xd4, LINK_LEAD = 0xd8, LINK_OVERHEAT = 0xde, LINK_HOW = 0xe1, LINK_SWAP = 0x28, LINK_END = 0x66,
    GAUGE = 0x4d4, BATTLE_ON = 0x53c, CHAIN_ON = 0x554, CHAIN_MODE = 0x126, CHAIN_PHASE = 0x127, CHAIN_END = 201, TARGET = 0xd4,
    CHAIN_OFFER = 0x32, CHAIN_ORDER = 0x33, CHAIN_WHO = 0x36, CHAIN_OFFER_OURO = 0x96, CHAIN_ORDER_OURO = 0x97,
    CHAIN_ORDERS = 0x9e, CHAIN_ORDER_CUR = 0xdf, CHAIN_CURSOR = 0x361, CHAIN_SCORE = 0x69, CHAIN_ATTACKED = 0x6a, CHAIN_FINISH = 0x6f, CHAIN_NEXT = 0x70,
    CHAIN_DAMAGE = 0x58, CHAIN_OVERKILL = 0x5c, CHAIN_OVERKILL_BIT = 0x10, CHAIN_TP = 0x164,
    CHAIN_RATIO = 0xe8, CHAIN_REACTIVATE = 110, CHAIN_TP_BONUS = 0x171,
    CHAIN_FIGHTER_BASE = 0x130, CHAIN_FIGHTER = 0x50, CHAIN_FIGHTER_ACTOR = 0x16c, CHAIN_FLAGS = 0x172, CHAIN_USED_BIT = 0x01,
    CHAIN_REACTIVATED = 113, CHAIN_PAIR_END = 154,
    CHAIN_FIGHTER_N = 0x360, CHAIN_FIGHTER_CHR = 0x16d, CHAIN_PAIR = 0x365, CHAIN_BITS = 0x373,
    PC_PARTY_IDS = 0xf328, PC_PARTY_CNT = 0xf348, PC_JOINED_BITS = 0xf368, PC_HERO_BITS = 0xf370, PC_GUEST_BITS = 0xf378,
    BUILDS = 0xf398, BUILD_STEP = 0x3100, DATA_SIZE = 0x280000, BUILD_MARK = 0xb11d,
};

typedef struct { uint32_t handle, type; float home[3]; uint8_t nth, ai_muted; } Enemy;

typedef struct {
    uint64_t controller, field_driver;
    uint32_t hash, sample_ms, baseline, started_ms;
    uint16_t time_q, speed_q;
    int8_t drawn;
    uint8_t failed, owns_speed, native_mode;
    float phase_rate, base_rate, applied_rate;
} MpAnimation;

extern int mp_on;
extern int mp_party_fight;
extern int mp_in_chain_now;
extern int mp_mode_fr;

// ---- shared math and party helpers
static inline float mp_yaw_of(const float q[4]) { return 2.0f * atan2f(q[1], q[3]); }
static inline int mp_finite_f(float v) { return isfinite(v) && v > -1e7f && v < 1e7f; }
static inline int mp_finite3(const float v[3]) { return mp_finite_f(v[0]) && mp_finite_f(v[1]) && mp_finite_f(v[2]); }
static inline float mp_apart(const float a[3], const float b[3]) {
    return fabsf(a[0] - b[0]) + fabsf(a[1] - b[1]) + fabsf(a[2] - b[2]);
}
static inline float mp_dist2(const float a[3], const float b[3]) {
    float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return dx * dx + dy * dy + dz * dz;
}
static inline int mp_in_range(const float a[3], const float b[3]) { return mp_dist2(a, b) <= TAG_RANGE * TAG_RANGE; }
static inline int mp_slot_of(int chr) {
    if (mp_mode_fr) return chr >= 36 && chr <= 41 ? chr - 36 : -1;
    return chr >= 1 && chr <= 6 ? chr - 1 : chr > 6 ? 6 : -1;
}
static inline uint64_t mp_elapsed_ns(uint64_t now, uint64_t since) { return now > since ? now - since : 0; }

static inline int mp_test_enabled(const char *key) {
    const char *value = cfg_get(key);
    return value && *value && strcmp(value, "0") != 0;
}

static inline int mp_me_in(const MpParty *party) {
    const char *name = mp_client_name();
    return party->n && *name ? mp_party_find(party, name) : -1;
}

static inline const MpPose *mp_find_party_peer(const MpView *v, uint32_t map, const float pos[3], int member_idx) {
    if (member_idx < 0 || member_idx >= v->party.n) return NULL;
    for (int i = 0; i < v->peers_n; i++) {
        const MpPose *p = &v->peers[i].pose;
        if (p->map == map && mp_in_range(pos, p->pos) && mp_name_eq(v->peers[i].name, v->party.m[member_idx].name))
            return p;
    }
    return NULL;
}

// ---- shared game-memory and entity helpers (mp_game.c)
uint64_t mp_game_system(uint64_t g, uint64_t slot);
int mp_game_jump_near(Cpu *c, uint64_t g, uint32_t map, const float pos[3]);   // Skip Travel there; 0 without a landmark
// Whether every playable character of the party is down in this game (the six of the base game: a hero, whom the game's
// AI plays, does not count), with at least one of them read; the slots in `away` (held by members who are not in this
// game's battle) are left out. mp_mates_show, for mp_game_defeat_check.
int mp_game_party_down(Cpu *c, uint64_t g, int mode, unsigned away);
uint64_t mp_entity(Cpu *c, uint64_t g, uint32_t handle);
uint64_t mp_component(Cpu *c, uint64_t e, uint64_t type);
uint64_t mp_entity_part(uint64_t e, uint64_t vtable);
// Sets our opacity channel (MP_FADE_OURS) of an entity through the game, which hands the new opacity to its model.
void mp_entity_fade(Cpu *c, uint64_t e, float alpha);
// An entity's FadeComponent as it is: the channels, flags (+0xe0), one bit per channel the game fades now (a byte at
// +0x78 + 0x14 * channel), and `model`, the opacity its model was last given (-1 when its model is of another class).
typedef struct { float ch[MP_FADE_CHANNELS]; uint32_t flags; uint8_t animating; float model; } MpFadeRead;
int mp_entity_fade_read(Cpu *c, uint64_t e, MpFadeRead *out);
// Sets one channel through the game even when it has that value already, so the model is given the opacity again.
void mp_entity_fade_set(Cpu *c, uint64_t e, int channel, float alpha);
// The handles of the figures shown for other players (mp_game.c, avatar_place) and whose each is: no hit or healing
// field that names one runs (mp_combat.c, filter_hit and mp_game_field_hit).
void mp_figures_set(const uint32_t *handles, const char (*names)[MP_NAME], int n);
int mp_alive(Cpu *c, uint64_t g, uint32_t handle);
int mp_read_pos_yaw(Cpu *c, uint64_t g, uint32_t handle, float pos[3], float *yaw);
uint64_t mp_battle_actor(Cpu *c, uint32_t handle);
int mp_actor_in_player_battle(uint64_t actor);
uint32_t mp_member_of(uint64_t g, int slot);
int mp_slot_chr(uint64_t g, int slot);
int mp_fused(int p, uint64_t *at);
int mp_link_form(int slot);
int mp_link_pose_matches(int slot, const MpPose* pose);
uint32_t mp_body_of(uint64_t g, int slot);
int mp_in_chain(void);
uint64_t mp_side_of(Cpu *c, uint64_t g, uint32_t handle);
uint64_t mp_stats(Cpu *c, uint64_t g, uint32_t handle);
uint32_t mp_hp_get(Cpu *c, uint64_t g, uint32_t handle);
uint32_t mp_hp_set(Cpu *c, uint64_t g, uint32_t handle, uint32_t hp);
uint32_t mp_mate_hp_set(Cpu *c, uint64_t g, uint32_t handle, uint32_t hp);
// The HP and maximum a game had for a held character before mp_mate_vitals_set wrote the holder's: the party's stats
// and, when `copy`, the battle actor's copy of them.
typedef struct {
    uint8_t read, copy;
    uint32_t hp, max, copy_hp, copy_max;
} MpVitalsWas;
uint32_t mp_mate_vitals_set(Cpu *c, uint64_t g, uint32_t handle, uint32_t hp, uint32_t max_hp, MpHpHold *hold, MpVitalsWas *was);
void mp_mate_vitals_release(Cpu *c, uint64_t g, uint32_t handle, MpHpHold *hold);
uint64_t mp_statuses(Cpu *c, uint32_t handle);
void mp_entity_place(Cpu *c, uint64_t g, uint32_t handle, const float pos[3], float yaw, float alpha, int move);   // negative alpha preserves the native fade
int mp_enemies(uint64_t g, Enemy *out, int max);
int mp_in_battle_now(uint64_t g);
void mp_game_mmo_switch_party(Cpu *c, uint64_t g, int want_idx, int cycle_dir);
uint32_t mp_leader_handle(uint64_t g);
void mp_foe_name(uint64_t g, uint32_t fld_id, char out[64]);
int mp_foe_category(uint64_t g, uint32_t fld_id);
void mp_anim_read(Cpu *c, uint64_t g, uint32_t handle, uint32_t *hash, uint16_t *time_q, uint16_t *speed_q, int *drawn);
void mp_anim_apply(Cpu *c, uint64_t g, uint32_t handle, uint32_t hash, uint16_t time_q, uint16_t speed_q, int drawn, const MpSmooth *motion, MpAnimation *animation);
enum { MP_ANIM_ART = -1 };
void mp_anim_follow_combat(Cpu* c, uint64_t g, uint32_t body, uint32_t hash, uint16_t time_q, int speed_q, const MpSmooth* motion, MpAnimation* animation);
void mp_anim_release(Cpu *c, uint64_t g, uint32_t handle, MpAnimation *animation);

// ---- combat subsystem (mp_combat.c)
void mp_combat_clear_transient(void);
void mp_combat_suspend(Cpu *c, uint64_t g);
void mp_combat_reset(Cpu *c, uint64_t g);
void mp_mates_release(Cpu *c, uint64_t g);
void mp_enemy_defeated(Cpu *c, uint64_t g, const MpEncounter *event);
int mp_combat_defeat_all(Cpu *c, uint64_t g);
void mp_combat_watch_lost(void);
int mp_combat_party_lost_within(uint64_t within);
uint32_t mp_combat_boss_fight(Cpu *c, uint64_t g);
void mp_rematch_started(void);
void mp_combat_take_defeats(Cpu *c, uint64_t g);
void mp_follower_damage(Cpu *c);
void mp_game_action_committed(Cpu *c);
void mp_game_attack_state(Cpu *c);
void mp_game_action_entry(Cpu *c);
void mp_game_defeat_check(Cpu *c);
void mp_game_retry_point(Cpu *c);
void mp_game_over_request(Cpu *c);
void mp_combat_defeat_times(uint64_t *due_ns, uint64_t *jump_ns);
void mp_game_over_jump(Cpu *c);
void mp_game_over_next(Cpu *c);
void mp_game_over_follow(void);
void mp_game_over_dispatch(Cpu *c);
void mp_checkpoint_reload(Cpu *c);
void mp_checkpoint_follow(Cpu *c, uint64_t g, const MpView *v, const MpPose *me, uint64_t now_ns);
void mp_game_field_hit(Cpu *c);
void mp_game_field_bit(Cpu *c);
void mp_combat_actions_open(int open);
void mp_foes_clear(void);
int mp_foes_read(Cpu *c, uint64_t g, const float at[3], MpFoe *out);
int mp_foe_proxy_ordinal(uint32_t handle);
int mp_foes_motion(Cpu *c, uint64_t g, MpPose *pose);
void mp_party_handles_refresh(Cpu *c, uint64_t g, const MpView *v);
void mp_mates_read(Cpu *c, uint64_t g, const MpParty *party, MpPose *me);
void mp_heals_take(Cpu *c, uint64_t g, const MpView *v, const MpPose *me);
void mp_support_read(MpPose *me);
void mp_mates_show(Cpu *c, uint64_t g, const MpView *v, MpPose *me, int watch);
void mp_mates_motion_apply(Cpu *c, uint64_t g, const MpView *view, const MpPose *me);
int mp_mate_is_remote(int slot);
int mp_mate_drawn(int slot);                   // the weapon of a body its member's pose moves: 1 drawn, 0 sheathed, -1 none
int mp_mate_follows(int slot);                 // the slot's body is at its member's place now (MpShow), not the AI's
void mp_body_claims_reset(void);               // a new frame: nobody moves a body yet
int mp_body_claim(uint32_t body, const char *who);   // 0: another mover has it this frame (logged once)
void mp_links_share(Cpu *c, uint64_t g, const MpView *v, MpPose *me);
void mp_link_release_check(Cpu* c);
void mp_link_switch(Cpu* c);                   // an Interlink step's control switch, only for this game's own pair
int mp_game_controlled_slot(void);             // the slot this game controls by its last pose (a fused body: its holder's), or -1
void mp_chain_share(Cpu *c, uint64_t g, const MpView *v, MpPose *me, int *take_on, uint64_t *take_buttons);
int mp_lesson_ui_open(uint64_t g);   // a tips card or message window of this game's lesson is on screen (mp_sync.c)
void mp_fight_together(Cpu *c, uint64_t g, const MpView *v, MpPose *me);
void mp_foes_show(Cpu *c, uint64_t g, const MpPeer *const *fights, const int *ally, int n, const MpPose *me);
void mp_foes_hud_tick(Cpu *c, uint64_t g, const uint8_t *state);
int mp_buff_icon(uint64_t data, unsigned row);
// The story point a story or field scene sets when it ends (evt.bdat, EVT_listEv and EVT_listFev ScenarioFlag), found
// by the event's file name ("ev02078100", a folder and an extension allowed); 0 when no list has it.
uint32_t mp_event_story_set(uint64_t g, const char *event);
// The scene (evt.bdat name) that sets the lowest story point after `after` and not past `upto`, copied to out;
// returns that point, 0 when no scene sets one.
uint32_t mp_event_setting(uint64_t g, uint32_t after, uint32_t upto, char *out, size_t size);
// The event the game plays after `event` when it plays their chain itself (evt.bdat linkID: a camp's Rest plays
// ev04120100 and the four scenes linked after it, then the talk sq000600f that starts quest 125): its id, with its name
// copied to out; 0 when the event links to nothing. *self gets the event's own id (0 when no list has it).
uint32_t mp_event_link(uint64_t g, const char *event, uint32_t *self, char *out, size_t size);
// The file name of event `id` in the evt.bdat lists (EVT_listEv, EVT_listFev, EVT_listQst), copied to out; 0 when no
// loaded list has the id. A pose carries an event's name cut to MP_NAME - 1 characters, and its id whole.
int mp_event_name(uint64_t g, uint32_t id, char *out, size_t size);

// ---- story / builds / items / tutorials subsystem (mp_sync.c)
void mp_sync_reset(Cpu *c, uint64_t g);
void mp_story_share(Cpu *c, uint64_t g, const MpView *v, MpPose *me, int *take_on, uint64_t *take_buttons);
void mp_builds_share(Cpu *c, uint64_t g, const MpView *v, const MpPose *me);
void mp_builds_restore(Cpu *c, uint64_t g, int force);
int mp_own_party_has(uint64_t data, int slots);
uint32_t mp_loot_map(void);
int mp_loot_remote(uint32_t handle);
int mp_loot_publish(const void *spec, uint32_t map);
int mp_loot_pick(uint64_t object, uint32_t count);
void mp_items_tick(Cpu *c, uint64_t g, uint32_t map);
void mp_tutorials_tick(Cpu *c, uint64_t g, const MpPose *me, int staged);
int mp_tutorial_handoff(uint32_t map);
void mp_tutorial_action(Cpu *c);
void mp_lesson_equip_refused(Cpu *c);        // the accessory screen refused an equip (patch site main+0x8631f8)
void mp_story_cancel_join(void);
uint16_t mp_story_point(void);   // the story point mp_story_share last gave the pose
