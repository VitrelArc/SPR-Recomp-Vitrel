// Mods/Cheats tab for the in-game F1 menu.
//
// Built around a small table (kCheats[]) so new cheats only add an entry and an optional detail-pane callback. Entries
// with the same group stand together under one heading.
// First cheat: "Override ink color" — an on/off toggle plus a full art-program hue-wheel color picker
// (ImGui::ColorPicker3 with PickerHueWheel), RGB/HSV/Hex fields, side-by-side original vs. new swatches,
// color presets, controller-friendly Hue/Saturation/Brightness sliders, and a reset button.
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "imgui.h"
#include "imgui_internal.h"   // SetFocusID, NavCursorVisible, NavMoveRequestCancel

#include "ui/cheats_page.h"
#include "ui/option_rows.h"

extern "C" {
#include "cfg.h"
#include "cheat_ink.h"
#include "cheat_play.h"
#include "ui_text.h"
}

struct CheatDef {
    UiTextId group;                   // heading above the first row of its group
    const char *toggle_key;           // TOTK_* boolean setting key
    UiTextId label;                   // row label
    UiTextId desc;                    // description text
    bool (*available)(void);          // NULL = always available
    UiTextId unavail_note;            // greyed-out reason when !available()
    void (*detail)(float scale, bool avail);   // optional right-pane interactive editor
};

static bool g_focus_first;
static int g_selected_cheat;
static bool g_editing_prev;   // an input/slider inside the Cheats tab was active last frame
static bool g_editing_now;    // active this frame

void cheats_focus_first(void) { g_focus_first = true; }
bool cheats_modal(void) { return g_editing_prev || g_editing_now; }

// ---- Ink color override detail pane

// All at 90 % brightness: brighter ink glares on the floor, in SDR and in HDR.
static const struct { const char *name; const char *hex; float r, g, b; } kInkPresets[] = {
    {"Neon Pink",     "E6296C", 0.902f, 0.161f, 0.424f},
    {"Electric Cyan", "00CFE6", 0.000f, 0.812f, 0.902f},
    {"Acid Lime",     "98E600", 0.596f, 0.902f, 0.000f},
    {"Solar Orange",  "E66000", 0.902f, 0.376f, 0.000f},
    {"Royal Violet",  "8C45E6", 0.549f, 0.271f, 0.902f},
    {"Golden Yellow", "E6BF00", 0.902f, 0.749f, 0.000f},
    {"Crimson Red",   "E61B33", 0.902f, 0.106f, 0.200f},
    {"Deep Cobalt",   "245AE6", 0.141f, 0.353f, 0.902f},
};

static void ink_write_rgb(const float rgb[3]) {
    char hex[7];
    cheat_ink_format_hex(rgb, hex);
    if (strcmp(cfg_value("TOTK_INK_COLOR"), hex) != 0) {
        cfg_set("TOTK_INK_COLOR", hex);
        opt_save_soon();
        cheat_ink_poll_cfg();
    }
}

static void draw_swatch_box(const char *id, const char *label, const float *rgb, bool have_rgb,
                            float width, float height, float scale, bool clickable, bool *clicked_out) {
    ImGui::BeginGroup();
    ImGui::TextDisabled("%s", label);
    ImVec4 col = have_rgb ? ImVec4(rgb[0], rgb[1], rgb[2], 1.0f) : ImVec4(0.18f, 0.22f, 0.24f, 1.0f);
    ImGuiColorEditFlags flags = ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_NoTooltip;
    bool pressed = false;
    if (clickable && have_rgb) {
        pressed = ImGui::ColorButton(id, col, flags, ImVec2(width, height));
    } else {
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImDrawList *dl = ImGui::GetWindowDrawList();
        float r = 6.0f * scale;
        dl->AddRectFilled(p, ImVec2(p.x + width, p.y + height), ImGui::ColorConvertFloat4ToU32(col), r);
        dl->AddRect(p, ImVec2(p.x + width, p.y + height), ImGui::GetColorU32(ImGuiCol_Border), r, 0, 1.5f * scale);
        ImGui::Dummy(ImVec2(width, height));
    }
    if (have_rgb) {
        char hex[7];
        cheat_ink_format_hex(rgb, hex);
        ImGui::Text("#%s", hex);
    } else {
        ImGui::TextDisabled("--");
    }
    ImGui::EndGroup();
    if (clicked_out) *clicked_out = pressed;
}

