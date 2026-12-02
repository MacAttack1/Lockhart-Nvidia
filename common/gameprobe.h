// gameprobe.h - diagnostic hooks on a few game functions (game 1.0.2.1 only).
// install_game_probes() runs once from xmem.dll's DllMain, before any game code. Each probe
// replaces the first instructions of a game function with a jump to a logging wrapper; the
// wrapper calls the original through a trampoline (the copied instructions + a jump back) and
// logs only when the result is a failure. Sites are verified byte-for-byte first and left
// alone if they differ (another build).
//
// Current question: why shader programs come back null (crash at game+0xb5a5f8).
//   game+0x1d65750  build a program from up to 5 shaders (null when the program's check fails)
//   game+0x2476e20  check a program: find its root signature (false on failure)
//   game+0x0fa09f0  make the root signature from a shader container's PRIV part (HRESULT)
// The last run showed the containers are not DXBC at all (bytes like 2a 18 19 18 ...): the
// shader bytecode pointers point into the effect file's bytes in memory, so also log where
// effects are opened and loaded from:
//   game+0x247b530  open an effect by name object (sscanf "%p" of the in-memory file)
//   game+0x247b6c0  load an effect (stream, file bytes in memory)
#pragma once
#include "lhlog.h"
#include "cpucompat.h"
#include "crashlog.h"
#include <cstdint>
#include <cstring>

extern "C" void WINAPI lh_LockhartAliases(const void* va);  // xmem.cpp

