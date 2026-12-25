// The Raiders fixed tick (runtime/raiders_tick.c) on a synthetic clock and a fake framework object: how many game steps
// each frame runs, the phase of every step, the catch-up present wait, and the draw-only frame's rules. No game files.
#include <stdarg.h>
#include <stdio.h>

#include "raiders_tick.c"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
#define MS 1000000ull

// ---- the runtime around the tick
static uint64_t now_ns;
static uint32_t thread = 7;
static const char *mode = "auto", *limit = "display";
static double refresh = 360;
static unsigned version;
static int async_replay, drains;
static GuestFn host[6];      // calc, node flags, job flags, post-draw object, present wait, free counter queries
static uint64_t page[0x100];
GfxStats gfx_counters;

uint64_t plat_now_ns(void) { return now_ns; }
void plat_sleep_ms(uint32_t ms) { now_ns += ms * MS; }
uint32_t plat_thread_id(void) { return thread; }
void rt_log(const char *fmt, ...) { (void)fmt; }
unsigned cfg_version(void) { return version; }
const char *cfg_value(const char *k) { return !strcmp(k, "TOTK_RAIDERS_TICK") ? mode : !strcmp(k, "TOTK_FPS_LIMIT") ? limit : ""; }
const char *cfg_get(const char *k) { return !strcmp(k, "TOTK_FPS_LIMIT") ? limit : NULL; }
double gfx_window_refresh_hz(void) { return refresh; }
int gfx_replay_async(void) { return async_replay; }
void gfx_replay_before_catchup(void);
int rt_patch_set(const char *n) { return !strcmp(n, "raiderstick") ? 0 : -1; }
int rt_patch_enabled(int s) { return s == 0; }
void *rt_patch_page(void) { return page; }
void rt_register_host(uint64_t a, GuestFn fn) { host[(a - (uint64_t)(uintptr_t)page - 0x340) / 0x10] = fn; }

// ---- the framework object: vt[0xf0] is the step, vt[0x120] the wait whose event a catch-up frame consumes early
#define CALC 0xCA1Cull
static uint64_t vt[0x30], fw[0x80], job[8];
static unsigned phases[MAX_N];
static int steps, waits;     // calls of the step and of WaitEvent in the frame
static int wait_before;      // steps already run at the first WaitEvent
static uint64_t event;       // the event the next WaitEvent has to name
static int gpu_waits, gpu_wait_after;   // calls of the wait for the GPU, and the WaitEvent calls before the last one

void nvn_present_wait_now(void) { gpu_waits++, gpu_wait_after = waits; }

// The ground query as the game keeps it: two rings of three GPU counter queries used by turns. Each step reads the
// finished ones of one ring in order, then records a request into the other. A deferred step's commands are dropped.
static struct { int pending[3], n; } ring[2];   // pending: 1 when the commands that report it were submitted
static int ring_at, answers;

static void ground_query(unsigned phase) {
    int *p = ring[ring_at].pending, *n = &ring[ring_at].n;
    while (*n && p[0]) p[0] = p[1], p[1] = p[2], --*n, answers++;
    ring_at ^= 1;
    p = ring[ring_at].pending, n = &ring[ring_at].n;
    uint32_t obj[0x20] = {[0x10] = (uint32_t)(3 - *n), [0x0c] = 0xbad};
    Cpu c = {0};
    c.x[0] = (uint64_t)(uintptr_t)obj, c.x[8] = 0xbad;
    host[5](&c);
    CHECK(c.x[8] == (phase & DEFER_RENDER ? 0 : obj[0x10]) && c.x[0] == (uint64_t)(uintptr_t)obj);
    if (c.x[8]) p[(*n)++] = !(phase & DEFER_RENDER);
}

