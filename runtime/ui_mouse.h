// Native XC3 UI mouse bridge (runtime/ui_mouse.c): lets KB&M players hover, click, and scroll XC3's native menus,
// dialogs, tabs, battle arts palette, and chain attack cards without locking the cursor or disturbing gamepad play.
#pragma once
#include <stdint.h>

#include "cpu.h"

// ---- Window thread (input_win.c / input_sdl.c)
void ui_mouse_move(float x, float y, int left_down);
void ui_mouse_button(int button, int down, float x, float y);   // 0 left, 1 right, 2 middle
void ui_mouse_wheel(float dy, float x, float y);
void ui_mouse_cancel(void);                                     // clear held drag state on focus loss / Esc
int ui_mouse_wants_click(float x, float y);                     // 1: hovering native UI or menu open (don't drag camera)
int ui_mouse_menu_open(void);                                   // MMO_FIELD, MMO_MENU or MMO_CHAIN_ARTS
int ui_mouse_map_open(void);                                    // 1: World/Area Map or Affinity Chart is active

// ---- Guest main thread (world.c, mp_combat.c)
void ui_mouse_list_seen(Cpu *c, uint64_t list);                 // called from MenuListBase::update hook (main+0x72b760)
void ui_mouse_map_update(Cpu *c, uint64_t ctrl, uint64_t cam, uint32_t *moved_flag);   // MapCameraController::update (main+0x60e7f4)
void ui_mouse_sort_seen(Cpu *c, uint64_t sort_ctrl);            // MenuCommonSortController::update (main+0x714a98)
void ui_mouse_guide_seen(Cpu *c, uint64_t guide);               // MenuKeyGuide::update (main+0x7efca4)
void ui_mouse_arts_seen(Cpu *c);
void ui_mouse_chain_seen(Cpu *c);
int ui_mouse_chain_order(Cpu *c, int index, int confirm);
int ui_mouse_chain_order_cursor(void);
void ui_mouse_tick(Cpu *c, uint64_t g, int loaded, int paused); // called once per frame from world_tick
