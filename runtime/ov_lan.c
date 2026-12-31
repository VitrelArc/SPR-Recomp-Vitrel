// The game's network functions (nn::nifm, nn::socket, nn::ldn, nn::friends) on the host. Online play does not exist here: there is no
// name lookup, no TCP and no way to an address outside the player's own network, so every such call fails as it does on a
// console without internet, and the game shows its own message.
//
// LAN Play is the exception. Splatoon Raiders carries it for events, hidden behind a button combination; raiders_net.c
// puts it behind the Online Play and Local Play buttons and names the transport (platform/lan.h) of each: the game then asks nifm for the local network instead of the internet and talks to the
// other players with plain UDP. Its connection setup (main+0x318b0a0) calls, for that mode and for no other,
// SetLocalNetworkMode(true), SubmitNetworkRequestAndWait, IsNetworkAvailable. The network is found then and the sockets
// exist from there until CancelNetworkRequest. platform/lan.c keeps every packet inside the subnet.
//
// Local (the console's own wireless, nn::ldn) needs a radio that PCs do not offer: ldn::Initialize says that there is no
// device, for which the game has a message too.
//
// The console shows a communication error whenever another player is gone, also when they simply quit. So a game that is
// quit tells the players of its session first (say_leaving), and theirs shows that instead of the error. The message
// goes through the game's own socket, so it takes the same way as the game's packets over every transport.
//
// Used by Pia, the game's network library: the overloads with enums. The plain ones belong to curl, gRPC and the
// online services' notification client and are refused. Error numbers are Linux's, as in nn::socket::Errno.
#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "net_settings.h"
#include "host.h"
#include "platform/lan.h"
#include "platform/platform.h"
#include "ui/menu_toast.h"
#include "ui_text.h"

enum { SOCKETS = 32, FIRST_FD = 3, BUFFER_MAX = 1 << 20 };   // BUFFER_MAX: macOS refuses much larger requests
enum { E_BADF = 9, E_FAULT = 14, E_AFNOSUPPORT = 97, E_NOPROTOOPT = 92 };
enum { MSG_DONT_WAIT = 0x80, TYPE_DGRAM = 2, TYPE_MASK = 0xf, FAMILY_INET = 2, PROTO_UDP = 17 };
enum { LEVEL_SOCKET = 0xffff, SO_REUSE_ADDR = 4, SO_BROAD_CAST = 0x20, SO_REUSE_PORT = 0x200, SO_SND_BUF = 0x1001, SO_RCV_BUF = 0x1002,
       SO_NN_OWN = 0x10000, LEVEL_IP = 0, IP_TIME_TO_LIVE = 4 };

typedef struct { uint8_t len, family; uint16_t port; uint32_t addr; uint8_t zero[8]; } GuestAddr;   // network byte order
_Static_assert(sizeof(GuestAddr) == 16, "sockaddr_in");

enum { DISCOVERY_PORT = 35000, PEERS = 8, LEAVE_COPIES = 3, LEAVE_GAP_MS = 20 };   // rooms are looked for on that port, the session uses another
#define PEER_NS 10000000000ull      // who sent nothing for so long is no player of the session any more
#define LEFT_NS 15000000000ull      // an error so soon after a player left comes from that
// Never a packet of the game: Pia's begin with 32 ab 98 64, and a program that does not know this one hands it to Pia, which drops it.
static const char leaving[12] = "SPR leaving";

typedef struct { uint32_t addr; uint16_t port; uint64_t ns; } Peer;

typedef struct {
    const LanTransport *t;      // the transport that opened s
    LanSock s;
    int used, closing, users;   // users: calls that work with s right now; the last one closes it
    uint16_t port;
    uint64_t sent, received, refused, lost;
    Peer peer[PEERS];           // whom the last packets came from; not on the discovery port
} Sock;

