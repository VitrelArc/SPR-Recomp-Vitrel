// The Network tab and the question of the direct connection (runtime/ui/net_page.cpp) without a window: the real page,
// rows, settings and transport over the stand-in helper mock_direct_bridge.c, used with a controller and a keyboard.
// The clipboard is this program's own. lan_test.py builds and runs it:
//   net_page_test <helper> <folder for pictures, or -> <font>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <set>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"   // the position of the knock window for mouse input
#include "ui/net_page.h"
#include "ui/option_rows.h"

extern "C" {
#include "cfg.h"
#include "platform/direct_bridge.h"
#include "platform/eos_bridge.h"
#include "platform/steam_bridge.h"
#include "platform/lan.h"
#include "platform/lan_router.h"
#include "platform/platform.h"
#include "sha256.h"
#include "ui_text.h"
#undef menu_text   // lan_test.py renames it for the page, to see which texts are on the screen
const char *menu_text(UiTextId id);
extern const int rt_game_version = 0;
extern const char rt_game_target[] = "raiders";
void rt_log(const char *fmt, ...);
}

static std::string g_log, g_clip, g_toast, g_toasts;
static std::set<int> g_now, g_shown;   // the texts asked for in this frame and in the last one
static bool g_open, g_raid, g_overlay, g_pad_held;
static std::string g_slots;
void test_epic_slots(const char *slots) { g_slots = slots; }
bool test_epic_empty(void);
static uint64_t g_time;   // nonzero: drive the popup clock and room from the test
static DirectView g_view;
static uint64_t g_answered;
static int g_accept, g_eos, g_steam;
static const char *g_code;
static const LanTransport *T;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "net_page line %d: %s\nlast message: %s\n%s", __LINE__, #x, g_toast.c_str(), g_log.c_str()); exit(1); } } while (0)

extern "C" {
int menu_is_open(void) { return g_open || g_overlay; }
int raiders_net_in_raid(void) { return g_raid; }
uint64_t test_now_ns(void) { return g_time ? g_time : plat_now_ns(); }
void test_view(DirectView *v) {
    if (g_time) *v = g_view;
    else direct_bridge_view(v);
}
int test_let_in(unsigned room, uint64_t player, int yes) {
    if (!g_time) return direct_bridge_let_in(room, player, yes);
    CHECK(g_view.room == room && g_view.knocks && g_view.knock[0].player == player);
    g_answered = player;
    g_accept = yes;
    --g_view.knocks;
    memmove(g_view.knock, g_view.knock + 1, g_view.knocks * sizeof *g_view.knock);
    return 1;
}
int test_steam_asking(void) { return g_steam == STEAM_ASK_WAITING; }
void test_steam_answer(int answer) { if (test_steam_asking()) g_steam = answer; }
static int g_players, g_opened, g_play_on;   // the Steam room, and whether the game is in LAN Play
static uint64_t g_out;                       // the player the host removed
static int g_was_out;                        // this player was removed
int test_steam_players(int *hosting, uint64_t others[4]) {
    *hosting = g_players && g_opened;
    for (int i = 0; others && i < 4; i++) others[i] = i && i < g_players ? 100u + (unsigned)i : 0;
    return g_players;
}
int test_steam_remove(uint64_t player) { g_out = player; return 1; }
int test_was_removed(void) { return g_was_out; }
int lan_play_on(void) { return g_play_on; }
int test_eos_asking(void) { return g_eos == EOS_ASK_WAITING; }
void test_eos_answer(int answer) { if (test_eos_asking()) g_eos = answer; }
int test_code(char *out, size_t cap) {
    if (!g_code) return eos_bridge_active_code(out, cap);
    return snprintf(out, cap, "%s", g_code) == EOS_CODE_CAP - 1;
}
void rt_log(const char *fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    static PlatMutex m = PLAT_MUTEX_INIT;
    plat_mutex_lock(&m);
    g_log += b, g_log += '\n';
    plat_mutex_unlock(&m);
}
void rt_fatal(const char *fmt, ...) { fprintf(stderr, "fatal: %s\n", fmt), exit(1); }
void rt_sha256(const void *p, size_t n, uint8_t out[32]) { sha256(p, n, out); }
const char *ov_language(void) { return "en-US"; }
void menu_toast_for(const char *text, unsigned) { g_toast = text, g_toasts += text, g_toasts += '\n'; }
const char *test_menu_text(UiTextId id) { return g_now.insert(id), menu_text(id); }
int test_clip_set(const char *s) { return g_clip = s, 1; }
int test_clip_get(char *out, size_t cap) {
    out[0] = 0;
    return !g_clip.empty() && g_clip.size() < cap ? snprintf(out, cap, "%s", g_clip.c_str()) > 0 : 0;
}
}

// ---- a picture of the last frame, drawn by the simplest means
static uint32_t crc(const std::vector<uint8_t> &v, size_t from) { return sprd_crc32(v.data() + from, v.size() - from); }
static void be32(std::vector<uint8_t> &v, uint32_t x) { for (int i = 24; i >= 0; i -= 8) v.push_back((uint8_t)(x >> i)); }
static void chunk(std::vector<uint8_t> &v, const char *name, const std::vector<uint8_t> &data) {
    be32(v, (uint32_t)data.size());
    size_t at = v.size();
    v.insert(v.end(), name, name + 4), v.insert(v.end(), data.begin(), data.end());
    be32(v, crc(v, at));
}

