// Splatoon Raiders fixed logic tick (TOTK_RAIDERS_TICK, automatic unless disabled).
//
// Raiders steps its logic a fixed 1/60 s per frame, so below 60 fps the game
// runs slow. Lengthening the step breaks its per-frame physics (docs/raiders-plan.md, "Game speed below 60 fps"), so
// this runs the step itself more than once per shown frame instead. recomp/raiders_timing.py (set raiderstick) points
// the sead procFrame's calc call, vt[0xf0] of the framework, at patch page +0x340; calc_frame below is that call. It runs
// the game's own vt[0xf0] n times, then procFrame waits and draws once as before.
//
// TOTK_RAIDERS_TICK (read once at start; the patch set switch is the same key, 0 leaves the original code):
//   0          off (also off, false, no)
//   2, 3, 4    forced: n calcs every frame (a test: at 30 fps, 2 gives 60 calcs a second)
//   once       the hook with one calc a frame: the baseline for TOTK_RAIDERS_TICK_SLOW comparisons
//   1 / auto   default catch-up: target 60 calcs a second, at most 4 per frame. Above 60 fps some frames get n = 0
//              (draw-only, below). Resume with a single step after an isolated stall or a pair of slow frames.
// TOTK_RAIDERS_TICK_SLOW=<ms>: test only, sleeps that long before the calcs of every frame, so an unattended run can
// see a game that cannot hold 60 (17 gives about 30 fps). Every 5 s a `tick:` line gives calcs and frames per second
// and the n histogram.
//
// TOTK_FPS_LIMIT (live) sets the pacer while the tick is on (raiders_tick_period, called from nvn_api_obj.c
// present_period); with the tick off the pacer keeps the game's own interval, 60 fps. In catch-up the game keeps 60
// calcs a second at any limit. once and forced make n calcs every frame at any limit, so TOTK_RAIDERS_TICK=once with
// TOTK_FPS_LIMIT=unlimited measures the frame rate with a calc in every frame, the game running fps/60 times too fast.
//
// A draw-only frame (n = 0, 65536) renders the current state again. Neither "no calc" nor "calc without the
// game sequencer" survives alone: the draw hand-off vt[0x110] (0x31b9ac0) runs a post-draw render job, 0x34e07b0 ->
// 0x34e8f60 -> the game callback 0x3e066a0, which rebuilds a job graph it shares with the sequencer 0x3e059a0 (graph at
// obj+0x2c8, state word obj+0xb30) and crashed in 0x363d720 when it ran without a sequencer step. So the frame runs the
// calc with only the sequencer delegate skipped (render setup, jobs and finalization run, SKIP_LOGIC) and the hand-off
// skips the callback (post_draw_obj): both game-side steps then run once per calc. Such a frame still renders beside a
// game job graph the callback left parked until the next step, so it can meet a command list the game is re-recording;
// it then goes without that list instead of failing (raiders_tick_dead_handle).
//
// Each calc is the framework's own vt[0xf0] (0x11c0cc0 on 65536), which reads and resets fw+0x34c (the game's one-calc
// "speed N" path, never seen above 1, and not used here). Input is sampled inside every calc, so
// the extra calcs of a frame read the same pad state; the step float stays the game's 60 / rate.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "dispatch.h"
#include "gfx.h"
#include "host.h"
#include "layout.h"
#include "nvn_api.h"
#include "platform/platform.h"

#define PERIOD_NS 16666667ull   // one 60 Hz tick
#define MAX_N 4
#define STALL_NS 50000000ull    // three ticks, below the observed 71 ms loading stalls
#define GAP_NS 250000000ull     // longer gaps are pauses even at sustained low frame rates
#define REPORT_NS 5000000000ull

// On 65536 the MethodTree brackets the sequencer with render setup and finalization. Open the command
// bank on the first calc, then run render jobs and close it on the last. Reopening it discards one-shot
// work (including the color LUT). Deferring setup until the last calc also loses the water passes.
// Workers execute the jobs, so they must see the same phase as the game thread.
enum { DEFER_RENDER = 1, BANK_OPEN = 2, SKIP_LOGIC = 4 };
static unsigned calc_phase;

