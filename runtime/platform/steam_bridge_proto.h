// SPDX-License-Identifier: MIT
// What the game and the optional spr-steam-bridge program say to each other over the bridge's stdin and stdout.
// Stands alone (C11 and C++), so that the bridge can include it without any other file of this repository.
//
// A frame is a header of 12 bytes and a body. All numbers are little endian, whatever the host is.
//   0  u32 magic "SPRB"    4  u16 version    6  u16 type    8  u32 length of the body
// The first six bytes keep their meaning in every version. Each type has a fixed body length or a fixed range; any
// other length, an unknown type or a type of the other direction is a malformed frame, after which the link ends:
// a byte stream has no safe place to go on from.
//
// Rules for the bridge:
//   - Windows: _setmode(_fileno(stdin), _O_BINARY) and the same for stdout, before the first byte.
//   - Keep a private copy of stdout for frames, not inheritable, and point stdout itself to the null device before
//     Steam is loaded: a library that prints would break the framing. The same for stdin.
//   - End of file on stdin or a failed write means that the game is gone: leave the lobby and exit.
//   - Close the frame pipe only after the lobby is left and Steam is shut down; the game may then end the process.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define SPRB_MAGIC 0x42525053u          // the bytes 'S' 'P' 'R' 'B'
#define SPRB_ARGUMENT "--spr-ipc"       // the only argument the game passes

enum {
    SPRB_VERSION = 3,
    SPRB_HEADER = 12,
    SPRB_SLOTS = 4,
    SPRB_DATA_MAX = 4108,               // one message between players: 12-byte router header + 4096-byte live payload
    SPRB_BODY_MAX = 8 + SPRB_DATA_MAX,
    SPRB_FRAME_MAX = SPRB_HEADER + SPRB_BODY_MAX,
    SPRB_LOBBY_BODY = 56,
    SPRB_ALLOWED_BODY = 32,
    SPRB_CODE_LEN = 12                  // a room code: 12 of 32 characters, 60 bits
};

enum {
    // game to bridge
    SPRB_HELLO = 0x01,                  // empty; always first
    SPRB_CREATE_LOBBY = 0x02,           // u32 mode, u32 members (SPRB_SLOTS)
    SPRB_JOIN_LOBBY = 0x03,             // u64 lobby; 0: a room of a friend, or the invitation the player accepts in Steam
    SPRB_OPEN_INVITE_UI = 0x04,         // empty
    SPRB_LEAVE_LOBBY = 0x05,            // empty
    SPRB_SET_ALLOWED_PEERS = 0x06,      // u32 epoch, u32 count, u64 peers[3]; replaces the list, which starts empty
    SPRB_SEND_UNRELIABLE = 0x07,        // u64 to, 1 to SPRB_DATA_MAX bytes
    SPRB_SHUTDOWN = 0x08,               // empty; leave, shut Steam down, close the pipe, exit
    SPRB_JOIN_CODE = 0x09,              // char code[SPRB_CODE_LEN]; EOS only, in place of JOIN_LOBBY
    SPRB_REMOVE_PEER = 0x0A,            // u64 peer; host only: out of the room, and not let in again while it is open
    // bridge to game
    SPRB_FROM_BRIDGE = 0x80,            // the bit all of these have
    SPRB_HELLO_ACK = 0x81,              // u64 own identity; Steam runs and the user is signed in
    SPRB_LOBBY_STATE = 0x82,            // SprbLobby; on every change, and unchanged every 2 seconds as a sign of life
    SPRB_RECV_MSG = 0x83,               // u64 from, 1 to SPRB_DATA_MAX bytes
    SPRB_LOBBY_GONE = 0x84,             // empty
    SPRB_OFFLINE = 0x85,                // empty; Steam went away
    SPRB_PEER_LOST = 0x86,              // u64 peer
    SPRB_ERROR = 0x87,                  // u32 SPRB_ERR_*
    SPRB_LOBBY_CODE = 0x88,             // char code[SPRB_CODE_LEN]; EOS host only, once, before the first LOBBY_STATE
    SPRB_SEARCH = 0x89                  // u32 friends in a program with this AppID, u32 of them in a lobby, u32 in a room of
                                        // this program; Steam only, on every change while JOIN_LOBBY 0 looks for one
};

enum { SPRB_LOBBY_FRIENDS = 1, SPRB_LOBBY_INVITE = 2 };

// Only the number crosses the pipe. The game has its own fixed text for each.
enum {
    SPRB_ERR_VERSION = 1, SPRB_ERR_NO_STEAM = 2, SPRB_ERR_CREATE = 3, SPRB_ERR_JOIN = 4, SPRB_ERR_FULL = 5,
    SPRB_ERR_NOT_ALLOWED = 6, SPRB_ERR_NO_INVITATION = 7, SPRB_ERR_NO_RELAY = 8, SPRB_ERR_INVITE_UI = 9,
    SPRB_ERR_PROTOCOL = 10, SPRB_ERR_INTERNAL = 11,
    // EOS only
    SPRB_ERR_NO_EOS = 12,               // no connection, or device sign-in failed
    SPRB_ERR_BAD_CONFIG = 13,           // eos_config.ini is missing or invalid
    SPRB_ERR_BAD_CODE = 14,             // no lobby has this room code
    // both
    SPRB_ERR_REMOVED = 15               // the host took this player out of the room
};

