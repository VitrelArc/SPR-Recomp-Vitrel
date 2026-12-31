// SPDX-License-Identifier: MIT
// Standalone optional Steamworks helper for SPR Recomp (net_transport = steam).
// Built separately by the developer against their own Steamworks SDK installation; never compiled into spr-recomp.
// Speaks the MIT-licensed binary protocol in runtime/platform/steam_bridge_proto.h over private stdin/stdout pipes.

#include <steam/steam_api.h>
#include <steam/isteamnetworkingmessages.h>
#include <steam/isteamnetworkingutils.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#include <fcntl.h>
#include <io.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "steam_bridge_proto.h"

namespace {

constexpr int kChannel = 48;
constexpr size_t kMaxInQueue = 128;
constexpr size_t kInReserved = 16;
constexpr size_t kMaxOutQueue = 192;
constexpr size_t kOutReserved = 16;

// Per-peer bridge ingress bucket (slightly above router's 240/s so one flooding peer cannot starve others on stdout).
constexpr uint64_t kPeerRate = 300;
constexpr uint64_t kPeerBurst = 96;

int g_in_fd = -1;
int g_out_fd = -1;

bool chdir_to_exe_dir() {
#ifdef _WIN32
    wchar_t path[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(sizeof path / sizeof *path));
    if (!n || n >= sizeof path / sizeof *path) return false;
    wchar_t *slash = wcsrchr(path, L'\\');
    if (wchar_t *f = wcsrchr(path, L'/'); f > slash) slash = f;
    if (!slash) return false;
    *slash = 0;
    return SetCurrentDirectoryW(path) != 0;
#else
    char path[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", path, sizeof path - 1);
    if (n <= 0) return false;
    path[n] = 0;
    char *slash = std::strrchr(path, '/');
    if (!slash) return false;
    *slash = 0;
    return chdir(path) == 0;
#endif
}

bool setup_private_pipes() {
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1) return false;
    g_in_fd = _dup(_fileno(stdin));
    g_out_fd = _dup(_fileno(stdout));
    if (g_in_fd < 0 || g_out_fd < 0) return false;
    SetHandleInformation(reinterpret_cast<HANDLE>(_get_osfhandle(g_in_fd)), HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(reinterpret_cast<HANDLE>(_get_osfhandle(g_out_fd)), HANDLE_FLAG_INHERIT, 0);
    int nul_in = _open("NUL", _O_RDONLY | _O_BINARY);
    int nul_out = _open("NUL", _O_WRONLY | _O_BINARY);
    if (nul_in < 0 || nul_out < 0) {
        if (nul_in >= 0) _close(nul_in);
        if (nul_out >= 0) _close(nul_out);
        return false;
    }
    bool ok = _dup2(nul_in, _fileno(stdin)) == 0 && _dup2(nul_out, _fileno(stdout)) == 0;
    _close(nul_in);
    _close(nul_out);
    return ok;
#else
    // The last three reach the game and its helper together (Steam's "Exit game", Ctrl+C). The game still has to tell the
    // other players that it leaves, so only the end of its pipe ends the helper.
    for (int sig : {SIGPIPE, SIGTERM, SIGINT, SIGHUP})
        if (signal(sig, SIG_IGN) == SIG_ERR) return false;
    g_in_fd = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
    g_out_fd = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
    if (g_in_fd < 0 || g_out_fd < 0) return false;
    int nul_in = open("/dev/null", O_RDONLY | O_CLOEXEC);
    int nul_out = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (nul_in < 0 || nul_out < 0) {
        if (nul_in >= 0) close(nul_in);
        if (nul_out >= 0) close(nul_out);
        return false;
    }
    bool ok = dup2(nul_in, STDIN_FILENO) >= 0 && dup2(nul_out, STDOUT_FILENO) >= 0;
    close(nul_in);
    close(nul_out);
    return ok;
#endif
}

int read_pipe(uint8_t *buf, size_t cap) {
#ifdef _WIN32
    return _read(g_in_fd, buf, static_cast<unsigned>(cap));
#else
    ssize_t n;
    do n = read(g_in_fd, buf, cap);
    while (n < 0 && errno == EINTR);
    return static_cast<int>(n);
#endif
}

bool write_pipe_all(const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
#ifdef _WIN32
        int n = _write(g_out_fd, buf + sent, static_cast<unsigned>(len - sent));
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
#else
        ssize_t n = write(g_out_fd, buf + sent, len - sent);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
#endif
    }
    return true;
}

struct FrameMsg {
    uint16_t type = 0;
    std::vector<uint8_t> body;
};

struct PipeQueues {
    std::mutex in_mu;
    std::deque<FrameMsg> in_q;
    bool in_eof = false;

