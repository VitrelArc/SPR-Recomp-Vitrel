// The samples-passed counts of runtime/vk_exec_xfer.c on a stand-in Vulkan: random resets, draws, pass ends, reports and
// submissions, with completions that lag behind, against a direct model of what each report has to write. The test script
// puts the production code in place of the marker below.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int VkResult, VkQueryPool, VkDevice, VkCommandBuffer;
typedef uint32_t VkQueryControlFlags;
enum { VK_SUCCESS, VK_NOT_READY, VK_NULL_HANDLE = 0, VK_QUERY_RESULT_64_BIT = 1, VK_QUERY_RESULT_WITH_AVAILABILITY_BIT = 4 };
enum { W_QUERY, NVN_COUNTER_TYPE_SAMPLES_PASSED = 1 };
typedef struct { VkCommandBuffer cb; int recorded; uint64_t fence; } VkExec;
typedef struct { VkDevice device; } VkCtx;
typedef struct { int type; } p_reset_counter;

#define SLOTS 65536
#define FAIL(...) do { printf(__VA_ARGS__), putchar('\n'); exit(1); } while (0)
static uint64_t samples[SLOTS];
static uint8_t state[SLOTS];   // 0 reset, 1 active, 2 ended, 3 ended without a result
static int active = -1;
static unsigned lose, get_calls, reset_calls;

static VkCtx *vk_ctx(void) { static VkCtx c; return &c; }
static void rt_log(const char *f, ...) { (void)f; }
static void rt_fatal(const char *f, ...) { FAIL("fatal: %s", f); }
static void warn_once(int key, const char *f, ...) { (void)key, (void)f; }
static void vk_device_fault_report(VkResult r) { (void)r; }
static uint64_t kern_now_ns(void) { return 7; }
static uint64_t rt_ns_to_ticks(uint64_t ns) { return ns; }
static void vkDestroyQueryPool(VkDevice d, VkQueryPool p, void *a) { (void)d, (void)p, (void)a; }
static void vkCmdBeginQuery(VkCommandBuffer cb, VkQueryPool p, uint32_t q, VkQueryControlFlags f) {
    (void)cb, (void)p, (void)f;
    if (q >= SLOTS || state[q] || active >= 0) FAIL("slot %u begun in state %d with slot %d active", q, state[q], active);
    state[q] = 1, samples[q] = 0, active = (int)q;
}
static void vkCmdEndQuery(VkCommandBuffer cb, VkQueryPool p, uint32_t q) {
    (void)cb, (void)p;
    if (active != (int)q) FAIL("slot %u ended, slot %d active", q, active);
    state[q] = lose ? 3 : 2, lose = 0, active = -1;
}
static VkResult vkGetQueryPoolResults(VkDevice d, VkQueryPool p, uint32_t q, uint32_t n, size_t bytes, void *out,
                                      uint64_t stride, uint32_t flags) {
    (void)d, (void)p;
    get_calls++;
    if (!n || flags != 5 || stride != 16 || bytes < 16ull * n) FAIL("results of %u slots into %zu bytes", n, bytes);
    VkResult r = VK_SUCCESS;
    for (uint32_t i = 0; i < n; i++) {
        if (state[q + i] < 2) FAIL("slot %u read in state %d", q + i, state[q + i]);
        uint64_t v[2] = {state[q + i] == 2 ? samples[q + i] : 0xdead, state[q + i] == 2};
        memcpy((char *)out + 16 * i, v, 16);
        if (!v[1]) r = VK_NOT_READY;
    }
    return r;
}
static void vkResetQueryPool(VkDevice d, VkQueryPool p, uint32_t q, uint32_t n) {
    (void)d, (void)p;
    reset_calls++;
    memset(state + q, 0, n);
}

static struct { uint64_t fence; void (*fn)(void *); void *arg; } cbs[1 << 16];
static unsigned cb_head, cb_tail;
static void vk_completion_add(uint64_t fence, void (*fn)(void *), void *arg) {
    if (cb_tail == 1 << 16) FAIL("too many callbacks");
    cbs[cb_tail].fence = fence, cbs[cb_tail].fn = fn, cbs[cb_tail++].arg = arg;
}

static struct { uint64_t addr, want, fence; } reports[1 << 17];
static unsigned nreports, ndone, writes;
static uint64_t cur_fence;   // the submission whose callbacks run
static void write_counter_at(uint64_t addr, uint64_t counter, uint64_t ticks) {
    if (ndone == nreports || reports[ndone].addr != addr || reports[ndone].fence != cur_fence || ticks != 7)
        FAIL("report to %llu of submission %llu out of order", (unsigned long long)addr, (unsigned long long)cur_fence);
    if (reports[ndone].want != counter)
        FAIL("report %u wrote %llu, expected %llu", ndone, (unsigned long long)counter, (unsigned long long)reports[ndone].want);
    ndone++, writes++;
}
static void write_counter(uint64_t addr, uint64_t counter) { write_counter_at(addr, counter, 7); }

