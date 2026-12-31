// Network tab for the in-game F1 menu: separates Local LAN Play from optional online transports (Steam Networking and
// Epic Online Services, or a direct connection to the host) and exposes opt-in framework installation.
// Changing a setting here never launches a bridge or contacts the internet.
#include <stdio.h>
#include <string.h>

#include "imgui.h"
#include "imgui_internal.h"   // input still queued for later frames
#include "ui/menu.h"
#include "ui/net_page.h"
#include "ui/option_rows.h"

extern "C" {
#include "cfg.h"
#include "net_install.h"
#include "net_settings.h"
#include "platform/direct_bridge.h"
#include "platform/eos_bridge.h"
#include "platform/lan.h"
#include "platform/platform.h"
#include "platform/steam_bridge.h"
#include "raiders_net.h"
#include "ui/menu_toast.h"
#include "ui_text.h"
}

struct FrameworkUi {
    const char *install_id;
    const char *folder_id;
    const char *none_text;
    UiTextId framework, framework_desc;
    UiTextId folder, folder_desc;
    UiTextId ask, manual_ask;
    UiTextId override_ok, override_bad;
};

// Those with files to add. The direct connection's only file comes with the game.
enum { FW_UI_COUNT = NET_FW_EOS + 1 };
static_assert(NET_FW_STEAM == 0 && NET_FW_EOS == 1 && (int)NET_FW_DIRECT == (int)FW_UI_COUNT, "framework table order");

static const FrameworkUi kFrameworks[FW_UI_COUNT] = {
    {
        "##net_steam_install", "##net_steam_folder", "the Steam bridge is not installed",
        UI_MENU_NET_FRAMEWORK, UI_MENU_NET_FRAMEWORK_DESC,
        UI_MENU_NET_FOLDER, UI_MENU_NET_FOLDER_DESC,
        UI_MENU_NET_ASK, UI_MENU_NET_MANUAL_ASK,
        UI_MENU_NET_OVERRIDE, UI_MENU_NET_OVERRIDE_BAD,
    },
    {
        "##net_eos_install", "##net_eos_folder", "the EOS bridge is not installed",
        UI_MENU_NET_EOS_FRAMEWORK, UI_MENU_NET_EOS_FRAMEWORK_DESC,
        UI_MENU_NET_EOS_FOLDER, UI_MENU_NET_EOS_FOLDER_DESC,
        UI_MENU_NET_EOS_ASK, UI_MENU_NET_EOS_MANUAL_ASK,
        UI_MENU_NET_EOS_OVERRIDE, UI_MENU_NET_EOS_OVERRIDE_BAD,
    },
};

static const char kConfirmId[] = "##net_framework_confirm";

static int g_ask_fw = -1;
static int g_popup_fw = -1;
static bool g_folder_failed[FW_UI_COUNT];
static bool g_start_failed[FW_UI_COUNT];
static int g_eos_copy_state;   // 0 none, 1 copied, -1 failed
static uint64_t g_eos_copy_until;
static bool g_eos_paste_bad;

static void open_fw_folder(int fw) {
    g_folder_failed[fw] = !net_install_open_folder(fw);
}

enum { CODE_SHOWN = EOS_CODE_CAP + 2 };   // XXXX-XXXX-XXXX
static void format_code(const char raw[EOS_CODE_CAP], char out[CODE_SHOWN]) {
    snprintf(out, CODE_SHOWN, "%.4s-%.4s-%.4s", raw, raw + 4, raw + 8);
}

// Keep only a fingerprint of the last successful copy, so Join skips our own room even after we leave it.
static uint32_t g_own_code, g_own_invite;
static char g_offered[DIRECT_INVITE_CAP];   // only while the Direct Join page is open
static bool g_copied_code, g_copied_invite;

static uint32_t fingerprint(const char *text) {
    return sprd_crc32((const uint8_t *)text, strlen(text));
}

static bool copy_code(const char *shown) {
    if (!plat_clipboard_set_private(shown)) return false;
    g_own_code = fingerprint(shown);
    g_copied_code = true;
    return true;
}

static const char *framework_status(int state, int pct, char *buf, size_t cap) {
    switch (state) {
    case NET_FW_HERE:
        return menu_text(UI_MENU_NET_INSTALLED);
    case NET_FW_PARTIAL:
        return menu_text(UI_MENU_NET_PARTIAL);
    case NET_FW_LOADING:
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        snprintf(buf, cap, menu_text(UI_MENU_NET_LOADING), pct);
        return buf;
    case NET_FW_FAILED:
        return menu_text(UI_MENU_NET_FAILED);
    default:
        return menu_text(UI_MENU_NET_NONE);
    }
}

static void row_transport(bool steam_ready, bool eos_ready, bool direct_ready) {
    const char *values[4] = {"lan"};
    const char *names[4] = {menu_text(UI_MENU_NET_AUTO)};   // "lan": no choice made, raiders_net.c takes what is installed
    int n = 1;

    if (steam_ready) {
        values[n] = "steam";
        names[n++] = menu_text(UI_MENU_NET_STEAM);
    }
    if (eos_ready) {
        values[n] = "eos";
        names[n++] = menu_text(UI_MENU_NET_EOS);
    }
    if (direct_ready) {
        values[n] = "direct";
        names[n++] = menu_text(UI_MENU_NET_DIRECT);
    }

    const char *key = "TOTK_NET_TRANSPORT";
    const char *current = cfg_value(key);

    // Keep an unavailable saved transport visible and reversible back to Local LAN, without silently overwriting it.
    if (n == 1 && !strcmp(current, "lan"))
        opt_disable_next(UI_MENU_NET_NEEDS_BRIDGE);

    opt_choice_list(key, UI_MENU_NET_TRANSPORT, values, names, n, UI_MENU_NET_TRANSPORT_DESC);

    current = cfg_value(key);
    if (!strcmp(current, "steam")) {
        if (!steam_ready) opt_text(UI_MENU_NET_UNAVAILABLE, true);
    } else if (!strcmp(current, "eos")) {
        if (!eos_ready) opt_text(UI_MENU_NET_EOS_UNAVAILABLE, true);
    } else if (!strcmp(current, "direct")) {
        if (!direct_ready) opt_text(UI_MENU_NET_DIRECT_UNAVAILABLE, true);
    } else if (strcmp(current, "lan")) {
        opt_text(UI_MENU_NET_UNKNOWN, true);
    } else if (!steam_ready && !eos_ready && !direct_ready) {
        opt_line(menu_text(UI_MENU_NET_NEEDS_BRIDGE));
    }
}

static void rows_lan(void) {
    opt_group(UI_MENU_NET_LAN);
    opt_text(UI_MENU_NET_LAN_DESC);
    opt_line(menu_text(net_lan_addr() ? UI_MENU_NET_ADDR_SET : UI_MENU_NET_ADDR_AUTO));
}

