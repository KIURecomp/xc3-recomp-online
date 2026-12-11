// The in-game menu core: Dear ImGui state, the event queue the window adapter fills, gamepad navigation, the Vulkan back
// end on our device and the menu's pages. Free of any window system (menu.h). ImGui runs on the present path only,
// under gfx_present.c's present lock; the event functions only queue.
//
// The Vulkan set-up follows LAS Recomp's runtime/nvn/vulkan/imgui_glue.cpp (https://github.com/peiikai/LASRecomp @
// da35b83a9611d046a9a681aae668d7085954d37f, MIT, Copyright (c) 2026 Peiikai): dynamic rendering into the swapchain
// image, an internal descriptor pool, vertex buffers rotated over more frames than are in flight.
//
// The look (colours, rounding, the tab bar with L / R and Q / E, the window over a dimmed game) follows
// SavageWindRecomp's runtime/ui/menu.mm (https://github.com/Revivedx/SavageWindRecomp @
// 575ad88e02f9a89a9a885d90039d48af33c982f4, MIT, Copyright (c) 2026 Revivedx and the Savage Wind Recomp contributors,
// Copyright (c) 2026 Peiikai); the pages are rows of option_rows.cpp.
#include <atomic>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "imgui.h"
#include "imgui_internal.h"   // SetFocusID, NavCursorVisible
#include "backends/imgui_impl_vulkan.h"
#include "ui/binds_page.h"
#include "ui/option_rows.h"

extern "C" {
#include "cfg.h"
#include "input.h"
#include "input_map.h"
#include "mp.h"
#include "ov.h"
#include "perfmon.h"
#include "platform/platform.h"
#include "prompts.h"
#include "sysinfo.h"
#include "vk_fg.h"
#include "ui/menu.h"
#include "ui_text.h"
// host.h and vk.h pull in cpu.h, which is C only: the functions the menu needs from them, as declared there.
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void vk_queue_lock(void);
void vk_queue_unlock(void);
void res_sizes(unsigned out[2], unsigned scene[2]);
int res_scene_whole(void);
int vk_sl_ready(void);
double frame_step_limit_hz(void);
extern const int rt_game_version;
extern const char rt_game_name[];   // the game version shown, "3.0.0" (tools/build_game.py)
extern const char rt_port_version[];
}

// Roboto Medium (Apache-2.0, ui/fonts/LICENSE-Roboto.txt) with Latin and Cyrillic glyphs.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"   // #embed in C++
static const unsigned char roboto_ttf[] = {
#embed "fonts/Roboto-Medium.ttf"
};
#pragma clang diagnostic pop

// ---- open state, any thread
static std::atomic<int> g_open;     // the menu is open
static std::atomic<int> g_reset;    // opened or closed since the last laid-out frame: drop stale input

// g_open, the input block and the log line change together under open_lock, so they cannot disagree when the window thread
// (F1, Esc), the polling thread (combo) and the present path (Continue, B) race.
static PlatMutex open_lock = PLAT_MUTEX_INIT;

// want 0 or 1 sets the state; -1 flips it. Returns the new state.
static int change_open(int want) {
    plat_mutex_lock(&open_lock);
    int open = want < 0 ? !g_open.load() : want;
    if (g_open.load() != open) {
        g_open.store(open);
        g_reset.store(1);
        input_menu(open);
        rt_log("menu: %s", open ? "open" : "closed");
    }
    plat_mutex_unlock(&open_lock);
    return open;
}

static void set_open(int open) { change_open(open); }

static int g_failed_flag();
static PlatMutex ov_rect_lock = PLAT_MUTEX_INIT;
static float g_ov_rect[4];
static std::atomic<int> g_ov_rect_valid;

extern "C" int menu_is_open(void) { return g_open.load(std::memory_order_relaxed); }
extern "C" int menu_overlay_interactive(void) { return !menu_is_open() && mp_game_foes_hud_count() > 0 && !g_failed_flag(); }
extern "C" int menu_overlay_hit(float x, float y) {
    if (menu_is_open() || !g_ov_rect_valid.load(std::memory_order_acquire)) return 0;
    plat_mutex_lock(&ov_rect_lock);
    int hit = g_ov_rect_valid.load(std::memory_order_relaxed) &&
              x >= g_ov_rect[0] && x <= g_ov_rect[2] && y >= g_ov_rect[1] && y <= g_ov_rect[3];
    plat_mutex_unlock(&ov_rect_lock);
    return hit;
}
extern "C" void menu_toggle(void) {
    if (!g_failed_flag()) change_open(-1);
}

// ---- events from the window adapter, queued while the menu or an interactive HUD overlay is active
enum { EV_KEY, EV_CHAR, EV_POS, EV_BUTTON, EV_WHEEL, EV_FOCUS, EV_MAX = 256 };
struct Ev { int type, a, b; float x, y; };
static PlatMutex ev_lock = PLAT_MUTEX_INIT;
static Ev ev_q[EV_MAX];
static int ev_n;

static void push(Ev e) {
    int mouse_ev = e.type == EV_POS || e.type == EV_BUTTON || e.type == EV_WHEEL;
    if (!menu_is_open() && !(mouse_ev && menu_overlay_interactive())) return;
    plat_mutex_lock(&ev_lock);
    if (e.type == EV_POS && ev_n && ev_q[ev_n - 1].type == EV_POS) ev_q[ev_n - 1] = e;   // only the newest position
    else if (ev_n < EV_MAX) ev_q[ev_n++] = e;
    plat_mutex_unlock(&ev_lock);
}

extern "C" void menu_event_key(int key, int down) { push({EV_KEY, key, down, 0, 0}); }
extern "C" void menu_event_char(unsigned int codepoint) { push({EV_CHAR, (int)codepoint, 0, 0, 0}); }
extern "C" void menu_event_mouse_pos(float x, float y) { push({EV_POS, 0, 0, x, y}); }
extern "C" void menu_event_mouse_button(int button, int down) { push({EV_BUTTON, button, down, 0, 0}); }
extern "C" void menu_event_wheel(float dx, float dy) { push({EV_WHEEL, 0, 0, dx, dy}); }
extern "C" void menu_event_focus(int focused) { push({EV_FOCUS, focused, 0, 0, 0}); }

static void drain_events(ImGuiIO &io, bool mouse_only) {
    Ev q[EV_MAX];
    plat_mutex_lock(&ev_lock);
    int n = ev_n;
    for (int i = 0; i < n; i++) q[i] = ev_q[i];
    ev_n = 0;
    plat_mutex_unlock(&ev_lock);
    for (int i = 0; i < n; i++) {
        const Ev &e = q[i];
        if (mouse_only && e.type != EV_POS && e.type != EV_BUTTON && e.type != EV_WHEEL) continue;
        switch (e.type) {
        case EV_KEY: io.AddKeyEvent((ImGuiKey)e.a, e.b != 0); break;
        case EV_CHAR: io.AddInputCharacter((unsigned int)e.a); break;
        case EV_POS: io.AddMousePosEvent(e.x, e.y); break;
        case EV_BUTTON: io.AddMouseButtonEvent(e.a, e.b != 0); break;
        case EV_WHEEL: io.AddMouseWheelEvent(e.x, e.y); break;
        case EV_FOCUS: io.AddFocusEvent(e.a != 0); break;
        }
    }
}

// ---- gamepad navigation: the Switch buttons of our SDL3 gamepad to ImGui's gamepad keys. Nintendo layout: A (east)
// activates, B (south) cancels.
static const struct { int bit; ImGuiKey key; } pad_keys[] = {
    {B_A, ImGuiKey_GamepadFaceDown}, {B_B, ImGuiKey_GamepadFaceRight}, {B_X, ImGuiKey_GamepadFaceUp},
    {B_Y, ImGuiKey_GamepadFaceLeft}, {B_L, ImGuiKey_GamepadL1}, {B_R, ImGuiKey_GamepadR1},
    {B_ZL, ImGuiKey_GamepadL2}, {B_ZR, ImGuiKey_GamepadR2}, {B_LEFT, ImGuiKey_GamepadDpadLeft},
    {B_UP, ImGuiKey_GamepadDpadUp}, {B_RIGHT, ImGuiKey_GamepadDpadRight}, {B_DOWN, ImGuiKey_GamepadDpadDown},
};
static uint64_t pad_prev;   // buttons at the last frame; a button held when the menu opened counts once released
static int stick_dir = -1;  // the D-pad button the left stick holds, -1 none

// The left stick moves the cursor as the D-pad does (ImGui's own stick handling only scrolls the page): past half way
// it holds the D-pad direction of its larger axis, kept until that axis falls under 0.35; ImGui repeats a held one.
static int stick_to_dpad(int32_t lx, int32_t ly) {
    float x = lx / 32767.0f, y = ly / 32767.0f;   // y up
    float along = stick_dir == B_LEFT ? -x : stick_dir == B_RIGHT ? x : stick_dir == B_UP ? y : stick_dir == B_DOWN ? -y : 0;
    if (stick_dir >= 0 && along > 0.35f) return stick_dir;
    if (fmaxf(fabsf(x), fabsf(y)) < 0.5f) return -1;
    return fabsf(x) > fabsf(y) ? (x < 0 ? B_LEFT : B_RIGHT) : (y > 0 ? B_UP : B_DOWN);
}

static void pad_events(ImGuiIO &io, int reset) {
    uint64_t b;
    int32_t lx, ly;
    int have = input_pad_read(&b, &lx, &ly);
    if (have) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    else io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
    stick_dir = stick_to_dpad(lx, ly);
    if (stick_dir >= 0) b |= 1ull << stick_dir;
    if (reset) {
        pad_prev = b;
        return;
    }
    for (const auto &k : pad_keys) {
        uint64_t m = 1ull << k.bit;
        if ((b ^ pad_prev) & m) io.AddKeyEvent(k.key, (b & m) != 0);
    }
    pad_prev = b;
}

// ---- ImGui and its Vulkan back end
static PlatMutex g_imgui_lock = PLAT_MUTEX_INIT;
static ImGuiContext *g_ui_ctx;
static int g_ctx_ok;              // context made
static std::atomic<int> g_failed; // set-up failed for good (the menu stays closed)
static int g_failed_flag() { return g_failed.load(std::memory_order_relaxed); }
static int g_vk_ok;               // back end initialised for g_vk_fmt
static VkFormat g_vk_fmt;
static float g_font_scale;        // the scale of the uploaded font atlas; 0 when none is uploaded
static ImVec2 status_uv, status_cell_uv;
static float g_style_scale;       // the scale the style was last sized for
static ImGuiStyle g_base_style;   // the menu's style at 1080 lines
static uint64_t g_last_ns;

// Sizes are tuned for 1080 lines and follow the window's height; under 720 lines they stay at the 720 size.
static float menu_scale(uint32_t h) { return (h >= 720 ? h : 720) / 1080.0f; }

// XC3's own menu look: dark navy panels, cyan accents.
static void style_init(ImGuiStyle &s) {
    ImGui::StyleColorsDark(&s);
    s.WindowRounding = 14; s.FrameRounding = 8; s.GrabRounding = 8; s.TabRounding = 8; s.ChildRounding = 10;
    s.WindowPadding = ImVec2(28, 22); s.FramePadding = ImVec2(14, 8); s.ItemSpacing = ImVec2(14, 12);
    s.WindowBorderSize = 0; s.ScrollbarSize = 18;
    ImVec4 *c = s.Colors;
    ImVec4 cyan(0.35f, 0.86f, 0.96f, 1), teal(0.11f, 0.33f, 0.45f, 1);
    c[ImGuiCol_WindowBg] = ImVec4(0.03f, 0.06f, 0.10f, 0.94f);
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_Text] = ImVec4(0.92f, 0.96f, 1.00f, 1);
    c[ImGuiCol_TextDisabled] = ImVec4(0.55f, 0.62f, 0.68f, 1);
    c[ImGuiCol_Button] = ImVec4(0.07f, 0.15f, 0.22f, 1);
    c[ImGuiCol_ButtonHovered] = teal;
    c[ImGuiCol_ButtonActive] = ImVec4(0.10f, 0.50f, 0.64f, 1);
    c[ImGuiCol_Tab] = ImVec4(0.06f, 0.12f, 0.18f, 1);
    c[ImGuiCol_TabHovered] = teal;
    c[ImGuiCol_TabSelected] = ImVec4(0.10f, 0.29f, 0.41f, 1);
    c[ImGuiCol_TabSelectedOverline] = cyan;
    c[ImGuiCol_NavCursor] = cyan;
    c[ImGuiCol_Separator] = ImVec4(0.20f, 0.32f, 0.40f, 1);
}

static void make_context(void) {
    g_ui_ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_ui_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendPlatformName = "xc3_menu";
    style_init(g_base_style);
    ImGui::GetStyle() = g_base_style;
    g_ctx_ok = 1;
}

static void vk_down(void) {
    if (!g_vk_ok) return;
    ImGui_ImplVulkan_Shutdown();
    g_vk_ok = 0;
    g_font_scale = 0;
}

static int vk_up(const MenuTarget *t) {
    if (g_vk_ok && g_vk_fmt == t->format) return 1;
    if (g_vk_ok) {   // the swapchain changed format: pipelines for the new one
        vk_queue_lock();
        vkQueueWaitIdle(t->queue);
        vk_queue_unlock();
        vk_down();
    }
    ImGui_ImplVulkan_InitInfo ii = {};
    ii.ApiVersion = VK_API_VERSION_1_3;
    ii.Instance = t->instance;
    ii.PhysicalDevice = t->phys;
    ii.Device = t->device;
    ii.QueueFamily = t->queue_family;
    ii.Queue = t->queue;
    ii.DescriptorPoolSize = 16;
    ii.MinImageCount = 2;
    ii.ImageCount = 4;   // vertex buffers rotate per recorded frame: more than gfx_present.c's 2 frames in flight
    ii.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    ii.UseDynamicRendering = true;
    g_vk_fmt = t->format;
    ii.PipelineRenderingCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    ii.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    ii.PipelineRenderingCreateInfo.pColorAttachmentFormats = &g_vk_fmt;
    if (!ImGui_ImplVulkan_Init(&ii)) return 0;
    g_vk_ok = 1;
    return 1;
}

// Roboto Medium (Latin, Cyrillic, dashes and quotes) at 26 px per 1080 lines, with the glyphs of the Japanese, Korean
// and Chinese language names merged in from a system font when there is one (each language is named in its own script).
// Made again when the window height changes; the old texture goes after the queue is idle (CreateFontsTexture).
static const ImWchar kRanges[] = {0x0020, 0x00FF, 0x0400, 0x052F, 0x2010, 0x2027, 0};
static const struct { const char *lang; UiTextId name; } kCjk[] = {
    {"ja", UI_MENU_LANGNAME_JA}, {"ko", UI_MENU_LANGNAME_KO}, {"zh-Hans", UI_MENU_LANGNAME_ZH_HANS},
    {"zh-Hant", UI_MENU_LANGNAME_ZH_HANT},
};

