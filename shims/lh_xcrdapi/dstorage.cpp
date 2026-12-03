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
//   +0x00 options: bit 0 zlib, bits 1-4 BCPack BC format, bit 21 page-list destination,
//                  bit 22 (0x400000) source is memory instead of a file
//   +0x08 destination pointer (or the page list)   +0x10 offset into the first page (low 16 bits)
//   +0x18 destination size (u32)
//   +0x20 source: file object or memory pointer
//   +0x28 file offset (u64)          +0x30 source size (u32)   +0x34 size between zlib and BCPack
//
// Requests wait in their queue and run in order, synchronously, when the game calls Submit. Every slot not
// listed here stays a probe: it logs the method number and caller and stops, so nothing is
// silently guessed.
#include "stub_runtime.h"
#include "probe.h"
#include "inflate.h"
#include "../../common/bcpack.h"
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
// What a queue holds between Enqueue* and Submit, in order.
struct Command {
    enum Kind { Read, Status, Signal } kind;
    Request request;  // Read
    void* target;     // Status: the status array; Signal: the fence
    uint64_t value;   // Status: the entry index; Signal: the value
};
struct QueueData {
    SRWLOCK lock;      // guards commands and pending
    SRWLOCK running;   // one Submit runs at a time, in order
    HRESULT pending;   // first error since the last status
    HANDLE errorEvent;
    char name[64];
    std::vector<Command>* commands;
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

// Request options (VIctory's dstorage module): bit 0 zlib, bits 1-4 BCPack BC format (0 none),
// bit 21 the destination is a page list, bit 22 the source is memory. Bits 5-20 select further
// transforms and bit 23 a source in physical pages; the game's packs need neither.
constexpr uint64_t kZlib = 1, kBcpack = 0xFull << 1, kPageDestination = 1ull << 21;

typedef int(WINAPI* WritePagesFn)(const uint64_t*, uint64_t, const void*, uint64_t);
WritePagesFn write_pages() {
    static auto f = (WritePagesFn)GetProcAddress(GetModuleHandleW(L"xmem.dll"), "LockhartWritePages");
    return f;
}

volatile LONG g_kindLogs[6] = {};  // raw, zlib, BCPack, zlib + BCPack, page lists, failures
const char* const kKindNames[4] = {"raw", "zlib", "BCPack", "zlib + BCPack"};

HRESULT fail(const Request& r, HRESULT hr, const char* why) {
    if (InterlockedIncrement(&g_kindLogs[5]) <= 40)
        lh::log("dstorage: request failed (%s): options 0x%llx, %s offset 0x%llx, size %u -> size %u (0x%08lX)", why,
                (unsigned long long)r.options, (r.options & kSourceMemory) ? "memory" : "file", (unsigned long long)r.offset,
                r.srcSize, r.destSize, (unsigned long)hr);
    return hr;
}

// The source bytes: the game's memory, or read from the file into `scratch`.
HRESULT source_bytes(const Request& r, std::vector<uint8_t>& scratch, const uint8_t*& src) {
    if (r.options & kSourceMemory) {
        src = (const uint8_t*)r.source;
        return S_OK;
    }
    FileData* f = data<FileData>(r.source);
    if (f->handle == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE);
    if (scratch.size() < r.srcSize) scratch.resize(r.srcSize);
    if (!read_at(f->handle, r.offset, scratch.data(), r.srcSize)) {
        const DWORD e = GetLastError();
        if (InterlockedIncrement(&g_errorLogs) <= 20)
            lh::log("dstorage: read failed %ls @0x%llx size %u (error %lu)", f->path, r.offset, r.srcSize, e);
        return HRESULT_FROM_WIN32(e ? e : ERROR_HANDLE_EOF);
    }
    src = scratch.data();
    return S_OK;
}

HRESULT process(const Request& r) {
    InterlockedIncrement64(&g_requests);
    const uint64_t o = r.options;
    const bool zlib = (o & kZlib) != 0, pages = (o & kPageDestination) != 0;
    const unsigned bc = (unsigned)((o & kBcpack) >> 1);
    const int kind = (zlib ? 1 : 0) | (bc ? 2 : 0);
    // Diagnostic (gameprobe.h): log every request made while the game reads a shader's bytes.
    static DWORD lazyTls = [] {
        char v[16] = {};
        return GetEnvironmentVariableA("LH_PROBE_TLS", v, sizeof(v)) ? (DWORD)strtoul(v, nullptr, 10) : TLS_OUT_OF_INDEXES;
    }();
    const bool lazy = lazyTls != TLS_OUT_OF_INDEXES && TlsGetValue(lazyTls);
    static volatile LONG lazyLogs = 0;
    if ((lazy && InterlockedIncrement(&lazyLogs) <= 40) || InterlockedIncrement(&g_kindLogs[kind]) <= 4 ||
        (pages && InterlockedIncrement(&g_kindLogs[4]) <= 4))
        lh::log("dstorage request (%s%s): options 0x%llx %s offset 0x%llx size %u -> %p size %u%s", kKindNames[kind],
                pages ? ", page list" : "", (unsigned long long)o, (o & kSourceMemory) ? "memory" : "file",
                (unsigned long long)r.offset, r.srcSize, r.dest, r.destSize, lazy ? " (during a shader read)" : "");
    if (o & ~(kZlib | kBcpack | kPageDestination | kSourceMemory)) return fail(r, E_NOTIMPL, "unsupported options");
    if (!r.dest || !r.source) return fail(r, E_INVALIDARG, "no source or destination");
    if (!zlib && !bc && r.srcSize > r.destSize) return fail(r, E_INVALIDARG, "source larger than destination");

    // Where the result goes: the destination itself, or a buffer copied to the listed pages.
    static thread_local std::vector<uint8_t> staged, scratch, middle;
    uint8_t* out = r.dest;
    if (pages) {
        if (staged.size() < r.destSize) staged.resize(r.destSize);
        out = staged.data();
    }
    const size_t outLen = (!zlib && !bc) ? r.srcSize : r.destSize;

    if (!zlib && !bc && !(o & kSourceMemory) && !pages) {
        // Uncompressed from a file: read straight into the destination.
        FileData* f = data<FileData>(r.source);
        if (f->handle == INVALID_HANDLE_VALUE) return fail(r, HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE), "closed file");
        if (!read_at(f->handle, r.offset, out, r.srcSize)) {
            const DWORD e = GetLastError();
            return fail(r, HRESULT_FROM_WIN32(e ? e : ERROR_HANDLE_EOF), "reading");
        }
    } else {
        const uint8_t* src = nullptr;
        HRESULT hr = source_bytes(r, scratch, src);
        if (FAILED(hr)) return fail(r, hr, "reading the source");
        if (!zlib && !bc) {
            memcpy(out, src, r.srcSize);
        } else if (zlib && !bc) {
            size_t written = 0;
            if (!lh::inflate_any(src, r.srcSize, out, r.destSize, &written))
                return fail(r, E_DSTORAGE_DECOMPRESSION_ERROR, "zlib");
        } else {
            // The console's order: zlib first, then BCPack.
            const uint8_t* packed = src;
            size_t packedLen = r.srcSize;
            if (zlib) {
                const size_t mid = r.reserved34 ? r.reserved34 : (size_t)r.destSize * 2;
                if (middle.size() < mid) middle.resize(mid);
                size_t written = 0;
                if (!lh::inflate_any(src, r.srcSize, middle.data(), mid, &written))
                    return fail(r, E_DSTORAGE_DECOMPRESSION_ERROR, "zlib before BCPack");
                packed = middle.data();
                packedLen = written;
            }
            if (const char* why = lh::bcpack::decode(bc, packed, packedLen, out, r.destSize))
                return fail(r, E_DSTORAGE_DECOMPRESSION_ERROR, why);
        }
    }

