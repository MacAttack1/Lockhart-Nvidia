// lh_xmem - PC replacement for the Xbox GameOS memory API (xmem.dll).
//
// How the game uses it (from its call sites in game_scarlett_master.exe 1.0.2.1):
//   * XMemVirtualAlloc(addr, size, type, xmemFlags, protect) - same order as VirtualAlloc
//     with a 64-bit XMem flags argument in 4th place. Observed types:
//       0x20003000  large pages, reserve+commit       -> plain committed memory, 2 MB aligned
//       0x20403000  64K pages,  reserve+commit       -> plain committed memory
//       0x20402000  64K pages,  reserve only         -> "mappable" range for physical pages
//     The game computes page counts as size >> 16, so physical pages are 64 KB.
//   * XMemAllocatePhysicalPages + XMemMapPhysicalPages map the SAME physical pages into two
//     reservations (a CPU view and a GPU view), so physical pages must be shareable memory.
//   * The game exports __XMemAllocationHooks__ {alloc, free}; XMemAlloc/XMemFree go through
//     them, and the game's hooks fall back to XMemAllocDefault/XMemFreeDefault.
//
// PC emulation:
//   * Physical pages live in pagefile-backed sections. Each section owns a range of a global
//     64 KB page-number space; a PFN is that page number << 4, i.e. counted in 4 KB units like
//     the console's (a 64 KB page's PFN is a multiple of 16). The game relies on this: it packs
//     PFN >> 4 into 21-bit fields (all ones = empty) and rebuilds the PFN with << 4 when it maps
//     pages (game+0xe6c358 / game+0xf2cbc1), so page numbers must stay below 0x1FFFFF.
//     Consecutive pages = contiguous memory, so 2 MB clusters (32 pages) work naturally.
//   * Mappable reservations are Windows placeholders (VirtualAlloc2 + MEM_RESERVE_PLACEHOLDER)
//     split into 64 KB slots; mapping a page = MapViewOfFile3 into a slot. This is exactly how
//     Windows lets one piece of memory appear at several addresses.
//   * The game's own VirtualAlloc/VirtualFree imports are redirected here so that freeing or
//     committing inside a placeholder reservation is handled correctly.
#include "stub_runtime.h"
#include "../../common/crashlog.h"
#include "../../common/cpucompat.h"
#include "../../common/gameprobe.h"
#include "../../common/fieldwatch.h"
#include "../../common/xboxpaths.h"
#include "../../common/console.h"
#pragma comment(lib, "advapi32.lib")  // the ConsoleMode registry hooks pass other keys on
#include <intrin.h>
#include <tlhelp32.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <algorithm>
#include <map>
#include <unordered_set>
#include <vector>

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif

namespace {

constexpr uint64_t kPage = 64 * 1024;          // physical page / mapping slot size
constexpr uint64_t k2MB = 2 * 1024 * 1024;
constexpr DWORD kXboxLarge = 0x20000000;       // MEM_LARGE_PAGES  (Xbox: 2 MB pages)
constexpr DWORD kXboxPhysical = 0x00400000;    // MEM_PHYSICAL     (with LARGE: 64 KB pages)
constexpr DWORD kStdTypeMask = MEM_COMMIT | MEM_RESERVE | MEM_RESET | MEM_RESET_UNDO | MEM_TOP_DOWN;

// ---- dynamically resolved Windows 10 placeholder APIs (kernelbase.dll)
typedef PVOID(WINAPI* VirtualAlloc2Fn)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
typedef PVOID(WINAPI* MapViewOfFile3Fn)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
typedef BOOL(WINAPI* UnmapViewOfFile2Fn)(HANDLE, PVOID, ULONG);
VirtualAlloc2Fn pVirtualAlloc2;
MapViewOfFile3Fn pMapViewOfFile3;
UnmapViewOfFile2Fn pUnmapViewOfFile2;

// ---- the real Windows functions (the game's IAT is redirected to our hooks)
typedef LPVOID(WINAPI* VirtualAllocFn)(LPVOID, SIZE_T, DWORD, DWORD);
typedef BOOL(WINAPI* VirtualFreeFn)(LPVOID, SIZE_T, DWORD);
VirtualAllocFn realVirtualAlloc = VirtualAlloc;
VirtualFreeFn realVirtualFree = VirtualFree;

bool trace() {
    static int v = -1;
    if (v < 0) {
        char b[4] = {};
        v = GetEnvironmentVariableA("LH_XMEM_TRACE", b, sizeof(b)) && b[0] == '1';
    }
    return v == 1;
}
#define TRACE(...) do { if (trace()) lh::log(__VA_ARGS__); } while (0)

SRWLOCK g_lock = SRWLOCK_INIT;
struct Lock {
    Lock() { AcquireSRWLockExclusive(&g_lock); }
    ~Lock() { ReleaseSRWLockExclusive(&g_lock); }
};

// ---- physical memory
struct Section {
    HANDLE handle;
    uint64_t pages;
    uint64_t live;               // pages handed out and not yet freed
    std::vector<uint8_t> used;   // per page: 0 never used, 1 handed out, 2 freed (holds old data)
    std::vector<uint16_t> maps;  // per page: how many 64 KB slots show it now (diagnostic, see page_mapped)
    uint64_t next = 0;           // where the next allocation starts looking (keeps calls back to back)
};
// Physical pages come out of big shared "chunk" sections, carved front to back. The game often
// builds one GPU buffer from several XMemAllocatePhysicalPages calls mapped side by side (seen: a
// 174 MB pool made of ~27 MB calls); carving consecutive calls from one chunk keeps those pages
// consecutive in one section, which is what lets the GPU place the whole buffer over them
// (d3d12 device #133 opens a GPU heap per section). Requests bigger than a chunk get their own.
constexpr uint64_t kChunkPages = 8192;  // 512 MB
std::map<uint64_t, Section> g_sections;
uint64_t g_nextSection = 1;  // next free 64 KB page number (0 stays unused: PFN 0 means "unmap")
uint64_t g_physBytes = 0, g_physPeak = 0;

// g_sections is keyed by the section's first 64 KB page number.
constexpr uint64_t kPfnStep = kPage / 4096;  // PFN units per 64 KB page (16)
constexpr uint64_t kPageNumberLimit = 0x1FFFFF;  // the game's 21-bit field; all ones = empty
inline uint64_t pfn_make(uint64_t base, uint64_t idx) { return (base + idx) * kPfnStep; }
inline uint64_t pfn_section(uint64_t pfn) {  // key of the section holding this PFN, or UINT64_MAX
    const uint64_t g = pfn / kPfnStep;
    auto it = g_sections.upper_bound(g);
    if (it == g_sections.begin()) return UINT64_MAX;
    --it;
    return g < it->first + it->second.pages ? it->first : UINT64_MAX;
}
inline uint64_t pfn_index(uint64_t pfn) {
    const uint64_t s = pfn_section(pfn);
    return s == UINT64_MAX ? UINT64_MAX : pfn / kPfnStep - s;
}

// ---- mappable reservations
enum Slot : uint8_t { Placeholder, View, Private };
struct Reservation {
    uint8_t* base;
    uint64_t size;
    uint64_t pageSize;  // 64 KB or 2 MB: how many bytes one PFN in a map call covers
    DWORD protect;
    std::vector<uint8_t> slots;  // one per 64 KB
    std::vector<uint64_t> pfns;  // PFN mapped into each View slot (for LockhartLookup)
};
std::map<uint8_t*, Reservation> g_res;  // keyed by base

Reservation* find_res(const void* p) {
    auto u = (uint8_t*)p;
    auto it = g_res.upper_bound(u);
    if (it == g_res.begin()) return nullptr;
    --it;
    Reservation& r = it->second;
    return (u >= r.base && u < r.base + r.size) ? &r : nullptr;
}

// Xbox protection values carry extra bits (seen: 0x2004, 0x22004, 0x801). On PC we keep only the
// basic access level: NOCACHE / WRITECOMBINE would make CPU access very slow, and the GPU gets
// its data through D3D12 anyway. GPU-only memory arrives as no-access for the CPU; our graphics
// layer must read it, so it becomes read/write.
DWORD clean_protect(DWORD p) {
    p &= 0xFF;
    return (p == 0 || p == PAGE_NOACCESS) ? PAGE_READWRITE : p;
}
DWORD view_protect(DWORD p) { return clean_protect(p); }

// ---- diagnostic: physical pages whose virtual mapping changes under the GPU ------------------
// d3d12_xs gives the GPU windows over the game's memory by physical page (section + offset, fixed
// when the window is made). The console's GPU follows virtual addresses. So if the game maps other
// pages at an address a window covers, or frees pages still mapped and gets them back for
// something else, GPU writes through the window land on pages that now hold other data. On the
// 18:14 run a game list node inside the 174 MB window at 0x25280000 was found overwritten. These
// counts say whether any of that happens. (One page shown at two addresses on purpose -
// CopyPageMappingsBatchX aliases - is normal and not counted.)
volatile LONG64 g_remaps = 0, g_freedMapped = 0, g_reusedMapped = 0;
thread_local bool t_aliasing = false;  // inside LockhartMapAlias: the GPU's tiled mappings, remapped on purpose
void page_ref(uint64_t pfn, int delta) {
    auto s = g_sections.find(pfn_section(pfn));
    if (s == g_sections.end() || s->second.maps.empty()) return;
    const uint64_t i = pfn_index(pfn);
    if (i >= s->second.maps.size()) return;
    uint16_t& m = s->second.maps[i];
    if (delta > 0) { if (m < 0xFFFF) m++; }
    else if (m) m--;
}
uint16_t page_mapped(uint64_t sectionKey, uint64_t idx) {
    auto s = g_sections.find(sectionKey);
    return s == g_sections.end() || idx >= s->second.maps.size() ? 0 : s->second.maps[idx];
}
// What d3d12_xs made over an address (its LockhartDescribeAddress), when it is loaded.
void gpu_owner(uint64_t at, char* out, UINT n) {
    typedef BOOL(WINAPI * DescribeFn)(uint64_t, char*, UINT);
    static DescribeFn f = nullptr;
    if (!f) f = (DescribeFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "LockhartDescribeAddress");
    snprintf(out, n, "-");
    if (f) f(at, out, n);
}
bool milestone(LONG64 k) { return k <= 20 || (k & (k - 1)) == 0; }

// Return one slot to placeholder state.
bool slot_to_placeholder(Reservation& r, size_t i) {
    uint8_t* a = r.base + i * kPage;
    bool ok = true;
    if (r.slots[i] == View && r.pfns.size() == r.slots.size()) page_ref(r.pfns[i], -1);
    if (r.slots[i] == View) ok = pUnmapViewOfFile2(GetCurrentProcess(), a, MEM_PRESERVE_PLACEHOLDER);
    else if (r.slots[i] == Private) ok = realVirtualFree(a, kPage, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    if (ok) r.slots[i] = Placeholder;
    else lh::log("xmem: could not reset slot %p (error %lu)", a, GetLastError());
    return ok;
}

bool slot_map(Reservation& r, size_t i, uint64_t pfn) {
    auto s = g_sections.find(pfn_section(pfn));
    if (s == g_sections.end() || pfn_index(pfn) >= s->second.pages) {
        lh::log("xmem: map of unknown PFN 0x%llx", (unsigned long long)pfn);
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    uint8_t* a = r.base + i * kPage;
    if (!t_aliasing && r.slots[i] == View && r.pfns.size() == r.slots.size() && r.pfns[i] != pfn) {
        const LONG64 k = InterlockedIncrement64(&g_remaps);
        if (milestone(k)) {
            char d[300];
            gpu_owner((uint64_t)a, d, sizeof(d));
            lh::log("xmem: remap #%lld: %p showed PFN 0x%llx, now 0x%llx | GPU: %s", (long long)k, a,
                    (unsigned long long)r.pfns[i], (unsigned long long)pfn, d);
        }
    }
    if (r.slots[i] != Placeholder && !slot_to_placeholder(r, i)) return false;
    void* v = pMapViewOfFile3(s->second.handle, GetCurrentProcess(), a, pfn_index(pfn) * kPage, kPage,
                              MEM_REPLACE_PLACEHOLDER, view_protect(r.protect), nullptr, 0);
    if (v != a) {
        lh::log("xmem: MapViewOfFile3 failed at %p (error %lu)", a, GetLastError());
        return false;
    }
    r.slots[i] = View;
    if (r.pfns.size() != r.slots.size()) r.pfns.assign(r.slots.size(), 0);
    r.pfns[i] = pfn;
    page_ref(pfn, +1);
    return true;
}

bool slot_commit(Reservation& r, size_t i, DWORD protect) {
    if (r.slots[i] == Private) return true;
    if (r.slots[i] == View && !slot_to_placeholder(r, i)) return false;
    uint8_t* a = r.base + i * kPage;
    // Documented two-step pattern: replace the placeholder with a private reservation, then commit.
    void* v = pVirtualAlloc2(GetCurrentProcess(), a, kPage, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS,
                             nullptr, 0);
    if (v != a) {
        lh::log("xmem: replacing placeholder failed at %p (error %lu)", a, GetLastError());
        return false;
    }
    r.slots[i] = Private;
    if (!realVirtualAlloc(a, kPage, MEM_COMMIT, view_protect(protect))) {
        lh::log("xmem: commit failed at %p (error %lu)", a, GetLastError());
        return false;
    }
    return true;
}

void release_reservation(Reservation& r) {
    for (size_t i = 0; i < r.slots.size(); i++) {
        uint8_t* a = r.base + i * kPage;
        if (r.slots[i] == View) {
            if (r.pfns.size() == r.slots.size()) page_ref(r.pfns[i], -1);
            pUnmapViewOfFile2(GetCurrentProcess(), a, 0);
        } else {
            realVirtualFree(a, 0, MEM_RELEASE);  // placeholder or private slot
        }
    }
    uint8_t* key = r.base;  // copy: r lives inside the map node being erased
    TRACE("xmem: released reservation %p (%llu MB)", key, (unsigned long long)(r.size >> 20));
    g_res.erase(key);
}

// ---- where the game's memory goes in the address space ---------------------------------------
// The console keeps title memory below 2^40, and the game relies on it: the first run past the
// start-up screens stopped on the game's own assert (game+0x4ffd879) in a range table whose
// entries hold 4 KB page numbers in 22-bit fields, given memory at 0x240d39d0000 (Windows' default
// placement, above 2 TB). VIctory places title memory (decision 0001, xmem.rs address_range): the
// low 4 GB for 32-bit requests; else from 4 GB up to 2^(47 - field) for the address field at bit 12
// of the XMem flags, 2^40 without one - and never above 2^37, the reach of the translated shaders'
// by-address memory directory. Lockhart does the same for every new reservation it makes for the
// game (XMemVirtualAlloc, its placeholders and mappable ranges, XMemAllocDefault's large blocks).
constexpr ULONGLONG kXmem32Bit = 4;
constexpr unsigned kTitleTopBits = 37;
void title_range(ULONGLONG xflags, ULONG_PTR* lo, ULONG_PTR* hi) {
    if (xflags & kXmem32Bit) {
        *lo = 0;
        *hi = 0xFFFFFFFFull;
        return;
    }
    const unsigned field = (unsigned)((xflags >> 12) & 7);
    unsigned bits = field ? 47 - field : 40;
    if (bits > kTitleTopBits) bits = kTitleTopBits;
    *lo = 1ull << 32;
    *hi = (1ull << bits) - 1;
}
// VirtualAlloc2 with no address given, inside the title's range (and aligned, if asked). Falls back
// to anywhere (logged) when the range has no room.
void* alloc_in_title_range(SIZE_T size, DWORD type, DWORD protect, uint64_t align, ULONGLONG xflags, MEM_EXTENDED_PARAMETER* more = nullptr) {
    MEM_ADDRESS_REQUIREMENTS req{};
    ULONG_PTR lo, hi;
    title_range(xflags, &lo, &hi);
    req.LowestStartingAddress = (void*)lo;
    req.HighestEndingAddress = (void*)hi;
    req.Alignment = align > kPage ? align : 0;
    MEM_EXTENDED_PARAMETER p[2]{};
    p[0].Type = MemExtendedParameterAddressRequirements;
    p[0].Pointer = &req;
    ULONG n = 1;
    if (more) p[n++] = *more;
    // As low as possible: Windows places a request anywhere in the range (seen: 45 and 53 GB), but
    // the game packs 4 KB page numbers into 22-bit fields (game+0x4ffd5b4: (address >> 12) &
    // 0x3fffff), which only hold addresses below 16 GB - the second run asserted there again with
    // memory at 0xb5d810000. VIctory gets low addresses by searching first-fit from 4 GB. Here the
    // ceiling is raised step by step: 16 GB, 32 GB, 64 GB, then the range's top.
    void* v = nullptr;
    if (lo) {
        for (unsigned bits = 34; !v && bits < 64; bits++) {
            const ULONG_PTR top = (1ull << bits) - 1;
            req.HighestEndingAddress = (void*)(top < hi ? top : hi);
            v = pVirtualAlloc2(GetCurrentProcess(), nullptr, size, type, protect, p, n);
            if (top >= hi) break;
        }
    } else {
        v = pVirtualAlloc2(GetCurrentProcess(), nullptr, size, type, protect, p, n);
    }
    if (v && (uint64_t)v + size > (1ull << 34) && lo) {
        static volatile LONG high = 0;
        if (InterlockedIncrement(&high) <= 8)
            lh::log("xmem: 0x%zx bytes placed at %p, above 16 GB (no room lower) - the game's 22-bit page tables cannot hold it", size, v);
    }
    if (!v) {
        static volatile LONG logs = 0;
        if (InterlockedIncrement(&logs) <= 8)
            lh::log("xmem: no room for 0x%zx bytes in [0x%llx, 0x%llx] (error %lu) - placed anywhere", size, (unsigned long long)lo,
                    (unsigned long long)hi, GetLastError());
        if (req.Alignment) {
            p[0].Pointer = &req;
            req.LowestStartingAddress = nullptr;
            req.HighestEndingAddress = nullptr;
            v = pVirtualAlloc2(GetCurrentProcess(), nullptr, size, type, protect, p, n);
        } else {
            v = pVirtualAlloc2(GetCurrentProcess(), nullptr, size, type, protect, more ? more : nullptr, more ? 1 : 0);
        }
    }
    return v;
}

void* alloc_aligned(void* addr, SIZE_T size, DWORD type, DWORD protect, uint64_t align, ULONGLONG xflags) {
    if (!addr && pVirtualAlloc2) {
        if (align > kPage) size = (size + align - 1) & ~(align - 1);
        return alloc_in_title_range(size, type, protect, align, xflags);
    }
    return realVirtualAlloc(addr, size, type, protect);
}

// ---- small-allocation tracking for XMemAllocDefault
std::unordered_set<void*> g_bigAllocs;

}  // namespace

// =====================================================================================
// Allocator: the game's hooks, with our default as fallback
// =====================================================================================
struct XMemHooks {  // XMEM_ALLOCATION_HOOKS: { AllocRoutine, FreeRoutine }
    void*(WINAPI* alloc_routine)(SIZE_T, ULONGLONG);
    void(WINAPI* free_routine)(void*, ULONGLONG);
};
static XMemHooks* game_hooks() {
    static XMemHooks* h = (XMemHooks*)GetProcAddress(GetModuleHandleW(nullptr), "__XMemAllocationHooks__");
    return h;
}

LH_EXPORT(lh_XMemAllocDefault, "XMemAllocDefault")
extern "C" void* WINAPI lh_XMemAllocDefault(SIZE_T size, ULONGLONG attributes) {
    if (size == 0) size = 1;
    if (size >= 16 * 1024) {  // page-granular, 64 KB aligned, already zeroed
        // In the title's range like the console's (attribute bits are not decoded: 64-bit range).
        void* p = alloc_in_title_range(size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, 0, 0);
        if (p) {
            Lock l;
            g_bigAllocs.insert(p);
        } else {
            lh::log("XMemAllocDefault: out of memory for %zu bytes (attr 0x%llx)", size, attributes);
        }
        return p;
    }
    // Alignment is encoded in the attributes; we don't rely on the bit layout and instead
    // align to the size rounded up to a power of two (max 4 KB), which covers any sane request.
    size_t align = 16;
    while (align < size && align < 4096) align <<= 1;
    void* p = _aligned_malloc(size, align);
    if (p) memset(p, 0, size);
    return p;
}

LH_EXPORT(lh_XMemFreeDefault, "XMemFreeDefault")
extern "C" void WINAPI lh_XMemFreeDefault(void* p, ULONGLONG) {
    if (!p) return;
    {
        Lock l;
        if (g_bigAllocs.erase(p)) {
            if (!realVirtualFree(p, 0, MEM_RELEASE)) {
                static volatile LONG n = 0;  // memory a GPU heap is open on (d3d12_xs buffers in place)
                if (InterlockedIncrement(&n) <= 12) lh::log("xmem: XMemFreeDefault(%p) failed, error %lu", p, GetLastError());
            }
            return;
        }
    }
    _aligned_free(p);
}

LH_EXPORT(lh_XMemAlloc, "XMemAlloc")
extern "C" void* WINAPI lh_XMemAlloc(SIZE_T size, ULONGLONG attributes) {
    XMemHooks* h = game_hooks();
    return (h && h->alloc_routine) ? h->alloc_routine(size, attributes) : lh_XMemAllocDefault(size, attributes);
}

LH_EXPORT(lh_XMemFree, "XMemFree")
extern "C" void WINAPI lh_XMemFree(void* p, ULONGLONG attributes) {
    XMemHooks* h = game_hooks();
    if (h && h->free_routine) h->free_routine(p, attributes);
    else lh_XMemFreeDefault(p, attributes);
}

// =====================================================================================
// Virtual memory
// =====================================================================================
LH_EXPORT(lh_XMemVirtualAlloc, "XMemVirtualAlloc")
extern "C" void* WINAPI lh_XMemVirtualAlloc(void* addr, SIZE_T size, DWORD type, ULONGLONG xflags, DWORD protect) {
    const bool large = (type & kXboxLarge) != 0;
    const bool phys64k = large && (type & kXboxPhysical);
    const uint64_t pageSize = phys64k ? kPage : (large ? k2MB : 4096);
    const DWORD wtype = type & kStdTypeMask;
    const DWORD wprot = clean_protect(protect);
    TRACE("XMemVirtualAlloc(%p, 0x%zx, type 0x%lx, flags 0x%llx, prot 0x%lx)", addr, size, type, xflags, protect);

    // The game also uses Windows placeholders itself (descriptor pool, game+0x1e86440):
    //   1. XMemVirtualAlloc(NULL, total, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, 7, PAGE_NOACCESS)
    //   2. VirtualFree(part, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)   -> splits it
    //   3. XMemVirtualAlloc(part, size, MEM_REPLACE_PLACEHOLDER | MEM_RESERVE | 64 KB pages, ...)
    //      -> a mappable range that physical pages are mapped into afterwards
    const bool wantPlaceholder = (type & MEM_RESERVE_PLACEHOLDER) != 0;
    const bool replacing = (type & MEM_REPLACE_PLACEHOLDER) != 0;
    if (wantPlaceholder) {
        void* p = addr ? pVirtualAlloc2(GetCurrentProcess(), addr, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0)
                       : alloc_in_title_range(size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, 0, xflags);
        if (!p) lh::log("XMemVirtualAlloc: placeholder of 0x%zx bytes failed (error %lu)", size, GetLastError());
        TRACE("  -> game placeholder %p", p);
        return p;
    }

    Lock l;
    if (replacing && addr) {
        if (large && (wtype & MEM_RESERVE) && !(wtype & MEM_COMMIT)) {
            // The game's own placeholder becomes one of our mappable reservations: split it into 64 KB slots.
            auto base = (uint8_t*)addr;
            uint64_t sz = (size + kPage - 1) & ~(kPage - 1);
            for (uint64_t off = 0; off + kPage < sz; off += kPage) {
                if (!realVirtualFree(base + off, kPage, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
                    lh::log("XMemVirtualAlloc: splitting the game's placeholder failed at %p (error %lu)", base + off,
                            GetLastError());
                    return nullptr;
                }
            }
            Reservation r{base, sz, pageSize, wprot, std::vector<uint8_t>((size_t)(sz / kPage), Placeholder)};
            g_res.emplace(base, std::move(r));
            TRACE("  -> game placeholder %p became a mappable range of %llu KB", base, (unsigned long long)(sz >> 10));
            return base;
        }
        // Ordinary memory in place of the placeholder (documented two-step: replace, then commit).
        void* p = pVirtualAlloc2(GetCurrentProcess(), addr, size, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER,
                                 (wtype & MEM_COMMIT) ? PAGE_NOACCESS : wprot, nullptr, 0);
        if (p && (wtype & MEM_COMMIT) && !realVirtualAlloc(p, size, MEM_COMMIT, wprot)) p = nullptr;
        if (!p) lh::log("XMemVirtualAlloc: replacing placeholder %p failed (error %lu)", addr, GetLastError());
        return p;
    }

    // Committing inside one of our placeholder reservations.
    if (addr && (wtype & MEM_COMMIT)) {
        if (Reservation* r = find_res(addr)) {
            uint64_t first = ((uint8_t*)addr - r->base) / kPage;
            uint64_t last = ((uint8_t*)addr + size - 1 - r->base) / kPage;
            for (uint64_t i = first; i <= last && i < r->slots.size(); i++)
                if (!slot_commit(*r, (size_t)i, wprot)) return nullptr;
            return addr;
        }
    }

    // Reserve-only with Xbox page sizes: a range that physical pages get mapped into.
    if (large && (wtype & MEM_RESERVE) && !(wtype & MEM_COMMIT)) {
        uint64_t sz = (size + pageSize - 1) & ~(pageSize - 1);
        auto base = (uint8_t*)(addr ? pVirtualAlloc2(GetCurrentProcess(), addr, sz, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS,
                                                     nullptr, 0)
                                    : alloc_in_title_range(sz, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, pageSize, xflags));
        if (!base) {
            lh::log("XMemVirtualAlloc: placeholder reserve of %llu MB failed (error %lu)",
                    (unsigned long long)(sz >> 20), GetLastError());
            return nullptr;
        }
        // Split into 64 KB placeholders, front to back (each call peels one slot off the front).
        for (uint64_t off = 0; off + kPage < sz; off += kPage) {
            if (!realVirtualFree(base + off, kPage, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
                lh::log("XMemVirtualAlloc: placeholder split failed at +0x%llx (error %lu)",
                        (unsigned long long)off, GetLastError());
                break;
            }
        }
        Reservation r{base, sz, pageSize, wprot, std::vector<uint8_t>((size_t)(sz / kPage), Placeholder)};
        g_res.emplace(base, std::move(r));
        TRACE("  -> mappable reservation %p, %llu MB, %llu KB pages", base, (unsigned long long)(sz >> 20),
              (unsigned long long)(pageSize >> 10));
        return base;
    }

    // Everything else is ordinary memory. Keep 2 MB alignment for large-page requests.
    void* p = alloc_aligned(addr, size, wtype, wprot, large && !phys64k ? k2MB : 0, xflags);
    if (!p) lh::log("XMemVirtualAlloc: 0x%zx bytes type 0x%lx failed (error %lu)", size, type, GetLastError());
    return p;
}

// =====================================================================================
// Physical pages
// =====================================================================================
LH_EXPORT(lh_XMemAllocatePhysicalPages, "XMemAllocatePhysicalPages")
extern "C" BOOL WINAPI lh_XMemAllocatePhysicalPages(ULONGLONG flags, ULONG_PTR* count, ULONG_PTR* pages) {
    if (!count || !pages || *count == 0 || *count > 0xFFFFF) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const uint64_t n = *count;
    const uint64_t align = 1;  // pack calls back to back (2 MB clusters only need 32 consecutive pages)
    Lock l;
    auto find_run = [&](Section& sec, uint64_t from) -> uint64_t {
        for (uint64_t i = (from + align - 1) / align * align; i + n <= sec.pages; i += align) {
            uint64_t j = 0;
            while (j < n && sec.used[i + j] != 1) j++;
            if (j == n) return i;
            i += j / align * align;  // skip past the page that blocked this run
        }
        return UINT64_MAX;
    };
    uint64_t id = 0, at = UINT64_MAX;
    if (n <= kChunkPages) {
        for (auto it = g_sections.rbegin(); it != g_sections.rend() && at == UINT64_MAX; ++it) {
            if (it->second.pages != kChunkPages) continue;  // newest chunk first keeps related calls together
            at = find_run(it->second, it->second.next);
            if (at == UINT64_MAX) at = find_run(it->second, 0);
            if (at != UINT64_MAX) id = it->first;
        }
    }
    if (at == UINT64_MAX) {
        const uint64_t pagesNew = n <= kChunkPages ? kChunkPages : n;
        const uint64_t bytes = pagesNew * kPage;
        HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT,
                                      (DWORD)(bytes >> 32), (DWORD)bytes, nullptr);
        if (!h) {
            lh::log("XMemAllocatePhysicalPages: new %llu MB section failed (error %lu)", (unsigned long long)(bytes >> 20),
                    GetLastError());
            *count = 0;
            return FALSE;
        }
        // Page numbers for the new section: after the last one, or (once that space is used up)
        // the lowest gap left by freed big sections.
        id = g_nextSection;
        if (id + pagesNew > kPageNumberLimit) {
            id = 1;
            for (auto& [b, other] : g_sections) {
                if (id + pagesNew <= b) break;
                id = std::max(id, b + other.pages);
            }
        }
        if (id + pagesNew > kPageNumberLimit) {
            lh::log("XMemAllocatePhysicalPages: out of page numbers for %llu pages", (unsigned long long)pagesNew);
            CloseHandle(h);
            *count = 0;
            return FALSE;
        }
        g_nextSection = std::max(g_nextSection, id + pagesNew);
        Section sec{h, pagesNew, 0};
        sec.used.assign(pagesNew, 0);
        sec.maps.assign(pagesNew, 0);
        g_sections[id] = std::move(sec);
        at = 0;
    }
    Section& sec = g_sections[id];
    // Pages handed out again still hold the previous owner's data; the console gives out zeroed
    // pages, so clear those (through a short-lived view of just that range).
    for (uint64_t i = 0; i < n;) {
        if (sec.used[at + i] != 2) {
            i++;
            continue;
        }
        uint64_t j = i;
        while (j < n && sec.used[at + j] == 2) j++;
        uint64_t off = (at + i) * kPage, len = (j - i) * kPage;
        if (void* v = MapViewOfFile(sec.handle, FILE_MAP_WRITE, (DWORD)(off >> 32), (DWORD)off, (SIZE_T)len)) {
            memset(v, 0, (size_t)len);
            UnmapViewOfFile(v);
        }
        i = j;
    }
    for (uint64_t i = 0; i < n; i++) {
        if (!sec.maps.empty() && sec.maps[at + i]) {
            const LONG64 k = InterlockedIncrement64(&g_reusedMapped);
            if (milestone(k))
                lh::log("xmem: reused-while-mapped #%lld: PFN 0x%llx handed out again while still shown at %u old address(es)",
                        (long long)k, (unsigned long long)pfn_make(id, at + i), (unsigned)sec.maps[at + i]);
        }
        sec.used[at + i] = 1;
        pages[i] = (ULONG_PTR)pfn_make(id, at + i);
    }
    sec.live += n;
    sec.next = at + n;
    g_physBytes += n * kPage;
    if (g_physBytes > g_physPeak) g_physPeak = g_physBytes;
    TRACE("XMemAllocatePhysicalPages(flags 0x%llx, %llu pages) -> section %llu page %llu; total %llu MB", flags,
          (unsigned long long)n, (unsigned long long)id, (unsigned long long)at, (unsigned long long)(g_physBytes >> 20));
    return TRUE;
}

LH_EXPORT(lh_XMemFreePhysicalPages, "XMemFreePhysicalPages")
extern "C" BOOL WINAPI lh_XMemFreePhysicalPages(ULONG_PTR count, ULONG_PTR* pages) {
    if (!pages) return FALSE;
    Lock l;
    for (ULONG_PTR i = 0; i < count; i++) {
        auto s = g_sections.find(pfn_section(pages[i]));
        if (s == g_sections.end()) continue;
        uint64_t idx = pfn_index(pages[i]);
        if (idx >= s->second.pages || s->second.used[idx] != 1) continue;  // double free: ignore
        if (page_mapped(s->first, idx)) {
            const LONG64 k = InterlockedIncrement64(&g_freedMapped);
            if (milestone(k))
                lh::log("xmem: freed-while-mapped #%lld: PFN 0x%llx is freed but still shown at %u address(es)", (long long)k,
                        (unsigned long long)pages[i], (unsigned)page_mapped(s->first, idx));
        }
        s->second.used[idx] = 2;
        g_physBytes -= kPage;
        // Chunks stay open for reuse (a GPU heap may also sit on them); one-off big sections go
        // away with their last page - views still mapped keep the memory alive until unmapped.
        if (--s->second.live == 0 && s->second.pages != kChunkPages) {
            CloseHandle(s->second.handle);
            g_sections.erase(s);
        }
    }
    return TRUE;
}

// Diagnostic: a map call that puts one physical page at more than one address. (Seen: one
// page of section 3 backing every 64 KB slot of a big reservation, which made unrelated game
// data overwrite each other.)
static void log_repeated_pfns(const char* fn, void* va, ULONG_PTR count, const ULONG_PTR* pages, void* caller) {
    if (!pages || count < 2) return;
    ULONG_PTR repeats = 0, zeros = 0;
    for (ULONG_PTR i = 1; i < count; i++) {
        if (pages[i] && pages[i] == pages[i - 1]) repeats++;
        if (!pages[i]) zeros++;
    }
    static volatile LONG n = 0;
    if (repeats && InterlockedIncrement(&n) <= 20) {  // zeros are normal (unmap those slots)
        char where[300];
        lh::describe_address(caller, where, sizeof(where));
        lh::log("%s(%p, %llu pages) from %s: %llu repeated / %llu zero PFNs; first: 0x%llx 0x%llx 0x%llx 0x%llx", fn, va,
                (unsigned long long)count, where, (unsigned long long)repeats, (unsigned long long)zeros,
                (unsigned long long)pages[0], (unsigned long long)pages[1], (unsigned long long)(count > 2 ? pages[2] : 0),
                (unsigned long long)(count > 3 ? pages[3] : 0));
    }
}

LH_EXPORT(lh_XMemMapPhysicalPages, "XMemMapPhysicalPages")
extern "C" void* WINAPI lh_XMemMapPhysicalPages(void* va, ULONG_PTR count, ULONG_PTR* pages) {
    Lock l;
    Reservation* r = find_res(va);
    if (!r) {
        lh::log("XMemMapPhysicalPages: %p is not in a mappable reservation", va);
        SetLastError(ERROR_INVALID_ADDRESS);
        return nullptr;
    }
    const uint64_t per = r->pageSize / kPage;  // slots covered by one PFN (1, or 32 for 2 MB)
    const uint64_t first = ((uint8_t*)va - r->base) / kPage;
    log_repeated_pfns("XMemMapPhysicalPages", va, count, pages, _ReturnAddress());
    for (ULONG_PTR i = 0; i < count; i++) {
        for (uint64_t k = 0; k < per; k++) {
            uint64_t slot = first + i * per + k;
            if (slot >= r->slots.size()) {
                SetLastError(ERROR_INVALID_PARAMETER);
                return nullptr;
            }
            bool ok = pages ? slot_map(*r, (size_t)slot, pages[i] + k * kPfnStep) : slot_to_placeholder(*r, (size_t)slot);
            if (!ok) return nullptr;
        }
    }
    return va;
}

LH_EXPORT(lh_XMemMapPhysicalPagesScatter, "XMemMapPhysicalPagesScatter")
extern "C" BOOL WINAPI lh_XMemMapPhysicalPagesScatter(void** vas, ULONG_PTR count, ULONG_PTR* pages) {
    if (!vas) return FALSE;
    Lock l;
    log_repeated_pfns("XMemMapPhysicalPagesScatter", vas[0], count, pages, _ReturnAddress());
    for (ULONG_PTR i = 0; i < count; i++) {
        Reservation* r = find_res(vas[i]);
        if (!r) {
            lh::log("XMemMapPhysicalPagesScatter: %p is not in a mappable reservation", vas[i]);
            SetLastError(ERROR_INVALID_ADDRESS);
            return FALSE;
        }
        size_t slot = (size_t)(((uint8_t*)vas[i] - r->base) / kPage);
        bool ok = (pages && pages[i]) ? slot_map(*r, slot, pages[i]) : slot_to_placeholder(*r, slot);
        if (!ok) return FALSE;
    }
    return TRUE;
}

// =====================================================================================
// For d3d12_xs (queue #31 CopyPageMappingsBatchX): map the physical pages shown at
// [from, from + len) at `to` as well, in place of what `to` showed; `from` 0 unmaps `to`.
// The game streams textures into pages of a pool it mapped (XMemMapPhysicalPages, DirectStorage
// filling them by page number), then has the GPU map those pages into its tiled heap, where the
// textures are placed: on the console a queue command edits the GPU's page tables, which are the
// CPU's too. VIctory xmem.rs map_alias does the same. Every source page is looked at before the
// destination changes (a source page that is not mapped leaves the destination as it was);
// 64 KB pages. Returns 1, or 0 with nothing changed.
// =====================================================================================
LH_EXPORT(lh_LockhartMapAlias, "LockhartMapAlias")
extern "C" int WINAPI lh_LockhartMapAlias(uint64_t to, uint64_t from, uint64_t len) {
    if (!to || (to % kPage) || (from % kPage) || (len % kPage)) return 0;
    Lock l;
    std::vector<uint64_t> pfns;
    if (from) {
        for (uint64_t k = 0; k < len; k += kPage) {
            Reservation* src = find_res((const void*)(from + k));
            if (!src || src->pfns.size() != src->slots.size()) return 0;
            const size_t i = (size_t)(((const uint8_t*)(from + k) - src->base) / kPage);
            if (i >= src->slots.size() || src->slots[i] != View) return 0;
            pfns.push_back(src->pfns[i]);
        }
    }
    struct Flag { Flag() { t_aliasing = true; } ~Flag() { t_aliasing = false; } } flag;
    for (uint64_t k = 0, n = 0; k < len; k += kPage, n++) {
        Reservation* dst = find_res((const void*)(to + k));
        if (!dst) return 0;
        const size_t i = (size_t)(((const uint8_t*)(to + k) - dst->base) / kPage);
        if (i >= dst->slots.size()) return 0;
        const bool ok = from ? slot_map(*dst, i, pfns[(size_t)n]) : (dst->slots[i] == Placeholder || slot_to_placeholder(*dst, i));
        if (!ok) return 0;
    }
    return 1;
}

// =====================================================================================
// For the other Lockhart DLLs: which pagefile section (and offset) backs a mapped address.
// d3d12_xs uses it to give the GPU a heap over the same memory the game writes through.
// `contiguous` receives how many bytes from `va` continue linearly in the same section.
// =====================================================================================
LH_EXPORT(lh_LockhartLookup, "LockhartLookup")
extern "C" BOOL WINAPI lh_LockhartLookup(const void* va, HANDLE* section, uint64_t* offset, uint64_t* sectionSize,
                                         uint64_t* contiguous) {
    Lock l;
    Reservation* r = find_res(va);
    if (!r || r->pfns.size() != r->slots.size()) return FALSE;
    size_t i = (size_t)(((const uint8_t*)va - r->base) / kPage);
    if (r->slots[i] != View) return FALSE;
    uint64_t pfn = r->pfns[i];
    auto s = g_sections.find(pfn_section(pfn));
    if (s == g_sections.end()) return FALSE;
    uint64_t within = (uint64_t)(((const uint8_t*)va - r->base) % kPage);
    size_t j = i + 1;
    while (j < r->slots.size() && r->slots[j] == View && r->pfns[j] == pfn + (j - i) * kPfnStep) j++;
    if (section) *section = s->second.handle;
    if (offset) *offset = pfn_index(pfn) * kPage + within;
    if (sectionSize) *sectionSize = s->second.pages * kPage;
    if (contiguous) *contiguous = (j - i) * kPage - within;
    return TRUE;
}

// For xcrdapi (DirectStorage requests with a page-list destination, option bit 21): writes `len`
// bytes of `data` into the physical pages a list names - one PFN per 64 KB, as the game's own
// page table holds them - starting `offset` bytes into the first, whether or not the pages are
// mapped anywhere. Each run of consecutive pages of one section is written through one view of
// its own (the same memory every mapping of those pages shows). 1 written, 0 a page is unknown
// (not handed out by XMemAllocatePhysicalPages), -1 a view could not be made.
LH_EXPORT(lh_LockhartWritePages, "LockhartWritePages")
extern "C" int WINAPI lh_LockhartWritePages(const uint64_t* pages, uint64_t offset, const void* data, uint64_t len) {
    if (!len) return 1;
    if (!pages || !data) return 0;
    Lock l;
    const uint64_t first = offset / kPage, end = (offset + len + kPage - 1) / kPage;
    for (uint64_t p = first; p < end; p++) {
        auto s = g_sections.find(pfn_section(pages[p]));
        if (s == g_sections.end() || pfn_index(pages[p]) >= s->second.pages) return 0;
    }
    const uint8_t* src = (const uint8_t*)data;
    uint64_t done = 0;
    for (uint64_t p = first; p < end;) {
        const uint64_t key = pfn_section(pages[p]);
        uint64_t q = p + 1;
        while (q < end && pfn_section(pages[q]) == key && pages[q] == pages[p] + (q - p) * kPfnStep) q++;
        Section& sec = g_sections[key];
        uint8_t* v = (uint8_t*)pMapViewOfFile3(sec.handle, GetCurrentProcess(), nullptr, pfn_index(pages[p]) * kPage,
                                               (q - p) * kPage, 0, PAGE_READWRITE, nullptr, 0);
        if (!v) {
            lh::log("xmem: LockhartWritePages: view of section %llu failed (error %lu)", (unsigned long long)key, GetLastError());
            return -1;
        }
        const uint64_t within = p == first ? offset % kPage : 0;
        uint64_t n = (q - p) * kPage - within;
        if (n > len - done) n = len - done;
        memcpy(v + within, src + done, (size_t)n);
        done += n;
        UnmapViewOfFile(v);
        p = q;
    }
    return 1;
}

// Diagnostic (gameprobe.h): which physical page backs `va`, whether that page is still handed
// out, and every other address it is mapped at.
extern "C" void WINAPI lh_LockhartAliases(const void* va) {
    Lock l;
    Reservation* r = find_res(va);
    if (!r) {
        lh::log("        xmem: %p is not in a mappable reservation", va);
        return;
    }
    size_t i = (size_t)(((const uint8_t*)va - r->base) / kPage);
    if (r->slots[i] != View || r->pfns.size() != r->slots.size()) {
        lh::log("        xmem: %p is in reservation %p, slot %zu, not a mapped view (slot state %u)", va, r->base, i,
                (unsigned)r->slots[i]);
        return;
    }
    const uint64_t pfn = r->pfns[i];
    auto s = g_sections.find(pfn_section(pfn));
    const int state = s != g_sections.end() && pfn_index(pfn) < s->second.pages ? s->second.used[pfn_index(pfn)] : -1;
    lh::log("        xmem: %p = section %llu page %llu (page state %d: 1 handed out, 2 freed), reservation %p page size %llu",
            va, (unsigned long long)pfn_section(pfn), (unsigned long long)pfn_index(pfn), state, r->base,
            (unsigned long long)r->pageSize);
    int n = 0;
    for (auto& kv : g_res) {
        Reservation& o = kv.second;
        if (o.pfns.size() != o.slots.size()) continue;
        for (size_t j = 0; j < o.slots.size(); j++)
            if (o.slots[j] == View && o.pfns[j] == pfn && !(&o == r && j == i) && n++ < 8)
                lh::log("        xmem: same page also mapped at %p (reservation %p)", o.base + j * kPage, o.base);
    }
    if (!n) lh::log("        xmem: no other mapping of that page");
}

// Logs which sections/pages back [va, va+bytes) as runs, so a GPU buffer that could not be
// placed shows exactly where its memory breaks apart.
LH_EXPORT(lh_LockhartDescribe, "LockhartDescribe")
extern "C" void WINAPI lh_LockhartDescribe(const void* va, uint64_t bytes) {
    Lock l;
    Reservation* r = find_res(va);
    if (!r) {
        lh::log("  memory %p: not in a mappable reservation", va);
        return;
    }
    size_t first = (size_t)(((const uint8_t*)va - r->base) / kPage);
    size_t last = std::min(r->slots.size(), (size_t)((((const uint8_t*)va - r->base) + bytes + kPage - 1) / kPage));
    int shown = 0;
    for (size_t i = first; i < last && shown < 24;) {
        size_t j = i + 1;
        uint64_t p = r->pfns.size() > i ? r->pfns[i] : 0;
        if (r->slots[i] == View)
            while (j < last && r->slots[j] == View && r->pfns[j] == p + (j - i) * kPfnStep) j++;
        else
            while (j < last && r->slots[j] == r->slots[i] && r->slots[j] != View) j++;
        if (r->slots[i] == View)
            lh::log("  +0x%09llx: %4zu pages = section %llu pages %llu..%llu", (unsigned long long)((i - first) * kPage),
                    j - i, (unsigned long long)pfn_section(p), (unsigned long long)pfn_index(p),
                    (unsigned long long)(pfn_index(p) + (j - i) - 1));
        else
            lh::log("  +0x%09llx: %4zu pages %s", (unsigned long long)((i - first) * kPage), j - i,
                    r->slots[i] == Placeholder ? "not mapped" : "ordinary memory");
        shown++;
        i = j;
    }
}

// =====================================================================================
// Diagnostics
// =====================================================================================
LH_EXPORT(lh_XMemIsToolsMemAvailable, "XMemIsToolsMemAvailable")
extern "C" BOOL WINAPI lh_XMemIsToolsMemAvailable() { return FALSE; }  // retail: no dev-kit tools memory

// XMemGetWorkingSetStatistics(DWORD flags, XMEM_WORKING_SET_STATISTICS* stats) -> BOOL
// The game zeroes 0x78 bytes before two of its three calls, so that is the structure size.
// Two call sites sit behind XMemIsToolsMemAvailable() (dev kits only). The third (game+0x247454e,
// behind a settings flag) reads the first two 64-bit fields and only acts when their difference
// is over 100 MB; reporting zeros keeps the game on its normal path.
LH_EXPORT(lh_XMemGetWorkingSetStatistics, "XMemGetWorkingSetStatistics")
extern "C" BOOL WINAPI lh_XMemGetWorkingSetStatistics(DWORD flags, void* stats) {
    if (!stats) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    memset(stats, 0, 0x78);
    static volatile LONG logged = 0;
    if (InterlockedIncrement(&logged) <= 3) lh::log("XMemGetWorkingSetStatistics(0x%lx) -> zeros", flags);
    return TRUE;
}

// XMemTransferMemory is only called right after XMemIsToolsMemAvailable() returned TRUE (moving
// dev-kit tools memory to the title), which never happens here. Refuse it if it ever is called.
LH_EXPORT(lh_XMemTransferMemory, "XMemTransferMemory")
extern "C" BOOL WINAPI lh_XMemTransferMemory(uint64_t a, uint64_t b) {
    lh::log("XMemTransferMemory(0x%llx, 0x%llx) -> FALSE (no tools memory on PC)", a, b);
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

// =====================================================================================
// Hooks on the game's own VirtualAlloc / VirtualFree imports
// =====================================================================================
static LPVOID WINAPI hook_VirtualAlloc(LPVOID addr, SIZE_T size, DWORD type, DWORD protect) {
    if (addr) {
        Lock l;
        if (Reservation* r = find_res(addr)) {
            if (!(type & MEM_COMMIT)) return addr;  // already reserved
            uint64_t first = ((uint8_t*)addr - r->base) / kPage;
            uint64_t last = ((uint8_t*)addr + size - 1 - r->base) / kPage;
            for (uint64_t i = first; i <= last && i < r->slots.size(); i++)
                if (!slot_commit(*r, (size_t)i, clean_protect(protect))) return nullptr;
            return addr;
        }
    }
    return realVirtualAlloc(addr, size, type, protect);
}

static BOOL WINAPI hook_VirtualFree(LPVOID addr, SIZE_T size, DWORD type) {
    {
        Lock l;
        if (Reservation* r = find_res(addr)) {
            if (type & MEM_RELEASE) {
                if ((uint8_t*)addr != r->base) {
                    SetLastError(ERROR_INVALID_PARAMETER);
                    return FALSE;
                }
                release_reservation(*r);
                return TRUE;
            }
            if (type & MEM_DECOMMIT) {
                uint64_t from = (uint8_t*)addr - r->base;
                uint64_t to = size ? from + size : r->size;
                for (uint64_t off = from; off < to;) {
                    size_t i = (size_t)(off / kPage);
                    uint64_t slotEnd = (uint64_t)(i + 1) * kPage;
                    bool whole = (off % kPage == 0) && (to >= slotEnd);
                    if (whole) slot_to_placeholder(*r, i);
                    else if (r->slots[i] == Private)
                        realVirtualFree(r->base + off, (SIZE_T)(std::min(to, slotEnd) - off), MEM_DECOMMIT);
                    off = slotEnd;
                }
                return TRUE;
            }
        }
    }
    BOOL ok = realVirtualFree(addr, size, type);
    if (!ok) {
        // d3d12_xs opens GPU heaps on some of the game's private memory (buffers in place); while
        // such a heap stands its pages cannot be freed (error 87). Logged so it is seen if it happens.
        DWORD e = GetLastError();
        static volatile LONG n = 0;
        if (InterlockedIncrement(&n) <= 12) lh::log("xmem: VirtualFree(%p, 0x%zx, 0x%lx) failed, error %lu", addr, size, type, e);
        SetLastError(e);
    }
    return ok;
}

// The game loads the GDK runtime itself (game+0x55e2a52): LoadLibraryExW("xgameruntime.dll", 0, flags).
// Send that to Lockhart's logging pass-through when it is installed next to the game.
typedef HMODULE(WINAPI* LoadLibraryExWFn)(LPCWSTR, HANDLE, DWORD);
static LoadLibraryExWFn realLoadLibraryExW = LoadLibraryExW;

static HMODULE WINAPI hook_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags) {
    if (name) {
        const wchar_t* base = wcsrchr(name, L'\\');
        base = base ? base + 1 : name;
        if (_wcsicmp(base, L"xgameruntime.dll") == 0) {
            wchar_t proxy[MAX_PATH];
            GetModuleFileNameW(nullptr, proxy, MAX_PATH);
            wchar_t* slash = wcsrchr(proxy, L'\\');
            if (slash) {
                wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - proxy), L"lockhart_xgameruntime.dll");
                if (GetFileAttributesW(proxy) != INVALID_FILE_ATTRIBUTES) {
                    HMODULE h = realLoadLibraryExW(proxy, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
                    lh::log("xgameruntime.dll requested (flags 0x%lx) -> Lockhart pass-through %s", flags,
                            h ? "loaded" : "FAILED to load, using the real one");
                    if (h) return h;
                }
            }
        }
    }
    return realLoadLibraryExW(name, file, flags);
}

// ---- file access: Xbox drive paths (G:\ T:\) are translated, and every access is logged ----
// The first 600 accesses are logged; after that only failures, up to 3000 lines in total.
static volatile LONG g_fileLogs = 0;
static void file_log(const char* fn, const wchar_t* wpath, const char* apath, bool ok, DWORD err) {
    LONG n = InterlockedIncrement(&g_fileLogs);
    if (n > 3000 || (n > 600 && ok)) return;
    if (wpath) lh::log("file %s(\"%ls\") -> %s%lu", fn, wpath, ok ? "ok" : "FAILED error ", ok ? 0ul : err);
    else lh::log("file %s(\"%s\") -> %s%lu", fn, apath ? apath : "(null)", ok ? "ok" : "FAILED error ", ok ? 0ul : err);
}

static HANDLE WINAPI hook_CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp,
                                      DWORD flags, HANDLE tmpl) {
    std::wstring m;
    const wchar_t* p = lh::mapped(name, m);
    HANDLE h = CreateFileW(p, access, share, sa, disp, flags, tmpl);
    DWORD err = GetLastError();
    file_log("CreateFileW", p, nullptr, h != INVALID_HANDLE_VALUE, err);
    SetLastError(err);
    return h;
}

static HANDLE WINAPI hook_FindFirstFileW(LPCWSTR name, LPWIN32_FIND_DATAW data) {
    std::wstring m;
    const wchar_t* p = lh::mapped(name, m);
    HANDLE h = FindFirstFileW(p, data);
    DWORD err = GetLastError();
    file_log("FindFirstFileW", p, nullptr, h != INVALID_HANDLE_VALUE, err);
    SetLastError(err);
    return h;
}

static DWORD WINAPI hook_GetFileAttributesW(LPCWSTR name) {
    std::wstring m;
    const wchar_t* p = lh::mapped(name, m);
    DWORD a = GetFileAttributesW(p);
    DWORD err = GetLastError();
    file_log("GetFileAttributesW", p, nullptr, a != INVALID_FILE_ATTRIBUTES, err);
    SetLastError(err);
    return a;
}

static DWORD WINAPI hook_GetFileAttributesA(LPCSTR name) {
    std::string m;
    const char* p = lh::mapped_a(name, m);
    DWORD a = GetFileAttributesA(p);
    DWORD err = GetLastError();
    file_log("GetFileAttributesA", nullptr, p, a != INVALID_FILE_ATTRIBUTES, err);
    SetLastError(err);
    return a;
}

static BOOL WINAPI hook_GetFileAttributesExW(LPCWSTR name, GET_FILEEX_INFO_LEVELS level, LPVOID info) {
    std::wstring m;
    const wchar_t* p = lh::mapped(name, m);
    BOOL r = GetFileAttributesExW(p, level, info);
    DWORD err = GetLastError();
    file_log("GetFileAttributesExW", p, nullptr, r != FALSE, err);
    SetLastError(err);
    return r;
}

static BOOL WINAPI hook_CreateDirectoryW(LPCWSTR name, LPSECURITY_ATTRIBUTES sa) {
    std::wstring m;
    const wchar_t* p = lh::mapped(name, m);
    BOOL r = CreateDirectoryW(p, sa);
    DWORD err = GetLastError();
    file_log("CreateDirectoryW", p, nullptr, r != FALSE || err == ERROR_ALREADY_EXISTS, err);
    SetLastError(err);
    return r;
}

static BOOL WINAPI hook_RemoveDirectoryW(LPCWSTR name) {
    std::wstring m;
    const wchar_t* p = lh::mapped(name, m);
    BOOL r = RemoveDirectoryW(p);
    DWORD err = GetLastError();
    file_log("RemoveDirectoryW", p, nullptr, r != FALSE, err);
    SetLastError(err);
    return r;
}

static BOOL WINAPI hook_DeleteFileW(LPCWSTR name) {
    std::wstring m;
    const wchar_t* p = lh::mapped(name, m);
    BOOL r = DeleteFileW(p);
    DWORD err = GetLastError();
    file_log("DeleteFileW", p, nullptr, r != FALSE, err);
    SetLastError(err);
    return r;
}

static BOOL WINAPI hook_SetFileAttributesW(LPCWSTR name, DWORD attrs) {
    std::wstring m;
    const wchar_t* p = lh::mapped(name, m);
    BOOL r = SetFileAttributesW(p, attrs);
    DWORD err = GetLastError();
    file_log("SetFileAttributesW", p, nullptr, r != FALSE, err);
    SetLastError(err);
    return r;
}

static BOOL WINAPI hook_MoveFileExW(LPCWSTR from, LPCWSTR to, DWORD flags) {
    std::wstring m1, m2;
    const wchar_t* a = lh::mapped(from, m1);
    const wchar_t* b = lh::mapped(to, m2);
    BOOL r = MoveFileExW(a, b, flags);
    DWORD err = GetLastError();
    file_log("MoveFileExW", a, nullptr, r != FALSE, err);
    SetLastError(err);
    return r;
}

static BOOL WINAPI hook_GetDiskFreeSpaceExW(LPCWSTR dir, PULARGE_INTEGER avail, PULARGE_INTEGER total,
                                            PULARGE_INTEGER totalFree) {
    std::wstring m;
    const wchar_t* p = lh::mapped(dir, m);
    BOOL r = GetDiskFreeSpaceExW(p, avail, total, totalFree);
    DWORD err = GetLastError();
    file_log("GetDiskFreeSpaceExW", p, nullptr, r != FALSE, err);
    SetLastError(err);
    return r;
}

// C runtime file functions the game imports from api-ms-win-crt-filesystem.
static int __cdecl hook_wstat64(const wchar_t* name, struct _stat64* st) {
    std::wstring m;
    const wchar_t* p = lh::mapped(name, m);
    int r = _wstat64(p, st);
    file_log("_wstat64", p, nullptr, r == 0, (DWORD)errno);
    return r;
}

static int __cdecl hook_remove(const char* name) {
    std::string m;
    const char* p = lh::mapped_a(name, m);
    int r = remove(p);
    file_log("remove", nullptr, p, r == 0, (DWORD)errno);
    return r;
}

// The game's own window ("Americas", the game's internal name - not a separate launcher) never
// pumps messages on PC; Lockhart shows frames in a window of its own (d3d12_xs present.h). Keep
// the game's window from ever appearing: it is created without WS_VISIBLE and ShowWindow on it
// does nothing (the game still gets a real window handle, so nothing else changes).
static HWND WINAPI hook_CreateWindowExA(DWORD ex, LPCSTR cls, LPCSTR title, DWORD style, int x, int y, int w, int h,
                                        HWND parent, HMENU menu, HINSTANCE inst, LPVOID param) {
    if (!parent) style &= ~WS_VISIBLE;
    HWND r = CreateWindowExA(ex, cls, title, style, x, y, w, h, parent, menu, inst, param);
    lh::log("game window \"%s\" created hidden (%p) - frames show in Lockhart's window", title ? title : "", (void*)r);
    return r;
}
static BOOL WINAPI hook_ShowWindow(HWND hwnd, int cmd) {
    if (cmd != SW_HIDE && !GetParent(hwnd)) return FALSE;  // "was hidden before" - and stays hidden
    return ShowWindow(hwnd, cmd);
}

// ---- the console model ----------------------------------------------------------------------
// The device type is not a runtime call: code linked into the game reads ConsoleMode from
// HKLM\Software\Microsoft\Windows NT\CurrentVersion\OEM (RegOpenKeyW / RegOpenKeyExW,
// RegQueryValueExW) and takes a missing value for a PC; it then sizes its memory, resolution and
// streaming by it. 0x60 is Series S, 0x64 Series X (VIctory xsystem.rs device_type, which runs
// this game in Series S on 6-8 GB cards). Which one: lh::console_is_series_s (LH_CONSOLE).
static uint8_t g_oemKey;  // stands for the key; never a real handle value
static bool is_oem_path(const wchar_t* sub) {
    return sub && _wcsicmp(sub, L"Software\\Microsoft\\Windows NT\\CurrentVersion\\OEM") == 0;
}
static LSTATUS WINAPI hook_RegOpenKeyW(HKEY root, LPCWSTR sub, PHKEY out) {
    if (root == (HKEY)&g_oemKey) return ERROR_FILE_NOT_FOUND;
    if (root == HKEY_LOCAL_MACHINE && is_oem_path(sub) && out) {
        *out = (HKEY)&g_oemKey;
        return ERROR_SUCCESS;
    }
    return RegOpenKeyW(root, sub, out);
}
static LSTATUS WINAPI hook_RegOpenKeyExW(HKEY root, LPCWSTR sub, DWORD options, REGSAM sam, PHKEY out) {
    if (root == (HKEY)&g_oemKey) return ERROR_FILE_NOT_FOUND;
    if (root == HKEY_LOCAL_MACHINE && is_oem_path(sub) && out) {
        *out = (HKEY)&g_oemKey;
        return ERROR_SUCCESS;
    }
    return RegOpenKeyExW(root, sub, options, sam, out);
}
static LSTATUS WINAPI hook_RegQueryValueExW(HKEY key, LPCWSTR name, LPDWORD reserved, LPDWORD type, LPBYTE data, LPDWORD size) {
    if (key != (HKEY)&g_oemKey) return RegQueryValueExW(key, name, reserved, type, data, size);
    if (!name || _wcsicmp(name, L"ConsoleMode") != 0) return ERROR_FILE_NOT_FOUND;
    if (data && !size) return ERROR_INVALID_PARAMETER;
    const DWORD mode = lh::console_is_series_s() ? 0x60 : 0x64;
    static volatile LONG told = 0;
    if (InterlockedIncrement(&told) <= 4)
        lh::log("console: the game asked which console it runs on -> %s (ConsoleMode 0x%lx; LH_CONSOLE=X for Series X)",
                mode == 0x60 ? "Xbox Series S" : "Xbox Series X", mode);
    if (type) *type = REG_DWORD;
    if (!size) return ERROR_SUCCESS;
    const DWORD room = *size;
    *size = sizeof(DWORD);
    if (!data) return ERROR_SUCCESS;
    if (room < sizeof(DWORD)) return ERROR_MORE_DATA;
    memcpy(data, &mode, sizeof(mode));
    return ERROR_SUCCESS;
}
static LSTATUS WINAPI hook_RegCloseKey(HKEY key) {
    if (key == (HKEY)&g_oemKey) return ERROR_SUCCESS;
    return RegCloseKey(key);
}

// Point the game's imported memory, library-loading and file functions at our hooks.
static void patch_game_imports() {
    struct Hook { const char* name; void* fn; };
    const Hook hooks[] = {
        {"VirtualAlloc", (void*)hook_VirtualAlloc},
        {"VirtualFree", (void*)hook_VirtualFree},
        {"LoadLibraryExW", (void*)hook_LoadLibraryExW},
        {"CreateFileW", (void*)hook_CreateFileW},
        {"FindFirstFileW", (void*)hook_FindFirstFileW},
        {"GetFileAttributesW", (void*)hook_GetFileAttributesW},
        {"GetFileAttributesA", (void*)hook_GetFileAttributesA},
        {"GetFileAttributesExW", (void*)hook_GetFileAttributesExW},
        {"CreateDirectoryW", (void*)hook_CreateDirectoryW},
        {"RemoveDirectoryW", (void*)hook_RemoveDirectoryW},
        {"DeleteFileW", (void*)hook_DeleteFileW},
        {"SetFileAttributesW", (void*)hook_SetFileAttributesW},
        {"MoveFileExW", (void*)hook_MoveFileExW},
        {"GetDiskFreeSpaceExW", (void*)hook_GetDiskFreeSpaceExW},
        {"_wstat64", (void*)hook_wstat64},
        {"remove", (void*)hook_remove},
        {"CreateWindowExA", (void*)hook_CreateWindowExA},
        {"ShowWindow", (void*)hook_ShowWindow},
        {"RegOpenKeyW", (void*)hook_RegOpenKeyW},
        {"RegOpenKeyExW", (void*)hook_RegOpenKeyExW},
        {"RegQueryValueExW", (void*)hook_RegQueryValueExW},
        {"RegCloseKey", (void*)hook_RegCloseKey},
    };
    auto mod = (uint8_t*)GetModuleHandleW(nullptr);
    auto dos = (IMAGE_DOS_HEADER*)mod;
    auto nt = (IMAGE_NT_HEADERS64*)(mod + dos->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return;
    int patched = 0;
    for (auto d = (IMAGE_IMPORT_DESCRIPTOR*)(mod + dir.VirtualAddress); d->Name; d++) {
        const char* dll = (const char*)(mod + d->Name);
        if (_strnicmp(dll, "api-ms-win-core-", 16) != 0 && _stricmp(dll, "kernel32.dll") != 0 &&
            _stricmp(dll, "api-ms-win-crt-filesystem-l1-1-0.dll") != 0 &&
            _strnicmp(dll, "ext-ms-win-rtcore-ntuser-window-", 32) != 0 && _stricmp(dll, "user32.dll") != 0 &&
            _stricmp(dll, "advapi32.dll") != 0)
            continue;
        auto names = (IMAGE_THUNK_DATA64*)(mod + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        auto iat = (IMAGE_THUNK_DATA64*)(mod + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            const char* fn = (const char*)((IMAGE_IMPORT_BY_NAME*)(mod + names->u1.AddressOfData))->Name;
            for (const Hook& h : hooks) {
                if (strcmp(fn, h.name) != 0) continue;
                DWORD old;
                if (VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) {
                    iat->u1.Function = (ULONGLONG)h.fn;
                    VirtualProtect(&iat->u1.Function, sizeof(void*), old, &old);
                    lh::log("xmem: redirected %s!%s", dll, fn);
                    patched++;
                }
            }
        }
    }
    lh::log("xmem: %d imports redirected", patched);
}

// ---- where the game's threads are (diagnostic) -----------------------------------------------
// The game can sit on one screen for minutes with the same three draws a frame. To see what it
// waits for, every thread's stack is sampled at 90 s and 150 s in, then every 5 minutes up to 8
// samples in all - a run stuck on a loading screen 20 minutes in was sampled only early
// (LH_THREAD_SAMPLES=0 turns it off): the instruction pointers are captured while the thread is suspended (no logging, no
// allocation then, so a suspended lock holder cannot block us), and written out afterwards.
DWORD WINAPI thread_sampler(LPVOID) {
    constexpr int kRounds = 8;
    for (int round = 0; round < kRounds; round++) {
        Sleep(round == 0 ? 90000 : round == 1 ? 60000 : 300000);
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) return 0;
        struct Sample {
            DWORD tid;
            int n;
            DWORD64 rip[12];
        };
        static Sample samples[512];
        int count = 0;
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        for (BOOL ok = Thread32First(snap, &te); ok && count < 512; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
            HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
            if (!t) continue;
            if (SuspendThread(t) != (DWORD)-1) {
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_FULL;
                Sample& sm = samples[count];
                sm.tid = te.th32ThreadID;
                sm.n = 0;
                if (GetThreadContext(t, &ctx)) {
                    for (; sm.n < 12 && ctx.Rip; sm.n++) {
                        sm.rip[sm.n] = ctx.Rip;
                        DWORD64 image = 0;
                        PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(ctx.Rip, &image, nullptr);
                        if (!fe) {
                            if (!ctx.Rsp || IsBadReadPtr((void*)ctx.Rsp, 8)) break;
                            ctx.Rip = *(DWORD64*)ctx.Rsp;
                            ctx.Rsp += 8;
                        } else {
                            void* hd = nullptr;
                            DWORD64 est = 0;
                            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, fe, &ctx, &hd, &est, nullptr);
                        }
                    }
                    count++;
                }
                ResumeThread(t);
            }
            CloseHandle(t);
        }
        CloseHandle(snap);
        lh::log("threads: sample %d of %d - %d threads", round + 1, kRounds, count);
        for (int i = 0; i < count; i++) {
            lh::log("  thread %lu:", samples[i].tid);
            for (int k = 0; k < samples[i].n; k++) {
                char where[300];
                lh::describe_address((void*)samples[i].rip[k], where, sizeof(where));
                lh::log("    #%02d %s", k, where);
            }
        }
    }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        // xmem.dll is always loaded by the game, so it hosts process-wide crash reporting.
        lh::install_crash_reporting();
        // The exe uses AMD Zen 2-only instructions (CLZERO, INSERTQ, MONITORX/MWAITX).
        lh::install_cpu_compat();
        // Diagnostic hooks on a few game functions (see gameprobe.h for the current question).
        lh::install_game_probes();
        // Who writes the frame allocator's fence-object field (the in-world crash; fieldwatch.h).
        lh::install_field_watch();
        HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
        pVirtualAlloc2 = (VirtualAlloc2Fn)GetProcAddress(kb, "VirtualAlloc2");
        pMapViewOfFile3 = (MapViewOfFile3Fn)GetProcAddress(kb, "MapViewOfFile3");
        pUnmapViewOfFile2 = (UnmapViewOfFile2Fn)GetProcAddress(kb, "UnmapViewOfFile2");
        if (!pVirtualAlloc2 || !pMapViewOfFile3 || !pUnmapViewOfFile2) {
            MessageBoxA(nullptr, "Lockhart needs Windows 10 version 1803 or newer.", "Lockhart", MB_ICONERROR);
            return FALSE;
        }
        patch_game_imports();
        char v[8] = {};
        if (!(GetEnvironmentVariableA("LH_THREAD_SAMPLES", v, sizeof(v)) && v[0] == '0'))
            if (HANDLE h = CreateThread(nullptr, 0, thread_sampler, nullptr, 0, nullptr)) CloseHandle(h);
    } else if (reason == DLL_PROCESS_DETACH) {
        lh::log("xmem: peak physical memory %llu MB", (unsigned long long)(g_physPeak >> 20));
    }
    return TRUE;
}
