// lh_xcrdapi - DirectStorage for the Xbox build, on top of ordinary Windows file reads.
//
// Layouts below come from the game's own call sites (game_scarlett_master.exe 1.0.2.1); slot
// numbers match the PC DirectStorage interfaces wherever the game's usage could be checked.
//
// Factory (DStorageGetFactory, IID {62959D11-D45F-4884-A0A3-F7862EA243AE}):
//   #4  OpenFile(const WCHAR* path, REFIID, void** file)               game+0x28c8c1e, +0x28c9d54
//   #5  CreateStatusArray(UINT32 capacity, PCSTR name, REFIID, void**)  game+0x28c9522
//   #8  staging buffer size (UINT32), called with 32 MB                  game+0x1d8e515
//   #10 CreateQueue(const QueueDesc*, REFIID, void** queue)             game+0x28c95c7
//       desc: +0 source type (u64), +8 capacity (u16), +0xA priority (i8), +0x10 name, +0x18 u64
// Queue: #3 EnqueueRequest(const Request*) game+0x28c9a0b, #8 Close game+0x28c9637;
//        #4 EnqueueStatus, #5 EnqueueSignal(fence, value), #6 Submit, #7 CancelRequestsWithTag,
//        #9 GetErrorEvent as on PC.
// File:  #3 Close, #4 GetFileInformation(BY_HANDLE_FILE_INFORMATION*) as on PC.
// Status array: #3 IsComplete(index) -> bool, #4 GetHResult(index) -> HRESULT as on PC.
// Request (0x40 bytes, built at game+0x28c99eb):
//   +0x00 options: low 8 bits = compression format (game sets 1 for compressed data = zlib),
//                  bit 22 (0x400000) = source is memory instead of a file
//   +0x08 destination pointer        +0x18 destination size (u32)
//   +0x20 source: file object or memory pointer
//   +0x28 file offset (u64)          +0x30 source size (u32)
//
// Requests are carried out immediately and synchronously on the calling thread. Every slot not
// listed here stays a probe: it logs the method number and caller and stops, so nothing is
// silently guessed.
#include "stub_runtime.h"
#include "probe.h"
#include "inflate.h"
#include "../../common/xboxpaths.h"
#include <cstdlib>
#include <vector>