static const char *g_pictures;
static void picture(const char *name) {
    if (!strcmp(g_pictures, "-")) return;
    const ImDrawData *dd = ImGui::GetDrawData();
    const int w = (int)dd->DisplaySize.x, h = (int)dd->DisplaySize.y;
    std::vector<float> px((size_t)(w * h * 3), 0.12f);
    unsigned char *tex;
    int tw, th;
    ImGui::GetIO().Fonts->GetTexDataAsAlpha8(&tex, &tw, &th);
    for (const ImDrawList *dl : dd->CmdLists)
        for (const ImDrawCmd &c : dl->CmdBuffer)
            for (unsigned i = 0; i + 2 < c.ElemCount; i += 3) {
                const ImDrawVert *v[3];
                for (int k = 0; k < 3; k++) v[k] = &dl->VtxBuffer[(int)(c.VtxOffset + dl->IdxBuffer[(int)(c.IdxOffset + i) + k])];
                const ImVec2 a = v[0]->pos, b = v[1]->pos, d = v[2]->pos;
                const float area = (b.x - a.x) * (d.y - a.y) - (b.y - a.y) * (d.x - a.x);
                if (fabsf(area) < 1e-6f) continue;
                const int x0 = (int)fmaxf(fmaxf(fminf(a.x, fminf(b.x, d.x)), c.ClipRect.x), 0), y0 = (int)fmaxf(fmaxf(fminf(a.y, fminf(b.y, d.y)), c.ClipRect.y), 0);
                const int x1 = (int)fminf(fminf(ceilf(fmaxf(a.x, fmaxf(b.x, d.x))), c.ClipRect.z), (float)w);
                const int y1 = (int)fminf(fminf(ceilf(fmaxf(a.y, fmaxf(b.y, d.y))), c.ClipRect.w), (float)h);
                for (int y = y0; y < y1; y++)
                    for (int x = x0; x < x1; x++) {
                        const float px_ = (float)x + 0.5f, py = (float)y + 0.5f;
                        const float s = ((px_ - a.x) * (d.y - a.y) - (py - a.y) * (d.x - a.x)) / area;
                        const float t = ((b.x - a.x) * (py - a.y) - (b.y - a.y) * (px_ - a.x)) / area, r = 1 - s - t;
                        if (s < 0 || t < 0 || r < 0) continue;
                        const float u = (r * v[0]->uv.x + s * v[1]->uv.x + t * v[2]->uv.x) * (float)tw, q = (r * v[0]->uv.y + s * v[1]->uv.y + t * v[2]->uv.y) * (float)th;
                        const int ix = u < 0 ? 0 : u >= (float)tw ? tw - 1 : (int)u, iy = q < 0 ? 0 : q >= (float)th ? th - 1 : (int)q;
                        const float cover = tex[iy * tw + ix] / 255.0f;
                        auto ch = [&](int sh) { return r * (float)(v[0]->col >> sh & 255) + s * (float)(v[1]->col >> sh & 255) + t * (float)(v[2]->col >> sh & 255); };
                        const float alpha = ch(24) / 255 * cover;
                        float *o = &px[(size_t)(y * w + x) * 3];
                        for (int k = 0; k < 3; k++) o[k] = o[k] * (1 - alpha) + ch(8 * k) / 255 * alpha;
                    }
            }
    std::vector<uint8_t> raw, z = {0x78, 1}, out = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'}, head;
    for (int y = 0; y < h; y++) {
        raw.push_back(0);
        for (int x = 0; x < w * 3; x++) raw.push_back((uint8_t)(fminf(px[(size_t)(y * w * 3 + x)], 1) * 255 + 0.5f));
    }
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) a = (a + c) % 65521, b = (b + a) % 65521;
    for (size_t at = 0; at < raw.size(); at += 65535) {   // stored blocks: no compression needed
        const size_t n = raw.size() - at < 65535 ? raw.size() - at : 65535;
        z.push_back(at + n == raw.size()), z.push_back((uint8_t)n), z.push_back((uint8_t)(n >> 8)), z.push_back((uint8_t)~n), z.push_back((uint8_t)(~n >> 8));
        z.insert(z.end(), raw.begin() + (long)at, raw.begin() + (long)(at + n));
    }
    be32(z, b << 16 | a);
    be32(head, (uint32_t)w), be32(head, (uint32_t)h);
    for (uint8_t c : {8, 2, 0, 0, 0}) head.push_back(c);
    chunk(out, "IHDR", head), chunk(out, "IDAT", z), chunk(out, "IEND", {});
    CHECK(plat_file_write((std::string(g_pictures) + "/" + name + ".png").c_str(), out.data(), out.size()));
}

// ---- frames and input, in the order of menu.cpp's menu_overlay_frame
static bool g_modal, g_asked;
static void frame(void) {
    ImGuiIO &io = ImGui::GetIO();
    io.DeltaTime = 1 / 60.0f;
    g_now.clear();
    net_code_tick();
    const bool asking = net_asking();
    ImGui::NewFrame();
    g_overlay = asking;
    if (asking) g_overlay = net_ask_draw(1, g_pad_held);
    else if (g_open) {
        ImGui::SetNextWindowPos(ImVec2(40, 20));
        ImGui::SetNextWindowSize(ImVec2(io.DisplaySize.x - 80, io.DisplaySize.y - 40));
        ImGui::Begin("##menu", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove);
        ImGui::Button("a tab");   // what the menu draws first; the page's first row must keep the cursor
        g_modal = net_tab(1, g_pad_held);
        ImGui::End();
    }
    ImGui::Render();
    g_asked = asking;
    g_shown = g_now;
    plat_sleep_ms(1);
}
static void frames(int n) { while (n--) frame(); }
static void press(ImGuiKey k) {
    ImGui::GetIO().AddKeyEvent(k, true), frames(2);
    ImGui::GetIO().AddKeyEvent(k, false), frames(3);
}
static const ImGuiKey A = ImGuiKey_GamepadFaceDown, B = ImGuiKey_GamepadFaceRight, UP = ImGuiKey_GamepadDpadUp, DOWN = ImGuiKey_GamepadDpadDown,
                      LEFT = ImGuiKey_GamepadDpadLeft, RIGHT = ImGuiKey_GamepadDpadRight;
