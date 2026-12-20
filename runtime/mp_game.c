// Multiplayer game integration (docs/multiplayer.md): UI bridge, game-memory/entity/BDAT helpers, pose reading,
// stand-in avatars, sky sync, leader follow, character ownership and per-frame tick.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "dispatch.h"
#include "fs.h"
#include "host.h"
#include "input.h"
#include "input_map.h"
#include "layout.h"
#include "mp_game.h"
#include "platform/platform.h"
#include "ui_mouse.h"
#include "ui_text.h"
#include "world.h"

int mp_on;
int mp_party_fight;
int mp_mode_fr;

// ---- shared UI state (read from menu overlay thread under ui_lock)

typedef struct {
    char follow_name[MP_NAME];
    int follow_asked, watch_asked, spectating;
    MpSwitch switched;
    uint64_t switched_at;
    MpSwitch last_reassign;
    int has_reassign;
} UiState;

typedef struct {
    uint64_t obj;
    uint8_t root_ref[16], name_ref[16];
    char peer[MP_NAME];
    char shown_name[96];
    float text_width;
    uint8_t seen, vis;
} Nameplate;

typedef struct {
    uint64_t mgr, res;
    uint32_t map;
    int ready;
    Nameplate slot[MP_SEEN + 1]; // last slot holds the chain turn label
} NameplatePool;

typedef struct {
    char name[MP_NAME];
    uint32_t handle;
    int8_t chr;
    MpAnimation animation;
    uint8_t seen;
    uint8_t member;      // of this player's party (one whose character this game has no body for): shown solid
    uint8_t reported;    // its log line is written
    uint64_t since_ns;   // when it appeared: it fades in
    uint64_t gone_ns;    // when its player was last out of sight: it fades out, then goes
    uint64_t audit_ns;   // when a member's figure was last logged as drawn translucent (avatar_motion)
    uint64_t latched_ns; // since when its model keeps an opacity its channels no longer have
    uint8_t battle_said; // its log line for a battle actor of its own is written
    MpSmooth sm;
} Avatar;

typedef struct {
    uint32_t region_map, region_ms;
    uint16_t region[2];
    int has_cached;
    uint8_t watching;   // this player holds no playable character and watches one: sent with every pose
} PoseState;

typedef struct {
    uint8_t asked_weather;
    uint32_t asked_map;
} SkyState;

typedef struct {
    uint64_t jumped, wiped;
} FollowState;

typedef struct {
    uint64_t asked_at;
    int asked_cur, asked_want;
} OwnState;

typedef struct {
    int invite_sent;
    uint64_t trade_asked;
    int reserved;   // bit c: character c, away from every member's game, was asked for (party_test)
    int wants_told;          // the wants went to the relay while in no party, on connection wants_gen (party_test)
    uint32_t wants_gen;
    int lure_frame, lure_from;
} TestState;

static PlatMutex ui_lock = PLAT_MUTEX_INIT;
static UiState ui;
static NameplatePool np;
static const float sTurnLabelScale = 0.67f;
static Avatar avatars[MP_SEEN];
static PoseState ps = {.has_cached = 0x7f};
static MpPose sLastPose;
static uint64_t sMotionWorld;
static SkyState sky;
static FollowState fl;
static OwnState own_st = {.asked_cur = -1, .asked_want = -1};
static TestState tst = {.lure_from = -1};
static uint32_t model_rows[128];
static _Thread_local int replaying_grave;

// Replaces the first component removal of a character's model swap (main+0xbceea4, the branch FN_PC_SWAP starts;
// patches-upd.txt, main+0xbcf138). That job removes the components and then ends the behaviour's motion states
// (main+0xb3b920), but the action state's exit (main+0xb8c140) reads the MotionComponent without a null test: a
// swap that arrives while the character is in an Art, as a peer's changed build does, crashed there. So the states
// end here, with every component still present; the job's own call then finds none left.
static void pc_swap_ends_states(Cpu *c) {
    uint64_t entity = c->x[0], type = c->x[1];
    uint64_t beh = entity ? mp_component(c, entity, TRANSFORM_TYPE) : 0, vtable = beh ? world_rd64(beh) : 0;
    if (vtable == MOD_MAIN_BASE + PC_BEHAVIOR_VTABLE || vtable == MOD_MAIN_BASE + HERO_BEHAVIOR_VTABLE)
        rt_call(c, MOD_MAIN_BASE + 0xb5c8c0, 1, beh + 0x5f8);
    rt_call(c, MOD_MAIN_BASE + 0x42b94, 2, entity, type);
}

static void grave_accepted(Cpu *c) {
    mp_rematch_started();
    if (mp_on && !replaying_grave && ps.region_map) {
        int16_t level = -1;
        uint64_t spawner = world_rd64(c->x[19] + 0x220);
        uint8_t selected;
        if (c->x[2] && spawner && plat_mem_read(spawner + 0x275, &selected, 1)) level = selected;
        MpEncounter event = {.kind = MP_REMATCH, .map = ps.region_map, .id = (uint32_t)c->x[0], .level = level};
        MpOut out = {0};
        mp_encounter_put(&out, &event);
        mp_client_send(MP_REMATCH, &out);
    }
    rt_call(c, MOD_MAIN_BASE + 0x4acc90, 3, c->x[0], c->x[1], c->x[2]);
}

static void replay_grave(Cpu *c, uint64_t g, const MpEncounter *event) {
    uint64_t manager = mp_game_system(g, 0x1b51810);
    uint64_t grave = manager ? rt_call(c, MOD_MAIN_BASE + 0x4baa24, 2, manager, (uint64_t)event->id) : 0;
    uint8_t flags;
    if (!grave || world_rd64(grave) != world_rd64(MOD_MAIN_BASE + 0x1b52328) + 16 || !world_rd64(grave + 0x220) ||
        !plat_mem_read(grave + 0x248, &flags, 1) || (flags & 12) != 4) return;

    // A peer can receive a rematch before it has opened its first grave dialog.
    uint8_t result[0x38] = {0};
    result[0x33] = 1;
    uint64_t callback[] = {0, (uint64_t)(uintptr_t)result, grave};
    uint64_t type_guard = world_rd64(MOD_MAIN_BASE + 0x1b52338);
    if (!(world_rd64(type_guard) & 1)) {
        result[0x28] = 1;  // Cancel initializes the native dialog type without starting the encounter.
        rt_call(c, MOD_MAIN_BASE + 0x4c9cd4, 1, (uint64_t)(uintptr_t)callback);
        result[0x28] = 0;
    }
    if (!plat_mem_read(world_rd64(MOD_MAIN_BASE + 0x1b52340), result + 0x24, 4)) return;
    memcpy(result + 0x2c, &event->level, 2);
    replaying_grave = 1;
    rt_call(c, MOD_MAIN_BASE + 0x4c9cd4, 1, (uint64_t)(uintptr_t)callback);
    replaying_grave = 0;
}

void mp_game_init(void) {
    if (!rt_patch_enabled(rt_patch_set("tick"))) return;
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xdd0, mp_link_release_check);
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xfe8, mp_link_switch);
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xed0, mp_follower_damage);
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xef8, grave_accepted);
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xf08, pc_swap_ends_states);
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xf18, mp_game_attack_state);
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xda8, mp_game_action_entry);
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xf28, mp_game_defeat_check);
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xe28, mp_game_retry_point);
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xda0, mp_game_over_request);
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xd98, mp_game_over_jump);
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xd90, mp_game_over_next);
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xd88, mp_game_over_dispatch);
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xd80, mp_checkpoint_reload);
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xdc8, mp_game_field_hit);
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xdc0, mp_game_field_bit);
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + 0xdb8, mp_lesson_equip_refused);
    int32_t aoc[32];
    int n = fs_aoc_list(aoc, 0, 32);
    uint32_t mask = 0;
    for (int i = 0; i < n; i++)
        if (aoc[i] >= 1 && aoc[i] <= 32) mask |= 1u << (aoc[i] - 1);
    mp_client_set_game((uint16_t)rt_game_version, mask);
    mp_on = mp_client_start();
}

int mp_game_in_party_battle(void) { return __atomic_load_n(&mp_party_fight, __ATOMIC_RELAXED); }

int mp_game_can_follow(char name[MP_NAME]) {
    plat_mutex_lock(&ui_lock);
    memcpy(name, ui.follow_name, MP_NAME);
    plat_mutex_unlock(&ui_lock);
    return name[0] != 0;
}

void mp_game_follow(void) {
    plat_mutex_lock(&ui_lock);
    ui.follow_asked = 1;
    plat_mutex_unlock(&ui_lock);
}

void mp_game_watch(void) {
    plat_mutex_lock(&ui_lock);
    ui.watch_asked = 1;
    plat_mutex_unlock(&ui_lock);
}

int mp_game_spectating(void) {
    plat_mutex_lock(&ui_lock);
    int s = ui.spectating;
    plat_mutex_unlock(&ui_lock);
    return s;
}

int mp_game_switched(MpSwitch *out) {
    plat_mutex_lock(&ui_lock);
    uint64_t now = plat_now_ns();
    int show = ui.switched_at && mp_elapsed_ns(now, ui.switched_at) < NOTICE_NS;
    *out = ui.switched;
    plat_mutex_unlock(&ui_lock);
    return show;
}

int mp_game_last_swap(MpSwitch *out) {
    plat_mutex_lock(&ui_lock);
    int has = ui.has_reassign;
    if (has) *out = ui.last_reassign;
    plat_mutex_unlock(&ui_lock);
    return has;
}

static void ui_reset(void) {
    plat_mutex_lock(&ui_lock);
    memset(&ui, 0, sizeof ui);
    plat_mutex_unlock(&ui_lock);
}

// ---- native XC3 overhead nameplates (HudNpcIcon layout_id 0x0C via MenuResourceMgr)

static uint64_t menu_res_mgr(uint64_t g) {
    uint64_t mm = mp_game_system(g, SYS_MENU);
    return mm ? world_rd64(mm + 0x48) : 0;
}

static void np_obj_release(Cpu *c, uint64_t obj) {
    if (!c || !obj) return;
    int32_t rc = 0;
    if (!plat_mem_read(obj + 0x18, &rc, 4)) return;
    rc--;
    memcpy((void *)(uintptr_t)(obj + 0x18), &rc, 4);
    if (rc <= 0) {
        uint64_t vt = world_rd64(obj);
        uint64_t dtor = vt ? world_rd64(vt + 8) : 0;
        if (dtor) rt_call(c, dtor, 1, obj);
    }
}

static void np_slot_release(Cpu *c, Nameplate *s, int live_guest) {
    if (live_guest && s->obj) np_obj_release(c, s->obj);
    memset(s, 0, sizeof *s);
}

static void nameplates_clear(Cpu *c, uint64_t g) {
    int ok = c && g && np.mgr && menu_res_mgr(g) == np.mgr;
    for (int i = 0; i <= MP_SEEN; i++) np_slot_release(c, &np.slot[i], ok);
    if (ok && np.res) rt_call(c, MOD_MAIN_BASE + FN_LAY_RES_REL, 1, np.res);
    memset(&np, 0, sizeof np);
}

static void nameplates_hide_all(Cpu *c) {
    uint8_t *page = (uint8_t *)rt_patch_page();
    for (int i = 0; i <= MP_SEEN; i++) {
        if (!np.slot[i].obj || !np.slot[i].vis) continue;
        memcpy(page + NP_SCR_REF, np.slot[i].root_ref, 16);
        rt_call(c, MOD_MAIN_BASE + FN_PART_VIS, 2, (uint64_t)(uintptr_t)(page + NP_SCR_REF), (uint64_t)0);
        np.slot[i].vis = 0;
    }
}

static void np_sanitize(char out[MP_NAME], const char *in) {
    int k = 0;
    for (; in[k] && k < MP_NAME - 1; k++)
        out[k] = (in[k] == '[' || in[k] == '\\') ? ' ' : in[k];
    out[k] = 0;
}

static int nameplates_ready(Cpu *c, uint64_t g, uint32_t map) {
    uint64_t mgr = menu_res_mgr(g);
    if (!mgr) {
        if (np.mgr || np.res) memset(&np, 0, sizeof np);
        return 0;
    }
    if (np.mgr && (np.mgr != mgr || (map && np.map && np.map != map)))
        nameplates_clear(c, g);
    if (!np.res) {
        uint8_t *page = (uint8_t *)rt_patch_page();
        uint64_t zero = 0;
        memcpy(page + NP_SCR_RES, &zero, 8);
        c->x[8] = (uint64_t)(uintptr_t)(page + NP_SCR_RES);
        rt_call(c, MOD_MAIN_BASE + FN_LAY_LOAD, 2, mgr, (uint64_t)0x0c);
        uint64_t res = 0;
        memcpy(&res, page + NP_SCR_RES, 8);
        if (!res) return 0;
        np.mgr = mgr;
        np.res = res;
        np.map = map;
        np.ready = 0;
    }
    if (!np.ready) {
        uint64_t vt = world_rd64(np.res);
        uint64_t fn_tick = vt ? world_rd64(vt + 0x10) : 0;
        uint64_t fn_rdy = vt ? world_rd64(vt + 0x18) : 0;
        if (!fn_tick || !fn_rdy) return 0;
        rt_call(c, fn_tick, 1, np.res);
        if (!(rt_call(c, fn_rdy, 1, np.res) & 1)) return 0;
        np.ready = 1;
    }
    np.map = map;
    return 1;
}

static void np_set_child_vis(Cpu *c, uint64_t ref_addr, const char *path, int vis) {
    uint8_t *page = (uint8_t *)rt_patch_page();
    size_t len = strlen(path);
    if (len >= 60) return;
    memcpy(page + NP_SCR_STR, path, len + 1);
    rt_call(c, MOD_MAIN_BASE + FN_PART_CVIS, 3, ref_addr, (uint64_t)(uintptr_t)(page + NP_SCR_STR), (uint64_t)(vis != 0));
}

static Nameplate *np_acquire(Cpu *c, const char *peer) {
    Nameplate *free_s = peer ? NULL : &np.slot[MP_SEEN];
    if (free_s && free_s->obj) return free_s;
    for (int i = 0; peer && i < MP_SEEN; i++) {
        if (np.slot[i].peer[0] && mp_name_eq(np.slot[i].peer, peer)) return &np.slot[i];
        if (!np.slot[i].peer[0] && !free_s) free_s = &np.slot[i];
    }
    if (!free_s) return NULL;
    uint8_t *page = (uint8_t *)rt_patch_page();
    uint64_t zero = 0;
    memcpy(page + NP_SCR_OBJ, &zero, 8);
    c->x[8] = (uint64_t)(uintptr_t)(page + NP_SCR_OBJ);
    rt_call(c, MOD_MAIN_BASE + FN_LAY_CLONE, 1, np.res);
    uint64_t obj = 0;
    memcpy(&obj, page + NP_SCR_OBJ, 8);
    if (!obj) return NULL;

    uint64_t root_addr = (uint64_t)(uintptr_t)(page + NP_SCR_REF);
    uint64_t child_addr = (uint64_t)(uintptr_t)(page + NP_SCR_REF + 16);
    rt_call(c, MOD_MAIN_BASE + FN_PART_INIT, 4, root_addr, obj, (uint64_t)0, (uint64_t)0);
    memcpy(free_s->root_ref, page + NP_SCR_REF, 16);

    static const char nm_path[] = "mc_NPC/mc_TextName";
    memcpy(page + NP_SCR_STR, nm_path, sizeof nm_path);
    c->x[8] = child_addr;
    rt_call(c, MOD_MAIN_BASE + FN_PART_CHILD, 2, root_addr, (uint64_t)(uintptr_t)(page + NP_SCR_STR));
    memcpy(free_s->name_ref, page + NP_SCR_REF + 16, 16);

    np_set_child_vis(c, root_addr, "mc_NPC", 1);
    np_set_child_vis(c, root_addr, "mc_NPC/mc_TextName", 1);
    np_set_child_vis(c, root_addr, "mc_NPC/mc_Icon", 0);
    np_set_child_vis(c, root_addr, "mc_NPC/mc_TextJob", 0);
    np_set_child_vis(c, root_addr, "mc_NPC/mc_IconSub", 0);
    np_set_child_vis(c, root_addr, "mc_NPC/rect_IconNew", 0);
    static const char anim_in[] = "in";
    memcpy(page + NP_SCR_STR, anim_in, sizeof anim_in);
    rt_call(c, MOD_MAIN_BASE + FN_PART_ANIM, 2, root_addr, (uint64_t)(uintptr_t)(page + NP_SCR_STR));
    rt_call(c, MOD_MAIN_BASE + FN_PART_VIS, 2, root_addr, (uint64_t)0);
    if (!peer) {
        uint64_t part = rt_call(c, MOD_MAIN_BASE + FN_GET_PART, 1, root_addr);
        if (part) {
            memcpy(&c->v[0], &sTurnLabelScale, sizeof(float));
            memcpy(&c->v[1], &sTurnLabelScale, sizeof(float));
            rt_call(c, MOD_MAIN_BASE + FN_PART_SCALE, 1, part);
        }
    }

    free_s->obj = obj;
    if (peer) snprintf(free_s->peer, MP_NAME, "%s", peer);
    free_s->shown_name[0] = 0;
    free_s->vis = 0;
    return free_s;
}

static void np_text(Cpu *c, Nameplate *s, const char *clean) {
    if (!strcmp(s->shown_name, clean)) {
        return;
    }
    uint8_t *page = (uint8_t *)rt_patch_page();
    uint64_t name_addr = (uint64_t)(uintptr_t)(page + NP_SCR_REF + 16);
    memcpy(page + NP_SCR_REF + 16, s->name_ref, 16);
    static const char rect_nm[] = "rect_TextName";
    memcpy(page + NP_SCR_STR, rect_nm, sizeof rect_nm);
    memcpy(page + NP_SCR_STR + 16, clean, strlen(clean) + 1);
    rt_call(c, MOD_MAIN_BASE + FN_PART_TEXT, 3, name_addr,
            (uint64_t)(uintptr_t)(page + NP_SCR_STR), (uint64_t)(uintptr_t)(page + NP_SCR_STR + 16));
    uint64_t rect = rt_call(c, MOD_MAIN_BASE + FN_PART_RECT, 2, name_addr, (uint64_t)(uintptr_t)(page + NP_SCR_STR));
    uint64_t text = rect ? rt_call(c, MOD_MAIN_BASE + FN_RECT_TEXT, 1, rect) : 0;
    if (text && world_rd64(text + 0x38)) {
        rt_call(c, MOD_MAIN_BASE + FN_TEXT_WIDTH, 1, text);
        memcpy(&s->text_width, &c->v[0], sizeof s->text_width);
    }
    snprintf(s->shown_name, sizeof s->shown_name, "%s", clean);
}

static void np_position(Cpu *c, Nameplate *s, int vis, float left, float top) {
    uint8_t *page = (uint8_t *)rt_patch_page();
    uint64_t root_addr = (uint64_t)(uintptr_t)(page + NP_SCR_REF);
    memcpy(page + NP_SCR_REF, s->root_ref, 16);
    if (vis) {
        // HudNpcIcon's left-aligned text box starts at (110, 93) and is 20 canvas units high.
        float scale = s == &np.slot[MP_SEEN] ? sTurnLabelScale : 1.0f;
        float px = left - scale * 110.0f;
        float py = top - scale * 93.0f;
        c->v[0] = 0;
        c->v[1] = 0;
        memcpy(&c->v[0], &px, 4);
        memcpy(&c->v[1], &py, 4);
        rt_call(c, MOD_MAIN_BASE + FN_PART_POS, 1, root_addr);
    }
    if (vis != s->vis) {
        rt_call(c, MOD_MAIN_BASE + FN_PART_VIS, 2, root_addr, (uint64_t)vis);
        s->vis = (uint8_t)vis;
    }
}