    std::mutex out_mu;
    std::condition_variable out_cv;
    std::deque<std::vector<uint8_t>> out_q;
    bool out_stop = false;
    bool out_failed = false;

    bool push_out(const uint8_t *frame, uint32_t len, bool is_control) {
        if (!len) return false;
        std::lock_guard<std::mutex> lk(out_mu);
        if (out_failed || out_stop) return false;
        size_t limit = is_control ? kMaxOutQueue : (kMaxOutQueue - kOutReserved);
        if (out_q.size() >= limit) return is_control ? false : true;
        out_q.emplace_back(frame, frame + len);
        out_cv.notify_one();
        return true;
    }

    bool output_failed() {
        std::lock_guard<std::mutex> lk(out_mu);
        return out_failed;
    }

    int pop_in(FrameMsg &out) {
        std::lock_guard<std::mutex> lk(in_mu);
        if (!in_q.empty()) {
            out = std::move(in_q.front());
            in_q.pop_front();
            return 1;
        }
        return in_eof ? -1 : 0;
    }
};

struct PeerBucket {
    uint64_t id = 0;
    uint64_t last_ms = 0;
    uint64_t tokens = 0;   // thousandths of a packet

    bool admit(uint64_t now_ms) {
        uint64_t elapsed = now_ms >= last_ms ? now_ms - last_ms : 0;
        last_ms = now_ms;
        uint64_t cap = kPeerBurst * 1000u;
        if (tokens < cap) {
            uint64_t rem = cap - tokens;
            tokens = elapsed >= (rem + kPeerRate - 1) / kPeerRate ? cap : tokens + elapsed * kPeerRate;
        }
        if (tokens < 1000u) return false;
        tokens -= 1000u;
        return true;
    }
};

uint64_t steady_ms() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

struct SlotMap {
    uint32_t epoch = 0;
    std::array<uint64_t, SPRB_SLOTS> slots{};

    bool contains(uint64_t id) const {
        return id != 0 && std::find(slots.begin(), slots.end(), id) != slots.end();
    }

    bool valid(uint64_t self, uint64_t owner) const {
        if (!epoch || !contains(self) || !contains(owner)) return false;
        for (size_t i = 0; i < slots.size(); ++i) {
            if (!slots[i]) continue;
            for (size_t j = 0; j < i; ++j)
                if (slots[i] == slots[j]) return false;
        }
        return true;
    }
};

std::string encode_slots(const SlotMap &m) {
    char text[96];
    int n = std::snprintf(text, sizeof text, "2|%08x|%016llx|%016llx|%016llx|%016llx",
                          static_cast<unsigned>(m.epoch),
                          static_cast<unsigned long long>(m.slots[0]),
                          static_cast<unsigned long long>(m.slots[1]),
                          static_cast<unsigned long long>(m.slots[2]),
                          static_cast<unsigned long long>(m.slots[3]));
    if (n < 0 || static_cast<size_t>(n) >= sizeof text) return {};
    return std::string(text, static_cast<size_t>(n));
}

template <typename T>
bool parse_hex(std::string_view field, T &out) {
    T parsed{};
    auto res = std::from_chars(field.data(), field.data() + field.size(), parsed, 16);
    if (res.ec != std::errc{} || res.ptr != field.data() + field.size()) return false;
    out = parsed;
    return true;
}

bool decode_slots(std::string_view text, SlotMap &out) {
    constexpr size_t kExpected = 2 + 8 + SPRB_SLOTS * 17;
    if (text.size() != kExpected || text[0] != '2' || text[1] != '|') return false;
    SlotMap res;
    if (!parse_hex(text.substr(2, 8), res.epoch) || !res.epoch) return false;
    size_t pos = 10;
    for (uint64_t &id : res.slots) {
        if (text[pos++] != '|') return false;
        if (!parse_hex(text.substr(pos, 16), id)) return false;
        pos += 16;
    }
    out = res;
    return true;
}

bool verify_relay_only() {
    ISteamNetworkingUtils *utils = SteamNetworkingUtils();
    if (!utils) return false;
    ESteamNetworkingConfigDataType type{};
    int32_t value = -1;
    size_t size = sizeof value;
    auto res = utils->GetConfigValue(k_ESteamNetworkingConfig_P2P_Transport_ICE_Enable,
                                     k_ESteamNetworkingConfig_Global, 0, &type, &value, &size);
    return res == k_ESteamNetworkingGetConfigValue_OK && type == k_ESteamNetworkingConfig_Int32 &&
           size == sizeof value && value == 0;
}

bool configure_relay_only() {
    ISteamNetworkingUtils *utils = SteamNetworkingUtils();
    if (!utils) return false;
    if (!utils->SetGlobalConfigValueInt32(k_ESteamNetworkingConfig_P2P_Transport_ICE_Enable, 0))
        return false;
    if (!verify_relay_only()) return false;
    utils->InitRelayNetworkAccess();
    return true;
}

constexpr size_t kMaxRemoved = 32;               // the oldest is forgotten then
constexpr std::chrono::seconds kProbeTime{4};    // a room found by the search has to let this player in within this time
constexpr std::chrono::seconds kRetryLobby{5};   // a room that did not is tried again after this one

class SteamBridge {
public:
    explicit SteamBridge(PipeQueues &q, CSteamID self) : q_(q), self_(self) {}

