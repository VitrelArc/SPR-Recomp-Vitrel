// The game's side of the optional programs that carry LAN Play over the internet. bridge_client.c starts one, speaks
// steam_bridge_proto.h with it and offers it to the virtual subnet (lan_router.h). lan_steam_bridge.c,
// lan_eos_bridge.c and lan_direct_bridge.c only say which program, which lobby and which words. One link exists at a time.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "lan.h"
#include "platform.h"
#include "steam_bridge_proto.h"
#include "steam_net_abi.h"

enum {
    BRIDGE_ENDED, BRIDGE_SILENT, BRIDGE_BROKEN, BRIDGE_VERSION, BRIDGE_GONE, BRIDGE_OFFLINE, BRIDGE_PROTOCOL,
    BRIDGE_PROBLEM, BRIDGE_BUSY, BRIDGE_MEMORY, BRIDGE_START, BRIDGE_THREADS, BRIDGE_UNUSABLE, BRIDGE_TEXTS
};

// The fixed texts of a backend; n is a string literal such as "Steam" or "EOS".
#define BRIDGE_COMMON_TEXTS(n, offline) { \
    [BRIDGE_ENDED] = "the " n " bridge ended", \
    [BRIDGE_SILENT] = "the " n " bridge does not answer", \
    [BRIDGE_BROKEN] = "the " n " bridge sent invalid data", \
    [BRIDGE_VERSION] = "the " n " bridge is of another version than this program", \
    [BRIDGE_GONE] = "the " n " lobby was closed", \
    [BRIDGE_OFFLINE] = offline, \
    [BRIDGE_PROTOCOL] = "the " n " bridge did not understand this program", \
    [BRIDGE_PROBLEM] = "the " n " bridge reported a problem", \
    [BRIDGE_BUSY] = "the " n " bridge is already in use", \
    [BRIDGE_MEMORY] = "not enough memory for the " n " bridge", \
    [BRIDGE_START] = "the " n " bridge could not be started", \
    [BRIDGE_THREADS] = "the " n " bridge's threads could not be started", \
    [BRIDGE_UNUSABLE] = "the " n " bridge could not be used", \
}

enum { BRIDGE_ASK_MAX = 128 };

// What one attempt does, from the settings of that moment.
typedef struct {
    const char *path;                   // the program: fixed below, or a string that stays valid
    char fixed[PLAT_PATH_MAX];
    uint32_t mode;                      // SPRB_LOBBY_* of the lobby to create; 0: join one
    uint8_t ask[BRIDGE_ASK_MAX];        // the whole frame that creates or joins the lobby
    uint32_t ask_len;
    uint32_t hello_ms, open_ms;         // how long the program may take to sign in, and to open or join the lobby
    const char *late;                   // the text when open_ms passed
    const char *(*search_timeout)(const uint32_t saw[3]);   // optional detail from this link's last SPRB_SEARCH
    int invite_ui;                      // open the invitation window once the lobby is there
    unsigned room;                      // the backend's own number of this attempt, for bridge_room and bridge_put
} BridgePlan;

// Where the link stands when BridgeClient.extra gets a frame.
typedef struct {
    unsigned room;                      // BridgePlan.room
    int hosting, in_room;
    const SteamNetSlotMap *map;         // valid while in_room
} BridgeView;

