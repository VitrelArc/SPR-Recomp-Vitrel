// Room codes of LAN Play over Epic Online Services (lan_eos_bridge.c), for the menu. A code is all that is needed to
// enter a lobby, so it stays in memory: never in totk.ini, the log or the system info. Any thread; no call blocks.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { EOS_CODE_CAP = 13 };   // 12 characters and the NUL terminator

// Takes the code to join with, as pasted: spaces, line breaks and dashes are dropped, lowercase becomes uppercase.
// Returns 1 when valid; 0 otherwise (NULL too), leaving any previous code untouched.
int eos_bridge_set_join_code(const char *raw);
// Parse a manual paste into the open question without storing it as a join request.
int eos_bridge_parse_code(const char *raw, char out[EOS_CODE_CAP]);
// 1 and the 12 characters, or 0 and an empty out. cap: EOS_CODE_CAP or more.
int eos_bridge_get_join_code(char *out, size_t cap);
// The same for the lobby this player hosts now. Ends when that lobby closes.
int eos_bridge_active_code(char *out, size_t cap);
// eos_lobby = ask: Online Play waits while the menu asks the player to host or to join with a code (net_page.cpp).
enum { EOS_ASK_NONE, EOS_ASK_WAITING, EOS_ASK_HOST, EOS_ASK_JOIN, EOS_ASK_BACK };
int eos_bridge_asking(void);          // 1 while an answer is waited for
void eos_bridge_answer(int answer);   // HOST, JOIN (after eos_bridge_set_join_code) or BACK; ignored when nobody waits
// How many players are in the Epic room this player is in, 0 without one. *hosting: 1 when it was opened here.
// others (may be NULL): who has which place, 0 for a free one and for this player's own.
int eos_bridge_players(int *hosting, uint64_t others[4]);
int eos_bridge_remove(uint64_t player);   // the host takes a player out of the room; 0: not possible
// Forgets the pending join code. The active host code belongs to the open lobby and stays until that closes.
void eos_bridge_clear_codes(void);

#ifdef __cplusplus
}
#endif