    void stop() { stopping_ = true; }
    bool stopping() const { return stopping_; }

    void shutdown_steam() { leave(); }

    void emit_ack() {
        uint8_t out[SPRB_FRAME_MAX];
        if (!q_.push_out(out, sprb_put_u64(out, SPRB_HELLO_ACK, self_.ConvertToUint64()), true)) stopping_ = true;
    }

    void emit_error(uint32_t code) {
        uint8_t out[SPRB_FRAME_MAX];
        if (!q_.push_out(out, sprb_put_error(out, code), true)) stopping_ = true;
    }

    void emit_simple(uint16_t type) {
        uint8_t out[SPRB_FRAME_MAX];
        if (!q_.push_out(out, sprb_put(out, type, nullptr, 0), true)) stopping_ = true;
    }

    void emit_state() {
        uint8_t out[SPRB_FRAME_MAX];
        SprbLobby s{};
        s.epoch = map_.epoch;
        s.mode = mode_;
        s.owner_id = owner_.ConvertToUint64();
        s.slot_count = SPRB_SLOTS;
        for (int i = 0; i < SPRB_SLOTS; ++i) s.slots[i] = map_.slots[i];
        if (!q_.push_out(out, sprb_put_lobby(out, &s), true)) stopping_ = true;
        last_heartbeat_ = std::chrono::steady_clock::now();
    }

    bool handle_command(const FrameMsg &m) {
        switch (m.type) {
        case SPRB_HELLO:
            emit_ack();
            return true;
        case SPRB_CREATE_LOBBY: {
            if (active_ || m.body.size() != 8) return false;
            uint32_t mode = sprb_r32(m.body.data());
            uint32_t cap = sprb_r32(m.body.data() + 4);
            if (cap != SPRB_SLOTS) return false;
            ELobbyType ltype;
            if (mode == SPRB_LOBBY_FRIENDS) ltype = k_ELobbyTypeFriendsOnly;
            else if (mode == SPRB_LOBBY_INVITE) ltype = k_ELobbyTypePrivate;
            else return false;
            mode_ = mode;
            active_ = true;
            SteamAPICall_t call = SteamMatchmaking()->CreateLobby(ltype, SPRB_SLOTS);
            if (call == k_uAPICallInvalid) { active_ = false; emit_error(SPRB_ERR_CREATE); return false; }
            created_.Set(call, this, &SteamBridge::on_created);
            return true;
        }
        case SPRB_JOIN_LOBBY: {
            if (active_ || m.body.size() != 8) return false;
            uint64_t lid = sprb_r64(m.body.data());
            active_ = true;
            waiting_invite_ = (lid == 0);
            if (lid) start_join(CSteamID(static_cast<uint64>(lid)));
            return true;
        }
        case SPRB_OPEN_INVITE_UI:
            if (ready_ && lobby_.IsValid() && self_ == owner_ && SteamUtils() && SteamUtils()->IsOverlayEnabled())
                SteamFriends()->ActivateGameOverlayInviteDialog(lobby_);
            else
                emit_error(SPRB_ERR_INVITE_UI);
            return true;
        case SPRB_LEAVE_LOBBY:
            leave();
            return true;
        case SPRB_SET_ALLOWED_PEERS: {
            SprbFrame f{m.type, static_cast<uint32_t>(m.body.size()), m.body.data()};
            uint32_t ep = 0, cnt = 0;
            uint64_t peers[SPRB_SLOTS - 1]{};
            if (!sprb_get_allowed(&f, &ep, peers, &cnt)) return false;
            set_allowed(peers, cnt);
            return true;
        }
        case SPRB_REMOVE_PEER:
            if (m.body.size() != 8) return false;
            remove_player(sprb_r64(m.body.data()));
            return true;
        case SPRB_SEND_UNRELIABLE: {
            if (m.body.size() <= 8) return false;
            uint64_t to = sprb_r64(m.body.data());
            send_unreliable(to, m.body.data() + 8, static_cast<uint32_t>(m.body.size() - 8));
            return true;
        }
        case SPRB_SHUTDOWN:
            stopping_ = true;
            return false;
        default:
            return false;
        }
    }

