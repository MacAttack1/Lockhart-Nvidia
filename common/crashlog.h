// crashlog.h - crash and exception reporting for Lockhart.
// Installed once per process (from xmem.dll, which the game always loads).
// Writes to lockhart.log:
//   * a session header (Windows build, RAM, CPU, game exe build stamp)
//   * every serious exception (access violation, int3 assert, illegal instruction, ...)
//     with the faulting address as  game+0xRVA  and a stack trace walked with unwind data
//   * a minidump (lockhart_crash.dmp) the first time an exception looks fatal
// Game addresses are printed relative to the exe so they can be looked up in the binary
// (address in the disassembly = 0x140000000 + RVA).
#pragma once
#include "lhlog.h"
#include <intrin.h>

namespace lh {

// Function names for addresses in our own DLLs, from their PDBs (built with /Zi, beside the
// DLLs). dbghelp is loaded on first use, i.e. only once something went wrong.
inline bool symbol_name(const void* addr, char* out, size_t n) {
    struct SymbolInfo {  // SYMBOL_INFO with room for the name
        ULONG SizeOfStruct, TypeIndex;
        ULONG64 Reserved[2];
        ULONG Index, Size;
        ULONG64 ModBase;
        ULONG Flags;
        ULONG64 Value, Address;
        ULONG Register, Scope, Tag, NameLen, MaxNameLen;
        CHAR Name[256];
    };
    typedef BOOL(WINAPI * InitFn)(HANDLE, PCSTR, BOOL);
    typedef BOOL(WINAPI * FromAddrFn)(HANDLE, DWORD64, DWORD64*, SymbolInfo*);
    typedef DWORD(WINAPI * OptsFn)(DWORD);
    static FromAddrFn from_addr = [] () -> FromAddrFn {
        HMODULE dbg = LoadLibraryW(L"dbghelp.dll");
        if (!dbg) return nullptr;
        auto opts = (OptsFn)GetProcAddress(dbg, "SymSetOptions");
        auto init = (InitFn)GetProcAddress(dbg, "SymInitialize");
        if (opts) opts(0x2 /* UNDNAME */ | 0x4 /* DEFERRED_LOADS */);
        if (!init || !init(GetCurrentProcess(), nullptr, TRUE)) return nullptr;
        return (FromAddrFn)GetProcAddress(dbg, "SymFromAddr");
    }();
    if (!from_addr) return false;
    SymbolInfo si{};
    si.SizeOfStruct = 88;  // sizeof(SYMBOL_INFO) without the name tail
    si.MaxNameLen = sizeof(si.Name);
    DWORD64 disp = 0;
    if (!from_addr(GetCurrentProcess(), (DWORD64)addr, &disp, &si)) return false;
    _snprintf_s(out, n, _TRUNCATE, "%s+0x%llx", si.Name, (unsigned long long)disp);
    return true;
}

inline void describe_address(const void* addr, char* out, size_t n) {
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)addr, &mod) && mod) {
        char path[MAX_PATH] = "?";
        GetModuleFileNameA(mod, path, MAX_PATH);
        const char* name = strrchr(path, '\\');
        name = name ? name + 1 : path;
        if (mod == GetModuleHandleW(nullptr)) name = "game";
        _snprintf_s(out, n, _TRUNCATE, "%s+0x%llx", name, (unsigned long long)((const char*)addr - (const char*)mod));
        // Our own DLLs: add the function name.
        char fn[300];
        // (ours: in the same folder as the DLL this code is in - the shims folder)
        char self_path[MAX_PATH] = "";
        HMODULE self = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)&symbol_name, &self))
            GetModuleFileNameA(self, self_path, MAX_PATH);
        const char* self_slash = strrchr(self_path, '\\');
        size_t dir_len = self_slash ? (size_t)(self_slash - self_path) : 0;
        bool ours = dir_len && _strnicmp(path, self_path, dir_len) == 0;
        if (mod != GetModuleHandleW(nullptr) && ours && symbol_name(addr, fn, sizeof(fn))) {
            size_t len = strlen(out);
            _snprintf_s(out + len, n - len, _TRUNCATE, " (%s)", fn);
        }
    } else {
        _snprintf_s(out, n, _TRUNCATE, "0x%p", addr);
    }
}

