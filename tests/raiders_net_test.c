// Which transport the radio's buttons start (runtime/raiders_net.c). The direct connection shows internet addresses: it
// starts only when the player chose it, and that choice starts nothing else. And how long a raid waits for its players.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned char shared[0x6000];                 // the shared state, and main's way to it
static void *state_at = shared;
static void *game[1] = {&state_at};
#define MOD_MAIN_BASE ((uint64_t)(uintptr_t)game - SHARED_STATE_OFF)
#include "../runtime/raiders_net.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "raiders_net line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static const char *setting, *chosen, *override[NET_FW_COUNT];
static int state[NET_FW_COUNT];
const char *cfg_get(const char *name) { return strcmp(name, "TOTK_NET_TRANSPORT") ? NULL : setting; }
const char *cfg_env(const char *name) {
    return override[!strcmp(name, "TOTK_STEAM_BRIDGE") ? NET_FW_STEAM : !strcmp(name, "TOTK_EOS_BRIDGE") ? NET_FW_EOS : NET_FW_DIRECT];
}
int net_install_state(int fw, int *percent) { (void)percent; return state[fw]; }
int net_install_override_ok(const char *path) { return !strcmp(path, "good"); }
void lan_choose(const char *name) { chosen = name; }
static int left;
void lan_play_left(void) { left++; }
static char line[400];
static int lines, toasts, wait_s = 90;
void rt_log(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    vsnprintf(line, sizeof line, fmt, a);
    va_end(a);
    lines++;
}
int cfg_int(const char *name) { return strcmp(name, "TOTK_RAID_WAIT") ? 0 : wait_s; }
const char *menu_text(UiTextId id) { (void)id; return ""; }
void menu_toast_for(const char *text, unsigned ms) { (void)text, (void)ms, toasts++; }
static uint64_t clock_ns = 1;
uint64_t plat_now_ns(void) { return clock_ns; }
int rt_patch_set(const char *name) { (void)name; return -1; }
void *rt_patch_page(void) { return NULL; }
void rt_register_host(uint64_t addr, GuestFn fn) { (void)addr, (void)fn; }

static const char *press(uint32_t button) {
    static unsigned char page[BUTTON_OFF + 4];
    static Cpu c;
    *(uint32_t *)(void *)(page + BUTTON_OFF) = button;
    *(uint32_t *)(void *)(shared + LOCAL_KIND_OFF) = 0;
    c.x[0] = (uint64_t)(uintptr_t)page;
    chosen = "";
    on_button(&c);
    CHECK(c.x[8] == BUTTON_LAN && (button == BUTTON_LAN || *(uint32_t *)(void *)(shared + LOCAL_KIND_OFF) == KIND_LAN));
    return chosen;
}

// The step at which the game gives up, as its own code does it: steps + 1, on_raid_wait, then steps > w8.
static uint32_t gives_up(uint32_t state, uint32_t own) {
    static unsigned char start[WAIT_STEPS + 4];
    static Cpu c;
    uint32_t *steps = (uint32_t *)(void *)(start + WAIT_STEPS);
    *(uint32_t *)(void *)(start + WAIT_STATE) = state;
    lines = toasts = 0;
    for (*steps = 1; *steps < 40000; ++*steps) {
        c.x[19] = (uint64_t)(uintptr_t)start, c.x[8] = own, c.x[9] = 0xdeadbeef;
        on_raid_wait(&c);
        CHECK(c.x[9] == *steps);
        if ((uint32_t)c.x[9] > (uint32_t)c.x[8]) return *steps;
    }
    return 0;
}

static void waits(void) {
    CHECK(!raiders_net_in_raid());
    CHECK(gives_up(1, 1200) == 90 * 60 + 1 && lines == 9 && toasts == 9);
    CHECK(gives_up(2, 600) == 30 * 60 + 1 && lines == 3 && !toasts);
    CHECK(gives_up(3, 600) == 30 * 60 + 1);
    CHECK(gives_up(1, 9000) == 9001);   // the game's own longer time stays
    wait_s = 20;
    CHECK(gives_up(1, 1200) == 1201);
    wait_s = 300;
    CHECK(gives_up(1, 1200) == 300 * 60 + 1);
    wait_s = -1;
    CHECK(gives_up(1, 600) == 20 * 60 + 1);
    CHECK(raiders_net_in_raid());
    press(BUTTON_ONLINE);   // the radio stands in the camp
    CHECK(!raiders_net_in_raid());
    wait_s = INT32_MAX;
    CHECK(gives_up(1, 1200) == 300 * 60 + 1);
}

static void session_ends(void) {
    static uint32_t number = 77;
    Cpu c = {0};
    c.x[1] = (uint64_t)(uintptr_t)&number;
    lines = 0;
    for (int i = 0; i < 3; i++) on_session_end(&c);
    CHECK(c.x[10] == 77 && lines == 1 && strstr(line, "not named here"));
    clock_ns += 6000000000ull;
    on_session_end(&c);
    CHECK(!left);   // only the way back to the console's online mode is explained
    CHECK(lines == 2 && raiders_net_in_raid());   // who is left plays on in the raid
    uint32_t word = 0;
    c.x[8] = (uint64_t)(uintptr_t)&word, c.x[9] = 0;
    on_page_open(&c);
    CHECK(!raiders_net_in_raid() && word == KIND_LOCAL);
}

int main(void) {
    waits();
    session_ends();
    static const char *const settings[] = {NULL, "", "lan", "steam", "eos", "direct", "Direct", "direct ", "steam_mock", "nonsense"};
    static const char *const paths[] = {NULL, "good", "bad"};
    int n = 0;
    // Every setting with every mix of installed, missing and named programs.
    for (size_t s = 0; s < sizeof settings / sizeof *settings; s++)
        for (int mix = 0; mix < 216; mix++) {
            setting = settings[s];
            for (int fw = 0, m = mix; fw < NET_FW_COUNT; fw++, m /= 6) state[fw] = m % 2 ? NET_FW_HERE : NET_FW_NONE, override[fw] = paths[m % 6 / 2];
            const char *t = press(BUTTON_ONLINE);
            int direct = setting && !strcmp(setting, "direct");
            CHECK(direct == !strcmp(t, "direct"));
            CHECK(direct || !strcmp(t, "steam") || !strcmp(t, "eos"));
            CHECK(!strcmp(press(BUTTON_LOCAL), "lan") && !strcmp(press(BUTTON_LAN), "lan"));
            n++;
        }
    printf("raiders_net: %d combinations passed\n", n);
    return 0;
}
