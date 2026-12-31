// Player ink color override cheat for Splatoon Raiders (update 65536).
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Register host hooks for the raidersink patch set (called at boot before hostfn_seal).
void cheat_ink_init(void);

// 1 when this build carries the verified update-65536 ink override hooks; 0 on other versions or games.
int cheat_ink_available(void);

// Poll cfg_version() from the menu/present loop so live cfg_set changes (from the menu or TOTK_MENU_TEST_SET)
// activate or deactivate the raidersink patch set immediately.
void cheat_ink_poll_cfg(void);

// Parse a 6-digit hex color string (with or without leading '#') into sRGB floats in [0, 1].
// Returns 1 on valid hex, 0 otherwise (out is unchanged on failure).
int cheat_ink_parse_hex(const char *s, float rgb[3]);

// Format sRGB floats in [0, 1] as uppercase 6-digit hex ("RRGGBB", buffer >= 7 bytes).
void cheat_ink_format_hex(const float rgb[3], char out[7]);

// Read the game's current original player (Team 0 / Alpha) sRGB ink color into rgb[3].
// Returns 1 when TeamColorMgr is initialized and a valid color is available, 0 otherwise.
int cheat_ink_original_rgb(float rgb[3]);

#ifdef __cplusplus
}
#endif