// Replace ldrb w8, [x0, #0x7c] in the node dispatcher. Bit 0 skips only the delegate, leaving child
// traversal and the game's pause state intact. The direct member function is at node + 0x60.
static void node_flags(Cpu *c) {
    uintptr_t node = c->x[0];
    c->x[8] = *(const uint8_t *)(node + 0x7c);
    unsigned phase = __atomic_load_n(&calc_phase, __ATOMIC_ACQUIRE);
    if (!phase || (c->x[8] & 1)) return;
    uint64_t fn = *(const uint64_t *)(node + 0x60);
    if ((fn == MOD_MAIN_BASE + 0x3e059a0 && (phase & SKIP_LOGIC)) ||
        (fn == MOD_MAIN_BASE + 0x34dd9e0 && (phase & BANK_OPEN)) ||
        (fn == MOD_MAIN_BASE + 0x34de260 && (phase & DEFER_RENDER)))
        c->x[8] |= 1;
}

// Replace ldr w22, [x0, #0x10] in the render worker. A zero mask takes the job's normal empty exit.
// Keep scheduling and completion intact. Running the body without fresh setup can block in 337cc60.
static void job_flags(Cpu *c) {
    unsigned phase = __atomic_load_n(&calc_phase, __ATOMIC_ACQUIRE);
    c->x[22] = phase & DEFER_RENDER ? 0 : *(const uint32_t *)(c->x[0] + 0x10);
}

// Replace ldr w8, [x0, #0x40] in the acquire of a GPU counter query, 0x11cb530: the count of free queries in the ring.
// Zero takes the routine's own "none free" exit, and every caller then draws without counting. The jobs of a deferred
// step still record, but nothing submits what they record, so a query taken there is never reported. The reader
// 0x11cb3c0 takes reports in order, so that query then holds up its ring of three for good. The game asks for the ink
// under the player this way each step (0x2afe3e0 reads the last answer, 0x2b15ce0 records the next request) with two
// rings by turns: one lost query in each left the last answer standing, on the ink or off it, wherever the player went.
static void query_free(Cpu *c) {
    unsigned phase = __atomic_load_n(&calc_phase, __ATOMIC_ACQUIRE);
    c->x[8] = phase & DEFER_RENDER ? 0 : *(const uint32_t *)(c->x[0] + 0x40);
}

static int draw_only;       // this frame ran no game step: the hand-off skips the post-draw game callback

// Replace ldr x0, [x0, #0x18] in the post-draw render job 0x34e8f60, which the draw hand-off vt[0x110] runs. Zero takes
// the job's own "no callback" exit. The callback (0x3e066a0 on 65536) runs a game job graph that shares its graph
// object and a state word (+0xb30) with the game sequencer, so it must run once per game step, not once per frame.
// The flag stays set until the next frame's calc: the job graph is parked until then (raiders_tick_dead_handle).
static void post_draw_obj(Cpu *c) {
    c->x[0] = __atomic_load_n(&draw_only, __ATOMIC_ACQUIRE) ? 0 : *(const uint64_t *)(uintptr_t)(c->x[0] + 0x18);
}

static int tick_on;         // the patch set is on: calc_frame runs and the pacer follows the frame limit
static int forced;          // 1..4: n every frame; 0: catch-up
static uint32_t slow_ms;    // TOTK_RAIDERS_TICK_SLOW
static uint64_t last_ns, report_ns, report_frames0;
static int64_t debt_ns;     // wall time owed beyond the calcs run, within about +-half a period
static uint64_t hist[MAX_N + 1], calcs, frames, speed_n_seen;
static uint64_t step_ns, wait_ns;   // since the last report: inside the calcs, and in the wait before a frame's second one
// For raiders_tick_fatal_note: the frame in progress on the game thread.
static _Atomic uint64_t frame_no, calc_total, last_calc_frame, gap_frame;
static uint64_t dead_skips, dead_skips_total;   // raiders_tick_dead_handle (any thread)
// Guest calcs started so far; counts up before each calc runs (draw-only frames do not count).
static volatile uint64_t calc_id;

uint64_t raiders_tick_calc_id(void) { return tick_on ? __atomic_load_n(&calc_id, __ATOMIC_ACQUIRE) : UINT64_MAX; }
static _Atomic int frame_n = -1;
static _Atomic uint32_t game_tid;

// TOTK_FPS_LIMIT, read live: 30..360, display (the monitor's refresh rate) or unlimited, as frame_rate.c parses it for
// the real-time step, which Raiders does not use.
#define LIMIT_NONE (-1)
static _Atomic int limit_hz = -2;       // 0: display; LIMIT_NONE: unlimited; -2 before the first read
static _Atomic uint64_t limit_period;  // published by the pacer for the game thread and overlay
static unsigned limit_version;
static int limit_read;

