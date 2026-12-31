// SPDX-License-Identifier: MIT
// Standalone optional Epic Online Services (EOS) P2P bridge for SPR Recomp's "eos" transport.
// Built out-of-tree against a developer-supplied EOS C SDK; never linked into or distributed inside spr-recomp.
//
// Security properties:
//   - Binary IPC over private duplicated non-inheritable stdin/stdout pipes; standard descriptors redirected to null
//     before EOS_Initialize() so SDK logs can never corrupt framing.
//   - Relay-only P2P enforced via EOS_RC_ForceRelays with mandatory readback verification (EOS_P2P_GetRelayControl) at
//     login, before accepting peer connections, and on every 2-second heartbeat.
//   - 4-player lobby with 60-bit CSPRNG room code stretched via PBKDF2-HMAC-SHA256 (600,000 iterations) into separate
//     search and proof keys: public spr_code digest, host authenticity proof spr_owner (verified by joiners before
//     joining), and member code-possession proof spr_proof (verified by host before slot admission; unproven members
//     are kicked after 6 seconds).
//   - Authoritative owner-published spr_slots epoch map, deterministic non-zero uint64_t peer handles (PUIDs never
//     cross the pipe), per-peer packet fragmentation/reassembly (<= 1,024 B payloads for 4,108 B router messages),
//     per-peer fragment and message token-bucket rate limiters, and bounded shutdown with real EOS completion callbacks.
//   - Zero PII/credentials/room codes logged or printed.

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#include <fcntl.h>
#include <io.h>
#include <mmsystem.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifndef SPR_EOS_UNIT_TEST
#include <eos_connect.h>
#include <eos_init.h>
#include <eos_lobby.h>
#include <eos_p2p.h>
#include <eos_sdk.h>
#endif

#include "steam_bridge_proto.h"

namespace {

constexpr size_t kMaxInQueue = 128;
constexpr size_t kInReserved = 16;
constexpr size_t kMaxOutQueue = 192;
constexpr size_t kOutReserved = 16;
constexpr size_t kMaxConfigBytes = 16384;

constexpr char kBucketId[] = "spr-v1";
constexpr char kSocketName[] = "SPRLANV1";   // EOS_P2P_SocketId::SocketName requires ASCII alphanumeric only
constexpr uint8_t kChannel = 48;
constexpr char kCodeAttr[] = "spr_code";
constexpr char kOwnerAttr[] = "spr_owner";
constexpr char kSlotsAttr[] = "spr_slots";
constexpr char kProofAttr[] = "spr_proof";
constexpr char kCodeAlphabet[] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";
constexpr uint32_t kPbkdf2Iterations = 600000;
constexpr std::chrono::seconds kProofTime{6};   // how long a member without the room code may hold a place

// Private EOS P2P fragment envelope (16 bytes) so 4,108-byte live router messages fit EOS_P2P_MAX_PACKET_SIZE (~1170 B).
constexpr uint32_t kFragMagic = 0x45465247u;   // "GRFE" LE
constexpr size_t kFragHeader = 16;
constexpr size_t kFragPayloadMax = 1024;
constexpr uint8_t kFragMaxCount = 5;           // 5 * 1024 = 5120 >= SPRB_DATA_MAX (4108)
constexpr size_t kReasmSlotsPerPeer = 8;
constexpr int64_t kReasmExpiryMs = 250;

#ifndef SPR_EOS_UNIT_TEST
static_assert(kFragHeader + kFragPayloadMax <= EOS_P2P_MAX_PACKET_SIZE,
              "EOS P2P fragment exceeds EOS_P2P_MAX_PACKET_SIZE");
#endif
static_assert(static_cast<size_t>(kFragMaxCount) * kFragPayloadMax >= SPRB_DATA_MAX,
              "Fragment budget cannot carry SPRB_DATA_MAX");

int g_in_fd = -1;
int g_out_fd = -1;

// ---- Self-contained SHA-256, HMAC-SHA-256 & PBKDF2-HMAC-SHA256 (MIT, zero extra deps)
// Kept inline so this MIT helper stays separate from GPL spr-recomp's runtime/sha256.h (Monocypher has BLAKE2b, not SHA-256).

struct Sha256 {
    uint32_t s[8];
    uint64_t bits;
    uint8_t buf[64];
    size_t len;

    static constexpr uint32_t kK[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };

    static uint32_t ror(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }

    void init() {
        s[0] = 0x6a09e667u; s[1] = 0xbb67ae85u; s[2] = 0x3c6ef372u; s[3] = 0xa54ff53au;
        s[4] = 0x510e527fu; s[5] = 0x9b05688cu; s[6] = 0x1f83d9abu; s[7] = 0x5be0cd19u;
        bits = 0;
        len = 0;
    }

    void block(const uint8_t b[64]) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = (uint32_t(b[i * 4]) << 24) | (uint32_t(b[i * 4 + 1]) << 16) |
                   (uint32_t(b[i * 4 + 2]) << 8) | uint32_t(b[i * 4 + 3]);
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = s[0], b0 = s[1], c = s[2], d = s[3], e = s[4], f = s[5], g = s[6], h = s[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = h + S1 + ch + kK[i] + w[i];
            uint32_t S0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22);
            uint32_t maj = (a & b0) ^ (a & c) ^ (b0 & c);
            uint32_t t2 = S0 + maj;
            h = g; g = f; f = e; e = d + t1;
            d = c; c = b0; b0 = a; a = t1 + t2;
        }
        s[0] += a; s[1] += b0; s[2] += c; s[3] += d;
        s[4] += e; s[5] += f; s[6] += g; s[7] += h;
    }

    void update(const void *data, size_t n) {
        const auto *p = static_cast<const uint8_t *>(data);
        bits += uint64_t(n) * 8u;
        while (n) {
            size_t take = std::min(n, size_t(64) - len);
            std::memcpy(buf + len, p, take);
            len += take;
            p += take;
            n -= take;
            if (len == 64) { block(buf); len = 0; }
        }
    }

    void finish(uint8_t out[32]) {
        buf[len++] = 0x80u;
        if (len > 56) {
            std::memset(buf + len, 0, 64 - len);
            block(buf);
            len = 0;
        }
        std::memset(buf + len, 0, 56 - len);
        for (int i = 0; i < 8; ++i) buf[56 + i] = uint8_t(bits >> (56 - i * 8));
        block(buf);
        for (int i = 0; i < 8; ++i) {
            out[i * 4 + 0] = uint8_t(s[i] >> 24);
            out[i * 4 + 1] = uint8_t(s[i] >> 16);
            out[i * 4 + 2] = uint8_t(s[i] >> 8);
            out[i * 4 + 3] = uint8_t(s[i]);
        }
    }
};

std::array<uint8_t, 32> sha256_bytes(const void *data, size_t n) {
    Sha256 ctx{};
    ctx.init();
    ctx.update(data, n);
    std::array<uint8_t, 32> out{};
    ctx.finish(out.data());
    return out;
}

std::array<uint8_t, 32> hmac_sha256_raw(const void *key, size_t klen, const void *msg, size_t mlen) {
    uint8_t kbuf[64]{};
    if (klen > 64) {
        auto h = sha256_bytes(key, klen);
        std::memcpy(kbuf, h.data(), 32);
    } else if (klen) {
        std::memcpy(kbuf, key, klen);
    }
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; ++i) {
        ipad[i] = kbuf[i] ^ 0x36u;
        opad[i] = kbuf[i] ^ 0x5cu;
    }
    Sha256 inner{};
    inner.init();
    inner.update(ipad, 64);
    if (mlen) inner.update(msg, mlen);
    uint8_t idig[32];
    inner.finish(idig);

    Sha256 outer{};
    outer.init();
    outer.update(opad, 64);
    outer.update(idig, 32);
    std::array<uint8_t, 32> out{};
    outer.finish(out.data());
    return out;
}

std::string hex_lower(const uint8_t *p, size_t n) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        s.push_back(kHex[p[i] >> 4]);
        s.push_back(kHex[p[i] & 15u]);
    }
    return s;
}

std::string hmac_sha256_hex(const std::array<uint8_t, 32> &key, const std::string &msg) {
    auto d = hmac_sha256_raw(key.data(), key.size(), msg.data(), msg.size());
    return hex_lower(d.data(), d.size());
}

inline void secure_zero_mem(void *p, size_t n) {
    if (!p || !n) return;
#ifdef _WIN32
    SecureZeroMemory(p, n);
#else
    volatile uint8_t *vp = static_cast<volatile uint8_t *>(p);
    while (n--) *vp++ = 0;
#endif
}

inline void secure_wipe_string(std::string &s) {
    if (!s.empty()) secure_zero_mem(s.data(), s.size());
    s.clear();
}

// Single-block (32-byte) PBKDF2-HMAC-SHA256 to resist offline brute force of the 60-bit room code.
std::array<uint8_t, 32> pbkdf2_sha256_32(const std::string &pass, const char *salt, uint32_t iterations) {
    size_t slen = std::strlen(salt);
    std::vector<uint8_t> s1(slen + 4);
    std::memcpy(s1.data(), salt, slen);
    s1[slen + 0] = 0; s1[slen + 1] = 0; s1[slen + 2] = 0; s1[slen + 3] = 1;

    // Precompute ipad/opad states once for the password so 600k iterations stay fast (~100-150 ms).
    uint8_t kbuf[64]{};
    if (pass.size() > 64) {
        auto h = sha256_bytes(pass.data(), pass.size());
        std::memcpy(kbuf, h.data(), 32);
    } else if (!pass.empty()) {
        std::memcpy(kbuf, pass.data(), pass.size());
    }
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; ++i) {
        ipad[i] = kbuf[i] ^ 0x36u;
        opad[i] = kbuf[i] ^ 0x5cu;
    }
    Sha256 ipad_base{}, opad_base{};
    ipad_base.init(); ipad_base.update(ipad, 64);
    opad_base.init(); opad_base.update(opad, 64);

    auto fast_hmac = [&](const uint8_t *msg, size_t mlen, uint8_t out[32]) {
        Sha256 in = ipad_base;
        in.update(msg, mlen);
        uint8_t idig[32];
        in.finish(idig);
        Sha256 ou = opad_base;
        ou.update(idig, 32);
        ou.finish(out);
    };

    uint8_t u[32];
    fast_hmac(s1.data(), s1.size(), u);
    std::array<uint8_t, 32> dk{};
    std::memcpy(dk.data(), u, 32);
    for (uint32_t iter = 1; iter < iterations; ++iter) {
        fast_hmac(u, 32, u);
        for (int j = 0; j < 32; ++j) dk[j] ^= u[j];
    }
    secure_zero_mem(u, sizeof u);
    secure_zero_mem(s1.data(), s1.size());
    secure_zero_mem(kbuf, sizeof kbuf);
    secure_zero_mem(ipad, sizeof ipad);
    secure_zero_mem(opad, sizeof opad);
    secure_zero_mem(&ipad_base, sizeof ipad_base);
    secure_zero_mem(&opad_base, sizeof opad_base);
    return dk;
}

