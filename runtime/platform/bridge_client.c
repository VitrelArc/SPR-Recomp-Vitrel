// The link to an optional bridge program (bridge_client.h). This file has no Steam or Epic code or headers in it. It
// starts the separate program, speaks steam_bridge_proto.h with it over two pipes, and offers that as a SteamNetOps
// table to the shared hardened virtual subnet (lan_router.h).
//
// The bridge is treated as untrusted: every frame is validated, all queues are bounded, and any protocol violation ends
// the link. Nothing the bridge sends reaches the log: identities, lobbies and room codes are never logged, and errors
// map to the backend's fixed English texts.
//
// Threads: a reader and a writer own the two blocking pipe ends. Everything else is under one lock and never waits for
// the bridge without a deadline. The Link struct lives until its last user (the table, reader, writer) releases it, so
// plat_child_stop() only runs when no thread is using the pipes; plat_child_kill() breaks blocked reads/writes first.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bridge_client.h"
#include "host.h"
#include "lan_router.h"
#include "net_install.h"

_Static_assert((int)SPRB_SLOTS == (int)STEAM_NET_SLOTS, "slots");
_Static_assert((int)SPRB_DATA_MAX == (int)STEAM_NET_LIVE_MESSAGE_MAX, "message size");
_Static_assert((int)SPRB_HEADER + SPRB_CODE_LEN <= (int)BRIDGE_ASK_MAX, "first question");
_Static_assert((int)SPRB_LOBBY_FRIENDS == (int)STEAM_NET_LOBBY_FRIENDS_ONLY &&
               (int)SPRB_LOBBY_INVITE == (int)STEAM_NET_LOBBY_INVITE_ONLY, "lobby modes");

#ifndef SB_TIME_DIV
#define SB_TIME_DIV 1                   // tests divide all deadlines by this
#endif
#define SB_MS(x) ((uint64_t)(x) * 1000000u / SB_TIME_DIV)

enum {
    IN_MAX = 256, IN_PEER = IN_MAX / (SPRB_SLOTS - 1),
    OUT_MAX = 128, OUT_RESERVED = 8, OUT_CORE_RESERVED = 2,   // last slots are reserved for host commands and core control
    SILENT_MS = 10000, PARTIAL_MS = 2000, WRITE_MS = 5000,    // heartbeat, partial frame, hung write
    GRACE_MS = 2000,                    // pump paused (sleep/debugger): re-anchor timers from now
    LEAVE_MS = 500, KILL_MS = 1000
};

// The backend's words. Every function that uses one has the link as k.
#define TEXT_ENDED k->client->texts[BRIDGE_ENDED]
#define TEXT_SILENT k->client->texts[BRIDGE_SILENT]
#define TEXT_BROKEN k->client->texts[BRIDGE_BROKEN]
#define TEXT_VERSION k->client->texts[BRIDGE_VERSION]
#define TEXT_GONE k->client->texts[BRIDGE_GONE]
#define TEXT_OFFLINE k->client->texts[BRIDGE_OFFLINE]

typedef struct {
    PlatChild *child;
    const BridgeClient *client;
    unsigned room;                      // BridgePlan.room
    char code[SPRB_CODE_LEN + 1];       // of the lobby this side hosts; empty: none yet
    int users;
    int closing;
    int cancelled;
    const char *failed;                 // why the bridge is no longer usable; NULL while healthy
    int32_t gone;                       // ENOLOBBY or EOFFLINE
    const char *note;                   // logged once
    int noted;
    uint32_t events;
    int hello, asked, state;
    int searched;                       // the bridge said what its search saw: search
    uint32_t search[3];                 // SPRB_SEARCH
    uint32_t want_mode;                 // of the lobby this side creates; 0 when joining
    SteamNetId self;
    SteamNetSlotMap map;
    SteamNetFilter filter;
    void *filter_user;
    int filter_new;
    uint64_t state_ns, partial_ns, write_ns, polled_ns;
    unsigned in_head, in_count, out_head, out_count;
    uint64_t in_from[IN_MAX];
    uint32_t in_len[IN_MAX], out_len[OUT_MAX];
    uint8_t in_data[IN_MAX][SPRB_DATA_MAX];
    uint8_t out_data[OUT_MAX][SPRB_FRAME_MAX];
} Link;

static PlatMutex lock = PLAT_MUTEX_INIT;
static PlatCond changed = PLAT_COND_INIT;
static Link *cur;
static uint64_t cancel_gen;            // goes up with every leave
static uint64_t find_gen;              // cancel_gen as the find that runs now began
static int removed;                    // the last room ended because its host took this player out
static int announced;                  // find_gen is already that of the next find

