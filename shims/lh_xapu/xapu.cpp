// lh_xapu - replacement for xapu.dll (Xbox Series audio processing unit: hardware decode/convert,
// e.g. Opus, behind a command queue).
//
// Public GDK reference (xapu.h, docs.xbox.com), checked against the game's call sites:
//   HRESULT  XApuConnect(XApuConnectInputParameters* in, XApuConnectOutputParameters* out, XApuHandle* h);
//   HRESULT  XApuEnqueueCommand(XApuHandle h, XApuCommandId* command, uint32_t* totalCommandCount);
//   uint32_t XApuGetResultCount(XApuHandle h, uint32_t* totalResultCount);
//   HRESULT  XApuDequeueResult(XApuHandle h, XApuResult* result);   XAPU_E_PENDING_RESULTS if empty
//   HRESULT  XApuDisconnect(XApuHandle h);
//   XApuCommandId = { uint32 type, streamIndex, sequence, options; void* context }  (24 bytes)
//
// What the game does (game+0x5a87962, game+0x43aee50, game+0x4eaa840):
//   * input parameters are 24 bytes {1, 0x100, 2, 0x104000, 0, 1}; the output's first field is
//     the base data pointer, which the game then carves into stream buffers;
//   * it polls XApuGetResultCount and dequeues that many 0x50-byte results; each result starts
//     with the command's XApuCommandId, and for Process results it reads the dword at +0x34.
//
// PC emulation: every command completes at once with an all-zero result body (success, no
// decoded output), so the game's stream state machine keeps moving. Decoding itself is not
// emulated yet, so these streams are silent.
#include "stub_runtime.h"
#include <windows.h>
#include <cstring>
#include <deque>
#include <mutex>

namespace {
constexpr size_t kResultBytes = 0x50;
constexpr HRESULT XAPU_E_PENDING_RESULTS = (HRESULT)0x8000000A;  // E_PENDING

struct Result {
    uint8_t bytes[kResultBytes];
};
struct Client {
    std::mutex lock;
    std::deque<Result> results;
    uint32_t submitted = 0, completed = 0;
    void* baseData = nullptr;
};
}  // namespace

LH_EXPORT(lh_XApuConnect, "XApuConnect")
extern "C" HRESULT WINAPI lh_XApuConnect(const uint32_t* in, void** out, Client** handle) {
    if (!handle) return E_INVALIDARG;
    *handle = nullptr;
    uint64_t length = in ? in[3] : 0;
    if (length == 0 || length > (512ull << 20)) length = 16ull << 20;
    auto c = new (std::nothrow) Client;
    if (!c) return E_OUTOFMEMORY;
    c->baseData = VirtualAlloc(nullptr, (SIZE_T)length, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!c->baseData) {
        delete c;
        return E_OUTOFMEMORY;
    }
    if (out) out[0] = c->baseData;
    *handle = c;
    if (in)
        lh::log("XApu: Connect(%u, %u, %u, %u, %u, %u) -> base data %p (%llu KB); decoding not emulated (silent)", in[0],
                in[1], in[2], in[3], in[4], in[5], c->baseData, (unsigned long long)(length >> 10));
    return S_OK;
}

LH_EXPORT(lh_XApuEnqueueCommand, "XApuEnqueueCommand")
extern "C" HRESULT WINAPI lh_XApuEnqueueCommand(Client* c, const uint8_t* command, uint32_t* totalCommandCount) {
    if (!c || !command) return E_INVALIDARG;
    Result r{};
    memcpy(r.bytes, command, 24);  // the result carries the command's XApuCommandId
    std::lock_guard<std::mutex> l(c->lock);
    c->results.push_back(r);
    c->submitted++;
    if (totalCommandCount) *totalCommandCount = c->submitted;
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 12)
        lh::log("XApu: command type %u stream %u sequence %u options 0x%x", ((const uint32_t*)command)[0],
                ((const uint32_t*)command)[1], ((const uint32_t*)command)[2], ((const uint32_t*)command)[3]);
    return S_OK;
}

LH_EXPORT(lh_XApuGetResultCount, "XApuGetResultCount")
extern "C" uint32_t WINAPI lh_XApuGetResultCount(Client* c, uint32_t* totalResultCount) {
    if (!c) return 0;
    std::lock_guard<std::mutex> l(c->lock);
    if (totalResultCount) *totalResultCount = c->completed + (uint32_t)c->results.size();
    return (uint32_t)c->results.size();
}

LH_EXPORT(lh_XApuDequeueResult, "XApuDequeueResult")
extern "C" HRESULT WINAPI lh_XApuDequeueResult(Client* c, void* result) {
    if (!c || !result) return E_INVALIDARG;
    std::lock_guard<std::mutex> l(c->lock);
    if (c->results.empty()) return XAPU_E_PENDING_RESULTS;
    memcpy(result, c->results.front().bytes, kResultBytes);
    c->results.pop_front();
    c->completed++;
    return S_OK;
}

LH_EXPORT(lh_XApuDisconnect, "XApuDisconnect")
extern "C" HRESULT WINAPI lh_XApuDisconnect(Client* c) {
    if (!c) return E_INVALIDARG;
    // Keep the base data: the game may still touch stream buffers while it shuts down.
    std::lock_guard<std::mutex> l(c->lock);
    c->results.clear();
    return S_OK;
}