static void type(const char *s) { ImGui::GetIO().AddInputCharactersUTF8(s), frames(3); }
static void ctrl_v(void) {
    ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
    press(ImGuiKey_V);
    ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false), frames(2);
}
static void choose(const char *row) { opt_focus_key(row), frames(2), press(A), frames(3); }
static bool shown(UiTextId id) { return g_shown.count(id) != 0; }
#define WAIT_FOR(x) do { uint64_t end_ = plat_now_ms() + 8000; while (!(x)) { CHECK(plat_now_ms() < end_ && #x); frame(); } } while (0)

static DirectView view(void) {
    DirectView v;
    direct_bridge_view(&v);
    return v;
}

static std::atomic<int> g_find;   // 0 none, 1 runs, 2 failed, 3 found
static char g_why[128];
static LanNet g_net;
static void find_thread(void *) {
    g_why[0] = 0;
    g_find = T->find(&g_net, 0, g_why, sizeof g_why) ? 3 : 2;
}
static void online_play(void) {
    g_open = false;
    g_find = 1;
    CHECK(plat_thread_spawn(find_thread, NULL, "find", 0));
    WAIT_FOR(g_asked || g_find != 1);
    frames(3);
}
static void leave(void) {
    T->leave();
    sm_stop();
    g_find = 0;
    frames(3);
}

// The pad of the popup, with the controller alone: from Save up to the keys and back.
static void pad(const char *text) {
    static const char keys[] = "123456789.0";
    int r = 4, c = 0;
    for (; *text; text++) {
        const int at = (int)(strchr(keys, *text) - keys);
        for (; r > at / 3; r--) press(UP);
        for (; r < at / 3; r++) press(DOWN);
        for (; c > at % 3; c--) press(LEFT);
        for (; c < at % 3; c++) press(RIGHT);
        press(A);
    }
    for (; c; c--) press(LEFT);
    for (; r < 4; r++) press(DOWN);
}

static std::string some_invite(void);
static void settings(void) {
    uint32_t a;
    CHECK(cfg_bool("TOTK_DIRECT_POPUP") && !cfg_bool("TOTK_DIRECT_SQUAD"));
    for (const char *wrong : {"2", "00", "wrong"}) {
        cfg_set("TOTK_DIRECT_SQUAD", wrong);
        cfg_set("TOTK_DIRECT_POPUP", wrong);
        cfg_set("TOTK_DIRECT_CONFIRM", wrong);
        CHECK(!cfg_bool("TOTK_DIRECT_SQUAD") && cfg_bool("TOTK_DIRECT_POPUP") && cfg_bool("TOTK_DIRECT_CONFIRM"));
    }
    cfg_set("TOTK_DIRECT_SQUAD", "0");
    cfg_set("TOTK_DIRECT_CONFIRM", "1");
    cfg_set("TOTK_DIRECT_POPUP", "0");   // the message and the Network tab as before
    g_open = true;
    frames(3);
    CHECK(g_log.find("'DIRECT_BRIDGE' is ignored here, set SPR_DIRECT_BRIDGE in the environment") != std::string::npos);
    CHECK(shown(UI_MENU_NET_DIRECT_OVERRIDE));   // the one of the environment
    CHECK(shown(UI_MENU_NET_DIRECT_ABOUT) && shown(UI_MENU_NET_DIRECT_IDLE) && shown(UI_MENU_NET_DIRECT_NO_ROOM));
    opt_focus_key("TOTK_DIRECT_CONFIRM"), frames(3);
    picture("1-tab");

    // The port: what cannot be one is refused, B leaves it as it is.
    choose("TOTK_DIRECT_PORT");
    CHECK(g_modal && shown(UI_MENU_NET_DIRECT_PORT_ENTER));
    type("8080x");   // stays to be seen, and is no port 8080
    press(A);
    CHECK(g_modal && shown(UI_MENU_NET_DIRECT_PORT_BAD) && !strcmp(cfg_value("TOTK_DIRECT_PORT"), "28472"));
    for (int i = 0; i < 5; i++) press(ImGuiKey_Backspace);
    type("284731");
    press(A);
    CHECK(shown(UI_MENU_NET_DIRECT_PORT_BAD));
    press(B);
    CHECK(!g_modal && !strcmp(cfg_value("TOTK_DIRECT_PORT"), "28472"));
    choose("TOTK_DIRECT_PORT");
    pad("28159");
    press(A);
    CHECK(!g_modal && !strcmp(cfg_value("TOTK_DIRECT_PORT"), "28159"));
    cfg_set("TOTK_DIRECT_PORT", getenv("SPR_TEST_PORT"));   // a free one, for the rooms below

    // The question: Cancel has the cursor, turning it on asks nothing.
    choose("TOTK_DIRECT_CONFIRM");
    CHECK(g_modal && shown(UI_MENU_NET_DIRECT_CONFIRM_ASK));
    picture("2-confirm");
    press(A);
    CHECK(!g_modal && cfg_bool("TOTK_DIRECT_CONFIRM"));
    choose("TOTK_DIRECT_CONFIRM");
    press(RIGHT), press(A);
    CHECK(!g_modal && !cfg_bool("TOTK_DIRECT_CONFIRM"));
    choose("TOTK_DIRECT_CONFIRM");
    CHECK(!g_modal && cfg_bool("TOTK_DIRECT_CONFIRM"));

    // The address: with the controller, with Ctrl+V and with the keyboard.
    const char *row = "##net_direct_addr";
    CHECK(shown(UI_MENU_NET_DIRECT_ADDR_NONE));
    choose(row);
    pad("1.2.3.4");
    picture("3-address");
    press(A);
    CHECK(!g_modal && direct_bridge_address(&a) == SPRD_ADDR_PUBLIC && a == 0x01020304);
    CHECK(shown(UI_MENU_NET_DIRECT_ADDR_HIDDEN) && !shown(UI_MENU_NET_DIRECT_ADDR_NONE));
    choose("##net_direct_show");
    CHECK(!shown(UI_MENU_NET_DIRECT_ADDR_HIDDEN));
    picture("4-address-shown");
    g_clip = "my address is 5.6.7.8";
    choose(row);
    ctrl_v();
    CHECK(shown(UI_MENU_NET_DIRECT_ADDR_BAD));
    g_clip = " 192.168.1.7\r\n";
    ctrl_v();
    CHECK(!shown(UI_MENU_NET_DIRECT_ADDR_BAD));
    press(ImGuiKey_Enter);
    CHECK(!g_modal && direct_bridge_address(&a) == SPRD_ADDR_PRIVATE && shown(UI_MENU_NET_DIRECT_ADDR_PRIVATE));
    CHECK(shown(UI_MENU_NET_DIRECT_ADDR_HIDDEN));   // the ten seconds were for the one before
    choose(row);
    type("100.64.1.1");
    press(ImGuiKey_Enter);
    CHECK(direct_bridge_address(&a) == SPRD_ADDR_SHARED && shown(UI_MENU_NET_DIRECT_ADDR_SHARED));
    picture("5-address-shared");
    // What is not an address stays wrong: nothing is left out to make another one of it.
    for (const char *wrong : {"1.2.3.4:5", "1.2.3.4 5", "1.2.3.4/5", "1.2.3.\xc3\xa4" "4", "1.2.3.4                    5"}) {
        choose(row);
        type(wrong);
        press(ImGuiKey_Enter);
        CHECK(g_modal && shown(UI_MENU_NET_DIRECT_ADDR_BAD) && direct_bridge_address(&a) == SPRD_ADDR_SHARED && a == 0x64400101);
        press(B);
    }
    choose(row);
    type("1.2.3.4:");
    press(ImGuiKey_Backspace), press(ImGuiKey_Enter);   // corrected
    CHECK(!g_modal && direct_bridge_address(&a) == SPRD_ADDR_PUBLIC && a == 0x01020304);
    choose(row);
    type("127.0.0.1");
    press(A);
    CHECK(g_modal && shown(UI_MENU_NET_DIRECT_ADDR_BAD));
    press(RIGHT), press(RIGHT), press(A);   // Paste, Forget it
    CHECK(!g_modal && direct_bridge_address(&a) == SPRD_ADDR_BAD);

    // An invitation cannot be asked for without a room, and only a valid one is taken.
    g_clip = "hello";
    choose("##net_direct_copy"), choose("##net_direct_home");
    CHECK(g_clip == "hello");
    choose("##net_direct_paste");
    CHECK(shown(UI_MENU_NET_DIRECT_PASTE_BAD) && !direct_bridge_have_invite());
    for (const char *bad : {"hello", ""}) {   // a paste that fails leaves no older one to join with
        CHECK(direct_bridge_set_invite(some_invite().c_str()));
        g_clip = bad;
        choose("##net_direct_paste");
        CHECK(shown(UI_MENU_NET_DIRECT_PASTE_BAD) && !direct_bridge_have_invite());
    }
}

