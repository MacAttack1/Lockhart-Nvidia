// lh_d3d12_xs - replacement for the Xbox Series Direct3D 12 runtime (d3d12_xs.dll).
//
// The game imports three functions (call sites in game_scarlett_master.exe 1.0.2.1):
//   D3D12ConfigureVirtualMemoryX(config*)      game+0x1e1cfe0, early in graphics memory setup;
//                                              the game int3s (asserts) if it fails.
//   D3D12XboxCreateDevice(adapter, params*, riid, device**)
//                                              game+0x24785b7, adapter = NULL; fails -> error path.
//   D3D12SerializeVersionedRootSignature(desc*, blob**, errorBlob**)
//                                              same public signature as on PC (learn.microsoft.com).
//
// Stage 1 (now): serialization forwards to the PC d3d12.dll; the virtual-memory call succeeds
// and logs its config; device creation hands back a probe so the first device methods the game
// uses are logged. Stage 2: a real ID3D12Device wrapper over the PC runtime.
#include "stub_runtime.h"
#include "probe.h"
#include "../../common/xboxpaths.h"
#include "vsh.h"
#include "rect_gs.h"
#include "../../common/xtexture_d3d.h"
#include <d3d12.h>
#include <dxgi1_2.h>
#include <dxgi1_4.h>
#include <algorithm>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <vector>
#include <cstdio>
#include <cstring>
// Microsoft's shader compiler interface (Windows SDK), for the rectangle geometry stage.
#if __has_include(<dxcapi.h>)
#include <dxcapi.h>
#define LH_HAVE_DXC 1
#else
#define LH_HAVE_DXC 0
#endif

namespace {

void log_guid(const char* what, const void* p) {
    if (!p) {
        lh::log("  %s: (null)", what);
        return;
    }
    auto g = (const uint8_t*)p;
    lh::log("  %s: {%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", what, *(const unsigned long*)g,
            *(const unsigned short*)(g + 4), *(const unsigned short*)(g + 6), g[8], g[9], g[10], g[11], g[12], g[13],
            g[14], g[15]);
}

void log_dwords(const char* what, const void* p, int count) {
    if (!p) return;
    auto d = (const uint32_t*)p;
    char line[512];
    int n = _snprintf_s(line, sizeof(line), _TRUNCATE, "  %s:", what);
    for (int i = 0; i < count && n > 0 && n < (int)sizeof(line) - 12; i++)
        n += _snprintf_s(line + n, sizeof(line) - n, _TRUNCATE, " %08x", d[i]);
    lh::log("%s", line);
}

HMODULE pc_d3d12() {
    static HMODULE m = [] {
        wchar_t path[MAX_PATH];
        GetSystemDirectoryW(path, MAX_PATH);
        wcscat_s(path, L"\\d3d12.dll");
        HMODULE h = LoadLibraryW(path);
        if (!h) lh::log("d3d12: could not load %ls (error %lu)", path, GetLastError());
        return h;
    }();
    return m;
}

}  // namespace

LH_EXPORT(lh_D3D12ConfigureVirtualMemoryX, "D3D12ConfigureVirtualMemoryX")
extern "C" HRESULT WINAPI lh_D3D12ConfigureVirtualMemoryX(const void* config) {
    // The game zeroes a 32-byte structure and fills in a count at +4 before this call. On PC the
    // GPU shares our process address space through the D3D12 runtime, so there is nothing to
    // reserve up front; record what was asked for.
    lh::log("D3D12ConfigureVirtualMemoryX -> S_OK");
    log_dwords("config", config, 8);
    return S_OK;
}

LH_EXPORT(lh_D3D12SerializeVersionedRootSignature, "D3D12SerializeVersionedRootSignature")
extern "C" HRESULT WINAPI lh_D3D12SerializeVersionedRootSignature(const void* desc, void** blob, void** errorBlob) {
    typedef HRESULT(WINAPI * Fn)(const void*, void**, void**);
    static Fn real = pc_d3d12() ? (Fn)GetProcAddress(pc_d3d12(), "D3D12SerializeVersionedRootSignature") : nullptr;
    if (!real) return E_NOTIMPL;
    HRESULT hr = real(desc, blob, errorBlob);
    if (FAILED(hr)) {
        lh::log("D3D12SerializeVersionedRootSignature failed 0x%08lX", (unsigned long)hr);
        if (errorBlob && *errorBlob) {
            // ID3DBlob: vtable slot 3 = GetBufferPointer
            auto vt = *(void***)*errorBlob;
            auto text = ((const char* (WINAPI*)(void*))vt[3])(*errorBlob);
            if (text) lh::log("  %s", text);
        }
    }
    return hr;
}

// ------------------------------------------------------------------ device (Stage 2 begins)
// The Xbox ID3D12Device keeps the PC method order (checked at game+0x2478731: slot 26
// GetCustomHeapProperties(node 1, heap types 1/2/3); game+0x247878a: slot 8
// CreateCommandQueue(desc, riid, &queue)), so each slot is implemented on top of a real PC
// device as the game reaches it. Methods returning a structure are called Xbox-style as
// fn(&result, device, args...) and are written that way here - but some call sites (game+0x501f80e,
// resource GetDesc) use the C++ member order fn(device, &result, ...). order_sret() looks at
// which of the two is our object and swaps them when needed.
namespace {

ID3D12Device* g_pcDevice;

// The PC device was removed (DXGI_ERROR_DEVICE_REMOVED 0x887A0005 and friends): say why, once.
// DRED (enabled at device creation) adds the GPU page-fault address and, per command list, how
// far the GPU got (auto-breadcrumbs); the debug layer's stored messages come last.
void log_last_debug_messages(int count);
void check_removed_after(const char* what, const void* desc, size_t descSize, ID3D12Resource* r);
bool safe_read_bytes(void* dst, const void* src, size_t n);
std::vector<uint32_t> root_tables_of(void* wrappedRootSignature);
ID3D12Resource* window_for(ID3D12Device* dev, uint64_t address, uint64_t size, uint64_t* offset, const char** why, bool write = false);
bool recording_on();                                                         // record.h
void describe_hung_op(const void* pc, char kind, UINT index);               // record.h
void note_view_resource(D3D12_CPU_DESCRIPTOR_HANDLE h, ID3D12Resource* r);  // record.h
void record_report(LONG64 presents);                                        // record.h
void copy_view_resource(D3D12_CPU_DESCRIPTOR_HANDLE to, D3D12_CPU_DESCRIPTOR_HANDLE from);  // record.h
void report_removed(const char* where) {
    static volatile LONG once = 0;
    ID3D12Device* dev = g_pcDevice;
    if (!dev) return;
    HRESULT reason = dev->GetDeviceRemovedReason();
    if (reason == S_OK || InterlockedExchange(&once, 1)) return;
    lh::log("d3d12: DEVICE REMOVED (noticed at %s): reason 0x%08lX%s", where, (unsigned long)reason,
            reason == (HRESULT)0x887A0006 ? " (hung: a GPU job ran too long)"
            : reason == (HRESULT)0x887A0007 ? " (reset)"
            : reason == (HRESULT)0x887A0020 ? " (driver internal error)"
            : reason == (HRESULT)0x887A0005 ? " (removed)" : "");
    log_last_debug_messages(12);  // with the debug layer: what the runtime objected to last
    ID3D12DeviceRemovedExtendedData* dred = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData), (void**)&dred))) {
        D3D12_DRED_PAGE_FAULT_OUTPUT pf{};
        if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&pf)) && pf.PageFaultVA) {
            lh::log("  GPU page fault at GPU address 0x%llx", (unsigned long long)pf.PageFaultVA);
            int k = 0;
            for (auto* a = pf.pHeadExistingAllocationNode; a && k < 8; a = a->pNext, k++)
                lh::log("    live allocation there: %s (type %d)", a->ObjectNameA ? a->ObjectNameA : "(unnamed)", (int)a->AllocationType);
            k = 0;
            for (auto* a = pf.pHeadRecentFreedAllocationNode; a && k < 8; a = a->pNext, k++)
                lh::log("    recently freed there: %s (type %d)", a->ObjectNameA ? a->ObjectNameA : "(unnamed)", (int)a->AllocationType);
        }
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT bc{};
        if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&bc))) {
            int k = 0;
            for (auto* n = bc.pHeadAutoBreadcrumbNode; n && k < 16; n = n->pNext) {
                UINT done = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
                if (done >= n->BreadcrumbCount) continue;  // finished lists are not the culprit
                k++;
                lh::log("  unfinished command list %s on queue %s: %u of %u operations done",
                        n->pCommandListDebugNameA ? n->pCommandListDebugNameA : "(unnamed)",
                        n->pCommandQueueDebugNameA ? n->pCommandQueueDebugNameA : "(unnamed)", done, n->BreadcrumbCount);
                if (n->pCommandHistory && done < n->BreadcrumbCount) {
                    lh::log("    stopped at operation #%u (D3D12_AUTO_BREADCRUMB_OP %d)", done, (int)n->pCommandHistory[done]);
                    const D3D12_AUTO_BREADCRUMB_OP op = n->pCommandHistory[done];
                    const char kind = op == D3D12_AUTO_BREADCRUMB_OP_DISPATCH                ? 'D'
                                      : op == D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED        ? 'V'
                                      : op == D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED ? 'I'
                                                                                            : 0;
                    if (kind) {
                        UINT index = 0;  // the operations of that kind before it in the same list
                        for (UINT i = 0; i < done; i++) index += n->pCommandHistory[i] == op;
                        describe_hung_op(n->pCommandList, kind, index);
                    }
                }
            }
        }
        dred->Release();
    }
    ID3D12InfoQueue* q = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12InfoQueue), (void**)&q))) {
        UINT64 n = q->GetNumStoredMessages();
        for (UINT64 i = n > 40 ? n - 40 : 0; i < n; i++) {
            SIZE_T len = 0;
            q->GetMessage(i, nullptr, &len);
            std::vector<uint8_t> buf(len);
            auto m = (D3D12_MESSAGE*)buf.data();
            if (SUCCEEDED(q->GetMessage(i, m, &len))) lh::log("    d3d12 debug: %s", m->pDescription);
        }
        q->Release();
    }
}

template <class T> void order_sret(T*& ret, void*& self) {
    if (lh::is_probe(ret) && !lh::is_probe(self)) {
        void* object = (void*)ret;
        ret = (T*)self;
        self = object;
    }
}

struct DeviceData {
    ID3D12Device* real;
};
struct QueueData {
    ID3D12CommandQueue* real;
    D3D12_COMMAND_QUEUE_DESC desc;
    ID3D12Fence* done;            // record.h: each submission is waited for (made on first use)
    volatile LONG64 doneValue;
};
struct FenceData {
    ID3D12Fence* real;
    alignas(8) volatile UINT64 mirror;  // #12: the console hands out the value's address
    UINT flags;
    volatile LONG watched;
};
struct UnknownData {  // allocators, command signatures: just hold the real object
    IUnknown* real;
};
struct ListState;
struct ListData {
    ID3D12GraphicsCommandList* real;
    ListState* state;  // command_list.h, made on first use
};

template <class T> T* data(void* self) { return (T*)lh::probe_data(self); }

void** g_queueVt;
void** g_fenceVt;
void** g_allocVt;
void** g_listVt;
void** g_sigVt;

// Every wrapped Xbox object keeps its real PC object as the first field of its data.
// Anything that is not one of our objects gives nullptr (the game passes stray values where
// an object may be; see res_real).
void note_not_ours(void* p) {
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 8) lh::log("  (object argument %p is not a Lockhart object - treated as none)", p);
}
IUnknown* real_of(void* wrapped) {
    if (!wrapped) return nullptr;
    if (!lh::is_probe(wrapped)) { note_not_ours(wrapped); return nullptr; }
    return *(IUnknown**)lh::probe_data(wrapped);
}
ID3D12Fence* fence_of(void* wrapped) {
    if (!wrapped) return nullptr;
    if (!lh::is_probe(wrapped)) { note_not_ours(wrapped); return nullptr; }
    return data<FenceData>(wrapped)->real;
}

// ---- ID3D12Object slot 6 SetName, shared by all wrappers
HRESULT WINAPI Object_SetName(void* self, const wchar_t* name) {
    auto o = (ID3D12Object*)real_of(self);
    return o ? o->SetName(name) : S_OK;
}

// ---- fence: PC slots 8 GetCompletedValue, 9 SetEventOnCompletion, 10 Signal, 11 GetCreationFlags;
// console slot 12 GetGPUVirtualAddress (VIctory fence.rs: the value's address; GPU addresses
// are CPU addresses there, and the game spins on it with MONITORX/MWAITX at game+0x4fb0bd7).
// PC fence values are not in CPU memory, so each fence keeps a mirror. Once the game has asked
// for the address, a watcher thread copies the real completed value into the mirror; CPU
// Signal and GetCompletedValue update it too. The larger of the two is the value (a command
// list may also write the mirror directly, as the console's bottom-of-pipe writes do).
void raise_mirror(FenceData* d, UINT64 v) {
    UINT64 cur = d->mirror;
    while (v > cur) {
        UINT64 seen = (UINT64)InterlockedCompareExchange64((volatile LONG64*)&d->mirror, (LONG64)v, (LONG64)cur);
        if (seen == cur) break;
        cur = seen;
    }
}
SRWLOCK g_watchLock = SRWLOCK_INIT;
std::vector<FenceData*>* g_watched;
DWORD WINAPI fence_watcher(void*) {
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    for (;;) {
        AcquireSRWLockShared(&g_watchLock);
        for (FenceData* d : *g_watched) raise_mirror(d, d->real->GetCompletedValue());
        ReleaseSRWLockShared(&g_watchLock);
        LARGE_INTEGER due;
        due.QuadPart = -2500;  // 250 us
        if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE);
        else Sleep(1);
    }
}
UINT64 WINAPI Fence_GetCompletedValue(void* self) {
    FenceData* d = data<FenceData>(self);
    raise_mirror(d, d->real->GetCompletedValue());
    return d->mirror;
}
HRESULT WINAPI Fence_SetEventOnCompletion(void* self, UINT64 value, HANDLE event) {
    FenceData* d = data<FenceData>(self);
    if (d->mirror >= value) return event ? (SetEvent(event), S_OK) : S_OK;
    return d->real->SetEventOnCompletion(value, event);
}
HRESULT WINAPI Fence_Signal(void* self, UINT64 value) {
    FenceData* d = data<FenceData>(self);
    HRESULT hr = d->real->Signal(value);
    if (SUCCEEDED(hr)) {
        if (value < d->mirror) InterlockedExchange64((volatile LONG64*)&d->mirror, (LONG64)value);  // a CPU signal may lower it
        else raise_mirror(d, value);
    }
    return hr;
}
UINT WINAPI Fence_GetCreationFlags(void* self) { return data<FenceData>(self)->flags; }
UINT64 WINAPI Fence_GetGPUVirtualAddress(void* self) {
    FenceData* d = data<FenceData>(self);
    if (!InterlockedExchange(&d->watched, 1)) {
        raise_mirror(d, d->real->GetCompletedValue());
        AcquireSRWLockExclusive(&g_watchLock);
        if (!g_watched) {
            g_watched = new std::vector<FenceData*>;
            CloseHandle(CreateThread(nullptr, 0, fence_watcher, nullptr, 0, nullptr));
            lh::log("fence #12 GetGPUVirtualAddress: fence values mirrored in CPU memory (watcher thread started)");
        }
        g_watched->push_back(d);
        ReleaseSRWLockExclusive(&g_watchLock);
    }
    return (UINT64)&d->mirror;
}

// ---- command queue: PC slots 14 Signal, 15 Wait, 16 GetTimestampFrequency
HRESULT WINAPI Queue_Signal(void* self, void* fence, UINT64 value) {
    ID3D12Fence* f = fence_of(fence);
    return f ? data<QueueData>(self)->real->Signal(f, value) : E_INVALIDARG;
}
HRESULT WINAPI Queue_Wait(void* self, void* fence, UINT64 value) {
    ID3D12Fence* f = fence_of(fence);
    return f ? data<QueueData>(self)->real->Wait(f, value) : E_INVALIDARG;
}
// Console-only queue methods (VIctory queue.rs, newer layout).
void WINAPI Queue_Marker(void*) {}
HRESULT WINAPI Queue_ClockCalibration(void* self, UINT64* gpu, UINT64* cpu) {
    if (!gpu || !cpu) return E_INVALIDARG;
    return data<QueueData>(self)->real->GetClockCalibration(gpu, cpu);
}
HRESULT WINAPI Queue_SuspendX(void*, UINT) { return S_OK; }
HRESULT WINAPI Queue_ResumeX(void*) { return S_OK; }
void WINAPI Queue_GetDesc(void* self, D3D12_COMMAND_QUEUE_DESC* out) {
    if (out) *out = data<QueueData>(self)->real->GetDesc();
}
// #31 CopyPageMappingsBatchX(count, batches, pool, poolPages, flags): the game streams its
// textures into pages of a pool (memory it mapped physical pages into; DirectStorage fills them
// by page number) and has the GPU map those pages into its tiled heap, where the textures are
// placed. On the console that edits page tables the CPU shares; here xmem maps the same
// physical pages at those addresses (LockhartMapAlias), so the textures' memory holds their
// texels and texture_upload.h can copy them to the PC textures. Without it that memory stayed
// unmapped: the startup movie's Y/U/V planes (and the streamed textures) read as nothing - a
// green movie. As VIctory queue.rs copy_page_mappings: batches {destination, count, ranges};
// a range {kind, start, count} of 64 KB pages maps pool pages from `start` on (kind 0), pool
// page `start` into each (1), unmaps (2) or leaves them (3). Done at once: every earlier
// submission has run (record.h waits for each).
struct PageRange { uint32_t kind, start, count; };
struct PageBatch { uint64_t destination; uint32_t count; const PageRange* ranges; };
HRESULT WINAPI Queue_CopyPageMappings(void*, UINT count, const void* batchesIn, uint64_t pool, UINT poolPages, UINT) {
    typedef int(WINAPI * AliasFn)(uint64_t, uint64_t, uint64_t);
    static const AliasFn alias = (AliasFn)GetProcAddress(GetModuleHandleW(L"xmem.dll"), "LockhartMapAlias");
    static volatile LONG calls = 0, failed = 0;
    const LONG call = InterlockedIncrement(&calls);
    if (!alias) {
        if (call == 1) lh::log("queue #31 CopyPageMappingsBatchX: xmem has no LockhartMapAlias - not applied");
        return S_OK;
    }
    const auto* batches = (const PageBatch*)batchesIn;
    if (!batches && count) return E_INVALIDARG;
    constexpr uint64_t kPage = 64 << 10;
    uint64_t pages = 0;
    bool ok = true;
    for (UINT b = 0; b < count; b++) {
        const PageBatch& pb = batches[b];
        if (!pb.ranges) continue;
        uint64_t at = pb.destination;
        for (uint32_t i = 0; i < pb.count; i++) {
            const PageRange& r = pb.ranges[i];
            const uint64_t len = (uint64_t)r.count * kPage;
            const uint64_t source = pool + (uint64_t)r.start * kPage;
            switch (r.kind) {
                case 0: ok &= (uint64_t)r.start + r.count <= poolPages && alias(at, source, len); break;
                case 1:
                    ok &= r.start < poolPages;
                    for (uint32_t k = 0; k < r.count && r.start < poolPages; k++) ok &= alias(at + k * kPage, source, kPage) != 0;
                    break;
                case 2: ok &= alias(at, 0, len) != 0; break;
                case 3: break;
                default: ok = false; break;
            }
            if (r.kind <= 2) pages += r.count;
            at += len;
        }
    }
    if (!ok && InterlockedIncrement(&failed) <= 8)
        lh::log("queue #31 CopyPageMappingsBatchX: a page mapping failed (pool 0x%llx, %u pages)", (unsigned long long)pool, poolPages);
    if (call <= 4 || (call & (call - 1)) == 0)
        lh::log("queue #31 CopyPageMappingsBatchX #%ld: %u batches, %llu pages mapped from pool 0x%llx%s", call, count,
                (unsigned long long)pages, (unsigned long long)pool, ok ? "" : " (some failed)");
    return S_OK;
}
// #32 PresentX(planes, plane parameters, parameters): the frame is finished. Plane 0's first
// resource is copied to the game's window (present.h). Only what the PC GPU has drawn into it
// shows: the game's draws are not executed yet, so for now that is an empty frame.
volatile LONG64 g_presents = 0;
// CreatePlacedResourceX fallbacks (NOT SHARED): how many, and their GPU memory (made, not live).
volatile LONG64 g_separateBytes = 0, g_separateCount = 0;
extern volatile LONG64 g_texAtBytes;  // texture_upload.h
extern volatile LONG64 g_evicted, g_evictedBytes;  // texture_upload.h
void retire_tick(LONG64 frame);       // resource lifetimes (after the includes below)
void tex_at_sweep();             // texture_upload.h
LONG64 tex_at_live_bytes();      // texture_upload.h
void tail_watch_add(uint64_t at, uint64_t len);  // the chunk-tail watch (below)
void tail_watch(const char* phase, UINT lists, void* const* gameLists);
IDXGIAdapter1* adapter_for_luid(LUID luid);
// Where the time goes (logged every 150 frames from Queue_PresentX): per submission, the constant
// buffer copies, the texture checks and uploads, the GPU's run of the lists and Lockhart's wait
// for it, and the lists' deferred writes. Microseconds, summed since the last report.
enum { kTimeCbv, kTimeTex, kTimeGpu, kTimeDeferred, kTimeSubmissions, kTimeSlots };
volatile LONG64 g_time[kTimeSlots];
inline LONG64 now_us() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (LONG64)(c.QuadPart * 1000000 / f.QuadPart);
}
void present_frame(ID3D12CommandQueue* queue, const D3D12_COMMAND_QUEUE_DESC& qd, void* const* planeRes,
                   const RECT* const* planeRects, UINT n);