inline void log_stack(CONTEXT ctx, int max_frames = 24) {
    for (int i = 0; i < max_frames && ctx.Rip; i++) {
        char where[300];
        describe_address((void*)ctx.Rip, where, sizeof(where));
        log("    #%02d %s", i, where);
        DWORD64 image = 0;
        PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(ctx.Rip, &image, nullptr);
        if (!fe) {  // leaf function: return address is on top of the stack
            if (!ctx.Rsp || IsBadReadPtr((void*)ctx.Rsp, 8)) break;
            ctx.Rip = *(DWORD64*)ctx.Rsp;
            ctx.Rsp += 8;
        } else {
            void* handler_data = nullptr;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, fe, &ctx, &handler_data, &establisher, nullptr);
        }
    }
}

inline void write_minidump(EXCEPTION_POINTERS* ep) {
    typedef BOOL(WINAPI * MiniDumpWriteDumpFn)(HANDLE, DWORD, HANDLE, int, void*, void*, void*);
    HMODULE dbg = LoadLibraryW(L"dbghelp.dll");
    auto fn = dbg ? (MiniDumpWriteDumpFn)GetProcAddress(dbg, "MiniDumpWriteDump") : nullptr;
    if (!fn) return;
    wchar_t path[MAX_PATH];
    wcscpy_s(path, log_path());
    wchar_t* slash = wcsrchr(path, L'\\');
    wcscpy_s(slash ? slash + 1 : path, MAX_PATH - (slash ? (slash + 1 - path) : 0), L"lockhart_crash.dmp");
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
#pragma pack(push, 4)  // MINIDUMP_EXCEPTION_INFORMATION is 4-byte packed in dbghelp.h
    struct {
        DWORD ThreadId;
        EXCEPTION_POINTERS* ExceptionPointers;
        BOOL ClientPointers;
    } info{GetCurrentThreadId(), ep, FALSE};
#pragma pack(pop)
    static_assert(sizeof(info) == 16, "MINIDUMP_EXCEPTION_INFORMATION layout");
    // MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory: small (a few MB) but has every stack
    BOOL ok = fn(GetCurrentProcess(), GetCurrentProcessId(), f, 0x1000 | 0x40, &info, nullptr, nullptr);
    CloseHandle(f);
    log(ok ? "  minidump written: %ls" : "  minidump failed: %ls", path);
}

inline const char* exception_name(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION: return "ACCESS_VIOLATION";
        case EXCEPTION_BREAKPOINT: return "BREAKPOINT (int3 / assert)";
        case EXCEPTION_ILLEGAL_INSTRUCTION: return "ILLEGAL_INSTRUCTION";
        case EXCEPTION_PRIV_INSTRUCTION: return "PRIVILEGED_INSTRUCTION";
        case EXCEPTION_INT_DIVIDE_BY_ZERO: return "INT_DIVIDE_BY_ZERO";
        case EXCEPTION_STACK_OVERFLOW: return "STACK_OVERFLOW";
        case EXCEPTION_IN_PAGE_ERROR: return "IN_PAGE_ERROR";
        case EXCEPTION_DATATYPE_MISALIGNMENT: return "DATATYPE_MISALIGNMENT";
        case 0xE06D7363: return "C++ exception";
        case 0xC0000409: return "STACK_BUFFER_OVERRUN / fast fail";
        default: return "exception";
    }
}