static std::string some_invite(void) {
    SprdInvite v = {};
    char text[DIRECT_INVITE_CAP];
    v.id = 4, v.kind = SPRD_KIND_HOME, v.addr = 0xc0a80105, v.port = 28472;
    CHECK(plat_random(v.secret, 32) && plat_random(v.host_key, 32) && sprd_invite_write(&v, text));
    return text;
}

static void hosting(void) {
    // The first use: the warning, with the cursor on Cancel.
    online_play();
    CHECK(shown(UI_MENU_NET_DIRECT_WARNING) && !shown(UI_MENU_NET_DIRECT_QUESTION));
    picture("6-warning");
    press(A);
    WAIT_FOR(g_find == 2);
    CHECK(!strcmp(g_why, "cancelled") && !direct_bridge_warned());
    online_play();
    press(DOWN), press(A);
    CHECK(direct_bridge_warned() && shown(UI_MENU_NET_DIRECT_QUESTION));
    picture("7-question");
    CHECK(direct_bridge_set_address(0x01020304));
    press(A);   // Host a room
    WAIT_FOR(g_find == 3 && view().state == DIRECT_HOSTING);

    // An invitation is made and copied at once; the message names nothing.
    char found[DIRECT_INVITE_CAP];
    SprdInvite v;
    WAIT_FOR(sprd_invite_find(g_clip.data(), g_clip.size(), found));
    CHECK(sprd_invite_read(found, &v) && v.kind == SPRD_KIND_INTERNET && v.addr == 0x01020304 && v.port == cfg_int("TOTK_DIRECT_PORT"));
    CHECK(g_toasts.find("Invitation copied. Send it in a private chat, it lets one player in.\n") != std::string::npos);

    // Somebody knocks: a message, no window. The question stands first in the tab.
    WAIT_FOR(net_knocking());
    WAIT_FOR(g_toast == "A player wants to join, code 482 913. Open the menu to answer.");
    CHECK(!g_open && !net_asking());
    g_open = true;
    opt_focus_first();
    frames(3);
    CHECK(shown(UI_MENU_NET_DIRECT_KNOCK) && shown(UI_MENU_NET_DIRECT_LET_IN));
    picture("8-knock");
    // Unstalled visible frames arm the knock; the cursor starts on the harmless code row, not Let in.
    for (uint64_t end = plat_now_ms() + 800; plat_now_ms() < end;) {
        frame();
        plat_sleep_ms(20);
    }
    frames(3);
    press(A);   // harmless row does nothing
    CHECK(net_knocking());
    press(DOWN), press(A);   // Let in
    CHECK(!net_knocking());
    WAIT_FOR(view().players == 2 && g_toast == "A player joined.");
    frames(3);
    CHECK(shown(UI_MENU_NET_DIRECT_PLAYER2) && !shown(UI_MENU_NET_DIRECT_PLAYER3));
    opt_focus_key("##net_out_000000000000004d"), frames(3);
    picture("9-player");
    press(A);
    WAIT_FOR(view().players == 1 && g_toast == "A player left.");

    // Another one from the menu.
    const std::string first = g_clip;
    choose("##net_direct_copy");
    WAIT_FOR(g_clip != first && sprd_invite_find(g_clip.data(), g_clip.size(), found));
    frame();
    CHECK(shown(UI_MENU_COPY_INFO_DONE));
    direct_bridge_set_address(0xc0a80105);
    const std::string second = g_clip;
    choose("##net_direct_copy");   // not over the internet with this address
    plat_sleep_ms(300), frames(5);
    CHECK(g_clip == second && shown(UI_MENU_NET_DIRECT_NO_ADDR));
    choose("##net_direct_home");
    WAIT_FOR(g_clip != second && sprd_invite_find(g_clip.data(), g_clip.size(), found) && sprd_invite_read(found, &v));
    CHECK(v.kind == SPRD_KIND_HOME && v.addr == 0xc0a80105);
    choose("TOTK_DIRECT_SQUAD");
    CHECK(cfg_bool("TOTK_DIRECT_SQUAD"));
    choose("##net_direct_home");
    WAIT_FOR(g_toast == menu_text(UI_MENU_NET_DIRECT_SQUAD_COPIED));
    CHECK(view().invite_uses == 3);
    leave();
    const std::string own = g_clip;
    online_play();
    press(DOWN), press(A);
    CHECK(shown(UI_MENU_NET_DIRECT_PASTE_NONE) && g_clip == own && !direct_bridge_have_invite());
    press(B), press(B);
    WAIT_FOR(g_find == 2);
    frames(3);
}