void sample_texture(ID3D12CommandQueue* queue, ID3D12Resource* r, const char* label);  // present.h
ID3D12Resource* census_rt(int i);                                                      // record.h
void view_probe_report();                                                              // view_probe.h
void census_on_change(LONG64 k);                                                       // record.h
LONG64 census_sample_at();                                                             // record.h
ID3D12Resource* res_real(void* xboxResource);
// Video memory: what this process uses of the budget Windows gives it. Over budget, Windows
// moves memory out of the GPU and the GPU's work crawls.
IDXGIAdapter3* video_adapter() {
    static IDXGIAdapter3* a3 = [] {
        IDXGIAdapter3* out = nullptr;
        if (g_pcDevice)
            if (IDXGIAdapter1* a = adapter_for_luid(g_pcDevice->GetAdapterLuid())) {
                a->QueryInterface(__uuidof(IDXGIAdapter3), (void**)&out);
                a->Release();
            }
        return out;
    }();
    return a3;
}
// Room on the GPU for `bytes` more: what Windows' budget for this process leaves, keeping 15%
// back for the game's render targets and Lockhart's own. Past it, copies of the game's memory go
// to system memory, which the GPU reads over PCIe (slower, but past the budget Windows pages
// video memory out and every frame crawls - a run went to 9 GB of a 5.2 GB budget loading the
// world). VIctory keeps such copies in system memory the same way (memory-separation.md).
// LH_SYSMEM_COPIES=0: never (all copies on the GPU, as before).
volatile LONG64 g_sysCopies = 0, g_sysCopyBytes = 0;
bool video_room(UINT64 bytes) {
    static const bool on = [] {
        char v[8] = {};
        return !(GetEnvironmentVariableA("LH_SYSMEM_COPIES", v, sizeof(v)) && v[0] == '0');
    }();
    IDXGIAdapter3* a3 = video_adapter();
    if (!on || !a3) return true;
    DXGI_QUERY_VIDEO_MEMORY_INFO local{};
    if (FAILED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) || !local.Budget) return true;
    return local.CurrentUsage + bytes <= local.Budget / 100 * 85;
}
// Heap properties for a copy of the game's memory that shaders only sample: the GPU's memory
// while there is room, else system memory the GPU reads (CUSTOM, no CPU access, pool L0 - on a
// card with its own memory, the system's).
D3D12_HEAP_PROPERTIES copy_heap(UINT64 bytes, bool gpuOnly) {
    D3D12_HEAP_PROPERTIES hp{};
    if (gpuOnly || video_room(bytes)) {
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        return hp;
    }
    hp.Type = D3D12_HEAP_TYPE_CUSTOM;
    hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
    hp.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    InterlockedIncrement64(&g_sysCopies);
    InterlockedAdd64(&g_sysCopyBytes, (LONG64)bytes);
    return hp;
}
void report_video_memory(LONG64 k) {
    IDXGIAdapter3* a3 = video_adapter();
    if (a3) {
        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
        a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
        a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared);
        static LONG64 lastSep = -1;
        if (k % 600 == 0 || local.CurrentUsage > local.Budget || (LONG64)g_separateCount != lastSep) {
            lastSep = (LONG64)g_separateCount;
            lh::log("video memory: %llu of %llu MB budget on the GPU%s, %llu MB in system memory; textures for views at an "
                    "address %lld MB, separate copies of placed resources %lld (%lld MB); put in system memory for want of "
                    "room on the GPU: %lld (%lld MB); let go when their memory held another texture: %lld (%lld MB)",
                    (unsigned long long)(local.CurrentUsage >> 20), (unsigned long long)(local.Budget >> 20),
                    local.CurrentUsage > local.Budget ? " (OVER BUDGET)" : "", (unsigned long long)(shared.CurrentUsage >> 20),
                    (long long)(tex_at_live_bytes() >> 20), (long long)g_separateCount, (long long)(g_separateBytes >> 20),
                    (long long)g_sysCopies, (long long)(g_sysCopyBytes >> 20), (long long)g_evicted, (long long)(g_evictedBytes >> 20));
            lh::log_commit("  ");
        }
    }
}
HRESULT WINAPI Queue_PresentX(void* self, UINT planes, const void* params, const void*) {
    LONG64 k = InterlockedIncrement64(&g_presents);
    report_removed("PresentX");  // cheap when the device is fine
    if (k == 1 || k == 60 || k == 600 || k == 3000 || k % 3600 == 0) {
        lh::log("queue #32 PresentX #%lld (%u planes)", (long long)k, planes);
        record_report(k);
    }
    // Planes, 0x48 bytes apart: { UINT64 token; UINT count @8; ID3D12Resource* const* resources @0x10;
    // const RECT* source @0x18; ... } (present_compose.h). Plane 0 is the game's picture.
    void* planeRes[8] = {};
    const RECT* planeRects[8] = {};
    UINT n = 0;
    __try {
        const uint8_t* pl = (const uint8_t*)params;
        for (UINT i = 0; pl && i < planes && i < 8; i++) {
            const uint8_t* q = pl + i * 0x48;
            const uint32_t count = *(const uint32_t*)(q + 8);
            void* const* list = *(void* const* const*)(q + 0x10);
            if (!count || !list || !list[0]) continue;
            planeRes[n] = list[0];
            planeRects[n] = *(const RECT* const*)(q + 0x18);
            n++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        n = 0;
    }
    void* frame = n ? planeRes[0] : nullptr;
    if (n) present_frame(data<QueueData>(self)->real, data<QueueData>(self)->desc, planeRes, planeRects, n);
    view_probe_report();  // view_probe.h: once, after the probed lists ran
    retire_tick(k);       // resources the game let go two frames ago
    tex_at_sweep();       // textures made for views at an address the GPU has not used for a while (texture_upload.h)
    if (k % 150 == 0) {
        // Frame time and Lockhart's share of it, since the last report (g_time).
        static LONG64 lastAt = 0;
        const LONG64 t = now_us();
        LONG64 v[kTimeSlots];
        for (int i = 0; i < kTimeSlots; i++) v[i] = InterlockedExchange64(&g_time[i], 0);
        if (lastAt) {
            const double frames = 150.0, ms = (t - lastAt) / 1000.0 / frames;
            lh::log("time: %.1f ms a frame (%.1f fps) over the last 150 frames; per frame: %.1f submissions, constant buffer "
                    "copies %.2f ms, texture checks and uploads %.2f ms, GPU run and wait %.2f ms, deferred writes %.2f ms "
                    "(summed over all submitting threads)",
                    ms, 1000.0 / ms, v[kTimeSubmissions] / frames, v[kTimeCbv] / 1000.0 / frames, v[kTimeTex] / 1000.0 / frames,
                    v[kTimeGpu] / 1000.0 / frames, v[kTimeDeferred] / 1000.0 / frames);
        }
        lastAt = t;
        report_video_memory(k);  // its own function: Queue_PresentX has a __try (no C++ objects here)
    }
    // Diagnostic: after frame 3000's census, what its render targets hold (record.h g_censusRt) and
    // the frame itself.
    if ((k == 3001 || k == census_sample_at()) && recording_on() && data<QueueData>(self)->desc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        for (int i = 0; i < 8; i++)
            if (ID3D12Resource* r = census_rt(i)) sample_texture(data<QueueData>(self)->real, r, "census render target");
        if (frame) sample_texture(data<QueueData>(self)->real, res_real(frame), "presented frame");
    }
    return S_OK;
}
// #34 Signal2X(fence, value, bottom-of-pipe sync, top-of-pipe sync)
HRESULT WINAPI Queue_Signal2X(void* self, void* fence, UINT64 value, const void*, const void*) { return Queue_Signal(self, fence, value); }
void WINAPI Queue_ExecuteCommandLists(void* self, UINT count, void* const* lists);
void run_cbv_copies(void* list);  // record.h
struct QueueData;
void run_texture_uploads(QueueData* q, UINT n, void* const* lists);  // texture_upload.h
void tex_register(ID3D12Resource* r, uint64_t address, const D3D12_RESOURCE_DESC& game);
ID3D12Resource* tex_at_address(uint64_t address, const D3D12_RESOURCE_DESC& game);  // texture_upload.h
struct TexUpload;
TexUpload* tex_of(ID3D12Resource* r);                                                   // texture_upload.h
void evict_overlapping(uint64_t at, uint64_t end);                                      // texture_upload.h
void live_add(uint64_t at, TexUpload* t, ID3D12Resource* pc, void* game, const std::string& key, uint64_t pcBytes, int heap);  // texture_upload.h
uint64_t console_bytes(const D3D12_RESOURCE_DESC& game);                                // texture_upload.h
// #35 ExecuteCommandLists2X(count, lists, token, flags)
void WINAPI Queue_ExecuteCommandLists2X(void* self, UINT count, void* const* lists, uint64_t, UINT) {
    Queue_ExecuteCommandLists(self, count, lists);
}
// #37 WaitX(fence, value, top-of-pipe sync)
HRESULT WINAPI Queue_WaitX(void* self, void* fence, UINT64 value, const void*) { return Queue_Wait(self, fence, value); }
volatile LONG64 g_queueTsFreq = 0;
HRESULT WINAPI Queue_GetTimestampFrequency(void* self, UINT64* freq) {
    HRESULT hr = data<QueueData>(self)->real->GetTimestampFrequency(freq);
    if (SUCCEEDED(hr) && freq) InterlockedExchange64(&g_queueTsFreq, (LONG64)*freq);
    return hr;
}

HRESULT WINAPI Device_CreateFence(void* self, UINT64 initial, D3D12_FENCE_FLAGS flags, REFIID, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    ID3D12Device* real = data<DeviceData>(self)->real;
    static volatile LONG logged = 0;
    if (InterlockedIncrement(&logged) <= 8) lh::log("device #36 CreateFence(initial %llu, flags 0x%x)", initial, (unsigned)flags);
    if (!real) return E_FAIL;
    // Keep only flags a PC fence accepts on a single GPU (SHARED is fine; cross-adapter is not).
    D3D12_FENCE_FLAGS pc = (D3D12_FENCE_FLAGS)(flags & D3D12_FENCE_FLAG_SHARED);
    ID3D12Fence* f = nullptr;
    HRESULT hr = real->CreateFence(initial, pc, __uuidof(ID3D12Fence), (void**)&f);
    if (FAILED(hr)) {
        lh::log("  PC CreateFence failed 0x%08lX", (unsigned long)hr);
        return hr;
    }
    void* obj = lh::make_probe_object("ID3D12Fence (Xbox)", g_fenceVt, sizeof(FenceData));
    if (!obj) {
        f->Release();
        return E_OUTOFMEMORY;
    }
    data<FenceData>(obj)->real = f;
    data<FenceData>(obj)->mirror = initial;
    data<FenceData>(obj)->flags = (UINT)flags;
    *out = obj;
    return S_OK;
}

D3D12_HEAP_PROPERTIES* WINAPI Device_GetCustomHeapProperties(D3D12_HEAP_PROPERTIES* ret, void* self, UINT nodeMask,
                                                             D3D12_HEAP_TYPE type) {
    order_sret(ret, self);
    ID3D12Device* real = data<DeviceData>(self)->real;
    if (real) {
        *ret = real->GetCustomHeapProperties(0, type);
    } else {
        *ret = D3D12_HEAP_PROPERTIES{D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0, 1, 1};
    }
    static volatile LONG logged = 0;
    if (InterlockedIncrement(&logged) <= 4)
        lh::log("device #26 GetCustomHeapProperties(node %u, type %d) -> cpu page %d, pool %d", nodeMask, (int)type,
                (int)ret->CPUPageProperty, (int)ret->MemoryPoolPreference);
    return ret;
}

HRESULT WINAPI Device_CreateCommandQueue(void* self, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID, void** out) {
    if (!out || !desc) return E_POINTER;
    *out = nullptr;
    ID3D12Device* real = data<DeviceData>(self)->real;
    lh::log("device #8 CreateCommandQueue(type %d, priority %d, flags 0x%x, node mask 0x%x)", (int)desc->Type,
            desc->Priority, (unsigned)desc->Flags, desc->NodeMask);
    if (!real) return E_FAIL;
    D3D12_COMMAND_QUEUE_DESC pc = *desc;
    pc.Flags = (D3D12_COMMAND_QUEUE_FLAGS)(pc.Flags & D3D12_COMMAND_QUEUE_FLAG_DISABLE_GPU_TIMEOUT);
    pc.NodeMask = 0;
    if (pc.Priority != D3D12_COMMAND_QUEUE_PRIORITY_NORMAL && pc.Priority != D3D12_COMMAND_QUEUE_PRIORITY_HIGH)
        pc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;  // global realtime needs admin rights on PC
    ID3D12CommandQueue* q = nullptr;
    HRESULT hr = real->CreateCommandQueue(&pc, __uuidof(ID3D12CommandQueue), (void**)&q);
    if (FAILED(hr)) {
        lh::log("  PC CreateCommandQueue failed 0x%08lX", (unsigned long)hr);
        return hr;
    }
    void* obj = lh::make_probe_object("ID3D12CommandQueue (Xbox)", g_queueVt, sizeof(QueueData));
    if (!obj) {
        q->Release();
        return E_OUTOFMEMORY;
    }
    data<QueueData>(obj)->real = q;
    data<QueueData>(obj)->desc = pc;
    *out = obj;
    return S_OK;
}

// Xbox slot 48: creates further command queues, asking for IID_ID3D12CommandQueue with a 16-byte
// desc {type, priority?, hardware queue index, 0}. The game (game+0x2478813 onwards) creates a
// series of COMPUTE queues with index 1, 2, 3, ... PC GPUs schedule queues themselves, so each
// becomes an ordinary PC queue of the requested type.
HRESULT WINAPI Device_CreateCommandQueueX(void* self, const uint32_t* desc, REFIID riid, void** out) {
    if (!out || !desc) return E_POINTER;
    lh::log("device #48 create queue (Xbox): type %u, field1 %u, hardware index %u, field3 %u", desc[0], desc[1],
            desc[2], desc[3]);
    D3D12_COMMAND_QUEUE_DESC pc{};
    pc.Type = (D3D12_COMMAND_LIST_TYPE)desc[0];
    pc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    return Device_CreateCommandQueue(self, &pc, riid, out);
}

// Generic wrapper for objects whose methods aren't needed yet.
template <class Data>
HRESULT wrap(const char* name, void** vt, IUnknown* real, void** out) {
    void* obj = lh::make_probe_object(name, vt, sizeof(Data));
    if (!obj) {
        real->Release();
        return E_OUTOFMEMORY;
    }
    *(IUnknown**)lh::probe_data(obj) = real;
    *out = obj;
    return S_OK;
}

// Command allocator (Xbox): #8 Reset as on PC; #9 sets an allocation callback (VIctory
// list.rs ALLOCATOR_FUNCTIONS: ignored, S_OK).
HRESULT WINAPI Allocator_Reset(void* self) {
    auto a = (ID3D12CommandAllocator*)real_of(self);
    HRESULT hr = a ? a->Reset() : S_OK;
    if (FAILED(hr)) {
        static volatile LONG n = 0;
        if (InterlockedIncrement(&n) <= 8) lh::log("allocator #8 Reset -> 0x%08lX (lists still in flight?)", (unsigned long)hr);
    }
    return S_OK;
}
HRESULT WINAPI Allocator_SetCallback(void*, void*, void*) { return S_OK; }

// device #9 CreateCommandAllocator(type, riid, &allocator) - same as PC (game+0x2478b2d)
HRESULT WINAPI Device_CreateCommandAllocator(void* self, D3D12_COMMAND_LIST_TYPE type, REFIID, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    ID3D12CommandAllocator* a = nullptr;
    HRESULT hr = data<DeviceData>(self)->real->CreateCommandAllocator(type, __uuidof(ID3D12CommandAllocator), (void**)&a);
    lh::log("device #9 CreateCommandAllocator(type %d) -> 0x%08lX", (int)type, (unsigned long)hr);
    return FAILED(hr) ? hr : wrap<UnknownData>("ID3D12CommandAllocator (Xbox)", g_allocVt, a, out);
}

// device #73 create command list (Xbox form): (desc*, allocator, initial PSO, riid, &list)
// desc is 16 bytes; the game passes {0, 2, 1, 0} with a DIRECT (0) allocator (game+0x2478b71),
// so desc[0] is taken as the list type.
HRESULT WINAPI Device_CreateCommandListX(void* self, const uint32_t* desc, void* allocator, void* pso, REFIID,
                                         void** out) {
    if (!out || !desc) return E_POINTER;
    *out = nullptr;
    lh::log("device #73 create command list: desc %u %u %u %u, allocator %p, pso %p", desc[0], desc[1], desc[2], desc[3],
            allocator, pso);
    if (pso) lh::log("  (initial pipeline state ignored for now)");
    auto alloc = (ID3D12CommandAllocator*)real_of(allocator);
    ID3D12GraphicsCommandList* list = nullptr;
    HRESULT hr = data<DeviceData>(self)->real->CreateCommandList(0, (D3D12_COMMAND_LIST_TYPE)desc[0], alloc, nullptr,
                                                                 __uuidof(ID3D12GraphicsCommandList), (void**)&list);
    if (FAILED(hr)) {
        lh::log("  PC CreateCommandList failed 0x%08lX", (unsigned long)hr);
        return hr;
    }
    return wrap<ListData>("ID3D12GraphicsCommandList (Xbox)", g_listVt, list, out);
}

#include "command_list.h"

// SEH-guarded memory access for deferred list operations (game addresses).
bool safe_write(uint64_t dst, const void* src, size_t n) {
    __try {
        memcpy((void*)dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool safe_copy(uint64_t dst, uint64_t src, size_t n) {
    __try {
        memmove((void*)dst, (const void*)src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ---- diagnostic: the tails of the game's 64 KB chunks ------------------------------------------
// The game hands out its 174 MB per-frame buffer in 64 KB chunks (game+0x4e9b480) and keeps a
// 24-byte node at the end of each { next, fence object, fence value }; the in-world crash at
// game+0x4e9b578 is such a node found overwritten (18:10, 18:17, 18:29 runs, always at +0xffe8).
// The chunk mappings do not change (39cc97a found no remaps). So: every submission, the tails are
// read before the GPU runs, after it ran, and after the deferred writes; a node that was valid
// (fence object 8-byte aligned in game memory) and changed into something else is logged with
// the phase that changed it. A chunk the CPU hands out again in the meantime gets a new valid
// node - not reported.
struct TailWatch { uint64_t at, len; };
TailWatch g_tailWatch[4];
volatile LONG g_tailWatches = 0;
bool tail_watch_on();
void tail_watch_add(uint64_t at, uint64_t len) {
    const LONG i = InterlockedIncrement(&g_tailWatches) - 1;
    if (i >= 4) return;
    g_tailWatch[i] = {at, len};
    if (!tail_watch_on()) return;
    lh::log("chunk-tail watch: 0x%llx + %llu MB (LH_TAILWATCH=1)", (unsigned long long)at,
            (unsigned long long)(len >> 20));
}
bool tail_watch_on() {  // off by default: its test of a valid node let vertex data through (18:38 run)
    static const bool on = [] {
        char v[8] = {};
        return GetEnvironmentVariableA("LH_TAILWATCH", v, sizeof(v)) && v[0] == '1';
    }();
    return on;
}
bool node_valid(const uint64_t* n) { return n[1] && !(n[1] & 7) && (n[1] >> 32) >= 1 && (n[1] >> 32) < 0x100 && n[2] < 0x100000000ull; }
// Reads one tail; false if the page is gone (no C++ objects here: __try).
bool read_tail(uint64_t at, uint64_t* n) {
    __try {
        memcpy(n, (const void*)at, 24);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        n[0] = n[1] = n[2] = 0;
        return false;
    }
}
thread_local std::vector<uint64_t> t_tails;  // 3 qwords per chunk, the last read
void tail_watch(const char* phase, UINT lists, void* const* gameLists) {
    if (!tail_watch_on() || !g_tailWatches) return;
    std::vector<uint64_t> now;
    const LONG w = g_tailWatches < 4 ? g_tailWatches : 4;
    for (LONG i = 0; i < w; i++)
        for (uint64_t c = g_tailWatch[i].at; c + 0x10000 <= g_tailWatch[i].at + g_tailWatch[i].len; c += 0x10000) {
            uint64_t n[3] = {};
            read_tail(c + 0x10000 - 0x18, n);  // mapped game memory (the window's pages)
            now.insert(now.end(), n, n + 3);
        }
    if (phase && t_tails.size() == now.size()) {
        static volatile LONG shown = 0;
        size_t k = 0;
        for (LONG i = 0; i < w; i++)
            for (uint64_t c = g_tailWatch[i].at; c + 0x10000 <= g_tailWatch[i].at + g_tailWatch[i].len; c += 0x10000, k += 3) {
                const uint64_t* b = &t_tails[k];
                const uint64_t* a = &now[k];
                if (!node_valid(b) || node_valid(a) || !memcmp(a, b, 24)) continue;
                const LONG nth = InterlockedIncrement(&shown);
                if (nth > 30) continue;
                lh::log("chunk-tail watch: node at 0x%llx changed %s: {0x%llx, 0x%llx, 0x%llx} -> {0x%llx, 0x%llx, 0x%llx} "
                        "(submission of %u lists, first %p)",
                        (unsigned long long)(c + 0x10000 - 0x18), phase, (unsigned long long)b[0], (unsigned long long)b[1],
                        (unsigned long long)b[2], (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
                        lists, lists ? gameLists[0] : nullptr);
                if (nth <= 3) {
                    // What wrote around it: the 256 bytes before the node.
                    const uint8_t* p = (const uint8_t*)(c + 0x10000 - 0x118);
                    for (int o = 0; o < 0x100; o += 32) {
                        char hex[80];
                        for (int j = 0; j < 32; j++) snprintf(hex + j * 2, 3, "%02x", p[o + j]);
                        lh::log("    tail-0x%03x: %s", 0x118 - o, hex);
                    }
                }
            }
    }
    t_tails.swap(now);
}

// queue #10 ExecuteCommandLists(count, lists) - unwrap to the real PC lists
void WINAPI Queue_ExecuteCommandLists(void* self, UINT count, void* const* lists) {
    const LONG64 t0 = now_us();
    ID3D12CommandList* real[64];
    UINT n = count < 64 ? count : 64;
    for (UINT i = 0; i < n; i++) real[i] = (ID3D12CommandList*)real_of(lists[i]);
    QueueData* q = data<QueueData>(self);
    // The constant buffers the lists' tables name, as the game has them now (record.h).
    for (UINT i = 0; i < n; i++) run_cbv_copies(lists[i]);
    const LONG64 t1 = now_us();
    // The game textures they sample, where the game's memory of them changed (texture_upload.h).
    run_texture_uploads(q, n, lists);
    tail_watch(nullptr, n, lists);
    const LONG64 t2 = now_us();
    q->real->ExecuteCommandLists(n, real);
    // With the game's work on the GPU (record.h), its bottom-of-pipe writes below tell it that
    // work is finished - so it must be: wait for the submission first (VIctory waits for every
    // submission too). A removed device completes every fence, so this cannot hang forever.
    if (recording_on() && g_pcDevice) {
        if (!q->done) {
            ID3D12Fence* f = nullptr;
            if (SUCCEEDED(g_pcDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&f)) &&
                InterlockedCompareExchangePointer((void* volatile*)&q->done, f, nullptr) != nullptr)
                f->Release();
        }
        if (q->done) {
            const UINT64 v = (UINT64)InterlockedIncrement64(&q->doneValue);
            q->real->Signal(q->done, v);
            if (q->done->GetCompletedValue() < v) q->done->SetEventOnCompletion(v, nullptr);  // blocks until done
            report_removed("ExecuteCommandLists (after the GPU ran the game's work)");
        }
    }
    tail_watch("while the GPU ran the submission", n, lists);
    const LONG64 t3 = now_us();
    // The lists' bottom-of-pipe writes and memory copies, in order (command_list.h).
    for (UINT i = 0; i < n; i++) run_deferred(lists[i]);
    tail_watch("by the submission's deferred writes/copies", n, lists);
    const LONG64 t4 = now_us();
    InterlockedAdd64(&g_time[kTimeCbv], t1 - t0);
    InterlockedAdd64(&g_time[kTimeTex], t2 - t1);
    InterlockedAdd64(&g_time[kTimeGpu], t3 - t2);
    InterlockedAdd64(&g_time[kTimeDeferred], t4 - t3);
    InterlockedIncrement64(&g_time[kTimeSubmissions]);
}

// Frame pacing (Xbox-only, set up by the function at game+0x247ab10). The game turns the display
// refresh rate into a frame interval and calls:
//   #78 SetFrameIntervalX(output = NULL, lengthInMicroseconds, periodInIntervals, flags)
//   #79 ScheduleFrameEventX(type, offsetInMicroseconds, output = NULL, flags)
// A failure aborts startup. PC has no equivalent (pacing happens at present time), so the values
// are recorded for the frame-event timer the game will wait on later.
volatile LONG g_frameIntervalUs = 16667, g_framePeriod = 1;

HRESULT WINAPI Device_SetFrameIntervalX(void*, void* output, UINT lengthUs, UINT period, UINT flags) {
    if (lengthUs) InterlockedExchange(&g_frameIntervalUs, (LONG)lengthUs);
    if (period) InterlockedExchange(&g_framePeriod, (LONG)period);
    lh::log("device #78 SetFrameIntervalX(output %p, length %u us, period %u, flags 0x%x) -> S_OK", output, lengthUs,
            period, flags);
    return S_OK;
}

HRESULT WINAPI Device_ScheduleFrameEventX(void*, uint64_t type, uint64_t offsetUs, uint64_t output, uint64_t flags) {
    lh::log("device #79 ScheduleFrameEventX(type %llu, offset %llu us, output 0x%llx, flags 0x%llx) -> S_OK", type,
            offsetUs, output, flags);
    return S_OK;
}

// device #80 WaitFrameEventX(kind, timeoutMs, list, flags, &token) and #81
// GetFrameStatisticsX(token, kinds, &count, out): the console's frame clock (VIctory
// crates/victory-gpu/src/frame.rs wait/statistics). Ticks are absolute (start + whole
// intervals) so lateness never accumulates; a wait for a tick that already passed ends at once
// on that tick; a wait longer than the time-out sleeps the time-out and returns S_FALSE. The
// origin event (kind 0) hands out the frame token (frames counted), also on a time-out when
// flags & 2. Interval: 60 Hz (LH_FRAME_US overrides), not the console's 30 Hz request - the PC
// paces at present time.
LONG64 g_frameLast[8];
volatile LONG64 g_frameToken = 0;
SRWLOCK g_frameLock = SRWLOCK_INIT;

uint64_t frame_interval_ns() {
    static uint64_t ns = [] {
        char v[32];
        DWORD n = GetEnvironmentVariableA("LH_FRAME_US", v, sizeof(v));
        uint64_t us = n && n < sizeof(v) ? strtoull(v, nullptr, 10) : 0;
        return (us ? us : 16667) * 1000ull;
    }();
    return ns;
}
uint64_t now_ns() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    static LARGE_INTEGER start = [] { LARGE_INTEGER x; QueryPerformanceCounter(&x); return x; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)((double)(t.QuadPart - start.QuadPart) * 1e9 / (double)f.QuadPart);
}
void precise_sleep_ns(uint64_t ns) {
    if (!ns) return;
    thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(ns / 100);
        if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(timer, INFINITE);
            return;
        }
    }
    Sleep((DWORD)(ns / 1000000));
}

HRESULT WINAPI Device_WaitFrameEventX(void*, UINT kind, UINT timeoutMs, void*, UINT flags, uint64_t* token) {
    const uint64_t interval = frame_interval_ns(), now = now_ns(), limit = (uint64_t)timeoutMs * 1000000ull;
    LONG64& last = g_frameLast[kind < 8 ? kind : 7];
    uint64_t tick = now / interval + 1;
    AcquireSRWLockShared(&g_frameLock);
    const uint64_t prev = (uint64_t)last;
    ReleaseSRWLockShared(&g_frameLock);
    if (tick < prev + 1) tick = prev + 1;
    uint64_t at = tick * interval, wait = at > now ? at - now : 0;
    if (limit >= wait && tick > prev + 1) {  // the event happened since the last wait ended
        tick--;
        wait = 0;
    }
    HRESULT hr;
    if (wait > limit) {
        precise_sleep_ns(limit);
        hr = S_FALSE;
    } else {
        precise_sleep_ns(wait);
        AcquireSRWLockExclusive(&g_frameLock);
        if ((LONG64)tick > last) last = (LONG64)tick;
        ReleaseSRWLockExclusive(&g_frameLock);
        hr = S_OK;
    }
    if (kind == 0 && (hr == S_OK || (flags & 2))) {
        LONG64 frame = InterlockedIncrement64(&g_frameToken);
        if (token) *token = (uint64_t)frame;
        if (frame == 1 || frame == 60 || frame == 600 || frame % 3600 == 0)
            lh::log("device #80 WaitFrameEventX: frame %lld begun", (long long)frame);
    }
    return hr;
}
HRESULT WINAPI Device_GetFrameStatisticsX(void*, uint64_t, UINT, UINT* count, void*) {
    if (count) *count = 0;
    return S_OK;
}

// device #74: called right after the game maps physical pages into its GPU view
// (game+0x1e6c2bb) as (address, page count, &handle) - the Xbox page-pool registration used for
// tiled/sparse resources. On PC that memory is already ours through xmem's mapping; hand out a
// handle and remember the range for the tiled-resource work later.
volatile LONG64 g_nextPagePool = 1;
HRESULT WINAPI Device_RegisterPagePoolX(void*, void* address, UINT pages, uint64_t* handle) {
    uint64_t h = (uint64_t)InterlockedIncrement64(&g_nextPagePool);
    if (handle) *handle = h;
    lh::log("device #74 RegisterPagePoolX(%p, %u pages = %u MB) -> handle %llu", address, pages, pages >> 4,
            (unsigned long long)h);
    return S_OK;
}

// device #39 CreateQueryHeap(desc {type, count, nodeMask}, riid, &heap) - same as PC (game+0x2481b2b)
HRESULT WINAPI Device_CreateQueryHeap(void* self, const D3D12_QUERY_HEAP_DESC* desc, REFIID, void** out) {
    if (!out || !desc) return E_POINTER;
    *out = nullptr;
    D3D12_QUERY_HEAP_DESC pc = *desc;
    pc.NodeMask = 0;
    ID3D12QueryHeap* heap = nullptr;
    HRESULT hr = data<DeviceData>(self)->real->CreateQueryHeap(&pc, __uuidof(ID3D12QueryHeap), (void**)&heap);
    lh::log("device #39 CreateQueryHeap(type %d, count %u) -> 0x%08lX", (int)desc->Type, desc->Count, (unsigned long)hr);
    return FAILED(hr) ? hr : wrap<UnknownData>("ID3D12QueryHeap (Xbox)", g_sigVt, heap, out);
}

// device #15 GetDescriptorHandleIncrementSize(type) - PC values. The game asks for types 0-4;
// PC has four heap types, so type 4 reuses the CBV/SRV/UAV size.
UINT WINAPI Device_GetDescriptorHandleIncrementSize(void* self, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    D3D12_DESCRIPTOR_HEAP_TYPE t = (unsigned)type < 4 ? type : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    UINT size = data<DeviceData>(self)->real->GetDescriptorHandleIncrementSize(t);
    lh::log("device #15 GetDescriptorHandleIncrementSize(%d) -> %u", (int)type, size);
    return size;
}

// device #41 CreateCommandSignature(desc, rootSignature, riid, &signature) - same as PC
HRESULT WINAPI Device_CreateCommandSignature(void* self, const D3D12_COMMAND_SIGNATURE_DESC* desc, void* root, REFIID,
                                             void** out) {
    if (!out || !desc) return E_POINTER;
    *out = nullptr;
    ID3D12CommandSignature* sig = nullptr;
    HRESULT hr = data<DeviceData>(self)->real->CreateCommandSignature(desc, (ID3D12RootSignature*)real_of(root),
                                                                      __uuidof(ID3D12CommandSignature), (void**)&sig);
    lh::log("device #41 CreateCommandSignature(stride %u, %u arguments, first type %d) -> 0x%08lX", desc->ByteStride,
            desc->NumArgumentDescs, desc->NumArgumentDescs ? (int)desc->pArgumentDescs[0].Type : -1, (unsigned long)hr);
    if (FAILED(hr)) {
        // Xbox-only argument types have no PC equivalent yet: hand back a stand-in so startup continues.
        *out = lh::make_probe("ID3D12CommandSignature (Xbox, stand-in)");
        return *out ? S_OK : E_OUTOFMEMORY;
    }
    return wrap<UnknownData>("ID3D12CommandSignature (Xbox)", g_sigVt, sig, out);
}

// ------------------------------------------------------------------ DXGI (display information)
// After setting up queues the game (game+0x2481ca0) asks the device for IDXGIDevice, then calls
// IDXGIDevice::GetAdapter (slot 7) and IDXGIAdapter::EnumOutputs(0) (slot 7) to read the display
// modes and refresh rate. A PC D3D12 device has no IDXGIDevice, so Lockhart provides one that
// returns the real DXGI adapter of the device's GPU. On laptops the built-in screen is usually
// wired to the integrated GPU, so the discrete GPU reports no outputs: EnumOutputs then falls
// back to the output of whichever adapter actually drives the display.
struct DxgiAdapterData {
    IDXGIAdapter1* real;
};
struct DxgiDeviceData {
    void* adapterWrapper;
};
void** g_dxgiDeviceVt;
void** g_dxgiAdapterVt;
const IID kIID_IDXGIDevice = {0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};

IDXGIFactory1* dxgi_factory() {
    static IDXGIFactory1* f = [] {
        typedef HRESULT(WINAPI * Fn)(REFIID, void**);
        HMODULE m = LoadLibraryW(L"dxgi.dll");
        auto create = m ? (Fn)GetProcAddress(m, "CreateDXGIFactory1") : nullptr;
        IDXGIFactory1* out = nullptr;
        if (!create || FAILED(create(__uuidof(IDXGIFactory1), (void**)&out))) lh::log("dxgi: CreateDXGIFactory1 failed");
        return out;
    }();
    return f;
}

IDXGIAdapter1* adapter_for_luid(LUID luid) {
    IDXGIFactory1* f = dxgi_factory();
    if (!f) return nullptr;
    IDXGIAdapter1* a = nullptr;
    for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        if (d.AdapterLuid.LowPart == luid.LowPart && d.AdapterLuid.HighPart == luid.HighPart) {
            lh::log("dxgi: device GPU is \"%ls\" (%llu MB dedicated video memory)", d.Description,
                    (unsigned long long)(d.DedicatedVideoMemory >> 20));
            return a;
        }
        a->Release();
    }
    return nullptr;
}

IDXGIAdapter1* adapter_of(void* w) { return data<DxgiAdapterData>(w)->real; }

HRESULT WINAPI Adapter_SetPrivateData(void* s, REFGUID g, UINT n, const void* p) { return adapter_of(s)->SetPrivateData(g, n, p); }
HRESULT WINAPI Adapter_SetPrivateDataInterface(void* s, REFGUID g, const IUnknown* u) { return adapter_of(s)->SetPrivateDataInterface(g, u); }
HRESULT WINAPI Adapter_GetPrivateData(void* s, REFGUID g, UINT* n, void* p) { return adapter_of(s)->GetPrivateData(g, n, p); }
HRESULT WINAPI Adapter_GetParent(void* s, REFIID riid, void** out) { return adapter_of(s)->GetParent(riid, out); }
HRESULT WINAPI Adapter_GetDesc(void* s, DXGI_ADAPTER_DESC* d) { return adapter_of(s)->GetDesc(d); }
HRESULT WINAPI Adapter_CheckInterfaceSupport(void* s, REFGUID g, LARGE_INTEGER* v) { return adapter_of(s)->CheckInterfaceSupport(g, v); }
HRESULT WINAPI Adapter_GetDesc1(void* s, DXGI_ADAPTER_DESC1* d) { return adapter_of(s)->GetDesc1(d); }

HRESULT WINAPI Adapter_EnumOutputs(void* s, UINT index, IDXGIOutput** out) {
    if (!out) return E_POINTER;
    HRESULT hr = adapter_of(s)->EnumOutputs(index, out);
    if (SUCCEEDED(hr) || index != 0) return hr;
    // No screen on the game's GPU (typical for laptops): use the first output of any adapter.
    IDXGIFactory1* f = dxgi_factory();
    IDXGIAdapter1* a = nullptr;
    for (UINT i = 0; f && f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
        HRESULT r = a->EnumOutputs(0, out);
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        a->Release();
        if (SUCCEEDED(r)) {
            lh::log("dxgi: game GPU has no display output; using the screen attached to \"%ls\"", d.Description);
            return r;
        }
    }
    lh::log("dxgi: no display output found on any adapter");
    return hr;
}

HRESULT WINAPI DxgiDevice_GetAdapter(void* s, void** out) {
    if (!out) return E_POINTER;
    *out = data<DxgiDeviceData>(s)->adapterWrapper;
    return *out ? S_OK : DXGI_ERROR_NOT_FOUND;
}
HRESULT WINAPI DxgiDevice_GetParent(void* s, REFIID, void** out) { return DxgiDevice_GetAdapter(s, out); }

HRESULT WINAPI Device_QueryInterface(void* self, REFIID riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (memcmp(&riid, &kIID_IDXGIDevice, sizeof(IID)) == 0) {
        static void* dxgiDevice = [](void* dev) -> void* {
            ID3D12Device* real = data<DeviceData>(dev)->real;
            IDXGIAdapter1* adapter = real ? adapter_for_luid(real->GetAdapterLuid()) : nullptr;
            if (!adapter) return nullptr;
            g_dxgiAdapterVt = lh::probe_vtable_copy();
            g_dxgiAdapterVt[3] = (void*)&Adapter_SetPrivateData;
            g_dxgiAdapterVt[4] = (void*)&Adapter_SetPrivateDataInterface;
            g_dxgiAdapterVt[5] = (void*)&Adapter_GetPrivateData;
            g_dxgiAdapterVt[6] = (void*)&Adapter_GetParent;
            g_dxgiAdapterVt[7] = (void*)&Adapter_EnumOutputs;
            g_dxgiAdapterVt[8] = (void*)&Adapter_GetDesc;
            g_dxgiAdapterVt[9] = (void*)&Adapter_CheckInterfaceSupport;
            g_dxgiAdapterVt[10] = (void*)&Adapter_GetDesc1;
            void* aw = lh::make_probe_object("IDXGIAdapter (Xbox)", g_dxgiAdapterVt, sizeof(DxgiAdapterData));
            if (!aw) return nullptr;
            data<DxgiAdapterData>(aw)->real = adapter;
            g_dxgiDeviceVt = lh::probe_vtable_copy();
            g_dxgiDeviceVt[6] = (void*)&DxgiDevice_GetParent;
            g_dxgiDeviceVt[7] = (void*)&DxgiDevice_GetAdapter;
            void* dw = lh::make_probe_object("IDXGIDevice (Xbox)", g_dxgiDeviceVt, sizeof(DxgiDeviceData));
            if (dw) data<DxgiDeviceData>(dw)->adapterWrapper = aw;
            return dw;
        }(self);
        *out = dxgiDevice;
        lh::log("device QueryInterface(IDXGIDevice) -> %s", dxgiDevice ? "Lockhart DXGI device" : "FAILED");
        return dxgiDevice ? S_OK : E_NOINTERFACE;
    }
    auto g = (const uint8_t*)&riid;
    lh::log("device QueryInterface({%08lX-%04X-%04X-%02X%02X-...}) -> E_NOINTERFACE", *(const unsigned long*)g,
            *(const unsigned short*)(g + 4), *(const unsigned short*)(g + 6), g[8], g[9]);
    return E_NOINTERFACE;
}

// ------------------------------------------------------------------ resources at game addresses
// Xbox device #133 (game+0x1e8684c): CreatePlacedResourceX(address, desc, state, clear, riid, out)
// creates a resource at an address in memory the game allocated with xmem - on Xbox the CPU and
// GPU share memory, so the game decides where every buffer lives. The desc is the PC
// D3D12_RESOURCE_DESC layout (seen: BUFFER, width = pool size, ROW_MAJOR, flags 0x20004, where
// 0x4 is ALLOW_UNORDERED_ACCESS and 0x20000 is Xbox-only); the state 0xFFFFFFFF has no PC meaning.
//
// PC equivalent: every block of "physical pages" xmem hands out is a pagefile section, so the GPU
// gets a heap over that same section (ID3D12Device3::OpenExistingHeapFromFileMapping) and the
// resource is placed at the matching offset. GPU and game then share the bytes, as on Xbox.
// Such heaps live in system memory (correct first; hot resources can move to VRAM later).
// ---- formats: what PC D3D12 accepts where the console is lenient --------------------------
// The console lets a view reinterpret a texture in any format of the same size (the debug layer
// removed the device for an R9G9B9E5 view of an R32_UINT texture); PC only allows formats of the
// texture's own family. And PC only lets shaders read a depth texture created typeless.
// So, as VIctory does (resource.rs DEPTH_FORMATS, descriptor::host::fits):
//   * depth textures shaders may read are created typeless,
//   * a view in another family than its texture is made in the texture's format (logged once),
//   * views of those typeless textures get the format they need (depth for DSVs, a readable
//     colour format for SRVs), also when the game passes no description.
UINT format_family(UINT f) {
    struct R { UINT lo, hi, family; };
    static const R kFam[] = {{1, 4, 1},    {5, 8, 5},    {9, 14, 9},   {15, 18, 15}, {19, 22, 19}, {23, 25, 23},
                             {27, 32, 27}, {33, 38, 33}, {39, 43, 39}, {44, 47, 44}, {48, 52, 48}, {53, 59, 53},
                             {60, 64, 60}, {70, 72, 70}, {73, 75, 73}, {76, 78, 76}, {79, 81, 79}, {82, 84, 82},
                             {87, 87, 90}, {88, 88, 92}, {90, 91, 90}, {92, 93, 92}, {94, 96, 94}, {97, 99, 97}};
    for (const R& r : kFam)
        if (f >= r.lo && f <= r.hi) return r.family;
    return f;
}
bool is_typeless(UINT f) {
    static const UINT kTypeless[] = {1, 5, 9, 15, 19, 23, 27, 33, 39, 44, 48, 53, 60, 70, 73, 76, 79, 82, 90, 92, 94, 97};
    for (UINT t : kTypeless)
        if (f == t) return true;
    return false;
}
// depth format -> (typeless family, readable SRV format)
struct DepthFormat { UINT depth, typeless, readable; };
const DepthFormat kDepth[] = {{20, 19, 21}, {40, 39, 41}, {45, 44, 46}, {55, 53, 56}};
const DepthFormat* depth_by_depth(UINT f) {
    for (const auto& d : kDepth)
        if (d.depth == f) return &d;
    return nullptr;
}
const DepthFormat* depth_by_typeless(UINT f) {
    for (const auto& d : kDepth)
        if (d.typeless == f) return &d;
    return nullptr;
}
// Xbox-only DXGI formats (d3d12_x.h / dxgiformat_x.h extensions after the PC list) -> the
// nearest PC format. Seen: 118 (D16_UNORM_S8_UINT) as a 1024x1024 depth target - PC calls the
// number "unrecognized", the fallback failed and the game asserted (game+0x131a2ad).
//   116 R10G10B10_7E3_A2_FLOAT, 117 R10G10B10_6E4_A2_FLOAT -> R16G16B16A16_FLOAT (HDR colour)
//   118 D16_UNORM_S8_UINT -> D24_UNORM_S8_UINT, 119 R16_UNORM_X8_TYPELESS -> R24_UNORM_X8_TYPELESS,
//   120 X16_TYPELESS_G8_UINT -> X24_TYPELESS_G8_UINT
//   189 R10G10B10_SNORM_A2_UNORM -> R10G10B10A2_UNORM, 190 R4G4_UNORM -> R8G8_UNORM
// The texel size can differ; such textures live in their own PC memory, not the console's.
UINT pc_format(UINT f) {
    switch (f) {
        case 116: case 117: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case 118: return DXGI_FORMAT_D24_UNORM_S8_UINT;
        case 119: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case 120: return DXGI_FORMAT_X24_TYPELESS_G8_UINT;
        case 189: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case 190: return DXGI_FORMAT_R8G8_UNORM;
        default: return f;
    }
}
void note_xbox_format(UINT f) {
    static volatile LONG seen[256] = {};
    if (f < 256 && pc_format(f) != f && InterlockedExchange(&seen[f], 1) == 0)
        lh::log("  Xbox-only format %u -> PC format %u", f, pc_format(f));
}
// The description a texture is created with on PC (every creation path and size query).
void host_texture_desc(D3D12_RESOURCE_DESC& d) {
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return;
    note_xbox_format((UINT)d.Format);
    d.Format = (DXGI_FORMAT)pc_format((UINT)d.Format);
    // Xbox swizzle modes (0x100 | mode) and the 64 KB swizzles PC drivers rarely support.
    if (d.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN) d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    if (d.SampleDesc.Count == 0) d.SampleDesc.Count = 1, d.SampleDesc.Quality = 0;
    // PC refuses more mips than the size allows (console descs sometimes over-ask).
    UINT64 big = d.Width > d.Height ? d.Width : d.Height;
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && d.DepthOrArraySize > big) big = d.DepthOrArraySize;
    UINT maxMips = 1;
    while (big > 1) big >>= 1, maxMips++;
    if (d.MipLevels > maxMips) d.MipLevels = (decltype(d.MipLevels))maxMips;
    // Usage flags the format cannot have on this GPU (render target / depth / UAV) are dropped:
    // PC fails the whole resource; the console just never uses them that way.
    if (ID3D12Device* dev = g_pcDevice) {
        // Typeless formats report almost no support; ask about the typed member that would be used
        // (the depth format for depth families). Other typeless formats are left alone.
        UINT f = (UINT)d.Format;
        if (is_typeless(f)) {
            const DepthFormat* df = depth_by_typeless(f);
            f = (df && (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) ? df->depth : 0;
        }
        static uint32_t support[256][2];  // [format] = {Support1, Support1 known}
        if (f && f < 256) {
            if (!support[f][1]) {
                D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{};
                fs.Format = (DXGI_FORMAT)f;
                support[f][0] = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof fs)) ? (uint32_t)fs.Support1 : ~0u;
                support[f][1] = 1;
            }
            const uint32_t s1 = support[f][0];
            UINT drop = 0;
            if ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) && !(s1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)) drop |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            if ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && !(s1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW)) drop |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && !(s1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL)) drop |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            // A multisampled texture must keep render-target or depth usage on PC.
            if (d.SampleDesc.Count > 1 &&
                !((d.Flags & ~drop) & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)))
                drop &= ~(UINT)(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
            if (drop) {
                static volatile LONG n = 0;
                if (InterlockedIncrement(&n) <= 20) lh::log("  texture format %u: dropping usage flags 0x%x this GPU does not support for it", f, drop);
                d.Flags = (D3D12_RESOURCE_FLAGS)(d.Flags & ~drop);
            }
        }
    }
    if ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && !(d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
        if (const DepthFormat* df = depth_by_depth((UINT)d.Format)) d.Format = (DXGI_FORMAT)df->typeless;
    // record.h: render targets and UAV textures stay in COMMON and are promoted to any use
    // (VIctory keeps host textures in COMMON and ignores the title's layouts). PC allows that
    // only without depth and multisampling; those textures are moved by record.h instead.
    if (recording_on() && (d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) &&
        !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && d.SampleDesc.Count == 1)
        d.Flags = (D3D12_RESOURCE_FLAGS)(d.Flags | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
}
// The optimized clear value for a PC texture: only for render-target/depth textures, in the
// format PC expects (Xbox-only formats mapped; a depth texture made typeless takes its depth
// format). nullptr when there should be none.
const D3D12_CLEAR_VALUE* host_clear(const D3D12_CLEAR_VALUE* clear, const D3D12_RESOURCE_DESC& pc, D3D12_CLEAR_VALUE* tmp) {
    if (!clear || pc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        !(pc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)))
        return nullptr;
    *tmp = *clear;
    tmp->Format = (DXGI_FORMAT)pc_format((UINT)clear->Format);
    if (const DepthFormat* df = depth_by_typeless((UINT)pc.Format)) tmp->Format = (DXGI_FORMAT)df->depth;
    else if (is_typeless((UINT)tmp->Format) || tmp->Format == DXGI_FORMAT_UNKNOWN) return nullptr;
    return tmp;
}
void log_last_debug_messages(int count) {
    ID3D12InfoQueue* q = nullptr;
    if (!g_pcDevice || FAILED(g_pcDevice->QueryInterface(__uuidof(ID3D12InfoQueue), (void**)&q))) return;
    UINT64 n = q->GetNumStoredMessages();
    for (UINT64 i = n > (UINT64)count ? n - count : 0; i < n; i++) {
        SIZE_T len = 0;
        q->GetMessage(i, nullptr, &len);
        std::vector<uint8_t> buf(len);
        auto m = (D3D12_MESSAGE*)buf.data();
        if (SUCCEEDED(q->GetMessage(i, m, &len))) lh::log("    d3d12 debug: %s", m->pDescription);
    }
    q->Release();
}
void note_format_fix(const char* kind, UINT view, UINT own, UINT used) {
    static SRWLOCK lock = SRWLOCK_INIT;
    static std::vector<uint64_t>* seen = new std::vector<uint64_t>;
    uint64_t key = ((uint64_t)view << 32) | (own << 8) | (uint64_t)(kind[0]);
    AcquireSRWLockExclusive(&lock);
    bool first = seen->size() < 256 && std::find(seen->begin(), seen->end(), key) == seen->end();
    if (first) seen->push_back(key);
    ReleaseSRWLockExclusive(&lock);
    if (first) lh::log("  %s view format %u on a texture of format %u: PC needs %u (console reinterpretation)", kind, view, own, used);
}
// The format a view of `r` must use. kind: 'S' SRV, 'U' UAV, 'R' RTV, 'D' DSV.
UINT host_view_format(ID3D12Resource* r, UINT view, char kind) {
    note_xbox_format(view);
    view = pc_format(view);
    if (!r) return view;
    D3D12_RESOURCE_DESC rd = r->GetDesc();
    if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return view;
    const UINT own = (UINT)rd.Format;
    if (const DepthFormat* df = depth_by_typeless(own)) {  // a depth texture we made typeless
        UINT want = kind == 'D' ? df->depth : df->readable;
        if (view == 0 || view == df->depth || format_family(view) != df->typeless) return want;
        return view;  // e.g. R32_FLOAT for D32: fine
    }
    if (view == 0) return 0;
    if (format_family(view) == format_family(own) && !(view == own && is_typeless(view) && kind != 'D')) return view;
    UINT used = is_typeless(own) ? view : own;
    if (used != view) note_format_fix(kind == 'S' ? "SRV" : kind == 'U' ? "UAV" : kind == 'R' ? "RTV" : "DSV", view, own, used);
    return used;
}

