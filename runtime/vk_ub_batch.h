// Final bytes of deferred uniform writes between two pass breaks (vk_exec_draw.c).
// The ordered update log remains intact for draws that bind an earlier version of a block.
#ifndef VK_UB_BATCH_H
#define VK_UB_BATCH_H

#include <stdint.h>
#include <string.h>

enum { UB_BATCH_RANGES = 256, UB_BATCH_BYTES = 512 * 1024 };
typedef struct { uint64_t lo, hi; const uint8_t *data; } UbUpdate;
typedef struct { uint64_t lo, hi; uint32_t offset; } UbRange;
typedef struct { unsigned count, bytes; UbRange ranges[UB_BATCH_RANGES]; } UbBatch;

// Maintain the sorted union of half-open intervals. Join adjacent writes, never a gap.
// Abort on fragmentation so the cost of inserting a range stays bounded.
static inline int ub_batch_add(UbBatch *b, uint64_t lo, uint64_t hi) {
    if (hi <= lo || ((lo | hi) & 3) || hi - lo > UB_BATCH_BYTES) return 0;
    UbRange *r = b->ranges;
    unsigned i = 0, end = b->count;
    while (i < end) {
        unsigned mid = (i + end) / 2;
        if (r[mid].hi < lo) i = mid + 1;
        else end = mid;
    }
    if (i == b->count || hi < r[i].lo) {
        if (b->count == UB_BATCH_RANGES) return 0;
        memmove(r + i + 1, r + i, (b->count - i) * sizeof *r);
        r[i] = (UbRange){lo, hi, 0};
        b->count++;
        return 1;
    }
    if (lo < r[i].lo) r[i].lo = lo;
    if (hi <= r[i].hi) return 1;
    end = i + 1;
    while (end < b->count && r[end].lo <= hi) {
        if (hi < r[end].hi) hi = r[end].hi;
        end++;
    }
    r[i].hi = hi;
    if (end > i + 1) {
        memmove(r + i + 1, r + end, (b->count - end) * sizeof *r);
        b->count -= end - i - 1;
    }
    return 1;
}

static inline int ub_batch_layout(UbBatch *b) {
    b->bytes = 0;
    for (unsigned i = 0; i < b->count; i++) {
        UbRange *r = &b->ranges[i];
        uint64_t n = r->hi - r->lo;
        if (n > UB_BATCH_BYTES - b->bytes) return 0;
        r->offset = b->bytes;
        b->bytes += (unsigned)n;
    }
    return b->bytes != 0;
}

// Replay the payloads in command order. On partial overlap only the bytes covered by
// the later write change. The same range often receives thousands of successive writes.
static inline int ub_batch_pack(const UbBatch *b, const UbUpdate *u, unsigned n, uint8_t *dst) {
    if (!b->count || !dst) return 0;
    const UbRange *r = b->ranges;
    for (unsigned i = 0; i < n; i++) {
        uint64_t lo = u[i].lo, hi = u[i].hi;
        if (hi <= lo || !u[i].data) return 0;
        if (lo < r->lo || hi > r->hi) {
            unsigned begin = 0, end = b->count;
            while (begin < end) {
                unsigned mid = (begin + end) / 2;
                if (b->ranges[mid].hi <= lo) begin = mid + 1;
                else end = mid;
            }
            if (begin == b->count) return 0;
            r = &b->ranges[begin];
            if (lo < r->lo || hi > r->hi) return 0;
        }
        memcpy(dst + r->offset + (lo - r->lo), u[i].data, (size_t)(hi - lo));
    }
    return 1;
}

#endif
