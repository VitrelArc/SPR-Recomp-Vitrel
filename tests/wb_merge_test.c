// wb_merge against a word-by-word model, on random contents and lengths.
#include "wb_merge.h"
#include <stdio.h>

static uint32_t rnd(void) { static uint32_t s = 7; s ^= s << 13, s ^= s >> 17, s ^= s << 5; return s; }

int main(void) {
    static uint8_t d[600], s[600], b[600], g[600], want[600];
    unsigned checks = 0, failed = 0, stayed = 0;
    for (int t = 0; t < 200000; t++) {
        uint64_t n = rnd() % 513, at = rnd() % 8;   // any length and alignment
        unsigned cpu = rnd() % 4, gpu = rnd() % 4;  // how much each side writes
        for (uint64_t i = 0; i < sizeof b; i++) b[i] = (uint8_t)rnd();
        int apart = rnd() & 1;                      // an earlier GPU write was pending at the submission
        memcpy(g, b, sizeof b), memcpy(s, b, sizeof b);
        for (unsigned k = 0; apart && k < 24; k++) g[rnd() % sizeof g] = (uint8_t)rnd();
        memcpy(d, g, sizeof g);
        for (unsigned k = 0; k < cpu * 8; k++) d[rnd() % sizeof d] = (uint8_t)rnd();
        for (unsigned k = 0; k < gpu * 8; k++) s[rnd() % sizeof s] = (uint8_t)rnd();
        memcpy(want, d, sizeof d);
        int kept = 0;
        for (uint64_t i = 0; i < n; i += 4) {
            uint64_t w = n - i < 4 ? n - i : 4;
            int same_d = !memcmp(d + at + i, g + at + i, w), same_s = !memcmp(s + at + i, b + at + i, w);
            if (same_d && !same_s) memcpy(want + at + i, s + at + i, w);
            else if (memcmp(d + at + i, s + at + i, w)) kept = 1;
        }
        int got = wb_merge(d + at, s + at, b + at, (apart ? g : b) + at, n);
        checks++, stayed += kept;
        if (got != kept || memcmp(d, want, sizeof d)) failed++;   // the bytes around the range stay too
    }
    printf("wb_merge: %u checks, %u with words of the CPU, %u failed\n", checks, stayed, failed);
    return failed != 0;
}
