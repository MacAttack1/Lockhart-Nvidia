// lh_gameinput - GameInput.dll for the game: its own input devices, keyboard included.
//
// The game imports GameInput.dll by ordinal 1 (GameInputCreate, the console's v0 API) and finds
// its gamepad through the device callback, then polls readings. Lockhart used to forward to the
// PC GameInput runtime, which offers no keyboard-driven gamepad. This is a small GameInput of its
// own, after VIctory's victory-hle modules/gameinput.rs (whose v0 interface layouts and
// behaviour it follows - the vtable slot comments are VIctory's offsets):
//   * devices 0-3: XInput pads (loaded at run time from xinput1_4.dll), when connected;
//   * device 4: the keyboard's stand-in gamepad, always connected. Keys count only while a
//     window of this process has the focus. VIctory's keys (victory-core pad.rs fallback_key
//     and FALLBACK_BUTTONS):
//       Enter / Space = A, Backspace / R = B, X = X, Y = Y, Esc = Menu (Start), Tab = View,
//       arrows = d-pad, Q / E = shoulders, Z / C = triggers, W A S D = left stick,
//       I J K L = right stick, F / Shift = left stick click, H / Ctrl = right stick click.
//   * a poll thread (8 ms) makes a new reading whenever a device's state changes (256 kept per
//     device for GetNext/GetPreviousReading) and runs device callbacks when a pad comes or goes.
// Not offered (as VIctory): reading callbacks (E_NOTIMPL, the game polls), dispatchers,
// aggregate devices, force feedback, raw reports; rumble is ignored.
//
// GameInputInitialize (the v1 API, for anything else in the process that loads "GameInput.dll")
// still forwards to the PC runtime.
#include "stub_runtime.h"
#include <deque>
#include <vector>

namespace {
constexpr HRESULT kDeviceDisconnected = (HRESULT)0x838A0001, kDeviceNotFound = (HRESULT)0x838A0002,
                  kReadingNotFound = (HRESULT)0x838A0003, kReferenceTooOld = (HRESULT)0x838A0004;
constexpr uint32_t kGamepadKind = 0x40000, kStatusConnected = 0x3, kAsyncEnumeration = 1;
constexpr int kFallback = 4, kDevices = 5;
constexpr size_t kHistory = 256;

// GameInputGamepadButtons
constexpr uint32_t MENU = 0x1, VIEW = 0x2, A = 0x4, B = 0x8, X = 0x10, Y = 0x20, UP = 0x40, DOWN = 0x80, LEFT = 0x100,
                   RIGHT = 0x200, LSHOULDER = 0x400, RSHOULDER = 0x800, LSTICK = 0x1000, RSTICK = 0x2000;

struct PadState {  // GameInputGamepadState
    uint32_t buttons;
    float leftTrigger, rightTrigger, leftX, leftY, rightX, rightY;
    bool operator==(const PadState& o) const { return memcmp(this, &o, sizeof(*this)) == 0; }
};
struct DeviceInfo {  // GameInputDeviceInfo (v0), as VIctory lays it out
    uint32_t size;
    uint16_t vendor, product, revision;
    uint8_t interfaceNumber, collection;
    uint16_t usage[2];
    uint16_t versions[8];
    uint8_t id[32];
    uint8_t rootId[32];
    int32_t family;
    uint32_t capabilities, supportedInput, rumbleMotors;
    uint64_t rest[26];
};
static_assert(offsetof(DeviceInfo, id) == 0x20, "GameInputDeviceInfo layout");

struct Device {
    const void* const* vtable;
    int index;
    DeviceInfo info;
};
struct Reading {
    const void* const* vtable;
    volatile LONG refs;
    uint64_t sequence, timestamp;
    Device* device;
    PadState pad;
};
typedef void(WINAPI* DeviceCallback)(uint64_t token, void* context, Device* device, uint64_t timestamp, uint32_t current,
                                     uint32_t previous);
struct Registration {
    uint64_t token;
    Device* device;  // nullptr: any
    uint32_t kind, status;
    void* context;
    DeviceCallback callback;
};
struct Event {
    Registration r;
    Device* device;
    uint64_t timestamp;
    uint32_t current, previous;
};
struct Slot {
    bool connected = false;
    PadState state{};
    std::deque<Reading*> history;
};

extern const void* const kInputVt[30];
extern const void* const kDeviceVt[29];
extern const void* const kReadingVt[33];

struct Object {
    const void* const* vtable = kInputVt;
};
Object g_object;
Device g_devices[kDevices];
Slot g_slots[kDevices];
std::vector<Registration> g_callbacks;
std::vector<Event> g_pending;  // asynchronous enumeration: reported by the poll thread
uint64_t g_sequence = 0;
volatile LONG64 g_nextToken = 1;
CRITICAL_SECTION g_lock;

uint64_t now_us() {
    static LARGE_INTEGER freq, start;
    if (!freq.QuadPart) {
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&start);
    }
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)((t.QuadPart - start.QuadPart) * 1000000 / freq.QuadPart);
}

