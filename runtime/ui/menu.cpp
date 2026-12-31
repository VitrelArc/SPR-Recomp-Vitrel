// The in-game menu core: Dear ImGui state, the event queue the window adapter fills, gamepad navigation, the Vulkan back
// end on our device and the menu's pages. Free of any window system (menu.h). ImGui runs on the present path only,
// under vk_present.c's present lock; the event functions only queue.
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
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "imgui.h"
#include "imgui_internal.h"   // SetFocusID, NavCursorVisible
#include "backends/imgui_impl_vulkan.h"
// A private copy of stb_truetype, the parser Dear ImGui builds its font atlas with, to check a system font before the
// atlas gets it (font_usable). Its asserts only mark the font bad here.
static int g_font_bad;
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_assert(x) ((x) ? (void)0 : (void)(g_font_bad = 1))
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#include "imstb_truetype.h"
#pragma clang diagnostic pop
#include "ui/binds_page.h"
#include "ui/cheats_page.h"
#include "ui/net_page.h"
#include "ui/option_rows.h"

extern "C" {
#include "cfg.h"
#include "cheat_ink.h"
#include "cheat_play.h"
#include "vendor_files.h"
#include "input.h"
#include "input_map.h"
#include "perfmon.h"
#include "platform/platform.h"
#include "sysinfo.h"
#include "ui/menu.h"
#include "ui/menu_toast.h"
#include "ui_text.h"
#include "updater.h"
// host.h and vk.h pull in cpu.h, which is C only: the functions the menu needs from them, as declared there.
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
uint64_t kern_now_ns(void);
void vk_queue_lock(void);
void vk_queue_unlock(void);
int res_sizes(unsigned out[2], unsigned scene[2]);
double frame_step_limit_hz(void);
int frame_step_realtime(void);
int raiders_tick_active(void);
int raiders_scene_full(void);   // host.h
int raiders_3d_live(void);
int ov_amiibo_dir(char *buf, size_t n);
int gfx_shadow_storage(void);
int gfx_upscaler_state(void);
int rec_off_by_default(void);
int rt_patch_set(const char *name);
extern const int rt_game_version;
extern const char rt_game_target[];   // build target: dkb100, dkb458752 or a TotK one
// fs.h (romfs.c): romfs-patches-xbox was next to romfs-index.bin at start, and was loaded.
int romfs_xbox_prompts_ready(void);
int romfs_xbox_prompts_active(void);
int romfs_pc_prompts_ready(void);
int romfs_pc_prompts_active(void);
int romfs_ps_prompts_ready(void);
int romfs_ps_prompts_active(void);
void romfs_prompts_follow(void);
int romfs_prompts_redraw_state(void);
extern const char rt_port_version[];
extern const char rt_game_display[];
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
        if (open) updater_menu_opened();
        rt_log("menu: %s", open ? "open" : "closed");
    }
    plat_mutex_unlock(&open_lock);
    return open;
}

static void set_open(int open) { change_open(open); }

static int g_failed_flag();
extern "C" int menu_is_open(void) { return g_open.load(std::memory_order_relaxed); }
extern "C" void menu_toggle(void) {
    if (!g_failed_flag()) change_open(-1);
}

// ---- events from the window adapter, queued while the menu is open; the present path hands them to ImGui
enum { EV_KEY, EV_CHAR, EV_POS, EV_BUTTON, EV_WHEEL, EV_FOCUS, EV_MAX = 256 };
struct Ev { int type, a, b; float x, y; };
static PlatMutex ev_lock = PLAT_MUTEX_INIT;
static Ev ev_q[EV_MAX];
static int ev_n;

static void push(Ev e) {
    if (!menu_is_open()) return;
    plat_mutex_lock(&ev_lock);
    if (e.type == EV_POS && ev_n && ev_q[ev_n - 1].type == EV_POS) ev_q[ev_n - 1] = e;   // only the newest position
    else if (ev_n < EV_MAX) ev_q[ev_n++] = e;
    plat_mutex_unlock(&ev_lock);
}

extern "C" void menu_event_key(int key, int down) { push({EV_KEY, key, down, 0, 0}); }
extern "C" void menu_event_char(unsigned int ch) { push({EV_CHAR, (int)ch, 0, 0, 0}); }
extern "C" void menu_event_mouse_pos(float x, float y) { push({EV_POS, 0, 0, x, y}); }
extern "C" void menu_event_mouse_button(int button, int down) { push({EV_BUTTON, button, down, 0, 0}); }
extern "C" void menu_event_wheel(float dx, float dy) { push({EV_WHEEL, 0, 0, dx, dy}); }
extern "C" void menu_event_focus(int focused) { push({EV_FOCUS, focused, 0, 0, 0}); }

static void drain_events(ImGuiIO &io) {
    Ev q[EV_MAX];
    plat_mutex_lock(&ev_lock);
    int n = ev_n;
    for (int i = 0; i < n; i++) q[i] = ev_q[i];
    ev_n = 0;
    plat_mutex_unlock(&ev_lock);
    for (int i = 0; i < n; i++) {
        const Ev &e = q[i];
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
// activates, B (south) cancels. Y stays out: ImGui takes it (ImGuiKey_NavGamepadMenu) for switching windows, of which the
// menu has one, and 1.91.9 asserts when a keyboard key follows while that mode is on, which ends the game.
static const struct { int bit; ImGuiKey key; } pad_keys[] = {
    {B_A, ImGuiKey_GamepadFaceDown}, {B_B, ImGuiKey_GamepadFaceRight}, {B_X, ImGuiKey_GamepadFaceUp},
    {B_L, ImGuiKey_GamepadL1}, {B_R, ImGuiKey_GamepadR1},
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

// ---- ImGui and its Vulkan back end (present path)
static int g_ctx_ok;              // context made
static std::atomic<int> g_failed; // set-up failed for good (the menu stays closed)
static int g_failed_flag() { return g_failed.load(std::memory_order_relaxed); }
static int g_vk_ok;               // back end initialised for g_vk_fmt
static VkFormat g_vk_fmt;
static float g_font_scale;        // the scale of the uploaded font atlas; 0 when none is uploaded
static const char *g_font_lang;   // the menu language (menu_lang) that atlas has the glyphs of
static float g_style_scale;       // the scale the style was last sized for
static ImGuiStyle g_base_style;   // the menu's style at 1080 lines
// Raiders uses its own timing and display patches.
static bool raiders(void) { return !strcmp(rt_game_target, "raiders"); }

static int g_theme = -1;          // 2 Raiders, 1 DK, 0 classic, -1 none yet
static uint64_t g_last_ns;
static uint64_t g_cost_ns, g_cost_frames;   // CPU time of layout and recording while open, logged per 600 frames

// Sizes are tuned for 1080 lines and follow the window's height. Under 720 lines at 100% display scale they stay at the
// 720 size; that floor grows with the window's DPI, so a small window on a 150% or 200% display (sizes are physical
// pixels) still gets text as large as the display scale asks for.
static float menu_scale(uint32_t h) {
    float least = 720.0f * (float)gfx_window_dpi() / 96.0f;
    return ((float)h >= least ? (float)h : least) / 1080.0f;
}

// TOTK_MENU_THEME: "classic" the SavageWindRecomp colours (dark green panels, gold accents), anything else the Donkey Kong
// look (dk): jungle-bark panels with a lighter bark border, banana yellow for headings and the cursor, cream text, the
// DK tie's red for the tab underline and the header strip. The rows' own colours are option_rows.cpp's palettes.
static ImVec4 rgb(int r, int g, int b, float a = 1) { return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a); }

static void style_dk(ImGuiStyle &s) {
    s.WindowRounding = 10; s.PopupRounding = 10; s.FrameRounding = 6; s.GrabRounding = 6; s.TabRounding = 6;
    s.ChildRounding = 8; s.ScrollbarRounding = 8;
    s.WindowBorderSize = 2; s.PopupBorderSize = 2; s.FrameBorderSize = 1;
    ImVec4 *c = s.Colors;
    ImVec4 banana = rgb(246, 197, 43), bark = rgb(107, 74, 42);
    c[ImGuiCol_WindowBg] = rgb(42, 26, 14, 0.96f);
    c[ImGuiCol_PopupBg] = rgb(42, 26, 14, 0.98f);
    c[ImGuiCol_Border] = bark;
    c[ImGuiCol_Text] = rgb(243, 233, 210);
    c[ImGuiCol_TextDisabled] = rgb(190, 168, 138);
    c[ImGuiCol_FrameBg] = rgb(59, 38, 20);
    c[ImGuiCol_FrameBgHovered] = rgb(82, 54, 28);
    c[ImGuiCol_FrameBgActive] = rgb(98, 64, 30);
    c[ImGuiCol_Button] = rgb(84, 54, 26);
    c[ImGuiCol_ButtonHovered] = rgb(122, 77, 28);
    c[ImGuiCol_ButtonActive] = rgb(138, 86, 28);
    c[ImGuiCol_Tab] = rgb(59, 38, 20);
    c[ImGuiCol_TabHovered] = rgb(122, 77, 28);
    c[ImGuiCol_TabSelected] = rgb(92, 58, 26);
    c[ImGuiCol_TabDimmed] = c[ImGuiCol_Tab];
    c[ImGuiCol_TabDimmedSelected] = c[ImGuiCol_TabSelected];
    c[ImGuiCol_TabSelectedOverline] = c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0, 0, 0, 0);   // layout_menu draws a red underline
    c[ImGuiCol_NavCursor] = banana;
    c[ImGuiCol_Separator] = bark;
    c[ImGuiCol_ScrollbarBg] = rgb(0, 0, 0, 0.25f);
    c[ImGuiCol_ScrollbarGrab] = rgb(140, 100, 56);
    c[ImGuiCol_ScrollbarGrabHovered] = rgb(190, 140, 70);
    c[ImGuiCol_ScrollbarGrabActive] = banana;
    c[ImGuiCol_ModalWindowDimBg] = rgb(0, 0, 0, 0.55f);
}

static void style_raiders(ImGuiStyle &s) {
    s.WindowRounding = 14; s.PopupRounding = 10; s.FrameRounding = 7; s.GrabRounding = 7; s.TabRounding = 7;
    s.ChildRounding = 10; s.ScrollbarRounding = 8;
    s.WindowBorderSize = 2; s.PopupBorderSize = 2; s.FrameBorderSize = 1;
    ImVec4 *c = s.Colors;
    ImVec4 ink = rgb(49, 225, 207), coral = rgb(255, 112, 87), deep = rgb(12, 29, 39);
    c[ImGuiCol_WindowBg] = rgb(10, 22, 31, 0.97f);
    c[ImGuiCol_PopupBg] = rgb(10, 22, 31, 0.99f);
    c[ImGuiCol_Border] = rgb(36, 89, 100);
    c[ImGuiCol_Text] = rgb(235, 249, 247);
    c[ImGuiCol_TextDisabled] = rgb(158, 190, 190);
    c[ImGuiCol_FrameBg] = deep;
    c[ImGuiCol_FrameBgHovered] = rgb(23, 65, 73);
    c[ImGuiCol_FrameBgActive] = rgb(30, 91, 97);
    c[ImGuiCol_Button] = rgb(22, 58, 67);
    c[ImGuiCol_ButtonHovered] = rgb(31, 111, 111);
    c[ImGuiCol_ButtonActive] = rgb(39, 151, 143);
    c[ImGuiCol_Tab] = deep;
    c[ImGuiCol_TabHovered] = rgb(31, 111, 111);
    c[ImGuiCol_TabSelected] = rgb(20, 83, 88);
    c[ImGuiCol_TabDimmed] = c[ImGuiCol_Tab];
    c[ImGuiCol_TabDimmedSelected] = c[ImGuiCol_TabSelected];
    c[ImGuiCol_TabSelectedOverline] = c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_NavCursor] = coral;
    c[ImGuiCol_Separator] = rgb(36, 89, 100);
    c[ImGuiCol_ScrollbarBg] = rgb(0, 0, 0, 0.25f);
    c[ImGuiCol_ScrollbarGrab] = rgb(36, 115, 119);
    c[ImGuiCol_ScrollbarGrabHovered] = ink;
    c[ImGuiCol_ScrollbarGrabActive] = coral;
    c[ImGuiCol_ModalWindowDimBg] = rgb(0, 0, 0, 0.58f);
}

static void style_init(ImGuiStyle &s, int theme) {
    ImGui::StyleColorsDark(&s);
    s.WindowRounding = 14; s.FrameRounding = 8; s.GrabRounding = 8; s.TabRounding = 8; s.ChildRounding = 10;
    s.WindowPadding = ImVec2(28, 22); s.FramePadding = ImVec2(14, 8); s.ItemSpacing = ImVec2(14, 12);
    s.WindowBorderSize = 0; s.ScrollbarSize = 18;
    ImVec4 *c = s.Colors;
    ImVec4 gold(0.93f, 0.76f, 0.33f, 1), green(0.15f, 0.36f, 0.25f, 1);
    c[ImGuiCol_WindowBg] = ImVec4(0.06f, 0.09f, 0.08f, 0.94f);
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_Text] = ImVec4(0.96f, 0.94f, 0.88f, 1);
    c[ImGuiCol_TextDisabled] = ImVec4(0.62f, 0.64f, 0.58f, 1);
    c[ImGuiCol_Button] = ImVec4(0.14f, 0.22f, 0.18f, 1);
    c[ImGuiCol_ButtonHovered] = green;
    c[ImGuiCol_ButtonActive] = ImVec4(0.21f, 0.50f, 0.34f, 1);
    c[ImGuiCol_Tab] = ImVec4(0.12f, 0.18f, 0.15f, 1);
    c[ImGuiCol_TabHovered] = green;
    c[ImGuiCol_TabSelected] = ImVec4(0.21f, 0.44f, 0.31f, 1);
    c[ImGuiCol_TabSelectedOverline] = gold;
    c[ImGuiCol_NavCursor] = gold;
    c[ImGuiCol_Separator] = ImVec4(0.30f, 0.36f, 0.30f, 1);
    if (theme == 1) style_dk(s);
    else if (theme == 2) style_raiders(s);
}

