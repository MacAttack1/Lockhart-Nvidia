#include "stub_runtime.h"
#include "../../common/crashlog.h"

namespace lh {

static bool env_is_1(const char* name) {
    char buf[8] = {};
    return GetEnvironmentVariableA(name, buf, sizeof(buf)) && buf[0] == '1';
}

// DLLs where "nothing happened" (return 0 / NULL / false) is a safe answer, so the game keeps going.
//   Bink2Scarlett: a NULL video handle means "couldn't open the video" and the game skips it.
static bool soft_dll(const char* dll) {
    static const char* soft[] = {"Bink2Scarlett.dll"};
    for (auto s : soft)
        if (_stricmp(s, dll) == 0) return true;
    return false;
}

uint64_t unimplemented(const char* dll, const char* func, void* caller) {
    char where[300];
    describe_address(caller, where, sizeof(where));
    if (soft_dll(dll)) {
        // Log each soft function once; they can be called every frame.
        static SRWLOCK lock = SRWLOCK_INIT;
        static const char* seen[256];
        static int nseen = 0;
        bool first = true;
        AcquireSRWLockExclusive(&lock);
        for (int i = 0; i < nseen; i++)
            if (seen[i] == func) first = false;
        if (first && nseen < 256) seen[nseen++] = func;
        ReleaseSRWLockExclusive(&lock);
        if (first) log("soft-stub %s!%s called from %s (returns 0; logged once)", dll, func, where);
        return 0;
    }

    log("UNIMPLEMENTED %s!%s called from %s", dll, func, where);
    CONTEXT ctx;
    RtlCaptureContext(&ctx);
    log("  stack:");
    log_stack(ctx);
    if (env_is_1("LH_CONTINUE")) return 0;

    char msg[640];
    _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                "The game called an Xbox function Lockhart doesn't support yet:\n\n%s  ->  %s\n(called from %s)\n\n"
                "This is the next thing to implement. Details and the call stack are in lockhart.log.",
                dll, func, where);
    MessageBoxA(nullptr, msg, "Lockhart", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
    TerminateProcess(GetCurrentProcess(), 0xC0DE);
    return 0;
}

}  // namespace lh
