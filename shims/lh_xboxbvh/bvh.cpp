// lh_xboxbvh - replacement for XboxBvhBuilder.dll, the Xbox library that builds ray tracing
// acceleration structures (BVHs) in the console's own format.
//
// The game uses it as a C++ class (exports are member functions; `this` comes first):
//   XboxBvhBuilder(ID3D12Device11*, bool)            constructor on game-owned memory
//   ~XboxBvhBuilder()
//   GetRaytracingAccelerationStructurePrebuildInfo(inputs, xdxrStream, &info)   sizes to allocate
//   BuildRaytracingAccelerationStructureBatched2X(list, count, descs)           record builds
//   RehydrateRaytracingAccelerationStructureBatched2X(list, count, descs, ...)  -> HRESULT
//   CopyRaytracingAccelerationStructure(list, dest, src, mode)
//   Set64BitMortonCodes(bool)
//
// Ray tracing is not translated yet: these keep the game running with ray-traced effects
// empty. Sizes returned are small, valid (256-byte aligned) placeholders so the game's memory
// planning works. Real BVH builds via the PC DXR API can replace this later.
#include "stub_runtime.h"

namespace {
struct PrebuildInfo {  // D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO
    uint64_t resultMax, scratch, updateScratch;
};
struct BuildInputs {   // D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS (start)
    uint32_t type, flags, numDescs, descsLayout;
};
void once(const char* what) {
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 8) lh::log("XboxBvhBuilder: %s (ray tracing not translated yet - no-op)", what);
}
}  // namespace

LH_EXPORT(lh_bvh_ctor, "??0XboxBvhBuilder@@QEAA@PEAUID3D12Device11@@_N@Z")
extern "C" void* lh_bvh_ctor(void* self, void* device, bool flag) {
    lh::log("XboxBvhBuilder constructed (device %p, flag %d) - ray tracing builds will be skipped", device, (int)flag);
    return self;  // the object's memory belongs to the game; nothing of ours is stored in it
}

LH_EXPORT(lh_bvh_dtor, "??1XboxBvhBuilder@@QEAA@XZ")
extern "C" void lh_bvh_dtor(void*) {}

LH_EXPORT(lh_bvh_prebuild,
          "?GetRaytracingAccelerationStructurePrebuildInfo@XboxBvhBuilder@@QEAAXPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS@@PEBUD3D12XBOX_XDXR_STREAM_DESC@@PEAUD3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO@@@Z")
extern "C" void lh_bvh_prebuild(void*, const BuildInputs* in, const void*, PrebuildInfo* out) {
    if (!out) return;
    uint64_t n = in ? in->numDescs : 0;
    uint64_t size = ((256 + n * 64) + 255) & ~255ull;
    out->resultMax = size;
    out->scratch = size;
    out->updateScratch = size;
    static volatile LONG k = 0;
    if (InterlockedIncrement(&k) <= 5)
        lh::log("XboxBvhBuilder: prebuild info (type %u, %llu descs) -> %llu bytes (placeholder)", in ? in->type : 0, n, size);
}

LH_EXPORT(lh_bvh_build,
          "?BuildRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList6@@IPEBUD3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2@@@Z")
extern "C" void lh_bvh_build(void*, void*, uint32_t, const void*) { once("build"); }

LH_EXPORT(lh_bvh_rehydrate,
          "?RehydrateRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAJPEAUID3D12GraphicsCommandList8@@IPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@PEB_K@Z")
extern "C" long lh_bvh_rehydrate(void*, void*, uint32_t, const void*, const uint64_t*) {
    once("rehydrate");
    return 0;  // S_OK
}

LH_EXPORT(lh_bvh_copy,
          "?CopyRaytracingAccelerationStructure@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@_K1W4D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE@@@Z")
extern "C" void lh_bvh_copy(void*, void*, uint64_t, uint64_t, int) { once("copy"); }

LH_EXPORT(lh_bvh_morton, "?Set64BitMortonCodes@XboxBvhBuilder@@QEAAX_N@Z")
extern "C" void lh_bvh_morton(void*, bool) {}