static void make_context(void) {
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendPlatformName = "totk_menu";
    style_init(g_base_style, 2);   // replaced with the selected target's theme on the first menu frame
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
    ii.ImageCount = 4;   // vertex buffers rotate per recorded frame: more than vk_present.c's 2 frames in flight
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
// The font of the menu language also gives every glyph of that language's menu catalog; only the characters the catalog
// uses go into the atlas (about 600 of Hangul's 11,172).
// Made again when the window height or the menu language changes; the old texture goes after the queue is idle (CreateFontsTexture).
static const ImWchar kRanges[] = {0x0020, 0x00FF, 0x0152, 0x0153, 0x0400, 0x052F, 0x2010, 0x2027, 0};
static const struct { const char *lang; UiTextId name; } kCjk[] = {
    {"ja", UI_MENU_LANGNAME_JA}, {"ko", UI_MENU_LANGNAME_KO}, {"zh-Hans", UI_MENU_LANGNAME_ZH_HANS},
    {"zh-Hant", UI_MENU_LANGNAME_ZH_HANT},
};

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

// 1 when Dear ImGui can take this font file: more than the 100 bytes AddFontFromMemoryTTF asserts on, every table of its
// directory inside the file (stb_truetype reads tables without bounds checks, so a cut-off file faults when the glyphs
// are made), and stb_truetype parses it. ImGui asserts on a font it cannot parse, and an assert ends the process with
// 0xc0000409 and no line in the log.
static int font_usable(const uint8_t *d, uint64_t n) {
    if (!d || n <= 100 || n > INT_MAX) return 0;
    int off = stbtt_GetFontOffsetForIndex(d, 0);
    if (off < 0 || (uint64_t)off + 12 > n) return 0;
    uint32_t tables = (uint32_t)d[off + 4] << 8 | d[off + 5];
    if ((uint64_t)off + 12 + 16ull * tables > n) return 0;
    for (uint32_t i = 0; i < tables; i++) {
        const uint8_t *r = d + off + 12 + 16 * i;
        if ((uint64_t)be32(r + 8) + be32(r + 12) > n) return 0;
    }
    stbtt_fontinfo fi;
    g_font_bad = 0;
    return stbtt_InitFont(&fi, d, off) && !g_font_bad;
}

extern "C" int menu_font_check(void) {
    uint64_t n = sizeof roboto_ttf;
    uint8_t *bad = (uint8_t *)malloc(n);
    if (!bad) return 0;
    memcpy(bad, roboto_ttf, n);
    uint32_t tables = (uint32_t)bad[4] << 8 | bad[5];
    for (uint32_t i = 0; i < tables; i++)
        if (!memcmp(bad + 12 + 16 * i, "cmap", 4)) memset(bad + 12 + 16 * i, 0, 4);   // no character map
    int ok = font_usable(roboto_ttf, n) && !font_usable(roboto_ttf, 4096) && !font_usable(roboto_ttf, 100) &&
             !font_usable(bad, n);
    memset(bad, 0, 4);             // an unknown font tag
    ok = ok && !font_usable(bad, n);
    free(bad);
    return ok;
}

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
    // The menu language's font first: the first font merged draws a character that several have, and Chinese text would
    // take the Japanese shapes.
    const char *lang = menu_lang();
    int first = 0;
    for (int i = 0; i < N; i++)
        if (!strcmp(kCjk[i].lang, lang)) first = i;
    for (int k = 0; k < N; k++) {
        int i = (first + k) % N;
        char path[512];
        uint64_t size = 0;
        if (!plat_font_path(kCjk[i].lang, path, sizeof path) || !(data[i] = plat_file_read(path, &size))) continue;
        if (!font_usable(data[i], size)) {
            rt_log("menu: system font %s left out: the font parser cannot read it (%llu bytes)", path,
                   (unsigned long long)size);
            free(data[i]);
            data[i] = NULL;
            continue;
        }
        merged++;
        ImFontGlyphRangesBuilder b;
        b.AddText(ui_text_in("en", kCjk[i].name));
        if (!strcmp(kCjk[i].lang, lang))
            for (int id = UI_MENU_FIRST; id <= UI_MENU_LAST_ID; id++) b.AddText(ui_text_in(lang, (UiTextId)id));
        b.BuildRanges(&ranges[i]);
        ImFontConfig mc;
        mc.MergeMode = true;
        mc.FontDataOwnedByAtlas = false;
        fa->AddFontFromMemoryTTF(data[i], (int)size, 26.0f * scale, &mc, ranges[i].Data);
    }
    vk_queue_lock();   // the upload submits on the queue and waits for it
    int ok = ImGui_ImplVulkan_CreateFontsTexture();
    vk_queue_unlock();
    fa->ClearInputData();   // the glyphs are in the texture: the font files and the pixels are not needed again
    fa->ClearTexData();
    for (uint8_t *d : data) free(d);
    rt_log("menu: font atlas at %.1f px, language names from %d of %d system fonts", 26.0f * scale, merged, (int)N);
    g_font_scale = ok ? scale : 0;
    g_font_lang = lang;
    return ok;
}

extern "C" void menu_vk_release(void) {
    if (g_ctx_ok) vk_down();
}

// ---- test hooks
// TOTK_MENU_TEST=<frame>[:<frames per page>]: at that presented frame the menu opens on its first tab; each tab stays
// <frames per page> frames (default 30) and its last frame's swapchain image goes to TOTK_MENU_TEST_DIR (default: the
// working directory) as menu-test-<frame>-<page>.png; after the last tab the menu closes.
// TOTK_MENU_TEST_SET=<frame>:<key>=<value>[,<key>=<value>...][;<frame>:...]: cfg_set of each key (TOTK_ prefix
// optional) at that presented frame; changes live settings with no input, menu open or not. totk.ini is written only by
// the pseudo-key SAVE=1 (cfg_save, as a row change does; a failed write shows the menu's save note). VENDOR_ASK=0 or 1 (AMD,
// NVIDIA) stands for the press on a download row of the Advanced tab and VENDOR_ACCEPT=1 for the one on its question; both
// do nothing while that tab is not shown.
enum { TAB_SCREEN, TAB_SCALING, TAB_GAME, TAB_SOUND, TAB_CONTROLS, TAB_MENU, TAB_CHEATS, TAB_ADVANCED, TAB_NETWORK, TAB_COUNT };
static int menu_tab_count(void) { return raiders() ? TAB_COUNT : TAB_NETWORK; }
enum { TEST_PAGE_FRAMES = 30, TEST_SETS = 16 };
struct TestSet { uint64_t frame; char key[64], value[64]; };
static struct {
    int parsed;
    uint64_t at;          // TOTK_MENU_TEST frame; 0 none
    uint64_t per_page;
    uint64_t opened;      // the frame the hook opened the menu; 0 not yet
    int page;             // the tab being shot; -1 none
    TestSet sets[TEST_SETS];
    int n_sets, next_set; // TOTK_MENU_TEST_SET, in frame order
} g_test = {0, 0, 0, 0, -1, {}, 0, 0};

static void test_parse(void) {
    g_test.parsed = 1;
    if (const char *e = cfg_get("TOTK_MENU_TEST")) {
        long long at = atoll(e), per = 0;
        if (const char *c = strchr(e, ':')) per = atoll(c + 1);
        g_test.at = at > 0 ? (uint64_t)at : 0;
        g_test.per_page = per > 0 ? (uint64_t)per : TEST_PAGE_FRAMES;
    }
    const char *s = cfg_get("TOTK_MENU_TEST_SET");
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
                snprintf(t.key, sizeof t.key, "%s%.*s", strncmp(s, "TOTK_", 5) ? "TOTK_" : "", kn, s);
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

static int g_vendor_ask = -1;       // the maker whose download was asked for on the Advanced tab
static bool g_vendor_accept;        // only from the test hook

static void test_apply_sets(uint64_t frame) {
    for (; g_test.next_set < g_test.n_sets && g_test.sets[g_test.next_set].frame <= frame; g_test.next_set++) {
        const TestSet &t = g_test.sets[g_test.next_set];
        rt_log("menu: test hook: frame %llu: %s=%s", (unsigned long long)frame, t.key, t.value);
        if (!strcmp(t.key, "TOTK_SAVE")) rt_log("menu: test hook: cfg_save %s", cfg_save() ? "wrote" : "failed");
        else if (!strcmp(t.key, "TOTK_VENDOR_ASK")) g_vendor_ask = atoi(t.value) == 1;
        else if (!strcmp(t.key, "TOTK_VENDOR_ACCEPT")) g_vendor_accept = true;
        else cfg_set(t.key, t.value);
    }
}

// ---- the lists the Screen and Game tabs build
enum { MAX_GPUS = 8 };
static char g_gpu_names[MAX_GPUS][VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
static int g_gpu_n = -1;   // -1: not listed yet
static VkInstance g_instance;   // the renderer's, for row_gpu

// The Vulkan devices by name, in vkEnumeratePhysicalDevices order, each name once: a GPU the loader lists twice (an old
// driver's ICD left behind) is one choice, and vk_device.c pick_device keeps its newer driver.
static void list_gpus(VkInstance inst) {
    if (g_gpu_n >= 0) return;
    VkPhysicalDevice pd[MAX_GPUS];
    uint32_t n = MAX_GPUS;
    if (vkEnumeratePhysicalDevices(inst, &n, pd) < 0) n = 0;   // VK_INCOMPLETE keeps the first MAX_GPUS
    int k = 0;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        int seen = 0;
        for (int j = 0; j < k; j++) seen |= !strcmp(g_gpu_names[j], p.deviceName);
        if (!seen) snprintf(g_gpu_names[k++], sizeof g_gpu_names[0], "%s", p.deviceName);
    }
    g_gpu_n = k;
}

// Window sizes: the common 16:9 sizes that fit the monitor, the 1920x1080 default, the common 21:9 and 32:9 monitor
// sizes that fit it, the monitor's own size and the current size, in order of area. An ultrawide screen's size was
// missing from the list, so 3440x1440 or 3840x1600 could not be picked as a window (issue #13).
static const int kSizes[][2] = {{1280, 720}, {1366, 768}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3200, 1800},
                                {3840, 2160}};
static const int kWideSizes[][2] = {{2560, 1080}, {3440, 1440}, {3840, 1600}, {5120, 2160}, {3840, 1080},
                                    {5120, 1440}};
enum { MAX_SIZES = sizeof kSizes / sizeof *kSizes + sizeof kWideSizes / sizeof *kWideSizes + 2 };

// Puts w x h into sz (n entries, sorted by area) unless it is there already.
static void size_insert(int (*sz)[2], int *n, int w, int h) {
    for (int i = 0; i < *n; i++)
        if (sz[i][0] == w && sz[i][1] == h) return;
    int at = *n;
    while (at > 0 && ((long)sz[at - 1][0] * sz[at - 1][1] > (long)w * h ||
                      ((long)sz[at - 1][0] * sz[at - 1][1] == (long)w * h && sz[at - 1][0] > w)))
        at--;
    memmove(sz[at + 1], sz[at], sizeof sz[0] * (*n - at));
    sz[at][0] = w, sz[at][1] = h, (*n)++;
}

static void row_window_size(void) {
    if (gfx_cfg_fullscreen()) opt_disable_next(UI_MENU_WINDOWED_ONLY);
    int sz[MAX_SIZES][2], n = 0, mw = 0, mh = 0, cw = 0, ch = 0;
    int have = gfx_window_monitor_size(&mw, &mh);
    int cur_ok = sscanf(cfg_value("TOTK_WINDOW_SIZE"), "%dx%d", &cw, &ch) == 2;
    for (size_t i = 0; i < sizeof kSizes / sizeof *kSizes; i++) {
        int w = kSizes[i][0], h = kSizes[i][1];
        if (have && (w > mw || h > mh) && !(w == 1920 && h == 1080)) continue;
        size_insert(sz, &n, w, h);
    }
    if (have) {   // wide sizes only where the monitor holds them: a 16:9 screen gets no wider list than before
        for (size_t i = 0; i < sizeof kWideSizes / sizeof *kWideSizes; i++)
            if (kWideSizes[i][0] <= mw && kWideSizes[i][1] <= mh) size_insert(sz, &n, kWideSizes[i][0], kWideSizes[i][1]);
        if (mw >= 640 && mh >= 360 && mw <= 7680 && mh <= 4320) size_insert(sz, &n, mw, mh);   // gfx_window.c's bounds
    }
    if (cur_ok) size_insert(sz, &n, cw, ch);
    char vals[MAX_SIZES][24], shown[MAX_SIZES][32];
    const char *pv[MAX_SIZES], *pn[MAX_SIZES];
    for (int i = 0; i < n; i++) {
        snprintf(vals[i], sizeof vals[i], "%dx%d", sz[i][0], sz[i][1]);
        snprintf(shown[i], sizeof shown[i], "%d × %d", sz[i][0], sz[i][1]);   // U+00D7, the multiplication sign
        pv[i] = vals[i];
        pn[i] = shown[i];
    }
    opt_choice_list("TOTK_WINDOW_SIZE", UI_MENU_WINDOW_SIZE, pv, pn, n, UI_MENU_WINDOW_SIZE_DESC);
}

