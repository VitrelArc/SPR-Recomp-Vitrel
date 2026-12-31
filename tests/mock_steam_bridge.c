// Standalone test-only IPC mock bridge speaking runtime/platform/steam_bridge_proto.h over stdin/stdout.
// Bridges two local test processes exclusively on 127.0.0.1 (IP_TTL = 1) with configurable fault injection so
// steam_bridge_test.c exercises the real PlatChild IPC pipeline end-to-end without Steamworks.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <fcntl.h>
#include <io.h>
typedef SOCKET MockSocket;
typedef int MockAddrLen;
#define MOCK_INVALID INVALID_SOCKET
#define mock_close closesocket
#define mock_sleep_ms(ms) Sleep(ms)
static uint64_t mock_now_ms(void) { return GetTickCount64(); }
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
typedef int MockSocket;
typedef socklen_t MockAddrLen;
#define MOCK_INVALID (-1)
#define mock_close close
static void mock_sleep_ms(uint32_t ms) { usleep((useconds_t)ms * 1000u); }
static uint64_t mock_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
#endif

#include "mock_block.h"
#include "platform/steam_bridge_proto.h"

#define MOCK_HOST UINT64_C(0x1000000000000042)
#define MOCK_JOIN UINT64_C(0x2000000000000042)

enum {
    MOCK_TOKEN = 16,
    MOCK_WIRE_HEADER = 20,
    MOCK_CMD_QUEUE = 64,

    MOCK_HELLO = 1,
    MOCK_ACCEPT = 2,
    MOCK_REJECT = 3,
    MOCK_DATA = 4,
    MOCK_LEAVE = 5,
    MOCK_REMOVED = 6
};

typedef struct {
    uint16_t type;
    uint32_t len;
    uint8_t body[SPRB_BODY_MAX];
} InCmd;

static struct {
#ifdef _WIN32
    CRITICAL_SECTION lock;
#else
    pthread_mutex_t lock;
#endif
    InCmd q[MOCK_CMD_QUEUE];
    unsigned head, count;
    int eof;
} inq;

static void q_lock(void) {
#ifdef _WIN32
    EnterCriticalSection(&inq.lock);
#else
    pthread_mutex_lock(&inq.lock);
#endif
}

static void q_unlock(void) {
#ifdef _WIN32
    LeaveCriticalSection(&inq.lock);
#else
    pthread_mutex_unlock(&inq.lock);
#endif
}

static int read_raw(uint8_t *buf, size_t cap) {
#ifdef _WIN32
    int n = _read(_fileno(stdin), buf, (unsigned)cap);
    return n;
#else
    ssize_t n;
    do n = read(STDIN_FILENO, buf, cap);
    while (n < 0 && errno == EINTR);
    return (int)n;
#endif
}

static int write_all(const void *buf, size_t len) {
    const uint8_t *p = buf;
    size_t sent = 0;
    while (sent < len) {
#ifdef _WIN32
        int n = _write(_fileno(stdout), p + sent, (unsigned)(len - sent));
        if (n <= 0) return 0;
        sent += (size_t)n;
#else
        ssize_t n = write(STDOUT_FILENO, p + sent, len - sent);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        sent += (size_t)n;
#endif
    }
    return 1;
}

static void reader_loop(void) {
    uint8_t buf[2 * SPRB_FRAME_MAX];
    size_t have = 0;
    for (;;) {
        int n = read_raw(buf + have, sizeof buf - have);
        if (n <= 0) break;
        have += (size_t)n;
        size_t at = 0;
        SprbFrame f;
        int r;
        while ((r = sprb_next(buf + at, have - at, 0, &f)) > 0) {
            q_lock();
            if (inq.count < MOCK_CMD_QUEUE) {
                unsigned idx = (inq.head + inq.count++) % MOCK_CMD_QUEUE;
                inq.q[idx].type = f.type;
                inq.q[idx].len = f.len;
                if (f.len) memcpy(inq.q[idx].body, f.body, f.len);
            }
            q_unlock();
            at += (size_t)r;
        }
        if (r < 0) break;
        memmove(buf, buf + at, have - at);
        have -= at;
    }
    q_lock();
    inq.eof = 1;
    q_unlock();
}