static void nameplate_place(Cpu *c, uint64_t g, const char *peer, const float head[3], int show) {
    Nameplate *s = np_acquire(c, peer);
    if (!s) return;
    s->seen = 1;
    char clean[MP_NAME];
    np_sanitize(clean, peer);
    np_text(c, s, clean);
    uint8_t *page = (uint8_t *)rt_patch_page();
    int vis = 0;
    float out[3] = {0, 0, 0};
    if (show) {
        const float above_head[3] = {head[0], head[1] + 0.18f, head[2]};
        memcpy(page + NP_SCR_POS, above_head, sizeof above_head);
        uint64_t ok = rt_call(c, MOD_MAIN_BASE + FN_WORLD_PROJ, 3,
                              (uint64_t)(uintptr_t)(page + NP_SCR_POS + 16), g + 0x208,
                              (uint64_t)(uintptr_t)(page + NP_SCR_POS));
        memcpy(out, page + NP_SCR_POS + 16, 12);
        if ((ok & 1) && isfinite(out[0]) && isfinite(out[1]) &&
            out[0] >= -120.0f && out[0] <= 1400.0f && out[1] >= -80.0f && out[1] <= 800.0f) {
            vis = 1;
        }
    }
    np_position(c, s, vis, out[0] - 0.5f * s->text_width, out[1] - 26.0f);
}

static void chain_turn_label(Cpu *c) {
    int seconds, turn;
    char picker[MP_NAME], clean[MP_NAME], line[96];
    if (!mp_game_chain_hud(&seconds, &turn, picker)) {
        Nameplate *s = &np.slot[MP_SEEN];
        if (s->vis) np_position(c, s, 0, 0, 0);
        return;
    }
    Nameplate *s = np_acquire(c, NULL);
    if (!s) return;
    np_sanitize(clean, picker);
    if (turn < 0) snprintf(line, sizeof line, "%s", menu_text(UI_MENU_MP_HUD_CHAIN_WAIT));
    else {
        char owner[72];
        if (turn) snprintf(owner, sizeof owner, "%s", menu_text(UI_MENU_MP_HUD_CHAIN_YOURS));
        else snprintf(owner, sizeof owner, menu_text(UI_MENU_MP_HUD_CHAIN_OTHER), clean);
        snprintf(line, sizeof line, "%s   %d:%02d", owner, seconds / 60, seconds % 60);
    }
    if (s->vis && !strcmp(s->shown_name, line)) return;
    np_text(c, s, line);
    np_position(c, s, 1, 18.0f, 489.0f);
}

// ---- shared game memory and entity helpers

uint64_t mp_game_system(uint64_t g, uint64_t slot) {
    int32_t i = -1;
    uint64_t p = world_rd64(MOD_MAIN_BASE + slot);
    if (!p || !plat_mem_read(p, &i, 4) || i < 0) return 0;
    return world_rd64(world_rd64(world_rd64(g + 0x678) + 0x198) + (uint64_t)i * 8);
}

uint64_t mp_entity(Cpu *c, uint64_t g, uint32_t handle) {
    if (!handle) return 0;
    uint64_t out = (uint64_t)(uintptr_t)rt_patch_page() + ENTITY_OUT;
    rt_call(c, MOD_MAIN_BASE + FN_ENTITY, 3, out, g + 0x208, (uint64_t)handle);
    return world_rd64(out);
}

uint64_t mp_component(Cpu *c, uint64_t e, uint64_t type) {
    return e ? rt_call(c, MOD_MAIN_BASE + FN_COMPONENT, 2, e, world_rd64(MOD_MAIN_BASE + type)) : 0;
}

static uint64_t mp_transform(Cpu *c, uint64_t g, uint32_t handle) {
    uint64_t comp = mp_component(c, mp_entity(c, g, handle), TRANSFORM_TYPE);
    return comp ? rt_call(c, world_rd64(world_rd64(comp) + 0x108), 2, comp, (uint64_t)1) : 0;
}

uint64_t mp_entity_part(uint64_t e, uint64_t vtable) {
    uint64_t at = e ? world_rd64(e + 0x20) : 0, end = e ? world_rd64(e + 0x28) : 0;
    for (; at && at < end; at += 16)
        if (world_rd64(world_rd64(at)) == MOD_MAIN_BASE + vtable) return world_rd64(at);
    return 0;
}

void mp_entity_fade_set(Cpu *c, uint64_t e, int channel, float alpha) {
    uint64_t comp = mp_entity_part(e, FADE_VTABLE);
    if (!comp || channel < 0 || channel >= MP_FADE_CHANNELS) return;
    c->v[0] = 0;
    memcpy(&c->v[0], &alpha, sizeof alpha);
    rt_call(c, MOD_MAIN_BASE + FN_FADE_SET, 2, comp, (uint64_t)channel);
}

// Our hand-over fades use FadeComponent channel 4 (MP_FADE_OURS, +0x60), so they never cancel XC3's channel-2 (+0x58)
// fades used by FN_PC_SWAP (class/outfit swaps) and Interlink transitions. The channel is set through the game's own
// setter: the model only takes an entity's opacity when the game is told of a change (main+0xbab228), so a value
// written to the channel directly was drawn only once a fade of the game's happened to run, and the model then kept
// whatever our channel had at that moment, a half-faded body included, until the game's next fade.
void mp_entity_fade(Cpu *c, uint64_t e, float alpha) {
    uint64_t comp = mp_entity_part(e, FADE_VTABLE);
    float cur = 1.0f;
    if (!comp || (plat_mem_read(comp + 0x50 + 4 * MP_FADE_OURS, &cur, 4) && cur == alpha)) return;
    mp_entity_fade_set(c, e, MP_FADE_OURS, alpha);
}

int mp_entity_fade_read(Cpu *c, uint64_t e, MpFadeRead *out) {
    uint64_t comp = mp_entity_part(e, FADE_VTABLE);
    memset(out, 0, sizeof *out);
    out->model = -1.0f;
    if (!comp || !plat_mem_read(comp + 0x50, out->ch, sizeof out->ch) || !plat_mem_read(comp + 0xe0, &out->flags, 4)) return 0;
    for (int i = 0; i < MP_FADE_CHANNELS; i++) {
        uint8_t on = 0;
        if (plat_mem_read(comp + 0x78 + 0x14 * i, &on, 1) && on) out->animating |= (uint8_t)(1u << i);
    }
    uint64_t model = mp_component(c, e, MODEL_TYPE);
    if (model && world_rd64(world_rd64(model) + 0x90) == MOD_MAIN_BASE + MODEL_ALPHA_SET) plat_mem_read(model + 0x58, &out->model, 4);
    return 1;
}

int mp_alive(Cpu *c, uint64_t g, uint32_t handle) {
    return handle && (rt_call(c, MOD_MAIN_BASE + FN_ALIVE, 2, g + 0x208, (uint64_t)handle) & 1);
}

static int read_transform(uint64_t t, float pos[3], float *yaw) {
    float q[4];
    if (!t || !plat_mem_read(t + 0x130, pos, 12) || !mp_finite3(pos)) return 0;
    if (yaw) {
        if (!plat_mem_read(t + 0x140, q, 16)) return 0;
        float y = mp_yaw_of(q);
        if (!mp_finite_f(y)) return 0;
        *yaw = y;
    }
    return 1;
}

int mp_read_pos_yaw(Cpu *c, uint64_t g, uint32_t handle, float pos[3], float *yaw) {
    return read_transform(mp_transform(c, g, handle), pos, yaw);
}

uint64_t mp_battle_actor(Cpu *c, uint32_t handle) {
    if (!handle) return 0;
    uint64_t actors = world_rd64(world_rd64(MOD_MAIN_BASE + ACTORS));
    return actors ? rt_call(c, MOD_MAIN_BASE + FN_ACTOR, 2, actors, (uint64_t)handle) : 0;
}


static uint64_t mp_party_of(uint64_t g) {
    uint64_t sys = mp_game_system(g, SYS_PARTY), at = sys ? world_rd64(sys + 0x40) : 0;
    return at ? at - 8 : 0;
}

static int party_character(uint64_t g, int slot, uint32_t *handle) {
    if (slot < 0 || slot >= MP_CHARS) return 0;
    uint64_t party = mp_party_of(g), data = mp_game_system(g, SYS_DATA);
    uint16_t ids[MP_CHARS];
    uint32_t count = 0;
    if (!party || !data || !plat_mem_read(party + 0xaf0, &count, sizeof count) || !count) return 0;
    if (count > MP_CHARS) count = MP_CHARS;
    if (!plat_mem_read(data + 0xf328, ids, count * sizeof *ids)) return 0;
    for (uint32_t index = 0; index < count; index++) {
        if (mp_slot_of(ids[index]) != slot) continue;
        if (!handle || plat_mem_read(party + 0x70 + index * 0xc0ull, handle, sizeof *handle)) return ids[index];
    }
    return 0;
}

uint32_t mp_member_of(uint64_t g, int slot) {
    uint32_t handle = 0;
    return party_character(g, slot, &handle) ? handle : 0;
}

int mp_slot_chr(uint64_t g, int slot) {
    return party_character(g, slot, NULL);
}

uint32_t mp_body_of(uint64_t g, int slot) {
    if (slot < 0 || slot >= MP_CHARS) return 0;
    uint64_t at;
    uint32_t h = 0;
    if (slot < 6 && mp_fused(slot / 2, &at) == slot && plat_mem_read(at + LINK_BODY, &h, 4) && h) return h;
    return mp_member_of(g, slot);
}

int mp_in_battle_now(uint64_t g) {
    (void)g;
    uint64_t bm = world_rd64(world_rd64(MOD_MAIN_BASE + BATTLE));
    uint8_t on = 0;
    return bm && plat_mem_read(bm + BATTLE_ON, &on, 1) && on != 0;
}

// The pose is written on the main thread once a frame; the Interlink steps that ask (mp_link_switch) can run on a
// battle worker, so this reads the one byte without a lock.
int mp_game_controlled_slot(void) {
    int8_t chr = __atomic_load_n(&sLastPose.chr, __ATOMIC_RELAXED);
    return chr > 0 ? mp_slot_of(chr) : -1;
}

uint32_t mp_leader_handle(uint64_t g) {
    uint64_t party = mp_party_of(g);
    uint32_t n = 0, i = 0, h = 0;
    if (!party || !plat_mem_read(party + 0xaf0, &n, 4) || !plat_mem_read(party + 0x54, &i, 4) || i >= n || i >= 16)
        return 0;
    return plat_mem_read(party + 0x70 + i * 0xc0ull, &h, 4) ? h : 0;
}

int mp_in_chain(void) {
    uint64_t battle = world_rd64(world_rd64(MOD_MAIN_BASE + BATTLE));
    uint8_t on[2] = {0, 0};
    if (!battle) return 0;
    if (plat_mem_read(battle + CHAIN_ON, on, 2) && (on[0] || on[1])) return 1;
    // Battle refreshes those flags every tick. The event and result screens still own a live chain phase.
    if (!__atomic_load_n(&mp_in_chain_now, __ATOMIC_RELAXED)) return 0;
    uint64_t chain = world_rd64(world_rd64(MOD_MAIN_BASE + CHAIN));
    uint8_t phase;
    return chain && plat_mem_read(chain + CHAIN_PHASE, &phase, sizeof phase) && phase && phase <= 204;
}

// A member's game in a battle while the leader's game plays a story scene out of battle ends its battle as a story
// event's start does (the battle's handler of a field task's start, main+0x19d230 phase 0, sets byte +0x54a of the
// battle object; main+0x19db44 then ends the battle the next frame, with no defeat and no rewards). The game starts no
// queued story event during a battle (mp_sync.c quest_queue_watch), so the member's game cannot follow the scene while
// its fight lasts. Run cont320: Ann's game beat Swaroog Rhana and played its movie; a level 73 enemy that only the
// members' games had in their battle beat Bea, Cal and Dee there, and each had a game over before its catch-up played
// the movie. After BATTLE_SCENE_NS of the leader's scene, and the byte is set back to 0 once the battle is over, as the
// task's end (phase 1) does: while it stands no battle can begin.
#define BATTLE_SCENE_NS (3 * SEC_NS)
#define BATTLE_ACTIVE 0x53c       // battle object: a battle is on
#define BATTLE_FORCE_END 0x54a    // battle object: end the battle now (main+0x19d230 phase 0 sets it, phase 1 clears it)
static void battle_end_for_scene(uint64_t g, const MpView *v, const MpPose *me, uint64_t now_ns) {
    static uint64_t since_ns;
    static int forced;
    (void)g;
    uint64_t battle = world_rd64(world_rd64(MOD_MAIN_BASE + BATTLE));
    if (!battle) return;
    uint8_t on = (uint8_t)world_rd64(battle + BATTLE_ACTIVE);
    if (forced) {
        if (!on) {
            *(volatile uint8_t *)(uintptr_t)(battle + BATTLE_FORCE_END) = 0;
            forced = 0;
            rt_log("mp: this game's battle has ended for the leader's scene");
        }
        return;
    }
    const MpPose *lead = NULL;
    for (int i = 0; i < v->peers_n && !lead; i++)
        if (v->party.n > 1 && mp_name_eq(v->peers[i].name, v->party.m[0].name)) lead = &v->peers[i].pose;
    int due = lead && on && (me->flags & MP_POSE_BATTLE) && !mp_in_chain() && !world_event() && lead->event[0] &&
              lead->event_id && lead->event_id < 16000 && !(lead->flags & MP_POSE_BATTLE) && lead->story >= me->story;
    if (!due) {
        since_ns = 0;
        return;
    }
    if (!since_ns) since_ns = now_ns ? now_ns : 1;
    if (mp_elapsed_ns(now_ns, since_ns) < BATTLE_SCENE_NS) return;
    *(volatile uint8_t *)(uintptr_t)(battle + BATTLE_FORCE_END) = 1;
    forced = 1;
    rt_log("mp: %s's game plays story event %u (%s) out of battle and this game is still in a battle: ending it here as a "
           "story event's start does", v->party.m[0].name, lead->event_id, lead->event);
}

uint64_t mp_side_of(Cpu *c, uint64_t g, uint32_t handle) {
    uint64_t comp = handle ? mp_component(c, mp_entity(c, g, handle), BATTLER_TYPE) : 0;
    return comp ? rt_call(c, world_rd64(world_rd64(comp) + 0x80), 1, comp) : 0;
}

uint64_t mp_stats(Cpu *c, uint64_t g, uint32_t handle) {
    uint64_t side = mp_side_of(c, g, handle);
    return side ? rt_call(c, world_rd64(world_rd64(side) + 0x38), 1, side) : 0;
}

uint32_t mp_hp_get(Cpu *c, uint64_t g, uint32_t handle) {
    uint32_t hp = 0;
    uint64_t st = mp_stats(c, g, handle);
    if (st) plat_mem_read(st + HP, &hp, 4);
    return hp;
}

uint32_t mp_hp_set(Cpu *c, uint64_t g, uint32_t handle, uint32_t hp) {
    uint64_t side = mp_side_of(c, g, handle);
    uint64_t stats = side ? rt_call(c, world_rd64(world_rd64(side) + 0x38), 1, side) : 0;
    uint32_t current = 0;
    if (!stats || !plat_mem_read(stats + HP, &current, sizeof current) || current == hp) return current;
    uint64_t delta = (hp > INT32_MAX ? INT32_MAX : hp) - current;
    // Native PC/enemy damage adjusts the side's HP (including its scripted floor), then updates the actor's copy.
    rt_call(c, world_rd64(world_rd64(side) + 0x28), 3, side, delta, (uint64_t)0);
    plat_mem_read(stats + HP, &current, sizeof current);
    uint64_t actor = mp_battle_actor(c, handle);
    uint64_t status = actor ? world_rd64(actor + 0x38) : 0;
    uint64_t mirror = status ? rt_call(c, world_rd64(world_rd64(status) + 0x70), 1, status) : 0;
    if (mirror && mirror != stats) rt_call(c, MOD_MAIN_BASE + 0x2e5698, 2, mirror, (uint64_t)current);
    return current;
}

// Gives a party character exactly the health its holder reports, in both places the game keeps it: the party's
// stats (the side, mp_stats) and the battle actor's own copy (status holder +0x14f0 or +0x15d0, its virtual +0x70),
// which the battle, the HP bars, the fields and the lessons read. mp_hp_set alone left them apart: it changes
// nothing once the side already has the value, so a copy the battle changed by itself stayed wrong (a lesson that
// sets a character's health at its start, a hit that ran here), and the side's own step (main+0x2e56ac) does not go
// below the scripted floor at stats +0x18, so a character that fell on its holder's game kept some health here and
// could not be revived or left alone by a healing field. The holder's game has applied every rule already.
uint32_t mp_mate_hp_set(Cpu *c, uint64_t g, uint32_t handle, uint32_t hp) {
    uint32_t current = mp_hp_set(c, g, handle, hp), max = 0, copy = 0;
    uint64_t stats = mp_stats(c, g, handle);
    if (!stats || !plat_mem_read(stats + HP_MAX, &max, 4)) return current;
    if (hp > max) hp = max;
    if (current != hp) memcpy((void *)(uintptr_t)(stats + HP), &hp, 4);
    uint64_t actor = mp_battle_actor(c, handle);
    uint64_t status = actor ? world_rd64(actor + 0x38) : 0;
    uint64_t mirror = status ? rt_call(c, world_rd64(world_rd64(status) + 0x70), 1, status) : 0;
    if (mirror && mirror != stats && plat_mem_read(mirror + HP, &copy, 4) && copy != hp) {
        static uint64_t logged;
        uint64_t now = plat_now_ns();
        if (mp_elapsed_ns(now, logged) >= 10 * SEC_NS) {
            rt_log("mp: health: the battle's copy of character %#x had %u, its holder says %u (the party's stats had %u): set", handle, copy, hp, current);
            logged = now;
        }
        rt_call(c, MOD_MAIN_BASE + 0x2e5698, 2, mirror, (uint64_t)hp);
    }
    return hp;
}

// The battle actor's own copy of a character's stats (see mp_mate_hp_set), 0 when it has none or it is `stats`.
static uint64_t stats_copy(Cpu *c, uint32_t handle, uint64_t stats) {
    uint64_t actor = mp_battle_actor(c, handle);
    uint64_t status = actor ? world_rd64(actor + 0x38) : 0;
    uint64_t mirror = status ? rt_call(c, world_rd64(world_rd64(status) + 0x70), 1, status) : 0;
    return mirror != stats ? mirror : 0;
}