static void draw_framework_rows(int fw, int state, int pct, bool ready, const char *override_path) {
    const FrameworkUi &ui = kFrameworks[fw];
    char status[128];
    const char *value = override_path && ready
                            ? menu_text(UI_MENU_NET_INSTALLED)
                            // The helper ships with the game, so before the download only that is missing: not a fault.
                            : framework_status(state == NET_FW_PARTIAL && net_install_can_download(fw) ? NET_FW_NONE : state,
                                               pct, status, sizeof status);

    if (opt_button(ui.install_id, ui.framework, ui.framework_desc, value)) {
        if (state == NET_FW_LOADING) {
            net_install_cancel();
        } else if (state == NET_FW_HERE) {
            open_fw_folder(fw);
        } else {
            g_start_failed[fw] = false;
            g_ask_fw = fw;
        }
    }

    if (state == NET_FW_LOADING) {
        opt_line(menu_text(UI_MENU_NET_CANCEL_HINT));
    } else if (state == NET_FW_FAILED) {
        const char *error = net_install_error();
        if (error && *error) opt_line(error);
    } else if (state == NET_FW_PARTIAL && !net_install_can_download(fw)) {
        const char *problem = net_install_problem(fw);
        if (problem && *problem) opt_line(problem);
        opt_line(menu_text(UI_MENU_NET_MANUAL));
    } else if (state == NET_FW_NONE && !(override_path && ready)) {
        const char *problem = net_install_problem(fw);
        if (problem && *problem && strcmp(problem, ui.none_text))
            opt_line(problem);
        if (!net_install_can_download(fw))
            opt_line(menu_text(UI_MENU_NET_MANUAL));
    }

    if (g_start_failed[fw] && state != NET_FW_LOADING && state != NET_FW_HERE)
        opt_text(UI_MENU_NET_FAILED, true);

    if (override_path)
        opt_text(ready ? ui.override_ok : ui.override_bad, !ready);

    if (opt_button(ui.folder_id, ui.folder, ui.folder_desc))
        open_fw_folder(fw);

    if (g_folder_failed[fw])
        opt_text(UI_MENU_ACTION_FAILED, true);
}

static void rows_room(int (*players)(int *, uint64_t *), int (*remove)(uint64_t));

static void rows_steam(int state, int pct, bool ready, const char *override_path) {
    static const UiTextId modes[] = {
        UI_MENU_NET_EOS_EACH,
        UI_MENU_NET_AUTO,
        UI_MENU_NET_FRIENDS,
        UI_MENU_NET_INVITE,
        UI_MENU_NET_JOIN,
    };

    opt_group(UI_MENU_NET_STEAM);
    rows_room(steam_bridge_players, steam_bridge_remove);
    opt_choice("TOTK_STEAM_LOBBY", UI_MENU_NET_LOBBY, modes, IM_ARRAYSIZE(modes), UI_MENU_NET_LOBBY_DESC);
    draw_framework_rows(NET_FW_STEAM, state, pct, ready, override_path);
}

static void rows_eos(int state, int pct, bool ready, const char *override_path) {
    static const UiTextId modes[] = {
        UI_MENU_NET_EOS_EACH,
        UI_MENU_NET_EOS_HOST,
        UI_MENU_NET_EOS_JOIN,
    };

    opt_group(UI_MENU_NET_EOS);
    rows_room(eos_bridge_players, eos_bridge_remove);

    if (opt_choice("TOTK_EOS_LOBBY", UI_MENU_NET_EOS_LOBBY, modes, IM_ARRAYSIZE(modes), UI_MENU_NET_EOS_LOBBY_DESC)) {
        g_eos_paste_bad = false;
        if (strcmp(cfg_value("TOTK_EOS_LOBBY"), "join") != 0)
            eos_bridge_clear_codes();
    }

    const bool joining = !strcmp(cfg_value("TOTK_EOS_LOBBY"), "join");
    char raw[EOS_CODE_CAP] = "";
    char shown[CODE_SHOWN] = "";

    if (!joining) {
        bool have = eos_bridge_active_code(raw, sizeof raw) != 0;
        if (have) format_code(raw, shown);
        if (!have) opt_disable_next(UI_MENU_NET_EOS_WAIT);

        const char *val = shown;
        if (g_eos_copy_state && plat_now_ns() < g_eos_copy_until)
            val = menu_text(g_eos_copy_state > 0 ? UI_MENU_COPY_INFO_DONE : UI_MENU_ACTION_FAILED);
        else
            g_eos_copy_state = 0;

        if (opt_button("##net_eos_copy", UI_MENU_NET_EOS_COPY, UI_MENU_NET_EOS_COPY_DESC, val) && have) {
            g_eos_copy_state = copy_code(shown) ? 1 : -1;
            g_eos_copy_until = plat_now_ns() + 2000000000ull;
        }
    } else {
        if (eos_bridge_get_join_code(raw, sizeof raw)) format_code(raw, shown);
        if (opt_button("##net_eos_paste", UI_MENU_NET_EOS_PASTE, UI_MENU_NET_EOS_PASTE_DESC, shown)) {
            char clip[64] = "";
            g_eos_paste_bad = !(plat_clipboard_get(clip, sizeof clip) && eos_bridge_set_join_code(clip));
            sprd_wipe(clip, sizeof clip);
        }
        if (g_eos_paste_bad) opt_text(UI_MENU_NET_EOS_INVALID, true);
    }
    sprd_wipe(raw, sizeof raw);
    sprd_wipe(shown, sizeof shown);

    draw_framework_rows(NET_FW_EOS, state, pct, ready, override_path);
}

// ---- the direct connection (platform/direct_bridge.h)

enum { POPUP_NONE, POPUP_CONFIRM, POPUP_ADDRESS, POPUP_PORT };
static const char kPopupId[] = "##net_direct_popup", kPortKey[] = "TOTK_DIRECT_PORT", kConfirmKey[] = "TOTK_DIRECT_CONFIRM";
static const char kAddressId[] = "##net_direct_addr";
static int g_popup_ask, g_popup;             // POPUP_*: to open, open
static char g_typed[24];                     // what the pad of a popup has so far, wrong characters too
static bool g_typed_bad, g_unsaved, g_paste_bad, g_no_home;
static uint64_t g_addr_until;                // the address is shown until then
static int g_invite_kind, g_invite_result;   // of the last one that came: SPRD_KIND_*; 1 copied, -1 failed
static uint64_t g_invite_until;
static uint64_t g_tab_seen;                  // when this tab was last drawn
static int g_tab_frame;                      // ImGui frame when this tab was last drawn
struct KnockGuard {
    uint64_t ready_at, last_draw;
    bool live, mouse;
    ImGuiID click;
};
struct KnockNote {
    uint64_t player;
    bool seen, told, dismissed, visible;
    KnockGuard guard;
};
static KnockNote g_knocks[DIRECT_KNOCKS];   // player 0: free
static struct {
    unsigned room;
    DirectKnock knock;
    uint64_t dismiss_at;
    KnockGuard guard;
} g_question;

// A stalled frame cannot count as time to read the code. ImGui may spread queued presses over several frames.
// Wait for an empty queue and neutral input. A stuck pad still leaves a fresh mouse click and the menu key available.
static void arm_guard(KnockGuard &q, uint64_t now, bool pad_held) {
    if (!q.ready_at || now - q.last_draw > 200000000ull) {
        q.ready_at = now + 700000000ull;
        q.live = q.mouse = false;
        q.click = 0;
    }
    q.last_draw = now;
    if (q.live || now < q.ready_at) return;
    const ImGuiIO &io = ImGui::GetIO();
    bool keys = pad_held;
    for (const auto &e : ImGui::GetCurrentContext()->InputEventsQueue) {
        if (e.Type == ImGuiInputEventType_MouseButton) return;
        if (e.Type == ImGuiInputEventType_Key) keys = true;
    }
    for (int i = 0; i < ImGuiMouseButton_COUNT; i++)
        if (io.MouseDown[i] || io.MouseReleased[i]) return;
    q.mouse = true;
    if (keys) return;
    for (const auto &key : io.KeysData)
        if (key.Down) return;
    q.live = true;
}

static KnockNote *knock_note(uint64_t player) {
    KnockNote *free_one = &g_knocks[0];
    for (auto &e : g_knocks) {
        if (e.player == player) return &e;
        if (!e.player) free_one = &e;
    }
    *free_one = {player, false, false, false, false, {}};
    return free_one;
}

static const char *six_digits(uint32_t code, char out[8]) {
    snprintf(out, 8, "%03u %03u", (unsigned)(code / 1000 % 1000), (unsigned)(code % 1000));
    return out;
}

static void toast(UiTextId id, unsigned ms) { menu_toast_for(menu_text(id), ms); }