static int fonts_up(float scale) {
    enum { N = sizeof kCjk / sizeof *kCjk };
    ImFontAtlas *fa = ImGui::GetIO().Fonts;
    fa->Clear();
    ImFontConfig fc;
    fc.FontDataOwnedByAtlas = false;
    fa->AddFontFromMemoryTTF((void *)roboto_ttf, (int)sizeof roboto_ttf, 26.0f * scale, &fc, kRanges);
    uint8_t *data[N] = {};
    ImVector<ImWchar> ranges[N];
    int merged = 0;
    for (int i = 0; i < N; i++) {
        char path[512];
        uint64_t size = 0;
        if (!plat_font_path(kCjk[i].lang, path, sizeof path) || !(data[i] = plat_file_read(path, &size))) continue;
        merged++;
        ImFontGlyphRangesBuilder b;
        b.AddText(ui_text_in("en", kCjk[i].name));
        b.BuildRanges(&ranges[i]);
        ImFontConfig mc;
        mc.MergeMode = true;
        mc.FontDataOwnedByAtlas = false;
        fa->AddFontFromMemoryTTF(data[i], (int)size, 26.0f * scale, &mc, ranges[i].Data);
    }
    status_cell_uv = {};
    if (const uint8_t *icons = status_icons()) {
        const int w = STATUS_ICON_COLS * STATUS_ICON_SIZE, h = STATUS_ICON_ROWS * STATUS_ICON_SIZE;
        int index = fa->AddCustomRectRegular(w, h);
        unsigned char *pixels;
        int width, height;
        fa->GetTexDataAsRGBA32(&pixels, &width, &height);
        const ImFontAtlasCustomRect *rect = fa->GetCustomRectByIndex(index);
        if (rect->IsPacked()) {
            for (int y = 0; y < h; y++) memcpy(pixels + 4 * ((rect->Y + y) * width + rect->X), icons + 4 * y * w, 4 * w);
            status_uv = ImVec2((float)rect->X / width, (float)rect->Y / height);
            status_cell_uv = ImVec2((float)STATUS_ICON_SIZE / width, (float)STATUS_ICON_SIZE / height);
        }
    }
    vk_queue_lock();   // the upload submits on the queue and waits for it
    int ok = ImGui_ImplVulkan_CreateFontsTexture();
    vk_queue_unlock();
    fa->ClearInputData();   // the glyphs are in the texture: the font files and the pixels are not needed again
    fa->ClearTexData();
    for (uint8_t *d : data) free(d);
    rt_log("menu: font atlas at %.1f px, language names from %d of %d system fonts", 26.0f * scale, merged, (int)N);
    g_font_scale = ok ? scale : 0;
    return ok;
}

extern "C" void menu_vk_release(void) {
    plat_mutex_lock(&g_imgui_lock);
    if (g_ctx_ok && g_ui_ctx) {
        ImGui::SetCurrentContext(g_ui_ctx);
        vk_down();
    }
    plat_mutex_unlock(&g_imgui_lock);
}

// ---- test hooks
// XC3_MENU_TEST=<frame>[:<frames per page>]: at that presented frame the menu opens on its first tab; each tab stays
// <frames per page> frames (default 30) and its last frame's swapchain image goes to XC3_MENU_TEST_DIR (default: the
// working directory) as menu-test-<frame>-<page>.png; after the last tab the menu closes.
// XC3_MENU_TEST_SET=<frame>:<key>=<value>[,<key>=<value>...][;<frame>:...]: cfg_set of each key (XC3_ prefix
// optional) at that presented frame; changes live settings with no input, menu open or not. xc3.ini is written only by
// the pseudo-key SAVE=1 (cfg_save, as a row change does; a failed write shows the menu's save note).
enum { TAB_SCREEN, TAB_GAME, TAB_SOUND, TAB_CONTROLS, TAB_MENU, TAB_ONLINE, TAB_ADVANCED, TAB_COUNT };
enum { TEST_PAGE_FRAMES = 30, TEST_SETS = 16 };
struct TestSet { uint64_t frame; char key[64], value[64]; };
static struct {
    int parsed;
    uint64_t at;          // XC3_MENU_TEST frame; 0 none
    uint64_t per_page;
    uint64_t opened;      // the frame the hook opened the menu; 0 not yet
    int page;             // the tab being shot; -1 none
    TestSet sets[TEST_SETS];
    int n_sets, next_set; // XC3_MENU_TEST_SET, in frame order
} g_test = {0, 0, 0, 0, -1, {}, 0, 0};

static void test_parse(void) {
    g_test.parsed = 1;
    if (const char *e = cfg_get("XC3_MENU_TEST")) {
        long long at = atoll(e), per = 0;
        if (const char *c = strchr(e, ':')) per = atoll(c + 1);
        g_test.at = at > 0 ? (uint64_t)at : 0;
        g_test.per_page = per > 0 ? (uint64_t)per : TEST_PAGE_FRAMES;
    }
    const char *s = cfg_get("XC3_MENU_TEST_SET");
    while (s && *s) {   // groups "<frame>:<key>=<value>,..." separated by ';'
        char *end;
        unsigned long long f = strtoull(s, &end, 10);
        if (*end != ':') break;
        s = end + 1;
        while (*s && *s != ';' && g_test.n_sets < TEST_SETS) {
            size_t n = strcspn(s, ",;");
            const char *eq = (const char *)memchr(s, '=', n);
            if (eq) {
                TestSet &t = g_test.sets[g_test.n_sets++];
                t.frame = f;
                int kn = (int)(eq - s), vn = (int)(s + n - eq - 1);
                snprintf(t.key, sizeof t.key, "%s%.*s", strncmp(s, "XC3_", 4) ? "XC3_" : "", kn, s);
                snprintf(t.value, sizeof t.value, "%.*s", vn, eq + 1);
            }
            s += n;
            if (*s == ',') s++;
        }
        while (*s && *s != ';') s++;
        if (*s == ';') s++;
    }
    if (g_test.at || g_test.n_sets)
        rt_log("menu: test hook: open at frame %llu, %llu frames per page, %d settings changes",
               (unsigned long long)g_test.at, (unsigned long long)g_test.per_page, g_test.n_sets);
}

static void test_apply_sets(uint64_t frame) {
    for (; g_test.next_set < g_test.n_sets && g_test.sets[g_test.next_set].frame <= frame; g_test.next_set++) {
        const TestSet &t = g_test.sets[g_test.next_set];
        rt_log("menu: test hook: frame %llu: %s=%s", (unsigned long long)frame, t.key, t.value);
        if (!strcmp(t.key, "XC3_SAVE")) rt_log("menu: test hook: cfg_save %s", cfg_save() ? "wrote" : "failed");
        else cfg_set(t.key, t.value);
    }
}

// ---- the lists the Screen and Game tabs build
enum { MAX_GPUS = 8 };
static char g_gpu_names[MAX_GPUS][VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
static int g_gpu_n = -1;   // -1: not listed yet

// The Vulkan devices in vkEnumeratePhysicalDevices order, which XC3_GPU_INDEX counts in (vk_device.c pick_device).
static void list_gpus(VkInstance inst) {
    if (g_gpu_n >= 0) return;
    VkPhysicalDevice pd[MAX_GPUS];
    uint32_t n = MAX_GPUS;
    if (vkEnumeratePhysicalDevices(inst, &n, pd) < 0) n = 0;   // VK_INCOMPLETE keeps the first MAX_GPUS
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        snprintf(g_gpu_names[i], sizeof g_gpu_names[i], "%s", p.deviceName);
    }
    g_gpu_n = (int)n;
}

// The sizes of the two resolution rows. Window sizes fit the monitor, but for the 1920x1080 default; the game resolution
// has no such limit. 1280x720 is the Steam Deck's (letterboxed in its 1280x800 screen, XC3_PICTURE_FIT). Sizes of another
// shape are listed only for a monitor of that shape, the monitor's own size and the current value always.
static const int kWindowSizes[][2] = {{1280, 720}, {1366, 768}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3200, 1800},
                                      {3840, 2160}};
static const int kOutputSizes[][2] = {{1280, 720}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3200, 1800}, {3840, 2160}};
static const int kWideSizes[][2] = {{2560, 1080}, {3440, 1440}, {3840, 1080}, {5120, 1440}, {5160, 2160}};
enum { MAX_SIZES = sizeof kWindowSizes / sizeof *kWindowSizes + sizeof kWideSizes / sizeof *kWideSizes + 2 };

// Within 2%: 2560x1080 and 3440x1440 are both sold as 21:9.
static bool same_shape(int w, int h, int mw, int mh) {
    long long a = (long long)w * mh, b = (long long)h * mw;
    return llabs(a - b) * 50 <= b;
}

// Adds a size where its area puts it, once.
static int size_add(int (*sz)[2], int n, int w, int h) {
    for (int i = 0; i < n; i++)
        if (sz[i][0] == w && sz[i][1] == h) return n;
    int at = n;
    while (at > 0 && (long long)sz[at - 1][0] * sz[at - 1][1] > (long long)w * h) at--;
    memmove(sz[at + 1], sz[at], sizeof sz[0] * (n - at));
    sz[at][0] = w, sz[at][1] = h;
    return n + 1;
}

static void row_sizes(const char *key, UiTextId label, UiTextId desc, const int (*sizes)[2], int count, bool fit) {
    int sz[MAX_SIZES][2], n = 0, mw = 0, mh = 0, cw = 0, ch = 0;
    int have = gfx_window_monitor_size(&mw, &mh);
    for (int i = 0; i < count; i++) {
        int w = sizes[i][0], h = sizes[i][1];
        if (fit && have && (w > mw || h > mh) && !(w == 1920 && h == 1080)) continue;
        n = size_add(sz, n, w, h);
    }
    for (size_t i = 0; have && i < sizeof kWideSizes / sizeof *kWideSizes; i++) {
        int w = kWideSizes[i][0], h = kWideSizes[i][1];
        if (!same_shape(w, h, mw, mh) || (fit && (w > mw || h > mh))) continue;
        n = size_add(sz, n, w, h);
    }
    if (have && mw <= 7680 && mh <= 4320) n = size_add(sz, n, mw, mh);   // resolution.c's limit
    if (sscanf(cfg_value(key), "%dx%d", &cw, &ch) == 2) n = size_add(sz, n, cw, ch);
    char vals[MAX_SIZES][24], shown[MAX_SIZES][32];
    const char *pv[MAX_SIZES], *pn[MAX_SIZES];
    for (int i = 0; i < n; i++) {
        snprintf(vals[i], sizeof vals[i], "%dx%d", sz[i][0], sz[i][1]);
        snprintf(shown[i], sizeof shown[i], "%d × %d", sz[i][0], sz[i][1]);   // U+00D7, the multiplication sign
        pv[i] = vals[i];
        pn[i] = shown[i];
    }
    opt_choice_list(key, label, pv, pn, n, desc);
}

static void row_window_size(void) {
    row_sizes("XC3_WINDOW_SIZE", UI_MENU_WINDOW_SIZE, UI_MENU_WINDOW_SIZE_DESC, kWindowSizes,
              sizeof kWindowSizes / sizeof *kWindowSizes, true);
}

// The game resolution (resolution.c).
static void row_output_res(void) {
    row_sizes("XC3_OUTPUT_RES", UI_MENU_OUTPUT_RES, UI_MENU_OUTPUT_RES_DESC, kOutputSizes,
              sizeof kOutputSizes / sizeof *kOutputSizes, false);
}

// The render scale, with the shares DLSS names shown by their mode (vk_sl.cpp vk_sl_evaluate picks the mode by share).
static void row_render_scale(void) {
    static const char *const vals[] = {"game", "33", "50", "58", "67", "75", "100"};
    static const UiTextId modes[] = {UI_TEXT_COUNT, UI_MENU_MODE_ULTRA_PERF, UI_MENU_MODE_PERF, UI_MENU_MODE_BALANCED,
                                     UI_MENU_MODE_QUALITY, UI_TEXT_COUNT, UI_TEXT_COUNT};
    enum { N = sizeof vals / sizeof *vals };
    char shown[N][64];
    const char *names[N];
    names[0] = menu_text(UI_MENU_RENDER_SCALE_GAME);
    for (int i = 1; i < N; i++) {
        if (modes[i] != UI_TEXT_COUNT)
            snprintf(shown[i], sizeof shown[i], menu_text(UI_MENU_RENDER_SCALE_MODE), menu_text(modes[i]), atoi(vals[i]));
        else
            snprintf(shown[i], sizeof shown[i], "%s %%", vals[i]);
        names[i] = shown[i];
    }
    opt_choice_list("XC3_RENDER_SCALE", UI_MENU_RENDER_SCALE, vals, names, N, UI_MENU_RENDER_SCALE_DESC);
}

// HDR output (vk_hdr.c); its levels only while it is on.
static void row_hdr(void) {
    static const UiTextId onoff[] = {UI_MENU_OFF, UI_MENU_ON};
    opt_choice("XC3_HDR", UI_MENU_HDR, onoff, 2, UI_MENU_HDR_DESC);
    if (!cfg_bool("XC3_HDR")) return;
    opt_slider("XC3_HDR_PEAK_NITS", UI_MENU_HDR_PEAK, 400, 4000, UI_MENU_HDR_PEAK_DESC, 50, "%.0f nits");
    opt_slider("XC3_HDR_GAME_NITS", UI_MENU_HDR_GAME, 80, 500, UI_MENU_HDR_GAME_DESC, 5, "%.0f nits");
    opt_slider("XC3_HDR_UI_NITS", UI_MENU_HDR_UI, 80, 500, UI_MENU_HDR_UI_DESC, 5, "%.0f nits");
    opt_slider("XC3_HDR_HIGHLIGHTS", UI_MENU_HDR_HIGHLIGHTS, 0, 100, UI_MENU_HDR_HIGHLIGHTS_DESC, 5, "%.0f %%");
    opt_slider("XC3_HDR_SATURATION", UI_MENU_HDR_SATURATION, 0, 200, UI_MENU_HDR_SATURATION_DESC, 5, "%.0f %%");
    static const char *const gv[] = {"srgb", "2.2", "2.4"};
    static const char *const gn[] = {"sRGB", "2.2", "2.4"};
    opt_choice_list("XC3_HDR_GAMMA", UI_MENU_HDR_GAMMA, gv, gn, 3, UI_MENU_HDR_GAMMA_DESC);
}

// The DLSS model (vk_sl.cpp dlss_preset).
static void row_dlss_preset(void) {
    static const char *const vals[] = {"default", "k", "j", "l", "m"};
    const char *names[] = {menu_text(UI_MENU_DLSS_PRESET_DEFAULT), "K", "J", "L", "M"};
    opt_choice_list("XC3_DLSS_PRESET", UI_MENU_DLSS_PRESET, vals, names, 5, UI_MENU_DLSS_PRESET_DESC);
}