// Gives a character another member holds that member's maximum HP and HP, and makes that HP the floor of this
// game's own HP step (main+0x2e56ac never goes below stats +0x18; mp_hp_hold), so an enemy's hit in this game's
// battle no longer lowers the copy between two poses or fells a character that stands on its holder's game. The
// maximum goes into both copies first: each game works it out from its own record, and the holder's character
// gains levels during a battle that the copy of its build here (mp_builds_share, sent outside battles) has not got
// yet, which capped the HP shown here below the holder's.
uint32_t mp_mate_vitals_set(Cpu *c, uint64_t g, uint32_t handle, uint32_t hp, uint32_t max_hp, MpHpHold *hold, MpVitalsWas *was) {
    uint64_t stats = mp_stats(c, g, handle);
    uint32_t max = 0;
    int32_t floor = 0;
    memset(was, 0, sizeof *was);
    if (!stats || !plat_mem_read(stats + HP_MAX, &max, 4)) return 0;
    uint64_t copy = stats_copy(c, handle, stats);
    // What this game had before the write: mp_mates_show counts the frames in which it was not the holder's.
    was->read = 1;
    was->max = max;
    plat_mem_read(stats + HP, &was->hp, 4);
    was->copy = copy && plat_mem_read(copy + HP, &was->copy_hp, 4) && plat_mem_read(copy + HP_MAX, &was->copy_max, 4);
    if (max_hp && hp <= max_hp) {
        uint32_t copy_max = 0;
        if (max != max_hp) {
            static uint64_t logged;
            uint64_t now = plat_now_ns();
            if (mp_elapsed_ns(now, logged) >= 10 * SEC_NS) {
                rt_log("mp: health: character %#x has at most %u HP here and %u on its holder's game: the holder's is shown", handle, max, max_hp);
                logged = now;
            }
            memcpy((void *)(uintptr_t)(stats + HP_MAX), &max_hp, 4);
        }
        if (copy && plat_mem_read(copy + HP_MAX, &copy_max, 4) && copy_max != max_hp) memcpy((void *)(uintptr_t)(copy + HP_MAX), &max_hp, 4);
    }
    if (plat_mem_read(stats + HP + 4, &floor, 4)) {
        int32_t want = mp_hp_hold(hold, floor, hp);
        if (want != floor) memcpy((void *)(uintptr_t)(stats + HP + 4), &want, 4);
    }
    return mp_mate_hp_set(c, g, handle, hp);
}

// Ends mp_mate_vitals_set's hold on a character: the HP floor is the game's own again.
void mp_mate_vitals_release(Cpu *c, uint64_t g, uint32_t handle, MpHpHold *hold) {
    uint64_t stats = hold->held && handle ? mp_stats(c, g, handle) : 0;
    int32_t floor = 0, restore = 0;
    if (stats && plat_mem_read(stats + HP + 4, &floor, 4)) {
        if (mp_hp_release(hold, floor, &restore)) memcpy((void *)(uintptr_t)(stats + HP + 4), &restore, 4);
    }
    memset(hold, 0, sizeof *hold);
}

uint64_t mp_statuses(Cpu *c, uint32_t handle) {
    uint64_t a = mp_battle_actor(c, handle);
    return a ? world_rd64(a + 0x38) : 0;
}

void mp_entity_place(Cpu *c, uint64_t g, uint32_t handle, const float pos[3], float yaw, float alpha, int move) {
    uint64_t e = mp_entity(c, g, handle), nc = mp_component(c, e, NODE_TYPE), node = nc ? world_rd64(nc + 0x38) : 0;
    if (!node) return;
    float x[3] = {1, 0, 0};
    plat_mem_read(node + 0x60, x, 12);
    float k = sqrtf(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);   // preserve model scale
    k = k > 0.01f && k < 100 ? k : 1;
    float sy = sinf(yaw) * k, cy = cosf(yaw) * k;
    float rot[4] = {0, sinf(yaw / 2), 0, cosf(yaw / 2)};
    float m[16] = {cy, 0, -sy, 0, 0, k, 0, 0, sy, 0, cy, 0, pos[0], pos[1], pos[2], 1};
    if (!world_rd64(node + 0xa8)) {
        // Keep local pos/rot in sync on root nodes so SceneNode::updateWorld (main+0x69ae4) never snaps back to stale (0,0,0).
        memcpy((void *)(uintptr_t)(node + 0x20), pos, 12);
        memcpy((void *)(uintptr_t)(node + 0x30), rot, 16);
    }
    memcpy((void *)(uintptr_t)(node + 0x40), pos, 12);
    memcpy((void *)(uintptr_t)(node + 0x50), rot, 16);
    memcpy((void *)(uintptr_t)(node + 0x60), m, 64);
    uint64_t t = move ? mp_transform(c, g, handle) : 0;
    if (t) {
        memcpy((void *)(uintptr_t)(t + 0x130), pos, 12);
        memcpy((void *)(uintptr_t)(t + 0x140), rot, 16);
    }
    if (alpha >= 0.0f) mp_entity_fade(c, e, alpha);
}

static uint64_t field_animation_driver(Cpu* c, uint64_t e) {
    uint64_t beh = e ? mp_component(c, e, TRANSFORM_TYPE) : 0;
    uint64_t fn = beh ? world_rd64(world_rd64(beh) + 0x108) : 0;
    uint64_t driver = fn ? rt_call(c, fn, 2, beh, (uint64_t)2) : 0;
    // Its tick selects field transitions, including the follower's local walk-stop (main+b4e8a0).
    return driver && world_rd64(world_rd64(driver) + 0x10) == MOD_MAIN_BASE + 0xb4e8a0 ? driver : 0;
}

void mp_anim_read(Cpu *c, uint64_t g, uint32_t handle, uint32_t *hash, uint16_t *time_q, uint16_t *speed_q, int *drawn) {
    *hash = 0, *time_q = 0, *speed_q = 0;
    if (drawn) *drawn = 0;
    uint64_t e = handle ? mp_entity(c, g, handle) : 0;
    if (!e) return;
    uint64_t mc = mp_component(c, e, MOTION_TYPE);
    if (mc) {
        *hash = (uint32_t)rt_call(c, MOD_MAIN_BASE + FN_MOT_HASH, 2, mc, (uint64_t)0);
        rt_call(c, MOD_MAIN_BASE + FN_MOT_TIME, 2, mc, (uint64_t)0);
        float t = 0;
        memcpy(&t, &c->v[0], 4);
        if (isfinite(t) && t >= 0.0f) *time_q = (uint16_t)fmod((double)t * 60.0 + 0.5, 65536.0);
        uint8_t *scratch = (uint8_t *)rt_patch_page() + ARGS;
        float spd = 0;
        memcpy(scratch, &spd, 4);
        if (rt_call(c, MOD_MAIN_BASE + FN_MOT_PARAM_GET, 3, mc, (uint64_t)0, (uint64_t)(uintptr_t)scratch) & 1) {
            memcpy(&spd, scratch, 4);
            *speed_q = mp_motion_speed_pack(spd);
        }
    }
    if (drawn) {
        uint64_t side = mp_side_of(c, g, handle);
        uint32_t fl = 0;
        if (side && plat_mem_read(side + 0x18, &fl, 4)) *drawn = (fl & 0x10) != 0;
    }
}

static uint64_t animation_layer(uint64_t controller) {
    uint64_t begin = world_rd64(controller + 0xa0);
    return begin && world_rd64(controller + 0xa8) > begin ? world_rd64(begin) : 0;
}

static int animation_owns_speed(const MpAnimation* animation) {
    if (!animation->owns_speed) return 0;
    uint64_t param = world_rd64(animation->controller + 0x60);
    uint8_t flags;
    float speed;
    return param && plat_mem_read(param + 0xd, &flags, 1) && (flags & 8) &&
           plat_mem_read(param + 8, &speed, sizeof speed) && speed == mp_motion_speed_unpack(animation->speed_q);
}

static void animation_speed(Cpu* c, uint64_t mc, MpAnimation* animation, uint16_t speed_q, int acquire) {
    if (acquire) {
        uint8_t flags = 0;
        uint64_t params = world_rd64(animation->controller + 0x60);
        animation->owns_speed = params && plat_mem_read(params + 0xd, &flags, 1) && !(flags & 8);
    }
    else if (animation->owns_speed && !animation_owns_speed(animation)) {
        animation->owns_speed = 0;
    }
    if (animation->owns_speed && (acquire || speed_q != animation->speed_q)) {
        float speed = mp_motion_speed_unpack(speed_q);
        memcpy(&c->v[0], &speed, sizeof speed);
        rt_call(c, MOD_MAIN_BASE + FN_MOT_PARAM_SET, 2, mc, (uint64_t)0);
        animation->speed_q = speed_q;
    }
}

static void animation_rate(Cpu* c, uint64_t mc, uint64_t layer, MpAnimation* animation, float scale) {
    float rate;
    if (!layer || !plat_mem_read(layer + 0x90, &rate, sizeof rate) || !isfinite(rate)) return;
    // Respect a new rate from XC3, including an authored pause or slow motion.
    if (rate != animation->applied_rate || animation->base_rate == animation->applied_rate) animation->base_rate = rate;
    animation->applied_rate = animation->base_rate > 0.0f ? animation->base_rate * scale : animation->base_rate;
    if (rate != animation->applied_rate) {
        memcpy(&c->v[0], &animation->applied_rate, sizeof rate);
        rt_call(c, MOD_MAIN_BASE + FN_MOT_RATE, 2, mc, (uint64_t)0);
    }
}

void mp_anim_release(Cpu* c, uint64_t g, uint32_t handle, MpAnimation* animation) {
    if (animation->controller) {
        uint64_t entity = mp_entity(c, g, handle);
        if (animation->field_driver && field_animation_driver(c, entity) == animation->field_driver) {
            *(uint8_t*)(uintptr_t)(animation->field_driver + 8) = 1;
        }
        uint64_t mc = mp_component(c, entity, MOTION_TYPE);
        if (mc && world_rd64(mc + 0x58) == animation->controller) {
            if (animation_owns_speed(animation)) rt_call(c, MOD_MAIN_BASE + FN_MOT_PARAM_CLR, 2, mc, (uint64_t)0);
            if (animation->base_rate != animation->applied_rate) animation_rate(c, mc, animation_layer(animation->controller), animation, 1.0f);
        }
    }
    *animation = (MpAnimation){.drawn = -1};
}

// The battle FSM chooses its own states and evaluates every action marker.
void mp_anim_follow_combat(Cpu* c, uint64_t g, uint32_t body, uint32_t hash, uint16_t time_q, int speed_q, const MpSmooth* motion, MpAnimation* animation) {
    enum { ART = 1, MOVEMENT };
    int mode = speed_q == MP_ANIM_ART ? ART : MOVEMENT;
    if (animation->native_mode != mode && animation->controller) mp_anim_release(c, g, body, animation);
    uint64_t mc = mp_component(c, mp_entity(c, g, body), MOTION_TYPE);
    uint64_t controller = mc ? world_rd64(mc + 0x58) : 0;
    uint64_t layer = controller ? animation_layer(controller) : 0;
    if (!layer || !hash || hash != motion->clip || mp_elapsed_ns(plat_now_ns(), motion->received_ns) > 150000000) {
        if (animation->native_mode) mp_anim_release(c, g, body, animation);
        return;
    }
    int acquire = animation->controller != controller || animation->hash != hash;
    if (acquire) {
        mp_anim_release(c, g, body, animation);
        animation->native_mode = mode;
        animation->controller = controller;
        animation->hash = hash;
    }
    if (mode == MOVEMENT) animation_speed(c, mc, animation, (uint16_t)speed_q, acquire);
    if ((uint32_t)rt_call(c, MOD_MAIN_BASE + FN_MOT_HASH, 2, mc, (uint64_t)0) != hash) {
        animation_rate(c, mc, layer, animation, 1.0f);
        return;
    }
    rt_call(c, MOD_MAIN_BASE + FN_MOT_TIME, 2, mc, (uint64_t)0);
    float local_time;
    memcpy(&local_time, &c->v[0], sizeof local_time);
    float lag = time_q / 60.0f + motion->offset_ms * 0.001f - local_time;
    animation_rate(c, mc, layer, animation, lag > 1.0f / 60 ? 1.0f + fminf(0.10f, lag / 0.25f) : 1.0f);
}

void mp_anim_apply(Cpu *c, uint64_t g, uint32_t handle, uint32_t hash, uint16_t time_q, uint16_t speed_q, int drawn, const MpSmooth *motion, MpAnimation *animation) {
    if (animation->native_mode) mp_anim_release(c, g, handle, animation);
    if (hash != motion->clip) return;
    if (!hash) {
        if (animation->controller) mp_anim_release(c, g, handle, animation);
        return;
    }
    int same = hash == animation->hash && motion->sample_ms == animation->sample_ms && motion->baseline == animation->baseline;
    int stale = same && animation->base_rate != animation->applied_rate && mp_elapsed_ns(plat_now_ns(), motion->received_ns) > 150000000;
    if (same && !stale && (drawn < 0 || animation->drawn == drawn)) return;
    uint64_t e = mp_entity(c, g, handle);
    uint64_t mc = mp_component(c, e, MOTION_TYPE);
    uint64_t controller = mc ? world_rd64(mc + 0x58) : 0;
    uint64_t layer = controller ? animation_layer(controller) : 0;
    if (animation->controller && controller != animation->controller) mp_anim_release(c, g, handle, animation);
    if (!layer) return;
    if (drawn >= 0 && drawn != animation->drawn) {
        uint64_t beh = mp_component(c, e, TRANSFORM_TYPE);
        if (beh) {
            rt_call(c, MOD_MAIN_BASE + FN_DRAWN_SET, 2, beh, (uint64_t)(drawn != 0));
            rt_call(c, MOD_MAIN_BASE + FN_WEAPON_ATTACH, 2, beh, (uint64_t)1);
            animation->drawn = (int8_t)drawn;
        }
    }
    if (stale) {
        animation_rate(c, mc, layer, animation, 1.0f);
        return;
    }
    uint32_t span = motion->sample_ms - animation->sample_ms;
    int changed = hash != animation->hash;
    if (!changed && animation->failed && span < 250) return;
    uint32_t current = (uint32_t)rt_call(c, MOD_MAIN_BASE + FN_MOT_HASH, 2, mc, (uint64_t)0);
    int new_clock = changed || current != hash || !motion->span_ms || motion->baseline != animation->baseline || span > 350 || animation->failed;
    if (new_clock) {
        animation->started_ms = motion->sample_ms;
        animation->phase_rate = 1.0f;
        if (animation->applied_rate != animation->base_rate) animation_rate(c, mc, layer, animation, 1.0f);
    }
    float phase = time_q / 60.0f, advance = phase - animation->time_q / 60.0f;
    float begin = 0.0f, end = 0.0f, period = 0.0f, native_rate = 0.0f;
    if (current == hash) {
        rt_call(c, MOD_MAIN_BASE + FN_MOT_END, 2, mc, (uint64_t)0);
        memcpy(&end, &c->v[0], sizeof end);
        if (end > 0.0f) {
            // XC3 advances this track by dt * rate and wraps within the authored interval (main+1058a5c).
            uint64_t track = world_rd64(layer + 0x10);
            plat_mem_read(track + 0x44, &native_rate, sizeof native_rate);
            if (rt_call(c, MOD_MAIN_BASE + FN_MOT_LOOP, 2, mc, (uint64_t)0) & 1) {
                plat_mem_read(world_rd64(track + 0x28) + 0x20, &begin, sizeof begin);
                period = end - begin;
            }
        }
    }
    int rewind = !new_clock && advance < 0.0f;
    if (rewind && period > 0.0f && advance + period >= -1.0f / 60 && advance + period < 0.002f * span * fmaxf(animation->phase_rate, 1.0f) + 1.0f / 60) {
        advance += period;
        rewind = 0;
    }
    if (!new_clock && !rewind && span) {
        float rate = fmaxf(0.0f, fminf(8.0f, advance * 1000.0f / span));
        animation->phase_rate += fminf(1.0f, span / 80.0f) * (rate - animation->phase_rate);
    }
    float target_time = phase + animation->phase_rate * motion->offset_ms * 0.001f;
    if (period > 0.0f) {
        float wrapped = fmodf(target_time - begin, period);
        target_time = begin + (wrapped < 0.0f ? wrapped + period : wrapped);
    }
    else {
        target_time = fmaxf(0.0f, target_time);
        if (end > 0.0f) target_time = fminf(target_time, end);
    }
    if (current != hash) {
        uint8_t *req = (uint8_t *)rt_patch_page() + PLAY_REQ;
        memset(req, 0, 0x54);
        uint64_t cdef = MOD_MAIN_BASE + STR_C_DEFAULT;
        float neg1 = -1.0f, blend = 0.08f;
        uint32_t white = 0x00ffffffu;
        memcpy(req + 0x00, &cdef, 8);
        memcpy(req + 0x10, &hash, 4);
        memcpy(req + 0x14, &neg1, 4);
        memcpy(req + 0x20, &neg1, 4);
        memcpy(req + 0x28, &target_time, 4);   // XC3 seeds the destination clip before it blends (main+c01600).
        memcpy(req + 0x2c, &neg1, 4);
        memcpy(req + 0x34, &white, 4);
        memcpy(req + 0x38, &white, 4);
        memcpy(req + 0x3c, &white, 4);
        memcpy(req + 0x48, &blend, 4);
        int ok = (int)(rt_call(c, MOD_MAIN_BASE + FN_MOT_PLAY, 3, mc, (uint64_t)(uintptr_t)req, (uint64_t)0) & 1);
        if (!ok) {
            mp_anim_release(c, g, handle, animation);
            animation->failed = 1;
            animation->sample_ms = motion->sample_ms;
            animation->hash = hash;
            return;
        }
    }
    int acquire = !animation->controller;
    if (acquire) {
        uint64_t driver = field_animation_driver(c, e);
        uint8_t enabled = 0;
        if (driver && plat_mem_read(driver + 8, &enabled, 1) && enabled == 1) {
            *(uint8_t*)(uintptr_t)(driver + 8) = 0;
            animation->field_driver = driver;
        }
        animation->controller = controller;
    }
    animation_speed(c, mc, animation, speed_q, acquire);
    rt_call(c, MOD_MAIN_BASE + FN_MOT_TIME, 2, mc, (uint64_t)0);
    float local_time;
    memcpy(&local_time, &c->v[0], sizeof local_time);
    float error = target_time - local_time;
    if (!rewind && period > 0.0f) error = remainderf(error, period);
    float error_seconds = error / fmaxf(0.5f, animation->phase_rate);
    float scale = 1.0f;
    if (!new_clock && !rewind && native_rate > 0.0f && motion->sample_ms - animation->started_ms >= 120 && animation->phase_rate >= 0.25f) {
        float layer_rate = 0.0f;
        plat_mem_read(layer + 0x90, &layer_rate, sizeof layer_rate);
        if (animation->applied_rate > 0.0f && layer_rate == animation->applied_rate) native_rate *= animation->base_rate / animation->applied_rate;
        if (native_rate > 0.0f && fabsf(animation->phase_rate - native_rate) > 0.25f) {
            scale = fmaxf(0.25f, fminf(4.0f, animation->phase_rate / native_rate));
        }
    }
    if (fabsf(error) > 1.0f / 60 && (new_clock || rewind || fabsf(error_seconds) > 0.14f)) {
        memcpy(&c->v[0], &target_time, sizeof target_time);
        rt_call(c, MOD_MAIN_BASE + FN_MOT_SEEK, 2, mc, (uint64_t)0);
    }
    else if (fabsf(error_seconds) > 1.0f / 60) {
        scale *= 1.0f + fminf(0.10f, fmaxf(-0.10f, error_seconds / 0.25f));
    }
    animation_rate(c, mc, layer, animation, scale);
    animation->failed = 0;
    animation->baseline = motion->baseline;
    animation->sample_ms = motion->sample_ms;
    animation->hash = hash;
    animation->time_q = time_q;
}

