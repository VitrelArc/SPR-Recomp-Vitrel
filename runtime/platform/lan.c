// UDP in the player's own network (lan.h). Windows' socket libraries are loaded when LAN Play starts and not before, so a
// game that never uses it loads no network code and the setup program's link stays as it is.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)   // mstcpip.h, which MinGW leaves it out of
#endif
#else
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lan.h"

// ---- the rules
int lan_private(uint32_t a) {
    return a >> 24 == 10 || a >> 20 == 0xac1 || a >> 16 == 0xc0a8 || a >> 16 == 0xa9fe;
}

int lan_net_ok(const LanNet *n) {
    uint32_t host = ~n->mask;
    return lan_private(n->addr) && !(host & (host + 1)) && host >= 3 && (n->addr & host) && (n->addr & host) != host;
}

uint32_t lan_target(const LanNet *n, uint32_t to) {
    if (to == 0xffffffffu) to = lan_broadcast(n);
    return lan_private(to) && (to & n->mask) == (n->addr & n->mask) && (to & ~n->mask) ? to : 0;
}

int lan_source_ok(const LanNet *n, uint32_t from) { return from != lan_broadcast(n) && lan_target(n, from) != 0; }

int lan_parse(const char *s, uint32_t *addr) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        unsigned b = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9' && digits < 3) b = b * 10 + (unsigned)(*s++ - '0'), digits++;
        if (!digits || b > 255 || *s != (i < 3 ? '.' : 0)) return 0;
        s++;
        v = v << 8 | b;
    }
    *addr = v;
    return 1;
}

const char *lan_text(uint32_t a, char buf[16]) {
    snprintf(buf, 16, "%u.%u.%u.%u", a >> 24, a >> 16 & 255, a >> 8 & 255, a & 255);
    return buf;
}

// Which of two usable networks is taken (rank: smaller is better).
static void consider(LanNet *best, unsigned *best_rank, const LanNet *n, unsigned rank, uint32_t want) {
    if (!lan_net_ok(n) || (want && n->addr != want) || rank >= *best_rank) return;
    *best = *n;
    *best_rank = rank;
}

static int found(unsigned rank, uint32_t want, char *why, size_t n) {
    if (rank != ~0u) return 1;
    if (want) snprintf(why, n, "no adapter has the address set with lan_addr");   // the address itself stays out of the log
    else snprintf(why, n, "no adapter is connected to a home network");
    return 0;
}

// ---- transports
enum { MORE = 8 };
static const LanTransport *more[MORE];

void lan_transport_add(const LanTransport *t) {
    for (int i = 0; i < MORE; i++)
        if (!more[i]) { more[i] = t; return; }
    abort();
}

static const char *chosen;
void lan_choose(const char *name) { __atomic_store_n(&chosen, name, __ATOMIC_RELEASE); }
const char *lan_chosen(const char *otherwise) {
    const char *name = __atomic_load_n(&chosen, __ATOMIC_ACQUIRE);
    return name ? name : otherwise;
}

const LanTransport *lan_transport(const char *name) {
    static const LanTransport own = {.name = "lan", .find = lan_find, .open = lan_open, .close = lan_close, .reuse = lan_reuse,
                                     .buffer = lan_buffer, .bind = lan_bind, .send = lan_send, .recv = lan_recv,
                                     .wait = lan_wait, .wake = lan_wake};
    if (!name || !*name || !strcmp(name, own.name)) return &own;
    for (int i = 0; i < MORE && more[i]; i++)
        if (!strcmp(name, more[i]->name)) return more[i];
    return NULL;
}

#ifdef _WIN32
// ---- Windows
#define WS(X) X(WSAStartup) X(WSAGetLastError) X(WSAIoctl) X(WSAPoll) X(socket) X(closesocket) X(ioctlsocket) X(setsockopt) \
    X(getsockopt) X(bind) X(connect) X(getsockname) X(send) X(sendto) X(recvfrom)
static struct {
#define X(f) __typeof__(&f) f;
    WS(X)
#undef X
    __typeof__(&GetAdaptersAddresses) GetAdaptersAddresses;
    int ready;
} W;