static struct {
    PlatMutex lock;
    int local;                  // SetLocalNetworkMode
    int up;                     // t and net are valid and sockets may exist; written under the lock, read without it too
    int joining;                // a request looks for the network right now
    unsigned epoch;             // counts the ends: a request that finds another number was cancelled meanwhile
    const LanTransport *t;
    const LanTransport *pending;
    LanNet net;
    Sock sock[SOCKETS];
    uint64_t left_ns, error_ns; // when a player said that they leave, and when the game last showed a communication error
    uint64_t down_ns;           // when the network was closed last
    int down_room;              // LAN_ROOM_* of it
} L;
static _Thread_local int t_errno;

static uint16_t net16(uint16_t v) { return __builtin_bswap16(v); }
static uint32_t net32(uint32_t v) { return __builtin_bswap32(v); }

static void fail(Cpu *c, int e) {
    t_errno = e < 0 ? -e : e;
    ret_x(c, (uint64_t)-1);
}

// ---- sockets
// The socket of a guest descriptor, held until sock_put; NULL with the error set.
static Sock *sock_get(Cpu *c, LanNet *net) {
    int64_t i = (int64_t)(int32_t)arg_x(c, 0) - FIRST_FD;
    Sock *s = NULL;
    plat_mutex_lock(&L.lock);
    if (i >= 0 && i < SOCKETS && L.sock[i].used && !L.sock[i].closing) {
        s = &L.sock[i];
        s->users++;
        *net = L.net;
    }
    plat_mutex_unlock(&L.lock);
    if (!s) fail(c, E_BADF);
    return s;
}

static void sock_release(Sock *s) {   // under the lock
    if (--s->users || !s->closing) return;
    s->t->close(s->s);
    rt_log("lan: port %u closed: %llu packets sent, %llu received, %llu to addresses outside the network refused", s->port,
           (unsigned long long)s->sent, (unsigned long long)s->received, (unsigned long long)s->refused);
    memset(s, 0, sizeof *s);
}

static void sock_put(Sock *s) {
    plat_mutex_lock(&L.lock);
    sock_release(s);
    plat_mutex_unlock(&L.lock);
}

// Under the lock: no new call gets s, and one that waits for a packet comes back now instead of at the end of its wait.
static void sock_end(Sock *s) {
    if (!__atomic_exchange_n(&s->closing, 1, __ATOMIC_ACQ_REL)) s->t->wake(s->s);
}

static void sock_shut(Sock *s) {   // under the lock
    sock_end(s);
    s->users++;
    sock_release(s);
}

// ---- a player who quits
static int recent(uint64_t since, uint64_t now, uint64_t ns) { return since && now - since < ns; }

// Under the lock: a packet of n bytes came from there. 1 when it is a player's last word and not for the game.
static int peer_heard(Sock *s, const void *p, int n, uint32_t addr, uint16_t port) {
    if (s->port == DISCOVERY_PORT) return 0;
    uint64_t now = plat_now_ns();
    int bye = n == sizeof leaving && !memcmp(p, leaving, sizeof leaving);
    Peer *at = NULL, *oldest = s->peer;
    for (int i = 0; i < PEERS; i++) {
        if (s->peer[i].ns && s->peer[i].addr == addr && s->peer[i].port == port) at = &s->peer[i];
        if (s->peer[i].ns < oldest->ns) oldest = &s->peer[i];
    }
    if (!bye) *(at ? at : oldest) = (Peer){addr, port, now};
    else if (at) {   // else a copy, or somebody this session does not know
        int player = recent(at->ns, now, PEER_NS);
        at->ns = 0;
        if (player) {
            int said = recent(L.left_ns, now, 5000000000ull);
            L.left_ns = now;
            if (!said) {
                rt_log("lan: a player left the game");
                menu_toast_for(menu_text(UI_MENU_NET_PLAYER_LEFT), 6000);
            }
        }
    }
    return bye;
}