    if (pages) {
        // The list is the game's page table for the destination's addresses, one page number per
        // 64 KB, filled in when the game submitted; a page not known yet is read again for a while.
        if (!write_pages()) return fail(r, E_NOTIMPL, "xmem.dll has no LockhartWritePages");
        const uint64_t within = r.reserved10 & 0xFFFF;
        const uint64_t* list = (const uint64_t*)r.dest;
        bool zero = false;
        for (uint64_t pg = within / 0x10000; pg < (within + outLen + 0xFFFF) / 0x10000; pg++) zero |= list[pg] == 0;
        int w = zero ? 0 : write_pages()(list, within, out, outLen);
        for (int waited = 0; w == 0 && !zero && waited < 1500; waited++) {
            Sleep(1);
            w = write_pages()(list, within, out, outLen);
        }
        if (w != 1) {
            static volatile LONG n = 0;
            if (InterlockedIncrement(&n) <= 10)
                lh::log("dstorage: page list %p (offset 0x%llx, %u bytes): pages 0x%llx 0x%llx 0x%llx 0x%llx", (const void*)list,
                        (unsigned long long)within, (unsigned)outLen, (unsigned long long)list[0],
                        (unsigned long long)(outLen + within > 0x10000 ? list[1] : 0),
                        (unsigned long long)(outLen + within > 0x20000 ? list[2] : 0),
                        (unsigned long long)(outLen + within > 0x30000 ? list[3] : 0));
            return fail(r, E_FAIL, w == 0 ? "a destination page is unknown" : "a destination page could not be written");
        }
    }
    return S_OK;
}