static void row_gpu(void) {
    const char *vals[MAX_GPUS + 1], *names[MAX_GPUS + 1];
    char idx[MAX_GPUS][4];
    vals[0] = "";
    names[0] = menu_text(UI_MENU_GPU_AUTO);
    for (int i = 0; i < g_gpu_n; i++) {
        snprintf(idx[i], sizeof idx[i], "%d", i);
        vals[i + 1] = idx[i];
        names[i + 1] = g_gpu_names[i];
    }
    opt_choice_list("XC3_GPU_INDEX", UI_MENU_GPU, vals, names, g_gpu_n + 1, UI_MENU_GPU_DESC);
}

// The game language: one entry per language XC3 ships (a Switch code that names it), each under its own name, and
// Brazilian Portuguese when a language pack provides it (ov.h ov_language_pack).
static void row_game_lang(void) {
    static const struct { const char *code; UiTextId name; } langs[] = {
        {"en-US", UI_MENU_LANGNAME_EN}, {"ja", UI_MENU_LANGNAME_JA}, {"fr", UI_MENU_LANGNAME_FR},
        {"de", UI_MENU_LANGNAME_DE}, {"it", UI_MENU_LANGNAME_IT}, {"es", UI_MENU_LANGNAME_ES},
        {"nl", UI_MENU_LANGNAME_NL}, {"ru", UI_MENU_LANGNAME_RU},
        {"zh-CN", UI_MENU_LANGNAME_ZH_HANS}, {"zh-TW", UI_MENU_LANGNAME_ZH_HANT}, {"ko", UI_MENU_LANGNAME_KO},
        {"pt-BR", UI_MENU_LANGNAME_PT_BR},
    };
    static int pt_pack = -1;
    if (pt_pack < 0) {
        char dir[2100];
        pt_pack = ov_language_pack("pt-BR", dir, sizeof dir) != NULL;
    }
    int n = (int)(sizeof langs / sizeof *langs) + 1 - (pt_pack ? 0 : 1);
    enum { N = sizeof langs / sizeof *langs + 1 };
    const char *vals[N], *names[N];
    vals[0] = "";
    names[0] = menu_text(UI_MENU_GAME_LANG_AUTO);
    const char *now = cfg_value("XC3_LANG");
    int cur = *now ? -1 : 0;
    for (int i = 1; i < n; i++) {
        vals[i] = langs[i - 1].code;
        names[i] = menu_text(langs[i - 1].name);
        if (*now && !strcmp(ui_text_lang(now), ui_text_lang(vals[i]))) cur = i;   // en-GB is English too
    }
    opt_choice_list("XC3_LANG", UI_MENU_GAME_LANG, vals, names, n, UI_MENU_GAME_LANG_DESC, cur);
}

// The frame limit (frame_rate.c): unset, the older fps60 = 0 still means 30. The monitor choice shows the rate it gives.
static void row_fps_limit() {
    // 40 and 45: the Steam Deck's screen runs at 40 to 60 Hz (the OLED to 90); 40 divides 40 and 120 Hz evenly
    static const char *const vals[] = {"30", "40", "45", "60", "90", "120", "144", "165", "240", "360", "display"};
    static const UiTextId ids[] = {UI_MENU_FPS_30, UI_MENU_FPS_40,  UI_MENU_FPS_45,  UI_MENU_FPS_60,
                                   UI_MENU_FPS_90, UI_MENU_FPS_120, UI_MENU_FPS_144, UI_MENU_FPS_165,
                                   UI_MENU_FPS_240, UI_MENU_FPS_360, UI_MENU_FPS_DISPLAY};
    enum { N = sizeof vals / sizeof *vals };
    const char *names[N];
    for (int i = 0; i < N; i++) names[i] = menu_text(ids[i]);
    static char display[64];
    double hz = gfx_window_refresh_hz();
    if (hz > 0) {
        snprintf(display, sizeof display, menu_text(UI_MENU_FPS_DISPLAY_HZ), hz);
        names[N - 1] = display;
    }
    const char *set = cfg_get("XC3_FPS_LIMIT"), *old = cfg_get("XC3_FPS60");
    int cur = (!set || !*set) && old && !strcmp(old, "0") ? 0 : -1;
    opt_choice_list("XC3_FPS_LIMIT", UI_MENU_FPS_LIMIT, vals, names, N, UI_MENU_FPS_LIMIT_DESC, cur);
}

// The menu's name of a XC3_VK_PRESENT mode (gfx_window_present_mode); NULL for another.
static const char *present_name(const char *mode) {
    static const struct { const char *mode; UiTextId name; } names[] = {
        {"mailbox", UI_MENU_PRESENT_MAILBOX}, {"fifo", UI_MENU_PRESENT_VSYNC}, {"immediate", UI_MENU_PRESENT_IMMEDIATE},
    };
    for (const auto &n : names)
        if (!strcmp(n.mode, mode)) return menu_text(n.name);
    return nullptr;
}

// "in use: VSync" under the Presentation value when the swapchain got another mode than the setting (a driver without
// mailbox gets fifo); NULL when they agree or before the first swapchain.
static const char *present_note(void) {
    const char *got = gfx_window_present_mode(), *name = present_name(got);
    if (!*got || !strcmp(got, cfg_value("XC3_VK_PRESENT")) || !name) return nullptr;
    static char note[96];
    snprintf(note, sizeof note, menu_text(UI_MENU_PRESENT_IN_USE), name);
    return note;
}

// "after restart" under the Upscaler value while the choice cannot run as chosen until the game starts again: DLSS and
// DLAA need Streamline, which starts with the game (vk_device.c), and DLAA's whole-size scene is set at start
// (resolution.c res_scene_whole); switched to while the game runs, DLAA would smooth the game's half-size scene.
static const char *upscaler_note(void) {
    const char *u = cfg_value("XC3_UPSCALER");
    int dlaa = !strcmp(u, "dlaa"), sl = dlaa || !strcmp(u, "dlss");
    if ((sl && !vk_sl_ready()) || dlaa != res_scene_whole()) return menu_text(UI_MENU_AFTER_RESTART);
    return nullptr;
}

// ---- the tabs
static void tab_screen(float scale) {
    opt_begin("##screen", scale);
    opt_toggle("XC3_FULLSCREEN", UI_MENU_FULLSCREEN, UI_MENU_FULLSCREEN_DESC);
    row_window_size();
    opt_toggle("XC3_VRR", UI_MENU_VRR, UI_MENU_VRR_DESC);
    static const UiTextId present[] = {UI_MENU_PRESENT_MAILBOX, UI_MENU_PRESENT_VSYNC, UI_MENU_PRESENT_IMMEDIATE};
    opt_choice("XC3_VK_PRESENT", UI_MENU_PRESENT, present, 3, UI_MENU_PRESENT_DESC, present_note());
    row_gpu();
    static const UiTextId perf[] = {UI_MENU_PERF_OFF, UI_MENU_PERF_FPS, UI_MENU_PERF_FULL};
    opt_choice("XC3_PERF_OVERLAY", UI_MENU_PERF_OVERLAY, perf, 3, UI_MENU_PERF_OVERLAY_DESC);
    opt_group(UI_MENU_GRAPHICS);
    row_output_res();
    row_render_scale();
    static const UiTextId dyn[] = {UI_MENU_OFF, UI_MENU_ON};
    opt_choice("XC3_DYNAMIC_RES", UI_MENU_DYNAMIC_RES, dyn, 2, UI_MENU_DYNAMIC_RES_DESC);
    static const UiTextId up[] = {UI_MENU_UPSCALER_FSR, UI_MENU_UPSCALER_BILINEAR, UI_MENU_UPSCALER_FSR3,
                                  UI_MENU_UPSCALER_DLSS, UI_MENU_UPSCALER_DLAA};
    opt_choice("XC3_UPSCALER", UI_MENU_UPSCALER, up, 5, UI_MENU_UPSCALER_DESC, upscaler_note());
    static const UiTextId fg[] = {UI_MENU_FRAME_GEN_OFF, UI_MENU_FRAME_GEN_DLSS, UI_MENU_FRAME_GEN_FSR};
    opt_choice("XC3_FRAME_GEN", UI_MENU_FRAME_GEN, fg, 3, UI_MENU_FRAME_GEN_DESC);
    if (!strcmp(cfg_value("XC3_FRAME_GEN"), "dlss")) {   // vk_sl.cpp vk_sl_fg_present
        static const char *const mv[] = {"2", "3", "4", "5", "6"};
        static const char *const mn[] = {"2x", "3x", "4x", "5x", "6x"};
        opt_choice_list("XC3_FRAME_GEN_MULTI", UI_MENU_FRAME_GEN_MULTI, mv, mn, 5, UI_MENU_FRAME_GEN_MULTI_DESC);
    }
    static const UiTextId fit[] = {UI_MENU_PICTURE_FIT_KEEP, UI_MENU_PICTURE_FIT_STRETCH};
    opt_choice("XC3_PICTURE_FIT", UI_MENU_PICTURE_FIT, fit, 2, UI_MENU_PICTURE_FIT_DESC);
    opt_slider("XC3_SHARPNESS", UI_MENU_SHARPNESS, 0, 100, UI_MENU_SHARPNESS_DESC, 5, "%.0f %%");
    row_dlss_preset();
    static const UiTextId reflex[] = {UI_MENU_OFF, UI_MENU_ON, UI_MENU_REFLEX_BOOST};
    opt_choice("XC3_REFLEX", UI_MENU_REFLEX, reflex, 3, UI_MENU_REFLEX_DESC);
    row_hdr();
    opt_end();
}

static void tab_game(float scale) {
    opt_begin("##game", scale);
    row_fps_limit();
    opt_toggle("XC3_FRAME_QUEUE", UI_MENU_FRAME_QUEUE, UI_MENU_FRAME_QUEUE_DESC);
    static const UiTextId cut[] = {UI_MENU_CUTSCENE_30, UI_MENU_CUTSCENE_MIXED, UI_MENU_CUTSCENE_LIMIT};
    opt_choice("XC3_CUTSCENE_30", UI_MENU_CUTSCENE_FPS, cut, 3, UI_MENU_CUTSCENE_FPS_DESC);
    row_game_lang();
    static const UiTextId mode[] = {UI_MENU_MODE_DOCKED, UI_MENU_MODE_HANDHELD};
    opt_choice("XC3_OPERATION_MODE", UI_MENU_OPERATION_MODE, mode, 2, UI_MENU_OPERATION_MODE_DESC);
    opt_toggle("XC3_MOD_ARCHIVE", UI_MENU_MOD_ARCHIVE, UI_MENU_MOD_ARCHIVE_DESC);
    opt_end();
}

static void tab_sound(float scale) {
    opt_begin("##sound", scale);
    opt_slider("XC3_VOLUME", UI_MENU_VOLUME, 0, 100, UI_MENU_VOLUME_DESC, 5, "%.0f %%");
    opt_end();
}

// "in use: Xbox" under the layout when it is Automatic and a gamepad is connected; NULL otherwise.
static const char *pad_layout_note(void) {
    int got = input_pad_layout();
    if (got < 0 || strcmp(cfg_value("XC3_PAD_LAYOUT"), "auto")) return nullptr;
    static char note[96];
    snprintf(note, sizeof note, menu_text(UI_MENU_PAD_LAYOUT_IN_USE),
             menu_text(got == PAD_LAYOUT_XBOX ? UI_MENU_PAD_LAYOUT_XBOX : UI_MENU_PAD_LAYOUT_NINTENDO));
    return note;
}

static void tab_controls(float scale) {
    opt_begin("##controls", scale);
    static const UiTextId layout[] = {UI_MENU_PAD_LAYOUT_AUTO, UI_MENU_PAD_LAYOUT_NINTENDO, UI_MENU_PAD_LAYOUT_XBOX};
    opt_choice("XC3_PAD_LAYOUT", UI_MENU_PAD_LAYOUT, layout, 3, UI_MENU_PAD_LAYOUT_DESC, pad_layout_note());
    static const char *const pad_v[] = {"0", "1", "2", "3", "4", "5", "6", "7", "8"};
    const char *pad_n[] = {menu_text(UI_MENU_AUTO), "1", "2", "3", "4", "5", "6", "7", "8"};
    opt_choice_list("XC3_PAD_NUMBER", UI_MENU_PAD_NUMBER, pad_v, pad_n, 9, UI_MENU_PAD_NUMBER_DESC);
    static const UiTextId prompts[] = {UI_MENU_PROMPTS_AUTO, UI_MENU_PROMPTS_SWITCH, UI_MENU_PROMPTS_XBOX,
                                       UI_MENU_PROMPTS_PLAYSTATION};
    opt_choice("XC3_PROMPTS", UI_MENU_PROMPTS, prompts, 4, UI_MENU_PROMPTS_DESC);
    opt_toggle("XC3_MOTION", UI_MENU_MOTION, UI_MENU_MOTION_DESC);
    opt_slider("XC3_RUMBLE_STRENGTH", UI_MENU_RUMBLE_STRENGTH, 0, 300, UI_MENU_RUMBLE_STRENGTH_DESC, 10, "%.0f %%");
    opt_slider("XC3_RUMBLE_CURVE", UI_MENU_RUMBLE_CURVE, 0.2f, 1.5f, UI_MENU_RUMBLE_CURVE_DESC, 0.05f, "%.2f");
    opt_toggle("XC3_RUMBLE_TRIGGERS", UI_MENU_RUMBLE_TRIGGERS, UI_MENU_RUMBLE_TRIGGERS_DESC);
    opt_slider("XC3_MOUSE_SENS", UI_MENU_MOUSE_SENS, 0, 10, UI_MENU_MOUSE_SENS_DESC, 0.1f, "%.1f");
    static const UiTextId kbm[] = {UI_MENU_KBM_CLASSIC, UI_MENU_KBM_MMO};
    opt_choice("XC3_KBM_STYLE", UI_MENU_KBM_STYLE, kbm, 2, UI_MENU_KBM_STYLE_DESC);
    binds_rows(scale);
    opt_end();
    binds_after_page();
}

static void tab_menu(float scale) {
    opt_begin("##menu", scale);
    static const UiTextId langs[] = {UI_MENU_MENU_LANG_AUTO, UI_MENU_LANGNAME_EN, UI_MENU_LANGNAME_RU,
                                     UI_MENU_LANGNAME_PT_BR};
    opt_choice("XC3_MENU_LANG", UI_MENU_MENU_LANG, langs, 4, UI_MENU_MENU_LANG_DESC);
    opt_end();
}

// ---- Online: the relay, an invitation or trade waiting for an answer, the party's characters and the players online
// (mp_client.c). Every row is a button; names and characters show as its value.
static void format_member_line(const MpParty &p, int i, char *out, size_t n) {
    char tags[96] = "";
    size_t len = 0;
    auto add = [&](UiTextId id) {
        int w = snprintf(tags + len, sizeof tags - len, "%s%s", len ? ", " : "", menu_text(id));
        if (w > 0 && len + (size_t)w < sizeof tags) len += (size_t)w;
    };
    if (i == 0) add(UI_MENU_MP_LEADER_TAG);
    if (mp_party_pick(&p, i, 0) < 0) add(UI_MENU_MP_WATCHING_TAG);
    if (p.m[i].busy) add(UI_MENU_MP_BATTLE_TAG);
    if (len) snprintf(out, n, "%s (%s)", p.m[i].name, tags);
    else snprintf(out, n, "%s", p.m[i].name);
}