static int is_avatar_handle(uint32_t handle) {
    for (int i = 0; i < MP_SEEN; i++)
        if (avatars[i].name[0] && avatars[i].handle == handle) return 1;
    return 0;
}

// The ordinal each enemy of the world's list was given (mp.h, mp_foe_ordinals), by handle, so it keeps that ordinal
// while it lives. mp_enemies runs on the world tick and in the hit hook: the lock keeps the two apart.
static struct {
    PlatMutex lock;
    uint64_t world;
    int n;
    uint32_t handle[ENEMY_MAX], type[ENEMY_MAX];
    uint8_t nth[ENEMY_MAX];
} foe_nth = {.lock = PLAT_MUTEX_INIT};

// Numbers the `n` enemies of this world's list (mp_foe_ordinals) and remembers them. `complete`: the list holds every
// enemy of the world, so one missing from it is gone; otherwise the ones not in it are kept as they were.
static void foe_ordinals(uint64_t g, Enemy *out, int n, int complete) {
    MpFoeKey keys[ENEMY_MAX];
    int kept[ENEMY_MAX];
    uint8_t nth[ENEMY_MAX];
    if (n > ENEMY_MAX) n = ENEMY_MAX;
    plat_mutex_lock(&foe_nth.lock);
    if (foe_nth.world != g) {
        foe_nth.world = g;
        foe_nth.n = 0;
    }
    for (int i = 0; i < n; i++) {
        keys[i].type = out[i].type;
        memcpy(keys[i].home, out[i].home, sizeof keys[i].home);
        kept[i] = -1;
        for (int k = 0; k < foe_nth.n; k++)
            if (foe_nth.handle[k] == out[i].handle && foe_nth.type[k] == out[i].type) {
                kept[i] = foe_nth.nth[k];
                break;
            }
    }
    mp_foe_ordinals(keys, kept, n, nth);
    uint32_t old_handle[ENEMY_MAX], old_type[ENEMY_MAX];
    uint8_t old_nth[ENEMY_MAX];
    int old_n = foe_nth.n;
    memcpy(old_handle, foe_nth.handle, sizeof old_handle);
    memcpy(old_type, foe_nth.type, sizeof old_type);
    memcpy(old_nth, foe_nth.nth, sizeof old_nth);
    foe_nth.n = 0;
    for (int i = 0; i < n; i++) {
        out[i].nth = nth[i];
        foe_nth.handle[foe_nth.n] = out[i].handle;
        foe_nth.type[foe_nth.n] = out[i].type;
        foe_nth.nth[foe_nth.n++] = nth[i];
    }
    for (int k = 0; !complete && k < old_n && foe_nth.n < ENEMY_MAX; k++) {
        int listed = 0;
        for (int i = 0; i < n && !listed; i++) listed = out[i].handle == old_handle[k];
        if (listed) continue;
        foe_nth.handle[foe_nth.n] = old_handle[k];
        foe_nth.type[foe_nth.n] = old_type[k];
        foe_nth.nth[foe_nth.n++] = old_nth[k];
    }
    plat_mutex_unlock(&foe_nth.lock);
}

int mp_enemies(uint64_t g, Enemy *out, int max) {
    uint64_t mgr = mp_game_system(g, SYS_ENTITIES), head = mgr + 0x98 + ENEMY_KIND * 0x18ull;
    Enemy proxies[MP_FOES];
    int n = 0, proxy_count = 0;
    uint64_t link = mgr ? world_rd64(head) : 0;
    for (; link && link != head && n < max; link = world_rd64(link)) {
        uint64_t obj = link - 0x70;
        uint32_t h = 0, faction = 0;
        if (!plat_mem_read(obj + 0x34, &h, 4) || !h || is_avatar_handle(h)) continue;
        // Friendly NPCs and stand-in avatars are listed under ENEMY_KIND too, with obj+0x20c == 1.
        if (plat_mem_read(obj + 0x20c, &faction, 4) && faction == 1) continue;
        out[n].handle = h;
        out[n].ai_muted = 0;
        if (plat_mem_read(obj + 0x174, &out[n].type, 4) &&
            plat_mem_read(obj + 0x190, out[n].home, 12) && mp_finite3(out[n].home)) {
            int ordinal = mp_foe_proxy_ordinal(h);
            if (ordinal >= 0) {
                out[n].nth = (uint8_t)ordinal;
                if (proxy_count < MP_FOES) proxies[proxy_count++] = out[n];
                continue;
            }
            out[n].nth = 0;
            n++;
        }
    }
    // A story can create its own enemies after a peer has already supplied temporary copies.
    int native_count = n;
    foe_ordinals(g, out, native_count, !link || link == head);
    for (int index = 0; index < proxy_count && n < max; index++) {
        const Enemy *proxy = &proxies[index];
        int native = 0;
        while (native < native_count && (out[native].type != proxy->type || out[native].nth != proxy->nth || mp_apart(out[native].home, proxy->home) >= 1)) native++;
        if (native == native_count) out[n++] = *proxy;
    }
    return n;
}

// ---- BDAT v4 tables (model rows, visited regions, nearest Skip Travel landmark)

typedef struct { uint64_t at; uint32_t h[9]; } Table;   // header words +8: cols, rows, first_id, -, cols_off, -, rows_off, stride, names_off
typedef struct { int off, size; } Col;

enum {   // murmur3 hashes of BDAT table and column names
    SYS_MAPJUMPLIST = 0x7d09789d, GIMMICK_PLACES = 0xcd94c662, MAP_ID = 0xf96161ce,
    FORMATION_ID = 0xf324975c, GIMMICK_ID = 0xce48890e, COL_X = 0x2814d70c, COL_Y = 0xdd29f651, COL_Z = 0x3dbac09d,
    MAP_JUMP_ID = 0x8d5d1243, LOCATION_NAME = 0x32558214,
};

static uint64_t table_data_from(uint64_t data, uint32_t i) {
    uint64_t entry = data ? world_rd64(data + TABLES + 0x1480 + i * 8ull) : 0;
    return entry ? world_rd64(entry + 0x18) : 0;
}

static int table_at(uint64_t at, Table *t) {
    char magic[4];
    t->at = at;
    return at && plat_mem_read(at, magic, 4) && !memcmp(magic, "BDAT", 4) && plat_mem_read(at + 8, t->h, sizeof t->h);
}

static int table_hashed(const Table *t) {
    uint8_t flag = 1;
    return plat_mem_read(t->at + t->h[8], &flag, 1) && flag == 0;
}

static uint32_t table_name(const Table *t) {
    uint32_t n = 0;
    if (table_hashed(t)) plat_mem_read(t->at + t->h[8] + 1, &n, 4);
    return n;
}

static int table_find(uint64_t data, uint32_t name, Table *t) {
    for (uint32_t i = 0; data && i < TABLES_MAX; i++)
        if (table_at(table_data_from(data, i), t) && table_hashed(t) && table_name(t) == name) return 1;
    return 0;
}

static Col column(const Table *t, uint32_t name) {
    static const uint8_t sizes[14] = {4, 1, 2, 4, 1, 2, 4, 4, 4, 4, 1, 4, 1, 2};
    if (!table_hashed(t)) return (Col){0, 0};
    int off = 0;
    for (uint32_t i = 0; i < t->h[0]; i++) {
        uint8_t e[3];
        uint32_t n = 0;
        if (!plat_mem_read(t->at + t->h[4] + i * 3, e, 3)) break;
        plat_mem_read(t->at + t->h[8] + (e[1] | e[2] << 8), &n, 4);
        int size = sizes[e[0] < 14 ? e[0] : 0];
        if (n == name) return (Col){off, size};
        off += size;
    }
    return (Col){0, 0};
}

static uint32_t cell(const Table *t, uint32_t row, Col c) {
    uint32_t v = 0;
    if (c.size) plat_mem_read(t->at + t->h[6] + row * t->h[7] + c.off, &v, (size_t)c.size);
    return v;
}

static float cell_f(const Table *t, uint32_t row, Col c) {
    uint32_t v = cell(t, row, c);
    float f;
    memcpy(&f, &v, 4);
    return f;
}

// evt.bdat: EVT_listEv (story scenes, ids from 10001), EVT_listFev (field scenes, ids from 15001) and EVT_listQst
// (quest scenes and talks, ids from 16001), each with the event's file name in `name` (a string: an offset into the
// table's strings) and the event the game plays next in `linkID`; the first two also have the story point the scene
// sets in `ScenarioFlag`. Returns the tables that are loaded (bit l for t[l]) and fills t[] with them.
enum { EVT_LIST_EV = 0x23ee284b, EVT_LIST_FEV = 0x25b62687, EVT_LIST_QST = 0xbb0f57a4, EVT_LISTS = 3,
       EVT_NAME = 0xdbaf43f0, EVT_SCENARIO_FLAG = 0xcefbb4dd, EVT_LINK = 0xb2269620,
       EVT_START = 0xe081c101 };   // EVT_START: the story point the event expects when it starts (0: any)
static int evt_lists(uint64_t g, const Table **t) {
    static const uint32_t lists[EVT_LISTS] = {EVT_LIST_EV, EVT_LIST_FEV, EVT_LIST_QST};
    static uint64_t found_data;
    static Table found[EVT_LISTS];
    static int found_ok[EVT_LISTS];
    uint64_t data = mp_game_system(g, SYS_DATA);
    if (!data) return 0;
    int ok = 0;
    for (int l = 0; l < EVT_LISTS; l++) ok |= found_ok[l] << l;
    if (data != found_data || ok != (1 << EVT_LISTS) - 1) {   // looked for again until all are loaded
        ok = 0;
        for (int l = 0; l < EVT_LISTS; l++) ok |= (found_ok[l] = table_find(data, lists[l], &found[l])) << l;
        found_data = data;
    }
    *t = found;
    return ok;
}

// The row of the event named `event` (its file name, as evt_lists keeps it) in list l; -1 when it has none.
static int evt_row(const Table *t, const char *event, size_t len) {
    Col at = column(t, EVT_NAME);
    char name[40];
    if (at.size != 4 || len >= sizeof name) return -1;
    for (uint32_t row = 0; row < t->h[1] && row < 0x4000; row++) {
        if (!plat_mem_read(t->at + t->h[8] + cell(t, row, at), name, len + 1)) continue;
        if (!memcmp(name, event, len) && !name[len]) return (int)row;
    }
    return -1;
}

int mp_event_name(uint64_t g, uint32_t id, char *out, size_t size) {
    const Table *found;
    int ok = id && size ? evt_lists(g, &found) : 0;
    for (int l = 0; ok && l < EVT_LISTS; l++) {
        const Table *t = &found[l];
        Col at = column(t, EVT_NAME);
        if (!(ok >> l & 1) || at.size != 4 || id < t->h[2] || id - t->h[2] >= t->h[1]) continue;
        char name[64] = "";
        if (!plat_mem_read(t->at + t->h[8] + cell(t, id - t->h[2], at), name, sizeof name - 1) || !name[0]) return 0;
        snprintf(out, size, "%s", name);
        return 1;
    }
    return 0;
}

uint32_t mp_event_story_set(uint64_t g, const char *event) {
    const Table *found;
    int ok = event ? evt_lists(g, &found) : 0;
    if (!ok) return 0;
    const char *slash = strrchr(event, '/');
    if (slash) event = slash + 1;
    size_t len = strcspn(event, ".");
    char name[40];
    if (!len || len >= sizeof name) return 0;
    for (int l = 0; l < 2; l++) {
        const Table *t = &found[l];
        Col at = column(t, EVT_NAME), set = column(t, EVT_SCENARIO_FLAG);
        if (!(ok >> l & 1) || at.size != 4 || set.size != 2) continue;
        for (uint32_t row = 0; row < t->h[1] && row < 0x4000; row++) {
            if (!plat_mem_read(t->at + t->h[8] + cell(t, row, at), name, len + 1)) continue;
            if (!memcmp(name, event, len) && !name[len]) return cell(t, row, set);
        }
    }
    return 0;
}

uint32_t mp_event_link(uint64_t g, const char *event, uint32_t *self, char *out, size_t size) {
    const Table *found;
    int ok = event ? evt_lists(g, &found) : 0;
    size_t len = event ? strlen(event) : 0;
    *self = 0;
    for (int l = 0; ok && len && l < EVT_LISTS; l++) {
        const Table *t = &found[l];
        int row = (ok >> l & 1) ? evt_row(t, event, len) : -1;
        if (row < 0) continue;
        *self = t->h[2] + (uint32_t)row;
        uint32_t link = cell(t, (uint32_t)row, column(t, EVT_LINK));
        for (int m = 0; link && m < EVT_LISTS; m++) {
            const Table *u = &found[m];
            Col at = column(u, EVT_NAME);
            if (!(ok >> m & 1) || at.size != 4 || link < u->h[2] || link - u->h[2] >= u->h[1]) continue;
            char name[40] = "";
            if (!plat_mem_read(u->at + u->h[8] + cell(u, link - u->h[2], at), name, sizeof name - 1) || !name[0]) return 0;
            snprintf(out, size, "%s", name);
            return link;
        }
        return 0;
    }
    return 0;
}

uint32_t mp_event_setting(uint64_t g, uint32_t after, uint32_t upto, char *out, size_t size) {
    const Table *found;
    int ok = evt_lists(g, &found);
    // An event that starts at this very point comes first, then the one setting the nearest later point. Run cont292:
    // after point 1466 the story goes on with ev07040100 (starts at 1466, sets 1471), but the movie mv07030100, which
    // sets 1470 on another map and expects no point, was asked for again and again, and the watcher's game stayed at 1466.
    uint32_t best = 0;
    int best_starts = 0;
    for (int l = 0; ok && l < 2; l++) {
        const Table *t = &found[l];
        Col at = column(t, EVT_NAME), set = column(t, EVT_SCENARIO_FLAG), start = column(t, EVT_START);
        if (!(ok >> l & 1) || at.size != 4 || set.size != 2) continue;
        for (uint32_t row = 0; row < t->h[1] && row < 0x4000; row++) {
            uint32_t point = cell(t, row, set);
            int starts = start.size && cell(t, row, start) == after;
            if (point <= after || point > upto || (best && (best_starts > starts || (best_starts == starts && point >= best)))) continue;
            char name[40] = "";
            if (!plat_mem_read(t->at + t->h[8] + cell(t, row, at), name, sizeof name - 1) || !name[0]) continue;
            best = point;
            best_starts = starts;
            snprintf(out, size, "%s", name);
        }
    }
    return best;
}

int mp_buff_icon(uint64_t data, unsigned row) {
    static uint64_t last_data;
    static int16_t icon[MP_STATUS_ROW_MAX + 1];   // stored as the atlas index + 1
    if (!data || row > MP_STATUS_ROW_MAX) return -1;
    if (data != last_data) {
        memset(icon, 0, sizeof icon);
        last_data = data;
    }
    if (!icon[row]) {
        // BattleStatusHolder::applyStatus reads BTL_BuffDeBuff (table 0x3f). Icon indexes icon_enhance.wilay.
        Table table;
        uint8_t value;
        if (!table_at(table_data_from(data, 0x3f), &table) || row - table.h[2] >= table.h[1] || table.h[7] <= 0x3c) return -1;
        uint64_t offset = table.h[6] + (uint64_t)(row - table.h[2]) * table.h[7] + 0x3c;
        if (!plat_mem_read(table.at + offset, &value, sizeof value)) return -1;
        icon[row] = value + 1;
    }
    return icon[row] - 1;
}

static void region_read(uint64_t g, uint16_t out[2]) {
    uint64_t data = mp_game_system(g, SYS_DATA);
    Table t;
    out[0] = out[1] = 0;
    for (uint32_t i = 0; data && i < TABLES_MAX; i++)
        if (table_at(table_data_from(data, i), &t) && column(&t, LOCATION_NAME).size && column(&t, MAP_JUMP_ID).size) {
            out[0] = (uint16_t)t.h[2];
            out[1] = (uint16_t)t.h[1];
            return;
        }
}

// The game keeps a visited bit per location row at FLAG_VISITED + row - 1 of the 1-bit flags. FLAG_VISITED was 64 too
// high until run cont208: on Eve's game the City's rows 1201..1248 (map 24) had their bits at 1137..1184, among them
// City Entrance, where the party had come back after every defeat.
static int been_to(uint64_t g, const uint16_t region[2]) {
    uint64_t data = mp_game_system(g, SYS_DATA);
    if (!data || !region[0] || !region[1]) return 0;
    uint32_t start = FLAG_VISITED + (uint32_t)region[0] - 1;
    uint32_t limit = (FLAGS_END - FLAGS_1BIT) * 8u;
    uint32_t end = start + region[1];
    if (end > limit) end = limit;
    uint64_t flags = data + FLAGS_1BIT;
    for (uint32_t i = start; i < end; i++) {
        uint32_t word = 0;
        if (plat_mem_read(flags + i / 32 * 4ull, &word, 4) && (word >> (i % 32) & 1)) return 1;
    }
    return 0;
}

static uint32_t jump_near(uint64_t g, uint32_t map, const float near[3]) {
    uint64_t data = mp_game_system(g, SYS_DATA);
    Table jumps, places;
    uint32_t forms[256], n = 0;
    if (!data || !table_find(data, SYS_MAPJUMPLIST, &jumps)) return 0;
    Col j_map = column(&jumps, MAP_ID), j_form = column(&jumps, FORMATION_ID);
    if (!j_map.size || !j_form.size) return 0;
    for (uint32_t r = 0; r < jumps.h[1] && n < 256; r++)
        if (cell(&jumps, r, j_map) == map && cell(&jumps, r, j_form)) forms[n++] = cell(&jumps, r, j_form);
    if (!n || !table_find(data, GIMMICK_PLACES, &places)) return n ? forms[0] : 0;
    Col id = column(&places, GIMMICK_ID), x = column(&places, COL_X), y = column(&places, COL_Y), z = column(&places, COL_Z);
    if (!id.size || !x.size || !y.size || !z.size) return forms[0];
    uint32_t best = forms[0];
    float best_d = INFINITY;
    for (uint32_t r = 0; r < places.h[1]; r++) {
        uint32_t f = cell(&places, r, id);
        for (uint32_t k = 0; k < n; k++) {
            if (forms[k] != f) continue;
            float p[3] = {cell_f(&places, r, x), cell_f(&places, r, y), cell_f(&places, r, z)};
            float dd = mp_dist2(p, near);
            if (dd < best_d) {
                best_d = dd;
                best = f;
            }
        }
    }
    return best;
}

static uint32_t model_row(uint64_t g, int chr) {
    Table t;
    if (chr <= 0 || chr >= 128) return 0;
    if (model_rows[chr]) return model_rows[chr] == ~0u ? 0 : model_rows[chr];
    uint64_t data = mp_game_system(g, SYS_DATA);
    if (!data || !table_at(table_data_from(data, MODEL_TABLE), &t)) return 0;
    for (uint32_t i = 0; i < t.h[1]; i++) {
        uint8_t kind[2];
        if (plat_mem_read(t.at + t.h[6] + i * t.h[7] + 0x10, kind, 2) && (kind[0] == 2 || kind[0] == 3) && kind[1] == chr)
            return model_rows[chr] = t.h[2] + i;
    }
    model_rows[chr] = ~0u;
    return 0;
}