Reading* new_reading(Device* d, const PadState& s, uint64_t ts) {
    Reading* r = new Reading{kReadingVt, 1, ++g_sequence, ts, d, s};  // the history's reference
    return r;
}
void release(Reading* r) {
    if (r && InterlockedDecrement(&r->refs) == 0) delete r;
}
HRESULT hand(void** out, Reading* r) {
    if (!out) return E_INVALIDARG;
    if (!r) {
        *out = nullptr;
        return kReadingNotFound;
    }
    InterlockedIncrement(&r->refs);
    *out = r;
    return S_OK;
}
int index_of(const void* device) {
    for (int i = 0; i < kDevices; i++)
        if (device == &g_devices[i]) return i;
    return -1;
}

// ---- host state -------------------------------------------------------------------------------
struct XInputGamepad {
    uint16_t wButtons;
    uint8_t bLeftTrigger, bRightTrigger;
    int16_t sThumbLX, sThumbLY, sThumbRX, sThumbRY;
};
struct XInputState {
    DWORD dwPacketNumber;
    XInputGamepad Gamepad;
};
typedef DWORD(WINAPI* XInputGetStateFn)(DWORD, XInputState*);
XInputGetStateFn xinput() {
    static XInputGetStateFn f = [] {
        HMODULE m = LoadLibraryW(L"xinput1_4.dll");
        return m ? (XInputGetStateFn)GetProcAddress(m, "XInputGetState") : nullptr;
    }();
    return f;
}
float stick(int16_t v) { return v < 0 ? v / 32768.0f : v / 32767.0f; }
bool xinput_pad(int i, PadState* s) {
    XInputState x{};
    if (!xinput() || xinput()(i, &x) != 0) return false;
    const uint16_t w = x.Gamepad.wButtons;
    // XINPUT_GAMEPAD_* bits -> GameInputGamepadButtons
    const struct { uint16_t x; uint32_t g; } map[] = {{0x0001, UP},        {0x0002, DOWN},      {0x0004, LEFT},   {0x0008, RIGHT},
                                                     {0x0010, MENU},      {0x0020, VIEW},      {0x0040, LSTICK}, {0x0080, RSTICK},
                                                     {0x0100, LSHOULDER}, {0x0200, RSHOULDER}, {0x1000, A},      {0x2000, B},
                                                     {0x4000, X},         {0x8000, Y}};
    *s = PadState{};
    for (auto& m : map)
        if (w & m.x) s->buttons |= m.g;
    s->leftTrigger = x.Gamepad.bLeftTrigger / 255.0f;
    s->rightTrigger = x.Gamepad.bRightTrigger / 255.0f;
    s->leftX = stick(x.Gamepad.sThumbLX);
    s->leftY = stick(x.Gamepad.sThumbLY);
    s->rightX = stick(x.Gamepad.sThumbRX);
    s->rightY = stick(x.Gamepad.sThumbRY);
    return true;
}
bool focused() {
    DWORD pid = 0;
    HWND f = GetForegroundWindow();
    return f && GetWindowThreadProcessId(f, &pid) && pid == GetCurrentProcessId();
}
bool down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
PadState keyboard_pad() {
    PadState s{};
    if (!focused()) return s;
    const struct { int vk; uint32_t b; } keys[] = {
        {VK_ESCAPE, MENU}, {VK_TAB, VIEW},    {VK_RETURN, A},    {VK_SPACE, A},       {VK_BACK, B},       {'R', B},
        {'X', X},          {'Y', Y},          {VK_UP, UP},       {VK_DOWN, DOWN},     {VK_LEFT, LEFT},    {VK_RIGHT, RIGHT},
        {'Q', LSHOULDER},  {'E', RSHOULDER},  {'F', LSTICK},     {VK_LSHIFT, LSTICK}, {VK_RSHIFT, LSTICK}, {'H', RSTICK},
        {VK_LCONTROL, RSTICK}, {VK_RCONTROL, RSTICK}};
    for (auto& k : keys)
        if (down(k.vk)) s.buttons |= k.b;
    s.leftTrigger = down('Z') ? 1.0f : 0.0f;
    s.rightTrigger = down('C') ? 1.0f : 0.0f;
    s.leftX = (down('D') ? 1.0f : 0.0f) - (down('A') ? 1.0f : 0.0f);
    s.leftY = (down('W') ? 1.0f : 0.0f) - (down('S') ? 1.0f : 0.0f);
    s.rightX = (down('L') ? 1.0f : 0.0f) - (down('J') ? 1.0f : 0.0f);
    s.rightY = (down('I') ? 1.0f : 0.0f) - (down('K') ? 1.0f : 0.0f);
    return s;
}

