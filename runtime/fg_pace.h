// Pacing arithmetic of the frame generation (vk_framegen.c), kept free of Vulkan and of clocks so a test can drive it with
// a synthetic one. Times are nanoseconds. From Hookshot gpu/vk/vk_framegen.cpp (display_main: the interval average and
// the 100 ms rule), https://github.com/NotRexed/Hookshot @ fab8cb37641714bd839ae83c2a7bc582bedc4d70, GPL-3.0.
#pragma once
#include <stdint.h>

#define FG_HITCH_NS 100000000ll   // a gap between two jobs over this is a hitch: no made frame, the history starts again

// Whether the gap since the previous job is a hitch (loading, a pause): nothing to blend across it.
static inline int fg_pace_hitch(int64_t gap) { return gap > FG_HITCH_NS; }

// The game's frame interval, an exponential average of the gaps between jobs: I = (7 I + clamp(gap, 1 ms, 50 ms)) / 8,
// and the first gap as it is. interval 0 means none yet; call it only with a gap that is not a hitch.
static inline int64_t fg_pace_interval(int64_t interval, int64_t gap) {
    int64_t g = gap < 1000000 ? 1000000 : gap > 50000000 ? 50000000 : gap;
    return interval ? (interval * 7 + g) / 8 : g;
}

// When the game's own frame is due once the made frame went out at made_at: half an interval later, so the two are
// evenly spaced and the real frame is shown at the game's pace.
static inline int64_t fg_pace_due(int64_t made_at, int64_t interval) { return made_at + interval / 2; }

// Whether the display is too slow for 2x: the shown rate 2 / interval exceeds the display's refresh by more than 5%, so
// the made frames could not all be shown. With tearing (the immediate mode) no present waits and each frame gets its part
// of the screen, so there only the game's own rate counts: once it exceeds the refresh, every refresh has a real frame
// of its own and a made one only costs time. refresh_hz <= 0 (unknown) counts as 60 Hz; interval <= 0 (none yet) is not over.
static inline int fg_pace_over_refresh(int64_t interval, double refresh_hz, int tearing) {
    if (interval <= 0) return 0;
    if (refresh_hz <= 0) refresh_hz = 60.0;
    return (tearing ? 1e9 : 2e9) / (double)interval > refresh_hz * 1.05;
}

// Whether vsync (FIFO, and FIFO relaxed, which vk_present.c gives in place of a missing mailbox) leaves room for 2x: the
// display's refresh is at least FG_FIFO_ROOM times the game's rate. Each present then waits at most one refresh period,
// so the made frame and the game's both get a vblank of their own within the game's interval and the present thread
// never falls a game frame behind. Below that the two presents of a job would block it and halve the game's rate.
// interval <= 0 (none yet) counts as 60 fps; refresh_hz <= 0 (unknown) counts as 60 Hz.
#define FG_FIFO_ROOM 2.1
static inline int fg_pace_fifo_ok(int64_t interval, double refresh_hz) {
    if (interval <= 0) interval = 16666667;
    if (refresh_hz <= 0) refresh_hz = 60.0;
    return refresh_hz * (double)interval >= FG_FIFO_ROOM * 1e9;
}

// The game's highest rate with 2x under each of the rules above, for the overlay's "paused" line.
static inline double fg_pace_max_fps(int fifo, int tearing, double refresh_hz) {
    if (refresh_hz <= 0) refresh_hz = 60.0;
    return fifo ? refresh_hz / FG_FIFO_ROOM : tearing ? refresh_hz * 1.05 : refresh_hz * 1.05 / 2;
}

// The spread of the shown frames' spacing (the fg: 5 s line): each flip-to-flip gap's distance from interval / 2 goes
// into one of FG_DEV_BUCKETS buckets FG_DEV_STEP wide, the last one taking everything above.
#define FG_DEV_BUCKETS 201
#define FG_DEV_STEP 100000ll   // 0.1 ms
static inline int fg_pace_dev_bucket(int64_t gap, int64_t interval) {
    int64_t d = gap - interval / 2;
    if (d < 0) d = -d;
    d /= FG_DEV_STEP;
    return d >= FG_DEV_BUCKETS - 1 ? FG_DEV_BUCKETS - 1 : (int)d;
}

// The deviation that pct percent of the gaps counted in hist stay under: the upper edge of the bucket the pct-th
// percentile falls in, in ns (FG_DEV_BUCKETS * FG_DEV_STEP: over the range). 0 when nothing was counted.
static inline int64_t fg_pace_dev_pct(const uint32_t *hist, double pct) {
    uint64_t n = 0, acc = 0;
    for (int i = 0; i < FG_DEV_BUCKETS; i++) n += hist[i];
    if (!n) return 0;
    double want = (double)n * pct / 100.0;
    uint64_t need = (uint64_t)want;
    if ((double)need < want) need++;
    if (need < 1) need = 1;
    for (int i = 0; i < FG_DEV_BUCKETS; i++)
        if ((acc += hist[i]) >= need) return (int64_t)(i + 1) * FG_DEV_STEP;
    return (int64_t)FG_DEV_BUCKETS * FG_DEV_STEP;
}