static void tab_online(float scale) {
    static int give_slot = -1;
    static char sent_msg[128];
    static uint64_t sent_until;
    static bool form_init;
    static char form_name[MP_NAME], form_server[128], form_port[16], form_pass[MP_NAME];
    static bool form_host;
    if (!form_init) {
        form_init = true;
        snprintf(form_name, sizeof form_name, "%s", cfg_value("XC3_MP_NAME"));
        snprintf(form_server, sizeof form_server, "%s", cfg_value("XC3_MP_SERVER"));
        int p0 = cfg_int("XC3_MP_PORT");
        snprintf(form_port, sizeof form_port, "%d", p0 > 0 && p0 <= 65535 ? p0 : MP_PORT);
        snprintf(form_pass, sizeof form_pass, "%s", cfg_value("XC3_MP_PASSWORD"));
        form_host = cfg_bool("XC3_MP_HOST") != 0;
    }
    auto set_sent = [&](UiTextId fmt, const char *who) {
        snprintf(sent_msg, sizeof sent_msg, menu_text(fmt), who);
        sent_until = plat_now_ns() + 4000000000ull;
    };
    MpStatus v;
    mp_client_status(&v);
    opt_begin("##online", scale);
    if (!v.link || v.link == MP_LINK_REJECTED) {
        if (v.link == MP_LINK_REJECTED) {
            opt_button("##mp_link", UI_MENU_MP_LINK, UI_MENU_MP_LINK_DESC, menu_text(UI_MENU_MP_REJECTED));
            if (*v.note && opt_button("##mp_note", UI_MENU_MP_NOTE, UI_MENU_MP_NOTE_DESC, v.note)) mp_client_dismiss_note();
            opt_text(UI_MENU_MP_REJECTED_HINT, true);
        } else {
            opt_text(UI_MENU_MP_OFF);
            if (*v.note && opt_button("##mp_note", UI_MENU_MP_NOTE, UI_MENU_MP_NOTE_DESC, v.note)) mp_client_dismiss_note();
        }
        opt_group(UI_MENU_MP_CONNECT_GROUP);
        opt_input("##mp_name", UI_MENU_MP_NAME, UI_MENU_MP_NAME_DESC, form_name, sizeof form_name, "Noah");
        if (opt_button("##mp_mode", UI_MENU_MP_MODE, UI_MENU_MP_MODE_DESC,
                       menu_text(form_host ? UI_MENU_MP_MODE_HOST : UI_MENU_MP_MODE_JOIN)))
            form_host = !form_host;
        if (!form_host)
            opt_input("##mp_server", UI_MENU_MP_SERVER, UI_MENU_MP_SERVER_DESC, form_server, sizeof form_server, "127.0.0.1");
        opt_input("##mp_port", UI_MENU_MP_PORT, UI_MENU_MP_PORT_DESC, form_port, sizeof form_port, "24873");
        opt_input("##mp_pass", UI_MENU_MP_PASSWORD, UI_MENU_MP_PASSWORD_DESC, form_pass, sizeof form_pass, "", true);
        char *end;
        long port = form_port[0] ? strtol(form_port, &end, 10) : MP_PORT;
        if (form_port[0] && (*end || port < 1 || port > 65535)) opt_disable_next(UI_MENU_MP_PORT_RANGE);
        if (opt_button("##mp_connect", form_host ? UI_MENU_MP_HOST_BTN : UI_MENU_MP_CONNECT_BTN,
                       form_host ? UI_MENU_MP_HOST_BTN_DESC : UI_MENU_MP_CONNECT_BTN_DESC) &&
            mp_client_connect(form_name, form_server, static_cast<uint16_t>(port), form_pass, form_host)) {
            snprintf(form_port, sizeof form_port, "%ld", port);
            cfg_set("XC3_MP_NAME", form_name);
            cfg_set("XC3_MP_SERVER", form_server);
            cfg_set("XC3_MP_PORT", form_port);
            cfg_set("XC3_MP_PASSWORD", form_pass);
            cfg_set("XC3_MP_HOST", form_host ? "1" : "0");
            opt_save_soon();
        }
        opt_end();
        return;
    }
    const char *me = v.name;
    char line[192];
    if (*v.invited_by) {
        if (v.busy) opt_disable_next(UI_MENU_MP_IN_BATTLE);
        if (opt_button("##mp_accept", UI_MENU_MP_INVITED, UI_MENU_MP_INVITED_DESC, v.invited_by)) {
            mp_client_send_name(MP_ACCEPT, v.invited_by);
            sent_until = 0;
        }
        if (opt_button("##mp_decline", UI_MENU_MP_DECLINE, UI_MENU_MP_DECLINE_DESC)) {
            mp_client_send_name(MP_INVITED, v.invited_by);
            sent_until = 0;
        }
    }
    const MpParty &p = v.party;
    int mine = p.n ? mp_party_find(&p, me) : -1;
    bool in_battle = (mine >= 0 && p.m[mine].busy) || mp_game_in_party_battle();
    if (*v.offer_from && p.n) {
        int from_i = mp_party_find(&p, v.offer_from);
        if (v.offer_give >= 0)
            snprintf(line, sizeof line, menu_text(UI_MENU_MP_OFFER_FMT_BACK), v.offer_from,
                     mp_char_name(p.mode, v.offer_want), mp_char_name(p.mode, v.offer_give));
        else
            snprintf(line, sizeof line, menu_text(UI_MENU_MP_OFFER_FMT), v.offer_from, mp_char_name(p.mode, v.offer_want));
        if (in_battle || (from_i >= 0 && p.m[from_i].busy)) opt_disable_next(UI_MENU_MP_IN_BATTLE);
        if (opt_button("##mp_offer", UI_MENU_MP_OFFER, UI_MENU_MP_OFFER_DESC, line)) {
            mp_client_send_trade(MP_TRADE_OK, v.offer_from, v.offer_want, v.offer_give);
            sent_until = 0;
        }
        if (opt_button("##mp_refuse", UI_MENU_MP_OFFER_DECLINE, UI_MENU_MP_OFFER_DECLINE_DESC)) {
            mp_client_send_trade(MP_OFFER, v.offer_from, v.offer_want, v.offer_give);
            sent_until = 0;
        }
    }
    if (v.link == MP_LINK_UP) snprintf(line, sizeof line, menu_text(UI_MENU_MP_UP), me);
    else snprintf(line, sizeof line, "%s", menu_text(UI_MENU_MP_TRYING));
    opt_button("##mp_link", UI_MENU_MP_LINK, UI_MENU_MP_LINK_DESC, line);
    if (opt_button("##mp_disc", UI_MENU_MP_DISCONNECT, UI_MENU_MP_DISCONNECT_DESC)) {
        mp_client_disconnect();
        sent_until = 0;
        opt_end();
        return;
    }
    if (*v.note) {
        if (opt_button("##mp_note", UI_MENU_MP_NOTE, UI_MENU_MP_NOTE_DESC, v.note)) mp_client_dismiss_note();
    }
    else if (sent_msg[0] && plat_now_ns() < sent_until) opt_button("##mp_sent", UI_MENU_MP_NOTE, UI_MENU_MP_NOTE_DESC, sent_msg);
    static const UiTextId wipe[] = {UI_MENU_MP_WIPE_OWN, UI_MENU_MP_WIPE_LEADER};
    opt_choice("XC3_MP_WIPE", UI_MENU_MP_WIPE, wipe, 2, UI_MENU_MP_WIPE_DESC);
    if (mine >= 0) {
        int nc = mp_chars(p.mode);
        if (give_slot >= nc || (give_slot >= 0 && p.owner[give_slot] != mine)) give_slot = -1;
        opt_group(UI_MENU_MP_PARTY);
        MpSwitch last;
        if (mp_game_last_swap(&last) && last.mode == p.mode && last.was >= 0 && last.was < nc && last.now >= 0 &&
            last.now < nc && p.owner[last.now] == mine && p.owner[last.was] >= 0 && p.owner[last.was] != mine &&
            (p.m[mine].has >> last.was & 1) && (p.m[p.owner[last.was]].has >> last.now & 1)) {
            int holder = p.owner[last.was];
            snprintf(line, sizeof line, menu_text(UI_MENU_MP_SWAP_FMT), mp_char_name(p.mode, last.now),
                     mp_char_name(p.mode, last.was), p.m[holder].name);
            if (in_battle || p.m[holder].busy) opt_disable_next(UI_MENU_MP_IN_BATTLE);
            if (opt_button("##mp_swap", UI_MENU_MP_SWAP, UI_MENU_MP_SWAP_DESC, line)) {
                mp_client_send_trade(MP_TRADE, nullptr, last.was, last.now);
                set_sent(UI_MENU_MP_TRADE_SENT, p.m[holder].name);
            }
        }
        for (int i = 0; i < p.n; i++) {
            char id[MP_NAME + 8];
            snprintf(id, sizeof id, "##mp_m_%s", p.m[i].name);
            format_member_line(p, i, line, sizeof line);
            opt_button(id, UI_MENU_MP_MEMBER, UI_MENU_MP_MEMBER_DESC, line);
        }
        int my_count = mp_party_count(&p, mine);
        bool has_others = false;
        for (int c = 0; c < nc; c++)
            if (p.owner[c] >= 0 && p.owner[c] != mine) has_others = true;
        if (my_count > 0 && has_others) {
            const char *gval = give_slot >= 0 ? mp_char_name(p.mode, give_slot) : menu_text(UI_MENU_MP_GIVE_NONE);
            if (opt_button("##mp_give", UI_MENU_MP_GIVE, UI_MENU_MP_GIVE_DESC, gval)) {
                int next = -1;
                for (int c = give_slot + 1; c < nc; c++)
                    if (p.owner[c] == mine) { next = c; break; }
                give_slot = next;
            }
        }
        for (int c = 0; c < nc; c++) {
            char id[16];
            snprintf(id, sizeof id, "##mp_c%d", c);
            if (p.owner[c] < 0) continue;   // no member's save has this character yet
            if (p.owner[c] == mine) {
                opt_button(id, UI_MENU_MP_YOURS, UI_MENU_MP_YOURS_DESC, mp_char_name(p.mode, c));
                continue;
            }
            snprintf(line, sizeof line, "%s (%s)", mp_char_name(p.mode, c), p.m[p.owner[c]].name);
            if (in_battle || p.m[p.owner[c]].busy) opt_disable_next(UI_MENU_MP_IN_BATTLE);
            else if (!(p.m[mine].has & (1u << c)) || (give_slot >= 0 && !(p.m[p.owner[c]].has & (1u << give_slot)))) opt_disable_next(UI_MENU_MP_TRADE_LOCKED);
            if (opt_button(id, UI_MENU_MP_ASK, UI_MENU_MP_ASK_DESC, line)) {
                mp_client_send_trade(MP_TRADE, nullptr, c, give_slot);
                set_sent(UI_MENU_MP_TRADE_SENT, p.m[p.owner[c]].name);
            }
        }
        char leader[MP_NAME];
        if (mp_game_can_follow(leader) && opt_button("##mp_follow", UI_MENU_MP_FOLLOW, UI_MENU_MP_FOLLOW_DESC, leader))
            mp_game_follow();
        if ((!my_count || mp_game_spectating()) && opt_button("##mp_watch", UI_MENU_MP_WATCH, UI_MENU_MP_WATCH_DESC))
            mp_game_watch();
        if (in_battle) opt_disable_next(UI_MENU_MP_IN_BATTLE);
        if (opt_button("##mp_leave", UI_MENU_MP_LEAVE, UI_MENU_MP_LEAVE_DESC)) {
            mp_client_send(MP_LEAVE, nullptr);
            sent_until = 0;
        }
    }
    if (v.link == MP_LINK_UP) {
        opt_group(UI_MENU_MP_PLAYERS);
        int others = 0;
        for (int i = 0; i < v.online_n; i++) {
            const char *name = v.online[i].name;
            if (mp_name_eq(name, me) || (mine >= 0 && mp_party_find(&p, name) >= 0)) continue;
            char id[MP_NAME + 8];
            snprintf(id, sizeof id, "##mp_p_%s", name);
            others++;
            bool can = !v.online[i].in_party && mine <= 0 && p.n < MP_PLAYERS && v.online[i].mode == v.mode;
            if (can && opt_button(id, UI_MENU_MP_INVITE, UI_MENU_MP_INVITE_DESC, name)) {
                mp_client_send_name(MP_INVITE, name);
                set_sent(UI_MENU_MP_INVITE_SENT, name);
            }
            if (!can) {
                if (v.online[i].in_party) snprintf(line, sizeof line, menu_text(UI_MENU_MP_IN_PARTY), name);
                opt_button(id, UI_MENU_MP_PLAYER, UI_MENU_MP_PLAYER_DESC, v.online[i].in_party ? line : name);
            }
        }
        if (!others) opt_text(UI_MENU_MP_NOBODY);
    }
    opt_end();
}

// ---- Advanced: the testing and troubleshooting keys, the bug report helpers and the reset of every setting
static bool g_modal;   // the reset confirmation is open: B and Esc close it, not the menu; L / R stay on the page

// A thread count with no fixed default: Automatic (unset), then the common counts.
static void row_threads(const char *key, UiTextId label, UiTextId desc) {
    static const char *const vals[] = {"", "1", "2", "4", "6", "8", "12", "16", "24", "32", "48", "64"};
    enum { N = sizeof vals / sizeof *vals };
    const char *names[N];
    names[0] = menu_text(UI_MENU_AUTO);
    for (int i = 1; i < N; i++) names[i] = vals[i];
    opt_choice_list(key, label, vals, names, N, desc);
}

// A free-text key shown as Off (unset) / On (value set): On writes on_value, any set value reads as On.
static void row_set_or_not(const char *key, UiTextId label, UiTextId desc, const char *on_value) {
    const char *vals[] = {"", on_value}, *names[] = {menu_text(UI_MENU_OFF), menu_text(UI_MENU_ON)};
    opt_choice_list(key, label, vals, names, 2, desc, *cfg_value(key) ? 1 : 0);
}

static bool validation_layer_present(void) {
    static int have = -1;
    if (have < 0) {
        uint32_t n = 0;
        vkEnumerateInstanceLayerProperties(&n, nullptr);
        VkLayerProperties *l = (VkLayerProperties *)calloc(n ? n : 1, sizeof *l);
        if (l && vkEnumerateInstanceLayerProperties(&n, l) >= 0)
            for (uint32_t i = 0; i < n && have <= 0; i++) have = !strcmp(l[i].layerName, "VK_LAYER_KHRONOS_validation");
        free(l);
        if (have < 0) have = 0;
    }
    return have != 0;
}

