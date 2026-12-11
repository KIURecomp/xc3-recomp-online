// The Win32 back end of the keyboard and the mouse (input_wsys.h; input.c merges them with the gamepad): Win32 virtual
// keys to the key ids of input_map.h, the mouse camera's raw motion (raw input, WM_INPUT) and the cursor capture.
// Keys and their map: docs/controls.md.
#include <windows.h>
#include <windowsx.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "input.h"
#include "input_win.h"
#include "input_map.h"
#include "input_wsys.h"
#include "nvn_api.h"
#include "ui/menu.h"
#include "ui_mouse.h"
#include "vk.h"

// Win32 virtual key of a key id (the one place that knows them), 0 for an id without a key.
static int key_vk(int key) {
    if (key >= KEY_A && key <= KEY_Z) return 'A' + (key - KEY_A);
    if (key >= KEY_0 && key <= KEY_9) return '0' + (key - KEY_0);
    if (key >= KEY_NUM0 && key <= KEY_NUM9) return VK_NUMPAD0 + (key - KEY_NUM0);
    switch (key) {
    case KEY_SPACE: return VK_SPACE;
    case KEY_TAB: return VK_TAB;
    case KEY_LSHIFT: return VK_LSHIFT;
    case KEY_LCTRL: return VK_LCONTROL;
    case KEY_UP: return VK_UP;
    case KEY_DOWN: return VK_DOWN;
    case KEY_LEFT: return VK_LEFT;
    case KEY_RIGHT: return VK_RIGHT;
    case KEY_MOUSE_L: return VK_LBUTTON;
    case KEY_MOUSE_R: return VK_RBUTTON;
    case KEY_MOUSE_M: return VK_MBUTTON;
    case KEY_MOUSE_X1: return VK_XBUTTON1;
    case KEY_MOUSE_X2: return VK_XBUTTON2;
    case KEY_ENTER: return VK_RETURN;
    case KEY_BACKSPACE: return VK_BACK;
    case KEY_RSHIFT: return VK_RSHIFT;
    case KEY_RCTRL: return VK_RCONTROL;
    case KEY_LALT: return VK_LMENU;
    case KEY_CAPSLOCK: return VK_CAPITAL;
    case KEY_INSERT: return VK_INSERT;
    case KEY_DELETE: return VK_DELETE;
    case KEY_HOME: return VK_HOME;
    case KEY_END: return VK_END;
    case KEY_PAGEUP: return VK_PRIOR;
    case KEY_PAGEDOWN: return VK_NEXT;
    case KEY_F2: return VK_F2;
    case KEY_F3: return VK_F3;
    case KEY_F4: return VK_F4;
    case KEY_F5: return VK_F5;
    case KEY_F6: return VK_F6;
    case KEY_F7: return VK_F7;
    case KEY_F9: return VK_F9;
    case KEY_F12: return VK_F12;
    case KEY_NUM_ADD: return VK_ADD;
    case KEY_NUM_SUB: return VK_SUBTRACT;
    case KEY_NUM_MUL: return VK_MULTIPLY;
    case KEY_NUM_DIV: return VK_DIVIDE;
    case KEY_NUM_DECIMAL: return VK_DECIMAL;
    case KEY_MINUS: return VK_OEM_MINUS;
    case KEY_EQUALS: return VK_OEM_PLUS;
    case KEY_LBRACKET: return VK_OEM_4;
    case KEY_RBRACKET: return VK_OEM_6;
    case KEY_SEMICOLON: return VK_OEM_1;
    case KEY_APOSTROPHE: return VK_OEM_7;
    case KEY_COMMA: return VK_OEM_COMMA;
    case KEY_PERIOD: return VK_OEM_PERIOD;
    case KEY_SLASH: return VK_OEM_2;
    case KEY_BACKSLASH: return VK_OEM_5;
    case KEY_GRAVE: return VK_OEM_3;
    case KEY_ESC: return VK_ESCAPE;
    }
    return 0;
}