#ifdef _WIN32
static DWORD WINAPI reader_thread(LPVOID arg) { (void)arg; reader_loop(); return 0; }
#else
static void *reader_thread(void *arg) { (void)arg; reader_loop(); return NULL; }
#endif

static int pop_cmd(InCmd *out) {
    q_lock();
    if (inq.count) {
        *out = inq.q[inq.head];
        inq.head = (inq.head + 1) % MOCK_CMD_QUEUE;
        inq.count--;
        q_unlock();
        return 1;
    }
    int eof = inq.eof;
    q_unlock();
    return eof ? -1 : 0;
}

static int send_frame(const uint8_t *buf, uint32_t len) {
    return len && write_all(buf, len);
}

static int emit_ack(uint64_t self) {
    uint8_t out[SPRB_FRAME_MAX];
    return send_frame(out, sprb_put_u64(out, SPRB_HELLO_ACK, self));
}

static int emit_state(uint32_t epoch, uint32_t mode, uint64_t owner, const uint64_t slots[4]) {
    uint8_t out[SPRB_FRAME_MAX];
    SprbLobby s = {.epoch = epoch, .mode = mode, .owner_id = owner, .slot_count = SPRB_SLOTS};
    memcpy(s.slots, slots, sizeof s.slots);
    return send_frame(out, sprb_put_lobby(out, &s));
}

static int emit_recv(uint64_t from, const void *data, uint32_t len) {
    uint8_t out[SPRB_FRAME_MAX];
    return send_frame(out, sprb_put_data(out, SPRB_RECV_MSG, from, data, len));
}

static int emit_gone(void) {
    uint8_t out[SPRB_FRAME_MAX];
    return send_frame(out, sprb_put(out, SPRB_LOBBY_GONE, NULL, 0));
}

static int emit_err(uint32_t code) {
    uint8_t out[SPRB_FRAME_MAX];
    return send_frame(out, sprb_put_error(out, code));
}

// ---- Loopback UDP wire between two mock bridge instances

typedef struct {
    MockSocket sock;
    struct sockaddr_in remote;
    uint8_t token[MOCK_TOKEN];
    uint64_t self, peer;
    uint64_t slots[4];
    uint32_t epoch, mode;
    int host, active, allowed, joined, injected, access;
    uint64_t last_state_ms, last_hello_ms;
    const char *fault;
} MockBridge;

static struct sockaddr_in loop_addr(uint16_t port) {
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

static int parse_u16(const char **p, uint16_t *out) {
    unsigned v = 0, d = 0;
    while (**p >= '0' && **p <= '9') {
        if (++d > 5) return 0;
        v = v * 10 + (unsigned)(*(*p)++ - '0');
        if (v > 65535) return 0;
    }
    if (!d || v < 1024) return 0;
    *out = (uint16_t)v;
    return 1;
}

static int parse_hex(const char *s, uint8_t *out, size_t n) {
    if (!s || strlen(s) != n * 2) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned v = 0;
        for (int k = 0; k < 2; k++) {
            char c = s[2 * i + (size_t)k];
            unsigned h;
            if (c >= '0' && c <= '9') h = (unsigned)(c - '0');
            else if (c >= 'a' && c <= 'f') h = (unsigned)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') h = (unsigned)(c - 'A' + 10);
            else return 0;
            v = (v << 4) | h;
        }
        out[i] = (uint8_t)v;
    }
    return 1;
}

static int mock_open(MockBridge *m, uint16_t local_port, uint16_t peer_port) {
    if (local_port == peer_port) return 0;
#ifdef _WIN32
    WSADATA d;
    if (WSAStartup(MAKEWORD(2, 2), &d)) return 0;
#endif
    m->sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (m->sock == MOCK_INVALID) return 0;
    int one = 1;
#ifdef _WIN32
    u_long nb = 1;
    if (ioctlsocket(m->sock, FIONBIO, &nb) ||
        setsockopt(m->sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&one, sizeof one))
        goto fail;
#else
    if (fcntl(m->sock, F_SETFD, FD_CLOEXEC) || fcntl(m->sock, F_SETFL, O_NONBLOCK)) goto fail;
#endif
    struct sockaddr_in local = loop_addr(local_port);
    if (setsockopt(m->sock, IPPROTO_IP, IP_TTL, (const char *)&one, sizeof one) ||
        bind(m->sock, (struct sockaddr *)&local, sizeof local))
        goto fail;
    m->remote = loop_addr(peer_port);
    return 1;
fail:
    mock_close(m->sock);
    m->sock = MOCK_INVALID;
    return 0;
}