// The helper does not take the address: the player is told, and nothing is copied.
static void refused(void) {
    CHECK(direct_bridge_set_address(0x01020304));
    g_clip = "what was there";
    online_play();
    press(A);   // Host a room
    WAIT_FOR(g_find == 3 && view().invites_refused == 1);
    WAIT_FOR(g_toast == menu_text(UI_MENU_NET_DIRECT_INVITE_REFUSED));
    CHECK(g_clip == "what was there" && view().state == DIRECT_HOSTING && g_toasts.find("Invitation copied") == std::string::npos);
    leave();
}

// Internet and at once My home: what is said to be copied is what was copied.
static void two_wishes(void) {
    char found[DIRECT_INVITE_CAP];
    SprdInvite v;
    CHECK(direct_bridge_set_address(0x01020304));
    g_clip.clear();
    online_play();
    press(A);   // Host a room, which asks for the first one
    WAIT_FOR(g_find == 3 && view().state == DIRECT_HOSTING);
    g_open = true;
    for (uint64_t end = plat_now_ms() + 400; plat_now_ms() < end;) frame();
    CHECK(direct_bridge_set_address(0xc0a80105));
    choose("##net_direct_home");
    CHECK(g_clip.empty());
    WAIT_FOR(!g_clip.empty());
    CHECK(sprd_invite_find(g_clip.data(), g_clip.size(), found) && sprd_invite_read(found, &v) && v.kind == SPRD_KIND_INTERNET);
    frames(3);
    CHECK(shown(UI_MENU_COPY_INFO_DONE));
    picture("11-first-wish");
    g_clip.clear();
    choose("##net_direct_home");
    WAIT_FOR(!g_clip.empty());
    CHECK(sprd_invite_find(g_clip.data(), g_clip.size(), found) && sprd_invite_read(found, &v) && v.kind == SPRD_KIND_HOME);
    // Asked for and left at once: nothing is copied any more.
    g_clip.clear();
    frames(3);
    choose("##net_direct_home");
    leave();
    for (uint64_t end = plat_now_ms() + 1500; plat_now_ms() < end;) frame();
    CHECK(g_clip.empty());
}

static const char KNOCK[] = "A player wants to join, code 482 913. Open the menu to answer.";
static int said(const char *text) {
    int n = 0;
    for (size_t at = 0; (at = g_toasts.find(text, at)) != std::string::npos; at++) n++;
    return n;
}

// The question comes while the tab is open: in sight it needs no message; scrolled away, or closed at once, it does.
static void knock_seen(int how) {
    const int before = said(KNOCK);
    online_play();
    press(A);
    g_open = true;
    WAIT_FOR(g_find == 3 && view().state == DIRECT_HOSTING);
    if (how == 1) opt_focus_key("##net_eos_folder");
    else opt_focus_first();
    WAIT_FOR(view().knocks == 1);
    if (how == 2) g_open = false;
    const uint64_t came = view().knock[0].since_ns;
    while (plat_now_ns() - came < 2200000000ull) frame();
    CHECK(said(KNOCK) - before == (how ? 1 : 0));
    g_open = false;   // and closing the menu after it was seen is no news
    for (int i = 0; i < 300; i++) frame();
    CHECK(said(KNOCK) - before == (how ? 1 : 0));
    leave();
}

