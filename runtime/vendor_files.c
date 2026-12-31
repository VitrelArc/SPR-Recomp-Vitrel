// The download of AMD's and NVIDIA's files (vendor_files.h). They come from the makers' own public repositories, in one
// fixed version each, over HTTPS. A file is written under another name first and takes its place only when its size and
// SHA-256 are the ones below, so that a cut, changed or replaced download never gets loaded. Files that are already there
// are left alone, whatever they are. The requests carry nothing about the user or the game.
#include "vendor_files.h"

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>
#include <winhttp.h>

#include "host.h"
#include "platform/platform.h"

#define AMD_AT L"/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/v2.4.0/Kits/FidelityFX/signedbin/"
#define NVIDIA_AT L"/NVIDIA/DLSS/v310.9.16/lib/Windows_x86_64/rel/"
#define HOST L"raw.githubusercontent.com"

typedef struct { int vendor; const wchar_t *at, *name, *folder; uint32_t size; uint8_t sha[32]; } VendorFile;

static const VendorFile files[] = {
    // FSR SDK 2.4.0
    {VENDOR_AMD, AMD_AT, L"amd_fidelityfx_loader_vk.dll", L"fsr\\", 39184, {
        0x38, 0xa5, 0x6a, 0x01, 0xfb, 0x35, 0x65, 0xc0, 0x75, 0x7d, 0x9f, 0x5c, 0x1e, 0x4e, 0x69, 0xde,
        0x4b, 0x65, 0xe5, 0xf2, 0xe5, 0x76, 0x9b, 0x32, 0x3b, 0x20, 0x0d, 0xc1, 0xf1, 0x42, 0xba, 0xb9}},
    {VENDOR_AMD, AMD_AT, L"amd_fidelityfx_upscaler_vk.dll", L"fsr\\", 36135696, {
        0x4a, 0x7e, 0x89, 0x5a, 0xf6, 0xe0, 0xb6, 0x15, 0xd4, 0x0a, 0x84, 0xd5, 0x9e, 0xb8, 0xc2, 0xb1,
        0x05, 0x4a, 0xd9, 0x1c, 0xdd, 0x0c, 0x73, 0x95, 0x67, 0x94, 0x02, 0x70, 0xd5, 0x1b, 0xda, 0xb7}},
    {VENDOR_AMD, AMD_AT, L"amd_fidelityfx_framegeneration_vk.dll", L"fsr\\", 36806928, {
        0xd0, 0x02, 0xda, 0xbf, 0xf8, 0xc5, 0xe7, 0x1e, 0xaa, 0x71, 0x5f, 0xc9, 0x94, 0x38, 0xcd, 0x4d,
        0xc8, 0x12, 0x30, 0x26, 0x2a, 0x78, 0x97, 0xb1, 0x6b, 0xc4, 0x02, 0xef, 0xec, 0x34, 0x98, 0xb4}},
    // DLSS SDK 310.9.16
    {VENDOR_NVIDIA, NVIDIA_AT, L"nvngx_dlss.dll", L"", 58956912, {
        0xd0, 0x0b, 0x5b, 0x0a, 0xb2, 0x9c, 0x3c, 0xa1, 0x01, 0xb7, 0x0c, 0x3a, 0x5e, 0xcb, 0x3a, 0x01,
        0xb7, 0xef, 0x33, 0x76, 0x6a, 0x33, 0x83, 0xa2, 0x8a, 0x18, 0x62, 0x30, 0x83, 0xe6, 0x12, 0x3e}},
};
enum { FILES = sizeof files / sizeof *files, PATH = MAX_PATH + 96 };

static struct {
    int busy, cancel, vendor;   // busy: the thread runs. All atomic.
    uint32_t got, all;          // bytes of this download
    unsigned gen;
    int failed[VENDOR_COUNT];
    char why[160];              // written by the thread before failed is set
} V;

static void open_licence(void *url) { ShellExecuteW(NULL, L"open", url, NULL, NULL, SW_SHOWNORMAL); }

void vendor_files_open_licence(int vendor) {
    static wchar_t amd[] = L"https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/v2.4.0/docs/license.md";
    static wchar_t nvidia[] = L"https://github.com/NVIDIA/DLSS/blob/v310.9.16/LICENSE.txt";
    // the shell can take a while to answer: not on the caller's thread (the present path)
    plat_thread_spawn(open_licence, vendor == VENDOR_AMD ? amd : nvidia, "licence", 0);
}

unsigned vendor_files_generation(void) { return __atomic_load_n(&V.gen, __ATOMIC_ACQUIRE); }
const char *vendor_files_error(void) { return V.why; }