// Every setting the menu shows back to its default (keeping the environment's keys and multiplayer connection setup).
static void reset_all(void) {
    const char *keys[128];
    int n = 0;
    for (int i = 0; n < 128; i++) {
        const CfgMeta *m = cfg_meta_at(i);
        if (!m) break;
        if (!strcmp(m->key, "MP_NAME") || !strcmp(m->key, "MP_SERVER") || !strcmp(m->key, "MP_PORT") ||
            !strcmp(m->key, "MP_PASSWORD") || !strcmp(m->key, "MP_HOST")) continue;
        keys[n++] = m->key;
    }
    int done = cfg_reset(keys, n);
    opt_save_soon();
    rt_log("menu: reset %d settings to their defaults", done);
}

// A button's result shown in its value for a few seconds: 1 done (done_text), -1 failed.
struct ActionNote { uint64_t until; int result; };

static const char *action_value(const ActionNote &a, UiTextId done_text) {
    if (!a.result || plat_now_ns() > a.until) return "";
    return menu_text(a.result > 0 ? done_text : UI_MENU_ACTION_FAILED);
}

static void action_done(ActionNote &a, bool ok) { a = {plat_now_ns() + 3000000000ull, ok ? 1 : -1}; }

static void tab_advanced(float scale) {
    static ActionNote copy_note, log_note;
    opt_begin("##advanced", scale);
    opt_text(UI_MENU_ADV_WARNING, true);

    opt_group(UI_MENU_GROUP_SCHED);
    static const UiTextId preempt[] = {UI_MENU_PREEMPT_OFF, UI_MENU_PREEMPT_ON, UI_MENU_PREEMPT_INHERIT};   // 0|1|2
    opt_choice("XC3_ASYNC_PREEMPT", UI_MENU_ASYNC_PREEMPT, preempt, 3, UI_MENU_ASYNC_PREEMPT_DESC);
    opt_toggle("XC3_REPLAY_ASYNC", UI_MENU_REPLAY_ASYNC, UI_MENU_REPLAY_ASYNC_DESC);
    opt_toggle("XC3_FREE_CORES", UI_MENU_FREE_CORES, UI_MENU_FREE_CORES_DESC);
    opt_toggle("XC3_TIMER_1MS", UI_MENU_TIMER_1MS, UI_MENU_TIMER_1MS_DESC);

    opt_group(UI_MENU_GROUP_SHADERS);
    static const UiTextId wait[] = {UI_MENU_PIPE_WAIT_DEFAULT, UI_MENU_PIPE_WAIT_DRAW};
    opt_choice("XC3_PIPE_WAIT", UI_MENU_PIPE_WAIT, wait, 2, UI_MENU_PIPE_WAIT_DESC);
    static const UiTextId skip[] = {UI_MENU_PIPE_SKIP_STRICT, UI_MENU_PIPE_SKIP_ANY, UI_MENU_PIPE_SKIP_FULLSCREEN};
    opt_choice("XC3_PIPE_SKIP", UI_MENU_PIPE_SKIP, skip, 3, UI_MENU_PIPE_SKIP_DESC);
    opt_toggle("XC3_LIB_PREBUILD", UI_MENU_LIB_PREBUILD, UI_MENU_LIB_PREBUILD_DESC);
    row_threads("XC3_LIB_PREBUILD_THREADS", UI_MENU_LIB_PREBUILD_THREADS, UI_MENU_LIB_PREBUILD_THREADS_DESC);
    opt_toggle("XC3_PIPE_PREBUILD", UI_MENU_PIPE_PREBUILD, UI_MENU_PIPE_PREBUILD_DESC);
    row_threads("XC3_PREWARM_XLATE", UI_MENU_PREWARM_XLATE, UI_MENU_PREWARM_XLATE_DESC);
    opt_toggle("XC3_GPL", UI_MENU_GPL, UI_MENU_GPL_DESC);

    opt_group(UI_MENU_GROUP_TEXMEM);
    static const UiTextId astc[] = {UI_MENU_ASTC_AUTO, UI_MENU_ASTC_GPU, UI_MENU_ASTC_NATIVE, UI_MENU_ASTC_CPU};
    opt_choice("XC3_ASTC", UI_MENU_ASTC, astc, 4, UI_MENU_ASTC_DESC);
    static const UiTextId mem[] = {UI_MENU_MEMORY_AUTO, UI_MENU_MEMORY_IMPORT, UI_MENU_MEMORY_MIRROR,
                                   UI_MENU_MEMORY_VERIFY};
    opt_choice("XC3_MEMORY", UI_MENU_MEMORY, mem, 4, UI_MENU_MEMORY_DESC);
    opt_toggle("XC3_TEX_ALIAS", UI_MENU_TEX_ALIAS, UI_MENU_TEX_ALIAS_DESC);

    opt_group(UI_MENU_GROUP_FIXES);
    opt_toggle("XC3_LOD_GUARD", UI_MENU_LOD_GUARD, UI_MENU_LOD_GUARD_DESC);
    opt_toggle("XC3_FIX_C0", UI_MENU_FIX_C0, UI_MENU_FIX_C0_DESC);
    opt_toggle("XC3_FIX_ZERO", UI_MENU_FIX_ZERO, UI_MENU_FIX_ZERO_DESC);
    opt_toggle("XC3_BIND_SKIP", UI_MENU_BIND_SKIP, UI_MENU_BIND_SKIP_DESC);
    opt_toggle("XC3_SHADER_MEMO", UI_MENU_SHADER_MEMO, UI_MENU_SHADER_MEMO_DESC);
    opt_toggle("XC3_PIPE_MEMO", UI_MENU_PIPE_MEMO, UI_MENU_PIPE_MEMO_DESC);
    opt_toggle("XC3_TEX_MEMO", UI_MENU_TEX_MEMO, UI_MENU_TEX_MEMO_DESC);
    opt_toggle("XC3_DESC_TEMPLATE", UI_MENU_DESC_TEMPLATE, UI_MENU_DESC_TEMPLATE_DESC);
    opt_toggle("XC3_PUSH_SKIP", UI_MENU_PUSH_SKIP, UI_MENU_PUSH_SKIP_DESC);
    opt_slider("XC3_SPLIT_DRAWS", UI_MENU_SPLIT_DRAWS, 0, 1000, UI_MENU_SPLIT_DRAWS_DESC, 8, "%.0f");

    opt_group(UI_MENU_GROUP_VULKAN);
    if (!validation_layer_present() && !cfg_bool("XC3_VK_VALIDATION")) opt_disable_next(UI_MENU_VK_VALIDATION_MISSING);
    opt_toggle("XC3_VK_VALIDATION", UI_MENU_VK_VALIDATION, UI_MENU_VK_VALIDATION_DESC);
    static const UiTextId dyn[] = {UI_MENU_AUTO, UI_MENU_OFF, UI_MENU_ON};   // unset, 0, 1
    opt_choice("XC3_VK_DYN_VERTEX", UI_MENU_VK_DYN_VERTEX, dyn, 3, UI_MENU_VK_DYN_VERTEX_DESC);
    opt_choice("XC3_VK_DYN_A2C", UI_MENU_VK_DYN_A2C, dyn, 3, UI_MENU_VK_DYN_A2C_DESC);
    opt_toggle("XC3_VK_SUBGROUP_PIN", UI_MENU_VK_SUBGROUP_PIN, UI_MENU_VK_SUBGROUP_PIN_DESC);

    opt_group(UI_MENU_GROUP_DIAG);
    row_set_or_not("XC3_TRACE", UI_MENU_TRACE, UI_MENU_TRACE_DESC, "perf");
    opt_toggle("XC3_FLIGHT", UI_MENU_FLIGHT, UI_MENU_FLIGHT_DESC);
    opt_slider("XC3_FLIGHT_SPIKE_MS", UI_MENU_FLIGHT_SPIKE_MS, 20, 1000, UI_MENU_FLIGHT_SPIKE_MS_DESC, 10, "%.0f");
    static char rec_path[600];   // the recording goes beside the log
    if (!rec_path[0]) {
        char dir[512];
        snprintf(rec_path, sizeof rec_path, "%s/input-record.txt", sysinfo_log_folder(dir, sizeof dir) ? dir : ".");
    }
    row_set_or_not("XC3_INPUT_RECORD", UI_MENU_INPUT_RECORD, UI_MENU_INPUT_RECORD_DESC, rec_path);
    if (opt_button("##open_log", UI_MENU_OPEN_LOG, UI_MENU_OPEN_LOG_DESC, action_value(log_note, UI_MENU_OPEN_LOG))) {
        char dir[512];
        bool ok = sysinfo_log_folder(dir, sizeof dir) && plat_open_folder(dir);
        if (!ok) action_done(log_note, false);   // success shows as the opened folder
    }
    if (opt_button("##copy_info", UI_MENU_COPY_INFO, UI_MENU_COPY_INFO_DESC,
                   action_value(copy_note, UI_MENU_COPY_INFO_DONE))) {
        static char text[16384];
        action_done(copy_note, sysinfo_text(text, sizeof text) > 0 && plat_clipboard_set(text));
    }
    bool ask = opt_button("##reset", UI_MENU_RESET, UI_MENU_RESET_DESC);
    opt_end();
    if (ask) ImGui::OpenPopup("##reset_confirm");   // at the level BeginPopupModal looks it up

    // the confirmation, over the menu; Cancel has the cursor first
    g_modal = false;
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("##reset_confirm", nullptr,
                               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) {
        g_modal = true;
        ImGui::TextUnformatted(menu_text(UI_MENU_RESET_CONFIRM));
        ImGui::Spacing();
        const char *yes = menu_text(UI_MENU_RESET_YES), *no = menu_text(UI_MENU_RESET_NO);
        const ImGuiStyle &st = ImGui::GetStyle();
        float bw = fmaxf(ImGui::CalcTextSize(yes).x, ImGui::CalcTextSize(no).x) + st.FramePadding.x * 4;
        bool close = false;
        if (ImGui::Button(no, ImVec2(bw, 0))) close = true;
        if (ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
        ImGui::SameLine();
        if (ImGui::Button(yes, ImVec2(bw, 0))) {
            reset_all();
            close = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
            close = true;
        if (close) {
            ImGui::CloseCurrentPopup();
            opt_focus_key("##reset");   // back on the row it came from
        }
        ImGui::EndPopup();
    }
}

static const UiTextId kTabNames[TAB_COUNT] = {UI_MENU_TAB_SCREEN, UI_MENU_TAB_GAME, UI_MENU_TAB_SOUND,
                                              UI_MENU_TAB_CONTROLS, UI_MENU_TAB_MENU, UI_MENU_TAB_ONLINE,
                                              UI_MENU_TAB_ADVANCED};
static int g_tab;               // the tab shown
static int g_tab_request = -1;  // select this tab at the next layout; -1 none
static int g_focus_page = -1;   // this tab's first row takes the cursor once it is shown; -1 none

// ---- the window: title, tabs (L / R or Q / E switch), the page, and the bottom row with "Continue" and "Quit game".
// B on the gamepad and Esc close it.
static void layout_menu(uint32_t w, uint32_t h, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), ImVec2((float)w, (float)h), IM_COL32(0, 0, 0, 120));
    float ww = fminf(w * 0.88f, 1400 * scale), wh = fminf(h * 0.86f, 820 * scale);
    ImGui::SetNextWindowPos(ImVec2(w * 0.5f, h * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(ww, wh), ImGuiCond_Always);
    ImGui::Begin("##menu", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                        ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextColored(ImVec4(0.35f, 0.86f, 0.96f, 1), "%s", menu_text(UI_MENU_TITLE));
    // the port version and the game update, right-aligned on the title line: what a bug report needs first
    char game[16], version[96];
    if (*rt_game_name) snprintf(game, sizeof game, "%s", rt_game_name);
    else snprintf(game, sizeof game, "%d.%d.%d", rt_game_version / 100, rt_game_version / 10 % 10, rt_game_version % 10);
    snprintf(version, sizeof version, menu_text(UI_MENU_VERSION), rt_port_version, game);
    ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - ImGui::CalcTextSize(version).x);
    ImGui::TextDisabled("%s", version);

    bool typing = ImGui::GetIO().WantTextInput;
    int step = g_modal || binds_modal() || typing                                                        ? 0
             : ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
             : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1
                                                                                                         : 0;
    if (step) g_tab_request = (g_tab + step + TAB_COUNT) % TAB_COUNT;
    if (g_tab_request >= 0) g_focus_page = g_tab_request;   // the new page's first row takes the cursor

    const ImGuiStyle &st = ImGui::GetStyle();
    float bottom = ImGui::GetFrameHeight() + st.ItemSpacing.y * 2;
    if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTabListScrollingButtons)) {
        for (int k = 0; k < TAB_COUNT; k++) {
            char label[128];
            snprintf(label, sizeof label, "  %s  ###tab%d", menu_text(kTabNames[k]), k);   // the id stays per language
            if (!ImGui::BeginTabItem(label, nullptr, g_tab_request == k ? ImGuiTabItemFlags_SetSelected : 0)) continue;
            g_tab = k;
            if (g_focus_page == k && !ImGui::IsWindowAppearing()) {   // opening restores tab focus on the next frame
                opt_focus_first();
                g_focus_page = -1;
            }
            ImGui::Spacing();
            // the page's rows are a NavFlattened child of this window itself: ImGui clips the items of a direct child
            // only, so behind a second child level the rows scrolled out above the tabs won D-pad moves from the
            // buttons and the tabs (up from "Continue" went to the tabs, down from the tabs to "Continue")
            opt_reserve_bottom(bottom);
            switch (k) {
            case TAB_SCREEN: tab_screen(scale); break;
            case TAB_GAME: tab_game(scale); break;
            case TAB_SOUND: tab_sound(scale); break;
            case TAB_CONTROLS: tab_controls(scale); break;
            case TAB_MENU: tab_menu(scale); break;
            case TAB_ONLINE: tab_online(scale); break;
            case TAB_ADVANCED: tab_advanced(scale); break;
            }
            ImGui::EndTabItem();
        }
        g_tab_request = -1;
        ImGui::EndTabBar();
    }

    // bottom row: the save status on the left, the two buttons on the right
    ImGui::Spacing();
    float y = ImGui::GetCursorPosY();
    if (!cfg_last_save_ok()) {   // stays until a save succeeds; the settings hold for the session
        ImGui::SetCursorPosY(y + st.FramePadding.y);
        ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.35f, 1), "%s", menu_text(UI_MENU_SAVE_FAILED));
    }
    const char *cont = menu_text(UI_MENU_CONTINUE), *quit = menu_text(UI_MENU_QUIT);
    float bw = fmaxf(ImGui::CalcTextSize(cont).x, ImGui::CalcTextSize(quit).x) + st.FramePadding.x * 4;
    ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - st.WindowPadding.x - bw * 2 - st.ItemSpacing.x, y));
    if (ImGui::Button(cont, ImVec2(bw, 0))) set_open(0);
    ImGui::SameLine();
    if (ImGui::Button(quit, ImVec2(bw, 0))) gfx_window_request_close();
    bool was_modal = g_modal || binds_modal() || typing;
    if (g_tab != TAB_ADVANCED) g_modal = false;
    if (!was_modal && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))
        set_open(0);
    ImGui::End();
}

static int g_save_pending;   // a changed setting still waits for its write to xc3.ini (opt_save_tick)

