// The question of LAN Play over Steam (lan_steam_bridge.c), for the menu. Any thread; no call blocks.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// steam_lobby = ask: Online Play waits while the menu asks the player to host or to join a friend (net_page.cpp).
enum { STEAM_ASK_NONE, STEAM_ASK_WAITING, STEAM_ASK_HOST, STEAM_ASK_JOIN, STEAM_ASK_BACK };
int steam_bridge_asking(void);          // 1 while an answer is waited for
void steam_bridge_answer(int answer);   // HOST, JOIN or BACK; ignored when nobody waits
// How many players are in the Steam room this player is in, 0 without one. *hosting: 1 when it was opened here.
// others (may be NULL): who has which place, 0 for a free one and for this player's own.
int steam_bridge_players(int *hosting, uint64_t others[4]);
int steam_bridge_remove(uint64_t player);   // the host takes a player out of the room; 0: not possible
int bridge_was_removed(void);               // Steam or Epic: the last room ended because its host took this player out

#ifdef __cplusplus
}
#endif
