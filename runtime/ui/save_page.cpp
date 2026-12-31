// Save Manager sub-view inside the Game tab of the in-game F1 menu (runtime/ui/save_page.h).
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "imgui.h"
#include "imgui_internal.h"

#include "ui/menu.h"
#include "ui/option_rows.h"
#include "ui/save_page.h"

extern "C" {
#include "platform/platform.h"
#include "save_mgr.h"
#include "ui_text.h"
}

enum SelKind { SEL_SLOT = 0, SEL_MANUAL_BACKUP = 1, SEL_AUTO_BACKUP = 2 };
enum PickAction {
    PICK_NONE = 0,
    PICK_IMPORT_NEW_SLOT,
    PICK_IMPORT_REPLACE_ACTIVE,
    PICK_EXPORT_SLOT,
    PICK_EXPORT_MANUAL_BACKUP,
    PICK_EXPORT_AUTO_BACKUP,
};
enum ConfirmAction {
    CONF_NONE = 0,
    CONF_DELETE_SLOT,
    CONF_DELETE_BACKUP,
    CONF_RESTORE_MANUAL,
    CONF_RESTORE_AUTO,
    CONF_IMPORT_REPLACE,
};

static bool g_open;
static bool g_focus_first;
static bool g_dirty = true;
static bool g_editing_prev;
static bool g_editing_now;
static bool g_popup_open;

static SaveSlot g_slots[SAVE_MGR_MAX_SLOTS];
static int g_slot_count;
static char g_active_id[SAVE_MGR_ID_CAP];

static SaveBackup g_manual[SAVE_MGR_MAX_BACKUPS];
static int g_manual_count;
static SaveBackup g_auto[SAVE_MGR_MAX_BACKUPS];
static int g_auto_count;
static SavePending g_pending;

static SelKind g_sel_kind = SEL_SLOT;
static char g_sel_id[SAVE_MGR_ID_CAP];
static char g_rename_buf[SAVE_MGR_NAME_CAP];
static char g_backup_label_buf[SAVE_MGR_NAME_CAP];

static char g_status[320];
static bool g_status_err;

static ConfirmAction g_confirm = CONF_NONE;
static bool g_open_confirm;
static char g_confirm_id[SAVE_MGR_ID_CAP];
static char g_confirm_name[SAVE_MGR_NAME_CAP];
static char g_confirm_path[PLAT_PATH_MAX];

// Background folder picker state (never blocks the Vulkan present thread).
static PlatMutex g_pick_lock = PLAT_MUTEX_INIT;
static int g_pick_state;   // 0 idle, 1 running, 2 picked, 3 cancelled
static PickAction g_pick_action = PICK_NONE;
static char g_pick_target[SAVE_MGR_ID_CAP];
static char g_pick_title[128];
static char g_pick_result[PLAT_PATH_MAX];

static void set_status(const char *msg, bool err) {
    snprintf(g_status, sizeof g_status, "%s", msg ? msg : "");
    g_status_err = err;
}

static void refresh_data(void) {
    g_slot_count = save_mgr_list_slots(g_slots, SAVE_MGR_MAX_SLOTS, g_active_id, sizeof g_active_id);
    g_manual_count = save_mgr_list_backups(1, g_manual, SAVE_MGR_MAX_BACKUPS);
    g_auto_count = save_mgr_list_backups(0, g_auto, SAVE_MGR_MAX_BACKUPS);
    save_mgr_pending(&g_pending);
    g_dirty = false;

    // Validate current selection; fall back to the active slot.
    bool found = false;
    if (g_sel_kind == SEL_SLOT) {
        for (int i = 0; i < g_slot_count; i++)
            if (!strcmp(g_slots[i].id, g_sel_id)) { found = true; break; }
    } else if (g_sel_kind == SEL_MANUAL_BACKUP) {
        for (int i = 0; i < g_manual_count; i++)
            if (!strcmp(g_manual[i].id, g_sel_id)) { found = true; break; }
    } else if (g_sel_kind == SEL_AUTO_BACKUP) {
        for (int i = 0; i < g_auto_count; i++)
            if (!strcmp(g_auto[i].id, g_sel_id)) { found = true; break; }
    }
    if (!found && g_slot_count > 0) {
        g_sel_kind = SEL_SLOT;
        int pick = 0;
        for (int i = 0; i < g_slot_count; i++)
            if (g_slots[i].active) { pick = i; break; }
        snprintf(g_sel_id, sizeof g_sel_id, "%s", g_slots[pick].id);
        snprintf(g_rename_buf, sizeof g_rename_buf, "%s", g_slots[pick].name);
    }
}

