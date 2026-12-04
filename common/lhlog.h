// lhlog.h - tiny shared logger for the Lockhart loader and shims.
// Appends to lockhart.log next to the loader exe. Thread-safe, header-only.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#include <cstdarg>
#include <cstdio>

namespace lh {

inline const wchar_t* log_path() {
    static wchar_t path[MAX_PATH] = {};
    if (!path[0]) {
        GetModuleFileNameW(nullptr, path, MAX_PATH);  // the loader exe (or the game, once PEB is patched)
        wchar_t* slash = wcsrchr(path, L'\\');
        wcscpy_s(slash ? slash + 1 : path, MAX_PATH - (slash ? (slash + 1 - path) : 0), L"lockhart.log");
        // Allow override so the log always lands in one place.
        wchar_t env[MAX_PATH];
        if (GetEnvironmentVariableW(L"LH_LOG", env, MAX_PATH)) wcscpy_s(path, env);
    }
    return path;
}

inline void log(const char* fmt, ...) {
    static SRWLOCK lock = SRWLOCK_INIT;
    char buf[2048];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = _snprintf_s(buf, sizeof(buf), _TRUNCATE, "[%02d:%02d:%02d.%03d][T%05lu] ",
                        t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentThreadId());
    va_list ap;
    va_start(ap, fmt);
    if (n > 0) n += _vsnprintf_s(buf + n, sizeof(buf) - n, _TRUNCATE, fmt, ap);
    va_end(ap);
    if (n < 0) n = (int)strlen(buf);
    AcquireSRWLockExclusive(&lock);
    HANDLE h = CreateFileW(log_path(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w;
        WriteFile(h, buf, (DWORD)strlen(buf), &w, nullptr);
        WriteFile(h, "\r\n", 2, &w, nullptr);
        CloseHandle(h);
    }
    ReleaseSRWLockExclusive(&lock);
    OutputDebugStringA(buf);
    OutputDebugStringA("\n");
}

// Memory the process has committed against what Windows can still commit (RAM + page file). A
// game that runs out of commit gets null from its allocators and crashes on it.
inline void log_commit(const char* prefix) {
    MEMORYSTATUSEX m{sizeof(m)};
    GlobalMemoryStatusEx(&m);
    PROCESS_MEMORY_COUNTERS_EX pc{};
    pc.cb = sizeof(pc);
    K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pc, sizeof(pc));
    log("%scommit: this process %llu MB (peak %llu MB, in RAM %llu MB); Windows can commit %llu MB more of %llu MB "
        "(RAM free %llu of %llu MB)",
        prefix, (unsigned long long)(pc.PrivateUsage >> 20), (unsigned long long)(pc.PeakPagefileUsage >> 20),
        (unsigned long long)(pc.WorkingSetSize >> 20), (unsigned long long)(m.ullAvailPageFile >> 20),
        (unsigned long long)(m.ullTotalPageFile >> 20), (unsigned long long)(m.ullAvailPhys >> 20),
        (unsigned long long)(m.ullTotalPhys >> 20));
}

}  // namespace lh
