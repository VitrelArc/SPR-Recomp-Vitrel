// The frame generation's pacing arithmetic (runtime/fg_pace.h) on a synthetic clock: no Vulkan, no game files.
#include <stdio.h>

#include "fg_pace.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

#define MS 1000000ll

// Feeds n jobs gap ns apart and returns the interval reached.
static int64_t run(int64_t interval, int64_t gap, int n) {
    for (int i = 0; i < n; i++) interval = fg_pace_interval(interval, gap);
    return interval;
}

int main(void) {
    // the first gap is taken as it is, and a steady rate stays where it is
    CHECK(fg_pace_interval(0, 16666667) == 16666667);
    for (int fps = 30; fps <= 60; fps += 15) {
        int64_t gap = 1000 * MS / fps, iv = run(0, gap, 200);
        CHECK(iv == gap);
        // the made frame and the game's frame are half an interval apart: shown evenly
        CHECK(fg_pace_due(5 * MS, iv) - 5 * MS == gap / 2);
    }
    // a change of rate is followed: from 60 fps to 30 fps within 1% after 40 jobs, without overshoot
    int64_t iv = run(run(0, 16666667, 50), 33333333, 40);
    CHECK(iv <= 33333333 && iv > 33000000);
    // gaps that alternate around a mean settle between them
    iv = 20 * MS;
    for (int i = 0; i < 200; i++) iv = fg_pace_interval(iv, i & 1 ? 28 * MS : 12 * MS);
    CHECK(iv > 12 * MS && iv < 28 * MS);
    // one gap counts as at least 1 ms and at most 50 ms
    CHECK(fg_pace_interval(0, MS / 2) == 1 * MS);
    CHECK(fg_pace_interval(0, 3 * MS) == 3 * MS);          // 333 fps is not taken for less
    CHECK(fg_pace_interval(0, 90 * MS) == 50 * MS);
    CHECK(fg_pace_interval(16 * MS, 90 * MS) == (16 * MS * 7 + 50 * MS) / 8);
    // a hitch is a gap over 100 ms, not one of exactly 100 ms
    CHECK(!fg_pace_hitch(100 * MS));
    CHECK(fg_pace_hitch(100 * MS + 1));
    CHECK(!fg_pace_hitch(33 * MS));
    // over refresh: 2 / interval above the display's refresh by more than 5%
    CHECK(!fg_pace_over_refresh(0, 60.0, 0));  // no interval yet
    CHECK(fg_pace_over_refresh(16666667, 60.0, 0));  // 60 fps on 60 Hz: 120 shown
    CHECK(!fg_pace_over_refresh(33333333, 60.0, 0));  // 30 fps on 60 Hz: exactly 60
    CHECK(!fg_pace_over_refresh(31746032, 60.0, 0));  // 63 shown: the 5% margin
    CHECK(fg_pace_over_refresh(31000000, 60.0, 0));  // 64.5 shown
    CHECK(!fg_pace_over_refresh(16666667, 120.0, 0));  // 60 fps on 120 Hz
    CHECK(fg_pace_over_refresh(16666667, 0.0, 0));  // unknown refresh counts as 60 Hz
    CHECK(!fg_pace_over_refresh(33333333, 0.0, 0));
    // with tearing only the game's own rate counts, with the same margin
    CHECK(!fg_pace_over_refresh(0, 60.0, 1));
    CHECK(!fg_pace_over_refresh(16666667, 60.0, 1));       // 60 fps on 60 Hz: 120 shown, torn
    CHECK(!fg_pace_over_refresh(4 * MS, 360.0, 1));        // 250 fps on 360 Hz: 500 shown
    CHECK(fg_pace_over_refresh(4 * MS, 360.0, 0));         // ... not without tearing
    CHECK(!fg_pace_over_refresh(2702703, 360.0, 1));       // 370 fps: the 5% margin
    CHECK(fg_pace_over_refresh(2500000, 360.0, 1));        // 400 fps
    CHECK(fg_pace_over_refresh(run(0, 900000, 50), 360.0, 1));   // a loading screen at 1100 fps
    CHECK(fg_pace_over_refresh(16 * MS, 0.0, 1) == 0 && fg_pace_over_refresh(15 * MS, 0.0, 1));   // unknown: 60 Hz
    // vsync (FIFO): 2x when the refresh is at least 2.1 times the game's rate
    CHECK(fg_pace_fifo_ok(16666667, 360.0));               // 60 fps on 360 Hz (this project's display)
    CHECK(fg_pace_fifo_ok(16666667, 144.0));               // 60 fps on 144 Hz
    CHECK(fg_pace_fifo_ok(16666667, 126.0));               // the line: 2.1 x 60
    CHECK(!fg_pace_fifo_ok(16666667, 120.0));              // 60 fps on 120 Hz: refused
    CHECK(!fg_pace_fifo_ok(16666667, 60.0));               // 60 fps on 60 Hz: refused (upstream's reason)
    CHECK(fg_pace_fifo_ok(33333333, 120.0));               // 30 fps on 120 Hz: 63 Hz needed
    CHECK(!fg_pace_fifo_ok(33333333, 60.0));               // 30 fps on 60 Hz: refused
    CHECK(fg_pace_fifo_ok(0, 360.0));                      // no interval yet counts as 60 fps
    CHECK(!fg_pace_fifo_ok(0, 120.0));
    CHECK(!fg_pace_fifo_ok(16666667, 0.0));                // unknown refresh counts as 60 Hz
    CHECK(fg_pace_fifo_ok(40 * MS, 0.0));                  // 25 fps fits 60 Hz
    CHECK(fg_pace_fifo_ok(4 * MS, 525.0) && !fg_pace_fifo_ok(4 * MS, 524.0));   // 250 fps
    // the rate the overlay names: just below it a frame is made, just above it none (vsync, mailbox, tearing)
    for (int mode = 0; mode < 3; mode++)
        for (double hz = 60; hz <= 360; hz += 12) {
            int fifo = mode == 1, tear = mode == 2;
            double max = fg_pace_max_fps(fifo, tear, hz);
            int64_t slower = (int64_t)(1e9 / (max * 0.999)), faster = (int64_t)(1e9 / (max * 1.001));
            CHECK(fifo ? fg_pace_fifo_ok(slower, hz) : !fg_pace_over_refresh(slower, hz, tear));
            CHECK(fifo ? !fg_pace_fifo_ok(faster, hz) : fg_pace_over_refresh(faster, hz, tear));
        }
    CHECK((int)fg_pace_max_fps(1, 0, 360.0) == 171 && (int)fg_pace_max_fps(0, 0, 360.0) == 189 && (int)fg_pace_max_fps(0, 1, 360.0) == 378);
    CHECK(fg_pace_max_fps(1, 0, 0.0) == fg_pace_max_fps(1, 0, 60.0));   // unknown refresh counts as 60 Hz
    // spacing buckets: 0.1 ms wide around interval / 2, both sides, the last one taking the rest
    CHECK(fg_pace_dev_bucket(8333333, 16666667) == 0);
    CHECK(fg_pace_dev_bucket(8333333 + 150000, 16666667) == 1);
    CHECK(fg_pace_dev_bucket(8333333 - 2050000, 16666667) == 20);
    CHECK(fg_pace_dev_bucket(8333333 + 500 * MS, 16666667) == FG_DEV_BUCKETS - 1);
    // the percentile: the upper edge of the bucket it falls in
    uint32_t hist[FG_DEV_BUCKETS] = {0};
    CHECK(fg_pace_dev_pct(hist, 99.0) == 0);               // nothing counted
    hist[0] = 99, hist[30] = 1;                            // 99 gaps within 0.1 ms, one 3 ms off
    CHECK(fg_pace_dev_pct(hist, 99.0) == 1 * FG_DEV_STEP);
    CHECK(fg_pace_dev_pct(hist, 100.0) == 31 * FG_DEV_STEP);
    hist[0] = 98, hist[30] = 2;                            // two in a hundred off: p99 is the 3 ms one
    CHECK(fg_pace_dev_pct(hist, 99.0) == 31 * FG_DEV_STEP);
    hist[0] = 0, hist[30] = 0, hist[FG_DEV_BUCKETS - 1] = 5;
    CHECK(fg_pace_dev_pct(hist, 99.0) == FG_DEV_BUCKETS * FG_DEV_STEP);
    printf("fg_pace: %d checks, %d failures\n", checks, fails);
    return fails != 0;
}