// The player quits: the others of the session of only (NULL: of every socket) hear it, a few times because a packet can
// get lost, and before the network goes away. Not after a communication error, which ends the session by itself. Takes
// the lock. guest: called on a thread of the game.
static void say_leaving(const Sock *only, int guest) {
    Sock *s = NULL;
    Peer to[PEERS];
    LanNet net;
    int n = 0;
    plat_mutex_lock(&L.lock);
    uint64_t now = plat_now_ns();
    if (L.up && !recent(L.error_ns, now, PEER_NS))
        for (int i = 0; i < SOCKETS && !n; i++) {
            Sock *o = &L.sock[i];
            if (!o->used || o->closing || (only && o != only)) continue;
            for (int k = 0; k < PEERS; k++) {
                if (recent(o->peer[k].ns, now, PEER_NS)) to[n++] = o->peer[k];
                o->peer[k].ns = 0;   // told once
            }
            if (n) s = o, s->users++, net = L.net;
        }
    plat_mutex_unlock(&L.lock);
    if (!s) return;
    int away = guest ? kern_core_away() : 0;
    for (int i = 0; i < LEAVE_COPIES; i++) {
        for (int k = 0; k < n; k++) s->t->send(s->s, &net, leaving, sizeof leaving, to[k].addr, to[k].port);
        plat_sleep_ms(LEAVE_GAP_MS);
    }
    if (guest) kern_core_back(&away);
    rt_log("lan: told %d player(s) that this one leaves", n);
    sock_put(s);
}

void lan_say_leaving(void) {
    if (__atomic_load_n(&L.up, __ATOMIC_ACQUIRE)) say_leaving(NULL, 0);
}

int lan_error_is_left(void) {
    uint64_t now = plat_now_ns();
    plat_mutex_lock(&L.lock);
    int left = recent(L.left_ns, now, LEFT_NS);
    L.error_ns = now;
    plat_mutex_unlock(&L.lock);
    return left;
}

static void ov_socket(Cpu *c) {
    int family = (int)arg_x(c, 0), type = (int)arg_x(c, 1), protocol = (int)arg_x(c, 2);
    LanSock s;
    int e, i = 0;
    if (family != FAMILY_INET) { fail(c, E_AFNOSUPPORT); return; }
    if ((type & TYPE_MASK) != TYPE_DGRAM || (protocol && protocol != PROTO_UDP)) { fail(c, LAN_EPROTONOSUPPORT); return; }
    plat_mutex_lock(&L.lock);
    while (i < SOCKETS && L.sock[i].used) i++;
    e = !L.up ? -LAN_ENETDOWN : i == SOCKETS ? -LAN_EMFILE : L.t->open(&L.net, &s);
    if (!e) L.sock[i] = (Sock){.t = L.t, .s = s, .used = 1};
    plat_mutex_unlock(&L.lock);
    if (e) {
        rt_log("lan: no socket (error %d)", -e);
        fail(c, e);
    } else ret_x(c, (uint64_t)(i + FIRST_FD));
}

static void ov_close(Cpu *c) {
    LanNet net;
    Sock *s = sock_get(c, &net);
    if (!s) return;
    say_leaving(s, 1);
    plat_mutex_lock(&L.lock);
    sock_end(s);
    sock_release(s);
    plat_mutex_unlock(&L.lock);
    ret_x(c, 0);
}

static void ov_bind(Cpu *c) {
    LanNet net;
    const GuestAddr *a = arg_p(c, 1);
    Sock *s = sock_get(c, &net);
    if (!s) return;
    uint16_t port = a ? net16(a->port) : 0;
    int e = !a ? -E_FAULT : (uint32_t)arg_x(c, 2) < sizeof *a || a->family != FAMILY_INET ? -LAN_EINVAL : s->t->bind(s->s, &net, &port);
    plat_mutex_lock(&L.lock);
    if (!e) s->port = port;
    sock_release(s);
    plat_mutex_unlock(&L.lock);
    if (!e) {
        rt_log("lan: port %u open", port);
        ret_x(c, 0);
    } else {
        rt_log("lan: port %u not opened (error %d)", port, -e);
        fail(c, e);
    }
}

