// The production memory.c on a small made-up address space: page state is tracked by the platform stubs, no memory is
// mapped. See shared_map_test.py.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define memcpy(d, s, n) test_copy((uint64_t)(uintptr_t)(d), (uint64_t)(uintptr_t)(s), (n))
static void test_copy(uint64_t d, uint64_t s, uint64_t n) { (void)d, (void)s, (void)n; }
#include "memory.c"
#undef memcpy

#define LOW 0x100000000ull
#define PAGES (0x40000000ull / PAGE)
static uint8_t live[PAGES];   // committed pages of the first GiB of the block
static int checks, failed;
#define CHECK(c, ...) do { checks++; if (!(c)) { failed++; printf("FAILED line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)

static int mark(uint64_t a, uint64_t n, int v) {
    if (a < LOW || a + n > LOW + PAGES * PAGE) return 0;
    memset(live + (a - LOW) / PAGE, v, n / PAGE);
    return 1;
}
int plat_mem_commit(uint64_t a, size_t n) { return mark(a, n, 1); }
int plat_mem_decommit(uint64_t a, size_t n) { return mark(a, n, 0); }
int plat_mem_protect(uint64_t a, size_t n, int prot) { (void)a, (void)n, (void)prot; return 1; }
// The rest of what memory.c calls; none of it matters here.
const RtLayoutEntry rt_layout[1];
const int rt_layout_count = 1;
const char *cfg_get(const char *name) { (void)name; return NULL; }
void cfg_init(void) {}
int ldr_count(void) { return 0; }
const RtLoaded *ldr_module(int i) { (void)i; return NULL; }
void plat_commit_info(double *a, double *b, double *c) { *a = *b = *c = 0; }
void plat_mem_fault_hook(int (*fn)(uint64_t addr)) { (void)fn; }
int plat_mem_reserve(uint64_t a, uint64_t n, int watch) { (void)a, (void)n, (void)watch; return 1; }
uint64_t plat_mem_resident(uint64_t a, uint64_t n) { (void)a, (void)n; return 0; }
int plat_mem_state(uint64_t a, uint64_t limit, uint64_t *end) { (void)a; *end = limit; return 0; }
void plat_mem_walk(void (*fn)(uint64_t, uint64_t, int, void *), void *arg) { (void)fn, (void)arg; }
uint64_t plat_mem_written(uint64_t a, uint64_t n, uint64_t *p, uint64_t max, int reset) {
    (void)a, (void)n, (void)p, (void)max, (void)reset;
    return 0;
}
void plat_mutex_lock(PlatMutex *m) { (void)m; }
void plat_mutex_unlock(PlatMutex *m) { (void)m; }
void plat_mutex_lock_shared(PlatMutex *m) { (void)m; }
void plat_mutex_unlock_shared(PlatMutex *m) { (void)m; }
uint64_t plat_now_ns(void) { return 0; }
_Noreturn void plat_reexec(void) { abort(); }
int plat_setenv(const char *name, const char *value) { (void)name, (void)value; return 1; }
uint64_t res_heap_extra_bytes(void) { return 0; }
void rt_log(const char *fmt, ...) { (void)fmt; }
void rt_fatal(const char *fmt, ...) { printf("rt_fatal: %s\n", fmt); exit(1); }

static int all_live(uint64_t a, uint64_t n) {
    for (uint64_t p = (a - LOW) / PAGE; p < (a + n - LOW) / PAGE; p++) if (!live[p]) return 0;
    return 1;
}

static uint64_t rng = 88172645463325252ull;
static uint64_t rnd(void) { rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17; return rng; }

int main(void) {
    L = (RtGuestLayout){.aslr = {LOW, RT_ADDRESS_LIMIT - LOW}, .stack = {LOW + STACK_OFF, STACK_SIZE},
                        .heap = {LOW + HEAP_OFF, HEAP_CAP}, .alias = {0x1000000000ull, PAGE}, .pool = DEFAULT_POOL};
    static uint8_t one[1];
    alias_pages = one, alias_page_count = 1;
    heap_size = 0x8000000;
    const uint64_t hid = L.stack.base + 0x5d20000, size = 0x40000, heap = L.heap.base;
    RtMemoryInfo r;

    CHECK(mem_map_shared(hid + 1, size, PERM_R) == R_INVALID_ADDRESS, "misaligned address");
    CHECK(mem_map_shared(hid, 0, PERM_R) == R_INVALID_ADDRESS, "empty range");
    CHECK(mem_map_shared(heap, size, PERM_R) == R_INVALID_STATE, "on the heap");
    CHECK(mem_map(hid, heap, 0x10000) == R_OK, "a stack while nothing is shared");
    CHECK(mem_map_shared(hid - size + PAGE, size, PERM_R) == R_INVALID_STATE, "over a stack's first page");
    CHECK(mem_unmap(hid, heap, 0x10000) == R_OK, "the stack goes");
    CHECK(mem_map_shared(hid, size, PERM_R) == R_OK, "mapped");
    CHECK(all_live(hid, size), "committed");
    CHECK(mem_map_shared(hid + size - PAGE, size, PERM_R) == R_INVALID_STATE, "over itself");

    for (uint64_t a = hid; a < hid + size; a += PAGE) {
        mem_query(a, &r);
        CHECK(r.base == hid && r.size == size && r.state == ST_SHARED && r.perm == PERM_R, "query inside at %#llx",
              (unsigned long long)a);
    }
    mem_query(hid - PAGE, &r);
    CHECK(r.state == ST_FREE && r.base == LOW && r.base + r.size == hid, "free range below ends at the shared memory");
    mem_query(hid + size, &r);
    CHECK(r.state == ST_FREE && r.base == hid + size && r.base + r.size == heap, "free range above starts after it");

    // Each overlap by one page, and the two touching neighbours.
    const uint64_t n = 0x10000;
    CHECK(mem_map(hid - n + PAGE, heap, n) == R_INVALID_STATE, "stack over the first page");
    CHECK(mem_map(hid + size - PAGE, heap, n) == R_INVALID_STATE, "stack over the last page");
    CHECK(mem_map(hid + PAGE, heap, n) == R_INVALID_STATE, "stack inside");
    CHECK(mem_map(hid - n, heap, n) == R_OK && mem_map(hid + size, heap + n, n) == R_OK, "neighbours");
    mem_query(hid, &r);
    CHECK(r.base == hid && r.size == size && r.state == ST_SHARED, "query between two stacks");
    CHECK(mem_unmap(hid - n, heap, n) == R_OK && mem_unmap(hid + size, heap + n, n) == R_OK, "neighbours go");
    CHECK(all_live(hid, size), "still committed");

    // As the SDK does it: a random address, QueryMemory, then a stack that comes and goes.
    int placed = 0, turned_away = 0;
    for (int i = 0; i < 200000; i++) {
        uint64_t s = (1 + rnd() % 256) * PAGE, a = L.stack.base + rnd() % ((STACK_SIZE - s) / PAGE) * PAGE;
        mem_query(a, &r);
        if (r.state != ST_FREE || r.base + r.size < a + s) { turned_away++; continue; }
        if (mem_map(a, heap, s) != R_OK) { CHECK(0, "a range reported free was refused"); break; }
        mem_unmap(a, heap, s);
        placed++;
    }
    CHECK(all_live(hid, size), "a thread stack released the shared memory");
    CHECK(placed > 190000 && turned_away > 100, "placed %d, turned away %d", placed, turned_away);
    printf("%d checks, %d failed (%d stacks placed, %d kept off the shared memory)\n", checks, failed, placed, turned_away);
    return failed != 0;
}