static int mock_send_wire(MockBridge *m, unsigned kind, const void *data, size_t n) {
    uint8_t pkt[MOCK_WIRE_HEADER + SPRB_DATA_MAX];
    if (n > SPRB_DATA_MAX || (!data && n)) return 0;
    if (mock_blocked(mock_now_ms())) return 1;   // as a line that loses everything: nobody hears of it
    memcpy(pkt, m->token, MOCK_TOKEN);
    pkt[16] = 1;
    pkt[17] = (uint8_t)kind;
    pkt[18] = (uint8_t)(n >> 8);
    pkt[19] = (uint8_t)n;
    if (n) memcpy(pkt + MOCK_WIRE_HEADER, data, n);
    int r = (int)sendto(m->sock, (const char *)pkt, (int)(MOCK_WIRE_HEADER + n), 0,
                        (const struct sockaddr *)&m->remote, sizeof m->remote);
    return r == (int)(MOCK_WIRE_HEADER + n);
}

static int mock_recv_wire(MockBridge *m, unsigned *kind, uint8_t *payload, size_t *size) {
    uint8_t pkt[MOCK_WIRE_HEADER + SPRB_DATA_MAX + 1];
    struct sockaddr_in from = {0};
    MockAddrLen flen = sizeof from;
    int n = (int)recvfrom(m->sock, (char *)pkt, (int)sizeof pkt, 0, (struct sockaddr *)&from, &flen);
    if (n < 0) return 0;
    if ((size_t)flen < sizeof from || from.sin_family != AF_INET ||
        from.sin_addr.s_addr != htonl(INADDR_LOOPBACK) || from.sin_port != m->remote.sin_port ||
        n < MOCK_WIRE_HEADER || n > MOCK_WIRE_HEADER + SPRB_DATA_MAX ||
        memcmp(pkt, m->token, MOCK_TOKEN) || pkt[16] != 1)
        return -1;
    size_t declared = ((size_t)pkt[18] << 8) | pkt[19];
    if (declared != (size_t)n - MOCK_WIRE_HEADER) return -1;
    if (mock_blocked(mock_now_ms())) return -1;
    *kind = pkt[17];
    *size = declared;
    if (declared) memcpy(payload, pkt + MOCK_WIRE_HEADER, declared);
    return 1;
}