static bool g_pasted_here;   // the pending invitation was pasted on Join, rather than in Network
static bool paste_invite(bool on_join) {
    char clip[DIRECT_PASTE_CAP] = "";
    const bool ok = plat_clipboard_get(clip, sizeof clip) && direct_bridge_set_invite(clip);
    g_pasted_here = ok && on_join;
    if (!ok) direct_bridge_clear_invite();   // also when there is no text
    sprd_wipe(clip, sizeof clip);
    return ok;
}

// Read once on entering Join. Keep the automatic choice on this page until the player actually presses Join.
static void read_invite(char out[DIRECT_INVITE_CAP]) {
    char clip[DIRECT_PASTE_CAP] = "";
    sprd_wipe(out, DIRECT_INVITE_CAP);
    if (plat_clipboard_get(clip, sizeof clip) && sprd_invite_find(clip, strlen(clip), out) &&
        g_copied_invite && fingerprint(out) == g_own_invite)
        sprd_wipe(out, DIRECT_INVITE_CAP);
    sprd_wipe(clip, sizeof clip);
}

// Who knocks at this host's room, first on the page. Uses the same unstalled visibility and neutral-input guard as
// the popup, and starts focus on a harmless code row so neither "Let in" nor "Refuse" can be hit accidentally.
static void rows_knocks(const DirectView &v, bool pad_held) {
    const uint64_t now = plat_now_ns();
    const bool tab_fresh = ImGui::GetFrameCount() != g_tab_frame + 1;
    for (auto &e : g_knocks) {
        bool waits = false;
        for (int i = 0; i < v.knocks; i++) waits |= v.knock[i].player == e.player;
        if (!waits) e = {};
        else if (tab_fresh) e.visible = false, e.guard = {};
    }
    for (int i = 0; i < v.knocks; i++) {
        const DirectKnock &k = v.knock[i];
        KnockNote *q = knock_note(k.player);
        const bool was_live = q->guard.live;
        if (q->visible) arm_guard(q->guard, now, pad_held);
        else q->guard = {};
        const bool live = q->guard.live && was_live;   // the arming frame keeps focus on the harmless row

        char code[8], text[256], hold[40], yes[40], no[40];
        six_digits(k.code, code);
        snprintf(text, sizeof text, menu_text(UI_MENU_NET_DIRECT_KNOCK_CODE), code);
        snprintf(hold, sizeof hold, "##net_ask_%016llx", (unsigned long long)k.player);
        snprintf(yes, sizeof yes, "##net_in_%016llx", (unsigned long long)k.player);
        snprintf(no, sizeof no, "##net_no_%016llx", (unsigned long long)k.player);
        const float top = ImGui::GetCursorScreenPos().y;
        opt_group(UI_MENU_NET_DIRECT_KNOCK);
        ImGui::TextWrapped("%s", text);
        // Harmless first row: takes the tab's initial cursor so an accidental press does nothing.
        (void)opt_button(hold, UI_MENU_NET_DIRECT_KNOCK, UI_MENU_NET_DIRECT_LET_IN_DESC, code);
        const ImGuiID hold_id = ImGui::GetItemID();

        // Separate IDs keep a mouse press started during the guard from finishing on a live button.
        ImGui::PushID(q->guard.live ? 2 : q->guard.mouse ? 1 : 0);
        auto button = [&](const char *id, UiTextId label, UiTextId desc) {
            const bool pressed = opt_button(id, label, desc, code);
            if (!live && ImGui::IsItemFocused()) ImGui::SetFocusID(hold_id, ImGui::GetCurrentWindow());
            if (live) return pressed;
            if (!q->guard.mouse) return false;
            if (ImGui::IsItemClicked()) q->guard.click = ImGui::GetItemID();
            return q->guard.click == ImGui::GetItemID() && ImGui::IsMouseReleased(0) && ImGui::IsItemHovered();
        };
        const bool yes_hit = button(yes, UI_MENU_NET_DIRECT_LET_IN, UI_MENU_NET_DIRECT_LET_IN_DESC);
        const bool no_hit = button(no, UI_MENU_NET_DIRECT_REFUSE, UI_MENU_NET_DIRECT_REFUSE_DESC);
        ImGui::PopID();
        if (!ImGui::IsMouseDown(0)) q->guard.click = 0;

        const ImDrawList *pane = ImGui::GetWindowDrawList();   // the part of the list that is on the screen
        const bool whole = top >= pane->GetClipRectMin().y && ImGui::GetItemRectMax().y <= pane->GetClipRectMax().y;
        q->visible = whole;
        if (!whole) q->guard = {};
        else if (!q->guard.ready_at) arm_guard(q->guard, now, pad_held);
        q->seen |= q->guard.live && whole;
        if (whole && yes_hit) direct_bridge_let_in(v.room, k.player, 1);
        else if (whole && no_hit) direct_bridge_let_in(v.room, k.player, 0);
    }
}

static void ask_invite(unsigned room, int kind) {
    const int e = direct_bridge_new_invite(room, kind);
    if (e == DIRECT_INVITE_BUSY) return;   // the result of the one before is still to come
    g_invite_result = 0;
    g_no_home = e == DIRECT_INVITE_NO_ADDRESS && kind == SPRD_KIND_HOME;
}

static void row_invite(const DirectView &v, int kind, const char *id, UiTextId label, UiTextId desc, bool address) {
    if (v.state != DIRECT_HOSTING) opt_disable_next(UI_MENU_NET_DIRECT_NO_ROOM);
    else if (!address) opt_disable_next(UI_MENU_NET_DIRECT_NO_ADDR);
    const bool note = g_invite_result && g_invite_kind == kind && plat_now_ns() < g_invite_until;
    const char *value = !note ? "" : menu_text(g_invite_result > 0 ? UI_MENU_COPY_INFO_DONE : UI_MENU_ACTION_FAILED);
    if (opt_button(id, label, desc, value)) ask_invite(v.room, kind);
}

static void line_status(const DirectView &v) {
    char text[256], code[8];
    switch (v.state) {
    case DIRECT_CONNECTING:
        opt_text(UI_MENU_NET_DIRECT_CONNECTING);
        return;
    case DIRECT_WAITING:
        snprintf(text, sizeof text, menu_text(UI_MENU_NET_DIRECT_WAITING), six_digits(v.code, code));
        break;
    case DIRECT_HOSTING:
        snprintf(text, sizeof text, menu_text(UI_MENU_NET_DIRECT_OPEN), v.players);
        break;
    case DIRECT_JOINED:
        snprintf(text, sizeof text, menu_text(UI_MENU_NET_DIRECT_JOINED), v.players);
        break;
    default:
        opt_line(menu_text(UI_MENU_NET_DIRECT_IDLE));
        return;
    }
    ImGui::TextWrapped("%s", text);
    if (v.state != DIRECT_HOSTING) return;
    if (v.old_invites) opt_text(UI_MENU_NET_DIRECT_OLD, true);
    else if (v.players == 1 && !v.knocks) opt_line(menu_text(UI_MENU_NET_DIRECT_NOBODY));
}

// One button for each player but the host, who has the first place.
template <class Remove> static void rows_remove(const uint64_t *place, UiTextId desc, Remove remove) {
    static const UiTextId names[DIRECT_PLACES] = {UI_MENU_NET_DIRECT_PLAYERS, UI_MENU_NET_DIRECT_PLAYER2,
                                                  UI_MENU_NET_DIRECT_PLAYER3, UI_MENU_NET_DIRECT_PLAYER4};
    for (int i = 1; i < DIRECT_PLACES; i++) {
        char id[40];
        if (!place[i]) continue;
        snprintf(id, sizeof id, "##net_out_%016llx", (unsigned long long)place[i]);
        if (opt_button(id, names[i], desc, menu_text(UI_MENU_NET_DIRECT_REMOVE))) remove(place[i]);
    }
}