    void tick() {
        auto now = std::chrono::steady_clock::now();
        if (waiting_invite_ && !ready_ && !lobby_.IsValid() && !entered_.IsActive() &&
            now - last_friend_scan_ >= std::chrono::milliseconds(500)) {
            last_friend_scan_ = now;
            scan_friend_lobbies();
        }
        if (probed_join_ && !ready_ && now - join_since_ >= kProbeTime) give_up_probe();
        if (ready_) {
            receive_messages();
            if (now - last_heartbeat_ >= std::chrono::seconds(2)) {
                if (!verify_relay_only()) {
                    emit_error(SPRB_ERR_NO_RELAY);
                    leave();
                    stop();
                    return;
                }
                if (self_ == owner_) reconcile_owner();
                else sync_member();
                if (ready_) emit_state();
            }
        }
    }

private:
    static SteamNetworkingIdentity to_identity(uint64_t id) {
        SteamNetworkingIdentity ident{};
        ident.SetSteamID64(id);
        return ident;
    }

    // Whether a friend's lobby is a room of this program that lets this player in. Many programs share AppID 480, so its data
    // decides, which Steam sends without joining. The owner has the first place and must be a direct friend: another member
    // of the room being one is not enough for the owner to let this player in.
    bool is_our_room(CSteamID lobby, uint64_t friend_id, bool &open) const {
        auto *mm = SteamMatchmaking();
        const char *mode = mm->GetLobbyData(lobby, "spr_mode");
        const char *raw = mm->GetLobbyData(lobby, "spr_slots");
        SlotMap m;
        open = false;
        if (!mode || std::strcmp(mode, "friends") != 0 || !raw || !decode_slots(raw, m) || !m.contains(friend_id))
            return false;
        const CSteamID owner(static_cast<uint64>(m.slots[0]));
        const bool place = m.contains(self_.ConvertToUint64()) ||
                           std::find(m.slots.begin(), m.slots.end(), uint64_t{0}) != m.slots.end();
        open = place && owner.IsValid() && owner != self_ && is_owner_friend(owner) && !was_removed(lobby);
        return true;
    }

    // Steam cannot throw anyone out of a lobby. So the host keeps a list of the players it removed: they get no place in
    // the room, without which nobody exchanges a byte with them, and the list is in the lobby's data ("spr_out") for their
    // helper to leave and to look elsewhere. It ends with the room.
    void remove_player(uint64_t id) {
        if (!ready_ || self_ != owner_ || id == self_.ConvertToUint64() || !map_.contains(id)) return;
        if (std::find(removed_.begin(), removed_.end(), id) == removed_.end()) {
            if (removed_.size() >= kMaxRemoved) removed_.erase(removed_.begin());
            removed_.push_back(id);
        }
        std::string text;
        for (uint64_t r : removed_) {
            char hex[20];
            std::snprintf(hex, sizeof hex, "%016llx|", static_cast<unsigned long long>(r));
            text += hex;
        }
        SteamMatchmaking()->SetLobbyData(lobby_, "spr_out", text.c_str());
        close_peer(id);
        reconcile_owner();
    }

    bool was_removed(CSteamID lobby) const {
        const char *text = SteamMatchmaking()->GetLobbyData(lobby, "spr_out");
        char hex[20];
        std::snprintf(hex, sizeof hex, "%016llx|", static_cast<unsigned long long>(self_.ConvertToUint64()));
        return text && std::strstr(text, hex);
    }

    void scan_friend_lobbies() {
        auto *fr = SteamFriends();
        auto *ut = SteamUtils();
        auto *mm = SteamMatchmaking();
        if (!fr || !ut || !mm) return;
        const AppId_t app = ut->GetAppID();
        const auto now = std::chrono::steady_clock::now();
        std::array<uint32_t, 3> saw{};   // SPRB_SEARCH
        CSteamID pick;
        int n = fr->GetFriendCount(k_EFriendFlagImmediate);
        for (int i = 0; i < n; ++i) {
            CSteamID f = fr->GetFriendByIndex(i, k_EFriendFlagImmediate);
            if (!f.IsValid() || !f.BIndividualAccount()) continue;
            FriendGameInfo_t info{};
            if (!fr->GetFriendGamePlayed(f, &info) || info.m_gameID.AppID() != app) continue;
            ++saw[0];
            const CSteamID lobby = info.m_steamIDLobby;
            if (!lobby.IsValid() || !lobby.IsLobby()) continue;
            ++saw[1];
            bool open = false;
            if (!is_our_room(lobby, f.ConvertToUint64(), open)) {
                mm->RequestLobbyData(lobby);   // the answer is there at one of the next looks
                continue;
            }
            ++saw[2];
            if (!open) { mm->RequestLobbyData(lobby); continue; }
            auto failed = failed_lobbies_.find(lobby.ConvertToUint64());
            if (failed != failed_lobbies_.end() && now - failed->second < kRetryLobby) continue;
            if (!pick.IsValid()) pick = lobby;
        }
        if (saw != said_) {
            uint8_t out[SPRB_FRAME_MAX];
            if (!q_.push_out(out, sprb_put_search(out, saw[0], saw[1], saw[2]), true)) stopping_ = true;
            said_ = saw;
        }
        if (pick.IsValid()) {
            probed_join_ = true;
            start_join(pick);
        }
    }