static void ov_setsockopt(Cpu *c) {
    LanNet net;
    int level = (int)arg_x(c, 1), option = (int)arg_x(c, 2), e = 0;
    const int *value = arg_p(c, 3);
    Sock *s = sock_get(c, &net);
    if (!s) return;
    if (!value || (uint32_t)arg_x(c, 4) < sizeof *value) e = -LAN_EINVAL;
    else {
        int v = *value;
        if (level == LEVEL_SOCKET && (option == SO_REUSE_ADDR || option == SO_REUSE_PORT)) e = v ? s->t->reuse(s->s) : 0;
        else if (level == LEVEL_SOCKET && (option == SO_SND_BUF || option == SO_RCV_BUF)) {
            // a wish: when the system refuses it, the socket keeps the size it has and the game goes on
            int want = v > BUFFER_MAX ? BUFFER_MAX : v;
            int r = want > 0 ? s->t->buffer(s->s, option == SO_RCV_BUF, want) : 0;
            if (r < 0) rt_log("lan: a buffer of %d bytes was refused (error %d)", want, -r);
        } else if (level == LEVEL_SOCKET && (option == SO_BROAD_CAST || option == SO_NN_OWN)) e = 0;
        else if (level == LEVEL_IP && option == IP_TIME_TO_LIVE) e = 0;   // stays 1 (lan.h)
        else {
            rt_log("lan: socket option %#x/%#x is not known", level, option);
            e = -E_NOPROTOOPT;
        }
    }
    sock_put(s);
    if (e) fail(c, e);
    else ret_x(c, 0);
}

static void ov_sendto(Cpu *c) {
    LanNet net;
    const void *p = arg_p(c, 1);
    const GuestAddr *a = arg_p(c, 4);
    Sock *s = sock_get(c, &net);
    if (!s) return;
    int r = !p || !a ? -E_FAULT : (uint32_t)arg_x(c, 5) < sizeof *a || a->family != FAMILY_INET ? -LAN_EINVAL
            : s->t->send(s->s, &net, p, arg_x(c, 2), net32(a->addr), net16(a->port));
    if (r >= 0) __atomic_fetch_add(&s->sent, 1, __ATOMIC_RELAXED);
    else if (r == -LAN_ENETUNREACH && lan_target(&net, net32(a->addr))) {
        // Nobody has that address of the own network any more: a player's place in the room is given back as soon as they
        // quit, before the game knows. Their packet is lost, as on a real network. The game hears of an error here as the
        // end of its network and closes the session for everybody (2318-1401). It notices a missing player by itself.
        r = (int)arg_x(c, 2);
        if (!__atomic_fetch_add(&s->lost, 1, __ATOMIC_RELAXED)) rt_log("lan: a packet to a player who is gone was dropped");
    } else if (r == -LAN_ENETUNREACH && !__atomic_fetch_add(&s->refused, 1, __ATOMIC_RELAXED))
        rt_log("lan: a packet to an address outside the own network was not sent");
    sock_put(s);
    if (r < 0) fail(c, r);
    else ret_x(c, (uint64_t)r);
}

// A steady stream of leave messages must give the game a turn too.
static int next_packet(Sock *s, const LanNet *net, void *p, size_t len, uint32_t *from, uint16_t *port, int *limited) {
    *limited = 0;
    for (int i = 0; i < 32; i++) {
        if (__atomic_load_n(&s->closing, __ATOMIC_ACQUIRE)) return -LAN_EAGAIN;
        int r = s->t->recv(s->s, net, p, len, from, port);
        if (r < 0) return r;
        plat_mutex_lock(&L.lock);
        int bye = s->closing || peer_heard(s, p, r, *from, *port);
        plat_mutex_unlock(&L.lock);
        if (!bye) return r;
    }
    *limited = 1;
    return -LAN_EAGAIN;
}