void deliver(const std::vector<Event>& events) {  // outside the lock: callbacks call back into us
    for (const Event& e : events) e.r.callback(e.r.token, e.r.context, e.device, e.timestamp, e.current, e.previous);
}
bool matches(const Registration& r, int i) { return (r.kind & kGamepadKind) && (!r.device || r.device == &g_devices[i]); }

DWORD WINAPI poll(LPVOID) {
    for (;;) {
        std::vector<Event> events;
        EnterCriticalSection(&g_lock);
        events.swap(g_pending);
        const uint64_t ts = now_us();
        for (int i = 0; i < kDevices; i++) {
            PadState s{};
            const bool connected = i == kFallback ? true : xinput_pad(i, &s);
            if (i == kFallback) s = keyboard_pad();
            Slot& slot = g_slots[i];
            if (connected != slot.connected) {
                for (const Registration& r : g_callbacks)
                    if (matches(r, i) && (r.status & (connected ? kStatusConnected : 0x1)))
                        events.push_back({r, &g_devices[i], ts, connected ? kStatusConnected : 0u, connected ? 0u : kStatusConnected});
                slot.connected = connected;
                lh::log("GameInput: %s %d %s", i == kFallback ? "keyboard pad" : "XInput pad", i, connected ? "connected" : "gone");
            }
            if (connected && (slot.history.empty() || !(s == slot.state))) {
                slot.state = s;
                slot.history.push_back(new_reading(&g_devices[i], s, ts));
                if (slot.history.size() > kHistory) {
                    release(slot.history.front());
                    slot.history.pop_front();
                }
            }
        }
        LeaveCriticalSection(&g_lock);
        deliver(events);
        Sleep(8);
    }
}

