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

// Pack payloads so every byte holds its last write in command order. Walking backwards skips
// updates completely covered by later ones while copying only the uncovered parts of partial
// overlaps; on rare fragmentation past UB_BATCH_RANGES, fall back to a forward replay.
static inline int ub_batch_pack(const UbBatch *b, const UbUpdate *u, unsigned n, uint8_t *dst) {
    if (!b->count || !dst) return 0;
    uint64_t clo[UB_BATCH_RANGES], chi[UB_BATCH_RANGES];
    unsigned cri[UB_BATCH_RANGES];
    unsigned cn = 0, last_c = 0, ri = 0;
    int fallback = 0;
    for (unsigned i = n; i-- > 0;) {
        uint64_t lo = u[i].lo, hi = u[i].hi;
        if (hi <= lo || !u[i].data) return 0;
        if (cn && lo >= clo[last_c] && hi <= chi[last_c]) continue;
        unsigned c0 = 0, c1 = cn;
        while (c0 < c1) {
            unsigned mid = (c0 + c1) / 2;
            if (chi[mid] <= lo) c0 = mid + 1;
            else c1 = mid;
        }
        if (c0 < cn && clo[c0] <= lo && hi <= chi[c0]) {
            last_c = c0;
            continue;
        }
        if (lo < b->ranges[ri].lo || hi > b->ranges[ri].hi) {
            unsigned begin = 0, end = b->count;
            while (begin < end) {
                unsigned mid = (begin + end) / 2;
                if (b->ranges[mid].hi <= lo) begin = mid + 1;
                else end = mid;
            }
            if (begin == b->count) return 0;
            ri = begin;
            if (lo < b->ranges[ri].lo || hi > b->ranges[ri].hi) return 0;
        }
        const UbRange *r = &b->ranges[ri];
        uint64_t pos = lo;
        unsigned k = c0;
        while (k < cn && clo[k] < hi) {
            if (pos < clo[k])
                memcpy(dst + r->offset + (pos - r->lo), u[i].data + (pos - lo), (size_t)(clo[k] - pos));
            if (chi[k] > pos) pos = chi[k];
            k++;
        }
        if (pos < hi)
            memcpy(dst + r->offset + (pos - r->lo), u[i].data + (pos - lo), (size_t)(hi - pos));
        unsigned m0 = c0, m1 = k;
        uint64_t nlo = lo, nhi = hi;
        if (k > c0) {
            if (clo[c0] < nlo) nlo = clo[c0];
            if (chi[k - 1] > nhi) nhi = chi[k - 1];
        }
        if (m0 > 0 && chi[m0 - 1] == nlo && cri[m0 - 1] == ri) m0--, nlo = clo[m0];
        if (m1 < cn && clo[m1] == nhi && cri[m1] == ri) nhi = chi[m1], m1++;
        if (m0 == m1) {
            if (cn == UB_BATCH_RANGES) { fallback = 1; break; }
            if (m0 < cn) {
                memmove(clo + m0 + 1, clo + m0, (cn - m0) * sizeof *clo);
                memmove(chi + m0 + 1, chi + m0, (cn - m0) * sizeof *chi);
                memmove(cri + m0 + 1, cri + m0, (cn - m0) * sizeof *cri);
            }
            cn++;
        } else {
            unsigned drop = m1 - m0 - 1;
            if (drop) {
                if (m1 < cn) {
                    memmove(clo + m0 + 1, clo + m1, (cn - m1) * sizeof *clo);
                    memmove(chi + m0 + 1, chi + m1, (cn - m1) * sizeof *chi);
                    memmove(cri + m0 + 1, cri + m1, (cn - m1) * sizeof *cri);
                }
                cn -= drop;
            }
        }
        clo[m0] = nlo, chi[m0] = nhi, cri[m0] = ri;
        last_c = m0;
    }
    if (!fallback) return 1;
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