// What the game's own code sees inside a step: which delegates the MethodTree dispatcher skips, and the job mask.
static void guest_step(unsigned phase) {
    static const struct { uint64_t fn; unsigned skipped_in; } node[] = {
        {MOD_MAIN_BASE + 0x3e059a0, SKIP_LOGIC}, {MOD_MAIN_BASE + 0x34dd9e0, BANK_OPEN},
        {MOD_MAIN_BASE + 0x34de260, DEFER_RENDER}, {MOD_MAIN_BASE + 0x1234560, 0},
    };
    for (size_t i = 0; i < sizeof node / sizeof *node; i++)
        for (uint8_t own = 0; own < 4; own++) {   // the node's own flags: bit 0 skips, the rest pass through
            uint8_t obj[0x80] = {0};
            memcpy(obj + 0x60, &node[i].fn, 8), obj[0x7c] = own;
            Cpu c = {0};
            c.x[0] = (uint64_t)(uintptr_t)obj;
            host[1](&c);
            CHECK(c.x[8] == (own | ((phase & node[i].skipped_in) != 0)) && obj[0x7c] == own);
        }
    uint32_t mask[8] = {[4] = 0x5a};
    Cpu c = {0};
    c.x[0] = (uint64_t)(uintptr_t)mask;
    host[2](&c);
    CHECK(c.x[22] == (phase & DEFER_RENDER ? 0 : 0x5a));
    if (!(phase & SKIP_LOGIC)) ground_query(phase);
}

void gfx_replay_before_catchup(void) {   // after the prior present is known done, before the second step
    CHECK(waits == 1 && steps == 1);
    drains++;
}

uint64_t rt_call(Cpu *c, uint64_t fn, int n, ...) {
    (void)c;
    va_list a;
    va_start(a, n);
    uint64_t x0 = va_arg(a, uint64_t);
    va_end(a);
    if (fn == CALC) {
        CHECK(x0 == (uint64_t)(uintptr_t)fw && steps < MAX_N);
        CHECK(draw_only == (frame_n == 0));   // render jobs already run inside the step
        guest_step(calc_phase);
        if (steps < MAX_N) phases[steps++] = calc_phase;
        now_ns += 100000;
    } else {
        CHECK(fn == WAIT_EVENT && x0 == event);
        if (!waits++) wait_before = steps;
    }
    return 0;
}

static void start(const char *m, const char *l) {
    mode = m, limit = l, version++;
    draw_only = 0, calc_phase = 0, frame_n = -1, debt_ns = 0, report_ns = 0, consumed_event = 0;
    last_ns = 0, limit_read = 0, limit_hz = -2;
    frame_no = calc_total = last_calc_frame = gap_frame = 0;
    dead_skips = dead_skips_total = calc_id = stale_waits = early_waits = 0;
    now_ns += 3600000 * MS;
    vt[0xf0 / 8] = CALC, vt[0x120 / 8] = MOD_MAIN_BASE + 0x31b8eb0;
    fw[0] = (uint64_t)(uintptr_t)vt, job[3] = 0xCB;
    raiders_tick_init();
}

// The frame's step call, `gap` after the previous one. Returns n; a draw-only frame calls the step once without logic.
static int step(uint64_t gap) {
    static uint64_t base;
    if (!last_ns) base = now_ns;
    now_ns = base += gap;
    steps = waits = 0, wait_before = -1, event = (uint64_t)(uintptr_t)fw + 0x1e8;
    uint64_t id = raiders_tick_calc_id();
    Cpu c = {0};
    c.x[0] = (uint64_t)(uintptr_t)fw;
    host[0](&c);
    int n = frame_n;
    CHECK(steps == (n ? n : 1) && raiders_tick_calc_id() - id == (uint64_t)n && !calc_phase);
    if (!n) CHECK(phases[0] == SKIP_LOGIC);
    for (int i = 0; i < n; i++)   // render setup on the first step only, render jobs and finalization on the last only
        CHECK(phases[i] == ((i ? BANK_OPEN : 0u) | (i + 1 < n ? DEFER_RENDER : 0u)));
    return n;
}

// The post-draw job of the hand-off: 1 when the game callback runs.
static int hand_off(void) {
    Cpu c = {0};
    c.x[0] = (uint64_t)(uintptr_t)job;
    host[3](&c);
    CHECK(c.x[0] == 0 || c.x[0] == 0xCB);
    return c.x[0] != 0;
}

static void wait_event(uint64_t ev) {
    Cpu c = {0};
    c.x[0] = event = ev;
    int before = gpu_waits;
    host[4](&c);
    // The draw follows: with TOTK_LOGIC_OVERLAP the present left the wait for the GPU to this place, consumed event or not.
    CHECK(gpu_waits == before + 1 && gpu_wait_after == waits);
}