// ---- IGameInput -------------------------------------------------------------------------------
HRESULT WINAPI no_interface(void*, const void*, void** out) {
    if (out) *out = nullptr;
    return E_NOINTERFACE;
}
ULONG WINAPI static_ref(void*) { return 1; }
uint64_t WINAPI timestamp(void*) { return now_us(); }
HRESULT WINAPI current_reading(void*, uint32_t kind, Device* device, void** out) {
    EnterCriticalSection(&g_lock);
    Reading* found = nullptr;
    HRESULT hr = S_OK;
    if (!device) {
        for (int i = 0; i < kDevices; i++) {
            if (!g_slots[i].connected || g_slots[i].history.empty() || !(kind & kGamepadKind)) continue;
            Reading* r = g_slots[i].history.back();
            if (!found || r->timestamp > found->timestamp) found = r;
        }
    } else {
        const int i = index_of(device);
        if (i < 0) hr = E_INVALIDARG;
        else if (!g_slots[i].connected) hr = kDeviceDisconnected;
        else if ((kind & kGamepadKind) && !g_slots[i].history.empty()) found = g_slots[i].history.back();
    }
    if (FAILED(hr)) {
        if (out) *out = nullptr;
    } else {
        hr = hand(out, found);
    }
    LeaveCriticalSection(&g_lock);
    return hr;
}
HRESULT relative(Reading* ref, uint32_t kind, Device* device, void** out, bool forward) {
    if (!ref || (device && device != ref->device)) {
        if (out) *out = nullptr;
        return E_INVALIDARG;
    }
    const int i = index_of(ref->device);
    if (i < 0) {
        if (out) *out = nullptr;
        return E_INVALIDARG;
    }
    EnterCriticalSection(&g_lock);
    auto& h = g_slots[i].history;
    HRESULT hr;
    if (h.empty() || ref->sequence < h.front()->sequence) {
        if (out) *out = nullptr;
        hr = kReferenceTooOld;
    } else {
        Reading* found = nullptr;
        if (kind & kGamepadKind) {
            if (forward) {
                for (Reading* r : h)
                    if (r->sequence > ref->sequence) {
                        found = r;
                        break;
                    }
            } else {
                for (auto it = h.rbegin(); it != h.rend(); ++it)
                    if ((*it)->sequence < ref->sequence) {
                        found = *it;
                        break;
                    }
            }
        }
        hr = hand(out, found);
    }
    LeaveCriticalSection(&g_lock);
    return hr;
}
HRESULT WINAPI next_reading(void*, Reading* ref, uint32_t kind, Device* device, void** out) {
    return relative(ref, kind, device, out, true);
}
HRESULT WINAPI previous_reading(void*, Reading* ref, uint32_t kind, Device* device, void** out) {
    return relative(ref, kind, device, out, false);
}
HRESULT WINAPI temporal_reading(void*, uint64_t time, Device* device, void** out) {
    const int i = index_of(device);
    if (i < 0) {
        if (out) *out = nullptr;
        return E_INVALIDARG;
    }
    EnterCriticalSection(&g_lock);
    Reading* found = nullptr;
    for (auto it = g_slots[i].history.rbegin(); it != g_slots[i].history.rend(); ++it)
        if ((*it)->timestamp <= time) {
            found = *it;
            break;
        }
    HRESULT hr = hand(out, found);
    LeaveCriticalSection(&g_lock);
    return hr;
}
HRESULT token_out(uint64_t* out) {
    if (out) *out = (uint64_t)InterlockedIncrement64(&g_nextToken);
    return S_OK;
}
// Reading callbacks: refused as the PC runtime refuses them (VIctory measured E_NOTIMPL with the
// token cleared), so the game polls.
HRESULT WINAPI register_reading(void*, void*, uint32_t, float, void*, void*, uint64_t* out) {
    if (out) *out = 0;
    return E_NOTIMPL;
}
HRESULT WINAPI register_device(void*, Device* device, uint32_t kind, uint32_t status, uint32_t enumeration, void* context,
                               DeviceCallback callback, uint64_t* out) {
    if (!callback) return E_INVALIDARG;
    Registration r{(uint64_t)InterlockedIncrement64(&g_nextToken), device, kind, status, context, callback};
    std::vector<Event> found;
    EnterCriticalSection(&g_lock);
    if (enumeration != 0 && (status & kStatusConnected)) {
        const uint64_t ts = now_us();
        for (int i = 0; i < kDevices; i++)
            if (g_slots[i].connected && matches(r, i)) found.push_back({r, &g_devices[i], ts, kStatusConnected, 0});
    }
    g_callbacks.push_back(r);
    const bool async = enumeration == kAsyncEnumeration;
    if (async) g_pending.insert(g_pending.end(), found.begin(), found.end());
    LeaveCriticalSection(&g_lock);
    lh::log("GameInput: device callback registered (kind 0x%x, status 0x%x, enumeration %u) - %zu devices reported", kind, status,
            enumeration, found.size());
    if (out) *out = r.token;
    // Blocking enumeration reports on the caller's thread before returning (VIctory: the game
    // registers holding a lock its callback takes again - the same thread may); asynchronous on
    // the next poll.
    if (!async) deliver(found);
    return S_OK;
}
HRESULT WINAPI register_button(void*, void*, uint32_t, void*, void*, uint64_t* out) { return token_out(out); }
HRESULT WINAPI register_layout(void*, void*, void*, void*, uint64_t* out) { return token_out(out); }
void forget(uint64_t token) {
    EnterCriticalSection(&g_lock);
    for (size_t i = 0; i < g_callbacks.size(); i++)
        if (g_callbacks[i].token == token) g_callbacks.erase(g_callbacks.begin() + (ptrdiff_t)i--);
    for (size_t i = 0; i < g_pending.size(); i++)
        if (g_pending[i].r.token == token) g_pending.erase(g_pending.begin() + (ptrdiff_t)i--);
    LeaveCriticalSection(&g_lock);
}
void WINAPI stop_callback(void*, uint64_t token) { forget(token); }
bool WINAPI unregister_callback(void*, uint64_t token, uint64_t) {
    forget(token);
    return true;
}
HRESULT WINAPI not_implemented_out(void*, void* a, void** out) {
    (void)a;
    if (out) *out = nullptr;
    return E_NOTIMPL;
}
HRESULT WINAPI create_dispatcher(void*, void** out) {
    if (out) *out = nullptr;
    return E_NOTIMPL;
}
HRESULT WINAPI find_by_id(void*, const uint8_t* id, void** out) {
    if (!id || !out) return E_INVALIDARG;
    for (Device& d : g_devices)
        if (memcmp(d.info.id, id, 32) == 0) {
            *out = &d;
            return S_OK;
        }
    *out = nullptr;
    return kDeviceNotFound;
}
HRESULT WINAPI find_device(void*, const void*, void** out) {
    if (out) *out = nullptr;
    return kDeviceNotFound;
}
HRESULT WINAPI enable_oem_device(void*, uint16_t, uint16_t, uint8_t, uint8_t) { return S_OK; }
void WINAPI set_focus_policy(void*, uint32_t) {}
template <int Slot>
HRESULT WINAPI beyond(void*) {
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 2) lh::log("GameInput: method at 0x%x of an object not implemented", Slot);
    return E_NOTIMPL;
}