static void limit_live(void) {
    unsigned v = cfg_version();
    if (__atomic_load_n(&limit_read, __ATOMIC_ACQUIRE) && v == __atomic_load_n(&limit_version, __ATOMIC_RELAXED)) return;
    __atomic_store_n(&limit_version, v, __ATOMIC_RELAXED);
    __atomic_store_n(&limit_read, 1, __ATOMIC_RELEASE);
    const char *e = cfg_value("TOTK_FPS_LIMIT");
    const char *set = cfg_get("TOTK_FPS_LIMIT");
    const char *legacy = cfg_get("TOTK_FPS60");
    if ((!set || !*set) && legacy && !strcmp(legacy, "0")) e = "30";
    int hz = 60;
    if (e && !strcmp(e, "display")) hz = 0;
    else if (e && !strcmp(e, "unlimited")) hz = LIMIT_NONE;
    else if (e && *e) {
        char *end;
        long n = strtol(e, &end, 10);
        if (!*end && n >= 30 && n <= 360) hz = (int)n;
    }
    if (hz == limit_hz) return;
    limit_hz = hz;
    const char *what = forced ? "the game runs fps/60 times too fast above 60" : "game speed stays 60 calcs a second";
    if (hz == LIMIT_NONE) rt_log("tick: frame limit none (unlimited); %s", what);
    else if (hz) rt_log("tick: frame limit %d fps%s%s", hz, hz > 60 ? "; " : "", hz > 60 ? what : "");
    else rt_log("tick: frame limit at the monitor's refresh rate; %s", what);
}

// nvn_api_obj.c present_period: 1 with the tick on, *ns = the shortest frame (0: present at once); 0 with it off, and
// the pacer keeps the game's interval.
int raiders_tick_period(uint64_t *ns) {
    if (!tick_on) return 0;
    limit_live();
    uint64_t p = 0;
    if (limit_hz != LIMIT_NONE) {
        double hz = limit_hz > 0 ? limit_hz : gfx_window_refresh_hz();
        if (hz < 30) hz = 60;   // display rate not measured yet
        if (hz > 360) hz = 360;
        p = (uint64_t)(1e9 / hz + 0.5);
    }
    limit_period = p;
    *ns = p;
    return 1;
}

int raiders_tick_active(void) { return tick_on; }

double raiders_tick_limit_hz(void) {
    uint64_t ns = limit_period;
    return ns ? 1e9 / ns : 0;
}

static int frame_calcs(uint64_t now) {
    static unsigned slow_frames;
    if (forced) return forced;
    uint64_t elapsed = now - last_ns;
    // Loading can stall twice in succession (219 ms then 72 ms). Avoid a burst on either
    // frame, but restore normal catch-up from the third slow frame at sustained low FPS.
    int reset = !last_ns || elapsed > GAP_NS;
    // Count near-threshold frames too, so jitter around 20 FPS cannot repeatedly restart the guard.
    if (reset || elapsed < 40000000ull) slow_frames = 0;
    else if (slow_frames < 2) {
        slow_frames++;
        reset = elapsed >= STALL_NS;
    }
    if (reset) {
        gap_frame = frame_no;
        debt_ns = 0;
        return 1;
    }
    int64_t owed = debt_ns + (int64_t)elapsed;
    // Rounded: 30 fps gives 2 every frame, not 1,2,2,... Above 60 fps it gives 0 on some frames: a frame that renders
    // the current state again (calc_frame).
    int64_t n = (owed + (int64_t)PERIOD_NS / 2) / (int64_t)PERIOD_NS;
    // A short present after a hitch must not park the sequencer at a 30-60 Hz cap.
    // Keep fractional timing error, but never carry a backlog of early frames.
    if (n < 1 && limit_period >= PERIOD_NS) {
        debt_ns = owed > 0 ? owed - (int64_t)PERIOD_NS : -(int64_t)PERIOD_NS;
        return 1;
    }
    if (n < 0) n = 0;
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
    rt_log("tick: %.1f s: calc %llu (%.1f/s), procFrame %llu (%.1f/s), presents %.1f/s; "
           "n 0:%llu 1:%llu 2:%llu 3:%llu 4:%llu; fw+0x34c above 1: %llu; dead command handles skipped %llu",
           s, (unsigned long long)calcs, calcs / s, (unsigned long long)frames, frames / s,
           (double)(shown - report_frames0) / s, (unsigned long long)hist[0], (unsigned long long)hist[1],
           (unsigned long long)hist[2], (unsigned long long)hist[3], (unsigned long long)hist[4],
           (unsigned long long)speed_n_seen, (unsigned long long)__atomic_exchange_n(&dead_skips, 0, __ATOMIC_RELAXED));
    // What a slow frame is made of. Catch-up settles where rest + n * step = n * 16.7 ms, so a step near 16.7 ms lets a
    // small extra cost take several steps a frame.
    if (calcs && frames)
        rt_log("tick: a step takes %.2f ms; per frame: %.2f ms in steps, %.2f ms waiting before the second, %.2f ms for the rest",
               (double)step_ns / 1e6 / (double)calcs, (double)step_ns / 1e6 / (double)frames, (double)wait_ns / 1e6 / (double)frames,
               ((double)(now - report_ns) - (double)step_ns - (double)wait_ns) / 1e6 / (double)frames);
    step_ns = wait_ns = 0;
    memset(hist, 0, sizeof hist);
    calcs = frames = 0;
    report_ns = now;
    report_frames0 = shown;
}

