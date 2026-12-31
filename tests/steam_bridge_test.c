// End-to-end live PlatChild IPC tests for LanTransport "steam" (lan_steam_bridge.c + hardened virtual router).
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <signal.h>
#endif

#include "platform/lan.h"
#include "platform/lan_router.h"
#include "platform/platform.h"
#include "platform/steam_bridge.h"
#include "sha256.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "Steam bridge check failed at line %d: %s\n", __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

#define HOST_ADDR UINT32_C(0x0af00002)
#define JOIN_ADDR UINT32_C(0x0af00005)

static const char *g_transport = "steam";
static const char *g_bridge_path;
static const char *g_lobby_setting;

void rt_log(const char *fmt, ...) { (void)fmt; }
void rt_sha256(const void *p, size_t n, uint8_t out[32]) { sha256(p, n, out); }

const char *cfg_env(const char *name) { return strcmp(name, "TOTK_STEAM_BRIDGE") ? NULL : g_bridge_path; }

const char *cfg_get(const char *name) {
    if (!strcmp(name, "TOTK_NET_TRANSPORT")) return g_transport;
    CHECK(strcmp(name, "TOTK_STEAM_BRIDGE"));   // never from the settings file
    if (!strcmp(name, "TOTK_STEAM_LOBBY")) return g_lobby_setting;
    return NULL;
}

static LanSock open_bound(const LanTransport *t, const LanNet *net, uint16_t port, int reuse) {
    LanSock s;
    CHECK(!t->open(net, &s));
    if (reuse) CHECK(!t->reuse(s));
    CHECK(!t->bind(s, net, &port));
    return s;
}

static int read_packet(const LanTransport *t, LanSock s, const LanNet *net,
                       void *data, size_t cap, uint32_t *from, uint16_t *port, uint32_t timeout) {
    if (!t->wait(s, timeout)) return -LAN_EAGAIN;
    return t->recv(s, net, data, cap, from, port);
}

static void check_settings_guards(const LanTransport *t) {
    LanNet net = {0};
    char why[128] = "";

    // Missing helper path must fail with fixed reason, never fall back to LAN.
    g_bridge_path = NULL;
    g_lobby_setting = NULL;   // even the default asks only when the helper is installed
    CHECK(!t->find(&net, 0, why, sizeof why) && *why && !t->is_up() && !steam_bridge_asking());
    g_lobby_setting = "invite";
    CHECK(!t->find(&net, 0, why, sizeof why) && *why && !t->is_up());

    // Relative, UNC, alternate data stream, and invalid lobby modes must be rejected.
    g_bridge_path = "mock_steam_bridge.exe";
    CHECK(!t->find(&net, 0, why, sizeof why) && *why && !t->is_up());
    g_bridge_path = "\\\\evil\\share\\bridge.exe";
    CHECK(!t->find(&net, 0, why, sizeof why) && *why && !t->is_up());
    g_bridge_path = "C:\\Windows\\notepad.exe:ads";
    CHECK(!t->find(&net, 0, why, sizeof why) && *why && !t->is_up());
    g_bridge_path = "C:\\Windows\\System32";
    CHECK(!t->find(&net, 0, why, sizeof why) && *why && !t->is_up());

    // The button the player pressed decides, not the setting: Local Play never starts the bridge.
    lan_choose("lan");
    g_lobby_setting = "friends";
    CHECK(!t->find(&net, 0, why, sizeof why) && strstr(why, "net_transport") && !t->is_up());
    CHECK(!strcmp(lan_chosen("steam"), "lan"));
    lan_choose("steam");

    // Invalid lobby mode (e.g., public) must be rejected.
    g_lobby_setting = "public";
    CHECK(!t->find(&net, 0, why, sizeof why) && *why && !t->is_up());
}

static void check_transmit_policy(const LanTransport *t, const LanNet *net, LanSock s, uint32_t peer) {
    unsigned char payload[SM_LIVE_MAX_PAYLOAD + 1];
    memset(payload, 0x5a, sizeof payload);

    CHECK(t->send(s, net, payload, sizeof payload, peer, 49152) == -LAN_EMSGSIZE);
    CHECK(t->send(s, net, payload, 1, peer, 35001) == -LAN_EACCES);
    CHECK(t->send(s, net, payload, 1, UINT32_MAX, 49152) == -LAN_EACCES);
    CHECK(t->send(s, net, payload, 1, UINT32_C(0x0af00004), 49152) == -LAN_ENETUNREACH);
    CHECK(t->send(s, net, payload, 1, UINT32_C(0x7f000001), 49152) == -LAN_ENETUNREACH);
}

