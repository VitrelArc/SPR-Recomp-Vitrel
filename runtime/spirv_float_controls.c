// Float arithmetic that keeps signed zeros, infinities and NaN (gfx_spirv.c gfx_spirv_final).
//
// Maxwell's float instructions follow IEEE 754 for these values. SPIR-V by default lets a driver assume the sign of a
// zero does not matter and that no infinity or NaN occurs, and AMD's Windows compiler uses that: Raiders' sea fades its
// sun glitter out with 1 / (a * -0.001 + 0.001), where a reaches exactly 1 past the fade distance. The console divides
// by +0 and gets +infinity, which turns the glitter off. A rearranged sum gives -0, so -infinity, and the glitter is at
// full strength on the whole distant sea: white streaks along the horizon.
//
// The SignedZeroInfNanPreserve execution mode (SPV_KHR_float_controls) withdraws that permission for one entry point.
// Three additions: the capability after the module's own, the extension after it, and the mode after the entry points.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "spirv_float_controls.h"

uint32_t *spirv_signed_zero(const uint32_t *w, uint64_t n, uint64_t *out_n) {
    enum { OP_EXTENSION = 10, OP_ENTRY_POINT = 15, OP_EXECUTION_MODE = 16, OP_CAPABILITY = 17,
           CAP_SIGNED_ZERO = 4466, MODE_SIGNED_ZERO = 4461 };
    static const char ext_name[24] = "SPV_KHR_float_controls";   // 22 characters and the terminator: 6 words
    if (n < 5) return NULL;
    uint64_t entries = 0, first = 0, after_entries = 0;   // first: the first instruction that is no capability
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, l = w[i] >> 16;
        if (!l || i + l > n || (op == OP_CAPABILITY && l >= 2 && w[i + 1] == CAP_SIGNED_ZERO)) return NULL;
        if (!first && op != OP_CAPABILITY) first = i;
        if (op == OP_ENTRY_POINT) {
            if (l < 4) return NULL;
            entries++, after_entries = i + l;
        }
        i += l;
    }
    if (!entries) return NULL;
    uint32_t *o = malloc((n + 9 + 4 * entries) * 4);
    if (!o) return NULL;
    uint64_t k = 0;
    memcpy(o, w, first * 4), k = first;
    o[k++] = 2u << 16 | OP_CAPABILITY, o[k++] = CAP_SIGNED_ZERO;
    o[k++] = 7u << 16 | OP_EXTENSION;
    memcpy(o + k, ext_name, sizeof ext_name), k += sizeof ext_name / 4;
    memcpy(o + k, w + first, (after_entries - first) * 4), k += after_entries - first;
    for (uint64_t i = first; i < after_entries; i += w[i] >> 16)
        if ((w[i] & 0xffff) == OP_ENTRY_POINT)
            o[k++] = 4u << 16 | OP_EXECUTION_MODE, o[k++] = w[i + 2], o[k++] = MODE_SIGNED_ZERO, o[k++] = 32;
    memcpy(o + k, w + after_entries, (n - after_entries) * 4), k += n - after_entries;
    *out_n = k;
    return o;
}