// The first question can hold a room code or an invitation, so nothing but game data is left behind in a buffer.
static void wipe(void *p, size_t n) {
    memset(p, 0, n);
    __asm__ volatile("" : : "r"(p) : "memory");   // or the compiler may leave it out
}
static void wipe_frame(uint8_t *frame, uint32_t n) {
    if (sprb_r16(frame + 6) != SPRB_SEND_UNRELIABLE) wipe(frame, n);
}

static const char *error_text(const Link *k, uint32_t code) {
    if (code == SPRB_ERR_VERSION) return TEXT_VERSION;
    if (code == SPRB_ERR_PROTOCOL) return k->client->texts[BRIDGE_PROTOCOL];
    const char *text = k->client->error(code);
    return text ? text : k->client->texts[BRIDGE_PROBLEM];
}

// ---- under lock

static int slot_of(const SteamNetId *slots, SteamNetId id) {
    for (int i = 0; id && i < SPRB_SLOTS; i++)
        if (slots[i] == id) return i;
    return -1;
}

static void out_drop(Link *k) {
    for (; k->out_count; k->out_count--, k->out_head = (k->out_head + 1) % OUT_MAX)
        wipe_frame(k->out_data[k->out_head], k->out_len[k->out_head]);
}

static void tell_end(const Link *k, const char *text) {
    if (k->client->ended && k->state && !k->failed && !k->gone && !k->cancelled && !k->closing) k->client->ended(k->room, text);
}

static void link_fail(Link *k, const char *text) {
    tell_end(k, text);
    if (!k->failed) k->failed = text;
    out_drop(k);
    plat_cond_broadcast(&changed);
}

static void link_gone(Link *k, int32_t why) {
    tell_end(k, why == STEAM_NET_EOFFLINE ? TEXT_OFFLINE : TEXT_GONE);
    if (!k->gone) k->gone = why;
    k->events |= why == STEAM_NET_EOFFLINE ? STEAM_NET_EV_OFFLINE : STEAM_NET_EV_LOBBY_GONE;
}

static const char *gone_text(const Link *k) { return k->gone == STEAM_NET_EOFFLINE ? TEXT_OFFLINE : TEXT_GONE; }

static uint8_t *out_place(Link *k, unsigned reserved) {
    return k->out_count + reserved >= OUT_MAX ? NULL : k->out_data[(k->out_head + k->out_count) % OUT_MAX];
}

static void out_add(Link *k, uint32_t n) {
    k->out_len[(k->out_head + k->out_count) % OUT_MAX] = n;
    k->out_count++;
    plat_cond_broadcast(&changed);
}

static void control(Link *k, uint16_t type) {
    uint8_t *p = out_place(k, 0);
    if (p) out_add(k, sprb_put(p, type, NULL, 0));
    else link_fail(k, TEXT_SILENT);
}

// ---- frames from the bridge (under lock). Returns 0 on protocol violation.

static int take_lobby(Link *k, const SprbFrame *f) {
    SprbLobby m;
    if (!k->asked || !sprb_get_lobby(f, &m) || !m.epoch || !m.owner_id) return 0;
    if (m.mode != SPRB_LOBBY_FRIENDS && m.mode != SPRB_LOBBY_INVITE) return 0;
    if (k->client->by_invitation && (m.mode != SPRB_LOBBY_INVITE || m.slots[0] != m.owner_id)) return 0;
    for (int i = 1; i < SPRB_SLOTS; i++)
        for (int j = 0; j < i; j++)
            if (m.slots[i] && m.slots[i] == m.slots[j]) return 0;
    int mine = slot_of(m.slots, k->self), owner = slot_of(m.slots, m.owner_id);
    if (!k->state) {
        if (mine < 0 || owner < 0) return 0;
        if (k->want_mode ? m.owner_id != k->self || m.mode != k->want_mode : m.owner_id == k->self) return 0;
        if (k->client->room_codes && k->want_mode && !k->code[0]) return 0;
    } else {
        if (mine < 0 || owner < 0 || m.owner_id != k->map.owner) {
            link_gone(k, STEAM_NET_ENOLOBBY);
            return 1;
        }
        if (mine != slot_of(k->map.slots, k->self) || m.mode != k->map.flags || m.epoch < k->map.epoch) return 0;
        if (m.epoch == k->map.epoch) {
            if (memcmp(m.slots, k->map.slots, sizeof m.slots)) return 0;
            k->state_ns = plat_now_ns();
            return 1;
        }
    }
    if (k->want_mode && k->client->admits)
        for (int i = 0; i < SPRB_SLOTS; i++)
            if (m.slots[i] && m.slots[i] != k->self && slot_of(k->map.slots, m.slots[i]) < 0 &&
                !k->client->admits(k->room, m.slots[i]))
                return 0;
    k->map.epoch = m.epoch;
    k->map.flags = m.mode;
    k->map.owner = m.owner_id;
    memcpy(k->map.slots, m.slots, sizeof k->map.slots);
    k->state = 1;
    k->state_ns = plat_now_ns();
    k->events |= STEAM_NET_EV_SLOTS | STEAM_NET_EV_MEMBERS;
    return 1;
}

