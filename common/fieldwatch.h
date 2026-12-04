// fieldwatch.h - who writes the frame allocator's fence-object field (game 1.0.2.1 only).
//
// The in-world crash at game+0x4e9b578: the frame allocator (game+0x4e9b480, `this` in rcx)
// writes a node {0, [this+8], [[this+8]+8]} at the end of each 64 KB chunk it hands out. On the
// 18:29 and 18:38 runs every bad node read {0, 0x900000000, 0x56}: the nodes were made while
// [this+8] held 0x900000000, so the field itself went bad (or `this` pointed somewhere else).
//
// Two parts, off by default since the 19:02 run (it saw only the game's own, valid writes and
// costs a trap per write); LH_FIELDWATCH=1 turns both on:
//   1. A hook on game+0x4e9b480 that keeps, per `this`, the last [this+8] seen; a change is
//      logged (first 40), and a value that is not a plausible object pointer is logged with the
//      calling code every time (first 20) - when and from where the field went bad.
//   2. CPU debug registers set to break on writes to [this+8] of the first four `this` seen
//      (every thread at the time, through a helper thread). A write traps after it is done: its
//      instruction, thread and stack are logged when the value it left is not plausible (all),
//      and the first 30 writes of any value. A field that goes bad with no trap was written by
//      something that is not a CPU instruction on a watched thread (the GPU, the kernel's I/O, or
//      a thread made after the registers were set) - also an answer.
#pragma once
#include "lhlog.h"
#include "cpucompat.h"
#include "crashlog.h"
#include <tlhelp32.h>
#include <cstdint>
#include <cstring>
#include <intrin.h>