static void rows_direct(const DirectView &v, bool ready, const char *override_path) {
    static const UiTextId modes[] = {UI_MENU_NET_EOS_EACH, UI_MENU_NET_DIRECT_HOST, UI_MENU_NET_DIRECT_JOIN};
    const char *const lobby_key = "TOTK_DIRECT_LOBBY";
    const bool hosting = v.state == DIRECT_HOSTING;

    opt_group(UI_MENU_NET_DIRECT);
    uint32_t addr = 0;
    const int kind = direct_bridge_address(&addr);
    auto invitations = [&] {
        row_invite(v, SPRD_KIND_INTERNET, "##net_direct_copy", UI_MENU_NET_DIRECT_COPY_INTERNET,
                   UI_MENU_NET_DIRECT_COPY_INTERNET_DESC, kind == SPRD_ADDR_PUBLIC);
        row_invite(v, SPRD_KIND_HOME, "##net_direct_home", UI_MENU_NET_DIRECT_COPY_HOME, UI_MENU_NET_DIRECT_COPY_HOME_DESC, true);
        if (g_no_home) opt_text(UI_MENU_NET_DIRECT_NO_HOME, true);
    };
    const bool room = hosting || v.state == DIRECT_JOINED;
    if (room) {
        line_status(v);
        invitations();
    }
    if (hosting && v.players > 1) {
        opt_group(UI_MENU_NET_DIRECT_PLAYERS);
        rows_remove(v.place, UI_MENU_NET_DIRECT_REMOVE_DESC, [&](uint64_t player) { direct_bridge_remove(v.room, player); });
    }

    opt_text(UI_MENU_NET_DIRECT_ABOUT);
    if (override_path) opt_text(ready ? UI_MENU_NET_DIRECT_OVERRIDE : UI_MENU_NET_DIRECT_OVERRIDE_BAD, !ready);
    else if (!ready) opt_line(net_install_problem(NET_FW_DIRECT));
    if (!room) line_status(v);

    if (opt_choice(lobby_key, UI_MENU_NET_DIRECT_ROOM, modes, IM_ARRAYSIZE(modes), UI_MENU_NET_DIRECT_ROOM_DESC)) {
        g_paste_bad = false;
        if (!strcmp(cfg_value(lobby_key), "host")) direct_bridge_clear_invite();
    }
    const char *lobby = cfg_value(lobby_key);

    if (!room) invitations();
    if (hosting || strcmp(lobby, "join")) {
        char shown[16] = "";
        if (addr && plat_now_ns() < g_addr_until) lan_text(addr, shown);
        if (opt_button(kAddressId, UI_MENU_NET_DIRECT_ADDR, UI_MENU_NET_DIRECT_ADDR_DESC,
                       shown[0] ? shown : menu_text(addr ? UI_MENU_NET_DIRECT_ADDR_HIDDEN : UI_MENU_NET_DIRECT_ADDR_NONE)))
            g_popup_ask = POPUP_ADDRESS;
        if (kind == SPRD_ADDR_PRIVATE) opt_text(UI_MENU_NET_DIRECT_ADDR_PRIVATE, true);
        if (kind == SPRD_ADDR_SHARED) opt_text(UI_MENU_NET_DIRECT_ADDR_SHARED, true);
        if (g_unsaved) opt_text(UI_MENU_NET_DIRECT_ADDR_UNSAVED, true);
        if (addr && opt_button("##net_direct_show", UI_MENU_NET_DIRECT_ADDR_SHOW, UI_MENU_NET_DIRECT_ADDR_SHOW_DESC))
            g_addr_until = plat_now_ns() + 10000000000ull;

        if (opt_button(kPortKey, UI_MENU_NET_DIRECT_PORT, UI_MENU_NET_DIRECT_PORT_DESC, cfg_value(kPortKey)))
            g_popup_ask = POPUP_PORT;
        const bool confirm = cfg_bool(kConfirmKey) != 0;
        if (opt_button(kConfirmKey, UI_MENU_NET_DIRECT_CONFIRM, UI_MENU_NET_DIRECT_CONFIRM_DESC,
                       menu_text(confirm ? UI_MENU_ON : UI_MENU_OFF))) {
            if (confirm) g_popup_ask = POPUP_CONFIRM;
            else cfg_set(kConfirmKey, "1"), opt_save_soon();
        }
        opt_toggle("TOTK_DIRECT_POPUP", UI_MENU_NET_DIRECT_POPUP, UI_MENU_NET_DIRECT_POPUP_DESC);
        opt_toggle("TOTK_DIRECT_SQUAD", UI_MENU_NET_DIRECT_SQUAD, UI_MENU_NET_DIRECT_SQUAD_DESC);
    }
    if (!hosting && strcmp(lobby, "host")) {
        const bool have = direct_bridge_have_invite() != 0;
        if (opt_button("##net_direct_paste", UI_MENU_NET_DIRECT_PASTE, UI_MENU_NET_DIRECT_PASTE_DESC,
                       have ? menu_text(UI_MENU_NET_DIRECT_PASTE_READY) : ""))
            g_paste_bad = !paste_invite(false);
        if (g_paste_bad) opt_text(UI_MENU_NET_DIRECT_PASTE_BAD, true);
    }
}

// Digits, and dots for an address, as buttons for a controller, and from the keyboard. Nothing that was typed is left out
// silently: that would make another address of it. What does not belong there stays to be seen, and Save refuses it.
static void number_pad(bool dots, float scale) {
    size_t n = strlen(g_typed);
    auto add = [&](char c) {
        if (n < sizeof g_typed - 1) g_typed[n++] = c, g_typed[n] = 0;
        else g_typed[n - 1] = '?';
        g_typed_bad = false;
    };
    const ImGuiIO &io = ImGui::GetIO();
    if (!io.KeyCtrl || io.KeyAlt)   // AltGr is both
        for (ImWchar c : io.InputQueueCharacters)
            if (c >= ' ' && c != 127) add(c < 127 ? (char)c : '?');
    if (n && ImGui::IsKeyPressed(ImGuiKey_Backspace)) g_typed[--n] = 0;

    ImGui::SetWindowFontScale(1.6f);
    ImGui::TextUnformatted(n ? g_typed : "_");
    ImGui::SetWindowFontScale(1.0f);
    const ImVec2 key(120 * scale, 0);
    static const char keys[] = "123456789.0";
    for (int i = 0; keys[i]; i++) {
        const char label[2] = {keys[i], 0};
        if (i % 3) ImGui::SameLine();
        ImGui::BeginDisabled(keys[i] == '.' && !dots);
        if (ImGui::Button(label, key)) add(label[0]);
        ImGui::EndDisabled();
    }
    ImGui::SameLine();
    if (ImGui::Button(menu_text(UI_MENU_NET_EOS_DELETE), key) && n) g_typed[--n] = 0;
}

static bool save_address(void) {
    uint32_t addr;
    if (direct_bridge_parse_address(g_typed, &addr) == SPRD_ADDR_BAD) return false;
    g_unsaved = !direct_bridge_set_address(addr);
    g_addr_until = 0;
    return true;
}

static bool save_port(void) {
    unsigned port = 0;
    const size_t digits = strspn(g_typed, "0123456789");
    if (digits > 5 || g_typed[digits]) return false;
    for (size_t i = 0; i < digits; i++) port = port * 10 + (unsigned)(g_typed[i] - '0');
    if (!sprd_port_ok(port)) return false;
    char value[8];
    snprintf(value, sizeof value, "%u", port);
    cfg_set(kPortKey, value);
    opt_save_soon();
    return true;
}

