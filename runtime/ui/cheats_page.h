// Mods/Cheats tab for the in-game F1 menu (runtime/ui/cheats_page.cpp).
// Table-driven so additional cheats can be registered without special-casing menu.cpp.
#pragma once

// Request controller focus on the first cheat row when the Mods/Cheats tab is next drawn.
void cheats_focus_first(void);

// True while a text box or slider on the Mods/Cheats tab is actively being edited (suppresses Q/E tab switch and B/Esc close).
bool cheats_modal(void);

// Draw the Mods/Cheats tab inside the menu window, leaving bottom_reserve pixels free for the bottom button row.
void cheats_tab(float scale, float bottom_reserve);