namespace lh {

namespace gameprobe_detail {

inline uint8_t* g_image = nullptr;
inline void* g_buildTramp = nullptr;
inline void* g_checkTramp = nullptr;
inline void* g_rootTramp = nullptr;
inline void* g_openTramp = nullptr;
inline void* g_loadTramp = nullptr;
inline void* g_readTramp = nullptr;
inline thread_local int t_inLoad = 0;
inline void* g_blobTramp = nullptr;
inline void* g_stageTramp[5] = {};

// Write watch: the bytes a stage loader just read (e7 dc ... compressed shader) are found
// replaced a few ms later. Make their pages read-only; every write to them faults here, gets
// logged (writer address + game return addresses on the stack), is let through by opening the
// page for one instruction (trap flag), and the page is closed again.
constexpr int kWatchPages = 16;
inline volatile uint64_t g_watch[kWatchPages] = {};
inline volatile LONG g_watchCount = 0;
inline thread_local uint64_t t_reprotect = 0;

inline bool watched(uint64_t page) {
    for (int i = 0; i < kWatchPages; i++)
        if (g_watch[i] == page) return true;
    return false;
}
inline void watch_range(uint64_t at, size_t n) {
    for (uint64_t page = at & ~0xfffull; page < at + n; page += 0x1000) {
        if (watched(page)) continue;
        const LONG k = InterlockedIncrement(&g_watchCount) - 1;
        if (k >= kWatchPages) return;
        g_watch[k] = page;
        DWORD old;
        VirtualProtect((void*)page, 0x1000, PAGE_READONLY, &old);
        log("probe: watching writes to page %016llx (shader bytes just loaded there)", (unsigned long long)page);
    }
}
inline LONG CALLBACK watch_handler(EXCEPTION_POINTERS* ep) {
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    CONTEXT* c = ep->ContextRecord;
    if (code == EXCEPTION_SINGLE_STEP && t_reprotect) {
        DWORD old;
        VirtualProtect((void*)t_reprotect, 0x1000, PAGE_READONLY, &old);
        t_reprotect = 0;
        c->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code != EXCEPTION_ACCESS_VIOLATION || ep->ExceptionRecord->NumberParameters < 2 ||
        ep->ExceptionRecord->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    const uint64_t addr = ep->ExceptionRecord->ExceptionInformation[1], page = addr & ~0xfffull;
    if (!watched(page)) return EXCEPTION_CONTINUE_SEARCH;
    // One line per (writer, page): the loader's own memcpy fills many lines otherwise.
    static volatile uint64_t seen[256] = {};
    static volatile LONG nseen = 0;
    const uint64_t key = c->Rip ^ (page << 4);
    bool fresh = true;
    for (LONG i = 0; i < nseen && i < 256; i++)
        if (seen[i] == key) { fresh = false; break; }
    if (fresh) {
        const LONG slot = InterlockedIncrement(&nseen) - 1;
        if (slot < 256) seen[slot] = key;
    }
    static volatile LONG n = 0;
    if (fresh && InterlockedIncrement(&n) <= 80) {
        char where[300];
        describe_address((const void*)c->Rip, where, sizeof(where));
        char callers[200] = "";
        size_t k = 0;
        const uint64_t lo = (uint64_t)g_image, hi = lo + 0xa000000;
        int found = 0;
        for (int i = 0; i < 64 && found < 4; i++) {
            const uint64_t v = read_u64(c->Rsp + 8 * i);
            if (v > lo + 0x1000 && v < hi) {
                k += snprintf(callers + k, sizeof(callers) - k, " game+0x%llx", (unsigned long long)(v - lo));
                found++;
            }
        }
        log("probe: write to watched %016llx (thread %lu) at %s; game addresses on stack:%s", (unsigned long long)addr,
            GetCurrentThreadId(), where, callers);
    }
    DWORD old;
    VirtualProtect((void*)page, 0x1000, PAGE_READWRITE, &old);
    t_reprotect = page;
    c->EFlags |= 0x100u;
    return EXCEPTION_CONTINUE_EXECUTION;
}
// TLS slot that is non-zero while the game reads a shader's bytes lazily (game+0x86f8e0); other
// DLLs (DirectStorage) find the slot number in the LH_PROBE_TLS environment variable.
inline DWORD g_lazyTls = TLS_OUT_OF_INDEXES;

// One line per shader object: pointer, hash (+0x18), bytecode (+0x8) and its first 4 bytes.
inline void describe_shader(const char* name, uint64_t s) {
    if (!s) return;
    const uint64_t code = read_u64(s + 0x8);
    uint32_t head = 0;
    SIZE_T got = 0;
    if (code) ReadProcessMemory(GetCurrentProcess(), (const void*)code, &head, 4, &got);
    log("      %s %016llx: hash %016llx, flags %016llx, bytecode %016llx (starts %08x), size %u", name,
        (unsigned long long)s, (unsigned long long)read_u64(s + 0x18), (unsigned long long)read_u64(s + 0x50),
        (unsigned long long)code, head, (unsigned)(read_u64(s + 0x20) & 0xffffffff));
}

typedef void* (*BuildFn)(void*, void*, void*, void*, void*, void*, void*);
inline void* build_hook(void* a, void* b, void* c, void* d, void* e, void* f, void* g) {
    static volatile LONG calls = 0, nulls = 0;
    void* r = ((BuildFn)g_buildTramp)(a, b, c, d, e, f, g);
    const LONG n = InterlockedIncrement(&calls);
    if (!r) {
        const LONG k = InterlockedIncrement(&nulls);
        if (k <= 6) {
            char where[300];
            describe_address(_ReturnAddress(), where, sizeof(where));
            log("probe: program build #%ld returned null (null #%ld, called from %s)", n, k, where);
            const char* names[] = {"shader1", "shader2", "shader3", "shader4", "shader5"};
            void* s[] = {a, b, c, d, e};
            for (int i = 0; i < 5; i++) {
                describe_shader(names[i], (uint64_t)s[i]);
                const uint64_t code = s[i] ? read_u64((uint64_t)s[i] + 8) : 0;
                MEMORY_BASIC_INFORMATION mbi = {};
                if (code && VirtualQuery((const void*)code, &mbi, sizeof(mbi)))
                    log("        its page: protect 0x%lx, type 0x%lx, state 0x%lx, region %p + 0x%zx (allocation %p)%s",
                        (unsigned long)mbi.Protect, (unsigned long)mbi.Type, (unsigned long)mbi.State, mbi.BaseAddress,
                        (size_t)mbi.RegionSize, mbi.AllocationBase,
                        watched(code & ~0xfffull) ? " - watched page" : "");
                if (code) lh_LockhartAliases((const void*)code);
            }
            log("      extra args %p %p", f, g);
        }
    } else if (n <= 3) {
        log("probe: program build #%ld -> %p (ok)", n, r);
    }
    return r;
}

typedef unsigned char (*CheckFn)(void*);
inline unsigned char check_hook(void* program) {
    static volatile LONG fails = 0;
    const unsigned char ok = ((CheckFn)g_checkTramp)(program);
    if (!ok && InterlockedIncrement(&fails) <= 3) {
        const uint64_t p = (uint64_t)program;
        log("probe: program check failed for %016llx (root signature at +0x80: %016llx)", (unsigned long long)p,
            (unsigned long long)read_u64(p + 0x80));
        dump_memory("program", p, 0x90);
    }
    return ok;
}

typedef HRESULT (*RootFn)(int, const void*, void*);
inline HRESULT root_hook(int node, const void* blob, void* out) {
    static volatile LONG calls = 0, fails = 0;
    const HRESULT hr = ((RootFn)g_rootTramp)(node, blob, out);
    const LONG n = InterlockedIncrement(&calls);
    if (FAILED(hr) && InterlockedIncrement(&fails) <= 4) {
        log("probe: root signature from shader container #%ld failed 0x%08lX (node %d, container %p)", n,
            (unsigned long)hr, node, blob);
        dump_memory("container", (uint64_t)blob, 0x40);
        // List the parts (fourcc, offset, size) and show the start of PRIV.
        uint32_t hdr[8] = {};
        SIZE_T got = 0;
        if (blob && ReadProcessMemory(GetCurrentProcess(), blob, hdr, 32, &got) && got == 32 && hdr[7] < 64) {
            for (uint32_t i = 0; i < hdr[7]; i++) {
                uint32_t off = 0, part[2] = {};
                ReadProcessMemory(GetCurrentProcess(), (const uint8_t*)blob + 32 + 4 * i, &off, 4, &got);
                ReadProcessMemory(GetCurrentProcess(), (const uint8_t*)blob + off, part, 8, &got);
                char cc[5] = {(char)part[0], (char)(part[0] >> 8), (char)(part[0] >> 16), (char)(part[0] >> 24), 0};
                log("      part %u: '%s' at +0x%x, %u bytes", i, cc, off, part[1]);
                if (part[0] == 0x56495250) dump_memory("PRIV", (uint64_t)blob + off, 0x40);
            }
        }
    } else if (n <= 3) {
        log("probe: root signature from shader container #%ld -> 0x%08lX", n, (unsigned long)hr);
    }
    return hr;
}

// Printable copy of up to n bytes at p (non-printable bytes become '.').
inline void printable(uint64_t p, size_t n, char* out) {
    uint8_t b[128] = {};
    SIZE_T got = 0;
    if (n > sizeof(b)) n = sizeof(b);
    if (!p || !ReadProcessMemory(GetCurrentProcess(), (const void*)p, b, n, &got)) got = 0;
    for (size_t i = 0; i < got; i++) out[i] = b[i] >= 32 && b[i] < 127 ? (char)b[i] : '.';
    out[got] = 0;
}

// game+0x247b530: open an effect by name object (text at +8 holds "%p" of the file in memory).
typedef void* (*OpenFn)(void*, unsigned);
inline void* open_hook(void* name, unsigned flag) {
    static volatile LONG n = 0;
    void* r = ((OpenFn)g_openTramp)(name, flag);
    if (InterlockedIncrement(&n) <= 40) {
        char text[129];
        printable((uint64_t)name, 96, text);
        log("probe: effect open (flag %u) -> %p, name object: %s", flag, r, text);
    }
    return r;
}

// game+0x247b6c0: load an effect from a stream; r8 = the file's bytes in memory (or null).
typedef unsigned char (*LoadFn)(void*, void*, void*, unsigned, void*, void*);
inline unsigned char load_hook(void* effect, void* stream, void* base, unsigned size, void* a5, void* a6) {
    static volatile LONG n = 0;
    const LONG k = InterlockedIncrement(&n);
    if (k <= 40) {
        log("probe: effect load #%ld: effect %p, stream %p, file bytes in memory %p, value %u, extra %p %p", k, effect,
            stream, base, size, a5, a6);
        dump_memory("stream", (uint64_t)stream, 0x40);
        if (base) dump_memory("file bytes", (uint64_t)base, 0x40);
        // The stream holds the whole file in its buffer (+0x10 pointer, +0x24 bytes in it).
        // Count compressed-shader headers (e7 dc 0d 00) in it.
        const uint64_t buf = read_u64((uint64_t)stream + 0x10);
        const uint32_t fill = (uint32_t)(read_u64((uint64_t)stream + 0x24) & 0xffffffff);
        if (buf && fill && fill < (64u << 20)) {
            const uint8_t* b = (const uint8_t*)buf;
            uint32_t count = 0, first = 0xffffffff;
            if (!IsBadReadPtr(b, fill))
                for (uint32_t i = 0; i + 4 <= fill; i++)
                    if (b[i] == 0xe7 && b[i + 1] == 0xdc && b[i + 2] == 0x0d && b[i + 3] == 0x00) {
                        if (first == 0xffffffff) first = i;
                        count++;
                    }
            log("  stream buffer %016llx, %u bytes: %u compressed-shader headers (first at +0x%x)",
                (unsigned long long)buf, fill, count, first);
        }
    }
    t_inLoad++;
    const unsigned char ok = ((LoadFn)g_loadTramp)(effect, stream, base, size, a5, a6);
    t_inLoad--;
    if (k <= 40) log("probe: effect load #%ld -> %u", k, ok);
    return ok;
}

// game+0x51d2260: read from a stream (rcx stream, rdx dest, r8d size) -> bytes read.
// Only while an effect loads, only reads of at least 64 bytes: show what the stream holds there.
typedef int (*ReadFn)(void*, void*, int);
inline int read_hook(void* stream, void* dest, int size) {
    if (t_inLoad && size >= 64) {
        static volatile LONG n = 0;
        if (InterlockedIncrement(&n) <= 40) {
            const uint64_t st = (uint64_t)stream;
            const uint64_t buf = read_u64(st + 0x10), cur = read_u64(st + 0x20);
            const uint32_t cursor = (uint32_t)(cur & 0xffffffff), fill = (uint32_t)(cur >> 32);
            uint8_t b[16] = {};
            SIZE_T got = 0;
            if (buf) ReadProcessMemory(GetCurrentProcess(), (const void*)(buf + cursor), b, 16, &got);
            log("probe: effect stream read %d bytes at +0x%x (buffer holds %u, file pos %llx): "
                "%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
                size, cursor, fill, (unsigned long long)read_u64(st + 0x18), b[0], b[1], b[2], b[3], b[4], b[5], b[6],
                b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
        }
    }
    return ((ReadFn)g_readTramp)(stream, dest, size);
}

// game+0x86f8e0: get a shader's bytecode (rcx out {ptr,size}, rdx shader, r8 out ptr, r9b variant).
// When the shader has no bytes yet, the game reads them through the file device the effect came
// from: device [+0x38], handle [+0x30], position [+0x40].
typedef void* (*BlobFn)(void*, void*, void*, unsigned char);
inline void* blob_hook(void* out, void* shader, void* out2, unsigned char variant) {
    const uint64_t s = (uint64_t)shader;
    const bool lazy = s && !read_u64(s + 8 + 8 * (variant ? 1 : 0));
    if (lazy && g_lazyTls != TLS_OUT_OF_INDEXES) TlsSetValue(g_lazyTls, (void*)1);
    void* r = ((BlobFn)g_blobTramp)(out, shader, out2, variant);
    if (lazy && g_lazyTls != TLS_OUT_OF_INDEXES) TlsSetValue(g_lazyTls, nullptr);
    static volatile LONG n = 0;
    if (lazy && InterlockedIncrement(&n) <= 8) {
        const uint64_t dev = read_u64(s + 0x38), vt = read_u64(dev), game = (uint64_t)g_image;
        const uint64_t got = read_u64((uint64_t)out);
        uint8_t b[8] = {};
        SIZE_T rd = 0;
        if (got) ReadProcessMemory(GetCurrentProcess(), (const void*)got, b, 8, &rd);
        log("probe: shader %016llx read lazily: device %016llx (vtable game+0x%llx), handle %016llx, position 0x%llx, "
            "size %u -> %016llx: %02x%02x%02x%02x %02x%02x%02x%02x",
            (unsigned long long)s, (unsigned long long)dev, (unsigned long long)(vt > game ? vt - game : vt),
            (unsigned long long)read_u64(s + 0x30), (unsigned long long)read_u64(s + 0x40),
            (unsigned)(read_u64(s + 0x20) & 0xffffffff), (unsigned long long)got, b[0], b[1], b[2], b[3], b[4], b[5],
            b[6], b[7]);
    }
    return r;
}

// Effect stage loaders (game+0x247f590 compute, 0x247d710, 0x247e850, 0x247dfb0, 0x247ef00,
// 0x247cfb0): (stream, file bytes in memory, blob size, flag, flag2) -> shader object. Show
// where each shader's bytecode pointer (+0x8) ends up.
typedef void* (*StageFn)(void*, void*, unsigned, unsigned char, unsigned char, void*);
template <int I>
inline void* stage_hook(void* stream, void* base, unsigned size, unsigned char flag, unsigned char flag2, void* a6) {
    static const char* names[] = {"0x247d710", "0x247e850", "0x247dfb0", "0x247ef00", "0x247cfb0"};
    const uint64_t st = (uint64_t)stream;
    const uint32_t cursor = (uint32_t)(read_u64(st + 0x20) & 0xffffffff);
    void* r = ((StageFn)g_stageTramp[I])(stream, base, size, flag, flag2, a6);
    if (r && !base) {  // bytes read from the stream into a new buffer: watch it
        const uint64_t code = read_u64((uint64_t)r + 8);
        if (code) watch_range(code, size);
    }
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 30) {
        const uint64_t sh = (uint64_t)r, code = read_u64(sh + 8);
        uint32_t head = 0;
        SIZE_T got = 0;
        if (code) ReadProcessMemory(GetCurrentProcess(), (const void*)code, &head, 4, &got);
        log("probe: stage loader %s(cursor +0x%x, memory %p, size %u, flags %u/%u) -> shader %016llx: hash %016llx, "
            "bytecode %016llx (starts %08x), size %u, device %016llx handle %016llx position 0x%llx",
            names[I], cursor, base, size, flag, flag2, (unsigned long long)sh, (unsigned long long)read_u64(sh + 0x18),
            (unsigned long long)code, head, (unsigned)(read_u64(sh + 0x20) & 0xffffffff),
            (unsigned long long)read_u64(sh + 0x38), (unsigned long long)read_u64(sh + 0x30),
            (unsigned long long)read_u64(sh + 0x40));
    }
    return r;
}

// Hook the function at rva whose first `len` bytes must equal `expect` (whole instructions,
// position independent). Returns the trampoline (call it to run the original) or null.
inline void* hook(uint8_t*& sp, uint32_t rva, const uint8_t* expect, size_t len, void* wrapper, const char* name) {
    uint8_t* site = g_image + rva;
    if (memcmp(site, expect, len) != 0) {
        log("gameprobe: %s at game+0x%x does not match this build - not hooked", name, rva);
        return nullptr;
    }
    // Trampoline: the original instructions, then jmp back.
    uint8_t* tramp = sp;
    cpucompat::Emitter e{sp};
    e.bs(site, len);
    if (!e.jmp(site + len)) return nullptr;
    // Entry: jmp [rip+0] -> wrapper (the wrapper lives in our DLL, maybe far away).
    uint8_t* entry = e.p;
    e.b(0xFF); e.b(0x25); e.u32(0); e.u64((uint64_t)wrapper);
    sp = (uint8_t*)(((uintptr_t)e.p + 15) & ~(uintptr_t)15);
    cpucompat_detail::CodeWriter w(site, len);
    if (!w.ok || !cpucompat::write_jump(site, len, entry)) {
        log("gameprobe: %s at game+0x%x could not be patched", name, rva);
        return nullptr;
    }
    log("gameprobe: %s hooked at game+0x%x", name, rva);
    return tramp;
}

}  // namespace gameprobe_detail

inline void install_game_probes() {
    using namespace gameprobe_detail;
    static volatile LONG once = 0;
    if (InterlockedExchange(&once, 1)) return;
    // Off by default since the shader-corruption hunt is over (the cause was xmem's PFN
    // numbering); set LH_GAME_PROBES=1 to bring the hooks back.
    char on[8] = {};
    if (!GetEnvironmentVariableA("LH_GAME_PROBES", on, sizeof(on)) || on[0] != '1') return;
    g_image = (uint8_t*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS64*)(g_image + ((IMAGE_DOS_HEADER*)g_image)->e_lfanew);
    const size_t imageSize = nt->OptionalHeader.SizeOfImage;
    if (imageSize < 0x2480000) return;
    uint8_t* stubs = cpucompat_detail::alloc_near(g_image, imageSize, 0x1000);
    if (!stubs) {
        log("gameprobe: no memory near the exe for stubs - probes off");
        return;
    }
    uint8_t* sp = stubs;
    // push r15; push r14; push r13; push r12; push rsi
    static const uint8_t build[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56};
    // push r15; push r14; push r12; push rsi; push rdi; push rbx
    static const uint8_t check[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57, 0x53};
    g_buildTramp = hook(sp, 0x1d65750, build, sizeof(build), (void*)&build_hook, "program build");
    g_checkTramp = hook(sp, 0x2476e20, check, sizeof(check), (void*)&check_hook, "program check");
    g_rootTramp = hook(sp, 0x0fa09f0, build, sizeof(build), (void*)&root_hook, "root signature from container");
    // push r15; push r14; push rsi; push rdi; push rbp
    static const uint8_t open[] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55};
    // push rbp; push r15; push r14; push r13; push r12
    static const uint8_t load[] = {0x55, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54};
    g_openTramp = hook(sp, 0x247b530, open, sizeof(open), (void*)&open_hook, "effect open");
    g_loadTramp = hook(sp, 0x247b6c0, load, sizeof(load), (void*)&load_hook, "effect load");
    AddVectoredExceptionHandler(1, watch_handler);
    g_lazyTls = TlsAlloc();
    if (g_lazyTls != TLS_OUT_OF_INDEXES) {
        char num[16];
        snprintf(num, sizeof(num), "%lu", (unsigned long)g_lazyTls);
        SetEnvironmentVariableA("LH_PROBE_TLS", num);
    }
    // push r15; push r14; push rsi; push rdi; push rbp
    static const uint8_t blob[] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55};
    g_blobTramp = hook(sp, 0x086f8e0, blob, sizeof(blob), (void*)&blob_hook, "shader bytes");
    {
        static const uint32_t rvas[] = {0x247d710, 0x247e850, 0x247dfb0, 0x247ef00, 0x247cfb0};
        void* wrappers[] = {(void*)&stage_hook<0>, (void*)&stage_hook<1>, (void*)&stage_hook<2>, (void*)&stage_hook<3>,
                            (void*)&stage_hook<4>};
        for (int i = 0; i < 5; i++) g_stageTramp[i] = hook(sp, rvas[i], build, sizeof(build), wrappers[i], "stage loader");
    }
    // push rsi; push rdi; push rbp; push rbx; sub rsp, 0x28
    static const uint8_t rd[] = {0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xec, 0x28};
    g_readTramp = hook(sp, 0x51d2260, rd, sizeof(rd), (void*)&read_hook, "stream read");
    DWORD old;
    VirtualProtect(stubs, 0x1000, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), stubs, 0x1000);
}

}  // namespace lh
