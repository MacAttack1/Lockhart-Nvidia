// cpucompat.h - run the game's AMD-only (Zen 2) instructions on Intel CPUs.
// See cpucompat_core.h for the instruction list and the rewrite logic.
// install_cpu_compat() runs once from xmem.dll's DllMain, before any game code:
//   1. If the CPU lacks CLZERO / SSE4a / MONITORX, every known site in the 1.0.2.1 exe is
//      rewritten (sites are verified byte-for-byte first; anything that does not match is
//      left alone).
//   2. A first-chance exception handler emulates any remaining site one instruction at a time,
//      so a different build still runs (just slower), and logs where it happened.
#pragma once
#include "lhlog.h"
#include "cpucompat_core.h"
#include "crashlog.h"
#include <intrin.h>
#include <initializer_list>

namespace lh {

namespace cpucompat_detail {

struct Features { bool clzero, sse4a, monitorx; };

inline Features cpu_features() {
    int r[4];
    __cpuid(r, 0x80000000);
    const unsigned maxExt = (unsigned)r[0];
    Features f{};
    if (maxExt >= 0x80000001) {
        __cpuid(r, 0x80000001);
        f.sse4a = (r[2] >> 6) & 1;
        f.monitorx = (r[2] >> 29) & 1;
    }
    if (maxExt >= 0x80000008) {
        __cpuid(r, 0x80000008);
        f.clzero = r[1] & 1;
    }
    return f;
}

// RVAs found by disassembling game_scarlett_master.exe 1.0.2.1 (build stamp 0x6AF783D4).
constexpr uint32_t kClzeroSites[] = {0x4e8aa70, 0x4e8aa90, 0x4e8aab0, 0x4e8aad0, 0x4e8aaf0,
                                     0x4e8ab2d, 0x4e8ab53, 0x4e8ab72, 0x4e8ab91, 0x4e8abb4};
constexpr uint32_t kInsertqSites[] = {0x027c8f2, 0x027e9f1, 0x02e7ff1, 0x07f1ac9, 0x07f1b29, 0x07f1b38, 0x07f1b44,
                                      0x0f75fb3, 0x0f762b7, 0x0f765b5, 0x0f768b0, 0x269dcb2, 0x32bc150, 0x43d440e,
                                      0x43d491b, 0x455bac7, 0x5084782, 0x546d4a2, 0x55b1811};
constexpr uint32_t kMonitorxSites[] = {0x4fb0bd7, 0x4fb0d21};
constexpr uint32_t kMwaitxSites[] = {0x4fb0c00, 0x4fb0d52};

// Executable memory within +-2 GB of the exe, for the stubs.
inline uint8_t* alloc_near(uint8_t* image, size_t imageSize, size_t bytes) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity;
    const uintptr_t lo = (uintptr_t)image, hi = (uintptr_t)image + imageSize;
    for (uintptr_t step = gran; step < (1ull << 30); step += gran) {
        for (uintptr_t a : {(hi + step) & ~(gran - 1), lo > step ? (lo - step) & ~(gran - 1) : 0}) {
            if (!a) continue;
            if (void* p = VirtualAlloc((void*)a, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE))
                return (uint8_t*)p;
        }
    }
    return nullptr;
}

struct CodeWriter {
    uint8_t* at;
    size_t n;
    DWORD old = 0;
    bool ok;
    CodeWriter(uint8_t* a, size_t len) : at(a), n(len) { ok = VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old) != 0; }
    ~CodeWriter() {
        if (!ok) return;
        DWORD tmp;
        VirtualProtect(at, n, old, &tmp);
        FlushInstructionCache(GetCurrentProcess(), at, n);
    }
};

inline volatile LONG g_emulated = 0;