uint32_t input_key_char(int key) {
    if (key < KEY_MINUS || key > KEY_GRAVE) return 0;
    return MapVirtualKeyW((UINT)key_vk(key), MAPVK_VK_TO_CHAR) & 0x7fffffffu;   // the top bit marks a dead key
}

// ---- mouse camera: cursor stays free and visible by default; locked & hidden ONLY while dragging LMB/RMB in the 3D world
static volatile LONG mouse_dx, mouse_dy;   // raw counts since the last frame sample
static volatile LONG cur_captured;         // cursor hidden and confined during active world drag
static volatile LONG cur_active;           // WM_ACTIVATEAPP: the window's application is active
static volatile LONG world_mouse_mask;     // bit 0: LMB held in open 3D world, bit 1: RMB held in open 3D world
static volatile LONG mouse_dragging;       // 1 while actively dragging LMB/RMB in open 3D world
static volatile LONG wheel_accum;          // world-camera zoom wheel delta (WHEEL_DELTA units)
static POINT drag_client, drag_screen;     // cursor position saved at drag start and restored on release
// Bits: CUR_REL, Esc or activation by a click on the title bar or border: until a client click; CUR_ESC, set with CUR_REL
// by Esc (not when it was already set): closing the menu gives the capture back. One word, changed by one CAS.
enum { CUR_REL = 1, CUR_ESC = 2 };
static volatile LONG cur_rel;
static void cur_rel_update(LONG (*f)(LONG)) {
    LONG o, n;
    do { o = cur_rel; n = f(o); } while (n != o && InterlockedCompareExchange(&cur_rel, n, o) != o);
}
static LONG rel_esc(LONG o) { return o & CUR_REL ? o : CUR_REL | CUR_ESC; }
static LONG rel_title(LONG o) { (void)o; return CUR_REL; }
static LONG rel_clear(LONG o) { (void)o; return 0; }
static LONG rel_menu_closed(LONG o) { return o & CUR_ESC ? 0 : o; }
static volatile LONG cur_suspend;          // F11 or a modal size or move loop under way
static SRWLOCK cur_lock = SRWLOCK_INIT;    // serialises cursor_update (window thread, input_block callers)
// Hide and confine the cursor ONLY while dragging LMB/RMB in the 3D game world; keep it free & visible otherwise.
static void cursor_update(HWND h) {
    AcquireSRWLockExclusive(&cur_lock);
    int want = h && cur_active && !(cur_rel & CUR_REL) && !cur_suspend && mouse_dragging && input_cursor_allowed() &&
               GetForegroundWindow() == h && !IsIconic(h);
    RECT r;
    POINT tl = {0, 0};
    if (want && GetClientRect(h, &r) && ClientToScreen(h, &tl)) {
        RECT clip = {tl.x, tl.y, tl.x + r.right, tl.y + r.bottom};
        ClipCursor(&clip);
        if (!cur_captured) { InterlockedExchange(&mouse_dx, 0); InterlockedExchange(&mouse_dy, 0); }
        InterlockedExchange(&cur_captured, 1);
    } else {
        if (cur_captured) ClipCursor(NULL);
        InterlockedExchange(&cur_captured, 0);
    }
    ReleaseSRWLockExclusive(&cur_lock);
}

static void drag_cancel(HWND h) {
    InterlockedExchange(&world_mouse_mask, 0);
    int was_drag = InterlockedExchange(&mouse_dragging, 0) != 0;
    ui_mouse_cancel();
    cursor_update(h);
    if (h && GetCapture() == h) ReleaseCapture();
    if (was_drag) SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_ARROW));
}

int input_cursor_released(void) { return (cur_rel & CUR_REL) != 0; }

void input_cursor_suspend(int on) {
    InterlockedExchange(&cur_suspend, on != 0);
    if (on) {
        InterlockedExchange(&world_mouse_mask, 0);
        InterlockedExchange(&mouse_dragging, 0);
    }
    cursor_update(gfx_window_handle());
}