// An enemy's category, FLD_EnemyData's CatMain (column hash murmur3 "CatMain"): 0 for most enemies, 1 for the story's
// bosses (Ethel's and Cammuravi's Ferronis, Moebius O & P), 2 for Unique Monsters; -1 when the row is not read.
enum { FLD_ENEMY_DATA = 0xbc, FLD_CAT_MAIN = 0xab8d5038 };
int mp_foe_category(uint64_t g, uint32_t fld_id) {
    uint64_t data = mp_game_system(g, SYS_DATA);
    Table t;
    if (!data || !fld_id || !table_at(table_data_from(data, FLD_ENEMY_DATA), &t) || fld_id < t.h[2] || fld_id - t.h[2] >= t.h[1]) return -1;
    Col cat = column(&t, FLD_CAT_MAIN);
    return cat.size ? (int)cell(&t, fld_id - t.h[2], cat) : -1;
}

// Localized enemy display name (FLD_EnemyData 0xbc +0x4d -> msg_enemy_name 0x256 +0x06), cached per fld_id.
typedef struct { uint32_t id; char name[64]; } FoeNameEnt;
static FoeNameEnt foe_names[64];
static uint32_t foe_names_next;

static void mp_foe_name_clear(void) {
    memset(foe_names, 0, sizeof foe_names);
    foe_names_next = 0;
}

void mp_foe_name(uint64_t g, uint32_t fld_id, char out[64]) {
    out[0] = 0;
    if (!fld_id) return;
    for (int i = 0; i < 64; i++)
        if (foe_names[i].id == fld_id) {
            memcpy(out, foe_names[i].name, 64);
            return;
        }
    uint64_t data = mp_game_system(g, SYS_DATA);
    Table ft, mt;
    uint16_t msg_id = 0;
    if (data && table_at(table_data_from(data, 0xbc), &ft) && fld_id >= ft.h[2] && fld_id - ft.h[2] < ft.h[1])
        plat_mem_read(ft.at + ft.h[6] + (uint64_t)(fld_id - ft.h[2]) * ft.h[7] + 0x4d, &msg_id, 2);
    if (msg_id > 0) {
        // Message tables live at data + TABLES + idx*8 directly (raw BDAT header, no +0x1480 or +0x18 wrapper).
        uint64_t msg_bdat = world_rd64(data + TABLES + 0x256 * 8ull);
        if (table_at(msg_bdat, &mt) && msg_id >= mt.h[2] && msg_id - mt.h[2] < mt.h[1]) {
            uint32_t so = 0;
            if (plat_mem_read(mt.at + mt.h[6] + (uint64_t)(msg_id - mt.h[2]) * mt.h[7] + 0x06, &so, 4) && so > 0) {
                char buf[64] = {0};
                for (int k = 0; k < 63; k++) {
                    if (!plat_mem_read(mt.at + mt.h[8] + so + (uint64_t)k, &buf[k], 1) || !buf[k]) break;
                }
                buf[63] = 0;
                memcpy(out, buf, 64);
            }
        }
    }
    if (!out[0]) snprintf(out, 64, "#%u", fld_id);
    uint32_t slot = foe_names_next++ % 64;
    foe_names[slot].id = fld_id;
    memcpy(foe_names[slot].name, out, 64);
}

// ---- reading this player's pose, time and roster

static int clock_read(uint64_t g) {
    uint16_t hm[2];
    uint64_t sys = mp_game_system(g, SYS_TIME);
    return sys && plat_mem_read(sys + 0x34, hm, 4) && hm[0] < 24 && hm[1] < 60 ? hm[0] * 60 + hm[1] : -1;
}

static void clock_set(uint64_t g, int minutes) {
    uint64_t sys = mp_game_system(g, SYS_TIME);
    uint16_t hm[2] = {(uint16_t)(minutes / 60), (uint16_t)(minutes % 60)};
    if (sys) memcpy((void *)(uintptr_t)(sys + 0x34), hm, 4);
}

// Bits of characters this game's party holds; frozen during battle (Ouroboros replaces its pair).
static int party_has(uint64_t g, int battle) {
    const char *override = cfg_get("XC3_MP_HAS");
    if (override) return (int)strtol(override, NULL, 0);
    uint64_t party = mp_party_of(g), data = mp_game_system(g, SYS_DATA);
    uint32_t n = 0;
    uint16_t id = 0;
    if (battle || !party || !data || !plat_mem_read(party + 0xaf0, &n, 4) || !n) return ps.has_cached;
    int h = 0;
    for (uint32_t i = 0; i < n && i < MP_CHARS; i++)
        if (plat_mem_read(data + 0xf328 + i * 2ull, &id, 2) && mp_slot_of(id) >= 0) h |= 1 << mp_slot_of(id);
    return ps.has_cached = mp_own_party_has(data, h);
}

static uint64_t leader(Cpu *c, uint64_t g, int *chr, uint32_t *handle_out) {
    uint64_t party = mp_party_of(g), data = mp_game_system(g, SYS_DATA);
    uint32_t n = 0, i = 0, handle = 0;
    uint16_t id = 0;
    if (!party || !data || !plat_mem_read(party + 0xaf0, &n, 4) || !plat_mem_read(party + 0x54, &i, 4) ||
        i >= n || i >= 16 || !plat_mem_read(party + 0x70 + i * 0xc0ull, &handle, 4))
        return 0;
    // Check fused Ouroboros bodies first (XC3 appends Ouroboros past slot 6 in party records, where 0xf328 has no entry).
    for (int pair = 0; pair < 3; pair++) {
        uint64_t at = 0;
        uint32_t bh = 0;
        int slot = mp_fused(pair, &at);
        if (slot >= 0 && plat_mem_read(at + LINK_BODY, &bh, 4) && bh == handle) {
            id = (uint16_t)(slot + 1);
            break;
        }
    }
    if (!id && (i >= MP_CHARS || !plat_mem_read(data + 0xf328 + i * 2ull, &id, 2))) return 0;
    *chr = id;
    if (handle_out) *handle_out = handle;
    return mp_transform(c, g, handle);
}

static int pose_read(Cpu *c, uint64_t g, MpPose *p, int staged) {
    int chr = -1;
    uint32_t lead_h = 0;
    uint64_t t = leader(c, g, &chr, &lead_h), map = world_rd64(world_rd64(g + 0x1a8) + 0x4c8);
    if (!map || chr < 0 || chr > 127 || !read_transform(t, p->pos, &p->yaw) || !plat_mem_read(map + 0xb8, &p->map, 4) || !p->map)
        return 0;
    p->sample_ms = (uint32_t)(plat_now_ns() / 1000000);
    mp_support_read(p);
    int drawn = 0;
    mp_anim_read(c, g, lead_h, &p->mot_hash, &p->mot_time_q, &p->move_speed_q, &drawn);
    if (drawn) p->flags |= MP_POSE_DRAWN;
    int clock = clock_read(g);
    // A map without landmarks has no table to find: look again once a second, the search reads every table.
    if (p->map != ps.region_map || (!ps.region[1] && p->sample_ms - ps.region_ms >= 1000)) {
        region_read(g, ps.region);
        ps.region_map = p->map;
        ps.region_ms = p->sample_ms;
    }
    memcpy(p->region, ps.region, sizeof ps.region);
    p->chr = (int8_t)chr;
    p->watching = ps.watching;
    if (clock >= 0) {
        p->clock = (uint16_t)clock;
        p->flags |= MP_POSE_CLOCK;
    }
    uint64_t ws = mp_game_system(g, SYS_WEATHER);
    if (ws) plat_mem_read(ws + 0xf58, &p->weather, 1);
    int battle = mp_in_battle_now(g);
    if (battle) {
        p->flags |= MP_POSE_BATTLE;
        if (!staged) p->foes_n = (uint8_t)mp_foes_read(c, g, p->pos, p->foes);
    } else {
        mp_foes_clear();
    }
    // A cutscene can temporarily replace the playable roster with its cast.
    if (!staged) {
        mp_client_state(mp_slot_of(chr), battle, party_has(g, battle));
    }
    return 1;
}

// ---- stand-ins for non-party players on this map. A player outside this player's party is one actor of its own: a
// translucent copy of the character they control, which is in no party, battle or HUD of this game, has no collision
// and cannot be targeted. No body of this game's party is ever used for them.
enum { AVATAR_FADE_MS = 2 * MP_SHOW_FADE_MS };

static void avatar_remove(Cpu *c, uint64_t g, Avatar *a) {
    if (mp_alive(c, g, a->handle)) rt_call(c, MOD_MAIN_BASE + FN_REMOVE, 2, g + 0x208, (uint64_t)a->handle);
    memset(a, 0, sizeof *a);
}

// The figures' handles, for the battle's filters (mp_figures_set): after any change of the figures.
static void publish_figures(void) {
    uint32_t handles[MP_SEEN];
    char names[MP_SEEN][MP_NAME];
    int n = 0;
    for (int i = 0; i < MP_SEEN; i++) {
        if (!avatars[i].handle) continue;
        handles[n] = avatars[i].handle;
        memcpy(names[n++], avatars[i].name, MP_NAME);
    }
    mp_figures_set(handles, (const char (*)[MP_NAME])names, n);
}

static Avatar *avatar_for(const char *name) {
    Avatar *free_slot = NULL;
    for (int i = 0; i < MP_SEEN; i++) {
        if (avatars[i].name[0] && mp_name_eq(avatars[i].name, name)) return &avatars[i];
        if (!avatars[i].name[0] && !free_slot) free_slot = &avatars[i];
    }
    return free_slot;
}

// Pure cosmetic PC/Hero model stand-in via FN_SPAWN: no EnemyAI, physics or skirmish-ally registration, so non-party
// players never collide with or perturb the local player's own party members. Its battler is the base class, whose
// side (v+0x80) is null: see avatar_drivers_off.
static uint32_t spawn_avatar(Cpu *c, uint64_t g, const MpPose *p) {
    uint32_t row = model_row(g, p->chr);
    if (!row) return 0;
    uint8_t *args = (uint8_t *)rt_patch_page() + ARGS;
    uint32_t spec[4] = {row, 0x3f800000 /* scale 1.0 */, 0, 0};
    memcpy(args, spec, sizeof spec);
    return (uint32_t)rt_call(c, MOD_MAIN_BASE + FN_SPAWN, 2, g + 0x208, (uint64_t)(uintptr_t)args);
}

// Keeps the stand-in's behaviour drivers off. One of them runs the motion states, picked from the kind of clip
// playing, and the state for one clip kind (its update, main+0xb7cfd0) reads the battler's side without a null test:
// a stand-in has the base battler, whose side is null, so a clip of that kind crashed the game showing it. The
// stand-in's place and clips come from avatar_motion, so its drivers have nothing to add. The behaviour's update
// (main+0xb19f60) walks the pointers at +0x2b0, counted at +0x2c8, and skips a driver whose byte +8 is 0. The game
// adds a new entity's drivers over its first frames, so this runs every frame.
static void avatar_drivers_off(Cpu *c, uint64_t g, uint32_t handle) {
    uint64_t e = mp_entity(c, g, handle), beh = e ? mp_component(c, e, TRANSFORM_TYPE) : 0, drivers[3];
    uint32_t n = 0;
    if (!beh || !plat_mem_read(beh + 0x2c8, &n, 4) || n > 3 || !plat_mem_read(beh + 0x2b0, drivers, sizeof drivers)) return;
    for (uint32_t i = 0; i < n; i++)
        if (drivers[i]) *(uint8_t *)(uintptr_t)(drivers[i] + 8) = 0;
}

// Keeps the stand-in out of the world's collision. Its factory (main+0xbdd040, called for the class FN_SPAWN builds)
// adds a node, a model, a fade component, a behaviour and the base battler, and no collision component was seen on
// one; should a model row bring one, it is switched off here like a held party body's (mp_combat.c, mute_collision),
// so nothing can ever bump into another player. Returns 1 when there was one to switch off.
static int avatar_collision_off(Cpu *c, uint64_t g, uint32_t handle) {
    uint64_t physics = mp_component(c, mp_entity(c, g, handle), PHYS_TYPE);
    uint8_t enabled = 0;
    if (!physics) return 0;
    if (plat_mem_read(physics + 0x30, &enabled, 1) && (enabled & 1))
        rt_call(c, world_rd64(world_rd64(physics) + 0x18), 2, physics, (uint64_t)0);
    return 1;
}

// The stand-in's opacity: half for a player outside the party (GHOST, as the enemies they fight), over a fade in
// from its first frame and a fade out once its player is out of sight.
static float avatar_alpha(const Avatar *a, uint64_t now_ns) {
    float full = a->member ? 1.0f : GHOST, t = (float)mp_elapsed_ns(now_ns, a->since_ns) / (AVATAR_FADE_MS * 1e6f);
    if (a->gone_ns) t = 1.0f - (float)mp_elapsed_ns(now_ns, a->gone_ns) / (AVATAR_FADE_MS * 1e6f);
    return full * (t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t);
}

static void avatar_motion(Cpu *c, uint64_t g, Avatar *a, const MpPeer *peer) {
    const MpPose *p = &peer->pose;
    uint64_t now_ns = plat_now_ns();
    avatar_drivers_off(c, g, a->handle);
    int collided = avatar_collision_off(c, g, a->handle);
    mp_smooth_step(&a->sm, p->pos, p->yaw, p->mot_hash, p->baseline, p->sample_ms, peer->sample_ns, peer->ns, now_ns);
    mp_entity_place(c, g, a->handle, a->sm.pos, a->sm.yaw, avatar_alpha(a, now_ns), 1);
    mp_anim_apply(c, g, a->handle, p->mot_hash, p->mot_time_q, p->move_speed_q, -1, &a->sm, &a->animation);
    int faded_in = mp_elapsed_ns(now_ns, a->since_ns) >= AVATAR_FADE_MS * 1000000ull;
    // Once it has faded in, when the game has added all its components: what this actor is, for the run's log.
    if (!a->reported && faded_in) {
        a->reported = 1;
        rt_log("mp: %s is shown as an actor of their own (entity %#x, %s, %s, in no party slot)", a->name, a->handle,
               !mp_entity_part(mp_entity(c, g, a->handle), FADE_VTABLE) ? "NOT translucent: no fade component"
               : a->member ? "solid: a member of this party" : "translucent",
               collided ? "its collision switched off" : "no collision component");
    }
    // A figure is no battle actor, so nothing of a battle reaches it (mp_combat.c, figure_of); should the game ever
    // make it one, the log says so.
    if (!a->battle_said && mp_in_battle_now(g) && mp_battle_actor(c, a->handle)) {
        a->battle_said = 1;
        rt_log("mp: %s's figure (entity %#x) is a battle actor here: its hits and heals are dropped (mp_combat.c, filter_hit)", a->name, a->handle);
    }
    // A member's figure is drawn at full opacity once it has faded in: what else holds it translucent, and the fix where
    // the channel is ours (mp_combat.c, fade_audit, does the same for the party's bodies).
    MpFadeRead f;
    uint64_t e = a->member && faded_in ? mp_entity(c, g, a->handle) : 0;
    int channel = -1, why = e && mp_entity_fade_read(c, e, &f) ? mp_fade_why(f.ch, f.flags, f.animating, f.model, 0, &channel) : MP_FADE_SOLID;
    // A latched model is told again once that has lasted MP_FADE_HELD_MS, as fade_audit does.
    if (why != MP_FADE_LATCHED) a->latched_ns = 0;
    else if (!a->latched_ns) a->latched_ns = now_ns | 1;
    if (why == MP_FADE_LATCHED && mp_elapsed_ns(now_ns, a->latched_ns) < MP_FADE_HELD_MS * 1000000ull) why = MP_FADE_SOLID;
    if (why == MP_FADE_LEFT || why == MP_FADE_LATCHED) {
        mp_entity_fade_set(c, e, MP_FADE_OURS, 1.0f);
        a->latched_ns = 0;
    }
    if (why != MP_FADE_SOLID && mp_log_due(&a->audit_ns, now_ns, MP_FADE_LOG_MS))
        rt_log("mp: %s's figure (a member of this party, entity %#x) is drawn at %.2f opacity here: %s (channel %d); "
               "channels %.2f %.2f %.2f %.2f %.2f %.2f, model %.2f, fading %#x%s", a->name, a->handle,
               f.model >= 0.0f ? f.model : mp_fade_alpha(f.ch, f.flags), mp_fade_why_text(why), channel, f.ch[0], f.ch[1],
               f.ch[2], f.ch[3], f.ch[4], f.ch[5], f.model, f.animating,
               why == MP_FADE_LEFT || why == MP_FADE_LATCHED ? "; our channel set to 1" : "; left to the game");
}

// Whether the player still counts as in sight: MP_SHOW_ENTER_M to appear, MP_SHOW_LEAVE_M to go (mp_show_near), so
// a player at the limit does not make the actor appear and go every frame.
static int avatar_near(const char *name, const float me[3], const float at[3]) {
    const Avatar *a = avatar_for(name);
    return mp_show_near(a && a->handle && mp_name_eq(a->name, name) && !a->gone_ns, mp_dist2(me, at));
}

static uint32_t avatar_place(Cpu *c, uint64_t g, const MpPeer *peer, int member) {
    const char *name = peer->name;
    const MpPose *p = &peer->pose;
    Avatar *a = avatar_for(name);
    if (!a) return 0;
    if (a->handle && (a->chr != p->chr || !mp_alive(c, g, a->handle))) avatar_remove(c, g, a);
    snprintf(a->name, sizeof a->name, "%s", name);
    a->seen = 1;
    if (a->handle && a->member != (uint8_t)member)
        rt_log("mp: %s's figure (entity %#x) is %s from now", name, a->handle,
               member ? "solid: they are a member of this party" : "translucent: they are no member of this party");
    a->member = (uint8_t)member;
    if (!a->handle) {
        a->handle = spawn_avatar(c, g, p);
        a->chr = p->chr;
        a->animation = (MpAnimation){.drawn = -1};
        a->sm.target_ns = 0;
        a->since_ns = plat_now_ns();
        a->reported = 0;
        if (a->handle) rt_log("mp: %s stands in as character %d (entity %#x)", name, p->chr, a->handle);
    }
    else if (a->gone_ns) {
        // Back in sight during its fade out: fades in again from the opacity it has.
        uint64_t now_ns = plat_now_ns(), fade = AVATAR_FADE_MS * 1000000ull, gone = mp_elapsed_ns(now_ns, a->gone_ns);
        a->since_ns = now_ns - (gone < fade ? fade - gone : 0);
    }
    a->gone_ns = 0;
    // An actor of this game's party is never a stand-in; mp_body_claim also proves it for the log.
    if (a->handle && mp_body_claim(a->handle, name)) avatar_motion(c, g, a, peer);
    return a->handle;
}

// ---- sky sync, follow leader, wipe handling, own characters & watching