// The game resolution (resolution.c): 16:9 sizes from its smallest, 1280x720 (for weak GPUs), up, the common 21:9 and
// 32:9 monitor sizes and the 16:10 screens of the Steam Deck, handhelds and laptops (the camera and the HUD follow
// another shape, resolution.c res_init; the installer lays the HUD out for each, installer/steps.py ASPECT_SIZES), and
// the current value when it is another size.
static void row_output_res(void) {
    if (!rt_game_version) return;  // Bananza's resolution row is beside its ultrawide setting.
    static const char *const vals[] = {"1280x720", "1600x900", "1920x1080", "2560x1440", "3200x1800", "3840x2160",
                                       "2560x1080", "3440x1440", "3840x1600", "5120x2160", "3840x1080", "5120x1440",
                                       "1280x800", "1680x1050", "1920x1200", "2560x1600"};
    enum { N = sizeof vals / sizeof *vals };
    char shown[N][32];
    const char *names[N];
    for (int i = 0; i < N; i++) {
        int w = 0, h = 0;
        sscanf(vals[i], "%dx%d", &w, &h);
        snprintf(shown[i], sizeof shown[i], "%d × %d", w, h);   // U+00D7, the multiplication sign
        names[i] = shown[i];
    }
    opt_choice_list("TOTK_OUTPUT_RES", UI_MENU_OUTPUT_RES, vals, names, N, UI_MENU_OUTPUT_RES_DESC);
}

// The resolution is always editable. Ultrawide selects the available aspect
// ratios; switching it keeps the nearest render height, preferring the monitor's
// aspect when widening. Window dimensions do not change the render resolution.
static void rows_dkb_wide(void) {
    // The game's fixed 200 MiB render-target pool is grown by the dkbwide patch
    // (runtime/dkb_wide.c dkb_wide_pool_bytes), so these sizes work on 1.0.0; tested on
    // one NVIDIA GPU. 3.2.0 has the same patch ported but is untested.
    static const char *const standard[] = {"1280x720", "1600x900", "1920x1080", "2560x1440", "2880x1620", "3840x2160"};
    static const char *const wide[] = {"2560x1080", "3440x1440", "3840x1600", "5120x2160", "3840x1080", "5120x1440"};
    bool enabled = cfg_bool("TOTK_ULTRAWIDE");
    const char *const *sizes = enabled ? wide : standard;
    int count = enabled ? sizeof wide / sizeof *wide : sizeof standard / sizeof *standard;
    opt_choice_list("TOTK_OUTPUT_RES", UI_MENU_WIDE_RES, sizes, sizes, count, UI_MENU_WIDE_RES_DESC);
    row_window_size();
    bool changed = opt_toggle("TOTK_ULTRAWIDE", UI_MENU_ULTRAWIDE, UI_MENU_ULTRAWIDE_DESC);
    enabled = cfg_bool("TOTK_ULTRAWIDE");
    sizes = enabled ? wide : standard;
    count = enabled ? sizeof wide / sizeof *wide : sizeof standard / sizeof *standard;
    if (changed && !cfg_from_env("TOTK_OUTPUT_RES")) {
        int old_w = 0, old_h = 1080, mw = 0, mh = 0, best = 0;
        sscanf(cfg_value("TOTK_OUTPUT_RES"), "%dx%d", &old_w, &old_h);
        double aspect = 3440.0 / 1440;
        if (gfx_window_monitor_size(&mw, &mh) && mh > 0 && mw * 9 > mh * 16) aspect = (double)mw / mh;
        double best_score = 1e20;
        for (int i = 0; i < count; i++) {
            int w, h;
            sscanf(sizes[i], "%dx%d", &w, &h);
            double score = abs(h - old_h) + (enabled ? fabs((double)w / h - aspect) * 2000 : 0);
            if (score < best_score) best = i, best_score = score;
        }
        cfg_set("TOTK_OUTPUT_RES", sizes[best]);
        opt_save_soon();
    }
    static const char *const positions[] = {"edges", "centered"};
    const char *names[] = {menu_text(UI_MENU_HUD_EDGES), menu_text(UI_MENU_HUD_CENTERED)};
    if (!cfg_bool("TOTK_ULTRAWIDE")) opt_disable_next(UI_MENU_WIDE_DISABLED);
    opt_choice_list("TOTK_HUD_POSITION", UI_MENU_HUD_POSITION, positions, names, 2, UI_MENU_HUD_POSITION_DESC);
}

static void row_render_scale(void) {
    static const char *const vals[] = {"game", "50", "59", "67", "75", "77", "100", "125", "150", "200"};
    // AMD's FSR 1 quality modes; they are brand names, so they stay untranslated
    static const char *const fsr[] = {"", " (Performance)", " (Balanced)", " (Quality)", "", " (Ultra quality)"};
    enum { N = sizeof vals / sizeof *vals };
    char shown[N][40];
    const char *names[N];
    names[0] = menu_text(UI_MENU_RENDER_SCALE_GAME);
    for (int i = 1; i < N; i++) {
        snprintf(shown[i], sizeof shown[i], "%s %%%s", vals[i], i < 6 ? fsr[i] : "");
        names[i] = shown[i];
    }
    opt_choice_list("TOTK_RENDER_SCALE", UI_MENU_RENDER_SCALE, vals, names, N, UI_MENU_RENDER_SCALE_DESC);
}

// The choice is saved as the device's name (TOTK_GPU_NAME), not its index: the loader's order can differ from one start
// to the next (a hybrid laptop, a vendor's switchable-graphics layer, a driver installed or removed), and an index then
// names another GPU, so a pick seemed to take only after a few restarts. Choosing clears an index left in totk.ini by
// an older build; that index alone still shows here until a name is chosen.
static void row_gpu(void) {
    const char *vals[MAX_GPUS + 1], *names[MAX_GPUS + 1];
    vals[0] = "";
    names[0] = menu_text(UI_MENU_GPU_AUTO);
    for (int i = 0; i < g_gpu_n; i++) vals[i + 1] = names[i + 1] = g_gpu_names[i];
    int cur = -1;
    const char *name = cfg_get("TOTK_GPU_NAME"), *index = cfg_get("TOTK_GPU_INDEX");
    if (name && *name) {
        for (int i = 0; i < g_gpu_n && cur < 0; i++)
            if (!strcmp(g_gpu_names[i], name)) cur = i + 1;
    } else if (index && *index) {
        // The index counts every device, the list each name once: find the name the index stood for.
        VkPhysicalDevice pd[MAX_GPUS];
        uint32_t n = MAX_GPUS;
        int want = atoi(index);
        if (g_instance && vkEnumeratePhysicalDevices(g_instance, &n, pd) >= 0 && want >= 0 && (uint32_t)want < n) {
            VkPhysicalDeviceProperties p;
            vkGetPhysicalDeviceProperties(pd[want], &p);
            for (int i = 0; i < g_gpu_n && cur < 0; i++)
                if (!strcmp(g_gpu_names[i], p.deviceName)) cur = i + 1;
        }
    } else cur = 0;
    if (opt_choice_list("TOTK_GPU_NAME", UI_MENU_GPU, vals, names, g_gpu_n + 1, UI_MENU_GPU_DESC, cur, NULL)) {
        static const char *const index_key[] = {"GPU_INDEX"};
        cfg_reset(index_key, 1);
    }
}

// The game language: one entry per language TotK ships (a Switch code that names it), each under its own name. The
// Switch's Portuguese is not among them.
static void row_game_lang(void) {
    static const struct { const char *code; UiTextId name; } langs[] = {
        {"en-US", UI_MENU_LANGNAME_EN}, {"ja", UI_MENU_LANGNAME_JA}, {"fr", UI_MENU_LANGNAME_FR},
        {"de", UI_MENU_LANGNAME_DE}, {"it", UI_MENU_LANGNAME_IT}, {"es", UI_MENU_LANGNAME_ES},
        {"nl", UI_MENU_LANGNAME_NL}, {"ru", UI_MENU_LANGNAME_RU},
        {"zh-Hans", UI_MENU_LANGNAME_ZH_HANS}, {"zh-Hant", UI_MENU_LANGNAME_ZH_HANT}, {"ko", UI_MENU_LANGNAME_KO},
    };
    enum { N = sizeof langs / sizeof *langs + 1 };
    const char *vals[N], *names[N];
    vals[0] = "";
    names[0] = menu_text(UI_MENU_GAME_LANG_AUTO);
    const char *now = cfg_value("TOTK_LANG");
    int cur = *now ? -1 : 0;
    for (int i = 1; i < N; i++) {
        vals[i] = langs[i - 1].code;
        names[i] = menu_text(langs[i - 1].name);
        if (*now && !strcmp(ui_text_lang(now), ui_text_lang(vals[i]))) cur = i;   // en-GB is English too
    }
    opt_choice_list("TOTK_LANG", UI_MENU_GAME_LANG, vals, names, N, UI_MENU_GAME_LANG_DESC, cur);
}

// The frame limit (frame_rate.c): unset, the older fps60 = 0 still means 30. The monitor choice shows the rate it gives.
static void row_fps_limit() {
    // 40 and 45: the Steam Deck's screen runs at 40 to 60 Hz (the OLED to 90); 40 divides 40 and 120 Hz evenly
    static const char *const vals[] = {"30", "40", "45", "60", "90", "120", "144", "display", "unlimited"};
    static const UiTextId ids[] = {UI_MENU_FPS_30, UI_MENU_FPS_40,  UI_MENU_FPS_45,  UI_MENU_FPS_60,
                                   UI_MENU_FPS_90, UI_MENU_FPS_120, UI_MENU_FPS_144, UI_MENU_FPS_DISPLAY,
                                   UI_MENU_FPS_UNLIMITED};
    enum { N = sizeof vals / sizeof *vals };
    const char *names[N];
    for (int i = 0; i < N; i++) names[i] = menu_text(ids[i]);
    static char display[64];
    double hz = gfx_window_refresh_hz();
    if (hz > 0) {
        snprintf(display, sizeof display, menu_text(UI_MENU_FPS_DISPLAY_HZ), hz);
        names[N - 2] = display;
    }
    if (raiders()) {
        // The row stays in a build whose game version has no speed correction (recomp/raiders_timing.py knows the
        // update 65536 only) and says why it does nothing: there every frame is one game step.
        if (rt_patch_set("raiderstick") < 0) opt_disable_next(UI_MENU_RAIDERS_LIMIT_VERSION);
        else if (!raiders_tick_active()) opt_disable_next(UI_MENU_RAIDERS_LIMIT_DISABLED);
    } else if (!rt_game_version && !frame_step_realtime()) opt_disable_next(UI_MENU_FPS_NEEDS_REALTIME);
    const char *set = cfg_get("TOTK_FPS_LIMIT"), *old = cfg_get("TOTK_FPS60");
    int cur = (!set || !*set) && old && !strcmp(old, "0") ? 0 : -1;
    if (raiders()) {
        const char *choices[] = {names[0], names[1], names[2], names[3], names[4], names[5], names[6],
                                 "165 FPS", "180 FPS", "240 FPS", "360 FPS", names[N - 2], names[N - 1]};
        static const char *const caps[] = {"30", "40", "45", "60", "90", "120", "144", "165", "180", "240",
                                           "360", "display", "unlimited"};
        opt_choice_list("TOTK_FPS_LIMIT", UI_MENU_FPS_LIMIT, caps, choices, IM_ARRAYSIZE(caps),
                        UI_MENU_RAIDERS_LIMIT_DESC, cur);
        return;
    }
    opt_choice_list("TOTK_FPS_LIMIT", UI_MENU_FPS_LIMIT, vals, names, N,
                    rt_game_version ? UI_MENU_FPS_LIMIT_DESC : UI_MENU_DKB_FPS_LIMIT_DESC, cur);
}

// The menu's name of a TOTK_VK_PRESENT mode (gfx_window_present_mode); NULL for another.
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
    if (!*got || !strcmp(got, cfg_value("TOTK_VK_PRESENT")) || !name) return nullptr;
    static char note[96];
    snprintf(note, sizeof note, menu_text(UI_MENU_PRESENT_IN_USE), name);
    return note;
}