struct RoomKeys {
    std::array<uint8_t, 32> search_key{};
    std::array<uint8_t, 32> proof_key{};
    std::string search_digest;

    void wipe() {
        secure_zero_mem(search_key.data(), search_key.size());
        secure_zero_mem(proof_key.data(), proof_key.size());
        secure_wipe_string(search_digest);
    }

    // The salt has the group's own deployment in it, so a table of codes made for one group fits no other.
    void derive(const std::string &code, const std::string &deployment) {
        const std::string salt = "SPR-EOS-KDF-v2|" + deployment;
        auto master = pbkdf2_sha256_32(code, salt.c_str(), kPbkdf2Iterations);
        search_key = hmac_sha256_raw(master.data(), master.size(), "search", 6);
        proof_key = hmac_sha256_raw(master.data(), master.size(), "proof", 5);
        secure_zero_mem(master.data(), master.size());
        search_digest = hmac_sha256_hex(search_key, "SPR-EOS-SEARCH-v1");
    }

    std::string owner_proof(const std::string &lobby_id, const std::string &owner_puid) const {
        return hmac_sha256_hex(proof_key, "owner|" + lobby_id + "|" + owner_puid);
    }

    std::string member_proof(const std::string &lobby_id, const std::string &member_puid) const {
        return hmac_sha256_hex(proof_key, "member|" + lobby_id + "|" + member_puid);
    }
};

bool const_time_eq(const std::string &a, const std::string &b) {
    if (a.size() != b.size()) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < a.size(); ++i)
        diff |= static_cast<uint8_t>(a[i]) ^ static_cast<uint8_t>(b[i]);
    return diff == 0;
}