struct ResourceData {
    ID3D12Resource* real;
    uint64_t xboxAddress;  // what the game believes is the resource's GPU address
    D3D12_RESOURCE_DESC desc;
    bool committed;        // PC-owned memory (Map goes to the real resource)
    void* cpu;             // committed but not CPU-mappable on PC: the memory Map hands out
    int mappable;          // committed: 0 not asked yet, 1 PC can Map it, 2 it cannot (objects start zeroed)
    uint64_t realOffset;   // buffers in place: where the game's buffer starts inside `real` (a window)
    bool segmented;        // a buffer over several runs of physical pages: one PC buffer per run, each in
                           // g_gpuRanges; `real` is the first (segment_at finds the others)
    // Lifetime (Resource_AddRef / Resource_Release): references beyond the first; -1 once the
    // game let go of it. The segments and their game addresses, to take them out of g_gpuRanges.
    volatile LONG extraRefs;
    ID3D12Resource** segs;
    uint64_t* segAt;
    UINT segCount;
};
void** g_resourceVt;
SRWLOCK g_heapLock = SRWLOCK_INIT;

// Xbox GPU address -> PC GPU address, for every resource created at a game address. The game
// puts its own (Xbox) addresses into views and commands; these get translated here.
struct GpuRange { uint64_t size; uint64_t pcGpu; ID3D12Resource* res; uint64_t realOffset; };
SRWLOCK g_gpuLock = SRWLOCK_INIT;
std::map<uint64_t, GpuRange> g_gpuRanges;
// The PC resource containing an Xbox address, and the offset into it.
ID3D12Resource* resource_at(uint64_t xbox, uint64_t* offset) {
    ID3D12Resource* r = nullptr;
    AcquireSRWLockShared(&g_gpuLock);
    auto it = g_gpuRanges.upper_bound(xbox);
    if (it != g_gpuRanges.begin()) {
        --it;
        if (xbox - it->first < it->second.size) {
            r = it->second.res;
            *offset = xbox - it->first + it->second.realOffset;
        }
    }
    ReleaseSRWLockShared(&g_gpuLock);
    return r;
}
ResourceData* res_of(void* w);
// The PC buffer holding byte `at` of a game buffer, the offset there and the bytes left in it
// (segmented buffers: the run's own buffer; others: `real` at its window offset).
ID3D12Resource* segment_at(void* res, uint64_t at, uint64_t* offset, uint64_t* left) {
    ResourceData* d = res_of(res);
    if (!d->segmented) {
        *offset = d->realOffset + at;
        *left = d->real ? d->real->GetDesc().Width - *offset : 0;
        return d->real;
    }
    const uint64_t a = d->xboxAddress + at;
    ID3D12Resource* r = nullptr;
    AcquireSRWLockShared(&g_gpuLock);
    auto it = g_gpuRanges.upper_bound(a);
    if (it != g_gpuRanges.begin()) {
        --it;
        if (a - it->first < it->second.size) {
            r = it->second.res;
            *offset = a - it->first + it->second.realOffset;
            *left = it->second.size - (a - it->first);
        }
    }
    ReleaseSRWLockShared(&g_gpuLock);
    return r;
}
volatile LONG64 g_windowAddresses = 0;  // pc_gpu_address answers that came from a window
uint64_t pc_gpu_address(uint64_t xbox) {
    if (!xbox) return 0;
    uint64_t r = 0;
    bool inResource = false;
    AcquireSRWLockShared(&g_gpuLock);
    auto it = g_gpuRanges.upper_bound(xbox);
    if (it != g_gpuRanges.begin()) {
        --it;
        inResource = xbox - it->first < it->second.size;
        if (inResource && it->second.pcGpu) r = it->second.pcGpu + (xbox - it->first);
    }
    ReleaseSRWLockShared(&g_gpuLock);
    if (!r && !inResource && g_pcDevice) {
        // Not a resource of the game's: on the console any memory is GPU memory (per-frame
        // constants, for one, are often written straight into a CPU allocation). If it is the
        // game's private memory, a window over it serves (window_for).
        uint64_t offset = 0;
        const char* why = nullptr;
        if (ID3D12Resource* w = window_for(g_pcDevice, xbox, 1, &offset, &why)) {
            InterlockedIncrement64(&g_windowAddresses);
            return w->GetGPUVirtualAddress() + offset;
        }
        static volatile LONG n = 0;
        if (InterlockedIncrement(&n) <= 20) {
            MEMORY_BASIC_INFORMATION mb{};
            VirtualQuery((void*)xbox, &mb, sizeof(mb));
            lh::log("d3d12: GPU address 0x%llx is in no known resource, and no window: %s (memory: state 0x%lx, type 0x%lx, "
                    "protect 0x%lx, region %p +0x%llx)", xbox, why ? why : "?", (unsigned long)mb.State, (unsigned long)mb.Type,
                    (unsigned long)mb.Protect, mb.BaseAddress, (unsigned long long)mb.RegionSize);
            typedef void(WINAPI * DescribeFn)(const void*, uint64_t);
            if (auto describe = (DescribeFn)GetProcAddress(GetModuleHandleW(L"xmem.dll"), "LockhartDescribe")) describe((void*)xbox, 0x10000);
        }
        return 0;
    }
    if (!r && !inResource) {
        static volatile LONG n = 0;
        if (InterlockedIncrement(&n) <= 20) lh::log("d3d12: GPU address 0x%llx is not inside any known resource", xbox);
    }
    return r;
}
std::map<HANDLE, ID3D12Heap*> g_sectionHeaps;

typedef BOOL(WINAPI* LookupFn)(const void*, HANDLE*, uint64_t*, uint64_t*, uint64_t*);
LookupFn xmem_lookup() {
    static LookupFn f = (LookupFn)GetProcAddress(GetModuleHandleW(L"xmem.dll"), "LockhartLookup");
    return f;
}

ID3D12Heap* heap_for_section(ID3D12Device* dev, HANDLE section) {
    AcquireSRWLockExclusive(&g_heapLock);
    ID3D12Heap* h = g_sectionHeaps[section];
    if (!h) {
        ID3D12Device3* dev3 = nullptr;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12Device3), (void**)&dev3))) {
            HRESULT hr = dev3->OpenExistingHeapFromFileMapping(section, __uuidof(ID3D12Heap), (void**)&h);
            if (FAILED(hr)) lh::log("d3d12: OpenExistingHeapFromFileMapping failed 0x%08lX", (unsigned long)hr);
            dev3->Release();
        } else {
            lh::log("d3d12: ID3D12Device3 not available (needs Windows 10 1709+ and a current driver)");
        }
        g_sectionHeaps[section] = h;
    }
    ReleaseSRWLockExclusive(&g_heapLock);
    return h;
}

ResourceData* res_of(void* w) { return data<ResourceData>(w); }
// On the console every resource lives in memory the CPU can see, so the game Maps default-heap
// buffers and textures too. On PC, Map of a default-heap resource (or of a texture with the
// usual unknown layout) is invalid - and it removed the device (the game then asserted on
// 0x887A0005 at game+0xba37b8). Such resources get CPU memory of their own instead: the game
// memory the Xbox runtime would have used (#127 accounts it) or a private block.
// shortcut: what the game writes there does not reach the GPU copy yet (as with the other
// resources that live in separate GPU memory).
SRWLOCK g_mapLock = SRWLOCK_INIT;
UINT subresource_count(const D3D12_RESOURCE_DESC& d);
bool pc_can_map(ID3D12Resource* r) {
    D3D12_HEAP_PROPERTIES hp{};
    D3D12_HEAP_FLAGS hf{};
    if (FAILED(r->GetHeapProperties(&hp, &hf))) return false;
    D3D12_RESOURCE_DESC d = r->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && d.Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR) return false;
    if (hp.Type == D3D12_HEAP_TYPE_UPLOAD || hp.Type == D3D12_HEAP_TYPE_READBACK) return true;
    if (hp.Type == D3D12_HEAP_TYPE_CUSTOM) return hp.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
    return false;
}
HRESULT WINAPI Resource_Map(void* self, UINT sub, const D3D12_RANGE* range, void** out) {
    ResourceData* d = res_of(self);
    if (d->committed) {
        if (!d->mappable) d->mappable = pc_can_map(d->real) ? 1 : 2;
        if (d->mappable == 1) {
            HRESULT hr = d->real->Map(sub, range, out);
            if (FAILED(hr)) report_removed("Map");
            return hr;
        }
        AcquireSRWLockExclusive(&g_mapLock);
        if (!d->cpu) {
            D3D12_RESOURCE_DESC rd = d->real->GetDesc();
            UINT64 bytes = rd.Width;
            if (rd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && g_pcDevice)
                g_pcDevice->GetCopyableFootprints(&rd, 0, subresource_count(rd), 0, nullptr, nullptr, nullptr, &bytes);
            d->cpu = VirtualAlloc(nullptr, (SIZE_T)((bytes + 0xFFFF) & ~0xFFFFull), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            static volatile LONG n = 0;
            if (InterlockedIncrement(&n) <= 10)
                lh::log("Map of a resource PC cannot map (dim %d, %llu bytes) -> CPU memory %p", (int)rd.Dimension, bytes, d->cpu);
        }
        ReleaseSRWLockExclusive(&g_mapLock);
        if (!d->cpu) return E_OUTOFMEMORY;
        UINT64 at = 0;
        D3D12_RESOURCE_DESC rd = d->real->GetDesc();
        if (sub && rd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && g_pcDevice) {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
            g_pcDevice->GetCopyableFootprints(&rd, sub, 1, 0, &fp, nullptr, nullptr, nullptr);
            at = fp.Offset;
        }
        if (out) *out = (uint8_t*)d->cpu + at;
        return S_OK;
    }
    // The game's own view of the memory is the resource: hand back its address.
    if (out) *out = (void*)res_of(self)->xboxAddress;
    return S_OK;
}
void WINAPI Resource_Unmap(void* self, UINT sub, const D3D12_RANGE* range) {
    if (res_of(self)->committed && res_of(self)->mappable == 1) res_of(self)->real->Unmap(sub, range);
}
D3D12_RESOURCE_DESC* WINAPI Resource_GetDesc(D3D12_RESOURCE_DESC* ret, void* self) {  // struct return, Xbox-style
    order_sret(ret, self);
    *ret = res_of(self)->desc;
    return ret;
}
uint64_t WINAPI Resource_GetGPUVirtualAddress(void* self) { return res_of(self)->xboxAddress; }

// ---- buffers in the game's private memory, in place ------------------------------------------
// Most of the game's placed resources lie in ordinary private memory (XMemAlloc / XMemVirtualAlloc,
// not physical pages), which no section heap covers: they got separate GPU memory the game's
// writes never reach. A buffer there can be the game's own bytes: D3D12 opens a heap on memory
// the process already has, and a buffer placed in it is read and written by the GPU directly
// (over PCIe). VIctory inplace.rs, measured: OpenExistingHeapFromAddress1 (ID3D12Device13) takes
// any committed part of an allocation whose pages share one protection; OpenExistingHeapFromAddress
// only a whole allocation by its base; the heap is 64 KB aligned and cross-adapter shared, so the
// buffer needs ALLOW_CROSS_ADAPTER; opening locks the pages in RAM; while open, the game cannot
// decommit, free or protect those pages (error 87 - xmem logs such failures). Textures need the
// console's tiling undone first: not in place.
// Buffers rarely start on a 64 KB boundary (the game suballocates them) and a placed buffer must,
// so the GPU buffer is a "window": one buffer over a stretch of the game's memory (up to
// kWindowMax, 64 KB aligned, inside memory committed alike), shared by every game buffer in it;
// each game buffer is that window at an offset (ResourceData::realOffset), which views, copies
// and addresses take into account.
constexpr uint64_t kWindowMax = 64ull << 20;
struct Window {
    ID3D12Resource* buffer;
    uint64_t size;
    bool phys;  // over physical pages (LH_PHYS_WINDOWS)
};
SRWLOCK g_privLock = SRWLOCK_INIT;
std::map<uint64_t, Window>* g_windows;  // by start address
volatile LONG64 g_inPlaceBytes = 0;
volatile LONG g_inPlaceBuffers = 0, g_inPlaceRefused = 0, g_windowCount = 0;
uint64_t in_place_limit() {
    static uint64_t mb = [] {
        char v[16] = {};
        uint64_t m = 4096;
        if (GetEnvironmentVariableA("LH_INPLACE_MB", v, sizeof(v))) m = strtoull(v, nullptr, 10);
        lh::log("in place: up to %llu MB of the game's private memory opened for GPU buffers (LH_INPLACE_MB)", (unsigned long long)m);
        return m;
    }();
    return mb << 20;
}
// The window holding [address, address + size) and the buffer's offset in it, or nullptr (why set).
// LH_PHYS_WINDOWS: windows over physical pages (d394b3c). 0 none (default again, as before
// d394b3c), 1 for reads only (#70 views and root addresses; #71 UAVs - the GPU writing the game's
// pools - get null views), 2 for reads and writes. With 1 (21:42 run) some 2,000 windows over
// many sections: each window's heap is the whole 512 MB section, and RAM ran out (file reads
// failed with error 1450, no system resources; heaps 0x8007000E; the GPU was reset). The 21:20 run with 2 (then the only behaviour) went black
// in the world and hung in compute 77e8be73 after 50 s; the 21:08 run with none got further.
int phys_windows() {
    static const int mode = [] {
        char v[8] = {};
        const int m = GetEnvironmentVariableA("LH_PHYS_WINDOWS", v, sizeof(v)) ? atoi(v) : 0;
        lh::log("in place: windows over physical pages: %s (LH_PHYS_WINDOWS=%d)",
                m <= 0 ? "none" : m == 1 ? "for reads only" : "for reads and writes", m);
        return m;
    }();
    return mode;
}
ID3D12Resource* window_for(ID3D12Device* dev, uint64_t address, uint64_t size, uint64_t* offset, const char** why, bool write) {
    if (!size) size = 1;
    AcquireSRWLockExclusive(&g_privLock);
    if (!g_windows) g_windows = new std::map<uint64_t, Window>;
    auto it = g_windows->upper_bound(address);
    while (it != g_windows->begin()) {
        --it;
        if (address - it->first + size <= it->second.size) {
            if (it->second.phys && write && phys_windows() < 2) {
                ReleaseSRWLockExclusive(&g_privLock);
                *why = "writes to physical pages through a window are off (LH_PHYS_WINDOWS=2 turns them on)";
                return nullptr;
            }
            *offset = address - it->first;
            ID3D12Resource* w = it->second.buffer;
            ReleaseSRWLockExclusive(&g_privLock);
            return w;
        }
        if (it->first + kWindowMax <= address) break;  // nothing earlier can reach this far
    }
    ID3D12Resource* w = nullptr;
    auto fail = [&](const char* reason) {
        ReleaseSRWLockExclusive(&g_privLock);
        *why = reason;
        return (ID3D12Resource*)nullptr;
    };
    // VirtualQuery describes the run of pages alike that starts at the page asked about (not where
    // that run began), so ask at the 64 KB boundary the window would start at.
    const uint64_t start = address & ~0xFFFFull;
    MEMORY_BASIC_INFORMATION mb{};
    if (VirtualQuery((void*)start, &mb, sizeof(mb)) && mb.State == MEM_COMMIT && mb.Type == MEM_MAPPED) {
        if (phys_windows() <= 0 || (write && phys_windows() < 2))
            return fail("windows over physical pages are off for this (LH_PHYS_WINDOWS)");
        // Physical pages (xmem: views of its sections) with no game resource over them: the game
        // suballocates buffers from its pools and views them by address (#70/#71). Seen on the
        // 21:08 run: 131,072 such views in 4 minutes, all null - a compute program reading its
        // loop count from one ran to its caps and hung the GPU. A window here is a buffer placed
        // in the section's heap at the pages' offset: the game's own bytes, as on the console.
        HANDLE section = nullptr;
        uint64_t secOff = 0, secSize = 0, run = 0;
        if (!xmem_lookup() || !xmem_lookup()((void*)start, &section, &secOff, &secSize, &run) || !run || (secOff & 0xFFFF))
            return fail("the memory is mapped but not one of xmem's physical pages");
        const uint64_t need = (address + size + 0xFFFF) & ~0xFFFFull;
        if (need - start > run) return fail("the physical pages under it are not one run of one section");
        uint64_t len = (run & ~0xFFFFull) < kWindowMax ? (run & ~0xFFFFull) : kWindowMax;
        if (len < need - start) len = need - start;
        if (secOff + len > secSize) len = secSize - secOff;
        ID3D12Heap* sheap = heap_for_section(dev, section);
        if (!sheap) return fail("no GPU heap could be opened over the section");
        D3D12_RESOURCE_DESC sd{};
        sd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        sd.Width = len;
        sd.Height = 1;
        sd.DepthOrArraySize = 1;
        sd.MipLevels = 1;
        sd.SampleDesc.Count = 1;
        sd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        sd.Flags = (D3D12_RESOURCE_FLAGS)(D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        const HRESULT shr = dev->CreatePlacedResource(sheap, secOff, &sd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                                      (void**)&w);
        if (FAILED(shr)) {
            static volatile LONG bad = 0;
            if (InterlockedIncrement(&bad) <= 8)
                lh::log("in place: window over physical pages at 0x%llx (section offset 0x%llx, %llu KB) failed 0x%08lX",
                        (unsigned long long)start, (unsigned long long)secOff, (unsigned long long)(len >> 10), (unsigned long)shr);
            return fail("the window over the physical pages could not be placed");
        }
        (*g_windows)[start] = Window{w, len, true};
        const LONG k = InterlockedIncrement(&g_windowCount);
        static volatile LONG made = 0;
        const LONG m = InterlockedIncrement(&made);
        if (m <= 6 || (m & (m - 1)) == 0)
            lh::log("in place: window #%ld over physical pages at 0x%llx (section offset 0x%llx, %llu KB); %ld windows in all", m,
                    (unsigned long long)start, (unsigned long long)secOff, (unsigned long long)(len >> 10), k);
        ReleaseSRWLockExclusive(&g_privLock);
        *offset = address - start;
        return w;
    }
    if (mb.State != MEM_COMMIT || mb.Type != MEM_PRIVATE || (mb.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        return fail("the memory from the 64 KB boundary before it is neither committed private memory nor physical pages");
    const uint64_t regionEnd = (uint64_t)mb.BaseAddress + mb.RegionSize;
    const uint64_t need = (address + size + 0xFFFF) & ~0xFFFFull;
    if (need > regionEnd) return fail("the memory after it is not committed alike up to a 64 KB boundary");
    if (need - start > kWindowMax) return fail("the buffer is larger than a window");
    uint64_t end = (regionEnd & ~0xFFFFull) < start + kWindowMax ? (regionEnd & ~0xFFFFull) : start + kWindowMax;
    if (end < need) end = need;
    if ((uint64_t)g_inPlaceBytes + (end - start) > in_place_limit()) return fail("the in-place limit (LH_INPLACE_MB) is reached");
    ID3D12Heap* heap = nullptr;
    HRESULT hr = E_NOINTERFACE;
#ifdef __ID3D12Device13_INTERFACE_DEFINED__
    ID3D12Device13* d13 = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12Device13), (void**)&d13))) {
        hr = d13->OpenExistingHeapFromAddress1((void*)start, (SIZE_T)(end - start), __uuidof(ID3D12Heap), (void**)&heap);
        d13->Release();
    }
#endif
    if (!heap && (uint64_t)mb.AllocationBase == start) {
        // Without ID3D12Device13: a whole allocation only, by its base (all of it committed alike).
        MEMORY_BASIC_INFORMATION all{};
        uint64_t allEnd = start;
        while (VirtualQuery((void*)allEnd, &all, sizeof(all)) && all.AllocationBase == mb.AllocationBase && all.State == MEM_COMMIT &&
               all.Protect == mb.Protect)
            allEnd = (uint64_t)all.BaseAddress + all.RegionSize;
        ID3D12Device3* d3 = nullptr;
        if (allEnd >= need && SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12Device3), (void**)&d3))) {
            hr = d3->OpenExistingHeapFromAddress((void*)start, __uuidof(ID3D12Heap), (void**)&heap);
            d3->Release();
            if (heap) end = start + heap->GetDesc().SizeInBytes;
        }
    }
    static volatile LONG opened = 0;
    if (InterlockedIncrement(&opened) <= 6 || !heap)
        lh::log("in place: heap on game memory 0x%llx (%llu KB) -> 0x%08lX", (unsigned long long)start,
                (unsigned long long)((end - start) >> 10), (unsigned long)hr);
    if (!heap) return fail("no heap could be opened on the memory");
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = end - start;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = (D3D12_RESOURCE_FLAGS)(D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    hr = dev->CreatePlacedResource(heap, 0, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), (void**)&w);
    heap->Release();  // the placed buffer keeps its heap
    if (FAILED(hr)) {
        lh::log("in place: window buffer over 0x%llx (%llu KB) failed 0x%08lX", (unsigned long long)start,
                (unsigned long long)((end - start) >> 10), (unsigned long)hr);
        return fail("the window buffer could not be placed");
    }
    (*g_windows)[start] = Window{w, end - start, false};
    InterlockedAdd64(&g_inPlaceBytes, (LONG64)(end - start));
    InterlockedIncrement(&g_windowCount);
    ReleaseSRWLockExclusive(&g_privLock);
    *offset = address - start;
    return w;
}

// For hang reports (record.h describe_tables): how the GPU reaches a game address.
const char* window_kind(uint64_t at) {
    uint64_t off = 0;
    if (TryAcquireSRWLockShared(&g_gpuLock)) {
        auto it = g_gpuRanges.upper_bound(at);
        bool in = false;
        ID3D12Resource* r = nullptr;
        if (it != g_gpuRanges.begin()) {
            --it;
            in = at - it->first < it->second.size;
            r = it->second.res;
        }
        ReleaseSRWLockShared(&g_gpuLock);
        if (in) {
            D3D12_HEAP_PROPERTIES hp{};
            D3D12_HEAP_FLAGS hf{};
            const bool placed = r && SUCCEEDED(r->GetHeapProperties(&hp, &hf)) && (hf & D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER);
            return placed ? "in a game resource placed over its memory (or a window)" : "in a game resource with a SEPARATE PC copy";
        }
    }
    if (TryAcquireSRWLockShared(&g_privLock)) {
        const char* k = "in no game resource and no window";
        if (g_windows) {
            auto it = g_windows->upper_bound(at);
            if (it != g_windows->begin()) {
                --it;
                if (at - it->first < it->second.size) k = it->second.phys ? "in a window over physical pages" : "in a window over private memory";
            }
        }
        ReleaseSRWLockShared(&g_privLock);
        (void)off;
        return k;
    }
    return "(tables busy)";
}
HRESULT WINAPI Device_CreatePlacedResourceX(void* self, uint64_t address, const D3D12_RESOURCE_DESC* desc, UINT state,
                                            const D3D12_CLEAR_VALUE* clear, REFIID, void** out) {
    if (!out || !desc) return E_POINTER;
    *out = nullptr;
    ID3D12Device* dev = data<DeviceData>(self)->real;
    static volatile LONG logs = 0;
    const bool verbose = InterlockedIncrement(&logs) <= 30;
    if (verbose)
        lh::log("device #133 CreatePlacedResourceX(at 0x%llx, dim %d, %llux%u, format %d, layout %d, flags 0x%x, state 0x%x)",
                address, (int)desc->Dimension, desc->Width, desc->Height, (int)desc->Format, (int)desc->Layout,
                (unsigned)desc->Flags, state);
    HANDLE section = nullptr;
    uint64_t offset = 0, sectionSize = 0, contiguous = 0;
    D3D12_RESOURCE_DESC pc = *desc;
    pc.Alignment = 0;
    pc.Flags = (D3D12_RESOURCE_FLAGS)((pc.Flags & 0x7F) | D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);  // = pc_resource_desc for buffers
    host_texture_desc(pc);
    // Cross-adapter (shared section) heaps only take row-major textures; a swizzled texture is
    // sized as an ordinary one and, if it cannot be placed, gets separate memory below.
    if (pc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        pc.Flags = (D3D12_RESOURCE_FLAGS)(pc.Flags & ~D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);
    D3D12_RESOURCE_ALLOCATION_INFO info = dev->GetResourceAllocationInfo(0, 1, &pc);
    const char* why = nullptr;
    if (!xmem_lookup() || !xmem_lookup()((void*)address, &section, &offset, &sectionSize, &contiguous))
        why = "the address is not memory from xmem physical pages";
    else if (info.SizeInBytes > contiguous)
        why = "the memory behind it is not one contiguous run of one section";
    else if (info.Alignment && (offset % info.Alignment))
        why = "the section offset is not aligned as PC D3D12 requires";
    ID3D12Resource* r = nullptr;
    HRESULT hr = E_FAIL;
    if (!why) {
        ID3D12Heap* heap = heap_for_section(dev, section);
        if (!heap) why = "no GPU heap could be opened over the section";
        else {
            D3D12_CLEAR_VALUE cv;
            hr = dev->CreatePlacedResource(heap, offset, &pc, D3D12_RESOURCE_STATE_COMMON, host_clear(clear, pc, &cv),
                                           __uuidof(ID3D12Resource), (void**)&r);
            if (FAILED(hr)) {
                lh::log("  PC CreatePlacedResource failed 0x%08lX (section offset 0x%llx)", (unsigned long)hr, offset);
                why = "CreatePlacedResource failed";
            } else if (verbose) {
                lh::log("  -> placed in game memory (section offset 0x%llx, PC GPU address 0x%llx)", offset,
                        r->GetGPUVirtualAddress());
            }
        }
    }
    uint64_t realOffset = 0;
    if (why && pc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && !section) {
        const char* why2 = nullptr;
        r = window_for(dev, address, desc->Width, &realOffset, &why2);
        if (r) {
            r->AddRef();
            why = nullptr;
            LONG k = InterlockedIncrement(&g_inPlaceBuffers);
            if (k <= 4 || (k & (k - 1)) == 0)
                lh::log("  in place: buffer #%ld is the game's memory (window offset 0x%llx; %ld windows, %lld MB open)", k,
                        (unsigned long long)realOffset, (long)g_windowCount, (long long)(g_inPlaceBytes >> 20));
        } else {
            LONG k = InterlockedIncrement(&g_inPlaceRefused);
            if (k <= 12 || (k & (k - 1)) == 0) lh::log("  not in place (%ld so far): %s", k, why2);
        }
    }
    // A buffer in physical pages that are not one run of one section (the game's 174 MB buffer of
    // per-frame vertices and constants, at game 0x2250000 in the last runs): one PC buffer per run,
    // each placed in its section's heap, so the game's writes reach the GPU. Addresses, root views,
    // vertex and index buffers find the run through g_gpuRanges; views and copies through
    // segment_at. A view or copy that crosses from one run into the next cannot be one PC view.
    std::vector<std::pair<uint64_t, ID3D12Resource*>> segs;  // game address, PC buffer
    if (why && pc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && section && desc->Width > contiguous) {
        const uint64_t end = address + desc->Width;
        for (uint64_t at = address; at < end;) {
            HANDLE sec = nullptr;
            uint64_t off = 0, secSize = 0, run = 0;
            if (!xmem_lookup()((void*)at, &sec, &off, &secSize, &run) || !run || (off & 0xFFFF)) break;
            const uint64_t len = run < end - at ? run : end - at;
            ID3D12Heap* heap = heap_for_section(dev, sec);
            if (!heap) break;
            D3D12_RESOURCE_DESC sd = pc;
            sd.Width = len;
            ID3D12Resource* seg = nullptr;
            if (FAILED(dev->CreatePlacedResource(heap, off, &sd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                                 (void**)&seg)))
                break;
            segs.push_back({at, seg});
            at += len;
            if (at == end) {
                why = nullptr;
                r = segs[0].second;
                lh::log("  -> in game memory as %zu PC buffers, one per run of physical pages", segs.size());
                if (desc->Width >= (64ull << 20)) tail_watch_add(address, desc->Width);
            }
        }
        if (why) {
            lh::log("  runs of physical pages: %zu placed before one failed - not used", segs.size());
            for (auto& sg : segs) sg.second->Release();
            segs.clear();
        }
    }
    bool separateTexture = false;  // a sampled texture in separate memory: one of the live textures (texture_upload.h)
    if (why) {
        // Fallback so start-up can continue: a separate GPU resource. The game's writes to its
        // memory do NOT reach it yet - logged loudly so it can be fixed when it matters.
        lh::log("  NOT SHARED (%s; needs %llu bytes, %llu contiguous) - using separate GPU memory", why,
                info.SizeInBytes, contiguous);
        typedef void(WINAPI * DescribeFn)(const void*, uint64_t);
        if (auto describe = (DescribeFn)GetProcAddress(GetModuleHandleW(L"xmem.dll"), "LockhartDescribe"))
            describe((void*)address, desc->Width);
        D3D12_RESOURCE_DESC cd = pc;
        cd.Flags = (D3D12_RESOURCE_FLAGS)(cd.Flags & ~D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);
        if (cd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) cd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        // Render targets, depth and GPU-written (UAV) resources stay on the GPU; what shaders only
        // read goes to system memory once the GPU's budget is used up (copy_heap).
        const bool gpuOnly = (cd.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) != 0;
        separateTexture = !gpuOnly && cd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER;
        if (separateTexture)
            if (const uint64_t bytes = console_bytes(*desc)) evict_overlapping(address, address + bytes);
        D3D12_HEAP_PROPERTIES hp = copy_heap(info.SizeInBytes, gpuOnly);
        D3D12_CLEAR_VALUE cv;
        hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_COMMON, host_clear(clear, cd, &cv),
                                          __uuidof(ID3D12Resource), (void**)&r);
        if (FAILED(hr)) {
            lh::log("  fallback CreateCommittedResource failed 0x%08lX", (unsigned long)hr);
            report_removed("CreatePlacedResourceX");
            return hr;
        }
        // A texture: its contents come from the game's memory when lists sample it (texture_upload.h).
        tex_register(r, address, *desc);
        InterlockedAdd64(&g_separateBytes, (LONG64)info.SizeInBytes);
        InterlockedIncrement64(&g_separateCount);
    }
    void* obj = lh::make_probe_object("ID3D12Resource (Xbox)", g_resourceVt, sizeof(ResourceData));
    if (!obj) {
        r->Release();
        return E_OUTOFMEMORY;
    }
    ResourceData* d = data<ResourceData>(obj);
    d->real = r;
    d->xboxAddress = address;
    d->desc = *desc;
    d->realOffset = realOffset;
    d->segmented = !segs.empty();
    if (separateTexture) live_add(address, tex_of(r), r, obj, std::string(), 0, -1);
    if (!segs.empty()) {
        d->segCount = (UINT)segs.size();
        d->segs = new ID3D12Resource*[segs.size()];
        d->segAt = new uint64_t[segs.size()];
        for (size_t i = 0; i < segs.size(); i++) d->segAt[i] = segs[i].first, d->segs[i] = segs[i].second;
    }
    AcquireSRWLockExclusive(&g_gpuLock);
    if (!segs.empty()) {
        for (size_t i = 0; i < segs.size(); i++) {
            const uint64_t len = (i + 1 < segs.size() ? segs[i + 1].first : address + desc->Width) - segs[i].first;
            g_gpuRanges[segs[i].first] = GpuRange{len, segs[i].second->GetGPUVirtualAddress(), segs[i].second, 0};
        }
        ReleaseSRWLockExclusive(&g_gpuLock);
        *out = obj;
        return S_OK;
    }
    // Textures have no PC GPU address (GetGPUVirtualAddress is 0 for them): their range is kept
    // for resource_at, and pc_gpu_address gives 0 inside it.
    g_gpuRanges[address] = GpuRange{desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? desc->Width : info.SizeInBytes,
                                    desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? r->GetGPUVirtualAddress() + realOffset : 0, r,
                                    realOffset};
    ReleaseSRWLockExclusive(&g_gpuLock);
    *out = obj;
    return S_OK;
}

