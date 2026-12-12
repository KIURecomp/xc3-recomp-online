// The in-game menu (ui/menu.cpp, Dear ImGui) and its seams to the platform side: the window and its input (ui/menu_win.cpp
// on Windows, ui/menu_sdl.cpp with SDL), the gamepad (input_pad_read, input.h) and the present path
// (gfx_present.c). The menu core calls no window system: events come in through menu_event_*, the drawing happens in the
// present path's command buffer.
//
// F1 on the keyboard, Esc too under the classic key style, and Minus and Plus held together (consumed in poll_merged,
// input_menu_gate in input.h) open it; F1, Esc, B or "Continue" close it. While it is open the game gets no input
// (input_menu, input.h) and keeps running; the cursor is released from the mouse camera. Tabs Screen, Game, Sound,
// Controls, Menu, Online and Advanced (L / R or Q / E switch them) hold option rows (ui/option_rows.h) over the cfg
// settings; the bottom row has "Continue" and "Quit game".
// Test hooks (ui/menu.cpp): XC3_MENU_TEST=<frame>[:<frames per page>] opens the menu at that presented frame and saves
// one swapchain shot per tab into XC3_MENU_TEST_DIR; XC3_MENU_TEST_SET=<frame>:<key>=<value>[,...][;...] sets settings
// at given frames without input (SAVE=1 writes xc3.ini).
//
// Threads: the event functions are called by the window thread, menu_toggle by whichever thread polls the pad, the
// overlay functions by the present path under its lock. ImGui itself runs on the present path only.
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- state, any thread
int menu_is_open(void);
int menu_overlay_interactive(void);       // 1 when a clickable HUD overlay (combat enemy list) is shown while menu closed
int menu_overlay_hit(float x, float y);   // 1 when client pixel (x, y) lies inside an interactive HUD overlay
// 1 when a mouse button or wheel event at client pixel (x, y) is the menu's: the menu is open, or an interactive HUD
// overlay is shown and, with inside set (a press, the wheel), the point lies inside it. A release counts anywhere.
int menu_wants_mouse(float x, float y, int inside);
enum { MENU_HOVER_ELLIPSE = 4, MENU_HOVER_HEXAGON = 8 };
void menu_ui_hover_set(int active, const float canvas_uv[4], int kind);   // native UI hover highlight rect (16:9 canvas UV)
enum { MENU_PROMPTS_MAX = 8 };
enum { MENU_PROMPT_GUIDE, MENU_PROMPT_ARTS, MENU_PROMPT_CHAIN, MENU_PROMPT_COUNT };
typedef struct { float uv[4]; uint16_t buttons; uint8_t hold; } MenuPrompt;
void menu_ui_prompts(int surface, const MenuPrompt *prompts, int count, int secondary, int menu, int battle);
void menu_toggle(void);                   // F1 / Esc on the keyboard, Minus+Plus on the pad
void menu_perf_cycle(void);               // F10: the performance overlay off, fps, full

// ---- events from the window adapter, used only while the menu is open, the mouse ones also while an interactive HUD
// overlay is shown. key: an ImGuiKey; coordinates in pixels of the window's client area, which is the swapchain image.
void menu_event_key(int key, int down);
void menu_event_char(unsigned int codepoint);
void menu_event_mouse_pos(float x, float y);
void menu_event_mouse_button(int button, int down);   // 0 left, 1 right, 2 middle
void menu_event_wheel(float dx, float dy);
void menu_event_focus(int focused);

// ---- the overlay, drawn into the swapchain image after the game image (gfx_present.c, present lock held)
typedef struct {
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice device;
    uint32_t queue_family;
    VkQueue queue;                        // submissions take vk_queue_lock
    VkFormat format;                      // of the swapchain image, a colour attachment
    uint32_t width, height;
    int image_w, image_h;                 // the game image this present shows (its crop)
    int scaler;                           // how the last present scaled it to the window: 0 not, 1 bilinear blit, 2 FSR 1
    int pic_x, pic_y, pic_w, pic_h;       // where the game image sits in the swapchain image
} MenuTarget;
// Lays out this frame's overlay; 1 when there is something to draw. frame: the presented frame (0 unknown). *shot: a
// path when the test hook wants this frame's swapchain image saved, else NULL. The first open starts ImGui's Vulkan
// back end and uploads the font. With the menu closed it costs two loads and a compare.
int menu_overlay_frame(uint64_t frame, const MenuTarget *t, const char **shot);
// Records the frame menu_overlay_frame laid out into cb, which is inside dynamic rendering on the image.
void menu_overlay_draw(VkCommandBuffer cb);
void menu_vk_release(void);               // before the device goes away (gfx_window_release_vk)

// ---- what the menu asks of the platform side (gfx_window_win.c, gfx_window_sdl.c)
void gfx_window_apply_settings(void);     // XC3_FULLSCREEN or XC3_WINDOW_SIZE changed: the window follows
void gfx_window_request_close(void);      // as the window's close button: the process ends
int gfx_window_monitor_size(int *w, int *h);   // pixels of the monitor the window is on; 0 when unknown
double gfx_window_refresh_hz(void);            // its refresh rate (XC3_FPS_LIMIT=display); 0 when unknown
// The present mode the swapchain got, as a XC3_VK_PRESENT value ("fifo" when mailbox is missing); "" before the first
// swapchain. Any thread.
const char *gfx_window_present_mode(void);

#ifdef __cplusplus
}
#endif