bool secure_random(uint8_t *out, size_t n) {
#ifdef _WIN32
    return BCryptGenRandom(nullptr, out, static_cast<ULONG>(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0;
#else
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, out + got, n - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { close(fd); return false; }
        got += static_cast<size_t>(r);
    }
    close(fd);
    return true;
#endif
}

bool generate_room_code(char out[SPRB_CODE_LEN + 1]) {
    uint8_t rnd[SPRB_CODE_LEN]{};
    if (!secure_random(rnd, sizeof rnd)) return false;
    for (int i = 0; i < SPRB_CODE_LEN; ++i) out[i] = kCodeAlphabet[rnd[i] & 31u];
    out[SPRB_CODE_LEN] = 0;
    secure_zero_mem(rnd, sizeof rnd);
    return true;
}

// ---- Process & pipe isolation (identical invariants to spr_steam_bridge.cpp)

bool setup_private_pipes() {
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) < 0) return false;
    if (_setmode(_fileno(stdout), _O_BINARY) < 0) return false;
    HANDLE h_in = nullptr, h_out = nullptr;
    HANDLE proc = GetCurrentProcess();
    if (!DuplicateHandle(proc, GetStdHandle(STD_INPUT_HANDLE), proc, &h_in, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return false;
    if (!DuplicateHandle(proc, GetStdHandle(STD_OUTPUT_HANDLE), proc, &h_out, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        CloseHandle(h_in);
        return false;
    }
    g_in_fd = _open_osfhandle(reinterpret_cast<intptr_t>(h_in), _O_RDONLY | _O_BINARY);
    g_out_fd = _open_osfhandle(reinterpret_cast<intptr_t>(h_out), _O_WRONLY | _O_BINARY);
    if (g_in_fd < 0 || g_out_fd < 0) return false;
    int nul_in = _open("NUL", _O_RDONLY);
    int nul_out = _open("NUL", _O_WRONLY);
    if (nul_in < 0 || nul_out < 0) return false;
    bool ok = (_dup2(nul_in, 0) == 0) && (_dup2(nul_out, 1) == 0);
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
    if (nul_in < 0 || nul_out < 0) return false;
    bool ok = (dup2(nul_in, STDIN_FILENO) >= 0) && (dup2(nul_out, STDOUT_FILENO) >= 0);
    close(nul_in);
    close(nul_out);
    return ok;
#endif
}

bool chdir_to_exe_dir() {
#ifdef _WIN32
    wchar_t path[4096];
    DWORD n = GetModuleFileNameW(nullptr, path, 4096);
    if (!n || n >= 4096) return false;
    wchar_t *slash = wcsrchr(path, L'\\');
    if (!slash) return false;
    *slash = 0;
    return SetCurrentDirectoryW(path) != 0;
#else
    char path[4096];
    ssize_t n = readlink("/proc/self/exe", path, sizeof path - 1);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof path) return false;
    path[n] = 0;
    char *slash = std::strrchr(path, '/');
    if (!slash) return false;
    *slash = 0;
    return chdir(path) == 0;
#endif
}

long read_pipe(uint8_t *dst, size_t cap) {
#ifdef _WIN32
    return _read(g_in_fd, dst, static_cast<unsigned>(cap));
#else
    for (;;) {
        ssize_t r = read(g_in_fd, dst, cap);
        if (r < 0 && errno == EINTR) continue;
        return static_cast<long>(r);
    }
#endif
}

bool write_pipe_all(const uint8_t *src, size_t len) {
    size_t sent = 0;
    while (sent < len) {
#ifdef _WIN32
        int r = _write(g_out_fd, src + sent, static_cast<unsigned>(len - sent));
#else
        ssize_t r = write(g_out_fd, src + sent, len - sent);
        if (r < 0 && errno == EINTR) continue;
#endif
        if (r <= 0) return false;
        sent += static_cast<size_t>(r);
    }
    return true;
}

// ---- Strict single-handle bounded eos_config.ini loader (<= 16 KiB, no symlinks)

struct EosConfig {
    std::string product_id;
    std::string sandbox_id;
    std::string deployment_id;
    std::string client_id;
    std::string client_secret;
    std::string product_name = "SPR EOS Bridge";
    std::string product_version = "1.0";
    std::string encryption_key;
};

bool read_bounded_regular_file(const char *name, size_t max_bytes, std::string &out) {
    out.clear();
#ifdef _WIN32
    // Open without following reparse points (FILE_FLAG_OPEN_REPARSE_POINT) and inspect handle attributes.
    HANDLE h = CreateFileA(name, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    bool ok = GetFileInformationByHandle(h, &info) != 0 &&
              !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
              info.nFileSizeHigh == 0 && info.nFileSizeLow > 0 && info.nFileSizeLow <= max_bytes;
    if (ok) {
        std::vector<char> buf(max_bytes + 1);
        DWORD total = 0;
        while (total < buf.size()) {
            DWORD n = 0;
            if (!ReadFile(h, buf.data() + total, static_cast<DWORD>(buf.size() - total), &n, nullptr)) {
                ok = false;
                break;
            }
            if (!n) break;
            total += n;
        }
        if (ok && total > 0 && total <= max_bytes) out.assign(buf.data(), total);
        else ok = false;
    }
    CloseHandle(h);
    return ok;
#else
    int flags = O_RDONLY;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    int fd = open(name, flags);
    if (fd < 0) return false;
    struct stat st{};
    bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
              static_cast<uint64_t>(st.st_size) <= max_bytes;
    if (ok) {
        std::vector<char> buf(max_bytes + 1);
        size_t total = 0;
        while (total < buf.size()) {
            ssize_t n = read(fd, buf.data() + total, buf.size() - total);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) { ok = false; break; }
            if (n == 0) break;
            total += static_cast<size_t>(n);
        }
        if (ok && total > 0 && total <= max_bytes) out.assign(buf.data(), total);
        else ok = false;
    }
    close(fd);
    return ok;
#endif
}

std::string trim_ascii(const std::string &s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool valid_printable(const std::string &s, size_t max_len) {
    if (s.empty() || s.size() > max_len) return false;
    for (unsigned char c : s)
        if (c < 0x20 || c > 0x7e) return false;
    return true;
}

bool looks_placeholder(const std::string &s) {
    if (s.empty()) return true;
    if (s.front() == '<' && s.back() == '>') return true;
    return s.find("YOUR_") != std::string::npos || s.find("CHANGE_ME") != std::string::npos;
}

bool is_hex64(const std::string &s) {
    if (s.size() != 64) return false;
    for (char c : s) {
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}

bool load_config(EosConfig &cfg) {
    std::string raw;
    if (!read_bounded_regular_file("eos_config.ini", kMaxConfigBytes, raw)) return false;
    if (raw.find('\0') != std::string::npos) return false;
    if (raw.size() >= 3 && uint8_t(raw[0]) == 0xef && uint8_t(raw[1]) == 0xbb && uint8_t(raw[2]) == 0xbf)
        raw.erase(0, 3);

    std::map<std::string, std::string> kv;
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        if (nl == std::string::npos) nl = raw.size();
        std::string line = trim_ascii(raw.substr(pos, nl - pos));
        pos = nl + 1;
        if (line.empty() || line[0] == '#' || line[0] == ';' || (line.front() == '[' && line.back() == ']'))
            continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) return false;
        std::string k = trim_ascii(line.substr(0, eq));
        std::string v = trim_ascii(line.substr(eq + 1));
        for (char &c : k) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
        if (k.empty() || kv.count(k)) return false;
        kv[k] = v;
    }

    for (const auto &[k, v] : kv) {
        if (k == "product_id") cfg.product_id = v;
        else if (k == "sandbox_id") cfg.sandbox_id = v;
        else if (k == "deployment_id") cfg.deployment_id = v;
        else if (k == "client_id") cfg.client_id = v;
        else if (k == "client_secret") cfg.client_secret = v;
        else if (k == "product_name") cfg.product_name = v;
        else if (k == "product_version") cfg.product_version = v;
        else if (k == "encryption_key") cfg.encryption_key = v;
        else return false;
    }

    if (!valid_printable(cfg.product_id, 128) || looks_placeholder(cfg.product_id)) return false;
    if (!valid_printable(cfg.sandbox_id, 128) || looks_placeholder(cfg.sandbox_id)) return false;
    if (!valid_printable(cfg.deployment_id, 128) || looks_placeholder(cfg.deployment_id)) return false;
    if (!valid_printable(cfg.client_id, 128) || looks_placeholder(cfg.client_id)) return false;
    if (!valid_printable(cfg.client_secret, 256) || looks_placeholder(cfg.client_secret)) return false;
    if (!valid_printable(cfg.product_name, 64) || !valid_printable(cfg.product_version, 32)) return false;
    if (!cfg.encryption_key.empty() && !is_hex64(cfg.encryption_key)) return false;
    return true;
}

// ---- IPC queues, SlotMap, rate limiters, fragment reassembler

struct FrameMsg {
    uint16_t type;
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

    bool push_out(const uint8_t *data, uint32_t len, bool is_control) {
        if (!len) return false;
        std::lock_guard<std::mutex> lk(out_mu);
        if (out_stop || out_failed) return false;
        size_t limit = is_control ? kMaxOutQueue : (kMaxOutQueue - kOutReserved);
        if (out_q.size() >= limit) return is_control ? false : true;
        out_q.emplace_back(data, data + len);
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

struct SlotMap {
    uint32_t epoch = 0;
    uint64_t slots[SPRB_SLOTS]{};

    int find(uint64_t id) const {
        for (int i = 0; id && i < SPRB_SLOTS; ++i)
            if (slots[i] == id) return i;
        return -1;
    }

    std::string encode() const {
        char buf[96];
        std::snprintf(buf, sizeof buf, "2|%08x|%016llx|%016llx|%016llx|%016llx",
                      epoch,
                      static_cast<unsigned long long>(slots[0]),
                      static_cast<unsigned long long>(slots[1]),
                      static_cast<unsigned long long>(slots[2]),
                      static_cast<unsigned long long>(slots[3]));
        return std::string(buf);
    }

    static bool decode(const char *s, SlotMap &out) {
        if (!s || std::strlen(s) != 78 || s[0] != '2' || s[1] != '|') return false;
        auto hex_u64 = [](const char *p, size_t n, uint64_t &v) -> bool {
            v = 0;
            for (size_t i = 0; i < n; ++i) {
                char c = p[i];
                uint64_t d = 0;
                if (c >= '0' && c <= '9') d = static_cast<uint64_t>(c - '0');
                else if (c >= 'a' && c <= 'f') d = static_cast<uint64_t>(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') d = static_cast<uint64_t>(c - 'A' + 10);
                else return false;
                v = (v << 4) | d;
            }
            return true;
        };
        uint64_t ep = 0;
        if (!hex_u64(s + 2, 8, ep) || s[10] != '|' || ep == 0 || ep > 0xffffffffull) return false;
        SlotMap tmp{};
        tmp.epoch = static_cast<uint32_t>(ep);
        size_t pos = 11;
        for (int i = 0; i < SPRB_SLOTS; ++i) {
            if (!hex_u64(s + pos, 16, tmp.slots[i])) return false;
            pos += 16;
            if (i + 1 < SPRB_SLOTS && s[pos++] != '|') return false;
        }
        for (int i = 1; i < SPRB_SLOTS; ++i)
            for (int j = 0; j < i; ++j)
                if (tmp.slots[i] && tmp.slots[i] == tmp.slots[j]) return false;
        out = tmp;
        return true;
    }

    bool valid(uint64_t self, uint64_t owner) const {
        return epoch > 0 && find(self) >= 0 && find(owner) >= 0;
    }

    bool slots_compatible(const SlotMap &prev) const {
        for (int i = 0; i < SPRB_SLOTS; ++i) {
            if (!prev.slots[i]) continue;
            int now = find(prev.slots[i]);
            if (now >= 0 && now != i) return false;
        }
        return true;
    }
};

struct TokenBucket {
    double rate;
    double burst;
    double tokens;
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();

    TokenBucket(double r = 300.0, double b = 96.0) : rate(r), burst(b), tokens(b) {}

    bool take(std::chrono::steady_clock::time_point now) {
        double dt = std::chrono::duration<double>(now - last).count();
        if (dt > 0.0) tokens = std::min(burst, tokens + dt * rate);
        last = now;
        if (tokens < 1.0) return false;
        tokens -= 1.0;
        return true;
    }
};

struct ReasmSlot {
    bool used = false;
    uint32_t epoch = 0;
    uint32_t seq = 0;
    uint16_t total_len = 0;
    uint8_t count = 0;
    uint8_t mask = 0;
    std::chrono::steady_clock::time_point started{};
    uint8_t data[SPRB_DATA_MAX]{};
};

struct PeerReasm {
    ReasmSlot slots[kReasmSlotsPerPeer]{};
    void clear() { for (auto &s : slots) s.used = false; }

    bool accept(uint32_t expected_epoch, const uint8_t *pkt, size_t pkt_len,
                std::chrono::steady_clock::time_point now, std::vector<uint8_t> &complete) {
        if (pkt_len <= kFragHeader) return false;
        if (sprb_r32(pkt) != kFragMagic) return false;
        uint32_t ep = sprb_r32(pkt + 4);
        uint32_t seq = sprb_r32(pkt + 8);
        uint16_t total_len = sprb_r16(pkt + 12);
        uint8_t idx = pkt[14];
        uint8_t cnt = pkt[15];
        if (ep != expected_epoch || !total_len || total_len > SPRB_DATA_MAX) return false;
        if (!cnt || cnt > kFragMaxCount || idx >= cnt) return false;
        size_t expected_cnt = (size_t(total_len) + kFragPayloadMax - 1) / kFragPayloadMax;
        if (cnt != expected_cnt) return false;
        size_t off = size_t(idx) * kFragPayloadMax;
        size_t chunk = std::min(kFragPayloadMax, size_t(total_len) - off);
        if (pkt_len != kFragHeader + chunk) return false;

        if (cnt == 1) {
            complete.assign(pkt + kFragHeader, pkt + kFragHeader + chunk);
            return true;
        }

        ReasmSlot *slot = nullptr;
        ReasmSlot *oldest = &slots[0];
        for (auto &s : slots) {
            if (s.used && std::chrono::duration_cast<std::chrono::milliseconds>(now - s.started).count() > kReasmExpiryMs)
                s.used = false;
            if (s.used && s.epoch == ep && s.seq == seq) { slot = &s; break; }
            if (!s.used && !slot) slot = &s;
            if (s.used && (!oldest->used || s.started < oldest->started)) oldest = &s;
        }
        if (!slot) { slot = oldest; slot->used = false; }
        if (!slot->used) {
            slot->used = true;
            slot->epoch = ep;
            slot->seq = seq;
            slot->total_len = total_len;
            slot->count = cnt;
            slot->mask = 0;
            slot->started = now;
        } else if (slot->total_len != total_len || slot->count != cnt) {
            slot->used = false;
            return false;
        }

        uint8_t bit = static_cast<uint8_t>(1u << idx);
        if (slot->mask & bit) return false;
        std::memcpy(slot->data + off, pkt + kFragHeader, chunk);
        slot->mask |= bit;
        uint8_t full_mask = static_cast<uint8_t>((1u << cnt) - 1u);
        if (slot->mask != full_mask) return false;
        complete.assign(slot->data, slot->data + total_len);
        slot->used = false;
        return true;
    }
};

#ifndef SPR_EOS_UNIT_TEST
std::string puid_to_string(EOS_ProductUserId puid) {
    if (!EOS_ProductUserId_IsValid(puid)) return {};
    char buf[EOS_PRODUCTUSERID_MAX_LENGTH + 1]{};
    int32_t len = sizeof buf;
    if (EOS_ProductUserId_ToString(puid, buf, &len) != EOS_EResult::EOS_Success) return {};
    return std::string(buf);
}

uint64_t puid_to_handle(const std::string &puid_str) {
    std::string msg = "SPR-EOS-UID-v1|" + puid_str;
    auto d = sha256_bytes(msg.data(), msg.size());
    uint64_t h = sprb_r64(d.data());
    return h ? h : 1ull;
}

bool configure_relay_only(EOS_HP2P p2p) {
    if (!p2p) return false;
    EOS_P2P_SetRelayControlOptions set{};
    set.ApiVersion = EOS_P2P_SETRELAYCONTROL_API_LATEST;
    set.RelayControl = EOS_ERelayControl::EOS_RC_ForceRelays;
    if (EOS_P2P_SetRelayControl(p2p, &set) != EOS_EResult::EOS_Success) return false;

    EOS_P2P_GetRelayControlOptions get{};
    get.ApiVersion = EOS_P2P_GETRELAYCONTROL_API_LATEST;
    EOS_ERelayControl actual = EOS_ERelayControl::EOS_RC_NoRelays;
    return EOS_P2P_GetRelayControl(p2p, &get, &actual) == EOS_EResult::EOS_Success &&
           actual == EOS_ERelayControl::EOS_RC_ForceRelays;
}

// ---- Main EOS bridge state machine (runs entirely on the main thread with EOS_Platform_Tick)

class EosBridge {
public:
    EosBridge(PipeQueues &q, EOS_HPlatform plat, std::string deployment)
        : q_(q), plat_(plat), deployment_(std::move(deployment)),
          connect_(EOS_Platform_GetConnectInterface(plat)),
          lobby_(EOS_Platform_GetLobbyInterface(plat)),
          p2p_(EOS_Platform_GetP2PInterface(plat)) {}

    bool stopping() const { return stopping_; }
    void stop() { stopping_ = true; }

    void emit_error(uint32_t code) {
        uint8_t out[SPRB_FRAME_MAX];
        if (!q_.push_out(out, sprb_put_error(out, code), true)) stopping_ = true;
    }

    void emit_simple(uint16_t type) {
        uint8_t out[SPRB_FRAME_MAX];
        if (!q_.push_out(out, sprb_put(out, type, nullptr, 0), true)) stopping_ = true;
    }

    void start_login() {
        if (!connect_ || !lobby_ || !p2p_) {
            emit_error(SPRB_ERR_NO_EOS);
            stopping_ = true;
            return;
        }
        if (!configure_relay_only(p2p_)) {
            emit_error(SPRB_ERR_NO_RELAY);
            stopping_ = true;
            return;
        }
        uint8_t rnd[4]{};
        if (!secure_random(rnd, sizeof rnd)) {
            emit_error(SPRB_ERR_INTERNAL);
            stopping_ = true;
            return;
        }
        display_name_ = "SPR-" + hex_lower(rnd, sizeof rnd);

        EOS_Connect_CreateDeviceIdOptions opts{};
        opts.ApiVersion = EOS_CONNECT_CREATEDEVICEID_API_LATEST;
        opts.DeviceModel = "SPR-PC";
        EOS_Connect_CreateDeviceId(connect_, &opts, this, &EosBridge::on_device_id);
    }

    bool handle_command(const FrameMsg &m) {
        switch (m.type) {
        case SPRB_HELLO: {
            if (hello_seen_) return false;
            hello_seen_ = true;
            if (logged_in_) emit_hello_ack();
            return true;
        }
        case SPRB_CREATE_LOBBY: {
            if (!hello_seen_ || !logged_in_ || active_ || m.body.size() != 8) return false;
            uint32_t mode = sprb_r32(m.body.data());
            uint32_t members = sprb_r32(m.body.data() + 4);
            if (mode != SPRB_LOBBY_INVITE || members != SPRB_SLOTS) return false;
            char code[SPRB_CODE_LEN + 1]{};
            if (!generate_room_code(code)) {
                emit_error(SPRB_ERR_INTERNAL);
                stopping_ = true;
                return false;
            }
            room_code_ = code;
            secure_zero_mem(code, sizeof code);
            keys_.derive(room_code_, deployment_);
            is_host_ = true;
            active_ = true;
            begin_create_lobby();
            return true;
        }
        case SPRB_JOIN_CODE: {
            if (!hello_seen_ || !logged_in_ || active_ || m.body.size() != SPRB_CODE_LEN) return false;
            SprbFrame f{m.type, static_cast<uint32_t>(m.body.size()), m.body.data()};
            char code[SPRB_CODE_LEN + 1]{};
            if (!sprb_get_code(&f, code)) return false;
            room_code_ = code;
            secure_zero_mem(code, sizeof code);
            keys_.derive(room_code_, deployment_);
            is_host_ = false;
            active_ = true;
            begin_search_lobby();
            return true;
        }
        case SPRB_LEAVE_LOBBY:
            leave_lobby();
            return true;
        case SPRB_SET_ALLOWED_PEERS: {
            if (!hello_seen_) return false;
            SprbFrame f{m.type, static_cast<uint32_t>(m.body.size()), m.body.data()};
            uint32_t ep = 0, cnt = 0;
            uint64_t peers[SPRB_SLOTS - 1]{};
            if (!sprb_get_allowed(&f, &ep, peers, &cnt)) return false;
            set_allowed(ep, peers, cnt);
            return true;
        }
        case SPRB_REMOVE_PEER: {
            if (m.body.size() != 8) return false;
            const uint64_t id = sprb_r64(m.body.data());
            auto it = roster_.find(id);
            if (!ready_ || !is_host_ || id == self_id_ || it == roster_.end()) return true;   // gone by now
            if (removed_puids_.size() < 256) removed_puids_.insert(it->second.puid_str);
            close_peer_p2p(it->second.puid, id);
            allowed_.erase(std::remove(allowed_.begin(), allowed_.end(), id), allowed_.end());
            reconcile_owner();
            return true;
        }
        case SPRB_SEND_UNRELIABLE: {
            if (m.body.size() <= 8 || m.body.size() > SPRB_BODY_MAX) return false;
            uint64_t to = sprb_r64(m.body.data());
            send_unreliable(to, m.body.data() + 8, m.body.size() - 8);
            return true;
        }
        case SPRB_SHUTDOWN:
            leave_lobby();
            stopping_ = true;
            return true;
        default:
            return false;
        }
    }

    void tick() {
        if (!logged_in_ || shutting_down_) return;
        pump_p2p();
        auto now = std::chrono::steady_clock::now();
        if (ready_ && now - last_heartbeat_ >= std::chrono::seconds(2)) {
            if (!configure_relay_only(p2p_)) {
                emit_error(SPRB_ERR_NO_RELAY);
                leave_lobby();
                stopping_ = true;
                return;
            }
            emit_state();
        }
        if (active_ && !lobby_id_.empty() && now - last_reconcile_ >= std::chrono::milliseconds(500)) {
            last_reconcile_ = now;
            if (is_host_) reconcile_owner();
            else sync_member();
        }
    }

    void shutdown_eos() {
        shutting_down_ = true;
        leave_lobby();
        remove_notifications();
        // Pump EOS until destroy/leave completes (up to 400 ms; game allows 500 ms before kill).
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
        while (closing_lobby_ > 0 && std::chrono::steady_clock::now() < deadline) {
            EOS_Platform_Tick(plat_);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

private:
    struct PeerEntry {
        uint64_t id = 0;
        std::string puid_str;
        EOS_ProductUserId puid = nullptr;
    };

    void emit_hello_ack() {
        uint8_t out[SPRB_FRAME_MAX];
        if (!q_.push_out(out, sprb_put_u64(out, SPRB_HELLO_ACK, self_id_), true)) stopping_ = true;
    }

    void emit_room_code() {
        uint8_t out[SPRB_FRAME_MAX];
        uint32_t n = sprb_put_code(out, SPRB_LOBBY_CODE, room_code_.c_str());
        bool ok = q_.push_out(out, n, true);
        secure_zero_mem(out, n);
        if (!ok) stopping_ = true;
    }

    void emit_state() {
        if (!ready_) return;
        uint8_t out[SPRB_FRAME_MAX];
        SprbLobby st{};
        st.epoch = map_.epoch;
        st.mode = SPRB_LOBBY_INVITE;
        st.owner_id = owner_id_;
        st.slot_count = SPRB_SLOTS;
        std::memcpy(st.slots, map_.slots, sizeof st.slots);
        if (!q_.push_out(out, sprb_put_lobby(out, &st), true)) stopping_ = true;
        last_heartbeat_ = std::chrono::steady_clock::now();
    }

    void destroy_or_leave_async(const char *lid, bool destroy) {
        if (!lid || !lid[0] || !logged_in_) return;
        ++closing_lobby_;
        if (destroy) {
            EOS_Lobby_DestroyLobbyOptions opt{};
            opt.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
            opt.LocalUserId = self_puid_;
            opt.LobbyId = lid;
            EOS_Lobby_DestroyLobby(lobby_, &opt, this, &EosBridge::on_lobby_destroyed);
        } else {
            EOS_Lobby_LeaveLobbyOptions opt{};
            opt.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
            opt.LocalUserId = self_puid_;
            opt.LobbyId = lid;
            EOS_Lobby_LeaveLobby(lobby_, &opt, this, &EosBridge::on_lobby_left);
        }
    }

    static void EOS_CALL on_lobby_destroyed(const EOS_Lobby_DestroyLobbyCallbackInfo *info) {
        if (!EOS_EResult_IsOperationComplete(info->ResultCode)) return;
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (self->closing_lobby_ > 0) --self->closing_lobby_;
    }

    static void EOS_CALL on_lobby_left(const EOS_Lobby_LeaveLobbyCallbackInfo *info) {
        if (!EOS_EResult_IsOperationComplete(info->ResultCode)) return;
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (self->closing_lobby_ > 0) --self->closing_lobby_;
    }

    void kick_member(EOS_ProductUserId puid) {
        EOS_Lobby_KickMemberOptions kopt{};
        kopt.ApiVersion = EOS_LOBBY_KICKMEMBER_API_LATEST;
        kopt.LobbyId = lobby_id_.c_str();
        kopt.LocalUserId = self_puid_;
        kopt.TargetUserId = puid;
        EOS_Lobby_KickMember(lobby_, &kopt, this, &EosBridge::on_member_kicked);
    }

    static void EOS_CALL on_member_kicked(const EOS_Lobby_KickMemberCallbackInfo *info) {
        (void)info;
    }

    // ---- Connect Device ID login

    static void EOS_CALL on_device_id(const EOS_Connect_CreateDeviceIdCallbackInfo *info) {
        if (!EOS_EResult_IsOperationComplete(info->ResultCode)) return;
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (self->shutting_down_) return;
        if (info->ResultCode != EOS_EResult::EOS_Success && info->ResultCode != EOS_EResult::EOS_DuplicateNotAllowed) {
            self->emit_error(SPRB_ERR_NO_EOS);
            self->stopping_ = true;
            return;
        }
        EOS_Connect_Credentials creds{};
        creds.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
        creds.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
        creds.Token = nullptr;

        EOS_Connect_UserLoginInfo uli{};
        uli.ApiVersion = EOS_CONNECT_USERLOGININFO_API_LATEST;
        uli.DisplayName = self->display_name_.c_str();

        EOS_Connect_LoginOptions opts{};
        opts.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
        opts.Credentials = &creds;
        opts.UserLoginInfo = &uli;
        EOS_Connect_Login(self->connect_, &opts, self, &EosBridge::on_login);
    }

    static void EOS_CALL on_login(const EOS_Connect_LoginCallbackInfo *info) {
        if (!EOS_EResult_IsOperationComplete(info->ResultCode)) return;
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (self->shutting_down_) return;
        if (info->ResultCode == EOS_EResult::EOS_InvalidUser && info->ContinuanceToken) {
            EOS_Connect_CreateUserOptions cu{};
            cu.ApiVersion = EOS_CONNECT_CREATEUSER_API_LATEST;
            cu.ContinuanceToken = info->ContinuanceToken;
            EOS_Connect_CreateUser(self->connect_, &cu, self, &EosBridge::on_create_user);
            return;
        }
        if (info->ResultCode != EOS_EResult::EOS_Success || !EOS_ProductUserId_IsValid(info->LocalUserId)) {
            self->emit_error(SPRB_ERR_NO_EOS);
            self->stopping_ = true;
            return;
        }
        self->finish_login(info->LocalUserId);
    }

    static void EOS_CALL on_create_user(const EOS_Connect_CreateUserCallbackInfo *info) {
        if (!EOS_EResult_IsOperationComplete(info->ResultCode)) return;
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (self->shutting_down_) return;
        if (info->ResultCode != EOS_EResult::EOS_Success || !EOS_ProductUserId_IsValid(info->LocalUserId)) {
            self->emit_error(SPRB_ERR_NO_EOS);
            self->stopping_ = true;
            return;
        }
        self->finish_login(info->LocalUserId);
    }

    void finish_login(EOS_ProductUserId local_puid) {
        if (shutting_down_) return;
        self_puid_ = local_puid;
        self_puid_str_ = puid_to_string(local_puid);
        if (self_puid_str_.empty()) {
            emit_error(SPRB_ERR_NO_EOS);
            stopping_ = true;
            return;
        }
        self_id_ = puid_to_handle(self_puid_str_);
        if (!register_notifications()) {
            remove_notifications();
            emit_error(SPRB_ERR_NO_EOS);
            stopping_ = true;
            return;
        }
        logged_in_ = true;
        if (hello_seen_) emit_hello_ack();
    }

    bool register_notifications() {
        EOS_Connect_AddNotifyAuthExpirationOptions aopt{};
        aopt.ApiVersion = EOS_CONNECT_ADDNOTIFYAUTHEXPIRATION_API_LATEST;
        auth_exp_notif_ = EOS_Connect_AddNotifyAuthExpiration(connect_, &aopt, this, &EosBridge::on_auth_expiring);

        EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions lu{};
        lu.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYUPDATERECEIVED_API_LATEST;
        lobby_upd_notif_ = EOS_Lobby_AddNotifyLobbyUpdateReceived(lobby_, &lu, this, &EosBridge::on_lobby_update);

        EOS_Lobby_AddNotifyLobbyMemberUpdateReceivedOptions lmu{};
        lmu.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYMEMBERUPDATERECEIVED_API_LATEST;
        member_upd_notif_ = EOS_Lobby_AddNotifyLobbyMemberUpdateReceived(lobby_, &lmu, this, &EosBridge::on_member_update);

        EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions lms{};
        lms.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
        member_st_notif_ = EOS_Lobby_AddNotifyLobbyMemberStatusReceived(lobby_, &lms, this, &EosBridge::on_member_status);

        EOS_P2P_SocketId sid{};
        sid.ApiVersion = EOS_P2P_SOCKETID_API_LATEST;
        std::snprintf(sid.SocketName, sizeof sid.SocketName, "%s", kSocketName);

        EOS_P2P_AddNotifyPeerConnectionRequestOptions req{};
        req.ApiVersion = EOS_P2P_ADDNOTIFYPEERCONNECTIONREQUEST_API_LATEST;
        req.LocalUserId = self_puid_;
        req.SocketId = &sid;
        conn_req_notif_ = EOS_P2P_AddNotifyPeerConnectionRequest(p2p_, &req, this, &EosBridge::on_conn_request);

        EOS_P2P_AddNotifyPeerConnectionClosedOptions cls{};
        cls.ApiVersion = EOS_P2P_ADDNOTIFYPEERCONNECTIONCLOSED_API_LATEST;
        cls.LocalUserId = self_puid_;
        cls.SocketId = &sid;
        conn_cls_notif_ = EOS_P2P_AddNotifyPeerConnectionClosed(p2p_, &cls, this, &EosBridge::on_conn_closed);

        return auth_exp_notif_ != EOS_INVALID_NOTIFICATIONID &&
               lobby_upd_notif_ != EOS_INVALID_NOTIFICATIONID &&
               member_upd_notif_ != EOS_INVALID_NOTIFICATIONID &&
               member_st_notif_ != EOS_INVALID_NOTIFICATIONID &&
               conn_req_notif_ != EOS_INVALID_NOTIFICATIONID &&
               conn_cls_notif_ != EOS_INVALID_NOTIFICATIONID;
    }

    void remove_notifications() {
        if (auth_exp_notif_ != EOS_INVALID_NOTIFICATIONID) {
            EOS_Connect_RemoveNotifyAuthExpiration(connect_, auth_exp_notif_);
            auth_exp_notif_ = EOS_INVALID_NOTIFICATIONID;
        }
        if (lobby_upd_notif_ != EOS_INVALID_NOTIFICATIONID) {
            EOS_Lobby_RemoveNotifyLobbyUpdateReceived(lobby_, lobby_upd_notif_);
            lobby_upd_notif_ = EOS_INVALID_NOTIFICATIONID;
        }
        if (member_upd_notif_ != EOS_INVALID_NOTIFICATIONID) {
            EOS_Lobby_RemoveNotifyLobbyMemberUpdateReceived(lobby_, member_upd_notif_);
            member_upd_notif_ = EOS_INVALID_NOTIFICATIONID;
        }
        if (member_st_notif_ != EOS_INVALID_NOTIFICATIONID) {
            EOS_Lobby_RemoveNotifyLobbyMemberStatusReceived(lobby_, member_st_notif_);
            member_st_notif_ = EOS_INVALID_NOTIFICATIONID;
        }
        if (conn_req_notif_ != EOS_INVALID_NOTIFICATIONID) {
            EOS_P2P_RemoveNotifyPeerConnectionRequest(p2p_, conn_req_notif_);
            conn_req_notif_ = EOS_INVALID_NOTIFICATIONID;
        }
        if (conn_cls_notif_ != EOS_INVALID_NOTIFICATIONID) {
            EOS_P2P_RemoveNotifyPeerConnectionClosed(p2p_, conn_cls_notif_);
            conn_cls_notif_ = EOS_INVALID_NOTIFICATIONID;
        }
    }

    static void EOS_CALL on_auth_expiring(const EOS_Connect_AuthExpirationCallbackInfo *info) {
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (self->shutting_down_) return;
        EOS_Connect_Credentials creds{};
        creds.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
        creds.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
        EOS_Connect_UserLoginInfo uli{};
        uli.ApiVersion = EOS_CONNECT_USERLOGININFO_API_LATEST;
        uli.DisplayName = self->display_name_.c_str();
        EOS_Connect_LoginOptions opts{};
        opts.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
        opts.Credentials = &creds;
        opts.UserLoginInfo = &uli;
        EOS_Connect_Login(self->connect_, &opts, self, &EosBridge::on_refresh_login);
    }

    static void EOS_CALL on_refresh_login(const EOS_Connect_LoginCallbackInfo *info) {
        if (!EOS_EResult_IsOperationComplete(info->ResultCode)) return;
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (self->shutting_down_) return;
        if (info->ResultCode != EOS_EResult::EOS_Success) {
            self->emit_simple(SPRB_OFFLINE);
            self->leave_lobby();
            self->stopping_ = true;
        }
    }

    // ---- Lobby create / search / join

    void begin_create_lobby() {
        EOS_Lobby_CreateLobbyOptions opts{};
        opts.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
        opts.LocalUserId = self_puid_;
        opts.MaxLobbyMembers = SPRB_SLOTS;
        opts.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
        opts.bPresenceEnabled = EOS_FALSE;
        opts.bAllowInvites = EOS_FALSE;
        opts.BucketId = kBucketId;
        opts.bDisableHostMigration = EOS_TRUE;
        opts.bEnableRTCRoom = EOS_FALSE;
        opts.bRejoinAfterKickRequiresInvite = EOS_TRUE;   // one kick is enough: no invitations exist
        EOS_Lobby_CreateLobby(lobby_, &opts, this, &EosBridge::on_lobby_created);
    }

    static void EOS_CALL on_lobby_created(const EOS_Lobby_CreateLobbyCallbackInfo *info) {
        if (!EOS_EResult_IsOperationComplete(info->ResultCode)) return;
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (!self->active_ || !self->is_host_ || self->shutting_down_) {
            if (info->ResultCode == EOS_EResult::EOS_Success && info->LobbyId && info->LobbyId[0])
                self->destroy_or_leave_async(info->LobbyId, true);
            return;
        }
        if (info->ResultCode != EOS_EResult::EOS_Success || !info->LobbyId || !info->LobbyId[0]) {
            self->emit_error(SPRB_ERR_CREATE);
            self->leave_lobby();
            return;
        }
        self->lobby_id_ = info->LobbyId;
        self->owner_puid_str_ = self->self_puid_str_;
        self->owner_id_ = self->self_id_;
        self->pending_map_ = SlotMap{};
        self->pending_map_.epoch = 1;
        self->pending_map_.slots[0] = self->self_id_;
        self->publish_owner_attributes(true);
    }

    bool add_lobby_attr(EOS_HLobbyModification mod, const char *key, const std::string &val,
                        EOS_ELobbyAttributeVisibility vis) {
        EOS_Lobby_AttributeData d{};
        d.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
        d.Key = key;
        d.ValueType = EOS_EAttributeType::EOS_AT_STRING;
        d.Value.AsUtf8 = val.c_str();

        EOS_LobbyModification_AddAttributeOptions opt{};
        opt.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
        opt.Attribute = &d;
        opt.Visibility = vis;
        return EOS_LobbyModification_AddAttribute(mod, &opt) == EOS_EResult::EOS_Success;
    }

    void publish_owner_attributes(bool initial) {
        if (updating_lobby_) { dirty_reconcile_ = true; return; }
        EOS_Lobby_UpdateLobbyModificationOptions mopt{};
        mopt.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
        mopt.LocalUserId = self_puid_;
        mopt.LobbyId = lobby_id_.c_str();
        EOS_HLobbyModification mod = nullptr;
        if (EOS_Lobby_UpdateLobbyModification(lobby_, &mopt, &mod) != EOS_EResult::EOS_Success || !mod) {
            emit_error(initial ? SPRB_ERR_CREATE : SPRB_ERR_INTERNAL);
            leave_lobby();
            return;
        }

        bool ok = true;
        if (initial) {
            ok = add_lobby_attr(mod, kCodeAttr, keys_.search_digest, EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC) &&
                 add_lobby_attr(mod, kOwnerAttr, keys_.owner_proof(lobby_id_, self_puid_str_),
                                EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC);
        }
        if (ok) {
            // Public: the SDK's texts disagree on whether other members see a private one. It holds identities the member
            // list shows as well.
            ok = add_lobby_attr(mod, kSlotsAttr, pending_map_.encode(), EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC);
        }
        if (!ok) {
            EOS_LobbyModification_Release(mod);
            if (ready_) emit_simple(SPRB_LOBBY_GONE);
            else emit_error(SPRB_ERR_CREATE);
            leave_lobby();
            return;
        }

        EOS_Lobby_UpdateLobbyOptions uopt{};
        uopt.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
        uopt.LobbyModificationHandle = mod;
        updating_lobby_ = true;
        EOS_Lobby_UpdateLobby(lobby_, &uopt, this, &EosBridge::on_lobby_updated);
        EOS_LobbyModification_Release(mod);
    }

    static void EOS_CALL on_lobby_updated(const EOS_Lobby_UpdateLobbyCallbackInfo *info) {
        if (!EOS_EResult_IsOperationComplete(info->ResultCode)) return;
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (self->shutting_down_ || !self->active_ || !self->is_host_ ||
            !info->LobbyId || self->lobby_id_ != info->LobbyId)
            return;
        self->updating_lobby_ = false;
        if (info->ResultCode != EOS_EResult::EOS_Success) {
            if (self->ready_) self->emit_simple(SPRB_LOBBY_GONE);
            else self->emit_error(SPRB_ERR_CREATE);
            self->leave_lobby();
            return;
        }
        bool first = !self->ready_;
        self->map_ = self->pending_map_;
        self->ready_ = true;
        if (first) self->emit_room_code();
        self->emit_state();
        if (self->dirty_reconcile_) {
            self->dirty_reconcile_ = false;
            self->reconcile_owner();
        }
    }

    void begin_search_lobby() {
        EOS_Lobby_CreateLobbySearchOptions sopt{};
        sopt.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
        sopt.MaxResults = 200;   // SDK maximum so spoofed decoy lobbies are much harder to crowd out the host
        if (EOS_Lobby_CreateLobbySearch(lobby_, &sopt, &search_) != EOS_EResult::EOS_Success || !search_) {
            emit_error(SPRB_ERR_JOIN);
            leave_lobby();
            return;
        }

        EOS_Lobby_AttributeData cd{};
        cd.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
        cd.Key = kCodeAttr;
        cd.ValueType = EOS_EAttributeType::EOS_AT_STRING;
        cd.Value.AsUtf8 = keys_.search_digest.c_str();

        EOS_LobbySearch_SetParameterOptions popt{};
        popt.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
        popt.Parameter = &cd;
        popt.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
        if (EOS_LobbySearch_SetParameter(search_, &popt) != EOS_EResult::EOS_Success) {
            emit_error(SPRB_ERR_JOIN);
            leave_lobby();
            return;
        }

        EOS_LobbySearch_FindOptions fopt{};
        fopt.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
        fopt.LocalUserId = self_puid_;
        EOS_LobbySearch_Find(search_, &fopt, this, &EosBridge::on_search_complete);
    }

    bool verify_search_owner_proof(EOS_HLobbyDetails details, const std::string &lid,
                                   const std::string &owner_puid) const {
        EOS_LobbyDetails_CopyAttributeByKeyOptions opt{};
        opt.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
        opt.AttrKey = kOwnerAttr;
        EOS_Lobby_Attribute *attr = nullptr;
        if (EOS_LobbyDetails_CopyAttributeByKey(details, &opt, &attr) != EOS_EResult::EOS_Success || !attr)
            return false;
        bool ok = attr->Data && attr->Data->ValueType == EOS_EAttributeType::EOS_AT_STRING &&
                  attr->Data->Value.AsUtf8 &&
                  const_time_eq(attr->Data->Value.AsUtf8, keys_.owner_proof(lid, owner_puid));
        EOS_Lobby_Attribute_Release(attr);
        return ok;
    }

    static void EOS_CALL on_search_complete(const EOS_LobbySearch_FindCallbackInfo *info) {
        if (!EOS_EResult_IsOperationComplete(info->ResultCode)) return;
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (self->shutting_down_ || !self->active_ || self->is_host_ || !self->search_) return;
        if (info->ResultCode != EOS_EResult::EOS_Success) {
            self->emit_error(info->ResultCode == EOS_EResult::EOS_NotFound ? SPRB_ERR_BAD_CODE : SPRB_ERR_JOIN);
            self->leave_lobby();
            return;
        }
        EOS_LobbySearch_GetSearchResultCountOptions cnt_opt{};
        cnt_opt.ApiVersion = EOS_LOBBYSEARCH_GETSEARCHRESULTCOUNT_API_LATEST;
        uint32_t cnt = EOS_LobbySearch_GetSearchResultCount(self->search_, &cnt_opt);

        EOS_HLobbyDetails matched = nullptr;
        std::string matched_owner;
        bool saw_full = false;

        for (uint32_t idx = 0; idx < cnt; ++idx) {
            EOS_LobbySearch_CopySearchResultByIndexOptions copt{};
            copt.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
            copt.LobbyIndex = idx;
            EOS_HLobbyDetails details = nullptr;
            if (EOS_LobbySearch_CopySearchResultByIndex(self->search_, &copt, &details) != EOS_EResult::EOS_Success ||
                !details)
                continue;

            EOS_LobbyDetails_Info *linfo = nullptr;
            EOS_LobbyDetails_CopyInfoOptions iopt{};
            iopt.ApiVersion = EOS_LOBBYDETAILS_COPYINFO_API_LATEST;
            bool ok = EOS_LobbyDetails_CopyInfo(details, &iopt, &linfo) == EOS_EResult::EOS_Success && linfo;
            if (ok && linfo->MaxMembers == SPRB_SLOTS && linfo->LobbyId && linfo->LobbyId[0] &&
                EOS_ProductUserId_IsValid(linfo->LobbyOwnerUserId)) {
                std::string owner_str = puid_to_string(linfo->LobbyOwnerUserId);
                if (!owner_str.empty() && self->verify_search_owner_proof(details, linfo->LobbyId, owner_str)) {
                    if (linfo->AvailableSlots == 0) {
                        saw_full = true;
                    } else if (!matched) {
                        matched = details;
                        details = nullptr;
                        matched_owner = owner_str;
                    }
                }
            }
            if (linfo) EOS_LobbyDetails_Info_Release(linfo);
            if (details) EOS_LobbyDetails_Release(details);
            if (matched) break;
        }

        if (!matched) {
            self->emit_error(saw_full ? SPRB_ERR_FULL : SPRB_ERR_BAD_CODE);
            self->leave_lobby();
            return;
        }

        self->owner_puid_str_ = matched_owner;
        self->owner_id_ = puid_to_handle(matched_owner);

        EOS_Lobby_JoinLobbyOptions jopt{};
        jopt.ApiVersion = EOS_LOBBY_JOINLOBBY_API_LATEST;
        jopt.LobbyDetailsHandle = matched;
        jopt.LocalUserId = self->self_puid_;
        jopt.bPresenceEnabled = EOS_FALSE;
        EOS_Lobby_JoinLobby(self->lobby_, &jopt, self, &EosBridge::on_lobby_joined);
        EOS_LobbyDetails_Release(matched);
    }

    static void EOS_CALL on_lobby_joined(const EOS_Lobby_JoinLobbyCallbackInfo *info) {
        if (!EOS_EResult_IsOperationComplete(info->ResultCode)) return;
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (self->shutting_down_ || !self->active_ || self->is_host_) {
            if (info->ResultCode == EOS_EResult::EOS_Success && info->LobbyId && info->LobbyId[0])
                self->destroy_or_leave_async(info->LobbyId, false);
            return;
        }
        if (info->ResultCode == EOS_EResult::EOS_Lobby_TooManyPlayers) {
            self->emit_error(SPRB_ERR_FULL);
            self->leave_lobby();
            return;
        }
        if (info->ResultCode != EOS_EResult::EOS_Success || !info->LobbyId || !info->LobbyId[0]) {
            self->emit_error(SPRB_ERR_JOIN);
            self->leave_lobby();
            return;
        }
        self->lobby_id_ = info->LobbyId;
        self->publish_member_proof();
    }

    void publish_member_proof() {
        EOS_Lobby_UpdateLobbyModificationOptions mopt{};
        mopt.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
        mopt.LocalUserId = self_puid_;
        mopt.LobbyId = lobby_id_.c_str();
        EOS_HLobbyModification mod = nullptr;
        if (EOS_Lobby_UpdateLobbyModification(lobby_, &mopt, &mod) != EOS_EResult::EOS_Success || !mod) {
            emit_error(SPRB_ERR_JOIN);
            leave_lobby();
            return;
        }
        std::string proof = keys_.member_proof(lobby_id_, self_puid_str_);
        EOS_Lobby_AttributeData pd{};
        pd.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
        pd.Key = kProofAttr;
        pd.ValueType = EOS_EAttributeType::EOS_AT_STRING;
        pd.Value.AsUtf8 = proof.c_str();

        EOS_LobbyModification_AddMemberAttributeOptions aopt{};
        aopt.ApiVersion = EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
        aopt.Attribute = &pd;
        aopt.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;   // the host has to see it; good for this member and lobby only
        if (EOS_LobbyModification_AddMemberAttribute(mod, &aopt) != EOS_EResult::EOS_Success) {
            EOS_LobbyModification_Release(mod);
            emit_error(SPRB_ERR_NOT_ALLOWED);
            leave_lobby();
            return;
        }

        EOS_Lobby_UpdateLobbyOptions uopt{};
        uopt.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
        uopt.LobbyModificationHandle = mod;
        EOS_Lobby_UpdateLobby(lobby_, &uopt, this, &EosBridge::on_member_proof_sent);
        EOS_LobbyModification_Release(mod);
    }

    static void EOS_CALL on_member_proof_sent(const EOS_Lobby_UpdateLobbyCallbackInfo *info) {
        if (!EOS_EResult_IsOperationComplete(info->ResultCode)) return;
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (self->shutting_down_ || !self->active_ || self->is_host_) return;
        if (info->ResultCode != EOS_EResult::EOS_Success) {
            self->emit_error(SPRB_ERR_NOT_ALLOWED);
            self->leave_lobby();
            return;
        }
        self->sync_member();
    }

    // ---- Lobby inspection & reconciliation

    EOS_HLobbyDetails copy_details() const {
        if (lobby_id_.empty()) return nullptr;
        EOS_Lobby_CopyLobbyDetailsHandleOptions opt{};
        opt.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
        opt.LobbyId = lobby_id_.c_str();
        opt.LocalUserId = self_puid_;
        EOS_HLobbyDetails d = nullptr;
        if (EOS_Lobby_CopyLobbyDetailsHandle(lobby_, &opt, &d) != EOS_EResult::EOS_Success) return nullptr;
        return d;
    }

    bool collect_members(EOS_HLobbyDetails details, std::vector<PeerEntry> &members, std::string &owner_str) {
        EOS_LobbyDetails_GetLobbyOwnerOptions oopt{};
        oopt.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
        EOS_ProductUserId owner = EOS_LobbyDetails_GetLobbyOwner(details, &oopt);
        owner_str = puid_to_string(owner);
        if (owner_str.empty()) return false;

        EOS_LobbyDetails_GetMemberCountOptions mcopt{};
        mcopt.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
        uint32_t n = EOS_LobbyDetails_GetMemberCount(details, &mcopt);
        if (n == 0 || n > SPRB_SLOTS) return false;

        members.clear();
        for (uint32_t i = 0; i < n; ++i) {
            EOS_LobbyDetails_GetMemberByIndexOptions mi{};
            mi.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERBYINDEX_API_LATEST;
            mi.MemberIndex = i;
            EOS_ProductUserId mp = EOS_LobbyDetails_GetMemberByIndex(details, &mi);
            std::string ms = puid_to_string(mp);
            if (ms.empty()) return false;
            uint64_t h = puid_to_handle(ms);
            for (const auto &prev : members)
                if (prev.id == h) return false;
            members.push_back(PeerEntry{h, ms, mp});
        }
        return true;
    }

    bool member_has_valid_proof(EOS_HLobbyDetails details, const PeerEntry &m) const {
        if (m.id == self_id_) return true;
        EOS_LobbyDetails_CopyMemberAttributeByKeyOptions opt{};
        opt.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST;
        opt.TargetUserId = m.puid;
        opt.AttrKey = kProofAttr;
        EOS_Lobby_Attribute *attr = nullptr;
        if (EOS_LobbyDetails_CopyMemberAttributeByKey(details, &opt, &attr) != EOS_EResult::EOS_Success || !attr)
            return false;
        bool ok = attr->Data && attr->Data->ValueType == EOS_EAttributeType::EOS_AT_STRING && attr->Data->Value.AsUtf8 &&
                  const_time_eq(attr->Data->Value.AsUtf8, keys_.member_proof(lobby_id_, m.puid_str));
        EOS_Lobby_Attribute_Release(attr);
        return ok;
    }

    void refresh_roster_cache(const std::vector<PeerEntry> &members) {
        std::map<uint64_t, PeerEntry> next;
        for (const auto &m : members) next[m.id] = m;
        for (const auto &[id, entry] : roster_) {
            if (!next.count(id)) close_peer_p2p(entry.puid, id);
        }
        roster_ = std::move(next);
    }

    void reconcile_owner() {
        // Never mutate pending_map_ while an UpdateLobby call is already in flight.
        if (updating_lobby_) { dirty_reconcile_ = true; return; }

        EOS_HLobbyDetails d = copy_details();
        if (!d) {
            if (++host_miss_count_ >= 4 && ready_) {
                emit_simple(SPRB_LOBBY_GONE);
                leave_lobby();
            }
            return;
        }
        host_miss_count_ = 0;

        std::vector<PeerEntry> members;
        std::string cur_owner;
        if (!collect_members(d, members, cur_owner) || cur_owner != self_puid_str_) {
            EOS_LobbyDetails_Release(d);
            emit_simple(SPRB_LOBBY_GONE);
            leave_lobby();
            return;
        }
        refresh_roster_cache(members);

        auto now = std::chrono::steady_clock::now();
        std::vector<uint64_t> admitted;
        std::map<std::string, std::chrono::steady_clock::time_point> next_unproven;

        for (const auto &m : members) {
            if (removed_puids_.count(m.puid_str)) {   // by the host; EOS does not let it back in (begin_create_lobby)
                kick_member(m.puid);
            } else if (member_has_valid_proof(d, m)) {
                admitted.push_back(m.id);
            } else if (m.id != self_id_) {
                auto it = unproven_since_.find(m.puid_str);
                auto since = (it != unproven_since_.end()) ? it->second : now;
                const bool repeat_offender = kicked_puids_.count(m.puid_str) != 0;
                if (repeat_offender || now - since >= kProofTime) {
                    // Evict unproven occupants holding seats past kProofTime, and kick repeat offenders immediately.
                    if (kicked_puids_.size() < 256) kicked_puids_.insert(m.puid_str);
                    kick_member(m.puid);
                } else {
                    next_unproven[m.puid_str] = since;
                }
            }
        }
        unproven_since_ = std::move(next_unproven);
        EOS_LobbyDetails_Release(d);

        SlotMap next = map_;
        bool changed = false;
        for (int i = 0; i < SPRB_SLOTS; ++i) {
            if (!next.slots[i]) continue;
            if (std::find(admitted.begin(), admitted.end(), next.slots[i]) == admitted.end()) {
                next.slots[i] = 0;
                changed = true;
            }
        }
        for (uint64_t id : admitted) {
            if (next.find(id) >= 0) continue;
            int free_slot = -1;
            for (int i = 0; i < SPRB_SLOTS; ++i)
                if (!next.slots[i]) { free_slot = i; break; }
            if (free_slot >= 0) {
                next.slots[free_slot] = id;
                changed = true;
            }
        }
        if (changed) {
            next.epoch = map_.epoch + 1;
            pending_map_ = next;
            publish_owner_attributes(false);
        }
    }

    void sync_member() {
        auto reject = [&] {
            if (ready_) { emit_simple(SPRB_LOBBY_GONE); leave_lobby(); }
        };
        EOS_HLobbyDetails d = copy_details();
        if (!d) return reject();

        std::vector<PeerEntry> members;
        std::string cur_owner;
        if (!collect_members(d, members, cur_owner) || cur_owner != owner_puid_str_) {
            EOS_LobbyDetails_Release(d);
            return reject();
        }
        refresh_roster_cache(members);

        EOS_LobbyDetails_CopyAttributeByKeyOptions opt{};
        opt.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
        opt.AttrKey = kSlotsAttr;
        EOS_Lobby_Attribute *attr = nullptr;
        if (EOS_LobbyDetails_CopyAttributeByKey(d, &opt, &attr) != EOS_EResult::EOS_Success || !attr) {
            EOS_LobbyDetails_Release(d);
            return reject();
        }
        SlotMap next{};
        bool decoded = attr->Data && attr->Data->ValueType == EOS_EAttributeType::EOS_AT_STRING &&
                       SlotMap::decode(attr->Data->Value.AsUtf8, next);
        EOS_Lobby_Attribute_Release(attr);
        EOS_LobbyDetails_Release(d);

        // Still in the lobby but without its place: the host took this player out, and the kick itself is on the way.
        if (decoded && ready_ && next.epoch > map_.epoch && next.find(self_id_) < 0 && next.find(owner_id_) >= 0)
            return removed_by_host();
        if (!decoded || !next.valid(self_id_, owner_id_)) return reject();

        if (ready_) {
            if (next.epoch < map_.epoch) return reject();
            if (next.epoch == map_.epoch) {
                if (std::memcmp(next.slots, map_.slots, sizeof next.slots) != 0) return reject();
                // Unchanged epoch/slots while a peer's departure update is in flight — keep session;
                // peer_permitted() already blocks departed peers via roster_.
                return;
            }
            if (!next.slots_compatible(map_)) return reject();
        }

        // Verify all mapped IDs exist in the authenticated EOS roster (allow bounded 5 s grace for event ordering).
        bool all_in_roster = true;
        for (int i = 0; i < SPRB_SLOTS; ++i)
            if (next.slots[i] && !roster_.count(next.slots[i])) all_in_roster = false;
        if (!all_in_roster) {
            auto now = std::chrono::steady_clock::now();
            if (!missing_member_pending_) {
                missing_member_pending_ = true;
                missing_member_since_ = now;
                return;
            }
            if (now - missing_member_since_ < std::chrono::seconds(5)) return;
            return reject();
        }
        missing_member_pending_ = false;

        map_ = next;
        ready_ = true;
        for (auto &[id, r] : reasm_) r.clear();
        emit_state();
    }

    void removed_by_host() {
        emit_error(SPRB_ERR_REMOVED);
        leave_lobby();
    }

    static void EOS_CALL on_lobby_update(const EOS_Lobby_LobbyUpdateReceivedCallbackInfo *info) {
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (self->shutting_down_ || !self->active_ || !info->LobbyId || self->lobby_id_ != info->LobbyId) return;
        if (self->is_host_) self->reconcile_owner();
        else self->sync_member();
    }

    static void EOS_CALL on_member_update(const EOS_Lobby_LobbyMemberUpdateReceivedCallbackInfo *info) {
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (self->shutting_down_ || !self->active_ || !info->LobbyId || self->lobby_id_ != info->LobbyId) return;
        if (self->is_host_) self->reconcile_owner();
        else self->sync_member();
    }

    static void EOS_CALL on_member_status(const EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo *info) {
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (self->shutting_down_ || !self->active_ || !info->LobbyId || self->lobby_id_ != info->LobbyId) return;
        if (info->CurrentStatus == EOS_ELobbyMemberStatus::EOS_LMS_CLOSED) {
            self->emit_simple(SPRB_LOBBY_GONE);
            self->leave_lobby();
            return;
        }
        if (info->CurrentStatus == EOS_ELobbyMemberStatus::EOS_LMS_KICKED && !self->is_host_ &&
            puid_to_string(info->TargetUserId) == self->self_puid_str_)
            return self->removed_by_host();
        if (self->is_host_) self->reconcile_owner();
        else self->sync_member();
    }

    // ---- P2P session filter, fragmentation, send & receive

    // By name: the SDK does not promise the same handle for the same user.
    static bool same_user(EOS_ProductUserId a, EOS_ProductUserId b) {
        if (a == b) return true;
        const std::string s = puid_to_string(a);
        return !s.empty() && s == puid_to_string(b);
    }

    bool peer_permitted(uint64_t id, EOS_ProductUserId puid) const {
        if (!ready_ || !id || id == self_id_) return false;
        if (map_.find(id) < 0) return false;
        auto it = roster_.find(id);
        if (it == roster_.end() || !same_user(it->second.puid, puid)) return false;
        return std::find(allowed_.begin(), allowed_.end(), id) != allowed_.end();
    }

    void set_allowed(uint32_t epoch, const uint64_t *peers, uint32_t cnt) {
        if (!ready_ || epoch < allowed_epoch_ || epoch > map_.epoch) return;
        std::vector<uint64_t> next;
        for (uint32_t i = 0; i < cnt; ++i) {
            uint64_t id = peers[i];
            if (id && id != self_id_ && map_.find(id) >= 0 && roster_.count(id) &&
                std::find(next.begin(), next.end(), id) == next.end())
                next.push_back(id);
        }
        for (uint64_t old : allowed_) {
            if (std::find(next.begin(), next.end(), old) == next.end()) {
                auto it = roster_.find(old);
                if (it != roster_.end()) close_peer_p2p(it->second.puid, old);
            }
        }
        allowed_epoch_ = epoch;
        allowed_ = std::move(next);
    }

    void close_peer_p2p(EOS_ProductUserId puid, uint64_t id) {
        if (p2p_ && EOS_ProductUserId_IsValid(puid)) {
            EOS_P2P_SocketId sid{};
            sid.ApiVersion = EOS_P2P_SOCKETID_API_LATEST;
            std::snprintf(sid.SocketName, sizeof sid.SocketName, "%s", kSocketName);
            EOS_P2P_CloseConnectionOptions opt{};
            opt.ApiVersion = EOS_P2P_CLOSECONNECTION_API_LATEST;
            opt.LocalUserId = self_puid_;
            opt.RemoteUserId = puid;
            opt.SocketId = &sid;
            EOS_P2P_CloseConnection(p2p_, &opt);
        }
        frag_buckets_.erase(id);
        msg_buckets_.erase(id);
        reasm_.erase(id);
    }

    static void EOS_CALL on_conn_request(const EOS_P2P_OnIncomingConnectionRequestInfo *info) {
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (self->shutting_down_) return;
        if (!info->SocketId || std::strcmp(info->SocketId->SocketName, kSocketName) != 0) return;
        std::string ps = puid_to_string(info->RemoteUserId);
        if (ps.empty()) return;
        uint64_t id = puid_to_handle(ps);
        if (!self->peer_permitted(id, info->RemoteUserId)) return;
        if (!configure_relay_only(self->p2p_)) return;

        EOS_P2P_AcceptConnectionOptions opt{};
        opt.ApiVersion = EOS_P2P_ACCEPTCONNECTION_API_LATEST;
        opt.LocalUserId = self->self_puid_;
        opt.RemoteUserId = info->RemoteUserId;
        opt.SocketId = info->SocketId;
        EOS_P2P_AcceptConnection(self->p2p_, &opt);
    }

    static void EOS_CALL on_conn_closed(const EOS_P2P_OnRemoteConnectionClosedInfo *info) {
        auto *self = static_cast<EosBridge *>(info->ClientData);
        if (self->shutting_down_) return;
        std::string ps = puid_to_string(info->RemoteUserId);
        if (ps.empty()) return;
        uint64_t id = puid_to_handle(ps);
        if (self->ready_ && self->map_.find(id) >= 0) {
            uint8_t out[SPRB_FRAME_MAX];
            if (!self->q_.push_out(out, sprb_put_u64(out, SPRB_PEER_LOST, id), true)) self->stopping_ = true;
        }
    }

    void send_unreliable(uint64_t to, const uint8_t *data, size_t len) {
        auto it = roster_.find(to);
        if (it == roster_.end() || !peer_permitted(to, it->second.puid)) return;
        if (!len || len > SPRB_DATA_MAX) return;

        EOS_P2P_SocketId sid{};
        sid.ApiVersion = EOS_P2P_SOCKETID_API_LATEST;
        std::snprintf(sid.SocketName, sizeof sid.SocketName, "%s", kSocketName);

        uint32_t seq = ++tx_seq_;
        uint8_t count = static_cast<uint8_t>((len + kFragPayloadMax - 1) / kFragPayloadMax);
        uint8_t pkt[kFragHeader + kFragPayloadMax];
        for (uint8_t idx = 0; idx < count; ++idx) {
            size_t off = size_t(idx) * kFragPayloadMax;
            size_t chunk = std::min(kFragPayloadMax, len - off);
            sprb_w32(pkt, kFragMagic);
            sprb_w32(pkt + 4, map_.epoch);
            sprb_w32(pkt + 8, seq);
            sprb_w16(pkt + 12, static_cast<uint16_t>(len));
            pkt[14] = idx;
            pkt[15] = count;
            std::memcpy(pkt + kFragHeader, data + off, chunk);

            EOS_P2P_SendPacketOptions opt{};
            opt.ApiVersion = EOS_P2P_SENDPACKET_API_LATEST;
            opt.LocalUserId = self_puid_;
            opt.RemoteUserId = it->second.puid;
            opt.SocketId = &sid;
            opt.Channel = kChannel;
            opt.DataLengthBytes = static_cast<uint32_t>(kFragHeader + chunk);
            opt.Data = pkt;
            opt.bAllowDelayedDelivery = EOS_TRUE;
            opt.Reliability = EOS_EPacketReliability::EOS_PR_UnreliableUnordered;
            EOS_P2P_SendPacket(p2p_, &opt);
        }
    }

    void pump_p2p() {
        auto now = std::chrono::steady_clock::now();
        uint8_t buf[EOS_P2P_MAX_PACKET_SIZE];
        for (int i = 0; i < 256; ++i) {
            EOS_P2P_ReceivePacketOptions opt{};
            opt.ApiVersion = EOS_P2P_RECEIVEPACKET_API_LATEST;
            opt.LocalUserId = self_puid_;
            opt.MaxDataSizeBytes = sizeof buf;
            opt.RequestedChannel = &kChannel;

            EOS_ProductUserId sender = nullptr;
            EOS_P2P_SocketId sid{};
            uint8_t ch = 0;
            uint32_t written = 0;
            EOS_EResult r = EOS_P2P_ReceivePacket(p2p_, &opt, &sender, &sid, &ch, buf, &written);
            if (r == EOS_EResult::EOS_NotFound) break;
            if (r != EOS_EResult::EOS_Success) break;
            if (ch != kChannel || std::strcmp(sid.SocketName, kSocketName) != 0) continue;

            std::string ps = puid_to_string(sender);
            if (ps.empty()) continue;
            uint64_t from = puid_to_handle(ps);
            if (!peer_permitted(from, sender)) continue;

            // Charge per-peer fragment bucket BEFORE reassembly so incomplete-fragment floods cannot starve peers.
            auto &fb = frag_buckets_.try_emplace(from, 1500.0, 480.0).first->second;
            if (!fb.take(now)) continue;

            std::vector<uint8_t> complete;
            if (!reasm_[from].accept(map_.epoch, buf, written, now, complete)) continue;

            auto &mb = msg_buckets_.try_emplace(from, 300.0, 96.0).first->second;
            if (!mb.take(now)) continue;

            uint8_t out[SPRB_FRAME_MAX];
            uint32_t flen = sprb_put_data(out, SPRB_RECV_MSG, from, complete.data(),
                                          static_cast<uint32_t>(complete.size()));
            q_.push_out(out, flen, false);
        }
    }

    void leave_lobby() {
        if (search_) {
            EOS_LobbySearch_Release(search_);
            search_ = nullptr;
        }
        for (const auto &[id, entry] : roster_) close_peer_p2p(entry.puid, id);
        roster_.clear();
        allowed_.clear();
        frag_buckets_.clear();
        msg_buckets_.clear();
        reasm_.clear();
        unproven_since_.clear();
        kicked_puids_.clear();
        removed_puids_.clear();
        if (!lobby_id_.empty()) {
            destroy_or_leave_async(lobby_id_.c_str(), is_host_);
        }
        lobby_id_.clear();
        secure_wipe_string(room_code_);
        keys_.wipe();
        owner_puid_str_.clear();
        owner_id_ = 0;
        map_ = SlotMap{};
        pending_map_ = SlotMap{};
        ready_ = false;
        active_ = false;
        updating_lobby_ = false;
        dirty_reconcile_ = false;
        missing_member_pending_ = false;
        host_miss_count_ = 0;
        allowed_epoch_ = 0;
    }

    PipeQueues &q_;
    EOS_HPlatform plat_;
    std::string deployment_;
    EOS_HConnect connect_;
    EOS_HLobby lobby_;
    EOS_HP2P p2p_;

    bool hello_seen_ = false;
    bool logged_in_ = false;
    bool active_ = false;
    bool ready_ = false;
    bool is_host_ = false;
    bool updating_lobby_ = false;
    bool dirty_reconcile_ = false;
    bool stopping_ = false;
    bool shutting_down_ = false;
    bool missing_member_pending_ = false;
    int host_miss_count_ = 0;
    int closing_lobby_ = 0;

    std::string display_name_;
    EOS_ProductUserId self_puid_ = nullptr;
    std::string self_puid_str_;
    uint64_t self_id_ = 0;

    std::string lobby_id_;
    std::string room_code_;
    RoomKeys keys_{};
    std::string owner_puid_str_;
    uint64_t owner_id_ = 0;

    SlotMap map_{};
    SlotMap pending_map_{};
    uint32_t allowed_epoch_ = 0;
    uint32_t tx_seq_ = 0;

    std::map<uint64_t, PeerEntry> roster_;
    std::vector<uint64_t> allowed_;
    std::map<uint64_t, TokenBucket> frag_buckets_;
    std::map<uint64_t, TokenBucket> msg_buckets_;
    std::map<uint64_t, PeerReasm> reasm_;
    std::map<std::string, std::chrono::steady_clock::time_point> unproven_since_;
    std::unordered_set<std::string> kicked_puids_;    // never proved that they know the room code
    std::unordered_set<std::string> removed_puids_;   // by the host, while the room is open
    EOS_HLobbySearch search_ = nullptr;

    EOS_NotificationId auth_exp_notif_ = EOS_INVALID_NOTIFICATIONID;
    EOS_NotificationId lobby_upd_notif_ = EOS_INVALID_NOTIFICATIONID;
    EOS_NotificationId member_upd_notif_ = EOS_INVALID_NOTIFICATIONID;
    EOS_NotificationId member_st_notif_ = EOS_INVALID_NOTIFICATIONID;
    EOS_NotificationId conn_req_notif_ = EOS_INVALID_NOTIFICATIONID;
    EOS_NotificationId conn_cls_notif_ = EOS_INVALID_NOTIFICATIONID;

    std::chrono::steady_clock::time_point last_heartbeat_ = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point last_reconcile_ = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point missing_member_since_{};
};
#endif   // SPR_EOS_UNIT_TEST

} // namespace

#ifndef SPR_EOS_UNIT_TEST
int main(int argc, char **argv) {
    if (argc != 2 || std::strcmp(argv[1], SPRB_ARGUMENT) != 0) return 2;
    if (!setup_private_pipes()) return 3;
    if (!chdir_to_exe_dir()) return 4;
#ifdef _WIN32
    timeBeginPeriod(1);
#endif

    PipeQueues queues;

    std::thread reader([&] {
        uint8_t buf[2 * SPRB_FRAME_MAX];
        size_t have = 0;
        for (;;) {
            long n = read_pipe(buf + have, sizeof buf - have);
            if (n <= 0 || static_cast<size_t>(n) > sizeof buf - have) break;
            have += static_cast<size_t>(n);
            size_t at = 0;
            bool saw_code = false;
            SprbFrame f{};
            int r = 0;
            while ((r = sprb_next(buf + at, have - at, 0, &f)) > 0) {
                const bool is_data = f.type == SPRB_SEND_UNRELIABLE;
                if (f.type == SPRB_JOIN_CODE) saw_code = true;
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
            if (at) {
                if (saw_code) secure_zero_mem(buf, at);
                std::memmove(buf, buf + at, have - at);
                if (saw_code) secure_zero_mem(buf + (have - at), at);
                have -= at;
            }
        }
        secure_zero_mem(buf, sizeof buf);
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
            secure_zero_mem(frame.data(), frame.size());
            lk.lock();
            if (!ok) { queues.out_failed = true; break; }
        }
        for (auto &f : queues.out_q) secure_zero_mem(f.data(), f.size());
        queues.out_q.clear();
    });

    auto send_err = [&](uint32_t code) {
        uint8_t out[SPRB_FRAME_MAX];
        queues.push_out(out, sprb_put_error(out, code), true);
    };

    EosConfig cfg;
    bool eos_inited = false;
    EOS_HPlatform plat = nullptr;

    if (!load_config(cfg)) {
        send_err(SPRB_ERR_BAD_CONFIG);
    } else {
        EOS_InitializeOptions iopt{};
        iopt.ApiVersion = EOS_INITIALIZE_API_LATEST;
        iopt.ProductName = cfg.product_name.c_str();
        iopt.ProductVersion = cfg.product_version.c_str();
        if (EOS_Initialize(&iopt) != EOS_EResult::EOS_Success) {
            send_err(SPRB_ERR_NO_EOS);
        } else {
            eos_inited = true;
            EOS_Platform_Options popt{};
            popt.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
            popt.ProductId = cfg.product_id.c_str();
            popt.SandboxId = cfg.sandbox_id.c_str();
            popt.DeploymentId = cfg.deployment_id.c_str();
            popt.ClientCredentials.ClientId = cfg.client_id.c_str();
            popt.ClientCredentials.ClientSecret = cfg.client_secret.c_str();
            popt.EncryptionKey = cfg.encryption_key.empty() ? nullptr : cfg.encryption_key.c_str();
            popt.Flags = EOS_PF_DISABLE_OVERLAY | EOS_PF_DISABLE_SOCIAL_OVERLAY;
            plat = EOS_Platform_Create(&popt);
            if (!plat) send_err(SPRB_ERR_NO_EOS);
        }
    }

    if (plat) {
        EosBridge bridge(queues, plat, cfg.deployment_id);
        bridge.start_login();
        while (!bridge.stopping() && !queues.output_failed()) {
            EOS_Platform_Tick(plat);
            for (int i = 0; i < 32; ++i) {
                FrameMsg m;
                int r = queues.pop_in(m);
                if (r < 0) { bridge.stop(); break; }
                if (r == 0) break;
                if (!bridge.handle_command(m)) {
                    if (m.type == SPRB_JOIN_CODE && !m.body.empty()) secure_zero_mem(m.body.data(), m.body.size());
                    if (!bridge.stopping()) { bridge.emit_error(SPRB_ERR_PROTOCOL); bridge.stop(); }
                    break;
                }
                if (m.type == SPRB_JOIN_CODE && !m.body.empty()) secure_zero_mem(m.body.data(), m.body.size());
            }
            if (bridge.stopping() || queues.output_failed()) break;
            bridge.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        bridge.shutdown_eos();
        EOS_Platform_Release(plat);
    }

    if (eos_inited) EOS_Shutdown();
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
    std::_Exit(0);
}
#endif   // SPR_EOS_UNIT_TEST
