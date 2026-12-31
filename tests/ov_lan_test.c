// The game's side of LAN Play (runtime/ov_lan.c) with the real network layer: the functions as the game calls them.
#ifdef OV_LAN_REGISTRY_TEST

#include <stdio.h>
#include <string.h>
#include "platform/lan.h"

void rt_log(const char *fmt, ...) { (void)fmt; }

const char *cfg_get(const char *name) {
    (void)name;
    return NULL;
}

int main(void) {
    const LanTransport *lan = lan_transport("lan");
    const LanTransport *mock = lan_transport("steam_mock");

    if (!lan || strcmp(lan->name, "lan") ||
        lan_transport(NULL) != lan || lan_transport("") != lan ||
        lan_transport("unknown") != NULL) {
        fprintf(stderr, "LAN transport defaults changed\n");
        return 1;
    }

#ifdef SPR_STEAM_MOCK
    if (!mock || mock == lan || strcmp(mock->name, "steam_mock")) {
        fprintf(stderr, "opt-in steam_mock registration missing\n");
        return 1;
    }
    puts("explicit steam_mock registration passed");
#else
    if (mock != NULL) {
        fprintf(stderr, "steam_mock exposed by default\n");
        return 1;
    }
    puts("steam_mock disabled by default");
#endif
    return 0;
}

#else

#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif

#include "host.h"

static uint64_t mono_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

static struct { const char *sym; GuestFn fn; } table[64];
static int entries, bad;
#undef HOST_OVERRIDE
#define HOST_OVERRIDE(name, f) \
    static void __attribute__((constructor)) RT_CAT(add_, __COUNTER__)(void) { table[entries].sym = name, table[entries++].fn = f; }
#include "../runtime/ov_lan.c"

#define CHECK(x) ((x) ? (void)0 : (void)(bad++, printf("line %d: %s\n", __LINE__, #x)))
static const char *set_addr;
static int nobody(LanSock s, const LanNet *n, const void *p, size_t len, uint32_t to, uint16_t port) {   // a room whose other places are empty
    (void)s, (void)n, (void)p, (void)len, (void)to, (void)port;
    return -LAN_ENETUNREACH;
}
static const char *set_transport;
static void (*away_hook)(void);
static int left_logs;
void rt_log(const char *fmt, ...) { if (!strcmp(fmt, "lan: a player left the game")) left_logs++; }
static char toast[320];
const char *menu_text(UiTextId id) { (void)id; return "%s"; }
void menu_toast_for(const char *text, unsigned ms) { (void)ms; snprintf(toast, sizeof toast, "%s", text); }
const char *cfg_get(const char *name) {
    if (!strcmp(name, "TOTK_LAN_ADDR")) return set_addr;
    if (!strcmp(name, "TOTK_NET_TRANSPORT")) return set_transport;
    return NULL;
}
int kern_core_away(void) {
    if (away_hook) {
        void (*fn)(void) = away_hook;
        away_hook = NULL;
        fn();
    }
    return 0;
}
void kern_core_back(int *away) { (void)away; }
static uint64_t skipped_ns;   // the test's clock runs ahead by that
uint64_t plat_now_ns(void) { return 1000000000ull + mono_ms() * 1000000ull + skipped_ns; }
void plat_sleep_ms(unsigned ms) { (void)ms; }
void plat_mutex_lock(PlatMutex *m) { CHECK(!m->p); m->p = m; }   // one thread: a lock taken twice or left behind shows
void plat_mutex_unlock(PlatMutex *m) { CHECK(m->p == m); m->p = NULL; }