// Hex dump of memory that may not be readable (read through the kernel, never faults).
inline void dump_memory(const char* label, uint64_t at, size_t n) {
    uint8_t buf[512];
    if (n > sizeof(buf)) n = sizeof(buf);
    SIZE_T got = 0;
    if (!at || !ReadProcessMemory(GetCurrentProcess(), (const void*)at, buf, n, &got) || got == 0) {
        log("  %s @%016llx: not readable", label, (unsigned long long)at);
        return;
    }
    for (size_t o = 0; o < got; o += 32) {
        char hex[100];
        size_t k = 0;
        for (size_t i = o; i < o + 32 && i < got; i++) k += snprintf(hex + k, sizeof(hex) - k, "%02x", buf[i]);
        log("  %s +0x%03zx: %s", label, o, hex);
    }
}
inline uint64_t read_u64(uint64_t at) {
    uint64_t v = 0;
    SIZE_T got = 0;
    return at && ReadProcessMemory(GetCurrentProcess(), (const void*)at, &v, 8, &got) && got == 8 ? v : 0;
}
// What Lockhart made over a game address (d3d12_xs!LockhartDescribeAddress), and what Windows
// says the memory is - to tell game data overwritten through a GPU resource from anything else.
inline void owner_of(const char* label, uint64_t at) {
    typedef BOOL(WINAPI * DescribeFn)(uint64_t, char*, UINT);
    static DescribeFn f = (DescribeFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "LockhartDescribeAddress");
    char d[400] = "d3d12_xs not loaded";
    if (f) f(at, d, sizeof(d));
    MEMORY_BASIC_INFORMATION mb{};
    VirtualQuery((const void*)at, &mb, sizeof(mb));
    log("  %s %016llx: %s | region %p+0x%llx state 0x%lx type 0x%lx protect 0x%lx", label, (unsigned long long)at, d,
        mb.AllocationBase, (unsigned long long)(at - (uint64_t)mb.AllocationBase), (unsigned long)mb.State,
        (unsigned long)mb.Type, (unsigned long)mb.Protect);
}
// Extra state for crash sites under investigation (game 1.0.2.1 addresses).
inline void investigate(const CONTEXT& c) {
    const uint64_t game = (uint64_t)GetModuleHandleW(nullptr), rip = c.Rip - game;
    log("  r10=%016llx r11=%016llx r12=%016llx r13=%016llx", c.R10, c.R11, c.R12, c.R13);
    log("  r14=%016llx r15=%016llx rip=%016llx", c.R14, c.R15, c.Rip);
    if (rip == 0x4ffd879) {
        // Soft assert in the DirectStorage request builder game+0x4ffd520 (fiDeviceDirectStorage):
        // a read of r14 bytes starts inside a compressed block (entry *rdi, kind bits 26-29) whose
        // span r8 is larger - the console never reads part of a compressed block. Frames (fixed
        // by the prologues of the 1.0.2.1 build):
        //   rsp+0x0d8 ret -> game+0x28c97a9   (B, saved regs at rsp+0x98..0xd0)
        //   rsp+0x138 ret -> game+0x19421d    (C = game+0x1941b0, rsp_C = rsp+0x140)
        //   rsp+0x1a8 ret -> game+0x43c4bdd   (D = game+0x43c4850, the texture-level loader)
        //   C saved D's r12 (object: id at +0) at rsp+0x190 and D's r15 (its 0x38-byte entry in the
        //   table at game+0x9c3e1d0: +4 low 3 bits = levels, +0x18 u16[4] level offsets in pages,
        //   +0x20 u16[4] level sizes in pages, +0x28 slices, +0x2a slice pitch) at rsp+0x1a0;
        //   C's 5th argument (the size) is at rsp+0x1d0.
        log("  investigating: DirectStorage read of %llu bytes at file offset 0x%llx into %016llx; block at 0x%llx spans %llu bytes",
            (unsigned long long)c.R14, (unsigned long long)read_u64(c.Rsp + 0x20), (unsigned long long)c.Rcx,
            (unsigned long long)c.Rsi, (unsigned long long)c.R8);
        log("  return addresses: +0xd8 game+0x%llx, +0x138 game+0x%llx, +0x1a8 game+0x%llx (expect 28c97a9, 19421d, 43c4bdd)",
            (unsigned long long)(read_u64(c.Rsp + 0xd8) - game), (unsigned long long)(read_u64(c.Rsp + 0x138) - game),
            (unsigned long long)(read_u64(c.Rsp + 0x1a8) - game));
        dump_memory("stack", c.Rsp, 0x200);
        dump_memory("stack+0x200", c.Rsp + 0x200, 0x100);
        dump_memory("block entries (rdi-0x20)", c.Rdi - 0x20, 0x60);
        const uint64_t file = read_u64(c.Rsp + 0x80);  // A's first argument
        dump_memory("request-builder object (A arg1)", file, 0x40);
        if (file) {
            const uint64_t entries = read_u64(file + 0x20);
            log("  block table %016llx, %llu entries (entry pointer is index %lld)", (unsigned long long)entries,
                (unsigned long long)(read_u64(file + 0x28) & 0xffffffff),
                entries ? (long long)((int64_t)(c.Rdi - entries) / 8) : -1ll);
            dump_memory("block table start", entries, 0x80);
        }
        const uint64_t entry = read_u64(c.Rsp + 0x1a0), object = read_u64(c.Rsp + 0x190);
        if (entry >= game + 0x9c3e1d0 && entry < game + 0x9c3e1d0 + 0x1000 * 0x38)
            log("  texture entry is table index %llu", (unsigned long long)((entry - game - 0x9c3e1d0) / 0x38));
        dump_memory("texture entry (D r15)", entry, 0x38);
        dump_memory("texture object (D r12)", object, 0x20);
        log("  size argument of C: %llu", (unsigned long long)read_u64(c.Rsp + 0x1d0));
    }
    if (rip == 0x4e9b578) {
        // game+0x4e9b530(obj, value): obj = { interface* @0 (vtable +0x40 - a fence's
        // GetCompletedValue), int last @0xc, lock @0x10, pool index @0x28 }. Its caller
        // game+0x4e9b480 walks a list of nodes { next @0, obj @8, value @0x10 } (r15 here) and found
        // an obj with no interface - several threads at once on the 18:02 run, with unaligned obj
        // pointers: the list's memory looked overwritten. Who owns that memory?
        log("  investigating: fence-tracked object with no fence (obj rsi, list node r15)");
        dump_memory("node (r15)", c.R15 - 0x20, 0x60);
        dump_memory("obj (rsi)", c.Rsi - 0x20, 0x60);
        owner_of("node", c.R15);
        owner_of("obj", c.Rsi);
        const uint64_t owner = read_u64(c.Rsp + 0x28);  // the caller's rdi, pushed by this frame (rbx +0x20, rdi +0x28)
        log("  list owner (caller rdi) %016llx", (unsigned long long)owner);
        if (owner) {
            dump_memory("owner+0x30", owner + 0x30, 0x40);
            owner_of("owner", owner);
        }
    }
    if (rip == 0xb5a5f8) {
        // A shader program looked up in an effect's table was null. Show the "rage_bink" effect
        // (global at game+0x9dd6ef0): technique->program map at +0xc68, programs at +0xc78.
        log("  investigating: effect program lookup (argument struct at rsi)");
        dump_memory("arg", c.Rsi, 0x20);
        const uint64_t g = read_u64(game + 0x9dd6ef0);
        log("  rage_bink effect object %016llx", (unsigned long long)g);
        if (g) {
            dump_memory("effect", g + 0xc40, 0xc0);
            dump_memory("effect[+0xc68] map", read_u64(g + 0xc68), 0x40);
            dump_memory("effect[+0xc78] programs", read_u64(g + 0xc78), 0x80);
            dump_memory("effect[+0xc80] techniques", read_u64(g + 0xc80), 0x40);
            dump_memory("effect[+0xc70] technique records", read_u64(g + 0xc70), 0x48);
            for (uint64_t t = 0xc38; t <= 0xc60; t += 8) {
                char label[40];
                snprintf(label, sizeof(label), "effect[+0x%llx] stage table", (unsigned long long)t);
                dump_memory(label, read_u64(g + t), 0x20);
            }
        }
        // Built-in programs (clears/blits; built at game+0x19f4f8a..0x19f513d) and their shaders.
        dump_memory("built-in programs/shaders", game + 0x75d59c0, 0xa0);
        dump_memory("built-in vertex shaders", game + 0x7bc6588, 0x10);
        // Main-thread render context (program pointer at +0x12328).
        if (c.Rdi) dump_memory("context+0x12320", c.Rdi + 0x12320, 0x60);
    }
}