// ---- the tabs
// Colour adjustment (vk_color.c): a profile writes the four values (STS78721's presets, issue #136); moving one of them
// makes the profile Custom.
static void rows_color(void) {
    static const struct { const char *name, *b, *c, *s, *g; } presets[] = {
        {"default", "0", "100", "100", "1"}, {"vivid", "0", "115", "135", "0.95"}, {"clarity", "2", "110", "115", "1"}};
    static const UiTextId names[] = {UI_MENU_COLOR_DEFAULT, UI_MENU_COLOR_VIVID, UI_MENU_COLOR_CLARITY,
                                     UI_MENU_COLOR_CUSTOM};
    opt_group(UI_MENU_COLOR);
    if (opt_choice("TOTK_COLOR_PRESET", UI_MENU_COLOR_PRESET, names, 4, UI_MENU_COLOR_PRESET_DESC)) {
        const char *p = cfg_value("TOTK_COLOR_PRESET");
        for (const auto &e : presets)
            if (!strcmp(p, e.name)) {
                cfg_set("TOTK_COLOR_BRIGHTNESS", e.b), cfg_set("TOTK_COLOR_CONTRAST", e.c);
                cfg_set("TOTK_COLOR_SATURATION", e.s), cfg_set("TOTK_COLOR_GAMMA", e.g);
                cfg_save();
            }
    }
    bool moved = opt_slider("TOTK_COLOR_BRIGHTNESS", UI_MENU_COLOR_BRIGHTNESS, -30, 30, UI_MENU_COLOR_BRIGHTNESS_DESC, 1,
                            "%+.0f %%");
    moved |= opt_slider("TOTK_COLOR_CONTRAST", UI_MENU_COLOR_CONTRAST, 70, 150, UI_MENU_COLOR_CONTRAST_DESC, 5, "%.0f %%");
    moved |= opt_slider("TOTK_COLOR_SATURATION", UI_MENU_COLOR_SATURATION, 50, 200, UI_MENU_COLOR_SATURATION_DESC, 5,
                        "%.0f %%");
    moved |= opt_slider("TOTK_COLOR_GAMMA", UI_MENU_COLOR_GAMMA, 0.8f, 1.2f, UI_MENU_COLOR_GAMMA_DESC, 0.02f, "%.2f");
    if (moved && strcmp(cfg_value("TOTK_COLOR_PRESET"), "custom")) {
        cfg_set("TOTK_COLOR_PRESET", "custom");
        cfg_save();
    }
}

// TOTK_FULLSCREEN follows the row, so the older key and the profiles that set it stay true to the window.
static void row_window_mode(void) {
    static const char *const vals[] = {"windowed", "borderless", "fullscreen"};
    const char *names[] = {menu_text(UI_MENU_WINDOW_MODE_WINDOWED), menu_text(UI_MENU_WINDOW_MODE_BORDERLESS),
                           menu_text(UI_MENU_WINDOW_MODE_FULLSCREEN)};
    if (opt_choice_list("TOTK_WINDOW_MODE", UI_MENU_WINDOW_MODE, vals, names, 3, UI_MENU_WINDOW_MODE_DESC,
                        gfx_cfg_window_mode()))
        cfg_set("TOTK_FULLSCREEN", gfx_cfg_window_mode() ? "1" : "0");   // the save is already scheduled
}

static void tab_screen(float scale) {
    opt_begin("##screen", scale);
    row_window_mode();
    if (raiders()) row_fps_limit();
    row_output_res();
    if (!rt_game_version && !raiders()) rows_dkb_wide();
    else row_window_size();
    static const UiTextId present[] = {UI_MENU_PRESENT_MAILBOX, UI_MENU_PRESENT_VSYNC, UI_MENU_PRESENT_IMMEDIATE};
    opt_choice("TOTK_VK_PRESENT", UI_MENU_PRESENT, present, 3, UI_MENU_PRESENT_DESC, present_note());
    row_gpu();
    static const UiTextId perf[] = {UI_MENU_PERF_OFF, UI_MENU_PERF_FPS, UI_MENU_PERF_FULL};
    opt_choice("TOTK_PERF_OVERLAY", UI_MENU_PERF_OVERLAY, perf, 3, UI_MENU_PERF_OVERLAY_DESC);
    opt_group(UI_MENU_GRAPHICS);
    static const UiTextId smaa[] = {UI_MENU_OFF, UI_MENU_SMAA_LOW, UI_MENU_SMAA_MEDIUM, UI_MENU_SMAA_HIGH};
    opt_choice("TOTK_SMAA", UI_MENU_SMAA, smaa, 4, UI_MENU_SMAA_DESC);
    static const UiTextId aspect[] = {UI_MENU_ASPECT_FIT, UI_MENU_ASPECT_STRETCH};
    opt_choice("TOTK_ASPECT", UI_MENU_ASPECT, aspect, 2, UI_MENU_ASPECT_DESC);
    if (!raiders()) opt_slider("TOTK_FOV", UI_MENU_FOV, 70, 140, UI_MENU_FOV_DESC, 5, "%.0f %%");
    rows_color();
    opt_group(UI_MENU_HDR_GROUP);
    opt_toggle("TOTK_HDR", UI_MENU_HDR, UI_MENU_HDR_DESC);
    // only where native HDR can be in effect (ov_gfx.c hdr_native_on)
    if (raiders() || !strcmp(rt_game_target, "dkb458752")) opt_toggle("TOTK_HDR_NATIVE", UI_MENU_HDR_NATIVE, UI_MENU_HDR_NATIVE_DESC);
    opt_slider("TOTK_HDR_PEAK_NITS", UI_MENU_HDR_PEAK, 400, 10000, UI_MENU_HDR_PEAK_DESC, 50, "%.0f");
    opt_slider("TOTK_HDR_GAME_NITS", UI_MENU_HDR_GAME, 80, 500, UI_MENU_HDR_GAME_DESC, 5, "%.0f");
    opt_slider("TOTK_HDR_UI_NITS", UI_MENU_HDR_UI, 80, 500, UI_MENU_HDR_UI_DESC, 5, "%.0f");
    opt_end();
}

// Frame generation and upscaling: what makes frames or pixels the game did not draw itself.
static char g_sizes[160];    // the 3D's, the game picture's and the window's size (sizes_note)
static bool g_one_to_one;    // the game picture is shown pixel for pixel

static const char *upscaler_name(int state) {   // of gfx_upscaler_state
    return state == 3 ? menu_text(UI_MENU_FRAME_GEN_FSR3) : state == 4 ? menu_text(UI_MENU_FRAME_GEN_FSR4)
                                                                       : menu_text(UI_MENU_RAIDERS_UPSCALER_DLSS);
}

// What works in place of the upscaler that was chosen, when that is another one; else NULL.
static const char *upscaler_note(void) {
    const char *v = cfg_value("TOTK_RAIDERS_UPSCALER");
    int state = gfx_upscaler_state(), want = !strcmp(v, "fsr3") ? 3 : !strcmp(v, "fsr4") ? 4 : !strcmp(v, "dlss") ? 5 : 0;
    if (!want || !state || state == want) return nullptr;
    static char note[96];
    snprintf(note, sizeof note, menu_text(UI_MENU_PAD_LAYOUT_IN_USE), state < 0 ? menu_text(UI_MENU_UPSCALER_FSR) : upscaler_name(state));
    return note;
}

// Raiders' picture from the 3D to the window, in that order, each with what enlarges it.
static void rows_raiders_picture(void) {
    // ov_system.c ov_graphics_scale: the display class the game sizes its output for
    // a wide size replaces the class (except handheld, where raiders_wide_decide leaves it off)
    if (strcmp(cfg_value("TOTK_RAIDERS_WIDE"), "off") && strcmp(cfg_value("TOTK_OPERATION_MODE"), "handheld"))
        opt_disable_next(UI_MENU_RAIDERS_WIDE_SETS);
    static const char *const vals[] = {"720p", "900p", "1080p", "1440p", "2160p"};
    static const char *const names[] = {"720p", "900p", "1080p", "1440p", "4K (2160p)"};
    opt_choice_list("TOTK_RAIDERS_RES", UI_MENU_RAIDERS_RES, vals, names, 5, UI_MENU_RAIDERS_RES_DESC);
    // resolution.c raiders_wide_init: a wide output in the game's own resolution table, the cameras widened
    static const char *const wide_vals[] = {"off", "21:9", "3440x1440", "3840x1600", "3840x1620", "32:9", "3840x1080"};
    const char *wide_names[] = {menu_text(UI_MENU_OFF), "21:9 (2560 x 1080)", "21:9 (3440 x 1440)",
                                "21:9 (3840 x 1600)", "21:9 (3840 x 1620)", "32:9 (3072 x 864)", "32:9 (3840 x 1080)"};
    opt_choice_list("TOTK_RAIDERS_WIDE", UI_MENU_RAIDERS_WIDE, wide_vals, wide_names, 7, UI_MENU_RAIDERS_WIDE_DESC);
    // resolution.c (full, made at the start) and raiders_3d.c (the others, live)
    const char *mode[5], *mode_name[5];
    int n = 0;
    auto add = [&](const char *v, UiTextId name) { mode[n] = v, mode_name[n++] = menu_text(name); };
    const char *now = cfg_value("TOTK_RAIDERS_3D");
    add("full", UI_MENU_RAIDERS_3D_FULL), add("game", UI_MENU_RAIDERS_3D_GAME);
    if (raiders_3d_live()) {
        add("balanced", UI_MENU_RAIDERS_3D_BALANCED), add("performance", UI_MENU_RAIDERS_3D_PERFORMANCE);
        // a third of anything below 4K is too little to make a picture of
        if (!strcmp(now, "ultra") || !strcmp(cfg_value("TOTK_RAIDERS_RES"), "2160p")) add("ultra", UI_MENU_RAIDERS_3D_ULTRA);
    }
    opt_choice_list("TOTK_RAIDERS_3D", UI_MENU_RAIDERS_3D, mode, mode_name, n, UI_MENU_RAIDERS_3D_DESC, -1,
                    !strcmp(now, "full") == !raiders_scene_full() ? menu_text(UI_MENU_AFTER_RESTART) : nullptr);
    static const UiTextId kind[] = {UI_MENU_UPSCALER_FSR, UI_MENU_FRAME_GEN_FSR3, UI_MENU_FRAME_GEN_FSR4, UI_MENU_RAIDERS_UPSCALER_DLSS};
    opt_choice("TOTK_RAIDERS_UPSCALER", UI_MENU_RAIDERS_UPSCALER, kind, IM_ARRAYSIZE(kind), UI_MENU_RAIDERS_UPSCALER_DESC,
               upscaler_note());
}

static void tab_scaling(float scale) {
    opt_begin("##scaling", scale);
    if (raiders()) {
        static const UiTextId fg[] = {UI_MENU_OFF, UI_MENU_FRAME_GEN_2X, UI_MENU_FRAME_GEN_FSR3, UI_MENU_FRAME_GEN_FSR4};
        opt_choice("TOTK_FRAME_GEN", UI_MENU_FRAME_GEN, fg, IM_ARRAYSIZE(fg), UI_MENU_FRAME_GEN_DESC);
        // vk_object_motion.c: only FSR reads motion vectors, so it is off without FSR and comes on with it unless turned off
        // unless an upscaler needs them (vk_frame_inputs.c)
        if (strcmp(cfg_value("TOTK_RAIDERS_UPSCALER"), "fsr1")) opt_disable_next(UI_MENU_OBJECT_MOTION_HELD, false, true);
        else if (strncmp(cfg_value("TOTK_FRAME_GEN"), "fsr", 3)) opt_disable_next(UI_MENU_OBJECT_MOTION_DISABLED, true);
        opt_toggle("TOTK_OBJECT_MOTION", UI_MENU_OBJECT_MOTION, UI_MENU_OBJECT_MOTION_DESC);
    }
    opt_group(UI_MENU_UPSCALING);
    if (rt_game_version) row_render_scale();   // TotK only: Bananza's and Raiders' 3D size is the game's own
    if (raiders()) {
        if (g_sizes[0]) opt_line(g_sizes);
        rows_raiders_picture();
        if (g_one_to_one) opt_disable_next(UI_MENU_UPSCALER_UNUSED);
    }
    static const UiTextId up[] = {UI_MENU_UPSCALER_FSR, UI_MENU_UPSCALER_BILINEAR};
    opt_choice("TOTK_UPSCALER", UI_MENU_UPSCALER, up, 2, UI_MENU_UPSCALER_DESC);
    opt_slider("TOTK_SHARPNESS", UI_MENU_SHARPNESS, 0, 100, UI_MENU_SHARPNESS_DESC, 5, "%.0f %%");
    opt_end();
}

static void tab_game(float scale) {
    opt_begin("##game", scale);
    if (!raiders()) {   // the frame limit and the clock follow Bananza's timing patch
        row_fps_limit();
        opt_toggle("TOTK_REALTIME", UI_MENU_REALTIME,
                   rt_game_version ? UI_MENU_REALTIME_DESC : UI_MENU_DKB_REALTIME_DESC);
        opt_toggle("TOTK_CLOTH_REALTIME", UI_MENU_CLOTH_REALTIME, UI_MENU_CLOTH_REALTIME_DESC);
        opt_toggle("TOTK_HIGHFPS_FIX", UI_MENU_HIGHFPS_FIX, UI_MENU_HIGHFPS_FIX_DESC);
    }
    row_game_lang();
    static const UiTextId mode[] = {UI_MENU_MODE_DOCKED, UI_MENU_MODE_HANDHELD};
    opt_choice("TOTK_OPERATION_MODE", UI_MENU_OPERATION_MODE, mode, 2, UI_MENU_OPERATION_MODE_DESC);
    opt_toggle("TOTK_ASSUME_FOCUS", UI_MENU_ASSUME_FOCUS, UI_MENU_ASSUME_FOCUS_DESC);
    opt_end();
}

static void tab_sound(float scale) {
    opt_begin("##sound", scale);
    opt_slider("TOTK_VOLUME", UI_MENU_VOLUME, 0, 100, UI_MENU_VOLUME_DESC, 5, "%.0f %%");
    static const UiTextId channels[] = {UI_MENU_CHANNELS_AUTO, UI_MENU_CHANNELS_STEREO, UI_MENU_CHANNELS_51};
    opt_choice("TOTK_AUDIO_CHANNELS", UI_MENU_AUDIO_CHANNELS, channels, 3, UI_MENU_AUDIO_CHANNELS_DESC);
    opt_end();
}

