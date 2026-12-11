// Mouse input for XC3's native menus, maps and battle HUD.
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "gfx.h"
#include "host.h"
#include "input.h"
#include "input_map.h"
#include "input_mmo.h"
#include "layout.h"
#include "mp_game.h"
#include "platform/platform.h"
#include "ui/menu.h"
#include "ui_mouse.h"
#include "world.h"

#define UI_SYS_IDX_GOT      0x1b51860ull   // *main+0x1b51860 -> s32 subsystem index of UiSystem (main+0xe8a318)
#define MENU_MGR_IDX_GOT    0x1b51868ull   // *main+0x1b51868 -> s32 subsystem index of MenuManager (main+0xe8a33c)
#define UI_SCR_REF          0xc00u         // 16B MenuLayoutPartRef indirect return
#define UI_SCR_STR          0xc10u         // 128B LayParts child path string (0xc10..0xc8f)
#define UI_SCR_TMP          0xc90u         // 96B scratch for item-info / options-ctx / CharaChangeEvent (0xc90..0xcef)

// Shared layout, list, and per-screen functions (XC3 3.0.0 main-relative).
#define FN_FIND_CHILD       0x6161d0ull    // MenuLayoutPartRef::findChild(parent_ref, path) -> x8 out ref
#define FN_FIND_SPRITE      0x6163b8ull    // MenuLayoutPartRef sprite lookup, LayParts at result +0x38
#define FN_REF_RELEASE      0x6161bcull    // MenuLayoutPartRef::~MenuLayoutPartRef(ref)
#define FN_LIST_REFRESH     0x72a06cull    // MenuListBase::refreshVisibleSlots(list) (viewport only, keeps sel_idx)
#define FN_LIST_SELECT      0x72a914ull    // MenuListBase::select(list, item_idx, scroll_offset)
#define FN_CHARA_DELTA      0xa046b4ull
#define FN_CHARA_NOTIFY     0xa05304ull
#define FN_LIST_MOVE        0x72abfcull    // MenuListBase::move(list, dir: 0=+1, 1=-1)
#define FN_MAP_MOVE_TO      0x60ee34ull    // MapCameraController::moveTo(ctrl, &px, smooth, reset_hover)
#define FN_MAP_PICK_MARKER  0x60dc40ull
#define FN_SORT_OPEN        0x714924ull    // MenuCommonSortController::open(sort_ctrl)
#define FN_PLAY_SE_SIMPLE   0x648de4ull    // UiSound::playSeSimple(se_id)

// Items "New" marker clearing (MenuItem 0x1afb578).
#define FN_ITEM_INFO_INIT   0x59e5ecull
#define FN_ITEM_INFO_HDL    0x59e688ull
#define FN_ITEM_INFO_KEY    0x59e758ull
#define FN_ITEM_SET_NEW     0x5a00fcull
#define FN_ITEM_ROW_UPD     0x7c1e58ull
#define FN_ITEM_KEY_UPD     0x7c1ef8ull

// Screen-specific actions.
#define FN_ARTS_CAT         0x785574ull
#define FN_ARTS_UNSEL       0x788964ull
#define FN_ARTS_SEL         0x788a8cull
#define FN_GEMS_PANE        0x9a2ff4ull    // Gems::setPane(win, pane, keep_wait)
#define FN_GEMS_SLOT_UPD    0x9a4074ull    // Gems::refreshSlot(win, slot)
#define FN_GEM_SLOT_ICON    0x7b544cull    // EquippedGemSlot::getIcon(slot, index, x8=result)
#define FN_SKILL_DETAIL     0xa7304cull    // Skills::updateDetail(win, smode, slot_idx)
#define FN_SOUL_MOVE        0xa91970ull
#define FN_QUEST_INFO_PREV  0x813b38ull
#define FN_QUEST_INFO_NEXT  0x813c58ull
#define FN_PSKILL_TAB       0x7f2f9cull    // PartySkillsWidget::switchTab(pw, delta)
#define FN_PSKILL_GUIDE     0x9e5a90ull    // PartySkillsWindow::refreshGuide(win)
#define FN_TIME_INC         0x823ad0ull
#define FN_TIME_DEC         0x823b9cull
#define FN_TUT_PAGE         0x84def4ull
#define FN_TIPS_PAGE        0x7ad888ull
#define FN_TIPS_TAB_FLASH   0x7acec8ull    // TipsTabBar::flashLR(tab_bar, is_left)
#define FN_HERO_NEXT        0x9b0c44ull
#define FN_HERO_PREV        0x9b0d0cull
#define FN_HERO_2TABS       0x7ba6ccull    // returns 1 if hero has 2 profile tabs else 3
#define FN_HERO_SET_TAB     0x7ba4b8ull    // hr, tab(1..3), 0
#define FN_HERO_REFRESH     0x9b19d8ull    // win, *(s32*)(win+0x60)
#define FN_CTRL_GUIDE_STEP  0x7cf1c8ull    // cg, dir(-1/+1), *(s32*)(win+0x180)
#define FN_OPT_ENTER_RIGHT  0x7a69bcull
#define FN_OPT_LEAVE_RIGHT  0x7a74a4ull
#define FN_OPT_CHANGE       0x7a9118ull    // ow, cat_idx, opt_idx, delta
#define FN_OPT_ROW_REFRESH  0x7a8cf4ull    // ow, slot, opt_idx
#define FN_OPT_BDAT_MGR     0x2fa56cull
#define FN_OPT_BDAT_TBL     0x2cbc20ull
#define FN_OPT_BDAT_BASE    0xd12a18ull
#define FN_OPT_CTX_INIT     0x610b64ull
#define FN_OPT_CTX_FIND     0x60f7bcull
#define FN_OPT_CTX_ID       0x60f85cull
#define FN_OPT_CTX_KIND     0x610be8ull
#define FN_OPT_CTX_MIN      0x610e50ull
#define FN_OPT_CTX_MAX      0x610ed4ull
#define FN_OPT_CTX_CHOICES  0x610f58ull
#define FN_LVLUP_STEP       0x727bb0ull
#define FN_CRAFT_GEM_COL    0x71e80cull
#define FN_COOK_CURSOR      0x7179e0ull
#define FN_CRAFT_ACC_TAB    0x924f84ull
#define FN_GRAVE_MOVE       0x7e8744ull

// LayParts container vtables.
#define VT_CONTAINER_1      0x1b2fae0ull
#define VT_CONTAINER_2      0x1b2ffe0ull
#define VT_CONTAINER_MC     0x1b2ff40ull

// MenuWindowManager container vtables.
#define VT_FLOW_WIN         0x1afa158ull   // MenuFlowWindow (active screen stack at +0x178/+0x180)
#define VT_WIN_LAYER        0x1aec4e8ull   // MenuWindowLayer (active stack at +0x40/+0x48)
#define VT_SYS_OVERLAY      0x1b01a88ull   // MenuSystemOverlay (persistent list at +0x98/+0xa0)
#define VT_CHARA_HEADER     0x1af9ca0ull   // MenuCharaHeader (shared CharaBar switcher inside MenuSystemOverlay)

// MenuListBase subclass vtables.
#define VT_ITEMS_CATEGORY   0x1adbec8ull
#define VT_TABBAR_1         0x1adae90ull   // Tips / generic TabBar (click-only, hover highlight, no B_A)
#define VT_ITEMS_TAB_LR     0x1acefe8ull   // Items L/R category tabs
#define VT_ITEMS_TAB_ZLZR   0x1acf060ull   // Items ZL/ZR sub-tabs
#define VT_QUESTS_TAB_LR    0x1ae1328ull   // Quests L/R tabs
#define VT_CHARA_BAR_1      0x1ada630ull   // CharaBar1 7-portrait list (handled via MenuCharaHeader)
#define VT_CHARA_BAR_2      0x1ada7c0ull   // HUD status bar (non-interactive)
#define VT_TITLE_LIST       0x1ae3f90ull   // Title Screen menu list
#define VT_SORT_LIST        0x1ad3550ull   // MenuCommonSort dropdown list
#define VT_CRAFT_GEM_LIST   0x1ad4038ull   // Camp Craft Gems 4x5 grid
#define VT_CRAFT_ACC_TABS   0x1ad2fd0ull
#define VT_GEM_TREE         0x1adb2f0ull
#define VT_GEM_EQUIPPED     0x1adb1f8ull
#define VT_CATEGORY_LIST    0x1ae44e0ull
#define VT_COOK_LIST        0x1ad38e0ull   // Camp Cook recipe list
#define VT_LVLUP_PARTY      0x1ad46b8ull   // Camp Level Up underlying party list

// MenuWindow vtables.
#define VT_WIN_ITEMS        0x1afb578ull
#define VT_WIN_QUESTS       0x1afd588ull
#define VT_WIN_PARTY_SKILLS 0x1af8310ull
#define VT_WIN_ARTS         0x1af29a8ull
#define VT_WIN_GEMS         0x1af4e80ull
#define VT_WIN_SKILLS       0x1afe458ull
#define VT_WIN_CRAFT_GEMS   0x1aed488ull
#define VT_WIN_SOUL_TREE    0x1aff070ull
#define VT_WIN_CHANGE_TIME  0x1afe9d8ull
#define VT_WIN_TUTORIAL     0x1b00b40ull
#define VT_WIN_TIPS         0x1af4bf0ull
#define VT_WIN_HERO_ROSTER  0x1af5578ull
#define VT_WIN_CTRL_GUIDE   0x1afbb38ull
#define VT_WIN_OPTIONS      0x1af4900ull
#define VT_WIN_LVLUP        0x1aedda8ull
#define VT_WIN_COOK         0x1aec8f8ull
#define VT_WIN_CRAFT_ACC    0x1aefe28ull
#define VT_WIN_NAMED_GRAVE  0x1afbd98ull
#define VT_WIN_MAP_REG_1    0x1aef4c8ull   // Map region tab owner 1 (ptr at +0x2b68)
#define VT_WIN_MAP_REG_2    0x1aefb40ull   // Map region tab owner 2 (ptr at +0x1408)
#define VT_MAP_HOVER_BASE   0x1af1fe0ull   // Base AreaMap hover closure vtable at cam+0x130
#define VT_MAP_HOVER_FR     0x1b028e8ull   // FR AreaMap hover closure vtable at cam+0x130
#define VT_AFFINITY_COLONY  0x1afcb50ull
#define VT_AFFINITY_PERSON  0x1afd468ull

typedef struct {
    float x, y;
    int moved;
    int lmb_down, dragging;
    float drag_x0, drag_y0;
    float drag_dx, drag_dy;
    int lmb_click, lmb_release, release_was_drag;
    int rmb_click, mmb_click;
    float click_x, click_y;
    float wheel;
} MouseEvents;

static PlatMutex ev_lock = PLAT_MUTEX_INIT;
static MouseEvents mev;
static MouseEvents frame_ev;

static volatile int menu_open_atomic;
static volatile int map_open_atomic;
static volatile int hover_hit_atomic;

// Main-thread per-frame state.
static uint64_t frame_seq;
static uint64_t tick_world;
static uint64_t list_seen_frame, list_hover_frame, map_seen_frame, sort_open_frame, guide_hover_frame;
static uint64_t hover_hint_frame;
static int click_consumed, wheel_consumed, has_input_listener = 1, top_modal_active, lvlup_modal_open;
static int frame_page_dir, frame_accept2, frame_menu_lr;
static uint64_t hold_btn_mask;
static int guide_sec_btn = B_Y;   // Menu Accept (2) target button from MenuKeyGuide (B_Y or B_X)

// Scrollbar & Options slider drag state.
static uint64_t sb_drag_list;
static uint64_t opt_drag_ow;
static int opt_drag_cat = -1, opt_drag_idx = -1;
static float opt_drag_u0, opt_drag_u1;
static int opt_drag_min, opt_drag_max;

// Change Time clock drag state.
static int clock_dragging;
static uint64_t gem_wheel_frame;
static int gem_wheel_steps;
static uint64_t gem_wheel_next;

static uint64_t items_window;

// Multi-step tab queue (for Items L/R & ZL/ZR).
static int step_btn = -1, step_rem;
static uint64_t step_next, step_owner, step_seen;

static uint64_t map_wake_cam;
static uint64_t map_wake_until_ns;
static int map_confirm_index = -1;

// Chain Attack click stepper.
static int chain_want_idx = -1, chain_want_phase = -1, chain_steps_left;
static uint64_t chain_step_next;