// The program's folder with what is appended to it; 0 when that is too long.
static int place(wchar_t out[PATH], const VendorFile *f, const wchar_t *end) {
    wchar_t dir[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
    wchar_t *cut = n && n < MAX_PATH ? wcsrchr(dir, L'\\') : NULL;
    if (!cut) return 0;
    cut[1] = 0;
    int k = f ? _snwprintf(out, PATH, L"%ls%ls%ls%ls", dir, f->folder, f->name, end) : _snwprintf(out, PATH, L"%ls%ls", dir, end);
    return k > 0 && k < PATH;
}

static int here(const VendorFile *f) {
    wchar_t p[PATH];
    return place(p, f, L"") && GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

int vendor_files_state(int vendor, int *percent) {
    static uint64_t looked;
    static int all_here[VENDOR_COUNT];
    if (__atomic_load_n(&V.busy, __ATOMIC_ACQUIRE)) {
        if (V.vendor == vendor) {
            uint32_t got = __atomic_load_n(&V.got, __ATOMIC_RELAXED), all = __atomic_load_n(&V.all, __ATOMIC_RELAXED);
            if (percent) *percent = all ? (int)(100ull * got / all) : 0;
            return VENDOR_LOADING;
        }
    }
    uint64_t now = plat_now_ns();
    static unsigned gen;
    if (!looked || now - looked > 1000000000ull || gen != vendor_files_generation()) {
        looked = now, gen = vendor_files_generation();
        for (int v = 0; v < VENDOR_COUNT; v++) all_here[v] = 1;
        for (int i = 0; i < FILES; i++) all_here[files[i].vendor] &= here(&files[i]);
    }
    return all_here[vendor] ? VENDOR_HERE : __atomic_load_n(&V.failed[vendor], __ATOMIC_ACQUIRE) ? VENDOR_FAILED : VENDOR_NONE;
}

// ---- the thread

// WinHTTP is loaded when it is needed for the first time: a game that never downloads never has it in its process.
#define HTTP(X) X(WinHttpOpen) X(WinHttpSetTimeouts) X(WinHttpSetOption) X(WinHttpConnect) X(WinHttpOpenRequest) \
    X(WinHttpSendRequest) X(WinHttpReceiveResponse) X(WinHttpQueryHeaders) X(WinHttpReadData) X(WinHttpCloseHandle)
static struct {
#define X(f) __typeof__(&f) f;
    HTTP(X)
#undef X
} H;

static int http_load(void) {
    HMODULE m = LoadLibraryExW(L"winhttp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) return 0;
#define X(f) if (!(H.f = (__typeof__(H.f))(void *)GetProcAddress(m, #f))) return 0;
    HTTP(X)
#undef X
    return 1;
}

static int stop(void) { return __atomic_load_n(&V.cancel, __ATOMIC_RELAXED); }

static int fail(const char *what, unsigned long code) {
    if (code) snprintf(V.why, sizeof V.why, "%s (%lu)", what, code);
    else snprintf(V.why, sizeof V.why, "%s", what);
    return 0;
}

// The body of one request into out, hashed on the way.
static int receive(HINTERNET req, HANDLE out, const VendorFile *f) {
    static uint8_t buf[1 << 16];
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE sha = NULL;
    uint8_t is[32];
    uint32_t got = 0;
    int ok = 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) < 0 || BCryptCreateHash(alg, &sha, NULL, 0, NULL, 0, 0) < 0) {
        fail("Windows has no SHA-256", 0);
        goto done;
    }
    for (;;) {
        DWORD n = 0, put = 0;
        if (stop()) { fail("cancelled", 0); goto done; }
        if (!H.WinHttpReadData(req, buf, sizeof buf, &n)) { fail("the connection broke", GetLastError()); goto done; }
        if (!n) break;
        if (n > f->size - got) { fail("the file is larger than it should be", 0); goto done; }
        if (!WriteFile(out, buf, n, &put, NULL) || put != n) { fail("the file could not be written", GetLastError()); goto done; }
        if (BCryptHashData(sha, buf, n, 0) < 0) { fail("Windows could not hash the file", 0); goto done; }
        got += n;
        __atomic_add_fetch(&V.got, n, __ATOMIC_RELAXED);
    }
    if (got != f->size) fail("the download was cut off", 0);
    else if (BCryptFinishHash(sha, is, sizeof is, 0) < 0 || memcmp(is, f->sha, sizeof is)) fail("the file is not the one it should be (SHA-256)", 0);
    else ok = 1;
done:
    if (sha) BCryptDestroyHash(sha);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

static int fetch(HINTERNET con, const VendorFile *f) {
    wchar_t url[512], part[PATH], end[PATH];
    if (!place(part, f, L".part") || !place(end, f, L"")) return fail("the program's folder has too long a path", 0);
    _snwprintf(url, 512, L"%ls%ls", f->at, f->name);
    HINTERNET req = H.WinHttpOpenRequest(con, L"GET", url, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) return fail("the request could not be made", GetLastError());
    DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER, off = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    DWORD status = 0, n = sizeof status;
    int ok = 0;
    if (!H.WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof never) ||
        !H.WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off) ||
        !H.WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !H.WinHttpReceiveResponse(req, NULL))
        fail("no connection to " "raw.githubusercontent.com", GetLastError());
    else if (!H.WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status,
                                    &n, WINHTTP_NO_HEADER_INDEX) || status != 200)
        fail("the server refused the file, HTTP status", status);
    else {
        HANDLE out = CreateFileW(part, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (out == INVALID_HANDLE_VALUE) fail("the file could not be made, is the folder read-only?", GetLastError());
        else {
            ok = receive(req, out, f);
            if (ok && !FlushFileBuffers(out)) ok = fail("the file could not be written", GetLastError());
            CloseHandle(out);
            // Without REPLACE_EXISTING: a file somebody put there meanwhile stays
            if (ok && !MoveFileExW(part, end, MOVEFILE_WRITE_THROUGH)) ok = fail("the file could not be put in place", GetLastError());
            if (!ok) DeleteFileW(part);
        }
    }
    H.WinHttpCloseHandle(req);
    return ok;
}

