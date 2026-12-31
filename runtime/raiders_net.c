// Splatoon Raiders' multiplayer page (the radio in the camp): Online Play and Local Play both start the game's LAN Play,
// each over its own transport, without the game's hidden L + R + left stick. recomp/raiders_net.py explains the page and
// sends its two reads here.
//
// Online Play never reaches the console's online service: it uses the program the player installed in the Network tab
// (net_transport names it; left at "lan", the first one that is installed). Without one it fails with that reason on the
// screen. The direct connection shows internet addresses, so only the player's own choice starts it, and that choice
// starts nothing else. Local Play always stays in the player's own network.
#include <string.h>

#include "cfg.h"
#include "dispatch.h"
#include "host.h"
#include "layout.h"
#include "net_install.h"
#include "net_settings.h"
#include "platform/lan.h"
#include "platform/platform.h"
#include "raiders_net.h"
#include "ui/menu_toast.h"
#include "ui_text.h"

#define SLOT 0x410ull                      // recomp/raiders_net.py
#define SHARED_STATE_OFF 0x4c57da8ull      // main: address of the pointer to the shared state
#define LOCAL_KIND_OFF 0x5a70ull           // in it: 1 the page and the room list say Local Play, 2 LAN Play
enum { BUTTON_OFF = 0x220, BUTTON_ONLINE = 1, BUTTON_LOCAL = 2, BUTTON_LAN = 3, KIND_LOCAL = 1, KIND_LAN = 2 };

static int ready(int fw, const char *override) {
    return override ? net_install_override_ok(override) : net_install_state(fw, NULL) == NET_FW_HERE;
}

static const char *online_transport(void) {
    const char *set = cfg_get("TOTK_NET_TRANSPORT");
    if (set && !strcmp(set, "steam")) return "steam";
    if (set && !strcmp(set, "eos")) return "eos";
    if (set && !strcmp(set, "direct")) return "direct";
    if (!ready(NET_FW_STEAM, net_bridge_override()) && ready(NET_FW_EOS, net_eos_bridge_override())) return "eos";
    return "steam";
}

// Set where a raid starts, cleared where the radio is used, which only stands in the camp. Nothing here sees the way back
// from a raid, so it stays set in the camp until the radio is used again.
static int raid;

int raiders_net_in_raid(void) { return __atomic_load_n(&raid, __ATOMIC_RELAXED); }

// x0 the page; w8 gets the chosen button.
static void on_button(Cpu *c) {
    __atomic_store_n(&raid, 0, __ATOMIC_RELAXED);
    uint32_t button = *(const uint32_t *)(uintptr_t)(c->x[0] + BUTTON_OFF);
    if (button == BUTTON_ONLINE || button == BUTTON_LOCAL) {
        const char *t = button == BUTTON_ONLINE ? online_transport() : "lan";
        uint64_t state = **(uint64_t **)(uintptr_t)(MOD_MAIN_BASE + SHARED_STATE_OFF);
        lan_choose(t);
        *(uint32_t *)(uintptr_t)(state + LOCAL_KIND_OFF) = KIND_LAN;   // as the game does before its LAN Play button
        rt_log("raiders net: %s Play starts LAN Play over %s", button == BUTTON_ONLINE ? "Online" : "Local", t);
        button = BUTTON_LAN;
    } else if (button == BUTTON_LAN) lan_choose("lan");   // the game's hidden LAN Play, not what an earlier Online Play used
    c->x[8] = button;
}

// x8 + x9 the word; w8 gets it.
static void on_page_open(Cpu *c) {
    __atomic_store_n(&raid, 0, __ATOMIC_RELAXED);
    *(uint32_t *)(uintptr_t)(c->x[8] + c->x[9]) = KIND_LOCAL;
    c->x[8] = KIND_LOCAL;
}

// ---- a session that runs (the set raidersnetwait)
enum { WAIT_STATE = 0x64, WAIT_STEPS = 0x80, WAIT_LOADING = 1, STEPS = 60, NEXT_WAIT_S = 30 };