namespace lh {
namespace fieldwatch_detail {

constexpr uint32_t kAllocRva = 0x4e9b480;
inline uint8_t* g_image = nullptr;
inline void* g_tramp = nullptr;

// An object the node can name: 8-byte aligned, readable, and its first word (the fence
// interface) readable too.
inline bool plausible(uint64_t v) {
    if (!v) return true;  // no object: the allocator writes no node (a legal state)
    if (v & 7) return false;
    const uint64_t first = read_u64(v);
    return first && !(first & 7) && read_u64(first) != 0;
}

struct Seen { uint64_t self, last; };
constexpr int kSeen = 64;
inline Seen g_seen[kSeen];
inline int g_seenCount = 0;
inline SRWLOCK g_lock = SRWLOCK_INIT;

// ---- debug registers
inline volatile uint64_t g_watchAt[4] = {};
inline volatile LONG g_watchCount = 0;
inline volatile LONG g_armedThreads = 0;

inline void set_registers(CONTEXT& c) {
    const LONG n = g_watchCount < 4 ? g_watchCount : 4;
    uint64_t dr7 = c.Dr7;
    for (LONG i = 0; i < n; i++) {
        (&c.Dr0)[i] = g_watchAt[i];
        dr7 &= ~((uint64_t)0xF << (16 + 4 * i));
        dr7 |= (uint64_t)1 << (2 * i);              // local enable
        dr7 |= (uint64_t)0x1 << (16 + 4 * i);       // break on data writes
        dr7 |= (uint64_t)0x2 << (18 + 4 * i);       // 8 bytes
    }
    c.Dr7 = dr7;
}
// Every thread of the process but this helper gets the registers.
inline DWORD WINAPI arm_threads(void*) {
    const DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te{sizeof(te)};
    LONG armed = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
        HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!t) continue;
        if (SuspendThread(t) != (DWORD)-1) {
            CONTEXT c{};
            c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(t, &c)) {
                set_registers(c);
                c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
                if (SetThreadContext(t, &c)) armed++;
            }
            ResumeThread(t);
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    InterlockedExchange(&g_armedThreads, armed);
    log("fieldwatch: write watch on %ld field(s) set in %ld threads", (long)g_watchCount, (long)armed);
    return 0;
}

inline void game_callers(uint64_t rsp, char* out, size_t n) {
    const uint64_t lo = (uint64_t)g_image, hi = lo + 0xa000000;
    size_t k = 0;
    out[0] = 0;
    for (int i = 0, found = 0; i < 96 && found < 6; i++) {
        const uint64_t v = read_u64(rsp + 8 * i);
        if (v > lo + 0x1000 && v < hi) {
            k += snprintf(out + k, n - k, " game+0x%llx", (unsigned long long)(v - lo));
            found++;
        }
    }
}

inline LONG CALLBACK dr_handler(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    const uint64_t hit = c->Dr6 & 0xF;
    if (!hit) return EXCEPTION_CONTINUE_SEARCH;  // a trap of someone else's (trap flag)
    for (int i = 0; i < 4; i++) {
        if (!(hit & (1ull << i))) continue;
        const uint64_t at = g_watchAt[i], now = read_u64(at);
        const bool bad = !plausible(now);
        static volatile LONG all = 0, bads = 0;
        const LONG k = InterlockedIncrement(&all);
        if ((bad && InterlockedIncrement(&bads) <= 40) || k <= 12) {
            char where[300], callers[200];
            describe_address((const void*)c->Rip, where, sizeof(where));
            game_callers(c->Rsp, callers, sizeof(callers));
            log("fieldwatch: write #%ld to field %016llx left 0x%llx%s - by the instruction before %s (thread %lu); game "
                "addresses on stack:%s",
                (long)k, (unsigned long long)at, (unsigned long long)now, bad ? " (NOT AN OBJECT)" : "", where,
                GetCurrentThreadId(), callers);
            if (bad) {
                log("  rax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx rsi=%016llx rdi=%016llx", c->Rax, c->Rbx, c->Rcx,
                    c->Rdx, c->Rsi, c->Rdi);
                log_stack(*c, 16);
            }
        }
    }
    c->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

// ---- the hook
typedef void* (*AllocFn)(void*, void*, void*);
inline void* alloc_hook(void* self, void* a, void* b) {
    const uint64_t field = (uint64_t)self + 8, v = read_u64(field);
    const bool good = plausible(v);
    bool changed = false, arm = false;
    uint64_t before = 0;
    AcquireSRWLockExclusive(&g_lock);
    int i = 0;
    while (i < g_seenCount && g_seen[i].self != (uint64_t)self) i++;
    if (i == g_seenCount && i < kSeen) {
        g_seen[g_seenCount++] = {(uint64_t)self, v};
        changed = true;
    } else if (i < g_seenCount && g_seen[i].last != v) {
        before = g_seen[i].last;
        g_seen[i].last = v;
        changed = true;
    }
    // Watched from the first time it holds an object (it starts out 0 and goes back to 0 between
    // frames: the 18:56 run never armed when only the first value counted).
    if (good && v && g_watchCount < 4) {
        bool have = false;
        for (LONG k = 0; k < g_watchCount; k++) have |= g_watchAt[k] == field;
        if (!have) {
            g_watchAt[g_watchCount] = field;
            InterlockedIncrement(&g_watchCount);
            arm = true;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    static volatile LONG changes = 0, bads = 0;
    if ((changed && InterlockedIncrement(&changes) <= 12) || (!good && InterlockedIncrement(&bads) <= 20)) {
        char callers[200];
        game_callers((uint64_t)_AddressOfReturnAddress(), callers, sizeof(callers));
        log("fieldwatch: allocator %p: [this+8] = 0x%llx%s (was 0x%llx)%s, thread %lu; game addresses on stack:%s", self,
            (unsigned long long)v, good ? "" : " NOT AN OBJECT", (unsigned long long)before,
            i < kSeen ? "" : " (table full)", GetCurrentThreadId(), callers);
        if (!good) dump_memory("allocator this-0x20", (uint64_t)self - 0x20, 0x60);
    }
    if (arm) {
        // Set from another thread (a thread cannot reliably set its own); this one waits.
        if (HANDLE t = CreateThread(nullptr, 0, arm_threads, nullptr, 0, nullptr)) {
            WaitForSingleObject(t, 5000);
            CloseHandle(t);
        }
    }
    return ((AllocFn)g_tramp)(self, a, b);
}

}  // namespace fieldwatch_detail

inline void install_field_watch() {
    using namespace fieldwatch_detail;
    static volatile LONG once = 0;
    if (InterlockedExchange(&once, 1)) return;
    char v[8] = {};
    if (!GetEnvironmentVariableA("LH_FIELDWATCH", v, sizeof(v)) || v[0] != '1') return;
    g_image = (uint8_t*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS64*)(g_image + ((IMAGE_DOS_HEADER*)g_image)->e_lfanew);
    const size_t imageSize = nt->OptionalHeader.SizeOfImage;
    if (imageSize < kAllocRva + 0x100) return;
    // push r15; push r14; push rsi; push rdi; push rbx; sub rsp, 0x20
    static const uint8_t expect[] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xec, 0x20};
    uint8_t* site = g_image + kAllocRva;
    if (memcmp(site, expect, sizeof(expect)) != 0) {
        log("fieldwatch: game+0x%x does not match this build - off", kAllocRva);
        return;
    }
    uint8_t* stubs = cpucompat_detail::alloc_near(g_image, imageSize, 0x1000);
    if (!stubs) {
        log("fieldwatch: no memory near the exe for stubs - off");
        return;
    }
    uint8_t* sp = stubs;
    cpucompat::Emitter e{sp};
    e.bs(site, sizeof(expect));
    if (!e.jmp(site + sizeof(expect))) return;
    uint8_t* entry = e.p;
    e.b(0xFF); e.b(0x25); e.u32(0); e.u64((uint64_t)&alloc_hook);
    g_tramp = stubs;
    DWORD old;
    VirtualProtect(stubs, 0x1000, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), stubs, 0x1000);
    cpucompat_detail::CodeWriter w(site, sizeof(expect));
    if (!w.ok || !cpucompat::write_jump(site, sizeof(expect), entry)) {
        log("fieldwatch: game+0x%x could not be patched - off", kAllocRva);
        return;
    }
    AddVectoredExceptionHandler(1, dr_handler);
    log("fieldwatch: frame allocator hooked at game+0x%x (LH_FIELDWATCH=1)", kAllocRva);
}

}  // namespace lh
