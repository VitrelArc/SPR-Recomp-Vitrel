// Synthetic pools and copy recording for vk_ub_batch_test.py.
#include <assert.h>
#include <stdio.h>
#include "vk_ub_batch.h"

/* LIMIT */
enum { SIZE = 65536, SRC = 1, IMPORT, MIRROR, VK_MUSE_GPU_WRITE };
typedef unsigned VkBuffer;
typedef uint64_t VkDeviceSize;
typedef struct { unsigned cb, fence, recorded; } VkExec;
enum { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
       VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
       VK_ACCESS_2_MEMORY_WRITE_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT };
typedef struct { int sType, srcStageMask, srcAccessMask, dstStageMask, dstAccessMask; } VkMemoryBarrier2;
typedef struct { int sType, memoryBarrierCount; const VkMemoryBarrier2 *pMemoryBarriers; } VkDependencyInfo;
typedef struct { VkDeviceSize srcOffset, dstOffset, size; } VkBufferCopy;
typedef struct {
    VkBuffer buffer;
    uint64_t offset, avail;
    void *pool, *alloc;
    int cls;
} VkMemSpan;
static struct { unsigned fence, n; UbUpdate u[UPD_N]; } UPD;
static struct { unsigned fence, flushed, pending; uint8_t deferred[UPD_N]; } UBD;
static VkExec ex = {.cb = 42, .fence = 7};
static const char *rt_game_target = "raiders";
static uint64_t base;
static uint8_t expected[SIZE], got[SIZE], touched[SIZE], staging[SIZE + 256], data[UPD_N][96];
static unsigned on, mirror, calls, regions, wrote, noted, bytes, barriers, drops, snapshots, resolves, note_pos;
static uint64_t last_noted_addr, last_noted_n;
static int other_pool, split, narrow;

typedef struct { int alloc; } Chunk;
typedef struct { Chunk chunks[1]; int nchunks, vma; } CbRes;
static CbRes res = {.chunks = {{7}}, .nchunks = 1, .vma = 5};
static CbRes *cb_res(VkExec *x) { assert(x == &ex); return &res; }
static CbRes *vk_ctx(void) { return &res; }
#define VK_SUCCESS 0
#define rt_fatal(msg) assert(0 && (msg))
static int vmaFlushAllocation(int vma, int alloc, uint64_t off, uint64_t n) {
    assert(vma == 5 && alloc == 7 && off == 256 && n && n <= SIZE);
    return VK_SUCCESS;
}

static int rt_knob(const char *key, const char *def) {
    assert(!strcmp(key, "UB_BATCH") && !strcmp(def, "1"));
    return 2;
}
#define RT_KNOB_ON(mode) ((mode) == 2 ? on : (unsigned)(mode))
#define VK_MEM_PICK(sp) do { if (mirror) (sp).buffer = MIRROR; } while (0)

static int vk_mem_resolve(uint64_t addr, uint64_t n, VkMemSpan *sp) {
    resolves++;
    if (addr < base || n > SIZE || addr - base > SIZE - n) return 0;
    sp->pool = (split && addr > base) || (narrow && n > 4) ? (void *)&other_pool : (void *)&ex;
    sp->offset = addr - base;
    sp->avail = SIZE - sp->offset;
    sp->buffer = IMPORT;
    sp->alloc = NULL;
    sp->cls = 1;
    return 1;
}

static uint8_t *scratch(VkExec *x, uint64_t n, VkBuffer *src, VkDeviceSize *off) {
    assert(x == &ex && n <= SIZE);
    *src = SRC;
    *off = 256;
    return staging + *off;
}

static void vkCmdPipelineBarrier2(unsigned cb, const VkDependencyInfo *di) {
    const VkMemoryBarrier2 *b = di->pMemoryBarriers;
    assert(cb == ex.cb && di->memoryBarrierCount == 1 && barriers == calls);
    assert(b->srcStageMask == (calls ? VK_PIPELINE_STAGE_2_COPY_BIT : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT));
    assert(b->srcAccessMask == (calls ? VK_ACCESS_2_TRANSFER_WRITE_BIT : VK_ACCESS_2_MEMORY_WRITE_BIT));
    assert(b->dstStageMask == VK_PIPELINE_STAGE_2_COPY_BIT && b->dstAccessMask == VK_ACCESS_2_TRANSFER_WRITE_BIT);
    barriers++;
}