// ------------------------------------------------------------------ descriptor heaps
// device #14 CreateDescriptorHeap(desc, riid, &heap). From the caller (game+0x1cf3280) the Xbox
// desc is the PC one plus two fields: {Type, NumDescriptors, Flags, NodeMask, address, size}.
// With address != 0 the game hands over its own memory for the descriptors and asserts that
// GetCPUDescriptorHandleForHeapStart returns that address. The game reads the heap starts with
// slots 9/10 returning the handle in RAX (no hidden struct pointer, unlike PC headers' ABI) and
// computes GPU handles as CPU handle + (gpuStart - cpuStart).
//
// PC: a real descriptor heap. When the game supplied an address it gets that address back as its
// CPU handle space, and the heap is recorded so view creation can translate those handles.
struct XboxHeapDesc {
    UINT Type, NumDescriptors, Flags, NodeMask;
    uint64_t address, size;
};
struct HeapData {
    ID3D12DescriptorHeap* real;
    uint64_t cpuStart;      // CPU handle space the game uses (its own memory, or the real start)
    uint64_t realCpuStart;  // the real heap's CPU handle start
    uint64_t gpuStart;      // real GPU handle start (0 if not shader visible)
    D3D12_DESCRIPTOR_HEAP_DESC desc;  // the real heap's (NumDescriptors may be capped)
    UINT increment;
    UINT gameCount;  // descriptors the game asked for
    bool memory;     // CBV/SRV/UAV heap whose CPU handles are memory (the game's, or Lockhart's): tagged
    uint64_t* volatile made;  // shader-visible: the record key each PC slot was last copied from (record.h)
    uint64_t* volatile cbv;   // shader-visible: per PC slot, [0] ring position + 1 of its constant buffer copy,
                              // [1] the record key it was made for (record.h)
};
void** g_heapVt;
// Diagnostic: the game's main view heap is larger than PC allows (1,245,184 descriptors against
// 1,000,000), so descriptors past the cap are lost. Which parts the game actually uses - pages of
// 4096 descriptors it writes, and pages its descriptor tables point into - decides how the part
// past the cap can be folded into the PC heap. Reported with record.h's report.
constexpr uint64_t kDescPage = 4096;
constexpr size_t kDescPages = 1024;
volatile LONG g_pageWritten[kDescPages], g_pageTabled[kDescPages];
struct HeapData* volatile g_bigViewHeap;
void note_desc_page(volatile LONG* map, uint64_t index) {
    if (index / kDescPage < kDescPages && !map[index / kDescPage]) map[index / kDescPage] = 1;
}
std::string page_ranges(volatile LONG* map) {
    std::string r;
    for (size_t i = 0; i < kDescPages;) {
        if (!map[i]) {
            i++;
            continue;
        }
        size_t j = i;
        while (j + 1 < kDescPages && map[j + 1]) j++;
        char t[48];
        snprintf(t, sizeof(t), "%s%zu-%zu", r.empty() ? "" : ", ", i, j);
        r += t;
        i = j + 1;
    }
    return r.empty() ? "none" : r;
}
SRWLOCK g_heapTableLock = SRWLOCK_INIT;
std::map<uint64_t, HeapData*> g_heapsByCpu;  // keyed by game-visible CPU start

D3D12_CPU_DESCRIPTOR_HANDLE real_cpu_handle(uint64_t gameHandle) {  // game handle -> real heap handle
    D3D12_CPU_DESCRIPTOR_HANDLE h{(SIZE_T)gameHandle};
    AcquireSRWLockShared(&g_heapTableLock);
    auto it = g_heapsByCpu.upper_bound(gameHandle);
    if (it != g_heapsByCpu.begin()) {
        HeapData* d = (--it)->second;
        uint64_t span = (uint64_t)d->desc.NumDescriptors * d->increment;
        if (gameHandle - d->cpuStart < span) h.ptr = (SIZE_T)(d->realCpuStart + (gameHandle - d->cpuStart));
    }
    ReleaseSRWLockShared(&g_heapTableLock);
    return h;
}

HeapData* heap_of(void* w) { return data<HeapData>(w); }
D3D12_DESCRIPTOR_HEAP_DESC* WINAPI Heap_GetDesc(D3D12_DESCRIPTOR_HEAP_DESC* ret, void* self) {
    order_sret(ret, self);
    *ret = heap_of(self)->desc;
    return ret;
}
uint64_t WINAPI Heap_GetCPUDescriptorHandleForHeapStart(void* self) { return heap_of(self)->cpuStart; }
uint64_t WINAPI Heap_GetGPUDescriptorHandleForHeapStart(void* self) { return heap_of(self)->gpuStart; }

HRESULT WINAPI Device_CreateDescriptorHeap(void* self, const XboxHeapDesc* x, REFIID, void** out) {
    if (!out || !x) return E_POINTER;
    *out = nullptr;
    ID3D12Device* dev = data<DeviceData>(self)->real;
    D3D12_DESCRIPTOR_HEAP_DESC pc = {};
    pc.Type = x->Type < 4 ? (D3D12_DESCRIPTOR_HEAP_TYPE)x->Type : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    pc.NumDescriptors = x->NumDescriptors;
    // Only CBV/SRV/UAV and sampler heaps may be shader visible on PC.
    pc.Flags = (pc.Type <= D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && (x->Flags & 1)) ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
                                                                                : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ID3D12DescriptorHeap* h = nullptr;
    HRESULT hr = dev->CreateDescriptorHeap(&pc, __uuidof(ID3D12DescriptorHeap), (void**)&h);
    if (FAILED(hr) && (pc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) {
        // The game's main heap (game+0x5cabb00) spans its whole descriptor memory - millions of
        // descriptors - but PC GPUs cap shader-visible heaps (D3D12 resource binding tier 3:
        // 1,000,000 CBV/SRV/UAV; 2048 samplers). Use the largest heap the GPU accepts; handles
        // past its end are reported when the game first uses one.
        const UINT caps[] = {1000000, 500000, 262144, 2048};
        for (UINT cap : caps) {
            if (cap >= pc.NumDescriptors) continue;
            pc.NumDescriptors = cap;
            hr = dev->CreateDescriptorHeap(&pc, __uuidof(ID3D12DescriptorHeap), (void**)&h);
            lh::log("device #14: %u descriptors refused by the GPU, retry with %u -> 0x%08lX", x->NumDescriptors, cap,
                    (unsigned long)hr);
            if (SUCCEEDED(hr)) break;
        }
    }
    static volatile LONG logs = 0;
    if (InterlockedIncrement(&logs) <= 40 || FAILED(hr))
        lh::log("device #14 CreateDescriptorHeap(type %u, %u descriptors, flags 0x%x, node 0x%x, memory 0x%llx size 0x%llx) -> 0x%08lX",
                x->Type, x->NumDescriptors, x->Flags, x->NodeMask, x->address, x->size, (unsigned long)hr);
    if (FAILED(hr)) return hr;
    void* obj = lh::make_probe_object("ID3D12DescriptorHeap (Xbox)", g_heapVt, sizeof(HeapData));
    if (!obj) {
        h->Release();
        return E_OUTOFMEMORY;
    }
    HeapData* d = heap_of(obj);
    d->real = h;
    d->desc = pc;
    d->increment = dev->GetDescriptorHandleIncrementSize(pc.Type);
    d->gameCount = x->NumDescriptors;
    if (pc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && pc.NumDescriptors < x->NumDescriptors) {
        g_bigViewHeap = d;
        // The translated shaders clamp view indices past the heap to its last slot (VIctory
        // host_settings: view limit 999999): make that slot a null view, which reads zero.
        D3D12_SHADER_RESOURCE_VIEW_DESC nv{};
        nv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        nv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        nv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        nv.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(nullptr, &nv,
                                      {(SIZE_T)(h->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)(pc.NumDescriptors - 1) * d->increment)});
    }
    d->realCpuStart = h->GetCPUDescriptorHandleForHeapStart().ptr;
    d->gpuStart = (pc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) ? h->GetGPUDescriptorHandleForHeapStart().ptr : 0;
    // Some call sites pass the plain 16-byte PC desc; then the "address/size" fields are whatever
    // follows on the stack. Trust the address only when the size matches the descriptor count.
    const bool gameMemory = x->address && x->size == (uint64_t)x->NumDescriptors * d->increment;
    d->cpuStart = gameMemory ? x->address : d->realCpuStart;
    if (pc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        // The game copies descriptors as bytes (see begin_record): its CPU handles must be memory
        // it can read and write. A heap made without memory gets a block of Lockhart's.
        if (!gameMemory) {
            void* own = VirtualAlloc(nullptr, (SIZE_T)x->NumDescriptors * d->increment, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (own) d->cpuStart = (uint64_t)own;
        }
        d->memory = gameMemory || d->cpuStart != d->realCpuStart;
    }
    AcquireSRWLockExclusive(&g_heapTableLock);
    g_heapsByCpu[d->cpuStart] = d;
    ReleaseSRWLockExclusive(&g_heapTableLock);
    *out = obj;
    return S_OK;
}

// ------------------------------------------------------------------ views and descriptor copies
// Device slots 16-24 keep the PC order and signatures (descriptor handles by value, 8 bytes).
// The game creates views straight into its own descriptor memory (e.g. game+0x164ee0, which
// then flushes the cache lines with clwb), so destination handles are translated into the real
// heap that stands for that memory; resources are unwrapped; Xbox GPU addresses translated.
D3D12_DESCRIPTOR_HEAP_TYPE pc_heap_type(UINT t) {
    return t < 4 ? (D3D12_DESCRIPTOR_HEAP_TYPE)t : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
}
// ---- descriptor records: the game copies descriptors as bytes ----------------------------
// On the console a descriptor is 32 bytes of memory, and the game fills its shader-visible
// heap by copying those bytes itself (the first recorded run: view creations and descriptor
// copies only ever wrote descriptors 0..12287 of the 1,245,184-descriptor heap, while every
// descriptor table pointed into 360,448 and up). VIctory (descriptor/host.rs record_key)
// handles this by writing a tag into the game's descriptor memory at each view creation and
// making the host descriptor from the tag it finds where a draw's table points. Lockhart does
// the same:
//   * every CBV/SRV/UAV heap has memory behind its CPU handles (the game's own, or a block
//     Lockhart allocates for heaps made without);
//   * each view made into such a heap is also made into a record (a CPU-only PC heap; one
//     record per game descriptor slot, its generation bumped at each write), and the slot's
//     memory gets the tag {magic, record, generation, check};
//   * a draw's tables (record.h) copy each tagged descriptor from its record into the PC heap.
constexpr uint32_t kTagMagic = 0x3156484C;  // "LHV1"
constexpr UINT kRecords = 262144;
ID3D12DescriptorHeap* g_recHeap;
uint64_t g_recCpu;
UINT g_recInc;
volatile LONG g_recGen[kRecords];
volatile LONG g_recCount = 0, g_recGenNext = 0, g_recFull = 0;
SRWLOCK g_recLock = SRWLOCK_INIT;
std::map<uint64_t, uint32_t>* g_recBySlot;
struct PendingRecord {
    uint64_t game;
    uint32_t r;
    D3D12_CPU_DESCRIPTOR_HANDLE realSlot;
    bool realOk;
    uint32_t stride;   // the view's SLOT_STRIDES word (pending_view_info)
    uint64_t address;  // the game address the view starts at
    uint32_t cbv;      // a constant buffer view: its size in bytes (pending_cbv); 0 otherwise
    void* tex;         // a view of a game texture: its TexUpload (pending_tex)
    ID3D12Resource* res;  // the PC resource a texture view shows (pending_tex; census)
    bool rebuildOk;       // a view of a texture made for views at an address: can be made again (pending_rebuild)
    D3D12_RESOURCE_DESC rebuildRd;
    D3D12_SHADER_RESOURCE_VIEW_DESC rebuildView;
    uint64_t rebuildAt;
};
// Views of textures made for views at an address (#70) can be made again: such a texture is let go
// when the GPU has not used it for a while (texture_upload.h tex_at_sweep), and its records are
// marked evicted; the next table that names one makes the texture and the view afresh
// (rebuild_record) from what the game asked for, kept here.
struct RecRebuild {
    D3D12_RESOURCE_DESC rd;
    D3D12_SHADER_RESOURCE_VIEW_DESC view;
    uint64_t address;
};
thread_local PendingRecord t_pending;
uint32_t g_recStride[kRecords];
uint64_t g_recAddr[kRecords];
uint32_t g_recCbv[kRecords];  // constant buffer views: bytes from g_recAddr (record.h makes them per table)
void* g_recTex[kRecords];     // views of game textures: their TexUpload (texture_upload.h)
uint64_t g_recSlot[kRecords];  // the PC heap slot the record was first copied to (finish_record), or 0
RecRebuild g_recRebuild[kRecords];
volatile LONG g_recRebuildOk[kRecords];  // g_recRebuild[r] holds the view
volatile LONG g_recEvicted[kRecords];    // 1: its texture was let go (make again when named); 2: being made again
volatile LONG64 g_rebuilt = 0, g_rebuildFailed = 0;
uint64_t g_recGame[kRecords];  // the game descriptor that slot shows (its tag says whether it still does)
ID3D12Resource* g_recRes[kRecords];  // views of textures: the PC resource (census)

// ---- the translated shaders' host tables (VIctory victory-shader emit/shader.rs) -----------
// The console's buffer descriptor holds the element stride and the buffer's address; the
// translated code does not, and reads them from two root SRVs the host provides, indexed by
// view heap slot:
//   * SLOT_STRIDES (t255) / SLOT_TABLE_STRIDES (t252): 2^21 dwords, the buffer view's bytes per
//     element (structured stride, 1 for raw, the format's size for typed) | VIEW_INTEGER (bit 31)
//     | VIEW_SIGNED (bit 30) for typed integer formats; 0: none. Read as zero, every element
//     index lands on element 0 - the console's vertex fetches are such reads.
//   * SLOT_VIEW_ADDRESSES (t250): u64 slot count, then the game address of each slot's buffer view.
// Kept in CPU-written upload memory; every submission is waited for, so writes never race the GPU.
constexpr uint32_t kStrideSlots = 1u << 21;
ID3D12Resource *g_strideBuf, *g_addrBuf;
uint32_t* g_strideMap;
uint64_t* g_addrMap;
uint64_t g_addrSlots;
bool host_tables_ready() {
    static bool ok = [] {
        if (!g_pcDevice) return false;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Width = (uint64_t)kStrideSlots * 4;
        HRESULT a = g_pcDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                        __uuidof(ID3D12Resource), (void**)&g_strideBuf);
        g_addrSlots = kStrideSlots;
        d.Width = (g_addrSlots + 1) * 8;
        HRESULT b = g_pcDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                        __uuidof(ID3D12Resource), (void**)&g_addrBuf);
        D3D12_RANGE none{0, 0};
        if (SUCCEEDED(a)) g_strideBuf->Map(0, &none, (void**)&g_strideMap);
        if (SUCCEEDED(b)) g_addrBuf->Map(0, &none, (void**)&g_addrMap);
        if (g_strideMap) memset(g_strideMap, 0, (size_t)kStrideSlots * 4);
        if (g_addrMap) {
            memset(g_addrMap, 0, (size_t)(g_addrSlots + 1) * 8);
            g_addrMap[0] = g_addrSlots;
        }
        lh::log("host tables: strides -> 0x%08lX, view addresses -> 0x%08lX", (unsigned long)a, (unsigned long)b);
        return g_strideMap && g_addrMap;
    }();
    return ok;
}
void host_tables_set(uint64_t slot, uint32_t stride, uint64_t address) {
    if (!host_tables_ready()) return;
    if (slot < kStrideSlots) g_strideMap[slot] = stride;
    if (slot < g_addrSlots) g_addrMap[1 + slot] = address;
}
// The SLOT_STRIDES word of a buffer view (VIctory descriptor/host.rs view_stride_and_kind).
UINT buffer_format_bytes(UINT f);
uint32_t stride_word(UINT format, UINT structStride, bool raw) {
    if (structStride) return structStride;
    if (raw) return 1;
    uint32_t kind = 0;
    switch (format) {
        case 3: case 7: case 12: case 17: case 25: case 30: case 36: case 42: case 50: case 57: case 62: kind = 1u << 31; break;
        case 4: case 8: case 14: case 18: case 32: case 38: case 43: case 52: case 59: case 64: kind = (1u << 31) | (1u << 30); break;
        default: break;
    }
    return buffer_format_bytes(format) | kind;
}
// For the view being made into a record: its stride word and game address (buffer views).
void pending_view_info(uint32_t stride, uint64_t address) {
    if (!t_pending.game) return;
    t_pending.stride = stride;
    t_pending.address = address;
}
void pending_cbv(uint32_t bytes) {
    if (t_pending.game) t_pending.cbv = bytes;
}
struct TexUpload;
TexUpload* tex_of(ID3D12Resource* r);  // texture_upload.h
void pending_rebuild(const D3D12_RESOURCE_DESC& rd, const D3D12_SHADER_RESOURCE_VIEW_DESC& view, uint64_t at) {
    if (!t_pending.game) return;
    t_pending.rebuildOk = true;
    t_pending.rebuildRd = rd;
    t_pending.rebuildView = view;
    t_pending.rebuildAt = at;
}
void pending_tex(ID3D12Resource* r) {
    if (!t_pending.game || !r) return;
    t_pending.tex = tex_of(r);
    if (r->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) t_pending.res = r;
}

bool records_ready() {
    static bool ok = [] {
        if (!g_pcDevice) return false;
        D3D12_DESCRIPTOR_HEAP_DESC d{};
        d.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        d.NumDescriptors = kRecords;
        HRESULT hr = g_pcDevice->CreateDescriptorHeap(&d, __uuidof(ID3D12DescriptorHeap), (void**)&g_recHeap);
        lh::log("descriptors: record heap (%u, CPU only) -> 0x%08lX", kRecords, (unsigned long)hr);
        if (FAILED(hr)) return false;
        g_recCpu = g_recHeap->GetCPUDescriptorHandleForHeapStart().ptr;
        g_recInc = g_pcDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        return true;
    }();
    return ok;
}
// The CBV/SRV/UAV heap with memory that holds game handle `game`, or nullptr.
HeapData* memory_view_heap(uint64_t game) {
    HeapData* h = nullptr;
    AcquireSRWLockShared(&g_heapTableLock);
    auto it = g_heapsByCpu.upper_bound(game);
    if (it != g_heapsByCpu.begin()) {
        HeapData* d = (--it)->second;
        if (d->memory && game - d->cpuStart < (uint64_t)d->gameCount * d->increment) h = d;
    }
    ReleaseSRWLockShared(&g_heapTableLock);
    return h;
}
uint32_t record_for(uint64_t game) {
    AcquireSRWLockExclusive(&g_recLock);
    if (!g_recBySlot) g_recBySlot = new std::map<uint64_t, uint32_t>;
    auto it = g_recBySlot->find(game);
    uint32_t r;
    if (it != g_recBySlot->end()) {
        r = it->second;
    } else if ((UINT)g_recCount < kRecords) {
        r = (uint32_t)g_recCount++;
        (*g_recBySlot)[game] = r;
    } else {
        r = UINT32_MAX;
        if (!InterlockedExchange(&g_recFull, 1))
            lh::log("descriptors: all %u records in use - further game descriptor slots are not tagged", kRecords);
    }
    ReleaseSRWLockExclusive(&g_recLock);
    return r;
}
// A view to be made at `game`: make it into the slot's record instead (`real`); finish_record
// then copies it to the real heap slot and tags the game's memory.
bool begin_record(uint64_t game, D3D12_CPU_DESCRIPTOR_HANDLE& real) {
    HeapData* h = memory_view_heap(game);
    if (!h || !records_ready()) return false;
    const uint32_t r = record_for(game);
    if (r == UINT32_MAX) return false;
    const uint64_t idx = (game - h->cpuStart) / h->increment;
    t_pending.game = game;
    t_pending.r = r;
    t_pending.stride = 0;
    t_pending.address = 0;
    t_pending.cbv = 0;
    t_pending.tex = nullptr;
    t_pending.res = nullptr;
    t_pending.rebuildOk = false;
    t_pending.realOk = idx < h->desc.NumDescriptors;
    t_pending.realSlot.ptr = (SIZE_T)(h->realCpuStart + idx * h->increment);
    real.ptr = (SIZE_T)(g_recCpu + (uint64_t)r * g_recInc);
    return true;
}
void write_tag(uint64_t game, uint32_t r, uint32_t gen) {
    uint32_t tag[8] = {kTagMagic, r, gen, kTagMagic ^ r ^ gen ^ 0x9E3779B9u, 0, 0, 0, 0};
    safe_write(game, tag, sizeof(tag));
}
// Reads the tag at game memory `game`: the record, or UINT32_MAX (no tag, or a stale one).
// tagged, no tag (all zero), stale (the slot's record was rewritten since), unreadable,
// no tag but other bytes (something else wrote the descriptor: samples are logged)
volatile LONG64 g_tagStats[5];
uint32_t read_tag(uint64_t game, uint32_t* genOut) {
    uint32_t t[8];
    if (!safe_read_bytes(t, (const void*)game, sizeof(t))) {
        InterlockedIncrement64(&g_tagStats[3]);
        return UINT32_MAX;
    }
    if (t[0] != kTagMagic || t[3] != (kTagMagic ^ t[1] ^ t[2] ^ 0x9E3779B9u) || t[1] >= kRecords) {
        bool zero = true;
        for (uint32_t w : t) zero &= w == 0;
        InterlockedIncrement64(&g_tagStats[zero ? 1 : 4]);
        static volatile LONG shown = 0;
        if (!zero && InterlockedIncrement(&shown) <= 12)
            lh::log("descriptors: untagged bytes at 0x%llx: %08x %08x %08x %08x %08x %08x %08x %08x", (unsigned long long)game, t[0],
                    t[1], t[2], t[3], t[4], t[5], t[6], t[7]);
        return UINT32_MAX;
    }
    if ((uint32_t)g_recGen[t[1]] != t[2]) {
        InterlockedIncrement64(&g_tagStats[2]);
        return UINT32_MAX;
    }
    InterlockedIncrement64(&g_tagStats[0]);
    *genOut = t[2];
    return t[1];
}
// Whether the game descriptor at `game` holds a current record tag (read_tag without its counters).
bool peek_tag(uint64_t game) {
    uint32_t t[4];
    if (!safe_read_bytes(t, (const void*)game, sizeof(t))) return false;
    return t[0] == kTagMagic && t[3] == (kTagMagic ^ t[1] ^ t[2] ^ 0x9E3779B9u) && t[1] < kRecords &&
           (uint32_t)g_recGen[t[1]] == t[2];
}
void finish_record() {
    PendingRecord p = t_pending;
    if (!p.game) return;
    t_pending.game = 0;
    const uint32_t gen = (uint32_t)InterlockedIncrement(&g_recGenNext);
    g_recGen[p.r] = (LONG)gen;
    g_recStride[p.r] = p.stride;
    g_recAddr[p.r] = p.address;
    g_recCbv[p.r] = p.cbv;
    g_recTex[p.r] = p.tex;
    g_recRes[p.r] = p.res;
    g_recSlot[p.r] = p.realOk ? (uint64_t)p.realSlot.ptr : 0;
    g_recGame[p.r] = p.game;
    if (p.rebuildOk) g_recRebuild[p.r] = RecRebuild{p.rebuildRd, p.rebuildView, p.rebuildAt};
    g_recRebuildOk[p.r] = p.rebuildOk ? 1 : 0;
    g_recEvicted[p.r] = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE rec{(SIZE_T)(g_recCpu + (uint64_t)p.r * g_recInc)};
    if (p.realOk) {
        g_pcDevice->CopyDescriptorsSimple(1, p.realSlot, rec, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (HeapData* h = memory_view_heap(p.game))
            if (h->gpuStart) host_tables_set((p.realSlot.ptr - h->realCpuStart) / h->increment, p.stride, p.address);
    }
    write_tag(p.game, p.r, gen);
}
// Descriptor copies between heaps with memory copy the bytes (tags included), as the console
// does; the PC heap slots in range get the records' descriptors.
bool copy_tagged(uint64_t dest, uint64_t src, UINT count) {
    HeapData *hd = memory_view_heap(dest), *hs = memory_view_heap(src);
    if (!hd || !hs || !records_ready()) return false;
    for (UINT i = 0; i < count; i++) {
        const uint64_t d = dest + (uint64_t)i * hd->increment, sa = src + (uint64_t)i * hs->increment;
        uint8_t b[32];
        if (!safe_read_bytes(b, (const void*)sa, 32)) continue;
        safe_write(d, b, 32);
        uint32_t gen, r = read_tag(d, &gen);
        const uint64_t idx = (d - hd->cpuStart) / hd->increment;
        if (r != UINT32_MAX && idx < hd->desc.NumDescriptors) {
            g_pcDevice->CopyDescriptorsSimple(1, {(SIZE_T)(hd->realCpuStart + idx * hd->increment)},
                                              {(SIZE_T)(g_recCpu + (uint64_t)r * g_recInc)}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            if (hd->gpuStart) host_tables_set(idx, g_recStride[r], g_recAddr[r]);
        }
    }
    return true;
}

bool dest_ok(uint64_t game, D3D12_CPU_DESCRIPTOR_HANDLE& real, const char* what, bool record = false) {
    t_pending.game = 0;
    if (HeapData* big = g_bigViewHeap)
        if (game - big->cpuStart < (uint64_t)big->gameCount * big->increment)
            note_desc_page(g_pageWritten, (game - big->cpuStart) / big->increment);
    if (record && begin_record(game, real)) return true;
    real = real_cpu_handle(game);
    if (real.ptr == game) {
        // Either a heap Lockhart created without game memory (identity) or a handle outside every
        // heap (e.g. past the GPU's heap-size cap). Accept identity only when some heap starts there.
        AcquireSRWLockShared(&g_heapTableLock);
        bool known = false;
        auto it = g_heapsByCpu.upper_bound(game);
        if (it != g_heapsByCpu.begin()) {
            HeapData* d = (--it)->second;
            known = game - d->cpuStart < (uint64_t)d->desc.NumDescriptors * d->increment;
        }
        ReleaseSRWLockShared(&g_heapTableLock);
        if (!known) {
            static volatile LONG n = 0;
            if (InterlockedIncrement(&n) <= 20)
                lh::log("d3d12: %s into descriptor 0x%llx, which is outside every descriptor heap - skipped", what, game);
            return false;
        }
    }
    return true;
}
// The PC resource behind a wrapped one; nullptr for anything that is not one of our objects
// (the game passes stack garbage as a UAV's counter resource).
ID3D12Resource* res_real(void* w) {
    if (!w) return nullptr;
    if (!lh::is_probe(w)) {
        static volatile LONG n = 0;
        if (InterlockedIncrement(&n) <= 8) lh::log("  (resource argument %p is not a Lockhart object - treated as none)", w);
        return nullptr;
    }
    return res_of(w)->real;
}
// Where a game buffer starts inside its PC resource (buffers in place share a window; else 0).
uint64_t res_offset(void* w) { return w && lh::is_probe(w) ? res_of(w)->realOffset : 0; }
// Bytes per element of a buffer view's format (0: not a format a buffer view is made with here).
UINT buffer_format_bytes(UINT f) {
    if (f >= 1 && f <= 4) return 16;
    if (f >= 5 && f <= 8) return 12;
    if (f >= 9 && f <= 22) return 8;
    if (f >= 23 && f <= 47) return 4;
    if (f >= 48 && f <= 59) return 2;
    if (f >= 60 && f <= 65) return 1;
    if (f == 85 || f == 86 || f == 115) return 2;
    if (f >= 87 && f <= 93) return 4;
    return 0;
}
// A buffer view of a game buffer in place: FirstElement moved by the buffer's offset in its
// window. False when the offset is not a whole number of elements (the view would be wrong).
template <class First>
bool shift_buffer_view(First& first, uint64_t offset, UINT stride, bool raw, UINT format) {
    if (!offset) return true;
    const UINT bytes = stride ? stride : raw ? 4 : buffer_format_bytes(format);
    if (!bytes || offset % bytes || (raw && offset % 16)) {
        static volatile LONG n = 0;
        if (InterlockedIncrement(&n) <= 8)
            lh::log("in place: a buffer view's window offset 0x%llx is not a whole number of %u-byte elements - null view",
                    (unsigned long long)offset, bytes);
        return false;
    }
    first += (First)(offset / bytes);
    return true;
}
// A buffer view of a segmented buffer (segment_at): the run it starts in becomes the view's
// resource, its first element counted from that run, its length cut at the run's end. False: the
// view cannot be made (its start is not a whole element into the run).
bool segment_view(void* res, UINT64& first, UINT& num, UINT stride, bool raw, UINT format, ID3D12Resource*& rr) {
    const UINT bytes = stride ? stride : raw ? 4 : buffer_format_bytes(format);
    if (!bytes) return false;
    uint64_t off = 0, left = 0;
    ID3D12Resource* seg = segment_at(res, first * bytes, &off, &left);
    static volatile LONG n = 0;
    if (!seg || off % bytes || (raw && off % 16)) {
        if (InterlockedIncrement(&n) <= 8)
            lh::log("segmented buffer: a view at byte 0x%llx (%u-byte elements) cannot start in its run - null view",
                    (unsigned long long)(first * bytes), bytes);
        return false;
    }
    if ((uint64_t)num * bytes > left) {
        if (InterlockedIncrement(&n) <= 8)
            lh::log("segmented buffer: a view of %u x %u bytes at byte 0x%llx crosses into the next run - cut to %llu elements", num, bytes,
                    (unsigned long long)(first * bytes), (unsigned long long)(left / bytes));
        num = (UINT)(left / bytes);
    }
    first = off / bytes;
    rr = seg;
    return num > 0;
}
#include "present.h"
// Right after a call that may have removed the device: if it did, say which call and with what,
// then the full removal report. (Removals so far came from invalid Create*View calls, which
// cannot return an error; the game only noticed at its next Map, with no trace of the cause.)
void check_removed_after(const char* what, const void* desc, size_t descSize, ID3D12Resource* r) {
    finish_record();  // a view made into a record (begin_record): to the real heap, and tagged
    ID3D12Device* dev = g_pcDevice;
    if (!dev || dev->GetDeviceRemovedReason() == S_OK) return;
    static volatile LONG once = 0;
    if (InterlockedExchange(&once, 1)) return;
    char hex[260] = "";
    const uint8_t* b = (const uint8_t*)desc;
    for (size_t i = 0, o = 0; b && i < descSize && o + 3 < sizeof(hex); i++) o += snprintf(hex + o, sizeof(hex) - o, "%02x", b[i]);
    if (r) {
        D3D12_RESOURCE_DESC rd = r->GetDesc();
        lh::log("d3d12: the device was removed by %s (view desc %s) on a resource dim %d, %llux%ux%u, format %d, %u mips, flags 0x%x",
                what, b ? hex : "(none)", (int)rd.Dimension, rd.Width, rd.Height, (unsigned)rd.DepthOrArraySize, (int)rd.Format,
                (unsigned)rd.MipLevels, (unsigned)rd.Flags);
    } else {
        lh::log("d3d12: the device was removed by %s (desc %s, no resource)", what, b ? hex : "(none)");
    }
    report_removed(what);
}
void log_view(const char* what, void* res, const void* desc, size_t descSize, uint64_t dest) {
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) > 40) return;
    char hex[200] = "";
    const uint8_t* b = (const uint8_t*)desc;
    for (size_t i = 0, o = 0; b && i < descSize && o + 3 < sizeof(hex); i++) o += snprintf(hex + o, sizeof(hex) - o, "%02x", b[i]);
    lh::log("device %s(resource %p, dest 0x%llx) desc %s", what, res, dest, b ? hex : "(null)");
}