static void joining(void) {
    online_play();
    CHECK(shown(UI_MENU_NET_DIRECT_QUESTION) && !shown(UI_MENU_NET_DIRECT_WARNING));   // the warning came once
    press(DOWN), press(A);
    CHECK(shown(UI_MENU_NET_DIRECT_PASTE_NONE));
    press(B);
    g_clip = "not an invitation";
    press(DOWN), press(A);
    CHECK(shown(UI_MENU_NET_DIRECT_PASTE_NONE) && !shown(UI_MENU_NET_DIRECT_PASTE_BAD) && g_clip == "not an invitation");
    press(A);   // Paste
    CHECK(shown(UI_MENU_NET_DIRECT_PASTE_BAD));
    press(B);
    CHECK(shown(UI_MENU_NET_DIRECT_QUESTION));   // back to host or join
    press(DOWN), press(A);
    g_clip = "here: " + some_invite();
    ctrl_v();
    CHECK(shown(UI_MENU_NET_DIRECT_PASTE_COPIED) && direct_bridge_have_invite());
    direct_bridge_clear_invite();
    press(B), press(DOWN), press(A);
    CHECK(shown(UI_MENU_NET_DIRECT_PASTE_COPIED) && g_find == 1);
    press(B);
    CHECK(!direct_bridge_have_invite());   // backing out did not queue an automatic join for next time
    press(DOWN), press(A);
    CHECK(shown(UI_MENU_NET_DIRECT_PASTE_COPIED) && g_find == 1);
    picture("10-join");
    press(A);   // the cursor went to Join
    WAIT_FOR(g_toast == "Waiting for the host to let you in. Your code: 482 913. Tell it to the host.");
    CHECK(!g_asked && !direct_bridge_have_invite());
    g_open = true;
    frames(3);
    CHECK(shown(UI_MENU_NET_DIRECT_WAITING));
    T->leave();
    WAIT_FOR(g_find == 2);
    CHECK(!strcmp(g_why, "cancelled"));
    sm_stop();
    // A deliberate paste in Network wins over a later copy. Paste on the Join page can replace that choice.
    g_open = true;
    frames(4);
    g_clip = some_invite();
    choose("##net_direct_paste");
    CHECK(direct_bridge_have_invite());
    g_clip = some_invite();
    online_play();
    press(DOWN), press(A);
    CHECK(shown(UI_MENU_NET_DIRECT_PASTE_HAVE) && !shown(UI_MENU_NET_DIRECT_PASTE_COPIED));
    ctrl_v();
    CHECK(shown(UI_MENU_NET_DIRECT_PASTE_COPIED) && direct_bridge_have_invite());
    press(A);
    WAIT_FOR(view().state == DIRECT_WAITING);
    T->leave();
    WAIT_FOR(g_find == 2);
    sm_stop();
    CHECK(!direct_bridge_have_invite());
    g_clip = some_invite();
    online_play();   // the invitation used for the last attempt is gone
    press(DOWN), press(A);
    CHECK(shown(UI_MENU_NET_DIRECT_PASTE_COPIED) && !shown(UI_MENU_NET_DIRECT_PASTE_HAVE));
    net_ask_back();   // the menu key closes the question
    WAIT_FOR(g_find == 2);
    CHECK(!strcmp(g_why, "cancelled"));
}