static uint32_t rnd(void) { static uint32_t s = 1; s ^= s << 13, s ^= s >> 17, s ^= s << 5; return s; }

// ---- the number of steps
static void test_rates(void) {
    // a steady rate at or above 15 fps gets 60 steps a second, within two steps at every point
    static const int rate[] = {15, 20, 24, 30, 40, 45, 50, 59, 60, 61, 75, 90, 120, 144, 165, 240, 360};
    for (size_t r = 0; r < sizeof rate / sizeof *rate; r++) {
        start("auto", "unlimited");
        uint64_t gap = 1000000000ull / rate[r], run = 0, calcs0 = 0;
        for (int i = 0; i < 8; i++) step(gap);
        int worst = 0;
        for (int i = 0; i < rate[r] * 20; i++) {
            calcs0 += (uint64_t)step(gap), run += gap;
            int err = abs((int)((int64_t)calcs0 - (int64_t)(run / PERIOD_NS)));
            if (err > worst) worst = err;
        }
        CHECK(worst <= 2);
        CHECK(calcs0 >= 1198 && calcs0 <= 1202);
    }
    // below 15 fps the cap holds and the game slows down; no debt is left to burst with afterwards
    start("auto", "unlimited");
    for (int i = 0; i < 8; i++) step(90 * MS);
    for (int i = 0; i < 40; i++) CHECK(step(90 * MS) == MAX_N);
    CHECK(step(16 * MS) <= 1);
}

static void test_jitter(void) {
    // frames of 3 to 36 ms: over the whole run and at every point in it the steps follow the clock
    start("auto", "unlimited");
    step(16 * MS);
    uint64_t run = 0;
    int64_t done = 0, worst = 0;
    for (int i = 0; i < 20000; i++) {
        uint64_t gap = 3 * MS + rnd() % (33 * MS);
        done += step(gap), run += gap;
        int64_t err = llabs(done - (int64_t)(run / PERIOD_NS));
        if (err > worst) worst = err;
    }
    CHECK(worst <= 2);
}

static void test_stalls(void) {
    // a single stall, and a pair of them, resume with one step
    start("auto", "display");
    for (int i = 0; i < 30; i++) step(8 * MS);
    CHECK(step(219 * MS) == 1);
    CHECK(step(72 * MS) == 1);
    for (int i = 0; i < 30; i++) CHECK(step(8 * MS) <= 1);
    CHECK(step(65 * MS) == 1);
    CHECK(step(8 * MS) <= 1);
    // sustained slow frames catch up from the third
    CHECK(step(66 * MS) == 1);
    CHECK(step(66 * MS) == 1);
    CHECK(step(66 * MS) == 4);
    CHECK(step(66 * MS) >= 3);
    // jitter around 50 ms does not start the guard again
    for (int i = 0; i < 40; i++) CHECK(step(i & 1 ? 53 * MS : 47 * MS) >= 2);
    // a pause drops the debt even at a sustained low rate
    CHECK(step(251 * MS) == 1);
    CHECK(step(5000 * MS) == 1);
}

static void test_limits(void) {
    // capped at 30 to 60 fps no frame goes without a step, however early it comes
    static const char *const caps[] = {"30", "40", "45", "60"};
    for (int k = 0; k < 4; k++) {
        start("auto", caps[k]);
        uint64_t period = 1000000000ull / (uint64_t)atoi(caps[k]);
        for (int i = 0; i < 2000; i++) CHECK(step(i % 50 == 49 ? 2 * MS : period) >= 1);
    }
    static const struct { const char *set; double hz; uint64_t ns; } want[] = {
        {"30", 360, 33333333}, {"60", 360, 16666667}, {"120", 60, 8333333}, {"360", 60, 2777778}, {"unlimited", 144, 0},
        {"display", 144, 6944444}, {"display", 0, 16666667}, {"display", 500, 2777778}, {"29", 144, 16666667},
        {"361", 144, 16666667}, {"nonsense", 144, 16666667},
    };
    for (size_t k = 0; k < sizeof want / sizeof *want; k++) {   // live: only the settings version moves
        limit = want[k].set, refresh = want[k].hz, version++;
        uint64_t ns = 1;
        CHECK(raiders_tick_period(&ns) == 1 && ns == want[k].ns);
    }
    refresh = 360;
}

