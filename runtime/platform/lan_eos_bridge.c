// LAN Play over Epic Online Services: the transport "eos". No Epic code or headers: bridge_client.c talks to the
// separate, optional program spr-eos-bridge. This file turns the settings into what that program is asked for, and
// keeps the room code to join with in memory only.
#include <stdio.h>
#include <string.h>

#include "bridge_client.h"
#include "cfg.h"
#include "eos_bridge.h"
#include "net_install.h"
#include "net_settings.h"

_Static_assert((int)EOS_CODE_CAP == (int)SPRB_CODE_LEN + 1, "room code size");

#define EOS_OFFLINE "Epic Online Services could not be reached"
static const char *const eos_texts[BRIDGE_TEXTS] = BRIDGE_COMMON_TEXTS("EOS", EOS_OFFLINE);

static PlatMutex code_lock = PLAT_MUTEX_INIT;
static char join_code[SPRB_CODE_LEN + 1];

static void wipe(void *p, size_t n) {
    volatile uint8_t *b = (volatile uint8_t *)p;
    while (n--) *b++ = 0;
}

int eos_bridge_parse_code(const char *raw, char out[EOS_CODE_CAP]) {
    enum { RAW_MAX = 64 };   // the clipboard can hold anything
    char code[SPRB_CODE_LEN + 1] = {0};
    size_t n = 0;
    if (!raw) return 0;
    for (size_t i = 0; raw[i]; i++) {
        char c = raw[i];
        if (i == RAW_MAX) { wipe(code, sizeof code); return 0; }
        if (c == ' ' || c == '-' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (n == SPRB_CODE_LEN || !sprb_code_char_ok(c)) { wipe(code, sizeof code); return 0; }
        code[n++] = c;
    }
    if (n != SPRB_CODE_LEN) { wipe(code, sizeof code); return 0; }
    memcpy(out, code, sizeof code);
    wipe(code, sizeof code);
    return 1;
}

int eos_bridge_set_join_code(const char *raw) {
    char code[EOS_CODE_CAP];
    if (!eos_bridge_parse_code(raw, code)) return 0;
    plat_mutex_lock(&code_lock);
    memcpy(join_code, code, sizeof join_code);
    plat_mutex_unlock(&code_lock);
    wipe(code, sizeof code);
    return 1;
}

int eos_bridge_get_join_code(char *out, size_t cap) {
    if (!out || !cap) return 0;
    out[0] = 0;
    if (cap < sizeof join_code) return 0;
    plat_mutex_lock(&code_lock);
    memcpy(out, join_code, sizeof join_code);
    plat_mutex_unlock(&code_lock);
    return out[0] != 0;
}

void eos_bridge_clear_codes(void) {
    plat_mutex_lock(&code_lock);
    wipe(join_code, sizeof join_code);
    plat_mutex_unlock(&code_lock);
}

// The question of eos_lobby = ask. Only one find runs at a time (lan.h), the menu answers from the present thread.
static BridgeAsk ask;

int eos_bridge_asking(void) { return bridge_ask_asking(&ask) != 0; }
void eos_bridge_answer(int answer) { bridge_ask_answer(&ask, answer); }

static int is_ask(const char *lobby) { return !lobby || !*lobby || !strcmp(lobby, "ask"); }

static const char *eos_error(uint32_t code) {
    switch (code) {
    case SPRB_ERR_NO_EOS: return EOS_OFFLINE;
    case SPRB_ERR_BAD_CONFIG: return "the EOS bridge's eos_config.ini is missing or not valid";
    case SPRB_ERR_BAD_CODE: return "no EOS lobby has this room code";
    case SPRB_ERR_CREATE: return "EOS did not open a lobby";
    case SPRB_ERR_JOIN: return "the EOS lobby could not be joined";
    case SPRB_ERR_FULL: return "the EOS lobby is full";
    case SPRB_ERR_NOT_ALLOWED: return "the EOS lobby did not let this player in";
    case SPRB_ERR_REMOVED: return "the host removed you from the room";
    case SPRB_ERR_NO_RELAY: return "the EOS relay servers could not be used";
    default: return NULL;
    }
}

// The program: TOTK_EOS_BRIDGE, or the one in net/eos/ when that is unset. A wrong override never falls back to net/eos/.
static const char *eos_plan(BridgePlan *p) {
    const char *transport = lan_chosen(cfg_get("TOTK_NET_TRANSPORT")), *lobby = cfg_get("TOTK_EOS_LOBBY");
    if (!transport || strcmp(transport, "eos")) return "net_transport is not eos";
    int answer = bridge_ask_last(&ask);
    if (is_ask(lobby)) p->mode = answer == EOS_ASK_JOIN ? 0 : SPRB_LOBBY_INVITE;
    else if (!strcmp(lobby, "host")) p->mode = SPRB_LOBBY_INVITE;
    else if (!strcmp(lobby, "join")) p->mode = 0;
    else return "eos_lobby must be ask, host or join";

    const char *bad = bridge_find_program(p, NET_FW_EOS, net_eos_bridge_override(),
                                          "TOTK_EOS_BRIDGE does not name a program on this computer",
                                          "the EOS bridge is not installed");
    if (bad) return bad;

    if (p->mode) p->ask_len = sprb_put_create(p->ask, p->mode);
    else {
        char code[EOS_CODE_CAP];
        if (!eos_bridge_get_join_code(code, sizeof code)) return "no room code to join with was given in the menu";
        p->ask_len = sprb_put_code(p->ask, SPRB_JOIN_CODE, code);
        wipe(code, sizeof code);
    }
    p->hello_ms = 20000;   // signs this device in over the internet
    p->open_ms = p->mode ? 20000 : 30000;
    p->late = p->mode ? "EOS did not open a lobby in time" : "the EOS lobby could not be joined in time";
    return NULL;
}

static int eos_find(LanNet *out, uint32_t want, char *why, size_t n);

static BridgeClient eos_client = {
    .name = "eos",
    .label = "EOS",
    .texts = eos_texts,
    .plan = eos_plan,
    .error = eos_error,
    .find = eos_find,
    .room_codes = 1,
};

int eos_bridge_players(int *hosting, uint64_t others[4]) { return bridge_players(&eos_client, hosting, others); }
int eos_bridge_remove(uint64_t player) { return bridge_remove(&eos_client, player); }

static int eos_find(LanNet *out, uint32_t want, char *why, size_t n) {
    (void)want;
    bridge_find_begin();
    bridge_ask_reset(&ask);
    if (is_ask(cfg_get("TOTK_EOS_LOBBY"))) {
        BridgePlan plan = {0};
        const char *bad = eos_plan(&plan);   // no question when the program is not there
        if (!bad && bridge_ask_wait(&ask, EOS_ASK_WAITING, EOS_ASK_BACK) == EOS_ASK_BACK) bad = "cancelled";
        if (bad) {
            if (why && n) snprintf(why, n, "%s", bad);
            return 0;
        }
    }
    return bridge_find(&eos_client, out, why, n);
}

int eos_bridge_active_code(char *out, size_t cap) { return bridge_code(&eos_client, out, cap); }

static void __attribute__((constructor)) eos_register(void) { bridge_add(&eos_client); }