static void vkCmdCopyBuffer(unsigned cb, VkBuffer src, VkBuffer dst, unsigned n, const VkBufferCopy *c) {
    assert(cb == ex.cb && src == SRC && dst == (mirror ? MIRROR : IMPORT));
    assert(n && n <= UB_BATCH_RANGES && barriers == (on ? calls + 1 : 1));
    calls++;
    regions += n;
    bytes = 0;
    for (unsigned i = 0; i < n; i++) {
        assert(c[i].srcOffset == 256 + bytes && c[i].size && c[i].size <= SIZE - bytes);
        assert(c[i].dstOffset <= SIZE - c[i].size);
        assert(!i || c[i-1].dstOffset + c[i-1].size < c[i].dstOffset);
        for (uint64_t j = 0; j < c[i].size; j++) assert(touched[c[i].dstOffset + j]);
        memcpy(got + c[i].dstOffset, staging + c[i].srcOffset, c[i].size);
        bytes += (unsigned)c[i].size;
    }
}

static void vk_mem_gpu_wrote(const VkMemSpan *s, uint64_t n) {
    assert(s->buffer == (mirror ? MIRROR : IMPORT) && n && s->offset <= SIZE - n);
    wrote++;
}
static void vk_usnap_note_write(uint64_t addr, uint64_t n) {
    assert(addr >= base && addr - base <= SIZE - n);
    snapshots++;
}
static void vk_usnap_drop(uint64_t addr, uint64_t n) {
    assert(addr >= base && addr - base <= SIZE - n);
    drops++;
}
static void vk_mem_count(int cls, int use, uint64_t n) { assert(cls == 1 && use == VK_MUSE_GPU_WRITE && n == bytes); }
static void note_written(VkExec *x, uint64_t addr, uint64_t n) {
    if (noted && (addr != last_noted_addr || n != last_noted_n))
        while (note_pos < UPD.n && UPD.u[note_pos].lo == last_noted_addr &&
               UPD.u[note_pos].hi - UPD.u[note_pos].lo == last_noted_n)
            note_pos++;
    assert(note_pos < UPD.n);
    const UbUpdate *u = &UPD.u[note_pos++];
    assert(x == &ex && addr == u->lo && n == u->hi - u->lo);
    last_noted_addr = addr, last_noted_n = n;
    noted++;
}

/* COPY */

static uint32_t state = 98765;
static uint32_t rnd(void) {
    uint32_t x = state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return state = x;
}

static void begin(unsigned n) {
    base = (1ull << 36) + ((uint64_t)rnd() << 2);
    UPD.n = n + 1;   // the first entry was already flushed
    UPD.fence = UBD.fence = ex.fence;
    ex.recorded = 0;
    UBD.flushed = 1;
    UBD.pending = n;
    memset(UBD.deferred + 1, 1, n);
    memset(expected, 0xa5, SIZE);
    memset(got, 0xa5, SIZE);
    memset(touched, 0, SIZE);
    calls = regions = wrote = noted = bytes = 0;
    barriers = drops = snapshots = resolves = 0;
    note_pos = 1;
    last_noted_addr = last_noted_n = 0;
    on = 1;
}

static void add(unsigned i, unsigned off, unsigned n) {
    for (unsigned j = 0; j < n; j++) data[i][j] = (uint8_t)rnd();
    UPD.u[i+1] = (UbUpdate){base + off, base + off + n, data[i]};
    memcpy(expected + off, data[i], n);
    memset(touched + off, 1, n);
}

static unsigned check(void) {
    unsigned n = UBD.pending;
    vk_exec_ub_flush(&ex);
    while (noted && note_pos < UPD.n && UPD.u[note_pos].lo == last_noted_addr &&
           UPD.u[note_pos].hi - UPD.u[note_pos].lo == last_noted_n)
        note_pos++;
    assert(!UBD.pending && UBD.flushed == UPD.n && ex.recorded == 1);
    assert(wrote == regions && note_pos == UPD.n && noted && noted <= n && calls && calls <= n);
    assert(drops == (UPD.n >= UPD_N - 1 ? regions : 0) && snapshots + drops == regions);
    for (unsigned i = 1; i < UPD.n; i++) assert(!UBD.deferred[i]);
    assert(!memcmp(got, expected, SIZE));
    vk_exec_ub_flush(&ex);
    assert(ex.recorded == 1);
    return calls;
}

