// lh_acphal - replacement for AcpHal.dll (Xbox audio control processor + SHAPE audio hardware).
//
// Public GDK reference (acphal.h, docs.xbox.com), checked against the game's call sites:
//   HRESULT ApuCreateHeap(UINT32 cachedSize, UINT32 nonCachedSize);            game+0x43ad933
//   HRESULT ApuAlloc(void** va, APU_ADDRESS* apu, UINT32 size, UINT32 align, UINT32 flags);
//                                                                                game+0x43a6126
//   HRESULT ApuFree(void* va);
//   BOOL    ApuIsVirtualAddressValid(const void* va, UINT32 physicalAlignment);
//   APU_ADDRESS ApuMapVirtualAddress(const void* va);   (APU_ADDRESS is a 32-bit address)
//   void*   ApuMapApuAddress(APU_ADDRESS apu);
//   HRESULT AcpHalCreate(IAcpHal** acp);
//   HRESULT AcpHalAllocateShapeContexts(SHAPE_CONTEXTS* contexts);
//   HRESULT AcpHalReleaseShapeContexts();
//
// SHAPE_CONTEXTS: six UINT32 counts (src, eqComp, filtVol, dma, xma, pcm), then the context
// array pointers in the same order (+0x18..+0x40), then APU addresses of the dma/xma/pcm
// arrays (+0x48, +0x4c, +0x50). The game asks for 350 XMA contexts only and clears
// xmaContextArray (+0x38) as 64-byte entries (game+0x43aec40).
//
// IAcpHal is a plain C++ interface (not COM). The game uses slot 0 Connect(numCommands,
// numMessages), slot 1 Disconnect(), slot 2 SubmitCommand(type, id, audioFrame, data,
// submitType) and slot 5 at shutdown; it never reads ACP messages.
//
// PC emulation: the APU heap is ordinary committed memory with a made-up 32-bit APU address
// space over it. The audio hardware itself (XMA decoding, SHAPE mixing) is not emulated yet:
// commands are accepted and dropped, contexts stay as the game writes them, so audio is silent.
#include "stub_runtime.h"
#include <windows.h>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>

namespace {
using APU_ADDRESS = uint32_t;
constexpr APU_ADDRESS kApuBase = 0x10000000;  // never 0, so 0 can keep meaning "no buffer"
constexpr uint64_t kSlack = 64ull << 20;       // headroom beyond what the game declares

std::mutex g_lock;
uint8_t* g_heap = nullptr;
uint64_t g_heapSize = 0;
std::map<uint64_t, uint64_t> g_free;  // offset -> size
std::map<uint64_t, uint64_t> g_used;  // offset -> size

bool create_heap_locked(uint64_t bytes) {
    if (g_heap) return true;
    bytes = (bytes + 0xFFFF) & ~0xFFFFull;
    if (bytes + kApuBase > 0xFFFFFFFFull) bytes = 0xFFFFFFFFull - kApuBase + 1 - 0x10000;
    g_heap = (uint8_t*)VirtualAlloc(nullptr, (SIZE_T)bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!g_heap) {
        lh::log("AcpHal: APU heap of %llu MB could not be allocated (error %lu)", (unsigned long long)(bytes >> 20),
                GetLastError());
        return false;
    }
    g_heapSize = bytes;
    g_free[0] = bytes;
    lh::log("AcpHal: APU heap %p, %llu MB, APU addresses 0x%08x..", g_heap, (unsigned long long)(bytes >> 20), kApuBase);
    return true;
}

void* alloc_locked(uint64_t size, uint64_t align) {
    if (!g_heap && !create_heap_locked(kSlack)) return nullptr;
    if (size == 0) size = 1;
    if (align < 16) align = 16;
    size = (size + 15) & ~15ull;
    for (auto it = g_free.begin(); it != g_free.end(); ++it) {
        uint64_t start = (it->first + align - 1) / align * align;
        uint64_t end = it->first + it->second;
        if (start + size > end) continue;
        uint64_t blockStart = it->first;
        g_free.erase(it);
        if (start > blockStart) g_free[blockStart] = start - blockStart;
        if (start + size < end) g_free[start + size] = end - (start + size);
        g_used[start] = size;
        return g_heap + start;
    }
    return nullptr;
}

void free_locked(void* p) {
    auto it = g_used.find((uint64_t)((uint8_t*)p - g_heap));
    if (!g_heap || it == g_used.end()) return;
    uint64_t off = it->first, size = it->second;
    g_used.erase(it);
    auto next = g_free.lower_bound(off);
    if (next != g_free.end() && off + size == next->first) {  // merge with the following block
        size += next->second;
        next = g_free.erase(next);
    }
    if (next != g_free.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second == off) {  // merge with the preceding block
            prev->second += size;
            return;
        }
    }
    g_free[off] = size;
}

bool in_heap(const void* p) { return g_heap && (const uint8_t*)p >= g_heap && (const uint8_t*)p < g_heap + g_heapSize; }

// ---- IAcpHal
struct AcpHal;
HRESULT acp_connect(AcpHal*, uint32_t numCommands, uint32_t numMessages) {
    lh::log("AcpHal: IAcpHal::Connect(%u commands, %u messages)", numCommands, numMessages);
    return S_OK;
}
HRESULT acp_disconnect(AcpHal*) { return S_OK; }
HRESULT acp_submit(AcpHal*, uint32_t type, uint64_t id, uint32_t frame, const void* data, uint32_t submitType) {
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 20)
        lh::log("AcpHal: SubmitCommand(type %u, id 0x%llx, frame 0x%x, data %p, submit %u) - audio hardware not emulated",
                type, (unsigned long long)id, frame, data, submitType);
    return S_OK;
}
uint32_t acp_zero(AcpHal*) { return 0; }

