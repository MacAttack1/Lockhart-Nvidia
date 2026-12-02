// lh_chad - replacement for chad.dll (XDSP: Xbox Series hardware convolution / FFT for audio).
//
// Public GDK reference (XDspAudio.h, docs.xbox.com), checked against the game's call sites:
//   HRESULT XDspConnectWithMaximumStreamLimit(float* baseBuffer, uint32_t baseBufferLength,
//           uint32_t aggregateImpulseResponseInSeconds, uint32_t maximumStreamCount,
//           uint32_t maximumChannelCount, XDspClientHandle* handle);            game+0x5b5262e
//   HRESULT XDspActivate(XDspClientHandle client, XDspActivationParameters* params,
//           XDspStatus** status, XDspStreamHandle* stream);                       game+0x11d475d
//   HRESULT XDspSubmitCommand(XDspStreamHandle stream, XDspCommand* command, uint32_t* sequence);
//   HRESULT XDspDeactivate(XDspStreamHandle stream);
//   HRESULT XDspDisconnect(XDspClientHandle client);
//   XDspStatus = { uint32 lastSubmittedCommandSequence, lastProcessedCommandSequence,
//                  firstFailedCommandSequence; HRESULT result }
//
// PC emulation: streams exist and every command counts as processed straight away (the
// status the game polls moves on), but no convolution/FFT is computed: the output block is
// left as it is. Reverb from this unit is therefore missing for now.
#include "stub_runtime.h"
#include <windows.h>
#include <new>

namespace {
struct XDspStatus {
    volatile uint32_t lastSubmitted, lastProcessed, firstFailed;
    volatile HRESULT result;
};
struct Stream {
    XDspStatus status{};
};
struct ClientTag {
    uint32_t streams = 0;
};
}  // namespace

LH_EXPORT(lh_XDspConnectWithMaximumStreamLimit, "XDspConnectWithMaximumStreamLimit")
extern "C" HRESULT WINAPI lh_XDspConnectWithMaximumStreamLimit(float* baseBuffer, uint32_t baseBufferLength,
                                                                uint32_t irSeconds, uint32_t maxStreams,
                                                                uint32_t maxChannels, ClientTag** handle) {
    if (!handle) return E_INVALIDARG;
    *handle = new (std::nothrow) ClientTag;
    if (!*handle) return E_OUTOFMEMORY;
    lh::log("XDsp: Connect(buffer %p, %u KB, IR %u s, %u streams, %u channels) - processing not emulated", baseBuffer,
            baseBufferLength >> 10, irSeconds, maxStreams, maxChannels);
    return S_OK;
}

LH_EXPORT(lh_XDspActivate, "XDspActivate")
extern "C" HRESULT WINAPI lh_XDspActivate(ClientTag* client, const void* params, XDspStatus** status, Stream** stream) {
    if (!client || !stream) return E_INVALIDARG;
    auto s = new (std::nothrow) Stream;  // kept for the life of the process: the game may read its status late
    if (!s) return E_OUTOFMEMORY;
    client->streams++;
    if (status) *status = &s->status;
    *stream = s;
    (void)params;
    return S_OK;
}

LH_EXPORT(lh_XDspSubmitCommand, "XDspSubmitCommand")
extern "C" HRESULT WINAPI lh_XDspSubmitCommand(Stream* s, const void* command, uint32_t* sequence) {
    if (!s || !command) return E_INVALIDARG;
    uint32_t seq = (uint32_t)InterlockedIncrement((volatile LONG*)&s->status.lastSubmitted);
    InterlockedExchange((volatile LONG*)&s->status.lastProcessed, (LONG)seq);
    if (sequence) *sequence = seq;
    return S_OK;
}

LH_EXPORT(lh_XDspDeactivate, "XDspDeactivate")
extern "C" HRESULT WINAPI lh_XDspDeactivate(Stream* s) { return s ? S_OK : E_INVALIDARG; }

LH_EXPORT(lh_XDspDisconnect, "XDspDisconnect")
extern "C" HRESULT WINAPI lh_XDspDisconnect(ClientTag* client) { return client ? S_OK : E_INVALIDARG; }