namespace {

#pragma pack(push, 8)
struct Request {
    uint64_t options;
    uint8_t* dest;
    uint64_t reserved10;
    uint32_t destSize;
    uint32_t reserved1c;
    void* source;
    uint64_t offset;
    uint32_t srcSize;
    uint32_t reserved34;
    uint64_t reserved38;
};
struct QueueDesc {
    uint64_t sourceType;
    uint16_t capacity;
    int8_t priority;
    uint8_t pad[5];
    const char* name;
    uint64_t extra;
};
#pragma pack(pop)
static_assert(sizeof(Request) == 0x40, "request layout");
static_assert(offsetof(Request, destSize) == 0x18 && offsetof(Request, source) == 0x20 &&
              offsetof(Request, offset) == 0x28 && offsetof(Request, srcSize) == 0x30, "request offsets");
static_assert(offsetof(QueueDesc, name) == 0x10, "queue desc layout");

constexpr uint64_t kSourceMemory = 0x400000;
constexpr HRESULT E_DSTORAGE_DECOMPRESSION_ERROR = (HRESULT)0x89240009;  // reported to the game on bad data

// ---- per-object state (stored after the probe header, see probe_data)
struct FileData {
    HANDLE handle;
    volatile LONG refs;
    wchar_t path[512];
};
struct StatusEntry {
    volatile LONG complete;
    HRESULT hr;
};
struct StatusData {
    uint32_t capacity;
    StatusEntry* entries;
};
struct QueueData {
    SRWLOCK lock;
    HRESULT pending;  // first error since the last EnqueueStatus
    HANDLE errorEvent;
    char name[64];
};

template <class T> T* data(void* self) { return (T*)lh::probe_data(self); }

volatile LONG g_requestLogs = 0, g_errorLogs = 0, g_openLogs = 0;
volatile LONG64 g_bytesRead = 0, g_requests = 0;

void** g_fileVt;
void** g_statusVt;
void** g_queueVt;

// ------------------------------------------------------------------ file object
LONG WINAPI File_AddRef(void* self) { return InterlockedIncrement(&data<FileData>(self)->refs); }
LONG WINAPI File_Release(void* self) {
    FileData* f = data<FileData>(self);
    LONG r = InterlockedDecrement(&f->refs);
    if (r == 0) {
        HANDLE h = (HANDLE)InterlockedExchangePointer(&f->handle, INVALID_HANDLE_VALUE);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        // The object memory is kept (a few bytes per file) so a stale pointer can never crash.
    }
    return r;
}
void WINAPI File_Close(void* self) {
    FileData* f = data<FileData>(self);
    HANDLE h = (HANDLE)InterlockedExchangePointer(&f->handle, INVALID_HANDLE_VALUE);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
}
HRESULT WINAPI File_GetFileInformation(void* self, BY_HANDLE_FILE_INFORMATION* info) {
    FileData* f = data<FileData>(self);
    if (!info) return E_POINTER;
    if (f->handle == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE);
    return GetFileInformationByHandle(f->handle, info) ? S_OK : HRESULT_FROM_WIN32(GetLastError());
}

// ------------------------------------------------------------------ status array
bool WINAPI Status_IsComplete(void* self, uint32_t index) {
    StatusData* s = data<StatusData>(self);
    return index < s->capacity && s->entries[index].complete != 0;
}
HRESULT WINAPI Status_GetHResult(void* self, uint32_t index) {
    StatusData* s = data<StatusData>(self);
    if (index >= s->capacity) return E_INVALIDARG;
    return s->entries[index].complete ? s->entries[index].hr : E_PENDING;
}

// ------------------------------------------------------------------ reading
bool read_at(HANDLE h, uint64_t offset, uint8_t* dst, uint32_t size) {
    uint32_t done = 0;
    while (done < size) {
        OVERLAPPED ov{};
        uint64_t at = offset + done;
        ov.Offset = (DWORD)at;
        ov.OffsetHigh = (DWORD)(at >> 32);
        DWORD got = 0;
        if (!ReadFile(h, dst + done, size - done, &got, &ov) || got == 0) return false;
        done += got;
    }
    InterlockedAdd64(&g_bytesRead, size);
    return true;
}

HRESULT process(const Request& r) {
    const uint32_t format = (uint32_t)(r.options & 0xFF);
    const bool fromMemory = (r.options & kSourceMemory) != 0;
    InterlockedIncrement64(&g_requests);
    // Diagnostic (gameprobe.h): log every request made while the game reads a shader's bytes.
    static DWORD lazyTls = [] {
        char v[16] = {};
        return GetEnvironmentVariableA("LH_PROBE_TLS", v, sizeof(v)) ? (DWORD)strtoul(v, nullptr, 10) : TLS_OUT_OF_INDEXES;
    }();
    const bool lazy = lazyTls != TLS_OUT_OF_INDEXES && TlsGetValue(lazyTls);
    static volatile LONG lazyLogs = 0;
    if (lazy && InterlockedIncrement(&lazyLogs) <= 40)
        lh::log("dstorage request during a shader read: options 0x%llx %s offset 0x%llx size %u -> %p size %u", r.options,
                fromMemory ? "memory" : "file", r.offset, r.srcSize, r.dest, r.destSize);
    else if (InterlockedIncrement(&g_requestLogs) <= 12)
        lh::log("dstorage request: options 0x%llx %s offset 0x%llx size %u -> %p size %u", r.options,
                fromMemory ? "memory" : "file", r.offset, r.srcSize, r.dest, r.destSize);
    if (!r.dest || !r.source) return E_INVALIDARG;

    // Source bytes
    const uint8_t* src = nullptr;
    static thread_local std::vector<uint8_t> scratch;
    if (fromMemory) {
        src = (const uint8_t*)r.source;
    } else {
        FileData* f = data<FileData>(r.source);
        if (f->handle == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE);
        if (format == 0) {  // uncompressed: read straight into the destination
            uint32_t n = r.srcSize < r.destSize ? r.srcSize : r.destSize;
            if (!read_at(f->handle, r.offset, r.dest, n)) {
                HRESULT hr = HRESULT_FROM_WIN32(GetLastError() ? GetLastError() : ERROR_HANDLE_EOF);
                if (InterlockedIncrement(&g_errorLogs) <= 20)
                    lh::log("dstorage: read failed %ls @0x%llx size %u (0x%08lX)", f->path, r.offset, n, (unsigned long)hr);
                return hr;
            }
            return S_OK;
        }
        if (scratch.size() < r.srcSize) scratch.resize(r.srcSize);
        if (!read_at(f->handle, r.offset, scratch.data(), r.srcSize)) {
            HRESULT hr = HRESULT_FROM_WIN32(GetLastError() ? GetLastError() : ERROR_HANDLE_EOF);
            if (InterlockedIncrement(&g_errorLogs) <= 20)
                lh::log("dstorage: read failed %ls @0x%llx size %u (0x%08lX)", f->path, r.offset, r.srcSize, (unsigned long)hr);
            return hr;
        }
        src = scratch.data();
    }

    // Decode
    if (format == 0) {
        memcpy(r.dest, src, r.srcSize < r.destSize ? r.srcSize : r.destSize);
        return S_OK;
    }
    if (format == 1) {
        size_t written = 0;
        if (lh::inflate_any(src, r.srcSize, r.dest, r.destSize, &written)) {
            if (written != r.destSize && InterlockedIncrement(&g_errorLogs) <= 20)
                lh::log("dstorage: zlib produced %zu bytes, expected %u", written, r.destSize);
            return S_OK;
        }
        if (InterlockedIncrement(&g_errorLogs) <= 20)
            lh::log("dstorage: zlib decode FAILED (src %u -> dst %u), first bytes %02x %02x %02x %02x %02x %02x %02x %02x",
                    r.srcSize, r.destSize, src[0], src[1], src[2], src[3], src[4], src[5], src[6], src[7]);
        return E_DSTORAGE_DECOMPRESSION_ERROR;
    }
    static volatile LONG unknown = 0;
    if (InterlockedIncrement(&unknown) <= 10)
        lh::log("dstorage: compression format %u not supported yet (src %u -> dst %u), first bytes %02x %02x %02x %02x",
                format, r.srcSize, r.destSize, src[0], src[1], src[2], src[3]);
    return E_DSTORAGE_DECOMPRESSION_ERROR;
}

// ------------------------------------------------------------------ queue
void WINAPI Queue_EnqueueRequest(void* self, const Request* r) {
    QueueData* q = data<QueueData>(self);
    if (!r) return;
    HRESULT hr = process(*r);
    if (FAILED(hr)) {
        AcquireSRWLockExclusive(&q->lock);
        if (SUCCEEDED(q->pending)) q->pending = hr;
        ReleaseSRWLockExclusive(&q->lock);
        if (q->errorEvent) SetEvent(q->errorEvent);
    }
}
void WINAPI Queue_EnqueueStatus(void* self, void* statusArray, uint32_t index) {
    QueueData* q = data<QueueData>(self);
    if (!statusArray) return;
    StatusData* s = data<StatusData>(statusArray);
    if (index >= s->capacity) return;
    AcquireSRWLockExclusive(&q->lock);
    s->entries[index].hr = q->pending;
    q->pending = S_OK;
    ReleaseSRWLockExclusive(&q->lock);
    InterlockedExchange(&s->entries[index].complete, 1);
}
// Requests run synchronously, so by the time a signal is enqueued everything before it is done:
// signal the fence right away through its own Signal method (ID3D12Fence slot 10, implemented
// by the d3d12_xs replacement).
void WINAPI Queue_EnqueueSignal(void*, void* fence, uint64_t value) {
    if (!fence) return;
    typedef HRESULT(WINAPI * SignalFn)(void*, uint64_t);
    ((SignalFn)(*(void***)fence)[10])(fence, value);
}
void WINAPI Queue_Submit(void*) {}  // requests already ran when they were enqueued
void WINAPI Queue_CancelRequestsWithTag(void*, uint64_t, uint64_t) {}
void WINAPI Queue_Close(void* self) {
    lh::log("dstorage queue \"%s\" closed (%lld requests, %lld MB read so far)", data<QueueData>(self)->name,
            (long long)g_requests, (long long)(g_bytesRead >> 20));
}
HANDLE WINAPI Queue_GetErrorEvent(void* self) { return data<QueueData>(self)->errorEvent; }

// ------------------------------------------------------------------ factory
HRESULT WINAPI Factory_OpenFile(void*, const wchar_t* path, const void* /*riid*/, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!path) return E_INVALIDARG;
    std::wstring m;
    const wchar_t* p = lh::mapped(path, m);
    HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        lh::log("dstorage OpenFile(\"%ls\") FAILED error %lu", p, err);
        return HRESULT_FROM_WIN32(err);
    }
    void* obj = lh::make_probe_object("IDStorageFile (Xbox)", g_fileVt, sizeof(FileData));
    if (!obj) {
        CloseHandle(h);
        return E_OUTOFMEMORY;
    }
    FileData* f = data<FileData>(obj);
    f->handle = h;
    f->refs = 1;
    wcsncpy_s(f->path, p, _TRUNCATE);
    if (InterlockedIncrement(&g_openLogs) <= 50) lh::log("dstorage OpenFile(\"%ls\") ok", p);
    *out = obj;
    return S_OK;
}