static INIT_ONCE w_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK load_once(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once, (void)param, (void)ctx;
    HMODULE ws = LoadLibraryExW(L"ws2_32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE ip = LoadLibraryExW(L"iphlpapi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    WSADATA data;
    if (!ws || !ip) return TRUE;
#define X(f) if (!(W.f = (__typeof__(W.f))(void *)GetProcAddress(ws, #f))) return TRUE;
    WS(X)
#undef X
    W.GetAdaptersAddresses = (__typeof__(W.GetAdaptersAddresses))(void *)GetProcAddress(ip, "GetAdaptersAddresses");
    W.ready = W.GetAdaptersAddresses && !W.WSAStartup(MAKEWORD(2, 2), &data);
    return TRUE;
}

static int load(void) {
    InitOnceExecuteOnce(&w_once, load_once, NULL, NULL);
    return W.ready;
}

static uint32_t swap32(uint32_t v) { return __builtin_bswap32(v); }
static uint16_t swap16(uint16_t v) { return __builtin_bswap16(v); }

int lan_find(LanNet *out, uint32_t want, char *why, size_t n) {
    ULONG size = 32 * 1024, r = ERROR_BUFFER_OVERFLOW;
    IP_ADAPTER_ADDRESSES *all = NULL;
    unsigned rank = ~0u;
    if (!load()) {
        snprintf(why, n, "Windows' network functions are not available");
        return 0;
    }
    for (int i = 0; i < 4 && r == ERROR_BUFFER_OVERFLOW; i++) {
        free(all);
        if (!(all = malloc(size))) break;
        r = W.GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                   GAA_FLAG_SKIP_DNS_SERVER, NULL, all, &size);
    }
    for (IP_ADAPTER_ADDRESSES *a = r == NO_ERROR ? all : NULL; a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        LanNet net = {0};
        for (IP_ADAPTER_GATEWAY_ADDRESS *g = a->FirstGatewayAddress; g && !net.gateway; g = g->Next)
            if (g->Address.lpSockaddr->sa_family == AF_INET)
                net.gateway = swap32(((SOCKADDR_IN *)g->Address.lpSockaddr)->sin_addr.s_addr);
        // a cable or Wi-Fi with a router first; VPN and virtual machine adapters have another type or no router
        unsigned at = (net.gateway ? 0 : 200000) + (a->IfType == IF_TYPE_ETHERNET_CSMACD || a->IfType == IF_TYPE_IEEE80211 ? 0 : 100000) +
                      (a->Ipv4Metric < 99999 ? a->Ipv4Metric : 99999);
        WideCharToMultiByte(CP_UTF8, 0, a->FriendlyName, -1, net.name, sizeof net.name - 1, NULL, NULL);
        for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u; u = u->Next) {
            if (u->Address.lpSockaddr->sa_family != AF_INET || u->OnLinkPrefixLength < 1 || u->OnLinkPrefixLength > 32) continue;
            net.addr = swap32(((SOCKADDR_IN *)u->Address.lpSockaddr)->sin_addr.s_addr);
            net.mask = 0xffffffffu << (32 - u->OnLinkPrefixLength);
            consider(out, &rank, &net, at, want);
        }
    }
    free(all);
    return found(rank, want, why, n);
}

static int fault(void) {
    switch (W.WSAGetLastError()) {
    case WSAEWOULDBLOCK: return -LAN_EAGAIN;
    case WSAEACCES: return -LAN_EACCES;
    case WSAEMFILE: return -LAN_EMFILE;
    case WSAEMSGSIZE: return -LAN_EMSGSIZE;
    case WSAEADDRINUSE: return -LAN_EADDRINUSE;
    case WSAEADDRNOTAVAIL: return -LAN_EADDRNOTAVAIL;
    case WSAENETDOWN: case WSANOTINITIALISED: return -LAN_ENETDOWN;
    case WSAENETUNREACH: case WSAEHOSTUNREACH: return -LAN_ENETUNREACH;
    case WSAENOBUFS: return -LAN_ENOBUFS;
    default: return -LAN_EINVAL;
    }
}

// A socket and what wakes a wait on it: a second one that is connected to itself inside this machine, because WSAPoll
// waits for sockets only. INVALID_SOCKET when there is none; a wait then ends with its time.
typedef struct { SOCKET s, wake; int woken; } Udp;
static Udp *udp(LanSock s) { return (Udp *)s; }