static void sky_follow(Cpu *c, uint64_t g, const MpParty *party, const char *name, const MpPose *p, uint32_t my_map) {
    if (!party->n || !mp_name_eq(party->m[0].name, name) || world_event() || p->event[0] || (p->flags & MP_POSE_PAUSED))
        return;
    if (p->flags & MP_POSE_CLOCK) {
        int mine = clock_read(g), off = abs((int)p->clock - mine);
        if (mine >= 0 && off > CLOCK_SLACK && off < 24 * 60 - CLOCK_SLACK) {
            clock_set(g, p->clock);
            rt_log("mp: the time follows %s, the party's leader: %02d:%02d", name, p->clock / 60, p->clock % 60);
        }
    }
    uint64_t sys = mp_game_system(g, SYS_WEATHER), easing = 0;
    uint32_t row = 0, *arg = (uint32_t *)((uint8_t *)rt_patch_page() + ARGS);
    float hold = WEATHER_HOLD;
    if (!sys || !p->weather || !plat_mem_read(sys + 0xf58, &row, 4) || !plat_mem_read(sys + 0x150, &easing, 8)) return;
    memcpy((void *)(uintptr_t)(sys + 0x178), &hold, 4);
    if (row == p->weather) {
        sky.asked_weather = 0;
        return;
    }
    if (easing || (sky.asked_weather == p->weather && sky.asked_map == my_map)) return;
    *arg = p->weather;
    rt_call(c, MOD_MAIN_BASE + FN_WEATHER, 2, sys, (uint64_t)(uintptr_t)arg);
    sky.asked_weather = p->weather;
    sky.asked_map = my_map;
    rt_log("mp: the weather follows %s, the party's leader: %u", name, p->weather);
}

static int is_down(Cpu *c, uint64_t g, uint32_t h) {
    uint64_t st = mp_stats(c, g, h);
    uint32_t hp = 0;
    return st && plat_mem_read(st + HP, &hp, 4) && !hp;
}

int mp_game_party_down(Cpu *c, uint64_t g, int mode, unsigned away) {
    int slots = mode == MP_MODE_BASE ? 6 : mp_chars(mode), any = 0;
    for (int s = 0; s < slots; s++) {
        if (away >> s & 1) continue;
        uint32_t h = mp_member_of(g, s);
        if (!h || !mp_stats(c, g, h)) continue;
        any = 1;
        if (!is_down(c, g, h)) return 0;
    }
    return any;
}

// Skip Travel to the landmark of `map` nearest `pos`, as Follow does; 0 when the map has no landmark to go to.
int mp_game_jump_near(Cpu *c, uint64_t g, uint32_t map, const float pos[3]) {
    uint32_t formation = jump_near(g, map, pos);
    if (!formation) return 0;
    world_jump(c, g, map, formation);
    fl.jumped = plat_now_ns();
    return 1;
}

static int follow(Cpu *c, uint64_t g, const MpView *v, const MpPose *me) {
    const MpPose *lead = NULL;
    const char *name = v->party.n ? v->party.m[0].name : "";
    for (int i = 0; *name && i < v->peers_n; i++)
        if (mp_name_eq(v->peers[i].name, name)) lead = &v->peers[i].pose;
    int away = lead && lead->map != me->map, been = away && been_to(g, lead->region);

    uint64_t now = plat_now_ns();
    int switching = own_st.asked_at && mp_elapsed_ns(now, own_st.asked_at) < SWITCH_WAIT;
    int ok = !(me->flags & MP_POSE_BATTLE) && !world_event() && !switching && (!fl.jumped || mp_elapsed_ns(now, fl.jumped) > FOLLOW_WAIT);
    int can = been && ok;

    int down = v->party.n && (me->flags & MP_POSE_BATTLE), any_member = 0;
    int wipe_slots = v->party.mode == MP_MODE_BASE ? 6 : mp_chars(v->party.mode);
    for (int s = 0; down && s < wipe_slots; s++) {
        uint32_t h = mp_member_of(g, s);
        if (!h || !mp_stats(c, g, h)) continue;
        any_member = 1;
        down = is_down(c, g, h);
    }
    if (down && any_member) fl.wiped = now;
    int due = fl.wiped && mp_elapsed_ns(now, fl.wiped) > WIPE_WAIT;
    int after = due && ok && lead && !strcmp(cfg_value("XC3_MP_WIPE"), "leader") &&
                (away ? been : mp_dist2(lead->pos, me->pos) > TAG_RANGE * TAG_RANGE);
    if (!v->party.n || (due && ok && lead) || (fl.wiped && mp_elapsed_ns(now, fl.wiped) > WIPE_WAIT * 3)) fl.wiped = 0;

    plat_mutex_lock(&ui_lock);
    snprintf(ui.follow_name, MP_NAME, "%s", can ? name : "");
    int go = after || (can && (ui.follow_asked || mp_test_enabled("XC3_MP_FOLLOW")));
    ui.follow_asked = 0;
    plat_mutex_unlock(&ui_lock);

    uint32_t formation = go && lead ? jump_near(g, lead->map, lead->pos) : 0;
    if (!formation) return 0;
    rt_log("mp: following %s to map %u (formation %08x)", name, lead->map, formation);
    world_jump(c, g, lead->map, formation);
    fl.jumped = plat_now_ns();
    return 1;
}

// A watcher's view is the watched character, which its holder's pose places only while the two are in range
// (mp_mates_motion_apply). Farther away on the same map nothing places it, and a watcher, who moves nobody, would stay
// behind for good: in run cont64 Dee's game, brought to the supply crate for a scene of Ann's that it never started,
// stood there 600 m behind the party. Once the holder has been out of range for WATCH_FAR_MS in the field, the watched
// character goes to its holder: by Skip Travel to the landmark nearest them when they are more than twice the show range
// away (the place is written directly, so the ground there must be loaded: the game loads it around the leader), then
// by placing it where the holder is.
enum { WATCH_FAR_MS = 3000 };
static void watch_follow(Cpu *c, uint64_t g, const MpView *v, const MpPose *me, int spectating) {
    static uint64_t far_since, placed_at;
    uint64_t now = plat_now_ns();
    int slot = mp_slot_of(me->chr), holder = spectating && slot >= 0 && slot < MP_CHARS ? v->party.owner[slot] : -1;
    const MpPose *p = NULL;
    for (int i = 0; holder >= 0 && holder < v->party.n && i < v->peers_n; i++)
        if (mp_name_eq(v->peers[i].name, v->party.m[holder].name)) p = &v->peers[i].pose;
    int settled = !fl.jumped || mp_elapsed_ns(now, fl.jumped) > 10 * SEC_NS;   // a jump loads for some seconds
    int far = settled && p && p->map == me->map && !mp_in_range(me->pos, p->pos) && !world_event() && !mp_in_chain() &&
              !(me->flags & MP_POSE_BATTLE) && !(p->flags & (MP_POSE_BATTLE | MP_POSE_PAUSED)) && !p->event[0];
    if (!far) {
        far_since = 0;
        return;
    }
    if (!far_since) far_since = now;
    uint64_t wait = WATCH_FAR_MS * 1000000ull;
    uint32_t body = mp_body_of(g, slot);
    if (!body || mp_elapsed_ns(now, far_since) < wait || (placed_at && mp_elapsed_ns(now, placed_at) < wait)) return;
    float d = sqrtf(mp_dist2(me->pos, p->pos));
    uint32_t formation = d > 2 * TAG_RANGE && (!fl.jumped || mp_elapsed_ns(now, fl.jumped) > FOLLOW_WAIT) ? jump_near(g, me->map, p->pos) : 0;
    rt_log("mp: this player watches %s, whose member %s is %.0f m away on this map: the view goes there%s",
           mp_char_name(v->party.mode, slot), v->party.m[holder].name, d, formation ? " by Skip Travel to the nearest landmark" : "");
    if (formation) {
        world_jump(c, g, me->map, formation);
        fl.jumped = now;
    } else {
        mp_entity_place(c, g, body, p->pos, p->yaw, 1, 1);
    }
    placed_at = now;
    far_since = 0;
}

static int switch_character(Cpu *c, uint64_t g, uint32_t current, uint32_t next, int battle) {
    // Native leader switching dereferences both MotionComponents (main+d5c9b4).
    if (!current || !next || !mp_component(c, mp_entity(c, g, current), MOTION_TYPE) || !mp_component(c, mp_entity(c, g, next), MOTION_TYPE)) return 0;
    if (battle) {
        uint64_t manager = world_rd64(world_rd64(MOD_MAIN_BASE + BATTLE));
        if (!manager) return 0;
        rt_call(c, MOD_MAIN_BASE + FN_SWITCH, 4, manager, (uint64_t)next, (uint64_t)0, (uint64_t)0);
    }
    else {
        // FN_LEAD queues a request (main+0xd5c53c) that a later frame carries out (main+0xd5c668): it switches from
        // the field's own controlled character (FN_CONTROLLED, taken when it is asked), not from `current`, the
        // party's lead the pose reads, and it calls the transform of both (TRANSFORM_TYPE, virtual +0x108) without a
        // null check. In run cont110 the story event that brings the party into Colony Lambda changed the guest
        // (character 8 to 9); right after it, Bea's game asked to go from the guest to Taion and Dee's from the guest
        // to Lanz, and both games read address 0 there. So the field's own character must be `current`, with a
        // transform, and so must `next`; until then the switch waits.
        static uint64_t said_at;
        uint32_t from = (uint32_t)rt_call(c, MOD_MAIN_BASE + FN_CONTROLLED, 1, g + 0x208);
        int from_ok = from && mp_component(c, mp_entity(c, g, from), TRANSFORM_TYPE);
        int next_ok = mp_component(c, mp_entity(c, g, next), TRANSFORM_TYPE) != 0;
        if (from != current || !from_ok || !next_ok) {
            uint64_t now = plat_now_ns();
            if (!said_at || mp_elapsed_ns(now, said_at) > 5 * SEC_NS) {
                said_at = now;
                rt_log("mp: a switch to entity %#x waits: the field controls %#x (%s), the party's lead is %#x%s", next, from,
                       !from ? "none" : from_ok ? "with a transform" : "without a transform", current,
                       next_ok ? "" : "; the new character has no transform");
            }
            return 0;
        }
        rt_call(c, MOD_MAIN_BASE + FN_LEAD, 2, g + 0x208, (uint64_t)next);
    }
    return 1;
}

enum { SCENE_SETTLE_MS = 2000 };
#define SCENE_SETTLE_NS (SCENE_SETTLE_MS * 1000000ull)
// The last frame the world was staged (an event, its loading, a fixed camera): set by the frame update, which does not
// reach own_characters while staged, so world_event() is never seen there.
static uint64_t staged_seen_ns;

// Returns 1 when this player has no playable owned character and is temporarily spectating.
static int own_characters(Cpu *c, uint64_t g, const MpView *v, const MpPose *me) {
    const MpParty *party = &v->party;
    uint64_t now = plat_now_ns(), at;
    int i = mp_me_in(party), cur = mp_slot_of(me->chr);
    plat_mutex_lock(&ui_lock);
    int watch_req = ui.watch_asked;
    ui.watch_asked = 0;
    static uint64_t no_character_ns;   // since when the roster has left this player no character (mp_watch_settled)
    if (i < 0) {
        ui.spectating = 0;
        ui.has_reassign = 0;
        no_character_ns = 0;
    }
    plat_mutex_unlock(&ui_lock);
    // A story event can change the party as it ends (run cont110: the guest went from character 8 to 9 as the party
    // came into Colony Lambda), and the field takes some frames to settle on the new members: no switch until
    // SCENE_SETTLE_NS after the last frame of an event (switch_character checks the field's own character as well).
    // Run cont289: the watcher's switch to Eunie went out on the first free frame after ev07040100, the game swapped
    // the party's bodies while the request waited, and the switch (main+0xd5c668) read the transform of neither.
    static uint64_t event_seen;
    if (world_event()) event_seen = now;
    if (staged_seen_ns && (!event_seen || staged_seen_ns > event_seen)) event_seen = staged_seen_ns;
    if (i < 0 || cur < 0 || mp_in_chain() || world_event() || (event_seen && mp_elapsed_ns(now, event_seen) < SCENE_SETTLE_NS)) return 0;

    int n = mp_chars(party->mode), battle = (me->flags & MP_POSE_BATTLE) != 0;
    unsigned avoid = party->mode == MP_MODE_BASE ? 1u << 6 : 0;   // base Hero slot 6 is AI-only
    unsigned down = 0;
    for (int s = 0; s < n; s++) {
        uint32_t mh = mp_member_of(g, s);
        if (!mh) avoid |= 1u << s;
        else if (battle && is_down(c, g, mh)) down |= 1u << s;
    }
    unsigned absent = avoid;   // without the characters that are only down
    avoid |= down;
    for (int pair = 0; party->mode == MP_MODE_BASE && pair < 3; pair++) {
        int lf = mp_fused(pair, &at);
        if (lf >= 0 && party->owner[lf] >= 0 && party->owner[lf] != i) avoid |= 3u << (2 * pair);
    }

    int lead_f = party->mode == MP_MODE_BASE && cur < 6 ? mp_fused(cur / 2, &at) : -1;
    int displaced = lead_f >= 0 && party->owner[lead_f] >= 0 && party->owner[lead_f] != i;
    int cur_down = battle && is_down(c, g, mp_member_of(g, cur));

    MpParty p = *party;
    p.m[i].current = (int8_t)cur;
    int want = mp_party_pick(&p, i, avoid);
    // A player whose characters are all down is not a spectator: they stay with their own fallen character, as with
    // the single-player game's leader, until someone revives it or the battle ends. Only a player with no character
    // in the party at all watches someone else's.
    int fallen = want < 0 ? mp_party_pick(&p, i, absent) : -1;
    if (fallen >= 0) want = fallen;
    // While a party forms, the share-out can leave a joining player without a character for a moment, until a
    // trade or the next settling gives them one. They become a watcher only once that has lasted
    // MP_BUILD_SETTLE_MS: a watcher's game hands the character it controls to the member who holds it.
    int spectating = mp_watch_settled(&no_character_ns, want < 0, now);
    plat_mutex_lock(&ui_lock);
    int was_spectating = ui.spectating;
    ui.spectating = spectating;
    plat_mutex_unlock(&ui_lock);
    if (spectating != was_spectating) {
        int o = party->owner[cur];
        if (spectating)
            rt_log("mp: this player holds no character in the party now: they watch %s (%s) and move nobody", mp_char_name(party->mode, cur),
                   o >= 0 ? party->m[o].name : "no member's");
        else rt_log("mp: this player holds a character in the party again (%s): no longer watching", mp_char_name(party->mode, want));
    }

    if (party->owner[cur] == i && !displaced && ((!cur_down && !(avoid >> cur & 1)) || fallen >= 0)) return 0;

    // The characters the members' players control now (each member's pose names theirs). Out of battle a watcher views
    // only one of those: a member's other character follows that member as this game's AI follower does, which the
    // member's pose does not place, and the watcher's own game, whose leader the watched character is, lagged it far
    // behind the party (reported from run cont183). In battle every character a member holds is fought by its
    // member's game and shown from its pose, so any can be watched there. When a fight ends on another character the
    // view goes to its holder's controlled one (or the first one controlled).
    unsigned led = 0;
    for (int k = 0; k < party->n; k++) {
        if (k == i) continue;
        for (int j = 0; j < v->peers_n; j++) {
            const MpPose *pp = &v->peers[j].pose;
            int s = mp_slot_of(pp->chr);
            if (mp_name_eq(v->peers[j].name, party->m[k].name) && s >= 0 && s < n && pp->map == me->map &&
                party->owner[s] == k && !mp_pose_watches(pp, s) && mp_member_of(g, s))
                led |= 1u << s;
        }
    }
    int to_led = spectating && !battle && led && !(led >> cur & 1);
    if (to_led && want < 0) {
        int o = party->owner[cur];
        for (int s = 0; s < n && want < 0; s++)
            if ((led >> s & 1) && o >= 0 && party->owner[s] == o) want = s;
        for (int s = 0; s < n && want < 0; s++)
            if (led >> s & 1) want = s;
        if (want >= 0 && (!own_st.asked_at || own_st.asked_want != want))
            rt_log("mp: this player watches %s, which no player controls out of battle: the view goes to %s, %s's",
                   mp_char_name(party->mode, cur), mp_char_name(party->mode, want), party->m[party->owner[want]].name);
    }

    int next = spectating && !to_led && (watch_req || (mp_test_enabled("XC3_MP_WATCH") &&
                                            (!own_st.asked_at || mp_elapsed_ns(now, own_st.asked_at) > 5 * SWITCH_WAIT)));
    if (next) {
        for (int pass = 0; pass < 2 && want < 0; pass++) {
            for (int k = 1; k < n && want < 0; k++) {
                int s = (cur + k) % n;
                if (party->mode == MP_MODE_BASE && s == 6) continue;
                if (!pass && party->mode == MP_MODE_BASE && s < 6) {
                    int lf = mp_fused(s / 2, &at);
                    if (lf >= 0 && lf != s) continue;
                }
                uint32_t mh = mp_member_of(g, s);
                if (p.owner[s] >= 0 && mh && (battle || !led || (led >> s & 1)) && (pass || !battle || mp_hp_get(c, g, mh))) want = s;
            }
        }
    }
    if (want < 0 || want == cur) return spectating;
    if (own_st.asked_at && own_st.asked_cur == cur && own_st.asked_want == want &&
        mp_elapsed_ns(now, own_st.asked_at) < SWITCH_WAIT)
        return spectating;

    uint32_t cur_body = mp_body_of(g, cur), handle = mp_body_of(g, want);
    if (!switch_character(c, g, cur_body, handle, battle)) return spectating;
    own_st.asked_at = plat_now_ns();
    own_st.asked_cur = cur;
    own_st.asked_want = want;
    if (next || to_led) return spectating;

    int reason = displaced ? MP_SW_INTERLINK : (cur_down && party->owner[cur] == i ? MP_SW_DOWN : MP_SW_OTHER);
    int was = displaced ? lead_f : cur;
    int holder = displaced ? party->owner[lead_f] : p.owner[cur];
    // Once a switch: the party's roster is what moves this player's control (mp_relay.c logs why its holders change).
    const char *was_name = mp_char_name(p.mode, was), *by = holder >= 0 ? p.m[holder].name : "";
    if (reason == MP_SW_INTERLINK) rt_log("mp: this player controls %s now: %s's Interlink took %s", mp_char_name(p.mode, want), by, was_name);
    else if (reason == MP_SW_DOWN) rt_log("mp: this player controls %s now: %s is down", mp_char_name(p.mode, want), was_name);
    else if (holder >= 0) rt_log("mp: this player controls %s now, one of their own: %s is %s's", mp_char_name(p.mode, want), was_name, by);
    else rt_log("mp: this player controls %s now, one of their own: no member holds %s", mp_char_name(p.mode, want), was_name);
    if (reason != MP_SW_DOWN && holder < 0) return spectating;

    MpSwitch sw = {.mode = p.mode, .reason = reason, .was = (int8_t)was, .now = (int8_t)want};
    if (holder >= 0) memcpy(sw.holder, p.m[holder].name, MP_NAME);

    plat_mutex_lock(&ui_lock);
    ui.switched = sw;
    ui.switched_at = own_st.asked_at;
    if (reason == MP_SW_OTHER) {
        ui.last_reassign = sw;
        ui.has_reassign = 1;
    }
    plat_mutex_unlock(&ui_lock);
    return spectating;
}

// ---- automated party and encounter setup