inline LONG CALLBACK vectored_handler(EXCEPTION_POINTERS* ep) {
    static volatile LONG serious = 0, cpp = 0, dumped = 0;
    static thread_local bool inside = false;
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    // Ignore the normal, harmless traffic: debug strings, thread naming, RPC, CLR, etc.
    if (code == 0x40010006 || code == 0x4001000A || code == 0x406D1388 || code == 0x000006BA || code == 0xE0434352)
        return EXCEPTION_CONTINUE_SEARCH;
    const bool is_cpp = code == 0xE06D7363;
    if (is_cpp ? InterlockedIncrement(&cpp) > 10 : InterlockedIncrement(&serious) > 40) return EXCEPTION_CONTINUE_SEARCH;
    if ((code & 0xF0000000) != 0xC0000000 && code != EXCEPTION_BREAKPOINT && !is_cpp) return EXCEPTION_CONTINUE_SEARCH;
    if (inside) return EXCEPTION_CONTINUE_SEARCH;
    inside = true;

    char where[300];
    describe_address(ep->ExceptionRecord->ExceptionAddress, where, sizeof(where));
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
        const ULONG_PTR kind = ep->ExceptionRecord->ExceptionInformation[0];
        log("EXCEPTION %s at %s: %s address 0x%llx", exception_name(code), where,
            kind == 0 ? "read of" : kind == 1 ? "write to" : "execute at",
            (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
    } else {
        log("EXCEPTION 0x%08lX %s at %s", code, exception_name(code), where);
    }
    if (!is_cpp) {
        const CONTEXT& c = *ep->ContextRecord;
        log("  rax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx", c.Rax, c.Rbx, c.Rcx, c.Rdx);
        log("  rsi=%016llx rdi=%016llx r8 =%016llx r9 =%016llx", c.Rsi, c.Rdi, c.R8, c.R9);
        log("  rsp=%016llx rbp=%016llx", c.Rsp, c.Rbp);
        investigate(c);
        static volatile LONG commitShown = 0;
        if (InterlockedIncrement(&commitShown) <= 3) log_commit("  ");
        // The instructions around the fault, to disassemble from the log (the game's code is not
        // in the minidump).
        if (code != EXCEPTION_BREAKPOINT) dump_memory("code at rip-0x40", c.Rip - 0x40, 0x80);
    }
    log("  stack:");
    log_stack(*ep->ContextRecord);
    // An int3 or access violation outside a debugger is almost always fatal for a game: dump once.
    // Only for faults in the game's own code. The NVIDIA shader compiler (nvgpucomp64.dll) faults
    // and recovers on its own while it builds some pipelines; a dump written from inside that
    // (MiniDumpWriteDump in the faulting process, 100 threads suspended mid-compile) hung a run
    // for 5 minutes on a black screen - its last line was this exception, then nothing.
    const uint64_t game = (uint64_t)GetModuleHandleW(nullptr);
    const auto* nt = (const IMAGE_NT_HEADERS64*)(game + ((const IMAGE_DOS_HEADER*)game)->e_lfanew);
    const uint64_t at = (uint64_t)ep->ExceptionRecord->ExceptionAddress;
    const bool inGame = at >= game && at < game + nt->OptionalHeader.SizeOfImage;
    if (!is_cpp && inGame && InterlockedExchange(&dumped, 1) == 0) write_minidump(ep);
    inside = false;
    return EXCEPTION_CONTINUE_SEARCH;  // never change the game's own handling
}

inline void install_crash_reporting() {
    static volatile LONG once = 0;
    if (InterlockedExchange(&once, 1)) return;
    AddVectoredExceptionHandler(1, vectored_handler);

    // Session header
    typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW*);
    OSVERSIONINFOW v{sizeof(v)};
    if (auto f = (RtlGetVersionFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")) f(&v);
    MEMORYSTATUSEX m{sizeof(m)};
    GlobalMemoryStatusEx(&m);
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    auto mod = (BYTE*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS64*)(mod + ((IMAGE_DOS_HEADER*)mod)->e_lfanew);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    log("=== Lockhart session ===");
    log("Windows %lu.%lu build %lu | RAM %llu MB (%llu MB free) | %lu logical CPUs", v.dwMajorVersion,
        v.dwMinorVersion, v.dwBuildNumber, m.ullTotalPhys >> 20, m.ullAvailPhys >> 20, si.dwNumberOfProcessors);
    log("Game: %ls (build stamp 0x%08lX%s)", exe, nt->FileHeader.TimeDateStamp,
        nt->FileHeader.TimeDateStamp == 0x6AF783D4 ? ", matches the analysed 1.0.2.1 build" : ", DIFFERENT from the analysed build");
}

}  // namespace lh