// The normal frame waits once for the prior present after calc. A second calc can reuse
// its uniform buffers, so consume that same event early and skip only the matching wait.
// Leave the rest of the original texture acquisition path in its usual place.
static uint64_t consumed_event, early_waits, stale_waits;
#define WAIT_EVENT (MOD_MAIN_BASE + 0x3f4f1a0)

static void present_wait(Cpu *c) {
    uint64_t ev = c->x[0];
    if (ev && plat_thread_id() == game_tid &&
        __atomic_compare_exchange_n(&consumed_event, &ev, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        nvn_present_wait_now();
        return;
    }
    rt_call(c, WAIT_EVENT, 1, c->x[0]);
    nvn_present_wait_now();   // TOTK_LOGIC_OVERLAP: the present did not wait for the GPU
}

// x0 = the framework (procFrame's x19). Runs on the game thread only, once per frame.
static void calc_frame(Cpu *c) {
    uint64_t fw = c->x[0];
    uint64_t calc = *(const uint64_t *)(uintptr_t)(*(const uint64_t *)(uintptr_t)fw + 0xf0);
    if (slow_ms) plat_sleep_ms(slow_ms);
    uint64_t now = plat_now_ns();
    frame_no++;
    game_tid = plat_thread_id();
    uint64_t stale = __atomic_exchange_n(&consumed_event, 0, __ATOMIC_ACQ_REL);
    if (stale && stale_waits++ < 8)
        rt_log("tick: stale consumed present event %#llx cleared on procFrame %llu",
               (unsigned long long)stale, (unsigned long long)frame_no);
    int n = frame_calcs(now);
    last_ns = now;
    frame_n = n;
    __atomic_store_n(&draw_only, n == 0, __ATOMIC_RELEASE);
    if (!n) {
        // No game step this frame: render setup, jobs and finalization run on the current state, without the game
        // sequencer; the hand-off then skips the post-draw game callback (post_draw_obj).
        __atomic_store_n(&calc_phase, SKIP_LOGIC, __ATOMIC_RELEASE);
        rt_call(c, calc, 1, fw);
    }
    for (int i = 0; i < n; i++) {
        // Catch-up only: forced test modes keep the original order. With TOTK_RAIDERS_TICK=2 the early wait hung at
        // boot (procFrame 17, the game thread waiting on a job event inside calc), which the original order does not.
        if (i == 1 && !forced && *(const uint64_t *)(uintptr_t)(*(const uint64_t *)(uintptr_t)fw + 0x120) == MOD_MAIN_BASE + 0x31b8eb0) {
            uint64_t event = fw + 0x1e8, w0 = plat_now_ns();
            rt_call(c, WAIT_EVENT, 1, event);
            __atomic_store_n(&consumed_event, event, __ATOMIC_RELEASE);
            // Asynchronous submissions take their snapshots on the replay worker.
            if (gfx_replay_async()) gfx_replay_before_catchup();
            wait_ns += plat_now_ns() - w0;
            if (++early_waits == 1) rt_log("tick: prior present synchronized before catch-up on frame %llu",
                                         (unsigned long long)frame_no);
        }
        uint32_t speed_n = *(const volatile uint32_t *)(uintptr_t)(fw + 0x34c);
        if (speed_n > 1 && speed_n_seen++ < 8)
            rt_log("tick: fw+0x34c = %u before calc %d of a frame", speed_n, i + 1);
        unsigned phase = (i ? BANK_OPEN : 0) | (i + 1 < n ? DEFER_RENDER : 0);
        __atomic_store_n(&calc_phase, phase, __ATOMIC_RELEASE);
        __atomic_add_fetch(&calc_id, 1, __ATOMIC_RELEASE);
        uint64_t s0 = plat_now_ns();
        rt_call(c, calc, 1, fw);
        step_ns += plat_now_ns() - s0;
    }
    __atomic_store_n(&calc_phase, 0, __ATOMIC_RELEASE);
    if (n) last_calc_frame = frame_no, calc_total += (uint64_t)n;
    hist[n]++;
    calcs += (uint64_t)n;
    frames++;
    report(now);
}

// A command handle that is no longer live, met by CallCommands or CopyCommands (nvn_api_cmd.c copy_touch). In a
// draw-only frame the frame goes without that list (returns 1, counted in the tick: line); anywhere else it stays fatal.
// Why it can happen: the post-draw game callback kicks a job graph that does part of its work and then waits for the
// next game step's "step started" event ([main+0x4e22198]+0x168; the callback clears it at 0x3e06770, the graph's job
// waits at 0x3d22078, the sequencer signals it at 0x3e059dc and waits for the graph before logic and render). On the
// title scene of 65536 the graph is pending after every calc. Draw-only frames skip the sequencer, so their render jobs
// and draw run beside the parked graph, and the draw callback 0x34de360 -> 0x32dbf90 -> 0x32d62e0 collects command
// list handles (handle at list+0x50, "valid" bit 0 at list+0x58). Between a list's begin (0x322d070: it re-adds the
// list's own control memory, which retires the old handle, and keeps bit 0 set) and its end (0x322d260), that handle is
// released. Finishing the graph on a draw-only frame (signal the event, wait for its queue) lost most of the 3D (about
// 224 draws a frame instead of 1170); waiting without the signal hung; running the callback just before the next calc
// instead of after the draw gave shadow flicker and ghosting in motion. Which list it was is in the first skips' log.
int raiders_tick_dead_handle(int *log) {
    if (!tick_on || !__atomic_load_n(&draw_only, __ATOMIC_ACQUIRE) || plat_thread_id() != game_tid) return 0;
    __atomic_fetch_add(&dead_skips, 1, __ATOMIC_RELAXED);
    uint64_t total = __atomic_add_fetch(&dead_skips_total, 1, __ATOMIC_RELAXED);
    *log = total <= 8;
    if (*log)
        rt_log("tick: a draw-only frame (procFrame %llu) skips a command list whose handle is no longer live (%llu so "
               "far); its guest frames follow", (unsigned long long)frame_no, (unsigned long long)total);
    return 1;
}

// Called just before a fatal that a frame without a game step could cause (nvn_api_cmd.c, a dead command handle), so
// the log says whether the failing frame was draw-only. Atomic samples, not a single coherent snapshot.
void raiders_tick_fatal_note(void) {
    if (!tick_on) return;
    rt_log("tick: at this fatal: procFrame %llu (%s, n %d), calc phase %#x, on %s thread; last calc in procFrame %llu, "
           "%llu calcs in all; last tick reset at procFrame %llu; mode %s, frame limit %d",
           (unsigned long long)frame_no, __atomic_load_n(&draw_only, __ATOMIC_ACQUIRE) ? "draw-only" : "with calcs",
           frame_n, __atomic_load_n(&calc_phase, __ATOMIC_ACQUIRE), plat_thread_id() == game_tid ? "the game" : "another",
           (unsigned long long)last_calc_frame, (unsigned long long)calc_total, (unsigned long long)gap_frame,
           forced ? "forced/once" : "auto", limit_hz);
}

void raiders_tick_init(void) {
    if (!rt_patch_enabled(rt_patch_set("raiderstick"))) return;
    tick_on = 1;
    const char *v = cfg_value("TOTK_RAIDERS_TICK");
    int n = atoi(v);
    forced = !strcmp(v, "once") ? 1 : n >= 2 ? (n > MAX_N ? MAX_N : n) : 0;
    const char *slow = cfg_get("TOTK_RAIDERS_TICK_SLOW");
    slow_ms = slow ? (uint32_t)strtoul(slow, NULL, 10) : 0;
    uint64_t initial_period;
    raiders_tick_period(&initial_period);
    uint64_t page = (uint64_t)(uintptr_t)rt_patch_page();
    rt_register_host(page + 0x340, calc_frame);
    rt_register_host(page + 0x350, node_flags);
    rt_register_host(page + 0x360, job_flags);
    rt_register_host(page + 0x370, post_draw_obj);
    rt_register_host(page + 0x380, present_wait);
    rt_register_host(page + 0x390, query_free);
    if (forced) rt_log("tick: Raiders fixed tick on, %d calcs every frame (forced)%s", forced, slow_ms ? ", slow test" : "");
    else rt_log("tick: Raiders fixed tick on, catch-up to 60 calcs a second, at most %d a frame%s", MAX_N,
                slow_ms ? ", slow test" : "");
    if (slow_ms) rt_log("tick: TOTK_RAIDERS_TICK_SLOW: %u ms before every frame's calcs", slow_ms);
}