// The note under the layout. Xbox prompts (the Nintendo layout with the A/B and X/Y prompts swapped, romfs.c
// overlay_init), PC prompts (the keyboard and mouse) and PlayStation prompts change the buttons at once but the prompts
// only at the next start: "files missing" without the choice's romfs-patches-xbox, -pc or -ps, "prompts change after
// restart" while the prompts in use differ from the choice or were drawn again for changed bindings (romfs.c
// romfs_prompts_follow; "being made in the background" while that runs), "could not draw" when that failed. Automatic or
// PC prompts with a gamepad connected: "in use: Xbox". NULL otherwise.
static const char *pad_layout_note(void) {
    const char *value = cfg_value("TOTK_PAD_LAYOUT");
    bool xbox = !strcasecmp(value, "xbox_prompts"), pc = !strcasecmp(value, "pc_prompts"),
         ps = !strcasecmp(value, "ps_prompts");
    if ((xbox && !romfs_xbox_prompts_ready()) || (pc && !romfs_pc_prompts_ready()) || (ps && !romfs_ps_prompts_ready()))
        return menu_text(UI_MENU_PAD_LAYOUT_PROMPTS_MISSING);
    int redraw = romfs_prompts_redraw_state();
    if (redraw < 0) return menu_text(UI_MENU_PAD_LAYOUT_PROMPTS_REDRAW_FAILED);
    if (redraw == 1) return menu_text(UI_MENU_PAD_LAYOUT_PROMPTS_PREPARING);   // as TotK Recomp's prompts note
    if (xbox != (romfs_xbox_prompts_active() != 0) || pc != (romfs_pc_prompts_active() != 0) ||
        ps != (romfs_ps_prompts_active() != 0) || redraw > 0)
        return menu_text(UI_MENU_PAD_LAYOUT_PROMPTS_RESTART);
    int got = input_pad_layout();
    if (got < 0 || (strcmp(value, "auto") && !pc)) return nullptr;
    static char note[96];
    snprintf(note, sizeof note, menu_text(UI_MENU_PAD_LAYOUT_IN_USE),
             menu_text(got == PAD_LAYOUT_XBOX ? UI_MENU_PAD_LAYOUT_XBOX : UI_MENU_PAD_LAYOUT_NINTENDO));
    return note;
}

// Measures the controller's gyro bias (motion_fusion.c calibrate) and shows how it went.
static void row_gyro_calibration(void) {
    if (!input_motion_enabled()) return;
    int s = motion_calib_state(motion_global(), kern_now_ns());
    const char *value = s == MOTION_CALIB_RUNNING  ? menu_text(UI_MENU_GYRO_CALIB_RUNNING)
                        : s == MOTION_CALIB_DONE   ? menu_text(UI_MENU_GYRO_CALIB_DONE)
                        : s == MOTION_CALIB_FAILED ? menu_text(UI_MENU_GYRO_CALIB_FAILED)
                                                   : "";
    if (!opt_button("##gyro_calib", UI_MENU_GYRO_CALIB, UI_MENU_GYRO_CALIB_DESC, value) || s == MOTION_CALIB_RUNNING) return;
    input_motion_start();   // a game that has not asked for motion yet: nothing reads the sensors before this
    motion_calibrate(motion_global(), kern_now_ns());
}

// The dumps of the amiibo folder (ov_nfp.c), listed again each second so a file dropped there shows up.
static void row_amiibo() {
    enum { MAX_DUMPS = 64 };
    static char files[MAX_DUMPS][128];
    static int n;
    static double next;
    if (ImGui::GetTime() >= next) {
        next = ImGui::GetTime() + 1;
        n = 0;
        char dir[PLAT_PATH_MAX];
        if (ov_amiibo_dir(dir, sizeof dir))
            plat_file_list(dir, ".bin", [](const char *name, void *) -> int {
                if (strlen(name) < sizeof files[0]) strcpy(files[n++], name);
                return n < MAX_DUMPS;
            }, nullptr);
    }
    const char *vals[MAX_DUMPS + 1] = {""}, *names[MAX_DUMPS + 1] = {menu_text(UI_MENU_OFF)};
    const char *now = cfg_value("TOTK_AMIIBO");
    int cur = *now ? -1 : 0;
    for (int i = 0; i < n; i++) {
        vals[i + 1] = names[i + 1] = files[i];
        if (!strcmp(now, files[i])) cur = i + 1;
    }
    opt_choice_list("TOTK_AMIIBO", UI_MENU_AMIIBO, vals, names, n + 1, UI_MENU_AMIIBO_DESC, cur);
}

static void tab_controls(float scale) {
    opt_begin("##controls", scale);
    static const UiTextId layout[] = {UI_MENU_PAD_LAYOUT_AUTO, UI_MENU_PAD_LAYOUT_NINTENDO, UI_MENU_PAD_LAYOUT_XBOX,
                                      UI_MENU_PAD_LAYOUT_XBOX_PROMPTS, UI_MENU_PAD_LAYOUT_PC_PROMPTS,
                                      UI_MENU_PAD_LAYOUT_PS_PROMPTS};
    opt_choice("TOTK_PAD_LAYOUT", UI_MENU_PAD_LAYOUT, layout, 6, UI_MENU_PAD_LAYOUT_DESC, pad_layout_note());
    opt_toggle("TOTK_MOTION", UI_MENU_MOTION, UI_MENU_MOTION_DESC);
    if (input_motion_enabled())
        opt_slider("TOTK_MOTION_TILT", UI_MENU_MOTION_TILT, 0, 90, UI_MENU_MOTION_TILT_DESC, 5, "%.0f\xc2\xb0");
    row_gyro_calibration();
    opt_slider("TOTK_RUMBLE_STRENGTH", UI_MENU_RUMBLE_STRENGTH, 0, 300, UI_MENU_RUMBLE_STRENGTH_DESC, 10, "%.0f %%");
    opt_slider("TOTK_RUMBLE_CURVE", UI_MENU_RUMBLE_CURVE, 0.2f, 1.5f, UI_MENU_RUMBLE_CURVE_DESC, 0.05f, "%.2f");
    opt_toggle("TOTK_RUMBLE_TRIGGERS", UI_MENU_RUMBLE_TRIGGERS, UI_MENU_RUMBLE_TRIGGERS_DESC);
    static const UiTextId adaptive[] = {UI_MENU_OFF, UI_MENU_ADAPTIVE_LIGHT, UI_MENU_ADAPTIVE_STRONG};
    opt_choice("TOTK_ADAPTIVE_TRIGGERS", UI_MENU_ADAPTIVE_TRIGGERS, adaptive, 3, UI_MENU_ADAPTIVE_TRIGGERS_DESC);
    if (raiders()) row_amiibo();
    opt_toggle("TOTK_SWITCH2", UI_MENU_SWITCH2, UI_MENU_SWITCH2_DESC);   // switch2.c, at the next start
    opt_slider("TOTK_STICK_DEADZONE", UI_MENU_STICK_DEADZONE, 0, 50, UI_MENU_STICK_DEADZONE_DESC, 1, "%.0f %%");
    opt_slider("TOTK_CAMERA_SENS_X", UI_MENU_CAMERA_SENS_X, 10, 300, UI_MENU_CAMERA_SENS_X_DESC, 5, "%.0f %%");
    opt_slider("TOTK_CAMERA_SENS_Y", UI_MENU_CAMERA_SENS_Y, 10, 300, UI_MENU_CAMERA_SENS_Y_DESC, 5, "%.0f %%");
    if (!rt_game_version && !raiders()) opt_toggle("TOTK_MOUSE_CAMERA", UI_MENU_MOUSE_CAMERA, UI_MENU_MOUSE_CAMERA_DESC);
    bool raw_orbit = input_raiders_available();
    if (raw_orbit) opt_toggle("TOTK_MOUSE_INVERT_Y", UI_MENU_MOUSE_INVERT_Y, UI_MENU_MOUSE_INVERT_Y_DESC);
    if (!raiders() || raw_orbit) opt_slider("TOTK_MOUSE_SENS", UI_MENU_MOUSE_SENS, 0, 10, UI_MENU_MOUSE_SENS_DESC, 0.1f, "%.1f");
    binds_rows(scale);
    opt_end();
    binds_after_page();
}

// The updater's button, whose value says where it stands, and the switch of the look at start.
static void row_update(void) {
    UpdaterStatus u;
    updater_status(&u);
    char value[128];
    switch (u.state) {
    case UPDATER_CHECKING: snprintf(value, sizeof value, "%s", menu_text(UI_MENU_UPDATE_CHECKING)); break;
    case UPDATER_CURRENT: snprintf(value, sizeof value, "%s", menu_text(UI_MENU_UPDATE_CURRENT)); break;
    case UPDATER_AVAILABLE: snprintf(value, sizeof value, menu_text(UI_MENU_UPDATE_AVAILABLE), u.version); break;
    case UPDATER_DOWNLOADING: snprintf(value, sizeof value, menu_text(UI_MENU_UPDATE_DOWNLOADING), u.percent); break;
    case UPDATER_UNPACKING: snprintf(value, sizeof value, "%s", menu_text(UI_MENU_UPDATE_UNPACKING)); break;
    case UPDATER_READY: snprintf(value, sizeof value, menu_text(UI_MENU_UPDATE_READY), u.version); break;
    case UPDATER_FAILED: snprintf(value, sizeof value, "%s", menu_text(UI_MENU_UPDATE_FAILED)); break;
    case UPDATER_IDLE: snprintf(value, sizeof value, "%s", menu_text(UI_MENU_UPDATE_IDLE)); break;
    default: value[0] = 0; opt_disable_next(UI_MENU_UPDATE_OFF);
    }
    if (opt_button("##update", UI_MENU_UPDATE, UI_MENU_UPDATE_DESC, value) && updater_press()) gfx_window_request_close();
    opt_toggle("TOTK_UPDATE_CHECK", UI_MENU_UPDATE_CHECK, UI_MENU_UPDATE_CHECK_DESC);
}