static SOCKET wake_open(void) {
    SOCKADDR_IN a = {.sin_family = AF_INET, .sin_addr.s_addr = swap32(INADDR_LOOPBACK)};
    int len = sizeof a;
    u_long on = 1;
    DWORD one = 1;
    SOCKET w = W.socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (w == INVALID_SOCKET) return w;
    if (!W.setsockopt(w, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&one, sizeof one) &&
        !W.bind(w, (SOCKADDR *)&a, sizeof a) && !W.getsockname(w, (SOCKADDR *)&a, &len) &&
        !W.connect(w, (SOCKADDR *)&a, sizeof a) && !W.ioctlsocket(w, FIONBIO, &on))
        return w;
    W.closesocket(w);
    return INVALID_SOCKET;
}

int lan_open(const LanNet *net, LanSock *out) {
    if (!load()) return -LAN_ENETDOWN;
    SOCKET s = W.socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return fault();
    u_long on = 1;
    DWORD one = 1, off = 0, got;
    (void)net;
    if (W.ioctlsocket(s, FIONBIO, &on) || W.setsockopt(s, SOL_SOCKET, SO_BROADCAST, (char *)&one, sizeof one) ||
        W.setsockopt(s, IPPROTO_IP, IP_TTL, (char *)&one, sizeof one)) {
        int e = fault();
        W.closesocket(s);
        return e;
    }
    // Without this a player who left (his system answers "port unreachable") makes the next receive fail.
    W.WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &got, NULL, NULL);
    Udp *u = malloc(sizeof *u);
    if (!u) { W.closesocket(s); return -LAN_ENOBUFS; }
    *u = (Udp){s, wake_open(), 0};
    *out = (LanSock)u;
    return 0;
}

void lan_close(LanSock s) {
    Udp *u = udp(s);
    W.closesocket(u->s);
    if (u->wake != INVALID_SOCKET) W.closesocket(u->wake);
    free(u);
}

int lan_reuse(LanSock s) {
    DWORD one = 1;
    return W.setsockopt(udp(s)->s, SOL_SOCKET, SO_REUSEADDR, (char *)&one, sizeof one) ? fault() : 0;
}

int lan_buffer(LanSock s, int receive, int bytes) {
    int have = 0, len = sizeof have, option = receive ? SO_RCVBUF : SO_SNDBUF;
    if (!W.getsockopt(udp(s)->s, SOL_SOCKET, option, (char *)&have, &len) && have >= bytes) return 0;
    return W.setsockopt(udp(s)->s, SOL_SOCKET, option, (char *)&bytes, sizeof bytes) ? fault() : 0;
}

int lan_bind(LanSock s, const LanNet *net, uint16_t *port) {
    // Windows hands a socket bound to one address the broadcasts of that subnet too
    SOCKADDR_IN a = {.sin_family = AF_INET, .sin_port = swap16(*port), .sin_addr.s_addr = swap32(net->addr)};
    int len = sizeof a;
    if (W.bind(udp(s)->s, (SOCKADDR *)&a, sizeof a) || W.getsockname(udp(s)->s, (SOCKADDR *)&a, &len)) return fault();
    *port = swap16(a.sin_port);
    return 0;
}

static int raw_send(LanSock s, const void *p, size_t len, uint32_t to, uint16_t port) {
    SOCKADDR_IN a = {.sin_family = AF_INET, .sin_port = swap16(port), .sin_addr.s_addr = swap32(to)};
    int r = W.sendto(udp(s)->s, p, (int)len, 0, (SOCKADDR *)&a, sizeof a);
    return r < 0 ? fault() : r;
}

static int raw_recv(LanSock s, void *p, size_t len, uint32_t *from, uint16_t *port) {
    SOCKADDR_IN a = {0};
    int al = sizeof a, r = W.recvfrom(udp(s)->s, p, (int)len, 0, (SOCKADDR *)&a, &al);
    *from = swap32(a.sin_addr.s_addr);
    *port = swap16(a.sin_port);
    if (r >= 0) return r;
    int e = W.WSAGetLastError();
    if (e == WSAEMSGSIZE) return (int)len;   // cut to the buffer, as on the console
    return e == WSAECONNRESET || e == WSAENETRESET ? -LAN_EAGAIN : fault();
}

