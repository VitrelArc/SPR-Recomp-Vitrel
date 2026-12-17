// Splatoon Raiders fixed logic tick (TOTK_RAIDERS_TICK, off by default).
//
// Raiders steps its logic a fixed 1/60 s per frame, so below 60 fps the game
// runs slow. Lengthening the step breaks its per-frame physics (docs/raiders-plan.md, "Game speed below 60 fps"), so
// this runs the step itself more than once per shown frame instead. recomp/raiders_timing.py (set raiderstick) points
// the sead procFrame's calc call, vt[0xf0] of the framework, at patch page +0x10; calc_frame below is that call. It runs
// the game's own vt[0xf0] n times, then procFrame waits and draws once as before.
//
// TOTK_RAIDERS_TICK (read once at start; the patch set switch is the same key, so unset or 0 leaves the original code):
//   0 / unset  off
//   2, 3, 4    forced: n calcs every frame (a test: at 30 fps, 2 gives 60 calcs a second)
//   once       the hook with one calc a frame: the baseline for TOTK_RAIDERS_TICK_SLOW comparisons
//   1 / auto   catch-up: n = 1 + the whole 1/60 s periods the frames are behind, rounded, at most 4; a frame gap over
//              0.25 s (loading) forgets the debt instead of catching it up
// TOTK_RAIDERS_TICK_SLOW=<ms>: test only, sleeps that long before the calcs of every frame, so an unattended run can
// see a game that cannot hold 60 (17 gives about 30 fps; TOTK_FPS_LIMIT does not slow Raiders, which has no realtime
// set). Every 5 s a `tick:` line gives calcs and frames per second and the n histogram.
//
// Each calc is the framework's own vt[0xf0] (0x11c0cc0 on 65536), which reads and resets fw+0x34c (the game's one-calc
// "speed N" path, never seen above 1, and not used here). Input is sampled inside every calc, so
// the extra calcs of a frame read the same pad state; the step float stays the game's 60 / rate.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "dispatch.h"
#include "host.h"
#include "layout.h"
#include "nvn_api.h"
#include "platform/platform.h"

#define PERIOD_NS 16666667ull   // one 60 Hz tick
#define GAP_NS 250000000ull     // longer frames are a load or a pause: no catch-up
#define MAX_N 4
#define REPORT_NS 5000000000ull

// On 65536 the MethodTree brackets the sequencer with render setup and finalization. Open the command
// bank on the first calc, then run render jobs and close it on the last. Reopening it discards one-shot
// work (including the color LUT). Deferring setup until the last calc also loses the water passes.
// Workers execute the jobs, so they must see the same phase as the game thread.
enum { DEFER_RENDER = 1, BANK_OPEN = 2 };
static unsigned calc_phase;

// Replace ldrb w8, [x0, #0x7c] in the node dispatcher. Bit 0 skips only the delegate, leaving child
// traversal and the game's pause state intact. The direct member function is at node + 0x60.
static void node_flags(Cpu *c) {
    uintptr_t node = c->x[0];
    c->x[8] = *(const uint8_t *)(node + 0x7c);
    unsigned phase = __atomic_load_n(&calc_phase, __ATOMIC_ACQUIRE);
    if (!phase || (c->x[8] & 1)) return;
    uint64_t fn = *(const uint64_t *)(node + 0x60);
    if ((fn == MOD_MAIN_BASE + 0x34dd9e0 && (phase & BANK_OPEN)) ||
        (fn == MOD_MAIN_BASE + 0x34de260 && (phase & DEFER_RENDER)))
        c->x[8] |= 1;
}

// Replace ldr w22, [x0, #0x10] in the render worker. A zero mask takes the job's normal empty exit.
// Keep scheduling and completion intact. Running the body without fresh setup can block in 337cc60.
static void job_flags(Cpu *c) {
    unsigned phase = __atomic_load_n(&calc_phase, __ATOMIC_ACQUIRE);
    c->x[22] = phase & DEFER_RENDER ? 0 : *(const uint32_t *)(c->x[0] + 0x10);
}

static int forced;          // 1..4: n every frame; 0: catch-up
static uint32_t slow_ms;    // TOTK_RAIDERS_TICK_SLOW
static uint64_t last_ns, report_ns, report_frames0;
static int64_t debt_ns;     // wall time owed beyond the calcs run, within about +-half a period
static uint64_t hist[MAX_N + 1], calcs, frames, speed_n_seen;