static void take_message(Link *k, const SprbFrame *f) {
    uint64_t from = sprb_r64(f->body);
    if (!k->state || from == k->self || slot_of(k->map.slots, from) < 0) return;
    unsigned mine = 0;
    for (unsigned i = 0; i < k->in_count; i++) mine += k->in_from[(k->in_head + i) % IN_MAX] == from;
    if (k->in_count == IN_MAX || mine >= IN_PEER) return;
    unsigned at = (k->in_head + k->in_count++) % IN_MAX;
    k->in_from[at] = from;
    k->in_len[at] = f->len - 8;
    memcpy(k->in_data[at], f->body + 8, f->len - 8);
}

static int take(Link *k, const SprbFrame *f) {
    if (k->closing || k->failed || k->gone) return 1;
    if (!k->hello && f->type != SPRB_HELLO_ACK && f->type != SPRB_ERROR && f->type != SPRB_OFFLINE) return 0;
    switch (f->type) {
    case SPRB_HELLO_ACK:
        if (k->hello || !(k->self = sprb_r64(f->body))) return 0;
        k->hello = 1;
        return 1;
    case SPRB_LOBBY_CODE:
        return k->client->room_codes && k->asked && k->want_mode && !k->state && !k->code[0] &&
               sprb_get_code(f, k->code);
    case SPRB_LOBBY_STATE:
        return take_lobby(k, f);
    case SPRB_RECV_MSG:
        take_message(k, f);
        return 1;
    case SPRB_LOBBY_GONE:
        link_gone(k, STEAM_NET_ENOLOBBY);
        return 1;
    case SPRB_OFFLINE:
        link_gone(k, STEAM_NET_EOFFLINE);
        return 1;
    case SPRB_SEARCH:
        if (!k->asked || k->want_mode || k->client->by_invitation) return 0;
        for (int i = 0; i < 3; i++) k->search[i] = sprb_r32(f->body + 4 * i);
        k->searched = 1;
        return 1;
    case SPRB_PEER_LOST:
        if (k->state && slot_of(k->map.slots, sprb_r64(f->body)) >= 0) k->events |= STEAM_NET_EV_PEER_LOST;
        return 1;
    case SPRB_ERROR: {
        uint32_t code = sprb_r32(f->body);
        if (code == SPRB_ERR_INVITE_UI) {
            if (!k->noted) { k->noted = 1; k->note = error_text(k, code); }
        } else {
            removed |= code == SPRB_ERR_REMOVED;
            link_fail(k, error_text(k, code));
        }
        return 1;
    }
    default: {
        BridgeView v = {k->room, k->want_mode != 0, k->state, &k->map};
        return k->client->extra && k->asked && k->client->extra(f, &v);
    }
    }
}

static int older(uint64_t since, uint64_t now, uint64_t ns) { return since && now > since && now - since > ns; }

static void watch(Link *k, uint64_t now) {
    if (k->failed || k->gone || k->closing) return;
    if (older(k->polled_ns, now, SB_MS(GRACE_MS))) {
        k->state_ns = now;
        if (k->partial_ns) k->partial_ns = now;
        if (k->write_ns) k->write_ns = now;
    }
    k->polled_ns = now;
    if (older(k->state_ns, now, SB_MS(SILENT_MS)) || older(k->partial_ns, now, SB_MS(PARTIAL_MS)) ||
        older(k->write_ns, now, SB_MS(WRITE_MS)))
        link_fail(k, TEXT_SILENT);
}

// ---- reader & writer threads

static void link_put(Link *k) {
    plat_mutex_lock(&lock);
    int last = !--k->users;
    plat_cond_broadcast(&changed);
    plat_mutex_unlock(&lock);
    if (!last) return;
    plat_child_stop(k->child);
    free(k);
}