static void tab_menu(float scale) {
    opt_begin("##menu", scale);
    if (raiders()) row_update();
    static const UiTextId langs[] = {   // in the order of cfg.c's MENU_LANG
        UI_MENU_MENU_LANG_AUTO, UI_MENU_LANGNAME_EN, UI_MENU_LANGNAME_FR, UI_MENU_LANGNAME_DE, UI_MENU_LANGNAME_ES,
        UI_MENU_LANGNAME_IT, UI_MENU_LANGNAME_PT_BR, UI_MENU_LANGNAME_RU, UI_MENU_LANGNAME_JA, UI_MENU_LANGNAME_KO,
        UI_MENU_LANGNAME_ZH_HANS};
    opt_choice("TOTK_MENU_LANG", UI_MENU_MENU_LANG, langs, sizeof langs / sizeof *langs, UI_MENU_MENU_LANG_DESC);
    static const UiTextId themes[] = {UI_MENU_THEME_DK, UI_MENU_THEME_CLASSIC};
    if (!raiders()) opt_choice("TOTK_MENU_THEME", UI_MENU_THEME, themes, 2, UI_MENU_THEME_DESC);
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

// Every setting the menu shows back to its default (the environment's keys stay), written to totk.ini.
static void reset_all(void) {
    const char *keys[192];
    int n = 0;
    for (const CfgMeta *m; n < 192 && (m = cfg_meta_at(n)); n++) keys[n] = m->key;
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

#ifdef _WIN32
// AMD's and NVIDIA's files (vendor_files.c): one row for each maker. A press asks first, a second one while it loads stops it.

static void row_vendor(int vendor, const char *id, UiTextId label, UiTextId desc, UiTextId size) {
    int percent = 0, state = vendor_files_state(vendor, &percent);
    char value[96];
    if (state == VENDOR_LOADING) snprintf(value, sizeof value, "%d %%", percent);
    else snprintf(value, sizeof value, "%s", menu_text(state == VENDOR_HERE     ? UI_MENU_VENDOR_HERE
                                                       : state == VENDOR_FAILED ? UI_MENU_ACTION_FAILED : size));
    if (opt_button(id, label, desc, value)) {
        if (state == VENDOR_LOADING) vendor_files_cancel();
        else if (state != VENDOR_HERE) g_vendor_ask = vendor;
    }
    if (state == VENDOR_FAILED && vendor_files_error()[0]) opt_line(vendor_files_error());
}

static void rows_vendor(void) {
    opt_group(UI_MENU_VENDOR_GROUP);
    row_vendor(VENDOR_AMD, "##vendor_amd", UI_MENU_VENDOR_AMD, UI_MENU_VENDOR_AMD_DESC, UI_MENU_VENDOR_AMD_SIZE);
    row_vendor(VENDOR_NVIDIA, "##vendor_nvidia", UI_MENU_VENDOR_NVIDIA, UI_MENU_VENDOR_NVIDIA_DESC, UI_MENU_VENDOR_NVIDIA_SIZE);
}

// The question before a download, over the menu; Cancel has the cursor first.
static void vendor_confirm(float scale) {
    static int vendor;
    if (g_vendor_ask >= 0) {
        vendor = g_vendor_ask, g_vendor_ask = -1;
        ImGui::OpenPopup("##vendor_confirm");
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("##vendor_confirm", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) return;
    g_modal = true;
    ImGui::PushTextWrapPos(620 * scale);
    ImGui::TextUnformatted(menu_text(vendor == VENDOR_AMD ? UI_MENU_VENDOR_AMD_ASK : UI_MENU_VENDOR_NVIDIA_ASK));
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    bool close = false;
    if (ImGui::Button(menu_text(UI_MENU_RESET_NO))) close = true;
    if (ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
    ImGui::SameLine();
    if (ImGui::Button(menu_text(UI_MENU_VENDOR_LICENCE))) vendor_files_open_licence(vendor);
    ImGui::SameLine();
    if (ImGui::Button(menu_text(UI_MENU_VENDOR_ACCEPT)) || g_vendor_accept) {
        g_vendor_accept = false;
        vendor_files_start(vendor);
        close = true;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) close = true;
    if (close) {
        ImGui::CloseCurrentPopup();
        opt_focus_key(vendor == VENDOR_AMD ? "##vendor_amd" : "##vendor_nvidia");
    }
    ImGui::EndPopup();
}
#endif

static void tab_advanced(float scale) {
    static ActionNote copy_note, log_note;
    opt_begin("##advanced", scale);
    opt_text(UI_MENU_ADV_WARNING, true);

#ifdef _WIN32
    if (raiders()) rows_vendor();
#endif
    if (raiders() && rt_patch_set("raiderstick") >= 0) {
        opt_group(UI_MENU_GROUP_TESTING);
        static const char *const modes[] = {"0", "auto", "once", "2", "3", "4"};
        const char *labels[] = {menu_text(UI_MENU_OFF), menu_text(UI_MENU_AUTO), menu_text(UI_MENU_TICK_ONCE),
                                menu_text(UI_MENU_TICK_TWO), menu_text(UI_MENU_TICK_THREE), menu_text(UI_MENU_TICK_FOUR)};
        const char *mode = cfg_value("TOTK_RAIDERS_TICK");
        int cur = !strcmp(mode, "1") ? 1 : (!strcasecmp(mode, "off") || !strcasecmp(mode, "false") ||
                                           !strcasecmp(mode, "no")) ? 0 : -1;
        opt_choice_list("TOTK_RAIDERS_TICK", UI_MENU_TICK, modes, labels, IM_ARRAYSIZE(modes), UI_MENU_TICK_DESC, cur);
        opt_slider("TOTK_RAIDERS_TICK_SLOW", UI_MENU_TICK_SLOW, 0, 100, UI_MENU_TICK_SLOW_DESC, 1, "%.0f ms");
    }

    opt_group(UI_MENU_GROUP_SCHED);
    static const UiTextId preempt[] = {UI_MENU_PREEMPT_OFF, UI_MENU_PREEMPT_ON, UI_MENU_PREEMPT_INHERIT};   // 0|1|2
    opt_choice("TOTK_ASYNC_PREEMPT", UI_MENU_ASYNC_PREEMPT, preempt, 3, UI_MENU_ASYNC_PREEMPT_DESC);
    opt_toggle("TOTK_REPLAY_ASYNC", UI_MENU_REPLAY_ASYNC, UI_MENU_REPLAY_ASYNC_DESC);
    if (raiders() && raiders_tick_active() && gfx_shadow_storage())
        opt_toggle("TOTK_LOGIC_OVERLAP", UI_MENU_LOGIC_OVERLAP, UI_MENU_LOGIC_OVERLAP_DESC);
    if (rec_off_by_default()) opt_toggle("TOTK_VK_RECORDER", UI_MENU_VK_RECORDER, UI_MENU_VK_RECORDER_DESC);
    if (plat_clock_hold_can()) opt_toggle("TOTK_CLOCK_HOLD", UI_MENU_CLOCK_HOLD, UI_MENU_CLOCK_HOLD_DESC);
    opt_toggle("TOTK_TIMER_1MS", UI_MENU_TIMER_1MS, UI_MENU_TIMER_1MS_DESC);

    opt_group(UI_MENU_GROUP_SHADERS);
    static const UiTextId wait[] = {UI_MENU_PIPE_WAIT_DEFAULT, UI_MENU_PIPE_WAIT_DRAW};
    opt_choice("TOTK_PIPE_WAIT", UI_MENU_PIPE_WAIT, wait, 2, UI_MENU_PIPE_WAIT_DESC);
    static const UiTextId skip[] = {UI_MENU_PIPE_SKIP_STRICT, UI_MENU_PIPE_SKIP_ANY, UI_MENU_PIPE_SKIP_FULLSCREEN};
    opt_choice("TOTK_PIPE_SKIP", UI_MENU_PIPE_SKIP, skip, 3, UI_MENU_PIPE_SKIP_DESC);
    opt_toggle("TOTK_LIB_PREBUILD", UI_MENU_LIB_PREBUILD, UI_MENU_LIB_PREBUILD_DESC);
    row_threads("TOTK_LIB_PREBUILD_THREADS", UI_MENU_LIB_PREBUILD_THREADS, UI_MENU_LIB_PREBUILD_THREADS_DESC);
    opt_toggle("TOTK_PIPE_PREBUILD", UI_MENU_PIPE_PREBUILD, UI_MENU_PIPE_PREBUILD_DESC);
    row_threads("TOTK_PREWARM_XLATE", UI_MENU_PREWARM_XLATE, UI_MENU_PREWARM_XLATE_DESC);
    opt_toggle("TOTK_GPL", UI_MENU_GPL, UI_MENU_GPL_DESC);

    opt_group(UI_MENU_GROUP_TEXMEM);
    static const UiTextId astc[] = {UI_MENU_ASTC_AUTO, UI_MENU_ASTC_GPU, UI_MENU_ASTC_NATIVE, UI_MENU_ASTC_CPU};
    opt_choice("TOTK_ASTC", UI_MENU_ASTC, astc, 4, UI_MENU_ASTC_DESC);
    static const UiTextId mem[] = {UI_MENU_MEMORY_AUTO, UI_MENU_MEMORY_IMPORT, UI_MENU_MEMORY_MIRROR,
                                   UI_MENU_MEMORY_VERIFY};
    opt_choice("TOTK_MEMORY", UI_MENU_MEMORY, mem, 4, UI_MENU_MEMORY_DESC);
    opt_toggle("TOTK_TEX_ALIAS", UI_MENU_TEX_ALIAS, UI_MENU_TEX_ALIAS_DESC);
    opt_slider("TOTK_TEX_VRAM_PRESSURE", UI_MENU_TEX_VRAM_PRESSURE, 0, 100, UI_MENU_TEX_VRAM_PRESSURE_DESC, 1, "%.0f%%");
    opt_toggle("TOTK_ASTC_BC", UI_MENU_ASTC_BC, UI_MENU_ASTC_BC_DESC);

    opt_group(UI_MENU_GROUP_FIXES);
    opt_toggle("TOTK_LOD_GUARD", UI_MENU_LOD_GUARD, UI_MENU_LOD_GUARD_DESC);
    opt_toggle("TOTK_FIX_C0", UI_MENU_FIX_C0, UI_MENU_FIX_C0_DESC);
    opt_toggle("TOTK_FIX_ZERO", UI_MENU_FIX_ZERO, UI_MENU_FIX_ZERO_DESC);
    opt_toggle("TOTK_LIST_RESTART", UI_MENU_LIST_RESTART, UI_MENU_LIST_RESTART_DESC);
    opt_toggle("TOTK_BIND_SKIP", UI_MENU_BIND_SKIP, UI_MENU_BIND_SKIP_DESC);
    opt_toggle("TOTK_SHADER_MEMO", UI_MENU_SHADER_MEMO, UI_MENU_SHADER_MEMO_DESC);
    opt_toggle("TOTK_PIPE_MEMO", UI_MENU_PIPE_MEMO, UI_MENU_PIPE_MEMO_DESC);
    opt_toggle("TOTK_TEX_MEMO", UI_MENU_TEX_MEMO, UI_MENU_TEX_MEMO_DESC);
    opt_toggle("TOTK_DESC_TEMPLATE", UI_MENU_DESC_TEMPLATE, UI_MENU_DESC_TEMPLATE_DESC);
    opt_toggle("TOTK_PUSH_SKIP", UI_MENU_PUSH_SKIP, UI_MENU_PUSH_SKIP_DESC);
    opt_slider("TOTK_SPLIT_DRAWS", UI_MENU_SPLIT_DRAWS, 0, 1000, UI_MENU_SPLIT_DRAWS_DESC, 8, "%.0f");

    opt_group(UI_MENU_GROUP_VULKAN);
    if (!validation_layer_present() && !cfg_bool("TOTK_VK_VALIDATION")) opt_disable_next(UI_MENU_VK_VALIDATION_MISSING);
    opt_toggle("TOTK_VK_VALIDATION", UI_MENU_VK_VALIDATION, UI_MENU_VK_VALIDATION_DESC);
    static const UiTextId dyn[] = {UI_MENU_AUTO, UI_MENU_OFF, UI_MENU_ON};   // unset, 0, 1
    opt_choice("TOTK_VK_DYN_VERTEX", UI_MENU_VK_DYN_VERTEX, dyn, 3, UI_MENU_VK_DYN_VERTEX_DESC);
    opt_choice("TOTK_VK_DYN_A2C", UI_MENU_VK_DYN_A2C, dyn, 3, UI_MENU_VK_DYN_A2C_DESC);
    opt_toggle("TOTK_VK_SUBGROUP_PIN", UI_MENU_VK_SUBGROUP_PIN, UI_MENU_VK_SUBGROUP_PIN_DESC);

    opt_group(UI_MENU_GROUP_DIAG);
    row_set_or_not("TOTK_TRACE", UI_MENU_TRACE, UI_MENU_TRACE_DESC, "perf");
    opt_toggle("TOTK_FLIGHT", UI_MENU_FLIGHT, UI_MENU_FLIGHT_DESC);
    opt_slider("TOTK_FLIGHT_SPIKE_MS", UI_MENU_FLIGHT_SPIKE_MS, 20, 1000, UI_MENU_FLIGHT_SPIKE_MS_DESC, 10, "%.0f");
    static char rec_path[600];   // the recording goes beside the log
    if (!rec_path[0]) {
        char dir[512];
        snprintf(rec_path, sizeof rec_path, "%s/input-record.txt", sysinfo_log_folder(dir, sizeof dir) ? dir : ".");
    }
    row_set_or_not("TOTK_INPUT_RECORD", UI_MENU_INPUT_RECORD, UI_MENU_INPUT_RECORD_DESC, rec_path);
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
#ifdef _WIN32
    vendor_confirm(scale);
#endif
}

// A hand of bananas drawn from crescents (quads along a curved centre line): three fanned out from a brown stem at
// stem, about 1.7 s wide.
static void draw_bananas(ImDrawList *dl, ImVec2 stem, float s) {
    const int N = 14;
    const float R = 0.95f * s, wmax = 0.34f * s, pi = 3.14159265f;
    const ImU32 cols[3] = {IM_COL32(222, 165, 30, 255), IM_COL32(255, 214, 80, 255), IM_COL32(246, 197, 43, 255)};
    const int order[3] = {0, 2, 1};   // the middle one on top
    for (int k = 0; k < 3; k++) {
        int b = order[k];
        float rot = (b - 1) * 0.5f, cr = cosf(rot), sr = sinf(rot);
        ImVec2 outer[N + 1], inner[N + 1];
        for (int i = 0; i <= N; i++) {
            float t = (float)i / N, a = pi - t * 1.45f, wd = wmax * (0.2f + 0.8f * sinf(pi * (0.1f + 0.8f * t)));
            float dx = cosf(a), dy = sinf(a), px = R + R * dx, py = R * dy;
            float ox = px + dx * wd * 0.5f, oy = py + dy * wd * 0.5f, ix = px - dx * wd * 0.5f, iy = py - dy * wd * 0.5f;
            outer[i] = ImVec2(stem.x + ox * cr - oy * sr, stem.y + ox * sr + oy * cr);
            inner[i] = ImVec2(stem.x + ix * cr - iy * sr, stem.y + ix * sr + iy * cr);
        }
        for (int i = 0; i < N; i++) {
            ImVec2 q[4] = {outer[i], outer[i + 1], inner[i + 1], inner[i]};
            dl->AddConvexPolyFilled(q, 4, cols[b]);
        }
        ImVec2 tip((outer[N].x + inner[N].x) * 0.5f, (outer[N].y + inner[N].y) * 0.5f);
        dl->AddCircleFilled(tip, wmax * 0.2f, IM_COL32(74, 47, 24, 255));
    }
    dl->AddRectFilled(ImVec2(stem.x - 0.12f * s, stem.y - 0.2f * s), ImVec2(stem.x + 0.12f * s, stem.y + 0.06f * s),
                      IM_COL32(92, 58, 26, 255), 0.05f * s);
}

// Text drawn bold (twice, a pixel apart) and letter-spaced, with a drop shadow; ASCII and two-byte characters only.
static float draw_display(ImDrawList *dl, ImVec2 pos, float size, ImU32 col, const char *text, float space, float px) {
    ImFont *font = ImGui::GetFont();
    float x = pos.x;
    for (const char *p = text; *p;) {
        int n = ((unsigned char)*p & 0xE0) == 0xC0 ? 2 : 1;
        char ch[3] = {p[0], n == 2 ? p[1] : '\0', 0};
        dl->AddText(font, size, ImVec2(x + px * 2, pos.y + px * 2), IM_COL32(0, 0, 0, 150), ch);
        dl->AddText(font, size, ImVec2(x, pos.y), col, ch);
        dl->AddText(font, size, ImVec2(x + px, pos.y), col, ch);
        x += font->CalcTextSizeA(size, FLT_MAX, 0, ch).x + space;
        p += n;
    }
    return x - pos.x;
}

// The dk theme's title strip: dark bark with the DK tie's red under it, the bananas, the game and port name in a bold
// display look (Roboto Medium, thickened and spaced) and the version at the right.
static void header_dk(float scale, const char *version) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x, fs = ImGui::GetFontSize(), hh = fs * 2.0f, tie = 4 * scale;
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + hh), IM_COL32(200, 40, 30, 255), 8 * scale);
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + hh - tie), IM_COL32(26, 15, 8, 255), 8 * scale, ImDrawFlags_RoundCornersTop);
    draw_bananas(dl, ImVec2(p.x + hh * 0.5f, p.y + hh * 0.14f), hh * 0.82f);
    float size = fs * 1.2f, tx = p.x + hh * 2.0f, ty = p.y + (hh - tie - size) * 0.5f;
    draw_display(dl, ImVec2(tx, ty), size, IM_COL32(246, 197, 43, 255), "DONKEY KONG BANANZA  \xC2\xB7  PC RECOMP", 2.5f * scale,
                 1.2f * scale);
    float vw = ImGui::CalcTextSize(version).x;
    dl->AddText(ImVec2(p.x + w - vw - 14 * scale, p.y + (hh - tie - fs) * 0.5f), ImGui::GetColorU32(ImGuiCol_TextDisabled),
                version);
    ImGui::Dummy(ImVec2(w, hh));
}