// #17 CreateConstantBufferView(desc, dest). The game makes its constant buffer views itself
// (inline, as a console V#) unless the device asks for the call (byte 0x18 of the device: see
// Device creation), so they come here. The console takes a constant buffer anywhere on 16 bytes,
// PC only on 256 bytes and in multiples of 256 bytes, and most of the game's are its per-draw
// constants at 16-byte places. So the record remembers the view (address, size: pending_cbv) and
// record.h makes it afresh wherever a draw's table names it, over a 256-byte aligned copy taken
// when the list is submitted (VIctory draw.rs `tables`, which does the same). The record's own
// descriptor (what descriptor copies and directly indexed heaps see) is the view itself where
// PC allows it - 256-byte aligned, and its size rounded up to 256 still inside the buffer - and a
// null view otherwise.
void WINAPI Device_CreateConstantBufferView(void* self, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, uint64_t dest) {
    log_view("#17 CreateConstantBufferView", nullptr, desc, sizeof(*desc), dest);
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    if (!dest_ok(dest, h, "CBV", true)) return;
    D3D12_CONSTANT_BUFFER_VIEW_DESC pc{};
    bool direct = false;
    if (desc && desc->BufferLocation) {
        pending_view_info(0, desc->BufferLocation);
        pending_cbv(desc->SizeInBytes < 65536 ? desc->SizeInBytes : 65536);
        const UINT size = ((desc->SizeInBytes < 65536 ? desc->SizeInBytes : 65536) + 255) & ~255u;
        uint64_t offset = 0;
        ID3D12Resource* r = desc->BufferLocation % 256 == 0 && size ? resource_at(desc->BufferLocation, &offset) : nullptr;
        if (r && r->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && offset % 256 == 0 &&
            offset + size <= r->GetDesc().Width) {
            pc.BufferLocation = r->GetGPUVirtualAddress() + offset;
            pc.SizeInBytes = size;
            direct = true;
        }
    }
    data<DeviceData>(self)->real->CreateConstantBufferView(direct ? &pc : nullptr, h);
    check_removed_after("#17 CreateConstantBufferView", direct ? &pc : nullptr, sizeof(pc), nullptr);
}
// An SRV/UAV description the PC runtime would reject for this resource. D3D12 cannot return an
// error from Create*View, so an incompatible view dimension makes it REMOVE THE DEVICE
// (DXGI_ERROR_INVALID_CALL; seen after ~3 minutes in, as streaming started: "The ViewDimension
// in the View Desc is incompatible with the type of the Resource"). Such views become null
// descriptors of the same kind instead, which read as zero.
bool view_dimension_fits(const D3D12_RESOURCE_DESC& rd, UINT viewDim, bool uav) {
    const bool ms = rd.SampleDesc.Count > 1;
    switch (rd.Dimension) {
        case D3D12_RESOURCE_DIMENSION_BUFFER: return viewDim == 1;  // BUFFER is 1 for SRV and UAV
        case D3D12_RESOURCE_DIMENSION_TEXTURE1D: return viewDim == 2 || viewDim == 3;
        case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
            if (uav) return viewDim == 4 || viewDim == 5 || ((viewDim == 6 || viewDim == 7) && ms);  // 2D, 2D array, 2DMS(+array)
            if (viewDim == 6 || viewDim == 7) return ms;                     // 2DMS, 2DMS array
            if (viewDim == 4 || viewDim == 5) return !ms;                    // 2D, 2D array
            if (viewDim == 9) return !ms && rd.DepthOrArraySize >= 6;        // cube
            if (viewDim == 10) return !ms && rd.DepthOrArraySize >= 6;       // cube array
            return false;
        case D3D12_RESOURCE_DIMENSION_TEXTURE3D: return uav ? viewDim == 8 : viewDim == 8;
        default: return false;
    }
}
// Usage flags and mip / array ranges: the other ways a view gets the device removed (seen next:
// "A UnorderedAccessView cannot be created of a Resource that did not specify
// D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS" - e.g. formats whose UAV use this GPU lacks).
UINT mip_count(const D3D12_RESOURCE_DESC& rd) {
    if (rd.MipLevels) return rd.MipLevels;
    UINT64 m = rd.Width > rd.Height ? rd.Width : rd.Height;
    if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && rd.DepthOrArraySize > m) m = rd.DepthOrArraySize;
    UINT n = 0;
    while (m) { n++; m >>= 1; }
    return n ? n : 1;
}
const char* srv_problem(const D3D12_RESOURCE_DESC& rd, const D3D12_SHADER_RESOURCE_VIEW_DESC& v) {
    if (rd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) return "resource denies shader reads";
    const UINT mips = mip_count(rd), slices = rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : rd.DepthOrArraySize;
    switch (v.ViewDimension) {
        case D3D12_SRV_DIMENSION_TEXTURE1D: return v.Texture1D.MostDetailedMip >= mips ? "mip out of range" : nullptr;
        case D3D12_SRV_DIMENSION_TEXTURE2D: return v.Texture2D.MostDetailedMip >= mips ? "mip out of range" : nullptr;
        case D3D12_SRV_DIMENSION_TEXTURE3D: return v.Texture3D.MostDetailedMip >= mips ? "mip out of range" : nullptr;
        case D3D12_SRV_DIMENSION_TEXTURECUBE: return v.TextureCube.MostDetailedMip >= mips ? "mip out of range" : nullptr;
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
            return v.Texture1DArray.MostDetailedMip >= mips ? "mip out of range"
                 : (uint64_t)v.Texture1DArray.FirstArraySlice + (v.Texture1DArray.ArraySize ? v.Texture1DArray.ArraySize : 1) > slices ? "slices out of range" : nullptr;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
            return v.Texture2DArray.MostDetailedMip >= mips ? "mip out of range"
                 : (uint64_t)v.Texture2DArray.FirstArraySlice + (v.Texture2DArray.ArraySize ? v.Texture2DArray.ArraySize : 1) > slices ? "slices out of range" : nullptr;
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
            return v.TextureCubeArray.MostDetailedMip >= mips ? "mip out of range"
                 : (uint64_t)v.TextureCubeArray.First2DArrayFace + 6ull * (v.TextureCubeArray.NumCubes ? v.TextureCubeArray.NumCubes : 1) > slices ? "slices out of range" : nullptr;
        default: return nullptr;
    }
}
// A view's mip count past the resource's: the console clamps it to the mips there are, PC
// removes the device ("MostDetailedMip ... MipLevels" - a 15-mip view of a 1-mip 32x16 texture
// as a movie started). Cut to the mips the resource has from MostDetailedMip (-1, all of them,
// is left alone).
void clamp_srv_mips(const D3D12_RESOURCE_DESC& rd, D3D12_SHADER_RESOURCE_VIEW_DESC& v) {
    const UINT mips = mip_count(rd);
    auto cut = [mips](UINT most, UINT& levels) {
        if (levels == (UINT)-1 || most >= mips) return;
        if (levels == 0 || most + levels > mips) levels = mips - most;
    };
    switch (v.ViewDimension) {
        case D3D12_SRV_DIMENSION_TEXTURE1D: cut(v.Texture1D.MostDetailedMip, v.Texture1D.MipLevels); break;
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: cut(v.Texture1DArray.MostDetailedMip, v.Texture1DArray.MipLevels); break;
        case D3D12_SRV_DIMENSION_TEXTURE2D: cut(v.Texture2D.MostDetailedMip, v.Texture2D.MipLevels); break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: cut(v.Texture2DArray.MostDetailedMip, v.Texture2DArray.MipLevels); break;
        case D3D12_SRV_DIMENSION_TEXTURE3D: cut(v.Texture3D.MostDetailedMip, v.Texture3D.MipLevels); break;
        case D3D12_SRV_DIMENSION_TEXTURECUBE: cut(v.TextureCube.MostDetailedMip, v.TextureCube.MipLevels); break;
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: cut(v.TextureCubeArray.MostDetailedMip, v.TextureCubeArray.MipLevels); break;
        default: break;
    }
}
const char* uav_problem(const D3D12_RESOURCE_DESC& rd, const D3D12_UNORDERED_ACCESS_VIEW_DESC& v) {
    if (!(rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return "resource lacks ALLOW_UNORDERED_ACCESS";
    const UINT mips = mip_count(rd), slices = rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : rd.DepthOrArraySize;
    switch (v.ViewDimension) {
        case D3D12_UAV_DIMENSION_TEXTURE1D: return v.Texture1D.MipSlice >= mips ? "mip out of range" : nullptr;
        case D3D12_UAV_DIMENSION_TEXTURE2D: return v.Texture2D.MipSlice >= mips ? "mip out of range" : nullptr;
        case D3D12_UAV_DIMENSION_TEXTURE3D: return v.Texture3D.MipSlice >= mips ? "mip out of range" : nullptr;
        case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
            return v.Texture1DArray.MipSlice >= mips ? "mip out of range"
                 : (uint64_t)v.Texture1DArray.FirstArraySlice + (v.Texture1DArray.ArraySize ? v.Texture1DArray.ArraySize : 1) > slices ? "slices out of range" : nullptr;
        case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
            return v.Texture2DArray.MipSlice >= mips ? "mip out of range"
                 : (uint64_t)v.Texture2DArray.FirstArraySlice + (v.Texture2DArray.ArraySize ? v.Texture2DArray.ArraySize : 1) > slices ? "slices out of range" : nullptr;
        default: return nullptr;
    }
}
void note_view_problem(const char* what, const char* problem, const D3D12_RESOURCE_DESC& rd) {
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 30)
        lh::log("  %s: %s (resource %llux%ux%u, format %d, %u mips, flags 0x%x) - null view instead", what, problem, rd.Width,
                rd.Height, (unsigned)rd.DepthOrArraySize, (int)rd.Format, (unsigned)rd.MipLevels, (unsigned)rd.Flags);
}

template <class Desc>
void note_bad_view(const char* what, const D3D12_RESOURCE_DESC& rd, const Desc& v) {
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 20)
        lh::log("  %s: view dimension %d does not fit a resource of dimension %d (%llux%ux%u, %u samples) - null view instead",
                what, (int)v.ViewDimension, (int)rd.Dimension, rd.Width, rd.Height, (unsigned)rd.DepthOrArraySize,
                rd.SampleDesc.Count);
}
// Stencil reads of a depth-stencil texture: on PC the stencil is plane 1, and an SRV with a
// stencil format (X24_TYPELESS_G8_UINT, X32_TYPELESS_G8X24_UINT) must say PlaneSlice 1 - with
// plane 0 the runtime rejects it, which removes the device. The console's own stencil format
// (X16_TYPELESS_G8_UINT, mapped to X24...) carries no plane, so it is set here. Depth formats
// (R24_UNORM_X8_TYPELESS, R32_FLOAT_X8X24_TYPELESS) are plane 0.
void fix_srv_plane(D3D12_SHADER_RESOURCE_VIEW_DESC& v) {
    const bool stencil = v.Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT || v.Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    const bool depth = v.Format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS || v.Format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    if (!stencil && !depth) return;
    const UINT plane = stencil ? 1 : 0;
    if (v.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) v.Texture2D.PlaneSlice = plane;
    else if (v.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) v.Texture2DArray.PlaneSlice = plane;
}
// A null descriptor of the view's own kind. Its format must itself be valid for that kind of
// view, whatever the game asked for: the game's format can be one the PC refuses for the view
// (seen: a UAV in R32_FLOAT_X8X24_TYPELESS on a depth texture - made null because depth
// textures have no UAV usage, but the null view kept the format, and THAT removed the device:
// "The format (R32_FLOAT_X8X24_TYPELESS) cannot be used with a Typed Unordered Access View").
// Null SRVs use R8G8B8A8_UNORM (buffers R32_UINT), null UAVs R32_UINT: both valid for every
// view dimension, and a null descriptor reads as zero in any format.
void null_srv(ID3D12Device* dev, D3D12_SHADER_RESOURCE_VIEW_DESC v, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    D3D12_SHADER_RESOURCE_VIEW_DESC n{};
    n.ViewDimension = v.ViewDimension;
    if (n.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE || n.ViewDimension == D3D12_SRV_DIMENSION_UNKNOWN)
        n.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    n.Format = n.ViewDimension == D3D12_SRV_DIMENSION_BUFFER ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R8G8B8A8_UNORM;
    n.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    // Ranges: whole-resource defaults (a null view has no resource to exceed).
    switch (n.ViewDimension) {
        case D3D12_SRV_DIMENSION_TEXTURE1D: n.Texture1D.MipLevels = 1; break;
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: n.Texture1DArray.MipLevels = 1; n.Texture1DArray.ArraySize = 1; break;
        case D3D12_SRV_DIMENSION_TEXTURE2D: n.Texture2D.MipLevels = 1; break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: n.Texture2DArray.MipLevels = 1; n.Texture2DArray.ArraySize = 1; break;
        case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: n.Texture2DMSArray.ArraySize = 1; break;
        case D3D12_SRV_DIMENSION_TEXTURE3D: n.Texture3D.MipLevels = 1; break;
        case D3D12_SRV_DIMENSION_TEXTURECUBE: n.TextureCube.MipLevels = 1; break;
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: n.TextureCubeArray.MipLevels = 1; n.TextureCubeArray.NumCubes = 1; break;
        default: break;
    }
    dev->CreateShaderResourceView(nullptr, &n, h);
    check_removed_after("null SRV", &n, sizeof(n), nullptr);
}
void null_uav(ID3D12Device* dev, D3D12_UNORDERED_ACCESS_VIEW_DESC v, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC n{};
    n.ViewDimension = v.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN ? D3D12_UAV_DIMENSION_TEXTURE2D : v.ViewDimension;
    // Multisampled UAVs need optional GPU support; a null plain 2D one reads the same (zero).
    if (n.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DMS) n.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    if (n.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DMSARRAY) n.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    n.Format = DXGI_FORMAT_R32_UINT;
    switch (n.ViewDimension) {
        case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: n.Texture1DArray.ArraySize = 1; break;
        case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: n.Texture2DArray.ArraySize = 1; break;
        case D3D12_UAV_DIMENSION_TEXTURE3D: n.Texture3D.WSize = 1; break;
        default: break;
    }
    dev->CreateUnorderedAccessView(nullptr, nullptr, &n, h);
    check_removed_after("null UAV", &n, sizeof(n), nullptr);
}