enum { SPRB_EFRAME = -1, SPRB_EVERSION = -2 };   // sprb_next

typedef struct {
    uint16_t type;
    uint32_t len;
    const uint8_t *body;                // inside the caller's buffer
} SprbFrame;

typedef struct {
    uint32_t epoch, mode;               // epoch: from 1, one higher with each change the owner makes
    uint64_t owner_id;
    uint32_t slot_count;                // always SPRB_SLOTS
    uint64_t slots[SPRB_SLOTS];         // identities; 0: free
} SprbLobby;

static inline void sprb_w16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static inline void sprb_w32(uint8_t *p, uint32_t v) {
    sprb_w16(p, (uint16_t)v);
    sprb_w16(p + 2, (uint16_t)(v >> 16));
}
static inline void sprb_w64(uint8_t *p, uint64_t v) {
    sprb_w32(p, (uint32_t)v);
    sprb_w32(p + 4, (uint32_t)(v >> 32));
}
static inline uint16_t sprb_r16(const uint8_t *p) { return (uint16_t)(p[0] | (unsigned)p[1] << 8); }
static inline uint32_t sprb_r32(const uint8_t *p) { return sprb_r16(p) | (uint32_t)sprb_r16(p + 2) << 16; }
static inline uint64_t sprb_r64(const uint8_t *p) { return sprb_r32(p) | (uint64_t)sprb_r32(p + 4) << 32; }

static inline int sprb_body_ok(uint16_t type, uint32_t len) {
    switch (type) {
    case SPRB_HELLO: case SPRB_OPEN_INVITE_UI: case SPRB_LEAVE_LOBBY: case SPRB_SHUTDOWN:
    case SPRB_LOBBY_GONE: case SPRB_OFFLINE:
        return len == 0;
    case SPRB_CREATE_LOBBY: case SPRB_JOIN_LOBBY: case SPRB_HELLO_ACK: case SPRB_PEER_LOST:
    case SPRB_REMOVE_PEER:
        return len == 8;
    case SPRB_JOIN_CODE: case SPRB_LOBBY_CODE:
        return len == SPRB_CODE_LEN;
    case SPRB_SEARCH:
        return len == 12;
    case SPRB_ERROR:
        return len == 4;
    case SPRB_SET_ALLOWED_PEERS:
        return len == SPRB_ALLOWED_BODY;
    case SPRB_LOBBY_STATE:
        return len == SPRB_LOBBY_BODY;
    case SPRB_SEND_UNRELIABLE: case SPRB_RECV_MSG:
        return len > 8 && len <= SPRB_BODY_MAX;
    default:
        return 0;
    }
}

// The first frame of the have bytes at buf. Returns its whole size, 0 when more bytes are needed, SPRB_EVERSION or
// SPRB_EFRAME. from_bridge: 1 in the game, 0 in the bridge. The length is checked against its type before any sum.
static inline int sprb_next(const uint8_t *buf, size_t have, int from_bridge, SprbFrame *out) {
    if (have < SPRB_HEADER) return 0;
    if (sprb_r32(buf) != SPRB_MAGIC) return SPRB_EFRAME;
    if (sprb_r16(buf + 4) != SPRB_VERSION) return SPRB_EVERSION;
    uint16_t type = sprb_r16(buf + 6);
    uint32_t len = sprb_r32(buf + 8);
    if (((type & SPRB_FROM_BRIDGE) != 0) != (from_bridge != 0) || !sprb_body_ok(type, len)) return SPRB_EFRAME;
    if (have - SPRB_HEADER < len) return 0;
    out->type = type, out->len = len, out->body = buf + SPRB_HEADER;
    return (int)(SPRB_HEADER + len);
}

// The writers take SPRB_FRAME_MAX bytes at out and return the frame's size, or 0 when the arguments fit no frame.
static inline uint32_t sprb_put(uint8_t *out, uint16_t type, const void *body, uint32_t len) {
    if (!sprb_body_ok(type, len) || (len && !body)) return 0;
    sprb_w32(out, SPRB_MAGIC);
    sprb_w16(out + 4, SPRB_VERSION);
    sprb_w16(out + 6, type);
    sprb_w32(out + 8, len);
    if (len) memcpy(out + SPRB_HEADER, body, len);
    return SPRB_HEADER + len;
}

static inline uint32_t sprb_put_u64(uint8_t *out, uint16_t type, uint64_t v) {   // JOIN_LOBBY, REMOVE_PEER, HELLO_ACK, PEER_LOST
    uint8_t b[8];
    sprb_w64(b, v);
    return sprb_put(out, type, b, sizeof b);
}

static inline uint32_t sprb_put_create(uint8_t *out, uint32_t mode) {
    uint8_t b[8];
    sprb_w32(b, mode);
    sprb_w32(b + 4, SPRB_SLOTS);
    return sprb_put(out, SPRB_CREATE_LOBBY, b, sizeof b);
}