// ---- IGameInputDevice ---------------------------------------------------------------------------
const DeviceInfo* WINAPI device_info(Device* d) { return &d->info; }
uint32_t WINAPI device_status(Device* d) {
    const int i = index_of(d);
    return i >= 0 && g_slots[i].connected ? kStatusConnected : 0;
}
void WINAPI battery_state(Device*, uint8_t* out) {  // GameInputBatteryState: 4 floats, status (unknown = -1)
    if (!out) return;
    memset(out, 0, 16);
    const int32_t unknown = -1;
    memcpy(out + 16, &unknown, 4);
}
bool WINAPI false_bool(void*) { return false; }
void WINAPI set_rumble(Device*, const float*) {}

// ---- IGameInputReading ---------------------------------------------------------------------------
ULONG WINAPI reading_add_ref(Reading* r) { return (ULONG)InterlockedIncrement(&r->refs); }
ULONG WINAPI reading_release(Reading* r) {
    LONG left = InterlockedDecrement(&r->refs);
    if (left == 0) delete r;
    return (ULONG)left;
}
uint32_t WINAPI input_kind(Reading*) { return kGamepadKind; }
uint64_t WINAPI sequence_number(Reading* r, uint32_t kind) { return (kind & kGamepadKind) ? r->sequence : 0; }
uint64_t WINAPI reading_timestamp(Reading* r) { return r->timestamp; }
void WINAPI reading_device(Reading* r, Device** out) {
    if (out) *out = r->device;
}
bool WINAPI raw_report(void*, void** out) {
    if (out) *out = nullptr;
    return false;
}
size_t WINAPI nothing(void*) { return 0; }
bool WINAPI gamepad_state(Reading* r, PadState* out) {
    if (!out) return false;
    *out = r->pad;
    return true;
}

#define P(f) (const void*)&f
const void* const kInputVt[30] = {
    P(no_interface),      P(static_ref),       P(static_ref),         P(timestamp),           P(current_reading),
    P(next_reading),      P(previous_reading), P(temporal_reading),   P(register_reading),    P(register_device),
    P(register_button),   P(register_layout),  P(stop_callback),      P(unregister_callback), P(create_dispatcher),
    P(not_implemented_out), P(find_by_id),     P(find_device),        P(find_device),         P(find_device),
    P(enable_oem_device), P(set_focus_policy), P(beyond<0xb0>),       P(beyond<0xb8>),        P(beyond<0xc0>),
    P(beyond<0xc8>),      P(beyond<0xd0>),     P(beyond<0xd8>),       P(beyond<0xe0>),        P(beyond<0xe8>)};