// The popups of the rows above; outside opt_begin / opt_end like framework_confirm. True while one is open.
static bool direct_popup(float scale) {
    if (g_popup_ask) {
        g_popup = g_popup_ask;
        g_popup_ask = POPUP_NONE;
        g_typed[0] = 0;
        g_typed_bad = false;
        ImGui::OpenPopup(kPopupId);
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal(kPopupId, nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) return false;

    const bool confirm = g_popup == POPUP_CONFIRM, address = g_popup == POPUP_ADDRESS;
    bool close = ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false);
    ImGui::PushTextWrapPos((confirm ? 620.0f : 400.0f) * scale);
    ImGui::TextUnformatted(menu_text(confirm   ? UI_MENU_NET_DIRECT_CONFIRM_ASK
                                     : address ? UI_MENU_NET_DIRECT_ADDR_ENTER : UI_MENU_NET_DIRECT_PORT_ENTER));
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    if (confirm) {
        if (ImGui::Button(menu_text(UI_MENU_RESET_NO))) close = true;
        if (ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
        ImGui::SameLine();
        if (ImGui::Button(menu_text(UI_MENU_NET_DIRECT_CONFIRM_OFF)) && !close) {
            cfg_set(kConfirmKey, "0");
            opt_save_soon();
            close = true;
        }
    } else {
        number_pad(address, scale);
        ImGui::PushTextWrapPos(400.0f * scale);
        if (g_typed_bad)
            ImGui::TextColored(opt_warn(), "%s", menu_text(address ? UI_MENU_NET_DIRECT_ADDR_BAD : UI_MENU_NET_DIRECT_PORT_BAD));
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        // Enter saves what was typed: the cursor starts here
        if (ImGui::Button(menu_text(UI_MENU_NET_DIRECT_SAVE)) && !close) {
            g_typed_bad = !(address ? save_address() : save_port());
            close = !g_typed_bad;
        }
        if (ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
        bool paste = ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_V);
        if (address) {
            ImGui::SameLine();
            if (ImGui::Button(menu_text(UI_MENU_NET_DIRECT_ADDR_PASTE))) paste = true;
            uint32_t addr;
            direct_bridge_address(&addr);
            if (addr) {
                ImGui::SameLine();
                if (ImGui::Button(menu_text(UI_MENU_NET_DIRECT_ADDR_FORGET)) && !close) {
                    g_unsaved = !direct_bridge_set_address(0);
                    close = true;
                }
            }
            if (paste) {
                char clip[64] = "";
                g_typed_bad = !plat_clipboard_get(clip, sizeof clip) || direct_bridge_parse_address(clip, &addr) == SPRD_ADDR_BAD;
                if (!g_typed_bad) lan_text(addr, g_typed);
            }
        }
        ImGui::SameLine();
        if (ImGui::Button(menu_text(UI_MENU_RESET_NO))) close = true;
    }
    if (close) {
        ImGui::CloseCurrentPopup();
        opt_focus_key(confirm ? kConfirmKey : address ? kAddressId : kPortKey);
        g_typed[0] = 0;
        g_popup = POPUP_NONE;
    }
    ImGui::EndPopup();
    return true;
}

static bool among(uint64_t player, const uint64_t *place) {
    for (int i = 0; i < DIRECT_PLACES; i++)
        if (place[i] == player) return true;
    return false;
}

static bool room_question(void) {
    return steam_bridge_asking() || eos_bridge_asking() || direct_bridge_asking() != DIRECT_ASK_NONE;
}

static void tell_knock(uint32_t number) {
    char text[256], code[8];
    snprintf(text, sizeof text, menu_text(UI_MENU_NET_DIRECT_KNOCK_TOAST), six_digits(number, code));
    menu_toast_for(text, 20000);
}

// Who knocks and was not told yet: a message, unless the whole question was on the screen long enough to be answered.
static void tell_knocks(const DirectView &v, uint64_t now) {
    // The overlay itself opens the menu to take the controller. Only check for an already open menu when starting.
    const bool popup = v.state == DIRECT_HOSTING && v.knocks && cfg_bool("TOTK_DIRECT_POPUP") &&
                       !raiders_net_in_raid() && !room_question() && (g_question.knock.player || !menu_is_open());
    for (auto &q : g_knocks) {
        bool waits = false;
        for (int i = 0; i < v.knocks; i++) waits |= v.knock[i].player == q.player;
        if (!waits) q = {};
    }
    for (int i = 0; i < v.knocks; i++) {
        const DirectKnock &k = v.knock[i];
        KnockNote *q = knock_note(k.player);
        if (popup && !q->seen && !q->dismissed) {
            if (!g_question.knock.player) {
                g_question.room = v.room;
                g_question.knock = k;
            }
            continue;
        }
        const bool may_see = now - g_tab_seen < 500000000ull && now - k.since_ns < 1200000000ull;   // the tab is open: wait a moment
        if (q->seen || q->told || may_see) continue;
        q->told = true;
        tell_knock(k.code);
    }
}

// What changed since the last look, as messages. The most urgent comes last, because a new one replaces the old one.
static void direct_tick(uint64_t now) {
    static DirectView old;
    static uint64_t old_said;
    DirectView v;
    char text[256], code[8], invite[DIRECT_INVITE_CAP];
    direct_bridge_tick();
    direct_bridge_view(&v);
    if (v.room != old.room) {   // another room: nobody in it yet
        old = DirectView{};
        g_question = {};
        for (auto &q : g_knocks) q = {};
        g_invite_result = 0;
    }

    if (v.state == DIRECT_CONNECTING) toast(UI_MENU_NET_DIRECT_CONNECTING, 1000);
    if (v.state == DIRECT_WAITING) {   // again and again, so that it goes with the waiting
        snprintf(text, sizeof text, menu_text(UI_MENU_NET_DIRECT_WAITING), six_digits(v.code, code));
        menu_toast_for(text, 1000);
    }
    if (v.ended && !old.ended) {   // "the host closed the room" and the like: a sentence of its own
        snprintf(text, sizeof text, "%s.", v.ended);
        if (text[0] >= 'a' && text[0] <= 'z') text[0] = (char)(text[0] - 32);
        menu_toast_for(text, 9000);
    }
    if (v.state == DIRECT_HOSTING) {
        if (old.state != DIRECT_HOSTING) {
            uint32_t addr;
            if (direct_bridge_address(&addr) == SPRD_ADDR_PUBLIC) ask_invite(v.room, SPRD_KIND_INTERNET);
            else toast(UI_MENU_NET_DIRECT_OPENED, 12000);
        }
        for (int i = 1; i < DIRECT_PLACES; i++)
            if (old.place[i] && !among(old.place[i], v.place)) toast(UI_MENU_NET_DIRECT_LEFT, 5000);
        for (int i = 1; i < DIRECT_PLACES; i++)
            if (v.place[i] && !among(v.place[i], old.place)) toast(UI_MENU_NET_DIRECT_CAME, 5000);
        if (v.old_invites != old.old_invites && now >= old_said) {   // the helper reports a friend's every try
            old_said = now + 30000000000ull;
            toast(UI_MENU_NET_DIRECT_OLD, 9000);
        }
        if (v.invites_full != old.invites_full) toast(UI_MENU_NET_DIRECT_INVITES_FULL, 9000);
        if (v.invites_refused != old.invites_refused) toast(UI_MENU_NET_DIRECT_INVITE_REFUSED, 9000);
    }
    int uses;
    if (const int kind = direct_bridge_take_invite(invite, &uses)) {
        const bool ok = plat_clipboard_set_private(invite) != 0;
        if (ok) g_own_invite = fingerprint(invite), g_copied_invite = true;
        sprd_wipe(invite, sizeof invite);
        g_invite_kind = kind;
        g_invite_result = ok ? 1 : -1;
        g_invite_until = now + 2000000000ull;
        toast(!ok ? UI_MENU_NET_DIRECT_NOT_COPIED :
              uses > 1 ? UI_MENU_NET_DIRECT_SQUAD_COPIED : UI_MENU_NET_DIRECT_COPIED, 9000);
    }
    tell_knocks(v, now);
    old = v;
}

// Who comes and goes in a room over Steam or Epic, and what is to be done next: the game's own list says nothing of it.
static void room_tick(void) {
    static int old;
    int hosting = 0;
    char text[320];
    int n = steam_bridge_players(&hosting, nullptr);
    if (!n) n = eos_bridge_players(&hosting, nullptr);
    if (n == old) return;
    if (!n) {
        if (bridge_was_removed()) toast(UI_MENU_NET_ROOM_REMOVED, 15000);
        else if (lan_play_on()) toast(UI_MENU_NET_ROOM_LOST, 15000);   // else this player left
    } else if (old) {   // the first look: the message of a room opened or joined stands (ov_lan.c)
        const UiTextId id = n < old ? UI_MENU_NET_WENT : hosting && !raiders_net_in_raid() ? UI_MENU_NET_CAME_HOST : UI_MENU_NET_CAME;
        snprintf(text, sizeof text, menu_text(id), n);
        menu_toast_for(text, id == UI_MENU_NET_CAME_HOST ? 15000 : 5000);
    }
    old = n;
}

// The room in the menu's tab as long as there is one, and for its host a button to remove each other player.
static void rows_room(int (*players)(int *, uint64_t *), int (*remove)(uint64_t)) {
    int hosting = 0;
    uint64_t others[DIRECT_PLACES];
    const int n = players(&hosting, others);
    if (!n) return;
    char text[256];
    snprintf(text, sizeof text, menu_text(hosting ? UI_MENU_NET_DIRECT_OPEN : UI_MENU_NET_DIRECT_JOINED), n);
    ImGui::TextWrapped("%s", text);
    if (hosting) rows_remove(others, UI_MENU_NET_ROOM_REMOVE_DESC, [&](uint64_t player) { remove(player); });
}

bool net_knocking(void) {
    DirectView v;
    direct_bridge_view(&v);
    return v.knocks > 0;
}

// Keep the popup outside opt_begin / opt_end so its ID belongs to the menu window.
static bool framework_confirm(float scale) {
    if (g_ask_fw >= 0 && g_ask_fw < FW_UI_COUNT) {
        g_popup_fw = g_ask_fw;
        g_ask_fw = -1;
        ImGui::OpenPopup(kConfirmId);
    }

    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));

    if (!ImGui::BeginPopupModal(kConfirmId, nullptr,
                                ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize))
        return false;

    const int fw = (g_popup_fw >= 0 && g_popup_fw < FW_UI_COUNT) ? g_popup_fw : NET_FW_STEAM;
    const FrameworkUi &ui = kFrameworks[fw];
    const bool can_download = net_install_can_download(fw) != 0;

    ImGui::PushTextWrapPos(620.0f * scale);
    ImGui::TextUnformatted(menu_text(can_download ? ui.ask : ui.manual_ask));
    ImGui::PopTextWrapPos();
    ImGui::Spacing();

    bool close = ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                 ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false);

    if (ImGui::Button(menu_text(UI_MENU_RESET_NO)))
        close = true;
    if (ImGui::IsWindowAppearing())
        ImGui::SetItemDefaultFocus();

    ImGui::SameLine();
    if (ImGui::Button(menu_text(UI_MENU_NET_LICENCE)) && !close)
        net_install_open_licence(fw);

    ImGui::SameLine();
    UiTextId action = can_download ? UI_MENU_NET_ACCEPT : UI_MENU_NET_OPEN;

    if (ImGui::Button(menu_text(action)) && !close) {
        if (can_download) {
            int state = net_install_state(fw, nullptr);
            // Recheck at the point of consent in case files appeared while the modal was open.
            if (state != NET_FW_HERE && state != NET_FW_LOADING && net_install_can_download(fw))
                g_start_failed[fw] = !net_install_start(fw);
        } else {
            open_fw_folder(fw);
        }
        close = true;
    }

    if (close) {
        ImGui::CloseCurrentPopup();
        opt_focus_key(ui.install_id);
        g_popup_fw = -1;
    }
    ImGui::EndPopup();

    // Consume B / Escape on the frame that closed the popup too.
    return true;
}