// ------------------------------------------------------------------ queue
// Requests, statuses and signals wait in the queue until Submit, then run in order on the
// submitting thread. The game fills in the page lists of a batch only after enqueueing all of it,
// in its own submit just before ours (VIctory's dstorage notes: image +0xe88f0), so a request run
// at enqueue time saw lists of page 0 - and blocked the game's streaming thread until its
// watchdog ended the game (int3-free fatal at game+0x258b000 from the thread at game+0x2215a80).
void queue_push(void* self, const Command& c) {
    QueueData* q = data<QueueData>(self);
    AcquireSRWLockExclusive(&q->lock);
    q->commands->push_back(c);
    ReleaseSRWLockExclusive(&q->lock);
}
void WINAPI Queue_EnqueueRequest(void* self, const Request* r) {
    if (!r) return;
    queue_push(self, Command{Command::Read, *r, nullptr, 0});
}
void WINAPI Queue_EnqueueStatus(void* self, void* statusArray, uint32_t index) {
    if (!statusArray) return;
    StatusData* s = data<StatusData>(statusArray);
    if (index >= s->capacity) return;
    InterlockedExchange(&s->entries[index].complete, 0);  // pending until its turn comes
    queue_push(self, Command{Command::Status, {}, statusArray, index});
}
void WINAPI Queue_EnqueueSignal(void* self, void* fence, uint64_t value) {
    if (!fence) return;
    queue_push(self, Command{Command::Signal, {}, fence, value});
}
void WINAPI Queue_Submit(void* self) {
    QueueData* q = data<QueueData>(self);
    AcquireSRWLockExclusive(&q->running);
    std::vector<Command> batch;
    AcquireSRWLockExclusive(&q->lock);
    batch.swap(*q->commands);
    ReleaseSRWLockExclusive(&q->lock);
    for (const Command& c : batch) {
        if (c.kind == Command::Read) {
            const HRESULT hr = process(c.request);
            if (FAILED(hr)) {
                AcquireSRWLockExclusive(&q->lock);
                if (SUCCEEDED(q->pending)) q->pending = hr;
                ReleaseSRWLockExclusive(&q->lock);
                if (q->errorEvent) SetEvent(q->errorEvent);
            }
        } else if (c.kind == Command::Status) {
            StatusData* s = data<StatusData>(c.target);
            AcquireSRWLockExclusive(&q->lock);
            s->entries[c.value].hr = q->pending;
            q->pending = S_OK;
            ReleaseSRWLockExclusive(&q->lock);
            InterlockedExchange(&s->entries[c.value].complete, 1);
        } else {
            // Through the fence's own Signal (ID3D12Fence slot 10, implemented by d3d12_xs).
            typedef HRESULT(WINAPI * SignalFn)(void*, uint64_t);
            ((SignalFn)(*(void***)c.target)[10])(c.target, c.value);
        }
    }
    ReleaseSRWLockExclusive(&q->running);
}
// Drops waiting requests whose tag matches (tag & mask == value).
void WINAPI Queue_CancelRequestsWithTag(void* self, uint64_t mask, uint64_t value) {
    QueueData* q = data<QueueData>(self);
    AcquireSRWLockExclusive(&q->lock);
    std::vector<Command>& v = *q->commands;
    size_t kept = 0;
    for (size_t i = 0; i < v.size(); i++)
        if (!(v[i].kind == Command::Read && (v[i].request.reserved38 & mask) == value)) v[kept++] = v[i];
    v.resize(kept);
    ReleaseSRWLockExclusive(&q->lock);
}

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
    InitializeSRWLock(&q->running);
    q->commands = new std::vector<Command>();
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