static bool ink_available(void) { return cheat_ink_available() != 0; }

static void draw_ink_detail(float scale, bool avail) {
    // Keep persistent HSV state synced with cfg so moving Hue/Sat/Val sliders never loses Hue at black or white.
    static unsigned s_ver = ~0u;
    static float s_rgb[3] = {0.902f, 0.180f, 0.541f};
    static float s_hsv[3] = {0.9167f, 0.8f, 0.902f};
    if (cfg_version() != s_ver) {
        s_ver = cfg_version();
        float parsed[3];
        if (cheat_ink_parse_hex(cfg_value("TOTK_INK_COLOR"), parsed)) {
            if (fabsf(parsed[0] - s_rgb[0]) > 0.002f || fabsf(parsed[1] - s_rgb[1]) > 0.002f ||
                fabsf(parsed[2] - s_rgb[2]) > 0.002f) {
                memcpy(s_rgb, parsed, sizeof s_rgb);
                ImGui::ColorConvertRGBtoHSV(s_rgb[0], s_rgb[1], s_rgb[2], s_hsv[0], s_hsv[1], s_hsv[2]);
            }
        }
    }

    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(menu_text(UI_MENU_CHEAT_INK_OVERRIDE_DESC));
    if (!avail) {
        ImGui::Spacing();
        ImGui::TextColored(opt_warn(), "%s", menu_text(UI_MENU_CHEAT_VERSION));
    } else if (cfg_from_env("TOTK_INK_COLOR")) {
        ImGui::Spacing();
        ImGui::TextColored(opt_warn(), "%s TOTK_INK_COLOR", menu_text(UI_MENU_SET_BY_ENV));
    }
    ImGui::PopTextWrapPos();
    ImGui::Spacing();

    bool locked = !avail || cfg_from_env("TOTK_INK_COLOR") != 0;
    ImGui::BeginDisabled(locked);

    float avail_w = ImGui::GetContentRegionAvail().x;
    float wheel_w = fminf(fmaxf(210.0f * scale, avail_w * 0.41f), 285.0f * scale);
    float side_gap = 18.0f * scale;
    bool two_col = avail_w >= wheel_w + side_gap + 220.0f * scale;

    // Left sub-column: large art-program hue wheel with RGB, HSV and Hex inputs built in.
    ImGui::BeginGroup();
    ImGui::SetNextItemWidth(wheel_w);
    ImGuiColorEditFlags picker_flags = ImGuiColorEditFlags_PickerHueWheel | ImGuiColorEditFlags_NoAlpha |
                                       ImGuiColorEditFlags_DisplayRGB | ImGuiColorEditFlags_DisplayHSV |
                                       ImGuiColorEditFlags_DisplayHex | ImGuiColorEditFlags_InputRGB |
                                       ImGuiColorEditFlags_NoSidePreview | ImGuiColorEditFlags_NoSmallPreview |
                                       ImGuiColorEditFlags_NoLabel;
    if (ImGui::ColorPicker3("##ink_wheel", s_rgb, picker_flags)) {
        ImGui::ColorConvertRGBtoHSV(s_rgb[0], s_rgb[1], s_rgb[2], s_hsv[0], s_hsv[1], s_hsv[2]);
        ink_write_rgb(s_rgb);
        s_ver = cfg_version();
    }
    ImGui::EndGroup();

    if (two_col) ImGui::SameLine(0.0f, side_gap);
    else ImGui::Spacing();

    // Right sub-column: Original vs New comparison, Presets, controller HSV sliders, and Reset.
    ImGui::BeginGroup();
    float col_w = two_col ? fmaxf(200.0f * scale, ImGui::GetContentRegionAvail().x) : avail_w;

    // 1. Original vs New swatches side by side.
    float orig_rgb[3] = {0, 0, 0};
    bool have_orig = cheat_ink_original_rgb(orig_rgb) != 0;
    float sw_gap = 10.0f * scale;
    float sw_w = floorf((col_w - sw_gap) * 0.5f);
    float sw_h = floorf(28.0f * scale);
    bool orig_clicked = false;
    draw_swatch_box("##orig_swatch", menu_text(UI_MENU_CHEAT_INK_ORIGINAL), orig_rgb, have_orig,
                    sw_w, sw_h, scale, true, &orig_clicked);
    if (orig_clicked && have_orig) {
        memcpy(s_rgb, orig_rgb, sizeof s_rgb);
        ImGui::ColorConvertRGBtoHSV(s_rgb[0], s_rgb[1], s_rgb[2], s_hsv[0], s_hsv[1], s_hsv[2]);
        ink_write_rgb(s_rgb);
        s_ver = cfg_version();
    }
    ImGui::SameLine(0.0f, sw_gap);
    draw_swatch_box("##new_swatch", menu_text(UI_MENU_CHEAT_INK_NEW), s_rgb, true,
                    sw_w, sw_h, scale, false, nullptr);

    // 2. Presets (4x2 color swatches, clickable by mouse or controller A).
    ImGui::TextColored(opt_accent(), "%s", menu_text(UI_MENU_CHEAT_INK_PRESETS));
    float p_gap = 6.0f * scale;
    float p_w = floorf((col_w - p_gap * 3.0f) / 4.0f);
    float p_h = floorf(24.0f * scale);
    for (int i = 0; i < (int)IM_ARRAYSIZE(kInkPresets); i++) {
        if (i % 4 != 0) ImGui::SameLine(0.0f, p_gap);
        const auto &pr = kInkPresets[i];
        ImGui::PushID(i);
        if (ImGui::ColorButton(pr.name, ImVec4(pr.r, pr.g, pr.b, 1.0f),
                               ImGuiColorEditFlags_NoAlpha, ImVec2(p_w, p_h))) {
            s_rgb[0] = pr.r; s_rgb[1] = pr.g; s_rgb[2] = pr.b;
            ImGui::ColorConvertRGBtoHSV(s_rgb[0], s_rgb[1], s_rgb[2], s_hsv[0], s_hsv[1], s_hsv[2]);
            ink_write_rgb(s_rgb);
            s_ver = cfg_version();
        }
        ImGui::PopID();
    }

    ImGui::Dummy(ImVec2(0.0f, 2.0f * scale));

    // 3. Controller-friendly Hue / Saturation / Brightness sliders (smooth D-pad / stick adjustment).
    float hue_deg = s_hsv[0] * 360.0f;
    float sat_pct = s_hsv[1] * 100.0f;
    float val_pct = s_hsv[2] * 100.0f;
    bool hsv_changed = false;
    float label_w = fmaxf(ImGui::CalcTextSize(menu_text(UI_MENU_CHEAT_INK_SAT)).x,
                          ImGui::CalcTextSize(menu_text(UI_MENU_CHEAT_INK_VAL)).x) + 12.0f * scale;
    float slider_w = fmaxf(110.0f * scale, col_w - label_w);
    char lbl_h[96], lbl_s[96], lbl_v[96];
    snprintf(lbl_h, sizeof lbl_h, "%s###ink_hue", menu_text(UI_MENU_CHEAT_INK_HUE));
    snprintf(lbl_s, sizeof lbl_s, "%s###ink_sat", menu_text(UI_MENU_CHEAT_INK_SAT));
    snprintf(lbl_v, sizeof lbl_v, "%s###ink_val", menu_text(UI_MENU_CHEAT_INK_VAL));

    ImGui::SetNextItemWidth(slider_w);
    if (ImGui::SliderFloat(lbl_h, &hue_deg, 0.0f, 360.0f, "%.0f\xC2\xB0")) hsv_changed = true;
    ImGui::SetNextItemWidth(slider_w);
    if (ImGui::SliderFloat(lbl_s, &sat_pct, 0.0f, 100.0f, "%.0f %%")) hsv_changed = true;
    ImGui::SetNextItemWidth(slider_w);
    if (ImGui::SliderFloat(lbl_v, &val_pct, 0.0f, 100.0f, "%.0f %%")) hsv_changed = true;

    if (hsv_changed) {
        s_hsv[0] = fmodf(fmaxf(0.0f, hue_deg), 360.0f) / 360.0f;
        s_hsv[1] = fminf(1.0f, fmaxf(0.0f, sat_pct / 100.0f));
        s_hsv[2] = fminf(1.0f, fmaxf(0.0f, val_pct / 100.0f));
        ImGui::ColorConvertHSVtoRGB(s_hsv[0], s_hsv[1], s_hsv[2], s_rgb[0], s_rgb[1], s_rgb[2]);
        ink_write_rgb(s_rgb);
        s_ver = cfg_version();
    }

    ImGui::Dummy(ImVec2(0.0f, 2.0f * scale));

    // 4. Reset button: restores the current stage's original ink color (or default if no stage is loaded).
    if (ImGui::Button(menu_text(UI_MENU_CHEAT_INK_RESET), ImVec2(col_w, 0.0f))) {
        if (have_orig) {
            memcpy(s_rgb, orig_rgb, sizeof s_rgb);
        } else {
            const CfgMeta *m = cfg_meta("TOTK_INK_COLOR");
            if (!m || !cheat_ink_parse_hex(m->def, s_rgb)) {
                s_rgb[0] = 0.902f; s_rgb[1] = 0.180f; s_rgb[2] = 0.541f;
            }
        }
        ImGui::ColorConvertRGBtoHSV(s_rgb[0], s_rgb[1], s_rgb[2], s_hsv[0], s_hsv[1], s_hsv[2]);
        ink_write_rgb(s_rgb);
        s_ver = cfg_version();
    }

    ImGui::EndGroup();
    ImGui::EndDisabled();
}