/* COUNTS */

static void complete(uint64_t fence) {
    for (; cb_head < cb_tail && cbs[cb_head].fence <= fence; cb_head++) cur_fence = cbs[cb_head].fence, cbs[cb_head].fn(cbs[cb_head].arg);
    if (cb_head == cb_tail) cb_head = cb_tail = 0;
}

static uint32_t rnd(uint32_t n) {
    static uint64_t x = 88172645463325252ull;
    x ^= x << 13, x ^= x >> 7, x ^= x << 17;
    return (uint32_t)(x >> 20) % n;
}

int main(void) {
    oq_state = 1;
    unsigned lost_draws = 0, unavailable = 0, most = 0, batches = 0;
    for (int round = 0; round < 40; round++) {
        VkExec ex = {.fence = (uint64_t)(round + 1) * 1000};
        // The model: the running count, whether draws count, and a missed draw since the last report or reset.
        uint64_t count = 0, open_sum = 0;
        int counting = 0, reported = 0, keep = 0, missed = 0, open = 0, open_lost = 0;
        int cumulative = round % 8 == 7, lag = round % 4 == 3 ? 60 : (int)rnd(3);
#define CLOSE() do { if (open) count += open_lost ? 1 : open_sum; open = open_lost = 0, open_sum = 0; } while (0)
        for (int sub = 0; sub < 80; sub++, ex.fence++) {
            unsigned calls = get_calls;
            for (int splat = (int)rnd(OQ_N / 14); splat > 0; splat--) {   // a lag of 60 submissions fills the ring
                if (!cumulative || rnd(40) == 0) {
                    reset_counter(&ex, &(p_reset_counter){NVN_COUNTER_TYPE_SAMPLES_PASSED});
                    CLOSE();
                    count = 0, counting = 1, reported = 0, missed = 0;
                }
                for (int d = (int)rnd(4); d > 0; d--) {
                    vk_exec_oq_draw(&ex);
                    if (counting && active < 0) missed = 1, lost_draws++;
                    else if (counting) {
                        uint32_t n = rnd(3) ? rnd(5000) : 0;
                        if (!open) open = 1;
                        samples[active] += n, open_sum += n;
                    } else if (active >= 0) FAIL("a draw outside a count was counted");
                    if (rnd(3) == 0) {
                        if (open && rnd(200) == 0) lose = 1, open_lost = 1, unavailable++;
                        vk_exec_oq_pass_end(&ex);
                        CLOSE();
                    }
                }
                if (rnd(20) == 0) continue;   // no report: the next reset drops the count, or the next report has it
                uint64_t addr = rnd(30) ? 0x1000 + 16 * rnd(4096) : 0;
                oq_report(&ex, addr);
                CLOSE();
                if (missed && !count) count = 1;
                missed = 0;
                if (addr) {
                    if (nreports == 1 << 17) FAIL("too many reports");
                    reports[nreports].addr = addr, reports[nreports].fence = ex.fence, reports[nreports++].want = count;
                }
                if (reported) keep = 1;
                reported = 1;
                if (!keep) counting = 0;
            }
            if (active >= 0) vk_exec_oq_pass_end(&ex);
            CLOSE();
            if (sub >= lag) complete(ex.fence - (uint64_t)lag), batches++;
            if (get_calls - calls > most) most = get_calls - calls;
        }
        reset_counter(&ex, &(p_reset_counter){NVN_COUNTER_TYPE_SAMPLES_PASSED});   // hands on the slots of an open count
        complete(ex.fence);
        if (ndone != nreports) FAIL("%u of %u reports written", ndone, nreports);
        ndone = nreports = 0;
        for (int i = 0; i < SLOTS; i++) if (state[i]) FAIL("slot %d left in state %d", i, state[i]);
        for (int i = 0; i < OQ_N; i++) if (oq_busy[i]) FAIL("slot %d never handed back to the ring", i);
        vk_exec_xfer_shutdown();
        oq_state = 1;
    }
    if (!lost_draws || !unavailable) FAIL("a full ring or a missing result was never tried");
    printf("%u reports match, %u draws with a full ring, %u results missing; %u reads and %u resets for %u completions, "
           "at most %u reads in one\n", writes, lost_draws, unavailable, get_calls, reset_calls, batches, most);
    return LIMIT_READS && most > LIMIT_READS;
}