static void receive(Cpu *c, GuestAddr *a, uint32_t *alen) {
    LanNet net;
    void *p = arg_p(c, 1);
    int wait = !((uint32_t)arg_x(c, 3) & MSG_DONT_WAIT);
    uint32_t from = 0;
    uint16_t port = 0;
    Sock *s = sock_get(c, &net);
    if (!s) return;
    int limited;
    int r = p ? next_packet(s, &net, p, arg_x(c, 2), &from, &port, &limited) : -E_FAULT;
    if (wait && r == -LAN_EAGAIN) {
        int away = kern_core_away();
        while (r == -LAN_EAGAIN && !__atomic_load_n(&s->closing, __ATOMIC_ACQUIRE)) {
            int ready = s->t->wait(s->s, 50);   // sock_end ends it early
            if (limited && ready && !__atomic_load_n(&s->closing, __ATOMIC_ACQUIRE))
                plat_sleep_ms(1);   // a full queue makes wait return at once
            r = next_packet(s, &net, p, arg_x(c, 2), &from, &port, &limited);
        }
        kern_core_back(&away);
        if (r == -LAN_EAGAIN) r = -E_BADF;   // closed meanwhile
    }
    if (r >= 0) __atomic_fetch_add(&s->received, 1, __ATOMIC_RELAXED);
    sock_put(s);
    if (r < 0) { fail(c, r); return; }
    if (a && alen) {
        const GuestAddr g = {.len = sizeof g, .family = FAMILY_INET, .port = net16(port), .addr = net32(from)};
        uint32_t cap = *alen;
        memcpy(a, &g, cap < sizeof g ? cap : sizeof g);
        *alen = sizeof g;
    }
    ret_x(c, (uint64_t)r);
}

static void ov_recvfrom(Cpu *c) { receive(c, arg_p(c, 4), arg_p(c, 5)); }
static void ov_recv(Cpu *c) { receive(c, NULL, NULL); }
static void ov_last_error(Cpu *c) { ret_x(c, (uint64_t)t_errno); }
static void ov_socket_initialize(Cpu *c) { ret_x(c, 0); }   // the memory and the session of the console's service: none here

// What only the online services use.
static void ov_refused(Cpu *c) { fail(c, LAN_ENETDOWN); }

static void ov_getaddrinfo(Cpu *c) {
    uint64_t *out = arg_p(c, 3);
    if (out) *out = 0;
    ret_x(c, 4);   // EAI_FAIL
}

static void ov_freeaddrinfo(Cpu *c) { (void)c; }

// ---- nifm
static void ov_nifm_initialize(Cpu *c) {
    static int said;
    if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) rt_log("nifm: no internet here; LAN Play can use the own network");
    ret_x(c, 0);
}

static void network_down(void) {   // under the lock
    L.epoch++;
    if (L.joining && L.pending && L.pending->leave) L.pending->leave();
    if (!L.up) return;
    L.down_ns = plat_now_ns(), L.down_room = L.net.room;
    L.left_ns = 0;   // the game can still report the error between closing its sockets and leaving the network
    __atomic_store_n(&L.up, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < SOCKETS; i++)
        if (L.sock[i].used && !L.sock[i].closing) sock_shut(&L.sock[i]);
    if (L.t && L.t->leave) L.t->leave();
    rt_log("lan: LAN Play ended, the network is closed");
}

int lan_play_on(void) { return __atomic_load_n(&L.up, __ATOMIC_ACQUIRE); }

void lan_play_left(void) {
    uint64_t now = plat_now_ns();
    plat_mutex_lock(&L.lock);
    int tell = !L.up && recent(L.down_ns, now, LEFT_NS) && !recent(L.error_ns, now, LEFT_NS), room = L.down_room;
    L.down_ns = 0;   // told once
    plat_mutex_unlock(&L.lock);
    if (tell) menu_toast_for(menu_text(room == LAN_ROOM_OPENED ? UI_MENU_NET_CLOSED_ROOM : UI_MENU_NET_CLOSED), 15000);
}