    // The room found by the search does not let this player in: back to searching. The game hears nothing of it.
    void give_up_probe() {
        entered_.Cancel();
        if (target_.IsValid()) {
            if (failed_lobbies_.size() < 64) failed_lobbies_[target_.ConvertToUint64()] = std::chrono::steady_clock::now();
            SteamMatchmaking()->LeaveLobby(target_);
        }
        target_ = lobby_ = owner_ = CSteamID{};
        map_ = SlotMap{};
        mode_ = 0;
        probed_join_ = false;
        waiting_invite_ = true;
    }

    void start_join(CSteamID id) {
        if (!id.IsValid() || !id.IsLobby()) { emit_error(SPRB_ERR_JOIN); return; }
        waiting_invite_ = false;
        target_ = id;
        join_since_ = std::chrono::steady_clock::now();
        SteamAPICall_t call = SteamMatchmaking()->JoinLobby(id);
        if (call == k_uAPICallInvalid) {
            if (probed_join_) return give_up_probe();
            emit_error(SPRB_ERR_JOIN);
            return;
        }
        entered_.Set(call, this, &SteamBridge::on_entered);
    }

    bool is_owner_friend(CSteamID peer) const {
        return peer == self_ || SteamFriends()->GetFriendRelationship(peer) == k_EFriendRelationshipFriend;
    }

    bool in_lobby(uint64_t id) const {
        if (!lobby_.IsValid() || !id) return false;
        auto *mm = SteamMatchmaking();
        int n = mm->GetNumLobbyMembers(lobby_);
        for (int i = 0; i < n; ++i)
            if (mm->GetLobbyMemberByIndex(lobby_, i).ConvertToUint64() == id) return true;
        return false;
    }

    bool is_permitted(uint64_t id) const {
        return ready_ && id && id != self_.ConvertToUint64() && map_.contains(id) && in_lobby(id) &&
               std::find(allowed_.begin(), allowed_.end(), id) != allowed_.end();
    }

    void close_peer(uint64_t id) {
        if (!id) return;
        SteamNetworkingIdentity ident = to_identity(id);
        SteamNetworkingMessages()->CloseSessionWithUser(ident);
    }

    PeerBucket *bucket_for(uint64_t id, uint64_t now_ms) {
        for (auto &b : buckets_) {
            if (b.id == id) return &b;
        }
        for (auto &b : buckets_) {
            if (!b.id || !map_.contains(b.id)) {
                b = PeerBucket{id, now_ms, kPeerBurst * 1000u};
                return &b;
            }
        }
        return nullptr;
    }

    void set_allowed(const uint64_t *ids, uint32_t count) {
        std::array<uint64_t, SPRB_SLOTS> next{};
        size_t n = 0;
        for (uint32_t i = 0; i < count && n < SPRB_SLOTS; ++i) {
            if (ids[i] && map_.contains(ids[i]) && in_lobby(ids[i]) && ids[i] != self_.ConvertToUint64())
                next[n++] = ids[i];
        }
        for (uint64_t old_id : allowed_) {
            if (old_id && std::find(next.begin(), next.end(), old_id) == next.end()) close_peer(old_id);
        }
        allowed_ = next;
    }

    void send_unreliable(uint64_t to, const uint8_t *data, uint32_t len) {
        if (!is_permitted(to) || len < 12 || len > SPRB_DATA_MAX) return;
        SteamNetworkingIdentity ident = to_identity(to);
        SteamNetworkingMessages()->SendMessageToUser(ident, data, len,
                                                     k_nSteamNetworkingSend_UnreliableNoDelay, kChannel);
    }

    void receive_messages() {
        uint8_t out[SPRB_FRAME_MAX];
        uint64_t now = steady_ms();
        int total = 0;
        while (total < 256) {
            SteamNetworkingMessage_t *msgs[32]{};
            int count = SteamNetworkingMessages()->ReceiveMessagesOnChannel(kChannel, msgs, 32);
            if (count <= 0 || count > 32) break;
            for (int i = 0; i < count; ++i) {
                SteamNetworkingMessage_t *msg = msgs[i];
                if (!msg) continue;
                uint64_t id = msg->m_identityPeer.GetSteamID64();
                PeerBucket *b = is_permitted(id) ? bucket_for(id, now) : nullptr;
                if (b && b->admit(now) && msg->m_pData && msg->m_cbSize >= 12 && msg->m_cbSize <= SPRB_DATA_MAX) {
                    uint32_t n = sprb_put_data(out, SPRB_RECV_MSG, id, msg->m_pData, static_cast<uint32_t>(msg->m_cbSize));
                    q_.push_out(out, n, false);
                }
                msg->Release();
            }
            total += count;
            if (count < 32) break;
        }
    }

