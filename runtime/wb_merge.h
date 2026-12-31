// The write-back of shadow storage (vk_memory.c vk_gpu_written) for bytes the CPU may have written since the submission.
#ifndef WB_MERGE_H
#define WB_MERGE_H

#include <stdint.h>
#include <string.h>

// Split the original span at fixed page boundaries. A growing prefix covers more of these same stripes, so it
// cannot open a hole between successive comparisons. A shrinking prefix takes effect after a round.
#define WB_STRIPES 8
typedef struct { uint64_t lo, hi; } WbStripe;

static inline WbStripe wb_stripe(uint64_t addr, uint64_t size, uint64_t prefix, unsigned i) {
    uint64_t off = addr & 4095, pages = (off + size + 4095) >> 12;
    uint64_t lo = (pages * i / WB_STRIPES) << 12, hi = (pages * (i + 1) / WB_STRIPES) << 12;
    lo = lo > off + prefix ? lo - off : prefix;
    hi = hi > off + size ? size : hi > off ? hi - off : 0;
    return (WbStripe){lo, hi > lo ? hi : lo};
}

// Brings the GPU's writes from the shadow (src) into guest memory (dst). base holds the shadow's bytes and guest the
// guest's as of the submission that carries the writes, before the GPU ran. They differ only where an earlier GPU write
// was still pending then, which the sync leaves out of the shadow; the same pointer says they are equal. A word that
// differs between src and base is the GPU's, one that differs between dst and guest was written by the CPU since. The
// CPU's word stays, also where the GPU wrote it too: the game wrote it after it submitted the GPU's work. By words,
// because the bytes of a float do not mix. Returns 1 when a word stayed that the shadow does not hold.
// This protects changes visible at the comparison. A game thread can still store between the comparison and our copy.
static inline int wb_merge(uint8_t *dst, const uint8_t *src, const uint8_t *base, const uint8_t *guest, uint64_t n) {
    int kept = 0;
    for (uint64_t o = 0; o < n; o += 64) {
        uint64_t m = n - o < 64 ? n - o : 64;
        if (!memcmp(dst + o, src + o, m)) continue;
        if (guest == base && !memcmp(dst + o, base + o, m)) {   // the common case: no write of the CPU here
            memcpy(dst + o, src + o, m);
            continue;
        }
        for (uint64_t i = o; i < o + m; i += 4) {
            uint64_t w = o + m - i < 4 ? o + m - i : 4;
            uint32_t d = 0, s = 0, b = 0, g = 0;
            memcpy(&d, dst + i, w), memcpy(&s, src + i, w), memcpy(&b, base + i, w), memcpy(&g, guest + i, w);
            if (d == s) continue;
            if (d != g || s == b) kept = 1;
            else memcpy(dst + i, &s, w);
        }
    }
    return kept;
}

// Count CPU words kept by wb_merge that overlap the later base in [lo, hi). A guest word that already
// differed from the shadow at activation is not by itself a new CPU write.
static inline uint64_t wb_rebased_words(const uint8_t *was, const uint8_t *src, const uint8_t *guest,
                                        uint64_t n, uint64_t lo, uint64_t hi) {
    uint64_t count = 0;
    for (uint64_t i = lo & ~3ull; i < hi; i += 4) {
        uint64_t w = n - i < 4 ? n - i : 4;
        if (memcmp(was + i, guest + i, w) && memcmp(was + i, src + i, w)) count++;
    }
    return count;
}

#endif