// Window procedure hook (gfx_window_win.c calls it first). Returns 1 with *res set when the message is fully handled.
int input_window_msg(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT *res) {
    switch (m) {
    case WM_CREATE: {
        RAWINPUTDEVICE rid = {.usUsagePage = 1, .usUsage = 2, .dwFlags = 0, .hwndTarget = h};   // generic mouse
        if (!RegisterRawInputDevices(&rid, 1, sizeof rid)) rt_log("input: raw mouse registration failed (%lu)", GetLastError());
        break;
    }
    case WM_INPUT: {
        RAWINPUT ri;
        UINT sz = sizeof ri;
        if (cur_captured && GetRawInputData((HRAWINPUT)l, RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) != (UINT)-1 &&
            ri.header.dwType == RIM_TYPEMOUSE && !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
            InterlockedAdd(&mouse_dx, ri.data.mouse.lLastX);
            InterlockedAdd(&mouse_dy, ri.data.mouse.lLastY);
        }
        break;   // DefWindowProc must see WM_INPUT for cleanup
    }
    case WM_SETCURSOR:
        if (cur_captured && LOWORD(l) == HTCLIENT) { SetCursor(NULL); *res = TRUE; return 1; }
        break;
    case WM_SYSCOMMAND:   // Alt pressed alone would enter the window menu loop, which stalls the game: Alt is a game key
        if ((w & 0xFFF0) == SC_KEYMENU && l == 0) { *res = 0; return 1; }
        break;
    case WM_KEYDOWN:   // Esc opens the host menu in classic mode; in MMO mode Esc is Pause (F1 opens the host menu)
        if (w == VK_ESCAPE && !input_mmo_active() && !(cur_rel & CUR_REL)) { cur_rel_update(rel_esc); drag_cancel(h); }
        break;
    case WM_MOUSEMOVE: {
        int mx = GET_X_LPARAM(l), my = GET_Y_LPARAM(l);
        input_mouse_activity();
        if (!cur_captured && !menu_is_open()) ui_mouse_move((float)mx, (float)my, (w & MK_LBUTTON) != 0);
        if (world_mouse_mask && !mouse_dragging && input_cursor_allowed()) {
            int dx = mx - drag_client.x, dy = my - drag_client.y;
            if (dx * dx + dy * dy >= 9) {
                InterlockedExchange(&mouse_dragging, 1);
                cursor_update(h);
                if (cur_captured) SetCursor(NULL);
            }
        }
        break;
    }
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: {
        if (cur_rel & CUR_REL) cur_rel_update(rel_clear);
        if (GetForegroundWindow() == h) InterlockedExchange(&cur_active, 1);
        input_mouse_activity();
        int mx = GET_X_LPARAM(l), my = GET_Y_LPARAM(l);
        int btn = m == WM_RBUTTONDOWN ? 1 : 0;
        if (menu_is_open() || menu_overlay_hit((float)mx, (float)my)) break;
        if (ui_mouse_wants_click((float)mx, (float)my)) {
            ui_mouse_button(btn, 1, (float)mx, (float)my);
            break;
        }
        if (!world_mouse_mask) {
            drag_client.x = mx;
            drag_client.y = my;
            drag_screen = drag_client;
            ClientToScreen(h, &drag_screen);
            SetCapture(h);
        }
        InterlockedOr(&world_mouse_mask, 1L << btn);
        break;
    }
    case WM_LBUTTONUP: case WM_RBUTTONUP: {
        int mx = GET_X_LPARAM(l), my = GET_Y_LPARAM(l);
        int btn = m == WM_RBUTTONUP ? 1 : 0;
        LONG bit = 1L << btn;
        if (world_mouse_mask & bit) {
            LONG rem = InterlockedAnd(&world_mouse_mask, ~bit) & ~bit;
            if (!rem) {
                int was_drag = InterlockedExchange(&mouse_dragging, 0) != 0;
                cursor_update(h);
                if (GetCapture() == h) ReleaseCapture();
                if (was_drag) {
                    SetCursorPos(drag_screen.x, drag_screen.y);
                    SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_ARROW));
                }
            }
        } else if (!menu_is_open()) {
            ui_mouse_button(btn, 0, (float)mx, (float)my);
        }
        break;
    }
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: {
        int down = m == WM_MBUTTONDOWN;
        int mx = GET_X_LPARAM(l), my = GET_Y_LPARAM(l);
        if (down && (cur_rel & CUR_REL)) { cur_rel_update(rel_clear); cursor_update(h); }
        input_mouse_activity();
        if (!menu_is_open() && !menu_overlay_hit((float)mx, (float)my) &&
            (ui_mouse_menu_open() || ui_mouse_wants_click((float)mx, (float)my)))
            ui_mouse_button(2, down, (float)mx, (float)my);
        break;
    }
    case WM_XBUTTONDOWN: case WM_XBUTTONUP:
        input_mouse_activity();
        *res = TRUE;   // input polling handles these buttons before Windows can turn them into browser commands
        return 1;
    case WM_MOUSEWHEEL: {
        POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        ScreenToClient(h, &pt);
        input_mouse_activity();
        if (!menu_is_open() && !menu_overlay_hit((float)pt.x, (float)pt.y)) {
            int delta = GET_WHEEL_DELTA_WPARAM(w);
            if (ui_mouse_menu_open()) ui_mouse_wheel((float)delta / (float)WHEEL_DELTA, (float)pt.x, (float)pt.y);
            else InterlockedAdd(&wheel_accum, delta);
        }
        break;
    }
    case WM_CAPTURECHANGED:
        if ((HWND)l != h && world_mouse_mask) drag_cancel(h);
        break;
    case WM_MOUSEACTIVATE:   // sent before WM_ACTIVATEAPP: a title bar or border click must not capture
        if (LOWORD(l) != HTCLIENT) cur_rel_update(rel_title);
        break;
    case WM_ACTIVATEAPP:
        if (!w) { cur_rel_update(rel_clear); drag_cancel(h); }   // Alt+Tab back in clears release state
        InterlockedExchange(&cur_active, w != 0);
        cursor_update(h);
        break;
    case WM_KILLFOCUS:
        drag_cancel(h);
        break;
    case WM_SETFOCUS:
        InterlockedExchange(&cur_active, 1);
        cursor_update(h);
        break;
    case WM_SIZE: case WM_MOVE:
        cursor_update(h);
        break;
    case WM_ENTERSIZEMOVE:
        input_cursor_suspend(1);
        break;
    case WM_EXITSIZEMOVE:
        input_cursor_suspend(0);
        break;
    case WM_CLOSE:
        InterlockedExchange(&cur_active, 0);
        drag_cancel(h);
        break;
    }
    return 0;
}

static int key_down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

int input_flight_key(void) {
    HWND w = gfx_window_handle();
    return w && w == GetForegroundWindow() && key_down(VK_F8);
}

// ---- input_wsys.h
int ikb_foreground(void) {
    HWND w = gfx_window_handle();
    return w && w == GetForegroundWindow();
}

int ikb_down(int key) {
    int vk = key_vk(key);
    return vk && key_down(vk);
}

int ikb_escape(void) { return key_down(VK_ESCAPE); }

int ikb_captured(void) { return cur_captured != 0; }
int ikb_world_mouse_mask(void) { return (int)world_mouse_mask; }

void ikb_mouse_take(int32_t *dx, int32_t *dy) {
    *dx = InterlockedExchange(&mouse_dx, 0);
    *dy = InterlockedExchange(&mouse_dy, 0);
}

float ikb_wheel_take(void) {
    return (float)InterlockedExchange(&wheel_accum, 0) / WHEEL_DELTA;
}

void ikb_cursor_update(void) { cursor_update(gfx_window_handle()); }

void ikb_menu_closed(void) { cur_rel_update(rel_menu_closed); }