    void leave() {
        created_.Cancel();
        entered_.Cancel();
        ready_ = false;
        waiting_invite_ = false;
        probed_join_ = false;
        failed_lobbies_.clear();
        said_ = {};
        target_ = CSteamID{};
        for (uint64_t id : allowed_) close_peer(id);
        allowed_.fill(0);
        buckets_.fill(PeerBucket{});
        removed_.clear();
        if (lobby_.IsValid()) SteamMatchmaking()->LeaveLobby(lobby_);
        lobby_ = CSteamID{};
        owner_ = CSteamID{};
        map_ = SlotMap{};
        active_ = false;
    }

    void reconcile_owner() {
        auto *mm = SteamMatchmaking();
        if (mm->GetLobbyOwner(lobby_) != self_) { emit_simple(SPRB_LOBBY_GONE); leave(); return; }
        int total = mm->GetNumLobbyMembers(lobby_);
        if (total < 1 || total > SPRB_SLOTS) return;

        std::vector<uint64_t> present;
        for (int i = 0; i < total; ++i) {
            CSteamID m = mm->GetLobbyMemberByIndex(lobby_, i);
            if (!m.IsValid() || !m.BIndividualAccount()) continue;
            // Admit only direct Steam friends of the lobby owner (even if another member invited someone).
            if (!is_owner_friend(m)) continue;
            if (std::find(removed_.begin(), removed_.end(), m.ConvertToUint64()) != removed_.end()) continue;
            present.push_back(m.ConvertToUint64());
        }

        SlotMap next = map_;
        for (uint64_t &slot : next.slots) {
            if (slot && std::find(present.begin(), present.end(), slot) == present.end()) {
                close_peer(slot);
                slot = 0;
            }
        }
        if (!next.epoch) next.slots[0] = self_.ConvertToUint64();   // the owner has the first place (is_our_room)
        for (uint64_t id : present) {
            if (next.contains(id)) continue;
            auto it = std::find(next.slots.begin(), next.slots.end(), uint64_t{0});
            if (it != next.slots.end()) *it = id;
        }
        if (next.slots != map_.slots || !next.epoch) {
            if (map_.epoch == std::numeric_limits<uint32_t>::max()) { emit_simple(SPRB_LOBBY_GONE); leave(); return; }
            next.epoch = map_.epoch ? map_.epoch + 1 : 1;
            std::string encoded = encode_slots(next);
            const char *mode_text = mode_ == SPRB_LOBBY_FRIENDS ? "friends" : "invite";
            if (encoded.empty() || !mm->SetLobbyData(lobby_, "spr_slots", encoded.c_str()) ||
                !mm->SetLobbyData(lobby_, "spr_mode", mode_text)) {
                emit_simple(SPRB_LOBBY_GONE);
                leave();
                return;
            }
            map_ = next;
            ready_ = true;
            emit_state();
        }
    }

    void sync_member() {
        auto *mm = SteamMatchmaking();
        CSteamID cur_owner = mm->GetLobbyOwner(lobby_);
        if (probed_join_ && !ready_ && (!cur_owner.IsValid() || cur_owner == self_ || !is_owner_friend(cur_owner)))
            return give_up_probe();
        if (!cur_owner.IsValid() || (owner_.IsValid() && cur_owner != owner_)) {
            emit_simple(SPRB_LOBBY_GONE);
            leave();
            return;
        }
        if (!owner_.IsValid() && !is_owner_friend(cur_owner)) {
            emit_error(SPRB_ERR_NOT_ALLOWED);
            leave();
            return;
        }
        if (was_removed(lobby_)) {
            if (probed_join_ && !ready_) return give_up_probe();
            emit_error(SPRB_ERR_REMOVED);
            leave();
            return;
        }
        auto reject = [&] {
            if (ready_) {
                emit_simple(SPRB_LOBBY_GONE);
                leave();
            }
        };
        const char *raw = mm->GetLobbyData(lobby_, "spr_slots");
        const char *mstr = mm->GetLobbyData(lobby_, "spr_mode");
        if (!raw || !*raw || !mstr || !*mstr) return reject();
        uint32_t mode = !std::strcmp(mstr, "friends") ? SPRB_LOBBY_FRIENDS :
                        !std::strcmp(mstr, "invite") ? SPRB_LOBBY_INVITE : 0;
        if (!mode || (probed_join_ && mode != SPRB_LOBBY_FRIENDS)) return reject();
        SlotMap next;
        if (!decode_slots(raw, next) || !next.valid(self_.ConvertToUint64(), cur_owner.ConvertToUint64()))
            return reject();
        if (next.epoch < map_.epoch) return reject();
        if (next.epoch == map_.epoch && next.slots != map_.slots) return reject();
        owner_ = cur_owner;
        mode_ = mode;
        map_ = next;
        ready_ = true;
        emit_state();
    }