bool net_tab(float scale, bool pad_held) {
    int steam_pct = 0, eos_pct = 0;
    DirectView direct;
    direct_bridge_view(&direct);
    int steam_state = net_install_state(NET_FW_STEAM, &steam_pct);
    int eos_state = net_install_state(NET_FW_EOS, &eos_pct);

    const char *steam_override = net_bridge_override();
    const char *eos_override = net_eos_bridge_override();
    const char *direct_override = net_direct_bridge_override();

    bool steam_ready = steam_override ? net_install_override_ok(steam_override) != 0 : steam_state == NET_FW_HERE;
    bool eos_ready = eos_override ? net_install_override_ok(eos_override) != 0 : eos_state == NET_FW_HERE;
    bool direct_ready = direct_override ? net_install_override_ok(direct_override) != 0
                                        : net_install_state(NET_FW_DIRECT, nullptr) == NET_FW_HERE;

    opt_begin("##network", scale);

    rows_knocks(direct, pad_held);
    const bool room = direct.state == DIRECT_HOSTING || direct.state == DIRECT_JOINED;
    if (room) rows_direct(direct, direct_ready, direct_override);
    row_transport(steam_ready, eos_ready, direct_ready);
    rows_lan();
    rows_steam(steam_state, steam_pct, steam_ready, steam_override);
    rows_eos(eos_state, eos_pct, eos_ready, eos_override);
    if (!room) rows_direct(direct, direct_ready, direct_override);

    opt_end();

    g_tab_seen = plat_now_ns();
    g_tab_frame = ImGui::GetFrameCount();
    const bool framework = framework_confirm(scale);
    return direct_popup(scale) || framework;
}

void net_code_tick(void) {
    static uint64_t next;
    static char shown[EOS_CODE_CAP];
    uint64_t now = plat_now_ns();
    if (now < next) return;
    next = now + 200000000ull;
    direct_tick(now);
    room_tick();
    char raw[EOS_CODE_CAP] = "", nice[CODE_SHOWN], text[256];
    if (!eos_bridge_active_code(raw, sizeof raw)) {
        shown[0] = 0;
        return;
    }
    if (!strcmp(raw, shown)) return;
    memcpy(shown, raw, sizeof shown);
    format_code(raw, nice);
    snprintf(text, sizeof text, menu_text(copy_code(nice) ? UI_MENU_NET_EOS_CODE_COPIED : UI_MENU_NET_EOS_CODE), nice);
    menu_toast_for(text, 20000);
}

// The characters of a room code (steam_bridge_proto.h sprb_code_char_ok), as buttons for a controller.
static const char kCodeKeys[] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";

// Manual paste accepts several forms. For automatic paste require the exact form copied by a host and hide its prefix.
static void read_code(char typed[EOS_CODE_CAP]) {
    char clip[64] = "";
    if (plat_clipboard_get(clip, sizeof clip) && strlen(clip) == CODE_SHOWN - 1 &&
        (!g_copied_code || fingerprint(clip) != g_own_code)) {
        bool valid = true;
        for (int i = 0; i < CODE_SHOWN - 1; i++)
            valid &= i == 4 || i == 9 ? clip[i] == '-' : strchr(kCodeKeys, clip[i]) != nullptr;
        if (valid) {
            memcpy(typed, clip, 4);
            memcpy(typed + 4, clip + 5, 4);
            memcpy(typed + 8, clip + 10, 4);
            typed[12] = 0;
        }
    }
    sprd_wipe(clip, sizeof clip);
}

static struct {
    bool joining, bad, was, was_full, masked;
    char typed[EOS_CODE_CAP];
} g_epic;

static void forget_epic(void) { sprd_wipe(&g_epic, sizeof g_epic); }

