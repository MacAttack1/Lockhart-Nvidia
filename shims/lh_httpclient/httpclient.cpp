// lh_httpclient - offline replacement for libHttpClient.GDK.dll (Xbox Live HTTP layer).
//
// Signatures follow the public, MIT-licensed headers at github.com/microsoft/libHttpClient
// (Include/httpClient/httpClient.h, httpProvider.h, trace.h, pal.h).
//
// Behaviour: call objects are real (every setter/getter works and stores its value), but
// HCHttpCallPerformAsync fails synchronously with E_HC_NO_NETWORK. By XAsync rules a
// synchronous failure means the completion callback never runs, so callers treat Xbox Live
// as offline instead of waiting forever. The game's own online code uses WinHTTP directly.
#include "stub_runtime.h"
#include <string>
#include <utility>
#include <cstring>
#include <new>
#include <vector>

namespace {

constexpr HRESULT E_HC_NOT_INITIALISED = (HRESULT)0x89235001;
constexpr HRESULT E_HC_ALREADY_INITIALISED = (HRESULT)0x89235004;
constexpr HRESULT E_HC_NO_NETWORK = (HRESULT)0x89235006;

struct Call {
    volatile LONG refs = 1;
    std::string method, url;
    std::vector<uint8_t> body;
    std::vector<std::pair<std::string, std::string>> headers;
    bool retryAllowed = true;
    uint32_t retryCacheId = 0, timeout = 30, retryDelay = 2, timeoutWindow = 20;
    bool tracing = false;
};

struct Defaults {
    bool retryAllowed = true;
    uint32_t timeout = 30, retryDelay = 2, timeoutWindow = 20;
} g_defaults;

bool g_initialized = false;
volatile LONG g_loggedPerform = 0;

Call* C(void* h) { return static_cast<Call*>(h); }

}  // namespace

// ---------------------------------------------------------------- lifetime
LH_EXPORT(lh_HCInitialize, "HCInitialize")
extern "C" HRESULT lh_HCInitialize(void* /*HCInitArgs*/) noexcept {
    if (g_initialized) return E_HC_ALREADY_INITIALISED;
    g_initialized = true;
    lh::log("libHttpClient: initialised in offline mode (Xbox Live requests will report no network)");
    return S_OK;
}

LH_EXPORT(lh_HCCleanupAsync, "HCCleanupAsync")
extern "C" HRESULT lh_HCCleanupAsync(void* /*XAsyncBlock*/) noexcept {
    // Fail synchronously so the caller never waits for a completion that won't come.
    g_initialized = false;
    return E_HC_NOT_INITIALISED;
}

// ---------------------------------------------------------------- call handles
LH_EXPORT(lh_HCHttpCallCreate, "HCHttpCallCreate")
extern "C" HRESULT lh_HCHttpCallCreate(void** call) noexcept {
    if (!call) return E_INVALIDARG;
    auto c = new (std::nothrow) Call();
    if (!c) return E_OUTOFMEMORY;
    c->retryAllowed = g_defaults.retryAllowed;
    c->timeout = g_defaults.timeout;
    c->retryDelay = g_defaults.retryDelay;
    c->timeoutWindow = g_defaults.timeoutWindow;
    *call = c;
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallDuplicateHandle, "HCHttpCallDuplicateHandle")
extern "C" void* lh_HCHttpCallDuplicateHandle(void* call) noexcept {
    if (!call) return nullptr;
    InterlockedIncrement(&C(call)->refs);
    return call;
}

LH_EXPORT(lh_HCHttpCallCloseHandle, "HCHttpCallCloseHandle")
extern "C" HRESULT lh_HCHttpCallCloseHandle(void* call) noexcept {
    if (!call) return E_INVALIDARG;
    if (InterlockedDecrement(&C(call)->refs) == 0) delete C(call);
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallPerformAsync, "HCHttpCallPerformAsync")
extern "C" HRESULT lh_HCHttpCallPerformAsync(void* call, void* /*XAsyncBlock*/) noexcept {
    if (!call) return E_INVALIDARG;
    if (InterlockedIncrement(&g_loggedPerform) <= 20)
        lh::log("libHttpClient: offline, refusing %s %s", C(call)->method.c_str(), C(call)->url.c_str());
    return E_HC_NO_NETWORK;
}

LH_EXPORT(lh_HCHttpCallGetRequestUrl, "HCHttpCallGetRequestUrl")
extern "C" HRESULT lh_HCHttpCallGetRequestUrl(void* call, const char** url) noexcept {
    if (!call || !url) return E_INVALIDARG;
    *url = C(call)->url.c_str();
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallSetTracing, "HCHttpCallSetTracing")
extern "C" HRESULT lh_HCHttpCallSetTracing(void* call, bool trace) noexcept {
    if (!call) return E_INVALIDARG;
    C(call)->tracing = trace;
    return S_OK;
}