    void on_created(LobbyCreated_t *ev, bool io_fail) {
        if (io_fail || !ev || ev->m_eResult != k_EResultOK) {
            active_ = false;
            emit_error(SPRB_ERR_CREATE);
            return;
        }
        lobby_ = CSteamID(ev->m_ulSteamIDLobby);
        owner_ = self_;
        reconcile_owner();
    }

    void on_entered(LobbyEnter_t *ev, bool io_fail) {
        if (io_fail || !ev || ev->m_EChatRoomEnterResponse != k_EChatRoomEnterResponseSuccess) {
            if (probed_join_) return give_up_probe();
            active_ = false;
            emit_error(SPRB_ERR_JOIN);
            return;
        }
        lobby_ = CSteamID(ev->m_ulSteamIDLobby);
        sync_member();
    }

    STEAM_CALLBACK(SteamBridge, on_lobby_data, LobbyDataUpdate_t) {
        if (!active_ || CSteamID(pParam->m_ulSteamIDLobby) != lobby_) return;
        if (self_ == owner_) reconcile_owner();
        else sync_member();
    }

    STEAM_CALLBACK(SteamBridge, on_lobby_chat, LobbyChatUpdate_t) {
        if (!active_ || CSteamID(pParam->m_ulSteamIDLobby) != lobby_) return;
        if (self_ == owner_) {
            reconcile_owner();
        } else {
            for (uint64_t &id : allowed_) {
                if (id && !in_lobby(id)) { close_peer(id); id = 0; }
            }
            sync_member();
        }
    }

    STEAM_CALLBACK(SteamBridge, on_session_request, SteamNetworkingMessagesSessionRequest_t) {
        uint64_t id = pParam->m_identityRemote.GetSteamID64();
        if (!is_permitted(id)) {
            SteamNetworkingMessages()->CloseSessionWithUser(pParam->m_identityRemote);
            return;
        }
        SteamNetworkingMessages()->AcceptSessionWithUser(pParam->m_identityRemote);
    }

    STEAM_CALLBACK(SteamBridge, on_session_failed, SteamNetworkingMessagesSessionFailed_t) {
        uint64_t id = pParam->m_info.m_identityRemote.GetSteamID64();
        if (is_permitted(id)) {
            close_peer(id);
            uint8_t out[SPRB_FRAME_MAX];
            if (!q_.push_out(out, sprb_put_u64(out, SPRB_PEER_LOST, id), true)) stopping_ = true;
        }
    }

    STEAM_CALLBACK(SteamBridge, on_join_request, GameLobbyJoinRequested_t) {
        // The player's own choice goes before the search, also while that tries a room.
        if (!active_ || ready_ || (!waiting_invite_ && !probed_join_)) return;
        if (probed_join_) give_up_probe();
        start_join(pParam->m_steamIDLobby);
    }

    PipeQueues &q_;
    bool active_ = false;
    bool ready_ = false;
    bool waiting_invite_ = false;
    bool probed_join_ = false;
    bool stopping_ = false;
    CSteamID self_{};
    CSteamID lobby_{};
    CSteamID owner_{};
    uint32_t mode_ = 0;
    SlotMap map_{};
    std::array<uint64_t, SPRB_SLOTS> allowed_{};
    std::array<PeerBucket, SPRB_SLOTS> buckets_{};
    std::vector<uint64_t> removed_;        // by the host, while the room is open
    CSteamID target_{};                    // the lobby being joined
    std::map<uint64_t, std::chrono::steady_clock::time_point> failed_lobbies_;   // the search leaves these alone for a while
    std::array<uint32_t, 3> said_{};       // the last SPRB_SEARCH
    std::chrono::steady_clock::time_point join_since_{};
    std::chrono::steady_clock::time_point last_heartbeat_{};
    std::chrono::steady_clock::time_point last_friend_scan_{};
    CCallResult<SteamBridge, LobbyCreated_t> created_;
    CCallResult<SteamBridge, LobbyEnter_t> entered_;
};

}   // namespace

