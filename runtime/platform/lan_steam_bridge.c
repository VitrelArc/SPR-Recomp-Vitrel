// LAN Play over Steam: the transport "steam". No Steam code or headers: bridge_client.c talks to the separate, optional
// program spr-steam-bridge. This file only turns the settings into what that program is asked for.
#include <stdio.h>
#include <string.h>

#include "bridge_client.h"
#include "cfg.h"
#include "net_install.h"
#include "net_settings.h"
#include "steam_bridge.h"

#define STEAM_OFFLINE "Steam is not running or not signed in"
#define NO_FRIEND "no Steam friend has a room open"
static const char *const steam_texts[BRIDGE_TEXTS] = BRIDGE_COMMON_TEXTS("Steam", STEAM_OFFLINE);

static const char *steam_error(uint32_t code) {
    switch (code) {
    case SPRB_ERR_NO_STEAM: return STEAM_OFFLINE;
    case SPRB_ERR_CREATE: return "Steam did not open a lobby";
    case SPRB_ERR_JOIN: return "the Steam lobby could not be joined";
    case SPRB_ERR_FULL: return "the Steam lobby is full";
    case SPRB_ERR_NOT_ALLOWED: return "the Steam lobby is only for friends or invited players";
    case SPRB_ERR_NO_INVITATION: return "no Steam invitation was accepted";
    case SPRB_ERR_NO_RELAY: return "Steam's relay network is not reachable";
    case SPRB_ERR_REMOVED: return "the host removed you from the room";
    case SPRB_ERR_INVITE_UI: return "the Steam invitation window could not be opened";
    default: return NULL;
    }
}

// steam_lobby = auto looks for a direct friend's lobby first and opens one for friends when there is none: two starts of
// the bridge, told apart by this. steam_find is the only writer, and find never overlaps itself (lan.h).
static int hosting;

static int is_auto(const char *lobby) { return lobby && !strcmp(lobby, "auto"); }
static int is_ask(const char *lobby) { return !lobby || !*lobby || !strcmp(lobby, "ask"); }

static BridgeAsk ask;   // only one find runs at a time (lan.h), the menu answers from the present thread

int steam_bridge_asking(void) { return bridge_ask_asking(&ask) != 0; }
void steam_bridge_answer(int answer) { bridge_ask_answer(&ask, answer); }

// Steam reports friends with this AppID, those in any lobby and those in a room of this game. No report means zero.
static const char *no_room(const uint32_t saw[3]) {
    if (!saw[0]) return "no Steam friend is in the game. Add the host as a friend on Steam";
    if (!saw[2]) return "a Steam friend is playing but no room is open yet";
    return "the room may be full or the host may not be your direct Steam friend";
}

// The program: TOTK_STEAM_BRIDGE, or the one in net/steam/ when that is unset. A wrong override never falls back.
static const char *steam_plan(BridgePlan *p) {
    const char *transport = lan_chosen(cfg_get("TOTK_NET_TRANSPORT"));
    const char *lobby = cfg_get("TOTK_STEAM_LOBBY");
    if (!transport || strcmp(transport, "steam")) return "net_transport is not steam";
    int search = is_auto(lobby) && !hosting;
    if (is_auto(lobby)) p->mode = search ? 0 : SPRB_LOBBY_FRIENDS;
    else if (is_ask(lobby)) p->mode = bridge_ask_last(&ask) == STEAM_ASK_JOIN ? 0 : SPRB_LOBBY_FRIENDS;
    else if (!strcmp(lobby, "invite")) p->mode = SPRB_LOBBY_INVITE;
    else if (!strcmp(lobby, "friends")) p->mode = SPRB_LOBBY_FRIENDS;
    else if (!strcmp(lobby, "join")) p->mode = 0;
    else return "steam_lobby must be ask, auto, invite, friends or join";
    const char *bad = bridge_find_program(p, NET_FW_STEAM, net_bridge_override(), NULL, "the Steam bridge is not installed");
    if (bad) return bad;
    p->ask_len = p->mode ? sprb_put_create(p->ask, p->mode) : sprb_put_u64(p->ask, SPRB_JOIN_LOBBY, 0);
    p->hello_ms = 10000;
    p->open_ms = p->mode ? 20000 : search ? 12000 : 45000;   // the lobby opens; a friend's room is found
    p->late = p->mode ? "Steam did not open a lobby in time" : NO_FRIEND;
    if (!p->mode && !search) p->search_timeout = no_room;
    p->invite_ui = p->mode == SPRB_LOBBY_INVITE;
    return NULL;
}

static int steam_find(LanNet *out, uint32_t want, char *why, size_t n);

static BridgeClient steam_client = {
    .name = "steam",
    .label = "Steam",
    .texts = steam_texts,
    .plan = steam_plan,
    .error = steam_error,
    .find = steam_find,
};

int steam_bridge_players(int *hosted, uint64_t others[4]) { return bridge_players(&steam_client, hosted, others); }
int steam_bridge_remove(uint64_t player) { return bridge_remove(&steam_client, player); }

static int steam_find(LanNet *out, uint32_t want, char *why, size_t n) {
    (void)want;
    hosting = 0;
    bridge_find_begin();
    bridge_ask_reset(&ask);
    if (is_ask(cfg_get("TOTK_STEAM_LOBBY"))) {
        BridgePlan plan = {0};
        const char *bad = steam_plan(&plan);   // no question when the program is not there
        if (!bad && bridge_ask_wait(&ask, STEAM_ASK_WAITING, STEAM_ASK_BACK) == STEAM_ASK_BACK) bad = "cancelled";
        if (bad) {
            if (why && n) snprintf(why, n, "%s", bad);
            return 0;
        }
    }
    int ok = bridge_find(&steam_client, out, why, n);
    if (ok || !is_auto(cfg_get("TOTK_STEAM_LOBBY")) || !why || !n || strcmp(why, NO_FRIEND)) return ok;
    why[0] = 0;
    hosting = 1;
    return bridge_find(&steam_client, out, why, n);
}

static void __attribute__((constructor)) steam_register(void) { bridge_add(&steam_client); }