static void reader(void *arg) {
    Link *k = arg;
    uint8_t buf[2 * SPRB_FRAME_MAX];
    size_t have = 0;
    int on = 1;
    while (on) {
        long n = plat_child_read(k->child, buf + have, sizeof buf - have);
        if (n <= 0 || (size_t)n > sizeof buf - have) break;
        have += (size_t)n;
        size_t at = 0;
        SprbFrame f;
        int r, only_data = 1;
        plat_mutex_lock(&lock);
        while ((r = (k->client->next ? k->client->next : sprb_next)(buf + at, have - at, 1, &f)) > 0) {
            only_data &= f.type == SPRB_RECV_MSG;
            if (!take(k, &f)) {
                r = SPRB_EFRAME;
                break;
            }
            at += (size_t)r;
        }
        if (r < 0) link_fail(k, r == SPRB_EVERSION ? TEXT_VERSION : TEXT_BROKEN);
        if (at == have) k->partial_ns = 0;
        else if (at || !k->partial_ns) k->partial_ns = plat_now_ns();
        on = !k->failed;
        plat_cond_broadcast(&changed);
        plat_mutex_unlock(&lock);
        memmove(buf, buf + at, have - at);
        have -= at;
        if (!only_data || have) wipe(buf + have, at);   // what is left can be the start of an invitation
    }
    wipe(buf, sizeof buf);
    plat_mutex_lock(&lock);
    if (!k->closing) link_fail(k, TEXT_ENDED);
    plat_mutex_unlock(&lock);
    link_put(k);
}

static void writer(void *arg) {
    Link *k = arg;
    uint8_t frame[SPRB_FRAME_MAX];
    plat_mutex_lock(&lock);
    for (;;) {
        while (!k->out_count && !k->closing && !k->failed) plat_cond_wait(&changed, &lock);
        if (!k->out_count) break;
        uint32_t n = k->out_len[k->out_head];
        memcpy(frame, k->out_data[k->out_head], n);
        wipe_frame(k->out_data[k->out_head], n);
        k->out_head = (k->out_head + 1) % OUT_MAX;
        k->out_count--;
        k->write_ns = plat_now_ns();
        plat_mutex_unlock(&lock);
        int ok = plat_child_write(k->child, frame, n);
        wipe_frame(frame, n);
        plat_mutex_lock(&lock);
        k->write_ns = 0;
        if (!ok) {
            link_fail(k, TEXT_ENDED);
            break;
        }
    }
    plat_mutex_unlock(&lock);
    link_put(k);
}

static int start_thread(Link *k, PlatThreadFn fn, const char *name) {
    plat_mutex_lock(&lock);
    k->users++;
    plat_mutex_unlock(&lock);
    if (plat_thread_spawn(fn, k, name, 256u << 10)) return 1;
    plat_mutex_lock(&lock);
    k->users--;
    plat_mutex_unlock(&lock);
    return 0;
}

// ---- SteamNetOps table

static void wait_alone(Link *k, uint64_t ns) {
    uint64_t end = plat_now_ns() + ns;
    while (k->users > 1) {
        uint64_t now = plat_now_ns();
        if (now >= end) return;
        plat_cond_wait_ns(&changed, &lock, end - now);
    }
}

static void sb_shutdown(void *ctx) {
    (void)ctx;
    plat_mutex_lock(&lock);
    Link *k = cur;
    cur = NULL;
    if (!k) {
        plat_mutex_unlock(&lock);
        return;
    }
    k->closing = 1;
    k->filter = NULL;
    k->in_count = 0;
    out_drop(k);
    if (!k->failed) {
        control(k, SPRB_SHUTDOWN);
        wait_alone(k, SB_MS(LEAVE_MS));
    }
    int alone = k->users == 1;
    plat_cond_broadcast(&changed);
    plat_mutex_unlock(&lock);
    if (!alone) {
        plat_child_kill(k->child);
        plat_mutex_lock(&lock);
        wait_alone(k, SB_MS(KILL_MS));
        plat_mutex_unlock(&lock);
    }
    link_put(k);
}

static const char *wait_for(Link *k, const int *done, uint32_t ms, const char *late) {
    uint64_t end = plat_now_ns() + SB_MS(ms);
    const char *text = NULL;
    plat_mutex_lock(&lock);
    while (!*done && !k->failed && !k->gone && !k->closing && !k->cancelled) {
        uint64_t now = plat_now_ns();
        if (now >= end) break;
        plat_cond_wait_ns(&changed, &lock, end - now);
    }
    if (k->cancelled || k->closing) text = "cancelled";
    else if (k->gone) text = gone_text(k);
    else if (k->failed) text = k->failed;
    else if (!*done) text = late;
    plat_mutex_unlock(&lock);
    return text;
}