static void put16be(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static size_t make_v2_frame(uint8_t *frame, uint32_t epoch, uint16_t dst, int bcast, size_t payload) {
    frame[0] = 0x53;
    frame[1] = (uint8_t)(0x20 | (bcast ? 1 : 0));
    put16be(frame + 2, 49152);
    put16be(frame + 4, dst);
    put16be(frame + 6, (uint16_t)payload);
    put32be(frame + 8, epoch);
    if (payload) memset(frame + 12, 0x5a, payload);
    return 12 + payload;
}

static int inject_fault(MockBridge *m) {
    uint8_t frame[12 + 4097];
    if (m->injected || !m->joined || !m->allowed) return 1;
    m->injected = 1;

    if (!strcmp(m->fault, "none") || !strcmp(m->fault, "hang")) return 1;
    if (!strcmp(m->fault, "malformed")) {
        const uint8_t bad[12] = {0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0};
        return write_all(bad, sizeof bad);
    }
    if (!strcmp(m->fault, "badver")) {
        uint8_t bad[12] = {0};
        sprb_w32(bad, SPRB_MAGIC);
        sprb_w16(bad + 4, SPRB_VERSION + 1);
        sprb_w16(bad + 6, SPRB_LOBBY_GONE);
        sprb_w32(bad + 8, 0);
        return write_all(bad, sizeof bad);
    }
    if (!strcmp(m->fault, "oversize")) {
        // Wire length exceeds SPRB_BODY_MAX -> game IPC client must reject immediately.
        uint8_t hdr[12];
        sprb_w32(hdr, SPRB_MAGIC);
        sprb_w16(hdr + 4, SPRB_VERSION);
        sprb_w16(hdr + 6, SPRB_RECV_MSG);
        sprb_w32(hdr + 8, SPRB_BODY_MAX + 1);
        return write_all(hdr, sizeof hdr);
    }
    if (!strcmp(m->fault, "port")) {
        size_t n = make_v2_frame(frame, m->epoch, 35001, 0, 1);
        return emit_recv(m->peer, frame, (uint32_t)n);
    }
    if (!strcmp(m->fault, "broadcast")) {
        size_t n = make_v2_frame(frame, m->epoch, 49152, 1, 1);
        return emit_recv(m->peer, frame, (uint32_t)n);
    }
    if (!strcmp(m->fault, "stale")) {
        size_t n = make_v2_frame(frame, m->epoch - 1, 49152, 0, 1);
        return emit_recv(m->peer, frame, (uint32_t)n);
    }
    if (!strcmp(m->fault, "flood")) {
        size_t n = make_v2_frame(frame, m->epoch, 49152, 0, 1);
        for (unsigned i = 0; i < 1024; i++)
            if (!emit_recv(m->peer, frame, (uint32_t)n)) return 0;
        return 1;
    }
    if (!strcmp(m->fault, "remap")) {
        m->slots[1] = m->slots[3];
        m->slots[3] = 0;
        return emit_state(m->epoch, m->mode, MOCK_HOST, m->slots);
    }
    if (!strcmp(m->fault, "backepoch")) {
        return emit_state(m->epoch > 1 ? m->epoch - 1 : 0, m->mode, MOCK_HOST, m->slots);
    }
    if (!strcmp(m->fault, "double_hello")) {
        return emit_ack(m->self);
    }
    if (!strcmp(m->fault, "partial")) {
        // Send half a frame header and stall: client's PARTIAL_MS watchdog must drop the link.
        const uint8_t half[6] = {'S', 'P', 'R', 'B', 1, 0};
        return write_all(half, sizeof half);
    }
    return 0;
}

static int permitted_access(uint32_t mode, int access) {
    if (mode == SPRB_LOBBY_FRIENDS) return access == 1 || access == 2;
    if (mode == SPRB_LOBBY_INVITE) return access == 2;
    return 0;
}

static int handle_udp(MockBridge *m) {
    for (unsigned i = 0; i < 32; i++) {
        unsigned kind = 0;
        size_t n = 0;
        uint8_t data[SPRB_DATA_MAX];
        int r = mock_recv_wire(m, &kind, data, &n);
        if (!r) break;
        if (r < 0) continue;

        if (kind == MOCK_HELLO && m->host && m->active) {
            if (n != 1) continue;
            if (!permitted_access(m->mode, data[0])) {
                mock_send_wire(m, MOCK_REJECT, NULL, 0);
                continue;
            }
            if (!m->joined) {
                m->joined = 1;
                m->slots[3] = MOCK_JOIN;   // sparse slot 3 -> 10.240.0.5
                m->epoch++;
                if (!emit_state(m->epoch, m->mode, MOCK_HOST, m->slots)) return 0;
                m->last_state_ms = mock_now_ms();
            }
            uint8_t st[5];
            put32be(st, m->epoch);
            st[4] = (uint8_t)m->mode;
            mock_send_wire(m, MOCK_ACCEPT, st, sizeof st);
            continue;
        }
        if (kind == MOCK_REJECT && !m->host && m->active) {
            emit_err(SPRB_ERR_NOT_ALLOWED);
            return 0;
        }
        if (kind == MOCK_ACCEPT && !m->host && m->active) {
            if (n != 5) continue;
            uint32_t ep = ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) | ((uint32_t)data[2] << 8) | data[3];
            uint32_t mode = data[4];
            if (!ep || ep < m->epoch) continue;
            if (!m->joined || ep != m->epoch) {
                m->joined = 1;
                m->epoch = ep;
                m->mode = mode;
                m->slots[0] = MOCK_HOST;
                m->slots[3] = MOCK_JOIN;
                if (!emit_state(m->epoch, m->mode, MOCK_HOST, m->slots)) return 0;
                m->last_state_ms = mock_now_ms();
            }
            continue;
        }
        if (kind == MOCK_DATA && m->joined && m->allowed) {
            if (n < 12 || n > SPRB_DATA_MAX) continue;
            if (!emit_recv(m->peer, data, (uint32_t)n)) return 0;
            continue;
        }
        if (kind == MOCK_REMOVED && !m->host && m->active) {
            emit_err(SPRB_ERR_REMOVED);
            return 0;
        }
        if (kind == MOCK_LEAVE && !n && m->joined) {
            m->joined = 0;
            m->allowed = 0;
            if (m->host) {
                m->slots[3] = 0;
                m->epoch++;
                if (!emit_state(m->epoch, m->mode, MOCK_HOST, m->slots)) return 0;
                m->last_state_ms = mock_now_ms();
            } else {
                if (!emit_gone()) return 0;
            }
        }
    }
    return 1;
}