HRESULT WINAPI Factory_CreateStatusArray(void*, uint32_t capacity, const char* name, const void*, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (capacity == 0) return E_INVALIDARG;
    void* obj = lh::make_probe_object("IDStorageStatusArray (Xbox)", g_statusVt, sizeof(StatusData));
    if (!obj) return E_OUTOFMEMORY;
    StatusData* s = data<StatusData>(obj);
    s->capacity = capacity;
    s->entries = (StatusEntry*)calloc(capacity, sizeof(StatusEntry));
    if (!s->entries) return E_OUTOFMEMORY;
    lh::log("dstorage CreateStatusArray(%u, \"%s\")", capacity, name ? name : "");
    *out = obj;
    return S_OK;
}

HRESULT WINAPI Factory_SetStagingBufferSize(void*, uint32_t size) {
    lh::log("dstorage staging buffer size %u MB (not needed for synchronous reads)", size >> 20);
    return S_OK;
}

HRESULT WINAPI Factory_CreateQueue(void*, const QueueDesc* desc, const void*, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    void* obj = lh::make_probe_object("IDStorageQueue (Xbox)", g_queueVt, sizeof(QueueData));
    if (!obj) return E_OUTOFMEMORY;
    QueueData* q = data<QueueData>(obj);
    InitializeSRWLock(&q->lock);
    q->pending = S_OK;
    q->errorEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    strncpy_s(q->name, desc && desc->name ? desc->name : "", _TRUNCATE);
    lh::log("dstorage CreateQueue(\"%s\", source type %llu, capacity %u, priority %d, extra 0x%llx)", q->name,
            desc ? desc->sourceType : 0ull, desc ? desc->capacity : 0u, desc ? desc->priority : 0,
            desc ? desc->extra : 0ull);
    *out = obj;
    return S_OK;
}