static int frame_calcs(uint64_t now) {
    if (forced) return forced;
    if (!last_ns || now - last_ns > GAP_NS) {
        debt_ns = 0;
        return 1;
    }
    int64_t owed = debt_ns + (int64_t)(now - last_ns);
    int64_t n = (owed + (int64_t)PERIOD_NS / 2) / (int64_t)PERIOD_NS;   // rounded: 30 fps gives 2 every frame, not 1,2,2,..
    if (n < 1) n = 1;
    if (n > MAX_N) {
        debt_ns = 0;   // past the cap the game slows down rather than bursting later
        return MAX_N;
    }
    debt_ns = owed - n * (int64_t)PERIOD_NS;
    return (int)n;
}

static void report(uint64_t now) {
    if (!report_ns) {
        report_ns = now;
        report_frames0 = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
        return;
    }
    if (now - report_ns < REPORT_NS) return;
    double s = (double)(now - report_ns) / 1e9;
    uint64_t shown = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    rt_log("tick: %.1f s: calc %llu (%.1f/s), procFrame %llu (%.1f/s), presents %.1f/s; n 1:%llu 2:%llu 3:%llu 4:%llu; "
           "fw+0x34c above 1: %llu",
           s, (unsigned long long)calcs, calcs / s, (unsigned long long)frames, frames / s,
           (double)(shown - report_frames0) / s, (unsigned long long)hist[1], (unsigned long long)hist[2],
           (unsigned long long)hist[3], (unsigned long long)hist[4], (unsigned long long)speed_n_seen);
    memset(hist, 0, sizeof hist);
    calcs = frames = 0;
    report_ns = now;
    report_frames0 = shown;
}

// x0 = the framework (procFrame's x19). Runs on the game thread only, once per frame.
static void calc_frame(Cpu *c) {
    uint64_t fw = c->x[0];
    uint64_t calc = *(const uint64_t *)(uintptr_t)(*(const uint64_t *)(uintptr_t)fw + 0xf0);
    if (slow_ms) plat_sleep_ms(slow_ms);
    uint64_t now = plat_now_ns();
    int n = frame_calcs(now);
    last_ns = now;
    for (int i = 0; i < n; i++) {
        uint32_t speed_n = *(const volatile uint32_t *)(uintptr_t)(fw + 0x34c);
        if (speed_n > 1 && speed_n_seen++ < 8)
            rt_log("tick: fw+0x34c = %u before calc %d of a frame", speed_n, i + 1);
        unsigned phase = (i ? BANK_OPEN : 0) | (i + 1 < n ? DEFER_RENDER : 0);
        __atomic_store_n(&calc_phase, phase, __ATOMIC_RELEASE);
        rt_call(c, calc, 1, fw);
    }
    __atomic_store_n(&calc_phase, 0, __ATOMIC_RELEASE);
    hist[n]++;
    calcs += (uint64_t)n;
    frames++;
    report(now);
}

void raiders_tick_init(void) {
    if (!rt_patch_enabled(rt_patch_set("raiderstick"))) return;
    const char *v = cfg_get("TOTK_RAIDERS_TICK");
    int n = v ? atoi(v) : 0;
    forced = v && !strcmp(v, "once") ? 1 : n >= 2 ? (n > MAX_N ? MAX_N : n) : 0;
    const char *slow = cfg_get("TOTK_RAIDERS_TICK_SLOW");
    slow_ms = slow ? (uint32_t)strtoul(slow, NULL, 10) : 0;
    uint64_t page = (uint64_t)(uintptr_t)rt_patch_page();
    rt_register_host(page + 0x10, calc_frame);
    rt_register_host(page + 0x20, node_flags);
    rt_register_host(page + 0x30, job_flags);
    if (forced) rt_log("tick: Raiders fixed tick on, %d calcs every frame (forced)%s", forced, slow_ms ? ", slow test" : "");
    else rt_log("tick: Raiders fixed tick on, catch-up to 60 calcs a second, at most %d a frame%s", MAX_N,
                slow_ms ? ", slow test" : "");
    if (slow_ms) rt_log("tick: TOTK_RAIDERS_TICK_SLOW: %u ms before every frame's calcs", slow_ms);
}