static inline uint32_t sprb_put_error(uint8_t *out, uint32_t code) {
    uint8_t b[4];
    sprb_w32(b, code);
    return sprb_put(out, SPRB_ERROR, b, sizeof b);
}

static inline uint32_t sprb_put_search(uint8_t *out, uint32_t playing, uint32_t in_lobby, uint32_t ours) {
    uint8_t b[12];
    sprb_w32(b, playing);
    sprb_w32(b + 4, in_lobby);
    sprb_w32(b + 8, ours);
    return sprb_put(out, SPRB_SEARCH, b, sizeof b);
}

// Room codes use 2-9 and A-Z without I and O: 32 unambiguous characters.
static inline int sprb_code_char_ok(char c) {
    return (c >= '2' && c <= '9') || (c >= 'A' && c <= 'Z' && c != 'I' && c != 'O');
}

static inline int sprb_code_ok(const char *code) {
    for (int i = 0; i < SPRB_CODE_LEN; i++)
        if (!sprb_code_char_ok(code[i])) return 0;
    return 1;
}

static inline uint32_t sprb_put_code(uint8_t *out, uint16_t type, const char *code) {
    if ((type != SPRB_JOIN_CODE && type != SPRB_LOBBY_CODE) || !code || !sprb_code_ok(code)) return 0;
    return sprb_put(out, type, code, SPRB_CODE_LEN);
}

static inline int sprb_get_code(const SprbFrame *f, char out[SPRB_CODE_LEN + 1]) {
    if (!f || !out || (f->type != SPRB_JOIN_CODE && f->type != SPRB_LOBBY_CODE) || f->len != SPRB_CODE_LEN) return 0;
    char code[SPRB_CODE_LEN + 1] = {0};
    memcpy(code, f->body, SPRB_CODE_LEN);
    if (!sprb_code_ok(code)) return 0;
    memcpy(out, code, sizeof code);
    return 1;
}

static inline uint32_t sprb_put_data(uint8_t *out, uint16_t type, uint64_t peer, const void *p, uint32_t len) {
    if ((type != SPRB_SEND_UNRELIABLE && type != SPRB_RECV_MSG) || !p || !len || len > SPRB_DATA_MAX) return 0;
    sprb_w32(out, SPRB_MAGIC);
    sprb_w16(out + 4, SPRB_VERSION);
    sprb_w16(out + 6, type);
    sprb_w32(out + 8, 8 + len);
    sprb_w64(out + SPRB_HEADER, peer);
    memcpy(out + SPRB_HEADER + 8, p, len);
    return SPRB_HEADER + 8 + len;
}

static inline uint32_t sprb_put_allowed(uint8_t *out, uint32_t epoch, const uint64_t *peers, uint32_t count) {
    uint8_t b[SPRB_ALLOWED_BODY] = {0};
    if (count > SPRB_SLOTS - 1 || (count && !peers)) return 0;
    sprb_w32(b, epoch);
    sprb_w32(b + 4, count);
    for (uint32_t i = 0; i < count; i++) sprb_w64(b + 8 + 8 * i, peers[i]);
    return sprb_put(out, SPRB_SET_ALLOWED_PEERS, b, sizeof b);
}

static inline int sprb_get_allowed(const SprbFrame *f, uint32_t *epoch, uint64_t peers[SPRB_SLOTS - 1], uint32_t *count) {
    if (f->type != SPRB_SET_ALLOWED_PEERS || f->len != SPRB_ALLOWED_BODY) return 0;
    uint32_t n = sprb_r32(f->body + 4);
    if (n > SPRB_SLOTS - 1) return 0;
    *epoch = sprb_r32(f->body);
    *count = n;
    for (uint32_t i = 0; i < n; i++)
        if (!(peers[i] = sprb_r64(f->body + 8 + 8 * i))) return 0;
    return 1;
}

static inline uint32_t sprb_put_lobby(uint8_t *out, const SprbLobby *s) {
    uint8_t b[SPRB_LOBBY_BODY] = {0};
    if (s->slot_count != SPRB_SLOTS) return 0;
    sprb_w32(b, s->epoch);
    sprb_w32(b + 4, s->mode);
    sprb_w64(b + 8, s->owner_id);
    sprb_w32(b + 16, s->slot_count);    // the four bytes after it are 0
    for (int i = 0; i < SPRB_SLOTS; i++) sprb_w64(b + 24 + 8 * i, s->slots[i]);
    return sprb_put(out, SPRB_LOBBY_STATE, b, sizeof b);
}

static inline int sprb_get_lobby(const SprbFrame *f, SprbLobby *s) {
    if (f->type != SPRB_LOBBY_STATE || f->len != SPRB_LOBBY_BODY) return 0;
    s->epoch = sprb_r32(f->body);
    s->mode = sprb_r32(f->body + 4);
    s->owner_id = sprb_r64(f->body + 8);
    s->slot_count = sprb_r32(f->body + 16);
    for (int i = 0; i < SPRB_SLOTS; i++) s->slots[i] = sprb_r64(f->body + 24 + 8 * i);
    return s->slot_count == SPRB_SLOTS && !sprb_r32(f->body + 20);
}
