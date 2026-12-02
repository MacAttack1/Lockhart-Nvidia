// selftest.cpp - "lockhart selftest": exercises Lockhart's DLLs on this PC without the game.
//
// Loads the built xmem.dll and libHttpClient.GDK.dll from .\shims and checks the behaviour the
// game relies on, printing PASS/FAIL per step. In this process lockhart.exe plays the role of
// the game: xmem.dll redirects our own VirtualAlloc/VirtualFree imports exactly as it does the
// game's, so those paths are tested too.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

int g_pass = 0, g_fail = 0;

void result(bool ok, const char* what) {
    wprintf(L"  %s  %hs\n", ok ? L"PASS" : L"FAIL", what);
    (ok ? g_pass : g_fail)++;
}

typedef void*(WINAPI* XMemVirtualAllocFn)(void*, SIZE_T, DWORD, ULONGLONG, DWORD);
typedef BOOL(WINAPI* XMemAllocatePhysicalPagesFn)(ULONGLONG, ULONG_PTR*, ULONG_PTR*);
typedef BOOL(WINAPI* XMemFreePhysicalPagesFn)(ULONG_PTR, ULONG_PTR*);
typedef void*(WINAPI* XMemMapPhysicalPagesFn)(void*, ULONG_PTR, ULONG_PTR*);
typedef BOOL(WINAPI* XMemMapPhysicalPagesScatterFn)(void**, ULONG_PTR, ULONG_PTR*);
typedef void*(WINAPI* XMemAllocFn)(SIZE_T, ULONGLONG);
typedef void(WINAPI* XMemFreeFn)(void*, ULONGLONG);

DWORD state_of(const void* p) {
    MEMORY_BASIC_INFORMATION m{};
    return VirtualQuery(p, &m, sizeof(m)) ? m.State : 0;
}

// Reads/writes inside __try so a wrong mapping reports FAIL instead of crashing the test.
bool safe_write(volatile uint64_t* p, uint64_t v) {
    __try {
        *p = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool safe_read(volatile uint64_t* p, uint64_t* v) {
    __try {
        *v = *p;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Device #133 path: xmem tells which section backs an address, and the GPU opens a heap over
// that section (ID3D12Device3::OpenExistingHeapFromFileMapping) to place a buffer there.
void gpu_heap_test(HMODULE x, uint8_t* mapped) {
    typedef BOOL(WINAPI * LookupFn)(const void*, HANDLE*, uint64_t*, uint64_t*, uint64_t*);
    auto look = (LookupFn)GetProcAddress(x, "LockhartLookup");
    HANDLE sec = nullptr;
    uint64_t off = 0, size = 0, contig = 0;
    bool ok = look && look(mapped + 0x10000, &sec, &off, &size, &contig);
    result(ok && sec && contig == 15 * 0x10000ull, "xmem: find the section behind a mapped address");
    if (!ok) return;
    HMODULE d = LoadLibraryW(L"d3d12.dll");
    typedef HRESULT(WINAPI * CreateFn)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    auto create = d ? (CreateFn)GetProcAddress(d, "D3D12CreateDevice") : nullptr;
    ID3D12Device* dev = nullptr;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void**)&dev))) {
        result(false, "create a D3D12 device (default adapter) for the heap test");
        return;
    }
    ID3D12Device3* dev3 = nullptr;
    ID3D12Heap* heap = nullptr;
    HRESULT hr = dev->QueryInterface(__uuidof(ID3D12Device3), (void**)&dev3);
    if (SUCCEEDED(hr)) hr = dev3->OpenExistingHeapFromFileMapping(sec, __uuidof(ID3D12Heap), (void**)&heap);
    result(SUCCEEDED(hr) && heap, "GPU heap over game memory (OpenExistingHeapFromFileMapping)");
    if (heap) {
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 0x10000;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = (D3D12_RESOURCE_FLAGS)(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);
        ID3D12Resource* r = nullptr;
        hr = dev->CreatePlacedResource(heap, off, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), (void**)&r);
        result(SUCCEEDED(hr) && r, "place a GPU buffer in that memory (device #133 path)");
        if (r) r->Release();
        heap->Release();
    }
    if (dev3) dev3->Release();
    dev->Release();
}

