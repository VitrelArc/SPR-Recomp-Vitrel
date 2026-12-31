// The network of LAN Play (runtime/platform/lan.c) outside the game; tests/lan_test.py builds and runs it.
//   lan_test                     the address rules, then two sockets of this machine that find each other
//   lan_test net                 the network it would use
//   lan_test host <port> <s>     answers whoever asks on port, for s seconds
//   lan_test join <port> <s>     asks by broadcast, then talks to the host that answered (two machines)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "platform/lan.h"

static int bad;
#define CHECK(x) ((x) ? (void)0 : (void)(bad++, printf("line %d: %s\n", __LINE__, #x)))

static uint32_t ip(const char *s) {
    uint32_t v = 0;
    if (!lan_parse(s, &v)) printf("bad address %s\n", s), bad++;
    return v;
}

static void rules(void) {
    uint32_t v;
    char b[16];
    CHECK(lan_parse("192.168.1.20", &v) && v == 0xc0a80114);
    CHECK(!strcmp(lan_text(v, b), "192.168.1.20"));
    static const char *const wrong[] = {"", "1.2.3", "1.2.3.4.5", "256.1.1.1", "1..2.3", "a.b.c.d", "1.2.3.4 ", "0001.2.3.4"};
    for (size_t i = 0; i < sizeof wrong / sizeof *wrong; i++) CHECK(!lan_parse(wrong[i], &v));

    CHECK(lan_private(ip("10.0.0.1")) && lan_private(ip("172.16.0.1")) && lan_private(ip("172.31.255.1")));
    CHECK(lan_private(ip("192.168.0.1")) && lan_private(ip("169.254.3.4")));
    CHECK(!lan_private(ip("8.8.8.8")) && !lan_private(ip("172.32.0.1")) && !lan_private(ip("172.15.0.1")));
    CHECK(!lan_private(ip("192.169.0.1")) && !lan_private(ip("100.64.0.1")) && !lan_private(ip("127.0.0.1")));
    CHECK(!lan_private(ip("224.0.0.1")) && !lan_private(0) && !lan_private(~0u));

    LanNet n = {.addr = ip("192.168.1.20"), .mask = ip("255.255.255.0")};
    CHECK(lan_net_ok(&n) && lan_broadcast(&n) == ip("192.168.1.255"));
    CHECK(lan_target(&n, ip("192.168.1.7")) == ip("192.168.1.7"));
    CHECK(lan_target(&n, ip("192.168.1.255")) == ip("192.168.1.255"));
    CHECK(lan_target(&n, ~0u) == ip("192.168.1.255"));
    CHECK(!lan_target(&n, ip("192.168.1.0")) && !lan_target(&n, 0));
    CHECK(!lan_target(&n, ip("192.168.2.7")));      // a private address of another network
    CHECK(!lan_target(&n, ip("8.8.8.8")) && !lan_target(&n, ip("127.0.0.1")) && !lan_target(&n, ip("224.0.0.251")));
    CHECK(lan_source_ok(&n, ip("192.168.1.7")) && !lan_source_ok(&n, ip("192.168.1.255")));
    CHECK(!lan_source_ok(&n, ip("10.0.0.1")) && !lan_source_ok(&n, ip("1.1.1.1")) && !lan_source_ok(&n, 0));

    LanNet wide = {.addr = ip("192.168.1.20"), .mask = ip("128.0.0.0")};   // a mask that covers half the internet
    CHECK(!lan_target(&wide, ip("200.1.2.3")) && !lan_target(&wide, ~0u));
    LanNet no[] = {{.addr = ip("80.1.2.3"), .mask = ip("255.255.255.0")}, {.addr = ip("10.0.0.0"), .mask = ip("255.255.255.0")},
                   {.addr = ip("10.0.0.255"), .mask = ip("255.255.255.0")}, {.addr = ip("10.0.0.2"), .mask = ~0u},
                   {.addr = ip("10.0.0.2"), .mask = ip("255.0.255.0")}, {.addr = 0, .mask = 0}};
    for (size_t i = 0; i < sizeof no / sizeof *no; i++) CHECK(!lan_net_ok(&no[i]));
}

static int get(LanSock s, const LanNet *n, char *p, size_t len, uint32_t *from, uint16_t *port, uint32_t ms) {
    return lan_wait(s, ms) ? lan_recv(s, n, p, len, from, port) : -LAN_EAGAIN;
}