int main(int argc, char **argv) {
    if (argc != 2 || std::strcmp(argv[1], SPRB_ARGUMENT) != 0) return 2;
    if (!setup_private_pipes()) return 2;
    const bool chdir_ok = chdir_to_exe_dir();
    // Clear inherited Steam shortcut AppIDs so launching spr-recomp from Steam Gaming Mode Library still binds
    // cleanly to steam_appid.txt (480) instead of a non-Steam shortcut ID.
#ifdef _WIN32
    _putenv_s("SteamAppId", "");
    _putenv_s("SteamGameId", "");
    _putenv_s("SteamOverlayGameId", "");
    timeBeginPeriod(1);
#else
    unsetenv("SteamAppId");
    unsetenv("SteamGameId");
    unsetenv("SteamOverlayGameId");
#endif

    PipeQueues queues;

    std::thread reader([&] {
        uint8_t buf[2 * SPRB_FRAME_MAX];
        size_t have = 0;
        for (;;) {
            int n = read_pipe(buf + have, sizeof buf - have);
            if (n <= 0) break;
            have += static_cast<size_t>(n);
            size_t at = 0;
            SprbFrame f{};
            int r = 0;
            while ((r = sprb_next(buf + at, have - at, 0, &f)) > 0) {
                const bool is_data = f.type == SPRB_SEND_UNRELIABLE;
                std::lock_guard<std::mutex> lk(queues.in_mu);
                size_t limit = is_data ? (kMaxInQueue - kInReserved) : kMaxInQueue;
                if (queues.in_q.size() < limit) {
                    queues.in_q.push_back(FrameMsg{f.type, std::vector<uint8_t>(f.body, f.body + f.len)});
                } else if (!is_data) {
                    r = SPRB_EFRAME;
                    break;
                }
                at += static_cast<size_t>(r);
            }
            if (r < 0) break;
            std::memmove(buf, buf + at, have - at);
            have -= at;
        }
        std::lock_guard<std::mutex> lk(queues.in_mu);
        queues.in_eof = true;
    });

    std::thread writer([&] {
        std::unique_lock<std::mutex> lk(queues.out_mu);
        for (;;) {
            queues.out_cv.wait(lk, [&] { return !queues.out_q.empty() || queues.out_stop; });
            if (queues.out_q.empty()) break;
            std::vector<uint8_t> frame = std::move(queues.out_q.front());
            queues.out_q.pop_front();
            lk.unlock();
            bool ok = write_pipe_all(frame.data(), frame.size());
            lk.lock();
            if (!ok) { queues.out_failed = true; break; }
        }
    });

    auto send_err = [&](uint32_t code) {
        uint8_t out[SPRB_FRAME_MAX];
        queues.push_out(out, sprb_put_error(out, code), true);
    };

    bool steam_ok = false;
    CSteamID self{};
    if (!chdir_ok || !SteamAPI_Init()) {
        send_err(SPRB_ERR_NO_STEAM);
    } else {
        steam_ok = true;
        if (!SteamUser() || !SteamUser()->BLoggedOn() || !SteamMatchmaking() || !SteamFriends() ||
            !SteamNetworkingMessages()) {
            send_err(SPRB_ERR_NO_STEAM);
        } else if (!configure_relay_only()) {
            send_err(SPRB_ERR_NO_RELAY);
        } else {
            self = SteamUser()->GetSteamID();
            if (!self.IsValid() || !self.BIndividualAccount()) send_err(SPRB_ERR_NO_STEAM);
        }
    }

    if (steam_ok && self.IsValid() && self.BIndividualAccount()) {
        SteamBridge bridge(queues, self);
        while (!bridge.stopping() && !queues.output_failed()) {
            SteamAPI_RunCallbacks();
            if (!SteamUser()->BLoggedOn()) {
                bridge.emit_simple(SPRB_OFFLINE);
                break;
            }
            for (int i = 0; i < 32; ++i) {
                FrameMsg m;
                int r = queues.pop_in(m);
                if (r < 0) { bridge.stop(); break; }
                if (r == 0) break;
                if (!bridge.handle_command(m)) {
                    if (!bridge.stopping()) { bridge.emit_error(SPRB_ERR_PROTOCOL); bridge.stop(); }
                    break;
                }
            }
            if (bridge.stopping() || queues.output_failed()) break;
            bridge.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        bridge.shutdown_steam();
    }

    if (steam_ok) SteamAPI_Shutdown();
    {
        std::lock_guard<std::mutex> lk(queues.out_mu);
        queues.out_stop = true;
        queues.out_cv.notify_all();
    }
    writer.join();
#ifdef _WIN32
    timeEndPeriod(1);
#endif
    reader.detach();
    // Exit directly so process teardown closes both pipes cleanly without deadlocking on _read(g_in_fd) on Windows.
    std::_Exit(0);
}