// Calls sym with up to six arguments; the registers a host function must keep are checked.
static int64_t call(const char *sym, int n, const uint64_t *a) {
    Cpu c = {0};
    for (int i = 19; i < 31; i++) c.x[i] = 0x1900 + (uint64_t)i;
    for (int i = 0; i < n; i++) c.x[i] = a[i];
    for (int i = 0; i < entries; i++)
        if (!strcmp(table[i].sym, sym)) {
            table[i].fn(&c);
            for (int r = 19; r < 31; r++) CHECK(c.x[r] == 0x1900 + (uint64_t)r);
            CHECK(!L.lock.p);
            return (int64_t)c.x[0];
        }
    printf("not bound: %s\n", sym);
    exit(1);
}
#define CALL(sym, ...) call(sym, (int)(sizeof((uint64_t[]){__VA_ARGS__}) / 8), (uint64_t[]){__VA_ARGS__})
#define P(x) (uint64_t)(uintptr_t)(x)
#define N(f) "_ZN2nn4nifm" f
#define S(f) "_ZN2nn6socket" f
#define AVAILABLE() CALL(N("18IsNetworkAvailableEv"), 0)
#define SUBMIT() CALL(N("27SubmitNetworkRequestAndWaitEv"), 0)
#define LOCAL(on) CALL(N("19SetLocalNetworkModeEb"), on)
#define CANCEL() CALL(N("20CancelNetworkRequestEv"), 0)
#define SOCKET(f, t, p) CALL(S("6SocketENS0_6FamilyENS0_4TypeENS0_8ProtocolE"), f, t, p)
#define ERRNO() CALL(S("12GetLastErrorEv"), 0)
#define CLOSE(s) CALL(S("5CloseEi"), (uint64_t)(s))
#define BIND(s, a) CALL(S("4BindEiPKNS0_8SockAddrEj"), (uint64_t)(s), P(a), 16)
#define OPTION(s, l, o, v) CALL(S("10SetSockOptEiNS0_5LevelENS0_6OptionEPKvj"), (uint64_t)(s), l, o, P(&(int){v}), 4)
#define SEND(s, p, n, a) CALL(S("6SendToEiPKvmNS0_7MsgFlagEPKNS0_8SockAddrEj"), (uint64_t)(s), P(p), n, 0, P(a), 16)
#define RECV(s, p, n, flag, a, l) CALL(S("8RecvFromEiPvmNS0_7MsgFlagEPNS0_8SockAddrEPj"), (uint64_t)(s), P(p), n, flag, P(a), P(l))

static int64_t close_fd_in_hook;
static void hook_close_socket(void) { CHECK(!CLOSE(close_fd_in_hook)); }
static void hook_cancel_submit(void) { CANCEL(); }

// A full queue of leave messages followed by one packet for the game.
static int reads, waits, close_on_read;
static int flood_recv(LanSock s, const LanNet *net, void *p, size_t len, uint32_t *from, uint16_t *port) {
    (void)s;
    CHECK(len >= sizeof leaving);
    *from = net->addr, *port = 1234;
    if (++reads == close_on_read) hook_close_socket();
    if (reads > 64) return 1;
    memcpy(p, leaving, sizeof leaving);
    return sizeof leaving;
}
static int flood_wait(LanSock s, uint32_t ms) { (void)s, (void)ms, waits++; return 1; }

// A transport that must hear of the search before the player can cancel it.
static char order[16];
static int fake_find(LanNet *out, uint32_t want, char *why, size_t n) {
    (void)out, (void)want;
    strcat(order, "f");
    snprintf(why, n, "%s", strchr(order, 'l') ? "cancelled" : "no friend");
    return 0;
}
static void fake_begin(void) { CHECK(L.lock.p && L.pending), strcat(order, "b"); }
static void fake_leave(void) { strcat(order, "l"); }
static const LanTransport fake = {.name = "fake", .begin = fake_begin, .find = fake_find, .leave = fake_leave};
static void __attribute__((constructor)) fake_add(void) { lan_transport_add(&fake); }

static void online_only(void) {
    uint64_t out = 5;
    CHECK(CALL(S("6SocketEiii"), 2, 1, 6) == -1 && ERRNO() == LAN_ENETDOWN);
    CHECK(CALL(S("11GetAddrInfoEPKcS2_PK8addrinfoPPS3_"), P("example.invalid"), 0, 0, P(&out)) == 4 && !out);
    CHECK(CALL(S("7EventFdEmNS0_12EventFdFlagsE"), 0, 0) == -1);
    CHECK(SOCKET(2, 1, 6) == -1 && ERRNO() == LAN_EPROTONOSUPPORT);   // TCP
    CHECK(SOCKET(28, 2, 17) == -1 && ERRNO() == E_AFNOSUPPORT);
}