static void header_raiders(float scale, const char *version) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x, fs = ImGui::GetFontSize(), hh = fs * 2.0f;
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + hh), IM_COL32(49, 225, 207, 255), 9 * scale);
    dl->AddRectFilled(ImVec2(p.x, p.y + hh - 5 * scale), ImVec2(p.x + w, p.y + hh), IM_COL32(255, 112, 87, 255),
                      3 * scale, ImDrawFlags_RoundCornersBottom);
    draw_display(dl, ImVec2(p.x + 16 * scale, p.y + fs * 0.42f), fs * 1.12f, IM_COL32(10, 35, 43, 255),
                 "SPLATOON RAIDERS  \xC2\xB7  PC RECOMP", 2.0f * scale, scale);
    float vw = ImGui::CalcTextSize(version).x;
    dl->AddText(ImVec2(p.x + w - vw - 14 * scale, p.y + (hh - fs) * 0.5f), IM_COL32(10, 35, 43, 220), version);
    ImGui::Dummy(ImVec2(w, hh));
}

static const UiTextId kTabNames[TAB_COUNT] = {UI_MENU_TAB_SCREEN, UI_MENU_TAB_SCALING, UI_MENU_TAB_GAME, UI_MENU_TAB_SOUND,
                                              UI_MENU_TAB_CONTROLS, UI_MENU_TAB_MENU, UI_MENU_TAB_CHEATS, UI_MENU_TAB_ADVANCED,
                                              UI_MENU_TAB_NETWORK};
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
    // the port version and the game update, right-aligned on the title line: what a bug report needs first
    char version[160];
    if (!strcmp(rt_game_target, "raiders")) {
        int n = snprintf(version, sizeof version, "SPR Recomp %s, game %s", rt_port_version, rt_game_display);
        UpdaterStatus u;
        updater_status(&u);
        if (n > 0 && n < (int)sizeof version && (u.state == UPDATER_AVAILABLE || u.state == UPDATER_READY))
            snprintf(version + n, sizeof version - (size_t)n, "  (new: %s)", u.version);
    } else {
        snprintf(version, sizeof version, menu_text(UI_MENU_VERSION), rt_port_version, rt_game_display);
    }
    if (g_theme == 2) {
        header_raiders(scale, version);
    } else if (g_theme == 1) {
        header_dk(scale, version);
    } else {
        ImGui::TextColored(opt_accent(), "%s", menu_text(UI_MENU_TITLE));
        ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - ImGui::CalcTextSize(version).x);
        ImGui::TextDisabled("%s", version);
    }

    int step = g_modal || binds_modal() || (g_tab == TAB_CHEATS && cheats_modal())                       ? 0
             : ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
             : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1
                                                                                                         : 0;
    if (step) g_tab_request = (g_tab + step + menu_tab_count()) % menu_tab_count();
    if (g_tab_request >= 0) g_focus_page = g_tab_request;   // the new page's first row takes the cursor

    const ImGuiStyle &st = ImGui::GetStyle();
    float bottom = ImGui::GetFrameHeight() + st.ItemSpacing.y * 2;
    if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTabListScrollingButtons)) {
        for (int k = 0; k < menu_tab_count(); k++) {
            char label[128];
            snprintf(label, sizeof label, "  %s  ###tab%d", menu_text(kTabNames[k]), k);   // the id stays per language
            if (!ImGui::BeginTabItem(label, nullptr, g_tab_request == k ? ImGuiTabItemFlags_SetSelected : 0)) continue;
            g_tab = k;
            if (g_theme == 1 || g_theme == 2) {   // the theme's accent under the selected tab
                ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                ImU32 underline = g_theme == 2 ? IM_COL32(255, 112, 87, 255) : IM_COL32(200, 40, 30, 255);
                ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(a.x + 6 * scale, b.y - 5 * scale),
                                                          ImVec2(b.x - 6 * scale, b.y - 1 * scale), underline,
                                                          2 * scale);
            }
            if (g_focus_page == k) {
                if (k == TAB_CHEATS) cheats_focus_first();
                else opt_focus_first();
                g_focus_page = -1;
            }
            ImGui::Spacing();
            // the page's rows are a NavFlattened child of this window itself: ImGui clips the items of a direct child
            // only, so behind a second child level the rows scrolled out above the tabs won D-pad moves from the
            // buttons and the tabs (up from "Continue" went to the tabs, down from the tabs to "Continue")
            opt_reserve_bottom(bottom);
            switch (k) {
            case TAB_SCREEN: tab_screen(scale); break;
            case TAB_SCALING: tab_scaling(scale); break;
            case TAB_GAME: tab_game(scale); break;
            case TAB_SOUND: tab_sound(scale); break;
            case TAB_CONTROLS: tab_controls(scale); break;
            case TAB_MENU: tab_menu(scale); break;
            case TAB_CHEATS: cheats_tab(scale, bottom); break;
            case TAB_ADVANCED: tab_advanced(scale); break;
            case TAB_NETWORK: g_modal = net_tab(scale, pad_prev != 0); break;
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
        ImGui::TextColored(g_theme != 0 ? opt_warn() : ImVec4(0.95f, 0.45f, 0.35f, 1), "%s", menu_text(UI_MENU_SAVE_FAILED));
    }
    const char *cont = menu_text(UI_MENU_CONTINUE), *quit = menu_text(UI_MENU_QUIT);
    float bw = fmaxf(ImGui::CalcTextSize(cont).x, ImGui::CalcTextSize(quit).x) + st.FramePadding.x * 4;
    ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - st.WindowPadding.x - bw * 2 - st.ItemSpacing.x, y));
    if (ImGui::Button(cont, ImVec2(bw, 0))) set_open(0);
    ImGui::SameLine();
    if (ImGui::Button(quit, ImVec2(bw, 0))) gfx_window_request_close();
    bool was_modal = g_modal || binds_modal() || (g_tab == TAB_CHEATS && cheats_modal());
    if (g_tab != TAB_ADVANCED && g_tab != TAB_NETWORK) g_modal = false;
    if (!was_modal && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))
        set_open(0);
    ImGui::End();
}

static int g_save_pending;   // a changed setting still waits for its write to totk.ini (opt_save_tick)

// ---- the performance overlay (TOTK_PERF_OVERLAY), in the top right corner. "fps": the frame rate over the presents of
// the last second. "full": a panel of perfmon.c's numbers, in the style of SavageWindRecomp's perf_overlay_draw
// (menu.mm): the machine's load and temperatures, the frame rate and frame times with a graph, the render thread's waits.
// Off, it costs a cfg_version load per present.
static unsigned g_perf_ver = ~0u;
static int g_perf_mode;                  // 0 off, 1 fps, 2 full
static std::atomic<int> g_perf_save;     // F10 changed the mode: totk.ini is written on the present thread

static int perf_mode_of(const char *s) { return !strcmp(s, "full") ? 2 : !strcmp(s, "fps") ? 1 : 0; }