static void test_forced(void) {
    static const struct { const char *mode; int n; } want[] = {{"once", 1}, {"2", 2}, {"3", 3}, {"4", 4}, {"9", 4}};
    for (size_t k = 0; k < sizeof want / sizeof *want; k++) {
        start(want[k].mode, "unlimited");
        for (int i = 0; i < 50; i++) {
            CHECK(step(i % 7 ? 5 * MS : 300 * MS) == want[k].n);
            CHECK(!waits && hand_off());   // the original present wait, and the callback after every frame
        }
    }
}

// ---- the present wait of a catch-up frame
static void test_wait(void) {
    uint64_t ev = (uint64_t)(uintptr_t)fw + 0x1e8;
    start("auto", "30");
    for (int i = 0; i < 4; i++) step(33333333);
    int before = drains;
    CHECK(step(33333333) == 2 && waits == 1 && wait_before == 1 && drains == before);
    thread = 8, wait_event(ev), thread = 7;
    CHECK(waits == 2);             // another thread's wait is its own
    wait_event(ev + 8);
    CHECK(waits == 3);             // so is another event's
    wait_event(ev);
    CHECK(waits == 3);             // the frame's own wait is the one consumed
    wait_event(ev);
    CHECK(waits == 4);             // once
    async_replay = 1;
    CHECK(step(33333333) == 2 && drains == before + 1);
    async_replay = 0;
    uint64_t stale = stale_waits;
    step(33333333);                // the wait left over from the last frame does not reach this one
    CHECK(stale_waits == stale + 1);
    CHECK(step(8 * MS) == 1);
    wait_event(ev);
    CHECK(waits == 1);
    vt[0x120 / 8] = 0;             // another framework class: hands off
    CHECK(step(39 * MS) >= 2 && waits == 0);
}

// ---- the ground query keeps answering at every frame rate, and after every change of rate
static void test_query(void) {
    static const int gap_us[] = {16667, 33333, 16667, 50000, 33333, 66667, 8333, 33333, 25000};
    memset(ring, 0, sizeof ring), ring_at = 0;
    start("auto", "unlimited");
    for (int round = 0; round < 40; round++)
        for (size_t k = 0; k < sizeof gap_us / sizeof *gap_us; k++) {
            answers = 0;
            int frames_n = 20 + (int)(rnd() % 7);   // an odd or even number of steps, so the turn of the rings changes
            for (int i = 0; i < frames_n; i++) step((uint64_t)gap_us[k] * 1000);
            CHECK(answers >= frames_n / 3);
        }
    for (int i = 0; i < 2; i++) CHECK(ring[i].n < 3);
    for (int n = 2; n <= MAX_N; n++) {
        char m[2] = {(char)('0' + n), 0};
        start(m, "unlimited");
        answers = 0;
        for (int i = 0; i < 100; i++) step(33333333);
        CHECK(answers >= 98);   // one a frame
    }
}

// ---- draw-only frames
static void test_draw_only(void) {
    start("auto", "unlimited");
    int none = 0, some = 0, log;
    for (int i = 0; i < 2000; i++) {
        int n = step(4 * MS + rnd() % (4 * MS));
        n ? some++ : none++;
        // the draw: a released command list is tolerated on this frame's game thread only
        CHECK(raiders_tick_dead_handle(&log) == !n);
        thread = 8;
        CHECK(raiders_tick_dead_handle(&log) == 0);
        thread = 7;
        CHECK(hand_off() == (n > 0));      // the callback belongs to a game step
        // The draw callback 0x34de360 can run the same job before it collects command lists, besides the hand-off, and
        // nothing releases the job graph before the next step: the frame's rules hold to its end.
        CHECK(raiders_tick_dead_handle(&log) == !n);
        if (!n) CHECK(!hand_off());
    }
    CHECK(none > 100 && some > 100);
    CHECK(dead_skips_total == 2 * (uint64_t)none);
    // once the game steps again nothing is tolerated
    while (!step(9 * MS)) {}
    CHECK(raiders_tick_dead_handle(&log) == 0 && hand_off());
}

int main(void) {
    test_rates();
    test_jitter();
    test_stalls();
    test_limits();
    test_forced();
    test_wait();
    test_query();
    test_draw_only();
    printf("raiders_tick: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
