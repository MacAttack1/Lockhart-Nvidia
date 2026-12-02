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

LH_EXPORT(lh_ffxQuery, "ffxQuery")
extern "C" uint32_t lh_ffxQuery(void**, void*) { return FFX_API_RETURN_NO_PROVIDER; }

LH_EXPORT(lh_ffxDispatch, "ffxDispatch")
extern "C" uint32_t lh_ffxDispatch(void**, const void*) { return FFX_API_RETURN_ERROR; }
