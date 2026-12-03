// lh_ffx - replacement for amd_fidelityfx_loader_xbox.dll (AMD FidelityFX API, the FSR upscaler).
//
// The FidelityFX API is public (GPUOpen "ffx-api"): five functions, each returning an
// ffxReturnCode_t where 0 means success. Signatures (ffx_api.h):
//   ffxReturnCode_t ffxCreateContext(ffxContext* context, ffxCreateContextDescHeader* desc, const ffxAllocationCallbacks* memCb);
//   ffxReturnCode_t ffxDestroyContext(ffxContext* context, const ffxAllocationCallbacks* memCb);
//   ffxReturnCode_t ffxQuery(ffxContext* context, ffxQueryDescHeader* desc);
//   ffxReturnCode_t ffxDispatch(ffxContext* context, const ffxDispatchDescHeader* desc);
//
// For now Lockhart reports "no provider", the documented answer when no upscaler
// implementation is available; the game then runs without FSR. Once the D3D12 layer exists,
// this will forward to AMD's PC DLL (amd_fidelityfx_dx12.dll), which has the same API.
#include "stub_runtime.h"

namespace {
constexpr uint32_t FFX_API_RETURN_ERROR = 1;
constexpr uint32_t FFX_API_RETURN_NO_PROVIDER = 4;
}  // namespace

LH_EXPORT(lh_ffxCreateContext, "ffxCreateContext")
extern "C" uint32_t lh_ffxCreateContext(void** context, const void* desc, const void*) {
    if (context) *context = nullptr;
    static volatile LONG logged = 0;
    if (InterlockedIncrement(&logged) <= 5)
        lh::log("FidelityFX: ffxCreateContext(desc type 0x%llx) -> no provider (upscaler not available yet)",
                desc ? (unsigned long long)*(const uint64_t*)desc : 0ull);
    return FFX_API_RETURN_NO_PROVIDER;
}

LH_EXPORT(lh_ffxDestroyContext, "ffxDestroyContext")
extern "C" uint32_t lh_ffxDestroyContext(void** context, const void*) {
    if (context) *context = nullptr;
    return 0;  // destroying nothing is fine
}

// ffxQuery answers the upscaler's arithmetic queries itself: they need no provider, and the game
// relies on them. Its upscaler object (vtable game+0x6300b50) asks the jitter phase count
// (type 0x10004 { header; renderWidth @0x10; displayWidth @0x14; int32* out @0x18 }) into its +0x10c
// and later takes frame % phaseCount (game+0x28f03e8): with "no provider" the count stayed 0 and
// a Series S run - which upscales its 1080p picture - died on a divide by zero while loading.
// Formulas and layouts of AMD's FidelityFX SDK (MIT; ffx_upscale.h, ffxFsr3GetJitterPhaseCount,
// ffxFsr3GetJitterOffset, the quality-mode ratios).
namespace {
constexpr uint64_t kQueryUpscaleRatio = 0x00010002, kQueryRenderResolution = 0x00010003, kQueryJitterPhaseCount = 0x00010004,
                   kQueryJitterOffset = 0x00010005;
float quality_ratio(uint32_t mode) {
    switch (mode) {
        case 0: return 1.0f;   // native AA
        case 1: return 1.5f;   // quality
        case 2: return 1.7f;   // balanced
        case 3: return 2.0f;   // performance
        case 4: return 3.0f;   // ultra performance
        default: return 0.0f;
    }
}
float halton(int32_t index, int32_t base) {
    float f = 1.0f, result = 0.0f;
    for (int32_t i = index; i > 0;) {
        f /= (float)base;
        result += f * (float)(i % base);
        i = i / base;
    }
    return result;
}
}  // namespace