// ---- the performance overlay (XC3_PERF_OVERLAY), in the top right corner. "fps": the frame rate over the presents of
// the last half second. "full": a panel of perfmon.c's numbers, in the style of SavageWindRecomp's perf_overlay_draw
// (menu.mm): the machine's load and temperatures, the frame rate and frame times with a graph, the render thread's waits.
// Off, it costs a cfg_version load per present.
static unsigned g_perf_ver = ~0u;
static int g_perf_mode;                  // 0 off, 1 fps, 2 full
static std::atomic<int> g_perf_save;     // F10 changed the mode: xc3.ini is written on the present thread
static uint64_t g_perf_last_ns, g_perf_win_ns, g_perf_max_ns;
static int g_perf_frames;
static char g_perf_text[96];

static int perf_mode_of(const char *s) { return !strcmp(s, "full") ? 2 : !strcmp(s, "fps") ? 1 : 0; }

extern "C" void menu_perf_cycle(void) {
    static const char *const modes[] = {"off", "fps", "full"};
    cfg_set("XC3_PERF_OVERLAY", modes[(perf_mode_of(cfg_value("XC3_PERF_OVERLAY")) + 1) % 3]);
    g_perf_save.store(1);
}

// The device the game renders on, for perfmon's GPU counters (by LUID), NVML (by name) and ADL (by PCI bus, else
// name); once, before full mode.
static void perf_gpu_once(const MenuTarget *t) {
    static bool done;
    if (done) return;
    done = true;
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(t->phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = (VkExtensionProperties *)calloc(ne ? ne : 1, sizeof *ep);
    bool has_bus = false;
    if (ep && vkEnumerateDeviceExtensionProperties(t->phys, NULL, &ne, ep) >= 0)
        for (uint32_t i = 0; i < ne && !has_bus; i++) has_bus = !strcmp(ep[i].extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME);
    free(ep);
    VkPhysicalDevicePCIBusInfoPropertiesEXT bus = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT};
    VkPhysicalDeviceIDProperties id = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES, has_bus ? &bus : nullptr};
    VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
    vkGetPhysicalDeviceProperties2(t->phys, &p2);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(t->phys, &mp);
    uint64_t vram = 0;
    for (uint32_t h = 0; h < mp.memoryHeapCount; h++)
        if (mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) vram += mp.memoryHeaps[h].size;
    perfmon_set_gpu(p2.properties.deviceName, id.deviceLUIDValid ? id.deviceLUID : NULL, has_bus ? (int)bus.pciBus : -1,
                    (float)(vram >> 20));
}

static void perf_tick(uint64_t now, const MenuTarget *t) {
    if (cfg_version() != g_perf_ver) {
        g_perf_ver = cfg_version();
        int m = perf_mode_of(cfg_value("XC3_PERF_OVERLAY"));
        if (m != g_perf_mode) {
            g_perf_last_ns = 0, g_perf_text[0] = 0;
            if (m == 2) perf_gpu_once(t);
            perfmon_mode(m);
        }
        g_perf_mode = m;
    }
    if (g_perf_mode != 1) return;
    uint64_t d = now - g_perf_last_ns;
    if (!g_perf_last_ns || d > 2000000000ull) {   // first frame, or a stall the window should not average in
        g_perf_win_ns = g_perf_max_ns = 0;
        g_perf_frames = 0;
    } else {
        g_perf_win_ns += d;
        g_perf_frames++;
        if (d > g_perf_max_ns) g_perf_max_ns = d;
        if (g_perf_win_ns >= 500000000ull) {
            snprintf(g_perf_text, sizeof g_perf_text, menu_text(UI_PERF_LINE_FPS),   // frames on screen
                     g_perf_frames * 1e9 / g_perf_win_ns * vk_fg_shown_ratio());
            g_perf_win_ns = g_perf_max_ns = 0;
            g_perf_frames = 0;
        }
    }
    g_perf_last_ns = now;
}

// The panel keeps its width while the numbers change: every column is as wide as the widest text it can show, measured
// on samples of 8s (Roboto's digits share one width), and the numbers are right-aligned in it.
struct PerfCol { UiTextId fmt; float sample; };

static float perf_text_w(UiTextId fmt, float v) {
    char b[64];
    snprintf(b, sizeof b, menu_text(fmt), v);
    return ImGui::CalcTextSize(b).x;
}

// A fixed column as wide as the widest of the formats (with their samples) and labels given.
static void perf_column(const char *id, const PerfCol *cols, int n, const UiTextId *labels = nullptr, int nl = 0) {
    float w = ImGui::CalcTextSize(menu_text(UI_MENU_OV_NONE)).x;
    for (int i = 0; i < n; i++) w = fmaxf(w, perf_text_w(cols[i].fmt, cols[i].sample));
    for (int i = 0; i < nl; i++) w = fmaxf(w, ImGui::CalcTextSize(menu_text(labels[i])).x);
    ImGui::TableSetupColumn(id, ImGuiTableColumnFlags_WidthFixed, w);
}

static void perf_right(const char *s, bool dim) {
    float pad = ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(s).x;
    if (pad > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + pad);
    if (dim) ImGui::TextDisabled("%s", s);
    else ImGui::TextUnformatted(s);
}

// One cell of the full panel's table: fmt (a catalog format, one number) with v, or "-" when the machine gives none.
static void perf_cell(UiTextId fmt, float v) {
    ImGui::TableNextColumn();
    if (v < 0) return perf_right(menu_text(UI_MENU_OV_NONE), true);
    char b[64];
    snprintf(b, sizeof b, menu_text(fmt), v);
    perf_right(b, false);
}

static void perf_label(UiTextId label, const ImVec4 &c) {
    ImGui::TableNextColumn();
    ImGui::TextColored(c, "%s", menu_text(label));
}

static float perf_gb(float mb) { return mb < 0 ? -1 : mb / 1024; }