static void ov_nifm_local_mode(Cpu *c) {
    if (!(arg_x(c, 0) & 1)) say_leaving(NULL, 1);
    plat_mutex_lock(&L.lock);
    L.local = (int)(arg_x(c, 0) & 1);
    if (!L.local) network_down();
    plat_mutex_unlock(&L.lock);
    ret_x(c, 0);
}

static void ov_nifm_submit(Cpu *c) {
    LanNet net;
    char why[128] = "", a[16];
    uint32_t want = 0;
    const LanTransport *t = lan_transport(lan_chosen(cfg_get("TOTK_NET_TRANSPORT")));
    const char *set = t == lan_transport("lan") ? net_lan_addr() : NULL;
    plat_mutex_lock(&L.lock);
    if (L.local && L.up && L.t && L.t->is_up && !L.t->is_up()) network_down();
    int local = L.local, join = local && !L.up && !L.joining;
    unsigned epoch = L.epoch;
    if (join) {
        L.joining = 1, L.pending = t;
        if (t && t->begin) t->begin();
    }
    plat_mutex_unlock(&L.lock);
    if (!local) rt_log("nifm: network request refused (no internet on this host)");
    else if (join) {
        int away = kern_core_away();
        int ok = t && (!set || !*set || lan_parse(set, &want)) && t->find(&net, want, why, sizeof why);
        kern_core_back(&away);
        plat_mutex_lock(&L.lock);
        L.joining = 0;
        L.pending = NULL;
        int wanted = epoch == L.epoch, on = ok && wanted;   // else the game left LAN Play while the network was looked for
        if (on) {
            L.t = t;
            L.net = net;
            L.left_ns = 0;
            __atomic_store_n(&L.up, 1, __ATOMIC_RELEASE);
        } else if (ok && t->leave) t->leave();
        plat_mutex_unlock(&L.lock);
        if (on) {
            // Over a helper the address is a made up one (lan_router.h). The PC's own is private: only its beginning.
            if (net.room == LAN_ROOM_NONE) snprintf(a, sizeof a, "%u.%u.x.x", net.addr >> 24, net.addr >> 16 & 255);
            else lan_text(net.addr, a);
            rt_log("lan: LAN Play uses %s, address %s%s", net.name, a,
                   net.room == LAN_ROOM_OPENED ? ", in a room opened here" : net.room == LAN_ROOM_JOINED ? ", in a friend's room" : "");
            // The game says LAN Play either way, and two players who both opened a room never meet. The host over Epic
            // gets the room code instead, the one of a direct connection an invitation (ui/net_page.cpp net_code_tick).
            if (net.room == LAN_ROOM_JOINED) menu_toast_for(menu_text(UI_MENU_NET_JOINED), 9000);
            else if (net.room == LAN_ROOM_OPENED && t != lan_transport("eos") && t != lan_transport("direct"))
                menu_toast_for(menu_text(UI_MENU_NET_OPENED), 9000);
        }
        else if (ok) rt_log("lan: LAN Play was left before its network was ready");
        else {
            const char *reason = !t ? "net_transport names no transport of this program"
                                 : *why ? why : "lan_addr is not an address such as 192.168.1.20";
            rt_log("lan: LAN Play is not possible: %s", reason);
            if (wanted && strcmp(reason, "cancelled")) {   // not when the player gave up waiting
                char text[320];
                snprintf(text, sizeof text, menu_text(UI_MENU_NET_CANNOT), reason);
                menu_toast_for(text, 9000);
            }
        }
    }
    ret_x(c, 0);
}

static void ov_nifm_available(Cpu *c) {
    int up = __atomic_load_n(&L.up, __ATOMIC_ACQUIRE);
    if (up) {
        plat_mutex_lock(&L.lock);
        up = L.up && (!L.t->is_up || L.t->is_up());
        plat_mutex_unlock(&L.lock);
    }
    ret_x(c, (uint64_t)up);
}
static void ov_nifm_handle_error(Cpu *c) { ret_x(c, 0); }   // no system applet can resolve an error on this host

