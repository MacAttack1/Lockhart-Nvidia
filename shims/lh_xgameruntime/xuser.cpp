// XUser: one offline local user, signed in, never a guest, with every privilege - so the game
// does not open the Xbox sign-in window (the PC runtime's XUserAddAsync shows it, and without an
// Xbox account there is nobody to sign in). After VIctory's victory-hle modules/xuser.rs: the same
// provider and interface ids, the same method slots, the same answers.
//
// The game asks QueryApiImpl for the user area's object and calls one method; xgameruntime.cpp
// answers these ids with the objects here instead of the PC runtime's. Asynchronous calls (adding
// the user, tokens, pictures, privileges) complete through the PC runtime's own XAsync object
// (provider 073B7DCB-..., asked for the same way), so the game's task queues and async blocks
// stay the runtime's: XAsyncBegin with a provider that completes during its Begin step.
//
// Not covered: other runtime areas that take a user handle (saves, Xbox Live) would get this
// user, which the PC runtime does not know; none of them is asked for so far. LH_XUSER=real
// keeps the PC runtime's user (and its sign-in window).
#include "stub_runtime.h"
#include <cstring>

namespace {
struct Guid {
    uint32_t a;
    uint16_t b, c;
    uint8_t d[8];
    bool operator==(const Guid& o) const { return memcmp(this, &o, 16) == 0; }
};
const Guid kUserProvider{0x01acd177, 0x91f9, 0x4763, {0xa3, 0x8e, 0xcc, 0xbb, 0x55, 0xce, 0x32, 0xe0}};
const Guid kUserIid{0xeb9bf948, 0x18dc, 0x4d82, {0xbb, 0xcc, 0x40, 0xe0, 0xa8, 0x09, 0xc4, 0xc0}};
const Guid kGamertagIid{0xcef4fac0, 0x7676, 0x4a94, {0xa1, 0x19, 0x4c, 0x43, 0xf9, 0xeb, 0x5b, 0x74}};
const Guid kDeviceProvider{0x7d824997, 0x10dc, 0x45ab, {0x86, 0xb7, 0x27, 0x37, 0x76, 0x7c, 0x0b, 0xf1}};
const Guid kDeviceIid{0x0cc6a956, 0xe7e1, 0x4fdf, {0x93, 0x41, 0x9d, 0x5d, 0xa6, 0x49, 0xeb, 0xc8}};
const Guid kAsyncProvider{0x073b7dcb, 0x1fcf, 0x4030, {0x94, 0xbe, 0xe3, 0xc9, 0xeb, 0x62, 0x34, 0x28}};

constexpr HRESULT kUserNotFound = (HRESULT)0x89245104, kFailedToGetToken = (HRESULT)0x89245111,
                  kDeferralNotAvailable = (HRESULT)0x89245103, kNotSufficientBuffer = (HRESULT)0x8007007A;
constexpr uint64_t kXuid = 0x0009000000000001ull, kLocalId = 1;
const char kGamertag[] = "Player";

struct User {
    uint64_t marker;
};
User g_user{0x4c4f434b48415254ull};  // the only user; a handle is its address
User* user() { return &g_user; }

struct Object {
    const void* const* vtable;
};

// ---- the PC runtime's XAsync, for completing our async calls --------------------------------
struct ProviderData {
    void* block;
    size_t bufferSize;
    void* buffer;
    void* context;
};
typedef HRESULT(WINAPI* Provider)(uint32_t op, const ProviderData* data);
typedef uint64_t (*QueryFn)(uint64_t, uint64_t, uint64_t, uint64_t);
QueryFn g_realQuery;
void** async_object() {
    static void** obj = [] {
        void* o = nullptr;
        if (g_realQuery) g_realQuery((uint64_t)&kAsyncProvider, (uint64_t)&kAsyncProvider, (uint64_t)&o, 0);
        if (!o) lh::log("XUser: the PC runtime's XAsync object is not available - user calls will fail");
        return (void**)o;
    }();
    return obj;
}
template <class F>
F async_slot(size_t offset) {
    void** o = async_object();
    return o ? (F)((void**)*o)[offset / 8] : nullptr;
}
HRESULT async_begin(void* block, void* context, const void* identity, Provider p) {
    typedef HRESULT(WINAPI * Begin)(void*, void*, void*, const void*, const char*, Provider);
    auto f = async_slot<Begin>(0x38);
    return f ? f(async_object(), block, context, identity, nullptr, p) : E_FAIL;
}
void async_complete(void* block, HRESULT hr, size_t size) {
    typedef void(WINAPI * Complete)(void*, void*, HRESULT, size_t);
    if (auto f = async_slot<Complete>(0x50)) f(async_object(), block, hr, size);
}
HRESULT async_result(void* block, const void* identity, size_t size, void* buffer, size_t* used) {
    typedef HRESULT(WINAPI * Result)(void*, void*, const void*, size_t, void*, size_t*);
    auto f = async_slot<Result>(0x58);
    return f ? f(async_object(), block, identity, size, buffer, used) : E_FAIL;
}
HRESULT async_result_size(void* block, size_t* size) {
    typedef HRESULT(WINAPI * Size)(void*, void*, size_t*);
    auto f = async_slot<Size>(0x20);
    return f ? f(async_object(), block, size) : E_FAIL;
}
constexpr uint32_t kBegin = 0, kGetResult = 2;
// Done at once with `hr` (passed as the context) and no result bytes.
HRESULT WINAPI finished_provider(uint32_t op, const ProviderData* d) {
    if (op == kBegin) async_complete(d->block, (HRESULT)(intptr_t)d->context, 0);
    return S_OK;
}
HRESULT finished(void* block, const void* identity, HRESULT hr) {
    return async_begin(block, (void*)(intptr_t)hr, identity, finished_provider);
}
const char kAdd = 0, kResolve = 0, kToken = 0, kPicture = 0;  // identities (their addresses)
HRESULT WINAPI add_provider(uint32_t op, const ProviderData* d) {
    if (op == kBegin) async_complete(d->block, S_OK, sizeof(User*));
    if (op == kGetResult && d->buffer && d->bufferSize >= sizeof(User*)) *(User**)d->buffer = user();
    return S_OK;
}

template <class T>
HRESULT put(T* out, T v) {
    if (!out) return E_INVALIDARG;
    *out = v;
    return S_OK;
}
HRESULT put_string(const char* s, size_t size, char* buffer, size_t* used) {
    const size_t need = strlen(s) + 1;
    if (used) *used = need;
    if (!buffer || size < need) return kNotSufficientBuffer;
    memcpy(buffer, s, need);
    return S_OK;
}

// ---- the user area ----------------------------------------------------------------------------
HRESULT WINAPI no_interface(void*, const void*, void** out) {
    if (out) *out = nullptr;
    return E_NOINTERFACE;
}
ULONG WINAPI static_ref(void*) { return 1; }
HRESULT WINAPI duplicate(void*, User*, User** out) { return put(out, user()); }
void WINAPI close_handle(void*, User*) {}
int32_t WINAPI compare(void*, User* a, User* b) { return a != b; }
HRESULT WINAPI max_users(void*, uint32_t* out) { return put(out, 1u); }
HRESULT WINAPI add_async(void*, uint32_t options, void* block) {
    lh::log("XUser: XUserAddAsync(options 0x%x) -> the offline local user \"%s\" (no sign-in window)", options, kGamertag);
    return async_begin(block, nullptr, &kAdd, add_provider);
}
HRESULT WINAPI add_result(void*, void* block, User** out) { return async_result(block, &kAdd, sizeof(User*), out, nullptr); }
HRESULT WINAPI get_local_id(void*, User*, uint64_t* out) { return put(out, kLocalId); }
HRESULT WINAPI find_by_local_id(void*, uint64_t id, User** out) { return id == kLocalId ? put(out, user()) : kUserNotFound; }
HRESULT WINAPI get_id(void*, User*, uint64_t* out) { return put(out, kXuid); }
HRESULT WINAPI find_by_id(void*, uint64_t id, User** out) { return id == kXuid ? put(out, user()) : kUserNotFound; }
HRESULT WINAPI get_is_guest(void*, User*, bool* out) { return put(out, false); }
HRESULT WINAPI get_state(void*, User*, uint32_t* out) { return put(out, 0u); }  // 0: signed in
HRESULT WINAPI get_gamertag(void*, User*, uint32_t component, size_t size, char* buffer, size_t* used) {
    return put_string(component == 2 /* modern suffix */ ? "" : kGamertag, size, buffer, used);
}
HRESULT WINAPI picture_async(void*, User*, uint32_t, void* block) { return finished(block, &kPicture, E_FAIL); }
HRESULT WINAPI result_size(void*, void* block, size_t* out) { return async_result_size(block, out); }
HRESULT WINAPI picture_result(void*, void* block, size_t size, void* buffer, size_t* used) {
    return async_result(block, &kPicture, size, buffer, used);
}
HRESULT WINAPI get_age_group(void*, User*, uint32_t* out) { return put(out, 3u); }  // adult
HRESULT WINAPI check_privilege(void*, User*, uint32_t, uint32_t, bool* has, uint32_t* reason) {
    if (reason) *reason = 0;
    return put(has, true);
}
HRESULT WINAPI resolve_privilege_async(void*, User*, uint32_t, uint32_t, void* block) { return finished(block, &kResolve, S_OK); }
HRESULT WINAPI resolve_result(void*, void* block) { return async_result(block, &kResolve, 0, nullptr, nullptr); }
HRESULT WINAPI token_async(void*, User*, uint32_t, const void*, const void*, size_t, const void*, size_t, const void*, void* block) {
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 4) lh::log("XUser: token request - offline (fails as the service would without a network)");
    return finished(block, &kToken, kFailedToGetToken);
}
HRESULT WINAPI token_result(void*, void* block, size_t size, void* buffer, void** data, size_t* used) {
    if (data) *data = nullptr;
    return async_result(block, &kToken, size, buffer, used);
}
HRESULT WINAPI resolve_issue_async(void*, User*, const void*, void* block) { return finished(block, &kResolve, S_OK); }
HRESULT WINAPI register_event(void*, void*, void*, void*, uint64_t* out) {
    static volatile LONG64 next = 1;
    return put(out, (uint64_t)InterlockedIncrement64(&next));
}
bool WINAPI unregister_event(void*, uint64_t, bool) { return true; }
HRESULT WINAPI sign_out_deferral(void*, void** out) {
    if (out) *out = nullptr;
    return kDeferralNotAvailable;
}
void WINAPI close_deferral(void*, void*) {}
HRESULT WINAPI add_by_id_async(void* self, uint64_t id, void* block) {
    return id == kXuid ? add_async(self, 0, block) : finished(block, &kAdd, kUserNotFound);
}
HRESULT WINAPI find_for_device(void*, const void* device, User** out) {
    return device ? put(out, user()) : E_INVALIDARG;  // every device is the user's
}
template <int Slot>
HRESULT WINAPI missing(void*) {
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 2) lh::log("XUser: method at 0x%x not implemented", Slot * 8);
    return E_NOTIMPL;
}