int lan_wait(LanSock s, uint32_t ms) {
    Udp *u = udp(s);
    if (__atomic_load_n(&u->woken, __ATOMIC_ACQUIRE)) return 1;
    WSAPOLLFD p[2] = {{.fd = u->s, .events = POLLRDNORM}, {.fd = u->wake, .events = POLLRDNORM}};
    if (W.WSAPoll(p, u->wake == INVALID_SOCKET ? 1 : 2, (INT)ms) <= 0) return 0;
    char b;
    if (u->wake != INVALID_SOCKET && p[1].revents && !__atomic_load_n(&u->woken, __ATOMIC_ACQUIRE))
        W.recvfrom(u->wake, &b, 1, 0, NULL, NULL);
    return p[0].revents || __atomic_load_n(&u->woken, __ATOMIC_ACQUIRE);
}

void lan_wake(LanSock s) {   // never read again once woken, so every present or later wait returns at once
    Udp *u = udp(s);
    __atomic_store_n(&u->woken, 1, __ATOMIC_RELEASE);
    if (u->wake != INVALID_SOCKET) W.send(u->wake, "", 1, 0);
}
#else
// ---- Linux and macOS
// The default route's adapter: rank by its metric. Only Linux has the file; elsewhere every adapter ranks alike.
static unsigned route_rank(const char *name, uint32_t *gateway) {
    unsigned best = 100000;
    FILE *f = fopen("/proc/net/route", "r");
    char line[256], dev[64];
    unsigned dest, gw, flags, ref, use, metric, mask;
    while (f && fgets(line, sizeof line, f))
        if (sscanf(line, "%63s %x %x %x %u %u %u %x", dev, &dest, &gw, &flags, &ref, &use, &metric, &mask) == 8 && !dest &&
            !mask && !strcmp(dev, name) && metric < best) {
            best = metric;
            *gateway = ntohl(gw);
        }
    if (f) fclose(f);
    return best;
}

int lan_find(LanNet *out, uint32_t want, char *why, size_t n) {
    struct ifaddrs *all;
    unsigned rank = ~0u;
    if (getifaddrs(&all)) {
        snprintf(why, n, "the system does not list its adapters (%s)", strerror(errno));
        return 0;
    }
    for (struct ifaddrs *a = all; a; a = a->ifa_next) {
        const unsigned need = IFF_UP | IFF_RUNNING | IFF_BROADCAST;
        if (!a->ifa_addr || !a->ifa_netmask || a->ifa_addr->sa_family != AF_INET || (a->ifa_flags & need) != need ||
            (a->ifa_flags & IFF_LOOPBACK))
            continue;
        LanNet net = {.addr = ntohl(((struct sockaddr_in *)a->ifa_addr)->sin_addr.s_addr),
                      .mask = ntohl(((struct sockaddr_in *)a->ifa_netmask)->sin_addr.s_addr)};
        snprintf(net.name, sizeof net.name, "%s", a->ifa_name);
        unsigned at = route_rank(a->ifa_name, &net.gateway);
        consider(out, &rank, &net, at, want);
    }
    freeifaddrs(all);
    return found(rank, want, why, n);
}

static int fault(void) {
    switch (errno) {
    case EAGAIN: case EINTR: return -LAN_EAGAIN;
    case EACCES: case EPERM: return -LAN_EACCES;
    case EMFILE: case ENFILE: return -LAN_EMFILE;
    case EMSGSIZE: return -LAN_EMSGSIZE;
    case EADDRINUSE: return -LAN_EADDRINUSE;
    case EADDRNOTAVAIL: return -LAN_EADDRNOTAVAIL;
    case ENETDOWN: return -LAN_ENETDOWN;
    case ENETUNREACH: case EHOSTUNREACH: return -LAN_ENETUNREACH;
    case ENOBUFS: case ENOMEM: return -LAN_ENOBUFS;
    default: return -LAN_EINVAL;
    }
}

// A socket and the pipe that wakes a wait on it; -1 when there is none (poll skips it): a wait then ends with its time.
typedef struct { int s, wake[2]; } Udp;
static Udp *udp(LanSock s) { return (Udp *)s; }

static void wake_open(int w[2]) {
    if (pipe(w)) { w[0] = w[1] = -1; return; }
    for (int i = 0; i < 2; i++)
        if (fcntl(w[i], F_SETFD, FD_CLOEXEC) || fcntl(w[i], F_SETFL, O_NONBLOCK)) errno = 0;
}