int main(void) {
    uint32_t v[5] = {1, 1, 1, 1, 1};
    LanNet net;
    char why[128], buf[2048];
#define CONFIG() CALL(N("22GetCurrentIpConfigInfoEPNS_6socket6InAddrES3_S3_S3_S3_"), P(v), P(v + 1), P(v + 2), P(v + 3), P(v + 4))
    // as the title screen and Online do it: nothing
    CHECK(!CALL(N("10InitializeEv"), 0) && !AVAILABLE());
    SUBMIT();
    CHECK(!AVAILABLE() && CONFIG() && !v[0] && SOCKET(2, 2, 17) == -1 && ERRNO() == LAN_ENETDOWN);
    LOCAL(0);
    SUBMIT();
    CHECK(!AVAILABLE());
    online_only();
    CHECK((CALL("_ZN2nn3ldn10InitializeEv", 0) & 0x1ff) == 203);
    CHECK(!CALL("_ZN2nn3ldn8FinalizeEv", 0));
    // a wrong or foreign address in the settings
    LOCAL(1);
    CHECK(!AVAILABLE());
    set_addr = "8.8.8.8";
    SUBMIT();
    CHECK(!AVAILABLE());
    set_addr = "nonsense";
    SUBMIT();
    CHECK(!AVAILABLE());
    set_addr = NULL;
    // an unknown transport must never fall back to real LAN
    set_transport = "nonsense";
    toast[0] = 0;
    SUBMIT();
    CHECK(!AVAILABLE() && strstr(toast, "net_transport"));   // the player sees why
    set_transport = "fake";
    SUBMIT();
    CHECK(!strcmp(order, "bf") && !strcmp(toast, "no friend"));
    order[0] = toast[0] = 0;
    away_hook = hook_cancel_submit;   // between the two
    SUBMIT();
    CHECK(!strcmp(order, "blf") && !toast[0] && !L.joining && !AVAILABLE());
    set_transport = NULL;

    if (!lan_find(&net, 0, why, sizeof why)) {
        printf("LAN Play was not tested: %s\n", why);
        return bad != 0;
    }
    // cancelling while submit is looking up the network must leave LAN down
    away_hook = hook_cancel_submit;
    SUBMIT();
    CHECK(!AVAILABLE() && !L.joining);

    // the way back to the console's online mode is explained once, but not when an error ended LAN Play
    toast[0] = 0;
    lan_play_left();
    CHECK(!toast[0]);   // there was no LAN Play yet
    SUBMIT();
    CHECK(lan_play_on());
    lan_play_left();
    CHECK(!toast[0]);
    CANCEL();
    lan_play_left();
    CHECK(!lan_play_on() && toast[0]);
    toast[0] = 0;
    lan_play_left();
    CHECK(!toast[0]);
    SUBMIT();
    lan_error_is_left();
    CANCEL();
    lan_play_left();
    CHECK(!toast[0]);
    L.error_ns = 0;

    SUBMIT();
    CHECK(AVAILABLE() == 1 && !CONFIG() && net32(v[0]) == net.addr && net32(v[1]) == net.mask && !v[3]);
    online_only();
    int64_t a = SOCKET(2, 2, 17), b = SOCKET(2, 2, 17);
    CHECK(a > 0 && b > 0 && a != b);
    CHECK(!OPTION(a, 0xffff, 0x20, 1) && !OPTION(a, 0xffff, 0x10000, 1) && !OPTION(a, 0xffff, 0x1002, 1 << 18) &&
          !OPTION(a, 0, 4, 64));
    CHECK(OPTION(a, 0xffff, 0x9999, 1) == -1 && ERRNO() == E_NOPROTOOPT);
    GuestAddr any = {.len = 16, .family = 2}, to = any, from;
    int pa = 0, pb = 0;
    for (int p = 49152; p < 49252 && !(pa && pb); p++) {   // Pia counts up in the same way until a port is free
        any.port = net16((uint16_t)p);
        if (!pa) { if (!BIND(a, &any)) pa = p; }
        else if (!BIND(b, &any)) pb = p;
    }
    CHECK(pa && pb);
    int64_t taken = SOCKET(2, 2, 17);
    any.port = net16((uint16_t)pa);
    CHECK(BIND(taken, &any) == -1 && ERRNO() == LAN_EADDRINUSE && !CLOSE(taken));
    uint32_t len = 16;
    CHECK(RECV(a, buf, sizeof buf, 0x80, &from, &len) == -1 && ERRNO() == LAN_EAGAIN);
    to.addr = ~0u, to.port = net16((uint16_t)pa);
    CHECK(SEND(b, "room?", 5, &to) == 5);
    CHECK(RECV(a, buf, sizeof buf, 0, &from, &len) == 5 && !memcmp(buf, "room?", 5));   // waits for it
    CHECK(len == 16 && from.len == 16 && from.family == 2 && net16(from.port) == pb && net32(from.addr) == net.addr);
    CHECK(SEND(a, "yes", 3, &from) == 3 && CALL(S("4RecvEiPvmNS0_7MsgFlagE"), (uint64_t)b, P(buf), sizeof buf, 0) == 3);
    to.addr = net32(0x08080808);
    CHECK(SEND(b, "x", 1, &to) == -1 && ERRNO() == LAN_ENETUNREACH);
    // the place of a player who quit is gone: their packet is lost, the session goes on
    const LanTransport *real = L.sock[b - FIRST_FD].t;
    LanTransport empty = *real;
    empty.send = nobody;
    L.sock[b - FIRST_FD].t = &empty;
    CHECK(SEND(b, "x", 1, &to) == -1 && ERRNO() == LAN_ENETUNREACH);   // outside stays refused
    to.addr = net32((net.addr & net.mask) | ((net.addr & ~net.mask) == 1 ? 2 : 1));
    CHECK(SEND(b, "bye?", 4, &to) == 4);
    L.sock[b - FIRST_FD].t = real;
    CHECK(!CLOSE(b) && CLOSE(b) == -1 && ERRNO() == E_BADF && CLOSE(-1) == -1 && CLOSE(4000) == -1);
    int64_t many[SOCKETS + 1];
    for (int i = 0; i <= SOCKETS; i++) many[i] = SOCKET(2, 2, 17);
    CHECK(many[SOCKETS - 2] > 0 && many[SOCKETS - 1] == -1 && ERRNO() == LAN_EMFILE);

    for (int i = 0; i < SOCKETS - 1; i++) CHECK(!CLOSE(many[i]));

    // a player who quits: b and a know each other from their packets. Ports of their own: another run of this test may
    // take the ones above in between.
    CHECK(!CLOSE(a));
    a = SOCKET(2, 2, 17);
    any.port = 0;
    CHECK(!BIND(a, &any));
    GuestAddr ta = {.len = 16, .family = 2, .port = net16(L.sock[a - FIRST_FD].port), .addr = net32(net.addr)}, tb = ta;
#define NEW_B() (b = SOCKET(2, 2, 17), any.port = 0, CHECK(!BIND(b, &any)), tb.port = net16(L.sock[b - FIRST_FD].port))
    NEW_B();
#define MEET() (CHECK(SEND(b, "hi", 2, &ta) == 2 && (len = 16, RECV(a, buf, sizeof buf, 0, &from, &len) == 2)), \
                CHECK(SEND(a, "ho", 2, &tb) == 2 && RECV(b, buf, sizeof buf, 0, &from, &len) == 2))