static int clamp_i(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void play_ui_se(Cpu *c) {
    if (c && tick_world) rt_call(c, MOD_MAIN_BASE + FN_PLAY_SE_SIMPLE, 1, tick_world);
}

static void set_hover_hint(const float rect[4], int kind) {
    if (!rect || rect[2] <= rect[0] || rect[3] <= rect[1]) return;
    hover_hint_frame = frame_seq;
    menu_ui_hover_set(1, rect, kind);
}

// ---- Window-thread event ingestion

void ui_mouse_move(float x, float y, int left_down) {
    plat_mutex_lock(&ev_lock);
    int lost_press = mev.lmb_down && !left_down;
    if (lost_press) {
        mev.lmb_down = 0;
        mev.dragging = 0;
    }
    float dx = x - mev.x, dy = y - mev.y;
    if (dx * dx + dy * dy >= 0.25f) mev.moved = 1;
    if (mev.lmb_down) {
        if (!mev.dragging) {
            float ox = x - mev.drag_x0, oy = y - mev.drag_y0;
            if (ox * ox + oy * oy >= 16.0f) {
                mev.dragging = 1;
                mev.drag_dx += ox;
                mev.drag_dy += oy;
            }
        } else {
            mev.drag_dx += dx;
            mev.drag_dy += dy;
        }
    }
    mev.x = x;
    mev.y = y;
    plat_mutex_unlock(&ev_lock);
    if (lost_press) input_ui_hold(0);
}

void ui_mouse_button(int button, int down, float x, float y) {
    plat_mutex_lock(&ev_lock);
    mev.x = x;
    mev.y = y;
    if (button == 0) {
        if (down) {
            mev.lmb_down = 1;
            mev.dragging = 0;
            mev.drag_x0 = x;
            mev.drag_y0 = y;
            mev.drag_dx = mev.drag_dy = 0.0f;
            mev.lmb_click = 1;
            mev.click_x = x;
            mev.click_y = y;
        } else if (mev.lmb_down) {
            mev.lmb_release = 1;
            mev.release_was_drag = mev.dragging;
            mev.click_x = x;
            mev.click_y = y;
            mev.lmb_down = 0;
            mev.dragging = 0;
        }
    } else if (button == 1 && down) {
        mev.rmb_click = 1;
        mev.click_x = x;
        mev.click_y = y;
    } else if (button == 2 && down) {
        mev.mmb_click = 1;
        mev.click_x = x;
        mev.click_y = y;
    }
    plat_mutex_unlock(&ev_lock);
}

void ui_mouse_wheel(float dy, float x, float y) {
    plat_mutex_lock(&ev_lock);
    mev.x = x;
    mev.y = y;
    mev.wheel += dy;
    plat_mutex_unlock(&ev_lock);
}

void ui_mouse_cancel(void) {
    int had = 0;
    plat_mutex_lock(&ev_lock);
    had = mev.lmb_down;
    mev = (MouseEvents){.x = mev.x, .y = mev.y};
    plat_mutex_unlock(&ev_lock);
    if (had) input_ui_hold(0);
}

int ui_mouse_menu_open(void) { return __atomic_load_n(&menu_open_atomic, __ATOMIC_ACQUIRE); }
int ui_mouse_map_open(void) { return __atomic_load_n(&map_open_atomic, __ATOMIC_ACQUIRE); }

int ui_mouse_wants_click(float x, float y) {
    (void)x;
    (void)y;
    if (menu_is_open() || input_last_was_pad()) return 0;
    return __atomic_load_n(&menu_open_atomic, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&hover_hit_atomic, __ATOMIC_ACQUIRE);
}

// ---- Stepper & coordinate helpers

static void queue_steps(uint64_t owner, int btn, int count) {
    if (count <= 0) return;
    if (count > 12) count = 12;
    step_btn = btn;
    step_rem = count;
    step_next = 0;
    step_owner = owner;
    step_seen = frame_seq;
}

static void tick_steps(uint64_t owner) {
    if (owner != step_owner || step_rem <= 0 || step_seen + 1 < frame_seq) return;
    step_seen = frame_seq;
    uint64_t now = plat_now_ns();
    if (now < step_next) return;
    input_ui_pulse(1ull << step_btn, 1);
    step_rem--;
    step_next = now + 80000000ull;
}

static void wrap_steps(int cur, int target, int n, int prev_btn, int next_btn, int *btn_out, int *cnt_out) {
    if (n <= 1 || cur == target || cur < 0 || target < 0) { *btn_out = -1; *cnt_out = 0; return; }
    int fwd = (target - cur + n) % n;
    int bwd = (cur - target + n) % n;
    if (fwd <= bwd) { *btn_out = next_btn; *cnt_out = fwd; }
    else { *btn_out = prev_btn; *cnt_out = bwd; }
}

static int client_to_canvas_uv(float mx, float my, float *cu_out, float *cv_out) {
    int pic[4] = {0};
    if (!gfx_present_picture_rect(pic) || pic[2] <= 0 || pic[3] <= 0) return 0;
    float u = (mx - (float)pic[0]) / (float)pic[2];
    float v = (my - (float)pic[1]) / (float)pic[3];
    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return 0;
    float fit = res_ui_fit();
    *cu_out = 0.5f + (u - 0.5f) / (fit > 0.01f ? fit : 1.0f);
    *cv_out = v;
    return 1;
}

static int client_to_uv(float mx, float my, float *u_out, float *v_out) {
    int pic[4] = {0};
    if (!gfx_present_picture_rect(pic) || pic[2] <= 0 || pic[3] <= 0) return 0;
    float u = (mx - (float)pic[0]) / (float)pic[2];
    float v = (my - (float)pic[1]) / (float)pic[3];
    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return 0;
    *u_out = u;
    *v_out = v;
    return 1;
}

static int pt_in_rect(float u, float v, const float r[4]) {
    return u >= r[0] && u <= r[2] && v >= r[1] && v <= r[3];
}

static float median_f(const float *a, int n) {
    float tmp[64];
    if (n > 64) n = 64;
    memcpy(tmp, a, (size_t)n * sizeof(float));
    for (int i = 1; i < n; i++) {
        float v = tmp[i];
        int j = i - 1;
        while (j >= 0 && tmp[j] > v) { tmp[j + 1] = tmp[j]; j--; }
        tmp[j + 1] = v;
    }
    return tmp[n / 2];
}

// ---- LayParts geometry & safe ref resolution

static int part_node_visible(uint64_t p) {
    uint32_t fl = 0;
    uint8_t uvis = 1;
    return p && plat_mem_read(p + 0xd4, &fl, 4) && !(fl & 0x40090000u) &&
           plat_mem_read(p + 0xeb, &uvis, 1) && (uvis & 1u);
}

static float part_node_alpha(uint64_t p) {
    float a = 1.0f;
    if (!p || !plat_mem_read(p + 0x1ac, &a, 4) || !isfinite(a)) return 1.0f;
    return a;
}

static int part_ancestors_visible(uint64_t p, float *alpha_out) {
    float a = 1.0f;
    for (int hop = 0; p && hop < 20; hop++) {
        if (!part_node_visible(p)) return 0;
        a *= part_node_alpha(p);
        p = world_rd64(p + 0x2f8);
    }
    if (alpha_out) *alpha_out = a;
    return a > 0.01f;
}

static int read_part_uv(uint64_t p, float out[4]) {
    float uv[4];   // LayParts +0x1c0: {max_u, max_v, min_u, min_v} in 16:9 canvas [0..1]
    if (!p || !plat_mem_read(p + 0x1c0, uv, 16)) return 0;
    if (!isfinite(uv[0]) || !isfinite(uv[1]) || !isfinite(uv[2]) || !isfinite(uv[3])) return 0;
    if (uv[2] >= uv[0] || uv[3] >= uv[1]) return 0;
    if (uv[0] <= 0.0f || uv[1] <= 0.0f || uv[2] >= 1.0f || uv[3] >= 1.0f) return 0;
    if (uv[2] < -10.0f || uv[3] < -10.0f || uv[0] > 10.0f || uv[1] > 10.0f) return 0;
    out[0] = uv[2];
    out[1] = uv[3];
    out[2] = uv[0];
    out[3] = uv[1];
    return 1;
}

// Compute exact 16:9 canvas UV bbox [u0, v0, u1, v1] of a LayParts subtree, tracking MovieClip keyframe track alpha
// (mc->+0x340->+0x30[state_idx * 0xd0] + 0x8c) and node alpha (+0x1ac) so faded-out flare layers never inflate hitboxes.
static int part_canvas_uv_rect_sprite(uint64_t root, float out[4], uint64_t *sprite) {
    float root_a = 1.0f;
    if (!root || !part_ancestors_visible(root, &root_a)) return 0;
    uint64_t stack[256];
    float astack[256];
    int sp = 0, visited = 0, found = 0;
    stack[sp] = root;
    astack[sp++] = root_a;
    while (sp > 0 && visited < 512) {
        uint64_t p = stack[--sp];
        float eff_a = astack[sp];
        visited++;
        if (p != root) {
            if (!part_node_visible(p)) continue;
            eff_a *= part_node_alpha(p);
        }
        if (eff_a <= 0.01f) continue;
        uint64_t vt = world_rd64(p);
        if (vt == MOD_MAIN_BASE + VT_CONTAINER_1 || vt == MOD_MAIN_BASE + VT_CONTAINER_2) {
            for (uint64_t ch = world_rd64(p + 0x308); ch && sp < 256; ch = world_rd64(ch + 0x10)) {
                stack[sp] = ch;
                astack[sp++] = eff_a;
            }
            continue;
        }
        if (vt == MOD_MAIN_BASE + VT_CONTAINER_MC) {
            uint64_t track_arr = world_rd64(p + 0x3d0), track_cnt = world_rd64(p + 0x3d8);
            uint64_t sub_arr = world_rd64(p + 0x3e0), sub_cnt = world_rd64(p + 0x3e8);
            if (track_cnt > 256) track_cnt = 256;
            if (sub_cnt > 256) sub_cnt = 256;
            uint64_t dlist = world_rd64(p + 0x448);
            uint64_t descs = world_rd64(p + 0x488);
            if (dlist && descs) {
                for (int k = 0; k < 256 && sp < 256; k++) {
                    uint32_t ent = 0x7fffffffu;
                    if (!plat_mem_read(dlist + (uint64_t)k * 4ull, &ent, 4) || ent == 0x7fffffffu) break;
                    uint32_t idx = ent & 0x0fffffffu;
                    uint8_t kind = 0xff;
                    if (!plat_mem_read(descs + (uint64_t)idx * 12ull, &kind, 1)) continue;
                    if (kind == 0 && sub_arr) {
                        uint16_t slot = 0;
                        if (plat_mem_read(descs + (uint64_t)idx * 12ull + 8ull, &slot, 2) && slot < sub_cnt) {
                            uint64_t ch = world_rd64(sub_arr + (uint64_t)slot * 8ull);
                            if (ch) { stack[sp] = ch; astack[sp++] = eff_a; }
                        }
                    } else if (kind == 1 && track_arr) {
                        uint16_t state_idx = 0, slot = 0;
                        float tr_a = eff_a;
                        if (plat_mem_read(descs + (uint64_t)idx * 12ull + 4ull, &state_idx, 2)) {
                            uint64_t mc_res = world_rd64(p + 0x340);
                            uint64_t st_arr = mc_res ? world_rd64(mc_res + 0x30) : 0;
                            float ka = 1.0f;
                            if (st_arr && plat_mem_read(st_arr + (uint64_t)state_idx * 0xd0ull + 0x8cull, &ka, 4) && isfinite(ka))
                                tr_a *= ka;
                        }
                        if (tr_a <= 0.01f) continue;
                        if (plat_mem_read(descs + (uint64_t)idx * 12ull + 6ull, &slot, 2) && slot < track_cnt) {
                            for (uint64_t nd = world_rd64(track_arr + (uint64_t)slot * 0x50ull);
                                 nd && sp < 256; nd = world_rd64(nd + 0x08)) {
                                uint64_t ch = world_rd64(nd + 0x10);
                                if (ch) { stack[sp] = ch; astack[sp++] = tr_a; }
                            }
                        }
                    }
                }
            }
            continue;
        }
        float leaf[4];
        if (!read_part_uv(p, leaf)) continue;
        uint64_t clip = world_rd64(p + 0x2e0);
        if (clip) {
            float cr[4];
            if (read_part_uv(clip, cr)) {
                if (cr[0] > leaf[0]) leaf[0] = cr[0];
                if (cr[1] > leaf[1]) leaf[1] = cr[1];
                if (cr[2] < leaf[2]) leaf[2] = cr[2];
                if (cr[3] < leaf[3]) leaf[3] = cr[3];
                if (leaf[0] >= leaf[2] || leaf[1] >= leaf[3]) continue;
            }
        }
        if (leaf[2] - leaf[0] > 0.95f && leaf[3] - leaf[1] > 0.95f) continue;
        if (sprite && vt == MOD_MAIN_BASE + 0x1b2f9b0) *sprite = p;
        if (!found) { memcpy(out, leaf, sizeof leaf); found = 1; }
        else {
            out[0] = fminf(out[0], leaf[0]);
            out[1] = fminf(out[1], leaf[1]);
            out[2] = fmaxf(out[2], leaf[2]);
            out[3] = fmaxf(out[3], leaf[3]);
        }
    }
    return found;
}

static int part_canvas_uv_rect(uint64_t root, float out[4]) {
    return part_canvas_uv_rect_sprite(root, out, NULL);
}

// Verify lh's vtable slot +0x10 matches ml::LayObj::getType (0xe7717c / 0xe77184) before calling FN_GET_PART.
static int is_valid_part_ref(uint64_t ref_addr) {
    uint64_t lh = world_rd64(ref_addr);
    int32_t pid = -1;
    if (!lh || (lh & 7ull) || lh < 0x100000000ull || lh >= 0x8000000000ull) return 0;
    if (!plat_mem_read(ref_addr + 0x08, &pid, 4) || pid < 0 || pid > 65535) return 0;
    uint64_t vt = world_rd64(lh);
    if (vt < MOD_MAIN_BASE || vt >= MOD_MAIN_BASE + 0x236c000ull || (vt & 7ull)) return 0;
    uint64_t fn2 = world_rd64(vt + 0x10);
    return fn2 == MOD_MAIN_BASE + 0xe7717cull || fn2 == MOD_MAIN_BASE + 0xe77184ull;
}

static uint64_t resolve_part_ref(Cpu *c, uint64_t ref_addr) {
    if (!is_valid_part_ref(ref_addr)) return 0;
    return rt_call(c, MOD_MAIN_BASE + FN_GET_PART, 1, ref_addr);
}

static uint64_t find_child_part(Cpu *c, uint64_t parent_ref_addr, const char *path) {
    if (!c || !parent_ref_addr || !path || !*path || !is_valid_part_ref(parent_ref_addr)) return 0;
    uint8_t *page = (uint8_t *)rt_patch_page();
    if (!page) return 0;
    uint64_t ref_out = (uint64_t)(uintptr_t)(page + UI_SCR_REF);
    uint64_t str_buf = (uint64_t)(uintptr_t)(page + UI_SCR_STR);
    memset(page + UI_SCR_REF, 0, 16);
    size_t len = strlen(path);
    if (len >= 127) len = 127;
    memcpy(page + UI_SCR_STR, path, len);
    page[UI_SCR_STR + len] = 0;
    uint64_t saved_x8 = c->x[8];
    c->x[8] = ref_out;
    rt_call(c, MOD_MAIN_BASE + FN_FIND_CHILD, 2, parent_ref_addr, str_buf);
    c->x[8] = saved_x8;
    uint64_t part = resolve_part_ref(c, ref_out);
    if (world_rd64(ref_out)) rt_call(c, MOD_MAIN_BASE + FN_REF_RELEASE, 1, ref_out);
    if (!part) {
        uint64_t sprite = rt_call(c, MOD_MAIN_BASE + FN_FIND_SPRITE, 2, parent_ref_addr, str_buf);
        if (sprite) part = world_rd64(sprite + 0x38);
    }
    return part;
}

static int ref_rect(Cpu *c, uint64_t ref_addr, float out[4]) {
    uint64_t p = resolve_part_ref(c, ref_addr);
    return p && part_canvas_uv_rect(p, out);
}

static int child_rect(Cpu *c, uint64_t parent_ref_addr, const char *path, float out[4]) {
    uint64_t p = find_child_part(c, parent_ref_addr, path);
    return p && part_canvas_uv_rect(p, out);
}

static int gem_icon_hit(Cpu *c, uint64_t item, uint32_t index, int equipped, float u, float v, float rect[4]) {
    uint64_t icon = world_rd64(item + (equipped ? 0x80 : 0x98));
    if (!icon || !ref_rect(c, icon + 0x18, rect)) {
        uint64_t ref = item + 8;
        if (equipped) {
            uint8_t *page = rt_patch_page();
            if (!page) return 0;
            ref = (uint64_t)(uintptr_t)(page + UI_SCR_TMP);
            uint64_t saved_x8 = c->x[8];
            c->x[8] = ref;
            rt_call(c, MOD_MAIN_BASE + FN_GEM_SLOT_ICON, 2, item, (uint64_t)index);
            c->x[8] = saved_x8;
        }
        int visible = child_rect(c, ref, "mc_GemBlanc", rect);
        if (equipped) rt_call(c, MOD_MAIN_BASE + FN_REF_RELEASE, 1, ref);
        if (!visible) return 0;
    }
    if (!pt_in_rect(u, v, rect)) return 0;
    float dx = (2 * u - rect[0] - rect[2]) / (rect[2] - rect[0]);
    float dy = (2 * v - rect[1] - rect[3]) / (rect[3] - rect[1]);
    return fabsf(dx) + 0.5f * fabsf(dy) <= 1;
}

// ---- Recursive MenuWindowManager traversal

static uint64_t ui_subsystem(uint64_t self, uint64_t idx_got) {
    uint64_t w = world_rd64(self + 0x208);
    uint64_t gm = w ? world_rd64(w + 0x678) : 0;
    uint64_t tbl = gm ? world_rd64(gm + 0x198) : 0;
    uint64_t idx_p = world_rd64(MOD_MAIN_BASE + idx_got);
    int32_t idx = -1;
    if (!tbl || !idx_p || !plat_mem_read(idx_p, &idx, 4) || idx < 0 || idx > 256) return 0;
    return world_rd64(tbl + (uint64_t)(uint32_t)idx * 8ull);
}

static uint64_t menu_window_mgr(uint64_t self) {
    uint64_t mm = ui_subsystem(self, MENU_MGR_IDX_GOT);
    return mm ? world_rd64(mm + 0x60) : 0;
}

static int stack_nonempty(uint64_t obj, uint64_t beg_off, uint64_t end_off) {
    uint64_t b = world_rd64(obj + beg_off), e = world_rd64(obj + end_off);
    return b && e > b;
}

// Recursively collect active screen windows from a 16-byte {ptr, owned} vector, descending into MenuFlowWindow
// (+0x178/+0x180), MenuWindowLayer (+0x40/+0x48), and MenuSystemOverlay (+0x98/+0xa0).
static void collect_vec(uint64_t beg, uint64_t end, uint64_t *out, int *n, int max, int depth) {
    if (!beg || end <= beg || depth > 5) return;
    uint64_t cnt = (end - beg) / 16ull;
    if (cnt > 48) cnt = 48;
    for (int i = (int)cnt - 1; i >= 0 && *n < max; i--) {
        uint64_t w = world_rd64(beg + (uint64_t)i * 16ull);
        if (!w) continue;
        uint64_t vt = world_rd64(w);
        uint64_t vo = vt > MOD_MAIN_BASE ? vt - MOD_MAIN_BASE : 0;
        if (vo == VT_FLOW_WIN) {
            collect_vec(world_rd64(w + 0x178), world_rd64(w + 0x180), out, n, max, depth + 1);
        } else if (vo == VT_WIN_LAYER) {
            collect_vec(world_rd64(w + 0x40), world_rd64(w + 0x48), out, n, max, depth + 1);
        } else if (vo == VT_SYS_OVERLAY) {
            collect_vec(world_rd64(w + 0x98), world_rd64(w + 0xa0), out, n, max, depth + 1);
        } else {
            out[(*n)++] = w;
        }
    }
}

static int mwm_collect_all(uint64_t mwm, uint64_t *out, int max) {
    int n = 0;
    if (!mwm) return 0;
    // Highest priority first: modal stack -> main menu stack -> overlays -> base stack.
    collect_vec(world_rd64(mwm + 0x1d8), world_rd64(mwm + 0x1e0), out, &n, max, 0);
    collect_vec(world_rd64(mwm + 0x190), world_rd64(mwm + 0x198), out, &n, max, 0);
    collect_vec(world_rd64(mwm + 0x40), world_rd64(mwm + 0x48), out, &n, max, 0);
    collect_vec(world_rd64(mwm + 0x148), world_rd64(mwm + 0x150), out, &n, max, 0);
    return n;
}

static uint64_t mwm_find_vt(uint64_t mwm, uint64_t vt_off) {
    uint64_t wins[48];
    int n = mwm_collect_all(mwm, wins, 48);
    for (int i = 0; i < n; i++) {
        uint64_t vt = world_rd64(wins[i]);
        if (vt == MOD_MAIN_BASE + vt_off) return wins[i];
    }
    return 0;
}

static void menu_stack_probe(uint64_t self, int *any_modal, int *top_modal, int *has_listener) {
    *any_modal = 0;
    *top_modal = 0;
    *has_listener = 1;
    uint64_t mwm = menu_window_mgr(self);
    if (mwm) {
        int sub = stack_nonempty(mwm, 0x190, 0x198) || stack_nonempty(mwm, 0x1a8, 0x1b0);
        int top = stack_nonempty(mwm, 0x1d8, 0x1e0) || stack_nonempty(mwm, 0x1f0, 0x1f8);
        uint64_t tw = mwm_find_vt(mwm, VT_WIN_TUTORIAL);
        int tut = 0;
        if (tw) {
            // VT_WIN_TUTORIAL is a persistent overlay in mwm+0x40; slots +0xd28 / +0x19e0 hold -1 when idle, 3/5 when open.
            int32_t k0 = -1, k1 = -1;
            plat_mem_read(tw + 0xd28, &k0, 4);
            plat_mem_read(tw + 0x19e0, &k1, 4);
            tut = (k0 == 3 || k0 == 5 || k1 == 3 || k1 == 5);
        }
        if (sub || top || tut) *any_modal = 1;
        if (top || tut) *top_modal = 1;
    }
    uint64_t uis = ui_subsystem(self, UI_SYS_IDX_GOT);
    uint64_t im = uis ? world_rd64(uis + 0x48) : 0;
    if (im) {
        uint64_t n0 = world_rd64(im + 0x28), n1 = world_rd64(im + 0x38);
        int has0 = n0 && n0 != im + 0x20;
        int has1 = n1 && n1 != im + 0x30;
        int has_r = 0;
        for (int k = 0; k < 4; k++) {
            uint64_t sent = im + 0x50 + (uint64_t)k * 0x10ull;
            uint64_t nxt = world_rd64(sent + 0x08);
            if (nxt && nxt != sent) { has_r = 1; break; }
        }
        *has_listener = has0 || has1 || has_r;
    }
}

// ---- Viewport-only scroll & MenuScrollBar click-drag

static void list_set_scroll(Cpu *c, uint64_t list, int new_scroll) {
    int32_t saved_last = -2, s = new_scroll;
    plat_mem_read(list + 0x10, &saved_last, 4);
    memcpy((void *)(uintptr_t)(list + 0x18), &s, 4);
    rt_call(c, MOD_MAIN_BASE + FN_LIST_REFRESH, 1, list);
    memcpy((void *)(uintptr_t)(list + 0x10), &saved_last, 4);
}

static int handle_scrollbar(Cpu *c, uint64_t list, int max_scroll, const MouseEvents *ev, float cu, float cv, int in_pic) {
    if (max_scroll <= 0) return 0;
    uint64_t sb = world_rd64(list + 0x180);
    if (!sb) return 0;
    uint8_t en = 0;
    float th_scale = 1.0f;
    if (!plat_mem_read(sb + 0x18, &en, 1) || !en) return 0;
    if (!plat_mem_read(sb + 0x10, &th_scale, 4) || th_scale >= 0.999f) return 0;

    uint64_t tr_lay = world_rd64(sb + 0x00);
    uint64_t tr_part = tr_lay ? world_rd64(tr_lay + 0x38) : 0;
    uint64_t th_part = world_rd64(sb + 0x08);
    float tr[4] = {0}, th[4] = {0};
    int has_tr = tr_part && part_canvas_uv_rect(tr_part, tr);
    int has_th = th_part && part_canvas_uv_rect(th_part, th);
    if (!has_tr) return 0;

    // Give scrollbar a comfortable horizontal grab margin (~14px wide at 720p) without colliding with adjacent text.
    float hit[4] = {tr[0] - 0.006f, tr[1] - 0.004f, tr[2] + 0.006f, tr[3] + 0.004f};
    if (has_th) {
        if (th[0] - 0.006f < hit[0]) hit[0] = th[0] - 0.006f;
        if (th[2] + 0.006f > hit[2]) hit[2] = th[2] + 0.006f;
    }
    int over = in_pic && pt_in_rect(cu, cv, hit);
    if (over) {
        list_hover_frame = frame_seq;
        set_hover_hint(has_th ? th : tr, sb_drag_list == list ? 2 : 1);
    }
    if (over && ev->lmb_click && !click_consumed) {
        sb_drag_list = list;
        click_consumed = 1;
    }
    if (sb_drag_list == list) {
        if (!ev->lmb_down) {
            sb_drag_list = 0;
            return 0;
        }
        list_hover_frame = frame_seq;
        set_hover_hint(has_th ? th : tr, 2);
        float th_h = has_th ? (th[3] - th[1]) : (tr[3] - tr[1]) * th_scale;
        float span = (tr[3] - tr[1]) - th_h;
        float t = span > 0.005f ? (cv - (tr[1] + 0.5f * th_h)) / span : 0.0f;
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        int want = clamp_i((int)roundf(t * (float)max_scroll), 0, max_scroll);
        int32_t cur_sc = 0;
        plat_mem_read(list + 0x18, &cur_sc, 4);
        if (want != cur_sc) list_set_scroll(c, list, want);
        return 1;
    }
    return over;
}

// Clear XC3 "New" marker on MenuItem when hovering an item (mirrors MenuItem::onDpad 0xa273b8).
static void items_clear_new(Cpu *c, uint64_t win, uint64_t list, int idx) {
    if (!c || !win || !list || idx < 0) return;
    int32_t cat = 0;
    plat_mem_read(win + 0x23b8, &cat, 4);
    uint64_t handle = 0;
    if (cat != 7) {
        uint64_t begin = world_rd64(win + 0x2390), end = world_rd64(win + 0x2398);
        if (!begin || end <= begin || (uint64_t)idx >= (end - begin) / 8) return;
        handle = world_rd64(begin + (uint64_t)idx * 8);
        uint8_t flags;
        if (!handle || !plat_mem_read(handle + 0xe, &flags, 1) || !(flags & 4)) return;
    }
    uint8_t *page = (uint8_t *)rt_patch_page();
    if (!page) return;
    uint64_t ctx_p = world_rd64(win + 0x10);
    uint64_t world = ctx_p ? world_rd64(ctx_p + 0x08) : 0;
    if (!world) return;
    uint64_t info = (uint64_t)(uintptr_t)(page + UI_SCR_TMP);
    memset(page + UI_SCR_TMP, 0, 0x40);
    rt_call(c, MOD_MAIN_BASE + FN_ITEM_INFO_INIT, 2, info, world);
    if (cat == 7) {
        uint64_t cnt = world_rd64(win + 0x24e0);
        if ((uint64_t)idx >= cnt || idx >= 16) return;
        uint16_t id = 0;
        uint8_t fl = 0;
        if (!plat_mem_read(win + 0x2468 + (uint64_t)idx * 8ull, &id, 2)) return;
        plat_mem_read(win + 0x2468 + (uint64_t)idx * 8ull + 2ull, &fl, 1);
        rt_call(c, MOD_MAIN_BASE + FN_ITEM_INFO_KEY, 2, info, (uint64_t)id);
        rt_call(c, MOD_MAIN_BASE + FN_ITEM_SET_NEW, 2, info, 0);
        rt_call(c, MOD_MAIN_BASE + FN_ITEM_KEY_UPD, 4, list, (uint64_t)idx, info, (uint64_t)fl);
    } else {
        rt_call(c, MOD_MAIN_BASE + FN_ITEM_INFO_HDL, 2, info, handle);
        rt_call(c, MOD_MAIN_BASE + FN_ITEM_SET_NEW, 2, info, 0);
        rt_call(c, MOD_MAIN_BASE + FN_ITEM_ROW_UPD, 3, list, (uint64_t)idx, info);
    }
}

// ---- Generic MenuListBase handler

static void handle_menu_list(Cpu *c, uint64_t list, int allow_unfocused_tab, uint64_t items_win_opt) {
    if (!c || !list || menu_is_open() || input_last_was_pad() || !has_input_listener) return;

    uint64_t vt = world_rd64(list);
    uint64_t vt_off = vt > MOD_MAIN_BASE ? vt - MOD_MAIN_BASE : 0;
    if (vt_off == VT_CHARA_BAR_1 || vt_off == VT_CHARA_BAR_2 || vt_off == VT_CRAFT_ACC_TABS) return;

    int is_sort = vt_off == VT_SORT_LIST;
    int is_tab = vt_off == VT_TABBAR_1 || vt_off == VT_ITEMS_CATEGORY;
    int is_lr_tab = vt_off == VT_ITEMS_TAB_LR || vt_off == VT_QUESTS_TAB_LR;
    int is_zlzr_tab = vt_off == VT_ITEMS_TAB_ZLZR;
    int is_unfocused_tab = vt_off == VT_ITEMS_CATEGORY || is_lr_tab || is_zlzr_tab || allow_unfocused_tab;

    if (is_sort) {
        uint8_t open = 0;
        if (!plat_mem_read(list - 0x28 + 0x575, &open, 1) || !open) return;
    } else if (sort_open_frame + 2 >= frame_seq) {
        return;
    }
    if (vt_off == VT_LVLUP_PARTY && lvlup_modal_open) return;

    uint8_t wait_f = 0, focus = 0;
    if (!plat_mem_read(list + 0x24, &wait_f, 1) || wait_f) return;
    if (!is_unfocused_tab && (!plat_mem_read(list + 0x25, &focus, 1) || !focus)) return;
    tick_steps(list);

    int32_t item_cnt = 0, sel_idx = -1, scroll = 0, cols = 1;
    uint32_t mode = 0;
    if (!plat_mem_read(list + 0x20, &item_cnt, 4) || item_cnt <= 0 || item_cnt > 4096) return;
    plat_mem_read(list + 0x14, &sel_idx, 4);
    plat_mem_read(list + 0x18, &scroll, 4);
    plat_mem_read(list + 0x1c, &cols, 4);
    plat_mem_read(list + 0x28, &mode, 4);
    if (cols < 1) cols = 1;

    uint64_t fn_cnt = vt ? world_rd64(vt + 0x20) : 0;
    uint64_t fn_slot = vt ? world_rd64(vt + 0x10) : 0;
    if (!fn_cnt || !fn_slot) return;
    int vis_n = (int)(int32_t)rt_call(c, fn_cnt, 1, list);
    if (vis_n <= 0) return;
    if (vis_n > 64) vis_n = 64;

    MouseEvents ev = frame_ev;
    float mx = ev.lmb_click ? ev.click_x : ev.x;
    float my = ev.lmb_click ? ev.click_y : ev.y;
    float cu = 0, cv = 0;
    int in_pic = client_to_canvas_uv(mx, my, &cu, &cv);

    int vis_rows = mode == 4 ? (vis_n + cols - 1) / cols : vis_n;
    int tot_rows = mode == 4 ? (item_cnt + cols - 1) / cols : item_cnt;
    int max_scroll = tot_rows > vis_rows ? tot_rows - vis_rows : 0;

    // Click-draggable scrollbar first so thumb/track drags never click list items underneath.
    if (!is_unfocused_tab && !is_tab && (mode == 2 || mode == 4) && max_scroll > 0) {
        if (handle_scrollbar(c, list, max_scroll, &ev, cu, cv, in_pic)) {
            list_seen_frame = frame_seq;
            return;
        }
    }

    float srect[64][4], sw[64], sh[64];
    int sreal[64], valid_slots = 0, gem_hit_slot = -1;
    int gems = vt_off == VT_GEM_TREE || vt_off == VT_GEM_EQUIPPED;
    for (int s = 0; s < vis_n; s++) {
        uint64_t item = rt_call(c, fn_slot, 2, list, (uint64_t)s);
        if (!item) continue;
        uint8_t selectable = 0, visible = 0;
        if (!plat_mem_read(item + 0x35, &visible, 1) || !visible) continue;
        if (!is_unfocused_tab && (!plat_mem_read(item + 0x34, &selectable, 1) || !selectable)) continue;
        uint32_t slot_idx = 0;
        if (!plat_mem_read(item + 0x30, &slot_idx, 4)) continue;
        int real_idx = mode == 2 ? (scroll + (int)slot_idx)
                     : mode == 4 ? (scroll * cols + (int)slot_idx)
                     : (int)slot_idx;
        if (real_idx < 0 || real_idx >= item_cnt) continue;

        float rect[4] = {0};
        if (gems && in_pic && gem_icon_hit(c, item, slot_idx, vt_off == VT_GEM_EQUIPPED, cu, cv, rect)) gem_hit_slot = valid_slots;
        else if (!(vt_off == VT_CATEGORY_LIST && ref_rect(c, item + 0x40, rect)) &&
                 !(vt_off == VT_TABBAR_1 && child_rect(c, item + 8, "rect_TabHi", rect)) &&
                 !ref_rect(c, item + 8, rect) && !ref_rect(c, item + 0x20, rect)) continue;
        memcpy(srect[valid_slots], rect, sizeof rect);
        sw[valid_slots] = rect[2] - rect[0];
        sh[valid_slots] = rect[3] - rect[1];
        sreal[valid_slots++] = real_idx;
    }
    if (!valid_slots) return;

    if (vt_off == VT_TABBAR_1 && valid_slots > 1) {
        // The Tips highlight includes a glow extending into both adjacent tabs.
        int last = valid_slots - 1, span = sreal[last] - sreal[0];
        float step = span ? 0.5f * fabsf((srect[last][0] + srect[last][2] - srect[0][0] - srect[0][2]) / span) : 0;
        for (int slot = 0; step > 0 && slot < valid_slots; slot++) {
            float inset = fmaxf(0, (sw[slot] - step) * 0.5f);
            srect[slot][0] += inset;
            srect[slot][2] -= inset;
        }
    }
    else if (valid_slots >= 3 && !gems && vt_off != VT_CATEGORY_LIST) {
        float med_w = median_f(sw, valid_slots);
        float med_h = median_f(sh, valid_slots);
        for (int k = 0; k < valid_slots; k++) {
            if (med_h > 0.005f && sh[k] > 1.8f * med_h) {
                if (k > 0 && k + 1 < valid_slots && fabsf(srect[k - 1][0] - srect[k + 1][0]) < 0.03f) {
                    float cy = 0.25f * (srect[k - 1][1] + srect[k - 1][3] + srect[k + 1][1] + srect[k + 1][3]);
                    srect[k][1] = cy - 0.5f * med_h;
                    srect[k][3] = cy + 0.5f * med_h;
                } else {
                    srect[k][3] = srect[k][1] + med_h;
                }
            }
            if (med_w > 0.005f && sw[k] > 1.8f * med_w) {
                if (k > 0 && k + 1 < valid_slots && fabsf(srect[k - 1][1] - srect[k + 1][1]) < 0.03f) {
                    float cx = 0.25f * (srect[k - 1][0] + srect[k - 1][2] + srect[k + 1][0] + srect[k + 1][2]);
                    srect[k][0] = cx - 0.5f * med_w;
                    srect[k][2] = cx + 0.5f * med_w;
                } else {
                    srect[k][2] = srect[k][0] + med_w;
                }
            }
        }
    }

    int hit_idx = -1, hit_slot = -1;
    float hit_d2 = 1e9f;
    float list_box[4] = {1e9f, 1e9f, -1e9f, -1e9f};
    for (int k = 0; k < valid_slots; k++) {
        const float *rect = srect[k];
        if (rect[0] < list_box[0]) list_box[0] = rect[0];
        if (rect[1] < list_box[1]) list_box[1] = rect[1];
        if (rect[2] > list_box[2]) list_box[2] = rect[2];
        if (rect[3] > list_box[3]) list_box[3] = rect[3];
        if (in_pic && (vt_off != VT_GEM_TREE || k == gem_hit_slot) && pt_in_rect(cu, cv, rect)) {
            float cx = 0.5f * (rect[0] + rect[2]), cy = 0.5f * (rect[1] + rect[3]);
            float du = (cu - cx) * (16.0f / 9.0f), dv = cv - cy;
            float d2 = du * du + dv * dv;
            if (d2 < hit_d2) { hit_d2 = d2; hit_idx = sreal[k]; hit_slot = k; }
        }
    }
    if (!is_unfocused_tab) list_seen_frame = frame_seq;

    // 1-tick viewport-only wheel scrolling & PageUp/PageDown paging (NEVER alters sel_idx).
    int over_list = in_pic && pt_in_rect(cu, cv, list_box);
    if (!is_unfocused_tab && !is_tab && vt_off != VT_CRAFT_GEM_LIST &&
        (mode == 2 || mode == 4) && max_scroll > 0) {
        if (frame_page_dir != 0 && !wheel_consumed) {
            int delta = (frame_page_dir > 0 ? -1 : 1) * (vis_rows > 1 ? vis_rows - 1 : 1);
            int ns = clamp_i(scroll + delta, 0, max_scroll);
            wheel_consumed = 1;
            if (ns != scroll) list_set_scroll(c, list, ns);
            return;
        }
        if (fabsf(ev.wheel) >= 0.5f && !wheel_consumed && (over_list || map_seen_frame + 2 < frame_seq)) {
            int delta = -(int)roundf(ev.wheel);
            int ns = clamp_i(scroll + delta, 0, max_scroll);
            wheel_consumed = 1;
            if (ns != scroll) list_set_scroll(c, list, ns);
            return;
        }
    }

    if (gem_hit_slot >= 0) {
        hit_idx = sreal[gem_hit_slot];
        set_hover_hint(srect[gem_hit_slot], MENU_HOVER_HEXAGON);
    }
    if (hit_idx < 0) return;
    list_hover_frame = frame_seq;

    // Click-only tabs (Items L/R, Items ZL/ZR, Tips TabBar, Quests L/R): draw hover glow, switch ONLY on LMB click.
    if (is_tab || is_unfocused_tab) {
        if (hit_slot >= 0) set_hover_hint(srect[hit_slot], 1);
        if (ev.lmb_click && !click_consumed) {
            click_consumed = 1;
            if (hit_idx != sel_idx) {
                if (is_lr_tab || is_zlzr_tab) {
                    int b = -1, cnt = 0;
                    wrap_steps(sel_idx, hit_idx, item_cnt, is_zlzr_tab ? B_ZL : B_L, is_zlzr_tab ? B_ZR : B_R, &b, &cnt);
                    queue_steps(list, b, cnt);
                } else if (is_tab) {
                    int fwd = (hit_idx - sel_idx + item_cnt) % item_cnt;
                    int bwd = (sel_idx - hit_idx + item_cnt) % item_cnt;
                    int dir = fwd <= bwd ? 0 : 1;
                    int cnt = fwd <= bwd ? fwd : bwd;
                    for (int s = 0; s < cnt && s < 16; s++)
                        rt_call(c, MOD_MAIN_BASE + FN_LIST_MOVE, 2, list, (uint64_t)dir);
                    play_ui_se(c);
                } else {
                    rt_call(c, MOD_MAIN_BASE + FN_LIST_SELECT, 3, list, (uint64_t)hit_idx, (uint64_t)scroll);
                }
            }
        }
        return;
    }

    // Hover moves highlight onto hovered list item; on Items, clears "New" marker on mouseover.
    if ((ev.moved || ev.lmb_click) && hit_idx != sel_idx) {
        int32_t old_sel = sel_idx;
        rt_call(c, MOD_MAIN_BASE + FN_LIST_SELECT, 3, list, (uint64_t)hit_idx, (uint64_t)scroll);
        if (vt_off == VT_TITLE_LIST) {
            uint64_t tm = list - 0x2a8ull;
            if (world_rd64(tm + 0x6b8) == list) {
                uint64_t beg = world_rd64(tm + 0x28), end = world_rd64(tm + 0x30);
                if (beg && end > beg && (uint64_t)hit_idx < (end - beg) / 0x38ull) {
                    uint32_t cmd = 0;
                    if (plat_mem_read(beg + (uint64_t)hit_idx * 0x38ull + 0x30ull, &cmd, 4))
                        memcpy((void *)(uintptr_t)(tm + 0x18), &cmd, 4);
                }
            }
        } else if (vt_off == VT_CRAFT_GEM_LIST) {
            if (old_sel >= 0 && (hit_idx / 5) != (old_sel / 5))
                rt_call(c, MOD_MAIN_BASE + FN_CRAFT_GEM_COL, 3, list, (uint64_t)(hit_idx / 5 + 1), (uint64_t)(old_sel / 5 + 1));
        } else if (vt_off == VT_COOK_LIST) {
            rt_call(c, MOD_MAIN_BASE + FN_COOK_CURSOR, 2, list, (uint64_t)hit_idx);
        }
        if (items_win_opt) items_clear_new(c, items_win_opt, list, hit_idx);
    } else if (items_win_opt && ev.moved && hit_idx == sel_idx) {
        items_clear_new(c, items_win_opt, list, hit_idx);
    }

    if (ev.lmb_click && !click_consumed) {
        click_consumed = 1;
        input_ui_pulse(1ull << B_A, 3);
    }
}

void ui_mouse_list_seen(Cpu *c, uint64_t list) {
    int item_rows = items_window && list == world_rd64(items_window + 0xb18);
    handle_menu_list(c, list, 0, item_rows ? items_window : 0);
}

// ---- MenuCommonSortController hook (main+0x714a98)

void ui_mouse_sort_seen(Cpu *c, uint64_t sort_ctrl) {
    if (!c || !sort_ctrl || menu_is_open() || input_last_was_pad() || !has_input_listener) return;
    uint8_t open = 0;
    uint64_t widget = world_rd64(sort_ctrl + 0x98);
    if (!widget || !plat_mem_read(widget + 0x575, &open, 1)) return;
    MouseEvents ev = frame_ev;
    float mx = ev.lmb_click ? ev.click_x : ev.x;
    float my = ev.lmb_click ? ev.click_y : ev.y;
    float cu = 0, cv = 0;
    int in_pic = client_to_canvas_uv(mx, my, &cu, &cv);

    if (open) {
        sort_open_frame = frame_seq;
        float drop[4] = {0};
        int has_drop = ref_rect(c, widget + 0x18, drop);
        if (ev.rmb_click && !click_consumed) {
            click_consumed = 1;
            input_ui_pulse(1ull << B_B, 3);
        } else if (ev.lmb_click && !click_consumed && has_drop && in_pic && !pt_in_rect(cu, cv, drop)) {
            click_consumed = 1;
            input_ui_pulse(1ull << B_B, 3);
        }
        return;
    }
    float btn[4] = {0};
    if (!in_pic || !child_rect(c, widget + 8, "mc_BtnSort", btn) || !pt_in_rect(cu, cv, btn)) return;
    list_hover_frame = frame_seq;
    set_hover_hint(btn, 1);
    if (ev.lmb_click && !click_consumed) {
        click_consumed = 1;
        rt_call(c, MOD_MAIN_BASE + FN_SORT_OPEN, 1, sort_ctrl);
    }
}

// ---- MenuKeyGuide hook (main+0x7efca4)

static int guide_icon(uint64_t sprite, float rect[4]) {
    static const int8_t buttons[] = {
        -1, -1, B_MINUS, B_PLUS, B_X, B_Y, B_A, B_B, B_STICK_L, B_STICK_R, -1, -1, B_L, B_R, B_ZL, B_ZR,
        -1, -1, -1, -1, -1, -1, B_UP, B_DOWN, B_LEFT, B_RIGHT
    };
    uint64_t part = sprite ? world_rd64(sprite + 0x38) : 0;
    uint8_t type;
    uint16_t cell;
    if (!part || !plat_mem_read(part + 0x18, &type, 1) || (type != 1 && type != 7)) return -1;
    if (!plat_mem_read(part + (type == 1 ? 0x34c : 0x388), &cell, 2) || cell >= sizeof buttons || buttons[cell] < 0) return -1;
    return part_ancestors_visible(part, NULL) && read_part_uv(part, rect) ? buttons[cell] : -1;
}

static uint64_t guide_seen_frame;

void ui_mouse_guide_seen(Cpu *c, uint64_t guide) {
    if (!c || !guide || menu_is_open() || !has_input_listener) return;
    // The guide owns a MenuListBase at +0x70. Its eight slots each have two chord icons, a tap icon and a hold icon.
    uint64_t list = guide + 0x70, count = world_rd64(list + 0x4c8);
    if (count > MENU_PROMPTS_MAX) return;
    MenuPrompt prompts[MENU_PROMPTS_MAX];
    int shown = 0, secondary = -1;
    int context = ui_mouse_menu_open();

    MouseEvents ev = frame_ev;
    float mx = ev.lmb_click ? ev.click_x : ev.x;
    float my = ev.lmb_click ? ev.click_y : ev.y;
    float cu = 0, cv = 0;
    int in_pic = !input_last_was_pad() && sort_open_frame + 2 < frame_seq && client_to_canvas_uv(mx, my, &cu, &cv);
    for (uint64_t index = 0; index < count; index++) {
        uint64_t slot = list + 0x1c8 + index * 0x60;
        MenuPrompt prompt = {0};
        for (int icon = 0; icon < 4; icon++) {
            float bounds[4];
            int button = guide_icon(world_rd64(slot + 0x38 + icon * 8), bounds);
            if (button < 0) continue;
            if (!prompt.buttons) memcpy(prompt.uv, bounds, sizeof bounds);
            else {
                prompt.uv[0] = fminf(prompt.uv[0], bounds[0]);
                prompt.uv[1] = fminf(prompt.uv[1], bounds[1]);
                prompt.uv[2] = fmaxf(prompt.uv[2], bounds[2]);
                prompt.uv[3] = fmaxf(prompt.uv[3], bounds[3]);
            }
            prompt.buttons |= 1u << button;
            prompt.hold = icon == 3;
        }
        if (!prompt.buttons) continue;
        prompts[shown++] = prompt;
        if (prompt.buttons == (1u << B_Y) || (secondary < 0 && prompt.buttons == (1u << B_X))) {
            secondary = prompt.buttons == (1u << B_Y) ? B_Y : B_X;
        }
        if (!in_pic || (context == MMO_CHAIN_ARTS && (prompt.buttons & ((1u << B_B) | (1u << B_X) | (1u << B_Y))))) continue;
        float rect[4] = {0};
        if (!ref_rect(c, slot + 8, rect)) continue;
        if (!pt_in_rect(cu, cv, rect)) continue;
        guide_hover_frame = frame_seq;
        set_hover_hint(rect, 1);
        if (ev.lmb_click && !click_consumed) {
            click_consumed = 1;
            if (prompt.hold) {
                hold_btn_mask = prompt.buttons;
                input_ui_hold(hold_btn_mask);
            } else {
                input_ui_pulse(prompt.buttons, 3);
            }
        }
    }
    if (shown) {
        guide_seen_frame = frame_seq;
        guide_sec_btn = secondary >= 0 ? secondary : B_Y;
        menu_ui_prompts(MENU_PROMPT_GUIDE, prompts, shown, guide_sec_btn, context, mp_in_battle_now(0));
    }
}

// ---- MapCameraController hook (main+0x60e7f4): drag pan, cursor-centered wheel zoom, 2-click ease + fast travel

static int area_map_from_cam(uint64_t cam, uint64_t *am_out, int *is_fr_out) {
    uint64_t hvt = world_rd64(cam + 0x130);
    if (hvt == MOD_MAIN_BASE + VT_MAP_HOVER_BASE) {
        uint64_t am = world_rd64(cam + 0x138);
        if (am) { *am_out = am; *is_fr_out = 0; return 1; }
    } else if (hvt == MOD_MAIN_BASE + VT_MAP_HOVER_FR) {
        uint64_t am = world_rd64(cam + 0x138);
        if (am) { *am_out = am; *is_fr_out = 1; return 1; }
    }
    return 0;
}

static void wake_area_map_tooltip(uint64_t cam) {
    uint64_t am = 0;
    int is_fr = 0;
    if (!area_map_from_cam(cam, &am, &is_fr)) return;
    int32_t st = 0;
    if (plat_mem_read(am + 0xec, &st, 4) && st >= 4) {
        int32_t zero = 0;
        memcpy((void *)(uintptr_t)(am + 0xec), &zero, 4);
    }
}

static int area_map_can_confirm(uint64_t cam) {
    uint64_t am = 0;
    int is_fr = 0;
    if (!area_map_from_cam(cam, &am, &is_fr)) return 1;   // Affinity Chart / World Map
    uint8_t tip_ready = 0;
    if (!plat_mem_read(am + 0x180, &tip_ready, 1) || !tip_ready) return 0;
    uint64_t holder = world_rd64(am + (is_fr ? 0xc850ull : 0x14720ull));
    uint64_t tip = holder ? world_rd64(holder + (is_fr ? 0x200ull : 0x2d0ull)) : 0;
    uint8_t tip_open = 0;
    if (tip && plat_mem_read(tip + 0x12c, &tip_open, 1)) return tip_open != 0;
    return 1;
}

// Kizunagram's camera matches stationary markers by their exact coordinates (main+0x60de8c).
static int affinity_marker(uint64_t cam, float target[2], float radius) {
    uint64_t begin = world_rd64(cam + 0x100), end = world_rd64(cam + 0x108);
    if (!begin || end < begin || (end - begin) % 0x40 || (end - begin) / 0x40 > 4096) return -1;
    float nearest = radius * radius, center[2];
    int found = -1;
    for (uint64_t entry = begin; entry < end; entry += 0x40) {
        struct {
            uint16_t enabled, reserved[5];
            float x, y;
        } marker;
        if (!plat_mem_read(entry + 0x14, &marker, sizeof marker) || !marker.enabled) continue;
        float dx = target[0] - marker.x, dy = target[1] - marker.y;
        float distance = dx * dx + dy * dy;
        if (distance <= nearest) {
            nearest = distance;
            center[0] = marker.x;
            center[1] = marker.y;
            found = (int)((entry - begin) / 0x40);
        }
    }
    if (found >= 0) memcpy(target, center, sizeof center);
    return found;
}

void ui_mouse_map_update(Cpu *c, uint64_t ctrl, uint64_t cam, uint32_t *moved_flag) {
    if (!ctrl || !cam || menu_is_open() || input_last_was_pad() || !has_input_listener) return;
    uint32_t disabled = 0;
    if (map_seen_frame == frame_seq || sort_open_frame + 2 >= frame_seq || !plat_mem_read(ctrl + 0x224, &disabled, 4) || (disabled & 14) == 14) return;
    map_seen_frame = frame_seq;

    MouseEvents ev = frame_ev;
    uint64_t now = plat_now_ns();
    int wake = map_wake_cam == cam && now <= map_wake_until_ns;
    if (wake) wake_area_map_tooltip(cam);
    if (map_confirm_index >= 0) {
        int32_t selected = -1;
        if (!wake || ev.lmb_click || ev.dragging) map_confirm_index = -1;
        else {
            rt_call(c, MOD_MAIN_BASE + FN_MAP_PICK_MARKER, 3, cam, (uint64_t)0, (uint64_t)1);
            if (plat_mem_read(cam + 0x120, &selected, sizeof selected) && selected == map_confirm_index) {
                input_ui_pulse(1ull << B_A, 3);
                map_confirm_index = -1;
            }
        }
    }
    int dragging = !(disabled & 2) && (ev.dragging || ev.release_was_drag) && (ev.drag_dx || ev.drag_dy);
    int click = !(disabled & 8) && ev.lmb_release && !ev.release_was_drag && !click_consumed;
    int zoom = !(disabled & 4) && ev.wheel != 0.0f && !wheel_consumed;
    if (!dragging && !click && !zoom) return;

    int pic[4];
    float cu, cv, center[2], scale;
    uint8_t *page = rt_patch_page();
    if (!page || !client_to_canvas_uv(ev.x, ev.y, &cu, &cv) || !gfx_present_picture_rect(pic) ||
        !plat_mem_read(cam + 0x1c0, center, sizeof center) || !plat_mem_read(ctrl + 0x214, &scale, sizeof scale) || !(scale > 0.0f)) return;
    float x = (cu - 0.5f) * 1280.0f, y = (cv - 0.5f) * 720.0f;
    if (dragging) {
        center[0] -= ev.drag_dx * 1280.0f / (pic[2] * res_ui_fit());
        center[1] -= ev.drag_dy * 720.0f / pic[3];
    }
    if (zoom) {
        uint64_t config = world_rd64(ctrl + 0x10);
        float limits[2];
        if (!config || !plat_mem_read(config + 0x60, limits, sizeof limits) || !(limits[0] > 0 && limits[1] >= limits[0])) return;
        float next = fminf(limits[1], fmaxf(limits[0], scale * powf(1.18f, ev.wheel)));
        // The controller stores both ends of the zoom interpolation per axis. Anchor the map coordinate under the cursor.
        float axes[2] = {next, next}, done = 1.0f;
        memcpy((void *)(uintptr_t)(cam + 0x50), axes, sizeof axes);
        memcpy((void *)(uintptr_t)(cam + 0x60), axes, sizeof axes);
        memcpy((void *)(uintptr_t)(cam + 0x70), &done, sizeof done);
        memcpy((void *)(uintptr_t)(ctrl + 0x214), &next, sizeof next);
        center[0] = (center[0] + x) * next / scale - x;
        center[1] = (center[1] + y) * next / scale - y;
        wheel_consumed = 1;
    }
    int marker = -1;
    if (click) {
        if (cv < 0.14f || cv > 0.88f) return;
        click_consumed = 1;
        center[0] += x;
        center[1] += y;
        uint64_t listener = world_rd64(cam + 0x130);
        if (listener == MOD_MAIN_BASE + VT_AFFINITY_COLONY || listener == MOD_MAIN_BASE + VT_AFFINITY_PERSON) {
            marker = affinity_marker(cam, center, listener == MOD_MAIN_BASE + VT_AFFINITY_COLONY ? 40.0f : 50.0f);
        }
        else if (x * x + y * y <= 44.0f * 44.0f) {
            wake_area_map_tooltip(cam);
            if (area_map_can_confirm(cam)) input_ui_pulse(1ull << B_A, 3);
            return;
        }
    }
    memcpy(page + UI_SCR_REF, center, sizeof center);
    rt_call(c, MOD_MAIN_BASE + FN_MAP_MOVE_TO, 4, ctrl, (uint64_t)(uintptr_t)(page + UI_SCR_REF), (uint64_t)(click && marker < 0), (uint64_t)(marker >= 0));
    map_confirm_index = marker;
    map_wake_cam = cam;
    map_wake_until_ns = now + 600000000;
    *moved_flag = 1;
}

// ---- Per-Screen Native Mouse Handlers

static void screen_chara_header(Cpu *c, uint64_t hdr, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    if (!in_canv || sort_open_frame + 2 >= frame_seq) return;
    uint64_t cw = world_rd64(hdr + 0x648);
    uint64_t ctx = world_rd64(hdr + 0x700);
    if (!cw || !ctx) return;
    uint8_t lr_en = 0, ctx_fl = 0;
    plat_mem_read(cw + 0x5ec, &lr_en, 1);
    plat_mem_read(ctx + 0x29c, &ctx_fl, 1);
    if (!lr_en || (ctx_fl & 4u)) return;
    uint32_t btn_grp = 4;
    plat_mem_read(hdr + 0x6e0, &btn_grp, 4);
    int prev_btn = btn_grp == 4 ? B_L : B_ZL;
    int next_btn = btn_grp == 4 ? B_R : B_ZR;
    int32_t cur_slot = 0, chara_cnt = 0;
    plat_mem_read(hdr + 0x654, &cur_slot, 4);
    plat_mem_read(ctx + 0x290, &chara_cnt, 4);
    if (chara_cnt > 7) chara_cnt = 7;

    // 1. L / R (or ZL / ZR on Soul Tree) buttons at cw + 0x4e0.
    float rl[4], rr[4];
    if (child_rect(c, cw + 0x4e0, "mc_IconButtonL", rl) && pt_in_rect(cu, cv, rl)) {
        *hover = 1;
        set_hover_hint(rl, 1);
        if (ev->lmb_click && !click_consumed) { click_consumed = 1; input_ui_pulse(1ull << prev_btn, 2); }
        return;
    }
    if (child_rect(c, cw + 0x4e0, "mc_IconButtonR", rr) && pt_in_rect(cu, cv, rr)) {
        *hover = 1;
        set_hover_hint(rr, 1);
        if (ev->lmb_click && !click_consumed) { click_consumed = 1; input_ui_pulse(1ull << next_btn, 2); }
        return;
    }

    // 2. Individual character portraits in cw + 0x68 (VT_CHARA_BAR_1).
    uint64_t list = cw + 0x68;
    uint64_t vt = world_rd64(list);
    if (vt != MOD_MAIN_BASE + VT_CHARA_BAR_1) return;
    uint64_t fn_cnt = world_rd64(vt + 0x20), fn_slot = world_rd64(vt + 0x10);
    if (!fn_cnt || !fn_slot) return;
    int vis_n = (int)(int32_t)rt_call(c, fn_cnt, 1, list);
    if (vis_n <= 0 || vis_n > 16) return;
    for (int s = 0; s < vis_n; s++) {
        uint64_t item = rt_call(c, fn_slot, 2, list, (uint64_t)s);
        if (!item) continue;
        uint8_t vis = 0;
        if (!plat_mem_read(item + 0x35, &vis, 1) || !vis) continue;
        uint32_t slot_idx = 0;
        if (!plat_mem_read(item + 0x30, &slot_idx, 4)) continue;
        float rect[4] = {0};
        if (!ref_rect(c, item + 0x08, rect) && !ref_rect(c, item + 0x20, rect)) continue;
        if (!pt_in_rect(cu, cv, rect)) continue;
        *hover = 1;
        set_hover_hint(rect, 1);
        if (ev->lmb_click && !click_consumed) {
            click_consumed = 1;
            if ((int)slot_idx != cur_slot && slot_idx < (uint32_t)chara_cnt) {
                uint8_t *page = rt_patch_page();
                if (!page) return;
                int32_t delta = (int)slot_idx - (cur_slot >= 0 ? cur_slot : 0);
                uint64_t event = (uint64_t)(uintptr_t)(page + UI_SCR_TMP);
                memcpy(page + UI_SCR_TMP, &delta, sizeof delta);
                if (rt_call(c, MOD_MAIN_BASE + FN_CHARA_DELTA, 2, hdr, event)) {
                    // Broadcast the same character-change event as MenuCharaHeader's shoulder input.
                    uint64_t owner = world_rd64(hdr + 0x10);
                    uint64_t listeners = world_rd64(owner + 0x30);
                    uint64_t change[] = {world_rd64(MOD_MAIN_BASE + 0x1b5e280) + 0x10, ctx, 2};
                    memcpy(page + UI_SCR_TMP, change, sizeof change);
                    for (uint64_t node = world_rd64(listeners + 8); node && node != listeners + 8; node = world_rd64(node)) {
                        rt_call(c, MOD_MAIN_BASE + FN_CHARA_NOTIFY, 2, node - 0x40, event);
                    }
                    play_ui_se(c);
                }
            }
        }
        return;
    }
}

static void screen_arts(Cpu *c, uint64_t win, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    if (!in_canv) return;
    uint64_t aw = world_rd64(win + 0x60c8);
    if (!aw) return;
    uint64_t lay = world_rd64(aw + 0x5268);
    if (!lay) return;
    uint8_t is_uro = 0;
    int32_t pane = 0, cur_slot = 0, cur_cat = 0;
    plat_mem_read(aw + 0x5180, &is_uro, 1);
    plat_mem_read(aw + 0x5118, &pane, 4);
    plat_mem_read(aw + 0x5124, &cur_slot, 4);
    plat_mem_read(aw + 0x80, &cur_cat, 4);

    static const char *const human_paths[7] = {
        "mc_TalentMainAnm/mc_TalentMain",
        "mc_TalentSubAnm01/mc_TalentSub", "mc_TalentSubAnm02/mc_TalentSub", "mc_TalentSubAnm03/mc_TalentSub",
        "mc_MasterAnm01/mc_Master", "mc_MasterAnm02/mc_Master", "mc_MasterAnm03/mc_Master",
    };
    int hit = -1;
    float hrect[4] = {0};
    if (is_uro) {
        // Ouroboros Talent (0) + 3 Uro Arts (1..3) at aw+0x5dd0/+0x5e28/+0x5e80 (or mc_TalentSubAnm01..03).
        static const uint64_t uro_refs[3] = {0x5dd0, 0x5e28, 0x5e80};
        if (child_rect(c, lay + 0x08, human_paths[0], hrect) && pt_in_rect(cu, cv, hrect)) {
            hit = 0;
        } else {
            for (int i = 0; i < 3; i++) {
                if ((ref_rect(c, aw + uro_refs[i], hrect) || child_rect(c, lay + 0x08, human_paths[i + 1], hrect)) &&
                    pt_in_rect(cu, cv, hrect)) {
                    hit = i + 1;
                    break;
                }
            }
        }
    } else {
        for (int i = 0; i < 7; i++) {
            if (child_rect(c, lay + 0x08, human_paths[i], hrect) && pt_in_rect(cu, cv, hrect)) {
                hit = i;
                break;
            }
        }
    }
    if (hit < 0) return;
    *hover = 1;
    set_hover_hint(hrect, 1);
    if (pane == 0) {
        if ((ev->moved || ev->lmb_click) && hit != cur_slot) {
            int want_cat = hit == 0 ? 0 : (hit <= 3 ? 1 : 2);
            if (cur_slot >= 0) rt_call(c, MOD_MAIN_BASE + FN_ARTS_UNSEL, 2, aw, (uint64_t)cur_slot);
            memcpy((void *)(uintptr_t)(aw + 0x5124), &hit, 4);
            if (!is_uro && want_cat != cur_cat) rt_call(c, MOD_MAIN_BASE + FN_ARTS_CAT, 3, aw, (uint64_t)want_cat, 1);
            rt_call(c, MOD_MAIN_BASE + FN_ARTS_SEL, 2, aw, (uint64_t)hit);
            play_ui_se(c);
        }
        if (ev->lmb_click && !click_consumed) {
            click_consumed = 1;
            input_ui_pulse(1ull << B_A, 3);
        }
    } else if (ev->lmb_click && !click_consumed) {
        click_consumed = 1;
        input_ui_pulse(1ull << B_B, 3);
    }
}

static void screen_gems(Cpu *c, uint64_t win, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    if (!in_canv) return;
    int32_t pane = 0;
    plat_mem_read(win + 0x60, &pane, 4);
    uint64_t eq = world_rd64(win + 0x21a8), tree = world_rd64(win + 0x1b08);
    uint64_t unfocus = pane == 1 ? tree : pane == 2 ? eq : 0;
    if (!unfocus) return;

    uint64_t vt = world_rd64(unfocus);
    uint64_t fn_cnt = vt ? world_rd64(vt + 0x20) : 0, fn_slot = vt ? world_rd64(vt + 0x10) : 0;
    if (!fn_cnt || !fn_slot) return;
    int vis_n = (int)(int32_t)rt_call(c, fn_cnt, 1, unfocus);
    if (vis_n <= 0 || vis_n > 32) return;
    for (int s = 0; s < vis_n; s++) {
        uint64_t item = rt_call(c, fn_slot, 2, unfocus, (uint64_t)s);
        if (!item) continue;
        uint8_t vis = 0;
        if (!plat_mem_read(item + 0x35, &vis, 1) || !vis) continue;
        uint32_t idx = 0;
        if (!plat_mem_read(item + 0x30, &idx, 4)) continue;
        float rect[4] = {0};
        int icon = gem_icon_hit(c, item, idx, unfocus == eq, cu, cv, rect);
        if (!icon && (unfocus == tree || (!ref_rect(c, item + 8, rect) && !ref_rect(c, item + 0x20, rect)) || !pt_in_rect(cu, cv, rect))) continue;
        *hover = 1;
        set_hover_hint(rect, icon ? MENU_HOVER_HEXAGON : 1);
        if (ev->lmb_click && !click_consumed) {
            click_consumed = 1;
            int target_pane = pane == 1 ? 2 : 1;
            rt_call(c, MOD_MAIN_BASE + FN_GEMS_PANE, 3, win, (uint64_t)target_pane, (uint64_t)(target_pane == 2 ? 1 : 0));
            rt_call(c, MOD_MAIN_BASE + FN_LIST_SELECT, 3, unfocus, (uint64_t)idx, 0);
            if (target_pane == 1) rt_call(c, MOD_MAIN_BASE + FN_GEMS_SLOT_UPD, 2, win, (uint64_t)idx);
            play_ui_se(c);
        }
        return;
    }
}

static void screen_skills(Cpu *c, uint64_t win, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    if (!in_canv) return;
    int32_t pane = 0, smode = 0;
    plat_mem_read(win + 0x1e4, &pane, 4);
    plat_mem_read(win + 0x1e8, &smode, 4);
    uint64_t slots = smode == 3 ? world_rd64(win + 0x15b8) : smode == 4 ? world_rd64(win + 0x1e00) : world_rd64(win + 0xc48);
    if (!slots) return;
    uint64_t vt = world_rd64(slots);
    uint64_t fn_cnt = vt ? world_rd64(vt + 0x20) : 0, fn_slot = vt ? world_rd64(vt + 0x10) : 0;
    if (!fn_cnt || !fn_slot) return;
    int vis_n = (int)(int32_t)rt_call(c, fn_cnt, 1, slots);
    if (vis_n <= 0 || vis_n > 16) return;
    int32_t cur_sel = -1;
    plat_mem_read(slots + 0x14, &cur_sel, 4);

    for (int s = 0; s < vis_n; s++) {
        uint64_t item = rt_call(c, fn_slot, 2, slots, (uint64_t)s);
        if (!item) continue;
        uint8_t vis = 0;
        if (!plat_mem_read(item + 0x35, &vis, 1) || !vis) continue;
        uint32_t idx = 0;
        if (!plat_mem_read(item + 0x30, &idx, 4)) continue;
        float rect[4] = {0};
        if (!ref_rect(c, item + 0x08, rect) && !ref_rect(c, item + 0x20, rect)) continue;
        if (!pt_in_rect(cu, cv, rect)) continue;
        *hover = 1;
        set_hover_hint(rect, 1);
        if ((ev->moved || ev->lmb_click) && (int)idx != cur_sel) {
            if (pane == 1) rt_call(c, MOD_MAIN_BASE + FN_LIST_SELECT, 3, slots, (uint64_t)idx, 0);
            rt_call(c, MOD_MAIN_BASE + FN_SKILL_DETAIL, 3, win, (uint64_t)smode, (uint64_t)idx);
        }
        if (ev->lmb_click && !click_consumed) {
            click_consumed = 1;
            if (pane == 2) input_ui_pulse(1ull << B_B, 3);
            else if (smode <= 2 && idx >= 4) input_ui_pulse(1ull << B_A, 3);
        }
        return;
    }
}

static void screen_quests(Cpu *c, uint64_t win, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    if (!in_canv) return;
    uint64_t qtab = world_rd64(win + 0x19c8);
    if (qtab) {
        tick_steps(qtab);
        // L / R buttons at qtab + 0x488 pulse native B_L/B_R so Quests::onTabLR (0xa61d18) reloads the quest list too.
        float rl[4] = {0}, rr[4] = {0};
        if (child_rect(c, qtab + 0x488, "mc_LButton", rl) && pt_in_rect(cu, cv, rl)) {
            *hover = 1;
            set_hover_hint(rl, 1);
            if (ev->lmb_click && !click_consumed) { click_consumed = 1; input_ui_pulse(1ull << B_L, 2); }
            return;
        }
        if (child_rect(c, qtab + 0x488, "mc_RButton", rr) && pt_in_rect(cu, cv, rr)) {
            *hover = 1;
            set_hover_hint(rr, 1);
            if (ev->lmb_click && !click_consumed) { click_consumed = 1; input_ui_pulse(1ull << B_R, 2); }
            return;
        }
        // Individual category tabs directly under qtab + 0x488 ("mc_IconListTab01..05", cur tab at win + 0x1a10 is 1-based).
        int32_t cur_tab_1 = 1, ntabs = 5;
        plat_mem_read(win + 0x1a10, &cur_tab_1, 4);
        plat_mem_read(qtab + 0x20, &ntabs, 4);
        if (ntabs < 1 || ntabs > 5) ntabs = 5;
        int cur_tab = cur_tab_1 > 0 ? cur_tab_1 - 1 : 0;
        for (int i = 0; i < ntabs; i++) {
            char tp[24];
            snprintf(tp, sizeof tp, "mc_IconListTab%02d", i + 1);
            float tr[4] = {0};
            if (!child_rect(c, qtab + 0x488, tp, tr) || !pt_in_rect(cu, cv, tr)) continue;
            *hover = 1;
            set_hover_hint(tr, 1);
            if (ev->lmb_click && !click_consumed && i != cur_tab) {
                click_consumed = 1;
                int b = -1, cnt = 0;
                wrap_steps(cur_tab, i, ntabs, B_L, B_R, &b, &cnt);
                queue_steps(qtab, b, cnt);
            }
            return;
        }
    }
    // Right-hand Quest Details ZL / ZR info page wheel.
    if (cu >= 0.48f && fabsf(ev->wheel) >= 0.5f && !wheel_consumed) {
        uint64_t info = world_rd64(win + 0x1b0);
        if (info) {
            wheel_consumed = 1;
            rt_call(c, MOD_MAIN_BASE + (ev->wheel > 0.0f ? FN_QUEST_INFO_PREV : FN_QUEST_INFO_NEXT), 1, info);
        }
    }
}

static void screen_party_skills(Cpu *c, uint64_t win, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    if (!in_canv) return;
    uint64_t pw = world_rd64(win + 0x13b0);
    if (!pw) return;
    uint8_t sub = 0;
    if (plat_mem_read(pw + 0x108c, &sub, 1) && sub) return;
    uint64_t cat_w = world_rd64(pw + 0xa0);
    if (!cat_w) return;
    int32_t cur_tab = 0;
    plat_mem_read(pw + 0x1088, &cur_tab, 4);

    float r[4] = {0};
    if (child_rect(c, cat_w + 0x08, "mc_LButton", r) && pt_in_rect(cu, cv, r)) {
        *hover = 1;
        set_hover_hint(r, 1);
        if (ev->lmb_click && !click_consumed) {
            click_consumed = 1;
            rt_call(c, MOD_MAIN_BASE + FN_PSKILL_TAB, 2, pw, (uint64_t)(int64_t)-1);
            rt_call(c, MOD_MAIN_BASE + FN_PSKILL_GUIDE, 1, win);
        }
        return;
    }
    if (child_rect(c, cat_w + 0x08, "mc_RButton", r) && pt_in_rect(cu, cv, r)) {
        *hover = 1;
        set_hover_hint(r, 1);
        if (ev->lmb_click && !click_consumed) {
            click_consumed = 1;
            rt_call(c, MOD_MAIN_BASE + FN_PSKILL_TAB, 2, pw, 1);
            rt_call(c, MOD_MAIN_BASE + FN_PSKILL_GUIDE, 1, win);
        }
        return;
    }
    // 0x7f2f9c steps +1 or -1 mod 3 across mc_IconListTab01..03 (table 0x1adf6a0).
    static const char *const tabs[3] = {"mc_IconListTab01", "mc_IconListTab02", "mc_IconListTab03"};
    float boxes[3][4] = {{0}};
    for (int i = 0; i < 3; i++) child_rect(c, cat_w + 8, tabs[i], boxes[i]);
    for (int i = 0; i < 3; i++) {
        float *box = boxes[i];
        if (box[2] <= box[0]) continue;
        if (cur_tab >= 0 && cur_tab < 3 && boxes[cur_tab][3] > boxes[cur_tab][1]) {
            box[1] = boxes[cur_tab][1];
            box[3] = boxes[cur_tab][3];
        }
        if (pt_in_rect(cu, cv, box)) {
            *hover = 1;
            set_hover_hint(box, 1);
            if (ev->lmb_click && !click_consumed && i != cur_tab) {
                click_consumed = 1;
                int step = ((i - cur_tab + 3) % 3) == 1 ? 1 : -1;
                rt_call(c, MOD_MAIN_BASE + FN_PSKILL_TAB, 2, pw, (uint64_t)(int64_t)step);
                rt_call(c, MOD_MAIN_BASE + FN_PSKILL_GUIDE, 1, win);
            }
            return;
        }
    }
    // Wheel over the top tab bar switches Party Skills tabs.
    float bar[4] = {0};
    if (fabsf(ev->wheel) >= 0.5f && !wheel_consumed && ((ref_rect(c, cat_w + 0x08, bar) && pt_in_rect(cu, cv, bar)) || cv < 0.22f)) {
        wheel_consumed = 1;
        rt_call(c, MOD_MAIN_BASE + FN_PSKILL_TAB, 2, pw, (uint64_t)(int64_t)(ev->wheel > 0.0f ? -1 : 1));
        rt_call(c, MOD_MAIN_BASE + FN_PSKILL_GUIDE, 1, win);
    }
}

static void screen_change_time(Cpu *c, uint64_t win, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    uint64_t tw = world_rd64(win + 0xd0);
    if (!tw) return;
    if (fabsf(ev->wheel) >= 0.5f && !wheel_consumed) {
        wheel_consumed = 1;
        rt_call(c, MOD_MAIN_BASE + (ev->wheel > 0.0f ? FN_TIME_INC : FN_TIME_DEC), 1, tw);
        return;
    }
    if (!in_canv) return;
    float rl[4] = {0}, rr[4] = {0}, rc[4] = {0};
    // Verified paths under tw + 0x68: "mc_List/mc_BtnL" and "mc_List/mc_BtnR" (0x8237a0..0x823840).
    if (child_rect(c, tw + 0x68, "mc_List/mc_BtnL", rl) && pt_in_rect(cu, cv, rl)) {
        *hover = 1;
        set_hover_hint(rl, 1);
        if (ev->lmb_click && !click_consumed) { click_consumed = 1; rt_call(c, MOD_MAIN_BASE + FN_TIME_DEC, 1, tw); }
        return;
    }
    if (child_rect(c, tw + 0x68, "mc_List/mc_BtnR", rr) && pt_in_rect(cu, cv, rr)) {
        *hover = 1;
        set_hover_hint(rr, 1);
        if (ev->lmb_click && !click_consumed) { click_consumed = 1; rt_call(c, MOD_MAIN_BASE + FN_TIME_INC, 1, tw); }
        return;
    }
    if (child_rect(c, tw + 0x68, "mc_Clock/mc_Back", rc)) {
        float dx = (2.0f * cu - rc[0] - rc[2]) / (rc[2] - rc[0]);
        float dy = (2.0f * cv - rc[1] - rc[3]) / (rc[3] - rc[1]);
        int in_clock = dx * dx + dy * dy <= 1.0f;
        if (in_clock) {
            *hover = 1;
            set_hover_hint(rc, MENU_HOVER_ELLIPSE | (clock_dragging ? 2 : 0));
        }
        if (in_clock && ev->lmb_click && !click_consumed) { clock_dragging = 1; click_consumed = 1; }
        if (clock_dragging && ev->lmb_down) {
            if (dx * dx + dy * dy >= 0.01f) {
                float ang = atan2f(dx, -dy);
                if (ang < 0.0f) ang += 6.2831853f;
                int want12 = ((int)roundf(ang * 12.0f / 6.2831853f)) % 12;
                int32_t cur_h = 0;
                plat_mem_read(tw + 0x84, &cur_h, 4);
                int diff = (want12 - (cur_h % 12) + 12) % 12;
                if (diff > 6) diff -= 12;
                int steps = diff < 0 ? -diff : diff;
                if (steps > 6) steps = 6;
                for (int s = 0; s < steps; s++)
                    rt_call(c, MOD_MAIN_BASE + (diff > 0 ? FN_TIME_INC : FN_TIME_DEC), 1, tw);
            }
        }
    }
}

static void screen_tips_and_tutorial(Cpu *c, uint64_t win, int is_tut, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    if (is_tut) {
        int32_t kind = 0;
        plat_mem_read(win + 0xd28, &kind, 4);
        uint64_t tw = kind == 5 ? world_rd64(win + 0xac8) : 0;
        if (!tw) return;
        uint64_t inner = world_rd64(tw + 0x4a0);
        uint32_t n = 0;
        if (inner) plat_mem_read(inner + 0x390, &n, 4);
        if (n > 1 && fabsf(ev->wheel) >= 0.5f && !wheel_consumed) {
            wheel_consumed = 1;
            rt_call(c, MOD_MAIN_BASE + FN_TUT_PAGE, 2, tw, (uint64_t)(ev->wheel > 0.0f ? 1 : 0));
            return;
        }
        if (in_canv && inner && n > 1) {
            float rp[4] = {0}, rn[4] = {0};
            uint64_t lp = world_rd64(inner + 0x3a8), np = world_rd64(inner + 0x3b0);
            if (lp && part_canvas_uv_rect(lp, rp) && pt_in_rect(cu, cv, rp)) {
                *hover = 1; set_hover_hint(rp, 1);
                if (ev->lmb_click && !click_consumed) { click_consumed = 1; rt_call(c, MOD_MAIN_BASE + FN_TUT_PAGE, 2, tw, 1); }
                return;
            }
            if (np && part_canvas_uv_rect(np, rn) && pt_in_rect(cu, cv, rn)) {
                *hover = 1; set_hover_hint(rn, 1);
                if (ev->lmb_click && !click_consumed) { click_consumed = 1; rt_call(c, MOD_MAIN_BASE + FN_TUT_PAGE, 2, tw, 0); }
                return;
            }
        }
        if (in_canv) {
            float ra[4] = {0};
            if (child_rect(c, tw + 0x70, "mc_GroupTips/mc_Announce_01", ra) && pt_in_rect(cu, cv, ra)) {
                *hover = 1; set_hover_hint(ra, 1);
                if (ev->lmb_click && !click_consumed) { click_consumed = 1; input_ui_pulse(1ull << B_A, 3); }
            }
        }
        return;
    }

    // System -> Tips: top TabBar L/R step by +/-1 (never first/last), right info card pages flip via L/R arrows or wheel.
    uint64_t tab_bar = world_rd64(win + 0x12b0);
    if (tab_bar && in_canv) {
        uint8_t nested = 0;
        plat_mem_read(tab_bar + 0x661, &nested, 1);
        float rl[4] = {0}, rr[4] = {0};
        if (child_rect(c, tab_bar + 0x5f0, nested ? "mc_Tab/mc_BtnL" : "mc_BtnL", rl) && pt_in_rect(cu, cv, rl)) {
            *hover = 1; set_hover_hint(rl, 1);
            if (ev->lmb_click && !click_consumed) {
                click_consumed = 1;
                rt_call(c, MOD_MAIN_BASE + FN_LIST_MOVE, 2, tab_bar, 1);
                rt_call(c, MOD_MAIN_BASE + FN_TIPS_TAB_FLASH, 2, tab_bar, 1);
                play_ui_se(c);
            }
            return;
        }
        if (child_rect(c, tab_bar + 0x5f0, nested ? "mc_Tab/mc_BtnR" : "mc_BtnR", rr) && pt_in_rect(cu, cv, rr)) {
            *hover = 1; set_hover_hint(rr, 1);
            if (ev->lmb_click && !click_consumed) {
                click_consumed = 1;
                rt_call(c, MOD_MAIN_BASE + FN_LIST_MOVE, 2, tab_bar, 0);
                rt_call(c, MOD_MAIN_BASE + FN_TIPS_TAB_FLASH, 2, tab_bar, 0);
                play_ui_se(c);
            }
            return;
        }
    }

    uint64_t info = world_rd64(win + 0xc40);
    uint64_t inner = info ? world_rd64(info + 0x4a0) : 0;
    if (!inner) return;
    uint32_t n = 0;
    plat_mem_read(inner + 0x390, &n, 4);
    if (n <= 1) return;
    if (in_canv) {
        float rp[4] = {0}, rn[4] = {0};
        uint64_t lp = world_rd64(inner + 0x3a8), np = world_rd64(inner + 0x3b0);
        if (lp && part_canvas_uv_rect(lp, rp) && pt_in_rect(cu, cv, rp)) {
            *hover = 1; set_hover_hint(rp, 1);
            if (ev->lmb_click && !click_consumed) {
                click_consumed = 1;
                rt_call(c, MOD_MAIN_BASE + FN_TIPS_PAGE, 2, info, (uint64_t)(int64_t)-1);
                play_ui_se(c);
            }
            return;
        }
        if (np && part_canvas_uv_rect(np, rn) && pt_in_rect(cu, cv, rn)) {
            *hover = 1; set_hover_hint(rn, 1);
            if (ev->lmb_click && !click_consumed) {
                click_consumed = 1;
                rt_call(c, MOD_MAIN_BASE + FN_TIPS_PAGE, 2, info, 1);
                play_ui_se(c);
            }
            return;
        }
    }
    // Scrolling over the right-hand tip info pane cycles tip pages (left-hand list scrolls list viewport cleanly).
    if (cu >= 0.44f && fabsf(ev->wheel) >= 0.5f && !wheel_consumed) {
        wheel_consumed = 1;
        rt_call(c, MOD_MAIN_BASE + FN_TIPS_PAGE, 2, info, (uint64_t)(int64_t)(ev->wheel > 0.0f ? -1 : 1));
        play_ui_se(c);
    }
}

static void screen_hero_roster(Cpu *c, uint64_t win, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    uint64_t hr = world_rd64(win + 0x2e8);
    if (!hr) return;
    int32_t cur_tab = 0;
    plat_mem_read(hr + 0xb0, &cur_tab, 4);
    if (cur_tab < 1) return;   // Hero Grid view (tab 0): handled by MenuListBase

    if (fabsf(ev->wheel) >= 0.5f && !wheel_consumed) {
        wheel_consumed = 1;
        rt_call(c, MOD_MAIN_BASE + (ev->wheel > 0.0f ? FN_HERO_PREV : FN_HERO_NEXT), 1, win);
        return;
    }
    if (!in_canv) return;
    float rl[4] = {0}, rr[4] = {0}, rd[4] = {0};
    if (ref_rect(c, hr + 0x90, rl) && pt_in_rect(cu, cv, rl)) {
        *hover = 1; set_hover_hint(rl, 1);
        if (ev->lmb_click && !click_consumed) { click_consumed = 1; rt_call(c, MOD_MAIN_BASE + FN_HERO_PREV, 1, win); }
        return;
    }
    if (ref_rect(c, hr + 0xa0, rr) && pt_in_rect(cu, cv, rr)) {
        *hover = 1; set_hover_hint(rr, 1);
        if (ev->lmb_click && !click_consumed) { click_consumed = 1; rt_call(c, MOD_MAIN_BASE + FN_HERO_NEXT, 1, win); }
        return;
    }
    if (ref_rect(c, hr + 0x80, rd) && pt_in_rect(cu, cv, rd)) {
        int ntabs = (rt_call(c, MOD_MAIN_BASE + FN_HERO_2TABS, 2, hr, 0) & 1) ? 2 : 3;
        float w = (rd[2] - rd[0]) / (float)ntabs;
        int dot = clamp_i((int)((cu - rd[0]) / (w > 1e-4f ? w : 1.0f)), 0, ntabs - 1);
        float drect[4] = {rd[0] + dot * w, rd[1], rd[0] + (dot + 1) * w, rd[3]};
        *hover = 1; set_hover_hint(drect, 1);
        if (ev->lmb_click && !click_consumed && (dot + 1) != cur_tab) {
            click_consumed = 1;
            int32_t zero = 0, hero_idx = 0;
            plat_mem_read(win + 0x60, &hero_idx, 4);
            rt_call(c, MOD_MAIN_BASE + FN_HERO_SET_TAB, 3, hr, (uint64_t)(dot + 1), 0);
            memcpy((void *)(uintptr_t)(win + 0x200), &zero, 4);
            play_ui_se(c);
            rt_call(c, MOD_MAIN_BASE + FN_HERO_REFRESH, 2, win, (uint64_t)hero_idx);
        }
    }
}

static void screen_control_guide(Cpu *c, uint64_t win, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    uint64_t cg = world_rd64(win + 0x150);
    if (!cg) return;
    int32_t mode_arg = 0;
    plat_mem_read(win + 0x180, &mode_arg, 4);

    // Keyboard Left/Right (WASD/Arrows/Q/E) AND mouse wheel cycle Control Guide slides directly.
    int step = 0;
    if (frame_menu_lr != 0) step = frame_menu_lr;
    else if (fabsf(ev->wheel) >= 0.5f && !wheel_consumed) { wheel_consumed = 1; step = ev->wheel > 0.0f ? -1 : 1; }
    if (step != 0) {
        if (rt_call(c, MOD_MAIN_BASE + FN_CTRL_GUIDE_STEP, 3, cg, (uint64_t)(int64_t)step, (uint64_t)mode_arg) & 1)
            play_ui_se(c);
        return;
    }
    if (!in_canv) return;
    float rl[4] = {0}, rr[4] = {0};
    uint64_t lp = world_rd64(cg + 0xf8), rp = world_rd64(cg + 0x100);
    if (lp && part_canvas_uv_rect(lp, rl) && pt_in_rect(cu, cv, rl)) {
        *hover = 1; set_hover_hint(rl, 1);
        if (ev->lmb_click && !click_consumed) {
            click_consumed = 1;
            if (rt_call(c, MOD_MAIN_BASE + FN_CTRL_GUIDE_STEP, 3, cg, (uint64_t)(int64_t)-1, (uint64_t)mode_arg) & 1)
                play_ui_se(c);
        }
        return;
    }
    if (rp && part_canvas_uv_rect(rp, rr) && pt_in_rect(cu, cv, rr)) {
        *hover = 1; set_hover_hint(rr, 1);
        if (ev->lmb_click && !click_consumed) {
            click_consumed = 1;
            if (rt_call(c, MOD_MAIN_BASE + FN_CTRL_GUIDE_STEP, 3, cg, 1, (uint64_t)mode_arg) & 1)
                play_ui_se(c);
        }
    }
}

// Resolve exact Options metadata (cur_val, min_val, max_val, kind, choices) matching OptionsWidget::changeOption (0x7a913c..0x7a9268).
static int options_query_val(Cpu *c, uint64_t ow, int cat_idx, int opt_idx, int *cur_out, int *min_out, int *max_out,
                             int *kind_out, int *choices_out) {
    if (cat_idx < 0 || opt_idx < 0) return 0;
    uint8_t *page = (uint8_t *)rt_patch_page();
    if (!page) return 0;
    uint64_t world = world_rd64(ow + 0x68);
    if (!world) return 0;
    int32_t rcat = cat_idx + 1;
    uint64_t hcat_n = world_rd64(ow + 0x1d78);
    if (hcat_n > 32) hcat_n = 32;
    for (uint64_t i = 0; i < hcat_n; i++) {
        int32_t hc = 0;
        if (plat_mem_read(ow + 0x1d28 + i * 4ull, &hc, 4) && rcat >= hc) rcat++;
    }
    uint64_t bm = rt_call(c, MOD_MAIN_BASE + FN_OPT_BDAT_MGR, 1, world);
    uint64_t tbl = bm ? rt_call(c, MOD_MAIN_BASE + FN_OPT_BDAT_TBL, 2, bm, 0x12b) : 0;
    if (!tbl) return 0;
    uint64_t row_p = world_rd64(tbl + (uint64_t)(int64_t)rcat * 16ull + 0x18ull);
    int32_t base = row_p ? (int32_t)rt_call(c, MOD_MAIN_BASE + FN_OPT_BDAT_BASE, 1, row_p) : 0;
    int32_t ropt = base + opt_idx;
    uint64_t hopt_n = world_rd64(ow + 0x1e20);
    if (hopt_n > 64) hopt_n = 64;
    for (uint64_t i = 0; i < hopt_n; i++) {
        int32_t hc = 0, ho = 0;
        if (plat_mem_read(ow + 0x1d80 + i * 8ull, &hc, 4) && hc == rcat &&
            plat_mem_read(ow + 0x1d84 + i * 8ull, &ho, 4) && ropt >= ho)
            ropt++;
    }
    uint64_t ctx = (uint64_t)(uintptr_t)(page + UI_SCR_TMP);
    memset(page + UI_SCR_TMP, 0, 0x40);
    rt_call(c, MOD_MAIN_BASE + FN_OPT_CTX_INIT, 2, ctx, world);
    if (!(rt_call(c, MOD_MAIN_BASE + FN_OPT_CTX_FIND, 3, ctx, (uint64_t)rcat, (uint64_t)ropt) & 1)) return 0;
    uint32_t opt_id = (uint32_t)(rt_call(c, MOD_MAIN_BASE + FN_OPT_CTX_ID, 1, ctx) & 0xffu);
    uint16_t cur_v = 0;
    if (opt_id <= 0x4fu) plat_mem_read(ow + 0x70 + (uint64_t)opt_id * 2ull, &cur_v, 2);
    *cur_out = (int)cur_v;
    *min_out = (int)(uint16_t)rt_call(c, MOD_MAIN_BASE + FN_OPT_CTX_MIN, 1, ctx);
    *max_out = (int)(uint16_t)rt_call(c, MOD_MAIN_BASE + FN_OPT_CTX_MAX, 1, ctx);
    if (kind_out) *kind_out = (int)(uint32_t)rt_call(c, MOD_MAIN_BASE + FN_OPT_CTX_KIND, 1, ctx);
    if (choices_out) *choices_out = (int)(uint32_t)rt_call(c, MOD_MAIN_BASE + FN_OPT_CTX_CHOICES, 1, ctx);
    return 1;
}

static void screen_options(Cpu *c, uint64_t win, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    uint64_t ow = world_rd64(win + 0x1f38);
    if (!ow) return;
    int32_t focus_pane = 0;
    plat_mem_read(ow + 0x110, &focus_pane, 4);
    if (focus_pane == 3 || focus_pane == 4) {
        // Brightness and Background Lineup have their own embedded arrow widgets.
        uint64_t arrows = ow + (focus_pane == 4 ? 0x1bc0 + 0xc8 : 0x1a60 + 0xb8);
        for (int side = 0; in_canv && side < 2; side++) {
            uint64_t arrow = world_rd64(arrows + side * 0x20);
            float rect[4];
            if (!arrow || !ref_rect(c, arrow + 8, rect) || !pt_in_rect(cu, cv, rect)) continue;
            *hover = 1;
            set_hover_hint(rect, 1);
            if (ev->lmb_click && !click_consumed) {
                click_consumed = 1;
                input_ui_pulse(1ull << (side ? B_RIGHT : B_LEFT), 1);
            }
            break;
        }
        return;
    }
    uint64_t cat_wrap = world_rd64(ow + 0x9d0);
    uint64_t cat_list = cat_wrap ? cat_wrap + 0x68 : 0;
    uint64_t opt_list = ow + 0xa60;

    int32_t cat_idx = 0;
    if (cat_list) plat_mem_read(cat_list + 0x14, &cat_idx, 4);

    // Active slider drag continues smoothly even if cursor leaves row vertically.
    if (opt_drag_ow == ow && opt_drag_idx >= 0) {
        if (!ev->lmb_down || !in_canv) {
            opt_drag_ow = 0;
            opt_drag_idx = -1;
        } else {
            float span = opt_drag_u1 - opt_drag_u0;
            float t = span > 1e-4f ? (cu - opt_drag_u0) / span : 0.0f;
            if (t < 0.0f) t = 0.0f;
            if (t > 1.0f) t = 1.0f;
            int want = opt_drag_min + (int)roundf(t * (float)(opt_drag_max - opt_drag_min));
            int cur_v = 0, mn = 0, mx = 0;
            if (options_query_val(c, ow, opt_drag_cat, opt_drag_idx, &cur_v, &mn, &mx, NULL, NULL) && want != cur_v) {
                rt_call(c, MOD_MAIN_BASE + FN_OPT_CHANGE, 4, ow, (uint64_t)opt_drag_cat, (uint64_t)opt_drag_idx,
                        (uint64_t)(int64_t)(want - cur_v));
                uint64_t ovt = world_rd64(opt_list);
                uint64_t fn_slot = ovt ? world_rd64(ovt + 0x10) : 0;
                int32_t osc = 0;
                plat_mem_read(opt_list + 0x18, &osc, 4);
                int vis_s = opt_drag_idx - osc;
                uint64_t slot = (fn_slot && vis_s >= 0 && vis_s < 16) ? rt_call(c, fn_slot, 2, opt_list, (uint64_t)vis_s) : 0;
                if (slot) rt_call(c, MOD_MAIN_BASE + FN_OPT_ROW_REFRESH, 3, ow, slot, (uint64_t)opt_drag_idx);
            }
            *hover = 1;
            return;
        }
    }
    if (!in_canv) return;

    // 1. Clicking a left category while inside right pane jumps straight to that category without manual B/RMB.
    if (focus_pane == 2 && cat_list) {
        uint64_t cvt = world_rd64(cat_list);
        uint64_t fn_cnt = cvt ? world_rd64(cvt + 0x20) : 0, fn_slot = cvt ? world_rd64(cvt + 0x10) : 0;
        int n = (fn_cnt && fn_slot) ? (int)(int32_t)rt_call(c, fn_cnt, 1, cat_list) : 0;
        if (n > 16) n = 16;
        for (int s = 0; s < n; s++) {
            uint64_t item = rt_call(c, fn_slot, 2, cat_list, (uint64_t)s);
            uint8_t vis = 0;
            uint32_t idx = 0;
            if (!item || !plat_mem_read(item + 0x35, &vis, 1) || !vis || !plat_mem_read(item + 0x30, &idx, 4)) continue;
            float r[4] = {0};
            if ((!ref_rect(c, item + 0x40, r) && !ref_rect(c, item + 8, r)) || !pt_in_rect(cu, cv, r)) continue;
            *hover = 1; set_hover_hint(r, 1);
            if (ev->lmb_click && !click_consumed) {
                click_consumed = 1;
                rt_call(c, MOD_MAIN_BASE + FN_OPT_LEAVE_RIGHT, 1, ow);
                rt_call(c, MOD_MAIN_BASE + FN_LIST_SELECT, 3, cat_list, (uint64_t)idx, 0);
                rt_call(c, MOD_MAIN_BASE + FN_OPT_ENTER_RIGHT, 1, ow);
            }
            return;
        }
    }

    // 2. Direct per-row controls on the right pane: L/R arrows, discrete bottom choice pips, and draggable slider bars.
    uint64_t ovt = world_rd64(opt_list);
    uint64_t fn_cnt = ovt ? world_rd64(ovt + 0x20) : 0, fn_slot = ovt ? world_rd64(ovt + 0x10) : 0;
    if (!fn_cnt || !fn_slot) return;
    int vis_n = (int)(int32_t)rt_call(c, fn_cnt, 1, opt_list);
    if (vis_n <= 0 || vis_n > 20) return;
    int32_t osc = 0, osel = 0;
    plat_mem_read(opt_list + 0x18, &osc, 4);
    plat_mem_read(opt_list + 0x14, &osel, 4);

    static const struct { char ch; int n; } pip_sets[4] = {{'B', 2}, {'C', 3}, {'D', 4}, {'E', 5}};
    static const struct { uint64_t off; const char *fmt; int n; } gauge_sets[3] = {
        {0x58, "mc_Gauge03_2Anm%02d", 3}, {0x78, "mc_Gauge05Anm%02d", 5}, {0x98, "mc_Gauge10Anm%02d", 10},
    };

    for (int s = 0; s < vis_n; s++) {
        uint64_t slot = rt_call(c, fn_slot, 2, opt_list, (uint64_t)s);
        uint8_t vis = 0;
        uint32_t sidx = 0;
        if (!slot || !plat_mem_read(slot + 0x35, &vis, 1) || !vis || !plat_mem_read(slot + 0x30, &sidx, 4)) continue;
        float row_r[4] = {0};
        if (!ref_rect(c, slot + 0x08, row_r) || cv < row_r[1] || cv > row_r[3]) continue;
        int real_opt = osc + (int)sidx;
        int cur_v = 0, mn = 0, mx = 0, okind = 0, ochoices = 0;
        int has_meta = options_query_val(c, ow, cat_idx, real_opt, &cur_v, &mn, &mx, &okind, &ochoices);
        int span_v = mx - mn + 1;
        int active_arr = (okind == 2) ? (span_v <= 3 ? 1 : span_v <= 5 ? 2 : 3) : 0;

        // The cursor rect hosts an embedded layout. Use each arrow widget's live layout reference.
        for (int side = 0; side < 2; side++) {
            uint64_t arrow = world_rd64(slot + 0xd0 + active_arr * 0x40 + side * 0x20);
            float rect[4];
            if (!arrow || !ref_rect(c, arrow + 8, rect) || !pt_in_rect(cu, cv, rect)) continue;
            *hover = 1;
            set_hover_hint(rect, 1);
            if (ev->lmb_click && !click_consumed) {
                click_consumed = 1;
                if (focus_pane != 2) rt_call(c, MOD_MAIN_BASE + FN_OPT_ENTER_RIGHT, 1, ow);
                rt_call(c, MOD_MAIN_BASE + FN_LIST_SELECT, 3, opt_list, (uint64_t)real_opt, (uint64_t)osc);
                rt_call(c, MOD_MAIN_BASE + FN_OPT_CHANGE, 4, ow, (uint64_t)cat_idx, (uint64_t)real_opt, (uint64_t)(int64_t)(side ? 1 : -1));
                rt_call(c, MOD_MAIN_BASE + FN_OPT_ROW_REFRESH, 3, ow, slot, (uint64_t)real_opt);
            }
            return;
        }
        if (!pt_in_rect(cu, cv, row_r)) continue;
        // (b) Discrete bottom selection pips + clickable value box (e.g. Camera -> Invert Up/Down).
        if (has_meta && okind == 1 && ochoices >= 2 && ochoices <= 5) {
            int ps = ochoices - 2;
            for (int k = 0; k < pip_sets[ps].n; k++) {
                char pk[40];
                snprintf(pk, sizeof pk, "mc_ChangeAll/mc_Change%c%02d", pip_sets[ps].ch, k + 1);
                float pr[4] = {0};
                if (!child_rect(c, slot + 0x38, pk, pr)) continue;
                pr[1] -= 0.005f; pr[3] += 0.005f;
                if (!pt_in_rect(cu, cv, pr)) continue;
                *hover = 1; set_hover_hint(pr, 1);
                if (ev->lmb_click && !click_consumed) {
                    click_consumed = 1;
                    if (focus_pane != 2) rt_call(c, MOD_MAIN_BASE + FN_OPT_ENTER_RIGHT, 1, ow);
                    rt_call(c, MOD_MAIN_BASE + FN_LIST_SELECT, 3, opt_list, (uint64_t)real_opt, (uint64_t)osc);
                    int want = clamp_i(mn + k, mn, mx);
                    if (want != cur_v) {
                        rt_call(c, MOD_MAIN_BASE + FN_OPT_CHANGE, 4, ow, (uint64_t)cat_idx, (uint64_t)real_opt,
                                (uint64_t)(int64_t)(want - cur_v));
                        rt_call(c, MOD_MAIN_BASE + FN_OPT_ROW_REFRESH, 3, ow, slot, (uint64_t)real_opt);
                    }
                }
                return;
            }
            float vr[4] = {0};
            if (child_rect(c, slot + 0x38, "rect_Txt", vr) && pt_in_rect(cu, cv, vr)) {
                *hover = 1; set_hover_hint(vr, 1);
                if (ev->lmb_click && !click_consumed) {
                    click_consumed = 1;
                    if (focus_pane != 2) rt_call(c, MOD_MAIN_BASE + FN_OPT_ENTER_RIGHT, 1, ow);
                    rt_call(c, MOD_MAIN_BASE + FN_LIST_SELECT, 3, opt_list, (uint64_t)real_opt, (uint64_t)osc);
                    int next_v = cur_v < mx ? cur_v + 1 : mn;
                    if (next_v != cur_v) {
                        rt_call(c, MOD_MAIN_BASE + FN_OPT_CHANGE, 4, ow, (uint64_t)cat_idx, (uint64_t)real_opt,
                                (uint64_t)(int64_t)(next_v - cur_v));
                        rt_call(c, MOD_MAIN_BASE + FN_OPT_ROW_REFRESH, 3, ow, slot, (uint64_t)real_opt);
                    }
                }
                return;
            }
        }

        // (c) Draggable slider bars (3-step, 5-step, 10-step — e.g. Camera Reset Speed).
        if (has_meta && okind == 2 && mx > mn) {
            int gs = active_arr - 1;
            float bar[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            int found = 0;
            for (int k = 1; k <= gauge_sets[gs].n; k++) {
                char gp[40];
                snprintf(gp, sizeof gp, gauge_sets[gs].fmt, k);
                float gr[4] = {0};
                if (!child_rect(c, slot + gauge_sets[gs].off, gp, gr)) continue;
                if (gr[0] < bar[0]) bar[0] = gr[0];
                if (gr[1] < bar[1]) bar[1] = gr[1];
                if (gr[2] > bar[2]) bar[2] = gr[2];
                if (gr[3] > bar[3]) bar[3] = gr[3];
                found++;
            }
            if (found >= 2) {
                float hit_bar[4] = {bar[0] - 0.004f, bar[1] - 0.006f, bar[2] + 0.004f, bar[3] + 0.006f};
                if (pt_in_rect(cu, cv, hit_bar)) {
                    *hover = 1; set_hover_hint(bar, 2);
                    if (ev->lmb_click && !click_consumed) {
                        click_consumed = 1;
                        if (focus_pane != 2) rt_call(c, MOD_MAIN_BASE + FN_OPT_ENTER_RIGHT, 1, ow);
                        rt_call(c, MOD_MAIN_BASE + FN_LIST_SELECT, 3, opt_list, (uint64_t)real_opt, (uint64_t)osc);
                        opt_drag_ow = ow;
                        opt_drag_cat = cat_idx;
                        opt_drag_idx = real_opt;
                        opt_drag_u0 = bar[0];
                        opt_drag_u1 = bar[2];
                        opt_drag_min = mn;
                        opt_drag_max = mx;
                        float t = (bar[2] > bar[0]) ? (cu - bar[0]) / (bar[2] - bar[0]) : 0.0f;
                        if (t < 0.0f) t = 0.0f;
                        if (t > 1.0f) t = 1.0f;
                        int want = mn + (int)roundf(t * (float)(mx - mn));
                        if (want != cur_v) {
                            rt_call(c, MOD_MAIN_BASE + FN_OPT_CHANGE, 4, ow, (uint64_t)cat_idx, (uint64_t)real_opt,
                                    (uint64_t)(int64_t)(want - cur_v));
                            rt_call(c, MOD_MAIN_BASE + FN_OPT_ROW_REFRESH, 3, ow, slot, (uint64_t)real_opt);
                        }
                    }
                    return;
                }
            }
        }
        // Clicking anywhere else on a right-pane row focuses the right pane on that row so arrows & controls activate.
        if (focus_pane != 2 && ev->lmb_click && !click_consumed) {
            click_consumed = 1;
            rt_call(c, MOD_MAIN_BASE + FN_OPT_ENTER_RIGHT, 1, ow);
            rt_call(c, MOD_MAIN_BASE + FN_LIST_SELECT, 3, opt_list, (uint64_t)real_opt, (uint64_t)osc);
        }
        return;
    }
}

static void screen_soul_tree(Cpu *c, uint64_t win, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    if (!in_canv) return;
    uint8_t sub = 0;
    if (plat_mem_read(win + 0xf2, &sub, 1) && sub) return;
    uint64_t lay = world_rd64(win + 0x410);
    if (!lay) return;
    uint16_t lmode = 0, cur_col = 0, cur_row = 0;
    plat_mem_read(lay + 0x22, &lmode, 2);
    if (lmode == 1) return;   // 2-button sub-selection mode
    int side = lmode == 0 ? 1 : 0;
    plat_mem_read(win + 0x1f4, &cur_col, 2);
    plat_mem_read(win + 0x1f6, &cur_row, 2);

    // L / R partner-side toggle buttons on Soul Tree layout.
    float rl[4] = {0}, rr[4] = {0};
    if (child_rect(c, lay + 0x38, "mc_BtnLR/mc_BtnL", rl) && pt_in_rect(cu, cv, rl)) {
        *hover = 1; set_hover_hint(rl, 1);
        if (ev->lmb_click && !click_consumed) { click_consumed = 1; input_ui_pulse(1ull << B_L, 2); }
        return;
    }
    if (child_rect(c, lay + 0x38, "mc_BtnLR/mc_BtnR", rr) && pt_in_rect(cu, cv, rr)) {
        *hover = 1; set_hover_hint(rr, 1);
        if (ev->lmb_click && !click_consumed) { click_consumed = 1; input_ui_pulse(1ull << B_R, 2); }
        return;
    }

    // Exact 5x8 node grid at win + 0x1df20; node bboxes at node + 0x150.
    int16_t grid[5][8];
    if (!plat_mem_read(win + 0x1df20, grid, sizeof grid)) return;
    uint64_t base = win + (side ? 0x420ull : 0x4e80ull);
    for (int r = 0; r < 5; r++) {
        for (int col = 0; col < 8; col++) {
            int idx = grid[r][col];
            if (idx < 0 || idx > 33) continue;
            uint64_t node = world_rd64(base + (uint64_t)idx * 0x230ull + 0x220ull);
            uint8_t ok = 0;
            if (!node || !plat_mem_read(node + 0xb2, &ok, 1) || !ok) continue;
            float nr[4] = {0};
            if (!ref_rect(c, node + 0x150, nr) || !pt_in_rect(cu, cv, nr)) continue;
            *hover = 1;
            set_hover_hint(nr, 1);
            if ((ev->moved || ev->lmb_click) && (col != (int)cur_col || r != (int)cur_row)) {
                rt_call(c, MOD_MAIN_BASE + FN_SOUL_MOVE, 4, win, (uint64_t)side,
                        (uint64_t)(int64_t)(col - (int)cur_col), (uint64_t)(int64_t)(r - (int)cur_row));
            }
            if (ev->lmb_click && !click_consumed) {
                click_consumed = 1;
                hold_btn_mask = 1ull << B_A;
                input_ui_hold(hold_btn_mask);
            }
            return;
        }
    }
}

static void handle_hold_pair(Cpu *c, uint64_t btn_w, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    if (!btn_w || !in_canv) return;
    static const struct { uint64_t off; int btn; } btns[2] = {{0x1c8, B_A}, {0x2b8, B_X}};
    for (int i = 0; i < 2; i++) {
        uint64_t b = world_rd64(btn_w + btns[i].off);
        float r[4] = {0};
        if (!b || !ref_rect(c, b + 0x20, r) || !pt_in_rect(cu, cv, r)) continue;
        *hover = 1;
        set_hover_hint(r, 1);
        if (ev->lmb_click && !click_consumed) {
            click_consumed = 1;
            hold_btn_mask = 1ull << btns[i].btn;
            input_ui_hold(hold_btn_mask);
        }
        return;
    }
}

static void screen_craft_gems(Cpu *c, uint64_t win, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    if (gem_wheel_frame + 1 != frame_seq) {
        gem_wheel_steps = 0;
        gem_wheel_next = 0;
    }
    gem_wheel_frame = frame_seq;
    if (ev->wheel && !wheel_consumed) {
        gem_wheel_steps += (int)ev->wheel;
        wheel_consumed = 1;
    }
    // Allow the native shoulder press and release to be sampled before showing the next rank.
    uint64_t now = plat_now_ns();
    if (gem_wheel_steps && now >= gem_wheel_next) {
        int step = gem_wheel_steps > 0 ? 1 : -1;
        input_ui_pulse(1ull << (step > 0 ? B_R : B_L), 1);
        gem_wheel_steps -= step;
        gem_wheel_next = now + 80000000ull;
    }
    handle_hold_pair(c, world_rd64(win + 0x1178), ev, cu, cv, in_canv, hover);
}

static void screen_cook(Cpu *c, uint64_t win, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    handle_hold_pair(c, world_rd64(win + 0xc98), ev, cu, cv, in_canv, hover);
}

static void screen_lvlup(Cpu *c, uint64_t win, const MouseEvents *ev) {
    uint64_t modal = world_rd64(win + 0x1b98);
    int32_t pane = 0;
    if (!modal || !plat_mem_read(win + 0x64, &pane, 4) || pane != 2) return;
    lvlup_modal_open = 1;
    if (fabsf(ev->wheel) >= 0.5f && !wheel_consumed) {
        wheel_consumed = 1;
        rt_call(c, MOD_MAIN_BASE + FN_LVLUP_STEP, 2, modal, (uint64_t)(int64_t)(ev->wheel > 0.0f ? 1 : -1));
    }
}

static void screen_craft_acc(Cpu *c, uint64_t win, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    uint64_t cw = world_rd64(win + 0x2e80);
    if (!cw || !in_canv) return;
    // Hold-to-craft button (detail + 0xa8 = mc_Btn/mc_ActionBtn02, gated by can_craft at detail + 0x80).
    int32_t tab = 0;
    plat_mem_read(cw + 0x38, &tab, 4);
    if (tab >= 0 && tab < 3) {
        uint16_t tid = 0;
        if (plat_mem_read(MOD_MAIN_BASE + 0x14de704ull + (uint64_t)tab * 2ull, &tid, 2) && tid < 3) {
            uint64_t detail = world_rd64(cw + (uint64_t)tid * 0x818ull + 0x1588ull);
            uint8_t can = 0;
            float br[4] = {0};
            if (detail && plat_mem_read(detail + 0x80, &can, 1) && can &&
                ref_rect(c, detail + 0xa8, br) && pt_in_rect(cu, cv, br)) {
                *hover = 1;
                set_hover_hint(br, 1);
                if (ev->lmb_click && !click_consumed) {
                    click_consumed = 1;
                    hold_btn_mask = 1ull << B_A;
                    input_ui_hold(hold_btn_mask);
                }
                return;
            }
        }
    }
    uint64_t tab_w = world_rd64(cw + 0xcf0);
    if (tab_w) {
        static const char *const paths[] = {
            "mc_Category/mc_L", "mc_Category/mc_R", "mc_Category/mc_CategoryTop/mc_Category01",
            "mc_Category/mc_CategoryTop/mc_Category02", "mc_Category/mc_CategoryTop/mc_Category03"
        };
        for (int index = 0; index < 5; index++) {
            float rect[4];
            if (!child_rect(c, tab_w + 0x4d0, paths[index], rect) || !pt_in_rect(cu, cv, rect)) continue;
            *hover = 1;
            set_hover_hint(rect, 1);
            if (ev->lmb_click && !click_consumed) {
                click_consumed = 1;
                int delta = index < 2 ? (index ? 1 : -1) : (index - 2 - tab + 3) % 3;
                if (delta == 2) delta = -1;
                if (delta) rt_call(c, MOD_MAIN_BASE + FN_CRAFT_ACC_TAB, 2, win, (uint64_t)(int64_t)delta);
            }
            return;
        }
    }
}

static void screen_named_grave(Cpu *c, uint64_t win, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    uint64_t widget = world_rd64(win + 0x570);
    int32_t current, last;
    if (!widget || !in_canv || !plat_mem_read(widget + 0xe8, &current, 4) || !plat_mem_read(widget + 0xf0, &last, 4) || current < 0 || current > last || last > 3) return;
    int clicked = ev->lmb_click && !click_consumed;
    if (clicked) click_consumed = 1;
    for (int index = 0; index <= last; index++) {
        char path[40];
        float rect[4];
        snprintf(path, sizeof path, "mc_WinAll/mc_btn%02d", index + 1);
        if (!child_rect(c, widget + 0x70, path, rect) || !pt_in_rect(cu, cv, rect)) continue;
        *hover = 1;
        set_hover_hint(rect, 1);
        if (index != current && (ev->moved || clicked)) {
            while (index != current) {
                int delta = index > current ? 1 : -1;
                rt_call(c, MOD_MAIN_BASE + FN_GRAVE_MOVE, 2, widget, (uint64_t)(delta < 0));
                current += delta;
            }
            play_ui_se(c);
        }
        if (clicked) input_ui_pulse(1ull << B_A, 1);
        return;
    }
}

static void screen_map_region_tabs(Cpu *c, uint64_t tab_w, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    if (!tab_w || !in_canv) return;
    float rl[4] = {0}, rr[4] = {0};
    if (ref_rect(c, tab_w + 0x108, rl) && pt_in_rect(cu, cv, rl)) {
        *hover = 1; set_hover_hint(rl, 1);
        if (ev->lmb_click && !click_consumed) { click_consumed = 1; input_ui_pulse(1ull << B_L, 2); }
        return;
    }
    if (ref_rect(c, tab_w + 0x118, rr) && pt_in_rect(cu, cv, rr)) {
        *hover = 1; set_hover_hint(rr, 1);
        if (ev->lmb_click && !click_consumed) { click_consumed = 1; input_ui_pulse(1ull << B_R, 2); }
        return;
    }
    uint64_t list = tab_w + 0x130;
    uint64_t vt = world_rd64(list);
    if (vt >= MOD_MAIN_BASE && vt < MOD_MAIN_BASE + 0x236c000ull) handle_menu_list(c, list, 1, 0);
}

static void screen_dispatch(Cpu *c, uint64_t self, const MouseEvents *ev, float cu, float cv, int in_canv, int *hover) {
    uint64_t mwm = menu_window_mgr(self);
    if (!mwm) return;
    uint64_t wins[48];
    int n = mwm_collect_all(mwm, wins, 48);
    uint64_t header = 0;
    for (int i = 0; i < n; i++) {
        if (world_rd64(wins[i]) == MOD_MAIN_BASE + VT_CHARA_HEADER) {
            header = wins[i];
            break;
        }
    }

    // Only the topmost supported window handles the pointer.
    for (int i = 0; i < n; i++) {
        uint64_t win = wins[i];
        switch (world_rd64(win) - MOD_MAIN_BASE) {
        case VT_WIN_ITEMS: {
            items_window = win;
            uint64_t categories = world_rd64(win + 0x18a8);
            if (categories) handle_menu_list(c, categories, 1, 0);
            break;
        }
        case VT_WIN_ARTS: screen_arts(c, win, ev, cu, cv, in_canv, hover); break;
        case VT_WIN_GEMS: screen_gems(c, win, ev, cu, cv, in_canv, hover); break;
        case VT_WIN_SKILLS: screen_skills(c, win, ev, cu, cv, in_canv, hover); break;
        case VT_WIN_QUESTS: screen_quests(c, win, ev, cu, cv, in_canv, hover); break;
        case VT_WIN_PARTY_SKILLS: screen_party_skills(c, win, ev, cu, cv, in_canv, hover); break;
        case VT_WIN_CHANGE_TIME: screen_change_time(c, win, ev, cu, cv, in_canv, hover); break;
        case VT_WIN_TUTORIAL: screen_tips_and_tutorial(c, win, 1, ev, cu, cv, in_canv, hover); break;
        case VT_WIN_TIPS: screen_tips_and_tutorial(c, win, 0, ev, cu, cv, in_canv, hover); break;
        case VT_WIN_HERO_ROSTER: screen_hero_roster(c, win, ev, cu, cv, in_canv, hover); break;
        case VT_WIN_CTRL_GUIDE: screen_control_guide(c, win, ev, cu, cv, in_canv, hover); break;
        case VT_WIN_OPTIONS: screen_options(c, win, ev, cu, cv, in_canv, hover); break;
        case VT_WIN_SOUL_TREE: screen_soul_tree(c, win, ev, cu, cv, in_canv, hover); break;
        case VT_WIN_CRAFT_GEMS: screen_craft_gems(c, win, ev, cu, cv, in_canv, hover); break;
        case VT_WIN_COOK: screen_cook(c, win, ev, cu, cv, in_canv, hover); break;
        case VT_WIN_LVLUP: screen_lvlup(c, win, ev); break;
        case VT_WIN_CRAFT_ACC: screen_craft_acc(c, win, ev, cu, cv, in_canv, hover); break;
        case VT_WIN_NAMED_GRAVE: screen_named_grave(c, win, ev, cu, cv, in_canv, hover); break;
        case VT_WIN_MAP_REG_1: screen_map_region_tabs(c, world_rd64(win + 0x2b68), ev, cu, cv, in_canv, hover); break;
        case VT_WIN_MAP_REG_2: screen_map_region_tabs(c, world_rd64(win + 0x1408), ev, cu, cv, in_canv, hover); break;
        default: continue;
        }
        break;
    }
    if (header && !lvlup_modal_open && !top_modal_active) screen_chara_header(c, header, ev, cu, cv, in_canv, hover);
}

// ---- Battle Arts diamond & Chain Attack HUD clicks

static MenuPrompt art_slots[MENU_PROMPTS_MAX];
static int art_count;
static uint64_t art_frame;
static uint64_t chain_prompt_frame, order_frame, order_hud;
static float order_card[3][4];

int ui_mouse_chain_order_cursor(void) {
    int index;
    uint64_t widget = order_hud && order_frame + 1 >= frame_seq ? world_rd64(order_hud + 0x1870) : 0;
    return widget && plat_mem_read(widget + 0x160, &index, sizeof index) && index >= 0 && index < 3 ? index : -1;
}

int ui_mouse_chain_order(Cpu *c, int index, int confirm) {
    if (!order_hud || order_frame + 1 < frame_seq || index < 0 || !mp_in_chain() || world_event()) return 0;
    uint64_t widget = world_rd64(order_hud + 0x1870);
    int count, mode, cursor;
    if (!widget || !plat_mem_read(widget + 0x58, &count, 4) || count > 3 || index >= count ||
        !plat_mem_read(widget + 0x15c, &mode, 4) || mode || !plat_mem_read(widget + 0x160, &cursor, 4) || cursor < 0 || cursor >= count) return 0;
    Cpu call = *c;
    if (cursor != index) {
        uint32_t event[4] = {0x19, (index - cursor + count) % count == 1 ? 5u : 6u, 4, 0};
        uint8_t *scratch = (uint8_t *)rt_patch_page() + UI_SCR_TMP;
        memcpy(scratch, event, sizeof event);
        rt_call(&call, MOD_MAIN_BASE + 0x8844d8, 2, order_hud, (uint64_t)(uintptr_t)scratch);
        if (!plat_mem_read(widget + 0x160, &cursor, 4) || cursor != index) return 0;
    }
    return !confirm || (rt_call(&call, MOD_MAIN_BASE + 0x886f30, 1, order_hud) & 1);
}

void ui_mouse_chain_seen(Cpu *c) {
    if (!mp_in_battle_now(0) || world_event()) return;
    Cpu call = *c;
    MenuPrompt prompts[3] = {0};
    int count = 0, context = ui_mouse_menu_open();
    order_hud = 0;
    uint64_t chain = mp_in_chain() ? world_rd64(world_rd64(MOD_MAIN_BASE + CHAIN)) : 0;
    uint8_t phase = 0;
    if (chain && plat_mem_read(chain + CHAIN_PHASE, &phase, 1) && (phase == CHAIN_ORDER || phase == CHAIN_ORDER_OURO)) {
        uint64_t widget = world_rd64(c->x[20] + 0x1870);
        uint64_t group = widget ? world_rd64(widget + 0x5e0) : 0;
        int cards = 0;
        if (group && plat_mem_read(widget + 0x58, &cards, 4) && cards > 0 && cards <= 3) {
            order_hud = c->x[20];
            order_frame = frame_seq;
            memset(order_card, 0, sizeof order_card);
            for (int index = 0; index < cards; index++) {
                char path[48];
                snprintf(path, sizeof path, "mc_Order%02d/mc_OrderAnim/rect_StrmOrder", cards == 1 ? 2 : index + 1);
                child_rect(&call, group + 8, path, order_card[index]);
            }
        }
    }
    if (context == MMO_CHAIN_ARTS) {
        // main+0x6ac2c0 constructs one row per native art. Each row keeps its button animation reference at +0x38.
        static const int buttons[] = {B_X, B_Y, B_B};
        uint64_t palette = world_rd64(c->x[20] + 0x1e88);
        for (int index = 0; palette && index < 3; index++) {
            uint64_t row = world_rd64(palette + 0x168 + index * 0xd8);
            if (row && child_rect(&call, row + 0x38, "rect_IconArts", prompts[count].uv)) {
                prompts[count++].buttons = 1u << buttons[index];
            }
        }
    }
    else if (!context && !mp_in_chain()) {
        uint64_t widget = world_rd64(c->x[20] + 0x7b8);
        uint64_t gauge = widget ? world_rd64(widget + 0x320) : 0;
        if (gauge && child_rect(&call, gauge + 0x70, "mc_GaugeAnim/mc_TxtGauge/rect_IconBtnY", prompts[0].uv)) {
            prompts[count++].buttons = 1u << B_PLUS;
        }
    }
    chain_prompt_frame = count ? frame_seq : 0;
    menu_ui_prompts(MENU_PROMPT_CHAIN, prompts, count, -1, context, 1);
}

// The palette tilts in depth. The sprite bounds precede the model and perspective camera used by main+0x1023264 and main+0x1039550.
static void project_art_bounds(float bounds[4], uint64_t sprite, unsigned bank, const float camera[16], float rim) {
    float x = (bounds[0] + bounds[2]) * 0.5f, y = (bounds[1] + bounds[3]) * 0.5f;
    float rx = (bounds[2] - bounds[0]) * 0.5f * rim, ry = (bounds[3] - bounds[1]) * 0.5f * rim;
    uint32_t flags = 0;
    if (sprite && bank < 2 && camera[14] && plat_mem_read(sprite + 0xd4, &flags, sizeof flags) && (flags & (1u << 26))) {
        uint64_t resource = world_rd64(sprite + 0x340);
        uint64_t buffers = world_rd64(world_rd64(resource + 0x28));
        float model[12];
        if (plat_mem_read(world_rd64(buffers + bank * 8), model, sizeof model) && fabsf(model[0]) > 0.00001f) {
            float z = model[11] + (x - model[3]) * model[8] / model[0];
            float w = camera[14] * z + camera[15];
            if (w > 0.0001f) {
                float sx = 0.5f / (w * res_ui_fit()), sy = -0.5f / w;
                x = 0.5f + sx * (camera[0] * x + camera[3]);
                y = 0.5f + sy * (camera[5] * y * (9.0f / 16.0f) + camera[7]);
                rx *= fabsf(sx * camera[0]);
                ry *= fabsf(sy * camera[5] * (9.0f / 16.0f));
            }
        }
    }
    bounds[0] = x - rx;
    bounds[1] = y - ry;
    bounds[2] = x + rx;
    bounds[3] = y + ry;
}

void ui_mouse_arts_seen(Cpu *c) {
    if (menu_is_open() || ui_mouse_menu_open() || !mp_in_battle_now(0) || mp_in_chain() || world_event()) return;
    // The base and FR palette widgets keep their root layout reference at +0x30.
    // main+0x69aa7c and +0x73e470 set each actual art sprite's visibility independently.
    static const int buttons[] = {B_X, B_Y, B_B, B_A, B_UP, B_RIGHT, B_DOWN, B_LEFT};
    uint64_t widget = c->x[0], context = c->x[1];
    uint64_t manager = world_rd64(world_rd64(world_rd64(MOD_MAIN_BASE + 0x1b65fc0)) + 0x48);
    unsigned bank = 2;
    float camera[16] = {0};
    if (plat_mem_read(world_rd64(MOD_MAIN_BASE + 0x1b664b8), &bank, sizeof bank) && bank < 2)
        plat_mem_read(world_rd64(manager + 0x388 + bank * 8), camera, sizeof camera);
    int fusion = input_fusion_modifier();
    art_count = 0;
    for (int index = 0; index < MENU_PROMPTS_MAX; index++) {
        char path[80], side = index < 4 ? 'R' : 'L';
        int slot = index % 4 + 1;
        if (index == 7) snprintf(path, sizeof path, "mc_GroupPallet/mc_Btn/mc_BtnL04");
        else snprintf(path, sizeof path, "mc_GroupPallet/mc_Btn/mc_Btn%c%02d/mc_Btn%c%02dAnim/rect_IconArts", side, slot, side, slot);
        uint64_t part = find_child_part(c, widget + 0x30, path);
        MenuPrompt *prompt = &art_slots[art_count];
        uint64_t sprite = 0;
        if (!part_canvas_uv_rect_sprite(part, prompt->uv, &sprite)) continue;
        // The class, talent and master rims surround the inner sprite. Interlink's visible subtree already includes its rim.
        float rim = index < 3 ? 1.85f : index == 3 ? 1.65f : index < 7 ? 2.2f : 1.0f;
        project_art_bounds(prompt->uv, sprite, bank, camera, rim);
        prompt->buttons = 1u << buttons[index];
        if (fusion && slot != 4) prompt->buttons |= 1u << B_ZR;
        art_count++;
    }
    art_frame = frame_seq;
    menu_ui_prompts(MENU_PROMPT_ARTS, art_slots, art_count, -1, 0, 1);
    c->x[0] = widget;
    c->x[1] = context;
}

static uint16_t hit_art(float u, float v) {
    for (int index = 0; index < art_count; index++) {
        const float *r = art_slots[index].uv;
        float dx = (2 * u - r[0] - r[2]) / (r[2] - r[0]);
        float dy = (2 * v - r[1] - r[3]) / (r[3] - r[1]);
        uint16_t buttons = art_slots[index].buttons;
        int master = buttons & ((1u << B_UP) | (1u << B_RIGHT) | (1u << B_DOWN));
        if (master ? fabsf(dx) + fabsf(dy) <= 1 : dx * dx + dy * dy <= 1) return buttons;
    }
    return 0;
}

static void step_chain_click(uint8_t phase, uint8_t cur, int count) {
    if (chain_want_idx < 0 || chain_want_idx >= count || cur >= count || chain_want_phase != phase) { chain_want_idx = -1; return; }
    uint64_t now = plat_now_ns();
    if (now < chain_step_next) return;
    if (cur == chain_want_idx) {
        chain_want_idx = -1;
        return;
    }
    if (!chain_steps_left) { chain_want_idx = -1; return; }
    chain_steps_left--;
    int fwd = (chain_want_idx - (int)cur + count) % count;
    int bwd = ((int)cur - chain_want_idx + count) % count;
    input_ui_pulse(1ull << (fwd <= bwd ? B_RIGHT : B_LEFT), 1);
    chain_step_next = now + 80000000ull;
}

void ui_mouse_tick(Cpu *c, uint64_t g, int loaded, int paused) {
    int in_chain = loaded && !paused && mp_in_chain();
    if (chain_prompt_frame && chain_prompt_frame != frame_seq) {
        chain_prompt_frame = 0;
        menu_ui_prompts(MENU_PROMPT_CHAIN, NULL, 0, -1, 0, 1);
    }
    if (guide_seen_frame != frame_seq) menu_ui_prompts(MENU_PROMPT_GUIDE, NULL, 0, B_Y, 0, 0);
    if (art_count && (art_frame != frame_seq || !loaded || paused || in_chain || !mp_in_battle_now(g) || world_event())) {
        art_count = 0;
        menu_ui_prompts(MENU_PROMPT_ARTS, NULL, 0, -1, 0, 1);
    }
    frame_seq++;
    tick_world = g ? g + 0x208 : 0;
    // Reset per-frame consumption flags at the START of the frame (before screen_dispatch & MenuListBase::update).
    click_consumed = 0;
    wheel_consumed = 0;
    items_window = 0;
    lvlup_modal_open = 0;

    MouseEvents ev;
    plat_mutex_lock(&ev_lock);
    ev = mev;
    mev.moved = 0;
    mev.lmb_click = 0;
    mev.lmb_release = 0;
    mev.release_was_drag = 0;
    mev.rmb_click = 0;
    mev.mmb_click = 0;
    mev.drag_dx = mev.drag_dy = 0.0f;
    ev.wheel = truncf(ev.wheel);
    mev.wheel -= ev.wheel;
    plat_mutex_unlock(&ev_lock);
    frame_ev = ev;

    input_mmo_ui_actions(&frame_page_dir, &frame_accept2, &frame_menu_lr);

    if (hold_btn_mask && (!ev.lmb_down || menu_is_open() || input_last_was_pad())) {
        hold_btn_mask = 0;
        input_ui_hold(0);
    }
    if (!ev.lmb_down) { clock_dragging = 0; sb_drag_list = 0; opt_drag_ow = 0; opt_drag_idx = -1; }

    int list_active = list_seen_frame + 2 >= frame_seq;
    int list_hovered = list_hover_frame + 2 >= frame_seq;
    int map_active = map_seen_frame + 2 >= frame_seq;
    int guide_hovered = guide_hover_frame + 2 >= frame_seq;
    int stack_modal = 0, top_modal = 0, listener_ok = 1;
    menu_stack_probe(g, &stack_modal, &top_modal, &listener_ok);
    has_input_listener = listener_ok;
    top_modal_active = top_modal;

    uint64_t chain = in_chain ? world_rd64(world_rd64(MOD_MAIN_BASE + CHAIN)) : 0;
    uint8_t phase = 0;
    if (chain) plat_mem_read(chain + CHAIN_PHASE, &phase, 1);
    int is_order = !top_modal && (phase == CHAIN_ORDER || phase == CHAIN_ORDER_OURO);
    int is_who = !top_modal && phase == CHAIN_WHO;
    int chain_menu = is_order || is_who;
    int hover_hud = 0;

    if (!menu_is_open() && !input_last_was_pad()) {
        float mx = ev.lmb_click ? ev.click_x : ev.x;
        float my = ev.lmb_click ? ev.click_y : ev.y;
        float u = 0, v = 0, cu = 0, cv = 0;
        int in_pic = client_to_uv(mx, my, &u, &v);
        int in_canv = client_to_canvas_uv(mx, my, &cu, &cv);

        if (listener_ok && (stack_modal || paused || !loaded))
            screen_dispatch(c, g, &ev, cu, cv, in_canv, &hover_hud);

        if (loaded && !paused) {
            if (chain_menu) {
                uint8_t cur = 0, cnt = 0;
                if (is_order) {
                    if (order_hud && order_frame + 1 >= frame_seq && in_canv) {
                        int target = -1;
                        float nearest = 2.0f;
                        for (int index = 0; index < 3; index++) {
                            const float *rect = order_card[index];
                            if (rect[2] <= rect[0] || !pt_in_rect(cu, cv, rect)) continue;
                            float distance = fabsf(2 * cu - rect[0] - rect[2]) / (rect[2] - rect[0]);
                            if (distance < nearest) {
                                nearest = distance;
                                target = index;
                            }
                        }
                        if (target >= 0) {
                            int turn;
                            hover_hud = 1;
                            int click = ev.lmb_click && !click_consumed;
                            if ((click || ev.moved) && (!mp_game_chain_hud(NULL, &turn, NULL) || turn > 0)) {
                                ui_mouse_chain_order(c, target, click);
                            }
                            if (click) {
                                click_consumed = 1;
                            }
                        }
                    }
                } else if (is_who) {
                    plat_mem_read(chain + CHAIN_CURSOR, &cur, 1);
                    plat_mem_read(chain + CHAIN_FIGHTER_N, &cnt, 1);
                    if (cnt > MP_CHARS) cnt = MP_CHARS;
                    step_chain_click(phase, cur, cnt);
                    float fit = res_ui_fit();
                    float cu0 = 0.5f + (0.036f - 0.5f) * fit, cw = 0.062f * fit;
                    if (in_pic && cnt > 0 && v >= 0.77f && v <= 0.94f && u >= cu0 && u <= cu0 + cnt * cw) {
                        hover_hud = 1;
                        if (ev.lmb_click && !click_consumed) {
                            int idx = clamp_i((int)((u - cu0) / cw), 0, cnt - 1);
                            uint8_t fl = 1;
                            plat_mem_read(chain + CHAIN_FLAGS + (uint64_t)idx * CHAIN_FIGHTER, &fl, 1);
                            if ((fl & CHAIN_USED_BIT) == 0) {
                                chain_want_phase = phase; chain_want_idx = idx; chain_steps_left = cnt; chain_step_next = 0;
                            }
                            click_consumed = 1;
                        }
                    }
                }
            } else {
                chain_want_idx = -1;
                if (!in_chain && !list_active && !map_active && !stack_modal && in_canv) {
                    uint16_t buttons = hit_art(cu, cv);
                    if (buttons) {
                        hover_hud = 1;
                        if (ev.lmb_click && !click_consumed) {
                            input_ui_pulse(buttons, 3);
                            click_consumed = 1;
                        }
                    }
                }
            }
        } else {
            chain_want_idx = -1;
        }

        // Global UI Back (RMB), Menu Accept (2) (MMB / G), and single-button/dialogue confirm (LMB).
        int in_ev = loaded && world_event() != 0;
        int any_ui = !loaded || paused || stack_modal || list_active || map_active || in_ev;
        if (any_ui && (!in_chain || top_modal) && listener_ok) {
            if (ev.rmb_click && !click_consumed && sort_open_frame + 2 < frame_seq) {
                click_consumed = 1;
                input_ui_pulse(1ull << B_B, 3);
            }
            if ((ev.mmb_click || frame_accept2) && !click_consumed) {
                click_consumed = 1;
                input_ui_pulse(1ull << guide_sec_btn, 3);
            }
            if ((top_modal || in_ev || !loaded) && !list_active && !map_active && !lvlup_modal_open && ev.lmb_click && !click_consumed) {
                click_consumed = 1;
                input_ui_pulse(1ull << B_A, 3);
            }
        }
    } else {
        chain_want_idx = -1;
    }

    if (hover_hint_frame + 1 < frame_seq || menu_is_open() || input_last_was_pad())
        menu_ui_hover_set(0, NULL, 0);

    int menu_open = !loaded || paused || stack_modal || list_active || map_active || in_chain || (loaded && world_event() != 0);
    __atomic_store_n(&menu_open_atomic, is_who ? MMO_CHAIN_ARTS : menu_open, __ATOMIC_RELEASE);
    __atomic_store_n(&map_open_atomic, map_active, __ATOMIC_RELEASE);
    __atomic_store_n(&hover_hit_atomic, list_hovered || map_active || guide_hovered || hover_hud, __ATOMIC_RELEASE);
}
