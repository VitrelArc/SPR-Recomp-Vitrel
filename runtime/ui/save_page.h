// Save Manager sub-view inside the Game tab of the in-game F1 menu (runtime/ui/save_page.cpp).
#pragma once

// Opens or closes the Save Manager sub-view inside the Game tab.
void saves_set_open(bool open);
bool saves_open(void);
void saves_focus_first(void);

// True while the Save Manager holds a modal popup, text field, or folder dialog (suppresses tab hotkeys).
bool saves_modal(void);

// Draws the Save Manager sub-view inside the Game tab. Returns true if it handled Back/Esc this frame.
bool saves_tab(float scale, float bottom_reserve);

// Short summary string for the Game tab button (e.g. "Main" or "Main -> Slot 2 (restart)").
void saves_summary(char *out, int cap);