extern "C" void menu_perf_cycle(void) {
    static const char *const modes[] = {"off", "fps", "full"};
    cfg_set("TOTK_PERF_OVERLAY", modes[(perf_mode_of(cfg_value("TOTK_PERF_OVERLAY")) + 1) % 3]);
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

static void perf_tick(const MenuTarget *t) {
    if (cfg_version() != g_perf_ver) {
        g_perf_ver = cfg_version();
        int m = perf_mode_of(cfg_value("TOTK_PERF_OVERLAY"));
        if (m != g_perf_mode) {
            if (m == 2) perf_gpu_once(t);
            perfmon_mode(m);
        }
        g_perf_mode = m;
    }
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
// present scales the image to the window (vk_present.c, the last present), the frame limit and the presentation mode
// in use.
static void perf_picture(const MenuTarget *t, const ImVec4 &c) {
    unsigned out[2], scene[2];
    int have = res_sizes(out, scene);
    char v[6][64];
    snprintf(v[0], sizeof v[0], menu_text(UI_MENU_OV_FMT_SIZE), t->width, t->height);
    snprintf(v[1], sizeof v[1], menu_text(UI_MENU_OV_FMT_SIZE), (unsigned)t->image_w, (unsigned)t->image_h);
    if (!have) snprintf(v[2], sizeof v[2], "%s", menu_text(UI_MENU_OV_NO_UPSCALER));   // Bananza, no upscaler dispatch lately
    else if (!rt_game_version)
        snprintf(v[2], sizeof v[2], menu_text(UI_MENU_OV_FMT_UPSCALE), scene[0], scene[1], out[0], out[1]);
    else snprintf(v[2], sizeof v[2], menu_text(UI_MENU_OV_FMT_SCENE), scene[0], scene[1], scene[0] * 100.0 / out[0]);
    int up = gfx_upscaler_state();   // Raiders: FSR 3, FSR 4 or DLSS; with the 3D at full size it only smooths
    if (up > 0) {
        size_t at = have ? strlen(v[2]) : 0;
        snprintf(v[2] + at, sizeof v[2] - at, have ? ", %s" : "%s", upscaler_name(up));
    }
    if (t->scaler == 2) {
        int s = cfg_int("TOTK_SHARPNESS");
        snprintf(v[3], sizeof v[3], menu_text(UI_MENU_OV_FMT_FSR), s < 0 ? 0 : s > 100 ? 100 : s);
    } else {
        snprintf(v[3], sizeof v[3], "%s", menu_text(t->scaler ? UI_MENU_OV_SCALE_BILINEAR : UI_MENU_OV_SCALE_NONE));
    }
    double hz = frame_step_limit_hz();
    snprintf(v[4], sizeof v[4], "%s", menu_text(UI_MENU_OV_NONE));
    if (hz > 0) snprintf(v[4], sizeof v[4], menu_text(UI_MENU_OV_FPS), hz);
    const char *pm = present_name(gfx_window_present_mode());
    snprintf(v[5], sizeof v[5], "%s", pm ? pm : menu_text(UI_MENU_OV_NONE));
    static const UiTextId labels[6] = {UI_MENU_OV_WINDOW, UI_MENU_OV_OUTPUT, UI_MENU_OV_SCENE,
                                       UI_MENU_OV_SCALING, UI_MENU_OV_LIMIT, UI_MENU_OV_PRESENT};
    if (!ImGui::BeginTable("##perfp", 2, ImGuiTableFlags_SizingFixedFit)) return;
    float vw = 0;
    for (auto &s : v) vw = fmaxf(vw, ImGui::CalcTextSize(s).x);
    ImGui::TableSetupColumn("##p0", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("##p1", ImGuiTableColumnFlags_WidthFixed, vw);
    for (int i = 0; i < 6; i++) {
        perf_label(labels[i], c);
        ImGui::TableNextColumn();
        perf_right(v[i], false);
    }
    ImGui::EndTable();
}

static void perf_full_draw(const MenuTarget *t, float scale, const PerfStats &s) {
    float w = (float)t->width;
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
        snprintf(b, sizeof b, menu_text(UI_MENU_OV_FPS), s.fps);
        ImGui::TextColored(fps_c, "%s", b);
        perf_cell(UI_MENU_OV_FRAME_MS, s.frame_ms_avg);
        perf_cell(UI_MENU_OV_MAX_MS, s.frame_ms_max);
        ImGui::EndTable();
    }
    if (s.fg_on) ImGui::TextColored(fps_c, menu_text(UI_MENU_OV_SHOWN), s.shown_fps,
                                    menu_text(s.fg_on == 4 ? UI_MENU_FRAME_GEN_FSR4 : s.fg_on == 3 ? UI_MENU_FRAME_GEN_FSR3 : UI_MENU_FRAME_GEN_2X));
    else if (s.fg_paused) ImGui::TextColored(fps_c, menu_text(UI_MENU_OV_FG_PAUSED), s.fg_paused);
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
    if (!g_perf_mode) return;
    PerfStats s;
    perfmon_snapshot(&s);
    if (g_perf_mode == 2) return perf_full_draw(t, scale, s);
    if (s.fps <= 0) return;
    char text[96];
    if (s.fg_on) snprintf(text, sizeof text, menu_text(UI_PERF_LINE_FPS_SHOWN), s.fps, s.shown_fps);
    else snprintf(text, sizeof text, menu_text(UI_PERF_LINE_FPS), s.fps);
    float w = (float)t->width;
    // with the menu open: under its window, over the dimming layout_menu drew before
    ImDrawList *dl = g_open.load(std::memory_order_relaxed) ? ImGui::GetBackgroundDrawList() : ImGui::GetForegroundDrawList();
    ImVec2 sz = ImGui::CalcTextSize(text);
    float pad = 6 * scale;
    ImVec2 p(w - 12 * scale - sz.x - pad * 2, 12 * scale);   // the top right corner: the game's HUD leaves it empty
    dl->AddRectFilled(p, ImVec2(p.x + sz.x + pad * 2, p.y + sz.y + pad * 2), IM_COL32(0, 0, 0, 150), 4 * scale);
    dl->AddText(ImVec2(p.x + pad, p.y + pad), IM_COL32(255, 255, 255, 235), text);
}

static void sizes_note(const MenuTarget *t) {
    unsigned out[2], scene[2];
    if (!t->image_w || !t->image_h) return;
    if (raiders_scene_full() || !res_sizes(out, scene)) scene[0] = (unsigned)t->image_w, scene[1] = (unsigned)t->image_h;
    snprintf(g_sizes, sizeof g_sizes, menu_text(UI_MENU_SIZES), scene[0], scene[1], (unsigned)t->image_w, (unsigned)t->image_h,
             t->width, t->height);
    g_one_to_one = !t->scaler;
}

extern "C" int menu_overlay_frame(uint64_t frame, const MenuTarget *t, const char **shot) {
    *shot = NULL;
    if (!g_test.parsed) test_parse();
    if (g_test.next_set < g_test.n_sets && frame >= g_test.sets[g_test.next_set].frame) test_apply_sets(frame);
    if (g_perf_save.exchange(0)) cfg_save();
    cheat_ink_poll_cfg();
    cheat_play_poll_cfg();
    perf_tick(t);
    if (raiders()) sizes_note(t);
    // The PC and PlayStation prompts follow the bindings: looked at once at the first frame and after each settings change.
    static unsigned binds_ver = ~0u;
    if (cfg_version() != binds_ver) {
        binds_ver = cfg_version();
        romfs_prompts_follow();
    }
    net_code_tick();
    static bool asked;   // the menu is open for the question of Online Play (net_page.cpp)
    bool asking = net_asking();
    if (asking && g_failed_flag()) net_ask_back();
    else if (asking != asked) {
        if (asking || g_open.load()) set_open(asking);
        asked = asking;
    } else if (asking && !g_open.load()) {   // closed with the menu key
        if (net_ask_back()) set_open(1);   // the first 0.7 s of a knock ignore all presses
        else asked = false;
    }
    bool open = g_open.load(std::memory_order_relaxed);
    if (!open) {
        if (g_save_pending) g_save_pending = opt_save_tick(1);   // closed: the last change goes to totk.ini now
        if (g_test.at && !g_test.opened && frame >= g_test.at) {
            g_test.opened = frame;
            g_test.page = 0;
            g_tab_request = 0;
            set_open(1);
            open = true;
        } else if (!g_perf_mode && !menu_toast_active()) {
            return 0;
        }
    }
    if (g_failed_flag()) {
        set_open(0);
        return 0;
    }
    uint64_t t0 = plat_now_ns();
    if (!g_ctx_ok) make_context();
    float scale = menu_scale(t->height);
    if (!vk_up(t) || ((g_font_scale != scale || g_font_lang != menu_lang()) && !fonts_up(scale))) {
        rt_log("menu: Dear ImGui Vulkan back end set-up failed; the menu stays closed");
        g_failed.store(1);
        set_open(0);
        return 0;
    }
    int theme = !strcmp(rt_game_target, "raiders") ? 2 :
                strcmp(cfg_value("TOTK_MENU_THEME"), "classic") != 0 ? 1 : 0;
    if (theme != g_theme) {
        style_init(g_base_style, theme);
        opt_theme(theme);
        g_theme = theme;
        g_style_scale = 0;
    }
    if (g_style_scale != scale) {
        ImGui::GetStyle() = g_base_style;
        ImGui::GetStyle().ScaleAllSizes(scale);
        g_style_scale = scale;
    }
    g_instance = t->instance;
    list_gpus(t->instance);
    ImGuiIO &io = ImGui::GetIO();
    int reset = g_reset.exchange(0);
    if (reset) {
        if (open && net_knocking()) g_tab_request = TAB_NETWORK;
        io.ClearInputKeys();
        io.ClearInputMouse();
        g_last_ns = 0;
        g_focus_page = g_tab_request >= 0 ? g_tab_request : g_tab;   // opening: the first row has the cursor
        if (GImGui->OpenPopupStack.Size) ImGui::ClosePopupToLevel(0, false);   // a confirmation left open on closing
        g_modal = false;
    }
    io.DisplaySize = ImVec2((float)t->width, (float)t->height);
    double dt = g_last_ns ? (t0 - g_last_ns) / 1e9 : 1 / 60.0;
    io.DeltaTime = (float)(dt < 1e-4 ? 1e-4 : dt > 0.1 ? 0.1 : dt);
    g_last_ns = t0;
    if (!open) {   // the overlay alone: no input reaches ImGui
    } else if (g_test.page < 0) {
        drain_events(io);
        pad_events(io, reset);
    } else {   // the test hook's pages: the user's input in a background test window must not change settings
        plat_mutex_lock(&ev_lock);
        ev_n = 0;
        plat_mutex_unlock(&ev_lock);
    }
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    if (open && asked) {
        if (!net_ask_draw(scale, pad_prev != 0)) asked = false, set_open(0);
    } else if (open) layout_menu(t->width, t->height, scale);
    perf_draw(t, scale);
    menu_toast_draw(scale);
    ImGui::Render();
    if (open) g_save_pending = opt_save_tick(0);
    g_cost_ns += plat_now_ns() - t0;
    if (g_test.page >= 0 && frame >= g_test.opened + g_test.per_page * (uint64_t)(g_test.page + 1)) {
        static char path[512];   // this frame's image goes to a file; then the next tab, or the menu closes
        const char *dir = cfg_get("TOTK_MENU_TEST_DIR");
        snprintf(path, sizeof path, "%s/menu-test-%llu-%d.png", dir ? dir : ".", (unsigned long long)frame, g_test.page);
        *shot = path;
        if (++g_test.page == menu_tab_count()) {
            g_test.page = -1;
            set_open(0);   // the next frame lays out nothing
        } else {
            g_tab_request = g_test.page;
        }
    }
    return ImGui::GetDrawData()->TotalVtxCount > 0;
}

// ---- boot loading screen (menu.h MenuBootInfo)

static void boot_center(ImDrawList *dl, float cx, float y, float px, ImU32 col, const char *s) {
    ImFont *f = ImGui::GetFont();
    ImVec2 sz = f->CalcTextSizeA(px, FLT_MAX, 0.0f, s);
    dl->AddText(f, px, ImVec2(cx - sz.x * 0.5f, y), col, s);
}

// "14612" -> "14,612": the pipeline counts are large enough to read better grouped.
static void boot_count(char *out, size_t n, uint64_t v) {
    char raw[32];
    snprintf(raw, sizeof raw, "%llu", (unsigned long long)v);
    size_t len = strlen(raw), o = 0;
    for (size_t i = 0; i < len && o + 2 < n; i++) {
        if (i && (len - i) % 3 == 0) out[o++] = ',';
        out[o++] = raw[i];
    }
    out[o] = 0;
}

static void layout_boot(uint32_t w, uint32_t h, float scale, const MenuBootInfo *b) {
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    const float W = (float)w, H = (float)h, cx = W * 0.5f;
    const ImU32 bg = IM_COL32(8, 11, 20, 255), ink = IM_COL32(0, 196, 214, 255), coral = IM_COL32(255, 108, 92, 255),
                text = IM_COL32(238, 242, 248, 255), dim = IM_COL32(146, 157, 176, 255),
                edge = IM_COL32(64, 80, 104, 255);
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), bg);
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, 2 * scale), ink);
    dl->AddRectFilled(ImVec2(0, H - 2 * scale), ImVec2(W, H), coral);

    boot_center(dl, cx, H * 0.20f, 54 * scale, text, "SPR RECOMP");
    char sub[160];
    snprintf(sub, sizeof sub, "Splatoon Raiders  ·  static recompilation");
    boot_center(dl, cx, H * 0.20f + 66 * scale, 18 * scale, dim, sub);
    snprintf(sub, sizeof sub, "version %s", rt_port_version);
    boot_center(dl, cx, H * 0.20f + 92 * scale, 15 * scale, dim, sub);
    // a thin rule either side of a small diamond, as the game's own title cards use
    float ry = H * 0.20f + 124 * scale;
    dl->AddLine(ImVec2(cx - 150 * scale, ry), ImVec2(cx - 14 * scale, ry), edge, scale);
    dl->AddLine(ImVec2(cx + 14 * scale, ry), ImVec2(cx + 150 * scale, ry), edge, scale);
    dl->AddQuadFilled(ImVec2(cx, ry - 4 * scale), ImVec2(cx + 4 * scale, ry), ImVec2(cx, ry + 4 * scale),
                      ImVec2(cx - 4 * scale, ry), coral);

    const char *label = b->phase == 0 ? "Translating shaders" : "Loading pipelines";
    const char *unit = b->phase == 0 ? "shaders" : "pipelines";
    boot_center(dl, cx, H * 0.47f, 30 * scale, text, label);

    double frac = b->total ? (double)b->done / (double)b->total : (b->done ? 1.0 : 0.0);
    if (frac > 1) frac = 1;
    const float bw = W * 0.46f, bh = 20 * scale, bx = cx - bw * 0.5f, by = H * 0.55f;
    dl->AddRect(ImVec2(bx, by), ImVec2(bx + bw, by + bh), edge, 2 * scale, 0, scale);
    dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + (float)(bw * frac), by + bh), ink, 2 * scale);
    char pct[16];
    snprintf(pct, sizeof pct, "%d%%", (int)(frac * 100.0 + 0.5));
    ImFont *f = ImGui::GetFont();
    ImVec2 psz = f->CalcTextSizeA(16 * scale, FLT_MAX, 0.0f, pct);
    // Dark over the filled part, light over the empty track: one colour alone vanishes on one of them.
    ImU32 pcol = cx < bx + (float)(bw * frac) ? bg : text;
    dl->AddText(f, 16 * scale, ImVec2(cx - psz.x * 0.5f, by + (bh - psz.y) * 0.5f), pcol, pct);

    char done[32], total[32], line[96];
    boot_count(done, sizeof done, b->done);
    boot_count(total, sizeof total, b->total);
    snprintf(line, sizeof line, "%s / %s %s", done, total, unit);
    dl->AddText(f, 17 * scale, ImVec2(bx, by + bh + 10 * scale), text, line);
    if (b->done > 0 && b->done < b->total && b->elapsed_s > 0.5) {
        double left = b->elapsed_s * (double)(b->total - b->done) / (double)b->done;
        if (left < 1.0) snprintf(line, sizeof line, "almost done");
        else if (left < 90.0) snprintf(line, sizeof line, "about %d s left", (int)(left + 0.5));
        else snprintf(line, sizeof line, "about %d min left", (int)(left / 60.0 + 0.5));
    } else {
        snprintf(line, sizeof line, "%s", b->done >= b->total ? "finishing" : "estimating");
    }
    ImVec2 esz = f->CalcTextSizeA(17 * scale, FLT_MAX, 0.0f, line);
    dl->AddText(f, 17 * scale, ImVec2(bx + bw - esz.x, by + bh + 10 * scale), dim, line);

    boot_center(dl, cx, H * 0.72f, 15 * scale, dim,
                "Compiled once and cached: this removes shader hitches while you play.");
}

extern "C" int menu_boot_frame(const MenuTarget *t, const MenuBootInfo *b) {
    if (g_failed_flag()) return 0;
    if (!g_ctx_ok) make_context();
    float scale = menu_scale(t->height);
    if (!vk_up(t) || ((g_font_scale != scale || g_font_lang != menu_lang()) && !fonts_up(scale))) {
        rt_log("menu: Dear ImGui Vulkan back end set-up failed; the boot screen is skipped");
        g_failed.store(1);
        return 0;
    }
    if (g_theme != 2 || g_style_scale != scale) {
        style_init(g_base_style, 2);
        g_theme = 2;
        ImGui::GetStyle() = g_base_style;
        ImGui::GetStyle().ScaleAllSizes(scale);
        g_style_scale = scale;
    }
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)t->width, (float)t->height);
    io.DeltaTime = 1.0f / 30.0f;
    io.ClearInputKeys();
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    layout_boot(t->width, t->height, scale, b);
    ImGui::Render();
    return 1;
}

extern "C" void menu_overlay_draw(VkCommandBuffer cb) {
    uint64_t t0 = plat_now_ns();
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cb);
    g_cost_ns += plat_now_ns() - t0;
    if (++g_cost_frames == 600) {
        rt_log("menu: %.3f ms CPU per open frame (layout and recording, mean of 600)", g_cost_ns / 600 / 1e6);
        g_cost_ns = g_cost_frames = 0;
    }
}