// x19 the start of a raid, w8 the most steps it waits for everybody in this state; w9 gets the steps it has waited. Each
// game step comes here until all players are ready. Never less than the game's own time.
static void on_raid_wait(Cpu *c) {
    __atomic_store_n(&raid, 1, __ATOMIC_RELAXED);
    uint32_t state = *(const uint32_t *)(uintptr_t)(c->x[19] + WAIT_STATE);
    uint32_t steps = *(const uint32_t *)(uintptr_t)(c->x[19] + WAIT_STEPS);
    int seconds = state == WAIT_LOADING ? cfg_int("TOTK_RAID_WAIT") : NEXT_WAIT_S;
    if (seconds < 20) seconds = 20;
    if (seconds > 300) seconds = 300;
    uint32_t own = (uint32_t)c->x[8], most = (uint32_t)seconds * STEPS;
    if (most < own) most = own;
    if (steps && steps % (10 * STEPS) == 0 && steps <= most) {
        rt_log("raiders net: the raid has waited %u s for the other players (state %u, the game's own limit %u s, now %u s)",
               steps / STEPS, state, own / STEPS, most / STEPS);
        if (state == WAIT_LOADING) menu_toast_for(menu_text(UI_MENU_NET_RAID_WAIT), 8000);
    }
    c->x[8] = most;
    c->x[9] = steps;
}

// Holding ZR in the room list goes back to the console's online mode, which starts with the account that is never here.
#define ACCOUNT_INVALID 0x4e030c8

// The reasons seen or likely in LAN Play, by their address in main; the word there is the game's number for it.
static const struct { uint32_t at; const char *name; } reasons[] = {
    {ACCOUNT_INVALID, "AccountInvalid"},
    {0x4e032e0, "SessionAlone"}, {0x4e03350, "CampAlone"}, {0x4e03354, "CampSyncTimeout"}, {0x4e03358, "CampInvalidStatus"},
    {0x4e0335c, "CampMemberNumMismatch"}, {0x4e03360, "CampInvalidDungeon"}, {0x4e03364, "CampInvalidDungeonHelpee"},
    {0x4e03368, "HuntStartTimeout"}, {0x4e0336c, "GameFrameSkip"}, {0x4e03370, "SelfKick"},
    {0x4e03374, "CalcLeaderTimeout"}, {0x4e03378, "HuntInactive"}, {0x4e0337c, "HuntLeaderSelfKick"},
};

// x1 the reason; w10 gets its number. The game may say the same one again every step.
static void on_session_end(Cpu *c) {
    static uint64_t last, last_ns;   // two threads at once would at most log a line twice
    uint64_t at = c->x[1] - MOD_MAIN_BASE, now = plat_now_ns();
    if (at != __atomic_load_n(&last, __ATOMIC_RELAXED) || now - __atomic_load_n(&last_ns, __ATOMIC_RELAXED) > 5000000000ull) {
        const char *name = "not named here";
        for (size_t i = 0; i < sizeof reasons / sizeof *reasons; i++) if (reasons[i].at == at) name = reasons[i].name;
        rt_log("raiders net: the game ends the session, reason %s (main+%#llx)", name, (unsigned long long)at);
        __atomic_store_n(&last, at, __ATOMIC_RELAXED);
        __atomic_store_n(&last_ns, now, __ATOMIC_RELAXED);
        if (at == ACCOUNT_INVALID) lan_play_left();
    }
    c->x[10] = *(const uint32_t *)(uintptr_t)c->x[1];
}

void raiders_net_init(void) {
    uint64_t slot = (uint64_t)(uintptr_t)rt_patch_page() + SLOT;
    if (rt_patch_set("raidersnet") >= 0) {
        rt_register_host(slot, on_button);
        rt_register_host(slot + 0x10, on_page_open);
    }
    if (rt_patch_set("raidersnetwait") >= 0) {
        rt_register_host(slot + 0x20, on_raid_wait);
        rt_register_host(slot + 0x30, on_session_end);
    }
}