static bool god_available(void) { return cheat_god_available() != 0; }
static bool inf_ink_available(void) { return cheat_inf_ink_available() != 0; }
static bool no_cd_available(void) { return cheat_no_cd_available() != 0; }
static bool special_available(void) { return cheat_special_available() != 0; }
static bool style_buff_available(void) { return cheat_style_buff_available() != 0; }
static bool enemy_dmg_available(void) { return cheat_enemy_dmg_available() != 0; }

static void enemy_dmg_write_mult(float mult) {
    if (mult < 1.5f) mult = 1.5f;
    if (mult > 10.0f) mult = 10.0f;
    char buf[16];
    snprintf(buf, sizeof buf, "%.1f", mult);
    if (strcmp(cfg_value("TOTK_CHEAT_ENEMY_DMG_MULT"), buf) != 0) {
        cfg_set("TOTK_CHEAT_ENEMY_DMG_MULT", buf);
        opt_save_soon();
        cheat_play_poll_cfg();
    }
}

static void draw_enemy_dmg_detail(float scale, bool avail) {
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(menu_text(UI_MENU_CHEAT_ENEMY_DMG_DESC));
    if (!avail) {
        ImGui::Spacing();
        ImGui::TextColored(opt_warn(), "%s", menu_text(UI_MENU_CHEAT_VERSION));
    } else if (cfg_from_env("TOTK_CHEAT_ENEMY_DMG_MULT")) {
        ImGui::Spacing();
        ImGui::TextColored(opt_warn(), "%s TOTK_CHEAT_ENEMY_DMG_MULT", menu_text(UI_MENU_SET_BY_ENV));
    }
    ImGui::PopTextWrapPos();
    ImGui::Spacing();

    bool locked = !avail || cfg_from_env("TOTK_CHEAT_ENEMY_DMG_MULT") != 0;
    ImGui::BeginDisabled(locked);

    float mult = cheat_enemy_dmg_mult();
    static const float kPresets[] = {1.5f, 2.0f, 3.0f, 5.0f, 10.0f};
    float avail_w = ImGui::GetContentRegionAvail().x;
    float gap = 8.0f * scale;
    float btn_w = floorf((avail_w - gap * (IM_ARRAYSIZE(kPresets) - 1)) / IM_ARRAYSIZE(kPresets));
    for (int i = 0; i < (int)IM_ARRAYSIZE(kPresets); i++) {
        if (i > 0) ImGui::SameLine(0.0f, gap);
        char lbl[24];
        if (kPresets[i] == floorf(kPresets[i])) snprintf(lbl, sizeof lbl, "%.0fx###dmg_p%d", kPresets[i], i);
        else snprintf(lbl, sizeof lbl, "%.1fx###dmg_p%d", kPresets[i], i);
        bool active = fabsf(mult - kPresets[i]) < 0.05f;
        if (active) ImGui::PushStyleColor(ImGuiCol_Button, opt_accent());
        if (ImGui::Button(lbl, ImVec2(btn_w, 0.0f))) enemy_dmg_write_mult(kPresets[i]);
        if (active) ImGui::PopStyleColor();
    }

    ImGui::Spacing();
    char slbl[96];
    snprintf(slbl, sizeof slbl, "%s###enemy_dmg_mult", menu_text(UI_MENU_CHEAT_ENEMY_DMG_MULT));
    float lbl_w = ImGui::CalcTextSize(menu_text(UI_MENU_CHEAT_ENEMY_DMG_MULT)).x + 14.0f * scale;
    ImGui::SetNextItemWidth(fmaxf(140.0f * scale, avail_w - lbl_w));
    if (ImGui::SliderFloat(slbl, &mult, 1.5f, 10.0f, "%.1fx")) {
        mult = floorf(mult * 2.0f + 0.5f) * 0.5f;   // clean 0.5x steps
        enemy_dmg_write_mult(mult);
    }

    ImGui::EndDisabled();
}