typedef struct BridgeClient {
    const char *name;                   // the value of net_transport, also in the log
    const char *label;                  // LanNet.name
    const char *const *texts;           // BRIDGE_TEXTS of them
    const char *(*plan)(BridgePlan *p); // p is zeroed. NULL, or the fixed text that says why it cannot start
    const char *(*error)(uint32_t code);   // the text of a SPRB_ERR_* of this backend; NULL: a common one
    int (*find)(LanNet *out, uint32_t want, char *why, size_t n);   // calls bridge_find
    int room_codes;                     // a host gets a LOBBY_CODE before its first LOBBY_STATE
    // Both or neither: a program with frames beyond steam_bridge_proto.h. next reads them all in place of sprb_next, extra
    // takes those this file does not know, after the first question was sent. 0 from it: a protocol violation. It runs
    // under this file's lock, so it must not call this file.
    int (*next)(const uint8_t *buf, size_t have, int from_bridge, SprbFrame *out);
    int (*extra)(const SprbFrame *f, const BridgeView *v);
    int by_invitation;                  // every room is invite-only with its owner at place 0, and nobody searches for one
    // May be NULL. While this side hosts: may this player, who was not in the room before, be in it? 0: a protocol
    // violation. Under this file's lock too.
    int (*admits)(unsigned room, uint64_t player);
    // May be NULL. A room broke off, not because this side left it. text: one that stays valid. Under this file's lock too.
    void (*ended)(unsigned room, const char *text);
    SteamNetOps ops;                    // this and transport are filled by bridge_add
    LanTransport transport;
} BridgeClient;

void bridge_add(BridgeClient *c);       // before main only, from a constructor; c stays valid
// A find begins with bridge_find_begin, before anything slow. A leave from then on ends it: bridge_cancelled says so to a
// find that waits for something else or tries twice, and bridge_find looks by itself. When ov_lan.c announced the find
// (LanTransport.begin), a leave counts from there.
void bridge_find_begin(void);
int bridge_cancelled(void);
// Shared prompt state between a transport's find thread and the menu thread (single atomic int).
// Waiting questions are > 0 (e.g. 1, or DIRECT_ASK_ROOM/HOST/JOIN); answers are stored negated (< 0) so waiting states
// and answers never collide and an answer counts only while a question is waiting.
typedef struct {
    int state;   // 0: idle, > 0: waiting question kind, < 0: winning answer (-answer)
} BridgeAsk;

void bridge_ask_reset(BridgeAsk *a);
int bridge_ask_asking(const BridgeAsk *a);                 // > 0 while waiting (question kind), else 0
void bridge_ask_answer(BridgeAsk *a, int answer);          // answer > 0; ignored unless waiting
int bridge_ask_wait(BridgeAsk *a, int question, int back); // question > 0, back > 0; 3 min or leave -> back
int bridge_ask_last(const BridgeAsk *a);                   // winning answer (> 0), or 0 before any answer

// Looks up fw's helper program in one place (env override if set, never falling back; else verified net/<fw>/, hashed
// once). Sets p->path and returns NULL on success, else a fixed reason text.
const char *bridge_find_program(BridgePlan *p, int fw, const char *override_path, const char *bad_override,
                                const char *missing);

int bridge_find(BridgeClient *c, LanNet *out, char *why, size_t n);   // LanTransport.find
// The code of the lobby c hosts now: 1 with SPRB_CODE_LEN characters and an end, else 0 and an empty out. Any thread.
int bridge_code(const BridgeClient *c, char *out, size_t cap);
// The room c is in now and has not left: 1 with what is known of it. Any thread.
typedef struct {
    unsigned room;                      // BridgePlan.room
    int hosting;
    SteamNetSlotMap map;
} BridgeRoom;
int bridge_room(const BridgeClient *c, BridgeRoom *out);
// How many players are in that room, 0 without one. others (may be NULL): who has which place, 0 for a free one and for
// this player's own.
int bridge_players(const BridgeClient *c, int *hosting, uint64_t others[SPRB_SLOTS]);
// The host takes a player out of the room. 0: not the host, or no such player. Any thread, never waits.
int bridge_remove(const BridgeClient *c, uint64_t player);
int bridge_was_removed(void);   // 1: the last room ended because its host took this player out
// Queues one whole frame that only c->next knows for the room with this number, when c is still in it and hosts it. Never
// waits. 0: not sent. Any thread.
int bridge_put(const BridgeClient *c, unsigned room, const uint8_t *frame, uint32_t len);