using Slot = void*;
Slot g_vtable[8] = {(Slot)acp_connect, (Slot)acp_disconnect, (Slot)acp_submit, (Slot)acp_zero,
                    (Slot)acp_zero,    (Slot)acp_zero,       (Slot)acp_zero,   (Slot)acp_zero};
struct AcpHal {
    Slot* vtable;
} g_acp{g_vtable};

constexpr uint32_t kContextBytes[6] = {256, 256, 256, 256, 64, 256};  // XMA = 64 (game's stride)
}  // namespace

LH_EXPORT(lh_ApuCreateHeap, "ApuCreateHeap")
extern "C" HRESULT WINAPI lh_ApuCreateHeap(uint32_t cachedSize, uint32_t nonCachedSize) {
    std::lock_guard<std::mutex> l(g_lock);
    lh::log("AcpHal: ApuCreateHeap(cached %u KB, non-cached %u KB)", cachedSize >> 10, nonCachedSize >> 10);
    return create_heap_locked((uint64_t)cachedSize + nonCachedSize + kSlack) ? S_OK : E_OUTOFMEMORY;
}

LH_EXPORT(lh_ApuAlloc, "ApuAlloc")
extern "C" HRESULT WINAPI lh_ApuAlloc(void** va, APU_ADDRESS* apu, uint32_t size, uint32_t align, uint32_t flags) {
    if (!va) return E_INVALIDARG;
    std::lock_guard<std::mutex> l(g_lock);
    void* p = alloc_locked(size, align);
    *va = p;
    if (apu) *apu = p ? kApuBase + (APU_ADDRESS)((uint8_t*)p - g_heap) : 0;
    if (!p) {
        lh::log("AcpHal: ApuAlloc(%u bytes, align %u, flags 0x%x) - APU heap full", size, align, flags);
        return E_OUTOFMEMORY;
    }
    memset(p, 0, size);
    return S_OK;
}

LH_EXPORT(lh_ApuFree, "ApuFree")
extern "C" HRESULT WINAPI lh_ApuFree(void* va) {
    std::lock_guard<std::mutex> l(g_lock);
    if (!in_heap(va)) return E_INVALIDARG;
    free_locked(va);
    return S_OK;
}

LH_EXPORT(lh_ApuIsVirtualAddressValid, "ApuIsVirtualAddressValid")
extern "C" BOOL WINAPI lh_ApuIsVirtualAddressValid(const void* va, uint32_t physicalAlignment) {
    if (!in_heap(va)) return FALSE;
    uint64_t off = (uint64_t)((const uint8_t*)va - g_heap);
    return physicalAlignment <= 1 || ((kApuBase + off) % physicalAlignment) == 0;
}

LH_EXPORT(lh_ApuMapVirtualAddress, "ApuMapVirtualAddress")
extern "C" APU_ADDRESS WINAPI lh_ApuMapVirtualAddress(const void* va) {
    return in_heap(va) ? kApuBase + (APU_ADDRESS)((const uint8_t*)va - g_heap) : 0;
}

LH_EXPORT(lh_ApuMapApuAddress, "ApuMapApuAddress")
extern "C" void* WINAPI lh_ApuMapApuAddress(APU_ADDRESS apu) {
    if (!g_heap || apu < kApuBase || apu - kApuBase >= g_heapSize) return nullptr;
    return g_heap + (apu - kApuBase);
}

LH_EXPORT(lh_AcpHalCreate, "AcpHalCreate")
extern "C" HRESULT WINAPI lh_AcpHalCreate(AcpHal** acp) {
    if (!acp) return E_INVALIDARG;
    *acp = &g_acp;
    return S_OK;
}

LH_EXPORT(lh_AcpHalAllocateShapeContexts, "AcpHalAllocateShapeContexts")
extern "C" HRESULT WINAPI lh_AcpHalAllocateShapeContexts(uint8_t* contexts) {
    if (!contexts) return E_INVALIDARG;
    auto counts = (const uint32_t*)contexts;
    auto arrays = (void**)(contexts + 0x18);
    auto apus = (APU_ADDRESS*)(contexts + 0x48);
    std::lock_guard<std::mutex> l(g_lock);
    for (int i = 0; i < 6; i++) {
        arrays[i] = nullptr;
        if (!counts[i]) continue;
        uint64_t bytes = (uint64_t)counts[i] * kContextBytes[i];
        arrays[i] = alloc_locked(bytes, 256);
        if (!arrays[i]) return E_OUTOFMEMORY;
        memset(arrays[i], 0, (size_t)bytes);
    }
    for (int i = 3; i < 6; i++)  // dma, xma, pcm arrays also get their APU address
        apus[i - 3] = arrays[i] ? kApuBase + (APU_ADDRESS)((uint8_t*)arrays[i] - g_heap) : 0;
    lh::log("AcpHal: AllocateShapeContexts(src %u, eqcomp %u, filtvol %u, dma %u, xma %u, pcm %u)", counts[0], counts[1],
            counts[2], counts[3], counts[4], counts[5]);
    return S_OK;
}

LH_EXPORT(lh_AcpHalReleaseShapeContexts, "AcpHalReleaseShapeContexts")
extern "C" HRESULT WINAPI lh_AcpHalReleaseShapeContexts() { return S_OK; }  // arrays stay until exit