// The picture lines: the window, the game image the present shows and the 3D scene it holds (resolution.c), how the
// present scales the image to the window (gfx_present.c, the last present), the frame limit and the presentation mode
// in use, and frame generation: the generator running and the frames shown per drawn one (vk_fg_shown_ratio).
static void perf_picture(const MenuTarget *t, const ImVec4 &c) {
    unsigned out[2], scene[2];
    res_sizes(out, scene);
    char v[7][64];
    snprintf(v[0], sizeof v[0], menu_text(UI_MENU_OV_FMT_SIZE), t->width, t->height);
    snprintf(v[1], sizeof v[1], menu_text(UI_MENU_OV_FMT_SIZE), (unsigned)t->image_w, (unsigned)t->image_h);
    snprintf(v[2], sizeof v[2], menu_text(UI_MENU_OV_FMT_SCENE), scene[0], scene[1], scene[0] * 100.0 / out[0]);
    if (t->scaler == 2) {
        int s = cfg_int("XC3_SHARPNESS");
        snprintf(v[3], sizeof v[3], menu_text(UI_MENU_OV_FMT_FSR), s < 0 ? 0 : s > 100 ? 100 : s);
    } else {
        snprintf(v[3], sizeof v[3], "%s", menu_text(t->scaler ? UI_MENU_OV_SCALE_BILINEAR : UI_MENU_OV_SCALE_NONE));
    }
    double hz = frame_step_limit_hz();
    snprintf(v[4], sizeof v[4], "%s", menu_text(UI_MENU_OV_NONE));
    if (hz > 0) snprintf(v[4], sizeof v[4], menu_text(UI_MENU_OV_FPS), hz);
    const char *pm = present_name(gfx_window_present_mode());
    snprintf(v[5], sizeof v[5], "%s", pm ? pm : menu_text(UI_MENU_OV_NONE));
    const char *fg = vk_fg_status();
    if (fg) snprintf(v[6], sizeof v[6], "%s x%.1f", fg, vk_fg_shown_ratio());
    else snprintf(v[6], sizeof v[6], "%s", menu_text(UI_MENU_FRAME_GEN_OFF));
    static const UiTextId labels[7] = {UI_MENU_OV_WINDOW, UI_MENU_OV_OUTPUT, UI_MENU_OV_SCENE, UI_MENU_OV_SCALING,
                                       UI_MENU_OV_LIMIT, UI_MENU_OV_PRESENT, UI_MENU_FRAME_GEN};
    if (!ImGui::BeginTable("##perfp", 2, ImGuiTableFlags_SizingFixedFit)) return;
    float vw = 0;
    for (auto &s : v) vw = fmaxf(vw, ImGui::CalcTextSize(s).x);
    ImGui::TableSetupColumn("##p0", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("##p1", ImGuiTableColumnFlags_WidthFixed, vw);
    for (int i = 0; i < 7; i++) {
        perf_label(labels[i], c);
        ImGui::TableNextColumn();
        perf_right(v[i], false);
    }
    ImGui::EndTable();
}

static void perf_full_draw(const MenuTarget *t, float scale) {
    float w = (float)t->width;
    PerfStats s;
    perfmon_snapshot(&s);
    ImGui::SetNextWindowPos(ImVec2(w - 12 * scale, 12 * scale), ImGuiCond_Always, ImVec2(1, 0));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##perf", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    // under the menu while it is open (the settings stay readable), else over everything
    if (g_open.load(std::memory_order_relaxed)) ImGui::BringWindowToDisplayBack(ImGui::GetCurrentWindow());
    else ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    ImGui::SetWindowFontScale(0.72f);
    const ImVec4 gpu_c(0.55f, 0.83f, 0.31f, 1), cpu_c(0.18f, 0.59f, 0.80f, 1), ram_c(0.80f, 0.45f, 0.70f, 1),
        fps_c(0.95f, 0.95f, 0.95f, 1), wait_c(0.93f, 0.76f, 0.33f, 1), pic_c(0.62f, 0.70f, 0.95f, 1);
    if (ImGui::BeginTable("##perft", 4, ImGuiTableFlags_SizingFixedFit)) {
        static const UiTextId labels[] = {UI_MENU_OV_GPU, UI_MENU_OV_VRAM, UI_MENU_OV_CPU, UI_MENU_OV_RAM};
        static const PerfCol c0[] = {{UI_MENU_OV_FPS, 888}};
        static const PerfCol c1[] = {{UI_MENU_OV_FMT_PCT, 100}, {UI_MENU_OV_FMT_GB, 888.8f}, {UI_MENU_OV_FRAME_MS, 888.8f}};
        static const PerfCol c2[] = {{UI_MENU_OV_FMT_TEMP, 188}, {UI_MENU_OV_FMT_GB_OF, 888.8f}, {UI_MENU_OV_MAX_MS, 8888.8f}};
        static const PerfCol c3[] = {{UI_MENU_OV_FMT_POWER, 888}, {UI_MENU_OV_FMT_MHZ, 8888}, {UI_MENU_OV_GAME_PCT, 100},
                                     {UI_MENU_OV_GAME_GB, 888.8f}};
        perf_column("##c0", c0, 1, labels, 4);
        perf_column("##c1", c1, 3);
        perf_column("##c2", c2, 3);
        perf_column("##c3", c3, 4);
        perf_label(UI_MENU_OV_GPU, gpu_c);
        perf_cell(UI_MENU_OV_FMT_PCT, s.gpu_pct);
        perf_cell(UI_MENU_OV_FMT_TEMP, s.gpu_temp_c);
        perf_cell(UI_MENU_OV_FMT_POWER, s.gpu_power_w);
        perf_label(UI_MENU_OV_VRAM, gpu_c);
        perf_cell(UI_MENU_OV_FMT_GB, perf_gb(s.vram_used_mb));
        perf_cell(UI_MENU_OV_FMT_GB_OF, perf_gb(s.vram_total_mb));
        perf_cell(UI_MENU_OV_FMT_MHZ, s.gpu_clock_mhz);
        perf_label(UI_MENU_OV_CPU, cpu_c);
        perf_cell(UI_MENU_OV_FMT_PCT, s.cpu_total_pct);
        perf_cell(UI_MENU_OV_FMT_TEMP, s.cpu_temp_c);
        perf_cell(UI_MENU_OV_GAME_PCT, s.cpu_game_pct);
        perf_label(UI_MENU_OV_RAM, ram_c);
        perf_cell(UI_MENU_OV_FMT_GB, perf_gb(s.ram_used_mb));
        perf_cell(UI_MENU_OV_FMT_GB_OF, perf_gb(s.ram_total_mb));
        perf_cell(UI_MENU_OV_GAME_GB, perf_gb(s.ram_game_mb));
        ImGui::TableNextColumn();   // the frame row: no label, the rate in its place
        char b[64];
        snprintf(b, sizeof b, menu_text(UI_MENU_OV_FPS), s.fps * vk_fg_shown_ratio());   // frames on screen
        ImGui::TextColored(fps_c, "%s", b);
        perf_cell(UI_MENU_OV_FRAME_MS, s.frame_ms_avg);
        perf_cell(UI_MENU_OV_MAX_MS, s.frame_ms_max);
        ImGui::EndTable();
    }
    float top = s.frame_ms_max > 50 ? s.frame_ms_max : 50;
    // as wide as the panel the tables size; the plot does not count toward that width, so the panel can still shrink
    ImGuiWindow *win = ImGui::GetCurrentWindow();
    float max_x = win->DC.CursorMaxPos.x;
    ImGui::PlotLines("##ft", s.frame_ms, PERF_HISTORY, 0, nullptr, 0, top, ImVec2(-FLT_MIN, 48 * scale));
    win->DC.CursorMaxPos.x = max_x;
    // per frame, averaged over the last half second; the labels' column stretches, so the numbers end at the panel's
    // right edge, and the table still asks for no more than its widest label and number
    if (ImGui::BeginTable("##perfw", 2, ImGuiTableFlags_SizingFixedFit)) {
        static const PerfCol c1[] = {{UI_MENU_OV_FMT_MS, 888.88f}, {UI_MENU_OV_PER_FRAME, 888.8f}};
        ImGui::TableSetupColumn("##w0", ImGuiTableColumnFlags_WidthStretch);
        perf_column("##w1", c1, 2);
        perf_label(UI_MENU_OV_REPLAY, wait_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.replay_ms);
        perf_label(UI_MENU_OV_GPU_TIME, wait_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.gpu_ms);
        perf_label(UI_MENU_OV_PIPE_WAIT, wait_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.pipe_wait_ms);
        perf_label(UI_MENU_OV_SHADER_WAIT, wait_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.xlate_ms);
        perf_label(UI_MENU_OV_TEX_UPLOADS, wait_c);
        perf_cell(UI_MENU_OV_PER_FRAME, s.tex_uploads);
        ImGui::EndTable();
    }
    perf_picture(t, pic_c);
    if (s.gpu_name[0]) ImGui::TextDisabled("%s", s.gpu_name);
    if (s.cpu_name[0]) ImGui::TextDisabled("%s", s.cpu_name);
    ImGui::End();
}

static void perf_draw(const MenuTarget *t, float scale) {
    if (g_perf_mode == 2) return perf_full_draw(t, scale);
    float w = (float)t->width;
    if (!g_perf_mode || !g_perf_text[0]) return;
    // with the menu open: under its window, over the dimming layout_menu drew before
    ImDrawList *dl = g_open.load(std::memory_order_relaxed) ? ImGui::GetBackgroundDrawList() : ImGui::GetForegroundDrawList();
    ImVec2 sz = ImGui::CalcTextSize(g_perf_text);
    float pad = 6 * scale;
    ImVec2 p(w - 12 * scale - sz.x - pad * 2, 12 * scale);   // the top right corner: the game's HUD leaves it empty
    dl->AddRectFilled(p, ImVec2(p.x + sz.x + pad * 2, p.y + sz.y + pad * 2), IM_COL32(0, 0, 0, 150), 4 * scale);
    dl->AddText(ImVec2(p.x + pad, p.y + pad), IM_COL32(255, 255, 255, 235), g_perf_text);
}

static void pic_rect(const MenuTarget *t, float *x, float *y, float *w, float *h) {
    if (t->pic_w > 0 && t->pic_h > 0) *x = (float)t->pic_x, *y = (float)t->pic_y, *w = (float)t->pic_w, *h = (float)t->pic_h;
    else *x = 0, *y = 0, *w = (float)t->width, *h = (float)t->height;
}

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

struct MpHud {
    char lines[5][160];
    bool accent[5];
    int n;
};

static void mp_hud_collect(MpHud *h) {
    auto push_line = [&](const char *s, bool accent) {
        if (h->n >= 5 || !*s) return;
        snprintf(h->lines[h->n], sizeof h->lines[0], "%s", s);
        h->accent[h->n++] = accent;
    };
    char tmp[160];
    MpStatus st;
    mp_client_status(&st);
    if (*st.note && plat_now_ns() - st.note_ns < 4000000000ull) push_line(st.note, true);
    char shortcut[64] = "F1";
    if ((*st.invited_by || *st.offer_from) && input_last_was_pad()) {
        binds_prompt((1u << B_MINUS) | (1u << B_PLUS), false, false, false, -1, shortcut, sizeof shortcut);
    }
    if (*st.invited_by) {
        snprintf(tmp, sizeof tmp, menu_text(UI_MENU_MP_HUD_INVITE), st.invited_by, shortcut);
        push_line(tmp, true);
    }
    if (*st.offer_from && st.party.n) {
        if (st.offer_give >= 0)
            snprintf(tmp, sizeof tmp, menu_text(UI_MENU_MP_HUD_OFFER_BACK), st.offer_from,
                     mp_char_name(st.party.mode, st.offer_want), mp_char_name(st.party.mode, st.offer_give), shortcut);
        else
            snprintf(tmp, sizeof tmp, menu_text(UI_MENU_MP_HUD_OFFER), st.offer_from,
                     mp_char_name(st.party.mode, st.offer_want), shortcut);
        push_line(tmp, true);
    }
    char leader[MP_NAME];
    if (mp_game_can_follow(leader)) {
        snprintf(tmp, sizeof tmp, menu_text(UI_MENU_MP_HUD_FOLLOW), leader);
        push_line(tmp, false);
    }
    if (mp_game_spectating()) push_line(menu_text(UI_MENU_MP_HUD_SPECTATING), false);
    if (mp_game_story_wait(nullptr)) push_line(menu_text(UI_MENU_MP_HUD_STORY_WAIT), false);
}

static float mp_hud_draw(const MenuTarget *t, const MpHud *h, float scale) {
    ImDrawList *dl = ImGui::GetBackgroundDrawList();
    float pad = 7 * scale, gap = 6 * scale, rx, ry, rw, rh;
    pic_rect(t, &rx, &ry, &rw, &rh);
    float y = ry + 14 * scale;
    for (int i = 0; i < h->n; i++) {
        ImVec2 sz = ImGui::CalcTextSize(h->lines[i]);
        float px = clampf(rx + (rw - sz.x) / 2, pad, fmaxf(pad, (float)t->width - sz.x - pad));
        ImU32 bg = h->accent[i] ? IM_COL32(14, 46, 66, 190) : IM_COL32(0, 0, 0, 150);
        ImU32 fg = h->accent[i] ? IM_COL32(120, 230, 250, 250) : IM_COL32(255, 255, 255, 235);
        dl->AddRectFilled(ImVec2(px - pad, y - pad), ImVec2(px + sz.x + pad, y + sz.y + pad), bg, 4 * scale);
        dl->AddText(ImVec2(px, y), fg, h->lines[i]);
        y += sz.y + pad * 2 + gap;
    }
    return y;
}

// The notice of a switch away from another member's character (mp_game.c), at the top of the picture.
static void switch_draw(const MenuTarget *t, const MpSwitch *sw, float min_y, float scale) {
    char line[160];
    if (sw->reason == MP_SW_INTERLINK)
        snprintf(line, sizeof line, menu_text(UI_MENU_MP_SWITCHED_INTERLINK_FMT), mp_char_name(sw->mode, sw->was),
                 sw->holder, mp_char_name(sw->mode, sw->now));
    else if (sw->reason == MP_SW_DOWN)
        snprintf(line, sizeof line, menu_text(UI_MENU_MP_SWITCHED_DOWN_FMT), mp_char_name(sw->mode, sw->was),
                 mp_char_name(sw->mode, sw->now));
    else
        snprintf(line, sizeof line, menu_text(UI_MENU_MP_SWITCHED_FMT), mp_char_name(sw->mode, sw->was), sw->holder,
                 mp_char_name(sw->mode, sw->now));
    ImDrawList *dl = ImGui::GetBackgroundDrawList();
    ImVec2 sz = ImGui::CalcTextSize(line);
    float pad = 8 * scale, rx, ry, rw, rh;
    pic_rect(t, &rx, &ry, &rw, &rh);
    float px = clampf(rx + (rw - sz.x) / 2, pad, fmaxf(pad, (float)t->width - sz.x - pad));
    float py = fmaxf(ry + rh * 0.12f, min_y);
    py = clampf(py, pad, fmaxf(pad, (float)t->height - sz.y - pad));
    dl->AddRectFilled(ImVec2(px - pad, py - pad), ImVec2(px + sz.x + pad, py + sz.y + pad), IM_COL32(0, 0, 0, 150),
                      4 * scale);
    dl->AddText(ImVec2(px, py), IM_COL32(255, 255, 255, 240), line);
}

static void draw_foe_effect(ImDrawList *draw, ImVec2 p, float size, int icon) {
    if (status_cell_uv.x && status_icon_loaded(icon)) {
        ImVec2 uv(status_uv.x + (icon % STATUS_ICON_COLS) * status_cell_uv.x, status_uv.y + (icon / STATUS_ICON_COLS) * status_cell_uv.y);
        draw->AddImage(ImGui::GetIO().Fonts->TexID, p, ImVec2(p.x + size, p.y + size), uv, ImVec2(uv.x + status_cell_uv.x, uv.y + status_cell_uv.y));
        return;
    }
    float x = p.x + size * .5f, y = p.y + size * .5f, r = size * .25f;
    ImU32 color = icon >= STATUS_BREAK && icon < STATUS_UNKNOWN ? IM_COL32(167, 40, 40, 245) : IM_COL32(82, 88, 108, 245);
    if (icon == STATUS_CALM) color = IM_COL32(45, 118, 174, 245);
    draw->AddCircleFilled(ImVec2(x, y), size * .45f, color);
    if (icon == STATUS_KNOCKBACK || icon == STATUS_BLOWDOWN) {
        bool down = icon == STATUS_BLOWDOWN;
        float dx = down ? 0 : r, dy = down ? r : 0;
        draw->AddLine(ImVec2(x - dx, y - dy), ImVec2(x, y), IM_COL32_WHITE, r * .5f);
        draw->AddTriangleFilled(ImVec2(x + dx, y + dy), ImVec2(x - dy, y + dx), ImVec2(x + dy, y - dx), IM_COL32_WHITE);
    }
    else if (icon == STATUS_ENRAGE) {
        draw->AddTriangleFilled(ImVec2(x - r, y + r), ImVec2(x - r * .4f, y - r), ImVec2(x + r * .5f, y + r), IM_COL32_WHITE);
        draw->AddTriangleFilled(ImVec2(x, y + r), ImVec2(x + r, y - r * .6f), ImVec2(x + r * .7f, y + r), IM_COL32_WHITE);
    }
    else if (icon == STATUS_CALM) {
        draw->AddLine(ImVec2(x - r, y - r * .5f), ImVec2(x, y + r * .5f), IM_COL32_WHITE, r * .45f);
        draw->AddLine(ImVec2(x, y + r * .5f), ImVec2(x + r, y - r * .5f), IM_COL32_WHITE, r * .45f);
    }
    else {
        draw->AddQuadFilled(ImVec2(x, y - r), ImVec2(x + r, y), ImVec2(x, y + r), ImVec2(x - r, y), IM_COL32_WHITE);
    }
}

// Clickable combat enemy list (MMO target frames) on the right side during battle, avoiding the top-right FPS overlay
// and bottom-right Arts palette. Works in both solo and multiplayer combat.
static void foes_list_draw(const MenuTarget *t, const MpFoeHud *foes, int n, float scale) {
    float rx, ry, rw, rh;
    pic_rect(t, &rx, &ry, &rw, &rh);
    float pw = fminf(225.0f * scale, rw * .7f);
    float row_h = 30.0f * scale;
    float pad = 5.0f * scale, gap = 2.0f * scale;
    int vis = n < 5 ? n : 5;
    float hdr_h = ImGui::GetTextLineHeight() + 5.0f * scale;
    float px = clampf(rx + rw - pw - 14.0f * scale, 8.0f * scale, fmaxf(8.0f * scale, (float)t->width - pw - 8.0f * scale));
    float icon_size = fminf(row_h, fmaxf(1.0f, px - rx - gap));
    int columns = static_cast<int>(fmaxf(1, (px - rx) / (icon_size + gap)));
    float heights[MP_FOES], ph = pad * 2 + hdr_h;
    for (int index = 0; index < n; index++) {
        int extra_rows = foes[index].effect_count ? (foes[index].effect_count - 1) / columns : 0;
        heights[index] = row_h + extra_rows * (icon_size + gap);
        if (index < vis) ph += heights[index] + (index ? gap : 0);
    }
    float max_h = rh * 0.315f;
    if (ph > max_h) ph = max_h;
    // Sit cleanly between XC3's top-right enemy-count badge (y ~0.06..0.13) and the Chain Attack gauge (y ~0.47..0.68).
    float py = clampf(ry + rh * 0.145f, 44.0f * scale, fmaxf(44.0f * scale, ry + rh * 0.46f - ph));

    ImGui::SetNextWindowPos(ImVec2(px, py), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(pw, ph), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, gap));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.03f, 0.06f, 0.11f, 0.78f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.28f, 0.78f, 0.92f, 0.42f));
    ImGuiWindowFlags wf = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                          ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
    if (ImGui::Begin("##combat_foes", nullptr, wf)) {
        ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
        plat_mutex_lock(&ov_rect_lock);
        g_ov_rect[0] = wp.x; g_ov_rect[1] = wp.y; g_ov_rect[2] = wp.x + ws.x; g_ov_rect[3] = wp.y + ws.y;
        g_ov_rect_valid.store(1, std::memory_order_release);
        plat_mutex_unlock(&ov_rect_lock);

        ImFont *font = ImGui::GetFont();
        float fs = ImGui::GetFontSize(), sm_fs = fs * 0.68f, xs_fs = fs * 0.48f;
        char hdr[64];
        snprintf(hdr, sizeof hdr, "%s (%d)", menu_text(UI_MENU_FOES_TITLE), n);
        ImGui::TextColored(ImVec4(0.45f, 0.88f, 0.98f, 0.95f), "%s", hdr);

        ImDrawList *dl = ImGui::GetWindowDrawList();
        float cw = ImGui::GetContentRegionAvail().x;
        for (int i = 0; i < n; i++) {
            const MpFoeHud &f = foes[i];
            ImGui::PushID((int)f.handle);
            ImVec2 r0 = ImGui::GetCursorScreenPos();
            ImVec2 r1(r0.x + cw, r0.y + heights[i]);
            bool clicked = ImGui::InvisibleButton("##foe", ImVec2(cw, heights[i]));
            bool hov = ImGui::IsItemHovered();
            if (clicked) mp_game_target_request(f.handle);
            if (!ImGui::IsItemVisible()) {
                ImGui::PopID();
                continue;
            }
            if (f.effect_count) {
                ImDrawList *icons = ImGui::GetBackgroundDrawList();
                icons->PushClipRect(ImVec2(rx, dl->GetClipRectMin().y), ImVec2(px, dl->GetClipRectMax().y), true);
                for (int index = 0; index < f.effect_count; index++) {
                    const auto &effect = f.effects[index];
                    float x = px - (index % columns + 1) * (icon_size + gap), y = r0.y + index / columns * (icon_size + gap);
                    draw_foe_effect(icons, ImVec2(x, y), icon_size, effect.icon);
                    if (effect.remaining != UINT16_MAX) {
                        char time[8];
                        snprintf(time, sizeof time, "%u", (unsigned)(effect.remaining + 9) / 10);
                        float width = font->CalcTextSizeA(xs_fs, FLT_MAX, 0, time).x;
                        float time_fs = width > icon_size ? xs_fs * icon_size / width : xs_fs;
                        width = fminf(width, icon_size);
                        ImVec2 origin(x + (icon_size - width) * 0.5f, y + icon_size - time_fs);
                        static const ImVec2 stroke[] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
                        for (ImVec2 offset : stroke) icons->AddText(font, time_fs, ImVec2(origin.x + offset.x, origin.y + offset.y), IM_COL32_BLACK, time);
                        icons->AddText(font, time_fs, origin, IM_COL32_WHITE, time);
                    }
                }
                icons->PopClipRect();
            }

            ImU32 bg = f.is_target ? IM_COL32(18, 56, 78, 220) : hov ? IM_COL32(20, 40, 62, 210) : IM_COL32(10, 18, 30, 185);
            ImU32 bd = f.is_target ? IM_COL32(95, 228, 252, 245) : hov ? IM_COL32(150, 220, 240, 180) : IM_COL32(70, 110, 140, 110);
            dl->AddRectFilled(r0, r1, bg, 4.0f * scale);
            dl->AddRect(r0, r1, bd, 4.0f * scale, 0, f.is_target ? 1.8f * scale : 1.0f);

            float tx = r0.x + 5.0f * scale, ty = r0.y + 2.0f * scale;
            char lv[16];
            snprintf(lv, sizeof lv, "Lv.%u", f.level);
            ImU32 lv_col = f.enraged ? IM_COL32(255, 110, 95, 255) : f.elite ? IM_COL32(250, 205, 95, 255) : IM_COL32(170, 195, 215, 235);
            dl->AddText(font, sm_fs, ImVec2(tx, ty), lv_col, lv);
            float lv_w = font->CalcTextSizeA(sm_fs, FLT_MAX, 0, lv).x + 6.0f * scale;

            float name_max_x = r1.x - 6.0f * scale;
            dl->PushClipRect(ImVec2(tx + lv_w, ty), ImVec2(fmaxf(tx + lv_w + 8.0f, name_max_x), ty + sm_fs + 4.0f * scale), true);
            dl->AddText(font, sm_fs, ImVec2(tx + lv_w, ty), IM_COL32(242, 248, 255, 250), f.name[0] ? f.name : "Enemy");
            dl->PopClipRect();

            // HP bar
            float frac = f.max_hp > 0 ? clampf((float)f.hp / (float)f.max_hp, 0.0f, 1.0f) : 0.0f;
            float bx0 = tx, bx1 = r1.x - 7.0f * scale;
            float by0 = r1.y - 8.0f * scale, by1 = r1.y - 3.0f * scale;
            dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), IM_COL32(20, 26, 36, 220), 2.5f * scale);
            if (frac > 0.0f) {
                ImU32 hp_col = f.enraged ? IM_COL32(235, 68, 52, 245) : IM_COL32(215, 56, 68, 235);
                dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx0 + (bx1 - bx0) * frac, by1), hp_col, 2.5f * scale);
            }
            ImGui::PopID();
        }
    }
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