static void worker(void *arg) {
    (void)arg;
    const int v = V.vendor;
    const char *who = v == VENDOR_AMD ? "AMD" : "NVIDIA";
    uint64_t t0 = plat_now_ns();
    int ok = 1;
    wchar_t dir[PATH];
    HINTERNET ses = NULL, con = NULL;
    rt_log("download: %s's files from raw.githubusercontent.com, asked for in the menu", who);
    if (!http_load()) ok = fail("Windows has no WinHTTP", GetLastError());
    if (ok && v == VENDOR_AMD && place(dir, NULL, L"fsr")) CreateDirectoryW(dir, NULL);
    if (ok && (!(ses = H.WinHttpOpen(NULL, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)) ||
               !H.WinHttpSetTimeouts(ses, 10000, 10000, 15000, 15000) ||
               !(con = H.WinHttpConnect(ses, HOST, INTERNET_DEFAULT_HTTPS_PORT, 0))))
        ok = fail("no connection could be set up", GetLastError());
    for (int i = 0; i < FILES && ok; i++)
        if (files[i].vendor == v && !here(&files[i])) ok = fetch(con, &files[i]);
    if (con) H.WinHttpCloseHandle(con);
    if (ses) H.WinHttpCloseHandle(ses);
    if (ok) rt_log("download: %s's files are in place (%.1f s)", who, (double)(plat_now_ns() - t0) / 1e9);
    else rt_log("download: %s's files: %s", who, V.why);
    __atomic_store_n(&V.failed[v], !ok && !stop(), __ATOMIC_RELEASE);
    if (ok) __atomic_add_fetch(&V.gen, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&V.busy, 0, __ATOMIC_RELEASE);
}

int vendor_files_start(int vendor) {
    if (vendor < 0 || vendor >= VENDOR_COUNT || __atomic_exchange_n(&V.busy, 1, __ATOMIC_ACQ_REL)) return 0;
    uint32_t all = 0;
    for (int i = 0; i < FILES; i++)
        if (files[i].vendor == vendor && !here(&files[i])) all += files[i].size;
    V.vendor = vendor, V.why[0] = 0;
    V.cancel = 0, V.got = 0, V.all = all;
    __atomic_store_n(&V.failed[vendor], 0, __ATOMIC_RELEASE);
    if (plat_thread_spawn(worker, NULL, "vendor files", 0)) return 1;
    __atomic_store_n(&V.busy, 0, __ATOMIC_RELEASE);
    return 0;
}

void vendor_files_cancel(void) { __atomic_store_n(&V.cancel, 1, __ATOMIC_RELAXED); }

#else   // the makers offer these files for Windows only

int vendor_files_state(int vendor, int *percent) { return (void)vendor, (void)percent, VENDOR_NONE; }
int vendor_files_start(int vendor) { return (void)vendor, 0; }
void vendor_files_cancel(void) {}
const char *vendor_files_error(void) { return ""; }
void vendor_files_open_licence(int vendor) { (void)vendor; }
unsigned vendor_files_generation(void) { return 0; }
#endif