int lan_open(const LanNet *net, LanSock *out) {
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP), one = 1;
    if (s < 0) return fault();
    if (fcntl(s, F_SETFD, FD_CLOEXEC) || fcntl(s, F_SETFL, O_NONBLOCK) || setsockopt(s, SOL_SOCKET, SO_BROADCAST, &one, sizeof one) ||
        setsockopt(s, IPPROTO_IP, IP_TTL, &one, sizeof one)) {
        int e = fault();
        close(s);
        return e;
    }
    // Only this adapter, where the system lets an ordinary program ask for it; lan_recv checks the sender anyway.
#ifdef SO_BINDTODEVICE
    if (setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, net->name, (socklen_t)strlen(net->name) + 1)) errno = 0;
#elif defined(IP_BOUND_IF)
    unsigned index = if_nametoindex(net->name);
    if (index && setsockopt(s, IPPROTO_IP, IP_BOUND_IF, &index, sizeof index)) errno = 0;
#else
    (void)net;
#endif
    Udp *u = malloc(sizeof *u);
    if (!u) { close(s); return -LAN_ENOBUFS; }
    u->s = s;
    wake_open(u->wake);
    *out = (LanSock)u;
    return 0;
}

void lan_close(LanSock s) {
    Udp *u = udp(s);
    close(u->s);
    for (int i = 0; i < 2; i++)
        if (u->wake[i] >= 0) close(u->wake[i]);
    free(u);
}

int lan_reuse(LanSock s) {
    int one = 1;
    return setsockopt(udp(s)->s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) ||
           setsockopt(udp(s)->s, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one) ? fault() : 0;
}

int lan_buffer(LanSock s, int receive, int bytes) {
    int have = 0, option = receive ? SO_RCVBUF : SO_SNDBUF;
    socklen_t len = sizeof have;
    if (!getsockopt(udp(s)->s, SOL_SOCKET, option, &have, &len) && have >= bytes) return 0;
    return setsockopt(udp(s)->s, SOL_SOCKET, option, &bytes, sizeof bytes) ? fault() : 0;
}

int lan_bind(LanSock s, const LanNet *net, uint16_t *port) {
    // a socket bound to the adapter's own address would not get broadcasts here, so it takes any
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(*port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    socklen_t len = sizeof a;
    (void)net;
    if (bind(udp(s)->s, (struct sockaddr *)&a, sizeof a) || getsockname(udp(s)->s, (struct sockaddr *)&a, &len)) return fault();
    *port = ntohs(a.sin_port);
    return 0;
}

static int raw_send(LanSock s, const void *p, size_t len, uint32_t to, uint16_t port) {
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(to)};
    ssize_t r = sendto(udp(s)->s, p, len, 0, (struct sockaddr *)&a, sizeof a);
    return r < 0 ? fault() : (int)r;
}

static int raw_recv(LanSock s, void *p, size_t len, uint32_t *from, uint16_t *port) {
    struct sockaddr_in a = {0};
    socklen_t al = sizeof a;
    ssize_t r = recvfrom(udp(s)->s, p, len, 0, (struct sockaddr *)&a, &al);
    if (r < 0) return errno == ECONNREFUSED ? -LAN_EAGAIN : fault();
    *from = ntohl(a.sin_addr.s_addr);
    *port = ntohs(a.sin_port);
    return (int)r;
}

int lan_wait(LanSock s, uint32_t ms) {
    struct pollfd p[2] = {{.fd = udp(s)->s, .events = POLLIN}, {.fd = udp(s)->wake[0], .events = POLLIN}};
    return poll(p, 2, (int)ms) > 0;
}

void lan_wake(LanSock s) {   // never read again, so it stays woken
    if (udp(s)->wake[1] >= 0 && write(udp(s)->wake[1], "", 1) < 0) errno = 0;
}
#endif

// ---- both
int lan_send(LanSock s, const LanNet *net, const void *p, size_t len, uint32_t to, uint16_t port) {
    uint32_t at = lan_target(net, to);
    if (!at) return -LAN_ENETUNREACH;
    if (len > 65507) return -LAN_EMSGSIZE;
    return raw_send(s, p, len, at, port);
}

int lan_recv(LanSock s, const LanNet *net, void *p, size_t len, uint32_t *from, uint16_t *port) {
    for (int dropped = 0; dropped < 64; dropped++) {
        int r = raw_recv(s, p, len > 65536 ? 65536 : len, from, port);
        if (r < 0 || lan_source_ok(net, *from)) return r;
    }
    return -LAN_EAGAIN;
}
