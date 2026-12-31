// How the real Steam helper (tools/steam_bridge/spr_steam_bridge.cpp) looks for a friend's room, against a stand-in for
// the Steamworks SDK. Everyone with AppID 480 shares one pool of lobbies, so most of what it sees is not a room of this
// game. tests/lan_test.py writes the header names the helper includes; each of them only includes fake_steam.h.
#define main bridge_main
#include "../tools/steam_bridge/spr_steam_bridge.cpp"
#undef main

namespace {

#define CHECK(expr) do { \
    if (!(expr)) { std::fprintf(stderr, "Steam search check failed at line %d: %s\n", __LINE__, #expr); std::exit(1); } \
} while (0)

constexpr uint64_t ME = 1, ANNA = 2, BEN = 3, STRANGER = 77, ROOM_A = 9001, ROOM_B = 9002;

std::string slots(uint32_t epoch, std::array<uint64_t, 4> who) {
    SlotMap m;
    m.epoch = epoch;
    for (int i = 0; i < 4; ++i) m.slots[i] = who[i];
    return encode_slots(m);
}

FakeLobby room(uint64_t owner, std::array<uint64_t, 4> who, const char *mode = "friends") {
    FakeLobby l;
    l.owner = owner;
    for (uint64_t id : who) if (id) l.members.push_back(id);
    l.data = {{"spr_mode", mode}, {"spr_slots", slots(1, who)}};
    return l;
}

struct Seen { int states = 0, errors = 0, error = 0, gone = 0; std::array<uint32_t, 3> search{}; };

struct Run {
    PipeQueues q;
    SteamBridge b{q, CSteamID(ME)};
    Seen seen;

    explicit Run(bool host) {
        CHECK(host);
        FrameMsg m;
        m.type = SPRB_CREATE_LOBBY;
        m.body.assign(8, 0);
        sprb_w32(m.body.data(), SPRB_LOBBY_FRIENDS);
        sprb_w32(m.body.data() + 4, SPRB_SLOTS);
        CHECK(b.handle_command(m));
        LobbyCreated_t e{k_EResultOK, ROOM_A};
        CCallResult<SteamBridge, LobbyCreated_t>::last()->fire(&e);
        read();
    }

    void remove(uint64_t id) {
        FrameMsg m;
        m.type = SPRB_REMOVE_PEER;
        m.body.assign(8, 0);
        sprb_w64(m.body.data(), id);
        CHECK(b.handle_command(m));
        read();
    }

    Run() {
        FrameMsg m;
        m.type = SPRB_JOIN_LOBBY;
        m.body.assign(8, 0);
        CHECK(b.handle_command(m));
    }

    void read() {
        for (const auto &f : q.out_q) {
            const uint16_t type = sprb_r16(f.data() + 6);
            CHECK(sprb_body_ok(type, static_cast<uint32_t>(f.size() - SPRB_HEADER)));
            if (type == SPRB_LOBBY_STATE) ++seen.states;
            else if (type == SPRB_ERROR) ++seen.errors, seen.error = static_cast<int>(sprb_r32(f.data() + SPRB_HEADER));
            else if (type == SPRB_LOBBY_GONE) ++seen.gone;
            else if (type == SPRB_SEARCH)
                for (int i = 0; i < 3; ++i) seen.search[i] = sprb_r32(f.data() + SPRB_HEADER + 4 * i);
        }
        q.out_q.clear();
    }

    // Steam answers a join at once; admit: the owner gives the player a place, as reconcile_owner does.
    void go(int ms, bool admit = true) {
        for (int t = 0; t < ms; t += 20) {
            b.tick();
            auto *join = CCallResult<SteamBridge, LobbyEnter_t>::last();
            if (join && join->IsActive()) {
                const uint64_t id = fake.joins.back();
                FakeLobby &l = fake.lobbies[id];
                if (admit) {
                    SlotMap m;
                    CHECK(decode_slots(l.data["spr_slots"].c_str(), m));
                    *std::find(m.slots.begin(), m.slots.end(), uint64_t{0}) = ME;
                    ++m.epoch;
                    l.data["spr_slots"] = encode_slots(m);
                }
                LobbyEnter_t e{k_EChatRoomEnterResponseSuccess, id};
                join->fire(&e);
            }
            read();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    ~Run() { CCallResult<SteamBridge, LobbyEnter_t>::last() = nullptr; }
};

void world() {
    fake = FakeWorld{};
    fake.friends = {ANNA, BEN};
    fake.playing = {{ANNA, ROOM_A}, {BEN, ROOM_B}};
}

bool joined_only(uint64_t id) {
    return !fake.joins.empty() && std::all_of(fake.joins.begin(), fake.joins.end(), [&](uint64_t j) { return j == id; });
}

}  // namespace

int main() {
    {   // A friend plays another program with this AppID, another friend has a room open.
        world();
        fake.lobbies[ROOM_A].owner = ANNA;
        fake.lobbies[ROOM_A].data = {{"gamename", "something else"}};
        fake.lobbies[ROOM_B] = room(BEN, {BEN, 0, 0, 0});
        Run r;
        r.go(800);
        CHECK(joined_only(ROOM_B) && r.seen.states && !r.seen.errors);
        CHECK((r.seen.search == std::array<uint32_t, 3>{2, 2, 1}));
    }
    {   // A friend is a guest in the room of a stranger, whose host would not let this player in.
        world();
        fake.lobbies[ROOM_A] = room(STRANGER, {STRANGER, ANNA, 0, 0});
        fake.lobbies[ROOM_B] = room(BEN, {BEN, 0, 0, 0});
        Run r;
        r.go(800);
        CHECK(joined_only(ROOM_B) && r.seen.states && !r.seen.errors);
    }
    {   // Not for this player: full, by invitation, data the helper cannot read, and a room its friend is not in.
        for (int kind = 0; kind < 4; ++kind) {
            world();
            fake.playing = {{ANNA, ROOM_A}};
            fake.lobbies[ROOM_A] = kind == 0 ? room(ANNA, {ANNA, 11, 12, 13}) : room(ANNA, {ANNA, 0, 0, 0}, kind == 1 ? "invite" : "friends");
            if (kind == 2) fake.lobbies[ROOM_A].data["spr_slots"] = "2|zz|";
            if (kind == 3) fake.lobbies[ROOM_A] = room(BEN, {BEN, 0, 0, 0});
            Run r;
            r.go(700);
            CHECK(fake.joins.empty() && !r.seen.states && !r.seen.errors && r.seen.search[2] == (kind == 0));
        }
    }
    {   // Steam sends a lobby's data only after it was asked for.
        world();
        fake.late_data = true;
        fake.lobbies[ROOM_B] = room(BEN, {BEN, 0, 0, 0});
        Run r;
        r.go(1300);
        CHECK(fake.asked && joined_only(ROOM_B) && r.seen.states);
    }
    {   // The room lets the player in too late: left again, and the game hears nothing of it. Then an invitation is accepted.
        world();
        fake.playing = {{ANNA, ROOM_A}};
        fake.lobbies[ROOM_A] = room(ANNA, {ANNA, 0, 0, 0});
        fake.lobbies[ROOM_B] = room(BEN, {BEN, 0, 0, 0});
        Run r;
        r.go(4600, false);
        CHECK(fake.joins.size() == 1 && fake.leaves.size() == 1 && fake.leaves[0] == ROOM_A);
        CHECK(!r.seen.states && !r.seen.errors && !r.seen.gone);
        GameLobbyJoinRequested_t invitation{CSteamID(ROOM_B)};
        r.b.on_join_request(&invitation);
        r.go(200);
        CHECK(fake.joins.back() == ROOM_B && r.seen.states && !r.seen.errors);
    }
    {   // An invitation goes before the room the search tries right now.
        world();
        fake.playing = {{ANNA, ROOM_A}};
        fake.lobbies[ROOM_A] = room(ANNA, {ANNA, 0, 0, 0});
        fake.lobbies[ROOM_B] = room(BEN, {BEN, 0, 0, 0});
        Run r;
        r.go(200, false);
        CHECK(joined_only(ROOM_A) && !r.seen.states);
        GameLobbyJoinRequested_t invitation{CSteamID(ROOM_B)};
        r.b.on_join_request(&invitation);
        r.go(200);
        CHECK(fake.joins.back() == ROOM_B && fake.leaves.size() == 1 && r.seen.states && !r.seen.errors);
    }
    {   // The host removes a friend, who stays out while the room is open, whatever its helper does.
        world();
        fake.lobbies[ROOM_A].owner = ME;
        fake.lobbies[ROOM_A].members = {ME, ANNA, BEN};
        Run r(true);
        auto who = [] { SlotMap m; CHECK(decode_slots(fake.lobbies[ROOM_A].data["spr_slots"].c_str(), m)); return m.slots; };
        CHECK(r.seen.states == 1 && (who() == std::array<uint64_t, 4>{ME, ANNA, BEN, 0}));
        r.remove(ME), r.remove(STRANGER), r.remove(0);
        CHECK(r.seen.states == 1 && fake.lobbies[ROOM_A].data["spr_out"].empty());
        r.remove(ANNA);
        CHECK(r.seen.states == 2 && (who() == std::array<uint64_t, 4>{ME, 0, BEN, 0}));
        CHECK(fake.lobbies[ROOM_A].data["spr_out"] == "0000000000000002|");
        LobbyChatUpdate_t again{ROOM_A};
        r.b.on_lobby_chat(&again);
        CHECK((who() == std::array<uint64_t, 4>{ME, 0, BEN, 0}) && !r.seen.errors && !r.seen.gone);
        r.remove(BEN);
        CHECK(fake.lobbies[ROOM_A].data["spr_out"] == "0000000000000002|0000000000000003|");
        CHECK((who() == std::array<uint64_t, 4>{ME, 0, 0, 0}));
    }
    {   // Removed by the host: told so once, out of the room, and the next search goes past it.
        world();
        fake.playing = {{ANNA, ROOM_A}};
        fake.lobbies[ROOM_A] = room(ANNA, {ANNA, 0, 0, 0});
        Run r;
        r.go(200);
        CHECK(r.seen.states && !r.seen.errors);
        fake.lobbies[ROOM_A].data["spr_out"] = "0000000000000001|";
        fake.lobbies[ROOM_A].data["spr_slots"] = slots(9, {ANNA, 0, 0, 0});
        LobbyDataUpdate_t change{ROOM_A};
        r.b.on_lobby_data(&change);
        r.read();
        CHECK(r.seen.errors == 1 && r.seen.error == SPRB_ERR_REMOVED && !r.seen.gone && fake.leaves.back() == ROOM_A);
        fake.joins.clear();
        Run next;
        next.go(700);
        CHECK(fake.joins.empty() && !next.seen.states && next.seen.search[2] == 1);
    }
    std::puts("Steam search checks passed");
    return 0;
}