static void bridge_leave(void) {
    plat_mutex_lock(&lock);
    cancel_gen++;
    if (cur) {
        cur->cancelled = 1;
        plat_cond_broadcast(&changed);
    }
    plat_mutex_unlock(&lock);
    sm_leave_async();
}

void bridge_ask_reset(BridgeAsk *a) {
    __atomic_store_n(&a->state, 0, __ATOMIC_RELEASE);
}

int bridge_ask_asking(const BridgeAsk *a) {
    int s = __atomic_load_n(&a->state, __ATOMIC_ACQUIRE);
    return s > 0 ? s : 0;
}

void bridge_ask_answer(BridgeAsk *a, int answer) {
    if (answer <= 0) return;
    int cur = __atomic_load_n(&a->state, __ATOMIC_ACQUIRE);
    while (cur > 0) {
        if (__atomic_compare_exchange_n(&a->state, &cur, -answer, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    }
}

int bridge_ask_wait(BridgeAsk *a, int question, int back) {
    enum { ASK_MS = 180000 };
    uint64_t end = plat_now_ms() + ASK_MS;
    __atomic_store_n(&a->state, question, __ATOMIC_RELEASE);
    while (__atomic_load_n(&a->state, __ATOMIC_ACQUIRE) == question && !bridge_cancelled() && plat_now_ms() < end)
        plat_sleep_ms(20);
    // A late answer and the timeout/cancel compete for the same waiting state. Only one can win.
    int expected = question;
    if (__atomic_compare_exchange_n(&a->state, &expected, -back, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return back;
    return bridge_cancelled() ? back : expected < 0 ? -expected : back;
}

int bridge_ask_last(const BridgeAsk *a) {
    int s = __atomic_load_n(&a->state, __ATOMIC_ACQUIRE);
    return s < 0 ? -s : 0;
}

const char *bridge_find_program(BridgePlan *p, int fw, const char *override_path, const char *bad_override,
                                const char *missing) {
    const char *why = "";
    if (override_path) {
        if (!net_install_path_valid(override_path, &why))
            return bad_override ? bad_override : (why && *why ? why : missing);
        p->path = override_path;
        return NULL;
    }
    if (!net_install_resolve_bridge(fw, p->fixed, sizeof p->fixed, &why))
        return why && *why ? why : missing;
    p->path = p->fixed;
    return NULL;
}

static int32_t refuse(char *why, uint32_t cap, const char *text) {
    if (why && cap) snprintf(why, cap, "%s", text);
    return STEAM_NET_EFAIL;
}

static int32_t start(const BridgeClient *client, BridgePlan *plan, char *why, uint32_t cap) {
    const char *bad = client->plan(plan);
    if (bad) return refuse(why, cap, bad);
    plat_mutex_lock(&lock);
    int busy = cur != NULL, late = cancel_gen != find_gen;
    plat_mutex_unlock(&lock);
    if (late) return refuse(why, cap, "cancelled");
    if (busy) return refuse(why, cap, client->texts[BRIDGE_BUSY]);

    Link *k = calloc(1, sizeof *k);
    if (!k) return refuse(why, cap, client->texts[BRIDGE_MEMORY]);
    k->client = client;
    k->users = 1;
    k->room = plan->room;
    k->want_mode = plan->mode;
    k->child = plat_child_start(plan->path, SPRB_ARGUMENT, NULL);
    if (!k->child) {
        free(k);
        return refuse(why, cap, client->texts[BRIDGE_START]);
    }
    plat_mutex_lock(&lock);
    if (cancel_gen != find_gen) {
        plat_mutex_unlock(&lock);
        plat_child_stop(k->child);
        free(k);
        return refuse(why, cap, "cancelled");
    }
    cur = k;
    control(k, SPRB_HELLO);
    plat_mutex_unlock(&lock);

    if (!start_thread(k, reader, "bridge in") || !start_thread(k, writer, "bridge out"))
        bad = client->texts[BRIDGE_THREADS];
    if (!bad) bad = wait_for(k, &k->hello, plan->hello_ms, TEXT_SILENT);
    if (!bad) {
        plat_mutex_lock(&lock);
        const int left = k->cancelled || k->closing || k->failed || k->gone;   // since the hello; wait_for says why
        uint8_t *p = left ? NULL : out_place(k, 0);
        if (p && plan->ask_len) {
            k->asked = 1;
            memcpy(p, plan->ask, plan->ask_len);
            wipe(plan->ask, sizeof plan->ask);
            out_add(k, plan->ask_len);
        } else if (!left) link_fail(k, TEXT_SILENT);
        plat_mutex_unlock(&lock);
        bad = wait_for(k, &k->state, plan->open_ms, plan->late);
        plat_mutex_lock(&lock);
        int searched = k->searched;
        uint32_t saw[3] = {k->search[0], k->search[1], k->search[2]};
        plat_mutex_unlock(&lock);
        if (bad == plan->late && plan->search_timeout) bad = plan->search_timeout(saw);
        // Numbers only: who they are stays with Steam.
        if (searched)
            rt_log("%s: the search saw %u friends in a program with this AppID, %u of them in a lobby, %u in a room of this game",
                   client->name, saw[0], saw[1], saw[2]);
        else if (!plan->mode && !client->room_codes && !client->by_invitation) rt_log("%s: the search saw no friend in a program with this AppID", client->name);
    }
    if (bad) {
        refuse(why, cap, bad);
        sb_shutdown(NULL);
        return STEAM_NET_EFAIL;
    }
    if (plan->invite_ui) {
        plat_mutex_lock(&lock);
        control(k, SPRB_OPEN_INVITE_UI);
        plat_mutex_unlock(&lock);
    }
    return STEAM_NET_OK;
}

static int32_t sb_init(void *ctx, char *why, uint32_t cap) {
    BridgePlan plan = {0};
    int32_t e = start(ctx, &plan, why, cap);
    wipe(plan.ask, sizeof plan.ask);
    return e;
}

static int32_t link_state(const Link *k) {
    return !k || k->failed ? STEAM_NET_EOFFLINE : k->gone ? k->gone : !k->state ? STEAM_NET_ENOLOBBY : STEAM_NET_OK;
}

static int32_t sb_local_id(void *ctx, SteamNetId *out) {
    (void)ctx;
    if (!out) return STEAM_NET_EINVAL;
    plat_mutex_lock(&lock);
    int ok = cur && cur->hello;
    if (ok) *out = cur->self;
    plat_mutex_unlock(&lock);
    return ok ? STEAM_NET_OK : STEAM_NET_EOFFLINE;
}

static int32_t sb_slot_map(void *ctx, SteamNetSlotMap *out) {
    (void)ctx;
    if (!out) return STEAM_NET_EINVAL;
    plat_mutex_lock(&lock);
    int32_t e = link_state(cur);
    if (e == STEAM_NET_OK) *out = cur->map;
    plat_mutex_unlock(&lock);
    return e;
}

static int32_t sb_members(void *ctx, SteamNetId *out, int32_t cap) {
    if (cap < 0 || (cap && !out)) return STEAM_NET_EINVAL;
    SteamNetSlotMap m;
    int32_t e = sb_slot_map(ctx, &m), n = 0;
    if (e != STEAM_NET_OK) return e;
    for (int i = 0; i < SPRB_SLOTS; i++) {
        if (!m.slots[i]) continue;
        if (n < cap) out[n] = m.slots[i];
        n++;
    }
    return n;
}

static int32_t sb_send(void *ctx, SteamNetId to, const void *p, uint32_t len) {
    (void)ctx;
    if (!p || !len || !to) return STEAM_NET_EINVAL;
    if (len > SPRB_DATA_MAX) return STEAM_NET_ETOOBIG;
    plat_mutex_lock(&lock);
    Link *k = cur;
    int32_t e = link_state(k);
    if (e == STEAM_NET_OK) {
        uint8_t *at = out_place(k, OUT_RESERVED);
        if (to == k->self) e = STEAM_NET_EINVAL;
        else if (slot_of(k->map.slots, to) < 0) e = STEAM_NET_EPEER;
        else if (!at) e = STEAM_NET_EAGAIN;
        else out_add(k, sprb_put_data(at, SPRB_SEND_UNRELIABLE, to, p, len));
    }
    plat_mutex_unlock(&lock);
    return e;
}

static int32_t sb_recv(void *ctx, SteamNetId *from, void *p, uint32_t cap) {
    (void)ctx;
    if (!from || !p || !cap) return STEAM_NET_EINVAL;
    for (;;) {
        plat_mutex_lock(&lock);
        Link *k = cur;
        if (!k || !k->in_count) {
            plat_mutex_unlock(&lock);
            return k ? STEAM_NET_EAGAIN : STEAM_NET_EOFFLINE;
        }
        unsigned at = k->in_head;
        SteamNetId who = k->in_from[at];
        uint32_t n = k->in_len[at];
        int here = slot_of(k->map.slots, who) >= 0;
        if (here && n <= cap) memcpy(p, k->in_data[at], n);
        k->in_head = (at + 1) % IN_MAX;
        k->in_count--;
        SteamNetFilter filter = k->filter;
        void *user = k->filter_user;
        plat_mutex_unlock(&lock);
        if (!here || !filter || !filter(user, who)) continue;
        if (n > cap) return STEAM_NET_ETOOBIG;
        *from = who;
        return (int32_t)n;
    }
}

static int32_t sb_filter(void *ctx, SteamNetFilter filter, void *user) {
    (void)ctx;
    plat_mutex_lock(&lock);
    Link *k = cur;
    if (k) {
        k->filter = filter;
        k->filter_user = user;
        k->filter_new = 1;
        plat_cond_broadcast(&changed);
    }
    plat_mutex_unlock(&lock);
    return k ? STEAM_NET_OK : STEAM_NET_EOFFLINE;
}

static void send_allowed(Link *k, SteamNetFilter filter, void *user, const SteamNetSlotMap *m, SteamNetId self) {
    uint64_t peers[SPRB_SLOTS];
    uint32_t n = 0;
    for (int i = 0; filter && i < SPRB_SLOTS; i++)
        if (m->slots[i] && m->slots[i] != self && filter(user, m->slots[i])) peers[n++] = m->slots[i];
    plat_mutex_lock(&lock);
    if (!k->failed) {
        uint8_t *p = out_place(k, 0);
        if (p) out_add(k, sprb_put_allowed(p, m->epoch, peers, n));
        else link_fail(k, TEXT_SILENT);
    }
    plat_mutex_unlock(&lock);
}

static int32_t sb_poll(void *ctx, uint32_t ms) {
    (void)ctx;
    uint64_t end = plat_now_ns() + (uint64_t)ms * 1000000u;
    plat_mutex_lock(&lock);
    Link *k = cur;
    if (!k) {
        plat_mutex_unlock(&lock);
        return STEAM_NET_EOFFLINE;
    }
    for (;;) {
        uint64_t now = plat_now_ns();
        watch(k, now);
        if (k->failed || k->gone || k->events || k->in_count || k->filter_new || k->note || now >= end) break;
        plat_cond_wait_ns(&changed, &lock, end - now);
    }
    int32_t r = (int32_t)k->events;
    const char *say = k->note;
    k->events = 0;
    k->note = NULL;
    if (r & (STEAM_NET_EV_LOBBY_GONE | STEAM_NET_EV_OFFLINE)) say = gone_text(k);
    else if (k->gone) r = k->gone;
    else if (k->failed) say = k->failed, r = STEAM_NET_EOFFLINE;
    int list = k->filter_new && !k->failed && !k->gone;
    if (list) k->filter_new = 0;
    SteamNetFilter filter = k->filter;
    void *user = k->filter_user;
    SteamNetSlotMap m = k->map;
    SteamNetId self = k->self;
    plat_mutex_unlock(&lock);
    if (say) rt_log("%s: %s", k->client->name, say);
    if (r > 0 && (r & STEAM_NET_EV_SLOTS)) {
        int players = 0;
        for (int i = 0; i < SPRB_SLOTS; i++) players += m.slots[i] != 0;
        rt_log("%s: %d of %d places in the room are taken", k->client->name, players, SPRB_SLOTS);
    }
    if (list) send_allowed(k, filter, user, &m, self);
    return r;
}

// ---- for the backends

static void bridge_begin(void) {
    plat_mutex_lock(&lock);
    find_gen = cancel_gen;
    announced = 1;
    plat_mutex_unlock(&lock);
}

void bridge_add(BridgeClient *c) {
    c->ops = (SteamNetOps){
        .abi = STEAM_NET_ABI,
        .size = sizeof(SteamNetOps),
        .ctx = c,
        .init = sb_init,
        .shutdown = sb_shutdown,
        .get_local_id = sb_local_id,
        .get_lobby_members = sb_members,
        .send_unreliable = sb_send,
        .recv_message = sb_recv,
        .poll_callbacks = sb_poll,
        .set_session_filter = sb_filter,
        .get_slot_map = sb_slot_map,
    };
    c->transport = (LanTransport){
        .name = c->name,
        .begin = bridge_begin,
        .find = c->find,
        .leave = bridge_leave,
        .open = sm_open,
        .close = sm_close,
        .reuse = sm_reuse,
        .buffer = sm_buffer,
        .bind = sm_bind,
        .send = sm_send,
        .recv = sm_recv,
        .wait = sm_wait,
        .wake = sm_wake,
        .is_up = sm_is_up,
    };
    lan_transport_add(&c->transport);
}

void bridge_find_begin(void) {
    plat_mutex_lock(&lock);
    if (!announced) find_gen = cancel_gen;
    announced = 0;
    removed = 0;
    plat_mutex_unlock(&lock);
}

int bridge_cancelled(void) {
    plat_mutex_lock(&lock);
    int gone = cancel_gen != find_gen;
    plat_mutex_unlock(&lock);
    return gone;
}

int bridge_find(BridgeClient *c, LanNet *out, char *why, size_t n) {
    if (why && n) *why = 0;
    int e = sm_attach_ops_ex(&c->ops, 1, out, why, n);
    if (e && why && n && !*why) snprintf(why, n, "%s", c->texts[BRIDGE_UNUSABLE]);
    if (!e) {
        snprintf(out->name, sizeof out->name, "%s", c->label);
        plat_mutex_lock(&lock);
        out->room = cur && cur->want_mode ? LAN_ROOM_OPENED : LAN_ROOM_JOINED;
        plat_mutex_unlock(&lock);
    }
    return !e;
}

int bridge_code(const BridgeClient *c, char *out, size_t cap) {
    if (!out || !cap) return 0;
    out[0] = 0;
    if (cap <= SPRB_CODE_LEN) return 0;
    plat_mutex_lock(&lock);
    int ok = cur && cur->client == c && link_state(cur) == STEAM_NET_OK && cur->code[0];
    if (ok) memcpy(out, cur->code, SPRB_CODE_LEN + 1);
    plat_mutex_unlock(&lock);
    return ok;
}

static int in_room(const BridgeClient *c) {   // under lock
    return cur && cur->client == c && link_state(cur) == STEAM_NET_OK && !cur->cancelled && !cur->closing;
}

int bridge_room(const BridgeClient *c, BridgeRoom *out) {
    plat_mutex_lock(&lock);
    int ok = in_room(c);
    if (ok) *out = (BridgeRoom){cur->room, cur->want_mode != 0, cur->map};
    plat_mutex_unlock(&lock);
    return ok;
}

int bridge_players(const BridgeClient *c, int *hosting, uint64_t others[SPRB_SLOTS]) {
    int n = 0;
    *hosting = 0;
    if (others) memset(others, 0, SPRB_SLOTS * sizeof *others);
    plat_mutex_lock(&lock);
    if (in_room(c)) {
        *hosting = cur->want_mode != 0;
        for (int i = 0; i < SPRB_SLOTS; i++) {
            const uint64_t id = cur->map.slots[i];
            n += id != 0;
            if (others && id != cur->self) others[i] = id;
        }
    }
    plat_mutex_unlock(&lock);
    return n;
}

int bridge_remove(const BridgeClient *c, uint64_t player) {
    plat_mutex_lock(&lock);
    uint8_t *p = in_room(c) && cur->want_mode && player != cur->self && slot_of(cur->map.slots, player) >= 0 ?
                 out_place(cur, OUT_CORE_RESERVED) : NULL;
    if (p) out_add(cur, sprb_put_u64(p, SPRB_REMOVE_PEER, player));
    plat_mutex_unlock(&lock);
    return p != NULL;
}

int bridge_was_removed(void) {
    plat_mutex_lock(&lock);
    int was = removed;
    plat_mutex_unlock(&lock);
    return was;
}

int bridge_put(const BridgeClient *c, unsigned room, const uint8_t *frame, uint32_t len) {
    SprbFrame f;
    if (!c->next || !frame || len > SPRB_FRAME_MAX || c->next(frame, len, 0, &f) != (int)len ||
        sprb_next(frame, len, 0, &f) >= 0)
        return 0;
    plat_mutex_lock(&lock);
    // Keep headroom above game SEND_UNRELIABLE frames so host commands are not starved, while leaving core control slots.
    uint8_t *p = room && in_room(c) && cur->want_mode && cur->room == room ? out_place(cur, OUT_CORE_RESERVED) : NULL;
    if (p) {
        memcpy(p, frame, len);
        out_add(cur, len);
    }
    plat_mutex_unlock(&lock);
    return p != NULL;
}