extern "C" {
float res_ui_fit(void);
}

static struct {
    int active;
    float uv[4];
    int kind;   // 0 = standard hover, 1 = tab/button/control accent, 2 = slider/scrollbar drag
} g_ui_hover;
static PlatMutex g_ui_hover_lock = PLAT_MUTEX_INIT;

struct PromptGuide {
    MenuPrompt prompts[MENU_PROMPTS_MAX];
    int count, secondary, menu, battle;
};
static PromptGuide prompt_surfaces[MENU_PROMPT_COUNT];

extern "C" void menu_ui_prompts(int surface, const MenuPrompt *prompts, int count, int secondary, int menu, int battle) {
    plat_mutex_lock(&g_ui_hover_lock);
    PromptGuide &prompt_guide = prompt_surfaces[surface];
    prompt_guide.count = count;
    prompt_guide.secondary = secondary;
    prompt_guide.menu = menu;
    prompt_guide.battle = battle;
    if (count) memcpy(prompt_guide.prompts, prompts, count * sizeof *prompts);
    plat_mutex_unlock(&g_ui_hover_lock);
}

static void draw_prompts(const MenuTarget *target, const PromptGuide &guide, bool arts) {
    ImDrawList *draw = ImGui::GetBackgroundDrawList();
    const float fit = res_ui_fit();
    for (int index = 0; index < guide.count; index++) {
        const MenuPrompt &prompt = guide.prompts[index];
        char text[80];
        int shape = binds_prompt(prompt.buttons, prompt.hold, guide.menu, guide.battle, guide.secondary, text, sizeof text);
        if (!shape) continue;
        float right = target->pic_x + (0.5f + (prompt.uv[2] - 0.5f) * fit) * target->pic_w;
        float top = target->pic_y + prompt.uv[1] * target->pic_h;
        float height = (prompt.uv[3] - prompt.uv[1]) * target->pic_h;
        float width = (prompt.uv[2] - prompt.uv[0]) * fit * target->pic_w;
        if (width < 2 || height < 2) continue;
        if (arts) {
            top += height * 0.72f;
            height *= 0.46f;
            width = height;
        }
        float font_size = height * 0.8f;
        bool symbol = shape >= PAD_LABEL_CROSS;
        ImVec2 text_size = ImGui::GetFont()->CalcTextSizeA(font_size, FLT_MAX, 0, text);
        width = fmaxf(width, symbol ? height : text_size.x + height * 0.2f);
        float x = right - width * 0.5f, y = top + height * 0.5f, radius = height * 0.3f;
        draw->AddRectFilled(ImVec2(right - width, top), ImVec2(right, top + height), IM_COL32(21, 27, 32, 255), height * 0.18f);
        float stroke = fmaxf(1.0f, height * 0.08f);
        if (shape == PAD_LABEL_CROSS) {
            draw->AddLine(ImVec2(x - radius, y - radius), ImVec2(x + radius, y + radius), IM_COL32_WHITE, stroke);
            draw->AddLine(ImVec2(x - radius, y + radius), ImVec2(x + radius, y - radius), IM_COL32_WHITE, stroke);
        }
        else if (shape == PAD_LABEL_SQUARE) draw->AddRect(ImVec2(x - radius, y - radius), ImVec2(x + radius, y + radius), IM_COL32_WHITE, 0, 0, stroke);
        else if (shape == PAD_LABEL_CIRCLE) draw->AddCircle(ImVec2(x, y), radius, IM_COL32_WHITE, 0, stroke);
        else if (shape == PAD_LABEL_TRIANGLE) draw->AddTriangle(ImVec2(x, y - radius), ImVec2(x + radius, y + radius), ImVec2(x - radius, y + radius), IM_COL32_WHITE, stroke);
        else draw->AddText(ImGui::GetFont(), font_size, ImVec2(x - text_size.x * 0.5f, y - text_size.y * 0.5f), IM_COL32_WHITE, text);
    }
}

extern "C" void menu_ui_hover_set(int active, const float canvas_uv[4], int kind) {
    plat_mutex_lock(&g_ui_hover_lock);
    g_ui_hover.active = active && canvas_uv != nullptr;
    if (g_ui_hover.active) {
        memcpy(g_ui_hover.uv, canvas_uv, sizeof g_ui_hover.uv);
        g_ui_hover.kind = kind;
    }
    plat_mutex_unlock(&g_ui_hover_lock);
}

static void ui_hover_draw(const MenuTarget *t, const float uv[4], int kind, float scale) {
    if (t->pic_w <= 0 || t->pic_h <= 0) return;
    float fit = res_ui_fit();
    if (fit <= 0.01f) fit = 1.0f;
    float x0 = (float)t->pic_x + (0.5f + (uv[0] - 0.5f) * fit) * (float)t->pic_w;
    float y0 = (float)t->pic_y + uv[1] * (float)t->pic_h;
    float x1 = (float)t->pic_x + (0.5f + (uv[2] - 0.5f) * fit) * (float)t->pic_w;
    float y1 = (float)t->pic_y + uv[3] * (float)t->pic_h;
    if (x1 <= x0 || y1 <= y0) return;
    float pad = 2.0f * scale;
    ImVec2 p0(x0 - pad, y0 - pad), p1(x1 + pad, y1 + pad);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    int shape = kind & (MENU_HOVER_ELLIPSE | MENU_HOVER_HEXAGON);
    kind &= ~shape;
    ImU32 fill = kind == 2 ? IM_COL32(80, 225, 255, 42) : kind == 1 ? IM_COL32(70, 215, 255, 28) : IM_COL32(120, 225, 255, 18);
    ImU32 glow = kind == 2 ? IM_COL32(100, 235, 255, 95) : IM_COL32(85, 220, 255, 70);
    ImU32 edge = kind == 2 ? IM_COL32(165, 248, 255, 240) : kind == 1 ? IM_COL32(130, 240, 255, 215) : IM_COL32(180, 235, 255, 165);
    if (shape == MENU_HOVER_HEXAGON) {
        float quarter = (x1 - x0) * 0.25f, middle = (y0 + y1) * 0.5f;
        ImVec2 points[] = {{x0, middle}, {x0 + quarter, y0}, {x1 - quarter, y0}, {x1, middle}, {x1 - quarter, y1}, {x0 + quarter, y1}};
        dl->AddConvexPolyFilled(points, 6, fill);
        dl->AddPolyline(points, 6, edge, ImDrawFlags_Closed, 1.5f * scale);
        return;
    }
    if (shape == MENU_HOVER_ELLIPSE) {
        ImVec2 center((x0 + x1) * 0.5f, (y0 + y1) * 0.5f), radius((x1 - x0) * 0.5f, (y1 - y0) * 0.5f);
        dl->AddEllipseFilled(center, radius, fill);
        dl->AddEllipse(center, radius, edge, 0, 0, 1.5f * scale);
        return;
    }
    float r = 3.5f * scale;
    dl->AddRectFilled(p0, p1, fill, r);
    dl->AddRect(ImVec2(p0.x - 1.5f * scale, p0.y - 1.5f * scale), ImVec2(p1.x + 1.5f * scale, p1.y + 1.5f * scale), glow, r + 1.5f * scale, 0, 2.5f * scale);
    dl->AddRect(p0, p1, edge, r, 0, 1.5f * scale);
}

extern "C" int menu_overlay_frame(uint64_t frame, const MenuTarget *t, const char **shot) {
    *shot = NULL;
    if (!g_test.parsed) test_parse();
    if (g_test.next_set < g_test.n_sets && frame >= g_test.sets[g_test.next_set].frame) test_apply_sets(frame);
    if (g_perf_save.exchange(0)) cfg_save();
    perf_tick(plat_now_ns(), t);
    bool open = g_open.load(std::memory_order_relaxed);
    int mp_link = mp_client_active();
    bool mp_live = mp_link == MP_LINK_UP || mp_link == MP_LINK_TRYING;
    MpSwitch sw;
    bool switched = mp_live && mp_game_switched(&sw);
    MpHud hud = {};
    static bool was_online;
    if (mp_link != MP_LINK_TRYING) was_online = mp_link == MP_LINK_UP;
    if (!open && mp_link == MP_LINK_UP) mp_hud_collect(&hud);
    else if (!open && was_online) {
        snprintf(hud.lines[0], sizeof hud.lines[0], "%s", menu_text(UI_MENU_MP_RECONNECTING));
        hud.accent[0] = true;
        hud.n = 1;
    }
    MpFoeHud foes[MP_FOES];
    int foes_n = !open ? mp_game_foes_hud(foes) : 0;
    int hover_on = 0, hover_kind = 0;
    float hover_uv[4] = {0};
    PromptGuide guide = {}, arts = {}, chain = {};
    if (!open) {
        plat_mutex_lock(&g_ui_hover_lock);
        hover_on = g_ui_hover.active;
        hover_kind = g_ui_hover.kind;
        memcpy(hover_uv, g_ui_hover.uv, sizeof hover_uv);
        guide = prompt_surfaces[MENU_PROMPT_GUIDE];
        arts = prompt_surfaces[MENU_PROMPT_ARTS];
        chain = prompt_surfaces[MENU_PROMPT_CHAIN];
        plat_mutex_unlock(&g_ui_hover_lock);
    }
    if (!foes_n || open) g_ov_rect_valid.store(0, std::memory_order_release);
    if (!open) {
        if (g_save_pending) g_save_pending = opt_save_tick(1);   // closed: the last change goes to xc3.ini now
        if (g_test.at && !g_test.opened && frame >= g_test.at) {
            g_test.opened = frame;
            g_test.page = 0;
            g_tab_request = 0;
            set_open(1);
            open = true;
            hud.n = 0;
            foes_n = 0;
            hover_on = 0;
            g_ov_rect_valid.store(0, std::memory_order_release);
        } else if (!g_perf_mode && !switched && !hud.n && !foes_n && !hover_on && !guide.count && !arts.count && !chain.count) {
            return 0;
        }
    }
    if (g_failed_flag()) {
        set_open(0);
        return 0;
    }
    uint64_t t0 = plat_now_ns();
    plat_mutex_lock(&g_imgui_lock);
    if (!g_ctx_ok) make_context();
    else ImGui::SetCurrentContext(g_ui_ctx);
    float scale = menu_scale(t->height);
    if (!vk_up(t) || ((g_font_scale != scale || (foes_n && !status_cell_uv.x && status_icons())) && !fonts_up(scale))) {
        plat_mutex_unlock(&g_imgui_lock);
        rt_log("menu: Dear ImGui Vulkan back end set-up failed; the menu stays closed");
        g_failed.store(1);
        set_open(0);
        return 0;
    }
    if (g_style_scale != scale) {
        ImGui::GetStyle() = g_base_style;
        ImGui::GetStyle().ScaleAllSizes(scale);
        g_style_scale = scale;
    }
    list_gpus(t->instance);
    ImGuiIO &io = ImGui::GetIO();
    int reset = g_reset.exchange(0);
    if (reset) {
        io.ClearInputKeys();
        io.ClearInputMouse();
        g_last_ns = 0;
        if (open && g_test.page < 0 && mp_link == MP_LINK_UP) {
            MpStatus status;
            mp_client_status(&status);
            if (*status.invited_by || *status.offer_from) g_tab_request = TAB_ONLINE;
        }
        g_focus_page = g_tab_request >= 0 ? g_tab_request : g_tab;   // opening: the first row has the cursor
        if (GImGui->OpenPopupStack.Size) ImGui::ClosePopupToLevel(0, false);   // a confirmation left open on closing
        g_modal = false;
    }
    io.DisplaySize = ImVec2((float)t->width, (float)t->height);
    double dt = g_last_ns ? (t0 - g_last_ns) / 1e9 : 1 / 60.0;
    io.DeltaTime = (float)(dt < 1e-4 ? 1e-4 : dt > 0.1 ? 0.1 : dt);
    g_last_ns = t0;
    if (!open) {
        if (foes_n > 0) drain_events(io, true);
    } else if (g_test.page < 0) {
        drain_events(io, false);
        pad_events(io, reset);
    } else {   // the test hook's pages: the user's input in a background test window must not change settings
        plat_mutex_lock(&ev_lock);
        ev_n = 0;
        plat_mutex_unlock(&ev_lock);
    }
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    float next_y = hud.n ? mp_hud_draw(t, &hud, scale) : 0;
    if (switched) switch_draw(t, &sw, next_y, scale);
    if (!open && hover_on) ui_hover_draw(t, hover_uv, hover_kind, scale);
    if (!open && guide.count) draw_prompts(t, guide, false);
    if (!open && arts.count) draw_prompts(t, arts, true);
    if (!open && chain.count) draw_prompts(t, chain, chain.menu != 0);
    if (!open && foes_n > 0) foes_list_draw(t, foes, foes_n, scale);
    if (open) layout_menu(t->width, t->height, scale);
    perf_draw(t, scale);
    ImGui::Render();
    if (open) g_save_pending = opt_save_tick(0);
    if (g_test.page >= 0 && frame >= g_test.opened + g_test.per_page * (uint64_t)(g_test.page + 1)) {
        static char path[512];   // this frame's image goes to a file; then the next tab, or the menu closes
        const char *dir = cfg_get("XC3_MENU_TEST_DIR");
        snprintf(path, sizeof path, "%s/menu-test-%llu-%d.png", dir ? dir : ".", (unsigned long long)frame, g_test.page);
        *shot = path;
        if (++g_test.page == TAB_COUNT) {
            g_test.page = -1;
            set_open(0);   // the next frame lays out nothing
        } else {
            g_tab_request = g_test.page;
        }
    }
    int has_vtx = ImGui::GetDrawData()->TotalVtxCount > 0;
    plat_mutex_unlock(&g_imgui_lock);
    return has_vtx;
}

extern "C" void menu_overlay_draw(VkCommandBuffer cb) {
    plat_mutex_lock(&g_imgui_lock);
    if (g_ui_ctx) {
        ImGui::SetCurrentContext(g_ui_ctx);
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cb);
    }
    plat_mutex_unlock(&g_imgui_lock);
}