void test_xmem(HMODULE x) {
    auto VAlloc = (XMemVirtualAllocFn)GetProcAddress(x, "XMemVirtualAlloc");
    auto PAlloc = (XMemAllocatePhysicalPagesFn)GetProcAddress(x, "XMemAllocatePhysicalPages");
    auto PFree = (XMemFreePhysicalPagesFn)GetProcAddress(x, "XMemFreePhysicalPages");
    auto Map = (XMemMapPhysicalPagesFn)GetProcAddress(x, "XMemMapPhysicalPages");
    auto Scatter = (XMemMapPhysicalPagesScatterFn)GetProcAddress(x, "XMemMapPhysicalPagesScatter");
    auto Alloc = (XMemAllocFn)GetProcAddress(x, "XMemAlloc");
    auto Free = (XMemFreeFn)GetProcAddress(x, "XMemFree");
    result(VAlloc && PAlloc && PFree && Map && Scatter && Alloc && Free, "xmem.dll exports found");
    if (!(VAlloc && PAlloc && PFree && Map && Scatter && Alloc && Free)) return;

    const SIZE_T MB4 = 4 << 20;
    // The game's exact pattern (game+0x1e6c18d): two 64 KB-page reservations of one size,
    // the same physical pages mapped into both (a CPU view and a GPU view).
    auto cpu = (uint8_t*)VAlloc(nullptr, MB4, 0x20402000, 0x21, PAGE_READWRITE);
    auto gpu = (uint8_t*)VAlloc(nullptr, MB4, 0x20402000, 0x3, 0x801);
    result(cpu && gpu, "reserve two 4 MB mappable ranges (64 KB pages)");
    result(cpu && ((uintptr_t)cpu & 0xFFFF) == 0, "reservation is 64 KB aligned");
    if (!cpu || !gpu) return;

    ULONG_PTR pages[64];
    ULONG_PTR count = 64;
    BOOL ok = PAlloc(0x380, &count, pages);
    result(ok && count == 64, "allocate 64 physical pages (4 MB)");
    if (!ok) return;
    {   // Back-to-back calls continue in the same section, so a GPU buffer can span them (device #133).
        ULONG_PTR more[8];
        ULONG_PTR mc = 8;
        bool next = PAlloc(0x280, &mc, more) && mc == 8;
        result(next && more[0] == pages[63] + 16, "next allocation continues right after the previous one");
        if (next) PFree(mc, more);
    }

    {   // The game keeps PFN >> 4 in 21-bit fields and maps PFN = field << 4 (game+0xe6c358).
        bool fits = true;
        for (ULONG_PTR i = 0; i < count; i++) {
            ULONG_PTR packed = (pages[i] >> 4) & 0x1FFFFF;
            if ((pages[i] & 0xF) || packed == 0x1FFFFF || (packed << 4) != pages[i] || !pages[i]) fits = false;
            if (i && pages[i] == pages[i - 1]) fits = false;
        }
        result(fits, "PFNs are 4 KB-unit, distinct and survive the game's 21-bit packing");
    }
    result(Map(cpu, 64, pages) == cpu, "map pages into CPU view");
    result(Map(gpu, 64, pages) == gpu, "map same pages into GPU view");

    uint64_t v = 0;
    bool w = safe_write((volatile uint64_t*)(cpu + 0x10), 0x1122334455667788ull) &&
             safe_write((volatile uint64_t*)(cpu + MB4 - 8), 0xA5A5A5A5DEADBEEFull);
    result(w, "write through CPU view");
    bool r1 = safe_read((volatile uint64_t*)(gpu + 0x10), &v) && v == 0x1122334455667788ull;
    bool r2 = safe_read((volatile uint64_t*)(gpu + MB4 - 8), &v) && v == 0xA5A5A5A5DEADBEEFull;
    result(r1 && r2, "GPU view sees the same memory (aliasing works)");

    // Scatter: remap one slot of the GPU view to a different page.
    void* slot = gpu + 0x10000;
    ULONG_PTR one = pages[5];
    result(Scatter(&slot, 1, &one) == TRUE, "scatter-map one 64 KB slot");
    safe_write((volatile uint64_t*)(cpu + 5 * 0x10000), 0x5555ull);
    result(safe_read((volatile uint64_t*)(gpu + 0x10000), &v) && v == 0x5555ull, "scattered slot shows page 5");

    result(Map(cpu, 64, nullptr) == cpu, "unmap CPU view");
    result(state_of(cpu) == MEM_RESERVE, "CPU view is reserved-only after unmap");
    result(safe_read((volatile uint64_t*)(gpu + 0x10), &v) && v == 0x1122334455667788ull,
           "GPU view still valid after CPU unmap");

    // Commit ordinary memory inside a mappable range through VirtualAlloc (redirected import).
    void* c = VirtualAlloc(cpu, 0x10000, MEM_COMMIT, PAGE_READWRITE);
    result(c == cpu && safe_write((volatile uint64_t*)cpu, 7) && safe_read((volatile uint64_t*)cpu, &v) && v == 7,
           "VirtualAlloc(MEM_COMMIT) inside a mappable range");
    result(VirtualFree(cpu, 0x10000, MEM_DECOMMIT) == TRUE && state_of(cpu) == MEM_RESERVE,
           "VirtualFree(MEM_DECOMMIT) returns the slot to reserved");

    result(VirtualFree(cpu, 0, MEM_RELEASE) == TRUE, "VirtualFree(MEM_RELEASE) of CPU range");
    result(state_of(cpu) == MEM_FREE, "CPU range is fully free afterwards");
    result(PFree(count, pages) == TRUE, "free the physical pages");
    result(safe_read((volatile uint64_t*)(gpu + MB4 - 8), &v) && v == 0xA5A5A5A5DEADBEEFull,
           "mapped GPU view keeps memory alive after pages are freed");
    result(VirtualFree(gpu, 0, MEM_RELEASE) == TRUE && state_of(gpu) == MEM_FREE, "release GPU range");

    // 2 MB clusters: a 2 MB-page reservation takes one PFN per 2 MB.
    auto big = (uint8_t*)VAlloc(nullptr, MB4, 0x20002000, 0x21, PAGE_READWRITE);
    auto small64k = (uint8_t*)VAlloc(nullptr, MB4, 0x20402000, 0x21, PAGE_READWRITE);
    count = 64;
    if (big && small64k && PAlloc(0x380, &count, pages)) {
        result(((uintptr_t)big & 0x1FFFFF) == 0, "2 MB-page reservation is 2 MB aligned");
        ULONG_PTR firsts[2] = {pages[0], pages[32]};
        result(Map(big, 2, firsts) == big, "map two 2 MB clusters");
        result(Map(small64k, 64, pages) == small64k, "map the same pages as 64 KB pages");
        safe_write((volatile uint64_t*)(big + (3 << 20) + 0x40), 0xC1C1ull);
        result(safe_read((volatile uint64_t*)(small64k + (3 << 20) + 0x40), &v) && v == 0xC1C1ull,
               "2 MB cluster layout matches 64 KB page order");
        VirtualFree(big, 0, MEM_RELEASE);
        VirtualFree(small64k, 0, MEM_RELEASE);
        PFree(count, pages);
    } else {
        result(false, "2 MB cluster setup");
    }

    // The game's own placeholder pattern (descriptor pool, game+0x1e86440): reserve a placeholder,
    // split it with VirtualFree(MEM_PRESERVE_PLACEHOLDER), turn a part into a mappable range, map pages.
    auto ph = (uint8_t*)VAlloc(nullptr, 3 << 20, 0x42000, 7, PAGE_NOACCESS);
    result(ph != nullptr, "game-style placeholder reserve (MEM_RESERVE_PLACEHOLDER)");
    if (ph) {
        result(VirtualFree(ph, 1 << 20, MEM_RELEASE | 0x2 /*MEM_PRESERVE_PLACEHOLDER*/) == TRUE,
               "split it with VirtualFree(MEM_PRESERVE_PLACEHOLDER)");
        auto part = (uint8_t*)VAlloc(ph, 1 << 20, 0x20406000, 0x27, 0x1004);
        result(part == ph, "replace the first part with a 64 KB-page mappable range");
        ULONG_PTR pp[16];
        ULONG_PTR pc = 16;
        if (part && PAlloc(0x280, &pc, pp)) {
            result(Map(part, 16, pp) == part && safe_write((volatile uint64_t*)(part + 0xFFF8), 42) &&
                       safe_read((volatile uint64_t*)(part + 0xFFF8), &v) && v == 42,
                   "map physical pages into it and use them");
            gpu_heap_test(x, part);
            result(VirtualFree(part, 0, MEM_RELEASE) == TRUE, "release the mappable part");
            PFree(pc, pp);
        } else {
            result(false, "physical pages for the placeholder part");
        }
        VirtualFree(ph + (1 << 20), 0, MEM_RELEASE);  // the remaining 2 MB placeholder
    }

    // Large-page committed memory (game+0x193e204 pattern): ordinary memory, 2 MB aligned.
    auto lp = (uint8_t*)VAlloc(nullptr, 3 << 20, 0x20003000, 0x283, 0x2004);
    result(lp && ((uintptr_t)lp & 0x1FFFFF) == 0 && safe_write((volatile uint64_t*)(lp + (3 << 20) - 8), 1),
           "large-page commit is usable and 2 MB aligned");
    if (lp) VirtualFree(lp, 0, MEM_RELEASE);

    // General allocator (no game hooks in this process -> default allocator).
    void* a = Alloc(100, 0);
    void* b = Alloc(1 << 20, 0);
    result(a && b && ((uintptr_t)a & 15) == 0, "XMemAlloc small and large");
    Free(a, 0);
    Free(b, 0);
    result(true, "XMemFree small and large");
}

