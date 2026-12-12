// SDL3 adapter of the in-game menu: the window's events to menu events (menu.h), as ui/menu_win.cpp does for Win32.
// Window thread (gfx_window_sdl.c's event loop, after input_sdl_event).
//
// F1 opens and closes the menu, Esc opens it under the classic key style (with the menu open, Esc goes to the menu,
// which closes). There Esc also ends a camera drag (input_sdl.c sees the event first). While the menu is open, its
// keys, the mouse and focus changes go to it; the game reads the keyboard through input_sdl.c and gets nothing while
// the menu is open (input_menu). With the menu closed, the mouse goes to an interactive HUD overlay
// (menu_wants_mouse, menu.h). Mouse positions come in window units and go to the menu in pixels.
#include <SDL3/SDL.h>

#include "imgui.h"
#include "imgui_internal.h"   // ImTextCharFromUtf8

extern "C" {
#include "input.h"
#include "input_sdl.h"
#include "ui/menu.h"
}

static ImGuiKey key_of(SDL_Scancode sc) {
    switch (sc) {
    case SDL_SCANCODE_UP: return ImGuiKey_UpArrow;
    case SDL_SCANCODE_DOWN: return ImGuiKey_DownArrow;
    case SDL_SCANCODE_LEFT: return ImGuiKey_LeftArrow;
    case SDL_SCANCODE_RIGHT: return ImGuiKey_RightArrow;
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: return ImGuiKey_Enter;
    case SDL_SCANCODE_SPACE: return ImGuiKey_Space;
    case SDL_SCANCODE_ESCAPE: return ImGuiKey_Escape;
    case SDL_SCANCODE_TAB: return ImGuiKey_Tab;
    case SDL_SCANCODE_BACKSPACE: return ImGuiKey_Backspace;
    case SDL_SCANCODE_DELETE: return ImGuiKey_Delete;   // clears a cell of the remapping rows
    case SDL_SCANCODE_HOME: return ImGuiKey_Home;
    case SDL_SCANCODE_END: return ImGuiKey_End;
    case SDL_SCANCODE_PAGEUP: return ImGuiKey_PageUp;
    case SDL_SCANCODE_PAGEDOWN: return ImGuiKey_PageDown;
    case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: return ImGuiKey_LeftShift;
    case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL: return ImGuiKey_LeftCtrl;
    case SDL_SCANCODE_A: return ImGuiKey_A;
    case SDL_SCANCODE_C: return ImGuiKey_C;
    case SDL_SCANCODE_V: return ImGuiKey_V;
    case SDL_SCANCODE_X: return ImGuiKey_X;
    case SDL_SCANCODE_Q: return ImGuiKey_Q;   // previous tab
    case SDL_SCANCODE_E: return ImGuiKey_E;   // next tab
    default: return ImGuiKey_None;
    }
}

static void sync_text_input(void) {
    static int active;
    int want = menu_is_open();
    if (want == active) return;
    SDL_Window *w = gfx_window_sdl();
    if (!w) return;
    if (want) SDL_StartTextInput(w);
    else SDL_StopTextInput(w);
    active = want;
}

extern "C" void menu_sdl_event(const SDL_Event *e) {
    float d = (float)gfx_window_sdl_density();
    sync_text_input();
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        // Esc opens the menu under the classic key style only: under the MMO style it is Pause and F1 opens the menu.
        // With the menu open, Esc is not a toggle here: it goes to the menu, which closes itself.
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F1 ||
                               (e->key.scancode == SDL_SCANCODE_ESCAPE && !menu_is_open() && !input_mmo_active()))) {
            menu_toggle();
            sync_text_input();
            return;
        }
        if (e->key.scancode == SDL_SCANCODE_F10) {
            if (!e->key.repeat) menu_perf_cycle();
            return;
        }
        [[fallthrough]];
    case SDL_EVENT_KEY_UP:
        if (!menu_is_open()) return;
        if (e->key.scancode == SDL_SCANCODE_LCTRL || e->key.scancode == SDL_SCANCODE_RCTRL)
            menu_event_key(ImGuiMod_Ctrl, e->type == SDL_EVENT_KEY_DOWN);
        if (e->key.scancode == SDL_SCANCODE_LSHIFT || e->key.scancode == SDL_SCANCODE_RSHIFT)
            menu_event_key(ImGuiMod_Shift, e->type == SDL_EVENT_KEY_DOWN);
        if (ImGuiKey k = key_of(e->key.scancode)) menu_event_key(k, e->type == SDL_EVENT_KEY_DOWN);
        return;
    case SDL_EVENT_TEXT_INPUT:
        if (!menu_is_open() || !e->text.text) return;
        for (const char *p = e->text.text, *end = p + strlen(p); p < end;) {
            unsigned int cp;
            p += ImTextCharFromUtf8(&cp, p, end);
            if (cp >= 32 && cp != 127 && cp <= 0xffff) menu_event_char(cp);   // as WM_CHAR in menu_win.cpp
        }
        return;
    case SDL_EVENT_MOUSE_MOTION:
        if (menu_is_open() || menu_overlay_interactive()) menu_event_mouse_pos(e->motion.x * d, e->motion.y * d);
        return;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        float mx = e->button.x * d, my = e->button.y * d;
        int down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        int b = e->button.button == SDL_BUTTON_LEFT ? 0 : e->button.button == SDL_BUTTON_RIGHT ? 1
              : e->button.button == SDL_BUTTON_MIDDLE ? 2 : -1;
        if (b < 0 || !menu_wants_mouse(mx, my, down)) return;
        menu_event_mouse_pos(mx, my);
        menu_event_mouse_button(b, down);
        return;
    }
    case SDL_EVENT_MOUSE_WHEEL:
        if (menu_wants_mouse(e->wheel.mouse_x * d, e->wheel.mouse_y * d, 1)) menu_event_wheel(e->wheel.x, e->wheel.y);
        return;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        menu_event_focus(e->type == SDL_EVENT_WINDOW_FOCUS_GAINED);
        return;
    }
}