#define P(f) (const void*)&f
const void* const kUserVt[47] = {
    P(no_interface),     P(static_ref),         P(static_ref),
    P(duplicate),        P(close_handle),       P(compare),            // 0x18 0x20 0x28
    P(max_users),        P(add_async),          P(add_result),         // 0x30 0x38 0x40
    P(get_local_id),     P(find_by_local_id),   P(get_id),             // 0x48 0x50 0x58
    P(find_by_id),       P(get_is_guest),       P(get_state),          // 0x60 0x68 0x70
    P(get_gamertag),     P(picture_async),      P(result_size),        // 0x78 0x80 0x88
    P(picture_result),   P(get_age_group),      P(check_privilege),    // 0x90 0x98 0xa0
    P(resolve_privilege_async), P(resolve_result), P(token_async),     // 0xa8 0xb0 0xb8
    P(result_size),      P(token_result),       P(token_async),        // 0xc0 0xc8 0xd0 (UTF-16)
    P(result_size),      P(token_result),       P(resolve_issue_async),  // 0xd8 0xe0 0xe8
    P(resolve_result),   P(resolve_issue_async), P(resolve_result),    // 0xf0 0xf8 0x100
    P(register_event),   P(unregister_event),   P(sign_out_deferral),  // 0x108 0x110 0x118
    P(close_deferral),   P(add_by_id_async),    P(add_result),         // 0x120 0x128 0x130
    P(missing<39>),      P(missing<40>),        P(missing<41>),        P(missing<42>),
    P(missing<43>),      P(missing<44>),        P(missing<45>),        P(missing<46>)};
