// Gameplay cheats for Splatoon Raiders (update 65536): god mode, infinite ink, no cooldowns.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Register host hooks for the gameplay cheat patch sets (called at boot before hostfn_seal).
void cheat_play_init(void);

// 1 when this build carries the verified update-65536 hooks for each cheat; 0 on other versions or games.
int cheat_god_available(void);
int cheat_inf_ink_available(void);
int cheat_no_cd_available(void);

// Poll cfg_version() from the menu/present loop so live cfg_set changes switch each patch set immediately.
void cheat_play_poll_cfg(void);

#ifdef __cplusplus
}
#endif
