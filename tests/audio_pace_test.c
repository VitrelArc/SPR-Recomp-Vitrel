// The pace of the render thread against a device (runtime/audio_mixer.c, extracted by audio_pace_test.py): the device
// takes a period at a time, the game answers each frame of its own effects after a while and keeps one frame in reserve.
// Then the count of frames the game was late with, over its two rings as nn::audio moves the cursors.
#include <stdio.h>
#include "extracted.h"

static uint64_t clock_ns;
uint64_t kern_now_ns(void) { return clock_ns; }

void *ipc_guest(uint64_t addr, uint64_t size) { (void)size; return (void *)(uintptr_t)addr; }
void rt_fatal(const char *fmt, ...) { puts(fmt); abort(); }

typedef struct { int late, gaps, frames, most; } Result;

// hold_ns: how long something keeps the render thread from working, about twice a second.
static Result run(int period, uint64_t answer_ns, uint64_t wake_ns, uint64_t hold_ns) {
    static Mixer m;
    static float out[4096 * OUT_MAX];
    AudioRenderer r = {.mixer = &m, .param = {.sample_rate = 48000, .sample_count = 240}};
    memset(&m, 0, sizeof m);
    m.frame = 240, m.rate = 48000, m.channels = 2, m.device_ok = 1, m.prefill = 4, m.period = period, m.playing = 1;
    m.target = m.frame * m.prefill > 2 * period ? m.frame * m.prefill : 2 * period;
    m.stall_ns = 200000000;
    const uint64_t period_ns = (uint64_t)period * 1000000000ull / 48000, second = 1000000000ull;
    uint64_t pull = second, wake = second, hold = 2 * second, answers[64];
    int queued = 0, reserve = 1;
    Result x = {0};
    for (clock_ns = second; clock_ns < 21 * second; clock_ns += 20000) {
        while (queued && answers[0] <= clock_ns) memmove(answers, answers + 1, sizeof *answers * (size_t)--queued), reserve++;
        int counted = clock_ns > 2 * second;   // after the start
        if (clock_ns >= pull) {
            pull += period_ns;
            atomic_store(&m.pulled_ns, clock_ns);
            uint64_t before = atomic_load(&m.missing_frames);
            ring_pull(&m, out, (uint32_t)period);
            x.gaps += counted && atomic_load(&m.missing_frames) != before;
        }
        if (hold_ns && clock_ns >= hold) {
            hold += second / 2 + 137000;   // at another point of the device's period each time
            if (wake < clock_ns + hold_ns) wake = clock_ns + hold_ns;
        }
        if (clock_ns < wake) continue;
        int64_t pace = audio_mixer_pace_ns(&r, clock_ns);
        if (pace > 0) { wake = clock_ns + (uint64_t)pace + wake_ns; continue; }   // plat_wait_ns wakes up late
        if (pace < 0) { wake = clock_ns + 5000000; }
        if (counted) x.late += reserve <= 0, x.frames++;
        reserve--;
        answers[queued++] = clock_ns + answer_ns;
        atomic_fetch_add(&m.wr, 240);
        int have = (int)(atomic_load(&m.wr) - atomic_load(&m.rd));
        if (counted && have > x.most) x.most = have;
        wake = wake > clock_ns ? wake : clock_ns + 200000;   // the work of a frame
    }
    return x;
}

// Frames counted as late in 1000: the game keeps `reserve` of the ring's 5 frames (0: all of them, the cursors are equal
// after each answer) and answers after every `burst` frames, or never when that is 0.
static int counted_late(int reserve, int burst) {
    enum { FRAME = 240, CAPACITY = 5 * FRAME };
    static uint32_t send[32 + CAPACITY], ret[32 + CAPACITY];
    static float buf[FRAME];
    static Mixer m;
    int offset[1] = {0};
    EffectState state[1] = {0};
    AudrenMixIn mixes[1] = {{.buffer_count = 1}};
    AudrenEffectIn effects[1] = {{.enabled = 1}};
    AudrenAuxParam p = {.channels = 1, .capacity = CAPACITY, .send_info = (uintptr_t)send, .return_info = (uintptr_t)ret};
    AudioRenderer r = {.mixer = &m, .mixes = mixes, .effects = effects};
    memset(send, 0, sizeof send), memset(ret, 0, sizeof ret), memset(&m, 0, sizeof m);
    memcpy(effects[0].specific, &p, sizeof p);
    m.buf = buf, m.frame = FRAME, m.offset = offset, m.effect = state;
    ret[1] = (uint32_t)(reserve * FRAME);
    for (int i = 1; i <= 1000; i++) {
        mix_aux(&r, 0, effects);
        if (burst && i % burst == 0) ret[1] = (ret[1] + (uint32_t)(burst * FRAME)) % CAPACITY;
    }
    return (int)m.aux_late;
}

int main(void) {
    static const int periods[] = {128, 240, 441, 480, 512, 768, 1024, 2048};
    int bad = 0;
    for (size_t i = 0; i < sizeof periods / sizeof *periods; i++) {
        Result x = run(periods[i], 2500000, 500000, 0);
        int target = 960 > 2 * periods[i] ? 960 : 2 * periods[i], wrong = x.late > 0 || x.gaps > 0 || x.most > target + 240 || x.frames < 3780 || x.frames > 3820;
        printf("period %4d: %d frames, %d not ready, %d gaps, at most %d queued%s\n", periods[i], x.frames, x.late, x.gaps, x.most, wrong ? "  WRONG" : "");
        bad += wrong;
    }
    // Held up for 8 ms with a timer that wakes 1.5 ms late: the 20 ms in the queue have to last.
    for (size_t i = 0; i < sizeof periods / sizeof *periods; i++) {
        Result x = run(periods[i], 2500000, 1500000, 8000000);
        printf("period %4d, held up: %d gaps%s\n", periods[i], x.gaps, x.gaps ? "  WRONG" : "");
        bad += x.gaps > 0;
    }
    static const struct { int reserve, burst, least, most; } counts[] = {
        {0, 1, 0, 1}, {1, 1, 0, 1}, {2, 1, 0, 1}, {4, 1, 0, 1},   // answered in time; one frame at the start may count
        {0, 2, 0, 1}, {2, 2, 0, 1}, {1, 2, 499, 501},             // two frames at a time: one in reserve is not enough
        {1, 0, 199, 201},                                         // no answer at all: each time around the ring
    };
    for (size_t i = 0; i < sizeof counts / sizeof *counts; i++) {
        int late = counted_late(counts[i].reserve, counts[i].burst), wrong = late < counts[i].least || late > counts[i].most;
        printf("reserve %d, answer every %d: %d late%s\n", counts[i].reserve, counts[i].burst, late, wrong ? "  WRONG" : "");
        bad += wrong;
    }
    return bad != 0;
}