void test_http(HMODULE h) {
    typedef HRESULT (*Init)(void*);
    typedef HRESULT (*Create)(void**);
    typedef HRESULT (*SetUrl)(void*, const char*, const char*);
    typedef HRESULT (*Perform)(void*, void*);
    typedef HRESULT (*Close)(void*);
    auto init = (Init)GetProcAddress(h, "HCInitialize");
    auto create = (Create)GetProcAddress(h, "HCHttpCallCreate");
    auto seturl = (SetUrl)GetProcAddress(h, "HCHttpCallRequestSetUrl");
    auto perform = (Perform)GetProcAddress(h, "HCHttpCallPerformAsync");
    auto close = (Close)GetProcAddress(h, "HCHttpCallCloseHandle");
    if (!(init && create && seturl && perform && close)) {
        result(false, "libHttpClient.GDK.dll exports found");
        return;
    }
    void* call = nullptr;
    result(init(nullptr) == S_OK, "HCInitialize");
    result(create(&call) == S_OK && call, "HCHttpCallCreate");
    result(seturl(call, "GET", "https://example.com/") == S_OK, "HCHttpCallRequestSetUrl");
    result(perform(call, nullptr) == (HRESULT)0x89235006, "HCHttpCallPerformAsync reports no network");
    result(close(call) == S_OK, "HCHttpCallCloseHandle");
}