static void ov_nifm_cancel(Cpu *c) {
    say_leaving(NULL, 1);
    plat_mutex_lock(&L.lock);
    network_down();
    plat_mutex_unlock(&L.lock);
    ret_x(c, 0);
}

// Result GetCurrentIpConfigInfo(address, mask, gateway, dns1, dns2)
static void ov_nifm_ip_config(Cpu *c) {
    plat_mutex_lock(&L.lock);
    int up = L.up;
    const uint32_t v[5] = {net32(L.net.addr), net32(L.net.mask), net32(L.net.gateway), 0, 0};
    plat_mutex_unlock(&L.lock);
    for (int i = 0; i < 5; i++)
        if (arg_p(c, i)) *(uint32_t *)arg_p(c, i) = up ? v[i] : 0;
    ret_x(c, up ? 0 : RT_RESULT(110, 300));   // nifm: no internet connection
}

// ---- ldn
static void ov_ldn_initialize(Cpu *c) {
    rt_log("ldn: Local needs the console's own wireless, which this host does not have; LAN Play works instead");
    ret_x(c, RT_RESULT(203, 16));   // device not available
}

static void ov_ldn_nothing(Cpu *c) { ret_x(c, 0); }   // Finalize; GetState: 0 is "not initialised"

// ---- friends, and the account's picture: neither exists here. A room asks for the key that lets the others list its
// owner under "played with", and does without on a failure (main+0x28259f4); so do the pictures beside the players.
static void ov_friends_none(Cpu *c) { ret_x(c, RT_RESULT(121, 1)); }

static void ov_friends_list(Cpu *c) {   // Result GetFriendList(int *count, NetworkServiceAccountId *out, ...)
    if (arg_p(c, 0)) *(int32_t *)arg_p(c, 0) = 0;
    ov_friends_none(c);
}

static void ov_profile_image(Cpu *c) {   // Result LoadProfileImage(size_t *size, void *out, size_t capacity, const Uid &)
    if (arg_p(c, 0)) *(uint64_t *)arg_p(c, 0) = 0;
    ret_x(c, RT_RESULT(124, 100));
}

HOST_OVERRIDE("_ZN2nn4nifm10InitializeEv", ov_nifm_initialize);
HOST_OVERRIDE("_ZN2nn4nifm19SetLocalNetworkModeEb", ov_nifm_local_mode);
HOST_OVERRIDE("_ZN2nn4nifm27SubmitNetworkRequestAndWaitEv", ov_nifm_submit);
HOST_OVERRIDE("_ZN2nn4nifm18IsNetworkAvailableEv", ov_nifm_available);
HOST_OVERRIDE("_ZN2nn4nifm20CancelNetworkRequestEv", ov_nifm_cancel);
HOST_OVERRIDE("_ZN2nn4nifm31HandleNetworkRequestErrorResultEv", ov_nifm_handle_error);
HOST_OVERRIDE("_ZN2nn4nifm22GetCurrentIpConfigInfoEP7in_addrS2_S2_S2_S2_", ov_nifm_ip_config);
HOST_OVERRIDE("_ZN2nn4nifm22GetCurrentIpConfigInfoEPNS_6socket6InAddrES3_S3_S3_S3_", ov_nifm_ip_config);