// ---- Cheat registry: add future cheats here, each next to the others of its group.
static const CheatDef kCheats[] = {
    {UI_MENU_CHEAT_GROUP_INK, "TOTK_INK_OVERRIDE", UI_MENU_CHEAT_INK_OVERRIDE, UI_MENU_CHEAT_INK_OVERRIDE_DESC,
     ink_available, UI_MENU_CHEAT_VERSION, draw_ink_detail},
    {UI_MENU_CHEAT_GROUP_INK, "TOTK_INK_ACCENTS_MATCH", UI_MENU_CHEAT_INK_ACCENTS, UI_MENU_CHEAT_INK_ACCENTS_DESC,
     ink_available, UI_MENU_CHEAT_VERSION, NULL},
    {UI_MENU_CHEAT_GROUP_INK, "TOTK_INK_FLOOR_MATCH", UI_MENU_CHEAT_INK_FLOOR, UI_MENU_CHEAT_INK_FLOOR_DESC,
     ink_available, UI_MENU_CHEAT_VERSION, NULL},
    {UI_MENU_CHEAT_GROUP_PLAY, "TOTK_CHEAT_GOD", UI_MENU_CHEAT_GOD, UI_MENU_CHEAT_GOD_DESC,
     god_available, UI_MENU_CHEAT_VERSION, NULL},
    {UI_MENU_CHEAT_GROUP_PLAY, "TOTK_CHEAT_INF_INK", UI_MENU_CHEAT_INF_INK, UI_MENU_CHEAT_INF_INK_DESC,
     inf_ink_available, UI_MENU_CHEAT_VERSION, NULL},
    {UI_MENU_CHEAT_GROUP_PLAY, "TOTK_CHEAT_NO_CD", UI_MENU_CHEAT_NO_CD, UI_MENU_CHEAT_NO_CD_DESC,
     no_cd_available, UI_MENU_CHEAT_VERSION, NULL},
    {UI_MENU_CHEAT_GROUP_PLAY, "TOTK_CHEAT_FULL_SPECIAL", UI_MENU_CHEAT_SPECIAL, UI_MENU_CHEAT_SPECIAL_DESC,
     special_available, UI_MENU_CHEAT_VERSION, NULL},
    {UI_MENU_CHEAT_GROUP_PLAY, "TOTK_CHEAT_INF_STYLE", UI_MENU_CHEAT_STYLE_BUFF, UI_MENU_CHEAT_STYLE_BUFF_DESC,
     style_buff_available, UI_MENU_CHEAT_VERSION, NULL},
    {UI_MENU_CHEAT_GROUP_PLAY, "TOTK_CHEAT_ENEMY_DMG", UI_MENU_CHEAT_ENEMY_DMG, UI_MENU_CHEAT_ENEMY_DMG_DESC,
     enemy_dmg_available, UI_MENU_CHEAT_VERSION, draw_enemy_dmg_detail},
};