static void talk(const LanNet *n) {
    LanSock a = -1, b = -1, c = -1;
    uint16_t pa = 0, pb = 0, port;
    uint32_t from;
    char p[2048];
    CHECK(!lan_open(n, &a) && !lan_open(n, &b) && !lan_open(n, &c));
    CHECK(lan_recv(a, n, p, sizeof p, &from, &port) < 0);
    CHECK(!lan_bind(a, n, &pa) && pa && !lan_bind(b, n, &pb) && pb && pa != pb);
    CHECK(lan_recv(a, n, p, sizeof p, &from, &port) == -LAN_EAGAIN && !lan_wait(a, 20));
    port = pa;
    CHECK(lan_bind(c, n, &port) == -LAN_EADDRINUSE);

    CHECK(lan_send(b, n, "anyone?", 7, ~0u, pa) == 7);                  // found by broadcast
    CHECK(get(a, n, p, sizeof p, &from, &port, 1000) == 7 && !memcmp(p, "anyone?", 7) && from == n->addr && port == pb);
    CHECK(lan_send(a, n, "here", 4, from, port) == 4);                  // answered directly
    CHECK(get(b, n, p, sizeof p, &from, &port, 1000) == 4 && !memcmp(p, "here", 4) && port == pa);
    CHECK(lan_send(a, n, "0123456789", 10, n->addr, pb) == 10);         // cut to the buffer
    CHECK(get(b, n, p, 4, &from, &port, 1000) == 4 && !memcmp(p, "0123", 4));
    CHECK(lan_recv(b, n, p, sizeof p, &from, &port) == -LAN_EAGAIN);
    CHECK(lan_send(a, n, "", 0, n->addr, pb) == 0 && get(b, n, p, sizeof p, &from, &port, 1000) == 0);

    CHECK(lan_send(a, n, "x", 1, ip("8.8.8.8"), 53) == -LAN_ENETUNREACH);
    CHECK(lan_send(a, n, "x", 1, ip("127.0.0.1"), pb) == -LAN_ENETUNREACH);
    CHECK(lan_send(a, n, p, 70000, n->addr, pb) == -LAN_EMSGSIZE);

    lan_close(b);                                                       // the other player leaves
    for (int i = 0; i < 3; i++) CHECK(lan_send(a, n, "bye", 3, n->addr, pb) >= -LAN_EAGAIN);
    CHECK(lan_recv(a, n, p, sizeof p, &from, &port) == -LAN_EAGAIN);
    lan_close(a);
    lan_close(c);
    CHECK(!lan_open(n, &a) && !lan_open(n, &b) && !lan_reuse(a) && !lan_reuse(b));
    CHECK(!lan_buffer(a, 1, 1 << 18) && !lan_buffer(a, 0, 1 << 18));
    port = 0;
    CHECK(!lan_bind(a, n, &port) && !lan_bind(b, n, &port));            // a shared port
    lan_wake(a);
    CHECK(lan_wait(a, 5000) == 1 && lan_wait(a, 5000) == 1);            // permanent wake returns at once
    CHECK(lan_recv(a, n, p, sizeof p, &from, &port) == -LAN_EAGAIN);
    lan_close(a);
    lan_close(b);
}

static int machine(const LanNet *n, int host, uint16_t port, int seconds) {
    LanSock s;
    uint16_t mine = host ? port : 0, from_port;
    uint32_t from, peer = 0;
    char p[256], b[16];
    int answered = 0;
    if (lan_open(n, &s) || lan_bind(s, n, &mine)) return printf("no socket\n"), 1;
    for (time_t end = time(NULL) + seconds; time(NULL) < end && answered < 5;) {
        if (!host) {
            if (lan_send(s, n, "lan-test?", 9, peer ? peer : ~0u, port) != 9) printf("send failed\n");
        }
        int r = get(s, n, p, sizeof p, &from, &from_port, 250);
        if (host && r == 9 && !memcmp(p, "lan-test?", 9)) {
            printf("asked by %s:%u\n", lan_text(from, b), from_port);
            lan_send(s, n, "lan-test!", 9, from, from_port);
        } else if (!host && r == 9 && !memcmp(p, "lan-test!", 9)) {
            printf("answered by %s:%u\n", lan_text(from, b), from_port);
            peer = from, answered++;
        }
        fflush(stdout);
    }
    lan_close(s);
    return !host && answered < 5;
}

int main(int argc, char **argv) {
    LanNet n;
    char why[128], a[16], m[16], g[16];
    int have = lan_find(&n, 0, why, sizeof why);
    if (argc > 1 && !have) return printf("%s\n", why), 1;
    if (argc > 1 && !strcmp(argv[1], "net"))
        return printf("%s, address %s, mask %s, router %s\n", n.name, lan_text(n.addr, a), lan_text(n.mask, m), lan_text(n.gateway, g)), 0;
    if (argc > 3) return machine(&n, !strcmp(argv[1], "host"), (uint16_t)atoi(argv[2]), atoi(argv[3]));
    rules();
    LanNet x;
    CHECK(!lan_find(&x, ip("10.255.254.253"), why, sizeof why) && strstr(why, "lan_addr") && !strstr(why, "10.255"));
    if (have) {
        CHECK(lan_find(&x, n.addr, why, sizeof why) && x.addr == n.addr);
        talk(&n);
    } else printf("the sockets were not tested: %s\n", why);
    printf(bad ? "%d checks failed\n" : "LAN checks passed\n", bad);
    return bad != 0;
}