int main(void) {
    UbBatch b = {0};
    assert(!ub_batch_add(&b, 1, 8) && !ub_batch_add(&b, 4, 9));
    assert(!ub_batch_add(&b, 4, 4) && !ub_batch_add(&b, UINT64_MAX - 3, 4));
    assert(ub_batch_add(&b, 0, UB_BATCH_BYTES) && ub_batch_layout(&b));
    assert(ub_batch_add(&b, UB_BATCH_BYTES + 4, UB_BATCH_BYTES + 8) && !ub_batch_layout(&b));
    for (unsigned i = 0; i < 4; i++) {
        begin(8);
        for (unsigned j = 0; j < 8; j++) add(j, 4 * j, 4);
        on = i != 0;
        split = i == 1;
        narrow = i == 2;   // only the merged lookup sees the second registration
        assert(check() == (i == 3 ? 1u : split ? 2u : 8u));
    }
    assert(regions == 1 && bytes == 32);
    // Two overlapping transfers used to be consecutive writes with no intervening dependency.
    begin(2);
    add(0, 0, 16);
    add(1, 4, 16);
    assert(check() == 1 && regions == 1 && bytes == 20);
    begin(2);
    add(0, 32, 8);
    add(1, 0, 4);
    assert(check() == 1 && regions == 2 && bytes == 12);
    begin(7);
    for (unsigned i = 0; i < 7; i++) add(i, (i % 5) * 4, 8);
    UBD.fence++;
    vk_exec_ub_flush(&ex);
    assert(!calls && !barriers && UBD.pending == 7);
    UBD.fence--;
    assert(check() == 1);
    begin(UPD_N - 2);
    for (unsigned i = 0; i < UBD.pending; i++) add(i, 0, 4);
    assert(check() == 1 && drops == 1 && noted == 1 && resolves == 1);
    // Partial overlaps and interleaved covered writes must keep the exact last write per byte.
    begin(6);
    add(0, 0, 32);
    add(1, 8, 8);
    add(2, 20, 8);
    add(3, 4, 8);
    add(4, 32, 16);
    add(5, 32, 16);
    assert(check() == 1 && regions == 1 && bytes == 48);
    // Covered by the union of two adjacent later updates.
    begin(3);
    add(0, 0, 16);
    add(1, 0, 8);
    add(2, 8, 8);
    assert(check() == 1 && regions == 1 && bytes == 16);
    // More than UB_BATCH_RANGES disjoint writes after a wider write triggers the forward fallback in ub_batch_pack.
    {
        UbBatch fb = {0};
        UbUpdate fu[UB_BATCH_RANGES + 8];
        uint8_t fbuf[UB_BATCH_RANGES * 8 + 64], fexp[UB_BATCH_RANGES * 8 + 64], fgot[UB_BATCH_RANGES * 8 + 64];
        memset(fbuf, 0x11, sizeof fbuf);
        memset(fexp, 0x11, sizeof fexp);
        memset(fgot, 0xee, sizeof fgot);
        assert(ub_batch_add(&fb, 0, sizeof fbuf) && ub_batch_layout(&fb));
        fu[0] = (UbUpdate){0, sizeof fbuf, fbuf};
        uint8_t pat[UB_BATCH_RANGES + 7][4];
        for (unsigned i = 0; i < UB_BATCH_RANGES + 7; i++) {
            for (unsigned j = 0; j < 4; j++) pat[i][j] = (uint8_t)rnd();
            uint64_t off = (uint64_t)i * 8;
            fu[i + 1] = (UbUpdate){off, off + 4, pat[i]};
            memcpy(fexp + off, pat[i], 4);
        }
        assert(ub_batch_pack(&fb, fu, UB_BATCH_RANGES + 8, fgot) && !memcmp(fgot, fexp, sizeof fexp));
        // An invalid earlier update covered by a later valid one must still fail ub_batch_pack.
        UbUpdate bad[2] = {{0, 4, NULL}, {0, 8, fbuf}};
        assert(!ub_batch_pack(&fb, bad, 2, fgot));
    }
    begin(UB_BATCH_RANGES + 2);
    for (unsigned i = 0; i < UBD.pending; i++) add(i, (i % (UB_BATCH_RANGES + 1)) * 8, 4);
    assert(check() == 2);
    unsigned single = 0;
    for (unsigned t = 0; t < 6000; t++) {
        mirror = t & 1;
        begin(t % 113 ? 8 + rnd() % 500 : UPD_N - 3);
        unsigned span = t % 5 == 0 ? SIZE : t % 5 == 1 ? 1024 : t % 5 == 2 ? 512 : 12288;
        for (unsigned i = 0; i < UBD.pending; i++) {
            unsigned n = 4 * (1 + rnd() % 24);
            unsigned off = t % 113 ? 4 * (rnd() % ((span - n) / 4 + 1)) : (i % 8) * 128;
            add(i, off, n);
        }
        single += check() == 1;
    }
    assert(single > 5000 && single < 6000);
    printf("6000 ordered byte comparisons passed (%u single copies, %u split flushes).\n", single, 6000 - single);
    return 0;
}