static void select_item(SelKind kind, const char *id, const char *name_for_rename) {
    g_sel_kind = kind;
    snprintf(g_sel_id, sizeof g_sel_id, "%s", id ? id : "");
    if (kind == SEL_SLOT && name_for_rename)
        snprintf(g_rename_buf, sizeof g_rename_buf, "%s", name_for_rename);
}

static void format_size(uint64_t bytes, char *out, size_t cap) {
    if (bytes >= (1024ull * 1024ull)) snprintf(out, cap, "%.1f MB", bytes / (1024.0 * 1024.0));
    else if (bytes >= 1024ull) snprintf(out, cap, "%.1f KB", bytes / 1024.0);
    else snprintf(out, cap, "%llu B", (unsigned long long)bytes);
}

static void format_time(int64_t unix_s, char *out, size_t cap) {
    if (unix_s <= 0) { snprintf(out, cap, "--"); return; }
    struct tm t;
    if (!plat_localtime(unix_s, &t)) { snprintf(out, cap, "--"); return; }
    snprintf(out, cap, "%04d-%02d-%02d %02d:%02d",
             t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min);
}

static void pick_thread(void *arg) {
    (void)arg;
    char title[128], path[PLAT_PATH_MAX];
    plat_mutex_lock(&g_pick_lock);
    snprintf(title, sizeof title, "%s", g_pick_title);
    plat_mutex_unlock(&g_pick_lock);

    int ok = plat_pick_folder(title, path, sizeof path);

    plat_mutex_lock(&g_pick_lock);
    if (ok) {
        snprintf(g_pick_result, sizeof g_pick_result, "%s", path);
        g_pick_state = 2;
    } else {
        g_pick_result[0] = 0;
        g_pick_state = 3;
    }
    plat_mutex_unlock(&g_pick_lock);
}

static void start_pick(PickAction action, const char *target_id, const char *title) {
    plat_mutex_lock(&g_pick_lock);
    if (g_pick_state == 1) {
        plat_mutex_unlock(&g_pick_lock);
        return;
    }
    g_pick_state = 1;
    g_pick_action = action;
    snprintf(g_pick_target, sizeof g_pick_target, "%s", target_id ? target_id : "");
    snprintf(g_pick_title, sizeof g_pick_title, "%s", title ? title : "Select folder");
    g_pick_result[0] = 0;
    bool spawned = plat_thread_spawn(pick_thread, nullptr, "save_pick", 0) != 0;
    if (!spawned) g_pick_state = 0;
    plat_mutex_unlock(&g_pick_lock);
    if (!spawned) set_status("Could not open folder picker.", true);
}

static void execute_folder_action(PickAction action, const char *target_id, const char *folder) {
    char err[SAVE_MGR_ERR_CAP] = "", out_id[SAVE_MGR_ID_CAP] = "", created[PLAT_PATH_MAX] = "";
    if (action == PICK_IMPORT_NEW_SLOT) {
        if (save_mgr_import_folder(folder, nullptr, 0, out_id, sizeof out_id, err, sizeof err)) {
            g_dirty = true;
            refresh_data();
            for (int i = 0; i < g_slot_count; i++)
                if (!strcmp(g_slots[i].id, out_id)) select_item(SEL_SLOT, g_slots[i].id, g_slots[i].name);
            set_status("Imported save as a new slot. Select it and click Switch to play it.", false);
        } else {
            set_status(err, true);
        }
    } else if (action == PICK_IMPORT_REPLACE_ACTIVE) {
        // Ask for confirmation before staging a replacement of the active slot.
        g_confirm = CONF_IMPORT_REPLACE;
        snprintf(g_confirm_path, sizeof g_confirm_path, "%s", folder);
        const char *leaf = plat_last_sep(folder);
        snprintf(g_confirm_name, sizeof g_confirm_name, "%s", leaf && leaf[1] ? leaf + 1 : folder);
        g_open_confirm = true;
    } else if (action == PICK_EXPORT_SLOT) {
        if (save_mgr_export_slot(target_id, folder, created, sizeof created, err, sizeof err)) {
            plat_open_folder(created);
            set_status("Exported save folder and opened it.", false);
        } else {
            set_status(err, true);
        }
    } else if (action == PICK_EXPORT_MANUAL_BACKUP || action == PICK_EXPORT_AUTO_BACKUP) {
        int manual = action == PICK_EXPORT_MANUAL_BACKUP ? 1 : 0;
        if (save_mgr_export_backup(manual, target_id, folder, created, sizeof created, err, sizeof err)) {
            plat_open_folder(created);
            set_status("Exported backup folder and opened it.", false);
        } else {
            set_status(err, true);
        }
    }
}