const void* const kGamertagVt[12] = {P(no_interface), P(static_ref), P(static_ref), P(get_gamertag),
                                     P(missing<4>),   P(missing<5>),  P(missing<6>),  P(missing<7>),
                                     P(missing<8>),   P(missing<9>),  P(missing<10>), P(missing<11>)};
const void* const kDeviceVt[19] = {P(no_interface),    P(static_ref),     P(static_ref),     P(find_for_device), P(register_event),
                                   P(unregister_event), P(missing<6>),    P(register_event), P(unregister_event), P(missing<9>),
                                   P(missing<10>),     P(missing<11>),    P(missing<12>),    P(missing<13>),     P(missing<14>),
                                   P(missing<15>),     P(missing<16>),    P(missing<17>),    P(missing<18>)};
#undef P
Object g_userObject{kUserVt}, g_gamertagObject{kGamertagVt}, g_deviceObject{kDeviceVt};
}  // namespace

// Called by xgameruntime.cpp's QueryApiImpl first: the user areas are answered here.
bool lh_xuser_query(const void* provider, const void* iid, void** out, uint64_t (*realQuery)(uint64_t, uint64_t, uint64_t, uint64_t)) {
    static const bool real = [] {
        char v[8] = {};
        bool r = GetEnvironmentVariableA("LH_XUSER", v, sizeof(v)) && _stricmp(v, "real") == 0;
        lh::log("XUser: %s", r ? "the PC runtime's (LH_XUSER=real; it may ask to sign in)" : "Lockhart's offline local user");
        return r;
    }();
    if (real || !provider || !iid || !out || IsBadReadPtr(provider, 16) || IsBadReadPtr(iid, 16)) return false;
    g_realQuery = realQuery;
    const Guid& p = *(const Guid*)provider;
    const Guid& i = *(const Guid*)iid;
    Object* o = nullptr;
    if (p == kUserProvider && (i == kUserIid || i == kUserProvider)) o = &g_userObject;
    else if (p == kUserProvider && i == kGamertagIid) o = &g_gamertagObject;
    else if (p == kDeviceProvider && i == kDeviceIid) o = &g_deviceObject;
    if (!o) return false;
    *out = o;
    return true;
}