// XC3_MP_TRADE lists this player's standing wants, "<want> <give>" pairs in order. While this player is in no party,
// every want goes to the relay before they invite or accept, so the party they start or join gives them their wants at
// once (mp_party_new, mp_party_join) rather than a share-out the trades below undo a moment later. In a party, a
// wanted character that no member's game has now is asked for once while it is away, which makes it this player's
// claim for when the story brings it back (mp_relay.c, ask_trade); the list goes on past it. One that another member
// holds is asked of them, one offer at a time.
static void party_test(const MpView *v) {
    const char *who = cfg_get("XC3_MP_INVITE"), *trade = cfg_get("XC3_MP_TRADE");
    int me = mp_me_in(&v->party);
    uint32_t gen = mp_client_gen();
    if (me < 0) tst.reserved = 0;
    if (me >= 0) tst.wants_told = 0;   // told again after leaving
    else if (trade && v->link == MP_LINK_UP && (!tst.wants_told || tst.wants_gen != gen)) {
        int want, give, n;
        for (const char *t = trade; sscanf(t, "%d %d%n", &want, &give, &n) == 2; t += n)
            if (want >= 0 && want < MP_CHARS) mp_client_send_trade(MP_TRADE, NULL, want, -1);
        tst.wants_told = 1, tst.wants_gen = gen;
    }
    for (int want, give, n; trade && me >= 0 && sscanf(trade, "%d %d%n", &want, &give, &n) == 2; trade += n) {
        if (want < 0 || want >= mp_chars(v->party.mode) || give < -1 || give >= MP_CHARS || v->party.owner[want] == me) continue;
        if (v->party.owner[want] < 0) {
            if (!(tst.reserved >> want & 1)) {
                rt_log("mp: test: asking for %s, which no member's game has now", mp_char_name(v->party.mode, want));
                mp_client_send_trade(MP_TRADE, NULL, want, -1);
                tst.reserved |= 1 << want;
            }
            continue;
        }
        tst.reserved &= ~(1 << want);   // asked again the next time it is away
        if (!tst.trade_asked || mp_elapsed_ns(plat_now_ns(), tst.trade_asked) > SWITCH_WAIT) {
            mp_client_send_trade(MP_TRADE, NULL, want, give);
            tst.trade_asked = plat_now_ns();
        }
        break;
    }
    if (v->offer_from[0] && mp_test_enabled("XC3_MP_ACCEPT"))
        mp_client_send_trade(MP_TRADE_OK, v->offer_from, v->offer_want, v->offer_give);
    if (who && (!v->party.n || me == 0)) {
        // Support comma-separated names (e.g. "Bob,Carol") so 2..7-player automated tests can form one party.
        int slot_bit = 0;
        for (const char *p = who; *p && slot_bit < 16; slot_bit++) {
            const char *comma = strchr(p, ',');
            size_t len = comma ? (size_t)(comma - p) : strlen(p);
            char target[MP_NAME] = {0};
            if (len >= MP_NAME) len = MP_NAME - 1;
            memcpy(target, p, len);
            if (!(tst.invite_sent >> slot_bit & 1)) {
                for (int i = 0; i < v->online_n; i++)
                    if (!v->online[i].in_party && mp_name_eq(v->online[i].name, target)) {
                        mp_client_send_name(MP_INVITE, v->online[i].name);
                        tst.invite_sent |= 1 << slot_bit;
                        break;
                    }
            }
            p = comma ? comma + 1 : p + len;
        }
    }
    if (v->invited_by[0] && !v->party.n && mp_test_enabled("XC3_MP_ACCEPT")) mp_client_send_name(MP_ACCEPT, v->invited_by);
}

static void lure(Cpu *c, uint64_t g, const MpPose *me) {
    if (tst.lure_from < 0) tst.lure_from = cfg_get("XC3_MP_LURE") ? atoi(cfg_get("XC3_MP_LURE")) : 0;
    if (!tst.lure_from || ++tst.lure_frame < tst.lure_from || tst.lure_frame > tst.lure_from + 120) return;
    Enemy e[ENEMY_MAX];
    int n = mp_enemies(g, e, ENEMY_MAX), row = 0;
    float sy = sinf(me->yaw), cy = cosf(me->yaw), pos[3];
    for (int i = 0; i < n; i++) {
        if (!mp_read_pos_yaw(c, g, e[i].handle, pos, NULL)) continue;
        float dx = pos[0] - me->pos[0], dz = pos[2] - me->pos[2];
        if (dx * dx + dz * dz > LURE_RANGE * LURE_RANGE) continue;
        float side = (row % 5 - 2) * 2.5f, ahead = 6 + row / 5 * 3.0f;
        float at[3] = {me->pos[0] + sy * ahead + cy * side, me->pos[1], me->pos[2] + cy * ahead - sy * side};
        mp_entity_place(c, g, e[i].handle, at, me->yaw + 3.14159265f, 1, 1);
        row++;
    }
    if (tst.lure_frame == tst.lure_from) rt_log("mp: lured %d of %d enemies", row, n);
}

static void tough(Cpu *c, uint64_t g) {
    if (!mp_test_enabled("XC3_MP_TOUGH")) return;
    Enemy e[ENEMY_MAX];
    int n = mp_enemies(g, e, ENEMY_MAX);
    for (int i = 0; i < n; i++) {
        uint64_t st = mp_stats(c, g, e[i].handle);
        uint32_t max = 0, big = 5000000;
        if (st && plat_mem_read(st + HP_MAX, &max, 4) && max && max < big) {
            memcpy((void *)(uintptr_t)(st + HP_MAX), &big, 4);
            memcpy((void *)(uintptr_t)(st + HP), &big, 4);
        }
    }
}

enum { NAV_MAX = 256, NAV_WALK = 0, NAV_WAIT = 1, NAV_PRESS = 2 };
typedef struct { int kind, ticks; float x, y, z; uint64_t btn; } NavStep;
static struct { int loaded, n, idx, ticks, log_tick, stuck_ticks, jump_ticks; float last_x, last_z; NavStep st[NAV_MAX]; } nav;

static uint64_t nav_button(const char *s) {
    static const struct { const char *n; int b; } m[] = {
        {"A", B_A}, {"B", B_B}, {"X", B_X}, {"Y", B_Y}, {"R", B_R}, {"L", B_L},
        {"UP", B_UP}, {"DOWN", B_DOWN}, {"LEFT", B_LEFT}, {"RIGHT", B_RIGHT},
    };
    for (size_t i = 0; i < sizeof m / sizeof *m; i++)
        if (!strcmp(s, m[i].n)) return 1ull << m[i].b;
    return 0;
}

static int autopilot_on;

static void nav_stop(void) {
    if ((nav.loaded && nav.n) || autopilot_on) {
        input_tour_stick(0, 0);
        input_tour(0, 0);
        autopilot_on = 0;
    }
}

static void autopilot_tick(Cpu *c, uint64_t g, const MpPose *me) {
    static int tick, battle_frames;
    if (!mp_test_enabled("XC3_MP_AUTOPILOT")) return;
    int active = (me->flags & MP_POSE_BATTLE) && !(me->flags & MP_POSE_PAUSED) && !world_event() && !mp_in_chain();
    if (!active) {
        battle_frames = 0;
        if (autopilot_on) {
            input_tour(0, 0);
            input_tour_stick(0, 0);
            autopilot_on = 0;
        }
        return;
    }
    autopilot_on = 1;
    battle_frames++;
    // Test autopilot: keep locally owned party members at full HP so required story fights complete reliably.
    for (int s = 0; s < MP_CHARS; s++) {
        if (mp_mate_is_remote(s)) continue;
        uint32_t h = mp_member_of(g, s), max_hp = 0;
        uint64_t st = h ? mp_stats(c, g, h) : 0;
        if (st && plat_mem_read(st + HP_MAX, &max_hp, 4) && max_hp) mp_hp_set(c, g, h, max_hp);
    }
    // Walk into melee range of the nearest living enemy and cycle draw-weapon / arts (A, X, Y, B).
    int best = -1;
    float best_d = 1e9f;
    for (int i = 0; i < me->foes_n; i++) {
        if (!me->foes[i].hp) continue;
        float d = hypotf(me->foes[i].pos[0] - me->pos[0], me->foes[i].pos[2] - me->pos[2]);
        if (d < best_d) best_d = d, best = i;
    }
    float right[2], fwd[2];
    if (best >= 0 && best_d > 3.2f && world_camera_xz(g, right, fwd)) {
        float dx = me->foes[best].pos[0] - me->pos[0], dz = me->foes[best].pos[2] - me->pos[2];
        float lx = (dx * right[0] + dz * right[1]) / best_d, ly = (dx * fwd[0] + dz * fwd[1]) / best_d;
        input_tour_stick((int32_t)(lx * 32767.0f), (int32_t)(ly * 32767.0f));
    } else {
        input_tour_stick(0, 0);
    }
    // Cycle all XC3 arts (Class Arts Y/B/X, Master Arts UP/LEFT/DOWN, Fusion ZR+Y/B/X, Talent A) after 30 battle frames.
    static const uint64_t cycle[10] = {
        1ull << B_Y, 1ull << B_B, 1ull << B_UP, 1ull << B_LEFT, 1ull << B_DOWN,
        (1ull << B_ZR) | (1ull << B_Y), (1ull << B_ZR) | (1ull << B_B), (1ull << B_ZR) | (1ull << B_X),
        1ull << B_A, 1ull << B_X,
    };
    if (battle_frames < 30) {
        input_tour(0, 0);
        return;
    }
    int step = tick++ % 150;
    input_tour((step % 15) < 5 ? cycle[step / 15] : 0, 0);
}

static void nav_tick(uint64_t self, const MpPose *me) {
    const char *path = cfg_get("XC3_NAV_PATH"), *log = cfg_get("XC3_NAV_LOG");
    if (!path && !log) return;
    if ((nav.log_tick++ % 120) == 0)
        rt_log("mp: nav pos=(%.2f, %.2f, %.2f) yaw=%.2f map=%u", me->pos[0], me->pos[1], me->pos[2], me->yaw, me->map);
    if (!path) return;
    if (!nav.loaded) {
        nav.loaded = 1;
        FILE *f = fopen(path, "r");
        if (!f) { rt_log("mp: nav cannot open %s", path); return; }
        char line[160], tok[32];
        while (nav.n < NAV_MAX && fgets(line, sizeof line, f)) {
            NavStep s = {0};
            if (sscanf(line, "WAIT %d", &s.ticks) == 1) s.kind = NAV_WAIT;
            else if (sscanf(line, "PRESS %31s %d", tok, &s.ticks) >= 1 && (s.btn = nav_button(tok))) {
                s.kind = NAV_PRESS;
                if (s.ticks <= 0) s.ticks = 8;
            } else if (sscanf(line, "%f %f %f", &s.x, &s.y, &s.z) == 3) s.kind = NAV_WALK;
            else continue;
            nav.st[nav.n++] = s;
        }
        fclose(f);
        rt_log("mp: nav loaded %d steps from %s", nav.n, path);
    }
    if (nav.idx >= nav.n || (me->flags & MP_POSE_PAUSED) || world_event()) {
        nav_stop();
        return;
    }
    if ((me->flags & MP_POSE_BATTLE) && mp_test_enabled("XC3_MP_AUTOPILOT")) return;
    const NavStep *s = &nav.st[nav.idx];
    if (s->kind == NAV_WAIT) {
        input_tour_stick(0, 0);
        input_tour(0, 0);
        if (++nav.ticks >= s->ticks) nav.idx++, nav.ticks = 0;
        return;
    }
    if (s->kind == NAV_PRESS) {
        input_tour_stick(0, 0);
        input_tour(s->btn, 0);
        if (++nav.ticks >= s->ticks) {
            input_tour(0, 0);
            nav.idx++, nav.ticks = 0;
        }
        return;
    }
    float dx = s->x - me->pos[0], dz = s->z - me->pos[2], dist = hypotf(dx, dz);
    if (dist < 1.8f) {
        rt_log("mp: nav reached wp %d/%d (%.1f, %.1f, %.1f)", nav.idx + 1, nav.n, me->pos[0], me->pos[1], me->pos[2]);
        nav.idx++;
        nav.stuck_ticks = nav.jump_ticks = 0;
        if (nav.idx >= nav.n) nav_stop();
        return;
    }
    if (hypotf(me->pos[0] - nav.last_x, me->pos[2] - nav.last_z) < 0.08f) {
        if (++nav.stuck_ticks >= 30 && !nav.jump_ticks) nav.jump_ticks = 6, nav.stuck_ticks = 0;
    } else {
        nav.stuck_ticks = 0;
    }
    nav.last_x = me->pos[0], nav.last_z = me->pos[2];
    float right[2], fwd[2];
    if (!world_camera_xz(self, right, fwd)) return;
    float lx = (dx * right[0] + dz * right[1]) / dist;
    float ly = (dx * fwd[0] + dz * fwd[1]) / dist;
    uint64_t jbtn = nav.jump_ticks > 0 ? (nav.jump_ticks--, 1ull << B_B) : 0;
    input_tour(jbtn, 0);
    input_tour_stick((int32_t)(lx * 32767.0f), (int32_t)(ly * 32767.0f));
}

// ---- per-frame update

static const MpView *current_peers(void) {
    static MpView view;
    mp_client_view(&view);
    return &view;
}

static void peers_update(Cpu *c, uint64_t self, MpPose *me) {
    const MpPeer *fights[MP_SEEN];
    int ally[MP_SEEN];
    int fights_n = 0, take_on = 0;
    uint64_t take_buttons = 0;

    const MpView *v = current_peers();
    MpEncounter event;
    // A defeat must not retire an actor while XC3 is still using it for an order or overkill.
    int encounters_ready = mp_client_encounter_head() && !__atomic_load_n(&mp_in_chain_now, __ATOMIC_RELAXED) && !mp_in_chain();
    while (encounters_ready && mp_client_encounter_take(&event, 0)) {
        if (event.map != me->map) continue;
        if (event.kind == MP_DEFEAT) mp_enemy_defeated(c, self, &event);
        else if (!world_event()) replay_grave(c, self, &event);
    }
    party_test(v);
    if (follow(c, self, v, me) || (fl.jumped && mp_elapsed_ns(plat_now_ns(), fl.jumped) < 2000000000ull)) {
        mp_client_pose(me);
        nameplates_hide_all(c);
        mp_party_handles_refresh(c, self, v);
        return;
    }
    mp_links_share(c, self, v, me);
    int spectating = own_characters(c, self, v, me);
    // This frame's movers (mp_body_claim). The character this player controls is moved by this player alone; a
    // member who only watches moves nobody, the watched character's holder does. own_characters does not look during
    // a chain attack and says 0 there, so the watch kept through it decides too: in runs cont46, cont48 and cont49
    // Dee's game, watching Noah, claimed him at the start of each chain attack while Ann's moved him ("character slot
    // 0 driven by Dee and Ann"). A character another member holds is theirs to move even while this game still
    // controls it: when the game hands control to the leader slot (it does as a battle starts after a scene), the
    // switch own_characters asks for takes a frame or more, and in run cont53 Bea's and Cal's games claimed Noah in
    // that frame while Ann's pose moved him ("character slot 0 driven by Bea and Ann").
    mp_body_claims_reset();
    ps.watching = (uint8_t)mp_game_spectating();   // kept through a chain attack, when own_characters does not look
    me->watching = ps.watching;
    int me_in = mp_me_in(&v->party), lead_slot = mp_slot_of(me->chr);
    int lead_held_by_other = me_in >= 0 && lead_slot >= 0 && v->party.owner[lead_slot] >= 0 && v->party.owner[lead_slot] != me_in;
    if (!spectating && !ps.watching && !lead_held_by_other) mp_body_claim(mp_leader_handle(self), mp_client_name());
    mp_party_handles_refresh(c, self, v);
    mp_heals_take(c, self, v, me);
    mp_mates_read(c, self, &v->party, me);
    if (world_event()) mp_mates_release(c, self);
    else mp_mates_show(c, self, v, me, spectating);
    watch_follow(c, self, v, me, spectating || ps.watching);
    // A watcher's pose is the watched character's: its weapon is as its player has it, not as this game's copy.
    if (ps.watching && mp_mate_drawn(mp_slot_of(me->chr)) >= 0)
        me->flags = (uint8_t)((me->flags & ~MP_POSE_DRAWN) | (mp_mate_drawn(mp_slot_of(me->chr)) ? MP_POSE_DRAWN : 0));
    mp_party_handles_refresh(c, self, v);
    mp_chain_share(c, self, v, me, &take_on, &take_buttons);
    __atomic_store_n(&mp_party_fight, mp_me_in(&v->party) >= 0 && (me->flags & MP_POSE_BATTLE) != 0, __ATOMIC_RELAXED);
    // A chain attack shares no story; the pose keeps the point it had (it said 0 through each chain attack before,
    // which the bots logged as story 0 for minutes in run cont50). So does a paused game, below.
    if (!mp_in_chain()) mp_story_share(c, self, v, me, &take_on, &take_buttons);
    else me->story = mp_story_point();
    input_take(take_on, take_buttons);
    mp_fight_together(c, self, v, me);
    if (me->event[0] || mp_in_chain()) {
        mp_client_pose(me);
    }
    else {
        mp_client_stage_pose(me);
        sMotionWorld = self;
    }
    mp_builds_share(c, self, v, me);
    mp_items_tick(c, self, me->map);

    int np_ok = nameplates_ready(c, self, me->map);
    if (np_ok) chain_turn_label(c);
    int np_show = np_ok && !world_event() && !ui_mouse_menu_open() && !mp_in_chain();
    for (int i = 0; i < MP_SEEN; i++) np.slot[i].seen = 0;

    // Who is a member: the roster, held over a short gap of it (MpMemberHold), so a member is never shown as an
    // outsider (a translucent figure, their enemies watched ones) while the roster is empty or lacks them for a moment.
    static MpMemberHold members;
    static uint64_t held_said_ns;
    uint64_t tick_ns = plat_now_ns();
    mp_member_hold_see(&members, &v->party, mp_client_name(), tick_ns);
    for (int i = 0; i < v->peers_n; i++) {
        const MpPose *p = &v->peers[i].pose;
        int in = mp_party_find(&v->party, v->peers[i].name);
        int member = mp_member_held(&members, &v->party, v->peers[i].name, tick_ns);
        if (p->map != me->map || !mp_in_range(me->pos, p->pos)) continue;
        sky_follow(c, self, &v->party, v->peers[i].name, p, me->map);
        if (in >= 0 && mp_party_pick(&v->party, in, 0) < 0) continue;
        int s = mp_slot_of(p->chr);
        uint32_t handle;
        if (in >= 0 && s >= 0 && mp_member_of(self, s)) {
            // The member's character is a body of this game's party, and theirs only while it follows their pose
            // (mp_mates_show): until then this game's AI has it somewhere else, and it carries no name.
            handle = mp_mate_follows(s) ? mp_body_of(self, s) : 0;
        }
        else if (member == 2 && s >= 0 && mp_member_of(self, s)) {
            // A member the roster lacks for a moment: their character is a body of this game's party, which shows them
            // again once the roster has them (mp_mates_show). No figure of theirs meanwhile, translucent or not.
            if (mp_log_due(&held_said_ns, tick_ns, MP_FADE_LOG_MS))
                rt_log("mp: %s is not in the party roster this moment (%d members): still a member here for up to %d s, "
                       "shown by no figure of their own", v->peers[i].name, v->party.n, MP_MEMBER_HOLD_MS / 1000);
            handle = 0;
        }
        else if (mp_pose_watches(p, s)) {
            // A player who only watches controls no character: the one they watch is its holder's, shown once. A
            // figure made before their pose said so fades out and goes (the loop at the end).
            Avatar *a = avatar_for(v->peers[i].name);
            if (a && a->handle && !a->gone_ns && mp_name_eq(a->name, v->peers[i].name))
                rt_log("mp: %s only watches: their figure (entity %#x) goes", a->name, a->handle);
            handle = 0;
        }
        else if (!world_event() && !p->event[0] && avatar_near(v->peers[i].name, me->pos, p->pos)) {
            handle = avatar_place(c, self, &v->peers[i], member != 0);
        }
        else handle = 0;
        if (p->foes_n && !p->event[0] && !(p->flags & MP_POSE_PAUSED)) {
            ally[fights_n] = member != 0;
            fights[fights_n++] = &v->peers[i];
        }
        else if (member && p->foes_n && (p->flags & MP_POSE_BATTLE)) {
            // A member's battle this game neither joins nor shows (run cont318: Bea's game never joined Ann's fight
            // with Swaroog Rhana 15 m away and said nothing): why, once every 15 s.
            static uint64_t skip_said_ns;
            if (mp_log_due(&skip_said_ns, tick_ns, 15000))
                rt_log("mp: %s's battle (%d enemies, %.0f m away) is not shown or joined here: their pose %s",
                       v->peers[i].name, p->foes_n, sqrtf(mp_dist2(me->pos, p->pos)),
                       p->event[0] ? "names an event" : "is paused");
        }
        if (np_ok) {
            float head[3];
            int anchored = np_show && handle && (rt_call(c, MOD_MAIN_BASE + FN_HEAD_POSITION, 3, self + 0x208, (uint64_t)handle, (uint64_t)(uintptr_t)head) & 1);
            nameplate_place(c, self, v->peers[i].name, head, anchored);
        }
    }
    if (np_ok) {
        for (int i = 0; i < MP_SEEN; i++)
            if (np.slot[i].peer[0] && !np.slot[i].seen) np_slot_release(c, &np.slot[i], 1);
    }
    mp_foes_show(c, self, fights, ally, fights_n, me);
    battle_end_for_scene(self, v, me, tick_ns);
    mp_checkpoint_follow(c, self, v, me, tick_ns);
    // A stand-in whose player is out of sight stands where it was and fades out, then goes.
    uint64_t now_ns = plat_now_ns();
    for (int i = 0; i < MP_SEEN; i++) {
        Avatar *a = &avatars[i];
        if (a->name[0] && !a->seen) {
            if (!a->gone_ns) a->gone_ns = now_ns | 1;
            float alpha = avatar_alpha(a, now_ns);
            if (alpha <= 0.0f || !a->handle || !mp_alive(c, self, a->handle)) avatar_remove(c, self, a);
            else mp_entity_fade(c, mp_entity(c, self, a->handle), alpha);
        }
        a->seen = 0;
    }
    publish_figures();
}