// One toggle row in the left cheat list: matches option_rows.cpp styling, toggles on A / Enter / Click,
// and leaves D-pad Right free so controller users can move straight into the right-pane editor.
static void draw_cheat_row(int idx, const CheatDef &ch, float scale, bool avail, bool &take_first) {
    bool env_locked = cfg_from_env(ch.toggle_key) != 0;
    bool off = !avail || env_locked;
    bool on = !off ? (cfg_bool(ch.toggle_key) != 0) : (avail && cfg_bool(ch.toggle_key) != 0);

    ImGui::PushID(ch.toggle_key);
    ImVec2 p = ImGui::GetCursorScreenPos();
    float fs = ImGui::GetFontSize(), w = ImGui::GetContentRegionAvail().x, h = floorf(fs * 2.2f);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
    bool clicked = ImGui::InvisibleButton("##cheat_row", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    if (take_first) {
        ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
        ImGui::SetNavCursorVisible(true);
        ImGui::SetScrollY(0);
        take_first = false;
    }
    bool hov = ImGui::IsItemHovered();
    bool foc = ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible;
    if (hov || foc) g_selected_cheat = idx;
    if (clicked && !off) {
        cfg_set(ch.toggle_key, cfg_bool(ch.toggle_key) ? "0" : "1");
        opt_save_soon();
        cheat_ink_poll_cfg();
        cheat_play_poll_cfg();
        on = cfg_bool(ch.toggle_key) != 0;
    }

    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImFont *font = ImGui::GetFont();
    float r = 6.0f * scale, pad = 14.0f * scale, small = fs * 0.72f;
    ImU32 accent = ImGui::ColorConvertFloat4ToU32(opt_accent());
    ImU32 warn = ImGui::ColorConvertFloat4ToU32(opt_warn());
    ImU32 text_col = ImGui::GetColorU32(off ? ImGuiCol_TextDisabled : ImGuiCol_Text);
    ImU32 dim_col = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    ImU32 border = hov || foc ? (off ? warn : accent)
                 : idx == g_selected_cheat ? accent
                 : ImGui::GetColorU32(ImGuiCol_Border);
    ImU32 fill = hov || foc ? IM_COL32(49, 225, 207, 34) : IM_COL32(0, 0, 0, 70);
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), fill, r);
    dl->AddRect(p, ImVec2(p.x + w, p.y + h), border, r, 0, hov || foc ? 2.5f * scale : 1.5f * scale);

    float ty = p.y + fs * 0.25f, ny = p.y + fs * 1.3f;
    const char *val = menu_text(on ? UI_MENU_ON : UI_MENU_OFF);
    float vw = ImGui::CalcTextSize(val).x;
    float px = fs * 0.5f;
    float right = p.x + w - pad;
    float pill_x0 = right - vw - px * 2.0f;
    dl->AddRectFilled(ImVec2(pill_x0, ty + fs * 0.02f), ImVec2(right, ty + fs * 0.98f),
                      on ? IM_COL32(46, 125, 43, off ? 120 : 255) : IM_COL32(168, 42, 32, off ? 120 : 255),
                      fs * 0.5f);
    dl->AddText(ImVec2(pill_x0 + px, ty), off ? dim_col : IM_COL32(255, 255, 255, 255), val);

    ImVec4 clip(p.x, p.y, pill_x0 - fs * 0.5f, p.y + h);
    dl->AddText(font, fs, ImVec2(p.x + pad, ty), text_col, menu_text(ch.label), nullptr, 0, &clip);
    const char *note = !avail ? menu_text(ch.unavail_note)
                     : env_locked ? menu_text(UI_MENU_SET_BY_ENV)
                     : nullptr;
    if (note) dl->AddText(font, small, ImVec2(p.x + pad, ny), warn, note, nullptr, 0, &clip);
    ImGui::PopID();
}