static void poll_picker(void) {
    PickAction action = PICK_NONE;
    char target[SAVE_MGR_ID_CAP] = "", folder[PLAT_PATH_MAX] = "";
    int st = 0;
    plat_mutex_lock(&g_pick_lock);
    st = g_pick_state;
    if (st == 2 || st == 3) {
        action = g_pick_action;
        snprintf(target, sizeof target, "%s", g_pick_target);
        snprintf(folder, sizeof folder, "%s", g_pick_result);
        g_pick_state = 0;
        g_pick_action = PICK_NONE;
    }
    plat_mutex_unlock(&g_pick_lock);
    if (st == 2 && folder[0]) execute_folder_action(action, target, folder);
}

static bool picker_busy(void) {
    plat_mutex_lock(&g_pick_lock);
    bool b = g_pick_state == 1;
    plat_mutex_unlock(&g_pick_lock);
    return b;
}

static void paste_and_run(PickAction action, const char *target_id) {
    char clip[PLAT_PATH_MAX];
    if (!plat_clipboard_get(clip, sizeof clip)) {
        set_status("Clipboard is empty. Copy a folder path first.", true);
        return;
    }
    // Strip surrounding whitespace and quotes copied from Explorer ("Copy as path").
    char *s = clip;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n' || *s == '"') s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == '"'))
        s[--n] = 0;
    if (!*s) {
        set_status("Clipboard has no folder path.", true);
        return;
    }
    execute_folder_action(action, target_id, s);
}

// Styled list row matching cheats_page.cpp / option_rows.cpp.
static bool draw_list_row(const char *id, const char *title, const char *sub, const char *badge, ImU32 badge_col,
                          bool selected, float scale, bool &take_first) {
    ImGui::PushID(id);
    ImVec2 p = ImGui::GetCursorScreenPos();
    float fs = ImGui::GetFontSize(), w = ImGui::GetContentRegionAvail().x, h = floorf(fs * 2.35f);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
    bool clicked = ImGui::InvisibleButton("##row", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    if (take_first) {
        opt_take_cursor();
        ImGui::SetScrollY(0);
        take_first = false;
    }
    bool hov = ImGui::IsItemHovered();
    bool foc = ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible;

    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImFont *font = ImGui::GetFont();
    float r = 6.0f * scale, pad = 12.0f * scale, small = fs * 0.76f;
    ImU32 accent = ImGui::ColorConvertFloat4ToU32(opt_accent());
    ImU32 border = hov || foc || selected ? accent : ImGui::GetColorU32(ImGuiCol_Border);
    ImU32 fill = hov || foc ? IM_COL32(49, 225, 207, 36) : selected ? IM_COL32(49, 225, 207, 20) : IM_COL32(0, 0, 0, 70);
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), fill, r);
    dl->AddRect(p, ImVec2(p.x + w, p.y + h), border, r, 0, hov || foc ? 2.5f * scale : 1.5f * scale);

    float right = p.x + w - pad;
    float text_right = right;
    if (badge && *badge) {
        float bw = ImGui::CalcTextSize(badge).x;
        float px = fs * 0.45f;
        float bx0 = right - bw - px * 2.0f;
        float by = p.y + fs * 0.24f;
        dl->AddRectFilled(ImVec2(bx0, by), ImVec2(right, by + fs * 0.96f), badge_col, fs * 0.45f);
        dl->AddText(ImVec2(bx0 + px, by), IM_COL32(255, 255, 255, 255), badge);
        text_right = bx0 - fs * 0.4f;
    }

    ImVec4 clip(p.x, p.y, text_right, p.y + h);
    dl->AddText(font, fs, ImVec2(p.x + pad, p.y + fs * 0.22f), ImGui::GetColorU32(ImGuiCol_Text), title, nullptr, 0, &clip);
    if (sub && *sub) {
        ImVec4 sub_clip(p.x, p.y, right, p.y + h);
        dl->AddText(font, small, ImVec2(p.x + pad, p.y + fs * 1.32f), ImGui::GetColorU32(ImGuiCol_TextDisabled),
                    sub, nullptr, 0, &sub_clip);
    }
    ImGui::PopID();
    return clicked;
}

void saves_set_open(bool open) {
    g_open = open;
    if (open) {
        g_dirty = true;
        g_focus_first = true;
        g_status[0] = 0;
    }
}

bool saves_open(void) { return g_open; }
void saves_focus_first(void) { g_focus_first = true; }
bool saves_modal(void) { return g_editing_prev || g_editing_now || g_popup_open || picker_busy(); }

