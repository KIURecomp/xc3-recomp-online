// MMO-style keyboard and mouse (kbm_style = mmo; docs/controls.md, "MMO controls").
// Fully rebindable via XC3_MMO_BIND_<ACTION> / mmo_bind_<action> lines and the Controls tab. No Win32 or SDL here.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "input_map.h"

enum {
    MMO_MOVE_UP = 0, MMO_MOVE_DOWN, MMO_MOVE_LEFT, MMO_MOVE_RIGHT, MMO_AUTORUN, MMO_JUMP,
    MMO_ART_1, MMO_ART_2, MMO_ART_3, MMO_ART_4, MMO_ART_5, MMO_ART_6,
    MMO_INTERLINK, MMO_TALENT, MMO_TARGET_NEXT, MMO_DASH, MMO_CHAIN_ATTACK,
    MMO_INTERACT, MMO_ATTENTION, MMO_MAP_OVERLAY, MMO_PAUSE, MMO_TOP_MENU,
    MMO_MENU_ACCEPT1, MMO_MENU_ACCEPT2, MMO_MENU_BACK, MMO_MENU_PIN,
    MMO_MENU_PREV_TAB, MMO_MENU_NEXT_TAB, MMO_PAGE_UP, MMO_PAGE_DOWN,
    MMO_SC_QUESTS, MMO_SC_AREA_MAP, MMO_SC_NAV_ROUTE, MMO_SC_CHARACTERS,
    MMO_SC_DRILLS, MMO_SC_TIPS, MMO_SC_OPTIONS, MMO_SC_ITEMS, MMO_SC_SAVE,
    MMO_ACTION_COUNT
};

typedef struct {
    uint8_t prev_sc[9];
    uint8_t prev_alt_num[7];
    uint8_t prev_pg_up, prev_pg_dn, prev_acc2;
    uint8_t prev_menu_lr[2];
    uint8_t autorun, prev_autorun, prev_move;
    float camera_heading, run_heading;
} MmoState;

typedef struct MmoMap { Binding keys[INPUT_BINDING_MAX]; int nkeys; } MmoMap;

typedef struct {
    int shortcut_row;     // MNU_ShortCut row_id (1..18) pressed on field this poll, 0 none
    int party_slot;       // ALT+1..7 target 0-based index, -1 none
    int page_dir;         // +1 PageUp, -1 PageDown, 0 none
    int menu_accept2;     // 1 on menu Accept (2) press
    int menu_lr;          // -1 Prev Tab / Left, +1 Next Tab / Right (Control Guide / custom screens)
} MmoEvents;

extern MmoMap input_mmo_map;
void input_mmo_configure(void);   // defaults, then XC3_MMO_BIND_<NAME> overrides
const char *input_mmo_action_name(int action);
const char *input_mmo_action_label(int action);
int input_mmo_keys_of(const MmoMap *m, int action, uint8_t *out, int max);
int input_mmo_prompt(const MmoMap *map, uint16_t buttons, int menu, int battle, int secondary, uint8_t keys[2]);
int input_mmo_set_key(MmoMap *m, int action, int slot, int key);
void input_mmo_line(const MmoMap *m, int action, char *out, size_t n);

enum { MMO_FIELD, MMO_MENU, MMO_CHAIN_ARTS };

// One poll. menu_open is the current MMO context; map_open: 1 when World/Area Map or Affinity Chart is open;
// in_battle: 1 while actively in combat. Returns Switch buttons (0..15) and sets sticks + edge-triggered MmoEvents.
uint64_t input_mmo(MmoState *st, const uint8_t down[KEY_COUNT], const int32_t mouse[2],
                   int menu_open, int map_open, int in_battle,
                   int32_t sl[2], int32_t sr[2], MmoEvents *ev_out);

static inline int input_mmo_look(const uint8_t down[KEY_COUNT]) { return down[KEY_MOUSE_L] || down[KEY_MOUSE_R]; }