#ifdef NET_PAGE_TEST
void test_epic_slots(const char *slots);
bool test_epic_empty(void) {
    for (char c : g_epic.typed) if (c) return false;
    return !g_epic.masked && !g_epic.joining;
}
#endif

static bool eos_ask_draw(float scale) {
    bool &joining = g_epic.joining, &bad = g_epic.bad, &was = g_epic.was, &was_full = g_epic.was_full, &masked = g_epic.masked;
    auto &typed = g_epic.typed;
    int answer = EOS_ASK_NONE;
    const float w = 640.0f * scale;
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::Begin("##net_ask", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                           ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove);
    const float full = ImGui::GetContentRegionAvail().x;
    const bool first = !was || ImGui::IsWindowAppearing();
    was = true;
    if (first) ImGui::SetNavCursorVisible(true);
    ImGui::TextColored(opt_accent(), "%s", menu_text(UI_MENU_NET_EOS));
    ImGui::Spacing();
    bool back = ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false);
    if (!joining) {
        ImGui::TextWrapped("%s", menu_text(UI_MENU_NET_EOS_QUESTION));
        ImGui::Spacing();
        if (ImGui::Button(menu_text(UI_MENU_NET_EOS_HOST), ImVec2(full, 0))) answer = EOS_ASK_HOST;
        if (first) ImGui::SetItemDefaultFocus(), ImGui::SetKeyboardFocusHere(-1);
        if (ImGui::Button(menu_text(UI_MENU_NET_EOS_JOIN), ImVec2(full, 0))) joining = true, was = false;
        if (ImGui::Button(menu_text(UI_MENU_RESET_NO), ImVec2(full, 0)) || back) answer = EOS_ASK_BACK;
    } else {
        if (first) {
            read_code(typed);
            masked = typed[0] != 0;
            was_full = bad = false;
        }
        size_t n = strlen(typed);
        auto add = [&](char c) {
            if (!strchr(kCodeKeys, c)) return;
            if (masked) sprd_wipe(typed, sizeof typed), n = 0, masked = false;
            if (n < sizeof typed - 1) typed[n++] = c, typed[n] = 0, bad = false;
        };
        auto paste = [&] {
            char clip[64] = "";
            if (masked) sprd_wipe(typed, sizeof typed), masked = false;
            bad = !(plat_clipboard_get(clip, sizeof clip) && eos_bridge_parse_code(clip, typed));
            n = strlen(typed);
            sprd_wipe(clip, sizeof clip);
        };
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_V)) paste();
        else
            for (ImWchar c : ImGui::GetIO().InputQueueCharacters)
                if (c > ' ' && c < 127) add((char)(c >= 'a' && c <= 'z' ? c - 32 : c));
        if (n && ImGui::IsKeyPressed(ImGuiKey_Backspace)) typed[--n] = 0, masked = false;

        ImGui::TextWrapped("%s", menu_text(UI_MENU_NET_EOS_ENTER));
        ImGui::Spacing();
        char slots[2 * CODE_SHOWN + 1] = "";
        for (size_t i = 0, o = 0; i < sizeof typed - 1; i++) {
            if (i && i % 4 == 0) slots[o++] = '-', slots[o++] = ' ';
            slots[o++] = i >= n ? '_' : masked && i < 8 ? '*' : typed[i];
            slots[o++] = ' ';
            slots[o] = 0;
        }
        ImGui::SetWindowFontScale(1.6f);
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - ImGui::CalcTextSize(slots).x) * 0.5f);
#ifdef NET_PAGE_TEST
        test_epic_slots(slots);
#endif
        ImGui::TextUnformatted(slots);
        sprd_wipe(slots, sizeof slots);
        ImGui::SetWindowFontScale(1.0f);
        if (bad) ImGui::TextColored(opt_warn(), "%s", menu_text(UI_MENU_NET_EOS_INVALID));
        ImGui::Spacing();
        const float gap = ImGui::GetStyle().ItemSpacing.x, key = (full - gap * 7) / 8, half = (full - gap) / 2;
        for (int i = 0; kCodeKeys[i]; i++) {
            const char label[2] = {kCodeKeys[i], 0};
            if (i % 8) ImGui::SameLine();
            if (ImGui::Button(label, ImVec2(key, 0))) add(label[0]);
        }
        ImGui::Spacing();
        if (ImGui::Button(menu_text(UI_MENU_NET_EOS_PASTE), ImVec2(half, 0))) paste();
        if (first && n < sizeof typed - 1) ImGui::SetKeyboardFocusHere(-1);
        ImGui::SameLine();
        if (ImGui::Button(menu_text(UI_MENU_NET_EOS_DELETE), ImVec2(half, 0)) && n) typed[--n] = 0, masked = false;
        const bool full_code = n == sizeof typed - 1;
        if (full_code && !was_full) ImGui::SetKeyboardFocusHere();   // Enter or A joins once the code is complete
        was_full = full_code;
        ImGui::BeginDisabled(!full_code);
        if (ImGui::Button(menu_text(UI_MENU_NET_EOS_GO), ImVec2(half, 0)) && eos_bridge_set_join_code(typed)) answer = EOS_ASK_JOIN;
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button(menu_text(UI_MENU_RESET_NO), ImVec2(half, 0)) || back) {
            forget_epic();
        }
    }
    ImGui::End();
    if (answer == EOS_ASK_NONE) return true;
    forget_epic();
    eos_bridge_answer(answer);
    return false;
}

static bool steam_ask_draw(float scale) {
    int answer = STEAM_ASK_NONE;
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(640 * scale, 0), ImGuiCond_Always);
    ImGui::Begin("##net_steam_ask", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                               ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove);
    const ImVec2 full(ImGui::GetContentRegionAvail().x, 0);
    ImGui::TextColored(opt_accent(), "%s", menu_text(UI_MENU_NET_STEAM));
    ImGui::Spacing();
    ImGui::TextWrapped("%s", menu_text(UI_MENU_NET_STEAM_QUESTION));
    ImGui::Spacing();
    if (ImGui::Button(menu_text(UI_MENU_NET_FRIENDS), full)) answer = STEAM_ASK_HOST;
    if (ImGui::IsWindowAppearing()) opt_take_cursor();
    if (ImGui::Button(menu_text(UI_MENU_NET_JOIN), full)) answer = STEAM_ASK_JOIN;
    if (ImGui::Button(menu_text(UI_MENU_RESET_NO), full) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) answer = STEAM_ASK_BACK;
    ImGui::End();
    if (answer == STEAM_ASK_NONE) return true;
    steam_bridge_answer(answer);
    return false;
}