void cheats_tab(float scale, float bottom_reserve) {
    g_editing_prev = g_editing_now;
    bool take_first = g_focus_first;
    g_focus_first = false;
    if (take_first) ImGui::NavMoveRequestCancel();

    ImVec2 avail = ImGui::GetContentRegionAvail();
    avail.y -= bottom_reserve;
    if (avail.y < 100.0f) avail.y = 100.0f;

    float left_w = floorf(avail.x * 0.36f);
    float gap = 22.0f * scale;

    ImGui::PushID("##cheats_tab");
    ImGui::BeginChild("##cheat_list", ImVec2(left_w, avail.y), ImGuiChildFlags_NavFlattened);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 6.0f * scale));
    for (int i = 0; i < (int)IM_ARRAYSIZE(kCheats); i++) {
        if (i == 0 || kCheats[i].group != kCheats[i - 1].group) {
            if (i > 0) ImGui::Dummy(ImVec2(0.0f, 6.0f * scale));
            ImGui::TextColored(opt_accent(), "%s", menu_text(kCheats[i].group));
        }
        bool ok = !kCheats[i].available || kCheats[i].available();
        draw_cheat_row(i, kCheats[i], scale, ok, take_first);
    }
    ImGui::PopStyleVar();
    ImGui::EndChild();

    ImGui::SameLine(0.0f, 0.0f);
    ImVec2 div_p = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(ImVec2(div_p.x + gap * 0.5f, div_p.y),
                                        ImVec2(div_p.x + gap * 0.5f, div_p.y + avail.y),
                                        ImGui::GetColorU32(ImGuiCol_Separator), 2.0f);
    ImGui::SetCursorScreenPos(ImVec2(div_p.x + gap, div_p.y));

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * scale, 6.0f * scale));
    ImGui::BeginChild("##cheat_detail", ImVec2(0.0f, avail.y),
                      ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened);
    ImGui::PopStyleVar();
    if (g_selected_cheat < 0 || g_selected_cheat >= (int)IM_ARRAYSIZE(kCheats)) g_selected_cheat = 0;
    const CheatDef &sel = kCheats[g_selected_cheat];
    bool sel_ok = !sel.available || sel.available();
    if (sel.detail) {
        sel.detail(scale, sel_ok);
    } else {
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted(menu_text(sel.desc));
        if (!sel_ok) {
            ImGui::Spacing();
            ImGui::TextColored(opt_warn(), "%s", menu_text(sel.unavail_note));
        }
        ImGui::PopTextWrapPos();
    }
    ImGui::EndChild();
    ImGui::PopID();
    g_editing_now = ImGui::GetIO().WantTextInput || ImGui::IsAnyItemActive();
}