// The clock only advances here, so even on a slow machine the presses straddle the guard exactly.
static void popups(void) {
    g_open = false;
    frames(3);   // the last room question has closed
    cfg_set("TOTK_DIRECT_POPUP", "1");
    cfg_set("TOTK_DIRECT_CONFIRM", "0");   // a shared invitation still knocks
    g_time = plat_now_ns() + 3000000000ull;
    g_view.state = DIRECT_HOSTING;
    g_view.players = 1;
    g_view.room = 100;
    auto knock = [](uint64_t player) {
        g_time += 300000000ull;
        g_view.knocks = 1;
        g_view.knock[0] = {player, g_time, 482913};
        frames(4);
    };
    auto settle = [] {
        for (int i = 0; i < 7; i++) g_time += 100000000ull, frame();
        frames(3);
    };
    const int before = said(KNOCK);
    knock(1);
    CHECK(g_asked && shown(UI_MENU_NET_DIRECT_LATER) && said(KNOCK) == before);
    for (int i = 0; i < 6; i++) g_time += 100000000ull, frame();
    g_time += 99999999ull;
    press(LEFT), press(A), press(B);
    CHECK(net_ask_back() && g_asked && !g_answered);
    g_time++;
    frames(4);
    picture("12-popup");
    press(A);   // Decide later has the cursor
    CHECK(!net_asking() && !g_answered && g_view.knocks && said(KNOCK) == before + 1);
    settle();
    CHECK(!g_asked && said(KNOCK) == before + 1);
    g_open = true;
    frames(3);
    CHECK(shown(UI_MENU_NET_DIRECT_LET_IN) && !shown(UI_MENU_NET_DIRECT_LATER));
    g_open = false;
    knock(2);
    settle();
    press(B);
    CHECK(!net_asking() && !g_answered && said(KNOCK) == before + 2);
    knock(3);
    settle();
    CHECK(!net_ask_back() && !net_asking() && !g_answered && said(KNOCK) == before + 3);
    frames(2);
    knock(4);
    settle();
    press(LEFT);
    g_view.knock[0] = {5, g_time, 123456};   // replacement before the press
    press(A);
    CHECK(!g_asked && !g_answered);
    g_time += 300000000ull;
    frames(4);
    CHECK(g_asked);
    press(RIGHT), press(A), press(B);
    CHECK(!g_answered && g_asked);
    settle();
    press(LEFT), press(A);
    CHECK(g_answered == 5 && g_accept && !g_asked);
    knock(6);
    settle();
    press(RIGHT), press(A);
    CHECK(g_answered == 6 && !g_accept && !g_asked);
    knock(7);
    CHECK(g_asked);
    g_view.knocks = 0;
    frame();
    CHECK(!g_asked && g_answered == 6);
    g_raid = true;
    knock(8);
    settle();
    CHECK(!g_asked && g_toast == KNOCK && said(KNOCK) == before + 4);
    g_raid = false;
    g_open = true;
    knock(9);
    CHECK(!g_asked && shown(UI_MENU_NET_DIRECT_KNOCK));
    g_open = false;
    g_eos = EOS_ASK_WAITING;
    knock(10);
    CHECK(shown(UI_MENU_NET_EOS_QUESTION) && !shown(UI_MENU_NET_DIRECT_LATER));
    press(B);
    CHECK(g_eos == EOS_ASK_BACK);
    knock(11);
    CHECK(g_asked);
    g_raid = true;   // a raid starting while the popup waits takes the controller back
    frame();
    CHECK(!g_asked && g_answered == 6);
    g_raid = false;
    knock(12);
    settle();
    press(LEFT);
    g_time += 201000000ull;   // a slow draw takes the cursor back and starts a new guard
    press(A);
    CHECK(g_asked && g_answered == 6);
    ImGuiIO &io = ImGui::GetIO();
    io.AddKeyEvent(A, true);
    settle();
    press(B);
    CHECK(g_asked && g_answered == 6);
    io.AddKeyEvent(A, false);
    frames(4);
    press(A);
    CHECK(!g_asked && g_answered == 6);   // back on Decide later
    g_pad_held = true;                   // a direction already held when the popup opened
    knock(13);
    settle();
    press(RIGHT), press(A);
    CHECK(g_asked && g_answered == 6 && !net_ask_back());
    frames(3);
    knock(14);
    settle();
    ImGuiWindow *window = ImGui::FindWindowByName("##net_knock");
    CHECK(window);
    io.AddMousePosEvent(window->Pos.x + window->Size.x / 5, window->Pos.y + window->Size.y - window->WindowPadding.y - 16);
    frames(2);
    io.AddMouseButtonEvent(0, true);
    frames(2);
    io.AddMouseButtonEvent(0, false);
    frames(3);
    CHECK(!g_asked && g_answered == 14 && g_accept);
    g_pad_held = false;

    // Three requests in the same snapshot. The second cannot inherit the first one's cursor or guard.
    g_time += 300000000ull;
    g_view.knocks = 3;
    for (unsigned i = 0; i < 3; i++) g_view.knock[i] = {20 + i, g_time, 200000 + i};
    frames(3);
    settle();
    press(LEFT), press(A);
    CHECK(g_answered == 20 && g_accept && g_view.knocks == 2);
    g_time += 300000000ull;
    frames(3);
    press(A), press(B);
    CHECK(g_asked && g_answered == 20);
    settle();
    press(RIGHT), press(A);
    CHECK(g_answered == 21 && !g_accept && g_view.knocks == 1);
    g_time += 300000000ull;
    frames(3);
    settle();
    press(B);
    CHECK(!g_asked && g_view.knock[0].player == 22 && g_answered == 21);
    // Network tab knock guard: opening on an already-old knock starts a fresh 0.7 s unstalled guard,
    // initial focus is on the harmless code row (neither Let in nor Refuse), stalls and held pad block keyboard/pad.
    cfg_set("TOTK_DIRECT_POPUP", "0");
    g_time += 2000000000ull;
    g_view.knocks = 1;
    g_view.knock[0] = {30, g_time - 1500000000ull, 654321};   // already 1.5 s old before tab opens
    g_open = true;
    opt_focus_first();
    frames(2);
    press(DOWN), press(A);   // too soon on newly opened tab: ignored, cursor snaps back to harmless row
    CHECK(g_view.knocks == 1 && g_answered == 21);
    settle();
    press(A);   // armed, but cursor is on the harmless code row: neither Let in nor Refuse
    CHECK(g_view.knocks == 1 && g_answered == 21);
    press(DOWN);   // move to Let in
    g_time += 201000000ull;   // stall resets guard and returns cursor to harmless row
    press(A);
    CHECK(g_view.knocks == 1 && g_answered == 21);
    g_pad_held = true;
    settle();
    press(DOWN), press(A);   // held pad blocks keyboard/pad activation
    CHECK(g_view.knocks == 1 && g_answered == 21);
    g_pad_held = false;
    frames(4);
    press(A);   // back on harmless row
    CHECK(g_view.knocks == 1 && g_answered == 21);
    press(DOWN), press(A);   // now Let in succeeds
    CHECK(g_answered == 30 && g_accept && g_view.knocks == 0);
    // Closing and reopening the tab resets the guard immediately.
    g_time += 300000000ull;
    g_view.knocks = 1;
    g_view.knock[0] = {31, g_time, 111222};
    opt_focus_first();
    frames(2);
    settle();
    g_open = false;
    frame();
    g_open = true;
    opt_focus_first();
    frames(2);
    press(DOWN), press(DOWN), press(A);   // freshly reopened: Refuse blocked during new guard
    CHECK(g_view.knocks == 1 && g_answered == 30);
    settle();
    press(DOWN), press(DOWN), press(A);   // armed: Refuse succeeds
    CHECK(g_answered == 31 && !g_accept && g_view.knocks == 0);
    g_view = {};
    g_time += 300000000ull;
    g_open = false;
    frames(3);
}

static void epic(void) {
    g_code = "K7M9P4X2QRTB";
    g_time += 300000000ull;
    frames(3);
    g_code = nullptr;
    CHECK(g_clip == "K7M9-P4X2-QRTB");
    for (const char *clip : {"K7M9-P4X2-QRTB", "ABCDEFGHJKLM", "ABCD-EFGH-JKLM ", "ABCD-EFGH-JKL1",
                             "abcd-efgh-jklm", "ABCD-EFGH-JKLM"}) {
        g_clip = clip;
        eos_bridge_clear_codes();
        g_eos = EOS_ASK_WAITING;
        frames(4);
        press(DOWN), press(A);
        CHECK(shown(UI_MENU_NET_EOS_ENTER) && g_clip == clip && g_eos == EOS_ASK_WAITING);
        char code[EOS_CODE_CAP];
        CHECK(!eos_bridge_get_join_code(code, sizeof code));
        const bool valid = !strcmp(clip, "ABCD-EFGH-JKLM");
        CHECK(g_slots == (valid ? "* * * * - * * * * - J K L M " : "_ _ _ _ - _ _ _ _ - _ _ _ _ "));
        press(A);
        if (valid) {
            CHECK(g_eos == EOS_ASK_JOIN && eos_bridge_get_join_code(code, sizeof code) && !strcmp(code, "ABCDEFGHJKLM"));
        } else {
            CHECK(g_eos == EOS_ASK_WAITING);   // A was Paste, never Join
            press(B), press(B);
            CHECK(g_eos == EOS_ASK_BACK);
        }
        frames(3);
        CHECK(test_epic_empty());
    }
    eos_bridge_clear_codes();
    for (int i = 0; i < 5; i++) {
        g_eos = EOS_ASK_WAITING;
        frames(4);
        press(DOWN), press(A);
        CHECK(!test_epic_empty() && g_slots == "* * * * - * * * * - J K L M ");
        if (!i) g_eos = EOS_ASK_NONE;   // timeout
        if (i == 1) CHECK(!net_ask_back());
        if (i == 2) {
            ctrl_v();
            CHECK(g_slots == "A B C D - E F G H - J K L M ");
        }
        if (i == 3) {
            type("Z");
            CHECK(g_slots == "Z _ _ _ - _ _ _ _ - _ _ _ _ ");
        }
        if (i == 4) {
            press(ImGuiKey_Backspace);
            CHECK(g_slots == "A B C D - E F G H - J K L _ ");
        }
        if (i >= 2) press(B), press(B);
        frames(3);
        char raw[EOS_CODE_CAP];
        CHECK(test_epic_empty() && !eos_bridge_get_join_code(raw, sizeof raw));
    }
}