static uint32_t motion_leader(Cpu *c, uint64_t g, uint64_t transform, MpPose *pose) {
    const uint8_t *state = world_state(c, g);
    uint64_t map = world_rd64(world_rd64(g + 0x1a8) + 0x4c8);
    uint32_t map_id = 0, handle = 0;
    int chr = -1;
    if (!transform || !world_loaded(state) || (world_paused(state) && !mp_in_battle_now(g)) || mp_in_chain() || world_staged(g, state) || !map) return 0;
    if (!plat_mem_read(map + 0xb8, &map_id, sizeof map_id) || map_id != pose->map) return 0;
    if (leader(c, g, &chr, &handle) != transform || chr != pose->chr || !read_transform(transform, pose->pos, &pose->yaw)) return 0;
    pose->sample_ms = (uint32_t)(plat_now_ns() / 1000000);
    return handle;
}

static int sample_motion(Cpu *c, uint64_t g, uint32_t handle, MpPose *pose) {
    int drawn = 0;
    mp_combat_take_defeats(c, g);
    mp_anim_read(c, g, handle, &pose->mot_hash, &pose->mot_time_q, &pose->move_speed_q, &drawn);
    if (ps.watching && mp_mate_drawn(mp_slot_of(pose->chr)) >= 0) drawn = mp_mate_drawn(mp_slot_of(pose->chr));   // as in peers_update
    pose->flags = (pose->flags & ~MP_POSE_DRAWN) | (drawn ? MP_POSE_DRAWN : 0);
    for (int index = 0; index < pose->mates_n; index++) {
        MpMate *mate = &pose->mates[index];
        uint32_t body = mp_body_of(g, mate->slot);
        if (body == handle) {
            memcpy(mate->pos, pose->pos, sizeof mate->pos);
            mate->yaw = pose->yaw;
            mate->mot_hash = pose->mot_hash;
            mate->mot_time_q = pose->mot_time_q;
            mate->move_speed_q = pose->move_speed_q;
            drawn = (pose->flags & MP_POSE_DRAWN) != 0;
        }
        else {
            if (!body || !mp_read_pos_yaw(c, g, body, mate->pos, &mate->yaw)) return 0;
            mp_anim_read(c, g, body, &mate->mot_hash, &mate->mot_time_q, &mate->move_speed_q, &drawn);
        }
        mate->mot_flags = (mate->mot_flags & ~1u) | drawn;
    }
    return mp_foes_motion(c, g, pose);
}

void mp_game_motion_ready(Cpu *c) {
    if (!sMotionWorld) return;
    uint64_t g = sMotionWorld;
    sMotionWorld = 0;
    Cpu call = *c;
    MpPose motion = sLastPose;
    uint32_t handle = motion_leader(&call, g, c->x[0], &motion);
    if (!handle) {
        mp_client_finish_pose(NULL);
        return;
    }
    if (sample_motion(&call, g, handle, &motion)) {
        sLastPose = motion;
        mp_client_finish_pose(&motion);
    }
    else {
        mp_client_finish_pose(NULL);
        motion.foes_n = 0; // A despawn can invalidate this frame's foe list while remote players still have valid bodies.
    }
    const MpView *view = current_peers();
    mp_mates_motion_apply(&call, g, view, &motion);
    for (int index = 0; index < view->peers_n; index++) {
        const MpPeer *peer = &view->peers[index];
        const MpPose *p = &peer->pose;
        if (p->map != motion.map || p->event[0] || !mp_in_range(motion.pos, p->pos)) continue;
        Avatar *a = avatar_for(peer->name);
        if (a && a->handle && !a->gone_ns && !mp_pose_watches(p, mp_slot_of(p->chr)) && a->chr == p->chr && (a->sm.baseline != p->baseline || (int32_t)(p->sample_ms - a->sm.sample_ms) > 0) && mp_alive(&call, g, a->handle)) {
            avatar_motion(&call, g, a, peer);
        }
    }
}

void mp_game_tick(Cpu *c, uint64_t self) {
    mp_combat_actions_open(0);
    static int was_loaded, last_fr = -1, was_paused, was_active;
    static uint32_t last_gen;
    if (sMotionWorld) {
        sMotionWorld = 0;
        mp_client_finish_pose(NULL);
    }
    int active = mp_client_active() == MP_LINK_UP;
    uint32_t gen = mp_client_gen();
    if (was_active && (!active || gen != last_gen)) {
        const uint8_t *st_r = world_state(c, self);
        int loaded_r = world_loaded(st_r);
        for (int i = 0; i < MP_SEEN; i++)
            if (avatars[i].name[0]) {
                if (loaded_r) avatar_remove(c, self, &avatars[i]);
                else memset(&avatars[i], 0, sizeof avatars[i]);
            }
        publish_figures();
        nameplates_clear(c, self);
        ui_reset();
        nav_stop();
        input_take(0, 0);
        __atomic_store_n(&mp_party_fight, 0, __ATOMIC_RELAXED);
        memset(&sky, 0, sizeof sky);
        fl = (FollowState){0};
        own_st = (OwnState){.asked_cur = -1, .asked_want = -1};
        was_loaded = 0;
        was_paused = 0;
        sLastPose.map = 0;
        last_fr = -1;
        mp_combat_reset(c, loaded_r ? self : 0);
        mp_sync_reset(loaded_r ? c : NULL, st_r ? self : 0);
    }
    was_active = active;
    last_gen = gen;
    mp_on = active;
    const uint8_t *st = world_state(c, self);
    int loaded = world_loaded(st);
    mp_builds_restore(loaded ? c : NULL, st ? self : 0, 0);
    if (loaded) {
        __atomic_store_n(&mp_mode_fr, world_fr(st), __ATOMIC_RELEASE);
        if (mp_mode_fr != last_fr) {
            last_fr = mp_mode_fr;
            mp_client_mode(mp_mode_fr ? MP_MODE_FR : MP_MODE_BASE);
            if (mp_mode_fr) rt_log("mp: switched to Future Redeemed mode");
        }
    }
    else mp_foe_name_clear();
    if (!mp_on) return;
    MpPose me = {0};
    if (!loaded) {
        if (!was_loaded) return;
        mp_client_pose(&me);
        mp_client_state(-1, 0, ps.has_cached);
        was_loaded = 0;
        was_paused = 0;
        sLastPose.map = 0;
        nameplates_clear(c, self);
        ui_reset();
        nav_stop();
        input_take(0, 0);
        __atomic_store_n(&mp_party_fight, 0, __ATOMIC_RELAXED);
        memset(avatars, 0, sizeof avatars);
        publish_figures();
        memset(&sky, 0, sizeof sky);
        memset(model_rows, 0, sizeof model_rows);
        own_st = (OwnState){.asked_cur = -1, .asked_want = -1};
        ps.region_map = 0;
        ps.region[0] = ps.region[1] = 0;
        mp_combat_reset(c, st ? self : 0);
        mp_sync_reset(NULL, st ? self : 0);
        return;
    }
    was_loaded = 1;
    int staged = world_staged(self, st) && !mp_in_chain();
    if (staged) staged_seen_ns = plat_now_ns();
    int paused = !staged && world_paused(st) && !mp_in_battle_now(self);
    {   // Say why the world counts as staged or paused whenever that changes: a game that stays so shows nothing else.
        static uint32_t told = ~0u;
        uint8_t fixed = 0;
        uint32_t word = 0;
        uint64_t tutorial = mp_game_system(self, SYS_TUTORIAL);
        WorldEventPlayer players[WORLD_EVENT_PLAYERS];
        int count = world_event_players(self, players, WORLD_EVENT_PLAYERS), playing = 0;
        // Name each event player when it appears and when it leaves standby or starts: the staged line below says
        // only that one counts. A player on standby is an event loaded ahead of its trigger.
        // A player that stays loading or about to start for STALL_S is reported once with every guest fiber's call
        // chain (kern_fiber_dump): in runs cont49 and cont52 ev02165100 (story 1097) sat so for 226 to 232 s after it
        // had played on the leader's game and on the game that followed it, while the same event ended at once on two
        // other members' games; both times the leader had watched ev02160100, whose end starts it, to the end.
        static char told_players[WORLD_EVENT_PLAYERS][80];
        static uint64_t told_at[WORLD_EVENT_PLAYERS];
        static uint8_t stall_told[WORLD_EVENT_PLAYERS];
        enum { STALL_S = 20 };
        uint64_t now_ns = plat_now_ns();
        for (int index = 0; index < WORLD_EVENT_PLAYERS; index++) {
            char line[80] = "";
            const WorldEventPlayer *p = &players[index];
            int loading = 0;
            if (index < count) {
                playing |= !p->standby;
                loading = !p->standby && !p->started;
                snprintf(line, sizeof line, "%.40s (kind %u%s): %s", p->name[0] ? p->name : "unnamed", p->kind, p->primary ? ", primary" : "",
                         p->standby ? "on standby, the field stays free" : p->started ? "started" : "loading or about to start");
            }
            if (!strcmp(line, told_players[index])) {
                if (loading && !stall_told[index] && mp_elapsed_ns(now_ns, told_at[index]) >= STALL_S * 1000000000ull) {
                    stall_told[index] = 1;
                    rt_log("mp: event player %d: %s for %d s; the guest fibers and threads follow", index, line, STALL_S);
                    kern_fiber_dump();
                    kern_hang_dump();
                }
                continue;
            }
            told_at[index] = now_ns;
            stall_told[index] = 0;
            if (line[0]) rt_log("mp: event player %d: %s", index, line);
            else rt_log("mp: event player %d is gone", index);
            memcpy(told_players[index], line, sizeof line);
        }
        plat_mem_read(self + 0x1fc, &fixed, 1);
        if (st) memcpy(&word, st + 0xe8, 4);
        uint32_t why = (uint32_t)staged | (uint32_t)paused << 1 | (uint32_t)(st && (st[0xe9] & 1)) << 2 | (uint32_t)(world_event() != 0) << 3 |
                       (uint32_t)((fixed & 4) != 0) << 4 | (uint32_t)playing << 5 |
                       (uint32_t)(tutorial && world_rd64(tutorial + 0x38)) << 6 | (uint32_t)(world_paused(st) != 0) << 7;
        if (why != told) {
            told = why;
            rt_log("mp: world staged %d paused %d: state bit %d, event %u, fixed camera %d, event player %d, lesson %d, state word %08x",
                   staged, paused, why >> 2 & 1, world_event(), why >> 4 & 1, why >> 5 & 1, why >> 6 & 1, word);
        }
    }
    if (paused && !was_paused) {
        mp_story_cancel_join();
        mp_mates_release(c, self);
    }
    if (staged) {
        mp_combat_suspend(c, self);
        __atomic_store_n(&mp_party_fight, 0, __ATOMIC_RELAXED);
        nav_stop();
    }
    if (staged || (paused && !was_paused)) {
        for (int index = 0; index < MP_SEEN; index++) {
            if (avatars[index].name[0]) avatar_remove(c, self, &avatars[index]);
        }
        publish_figures();
    }
    if (!pose_read(c, self, &me, staged)) {
        if (staged && sLastPose.map) {
            me.map = sLastPose.map;
            me.chr = sLastPose.chr;
            memcpy(me.pos, sLastPose.pos, sizeof me.pos);
            me.yaw = sLastPose.yaw;
        }
        else {
            // No pose goes out while the game names no map (or no leader): the members' games then drop this player as
            // gone ("not on this map or offline"). In run cont371, after the party's wipe in the battle against Z∞
            // (story 1554), Ann's, Bea's and Dee's games read map 0 at the arena for over a minute with no game-over
            // jump, while Cal's went back to its landmark and fought the battle again alone. Said with the defeat's
            // times so the next such stop shows what the game waits for; past 20 s the guest fibers are dumped once.
            if (!paused && mp_on && sLastPose.map) {
                static uint64_t said, dumped_for;
                uint64_t now = plat_now_ns(), due = 0, jump = 0;
                mp_combat_defeat_times(&due, &jump);
                mp_game_over_follow();
                if (mp_elapsed_ns(now, said) >= 10 * SEC_NS) {
                    said = now;
                    uint64_t map = world_rd64(world_rd64(self + 0x1a8) + 0x4c8);
                    uint32_t id = 0;
                    if (map) plat_mem_read(map + 0xb8, &id, 4);
                    rt_log("mp: this game reads no place (map object %#llx, map %u; it was on map %u): no pose goes to the "
                           "members; the defeat check last let a defeat through %.1f s ago, a game-over jump last started "
                           "%.1f s ago", (unsigned long long)map, id, sLastPose.map, due ? mp_elapsed_ns(now, due) / 1e9 : -1.0,
                           jump ? mp_elapsed_ns(now, jump) / 1e9 : -1.0);
                }
                if (due && due != dumped_for && (!jump || jump < due) && mp_elapsed_ns(now, due) >= 20 * SEC_NS) {
                    dumped_for = due;
                    rt_log("mp: no game-over jump 20 s after the defeat went through, and the game reads no place: the "
                           "guest fibers and threads follow");
                    kern_fiber_dump();
                    kern_hang_dump();
                }
            }
            if (paused && sLastPose.map) {
                sLastPose.flags |= MP_POSE_PAUSED;
                sLastPose.sample_ms = 0;
                mp_client_pose(&sLastPose);
            }
            nameplates_hide_all(c);
            input_take(0, 0);
            mp_combat_clear_transient();
            return;
        }
    }
    mp_tutorials_tick(c, self, &me, staged);
    if (staged) {
        int take_on = 0;
        uint64_t buttons = 0;
        const MpView *view = current_peers();
        me.flags |= MP_POSE_PAUSED;
        party_test(view);
        mp_story_share(c, self, view, &me, &take_on, &buttons);
        input_take(take_on, buttons);
        nameplates_hide_all(c);
        mp_client_pose(&me);
        sLastPose = me;
        return;
    }
    if (paused) {
        was_paused = 1;
        me.flags |= MP_POSE_PAUSED;
        me.story = mp_story_point();   // a menu shares no story; the pose keeps its point (it said 0, run cont51)
        me.foes_n = 0;
        // Preserve owned mates from the last active frame so party peers keep driving our paused characters.
        me.mates_n = sLastPose.map == me.map ? sLastPose.mates_n : 0;
        if (me.mates_n) memcpy(me.mates, sLastPose.mates, (size_t)me.mates_n * sizeof *me.mates);
        sLastPose = me;
        nameplates_hide_all(c);
        nav_stop();
        input_take(0, 0);
        __atomic_store_n(&mp_party_fight, 0, __ATOMIC_RELAXED);
        mp_combat_clear_transient();
        mp_client_pose(&me);
        return;
    }
    was_paused = 0;
    lure(c, self, &me);
    tough(c, self);
    nav_tick(self, &me);
    autopilot_tick(c, self, &me);
    peers_update(c, self, &me);
    sLastPose = me;
    mp_combat_actions_open(1);
}

// Switch controlled party member for MMO binds (Alt+1..6 or Alt+Scroll):
// - Single-player (or solo outside an MP party): absolute party order 0..5 (or all FR members).
// - Multiplayer party: ordered list of playable slots currently assigned to this player.
void mp_game_mmo_switch_party(Cpu *c, uint64_t g, int want_idx, int cycle_dir) {
    if (!c || !g || world_event() || mp_in_chain()) return;
    uint64_t party = mp_party_of(g);
    uint32_t pn = 0;
    if (!party || !plat_mem_read(party + 0xaf0, &pn, 4) || pn <= 1) return;
    int chr = 0;
    uint32_t cur_body = 0;
    if (!leader(c, g, &chr, &cur_body) || !cur_body) return;
    int cur = mp_slot_of(chr);
    if (cur < 0) return;
    int battle = mp_in_battle_now(g);

    MpStatus status;
    mp_client_status(&status);
    int my_idx = mp_party_find(&status.party, status.name);

    int avail[MP_CHARS];
    int na = 0, cur_pos = -1;
    for (int s = 0; s < 6; s++) {
        if (my_idx >= 0 && status.party.owner[s] != my_idx) continue;
        uint64_t at;
        int lead = mp_fused(s / 2, &at);
        if (lead >= 0 && lead != s) continue;   // fused into its partner's Ouroboros
        uint32_t mh = mp_member_of(g, s);
        if (!mh) continue;
        if (battle && mp_hp_get(c, g, mh) == 0) continue;
        if (s == cur) cur_pos = na;
        avail[na++] = s;
    }
    if (na <= 0) return;

    int target_slot = -1;
    if (want_idx >= 0) {
        if (want_idx < na) target_slot = avail[want_idx];
    } else if (cycle_dir != 0) {
        int pos = cur_pos < 0 && cycle_dir < 0 ? 0 : cur_pos;
        int next_pos = (pos + cycle_dir % na + na) % na;
        target_slot = avail[next_pos];
    }
    if (target_slot < 0 || target_slot == cur) return;

    uint32_t handle = mp_body_of(g, target_slot);
    if (handle != cur_body) switch_character(c, g, cur_body, handle, battle);
}