static int handle_cmd(MockBridge *m, const InCmd *c) {
    switch (c->type) {
    case SPRB_HELLO:
        if (!strcmp(m->fault, "early_state")) {
            uint8_t out[2 * SPRB_FRAME_MAX];
            SprbLobby s = {.epoch = 1, .mode = SPRB_LOBBY_FRIENDS, .owner_id = MOCK_HOST, .slot_count = SPRB_SLOTS,
                           .slots = {MOCK_HOST, MOCK_JOIN, 0, 0}};
            uint32_t n = sprb_put_u64(out, SPRB_HELLO_ACK, m->self);
            n += sprb_put_lobby(out + n, &s);
            return send_frame(out, n) ? 1 : -1;
        }
        return emit_ack(m->self) ? 1 : -1;
    case SPRB_CREATE_LOBBY: {
        uint32_t mode = sprb_r32(c->body), members = sprb_r32(c->body + 4);
        if (!m->host || m->active || members != SPRB_SLOTS ||
            (mode != SPRB_LOBBY_FRIENDS && mode != SPRB_LOBBY_INVITE))
            return -1;
        m->active = 1;
        m->mode = mode;
        m->epoch = 1;
        m->slots[0] = MOCK_HOST;
        m->last_state_ms = mock_now_ms();
        return emit_state(m->epoch, m->mode, MOCK_HOST, m->slots) ? 1 : -1;
    }
    case SPRB_JOIN_LOBBY:
        if (m->active) return -1;
        {
            uint8_t saw[SPRB_HEADER + 12];
            if (!strcmp(m->fault, "search_none")) return 1;   // Steam sends nothing until the numbers change
            int playing = !strcmp(m->fault, "search_playing");
            if (!write_all(saw, sprb_put_search(saw, 2, 1, !m->host && !playing))) return -1;
            if (playing || !strcmp(m->fault, "search_room")) return 1;
        }
        if (m->host) return 1;   // steam_lobby = auto looks for a friend's lobby first: there is none, and no answer
        m->active = 1;
        m->last_hello_ms = 0;
        return 1;
    case SPRB_OPEN_INVITE_UI:
        return m->host && m->active ? 1 : -1;
    case SPRB_SET_ALLOWED_PEERS: {
        SprbFrame f = {.type = c->type, .len = c->len, .body = c->body};
        uint32_t ep = 0, cnt = 0;
        uint64_t peers[SPRB_SLOTS - 1] = {0};
        if (!sprb_get_allowed(&f, &ep, peers, &cnt)) return -1;
        m->allowed = 0;
        for (uint32_t i = 0; i < cnt; i++)
            if (peers[i] == m->peer && m->joined) m->allowed = 1;
        return 1;
    }
    case SPRB_SEND_UNRELIABLE: {
        uint64_t to = sprb_r64(c->body);
        const uint8_t *payload = c->body + 8;
        uint32_t plen = c->len - 8;
        if (!m->joined || !m->allowed || to != m->peer || plen < 12 || plen > SPRB_DATA_MAX) return 1;
        if (!m->injected && strcmp(m->fault, "none") && strcmp(m->fault, "hang"))
            return inject_fault(m) ? 1 : -1;
        mock_send_wire(m, MOCK_DATA, payload, plen);
        return 1;
    }
    case SPRB_REMOVE_PEER:
        if (!m->host || !m->joined || sprb_r64(c->body) != m->peer) return -1;
        mock_send_wire(m, MOCK_REMOVED, NULL, 0);
        m->joined = m->allowed = 0;
        m->slots[3] = 0;
        m->epoch++;
        m->last_state_ms = mock_now_ms();
        return emit_state(m->epoch, m->mode, MOCK_HOST, m->slots) ? 1 : -1;
    case SPRB_LEAVE_LOBBY:
        mock_send_wire(m, MOCK_LEAVE, NULL, 0);
        m->active = m->joined = m->allowed = 0;
        return 1;
    case SPRB_SHUTDOWN:
        mock_send_wire(m, MOCK_LEAVE, NULL, 0);
        if (!strcmp(m->fault, "hang")) {
            for (;;) mock_sleep_ms(1000);
        }
        return 0;
    default:
        return -1;
    }
}