// Who comes and goes in a Steam room, as the player reads it.
static void room(int players, const char *says) {
    g_players = players;
    g_toast = "nothing new";
    g_time += 300000000ull;
    frames(2);
    CHECK(g_toast.find(says) != std::string::npos);
}

static void steam_room(void) {
    g_play_on = g_opened = 1;
    room(1, "nothing new");   // ov_lan.c says that a room was opened
    room(2, "A friend is in your room (2 of 4).");
    CHECK(g_toast.find("Create a Room") != std::string::npos);
    room(2, "nothing new");
    room(1, "A player left the room (1 of 4).");
    g_play_on = 0;
    room(0, "nothing new");   // left on purpose
    g_play_on = 1, g_opened = 0;
    room(2, "nothing new");
    room(3, "Another player is in the room (3 of 4).");
    room(0, "The online room was closed");
    room(2, "nothing new");
    g_was_out = 1;
    room(0, "The host removed you");
    g_was_out = 0;
    // The Network tab: the host has a button for each other player, a friend has none.
    const std::string before = cfg_value("TOTK_NET_TRANSPORT");
    cfg_set("TOTK_NET_TRANSPORT", "steam");
    g_open = true, g_opened = 1, g_players = 3;
    frames(4);
    CHECK(shown(UI_MENU_NET_DIRECT_PLAYER2) && shown(UI_MENU_NET_DIRECT_PLAYER3) && !shown(UI_MENU_NET_DIRECT_PLAYER4));
    choose("##net_out_0000000000000066");
    CHECK(g_out == 102 && shown(UI_MENU_NET_ROOM_REMOVE_DESC));
    picture("16-steam-room");
    g_opened = 0;
    frames(4);
    CHECK(shown(UI_MENU_NET_DIRECT_JOINED) && !shown(UI_MENU_NET_DIRECT_REMOVE));
    g_players = 0;
    frames(4);
    CHECK(!shown(UI_MENU_NET_DIRECT_JOINED));
    cfg_set("TOTK_NET_TRANSPORT", before.c_str());
    g_open = false;
    g_play_on = 0;
}

static void steam(void) {
    steam_room();
    CHECK(!strcmp(cfg_value("TOTK_STEAM_LOBBY"), "ask"));
    for (int i = 0; i < 5; i++) {
        g_steam = STEAM_ASK_WAITING;
        frames(4);
        CHECK(g_asked && shown(UI_MENU_NET_STEAM_QUESTION) && shown(UI_MENU_NET_FRIENDS) && shown(UI_MENU_NET_JOIN));
        if (i == 0) picture("13-steam"), press(A);
        if (i == 1) press(DOWN), press(A);
        if (i == 2) press(B);
        if (i == 3) press(DOWN), press(DOWN), press(A);
        if (i == 4) CHECK(!net_ask_back());
        frames(3);
        CHECK(!g_asked && g_steam == (i == 0 ? STEAM_ASK_HOST : i == 1 ? STEAM_ASK_JOIN : STEAM_ASK_BACK));
    }
}

int main(int argc, char **argv) {
    CHECK(argc == 4);
    (void)argv[1];
    g_pictures = argv[2];
    T = lan_transport("direct");
    CHECK(T);
    cfg_init();
    cfg_set("TOTK_NET_TRANSPORT", "direct");
    cfg_set("TOTK_MENU_LANG", "en");
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(1280, 1000);
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    CHECK(io.Fonts->AddFontFromFileTTF(argv[3], 26));
    unsigned char *tex;
    int w, h;
    io.Fonts->GetTexDataAsAlpha8(&tex, &w, &h);
    ImGuiStyle &s = ImGui::GetStyle();   // the sizes of menu.cpp style_init
    s.WindowRounding = 14, s.FrameRounding = 8, s.WindowPadding = ImVec2(28, 22), s.FramePadding = ImVec2(14, 8), s.ItemSpacing = ImVec2(14, 12);
    opt_theme(2);
    settings();
    const std::string part = getenv("SPR_TEST_FAULT");
    if (part != "visitor") direct_bridge_accept_warning();
    if (part == "visitor") {
        hosting();
        for (int how = 0; how < 3; how++) knock_seen(how);
    }
    else if (part == "invite_refused") refused();
    else if (part == "invite_slow") two_wishes();
    else if (part == "gone") {
        online_play();
        press(A);
        WAIT_FOR(g_find == 3);
        WAIT_FOR(g_toast == "The host closed the room.");
        leave();
        CHECK(said("The host closed the room.") == 1);
    }
    else { joining(); popups(); epic(); steam(); }
    CHECK(g_toasts.find("SPRD1-") == std::string::npos && g_log.find("SPRD1-") == std::string::npos);
    CHECK(g_toasts.find("1.2.3.4") == std::string::npos && g_log.find("1.2.3.4") == std::string::npos && g_log.find("192.168.") == std::string::npos);
    CHECK(cfg_save());
    ImGui::DestroyContext();
    printf("net_page %s passed\n", getenv("SPR_TEST_FAULT"));
    return 0;
}