LH_EXPORT(lh_ffxQuery, "ffxQuery")
extern "C" uint32_t lh_ffxQuery(void**, void* desc) {
    if (!desc) return FFX_API_RETURN_ERROR;
    uint8_t* q = (uint8_t*)desc;
    const uint64_t type = *(const uint64_t*)q;
    static volatile LONG logged = 0;
    const bool log = InterlockedIncrement(&logged) <= 8;
    switch (type) {
        case kQueryJitterPhaseCount: {
            const uint32_t render = *(const uint32_t*)(q + 0x10), display = *(const uint32_t*)(q + 0x14);
            int32_t* out = *(int32_t**)(q + 0x18);
            const float ratio = render ? (float)display / (float)render : 1.0f;
            int32_t n = (int32_t)(8.0f * ratio * ratio);
            if (n < 1) n = 1;
            if (out) *out = n;
            if (log) lh::log("FidelityFX: jitter phase count for %u -> %u wide: %d", render, display, n);
            return 0;
        }
        case kQueryJitterOffset: {
            const int32_t index = *(const int32_t*)(q + 0x10), count = *(const int32_t*)(q + 0x14);
            float* x = *(float**)(q + 0x18);
            float* y = *(float**)(q + 0x20);
            const int32_t base = 1 + (count > 0 ? ((index % count) + count) % count : 0);
            if (x) *x = halton(base, 2) - 0.5f;
            if (y) *y = halton(base, 3) - 0.5f;
            return 0;
        }
        case kQueryUpscaleRatio: {
            const float r = quality_ratio(*(const uint32_t*)(q + 0x10));
            float* out = *(float**)(q + 0x18);
            if (!r) return FFX_API_RETURN_ERROR;
            if (out) *out = r;
            return 0;
        }
        case kQueryRenderResolution: {
            const uint32_t w = *(const uint32_t*)(q + 0x10), h = *(const uint32_t*)(q + 0x14);
            const float r = quality_ratio(*(const uint32_t*)(q + 0x18));
            uint32_t* ow = *(uint32_t**)(q + 0x20);
            uint32_t* oh = *(uint32_t**)(q + 0x28);
            if (!r) return FFX_API_RETURN_ERROR;
            if (ow) *ow = (uint32_t)((float)w / r);
            if (oh) *oh = (uint32_t)((float)h / r);
            if (log) lh::log("FidelityFX: render resolution for %ux%u, quality mode %u: %ux%u", w, h, *(const uint32_t*)(q + 0x18),
                             (uint32_t)((float)w / r), (uint32_t)((float)h / r));
            return 0;
        }
        case 0x00010008: {
            // GPU memory the upscaler uses ({ header; FfxApiEffectMemoryUsage* @0x10 } = two uint64):
            // none. The game adds the first to a total (game+0x28f0656) whatever the return code.
            uint64_t* out = *(uint64_t**)(q + 0x10);
            if (out) out[0] = out[1] = 0;
            return 0;
        }
        default:
            if (log) lh::log("FidelityFX: ffxQuery(type 0x%llx) -> no provider", (unsigned long long)type);
            return FFX_API_RETURN_NO_PROVIDER;
    }
}

// ffxDispatch of the upscaler (desc type 0x10001, AMD's ffxDispatchDescUpscale: commandList @0x10,
// colour @0x18, output @0x138 - 48-byte FfxApiResource each, the resource pointer first -,
// renderSize @0x178; the game builds it so at game+0x28f016e): a bilinear stand-in that
// d3d12_xs records on the game's list (LockhartUpscale), until AMD's PC FSR is wired in.
LH_EXPORT(lh_ffxDispatch, "ffxDispatch")
extern "C" uint32_t lh_ffxDispatch(void**, const void* desc) {
    if (!desc || *(const uint64_t*)desc != 0x00010001) return FFX_API_RETURN_ERROR;
    const uint8_t* q = (const uint8_t*)desc;
    typedef BOOL(WINAPI * UpscaleFn)(void*, void*, void*, UINT, UINT);
    static UpscaleFn up = (UpscaleFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "LockhartUpscale");
    if (!up) return FFX_API_RETURN_ERROR;
    void* list = *(void* const*)(q + 0x10);
    void* color = *(void* const*)(q + 0x18);
    void* output = *(void* const*)(q + 0x138);
    const uint32_t rw = *(const uint32_t*)(q + 0x178), rh = *(const uint32_t*)(q + 0x17c);
    return up(list, color, output, rw, rh) ? 0 : FFX_API_RETURN_ERROR;
}