// The question before a direct connection: once the warning, then host or join, then the invitation.
static bool direct_ask_draw(float scale) {
    enum { WARNING, ROOM, JOIN };
    static int page, last_frame;
    static bool bad, was, had;
    const int question = direct_bridge_asking();
    if (question == DIRECT_ASK_NONE) return false;
    auto go = [&](int to) { page = to, bad = was = false; sprd_wipe(g_offered, sizeof g_offered); };
    if (ImGui::GetFrameCount() != last_frame + 1)   // a new question
        go(!direct_bridge_warned() ? WARNING : question == DIRECT_ASK_ROOM ? ROOM : JOIN);
    last_frame = ImGui::GetFrameCount();

    int answer = 0;
    const float w = 640.0f * scale;
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::Begin("##net_direct_ask", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                                  ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove);
    const ImVec2 full(ImGui::GetContentRegionAvail().x, 0);
    const bool first = !was || ImGui::IsWindowAppearing();
    was = true;
    if (first) ImGui::SetNavCursorVisible(true);
    auto focus = [] { ImGui::SetItemDefaultFocus(), ImGui::SetKeyboardFocusHere(-1); };
    ImGui::TextColored(opt_accent(), "%s", menu_text(UI_MENU_NET_DIRECT));
    ImGui::Spacing();
    const bool back = ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false);
    if (page == WARNING) {
        ImGui::TextWrapped("%s", menu_text(UI_MENU_NET_DIRECT_WARNING));
        ImGui::Spacing();
        if (ImGui::Button(menu_text(UI_MENU_RESET_NO), full) || back) answer = DIRECT_ANSWER_BACK;
        if (first) focus();
        if (ImGui::Button(menu_text(UI_MENU_NET_DIRECT_CONTINUE), full) && !answer) {
            direct_bridge_accept_warning();
            if (question == DIRECT_ASK_HOST) answer = DIRECT_ANSWER_HOST;
            else go(question == DIRECT_ASK_ROOM ? ROOM : JOIN);
        }
    } else if (page == ROOM) {
        ImGui::TextWrapped("%s", menu_text(UI_MENU_NET_DIRECT_QUESTION));
        ImGui::Spacing();
        if (ImGui::Button(menu_text(UI_MENU_NET_EOS_HOST), full)) answer = DIRECT_ANSWER_HOST;
        if (first) focus();
        if (ImGui::Button(menu_text(UI_MENU_NET_DIRECT_JOIN_INVITE), full)) go(JOIN);
        if (ImGui::Button(menu_text(UI_MENU_RESET_NO), full) || back) answer = DIRECT_ANSWER_BACK;
    } else {
        // An invitation chosen in Network stays there until direct_plan takes it for an attempt.
        if (first && !direct_bridge_have_invite()) read_invite(g_offered);
        bool paste = ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_V);
        const bool have = g_offered[0] || direct_bridge_have_invite();
        if (bad) ImGui::TextColored(opt_warn(), "%s", menu_text(UI_MENU_NET_DIRECT_PASTE_BAD));
        else ImGui::TextWrapped("%s", menu_text(!have ? UI_MENU_NET_DIRECT_PASTE_NONE :
                                  g_offered[0] || g_pasted_here ? UI_MENU_NET_DIRECT_PASTE_COPIED : UI_MENU_NET_DIRECT_PASTE_HAVE));
        ImGui::Spacing();
        if (ImGui::Button(menu_text(UI_MENU_NET_DIRECT_PASTE), full)) paste = true;
        if (first && !have) focus();
        ImGui::BeginDisabled(!have);
        if (ImGui::Button(menu_text(UI_MENU_NET_EOS_GO), full) && !back && !paste &&
            (!g_offered[0] || direct_bridge_set_invite(g_offered))) answer = DIRECT_ANSWER_JOIN;
        if (have && (first || !had)) focus();   // Enter or A joins once the invitation is there
        ImGui::EndDisabled();
        had = have;
        if (ImGui::Button(menu_text(UI_MENU_RESET_NO), full) || back) {
            if (question == DIRECT_ASK_ROOM) go(ROOM);
            else answer = DIRECT_ANSWER_BACK;
        }
        if (paste) {
            sprd_wipe(g_offered, sizeof g_offered);
            bad = !paste_invite(true);
        }
    }
    ImGui::End();
    if (!answer) return true;
    sprd_wipe(g_offered, sizeof g_offered);
    direct_bridge_answer(answer);
    return false;
}

// Keep the room and the player together until the answer. The first row can change between any two frames.
static bool still_waiting(void) {
    if (!g_question.knock.player || !cfg_bool("TOTK_DIRECT_POPUP") || raiders_net_in_raid()) return false;
    DirectView v;
    direct_bridge_view(&v);
    if (v.state != DIRECT_HOSTING || v.room != g_question.room) return false;
    for (int i = 0; i < v.knocks; i++) {
        const DirectKnock &k = v.knock[i];
        if (k.player == g_question.knock.player && k.since_ns == g_question.knock.since_ns &&
            k.code == g_question.knock.code) return true;
    }
    return false;
}

static void decide_later(void) {
    for (auto &q : g_knocks)
        if (q.player == g_question.knock.player) q.dismissed = q.told = true;
    tell_knock(g_question.knock.code);
    g_question = {};
}

static void arm_knock(uint64_t now, bool pad_held) {
    if (!g_question.dismiss_at) g_question.dismiss_at = now + 700000000ull;
    arm_guard(g_question.guard, now, pad_held);
}

static bool knock_draw(float scale, bool pad_held) {
    if (!still_waiting()) {
        g_question = {};
        return false;
    }
    const bool was_live = g_question.guard.live;
    arm_knock(plat_now_ns(), pad_held);
    const bool live = g_question.guard.live && was_live;   // the arming frame only puts the cursor in the middle
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(640 * scale, 0), ImGuiCond_Always);
    ImGui::Begin("##net_knock", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                          ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove);
    char text[256], code[8];
    snprintf(text, sizeof text, menu_text(UI_MENU_NET_DIRECT_KNOCK_CODE), six_digits(g_question.knock.code, code));
    ImGui::TextColored(opt_accent(), "%s", menu_text(UI_MENU_NET_DIRECT_KNOCK));
    ImGui::Spacing();
    ImGui::TextWrapped("%s", text);
    ImGui::Spacing();
    const ImVec2 size((ImGui::GetContentRegionAvail().x - 2 * ImGui::GetStyle().ItemSpacing.x) / 3, 0);
    // Separate IDs keep a press started during the guard from finishing on a live button.
    ImGui::PushID(g_question.guard.live ? 2 : g_question.guard.mouse ? 1 : 0);
    auto button = [&](UiTextId id) {
        const bool pressed = ImGui::Button(menu_text(id), size);
        if (live) return pressed;
        if (!g_question.guard.mouse) return false;
        // Mouse only: a pad activation must not count, even on the frame of a mouse release.
        if (ImGui::IsItemClicked()) g_question.guard.click = ImGui::GetItemID();
        return g_question.guard.click == ImGui::GetItemID() && ImGui::IsMouseReleased(0) && ImGui::IsItemHovered();
    };
    const bool yes = button(UI_MENU_NET_DIRECT_LET_IN);
    ImGui::SameLine();
    const bool later = button(UI_MENU_NET_DIRECT_LATER);
    if (!live || ImGui::IsWindowAppearing()) opt_take_cursor();
    ImGui::SameLine();
    const bool no = button(UI_MENU_NET_DIRECT_REFUSE);
    ImGui::PopID();
    if (!ImGui::IsMouseDown(0)) g_question.guard.click = 0;
    const bool back = live && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                               ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false));
    ImGui::End();
    if (!(back || later || yes || no)) return true;
    if (back || later) decide_later();
    else if (direct_bridge_let_in(g_question.room, g_question.knock.player, yes)) g_question = {};
    return g_question.knock.player != 0;
}

bool net_asking(void) {
    // A timeout or a cancelled find ends the question even when there is no next ImGui frame.
    if ((g_epic.was || g_epic.joining) && !eos_bridge_asking()) forget_epic();
    if (g_offered[0] && direct_bridge_asking() == DIRECT_ASK_NONE) sprd_wipe(g_offered, sizeof g_offered);
    const bool room = room_question();
    if (room || !still_waiting()) g_question = {};
    return room || g_question.knock.player;
}

bool net_ask_back(void) {
    if (g_question.knock.player) {
        if (!g_question.dismiss_at || plat_now_ns() < g_question.dismiss_at) return true;
        if (still_waiting()) decide_later();
        else g_question = {};
    } else {
        sprd_wipe(g_offered, sizeof g_offered);
        forget_epic();
        steam_bridge_answer(STEAM_ASK_BACK);
        eos_bridge_answer(EOS_ASK_BACK);
        direct_bridge_answer(DIRECT_ANSWER_BACK);
    }
    return false;
}

bool net_ask_draw(float scale, bool pad_held) {
    if (g_question.knock.player) return knock_draw(scale, pad_held);
    if (steam_bridge_asking()) return steam_ask_draw(scale);
    return eos_bridge_asking() ? eos_ask_draw(scale) : direct_ask_draw(scale);
}