// ---------------------------------------------------------------- request
LH_EXPORT(lh_HCHttpCallRequestSetUrl, "HCHttpCallRequestSetUrl")
extern "C" HRESULT lh_HCHttpCallRequestSetUrl(void* call, const char* method, const char* url) noexcept {
    if (!call || !method || !url) return E_INVALIDARG;
    C(call)->method = method;
    C(call)->url = url;
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallRequestGetUrl, "HCHttpCallRequestGetUrl")
extern "C" HRESULT lh_HCHttpCallRequestGetUrl(void* call, const char** method, const char** url) noexcept {
    if (!call || !method || !url) return E_INVALIDARG;
    *method = C(call)->method.c_str();
    *url = C(call)->url.c_str();
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallRequestSetRequestBodyBytes, "HCHttpCallRequestSetRequestBodyBytes")
extern "C" HRESULT lh_HCHttpCallRequestSetRequestBodyBytes(void* call, const uint8_t* bytes, uint32_t size) noexcept {
    if (!call || (!bytes && size)) return E_INVALIDARG;
    C(call)->body.assign(bytes, bytes + size);
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallRequestSetRequestBodyString, "HCHttpCallRequestSetRequestBodyString")
extern "C" HRESULT lh_HCHttpCallRequestSetRequestBodyString(void* call, const char* str) noexcept {
    if (!call || !str) return E_INVALIDARG;
    C(call)->body.assign((const uint8_t*)str, (const uint8_t*)str + strlen(str));
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallRequestGetRequestBodyBytes, "HCHttpCallRequestGetRequestBodyBytes")
extern "C" HRESULT lh_HCHttpCallRequestGetRequestBodyBytes(void* call, const uint8_t** bytes, uint32_t* size) noexcept {
    if (!call || !bytes || !size) return E_INVALIDARG;
    *bytes = C(call)->body.empty() ? nullptr : C(call)->body.data();
    *size = (uint32_t)C(call)->body.size();
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallRequestSetHeader, "HCHttpCallRequestSetHeader")
extern "C" HRESULT lh_HCHttpCallRequestSetHeader(void* call, const char* name, const char* value, bool) noexcept {
    if (!call || !name || !value) return E_INVALIDARG;
    for (auto& h : C(call)->headers)
        if (_stricmp(h.first.c_str(), name) == 0) {
            h.second = value;
            return S_OK;
        }
    C(call)->headers.emplace_back(name, value);
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallRequestGetNumHeaders, "HCHttpCallRequestGetNumHeaders")
extern "C" HRESULT lh_HCHttpCallRequestGetNumHeaders(void* call, uint32_t* n) noexcept {
    if (!call || !n) return E_INVALIDARG;
    *n = (uint32_t)C(call)->headers.size();
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallRequestGetHeaderAtIndex, "HCHttpCallRequestGetHeaderAtIndex")
extern "C" HRESULT lh_HCHttpCallRequestGetHeaderAtIndex(void* call, uint32_t i, const char** name, const char** value) noexcept {
    if (!call || !name || !value || i >= C(call)->headers.size()) return E_INVALIDARG;
    *name = C(call)->headers[i].first.c_str();
    *value = C(call)->headers[i].second.c_str();
    return S_OK;
}

// Setters/getters whose call handle is optional: nullptr means "the default for future calls".
#define LH_OPT_U32(Name, field)                                                                    \
    LH_EXPORT(lh_HCHttpCallRequestSet##Name, "HCHttpCallRequestSet" #Name)                        \
    extern "C" HRESULT lh_HCHttpCallRequestSet##Name(void* call, uint32_t v) noexcept {           \
        (call ? C(call)->field : g_defaults.field) = v;                                            \
        return S_OK;                                                                               \
    }                                                                                              \
    LH_EXPORT(lh_HCHttpCallRequestGet##Name, "HCHttpCallRequestGet" #Name)                        \
    extern "C" HRESULT lh_HCHttpCallRequestGet##Name(void* call, uint32_t* v) noexcept {          \
        if (!v) return E_INVALIDARG;                                                               \
        *v = call ? C(call)->field : g_defaults.field;                                             \
        return S_OK;                                                                               \
    }
// The generator reads LH_EXPORT lines literally, so the macro-made exports are listed here too:
LH_EXPORT(lh_HCHttpCallRequestSetTimeout, "HCHttpCallRequestSetTimeout")
LH_EXPORT(lh_HCHttpCallRequestGetTimeout, "HCHttpCallRequestGetTimeout")
LH_EXPORT(lh_HCHttpCallRequestSetRetryDelay, "HCHttpCallRequestSetRetryDelay")
LH_EXPORT(lh_HCHttpCallRequestGetRetryDelay, "HCHttpCallRequestGetRetryDelay")
LH_EXPORT(lh_HCHttpCallRequestSetTimeoutWindow, "HCHttpCallRequestSetTimeoutWindow")
LH_EXPORT(lh_HCHttpCallRequestGetTimeoutWindow, "HCHttpCallRequestGetTimeoutWindow")
LH_OPT_U32(Timeout, timeout)
LH_OPT_U32(RetryDelay, retryDelay)
LH_OPT_U32(TimeoutWindow, timeoutWindow)