inline LONG CALLBACK emulate_handler(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    const uint8_t* ip = (const uint8_t*)c->Rip;
    if (IsBadReadPtr(ip, 8)) return EXCEPTION_CONTINUE_SEARCH;
    const char* what = nullptr;
    cpucompat::Insertq q;
    if (cpucompat::is_clzero(ip)) {
        memset((void*)(c->Rax & ~63ull), 0, 64);
        c->Rip += 3;
        what = "CLZERO";
    } else if (cpucompat::is_monitorx(ip)) {
        c->Rip += 3;
        what = "MONITORX";
    } else if (cpucompat::is_mwaitx(ip)) {
        YieldProcessor();
        c->Rip += 3;
        what = "MWAITX";
    } else if (cpucompat::decode_insertq(ip, &q)) {
        M128A* x = &c->Xmm0;
        x[q.dst].Low = cpucompat::insertq_value(x[q.dst].Low, x[q.src].Low, q.len, q.idx);
        c->Rip += q.size;
        what = "INSERTQ";
    }
    if (!what) return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedIncrement(&g_emulated) <= 20) {
        char where[300];
        describe_address(ip, where, sizeof(where));
        log("cpucompat: emulated %s at %s (site not pre-patched; slow path)", what, where);
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

}  // namespace cpucompat_detail

inline void install_cpu_compat() {
    using namespace cpucompat_detail;
    namespace cc = lh::cpucompat;
    static volatile LONG once = 0;
    if (InterlockedExchange(&once, 1)) return;

    const Features f = cpu_features();
    log("cpucompat: CPU has CLZERO=%d SSE4a=%d MONITORX=%d", f.clzero, f.sse4a, f.monitorx);
    if (f.clzero && f.sse4a && f.monitorx) return;  // AMD Zen: the game's code runs as is

    // Registered after crash reporting with First=1, so it runs before the crash logger.
    AddVectoredExceptionHandler(1, emulate_handler);

    auto image = (uint8_t*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS64*)(image + ((IMAGE_DOS_HEADER*)image)->e_lfanew);
    const size_t imageSize = nt->OptionalHeader.SizeOfImage;
    auto in_image = [&](uint32_t rva, size_t n) { return rva + n <= imageSize; };

    uint8_t* stubs = alloc_near(image, imageSize, 0x10000);
    uint8_t* sp = stubs;
    int cl = 0, iq = 0, mx = 0, skipped = 0;

    if (!f.clzero && stubs) {
        for (uint32_t rva : kClzeroSites) {
            const uint8_t *s, *e;
            uint8_t* site = image + rva;
            if (!in_image(rva, 32) || !cc::find_clzero_loop(site, &s, &e)) { skipped++; continue; }
            size_t n = cc::build_clzero_stub(site, sp);
            CodeWriter w((uint8_t*)s, (size_t)(e - s));
            if (n && w.ok && cc::write_jump((uint8_t*)s, (size_t)(e - s), sp)) { sp += (n + 15) & ~15ull; cl++; }
            else skipped++;
        }
    }
    if (!f.sse4a && stubs) {
        for (uint32_t rva : kInsertqSites) {
            cc::Insertq q;
            uint8_t* site = image + rva;
            if (!in_image(rva, 8) || !cc::decode_insertq(site, &q)) { skipped++; continue; }
            size_t n = cc::build_insertq_stub(site, sp);
            CodeWriter w(site, (size_t)q.size);
            if (n && w.ok && cc::write_jump(site, (size_t)q.size, sp)) { sp += (n + 15) & ~15ull; iq++; }
            else skipped++;
        }
    }
    if (!f.monitorx) {
        for (uint32_t rva : kMonitorxSites) {
            uint8_t* site = image + rva;
            if (!in_image(rva, 3) || !cc::is_monitorx(site)) { skipped++; continue; }
            CodeWriter w(site, 3);
            if (w.ok) { site[0] = 0x0F; site[1] = 0x1F; site[2] = 0x00; mx++; }  // 3-byte nop
        }
        for (uint32_t rva : kMwaitxSites) {
            uint8_t* site = image + rva;
            if (!in_image(rva, 3) || !cc::is_mwaitx(site)) { skipped++; continue; }
            CodeWriter w(site, 3);
            if (w.ok) { site[0] = 0xF3; site[1] = 0x90; site[2] = 0x90; mx++; }  // pause; nop
        }
    }
    if (stubs) {
        DWORD old;
        VirtualProtect(stubs, 0x10000, PAGE_EXECUTE_READ, &old);
        FlushInstructionCache(GetCurrentProcess(), stubs, 0x10000);
    }
    log("cpucompat: rewrote %d CLZERO loops, %d INSERTQ, %d MONITORX/MWAITX for this Intel CPU (%d sites "
        "did not match and use the slow path)%s",
        cl, iq, mx, skipped, stubs ? "" : " - no stub memory near the exe!");
}

}  // namespace lh