static void handshake(const LanTransport *t, const LanNet *net, LanSock discovery, LanSock session, int host) {
    uint64_t end = plat_now_ms() + 12000;
    uint32_t peer = host ? JOIN_ADDR : HOST_ADDR;
    int discovered = 0, complete = 0;

    while (plat_now_ms() < end && !complete) {
        if (!host) {
            if (!discovered) {
                CHECK(t->send(discovery, net, "room?", 5, UINT32_MAX, 35000) == 5);
            } else {
                CHECK(t->send(session, net, "join", 4, peer, 49152) == 4);
            }
        }

        char data[64];
        uint32_t from = 0;
        uint16_t port = 0;
        int n = read_packet(t, discovery, net, data, sizeof data, &from, &port, 50);

        if (host && n == 5 && from == peer && port == 35000 && !memcmp(data, "room?", 5)) {
            CHECK(t->send(discovery, net, "here", 4, peer, 35000) == 4);
            discovered = 1;
        }
        if (!host && n == 4 && from == peer && port == 35000 && !memcmp(data, "here", 4))
            discovered = 1;

        n = read_packet(t, session, net, data, sizeof data, &from, &port, 50);
        if (host && discovered && n == 4 && from == peer && port == 49152 && !memcmp(data, "join", 4)) {
            CHECK(t->send(session, net, "accepted", 8, peer, 49152) == 8);
        }
        if (!host && n == 8 && from == peer && port == 49152 && !memcmp(data, "accepted", 8)) {
            for (unsigned i = 0; i < 3; i++) {
                CHECK(t->send(session, net, "done", 4, peer, 49152) == 4);
                plat_sleep_ms(20);
            }
            complete = 1;
        }
        if (host && n == 4 && from == peer && port == 49152 && !memcmp(data, "done", 4))
            complete = 1;
    }

    CHECK(complete);
}

static void wait_for_fault(const LanTransport *t, const LanNet *net, LanSock session, const char *fault) {
    uint64_t end = plat_now_ms() + 5000;
    uint64_t last_send = 0;

    int observed = 0;
    while (plat_now_ms() < end) {
        uint64_t now = plat_now_ms();
        if (t->is_up() && now - last_send >= 25) {
            (void)t->send(session, net, "trigger", 7, HOST_ADDR, 49152);
            last_send = now;
        }

        SmWireStats stats;
        sm_wire_stats(&stats);

        if (!strcmp(fault, "stale")) observed = stats.rejected_epoch > 0;
        else if (!strcmp(fault, "port") || !strcmp(fault, "broadcast")) observed = stats.rejected_port > 0;
        else if (!strcmp(fault, "oversize") || !strcmp(fault, "malformed") ||
                 !strcmp(fault, "badver") || !strcmp(fault, "remap") || !strcmp(fault, "backepoch") ||
                 !strcmp(fault, "double_hello") || !strcmp(fault, "partial"))
            observed = !t->is_up();
        else if (!strcmp(fault, "flood")) observed = stats.rejected_rate > 0;

        if (observed) break;
        plat_sleep_ms(5);
    }
    CHECK(observed);

    if (!strcmp(fault, "oversize") || !strcmp(fault, "malformed") ||
        !strcmp(fault, "badver") || !strcmp(fault, "remap") || !strcmp(fault, "backepoch") ||
        !strcmp(fault, "double_hello") || !strcmp(fault, "partial")) {
        unsigned char byte = 0;
        uint32_t from = 0;
        uint16_t port = 0;
        CHECK(t->wait(session, 1000));
        CHECK(t->recv(session, net, &byte, 1, &from, &port) == -LAN_ENETDOWN);
        LanSock extra;
        CHECK(t->open(net, &extra) == -LAN_ENETDOWN);
    } else if (!strcmp(fault, "flood")) {
        SmStats stats;
        CHECK(sm_stats(session, &stats));
        CHECK(stats.queued <= SM_PEER_QUEUE);
        CHECK(stats.bytes <= SM_QUEUE_BYTES / 3);
    } else if (t->is_up()) {
        unsigned char byte = 0;
        uint32_t from = 0;
        uint16_t port = 0;
        CHECK(t->recv(session, net, &byte, 1, &from, &port) == -LAN_EAGAIN);
    }
}

static void check_shutdown(const LanTransport *t, LanSock discovery, LanSock session) {
    t->close(discovery);
    t->close(session);
    uint64_t before = plat_now_ms();
    t->leave();
    CHECK(plat_now_ms() - before < 250);
    sm_stop();
    CHECK(plat_now_ms() - before < 3000);
    CHECK(!t->is_up());
}

static void answer_thread(void *arg) {
    const uint64_t end = plat_now_ms() + 5000;
    while (!steam_bridge_asking()) {
        CHECK(plat_now_ms() < end);
        plat_sleep_ms(2);
    }
    steam_bridge_answer((int)(uintptr_t)arg);
}