#define NOTHING(s) CHECK(RECV(s, buf, sizeof buf, 0x80, &from, &len) == -1 && ERRNO() == LAN_EAGAIN)
#define SAID(text) (!strcmp(toast, text) ? (toast[0] = 0, 1) : 0)
    toast[0] = 0;
    memset(L.sock[a - FIRST_FD].peer, 0, sizeof L.sock[0].peer);
    CHECK(SEND(b, leaving, sizeof leaving, &ta) == sizeof leaving);
    for (uint64_t t = mono_ms() + 50; mono_ms() < t;) NOTHING(a);   // never for the game, and not from somebody unknown
    CHECK(SAID("") && !lan_error_is_left());
    skipped_ns += PEER_NS;   // that was a real error: long over
    MEET();
    CHECK(!CLOSE(b));   // leaves the session
    uint64_t wait_until = mono_ms() + 200;
    while (!toast[0] && mono_ms() < wait_until) RECV(a, buf, sizeof buf, 0x80, &from, &len);
    CHECK(SAID("%s") && lan_error_is_left());
    skipped_ns += LEFT_NS;
    CHECK(!lan_error_is_left());   // much later: a real one
    NEW_B();
    MEET();
    CHECK(!CLOSE(b));   // right after an error: says nothing
    wait_until = mono_ms() + 50;
    while (mono_ms() < wait_until) NOTHING(a);
    CHECK(SAID(""));
    skipped_ns += PEER_NS;
    NEW_B();
    MEET();
    lan_say_leaving();   // the window was closed
    MEET();              // b reads the message on the way and passes only the packets to the game
    CHECK(SAID("%s"));
    int logged = left_logs;
    CHECK(SEND(b, leaving, sizeof leaving, &ta) == sizeof leaving);
    MEET();
    CHECK(logged && left_logs == logged && SAID(""));
    CHECK(!CLOSE(b));
    CHECK(lan_error_is_left());   // the game closes sockets before reporting the error
    for (int i = 0; i < SOCKETS - 1; i++) many[i] = SOCKET(2, 2, 17);
    CHECK(many[SOCKETS - 2] > 0);

    CANCEL();   // the end of LAN Play takes every socket with it
    CHECK(!L.left_ns);
    CHECK(!AVAILABLE() && CONFIG() && SOCKET(2, 2, 17) == -1 && SEND(a, "x", 1, &from) == -1 && ERRNO() == E_BADF);
    for (int i = 0; i < SOCKETS; i++) CHECK(!L.sock[i].used);
    L.left_ns = plat_now_ns();
    SUBMIT();
    CHECK(AVAILABLE() == 1 && !lan_error_is_left());
    LanTransport flood = *real;
    flood.recv = flood_recv, flood.wait = flood_wait;
    close_fd_in_hook = SOCKET(2, 2, 17);
    L.sock[close_fd_in_hook - FIRST_FD].t = &flood;
    NOTHING(close_fd_in_hook);
    CHECK(reads == 32 && !waits);
    reads = 0;
    CHECK(RECV(close_fd_in_hook, buf, sizeof buf, 0, &from, &len) == 1 && reads == 65 && waits == 2);
    reads = waits = 0, close_on_read = 2;
    CHECK(RECV(close_fd_in_hook, buf, sizeof buf, 0, &from, &len) == -1 && ERRNO() == E_BADF);
    CHECK(reads == 2 && !waits);
    // closing a socket while blocking in RECV must wake it immediately (20 rounds << 1 s)
    uint64_t t0 = mono_ms();
    for (int i = 0; i < 20; i++) {
        int64_t w = SOCKET(2, 2, 17);
        CHECK(w > 0);
        any.port = 0;
        CHECK(!BIND(w, &any));
        close_fd_in_hook = w;
        away_hook = hook_close_socket;
        uint32_t flen = 16;
        CHECK(RECV(w, buf, sizeof buf, 0, &from, &flen) == -1 && ERRNO() == E_BADF);
    }
    CHECK(mono_ms() - t0 < 500u);
    LOCAL(0);
    CHECK(!AVAILABLE() && !L.sock[0].used);
    SUBMIT();
    CHECK(!AVAILABLE());
    printf(bad ? "%d checks failed\n" : "LAN Play functions passed\n", bad);
    return bad != 0;
}

#endif