int main(int argc, char **argv) {
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1) return 2;
    InitializeCriticalSection(&inq.lock);
#else
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) return 2;
    pthread_mutex_init(&inq.lock, NULL);
#endif
    if (argc != 2 || strcmp(argv[1], SPRB_ARGUMENT)) return 2;

    const char *role = getenv("SPR_TEST_ROLE");
    const char *ports = getenv("SPR_TEST_PORTS");
    const char *room_hex = getenv("SPR_TEST_ROOM");
    const char *access = getenv("SPR_TEST_ACCESS");
    const char *fault = getenv("SPR_TEST_FAULT");
    if (!role || !ports || !room_hex || !access || !fault) return 2;

    uint16_t p0 = 0, p1 = 0;
    const char *p = ports;
    if (!parse_u16(&p, &p0) || *p++ != ',' || !parse_u16(&p, &p1) || *p) return 2;

    MockBridge m = {.sock = MOCK_INVALID, .fault = fault};
    if (!parse_hex(room_hex, m.token, MOCK_TOKEN)) return 2;
    if (!strcmp(role, "host")) { m.host = 1; m.self = MOCK_HOST; m.peer = MOCK_JOIN; }
    else if (!strcmp(role, "join")) { m.host = 0; m.self = MOCK_JOIN; m.peer = MOCK_HOST; }
    else return 2;

    if (!strcmp(access, "stranger")) m.access = 0;
    else if (!strcmp(access, "friend")) m.access = 1;
    else if (!strcmp(access, "invited")) m.access = 2;
    else return 2;

    if (!mock_open(&m, m.host ? p0 : p1, m.host ? p1 : p0)) return 3;

#ifdef _WIN32
    HANDLE rt = CreateThread(NULL, 0, reader_thread, NULL, 0, NULL);
    if (!rt) return 3;
    CloseHandle(rt);
#else
    pthread_t rt;
    if (pthread_create(&rt, NULL, reader_thread, NULL)) return 3;
    pthread_detach(rt);
#endif

    int running = 1;
    while (running) {
        for (unsigned i = 0; i < 32; i++) {
            InCmd c;
            int r = pop_cmd(&c);
            if (r < 0) { running = 0; break; }
            if (!r) break;
            int hr = handle_cmd(&m, &c);
            if (hr <= 0) { running = 0; break; }
        }
        if (!running) break;

        if (!handle_udp(&m)) break;

        uint64_t now = mock_now_ms();
        if (!m.host && m.active && !m.joined && now - m.last_hello_ms >= 20) {
            uint8_t a = (uint8_t)m.access;
            mock_send_wire(&m, MOCK_HELLO, &a, 1);
            m.last_hello_ms = now;
        }
        // Keepalive heartbeat (frequent enough for SB_TIME_DIV=20 tests and real 2s cadence).
        if (m.active && (m.host || m.joined) && now - m.last_state_ms >= 100) {
            if (!emit_state(m.epoch, m.mode, MOCK_HOST, m.slots)) break;
            m.last_state_ms = now;
        }
        mock_sleep_ms(1);
    }

    mock_close(m.sock);
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}