void saves_summary(char *out, int cap) {
    if (!out || cap <= 0) return;
    if (g_dirty) refresh_data();
    const char *active_name = "Main";
    for (int i = 0; i < g_slot_count; i++)
        if (g_slots[i].active) { active_name = g_slots[i].name; break; }
    if (g_pending.kind == SAVE_PEND_SWITCH)
        snprintf(out, (size_t)cap, "%s -> %s (restart)", active_name, g_pending.label);
    else if (g_pending.kind == SAVE_PEND_RESTORE_MANUAL || g_pending.kind == SAVE_PEND_RESTORE_AUTO)
        snprintf(out, (size_t)cap, "%s (restore pending)", active_name);
    else if (g_pending.kind == SAVE_PEND_IMPORT)
        snprintf(out, (size_t)cap, "%s (import pending)", active_name);
    else
        snprintf(out, (size_t)cap, "%s", active_name);
}

bool saves_tab(float scale, float bottom_reserve) {
    g_editing_prev = g_editing_now;
    g_editing_now = false;
    poll_picker();
    if (g_dirty) refresh_data();

    bool take_first = g_focus_first;
    g_focus_first = false;
    if (take_first) ImGui::NavMoveRequestCancel();

    bool closed_here = false;
    bool busy = picker_busy();

    // ---- Top bar: Back button + active slot + pending restart banner
    if (ImGui::Button("<< Back to Game")) {
        saves_set_open(false);
        opt_focus_first();
        return true;
    }
    if (take_first) {
        opt_take_cursor();
        take_first = false;
    }
    ImGui::SameLine();
    if (ImGui::Button("Open saves folder")) {
        char prof[PLAT_PATH_MAX];
        if (!save_mgr_profile_dir(prof, sizeof prof) || !plat_open_folder(prof))
            set_status("Could not open saves folder.", true);
    }
    ImGui::SameLine();
    if (ImGui::Button("Refresh")) {
        g_dirty = true;
        refresh_data();
    }

    if (g_pending.kind != SAVE_PEND_NONE) {
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(140, 82, 20, 90));
        ImGui::BeginChild("##save_pending_bar", ImVec2(0, ImGui::GetFrameHeight() * 1.55f), ImGuiChildFlags_Borders);
        const char *verb = g_pending.kind == SAVE_PEND_SWITCH ? "Switching active save to"
                         : g_pending.kind == SAVE_PEND_IMPORT ? "Importing save"
                                                              : "Restoring backup";
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(opt_warn(), "Pending on restart: %s \"%s\"", verb, g_pending.label);
        ImGui::SameLine();
        if (ImGui::Button("Restart now")) gfx_window_request_restart();
        ImGui::SameLine();
        if (ImGui::Button("Cancel pending")) {
            save_mgr_cancel_pending();
            g_dirty = true;
            refresh_data();
            set_status("Cancelled pending save change.", false);
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    ImGui::Spacing();

    ImVec2 avail = ImGui::GetContentRegionAvail();
    avail.y -= bottom_reserve;
    if (avail.y < 140.0f) avail.y = 140.0f;

    float left_w = floorf(avail.x * 0.44f);
    float gap = 18.0f * scale;

    ImGui::BeginDisabled(busy);
    ImGui::PushID("##saves_mgr");

    // ---- Left pane: slots, manual backups, automatic backups
    ImGui::BeginChild("##save_list", ImVec2(left_w, avail.y), ImGuiChildFlags_NavFlattened);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 6.0f * scale));

    ImGui::TextColored(opt_accent(), "Save slots (%d)", g_slot_count);
    if (ImGui::Button("+ New empty slot")) {
        char id[SAVE_MGR_ID_CAP] = "", err[SAVE_MGR_ERR_CAP] = "";
        if (save_mgr_create_slot(nullptr, id, sizeof id, err, sizeof err)) {
            g_dirty = true;
            refresh_data();
            for (int i = 0; i < g_slot_count; i++)
                if (!strcmp(g_slots[i].id, id)) select_item(SEL_SLOT, g_slots[i].id, g_slots[i].name);
            set_status("Created a new empty save slot.", false);
        } else {
            set_status(err, true);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Duplicate active")) {
        char id[SAVE_MGR_ID_CAP] = "", err[SAVE_MGR_ERR_CAP] = "";
        if (save_mgr_duplicate_slot(g_active_id, nullptr, id, sizeof id, err, sizeof err)) {
            g_dirty = true;
            refresh_data();
            for (int i = 0; i < g_slot_count; i++)
                if (!strcmp(g_slots[i].id, id)) select_item(SEL_SLOT, g_slots[i].id, g_slots[i].name);
            set_status("Duplicated the active save into a new slot.", false);
        } else {
            set_status(err, true);
        }
    }

    for (int i = 0; i < g_slot_count; i++) {
        const SaveSlot &s = g_slots[i];
        char sz[32], sub[96];
        format_size(s.total_bytes, sz, sizeof sz);
        if (s.file_count == 0) snprintf(sub, sizeof sub, "Empty slot");
        else snprintf(sub, sizeof sub, "%d files, %s", s.file_count, sz);
        const char *badge = s.active ? "ACTIVE" : s.pending_target ? "NEXT" : nullptr;
        ImU32 bcol = s.active ? IM_COL32(46, 125, 43, 255) : IM_COL32(190, 118, 22, 255);
        bool sel = g_sel_kind == SEL_SLOT && !strcmp(g_sel_id, s.id);
        if (draw_list_row(s.id, s.name, sub, badge, bcol, sel, scale, take_first))
            select_item(SEL_SLOT, s.id, s.name);
    }

    ImGui::Dummy(ImVec2(0, 8.0f * scale));
    ImGui::TextColored(opt_accent(), "Manual backups (%d)", g_manual_count);
    if (ImGui::Button("+ Backup active save now")) {
        char id[SAVE_MGR_ID_CAP] = "", err[SAVE_MGR_ERR_CAP] = "";
        if (save_mgr_create_backup(g_backup_label_buf, id, sizeof id, err, sizeof err)) {
            g_backup_label_buf[0] = 0;
            g_dirty = true;
            refresh_data();
            select_item(SEL_MANUAL_BACKUP, id, nullptr);
            set_status("Created manual backup of the active save.", false);
        } else {
            set_status(err, true);
        }
    }
    if (g_manual_count == 0) {
        ImGui::TextDisabled("No manual backups yet.");
    } else {
        for (int i = 0; i < g_manual_count; i++) {
            const SaveBackup &b = g_manual[i];
            char ts[32], sz[32], sub[128];
            format_time(b.created, ts, sizeof ts);
            format_size(b.total_bytes, sz, sizeof sz);
            if (b.slot_name[0]) snprintf(sub, sizeof sub, "%s  |  %s  |  %s", b.slot_name, ts, sz);
            else snprintf(sub, sizeof sub, "%s  |  %s", ts, sz);
            bool sel = g_sel_kind == SEL_MANUAL_BACKUP && !strcmp(g_sel_id, b.id);
            char rid[64];
            snprintf(rid, sizeof rid, "man_%s", b.id);
            if (draw_list_row(rid, b.label, sub, nullptr, 0, sel, scale, take_first))
                select_item(SEL_MANUAL_BACKUP, b.id, nullptr);
        }
    }

    ImGui::Dummy(ImVec2(0, 8.0f * scale));
    ImGui::TextColored(opt_accent(), "Automatic backups (%d)", g_auto_count);
    if (g_auto_count == 0) {
        ImGui::TextDisabled("No automatic backups yet (created as the game saves).");
    } else {
        for (int i = 0; i < g_auto_count; i++) {
            const SaveBackup &b = g_auto[i];
            char ts[32], sz[32], sub[96];
            format_time(b.created, ts, sizeof ts);
            format_size(b.total_bytes, sz, sizeof sz);
            snprintf(sub, sizeof sub, "%d files, %s", b.file_count, sz);
            bool sel = g_sel_kind == SEL_AUTO_BACKUP && !strcmp(g_sel_id, b.id);
            char rid[64];
            snprintf(rid, sizeof rid, "auto_%s", b.id);
            if (draw_list_row(rid, ts[0] && strcmp(ts, "--") ? ts : b.id, sub, "AUTO",
                              IM_COL32(55, 95, 130, 255), sel, scale, take_first))
                select_item(SEL_AUTO_BACKUP, b.id, nullptr);
        }
    }

    ImGui::PopStyleVar();
    ImGui::EndChild();

    ImGui::SameLine(0, gap);

    // ---- Right pane: selected item details + Import / Export
    ImGui::BeginChild("##save_detail", ImVec2(0, avail.y), ImGuiChildFlags_Borders);
    ImGui::PushTextWrapPos(0);

    if (g_sel_kind == SEL_SLOT) {
        const SaveSlot *s = nullptr;
        for (int i = 0; i < g_slot_count; i++)
            if (!strcmp(g_slots[i].id, g_sel_id)) { s = &g_slots[i]; break; }
        if (s) {
            ImGui::TextColored(opt_accent(), "Slot: %s%s", s->name, s->active ? "  (Active)" : "");
            char ts[32], sz[32];
            format_time(s->updated, ts, sizeof ts);
            format_size(s->total_bytes, sz, sizeof sz);
            ImGui::TextDisabled("%d files, %s  |  Updated: %s", s->file_count, sz, ts);
            ImGui::Separator();
            ImGui::Spacing();

            // Rename
            ImGui::TextUnformatted("Slot name");
            ImGui::SetNextItemWidth(fminf(280.0f * scale, ImGui::GetContentRegionAvail().x - 120.0f * scale));
            bool enter = ImGui::InputText("##slot_rename", g_rename_buf, sizeof g_rename_buf,
                                          ImGuiInputTextFlags_EnterReturnsTrue);
            if (ImGui::IsItemActive()) g_editing_now = true;
            ImGui::SameLine();
            if (ImGui::Button("Rename") || enter) {
                char err[SAVE_MGR_ERR_CAP] = "";
                if (save_mgr_rename_slot(s->id, g_rename_buf, err, sizeof err)) {
                    g_dirty = true;
                    refresh_data();
                    set_status("Renamed save slot.", false);
                } else {
                    set_status(err, true);
                }
            }

            ImGui::Spacing();
            if (!s->active) {
                if (ImGui::Button("Switch to this slot")) {
                    char err[SAVE_MGR_ERR_CAP] = "";
                    if (save_mgr_queue_switch(s->id, err, sizeof err)) {
                        g_dirty = true;
                        refresh_data();
                        set_status("Slot switch queued. Click Restart now above (or restart the game) to load it.", false);
                    } else {
                        set_status(err, true);
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button("Switch & restart")) {
                    char err[SAVE_MGR_ERR_CAP] = "";
                    if (save_mgr_queue_switch(s->id, err, sizeof err)) {
                        gfx_window_request_restart();
                    } else {
                        set_status(err, true);
                    }
                }
                ImGui::TextDisabled("Your current active save is preserved in its own slot before switching.");
                ImGui::Spacing();
            } else {
                ImGui::TextDisabled("This is the currently loaded save slot.");
                ImGui::Spacing();
            }

            if (ImGui::Button("Duplicate slot")) {
                char id[SAVE_MGR_ID_CAP] = "", err[SAVE_MGR_ERR_CAP] = "";
                if (save_mgr_duplicate_slot(s->id, nullptr, id, sizeof id, err, sizeof err)) {
                    g_dirty = true;
                    refresh_data();
                    for (int i = 0; i < g_slot_count; i++)
                        if (!strcmp(g_slots[i].id, id)) select_item(SEL_SLOT, g_slots[i].id, g_slots[i].name);
                    set_status("Duplicated save slot.", false);
                } else {
                    set_status(err, true);
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Export slot...")) {
                start_pick(PICK_EXPORT_SLOT, s->id, "Choose folder to export save into");
            }
            ImGui::SameLine();
            if (ImGui::Button("Export (paste path)")) {
                paste_and_run(PICK_EXPORT_SLOT, s->id);
            }

            if (!s->active) {
                ImGui::Spacing();
                ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(150, 38, 30, 220));
                if (ImGui::Button("Delete slot")) {
                    g_confirm = CONF_DELETE_SLOT;
                    snprintf(g_confirm_id, sizeof g_confirm_id, "%s", s->id);
                    snprintf(g_confirm_name, sizeof g_confirm_name, "%s", s->name);
                    g_open_confirm = true;
                }
                ImGui::PopStyleColor();
            }
        }
    } else if (g_sel_kind == SEL_MANUAL_BACKUP || g_sel_kind == SEL_AUTO_BACKUP) {
        const SaveBackup *list = g_sel_kind == SEL_MANUAL_BACKUP ? g_manual : g_auto;
        int count = g_sel_kind == SEL_MANUAL_BACKUP ? g_manual_count : g_auto_count;
        const SaveBackup *b = nullptr;
        for (int i = 0; i < count; i++)
            if (!strcmp(list[i].id, g_sel_id)) { b = &list[i]; break; }
        if (b) {
            ImGui::TextColored(opt_accent(), "%s backup: %s", b->manual ? "Manual" : "Automatic", b->label);
            char ts[32], sz[32];
            format_time(b->created, ts, sizeof ts);
            format_size(b->total_bytes, sz, sizeof sz);
            ImGui::TextDisabled("%d files, %s  |  %s%s%s", b->file_count, sz, ts,
                                b->slot_name[0] ? "  |  From: " : "", b->slot_name);
            ImGui::Separator();
            ImGui::Spacing();

            if (ImGui::Button("Restore to active slot")) {
                g_confirm = b->manual ? CONF_RESTORE_MANUAL : CONF_RESTORE_AUTO;
                snprintf(g_confirm_id, sizeof g_confirm_id, "%s", b->id);
                snprintf(g_confirm_name, sizeof g_confirm_name, "%s", b->label);
                g_open_confirm = true;
            }
            ImGui::SameLine();
            if (ImGui::Button("Restore as new slot")) {
                char id[SAVE_MGR_ID_CAP] = "", err[SAVE_MGR_ERR_CAP] = "";
                if (save_mgr_restore_as_slot(b->manual, b->id, nullptr, id, sizeof id, err, sizeof err)) {
                    g_dirty = true;
                    refresh_data();
                    for (int i = 0; i < g_slot_count; i++)
                        if (!strcmp(g_slots[i].id, id)) select_item(SEL_SLOT, g_slots[i].id, g_slots[i].name);
                    set_status("Restored backup into a new slot.", false);
                } else {
                    set_status(err, true);
                }
            }
            ImGui::TextDisabled("Restoring to the active slot makes a safety backup of your current save first, then applies on restart.");
            ImGui::Spacing();

            if (!b->manual) {
                if (ImGui::Button("Keep as manual backup")) {
                    char id[SAVE_MGR_ID_CAP] = "", err[SAVE_MGR_ERR_CAP] = "";
                    if (save_mgr_promote_auto_backup(b->id, nullptr, id, sizeof id, err, sizeof err)) {
                        g_dirty = true;
                        refresh_data();
                        select_item(SEL_MANUAL_BACKUP, id, nullptr);
                        set_status("Copied automatic backup to manual backups so it will not be overwritten.", false);
                    } else {
                        set_status(err, true);
                    }
                }
                ImGui::SameLine();
            }

            PickAction exp_act = b->manual ? PICK_EXPORT_MANUAL_BACKUP : PICK_EXPORT_AUTO_BACKUP;
            if (ImGui::Button("Export backup..."))
                start_pick(exp_act, b->id, "Choose folder to export backup into");
            ImGui::SameLine();
            if (ImGui::Button("Export (paste path)"))
                paste_and_run(exp_act, b->id);

            if (b->manual) {
                ImGui::Spacing();
                ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(150, 38, 30, 220));
                if (ImGui::Button("Delete backup")) {
                    g_confirm = CONF_DELETE_BACKUP;
                    snprintf(g_confirm_id, sizeof g_confirm_id, "%s", b->id);
                    snprintf(g_confirm_name, sizeof g_confirm_name, "%s", b->label);
                    g_open_confirm = true;
                }
                ImGui::PopStyleColor();
            } else {
                ImGui::Spacing();
                ImGui::TextDisabled("Automatic backups keep the 3 most recent saves automatically.");
            }
        }
    }

    // ---- Shared Backup label + Import section at bottom of right pane
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    ImGui::TextColored(opt_accent(), "Manual backup label (optional)");
    ImGui::SetNextItemWidth(fminf(280.0f * scale, ImGui::GetContentRegionAvail().x - 140.0f * scale));
    ImGui::InputTextWithHint("##backup_lbl", "e.g. Before boss fight", g_backup_label_buf, sizeof g_backup_label_buf);
    if (ImGui::IsItemActive()) g_editing_now = true;
    ImGui::SameLine();
    if (ImGui::Button("Create backup")) {
        char id[SAVE_MGR_ID_CAP] = "", err[SAVE_MGR_ERR_CAP] = "";
        if (save_mgr_create_backup(g_backup_label_buf, id, sizeof id, err, sizeof err)) {
            g_backup_label_buf[0] = 0;
            g_dirty = true;
            refresh_data();
            select_item(SEL_MANUAL_BACKUP, id, nullptr);
            set_status("Created manual backup of the active save.", false);
        } else {
            set_status(err, true);
        }
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    ImGui::TextColored(opt_accent(), "Import a save folder");
    ImGui::TextDisabled("Pick a save folder (or Switch / emulator / profile folder). Importing as a new slot leaves your current save untouched.");
    if (ImGui::Button("Import as new slot..."))
        start_pick(PICK_IMPORT_NEW_SLOT, "", "Select save folder to import as a new slot");
    ImGui::SameLine();
    if (ImGui::Button("Paste path (new slot)"))
        paste_and_run(PICK_IMPORT_NEW_SLOT, "");

    if (ImGui::Button("Import & replace active..."))
        start_pick(PICK_IMPORT_REPLACE_ACTIVE, "", "Select save folder to replace active save");
    ImGui::SameLine();
    if (ImGui::Button("Paste path (replace)"))
        paste_and_run(PICK_IMPORT_REPLACE_ACTIVE, "");

    if (busy) {
        ImGui::Spacing();
        ImGui::TextColored(opt_accent(), "Waiting for folder selection dialog...");
    } else if (g_status[0]) {
        ImGui::Spacing();
        ImGui::TextColored(g_status_err ? opt_warn() : opt_accent(), "%s", g_status);
    }

    ImGui::PopTextWrapPos();
    ImGui::EndChild();
    ImGui::PopID();
    ImGui::EndDisabled();

    // ---- Confirmation modal popup (at top scope so every pane and picker callback matches its ID)
    if (g_open_confirm) {
        ImGui::OpenPopup("##save_confirm");
        g_open_confirm = false;
    }
    g_popup_open = false;
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(520.0f * scale, ImGui::GetMainViewport()->Size.x * 0.8f), 0), ImGuiCond_Always);
    if (ImGui::BeginPopupModal("##save_confirm", nullptr,
                               ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize)) {
        g_popup_open = true;
        ImGui::PushTextWrapPos(0);
        if (g_confirm == CONF_DELETE_SLOT) {
            ImGui::TextColored(opt_warn(), "Delete save slot \"%s\"?", g_confirm_name);
            ImGui::TextUnformatted("This permanently deletes the files in this inactive slot.");
        } else if (g_confirm == CONF_DELETE_BACKUP) {
            ImGui::TextColored(opt_warn(), "Delete manual backup \"%s\"?", g_confirm_name);
            ImGui::TextUnformatted("This permanently deletes this backup.");
        } else if (g_confirm == CONF_RESTORE_MANUAL || g_confirm == CONF_RESTORE_AUTO) {
            ImGui::TextColored(opt_warn(), "Restore backup \"%s\" to the active slot?", g_confirm_name);
            ImGui::TextUnformatted("A safety backup of your current save will be created automatically before restoring on restart.");
        } else if (g_confirm == CONF_IMPORT_REPLACE) {
            ImGui::TextColored(opt_warn(), "Replace the active save with \"%s\"?", g_confirm_name);
            ImGui::TextUnformatted("A safety backup of your current save will be created automatically before importing on restart.");
        }
        ImGui::PopTextWrapPos();
        ImGui::Spacing();

        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
            g_confirm = CONF_NONE;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        const char *ok_lbl = (g_confirm == CONF_DELETE_SLOT || g_confirm == CONF_DELETE_BACKUP) ? "Delete"
                           : "Queue & restart";
        if (ImGui::Button(ok_lbl)) {
            char err[SAVE_MGR_ERR_CAP] = "";
            if (g_confirm == CONF_DELETE_SLOT) {
                if (save_mgr_delete_slot(g_confirm_id, err, sizeof err)) {
                    g_dirty = true;
                    refresh_data();
                    set_status("Deleted save slot.", false);
                } else set_status(err, true);
            } else if (g_confirm == CONF_DELETE_BACKUP) {
                if (save_mgr_delete_backup(g_confirm_id, err, sizeof err)) {
                    g_dirty = true;
                    refresh_data();
                    set_status("Deleted manual backup.", false);
                } else set_status(err, true);
            } else if (g_confirm == CONF_RESTORE_MANUAL || g_confirm == CONF_RESTORE_AUTO) {
                int man = g_confirm == CONF_RESTORE_MANUAL ? 1 : 0;
                if (save_mgr_queue_restore(man, g_confirm_id, err, sizeof err)) {
                    gfx_window_request_restart();
                } else set_status(err, true);
            } else if (g_confirm == CONF_IMPORT_REPLACE) {
                if (save_mgr_import_folder(g_confirm_path, nullptr, 1, nullptr, 0, err, sizeof err)) {
                    gfx_window_request_restart();
                } else set_status(err, true);
            }
            g_confirm = CONF_NONE;
            ImGui::CloseCurrentPopup();
        }
        if (g_confirm == CONF_RESTORE_MANUAL || g_confirm == CONF_RESTORE_AUTO || g_confirm == CONF_IMPORT_REPLACE) {
            ImGui::SameLine();
            if (ImGui::Button("Apply on next launch")) {
                char err[SAVE_MGR_ERR_CAP] = "";
                int ok = 0;
                if (g_confirm == CONF_RESTORE_MANUAL || g_confirm == CONF_RESTORE_AUTO)
                    ok = save_mgr_queue_restore(g_confirm == CONF_RESTORE_MANUAL ? 1 : 0, g_confirm_id, err, sizeof err);
                else
                    ok = save_mgr_import_folder(g_confirm_path, nullptr, 1, nullptr, 0, err, sizeof err);
                if (ok) {
                    g_dirty = true;
                    refresh_data();
                    set_status("Queued for next launch.", false);
                } else {
                    set_status(err, true);
                }
                g_confirm = CONF_NONE;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }

    // Esc / B returns to the Game tab when no popup or text box is active.
    if (!g_popup_open && !g_editing_now && !busy &&
        (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))) {
        saves_set_open(false);
        opt_focus_first();
        closed_here = true;
    }
    return closed_here;
}
