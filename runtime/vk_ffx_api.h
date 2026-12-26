#pragma once
// AMD's FidelityFX DLLs, shared by the frame generation (vk_ffx.c) and the upscaler (vk_ffx_upscale.c). They are AMD's and
// the user's to put into the folder "fsr" next to the executable: the loader and one DLL per effect. Windows only.
// Any thread may ask; the answer stays for the session.
#include "vk.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunknown-pragmas"   // AMD's own warning pragmas, for other compilers
#include "third_party/fidelityfx/api/include/vk/ffx_api_vk.h"
#pragma clang diagnostic pop

typedef struct {
    PfnFfxCreateContext create;
    PfnFfxDestroyContext destroy;
    PfnFfxConfigure configure;
    PfnFfxQuery query;
    PfnFfxDispatch dispatch;
} FfxApi;

// The calls, with the effect's own DLL (its file name) loaded. NULL when a file is missing or does not load; the reason is
// logged with tag in front.
const FfxApi *vk_ffx_api(const wchar_t *effect, const char *tag);

// The versions an effect's DLL has for this GPU: id[v] and name[v] for v = 3 and 4, 0 where there is none (4 is listed only
// where it runs). type: the effect's create description. Returns 1 when there is any.
int vk_ffx_versions(const FfxApi *a, VkCtx *c, uint64_t type, uint64_t id[5], char name[5][32]);

// img in GENERAL, which is AMD's "unordered access": its code moves the image out of that layout and back
static inline struct FfxApiResource vk_ffx_image(VkImage img, uint32_t format, uint32_t w, uint32_t h, uint32_t usage) {
    return (struct FfxApiResource){.resource = (void *)img, .state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS,
                                   .description = {.type = FFX_API_RESOURCE_TYPE_TEXTURE2D, .format = format, .width = w,
                                                   .height = h, .depth = 1, .mipCount = 1, .usage = usage}};
}