LH_EXPORT(lh_HCHttpCallRequestSetRetryAllowed, "HCHttpCallRequestSetRetryAllowed")
extern "C" HRESULT lh_HCHttpCallRequestSetRetryAllowed(void* call, bool v) noexcept {
    (call ? C(call)->retryAllowed : g_defaults.retryAllowed) = v;
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallRequestGetRetryAllowed, "HCHttpCallRequestGetRetryAllowed")
extern "C" HRESULT lh_HCHttpCallRequestGetRetryAllowed(void* call, bool* v) noexcept {
    if (!v) return E_INVALIDARG;
    *v = call ? C(call)->retryAllowed : g_defaults.retryAllowed;
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallRequestSetRetryCacheId, "HCHttpCallRequestSetRetryCacheId")
extern "C" HRESULT lh_HCHttpCallRequestSetRetryCacheId(void* call, uint32_t v) noexcept {
    if (!call) return S_OK;  // no global default exists for the cache id
    C(call)->retryCacheId = v;
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallRequestGetRetryCacheId, "HCHttpCallRequestGetRetryCacheId")
extern "C" HRESULT lh_HCHttpCallRequestGetRetryCacheId(void* call, uint32_t* v) noexcept {
    if (!call || !v) return E_INVALIDARG;
    *v = C(call)->retryCacheId;
    return S_OK;
}

// ---------------------------------------------------------------- response (never performed: empty)
LH_EXPORT(lh_HCHttpCallResponseGetResponseString, "HCHttpCallResponseGetResponseString")
extern "C" HRESULT lh_HCHttpCallResponseGetResponseString(void* call, const char** s) noexcept {
    if (!call || !s) return E_INVALIDARG;
    *s = "";
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallResponseGetResponseBodyBytesSize, "HCHttpCallResponseGetResponseBodyBytesSize")
extern "C" HRESULT lh_HCHttpCallResponseGetResponseBodyBytesSize(void* call, size_t* n) noexcept {
    if (!call || !n) return E_INVALIDARG;
    *n = 0;
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallResponseGetResponseBodyBytes, "HCHttpCallResponseGetResponseBodyBytes")
extern "C" HRESULT lh_HCHttpCallResponseGetResponseBodyBytes(void* call, size_t, uint8_t*, size_t* used) noexcept {
    if (!call) return E_INVALIDARG;
    if (used) *used = 0;
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallResponseGetStatusCode, "HCHttpCallResponseGetStatusCode")
extern "C" HRESULT lh_HCHttpCallResponseGetStatusCode(void* call, uint32_t* code) noexcept {
    if (!call || !code) return E_INVALIDARG;
    *code = 0;
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallResponseGetNetworkErrorCode, "HCHttpCallResponseGetNetworkErrorCode")
extern "C" HRESULT lh_HCHttpCallResponseGetNetworkErrorCode(void* call, HRESULT* err, uint32_t* platformErr) noexcept {
    if (!call || !err || !platformErr) return E_INVALIDARG;
    *err = E_HC_NO_NETWORK;
    *platformErr = 0;
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallResponseGetPlatformNetworkErrorMessage, "HCHttpCallResponseGetPlatformNetworkErrorMessage")
extern "C" HRESULT lh_HCHttpCallResponseGetPlatformNetworkErrorMessage(void* call, const char** msg) noexcept {
    if (!call || !msg) return E_INVALIDARG;
    *msg = "offline (Lockhart)";
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallResponseGetHeader, "HCHttpCallResponseGetHeader")
extern "C" HRESULT lh_HCHttpCallResponseGetHeader(void* call, const char* name, const char** value) noexcept {
    if (!call || !name || !value) return E_INVALIDARG;
    *value = nullptr;  // header not present
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallResponseGetNumHeaders, "HCHttpCallResponseGetNumHeaders")
extern "C" HRESULT lh_HCHttpCallResponseGetNumHeaders(void* call, uint32_t* n) noexcept {
    if (!call || !n) return E_INVALIDARG;
    *n = 0;
    return S_OK;
}

LH_EXPORT(lh_HCHttpCallResponseGetHeaderAtIndex, "HCHttpCallResponseGetHeaderAtIndex")
extern "C" HRESULT lh_HCHttpCallResponseGetHeaderAtIndex(void*, uint32_t, const char**, const char**) noexcept {
    return E_INVALIDARG;  // there are no response headers
}

// ---------------------------------------------------------------- tracing
LH_EXPORT(lh_HCSettingsGetTraceLevel, "HCSettingsGetTraceLevel")
extern "C" HRESULT lh_HCSettingsGetTraceLevel(uint32_t* level) noexcept {
    if (!level) return E_INVALIDARG;
    *level = 0;  // HCTraceLevel::Off
    return S_OK;
}

LH_EXPORT(lh_HCTraceImplMessage, "HCTraceImplMessage")
extern "C" void lh_HCTraceImplMessage(const void*, uint32_t, const char*, ...) noexcept {}

LH_EXPORT(lh_HCTraceSetEtwEnabled, "HCTraceSetEtwEnabled")
extern "C" void lh_HCTraceSetEtwEnabled(bool) noexcept {}