HOST_OVERRIDE("_ZN2nn6socket8internal10InitializeEi", ov_socket_initialize);
HOST_OVERRIDE("_ZN2nn6socket12GetLastErrorEv", ov_last_error);
HOST_OVERRIDE("_ZN2nn6socket12GetLastErrnoEv", ov_last_error);
HOST_OVERRIDE("_ZN2nn6socket6SocketENS0_6FamilyENS0_4TypeENS0_8ProtocolE", ov_socket);
HOST_OVERRIDE("_ZN2nn6socket5CloseEi", ov_close);
HOST_OVERRIDE("_ZN2nn6socket4BindEiPKNS0_8SockAddrEj", ov_bind);
HOST_OVERRIDE("_ZN2nn6socket10SetSockOptEiNS0_5LevelENS0_6OptionEPKvj", ov_setsockopt);
HOST_OVERRIDE("_ZN2nn6socket6SendToEiPKvmNS0_7MsgFlagEPKNS0_8SockAddrEj", ov_sendto);
HOST_OVERRIDE("_ZN2nn6socket8RecvFromEiPvmNS0_7MsgFlagEPNS0_8SockAddrEPj", ov_recvfrom);
HOST_OVERRIDE("_ZN2nn6socket4RecvEiPvmNS0_7MsgFlagE", ov_recv);

HOST_OVERRIDE("_ZN2nn6socket6SocketEiii", ov_refused);
HOST_OVERRIDE("_ZN2nn6socket4BindEiPK8sockaddrj", ov_refused);
HOST_OVERRIDE("_ZN2nn6socket6SendToEiPKvmiPK8sockaddrj", ov_refused);
HOST_OVERRIDE("_ZN2nn6socket8RecvFromEiPvmiP8sockaddrPj", ov_refused);
HOST_OVERRIDE("_ZN2nn6socket4PollEP6pollfdmi", ov_refused);
HOST_OVERRIDE("_ZN2nn6socket8ShutdownEii", ov_refused);
HOST_OVERRIDE("_ZN2nn6socket7EventFdEmNS0_12EventFdFlagsE", ov_refused);
HOST_OVERRIDE("_ZN2nn6socket11EventFdReadEiPm", ov_refused);
HOST_OVERRIDE("_ZN2nn6socket12EventFdWriteEim", ov_refused);
HOST_OVERRIDE("_ZN2nn6socket11GetAddrInfoEPKcS2_PK8addrinfoPPS3_", ov_getaddrinfo);
HOST_OVERRIDE("_ZN2nn6socket11GetAddrInfoEPKcS2_PKNS0_8AddrInfoEPPS3_", ov_getaddrinfo);
HOST_OVERRIDE("_ZN2nn6socket12FreeAddrInfoEP8addrinfo", ov_freeaddrinfo);
HOST_OVERRIDE("_ZN2nn6socket12FreeAddrInfoEPNS0_8AddrInfoE", ov_freeaddrinfo);

HOST_OVERRIDE("_ZN2nn3ldn10InitializeEv", ov_ldn_initialize);
HOST_OVERRIDE("_ZN2nn3ldn8FinalizeEv", ov_ldn_nothing);
HOST_OVERRIDE("_ZN2nn3ldn8GetStateEv", ov_ldn_nothing);

HOST_OVERRIDE("_ZN2nn7friends29GetPlayHistoryRegistrationKeyEPNS0_26PlayHistoryRegistrationKeyEb", ov_friends_none);
HOST_OVERRIDE("_ZN2nn7friends14AddPlayHistoryERKNS0_26PlayHistoryRegistrationKeyERKNS0_15InAppScreenNameES6_", ov_friends_none);
HOST_OVERRIDE("_ZN2nn7friends16UpdateFriendInfoEPNS0_6FriendEPKNS_7account23NetworkServiceAccountIdEi", ov_friends_none);
HOST_OVERRIDE("_ZN2nn7friends25EnsureFriendListAvailableEPNS0_12AsyncContextE", ov_friends_none);
HOST_OVERRIDE("_ZN2nn7friends14GetProfileListEPNS0_12AsyncContextEPNS0_7ProfileEPKNS_7account23NetworkServiceAccountIdEi", ov_friends_none);
HOST_OVERRIDE("_ZN2nn7friends13GetFriendListEPiPNS_7account23NetworkServiceAccountIdEiiRKNS0_12FriendFilterE", ov_friends_list);
HOST_OVERRIDE("_ZN2nn7account16LoadProfileImageEPmPvmRKNS0_3UidE", ov_profile_image);