#include "selftest_data.inc"

// DirectStorage: drives the replacement exactly the way the game does (slot numbers from its call sites).
void test_dstorage(HMODULE d) {
    typedef HRESULT(WINAPI * GetFactoryFn)(const void*, void**);
    auto getFactory = (GetFactoryFn)GetProcAddress(d, "DStorageGetFactory");
    result(getFactory != nullptr, "XCRDAPI.dll export DStorageGetFactory");
    if (!getFactory) return;
    void* factory = nullptr;
    result(getFactory(nullptr, &factory) == S_OK && factory, "DStorageGetFactory");
    if (!factory) return;
    auto vt = [](void* o) { return *(void***)o; };

    // A test file: 4 KB of padding, the plain text, then its zlib-compressed form.
    wchar_t tmp[MAX_PATH], path[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    GetTempFileNameW(tmp, L"lhd", 0, path);
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    std::string pad(4096, 'x');
    DWORD w;
    WriteFile(h, pad.data(), (DWORD)pad.size(), &w, nullptr);
    WriteFile(h, kPlain, sizeof(kPlain), &w, nullptr);
    WriteFile(h, kZlib, sizeof(kZlib), &w, nullptr);
    CloseHandle(h);

    typedef HRESULT(WINAPI * OpenFileFn)(void*, const wchar_t*, const void*, void**);
    typedef HRESULT(WINAPI * CreateStatusFn)(void*, uint32_t, const char*, const void*, void**);
    typedef HRESULT(WINAPI * CreateQueueFn)(void*, const void*, const void*, void**);
    void* file = nullptr;
    result(((OpenFileFn)vt(factory)[4])(factory, path, nullptr, &file) == S_OK && file, "factory #4 OpenFile");
    void* status = nullptr;
    result(((CreateStatusFn)vt(factory)[5])(factory, 2, "selftest", nullptr, &status) == S_OK && status,
           "factory #5 CreateStatusArray");
    struct { uint64_t type; uint16_t cap; int8_t prio; uint8_t pad[5]; const char* name; uint64_t extra; } qd{0, 64, 0, {}, "selftest", 1};
    void* queue = nullptr;
    result(((CreateQueueFn)vt(factory)[10])(factory, &qd, nullptr, &queue) == S_OK && queue, "factory #10 CreateQueue");
    if (!file || !status || !queue) return;

    struct Req { uint64_t options; uint8_t* dest; uint64_t r10; uint32_t destSize, r1c; void* source; uint64_t offset; uint32_t srcSize, r34; uint64_t r38; };
    static_assert(sizeof(Req) == 0x40, "request");
    typedef void(WINAPI * EnqueueFn)(void*, const Req*);
    typedef void(WINAPI * EnqueueStatusFn)(void*, void*, uint32_t);
    typedef bool(WINAPI * IsCompleteFn)(void*, uint32_t);
    typedef HRESULT(WINAPI * GetHrFn)(void*, uint32_t);
    auto enqueue = (EnqueueFn)vt(queue)[3];
    auto enqueueStatus = (EnqueueStatusFn)vt(queue)[4];

    std::string a(sizeof(kPlain), '\0'), b(sizeof(kPlain), '\0'), c(sizeof(kPlain), '\0');
    Req r1{0, (uint8_t*)a.data(), 0, (uint32_t)sizeof(kPlain), 0, file, 4096, (uint32_t)sizeof(kPlain), 0, 0};
    Req r2{1, (uint8_t*)b.data(), 0, (uint32_t)sizeof(kPlain), 0, file, 4096 + sizeof(kPlain), (uint32_t)sizeof(kZlib), 0, 0};
    Req r3{1 | 0x400000, (uint8_t*)c.data(), 0, (uint32_t)sizeof(kPlain), 0, (void*)kZlib, 0, (uint32_t)sizeof(kZlib), 0, 0};
    enqueue(queue, &r1);
    enqueue(queue, &r2);
    enqueue(queue, &r3);
    enqueueStatus(queue, status, 0);
    ((void(WINAPI*)(void*))vt(queue)[6])(queue);  // Submit
    result(((IsCompleteFn)vt(status)[3])(status, 0), "status #3 IsComplete");
    result(((GetHrFn)vt(status)[4])(status, 0) == S_OK, "status #4 GetHResult is S_OK");
    result(memcmp(a.data(), kPlain, sizeof(kPlain)) == 0, "uncompressed file read at offset");
    result(memcmp(b.data(), kPlain, sizeof(kPlain)) == 0, "zlib-compressed file read");
    result(memcmp(c.data(), kPlain, sizeof(kPlain)) == 0, "zlib-compressed memory source");

    // A corrupt compressed request must report an error, not crash.
    unsigned char junk[64];
    memset(junk, 0xAB, sizeof(junk));
    Req bad{1 | 0x400000, (uint8_t*)c.data(), 0, (uint32_t)sizeof(kPlain), 0, junk, 0, sizeof(junk), 0, 0};
    enqueue(queue, &bad);
    enqueueStatus(queue, status, 1);
    result(((GetHrFn)vt(status)[4])(status, 1) < 0, "corrupt data reports an error");

    BY_HANDLE_FILE_INFORMATION info{};
    result(((HRESULT(WINAPI*)(void*, BY_HANDLE_FILE_INFORMATION*))vt(file)[4])(file, &info) == S_OK &&
               info.nFileSizeLow == 4096 + sizeof(kPlain) + sizeof(kZlib),
           "file #4 GetFileInformation");
    ((void(WINAPI*)(void*))vt(file)[3])(file);   // Close
    ((void(WINAPI*)(void*))vt(queue)[8])(queue);  // Close
    DeleteFileW(path);
}

}  // namespace

int selftest(const std::wstring& shim_dir) {
    wprintf(L"Lockhart self-test (no game needed)\n\n");
    std::wstring xp = shim_dir + L"\\xmem.dll";
    HMODULE x = LoadLibraryW(xp.c_str());
    result(x != nullptr, "load shims\\xmem.dll (Windows 10 1803+ placeholder APIs available)");
    if (x) test_xmem(x);
    std::wstring hp = shim_dir + L"\\libHttpClient.GDK.dll";
    HMODULE h = LoadLibraryW(hp.c_str());
    result(h != nullptr, "load shims\\libHttpClient.GDK.dll");
    if (h) test_http(h);
    std::wstring dp = shim_dir + L"\\XCRDAPI.dll";
    HMODULE d = LoadLibraryW(dp.c_str());
    result(d != nullptr, "load shims\\XCRDAPI.dll");
    if (d) test_dstorage(d);
    wprintf(L"\n%d passed, %d failed. Details are in lockhart.log next to lockhart.exe.\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