void build_vtables() {
    g_fileVt = lh::probe_vtable_copy();
    g_fileVt[1] = (void*)&File_AddRef;
    g_fileVt[2] = (void*)&File_Release;
    g_fileVt[3] = (void*)&File_Close;
    g_fileVt[4] = (void*)&File_GetFileInformation;

    g_statusVt = lh::probe_vtable_copy();
    g_statusVt[3] = (void*)&Status_IsComplete;
    g_statusVt[4] = (void*)&Status_GetHResult;

    g_queueVt = lh::probe_vtable_copy();
    g_queueVt[3] = (void*)&Queue_EnqueueRequest;
    g_queueVt[4] = (void*)&Queue_EnqueueStatus;
    g_queueVt[5] = (void*)&Queue_EnqueueSignal;
    g_queueVt[6] = (void*)&Queue_Submit;
    g_queueVt[7] = (void*)&Queue_CancelRequestsWithTag;
    g_queueVt[8] = (void*)&Queue_Close;
    g_queueVt[9] = (void*)&Queue_GetErrorEvent;
}

}  // namespace

LH_EXPORT(lh_DStorageGetFactory, "DStorageGetFactory")
extern "C" HRESULT WINAPI lh_DStorageGetFactory(const void* riid, void** factory) {
    if (!factory) return E_POINTER;
    static void* instance = [] {
        build_vtables();
        void** vt = lh::probe_vtable_copy();
        vt[4] = (void*)&Factory_OpenFile;
        vt[5] = (void*)&Factory_CreateStatusArray;
        vt[8] = (void*)&Factory_SetStagingBufferSize;
        vt[10] = (void*)&Factory_CreateQueue;
        return lh::make_probe_object("IDStorageFactory (Xbox)", vt, 16);
    }();
    if (riid) {
        auto g = (const uint8_t*)riid;
        lh::log("DStorageGetFactory({%08lX-%04X-%04X-...})", *(const unsigned long*)g, *(const unsigned short*)(g + 4),
                *(const unsigned short*)(g + 6));
    }
    *factory = instance;
    return instance ? S_OK : E_OUTOFMEMORY;
}
