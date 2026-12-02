#include "probe.h"
#include "stub_runtime.h"
#include "../../common/crashlog.h"
#include <cstddef>
#include <cstring>
#include <utility>

namespace lh {
namespace {

constexpr int kSlots = 512;

struct ProbeObject {
    void** vtbl;
    // Zeroed room for the state the game's inlined code reads and writes in console objects.
    // Command lists are the largest: the title keeps root-argument headers and a pipeline
    // shadow there and writes as far as +0x564 (VIctory crates/victory-gpu/src/list.rs `List`
    // reserves to about +0x960); the put pointers at +0x18 must stay zero so every inline fast
    // path fails and the call comes to us.
    uint8_t inline_state[0xC00];
    uint64_t magic;  // kProbeMagic: how is_probe() recognises our objects
    const char* name;
    const ProbeRule* rules;
    int rule_count;
    volatile LONG rule_logged[32];
    alignas(16) uint8_t extra[1];  // implementation state for make_probe_object
};

// Recognising our objects. Methods that return a structure by value are called by the Xbox
// runtime as fn(&result, object, args...), so the object arrives in the second register; and
// the game passes arbitrary values where an object may be (a UAV's counter resource). Every
// probe object is a VirtualAlloc block (64 KB aligned) carrying kProbeMagic: checked under SEH,
// so any pointer can be asked about. (Was a 4096-entry list, which the game outgrows.)
constexpr uint64_t kProbeMagic = 0x4C4F434B48415254ull;  // "TRAHKCOL"

bool read_magic(const void* p, uint64_t* out) {
    __try {
        *out = ((const ProbeObject*)p)->magic;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

void register_probe(void* p) { ((ProbeObject*)p)->magic = kProbeMagic; }
bool is_probe(const void* p) {
    if (!p || ((uintptr_t)p & 0xFFFF)) return false;
    uint64_t m = 0;
    return read_magic(p, &m) && m == kProbeMagic;
}

namespace {
uint64_t probe_call(ProbeObject* self, int index, uint64_t a1, uint64_t a2, uint64_t a3, void* caller) {
    char where[300];
    describe_address(caller, where, sizeof(where));
    if (!is_probe(self) && is_probe((void*)a1)) {
        // struct-returning method: (result buffer, object, args...)
        ProbeObject* obj = (ProbeObject*)a1;
        log("PROBE %s method #%d (vtable offset 0x%x) RETURNS A STRUCT: result buffer %p, args(0x%llx, 0x%llx) "
            "called from %s", obj->name, index, index * 8, (void*)self, a2, a3, where);
        CONTEXT ctx;
        RtlCaptureContext(&ctx);
        log("  stack:");
        log_stack(ctx);
        char buf[8] = {};
        if (GetEnvironmentVariableA("LH_CONTINUE", buf, sizeof(buf)) && buf[0] == '1') return (uint64_t)self;
        char msg[640];
        _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                    "The game called method #%d of %s (returns a structure), which Lockhart doesn't implement yet.\n"
                    "(called from %s)\n\nDetails and the call stack are in lockhart.log.",
                    index, obj->name, where);
        MessageBoxA(nullptr, msg, "Lockhart", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
        TerminateProcess(GetCurrentProcess(), 0xC0DE);
        return 0;
    }

    if (index == 1 || index == 2) return 1;  // AddRef / Release
    if (index == 0) {                        // QueryInterface(riid, ppv)
        const uint8_t* g = (const uint8_t*)a1;
        if (g)
            log("probe %s::QueryInterface({%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}) from %s -> E_NOINTERFACE",
                self->name, *(const unsigned long*)g, *(const unsigned short*)(g + 4), *(const unsigned short*)(g + 6),
                g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15], where);
        if (a2) *(void**)a2 = nullptr;
        return 0x80004002;  // E_NOINTERFACE
    }
    for (int i = 0; i < self->rule_count; i++) {
        if (self->rules[i].index == index) {
            if (i < 32 && InterlockedIncrement(&self->rule_logged[i]) == 1)
                log("probe %s method #%d (%s) args(0x%llx, 0x%llx, 0x%llx) from %s -> 0x%llx (logged once)", self->name,
                    index, self->rules[i].note, a1, a2, a3, where, self->rules[i].result);
            return self->rules[i].result;
        }
    }

    log("PROBE %s method #%d (vtable offset 0x%x) args(0x%llx, 0x%llx, 0x%llx) called from %s", self->name, index,
        index * 8, a1, a2, a3, where);
    CONTEXT ctx;
    RtlCaptureContext(&ctx);
    log("  stack:");
    log_stack(ctx);
    char buf[8] = {};
    if (GetEnvironmentVariableA("LH_CONTINUE", buf, sizeof(buf)) && buf[0] == '1') return 0;
    char msg[640];
    _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                "The game called method #%d of %s, which Lockhart doesn't implement yet.\n(called from %s)\n\n"
                "This is the next thing to implement. Details and the call stack are in lockhart.log.",
                index, self->name, where);
    MessageBoxA(nullptr, msg, "Lockhart", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
    TerminateProcess(GetCurrentProcess(), 0xC0DE);
    return 0;
}

template <int N>
uint64_t thunk(ProbeObject* self, uint64_t a1, uint64_t a2, uint64_t a3) {
    return probe_call(self, N, a1, a2, a3, _ReturnAddress());
}

template <int... I>
auto make_table(std::integer_sequence<int, I...>) {
    struct Table { void* slots[sizeof...(I)]; };
    return Table{{reinterpret_cast<void*>(&thunk<I>)...}};
}

void** vtable() {
    static auto table = make_table(std::make_integer_sequence<int, kSlots>{});
    return table.slots;
}

}  // namespace

void** probe_vtable_copy() {
    void** v = (void**)VirtualAlloc(nullptr, sizeof(void*) * kSlots, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (v) memcpy(v, vtable(), sizeof(void*) * kSlots);
    return v;
}

void* make_probe_object(const char* name, void** vt, size_t extra_bytes) {
    size_t size = offsetof(ProbeObject, extra) + extra_bytes;
    auto p = (ProbeObject*)VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) return nullptr;
    p->vtbl = vt;
    p->name = name;
    register_probe(p);
    return p;
}

void* probe_data(void* object) { return ((ProbeObject*)object)->extra; }

void* make_probe(const char* name, const ProbeRule* rules, int rule_count) {
    auto p = (ProbeObject*)VirtualAlloc(nullptr, sizeof(ProbeObject), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) return nullptr;
    p->vtbl = vtable();
    p->name = name;
    p->rules = rules;
    p->rule_count = rule_count;
    register_probe(p);
    log("probe created: %s at %p", name, p);
    return p;
}

}  // namespace lh