int main(int argc, char **argv) {
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    const LanTransport *t = lan_transport("steam");
    CHECK(t && t->is_up && !strcmp(t->name, "steam") && t != lan_transport("lan"));
#if !defined(SM_TEST) && !defined(SPR_STEAM_MOCK)
    CHECK(lan_transport("steam_mock") == NULL);
#endif

    if (argc == 2 && !strcmp(argv[1], "guards")) {
        check_settings_guards(t);
        puts("Steam bridge guards passed");
        return 0;
    }

    CHECK(argc == 3);
    const char *role = getenv("SPR_TEST_ROLE");
    const char *policy = getenv("SPR_TEST_POLICY");
    const char *fault = getenv("SPR_TEST_FAULT");
    CHECK(role && policy && fault);
    int host = !strcmp(role, "host");

    g_bridge_path = strcmp(argv[1], "-") ? argv[1] : NULL;   // "-": auto-discover net/steam/ next to exe
    g_lobby_setting = host || !strcmp(policy, "auto") ? policy : "join";
    LanNet net = {0};
    char why[128] = "";
    if (!strcmp(policy, "ask")) {
        g_lobby_setting = host ? NULL : "ask";
        CHECK(plat_thread_spawn(answer_thread, (void *)(uintptr_t)STEAM_ASK_BACK, "back", 0));
        CHECK(!t->find(&net, 0, why, sizeof why) && !strcmp(why, "cancelled") && !steam_bridge_asking());
        t->begin();
        t->leave();
        CHECK(!t->find(&net, 0, why, sizeof why) && !strcmp(why, "cancelled") && !steam_bridge_asking());
        int answer = host ? STEAM_ASK_HOST : STEAM_ASK_JOIN;
        CHECK(plat_thread_spawn(answer_thread, (void *)(uintptr_t)answer, "answer", 0));
    }
    uint64_t began = plat_now_ms();
    int found = t->find(&net, 0, why, sizeof why);
    CHECK(!steam_bridge_asking());
    if (!strcmp(argv[2], "search")) {
        CHECK(!found && !t->is_up() && plat_now_ms() - began >= 45000 / SB_TIME_DIV);
        const char *hint = !strcmp(fault, "search_none") ? "no Steam friend is in the game" :
                           !strcmp(fault, "search_playing") ? "no room is open yet" : "full or the host";
        CHECK(strstr(why, hint));
        return 0;
    }

    if (!strcmp(argv[2], "denied")) {
        CHECK(!found && *why && !t->is_up());
        puts("Steam bridge denied passed");
        return 0;
    }

    CHECK(found && t->is_up());
    if (host && !strcmp(policy, "auto")) CHECK(plat_now_ms() - began >= 12000 / SB_TIME_DIV);   // looked for a friend first
    CHECK(net.addr == (host ? HOST_ADDR : JOIN_ADDR));
    CHECK(net.mask == UINT32_C(0xffff0000));
    CHECK(!strcmp(net.name, "Steam"));
    CHECK(net.room == (host ? LAN_ROOM_OPENED : LAN_ROOM_JOINED));

    LanSock discovery = open_bound(t, &net, 35000, 1);
    LanSock session = open_bound(t, &net, 49152, 0);

    if (!strcmp(argv[2], "pair")) {
        if (!host) check_transmit_policy(t, &net, session, HOST_ADDR);
        handshake(t, &net, discovery, session, host);
    } else if (!strcmp(argv[2], "remove")) {   // the host takes the friend out, and its room goes on
        handshake(t, &net, discovery, session, host);
        uint64_t others[4], end = plat_now_ms() + 5000;
        int hosting = 0;
        CHECK(!steam_bridge_remove(0) && !steam_bridge_remove(12345));
        if (host) {
            CHECK(steam_bridge_players(&hosting, others) == 2 && hosting && !others[0] && others[3] && !bridge_was_removed());
            CHECK(steam_bridge_remove(others[3]));
        } else if (steam_bridge_players(&hosting, others)) {
            CHECK(!hosting && others[0] && !others[3] && !steam_bridge_remove(others[0]));   // only the host removes
        }
        while (host ? steam_bridge_players(&hosting, others) != 1 : t->is_up()) {
            CHECK(plat_now_ms() < end);
            plat_sleep_ms(5);
        }
        CHECK(bridge_was_removed() == !host && t->is_up() == host);
        if (host) CHECK(!others[3]);
    } else if (!strcmp(argv[2], "fault")) {
        CHECK(!host);
        wait_for_fault(t, &net, session, fault);
    } else if (!strcmp(argv[2], "hold")) {
        uint64_t end = plat_now_ms() + 15000;
        while (plat_now_ms() < end && t->is_up()) plat_sleep_ms(20);
    } else {
        CHECK(!strcmp(argv[2], "shutdown"));
    }

    check_shutdown(t, discovery, session);
    puts("Steam bridge checks passed");
    return 0;
}