const void* const kDeviceVt[29] = {
    P(no_interface),   P(static_ref),     P(static_ref),     P(device_info),    P(device_status),  P(battery_state),
    P(beyond<0x30>),   P(false_bool),     P(beyond<0x40>),   P(beyond<0x48>),   P(set_rumble),     P(beyond<0x58>),
    P(beyond<0x60>),   P(beyond<0x68>),   P(beyond<0x70>),   P(beyond<0x78>),   P(beyond<0x80>),   P(beyond<0x88>),
    P(beyond<0x90>),   P(beyond<0x98>),   P(false_bool),     P(beyond<0xa8>),   P(beyond<0xb0>),   P(beyond<0xb8>),
    P(beyond<0xc0>),   P(beyond<0xc8>),   P(beyond<0xd0>),   P(beyond<0xd8>),   P(beyond<0xe0>)};
const void* const kReadingVt[33] = {
    P(no_interface),   P(reading_add_ref), P(reading_release), P(input_kind),      P(sequence_number), P(reading_timestamp),
    P(reading_device), P(raw_report),      P(nothing),         P(nothing),         P(nothing),         P(nothing),
    P(nothing),        P(nothing),         P(nothing),         P(nothing),         P(false_bool),      P(nothing),
    P(nothing),        P(false_bool),      P(false_bool),      P(false_bool),      P(gamepad_state),   P(false_bool),
    P(false_bool),     P(beyond<0xc8>),    P(beyond<0xd0>),    P(beyond<0xd8>),    P(beyond<0xe0>),    P(beyond<0xe8>),
    P(beyond<0xf0>),   P(beyond<0xf8>),    P(beyond<0x100>)};
#undef P

void start() {
    static volatile LONG once = 0;
    if (InterlockedExchange(&once, 1)) return;
    InitializeCriticalSection(&g_lock);
    for (int i = 0; i < kDevices; i++) {
        Device& d = g_devices[i];
        d.vtable = kDeviceVt;
        d.index = i;
        d.info = DeviceInfo{};
        d.info.size = sizeof(DeviceInfo);
        memcpy(d.info.id, "lockhart", 8);
        d.info.id[31] = (uint8_t)(i + 1);
        memcpy(d.info.rootId, d.info.id, 32);
        d.info.supportedInput = kGamepadKind;
        d.info.rumbleMotors = 0x3;
    }
    now_us();
    if (HANDLE h = CreateThread(nullptr, 0, poll, nullptr, 0, nullptr)) CloseHandle(h);
    Sleep(20);  // the first poll: the pads are there before the game's first enumeration
}

HMODULE real_gameinput() {
    static HMODULE m = [] {
        wchar_t path[MAX_PATH];
        GetSystemDirectoryW(path, MAX_PATH);
        wcscat_s(path, L"\\GameInput.dll");
        HMODULE h = LoadLibraryW(path);
        if (!h) lh::log("GameInput: PC runtime not found (%ls)", path);
        return h;
    }();
    return m;
}
}  // namespace

LH_EXPORT(lh_GameInputCreate, "#1")
LH_EXPORT(lh_GameInputCreate, "GameInputCreate")
extern "C" HRESULT WINAPI lh_GameInputCreate(void** out) {
    if (!out) return E_INVALIDARG;
    start();
    *out = &g_object;
    lh::log("GameInputCreate -> Lockhart's GameInput (keyboard pad: Enter/Space = A, Backspace = B, Esc = Start, arrows, "
            "WASD, Q/E, Z/C; XInput pads too)");
    return S_OK;
}

LH_EXPORT(lh_GameInputInitialize, "GameInputInitialize")
extern "C" HRESULT WINAPI lh_GameInputInitialize(const void* riid, void** out) {
    typedef HRESULT(WINAPI * Fn)(const void*, void**);
    static Fn real = real_gameinput() ? (Fn)GetProcAddress(real_gameinput(), "GameInputInitialize") : nullptr;
    if (!real) {
        if (out) *out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT hr = real(riid, out);
    lh::log("GameInputInitialize -> 0x%08lX", (unsigned long)hr);
    return hr;
}
