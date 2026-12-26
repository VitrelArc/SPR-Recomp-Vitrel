// AMD's FidelityFX DLLs (vk_ffx_api.h). AMD's headers are in third_party/fidelityfx (MIT); the DLLs are not part of this
// project.
#ifdef _WIN32
#include "vk_ffx_api.h"

#include <stdio.h>

#include "host.h"
#include "platform/platform.h"

// By full path only, never from the current folder or PATH. What the DLL imports may come from its own folder or Windows.
static HMODULE load_dll(const wchar_t *file, const char *tag) {
    wchar_t dir[MAX_PATH], path[MAX_PATH + 64];
    DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
    wchar_t *end = n && n < MAX_PATH ? wcsrchr(dir, L'\\') : NULL;
    if (!end) return NULL;
    *end = 0;
    _snwprintf(path, MAX_PATH + 64, L"%ls\\fsr\\%ls", dir, file);
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        rt_log("%s: %ls is not in the folder \"fsr\" next to the program", tag, file);
        return NULL;
    }
    HMODULE dll = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll)
        rt_log("%s: %ls could not be loaded (Windows error %lu; 126: a DLL it needs is missing, for AMD's that is the "
               "Visual C++ runtime)", tag, file, GetLastError());
    return dll;
}

const FfxApi *vk_ffx_api(const wchar_t *effect, const char *tag) {
    static PlatMutex lock = PLAT_MUTEX_INIT;
    static FfxApi a;
    static int ok;
    plat_mutex_lock(&lock);
    // The loader takes the effect's DLL that is loaded already, so that one goes first.
    HMODULE dll = load_dll(effect, tag) ? load_dll(L"amd_fidelityfx_loader_vk.dll", tag) : NULL;
    if (dll && !ok) {
        a.create = (PfnFfxCreateContext)(void *)GetProcAddress(dll, "ffxCreateContext");
        a.destroy = (PfnFfxDestroyContext)(void *)GetProcAddress(dll, "ffxDestroyContext");
        a.configure = (PfnFfxConfigure)(void *)GetProcAddress(dll, "ffxConfigure");
        a.query = (PfnFfxQuery)(void *)GetProcAddress(dll, "ffxQuery");
        a.dispatch = (PfnFfxDispatch)(void *)GetProcAddress(dll, "ffxDispatch");
        ok = a.create && a.destroy && a.configure && a.query && a.dispatch;
        if (!ok) rt_log("%s: amd_fidelityfx_loader_vk.dll lacks the functions this program calls", tag);
    }
    int have = dll && ok;
    plat_mutex_unlock(&lock);
    return have ? &a : NULL;
}

int vk_ffx_versions(const FfxApi *a, VkCtx *c, uint64_t type, uint64_t id[5], char name[5][32]) {
    VkDeviceContext dev = {c->device, c->phys, vkGetDeviceProcAddr};
    uint64_t count = 0, ids[16];
    const char *vname[16];
    struct ffxQueryDescGetVersions q = {.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS, .createDescType = type,
                                        .device = &dev, .outputCount = &count};
    ffxReturnCode_t r = a->query(NULL, &q.header);   // the first call asks for the number
    if (count > 16) count = 16;
    q.versionIds = ids, q.versionNames = vname;
    if (r == FFX_API_RETURN_OK && count) r = a->query(NULL, &q.header);
    if (r != FFX_API_RETURN_OK) count = 0;
    for (uint64_t i = 0; i < count; i++) {
        int v = vname[i] && vname[i][1] == '.' ? vname[i][0] - '0' : 0;
        if ((v != 3 && v != 4) || id[v]) continue;   // the newest comes first
        id[v] = ids[i];
        snprintf(name[v], 32, "%s", vname[i]);
    }
    return id[3] || id[4];
}
#else
typedef int vk_ffx_api_is_windows_only;
#endif
