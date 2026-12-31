// Takes what is private out of a log before a player shares it (log_clean.c).
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The same address gets the same number in every text cleaned with one LogClean, so a report can still be followed.
enum { LOG_CLEAN_KEEP = 64 };
typedef struct {
    uint32_t addr[LOG_CLEAN_KEEP];
    unsigned addrs, removed;            // removed: how much was replaced
} LogClean;

// A malloc'd copy of the n bytes with *out_n bytes and an end behind them, or NULL without memory. Replaced: the user's
// name in a path, IPv4, IPv6 and hardware addresses, Steam IDs and invitations. Kept: 127.*, 0.0.0.0, 255.255.255.255 and
// 10.240.*, the numbers LAN Play gives the players of a room itself (lan_router.h).
char *log_clean(LogClean *c, const char *in, size_t n, size_t *out_n);

#ifdef __cplusplus
}
#endif