void WINAPI Device_CreateShaderResourceView(void* self, void* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, uint64_t dest) {
    log_view("#18 CreateShaderResourceView", res, desc, desc ? sizeof(*desc) : 0, dest);
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    if (!dest_ok(dest, h, "SRV", true)) return;
    if (!res && !desc) return;  // nothing to describe; PC would reject it
    if (desc && desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER && res && lh::is_probe(res)) {
        const bool raw = (desc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
        const UINT f = pc_format((UINT)desc->Format);
        const UINT bytes = desc->Buffer.StructureByteStride ? desc->Buffer.StructureByteStride : raw ? 4 : buffer_format_bytes(f);
        pending_view_info(stride_word(f, desc->Buffer.StructureByteStride, raw),
                          res_of(res)->xboxAddress + desc->Buffer.FirstElement * bytes);
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC pc;
    const D3D12_SHADER_RESOURCE_VIEW_DESC* use = desc;
    if (desc && desc->ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
        pc = *desc;
        pc.RaytracingAccelerationStructure.Location = pc_gpu_address(desc->RaytracingAccelerationStructure.Location);
        use = &pc;
    } else if (ID3D12Resource* r = res_real(res)) {
        D3D12_RESOURCE_DESC rd = r->GetDesc();
        if (!desc && depth_by_typeless((UINT)rd.Format)) {  // typeless depth: PC needs a description
            pc = {};
            pc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            const bool ms = rd.SampleDesc.Count > 1, arr = rd.DepthOrArraySize > 1;
            if (ms && arr) { pc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY; pc.Texture2DMSArray.ArraySize = rd.DepthOrArraySize; }
            else if (ms) pc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
            else if (arr) { pc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY; pc.Texture2DArray.MipLevels = (UINT)-1; pc.Texture2DArray.ArraySize = rd.DepthOrArraySize; }
            else { pc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; pc.Texture2D.MipLevels = (UINT)-1; }
            pc.Format = (DXGI_FORMAT)host_view_format(r, 0, 'S');
            use = &pc;
        } else if (desc) {
            UINT f = host_view_format(r, (UINT)desc->Format, 'S');
            if (f != (UINT)desc->Format) { pc = *desc; pc.Format = (DXGI_FORMAT)f; use = &pc; }
        }
    }
    ID3D12Resource* rr = res_real(res);
    pending_tex(rr);
    if (use && use->ViewDimension != D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
        if (use != &pc) { pc = *use; use = &pc; }
        fix_srv_plane(pc);
    }
    if (rr && use && use->ViewDimension == D3D12_SRV_DIMENSION_BUFFER && lh::is_probe(res) && res_of(res)->segmented) {
        if (use != &pc) { pc = *use; use = &pc; }
        if (!segment_view(res, pc.Buffer.FirstElement, pc.Buffer.NumElements, pc.Buffer.StructureByteStride,
                          (pc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0, (UINT)pc.Format, rr)) {
            null_srv(data<DeviceData>(self)->real, *use, h);
            return;
        }
    } else if (rr && use && use->ViewDimension == D3D12_SRV_DIMENSION_BUFFER && res_offset(res)) {
        if (use != &pc) { pc = *use; use = &pc; }
        if (!shift_buffer_view(pc.Buffer.FirstElement, res_offset(res), pc.Buffer.StructureByteStride,
                               (pc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0, (UINT)pc.Format)) {
            null_srv(data<DeviceData>(self)->real, *use, h);
            return;
        }
    }
    if (rr && use && use->ViewDimension != D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
        D3D12_RESOURCE_DESC rd = rr->GetDesc();
        if (!view_dimension_fits(rd, (UINT)use->ViewDimension, false)) {
            note_bad_view("#18 SRV", rd, *use);
            null_srv(data<DeviceData>(self)->real, *use, h);
            return;
        }
        if (use != &pc) {
            pc = *use;
            use = &pc;
        }
        clamp_srv_mips(rd, pc);
        if (const char* why = srv_problem(rd, *use)) {
            note_view_problem("#18 SRV", why, rd);
            null_srv(data<DeviceData>(self)->real, *use, h);
            return;
        }
    }
    data<DeviceData>(self)->real->CreateShaderResourceView(rr, use, h);
    check_removed_after("#18 CreateShaderResourceView", use, use ? sizeof(*use) : 0, rr);
}
void WINAPI Device_CreateUnorderedAccessView(void* self, void* res, void* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                             uint64_t dest) {
    log_view("#19 CreateUnorderedAccessView", res, desc, desc ? sizeof(*desc) : 0, dest);
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    if (!dest_ok(dest, h, "UAV", true)) return;
    if (!res && !desc) return;
    if (desc && desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER && res && lh::is_probe(res)) {
        const bool raw = (desc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
        const UINT f = pc_format((UINT)desc->Format);
        const UINT bytes = desc->Buffer.StructureByteStride ? desc->Buffer.StructureByteStride : raw ? 4 : buffer_format_bytes(f);
        pending_view_info(stride_word(f, desc->Buffer.StructureByteStride, raw),
                          res_of(res)->xboxAddress + desc->Buffer.FirstElement * bytes);
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC pc;
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* use = desc;
    if (desc && res) {
        UINT f = host_view_format(res_real(res), (UINT)desc->Format, 'U');
        if (f != (UINT)desc->Format) { pc = *desc; pc.Format = (DXGI_FORMAT)f; use = &pc; }
    }
    ID3D12Resource* rr = res_real(res);
    if (rr && use && use->ViewDimension == D3D12_UAV_DIMENSION_BUFFER && lh::is_probe(res) && res_of(res)->segmented) {
        if (use != &pc) { pc = *use; use = &pc; }
        if (!segment_view(res, pc.Buffer.FirstElement, pc.Buffer.NumElements, pc.Buffer.StructureByteStride,
                          (pc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0, (UINT)pc.Format, rr)) {
            null_uav(data<DeviceData>(self)->real, *use, h);
            return;
        }
    } else if (rr && use && use->ViewDimension == D3D12_UAV_DIMENSION_BUFFER && res_offset(res)) {
        if (use != &pc) { pc = *use; use = &pc; }
        if (!shift_buffer_view(pc.Buffer.FirstElement, res_offset(res), pc.Buffer.StructureByteStride,
                               (pc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0, (UINT)pc.Format)) {
            null_uav(data<DeviceData>(self)->real, *use, h);
            return;
        }
    }
    if (rr && use) {
        D3D12_RESOURCE_DESC rd = rr->GetDesc();
        if (!view_dimension_fits(rd, (UINT)use->ViewDimension, true)) {
            note_bad_view("#19 UAV", rd, *use);
            null_uav(data<DeviceData>(self)->real, *use, h);
            return;
        }
        if (const char* why = uav_problem(rd, *use)) {
            note_view_problem("#19 UAV", why, rd);
            null_uav(data<DeviceData>(self)->real, *use, h);
            return;
        }
    } else if (rr && !use) {
        D3D12_RESOURCE_DESC rd = rr->GetDesc();
        if (!(rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
            note_view_problem("#19 UAV", "resource lacks ALLOW_UNORDERED_ACCESS", rd);
            return;  // no description to make a typed null from; leave the descriptor as it was
        }
    }
    if (use && use->ViewDimension == D3D12_UAV_DIMENSION_BUFFER && res_real(counter) && res_offset(counter)) {
        if (use != &pc) { pc = *use; use = &pc; }
        pc.Buffer.CounterOffsetInBytes += res_offset(counter);  // the counter's buffer is a window too
    }
    data<DeviceData>(self)->real->CreateUnorderedAccessView(rr, res_real(counter), use, h);
    check_removed_after("#19 CreateUnorderedAccessView", use, use ? sizeof(*use) : 0, rr);
}
void WINAPI Device_CreateRenderTargetView(void* self, void* res, const D3D12_RENDER_TARGET_VIEW_DESC* desc, uint64_t dest) {
    log_view("#20 CreateRenderTargetView", res, desc, desc ? sizeof(*desc) : 0, dest);
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    if (!dest_ok(dest, h, "RTV")) return;
    if (!res && !desc) return;
    D3D12_RENDER_TARGET_VIEW_DESC pc;
    const D3D12_RENDER_TARGET_VIEW_DESC* use = desc;
    if (desc && res) {
        UINT f = host_view_format(res_real(res), (UINT)desc->Format, 'R');
        if (f != (UINT)desc->Format) { pc = *desc; pc.Format = (DXGI_FORMAT)f; use = &pc; }
    }
    if (ID3D12Resource* rr = res_real(res)) {
        D3D12_RESOURCE_DESC rd = rr->GetDesc();
        if (!(rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
            note_view_problem("#20 RTV", "resource lacks ALLOW_RENDER_TARGET - descriptor left as it was", rd);
            return;
        }
    }
    data<DeviceData>(self)->real->CreateRenderTargetView(res_real(res), use, h);
    note_view_resource(h, res_real(res));
    check_removed_after("#20 CreateRenderTargetView", use, use ? sizeof(*use) : 0, res_real(res));
}
void WINAPI Device_CreateDepthStencilView(void* self, void* res, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, uint64_t dest) {
    log_view("#21 CreateDepthStencilView", res, desc, desc ? sizeof(*desc) : 0, dest);
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    if (!dest_ok(dest, h, "DSV")) return;
    if (!res && !desc) return;
    D3D12_DEPTH_STENCIL_VIEW_DESC pc;
    const D3D12_DEPTH_STENCIL_VIEW_DESC* use = desc;
    if (ID3D12Resource* r = res_real(res)) {
        D3D12_RESOURCE_DESC rd = r->GetDesc();
        if (!desc && depth_by_typeless((UINT)rd.Format)) {  // typeless depth: PC needs a description
            pc = {};
            const bool ms = rd.SampleDesc.Count > 1, arr = rd.DepthOrArraySize > 1;
            if (ms && arr) { pc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY; pc.Texture2DMSArray.ArraySize = rd.DepthOrArraySize; }
            else if (ms) pc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
            else if (arr) { pc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY; pc.Texture2DArray.ArraySize = rd.DepthOrArraySize; }
            else pc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            pc.Format = (DXGI_FORMAT)host_view_format(r, 0, 'D');
            use = &pc;
        } else if (desc) {
            UINT f = host_view_format(r, (UINT)desc->Format, 'D');
            if (f != (UINT)desc->Format) { pc = *desc; pc.Format = (DXGI_FORMAT)f; use = &pc; }
        }
    }
    if (ID3D12Resource* rr = res_real(res)) {
        D3D12_RESOURCE_DESC rd = rr->GetDesc();
        if (!(rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
            note_view_problem("#21 DSV", "resource lacks ALLOW_DEPTH_STENCIL - descriptor left as it was", rd);
            return;
        }
    }
    data<DeviceData>(self)->real->CreateDepthStencilView(res_real(res), use, h);
    note_view_resource(h, res_real(res));
    check_removed_after("#21 CreateDepthStencilView", use, use ? sizeof(*use) : 0, res_real(res));
}
void WINAPI Device_CreateSampler(void* self, const D3D12_SAMPLER_DESC* desc, uint64_t dest) {
    log_view("#22 CreateSampler", nullptr, desc, desc ? sizeof(*desc) : 0, dest);
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    if (!dest_ok(dest, h, "sampler") || !desc) return;
    data<DeviceData>(self)->real->CreateSampler(desc, h);
    check_removed_after("#22 CreateSampler", desc, sizeof(*desc), nullptr);
}
void WINAPI Device_CopyDescriptorsSimple(void* self, UINT count, uint64_t dest, uint64_t src, UINT type) {
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 20)
        lh::log("device #24 CopyDescriptorsSimple(%u, dest 0x%llx, src 0x%llx, type %u)", count, dest, src, type);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && copy_tagged(dest, src, count)) return;
    D3D12_CPU_DESCRIPTOR_HANDLE d, s;
    if (!dest_ok(dest, d, "copy") || !dest_ok(src, s, "copy (source)")) return;
    data<DeviceData>(self)->real->CopyDescriptorsSimple(count, d, s, pc_heap_type(type));
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
        const UINT inc = data<DeviceData>(self)->real->GetDescriptorHandleIncrementSize(pc_heap_type(type));
        for (UINT i = 0; i < count; i++) copy_view_resource({d.ptr + (SIZE_T)i * inc}, {s.ptr + (SIZE_T)i * inc});
    }
    check_removed_after("#24 CopyDescriptorsSimple", nullptr, 0, nullptr);
}
void WINAPI Device_CopyDescriptors(void* self, UINT nd, const uint64_t* dStarts, const UINT* dSizes, UINT ns,
                                   const uint64_t* sStarts, const UINT* sSizes, UINT type) {
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 20) lh::log("device #23 CopyDescriptors(%u ranges -> %u ranges, type %u)", ns, nd, type);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && dSizes && sSizes && nd && ns) {
        // One descriptor at a time, source ranges running into destination ranges.
        UINT di = 0, dk = 0;
        bool tagged = true;
        for (UINT si = 0; si < ns && di < nd && tagged; si++)
            for (UINT sk = 0; sk < sSizes[si] && di < nd && tagged; sk++) {
                HeapData *hd = memory_view_heap(dStarts[di]), *hs = memory_view_heap(sStarts[si]);
                tagged = hd && hs && copy_tagged(dStarts[di] + (uint64_t)dk * hd->increment, sStarts[si] + (uint64_t)sk * hs->increment, 1);
                if (++dk >= dSizes[di]) di++, dk = 0;
            }
        if (tagged) return;
    }
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> d(nd), s(ns);
    for (UINT i = 0; i < nd; i++)
        if (!dest_ok(dStarts[i], d[i], "copy")) return;
    for (UINT i = 0; i < ns; i++)
        if (!dest_ok(sStarts[i], s[i], "copy (source)")) return;
    data<DeviceData>(self)->real->CopyDescriptors(nd, d.data(), dSizes, ns, s.data(), sSizes, pc_heap_type(type));
    if ((type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) && dSizes && sSizes) {
        // The descriptors in order, as PC copies them: source ranges run into destination ranges.
        const UINT inc = data<DeviceData>(self)->real->GetDescriptorHandleIncrementSize(pc_heap_type(type));
        UINT di = 0, dk = 0;
        for (UINT si = 0; si < ns && di < nd; si++)
            for (UINT sk = 0; sk < sSizes[si] && di < nd; sk++) {
                copy_view_resource({d[di].ptr + (SIZE_T)dk * inc}, {s[si].ptr + (SIZE_T)sk * inc});
                if (++dk >= dSizes[di]) di++, dk = 0;
            }
    }
    check_removed_after("#23 CopyDescriptors", nullptr, 0, nullptr);
}

// device #70 (Xbox): create a shader resource view of memory given by GPU address rather than
// by resource object. From game+0x5bdb950: arg1 is a D3D12_RESOURCE_DESC describing the memory
// (a buffer of the right size), arg2 the usual SRV desc followed by the address at +0x28, arg3
// the destination descriptor (then flushed with clwb by game+0x4ecc830).
// PC: find the resource that holds that address and view it there; for buffers the address's
// offset into the resource becomes extra FirstElement.
struct XboxSrvDescWithAddress {
    D3D12_SHADER_RESOURCE_VIEW_DESC view;
    uint64_t address;
};
void WINAPI Device_CreateShaderResourceViewAtAddress(void* self, const D3D12_RESOURCE_DESC* rd,
                                                      const XboxSrvDescWithAddress* x, uint64_t dest) {
    static volatile LONG n = 0;
    const bool verbose = InterlockedIncrement(&n) <= 30;
    if (verbose && x && rd)
        lh::log("device #70 SRV at address 0x%llx (memory: dim %d, %llu bytes; view: format %d, dimension %d)", x->address,
                (int)rd->Dimension, rd->Width, (int)x->view.Format, (int)x->view.ViewDimension);
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    if (!x || !dest_ok(dest, h, "SRV (#70)", true)) return;
    if (x->view.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        const bool raw = (x->view.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
        const UINT f = pc_format((UINT)x->view.Format);
        const UINT bytes = x->view.Buffer.StructureByteStride ? x->view.Buffer.StructureByteStride : raw ? 4 : buffer_format_bytes(f);
        pending_view_info(stride_word(f, x->view.Buffer.StructureByteStride, raw), x->address + x->view.Buffer.FirstElement * bytes);
    }
    uint64_t offset = 0;
    ID3D12Resource* r = resource_at(x->address, &offset);
    const char* why = nullptr;
    if (!r && x->view.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        // Memory in no game resource: a window over the game's private memory, if it is that.
        r = window_for(g_pcDevice, x->address, rd ? rd->Width : 1, &offset, &why);
        if (verbose && r) lh::log("  served by a window over the game's memory (offset 0x%llx)", (unsigned long long)offset);
    }
    // A texture view of memory with no PC texture behind it (none at all, or a buffer around
    // it): a PC texture of its own, filled from that memory (texture_upload.h).
    if (x->view.ViewDimension != D3D12_SRV_DIMENSION_BUFFER && rd && x->address &&
        (!r || r->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)) {
        if (ID3D12Resource* own = tex_at_address(x->address, *rd)) {
            r = own;
            offset = 0;
            pending_rebuild(*rd, x->view, x->address);
        }
    }
    if (!r) {
        // A null view: shaders read zeros. (It returned with the slot and its record as they were -
        // the slot's older view, which tables kept showing.) A buffer read as zeros can make a shader loop to its limit: the compute
        // program that hung the GPU on the 18:56 and 20:46 runs (3fc92699...) loops while
        // i < [buffer+1840] - 1, which for 0 means 4096 rounds of nested loops. Counted and logged.
        static volatile LONG empty = 0;
        const LONG k = InterlockedIncrement(&empty);
        if (k <= 30 || (k & (k - 1)) == 0)
            lh::log("  #70: address 0x%llx (%s view, %llu bytes) is in no known resource%s%s - null view (%ld so far)",
                    (unsigned long long)x->address, x->view.ViewDimension == D3D12_SRV_DIMENSION_BUFFER ? "buffer" : "texture",
                    rd ? (unsigned long long)rd->Width : 0ull, why ? "; no window: " : "", why ? why : "", (long)k);
        null_srv(data<DeviceData>(self)->real, x->view, h);  // (finishes the record too: the slot's old view goes)
        return;
    }
    pending_tex(r);
    D3D12_SHADER_RESOURCE_VIEW_DESC v = x->view;
    if (offset) {
        if (v.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
            if (verbose) lh::log("  texture view at offset 0x%llx inside a resource - not supported yet", offset);
            return;
        }
        UINT stride = v.Buffer.StructureByteStride ? v.Buffer.StructureByteStride
                    : (v.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) ? 4 : 0;
        if (!stride) {
            // Typed buffer: element size from the format (common 4/8/16-byte formats).
            switch (v.Format) {
                case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT: stride = 16; break;
                case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R16G16B16A16_FLOAT:
                case DXGI_FORMAT_R16G16B16A16_UINT: stride = 8; break;
                case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_FLOAT: stride = 2; break;
                case DXGI_FORMAT_R8_UINT: stride = 1; break;
                default: stride = 4;
            }
        }
        if (offset % stride) {
            if (verbose) lh::log("  offset 0x%llx is not a multiple of the element size %u - view left empty", offset, stride);
            return;
        }
        v.Buffer.FirstElement += offset / stride;
    }
    v.Format = (DXGI_FORMAT)host_view_format(r, (UINT)v.Format, 'S');  // same PC format rules as #18
    fix_srv_plane(v);
    if (v.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        // A view past the end of the PC buffer removes the device. That happens where the game's
        // memory is several PC buffers (a buffer over several runs of physical pages: the view of
        // all 174 MB of its per-frame buffer met the first 27 MB run): cut at the buffer's end.
        const UINT64 width = r->GetDesc().Width;
        const UINT bytes = v.Buffer.StructureByteStride ? v.Buffer.StructureByteStride
                         : (v.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) ? 4 : buffer_format_bytes(pc_format((UINT)v.Format));
        if (bytes && (v.Buffer.FirstElement + v.Buffer.NumElements) * bytes > width) {
            const UINT64 fit = width / bytes > v.Buffer.FirstElement ? width / bytes - v.Buffer.FirstElement : 0;
            static volatile LONG cut = 0;
            if (InterlockedIncrement(&cut) <= 10)
                lh::log("  #70 view of %u x %u bytes from element %llu runs past the PC buffer (%llu bytes) - cut to %llu elements",
                        v.Buffer.NumElements, bytes, (unsigned long long)v.Buffer.FirstElement, (unsigned long long)width,
                        (unsigned long long)fit);
            if (!fit) {
                null_srv(data<DeviceData>(self)->real, x->view, h);
                return;
            }
            v.Buffer.NumElements = (UINT)fit;
        }
    }
    {
        D3D12_RESOURCE_DESC have = r->GetDesc();
        if (!view_dimension_fits(have, (UINT)v.ViewDimension, false)) {
            note_bad_view("#70 SRV", have, v);
            null_srv(data<DeviceData>(self)->real, x->view, h);
            return;
        }
        clamp_srv_mips(have, v);
        if (const char* why = srv_problem(have, v)) {
            note_view_problem("#70 SRV", why, have);
            null_srv(data<DeviceData>(self)->real, x->view, h);
            return;
        }
    }
    data<DeviceData>(self)->real->CreateShaderResourceView(r, &v, h);
    check_removed_after("#70 CreateShaderResourceView (at address)", &v, sizeof(v), r);
}

// device #71 (Xbox): the same for an unordered access view - (resource desc of the memory,
// { the UAV desc; GPU address @0x28; the counter's GPU address @0x30 }, destination). Seen from
// game+0x511f267 (several threads at once, entering the story). xcl-dev/xcl hle/d3d12x/real.rs
// dev_create_uav_at_x reads the same layout; VIctory descriptor.rs create_placed_uav takes
// the same slot (0x238).
struct XboxUavDescWithAddress {
    D3D12_UNORDERED_ACCESS_VIEW_DESC view;
    uint64_t address;
    uint64_t counter;
};
static_assert(sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) == 0x28, "the address follows the UAV desc at +0x28");
void WINAPI Device_CreateUnorderedAccessViewAtAddress(void* self, const D3D12_RESOURCE_DESC* rd,
                                                       const XboxUavDescWithAddress* x, uint64_t dest) {
    static volatile LONG n = 0;
    const bool verbose = InterlockedIncrement(&n) <= 30;
    if (verbose && x && rd)
        lh::log("device #71 UAV at address 0x%llx, counter 0x%llx (memory: dim %d, %llu bytes; view: format %d, dimension %d; "
                "buffer: first %llu, %u elements, stride %u, counter offset %llu, flags 0x%x)",
                (unsigned long long)x->address, (unsigned long long)x->counter, (int)rd->Dimension, rd->Width,
                (int)x->view.Format, (int)x->view.ViewDimension, (unsigned long long)x->view.Buffer.FirstElement,
                x->view.Buffer.NumElements, x->view.Buffer.StructureByteStride,
                (unsigned long long)x->view.Buffer.CounterOffsetInBytes, (unsigned)x->view.Buffer.Flags);
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    if (!x || !dest_ok(dest, h, "UAV (#71)", true)) return;
    ID3D12Device* dev = data<DeviceData>(self)->real;
    const bool buffer = x->view.ViewDimension == D3D12_UAV_DIMENSION_BUFFER;
    if (buffer) {
        const bool raw = (x->view.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
        const UINT f = pc_format((UINT)x->view.Format);
        const UINT bytes = x->view.Buffer.StructureByteStride ? x->view.Buffer.StructureByteStride : raw ? 4 : buffer_format_bytes(f);
        pending_view_info(stride_word(f, x->view.Buffer.StructureByteStride, raw), x->address + x->view.Buffer.FirstElement * bytes);
    }
    uint64_t offset = 0;
    ID3D12Resource* r = x->address ? resource_at(x->address, &offset) : nullptr;
    if (!r && buffer && x->address) {
        const char* why = nullptr;
        r = window_for(g_pcDevice, x->address, rd ? rd->Width : 1, &offset, &why, true);
        if (verbose && r) lh::log("  served by a window over the game's memory (offset 0x%llx)", (unsigned long long)offset);
    }
    if (!r || (!buffer && r->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)) {
        // A texture UAV needs a PC texture made for unordered access at that address; memory with
        // none (or only a buffer over it) gets a null view, as the console's would read zeros.
        static volatile LONG empty = 0;
        if (InterlockedIncrement(&empty) <= 12)
            lh::log("  #71: address 0x%llx holds no %s the GPU can write through a UAV - null view", (unsigned long long)x->address,
                    buffer ? "PC buffer" : "PC texture");
        null_uav(dev, x->view, h);
        return;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC v = x->view;
    if (buffer) {
        // PC's buffer UAV rules (an invalid one removes the device - a run died with 0x887A0001
        // while dozens of these were made): raw = R32_TYPELESS + RAW flag, no stride; structured =
        // a stride and no format; typed = a format and no stride. The console takes a view with no
        // format and no stride as 32-bit words (xcl-dev/xcl buffer_words_at), and R32_TYPELESS as
        // raw: both become raw views here.
        const bool typeless = v.Format == DXGI_FORMAT_R32_TYPELESS;
        if (!v.Buffer.StructureByteStride && (v.Format == DXGI_FORMAT_UNKNOWN || typeless)) {
            v.Format = DXGI_FORMAT_R32_TYPELESS;
            v.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        } else if (v.Buffer.StructureByteStride) {
            v.Format = DXGI_FORMAT_UNKNOWN;
            v.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
        } else {
            v.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
        }
        v.Buffer.CounterOffsetInBytes = 0;
        if (!v.Buffer.NumElements) {
            null_uav(dev, x->view, h);
            return;
        }
    }
    if (offset) {
        if (!buffer) {
            if (verbose) lh::log("  texture UAV at offset 0x%llx inside a resource - null view", (unsigned long long)offset);
            null_uav(dev, x->view, h);
            return;
        }
        if (!shift_buffer_view(v.Buffer.FirstElement, offset, v.Buffer.StructureByteStride,
                               (v.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0, (UINT)pc_format((UINT)v.Format))) {
            null_uav(dev, x->view, h);
            return;
        }
    }
    if (!buffer || (v.Format != DXGI_FORMAT_UNKNOWN && v.Format != DXGI_FORMAT_R32_TYPELESS))
        v.Format = (DXGI_FORMAT)host_view_format(r, (UINT)v.Format, 'U');  // same PC format rules as #19
    if (buffer && v.Buffer.Flags == D3D12_BUFFER_UAV_FLAG_RAW && (v.Buffer.FirstElement * 4) % 16) {
        // A raw view starts on a 16-byte boundary on PC.
        static volatile LONG mis = 0;
        if (InterlockedIncrement(&mis) <= 8)
            lh::log("  #71: raw view from byte %llu is not 16-byte aligned - null view",
                    (unsigned long long)(v.Buffer.FirstElement * 4));
        null_uav(dev, x->view, h);
        return;
    }
    // The counter: a buffer at its own address (none when 0), structured views only; PC places
    // it at a multiple of 4096 bytes in a buffer the GPU may write.
    ID3D12Resource* counter = nullptr;
    if (buffer && x->counter && v.Buffer.StructureByteStride) {
        uint64_t co = 0;
        counter = resource_at(x->counter, &co);
        if (counter) {
            const D3D12_RESOURCE_DESC cd = counter->GetDesc();
            if (cd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || co % 4096 || co + 4 > cd.Width ||
                !(cd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
                static volatile LONG bad = 0;
                if (InterlockedIncrement(&bad) <= 8)
                    lh::log("  #71: counter at 0x%llx (offset %llu in its buffer) cannot be a PC counter - view without one",
                            (unsigned long long)x->counter, (unsigned long long)co);
                counter = nullptr;
            } else {
                v.Buffer.CounterOffsetInBytes = co;
            }
        }
    }
    {
        const D3D12_RESOURCE_DESC have = r->GetDesc();
        if (buffer) {
            // Cut at the PC buffer's end, as #70 does (past it removes the device).
            const UINT bytes = v.Buffer.StructureByteStride ? v.Buffer.StructureByteStride
                             : (v.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) ? 4 : buffer_format_bytes(pc_format((UINT)v.Format));
            if (bytes && (v.Buffer.FirstElement + v.Buffer.NumElements) * bytes > have.Width) {
                const UINT64 fit = have.Width / bytes > v.Buffer.FirstElement ? have.Width / bytes - v.Buffer.FirstElement : 0;
                if (!fit) {
                    null_uav(dev, x->view, h);
                    return;
                }
                v.Buffer.NumElements = (UINT)fit;
            }
        }
        if (!view_dimension_fits(have, (UINT)v.ViewDimension, true)) {
            note_bad_view("#71 UAV", have, v);
            null_uav(dev, x->view, h);
            return;
        }
        if (const char* why = uav_problem(have, v)) {
            note_view_problem("#71 UAV", why, have);
            null_uav(dev, x->view, h);
            return;
        }
    }
    dev->CreateUnorderedAccessView(r, counter, &v, h);
    check_removed_after("#71 CreateUnorderedAccessView (at address)", &v, sizeof(v), r);
}

// device #25 GetResourceAllocationInfo(visibleMask, count, descs) -> struct (Xbox ABI: the
// result pointer comes first, then the device). The game sizes and aligns its own memory with
// this before placing resources there (#133), and sizes its texture streaming with it: the
// table at game+0x9c3e1d0 holds each texture's size from here (game+0x1451fb7d0 via
// game+0x140343e80), and DirectStorage reads of those sizes must cover whole compression blocks
// of the packs, which were cut at console sizes (assert at game+0x4ffd879 otherwise). So the
// answer is the console's (console_footprint); PC's is the fallback for what has no console
// layout (computed the same way #133 will create the resource).
UINT subresource_count(const D3D12_RESOURCE_DESC& d) {
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return 1;
    UINT mips = d.MipLevels ? d.MipLevels : 1;
    UINT arr = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : (d.DepthOrArraySize ? d.DepthOrArraySize : 1);
    return mips * arr;
}
D3D12_RESOURCE_DESC pc_resource_desc(const D3D12_RESOURCE_DESC& x) {
    D3D12_RESOURCE_DESC pc = x;
    pc.Flags = (D3D12_RESOURCE_FLAGS)(pc.Flags & 0x7F);
    // Xbox textures carry a swizzle mode in Layout (0x100 | mode, see XGSuggestSwizzleMode);
    // PC lets the driver choose its own layout.
    host_texture_desc(pc);
    if (pc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        pc.Flags = (D3D12_RESOURCE_FLAGS)(pc.Flags | D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);
    return pc;
}
// The console's answer for one description (VIctory resource::footprint): textures their
// console layout (xtexture.h) rounded to its alignment; buffers their width in 64 KB; other
// textures (formats without a layout) every mip of every slice and sample, packed, in 64 KB.
// False if there is no answer.
bool console_footprint(const D3D12_RESOURCE_DESC& d, D3D12_RESOURCE_ALLOCATION_INFO& out, uint32_t* swizzle) {
    if (swizzle) *swizzle = ~0u;
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        lh::xtex::Texture t;
        if (lh::console_texture(d, t)) {
            const UINT64 a = d.Alignment > t.alignment ? d.Alignment : t.alignment;
            if (!a || (a & (a - 1))) return false;
            out.Alignment = a;
            out.SizeInBytes = (t.size + a - 1) / a * a;
            if (swizzle) *swizzle = t.planes[0].layout.desc.swizzle;
            return true;
        }
    }
    UINT64 bytes = 0;
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        bytes = d.Width;
    } else {
        lh::xtex::Format f;
        if (!lh::xtex::format((uint32_t)d.Format, f)) return false;
        const bool is3d = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        const UINT64 depth = is3d ? d.DepthOrArraySize : 1, slices = is3d ? 1 : d.DepthOrArraySize;
        UINT mips = d.MipLevels;
        if (!mips) {
            UINT64 big = d.Width > d.Height ? d.Width : d.Height;
            if (depth > big) big = depth;
            while (big) { mips++; big >>= 1; }
        }
        for (UINT m = 0; m < mips && m < 64; m++) {
            const UINT64 w = (((d.Width >> m) ? (d.Width >> m) : 1) + f.block - 1) / f.block;
            const UINT64 h = ((((UINT64)d.Height >> m) ? ((UINT64)d.Height >> m) : 1) + f.block - 1) / f.block;
            const UINT64 z = (depth >> m) ? (depth >> m) : 1;
            bytes += w * h * z * f.bytes;
        }
        bytes *= slices * (d.SampleDesc.Count ? d.SampleDesc.Count : 1);
    }
    if (!bytes) return false;
    const UINT64 minimum = d.SampleDesc.Count > 1 ? (4ull << 20) : 0x10000;
    const UINT64 a = d.Alignment > minimum ? d.Alignment : minimum;
    if (a & (a - 1)) return false;
    out.Alignment = a;
    out.SizeInBytes = (bytes + 0xFFFF) / 0x10000 * 0x10000;
    return true;
}

D3D12_RESOURCE_ALLOCATION_INFO* WINAPI Device_GetResourceAllocationInfo(D3D12_RESOURCE_ALLOCATION_INFO* ret, void* self,
                                                                       UINT, UINT n, const D3D12_RESOURCE_DESC* descs) {
    order_sret(ret, self);
    // The console's sizes: the game cuts its streaming reads (and the packs their compression
    // blocks) at these, and lays the texture memory out as the console does. Resources placed
    // one after another, each at its alignment.
    {
        D3D12_RESOURCE_ALLOCATION_INFO total{0, 1};
        uint32_t sw = ~0u;
        bool ok = n > 0;
        for (UINT i = 0; i < n && ok; i++) {
            D3D12_RESOURCE_ALLOCATION_INFO one;
            ok = console_footprint(descs[i], one, i == 0 ? &sw : nullptr);
            if (!ok) break;
            total.SizeInBytes = (total.SizeInBytes + one.Alignment - 1) / one.Alignment * one.Alignment + one.SizeInBytes;
            if (one.Alignment > total.Alignment) total.Alignment = one.Alignment;
        }
        if (ok) {
            static volatile LONG clogs = 0;
            if (InterlockedIncrement(&clogs) <= 30)
                lh::log("device #25 GetResourceAllocationInfo(%u descs; first: dim %d, %llux%ux%u, mips %u, format %d, layout 0x%x, flags 0x%x, align 0x%llx) -> %llu bytes, align 0x%llx (console layout%s%s)",
                        n, (int)descs[0].Dimension, descs[0].Width, descs[0].Height, (unsigned)descs[0].DepthOrArraySize,
                        (unsigned)descs[0].MipLevels, (int)descs[0].Format, (unsigned)descs[0].Layout, (unsigned)descs[0].Flags,
                        descs[0].Alignment, total.SizeInBytes, total.Alignment, sw != ~0u ? ", " : "",
                        sw != ~0u ? lh::xtex::sw_name(sw) : "");
            *ret = total;
            return ret;
        }
        static volatile LONG nologs = 0;
        if (InterlockedIncrement(&nologs) <= 20)
            lh::log("device #25: no console layout for dim %d, %llux%ux%u, mips %u, format %d, layout 0x%x, flags 0x%x - PC's answer used",
                    (int)descs[0].Dimension, descs[0].Width, descs[0].Height, (unsigned)descs[0].DepthOrArraySize,
                    (unsigned)descs[0].MipLevels, (int)descs[0].Format, (unsigned)descs[0].Layout, (unsigned)descs[0].Flags);
    }
    ID3D12Device* dev = data<DeviceData>(self)->real;
    std::vector<D3D12_RESOURCE_DESC> pc(n);
    for (UINT i = 0; i < n; i++) pc[i] = pc_resource_desc(descs[i]);
    D3D12_RESOURCE_ALLOCATION_INFO info = dev->GetResourceAllocationInfo(0, n, pc.data());
    if (info.SizeInBytes == UINT64_MAX) {  // e.g. an Xbox alignment PC can't honour: let PC choose
        for (auto& d : pc) d.Alignment = 0;
        info = dev->GetResourceAllocationInfo(0, n, pc.data());
    }
    if (info.SizeInBytes == UINT64_MAX) {
        // PC rejects this description. The game asserts on a size >= 4 GB (game+0x344196), so
        // log what was refused and why, and answer with a generous estimate instead.
        static volatile LONG bad = 0;
        if (InterlockedIncrement(&bad) <= 20) {
            for (UINT i = 0; i < n && i < 4; i++)
                lh::log("device #25: PC refuses desc %u: dim %d, %llux%ux%u, mips %u, format %d, samples %u, layout %d, flags 0x%x (PC flags 0x%x), align 0x%llx",
                        i, (int)descs[i].Dimension, descs[i].Width, descs[i].Height, (unsigned)descs[i].DepthOrArraySize,
                        (unsigned)descs[i].MipLevels, (int)descs[i].Format, descs[i].SampleDesc.Count, (int)descs[i].Layout,
                        (unsigned)descs[i].Flags, (unsigned)pc[i].Flags, descs[i].Alignment);
            log_last_debug_messages(3);
        }
        UINT64 total = 0;
        for (UINT i = 0; i < n; i++) {
            const D3D12_RESOURCE_DESC& d = pc[i];
            UINT64 bytes = d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
                               ? d.Width
                               : d.Width * (UINT64)(d.Height ? d.Height : 1) * (d.DepthOrArraySize ? d.DepthOrArraySize : 1) * 16 *
                                     (d.SampleDesc.Count ? d.SampleDesc.Count : 1) * 4 / 3;  // 16 B/pixel, full mip chain
            total += (bytes + 65535) / 65536 * 65536;
        }
        info.SizeInBytes = total ? total : 65536;
        info.Alignment = 65536;
    }
    // Textures: the game fills its texture memory through XG's CopyIntoSubresource, which Lockhart
    // lays out as PC copyable footprints (linear rows, 256-byte pitch). Make sure the memory the
    // game reserves is big enough for that layout.
    if (n == 1 && pc[0].Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && info.SizeInBytes != UINT64_MAX) {
        UINT64 total = 0;
        dev->GetCopyableFootprints(&pc[0], 0, subresource_count(pc[0]), 0, nullptr, nullptr, nullptr, &total);
        if (total > info.SizeInBytes) {
            UINT64 a = info.Alignment ? info.Alignment : 65536;
            info.SizeInBytes = (total + a - 1) / a * a;
        }
    }
    static volatile LONG logs = 0;
    if (InterlockedIncrement(&logs) <= 30 && n)
        lh::log("device #25 GetResourceAllocationInfo(%u descs; first: dim %d, %llux%ux%u, mips %u, format %d, layout %d, flags 0x%x, align 0x%llx) -> %llu bytes, align 0x%llx",
                n, (int)descs[0].Dimension, descs[0].Width, descs[0].Height, (unsigned)descs[0].DepthOrArraySize,
                (unsigned)descs[0].MipLevels, (int)descs[0].Format, (int)descs[0].Layout, (unsigned)descs[0].Flags,
                descs[0].Alignment, info.SizeInBytes, info.Alignment);
    *ret = info;
    return ret;
}

// ------------------------------------------------------------------ committed resources
// device #27 CreateCommittedResource(heapProps, heapFlags, desc, state, clear, riid, &res) - PC
//   signature (game+0x142481b91: readback buffers for queries, state COPY_DEST).
// device #127 (Xbox): the 10-argument CreateCommittedResource3 shape - (heapProps, heapFlags,
//   desc, initialLayout, clear, protectedSession, numCastableFormats, castableFormats, riid,
//   &res) - used for the 3840x2160 RGBA8 display surface with HEAP_FLAG_ALLOW_DISPLAY
//   (game+0x193e150). The desc is a D3D12_RESOURCE_DESC1; its first part is D3D12_RESOURCE_DESC.
// Both become a plain PC committed resource. Buffers keep their real GPU address, which is also
// entered in the address table so views and commands that use it translate to itself.
HRESULT make_committed(void* self, const D3D12_HEAP_PROPERTIES* props, UINT heapFlags, const D3D12_RESOURCE_DESC* desc,
                       UINT /*xboxLayout*/, const D3D12_CLEAR_VALUE* clear, void** out, const char* who, bool accountInGameMemory) {
    if (!out || !props || !desc) return E_POINTER;
    *out = nullptr;
    ID3D12Device* dev = data<DeviceData>(self)->real;
    D3D12_HEAP_PROPERTIES hp = *props;
    hp.CreationNodeMask = hp.VisibleNodeMask = 0;
    D3D12_RESOURCE_DESC rd = *desc;
    rd.Flags = (D3D12_RESOURCE_FLAGS)(rd.Flags & 0x7F);
    host_texture_desc(rd);
    const bool rtds = (rd.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
    // Heaps that need a fixed starting state on PC.
    D3D12_RESOURCE_STATES state = hp.Type == D3D12_HEAP_TYPE_UPLOAD     ? D3D12_RESOURCE_STATE_GENERIC_READ
                                : hp.Type == D3D12_HEAP_TYPE_READBACK   ? D3D12_RESOURCE_STATE_COPY_DEST
                                                                        : D3D12_RESOURCE_STATE_COMMON;
    UINT flags = heapFlags & ~0x8u;  // ALLOW_DISPLAY: Lockhart presents through its own swap chain
    ID3D12Resource* r = nullptr;
    D3D12_CLEAR_VALUE cv;
    const D3D12_CLEAR_VALUE* useClear = rtds ? host_clear(clear, rd, &cv) : nullptr;
    HRESULT hr = dev->CreateCommittedResource(&hp, (D3D12_HEAP_FLAGS)flags, &rd, state, useClear,
                                              __uuidof(ID3D12Resource), (void**)&r);
    if (FAILED(hr) && rd.Alignment) {
        rd.Alignment = 0;
        hr = dev->CreateCommittedResource(&hp, (D3D12_HEAP_FLAGS)flags, &rd, state, useClear,
                                          __uuidof(ID3D12Resource), (void**)&r);
    }
    static volatile LONG logs = 0;
    if (InterlockedIncrement(&logs) <= 40 || FAILED(hr))
        lh::log("device %s committed resource (heap type %d, heap flags 0x%x, dim %d, %llux%ux%u, mips %u, format %d, flags 0x%x) -> 0x%08lX",
                who, (int)props->Type, heapFlags, (int)desc->Dimension, desc->Width, desc->Height,
                (unsigned)desc->DepthOrArraySize, (unsigned)desc->MipLevels, (int)desc->Format, (unsigned)desc->Flags,
                (unsigned long)hr);
    if (FAILED(hr)) return hr;
    if (accountInGameMemory) {
        // On Xbox the runtime allocates a committed resource's memory with XMemAlloc, through the
        // game's allocation hooks. The game relies on that: while creating its render targets it
        // installs a hook (game+0x1456a2a60) that carves GPU allocations (attributes with
        // (a & 0xC000) == 0x8000) out of a 64 MB arena, then asserts the targets used all but
        // 2 MB of it (game+0x247af25). The PC resource lives in video memory, but the same
        // allocation is made through the hooks so the game's bookkeeping matches. (The hook only
        // applies on the thread that installed it - the same thread that creates the targets.)
        typedef void*(WINAPI * XMemAllocFn)(SIZE_T, ULONGLONG);
        static auto xalloc = (XMemAllocFn)GetProcAddress(GetModuleHandleW(L"xmem.dll"), "XMemAlloc");
        D3D12_RESOURCE_ALLOCATION_INFO info = dev->GetResourceAllocationInfo(0, 1, &rd);
        // Attributes: allocator id 0x80 in bits 16-23 (the game's hook dispatcher at game+0x144deb430
        // picks the hook list by that byte; its arena hook is registered on list 0x80), and the
        // GPU memory kind 0x8000 that the arena hook itself checks for.
        void* mem = xalloc ? xalloc((SIZE_T)info.SizeInBytes, 0x808000) : nullptr;
        lh::log("  accounted %llu bytes of game GPU memory at %p (as the Xbox runtime does)", info.SizeInBytes, mem);
    }
    void* obj = lh::make_probe_object("ID3D12Resource (Xbox)", g_resourceVt, sizeof(ResourceData));
    if (!obj) {
        r->Release();
        return E_OUTOFMEMORY;
    }
    ResourceData* d = data<ResourceData>(obj);
    d->real = r;
    d->desc = *desc;
    d->committed = true;
    d->xboxAddress = rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? r->GetGPUVirtualAddress() : 0;
    if (d->xboxAddress) {
        AcquireSRWLockExclusive(&g_gpuLock);
        g_gpuRanges[d->xboxAddress] = GpuRange{rd.Width, d->xboxAddress, r, 0};
        ReleaseSRWLockExclusive(&g_gpuLock);
    }
    *out = obj;
    return S_OK;
}
HRESULT WINAPI Device_CreateCommittedResource(void* self, const D3D12_HEAP_PROPERTIES* props, UINT flags,
                                              const D3D12_RESOURCE_DESC* desc, UINT state, const D3D12_CLEAR_VALUE* clear,
                                              REFIID, void** out) {
    return make_committed(self, props, flags, desc, state, clear, out, "#27", false);
}
HRESULT WINAPI Device_CreateCommittedResource3X(void* self, const D3D12_HEAP_PROPERTIES* props, UINT flags,
                                                const D3D12_RESOURCE_DESC* desc, UINT state, const D3D12_CLEAR_VALUE* clear,
                                                void*, UINT, const void*, REFIID, void** out) {
    return make_committed(self, props, flags, desc, state, clear, out, "#127", true);
}

// device #4 SetPrivateData(guid, size, data) - PC; forwarded.
HRESULT WINAPI Device_SetPrivateData(void* self, REFGUID g, UINT n, const void* p) {
    return data<DeviceData>(self)->real->SetPrivateData(g, n, p);
}

// Xbox-only device methods found by scanning the game's call sites, whose results the game does
// not depend on (driver-version gated settings at game+0x142478698, GPU crash/hang callback
// registration at game+0x1424745cf, ...). They return S_OK and are logged once each.
template <int Slot>
uint64_t WINAPI Device_Ignored(void*, uint64_t a, uint64_t b, uint64_t c) {
    static volatile LONG once = 0;
    if (InterlockedExchange(&once, 1) == 0)
        lh::log("device #%d (Xbox-only, no PC equivalent) args(0x%llx, 0x%llx, 0x%llx) -> S_OK, ignored", Slot, a, b, c);
    return 0;
}

// device #61 (Xbox): CreateSampler with the Xbox sampler desc (0x54+ bytes, not the PC layout),
// written into the game's sampler descriptor memory (game+0x1412b9800, then copied to a shadow
// heap with #24). Built at game+0x1412b96b0 from the game's packed sampler state:
//   +0x04/+0x08  0/1 flags     +0x0c/+0x10  values that look like address modes
//   +0x14        from an anisotropy table      +0x18/+0x1c/+0x20  three small enums (bytes)
//   +0x24        two floats (LOD range?)       +0x30  float (LOD bias?)
//   +0x34        5-bit value (comparison?)     +0x40  anisotropy count   +0x44  4 floats (border)
// The exact Xbox layout is not public; Lockhart builds a reasonable PC sampler from the fields
// it can recognise and logs the raw bytes of the first ones so the mapping can be refined.
static float fclamp(float v, float lo, float hi, float dflt) { return (v == v && v >= lo && v <= hi) ? v : dflt; }
void WINAPI Device_CreateSamplerX(void* self, const uint8_t* x, uint64_t dest) {
    static volatile LONG n = 0;
    if (x && InterlockedIncrement(&n) <= 40) {
        char hex[0x58 * 2 + 1];
        for (int i = 0; i < 0x58; i++) snprintf(hex + i * 2, 3, "%02x", x[i]);
        lh::log("device #61 CreateSamplerX(dest 0x%llx) raw %s", dest, hex);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    if (!x || !dest_ok(dest, h, "sampler (#61)")) return;
    auto u32 = [&](int o) { uint32_t v; memcpy(&v, x + o, 4); return v; };
    auto f32 = [&](int o) { float v; memcpy(&v, x + o, 4); return v; };
    auto addr = [](uint32_t m) { return (m >= 1 && m <= 5) ? (D3D12_TEXTURE_ADDRESS_MODE)m : D3D12_TEXTURE_ADDRESS_MODE_WRAP; };
    D3D12_SAMPLER_DESC d = {};
    UINT aniso = u32(0x40);
    aniso = aniso < 1 ? 1 : aniso > 16 ? 16 : aniso;
    d.Filter = aniso > 1 ? D3D12_FILTER_ANISOTROPIC : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    d.MaxAnisotropy = aniso;
    d.AddressU = addr(u32(0x0c));
    d.AddressV = addr(u32(0x10));
    d.AddressW = addr(u32(0x10));
    d.MipLODBias = fclamp(f32(0x30), -16.f, 15.99f, 0.f);
    d.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    d.MinLOD = fclamp(f32(0x24), 0.f, 1000.f, 0.f);
    d.MaxLOD = fclamp(f32(0x28), d.MinLOD, 3.4e38f, 3.4e38f);
    for (int i = 0; i < 4; i++) d.BorderColor[i] = fclamp(f32(0x44 + 4 * i), -1e6f, 1e6f, 0.f);
    data<DeviceData>(self)->real->CreateSampler(&d, h);
    check_removed_after("#61 CreateSamplerX", &d, sizeof(d), nullptr);
}

// ------------------------------------------------------------------ pipeline states
// device #86 (Xbox): CreatePipelineState(&{SizeInBytes, pStream}, riid, &pso) - the PC
// ID3D12Device2::CreatePipelineState shape (game+0x142479a59 builds a 0x2B0-byte stream).
//
// This is where the game's compiled shaders arrive. They were compiled for the Xbox GPU; whether
// a PC driver can use them depends on what is inside their DXBC containers (a portable DXIL part
// or only the console's native code). Lockhart:
//   1. walks the stream with the PC subobject layout, unwrapping the root signature,
//   2. logs every shader's container parts (first pipelines), so we can see what the game ships,
//   3. asks the PC driver to build the pipeline,
//   4. if it can't, hands back a stand-in pipeline object so start-up can continue (draws that
//      use it are not rendered yet) - this is the "shader wall" and is logged as such.
bool safe_read_bytes(void* dst, const void* src, size_t n) {
    __try {
        memcpy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
// payload size and alignment per PC subobject type (d3d12.h, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE)
struct SubInfo { uint16_t size, align; };
const SubInfo kSub[] = {
    {8, 8},   {16, 8}, {16, 8}, {16, 8}, {16, 8}, {16, 8}, {16, 8},  // root sig, VS PS DS HS GS CS
    {32, 8},  {328, 4}, {4, 4}, {44, 4}, {52, 4}, {16, 8}, {4, 4},   // SO, blend (8 + 8x40), mask, rast (11 x 4), DS, IL, IB cut
    {4, 4},   {36, 4}, {4, 4}, {8, 4}, {4, 4}, {16, 8}, {4, 4},      // topology, RTV fmts, DSV fmt, sample, node, cached, flags
    {56, 4},  {24, 8}, {0, 0}, {16, 8}, {16, 8}, {60, 4}, {44, 4},   // DS1, view inst, (23 unused), AS, MS, DS2, rast1
    {40, 4},                                                          // rast2
};
const char* kSubName[] = {"RootSig", "VS", "PS", "DS", "HS", "GS", "CS", "StreamOut", "Blend", "SampleMask",
                          "Rasterizer", "DepthStencil", "InputLayout", "IBStripCut", "Topology", "RTFormats",
                          "DSFormat", "SampleDesc", "NodeMask", "CachedPSO", "Flags", "DepthStencil1",
                          "ViewInstancing", "?", "AS", "MS", "DepthStencil2", "Rasterizer1", "Rasterizer2"};

void dxbc_checksum(const uint8_t* data, uint32_t size, uint32_t out[4]);
void describe_shader(const char* stage, const void* code, uint64_t size, bool verbose, bool* hasDxil) {
    uint8_t head[32];
    if (!code || size < 32 || !safe_read_bytes(head, code, 32)) {
        if (verbose) lh::log("    %s: %llu bytes (unreadable)", stage, size);
        return;
    }
    uint32_t magic, count;
    memcpy(&magic, head, 4);
    memcpy(&count, head + 28, 4);
    if (magic != 0x43425844 /* DXBC */ || count > 64) {
        if (verbose) lh::log("    %s: %llu bytes, not a DXBC container (starts %02x%02x%02x%02x)", stage, size, head[0],
                             head[1], head[2], head[3]);
        return;
    }
    char parts[64 * 6] = "";
    size_t o = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t off = 0, fourcc = 0, psize = 0;
        if (!safe_read_bytes(&off, (const uint8_t*)code + 32 + 4 * i, 4) || off + 8 > size) break;
        safe_read_bytes(&fourcc, (const uint8_t*)code + off, 4);
        safe_read_bytes(&psize, (const uint8_t*)code + off + 4, 4);
        if (fourcc == 0x4C495844 /* DXIL */) *hasDxil = true;
        char cc[5] = {(char)(fourcc & 0xFF), (char)(fourcc >> 8 & 0xFF), (char)(fourcc >> 16 & 0xFF), (char)(fourcc >> 24), 0};
        for (int k = 0; k < 4; k++) if (cc[k] < 32 || cc[k] > 126) cc[k] = '.';
        o += snprintf(parts + o, sizeof(parts) - o, "%s%s(%u)", i ? " " : "", cc, psize);
        if (o >= sizeof(parts) - 16) break;
    }
    uint32_t have[4] = {0, 0, 0, 0}, want[4] = {0, 0, 0, 0};
    std::vector<uint8_t> copy(size);
    if (safe_read_bytes(copy.data(), code, size)) {
        memcpy(have, copy.data() + 4, 16);
        dxbc_checksum(copy.data(), (uint32_t)size, want);
    }
    // PSV0 lists the resources the shader binds: what the root signature has to provide.
    if (verbose && copy.size() == size) {
        for (uint32_t i = 0; i < count; i++) {
            uint32_t off, cc, ps;
            memcpy(&off, copy.data() + 32 + 4 * i, 4);
            if (off + 8 > size) break;
            memcpy(&cc, copy.data() + off, 4);
            memcpy(&ps, copy.data() + off + 4, 4);
            if (cc == 0x30494653 /* SFI0 */ && ps >= 8 && off + 16 <= size) {
                uint64_t f;
                memcpy(&f, copy.data() + off + 8, 8);
                lh::log("      shader feature flags 0x%llx%s", (unsigned long long)f,
                        (f & (3ull << 25)) ? " (indexes the descriptor heap directly)" : "");
            }
            if (cc != 0x30565350 /* PSV0 */ || off + 8 + ps > size) continue;
            const uint8_t* q = copy.data() + off + 8;
            const uint8_t* end = q + ps;
            uint32_t infoSize, nres, bindSize = 16;
            memcpy(&infoSize, q, 4);
            q += 4 + infoSize;
            if (q + 4 > end) break;
            memcpy(&nres, q, 4);
            q += 4;
            if (nres && q + 4 <= end) {
                memcpy(&bindSize, q, 4);
                q += 4;
            }
            static const char* kRes[] = {"?", "Sampler", "CBV", "SRV", "SRV(raw)", "SRV(struct)", "UAV", "UAV(raw)",
                                         "UAV(struct)", "UAV(counter)", "SRV(accel)", "FeedbackTex"};
            for (uint32_t r = 0; r < nres && r < 32 && q + 16 <= end; r++, q += bindSize) {
                uint32_t t, sp, lo, hi;
                memcpy(&t, q, 4);
                memcpy(&sp, q + 4, 4);
                memcpy(&lo, q + 8, 4);
                memcpy(&hi, q + 12, 4);
                lh::log("      binds %s space %u registers %u..%u", t < 12 ? kRes[t] : "?", sp, lo, hi);
            }
        }
    }
    // Save the first shaders to _lockhart\shaders so they can be examined offline, and log the
    // DXIL program header (shader model, DXIL version) the PC runtime checks.
    if (verbose && copy.size() == size) {
        for (uint32_t i = 0; i < count; i++) {
            uint32_t off, cc;
            memcpy(&off, copy.data() + 32 + 4 * i, 4);
            if (off + 8 + 24 > size) break;
            memcpy(&cc, copy.data() + off, 4);
            if (cc != 0x4C495844 /* DXIL */) continue;
            const uint8_t* h = copy.data() + off + 8;
            uint32_t pv, dv;
            memcpy(&pv, h, 4);
            memcpy(&dv, h + 12, 4);
            static const char* kKind[] = {"ps", "vs", "gs", "hs", "ds", "cs", "lib", "?", "?", "?", "?", "?", "?", "as", "ms"};
            uint32_t kind = pv >> 16;
            lh::log("      DXIL program %s_%u_%u, DXIL version %u.%u", kind < 15 ? kKind[kind] : "?", (pv >> 4) & 0xF, pv & 0xF,
                    dv >> 8, dv & 0xFF);
        }
        static volatile LONG dumped = 0;
        if (InterlockedIncrement(&dumped) <= 16) {
            std::wstring dir = lh::game_dir() + L"\\_lockhart\\shaders";
            lh::ensure_dir(lh::game_dir() + L"\\_lockhart");
            lh::ensure_dir(dir);
            wchar_t name[64];
            swprintf(name, 64, L"\\%08x%08x_%hs.dxbc", have[0], have[1], stage);
            HANDLE f = CreateFileW((dir + name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            if (f != INVALID_HANDLE_VALUE) {
                DWORD w;
                WriteFile(f, copy.data(), (DWORD)size, &w, nullptr);
                CloseHandle(f);
            }
        }
    }
    if (verbose)
        lh::log("    %s: %llu bytes, DXBC parts: %s; digest %s", stage, size, parts,
                memcmp(have, want, 16) == 0 ? "valid" : (have[0] | have[1] | have[2] | have[3]) ? "DIFFERENT (Xbox-signed?)" : "ZERO (unsigned)");
}

void dump_info_queue(void* self) {
    ID3D12InfoQueue* q = nullptr;
    if (FAILED(data<DeviceData>(self)->real->QueryInterface(__uuidof(ID3D12InfoQueue), (void**)&q))) return;
    UINT64 n = q->GetNumStoredMessages();
    for (UINT64 i = 0; i < n && i < 60; i++) {
        SIZE_T len = 0;
        q->GetMessage(i, nullptr, &len);
        std::vector<uint8_t> buf(len);
        auto m = (D3D12_MESSAGE*)buf.data();
        if (SUCCEEDED(q->GetMessage(i, m, &len))) lh::log("    d3d12 debug: %s", m->pDescription);
    }
    q->ClearStoredMessages();
    q->Release();
}

// DXBC container checksum (the "retail" digest D3D checks): MD5 with a custom final block.
// Same algorithm as Wine/vkd3d-shader's dxbc checksum.
namespace md5 {
inline uint32_t rol(uint32_t x, int c) { return (x << c) | (x >> (32 - c)); }
void transform(uint32_t st[4], const uint8_t blk[64]) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af,
        0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
        0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8,
        0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97,
        0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
        0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const int R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
                              5, 9, 14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21,
                              6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t M[16];
    memcpy(M, blk, 64);
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        if (i < 16) { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) % 16; }
        else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) % 16; }
        else { f = c ^ (b | ~d); g = (7 * i) % 16; }
        uint32_t t = d;
        d = c;
        c = b;
        b = b + rol(a + f + K[i] + M[g], R[i]);
        a = t;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
}
}  // namespace md5
void dxbc_checksum(const uint8_t* data, uint32_t size, uint32_t out[4]) {
    // data = whole container; the checksum covers everything after magic + digest (20 bytes).
    data += 20;
    size -= 20;
    uint32_t st[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    uint32_t full = size & ~63u, left = size & 63u;
    for (uint32_t i = 0; i < full; i += 64) md5::transform(st, data + i);
    uint8_t blk[64];
    const uint32_t bits = size * 8, tail = (size * 2) | 1;
    if (left >= 56) {
        memset(blk, 0, 64);
        memcpy(blk, data + full, left);
        blk[left] = 0x80;
        md5::transform(st, blk);
        memset(blk, 0, 64);
        memcpy(blk, &bits, 4);
        memcpy(blk + 60, &tail, 4);
        md5::transform(st, blk);
    } else {
        memset(blk, 0, 64);
        memcpy(blk, &bits, 4);
        memcpy(blk + 4, data + full, left);
        blk[4 + left] = 0x80;
        memcpy(blk + 60, &tail, 4);
        md5::transform(st, blk);
    }
    memcpy(out, st, 16);
}
// Rebuild a container keeping only the parts a PC runtime knows (drops SFI0/PRIV and anything
// Xbox-specific) and sign it with the checksum.
std::vector<uint8_t>* pc_container(const uint8_t* src, size_t size) {
    uint32_t count;
    memcpy(&count, src + 28, 4);
    static const uint32_t keep[] = {0x31475349 /*ISG1*/, 0x3147534F /*OSG1*/, 0x30565350 /*PSV0*/, 0x48534148 /*HASH*/,
                                    0x4C495844 /*DXIL*/, 0x30535452 /*RTS0*/, 0x31475350 /*PSG1*/};
    std::vector<std::pair<const uint8_t*, uint32_t>> parts;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t off, cc, ps;
        memcpy(&off, src + 32 + 4 * i, 4);
        if (off + 8 > size) return nullptr;
        memcpy(&cc, src + off, 4);
        memcpy(&ps, src + off + 4, 4);
        for (uint32_t k : keep)
            if (cc == k) parts.push_back({src + off, ps + 8});
    }
    auto* out = new std::vector<uint8_t>(32 + 4 * parts.size());
    uint32_t off = (uint32_t)out->size();
    for (size_t i = 0; i < parts.size(); i++) {
        memcpy(out->data() + 32 + 4 * i, &off, 4);
        out->insert(out->end(), parts[i].first, parts[i].first + parts[i].second);
        off += parts[i].second;
    }
    uint32_t magic = 0x43425844, version = 1, total = (uint32_t)out->size(), n = (uint32_t)parts.size();
    memcpy(out->data(), &magic, 4);
    memcpy(out->data() + 20, &version, 4);
    memcpy(out->data() + 24, &total, 4);
    memcpy(out->data() + 28, &n, 4);
    uint32_t sum[4];
    dxbc_checksum(out->data(), total, sum);
    memcpy(out->data() + 4, sum, 16);
    return out;  // kept alive for the process (pipelines are few and small)
}

#include "translated_host.h"
#include "texture_upload.h"
// record.h mirror_table: a table names record `r` whose texture was let go (g_recEvicted). The
// texture is made again from the game's memory (tex_at_address: a new PC texture, uploaded at
// this list's submission like any new one) and the view with it, as #70 made it. False if it
// could not be made now (then the record stays a null view and is tried at the next table).
bool rebuild_record(uint32_t r) {
    if (r >= kRecords || InterlockedCompareExchange(&g_recEvicted[r], 2, 1) != 1) return false;
    const RecRebuild spec = g_recRebuild[r];
    ID3D12Resource* t = g_recRebuildOk[r] ? tex_at_address(spec.address, spec.rd) : nullptr;
    const D3D12_CPU_DESCRIPTOR_HANDLE rec{(SIZE_T)(g_recCpu + (uint64_t)r * g_recInc)};
    bool made = false;
    if (t) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v = spec.view;
        v.Format = (DXGI_FORMAT)host_view_format(t, (UINT)v.Format, 'S');
        fix_srv_plane(v);
        const D3D12_RESOURCE_DESC have = t->GetDesc();
        if (view_dimension_fits(have, (UINT)v.ViewDimension, false)) {
            clamp_srv_mips(have, v);
            if (!srv_problem(have, v)) {
                g_pcDevice->CreateShaderResourceView(t, &v, rec);
                made = true;
            }
        }
    }
    if (!made) {
        InterlockedIncrement64(&g_rebuildFailed);
        InterlockedExchange(&g_recEvicted[r], 1);  // tried again when next named
        return false;
    }
    g_recRes[r] = t;
    g_recTex[r] = tex_of(t);
    // The game's own heap slot (shaders that index the heap directly read it), if it still shows r.
    uint32_t gen = 0;
    if (g_recSlot[r] && g_recGame[r] && read_tag(g_recGame[r], &gen) == r)
        g_pcDevice->CopyDescriptorsSimple(1, {(SIZE_T)g_recSlot[r]}, rec, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    InterlockedExchange(&g_recEvicted[r], 0);
    const LONG64 k = InterlockedIncrement64(&g_rebuilt);
    if (k <= 5 || (k & (k - 1)) == 0)
        lh::log("textures: %lld views made again after their texture was let go (%lld could not be, for now)", (long long)k,
                (long long)g_rebuildFailed);
    return true;
}
void view_probe(ListState* s, ID3D12GraphicsCommandList* L, uint32_t first, const uint32_t k[3], const char* what);  // view_probe.h
#include "record.h"
#include "rect_gs_compile.h"
#include "view_probe.h"
#include "present_compose.h"

// ---- resource lifetimes ----------------------------------------------------------------------
// The game's resources were never freed: Release on any of Lockhart's objects did nothing, so
// every texture and buffer the game streamed in and let go kept its GPU memory. Entering the
// story that came to about 4.8 GB on a 6 GB card (2,800 separate copies of placed resources and
// 9 texture pool heaps), the frame rate fell to 4 fps and the game's own thread gave up. Now the
// game's last Release takes the resource out of every lookup at once (g_gpuRanges, texture
// uploads) and releases the PC resource two frames later: every submission before it has
// finished by then (Queue_ExecuteCommandLists waits for the GPU), and Lockhart's other records
// of it (descriptor records, render target views, census) are cleared first.
struct Retired {
    std::vector<ID3D12Resource*> res;
    void* cpu;
    LONG64 frame;
};
SRWLOCK g_retireLock = SRWLOCK_INIT;
std::vector<Retired>* g_retired;
volatile LONG64 g_retiredCount = 0, g_retiredBytes = 0;
ULONG WINAPI Resource_AddRef(void* self) { return (ULONG)InterlockedIncrement(&res_of(self)->extraRefs) + 1; }
// LH_FREE=0: the game's Release frees nothing (as before 55e9805) - to tell whether freeing is
// behind a problem.
bool freeing_on() {
    static const bool on = [] {
        char v[8] = {};
        const bool off = GetEnvironmentVariableA("LH_FREE", v, sizeof(v)) && v[0] == '0';
        lh::log("resources: the game's Release %s (LH_FREE=0 turns it off)", off ? "frees NOTHING" : "frees the PC resource");
        return !off;
    }();
    return on;
}
ULONG WINAPI Resource_Release(void* self) {
    ResourceData* d = res_of(self);
    const LONG left = InterlockedDecrement(&d->extraRefs);
    if (left >= 0) return (ULONG)left + 1;
    if (left < -1) return 0;  // released again after the last: ignore (the game's bug, not ours to crash on)
    static volatile LONG shown = 0;
    if (InterlockedIncrement(&shown) <= 40)
        lh::log("resources: the game let go of %p (game address 0x%llx, dim %d, %llux%u, format %d, flags 0x%x%s) at frame %lld", self,
                (unsigned long long)d->xboxAddress, (int)d->desc.Dimension, (unsigned long long)d->desc.Width, d->desc.Height,
                (int)d->desc.Format, (unsigned)d->desc.Flags, d->committed ? ", committed" : "", (long long)g_presents);
    if (!freeing_on()) return 0;
    Retired r{};
    r.cpu = d->cpu;
    r.frame = g_presents;
    AcquireSRWLockExclusive(&g_gpuLock);
    auto drop = [](uint64_t at, ID3D12Resource* pc) {
        auto it = g_gpuRanges.find(at);
        if (it != g_gpuRanges.end() && it->second.res == pc) g_gpuRanges.erase(it);  // not a newer placement there
    };
    if (d->segs) {
        for (UINT i = 0; i < d->segCount; i++) {
            drop(d->segAt[i], d->segs[i]);
            r.res.push_back(d->segs[i]);
        }
    } else if (ID3D12Resource* real = (ID3D12Resource*)InterlockedExchangePointer((void* volatile*)&d->real, nullptr)) {
        // (taken atomically: evict_overlapping may have let go of it already - then it is null)
        if (d->xboxAddress) drop(d->xboxAddress, real);
        r.res.push_back(real);
    }
    ReleaseSRWLockExclusive(&g_gpuLock);
    for (ID3D12Resource* x : r.res) {
        tex_retire(x);
        const D3D12_RESOURCE_DESC xd = x->GetDesc();
        if (xd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)  // buffers may be shared windows: only textures counted
            InterlockedAdd64(&g_retiredBytes, (LONG64)g_pcDevice->GetResourceAllocationInfo(0, 1, &xd).SizeInBytes);
    }
    InterlockedIncrement64(&g_retiredCount);
    d->real = nullptr;
    d->cpu = nullptr;
    AcquireSRWLockExclusive(&g_retireLock);
    if (!g_retired) g_retired = new std::vector<Retired>;
    g_retired->push_back(std::move(r));
    ReleaseSRWLockExclusive(&g_retireLock);
    return 0;
}
// texture_upload.h evict_overlapping: a texture whose memory now holds another one goes too. For a
// placed texture the game's object stays (the game never released it) but has no PC resource any
// more: Lockhart's lookups no longer find it, and a later Release of it frees nothing.
void retire_pc_resource(ID3D12Resource* r, uint64_t gameAddress, void* gameObject) {
    if (gameObject && InterlockedCompareExchangePointer((void* volatile*)&res_of(gameObject)->real, nullptr, r) != r)
        return;  // the game released it meanwhile (Resource_Release retires it)
    if (gameAddress) {
        AcquireSRWLockExclusive(&g_gpuLock);
        auto it = g_gpuRanges.find(gameAddress);
        if (it != g_gpuRanges.end() && it->second.res == r) g_gpuRanges.erase(it);
        ReleaseSRWLockExclusive(&g_gpuLock);
    }
    tex_retire(r);
    Retired x{};
    x.res.push_back(r);
    x.frame = g_presents;
    AcquireSRWLockExclusive(&g_retireLock);
    if (!g_retired) g_retired = new std::vector<Retired>;
    g_retired->push_back(std::move(x));
    ReleaseSRWLockExclusive(&g_retireLock);
}
// Queue_PresentX: what was let go two frames ago and before goes now.
void retire_tick(LONG64 frame) {
    std::vector<Retired> due;
    AcquireSRWLockExclusive(&g_retireLock);
    if (g_retired)
        for (size_t i = 0; i < g_retired->size();) {
            if ((*g_retired)[i].frame + 2 <= frame) {
                due.push_back(std::move((*g_retired)[i]));
                (*g_retired)[i] = std::move(g_retired->back());
                g_retired->pop_back();
            } else {
                i++;
            }
        }
    ReleaseSRWLockExclusive(&g_retireLock);
    if (due.empty()) return;
    std::unordered_set<ID3D12Resource*> gone;
    for (const Retired& r : due)
        for (ID3D12Resource* x : r.res) gone.insert(x);
    forget_resources(gone);  // record.h: descriptor records, render target views, census
    for (Retired& r : due) {
        for (ID3D12Resource* x : r.res) x->Release();
        if (r.cpu) VirtualFree(r.cpu, 0, MEM_RELEASE);
    }
    report_removed("after releasing resources the game let go of");
    static LONG64 lastLog = 0;
    if (frame - lastLog >= 600) {
        lastLog = frame;
        lh::log("resources: %lld let go by the game so far (%lld MB of texture memory freed)", (long long)g_retiredCount,
                (long long)(g_retiredBytes >> 20));
    }
}

// The subobjects of a PC-layout pipeline stream: (type, payload offset). False if the layout
// is not one the PC knows.
struct StreamSub { uint32_t type; size_t payload; };
bool walk_stream(const uint8_t* s, size_t n, std::vector<StreamSub>* subs) {
    for (size_t off = 0; off + 4 <= n;) {
        uint32_t type;
        memcpy(&type, s + off, 4);
        if (type >= sizeof(kSub) / sizeof(kSub[0]) || !kSub[type].size) return false;
        size_t payload = off + kSub[type].align;
        if (payload + kSub[type].size > n) return false;
        subs->push_back({type, payload});
        off = (payload + kSub[type].size + 7) & ~(size_t)7;
    }
    return true;
}

ID3D12Device2* device2(void* self) {
    static ID3D12Device2* d2 = nullptr;
    if (!d2) data<DeviceData>(self)->real->QueryInterface(__uuidof(ID3D12Device2), (void**)&d2);
    return d2;
}
void** g_psoVt;
volatile LONG g_psoTotal = 0, g_psoReal = 0, g_psoStandIn = 0;

// First choice for every pipeline: VIctory's offline translation of each shader stage (see
// vsh.h, translated_host.h). The title's stream keeps its state; the shaders become the
// translated DXIL and the root signature the host one built from them.
// S_OK: *out is the pipeline. Anything else: not translatable here (caller falls back).
// LH_DEBUG_PS=1: a pixel stage writing magenta to the pipeline's render targets (uint / sint
// targets get the integer pattern 1, 0, 1, 1), compiled once per target layout; nullptr when off.
// LH_DEBUG_PS: 0 off, 1 magenta pixel stages, 2 also a vertex stage drawing one triangle over
// the whole target from the vertex index alone (no geometry stage).
int debug_level() {
    static const int level = [] {
        char v[8] = {};
        const int l = GetEnvironmentVariableA("LH_DEBUG_PS", v, sizeof(v)) && (v[0] == '1' || v[0] == '2') ? v[0] - '0' : 0;
        lh::log(l == 2   ? "LH_DEBUG_PS=2: magenta pixel stages, vertex stages draw a full-target triangle (diagnostic)"
                : l == 1 ? "LH_DEBUG_PS=1: every translated pixel stage writes magenta (diagnostic)"
                         : "LH_DEBUG_PS is off: pixel stages are the game's (lockhart run ... --magenta turns it on)");
        return l;
    }();
    return level;
}
const std::vector<uint8_t>* debug_vertex_stage() {
    if (debug_level() != 2) return nullptr;
    static std::vector<uint8_t> dxil;
    static bool tried = false;
    AcquireSRWLockExclusive(&g_rectLock);
    if (!tried) {
        tried = true;
        std::string why;
        dxil = rect_compile("float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); "
                            "return float4(p * float2(2, -2) + float2(-1, 1), 0.5, 1); }", 0, &why, "vs");
        if (dxil.empty()) lh::log("LH_DEBUG_PS=2: compiling the triangle vertex stage failed: %s", why.c_str());
    }
    ReleaseSRWLockExclusive(&g_rectLock);
    return dxil.empty() ? nullptr : &dxil;
}
const std::vector<uint8_t>* debug_pixel_stage(const std::vector<StreamSub>& subs, const std::vector<uint8_t>& s) {
    if (!debug_level()) return nullptr;
    uint32_t fmts[8] = {}, count = 1;
    for (const StreamSub& sub : subs)
        if (sub.type == 15) {
            memcpy(fmts, s.data() + sub.payload, 32);
            memcpy(&count, s.data() + sub.payload + 32, 4);
        }
    if (count > 8) count = 8;
    auto kind = [](uint32_t f) {
        switch (f) {
            case 3: case 7: case 12: case 17: case 25: case 30: case 36: case 42: case 50: case 57: case 62: return 'u';
            case 4: case 8: case 14: case 18: case 32: case 38: case 43: case 52: case 59: case 64: return 'i';
            default: return 'f';
        }
    };
    std::string key, hlsl = "struct O {";
    for (uint32_t i = 0; i < count; i++) {
        const char k = kind(fmts[i]);
        key += k;
        hlsl += std::string(k == 'u' ? " uint4" : k == 'i' ? " int4" : " float4") + " t" + std::to_string(i) + " : SV_Target" +
                std::to_string(i) + ";";
    }
    hlsl += " }; O main() { O o;";
    for (uint32_t i = 0; i < count; i++) {
        const char k = key[i];
        hlsl += " o.t" + std::to_string(i) + (k == 'f' ? " = float4(1, 0, 1, 1);" : k == 'u' ? " = uint4(1, 0, 1, 1);" : " = int4(1, 0, 1, 1);");
    }
    hlsl += " return o; }";
    if (!count) hlsl = "void main() {}";
    static std::map<std::string, std::vector<uint8_t>> cache;
    AcquireSRWLockExclusive(&g_rectLock);
    auto it = cache.find(key);
    if (it == cache.end()) {
        std::string why;
        std::vector<uint8_t> dxil = rect_compile(hlsl, 0, &why, "ps");
        if (dxil.empty()) lh::log("LH_DEBUG_PS: compiling the magenta stage failed: %s", why.c_str());
        it = cache.emplace(key, std::move(dxil)).first;
    }
    const std::vector<uint8_t>* r = it->second.empty() ? nullptr : &it->second;
    ReleaseSRWLockExclusive(&g_rectLock);
    return r;
}

HRESULT create_translated_graphics(void* self, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, bool verbose, void** out) {
    std::vector<uint8_t> s(desc->SizeInBytes);
    memcpy(s.data(), desc->pPipelineStateSubobjectStream, desc->SizeInBytes);
    std::vector<StreamSub> subs;
    if (!walk_stream(s.data(), s.size(), &subs) || !device2(self)) return E_INVALIDARG;
    void* titleRoot = nullptr;
    size_t rootAt = SIZE_MAX;
    std::vector<TranslatedStage> stages;
    std::vector<size_t> codeAt;
    for (const StreamSub& sub : subs) {
        if (sub.type == 0) {
            memcpy(&titleRoot, s.data() + sub.payload, 8);
            rootAt = sub.payload;
            continue;
        }
        if (!((sub.type >= 1 && sub.type <= 6) || sub.type == 24 || sub.type == 25)) continue;
        D3D12_SHADER_BYTECODE bc;
        memcpy(&bc, s.data() + sub.payload, sizeof(bc));
        if (!bc.pShaderBytecode || !bc.BytecodeLength) continue;
        const lh::vsh::HostShader* t = find_translation(bc.pShaderBytecode, (size_t)bc.BytecodeLength, false);
        if (!t) {
            if (verbose) lh::log("  translated: no translation for the %s", kSubName[sub.type]);
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        }
        if (t->hasRayQueries) return E_NOTIMPL;
        // For mesh pipelines the stage comes from the translation: the console stream puts its mesh shader in the
        // subobject PC numbers 24 (amplification), so the driver saw ms_6_6 as an AS ("Cannot
        // deduce Pipeline State type"). A mesh shader is retagged as PC subobject 25 (MS).
        // VS and PS keep their subobject's meaning (a console VS may be compiled for another
        // hardware stage); only the 24/25 pair is decided by the translation.
        D3D12_SHADER_VISIBILITY vis = sub.type == 1 ? D3D12_SHADER_VISIBILITY_VERTEX
                                    : sub.type == 2 ? D3D12_SHADER_VISIBILITY_PIXEL
                                    : (sub.type == 24 || sub.type == 25) && t->stage == lh::vsh::Ms ? D3D12_SHADER_VISIBILITY_MESH
                                    : D3D12_SHADER_VISIBILITY_ALL;
        if (vis == D3D12_SHADER_VISIBILITY_ALL) {
            if (verbose) lh::log("  translated: %s stage (VSH stage %u) is not translated (only VS, PS, MS)", kSubName[sub.type], t->stage);
            return E_NOTIMPL;
        }
        if (vis == D3D12_SHADER_VISIBILITY_MESH && sub.type != 25) {
            if (sub.type != 24) return E_NOTIMPL;  // same 16-byte payload, 8-aligned: retag in place
            const uint32_t ms = 25;
            memcpy(s.data() + sub.payload - kSub[24].align, &ms, 4);
        }
        stages.push_back({t, vis});
        codeAt.push_back(sub.payload);
    }
    if (stages.empty() || rootAt == SIZE_MAX) return E_INVALIDARG;
    // Console topology types (VIctory pipeline/host.rs): 19 rectangles, 32 quads. Both draw as
    // triangles; a rectangle pipeline gets the geometry stage that completes each rectangle from
    // its three vertices (rect_gs.h, made here). Quads are drawn as triangle lists, as VIctory
    // does.
    const std::vector<uint8_t>* rectGs = nullptr;
    for (const StreamSub& sub : subs) {
        if (sub.type != 14) continue;  // PRIMITIVE_TOPOLOGY
        uint32_t topo;
        memcpy(&topo, s.data() + sub.payload, 4);
        if (topo != 19 && topo != 32) continue;
        if (topo == 19) {
            const lh::vsh::HostShader *vs = nullptr, *ps = nullptr;
            for (const TranslatedStage& st : stages) {
                if (st.visibility == D3D12_SHADER_VISIBILITY_VERTEX) vs = st.shader;
                if (st.visibility == D3D12_SHADER_VISIBILITY_PIXEL) ps = st.shader;
            }
            rectGs = rect_gs_for(vs, ps);
            if (!rectGs) {
                if (verbose) lh::log("  translated: a rectangle pipeline without its geometry stage");
                return E_NOTIMPL;
            }
        }
        const uint32_t triangle = 3;
        memcpy(s.data() + sub.payload, &triangle, 4);
    }
    auto* tp = new TranslatedPipeline;
    tp->rects = rectGs != nullptr;
    for (const StreamSub& sub : subs) {  // for the census: how the draws are rasterized and fed
        char b[160];
        if (sub.type == 10 || sub.type == 27 || sub.type == 28) {  // rasterizer (fill, cull, front ccw, ...)
            uint32_t r[4] = {};
            memcpy(r, s.data() + sub.payload, 16);
            snprintf(b, sizeof(b), "fill %u cull %u frontCCW %u depth bias %d | ", r[0], r[1], r[2], (int)r[3]);
            tp->state += b;
        } else if (sub.type == 8) {  // blend: render target 0 (enable, src, dest, op, alpha src/dest/op, write mask)
            uint32_t w[12] = {};
            memcpy(w, s.data() + sub.payload, 48);
            snprintf(b, sizeof(b), "blend rt0 %s %u %u op %u | alpha %u %u op %u | mask 0x%x | ", w[2] ? "on" : "off", w[4], w[5], w[6],
                     w[7], w[8], w[9], w[11] & 0xff);
            tp->state += b;
        } else if (sub.type == 12) {  // input layout
            D3D12_INPUT_LAYOUT_DESC il;
            memcpy(&il, s.data() + sub.payload, sizeof(il));
            tp->state += "inputs:";
            for (UINT i = 0; i < il.NumElements && i < 8 && il.pInputElementDescs; i++) {
                const D3D12_INPUT_ELEMENT_DESC& e = il.pInputElementDescs[i];
                snprintf(b, sizeof(b), " %s%u fmt %d slot %u off %u", e.SemanticName ? e.SemanticName : "?", e.SemanticIndex,
                         (int)e.Format, e.InputSlot, e.AlignedByteOffset);
                tp->state += b;
            }
            tp->state += " | ";
        }
    }
    tp->titleRoot = titleRoot;
    tp->tables = root_tables_of(titleRoot);
    ID3D12RootSignature* root = host_root_signature(data<DeviceData>(self)->real, stages.data(), stages.size(), false, &tp->stages);
    if (!root) {
        delete tp;
        return E_FAIL;
    }
    tp->hostRoot = root;
    memcpy(s.data() + rootAt, &root, 8);
    for (size_t i = 0; i < stages.size(); i++) {
        D3D12_SHADER_BYTECODE bc{stages[i].shader->dxil.data(), stages[i].shader->dxil.size()};
        memcpy(s.data() + codeAt[i], &bc, sizeof(bc));
    }
    // Diagnostic (LH_DEBUG_PS=1): every translated pixel stage replaced by one that writes magenta
    // to each render target. Splits a black screen in two: magenta shapes mean draws reach the
    // targets and the screen (so the game's shaders get wrong inputs - textures, views,
    // constants); still black means the draws themselves don't land.
    for (size_t i = 0; i < stages.size(); i++)
        if (stages[i].visibility == D3D12_SHADER_VISIBILITY_PIXEL) {
            if (const std::vector<uint8_t>* dbg = debug_pixel_stage(subs, s)) {
                D3D12_SHADER_BYTECODE bc{dbg->data(), dbg->size()};
                memcpy(s.data() + codeAt[i], &bc, sizeof(bc));
            }
        } else if (stages[i].visibility == D3D12_SHADER_VISIBILITY_VERTEX) {
            if (const std::vector<uint8_t>* dbg = debug_vertex_stage()) {
                D3D12_SHADER_BYTECODE bc{dbg->data(), dbg->size()};
                memcpy(s.data() + codeAt[i], &bc, sizeof(bc));
                rectGs = nullptr;  // the triangle needs no completing
            }
        }
    // Xbox-only pipeline flags are invalid on PC.
    for (const StreamSub& sub : subs)
        if (sub.type == 20) memset(s.data() + sub.payload, 0, 4);
    // Xbox-only render-target / depth formats -> PC ones (as the textures themselves).
    for (const StreamSub& sub : subs) {
        if (sub.type == 15) {  // D3D12_RT_FORMAT_ARRAY: 8 formats, then the count
            uint32_t* f = (uint32_t*)(s.data() + sub.payload);
            for (int i = 0; i < 8; i++) f[i] = pc_format(f[i]);
        } else if (sub.type == 16) {
            uint32_t* f = (uint32_t*)(s.data() + sub.payload);
            *f = pc_format(*f);
        }
    }
    if (rectGs) {
        // The game's stream usually carries an empty GS subobject already (type 5; a second one is
        // "Duplicate Subobject Type", seen in the first run): fill it in. Otherwise append one
        // (D3D12_SHADER_BYTECODE, 8-aligned).
        D3D12_SHADER_BYTECODE gs{rectGs->data(), rectGs->size()};
        size_t gsAt = SIZE_MAX;
        for (const StreamSub& sub : subs)
            if (sub.type == 5) gsAt = sub.payload;
        if (gsAt != SIZE_MAX) {
            D3D12_SHADER_BYTECODE old;
            memcpy(&old, s.data() + gsAt, sizeof(old));
            if (old.pShaderBytecode && old.BytecodeLength) {  // the game's own GS: not ours to replace
                delete tp;
                return E_NOTIMPL;
            }
            memcpy(s.data() + gsAt, &gs, sizeof(gs));
        } else {
        s.resize((s.size() + 7) & ~(size_t)7);
        const size_t at = s.size();
        s.resize(at + 24, 0);
        const uint32_t gsType = 5;
        memcpy(s.data() + at, &gsType, 4);
        memcpy(s.data() + at + 8, &gs, sizeof(gs));
        }
    }
    ID3D12PipelineState* real = nullptr;
    D3D12_PIPELINE_STATE_STREAM_DESC pd{s.size(), s.data()};
    HRESULT hr = device2(self)->CreatePipelineState(&pd, __uuidof(ID3D12PipelineState), (void**)&real);
    if (FAILED(hr)) {
        static volatile LONG refused = 0;
        LONG k = InterlockedIncrement(&refused);
        if (verbose || k <= 8 || (k & (k - 1)) == 0) {
            lh::log("  translated pipeline refused by the driver (0x%08lX, %ld so far)", (unsigned long)hr, k);
            dump_info_queue(self);
        }
        delete tp;
        return hr;
    }
    hr = wrap<UnknownData>("ID3D12PipelineState (Xbox, translated)", g_psoVt, real, out);
    if (SUCCEEDED(hr)) remember_pipeline(*out, tp);
    return hr;
}

HRESULT WINAPI Device_CreatePipelineState(void* self, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID, void** out) {
    if (!out || !desc) return E_POINTER;
    *out = nullptr;
    const LONG index = InterlockedIncrement(&g_psoTotal);
    const bool verbose = index <= 12;
    std::vector<uint8_t> pc(desc->SizeInBytes);
    memcpy(pc.data(), desc->pPipelineStateSubobjectStream, desc->SizeInBytes);
    bool parsed = true, anyShader = false, allDxil = true;
    if (verbose) lh::log("device #86 CreatePipelineState #%ld (stream %zu bytes):", index, (size_t)desc->SizeInBytes);
    for (size_t off = 0; off + 4 <= pc.size();) {
        uint32_t type;
        memcpy(&type, pc.data() + off, 4);
        if (type >= sizeof(kSub) / sizeof(kSub[0]) || !kSub[type].size) {
            if (verbose) lh::log("    subobject type %u at +0x%zx is not a PC type - stream not translatable yet", type, off);
            parsed = false;
            break;
        }
        size_t payload = off + kSub[type].align;  // 4-byte type, payload aligned to its own alignment
        if (kSub[type].align == 4) payload = off + 4;
        if (payload + kSub[type].size > pc.size()) { parsed = false; break; }
        uint8_t* p = pc.data() + payload;
        if (type == 0) {  // root signature: our wrapper -> real
            void* w;
            memcpy(&w, p, 8);
            IUnknown* r = nullptr;
            if (w && !safe_read_bytes(&r, lh::probe_data(w), sizeof(r))) {
                if (verbose) lh::log("    root signature pointer %p is not readable - stream misparsed?", w);
                parsed = false;
                break;
            }
            memcpy(p, &r, 8);
        } else if ((type >= 1 && type <= 6) || type == 24 || type == 25) {
            D3D12_SHADER_BYTECODE bc;
            memcpy(&bc, p, sizeof(bc));
            if (bc.pShaderBytecode && bc.BytecodeLength) {
                bool dxil = false;
                anyShader = true;
                describe_shader(kSubName[type], bc.pShaderBytecode, bc.BytecodeLength, verbose, &dxil);
                allDxil = allDxil && dxil;
            }
        }
        if (verbose) lh::log("    +0x%03zx %s", off, kSubName[type]);
        off = (payload + kSub[type].size + 7) & ~(size_t)7;
    }
    if (parsed && anyShader) {
        HRESULT th = create_translated_graphics(self, desc, verbose, out);
        if (SUCCEEDED(th)) {
            LONG r = InterlockedIncrement(&g_psoReal);
            static volatile LONG tx = 0;
            LONG t = InterlockedIncrement(&tx);
            if (verbose || (t & (t - 1)) == 0) lh::log("  -> translated pipeline #%ld (%ld real so far)", t, r);
            return S_OK;
        }
    }
    HRESULT hr = E_FAIL;
    ID3D12PipelineState* real = nullptr;
    if (parsed && device2(self)) {
        D3D12_PIPELINE_STATE_STREAM_DESC pd{pc.size(), pc.data()};
        hr = device2(self)->CreatePipelineState(&pd, __uuidof(ID3D12PipelineState), (void**)&real);
    }
    if (FAILED(hr) && parsed && device2(self)) {
        if (verbose) dump_info_queue(self);
        // Second try: shaders re-packed with only PC parts and freshly signed.
        for (size_t off = 0; off + 4 <= pc.size();) {
            uint32_t type;
            memcpy(&type, pc.data() + off, 4);
            if (type >= sizeof(kSub) / sizeof(kSub[0]) || !kSub[type].size) break;
            size_t payload = off + (kSub[type].align == 4 ? 4 : 8);
            if ((type >= 1 && type <= 6) || type == 24 || type == 25) {
                D3D12_SHADER_BYTECODE bc;
                memcpy(&bc, pc.data() + payload, sizeof(bc));
                if (bc.pShaderBytecode && bc.BytecodeLength >= 32) {
                    if (auto* re = pc_container((const uint8_t*)bc.pShaderBytecode, bc.BytecodeLength)) {
                        bc.pShaderBytecode = re->data();
                        bc.BytecodeLength = re->size();
                        memcpy(pc.data() + payload, &bc, sizeof(bc));
                    }
                }
            }
            off = (payload + kSub[type].size + 7) & ~(size_t)7;
        }
        D3D12_PIPELINE_STATE_STREAM_DESC pd2{pc.size(), pc.data()};
        HRESULT hr2 = device2(self)->CreatePipelineState(&pd2, __uuidof(ID3D12PipelineState), (void**)&real);
        if (verbose) {
            lh::log("  retry with re-packed, re-signed shaders -> 0x%08lX", (unsigned long)hr2);
            if (FAILED(hr2)) dump_info_queue(self);
        }
        if (SUCCEEDED(hr2)) hr = hr2;
    }
    if (SUCCEEDED(hr)) {
        InterlockedIncrement(&g_psoReal);
        if (verbose) lh::log("  -> real PC pipeline created");
        return wrap<UnknownData>("ID3D12PipelineState (Xbox)", g_psoVt, real, out);
    }
    LONG stand = InterlockedIncrement(&g_psoStandIn);
    if (verbose || (stand & (stand - 1)) == 0)
        lh::log("  -> PC driver refused (0x%08lX; %s) - stand-in pipeline #%ld (%ld real so far). SHADER WALL", (unsigned long)hr,
                !parsed ? "stream layout differs" : !anyShader ? "no shaders" : allDxil ? "shaders have DXIL" : "shaders have no DXIL part",
                stand, g_psoReal);
    void* obj = lh::make_probe_object("ID3D12PipelineState (Xbox, stand-in)", g_psoVt, sizeof(UnknownData));
    if (!obj) return E_OUTOFMEMORY;
    *out = obj;
    return S_OK;
}

// The descriptor tables of a root signature, per root parameter: 0 for other parameters, else
// kind << 30 | descriptors (kind 1 views, 2 samplers), the descriptors being the end of its last
// range (ranges appended in order; an unbounded range counts as kUnboundedTable).
constexpr uint32_t kUnboundedTable = 4096;
SRWLOCK g_rootTablesLock = SRWLOCK_INIT;
std::map<void*, std::vector<uint32_t>>* g_rootTables;
volatile LONG g_unboundedTables = 0;
std::vector<uint32_t> root_tables(const void* blob, SIZE_T size) {
    std::vector<uint32_t> out;
    typedef HRESULT(WINAPI * DeserFn)(const void*, SIZE_T, REFIID, void**);
    static auto deser = (DeserFn)GetProcAddress(pc_d3d12(), "D3D12CreateVersionedRootSignatureDeserializer");
    ID3D12VersionedRootSignatureDeserializer* d = nullptr;
    if (!deser || FAILED(deser(blob, size, __uuidof(ID3D12VersionedRootSignatureDeserializer), (void**)&d))) return out;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
    if (SUCCEEDED(d->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v)) && v) {
        const D3D12_ROOT_SIGNATURE_DESC1& r = v->Desc_1_1;
        out.assign(r.NumParameters, 0);
        for (UINT i = 0; i < r.NumParameters; i++) {
            const D3D12_ROOT_PARAMETER1& p = r.pParameters[i];
            if (p.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
            uint64_t at = 0, end = 0;
            uint32_t kind = 1;
            for (UINT k = 0; k < p.DescriptorTable.NumDescriptorRanges; k++) {
                const D3D12_DESCRIPTOR_RANGE1& g = p.DescriptorTable.pDescriptorRanges[k];
                if (g.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) kind = 2;
                if (g.OffsetInDescriptorsFromTableStart != D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND) at = g.OffsetInDescriptorsFromTableStart;
                uint64_t n = g.NumDescriptors;
                if (g.NumDescriptors == 0xFFFFFFFFu) {
                    n = kUnboundedTable;
                    if (InterlockedIncrement(&g_unboundedTables) <= 4)
                        lh::log("descriptors: a root signature table range is unbounded - %u descriptors of it are kept", kUnboundedTable);
                }
                at += n;
                end = at > end ? at : end;
            }
            if (end > 0x3fffffff) end = 0x3fffffff;
            out[i] = kind << 30 | (uint32_t)end;
        }
    }
    d->Release();
    return out;
}
std::vector<uint32_t> root_tables_of(void* wrapped) {
    std::vector<uint32_t> t;
    AcquireSRWLockShared(&g_rootTablesLock);
    if (g_rootTables) {
        auto it = g_rootTables->find(wrapped);
        if (it != g_rootTables->end()) t = it->second;
    }
    ReleaseSRWLockShared(&g_rootTablesLock);
    return t;
}

// Log a root signature's layout (what it provides to shaders), via the PC deserializer.
void describe_root_signature(const void* blob, SIZE_T size) {
    typedef HRESULT(WINAPI * DeserFn)(const void*, SIZE_T, REFIID, void**);
    static auto deser = (DeserFn)GetProcAddress(pc_d3d12(), "D3D12CreateVersionedRootSignatureDeserializer");
    ID3D12VersionedRootSignatureDeserializer* d = nullptr;
    if (!deser || FAILED(deser(blob, size, __uuidof(ID3D12VersionedRootSignatureDeserializer), (void**)&d))) return;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
    if (SUCCEEDED(d->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v)) && v) {
        const D3D12_ROOT_SIGNATURE_DESC1& r = v->Desc_1_1;
        lh::log("    root signature: %u parameters, %u static samplers, flags 0x%x", r.NumParameters, r.NumStaticSamplers,
                (unsigned)r.Flags);
        static const char* kRange[] = {"SRV", "UAV", "CBV", "Sampler"};
        for (UINT i = 0; i < r.NumParameters; i++) {
            const D3D12_ROOT_PARAMETER1& p = r.pParameters[i];
            switch (p.ParameterType) {
                case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                    lh::log("      [%u] table, %u ranges, visibility %d", i, p.DescriptorTable.NumDescriptorRanges,
                            (int)p.ShaderVisibility);
                    for (UINT k = 0; k < p.DescriptorTable.NumDescriptorRanges; k++) {
                        const D3D12_DESCRIPTOR_RANGE1& g = p.DescriptorTable.pDescriptorRanges[k];
                        lh::log("          %s x%d from register %u space %u (offset %d, flags 0x%x)",
                                (unsigned)g.RangeType < 4 ? kRange[g.RangeType] : "?", (int)g.NumDescriptors,
                                g.BaseShaderRegister, g.RegisterSpace, (int)g.OffsetInDescriptorsFromTableStart, (unsigned)g.Flags);
                    }
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                    lh::log("      [%u] %u constants at b%u space %u, visibility %d", i, p.Constants.Num32BitValues,
                            p.Constants.ShaderRegister, p.Constants.RegisterSpace, (int)p.ShaderVisibility);
                    break;
                default:
                    lh::log("      [%u] root %s at register %u space %u, visibility %d", i,
                            p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ? "CBV"
                            : p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ? "SRV" : "UAV",
                            p.Descriptor.ShaderRegister, p.Descriptor.RegisterSpace, (int)p.ShaderVisibility);
            }
        }
    }
    d->Release();
}

void log_bytes(const char* what, const void* p, size_t n) {
    char line[3 * 64 + 1];
    for (size_t o = 0; o < n; o += 64) {
        size_t k = n - o < 64 ? n - o : 64, w = 0;
        uint8_t buf[64];
        if (!safe_read_bytes(buf, (const uint8_t*)p + o, k)) {
            lh::log("%s +0x%zx: (unreadable)", what, o);
            return;
        }
        for (size_t i = 0; i < k; i++) w += snprintf(line + w, sizeof(line) - w, "%02x", buf[i]);
        lh::log("%s +0x%03zx: %s", what, o, line);
    }
}

// device #57 (Xbox): another pipeline-state creation (riid IID_ID3D12PipelineState), from
// game+0x142477552 with the desc at cache entry +0x40 (first field set just before the call).
// Layout not identified yet: log it and hand back a stand-in so start-up continues.
// Identified (VIctory device.rs): #57 = 0x1c8 DeserializeGraphicsPipelineStateX and #67 = 0x218
// DeserializeComputePipelineStateX - pipelines the game cached in the console driver's own form.
// Refusing them (out null, E_NOTIMPL) makes the game build the pipeline from its shader
// containers instead (#86 CreatePipelineState / #62 CreateComputePipelineStateX), which the
// offline translations cover. Answering S_OK with a stand-in made it skip that and keep empty
// shader programs (the crash at game+0xb5a5f8 reading a program's +0x68).
HRESULT WINAPI Device_DeserializePipelineX(void* self, const void* desc, REFIID, void** out, int slot) {
    if (out) *out = nullptr;
    static volatile LONG n[2] = {0, 0};
    LONG k = InterlockedIncrement(&n[slot == 67]);
    if (k == 1 || (k & (k - 1)) == 0)
        lh::log("device #%d Deserialize%sPipelineStateX #%ld - refused (E_NOTIMPL): the game builds it from its shader containers", slot,
                slot == 67 ? "Compute" : "Graphics", k);
    return E_NOTIMPL;
}
HRESULT WINAPI Device_CreatePipelineState57(void* self, const void* desc, REFIID riid, void** out) {
    return Device_DeserializePipelineX(self, desc, riid, out, 57);
}
HRESULT WINAPI Device_DeserializeCompute67(void* self, const void* desc, REFIID riid, void** out) {
    return Device_DeserializePipelineX(self, desc, riid, out, 67);
}

// device #108: GetResourceAllocationInfo1(visibleMask, count, descs, D3D12_RESOURCE_ALLOCATION_INFO1* perDesc)
// -> struct (Xbox ABI: result pointer first). game+0x140abfd80 asks with alignment 4 KB first and
// again with 0 if that is refused (PC answers 64 KB alignment for most resources).
D3D12_RESOURCE_ALLOCATION_INFO* WINAPI Device_GetResourceAllocationInfo1(D3D12_RESOURCE_ALLOCATION_INFO* ret, void* self, UINT mask,
                                                                        UINT n, const D3D12_RESOURCE_DESC* descs,
                                                                        D3D12_RESOURCE_ALLOCATION_INFO1* each) {
    order_sret(ret, self);
    Device_GetResourceAllocationInfo(ret, self, mask, n, descs);
    if (each) {
        UINT64 off = 0;
        for (UINT i = 0; i < n; i++) {
            D3D12_RESOURCE_ALLOCATION_INFO one;
            Device_GetResourceAllocationInfo(&one, self, mask, 1, descs + i);
            UINT64 a = one.Alignment ? one.Alignment : 1;
            off = (off + a - 1) / a * a;
            each[i].Offset = off;
            each[i].Alignment = one.Alignment;
            each[i].SizeInBytes = one.SizeInBytes;
            off += one.SizeInBytes;
        }
    }
    return ret;
}

// device #67 (Xbox): CreateComputePipelineState(desc, riid, &pso). From game+0x142480050 the
// desc lives in the game's pipeline cache entry with the root signature written into its first
// field just before the call - the D3D12_COMPUTE_PIPELINE_STATE_DESC layout {root signature,
// CS bytecode, node mask, cached PSO, flags}. Called from many worker threads at once.
HRESULT WINAPI Device_CreateComputePipelineState(void* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* x, REFIID, void** out);
// device #62 (Xbox, 0x1f0): CreateComputePipelineStateX(desc, extension count, extensions, riid,
// out) - the plain compute description {root signature, CS bytecode, ...} plus console shader
// settings (ignored, as VIctory does).
HRESULT WINAPI Device_CreateComputePipelineStateX(void* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* x, UINT, const void*, REFIID riid,
                                                  void** out) {
    return Device_CreateComputePipelineState(self, x, riid, out);
}
HRESULT WINAPI Device_CreateComputePipelineState(void* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* x, REFIID, void** out) {
    if (!out || !x) return E_POINTER;
    *out = nullptr;
    const LONG index = InterlockedIncrement(&g_psoTotal);
    static volatile LONG cs = 0;
    const bool verbose = InterlockedIncrement(&cs) <= 6;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pc = *x;
    pc.NodeMask = 0;
    pc.CachedPSO = {};
    pc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;  // Xbox-only bits (0x180, 0x240, ...) are invalid on PC
    if (verbose) {
        log_bytes("  desc", x, 0x40);
        if (x->CS.pShaderBytecode && x->CS.BytecodeLength < 4096) log_bytes("  CS bytes", x->CS.pShaderBytecode, (size_t)x->CS.BytecodeLength);
    }
    if (x->CS.BytecodeLength < 32) {
        // Not a shader container: a small Xbox reference (seen: 28 bytes). Not understood yet.
        LONG stand = InterlockedIncrement(&g_psoStandIn);
        if (verbose || (stand & (stand - 1)) == 0)
            lh::log("  -> compute shader is a %zu-byte Xbox reference, not a container - stand-in #%ld", (size_t)x->CS.BytecodeLength, stand);
        void* obj = lh::make_probe_object("ID3D12PipelineState (Xbox, stand-in)", g_psoVt, sizeof(UnknownData));
        if (!obj) return E_OUTOFMEMORY;
        *out = obj;
        return S_OK;
    }
    IUnknown* realRoot = nullptr;
    bool ok = true;
    if (x->pRootSignature && !safe_read_bytes(&realRoot, lh::probe_data((void*)x->pRootSignature), sizeof(realRoot))) ok = false;
    pc.pRootSignature = (ID3D12RootSignature*)realRoot;
    bool dxil = false;
    if (verbose) {
        lh::log("device #62 CreateComputePipelineStateX #%ld (root signature %p, CS %p, %zu bytes, flags 0x%x)", index,
                x->pRootSignature, x->CS.pShaderBytecode, (size_t)x->CS.BytecodeLength, (unsigned)x->Flags);
        describe_shader("CS", x->CS.pShaderBytecode, x->CS.BytecodeLength, true, &dxil);
    }
    HRESULT hr = E_FAIL;
    ID3D12PipelineState* real = nullptr;
    ID3D12Device* dev = data<DeviceData>(self)->real;
    // First choice: VIctory's offline translation (translated_host.h).
    if (const lh::vsh::HostShader* t = find_translation(x->CS.pShaderBytecode, (size_t)x->CS.BytecodeLength, false);
        t && !t->hasRayQueries) {
        TranslatedStage st{t, D3D12_SHADER_VISIBILITY_ALL};
        auto* tp = new TranslatedPipeline;
        tp->compute = true;
        tp->titleRoot = (void*)x->pRootSignature;
        tp->tables = root_tables_of(tp->titleRoot);
        if (ID3D12RootSignature* root = host_root_signature(dev, &st, 1, true, &tp->stages)) {
            tp->hostRoot = root;
            D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
            d.pRootSignature = root;
            d.CS = {t->dxil.data(), t->dxil.size()};
            hr = dev->CreateComputePipelineState(&d, __uuidof(ID3D12PipelineState), (void**)&real);
            if (SUCCEEDED(hr) && SUCCEEDED(wrap<UnknownData>("ID3D12PipelineState (Xbox, translated)", g_psoVt, real, out))) {
                remember_pipeline(*out, tp);
                LONG r = InterlockedIncrement(&g_psoReal);
                static volatile LONG tx = 0;
                LONG k = InterlockedIncrement(&tx);
                if (verbose || (k & (k - 1)) == 0) lh::log("  -> translated compute pipeline #%ld (%ld real so far)", k, r);
                return S_OK;
            }
            static volatile LONG refused = 0;
            LONG k = InterlockedIncrement(&refused);
            if (verbose || k <= 8 || (k & (k - 1)) == 0) {
                lh::log("  translated compute pipeline refused by the driver (0x%08lX, %ld so far)", (unsigned long)hr, k);
                dump_info_queue(self);
            }
        }
        delete tp;
        hr = E_FAIL;
    }
    if (ok) {
        hr = dev->CreateComputePipelineState(&pc, __uuidof(ID3D12PipelineState), (void**)&real);
        if (FAILED(hr) && x->CS.pShaderBytecode && x->CS.BytecodeLength >= 32) {
            if (verbose) dump_info_queue(self);
            if (auto* re = pc_container((const uint8_t*)x->CS.pShaderBytecode, x->CS.BytecodeLength)) {
                pc.CS.pShaderBytecode = re->data();
                pc.CS.BytecodeLength = re->size();
                hr = dev->CreateComputePipelineState(&pc, __uuidof(ID3D12PipelineState), (void**)&real);
                if (verbose) lh::log("  retry with re-packed shader -> 0x%08lX", (unsigned long)hr);
            }
        }
    }
    if (SUCCEEDED(hr)) {
        LONG r = InterlockedIncrement(&g_psoReal);
        if (verbose || (r & (r - 1)) == 0) lh::log("  -> real PC compute pipeline (%ld real so far)", r);
        return wrap<UnknownData>("ID3D12PipelineState (Xbox)", g_psoVt, real, out);
    }
    if (verbose) dump_info_queue(self);
    LONG stand = InterlockedIncrement(&g_psoStandIn);
    if (verbose || (stand & (stand - 1)) == 0)
        lh::log("  -> compute pipeline refused (0x%08lX) - stand-in #%ld (%ld real so far)", (unsigned long)hr, stand, g_psoReal);
    void* obj = lh::make_probe_object("ID3D12PipelineState (Xbox, stand-in)", g_psoVt, sizeof(UnknownData));
    if (!obj) return E_OUTOFMEMORY;
    *out = obj;
    return S_OK;
}

// Flags PC needs but Xbox root signatures leave out: input assembler (any VS with vertex
// inputs) and direct descriptor-heap indexing (SM 6.6 ResourceDescriptorHeap[] /
// SamplerDescriptorHeap[], which the console allows without the flags).
const D3D12_ROOT_SIGNATURE_FLAGS kAddFlags = (D3D12_ROOT_SIGNATURE_FLAGS)(
    D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
    D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED);
ID3DBlob* patch_root_signature(const void* blob, SIZE_T size) {
    typedef HRESULT(WINAPI * DeserFn)(const void*, SIZE_T, REFIID, void**);
    typedef HRESULT(WINAPI * SerFn)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
    static auto deser = (DeserFn)GetProcAddress(pc_d3d12(), "D3D12CreateVersionedRootSignatureDeserializer");
    static auto ser = (SerFn)GetProcAddress(pc_d3d12(), "D3D12SerializeVersionedRootSignature");
    if (!deser || !ser) return nullptr;
    ID3D12VersionedRootSignatureDeserializer* d = nullptr;
    if (FAILED(deser(blob, size, __uuidof(ID3D12VersionedRootSignatureDeserializer), (void**)&d))) return nullptr;
    ID3DBlob* out = nullptr;
    // (returns the desc directly, no HRESULT)
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = d->GetUnconvertedRootSignatureDesc();
    if (v) {
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC copy = *v;
        bool changed = false;
        if (copy.Version == D3D_ROOT_SIGNATURE_VERSION_1_0) {
            changed = (copy.Desc_1_0.Flags & kAddFlags) != kAddFlags;
            copy.Desc_1_0.Flags |= kAddFlags;
        } else if (copy.Version == D3D_ROOT_SIGNATURE_VERSION_1_1) {
            changed = (copy.Desc_1_1.Flags & kAddFlags) != kAddFlags;
            copy.Desc_1_1.Flags |= kAddFlags;
        } else {
            changed = (copy.Desc_1_2.Flags & kAddFlags) != kAddFlags;
            copy.Desc_1_2.Flags |= kAddFlags;
        }
        ID3DBlob* err = nullptr;
        if (changed && FAILED(ser(&copy, &out, &err))) out = nullptr;
        if (err) {
            lh::log("    root signature re-serialize failed: %s", (const char*)err->GetBufferPointer());
            err->Release();
        }
    }
    d->Release();  // (the desc points into the deserializer; serialization above is done)
    return out;
}

// device #16 CreateRootSignature(nodeMask, blob, size, riid, &root). The blob comes from the
// game's compiled shaders; PC accepts standard serialized root signatures. Logged either way.
HRESULT WINAPI Device_CreateRootSignature(void* self, UINT, const void* blob, SIZE_T size, REFIID, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    ID3D12RootSignature* rs = nullptr;
    // Xbox root signatures leave out D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT,
    // which PC requires whenever a vertex shader reads vertex inputs ("Root Signature doesn't
    // match Vertex Shader"). Re-serialize with that flag added.
    ID3DBlob* patched = patch_root_signature(blob, size);
    HRESULT hr = data<DeviceData>(self)->real->CreateRootSignature(
        0, patched ? patched->GetBufferPointer() : blob, patched ? patched->GetBufferSize() : size,
        __uuidof(ID3D12RootSignature), (void**)&rs);
    if (FAILED(hr) && patched) {
        lh::log("    root signature with added PC flags refused (0x%08lX) - using the original", (unsigned long)hr);
        hr = data<DeviceData>(self)->real->CreateRootSignature(0, blob, size, __uuidof(ID3D12RootSignature), (void**)&rs);
    } else if (patched) {
        static volatile LONG pn = 0;
        if (InterlockedIncrement(&pn) <= 5) lh::log("    root signature created with PC flags added (input assembler, direct heap indexing)");
    }
    if (patched) patched->Release();
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 20 || FAILED(hr)) {
        const uint8_t* b = (const uint8_t*)blob;
        uint32_t want[4] = {0, 0, 0, 0};
        if (size >= 32) dxbc_checksum(b, (uint32_t)size, want);  // checks Lockhart's checksum code too
        lh::log("device #16 CreateRootSignature(%zu bytes, starts %02x%02x%02x%02x, digest %s) -> 0x%08lX", (size_t)size,
                size > 0 ? b[0] : 0, size > 1 ? b[1] : 0, size > 2 ? b[2] : 0, size > 3 ? b[3] : 0,
                size >= 32 && memcmp(b + 4, want, 16) == 0 ? "matches" : "differs", (unsigned long)hr);
    }
    if (n <= 20) describe_root_signature(blob, size);
    if (FAILED(hr)) return hr;
    std::vector<uint32_t> tables = root_tables(blob, size);
    hr = wrap<UnknownData>("ID3D12RootSignature (Xbox)", g_sigVt, rs, out);
    if (SUCCEEDED(hr)) {
        AcquireSRWLockExclusive(&g_rootTablesLock);
        if (!g_rootTables) g_rootTables = new std::map<void*, std::vector<uint32_t>>;
        (*g_rootTables)[*out] = std::move(tables);
        ReleaseSRWLockExclusive(&g_rootTablesLock);
    }
    return hr;
}

ID3D12Device* create_pc_device() {
    typedef HRESULT(WINAPI * CreateFn)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    auto create = pc_d3d12() ? (CreateFn)GetProcAddress(pc_d3d12(), "D3D12CreateDevice") : nullptr;
    if (!create) return nullptr;
    // Use the discrete GPU: on laptops the default adapter is usually the integrated one.
    // Pick the hardware adapter with the most dedicated video memory.
    IDXGIAdapter1* best = nullptr;
    SIZE_T bestMem = 0;
    if (IDXGIFactory1* f = dxgi_factory()) {
        IDXGIAdapter1* a = nullptr;
        for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            lh::log("d3d12: adapter %u \"%ls\" %llu MB%s", i, d.Description,
                    (unsigned long long)(d.DedicatedVideoMemory >> 20),
                    (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? " (software)" : "");
            if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && d.DedicatedVideoMemory > bestMem) {
                if (best) best->Release();
                best = a;
                bestMem = d.DedicatedVideoMemory;
            } else {
                a->Release();
            }
        }
    }
    // LH_D3D_DEBUG=1: turn on the D3D12 debug layer (needs Windows "Graphics Tools" optional
    // feature) so the driver's reasons for refusing things are written to the log.
    char dbg[8] = "";
    if (GetEnvironmentVariableA("LH_D3D_DEBUG", dbg, sizeof(dbg)) && dbg[0] == '1') {
        typedef HRESULT(WINAPI * GetDebugFn)(REFIID, void**);
        auto getDebug = (GetDebugFn)GetProcAddress(pc_d3d12(), "D3D12GetDebugInterface");
        ID3D12Debug* debug = nullptr;
        if (getDebug && SUCCEEDED(getDebug(__uuidof(ID3D12Debug), (void**)&debug))) {
            debug->EnableDebugLayer();
            debug->Release();
            lh::log("d3d12: debug layer enabled (LH_D3D_DEBUG=1)");
        } else {
            lh::log("d3d12: LH_D3D_DEBUG=1 but the debug layer is not installed (Settings > Optional features > Graphics Tools)");
        }
    }
    // DRED: on a device removal, where the GPU faulted and how far each list got
    // (report_removed). Small cost; LH_DRED=0 turns it off.
    char dred[8] = "";
    if (!(GetEnvironmentVariableA("LH_DRED", dred, sizeof(dred)) && dred[0] == '0')) {
        typedef HRESULT(WINAPI * GetDebugFn)(REFIID, void**);
        auto getDebug = (GetDebugFn)GetProcAddress(pc_d3d12(), "D3D12GetDebugInterface");
        ID3D12DeviceRemovedExtendedDataSettings* ds = nullptr;
        if (getDebug && SUCCEEDED(getDebug(__uuidof(ID3D12DeviceRemovedExtendedDataSettings), (void**)&ds))) {
            ds->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            ds->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            ds->Release();
            lh::log("d3d12: DRED on (device-removal diagnostics)");
        }
    }
    ID3D12Device* dev = nullptr;
    HRESULT hr = create(best, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), (void**)&dev);
    if (best) best->Release();
    if (FAILED(hr)) {
        lh::log("d3d12: PC D3D12CreateDevice failed 0x%08lX", (unsigned long)hr);
        return nullptr;
    }
    LUID luid = dev->GetAdapterLuid();
    lh::log("d3d12: real PC device created (adapter LUID %08lx:%08lx)", (unsigned long)luid.HighPart,
            (unsigned long)luid.LowPart);
    return dev;
}

}  // namespace

LH_EXPORT(lh_D3D12XboxCreateDevice, "D3D12XboxCreateDevice")
extern "C" HRESULT WINAPI lh_D3D12XboxCreateDevice(void* adapter, const void* params, const void* riid, void** device) {
    lh::log("D3D12XboxCreateDevice(adapter %p)", adapter);
    log_dwords("params", params, 16);
    log_guid("riid", riid);
    if (!device) return S_FALSE;  // "could a device be created?" -> yes
    static void* instance = [] {
        g_queueVt = lh::probe_vtable_copy();
        g_queueVt[6] = (void*)&Object_SetName;
        // The console's newer queue layout (VIctory queue.rs: every slot from 14 on is two later
        // than on PC; 14/15 are InsertGpuMarker/InsertTimingMarker). Lockhart had Signal/Wait
        // at 14/15 before - wrong for this game.
        g_queueVt[10] = (void*)&Queue_ExecuteCommandLists;
        for (int i = 11; i <= 15; i++) g_queueVt[i] = (void*)&Queue_Marker;  // SetMarker, Begin/EndEvent, GPU/timing markers
        g_queueVt[16] = (void*)&Queue_Signal;     // 0x80
        g_queueVt[17] = (void*)&Queue_Wait;       // 0x88
        g_queueVt[18] = (void*)&Queue_GetTimestampFrequency;  // 0x90 (game+0x142484180)
        g_queueVt[19] = (void*)&Queue_ClockCalibration;       // 0x98
        g_queueVt[23] = (void*)&Queue_SuspendX;   // 0xb8
        g_queueVt[24] = (void*)&Queue_ResumeX;    // 0xc0
        g_queueVt[28] = (void*)&Queue_GetDesc;    // 0xe0
        g_queueVt[31] = (void*)&Queue_CopyPageMappings;  // 0xf8
        g_queueVt[32] = (void*)&Queue_PresentX;   // 0x100
        g_queueVt[34] = (void*)&Queue_Signal2X;   // 0x110
        g_queueVt[35] = (void*)&Queue_ExecuteCommandLists2X;  // 0x118
        g_queueVt[37] = (void*)&Queue_WaitX;      // 0x128
        g_allocVt = lh::probe_vtable_copy();
        g_allocVt[6] = (void*)&Object_SetName;
        g_allocVt[8] = (void*)&Allocator_Reset;
        g_allocVt[9] = (void*)&Allocator_SetCallback;
        g_sigVt = lh::probe_vtable_copy();
        g_sigVt[6] = (void*)&Object_SetName;
        g_listVt = lh::probe_vtable_copy();
        g_listVt[6] = (void*)&Object_SetName;
        install_list_methods(g_listVt);  // command_list.h
        install_record_methods(g_listVt);  // record.h (LH_DRAW=0: counted only)
        g_fenceVt = lh::probe_vtable_copy();
        g_fenceVt[6] = (void*)&Object_SetName;
        g_fenceVt[8] = (void*)&Fence_GetCompletedValue;
        g_fenceVt[9] = (void*)&Fence_SetEventOnCompletion;
        g_fenceVt[10] = (void*)&Fence_Signal;
        g_fenceVt[11] = (void*)&Fence_GetCreationFlags;
        g_fenceVt[12] = (void*)&Fence_GetGPUVirtualAddress;
        void** vt = lh::probe_vtable_copy();
        vt[0] = (void*)&Device_QueryInterface;
        vt[133] = (void*)&Device_CreatePlacedResourceX;
        vt[14] = (void*)&Device_CreateDescriptorHeap;
        vt[16] = (void*)&Device_CreateRootSignature;
        vt[17] = (void*)&Device_CreateConstantBufferView;
        vt[18] = (void*)&Device_CreateShaderResourceView;
        vt[19] = (void*)&Device_CreateUnorderedAccessView;
        vt[20] = (void*)&Device_CreateRenderTargetView;
        vt[21] = (void*)&Device_CreateDepthStencilView;
        vt[22] = (void*)&Device_CreateSampler;
        vt[23] = (void*)&Device_CopyDescriptors;
        vt[24] = (void*)&Device_CopyDescriptorsSimple;
        vt[70] = (void*)&Device_CreateShaderResourceViewAtAddress;
        vt[71] = (void*)&Device_CreateUnorderedAccessViewAtAddress;
        vt[25] = (void*)&Device_GetResourceAllocationInfo;
        vt[61] = (void*)&Device_CreateSamplerX;
        vt[86] = (void*)&Device_CreatePipelineState;
        vt[62] = (void*)&Device_CreateComputePipelineStateX;
        vt[67] = (void*)&Device_DeserializeCompute67;
        vt[57] = (void*)&Device_CreatePipelineState57;
        vt[108] = (void*)&Device_GetResourceAllocationInfo1;
        g_psoVt = lh::probe_vtable_copy();
        g_psoVt[6] = (void*)&Object_SetName;
        vt[4] = (void*)&Device_SetPrivateData;
        vt[27] = (void*)&Device_CreateCommittedResource;
        vt[127] = (void*)&Device_CreateCommittedResource3X;
        vt[49] = (void*)&Device_Ignored<49>;   // (0x11f, 1) setting, only on new enough drivers
        vt[50] = (void*)&Device_Ignored<50>;   // registers GPU fault callbacks
        vt[119] = (void*)&Device_Ignored<119>; // called from inside those callbacks
        vt[132] = (void*)&Device_Ignored<132>; // (3), right after #50
        g_heapVt = lh::probe_vtable_copy();
        g_heapVt[6] = (void*)&Object_SetName;
        g_heapVt[8] = (void*)&Heap_GetDesc;
        g_heapVt[9] = (void*)&Heap_GetCPUDescriptorHandleForHeapStart;
        g_heapVt[10] = (void*)&Heap_GetGPUDescriptorHandleForHeapStart;
        g_resourceVt = lh::probe_vtable_copy();
        g_resourceVt[6] = (void*)&Object_SetName;
        g_resourceVt[8] = (void*)&Resource_Map;
        g_resourceVt[9] = (void*)&Resource_Unmap;
        g_resourceVt[10] = (void*)&Resource_GetDesc;
        g_resourceVt[11] = (void*)&Resource_GetGPUVirtualAddress;
        g_resourceVt[1] = (void*)&Resource_AddRef;
        g_resourceVt[2] = (void*)&Resource_Release;
        vt[6] = (void*)&Object_SetName;
        vt[8] = (void*)&Device_CreateCommandQueue;
        vt[26] = (void*)&Device_GetCustomHeapProperties;
        vt[36] = (void*)&Device_CreateFence;
        vt[48] = (void*)&Device_CreateCommandQueueX;
        vt[9] = (void*)&Device_CreateCommandAllocator;
        vt[15] = (void*)&Device_GetDescriptorHandleIncrementSize;
        vt[41] = (void*)&Device_CreateCommandSignature;
        vt[73] = (void*)&Device_CreateCommandListX;
        vt[78] = (void*)&Device_SetFrameIntervalX;
        vt[74] = (void*)&Device_RegisterPagePoolX;
        vt[39] = (void*)&Device_CreateQueryHeap;
        vt[79] = (void*)&Device_ScheduleFrameEventX;
        vt[80] = (void*)&Device_WaitFrameEventX;
        vt[81] = (void*)&Device_GetFrameStatisticsX;
        void* obj = lh::make_probe_object("ID3D12Device (Xbox)", vt, sizeof(DeviceData));
        // Byte 0x18 of the console device: non-zero sends the calls the game would otherwise
        // inline to the device (VIctory device.rs `out_of_line`). The game tests it before making
        // a constant buffer view: zero, and it writes the console's own buffer descriptor (V#)
        // into the descriptor (game+0x4d9f5dc, +0x6ddf5, +0x247924f, +0x4da8efd, +0x4e6d12d,
        // +0x4eecd63: `cmp byte [device+0x18], 0`, then vtable +0x88 = #17 or the V# words
        // base|stride 16, records = size/16, 0x0002403c). Those reached the tables untagged and
        // every shader read its constants as zero (the black screen: vertices all at 0).
        if (obj) ((uint8_t*)obj)[0x18] = 1;
        if (obj) g_pcDevice = data<DeviceData>(obj)->real = create_pc_device();
        return obj;
    }();
    *device = instance;
    return instance ? S_OK : E_OUTOFMEMORY;
}

// For xg_xs (texture layout): the linear layout Lockhart uses for an Xbox texture desc - PC
// copyable footprints of the PC version of the resource.
LH_EXPORT(lh_LockhartFootprints, "LockhartFootprints")
extern "C" BOOL WINAPI lh_LockhartFootprints(const D3D12_RESOURCE_DESC* xdesc, UINT first, UINT num,
                                             D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts, UINT* rows, UINT64* rowSizes,
                                             UINT64* total) {
    if (!g_pcDevice || !xdesc) return FALSE;
    D3D12_RESOURCE_DESC pc = pc_resource_desc(*xdesc);
    UINT64 t = UINT64_MAX;
    g_pcDevice->GetCopyableFootprints(&pc, first, num, 0, layouts, rows, rowSizes, &t);
    if (total) *total = t;
    return t != UINT64_MAX;
}

// For xg_xs: 64 KB tiling of an Xbox texture desc (XGTextureAddressComputer slot 10, used for
// the game's streamed / sparse textures, game+0x3441f0). Answered by the PC driver for a PC
// reserved resource of the same texture; the output structs are D3D12's own
// (D3D12_PACKED_MIP_INFO, D3D12_TILE_SHAPE, D3D12_SUBRESOURCE_TILING), which match XG's.
// FALSE when PC can't make such a resource (then xg answers "all packed").
LH_EXPORT(lh_LockhartResourceTiling, "LockhartResourceTiling")
extern "C" BOOL WINAPI lh_LockhartResourceTiling(const D3D12_RESOURCE_DESC* xdesc, UINT* tiles, D3D12_PACKED_MIP_INFO* packed,
                                                 D3D12_TILE_SHAPE* shape, UINT* count, UINT first,
                                                 D3D12_SUBRESOURCE_TILING* tilings) {
    if (!g_pcDevice || !xdesc || xdesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return FALSE;
    D3D12_RESOURCE_DESC pc = pc_resource_desc(*xdesc);
    pc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    pc.Alignment = 0;
    pc.Flags = (D3D12_RESOURCE_FLAGS)(pc.Flags & ~D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);
    ID3D12Resource* r = nullptr;
    if (FAILED(g_pcDevice->CreateReservedResource(&pc, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                                  (void**)&r)) || !r) {
        static volatile LONG bad = 0;
        if (InterlockedIncrement(&bad) <= 10)
            lh::log("XG tiling: PC refuses a reserved %llux%u texture (format %d, %u mips, layout 0x%x)", xdesc->Width,
                    xdesc->Height, (int)xdesc->Format, (unsigned)xdesc->MipLevels, (unsigned)xdesc->Layout);
        return FALSE;
    }
    UINT n = count ? *count : 0;
    g_pcDevice->GetResourceTiling(r, tiles, packed, shape, count ? &n : nullptr, first, tilings);
    if (count) *count = n;
    r->Release();
    return TRUE;
}

// For lh_ffx (amd_fidelityfx_loader_xbox): the FSR dispatch's stand-in, recorded on the game's list
// (present_compose.h upscale_record).
LH_EXPORT(lh_LockhartUpscale, "LockhartUpscale")
extern "C" BOOL WINAPI lh_LockhartUpscale(void* gameList, void* color, void* output, UINT renderWidth, UINT renderHeight) {
    return upscale_record(gameList, color, output, renderWidth, renderHeight) ? TRUE : FALSE;
}

// For the crash logger (common/crashlog.h): what Lockhart knows about a game address - a PC
// resource made at it (a window into the game's memory the GPU can write, or a separate copy)
// or a texture for views at it. Locks are only tried: a crash may come while one is held.
LH_EXPORT(lh_LockhartDescribeAddress, "LockhartDescribeAddress")
extern "C" BOOL WINAPI lh_LockhartDescribeAddress(uint64_t at, char* out, UINT n) {
    if (!out || !n) return FALSE;
    out[0] = 0;
    size_t k = 0;
    if (TryAcquireSRWLockShared(&g_gpuLock)) {
        auto it = g_gpuRanges.upper_bound(at);
        if (it != g_gpuRanges.begin()) {
            --it;
            if (at - it->first < it->second.size) {
                const D3D12_RESOURCE_DESC d = it->second.res ? it->second.res->GetDesc() : D3D12_RESOURCE_DESC{};
                k += snprintf(out + k, n - k, "in a PC resource at game 0x%llx (+0x%llx of 0x%llx; dim %d, format %d, flags 0x%x%s); ",
                              (unsigned long long)it->first, (unsigned long long)(at - it->first),
                              (unsigned long long)it->second.size, (int)d.Dimension, (int)d.Format, (unsigned)d.Flags, "");
            }
        }
        ReleaseSRWLockShared(&g_gpuLock);
    } else {
        k += snprintf(out + k, n - k, "(resource table busy); ");
    }
    if (k < n && TryAcquireSRWLockShared(&g_liveLock)) {
        if (g_live) {
            auto it = g_live->upper_bound(at);
            if (it != g_live->begin()) {
                --it;
                if (at < it->second.end)
                    k += snprintf(out + k, n - k, "in a live texture at game 0x%llx..0x%llx; ", (unsigned long long)it->first,
                                  (unsigned long long)it->second.end);
            }
        }
        ReleaseSRWLockShared(&g_liveLock);
    }
    if (!out[0]) snprintf(out, n, "nothing Lockhart made covers it");
    return TRUE;
}
